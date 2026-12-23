/*
 * android_main.c - SDL3 entry on Android for Rise of the Tomb Raider (DX11, AOT only).
 * SDLActivity calls SDL_main on its SDLThread with <game dir> <user dir>.
 */
#define _GNU_SOURCE
#include "w64.h"
#include <SDL3/SDL.h>
#include <android/log.h>
#include <android/native_window.h>
#include <dlfcn.h>
#include <jni.h>
#include <pthread.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/system_properties.h>
#include <ucontext.h>
#include <unistd.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/auxv.h>
#include <time.h>
#include <sched.h>
#include <stdio.h>

void *hp_wsi_set_window(ANativeWindow *window);
int hp_wsi_has_window(void);
void hp_wsi_set_screen(uint32_t w, uint32_t h);
void hp_wsi_pause(int paused, int wait_ms);
void hp_dxvk_save_pipeline_cache(void) __attribute__((weak));
#ifndef ROTTR_DXVK19
void rottr_dxvk_modern_init(void);
#endif
void rottrLoadCustomVulkanDriver(const char *tempDir);
const char *rottrGetVulkanDriverSummary(void);
const char *rottrGetDetectedGpu(void);
void w64_user32_set_screen(int w, int h);
void w64_user32_post_input(uint32_t msg, uint64_t wp, uint64_t lp);
void w64_user32_key_state(int vk, int down);
void w64_user32_mouse_pos(int x, int y);
void w64_user32_raw_mouse(int dx, int dy, uint16_t buttons, int16_t wheel);
void w64_user32_key(int vk, int down);
void w64_user32_mouse_button(int btn, int down);
void w64_user32_mouse_move(int x, int y, int dx, int dy);
void w64_user32_mouse_wheel(int delta);
void w64_rumble_current_motors(uint16_t *left, uint16_t *right);
void w64_user32_click(int x, int y);
void w64_user32_hold_frames(int n);
void w64_user32_clear_input(void);
unsigned long hp_present_count(void);
void w64_xinput_set(int idx, int connected, uint16_t buttons, uint8_t lt, uint8_t rt,
                    int16_t lx, int16_t ly, int16_t rx, int16_t ry);

extern __thread uint8_t *w64_teb;
CPU *w64_cpu(void);
const char *w64_current_hostfn(void);
int w64_user32_mode(int i, int *w, int *h);

/* fix-v1 session + crash marker. <userdir>/crash.txt (the Launcher export
 * already picks up crash*) is overwritten with an explicit no-crash marker
 * at every launch, so a stale crash from an earlier build can never read as
 * this session's. Path and prefix are preformatted at startup; the handler
 * itself only open/write/close (async-signal-safe) before the existing
 * best-effort dladdr/log/backtrace, which are not. */
static char g_session[64] = "(unset)";
static char g_crash_path[1200];
static char g_crash_prefix[256];
static size_t g_crash_prefix_len;
static void session_init(void)
{
    snprintf(g_session, sizeof g_session, "%lld-%d", (long long)time(NULL), (int)getpid());
    snprintf(g_crash_path, sizeof g_crash_path, "%s/crash.txt", w64_userdir);
    int n = snprintf(g_crash_prefix, sizeof g_crash_prefix,
                     "crash session=%s fix=fix-v1 signal=", g_session);
    g_crash_prefix_len = n > 0 ? (size_t)n : 0;
    FILE *f = fopen(g_crash_path, "w");
    if (f) { fprintf(f, "no crash session=%s fix=fix-v1\n", g_session); fclose(f); }
}
static void crash_marker_write(int sig)
{
    if (!g_crash_path[0]) return;
    int fd = open(g_crash_path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) return;
    if (write(fd, g_crash_prefix, g_crash_prefix_len) < 0) {}
    char num[12], rev[12]; int n = 0, r = 0, s = sig > 0 ? sig : 0;
    if (!s) rev[r++] = '0';
    while (s > 0 && r < 10) { rev[r++] = (char)('0' + s % 10); s /= 10; }
    while (r > 0) num[n++] = rev[--r];
    num[n++] = '\n';
    if (write(fd, num, (size_t)n) < 0) {}
    static const char tail[] = "(detail: runtime.log [CRASH] line for this session)\n";
    if (write(fd, tail, sizeof tail - 1) < 0) {}
    close(fd);
}

/* g925-diag-v2 (issue #11): name what the fault address actually is.
 * si_code=2 (SEGV_ACCERR) only says "mapped, wrong permissions"; the
 * containing /proc/self/maps line (or the gap it sits in) separates a
 * guard page, a read-only file mapping, an RX code slab and a GPU
 * buffer. Best-effort like the rest of on_fault past the marker write. */
static void g925_maps_dump(const char *what, uintptr_t addr)
{
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f) { w64_log("[g925-diag-v2] maps %s=%#zx unavailable", what, addr); return; }
    char line[512], prev[512] = "";
    int found = 0;
    while (fgets(line, sizeof line, f)) {
        unsigned long long lo = 0, hi = 0;
        if (sscanf(line, "%llx-%llx", &lo, &hi) != 2) continue;
        if (addr >= (uintptr_t)lo && addr < (uintptr_t)hi) {
            line[strcspn(line, "\n")] = 0;
            w64_log("[g925-diag-v2] maps %s=%#zx inside: %s", what, addr, line);
            found = 1;
            break;
        }
        if ((uintptr_t)lo > addr) {
            prev[strcspn(prev, "\n")] = 0;
            line[strcspn(line, "\n")] = 0;
            w64_log("[g925-diag-v2] maps %s=%#zx in-gap prev: %s", what, addr, prev[0] ? prev : "(none)");
            w64_log("[g925-diag-v2] maps %s=%#zx in-gap next: %s", what, addr, line);
            found = 1;
            break;
        }
        snprintf(prev, sizeof prev, "%s", line);
    }
    if (!found) w64_log("[g925-diag-v2] maps %s=%#zx past-last-mapping", what, addr);
    fclose(f);
}

/* g925-diag-v3 (issue #11, diagnostic + experimental fault-skip, NOT a fix).
 * v2 log decoded: guest_fn=0x14033e5a0, host insns around the fault are
 *   DMB; AND x1,x5,#0xffffffff; ADD x1,x1,x15; STR x1,[x9,x15]; DMB; B
 * i.e. the unaligned slow path of a TSO store implementing the guest
 * relocation fixup *(u64 *)(base + (u32)off) = base + (u32)val, with
 * base=x15 (the 0x900-byte memcpy dst), off32=x9=0xc2be6ae7 and
 * val32=x5=0xf79e7aff -- both garbage, identical on every launch and on
 * System and PanVK drivers. A plain STR faults on that read-only mapping
 * with or without TSO fences, so a TSO-mode variant cannot decide this;
 * the missing evidence is the guest code and the blob/table bytes.
 * v3 therefore, on the first exact-pattern fault, dumps guest code +
 * blob/struct buffers (bounded, maps-checked), then skips only that one
 * store (pc+=4, entry left unrelocated) and resumes, at most 64 times.
 * If the entry is dead the game proceeds past first Present (next
 * blocker / menu is then the result); if it is live, the next crash
 * names its consumer. Either outcome plus the dump decides the fix.
 *
 * g925-diag-v4 (issue #11, CI #77 device log 2026-12-22): the v3 skip
 * worked -- fault-skip #1 on the unaligned slow path (STR x1,[x9,x15],
 * off32=0xc2be6ae7) -- and the loop then faulted on its NEXT entry via
 * the aligned TSO fast path: STLR x8,[x1] with x1=base+(u32)0xd727df78
 * and x8=base+(u32)0xf5f92f47, same garbage-entry pattern, addr in a
 * ---p mapping, presents still 1. So the table holds more than one
 * garbage entry and both store forms must be skipped to learn whether
 * the whole table is dead or a later consumer crashes. v4 skips both
 * exact forms (register relations verified, not just the opcode),
 * bounded at 512, still experimental, still not a fix.
 *
 * g925-diag-v5: the reporter's next log (2026-12-22 16:59) still
 * showed versionCode 1077 with only v3 markers and the identical
 * skip-#1-then-STLR crash, i.e. the CI #78 v4 APK never ran on the
 * device. v5 keeps the exact v4 skip logic and only adds an
 * unmistakable build marker (diagnostic header + v5 armed/fault-skip
 * lines) so the next log proves which APK actually ran. */
#define G925V3_GUEST_FN 0x14033e5a0ull
#define G925V3_MAX_SKIPS 512
static int g_g925v3_skips;
static int g_g925v3_dumped;

static int g925v3_readable(uintptr_t addr, size_t len)
{
    if (!addr || len > 0x10000) return 0;
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f) return 0;
    char line[512];
    int ok = 0;
    while (fgets(line, sizeof line, f)) {
        unsigned long long lo = 0, hi = 0;
        char perms[8] = "";
        if (sscanf(line, "%llx-%llx %7s", &lo, &hi, perms) != 3) continue;
        if (addr >= (uintptr_t)lo && addr + len >= addr &&
            addr + len <= (uintptr_t)hi) {
            ok = perms[0] == 'r';
            break;
        }
        if ((uintptr_t)lo > addr) break;
    }
    fclose(f);
    return ok;
}

static void g925v3_hexdump(const char *tag, uintptr_t addr, size_t len)
{
    if (!g925v3_readable(addr, len)) {
        w64_log("[g925-diag-v3] mem %s=%#zx len=%#zx not-readable", tag, addr, len);
        return;
    }
    const uint8_t *b = (const uint8_t *)addr;
    for (size_t off = 0; off < len; off += 32) {
        char hex[32 * 3 + 1];
        int pos = 0;
        size_t n = len - off < 32 ? len - off : 32;
        for (size_t i = 0; i < n; i++)
            pos += snprintf(hex + pos, sizeof hex - (size_t)pos, "%02x ", b[off + i]);
        w64_log("[g925-diag-v3] mem %s+%#zx: %s", tag, off, hex);
    }
}

