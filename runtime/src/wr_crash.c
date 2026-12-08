/*
 * winrecomp runtime - crash report.
 *
 * On a fatal signal (POSIX) or unhandled exception (Windows) the log gets:
 * the faulting address (and its guest address when it lies in the guest
 * space), the guest registers of the main thread, the last indirect calls
 * and the host call stack with the generated sub_XXXXXXXX names resolved
 * (the exe is linked with -rdynamic / exported symbols for that).
 */
#include "wr.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#  define WIN32_LEAN_AND_MEAN
#  include <windows.h>
#elif defined(__GLIBC__) || defined(__APPLE__)
#  include <dlfcn.h>
#  include <execinfo.h>
#elif defined(__ANDROID__)
#  include <dlfcn.h>
#  include <unwind.h>
#endif

#if defined(__ANDROID__)
/* bionic has no backtrace(): walk the stack with the unwinder (it steps through the signal frame) */
struct bt_state { void **frames; int n, max; };
static _Unwind_Reason_Code bt_step(struct _Unwind_Context *ctx, void *arg)
{
    struct bt_state *st = arg;
    uintptr_t pc = _Unwind_GetIP(ctx);
    if (pc && st->n < st->max)
        st->frames[st->n++] = (void *)pc;
    return st->n < st->max ? _URC_NO_REASON : _URC_END_OF_STACK;
}
static int backtrace(void **frames, int max)
{
    struct bt_state st = { frames, 0, max };
    _Unwind_Backtrace(bt_step, &st);
    return st.n;
}
#endif

void wr_icall_trace_dump(void);

static void report(const char *what, uintptr_t fault)
{
    uintptr_t gbase = (uintptr_t)g_xbox_mem_offset;
    if (!fault)
        ;
    else if (gbase && fault >= gbase && fault < gbase + (uintptr_t)WR_GUEST_SPAN)
        wr_log("CRASH: %s at host %p = guest address 0x%08X", what, (void *)fault, (uint32_t)(fault - gbase));
    else
        wr_log("CRASH: %s at host %p", what, (void *)fault);
    X86Ctx *c = g_wr_main_ctx;
    if (c)
        wr_log("guest regs: eax %08X ebx %08X ecx %08X edx %08X esi %08X edi %08X ebp %08X esp %08X",
               c->r_eax, c->r_ebx, c->r_ecx, c->r_edx, c->r_esi, c->r_edi, c->r_ebp, c->r_esp);
    if (c && wr_mem_valid(c->r_esp, 64)) {
        char line[256];
        size_t n = 0;
        for (int i = 0; i < 12; i++)
            n += (size_t)snprintf(line + n, sizeof line - n, " %08X", wr_rd32(c->r_esp + 4u * (uint32_t)i));
        wr_log("guest stack:%s", line);
    }
    wr_icall_trace_dump();
#if defined(__GLIBC__) || defined(__ANDROID__) || defined(__APPLE__)
    void *frames[48];
    int n = backtrace(frames, 48);
    for (int i = 0; i < n; i++) {
        Dl_info info;
        memset(&info, 0, sizeof info);
        if (dladdr(frames[i], &info) && info.dli_sname)
            wr_log("  #%02d %s+0x%lx", i, info.dli_sname, (unsigned long)((uintptr_t)frames[i] - (uintptr_t)info.dli_saddr));
        else if (info.dli_fname)   /* no symbol: library + offset (llvm-addr2line / llvm-nm on the .so) */
            wr_log("  #%02d %s+0x%lx", i, strrchr(info.dli_fname, '/') ? strrchr(info.dli_fname, '/') + 1 : info.dli_fname,
                   (unsigned long)((uintptr_t)frames[i] - (uintptr_t)info.dli_fbase));
        else
            wr_log("  #%02d %p", i, frames[i]);
    }
#endif
}

/* ---- hang watchdog ------------------------------------------------------------------------
 * The guest's message loop / frame flip bumps wr_heartbeat. A host thread
 * checks it; when it stops for WR_WATCHDOG seconds (default 5, 0 = off) the
 * main thread gets SIGUSR1 and logs where it is: the backtrace names the
 * generated sub_XXXXXXXX it is stuck in. */
