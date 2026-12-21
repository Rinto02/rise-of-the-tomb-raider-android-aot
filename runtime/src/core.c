/*
 * core.c - loader, dispatch, host-function registry, TEB/TLS, host->guest calls.
 */
#define _GNU_SOURCE
#include "w64.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#ifdef __ANDROID__
#include <android/log.h>
#endif

int64_t g_image_delta;
__thread uint8_t *w64_teb;
uint64_t w64_image_base, w64_image_size, w64_entry;
int w64_trace;
extern uint64_t es3_eh_image_base;

/* ------------------------------------------------------------------ logging */
/* loggers-off-v1 (release): ALL runtime loggers off by default, dropped
 * before formatting/mutex/file work. W64_LOG=1 opts back in for debugging.
 * Only crash/fatal paths emit (they set g_log_force first), plus the one
 * launch identity line in android_main.c. Watchdog/profiler/DXVK logs off. */
static pthread_mutex_t g_log_mu = PTHREAD_MUTEX_INITIALIZER;
static FILE *g_logf;
static int g_log_verbose = -1; /* -1 unset, 0 off (default), 1 W64_LOG=1 */
static int g_log_force; /* set by fatal/crash paths so backtraces survive */
__attribute__((weak)) unsigned long hp_present_count(void);
/* present-diag-v1 (issue #21): real (non-TEST) presents + snapshot, from
 * gfx/hp_d3d11.cpp. Weak so host/test links without the gfx layer work. */
__attribute__((weak)) unsigned long hp_real_present_count(void);
__attribute__((weak)) void hp_present_diag_snapshot(unsigned long *, unsigned long *, uint32_t *, int64_t *);

/* fix-v1: dispatch() asked hp_present_count() (weak-symbol check + call +
 * atomic load) on EVERY import, forever. Latch it: once a Present happened
 * the answer can never change. Pre-Present behaviour is unchanged. */
static int g_present_started;
int w64_present_started(void)
{
    if (__atomic_load_n(&g_present_started, __ATOMIC_RELAXED)) return 1;
    if (hp_present_count && hp_present_count() > 0) {
        __atomic_store_n(&g_present_started, 1, __ATOMIC_RELAXED);
        return 1;
    }
    return 0;
}
/* Android lifecycle flag (set by android_main.c): the watchdog must not
 * dump "freezes" and the GPU sampler must not spin at 1 kHz while the app
 * is backgrounded and Present is legitimately parked in the WSI gate. */
static int g_backgrounded;
int w64_backgrounded(void) { return __atomic_load_n(&g_backgrounded, __ATOMIC_RELAXED); }
void w64_set_backgrounded(int on) { __atomic_store_n(&g_backgrounded, on ? 1 : 0, __ATOMIC_RELAXED); }

static int log_verbose(void)
{
    if (g_log_verbose < 0) {
        const char *e = getenv("W64_LOG");
        g_log_verbose = e && *e && strcmp(e, "0") != 0 ? 1 : 0; /* loggers-off-v1: off unless W64_LOG=1 */
    }
    return g_log_verbose;
}

void w64_log_set_force(int on) { g_log_force = on; }

static void log_emit(const char *fmt, va_list ap)
{
    char buf[2048];
    vsnprintf(buf, sizeof buf, fmt, ap);
    pthread_mutex_lock(&g_log_mu);
#ifdef __ANDROID__
    __android_log_write(ANDROID_LOG_INFO, "ROTTRRecomp", buf);
#endif
    fputs(buf, stderr);
    if (buf[0] && buf[strlen(buf) - 1] != '\n') fputc('\n', stderr);
    if (!g_logf) {
        const char *p = getenv("W64_LOGFILE");
        if (p && *p) g_logf = fopen(p, "a");
    }
    if (g_logf) { fputs(buf, g_logf); if (buf[0] && buf[strlen(buf) - 1] != '\n') fputc('\n', g_logf); fflush(g_logf); }
    pthread_mutex_unlock(&g_log_mu);
}

void w64_log(const char *fmt, ...)
{
    if (!g_log_force && !log_verbose()) return; /* before formatting */
    va_list ap;
    va_start(ap, fmt);
    log_emit(fmt, ap);
    va_end(ap);
}

int w64_log_enabled(void) { return g_log_force || log_verbose(); }

/* One-line boot identity/settings proof under loggers-off-v1. Callers
 * must keep this to a single launch line, never per-frame. */
void w64_log_always(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    log_emit(fmt, ap);
    va_end(ap);
}

void w64_log_error(const char *fmt, ...)
{
    if (!g_log_force && !log_verbose()) return; /* loggers-off-v1; fatal/crash set force first */
    va_list ap;
    va_start(ap, fmt);
    log_emit(fmt, ap);
    va_end(ap);
}

/* ---- g925 startup diagnostic: [g925-stage] markers (issues #11/#15) ----
 * Default-on, always emitted via w64_log_error (survives W64_LOG=0 and the
 * post-Present errors-only switch), bounded by construction: one line per
 * startup milestone, none per frame/import. The last stage is a lock-free
 * pointer to a string literal + atomic sequence so on_fault can name it
 * without taking the log mutex a crashing thread might already hold. */
static const char *g_g925_stage = "boot";
static unsigned g_g925_stage_seq;
void w64_g925_stage_detail(const char *stage, const char *detail)
{
    if (!stage || !*stage) stage = "?";
    __atomic_store_n(&g_g925_stage, stage, __ATOMIC_RELAXED);
    unsigned seq = __atomic_add_fetch(&g_g925_stage_seq, 1, __ATOMIC_RELAXED);
    w64_log_error("[g925-stage] stage=%s seq=%u presents=%lu detail=%s",
                  stage, seq,
                  hp_present_count ? hp_present_count() : 0ul,
                  detail && *detail ? detail : "-");
}
void w64_g925_stage(const char *stage) { w64_g925_stage_detail(stage, NULL); }
const char *w64_g925_last_stage(void)
{
    const char *s = __atomic_load_n(&g_g925_stage, __ATOMIC_RELAXED);
    return s ? s : "?";
}
unsigned w64_g925_stage_seq(void)
{
    return __atomic_load_n(&g_g925_stage_seq, __ATOMIC_RELAXED);
}

/* Return addresses on the guest stack, filtered to the image: an approximate
 * guest call chain (no frame pointers needed). */
void w64_backtrace(CPU *c)
{
    if (!c) return;
    w64_log("  rip %#llx rsp %#llx rax %#llx rcx %#llx rdx %#llx r8 %#llx r9 %#llx",
            (unsigned long long)c->rip, (unsigned long long)c->rsp, (unsigned long long)c->rax,
            (unsigned long long)c->rcx, (unsigned long long)c->rdx, (unsigned long long)c->r8,
            (unsigned long long)c->r9);
    w64_log("  rbx %#llx rbp %#llx rsi %#llx rdi %#llx r10 %#llx r11 %#llx r12 %#llx r13 %#llx r14 %#llx r15 %#llx",
            (unsigned long long)c->rbx, (unsigned long long)c->rbp, (unsigned long long)c->rsi,
            (unsigned long long)c->rdi, (unsigned long long)c->r10, (unsigned long long)c->r11,
            (unsigned long long)c->r12, (unsigned long long)c->r13, (unsigned long long)c->r14,
            (unsigned long long)c->r15);
    uint64_t base = w64_teb ? rd64((uint64_t)(uintptr_t)w64_teb + TEB_STACK_BASE) : 0;
    int n = 0;
    uint64_t first_caller = 0;
    for (uint64_t p = c->rsp; p + 8 <= base && n < 24 && p < c->rsp + 0x8000; p += 8) {
        uint64_t v = rd64(p);
        if (w64_module_by_va(v) && v > w64_module_by_va(v)->base + 0x1000) {
            w64_log("  [rsp+%#llx] %#llx", (unsigned long long)(p - c->rsp), (unsigned long long)v);
            if (!first_caller) first_caller = v;
            n++;
        }
    }
    if (first_caller) {
        w64_module_t *m = w64_module_by_va(first_caller);
        if (m && first_caller >= m->base + 0x1020 && first_caller + 16 <= m->base + m->size) {
            const uint8_t *b = (const uint8_t *)(uintptr_t)(first_caller - 32);
            char hex[192];
            int pos = 0;
            for (int i = 0; i < 40 && pos + 4 < (int)sizeof hex; i++)
                pos += snprintf(hex + pos, sizeof hex - (size_t)pos, "%02x ", b[i]);
            w64_log("  code[%#llx-32..+8]: %s", (unsigned long long)first_caller, hex);
        }
    }
    if (c->rsp && c->rsp + 32 <= base) {
        w64_log("  stack[0..+0x18]: %#llx %#llx %#llx %#llx",
                (unsigned long long)rd64(c->rsp), (unsigned long long)rd64(c->rsp + 8),
                (unsigned long long)rd64(c->rsp + 16), (unsigned long long)rd64(c->rsp + 24));
    }
}

void w64_fatal(CPU *c, const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    w64_log_set_force(1);
    w64_log_error("FATAL: %s", buf);
    w64_backtrace(c);
    fflush(stderr);
    _exit(3);
}

static pthread_mutex_t g_todo_mu = PTHREAD_MUTEX_INITIALIZER;
void w64_todo(uint64_t va, const char *text)
{
    static uint64_t seen[8192];
    pthread_mutex_lock(&g_todo_mu);
    int dup = 0;
    uint32_t h = (uint32_t)((va * 0x9E3779B97F4A7C15ull) >> 51);
    for (uint32_t k = 0; k < 8192; k++, h = (h + 1) & 8191) {
        if (seen[h] == va) { dup = 1; break; }
        if (!seen[h]) { seen[h] = va; break; }
    }
    pthread_mutex_unlock(&g_todo_mu);
    if (!dup) w64_log("[todo] %#llx: %s", (unsigned long long)va, text);
    if (getenv("W64_TODO_FATAL")) w64_fatal(w64_cpu(), "untranslated instruction at %#llx", (unsigned long long)va);
}

/* ------------------------------------------------------------------ strings */
size_t w16len(const uint16_t *s) { size_t n = 0; if (s) while (s[n]) n++; return n; }

char *w16_to_utf8(const uint16_t *s, int len)
{
    if (!s) return strdup("");
    if (len < 0) len = (int)w16len(s);
    char *o = malloc((size_t)len * 3 + 1), *p = o;
    for (int i = 0; i < len; i++) {
        uint32_t u = s[i];
        if (u >= 0xD800 && u < 0xDC00 && i + 1 < len && s[i + 1] >= 0xDC00 && s[i + 1] < 0xE000) {
            u = 0x10000 + ((u - 0xD800) << 10) + (s[i + 1] - 0xDC00); i++;
        }
        if (u < 0x80) *p++ = (char)u;
        else if (u < 0x800) { *p++ = (char)(0xC0 | (u >> 6)); *p++ = (char)(0x80 | (u & 63)); }
        else if (u < 0x10000) { *p++ = (char)(0xE0 | (u >> 12)); *p++ = (char)(0x80 | ((u >> 6) & 63)); *p++ = (char)(0x80 | (u & 63)); }
        else { *p++ = (char)(0xF0 | (u >> 18)); *p++ = (char)(0x80 | ((u >> 12) & 63)); *p++ = (char)(0x80 | ((u >> 6) & 63)); *p++ = (char)(0x80 | (u & 63)); }
    }
    *p = 0;
    return o;
}

