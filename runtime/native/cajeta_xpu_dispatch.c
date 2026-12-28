#include <string.h>
#include <stddef.h>
// === Cajeta runtime fragment — TEXTUALLY #included into cajeta_runtime.c
// --- registered kernel modules (device images keyed by entry name + backend) -
// Each backend's ctor registers ITS image per @Kernel; backend -1 matches any requester.
struct cajeta_xpu_module {
    char name[256];
    int backend;      // CAJ_XPU_* id of the image's consumer, or -1 (legacy/any)
    const void* image;
    uint64_t len;     // image byte length (SPIR-V needs it; CUDA/HIP ignore it)
    void* module;     // CUmodule/hipModule, lazily loaded
    void* function;   // CUfunction/hipFunction, lazily resolved
    // The module's launch-time specialization globals, resolved once per load:
    // 0 not asked, 1 the module has none, 2 it has them at specCountG.
    int specState;
    cajeta_cudeviceptr specCountG;
    int32_t lastSpecCount;   // the count last written, -1 when unknown
    // The module's alignment fault record (a checked `align:` build,
    // kernel-load-alignment Unit 5): 0 not asked, 1 none, 2 at alignFaultG.
    int alignState;
    cajeta_cudeviceptr alignFaultG;
    // The module's per-element placement flag (an nvptx tile off wmma's alignment,
    // coop-converting-store spec 2.5): 0 not asked, 1 none, 2 at placeG.
    int placeState;
    cajeta_cudeviceptr placeG;
    // A Vulkan "$d2" variant whose pipeline would not build (a validation layer that
    // predates the mixed-float dot refuses it): launches take the base kernel.
    int vkRefused;
    // The Vulkan rung this kernel takes on the open device (CAJ_VK_RUNG_*), 0 until resolved.
    int vkRung;
};
static struct caj_reg g_xpu_modules = { {0}, sizeof(struct cajeta_xpu_module) };
static int g_xpu_module_count;
#define CAJ_MODULE(i) ((struct cajeta_xpu_module*) caj_reg_at(&g_xpu_modules, (i)))

// Find a registered image for `name` under `backend` (-1 = any): an exact
// backend match wins, a legacy (-1) entry serves anyone. Caller holds the lock.
static struct cajeta_xpu_module* cajeta_xpu_find_module(const char* name,
                                                        int backend) {
    struct cajeta_xpu_module* wild = NULL;
    const int n = g_xpu_module_count;
    g_xpu_stat_name_scans++;
    for (int base = 0; base < n; base += CAJ_REG_CHUNK) {
        struct cajeta_xpu_module* c = CAJ_MODULE(base);
        const int end = n - base < CAJ_REG_CHUNK ? n - base : CAJ_REG_CHUNK;
        for (int k = 0; k < end; k++) {
            struct cajeta_xpu_module* m = &c[k];
            if (strncmp(m->name, name, sizeof(m->name)) != 0) continue;
            if (backend == -1 || m->backend == backend) return m;
            if (m->backend == -1 && !wild) wild = m;
        }
    }
    return wild;
}

// --- Stream -----------------------------------------------------------------
// The Stream handle (int64) is the backend stream object: 0 = the default
// stream; create() makes a real one so copies and launches queue independently.
static void cajeta_xpu_sync_active(void);
// The launch recorder (cajeta_xpu_record.c, included after launch.c).
static void caj_record_alloc(int64_t h, uint64_t bytes);
static void caj_record_free(int64_t h);

int64_t __cajeta_xpu_stream_current(void) { return 0; }   // the default stream

// --- Thread / Workgroup coordinate readers ---------------------------------
// Zero on the host emulation; device lowerings never call these.
uint32_t __cajeta_xpu_thread_x(void) { return 0; }
uint32_t __cajeta_xpu_thread_y(void) { return 0; }
uint32_t __cajeta_xpu_thread_z(void) { return 0; }
uint32_t __cajeta_xpu_thread_global_id_x(void) { return 0; }
uint32_t __cajeta_xpu_thread_global_id_y(void) { return 0; }
uint32_t __cajeta_xpu_thread_global_id_z(void) { return 0; }
uint32_t __cajeta_xpu_workgroup_x(void) { return 0; }
uint32_t __cajeta_xpu_workgroup_y(void) { return 0; }
uint32_t __cajeta_xpu_workgroup_z(void) { return 0; }
uint32_t __cajeta_xpu_workgroup_dim_x(void) { return 0; }
uint32_t __cajeta_xpu_workgroup_dim_y(void) { return 0; }
uint32_t __cajeta_xpu_workgroup_dim_z(void) { return 0; }

// --- Barrier ---------------------------------------------------------------
void __cajeta_xpu_barrier_workgroup(void) { /* no-op on CPU emulation */ }
void __cajeta_xpu_barrier_shared(void) { /* no-op on CPU emulation */ }
void __cajeta_xpu_barrier_wave(void) { /* no-op on CPU emulation */ }
void __cajeta_xpu_barrier_workgroup_memory(void) { /* host no-op; kernel path lowers to a scoped fence */ }
void __cajeta_xpu_barrier_device_memory(void) { /* host no-op; kernel path lowers to a scoped fence */ }
void __cajeta_xpu_barrier_workgroup_memory_ord(int32_t order) { (void) order; /* host no-op; kernel path lowers with the order */ }
void __cajeta_xpu_barrier_device_memory_ord(int32_t order) { (void) order; /* host no-op; kernel path lowers with the order */ }

// --- Wave ------------------------------------------------------------------
// Wave / Group / Quad host stubs: the CPU emulation is a width-1 wave, so every
// cross-lane op is the identity and the device lowerings fold them instead.
uint32_t __cajeta_xpu_wave_width(void) { return 1; }
uint32_t __cajeta_xpu_group_width(void) { return 1; }
uint32_t __cajeta_xpu_group_lane_id(void) { return 0; }
uint32_t __cajeta_xpu_group_row_id(void) { return 0; }
// Group.mac int8 tier: the lowerer intercepts this, but the symbol must exist
// for JIT materialization with the @Native arity/types (i32, v16i8, v16i8).
typedef int8_t cajeta_v16i8 __attribute__((vector_size(16)));
int32_t __cajeta_xpu_group_mac_i8(int32_t acc, cajeta_v16i8 a, cajeta_v16i8 b) {
    (void) a; (void) b;
    return acc;
}
// NOT the wave reduce: on CPU the SIMD lanes carry independent rows.
float __cajeta_xpu_group_reduce_f32(int32_t op, float value) {
    (void) op;
    return value;
}
int32_t __cajeta_xpu_group_reduce_i32(int32_t op, int32_t value) {
    (void) op;
    return value;
}
// A one-lane workgroup: the host fallback is the lane's own value.
float __cajeta_xpu_workgroup_reduce_f32(int32_t op, float value) {
    (void) op;
    return value;
}
int32_t __cajeta_xpu_workgroup_reduce_i32(int32_t op, int32_t value) {
    (void) op;
    return value;
}
int64_t __cajeta_xpu_workgroup_reduce_i64(int32_t op, int64_t value) {
    (void)op; return value;
}
// A one-lane workgroup's exclusive scan is the identity: 0, the minimum or the maximum.
int32_t __cajeta_xpu_workgroup_scan_i32(int32_t op, int32_t value) {
    (void)value; return op == 0 ? 0 : op == 1 ? INT32_MIN : INT32_MAX;
}
int64_t __cajeta_xpu_workgroup_scan_i64(int32_t op, int64_t value) {
    (void)value; return op == 0 ? 0 : op == 1 ? INT64_MIN : INT64_MAX;
}
// The signed max and min exclusive wave scans at one lane: the identity.
int32_t __cajeta_xpu_wave_prefix_smax_i32(int32_t value) { (void)value; return INT32_MIN; }
int32_t __cajeta_xpu_wave_prefix_smin_i32(int32_t value) { (void)value; return INT32_MAX; }
int64_t __cajeta_xpu_wave_prefix_smax_i64(int64_t value) { (void)value; return INT64_MIN; }
int64_t __cajeta_xpu_wave_prefix_smin_i64(int64_t value) { (void)value; return INT64_MAX; }
float __cajeta_xpu_group_reduce_f32_seg(int32_t segment, int32_t op, float value) {
    (void) segment; (void) op;
    return value;
}
int32_t __cajeta_xpu_group_stripe(int32_t n) { return n; }
uint32_t __cajeta_xpu_wave_lane_id(void) { return 0; }
bool __cajeta_xpu_wave_is_first_lane(void) { return true; }
uint32_t __cajeta_xpu_wave_shuffle_sync_u32(uint32_t value, uint32_t srcLane) {
    (void)srcLane; return value;
}
uint64_t __cajeta_xpu_wave_ballot_sync(bool predicate) {
    return predicate ? 1ULL : 0ULL;
}
uint32_t __cajeta_xpu_wave_reduce_sum_u32(uint32_t value) { return value; }
uint32_t __cajeta_xpu_wave_reduce_max_u32(uint32_t value) { return value; }
uint32_t __cajeta_xpu_wave_reduce_min_u32(uint32_t value) { return value; }
uint32_t __cajeta_xpu_wave_reduce_smax_u32(uint32_t value) { return value; }
uint32_t __cajeta_xpu_wave_reduce_smin_u32(uint32_t value) { return value; }
uint32_t __cajeta_xpu_wave_reduce_and_u32(uint32_t value) { return value; }
uint32_t __cajeta_xpu_wave_reduce_or_u32(uint32_t value) { return value; }
uint32_t __cajeta_xpu_wave_reduce_xor_u32(uint32_t value) { return value; }
// Mask-as-data spellings (compiler-generated): the guard travels as an explicit
// lane-active argument so LoopVectorize cannot scalarize the cross-lane op.
float __cajeta_xpu_wave_reduce_sum_f32(float value) { return value; }
float __cajeta_xpu_wave_reduce_max_f32(float value) { return value; }
float __cajeta_xpu_wave_reduce_min_f32(float value) { return value; }
float __cajeta_xpu_wave_reduce_sum_f32_seg(float value, uint32_t segment) { (void) segment; return value; }
float __cajeta_xpu_wave_reduce_max_f32_seg(float value, uint32_t segment) { (void) segment; return value; }
uint32_t __cajeta_xpu_wave_reduce_sum_u32_m(uint32_t value, _Bool active) { return active ? value : 0u; }
uint32_t __cajeta_xpu_wave_reduce_max_u32_m(uint32_t value, _Bool active) { return active ? value : 0u; }
uint32_t __cajeta_xpu_wave_reduce_min_u32_m(uint32_t value, _Bool active) { return active ? value : 0xFFFFFFFFu; }
uint32_t __cajeta_xpu_wave_reduce_smax_u32_m(uint32_t value, _Bool active) { return active ? value : 0x80000000u; }
uint32_t __cajeta_xpu_wave_reduce_smin_u32_m(uint32_t value, _Bool active) { return active ? value : 0x7FFFFFFFu; }
uint32_t __cajeta_xpu_wave_reduce_and_u32_m(uint32_t value, _Bool active) { return active ? value : 0xFFFFFFFFu; }
uint32_t __cajeta_xpu_wave_reduce_or_u32_m(uint32_t value, _Bool active) { return active ? value : 0u; }
uint32_t __cajeta_xpu_wave_reduce_xor_u32_m(uint32_t value, _Bool active) { return active ? value : 0u; }
float __cajeta_xpu_wave_reduce_sum_f32_m(float value, _Bool active) { return active ? value : 0.0f; }
float __cajeta_xpu_wave_reduce_max_f32_m(float value, _Bool active) { return active ? value : -3.402823466e38f; }
float __cajeta_xpu_wave_reduce_min_f32_m(float value, _Bool active) { return active ? value : 3.402823466e38f; }
// Width-1 fallback: lane 0's exclusive prefix is the identity (0 sum, 1 product).
uint32_t __cajeta_xpu_wave_prefix_sum_u32(uint32_t value) { (void)value; return 0; }
uint32_t __cajeta_xpu_wave_prefix_product_u32(uint32_t value) { (void)value; return 1; }
uint32_t __cajeta_xpu_wave_rotate_u32(uint32_t value, uint32_t delta) {
    (void)delta; return value;
}
// A one-lane wave: every shuffle form reads the lane itself.
uint32_t __cajeta_xpu_wave_shuffle_xor_u32(uint32_t value, uint32_t mask) {
    (void)mask; return value;
}
uint32_t __cajeta_xpu_wave_shuffle_up_u32(uint32_t value, uint32_t delta) {
    (void)delta; return value;
}
uint32_t __cajeta_xpu_wave_shuffle_down_u32(uint32_t value, uint32_t delta) {
    (void)delta; return value;
}
float __cajeta_xpu_wave_shuffle_sync_f32(float value, uint32_t srcLane) {
    (void)srcLane; return value;
}
float __cajeta_xpu_wave_shuffle_xor_f32(float value, uint32_t mask) {
    (void)mask; return value;
}
float __cajeta_xpu_wave_shuffle_up_f32(float value, uint32_t delta) {
    (void)delta; return value;
}
float __cajeta_xpu_wave_shuffle_down_f32(float value, uint32_t delta) {
    (void)delta; return value;
}
// The int64 forms at one lane: a shuffle and a reduce read the lane itself, the
// exclusive prefix is 0. The `_m` reduces are the mask-as-data spellings.
int64_t __cajeta_xpu_wave_shuffle_sync_i64(int64_t value, uint32_t srcLane) {
    (void)srcLane; return value;
}
int64_t __cajeta_xpu_wave_shuffle_xor_i64(int64_t value, uint32_t mask) {
    (void)mask; return value;
}
int64_t __cajeta_xpu_wave_shuffle_up_i64(int64_t value, uint32_t delta) {
    (void)delta; return value;
}
int64_t __cajeta_xpu_wave_shuffle_down_i64(int64_t value, uint32_t delta) {
    (void)delta; return value;
}
int64_t __cajeta_xpu_wave_reduce_sum_i64(int64_t value) { return value; }
int64_t __cajeta_xpu_wave_reduce_smax_i64(int64_t value) { return value; }
int64_t __cajeta_xpu_wave_reduce_smin_i64(int64_t value) { return value; }
int64_t __cajeta_xpu_wave_reduce_sum_i64_m(int64_t value, _Bool active) { return active ? value : 0; }
int64_t __cajeta_xpu_wave_reduce_smax_i64_m(int64_t value, _Bool active) { return active ? value : INT64_MIN; }
int64_t __cajeta_xpu_wave_reduce_smin_i64_m(int64_t value, _Bool active) { return active ? value : INT64_MAX; }
int64_t __cajeta_xpu_wave_prefix_sum_i64(int64_t value) { (void)value; return 0; }

uint32_t __cajeta_xpu_quad_broadcast(uint32_t value, uint32_t index) {
    (void)index; return value;
}
uint32_t __cajeta_xpu_quad_swap_horizontal(uint32_t value) { return value; }
uint32_t __cajeta_xpu_quad_swap_vertical(uint32_t value) { return value; }
uint32_t __cajeta_xpu_quad_swap_diagonal(uint32_t value) { return value; }
bool __cajeta_xpu_quad_all(bool predicate) { return predicate; }
bool __cajeta_xpu_quad_any(bool predicate) { return predicate; }

// Per-invocation bit ops: NOT cross-lane — pure scalar functions of one u32, so
// this host code is exactly what the device emits inline.
uint32_t __cajeta_xpu_bits_reverse_u32(uint32_t value) {
    value = ((value & 0x55555555u) << 1)  | ((value >> 1)  & 0x55555555u);
    value = ((value & 0x33333333u) << 2)  | ((value >> 2)  & 0x33333333u);
    value = ((value & 0x0F0F0F0Fu) << 4)  | ((value >> 4)  & 0x0F0F0F0Fu);
    value = ((value & 0x00FF00FFu) << 8)  | ((value >> 8)  & 0x00FF00FFu);
    value = (value << 16) | (value >> 16);
    return value;
}
uint32_t __cajeta_xpu_bits_count_u32(uint32_t value) {
    uint32_t c = 0;
    while (value) { value &= value - 1u; ++c; }
    return c;
}
int32_t __cajeta_xpu_bits_mul_i24(int32_t a, int32_t b) {
    return (int32_t) ((uint32_t) a * (uint32_t) b);
}
uint32_t __cajeta_xpu_bits_rotate_left_u32(uint32_t value, uint32_t amount) {
    amount &= 31u;
    return amount == 0u ? value : ((value << amount) | (value >> (32u - amount)));
}
uint32_t __cajeta_xpu_bits_rotate_right_u32(uint32_t value, uint32_t amount) {
    amount &= 31u;
    return amount == 0u ? value : ((value >> amount) | (value << (32u - amount)));
}
uint64_t __cajeta_xpu_bits_reverse_u64(uint64_t value) {
    return ((uint64_t) __cajeta_xpu_bits_reverse_u32((uint32_t) value) << 32)
         | __cajeta_xpu_bits_reverse_u32((uint32_t) (value >> 32));
}
uint32_t __cajeta_xpu_bits_count_u64(uint64_t value) {
    return __cajeta_xpu_bits_count_u32((uint32_t) value)
         + __cajeta_xpu_bits_count_u32((uint32_t) (value >> 32));
}
uint64_t __cajeta_xpu_bits_rotate_left_u64(uint64_t value, uint32_t amount) {
    amount &= 63u;
    return amount == 0u ? value : ((value << amount) | (value >> (64u - amount)));
}
uint64_t __cajeta_xpu_bits_rotate_right_u64(uint64_t value, uint32_t amount) {
    amount &= 63u;
    return amount == 0u ? value : ((value >> amount) | (value << (64u - amount)));
}
uint32_t __cajeta_xpu_bits_trailing_zeros_u32(uint32_t value) {
    uint32_t n = 0;
    if (!value) return 32u;
    while (!(value & 1u)) { value >>= 1; ++n; }
    return n;
}
uint32_t __cajeta_xpu_bits_trailing_zeros_u64(uint64_t value) {
    uint32_t lo = (uint32_t) value;
    return lo ? __cajeta_xpu_bits_trailing_zeros_u32(lo)
              : 32u + __cajeta_xpu_bits_trailing_zeros_u32((uint32_t) (value >> 32));
}
uint32_t __cajeta_xpu_bits_leading_zeros_u32(uint32_t value) {
    uint32_t n = 0;
    if (!value) return 32u;
    while (!(value & 0x80000000u)) { value <<= 1; ++n; }
    return n;
}
uint32_t __cajeta_xpu_bits_leading_zeros_u64(uint64_t value) {
    uint32_t hi = (uint32_t) (value >> 32);
    return hi ? __cajeta_xpu_bits_leading_zeros_u32(hi)
              : 32u + __cajeta_xpu_bits_leading_zeros_u32((uint32_t) value);
}
// Byte permute: result byte i is byte (selector nibble i & 7) of {lo, hi}.
uint32_t __cajeta_xpu_bits_permute_u32(uint32_t lo, uint32_t hi, uint32_t selector) {
    uint64_t bytes = ((uint64_t) hi << 32) | (uint64_t) lo;
    uint32_t out = 0;
    for (unsigned i = 0; i < 4; ++i) {
        unsigned s = (selector >> (4 * i)) & 7u;
        out |= (uint32_t) ((bytes >> (8 * s)) & 0xFFu) << (8 * i);
    }
    return out;
}

// --- CPU backend kernel registry -------------------------------------------
// The CPU backend lowers each @Kernel to a host function; its registration ctor
// calls register_cpu_kernel(name, fn) and the launch path resolves by name.
// The table GROWS: it was a fixed 256 entries until 2026-10-01, when
// cajeta-llm's test binary crossed that and whichever kernels registered
// last (ropeF32, sliceF32) were dropped in silence, their launches refused
// as "no device code registered" on a backend that had compiled them.
struct caj_cpu_kernel { const char* name; void* fn; int32_t level; int refused; };
static struct caj_cpu_kernel* g_cpu_kernels = NULL;
static int g_cpu_kernel_count = 0;
static int g_cpu_kernel_cap = 0;

// --- ISA levels (cpu-isa-variants spec 2.2, 2.3) ------------------------------
// A `--cpu=portable` program registers each kernel once per level; `host` (100)
// is the one copy a `--cpu=native` build makes, for the machine that built it.
enum {
    CAJ_CPU_LVL_NONE = -1, CAJ_CPU_LVL_V3 = 0, CAJ_CPU_LVL_V3_VNNI = 1,
    CAJ_CPU_LVL_V4 = 2, CAJ_CPU_LVL_V4_AMX = 3, CAJ_CPU_LVL_HOST = 100
};
static const char* const caj_cpu_level_names[4] = {"v3", "v3-vnni", "v4", "v4-amx"};
static int32_t g_cpu_level_detected = -3;      /* -3: not yet detected */
static int32_t g_cpu_level_override = -2;      /* -2: none */
static int g_cpu_level_env_read = 0;
static uint64_t g_cpu_level_gen = 1;           /* bumped by registrations and overrides */
static int32_t g_cpu_wave_at[4] = {0, 0, 0, 0};
static char g_cpu_level_refusal[320] = "";

const char* __cajeta_xpu_cpu_level_name(int32_t level) {
    if (level == CAJ_CPU_LVL_HOST) return "host";
    if (level < 0 || level > 3) return "none";
    return caj_cpu_level_names[level];
}

static int32_t caj_cpu_level_parse(const char* s) {
    if (!s) return -2;
    for (int i = 0; i < 4; ++i)
        if (strcmp(s, caj_cpu_level_names[i]) == 0) return i;
    if (strcmp(s, "host") == 0) return CAJ_CPU_LVL_HOST;
    return -2;
}

#if defined(__linux__)
#include <sys/syscall.h>
#endif
#if defined(__x86_64__) || defined(__i386__)
#include <cpuid.h>
#endif
/* The highest level this host runs: CPUID, XCR0 (the OS saves the state) and,
 * for AMX on Linux, the per-process tile-data grant. x86 only; -1 elsewhere. */
static int32_t caj_cpu_detect_level(void) {
#if defined(__x86_64__) || defined(__i386__)
    unsigned a, b, c, d;
    if (!__get_cpuid(1, &a, &b, &c, &d)) return CAJ_CPU_LVL_NONE;
    int osxsave = (c >> 27) & 1, avx = (c >> 28) & 1, fma = (c >> 12) & 1, f16c = (c >> 29) & 1;
    if (!osxsave || !avx) return CAJ_CPU_LVL_NONE;
    unsigned xlo, xhi;
    __asm__ volatile("xgetbv" : "=a"(xlo), "=d"(xhi) : "c"(0));
    unsigned a7 = 0, b7 = 0, c7 = 0, d7 = 0;
    if (!__get_cpuid_count(7, 0, &a7, &b7, &c7, &d7)) return CAJ_CPU_LVL_NONE;
    int avx2 = (b7 >> 5) & 1, bmi2 = (b7 >> 8) & 1;
    if (!avx2 || !bmi2 || !fma || !f16c || (xlo & 0x6) != 0x6) return CAJ_CPU_LVL_NONE;
    int32_t level = CAJ_CPU_LVL_V3;
    unsigned a71 = 0, b71 = 0, c71 = 0, d71 = 0;
    if (__get_cpuid_count(7, 1, &a71, &b71, &c71, &d71) && ((a71 >> 4) & 1))
        level = CAJ_CPU_LVL_V3_VNNI;
    int f512 = (b7 >> 16) & 1, dq = (b7 >> 17) & 1, bw = (b7 >> 30) & 1, vl = (b7 >> 31) & 1;
    int vnni512 = (c7 >> 11) & 1;
    if (f512 && dq && bw && vl && vnni512 && (xlo & 0xE0) == 0xE0) {
        level = CAJ_CPU_LVL_V4;
        int tile = (d7 >> 24) & 1, i8 = (d7 >> 25) & 1;
        if (tile && i8) {
#if defined(__linux__)
            /* ARCH_REQ_XCOMP_PERM for XFEATURE_XTILEDATA (18). */
            if (syscall(SYS_arch_prctl, 0x1023, 18) == 0) {
                __asm__ volatile("xgetbv" : "=a"(xlo), "=d"(xhi) : "c"(0));
                if ((xlo & 0x60000) == 0x60000) level = CAJ_CPU_LVL_V4_AMX;
            }
#else
            if ((xlo & 0x60000) == 0x60000) level = CAJ_CPU_LVL_V4_AMX;
#endif
        }
    }
    return level;
#else
    return CAJ_CPU_LVL_NONE;
#endif
}

int32_t __cajeta_xpu_cpu_host_level(void) {
    if (g_cpu_level_detected == -3) g_cpu_level_detected = caj_cpu_detect_level();
    if (!g_cpu_level_env_read) {
        g_cpu_level_env_read = 1;
        int32_t e = caj_cpu_level_parse(getenv("CAJETA_XPU_CPU_LEVEL"));
        if (e >= 0 && e != CAJ_CPU_LVL_HOST && g_cpu_level_override == -2) g_cpu_level_override = e;
    }
    if (g_cpu_level_override >= 0 && g_cpu_level_override < g_cpu_level_detected)
        return g_cpu_level_override;
    return g_cpu_level_detected;
}

/* Forces a LOWER level for A/B runs and tests; -2 clears. Never raises the level. */
void __cajeta_xpu_cpu_set_level_override(int32_t level) {
    g_cpu_level_override = (level >= 0 && level <= 3) ? level : -2;
    g_cpu_level_env_read = 1;
    ++g_cpu_level_gen;
}