#if defined(__aarch64__)
static void g925v3_dump(uint64_t gva, const mcontext_t *mc)
{
    if (g_g925v3_dumped) return;
    g_g925v3_dumped = 1;   /* set first: a fault inside the dump must not loop */
    w64_log("[g925-diag-v3] dump begin guest_fn=%#llx base-x15=%#llx struct-x2=%#llx off32-x9=%#llx val32-x5=%#llx presents=%lu",
            (unsigned long long)gva, (unsigned long long)mc->regs[15],
            (unsigned long long)mc->regs[2], (unsigned long long)mc->regs[9],
            (unsigned long long)mc->regs[5], hp_present_count());
    g925v3_hexdump("guest-code-fn", (uintptr_t)gva, 0x140);
#ifdef W64_LAZY_JIT
    { void w64_jit_sync_fault(CPU *c); if (w64_teb) w64_jit_sync_fault(w64_cpu()); }
#endif
    if (w64_teb) {
        CPU *c = w64_cpu();
        /* Entry-state regs: SeCpu syncs only at dispatch boundaries, so
         * these are the args/callee-saved state at guest-fn entry, not
         * loop state. Host x-regs above are the loop state. */
        w64_log("[g925-diag-v3] entry-state rip=%#llx rsp=%#llx rax=%#llx rcx=%#llx rdx=%#llx rsi=%#llx rdi=%#llx rbx=%#llx rbp=%#llx r8=%#llx r9=%#llx r12=%#llx r13=%#llx r14=%#llx r15=%#llx",
                (unsigned long long)c->rip, (unsigned long long)c->rsp,
                (unsigned long long)c->rax, (unsigned long long)c->rcx,
                (unsigned long long)c->rdx, (unsigned long long)c->rsi,
                (unsigned long long)c->rdi, (unsigned long long)c->rbx,
                (unsigned long long)c->rbp, (unsigned long long)c->r8,
                (unsigned long long)c->r9, (unsigned long long)c->r12,
                (unsigned long long)c->r13, (unsigned long long)c->r14,
                (unsigned long long)c->r15);
        if (c->rip >= gva && c->rip < gva + 0x1000)
            g925v3_hexdump("guest-code-rip-32", (uintptr_t)(c->rip - 0x20), 0xa0);
        g925v3_hexdump("entry-rcx", (uintptr_t)c->rcx, 0x100);
        g925v3_hexdump("entry-r13-src", (uintptr_t)c->r13, 0x100);
        g925v3_hexdump("entry-rsp", (uintptr_t)c->rsp, 0x80);
    }
    g925v3_hexdump("blob-base-x15", (uintptr_t)mc->regs[15], 0x900);
    g925v3_hexdump("struct-x2", (uintptr_t)mc->regs[2], 0x100);
    w64_log("[g925-diag-v3] dump end skips-so-far=%d", g_g925v3_skips);
}
#endif

static void on_fault(int sig, siginfo_t *si, void *uc)
{
#if defined(__aarch64__) && defined(W64_LAZY_JIT)
    /* g925-diag-v3 fault-skip: exact pattern only, checked before the
     * crash marker so a resumed launch never reads as crashed. */
    if (sig == SIGSEGV && uc && si && si->si_addr) {
        mcontext_t *mc = &((ucontext_t *)uc)->uc_mcontext;
        extern uint64_t w64_jit_lookup_host_pc(size_t host_pc, size_t *off_out);
        size_t goff3 = 0;
        uint64_t gva3 = w64_jit_lookup_host_pc((size_t)(uintptr_t)mc->pc, &goff3);
        const uint32_t *ip = (const uint32_t *)(uintptr_t)mc->pc;
        /* Two exact forms of the same guest relocation store
         * *(u64 *)(base + (u32)off) = base + (u32)val, base=x15,
         * off32=x9, val32=x5: unaligned slow path STR x1,[x9,x15]
         * (x1 = base + (u32)val) and aligned TSO fast path
         * STLR x8,[x1] (x1 = base + (u32)off, x8 = base + (u32)val).
         * Register relations are verified so only this loop's garbage
         * entries are skipped, never an unrelated store. */
        int g925v4_form = 0;
        if (gva3 == G925V3_GUEST_FN && !(mc->pc & 3) &&
            mc->regs[9] > 0x100000 && mc->regs[9] <= 0xffffffffull &&
            g_g925v3_skips < G925V3_MAX_SKIPS) {
            uint64_t base = mc->regs[15];
            uint64_t want_addr = base + (uint32_t)mc->regs[9];
            uint64_t want_val = base + (uint32_t)mc->regs[5];
            if (ip[0] == 0xf82f6921u /* STR x1,[x9,x15] */ &&
                ip[1] == 0xd5033bbfu /* DMB ISH */ &&
                (uintptr_t)si->si_addr == (uintptr_t)want_addr &&
                mc->regs[1] == want_val)
                g925v4_form = 1;
            else if (ip[0] == 0xc89ffc28u /* STLR x8,[x1] */ &&
                     (uintptr_t)si->si_addr == (uintptr_t)want_addr &&
                     mc->regs[1] == want_addr &&
                     mc->regs[8] == want_val)
                g925v4_form = 2;
        }
        if (g925v4_form) {
            extern void w64_log_set_force(int); w64_log_set_force(1);
            g925v3_dump(gva3, mc);
            g_g925v3_skips++;
            w64_log("[g925-diag-v3] fault-skip #%d guest_fn=%#llx host_off=%#zx %s base=%#llx off32=%#llx val32=%#llx addr=%p presents=%lu entry-left-unrelocated experimental-not-a-fix",
                    g_g925v3_skips, (unsigned long long)gva3, goff3,
                    g925v4_form == 1 ? "STR x1,[x9,x15]" : "STLR x8,[x1]",
                    (unsigned long long)mc->regs[15],
                    (unsigned long long)mc->regs[9],
                    (unsigned long long)mc->regs[5], si->si_addr,
                    hp_present_count());
            w64_log("[g925-diag-v4] fault-skip #%d form=%s presents=%lu experimental-not-a-fix",
                    g_g925v3_skips,
                    g925v4_form == 1 ? "unaligned-str" : "aligned-stlr",
                    hp_present_count());
            w64_log("[g925-diag-v5] fault-skip #%d form=%s presents=%lu experimental-not-a-fix",
                    g_g925v3_skips,
                    g925v4_form == 1 ? "unaligned-str" : "aligned-stlr",
                    hp_present_count());
            mc->pc += 4;
            return;
        }
    }
#endif
    crash_marker_write(sig);   /* async-safe part first, whatever happens below */
    void *hpc = NULL;
    unsigned long long lr = 0, sp = 0;
#if defined(__aarch64__)
    if (uc) {
        const mcontext_t *mc = &((ucontext_t *)uc)->uc_mcontext;
        hpc = (void *)(uintptr_t)mc->pc;
        lr = (unsigned long long)mc->regs[30];
        sp = (unsigned long long)mc->sp;
    }
#elif defined(__x86_64__)
    if (uc) hpc = (void *)((ucontext_t *)uc)->uc_mcontext.gregs[REG_RIP];
#endif
    Dl_info dli;
    memset(&dli, 0, sizeof dli);
    const char *hsym = (hpc && dladdr(hpc, &dli) && dli.dli_sname) ? dli.dli_sname : "?";
    const char *hobj = (hpc && dli.dli_fname) ? dli.dli_fname : "?";
    uint64_t gva = 0;
    size_t goff = 0;
#ifdef W64_LAZY_JIT
    extern uint64_t w64_jit_lookup_host_pc(size_t host_pc, size_t *off_out);
    if (hpc) gva = w64_jit_lookup_host_pc((size_t)(uintptr_t)hpc, &goff);
#endif
    { extern void w64_log_set_force(int); w64_log_set_force(1); }
    /* g925 diagnostic: stage= names the last startup milestone reached,
     * si_code separates e.g. SEGV_MAPERR (1, unmapped) from SEGV_ACCERR
     * (2, protection), and last_op is this thread's last copy/alloc
     * snapshot -- completed=0 faults inside that call, completed=1 means
     * it returned (last_hostfn alone never proved either). */
    { char op[384];
      w64_g925_format_last_op(op, sizeof op);
      w64_log("[CRASH] stage=%s stage_seq=%u signal %d si_code=%d addr=%p host_pc=%p (%s in %s) lr=%#llx sp=%#llx guest_fn=%#llx+%#zx last_hostfn=%s last_op={%s}",
              w64_g925_last_stage(), w64_g925_stage_seq(),
              sig, si ? si->si_code : 0, si ? si->si_addr : NULL, hpc, hsym, hobj, lr, sp,
              (unsigned long long)gva, goff, w64_current_hostfn(), op); }
    { /* g925-diag-v2 platform + fault-context dump */
      long ps = sysconf(_SC_PAGESIZE);
      unsigned long hwcap = getauxval(AT_HWCAP), hwcap2 = getauxval(AT_HWCAP2);
      w64_log("[g925-diag-v2] presents=%lu pagesize=%ld hwcap=%#lx hwcap2=%#lx",
              hp_present_count(), ps, hwcap, hwcap2);
      if (si && si->si_addr) g925_maps_dump("addr", (uintptr_t)si->si_addr);
      if (hpc) g925_maps_dump("host_pc", (uintptr_t)hpc);
#if defined(__aarch64__)
      if (uc) {
          const mcontext_t *mc = &((ucontext_t *)uc)->uc_mcontext;
          for (int i = 0; i < 31; i += 4)
              w64_log("[g925-diag-v2] x%d=%#llx x%d=%#llx x%d=%#llx x%d=%#llx",
                      i, (unsigned long long)mc->regs[i],
                      i + 1 < 31 ? i + 1 : i, (unsigned long long)mc->regs[i + 1 < 31 ? i + 1 : i],
                      i + 2 < 31 ? i + 2 : i, (unsigned long long)mc->regs[i + 2 < 31 ? i + 2 : i],
                      i + 3 < 31 ? i + 3 : i, (unsigned long long)mc->regs[i + 3 < 31 ? i + 3 : i]);
          if (hpc) {
              const uint32_t *ip = (const uint32_t *)((uintptr_t)hpc & ~(uintptr_t)3);
              w64_log("[g925-diag-v2] host-insn pc-16..pc+16: %08x %08x %08x %08x [%08x] %08x %08x %08x %08x",
                      ip[-4], ip[-3], ip[-2], ip[-1], ip[0], ip[1], ip[2], ip[3], ip[4]);
          }
      }
#endif
    }
#if defined(__aarch64__)
    if (gva == G925V3_GUEST_FN && uc)
        g925v3_dump(gva, &((ucontext_t *)uc)->uc_mcontext);
#endif
#ifdef W64_LAZY_JIT
    { void w64_jit_sync_fault(CPU *c); if (w64_teb) w64_jit_sync_fault(w64_cpu()); }
#endif
    if (w64_teb) w64_backtrace(w64_cpu());
    fflush(stderr);
    _exit(128 + sig);
}