/* writes at most cap units (incl. NUL when it fits); returns units needed incl. NUL */
int utf8_to_w16(const char *s, uint16_t *out, int cap)
{
    const unsigned char *p = (const unsigned char *)s;
    int n = 0;
    while (*p) {
        uint32_t u = *p++;
        if (u >= 0xF0 && p[0] && p[1] && p[2]) { u = ((u & 7) << 18) | ((p[0] & 63) << 12) | ((p[1] & 63) << 6) | (p[2] & 63); p += 3; }
        else if (u >= 0xE0 && p[0] && p[1]) { u = ((u & 15) << 12) | ((p[0] & 63) << 6) | (p[1] & 63); p += 2; }
        else if (u >= 0xC0 && p[0]) { u = ((u & 31) << 6) | (p[0] & 63); p += 1; }
        if (u >= 0x10000) {
            u -= 0x10000;
            if (out && n < cap) out[n] = (uint16_t)(0xD800 + (u >> 10));
            n++;
            if (out && n < cap) out[n] = (uint16_t)(0xDC00 + (u & 0x3FF));
            n++;
        } else {
            if (out && n < cap) out[n] = (uint16_t)u;
            n++;
        }
    }
    if (out && n < cap) out[n] = 0;
    return n + 1;
}

uint16_t *utf8_to_w16_dup(const char *s)
{
    int n = utf8_to_w16(s, NULL, 0);
    uint16_t *o = malloc((size_t)n * 2);
    utf8_to_w16(s, o, n);
    return o;
}

uint64_t w64_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* ------------------------------------------------------------------ registry */
#define REG_MAX 4096
static const w64_export_t *g_reg[REG_MAX];
static int g_nreg;

void w64_register(const w64_export_t *tab)
{
    for (; tab->name; tab++) if (g_nreg < REG_MAX) g_reg[g_nreg++] = tab;
}

static int dll_eq(const char *a, const char *b)
{
    /* "KERNEL32.dll" == "kernel32" == "kernel32.DLL" */
    for (;; a++, b++) {
        char x = *a, y = *b;
        if (x == '.' ) x = 0;
        if (y == '.') y = 0;
        if (x >= 'A' && x <= 'Z') x += 32;
        if (y >= 'A' && y <= 'Z') y += 32;
        if (x != y) return 0;
        if (!x) return 1;
    }
}

w64_fn w64_find(const char *dll, const char *name)
{
    for (int i = 0; i < g_nreg; i++)
        if (!strcmp(g_reg[i]->name, name) && (!dll || !g_reg[i]->dll || dll_eq(g_reg[i]->dll, dll)))
            return g_reg[i]->fn;
    if (dll && (!strncasecmp(dll, "api-ms-win-", 11) || !strncasecmp(dll, "ext-ms-win-", 11))) {
        /* API-set DLLs are forwarders: ROTTR asks api-ms-win-core-winrt-l1-1-0
         * for WindowsCreateStringReference, which is registered under the
         * -string- api-set (and combase). Match any api-set/combase/kernel
         * registration of the same name instead of returning NULL, which
         * made Windows.Gaming.Input activation fail outright. */
        for (int i = 0; i < g_nreg; i++)
            if (!strcmp(g_reg[i]->name, name) && g_reg[i]->dll &&
                (!strncasecmp(g_reg[i]->dll, "api-ms-win-", 11) ||
                 !strncasecmp(g_reg[i]->dll, "ext-ms-win-", 11) ||
                 dll_eq(g_reg[i]->dll, "combase.dll") ||
                 dll_eq(g_reg[i]->dll, "kernel32.dll") ||
                 dll_eq(g_reg[i]->dll, "kernelbase.dll")))
                return g_reg[i]->fn;
    }
    return NULL;
}

/* cpu-perf-v2/v3 zero-copy fast HLE ids + CRT/math bodies, classified
 * ONCE by name when a slot is created (never a strcmp per call). */
#include "hle_fast_v3.h"
typedef struct { w64_fn fn; const char *dll, *name; uint8_t fast; uint8_t g925op; } slot_t;
/* g925 diagnostic op ids, classified once by name at slot creation (never a
 * strcmp chain per call). 0 = not a tracked copy/alloc import. */
enum { G925_OP_NONE = 0, G925_OP_MEMCPY, G925_OP_MEMMOVE, G925_OP_MEMSET,
       G925_OP_MALLOC, G925_OP_CALLOC, G925_OP_REALLOC, G925_OP_HEAPALLOC,
       G925_OP_HEAPREALLOC, G925_OP_VIRTUALALLOC, G925_OP_SCALABLE_MALLOC,
       G925_OP_SCALABLE_REALLOC, G925_OP_ALIGNED_MALLOC, G925_OP_ALIGNED_REALLOC,
       G925_OP_MAX };
static uint8_t g925_op_id(const char *name)
{
    if (!name) return G925_OP_NONE;
    switch (name[0]) {
    case 'm':
        if (!strcmp(name, "memcpy")) return G925_OP_MEMCPY;
        if (!strcmp(name, "memmove")) return G925_OP_MEMMOVE;
        if (!strcmp(name, "memset")) return G925_OP_MEMSET;
        if (!strcmp(name, "malloc")) return G925_OP_MALLOC;
        break;
    case 'c': if (!strcmp(name, "calloc")) return G925_OP_CALLOC; break;
    case 'r': if (!strcmp(name, "realloc")) return G925_OP_REALLOC; break;
    case 'H':
        if (!strcmp(name, "HeapAlloc")) return G925_OP_HEAPALLOC;
        if (!strcmp(name, "HeapReAlloc")) return G925_OP_HEAPREALLOC;
        break;
    case 'V': if (!strcmp(name, "VirtualAlloc")) return G925_OP_VIRTUALALLOC; break;
    case 's':
        if (!strcmp(name, "scalable_malloc")) return G925_OP_SCALABLE_MALLOC;
        if (!strcmp(name, "scalable_realloc")) return G925_OP_SCALABLE_REALLOC;
        break;
    case '_':
        if (!strcmp(name, "_aligned_malloc")) return G925_OP_ALIGNED_MALLOC;
        if (!strcmp(name, "_aligned_realloc")) return G925_OP_ALIGNED_REALLOC;
        break;
    }
    return G925_OP_NONE;
}
static slot_t g_slots[W64_SENT_SLOTS];
static uint32_t g_nslots;
static pthread_mutex_t g_slot_mu = PTHREAD_MUTEX_INITIALIZER;

static void unimpl_import(CPU *c);

uint64_t w64_hostfn(const char *name, w64_fn fn)
{
    pthread_mutex_lock(&g_slot_mu);
    for (uint32_t i = 0; i < g_nslots; i++)
        if (g_slots[i].fn == fn && g_slots[i].name == name) { pthread_mutex_unlock(&g_slot_mu); return HLE_SENTINEL(i); }
    if (g_nslots >= W64_SENT_SLOTS) { pthread_mutex_unlock(&g_slot_mu); w64_fatal(NULL, "out of host-function slots"); }
    uint32_t i = g_nslots++;
    g_slots[i].fn = fn; g_slots[i].name = name; g_slots[i].dll = "host";
    g_slots[i].fast = fn ? hle_fast_id(name) : HF_NONE;
    g_slots[i].g925op = fn ? g925_op_id(name) : G925_OP_NONE;
    pthread_mutex_unlock(&g_slot_mu);
    return HLE_SENTINEL(i);
}

/* An IAT slot of a lifted module that goes to the host: its own sentinel, named after the import
 * (fn NULL when the runtime does not implement it). */
uint32_t w64_import_slot(const char *dll, const char *name)
{
    pthread_mutex_lock(&g_slot_mu);
    if (g_nslots >= W64_SENT_SLOTS) { pthread_mutex_unlock(&g_slot_mu); w64_fatal(NULL, "out of host-function slots"); }
    uint32_t i = g_nslots++;
    g_slots[i].fn = w64_find(dll, name); g_slots[i].name = name; g_slots[i].dll = dll;
    g_slots[i].fast = g_slots[i].fn ? hle_fast_id(name) : HF_NONE;
    g_slots[i].g925op = g925_op_id(name);
    pthread_mutex_unlock(&g_slot_mu);
    return i;
}

uint64_t w64_hostfn_named(const char *dll, const char *name)
{
    w64_fn f = w64_find(dll, name);
    if (!f) return 0;
    pthread_mutex_lock(&g_slot_mu);
    for (uint32_t i = 0; i < g_nslots; i++)
        if (g_slots[i].fn == f && g_slots[i].name && !strcmp(g_slots[i].name, name)) { pthread_mutex_unlock(&g_slot_mu); return HLE_SENTINEL(i); }
    pthread_mutex_unlock(&g_slot_mu);
    char *nm = strdup(name);
    return w64_hostfn(nm, f);
}

const char *w64_hostfn_name(uint64_t va)
{
    if (!W64_IS_SENTINEL(va)) return NULL;
    uint64_t i = (va - HLE_BASE) / HLE_STRIDE;
    return i < g_nslots ? g_slots[i].name : NULL;
}

static __thread uint64_t t_cur_slot;
/* thread registry for the watchdog (W64_WATCH=<seconds>)
 * inflight-v1: the per-thread in-flight record lives here (not in TLS) so
 * the watchdog can read another thread's copy; 128-byte aligned so the
 * hot COM path's stores never false-share a cacheline with a neighbour
 * thread's registry entry. slot keeps its exact old meaning (generic
 * dispatch + SuspendThread protocol) and is not touched by the record. */
typedef struct { CPU *c; uint8_t *teb; volatile int64_t slot; uint64_t tid; volatile int suspend, parked;
                 w64_inflight_t inf __attribute__((aligned(128))); } treg_t;
__thread w64_inflight_t *w64_inflight;
static treg_t g_threads[256];
static int g_nthreads, g_live_threads;
static __thread treg_t *t_reg;
const char *w64_current_hostfn(void) { return g_slots[t_cur_slot].name ? g_slots[t_cur_slot].name : "?"; }
/* Not implemented: by default log it (once per import) and return 0 like a failed call, so a
 * bring-up run shows every missing function it reaches; W64_HARD_IMPORTS=1 stops instead. */