const char* __cajeta_xpu_cpu_level_refusal(void) { return g_cpu_level_refusal; }

// Register a CPU-backend kernel under `name` at `level`; the same name and level
// replaces. The name is strdup'd, since a JIT'd ctor's string dies with its module.
void __cajeta_xpu_register_cpu_kernel_at(const char* name, int32_t level, void* fn) {
    if (!name || !fn) return;
    if (level != CAJ_CPU_LVL_HOST && (level < 0 || level > 3)) return;
    ++g_cpu_level_gen;
    for (int i = 0; i < g_cpu_kernel_count; ++i) {
        if (g_cpu_kernels[i].name && g_cpu_kernels[i].level == level
                && strcmp(g_cpu_kernels[i].name, name) == 0) {
            g_cpu_kernels[i].fn = fn;
            return;
        }
    }
    if (g_cpu_kernel_count == g_cpu_kernel_cap) {
        int cap = g_cpu_kernel_cap ? g_cpu_kernel_cap * 2 : 512;
        struct caj_cpu_kernel* grown = (struct caj_cpu_kernel*)
            realloc(g_cpu_kernels, (size_t) cap * sizeof(*grown));
        if (!grown) {
            fprintf(stderr, "cajeta.xpu: CPU kernel registry cannot grow past %d "
                    "entries; dropping '%s', whose launches will be refused\n",
                    g_cpu_kernel_cap, name);
            return;
        }
        g_cpu_kernels = grown;
        g_cpu_kernel_cap = cap;
    }
    g_cpu_kernels[g_cpu_kernel_count].name = strdup(name);
    g_cpu_kernels[g_cpu_kernel_count].fn = fn;
    g_cpu_kernels[g_cpu_kernel_count].level = level;
    g_cpu_kernels[g_cpu_kernel_count].refused = 0;
    ++g_cpu_kernel_count;
}

// Today's registration: the one copy built for the build host.
void __cajeta_xpu_register_cpu_kernel(const char* name, void* fn) {
    __cajeta_xpu_register_cpu_kernel_at(name, CAJ_CPU_LVL_HOST, fn);
}

/* The entry `name` resolves to: the highest level copy the host supports, else the
 * `host` copy, else -1 (with `lowest` the lowest level built, for the refusal). */
static int caj_cpu_resolve(const char* name, int32_t* lowest) {
    int32_t host = __cajeta_xpu_cpu_host_level();
    g_xpu_stat_name_scans++;
    int best = -1, hostCopy = -1;
    int32_t bestLevel = -1, low = 1000;
    for (int i = 0; i < g_cpu_kernel_count; ++i) {
        if (!g_cpu_kernels[i].name || strcmp(g_cpu_kernels[i].name, name) != 0) continue;
        int32_t l = g_cpu_kernels[i].level;
        if (l == CAJ_CPU_LVL_HOST) { hostCopy = i; continue; }
        if (l < low) low = l;
        if (l <= host && l > bestLevel) { bestLevel = l; best = i; }
    }
    if (lowest) *lowest = low == 1000 ? -1 : low;
    return best >= 0 ? best : hostCopy;
}

// Resolve a registered CPU kernel by name; NULL when absent or built only above
// this host's level (spec 2.5: said once a name, before anything runs in its place).
void* __cajeta_xpu_lookup_cpu_kernel(const char* name) {
    if (!name) return 0;
    int32_t lowest = -1;
    int i = caj_cpu_resolve(name, &lowest);
    if (i >= 0) return g_cpu_kernels[i].fn;
    if (lowest >= 0) {
        snprintf(g_cpu_level_refusal, sizeof g_cpu_level_refusal,
                 "cpu kernel '%s' is built for ISA level %s and above; this host runs %s",
                 name, __cajeta_xpu_cpu_level_name(lowest),
                 __cajeta_xpu_cpu_level_name(__cajeta_xpu_cpu_host_level()));
        for (int k = 0; k < g_cpu_kernel_count; ++k) {
            if (g_cpu_kernels[k].name && g_cpu_kernels[k].level == lowest
                    && strcmp(g_cpu_kernels[k].name, name) == 0 && !g_cpu_kernels[k].refused) {
                g_cpu_kernels[k].refused = 1;
                fprintf(stderr, "cajeta.xpu: %s\n", g_cpu_level_refusal);
            }
        }
    }
    return 0;
}

int32_t __cajeta_xpu_cpu_kernel_level(const char* name) {
    if (!name) return -1;
    int i = caj_cpu_resolve(name, NULL);
    return i >= 0 ? g_cpu_kernels[i].level : -1;
}

/* `Device.cpuKernelLevel(name)`: the cajeta String's bytes follow an 8-byte header. */
int32_t __cajeta_xpu_cpu_kernel_level_n(void* nameArr, int64_t len) {
    if (!nameArr || len <= 0 || len > 255) return -1;
    char name[256];
    memcpy(name, (const char*) nameArr + 8, (size_t) len);
    name[len] = 0;
    return __cajeta_xpu_cpu_kernel_level(name);
}

/* The program-wide level: the highest level copy any kernel has that the host
 * supports; `host` when only host copies exist; -1 with no kernels. Cached by
 * registration and override generation. */
int32_t __cajeta_xpu_cpu_resolved_level(void) {
    static uint64_t gen = 0;
    static int32_t cached = -1;
    if (gen == g_cpu_level_gen) return cached;
    int32_t host = __cajeta_xpu_cpu_host_level();
    int32_t best = -1, anyHost = 0;
    for (int i = 0; i < g_cpu_kernel_count; ++i) {
        int32_t l = g_cpu_kernels[i].level;
        if (l == CAJ_CPU_LVL_HOST) { anyHost = 1; continue; }
        if (l <= host && l > best) best = l;
    }
    cached = best >= 0 ? best : (anyHost ? CAJ_CPU_LVL_HOST : -1);
    gen = g_cpu_level_gen;
    return cached;
}

/* The wave a level's kernels were built at; `host` goes to the built wave below. */
void __cajeta_xpu_set_cpu_wave(int32_t lanes);
void __cajeta_xpu_set_cpu_wave_at(int32_t level, int32_t lanes) {
    if (level == CAJ_CPU_LVL_HOST) { __cajeta_xpu_set_cpu_wave(lanes); return; }
    if (level < 0 || level > 3) return;
    g_cpu_wave_at[level] = lanes < 0 ? 0 : lanes;
    ++g_cpu_level_gen;
}

/* The resolved level's built wave, 0 when none was set for it. */
static int32_t caj_cpu_level_wave(void) {
    int32_t l = __cajeta_xpu_cpu_resolved_level();
    return (l >= 0 && l <= 3) ? g_cpu_wave_at[l] : 0;
}

// --- Kernel census: what is registered, and what has actually run ------------
// A test suite that launches kernels cannot tell from its own pass count which
// kernels it reached: a route that quietly picked another variant, or a kernel
// whose launch was refused, leaves the count untouched. So the runtime keeps
// one number per kernel NAME: launches that were not refused, on whatever
// backend is active in this process. Together with the registry enumeration
// below it is the correctness gate's instrument (xpu-kernel-adaptor Unit 6):
// every registered kernel either ran under a test or names the item that will
// make it run.
struct caj_census_row { char name[256]; int64_t launches; };
static struct caj_reg g_xpu_census = { {0}, sizeof(struct caj_census_row) };
static int g_xpu_census_count = 0;
#define CAJ_CENSUS(i) ((struct caj_census_row*) caj_reg_at(&g_xpu_census, (i)))
static pthread_mutex_t g_xpu_census_lock = PTHREAD_MUTEX_INITIALIZER;

// Called by the dispatch seam after a launch the failure counter did not mark.
// The last census slot each launch-site name pointer resolved to: a launch is
// counted by one compare of its name against the slot it used last time, not
// by a scan of the table. The slot's own name is the identity, so a pointer a
// dead JIT handed to another string simply misses and rescans.
#define CAJETA_XPU_CENSUS_HINTS 1024
static struct { const char* key; int slot; } g_xpu_census_hint[CAJETA_XPU_CENSUS_HINTS];

void cajeta_xpu_census_note_launch(const char* name) {
    if (!name || !name[0]) return;
    uintptr_t hh = (uintptr_t) name;
    hh ^= hh >> 17; hh *= (uintptr_t) 0x9E3779B97F4A7C15ull; hh ^= hh >> 29;
    unsigned hint = (unsigned) hh & (CAJETA_XPU_CENSUS_HINTS - 1);
    pthread_mutex_lock(&g_xpu_census_lock);
    if (g_xpu_census_hint[hint].key == name) {
        int slot = g_xpu_census_hint[hint].slot;
        if (slot < g_xpu_census_count &&
            strncmp(CAJ_CENSUS(slot)->name, name, sizeof(CAJ_CENSUS(slot)->name)) == 0) {
            CAJ_CENSUS(slot)->launches++;
            pthread_mutex_unlock(&g_xpu_census_lock);
            return;
        }
    }
    for (int i = 0; i < g_xpu_census_count; ++i) {
        if (strncmp(CAJ_CENSUS(i)->name, name, sizeof(CAJ_CENSUS(i)->name)) == 0) {
            CAJ_CENSUS(i)->launches++;
            g_xpu_census_hint[hint].key = name;
            g_xpu_census_hint[hint].slot = i;
            pthread_mutex_unlock(&g_xpu_census_lock);
            return;
        }
    }
    struct caj_census_row* row = (struct caj_census_row*) caj_reg_make(&g_xpu_census, g_xpu_census_count);
    if (row) {
        snprintf(row->name, sizeof(row->name), "%s", name);
        row->launches = 1;
        g_xpu_census_hint[hint].key = name;
        g_xpu_census_hint[hint].slot = g_xpu_census_count;
        g_xpu_census_count++;
    }
    pthread_mutex_unlock(&g_xpu_census_lock);
}

// Launches of `name` that were not refused, in this process, on the active
// backend. STATIC native; `nameArr` is an int8[] whose payload starts at +8.
int64_t __cajeta_xpu_kernel_launch_count(void* nameArr, int64_t len) {
    if (!nameArr || len <= 0 || len > 255) return 0;
    char name[256];
    memcpy(name, (const char*) nameArr + 8, (size_t) len);
    name[len] = 0;
    int64_t n = 0;
    pthread_mutex_lock(&g_xpu_census_lock);
    for (int i = 0; i < g_xpu_census_count; ++i) {
        if (strcmp(CAJ_CENSUS(i)->name, name) == 0) { n = CAJ_CENSUS(i)->launches; break; }
    }
    pthread_mutex_unlock(&g_xpu_census_lock);
    return n;
}

// Launches that took a rung (gpu-kernel-parity 14.3.1): one row per kernel and rung, counted where the
// launcher switches to the variant, and printed as `rung-row` lines on the runtime's exit chain.
struct caj_rung_row { char name[256]; char rung[32]; int64_t launches; };
static struct caj_reg g_xpu_rungs = { {0}, sizeof(struct caj_rung_row) };
#define CAJ_RUNG(i) ((struct caj_rung_row*) caj_reg_at(&g_xpu_rungs, (i)))
static int g_xpu_rung_count = 0;
static int g_xpu_rung_reported = 0;
static pthread_mutex_t g_xpu_rung_lock = PTHREAD_MUTEX_INITIALIZER;
void __cajeta_atexit_push(void (*fn)(void*), void* arg);

static void cajeta_xpu_rung_report(void* arg) {
    (void) arg;
    pthread_mutex_lock(&g_xpu_rung_lock);
    for (int i = 0; i < g_xpu_rung_count; ++i)
        fprintf(stderr, "rung-row\t%s\t%s\t%lld\n", CAJ_RUNG(i)->name, CAJ_RUNG(i)->rung,
                (long long) CAJ_RUNG(i)->launches);
    pthread_mutex_unlock(&g_xpu_rung_lock);
}

/** One launch of `name` that ran on the rung `rung`. */
void cajeta_xpu_rung_note(const char* name, const char* rung) {
    if (!name || !name[0] || !rung || !rung[0]) return;
    pthread_mutex_lock(&g_xpu_rung_lock);
    for (int i = 0; i < g_xpu_rung_count; ++i) {
        if (strcmp(CAJ_RUNG(i)->name, name) == 0 && strcmp(CAJ_RUNG(i)->rung, rung) == 0) {
            CAJ_RUNG(i)->launches++;
            pthread_mutex_unlock(&g_xpu_rung_lock);
            return;
        }
    }
    struct caj_rung_row* row = (struct caj_rung_row*) caj_reg_make(&g_xpu_rungs, g_xpu_rung_count);
    if (row) {
        snprintf(row->name, sizeof(row->name), "%s", name);
        snprintf(row->rung, sizeof(row->rung), "%s", rung);
        row->launches = 1;
        g_xpu_rung_count++;
    }
    int first = !g_xpu_rung_reported;
    g_xpu_rung_reported = 1;
    pthread_mutex_unlock(&g_xpu_rung_lock);
    if (first) __cajeta_atexit_push(cajeta_xpu_rung_report, NULL);
}

/** Launches of `name` on the rung `rung`; both are int8[] payloads at +8. */
int64_t __cajeta_xpu_rung_launch_count(void* nameArr, int64_t len, void* rungArr, int64_t rlen) {
    if (!nameArr || !rungArr || len <= 0 || len > 255 || rlen <= 0 || rlen > 31) return 0;
    char name[256];
    char rung[32];
    memcpy(name, (const char*) nameArr + 8, (size_t) len);
    name[len] = '\0';
    memcpy(rung, (const char*) rungArr + 8, (size_t) rlen);
    rung[rlen] = '\0';
    int64_t n = 0;
    pthread_mutex_lock(&g_xpu_rung_lock);
    for (int i = 0; i < g_xpu_rung_count; ++i)
        if (strcmp(CAJ_RUNG(i)->name, name) == 0 && strcmp(CAJ_RUNG(i)->rung, rung) == 0) {
            n = CAJ_RUNG(i)->launches;
            break;
        }
    pthread_mutex_unlock(&g_xpu_rung_lock);
    return n;
}

// The registry the LAUNCH consults, enumerated: distinct kernel names with device code for the active backend, in
// registration order, as copies rebuilt when the registry or the backend changes. CPU keeps thunks, the others one
// module per (name, backend), with backend -1 serving anyone.
static char** g_xpu_names;
static int g_xpu_names_n, g_xpu_names_cap, g_xpu_names_backend = -2;
static unsigned g_xpu_names_gen;
static uint64_t g_xpu_names_cpu_gen;
static pthread_mutex_t g_xpu_names_lock = PTHREAD_MUTEX_INITIALIZER;
static int cajeta_xpu_registry_names_locked(void);

int32_t __cajeta_xpu_kernel_registry_count(void) {
    pthread_mutex_lock(&g_xpu_names_lock);
    int n = cajeta_xpu_registry_names_locked();
    pthread_mutex_unlock(&g_xpu_names_lock);
    return n;
}

// Copies name `index` (in registry order) into `outArr` (an int8[] with
// capacity `cap`, payload at +8); returns its length, 0 when out of range.
int64_t __cajeta_xpu_kernel_registry_name(int32_t index, void* outArr, int64_t cap) {
    if (!outArr || cap <= 0) return 0;
    pthread_mutex_lock(&g_xpu_names_lock);
    int n = cajeta_xpu_registry_names_locked();
    int64_t got = 0;
    if (index >= 0 && index < n) {
        size_t len = strlen(g_xpu_names[index]);
        if ((int64_t) len > cap) len = (size_t) cap;
        memcpy((char*) outArr + 8, g_xpu_names[index], len);
        got = (int64_t) len;
    }
    pthread_mutex_unlock(&g_xpu_names_lock);
    return got;
}

// Whether name[from, to) is a suffix the launcher appends: "sw", "pt", "d2", "f2" or "v<digits>".
static int cajeta_xpu_variant_suffix(const char* name, int64_t from, int64_t to) {
    int64_t n = to - from;
    const char* s = name + from;
    if (n == 2 && ((s[0] == 's' && s[1] == 'w') || (s[0] == 'p' && s[1] == 't')
                   || (s[0] == 'd' && s[1] == '2') || (s[0] == 'f' && s[1] == '2'))) return 1;
    if (n < 2 || s[0] != 'v') return 0;
    for (int64_t i = 1; i < n; ++i) if (s[i] < '0' || s[i] > '9') return 0;
    return 1;
}

// The length of a variant name's base (the text before its first "$"), or 0 when
// `name` is not a variant: every "$" segment must be a launcher suffix. STATIC native.
int64_t __cajeta_xpu_variant_base(void* nameArr, int64_t len) {
    if (!nameArr || len <= 0) return 0;
    const char* name = (const char*) nameArr + 8;
    int64_t base = -1;
    for (int64_t i = 0; i < len; ++i) if (name[i] == '$') { base = i; break; }
    if (base < 1) return 0;
    int64_t from = base + 1;
    while (1) {
        int64_t stop = from;
        while (stop < len && name[stop] != '$') ++stop;
        if (!cajeta_xpu_variant_suffix(name, from, stop)) return 0;
        if (stop >= len) return base;
        from = stop + 1;
    }
}

// --- Backend dispatcher (cajeta-cpu.md Increment 4) -------------------------
// A binary can bundle several backends; the first device touch selects and
// caches the highest-priority BUNDLED and AVAILABLE one (the ids are that order).
enum {
    CAJ_XPU_CUDA   = 0,
    CAJ_XPU_HIP    = 1,
    CAJ_XPU_VULKAN = 2,
    CAJ_XPU_CPU    = 3,
    CAJ_XPU_COUNT  = 4,
    CAJ_XPU_NONE   = -1
};

static unsigned g_xpu_bundled;        // bit i set iff backend i was bundled
static int g_xpu_active = -2;         // -2 unselected, -1 none, else a backend id

static const char* cajeta_xpu_backend_name(int id) {
    switch (id) {
        case CAJ_XPU_CUDA:   return "cuda";
        case CAJ_XPU_HIP:    return "hip";
        case CAJ_XPU_VULKAN: return "vulkan";
        case CAJ_XPU_CPU:    return "cpu";
        default:             return "?";
    }
}

static int cajeta_xpu_backend_id_by_name(const char* s) {
    if (!s) return CAJ_XPU_NONE;
    for (int id = 0; id < CAJ_XPU_COUNT; ++id)
        if (strcmp(s, cajeta_xpu_backend_name(id)) == 0) return id;
    return CAJ_XPU_NONE;
}

// The compiler emits one ctor per bundled backend (Compiler::emitXpuKernels).
void __cajeta_xpu_register_backend(int32_t id) {
    if (id < 0 || id >= CAJ_XPU_COUNT) return;
    pthread_mutex_lock(&g_xpu_cuda_lock);
    g_xpu_bundled |= (1u << id);
    pthread_mutex_unlock(&g_xpu_cuda_lock);
}

// Probe a backend's availability. Caller holds g_xpu_cuda_lock, so this calls
// the *_init_locked variants — the locking *_ready wrappers would deadlock.
static int cajeta_xpu_backend_available_locked(int id) {
    switch (id) {
        case CAJ_XPU_CUDA:   return cajeta_xpu_cuda_init_locked();
        case CAJ_XPU_HIP:    return cajeta_xpu_hip_init_locked();
        case CAJ_XPU_VULKAN: return cajeta_xpu_vulkan_init_locked();
        case CAJ_XPU_CPU:    return 1;
        default:             return 0;
    }
}

// In-process backend force (Device.force), read ahead of the env var. -1 = none.
static int g_xpu_forced_api = -1;

// Returns 1 when the force landed before selection, 0 when it is already too late.
int32_t __cajeta_xpu_force_backend(int32_t id) {
    int ok;
    pthread_mutex_lock(&g_xpu_cuda_lock);
    if (g_xpu_active != -2) {
        ok = 0;
    } else {
        g_xpu_forced_api = (id >= 0 && id < CAJ_XPU_COUNT) ? id : -1;
        ok = 1;
    }
    pthread_mutex_unlock(&g_xpu_cuda_lock);
    return ok;
}

// Caller holds g_xpu_cuda_lock. Picks + caches the active backend.
static int cajeta_xpu_select_locked(void) {
    if (g_xpu_active != -2) return g_xpu_active;
    int forced = g_xpu_forced_api >= 0
        ? g_xpu_forced_api
        : cajeta_xpu_backend_id_by_name(getenv("CAJETA_XPU_BACKEND"));
    for (int id = 0; id < CAJ_XPU_COUNT; ++id) {
        if (forced != CAJ_XPU_NONE && id != forced) continue;
        if (!(g_xpu_bundled & (1u << id))) continue;     // not bundled in
        if (cajeta_xpu_backend_available_locked(id)) { g_xpu_active = id; return id; }
    }
    g_xpu_active = CAJ_XPU_NONE;
    char set[128]; size_t n = 0; set[0] = '\0';
    for (int id = 0; id < CAJ_XPU_COUNT; ++id) {
        if (!(g_xpu_bundled & (1u << id))) continue;
        const char* nm = cajeta_xpu_backend_name(id);
        n += (size_t) snprintf(set + n, sizeof(set) - n, "%s%s",
                               set[0] ? ", " : "", nm);
        if (n >= sizeof(set)) break;
    }
    fprintf(stderr,
            "cajeta.xpu: no available backend among {%s}; rebuild with `cpu` "
            "to enable CPU fallback\n", set);
    return CAJ_XPU_NONE;
}

static int cajeta_xpu_active_backend(void) {
    int r;
    pthread_mutex_lock(&g_xpu_cuda_lock);
    r = cajeta_xpu_select_locked();
    pthread_mutex_unlock(&g_xpu_cuda_lock);
    return r;
}

// Device.activeBackend() — the selected backend id, or -1 when none is
// available. NOTE this SELECTS if selection has not happened (a device touch).
int32_t __cajeta_xpu_active_backend_id(void) {
    return (int32_t) cajeta_xpu_active_backend();
}

// Appends a copy of `name` (at most `max` bytes) unless the enumeration has it; 0 when memory runs out.
static int caj_xpu_names_add(const char* name, size_t max) {
    for (int j = 0; j < g_xpu_names_n; ++j)
        if (strncmp(g_xpu_names[j], name, max) == 0) return 1;
    if (g_xpu_names_n == g_xpu_names_cap) {
        int cap = g_xpu_names_cap ? 2 * g_xpu_names_cap : 1024;
        char** grown = (char**) realloc(g_xpu_names, (size_t) cap * sizeof(*grown));
        if (!grown) return 0;
        g_xpu_names = grown;
        g_xpu_names_cap = cap;
    }
    size_t len = 0;
    while (len < max && name[len]) ++len;
    char* copy = (char*) malloc(len + 1);
    if (!copy) return 0;
    memcpy(copy, name, len);
    copy[len] = '\0';
    g_xpu_names[g_xpu_names_n++] = copy;
    return 1;
}

// The enumeration's length, rebuilt first when the registry or the backend changed. Caller holds g_xpu_names_lock.
static int cajeta_xpu_registry_names_locked(void) {
    int backend = cajeta_xpu_active_backend();
    pthread_mutex_lock(&g_xpu_cuda_lock);
    unsigned gen = g_xpu_registry_gen;
    uint64_t cpuGen = g_cpu_level_gen;
    if (backend == g_xpu_names_backend && gen == g_xpu_names_gen && cpuGen == g_xpu_names_cpu_gen) {
        pthread_mutex_unlock(&g_xpu_cuda_lock);
        return g_xpu_names_n;
    }
    for (int j = 0; j < g_xpu_names_n; ++j) free(g_xpu_names[j]);
    g_xpu_names_n = 0;
    int ok = 1;
    if (backend == CAJ_XPU_CPU) {
        for (int i = 0; ok && i < g_cpu_kernel_count; ++i)
            if (g_cpu_kernels[i].name && g_cpu_kernels[i].fn)
                ok = caj_xpu_names_add(g_cpu_kernels[i].name, 256);
    } else {
        for (int i = 0; ok && i < g_xpu_module_count; ++i) {
            struct cajeta_xpu_module* m = CAJ_MODULE(i);
            if (!(m->backend == backend || m->backend == -1)) continue;
            if (!m->image || m->len < 4) continue;
            ok = caj_xpu_names_add(m->name, sizeof(m->name));
        }
    }
    g_xpu_names_backend = ok ? backend : -2;
    g_xpu_names_gen = gen;
    g_xpu_names_cpu_gen = cpuGen;
    pthread_mutex_unlock(&g_xpu_cuda_lock);
    return g_xpu_names_n;
}

// Device geometry: the machine shape a kernel needs to size itself, from the
// same query DeviceProfile uses, cached once. 0 = UNKNOWN, never a budget.
static CajetaXpuRawDevice g_xpu_geo;
static int g_xpu_geo_state = 0;   /* 0 untried, 1 valid, -1 unavailable */

// The most pool workers a cpu launch fans out to; the pool's arrays are sized by it.
#ifndef CAJETA_XPU_CPU_MAX_WORKERS
#define CAJETA_XPU_CPU_MAX_WORKERS 256
#endif
static int caj_resolve_worker_cap(void);