void w64_shutdown(int code)
{
    { extern void w64_log_always(const char*, ...); w64_log_always("[gfx-proof] adreno660-v1 exit %d", code); }
    _exit(code);
}

static void env_from_property(void)
{
    char v[PROP_VALUE_MAX] = "";
    __system_property_get("debug.rottrrecomp.env", v);
    if (!v[0]) return;
    char *save = NULL;
    for (char *t = strtok_r(v, ";", &save); t; t = strtok_r(NULL, ";", &save)) {
        char *eq = strchr(t, '=');
        if (!eq) continue;
        *eq = 0;
        setenv(t, eq + 1, 1);
        /* loggers-off-v1: debug env echo removed */
    }
}

static int g_rc = -1;
static void *game_thread(void *arg)
{
    (void)arg;
    w64_g925_stage_detail("g925-diag-v5-armed",
        "guest_fn=0x14033e5a0 dump=guest-code+blob fault-skip=bounded-512 both-store-forms experimental-not-a-fix");
    w64_g925_stage("game-thread-start");
    if (w64_load(w64_gamedir)) { w64_g925_stage("w64-load-failed"); w64_log("[android] cannot load the game from %s", w64_gamedir); g_rc = 2; return NULL; }
    w64_g925_stage("w64-load-returned");
    g_rc = w64_run_entry();
    { extern void w64_log_always(const char*, ...); w64_log_always("[gfx-proof] adreno660-v1 game returned %d", g_rc); }
    w64_shutdown(g_rc);
    return NULL;
}

static SDL_Window *g_win;
static SDL_AudioStream *g_astream;
static int g_ach = 2;
static pthread_mutex_t g_audio_mu = PTHREAD_MUTEX_INITIALIZER;

static void attach_surface(void)
{
    ANativeWindow *nw = SDL_GetPointerProperty(SDL_GetWindowProperties(g_win), SDL_PROP_WINDOW_ANDROID_WINDOW_POINTER, NULL);
    hp_wsi_set_window(nw);
    /* present-diag-v1 (issue #21): was w64_log (gated off in release);
     * surface identity changes must be visible next to Present lines. */
    w64_log_always("[present-diag] present-diag-v1 surface attach window=%p", (void *)nw);
}

#define WM_ACTIVATEAPP 0x001C
static void clear_held_input(void);   /* defined with the pad state below */
static void stop_hw_rumble(void);

static bool SDLCALL app_lifecycle_watch(void *userdata, SDL_Event *e)
{
    (void)userdata;
    if (e->type == SDL_EVENT_WILL_ENTER_BACKGROUND) {
        /* fix-v1: watchdog dumps/[load] and the 1 kHz GPU sampler pause, and
         * no key/button/stick stays held. Guest threads are NOT suspended:
         * Present already parks in the WSI gate, and freezing guest threads
         * mid-lock is a hang risk for no proven gain. */
        w64_set_backgrounded(1);
        stop_hw_rumble();   /* re2-wiring-v1: no pad rumble in background */
        clear_held_input();
        if (g_astream) {
            SDL_PauseAudioStreamDevice(g_astream);
            SDL_ClearAudioStream(g_astream);
        }
        w64_user32_post_input(WM_ACTIVATEAPP, 0, 0);
        hp_wsi_pause(1, 2000);
        hp_wsi_set_window(NULL);
        if (hp_dxvk_save_pipeline_cache) hp_dxvk_save_pipeline_cache();
        w64_log_always("[present-diag] present-diag-v1 surface detach (paused)");
    } else if (e->type == SDL_EVENT_DID_ENTER_FOREGROUND) {
        w64_set_backgrounded(0);
        attach_surface();
        hp_wsi_pause(0, 0);
        if (g_astream) SDL_ResumeAudioStreamDevice(g_astream);
        w64_user32_post_input(WM_ACTIVATEAPP, 1, 0);
    }
    return true;
}

/* ---- audio: WASAPI -> single smooth SDL3 stereo float stream ---- */
static int g_dev_frames = 1024;
int w64_audio_sink_open(int rate, int channels)
{
    pthread_mutex_lock(&g_audio_mu);
    if (g_astream) {
        pthread_mutex_unlock(&g_audio_mu);
        return 0;
    }
    const char *ll_env = getenv("W64_AUDIO_LL");
    int low_latency = (ll_env && *ll_env) ? atoi(ll_env) : 1;
    SDL_SetHint(SDL_HINT_ANDROID_LOW_LATENCY_AUDIO, low_latency ? "1" : "0");
    SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, low_latency ? "512" : "1024");
    SDL_AudioSpec spec = { SDL_AUDIO_F32, channels, rate };
    g_astream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, NULL, NULL);
    if (!g_astream && low_latency) {
        low_latency = 0;
        SDL_SetHint(SDL_HINT_ANDROID_LOW_LATENCY_AUDIO, "0");
        SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, "1024");
        g_astream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, NULL, NULL);
    }
    if (!g_astream) {
        w64_log("[android] audio: %s", SDL_GetError());
        pthread_mutex_unlock(&g_audio_mu);
        return -1;
    }
    g_ach = channels;
    SDL_AudioSpec dev_spec = { 0 };
    int dev_frames = 0;
    SDL_AudioDeviceID dev_id = SDL_GetAudioStreamDevice(g_astream);
    if (dev_id && SDL_GetAudioDeviceFormat(dev_id, &dev_spec, &dev_frames) && dev_frames > 0)
        g_dev_frames = dev_frames;
    w64_log("[android] audio opened: driver=%s dev=%dHz %dch frames=%d (req=%dHz %dch) ll=%d",
            SDL_GetCurrentAudioDriver() ? SDL_GetCurrentAudioDriver() : "?",
            dev_spec.freq, dev_spec.channels, g_dev_frames, rate, channels, low_latency);
    SDL_ResumeAudioStreamDevice(g_astream);
    pthread_mutex_unlock(&g_audio_mu);
    return 0;
}
void w64_audio_sink_write(const float *frames, int n) { if (g_astream) SDL_PutAudioStreamData(g_astream, frames, n * g_ach * (int)sizeof(float)); }
int w64_audio_sink_queued(void) { return g_astream ? SDL_GetAudioStreamQueued(g_astream) / (g_ach * (int)sizeof(float)) : 0; }
int w64_audio_sink_dev_frames(void) { return g_dev_frames; }

/* ---- gamepads -> XInput pad 0 (up to 4 SDL hardware gamepads merged + on-screen PadView) ---- */
#define MAX_HW_PADS 4
typedef struct { uint16_t buttons; uint8_t lt, rt; int16_t lx, ly, rx, ry; } pad_state_t;
static SDL_Gamepad *g_pads[MAX_HW_PADS];
static pad_state_t  g_hw_pads[MAX_HW_PADS];
static pad_state_t  g_vpad;
static pthread_mutex_t g_pad_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_sw, g_sh;

static int is_phantom_gamepad_name(const char *name)
{
    if (!name || !*name) return 0;
    static const char *const kBad[] = {
        "uinput-fpc", "fingerprint", "fpc", "goodix", "gpio-keys", "touchscreen",
        "synaptics", "focaltech", "atmel", "elan", "sensor", "virtual", "qwerty"
    };
    for (size_t i = 0; i < sizeof kBad / sizeof kBad[0]; i++) {
        if (strcasestr(name, kBad[i])) return 1;
    }
    return 0;
}

static int16_t pick_axis(int16_t a, int16_t b)
{
    int aa = a < 0 ? -(int)a : (int)a;
    int bb = b < 0 ? -(int)b : (int)b;
    return bb > aa ? b : a;
}