static void unimpl_import(CPU *c)
{
    slot_t *s = &g_slots[t_cur_slot];
    static int hard = -1;
    if (hard < 0) hard = getenv("W64_HARD_IMPORTS") != NULL;
    if (hard) w64_fatal(c, "unimplemented import %s!%s", s->dll ? s->dll : "?", s->name ? s->name : "?");
    static uint8_t seen[W64_SENT_SLOTS];
    if (!seen[t_cur_slot]) { seen[t_cur_slot] = 1; w64_log_error("[missing] unimplemented import %s!%s -> 0", s->dll ? s->dll : "?", s->name ? s->name : "?"); }
    c->rax = 0;
    c->rip = pop64(c);
}

/* ------------------------------------------------------------------ dispatch */
#define HT_BITS 20                     /* ~210k lifted functions over all modules */
#define HT_SIZE (1u << HT_BITS)
static struct { uint64_t va; void (*fn)(CPU *); } *g_ht;

static inline uint32_t ht_hash(uint64_t va) { return (uint32_t)((va * 0x9E3779B97F4A7C15ull) >> (64 - HT_BITS)); }

/* Host replacements for guest functions (runtime/src/hle_libs.c). The address must also be
 * listed in config/keep_dispatch.txt so callers go through dispatch(). */
typedef struct { uint64_t va; w64_fn fn; const char *name; } override_t;
static override_t g_ovr[64];
static int g_novr;
void w64_add_override(uint64_t va, w64_fn fn, const char *name)
{
    if (g_novr < 64) { g_ovr[g_novr].va = va; g_ovr[g_novr].fn = fn; g_ovr[g_novr].name = name; g_novr++; }
}

static void ht_build(void)
{
    g_ht = calloc(HT_SIZE, sizeof *g_ht);
    for (int m = 0; m < w64_nmodspecs; m++) {
        const recomp_entry_t *t = w64_modspecs[m].disp;
        for (uint32_t i = 0; i < *w64_modspecs[m].ndisp; i++) {
            uint32_t h = ht_hash(t[i].va);
            while (g_ht[h].va) h = (h + 1) & (HT_SIZE - 1);
            g_ht[h].va = t[i].va;
            g_ht[h].fn = t[i].fn;
        }
    }
    int off = getenv("W64_NO_OVERRIDES") != NULL;
    for (int k = 0; k < g_novr && !off; k++) {
        uint32_t h = ht_hash(g_ovr[k].va);
        while (g_ht[h].va && g_ht[h].va != g_ovr[k].va) h = (h + 1) & (HT_SIZE - 1);
        g_ht[h].va = g_ovr[k].va;
        g_ht[h].fn = g_ovr[k].fn;
        w64_log("[ovr] %#llx -> host %s", (unsigned long long)g_ovr[k].va, g_ovr[k].name);
    }
}

static void (*ht_lookup(uint64_t va))(CPU *)
{
    uint32_t h = ht_hash(va);
    while (g_ht[h].va) {
        if (g_ht[h].va == va) return g_ht[h].fn;
        h = (h + 1) & (HT_SIZE - 1);
    }
    return NULL;
}

/* W64_GLSTAT=1: calls per import/host function, reported per frame from SDL_GL_SwapWindow */
static uint32_t *g_slot_calls;
static int g_slot_stat = -1;
void w64_slotstat_report(uint64_t frames)
{
    if (!g_slot_calls || !frames) return;
    int top[16] = { 0 }; uint32_t topn[16] = { 0 };
    for (int i = 0; i < (int)W64_SENT_SLOTS; i++) {
        uint32_t n = g_slot_calls[i];
        if (!n) continue;
        for (int k = 0; k < 16; k++)
            if (n > topn[k]) {
                memmove(&top[k + 1], &top[k], (15 - k) * sizeof top[0]); memmove(&topn[k + 1], &topn[k], (15 - k) * sizeof topn[0]);
                top[k] = i; topn[k] = n; break;
            }
    }
    char buf[1024]; size_t o = 0;
    for (int k = 0; k < 16 && topn[k]; k++)
        o += (size_t)snprintf(buf + o, sizeof buf - o, " %s=%.1f", g_slots[top[k]].name ? g_slots[top[k]].name : "?", (double)topn[k] / (double)frames);
    w64_log("[glstat] calls/frame:%s", buf);
    memset(g_slot_calls, 0, W64_SENT_SLOTS * sizeof *g_slot_calls);
}

/* ---- cooperative SuspendThread (the IL2CPP Boehm GC stops the world with it) ----
 * Lifted code keeps registers in host locals between calls, so another thread's guest state is
 * only exact at a call into the runtime. A suspended thread therefore stops at its next import
 * call (before or after it); a thread that is inside an import already counts as stopped. */
static pthread_mutex_t g_susp_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_susp_cv = PTHREAD_COND_INITIALIZER;
static void w64_park(void)
{
    pthread_mutex_lock(&g_susp_mu);
    t_reg->parked = 1;
    pthread_cond_broadcast(&g_susp_cv);
    while (t_reg->suspend) pthread_cond_wait(&g_susp_cv, &g_susp_mu);
    t_reg->parked = 0;
    pthread_mutex_unlock(&g_susp_mu);
}
static treg_t *treg_of(uint64_t tid)
{
    for (int i = 0; i < g_nthreads; i++) if (g_threads[i].c && g_threads[i].tid == tid) return &g_threads[i];
    return NULL;
}
extern void hp_stutter_add_susp(uint64_t us) __attribute__((weak));
int w64_thread_suspend(uint64_t tid)            /* previous suspend count, -1 if unknown */
{
    treg_t *t = treg_of(tid);
    if (!t) return -1;
    if (t == t_reg) { w64_log("[thread] SuspendThread on itself ignored"); return 0; }
    pthread_mutex_lock(&g_susp_mu);
    int prev = t->suspend++;
    uint64_t t0 = w64_now_ns(), warned = 0;
    while (!t->parked && t->slot < 0 && t->c) {
        struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts); ts.tv_nsec += 2000000;
        if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
        pthread_cond_timedwait(&g_susp_cv, &g_susp_mu, &ts);
        if (!warned && w64_now_ns() - t0 > 2000000000ull) {
            warned = 1;
            w64_log("[thread] SuspendThread(%#llx): still running guest code at %#llx after 2 s",
                    (unsigned long long)tid, (unsigned long long)t->c->rip);
        }
    }
    if (hp_stutter_add_susp) hp_stutter_add_susp((w64_now_ns() - t0) / 1000ull);
    pthread_mutex_unlock(&g_susp_mu);
    return prev;
}
int w64_thread_resume(uint64_t tid)
{
    treg_t *t = treg_of(tid);
    if (!t) return -1;
    pthread_mutex_lock(&g_susp_mu);
    int prev = t->suspend;
    if (t->suspend > 0) t->suspend--;
    pthread_cond_broadcast(&g_susp_cv);
    pthread_mutex_unlock(&g_susp_mu);
    return prev;
}
CPU *w64_thread_cpu(uint64_t tid) { treg_t *t = treg_of(tid); return t ? t->c : NULL; }

unsigned long long g_perf_hle;
/* cpu-perf-v2 HLE accounting. CI #30 did a contended atomic RMW on ONE
 * global cacheline for every one of ~1.9M HLE calls/s across all guest
 * threads, and still could not say WHICH imports they were. Now: the
 * total is batched per thread (one atomic add per 1024 calls; a 10 s
 * [perf] window lags by at most threads*1023 of ~19M), and 1 call in 32
 * (golden-ratio step, so a periodic call sequence cannot alias onto one
 * slot) bumps a per-slot sample counter the watchdog reports as
 * [hle-top] every 10 s. Per call: two TLS adds and a compare. */
static uint32_t g_hle_samples[W64_SENT_SLOTS];
static __thread uint32_t t_hle_pending, t_hle_seq;
/* cpu-perf-v3: exact (batched, like the total) fast-path call count, so
 * [hle-top] proves on device how much of the window skipped the generic
 * sync instead of inferring it from the sampled names. */
static unsigned long long g_hle_fast_total;
static __thread uint32_t t_hle_fast_pending;
static inline void hle_fast_count(void)
{
    if (++t_hle_fast_pending >= 1024) {
        t_hle_fast_pending = 0;
        __atomic_fetch_add(&g_hle_fast_total, 1024, __ATOMIC_RELAXED);
    }
}
static inline void hle_count(uint64_t i)
{
    if (++t_hle_pending >= 1024) {
        t_hle_pending = 0;
        __atomic_fetch_add(&g_perf_hle, 1024, __ATOMIC_RELAXED);
    }
    t_hle_seq += 0x9E3779B9u;
    if (__builtin_expect(t_hle_seq < (1u << 27), 0))          /* 1/32 */
        __atomic_fetch_add(&g_hle_samples[i], 1, __ATOMIC_RELAXED);
}

/* cpu-perf-v2/v3 zero-copy fast HLE, the HLE twin of
 * w64_native_call_fast_r: time, critical sections, SRW try/release and
 * the hot CRT/math imports (hle_fast_v3.h) run directly on SeCpu.r[16] +
 * SeCpu.xmm, skipping the 384-byte SeCpu->CPU sync, dispatch()
 * bookkeeping and the 384-byte sync back (XMM included) that every
 * import used to pay. Same handler bodies throughout. Falls back to
 * generic dispatch before first Present (boot-imp trace intact), under
 * W64_TRACE, and whenever a cooperative SuspendThread is pending on
 * this thread, so a QPC/CS spin can never starve the park protocol and
 * the park always sees a freshly synced CPU. A fault inside a fast
 * memcpy is still crash-diagnosed correctly: on_fault re-syncs from the
 * active SeCpu (w64_jit_sync_fault), and t_cur_slot below names the
 * import. r: 0=rax 1=rcx 2=rdx 4=rsp 8=r8. */
uint64_t w64_qpc(void);                       /* k32_sync.c */
/* g925-diag-v2 (issue #11): the crash is AFTER first Present, where the
 * old pre-Present-only snapshot was already stale and fast memcpy/memset
 * bypassed dispatch entirely. Track copy/alloc snapshots through the
 * first 120 Presents (snapshot = TLS stores only, bounded log lines),
 * including the fast-HLE memcpy/memset path below. */