// The host's widest integer SIMD register in 32-bit lanes: what a CPU-backend
// kernel that calls a wave op vectorizes at when compiled for this host
// (CpuRegistration derives the same number from the target's register width).
// 1 when the host has no usable vector unit, which is the scalar wave every
// other CPU kernel already runs. Inline cpuid, so the runtime bitcode links
// without a compiler support library.

#if defined(__x86_64__) || defined(__i386__)
#include <cpuid.h>
#endif
#if defined(__APPLE__)
#include <sys/sysctl.h>
#endif
/* The wave the compiler built this program's cpu kernels at, set by each cpu
 * kernel's registration constructor; 0 when none registered. Preferred over
 * the CPUID answer below, because the two disagree on an AVX-512 part tuned
 * to prefer 256-bit vectors (built 8, CPUID 16). */
static int32_t g_cpu_built_wave = 0;
void __cajeta_xpu_set_cpu_wave(int32_t lanes) {
    if (lanes > 0) g_cpu_built_wave = lanes;
}

static int64_t cajeta_xpu_host_simd_lanes_i32(void) {
#if defined(__x86_64__) || defined(__i386__)
    unsigned a, b, c, d;
    if (!__get_cpuid(1, &a, &b, &c, &d)) return 1;
    int sse2 = (d >> 26) & 1;
    int osxsave = (c >> 27) & 1;
    int avx = (c >> 28) & 1;
    unsigned xcr0 = 0;
    if (osxsave) {
        unsigned lo, hi;
        __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
        xcr0 = lo;
    }
    int ymm = avx && osxsave && (xcr0 & 0x6) == 0x6;
    int zmm = ymm && (xcr0 & 0xE0) == 0xE0;
    unsigned a7 = 0, b7 = 0, c7 = 0, d7 = 0;
    if (__get_cpuid_count(7, 0, &a7, &b7, &c7, &d7)) {
        if (zmm && ((b7 >> 16) & 1)) return 16;   /* AVX-512F */
        if (ymm && ((b7 >> 5) & 1)) return 8;     /* AVX2 */
    }
    return sse2 ? 4 : 1;
#elif defined(__aarch64__) || defined(_M_ARM64)
    return 4;                                      /* NEON, 128-bit */
#else
    return 1;
#endif
}

static int64_t cajeta_xpu_host_physical_bytes(void) {
#if defined(_WIN32)
    MEMORYSTATUSEX ms;
    ms.dwLength = sizeof(ms);
    if (!GlobalMemoryStatusEx(&ms)) return 0;
    return (int64_t) ms.ullTotalPhys;
#else
    long pages = sysconf(_SC_PHYS_PAGES);
    long psize = sysconf(_SC_PAGE_SIZE);
    if (pages <= 0 || psize <= 0) return 0;
    return (int64_t) pages * (int64_t) psize;
#endif
}

// Host memory still available to this process, 0 when the platform cannot
// say: the CPU backend's Device.freeMemoryBytes(), the LEVEL under the
// capacity cajeta_xpu_host_physical_bytes reports. Read from the OS each
// call, since it moves.
static int64_t cajeta_xpu_host_available_bytes(void) {
#if defined(_WIN32)
    MEMORYSTATUSEX ms;
    ms.dwLength = sizeof(ms);
    if (!GlobalMemoryStatusEx(&ms)) return 0;
    return (int64_t) ms.ullAvailPhys;
#else
    /* AVAILABLE, not FREE. Linux reports free pages net of the page cache,
     * and on a box whose cache holds 30 GB the free figure sits far under
     * what an allocation would actually get; MemAvailable is the kernel's
     * own estimate of what can be handed out without swapping, cache
     * included. A residency budget read against the free figure refused a
     * 1 MiB widen with 55 GB available (2026-09-25). sysconf is the
     * fallback where procfs is absent. */
    FILE* mi = fopen("/proc/meminfo", "r");
    if (mi) {
        char line[256];
        long long kb = -1;
        while (fgets(line, sizeof line, mi)) {
            if (sscanf(line, "MemAvailable: %lld kB", &kb) == 1) break;
            kb = -1;
        }
        fclose(mi);
        if (kb > 0) return (int64_t) kb * 1024;
    }
#if defined(_SC_AVPHYS_PAGES)
    long pages = sysconf(_SC_AVPHYS_PAGES);
    long psize = sysconf(_SC_PAGE_SIZE);
    if (pages <= 0 || psize <= 0) return 0;
    return (int64_t) pages * (int64_t) psize;
#else
    return 0;
#endif
#endif
}

/* Online hardware threads, resolved once. */
static int64_t cajeta_xpu_host_online_cores(void) {
    static int64_t cached = 0;
    int64_t c = __atomic_load_n(&cached, __ATOMIC_ACQUIRE);
    if (c > 0) return c;
#if defined(_WIN32)
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    long cores = (long) si.dwNumberOfProcessors;
#else
    long cores = sysconf(_SC_NPROCESSORS_ONLN);
#endif
    c = cores < 1 ? 1 : (int64_t) cores;
    __atomic_store_n(&cached, c, __ATOMIC_RELEASE);
    return c;
}

/* Physical cores, resolved once; the online count where the OS cannot say. */
static int64_t cajeta_xpu_host_physical_cores(void) {
    static int64_t cached = 0;
    int64_t c = __atomic_load_n(&cached, __ATOMIC_ACQUIRE);
    if (c > 0) return c;
    int64_t online = cajeta_xpu_host_online_cores();
    c = 0;
#if defined(_WIN32)
    DWORD len = 0;
    GetLogicalProcessorInformation(NULL, &len);
    SYSTEM_LOGICAL_PROCESSOR_INFORMATION* info =
        len ? (SYSTEM_LOGICAL_PROCESSOR_INFORMATION*) malloc(len) : NULL;
    if (info && GetLogicalProcessorInformation(info, &len)) {
        for (DWORD i = 0; i < len / sizeof(*info); ++i)
            if (info[i].Relationship == RelationProcessorCore) ++c;
    }
    free(info);
#elif defined(__APPLE__)
    int n = 0;
    size_t sz = sizeof(n);
    if (sysctlbyname("hw.physicalcpu", &n, &sz, NULL, 0) == 0) c = n;
#else
    /* A cpu counts when it is the lowest-numbered of its SMT siblings. */
    for (int cpu = 0; cpu < 4096; ++cpu) {
        char path[96], line[64];
        snprintf(path, sizeof path,
                 "/sys/devices/system/cpu/cpu%d/topology/thread_siblings_list", cpu);
        FILE* f = fopen(path, "r");
        if (!f) {
            if (cpu >= online + 64) break;
            continue;
        }
        if (fgets(line, sizeof line, f) && atoi(line) == cpu) ++c;
        fclose(f);
    }
#endif
    if (c < 1 || c > online) c = online;
    __atomic_store_n(&cached, c, __ATOMIC_RELEASE);
    return c;
}

/* The CPU launch's worker count before nblocks: physical cores with no cap,
 * else the cap up to the online hardware threads. */
static int64_t cajeta_xpu_cpu_pool_workers(void) {
    int cap = caj_resolve_worker_cap();
    int64_t w = cap > 0 ? cajeta_xpu_host_online_cores() : cajeta_xpu_host_physical_cores();
    if (cap > 0 && w > cap) w = cap;
    if (w > CAJETA_XPU_CPU_MAX_WORKERS) w = CAJETA_XPU_CPU_MAX_WORKERS;
    return w;
}

// The CPU backend runs its kernels on the HOST, so its geometry is the
// host's shape and not the card that happens to be plugged in (plan 1.9: a
// cpu-backend run used to report 128 x 4 x wave 32 -- an RTX 4090 -- and key
// its Autotune store on it). The counts are what the CPU launch path actually
// uses: one block per worker thread, workers = online cores capped by the
// worker cap, a wave of the host's SIMD lanes. Quantities the host has no
// counterpart for (register file, LDS, blocks per MP, clocks) answer 0 =
// unknown, per the contract, rather than a number invented to look like a GPU.
static int64_t cajeta_xpu_cpu_geometry(CajetaXpuGeometryKey key) {
    switch (key) {
        case CAJETA_XPU_GEO_MP_COUNT:              return cajeta_xpu_cpu_pool_workers();
        case CAJETA_XPU_GEO_SIMDS_PER_MP:          return 1;
        case CAJETA_XPU_GEO_WAVE_SIZE: {
            int32_t lw = caj_cpu_level_wave();
            if (lw > 0) return lw;
            return g_cpu_built_wave > 0 ? (int64_t) g_cpu_built_wave
                                        : cajeta_xpu_host_simd_lanes_i32();
        }
        case CAJETA_XPU_GEO_TOTAL_VRAM_BYTES:      return cajeta_xpu_host_physical_bytes();
        case CAJETA_XPU_GEO_INTEGRATED:            return 1;
        case CAJETA_XPU_GEO_MAX_GRID_DIM_X:        return INT32_MAX;
        case CAJETA_XPU_GEO_WAVES_PER_SIMD_TARGET: return 1;
        default:                                   return 0;
    }
}

int64_t __cajeta_xpu_device_geometry(int32_t key) {
    if (cajeta_xpu_active_backend() == CAJ_XPU_CPU)
        return cajeta_xpu_cpu_geometry((CajetaXpuGeometryKey) key);
    if (g_xpu_geo_state == 0) {
        g_xpu_geo_state = cajeta_xpu_query_raw_device(&g_xpu_geo) && g_xpu_geo.valid
                        ? 1 : -1;
    }
    if (g_xpu_geo_state != 1) return 0;
    switch ((CajetaXpuGeometryKey) key) {
        case CAJETA_XPU_GEO_MP_COUNT:              return g_xpu_geo.multiprocessorCount;
        case CAJETA_XPU_GEO_SIMDS_PER_MP:          return cajeta_xpu_simds_per_mp_of(&g_xpu_geo);
        case CAJETA_XPU_GEO_WAVE_SIZE:             return g_xpu_geo.waveSize;
        case CAJETA_XPU_GEO_MAX_THREADS_PER_BLOCK: return g_xpu_geo.maxThreadsPerBlock;
        /* The per-block ceiling falls back to the per-MP budget when the
         * runtime does not report one: on AMD the two are equal, and that
         * fallback is the number AMD has always effectively used. */
        case CAJETA_XPU_GEO_LDS_BYTES_PER_BLOCK:
            return g_xpu_geo.ldsBytesPerBlock ? g_xpu_geo.ldsBytesPerBlock
                                              : g_xpu_geo.ldsBytesPerMP;
        case CAJETA_XPU_GEO_LDS_BYTES_PER_BLOCK_OPTIN:
            return g_xpu_geo.ldsBytesPerBlockOptin;
        case CAJETA_XPU_GEO_LDS_BYTES_PER_MP:      return g_xpu_geo.ldsBytesPerMP;
        case CAJETA_XPU_GEO_MAX_BLOCKS_PER_MP:     return g_xpu_geo.maxBlocksPerMP;
        case CAJETA_XPU_GEO_L2_CACHE_BYTES:        return g_xpu_geo.l2CacheBytes;
        case CAJETA_XPU_GEO_TOTAL_VRAM_BYTES:      return (int64_t) g_xpu_geo.totalGlobalMemBytes;
        case CAJETA_XPU_GEO_INTEGRATED:            return g_xpu_geo.integrated ? 1 : 0;
        case CAJETA_XPU_GEO_REGS_PER_MP:           return g_xpu_geo.regsPerMP;
        case CAJETA_XPU_GEO_THREADS_PER_MP:        return g_xpu_geo.threadsPerMP;
        case CAJETA_XPU_GEO_MAX_GRID_DIM_X:        return g_xpu_geo.maxGridDimX;
        case CAJETA_XPU_GEO_MAX_BLOCK_DIM_X:       return g_xpu_geo.maxBlockDimX;
        case CAJETA_XPU_GEO_CLOCK_KHZ:             return g_xpu_geo.clockRateKHz;
        case CAJETA_XPU_GEO_MEMORY_CLOCK_KHZ:      return g_xpu_geo.memoryClockKHz;
        case CAJETA_XPU_GEO_MEMORY_BUS_WIDTH_BITS: return g_xpu_geo.memoryBusWidthBits;
        case CAJETA_XPU_GEO_WAVES_PER_SIMD_TARGET: {
            const char* a = g_xpu_geo.archName;
            if (a[0] == 'g' && a[1] == 'f' && a[2] == 'x') return 2;
            return 1;
        }
    }
    return 0;
}

/* The active device's identity (xpu-tile-shape-selection §7.12): its UUID as
 * 32 lowercase hex characters into a cajeta int8[] of at least 32 elements
 * (data after the array's 8-byte header), returning 1, or 0 when the backend
 * reports none (cpu, Vulkan today). */
int32_t __cajeta_xpu_device_uuid(void* arr) {
    if (!arr) return 0;
    char* out = (char*) arr + 8;
    if (cajeta_xpu_active_backend() == CAJ_XPU_CPU) return 0;
    if (g_xpu_geo_state == 0) {
        g_xpu_geo_state = cajeta_xpu_query_raw_device(&g_xpu_geo) && g_xpu_geo.valid
                        ? 1 : -1;
    }
    if (g_xpu_geo_state != 1 || !g_xpu_geo.hasUuid) return 0;
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 16; ++i) {
        out[2 * i]     = hex[g_xpu_geo.uuid[i] >> 4];
        out[2 * i + 1] = hex[g_xpu_geo.uuid[i] & 15];
    }
    return 1;
}

/* The driver's version as it reports it (CUDA 12080 is 12.8), 0 unknown. */
int32_t __cajeta_xpu_driver_version(void) {
    if (cajeta_xpu_active_backend() == CAJ_XPU_CPU) return 0;
    if (g_xpu_geo_state == 0) {
        g_xpu_geo_state = cajeta_xpu_query_raw_device(&g_xpu_geo) && g_xpu_geo.valid
                        ? 1 : -1;
    }
    if (g_xpu_geo_state != 1) return 0;
    return g_xpu_geo.driverVersion;
}

// Per-kernel footprint, MEASURED on the loaded module. The compile-time
// manifest models occupancy for a part that is not present; this asks the
// driver what it actually allocated, which is the number that is true on the
// hardware in front of us. 0 = the backend cannot answer, so a caller keeps
// whatever it modelled rather than substituting a guess.
//
// CUDA and HIP share CUfunction_attribute's numbering: 0 max-threads,
// 1 static shared, 3 local (spill) bytes, 4 registers per thread.
int64_t __cajeta_xpu_kernel_footprint(void* nameArr, int64_t len, int32_t key) {
    if (!nameArr || len <= 0 || len > 255) return 0;
    char name[256];
    memcpy(name, (const char*) nameArr + 8, (size_t) len);
    name[len] = 0;
    int attr;
    switch ((CajetaXpuKernelFootprintKey) key) {
        case CAJETA_XPU_KFP_REGS_PER_THREAD:  attr = 4; break;
        case CAJETA_XPU_KFP_SPILL_BYTES:      attr = 3; break;
        case CAJETA_XPU_KFP_LDS_STATIC_BYTES: attr = 1; break;
        case CAJETA_XPU_KFP_MAX_THREADS:      attr = 0; break;
        default: return 0;
    }
    int be = cajeta_xpu_active_backend();
    if (be != CAJ_XPU_CUDA && be != CAJ_XPU_HIP) return 0;

    pthread_mutex_lock(&g_xpu_cuda_lock);
    struct cajeta_xpu_module* e = cajeta_xpu_find_module(name, be);
    void* fn = NULL;
    if (e) {
        // Resolve on demand: a calibration pass asks before the first launch.
        if (be == CAJ_XPU_CUDA) {
            if (!e->module && g_xpu_cuda.cuModuleLoadData &&
                g_xpu_cuda.cuModuleLoadData(&e->module, e->image) != 0)
                e->module = NULL;
            if (e->module && !e->function &&
                g_xpu_cuda.cuModuleGetFunction(&e->function, e->module, name) != 0)
                e->function = NULL;
        } else {
            if (!e->module && g_xpu_hip.hipModuleLoadData &&
                g_xpu_hip.hipModuleLoadData(&e->module, e->image) != 0)
                e->module = NULL;
            if (e->module && !e->function &&
                g_xpu_hip.hipModuleGetFunction(&e->function, e->module, name) != 0)
                e->function = NULL;
        }
        fn = e->function;
    }
    int value = 0;
    int ok = 0;
    if (fn) {
        if (be == CAJ_XPU_CUDA && g_xpu_cuda.cuFuncGetAttribute)
            ok = g_xpu_cuda.cuFuncGetAttribute(&value, attr, fn) == 0;
        else if (be == CAJ_XPU_HIP && g_xpu_hip.hipFuncGetAttribute)
            ok = g_xpu_hip.hipFuncGetAttribute(&value, attr, fn) == 0;
    }
    pthread_mutex_unlock(&g_xpu_cuda_lock);
    if (!ok || value < 0) return 0;
    return (int64_t) value;
}

