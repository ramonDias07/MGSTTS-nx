/* Fase 6b (22/11/2026): libnx CPU-exception hook. On a data abort / instruction abort etc. the handler writes the register
 * dump and a frame-pointer backtrace to sdmc:/switch/MGSTTS/log/crash-<tick>.txt with plain open()/write() (no FILE*, no
 * malloc: the crash may have happened inside stdio or the heap), then also tries mgs_log_flush_now(). Returning from the
 * handler makes libnx call svcBreak, so the process dies as before, but with a trace on the card.
 * libnx weak symbols overridden here: __libnx_exception_handler, __nx_exception_stack(_size), __nx_exception_ignoredebug.
 * Offsets: module base = __start__ (NRO start); symbolize with  addr2line -e MGSTTS-llvm.elf (pc - base). */
#include <stdalign.h>
#include <switch.h>
#include <stdio.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>

void mgs_log_flush_now(void);
extern char __start__;

alignas(16) u8 __nx_exception_stack[0x8000];
u64 __nx_exception_stack_size = sizeof(__nx_exception_stack);
u32 __nx_exception_ignoredebug = 1;

static char s_crash_buf[4096];
static int s_crash_fd = -1;

static void crash_flush(void) {
    if (s_crash_fd >= 0) { fsync(s_crash_fd); }
}
static void crash_emit(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static void crash_emit(const char* fmt, ...) {
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    int n = vsnprintf(s_crash_buf, sizeof s_crash_buf, fmt, ap);
    __builtin_va_end(ap);
    if (n < 0) return;
    if ((size_t)n >= sizeof s_crash_buf) n = (int)sizeof s_crash_buf - 1;
    if (s_crash_fd >= 0) (void)write(s_crash_fd, s_crash_buf, (size_t)n);
}

static int readable(u64 addr, u64 len) {
    MemoryInfo mi; u32 pi;
    if (R_FAILED(svcQueryMemory(&mi, &pi, addr))) return 0;
    if (!(mi.perm & Perm_R)) return 0;
    return addr + len <= mi.addr + mi.size;
}

void __libnx_exception_handler(ThreadExceptionDump* ctx) {
    u64 base = (u64)&__start__;
    u64 tick = armGetSystemTick();
    char path[96];
    snprintf(path, sizeof path, "sdmc:/switch/MGSTTS/log/crash-%llu.txt", (unsigned long long)tick);
    s_crash_fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    crash_emit("[crash] CPU exception desc=0x%X pstate=0x%X esr=0x%X afsr0=0x%X afsr1=0x%X\n",
               ctx->error_desc, ctx->pstate, ctx->esr, ctx->afsr0, ctx->afsr1);
    crash_emit("[crash] module base (__start__)=0x%llX handler=0x%llX\n", (unsigned long long)base, (unsigned long long)(u64)&__libnx_exception_handler);
    crash_emit("[crash] pc=0x%llX (base+0x%llX) lr=0x%llX (base+0x%llX) sp=0x%llX fp=0x%llX far=0x%llX\n",
               (unsigned long long)ctx->pc.x, (unsigned long long)(ctx->pc.x - base),
               (unsigned long long)ctx->lr.x, (unsigned long long)(ctx->lr.x - base),
               (unsigned long long)ctx->sp.x, (unsigned long long)ctx->fp.x, (unsigned long long)ctx->far.x);
    for (int i = 0; i < 29; i += 3) {
        crash_emit("[crash] x%d=0x%llX x%d=0x%llX x%d=0x%llX\n", i, (unsigned long long)ctx->cpu_gprs[i].x,
                   i + 1, (unsigned long long)ctx->cpu_gprs[i + 1].x,
                   i + 2 < 29 ? i + 2 : 29, (unsigned long long)(i + 2 < 29 ? ctx->cpu_gprs[i + 2].x : ctx->fp.x));
    }
    crash_emit("[crash] backtrace (fp chain; offsets relative to module base):\n");
    {
        u64 fp = ctx->fp.x;
        crash_emit("[crash]  #0 pc=0x%llX (base+0x%llX)\n", (unsigned long long)ctx->pc.x, (unsigned long long)(ctx->pc.x - base));
        crash_emit("[crash]  #1 lr=0x%llX (base+0x%llX)\n", (unsigned long long)ctx->lr.x, (unsigned long long)(ctx->lr.x - base));
        for (int depth = 2; depth < 34; ++depth) {
            if (fp & 0xF) break;
            if (!readable(fp, 16)) break;
            u64 next = ((u64*)fp)[0], ret = ((u64*)fp)[1];
            crash_emit("[crash]  #%d fp=0x%llX ret=0x%llX (base+0x%llX)\n", depth, (unsigned long long)fp, (unsigned long long)ret, (unsigned long long)(ret - base));
            if (next <= fp || next - fp > 0x1000000ull) break;
            fp = next;
        }
    }
    crash_emit("[crash] end\n");
    crash_flush();
    if (s_crash_fd >= 0) close(s_crash_fd);
    mgs_log_flush_now();
}