volatile uint32_t wr_heartbeat;

#if !defined(_WIN32)
#include <pthread.h>
#include <unistd.h>
static pthread_t g_main_thread;

static void on_usr1(int sig)
{
    (void)sig;
    wr_log("WATCHDOG: no message loop / flip for a while - the main thread is here:");
    report("hang", 0);
}

static void *watchdog(void *arg)
{
    int secs = (int)(intptr_t)arg;
    uint32_t last = wr_heartbeat;
    int still = 0, reported = 0;
    for (;;) {
        sleep(1);
        uint32_t now = wr_heartbeat;
        if (now != last) {
            last = now;
            still = 0;
            reported = 0;
            continue;
        }
        if (++still >= secs && !reported) {
            pthread_kill(g_main_thread, SIGUSR1);
            reported = 1;
        }
    }
    return NULL;
}
#endif

#if defined(_WIN32)
static LONG WINAPI on_exception(EXCEPTION_POINTERS *ep)
{
    static volatile LONG in;
    if (InterlockedIncrement(&in) > 1)
        return EXCEPTION_CONTINUE_SEARCH;
    EXCEPTION_RECORD *er = ep->ExceptionRecord;
    DWORD code = er->ExceptionCode;
    const char *name = code == EXCEPTION_ACCESS_VIOLATION ? "ACCESS_VIOLATION"
                     : code == EXCEPTION_ILLEGAL_INSTRUCTION ? "ILLEGAL_INSTRUCTION"
                     : code == EXCEPTION_INT_DIVIDE_BY_ZERO ? "INT_DIVIDE_BY_ZERO"
                     : code == EXCEPTION_STACK_OVERFLOW ? "STACK_OVERFLOW"
                     : code == EXCEPTION_IN_PAGE_ERROR ? "IN_PAGE_ERROR" : "exception";
    /* where: the host code address as module + offset (the exe's offset maps to a function
     * with llvm-nm / the linker map; the release exe carries no symbols) */
    uintptr_t pc = (uintptr_t)er->ExceptionAddress;
    HMODULE mod = NULL;
    char mname[MAX_PATH] = "?";
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCSTR)pc, &mod) && mod) {
        GetModuleFileNameA(mod, mname, sizeof mname);
        const char *slash = strrchr(mname, '\\');
        wr_log("CRASH: %s (0x%08lX) at %s+0x%llx", name, (unsigned long)code, slash ? slash + 1 : mname,
               (unsigned long long)(pc - (uintptr_t)mod));
    } else {
        wr_log("CRASH: %s (0x%08lX) at host pc %p", name, (unsigned long)code, (void *)pc);
    }
    uintptr_t fault = (code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_IN_PAGE_ERROR)
                      && er->NumberParameters >= 2 ? (uintptr_t)er->ExceptionInformation[1] : 0;
    report(name, fault);
    return EXCEPTION_CONTINUE_SEARCH;
}
#else
static void on_signal(int sig, siginfo_t *si, void *uc)
{
    (void)uc;
    static volatile sig_atomic_t in;
    if (in++)
        _exit(128 + sig);
    const char *name = sig == SIGSEGV ? "SIGSEGV" : sig == SIGBUS ? "SIGBUS" : sig == SIGILL ? "SIGILL"
                     : sig == SIGFPE ? "SIGFPE" : sig == SIGABRT ? "SIGABRT" : "signal";
    report(name, (uintptr_t)si->si_addr);
    signal(sig, SIG_DFL);
    raise(sig);
}
#endif

#if defined(_WIN32)
/* Windows watchdog (WR_WATCHDOG=<s>, off by default here: the main thread is suspended for a moment): when the
 * heartbeat stops, the main thread's pc and the exe addresses on its stack (return sites, newest first) as
 * exe+offset - map them with llvm-nm on a build with symbols */