// Device.memoryBytes() — the active device's total visible memory, 0 when the
// backend cannot answer. A device touch; on a UMA part HIP reports the GTT pool.
int64_t __cajeta_xpu_device_memory_bytes(void) {
    int be = cajeta_xpu_active_backend();
    switch (be) {
        case CAJ_XPU_CUDA: {
            size_t total = 0;
            if (!g_xpu_cuda.cuDeviceTotalMem) return 0;
            if (g_xpu_cuda.cuDeviceTotalMem(&total, g_xpu_cuda.device) != 0)
                return 0;
            return (int64_t) total;
        }
        case CAJ_XPU_HIP: {
            size_t memfree = 0, total = 0;
            if (!g_xpu_hip.hipMemGetInfo) return 0;
            if (g_xpu_hip.hipMemGetInfo(&memfree, &total) != 0) return 0;
            return (int64_t) total;
        }
        case CAJ_XPU_VULKAN: {
#if defined(CAJETA_RT_HAS_VULKAN)
            int64_t sum = 0;
            for (uint32_t i = 0; i < g_xpu_vk.memProps.memoryHeapCount; ++i) {
                if (g_xpu_vk.memProps.memoryHeaps[i].flags
                        & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
                    sum += (int64_t) g_xpu_vk.memProps.memoryHeaps[i].size;
            }
            return sum;
#else
            return 0;
#endif
        }
        case CAJ_XPU_CPU:
            return cajeta_xpu_host_physical_bytes();
        default:
            return 0;
    }
}

// Device.freeMemoryBytes() — what the active device says it can still hand
// out, 0 when the backend cannot answer. A device touch, like memoryBytes.
//
// The counterpart to memoryBytes, and the number a resident-weight policy
// actually needs: on a UMA part memoryBytes reports the GTT POOL, which is a
// capacity, and an allocator that budgets against a capacity discovers the
// ceiling by failing. Both HIP and CUDA hand back free and total from ONE
// call and this runtime was already making it for the total alone.
extern int64_t __cajeta_xpu_vk_free_memory_bytes(void);

int64_t __cajeta_xpu_device_free_memory_bytes(void) {
    int be = cajeta_xpu_active_backend();
    switch (be) {
        case CAJ_XPU_CUDA: {
            size_t memfree = 0, total = 0;
            if (!g_xpu_cuda.cuMemGetInfo) return 0;
            if (g_xpu_cuda.cuMemGetInfo(&memfree, &total) != 0) return 0;
            return (int64_t) memfree;
        }
        case CAJ_XPU_HIP: {
            size_t memfree = 0, total = 0;
            if (!g_xpu_hip.hipMemGetInfo) return 0;
            if (g_xpu_hip.hipMemGetInfo(&memfree, &total) != 0) return 0;
            return (int64_t) memfree;
        }
        case CAJ_XPU_VULKAN:
            // Answered 0 until 2026-11-12, which froze cajeta-llm's expert
            // residency budget at zero on every vulkan device.
            return __cajeta_xpu_vk_free_memory_bytes();
        case CAJ_XPU_CPU:
            // The device is the host: what the OS says is still available,
            // the level under the capacity the total arm reports. Answered
            // 0 until 2026-09-25, which left a consumer budgeting against a
            // capacity with no level under it.
            return cajeta_xpu_host_available_bytes();
        default:
            return 0;
    }
}

extern int cajeta_xpu_optix_available(void);

// The CUDA device's compute capability as major * 10 + minor, 0 when unknown.
static int cajeta_xpu_cuda_cc(void) {
    int major = 0, minor = 0;
    if (!g_xpu_cuda.cuDeviceGetAttribute) return 0;
    if (g_xpu_cuda.cuDeviceGetAttribute(&major, 75, g_xpu_cuda.device) != 0) return 0;
    g_xpu_cuda.cuDeviceGetAttribute(&minor, 76, g_xpu_cuda.device);
    return major * 10 + minor;
}

// 1 for RDNA3 or newer (gfx11xx, gfx12xx), 2 for a CDNA part with matrix cores
// (gfx908, gfx90a, gfx94x, gfx95x), 0 otherwise.
static int cajeta_xpu_hip_matrix_family(void) {
    char arch[64];
    if (!cajeta_xpu_hip_gfx_arch(arch, sizeof(arch))) return 0;
    if (strncmp(arch, "gfx11", 5) == 0 || strncmp(arch, "gfx12", 5) == 0) return 1;
    if (strncmp(arch, "gfx908", 6) == 0 || strncmp(arch, "gfx90a", 6) == 0
            || strncmp(arch, "gfx94", 5) == 0 || strncmp(arch, "gfx95", 5) == 0) return 2;
    return 0;
}

// 1 when the HIP device is a gfx9 (wave64-only) part.
static int cajeta_xpu_hip_wave64_only(void) {
    char arch[64];
    if (!cajeta_xpu_hip_gfx_arch(arch, sizeof(arch))) return 0;
    return strncmp(arch, "gfx9", 4) == 0 ? 1 : 0;
}

// Device.supports(Capability) — does the active device advertise `cap` natively?
// `cap` is the Capability.cajeta ordinal; append cases, never renumber.
int32_t __cajeta_xpu_device_supports(int32_t cap) {
    // CAJETA_XPU_DENY names a capability in lower case ("float64"), or "coopmatrix" for every
    // matrix one; a denied capability is absent here exactly as on a device without it.
    static const char* const kNames[] = {
        "rayquerynative", "rayqueryrtcore", "coopmatrixbf16f32acc", "atomicint64",
        "coopmatrixf16f32acc", "coopmatrixint8int32acc", "coopmatrixbf16f32accnative", "float64",
        "float16arithmetic", "integerdot4x8", "subgroupwidth32", "subgroupwidth64",
        "mixeddot"};
    if (cap >= 0 && cap < (int32_t) (sizeof(kNames) / sizeof(kNames[0])) && cajeta_xpu_denied(kNames[cap]))
        return 0;
    if ((cap == 2 || (cap >= 4 && cap <= 6)) && cajeta_xpu_denied("coopmatrix")) return 0;
    int be = cajeta_xpu_active_backend();
    switch (cap) {
        case 0:  // RayQueryNative — hardware INLINE ray query
            // CUDA is intentionally false: OptiX has no inline ray query (RT
            // cores are reached only through a pipeline) — that is case 1.
#if defined(CAJETA_RT_HAS_VULKAN)
            return (be == CAJ_XPU_VULKAN && g_xpu_vk.rayQuery) ? 1 : 0;
#else
            (void) be; return 0;
#endif
        case 1:  // RayQueryRtCore — pipeline-based RT-core ray query (NVIDIA OptiX)
            // The CUDA RT-core path, opt-in with CAJETA_GPU_AS_IMPL=optix.
            return (be == CAJ_XPU_CUDA && cajeta_xpu_optix_available()) ? 1 : 0;
        case 2:  // CoopMatrixBf16F32Acc — a LAUNCHABLE bf16(A/B)+f32(acc)
            // "Launchable", not "native silicon": CPU answers 1, Vulkan 0 (no
            // driver config), CUDA needs sm_80+, HIP gfx11xx/gfx12xx wmma.
            switch (be) {
                case CAJ_XPU_CPU:
                    return 1;
                case CAJ_XPU_CUDA: {
                    int major = 0;
                    if (!g_xpu_cuda.cuDeviceGetAttribute) return 0;
                    // 75 = CU_DEVICE_ATTRIBUTE_COMPUTE_CAPABILITY_MAJOR
                    if (g_xpu_cuda.cuDeviceGetAttribute(&major, 75,
                            g_xpu_cuda.device) != 0) return 0;
                    return major >= 8 ? 1 : 0;
                }
                case CAJ_XPU_HIP: {
                    char arch[64];
                    if (!cajeta_xpu_hip_gfx_arch(arch, sizeof(arch))) return 0;
                    return (strncmp(arch, "gfx11", 5) == 0 ||
                            strncmp(arch, "gfx12", 5) == 0) ? 1 : 0;
                }
                default:
                    return 0;
            }
        case 3:  // AtomicInt64 — Buffer<int64|uint64>.atomic* runs natively.
            // Vulkan's init probes the extension; CUDA/HIP always have it.
            switch (be) {
                case CAJ_XPU_CPU:
                case CAJ_XPU_CUDA:
                case CAJ_XPU_HIP:
                    return 1;
                case CAJ_XPU_VULKAN:
#if defined(CAJETA_RT_HAS_VULKAN)
                    return g_xpu_vk.atomicInt64 ? 1 : 0;
#else
                    return 0;
#endif
                default:
                    return 0;
            }
        case 4:  // CoopMatrixF16F32Acc — a native f16 x f16 -> f32 16x16 matrix unit
        case 5:  // CoopMatrixInt8Int32Acc — a native int8 x int8 -> int32 16x16 matrix unit
        case 6:  // CoopMatrixBf16F32AccNative — a native bf16 x bf16 -> f32 16x16 matrix unit
            switch (be) {
                case CAJ_XPU_VULKAN:
#if defined(CAJETA_RT_HAS_VULKAN)
                    return (g_xpu_vk.coopCfg & (cap == 4 ? 1u : cap == 5 ? 2u : 4u)) ? 1 : 0;
#else
                    return 0;
#endif
                case CAJ_XPU_HIP:
                    return cajeta_xpu_hip_matrix_family() != 0 ? 1 : 0;
                case CAJ_XPU_CUDA: {
                    int cc = cajeta_xpu_cuda_cc();
                    return cc >= (cap == 4 ? 70 : cap == 5 ? 72 : 80) ? 1 : 0;
                }
                default:
                    return 0;
            }
        case 7:  // Float64 — f64 arithmetic in kernels
            switch (be) {
                case CAJ_XPU_VULKAN:
#if defined(CAJETA_RT_HAS_VULKAN)
                    return g_xpu_vk.float64 ? 1 : 0;
#else
                    return 0;
#endif
                case CAJ_XPU_CPU:
                case CAJ_XPU_CUDA:
                case CAJ_XPU_HIP:
                    return 1;
                default:
                    return 0;
            }
        case 8:  // Float16Arithmetic — f16 arithmetic in the device's own instructions
            switch (be) {
                case CAJ_XPU_VULKAN:
#if defined(CAJETA_RT_HAS_VULKAN)
                    return g_xpu_vk.float16Arith ? 1 : 0;
#else
                    return 0;
#endif
                case CAJ_XPU_HIP:
                    return 1;
                case CAJ_XPU_CUDA:
                    return cajeta_xpu_cuda_cc() >= 53 ? 1 : 0;
                default:
                    return 0;
            }
        case 9:  // IntegerDot4x8 — an accelerated 4 x 8-bit packed signed dot product
            switch (be) {
                case CAJ_XPU_VULKAN:
#if defined(CAJETA_RT_HAS_VULKAN)
                    return g_xpu_vk.intDot4x8 ? 1 : 0;
#else
                    return 0;
#endif
                case CAJ_XPU_HIP:
                    return cajeta_xpu_hip_matrix_family() != 0 ? 1 : 0;
                case CAJ_XPU_CUDA:
                    return cajeta_xpu_cuda_cc() >= 61 ? 1 : 0;
                default:
                    return 0;
            }
        case 10: // SubgroupWidth32 — kernels can run at a 32-lane wave
        case 11: // SubgroupWidth64 — kernels can run at a 64-lane wave
            switch (be) {
                case CAJ_XPU_VULKAN: {
#if defined(CAJETA_RT_HAS_VULKAN)
                    uint32_t w = cap == 10 ? 32u : 64u;
                    if (g_xpu_vk.sizeCtlFeature && g_xpu_vk.minSubgroupSize <= w
                            && g_xpu_vk.maxSubgroupSize >= w) return 1;
                    return g_xpu_vk.defaultSubgroupSize == w ? 1 : 0;
#else
                    return 0;
#endif
                }
                case CAJ_XPU_HIP:
                    return (cap == 11 || !cajeta_xpu_hip_wave64_only()) ? 1 : 0;
                case CAJ_XPU_CUDA:
                    return cap == 10 ? 1 : 0;
                case CAJ_XPU_CPU:
                    return 1;
                default:
                    return 0;
            }
        case 12: // FloatDot2Mix — a 2-wide f16 dot accumulated in f32 in one instruction
            switch (be) {
                case CAJ_XPU_VULKAN:
#if defined(CAJETA_RT_HAS_VULKAN)
                    return (g_xpu_vk.caps & CAJ_VK_CAP_MIXEDDOT) ? 1 : 0;
#else
                    return 0;
#endif
                case CAJ_XPU_HIP:
                    return cajeta_xpu_hip_matrix_family() != 0 ? 1 : 0;
                default:
                    return 0;
            }
        default: return 0;
    }
}

// Synchronize the active backend (stream.sync); CPU is already synchronous.
// The profiler's collect lands the Vulkan batch so in-stream brackets resolve first.
void __cajeta_xpu_vk_prof_flush(void) { cajeta_xpu_vk_flush(); }

// Reads the hip fault record after a synchronize and raises what a checked kernel left there.
static void caj_hip_bounds_poll(void);

// The bytes of a software acceleration structure's block, or INT64_MAX for another kind's handle.
static int64_t caj_accel_software_bytes(int64_t handle, int32_t impl);

static void cajeta_xpu_sync_active(void) {
    switch (cajeta_xpu_active_backend()) {
        case CAJ_XPU_CUDA: g_xpu_cuda.cuCtxSynchronize();
                           caj_cuda_bracket_drain();        break;
        case CAJ_XPU_HIP:  g_xpu_hip.hipDeviceSynchronize();
                           caj_hip_bounds_poll();           break;
        case CAJ_XPU_VULKAN: cajeta_xpu_vk_flush();          break;
        default: break;
    }
}

// The scalar twin of a widened work-item loop, entered. A wave kernel's
// work-item loop is widened to the wave width, and LoopVectorize leaves a
// scalar copy beside it for the remainder and for the launches a runtime
// check it added turns away. In that copy a wave op is its width-1 stub, so
// the compiler retires the copy to this call: it runs instead of the twin,
// the block returns, and the launcher below refuses the launch by name.
// Counted process-wide, since the blocks run on workers.
static int32_t g_cpu_scalar_twin_hits;
void __cajeta_xpu_cpu_scalar_twin(const char* kernel) {
    (void) kernel;
    __atomic_add_fetch(&g_cpu_scalar_twin_hits, 1, __ATOMIC_RELAXED);
}
int32_t __cajeta_xpu_cpu_scalar_twin_hits(void) {
    return __atomic_load_n(&g_cpu_scalar_twin_hits, __ATOMIC_RELAXED);
}

// The cpu kernels' alignment fault record (kernel-load-alignment Unit 5): a
// checked `align:` statement that is violated calls this, and the first
// violation of the launch wins. Process-wide, since blocks run on workers;
// the launcher clears it before the grid and raises it after.
static int64_t g_cpu_align_fault[2];
void __cajeta_xpu_cpu_align_fault(int64_t info, int64_t index) {
    int64_t zero = 0;
    if (__atomic_compare_exchange_n(&g_cpu_align_fault[0], &zero, info, 0,
                                    __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        __atomic_store_n(&g_cpu_align_fault[1], index, __ATOMIC_RELEASE);
}
static void cajeta_xpu_cpu_raise_align_fault(const char* name) {
    int64_t info = __atomic_exchange_n(&g_cpu_align_fault[0], (int64_t) 0, __ATOMIC_ACQ_REL);
    int64_t index = __atomic_load_n(&g_cpu_align_fault[1], __ATOMIC_ACQUIRE);
    cajeta_xpu_note_align_fault(name, CAJ_XPU_CPU, info, index);
}

// CPU launch thunk: coord = [tid.xyz, ctaid.xyz, ntid.xyz, ...]; argv is shared.
typedef void (*cajeta_cpu_launch_fn)(void** argv, const int32_t* coord);

// One worker's slice: linear block indices [bStart, bEnd) of the block grid.
// --- A cpu kernel's bounds checks (open-defects D-22) ---------------------------
// A launch site leaves each buffer argument's bytes beside its argv, and the launch carries them to every
// worker that runs its blocks. A launch from anywhere else has none: its arguments count as endless.
#define CAJ_CPU_BOUNDS_ARGS 64
static const int64_t g_cpu_no_lengths[CAJ_CPU_BOUNDS_ARGS] = {
#define CAJ_L8 INT64_MAX, INT64_MAX, INT64_MAX, INT64_MAX, INT64_MAX, INT64_MAX, INT64_MAX, INT64_MAX
    CAJ_L8, CAJ_L8, CAJ_L8, CAJ_L8, CAJ_L8, CAJ_L8, CAJ_L8, CAJ_L8};
// hit: 1 + the argument; CAJ_CPU_BOUNDS_ARGS + 1 for the kernel's own shared or local memory, + 2 for a block
// of more work items than the kernel declares (`at` is then how many)
// `stated`: the access passed what the kernel states its buffer holds, `length` bytes, not the buffer's end.
struct caj_cpu_bounds_fault { int32_t hit; int64_t at, length; int32_t stated; };
static __thread const int64_t* g_cpu_block_lengths = g_cpu_no_lengths;
static __thread struct caj_cpu_bounds_fault* g_cpu_block_fault;
static __thread void* g_cpu_lengths_argv;           // the argv that g_cpu_lengths_mine belongs to
static __thread const int64_t* g_cpu_lengths_mine;
static int64_t g_cpu_launches_checked, g_cpu_launches_unchecked;

/** A launch site's buffer lengths, for the launch of `argv` that follows on this thread. */
void __cajeta_xpu_note_lengths(void* argv, const int64_t* lengths) {
    g_cpu_lengths_argv = argv;
    g_cpu_lengths_mine = lengths;
}
/** The bytes of each argument of the launch this thread is running a block of. */
const int64_t* __cajeta_xpu_cpu_block_lengths(void) { return g_cpu_block_lengths; }
/** Called by a block in place of an access past the end of argument `arg`, `at` bytes into it. */
__attribute__((noinline, cold))
// The same for an access past the bytes a kernel's `@Extent` states of argument `arg`.
void __cajeta_xpu_cpu_extent_fault(int32_t arg, int64_t at, int64_t statedBytes) {
    struct caj_cpu_bounds_fault* f = g_cpu_block_fault;
    int32_t none = 0;
    if (!f || arg < 0 || arg >= CAJ_CPU_BOUNDS_ARGS) return;
    if (__atomic_compare_exchange_n(&f->hit, &none, arg + 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
        f->at = at;
        f->length = statedBytes;
        f->stated = 1;
    }
}

void __cajeta_xpu_cpu_bounds_fault(int32_t arg, int64_t at) {
    struct caj_cpu_bounds_fault* f = g_cpu_block_fault;
    int32_t none = 0;
    if (!f || arg >= CAJ_CPU_BOUNDS_ARGS) return;
    const int32_t hit = arg < 0 ? CAJ_CPU_BOUNDS_ARGS - arg : arg + 1;
    if (__atomic_compare_exchange_n(&f->hit, &none, hit, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
        f->at = at;
        f->length = arg < 0 ? -1 : g_cpu_block_lengths[arg];
    }
}
/** cpu launches that ran with their buffers' lengths (`which` 0) and without (1). */
int64_t __cajeta_xpu_cpu_launches_checked(int32_t which) {
    return __atomic_load_n(which ? &g_cpu_launches_unchecked : &g_cpu_launches_checked, __ATOMIC_RELAXED);
}

struct cajeta_cpu_grid_slice {
    cajeta_cpu_launch_fn fn;
    void** argv;
    int32_t bx, by, bz;   // block (workgroup) dims → ntid.xyz
    int32_t gx, gy, gz;   // grid dims (in blocks) → for decoding ctaid.xyz
    int32_t bStart;       // linear block index range [bStart, bEnd)
    int32_t bEnd;
    int32_t dynShared;    // dynamic shared-memory byte count (coord[12])
    int32_t specCount;        // host spec-constant overrides (0 = none)
    const int32_t* specValues;  // slot-indexed raw words; lives for the launch
    int32_t trace;            // stamp tBeg/tEnd for the launch trace
    int64_t tBeg, tEnd;
    const int64_t* lengths;               // each argument's bytes, or NULL
    struct caj_cpu_bounds_fault* fault;   // the launch's record of an access past a buffer
};

// Host spec-constant overrides are READ at runtime, never recompiled. Thread-
// local: each worker publishes its own copy before the per-block wrapper runs.
static __thread int32_t g_cpu_spec_count = 0;
static __thread const int32_t* g_cpu_spec_values = NULL;

// Read user spec slot `slot`: the host override when supplied, else the
// kernel's compile-time `def`. The f32 form reinterprets the raw word.
int32_t __cajeta_xpu_cpu_spec_i32(int32_t slot, int32_t def) {
    if (g_cpu_spec_values && slot >= 0 && slot < g_cpu_spec_count)
        return g_cpu_spec_values[slot];
    return def;
}
float __cajeta_xpu_cpu_spec_f32(int32_t slot, float def) {
    if (g_cpu_spec_values && slot >= 0 && slot < g_cpu_spec_count) {
        float f;
        memcpy(&f, &g_cpu_spec_values[slot], sizeof(float));
        return f;
    }
    return def;
}

static int64_t caj_cpu_trace_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t) ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

// Run a contiguous slice of blocks. The thunk is the per-BLOCK wrapper (it loops
// the work-items), so it runs once per block; the grid is linearized x-fastest.
static void cajeta_xpu_cpu_run_slice(const struct cajeta_cpu_grid_slice* s) {
    if (s->trace) ((struct cajeta_cpu_grid_slice*) s)->tBeg = caj_cpu_trace_now_ns();
    // Set every call, so a launch with no override still reads defaults.
    g_cpu_spec_count = s->specCount;
    g_cpu_spec_values = s->specValues;
    g_cpu_block_lengths = s->lengths ? s->lengths : g_cpu_no_lengths;
    g_cpu_block_fault = s->fault;
    int32_t coord[13] = {0, 0, 0, 0, 0, 0, s->bx, s->by, s->bz,
                         s->gx, s->gy, s->gz, s->dynShared};
    int64_t gxy = (int64_t) s->gx * s->gy;   // M9: 64-bit — gx*gy can exceed i32,
                                             // wrapping to 0 -> divide-by-zero below
    for (int32_t lin = s->bStart; lin < s->bEnd; ++lin) {
        coord[3] = lin % s->gx;            // ctaid.x
        coord[4] = (lin / s->gx) % s->gy;  // ctaid.y
        coord[5] = (int32_t) (lin / gxy);  // ctaid.z
        s->fn(s->argv, coord);   // per-block; the wrapper loops work-items
    }
    if (s->trace) ((struct cajeta_cpu_grid_slice*) s)->tEnd = caj_cpu_trace_now_ns();
}

static void* cajeta_xpu_cpu_worker(void* arg) {
    cajeta_xpu_cpu_run_slice((const struct cajeta_cpu_grid_slice*) arg);
    return NULL;
}

// The parallel cutover. A pooled dispatch is a broadcast + barrier, not a thread
// spawn, so it pays off well below the old figure. Overridable in the env.
#ifndef CAJETA_XPU_CPU_PARALLEL_THRESHOLD
#define CAJETA_XPU_CPU_PARALLEL_THRESHOLD 256   /* work-items */
#endif

// The floor as a knob: CAJETA_XPU_CPU_PARALLEL_MIN, or the setter; 0 is the default.
static int64_t g_cpu_parallel_min = -1;
static int64_t caj_cpu_parallel_min(void) {
    if (g_cpu_parallel_min < 0) {
        const char* e = getenv("CAJETA_XPU_CPU_PARALLEL_MIN");
        int64_t v = e ? atoll(e) : 0;
        g_cpu_parallel_min = v > 0 ? v : CAJETA_XPU_CPU_PARALLEL_THRESHOLD;
    }
    return g_cpu_parallel_min;
}
void __cajeta_xpu_cpu_set_parallel_min(int64_t workItems) {
    g_cpu_parallel_min = workItems > 0 ? workItems : CAJETA_XPU_CPU_PARALLEL_THRESHOLD;
}
int64_t __cajeta_xpu_cpu_parallel_min(void) { return caj_cpu_parallel_min(); }

// Equal chunks a participant's share is cut into (CAJETA_XPU_CPU_CHUNKS, or the
// setter, 1..64); 0, the default, is the guided split below.
#ifndef CAJETA_XPU_CPU_CHUNKS_PER_WORKER
#define CAJETA_XPU_CPU_CHUNKS_PER_WORKER 0
#endif
static int32_t g_cpu_chunks = -1;
static int32_t caj_cpu_chunks_per_worker(void) {
    int32_t c = __atomic_load_n(&g_cpu_chunks, __ATOMIC_RELAXED);
    if (c >= 0) return c;
    const char* e = getenv("CAJETA_XPU_CPU_CHUNKS");
    c = e ? atoi(e) : 0;
    if (c < 1 || c > 64) c = CAJETA_XPU_CPU_CHUNKS_PER_WORKER;
    __atomic_store_n(&g_cpu_chunks, c, __ATOMIC_RELAXED);
    return c;
}
void __cajeta_xpu_cpu_set_chunks_per_worker(int32_t n) {
    __atomic_store_n(&g_cpu_chunks, n >= 1 && n <= 64 ? n : CAJETA_XPU_CPU_CHUNKS_PER_WORKER, __ATOMIC_RELAXED);
}

// Guided split (factoring): each batch gives the `parts` participants one chunk
// each of ceil(left / (2 * parts)) blocks, so chunks shrink to one block.
int32_t __cajeta_xpu_cpu_guided_chunk_count(int32_t nblocks, int32_t parts) {
    if (nblocks < 1) return 0;
    if (parts < 1) parts = 1;
    int64_t left = nblocks, n = 0;
    while (left > 0) {
        int64_t size = (left + 2 * (int64_t) parts - 1) / (2 * (int64_t) parts);
        int64_t k = (left + size - 1) / size;
        if (k > parts) k = parts;
        n += k;
        left -= k * size;
    }
    return (int32_t) n;
}

// Blocks [*bStart, *bEnd) of guided chunk `i` (chunks run in order from block 0).
void __cajeta_xpu_cpu_guided_chunk(int32_t nblocks, int32_t parts, int32_t i,
                                   int32_t* bStart, int32_t* bEnd) {
    if (parts < 1) parts = 1;
    int64_t start = 0;
    for (;;) {
        int64_t left = nblocks - start;
        int64_t size = (left + 2 * (int64_t) parts - 1) / (2 * (int64_t) parts);
        int64_t k = (left + size - 1) / size;
        if (k > parts) k = parts;
        if (i < k) {
            int64_t b = start + (int64_t) i * size, e = b + size;
            *bStart = (int32_t) b;
            *bEnd = (int32_t) (e < nblocks ? e : nblocks);
            return;
        }
        i -= (int32_t) k;
        start += k * size;
    }
}

// Spin budgets in PAUSEs before a futex sleep (a PAUSE is ~13 ns on Zen 5).
#ifndef CAJETA_XPU_CPU_JOIN_SPIN
#define CAJETA_XPU_CPU_JOIN_SPIN 262144
#endif
#ifndef CAJETA_XPU_CPU_WORKER_SPIN
#define CAJETA_XPU_CPU_WORKER_SPIN 100000
#endif
#if defined(__x86_64__) || defined(__i386__)
#define CAJ_CPU_PAUSE() __builtin_ia32_pause()
#elif defined(__aarch64__)
#define CAJ_CPU_PAUSE() __asm__ __volatile__("yield")
#else
#define CAJ_CPU_PAUSE() ((void) 0)
#endif

// --- Persistent CPU-kernel worker pool --------------------------------------
// Spawning pthreads per launch costs ~5-15us/thread, which dominates small,
// frequent kernels. This pool creates its workers ONCE and reuses them.
// One pooled launch, on the caller's stack: with `guided` 0, chunk i is blocks
// [i * nblocks / nchunks, (i + 1) * nblocks / nchunks); otherwise the guided split
// over `guided` participants. recs[id] carries a participant's first-claim and
// last-finish times for the trace.
struct caj_kpool_launch {
    struct cajeta_cpu_grid_slice proto;
    int32_t nblocks;
    int32_t nchunks;
    int32_t guided;
    struct cajeta_cpu_grid_slice* recs;
};
#define CAJ_CLAIM_LEFT_BITS 23
#define CAJ_CLAIM_JOBS_BITS 9
#define CAJ_CLAIM_LEFT(w) ((int32_t) ((w) & ((1u << CAJ_CLAIM_LEFT_BITS) - 1)))
#define CAJ_CLAIM_JOBS(w) ((int32_t) (((w) >> CAJ_CLAIM_LEFT_BITS) & ((1u << CAJ_CLAIM_JOBS_BITS) - 1)))
#define CAJ_CLAIM_GEN(w)  ((uint32_t) ((w) >> (CAJ_CLAIM_LEFT_BITS + CAJ_CLAIM_JOBS_BITS)))
static struct {
    int            started;
    int            nthreads;                 // persistent workers (= caller cap - 1)
    pthread_t      threads[CAJETA_XPU_CPU_MAX_WORKERS];
    pthread_mutex_t mu;
    pthread_cond_t  go;                      // workers wait for a new generation
    pthread_cond_t  done_cv;                 // caller waits for the last chunk
    pthread_cond_t  up_cv;                   // ensure() waits for new workers to start
    int             running;                 // workers past their thread registration
    // The words every launch touches, on one cache line wherever the struct lands.
    struct {
        _Alignas(64) uint64_t generation;    // bumped per dispatch
        uint64_t        claim;               // generation:32 | njobs:9 | chunks left:23
        int32_t         done;                // chunks of this launch finished
        int             shutdown;
    };
    // Per-worker generation baseline. A worker added mid-life must not treat the
    // generation already in flight as new work — it would run and decrement a
    // dispatch it was never counted in. ensure() seeds this to the live
    // generation (under mu) before the thread starts, so the newcomer waits for
    // the NEXT dispatch, which counts it.
    uint64_t        worker_seen[CAJETA_XPU_CPU_MAX_WORKERS];
    const struct caj_kpool_launch* launch;   // read only under a claim of its generation
    // Last, so the words every launch touches keep their cache lines.
    pthread_cond_t  park_cv;                 // workers at or above park_at wait here
    int             park_at;                 // the cap's worker count: ids at or above it park
} g_caj_kpool = {
    // These pthread primitives MUST carry their static initializers explicitly:
    // on winpthreads the initializers are -1 sentinels, and a ZEROED mutex or
    // condvar is invalid — the first CPU launch on Windows hung forever.
    .mu   = PTHREAD_MUTEX_INITIALIZER,
    .go   = PTHREAD_COND_INITIALIZER,
    .done_cv = PTHREAD_COND_INITIALIZER,
    .up_cv = PTHREAD_COND_INITIALIZER,
    .park_cv = PTHREAD_COND_INITIALIZER,
    .park_at = CAJETA_XPU_CPU_MAX_WORKERS,
};
_Static_assert(offsetof(__typeof__(g_caj_kpool), shutdown) / 64
                   == offsetof(__typeof__(g_caj_kpool), generation) / 64,
               "the pool's per-launch words must share one cache line");

// Effective spin budgets, resolved once from the environment before any spin.
static int caj_worker_spin = -1;
static int caj_join_spin = -1;
static void caj_kpool_resolve_spin(void) {
    if (caj_worker_spin < 0) {
        const char* e = getenv("CAJETA_XPU_CPU_WORKER_SPIN");
        caj_worker_spin = e ? atoi(e) : CAJETA_XPU_CPU_WORKER_SPIN;
        if (caj_worker_spin < 0) caj_worker_spin = 0;
    }
    if (caj_join_spin < 0) {
        const char* e = getenv("CAJETA_XPU_CPU_JOIN_SPIN");
        caj_join_spin = e ? atoi(e) : CAJETA_XPU_CPU_JOIN_SPIN;
        if (caj_join_spin < 0) caj_join_spin = 0;
    }
}

// --- Worker cap + last-launch observability ---------------------------------
// Settable in-process as well as from the env: a measurement must alternate.
static int caj_worker_cap = -1;                 /* -1 = not yet resolved */
static int32_t caj_last_workers = 0;            /* what the last launch used */

static int caj_resolve_worker_cap(void) {
    int c = __atomic_load_n(&caj_worker_cap, __ATOMIC_ACQUIRE);
    if (c >= 0) return c;
    const char* e = getenv("CAJETA_XPU_CPU_WORKERS");
    c = e ? atoi(e) : 0;
    if (c < 0) c = 0;
    __atomic_store_n(&caj_worker_cap, c, __ATOMIC_RELEASE);
    return c;
}

void __cajeta_xpu_cpu_set_worker_cap(int32_t n) {
    __atomic_store_n(&caj_worker_cap, n < 0 ? 0 : (int) n, __ATOMIC_RELEASE);
}

int32_t __cajeta_xpu_cpu_worker_cap(void) {
    return (int32_t) caj_resolve_worker_cap();
}

int32_t __cajeta_xpu_cpu_last_workers(void) {
    return __atomic_load_n(&caj_last_workers, __ATOMIC_ACQUIRE);
}

// Wait for the generation to advance past `seen`: spin (ACQUIRE pairs with
// dispatch's RELEASE store), then cond_wait under mu. 0 means shutdown.
static uint64_t caj_kpool_wait_gen(uint64_t seen) {
    for (int spins = 0; spins < caj_worker_spin; ++spins) {
        uint64_t g = __atomic_load_n(&g_caj_kpool.generation, __ATOMIC_ACQUIRE);
        if (g != seen) return g;
        if (__atomic_load_n(&g_caj_kpool.shutdown, __ATOMIC_ACQUIRE)) return 0;
        CAJ_CPU_PAUSE();
    }
    // Slow path: re-check under the mutex to close the lost-wakeup window with
    // dispatch (which bumps generation + broadcasts go while holding mu).
    pthread_mutex_lock(&g_caj_kpool.mu);
    uint64_t g;
    while ((g = __atomic_load_n(&g_caj_kpool.generation, __ATOMIC_ACQUIRE)) == seen
           && !__atomic_load_n(&g_caj_kpool.shutdown, __ATOMIC_ACQUIRE))
        pthread_cond_wait(&g_caj_kpool.go, &g_caj_kpool.mu);
    pthread_mutex_unlock(&g_caj_kpool.mu);
    return __atomic_load_n(&g_caj_kpool.shutdown, __ATOMIC_ACQUIRE) ? 0 : g;
}

// Test hook: worker `id` (-1 = every worker) sleeps `ns` after waking for the next
// dispatch, as a preempted worker would; ns 0 clears it.
static int32_t g_caj_hold_id = 0;
static int64_t g_caj_hold_ns = 0;
static uint64_t g_caj_hold_gen = 0;
void __cajeta_xpu_cpu_test_hold_worker(int32_t id, int64_t ns) {
    __atomic_store_n(&g_caj_hold_id, id, __ATOMIC_RELAXED);
    __atomic_store_n(&g_caj_hold_ns, ns, __ATOMIC_RELAXED);
    __atomic_store_n(&g_caj_hold_gen,
                     ns > 0 ? __atomic_load_n(&g_caj_kpool.generation, __ATOMIC_ACQUIRE) + 1 : 0,
                     __ATOMIC_RELEASE);
}
static void caj_kpool_maybe_hold(long myid, uint64_t g) {
    if (__atomic_load_n(&g_caj_hold_gen, __ATOMIC_ACQUIRE) != g) return;
    int32_t id = __atomic_load_n(&g_caj_hold_id, __ATOMIC_RELAXED);
    if (id >= 0 && id != myid) return;
    int64_t ns = __atomic_load_n(&g_caj_hold_ns, __ATOMIC_RELAXED);
    struct timespec ts = {(time_t) (ns / 1000000000LL), (long) (ns % 1000000000LL)};
    nanosleep(&ts, NULL);
}

// Claim and run chunks of generation `g` until none are left. A worker takes part
// only when its id is under the launch's njobs; the caller (id < 0) always does.
// The descriptor is read only under a claim, so the launch is still live.
static void caj_kpool_work(long id, uint64_t g) {
    uint32_t gen = (uint32_t) g;
    uint64_t w = __atomic_load_n(&g_caj_kpool.claim, __ATOMIC_ACQUIRE);
    for (;;) {
        if (CAJ_CLAIM_GEN(w) != gen || CAJ_CLAIM_LEFT(w) == 0) return;
        if (id >= 0 && id >= CAJ_CLAIM_JOBS(w)) return;
        if (!__atomic_compare_exchange_n(&g_caj_kpool.claim, &w, w - 1, 0,
                                         __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            continue;
        const struct caj_kpool_launch* L = g_caj_kpool.launch;
        int32_t chunk = L->nchunks - CAJ_CLAIM_LEFT(w);
        struct cajeta_cpu_grid_slice sl = L->proto;
        if (L->guided > 0) {
            __cajeta_xpu_cpu_guided_chunk(L->nblocks, L->guided, chunk, &sl.bStart, &sl.bEnd);
        } else {
            sl.bStart = (int32_t) ((int64_t) chunk * L->nblocks / L->nchunks);
            sl.bEnd = (int32_t) ((int64_t) (chunk + 1) * L->nblocks / L->nchunks);
        }
        struct cajeta_cpu_grid_slice* rec = &L->recs[id >= 0 ? id : CAJ_CLAIM_JOBS(w)];
        int64_t tb = sl.trace ? caj_cpu_trace_now_ns() : 0;
        sl.trace = 0;
        cajeta_xpu_cpu_run_slice(&sl);
        if (L->proto.trace) {
            if (rec->tBeg == 0) rec->tBeg = tb;
            rec->tEnd = caj_cpu_trace_now_ns();
        }
        // L is dead once the last chunk counts: read nchunks first. ACQ_REL so the
        // joiner that reads the last count sees this chunk's stores.
        int32_t nchunks = L->nchunks;
        if (__atomic_add_fetch(&g_caj_kpool.done, 1, __ATOMIC_ACQ_REL) == nchunks) {
            pthread_mutex_lock(&g_caj_kpool.mu);
            pthread_cond_signal(&g_caj_kpool.done_cv);
            pthread_mutex_unlock(&g_caj_kpool.mu);
        }
        w = __atomic_load_n(&g_caj_kpool.claim, __ATOMIC_ACQUIRE);
    }
}

// Times a worker parked above the cap (a diagnostic for tests).
static int64_t g_caj_surplus_parks = 0;
int64_t __cajeta_xpu_cpu_dbg_surplus_parks(void) {
    return __atomic_load_n(&g_caj_surplus_parks, __ATOMIC_RELAXED);
}

// A pool worker runs program work: every return path unregisters it.
static void* caj_kpool_worker_body(void* arg);

static void* caj_kpool_worker_main(void* arg) {
    __cajeta_prof_thread_register();
    pthread_mutex_lock(&g_caj_kpool.mu);
    g_caj_kpool.running++;
    pthread_cond_broadcast(&g_caj_kpool.up_cv);
    pthread_mutex_unlock(&g_caj_kpool.mu);
    void* r = caj_kpool_worker_body(arg);
    __cajeta_prof_thread_unregister();
    return r;
}

static void* caj_kpool_worker_body(void* arg) {
    long myid = (long) (intptr_t) arg;
    // Start level with the generation live when this worker was spawned (set by
    // ensure() under mu), so a worker added mid-life waits for the NEXT dispatch
    // — which counts it in active — instead of racing the one in flight. A
    // dispatch that races ahead of the first wait still registers (g != seen).
    uint64_t seen = g_caj_kpool.worker_seen[myid];
    for (;;) {
        uint64_t g = caj_kpool_wait_gen(seen);
        if (g == 0) break;                       // shutdown
        seen = g;
        caj_kpool_maybe_hold(myid, g);
        caj_kpool_work(myid, g);
        if (myid < __atomic_load_n(&g_caj_kpool.park_at, __ATOMIC_ACQUIRE)) continue;
        // Above the cap: sleep until a dispatch raises it, then join the live generation.
        __atomic_add_fetch(&g_caj_surplus_parks, 1, __ATOMIC_RELAXED);
        pthread_mutex_lock(&g_caj_kpool.mu);
        while (myid >= g_caj_kpool.park_at && !__atomic_load_n(&g_caj_kpool.shutdown, __ATOMIC_ACQUIRE))
            pthread_cond_wait(&g_caj_kpool.park_cv, &g_caj_kpool.mu);
        seen = __atomic_load_n(&g_caj_kpool.generation, __ATOMIC_ACQUIRE) - 1;
        pthread_mutex_unlock(&g_caj_kpool.mu);
        if (__atomic_load_n(&g_caj_kpool.shutdown, __ATOMIC_ACQUIRE)) break;
    }
    return NULL;
}

// How many pool workers exist right now — a diagnostic for tests.
int32_t __cajeta_xpu_cpu_pool_threads(void) {
    return (int32_t) g_caj_kpool.nthreads;
}

// Lazily create `cap-1` persistent workers (the caller runs one slice itself);
// grows when a later launch wants more, never shrinks. Must NOT hold mu.
static void caj_kpool_ensure(int cap) {
    int want = cap - 1;                       // caller runs one slice itself
    if (want < 0) want = 0;
    if (want > CAJETA_XPU_CPU_MAX_WORKERS) want = CAJETA_XPU_CPU_MAX_WORKERS;
    caj_kpool_resolve_spin();
    pthread_mutex_lock(&g_caj_kpool.mu);
    // mu/go/done_cv carry PTHREAD_*_INITIALIZER from the designated initializer
    // above; do NOT pthread_mutex_init(&mu) here — we hold it.
    g_caj_kpool.started = 1;
    __cajeta_live_set_go_multithreaded();     // second-thread barrier (see live-set)
    while (g_caj_kpool.nthreads < want) {
        long id = g_caj_kpool.nthreads;
        // Seed the newcomer level with the live generation (we hold mu, and
        // dispatch bumps generation under mu, so this is the value the next
        // dispatch advances PAST). The write precedes pthread_create, so the
        // thread is guaranteed to see it. The newcomer then waits for that next
        // dispatch — which counts it in active — rather than racing the one in
        // flight and decrementing a job it was never part of.
        g_caj_kpool.worker_seen[id] =
            __atomic_load_n(&g_caj_kpool.generation, __ATOMIC_RELAXED);
        if (pthread_create(&g_caj_kpool.threads[id], NULL,
                           caj_kpool_worker_main, (void*) (intptr_t) id) != 0)
            break;                            // spawn failed: cap the pool here
        g_caj_kpool.nthreads++;
    }
    // A launch does not wait for a worker that never claims, so the pool is not
    // built until every worker is running (and registered with the sampler).
    while (g_caj_kpool.running < g_caj_kpool.nthreads)
        pthread_cond_wait(&g_caj_kpool.up_cv, &g_caj_kpool.mu);
    pthread_mutex_unlock(&g_caj_kpool.mu);
}

// Publish `L` to workers 0..njobs-1 and wake them; returns the generation.
static uint64_t caj_kpool_dispatch(const struct caj_kpool_launch* L, int njobs) {
    int park_at = (int) cajeta_xpu_cpu_pool_workers() - 1;
    if (park_at < njobs) park_at = njobs;
    uint64_t g = g_caj_kpool.generation + 1;
    g_caj_kpool.launch = L;
    __atomic_store_n(&g_caj_kpool.done, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_caj_kpool.claim,
                     ((uint64_t) (uint32_t) g << (CAJ_CLAIM_LEFT_BITS + CAJ_CLAIM_JOBS_BITS))
                     | ((uint64_t) njobs << CAJ_CLAIM_LEFT_BITS) | (uint64_t) L->nchunks,
                     __ATOMIC_RELEASE);
    // Hold mu across the bump + broadcast so a sleeping worker cannot miss it.
    pthread_mutex_lock(&g_caj_kpool.mu);
    int raised = park_at > g_caj_kpool.park_at;
    if (park_at != g_caj_kpool.park_at) __atomic_store_n(&g_caj_kpool.park_at, park_at, __ATOMIC_RELEASE);
    __atomic_store_n(&g_caj_kpool.generation, g, __ATOMIC_RELEASE);
    pthread_cond_broadcast(&g_caj_kpool.go);
    if (raised) pthread_cond_broadcast(&g_caj_kpool.park_cv);
    pthread_mutex_unlock(&g_caj_kpool.mu);
    return g;
}

// Wait until every chunk of the launch has finished; a worker never claimed
// is not waited for.
static void caj_kpool_join(int32_t nchunks) {
    for (int spins = 0; spins < caj_join_spin; ++spins) {
        if (__atomic_load_n(&g_caj_kpool.done, __ATOMIC_ACQUIRE) == nchunks) return;
        CAJ_CPU_PAUSE();
    }
    pthread_mutex_lock(&g_caj_kpool.mu);
    while (__atomic_load_n(&g_caj_kpool.done, __ATOMIC_ACQUIRE) != nchunks)
        pthread_cond_wait(&g_caj_kpool.done_cv, &g_caj_kpool.mu);
    pthread_mutex_unlock(&g_caj_kpool.mu);
}

// Join and dismantle the pool (the teardown hook). Workers park on a condvar in
// MODULE memory; parked past unload, it corrupts the futex. Rebuilds lazily.
void __cajeta_xpu_kpool_shutdown(void) {
    pthread_mutex_lock(&g_caj_kpool.mu);
    if (!g_caj_kpool.started) {
        pthread_mutex_unlock(&g_caj_kpool.mu);
        return;
    }
    __atomic_store_n(&g_caj_kpool.shutdown, 1, __ATOMIC_RELEASE);
    pthread_cond_broadcast(&g_caj_kpool.go);
    pthread_cond_broadcast(&g_caj_kpool.park_cv);
    int n = g_caj_kpool.nthreads;
    pthread_mutex_unlock(&g_caj_kpool.mu);
    for (int i = 0; i < n; ++i)
        pthread_join(g_caj_kpool.threads[i], NULL);
    // Reset for a clean lazy restart: no workers exist now, so clearing the
    // dispatch bookkeeping (generation included) races nothing.
    pthread_mutex_lock(&g_caj_kpool.mu);
    g_caj_kpool.nthreads = 0;
    g_caj_kpool.running = 0;
    g_caj_kpool.park_at = CAJETA_XPU_CPU_MAX_WORKERS;
    g_caj_kpool.started = 0;
    g_caj_kpool.launch = NULL;
    __atomic_store_n(&g_caj_kpool.claim, (uint64_t) 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_caj_kpool.done, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_caj_kpool.generation, (uint64_t) 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_caj_kpool.shutdown, 0, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_caj_kpool.mu);
}

// A wave kernel whose scalar twin ran did not compute: refuse the launch by
// name (Device.checkLaunch raises, reason 2) and say why once per launch.
static void cajeta_xpu_cpu_refuse_if_twin_ran(const char* name, int32_t before,
                                              int32_t blockX) {
    if (__cajeta_xpu_cpu_scalar_twin_hits() == before) return;
    cajeta_xpu_note_launch_refusal(name, CAJ_XPU_CPU);
    g_xpu_refusal_reason = 2;
    fprintf(stderr, "cajeta.xpu: CPU launch of '%s' refused: the work-item loop's "
            "scalar twin ran (block.x %d is not a multiple of the wave width, or "
            "the vectorizer's runtime check turned this launch away), which would "
            "run the wave ops at width 1\n", name, blockX);
}

// --- Promotion by measured work. The floor judges a launch by its work-item
// count, and a kernel whose work-item is a whole row group's dot ran inline for
// tens of microseconds while the pool waited. An inline launch under the floor
// is timed; a kernel over CAJETA_XPU_CPU_PROMOTE_NS twice fans out from then on.
#ifndef CAJETA_XPU_CPU_PROMOTE_NS
#define CAJETA_XPU_CPU_PROMOTE_NS 20000
#endif
#define CAJ_CPU_PROMOTE_SLOTS 1024
struct caj_cpu_promote_slot { void* fn; int32_t strikes; int32_t promoted; };
static struct caj_cpu_promote_slot g_cpu_promote[CAJ_CPU_PROMOTE_SLOTS];
static int32_t g_cpu_promote_count = 0;     // slots published, RELEASE-stored
static int32_t g_cpu_promoted_count = 0;
static int64_t g_cpu_promote_ns = -1;
static pthread_mutex_t g_cpu_promote_mu = PTHREAD_MUTEX_INITIALIZER;

static int64_t caj_cpu_promote_ns(void) {
    if (g_cpu_promote_ns < 0) {
        const char* e = getenv("CAJETA_XPU_CPU_PROMOTE_NS");
        int64_t v = e ? atoll(e) : 0;
        g_cpu_promote_ns = v > 0 ? v : CAJETA_XPU_CPU_PROMOTE_NS;
    }
    return g_cpu_promote_ns;
}
void __cajeta_xpu_cpu_set_promote_ns(int64_t ns) { g_cpu_promote_ns = ns > 0 ? ns : CAJETA_XPU_CPU_PROMOTE_NS; }
int64_t __cajeta_xpu_cpu_promote_ns(void) { return caj_cpu_promote_ns(); }
int32_t __cajeta_xpu_cpu_promoted_count(void) { return __atomic_load_n(&g_cpu_promoted_count, __ATOMIC_ACQUIRE); }
void __cajeta_xpu_cpu_promote_reset(void) {
    pthread_mutex_lock(&g_cpu_promote_mu);
    __atomic_store_n(&g_cpu_promote_count, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_cpu_promoted_count, 0, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_cpu_promote_mu);
}

// Whether `fn` fans out regardless of the floor: a lock-free scan of the published slots.
static int caj_cpu_promoted(void* fn) {
    int32_t n = __atomic_load_n(&g_cpu_promote_count, __ATOMIC_ACQUIRE);
    for (int32_t i = 0; i < n; ++i)
        if (g_cpu_promote[i].fn == fn) return __atomic_load_n(&g_cpu_promote[i].promoted, __ATOMIC_ACQUIRE);
    return 0;
}

// An inline launch of `fn` took `ns`; the second one over the threshold promotes it.
static void caj_cpu_promote_strike(void* fn, int64_t ns) {
    if (ns < caj_cpu_promote_ns()) return;
    pthread_mutex_lock(&g_cpu_promote_mu);
    int32_t n = g_cpu_promote_count;
    struct caj_cpu_promote_slot* slot = NULL;
    for (int32_t i = 0; i < n; ++i) if (g_cpu_promote[i].fn == fn) { slot = &g_cpu_promote[i]; break; }
    if (!slot && n < CAJ_CPU_PROMOTE_SLOTS) {
        slot = &g_cpu_promote[n];
        slot->fn = fn; slot->strikes = 0; slot->promoted = 0;
        __atomic_store_n(&g_cpu_promote_count, n + 1, __ATOMIC_RELEASE);
    }
    if (slot && !slot->promoted && ++slot->strikes >= 2) {
        __atomic_store_n(&slot->promoted, 1, __ATOMIC_RELEASE);
        __atomic_add_fetch(&g_cpu_promoted_count, 1, __ATOMIC_ACQ_REL);
    }
    pthread_mutex_unlock(&g_cpu_promote_mu);
}

// --- CAJETA_XPU_CPU_TRACE: where a parallel cpu launch's wall time goes, summed
// per kernel name. wall: dispatch to join returned. critical: dispatch to the
// last slice's end. idle: worker-ns at the barrier (last end minus each slice's
// own end). lag: worker-ns from dispatch to each slice's start (sleepers waking).
// gap: host-ns from the previous parallel launch's join to this dispatch.
// callerLate: the caller's own slice past the last worker's end.
struct cajeta_cpu_trace_row {
    const char* name;
    int64_t launches, serial, wallNs, criticalNs, idleNs, lagNs, gapNs, callerLateNs, serialNs, workers;
};
#define CAJ_CPU_TRACE_ROWS 512
static struct cajeta_cpu_trace_row g_cpu_trace_rows[CAJ_CPU_TRACE_ROWS];
static char g_cpu_trace_names[CAJ_CPU_TRACE_ROWS][128];
static int32_t g_cpu_trace_count = 0;
static int g_cpu_trace_on = -1;                 // -1: not yet read from the env
static int g_cpu_trace_dump_armed = 0;
static int64_t g_cpu_trace_prev_join = 0;
static pthread_mutex_t g_cpu_trace_mu = PTHREAD_MUTEX_INITIALIZER;

void __cajeta_xpu_cpu_trace_dump(void);
void __cajeta_atexit_push(void (*fn)(void*), void* arg);
static void caj_cpu_trace_dump_at_exit(void* arg) { (void) arg; __cajeta_xpu_cpu_trace_dump(); }

// The dump rides the runtime's own at-exit registry: a libc atexit() in JIT'd
// code is rewritten by the ORC platform and breaks the shared-stdlib session.
static int caj_cpu_trace_enabled(void) {
    if (g_cpu_trace_on < 0) {
        const char* e = getenv("CAJETA_XPU_CPU_TRACE");
        g_cpu_trace_on = (e && *e && strcmp(e, "0") != 0) ? 1 : 0;
        if (g_cpu_trace_on && !g_cpu_trace_dump_armed) {
            g_cpu_trace_dump_armed = 1;
            __cajeta_atexit_push(caj_cpu_trace_dump_at_exit, NULL);
        }
    }
    return g_cpu_trace_on;
}

// The row for `name`, made on first sight; NULL past the table. Caller holds mu.
static struct cajeta_cpu_trace_row* caj_cpu_trace_row_for(const char* name) {
    for (int32_t i = 0; i < g_cpu_trace_count; ++i)
        if (strcmp(g_cpu_trace_names[i], name) == 0) return &g_cpu_trace_rows[i];
    if (g_cpu_trace_count >= CAJ_CPU_TRACE_ROWS) return NULL;
    int32_t i = g_cpu_trace_count++;
    snprintf(g_cpu_trace_names[i], sizeof g_cpu_trace_names[i], "%s", name);
    memset(&g_cpu_trace_rows[i], 0, sizeof g_cpu_trace_rows[i]);
    g_cpu_trace_rows[i].name = g_cpu_trace_names[i];
    return &g_cpu_trace_rows[i];
}

static void caj_cpu_trace_serial(const char* name, int64_t t0) {
    int64_t t1 = caj_cpu_trace_now_ns();
    pthread_mutex_lock(&g_cpu_trace_mu);
    struct cajeta_cpu_trace_row* r = caj_cpu_trace_row_for(name);
    if (r) { r->serial++; r->serialNs += t1 - t0; }
    pthread_mutex_unlock(&g_cpu_trace_mu);
}

static void caj_cpu_trace_parallel(const char* name, const struct cajeta_cpu_grid_slice* slices,
                                   int32_t nworkers, int64_t t0) {
    int64_t t1 = caj_cpu_trace_now_ns();
    int64_t maxEnd = t0, maxOther = t0, idle = 0, lag = 0;
    for (int32_t i = 0; i < nworkers; ++i) {
        if (slices[i].tEnd > maxEnd) maxEnd = slices[i].tEnd;
        if (i != nworkers - 1 && slices[i].tEnd > maxOther) maxOther = slices[i].tEnd;
    }
    for (int32_t i = 0; i < nworkers; ++i) {
        idle += maxEnd - (slices[i].tEnd > 0 ? slices[i].tEnd : t0);   // no claim: idle throughout
        if (slices[i].tBeg > t0) lag += slices[i].tBeg - t0;
    }
    int64_t callerEnd = slices[nworkers - 1].tEnd;
    int64_t callerLate = callerEnd > maxOther ? callerEnd - maxOther : 0;
    pthread_mutex_lock(&g_cpu_trace_mu);
    int64_t gap = g_cpu_trace_prev_join > 0 && t0 > g_cpu_trace_prev_join ? t0 - g_cpu_trace_prev_join : 0;
    g_cpu_trace_prev_join = t1;
    struct cajeta_cpu_trace_row* r = caj_cpu_trace_row_for(name);
    if (r) {
        r->launches++;
        r->wallNs += t1 - t0;
        r->criticalNs += maxEnd - t0;
        r->idleNs += idle;
        r->lagNs += lag;
        r->gapNs += gap;
        r->callerLateNs += callerLate;
        r->workers += nworkers;
    }
    pthread_mutex_unlock(&g_cpu_trace_mu);
}

void __cajeta_xpu_cpu_trace_set(int32_t on) { g_cpu_trace_on = on ? 1 : 0; }

void __cajeta_xpu_cpu_trace_reset(void) {
    pthread_mutex_lock(&g_cpu_trace_mu);
    g_cpu_trace_count = 0;
    g_cpu_trace_prev_join = 0;
    pthread_mutex_unlock(&g_cpu_trace_mu);
}

int32_t __cajeta_xpu_cpu_trace_rows(void) { return g_cpu_trace_count; }

int32_t __cajeta_xpu_cpu_trace_row(int32_t i, struct cajeta_cpu_trace_row* out) {
    pthread_mutex_lock(&g_cpu_trace_mu);
    int ok = i >= 0 && i < g_cpu_trace_count;
    if (ok) *out = g_cpu_trace_rows[i];
    pthread_mutex_unlock(&g_cpu_trace_mu);
    return ok;
}

// The table to stderr, totals first, rows by wall time; at exit when the env set it.
void __cajeta_xpu_cpu_trace_dump(void) {
    pthread_mutex_lock(&g_cpu_trace_mu);
    int32_t n = g_cpu_trace_count;
    int32_t order[CAJ_CPU_TRACE_ROWS];
    struct cajeta_cpu_trace_row t = {0};
    for (int32_t i = 0; i < n; ++i) {
        order[i] = i;
        const struct cajeta_cpu_trace_row* r = &g_cpu_trace_rows[i];
        t.launches += r->launches; t.serial += r->serial; t.wallNs += r->wallNs;
        t.criticalNs += r->criticalNs; t.idleNs += r->idleNs; t.lagNs += r->lagNs;
        t.gapNs += r->gapNs; t.callerLateNs += r->callerLateNs; t.serialNs += r->serialNs;
        t.workers += r->workers;
    }
    for (int32_t i = 1; i < n; ++i) {
        int32_t k = order[i], j = i;
        while (j > 0 && g_cpu_trace_rows[order[j - 1]].wallNs < g_cpu_trace_rows[k].wallNs) { order[j] = order[j - 1]; --j; }
        order[j] = k;
    }
    double avgW = t.launches > 0 ? (double) t.workers / (double) t.launches : 1.0;
    double workerMs = (double) t.criticalNs * avgW / 1e6;
    fprintf(stderr, "cajeta.xpu: cpu trace: %lld parallel launches (%lld serial, %.1f ms), wall %.1f ms, "
            "critical %.1f ms, idle %.1f worker-ms (%.1f%% of %.1f worker-ms inside launches), "
            "lag %.1f worker-ms, host gap %.1f ms, caller late %.1f ms, %d kernels promoted\n",
            (long long) t.launches, (long long) t.serial, t.serialNs / 1e6, t.wallNs / 1e6,
            t.criticalNs / 1e6, t.idleNs / 1e6, workerMs > 0 ? 100.0 * t.idleNs / 1e6 / workerMs : 0.0,
            workerMs, t.lagNs / 1e6, t.gapNs / 1e6, t.callerLateNs / 1e6, __cajeta_xpu_cpu_promoted_count());
    fprintf(stderr, "  %-60s %8s %10s %10s %12s %6s %10s %10s %10s %6s\n", "kernel", "launches",
            "wall ms", "crit ms", "idle wk-ms", "idle%", "lag wk-ms", "gap ms", "late ms", "wk");
    for (int32_t i = 0; i < n; ++i) {
        const struct cajeta_cpu_trace_row* r = &g_cpu_trace_rows[order[i]];
        double w = r->launches > 0 ? (double) r->workers / (double) r->launches : 1.0;
        double wk = (double) r->criticalNs * w;
        fprintf(stderr, "  %-60s %8lld %10.1f %10.1f %12.1f %6.1f %10.1f %10.1f %10.1f %6.1f\n",
                r->name, (long long) r->launches, r->wallNs / 1e6, r->criticalNs / 1e6, r->idleNs / 1e6,
                wk > 0 ? 100.0 * (double) r->idleNs / wk : 0.0, r->lagNs / 1e6, r->gapNs / 1e6,
                r->callerLateNs / 1e6, w);
        if (r->serial) fprintf(stderr, "  %-60s %8lld serial launches, %.1f ms\n", "", (long long) r->serial, r->serialNs / 1e6);
    }
    pthread_mutex_unlock(&g_cpu_trace_mu);
}

// What a cpu launch site's kernel name resolves to, kept until a registration or a level change.
struct caj_cpu_res {
    const char* key;      // the launch site's name pointer
    char name[232];       // ... and what it pointed at, verified per hit
    uint64_t cpuGen;      // g_cpu_level_gen when filled
    unsigned gen;         // g_xpu_registry_gen when filled
    void* fn;
    struct cajeta_kparams* kp;
};
#define CAJ_CPU_RES_SLOTS 1024   // a power of two
static struct caj_cpu_res g_cpu_res[CAJ_CPU_RES_SLOTS];
static pthread_mutex_t g_cpu_res_lock = PTHREAD_MUTEX_INITIALIZER;

// The thunk and parameter record of `name`, found once a launch site; a refused or absent kernel is asked again.
static void* caj_cpu_found(const char* name, struct cajeta_kparams** kp) {
    const size_t len = strlen(name);
    uintptr_t h = (uintptr_t) name;
    h ^= h >> 17; h *= (uintptr_t) 0x9E3779B97F4A7C15ull; h ^= h >> 29;
    struct caj_cpu_res* r = &g_cpu_res[(unsigned) h & (CAJ_CPU_RES_SLOTS - 1)];
    void* fn = NULL;
    if (len < sizeof(r->name)) {
        pthread_mutex_lock(&g_cpu_res_lock);
        if (r->key == name && r->fn && r->cpuGen == g_cpu_level_gen && r->gen == g_xpu_registry_gen
                && memcmp(r->name, name, len + 1) == 0) {
            fn = r->fn;
            *kp = r->kp;
        }
        pthread_mutex_unlock(&g_cpu_res_lock);
        if (fn) return fn;
    }
    const uint64_t cpuGen = g_cpu_level_gen;
    const unsigned gen = g_xpu_registry_gen;
    fn = __cajeta_xpu_lookup_cpu_kernel(name);
    *kp = fn ? cajeta_xpu_find_kparams(name) : NULL;
    if (fn && len < sizeof(r->name)) {
        pthread_mutex_lock(&g_cpu_res_lock);
        r->key = name;
        memcpy(r->name, name, len + 1);
        r->cpuGen = cpuGen;
        r->gen = gen;
        r->fn = fn;
        r->kp = *kp;
        pthread_mutex_unlock(&g_cpu_res_lock);
    }
    return fn;
}

// Raises a launch's access past a buffer as refusal 13: the argument, its bytes and the place.
// A device kernel's bounds fault, read back from the fault record: `arg` is the argument, or -1 for the
// kernel's own memory, and `at` the byte the access starts at. The buffer's bytes are not known here.
static void caj_device_bounds_raise(const char* name, int32_t backend, int64_t arg, int64_t at) {
    cajeta_xpu_note_launch_refusal(name, backend);
    g_xpu_refusal_reason = 13;
    g_xpu_refusal_detail[0] = arg;
    g_xpu_refusal_detail[1] = -1;
    g_xpu_refusal_detail[2] = at;
}

static void caj_cpu_bounds_raise(const char* name, const struct caj_cpu_bounds_fault* f) {
    if (!f->hit) return;
    cajeta_xpu_note_launch_refusal(name, CAJ_XPU_CPU);
    g_xpu_refusal_reason = f->stated ? 15 : 13;
    g_xpu_refusal_detail[0] = f->hit > CAJ_CPU_BOUNDS_ARGS ? CAJ_CPU_BOUNDS_ARGS - f->hit : f->hit - 1;
    g_xpu_refusal_detail[1] = f->length;
    g_xpu_refusal_detail[2] = f->at;
}

// CPU launch: resolve the registered thunk and run the grid, chunked across
// min(blocks, cores) workers — blocks fan out, never one block's work-items.
static void cajeta_xpu_launch_cpu(const char* name,
                                  int32_t gridX, int32_t gridY, int32_t gridZ,
                                  int32_t blockX, int32_t blockY, int32_t blockZ,
                                  int32_t sharedBytes, void* argv,
                                  int32_t specCount, const int32_t* specValues) {
    struct cajeta_kparams* kp = NULL;
    void* p = caj_cpu_found(name, &kp);
    if (!p) {
        // Counted like every dispatch that did not run (Device.launchFailures()),
        // and recorded by name so Device.checkLaunch() can raise on it.
        cajeta_xpu_note_launch_refusal(name, CAJ_XPU_CPU);
        fprintf(stderr, "cajeta.xpu: no registered CPU kernel '%s' to launch\n",
                name);
        return;
    }
    if (kp && argv) {
        for (int i = 0; i < kp->count; ++i) {
            if (kp->kind[i] != CAJETA_KP_BUFFER_ARRAY) continue;
            const int64_t* arr = (const int64_t*) ((void**) argv)[i];
            int64_t cnt = arr ? arr[0] : -1;
            if (cnt < 0 || cnt > 16) {   // 16 = kMaxBindlessBuffers
                cajeta_xpu_note_launch_failure();
                fprintf(stderr, "cajeta.xpu: CPU kernel '%s' bindless buffer-array "
                        "count %lld out of range; not launching\n", name,
                        (long long) cnt);
                return;
            }
        }
    }
    cajeta_cpu_launch_fn fn = (cajeta_cpu_launch_fn) p;
    if (gridX < 1) gridX = 1; if (gridY < 1) gridY = 1; if (gridZ < 1) gridZ = 1;
    // sharedBytes becomes a per-block alloca on the worker's stack; bound it so
    // an absurd value cannot blow the stack.
    if (sharedBytes < 0 || (uint32_t) sharedBytes > (16u << 20)) {
        fprintf(stderr, "cajeta.xpu: CPU launch sharedBytes %d out of range "
                "(max 16 MiB); not launching '%s'\n", sharedBytes, name);
        return;
    }


    struct caj_cpu_bounds_fault past = {0, 0, 0};
    const int64_t* lengths = argv && g_cpu_lengths_argv == argv ? g_cpu_lengths_mine : NULL;
    g_cpu_lengths_argv = NULL;
    // A software acceleration structure is one block of words, which its header sizes: the launch site
    // has no length for it, so it is filled in here, in the launch's own record.
    if (lengths && kp)
        for (int i = 0; i < kp->count; ++i) {
            if (kp->kind[i] != CAJETA_KP_ACCEL) continue;
            const int64_t* slot = (const int64_t*) ((void**) argv)[i];
            if (slot) ((int64_t*) lengths)[i] = caj_accel_software_bytes(slot[0], ((const int32_t*) slot)[3]);
        }
    __atomic_fetch_add(lengths ? &g_cpu_launches_checked : &g_cpu_launches_unchecked, (int64_t) 1, __ATOMIC_RELAXED);
    const int32_t twinsBefore = __cajeta_xpu_cpu_scalar_twin_hits();
    __atomic_store_n(&g_cpu_align_fault[0], (int64_t) 0, __ATOMIC_RELAXED);
    const int trace = caj_cpu_trace_enabled();
    const int64_t t0 = trace ? caj_cpu_trace_now_ns() : 0;

    // CAJETA_XPU_CPU_SERIAL forces single-threaded execution. Read once.
    static int force_serial = -1;
    if (force_serial < 0) force_serial = getenv("CAJETA_XPU_CPU_SERIAL") ? 1 : 0;

    // 64-bit: gridX*gridY*gridZ wraps in int32 (a silent no-op, or 0 ->
    // divide-by-zero in run_slice), so clamp an absurd grid with a diagnostic.
    int64_t nblocks64 = (int64_t) gridX * (int64_t) gridY * (int64_t) gridZ;
    if (nblocks64 > INT32_MAX) {
        fprintf(stderr, "cajeta.xpu: CPU grid block count %lld exceeds INT32_MAX; "
                "clamping to %d\n", (long long) nblocks64, INT32_MAX);
        nblocks64 = INT32_MAX;
    }
    int32_t nblocks = (int32_t) nblocks64;
    int64_t blockSize = (int64_t) (blockX > 0 ? blockX : 1) *
                        (int64_t) (blockY > 0 ? blockY : 1) *
                        (int64_t) (blockZ > 0 ? blockZ : 1);
    int64_t total = (int64_t) nblocks * blockSize;
    int64_t pool = cajeta_xpu_cpu_pool_workers();
    int32_t nworkers = (int32_t) ((int64_t) nblocks < pool ? (int64_t) nblocks : pool);

    const int inlineOnly = force_serial || nblocks <= 1 || nworkers <= 1;
    const int underFloor = !inlineOnly && total < caj_cpu_parallel_min() && !caj_cpu_promoted(p);
    if (inlineOnly || underFloor) {
        // Record 1, not nworkers: one thread ran the whole grid.
        __atomic_store_n(&caj_last_workers, 1, __ATOMIC_RELEASE);
        struct cajeta_cpu_grid_slice all = {fn, (void**) argv,
                                            blockX, blockY, blockZ,
                                            gridX, gridY, gridZ,
                                            0, nblocks, sharedBytes,
                                            specCount, specValues, 0, 0, 0};
        all.lengths = lengths;
        all.fault = &past;
        const int64_t tInline = underFloor ? caj_cpu_trace_now_ns() : 0;
        cajeta_xpu_cpu_run_slice(&all);
        if (underFloor) caj_cpu_promote_strike(p, caj_cpu_trace_now_ns() - tInline);
        if (trace) caj_cpu_trace_serial(name, t0);
        cajeta_xpu_cpu_refuse_if_twin_ran(name, twinsBefore, blockX);
        cajeta_xpu_cpu_raise_align_fault(name);
        caj_cpu_bounds_raise(name, &past);
        return;
    }

    // The caller and nworkers - 1 pool workers claim the blocks in chunks; a
    // worker that is not yet awake leaves its share to the others.
    __atomic_store_n(&caj_last_workers, nworkers, __ATOMIC_RELEASE);
    caj_kpool_ensure(nworkers);
    int njobs = nworkers - 1;
    if (njobs > g_caj_kpool.nthreads) njobs = g_caj_kpool.nthreads;
    const int32_t perWorker = caj_cpu_chunks_per_worker();
    int64_t nchunks = perWorker > 0 ? (int64_t) nworkers * perWorker
                                    : __cajeta_xpu_cpu_guided_chunk_count(nblocks, nworkers);
    if (nchunks > nblocks) nchunks = nblocks;
    struct cajeta_cpu_grid_slice recs[CAJETA_XPU_CPU_MAX_WORKERS + 1];
    if (trace) memset(recs, 0, sizeof(struct cajeta_cpu_grid_slice) * (size_t) (njobs + 1));
    struct caj_kpool_launch L = {
        {fn, (void**) argv, blockX, blockY, blockZ, gridX, gridY, gridZ,
         0, 0, sharedBytes, specCount, specValues, trace, 0, 0},
        nblocks, (int32_t) nchunks, perWorker > 0 ? 0 : nworkers, recs};
    L.proto.lengths = lengths;
    L.proto.fault = &past;
    uint64_t g = caj_kpool_dispatch(&L, njobs);
    caj_kpool_work(-1, g);
    caj_kpool_join(L.nchunks);
    if (trace) caj_cpu_trace_parallel(name, recs, njobs + 1, t0);
    cajeta_xpu_cpu_refuse_if_twin_ran(name, twinsBefore, blockX);
    cajeta_xpu_cpu_raise_align_fault(name);
    caj_cpu_bounds_raise(name, &past);
}

// --- Buffer<T> device memory (backend-dispatched) ---------------------------
// The int64 handle is the backend's device pointer, buffer-table index, or host
// block; the MemoryKind ordinals MUST match xpu/core/MemoryKind.cajeta.
enum {
    CAJ_MEMKIND_DEVICE  = 0,
    CAJ_MEMKIND_PINNED  = 1,
    CAJ_MEMKIND_UNIFIED = 2
};
// --- CAJETA_XPU_ALLOC_TRACE: a device-memory ledger attributed to cajeta
// source lines. Every buffer alloc/free prints its bytes, the running total,
// and the innermost cajeta frame OUTSIDE cajeta.xpu (the site that asked),
// plus that frame's caller. Process RSS cannot see device memory on any
// backend (hipMalloc on a UMA part is GTT, pinned outside the process), so
// "who allocated the other N GB" has no instrument without this.
#include <pthread.h>
extern int32_t __cajeta_stack_depth(void);
extern const char* __cajeta_stack_type(int32_t i);
extern const char* __cajeta_stack_method(int32_t i);
extern const char* __cajeta_stack_file(int32_t i);
extern int32_t __cajeta_stack_line(int32_t i);
static int caj_alloc_trace_on(void) {
    static int on = -1;
    if (on < 0) on = getenv("CAJETA_XPU_ALLOC_TRACE") ? 1 : 0;
    return on;
}
// handle -> bytes, so a free can report what it released. Open addressing
// over a fixed table; a run allocates thousands of buffers, not millions.
#define CAJ_LEDGER_SLOTS 65536
static struct { int64_t h; uint64_t b; } caj_ledger[CAJ_LEDGER_SLOTS];
static uint64_t caj_ledger_total;
static pthread_mutex_t caj_ledger_mu = PTHREAD_MUTEX_INITIALIZER;
static uint32_t caj_ledger_slot(int64_t h) {
    uint64_t x = (uint64_t) h; x ^= x >> 33; x *= 0xff51afd7ed558ccdULL; x ^= x >> 33;
    return (uint32_t) (x & (CAJ_LEDGER_SLOTS - 1));
}
static void caj_ledger_site(char* out, size_t cap) {
    int32_t n = __cajeta_stack_depth();
    int32_t i = 0;
    // Skip frames inside cajeta.xpu itself: the constructor is never the answer.
    while (i < n && strncmp(__cajeta_stack_type(i), "cajeta.xpu.", 11) == 0) i++;
    if (i >= n) { snprintf(out, cap, "<no cajeta frame>"); return; }
    const char* f0 = __cajeta_stack_file(i);
    const char* b0 = f0; for (const char* q = f0; *q; q++) if (*q == '/') b0 = q + 1;
    int w = snprintf(out, cap, "%s.%s(%s:%d)", __cajeta_stack_type(i),
                     __cajeta_stack_method(i), b0, __cajeta_stack_line(i));
    if (i + 1 < n && w > 0 && (size_t) w < cap) {
        const char* f1 = __cajeta_stack_file(i + 1);
        const char* b1 = f1; for (const char* q = f1; *q; q++) if (*q == '/') b1 = q + 1;
        snprintf(out + w, cap - (size_t) w, " <- %s.%s(%s:%d)", __cajeta_stack_type(i + 1),
                 __cajeta_stack_method(i + 1), b1, __cajeta_stack_line(i + 1));
    }
}
static void caj_ledger_note(int64_t h, uint64_t bytes, int32_t kind, int alloc) {
    char site[512];
    caj_ledger_site(site, sizeof site);
    pthread_mutex_lock(&caj_ledger_mu);
    uint32_t s = caj_ledger_slot(h);
    if (alloc) {
        for (uint32_t k = 0; k < CAJ_LEDGER_SLOTS; k++, s = (s + 1) & (CAJ_LEDGER_SLOTS - 1))
            if (caj_ledger[s].h == 0) { caj_ledger[s].h = h; caj_ledger[s].b = bytes; break; }
        caj_ledger_total += bytes;
    } else {
        for (uint32_t k = 0; k < CAJ_LEDGER_SLOTS; k++, s = (s + 1) & (CAJ_LEDGER_SLOTS - 1)) {
            if (caj_ledger[s].h == h) { bytes = caj_ledger[s].b; caj_ledger[s].h = 0; break; }
            if (caj_ledger[s].h == 0) break;
        }
        caj_ledger_total -= bytes;
    }
    fprintf(stderr, "[xpu-alloc] %c%llu kind=%d total=%llu  %s\n", alloc ? '+' : '-',
            (unsigned long long) bytes, kind, (unsigned long long) caj_ledger_total, site);
    pthread_mutex_unlock(&caj_ledger_mu);
}
static int64_t caj_buffer_alloc_raw(uint64_t byteCount, int32_t kind);

// CAJETA_XPU_POISON=1: every fresh device buffer is filled with 0xFF bytes
// (NaN as a float, -1 as an integer) before it is handed out, on every
// backend. A kernel that reads a buffer region nothing wrote then answers
// NaN deterministically, where a zero page or a recycled allocation had
// let it answer "whatever was there". CAJETA_XPU_POISON_MIN / _MAX bound
// the byte count that is poisoned (both inclusive), so a culprit buffer
// can be found by its size; CAJETA_XPU_POISON_LOG=1 prints each poisoned
// allocation. Found 2026-09-30: a cajeta-llm test turned red only when a
// trivial test had run before it, because a float buffer landed on a
// recycled chunk holding NaN-patterned bytes.
// Read on every allocation, not cached: a buffer allocation is not a hot
// path, and a test binary that runs many tests in one process sets and
// clears the variable around the one that asks.
static int caj_poison_on(void) {
    const char* e = getenv("CAJETA_XPU_POISON");
    return (e && *e && *e != '0') ? 1 : 0;
}
static int caj_poison_wants(uint64_t byteCount) {
    uint64_t lo = 0, hi = ~(uint64_t) 0;
    const char* a = getenv("CAJETA_XPU_POISON_MIN");
    const char* b = getenv("CAJETA_XPU_POISON_MAX");
    if (a && *a) lo = strtoull(a, NULL, 10);
    if (b && *b) hi = strtoull(b, NULL, 10);
    return byteCount >= lo && byteCount <= hi;
}
static void caj_poison_fill(int64_t h, uint64_t byteCount, int32_t kind) {
    if (!h || !caj_poison_wants(byteCount)) return;
    int done = 0;
    switch (cajeta_xpu_active_backend()) {
        case CAJ_XPU_CUDA:
            if (kind == CAJ_MEMKIND_PINNED) { memset((void*) (intptr_t) h, 0xFF, (size_t) byteCount); done = 1; }
            else if (g_xpu_cuda.cuMemsetD8) { done = g_xpu_cuda.cuMemsetD8((cajeta_cudeviceptr) h, 0xFF, (size_t) byteCount) == 0; }
            break;
        case CAJ_XPU_HIP:
            if (kind == CAJ_MEMKIND_PINNED) { memset((void*) (intptr_t) h, 0xFF, (size_t) byteCount); done = 1; }
            else if (g_xpu_hip.hipMemset) { done = g_xpu_hip.hipMemset((void*) (intptr_t) h, 0xFF, (size_t) byteCount) == 0; }
            break;
        case CAJ_XPU_CPU:
            memset((void*) (intptr_t) h, 0xFF, (size_t) byteCount); done = 1;
            break;
        default: break;
    }
    const char* lg = getenv("CAJETA_XPU_POISON_LOG");
    if (lg && *lg && *lg != '0') fprintf(stderr, "[xpu-poison] %s %llu bytes kind=%d handle=%llx\n",
                       done ? "filled" : "NOT filled", (unsigned long long) byteCount, kind,
                       (unsigned long long) h);
}
// Process-wide counts of device allocations and stream syncs, for tests that
// assert an op allocates nothing or syncs once (Device.deviceAllocationCount,
// Device.streamSyncCount). Monotonic.
static int64_t g_xpu_buffer_allocs;
static int64_t g_xpu_stream_syncs;
static int64_t g_xpu_transfers;
int64_t __cajeta_xpu_transfer_count(void) {
    return __atomic_load_n(&g_xpu_transfers, __ATOMIC_RELAXED);
}
int64_t __cajeta_xpu_buffer_alloc_count(void) {
    return __atomic_load_n(&g_xpu_buffer_allocs, __ATOMIC_RELAXED);
}
int64_t __cajeta_xpu_stream_sync_count(void) {
    return __atomic_load_n(&g_xpu_stream_syncs, __ATOMIC_RELAXED);
}

// --- Device block cache (cajeta-ml-gpu 28.2.2, 28.2.10) -----------------------
// A freed Device-kind block on hip, cuda or vulkan is kept here and handed to the
// next allocation of its size class (512 B steps below 1 MB, 2 MB steps above), so
// an op that returns a fresh tensor does not pay the driver's allocate and free
// (0.7 ms of a 0.75 ms elementwise op on gfx1151 hip; 2.5 ms for 64 MB on RADV).
// Every free is ordered after the stream that used the buffer synced (XPU-K02), so
// a cached block is idle when it is reused; on vulkan a block freed with a dispatch
// still recorded keeps its VkBuffer, so later dispatches follow it in queue order
// and a host access lands the batch first. On cpu it keeps only the mapped blocks,
// so a loop reuses one without faulting it in again and a burst of frees past the
// cap goes back to the OS. Pinned and unified kinds go to the backend.
// A block belongs to the backend that allocated it: only that backend is served
// it, and a trim returns it there, since one process can run several backends.
// CAJETA_XPU_ALLOC_CACHE=0 turns it off; CAJETA_XPU_ALLOC_CACHE_MB caps it
// (default 2048, 64 on cpu); a backend allocation that fails flushes the cache and retries.
static pthread_mutex_t g_xpu_bcache_lock = PTHREAD_MUTEX_INITIALIZER;
static int64_t g_xpu_buffer_raw_allocs;      // backend allocations (the misses)
static int g_xpu_bcache_mode = -1;           // -1 unread env, 0 off, 1 on
static int64_t g_xpu_bcache_limit = -2;      // bytes held at most; -1 none, -2 unread env
static int64_t g_xpu_bcache_bytes;           // bytes in the free list
struct caj_bcache_block { int64_t handle; uint64_t bytes; int backend; };
static struct caj_bcache_block* g_xpu_bcache_free;   // freed blocks, newest last
static int g_xpu_bcache_free_n, g_xpu_bcache_free_cap;
static struct caj_bcache_block* g_xpu_bcache_live;   // handles the cache owns -> class bytes
static size_t g_xpu_bcache_live_cap, g_xpu_bcache_live_used;   // used counts tombstones

static int caj_bcache_on(void) {
    if (g_xpu_bcache_mode < 0) {
        const char* e = getenv("CAJETA_XPU_ALLOC_CACHE");
        g_xpu_bcache_mode = (e && *e == '0') ? 0 : 1;
    }
    return g_xpu_bcache_mode;
}
static int64_t caj_bcache_limit(void) {
    if (g_xpu_bcache_limit == -2) {
        const char* e = getenv("CAJETA_XPU_ALLOC_CACHE_MB");
        long long dflt = cajeta_xpu_active_backend() == CAJ_XPU_CPU ? 64 : 2048;
        long long mb = (e && *e) ? strtoll(e, NULL, 10) : dflt;
        g_xpu_bcache_limit = mb < 0 ? -1 : mb * 1048576LL;
    }
    return g_xpu_bcache_limit;
}
static int caj_bcache_backend(void) {
    int be = cajeta_xpu_active_backend();
    return be == CAJ_XPU_HIP || be == CAJ_XPU_CUDA || be == CAJ_XPU_CPU || be == CAJ_XPU_VULKAN;
}
static int64_t caj_cpu_mmap_min(void);
// Every device-kind block on hip, cuda and vulkan; on cpu only the mapped ones (xpu-buffer-host-memory 2).
static int caj_bcache_wants(uint64_t bytes) {
    if (!caj_bcache_backend()) return 0;
    if (cajeta_xpu_active_backend() != CAJ_XPU_CPU) return 1;
    int64_t mm = caj_cpu_mmap_min();
    return mm > 0 && (int64_t) bytes >= mm;
}
static uint64_t caj_bcache_round(uint64_t bytes) {
    uint64_t step = bytes < 1048576u ? 512u : 2097152u;
    return (bytes + step - 1) / step * step;
}
static size_t caj_bcache_slot(int64_t h, size_t cap) {
    return (size_t) (((uint64_t) h * 0x9E3779B97F4A7C15ull) >> 17) & (cap - 1);
}
// The live table: open addressing on the handle, -1 a tombstone; grows at half full.
static void caj_bcache_live_insert(int64_t h, uint64_t bytes, int backend) {
    if ((g_xpu_bcache_live_used + 1) * 2 > g_xpu_bcache_live_cap) {
        size_t ncap = g_xpu_bcache_live_cap ? g_xpu_bcache_live_cap * 2 : 1024;
        struct caj_bcache_block* nt = (struct caj_bcache_block*) calloc(ncap, sizeof(*nt));
        if (!nt) return;
        size_t live = 0;
        for (size_t i = 0; i < g_xpu_bcache_live_cap; i++) {
            int64_t oh = g_xpu_bcache_live[i].handle;
            if (oh == 0 || oh == -1) continue;
            size_t j = caj_bcache_slot(oh, ncap);
            while (nt[j].handle) j = (j + 1) & (ncap - 1);
            nt[j] = g_xpu_bcache_live[i];
            live++;
        }
        free(g_xpu_bcache_live);
        g_xpu_bcache_live = nt; g_xpu_bcache_live_cap = ncap; g_xpu_bcache_live_used = live;
    }
    size_t j = caj_bcache_slot(h, g_xpu_bcache_live_cap);
    while (g_xpu_bcache_live[j].handle && g_xpu_bcache_live[j].handle != -1)
        j = (j + 1) & (g_xpu_bcache_live_cap - 1);
    g_xpu_bcache_live[j].handle = h;
    g_xpu_bcache_live[j].bytes = bytes;
    g_xpu_bcache_live[j].backend = backend;
    g_xpu_bcache_live_used++;
}
// Removes `backend`'s `h` from the live table; its class bytes, or 0 when the cache never owned it.
static uint64_t caj_bcache_live_take(int64_t h, int backend) {
    if (!g_xpu_bcache_live_cap) return 0;
    size_t j = caj_bcache_slot(h, g_xpu_bcache_live_cap);
    for (size_t n = 0; n < g_xpu_bcache_live_cap; n++, j = (j + 1) & (g_xpu_bcache_live_cap - 1)) {
        int64_t oh = g_xpu_bcache_live[j].handle;
        if (oh == 0) return 0;
        if (oh == h && g_xpu_bcache_live[j].backend == backend) {
            g_xpu_bcache_live[j].handle = -1;
            return g_xpu_bcache_live[j].bytes;
        }
    }
    return 0;
}
static void caj_buffer_free_raw(int64_t handle, int32_t kind);
static void caj_buffer_free_on(int backend, int64_t handle, int32_t kind);
static int64_t caj_bcache_take(uint64_t cls, int backend) {
    for (int i = g_xpu_bcache_free_n - 1; i >= 0; i--) {
        if (g_xpu_bcache_free[i].bytes != cls || g_xpu_bcache_free[i].backend != backend) continue;
        int64_t h = g_xpu_bcache_free[i].handle;
        g_xpu_bcache_free[i] = g_xpu_bcache_free[--g_xpu_bcache_free_n];
        g_xpu_bcache_bytes -= (int64_t) cls;
        return h;
    }
    return 0;
}
static int caj_bcache_put(int64_t h, uint64_t cls, int backend) {
    int64_t lim = caj_bcache_limit();
    if (lim >= 0 && g_xpu_bcache_bytes + (int64_t) cls > lim) return 0;
    if (g_xpu_bcache_free_n == g_xpu_bcache_free_cap) {
        int ncap = g_xpu_bcache_free_cap ? g_xpu_bcache_free_cap * 2 : 64;
        struct caj_bcache_block* nf = (struct caj_bcache_block*)
            realloc(g_xpu_bcache_free, (size_t) ncap * sizeof(*nf));
        if (!nf) return 0;
        g_xpu_bcache_free = nf; g_xpu_bcache_free_cap = ncap;
    }
    g_xpu_bcache_free[g_xpu_bcache_free_n].handle = h;
    g_xpu_bcache_free[g_xpu_bcache_free_n].bytes = cls;
    g_xpu_bcache_free[g_xpu_bcache_free_n].backend = backend;
    g_xpu_bcache_free_n++;
    g_xpu_bcache_bytes += (int64_t) cls;
    return 1;
}
// Returns the oldest cached blocks to the backend until at most `keep` bytes remain.
static void caj_bcache_trim_locked(int64_t keep) {
    int i = 0;
    while (i < g_xpu_bcache_free_n && g_xpu_bcache_bytes > keep) {
        caj_buffer_free_on(g_xpu_bcache_free[i].backend, g_xpu_bcache_free[i].handle, CAJ_MEMKIND_DEVICE);
        g_xpu_bcache_bytes -= (int64_t) g_xpu_bcache_free[i].bytes;
        i++;
    }
    if (i) {
        memmove(g_xpu_bcache_free, g_xpu_bcache_free + i,
                (size_t) (g_xpu_bcache_free_n - i) * sizeof(*g_xpu_bcache_free));
        g_xpu_bcache_free_n -= i;
    }
}
int64_t __cajeta_xpu_buffer_raw_alloc_count(void) {
    return __atomic_load_n(&g_xpu_buffer_raw_allocs, __ATOMIC_RELAXED);
}
int64_t __cajeta_xpu_buffer_cache_bytes(void) {
    pthread_mutex_lock(&g_xpu_bcache_lock);
    int64_t b = g_xpu_bcache_bytes;
    pthread_mutex_unlock(&g_xpu_bcache_lock);
    return b;
}
void __cajeta_xpu_buffer_cache_flush(void) {
    pthread_mutex_lock(&g_xpu_bcache_lock);
    caj_bcache_trim_locked(0);
    pthread_mutex_unlock(&g_xpu_bcache_lock);
}
// mode 1 on, 0 off (and flushed), -1 back to the environment's default.
void __cajeta_xpu_buffer_cache_set(int32_t mode) {
    pthread_mutex_lock(&g_xpu_bcache_lock);
    g_xpu_bcache_mode = mode < 0 ? -1 : (mode ? 1 : 0);
    if (!caj_bcache_on()) caj_bcache_trim_locked(0);
    pthread_mutex_unlock(&g_xpu_bcache_lock);
}
// bytes >= 0 caps the cache (trimming to it), -1 removes the cap, -2 restores the default.
void __cajeta_xpu_buffer_cache_set_limit(int64_t bytes) {
    pthread_mutex_lock(&g_xpu_bcache_lock);
    g_xpu_bcache_limit = bytes < -1 ? -2 : bytes;
    int64_t lim = caj_bcache_limit();
    if (lim >= 0) caj_bcache_trim_locked(lim);
    pthread_mutex_unlock(&g_xpu_bcache_lock);
}

int64_t __cajeta_xpu_buffer_alloc(void* self, uint64_t byteCount, int32_t kind) {
    (void) self;
    int64_t h = 0;
    if (byteCount && kind == CAJ_MEMKIND_DEVICE && caj_bcache_wants(byteCount) && caj_bcache_on()) {
        uint64_t cls = caj_bcache_round(byteCount);
        const int be = cajeta_xpu_active_backend();
        pthread_mutex_lock(&g_xpu_bcache_lock);
        h = caj_bcache_take(cls, be);
        if (!h) {
            h = caj_buffer_alloc_raw(cls, kind);
            if (!h && g_xpu_bcache_free_n) {
                caj_bcache_trim_locked(0);
                h = caj_buffer_alloc_raw(cls, kind);
            }
            if (h) __atomic_fetch_add(&g_xpu_buffer_raw_allocs, (int64_t) 1, __ATOMIC_RELAXED);
        }
        if (h) caj_bcache_live_insert(h, cls, be);
        pthread_mutex_unlock(&g_xpu_bcache_lock);
    } else {
        h = caj_buffer_alloc_raw(byteCount, kind);
        if (h) __atomic_fetch_add(&g_xpu_buffer_raw_allocs, (int64_t) 1, __ATOMIC_RELAXED);
    }
    if (h) __atomic_fetch_add(&g_xpu_buffer_allocs, (int64_t) 1, __ATOMIC_RELAXED);
    if (h && caj_poison_on()) caj_poison_fill(h, byteCount, kind);
    if (h && caj_alloc_trace_on()) caj_ledger_note(h, byteCount, kind, 1);
    if (h) caj_record_alloc(h, byteCount);
    return h;
}
#ifdef _WIN32
#include <malloc.h>   // _aligned_malloc
#endif
#if defined(__linux__)
#include <sys/mman.h>
#endif
// Transparent huge pages for cpu buffers of 2 MiB or more: 1 on (the default), 0 off (CAJETA_XPU_CPU_HUGEPAGES=0).
static int32_t g_cpu_hugepages = -1;
static int32_t caj_cpu_hugepages(void) {
    if (g_cpu_hugepages < 0) {
        const char* e = getenv("CAJETA_XPU_CPU_HUGEPAGES");
        g_cpu_hugepages = (e && e[0] == '0') ? 0 : 1;
    }
    return g_cpu_hugepages;
}
// cpu buffers of CAJETA_XPU_CPU_MMAP_MB or more (default 1; 0 off) are mapped on their own, so a free gives the
// pages back; smaller ones come from malloc. Either way a header just below the buffer says which.
static int64_t g_cpu_mmap_min = -1;
static int64_t caj_cpu_mmap_min(void) {
    if (g_cpu_mmap_min < 0) {
        const char* e = getenv("CAJETA_XPU_CPU_MMAP_MB");
        long long mb = (e && *e) ? strtoll(e, NULL, 10) : 1;
        g_cpu_mmap_min = mb <= 0 ? 0 : (int64_t) mb * 1048576LL;
    }
    return g_cpu_mmap_min;
}
/** Bytes at or above which a cpu buffer is mapped on its own; 0 maps none. Applies to buffers allocated after. */
void __cajeta_xpu_cpu_set_mmap_min(int64_t bytes) {
    g_cpu_mmap_min = bytes < 0 ? 0 : bytes;
}
#define CAJ_CPU_HDR_MALLOC 0x63616a6dull
#define CAJ_CPU_HDR_MMAP 0x63616a70ull
struct caj_cpu_hdr { uint64_t magic; uint64_t span; };
// cpu "device" memory on a 64-byte boundary, so a 512-bit load never splits a cache line; from 2 MiB on Linux its
// whole pages are advised for huge pages (a 2 MiB start for every slab measured slower, so only the advice).
static void* caj_cpu_buffer_alloc(size_t n) {
    if (n == 0) n = 1;
#ifdef _WIN32
    return _aligned_malloc(n, 64);
#else
    char* p = NULL;
#if defined(__linux__)
    int64_t mm = caj_cpu_mmap_min();
    if (mm > 0 && (int64_t) n >= mm) {
        size_t span = (n + 4096u + 4095u) & ~(size_t) 4095u;
        void* q = mmap(NULL, span, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (q == MAP_FAILED) return NULL;
        p = (char*) q + 4096;
        struct caj_cpu_hdr* h = (struct caj_cpu_hdr*) (p - sizeof(struct caj_cpu_hdr));
        h->magic = CAJ_CPU_HDR_MMAP;
        h->span = (uint64_t) span;
    } else
#endif
    {
        void* raw = NULL;
        if (posix_memalign(&raw, 64, n + 64) != 0) return NULL;
        p = (char*) raw + 64;
        struct caj_cpu_hdr* h = (struct caj_cpu_hdr*) (p - sizeof(struct caj_cpu_hdr));
        h->magic = CAJ_CPU_HDR_MALLOC;
        h->span = 0;
    }
#if defined(__linux__)
    if (n >= (size_t) 2097152 && caj_cpu_hugepages()) {
        uintptr_t lo = ((uintptr_t) p + 4095u) & ~(uintptr_t) 4095u;
        uintptr_t hi = ((uintptr_t) p + n) & ~(uintptr_t) 4095u;
        if (hi > lo) madvise((void*) lo, hi - lo, MADV_HUGEPAGE);
    }
#endif
    return p;
#endif
}
/** Huge pages for large cpu buffers on (1) or off (0); flushes the buffer cache so the next allocation follows. */
void __cajeta_xpu_cpu_set_hugepages(int32_t on) {
    g_cpu_hugepages = on ? 1 : 0;
    pthread_mutex_lock(&g_xpu_bcache_lock);
    caj_bcache_trim_locked(0);
    pthread_mutex_unlock(&g_xpu_bcache_lock);
}
static void caj_cpu_buffer_free(void* p) {
#ifdef _WIN32
    _aligned_free(p);
#else
    if (!p) return;
#if defined(__linux__)
    struct caj_cpu_hdr* h = (struct caj_cpu_hdr*) ((char*) p - sizeof(struct caj_cpu_hdr));
    if (h->magic == CAJ_CPU_HDR_MMAP) {
        munmap((char*) p - 4096, (size_t) h->span);
        return;
    }
#endif
    free((char*) p - 64);
#endif
}

static int64_t caj_buffer_alloc_raw(uint64_t byteCount, int32_t kind) {
    if (byteCount == 0) return 0;
    switch (cajeta_xpu_active_backend()) {
        case CAJ_XPU_CUDA: {
            cajeta_cudeviceptr p = 0;
            if (kind == CAJ_MEMKIND_UNIFIED && g_xpu_cuda.cuMemAllocManaged) {
                // CU_MEM_ATTACH_GLOBAL = 1
                if (g_xpu_cuda.cuMemAllocManaged(&p, (size_t) byteCount, 1) != 0) return 0;
                return (int64_t) p;
            }
            if (kind == CAJ_MEMKIND_PINNED && g_xpu_cuda.cuMemHostAlloc) {
                void* hp = NULL;
                // CU_MEMHOSTALLOC_DEVICEMAP = 2 → device-accessible
                if (g_xpu_cuda.cuMemHostAlloc(&hp, (size_t) byteCount, 2) != 0) return 0;
                return (int64_t) (intptr_t) hp;
            }
            if (g_xpu_cuda.cuMemAlloc(&p, (size_t) byteCount) != 0) return 0;
            return (int64_t) p;
        }
        case CAJ_XPU_HIP: {
            void* p = NULL;
            if (kind == CAJ_MEMKIND_UNIFIED && g_xpu_hip.hipMallocManaged) {
                // hipMemAttachGlobal = 1
                if (g_xpu_hip.hipMallocManaged(&p, (size_t) byteCount, 1) != 0) return 0;
                return (int64_t) (intptr_t) p;
            }
            if (kind == CAJ_MEMKIND_PINNED && g_xpu_hip.hipHostMalloc) {
                // hipHostMallocMapped = 0x2 → device-accessible
                if (g_xpu_hip.hipHostMalloc(&p, (size_t) byteCount, 0x2) != 0) return 0;
                return (int64_t) (intptr_t) p;
            }
            if (g_xpu_hip.hipMalloc(&p, (size_t) byteCount) != 0) return 0;
            return (int64_t) (intptr_t) p;
        }
        case CAJ_XPU_VULKAN:
            // Host-visible + coherent already; handle = buffer-table index.
            (void) kind;
            return cajeta_xpu_vk_alloc(byteCount);
        case CAJ_XPU_CPU: {
            // CPU "device" memory = host; every kind is host-accessible already.
            void* p = caj_cpu_buffer_alloc((size_t) byteCount);
            return (int64_t) (intptr_t) p;
        }
        default: return 0;   // none: diagnostic emitted
    }
}
// Direct host access to a host-accessible buffer (Pinned/Unified, CPU, Vulkan
// map): a plain memcpy. dir != 0 stores host[]->buffer, 0 loads back.
void __cajeta_xpu_buffer_host_copy(void* self, int64_t handle, void* host,
                                   uint64_t byteCount, int32_t dir, int32_t kind) {
    (void) self;
    if (!handle || !host || byteCount == 0) return;
    void* hostArr = (void*) ((char*) host + 8);   // skip cajeta array header
    void* hp = NULL;
    switch (cajeta_xpu_active_backend()) {
        case CAJ_XPU_CPU:
            hp = (void*) (intptr_t) handle;
            break;
        case CAJ_XPU_HIP:
        case CAJ_XPU_CUDA:
            // Unified/pinned handles are host-accessible; Device memory is not.
            if (kind == CAJ_MEMKIND_UNIFIED || kind == CAJ_MEMKIND_PINNED)
                hp = (void*) (intptr_t) handle;
            break;
        case CAJ_XPU_VULKAN:
            cajeta_xpu_vk_note_host_access(handle, dir != 0);   // order vs the open batch
            if (dir) {
                cajeta_xpu_vk_write(handle, hostArr, 0, byteCount);
                return;
            } else {
                // Reads through a write-combined mapping crawl: use staging.
                cajeta_xpu_vk_read(handle, hostArr, byteCount);
                return;
            }
            break;
        default:
            break;
    }
    if (!hp) return;   // not host-accessible (Device on a discrete GPU)
    if (dir) memcpy(hp, hostArr, (size_t) byteCount);
    else     memcpy(hostArr, hp, (size_t) byteCount);
}
// Async host<->device copies on a stream (0 = default), complete by that
// stream's next sync. CPU and the Vulkan coherent map copy synchronously.
void __cajeta_xpu_buffer_upload_async(void* self, int64_t handle, void* host,
                                      uint64_t byteCount, int64_t stream) {
    __atomic_fetch_add(&g_xpu_transfers, (int64_t) 1, __ATOMIC_RELAXED);
    (void) self;
    if (!handle || !host || byteCount == 0) return;
    const void* data = (const void*) ((const char*) host + 8);
    void* st = (void*) (intptr_t) stream;
    switch (cajeta_xpu_active_backend()) {
        case CAJ_XPU_CUDA:
            if (g_xpu_cuda.cuMemcpyHtoDAsync)
                g_xpu_cuda.cuMemcpyHtoDAsync((cajeta_cudeviceptr) handle, data,
                                             (size_t) byteCount, st);
            else
                g_xpu_cuda.cuMemcpyHtoD((cajeta_cudeviceptr) handle, data,
                                        (size_t) byteCount);
            return;
        case CAJ_XPU_HIP:
            if (g_xpu_hip.hipMemcpyHtoDAsync)
                g_xpu_hip.hipMemcpyHtoDAsync((void*) (intptr_t) handle, data,
                                             (size_t) byteCount, st);
            else
                g_xpu_hip.hipMemcpyHtoD((void*) (intptr_t) handle, data,
                                        (size_t) byteCount);
            return;
        case CAJ_XPU_VULKAN: {
            cajeta_xpu_vk_note_host_access(handle, 1);   // order vs the open batch
            cajeta_xpu_vk_write(handle, data, 0, byteCount);
            return;
        }
        case CAJ_XPU_CPU:
            memcpy((void*) (intptr_t) handle, data, (size_t) byteCount);
            return;
        default: return;
    }
}
void __cajeta_xpu_buffer_download_async(void* self, int64_t handle, void* host,
                                        uint64_t byteCount, int64_t stream) {
    __atomic_fetch_add(&g_xpu_transfers, (int64_t) 1, __ATOMIC_RELAXED);
    (void) self;
    if (!handle || !host || byteCount == 0) return;
    void* data = (void*) ((char*) host + 8);
    void* st = (void*) (intptr_t) stream;
    switch (cajeta_xpu_active_backend()) {
        case CAJ_XPU_CUDA:
            if (g_xpu_cuda.cuMemcpyDtoHAsync)
                g_xpu_cuda.cuMemcpyDtoHAsync(data, (cajeta_cudeviceptr) handle,
                                             (size_t) byteCount, st);
            else
                g_xpu_cuda.cuMemcpyDtoH(data, (cajeta_cudeviceptr) handle,
                                        (size_t) byteCount);
            return;
        case CAJ_XPU_HIP:
            if (g_xpu_hip.hipMemcpyDtoHAsync)
                g_xpu_hip.hipMemcpyDtoHAsync(data, (void*) (intptr_t) handle,
                                             (size_t) byteCount, st);
            else
                g_xpu_hip.hipMemcpyDtoH(data, (void*) (intptr_t) handle,
                                        (size_t) byteCount);
            return;
        case CAJ_XPU_VULKAN: {
            cajeta_xpu_vk_note_host_access(handle, 0);   // order vs the open batch
            cajeta_xpu_vk_read(handle, data, byteCount);
            return;
        }
        case CAJ_XPU_CPU:
            memcpy(data, (const void*) (intptr_t) handle, (size_t) byteCount);
            return;
        default: return;
    }
}
// Stream create/sync/destroy, here rather than above because they switch on the
// backend enum. Handle 0 = the default stream.
int64_t __cajeta_xpu_stream_create(void) {
    switch (cajeta_xpu_active_backend()) {
        case CAJ_XPU_CUDA: {
            void* s = NULL;
            if (g_xpu_cuda.cuStreamCreate &&
                g_xpu_cuda.cuStreamCreate(&s, 0) == 0)
                return (int64_t) (intptr_t) s;
            return 0;   // no driver entry → fall back to the default stream
        }
        case CAJ_XPU_HIP: {
            void* s = NULL;
            if (g_xpu_hip.hipStreamCreate &&
                g_xpu_hip.hipStreamCreate(&s) == 0)
                return (int64_t) (intptr_t) s;
            return 0;
        }
        default: return 0;   // CPU/Vulkan: synchronous; the default stream
    }
}
void __cajeta_xpu_stream_sync(void* self, int64_t handle) {
    (void) self;
    __atomic_fetch_add(&g_xpu_stream_syncs, (int64_t) 1, __ATOMIC_RELAXED);
    void* st = (void*) (intptr_t) handle;
    if (st) {
        switch (cajeta_xpu_active_backend()) {
            case CAJ_XPU_CUDA:
                if (g_xpu_cuda.cuStreamSynchronize) {
                    g_xpu_cuda.cuStreamSynchronize(st);
                    caj_cuda_bracket_drain();
                    return;
                }
                break;
            case CAJ_XPU_HIP:
                if (g_xpu_hip.hipStreamSynchronize) {
                    g_xpu_hip.hipStreamSynchronize(st);
                    caj_hip_bounds_poll();
                    return;
                }
                break;
            default: break;
        }
    }
    cajeta_xpu_sync_active();   // default stream (0) or no per-stream entry
}
void __cajeta_xpu_stream_destroy(void* self, int64_t handle) {
    (void) self;
    void* st = (void*) (intptr_t) handle;
    if (!st) return;   // the default stream is not destroyed
    switch (cajeta_xpu_active_backend()) {
        case CAJ_XPU_CUDA:
            if (g_xpu_cuda.cuStreamDestroy) g_xpu_cuda.cuStreamDestroy(st);
            return;
        case CAJ_XPU_HIP:
            if (g_xpu_hip.hipStreamDestroy) g_xpu_hip.hipStreamDestroy(st);
            return;
        default: return;
    }
}

// --- Event -----------------------------------------------------------------
// Cross-stream + host synchronisation: the handle IS the backend event object
// (0 = unavailable). Vulkan uses the always-signaled sentinel 1. The CPU
// backend's stream is synchronous, so its event is a HOST TIMESTAMP taken at
// record time: every launch before the record has completed, so the stamp is
// the stream's tail exactly, and two of them are an honest host-tier elapsed
// time (see __cajeta_xpu_event_elapsed_nanos and cajeta.xpu.KernelTimer).
typedef struct CajXpuCpuEvent {
    int64_t host_ns;
    int32_t recorded;
} CajXpuCpuEvent;

int64_t __cajeta_currentTimeNanos(void);

int64_t __cajeta_xpu_event_create(void) {
    switch (cajeta_xpu_active_backend()) {
        case CAJ_XPU_CUDA: {
            void* e = NULL;
            if (g_xpu_cuda.cuEventCreate &&
                g_xpu_cuda.cuEventCreate(&e, 0) == 0)
                return (int64_t) (intptr_t) e;
            return 0;
        }
        case CAJ_XPU_HIP: {
            void* e = NULL;
            if (g_xpu_hip.hipEventCreate &&
                g_xpu_hip.hipEventCreate(&e) == 0)
                return (int64_t) (intptr_t) e;
            return 0;
        }
        case CAJ_XPU_CPU: {
            CajXpuCpuEvent* e = (CajXpuCpuEvent*) calloc(1, sizeof *e);
            return e ? (int64_t) (intptr_t) e : 0;
        }
        case CAJ_XPU_VULKAN: return cajeta_xpu_vk_event_create();   // a VkEvent in the batch, or the sentinel 1
        default: return 1;
    }
}
void __cajeta_xpu_event_record(void* self, int64_t handle, int64_t streamHandle) {
    (void) self;
    void* e = (void*) (intptr_t) handle;
    void* st = (void*) (intptr_t) streamHandle;   // 0 = default stream
    switch (cajeta_xpu_active_backend()) {
        case CAJ_XPU_CUDA:
            if (e && g_xpu_cuda.cuEventRecord) g_xpu_cuda.cuEventRecord(e, st);
            return;
        case CAJ_XPU_HIP:
            if (e && g_xpu_hip.hipEventRecord) g_xpu_hip.hipEventRecord(e, st);
            return;
        case CAJ_XPU_VULKAN:
            cajeta_xpu_vk_event_record(handle);   // set in the batch; the sentinel lands it
            return;
        case CAJ_XPU_CPU:
            // Synchronous stream: the tail is now.
            if (e && handle != 1) {
                CajXpuCpuEvent* ce = (CajXpuCpuEvent*) e;
                ce->host_ns  = __cajeta_currentTimeNanos();
                ce->recorded = 1;
            }
            return;
        default: return;
    }
}
void __cajeta_xpu_event_wait(void* self, int64_t handle) {
    (void) self;
    void* e = (void*) (intptr_t) handle;
    switch (cajeta_xpu_active_backend()) {
        case CAJ_XPU_CUDA:
            if (e && g_xpu_cuda.cuEventSynchronize)
                g_xpu_cuda.cuEventSynchronize(e);
            return;
        case CAJ_XPU_HIP:
            if (e && g_xpu_hip.hipEventSynchronize)
                g_xpu_hip.hipEventSynchronize(e);
            return;
        case CAJ_XPU_VULKAN:
            cajeta_xpu_vk_event_wait(handle);
            return;
        default: return;   // CPU: work already done
    }
}
bool __cajeta_xpu_event_query(void* self, int64_t handle) {
    (void) self;
    void* e = (void*) (intptr_t) handle;
    switch (cajeta_xpu_active_backend()) {
        case CAJ_XPU_CUDA:
            if (e && g_xpu_cuda.cuEventQuery)
                return g_xpu_cuda.cuEventQuery(e) == 0;
            return true;
        case CAJ_XPU_HIP:
            if (e && g_xpu_hip.hipEventQuery)
                return g_xpu_hip.hipEventQuery(e) == 0;
            return true;
        case CAJ_XPU_VULKAN: return cajeta_xpu_vk_event_query(handle) != 0;
        default: return true;   // CPU: always complete
    }
}
void __cajeta_xpu_event_destroy(void* self, int64_t handle) {
    (void) self;
    void* e = (void*) (intptr_t) handle;
    if (!e) return;
    switch (cajeta_xpu_active_backend()) {
        case CAJ_XPU_CUDA:
            if (g_xpu_cuda.cuEventDestroy) g_xpu_cuda.cuEventDestroy(e);
            return;
        case CAJ_XPU_HIP:
            if (g_xpu_hip.hipEventDestroy) g_xpu_hip.hipEventDestroy(e);
            return;
        case CAJ_XPU_CPU:
            if (handle != 1) free(e);
            return;
        case CAJ_XPU_VULKAN:
            cajeta_xpu_vk_event_destroy(handle);
            return;
        default: return;
    }
}

// --- The event clock's scale -------------------------------------------------
// cuEventElapsedTime is the DEVICE's clock as the DRIVER converts it to
// milliseconds, and that conversion is not always right: on PHOENIX (WSL2,
// RTX 4090, driver 610.62) two events bracketing a 2.000 s host sleep with no
// kernel between them answer 2.091 s, a 4.56% scale error, steady across
// 0.2-2 s gaps (measured 2026-09-23 with libcuda directly, no cajeta in the
// path). A timer that reported that raw would put every kernel 4.56% slower
// than it ran, so the scale is measured ONCE against the host clock, from the
// slope between two sleep-bracketed pairs (which cancels the constant
// record-to-timestamp latency), and every elapsed time is divided by it. A
// scale within 0.5% of 1 is treated as exactly 1, so a correct driver is not
// perturbed by noise; a scale outside [0.5, 2] is not a clock anybody can
// correct, and the timer REFUSES rather than guess.
#include <math.h>
#include <time.h>

static pthread_mutex_t g_xpu_timer_lock = PTHREAD_MUTEX_INITIALIZER;
static double          g_xpu_timer_scale = 1.0;
static int             g_xpu_timer_scale_state = 0;   /* 0 untried, 1 ok, -1 refused */

static void cajeta_xpu_timer_sleep_ns(int64_t ns) {
    struct timespec ts;
    ts.tv_sec  = (time_t) (ns / 1000000000LL);
    ts.tv_nsec = (long)   (ns % 1000000000LL);
    while (nanosleep(&ts, &ts) != 0) { /* resume after a signal */ }
}

/* One sleep-bracketed pair on backend `be`: device ms and host ns for the
 * same interval, or 0 when the backend could not answer. */
static int cajeta_xpu_timer_pair(int be, int64_t gapNs, double* devMs, int64_t* hostNs) {
    int64_t sh = __cajeta_xpu_event_create();
    int64_t eh = __cajeta_xpu_event_create();
    void* s = (void*) (intptr_t) sh;
    void* e = (void*) (intptr_t) eh;
    int ok = 0;
    float ms = 0.0f;
    if (!s || !e) goto out;
    if (be == CAJ_XPU_CUDA) {
        if (g_xpu_cuda.cuEventRecord(s, NULL) != 0 || g_xpu_cuda.cuEventSynchronize(s) != 0) goto out;
        int64_t h0 = __cajeta_currentTimeNanos();
        cajeta_xpu_timer_sleep_ns(gapNs);
        int64_t h1 = __cajeta_currentTimeNanos();
        if (g_xpu_cuda.cuEventRecord(e, NULL) != 0 || g_xpu_cuda.cuEventSynchronize(e) != 0) goto out;
        if (g_xpu_cuda.cuEventElapsedTime(&ms, s, e) != 0) goto out;
        *hostNs = h1 - h0;
    } else if (be == CAJ_XPU_HIP) {
        if (g_xpu_hip.hipEventRecord(s, NULL) != 0 || g_xpu_hip.hipEventSynchronize(s) != 0) goto out;
        int64_t h0 = __cajeta_currentTimeNanos();
        cajeta_xpu_timer_sleep_ns(gapNs);
        int64_t h1 = __cajeta_currentTimeNanos();
        if (g_xpu_hip.hipEventRecord(e, NULL) != 0 || g_xpu_hip.hipEventSynchronize(e) != 0) goto out;
        if (g_xpu_hip.hipEventElapsedTime(&ms, s, e) != 0) goto out;
        *hostNs = h1 - h0;
    } else {
        goto out;
    }
    *devMs = (double) ms;
    ok = *hostNs > 0 && ms > 0.0f;
out:
    __cajeta_xpu_event_destroy(NULL, sh);
    __cajeta_xpu_event_destroy(NULL, eh);
    return ok;
}

/* One BUSY bracket on backend `be`: about 300 ms of device-to-device copies
 * between the two records, the host clock spanning the same submissions to
 * the synchronize. The host interval carries one record latency and one
 * wake-up, tens of microseconds over hundreds of milliseconds. Measured
 * 2026-09-24 (WSL2, 610.62): the idle sleep-slope method read 1.046 in one
 * process and 1.086 in the next, a 4% spread, larger than the effect it
 * corrects; busy brackets read 1.068 to 1.079 across runs, and the timer
 * is used around busy brackets. 0 when the backend could not answer. */
static int cajeta_xpu_timer_busy_pair(int be, double* devMs, int64_t* hostNs) {
    const size_t bytes = 32u << 20;
    int64_t sh = __cajeta_xpu_event_create();
    int64_t eh = __cajeta_xpu_event_create();
    void* s = (void*) (intptr_t) sh;
    void* e = (void*) (intptr_t) eh;
    int ok = 0;
    float ms = 0.0f;
    if (!s || !e) goto out;
    if (be == CAJ_XPU_CUDA) {
        cajeta_cudeviceptr a = 0, b = 0;
        if (!g_xpu_cuda.cuMemAlloc || !g_xpu_cuda.cuMemcpyDtoD || !g_xpu_cuda.cuMemFree) goto out;
        if (g_xpu_cuda.cuMemAlloc(&a, bytes) != 0) goto out;
        if (g_xpu_cuda.cuMemAlloc(&b, bytes) != 0) { g_xpu_cuda.cuMemFree(a); goto out; }
        // Size the loop from one timed copy, then run it.
        int64_t t0 = __cajeta_currentTimeNanos();
        g_xpu_cuda.cuMemcpyDtoD(b, a, bytes);
        g_xpu_cuda.cuCtxSynchronize();
        int64_t one = __cajeta_currentTimeNanos() - t0;
        if (one < 20000) one = 20000;
        int64_t reps = 300000000LL / one + 1;
        if (reps > 100000) reps = 100000;
        g_xpu_cuda.cuCtxSynchronize();
        int64_t h0 = __cajeta_currentTimeNanos();
        if (g_xpu_cuda.cuEventRecord(s, NULL) != 0) { g_xpu_cuda.cuMemFree(a); g_xpu_cuda.cuMemFree(b); goto out; }
        for (int64_t i = 0; i < reps; i++) g_xpu_cuda.cuMemcpyDtoD(b, a, bytes);
        if (g_xpu_cuda.cuEventRecord(e, NULL) != 0 || g_xpu_cuda.cuEventSynchronize(e) != 0) {
            g_xpu_cuda.cuMemFree(a); g_xpu_cuda.cuMemFree(b); goto out;
        }
        int64_t h1 = __cajeta_currentTimeNanos();
        g_xpu_cuda.cuMemFree(a);
        g_xpu_cuda.cuMemFree(b);
        if (g_xpu_cuda.cuEventElapsedTime(&ms, s, e) != 0) goto out;
        *hostNs = h1 - h0;
    } else if (be == CAJ_XPU_HIP) {
        void* a = NULL; void* b = NULL;
        if (!g_xpu_hip.hipMalloc || !g_xpu_hip.hipMemcpyDtoD || !g_xpu_hip.hipFree) goto out;
        if (g_xpu_hip.hipMalloc(&a, bytes) != 0) goto out;
        if (g_xpu_hip.hipMalloc(&b, bytes) != 0) { g_xpu_hip.hipFree(a); goto out; }
        int64_t t0 = __cajeta_currentTimeNanos();
        g_xpu_hip.hipMemcpyDtoD(b, a, bytes);
        g_xpu_hip.hipDeviceSynchronize();
        int64_t one = __cajeta_currentTimeNanos() - t0;
        if (one < 20000) one = 20000;
        int64_t reps = 300000000LL / one + 1;
        if (reps > 100000) reps = 100000;
        g_xpu_hip.hipDeviceSynchronize();
        int64_t h0 = __cajeta_currentTimeNanos();
        if (g_xpu_hip.hipEventRecord(s, NULL) != 0) { g_xpu_hip.hipFree(a); g_xpu_hip.hipFree(b); goto out; }
        for (int64_t i = 0; i < reps; i++) g_xpu_hip.hipMemcpyDtoD(b, a, bytes);
        if (g_xpu_hip.hipEventRecord(e, NULL) != 0 || g_xpu_hip.hipEventSynchronize(e) != 0) {
            g_xpu_hip.hipFree(a); g_xpu_hip.hipFree(b); goto out;
        }
        int64_t h1 = __cajeta_currentTimeNanos();
        g_xpu_hip.hipFree(a);
        g_xpu_hip.hipFree(b);
        if (g_xpu_hip.hipEventElapsedTime(&ms, s, e) != 0) goto out;
        *hostNs = h1 - h0;
    } else {
        goto out;
    }
    *devMs = (double) ms;
    ok = *hostNs > 0 && ms > 0.0f;
out:
    __cajeta_xpu_event_destroy(NULL, sh);
    __cajeta_xpu_event_destroy(NULL, eh);
    return ok;
}

/* Measures the scale once, on first use: a busy bracket of about 300 ms,
 * else (a backend that cannot copy) the older ~160 ms idle sleep slope. */
static void cajeta_xpu_timer_calibrate_locked(int be) {
    double slope = 0.0;
    double db = 0.0;
    int64_t hb = 0;
    if (cajeta_xpu_timer_busy_pair(be, &db, &hb)) {
        slope = (db * 1.0e6) / (double) hb;
    } else {
        double d1 = 0.0, d2 = 0.0;
        int64_t h1 = 0, h2 = 0;
        if (!cajeta_xpu_timer_pair(be, 30000000LL, &d1, &h1) ||
            !cajeta_xpu_timer_pair(be, 130000000LL, &d2, &h2) || h2 <= h1) {
            g_xpu_timer_scale_state = -1;
            return;
        }
        slope = ((d2 - d1) * 1.0e6) / (double) (h2 - h1);
    }
    if (!(slope >= 0.5 && slope <= 2.0)) {
        g_xpu_timer_scale_state = -1;
        return;
    }
    g_xpu_timer_scale = fabs(slope - 1.0) < 0.005 ? 1.0 : slope;
    g_xpu_timer_scale_state = 1;
}

/* 1 when the backend's event clock is usable (and its scale known), 0 when
 * the calibration refused it. CPU needs none. */
static int cajeta_xpu_timer_ready(int be) {
    if (be != CAJ_XPU_CUDA && be != CAJ_XPU_HIP) return be == CAJ_XPU_CPU;
    pthread_mutex_lock(&g_xpu_timer_lock);
    if (g_xpu_timer_scale_state == 0) cajeta_xpu_timer_calibrate_locked(be);
    int ok = g_xpu_timer_scale_state == 1;
    pthread_mutex_unlock(&g_xpu_timer_lock);
    return ok;
}

// The factor the backend's event clock runs fast by against the host clock
// (device ms x 1e6 / host ns): 1.0 for a correct driver and for the CPU's
// host-stamped events, 1.045 on PHOENIX's WSL2, 0.0 when there is no usable
// clock (Vulkan, or a calibration that refused). Every elapsed time below has
// already been divided by it; this is for the report that prints beside it.
double __cajeta_xpu_timer_clock_scale(void) {
    int be = cajeta_xpu_active_backend();
    if (be == CAJ_XPU_CPU) return 1.0;
    if (!cajeta_xpu_timer_ready(be)) return 0.0;
    return g_xpu_timer_scale;
}

// The backend's own elapsed time between two RECORDED events, in nanoseconds,
// waiting for `end` first, corrected by the event clock's measured scale. -1 whenever there is no number to stand behind: a
// null or never-recorded event (the drivers answer NOT_READY / INVALID_HANDLE
// and so do we), a backend with no clock behind its events (Vulkan's
// sentinel), or a driver error. cuEventElapsedTime / hipEventElapsedTime
// answer FLOAT MILLISECONDS at ~0.5 us resolution; the conversion is here so
// no caller can forget it.
int64_t __cajeta_xpu_event_elapsed_nanos(void* self, int64_t startHandle, int64_t endHandle) {
    (void) self;
    void* s = (void*) (intptr_t) startHandle;
    void* e = (void*) (intptr_t) endHandle;
    if (!s || !e) return -1;
    switch (cajeta_xpu_active_backend()) {
        case CAJ_XPU_CUDA: {
            float ms = 0.0f;
            if (!g_xpu_cuda.cuEventSynchronize || !g_xpu_cuda.cuEventElapsedTime) return -1;
            if (!cajeta_xpu_timer_ready(CAJ_XPU_CUDA)) return -1;
            if (g_xpu_cuda.cuEventSynchronize(e) != 0) return -1;
            if (g_xpu_cuda.cuEventElapsedTime(&ms, s, e) != 0) return -1;
            if (!(ms >= 0.0f)) return -1;
            return (int64_t) ((double) ms * 1.0e6 / g_xpu_timer_scale + 0.5);
        }
        case CAJ_XPU_HIP: {
            float ms = 0.0f;
            if (!g_xpu_hip.hipEventSynchronize || !g_xpu_hip.hipEventElapsedTime) return -1;
            if (!cajeta_xpu_timer_ready(CAJ_XPU_HIP)) return -1;
            if (g_xpu_hip.hipEventSynchronize(e) != 0) return -1;
            if (g_xpu_hip.hipEventElapsedTime(&ms, s, e) != 0) return -1;
            if (!(ms >= 0.0f)) return -1;
            return (int64_t) ((double) ms * 1.0e6 / g_xpu_timer_scale + 0.5);
        }
        case CAJ_XPU_CPU: {
            if (startHandle == 1 || endHandle == 1) return -1;
            const CajXpuCpuEvent* a = (const CajXpuCpuEvent*) s;
            const CajXpuCpuEvent* b = (const CajXpuCpuEvent*) e;
            if (!a->recorded || !b->recorded) return -1;
            int64_t d = b->host_ns - a->host_ns;
            return d >= 0 ? d : -1;
        }
        default: return -1;   // Vulkan: an always-signaled sentinel has no clock
    }
}

// What a number from __cajeta_xpu_event_elapsed_nanos MEANS on the active
// backend (cajeta.xpu.KernelTimer's TIER_ constants): 2 = the device measured
// it between its own events, 1 = the host clock across a synchronous stream,
// 0 = no number will be given. Asked before any timing so a harness can print
// the label beside the figure, or decline to print a figure at all.
int32_t __cajeta_xpu_timer_tier(void) {
    switch (cajeta_xpu_active_backend()) {
        case CAJ_XPU_CUDA:
            return (g_xpu_cuda.cuEventCreate && g_xpu_cuda.cuEventRecord &&
                    g_xpu_cuda.cuEventSynchronize && g_xpu_cuda.cuEventElapsedTime &&
                    cajeta_xpu_timer_ready(CAJ_XPU_CUDA)) ? 2 : 0;
        case CAJ_XPU_HIP:
            return (g_xpu_hip.hipEventCreate && g_xpu_hip.hipEventRecord &&
                    g_xpu_hip.hipEventSynchronize && g_xpu_hip.hipEventElapsedTime &&
                    cajeta_xpu_timer_ready(CAJ_XPU_HIP)) ? 2 : 0;
        case CAJ_XPU_CPU:  return 1;
        default:           return 0;
    }
}

// Stream.waitFor(event): a device-side wait so later launches on `stream` start
// only after `event` signals. Synchronous backends need none.
void __cajeta_xpu_stream_wait_for(void* self, int64_t streamHandle,
                                  int64_t eventHandle) {
    (void) self;
    void* st = (void*) (intptr_t) streamHandle;   // 0 = default stream
    void* e = (void*) (intptr_t) eventHandle;
    if (!e) return;
    switch (cajeta_xpu_active_backend()) {
        case CAJ_XPU_CUDA:
            if (g_xpu_cuda.cuStreamWaitEvent)
                g_xpu_cuda.cuStreamWaitEvent(st, e, 0);
            return;
        case CAJ_XPU_HIP:
            if (g_xpu_hip.hipStreamWaitEvent)
                g_xpu_hip.hipStreamWaitEvent(st, e, 0);
            return;
        default: return;
    }
}

// --- Fence -----------------------------------------------------------------
// Host-observable signal, backed by the same backend event object as Event:
// signal() records at the stream's tail; waitHost()/query() block/poll it.
int64_t __cajeta_xpu_fence_create(void) { return __cajeta_xpu_event_create(); }
void __cajeta_xpu_fence_signal(void* self, int64_t handle, int64_t streamHandle) {
    __cajeta_xpu_event_record(self, handle, streamHandle);
}
void __cajeta_xpu_fence_wait(void* self, int64_t handle) {
    __cajeta_xpu_event_wait(self, handle);
}
bool __cajeta_xpu_fence_query(void* self, int64_t handle) {
    return __cajeta_xpu_event_query(self, handle);
}
void __cajeta_xpu_fence_destroy(void* self, int64_t handle) {
    __cajeta_xpu_event_destroy(self, handle);
}
// Synchronous host->device copy of a cajeta array's bytes (header skipped).
// Host->device copy of `byteCount` bytes from a cajeta array's bytes, starting
// `hostByteOffset` into the array's elements.
void __cajeta_xpu_buffer_upload_from(void* self, int64_t handle, void* host,
                                     uint64_t hostByteOffset, uint64_t byteCount) {
    (void) self;
    if (!handle || !host || byteCount == 0) return;
    __atomic_fetch_add(&g_xpu_transfers, (int64_t) 1, __ATOMIC_RELAXED);
    const void* data = (const void*) ((const char*) host + 8 + hostByteOffset);
    switch (cajeta_xpu_active_backend()) {
        case CAJ_XPU_CUDA:
            g_xpu_cuda.cuMemcpyHtoD((cajeta_cudeviceptr) handle, data,
                                    (size_t) byteCount);
            return;
        case CAJ_XPU_HIP:
            g_xpu_hip.hipMemcpyHtoD((void*) (intptr_t) handle, data,
                                    (size_t) byteCount);
            return;
        case CAJ_XPU_VULKAN: {
            cajeta_xpu_vk_note_host_access(handle, 1);   // order vs the open batch
            cajeta_xpu_vk_write(handle, data, 0, byteCount);
            return;
        }
        case CAJ_XPU_CPU:
            memcpy((void*) (intptr_t) handle, data, (size_t) byteCount);
            return;
        default: return;
    }
}
void __cajeta_xpu_buffer_upload(void* self, int64_t handle, void* host,
                                uint64_t byteCount) {
    __cajeta_xpu_buffer_upload_from(self, handle, host, 0, byteCount);
}
// Synchronous device->host copy into a cajeta array's bytes.
void __cajeta_xpu_buffer_download_to(void* self, int64_t handle, void* host,
                                     uint64_t hostByteOffset, uint64_t byteCount) {
    (void) self;
    if (!handle || !host || byteCount == 0) return;
    __atomic_fetch_add(&g_xpu_transfers, (int64_t) 1, __ATOMIC_RELAXED);
    void* data = (void*) ((char*) host + 8 + hostByteOffset);
    switch (cajeta_xpu_active_backend()) {
        case CAJ_XPU_CUDA:
            g_xpu_cuda.cuMemcpyDtoH(data, (cajeta_cudeviceptr) handle,
                                    (size_t) byteCount);
            return;
        case CAJ_XPU_HIP:
            g_xpu_hip.hipMemcpyDtoH(data, (void*) (intptr_t) handle,
                                    (size_t) byteCount);
            return;
        case CAJ_XPU_VULKAN: {
            cajeta_xpu_vk_note_host_access(handle, 0);   // order vs the open batch
            cajeta_xpu_vk_read(handle, data, byteCount);
            return;
        }
        case CAJ_XPU_CPU:
            memcpy(data, (const void*) (intptr_t) handle, (size_t) byteCount);
            return;
        default: return;
    }
}
void __cajeta_xpu_buffer_download(void* self, int64_t handle, void* host,
                                  uint64_t byteCount) {
    __cajeta_xpu_buffer_download_to(self, handle, host, 0, byteCount);
}
// Free a buffer handle that was allocated with MemoryKind `kind`: a Device-kind
// block the cache owns goes back to the cache when it fits, else to the backend.
void __cajeta_xpu_buffer_free(void* self, int64_t handle, int32_t kind) {
    (void) self;
    if (!handle) return;
    if (caj_alloc_trace_on()) caj_ledger_note(handle, 0, kind, 0);
    caj_record_free(handle);
    if (kind == CAJ_MEMKIND_DEVICE && caj_bcache_backend()) {
        const int be = cajeta_xpu_active_backend();
        pthread_mutex_lock(&g_xpu_bcache_lock);
        uint64_t cls = caj_bcache_live_take(handle, be);
        int kept = cls && caj_bcache_on() && caj_bcache_put(handle, cls, be);
        pthread_mutex_unlock(&g_xpu_bcache_lock);
        if (kept) return;
    }
    caj_buffer_free_raw(handle, kind);
}
static void caj_buffer_free_raw(int64_t handle, int32_t kind) {
    caj_buffer_free_on(cajeta_xpu_active_backend(), handle, kind);
}
// Returns `handle` to `backend`'s allocator, whichever backend is active.
static void caj_buffer_free_on(int backend, int64_t handle, int32_t kind) {
    switch (backend) {
        case CAJ_XPU_CUDA:
            // Pinned frees with cuMemFreeHost; device + managed with cuMemFree.
            if (kind == CAJ_MEMKIND_PINNED && g_xpu_cuda.cuMemFreeHost)
                g_xpu_cuda.cuMemFreeHost((void*) (intptr_t) handle);
            else
                g_xpu_cuda.cuMemFree((cajeta_cudeviceptr) handle);
            return;
        case CAJ_XPU_HIP:
            // Pinned frees with hipHostFree; device + managed with hipFree.
            if (kind == CAJ_MEMKIND_PINNED && g_xpu_hip.hipHostFree)
                g_xpu_hip.hipHostFree((void*) (intptr_t) handle);
            else
                g_xpu_hip.hipFree((void*) (intptr_t) handle);
            return;
        case CAJ_XPU_VULKAN: (void) kind; cajeta_xpu_vk_free(handle); return;
        case CAJ_XPU_CPU:    (void) kind; caj_cpu_buffer_free((void*) (intptr_t) handle); return;
        default: return;
    }
}
// Buffer.slice: a sub-range base from a parent handle + byte offset. Pointer
// backends fold it in, Vulkan takes a view slot; the handle is non-owning.
int64_t __cajeta_xpu_buffer_slice(void* self, int64_t handle, uint64_t byteOffset) {
    (void) self;
    if (!handle) return 0;
    switch (cajeta_xpu_active_backend()) {
        case CAJ_XPU_CUDA:
        case CAJ_XPU_HIP:
        case CAJ_XPU_CPU:
            return handle + (int64_t) byteOffset;   // pointer + byte offset
        case CAJ_XPU_VULKAN:
            return cajeta_xpu_vk_slice(handle, byteOffset);
        default: return 0;
    }
}

// Release a slice view's backend record: a no-op on pointer backends, clears
// the borrowing view slot on Vulkan. Never called for an owning handle.
void __cajeta_xpu_buffer_slice_release(void* self, int64_t handle) {
    (void) self;
    if (!handle) return;
    if (cajeta_xpu_active_backend() == CAJ_XPU_VULKAN)
        cajeta_xpu_vk_view_release(handle);
}

// --- HIP texture helpers (Item 8 Stage C) -----------------------------------