static int g925_diag_window(void)
{
    return !hp_present_count || hp_present_count() <= 120;
}
static int g925_fast_op_begin(uint8_t fast_id, const uint64_t *r);
static void g925_fast_op_end(int tracked, uint64_t ret);
void w64_cs_enter_guest(uint64_t cs, uint64_t rsp);   /* rsp: inflight-v1, contended waits only */
void w64_cs_leave_guest(uint64_t cs);
int w64_cs_tryenter_guest(uint64_t cs);
int w64_srw_try_x_guest(uint64_t p);
void w64_srw_release_x_guest(uint64_t p);
int w64_hle_call_fast_r(uint64_t *r, uint8_t (*xmm)[16], uint64_t target)
{
    uint64_t k = target - HLE_BASE;
    if (__builtin_expect(k >= (uint64_t)W64_SENT_SLOTS * HLE_STRIDE, 0)) return 0;
    uint64_t i = k / HLE_STRIDE;
    uint8_t f = g_slots[i].fast;
    if (__builtin_expect(f == HF_NONE, 0)) return 0;
    if (w64_trace || !w64_present_started() || (t_reg && t_reg->suspend)) return 0;
    hle_count(i);                     /* [hle-top] still sees fast calls */
    hle_fast_count();
    t_cur_slot = i;
    { int g925_tracked = g925_fast_op_begin(f, r);
      if (g925_tracked) {
          int rc = hle_fast_crt(f, r, xmm);   /* pops rsp itself */
          g925_fast_op_end(g925_tracked, r[0]);
          return rc;
      } }
    switch (f) {
    case HF_QPC:     if (r[1]) wr64(r[1], w64_qpc()); r[0] = 1; break;
    case HF_QPF:     if (r[1]) wr64(r[1], 10000000ull); r[0] = 1; break;
    case HF_TICK:    r[0] = (uint32_t)(w64_now_ns() / 1000000ull); break;
    case HF_TICK64:  r[0] = w64_now_ns() / 1000000ull; break;
    case HF_CS_ENTER: w64_cs_enter_guest(r[1], r[4]); break;   /* RETV: rax kept */
    case HF_CS_LEAVE: w64_cs_leave_guest(r[1]); break;
    case HF_CS_TRY:  r[0] = (uint64_t)w64_cs_tryenter_guest(r[1]); break;
    case HF_SRW_TRY_X:     r[0] = (uint64_t)w64_srw_try_x_guest(r[1]); break;
    case HF_SRW_RELEASE_X: w64_srw_release_x_guest(r[1]); break;  /* RETV */
    default: return hle_fast_crt(f, r, xmm);   /* pops rsp itself */
    }
    r[4] += 8;
    return 1;
}

/* ---- g925 startup diagnostic: bounded pre-Present [g925-op] snapshots ----
 * last_hostfn=memcpy in the #11 crash only names the last import entered on
 * that thread; it does not prove the fault was inside memcpy. So dispatch()
 * snapshots the last copy/alloc call per thread (args + guest caller) BEFORE
 * the host function runs, with completed=0, and flips completed=1 + ret only
 * after it returns. on_fault prints this thread's snapshot: completed=0 puts
 * the fault inside that call, completed=1 means it returned and the fault is
 * later guest/host code. Snapshot update is a few TLS stores (no formatting,
 * no log) on every tracked call until first Present; [g925-op] log lines are
 * bounded (first 8 per op, then 100/1k/10k..., plus a capped budget of
 * suspicious-argument calls and alloc failures). Stops at first Present:
 * the fast-HLE path is already disabled pre-Present, so dispatch() sees
 * every tracked call in the window that matters, and gameplay pays nothing. */
typedef struct {
    uint8_t id, completed, suspicious, logged;
    unsigned seq;
    uint64_t a[4], caller, tid, ret, size;
} g925_op_t;
static __thread g925_op_t t_g925_op;
static unsigned g_g925_op_seq;
static unsigned g_g925_op_calls[G925_OP_MAX];
static unsigned g_g925_op_suspicious_logged;
static const char *const g_g925_op_names[G925_OP_MAX] = {
    "(none)", "memcpy", "memmove", "memset", "malloc", "calloc", "realloc",
    "HeapAlloc", "HeapReAlloc", "VirtualAlloc", "scalable_malloc",
    "scalable_realloc", "_aligned_malloc", "_aligned_realloc",
};
static uint64_t g925_op_size(int id, const uint64_t *a)
{
    switch (id) {
    case G925_OP_MEMCPY: case G925_OP_MEMMOVE: case G925_OP_MEMSET: return a[2];
    case G925_OP_MALLOC: case G925_OP_SCALABLE_MALLOC:
    case G925_OP_ALIGNED_MALLOC: return a[0];
    case G925_OP_CALLOC:
        return (a[0] && a[1] > ~0ull / a[0]) ? ~0ull : a[0] * a[1];
    case G925_OP_REALLOC: case G925_OP_SCALABLE_REALLOC:
    case G925_OP_ALIGNED_REALLOC: return a[1];
    case G925_OP_HEAPALLOC: return a[2];
    case G925_OP_HEAPREALLOC: return a[3];
    case G925_OP_VIRTUALALLOC: return a[1];
    default: return 0;
    }
}
static int g925_op_suspicious(int id, const uint64_t *a, uint64_t size)
{
    const uint64_t COPY_HUGE = 256ull << 20, ALLOC_HUGE = 1ull << 30;
    switch (id) {
    case G925_OP_MEMCPY: case G925_OP_MEMMOVE:
        return (size && (!a[0] || !a[1])) || size >= COPY_HUGE ||
               a[0] + size < a[0] || a[1] + size < a[1];
    case G925_OP_MEMSET:
        return (size && !a[0]) || size >= COPY_HUGE || a[0] + size < a[0];
    case G925_OP_VIRTUALALLOC:
        return size == 0 || size >= (2ull << 30);
    default:   /* alloc family */
        return size >= ALLOC_HUGE;
    }
}
static void g925_op_format(const g925_op_t *o, char *buf, size_t cap)
{
    snprintf(buf, cap,
             "op=%s seq=%u tid=%#llx caller=%#llx a0=%#llx a1=%#llx a2=%#llx "
             "a3=%#llx size=%llu completed=%d ret=%#llx suspicious=%d",
             (o->id < G925_OP_MAX && g_g925_op_names[o->id]) ? g_g925_op_names[o->id] : "?",
             o->seq, (unsigned long long)o->tid, (unsigned long long)o->caller,
             (unsigned long long)o->a[0], (unsigned long long)o->a[1],
             (unsigned long long)o->a[2], (unsigned long long)o->a[3],
             (unsigned long long)o->size, o->completed ? 1 : 0,
             (unsigned long long)o->ret, o->suspicious ? 1 : 0);
}
int w64_g925_format_last_op(char *buf, size_t cap)
{
    if (!buf || !cap) return 0;
    if (!t_g925_op.id) { snprintf(buf, cap, "(none)"); return 0; }
    g925_op_format(&t_g925_op, buf, cap);
    return 1;
}
/* Returns 1 when this call is tracked; *saved holds the outer snapshot to
 * restore on completion (nested host->guest->import calls). */
static int g925_op_begin(CPU *c, const slot_t *s, g925_op_t *saved)
{
    if (!s->g925op || !g925_diag_window()) return 0;
    *saved = t_g925_op;
    memset(&t_g925_op, 0, sizeof t_g925_op);
    t_g925_op.id = s->g925op;
    t_g925_op.seq = __atomic_add_fetch(&g_g925_op_seq, 1, __ATOMIC_RELAXED);
    for (int i = 0; i < 4; i++) t_g925_op.a[i] = w64_arg(c, i);
    t_g925_op.caller = c->rsp ? rd64(c->rsp) : 0;
    t_g925_op.tid = t_reg ? t_reg->tid : 0;
    t_g925_op.size = g925_op_size(t_g925_op.id, t_g925_op.a);
    t_g925_op.suspicious = (uint8_t)g925_op_suspicious(t_g925_op.id, t_g925_op.a, t_g925_op.size);
    unsigned n = __atomic_add_fetch(&g_g925_op_calls[t_g925_op.id], 1, __ATOMIC_RELAXED);
    int bounded = n <= 8 || n == 100 || n == 1000 || n == 10000 ||
                  n == 100000 || n == 1000000;
    if (!bounded && t_g925_op.suspicious &&
        __atomic_add_fetch(&g_g925_op_suspicious_logged, 1, __ATOMIC_RELAXED) <= 64)
        bounded = 1;
    t_g925_op.logged = (uint8_t)bounded;
    if (bounded) {
        char buf[384];
        g925_op_format(&t_g925_op, buf, sizeof buf);
        w64_log_error("[g925-op] phase=begin %s", buf);
    }
    return 1;
}
static void g925_op_end(CPU *c, const g925_op_t *saved)
{
    t_g925_op.completed = 1;
    t_g925_op.ret = c->rax;
    int alloc_failed = !c->rax && t_g925_op.id >= G925_OP_MALLOC;
    if (t_g925_op.logged ||
        (alloc_failed &&
         __atomic_add_fetch(&g_g925_op_suspicious_logged, 1, __ATOMIC_RELAXED) <= 64)) {
        char buf[384];
        g925_op_format(&t_g925_op, buf, sizeof buf);
        w64_log_error("[g925-op] phase=end %s", buf);
    }
    /* Keep this completed snapshot as the thread's last op (a later guest
     * fault must still name it, completed=1) -- unless an outer tracked
     * call is still in flight, which a fault inside it must name instead
     * (completed=0). */
    if (saved->id && !saved->completed) t_g925_op = *saved;
}
/* g925-diag-v2: snapshot fast-HLE memcpy/memset (post-Present path).
 * r: 1=rcx(dst) 2=rdx(src/val) 8=r8(size) 4=rsp, [rsp]=guest caller. */
static int g925_fast_op_begin(uint8_t fast_id, const uint64_t *r)
{
    int id = fast_id == HF_MEMCPY ? G925_OP_MEMCPY
           : fast_id == HF_MEMSET ? G925_OP_MEMSET : G925_OP_NONE;
    if (!id || !g925_diag_window()) return 0;
    memset(&t_g925_op, 0, sizeof t_g925_op);
    t_g925_op.id = (uint8_t)id;
    t_g925_op.seq = __atomic_add_fetch(&g_g925_op_seq, 1, __ATOMIC_RELAXED);
    t_g925_op.a[0] = r[1]; t_g925_op.a[1] = r[2]; t_g925_op.a[2] = r[8];
    t_g925_op.caller = r[4] ? rd64(r[4]) : 0;
    t_g925_op.tid = t_reg ? t_reg->tid : 0;
    t_g925_op.size = r[8];
    t_g925_op.suspicious = (uint8_t)g925_op_suspicious(id, t_g925_op.a, t_g925_op.size);
    unsigned n = __atomic_add_fetch(&g_g925_op_calls[id], 1, __ATOMIC_RELAXED);
    int bounded = n <= 8 || n == 100 || n == 1000 || n == 10000 ||
                  n == 100000 || n == 1000000;
    if (!bounded && t_g925_op.suspicious &&
        __atomic_add_fetch(&g_g925_op_suspicious_logged, 1, __ATOMIC_RELAXED) <= 64)
        bounded = 1;
    t_g925_op.logged = (uint8_t)bounded;
    if (bounded) {
        char buf[384];
        g925_op_format(&t_g925_op, buf, sizeof buf);
        w64_log_error("[g925-op] g925-diag-v2 phase=begin %s", buf);
    }
    return 1;
}
static void g925_fast_op_end(int tracked, uint64_t ret)
{
    if (!tracked) return;
    t_g925_op.completed = 1;
    t_g925_op.ret = ret;
    if (t_g925_op.logged) {
        char buf[384];
        g925_op_format(&t_g925_op, buf, sizeof buf);
        w64_log_error("[g925-op] g925-diag-v2 phase=end %s", buf);
    }
}
/* One host-function call with the suspend-park protocol + g925 snapshot. */
static void dispatch_slot(CPU *c, slot_t *s, uint64_t i)
{
    g925_op_t saved;
    if (!s->fn) {
        int tracked = g925_op_begin(c, s, &saved);
        unimpl_import(c);
        if (tracked) g925_op_end(c, &saved);
        return;
    }
    if (t_reg) {
        int64_t sv = t_reg->slot;
        if (t_reg->suspend) w64_park();
        t_reg->slot = (int64_t)i;
        int tracked = g925_op_begin(c, s, &saved);
        s->fn(c);
        if (tracked) g925_op_end(c, &saved);
        t_reg->slot = sv;
        if (t_reg->suspend) w64_park();
    } else {
        int tracked = g925_op_begin(c, s, &saved);
        s->fn(c);
        if (tracked) g925_op_end(c, &saved);
    }
}