static void pad_publish(void)
{
    { static int logged; if (!logged) { logged = 1;
        w64_log("[xinput] pad 0 connected (touch + hardware merged): %s VID=%04x PID=%04x subtype=GAMEPAD",
                W64_PAD_NAME, W64_PAD_VID, W64_PAD_PID); } }
    pthread_mutex_lock(&g_pad_mu);
    pad_state_t hw = { 0 };
    for (int i = 0; i < MAX_HW_PADS; i++) {
        if (!g_pads[i]) continue;
        hw.buttons |= g_hw_pads[i].buttons;
        if (g_hw_pads[i].lt > hw.lt) hw.lt = g_hw_pads[i].lt;
        if (g_hw_pads[i].rt > hw.rt) hw.rt = g_hw_pads[i].rt;
        hw.lx = pick_axis(hw.lx, g_hw_pads[i].lx);
        hw.ly = pick_axis(hw.ly, g_hw_pads[i].ly);
        hw.rx = pick_axis(hw.rx, g_hw_pads[i].rx);
        hw.ry = pick_axis(hw.ry, g_hw_pads[i].ry);
    }
    #define PICK(f) (g_vpad.f ? g_vpad.f : hw.f)
    w64_xinput_set(0, 1, hw.buttons | g_vpad.buttons,
                   hw.lt > g_vpad.lt ? hw.lt : g_vpad.lt,
                   hw.rt > g_vpad.rt ? hw.rt : g_vpad.rt,
                   PICK(lx), PICK(ly), PICK(rx), PICK(ry));
    #undef PICK
    pthread_mutex_unlock(&g_pad_mu);
}

static uint16_t xbutton(int b)
{
    switch (b) {
    case SDL_GAMEPAD_BUTTON_SOUTH: return 0x1000; case SDL_GAMEPAD_BUTTON_EAST: return 0x2000;
    case SDL_GAMEPAD_BUTTON_WEST: return 0x4000; case SDL_GAMEPAD_BUTTON_NORTH: return 0x8000;
    case SDL_GAMEPAD_BUTTON_BACK: return 0x20; case SDL_GAMEPAD_BUTTON_START: return 0x10;
    case SDL_GAMEPAD_BUTTON_LEFT_STICK: return 0x40; case SDL_GAMEPAD_BUTTON_RIGHT_STICK: return 0x80;
    case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: return 0x100; case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: return 0x200;
    case SDL_GAMEPAD_BUTTON_DPAD_UP: return 0x1; case SDL_GAMEPAD_BUTTON_DPAD_DOWN: return 0x2;
    case SDL_GAMEPAD_BUTTON_DPAD_LEFT: return 0x4; case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: return 0x8;
    }
    return 0;
}

static int16_t inv(int16_t v) { return v == -32768 ? 32767 : (int16_t)-v; }

/* hw-pad-xinput-only-v1: a hardware pad is XInput bits/axes ONLY.
 * The old hw_pad_key() keyboard mirror (A/Menu=Enter B=Esc X=R Y=Tab
 * LB=Q RB=E LS=Shift RS=C View=M) made one press do two jobs on device
 * 2026-12-15: holding B to swim faster also sent Esc (pause menu), Y to
 * kick a wall also sent Tab (map). No exception is needed: the NxApp
 * launcher is auto-Enter pulsed in user32.c, and the game itself polls
 * XInput (Xbox prompts, pad menus). Touch NAV keeps its own Enter/Esc. */

static void clear_held_input(void)
{
    pthread_mutex_lock(&g_pad_mu);
    memset(&g_vpad, 0, sizeof g_vpad);
    memset(g_hw_pads, 0, sizeof g_hw_pads);
    pthread_mutex_unlock(&g_pad_mu);
    w64_user32_clear_input();
    pad_publish();   /* XInput pad 0 neutral */
}

static int find_pad_slot(SDL_JoystickID id)
{
    for (int i = 0; i < MAX_HW_PADS; i++)
        if (g_pads[i] && SDL_GetGamepadID(g_pads[i]) == id) return i;
    return -1;
}

static void gamepad_event(const SDL_Event *e)
{
    switch (e->type) {
    case SDL_EVENT_GAMEPAD_ADDED: {
        const char *gname = SDL_GetGamepadNameForID(e->gdevice.which);
        if (is_phantom_gamepad_name(gname)) {
            w64_log("[android] ignoring phantom OEM gamepad '%s'", gname ? gname : "?");
            return;
        }
        if (find_pad_slot(e->gdevice.which) >= 0) return;
        for (int i = 0; i < MAX_HW_PADS; i++) {
            if (!g_pads[i]) {
                SDL_Gamepad *p = SDL_OpenGamepad(e->gdevice.which);
                if (p) {
                    const char *nm = SDL_GetGamepadName(p);
                    if (is_phantom_gamepad_name(nm)) {
                        w64_log("[android] closing phantom OEM gamepad '%s'", nm ? nm : "?");
                        SDL_CloseGamepad(p);
                        return;
                    }
                    pthread_mutex_lock(&g_pad_mu);
                    g_pads[i] = p;
                    memset(&g_hw_pads[i], 0, sizeof g_hw_pads[i]);
                    pthread_mutex_unlock(&g_pad_mu);
                    w64_log("[android] gamepad[%d] '%s' opened (merged -> XInput 0)", i, nm ? nm : "?");
                }
                break;
            }
        }
        break;
    }
    case SDL_EVENT_GAMEPAD_REMOVED: {
        int s = find_pad_slot(e->gdevice.which);
        if (s >= 0) {
            pthread_mutex_lock(&g_pad_mu);
            SDL_RumbleGamepad(g_pads[s], 0, 0, 0);
            SDL_CloseGamepad(g_pads[s]);
            g_pads[s] = NULL;
            memset(&g_hw_pads[s], 0, sizeof g_hw_pads[s]);
            pthread_mutex_unlock(&g_pad_mu);
        }
        break;
    }
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN: case SDL_EVENT_GAMEPAD_BUTTON_UP: {
        int s = find_pad_slot(e->gbutton.which);
        if (s < 0) return;
        uint16_t m = xbutton(e->gbutton.button);
        pthread_mutex_lock(&g_pad_mu);
        if (e->gbutton.down) g_hw_pads[s].buttons |= m; else g_hw_pads[s].buttons &= (uint16_t)~m;
        pthread_mutex_unlock(&g_pad_mu);
        { static unsigned n; if (m && n++ < 256)
            w64_log("[input] hw-pad-xinput-only-v1 bit=%#x down=%d (no keyboard mirror)", m, e->gbutton.down ? 1 : 0); }
        break;
    }
    case SDL_EVENT_GAMEPAD_AXIS_MOTION: {
        int s = find_pad_slot(e->gaxis.which);
        if (s < 0) return;
        int16_t v = e->gaxis.value;
        pthread_mutex_lock(&g_pad_mu);
        switch (e->gaxis.axis) {
        case SDL_GAMEPAD_AXIS_LEFTX: g_hw_pads[s].lx = v; break;
        case SDL_GAMEPAD_AXIS_LEFTY: g_hw_pads[s].ly = inv(v); break;
        case SDL_GAMEPAD_AXIS_RIGHTX: g_hw_pads[s].rx = v; break;
        case SDL_GAMEPAD_AXIS_RIGHTY: g_hw_pads[s].ry = inv(v); break;
        case SDL_GAMEPAD_AXIS_LEFT_TRIGGER: g_hw_pads[s].lt = (uint8_t)(v > 0 ? v >> 7 : 0); break;
        case SDL_GAMEPAD_AXIS_RIGHT_TRIGGER: g_hw_pads[s].rt = (uint8_t)(v > 0 ? v >> 7 : 0); break;
        }
        pthread_mutex_unlock(&g_pad_mu);
        break;
    }
    default: return;
    }
    pad_publish();
}

static void stop_hw_rumble(void)
{
    pthread_mutex_lock(&g_pad_mu);
    for (int i = 0; i < MAX_HW_PADS; i++)
        if (g_pads[i]) SDL_RumbleGamepad(g_pads[i], 0, 0, 0);
    pthread_mutex_unlock(&g_pad_mu);
}

/* re2-wiring-v1: external mouse. SDL positions are already RENDER pixels
 * (SDLSurface maps view -> render size, upscale-v1), so this only clamps
 * and forwards: cursor pos + WM_MOUSEMOVE + raw input, buttons, wheel.
 * Touch-synthesized and pen mouse ids are ignored (touch is the pad). */
static int mouse_is_real(SDL_MouseID which)
{
    if (which == SDL_TOUCH_MOUSEID) return 0;
#ifdef SDL_PEN_MOUSEID
    if (which == SDL_PEN_MOUSEID) return 0;
#endif
    return 1;
}
static int clampi(int v, int hi) { return v < 0 ? 0 : hi > 0 && v >= hi ? hi - 1 : v; }
static void mouse_event(const SDL_Event *e)
{
    static int logged;
    if (e->type == SDL_EVENT_MOUSE_MOTION) {
        if (!mouse_is_real(e->motion.which)) return;
        if (!__atomic_exchange_n(&logged, 1, __ATOMIC_RELAXED))
            w64_log_error("[input] re2-wiring-v1 external mouse id=%u render=%dx%d",
                          (unsigned)e->motion.which, g_sw, g_sh);
        w64_user32_mouse_move(clampi((int)e->motion.x, g_sw),
                              clampi((int)e->motion.y, g_sh),
                              (int)e->motion.xrel, (int)e->motion.yrel);
    } else if (e->type == SDL_EVENT_MOUSE_BUTTON_DOWN ||
               e->type == SDL_EVENT_MOUSE_BUTTON_UP) {
        if (!mouse_is_real(e->button.which)) return;
        w64_user32_mouse_pos(clampi((int)e->button.x, g_sw),
                             clampi((int)e->button.y, g_sh));
        int vk = e->button.button == SDL_BUTTON_RIGHT ? 2
               : e->button.button == SDL_BUTTON_MIDDLE ? 4
               : e->button.button == SDL_BUTTON_X1 ? 5
               : e->button.button == SDL_BUTTON_X2 ? 6 : 1;
        w64_user32_mouse_button(vk, e->button.down ? 1 : 0);
    } else if (e->type == SDL_EVENT_MOUSE_WHEEL) {
        if (!mouse_is_real(e->wheel.which)) return;
        float y = e->wheel.y;
        if (e->wheel.direction == SDL_MOUSEWHEEL_FLIPPED) y = -y;
        w64_user32_mouse_wheel((int)(y * 120.0f));
    }
}