static HANDLE g_main_h;
static void win_where(void)
{
    if (SuspendThread(g_main_h) == (DWORD)-1)
        return;
    CONTEXT c;
    memset(&c, 0, sizeof c);
    c.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
    if (GetThreadContext(g_main_h, &c)) {
        HMODULE exe = GetModuleHandleA(NULL);
        uintptr_t lo = (uintptr_t)exe, hi = lo + 0x10000000u;   /* the image is smaller than 256 MB */
        char line[512];
        int o = snprintf(line, sizeof line, "WATCHDOG: main thread pc exe+0x%llx; stack:",
                         (unsigned long long)(c.Rip - lo));
        const uintptr_t *sp = (const uintptr_t *)c.Rsp;
        int n = 0;
        for (int i = 0; i < 4096 && n < 24; i++) {
            MEMORY_BASIC_INFORMATION mi;
            if ((i & 511) == 0 && (!VirtualQuery(sp + i, &mi, sizeof mi) || mi.State != MEM_COMMIT))
                break;
            uintptr_t v = sp[i];
            if (v > lo + 0x1000 && v < hi) {
                o += snprintf(line + o, sizeof line - (size_t)o, " %llx", (unsigned long long)(v - lo));
                n++;
                if (o > (int)sizeof line - 24)
                    break;
            }
        }
        wr_log("%s", line);
    }
    ResumeThread(g_main_h);
}

static DWORD WINAPI win_watchdog(LPVOID arg)
{
    int secs = (int)(intptr_t)arg, still = 0, reported = 0;
    uint32_t last = wr_heartbeat;
    const char *se = getenv("WR_WATCHDOG_SAMPLE");   /* also a look every n s, stuck or not (hunting a loop) */
    int sample = se && *se ? atoi(se) : 0, tick = 0;
    for (;;) {
        Sleep(1000);
        if (sample > 0 && ++tick % sample == 0) {
            wr_log("WATCHDOG: sample (heartbeat %u)", (unsigned)wr_heartbeat);
            win_where();
        }
        uint32_t now = wr_heartbeat;
        if (now != last) {
            last = now;
            still = reported = 0;
            continue;
        }
        if (++still >= secs && reported < 3 && still % secs == 0) {   /* three looks, secs apart */
            wr_log("WATCHDOG: no message loop / flip for %d s", still);
            win_where();
            reported++;
        }
    }
    return 0;
}
#endif

void wr_crash_init(void)
{
#if defined(_WIN32)
    SetUnhandledExceptionFilter(on_exception);
    {
        const char *w = getenv("WR_WATCHDOG");
        int secs = w && *w ? atoi(w) : 0;
        if (secs > 0 && DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &g_main_h,
                                        0, FALSE, DUPLICATE_SAME_ACCESS)) {
            HANDLE t = CreateThread(NULL, 0, win_watchdog, (LPVOID)(intptr_t)secs, 0, NULL);
            if (t)
                CloseHandle(t);
        }
    }
#else
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_signal;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    static char altstack[65536];
    stack_t ss = { .ss_sp = altstack, .ss_size = sizeof altstack, .ss_flags = 0 };
    sigaltstack(&ss, NULL);
    int sigs[] = { SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT };
    for (size_t i = 0; i < sizeof sigs / sizeof sigs[0]; i++)
        sigaction(sigs[i], &sa, NULL);
    const char *w = getenv("WR_WATCHDOG");
    int secs = w && *w ? atoi(w) : 5;
    if (secs > 0) {
        g_main_thread = pthread_self();
        signal(SIGUSR1, on_usr1);
        /* Android: threads started from Java block SIGUSR1 (ART's signal catcher takes it), so the
         * watchdog's signal stayed pending and a hang wrote nothing - unblock it on this thread */
        sigset_t us;
        sigemptyset(&us);
        sigaddset(&us, SIGUSR1);
        pthread_sigmask(SIG_UNBLOCK, &us, NULL);
        pthread_t t;
        if (pthread_create(&t, NULL, watchdog, (void *)(intptr_t)secs) == 0)
            pthread_detach(t);
    }
#endif
}