void dispatch(CPU *c, uint64_t target)
{
    uint64_t k = target - HLE_BASE;
    if (k < (uint64_t)W64_SENT_SLOTS * HLE_STRIDE) {
        uint64_t i = k / HLE_STRIDE;
        hle_count(i);
        slot_t *s = &g_slots[i];
        if (g_slot_stat) {
            if (g_slot_stat < 0) { g_slot_stat = getenv("W64_GLSTAT") != NULL; if (g_slot_stat) g_slot_calls = calloc(W64_SENT_SLOTS, sizeof *g_slot_calls); }
            if (g_slot_calls) __atomic_fetch_add(&g_slot_calls[i], 1, __ATOMIC_RELAXED);
        }
        if (w64_trace) w64_log("[imp] %s", s->name);
        /* Boot import trace (device log 2026-12-13 23:15): guest entry and
         * crashpad init reached, then silence before SteamAPI_Init/DXGI --
         * main thread waits somewhere that does not log (not an INFINITE
         * WaitForSingleObject: only 8 logged). Until first Present, log the
         * first 3 calls of every import with caller+tid, then at powers
         * of ten only (every-1000th flooded the 23:42 log: strlen x151k,
         * QueryPerformanceCounter x90k, drowning the actual blocker),
         * so the last [boot-imp] lines + watchdog slot name the exact wait.
         * Stops permanently at first Present (no gameplay cost/heat). */
        if (!w64_present_started()) {
            static unsigned *boot_calls;
            if (!boot_calls) {
                unsigned *p = calloc(W64_SENT_SLOTS, sizeof *p);
                unsigned *exp = NULL;
                if (!__atomic_compare_exchange_n(&boot_calls, &exp, p, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) free(p);
            }
            unsigned n = __atomic_add_fetch(&boot_calls[i], 1, __ATOMIC_RELAXED);
            if (n <= 3 || n == 1000 || n == 10000 || n == 100000 ||
                n == 1000000 || n == 10000000)
                w64_log_error("[boot-imp] %s!%s #%u tid %#llx from %#llx",
                              s->dll ? s->dll : "?", s->name ? s->name : "?", n,
                              (unsigned long long)(t_reg ? t_reg->tid : 0),
                              (unsigned long long)rd64(c->rsp));
        }
        t_cur_slot = i;
        dispatch_slot(c, s, i);
        return;
    }
    /* Fast path for native COM methods (DXVK D3D11/DXGI): host code never overlaps
     * guest PE VAs, so check before probing the 16 MB guest function hash table. */
    if (w64_native_code(target)) {
        static uint32_t ncslot = (uint32_t)-1;
        if (ncslot == (uint32_t)-1) ncslot = w64_import_slot("native", "COM method");
        t_cur_slot = ncslot;
        if (t_reg) {
            int64_t sv = t_reg->slot;
            if (t_reg->suspend) w64_park();
            t_reg->slot = (int64_t)ncslot; w64_native_call(c, target); t_reg->slot = sv;
            if (t_reg->suspend) w64_park();
        } else w64_native_call(c, target);
        return;
    }
    void (*fn)(CPU *) = ht_lookup(target);
    if (fn) { fn(c); return; }
    /* An import/dynapi thunk (`jmp [rip+disp]`) that is only ever used through
     * its address never made it into the catalog: follow the pointer. */
    w64_module_t *tm = w64_module_by_va(target);
    if (tm && target + 7 < tm->base + tm->size) {
        const uint8_t *b = (const uint8_t *)(uintptr_t)target;
        int rex = b[0] == 0x48;
        if (b[rex] == 0xFF && b[rex + 1] == 0x25) {
            int32_t disp;
            memcpy(&disp, b + rex + 2, 4);
            uint64_t slot = target + (uint64_t)(rex + 6) + (uint64_t)(int64_t)disp;
            dispatch(c, rd64(slot));
            return;
        }
    }
#ifdef W64_LAZY_JIT
    extern int w64_jit_dispatch(CPU *c, uint64_t target);
    extern int w64_jit_has_target(uint64_t target);
    extern int w64_jit_aot_locked(void);
    if (tm && w64_jit_aot_locked() && !w64_jit_has_target(target)) {
        /* AOT miss: re-entering w64_jit_dispatch would recurse
         * dispatch->jit->dispatch until host stack overflow (device log
         * 2026-12-13 22:22). Fail loudly with the exact target instead;
         * the fix is harvest coverage, never silent JIT fallback. */
        w64_fatal(c, "AOT miss: unharvested guest target %#llx (no JIT fallback)",
                  (unsigned long long)target);
    }
    if (tm && w64_jit_dispatch(c, target)) return;
#endif
    if (target == 0) w64_fatal(c, "call to NULL");
    w64_fatal(c, "dispatch to unknown guest address %#llx", (unsigned long long)target);
}

void dispatch_jmp(CPU *c, uint64_t target) { dispatch(c, target); }

/* eh64.c bookkeeping: the shadow call-stack depth is not tracked here. */
int  es3_cs_depth_get(void) { return 0; }
void es3_cs_depth_set(int d) { (void)d; }

/* ------------------------------------------------------------------ handles */
typedef struct { int type; void *obj; } hent_t;
#define HMAX 65536
static hent_t g_handles[HMAX];
static pthread_mutex_t g_h_mu = PTHREAD_MUTEX_INITIALIZER;

uint64_t w64_handle_new(int type, void *obj)
{
    pthread_mutex_lock(&g_h_mu);
    for (int i = 16; i < HMAX; i++)
        if (g_handles[i].type == H_FREE) {
            g_handles[i].type = type; g_handles[i].obj = obj;
            pthread_mutex_unlock(&g_h_mu);
            return (uint64_t)i * 4;
        }
    pthread_mutex_unlock(&g_h_mu);
    return 0;
}

static int h_index(uint64_t h) { return (h & 3) || h / 4 >= HMAX ? -1 : (int)(h / 4); }

void *w64_handle_get(uint64_t h, int type)
{
    int i = h_index(h);
    if (i < 0 || g_handles[i].type == H_FREE) return NULL;
    if (type && g_handles[i].type != type) return NULL;
    return g_handles[i].obj;
}

int w64_handle_type(uint64_t h) { int i = h_index(h); return i < 0 ? H_FREE : g_handles[i].type; }

void w64_handle_close(uint64_t h)
{
    int i = h_index(h);
    if (i < 0) return;
    pthread_mutex_lock(&g_h_mu);
    g_handles[i].type = H_FREE; g_handles[i].obj = NULL;
    pthread_mutex_unlock(&g_h_mu);
}

/* ------------------------------------------------------------------ TEB / TLS */
static uint8_t *g_peb;
static __thread CPU *t_cpu;
static atomic_uint g_next_tid = 0x1000;
__thread uint64_t w64_preset_tid;
uint64_t w64_alloc_tid(void) { return atomic_fetch_add(&g_next_tid, 4); }

void w64_set_last_error(uint32_t e) { if (w64_teb) memcpy(w64_teb + TEB_LAST_ERROR, &e, 4); }
uint32_t w64_get_last_error(void) { uint32_t e = 0; if (w64_teb) memcpy(&e, w64_teb + TEB_LAST_ERROR, 4); return e; }


/* Guest stack + TEB + implicit TLS block for the calling host thread. */
void w64_thread_attach(CPU *c)
{
    size_t stack_sz = 16u << 20;
    uint8_t *stk = mmap(NULL, stack_sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (stk == MAP_FAILED) w64_fatal(NULL, "guest stack mmap failed");
    uint8_t *teb = calloc(1, TEB_SIZE);
    uint64_t hi = (uint64_t)(uintptr_t)(stk + stack_sz), lo = (uint64_t)(uintptr_t)stk;
    memcpy(teb + TEB_STACK_BASE, &hi, 8);
    memcpy(teb + TEB_STACK_LIMIT, &lo, 8);
    uint64_t self = (uint64_t)(uintptr_t)teb, peb = (uint64_t)(uintptr_t)g_peb;
    memcpy(teb + TEB_SELF, &self, 8);
    memcpy(teb + TEB_PEB, &peb, 8);
    uint64_t pid = 0x100, tid = w64_preset_tid ? w64_preset_tid : atomic_fetch_add(&g_next_tid, 4);
    memcpy(teb + TEB_PID, &pid, 8);
    memcpy(teb + TEB_TID, &tid, 8);
    { uint64_t ap = w64_tls_array_new(); memcpy(teb + TEB_TLS_PTR, &ap, 8); }
    w64_teb = teb;
    memset(c, 0, sizeof *c);
    c->rsp = hi - 0x100;
    c->mxcsr = 0x1F80;
    t_cpu = c;
    pthread_mutex_lock(&g_slot_mu);
    t_reg = NULL;
    for (int i = 0; i < g_nthreads && !t_reg; i++) if (!g_threads[i].c) t_reg = &g_threads[i];   /* entry of an exited thread */
    if (!t_reg && g_nthreads < 256) t_reg = &g_threads[g_nthreads++];
    if (t_reg) { t_reg->c = c; t_reg->teb = teb; t_reg->slot = -1; t_reg->tid = tid;
                 t_reg->inf.fn = t_reg->inf.rsp = t_reg->inf.seq = t_reg->inf.cs = 0; }
    w64_inflight = t_reg ? &t_reg->inf : NULL;   /* inflight-v1; NULL only past 256 threads */
    g_live_threads++;
    pthread_mutex_unlock(&g_slot_mu);
}

CPU *w64_cpu(void)
{
    if (!t_cpu) {
        CPU *c = calloc(1, sizeof(CPU));
        w64_thread_attach(c);
        w64_modules_thread_attach(c);       /* TLS callbacks + DllMain(DLL_THREAD_ATTACH) */
    }
    return t_cpu;
}

/* Undo w64_thread_attach when a guest thread ends (CreateThread / thread pool work): guest stack,
 * TEB (+ TLS expansion slots), implicit TLS block and the CPU struct. The game starts short-lived
 * threads all the time; keeping them would grow memory for as long as the game runs. */
void w64_thread_detach(void)
{
    CPU *c = t_cpu;
    uint8_t *teb = w64_teb;
    if (!c || !teb) return;
    w64_inflight = NULL;   /* inflight-v1: stop recording before the entry can be reused */
    pthread_mutex_lock(&g_slot_mu);
    if (t_reg) { t_reg->c = NULL; t_reg->teb = NULL; t_reg->slot = -1; t_reg->tid = 0;
                 t_reg->inf.fn = t_reg->inf.rsp = t_reg->inf.seq = t_reg->inf.cs = 0; }
    g_live_threads--;
    pthread_mutex_unlock(&g_slot_mu);
    t_reg = NULL;
    uint64_t hi, lo, tlsp, ex;
    memcpy(&hi, teb + TEB_STACK_BASE, 8);
    memcpy(&lo, teb + TEB_STACK_LIMIT, 8);
    memcpy(&tlsp, teb + TEB_TLS_PTR, 8);
    memcpy(&ex, teb + TEB_TLS_EXP, 8);
    w64_tls_array_free(tlsp);
    if (ex) free((void *)(uintptr_t)ex);
    w64_teb = NULL;
    t_cpu = NULL;
    munmap((void *)(uintptr_t)lo, (size_t)(hi - lo));
    free(teb);
    free(c);
}

uint64_t w64_thread_id(void) { return w64_teb ? rd64((uint64_t)(uintptr_t)w64_teb + TEB_TID) : 0; }

/* ------------------------------------------------------------------ host -> guest */
#define W64_RET_MAGIC 0x00000000E5E2FFF0ull

uint64_t w64_callv(CPU *c, uint64_t fn, int n, const uint64_t *args, unsigned float_mask)
{
    uint64_t save_rsp = c->rsp, save_rip = c->rip;
    uint64_t sp = (c->rsp - 0x40) & ~15ull;
    int nst = n > 4 ? n - 4 : 0;
    sp -= (uint64_t)(0x20 + 8 * nst);
    sp &= ~15ull;
    for (int k = 0; k < nst; k++) wr64(sp + 0x20 + 8 * (uint64_t)k, args[4 + k]);
    uint64_t *r[4] = { &c->rcx, &c->rdx, &c->r8, &c->r9 };
    for (int k = 0; k < n && k < 4; k++) {
        *r[k] = args[k];
        if (float_mask & (1u << k)) { c->xmm[k].u64[0] = args[k]; c->xmm[k].u64[1] = 0; }
    }
    c->rsp = sp;
    push64(c, W64_RET_MAGIC);
    dispatch(c, fn);
    if (c->rsp != sp)
        w64_log("[call] %#llx returned with rsp off by %lld", (unsigned long long)fn, (long long)(c->rsp - sp));
    c->rsp = save_rsp;
    c->rip = save_rip;
    return c->rax;
}

uint64_t w64_call(CPU *c, uint64_t fn, int n, ...)
{
    uint64_t a[16] = { 0 };
    va_list ap;
    va_start(ap, n);
    for (int i = 0; i < n && i < 16; i++) a[i] = va_arg(ap, uint64_t);
    va_end(ap);
    return w64_callv(c, fn, n, a, 0);
}

/* ------------------------------------------------------------------ loader */
static uint32_t u32at(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint16_t u16at(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static uint64_t u64at(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

int w64_load(const char *gamedir)
{
    w64_g925_stage_detail("w64-load-begin", gamedir ? gamedir : "(null)");
    /* Reserve the sentinel range so no host allocation can land there. */
    void *sres = mmap((void *)(uintptr_t)(HLE_BASE & ~0xFFFFull), (size_t)W64_SENT_SLOTS * HLE_STRIDE + 0x10000,
                      PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (sres == MAP_FAILED) w64_log("warning: could not reserve the sentinel range (%s)", strerror(errno));
    { void w64_fonts_init(void); w64_fonts_init(); }
    { char td[1200]; snprintf(td, sizeof td, "%s/C", w64_userdir); mkdir(td, 0777); snprintf(td, sizeof td, "%s/C/Temp", w64_userdir); mkdir(td, 0777); }
    { void w64_memreport_start(void); w64_memreport_start(); }
    w64_g925_stage("modules-init-begin");
    if (w64_modules_init(gamedir)) { w64_g925_stage("modules-init-failed"); return -1; }
    w64_g925_stage("modules-init-done");
    w64_module_t *exe = &g_mods[0];
    uint64_t base = exe->base;
    w64_image_base = base;
    w64_image_size = exe->size;
    w64_entry = exe->entry;
    es3_eh_image_base = base;
    g_image_delta = 0;

    /* PEB: the fields the static CRT and common library code read directly */
    g_peb = calloc(1, 0x1000);
    memcpy(g_peb + 0x10, &base, 8);          /* ImageBaseAddress */
    {
        uint8_t *pp = calloc(1, 0x800);      /* RTL_USER_PROCESS_PARAMETERS */
        uint32_t ml = 0x800;
        memcpy(pp, &ml, 4); memcpy(pp + 4, &ml, 4);
        static uint16_t img[] = u"C:\\Game\\ROTTR.exe", cmd[] = u"\"C:\\Game\\ROTTR.exe\"", cwd[] = u"C:\\Game\\";
        uint16_t l;
        uint64_t q;
        l = (uint16_t)(sizeof img - 2); memcpy(pp + 0x60, &l, 2); l += 2; memcpy(pp + 0x62, &l, 2); q = (uint64_t)(uintptr_t)img; memcpy(pp + 0x68, &q, 8);
        l = (uint16_t)(sizeof cmd - 2); memcpy(pp + 0x70, &l, 2); l += 2; memcpy(pp + 0x72, &l, 2); q = (uint64_t)(uintptr_t)cmd; memcpy(pp + 0x78, &q, 8);
        l = (uint16_t)(sizeof cwd - 2); memcpy(pp + 0x38, &l, 2); l += 2; memcpy(pp + 0x3A, &l, 2); q = (uint64_t)(uintptr_t)cwd; memcpy(pp + 0x40, &q, 8);
        q = (uint64_t)(uintptr_t)pp; memcpy(g_peb + 0x20, &q, 8);
        uint8_t *ldr = calloc(1, 0x100);     /* PEB_LDR_DATA with empty module lists */
        uint32_t len = 0x58, init = 1;
        memcpy(ldr, &len, 4); memcpy(ldr + 4, &init, 4);
        for (int k = 0; k < 3; k++) { q = (uint64_t)(uintptr_t)(ldr + 0x10 + 16 * k); memcpy(ldr + 0x10 + 16 * k, &q, 8); memcpy(ldr + 0x18 + 16 * k, &q, 8); }
        q = (uint64_t)(uintptr_t)ldr; memcpy(g_peb + 0x18, &q, 8);
        q = 0x150000ull; memcpy(g_peb + 0x30, &q, 8);   /* ProcessHeap */
        /* FastPebLock (0x38) and LoaderLock (0x110): RTL_CRITICAL_SECTIONs.
         * ROTTR's CRT reads PEB->LoaderLock->OwningThread (+0x10) directly to
         * test whether the current thread holds the loader lock; a NULL
         * LoaderLock crashed at addr 0x10 after PreInit. Zeroed = unheld. */
        uint8_t *fpl = calloc(1, 0x28), *ll = calloc(1, 0x28);
        int32_t lc = -1; memcpy(fpl + 8, &lc, 4); memcpy(ll + 8, &lc, 4); /* LockCount */
        q = (uint64_t)(uintptr_t)fpl; memcpy(g_peb + 0x38, &q, 8);
        q = (uint64_t)(uintptr_t)ll; memcpy(g_peb + 0x110, &q, 8);
        uint32_t v;
        v = 10; memcpy(g_peb + 0x118, &v, 4);           /* OSMajorVersion */
        v = 0; memcpy(g_peb + 0x11C, &v, 4);
        uint16_t b = 19045; memcpy(g_peb + 0x120, &b, 2);
        v = 2; memcpy(g_peb + 0x124, &v, 4);            /* OSPlatformId */
        v = 8; memcpy(g_peb + 0xB8, &v, 4);             /* NumberOfProcessors */
    }
    ht_build();
    w64_g925_stage("dispatch-table-done");
#ifdef W64_LAZY_JIT
    { extern int w64_jit_setup(const char *userdir);
      if (w64_jit_setup(w64_userdir)) { w64_g925_stage("aot-setup-failed"); return -1; } }
#endif
    w64_g925_stage("w64-load-done");
    return 0;
}

/* Last guest file IO, for the freeze dump (updated on open/read/write). */
static pthread_mutex_t g_io_mu = PTHREAD_MUTEX_INITIALIZER;
static char g_last_io[1200] = "(none)";
static uint64_t g_last_io_ns;
static unsigned long long g_io_reads, g_io_bytes;
void w64_note_io(const char *op, const char *path, long long n)
{
    /* core-only-v1 took a mutex + 1200-byte snprintf + clock on EVERY
     * ReadFile -- tiger loading is thousands of reads from several guest
     * threads, so the freeze diagnostic itself serialized loading. Now
     * atomic counters only; the path string updates at most 4x/s. */
    if (op[0] == 'r') {
        __atomic_add_fetch(&g_io_reads, 1, __ATOMIC_RELAXED);
        if (n > 0) __atomic_add_fetch(&g_io_bytes, (unsigned long long)n, __ATOMIC_RELAXED);
    }
    uint64_t now = w64_now_ns();
    if (now - __atomic_load_n(&g_last_io_ns, __ATOMIC_RELAXED) < 250000000ull) return;
    if (pthread_mutex_trylock(&g_io_mu)) return;
    snprintf(g_last_io, sizeof g_last_io, "%s %s (%lld)", op, path ? path : "?", n);
    g_last_io_ns = now;
    pthread_mutex_unlock(&g_io_mu);
}
void w64_io_stats(unsigned long long *reads, unsigned long long *read_mb, unsigned long long *dat, unsigned long long *dat_absent)
{
    extern void w64_dat_stats(unsigned long long *, unsigned long long *);
    *reads = __atomic_load_n(&g_io_reads, __ATOMIC_RELAXED);
    *read_mb = __atomic_load_n(&g_io_bytes, __ATOMIC_RELAXED) >> 20;
    w64_dat_stats(dat, dat_absent);
}

/* dxvk-stage-v1/v2 (issue #1): DXVK 1.9 internal stage counters, noted by
 * prepare.py patches (0 OMSet enter, 1 OMSet after flush, 2 OMSetUAV enter,
 * 3 OMSetUAV after flush, 4 CS flushCommandList submit, 5 HpFlushImplicit,
 * 6 UpdateSubresource enter, 7 after its FlushImplicit, 9/10 same for
 * UpdateSubresource1, 8/11 Present enter/exit -- a6xx-waitlog-v1).
 * CI62 (660+650): OMSet balanced 284/284, render
 * thread blocked in UpdateSubresource; enter==after-flush+1 means blocked
 * in the flush, equal means blocked in the base update. Freeze dump only;
 * relaxed atomics, no gameplay logging. */
static unsigned long long g_hp_dxvk_stage[12];
void hp_dxvk_note(int i) { if (i >= 0 && i < 12) __atomic_add_fetch(&g_hp_dxvk_stage[i], 1, __ATOMIC_RELAXED); }

/* host-threads-v1 (issue #1): the freeze dump listed guest threads only;
 * the graphics CS/pipeline-compiler host threads a guest thread may be
 * waiting on were invisible. Bounded /proc/self/task census: name, state,
 * wchan. Stall-only, no gameplay cost. */
static void dump_host_threads(void)
{
    DIR *d = opendir("/proc/self/task");
    if (!d) return;
    struct dirent *de; int n = 0;
    while ((de = readdir(d)) && n < 96) {
        if (de->d_name[0] < '0' || de->d_name[0] > '9') continue;
        char path[128], comm[64] = "?", state = '?', wchan[64] = "?", syscall_[128] = "?";
        snprintf(path, sizeof path, "/proc/self/task/%s/comm", de->d_name);
        FILE *f = fopen(path, "r");
        if (f) { if (fgets(comm, sizeof comm, f)) comm[strcspn(comm, "\n")] = 0; fclose(f); }
        snprintf(path, sizeof path, "/proc/self/task/%s/stat", de->d_name);
        f = fopen(path, "r");
        if (f) { char buf[512]; if (fgets(buf, sizeof buf, f)) { char *rp = strrchr(buf, ')'); if (rp && rp[1] == ' ') state = rp[2]; } fclose(f); }
        snprintf(path, sizeof path, "/proc/self/task/%s/wchan", de->d_name);
        f = fopen(path, "r");
        if (f) { if (fgets(wchan, sizeof wchan, f)) wchan[strcspn(wchan, "\n")] = 0; fclose(f); }
        /* a6xx-waitlog-v1 (issue #1): wchan is 0 on many Android kernels,
         * which left the CI66 host threads unnamed. /proc/self/task/<tid>/
         * syscall is readable for our own threads and names the actual
         * wait: 98=futex (addr in arg0), 29=ioctl (fd arg0, KGSL request
         * arg1 -- a GPU fence/reset wait), 115=clock_nanosleep, etc.
         * "running" for a thread on-CPU. Dump-only, no gameplay cost. */
        snprintf(path, sizeof path, "/proc/self/task/%s/syscall", de->d_name);
        f = fopen(path, "r");
        if (f) { if (fgets(syscall_, sizeof syscall_, f)) syscall_[strcspn(syscall_, "\n")] = 0; fclose(f); }
        w64_log_always("[freeze] host tid %s %s state=%c wchan=%s syscall=%s", de->d_name, comm, state, wchan, syscall_);
        n++;
    }
    closedir(d);
}

static void dump_threads(const char *why, unsigned long presents, uint64_t stalled_s)
{
    char io[1200]; uint64_t io_ns;
    pthread_mutex_lock(&g_io_mu);
    snprintf(io, sizeof io, "%s", g_last_io); io_ns = g_last_io_ns;
    pthread_mutex_unlock(&g_io_mu);
    /* stall-watch-v1: dump lines are bounded and stall-only, so they use
     * w64_log_always -- w64_log_error is gated off in release builds and
     * the exported log would contain no thread state at all (issue #1). */
    w64_log_always("[freeze] %s: presents=%lu unchanged %llus, %d threads, last IO %llus ago: %s",
                  why, presents, (unsigned long long)stalled_s, g_live_threads,
                  (unsigned long long)(io_ns ? (w64_now_ns() - io_ns) / 1000000000ull : 0), io);
    /* Snapshot under lock, log after: logging flushes, and g_slot_mu blocks
     * guest thread attach/detach during legit loading. */
    static char lines[256][896]; int nl = 0;
    pthread_mutex_lock(&g_slot_mu);
    for (int i = 0; i < g_nthreads && nl < 256; i++) {
        treg_t *t = &g_threads[i];
        CPU *c = t->c;
        if (!c) continue;
        char buf[512];
        size_t o = 0;
        uint64_t base = rd64((uint64_t)(uintptr_t)t->teb + TEB_STACK_BASE);
        uint64_t limit = rd64((uint64_t)(uintptr_t)t->teb + TEB_STACK_LIMIT);
        /* inflight-v1: the fast COM/CS paths run on the AOT register file,
         * so c->rsp/c->rip can be stale exactly when a thread is blocked in
         * one of them (CI55: the waited-on thread was unnamed, dumps
         * identical). The recorded rsp is the guest stack at the blocked
         * call; scan from it when it is a valid TEB stack address, else
         * keep the old c->rsp scan -- now limit-checked too, so a stale
         * rsp below the stack cannot fault the watchdog. seq is always
         * printed: unchanged across dumps = blocked in one call, moved =
         * looping through calls. Describers are lock-free, so calling
         * them under g_slot_mu cannot deadlock on a stalled thread. */
        uint64_t inf_fn = t->inf.fn, inf_rsp = t->inf.rsp, inf_seq = t->inf.seq, inf_cs = t->inf.cs;
        uint64_t sp = (inf_rsp >= limit && inf_rsp < base && base - inf_rsp >= 8 && !(inf_rsp & 7)) ? inf_rsp : c->rsp;
        int n = 0;
        if (sp >= limit && sp < base)
            for (uint64_t pp = sp; pp + 8 <= base && n < 8 && pp < sp + 0x4000; pp += 8) {
                uint64_t v = rd64(pp);
                if (w64_module_by_va(v) && v > w64_module_by_va(v)->base + 0x1000) {
                    o += (size_t)snprintf(buf + o, sizeof buf - o, " %llx", (unsigned long long)v); n++;
                }
            }
        buf[o] = 0;
        char inf[384] = "";
        if (inf_fn) { char d[192]; w64_native_describe(inf_fn, d, sizeof d);
                      snprintf(inf + strlen(inf), sizeof inf - strlen(inf), " %s", d); }
        if (inf_cs) { char d[160]; w64_cs_describe(inf_cs, d, sizeof d);
                      snprintf(inf + strlen(inf), sizeof inf - strlen(inf), " %s", d); }
        snprintf(lines[nl++], 896, "[freeze] tid %#llx rip %#llx in %s seq=%llu%s |%s", (unsigned long long)t->tid, (unsigned long long)c->rip,
                t->slot >= 0 ? (g_slots[t->slot].name ? g_slots[t->slot].name : "?") : "-",
                (unsigned long long)inf_seq, inf, buf);
    }
    pthread_mutex_unlock(&g_slot_mu);
    for (int i = 0; i < nl; i++) w64_log_always("%s", lines[i]);
    w64_log_always("[freeze] dxvk-stage-v1 omset=%llu/%llu omsetuav=%llu/%llu cs-submit=%llu hp-flush=%llu",
        g_hp_dxvk_stage[0], g_hp_dxvk_stage[1], g_hp_dxvk_stage[2], g_hp_dxvk_stage[3],
        g_hp_dxvk_stage[4], g_hp_dxvk_stage[5]);
    w64_log_always("[freeze] dxvk-stage-v2 upd=%llu/%llu upd1=%llu/%llu",
        g_hp_dxvk_stage[6], g_hp_dxvk_stage[7], g_hp_dxvk_stage[9], g_hp_dxvk_stage[10]);
    /* a6xx-waitlog-v1: present-enter>present-exit means a thread is blocked
     * INSIDE Present (DXVK acquire/submit/frame-latency fence wait); equal
     * means Present returned and the wait is elsewhere (guest sync dump
     * below / a host thread's syscall above). KGSL nodes are best-effort:
     * "?" when the node is absent/unreadable (non-Adreno, SELinux), never
     * a failure. busy>0 with presents frozen = GPU still working/resetting;
     * busy=0 = GPU idle, the wait is a lost wake/fence, not GPU load. */
    w64_log_always("[freeze] dxvk-stage-v3 present-enter=%llu present-exit=%llu",
        g_hp_dxvk_stage[8], g_hp_dxvk_stage[11]);
    /* present-diag-v1: last real Present index/hr/age + TEST count at the
     * stall. test>0 and rising across dumps = guest polling occlusion;
     * test=0, enter==exit = guest never called Present again. */
    if (hp_present_diag_snapshot) {
        unsigned long pd_real = 0, pd_test = 0; uint32_t pd_hr = 0; int64_t pd_age = -1;
        hp_present_diag_snapshot(&pd_real, &pd_test, &pd_hr, &pd_age);
        w64_log_always("[freeze] present-diag-v1 real-presents=%lu test-presents=%lu last-present-hr=%#x last-present-age-ms=%lld",
            pd_real, pd_test, pd_hr, (long long)pd_age);
    }
    { static const char *kgsl_paths[3] = {
          "/sys/class/kgsl/kgsl-3d0/gpu_busy_percentage",
          "/sys/class/kgsl/kgsl-3d0/devfreq/cur_freq",
          "/sys/class/kgsl/kgsl-3d0/gpu_model" };
      char kv[3][64];
      for (int i = 0; i < 3; i++) {
          snprintf(kv[i], sizeof kv[i], "?");
          FILE *kf = fopen(kgsl_paths[i], "r");
          if (kf) { if (fgets(kv[i], sizeof kv[i], kf)) kv[i][strcspn(kv[i], "\n")] = 0; fclose(kf); }
      }
      w64_log_always("[freeze] a6xx-waitlog-v1 kgsl busy=%s cur-freq=%s gpu-model=%s", kv[0], kv[1], kv[2]); }
    dump_host_threads();
    w64_sync_dump();
}

/* cpu-perf-v2: drain the 1/32 HLE samples and log the top imports of the
 * last watchdog window (~10 s), estimated calls = samples*32. This is
 * what settles whether ~150k HLE/frame is main-thread work or worker
 * threads polling time/sync while the frame is long. */
static void hle_top_report(int log_it)
{
    int top[12] = { 0 }; uint32_t topn[12] = { 0 }; unsigned long long total = 0;
    for (int i = 0; i < (int)W64_SENT_SLOTS; i++) {
        uint32_t n = __atomic_exchange_n(&g_hle_samples[i], 0, __ATOMIC_RELAXED);
        if (!n) continue;
        total += n;
        for (int k = 0; k < 12; k++)
            if (n > topn[k]) {
                memmove(&top[k + 1], &top[k], (11 - k) * sizeof top[0]);
                memmove(&topn[k + 1], &topn[k], (11 - k) * sizeof topn[0]);
                top[k] = i; topn[k] = n; break;
            }
    }
    static unsigned long long fast_last;
    unsigned long long fast_now = __atomic_load_n(&g_hle_fast_total, __ATOMIC_RELAXED);
    unsigned long long fast = fast_now - fast_last;
    fast_last = fast_now;
    if (!total || !log_it) return;   /* boot window drained, not logged */
    char buf[1024]; size_t o = 0;
    for (int k = 0; k < 12 && topn[k] && o < sizeof buf - 96; k++)
        o += (size_t)snprintf(buf + o, sizeof buf - o, " %s~%lluk",
                              g_slots[top[k]].name ? g_slots[top[k]].name : "?",
                              (unsigned long long)topn[k] * 32 / 1000);
    w64_log_error("[hle-top] cpu-perf-v3 est calls/window (1/32 sampled, total ~%lluk, fast %lluk exact):%s",
                  total * 32 / 1000, fast / 1000, buf);
}

/* Boot + freeze watchdog. The old one exited at first Present, so the
 * 2026-12-14 Mountain Peak freeze (1000 presents, then 0 FPS, CPU 16%,
 * GPU 0%) exported no thread state at all. Now it stays armed: 1 s tick,
 * dump when the present count has not moved for 5 s (boot or in game),
 * then again every 15 s while still stalled, and log recovery. Idle cost
 * is one atomic read per second. */
/* stall-watch-v1: armed by default in release (10 s without a Present),
 * but sparse: no periodic [load]/[hle-top] lines and at most 3 dumps per
 * stall episode, so a healthy session logs nothing and a frozen one names
 * its wait in the exported log. Explicit W64_WATCH=<s> keeps the old
 * verbose behaviour; W64_WATCH=0 disables. Idle cost: 1 atomic read/s. */
static int g_watch_sparse;
static void *watchdog(void *arg)
{
    uint64_t threshold_s = (uint64_t)(intptr_t)arg;
    if (!threshold_s) threshold_s = 5;
    unsigned long last = 0;
    uint64_t since = w64_now_ns(), last_dump = 0;
    int stalled = 0, dumps = 0; uint64_t t0 = w64_now_ns(), last_load = 0;
    unsigned long long last_nullwaits = 0;
    for (;;) {
        sleep(1);
        /* present-diag-v1: key the stall on REAL presents. hp_present_count
         * includes DXGI_PRESENT_TEST, so a guest looping Present(TEST)
         * after one real Present kept resetting this watchdog forever and
         * no freeze dump was ever taken (issue #21 shape). */
        unsigned long now_p = hp_real_present_count ? hp_real_present_count()
                              : (hp_present_count ? hp_present_count() : 0);
        uint64_t now = w64_now_ns();
        if (w64_backgrounded()) {
            /* Present is parked in the WSI gate by design: no [load] lines,
             * no freeze dumps, and rebase the timers so resume does not
             * instantly dump a "stall" that was just the user leaving. */
            last = now_p; since = now; last_dump = 0; stalled = 0; dumps = 0; last_load = now;
            continue;
        }
        if (!g_watch_sparse && now - last_load >= 10ull * 1000000000ull) { /* sparse loading timeline */
            last_load = now;
            unsigned long long rd, mb, dat, ab; w64_io_stats(&rd, &mb, &dat, &ab);
            unsigned long long ex, miss, ciok, cird, svrd, rdms;
            w64_path_stats(&ex, &miss, &ciok, &cird, &svrd, &rdms);
            char callers[512]; unsigned long long invalid = 0;
            unsigned long long nullwaits = w64_wait_null_stats(&invalid, callers, sizeof callers);
            /* fix-v1 counters, all cumulative atomics: path-exact = ci_resolve
             * lstat hit, path-miss = exact path missing (case walk entered),
             * ci-ok = walk result verified to exist and fit, ci-readdirs/save-readdirs = opendir scans,
             * read-ms = time inside ReadFile read/pread summed over threads
             * (CRT fread is not counted, same as reads=), nullwaits = waits on
             * a NULL handle, invalidwaits = waits on other unresolved handles. */
            w64_log_error("[load] load-v1 t=+%llus presents=%lu reads=%llu read=%lluMB save-lookups=%llu absent=%llu "
                          "path-exact=%llu path-miss=%llu ci-ok=%llu ci-readdirs=%llu save-readdirs=%llu read-ms=%llu "
                          "nullwaits=%llu invalidwaits=%llu",
                (unsigned long long)((now - t0) / 1000000000ull), now_p, rd, mb, dat, ab,
                ex, miss, ciok, cird, svrd, rdms, nullwaits, invalid);
            hle_top_report(now_p != 0);
            if (nullwaits != last_nullwaits) {
                last_nullwaits = nullwaits;
                w64_log_error("[wait] fix-v1 NULL-handle waits=%llu by caller: %s", nullwaits, callers);
            }
        }
        if (now_p != last) {
            if (stalled) w64_log_always("[freeze] recovered: presents %lu -> %lu", last, now_p);
            last = now_p; since = now; stalled = 0; dumps = 0; last_dump = 0;
            continue;
        }
        uint64_t still_s = (now - since) / 1000000000ull;
        /* Before the first Present, slow boot loading is normal: allow 30 s.
         * After presents have started, 10 s of none is a stall (issue #1). */
        uint64_t eff_s = now_p ? threshold_s : (threshold_s > 30 ? threshold_s : 30);
        if (still_s >= eff_s && dumps < 3 && (!last_dump || now - last_dump >= 15ull * 1000000000ull)) {
            stalled = 1; last_dump = now; dumps++;
            { void w64_live_dump(void); if (getenv("W64_ALLOCLOG")) w64_live_dump(); }
            dump_threads(now_p ? "FROZEN in game" : "stuck boot, 0 presents", now_p, still_s);
        }
    }
    return NULL;
}

/* ---- sampling profiler (W64_PROF=1): guest rip of every thread at ~1 kHz ---- */
static uint64_t func_of(uint64_t rip)
{
    for (int m = 0; m < w64_nmodspecs; m++) {
        const recomp_entry_t *t = w64_modspecs[m].disp;
        int n = (int)*w64_modspecs[m].ndisp;
        if (!n || rip < t[0].va || rip > t[n - 1].va + 0x100000) continue;
        int lo = 0, hi = n - 1, best = -1;
        while (lo <= hi) {
            int mid = (lo + hi) / 2;
            if (t[mid].va <= rip) { best = mid; lo = mid + 1; } else hi = mid - 1;
        }
        if (best >= 0) return t[best].va;
    }
    return 0;
}
#define PROF_N 8192
static struct { uint64_t va; uint64_t n; } g_prof[PROF_N];
static void prof_add(uint64_t f)
{
    uint32_t h = (uint32_t)((f * 0x9E3779B97F4A7C15ull) >> 51) & (PROF_N - 1);
    for (int k = 0; k < PROF_N; k++, h = (h + 1) & (PROF_N - 1)) {
        if (g_prof[h].va == f) { g_prof[h].n++; return; }
        if (!g_prof[h].va) { g_prof[h].va = f; g_prof[h].n = 1; return; }
    }
}
static void *profiler(void *arg)
{
    /* every 20 s: top guest functions and host imports (by name) of that window, per mille of
     * the samples of all threads; idle waits inside imports count too, so read them as "where
     * the threads are", not only "what burns CPU" */
    (void)arg;
    uint64_t last = w64_now_ns(), total = 0;
    for (;;) {
        usleep(1000);
        pthread_mutex_lock(&g_slot_mu);
        for (int i = 0; i < g_nthreads; i++) {
            treg_t *t = &g_threads[i];
            if (!t->c) continue;
            int64_t sl = t->slot;
            if (sl >= 0) { prof_add(HLE_SENTINEL(sl)); total++; continue; }   /* inside an import */
            uint64_t rip = t->c->rip;
            if (!rip) continue;
            prof_add(func_of(rip)); total++;
        }
        pthread_mutex_unlock(&g_slot_mu);
        if (w64_now_ns() - last > 20000000000ull) {
            last = w64_now_ns();
            uint64_t top[20] = { 0 }, topn[20] = { 0 };
            for (int h = 0; h < PROF_N; h++) {
                if (!g_prof[h].va) continue;
                for (int k = 0; k < 20; k++)
                    if (g_prof[h].n > topn[k]) {
                        memmove(&top[k + 1], &top[k], (19 - k) * 8); memmove(&topn[k + 1], &topn[k], (19 - k) * 8);
                        top[k] = g_prof[h].va; topn[k] = g_prof[h].n; break;
                    }
            }
            w64_log("[prof] %llu samples (%d threads live, %d registry entries)", (unsigned long long)total, g_live_threads, g_nthreads);
            for (int k = 0; k < 20 && top[k]; k++) {
                uint64_t va = top[k];
                const char *nm = NULL;
                if (va >= HLE_SENTINEL(0) && va < HLE_SENTINEL(W64_SENT_SLOTS)) nm = g_slots[(va - HLE_SENTINEL(0)) / 8].name;
                w64_log("[prof] %5.1f%% %#llx %s", 100.0 * (double)topn[k] / (double)(total ? total : 1),
                        (unsigned long long)va, nm ? nm : "");
            }
            memset(g_prof, 0, sizeof g_prof);
            total = 0;
        }
    }
    return NULL;
}

int w64_run_entry(void)
{
    if (getenv("W64_PROF")) { pthread_t th; pthread_create(&th, NULL, profiler, NULL); }
    { const char *w = getenv("W64_WATCH");
      /* stall-watch-v1: default ON sparse (10 s); W64_WATCH=<s> verbose, =0 off.
       * Issue #1 (Adreno 660 black screen, 0 FPS) exported no thread state
       * because the watchdog was opt-in and its dump was logger-gated. */
      int secs = w ? atoi(w) : 10;
      g_watch_sparse = w == NULL;
      if (secs > 0) { pthread_t th; int e = pthread_create(&th, NULL, watchdog, (void *)(intptr_t)secs);
                      w64_log_always("[watch] stall-watch-v1 armed sparse=%d (dump at %ds without Present, max 3/episode) (pthread_create=%d) inflight-v1=com-fn+seq+cs-contended", g_watch_sparse, secs, e); } }
    w64_log_error("[cpu] cpu-perf-v3 fast-hle=time+critsec+srw-try/release+memcpy/memset/memcmp/strchr+sinf/cosf/tanf/floorf/ceilf/sqrtf/expf/logf/powf/atan2f/fmodf/fabs hle-sample=1/32 batched-counters=1 (graphics untouched, TSO mode unchanged)");
    w64_g925_stage("run-entry-begin");
    CPU *c = calloc(1, sizeof(CPU));
    w64_thread_attach(c);
    w64_g925_stage("module-attach-begin");
    if (w64_module_attach(&g_mods[0])) w64_fatal(c, "module initialisation failed");
    w64_g925_stage("module-attach-done");
    w64_log("[run] entry %#llx", (unsigned long long)w64_entry);
    { char d[64]; snprintf(d, sizeof d, "entry=%#llx", (unsigned long long)w64_entry);
      w64_g925_stage_detail("guest-entry-call", d); }
    uint64_t r = w64_call(c, w64_entry, 0);
    { char d[64]; snprintf(d, sizeof d, "ret=%#llx", (unsigned long long)r);
      w64_g925_stage_detail("guest-entry-returned", d); }
    w64_log("[run] entry returned %#llx", (unsigned long long)r);
    return (int)r;
}