JNIEXPORT void JNICALL Java_com_rottr_android_RottrActivity_nativeSetPad(JNIEnv *env, jclass cls, jint buttons, jint lt, jint rt,
                                                                       jint lx, jint ly, jint rx, jint ry)
{
    (void)env; (void)cls;
    { static int prev_buttons, prev_lt, prev_rt, logged;
      if (!logged) { logged = 1; w64_log("[input] native-touch-v2 always-on=1 touch pad active"); }
      if (buttons != prev_buttons || lt != prev_lt || rt != prev_rt) {
        prev_buttons = buttons; prev_lt = lt; prev_rt = rt;
        w64_log("[input] native-touch-v2 buttons=%#x lt=%d rt=%d", buttons, lt, rt); } }
    pthread_mutex_lock(&g_pad_mu);
    g_vpad.buttons = (uint16_t)buttons; g_vpad.lt = (uint8_t)lt; g_vpad.rt = (uint8_t)rt;
    g_vpad.lx = (int16_t)lx; g_vpad.ly = (int16_t)ly; g_vpad.rx = (int16_t)rx; g_vpad.ry = (int16_t)ry;
    pthread_mutex_unlock(&g_pad_mu);
    pad_publish();
}

static void *tap_thread(void *arg)
{
    uint64_t packed = (uint64_t)(uintptr_t)arg;
    int px = (int)(uint32_t)(packed & 0xFFFFFFFFu);
    int py = (int)(uint32_t)(packed >> 32);
    w64_user32_click(px, py);
    return NULL;
}

JNIEXPORT void JNICALL Java_com_rottr_android_RottrActivity_nativeTap(JNIEnv *env, jclass cls, jfloat x, jfloat y)
{
    (void)env; (void)cls;
    int px = (int)(x * (float)(g_sw > 0 ? g_sw : 1280));
    int py = (int)(y * (float)(g_sh > 0 ? g_sh : 720));
    uint64_t packed = (uint64_t)(uint32_t)px | ((uint64_t)(uint32_t)py << 32);
    pthread_t th;
    if (pthread_create(&th, NULL, tap_thread, (void *)(uintptr_t)packed) == 0) pthread_detach(th);
}


extern void w64_jit_stats(uint64_t *compiled_out, uint64_t *cached_out) __attribute__((weak));
extern uint64_t hp_native_present_count(void) __attribute__((weak));
extern void hp_frame_stats(uint64_t *frames, uint64_t *interval_us, int64_t *age_ms) __attribute__((weak));

JNIEXPORT jlongArray JNICALL Java_com_rottr_android_RottrActivity_nativeBootStats(JNIEnv *env, jclass cls)
{
    (void)cls;
    uint64_t comp = 0, cached = 0;
    if (w64_jit_stats) w64_jit_stats(&comp, &cached);
    uint64_t presents = hp_native_present_count ? hp_native_present_count() : 0;
    jlong vals[3] = { (jlong)comp, (jlong)cached, (jlong)presents };
    jlongArray out = (*env)->NewLongArray(env, 3);
    if (out) (*env)->SetLongArrayRegion(env, out, 0, 3, vals);
    return out;
}


/* GPU busy % for the HUD. kgsl sysfs load nodes are blocked for apps on the
 * test device (Redmi Turbo 4 Pro / Adreno 825), so sample the KGSL memstore
 * instead, the approach Winlator Ludashi 5.0 / Bannerlator use (proven in the
 * ROTTR port on this device: 73-95% under load): any client may map the
 * memstore read-only (KGSL_PROP_DEVICE_SHADOW); each context entry holds
 * start/end-of-pipe timestamps, start != end means work is on the GPU.
 * A 1 ms sampler thread turns that into a busy share. -1 when unavailable. */
struct kgsl_shadowprop { unsigned long gpuaddr; size_t size; unsigned int flags; };
struct kgsl_getproperty { unsigned int type; void *value; size_t sizebytes; };
static _Atomic uint64_t g_gpu_busy_samples, g_gpu_samples;
static _Atomic int g_gpu_sampler_state; /* 0 untried, 1 running, -1 unavailable */

static void *gpu_sampler_thread(void *arg)
{
    (void)arg;
    int fd = open("/dev/kgsl-3d0", O_RDWR | O_CLOEXEC);
    if (fd < 0) { atomic_store(&g_gpu_sampler_state, -1); return NULL; }
    struct kgsl_shadowprop shadow = {0};
    struct kgsl_getproperty prop = { 2 /* KGSL_PROP_DEVICE_SHADOW */, &shadow, sizeof(shadow) };
    if (ioctl(fd, _IOWR(0x09, 0x02, struct kgsl_getproperty), &prop) != 0 || shadow.size == 0) {
        close(fd); atomic_store(&g_gpu_sampler_state, -1); return NULL;
    }
    void *map = mmap(NULL, shadow.size, PROT_READ, MAP_SHARED, fd, (off_t)shadow.gpuaddr);
    if (map == MAP_FAILED) {
        close(fd); atomic_store(&g_gpu_sampler_state, -1); return NULL;
    }
    /* Entries are 10 words; word 0 = start-of-pipe, word 2 = end-of-pipe.
     * Ringbuffer entries sit at the end; context entries below them
     * (hardware-scheduled gen8 kernels only write the context entries). */
    const size_t entry_words = 10;
    const size_t entries = shadow.size / (entry_words * sizeof(uint32_t));
    if (entries < 8) { atomic_store(&g_gpu_sampler_state, -1); return NULL; }
    const volatile uint32_t *mem = (const volatile uint32_t *)map;
    const size_t first_ring = entries - 6;
    int live[96];
    int n_live = 0, until_scan = 0;
    for (;;) {
        if (w64_backgrounded()) {
            /* fix-v1: 1000 samples/s for a HUD nobody can see. Samples are
             * not counted while backgrounded, so the first HUD read after
             * resume measures foreground only (it needs >=50 new samples). */
            struct timespec bg = { 0, 250000000 };
            nanosleep(&bg, NULL);
            continue;
        }
        if (until_scan-- <= 0) {
            n_live = 0;
            for (size_t id = 1; id < entries && n_live < 96; id++) {
                const volatile uint32_t *e = mem + id * entry_words;
                if (e[0] != 0 || id >= first_ring) live[n_live++] = (int)id;
            }
            until_scan = 40; /* 5 ms samples: same ~200 ms context rescan */
        }
        int busy = 0;
        for (int i = 0; i < n_live; i++) {
            const volatile uint32_t *e = mem + (size_t)live[i] * entry_words;
            if (e[0] != e[2]) { busy = 1; break; }
        }
        if (busy) atomic_fetch_add_explicit(&g_gpu_busy_samples, 1, memory_order_relaxed);
        atomic_fetch_add_explicit(&g_gpu_samples, 1, memory_order_relaxed);
        struct timespec ts = { 0, 5000000 }; /* 5 ms: ~100 samples per 500 ms HUD poll, 5x fewer wakeups than 1 kHz */
        nanosleep(&ts, NULL);
    }
    return NULL;
}

static int gpu_busy_percent(void)
{
    int expected = 0;
    if (atomic_compare_exchange_strong(&g_gpu_sampler_state, &expected, 1)) {
        pthread_t th;
        if (pthread_create(&th, NULL, gpu_sampler_thread, NULL) == 0) pthread_detach(th);
        else atomic_store(&g_gpu_sampler_state, -1);
    }
    if (atomic_load(&g_gpu_sampler_state) < 0) return -1;
    static uint64_t last_busy, last_samples;
    uint64_t busy = atomic_load_explicit(&g_gpu_busy_samples, memory_order_relaxed);
    uint64_t samples = atomic_load_explicit(&g_gpu_samples, memory_order_relaxed);
    uint64_t d = samples - last_samples;
    if (d < 50) return -1;
    int pct = (int)((busy - last_busy) * 100 / d);
    last_busy = busy;
    last_samples = samples;
    return pct;
}

extern void rottr_winfg_stats(uint64_t *input, uint64_t *output, int *state);
/* HUD stats: {frames, EMA frame interval us, age of last present ms, GPU busy % (-1 = n/a),
 * winfg-v1 measured input presents, measured output presents, FG state 0/1/2} */
JNIEXPORT jlongArray JNICALL Java_com_rottr_android_RottrActivity_nativeHudStats(JNIEnv *env, jclass cls)
{
    (void)cls;
    uint64_t frames = 0, interval_us = 0;
    int64_t age_ms = -1;
    if (hp_frame_stats) hp_frame_stats(&frames, &interval_us, &age_ms);
    uint64_t fg_in = 0, fg_out = 0; int fg_state = 0;
    rottr_winfg_stats(&fg_in, &fg_out, &fg_state);
    jlong vals[7] = { (jlong)frames, (jlong)interval_us, (jlong)age_ms, (jlong)gpu_busy_percent(),
                      (jlong)fg_in, (jlong)fg_out, (jlong)fg_state };
    jlongArray out = (*env)->NewLongArray(env, 7);
    if (out) (*env)->SetLongArrayRegion(env, out, 0, 7, vals);
    return out;
}


/* re2-wiring-v1: uncalled nativeLook/nativeMouseButton/nativeInputContext/
 * nativeHudBadge JNI deleted (zero Java callers; mouse is the SDL loop). */

/* rumble-v1: the activity polls this every 25 ms on the main looper --
 * atomic loads and the amplitude mapping, nothing else -- so guest
 * threads never attach to the JVM or block on the Vibrator service. */
JNIEXPORT jint JNICALL Java_com_rottr_android_RottrActivity_nativeRumbleAmplitude(JNIEnv *env, jclass cls)
{
    (void)env; (void)cls;
    int amp = w64_rumble_current_amplitude();   /* counters either way */
    /* re2-wiring-v1: a real hardware pad rumbles itself (heavy-only
     * motor speeds, renewed by this 25 ms poll) and the phone stays
     * silent; no pad = the proven phone vibrator path unchanged. */
    uint16_t left, right;
    w64_rumble_current_motors(&left, &right);
    int hw = 0;
    pthread_mutex_lock(&g_pad_mu);
    for (int i = 0; i < MAX_HW_PADS; i++)
        if (g_pads[i]) {
            hw = 1;
            SDL_RumbleGamepad(g_pads[i], left, right,
                              (left || right) ? 100 : 0);
        }
    pthread_mutex_unlock(&g_pad_mu);
    if (hw && (left || right)) {
        static int logged;
        if (!__atomic_exchange_n(&logged, 1, __ATOMIC_RELAXED))
            w64_log_error("[rumble] re2-wiring-v1 physical-pad rumble left=%u right=%u (phone silent)",
                          left, right);
    }
    return hw ? 0 : amp;
}

/* rumble-v1 init marker into runtime.log (the log the user returns), not
 * just logcat: proves the build, the vibrator and amplitude support. */
JNIEXPORT void JNICALL Java_com_rottr_android_RottrActivity_nativeRumbleInit(JNIEnv *env, jclass cls,
                                                                             jint present, jint amplitude, jint sdk)
{
    (void)env; (void)cls;
    w64_log_error("[rumble] rumble-v3 heavy-only threshold=128 vibrator=%d amplitude-control=%d sdk=%d poll=25ms sources=xinput+wgi",
                  (int)present, (int)amplitude, (int)sdk);
}

/* touch-gamepad-hide-v1: Java input-device classification into
 * runtime.log (the exported log), not only logcat. Sparse event
 * lines only: start, add/remove/change, resume, focus gained. */
JNIEXPORT void JNICALL Java_com_rottr_android_RottrActivity_nativeTouchLog(JNIEnv *env, jclass cls, jstring line)
{
    (void)cls;
    if (!line) return;
    const char *s = (*env)->GetStringUTFChars(env, line, NULL);
    if (s) {
        w64_log_error("%s", s);
        (*env)->ReleaseStringUTFChars(env, line, s);
    }
}

JNIEXPORT void JNICALL Java_com_rottr_android_RottrActivity_nativeKey(JNIEnv *env, jclass cls, jint vk, jboolean down)
{
    (void)env; (void)cls;
    w64_log("[input] nativeKey vk=%#x down=%d", vk, down ? 1 : 0);
    if (vk) w64_user32_key((int)vk, down ? 1 : 0);
}

static int vk_from_scancode(int sc)
{
    if (sc >= 4 && sc <= 29) return 'A' + (sc - 4);
    if (sc >= 30 && sc <= 38) return '1' + (sc - 30);
    if (sc == 39) return '0';
    if (sc >= 58 && sc <= 69) return 0x70 + (sc - 58);
    switch (sc) {
    case 40: return 0x0D; case 41: return 0x1B; case 42: return 0x08; case 43: return 0x09; case 44: return 0x20;
    case 45: return 0xBD; case 46: return 0xBB; case 47: return 0xDB; case 48: return 0xDD; case 49: return 0xDC;
    case 51: return 0xBA; case 52: return 0xDE; case 53: return 0xC0; case 54: return 0xBC; case 55: return 0xBE;
    case 56: return 0xBF; case 57: return 0x14;
    case 73: return 0x2D; case 74: return 0x24; case 75: return 0x21; case 76: return 0x2E; case 77: return 0x23;
    case 78: return 0x22; case 79: return 0x27; case 80: return 0x25; case 81: return 0x28; case 82: return 0x26;
    case 224: case 228: return 0x11;
    case 225: case 229: return 0x10;
    case 226: case 230: return 0x12;
    }
    return 0;
}

static void key(const SDL_KeyboardEvent *k)
{
    int vk = vk_from_scancode(k->scancode);
    if (vk) w64_user32_key(vk, k->type == SDL_EVENT_KEY_DOWN);
}

static void mkdirs(const char *path)
{
    char buf[1400];
    snprintf(buf, sizeof buf, "%s", path);
    for (char *p = buf + 1; *p; p++) {
        if (*p == '/') { *p = '\0'; mkdir(buf, 0777); *p = '/'; }
    }
    mkdir(buf, 0777);
}

#ifdef ROTTR_DXVK19
/* a6xx-conservative-v1 (issue #1, Adreno 660 black screen, libmain19
 * ONLY -- the modern backend and every 7xx/8xx phone keep today's exact
 * settings). CI55 evidence: bundled Turnip loads, device/swapchain/first
 * frames succeed, then the game stalls with CPU/GPU near idle waiting on
 * one unnamed thread. Cause is unproven; what IS proven in
 * gfx/dxvk/prepare.py is that the 1.9 backend runs this phone on defaults
 * tuned on a much newer Adreno, none of them upstream DXVK behaviour:
 *   HP_DXVK_NO_ROBUST    unset = robustBuffer/ImageAccess OFF on Android
 *                        ("0" is the value that re-enables the bounds
 *                        checks: hpNoRobust = empty || != "0")
 *   HP_DXVK_TBDR_OPT     default 1 = deferred-clear selection, store-op
 *                        none, fullscreen-overwrite dont-care, and the
 *                        RP-safe deferred implicit flush derived from it
 *   HP_DXVK_RP_OPT       default 2 = self-subpass dependency omitted and
 *                        external dependency stages narrowed
 *   HP_DXVK_IMPLICIT_FLUSH set to 0 above = no timer-driven flush at a
 *                        render-target change
 *   HP_DXVK_EDS          unset = VK_EXT_extended_dynamic_state kept
 *                        ("0" disables the extension)
 * On Adreno 6xx only, all five go back to the conservative upstream
 * behaviour before any DXVK device exists. This is barriers / robust
 * access / submission boundaries, NOT graphics quality: resolution,
 * preset, textures and effects are untouched, and async pipeline
 * compilation stays on (disabling it would confound the test and add
 * hitches; inflight-v1 names a pipeline-cache lock if that is the wait).
 * overwrite=1 so the HP_DXVK_IMPLICIT_FLUSH=0 default above cannot win.
 * Detection mirrors vk_driver.cpp isTurnipAutoGpu: "adreno", then the
 * first digit after it ('6' = 6xx), so "Adreno (TM) 660" and
 * "Adreno660v2" both match and 7xx/8xx never do. */
static void a6xx_conservative_profile(void)
{
    const char *gpu = rottrGetDetectedGpu();
    if (!gpu) return;
    const char *p = strcasestr(gpu, "adreno");
    if (!p) return;
    for (p += 6; *p && (*p < '0' || *p > '9'); p++) {}
    if (*p != '6') return;
    setenv("HP_DXVK_NO_ROBUST", "0", 1);
    setenv("HP_DXVK_TBDR_OPT", "0", 1);
    setenv("HP_DXVK_RP_OPT", "0", 1);
    setenv("HP_DXVK_IMPLICIT_FLUSH", "0", 1); /* a6xx-v2: CI56 flush=1 stalled earlier (11 vs 36 presents) in OMSetRenderTargets, whose first step is FlushImplicit */
    setenv("HP_DXVK_EDS", "0", 1);
    /* a6xx-v3 (issue #1, CI62 660 + CI62 650 logs): both phones stall at
     * 11 presents with the render thread blocked inside UpdateSubresource
     * (DeviceContext slot 48, seq unchanged across dumps) while the OMSet
     * stage counters are balanced 284/284 -- the render-target flush is
     * exonerated. The first step of UpdateSubresource is FlushImplicit,
     * an optional optimisation flush; skip it (and ExecuteCommandList's)
     * on 6xx. dxvk-stage-v2 counters below name whether the stall then
     * moves into the base update itself. */
    setenv("HP_DXVK_FULL_NO_IFLUSH", "1", 1);
    /* a6xx-v4 (issue #1 CI65 650): first Present OK, then DEVICE_RESET;
     * clean install was async-compiling pipelines. Disable async on 6xx
     * only; device-reset-v1 capture names the reason if it still resets. */
    setenv("DXVK_ASYNC", "0", 1);
    w64_log_always("[gfx-proof] a6xx-conservative-v4 robust=on tbdr=0 rp-opt=0 implicit-flush=0 full-no-iflush=1 eds=0 async=0 gpu=%s", gpu);
    /* a6xx-waitlog-v1 (issues #1/#17, DIAGNOSTIC logging only): one armed
     * line with the exact driver identity, before any DXVK device exists,
     * so even a pre-Present exit (#17: 642L exits ~2 s after AOT) proves
     * which driver was actually loaded. Present enter/exit timing is in
     * gfx/hp_d3d11.cpp; wait reasons in the core.c freeze dump. */
    w64_log_always("[waitlog] a6xx-waitlog-v1 armed gpu=%s driver=%s driver-mode=%s driver-name=%s",
                   gpu,
                   rottrGetVulkanDriverSummary() ? rottrGetVulkanDriverSummary() : "?",
                   getenv("ROTTR_VK_DRIVER") ? getenv("ROTTR_VK_DRIVER") : "?",
                   getenv("ROTTR_VK_DRIVER_NAME") ? getenv("ROTTR_VK_DRIVER_NAME") : "-");
}
#endif

__attribute__((visibility("default"))) int SDL_main(int argc, char *argv[])
{
    env_from_property();
    snprintf(w64_gamedir, sizeof w64_gamedir, "%s", argc > 1 ? argv[1] : "/sdcard/Android/data/com.rottr.android/files/game");
    snprintf(w64_userdir, sizeof w64_userdir, "%s", argc > 2 ? argv[2] : "/sdcard/Android/data/com.rottr.android/files/user");
    mkdir(w64_userdir, 0777);
    { extern void rottr_reg_defaults(void); rottr_reg_defaults(); } /* real registry.dat, now that userdir is known */
    session_init();   /* crash.txt = no-crash for THIS session, before anything can fault */
    /* g925 diagnostic: open runtime.log before the first [g925-stage] line
     * (driver/SDL stages used to predate W64_LOGFILE and only reached
     * logcat/stderr, never the exported log). Append with separator instead
     * of unlink: keep the previous launch. */
    {
        char logp[1200];
        snprintf(logp, sizeof logp, "%s/runtime.log", w64_userdir);
        FILE *lf = fopen(logp, "a");
        if (lf) { fputs("===== launch =====\n", lf); fclose(lf); }
        setenv("W64_LOGFILE", logp, 0);
    }
    { char d[128]; snprintf(d, sizeof d, "session=%s", g_session);
      w64_g925_stage_detail("sdl-main-enter", d); }
    /* dxvk-modern-v1: 3.2.1 has no DXVK_STATE_CACHE_PATH (that was
     * 1.9); its shader cache is DXVK_SHADER_CACHE_PATH, set by Java
     * to the versioned per-driver dxvk321 namespace. Log level info
     * because device compatibility ("Found device" / "Skipping:
     * <reason>") is Logger::info in 3.2.1 and must be visible in
     * the exported log on the first device test; hp_dxvk_log
     * forwards the sparse identity/compat/presenter info lines plus
     * warn/error, so gameplay does not flush shader chatter.
     * GPU profiler dropped in this build (it was DXVK-1.9-internal),
     * so no HP_GPU_PROF default and no 1-in-300 hitch. */
#ifdef ROTTR_DXVK19
    setenv("DXVK_STATE_CACHE_PATH", w64_userdir, 0);
    setenv("DXVK_LOG_PATH", w64_userdir, 0);
    setenv("DXVK_LOG_LEVEL", "none", 0); /* loggers-off-v1 */
    /* loggers-off-v1: no HP_GPU_PROF default (opt-in only) */
    setenv("HP_DXVK_IMPLICIT_FLUSH", "0", 0);
#else
    setenv("DXVK_SHADER_CACHE_PATH", w64_userdir, 0);
    setenv("DXVK_LOG_PATH", w64_userdir, 0);
    setenv("DXVK_LOG_LEVEL", "none", 0); /* loggers-off-v1 */
    setenv("ROTTR_DXVK_EXE_PATH", "ROTTR/ROTTR.exe", 0);
#endif
    {
        const char *mcache_env = getenv("ROTTR_MESA_CACHE_DIR");
        char mcache[1200];
        if (mcache_env && *mcache_env)
            snprintf(mcache, sizeof mcache, "%s", mcache_env);
        else
            snprintf(mcache, sizeof mcache, "%s/mesa_cache", w64_userdir);
        mkdirs(mcache);
        setenv("MESA_SHADER_CACHE_DIR", mcache, 0);
        setenv("XDG_CACHE_HOME", mcache, 0);
    }
    /* lowram-v1 (issue #22): explicit on every launch, before any
     * driver/DXVK init, so a stale env can never enable the caps.
     * HP_DXVK_CHUNK_MB is the 1.9 allocator chunk (prepare.py, 32 MiB
     * default; 3.2.1 has no equivalent knob). The Mesa cap bounds the
     * on-disk shader cache only; neither DXVK backend exposes a
     * state/shader-cache size cap, so none is claimed. */
    {
        const char *lre = getenv("W64_LOWRAM");
        int lowram_env = lre && !strcmp(lre, "1");
        setenv("HP_DXVK_CHUNK_MB", lowram_env ? "16" : "32", 0); /* debug property still wins; proof line prints actual */
        if (lowram_env) setenv("MESA_SHADER_CACHE_MAX_SIZE", "128M", 0);
    }
    /* HP_DXVK_IMPLICIT_FLUSH was a 1.9 local patch; 3.2.1 dynamic
     * rendering owns its own submission boundaries. */
    {
        char errp[1200];
        snprintf(errp, sizeof errp, "%s/stderr.log", w64_userdir);
        /* Append, never truncate: a second launch in the same export
         * window used to erase the first launch's evidence (2026-12-13
         * log: two launches, only the second one's marker survived). */
        if (freopen(errp, "a", stderr)) setvbuf(stderr, NULL, _IOLBF, 0);
    }
    fprintf(stderr, "===== launch =====\n[core] core-only-v1 load-v1 hang-v2 fix=fix-v1 loggers-off-v2 adreno660-v1=bundled-turnip-extract+sparse-proof stall-watch-v1=default-sparse session=%s (invalid semaphore rejected like Windows, full harvest)\n", g_session);
    fflush(stderr);
    /* Boot verbose until first Present (core.c); freeze watchdog stays armed after. */
    {
        static uint8_t altstack[1 << 16];
        stack_t ss = { .ss_sp = altstack, .ss_size = sizeof altstack };
        sigaltstack(&ss, NULL);
        struct sigaction sa;
        memset(&sa, 0, sizeof sa);
        sa.sa_sigaction = on_fault;
        sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
        sigaction(SIGSEGV, &sa, NULL);
        sigaction(SIGBUS, &sa, NULL);
        sigaction(SIGILL, &sa, NULL);
        sigaction(SIGFPE, &sa, NULL);
        sigaction(SIGABRT, &sa, NULL);
    }
    /* runtime.log + W64_LOGFILE were set up right after session_init. */
    if (getenv("W64_TRACE")) w64_trace = atoi(getenv("W64_TRACE"));
    { extern int g_eh_trace; if (getenv("W64_EH_TRACE")) g_eh_trace = 1; }
    if (chdir(w64_gamedir)) {}

    /* Load selected Vulkan driver (Auto Adreno-6xx Turnip / System / Custom user .zip/.so) BEFORE DXVK init. */
    const char *vk_tmp = getenv("ROTTR_VK_TEMP_DIR");
    { char d[256];
      snprintf(d, sizeof d, "mode=%s name=%s",
               getenv("ROTTR_VK_DRIVER") ? getenv("ROTTR_VK_DRIVER") : "(unset)",
               getenv("ROTTR_VK_DRIVER_NAME") ? getenv("ROTTR_VK_DRIVER_NAME") : "-");
      w64_g925_stage_detail("driver-load-begin", d); }
#ifndef ROTTR_DXVK19
    rottr_dxvk_modern_init();   /* wire both DXVK 3.2.1 libraries before driver selection */
#endif
    rottrLoadCustomVulkanDriver(vk_tmp ? vk_tmp : w64_userdir);
#ifdef ROTTR_DXVK19
    a6xx_conservative_profile();   /* GPU is detected now; no DXVK device exists yet */
#endif
    /* present-diag-v1 (issue #21, DIAGNOSTIC logging only): one armed line
     * on BOTH backends. An imported custom driver selects libmain (DXVK
     * 3.2.1), where the libmain19-only a6xx profile above -- including
     * DXVK_ASYNC=0, which only the 1.9 prepare.py async compiler reads --
     * never runs; the modern backend has no local async compiler to
     * toggle (docs/DXVK_MODERN.md). This line proves which backend and
     * async state a given log actually ran, instead of assuming #1's
     * 6xx settings applied. */
    w64_log_always("[present-diag] present-diag-v1 armed backend=%s gpu=%s driver-mode=%s driver-name=%s dxvk-async-env=%s",
                   ""
#ifdef ROTTR_DXVK19
                   "dxvk-native-1.9"
#else
                   "dxvk-3.2.1"
#endif
                   ,
                   rottrGetDetectedGpu() ? rottrGetDetectedGpu() : "?",
                   getenv("ROTTR_VK_DRIVER") ? getenv("ROTTR_VK_DRIVER") : "?",
                   getenv("ROTTR_VK_DRIVER_NAME") ? getenv("ROTTR_VK_DRIVER_NAME") : "-",
                   getenv("DXVK_ASYNC") ? getenv("DXVK_ASYNC") : "(unset)");
    int is_panvk = (rottrGetVulkanDriverSummary() && strcasestr(rottrGetVulkanDriverSummary(), "panvk"))
                || (rottrGetDetectedGpu() && strcasestr(rottrGetDetectedGpu(), "panvk"));
    if (is_panvk) {
        setenv("ROTTR_PANVK", "1", 1);
        w64_log("[diag] PanVK detected: capping VRAM budget to 1536 MiB, low-RAM textures & 32 MiB DXVK chunks");
    }
    { char d[512];
      snprintf(d, sizeof d, "panvk=%d gpu=%s driver=%s", is_panvk,
               rottrGetDetectedGpu() ? rottrGetDetectedGpu() : "?",
               rottrGetVulkanDriverSummary() ? rottrGetVulkanDriverSummary() : "?");
      w64_g925_stage_detail("driver-load-done", d); }

    {
        const char *lre = getenv("W64_LOWRAM");
        int lowram0 = lre && !strcmp(lre, "1");
        long pages0 = sysconf(_SC_PHYS_PAGES), ps0 = sysconf(_SC_PAGESIZE);
        uint64_t ram0 = (pages0 > 0 && ps0 > 0) ? (uint64_t)pages0 * (uint64_t)ps0 : 0;
        int low_ram0 = (ram0 == 0 || ram0 <= (9ull << 30)); /* unknown keeps old 2048 cap */
        /* lowram-v1 actuals for the proof line; 0/-1 = not written
         * (debug DXVK_CONFIG_FILE replaced our conf, or no cap). */
        int lr_maxmem = 0, lr_threads = -1, lr_latency = -1, lr_conf = 0;
        if (!getenv("DXVK_CONFIG_FILE")) {
            char confp[1200];
            snprintf(confp, sizeof confp, "%s/dxvk.conf", w64_userdir);
            FILE *cf = fopen(confp, "w");
            if (cf) {
                /* core-only-v1: no forced MSAA/barriers/latency/cache/compiler
                 * lines (DXVK defaults); only low-RAM/PanVK memory caps stay.
                 * dxgi.maxDeviceMemory verified present in 3.2.1
                 * (src/dxgi/dxgi_options.cpp), so it is kept.
                 * Rewritten every launch so a stale conf cannot re-force them.
                 * lowram-v1 (issue #22, experimental) is the one exception:
                 * on a 4 GB phone the reported VRAM budget drops to
                 * 1024 MiB so the game's texture streaming budgets for
                 * Low textures, compiler workers cap at 2 (each holds
                 * compile state during area loads) and one frame in
                 * flight drops a queued frame's buffers. Option names
                 * are long-standing DXVK config keys in both backends
                 * (dxvk.numCompilerThreads, dxgi.maxFrameLatency);
                 * an unknown key is ignored by DXVK's parser, never
                 * fatal, and the proof line below names what was
                 * written. OOM relief unproven until reporter test. */
                if (lowram0) {
                    lr_maxmem = 1024; lr_threads = 2; lr_latency = 1;
                    fprintf(cf,
                        "dxgi.maxDeviceMemory = 1024\n"
                        "dxvk.numCompilerThreads = 2\n"
                        "dxgi.maxFrameLatency = 1\n");
                } else if (is_panvk) {
                    lr_maxmem = 1536;
                    fprintf(cf,
                        "dxgi.maxDeviceMemory = 1536\n");
                } else if (low_ram0) {
                    /* <=8 GB devices (e.g. One UI + RADV): 32 MiB DXVK allocator slabs & 2048 MiB
                     * DXGI VRAM cap reduce fragmentation spikes and prevent Android LMK kills. */
                    lr_maxmem = 2048;
                    fprintf(cf,
                        "dxgi.maxDeviceMemory = 2048\n");
                }
                fclose(cf);
                setenv("DXVK_CONFIG_FILE", confp, 0);
                lr_conf = 1;
            }
        }
        w64_log_always("[lowram-v1] lowram=%s effective=%d reason=%s ram=%lluMiB preset-column=%s maxDeviceMemory=%d compiler-threads=%d maxFrameLatency=%d chunk-mb=%s mesa-cache-max=%s conf=%s",
                       getenv("W64_LOWRAM_MODE") ? getenv("W64_LOWRAM_MODE") : "auto",
                       lowram0,
                       getenv("W64_LOWRAM_REASON") ? getenv("W64_LOWRAM_REASON") : "native-direct",
                       (unsigned long long)(ram0 >> 20),
                       lowram0 ? "lowram" : "saved",
                       lr_maxmem, lr_threads, lr_latency,
                       getenv("HP_DXVK_CHUNK_MB") ? getenv("HP_DXVK_CHUNK_MB") : "?",
                       lowram0 ? "128M" : "default",
                       lr_conf ? "written" : "debug-override-or-failed");
    }

    SDL_SetHint(SDL_HINT_ORIENTATIONS, "LandscapeLeft LandscapeRight");
    w64_g925_stage("sdl-init-begin");
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS | SDL_INIT_AUDIO | SDL_INIT_GAMEPAD)) { w64_g925_stage_detail("sdl-init-failed", SDL_GetError()); w64_log("[android] SDL_Init: %s", SDL_GetError()); return 1; }
    w64_g925_stage("sdl-init-done");
    g_win = SDL_CreateWindow("Rise of the Tomb Raider", 0, 0, SDL_WINDOW_FULLSCREEN);
    if (!g_win) { w64_g925_stage_detail("sdl-window-failed", SDL_GetError()); w64_log("[android] SDL_CreateWindow: %s", SDL_GetError()); return 1; }
    w64_g925_stage("sdl-window-done");
    SDL_GetWindowSizeInPixels(g_win, &g_sw, &g_sh);
    const char *rs = getenv("W64_RENDER_SIZE");
    if (rs) sscanf(rs, "%dx%d", &g_sw, &g_sh);
    if (g_sw < g_sh) { int t = g_sw; g_sw = g_sh; g_sh = t; }
    const char *fps_env = getenv("W64_FPS_CAP");
    int fps_cap = fps_env ? atoi(fps_env) : 60;
    if (fps_cap != 30 && fps_cap != 60 && fps_cap != 90 && fps_cap != 120) fps_cap = 60;
    const char *preset = getenv("W64_GFX_PRESET");
    if (!preset || !*preset) preset = "balanced";
    w64_user32_set_screen(g_sw, g_sh);
    hp_wsi_set_screen((uint32_t)g_sw, (uint32_t)g_sh);
    char scr[32];
    snprintf(scr, sizeof scr, "%dx%d", g_sw, g_sh);
    setenv("W64_SCREEN", scr, 1);
    { extern void w64_reg_dump_game(const char *); w64_reg_dump_game("boot"); }
    { extern void rottr_purge_forced_gfx(void); rottr_purge_forced_gfx(); }
    { extern void rottr_apply_gfx_preset(const char *, int, int); rottr_apply_gfx_preset(preset, g_sw, g_sh); } /* gfx-real-v1 */
    { extern void w64_seed_profile(void); w64_seed_profile(); }
    /* Continue/New Game freeze fix: scan the FUSE saves dir for Steam
     * RemoteStorage NOW, on a worker thread, long before the menu can be
     * clicked. #18/#19 at click time are memory lookups. */
    w64_log_error("[saves] saves=private-v1 dir=%s", getenv("W64_SAVEDIR") ? getenv("W64_SAVEDIR") : "(default)");
    { extern void w64_remote_storage_prewarm(const char *); w64_remote_storage_prewarm("native-start"); }

    /* Self-describing startup diagnostic header (also persisted for 1-Tap Copy Log). */
    /* fix-v1: one always-emitted session line (the w64_log diag lines below
     * vanish under W64_LOG=0), so every exported log names its build batch,
     * session, render size, cap, CPU count and driver. */
    w64_log_always("[gfx-proof] adreno660-v1 fix=fix-v1 session=%s render=%dx%d preset=%s cap=%d cpus=%ld gpu=%s driver=%s",
                  g_session, g_sw, g_sh, preset, fps_cap, sysconf(_SC_NPROCESSORS_ONLN),
                  rottrGetDetectedGpu() ? rottrGetDetectedGpu() : "?",
                  rottrGetVulkanDriverSummary() ? rottrGetVulkanDriverSummary() : "?");
    w64_log("[diag] GPU: %s", rottrGetDetectedGpu());
    w64_log("[diag] %s", rottrGetVulkanDriverSummary());
    w64_log("[diag] Render: %dx%d | Preset: %s | FPS cap: %d | AOT cache: rottrjit-v6", g_sw, g_sh, preset, fps_cap);
    w64_log("[diag] Game: %s | User: %s | Saves: %s", w64_gamedir, w64_userdir,
            getenv("W64_SAVEDIR") ? getenv("W64_SAVEDIR") : "(default)");
    {
        char diagp[1200];
        snprintf(diagp, sizeof diagp, "%s/last_diag.txt", w64_userdir);
        FILE *df = fopen(diagp, "w");
        if (df) {
            fprintf(df, "GPU: %s\n%s\nRender: %dx%d | Preset: %s | FPS: %d | AOT cache: rottrjit-v6 | fix=fix-v1 session=%s\n",
                    rottrGetDetectedGpu(), rottrGetVulkanDriverSummary(), g_sw, g_sh, preset, fps_cap, g_session);
            fclose(df);
        }
    }
    { char d[192];
      snprintf(d, sizeof d, "render=%dx%d preset=%s cap=%d", g_sw, g_sh, preset, fps_cap);
      w64_g925_stage_detail("native-config-done", d); }
    attach_surface();
    SDL_AddEventWatch(app_lifecycle_watch, NULL);
    pad_publish();
    w64_g925_stage("game-thread-create-begin");

    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 64u << 20);
    pthread_t th;
    if (pthread_create(&th, &at, game_thread, NULL)) { w64_g925_stage("game-thread-create-failed"); w64_log("[android] pthread_create failed"); return 1; }
    w64_g925_stage("game-thread-created");

    for (;;) {
        SDL_Event e;
        if (!SDL_WaitEvent(&e)) break;
        switch (e.type) {
        case SDL_EVENT_KEY_DOWN: case SDL_EVENT_KEY_UP:
            key(&e.key);
            break;
        case SDL_EVENT_GAMEPAD_ADDED: case SDL_EVENT_GAMEPAD_REMOVED: case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
        case SDL_EVENT_GAMEPAD_BUTTON_UP: case SDL_EVENT_GAMEPAD_AXIS_MOTION:
            gamepad_event(&e);
            break;
        case SDL_EVENT_MOUSE_MOTION: case SDL_EVENT_MOUSE_BUTTON_DOWN:
        case SDL_EVENT_MOUSE_BUTTON_UP: case SDL_EVENT_MOUSE_WHEEL:
            mouse_event(&e);
            break;
        case SDL_EVENT_WINDOW_RESTORED:
        case SDL_EVENT_WINDOW_SHOWN:
        case SDL_EVENT_WINDOW_EXPOSED:
            if (!hp_wsi_has_window()) {
                attach_surface();
                if (hp_wsi_has_window()) {
                    w64_set_backgrounded(0);   /* resume without DID_ENTER_FOREGROUND */
                    hp_wsi_pause(0, 0);
                    w64_user32_post_input(WM_ACTIVATEAPP, 1, 0);
                }
            }
            break;
        case SDL_EVENT_TERMINATING:
        case SDL_EVENT_QUIT:
            w64_shutdown(0);
            break;
        default:
            break;
        }
    }
    return 0;
}
