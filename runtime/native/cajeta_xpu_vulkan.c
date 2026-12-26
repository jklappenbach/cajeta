// === Cajeta runtime fragment — TEXTUALLY #included into cajeta_runtime.c
// Vulkan compute binding, dlopen'd (mirrors VulkanDriver.cpp in C): compiled in only
// when a Vulkan SDK header is present, and every function is resolved at runtime.
#if defined(__has_include)
#  if __has_include(<vulkan/vulkan.h>)
#    define CAJETA_RT_HAS_VULKAN 1
#  endif
#endif

// Per-binding resource kind; outside the CAJETA_RT_HAS_VULKAN guard so the stub links.
#define CAJ_VKB_BUFFER  0   // bindings[i] = buffer-table handle  -> STORAGE_BUFFER
#define CAJ_VKB_TEXTURE 1   // bindings[i] = texture-table handle -> SAMPLED_IMAGE
#define CAJ_VKB_SAMPLER 2   // bindings[i] = (int64) VkSampler    -> SAMPLER
#define CAJ_VKB_ACCEL   3   // bindings[i] = accel-table handle   -> ACCELERATION_STRUCTURE_KHR
#define CAJ_VKB_STORAGE_IMAGE 4 // bindings[i] = texture-table handle (storage) -> STORAGE_IMAGE
#define CAJ_VKB_BUFFER_ARRAY  5 // bindings[i] = ptr to [int64 count, int64 h0…] -> STORAGE_BUFFER array
// MUST equal the SPIR-V handlefrombinding `range` and the launch marshalling cap.
#define CAJ_VK_BINDLESS_MAX 16

// SPIR-V capabilities the device creation enables, as bits of cajeta_vk.caps;
// a module declaring one the device lacks is refused by name before the
// driver compiles it (RADV segfaults on such a module; benchmark-reference 14.3.7).
#define CAJ_VK_CAP_FLOAT16       (1u << 0)
#define CAJ_VK_CAP_INT8          (1u << 1)
#define CAJ_VK_CAP_INT16         (1u << 2)
#define CAJ_VK_CAP_INT64         (1u << 3)
#define CAJ_VK_CAP_STORAGE8      (1u << 4)
#define CAJ_VK_CAP_STORAGE16     (1u << 5)
#define CAJ_VK_CAP_COOPMAT       (1u << 6)
#define CAJ_VK_CAP_INT64_ATOMICS (1u << 7)
#define CAJ_VK_CAP_RAYQUERY      (1u << 8)
#define CAJ_VK_CAP_VMM           (1u << 9)
#define CAJ_VK_CAP_MIXEDDOT      (1u << 10)
// The 16x16x16 subgroup matrix configs the device lists (gpu-kernel-parity 14.2.6). The
// capability says a device has matrix units, not which shapes and types: the 4090's Vulkan
// lists int8 only at 16x16x32, and a native 16x16x16 int8 tile there wrote zeros.
#define CAJ_VK_CAP_COOP_F16F32   (1u << 11)   // f16 x f16 -> f32
#define CAJ_VK_CAP_COOP_S8       (1u << 12)   // s8 x s8 -> s32
#define CAJ_VK_CAP_COOP_BF16     (1u << 13)   // bf16 x bf16 -> f32
#define CAJ_VK_CAP_COOP_F16F16   (1u << 14)   // f16 x f16 -> f16
#define CAJ_VK_CAP_FLOAT64       (1u << 15)   // shaderFloat64, unless CAJETA_XPU_DENY names float64

// The first OpCapability in the module prologue of `w` that `have` lacks, or
// 0; *name gets the capability's name. Capabilities the runtime does not
// track pass, as does anything that is not a SPIR-V module.
// Whether CAJETA_XPU_DENY (a comma list) names `cap`: the device is treated as lacking it, so
// every kernel takes the rung it would take on a device without it.
int cajeta_xpu_denied(const char* cap) {
    const char* deny = getenv("CAJETA_XPU_DENY");
    if (!deny || !*deny) return 0;
    size_t n = strlen(cap);
    for (const char* p = deny; *p;) {
        const char* end = strchr(p, ',');
        size_t len = end ? (size_t) (end - p) : strlen(p);
        if (len == n && strncmp(p, cap, n) == 0) return 1;
        if (!end) break;
        p = end + 1;
    }
    return 0;
}

// The first 16x16 subgroup tile config in the module's types that `have` does not list, named,
// or NULL. Scans from word `start` (just past the capability prologue) to the first OpFunction:
// one pass collects the OpTypeCooperativeMatrixKHR declarations, a second resolves their
// component types (OpTypeInt, OpTypeFloat with SPV_KHR_bfloat16's encoding) and their scope,
// shape and use constants. A tile of another shape or scope is left to the driver.
static const char* cajeta_xpu_vk_spv_missing_coop_config(const uint32_t* w, size_t nwords,
                                                         size_t start, uint32_t have) {
    // ids: component, scope, rows, cols, use; resolved: kind (1 int8, 2 f16, 3 bf16, 4 f32)
    // and the four constant values + 1 (0 while unknown).
    struct { uint32_t id[5]; uint32_t kind; uint32_t val[4]; } t[32];
    size_t nt = 0, end = nwords;
    for (size_t i = start; i < nwords;) {
        uint32_t op = w[i] & 0xFFFFu, wc = w[i] >> 16;
        if (wc == 0 || i + wc > nwords) return NULL;
        if (op == 54) { end = i; break; }   // OpFunction: the types are over
        if (op == 4456 && wc == 7 && nt < 32) {
            for (int k = 0; k < 5; ++k) t[nt].id[k] = w[i + 2 + k];
            t[nt].kind = 0;
            for (int k = 0; k < 4; ++k) t[nt].val[k] = 0;
            ++nt;
        }
        i += wc;
    }
    if (nt == 0) return NULL;
    for (size_t i = start; i < end;) {
        uint32_t op = w[i] & 0xFFFFu, wc = w[i] >> 16;
        for (size_t j = 0; j < nt; ++j) {
            if (op == 21 && wc >= 3 && w[i + 1] == t[j].id[0])          // OpTypeInt
                t[j].kind = w[i + 2] == 8 ? 1 : 0;
            else if (op == 22 && wc >= 3 && w[i + 1] == t[j].id[0])     // OpTypeFloat
                t[j].kind = w[i + 2] == 32 ? 4 : w[i + 2] != 16 ? 0 : (wc >= 4 && w[i + 3] == 0) ? 3 : 2;
            else if (op == 43 && wc == 4)                                // OpConstant
                for (int k = 0; k < 4; ++k)
                    if (w[i + 2] == t[j].id[1 + k]) t[j].val[k] = w[i + 3] + 1;
        }
        i += wc;
    }
    int s8Op = 0, f16Op = 0, bf16Op = 0, f32Acc = 0, f16Acc = 0;
    for (size_t j = 0; j < nt; ++j) {
        if (t[j].val[0] != 3 + 1 || t[j].val[1] != 16 + 1 || t[j].val[2] != 16 + 1) continue;
        uint32_t use = t[j].val[3] ? t[j].val[3] - 1 : 99;
        if (use <= 1) {
            if (t[j].kind == 1) s8Op = 1;
            if (t[j].kind == 2) f16Op = 1;
            if (t[j].kind == 3) bf16Op = 1;
        } else if (use == 2) {
            if (t[j].kind == 4) f32Acc = 1;
            if (t[j].kind == 2) f16Acc = 1;
        }
    }
    if (s8Op && !(have & CAJ_VK_CAP_COOP_S8)) return "the 16x16x16 int8 matrix config";
    if (bf16Op && !(have & CAJ_VK_CAP_COOP_BF16)) return "the 16x16x16 bfloat16 matrix config";
    if (f16Op && f32Acc && !(have & CAJ_VK_CAP_COOP_F16F32))
        return "the 16x16x16 float16 matrix config with a float32 accumulator";
    if (f16Acc && !(have & CAJ_VK_CAP_COOP_F16F16))
        return "the 16x16x16 float16 matrix config with a float16 accumulator";
    return NULL;
}

uint32_t __cajeta_xpu_vk_spv_missing_capability(const uint32_t* w, size_t nwords,
                                                uint32_t have, const char** name) {
    static const struct { uint32_t cap; uint32_t bit; const char* name; } known[] = {
        { 9,    CAJ_VK_CAP_FLOAT16,       "Float16" },
        { 39,   CAJ_VK_CAP_INT8,          "Int8" },
        { 22,   CAJ_VK_CAP_INT16,         "Int16" },
        { 11,   CAJ_VK_CAP_INT64,         "Int64" },
        { 10,   CAJ_VK_CAP_FLOAT64,       "Float64" },
        { 4448, CAJ_VK_CAP_STORAGE8,      "StorageBuffer8BitAccess" },
        { 4449, CAJ_VK_CAP_STORAGE8,      "UniformAndStorageBuffer8BitAccess" },
        { 4433, CAJ_VK_CAP_STORAGE16,     "StorageBuffer16BitAccess" },
        { 4434, CAJ_VK_CAP_STORAGE16,     "UniformAndStorageBuffer16BitAccess" },
        { 6022, CAJ_VK_CAP_COOPMAT,       "CooperativeMatrixKHR" },
        { 6,    CAJ_VK_CAP_INT64_ATOMICS, "Int64Atomics" },
        { 4472, CAJ_VK_CAP_RAYQUERY,      "RayQueryKHR" },
        { 5345, CAJ_VK_CAP_VMM,           "VulkanMemoryModel" },
        { 6912, CAJ_VK_CAP_MIXEDDOT,      "DotProductFloat16AccFloat32VALVE" },
    };
    if (name) *name = NULL;
    if (!w || nwords < 6 || w[0] != 0x07230203u) return 0;
    size_t i = 5;
    int coop = 0;
    while (i < nwords) {
        uint32_t op = w[i] & 0xFFFFu;
        uint32_t wc = w[i] >> 16;
        if (wc == 0 || i + wc > nwords) return 0;
        if (op == 17 && wc == 2) {
            uint32_t cap = w[i + 1];
            if (cap == 6022) coop = 1;
            for (size_t k = 0; k < sizeof(known) / sizeof(known[0]); ++k) {
                if (known[k].cap == cap && !(have & known[k].bit)) {
                    if (name) *name = known[k].name;
                    return cap;
                }
            }
        } else if (op != 10 && op != 11) {
            break;    // past OpCapability / OpExtension / OpExtInstImport: the prologue is over
        }
        i += wc;
    }
    if (!coop) return 0;
    const char* cfg = cajeta_xpu_vk_spv_missing_coop_config(w, nwords, i, have);
    if (!cfg) return 0;
    if (name) *name = cfg;
    return 6022;
}

// The bindings a module's instructions reference: names, decorations, the entry point's interface and a
// variable's own declaration are not uses. A module the scan cannot read uses every binding.
uint64_t __cajeta_xpu_vk_spv_used_mask(const uint32_t* w, size_t nwords) {
    if (!w || nwords < 6 || w[0] != 0x07230203u) return ~0ull;
    const uint32_t bound = w[3];
    if (bound == 0 || bound > (1u << 22)) return ~0ull;
    uint32_t* bind = (uint32_t*) calloc(bound, sizeof(uint32_t));   // binding + 1
    if (!bind) return ~0ull;
    uint64_t mask = 0;
    int bad = 0;
    for (size_t i = 5; i < nwords;) {
        const uint32_t op = w[i] & 0xFFFFu, wc = w[i] >> 16;
        if (wc == 0 || i + wc > nwords) { bad = 1; break; }
        const uint32_t* a = &w[i];
        if (op == 71) {                                             // OpDecorate
            if (wc >= 4 && a[2] == 33 && a[1] < bound) {
                if (a[3] >= 64) bad = 1;
                bind[a[1]] = a[3] + 1;
            }
        } else if (op != 3 && op != 5 && op != 6 && op != 7 && op != 15 && op != 72) {
            // OpSource, OpName, OpMemberName, OpString, OpEntryPoint and OpMemberDecorate name an id without using it.
            for (uint32_t k = op == 59 ? 4 : 1; k < wc; ++k)
                if (a[k] < bound && bind[a[k]]) mask |= 1ull << ((bind[a[k]] - 1) & 63u);
        }
        i += wc;
    }
    free(bind);
    return bad ? ~0ull : mask;
}

#if defined(CAJETA_RT_HAS_VULKAN)
#include <vulkan/vulkan.h>

// VK_VALVE_shader_mixed_float_dot_product, declared here for headers that predate it.
typedef struct CajVkMixedDotFeatures {
    VkStructureType sType;
    void* pNext;
    VkBool32 float16AccFloat32;
    VkBool32 float16AccFloat16;
    VkBool32 bfloat16Acc;
    VkBool32 float8AccFloat32;
} CajVkMixedDotFeatures;
#define CAJ_VK_STYPE_MIXED_DOT ((VkStructureType) 1000673000)
#define CAJ_VK_MIXED_DOT_EXT "VK_VALVE_shader_mixed_float_dot_product"

struct cajeta_vk {
    int loaded;                  // 0 untried, 1 ready, -1 unavailable
    void* lib;
    PFN_vkGetInstanceProcAddr getInstanceProcAddr;
    PFN_vkGetDeviceProcAddr getDeviceProcAddr;
    VkInstance instance;
    VkPhysicalDevice phys;
    VkDevice device;
    VkQueue queue;
    uint32_t queueFamily;
    // A queue for staged reads, so a read need not wait behind later work; NULL when none.
    VkQueue readQueue;
    uint32_t readFamily;
    VkCommandPool readPool;
    // Both families, for CONCURRENT buffers when the read queue is in another family.
    uint32_t sharedFamilies[2];
    VkCommandPool cmdPool;
    VkPhysicalDeviceMemoryProperties memProps;
    // VK_EXT_memory_budget: the per-heap budget and usage behind freeMemoryBytes.
    PFN_vkGetPhysicalDeviceMemoryProperties2 getMemProps2;
    int hasMemBudget;
    PFN_vkCreateInstance vkCreateInstance;
    PFN_vkDestroyInstance vkDestroyInstance;
    PFN_vkEnumeratePhysicalDevices vkEnumeratePhysicalDevices;
    PFN_vkGetPhysicalDeviceQueueFamilyProperties vkGetPhysicalDeviceQueueFamilyProperties;
    PFN_vkGetPhysicalDeviceMemoryProperties vkGetPhysicalDeviceMemoryProperties;
    PFN_vkCreateDevice vkCreateDevice;
    PFN_vkDestroyDevice vkDestroyDevice;
    PFN_vkGetDeviceQueue vkGetDeviceQueue;
    PFN_vkCreateBuffer vkCreateBuffer;
    PFN_vkDestroyBuffer vkDestroyBuffer;
    PFN_vkGetBufferMemoryRequirements vkGetBufferMemoryRequirements;
    PFN_vkAllocateMemory vkAllocateMemory;
    PFN_vkFreeMemory vkFreeMemory;
    PFN_vkBindBufferMemory vkBindBufferMemory;
    PFN_vkMapMemory vkMapMemory;
    PFN_vkUnmapMemory vkUnmapMemory;
    // Image + sampler path (Item 8 Stage B: Texture2D / Sampler).
    PFN_vkCreateImage vkCreateImage;
    PFN_vkDestroyImage vkDestroyImage;
    PFN_vkGetImageMemoryRequirements vkGetImageMemoryRequirements;
    PFN_vkBindImageMemory vkBindImageMemory;
    PFN_vkCreateImageView vkCreateImageView;
    PFN_vkDestroyImageView vkDestroyImageView;
    PFN_vkCreateSampler vkCreateSampler;
    PFN_vkDestroySampler vkDestroySampler;
    PFN_vkCmdCopyBufferToImage vkCmdCopyBufferToImage;
    PFN_vkCmdCopyImageToBuffer vkCmdCopyImageToBuffer;
    PFN_vkCmdCopyBuffer vkCmdCopyBuffer;
    PFN_vkCmdPipelineBarrier vkCmdPipelineBarrier;
    PFN_vkCreateShaderModule vkCreateShaderModule;
    PFN_vkDestroyShaderModule vkDestroyShaderModule;
    PFN_vkCreateDescriptorSetLayout vkCreateDescriptorSetLayout;
    PFN_vkDestroyDescriptorSetLayout vkDestroyDescriptorSetLayout;
    PFN_vkCreatePipelineLayout vkCreatePipelineLayout;
    PFN_vkDestroyPipelineLayout vkDestroyPipelineLayout;
    PFN_vkCreateComputePipelines vkCreateComputePipelines;
    PFN_vkDestroyPipeline vkDestroyPipeline;
    PFN_vkCreateDescriptorPool vkCreateDescriptorPool;
    PFN_vkDestroyDescriptorPool vkDestroyDescriptorPool;
    PFN_vkAllocateDescriptorSets vkAllocateDescriptorSets;
    PFN_vkUpdateDescriptorSets vkUpdateDescriptorSets;
    PFN_vkCreateCommandPool vkCreateCommandPool;
    PFN_vkDestroyCommandPool vkDestroyCommandPool;
    PFN_vkAllocateCommandBuffers vkAllocateCommandBuffers;
    PFN_vkFreeCommandBuffers vkFreeCommandBuffers;
    PFN_vkBeginCommandBuffer vkBeginCommandBuffer;
    PFN_vkEndCommandBuffer vkEndCommandBuffer;
    PFN_vkCmdBindPipeline vkCmdBindPipeline;
    PFN_vkCmdBindDescriptorSets vkCmdBindDescriptorSets;
    PFN_vkCmdDispatch vkCmdDispatch;
    PFN_vkQueueSubmit vkQueueSubmit;
    PFN_vkQueueWaitIdle vkQueueWaitIdle;
    // Kernels are authored wave32; RADV's gfx11 wave64 default HANGS the device.
    int subgroupCtl;                 // feature enabled + 32 within [min,max]
    int sizeCtlFeature;              // subgroupSizeControl, whatever the range
    int fullSubgroupsFeature;        // computeFullSubgroups (enabled when supported)
    uint32_t minSubgroupSize;
    uint32_t maxSubgroupSize;
    uint32_t defaultSubgroupSize;    // 0 when the device did not say
    uint64_t minStorageOffsetAlign;  // limits.minStorageBufferOffsetAlignment, 0 unknown
    // Deferred batch submission (v2 launch path).
    PFN_vkCreateFence vkCreateFence;
    PFN_vkWaitForFences vkWaitForFences;
    PFN_vkResetFences vkResetFences;
    PFN_vkGetFenceStatus vkGetFenceStatus;
    PFN_vkResetDescriptorPool vkResetDescriptorPool;
    PFN_vkResetCommandBuffer vkResetCommandBuffer;
    // Ray query: extensions resolved and enabled only where supported, else 0.
    int rayQuery;                // 1 if AS/ray-query is usable on this device
    int atomicInt64;             // 1 if shaderBufferInt64Atomics is enabled
    uint32_t coopCfg;            // CAJ_VK_COOP_*: 16x16x16 subgroup matrix configs the driver lists
    uint32_t laneMap;            // the lane-map probe's mask, SpecId 1000 of every pipeline
    int laneMapDone;             // 1 once the probe ran (or the device has no cooperative matrix)
    int float64;                 // shaderFloat64
    int float16Arith;            // shaderFloat16
    int intDot4x8;               // a 4x8-bit packed signed dot product the device accelerates
    uint32_t caps;               // CAJ_VK_CAP_* bits enabled at vkCreateDevice
    int validationErrors;        // errors the validation layer reported so far
    int validationFatal;         // of those, the spirv-val ones (RADV crashes compiling such a module)
    char validationMsg[600];     // the last fatal one, for the refusal line
    PFN_vkGetBufferDeviceAddress vkGetBufferDeviceAddress;
    PFN_vkGetAccelerationStructureBuildSizesKHR vkGetAccelerationStructureBuildSizesKHR;
    PFN_vkCreateAccelerationStructureKHR vkCreateAccelerationStructureKHR;
    PFN_vkDestroyAccelerationStructureKHR vkDestroyAccelerationStructureKHR;
    PFN_vkCmdBuildAccelerationStructuresKHR vkCmdBuildAccelerationStructuresKHR;
    PFN_vkGetAccelerationStructureDeviceAddressKHR vkGetAccelerationStructureDeviceAddressKHR;
    // BVH build scratch addresses must be rounded up to this (VUID-...-03710).
    VkDeviceSize scratchAlign;
    // Timestamp-query timing.
    uint32_t tsValidBits;        // the selected family's timestampValidBits
    float    tsPeriod;           // limits.timestampPeriod, ns per tick
    int      tsTimingOk;         // family can time (picker's verdict)
    int      hasHostQueryReset;  // core-1.2 feature enabled on the device
    int      hasSync2;           // core-1.3 feature enabled on the device
    int      hasCalibratedTs;    // calibrated-timestamps ext enabled
    PFN_vkCreateQueryPool vkCreateQueryPool;
    PFN_vkDestroyQueryPool vkDestroyQueryPool;
    PFN_vkCmdResetQueryPool vkCmdResetQueryPool;
    PFN_vkCmdWriteTimestamp vkCmdWriteTimestamp;
    PFN_vkCreateEvent vkCreateEvent;        // events inside the batch (Unit 4)
    PFN_vkDestroyEvent vkDestroyEvent;
    PFN_vkCmdSetEvent vkCmdSetEvent;
    PFN_vkResetEvent vkResetEvent;
    PFN_vkGetEventStatus vkGetEventStatus;
    PFN_vkGetQueryPoolResults vkGetQueryPoolResults;
#if defined(VK_VERSION_1_2)
    PFN_vkResetQueryPool vkResetQueryPool;   // host reset (core 1.2 / EXT alias)
#endif
#if defined(VK_EXT_calibrated_timestamps)
    PFN_vkGetCalibratedTimestampsEXT vkGetCalibratedTimestamps;   // KHR is ABI-identical
#endif
    VkQueryPool profPool;        // 2 queries; the dispatch path is serialized
    int      profPoolReady;      // 0 not yet, 1 ready, -1 refused
    int64_t  lastCalibrateNs;    // §6.6 refresh bookkeeping
    int      calPaired;          // 1 = DEVICE+CLOCK_MONOTONIC in one driver
                                 // read; 0 = DEVICE only, our own bracket
    // Which ICD won, and why none did.
    uint32_t driverId;
    int32_t  initStatus;
    char     driverName[VK_MAX_DRIVER_NAME_SIZE];
    char     driverInfo[VK_MAX_DRIVER_INFO_SIZE];
};
static struct cajeta_vk g_xpu_vk;

// Serializes VkQueue submits, VkCommandPool use and every table access (all need
// external host sync, from several OS threads). RECURSIVE: the launch path re-locks.
#if defined(__APPLE__) || defined(_WIN32)
#  define CAJETA_MUTEX_RECURSIVE PTHREAD_MUTEX_RECURSIVE
#else
#  define CAJETA_MUTEX_RECURSIVE PTHREAD_MUTEX_RECURSIVE_NP
#endif
static pthread_mutex_t g_xpu_vk_submit_mu;

struct cajeta_vk_buf {
    VkBuffer buffer;
    VkDeviceMemory memory;
    void* mapped;
    VkDeviceSize size;
    int live;
    // Sub-buffer view (Buffer.slice): borrows the parent's buffer/memory, which
    // free() must NOT destroy, and carries the descriptor's byte offset.
    int is_view;
    VkDeviceSize view_offset;
    // A write-combined (non-cached) mapping reads at ~100 MB/s, so downloads from
    // one are GPU-copied into cached staging.
    int host_cached;
};
// A leak backstop, not a budget: per-launch temporaries churn thousands in flight.
#define CAJETA_VK_MAX_BUFFERS 65536
static struct cajeta_vk_buf g_vk_bufs[CAJETA_VK_MAX_BUFFERS];
static int g_vk_buf_count;
// Dead slots as a stack, so taking one never scans the table.
static int g_vk_buf_dead[CAJETA_VK_MAX_BUFFERS];
static int g_vk_buf_ndead;
static uint64_t g_vk_stat_probe;   // buffer-table entries examined for a free slot

// How many buffer-table entries this process has examined looking for a free slot.
int64_t __cajeta_xpu_vk_slot_probes(void) { return (int64_t) g_vk_stat_probe; }
static int caj_vk_find_dead_slot(void) {
    while (g_vk_buf_ndead > 0) {
        int i = g_vk_buf_dead[--g_vk_buf_ndead];
        g_vk_stat_probe++;
        if (i < g_vk_buf_count && !g_vk_bufs[i].live) return i;
    }
    return -1;
}
static void caj_vk_slot_died(int i) {
    if (g_vk_buf_ndead < CAJETA_VK_MAX_BUFFERS) g_vk_buf_dead[g_vk_buf_ndead++] = i;
}

static int cajeta_xpu_vk_find_memory_type(uint32_t typeBits,
                                          VkMemoryPropertyFlags want) {
    for (uint32_t i = 0; i < g_xpu_vk.memProps.memoryTypeCount; ++i) {
        if ((typeBits & (1u << i)) &&
            (g_xpu_vk.memProps.memoryTypes[i].propertyFlags & want) == want)
            return (int) i;
    }
    return -1;
}

// Caller holds g_xpu_cuda_lock. Bring up instance/device/queue/cmdpool.
#if defined(VK_EXT_debug_utils)
// Records a validation-layer error (count and text) for the pipeline build to read.
static VKAPI_ATTR VkBool32 VKAPI_CALL caj_vk_debug_cb(
        VkDebugUtilsMessageSeverityFlagBitsEXT severity,
        VkDebugUtilsMessageTypeFlagsEXT types,
        const VkDebugUtilsMessengerCallbackDataEXT* data, void* user) {
    (void) types; (void) user;
    if ((severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) && data && data->pMessage) {
        g_xpu_vk.validationErrors++;
        // A module spirv-val rejects is the kind RADV segfaults on; a feature or
        // extension the module declares and the device did not enable runs on
        // RADV (bf16 on gfx1151 is one), so it is reported, not refused, unless
        // CAJETA_XPU_VK_STRICT=1 asks for every validation error to refuse.
        if (strstr(data->pMessage, "spirv-val") || getenv("CAJETA_XPU_VK_STRICT")) {
            g_xpu_vk.validationFatal++;
            strncpy(g_xpu_vk.validationMsg, data->pMessage, sizeof(g_xpu_vk.validationMsg) - 1);
            g_xpu_vk.validationMsg[sizeof(g_xpu_vk.validationMsg) - 1] = 0;
        }
    }
    return VK_FALSE;
}
#endif

// The family for staged reads: a second queue of `pick`, else another compute family,
// else UINT32_MAX.
static uint32_t caj_vk_pick_read_family(const VkQueueFamilyProperties* qp, uint32_t n,
                                        uint32_t pick) {
    if (qp[pick].queueCount >= 2) return pick;
    for (uint32_t i = 0; i < n; ++i)
        if (i != pick && (qp[i].queueFlags & VK_QUEUE_COMPUTE_BIT) && qp[i].queueCount >= 1)
            return i;
    return UINT32_MAX;
}

// Buffers are CONCURRENT across the main and read families when those differ.
static void caj_vk_buffer_sharing(VkBufferCreateInfo* bci) {
    const int other = g_xpu_vk.readQueue && g_xpu_vk.readFamily != g_xpu_vk.queueFamily;
    bci->sharingMode = other ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE;
    bci->queueFamilyIndexCount = other ? 2 : 0;
    bci->pQueueFamilyIndices = other ? g_xpu_vk.sharedFamilies : NULL;
}

static void caj_vk_lane_map_ready(void);

static void cajeta_xpu_vk_resolve_rungs_locked(void);

static int cajeta_xpu_vulkan_init_locked(void) {
    if (g_xpu_vk.loaded == 1) return 1;
    if (g_xpu_vk.loaded == -1) return 0;
    g_xpu_vk.loaded = -1;
    g_xpu_vk.initStatus = VK_ERROR_INITIALIZATION_FAILED;

    // One-time init of the recursive submit/table mutex (the tri-state gates it).
    {
        pthread_mutexattr_t attr;
        pthread_mutexattr_init(&attr);
        pthread_mutexattr_settype(&attr, CAJETA_MUTEX_RECURSIVE);
        pthread_mutex_init(&g_xpu_vk_submit_mu, &attr);
        pthread_mutexattr_destroy(&attr);
    }

#if defined(CAJETA_RT_VULKAN_STATIC)
    // iOS/tvOS: MoltenVK is linked statically — no loader, no ICD manifest.
    g_xpu_vk.lib = (void*) &vkGetInstanceProcAddr;
    g_xpu_vk.getInstanceProcAddr = &vkGetInstanceProcAddr;
#else
#if defined(__APPLE__)
    // macOS has no native Vulkan ICD — load MoltenVK (Vulkan->Metal).
    const char* libnames[] = {"libvulkan.1.dylib", "libvulkan.dylib",
                              "libMoltenVK.dylib"};
#elif defined(_WIN32)
    const char* libnames[] = {"vulkan-1.dll"};
#else
    const char* libnames[] = {"libvulkan.so.1", "libvulkan.so"};
#endif
    const int nlibs = (int) (sizeof(libnames) / sizeof(libnames[0]));
    for (int i = 0; i < nlibs && !g_xpu_vk.lib; ++i)
        g_xpu_vk.lib = cajeta_xpu_libopen(libnames[i]);
    if (!g_xpu_vk.lib) {
        g_xpu_vk.initStatus = __cajeta_xpu_vk_classify_init(0, 0);
        return 0;
    }
    g_xpu_vk.getInstanceProcAddr =
        (PFN_vkGetInstanceProcAddr) cajeta_xpu_libsym(g_xpu_vk.lib, "vkGetInstanceProcAddr");
    if (!g_xpu_vk.getInstanceProcAddr) {
        g_xpu_vk.initStatus = __cajeta_xpu_vk_classify_init(0, 0);
        return 0;
    }
#endif  // CAJETA_RT_VULKAN_STATIC

    g_xpu_vk.vkCreateInstance = (PFN_vkCreateInstance)
        g_xpu_vk.getInstanceProcAddr(VK_NULL_HANDLE, "vkCreateInstance");
    if (!g_xpu_vk.vkCreateInstance) return 0;
    g_xpu_vk.validationErrors = 0;
    g_xpu_vk.validationFatal = 0;
    g_xpu_vk.validationMsg[0] = 0;

    VkApplicationInfo app;
    memset(&app, 0, sizeof(app));
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "cajeta-xpu";
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ici;
    memset(&ici, 0, sizeof(ici));
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &app;
    const char* instExts[2];
    uint32_t nInstExts = 0;
    int haveDebugUtils = 0;
    PFN_vkEnumerateInstanceExtensionProperties enumInstExt =
        (PFN_vkEnumerateInstanceExtensionProperties)
        g_xpu_vk.getInstanceProcAddr(VK_NULL_HANDLE,
                                     "vkEnumerateInstanceExtensionProperties");
    if (enumInstExt) {
        uint32_t n = 0;
        enumInstExt(NULL, &n, NULL);
        if (n > 0 && n <= 512) {
            VkExtensionProperties* e = (VkExtensionProperties*)
                malloc(n * sizeof(VkExtensionProperties));
            if (e) {
                enumInstExt(NULL, &n, e);
                for (uint32_t i = 0; i < n; ++i) {
#if defined(VK_KHR_portability_enumeration)
                    if (strcmp(e[i].extensionName,
                               VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME) == 0) {
                        instExts[nInstExts++] = VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME;
                        ici.flags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
                    }
#endif
#if defined(VK_EXT_debug_utils)
                    // The validation layer's errors reach caj_vk_debug_cb, so an
                    // invalid module is refused with its VUID instead of compiled.
                    if (strcmp(e[i].extensionName, VK_EXT_DEBUG_UTILS_EXTENSION_NAME) == 0) {
                        instExts[nInstExts++] = VK_EXT_DEBUG_UTILS_EXTENSION_NAME;
                        haveDebugUtils = 1;
                    }
#endif
                }
                free(e);
            }
        }
    }
    ici.enabledExtensionCount = nInstExts;
    ici.ppEnabledExtensionNames = nInstExts ? instExts : NULL;
    if (g_xpu_vk.vkCreateInstance(&ici, NULL, &g_xpu_vk.instance) != VK_SUCCESS)
        return 0;
#if defined(VK_EXT_debug_utils)
    if (haveDebugUtils) {
        PFN_vkCreateDebugUtilsMessengerEXT mk = (PFN_vkCreateDebugUtilsMessengerEXT)
            g_xpu_vk.getInstanceProcAddr(g_xpu_vk.instance, "vkCreateDebugUtilsMessengerEXT");
        if (mk) {
            VkDebugUtilsMessengerCreateInfoEXT mci;
            memset(&mci, 0, sizeof(mci));
            mci.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
            mci.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
            mci.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT;
            mci.pfnUserCallback = caj_vk_debug_cb;
            VkDebugUtilsMessengerEXT messenger = VK_NULL_HANDLE;
            mk(g_xpu_vk.instance, &mci, NULL, &messenger);
        }
    }
#endif

    #define CAJ_VKI(nm) g_xpu_vk.nm = (PFN_##nm)                               \
        g_xpu_vk.getInstanceProcAddr(g_xpu_vk.instance, #nm)
    CAJ_VKI(vkDestroyInstance);
    CAJ_VKI(vkEnumeratePhysicalDevices);
    CAJ_VKI(vkGetPhysicalDeviceQueueFamilyProperties);
    CAJ_VKI(vkGetPhysicalDeviceMemoryProperties);
    CAJ_VKI(vkCreateDevice);
    CAJ_VKI(vkDestroyDevice);
    PFN_vkEnumerateDeviceExtensionProperties enumDevExt =
        (PFN_vkEnumerateDeviceExtensionProperties) g_xpu_vk.getInstanceProcAddr(
            g_xpu_vk.instance, "vkEnumerateDeviceExtensionProperties");
    PFN_vkGetPhysicalDeviceFeatures2 getFeatures2 =
        (PFN_vkGetPhysicalDeviceFeatures2) g_xpu_vk.getInstanceProcAddr(
            g_xpu_vk.instance, "vkGetPhysicalDeviceFeatures2");
    PFN_vkGetPhysicalDeviceProperties2 getProps2 =
        (PFN_vkGetPhysicalDeviceProperties2) g_xpu_vk.getInstanceProcAddr(
            g_xpu_vk.instance, "vkGetPhysicalDeviceProperties2");
    g_xpu_vk.getMemProps2 =
        (PFN_vkGetPhysicalDeviceMemoryProperties2) g_xpu_vk.getInstanceProcAddr(
            g_xpu_vk.instance, "vkGetPhysicalDeviceMemoryProperties2");
    #undef CAJ_VKI
    g_xpu_vk.getDeviceProcAddr = (PFN_vkGetDeviceProcAddr)
        g_xpu_vk.getInstanceProcAddr(g_xpu_vk.instance, "vkGetDeviceProcAddr");
    if (!g_xpu_vk.vkEnumeratePhysicalDevices || !g_xpu_vk.vkCreateDevice ||
        !g_xpu_vk.getDeviceProcAddr)
        return 0;

    uint32_t count = 0;
    g_xpu_vk.vkEnumeratePhysicalDevices(g_xpu_vk.instance, &count, NULL);
    if (count == 0) {
        g_xpu_vk.initStatus = __cajeta_xpu_vk_classify_init(1, 0);
        return 0;
    }
    if (count > 16) count = 16;
    VkPhysicalDevice devs[16];
    g_xpu_vk.vkEnumeratePhysicalDevices(g_xpu_vk.instance, &count, devs);

    // The loader does no sorting when two ICDs are present: pick by driverID.
    uint32_t driverIds[16];
    memset(driverIds, 0, sizeof(driverIds));
    if (getProps2)
        for (uint32_t di = 0; di < count; ++di) {
            VkPhysicalDeviceDriverProperties dp;
            memset(&dp, 0, sizeof(dp));
            dp.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES;
            VkPhysicalDeviceProperties2 p2;
            memset(&p2, 0, sizeof(p2));
            p2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
            p2.pNext = &dp;
            getProps2(devs[di], &p2);
            driverIds[di] = (uint32_t) dp.driverID;
        }
    int32_t pref = __cajeta_xpu_vk_pick_device(driverIds, (int32_t) count,
                                               getenv("CAJETA_XPU_VK_DRIVER"));
    if (pref < 0) return 0;             // override named a driver that is absent
    if (pref > 0) {
        VkPhysicalDevice pd = devs[0];  devs[0] = devs[pref];  devs[pref] = pd;
        uint32_t id = driverIds[0]; driverIds[0] = driverIds[pref]; driverIds[pref] = id;
    }

    int found = 0;
    for (uint32_t di = 0; di < count && !found; ++di) {
        uint32_t qn = 0;
        g_xpu_vk.vkGetPhysicalDeviceQueueFamilyProperties(devs[di], &qn, NULL);
        if (qn > 32) qn = 32;
        VkQueueFamilyProperties qp[32];
        g_xpu_vk.vkGetPhysicalDeviceQueueFamilyProperties(devs[di], &qn, qp);
        // Prefer a compute family whose timestamps MEAN something: three of five
        // families on the reference device report timestampValidBits == 0.
        uint32_t qflags[32], qbits[32];
        for (uint32_t qi = 0; qi < qn; ++qi) {
            qflags[qi] = (uint32_t) qp[qi].queueFlags;
            qbits[qi] = qp[qi].timestampValidBits;
        }
        int32_t timingOk = 0;
        int32_t pick = __cajeta_xpu_vk_pick_queue_family(qflags, qbits,
                                                         (int32_t) qn,
                                                         &timingOk);
        if (pick >= 0) {
            g_xpu_vk.phys = devs[di];
            g_xpu_vk.queueFamily = (uint32_t) pick;
            g_xpu_vk.readFamily = caj_vk_pick_read_family(qp, qn, (uint32_t) pick);
            g_xpu_vk.tsValidBits = qbits[pick];
            g_xpu_vk.tsTimingOk = timingOk;
            found = 1;
        }
    }
    if (!found) {
        g_xpu_vk.initStatus = __cajeta_xpu_vk_classify_init(1, 0);
        return 0;
    }
    if (getProps2) {                    // §3.7: name the driver we landed on
        VkPhysicalDeviceDriverProperties dp;
        memset(&dp, 0, sizeof(dp));
        dp.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES;
        VkPhysicalDeviceProperties2 p2;
        memset(&p2, 0, sizeof(p2));
        p2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        p2.pNext = &dp;
        getProps2(g_xpu_vk.phys, &p2);
        g_xpu_vk.driverId = (uint32_t) dp.driverID;
        memcpy(g_xpu_vk.driverName, dp.driverName, sizeof(g_xpu_vk.driverName));
        memcpy(g_xpu_vk.driverInfo, dp.driverInfo, sizeof(g_xpu_vk.driverInfo));
    }
    g_xpu_vk.vkGetPhysicalDeviceMemoryProperties(g_xpu_vk.phys,
                                                 &g_xpu_vk.memProps);

    // Ray query needs three extensions AND their feature bits; the atomic float/
    // int64 ones back Buffer<T>.atomic* (NVIDIA faults with DEVICE_LOST without
    // them). Enabling an unsupported extension fails vkCreateDevice outright.
    int wantRayQuery = 0, wantAtomicFloat = 0, wantAtomicFloat2 = 0, wantCoopMat = 0;
    int hasMixedDot = 0, wantMixedDot = 0;
    int wantAtomicInt64 = 0;
    int hasMaxReconv = 0, hasBf16 = 0, hasClock = 0, hasQuadCtl = 0, hasSgRotate = 0;
    int hasMemBudget = 0;
    int wantMaxReconv = 0, wantBf16 = 0, wantClock = 0, wantQuadCtl = 0, wantSgRotate = 0, wantDot = 0;
    (void) hasMaxReconv; (void) hasBf16; (void) hasClock; (void) hasQuadCtl; (void) hasSgRotate;
#if defined(VK_KHR_shader_maximal_reconvergence)
    VkPhysicalDeviceShaderMaximalReconvergenceFeaturesKHR qMaxReconv;
#endif
#if defined(VK_KHR_shader_bfloat16)
    VkPhysicalDeviceShaderBfloat16FeaturesKHR qBf16;
#endif
#if defined(VK_KHR_shader_clock)
    VkPhysicalDeviceShaderClockFeaturesKHR qClock;
#endif
#if defined(VK_KHR_shader_quad_control)
    VkPhysicalDeviceShaderQuadControlFeaturesKHR qQuadCtl;
#endif
#if defined(VK_KHR_shader_subgroup_rotate)
    VkPhysicalDeviceShaderSubgroupRotateFeaturesKHR qSgRotate;
#endif
#if defined(VK_VERSION_1_3)
    VkPhysicalDeviceShaderIntegerDotProductFeatures qDot;
#endif
    if (enumDevExt && getFeatures2) {
        uint32_t extCount = 0;
        enumDevExt(g_xpu_vk.phys, NULL, &extCount, NULL);
        if (extCount > 0 && extCount <= 4096) {
            VkExtensionProperties* exts = (VkExtensionProperties*) malloc(
                sizeof(VkExtensionProperties) * extCount);
            if (exts) {
                enumDevExt(g_xpu_vk.phys, NULL, &extCount, exts);
                int hasAccel = 0, hasRayQ = 0, hasDefer = 0, hasBDA = 0;
                int hasAtomicFloat = 0, hasAtomicFloat2 = 0, hasAtomicInt64 = 0, hasCoopMat = 0;
                for (uint32_t i = 0; i < extCount; ++i) {
                    const char* en = exts[i].extensionName;
                    if (!strcmp(en, VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME)) hasAccel = 1;
                    else if (!strcmp(en, VK_KHR_RAY_QUERY_EXTENSION_NAME)) hasRayQ = 1;
                    else if (!strcmp(en, VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME)) hasDefer = 1;
                    else if (!strcmp(en, VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME)) hasBDA = 1;
                    else if (!strcmp(en, VK_EXT_SHADER_ATOMIC_FLOAT_EXTENSION_NAME)) hasAtomicFloat = 1;
                    else if (!strcmp(en, VK_EXT_SHADER_ATOMIC_FLOAT_2_EXTENSION_NAME)) hasAtomicFloat2 = 1;
                    else if (!strcmp(en, VK_KHR_SHADER_ATOMIC_INT64_EXTENSION_NAME)) hasAtomicInt64 = 1;
                    else if (!strcmp(en, CAJ_VK_MIXED_DOT_EXT)) hasMixedDot = 1;
#if defined(VK_KHR_cooperative_matrix)
                    else if (!strcmp(en, VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME)) hasCoopMat = 1;
#endif
                    // The SPIR-V the compiler emits declares these extensions where it
                    // uses them; a module naming one the device did not enable is
                    // invalid (the validation layer rejects it, 14.3.7).
#if defined(VK_KHR_shader_maximal_reconvergence)
                    else if (!strcmp(en, VK_KHR_SHADER_MAXIMAL_RECONVERGENCE_EXTENSION_NAME)) hasMaxReconv = 1;
#endif
#if defined(VK_KHR_shader_bfloat16)
                    else if (!strcmp(en, VK_KHR_SHADER_BFLOAT16_EXTENSION_NAME)) hasBf16 = 1;
#endif
#if defined(VK_KHR_shader_clock)
                    else if (!strcmp(en, VK_KHR_SHADER_CLOCK_EXTENSION_NAME)) hasClock = 1;
#endif
#if defined(VK_KHR_shader_quad_control)
                    else if (!strcmp(en, VK_KHR_SHADER_QUAD_CONTROL_EXTENSION_NAME)) hasQuadCtl = 1;
#endif
#if defined(VK_KHR_shader_subgroup_rotate)
                    else if (!strcmp(en, VK_KHR_SHADER_SUBGROUP_ROTATE_EXTENSION_NAME)) hasSgRotate = 1;
#endif
#if defined(VK_EXT_memory_budget)
                    else if (!strcmp(en, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME)) hasMemBudget = 1;
#endif
                }
                free(exts);

                // Each SPIR-V extension's feature, as the device reports it.
#if defined(VK_KHR_shader_maximal_reconvergence)
                if (hasMaxReconv) {
                    memset(&qMaxReconv, 0, sizeof(qMaxReconv));
                    qMaxReconv.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_MAXIMAL_RECONVERGENCE_FEATURES_KHR;
                    VkPhysicalDeviceFeatures2 f2; memset(&f2, 0, sizeof(f2));
                    f2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2; f2.pNext = &qMaxReconv;
                    getFeatures2(g_xpu_vk.phys, &f2);
                    wantMaxReconv = qMaxReconv.shaderMaximalReconvergence ? 1 : 0;
                }
#endif
#if defined(VK_KHR_shader_bfloat16)
                if (hasBf16) {
                    memset(&qBf16, 0, sizeof(qBf16));
                    qBf16.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_BFLOAT16_FEATURES_KHR;
                    VkPhysicalDeviceFeatures2 f2; memset(&f2, 0, sizeof(f2));
                    f2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2; f2.pNext = &qBf16;
                    getFeatures2(g_xpu_vk.phys, &f2);
                    wantBf16 = qBf16.shaderBFloat16Type ? 1 : 0;
                }
#endif
#if defined(VK_KHR_shader_clock)
                if (hasClock) {
                    memset(&qClock, 0, sizeof(qClock));
                    qClock.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_CLOCK_FEATURES_KHR;
                    VkPhysicalDeviceFeatures2 f2; memset(&f2, 0, sizeof(f2));
                    f2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2; f2.pNext = &qClock;
                    getFeatures2(g_xpu_vk.phys, &f2);
                    wantClock = (qClock.shaderSubgroupClock || qClock.shaderDeviceClock) ? 1 : 0;
                }
#endif
#if defined(VK_KHR_shader_quad_control)
                if (hasQuadCtl) {
                    memset(&qQuadCtl, 0, sizeof(qQuadCtl));
                    qQuadCtl.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_QUAD_CONTROL_FEATURES_KHR;
                    VkPhysicalDeviceFeatures2 f2; memset(&f2, 0, sizeof(f2));
                    f2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2; f2.pNext = &qQuadCtl;
                    getFeatures2(g_xpu_vk.phys, &f2);
                    wantQuadCtl = qQuadCtl.shaderQuadControl ? 1 : 0;
                }
#endif
#if defined(VK_KHR_shader_subgroup_rotate)
                if (hasSgRotate) {
                    memset(&qSgRotate, 0, sizeof(qSgRotate));
                    qSgRotate.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_SUBGROUP_ROTATE_FEATURES_KHR;
                    VkPhysicalDeviceFeatures2 f2; memset(&f2, 0, sizeof(f2));
                    f2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2; f2.pNext = &qSgRotate;
                    getFeatures2(g_xpu_vk.phys, &f2);
                    wantSgRotate = qSgRotate.shaderSubgroupRotate ? 1 : 0;
                }
#endif
#if defined(VK_VERSION_1_3)
                {
                    memset(&qDot, 0, sizeof(qDot));
                    qDot.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_INTEGER_DOT_PRODUCT_FEATURES;
                    VkPhysicalDeviceFeatures2 f2; memset(&f2, 0, sizeof(f2));
                    f2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2; f2.pNext = &qDot;
                    getFeatures2(g_xpu_vk.phys, &f2);
                    wantDot = qDot.shaderIntegerDotProduct ? 1 : 0;
                    if (wantDot) {
                        VkPhysicalDeviceShaderIntegerDotProductProperties dp;
                        memset(&dp, 0, sizeof(dp));
                        dp.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_INTEGER_DOT_PRODUCT_PROPERTIES;
                        VkPhysicalDeviceProperties2 dp2;
                        memset(&dp2, 0, sizeof(dp2));
                        dp2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
                        dp2.pNext = &dp;
                        PFN_vkGetPhysicalDeviceProperties2 gdp =
                            (PFN_vkGetPhysicalDeviceProperties2) g_xpu_vk.getInstanceProcAddr(
                                g_xpu_vk.instance, "vkGetPhysicalDeviceProperties2");
                        if (gdp) gdp(g_xpu_vk.phys, &dp2);
                        g_xpu_vk.intDot4x8 = dp.integerDotProduct4x8BitPackedSignedAccelerated ? 1 : 0;
                    }
                }
#endif

#if defined(VK_KHR_cooperative_matrix)
                // Shaders that declare CooperativeMatrixKHR need the extension and its feature.
                if (hasCoopMat) {
                    VkPhysicalDeviceCooperativeMatrixFeaturesKHR cmf;
                    memset(&cmf, 0, sizeof(cmf));
                    cmf.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR;
                    VkPhysicalDeviceFeatures2 cf2;
                    memset(&cf2, 0, sizeof(cf2));
                    cf2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
                    cf2.pNext = &cmf;
                    getFeatures2(g_xpu_vk.phys, &cf2);
                    if (cmf.cooperativeMatrix && !cajeta_xpu_denied("coopmatrix")) wantCoopMat = 1;
                    PFN_vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR gcp =
                        (PFN_vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR) g_xpu_vk.getInstanceProcAddr(
                            g_xpu_vk.instance, "vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR");
                    uint32_t ncp = 0;
                    if (wantCoopMat && gcp && gcp(g_xpu_vk.phys, &ncp, NULL) == VK_SUCCESS
                            && ncp > 0 && ncp < 256) {
                        VkCooperativeMatrixPropertiesKHR* cp = (VkCooperativeMatrixPropertiesKHR*) calloc(
                            ncp, sizeof(VkCooperativeMatrixPropertiesKHR));
                        if (cp) {
                            for (uint32_t i = 0; i < ncp; ++i)
                                cp[i].sType = VK_STRUCTURE_TYPE_COOPERATIVE_MATRIX_PROPERTIES_KHR;
                            if (gcp(g_xpu_vk.phys, &ncp, cp) == VK_SUCCESS)
                                for (uint32_t i = 0; i < ncp; ++i) {
                                    const VkCooperativeMatrixPropertiesKHR* q = &cp[i];
                                    if (q->MSize != 16 || q->NSize != 16 || q->KSize != 16
                                            || q->scope != VK_SCOPE_SUBGROUP_KHR) continue;
                                    if (q->AType == VK_COMPONENT_TYPE_FLOAT16_KHR && q->BType == VK_COMPONENT_TYPE_FLOAT16_KHR
                                            && q->CType == VK_COMPONENT_TYPE_FLOAT32_KHR)
                                        g_xpu_vk.coopCfg |= 1u;
                                    if (q->AType == VK_COMPONENT_TYPE_SINT8_KHR && q->BType == VK_COMPONENT_TYPE_SINT8_KHR
                                            && q->CType == VK_COMPONENT_TYPE_SINT32_KHR)
                                        g_xpu_vk.coopCfg |= 2u;
#if defined(VK_KHR_shader_bfloat16)
                                    if (q->AType == VK_COMPONENT_TYPE_BFLOAT16_KHR && q->BType == VK_COMPONENT_TYPE_BFLOAT16_KHR
                                            && q->CType == VK_COMPONENT_TYPE_FLOAT32_KHR)
                                        g_xpu_vk.coopCfg |= 4u;
#endif
                                    if (q->AType == VK_COMPONENT_TYPE_FLOAT16_KHR && q->BType == VK_COMPONENT_TYPE_FLOAT16_KHR
                                            && q->CType == VK_COMPONENT_TYPE_FLOAT16_KHR)
                                        g_xpu_vk.coopCfg |= 8u;
                                }
                            free(cp);
                        }
                    }
                }
#endif
                if (hasMixedDot) {
                    CajVkMixedDotFeatures md;
                    memset(&md, 0, sizeof(md));
                    md.sType = CAJ_VK_STYPE_MIXED_DOT;
                    VkPhysicalDeviceFeatures2 mf2;
                    memset(&mf2, 0, sizeof(mf2));
                    mf2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
                    mf2.pNext = &md;
                    getFeatures2(g_xpu_vk.phys, &mf2);
                    if (md.float16AccFloat32 && !cajeta_xpu_denied("mixeddot")) wantMixedDot = 1;
                }
                if (hasAtomicInt64) {
                    VkPhysicalDeviceShaderAtomicInt64Features ai64;
                    memset(&ai64, 0, sizeof(ai64));
                    ai64.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_ATOMIC_INT64_FEATURES;
                    VkPhysicalDeviceFeatures2 aif2;
                    memset(&aif2, 0, sizeof(aif2));
                    aif2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
                    aif2.pNext = &ai64;
                    getFeatures2(g_xpu_vk.phys, &aif2);
                    if (ai64.shaderBufferInt64Atomics)
                        wantAtomicInt64 = 1;
                }

                if (hasAtomicFloat || hasAtomicFloat2) {
                    VkPhysicalDeviceShaderAtomicFloatFeaturesEXT af;
                    memset(&af, 0, sizeof(af));
                    af.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_ATOMIC_FLOAT_FEATURES_EXT;
                    VkPhysicalDeviceShaderAtomicFloat2FeaturesEXT af2;
                    memset(&af2, 0, sizeof(af2));
                    af2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_ATOMIC_FLOAT_2_FEATURES_EXT;
                    af.pNext = &af2;
                    VkPhysicalDeviceFeatures2 aff2;
                    memset(&aff2, 0, sizeof(aff2));
                    aff2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
                    aff2.pNext = &af;
                    getFeatures2(g_xpu_vk.phys, &aff2);
                    if (hasAtomicFloat && af.shaderBufferFloat32AtomicAdd)
                        wantAtomicFloat = 1;
                    if (hasAtomicFloat2 && af2.shaderBufferFloat32AtomicMinMax)
                        wantAtomicFloat2 = 1;
                }
                if (hasAccel && hasRayQ && hasDefer && hasBDA) {
                    VkPhysicalDeviceRayQueryFeaturesKHR rqf;
                    memset(&rqf, 0, sizeof(rqf));
                    rqf.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR;
                    VkPhysicalDeviceAccelerationStructureFeaturesKHR asf;
                    memset(&asf, 0, sizeof(asf));
                    asf.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR;
                    asf.pNext = &rqf;
                    VkPhysicalDeviceBufferDeviceAddressFeatures bdaf;
                    memset(&bdaf, 0, sizeof(bdaf));
                    bdaf.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES;
                    bdaf.pNext = &asf;
                    VkPhysicalDeviceFeatures2 f2;
                    memset(&f2, 0, sizeof(f2));
                    f2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
                    f2.pNext = &bdaf;
                    getFeatures2(g_xpu_vk.phys, &f2);
                    if (rqf.rayQuery && asf.accelerationStructure &&
                        bdaf.bufferDeviceAddress) {
                        wantRayQuery = 1;
                        if (getProps2) {
                            VkPhysicalDeviceAccelerationStructurePropertiesKHR asp;
                            memset(&asp, 0, sizeof(asp));
                            asp.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR;
                            VkPhysicalDeviceProperties2 p2;
                            memset(&p2, 0, sizeof(p2));
                            p2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
                            p2.pNext = &asp;
                            getProps2(g_xpu_vk.phys, &p2);
                            g_xpu_vk.scratchAlign =
                                asp.minAccelerationStructureScratchOffsetAlignment;
                        }
                    }
                }
            }
        }
    }

    // Emitted SPIR-V can declare the Int8/Int64 capabilities, which these back.
    int wantInt8 = 0, wantInt64 = 0, wantInt16 = 0, wantFloat16 = 0;
    // Kernels loading bytes or halves straight from a StorageBuffer declare
    // StorageBuffer8BitAccess; RADV does not reject a module missing the feature —
    // it CRASHES compiling it. Probe and enable per bit.
    VkPhysicalDevice8BitStorageFeatures qs8;
    VkPhysicalDevice16BitStorageFeatures qs16;
    memset(&qs8, 0, sizeof(qs8));
    memset(&qs16, 0, sizeof(qs16));
    if (getFeatures2) {
        VkPhysicalDeviceShaderFloat16Int8Features qi8;
        memset(&qi8, 0, sizeof(qi8));
        qi8.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES;
        qs8.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_8BIT_STORAGE_FEATURES;
        qs16.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES;
        qi8.pNext = &qs8;
        qs8.pNext = &qs16;
        VkPhysicalDeviceFeatures2 qf2;
        memset(&qf2, 0, sizeof(qf2));
        qf2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
        qf2.pNext = &qi8;
        getFeatures2(g_xpu_vk.phys, &qf2);
        wantInt8 = qi8.shaderInt8 ? 1 : 0;
        wantFloat16 = qi8.shaderFloat16 ? 1 : 0;
        g_xpu_vk.float16Arith = wantFloat16;
        g_xpu_vk.float64 = qf2.features.shaderFloat64 && !cajeta_xpu_denied("float64") ? 1 : 0;
        wantInt64 = qf2.features.shaderInt64 ? 1 : 0;
        wantInt16 = qf2.features.shaderInt16 ? 1 : 0;
#if defined(VK_VERSION_1_3)
        {
            VkPhysicalDeviceSubgroupSizeControlFeatures qssc;
            memset(&qssc, 0, sizeof(qssc));
            qssc.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES;
            VkPhysicalDeviceSubgroupSizeControlProperties pssc;
            memset(&pssc, 0, sizeof(pssc));
            pssc.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_PROPERTIES;
            VkPhysicalDeviceSubgroupProperties psg;
            memset(&psg, 0, sizeof(psg));
            psg.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES;
            pssc.pNext = &psg;
            VkPhysicalDeviceFeatures2 qf2b;
            memset(&qf2b, 0, sizeof(qf2b));
            qf2b.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
            qf2b.pNext = &qssc;
            getFeatures2(g_xpu_vk.phys, &qf2b);
            VkPhysicalDeviceProperties2 qp2;
            memset(&qp2, 0, sizeof(qp2));
            qp2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
            qp2.pNext = &pssc;
            PFN_vkGetPhysicalDeviceProperties2 gp2 =
                (PFN_vkGetPhysicalDeviceProperties2) g_xpu_vk.getInstanceProcAddr(
                    g_xpu_vk.instance, "vkGetPhysicalDeviceProperties2");
            if (gp2) gp2(g_xpu_vk.phys, &qp2);
            g_xpu_vk.minSubgroupSize = pssc.minSubgroupSize;
            g_xpu_vk.maxSubgroupSize = pssc.maxSubgroupSize;
            g_xpu_vk.defaultSubgroupSize = psg.subgroupSize;
            g_xpu_vk.sizeCtlFeature = qssc.subgroupSizeControl ? 1 : 0;
            g_xpu_vk.fullSubgroupsFeature = qssc.computeFullSubgroups ? 1 : 0;
            g_xpu_vk.subgroupCtl = (qssc.subgroupSizeControl
                                    && pssc.minSubgroupSize <= 32u
                                    && pssc.maxSubgroupSize >= 32u) ? 1 : 0;
        }
#endif
        qs8.pNext = NULL;    // re-used below as the enable structs
        qs16.pNext = NULL;
    }

    int wantHostQueryReset = 0, wantSync2 = 0, wantCalTs = 0, wantVmm = 0, wantVmmDeviceScope = 0;
    uint32_t devApi = VK_API_VERSION_1_0;
    {
        PFN_vkGetPhysicalDeviceProperties gp =
            (PFN_vkGetPhysicalDeviceProperties) g_xpu_vk.getInstanceProcAddr(
                g_xpu_vk.instance, "vkGetPhysicalDeviceProperties");
        VkPhysicalDeviceProperties pp;
        if (gp) {
            gp(g_xpu_vk.phys, &pp);
            devApi = pp.apiVersion;
            g_xpu_vk.minStorageOffsetAlign = pp.limits.minStorageBufferOffsetAlignment;
        }
    }
#if defined(VK_VERSION_1_2)
    if (getFeatures2 && devApi >= VK_API_VERSION_1_2) {
        VkPhysicalDeviceHostQueryResetFeatures qhr;
        memset(&qhr, 0, sizeof(qhr));
        qhr.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_QUERY_RESET_FEATURES;
        VkPhysicalDeviceVulkanMemoryModelFeatures qvmm;
        memset(&qvmm, 0, sizeof(qvmm));
        qvmm.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_MEMORY_MODEL_FEATURES;
        qhr.pNext = &qvmm;
        VkPhysicalDeviceFeatures2 qf2b;
        memset(&qf2b, 0, sizeof(qf2b));
        qf2b.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
        qf2b.pNext = &qhr;
#if defined(VK_VERSION_1_3)
        VkPhysicalDeviceSynchronization2Features qs2;
        memset(&qs2, 0, sizeof(qs2));
        qs2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES;
        qvmm.pNext = (devApi >= VK_API_VERSION_1_3) ? (void*)&qs2 : NULL;
#endif
        getFeatures2(g_xpu_vk.phys, &qf2b);
        wantHostQueryReset = qhr.hostQueryReset ? 1 : 0;
        wantVmm = qvmm.vulkanMemoryModel ? 1 : 0;
        wantVmmDeviceScope = qvmm.vulkanMemoryModelDeviceScope ? 1 : 0;
#if defined(VK_VERSION_1_3)
        wantSync2 = (devApi >= VK_API_VERSION_1_3 && qs2.synchronization2) ? 1 : 0;
#endif
    }
#endif
    int wantPortSubset = 0;
    if (enumDevExt) {
        uint32_t extCount = 0;
        enumDevExt(g_xpu_vk.phys, NULL, &extCount, NULL);
        if (extCount > 0 && extCount <= 512) {
            VkExtensionProperties* exts = (VkExtensionProperties*)
                malloc(extCount * sizeof(VkExtensionProperties));
            if (exts) {
                enumDevExt(g_xpu_vk.phys, NULL, &extCount, exts);
                for (uint32_t e = 0; e < extCount; ++e) {
#if defined(VK_EXT_calibrated_timestamps)
                    if (strcmp(exts[e].extensionName,
                               VK_EXT_CALIBRATED_TIMESTAMPS_EXTENSION_NAME) == 0)
                        wantCalTs = 1;
#endif
                    if (strcmp(exts[e].extensionName,
                               "VK_KHR_portability_subset") == 0)
                        wantPortSubset = 1;
                }
                free(exts);
            }
        }
    }

    float prio[2] = {1.0f, 1.0f};
    const int readSame = g_xpu_vk.readFamily == g_xpu_vk.queueFamily;
    const int readOther = !readSame && g_xpu_vk.readFamily != UINT32_MAX;
    VkDeviceQueueCreateInfo qci[2];
    memset(qci, 0, sizeof(qci));
    qci[0].sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qci[0].queueFamilyIndex = g_xpu_vk.queueFamily;
    qci[0].queueCount = readSame ? 2 : 1;
    qci[0].pQueuePriorities = prio;
    qci[1] = qci[0];
    qci[1].queueFamilyIndex = g_xpu_vk.readFamily;
    qci[1].queueCount = 1;
    VkDeviceCreateInfo dci;
    memset(&dci, 0, sizeof(dci));
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.queueCreateInfoCount = readOther ? 2 : 1;
    dci.pQueueCreateInfos = qci;

    // Each optional path is gated on its probe: an unsupported extension fails.
    const char* devExts[24];
    uint32_t nDevExts = 0;
    VkPhysicalDeviceRayQueryFeaturesKHR enRqf;
    VkPhysicalDeviceAccelerationStructureFeaturesKHR enAsf;
    VkPhysicalDeviceBufferDeviceAddressFeatures enBdaf;
    if (wantRayQuery) {
        devExts[nDevExts++] = VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME;
        devExts[nDevExts++] = VK_KHR_RAY_QUERY_EXTENSION_NAME;
        devExts[nDevExts++] = VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME;
        devExts[nDevExts++] = VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME;
        memset(&enRqf, 0, sizeof(enRqf));
        enRqf.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR;
        enRqf.rayQuery = VK_TRUE;
        memset(&enAsf, 0, sizeof(enAsf));
        enAsf.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR;
        enAsf.accelerationStructure = VK_TRUE;
        enAsf.pNext = &enRqf;
        memset(&enBdaf, 0, sizeof(enBdaf));
        enBdaf.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES;
        enBdaf.bufferDeviceAddress = VK_TRUE;
        enBdaf.pNext = (void*) dci.pNext;
        dci.pNext = &enBdaf;
    }
    // Enable each independently — a feature struct for an unenabled extension is invalid.
    VkPhysicalDeviceShaderAtomicFloatFeaturesEXT enAf;
    VkPhysicalDeviceShaderAtomicFloat2FeaturesEXT enAf2;
    if (wantAtomicFloat) {
        devExts[nDevExts++] = VK_EXT_SHADER_ATOMIC_FLOAT_EXTENSION_NAME;
        memset(&enAf, 0, sizeof(enAf));
        enAf.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_ATOMIC_FLOAT_FEATURES_EXT;
        enAf.shaderBufferFloat32AtomicAdd = VK_TRUE;
        enAf.pNext = (void*) dci.pNext;
        dci.pNext = &enAf;
    }
    if (wantAtomicFloat2) {
        devExts[nDevExts++] = VK_EXT_SHADER_ATOMIC_FLOAT_2_EXTENSION_NAME;
        memset(&enAf2, 0, sizeof(enAf2));
        enAf2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_ATOMIC_FLOAT_2_FEATURES_EXT;
        enAf2.shaderBufferFloat32AtomicMinMax = VK_TRUE;
        enAf2.pNext = (void*) dci.pNext;
        dci.pNext = &enAf2;
    }
    VkPhysicalDeviceShaderAtomicInt64Features enAi64;
    if (wantAtomicInt64) {
        devExts[nDevExts++] = VK_KHR_SHADER_ATOMIC_INT64_EXTENSION_NAME;
        memset(&enAi64, 0, sizeof(enAi64));
        enAi64.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_ATOMIC_INT64_FEATURES;
        enAi64.shaderBufferInt64Atomics = VK_TRUE;
        enAi64.pNext = (void*) dci.pNext;
        dci.pNext = &enAi64;
        g_xpu_vk.atomicInt64 = 1;
    }
    if (nDevExts > 0) {
    }

    VkPhysicalDeviceShaderFloat16Int8Features enInt8;
    if (wantInt8 || wantFloat16) {
        memset(&enInt8, 0, sizeof(enInt8));
        enInt8.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES;
        enInt8.shaderInt8 = wantInt8 ? VK_TRUE : VK_FALSE;
        enInt8.shaderFloat16 = wantFloat16 ? VK_TRUE : VK_FALSE;
        enInt8.pNext = (void*) dci.pNext;
        dci.pNext = &enInt8;
    }
    // The probed structs already hold exactly the supported bits; chain them as-is.
    if (qs8.storageBuffer8BitAccess || qs8.uniformAndStorageBuffer8BitAccess
            || qs8.storagePushConstant8) {
        qs8.pNext = (void*) dci.pNext;
        dci.pNext = &qs8;
    }
    if (qs16.storageBuffer16BitAccess || qs16.uniformAndStorageBuffer16BitAccess
            || qs16.storagePushConstant16 || qs16.storageInputOutput16) {
        qs16.pNext = (void*) dci.pNext;
        dci.pNext = &qs16;
    }
#if defined(VK_VERSION_1_3)
    VkPhysicalDeviceSubgroupSizeControlFeatures enSsc;
    if (g_xpu_vk.sizeCtlFeature || g_xpu_vk.fullSubgroupsFeature) {
        memset(&enSsc, 0, sizeof(enSsc));
        enSsc.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES;
        enSsc.subgroupSizeControl = g_xpu_vk.sizeCtlFeature ? VK_TRUE : VK_FALSE;
        enSsc.computeFullSubgroups = g_xpu_vk.fullSubgroupsFeature ? VK_TRUE : VK_FALSE;
        enSsc.pNext = (void*) dci.pNext;
        dci.pNext = &enSsc;
    }
#endif
    // A CORE feature -> pEnabledFeatures, legal alongside the pNext chain.
    VkPhysicalDeviceFeatures coreFeats;
    memset(&coreFeats, 0, sizeof(coreFeats));
    if (wantInt64) {
        coreFeats.shaderInt64 = VK_TRUE;
        dci.pEnabledFeatures = &coreFeats;
    }
    if (wantInt16) {
        coreFeats.shaderInt16 = VK_TRUE;
        dci.pEnabledFeatures = &coreFeats;
    }
    if (g_xpu_vk.float64) {
        coreFeats.shaderFloat64 = VK_TRUE;
        dci.pEnabledFeatures = &coreFeats;
    }
    // CAJETA_XPU_VK_ROBUST=1 clamps OOB reads instead of hanging: a triage arm.
    if (getenv("CAJETA_XPU_VK_ROBUST")) {
        coreFeats.robustBufferAccess = VK_TRUE;
        dci.pEnabledFeatures = &coreFeats;
        fprintf(stderr, "cajeta.xpu.vulkan: robustBufferAccess ENABLED "
                "(probe arm)\n");
    }

#if defined(VK_VERSION_1_2)
    VkPhysicalDeviceHostQueryResetFeatures enHqr;
    if (wantHostQueryReset) {
        memset(&enHqr, 0, sizeof(enHqr));
        enHqr.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_QUERY_RESET_FEATURES;
        enHqr.hostQueryReset = VK_TRUE;
        enHqr.pNext = (void*) dci.pNext;
        dci.pNext = &enHqr;
    }
#endif
#if defined(VK_VERSION_1_3)
    VkPhysicalDeviceSynchronization2Features enS2;
    if (wantSync2) {
        memset(&enS2, 0, sizeof(enS2));
        enS2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES;
        enS2.synchronization2 = VK_TRUE;
        enS2.pNext = (void*) dci.pNext;
        dci.pNext = &enS2;
    }
#endif
    if (wantPortSubset) devExts[nDevExts++] = "VK_KHR_portability_subset";
    CajVkMixedDotFeatures enMd;
    if (wantMixedDot) {
        devExts[nDevExts++] = CAJ_VK_MIXED_DOT_EXT;
        memset(&enMd, 0, sizeof(enMd));
        enMd.sType = CAJ_VK_STYPE_MIXED_DOT;
        enMd.float16AccFloat32 = VK_TRUE;
        enMd.pNext = (void*) dci.pNext;
        dci.pNext = &enMd;
    }
#if defined(VK_KHR_cooperative_matrix)
    VkPhysicalDeviceCooperativeMatrixFeaturesKHR enCm;
    if (wantCoopMat) {
        devExts[nDevExts++] = VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME;
        memset(&enCm, 0, sizeof(enCm));
        enCm.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR;
        enCm.cooperativeMatrix = VK_TRUE;
        enCm.pNext = (void*) dci.pNext;
        dci.pNext = &enCm;
    }
#endif
#if defined(VK_VERSION_1_2)
    VkPhysicalDeviceVulkanMemoryModelFeatures enVmm;
    if (wantVmm) {
        memset(&enVmm, 0, sizeof(enVmm));
        enVmm.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_MEMORY_MODEL_FEATURES;
        enVmm.vulkanMemoryModel = VK_TRUE;
        enVmm.vulkanMemoryModelDeviceScope = wantVmmDeviceScope ? VK_TRUE : VK_FALSE;
        enVmm.pNext = (void*) dci.pNext;
        dci.pNext = &enVmm;
    }
#endif
#if defined(VK_EXT_calibrated_timestamps)
    if (wantCalTs) {
        devExts[nDevExts++] = VK_EXT_CALIBRATED_TIMESTAMPS_EXTENSION_NAME;
    }
#endif

#if defined(VK_KHR_shader_maximal_reconvergence)
    if (wantMaxReconv) {
        devExts[nDevExts++] = VK_KHR_SHADER_MAXIMAL_RECONVERGENCE_EXTENSION_NAME;
        qMaxReconv.pNext = (void*) dci.pNext; dci.pNext = &qMaxReconv;
    }
#endif
#if defined(VK_KHR_shader_bfloat16)
    if (wantBf16) {
        devExts[nDevExts++] = VK_KHR_SHADER_BFLOAT16_EXTENSION_NAME;
        qBf16.pNext = (void*) dci.pNext; dci.pNext = &qBf16;
    }
#endif
#if defined(VK_KHR_shader_clock)
    if (wantClock) {
        devExts[nDevExts++] = VK_KHR_SHADER_CLOCK_EXTENSION_NAME;
        qClock.pNext = (void*) dci.pNext; dci.pNext = &qClock;
    }
#endif
#if defined(VK_KHR_shader_quad_control)
    if (wantQuadCtl) {
        devExts[nDevExts++] = VK_KHR_SHADER_QUAD_CONTROL_EXTENSION_NAME;
        qQuadCtl.pNext = (void*) dci.pNext; dci.pNext = &qQuadCtl;
    }
#endif
#if defined(VK_KHR_shader_subgroup_rotate)
    if (wantSgRotate) {
        devExts[nDevExts++] = VK_KHR_SHADER_SUBGROUP_ROTATE_EXTENSION_NAME;
        qSgRotate.pNext = (void*) dci.pNext; dci.pNext = &qSgRotate;
    }
#endif
#if defined(VK_EXT_memory_budget)
    if (hasMemBudget) devExts[nDevExts++] = VK_EXT_MEMORY_BUDGET_EXTENSION_NAME;
#endif
#if defined(VK_VERSION_1_3)
    if (wantDot) {
        qDot.pNext = (void*) dci.pNext; dci.pNext = &qDot;
    }
#endif
    dci.enabledExtensionCount = nDevExts;
    dci.ppEnabledExtensionNames = nDevExts ? devExts : NULL;

    if (g_xpu_vk.vkCreateDevice(g_xpu_vk.phys, &dci, NULL, &g_xpu_vk.device)
            != VK_SUCCESS)
        return 0;
    g_xpu_vk.hasHostQueryReset = wantHostQueryReset;
    g_xpu_vk.hasMemBudget = hasMemBudget && g_xpu_vk.getMemProps2 != NULL;
    g_xpu_vk.hasSync2 = wantSync2;
    g_xpu_vk.hasCalibratedTs = wantCalTs;
    g_xpu_vk.caps = 0;
    if (wantFloat16) g_xpu_vk.caps |= CAJ_VK_CAP_FLOAT16;
    if (wantInt8) g_xpu_vk.caps |= CAJ_VK_CAP_INT8;
    if (wantInt16) g_xpu_vk.caps |= CAJ_VK_CAP_INT16;
    if (wantInt64) g_xpu_vk.caps |= CAJ_VK_CAP_INT64;
    if (g_xpu_vk.float64) g_xpu_vk.caps |= CAJ_VK_CAP_FLOAT64;
    if (qs8.storageBuffer8BitAccess || qs8.uniformAndStorageBuffer8BitAccess)
        g_xpu_vk.caps |= CAJ_VK_CAP_STORAGE8;
    if (qs16.storageBuffer16BitAccess || qs16.uniformAndStorageBuffer16BitAccess)
        g_xpu_vk.caps |= CAJ_VK_CAP_STORAGE16;
    if (wantCoopMat) {
        g_xpu_vk.caps |= CAJ_VK_CAP_COOPMAT;
        // Each listed 16x16x16 config, unless CAJETA_XPU_DENY names it, so a tile kernel
        // takes "$pt" on any box with matrix units (gpu-kernel-parity 14.2.6).
        if (cajeta_xpu_denied("coop-f16")) g_xpu_vk.coopCfg &= ~1u;
        if (cajeta_xpu_denied("coop-int8")) g_xpu_vk.coopCfg &= ~2u;
        if (cajeta_xpu_denied("coop-bf16")) g_xpu_vk.coopCfg &= ~4u;
        if (cajeta_xpu_denied("coop-f16acc")) g_xpu_vk.coopCfg &= ~8u;
        if (g_xpu_vk.coopCfg & 1u) g_xpu_vk.caps |= CAJ_VK_CAP_COOP_F16F32;
        if (g_xpu_vk.coopCfg & 2u) g_xpu_vk.caps |= CAJ_VK_CAP_COOP_S8;
        if (g_xpu_vk.coopCfg & 4u) g_xpu_vk.caps |= CAJ_VK_CAP_COOP_BF16;
        if (g_xpu_vk.coopCfg & 8u) g_xpu_vk.caps |= CAJ_VK_CAP_COOP_F16F16;
    }
    if (wantMixedDot) g_xpu_vk.caps |= CAJ_VK_CAP_MIXEDDOT;
    if (g_xpu_vk.atomicInt64) g_xpu_vk.caps |= CAJ_VK_CAP_INT64_ATOMICS;
    if (wantRayQuery) g_xpu_vk.caps |= CAJ_VK_CAP_RAYQUERY;
    if (wantVmm) g_xpu_vk.caps |= CAJ_VK_CAP_VMM;

    #define CAJ_VKD(nm) g_xpu_vk.nm = (PFN_##nm)                               \
        g_xpu_vk.getDeviceProcAddr(g_xpu_vk.device, #nm)
    CAJ_VKD(vkGetDeviceQueue);
    CAJ_VKD(vkCreateBuffer);
    CAJ_VKD(vkDestroyBuffer);
    CAJ_VKD(vkGetBufferMemoryRequirements);
    CAJ_VKD(vkAllocateMemory);
    CAJ_VKD(vkFreeMemory);
    CAJ_VKD(vkBindBufferMemory);
    CAJ_VKD(vkMapMemory);
    CAJ_VKD(vkUnmapMemory);
    CAJ_VKD(vkCreateImage);
    CAJ_VKD(vkDestroyImage);
    CAJ_VKD(vkGetImageMemoryRequirements);
    CAJ_VKD(vkBindImageMemory);
    CAJ_VKD(vkCreateImageView);
    CAJ_VKD(vkDestroyImageView);
    CAJ_VKD(vkCreateSampler);
    CAJ_VKD(vkDestroySampler);
    CAJ_VKD(vkCmdCopyBufferToImage);
    CAJ_VKD(vkCmdCopyImageToBuffer);
    CAJ_VKD(vkCmdCopyBuffer);
    CAJ_VKD(vkCmdPipelineBarrier);
    CAJ_VKD(vkCreateShaderModule);
    CAJ_VKD(vkDestroyShaderModule);
    CAJ_VKD(vkCreateDescriptorSetLayout);
    CAJ_VKD(vkDestroyDescriptorSetLayout);
    CAJ_VKD(vkCreatePipelineLayout);
    CAJ_VKD(vkDestroyPipelineLayout);
    CAJ_VKD(vkCreateComputePipelines);
    CAJ_VKD(vkDestroyPipeline);
    CAJ_VKD(vkCreateDescriptorPool);
    CAJ_VKD(vkDestroyDescriptorPool);
    CAJ_VKD(vkAllocateDescriptorSets);
    CAJ_VKD(vkUpdateDescriptorSets);
    CAJ_VKD(vkCreateCommandPool);
    CAJ_VKD(vkDestroyCommandPool);
    CAJ_VKD(vkAllocateCommandBuffers);
    CAJ_VKD(vkFreeCommandBuffers);
    CAJ_VKD(vkBeginCommandBuffer);
    CAJ_VKD(vkEndCommandBuffer);
    CAJ_VKD(vkCmdBindPipeline);
    CAJ_VKD(vkCmdBindDescriptorSets);
    CAJ_VKD(vkCmdDispatch);
    CAJ_VKD(vkQueueSubmit);
    CAJ_VKD(vkQueueWaitIdle);
    CAJ_VKD(vkCreateFence);
    CAJ_VKD(vkWaitForFences);
    CAJ_VKD(vkResetFences);
    CAJ_VKD(vkGetFenceStatus);
    CAJ_VKD(vkResetDescriptorPool);
    CAJ_VKD(vkResetCommandBuffer);
    CAJ_VKD(vkCreateQueryPool);
    CAJ_VKD(vkDestroyQueryPool);
    CAJ_VKD(vkCmdResetQueryPool);
    CAJ_VKD(vkCmdWriteTimestamp);
    CAJ_VKD(vkCreateEvent);
    CAJ_VKD(vkDestroyEvent);
    CAJ_VKD(vkCmdSetEvent);
    CAJ_VKD(vkResetEvent);
    CAJ_VKD(vkGetEventStatus);
    CAJ_VKD(vkGetQueryPoolResults);
#if defined(VK_VERSION_1_2)
    if (g_xpu_vk.hasHostQueryReset) {
        CAJ_VKD(vkResetQueryPool);
        if (!g_xpu_vk.vkResetQueryPool)   // 1.1 device exposing only the EXT
            g_xpu_vk.vkResetQueryPool = (PFN_vkResetQueryPool)
                g_xpu_vk.getDeviceProcAddr(g_xpu_vk.device,
                                           "vkResetQueryPoolEXT");
        if (!g_xpu_vk.vkResetQueryPool) g_xpu_vk.hasHostQueryReset = 0;
    }
#endif
#if defined(VK_EXT_calibrated_timestamps)
    if (g_xpu_vk.hasCalibratedTs) {
        // KHR first (ABI-identical), EXT as the long-standing fallback.
        g_xpu_vk.vkGetCalibratedTimestamps = (PFN_vkGetCalibratedTimestampsEXT)
            g_xpu_vk.getDeviceProcAddr(g_xpu_vk.device,
                                       "vkGetCalibratedTimestampsKHR");
        if (!g_xpu_vk.vkGetCalibratedTimestamps)
            g_xpu_vk.vkGetCalibratedTimestamps = (PFN_vkGetCalibratedTimestampsEXT)
                g_xpu_vk.getDeviceProcAddr(g_xpu_vk.device,
                                           "vkGetCalibratedTimestampsEXT");
        if (!g_xpu_vk.vkGetCalibratedTimestamps) g_xpu_vk.hasCalibratedTs = 0;
    }
    if (g_xpu_vk.hasCalibratedTs) {
    // Verify the DOMAINS, not just the extension: one the driver never offered can
    // return VK_SUCCESS carrying junk. Without CLOCK_MONOTONIC, DEVICE alone is
    // read and bracketed by our own host clock.
        PFN_vkGetPhysicalDeviceCalibrateableTimeDomainsEXT getDomains =
            (PFN_vkGetPhysicalDeviceCalibrateableTimeDomainsEXT)
                g_xpu_vk.getInstanceProcAddr(
                    g_xpu_vk.instance,
                    "vkGetPhysicalDeviceCalibrateableTimeDomainsKHR");
        if (!getDomains)
            getDomains = (PFN_vkGetPhysicalDeviceCalibrateableTimeDomainsEXT)
                g_xpu_vk.getInstanceProcAddr(
                    g_xpu_vk.instance,
                    "vkGetPhysicalDeviceCalibrateableTimeDomainsEXT");
        int haveDevice = 0, haveMonotonic = 0;
        if (getDomains) {
            uint32_t nd = 0;
            getDomains(g_xpu_vk.phys, &nd, NULL);
            if (nd > 0 && nd <= 16) {
                VkTimeDomainEXT doms[16];
                getDomains(g_xpu_vk.phys, &nd, doms);
                for (uint32_t d = 0; d < nd; ++d) {
                    if (doms[d] == VK_TIME_DOMAIN_DEVICE_EXT) haveDevice = 1;
                    if (doms[d] == VK_TIME_DOMAIN_CLOCK_MONOTONIC_EXT)
                        haveMonotonic = 1;
                }
            }
        }
        if (!haveDevice) g_xpu_vk.hasCalibratedTs = 0;
        g_xpu_vk.calPaired = haveMonotonic;
    }
#endif
    // Resolved only when the device was created with the ray-query extensions.
    if (wantRayQuery) {
        CAJ_VKD(vkGetBufferDeviceAddress);
        if (!g_xpu_vk.vkGetBufferDeviceAddress)
            // Core-1.2 name absent: fall back to the ABI-identical KHR one.
            g_xpu_vk.vkGetBufferDeviceAddress = (PFN_vkGetBufferDeviceAddress)
                g_xpu_vk.getDeviceProcAddr(g_xpu_vk.device,
                                           "vkGetBufferDeviceAddressKHR");
        CAJ_VKD(vkGetAccelerationStructureBuildSizesKHR);
        CAJ_VKD(vkCreateAccelerationStructureKHR);
        CAJ_VKD(vkDestroyAccelerationStructureKHR);
        CAJ_VKD(vkCmdBuildAccelerationStructuresKHR);
        CAJ_VKD(vkGetAccelerationStructureDeviceAddressKHR);
        g_xpu_vk.rayQuery =
            g_xpu_vk.vkGetBufferDeviceAddress &&
            g_xpu_vk.vkGetAccelerationStructureBuildSizesKHR &&
            g_xpu_vk.vkCreateAccelerationStructureKHR &&
            g_xpu_vk.vkDestroyAccelerationStructureKHR &&
            g_xpu_vk.vkCmdBuildAccelerationStructuresKHR &&
            g_xpu_vk.vkGetAccelerationStructureDeviceAddressKHR ? 1 : 0;
    }
    #undef CAJ_VKD

    g_xpu_vk.vkGetDeviceQueue(g_xpu_vk.device, g_xpu_vk.queueFamily, 0,
                              &g_xpu_vk.queue);
    g_xpu_vk.readQueue = VK_NULL_HANDLE;
    if (readSame || readOther)
        g_xpu_vk.vkGetDeviceQueue(g_xpu_vk.device, g_xpu_vk.readFamily, readSame ? 1 : 0,
                                  &g_xpu_vk.readQueue);
    VkCommandPoolCreateInfo cpci;
    memset(&cpci, 0, sizeof(cpci));
    cpci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpci.queueFamilyIndex = g_xpu_vk.queueFamily;
    if (g_xpu_vk.vkCreateCommandPool(g_xpu_vk.device, &cpci, NULL,
                                     &g_xpu_vk.cmdPool) != VK_SUCCESS)
        return 0;
    g_xpu_vk.readPool = g_xpu_vk.cmdPool;
    g_xpu_vk.sharedFamilies[0] = g_xpu_vk.queueFamily;
    g_xpu_vk.sharedFamilies[1] = g_xpu_vk.readFamily;
    if (readOther) {
        cpci.queueFamilyIndex = g_xpu_vk.readFamily;
        if (g_xpu_vk.vkCreateCommandPool(g_xpu_vk.device, &cpci, NULL,
                                         &g_xpu_vk.readPool) != VK_SUCCESS)
            g_xpu_vk.readQueue = VK_NULL_HANDLE;
    }

    // timestampPeriod is the driver's ADVERTISED rate; the drift fit refines it.
    {
        float period = 0.0f;
        if (getProps2) {
            VkPhysicalDeviceProperties2 p2;
            memset(&p2, 0, sizeof(p2));
            p2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
            getProps2(g_xpu_vk.phys, &p2);
            period = p2.properties.limits.timestampPeriod;
        }
        g_xpu_vk.tsPeriod = period;
        __cajeta_prof_vk_configure(g_xpu_vk.tsTimingOk ? g_xpu_vk.tsValidBits
                                                       : 0,
                                   (double) period, g_xpu_vk.hasCalibratedTs);
    }
    g_xpu_vk.loaded = 1;
    g_xpu_vk.laneMapDone = (g_xpu_vk.caps & CAJ_VK_CAP_COOPMAT) ? 0 : 1;
    cajeta_xpu_vk_resolve_rungs_locked();
    return 1;
}

// Calibration read for the profiler's clock engine, which owns quality rejection and
// drift fitting; this supplies only the sandwich, requesting the DEVICE and
// CLOCK_MONOTONIC domains EXPLICITLY (driver preference order differs by lane).
#if defined(VK_EXT_calibrated_timestamps)
static int32_t caj_vk_calibration_read(int64_t* hostBeforeNs, int64_t* devTicks,
                                       int64_t* hostAfterNs, void* user) {
    (void) user;
    if (!g_xpu_vk.vkGetCalibratedTimestamps) return 0;
    if (g_xpu_vk.calPaired) {
        // The driver reads both clocks together; maxDeviation IS the sandwich.
        VkCalibratedTimestampInfoEXT infos[2];
        memset(infos, 0, sizeof(infos));
        infos[0].sType = VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_EXT;
        infos[0].timeDomain = VK_TIME_DOMAIN_DEVICE_EXT;
        infos[1].sType = VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_EXT;
        infos[1].timeDomain = VK_TIME_DOMAIN_CLOCK_MONOTONIC_EXT;
        uint64_t ts[2] = {0, 0};
        uint64_t maxDev = 0;
        if (g_xpu_vk.vkGetCalibratedTimestamps(g_xpu_vk.device, 2, infos, ts,
                                               &maxDev) != VK_SUCCESS)
            return 0;
        *devTicks = (int64_t) ts[0];
        *hostBeforeNs = (int64_t) ts[1] - (int64_t) maxDev;
        *hostAfterNs = (int64_t) ts[1] + (int64_t) maxDev;
        return 1;
    }
    // No CLOCK_MONOTONIC domain: read DEVICE alone, bracketed by our host clock.
    VkCalibratedTimestampInfoEXT info;
    memset(&info, 0, sizeof(info));
    info.sType = VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_EXT;
    info.timeDomain = VK_TIME_DOMAIN_DEVICE_EXT;
    uint64_t ts = 0;
    uint64_t maxDev = 0;
    const int64_t before = __cajeta_currentTimeNanos();
    if (g_xpu_vk.vkGetCalibratedTimestamps(g_xpu_vk.device, 1, &info, &ts,
                                           &maxDev) != VK_SUCCESS)
        return 0;
    const int64_t after = __cajeta_currentTimeNanos();
    if (!before || !after) return 0;
    *devTicks = (int64_t) ts;
    *hostBeforeNs = before;
    *hostAfterNs = after;
    return 1;
}
#endif

// What device creation actually enabled — readable so a test can assert it.
int32_t __cajeta_xpu_vk_has_host_query_reset(void) { return g_xpu_vk.hasHostQueryReset; }
int32_t __cajeta_xpu_vk_has_sync2(void)            { return g_xpu_vk.hasSync2; }
int32_t __cajeta_xpu_vk_has_calibrated_ts(void)    { return g_xpu_vk.hasCalibratedTs; }

// Device.freeMemoryBytes() on vulkan: over the device-local heaps, what the driver's
// budget still allows (budget less this process's usage, VK_EXT_memory_budget). 0 when
// the device has no budget query, which callers read as "cannot answer".
int64_t __cajeta_xpu_vk_free_memory_bytes(void) {
#if defined(VK_EXT_memory_budget)
    if (!g_xpu_vk.hasMemBudget) return 0;
    VkPhysicalDeviceMemoryBudgetPropertiesEXT budget;
    memset(&budget, 0, sizeof(budget));
    budget.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT;
    VkPhysicalDeviceMemoryProperties2 mp;
    memset(&mp, 0, sizeof(mp));
    mp.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2;
    mp.pNext = &budget;
    g_xpu_vk.getMemProps2(g_xpu_vk.phys, &mp);
    int64_t sum = 0;
    for (uint32_t i = 0; i < mp.memoryProperties.memoryHeapCount; ++i) {
        if (!(mp.memoryProperties.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT))
            continue;
        if (budget.heapBudget[i] > budget.heapUsage[i])
            sum += (int64_t) (budget.heapBudget[i] - budget.heapUsage[i]);
    }
    return sum;
#else
    return 0;
#endif
}

// (Re)calibrate the Vulkan clock domain; ~15 ppm of drift makes one-shot stale.
#define CAJ_VK_RECAL_INTERVAL_NS (5LL * 1000000000LL)

static void caj_vk_calibrate_now(int64_t hostNowNs) {
#if defined(VK_EXT_calibrated_timestamps)
    if (!g_xpu_vk.hasCalibratedTs || !__cajeta_prof_vk_timing_ok()) return;
    __cajeta_prof_clock_calibrate(CAJ_GPU_BACKEND_VULKAN, caj_vk_calibration_read,
                                  NULL, /*wantSamples=*/4, /*maxAttempts=*/16);
    g_xpu_vk.lastCalibrateNs = hostNowNs;
#else
    (void) hostNowNs;
#endif
}

#define CAJ_VK_BUF_KERNEL  0   // device-local when it can be, mapped only if that memory maps
#define CAJ_VK_BUF_STAGING 1   // mapped, HOST_CACHED preferred
#define CAJ_VK_BUF_MAPPED  2   // always mapped, device-local preferred
#define CAJ_VK_BAR_MAX_BUFFER (1ull << 20)   // the largest kernel buffer a small BAR window takes

// 1 when environment variable `name` is set to anything but "" or "0".
static int caj_vk_env_on(const char* name) {
    const char* v = getenv(name);
    return v && *v && strcmp(v, "0") != 0;
}

// 1 when the mappable device-local heap is under half the largest device-local heap (no Resizable BAR).
static int caj_vk_small_bar(void) {
    static int s_small = -1;
    if (s_small >= 0) return s_small;
    if (caj_vk_env_on("CAJETA_XPU_VK_SMALL_BAR")) return s_small = 1;
    VkDeviceSize bar = 0, vram = 0;
    for (uint32_t i = 0; i < g_xpu_vk.memProps.memoryTypeCount; ++i) {
        const VkMemoryPropertyFlags f = g_xpu_vk.memProps.memoryTypes[i].propertyFlags;
        const VkDeviceSize h = g_xpu_vk.memProps.memoryHeaps[g_xpu_vk.memProps.memoryTypes[i].heapIndex].size;
        if (!(f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) continue;
        if (h > vram) vram = h;
        if ((f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) && h > bar) bar = h;
    }
    return s_small = bar < vram / 2;
}

// Allocate a storage buffer of `kind` (CAJ_VK_BUF_*); 1-based table handle, 0 on failure.
static int64_t caj_vk_alloc_pref(uint64_t bytes, int kind) {
    if (bytes == 0) return 0;
    static int s_devlocal = -1, s_unmapped = -1;
    if (s_devlocal < 0)
        s_devlocal = getenv("CAJETA_XPU_VK_NODEVLOCAL") ? 0 : 1;
    if (s_unmapped < 0)
        s_unmapped = caj_vk_env_on("CAJETA_XPU_VK_UNMAPPED");
    VkBufferCreateInfo bci;
    memset(&bci, 0, sizeof(bci));
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.size = bytes;
    bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    caj_vk_buffer_sharing(&bci);
    VkBuffer buf = VK_NULL_HANDLE;
    if (g_xpu_vk.vkCreateBuffer(g_xpu_vk.device, &bci, NULL, &buf) != VK_SUCCESS) {
        fprintf(stderr, "cajeta.xpu.vulkan: vkCreateBuffer FAILED (%llu bytes)\n",
                (unsigned long long) bytes);
        return 0;
    }
    VkMemoryRequirements req;
    memset(&req, 0, sizeof(req));
    g_xpu_vk.vkGetBufferMemoryRequirements(g_xpu_vk.device, buf, &req);
    VkMemoryPropertyFlags chain[4];
    int nchain = 0;
    const int skipBar = kind == CAJ_VK_BUF_KERNEL &&
                        (s_unmapped || (bytes > CAJ_VK_BAR_MAX_BUFFER && caj_vk_small_bar()));
    if (kind != CAJ_VK_BUF_STAGING && s_devlocal && !skipBar)
        chain[nchain++] = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                          VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    if (kind == CAJ_VK_BUF_KERNEL && s_devlocal)
        chain[nchain++] = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    chain[nchain++] = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                      VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                      VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    chain[nchain++] = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                      VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    int mtPicked = -1;
    for (int ci = 0; ci < nchain && mem == VK_NULL_HANDLE; ++ci) {
        int mt = cajeta_xpu_vk_find_memory_type(req.memoryTypeBits, chain[ci]);
        if (mt < 0) continue;
        VkMemoryAllocateInfo mai;
        memset(&mai, 0, sizeof(mai));
        mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        mai.allocationSize = req.size;
        mai.memoryTypeIndex = (uint32_t) mt;
        if (g_xpu_vk.vkAllocateMemory(g_xpu_vk.device, &mai, NULL, &mem)
                == VK_SUCCESS)
            mtPicked = mt;
        else
            mem = VK_NULL_HANDLE;   // budget miss: try the next tier
    }
    if (mem == VK_NULL_HANDLE) {
        fprintf(stderr, "cajeta.xpu.vulkan: vkAllocateMemory FAILED in every "
                "memory tier (%llu bytes)\n", (unsigned long long) req.size);
        g_xpu_vk.vkDestroyBuffer(g_xpu_vk.device, buf, NULL);
        return 0;
    }
    const VkMemoryPropertyFlags pickedFlags =
        g_xpu_vk.memProps.memoryTypes[mtPicked].propertyFlags;
    int hostCached = (pickedFlags & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) != 0;
    const int mappable = (pickedFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0;
    static int s_allocLog = -1;
    if (s_allocLog < 0) s_allocLog = getenv("CAJETA_XPU_VK_ALLOC_LOG") ? 1 : 0;
    if (s_allocLog) {
        const uint32_t heap = g_xpu_vk.memProps.memoryTypes[mtPicked].heapIndex;
        fprintf(stderr, "cajeta.xpu.vulkan: %s %llu B -> memory type %d (device-local %d, mapped %d, "
                "host-cached %d), heap %u of %llu B\n",
                kind == CAJ_VK_BUF_KERNEL ? "kernel" : kind == CAJ_VK_BUF_STAGING ? "staging" : "runtime",
                (unsigned long long) bytes, mtPicked,
                (pickedFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0, mappable, hostCached,
                heap, (unsigned long long) g_xpu_vk.memProps.memoryHeaps[heap].size);
    }
    if (g_xpu_vk.vkBindBufferMemory(g_xpu_vk.device, buf, mem, 0) != VK_SUCCESS) {
        g_xpu_vk.vkFreeMemory(g_xpu_vk.device, mem, NULL);   // L5: don't leave a
        g_xpu_vk.vkDestroyBuffer(g_xpu_vk.device, buf, NULL);// live unbacked slot
        return 0;
    }
    void* mapped = NULL;
    if (mappable && g_xpu_vk.vkMapMemory(g_xpu_vk.device, mem, 0, VK_WHOLE_SIZE, 0, &mapped)
            != VK_SUCCESS) {
        g_xpu_vk.vkFreeMemory(g_xpu_vk.device, mem, NULL);
        g_xpu_vk.vkDestroyBuffer(g_xpu_vk.device, buf, NULL);
        return 0;
    }
    pthread_mutex_lock(&g_xpu_vk_submit_mu);   // g_vk_bufs table RMW
    int slot = caj_vk_find_dead_slot();
    if (slot < 0) {
        if (g_vk_buf_count >= CAJETA_VK_MAX_BUFFERS) {
            pthread_mutex_unlock(&g_xpu_vk_submit_mu);
            fprintf(stderr, "cajeta.xpu.vulkan: buffer table FULL "
                    "(%d) — %llu-byte alloc dropped\n",
                    CAJETA_VK_MAX_BUFFERS, (unsigned long long) bytes);
            g_xpu_vk.vkUnmapMemory(g_xpu_vk.device, mem);
            g_xpu_vk.vkFreeMemory(g_xpu_vk.device, mem, NULL);
            g_xpu_vk.vkDestroyBuffer(g_xpu_vk.device, buf, NULL);
            return 0;
        }
        slot = g_vk_buf_count++;
    }
    g_vk_bufs[slot].buffer = buf;
    g_vk_bufs[slot].memory = mem;
    g_vk_bufs[slot].mapped = mapped;
    g_vk_bufs[slot].size = bytes;
    g_vk_bufs[slot].live = 1;
    g_vk_bufs[slot].is_view = 0;        // an owner, not a slice view
    g_vk_bufs[slot].view_offset = 0;
    g_vk_bufs[slot].host_cached = hostCached;
    pthread_mutex_unlock(&g_xpu_vk_submit_mu);
    return (int64_t) (slot + 1);
}
static int64_t cajeta_xpu_vk_alloc(uint64_t bytes) {
    return caj_vk_alloc_pref(bytes, CAJ_VK_BUF_KERNEL);
}

// Buffer.slice: the handle is a table index, so the offset cannot be folded in.
// A VIEW slot borrows the parent's buffer/memory and records the offset; freeing a
// view clears the slot only.
static int64_t cajeta_xpu_vk_slice(int64_t parent, uint64_t byteOffset) {
    pthread_mutex_lock(&g_xpu_vk_submit_mu);
    struct cajeta_vk_buf* p = (parent > 0 && parent <= g_vk_buf_count &&
                               g_vk_bufs[parent - 1].live)
                                  ? &g_vk_bufs[parent - 1] : NULL;
    if (!p) { pthread_mutex_unlock(&g_xpu_vk_submit_mu); return 0; }
    VkDeviceSize base_off = p->view_offset + (VkDeviceSize) byteOffset;
    int slot = caj_vk_find_dead_slot();
    if (slot < 0) {
        if (g_vk_buf_count >= CAJETA_VK_MAX_BUFFERS) {
            pthread_mutex_unlock(&g_xpu_vk_submit_mu); return 0;
        }
        slot = g_vk_buf_count++;
    }
    g_vk_bufs[slot].buffer = p->buffer;          // borrowed, not owned
    g_vk_bufs[slot].memory = p->memory;
    g_vk_bufs[slot].mapped = p->mapped ? (void*) ((char*) p->mapped + base_off)
                                       : NULL;
    g_vk_bufs[slot].size = (p->size > base_off) ? p->size - base_off : 0;
    g_vk_bufs[slot].live = 1;
    g_vk_bufs[slot].is_view = 1;
    g_vk_bufs[slot].view_offset = base_off;
    g_vk_bufs[slot].host_cached = p->host_cached;
    pthread_mutex_unlock(&g_xpu_vk_submit_mu);
    return (int64_t) (slot + 1);
}

// These take the recursive mutex, so vk_launch can call them while holding it.
static struct cajeta_vk_buf* cajeta_xpu_vk_rec(int64_t handle) {
    pthread_mutex_lock(&g_xpu_vk_submit_mu);
    struct cajeta_vk_buf* r = NULL;
    if (handle > 0 && handle <= g_vk_buf_count && g_vk_bufs[handle - 1].live)
        r = &g_vk_bufs[handle - 1];
    pthread_mutex_unlock(&g_xpu_vk_submit_mu);
    return r;
}
static void* cajeta_xpu_vk_mapped(int64_t handle) {
    pthread_mutex_lock(&g_xpu_vk_submit_mu);
    struct cajeta_vk_buf* r = cajeta_xpu_vk_rec(handle);
    void* m = r ? r->mapped : NULL;
    pthread_mutex_unlock(&g_xpu_vk_submit_mu);
    return m;
}
// ---- Deferred batch submission state (HIP-stream parity) -------------------
// NoSync dispatches record into ONE command buffer, submitted at the points that
// need results: KernelStream.sync, or a host read/write of a touched buffer.
struct caj_vk_dpool { VkDescriptorPool pool; };
#define CAJ_VK_BATCH_POOLS 64
// One command-buffer ring slot: its chunk's fence, descriptor pools and scalar-arena end.
struct caj_vk_ring_slot {
    VkFence fence;
    int inflight;                  // submitted, not yet reclaimed
    uint64_t scalarEnd;            // scalar arena position when its chunk was submitted
    struct caj_vk_dpool pools[CAJ_VK_BATCH_POOLS];
    int npools, poolCursor;
};
#define CAJ_VK_BOUND_SLOTS 8192
#define CAJ_VK_PENDING_FREES 16384
#define CAJ_VK_PENDING_SAMPLERS 256
// Chunked submission every CAJ_VK_CHUNK_DISPATCHES, so no single submit trips RADV's
// hang detection. Chunks fly fenceless; the flush's final submit carries the fence.
#define CAJ_VK_BATCH_CMDS 32
// The cadence measured best on the 8B (vulkan-batch-pipelining 5.3.1): the device
// starts after 8 recorded dispatches, then the chunks double up to 128 a submit.
#define CAJ_VK_CHUNK_DISPATCHES 128
#define CAJ_VK_FIRST_CHUNK_DISPATCHES 8
#define CAJ_VK_CHUNK_RAMP 2
// Past the first chunk, an open chunk of at least this many dispatches goes at once when the
// device has finished every chunk handed to it, so a host slower than the device keeps it fed.
#define CAJ_VK_ADAPT_MIN 4
static struct {
    int open;                      // recording?
    int inited;                    // cmds/fence created?
    unsigned dispatches;           // recorded in the open batch (all chunks)
    unsigned chunkDispatches;      // recorded in the open chunk
    unsigned chunksFlown;          // fenceless submits since last flush
    unsigned firstChunk, chunk;   // dispatches before the first submit, and per chunk after it (0 = at flush)
    unsigned ramp;                 // growth factor of each chunk after the first, up to chunk (0 = fixed)
    int adapt;                     // submit the open chunk early when the device is idle
    int lastSlot;                  // ring index of the last chunk submitted (-1 = none this batch)
    int cur;                       // ring index of the open command buffer
    VkCommandBuffer cmds[CAJ_VK_BATCH_CMDS];
    VkFence fence;                 // the flush's final submit
    struct caj_vk_ring_slot slot[CAJ_VK_BATCH_CMDS];
    // Open-addressing set of VkBuffer handles the open batch references.
    void* bound[CAJ_VK_BOUND_SLOTS];
    uint64_t boundWriteSeq[CAJ_VK_BOUND_SLOTS];   // the last dispatch (sequence) writing it
    uint64_t boundTouchSeq[CAJ_VK_BOUND_SLOTS];   // the last dispatch reading or writing it
    unsigned nbound;
    int boundOverflow;
    int chunkHasEvent;             // the open chunk carries an event's set command
    int64_t pendingFree[CAJ_VK_PENDING_FREES];
    int npendingFree;
    int64_t pendingView[CAJ_VK_PENDING_FREES];   // view slots released once the batch lands
    int npendingView;
    int64_t pendingSampler[CAJ_VK_PENDING_SAMPLERS];
    int npendingSampler;
} g_vk_batch;
// Dispatches recorded into batches, ever, and the sequence every dispatch at or before
// which has completed (a flush, or an awaited event): a host read of a buffer whose last
// write is at or before it needs no flush (vulkan-batch-pipelining Unit 4, spec 5.3).
static uint64_t g_vk_dispatch_seq;
static uint64_t g_vk_awaited_seq;

// In-stream profiler brackets (vulkan-batch-pipelining Unit 2): one timestamp query pool
// per ring slot, two queries a dispatch, read by availability after the fence that
// covers the slot's chunk; the launch ids wait here until then.
#define CAJ_VK_PROF_CHUNK_MAX 256
struct caj_vk_prof_slot {
    VkQueryPool pool;
    int64_t ids[CAJ_VK_PROF_CHUNK_MAX];
    unsigned n;
};
static struct {
    struct caj_vk_prof_slot slot[CAJ_VK_BATCH_CMDS];
    int ready;   // 0 untried, 1 pools exist, -1 refused
} g_vk_bprof;

int64_t __cajeta_prof_gpu_pending_host_launch(int64_t launchId);
int64_t __cajeta_prof_clock_dispersion_cap(void);

// The pools, made once; 0 when the device cannot time or a pool was refused.
static int caj_vk_bprof_ready(void) {
    if (g_vk_bprof.ready != 0) return g_vk_bprof.ready > 0;
    if (!__cajeta_prof_vk_timing_ok() || !g_xpu_vk.vkCreateQueryPool
            || !g_xpu_vk.vkCmdWriteTimestamp || !g_xpu_vk.vkGetQueryPoolResults) {
        g_vk_bprof.ready = -1;
        return 0;
    }
    for (int i = 0; i < CAJ_VK_BATCH_CMDS; ++i) {
        VkQueryPoolCreateInfo qpci;
        memset(&qpci, 0, sizeof(qpci));
        qpci.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
        qpci.queryType = VK_QUERY_TYPE_TIMESTAMP;
        qpci.queryCount = 2 * CAJ_VK_PROF_CHUNK_MAX;
        if (g_xpu_vk.vkCreateQueryPool(g_xpu_vk.device, &qpci, NULL,
                                       &g_vk_bprof.slot[i].pool) != VK_SUCCESS) {
            g_vk_bprof.ready = -1;
            return 0;
        }
        g_vk_bprof.slot[i].n = 0;
#if defined(VK_VERSION_1_2)
        if (g_xpu_vk.hasHostQueryReset)
            g_xpu_vk.vkResetQueryPool(g_xpu_vk.device, g_vk_bprof.slot[i].pool, 0,
                                      2 * CAJ_VK_PROF_CHUNK_MAX);
#endif
    }
    g_vk_bprof.ready = 1;
    return 1;
}

// After a fence wait: read every pending slot's brackets and resolve the launches at
// EVENT tier; an unavailable pair leaves its launch parked (host tier at collect). One
// fence covers every pending chunk, so the chunks are placed together: without a clock
// mapping the durations chain back from the fence (flagged UNCORRELATED); with one, the
// whole set is translated into [first launch, fence] within the dispersion cap, as the
// eager bracket does for a single dispatch.
// `only` >= 0 collects that ring slot alone; sets are placed once a ring's worth is
// collected (or at a flush), so the placement sees the same span of launches as a wrap.
static void caj_vk_bprof_resolve(int64_t fenceNs, int only) {
    if (g_vk_bprof.ready <= 0) return;
    const char* faultEnv = getenv("CAJETA_XPU_FAULT");   // per resolve: a test flips it
    const int fault = (faultEnv && strstr(faultEnv, "vk-query-unavailable")) ? 1 : 0;
    const uint32_t bits = __cajeta_prof_vk_valid_bits();
    const int mapped = bits >= 64 && __cajeta_prof_clock_valid(CAJ_GPU_BACKEND_VULKAN);
    const double perTick = __cajeta_prof_clock_valid(CAJ_GPU_BACKEND_VULKAN)
        ? (__cajeta_prof_clock_period(CAJ_GPU_BACKEND_VULKAN)
           * (1.0 + __cajeta_prof_clock_drift_ppm(CAJ_GPU_BACKEND_VULKAN) * 1e-6))
        : (double) g_xpu_vk.tsPeriod;
    enum { MAXN = CAJ_VK_BATCH_CMDS * CAJ_VK_PROF_CHUNK_MAX };
    static int64_t ids[MAXN], startNs[MAXN], endNs[MAXN];
    static int32_t flags[MAXN];   // -1 = unavailable
    static uint64_t rr[4 * CAJ_VK_PROF_CHUNK_MAX];
    static int total = 0, collected = 0;
    for (int i = 0; i < CAJ_VK_BATCH_CMDS; ++i) {
        struct caj_vk_prof_slot* ps = &g_vk_bprof.slot[i];
        if (ps->n == 0 || (only >= 0 && i != only)) continue;
        const VkResult qr = g_xpu_vk.vkGetQueryPoolResults(
            g_xpu_vk.device, ps->pool, 0, 2 * ps->n, sizeof(uint64_t) * 4 * ps->n, rr,
            /*stride=*/2 * sizeof(uint64_t),
            VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
        for (unsigned k = 0; k < ps->n; ++k) {
            const uint64_t s0 = rr[4 * k], a0 = rr[4 * k + 1], e0 = rr[4 * k + 2], a1 = rr[4 * k + 3];
            ids[total] = ps->ids[k];
            flags[total] = -1;
            if (qr == VK_SUCCESS && !fault && a0 != 0 && a1 != 0) {
                flags[total] = __cajeta_prof_vk_note_span_ticks(s0, e0) | CAJETA_SPAN_INSTREAM;
                if (mapped) {
                    startNs[total] = __cajeta_prof_clock_to_host(CAJ_GPU_BACKEND_VULKAN, (int64_t) s0);
                    endNs[total] = __cajeta_prof_clock_to_host(CAJ_GPU_BACKEND_VULKAN, (int64_t) e0);
                } else {
                    endNs[total] = (int64_t) ((double) __cajeta_prof_vk_delta_ticks(s0, e0, bits) * perTick);
                    startNs[total] = 0;   // placed below
                    flags[total] |= CAJETA_SPAN_UNCORRELATED;
                }
            }
            total++;
        }
#if defined(VK_VERSION_1_2)
        if (g_xpu_vk.hasHostQueryReset)
            g_xpu_vk.vkResetQueryPool(g_xpu_vk.device, ps->pool, 0, 2 * ps->n);
#endif
        ps->n = 0;
        collected++;
    }
    if (only >= 0 && collected < CAJ_VK_BATCH_CMDS && total + CAJ_VK_PROF_CHUNK_MAX <= MAXN)
        return;
    collected = 0;
    if (total == 0) return;
    if (!mapped) {
        int64_t anchor = fenceNs;
        for (int k = total - 1; k >= 0; --k) {
            if (flags[k] < 0) continue;
            const int64_t dur = endNs[k];
            endNs[k] = anchor;
            startNs[k] = anchor - dur;
            anchor = startNs[k];
        }
    } else {
        int first = -1, last = -1;
        for (int k = 0; k < total; ++k) {
            if (flags[k] < 0) continue;
            if (first < 0) first = k;
            last = k;
        }
        if (first >= 0) {
            const int64_t lo = __cajeta_prof_gpu_pending_host_launch(ids[first]);
            const int64_t slack = __cajeta_prof_clock_dispersion_cap();
            int64_t shift = 0;
            if (lo > 0 && startNs[first] < lo) shift = lo - startNs[first];
            else if (endNs[last] > fenceNs) shift = fenceNs - endNs[last];
            // Moved more than the fit's stated uncertainty: the placement is a correction,
            // not a measurement, and the spans say so. A set that cannot fit stays put.
            const int fits = lo <= 0 || endNs[last] + shift <= fenceNs;
            if (getenv("CAJETA_XPU_VK_SYNC_LOG"))
                fprintf(stderr, "cajeta.xpu.vulkan: bprof %d spans, shift %lld ns (cap %lld), "
                        "fence - last end %lld ns%s\n", total, (long long) shift,
                        (long long) slack, (long long) (fenceNs - endNs[last]),
                        fits ? "" : ", does not fit");
            if (shift != 0 && fits) {
                const int beyond = shift > slack || shift < -slack;
                for (int k = 0; k < total; ++k) {
                    if (flags[k] < 0) continue;
                    startNs[k] += shift;
                    endNs[k] += shift;
                    if (beyond) flags[k] |= CAJETA_SPAN_UNCORRELATED;
                }
            }
        }
    }
    for (int k = 0; k < total; ++k) {
        if (flags[k] < 0) { __cajeta_prof_vk_note_unavailable(); continue; }
        if (__cajeta_prof_gpu_resolve_dispatch_flags(ids[k], startNs[k], endNs[k],
                                                     CAJETA_PROF_TIER_EVENT, flags[k]))
            __cajeta_prof_vk_note_resolved();
    }
    total = 0;
}

static void cajeta_xpu_vk_flush(void);          // defined with the launch path
static void cajeta_xpu_vk_free_now(int64_t handle);

static void caj_vk_bound_note(void* buf) {
    if (!buf || g_vk_batch.boundOverflow) return;
    if (g_vk_batch.nbound > (CAJ_VK_BOUND_SLOTS * 3u) / 4u) {
        g_vk_batch.boundOverflow = 1;
        return;
    }
    size_t h = ((size_t) buf >> 4) % CAJ_VK_BOUND_SLOTS;
    while (g_vk_batch.bound[h]) {
        if (g_vk_batch.bound[h] == buf) return;
        h = (h + 1) % CAJ_VK_BOUND_SLOTS;
    }
    g_vk_batch.bound[h] = buf;
    g_vk_batch.nbound++;
}
// Note that dispatch `seq` (the open batch) touches `buf`, writing it when `write`.
static void caj_vk_bound_note_touch(void* buf, uint64_t seq, int write) {
    if (!buf || g_vk_batch.boundOverflow) return;
    caj_vk_bound_note(buf);
    if (g_vk_batch.boundOverflow) return;
    size_t h = ((size_t) buf >> 4) % CAJ_VK_BOUND_SLOTS;
    while (g_vk_batch.bound[h]) {
        if (g_vk_batch.bound[h] == buf) {
            g_vk_batch.boundTouchSeq[h] = seq;
            if (write) g_vk_batch.boundWriteSeq[h] = seq;
            return;
        }
        h = (h + 1) % CAJ_VK_BOUND_SLOTS;
    }
}
// The sequence of the open batch's last write to (or, `touch`, any use of) `buf`: 0 when
// none, UINT64_MAX when the set overflowed and nothing is known.
static uint64_t caj_vk_bound_seq(void* buf, int touch) {
    if (!buf) return 0;
    if (g_vk_batch.boundOverflow) return UINT64_MAX;
    size_t h = ((size_t) buf >> 4) % CAJ_VK_BOUND_SLOTS;
    while (g_vk_batch.bound[h]) {
        if (g_vk_batch.bound[h] == buf)
            return touch ? g_vk_batch.boundTouchSeq[h] : g_vk_batch.boundWriteSeq[h];
        h = (h + 1) % CAJ_VK_BOUND_SLOTS;
    }
    return 0;
}
static int caj_vk_bound_has(void* buf) {
    if (!buf) return 0;
    if (g_vk_batch.boundOverflow) return 1;
    size_t h = ((size_t) buf >> 4) % CAJ_VK_BOUND_SLOTS;
    while (g_vk_batch.bound[h]) {
        if (g_vk_batch.bound[h] == buf) return 1;
        h = (h + 1) % CAJ_VK_BOUND_SLOTS;
    }
    return 0;
}

// The host is about to READ (`write` 0) or WRITE `handle`'s storage. The open batch lands
// only when a dispatch not yet known complete (past the last awaited event) writes the
// buffer (a read) or touches it at all (a write) (spec 5.3).
static void cajeta_xpu_vk_note_host_access(int64_t handle, int write) {
    if (!g_vk_batch.open) return;
    pthread_mutex_lock(&g_xpu_vk_submit_mu);
    struct cajeta_vk_buf* r = cajeta_xpu_vk_rec(handle);
    if (r && g_vk_batch.open
            && caj_vk_bound_seq((void*) r->buffer, write) > g_vk_awaited_seq)
        cajeta_xpu_vk_flush();
    pthread_mutex_unlock(&g_xpu_vk_submit_mu);
}

// ---- Scalar-argument arena -------------------------------------------------
// One persistent mapped arena, bump-allocated in 256-byte view slots, instead of a
// VkBuffer + map per scalar argument; begin_launch() rewinds it when nothing reads it
// (no open batch, since eager launches wait, and no launch between begin and end), and
// flushes when headroom is short.
#define CAJ_VK_SCALAR_ARENA_BYTES (16ull * 1024u * 1024u)
#define CAJ_VK_SCALAR_SLOT 256u
// `cur` and `retired` are monotonic positions: the bytes between them are in flight.
static struct { int64_t handle; uint64_t cur, retired; int staging; } g_vk_scalar_arena;

// Reclaim ring slot `i`: wait its chunk's fence if in flight, then free its sets and arena bytes.
static void caj_vk_ring_reclaim(int i) {
    struct caj_vk_ring_slot* sl = &g_vk_batch.slot[i];
    if (sl->inflight) {
        if (g_xpu_vk.vkGetFenceStatus(g_xpu_vk.device, sl->fence) != VK_SUCCESS) {
            const int64_t waitStart = __cajeta_currentTimeNanos();
            g_xpu_vk.vkWaitForFences(g_xpu_vk.device, 1, &sl->fence, VK_TRUE, ~0ull);
            __cajeta_prof_vk_note_wait(0, waitStart, __cajeta_currentTimeNanos());
        }
        g_xpu_vk.vkResetFences(g_xpu_vk.device, 1, &sl->fence);
        caj_vk_bprof_resolve(__cajeta_currentTimeNanos(), i);
        g_vk_scalar_arena.retired = sl->scalarEnd;
        sl->inflight = 0;
    }
    for (int k = 0; k < sl->npools; ++k)
        g_xpu_vk.vkResetDescriptorPool(g_xpu_vk.device, sl->pools[k].pool, 0);
    sl->poolCursor = 0;
}

// Reclaim the oldest slot in flight; 0 when none is.
static int caj_vk_ring_reclaim_oldest(void) {
    for (int k = 1; k < CAJ_VK_BATCH_CMDS; ++k) {
        const int i = (g_vk_batch.cur + k) % CAJ_VK_BATCH_CMDS;
        if (g_vk_batch.slot[i].inflight) { caj_vk_ring_reclaim(i); return 1; }
    }
    return 0;
}

static int caj_vk_arena_short(void) {
    return g_vk_scalar_arena.cur + 64ull * CAJ_VK_SCALAR_SLOT - g_vk_scalar_arena.retired
        > CAJ_VK_SCALAR_ARENA_BYTES;
}

static void cajeta_xpu_vk_scalar_begin_launch(void) {
    pthread_mutex_lock(&g_xpu_vk_submit_mu);
    if (!g_vk_batch.open && g_vk_scalar_arena.staging == 0) {
        g_vk_scalar_arena.cur = 0;
        g_vk_scalar_arena.retired = 0;
    } else if (g_vk_scalar_arena.handle && caj_vk_arena_short()) {
        while (caj_vk_arena_short() && caj_vk_ring_reclaim_oldest()) {}
        if (caj_vk_arena_short()) cajeta_xpu_vk_flush();   // the open chunk alone fills it
    }
    g_vk_scalar_arena.staging++;
    pthread_mutex_unlock(&g_xpu_vk_submit_mu);
}
// The launch begun by begin_launch() is recorded, dispatched or abandoned.
static void cajeta_xpu_vk_scalar_end_launch(void) {
    pthread_mutex_lock(&g_xpu_vk_submit_mu);
    if (g_vk_scalar_arena.staging > 0) g_vk_scalar_arena.staging--;
    pthread_mutex_unlock(&g_xpu_vk_submit_mu);
}
static int64_t cajeta_xpu_vk_scalar_push(const void* p, uint32_t sz) {
    pthread_mutex_lock(&g_xpu_vk_submit_mu);
    if (!g_vk_scalar_arena.handle) {
        g_vk_scalar_arena.handle =
            caj_vk_alloc_pref(CAJ_VK_SCALAR_ARENA_BYTES, CAJ_VK_BUF_MAPPED);
        g_vk_scalar_arena.cur = 0;
        g_vk_scalar_arena.retired = 0;
    }
    int64_t v = 0;
    if (g_vk_scalar_arena.handle && sz <= CAJ_VK_SCALAR_SLOT &&
        g_vk_scalar_arena.cur + CAJ_VK_SCALAR_SLOT - g_vk_scalar_arena.retired
            <= CAJ_VK_SCALAR_ARENA_BYTES) {
        v = cajeta_xpu_vk_slice(g_vk_scalar_arena.handle,
                                g_vk_scalar_arena.cur % CAJ_VK_SCALAR_ARENA_BYTES);
        if (v) {
            void* m = cajeta_xpu_vk_mapped(v);
            if (m) memcpy(m, p, sz);
            g_vk_scalar_arena.cur += CAJ_VK_SCALAR_SLOT;
        }
    }
    pthread_mutex_unlock(&g_xpu_vk_submit_mu);
    return v;
}

// One buffer copy on `queue`, waited on `fence` when given, else on the queue going idle;
// caller holds g_xpu_vk_submit_mu. 1 on success.
static int caj_vk_copy_on(VkQueue queue, VkFence fence, VkBuffer src, VkDeviceSize srcOff,
                          VkBuffer dst, VkDeviceSize dstOff, VkDeviceSize bytes) {
    const VkCommandPool pool = queue == g_xpu_vk.queue ? g_xpu_vk.cmdPool : g_xpu_vk.readPool;
    VkCommandBufferAllocateInfo cbai;
    memset(&cbai, 0, sizeof(cbai));
    cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbai.commandPool = pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    if (g_xpu_vk.vkAllocateCommandBuffers(g_xpu_vk.device, &cbai, &cmd) != VK_SUCCESS) return 0;
    VkCommandBufferBeginInfo cbbi;
    memset(&cbbi, 0, sizeof(cbbi));
    cbbi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    g_xpu_vk.vkBeginCommandBuffer(cmd, &cbbi);
    VkMemoryBarrier mb;
    memset(&mb, 0, sizeof(mb));
    mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    mb.srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                       VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_HOST_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    g_xpu_vk.vkCmdPipelineBarrier(cmd,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_HOST_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    VkBufferCopy region;
    region.srcOffset = srcOff;
    region.dstOffset = dstOff;
    region.size = bytes;
    g_xpu_vk.vkCmdCopyBuffer(cmd, src, dst, 1, &region);
    mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                       VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_HOST_READ_BIT;
    g_xpu_vk.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_HOST_BIT,
        0, 1, &mb, 0, NULL, 0, NULL);
    g_xpu_vk.vkEndCommandBuffer(cmd);
    VkSubmitInfo si;
    memset(&si, 0, sizeof(si));
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    int ok = 0;
    if (g_xpu_vk.vkQueueSubmit(queue, 1, &si, fence) == VK_SUCCESS) {
        if (fence) {
            ok = g_xpu_vk.vkWaitForFences(g_xpu_vk.device, 1, &fence, VK_TRUE, ~0ull) == VK_SUCCESS;
            g_xpu_vk.vkResetFences(g_xpu_vk.device, 1, &fence);
        } else {
            g_xpu_vk.vkQueueWaitIdle(queue);
            ok = 1;
        }
    }
    g_xpu_vk.vkFreeCommandBuffers(g_xpu_vk.device, pool, 1, &cmd);
    return ok;
}
// Copy on the main queue, ordered after every submitted dispatch.
static int caj_vk_copy_now(VkBuffer src, VkDeviceSize srcOff, VkBuffer dst, VkDeviceSize dstOff,
                           VkDeviceSize bytes) {
    return caj_vk_copy_on(g_xpu_vk.queue, VK_NULL_HANDLE, src, srcOff, dst, dstOff, bytes);
}

// The read queue and its fence, or 0: the caller has ordered the read after the buffer's
// writers, so the copy need not queue behind later work (16.2.4.2). Under the submit lock.
static int caj_vk_read_queue(VkFence* fence) {
    static int s_off = -1;
    static VkFence s_fence = VK_NULL_HANDLE;
    if (s_off < 0) {
        const char* e = getenv("CAJETA_XPU_VK_READ_QUEUE");
        s_off = e && strcmp(e, "0") == 0;
    }
    if (s_off || !g_xpu_vk.readQueue) return 0;
    if (!s_fence) {
        VkFenceCreateInfo fci;
        memset(&fci, 0, sizeof(fci));
        fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        if (g_xpu_vk.vkCreateFence(g_xpu_vk.device, &fci, NULL, &s_fence) != VK_SUCCESS) return 0;
    }
    *fence = s_fence;
    return 1;
}

// Write `bytes` from host memory at `byteOffset` into the buffer: a memcpy into a mapping,
// else through persistent staging and a queue copy.
static int64_t g_vk_write_staging = 0;
static uint64_t g_vk_write_staging_size = 0;
static void cajeta_xpu_vk_free_now(int64_t handle);
static void cajeta_xpu_vk_write(int64_t handle, const void* src, uint64_t byteOffset, uint64_t bytes) {
    pthread_mutex_lock(&g_xpu_vk_submit_mu);
    struct cajeta_vk_buf* r = cajeta_xpu_vk_rec(handle);
    if (!r || !src || bytes == 0 || byteOffset >= r->size) {
        pthread_mutex_unlock(&g_xpu_vk_submit_mu);
        return;
    }
    if (bytes > r->size - byteOffset) bytes = r->size - byteOffset;
    if (r->mapped) {
        memcpy((char*) r->mapped + byteOffset, src, (size_t) bytes);
        pthread_mutex_unlock(&g_xpu_vk_submit_mu);
        return;
    }
    if (g_vk_write_staging_size < bytes) {
        if (g_vk_write_staging) cajeta_xpu_vk_free_now(g_vk_write_staging);
        g_vk_write_staging = caj_vk_alloc_pref(bytes, CAJ_VK_BUF_STAGING);
        g_vk_write_staging_size = g_vk_write_staging ? bytes : 0;
    }
    struct cajeta_vk_buf* sb = g_vk_write_staging ? cajeta_xpu_vk_rec(g_vk_write_staging) : NULL;
    r = cajeta_xpu_vk_rec(handle);
    if (sb && sb->mapped && r) {
        memcpy(sb->mapped, src, (size_t) bytes);
        if (!caj_vk_copy_now(sb->buffer, 0, r->buffer, r->view_offset + byteOffset, bytes))
            fprintf(stderr, "cajeta.xpu.vulkan: staged write of %llu B FAILED\n", (unsigned long long) bytes);
    } else {
        fprintf(stderr, "cajeta.xpu.vulkan: no staging for a %llu B write\n", (unsigned long long) bytes);
    }
    pthread_mutex_unlock(&g_xpu_vk_submit_mu);
}

// Read `bytes` into host memory; a write-combined mapping reads at ~100 MB/s, so it
// is GPU-copied into persistent HOST_CACHED staging first.
static int64_t g_vk_read_staging = 0;
static uint64_t g_vk_read_staging_size = 0;
static void cajeta_xpu_vk_read(int64_t handle, void* dst, uint64_t bytes) {
    static int s_readLog = -1;
    if (s_readLog < 0) s_readLog = getenv("CAJETA_XPU_VK_READ_LOG") ? 1 : 0;
    struct cajeta_vk_buf* r = cajeta_xpu_vk_rec(handle);
    if (!r || !dst || bytes == 0) return;
    if (bytes > r->size) bytes = r->size;
    // A write-combined mapping reads slowly, but a few bytes (a token slot) cost less
    // than a staged copy, which also waits for every submitted chunk (Unit 4).
    if (r->mapped && (r->host_cached || bytes <= 4096)) {
        struct timespec t0, t1;
        if (s_readLog) clock_gettime(CLOCK_MONOTONIC, &t0);
        memcpy(dst, r->mapped, (size_t) bytes);
        if (s_readLog) {
            clock_gettime(CLOCK_MONOTONIC, &t1);
            fprintf(stderr, "vk-read: cached-direct %llu B %.1f us\n",
                    (unsigned long long) bytes,
                    (t1.tv_sec - t0.tv_sec) * 1e6 +
                        (t1.tv_nsec - t0.tv_nsec) * 1e-3);
        }
        return;
    }
    struct timespec ts0, ts1, ts2;
    if (s_readLog) clock_gettime(CLOCK_MONOTONIC, &ts0);
    pthread_mutex_lock(&g_xpu_vk_submit_mu);
    if (g_vk_read_staging_size < bytes) {
        if (g_vk_read_staging) cajeta_xpu_vk_free_now(g_vk_read_staging);
        g_vk_read_staging = caj_vk_alloc_pref(bytes, CAJ_VK_BUF_STAGING);
        g_vk_read_staging_size = g_vk_read_staging ? bytes : 0;
    }
    struct cajeta_vk_buf* sb =
        g_vk_read_staging ? cajeta_xpu_vk_rec(g_vk_read_staging) : NULL;
    VkFence rf = VK_NULL_HANDLE;
    int copied = sb && (caj_vk_read_queue(&rf)
        ? caj_vk_copy_on(g_xpu_vk.readQueue, rf, r->buffer, r->view_offset, sb->buffer, 0, bytes)
        : caj_vk_copy_now(r->buffer, r->view_offset, sb->buffer, 0, bytes));
    pthread_mutex_unlock(&g_xpu_vk_submit_mu);
    if (s_readLog) clock_gettime(CLOCK_MONOTONIC, &ts1);
    if (copied && sb->mapped)
        memcpy(dst, sb->mapped, (size_t) bytes);
    else if (r->mapped)
        memcpy(dst, r->mapped, (size_t) bytes);   // slow but correct fallback
    if (s_readLog) {
        clock_gettime(CLOCK_MONOTONIC, &ts2);
        fprintf(stderr, "vk-read: %s %llu B gpu-copy %.1f us memcpy %.1f us "
                "(staging cached=%d)\n",
                copied ? "staged" : "FALLBACK", (unsigned long long) bytes,
                (ts1.tv_sec - ts0.tv_sec) * 1e6 +
                    (ts1.tv_nsec - ts0.tv_nsec) * 1e-3,
                (ts2.tv_sec - ts1.tv_sec) * 1e6 +
                    (ts2.tv_nsec - ts1.tv_nsec) * 1e-3,
                sb ? sb->host_cached : -1);
    }
}

static void cajeta_xpu_vk_free(int64_t handle) {
    pthread_mutex_lock(&g_xpu_vk_submit_mu);
    // A recorded-but-unexecuted dispatch may hold this buffer in a baked descriptor
    // set: park the handle (the slot stays live) until the batch lands. A view owns nothing.
    struct cajeta_vk_buf* fr = cajeta_xpu_vk_rec(handle);
    if (g_vk_batch.open && !(fr && fr->is_view)) {
        if (g_vk_batch.npendingFree < CAJ_VK_PENDING_FREES) {
            g_vk_batch.pendingFree[g_vk_batch.npendingFree++] = handle;
            pthread_mutex_unlock(&g_xpu_vk_submit_mu);
            return;
        }
        cajeta_xpu_vk_flush();   // backstop: land the batch, then free now
    }
    cajeta_xpu_vk_free_now(handle);
    pthread_mutex_unlock(&g_xpu_vk_submit_mu);
}
static void cajeta_xpu_vk_free_now(int64_t handle) {
    pthread_mutex_lock(&g_xpu_vk_submit_mu);
    struct cajeta_vk_buf* r = cajeta_xpu_vk_rec(handle);
    if (r) {
        caj_vk_slot_died((int) (handle - 1));
        if (r->is_view) {
            // A view borrows the parent's buffer/memory: clear the slot only.
            r->live = 0; r->mapped = NULL; r->buffer = VK_NULL_HANDLE;
            r->memory = VK_NULL_HANDLE; r->is_view = 0; r->view_offset = 0;
        } else {
            if (r->mapped) g_xpu_vk.vkUnmapMemory(g_xpu_vk.device, r->memory);
            if (r->buffer) g_xpu_vk.vkDestroyBuffer(g_xpu_vk.device, r->buffer, NULL);
            if (r->memory) g_xpu_vk.vkFreeMemory(g_xpu_vk.device, r->memory, NULL);
            r->live = 0; r->mapped = NULL; r->buffer = VK_NULL_HANDLE;
            r->memory = VK_NULL_HANDLE;
        }
    }
    pthread_mutex_unlock(&g_xpu_vk_submit_mu);
}

// Release a slice VIEW's table slot; guarded on is_view, since nothing else owns one.
static void cajeta_xpu_vk_view_release_now(int64_t handle) {
    struct cajeta_vk_buf* r = cajeta_xpu_vk_rec(handle);
    if (r && r->is_view) {
        caj_vk_slot_died((int) (handle - 1));
        r->live = 0; r->mapped = NULL; r->buffer = VK_NULL_HANDLE;
        r->memory = VK_NULL_HANDLE; r->is_view = 0; r->view_offset = 0;
    }
}
// A recorded-but-unexecuted dispatch may still bind the view's slot, so while a
// batch is open the release is parked until the batch lands (as frees are).
static void cajeta_xpu_vk_view_release(int64_t handle) {
    pthread_mutex_lock(&g_xpu_vk_submit_mu);
    if (g_vk_batch.open) {
        if (g_vk_batch.npendingView < CAJ_VK_PENDING_FREES) {
            g_vk_batch.pendingView[g_vk_batch.npendingView++] = handle;
            pthread_mutex_unlock(&g_xpu_vk_submit_mu);
            return;
        }
        cajeta_xpu_vk_flush();
    }
    cajeta_xpu_vk_view_release_now(handle);
    pthread_mutex_unlock(&g_xpu_vk_submit_mu);
}

// --- Vulkan sampled-image (Texture2D) table: handles index it, 1-based ------
struct cajeta_vk_tex {
    VkImage image;
    VkDeviceMemory memory;
    VkImageView view;
    uint32_t w, h, d;       // d = depth: 1 for a 2-D image, >=1 for a 3-D image
    uint32_t layers;        // array-layer count (N for 2D-array, 6 for cube, else 1)
    int layered;            // 1 if the layers are array layers (2D-array/cube) — the
                            // upload copies them via subresource layerCount, not depth
    int live;
    int storage;            // 1 = writable STORAGE_IMAGE (Image2D), 0 = sampled
    int32_t format;         // TextureFormat ordinal (sampled images; storage = R32F)
    VkImageLayout layout;   // current layout (tracked for storage-image barriers)
};
#define CAJETA_VK_MAX_TEXTURES 256
static struct cajeta_vk_tex g_vk_texs[CAJETA_VK_MAX_TEXTURES];
static int g_vk_tex_count;

static struct cajeta_vk_tex* cajeta_xpu_vk_tex_rec(int64_t handle) {
    pthread_mutex_lock(&g_xpu_vk_submit_mu);   // g_vk_texs read (recursive)
    struct cajeta_vk_tex* t = NULL;
    if (handle > 0 && handle <= g_vk_tex_count && g_vk_texs[handle - 1].live)
        t = &g_vk_texs[handle - 1];
    pthread_mutex_unlock(&g_xpu_vk_submit_mu);
    return t;
}

// Create an image + view; returns a 1-based table handle (0 on failure). `storage`=1
// makes a writable STORAGE_IMAGE (Image2D), else a SAMPLED image; `imageKind`
// 1/2/3/4/5 = 1D/2D/3D/2D-array/cube selects type, extents and layering.
static int64_t cajeta_xpu_vk_tex_alloc(uint32_t w, uint32_t h, int storage,
                                       int32_t format, uint32_t depth, int imageKind,
                                       uint32_t arrayLayers, uint32_t mipLevels) {
    if (w == 0 || h == 0 || depth == 0) return 0;
    if (arrayLayers == 0) arrayLayers = 1;
    int is3d = (imageKind == 3);
    int isCube = (imageKind == 5);
    int layered = (imageKind == 4 || imageKind == 5);   // array layers, not depth
    if (mipLevels == 0) mipLevels = 1;
    // Storage images are R32F only; sampled images pick a VkFormat from the ordinal.
    VkFormat vkfmt = VK_FORMAT_R32_SFLOAT;
    if (!storage) {
        switch (format) {
            case CAJ_TEXFMT_R8_UNORM:    vkfmt = VK_FORMAT_R8_UNORM;            break;
            case CAJ_TEXFMT_RGBA8_UNORM: vkfmt = VK_FORMAT_R8G8B8A8_UNORM;      break;
            case CAJ_TEXFMT_RGBA32F:     vkfmt = VK_FORMAT_R32G32B32A32_SFLOAT; break;
            case CAJ_TEXFMT_R16F:        vkfmt = VK_FORMAT_R16_SFLOAT;          break;
            case CAJ_TEXFMT_RGBA16F:     vkfmt = VK_FORMAT_R16G16B16A16_SFLOAT; break;
            case CAJ_TEXFMT_R32I:        vkfmt = VK_FORMAT_R32_SINT;            break;
            case CAJ_TEXFMT_R32UI:       vkfmt = VK_FORMAT_R32_UINT;            break;
            case CAJ_TEXFMT_RGBA32I:     vkfmt = VK_FORMAT_R32G32B32A32_SINT;   break;
            case CAJ_TEXFMT_RGBA32UI:    vkfmt = VK_FORMAT_R32G32B32A32_UINT;   break;
            case CAJ_TEXFMT_R32F: default: vkfmt = VK_FORMAT_R32_SFLOAT;        break;
        }
    }
    VkImageCreateInfo ici;
    memset(&ici, 0, sizeof(ici));
    ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    // 2D-array and cube are 2-D image types; only a cube needs CUBE_COMPATIBLE.
    ici.imageType = is3d ? VK_IMAGE_TYPE_3D
                         : (imageKind == 1 ? VK_IMAGE_TYPE_1D : VK_IMAGE_TYPE_2D);
    ici.flags = isCube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0;
    ici.format = vkfmt;
    ici.extent.width = w; ici.extent.height = h;
    ici.extent.depth = is3d ? depth : 1;
    ici.mipLevels = mipLevels;
    ici.arrayLayers = layered ? arrayLayers : 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = storage
        ? (VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
           VK_IMAGE_USAGE_TRANSFER_DST_BIT)
        : (VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImage img = VK_NULL_HANDLE;
    if (g_xpu_vk.vkCreateImage(g_xpu_vk.device, &ici, NULL, &img) != VK_SUCCESS)
        return 0;
    VkMemoryRequirements req;
    memset(&req, 0, sizeof(req));
    g_xpu_vk.vkGetImageMemoryRequirements(g_xpu_vk.device, img, &req);
    int mt = cajeta_xpu_vk_find_memory_type(req.memoryTypeBits,
                                            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt < 0)   // no device-local: any type works (host-visible is acceptable)
        mt = cajeta_xpu_vk_find_memory_type(req.memoryTypeBits, 0);
    if (mt < 0) { g_xpu_vk.vkDestroyImage(g_xpu_vk.device, img, NULL); return 0; }
    VkMemoryAllocateInfo mai;
    memset(&mai, 0, sizeof(mai));
    mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = (uint32_t) mt;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    if (g_xpu_vk.vkAllocateMemory(g_xpu_vk.device, &mai, NULL, &mem)
            != VK_SUCCESS) {
        g_xpu_vk.vkDestroyImage(g_xpu_vk.device, img, NULL); return 0;
    }
    if (g_xpu_vk.vkBindImageMemory(g_xpu_vk.device, img, mem, 0) != VK_SUCCESS) {
        g_xpu_vk.vkFreeMemory(g_xpu_vk.device, mem, NULL);   // L5
        g_xpu_vk.vkDestroyImage(g_xpu_vk.device, img, NULL);
        return 0;
    }
    VkImageViewCreateInfo vci;
    memset(&vci, 0, sizeof(vci));
    vci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vci.image = img;
    vci.viewType = is3d ? VK_IMAGE_VIEW_TYPE_3D
                 : (imageKind == 1 ? VK_IMAGE_VIEW_TYPE_1D
                 : (imageKind == 4 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY
                 : (isCube ? VK_IMAGE_VIEW_TYPE_CUBE
                           : VK_IMAGE_VIEW_TYPE_2D)));
    vci.format = vkfmt;
    vci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    vci.subresourceRange.levelCount = mipLevels;
    vci.subresourceRange.layerCount = layered ? arrayLayers : 1;
    VkImageView view = VK_NULL_HANDLE;
    if (g_xpu_vk.vkCreateImageView(g_xpu_vk.device, &vci, NULL, &view)
            != VK_SUCCESS) {
        g_xpu_vk.vkFreeMemory(g_xpu_vk.device, mem, NULL);
        g_xpu_vk.vkDestroyImage(g_xpu_vk.device, img, NULL);
        return 0;
    }
    pthread_mutex_lock(&g_xpu_vk_submit_mu);   // g_vk_texs table RMW
    int slot = -1;
    for (int i = 0; i < g_vk_tex_count; ++i)
        if (!g_vk_texs[i].live) { slot = i; break; }
    if (slot < 0) {
        if (g_vk_tex_count >= CAJETA_VK_MAX_TEXTURES) {
            pthread_mutex_unlock(&g_xpu_vk_submit_mu);
            g_xpu_vk.vkDestroyImageView(g_xpu_vk.device, view, NULL);
            g_xpu_vk.vkFreeMemory(g_xpu_vk.device, mem, NULL);
            g_xpu_vk.vkDestroyImage(g_xpu_vk.device, img, NULL);
            return 0;
        }
        slot = g_vk_tex_count++;
    }
    g_vk_texs[slot].image = img;
    g_vk_texs[slot].memory = mem;
    g_vk_texs[slot].view = view;
    g_vk_texs[slot].w = w; g_vk_texs[slot].h = h;
    g_vk_texs[slot].d = is3d ? depth : 1;
    g_vk_texs[slot].layers = layered ? arrayLayers : 1;
    g_vk_texs[slot].layered = layered;
    g_vk_texs[slot].live = 1;
    g_vk_texs[slot].storage = storage;
    g_vk_texs[slot].format = storage ? CAJ_TEXFMT_R32F : format;
    g_vk_texs[slot].layout = VK_IMAGE_LAYOUT_UNDEFINED;
    pthread_mutex_unlock(&g_xpu_vk_submit_mu);
    return (int64_t) (slot + 1);
}

// Copy `src` (lw*lh*ld*layers row-major float32 texels) into mip `level` of image
// `t`, leaving it SHADER_READ_ONLY_OPTIMAL. Array layers copy via the subresource
// layerCount, NOT extent.depth.
static int cajeta_xpu_vk_tex_copy_region(struct cajeta_vk_tex* t, const float* src,
                                         uint32_t lw, uint32_t lh, uint32_t ld,
                                         uint32_t layers, uint32_t level,
                                         int32_t format) {
    if (!t || !src || lw == 0 || lh == 0 || ld == 0) return 0;
    if (layers == 0) layers = 1;
    size_t texels =
        (size_t) lw * lh * ld * layers * cajeta_texfmt_channels(format);
    uint64_t bytes =
        (uint64_t) lw * lh * ld * layers * cajeta_texfmt_texel_bytes(format);
    int64_t staging = caj_vk_alloc_pref(bytes, CAJ_VK_BUF_STAGING);
    if (!staging) return 0;
    void* m = cajeta_xpu_vk_mapped(staging);
    if (m) cajeta_texfmt_encode(m, src, texels, format);   // float memcpy / UNORM quantize
    struct cajeta_vk_buf* sb = cajeta_xpu_vk_rec(staging);

    pthread_mutex_lock(&g_xpu_vk_submit_mu);
    VkCommandBufferAllocateInfo cbai;
    memset(&cbai, 0, sizeof(cbai));
    cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbai.commandPool = g_xpu_vk.cmdPool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    int ok = 0;
    if (g_xpu_vk.vkAllocateCommandBuffers(g_xpu_vk.device, &cbai, &cmd)
            == VK_SUCCESS && sb) {
        ok = 1;
        VkCommandBufferBeginInfo cbbi;
        memset(&cbbi, 0, sizeof(cbbi));
        cbbi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        g_xpu_vk.vkBeginCommandBuffer(cmd, &cbbi);

        VkImageMemoryBarrier toDst;
        memset(&toDst, 0, sizeof(toDst));
        toDst.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        toDst.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        toDst.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        toDst.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toDst.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toDst.image = t->image;
        toDst.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        toDst.subresourceRange.baseMipLevel = level;
        toDst.subresourceRange.levelCount = 1;
        toDst.subresourceRange.layerCount = layers;
        toDst.srcAccessMask = 0;
        toDst.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        g_xpu_vk.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                      VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                                      0, NULL, 0, NULL, 1, &toDst);

        VkBufferImageCopy region;
        memset(&region, 0, sizeof(region));
        region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        region.imageSubresource.mipLevel = level;
        region.imageSubresource.layerCount = layers;
        region.imageExtent.width = lw;
        region.imageExtent.height = lh;
        region.imageExtent.depth = ld;
        g_xpu_vk.vkCmdCopyBufferToImage(cmd, sb->buffer, t->image,
                                        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                        1, &region);

        VkImageMemoryBarrier toRead = toDst;
        toRead.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        toRead.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        toRead.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        toRead.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        g_xpu_vk.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                      VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0,
                                      0, NULL, 0, NULL, 1, &toRead);

        g_xpu_vk.vkEndCommandBuffer(cmd);
        VkSubmitInfo si;
        memset(&si, 0, sizeof(si));
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        g_xpu_vk.vkQueueSubmit(g_xpu_vk.queue, 1, &si, VK_NULL_HANDLE);
        g_xpu_vk.vkQueueWaitIdle(g_xpu_vk.queue);
        g_xpu_vk.vkFreeCommandBuffers(g_xpu_vk.device, g_xpu_vk.cmdPool, 1, &cmd);
    }
    pthread_mutex_unlock(&g_xpu_vk_submit_mu);
    cajeta_xpu_vk_free(staging);
    return ok;
}

// Stage `src` (w*h float32 texels) into mip level 0, ready to sample.
static void cajeta_xpu_vk_tex_upload(int64_t handle, const float* src,
                                     uint32_t w, uint32_t h, int32_t format) {
    struct cajeta_vk_tex* t = cajeta_xpu_vk_tex_rec(handle);
    if (!t || !src || w != t->w || h != t->h) return;
    uint32_t dd = t->layered ? 1 : (t->d ? t->d : 1);
    uint32_t ll = t->layered ? (t->layers ? t->layers : 1) : 1;
    // Surface a failed upload: the image stays UNDEFINED, but a launch binds it read.
    if (!cajeta_xpu_vk_tex_copy_region(t, src, w, h, dd, ll, 0, format))
        fprintf(stderr, "cajeta.xpu: texture upload could not record/submit "
                "(handle %lld); the image is left uninitialized\n",
                (long long) handle);
}

// Stage one mip level: `src` is lw*lh texels for `level` (mip Texture2D only).
static void cajeta_xpu_vk_tex_upload_level(int64_t handle, const float* src,
                                           uint32_t lw, uint32_t lh,
                                           uint32_t level, int32_t format) {
    struct cajeta_vk_tex* t = cajeta_xpu_vk_tex_rec(handle);
    if (!t || !src) return;
    if (!cajeta_xpu_vk_tex_copy_region(t, src, lw, lh, 1, 1, level, format))
        fprintf(stderr, "cajeta.xpu: texture mip-level upload could not "
                "record/submit (handle %lld, level %u)\n",
                (long long) handle, level);
}

static void cajeta_xpu_vk_tex_free(int64_t handle) {
    pthread_mutex_lock(&g_xpu_vk_submit_mu);   // serialize vs launch + table
    struct cajeta_vk_tex* t = cajeta_xpu_vk_tex_rec(handle);
    if (t) {
        if (t->view) g_xpu_vk.vkDestroyImageView(g_xpu_vk.device, t->view, NULL);
        if (t->image) g_xpu_vk.vkDestroyImage(g_xpu_vk.device, t->image, NULL);
        if (t->memory) g_xpu_vk.vkFreeMemory(g_xpu_vk.device, t->memory, NULL);
        t->live = 0; t->image = VK_NULL_HANDLE; t->view = VK_NULL_HANDLE;
        t->memory = VK_NULL_HANDLE;
    }
    pthread_mutex_unlock(&g_xpu_vk_submit_mu);
}

// Read a storage image back to host memory (w*h row-major float32 texels): it is
// GENERAL after an OpImageWrite, so transition to TRANSFER_SRC, copy to staging,
// memcpy out. The image is left in TRANSFER_SRC.
static void cajeta_xpu_vk_tex_download(int64_t handle, void* data,
                                       uint32_t w, uint32_t h) {
    struct cajeta_vk_tex* t = cajeta_xpu_vk_tex_rec(handle);
    if (!t || !data || w != t->w || h != t->h) return;
    uint64_t bytes = (uint64_t) w * h * sizeof(float);
    int64_t staging = caj_vk_alloc_pref(bytes, CAJ_VK_BUF_STAGING); // cached
    if (!staging) return;
    struct cajeta_vk_buf* sb = cajeta_xpu_vk_rec(staging);

    pthread_mutex_lock(&g_xpu_vk_submit_mu);
    VkCommandBufferAllocateInfo cbai;
    memset(&cbai, 0, sizeof(cbai));
    cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbai.commandPool = g_xpu_vk.cmdPool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    int copied = 0;
    if (g_xpu_vk.vkAllocateCommandBuffers(g_xpu_vk.device, &cbai, &cmd)
            == VK_SUCCESS && sb) {
        copied = 1;
        VkCommandBufferBeginInfo cbbi;
        memset(&cbbi, 0, sizeof(cbbi));
        cbbi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        g_xpu_vk.vkBeginCommandBuffer(cmd, &cbbi);

        VkImageMemoryBarrier toSrc;
        memset(&toSrc, 0, sizeof(toSrc));
        toSrc.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        toSrc.oldLayout = t->layout;   // GENERAL after a write (or UNDEFINED)
        toSrc.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        toSrc.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toSrc.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toSrc.image = t->image;
        toSrc.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        toSrc.subresourceRange.levelCount = 1;
        toSrc.subresourceRange.layerCount = 1;
        toSrc.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        toSrc.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        g_xpu_vk.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                      VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                                      0, NULL, 0, NULL, 1, &toSrc);

        VkBufferImageCopy region;
        memset(&region, 0, sizeof(region));
        region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        region.imageSubresource.layerCount = 1;
        region.imageExtent.width = w;
        region.imageExtent.height = h;
        region.imageExtent.depth = 1;
        g_xpu_vk.vkCmdCopyImageToBuffer(cmd, t->image,
                                        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                        sb->buffer, 1, &region);

        g_xpu_vk.vkEndCommandBuffer(cmd);
        VkSubmitInfo si;
        memset(&si, 0, sizeof(si));
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        g_xpu_vk.vkQueueSubmit(g_xpu_vk.queue, 1, &si, VK_NULL_HANDLE);
        g_xpu_vk.vkQueueWaitIdle(g_xpu_vk.queue);
        g_xpu_vk.vkFreeCommandBuffers(g_xpu_vk.device, g_xpu_vk.cmdPool, 1, &cmd);
        t->layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    }
    pthread_mutex_unlock(&g_xpu_vk_submit_mu);
    if (copied) {
        void* m = cajeta_xpu_vk_mapped(staging);
        if (m) memcpy(data, m, (size_t) bytes);   // host-coherent: no flush
    }
    cajeta_xpu_vk_free(staging);
}

// Create a transient VkSampler (filterMode 0/1 = nearest/linear, addressMode 0/1 =
// clamp/repeat), returned as an int64; 0 on failure.
static int64_t cajeta_xpu_vk_make_sampler(int32_t filterMode,
                                          int32_t addressMode) {
    VkFilter f = filterMode == 1 ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    VkSamplerAddressMode a = addressMode == 1
                                 ? VK_SAMPLER_ADDRESS_MODE_REPEAT
                                 : VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    VkSamplerCreateInfo sci;
    memset(&sci, 0, sizeof(sci));
    sci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    sci.magFilter = f; sci.minFilter = f;
    sci.mipmapMode = filterMode == 1 ? VK_SAMPLER_MIPMAP_MODE_LINEAR
                                     : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sci.addressModeU = a; sci.addressModeV = a; sci.addressModeW = a;
    // maxLod must admit the highest mip an explicit-LOD sample can request.
    sci.minLod = 0.0f; sci.maxLod = VK_LOD_CLAMP_NONE;
    sci.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
    sci.unnormalizedCoordinates = VK_FALSE;
    VkSampler s = VK_NULL_HANDLE;
    if (g_xpu_vk.vkCreateSampler(g_xpu_vk.device, &sci, NULL, &s) != VK_SUCCESS)
        return 0;
    return (int64_t) (uintptr_t) s;
}

static void cajeta_xpu_vk_destroy_sampler(int64_t handle) {
    if (!handle) return;
    pthread_mutex_lock(&g_xpu_vk_submit_mu);
    // Same deferral as vk_free: a recorded dispatch may reference it.
    if (g_vk_batch.open
            && g_vk_batch.npendingSampler < CAJ_VK_PENDING_SAMPLERS) {
        g_vk_batch.pendingSampler[g_vk_batch.npendingSampler++] = handle;
        pthread_mutex_unlock(&g_xpu_vk_submit_mu);
        return;
    }
    g_xpu_vk.vkDestroySampler(g_xpu_vk.device,
                              (VkSampler) (uintptr_t) handle, NULL);
    pthread_mutex_unlock(&g_xpu_vk_submit_mu);
}

// --- Vulkan acceleration-structure (BVH) table: handles index it, 1-based ---
struct cajeta_vk_accel {
    // `accel` is the TOP-LEVEL AS — the only thing a ray-query descriptor may bind
    // (VUID-...-03579). It instances the BLAS, which must outlive it: own both.
    VkAccelerationStructureKHR accel;   // TLAS (bound by the descriptor)
    VkBuffer asBuf;                     // TLAS backing store (must outlive the AS)
    VkDeviceMemory asMem;
    VkAccelerationStructureKHR blas;    // BLAS the TLAS references (must outlive it)
    VkBuffer blasBuf;
    VkDeviceMemory blasMem;
    int live;
};
#define CAJETA_VK_MAX_ACCELS 256
static struct cajeta_vk_accel g_vk_accels[CAJETA_VK_MAX_ACCELS];
static int g_vk_accel_count;

static struct cajeta_vk_accel* cajeta_xpu_vk_accel_rec(int64_t handle) {
    if (handle <= 0 || handle > g_vk_accel_count) return NULL;
    struct cajeta_vk_accel* a = &g_vk_accels[handle - 1];
    return a->live ? a : NULL;
}

// Create a buffer exposing a device address; a non-NULL `outMapped` means the host
// fills it, so `props` MUST then be host-visible.
static int cajeta_xpu_vk_make_addr_buffer(uint64_t bytes, VkBufferUsageFlags usage,
                                          VkMemoryPropertyFlags props,
                                          VkBuffer* outBuf, VkDeviceMemory* outMem,
                                          void** outMapped) {
    if (bytes == 0) return 0;
    VkBufferCreateInfo bci;
    memset(&bci, 0, sizeof(bci));
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.size = bytes;
    bci.usage = usage | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    caj_vk_buffer_sharing(&bci);
    VkBuffer buf = VK_NULL_HANDLE;
    if (g_xpu_vk.vkCreateBuffer(g_xpu_vk.device, &bci, NULL, &buf) != VK_SUCCESS)
        return 0;
    VkMemoryRequirements req;
    memset(&req, 0, sizeof(req));
    g_xpu_vk.vkGetBufferMemoryRequirements(g_xpu_vk.device, buf, &req);
    int mt = cajeta_xpu_vk_find_memory_type(req.memoryTypeBits, props);
    if (mt < 0 && !outMapped)   // device-only buffer: any memory type is fine
        mt = cajeta_xpu_vk_find_memory_type(req.memoryTypeBits, 0);
    if (mt < 0) { g_xpu_vk.vkDestroyBuffer(g_xpu_vk.device, buf, NULL); return 0; }
    VkMemoryAllocateFlagsInfo fi;
    memset(&fi, 0, sizeof(fi));
    fi.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO;
    fi.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
    VkMemoryAllocateInfo mai;
    memset(&mai, 0, sizeof(mai));
    mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mai.pNext = &fi;
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = (uint32_t) mt;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    if (g_xpu_vk.vkAllocateMemory(g_xpu_vk.device, &mai, NULL, &mem) != VK_SUCCESS) {
        g_xpu_vk.vkDestroyBuffer(g_xpu_vk.device, buf, NULL);
        return 0;
    }
    if (g_xpu_vk.vkBindBufferMemory(g_xpu_vk.device, buf, mem, 0) != VK_SUCCESS) {
        g_xpu_vk.vkFreeMemory(g_xpu_vk.device, mem, NULL);   // L5
        g_xpu_vk.vkDestroyBuffer(g_xpu_vk.device, buf, NULL);
        return 0;
    }
    if (outMapped) {
        *outMapped = NULL;
        if (g_xpu_vk.vkMapMemory(g_xpu_vk.device, mem, 0, VK_WHOLE_SIZE, 0,
                                 outMapped) != VK_SUCCESS) {
            g_xpu_vk.vkFreeMemory(g_xpu_vk.device, mem, NULL);
            g_xpu_vk.vkDestroyBuffer(g_xpu_vk.device, buf, NULL);
            return 0;
        }
    }
    *outBuf = buf;
    *outMem = mem;
    return 1;
}

static VkDeviceAddress cajeta_xpu_vk_buf_addr(VkBuffer b) {
    VkBufferDeviceAddressInfo i;
    memset(&i, 0, sizeof(i));
    i.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO;
    i.buffer = b;
    return g_xpu_vk.vkGetBufferDeviceAddress(g_xpu_vk.device, &i);
}

// Build a ray-traceable scene over `count` AABBs, each 6 float32 (byte-identical to
// VkAabbPositionsKHR). A descriptor can bind only a TOP-LEVEL AS, so this builds a
// BLAS plus a one-instance TLAS over it.
static int64_t cajeta_xpu_vk_accel_build_aabbs(const float* aabbs, uint32_t count) {
    if (!g_xpu_vk.rayQuery || !aabbs || count == 0) return 0;

    // Serialize: this submits to the shared queue/pool and mutates the AS table.
    pthread_mutex_lock(&g_xpu_vk_submit_mu);
    VkBuffer aabbBuf = VK_NULL_HANDLE, instBuf = VK_NULL_HANDLE,
             blScratch = VK_NULL_HANDLE, tlScratch = VK_NULL_HANDLE;
    VkDeviceMemory aabbMem = VK_NULL_HANDLE, instMem = VK_NULL_HANDLE,
                   blScratchMem = VK_NULL_HANDLE, tlScratchMem = VK_NULL_HANDLE;
    void* aabbMapped = NULL; void* instMapped = NULL;
    VkBuffer blasBuf = VK_NULL_HANDLE, tlasBuf = VK_NULL_HANDLE;
    VkDeviceMemory blasMem = VK_NULL_HANDLE, tlasMem = VK_NULL_HANDLE;
    VkAccelerationStructureKHR blas = VK_NULL_HANDLE, tlas = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    int64_t result = 0;
    // Scratch addresses must be aligned to the AS scratch-offset alignment
    // (VUID-...-03710): over-allocate and round up.
    VkDeviceSize scratchAlign = g_xpu_vk.scratchAlign ? g_xpu_vk.scratchAlign : 256;

    // ===== Bottom-level AS over the AABBs =====
    uint64_t aabbBytes = (uint64_t) count * sizeof(VkAabbPositionsKHR);
    if (!cajeta_xpu_vk_make_addr_buffer(
            aabbBytes,
            VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
            &aabbBuf, &aabbMem, &aabbMapped))
        goto accel_done;
    memcpy(aabbMapped, aabbs, (size_t) aabbBytes);

    VkAccelerationStructureGeometryKHR blGeom;
    memset(&blGeom, 0, sizeof(blGeom));
    blGeom.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
    blGeom.geometryType = VK_GEOMETRY_TYPE_AABBS_KHR;
    blGeom.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
    blGeom.geometry.aabbs.sType =
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_AABBS_DATA_KHR;
    blGeom.geometry.aabbs.stride = sizeof(VkAabbPositionsKHR);
    blGeom.geometry.aabbs.data.deviceAddress = cajeta_xpu_vk_buf_addr(aabbBuf);

    VkAccelerationStructureBuildGeometryInfoKHR blBgi;
    memset(&blBgi, 0, sizeof(blBgi));
    blBgi.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
    blBgi.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    blBgi.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
    blBgi.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    blBgi.geometryCount = 1;
    blBgi.pGeometries = &blGeom;

    uint32_t blPrim = count;
    VkAccelerationStructureBuildSizesInfoKHR blSizes;
    memset(&blSizes, 0, sizeof(blSizes));
    blSizes.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR;
    g_xpu_vk.vkGetAccelerationStructureBuildSizesKHR(
        g_xpu_vk.device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &blBgi,
        &blPrim, &blSizes);
    if (blSizes.accelerationStructureSize == 0 || blSizes.buildScratchSize == 0)
        goto accel_done;

    if (!cajeta_xpu_vk_make_addr_buffer(
            blSizes.accelerationStructureSize,
            VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &blasBuf, &blasMem, NULL))
        goto accel_done;
    VkAccelerationStructureCreateInfoKHR blAci;
    memset(&blAci, 0, sizeof(blAci));
    blAci.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR;
    blAci.buffer = blasBuf;
    blAci.size = blSizes.accelerationStructureSize;
    blAci.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    if (g_xpu_vk.vkCreateAccelerationStructureKHR(g_xpu_vk.device, &blAci, NULL,
                                                  &blas) != VK_SUCCESS)
        goto accel_done;

    if (!cajeta_xpu_vk_make_addr_buffer(blSizes.buildScratchSize + scratchAlign - 1,
                                        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                                        &blScratch, &blScratchMem, NULL))
        goto accel_done;
    blBgi.dstAccelerationStructure = blas;
    {
        VkDeviceAddress s = cajeta_xpu_vk_buf_addr(blScratch);
        s = (s + scratchAlign - 1) & ~((VkDeviceAddress) scratchAlign - 1);
        blBgi.scratchData.deviceAddress = s;
    }
    VkAccelerationStructureBuildRangeInfoKHR blRange;
    memset(&blRange, 0, sizeof(blRange));
    blRange.primitiveCount = count;
    const VkAccelerationStructureBuildRangeInfoKHR* blRanges = &blRange;

    // ===== Top-level AS over one instance referencing the BLAS =====
    VkAccelerationStructureDeviceAddressInfoKHR blAddrInfo;
    memset(&blAddrInfo, 0, sizeof(blAddrInfo));
    blAddrInfo.sType =
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR;
    blAddrInfo.accelerationStructure = blas;   // valid once the AS object exists
    VkDeviceAddress blasAddr =
        g_xpu_vk.vkGetAccelerationStructureDeviceAddressKHR(g_xpu_vk.device,
                                                            &blAddrInfo);

    VkAccelerationStructureInstanceKHR inst;
    memset(&inst, 0, sizeof(inst));
    inst.transform.matrix[0][0] = 1.0f;        // identity 3x4 (row-major)
    inst.transform.matrix[1][1] = 1.0f;
    inst.transform.matrix[2][2] = 1.0f;
    inst.mask = 0xFF;                          // matches the kernel's cullMask
    inst.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
    inst.accelerationStructureReference = (uint64_t) blasAddr;

    if (!cajeta_xpu_vk_make_addr_buffer(
            sizeof(inst),
            VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
            &instBuf, &instMem, &instMapped))
        goto accel_done;
    memcpy(instMapped, &inst, sizeof(inst));

    VkAccelerationStructureGeometryKHR tlGeom;
    memset(&tlGeom, 0, sizeof(tlGeom));
    tlGeom.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
    tlGeom.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
    tlGeom.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
    tlGeom.geometry.instances.sType =
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
    tlGeom.geometry.instances.arrayOfPointers = VK_FALSE;
    tlGeom.geometry.instances.data.deviceAddress = cajeta_xpu_vk_buf_addr(instBuf);

    VkAccelerationStructureBuildGeometryInfoKHR tlBgi;
    memset(&tlBgi, 0, sizeof(tlBgi));
    tlBgi.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
    tlBgi.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
    tlBgi.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
    tlBgi.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    tlBgi.geometryCount = 1;
    tlBgi.pGeometries = &tlGeom;

    uint32_t tlPrim = 1;
    VkAccelerationStructureBuildSizesInfoKHR tlSizes;
    memset(&tlSizes, 0, sizeof(tlSizes));
    tlSizes.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR;
    g_xpu_vk.vkGetAccelerationStructureBuildSizesKHR(
        g_xpu_vk.device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &tlBgi,
        &tlPrim, &tlSizes);
    if (tlSizes.accelerationStructureSize == 0 || tlSizes.buildScratchSize == 0)
        goto accel_done;

    if (!cajeta_xpu_vk_make_addr_buffer(
            tlSizes.accelerationStructureSize,
            VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &tlasBuf, &tlasMem, NULL))
        goto accel_done;
    VkAccelerationStructureCreateInfoKHR tlAci;
    memset(&tlAci, 0, sizeof(tlAci));
    tlAci.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR;
    tlAci.buffer = tlasBuf;
    tlAci.size = tlSizes.accelerationStructureSize;
    tlAci.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
    if (g_xpu_vk.vkCreateAccelerationStructureKHR(g_xpu_vk.device, &tlAci, NULL,
                                                  &tlas) != VK_SUCCESS)
        goto accel_done;

    if (!cajeta_xpu_vk_make_addr_buffer(tlSizes.buildScratchSize + scratchAlign - 1,
                                        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                                        &tlScratch, &tlScratchMem, NULL))
        goto accel_done;
    tlBgi.dstAccelerationStructure = tlas;
    {
        VkDeviceAddress s = cajeta_xpu_vk_buf_addr(tlScratch);
        s = (s + scratchAlign - 1) & ~((VkDeviceAddress) scratchAlign - 1);
        tlBgi.scratchData.deviceAddress = s;
    }
    VkAccelerationStructureBuildRangeInfoKHR tlRange;
    memset(&tlRange, 0, sizeof(tlRange));
    tlRange.primitiveCount = 1;
    const VkAccelerationStructureBuildRangeInfoKHR* tlRanges = &tlRange;

    // ===== Record both builds in one command buffer: BLAS, barrier, TLAS =====
    VkCommandBufferAllocateInfo cbai;
    memset(&cbai, 0, sizeof(cbai));
    cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbai.commandPool = g_xpu_vk.cmdPool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    if (g_xpu_vk.vkAllocateCommandBuffers(g_xpu_vk.device, &cbai, &cmd)
            != VK_SUCCESS)
        goto accel_done;
    VkCommandBufferBeginInfo cbbi;
    memset(&cbbi, 0, sizeof(cbbi));
    cbbi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    g_xpu_vk.vkBeginCommandBuffer(cmd, &cbbi);
    g_xpu_vk.vkCmdBuildAccelerationStructuresKHR(cmd, 1, &blBgi, &blRanges);
    {
        VkMemoryBarrier b;
        memset(&b, 0, sizeof(b));
        b.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        b.srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
        b.dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR;
        g_xpu_vk.vkCmdPipelineBarrier(
            cmd, VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
            VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR, 0, 1, &b, 0,
            NULL, 0, NULL);
    }
    g_xpu_vk.vkCmdBuildAccelerationStructuresKHR(cmd, 1, &tlBgi, &tlRanges);
    // TLAS write -> ray-query read: dst stage is COMPUTE, where ray query runs.
    {
        VkMemoryBarrier b;
        memset(&b, 0, sizeof(b));
        b.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        b.srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
        b.dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR;
        g_xpu_vk.vkCmdPipelineBarrier(
            cmd, VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &b, 0, NULL, 0, NULL);
    }
    g_xpu_vk.vkEndCommandBuffer(cmd);
    VkSubmitInfo si;
    memset(&si, 0, sizeof(si));
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    if (g_xpu_vk.vkQueueSubmit(g_xpu_vk.queue, 1, &si, VK_NULL_HANDLE)
            != VK_SUCCESS)
        goto accel_done;
    g_xpu_vk.vkQueueWaitIdle(g_xpu_vk.queue);

    {
        int slot = -1;
        for (int i = 0; i < g_vk_accel_count; ++i)
            if (!g_vk_accels[i].live) { slot = i; break; }
        if (slot < 0) {
            if (g_vk_accel_count >= CAJETA_VK_MAX_ACCELS) goto accel_done;
            slot = g_vk_accel_count++;
        }
        g_vk_accels[slot].accel = tlas;
        g_vk_accels[slot].asBuf = tlasBuf;
        g_vk_accels[slot].asMem = tlasMem;
        g_vk_accels[slot].blas = blas;
        g_vk_accels[slot].blasBuf = blasBuf;
        g_vk_accels[slot].blasMem = blasMem;
        g_vk_accels[slot].live = 1;
        result = (int64_t) (slot + 1);
        tlas = VK_NULL_HANDLE; tlasBuf = VK_NULL_HANDLE; tlasMem = VK_NULL_HANDLE;
        blas = VK_NULL_HANDLE; blasBuf = VK_NULL_HANDLE; blasMem = VK_NULL_HANDLE;
    }

accel_done:
    if (cmd) g_xpu_vk.vkFreeCommandBuffers(g_xpu_vk.device, g_xpu_vk.cmdPool, 1,
                                           &cmd);
    if (blScratch) g_xpu_vk.vkDestroyBuffer(g_xpu_vk.device, blScratch, NULL);
    if (blScratchMem) g_xpu_vk.vkFreeMemory(g_xpu_vk.device, blScratchMem, NULL);
    if (tlScratch) g_xpu_vk.vkDestroyBuffer(g_xpu_vk.device, tlScratch, NULL);
    if (tlScratchMem) g_xpu_vk.vkFreeMemory(g_xpu_vk.device, tlScratchMem, NULL);
    if (aabbMapped) g_xpu_vk.vkUnmapMemory(g_xpu_vk.device, aabbMem);
    if (aabbBuf) g_xpu_vk.vkDestroyBuffer(g_xpu_vk.device, aabbBuf, NULL);
    if (aabbMem) g_xpu_vk.vkFreeMemory(g_xpu_vk.device, aabbMem, NULL);
    if (instMapped) g_xpu_vk.vkUnmapMemory(g_xpu_vk.device, instMem);
    if (instBuf) g_xpu_vk.vkDestroyBuffer(g_xpu_vk.device, instBuf, NULL);
    if (instMem) g_xpu_vk.vkFreeMemory(g_xpu_vk.device, instMem, NULL);
    if (tlas) g_xpu_vk.vkDestroyAccelerationStructureKHR(g_xpu_vk.device, tlas, NULL);
    if (tlasBuf) g_xpu_vk.vkDestroyBuffer(g_xpu_vk.device, tlasBuf, NULL);
    if (tlasMem) g_xpu_vk.vkFreeMemory(g_xpu_vk.device, tlasMem, NULL);
    if (blas) g_xpu_vk.vkDestroyAccelerationStructureKHR(g_xpu_vk.device, blas, NULL);
    if (blasBuf) g_xpu_vk.vkDestroyBuffer(g_xpu_vk.device, blasBuf, NULL);
    if (blasMem) g_xpu_vk.vkFreeMemory(g_xpu_vk.device, blasMem, NULL);
    pthread_mutex_unlock(&g_xpu_vk_submit_mu);
    return result;
}

// Triangle twin of accel_build_aabbs: a BLAS over `triCount` triangles from a vertex
// soup (`stride` floats per vertex), non-indexed, plus a TLAS.
static int64_t cajeta_xpu_vk_accel_build_triangles(const float* verts,
                                                   uint32_t triCount,
                                                   uint32_t stride) {
    if (!g_xpu_vk.rayQuery || !verts || triCount == 0 || stride < 3u) return 0;

    pthread_mutex_lock(&g_xpu_vk_submit_mu);
    VkBuffer vbuf = VK_NULL_HANDLE, asBuf = VK_NULL_HANDLE,
             scratchBuf = VK_NULL_HANDLE;
    VkDeviceMemory vmem = VK_NULL_HANDLE, asMem = VK_NULL_HANDLE,
                   scratchMem = VK_NULL_HANDLE;
    VkAccelerationStructureKHR accel = VK_NULL_HANDLE;   // the BLAS
    // Ray query traces the TOP-LEVEL AS — a BLAS alone is NOT traceable on NVIDIA.
    VkBuffer instBuf = VK_NULL_HANDLE, tlasBuf = VK_NULL_HANDLE,
             tlScratch = VK_NULL_HANDLE;
    VkDeviceMemory instMem = VK_NULL_HANDLE, tlasMem = VK_NULL_HANDLE,
                   tlScratchMem = VK_NULL_HANDLE;
    VkAccelerationStructureKHR tlas = VK_NULL_HANDLE;
    void* instMapped = NULL;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    int64_t result = 0;

    uint32_t vertexCount = triCount * 3u;
    uint64_t vBytes = (uint64_t) vertexCount * stride * sizeof(float);
    void* vMapped = NULL;
    if (!cajeta_xpu_vk_make_addr_buffer(
            vBytes,
            VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
            &vbuf, &vmem, &vMapped))
        goto tri_done;
    memcpy(vMapped, verts, (size_t) vBytes);

    VkAccelerationStructureGeometryKHR geom;
    memset(&geom, 0, sizeof(geom));
    geom.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
    geom.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
    // Non-opaque, so the ray-query loop ENUMERATES each triangle hit as a candidate.
    geom.flags = 0;
    geom.geometry.triangles.sType =
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
    geom.geometry.triangles.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
    geom.geometry.triangles.vertexData.deviceAddress = cajeta_xpu_vk_buf_addr(vbuf);
    geom.geometry.triangles.vertexStride = (VkDeviceSize) stride * sizeof(float);
    geom.geometry.triangles.maxVertex = vertexCount - 1u;
    geom.geometry.triangles.indexType = VK_INDEX_TYPE_NONE_KHR;

    VkAccelerationStructureBuildGeometryInfoKHR bgi;
    memset(&bgi, 0, sizeof(bgi));
    bgi.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
    bgi.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    bgi.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
    bgi.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    bgi.geometryCount = 1;
    bgi.pGeometries = &geom;

    uint32_t primCount = triCount;
    VkAccelerationStructureBuildSizesInfoKHR sizes;
    memset(&sizes, 0, sizeof(sizes));
    sizes.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR;
    g_xpu_vk.vkGetAccelerationStructureBuildSizesKHR(
        g_xpu_vk.device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &bgi,
        &primCount, &sizes);
    if (sizes.accelerationStructureSize == 0 || sizes.buildScratchSize == 0)
        goto tri_done;

    if (!cajeta_xpu_vk_make_addr_buffer(
            sizes.accelerationStructureSize,
            VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &asBuf, &asMem, NULL))
        goto tri_done;
    VkAccelerationStructureCreateInfoKHR aci;
    memset(&aci, 0, sizeof(aci));
    aci.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR;
    aci.buffer = asBuf;
    aci.size = sizes.accelerationStructureSize;
    aci.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    if (g_xpu_vk.vkCreateAccelerationStructureKHR(g_xpu_vk.device, &aci, NULL,
                                                  &accel) != VK_SUCCESS)
        goto tri_done;

    VkDeviceSize scratchAlign = g_xpu_vk.scratchAlign ? g_xpu_vk.scratchAlign : 256;
    if (!cajeta_xpu_vk_make_addr_buffer(sizes.buildScratchSize + scratchAlign - 1,
                                        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                                        &scratchBuf, &scratchMem, NULL))
        goto tri_done;
    bgi.dstAccelerationStructure = accel;
    {
        VkDeviceAddress sAddr = cajeta_xpu_vk_buf_addr(scratchBuf);
        sAddr = (sAddr + scratchAlign - 1) & ~((VkDeviceAddress) scratchAlign - 1);
        bgi.scratchData.deviceAddress = sAddr;
    }

    VkAccelerationStructureBuildRangeInfoKHR range;
    memset(&range, 0, sizeof(range));
    range.primitiveCount = triCount;
    const VkAccelerationStructureBuildRangeInfoKHR* pranges = &range;

    VkCommandBufferAllocateInfo cbai;
    memset(&cbai, 0, sizeof(cbai));
    cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbai.commandPool = g_xpu_vk.cmdPool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    if (g_xpu_vk.vkAllocateCommandBuffers(g_xpu_vk.device, &cbai, &cmd)
            != VK_SUCCESS)
        goto tri_done;
    VkCommandBufferBeginInfo cbbi;
    memset(&cbbi, 0, sizeof(cbbi));
    cbbi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    g_xpu_vk.vkBeginCommandBuffer(cmd, &cbbi);
    g_xpu_vk.vkCmdBuildAccelerationStructuresKHR(cmd, 1, &bgi, &pranges);
    g_xpu_vk.vkEndCommandBuffer(cmd);
    VkSubmitInfo si;
    memset(&si, 0, sizeof(si));
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    if (g_xpu_vk.vkQueueSubmit(g_xpu_vk.queue, 1, &si, VK_NULL_HANDLE)
            != VK_SUCCESS)
        goto tri_done;
    g_xpu_vk.vkQueueWaitIdle(g_xpu_vk.queue);

    // The BLAS is built; the TLAS goes in a SECOND submit (the wait synchronizes).
    g_xpu_vk.vkFreeCommandBuffers(g_xpu_vk.device, g_xpu_vk.cmdPool, 1, &cmd);
    cmd = VK_NULL_HANDLE;

    VkAccelerationStructureDeviceAddressInfoKHR blAddrInfo;
    memset(&blAddrInfo, 0, sizeof(blAddrInfo));
    blAddrInfo.sType =
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR;
    blAddrInfo.accelerationStructure = accel;   // the BLAS
    VkDeviceAddress blasAddr =
        g_xpu_vk.vkGetAccelerationStructureDeviceAddressKHR(g_xpu_vk.device,
                                                            &blAddrInfo);

    VkAccelerationStructureInstanceKHR inst;
    memset(&inst, 0, sizeof(inst));
    inst.transform.matrix[0][0] = 1.0f;        // identity 3x4 (row-major)
    inst.transform.matrix[1][1] = 1.0f;
    inst.transform.matrix[2][2] = 1.0f;
    inst.mask = 0xFF;                          // matches the kernel's cullMask
    inst.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
    inst.accelerationStructureReference = (uint64_t) blasAddr;
    if (!cajeta_xpu_vk_make_addr_buffer(
            sizeof(inst),
            VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
            &instBuf, &instMem, &instMapped))
        goto tri_done;
    memcpy(instMapped, &inst, sizeof(inst));

    VkAccelerationStructureGeometryKHR tlGeom;
    memset(&tlGeom, 0, sizeof(tlGeom));
    tlGeom.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
    tlGeom.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
    tlGeom.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
    tlGeom.geometry.instances.sType =
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
    tlGeom.geometry.instances.arrayOfPointers = VK_FALSE;
    tlGeom.geometry.instances.data.deviceAddress = cajeta_xpu_vk_buf_addr(instBuf);

    VkAccelerationStructureBuildGeometryInfoKHR tlBgi;
    memset(&tlBgi, 0, sizeof(tlBgi));
    tlBgi.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
    tlBgi.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
    tlBgi.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
    tlBgi.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    tlBgi.geometryCount = 1;
    tlBgi.pGeometries = &tlGeom;

    uint32_t tlPrim = 1;
    VkAccelerationStructureBuildSizesInfoKHR tlSizes;
    memset(&tlSizes, 0, sizeof(tlSizes));
    tlSizes.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR;
    g_xpu_vk.vkGetAccelerationStructureBuildSizesKHR(
        g_xpu_vk.device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &tlBgi,
        &tlPrim, &tlSizes);
    if (tlSizes.accelerationStructureSize == 0 || tlSizes.buildScratchSize == 0)
        goto tri_done;
    if (!cajeta_xpu_vk_make_addr_buffer(
            tlSizes.accelerationStructureSize,
            VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &tlasBuf, &tlasMem, NULL))
        goto tri_done;
    VkAccelerationStructureCreateInfoKHR tlAci;
    memset(&tlAci, 0, sizeof(tlAci));
    tlAci.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR;
    tlAci.buffer = tlasBuf;
    tlAci.size = tlSizes.accelerationStructureSize;
    tlAci.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
    if (g_xpu_vk.vkCreateAccelerationStructureKHR(g_xpu_vk.device, &tlAci, NULL,
                                                  &tlas) != VK_SUCCESS)
        goto tri_done;
    if (!cajeta_xpu_vk_make_addr_buffer(tlSizes.buildScratchSize + scratchAlign - 1,
                                        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                                        &tlScratch, &tlScratchMem, NULL))
        goto tri_done;
    tlBgi.dstAccelerationStructure = tlas;
    {
        VkDeviceAddress s = cajeta_xpu_vk_buf_addr(tlScratch);
        s = (s + scratchAlign - 1) & ~((VkDeviceAddress) scratchAlign - 1);
        tlBgi.scratchData.deviceAddress = s;
    }
    VkAccelerationStructureBuildRangeInfoKHR tlRange;
    memset(&tlRange, 0, sizeof(tlRange));
    tlRange.primitiveCount = 1;
    const VkAccelerationStructureBuildRangeInfoKHR* tlRanges = &tlRange;

    VkCommandBufferAllocateInfo tcbai;
    memset(&tcbai, 0, sizeof(tcbai));
    tcbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    tcbai.commandPool = g_xpu_vk.cmdPool;
    tcbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    tcbai.commandBufferCount = 1;
    if (g_xpu_vk.vkAllocateCommandBuffers(g_xpu_vk.device, &tcbai, &cmd)
            != VK_SUCCESS)
        goto tri_done;
    VkCommandBufferBeginInfo tcbbi;
    memset(&tcbbi, 0, sizeof(tcbbi));
    tcbbi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    tcbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    g_xpu_vk.vkBeginCommandBuffer(cmd, &tcbbi);
    g_xpu_vk.vkCmdBuildAccelerationStructuresKHR(cmd, 1, &tlBgi, &tlRanges);
    {   // TLAS write -> ray-query (compute) read availability/visibility.
        VkMemoryBarrier b;
        memset(&b, 0, sizeof(b));
        b.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        b.srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
        b.dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR;
        g_xpu_vk.vkCmdPipelineBarrier(
            cmd, VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &b, 0, NULL, 0, NULL);
    }
    g_xpu_vk.vkEndCommandBuffer(cmd);
    VkSubmitInfo tsi;
    memset(&tsi, 0, sizeof(tsi));
    tsi.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    tsi.commandBufferCount = 1;
    tsi.pCommandBuffers = &cmd;
    if (g_xpu_vk.vkQueueSubmit(g_xpu_vk.queue, 1, &tsi, VK_NULL_HANDLE) != VK_SUCCESS)
        goto tri_done;
    g_xpu_vk.vkQueueWaitIdle(g_xpu_vk.queue);

    {
        int slot = -1;
        for (int i = 0; i < g_vk_accel_count; ++i)
            if (!g_vk_accels[i].live) { slot = i; break; }
        if (slot < 0) {
            if (g_vk_accel_count >= CAJETA_VK_MAX_ACCELS) goto tri_done;
            slot = g_vk_accel_count++;
        }
        g_vk_accels[slot].accel = tlas;
        g_vk_accels[slot].asBuf = tlasBuf;
        g_vk_accels[slot].asMem = tlasMem;
        g_vk_accels[slot].blas = accel;
        g_vk_accels[slot].blasBuf = asBuf;
        g_vk_accels[slot].blasMem = asMem;
        g_vk_accels[slot].live = 1;
        result = (int64_t) (slot + 1);
        tlas = VK_NULL_HANDLE; tlasBuf = VK_NULL_HANDLE; tlasMem = VK_NULL_HANDLE;
        accel = VK_NULL_HANDLE; asBuf = VK_NULL_HANDLE; asMem = VK_NULL_HANDLE;
    }

tri_done:
    if (cmd) g_xpu_vk.vkFreeCommandBuffers(g_xpu_vk.device, g_xpu_vk.cmdPool, 1, &cmd);
    if (scratchBuf) g_xpu_vk.vkDestroyBuffer(g_xpu_vk.device, scratchBuf, NULL);
    if (scratchMem) g_xpu_vk.vkFreeMemory(g_xpu_vk.device, scratchMem, NULL);
    if (tlScratch) g_xpu_vk.vkDestroyBuffer(g_xpu_vk.device, tlScratch, NULL);
    if (tlScratchMem) g_xpu_vk.vkFreeMemory(g_xpu_vk.device, tlScratchMem, NULL);
    if (vMapped) g_xpu_vk.vkUnmapMemory(g_xpu_vk.device, vmem);
    if (vbuf) g_xpu_vk.vkDestroyBuffer(g_xpu_vk.device, vbuf, NULL);
    if (vmem) g_xpu_vk.vkFreeMemory(g_xpu_vk.device, vmem, NULL);
    if (instMapped) g_xpu_vk.vkUnmapMemory(g_xpu_vk.device, instMem);
    if (instBuf) g_xpu_vk.vkDestroyBuffer(g_xpu_vk.device, instBuf, NULL);
    if (instMem) g_xpu_vk.vkFreeMemory(g_xpu_vk.device, instMem, NULL);
    if (tlas) g_xpu_vk.vkDestroyAccelerationStructureKHR(g_xpu_vk.device, tlas, NULL);
    if (tlasBuf) g_xpu_vk.vkDestroyBuffer(g_xpu_vk.device, tlasBuf, NULL);
    if (tlasMem) g_xpu_vk.vkFreeMemory(g_xpu_vk.device, tlasMem, NULL);
    if (accel) g_xpu_vk.vkDestroyAccelerationStructureKHR(g_xpu_vk.device, accel, NULL);
    if (asBuf) g_xpu_vk.vkDestroyBuffer(g_xpu_vk.device, asBuf, NULL);
    if (asMem) g_xpu_vk.vkFreeMemory(g_xpu_vk.device, asMem, NULL);
    pthread_mutex_unlock(&g_xpu_vk_submit_mu);
    return result;
}

static void cajeta_xpu_vk_accel_free(int64_t handle) {
    pthread_mutex_lock(&g_xpu_vk_submit_mu);   // serialize vs build/launch + table
    struct cajeta_vk_accel* a = cajeta_xpu_vk_accel_rec(handle);
    if (!a) { pthread_mutex_unlock(&g_xpu_vk_submit_mu); return; }
    // Tear down the TLAS then the BLAS it referenced (+ each one's backing store).
    if (a->accel)
        g_xpu_vk.vkDestroyAccelerationStructureKHR(g_xpu_vk.device, a->accel, NULL);
    if (a->asBuf) g_xpu_vk.vkDestroyBuffer(g_xpu_vk.device, a->asBuf, NULL);
    if (a->asMem) g_xpu_vk.vkFreeMemory(g_xpu_vk.device, a->asMem, NULL);
    if (a->blas)
        g_xpu_vk.vkDestroyAccelerationStructureKHR(g_xpu_vk.device, a->blas, NULL);
    if (a->blasBuf) g_xpu_vk.vkDestroyBuffer(g_xpu_vk.device, a->blasBuf, NULL);
    if (a->blasMem) g_xpu_vk.vkFreeMemory(g_xpu_vk.device, a->blasMem, NULL);
    a->accel = VK_NULL_HANDLE; a->asBuf = VK_NULL_HANDLE; a->asMem = VK_NULL_HANDLE;
    a->blas = VK_NULL_HANDLE; a->blasBuf = VK_NULL_HANDLE; a->blasMem = VK_NULL_HANDLE;
    a->live = 0;
    pthread_mutex_unlock(&g_xpu_vk_submit_mu);
}

// ---- Launch: one dispatch is module + descriptor set (binding i = bindings[i])
// + pipeline + command buffer + submit + wait; `bindings` are table handles ----

static VkDescriptorType cajeta_vkb_desc_type(uint8_t kind) {
    if (kind == CAJ_VKB_TEXTURE) return VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    if (kind == CAJ_VKB_STORAGE_IMAGE) return VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    if (kind == CAJ_VKB_SAMPLER) return VK_DESCRIPTOR_TYPE_SAMPLER;
    if (kind == CAJ_VKB_ACCEL) return VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
    return VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
}

// ---- Pipeline cache --------------------------------------------------------
// ---- SPIR-V writes-mask scan: which bindings can a kernel STORE through? -----
// Pointer chains are followed from OpVariable roots; a defeated scan returns all-ones.
static uint64_t caj_vk_spv_written_mask(const uint32_t* w, size_t nwords) {
    if (nwords < 6 || w[0] != 0x07230203u) return ~0ull;
    uint32_t bound = w[3];
    if (bound == 0 || bound > (1u << 22)) return ~0ull;
    uint32_t* root = (uint32_t*) calloc(bound, sizeof(uint32_t));
    uint32_t* bind = (uint32_t*) calloc(bound, sizeof(uint32_t)); // binding+1
    uint8_t* isBuf = (uint8_t*) calloc(bound, 1);
    if (!root || !bind || !isBuf) {
        free(root); free(bind); free(isBuf);
        return ~0ull;
    }
    uint64_t mask = 0;
    int bad = 0;
#define CAJ_SPV_MARK(id)                                                       \
    do {                                                                       \
        uint32_t r_ = ((id) < bound) ? root[(id)] : 0;                         \
        if (r_ && isBuf[r_] && bind[r_]) {                                     \
            uint32_t b_ = bind[r_] - 1;                                        \
            if (b_ < 64) mask |= 1ull << b_; else bad = 1;                     \
        }                                                                      \
    } while (0)
    size_t i = 5;
    while (i < nwords) {
        uint32_t op = w[i] & 0xFFFFu;
        uint32_t wc = w[i] >> 16;
        if (wc == 0 || i + wc > nwords) { bad = 1; break; }
        const uint32_t* a = &w[i];
        switch (op) {
        case 71: // OpDecorate
            if (wc >= 4 && a[2] == 33 /*Binding*/ && a[1] < bound)
                bind[a[1]] = a[3] + 1;
            break;
        case 59: // OpVariable: result a[2], storage class a[3]
            if (wc >= 4 && a[2] < bound) {
                root[a[2]] = a[2];
                if (a[3] == 12 /*StorageBuffer*/ || a[3] == 2 /*Uniform*/)
                    isBuf[a[2]] = 1;
            }
            break;
        case 65: case 66: case 67: case 70: // access chains: base a[3]
            if (wc >= 4 && a[2] < bound && a[3] < bound)
                root[a[2]] = root[a[3]];
            break;
        case 83: case 124: // OpCopyObject / OpBitcast: operand a[3]
            if (wc >= 4 && a[2] < bound && a[3] < bound)
                root[a[2]] = root[a[3]];
            break;
        case 62: case 63: // OpStore / OpCopyMemory: target a[1]
            if (wc >= 3) CAJ_SPV_MARK(a[1]);
            break;
        case 64: // OpCopyMemorySized: target a[1]
            if (wc >= 4) CAJ_SPV_MARK(a[1]);
            break;
        case 228: // OpAtomicStore: pointer a[1]
            if (wc >= 5) CAJ_SPV_MARK(a[1]);
            break;
        case 319: // OpAtomicFlagClear: pointer a[1]
            if (wc >= 4) CAJ_SPV_MARK(a[1]);
            break;
        case 318: // OpAtomicFlagTestAndSet: pointer a[3]
            if (wc >= 6) CAJ_SPV_MARK(a[3]);
            break;
        case 4458: // OpCooperativeMatrixStoreKHR: pointer a[1]
        case 5360: // OpCooperativeMatrixStoreNV: pointer a[1]
            if (wc >= 3) CAJ_SPV_MARK(a[1]);
            break;
        case 229: case 230: case 231: case 232: case 233: case 234:
        case 235: case 236: case 237: case 238: case 239: case 240:
        case 241: case 242: // result-carrying atomics: pointer a[3]
        case 5614: case 5615: case 6035: // FMin/FMax/FAdd EXT
            if (wc >= 4) CAJ_SPV_MARK(a[3]);
            break;
        case 57: // OpFunctionCall: a pointer arg escapes the scan — mark it
            for (uint32_t k = 4; k < wc; ++k)
                if (a[k] < bound && root[a[k]]) CAJ_SPV_MARK(a[k]);
            break;
        case 12: // OpExtInst (Modf/Frexp write through a pointer operand)
            for (uint32_t k = 5; k < wc; ++k)
                if (a[k] < bound && root[a[k]]) CAJ_SPV_MARK(a[k]);
            break;
        case 169: // OpSelect over pointers: conservative
            if (wc >= 6) {
                if (a[4] < bound && root[a[4]]) CAJ_SPV_MARK(a[4]);
                if (a[5] < bound && root[a[5]]) CAJ_SPV_MARK(a[5]);
            }
            break;
        case 245: // OpPhi over pointers: conservative
            for (uint32_t k = 3; k < wc; k += 2)
                if (a[k] < bound && root[a[k]]) CAJ_SPV_MARK(a[k]);
            break;
        default:
            break;
        }
        i += wc;
    }
#undef CAJ_SPV_MARK
    free(root); free(bind); free(isBuf);
    return bad ? ~0ull : mask;
}

struct caj_vk_pipe {
    int live;
    const void* spirv;
    uint64_t len;
    unsigned bx, by, bz, sharedBytes;
    int nspec;
    int32_t spec[60];
    int n;
    uint8_t kinds[64];
    uint64_t writesMask;   // bindings the kernel can store through (bit i)
    uint64_t usedMask;     // bindings the kernel references at all (bit i)
    VkShaderModule module;
    VkDescriptorSetLayout setLayout;
    VkPipelineLayout pipeLayout;
    VkPipeline pipeline;
};
#define CAJ_VK_PIPES 1024
static struct caj_vk_pipe g_vk_pipes[CAJ_VK_PIPES];
static int g_vk_pipe_count;

static int caj_record_wave(const char* name, int backend);

// Whether a pipeline can run `w` lanes per subgroup: pinned through size control, or the device's only width.
static int caj_vk_wave_runnable(uint32_t w) {
    if (g_xpu_vk.defaultSubgroupSize == 0u) return 1;
    if (g_xpu_vk.sizeCtlFeature && w >= g_xpu_vk.minSubgroupSize && w <= g_xpu_vk.maxSubgroupSize)
        return 1;
    return g_xpu_vk.defaultSubgroupSize == w
        && (!g_xpu_vk.sizeCtlFeature
            || (g_xpu_vk.minSubgroupSize == w && g_xpu_vk.maxSubgroupSize == w));
}

// The default of SpecId `id`'s OpSpecConstant in a module, or 0 when it declares none.
static uint32_t caj_vk_spv_spec_default(const void* spirv, uint64_t len, uint32_t id) {
    const uint32_t* w = (const uint32_t*) spirv;
    const uint64_t nw = len / 4;
    uint32_t target = 0;
    for (uint64_t i = 5; i < nw;) {
        const uint32_t wc = w[i] >> 16, op = w[i] & 0xFFFF;
        if (wc == 0 || i + wc > nw) return 0;
        if (op == 71 && wc >= 4 && w[i + 2] == 1 && w[i + 3] == id) target = w[i + 1];
        if (op == 50 && wc >= 4 && target && w[i + 2] == target) return w[i + 3];
        if (op == 54) return 0;
        i += wc;
    }
    return 0;
}

// The "$pt" layout floor of a module: the low byte of SpecId 1001's default (bit 8 marks Shared staging); 0 for none.
static uint32_t caj_vk_pt_floor(const void* spirv, uint64_t len) {
    return caj_vk_spv_spec_default(spirv, len, 1001u) & 0xFFu;
}

// Whether a module stages a tile through Shared memory, so below 32 lanes it runs only in a one-wave block.
static int caj_vk_pt_stages_shared(const void* spirv, uint64_t len) {
    return (caj_vk_spv_spec_default(spirv, len, 1001u) & 0x100u) != 0;
}

// The "$pt" layout width for a module whose floor is `floor`, with the subgroup width it runs over in `*subgroup`:
// 32 where 32 runs, else the widest of 16 and 8 that runs, else 32-lane segments of a wider fixed subgroup;
// CAJETA_XPU_VK_PT_LAYOUT and CAJETA_XPU_VK_PT_SUBGROUP force either. 0 when no width reaches the floor.
static uint32_t caj_vk_pt_layout(uint32_t floor, uint32_t* subgroup) {
    const char* fp = getenv("CAJETA_XPU_VK_PT_SUBGROUP");
    const char* fl = getenv("CAJETA_XPU_VK_PT_LAYOUT");
    uint32_t P = 0;
    if (fp && *fp) {
        uint32_t want = (uint32_t) strtoul(fp, NULL, 10);
        if (want >= 4 && (want & (want - 1)) == 0 && caj_vk_wave_runnable(want)) P = want;
        static int said = 0;
        if (!P && !said) {
            said = 1;
            fprintf(stderr, "cajeta.xpu: note: CAJETA_XPU_VK_PT_SUBGROUP=%s: this device cannot pin %s-lane "
                    "subgroups\n", fp, fp);
        }
    }
    static const uint32_t order[] = {32u, 16u, 8u, 64u, 128u};
    for (size_t k = 0; !P && k < sizeof(order) / sizeof(order[0]); ++k)
        if (caj_vk_wave_runnable(order[k])) P = order[k];
    if (!P) return 0;
    uint32_t L = P < 32u ? P : 32u;
    if (fl && *fl) {
        uint32_t want = (uint32_t) strtoul(fl, NULL, 10);
        if (want >= 4 && want <= L && (want & (want - 1)) == 0) L = want;
    }
    if (L < (floor ? floor : 32u)) return 0;
    if (subgroup) *subgroup = P;
    return L;
}

static struct caj_vk_pipe* caj_vk_pipe_get(
        const void* spirv, uint64_t len, const char* entry,
        const uint8_t* kinds, int n,
        unsigned bx, unsigned by, unsigned bz, unsigned sharedBytes,
        int userSpecCount, const int32_t* userSpecValues) {
    int nUser = userSpecCount;
    int valBefore = 0;
    const char* capName = NULL;
    uint32_t capMissing = 0;
    if (nUser < 0) nUser = 0;
    if (nUser > 60) nUser = 60;
    for (int i = 0; i < g_vk_pipe_count; ++i) {
        struct caj_vk_pipe* P = &g_vk_pipes[i];
        if (!P->live || P->spirv != spirv || P->len != len) continue;
        if (P->bx != bx || P->by != by || P->bz != bz
                || P->sharedBytes != sharedBytes || P->n != n
                || P->nspec != nUser)
            continue;
        if (nUser && memcmp(P->spec, userSpecValues,
                            (size_t) nUser * sizeof(int32_t)) != 0)
            continue;
        if (memcmp(P->kinds, kinds, (size_t) n) != 0) continue;
        return P;
    }
    if (g_vk_pipe_count >= CAJ_VK_PIPES) {
        fprintf(stderr, "cajeta.xpu.vulkan: pipeline cache FULL (%d) for "
                "kernel '%s'\n", CAJ_VK_PIPES, entry ? entry : "?");
        return NULL;
    }
    struct caj_vk_pipe* P = &g_vk_pipes[g_vk_pipe_count];
    memset(P, 0, sizeof(*P));
    P->spirv = spirv; P->len = len;
    P->bx = bx; P->by = by; P->bz = bz; P->sharedBytes = sharedBytes;
    P->nspec = nUser;
    if (nUser) memcpy(P->spec, userSpecValues,
                      (size_t) nUser * sizeof(int32_t));
    P->n = n;
    memcpy(P->kinds, kinds, (size_t) n);
    P->writesMask = caj_vk_spv_written_mask((const uint32_t*) spirv,
                                            (size_t) (len / 4));
    P->usedMask = __cajeta_xpu_vk_spv_used_mask((const uint32_t*) spirv, (size_t) (len / 4));

    capMissing = __cajeta_xpu_vk_spv_missing_capability(
        (const uint32_t*) spirv, (size_t) (len / 4), g_xpu_vk.caps, &capName);
    if (capMissing) {
        fprintf(stderr, "cajeta.xpu.vulkan: kernel '%s' declares SPIR-V capability "
                "%s (%u), which this device has not enabled; refusing the module\n",
                entry ? entry : "?", capName ? capName : "?", (unsigned) capMissing);
        goto fail;
    }
    VkShaderModuleCreateInfo smci;
    memset(&smci, 0, sizeof(smci));
    smci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    smci.codeSize = (size_t) len;
    smci.pCode = (const uint32_t*) spirv;
    valBefore = g_xpu_vk.validationFatal;
    if (g_xpu_vk.vkCreateShaderModule(g_xpu_vk.device, &smci, NULL,
                                      &P->module) != VK_SUCCESS)
        goto fail;
    if (g_xpu_vk.validationFatal != valBefore) {
        fprintf(stderr, "cajeta.xpu.vulkan: kernel '%s': the validation layer rejected "
                "the module; refusing it: %s\n", entry ? entry : "?", g_xpu_vk.validationMsg);
        goto fail;
    }

    {
        VkDescriptorSetLayoutBinding binds[64];
        memset(binds, 0, sizeof(binds[0]) * n);
        for (int i = 0; i < n; ++i) {
            binds[i].binding = (uint32_t) i;
            binds[i].descriptorType = cajeta_vkb_desc_type(kinds[i]);
            binds[i].descriptorCount =
                (kinds[i] == CAJ_VKB_BUFFER_ARRAY) ? CAJ_VK_BINDLESS_MAX : 1;
            binds[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        }
        VkDescriptorSetLayoutCreateInfo slci;
        memset(&slci, 0, sizeof(slci));
        slci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        slci.bindingCount = (uint32_t) n;
        slci.pBindings = binds;
        if (g_xpu_vk.vkCreateDescriptorSetLayout(g_xpu_vk.device, &slci, NULL,
                                                 &P->setLayout) != VK_SUCCESS)
            goto fail;
    }
    {
        VkPipelineLayoutCreateInfo plci;
        memset(&plci, 0, sizeof(plci));
        plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        plci.setLayoutCount = 1;
        plci.pSetLayouts = &P->setLayout;
        if (g_xpu_vk.vkCreatePipelineLayout(g_xpu_vk.device, &plci, NULL,
                                            &P->pipeLayout) != VK_SUCCESS)
            goto fail;
    }
    {
        // Spec constants: SpecId 0/1/2 = block dims, 3 = dynamic shared length in
        // 4-byte elements, 4+i = user Spec slot i — all baked in at creation.
        enum { CAJ_VK_FIRST_USER_SPEC_ID = 4, CAJ_VK_LANE_MAP_SPEC_ID = 1000, CAJ_VK_PT_LAYOUT_SPEC_ID = 1001 };
        uint32_t specData[67];
        VkSpecializationMapEntry specEntries[67];
        specData[0] = bx; specData[1] = by; specData[2] = bz;
        specData[3] = sharedBytes / 4u;
        for (int i = 0; i < 4; ++i)
            specEntries[i] = (VkSpecializationMapEntry){
                (uint32_t) i, (uint32_t) (i * sizeof(uint32_t)),
                sizeof(uint32_t) };
        for (int i = 0; i < nUser; ++i) {
            specData[4 + i] = (uint32_t) userSpecValues[i];
            specEntries[4 + i] = (VkSpecializationMapEntry){
                (uint32_t) (CAJ_VK_FIRST_USER_SPEC_ID + i),
                (uint32_t) ((4 + i) * sizeof(uint32_t)), sizeof(uint32_t) };
        }
        specData[4 + nUser] = g_xpu_vk.laneMap;
        specEntries[4 + nUser] = (VkSpecializationMapEntry){
            CAJ_VK_LANE_MAP_SPEC_ID, (uint32_t) ((4 + nUser) * sizeof(uint32_t)),
            sizeof(uint32_t) };
        uint32_t ptSubgroup = 0;
        const uint32_t ptFloor = caj_vk_pt_floor(spirv, len);
        const uint32_t ptLayout = ptFloor ? caj_vk_pt_layout(ptFloor, &ptSubgroup) : 0;
        specData[5 + nUser] = ptLayout ? ptLayout : ptFloor;
        specEntries[5 + nUser] = (VkSpecializationMapEntry){
            CAJ_VK_PT_LAYOUT_SPEC_ID, (uint32_t) ((5 + nUser) * sizeof(uint32_t)), sizeof(uint32_t) };
        VkSpecializationInfo specInfo;
        specInfo.mapEntryCount = (uint32_t) (6 + nUser);
        specInfo.pMapEntries = specEntries;
        specInfo.dataSize = (size_t) (6 + nUser) * sizeof(uint32_t);
        specInfo.pData = specData;

        VkComputePipelineCreateInfo cpci;
        memset(&cpci, 0, sizeof(cpci));
        cpci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        cpci.stage.module = P->module;
        cpci.stage.pName = entry;
        cpci.stage.pSpecializationInfo = &specInfo;
        cpci.layout = P->pipeLayout;
#if defined(VK_VERSION_1_3)
        // Pin wave32: RADV's gfx11 wave64 default HANGS the cooperating kernels.
        VkPipelineShaderStageRequiredSubgroupSizeCreateInfo rss;
        /* A declared @Wave(width) is requested exactly; an undeclared kernel gets 32, or 64
         * when its entry name carries "W64". */
        uint32_t want = 32u;
        int declared = entry ? caj_record_wave(entry, /*CAJ_XPU_VULKAN=*/2) : 0;
        const char* virt = entry ? strstr(entry, "$v") : NULL;
        if (virt && virt[2] >= '0' && virt[2] <= '9') declared = atoi(virt + 2);
        if (declared >= 2) want = (uint32_t) declared;
        else if (ptLayout) want = ptSubgroup;
        else if (entry && strstr(entry, "W64") && g_xpu_vk.maxSubgroupSize >= 64u) want = 64u;
        if (g_xpu_vk.sizeCtlFeature && want >= g_xpu_vk.minSubgroupSize
                && want <= g_xpu_vk.maxSubgroupSize) {
            memset(&rss, 0, sizeof(rss));
            rss.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO;
            rss.requiredSubgroupSize = want;
            cpci.stage.pNext = &rss;
            if (g_xpu_vk.fullSubgroupsFeature && ((uint64_t) bx * by * bz) % want == 0u)
                cpci.stage.flags |=
                    VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT;
        }
#endif
        if (g_xpu_vk.vkCreateComputePipelines(g_xpu_vk.device, VK_NULL_HANDLE,
                                              1, &cpci, NULL, &P->pipeline)
                != VK_SUCCESS)
            goto fail;
    }
    if (getenv("CAJETA_XPU_VK_SYNC_LOG"))
        fprintf(stderr, "cajeta.xpu.vulkan: pipeline %s\n", entry ? entry : "?");
    P->live = 1;
    g_vk_pipe_count++;
    return P;
fail:
    fprintf(stderr, "cajeta.xpu.vulkan: pipeline build FAILED for kernel "
            "'%s'\n", entry ? entry : "?");
    if (P->pipeline) g_xpu_vk.vkDestroyPipeline(g_xpu_vk.device, P->pipeline, NULL);
    if (P->pipeLayout) g_xpu_vk.vkDestroyPipelineLayout(g_xpu_vk.device, P->pipeLayout, NULL);
    if (P->setLayout) g_xpu_vk.vkDestroyDescriptorSetLayout(g_xpu_vk.device, P->setLayout, NULL);
    if (P->module) g_xpu_vk.vkDestroyShaderModule(g_xpu_vk.device, P->module, NULL);
    memset(P, 0, sizeof(*P));
    return NULL;
}

// ---- Descriptor marshalling: one dispatch's writes; the caller holds the mutex ----
static struct {
    VkDescriptorBufferInfo bufInfos[64];
    VkDescriptorBufferInfo arrInfos[64 * CAJ_VK_BINDLESS_MAX];
    VkDescriptorImageInfo imgInfos[64];
    VkWriteDescriptorSet writes[64];
    VkWriteDescriptorSetAccelerationStructureKHR accelInfos[64];
    VkAccelerationStructureKHR accelHandles[64];
    // Per-binding byte ranges of THIS dispatch, harvested for barrier elision.
    VkBuffer rngBuf[64];
    VkDeviceSize rngOff[64];
    VkDeviceSize rngEnd[64];
    uint8_t rngIsBuf[64];
    int sawImage;      // dispatch binds an image (sampled or storage)
    int sawArray;      // dispatch binds a bindless buffer array
} g_vk_ws;

static int caj_vk_marshal_writes(VkDescriptorSet descSet,
                                 const int64_t* bindings,
                                 const uint8_t* kinds, int n, uint64_t used, int noteBound) {
    memset(g_vk_ws.writes, 0, sizeof(g_vk_ws.writes[0]) * n);
    memset(g_vk_ws.imgInfos, 0, sizeof(g_vk_ws.imgInfos[0]) * n);
    memset(g_vk_ws.accelInfos, 0, sizeof(g_vk_ws.accelInfos[0]) * n);
    memset(g_vk_ws.rngIsBuf, 0, sizeof(g_vk_ws.rngIsBuf[0]) * n);
    g_vk_ws.sawImage = 0;
    g_vk_ws.sawArray = 0;
    uint32_t nw = 0;
    for (int i = 0; i < n; ++i) {
        // The layout keeps an unreferenced buffer's binding; its descriptor may stay unwritten.
        if (kinds[i] == CAJ_VKB_BUFFER && !((used >> i) & 1u)) continue;
        VkWriteDescriptorSet* w = &g_vk_ws.writes[nw++];
        w->sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w->dstSet = descSet;
        w->dstBinding = (uint32_t) i;
        w->descriptorCount = 1;
        w->descriptorType = cajeta_vkb_desc_type(kinds[i]);
        if (kinds[i] == CAJ_VKB_ACCEL) {
            struct cajeta_vk_accel* a = cajeta_xpu_vk_accel_rec(bindings[i]);
            if (!a) return 0;
            g_vk_ws.accelHandles[i] = a->accel;
            g_vk_ws.accelInfos[i].sType =
                VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR;
            g_vk_ws.accelInfos[i].accelerationStructureCount = 1;
            g_vk_ws.accelInfos[i].pAccelerationStructures =
                &g_vk_ws.accelHandles[i];
            w->pNext = &g_vk_ws.accelInfos[i];
        } else if (kinds[i] == CAJ_VKB_TEXTURE) {
            struct cajeta_vk_tex* t = cajeta_xpu_vk_tex_rec(bindings[i]);
            if (!t) return 0;
            g_vk_ws.sawImage = 1;
            g_vk_ws.imgInfos[i].imageView = t->view;
            g_vk_ws.imgInfos[i].imageLayout =
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            w->pImageInfo = &g_vk_ws.imgInfos[i];
        } else if (kinds[i] == CAJ_VKB_STORAGE_IMAGE) {
            // GENERAL is the only layout valid for OpImageWrite.
            struct cajeta_vk_tex* t = cajeta_xpu_vk_tex_rec(bindings[i]);
            if (!t) return 0;
            g_vk_ws.sawImage = 1;
            g_vk_ws.imgInfos[i].imageView = t->view;
            g_vk_ws.imgInfos[i].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
            w->pImageInfo = &g_vk_ws.imgInfos[i];
        } else if (kinds[i] == CAJ_VKB_SAMPLER) {
            g_vk_ws.imgInfos[i].sampler = (VkSampler) (uintptr_t) bindings[i];
            if (g_vk_ws.imgInfos[i].sampler == VK_NULL_HANDLE) return 0;
            w->pImageInfo = &g_vk_ws.imgInfos[i];
        } else if (kinds[i] == CAJ_VKB_BUFFER_ARRAY) {
            // Bind CAJ_VK_BINDLESS_MAX descriptors, padding with element 0.
            const int64_t* arr = (const int64_t*) (intptr_t) bindings[i];
            int64_t cnt = arr ? arr[0] : 0;
            if (cnt < 1 || cnt > CAJ_VK_BINDLESS_MAX) return 0;
            g_vk_ws.sawArray = 1;
            VkDescriptorBufferInfo* row =
                &g_vk_ws.arrInfos[i * CAJ_VK_BINDLESS_MAX];
            for (int e = 0; e < CAJ_VK_BINDLESS_MAX; ++e) {
                int64_t h = arr[1 + (e < (int) cnt ? e : 0)];
                struct cajeta_vk_buf* r = cajeta_xpu_vk_rec(h);
                if (!r) return 0;
                row[e].buffer = r->buffer;
                row[e].offset = r->view_offset;
                row[e].range = VK_WHOLE_SIZE;
                if (noteBound) caj_vk_bound_note((void*) r->buffer);
            }
            w->descriptorCount = CAJ_VK_BINDLESS_MAX;
            w->pBufferInfo = row;
        } else {
            struct cajeta_vk_buf* r = cajeta_xpu_vk_rec(bindings[i]);
            if (!r) return 0;
            g_vk_ws.bufInfos[i].buffer = r->buffer;
            g_vk_ws.bufInfos[i].offset = r->view_offset;
            g_vk_ws.bufInfos[i].range = VK_WHOLE_SIZE;
            g_vk_ws.rngBuf[i] = r->buffer;
            g_vk_ws.rngOff[i] = r->view_offset;
            g_vk_ws.rngEnd[i] = r->view_offset + r->size;
            g_vk_ws.rngIsBuf[i] = 1;
            w->pBufferInfo = &g_vk_ws.bufInfos[i];
            if (noteBound) caj_vk_bound_note((void*) r->buffer);
        }
    }
    if (nw) g_xpu_vk.vkUpdateDescriptorSets(g_xpu_vk.device, nw, g_vk_ws.writes, 0, NULL);
    return 1;
}

// Storage images must be GENERAL before dispatch; when already GENERAL the barrier is
// a write->read/write dependency instead of a transition.
static void caj_vk_record_image_transitions(VkCommandBuffer cmd,
                                            const int64_t* bindings,
                                            const uint8_t* kinds, int n) {
    for (int i = 0; i < n; ++i) {
        if (kinds[i] != CAJ_VKB_STORAGE_IMAGE) continue;
        struct cajeta_vk_tex* t = cajeta_xpu_vk_tex_rec(bindings[i]);
        if (!t) continue;
        int wasGeneral = (t->layout == VK_IMAGE_LAYOUT_GENERAL);
        VkImageMemoryBarrier toGen;
        memset(&toGen, 0, sizeof(toGen));
        toGen.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        toGen.oldLayout = t->layout;
        toGen.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        toGen.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toGen.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toGen.image = t->image;
        toGen.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        toGen.subresourceRange.levelCount = 1;
        toGen.subresourceRange.layerCount = 1;
        toGen.srcAccessMask = wasGeneral ? VK_ACCESS_SHADER_WRITE_BIT : 0;
        toGen.dstAccessMask =
            VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;
        g_xpu_vk.vkCmdPipelineBarrier(
            cmd,
            wasGeneral ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT
                       : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0,
            0, NULL, 0, NULL, 1, &toGen);
        t->layout = VK_IMAGE_LAYOUT_GENERAL;
    }
}

// ---- Batch machinery -------------------------------------------------------
static VkDescriptorPool caj_vk_batch_make_pool(void) {
    VkDescriptorPoolSize sizes[5];
    sizes[0] = (VkDescriptorPoolSize){ VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 4096 };
    sizes[1] = (VkDescriptorPoolSize){ VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 128 };
    sizes[2] = (VkDescriptorPoolSize){ VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 128 };
    sizes[3] = (VkDescriptorPoolSize){ VK_DESCRIPTOR_TYPE_SAMPLER, 64 };
    sizes[4] = (VkDescriptorPoolSize){
        VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 32 };
    VkDescriptorPoolCreateInfo dpci;
    memset(&dpci, 0, sizeof(dpci));
    dpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    dpci.maxSets = 256;
    dpci.poolSizeCount = g_xpu_vk.rayQuery ? 5 : 4;
    dpci.pPoolSizes = sizes;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    if (g_xpu_vk.vkCreateDescriptorPool(g_xpu_vk.device, &dpci, NULL, &pool)
            != VK_SUCCESS)
        return VK_NULL_HANDLE;
    return pool;
}

// Allocate one set from the batch's pool chain, growing it on exhaustion.
static int caj_vk_batch_alloc_set(VkDescriptorSetLayout layout,
                                  VkDescriptorSet* out) {
    for (;;) {
        struct caj_vk_ring_slot* sl = &g_vk_batch.slot[g_vk_batch.cur];
        if (sl->poolCursor >= sl->npools) {
            if (sl->npools >= CAJ_VK_BATCH_POOLS) return 0;
            VkDescriptorPool pool = caj_vk_batch_make_pool();
            if (!pool) return 0;
            sl->pools[sl->npools++].pool = pool;
        }
        VkDescriptorSetAllocateInfo dsai;
        memset(&dsai, 0, sizeof(dsai));
        dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        dsai.descriptorPool = sl->pools[sl->poolCursor].pool;
        dsai.descriptorSetCount = 1;
        dsai.pSetLayouts = &layout;
        VkResult r = g_xpu_vk.vkAllocateDescriptorSets(g_xpu_vk.device, &dsai,
                                                       out);
        if (r == VK_SUCCESS) return 1;
        sl->poolCursor++;   // pool exhausted (or fragmented): next
    }
}

// ---- Barrier elision -------------------------------------------------------
// A dispatch needs a barrier only when a binding overlaps a byte range written
// since the last one, or its own write overlaps one read since the last one.
struct caj_vk_range { VkBuffer buf; VkDeviceSize off, end; };
#define CAJ_VK_UNSYNC_W 192
#define CAJ_VK_UNSYNC_R 384
static struct {
    struct caj_vk_range w[CAJ_VK_UNSYNC_W]; int nw;
    struct caj_vk_range r[CAJ_VK_UNSYNC_R]; int nr;
} g_vk_unsync;
static int g_vk_elide = -1;      // -1 unread, 0 off (control), 1 on
static int g_vk_sync_log = 0;
static unsigned g_vk_stat_disp, g_vk_stat_barrier, g_vk_stat_early;

static void caj_vk_unsync_clear(void) {
    g_vk_unsync.nw = 0;
    g_vk_unsync.nr = 0;
}
static int caj_vk_range_hits(const struct caj_vk_range* list, int n,
                             VkBuffer buf, VkDeviceSize off,
                             VkDeviceSize end) {
    for (int i = 0; i < n; ++i)
        if (list[i].buf == buf && list[i].off < end && off < list[i].end)
            return 1;
    return 0;
}

static int caj_vk_batch_begin(void) {
    if (g_vk_batch.open) return 1;
    if (!g_vk_batch.inited) {
        VkCommandBufferAllocateInfo cbai;
        memset(&cbai, 0, sizeof(cbai));
        cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cbai.commandPool = g_xpu_vk.cmdPool;
        cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cbai.commandBufferCount = CAJ_VK_BATCH_CMDS;
        if (g_xpu_vk.vkAllocateCommandBuffers(g_xpu_vk.device, &cbai,
                                              g_vk_batch.cmds) != VK_SUCCESS)
            return 0;
        VkFenceCreateInfo fci;
        memset(&fci, 0, sizeof(fci));
        fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        if (g_xpu_vk.vkCreateFence(g_xpu_vk.device, &fci, NULL,
                                   &g_vk_batch.fence) != VK_SUCCESS)
            return 0;
        for (int i = 0; i < CAJ_VK_BATCH_CMDS; ++i)
            if (g_xpu_vk.vkCreateFence(g_xpu_vk.device, &fci, NULL,
                                       &g_vk_batch.slot[i].fence) != VK_SUCCESS)
                return 0;
        g_vk_batch.inited = 1;
    }
    VkCommandBufferBeginInfo cbbi;
    memset(&cbbi, 0, sizeof(cbbi));
    cbbi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    g_vk_batch.cur = 0;
    if (g_xpu_vk.vkBeginCommandBuffer(g_vk_batch.cmds[0], &cbbi) != VK_SUCCESS)
        return 0;
    g_vk_batch.open = 1;
    g_vk_batch.dispatches = 0;
    g_vk_batch.chunkDispatches = 0;
    g_vk_batch.chunksFlown = 0;
    // The cadence knobs are read per batch (a test sweeps them in one process):
    // CAJETA_XPU_VK_NOCHUNK one submit at flush; CAJETA_XPU_VK_CHUNK=N both sizes;
    // CAJETA_XPU_VK_FIRST_CHUNK=M the first alone; CAJETA_XPU_VK_CHUNK_RAMP=G (1 = fixed).
    {
        const char* c = getenv("CAJETA_XPU_VK_CHUNK");
        const char* f = getenv("CAJETA_XPU_VK_FIRST_CHUNK");
        const unsigned chunk = (c && atoi(c) > 0) ? (unsigned) atoi(c) : CAJ_VK_CHUNK_DISPATCHES;
        unsigned first = (c && atoi(c) > 0) ? chunk : CAJ_VK_FIRST_CHUNK_DISPATCHES;
        if (f && atoi(f) > 0) first = (unsigned) atoi(f);
        const char* r = getenv("CAJETA_XPU_VK_CHUNK_RAMP");
        if (getenv("CAJETA_XPU_VK_NOCHUNK")) { g_vk_batch.chunk = 0; g_vk_batch.firstChunk = 0; }
        else { g_vk_batch.chunk = chunk; g_vk_batch.firstChunk = first; }
        g_vk_batch.ramp = r ? (atoi(r) > 1 ? (unsigned) atoi(r) : 0) : CAJ_VK_CHUNK_RAMP;
        g_vk_sync_log = getenv("CAJETA_XPU_VK_SYNC_LOG") ? 1 : 0;
        g_vk_stat_disp = 0;      // the flush line counts this batch alone
        g_vk_stat_barrier = 0;
        g_vk_stat_early = 0;
        g_vk_batch.adapt = getenv("CAJETA_XPU_VK_NOADAPT") ? 0 : 1;
    }
    g_vk_batch.lastSlot = -1;
    memset(g_vk_batch.bound, 0, sizeof(g_vk_batch.bound));
    memset(g_vk_batch.boundWriteSeq, 0, sizeof(g_vk_batch.boundWriteSeq));
    memset(g_vk_batch.boundTouchSeq, 0, sizeof(g_vk_batch.boundTouchSeq));
    g_vk_batch.nbound = 0;
    g_vk_batch.boundOverflow = 0;
    g_vk_batch.chunkHasEvent = 0;
    caj_vk_unsync_clear();   // flush waited on the fence: GPU is idle
    return 1;
}

// Hand the open chunk to the GPU (fenceless) and record into the next ring slot.
static void caj_vk_batch_submit_chunk(void) {
    if (!g_vk_batch.open || (g_vk_batch.chunkDispatches == 0 && !g_vk_batch.chunkHasEvent)) return;
    g_vk_batch.chunkHasEvent = 0;
    g_xpu_vk.vkEndCommandBuffer(g_vk_batch.cmds[g_vk_batch.cur]);
    VkSubmitInfo si;
    memset(&si, 0, sizeof(si));
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &g_vk_batch.cmds[g_vk_batch.cur];
    struct caj_vk_ring_slot* sl = &g_vk_batch.slot[g_vk_batch.cur];
    if (g_xpu_vk.vkQueueSubmit(g_xpu_vk.queue, 1, &si, sl->fence) == VK_SUCCESS) {
        sl->inflight = 1;
        sl->scalarEnd = g_vk_scalar_arena.cur;
    } else {
        fprintf(stderr, "cajeta.xpu.vulkan: chunk submit FAILED "
                "(%u dispatches dropped)\n", g_vk_batch.chunkDispatches);
    }
    g_vk_batch.chunksFlown++;
    g_vk_batch.chunkDispatches = 0;
    g_vk_batch.lastSlot = g_vk_batch.cur;
    g_vk_batch.cur = (g_vk_batch.cur + 1) % CAJ_VK_BATCH_CMDS;
    caj_vk_ring_reclaim(g_vk_batch.cur);   // the oldest chunk: long done when the ring is deep
    VkCommandBufferBeginInfo cbbi;
    memset(&cbbi, 0, sizeof(cbbi));
    cbbi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (g_xpu_vk.vkBeginCommandBuffer(g_vk_batch.cmds[g_vk_batch.cur], &cbbi)
            != VK_SUCCESS) {
        fprintf(stderr, "cajeta.xpu.vulkan: chunk begin FAILED — "
                "batch closed early\n");
        g_vk_batch.open = 0;
    }
}

// Land the open batch: final barrier, one submit, fence wait, then reclaim.
static void cajeta_xpu_vk_flush(void) {
    pthread_mutex_lock(&g_xpu_vk_submit_mu);
    if (!g_vk_batch.open) {
        pthread_mutex_unlock(&g_xpu_vk_submit_mu);
        return;
    }
    g_vk_batch.open = 0;   // no re-entry through the frees below
    if (g_vk_batch.dispatches > 0) {
        VkMemoryBarrier mb;
        memset(&mb, 0, sizeof(mb));
        mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        g_xpu_vk.vkCmdPipelineBarrier(
            g_vk_batch.cmds[g_vk_batch.cur],
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    }
    g_xpu_vk.vkEndCommandBuffer(g_vk_batch.cmds[g_vk_batch.cur]);
    // The final submit carries the fence; queue order makes it cover every chunk.
    if (g_vk_batch.chunkDispatches > 0 || g_vk_batch.chunksFlown > 0) {
        VkSubmitInfo si;
        memset(&si, 0, sizeof(si));
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &g_vk_batch.cmds[g_vk_batch.cur];
        if (g_xpu_vk.vkQueueSubmit(g_xpu_vk.queue, 1, &si, g_vk_batch.fence)
                == VK_SUCCESS) {
            const int64_t waitStart = __cajeta_currentTimeNanos();
            VkResult wr = g_xpu_vk.vkWaitForFences(
                g_xpu_vk.device, 1, &g_vk_batch.fence, VK_TRUE, ~0ull);
            const int64_t waitEnd = __cajeta_currentTimeNanos();
            if (wr != VK_SUCCESS)
                fprintf(stderr, "cajeta.xpu.vulkan: batch fence wait FAILED "
                        "(%d) after %u dispatches\n", (int) wr,
                        g_vk_batch.dispatches);
            g_xpu_vk.vkResetFences(g_xpu_vk.device, 1, &g_vk_batch.fence);
            __cajeta_prof_vk_note_wait(0, waitStart, waitEnd);
            if (wr == VK_SUCCESS) {
                g_vk_awaited_seq = g_vk_dispatch_seq;
                caj_vk_bprof_resolve(waitEnd, -1);
            }
        } else {
            fprintf(stderr, "cajeta.xpu.vulkan: batch submit FAILED "
                    "(%u dispatches dropped)\n", g_vk_batch.chunkDispatches);
        }
    }
    if (g_vk_sync_log && g_vk_stat_disp) {
        fprintf(stderr, "cajeta.xpu.vulkan: sync-log %u dispatches, "
                "%u barriers elided to %u, %u early, %u chunks, first %u", g_vk_stat_disp,
                g_vk_stat_disp > 0 ? g_vk_stat_disp - 1 : 0,
                g_vk_stat_barrier, g_vk_stat_early, g_vk_batch.chunksFlown, g_vk_batch.firstChunk);
        if (g_vk_batch.ramp) fprintf(stderr, ", ramp %u", g_vk_batch.ramp);
        fputc('\n', stderr);
        g_vk_stat_disp = 0;
        g_vk_stat_barrier = 0;
    }
    for (int i = 0; i < CAJ_VK_BATCH_CMDS; ++i)
        caj_vk_ring_reclaim(i);   // the final fence covered every chunk: no wait
    for (int i = 0; i < g_vk_batch.npendingFree; ++i)
        cajeta_xpu_vk_free_now(g_vk_batch.pendingFree[i]);
    g_vk_batch.npendingFree = 0;
    for (int i = 0; i < g_vk_batch.npendingView; ++i)
        cajeta_xpu_vk_view_release_now(g_vk_batch.pendingView[i]);
    g_vk_batch.npendingView = 0;
    for (int i = 0; i < g_vk_batch.npendingSampler; ++i)
        g_xpu_vk.vkDestroySampler(
            g_xpu_vk.device,
            (VkSampler) (uintptr_t) g_vk_batch.pendingSampler[i], NULL);
    g_vk_batch.npendingSampler = 0;
    g_vk_batch.dispatches = 0;
    g_vk_scalar_arena.cur = 0;   // fence waited: every slot is consumed
    g_vk_scalar_arena.retired = 0;
    pthread_mutex_unlock(&g_xpu_vk_submit_mu);
}

// ---- Batched record path ---------------------------------------------------
// Dispatches the open chunk holds before it submits: the first chunk goes early so the
// device starts while the host records the rest; later chunks are fixed or ramp up to the cap.
// True when every chunk handed to the device this batch has completed (queue order: the last one).
static int caj_vk_device_idle(void) {
    if (g_vk_batch.lastSlot < 0) return 0;
    struct caj_vk_ring_slot* sl = &g_vk_batch.slot[g_vk_batch.lastSlot];
    return !sl->inflight || g_xpu_vk.vkGetFenceStatus(g_xpu_vk.device, sl->fence) == VK_SUCCESS;
}

static unsigned caj_vk_chunk_limit(void) {
    if (g_vk_batch.chunksFlown == 0) return g_vk_batch.firstChunk;
    if (!g_vk_batch.ramp) return g_vk_batch.chunk;
    unsigned lim = g_vk_batch.firstChunk;
    for (unsigned i = 0; i < g_vk_batch.chunksFlown && lim < g_vk_batch.chunk; i++) lim *= g_vk_batch.ramp;
    return lim < g_vk_batch.chunk ? lim : g_vk_batch.chunk;
}

static int caj_vk_launch_batched(struct caj_vk_pipe* P,
                                 const int64_t* bindings,
                                 const uint8_t* kinds, int n,
                                 unsigned gx, unsigned gy, unsigned gz,
                                 int64_t profLaunch) {
    if (!caj_vk_batch_begin()) return 0;
    const int prof = profLaunch != 0 && caj_vk_bprof_ready();
    // A chunk holds at most one query pool of brackets: submit it rather than drop one.
    if (prof && g_vk_bprof.slot[g_vk_batch.cur].n >= CAJ_VK_PROF_CHUNK_MAX
            && g_vk_batch.chunkDispatches > 0)
        caj_vk_batch_submit_chunk();
    if (!g_vk_batch.open) return 0;
    VkDescriptorSet ds = VK_NULL_HANDLE;
    if (!caj_vk_batch_alloc_set(P->setLayout, &ds)) {
        // Pool chain exhausted mid-batch: land what is recorded, start fresh.
        cajeta_xpu_vk_flush();
        if (!caj_vk_batch_begin()) return 0;
        if (!caj_vk_batch_alloc_set(P->setLayout, &ds)) return 0;
    }
    if (!caj_vk_marshal_writes(ds, bindings, kinds, n, P->usedMask, /*noteBound=*/1))
        return 0;
    if (g_vk_elide < 0) g_vk_elide = getenv("CAJETA_XPU_VK_NOELIDE") ? 0 : 1;
    int needSync;
    if (!g_vk_elide || g_vk_ws.sawImage || g_vk_ws.sawArray) {
        needSync = 1;   // opaque to the tracker: keep the old full barrier
    } else {
        needSync = 0;
        for (int i = 0; i < n && !needSync; ++i) {
            if (!g_vk_ws.rngIsBuf[i]) continue;
            int isWrite = (int) ((P->writesMask >> i) & 1u);
            // RAW / WAW: anything touching an unsynced write.
            if (caj_vk_range_hits(g_vk_unsync.w, g_vk_unsync.nw,
                                  g_vk_ws.rngBuf[i], g_vk_ws.rngOff[i],
                                  g_vk_ws.rngEnd[i]))
                needSync = 1;
            // WAR: our write over an unsynced read.
            else if (isWrite &&
                     caj_vk_range_hits(g_vk_unsync.r, g_vk_unsync.nr,
                                       g_vk_ws.rngBuf[i], g_vk_ws.rngOff[i],
                                       g_vk_ws.rngEnd[i]))
                needSync = 1;
        }
    }
    if (needSync && g_vk_batch.dispatches > 0) {
        VkMemoryBarrier mb;
        memset(&mb, 0, sizeof(mb));
        mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        mb.dstAccessMask =
            VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        g_xpu_vk.vkCmdPipelineBarrier(
            g_vk_batch.cmds[g_vk_batch.cur], VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
        g_vk_stat_barrier++;
    }
    if (needSync) caj_vk_unsync_clear();
    // Record this dispatch's ranges for the next decision; a full list barriers here.
    {
        int nw = 0, nr = 0;
        for (int i = 0; i < n; ++i) {
            if (!g_vk_ws.rngIsBuf[i]) continue;
            if ((P->writesMask >> i) & 1u) nw++; else nr++;
        }
        if (g_vk_unsync.nw + nw > CAJ_VK_UNSYNC_W ||
            g_vk_unsync.nr + nr > CAJ_VK_UNSYNC_R) {
            if (g_vk_batch.dispatches > 0 && !needSync) {
                VkMemoryBarrier mb;
                memset(&mb, 0, sizeof(mb));
                mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
                mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
                mb.dstAccessMask =
                    VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
                g_xpu_vk.vkCmdPipelineBarrier(
                    g_vk_batch.cmds[g_vk_batch.cur], VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb,
                    0, NULL, 0, NULL);
                g_vk_stat_barrier++;
            }
            caj_vk_unsync_clear();
        }
        for (int i = 0; i < n; ++i) {
            if (!g_vk_ws.rngIsBuf[i]) continue;
            struct caj_vk_range e = { g_vk_ws.rngBuf[i], g_vk_ws.rngOff[i],
                                      g_vk_ws.rngEnd[i] };
            caj_vk_bound_note_touch((void*) g_vk_ws.rngBuf[i], g_vk_dispatch_seq + 1,
                                    (int) ((P->writesMask >> i) & 1u));
            if ((P->writesMask >> i) & 1u) {
                if (g_vk_unsync.nw < CAJ_VK_UNSYNC_W)
                    g_vk_unsync.w[g_vk_unsync.nw++] = e;
            } else {
                if (g_vk_unsync.nr < CAJ_VK_UNSYNC_R)
                    g_vk_unsync.r[g_vk_unsync.nr++] = e;
            }
        }
    }
    g_vk_stat_disp++;
    caj_vk_record_image_transitions(g_vk_batch.cmds[g_vk_batch.cur], bindings, kinds, n);
    g_xpu_vk.vkCmdBindPipeline(g_vk_batch.cmds[g_vk_batch.cur], VK_PIPELINE_BIND_POINT_COMPUTE,
                               P->pipeline);
    g_xpu_vk.vkCmdBindDescriptorSets(g_vk_batch.cmds[g_vk_batch.cur],
                                     VK_PIPELINE_BIND_POINT_COMPUTE,
                                     P->pipeLayout, 0, 1, &ds, 0, NULL);
    struct caj_vk_prof_slot* ps = prof ? &g_vk_bprof.slot[g_vk_batch.cur] : NULL;
    if (ps) {
        VkCommandBuffer cmd = g_vk_batch.cmds[g_vk_batch.cur];
        if (ps->n == 0 && !g_xpu_vk.hasHostQueryReset)
            g_xpu_vk.vkCmdResetQueryPool(cmd, ps->pool, 0, 2 * CAJ_VK_PROF_CHUNK_MAX);
        const int64_t now = __cajeta_currentTimeNanos();
        if (now - g_xpu_vk.lastCalibrateNs > CAJ_VK_RECAL_INTERVAL_NS)
            caj_vk_calibrate_now(now);
        g_xpu_vk.vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                     ps->pool, 2 * ps->n);
    }
    g_xpu_vk.vkCmdDispatch(g_vk_batch.cmds[g_vk_batch.cur], gx, gy, gz);
    if (ps) {
        g_xpu_vk.vkCmdWriteTimestamp(g_vk_batch.cmds[g_vk_batch.cur],
                                     VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                                     ps->pool, 2 * ps->n + 1);
        ps->ids[ps->n++] = profLaunch;
    }
    g_vk_dispatch_seq++;
    g_vk_batch.dispatches++;
    g_vk_batch.chunkDispatches++;
    {
        const unsigned lim = caj_vk_chunk_limit();
        if (lim > 0 && g_vk_batch.chunkDispatches >= lim) {
            caj_vk_batch_submit_chunk();
        } else if (lim > 0 && g_vk_batch.adapt && g_vk_batch.chunksFlown > 0
                   && g_vk_batch.chunkDispatches >= CAJ_VK_ADAPT_MIN && caj_vk_device_idle()) {
            g_vk_stat_early++;
            caj_vk_batch_submit_chunk();
        }
    }
    return g_vk_batch.open;   // chunk rotation can close the batch on error
}

// ---- Eager path: a profiled launch lands here, its bracket needs completion ----
static int caj_vk_launch_eager(struct caj_vk_pipe* P,
                               const int64_t* bindings,
                               const uint8_t* kinds, int n,
                               unsigned gx, unsigned gy, unsigned gz,
                               int64_t profLaunch) {
    VkDescriptorPool descPool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    int ok = 0;

    {
        uint32_t nBuf = 0, nImg = 0, nStor = 0, nSamp = 0, nAccel = 0;
        for (int i = 0; i < n; ++i) {
            if (kinds[i] == CAJ_VKB_TEXTURE) ++nImg;
            else if (kinds[i] == CAJ_VKB_STORAGE_IMAGE) ++nStor;
            else if (kinds[i] == CAJ_VKB_SAMPLER) ++nSamp;
            else if (kinds[i] == CAJ_VKB_ACCEL) ++nAccel;
            else if (kinds[i] == CAJ_VKB_BUFFER_ARRAY)
                nBuf += CAJ_VK_BINDLESS_MAX;
            else ++nBuf;
        }
        VkDescriptorPoolSize poolSizes[5];
        uint32_t nPool = 0;
        if (nBuf) { poolSizes[nPool].type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                    poolSizes[nPool++].descriptorCount = nBuf; }
        if (nImg) { poolSizes[nPool].type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
                    poolSizes[nPool++].descriptorCount = nImg; }
        if (nStor){ poolSizes[nPool].type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                    poolSizes[nPool++].descriptorCount = nStor; }
        if (nSamp){ poolSizes[nPool].type = VK_DESCRIPTOR_TYPE_SAMPLER;
                    poolSizes[nPool++].descriptorCount = nSamp; }
        if (nAccel){ poolSizes[nPool].type =
                         VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
                     poolSizes[nPool++].descriptorCount = nAccel; }
        VkDescriptorPoolCreateInfo dpci;
        memset(&dpci, 0, sizeof(dpci));
        dpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        dpci.maxSets = 1;
        dpci.poolSizeCount = nPool;
        dpci.pPoolSizes = poolSizes;
        if (g_xpu_vk.vkCreateDescriptorPool(g_xpu_vk.device, &dpci, NULL,
                                            &descPool) != VK_SUCCESS)
            goto done;
    }
    VkDescriptorSet descSet = VK_NULL_HANDLE;
    {
        VkDescriptorSetAllocateInfo dsai;
        memset(&dsai, 0, sizeof(dsai));
        dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        dsai.descriptorPool = descPool;
        dsai.descriptorSetCount = 1;
        dsai.pSetLayouts = &P->setLayout;
        if (g_xpu_vk.vkAllocateDescriptorSets(g_xpu_vk.device, &dsai, &descSet)
                != VK_SUCCESS) goto done;
    }
    if (!caj_vk_marshal_writes(descSet, bindings, kinds, n, P->usedMask, /*noteBound=*/0))
        goto done;

    {
        VkCommandBufferAllocateInfo cbai;
        memset(&cbai, 0, sizeof(cbai));
        cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cbai.commandPool = g_xpu_vk.cmdPool;
        cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cbai.commandBufferCount = 1;
        if (g_xpu_vk.vkAllocateCommandBuffers(g_xpu_vk.device, &cbai, &cmd)
                != VK_SUCCESS) goto done;
    }

    // Bracket the dispatch with timestamp queries under the profiler seam; the
    // two-slot pool is reused per dispatch and must be reset before reuse.
    int profTiming = 0;
    if (profLaunch != 0 && __cajeta_prof_vk_timing_ok()
            && g_xpu_vk.vkCreateQueryPool && g_xpu_vk.vkCmdWriteTimestamp
            && g_xpu_vk.vkGetQueryPoolResults) {
        if (g_xpu_vk.profPoolReady == 0) {
            VkQueryPoolCreateInfo qpci;
            memset(&qpci, 0, sizeof(qpci));
            qpci.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
            qpci.queryType = VK_QUERY_TYPE_TIMESTAMP;
            qpci.queryCount = 2;
            g_xpu_vk.profPoolReady =
                (g_xpu_vk.vkCreateQueryPool(g_xpu_vk.device, &qpci, NULL,
                                            &g_xpu_vk.profPool) == VK_SUCCESS)
                    ? 1 : -1;
        }
        profTiming = g_xpu_vk.profPoolReady > 0;
    }
#if defined(VK_VERSION_1_2)
    if (profTiming && g_xpu_vk.hasHostQueryReset)
        g_xpu_vk.vkResetQueryPool(g_xpu_vk.device, g_xpu_vk.profPool, 0, 2);
#endif
    if (profTiming) {
        const int64_t now = __cajeta_currentTimeNanos();
        if (now - g_xpu_vk.lastCalibrateNs > CAJ_VK_RECAL_INTERVAL_NS)
            caj_vk_calibrate_now(now);
    }

    {
        VkCommandBufferBeginInfo cbbi;
        memset(&cbbi, 0, sizeof(cbbi));
        cbbi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        g_xpu_vk.vkBeginCommandBuffer(cmd, &cbbi);
    }
    if (profTiming && !g_xpu_vk.hasHostQueryReset)
        g_xpu_vk.vkCmdResetQueryPool(cmd, g_xpu_vk.profPool, 0, 2);
    caj_vk_record_image_transitions(cmd, bindings, kinds, n);
    g_xpu_vk.vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                               P->pipeline);
    g_xpu_vk.vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                                     P->pipeLayout, 0, 1, &descSet, 0, NULL);
    if (profTiming)
        g_xpu_vk.vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                     g_xpu_vk.profPool, 0);
    g_xpu_vk.vkCmdDispatch(cmd, gx, gy, gz);
    if (profTiming) {
        // The EXPLICIT barrier before the closing timestamp: some drivers latch it
        // before the kernel completes.
        VkMemoryBarrier mb;
        memset(&mb, 0, sizeof(mb));
        mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        mb.dstAccessMask = 0;
        g_xpu_vk.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                      VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0,
                                      1, &mb, 0, NULL, 0, NULL);
        g_xpu_vk.vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                                     g_xpu_vk.profPool, 1);
    }
    g_xpu_vk.vkEndCommandBuffer(cmd);

    {
        VkSubmitInfo si;
        memset(&si, 0, sizeof(si));
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        if (g_xpu_vk.vkQueueSubmit(g_xpu_vk.queue, 1, &si, VK_NULL_HANDLE)
                != VK_SUCCESS) goto done;
    }
    // The host is about to block on the GPU: record the wait as an explicit span.
    {
        const int64_t waitStart = __cajeta_currentTimeNanos();
        const VkResult wr = g_xpu_vk.vkQueueWaitIdle(g_xpu_vk.queue);
        const int64_t waitEnd = __cajeta_currentTimeNanos();
        if (profLaunch != 0)
            __cajeta_prof_vk_note_wait(0, waitStart, waitEnd);
        if (wr != VK_SUCCESS) goto done;
    }

    // Read the bracket by AVAILABILITY, never by value and never with WAIT.
    if (profTiming) {
        uint64_t rr[4] = {0, 0, 0, 0};
        const VkResult qr = g_xpu_vk.vkGetQueryPoolResults(
            g_xpu_vk.device, g_xpu_vk.profPool, 0, 2, sizeof(rr), rr,
            /*stride=*/2 * sizeof(uint64_t),
            VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
        if (qr == VK_SUCCESS && rr[1] != 0 && rr[3] != 0) {
            const uint64_t startTicks = rr[0], endTicks = rr[2];
            const int32_t flags =
                __cajeta_prof_vk_note_span_ticks(startTicks, endTicks);
            const uint32_t bits = __cajeta_prof_vk_valid_bits();
            const uint64_t durTicks =
                __cajeta_prof_vk_delta_ticks(startTicks, endTicks, bits);
            int64_t startNs, endNs;
            if (bits >= 64 && __cajeta_prof_clock_valid(CAJ_GPU_BACKEND_VULKAN)) {
                startNs = __cajeta_prof_clock_to_host(CAJ_GPU_BACKEND_VULKAN,
                                                      (int64_t) startTicks);
                endNs = __cajeta_prof_clock_to_host(CAJ_GPU_BACKEND_VULKAN,
                                                    (int64_t) endTicks);
            } else {
                // Sub-64-bit ticks wrap inside a fit window; the DURATION is still
                // device truth, anchored at the host completion sighting.
                const double perTick =
                    __cajeta_prof_clock_valid(CAJ_GPU_BACKEND_VULKAN)
                        ? (__cajeta_prof_clock_period(CAJ_GPU_BACKEND_VULKAN)
                           * (1.0 + __cajeta_prof_clock_drift_ppm(CAJ_GPU_BACKEND_VULKAN)
                                    * 1e-6))
                        : (double) g_xpu_vk.tsPeriod;
                const int64_t durNs = (int64_t) ((double) durTicks * perTick);
                endNs = __cajeta_currentTimeNanos();
                startNs = endNs - durNs;
            }
            __cajeta_prof_vk_bracket_resolved(profLaunch, startNs, endNs,
                                              flags);
        } else {
            __cajeta_prof_vk_note_unavailable();
        }
    }
    ok = 1;

done:
    if (cmd) g_xpu_vk.vkFreeCommandBuffers(g_xpu_vk.device, g_xpu_vk.cmdPool,
                                           1, &cmd);
    if (descPool) g_xpu_vk.vkDestroyDescriptorPool(g_xpu_vk.device, descPool,
                                                   NULL);
    return ok;
}

// ---- Events inside the batch (vulkan-batch-pipelining Unit 4, spec 5) --------------
// A VkEvent set in the batch's command buffer after a host-visibility barrier; the host
// waits by polling its status after the chunk holding it is submitted, so dispatches
// recorded after it keep running. Handle 1 remains the sentinel (record lands the batch).
struct caj_vk_event {
    VkEvent ev;
    uint64_t seq;        // dispatches recorded before it
    unsigned chunkNo;    // chunksFlown at record: the chunk its set command sits in
    int pending;         // set recorded, completion not yet seen
};

static int caj_vk_events_usable(void) {
    const char* f = getenv("CAJETA_XPU_FAULT");
    if (f && strstr(f, "vk-no-events")) return 0;
    return g_xpu_vk.device && g_xpu_vk.vkCreateEvent && g_xpu_vk.vkDestroyEvent
        && g_xpu_vk.vkCmdSetEvent && g_xpu_vk.vkResetEvent && g_xpu_vk.vkGetEventStatus;
}

static int64_t cajeta_xpu_vk_event_create(void) {
    if (!caj_vk_events_usable()) return 1;
    struct caj_vk_event* e = (struct caj_vk_event*) calloc(1, sizeof *e);
    if (!e) return 1;
    VkEventCreateInfo ci;
    memset(&ci, 0, sizeof(ci));
    ci.sType = VK_STRUCTURE_TYPE_EVENT_CREATE_INFO;
    if (g_xpu_vk.vkCreateEvent(g_xpu_vk.device, &ci, NULL, &e->ev) != VK_SUCCESS) {
        free(e);
        return 1;
    }
    return (int64_t) (intptr_t) e;
}

// Wait for a pending event: submit its chunk if still open, then poll. Caller holds the mutex.
static void caj_vk_event_wait_locked(struct caj_vk_event* e) {
    if (!e->pending) return;
    // The host is about to block: the device gets the open chunk too, or it runs dry behind the event.
    if (g_vk_batch.open && (e->chunkNo == g_vk_batch.chunksFlown ||
            (g_vk_batch.chunkDispatches > 0 &&
             g_xpu_vk.vkGetEventStatus(g_xpu_vk.device, e->ev) != VK_EVENT_SET)))
        caj_vk_batch_submit_chunk();
    const int64_t t0 = __cajeta_currentTimeNanos();
    for (;;) {
        VkResult st = g_xpu_vk.vkGetEventStatus(g_xpu_vk.device, e->ev);
        if (st == VK_EVENT_SET) break;
        if (st != VK_EVENT_RESET) {
            fprintf(stderr, "cajeta.xpu.vulkan: event status FAILED (%d)\n", (int) st);
            break;
        }
        if (__cajeta_currentTimeNanos() - t0 > 60000000000LL) {
            fprintf(stderr, "cajeta.xpu.vulkan: event wait timed out after 60 s\n");
            break;
        }
        // A sleeping poll: a core spinning here takes GPU clock on a part that shares
        // its power budget (gfx1151), which cost more than the overlap gained.
        {
            struct timespec ts = { 0, 50000 };
            nanosleep(&ts, NULL);
        }
    }
    const int64_t t1 = __cajeta_currentTimeNanos();
    __cajeta_prof_vk_note_wait(0, t0, t1);
    e->pending = 0;
    if (e->seq > g_vk_awaited_seq) g_vk_awaited_seq = e->seq;
}

static void cajeta_xpu_vk_event_record(int64_t h) {
    if (h == 1) { cajeta_xpu_vk_flush(); return; }   // the sentinel: land the batch
    struct caj_vk_event* e = (struct caj_vk_event*) (intptr_t) h;
    pthread_mutex_lock(&g_xpu_vk_submit_mu);
    if (e->pending) caj_vk_event_wait_locked(e);     // a re-record waits its old point first
    g_xpu_vk.vkResetEvent(g_xpu_vk.device, e->ev);
    if (!g_vk_batch.open || !caj_vk_batch_begin()) {
        // Nothing queued: everything before this point has landed already.
        e->seq = g_vk_dispatch_seq;
        e->pending = 0;
        pthread_mutex_unlock(&g_xpu_vk_submit_mu);
        return;
    }
    VkCommandBuffer cmd = g_vk_batch.cmds[g_vk_batch.cur];
    // Shader writes before the event become visible to the host once it is set.
    // CAJETA_XPU_VK_EVENT_NOBARRIER drops the barrier: a measurement knob only.
    if (!getenv("CAJETA_XPU_VK_EVENT_NOBARRIER")) {
        VkMemoryBarrier mb;
        memset(&mb, 0, sizeof(mb));
        mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        g_xpu_vk.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                      VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    }
    g_xpu_vk.vkCmdSetEvent(cmd, e->ev, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    e->seq = g_vk_dispatch_seq;
    e->chunkNo = g_vk_batch.chunksFlown;
    e->pending = 1;
    g_vk_batch.chunkHasEvent = 1;
    pthread_mutex_unlock(&g_xpu_vk_submit_mu);
}

static void cajeta_xpu_vk_event_wait(int64_t h) {
    if (h == 1) return;
    struct caj_vk_event* e = (struct caj_vk_event*) (intptr_t) h;
    pthread_mutex_lock(&g_xpu_vk_submit_mu);
    caj_vk_event_wait_locked(e);
    pthread_mutex_unlock(&g_xpu_vk_submit_mu);
}

static int cajeta_xpu_vk_event_query(int64_t h) {
    if (h == 1) return 1;
    struct caj_vk_event* e = (struct caj_vk_event*) (intptr_t) h;
    if (!e->pending) return 1;
    pthread_mutex_lock(&g_xpu_vk_submit_mu);
    if (g_vk_batch.open && e->chunkNo == g_vk_batch.chunksFlown) caj_vk_batch_submit_chunk();
    const int done = g_xpu_vk.vkGetEventStatus(g_xpu_vk.device, e->ev) == VK_EVENT_SET;
    if (done) {
        e->pending = 0;
        if (e->seq > g_vk_awaited_seq) g_vk_awaited_seq = e->seq;
    }
    pthread_mutex_unlock(&g_xpu_vk_submit_mu);
    return done;
}

static void cajeta_xpu_vk_event_destroy(int64_t h) {
    if (h == 1) return;
    struct caj_vk_event* e = (struct caj_vk_event*) (intptr_t) h;
    pthread_mutex_lock(&g_xpu_vk_submit_mu);
    if (e->pending) caj_vk_event_wait_locked(e);
    g_xpu_vk.vkDestroyEvent(g_xpu_vk.device, e->ev, NULL);
    pthread_mutex_unlock(&g_xpu_vk_submit_mu);
    free(e);
}

// Whether `entry`'s pipeline builds for this launch shape; a built one stays cached for the
// launch. CAJETA_XPU_VK_REFUSE_D2 makes every "$d2" variant fail here (the fallback's test).
static int cajeta_xpu_vk_pipe_builds(const void* spirv, uint64_t len, const char* entry,
                                     const uint8_t* kinds, int n, unsigned bx, unsigned by,
                                     unsigned bz, unsigned sharedBytes, int userSpecCount,
                                     const int32_t* userSpecValues) {
    if (!spirv || len < 4 || n <= 0 || n > 64) return 0;
    if (entry && strstr(entry, "$d2") && getenv("CAJETA_XPU_VK_REFUSE_D2")) return 0;
    caj_vk_lane_map_ready();
    pthread_mutex_lock(&g_xpu_vk_submit_mu);
    struct caj_vk_pipe* P = caj_vk_pipe_get(spirv, len, entry, kinds, n, bx > 0 ? bx : 1,
                                            by > 0 ? by : 1, bz > 0 ? bz : 1, sharedBytes,
                                            userSpecCount, userSpecValues);
    pthread_mutex_unlock(&g_xpu_vk_submit_mu);
    return P != NULL;
}

static int cajeta_xpu_vk_launch(const void* spirv, uint64_t len,
                                const char* entry, const int64_t* bindings,
                                const uint8_t* kinds, int n,
                                unsigned gx, unsigned gy, unsigned gz,
                                unsigned bx, unsigned by, unsigned bz,
                                unsigned sharedBytes,
                                int userSpecCount,
                                const int32_t* userSpecValues) {
    if (!spirv || len < 4 || n <= 0 || n > 64) return 0;
    caj_vk_lane_map_ready();
    // CAJETA_XPU_VK_SUBMIT=eager restores the v1 submit-and-wait per launch.
    static int eagerMode = -1;
    if (eagerMode < 0) {
        const char* m = getenv("CAJETA_XPU_VK_SUBMIT");
        eagerMode = (m && strcmp(m, "eager") == 0) ? 1 : 0;
    }
    // Serialize: queue, command pool, tables and batch state all require external
    // host synchronization (launches come from several threads).
    pthread_mutex_lock(&g_xpu_vk_submit_mu);
    struct caj_vk_pipe* P = caj_vk_pipe_get(spirv, len, entry, kinds, n,
                                            bx > 0 ? bx : 1, by > 0 ? by : 1,
                                            bz > 0 ? bz : 1,
                                            sharedBytes > 0 ? sharedBytes : 0,
                                            userSpecCount, userSpecValues);
    int ok = 0;
    if (P) {
        const int64_t profLaunch = __cajeta_prof_vk_current_launch();
        if (eagerMode) {
            // Ordering: anything already recorded must land first.
            cajeta_xpu_vk_flush();
            ok = caj_vk_launch_eager(P, bindings, kinds, n, gx, gy, gz,
                                     profLaunch);
        } else {
            // A profiled launch is bracketed inside the batch (Unit 2), not submitted alone.
            ok = caj_vk_launch_batched(P, bindings, kinds, n, gx, gy, gz, profLaunch);
        }
    }
    if (!ok) {
        // Counter only here: the CAJ_XPU_* enum is defined in dispatch.c, which
        // this TU precedes in the single-TU include order. The nameable refusal
        // record is set at the "no registered SPIR-V kernel" site in launch.c
        // (which does see the enum) — the common not-registered case. This is
        // the rarer pipeline/binding failure; it still increments the count.
        cajeta_xpu_note_launch_failure();
        fprintf(stderr, "cajeta.xpu.vulkan: launch FAILED for kernel '%s' "
                "(n=%d grid=%u,%u,%u)\n", entry ? entry : "?", n, gx, gy, gz);
        // Name WHICH binding failed to resolve: a bare "launch FAILED" cannot
        // separate "no pipeline" from "a bound handle is dead".
        fprintf(stderr, "  pipe=%s", P ? "ok" : "NULL");
        for (int i = 0; i < n; ++i) {
            fprintf(stderr, "  b%d[kind=%u h=%lld rec=%s]", i,
                    (unsigned) kinds[i], (long long) bindings[i],
                    (kinds[i] == CAJ_VKB_ACCEL || kinds[i] == CAJ_VKB_TEXTURE
                     || kinds[i] == CAJ_VKB_STORAGE_IMAGE
                     || kinds[i] == CAJ_VKB_SAMPLER
                     || kinds[i] == CAJ_VKB_BUFFER_ARRAY)
                        ? "?"
                        : (cajeta_xpu_vk_rec(bindings[i]) ? "ok" : "NULL"));
        }
        fprintf(stderr, "\n");
    }
    pthread_mutex_unlock(&g_xpu_vk_submit_mu);
    return ok;
}


// --- lane-map probe (gpu-kernel-parity spec 4.3, 4.4) ----------------------

#include "cajeta_xpu_vk_lane_map_probe.h"

/** 1 when the probe module for one accumulator type shows each lane's component e at row-major cell 32 * e + lane, reading and writing; 0 otherwise. */
static int caj_vk_lane_map_holds(const uint32_t* spirv, uint64_t len, uint32_t elemBytes, int isF16, int isInt) {
    const uint32_t cells = 256u, lanes = 32u, per = 8u;
    int64_t in = cajeta_xpu_vk_alloc((uint64_t) cells * elemBytes);
    int64_t out = cajeta_xpu_vk_alloc((uint64_t) (1u + lanes * per) * 4u);
    int64_t st = cajeta_xpu_vk_alloc((uint64_t) cells * elemBytes);
    int ok = 0;
    if (in && out && st) {
        uint8_t src[256 * 4];
        for (uint32_t c = 0; c < cells; ++c) {
            if (isF16) {
                uint16_t h = 0;
                if (c) { uint32_t e = 0; while ((c >> (e + 1u)) != 0u) ++e;
                         h = (uint16_t) (((e + 15u) << 10) | ((c << (10u - e)) & 0x3FFu)); }
                memcpy(src + 2u * c, &h, 2);
            } else if (isInt) {
                int32_t v = (int32_t) c; memcpy(src + 4u * c, &v, 4);
            } else {
                float v = (float) c; memcpy(src + 4u * c, &v, 4);
            }
        }
        cajeta_xpu_vk_write(in, src, 0, (uint64_t) cells * elemBytes);
        const int64_t b[3] = {in, out, st};
        const uint8_t k[3] = {CAJ_VKB_BUFFER, CAJ_VKB_BUFFER, CAJ_VKB_BUFFER};
        if (cajeta_xpu_vk_launch(spirv, len, "main", b, k, 3, 1, 1, 1, 32, 1, 1, 0, 0, NULL)) {
            pthread_mutex_lock(&g_xpu_vk_submit_mu);
            cajeta_xpu_vk_flush();
            g_xpu_vk.vkQueueWaitIdle(g_xpu_vk.queue);
            pthread_mutex_unlock(&g_xpu_vk_submit_mu);
            uint32_t o[1 + 32 * 8];
            uint8_t back[256 * 4];
            cajeta_xpu_vk_read(out, o, sizeof(o));
            cajeta_xpu_vk_read(st, back, (uint64_t) cells * elemBytes);
            ok = o[0] == per;
            for (uint32_t L = 0; ok && L < lanes; ++L)
                for (uint32_t e = 0; ok && e < per; ++e) {
                    if (o[1u + L * per + e] != lanes * e + L) ok = 0;
                    uint32_t cell = 32u * e + L, want = L * per + e, got = 0;
                    if (isF16) {
                        uint16_t h; memcpy(&h, back + 2u * cell, 2);
                        uint32_t ex = (h >> 10) & 31u, man = h & 0x3FFu;
                        got = ex ? (uint32_t) (((uint64_t) (1024u + man) << ex) >> 25) : 0u;
                    } else if (isInt) {
                        int32_t v; memcpy(&v, back + 4u * cell, 4); got = (uint32_t) v;
                    } else {
                        float v; memcpy(&v, back + 4u * cell, 4); got = (uint32_t) v;
                    }
                    if (got != want) ok = 0;
                }
        }
    }
    if (in) cajeta_xpu_vk_free(in);
    if (out) cajeta_xpu_vk_free(out);
    if (st) cajeta_xpu_vk_free(st);
    return ok;
}

/** At device open: which listed accumulator configs keep per-element access in registers (CAJETA_XPU_DENY=lane-map forces staging). */
static void caj_vk_probe_lane_map(void) {
    g_xpu_vk.laneMap = 0;
    if (cajeta_xpu_denied("lane-map")) return;
    if ((g_xpu_vk.coopCfg & 1u) &&
            caj_vk_lane_map_holds(caj_vk_lane_map_probe_f32, sizeof(caj_vk_lane_map_probe_f32), 4, 0, 0))
        g_xpu_vk.laneMap |= 1u;
    if ((g_xpu_vk.coopCfg & 2u) &&
            caj_vk_lane_map_holds(caj_vk_lane_map_probe_i32, sizeof(caj_vk_lane_map_probe_i32), 4, 0, 1))
        g_xpu_vk.laneMap |= 2u;
    if ((g_xpu_vk.coopCfg & 8u) &&
            caj_vk_lane_map_holds(caj_vk_lane_map_probe_f16, sizeof(caj_vk_lane_map_probe_f16), 2, 1, 0))
        g_xpu_vk.laneMap |= 4u;
}

static pthread_mutex_t g_vk_lane_map_mu = PTHREAD_MUTEX_INITIALIZER;
static __thread int t_vk_in_lane_probe;

/** Runs the probe once, before the first pipeline is built; its own launch and other threads' wait pass through. Caller holds no runtime lock. */
static void caj_vk_lane_map_ready(void) {
    if (__atomic_load_n(&g_xpu_vk.laneMapDone, __ATOMIC_ACQUIRE) || t_vk_in_lane_probe) return;
    pthread_mutex_lock(&g_vk_lane_map_mu);
    if (!__atomic_load_n(&g_xpu_vk.laneMapDone, __ATOMIC_ACQUIRE)) {
        t_vk_in_lane_probe = 1;
        caj_vk_probe_lane_map();
        t_vk_in_lane_probe = 0;
        __atomic_store_n(&g_xpu_vk.laneMapDone, 1, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&g_vk_lane_map_mu);
}

int32_t __cajeta_xpu_vk_lane_map(void) {
    if (g_xpu_vk.loaded != 1) return 0;
    caj_vk_lane_map_ready();
    return (int32_t) g_xpu_vk.laneMap;
}

// --- device geometry ------------------------------------------------------
//
// The portable half of the machine model. CUDA and HIP each answer this from a
// vendor attribute list; Vulkan is the backend an UNKNOWN part arrives through,
// and it answers the same questions from core properties every conformant ICD
// implements, so a field is 0 here only when no vendor extension carries it.
//
// Discipline, in the order it matters:
//   * every entry point comes through vkGetInstanceProcAddr and is optional —
//     a missing symbol degrades a field to 0, never a crash;
//   * every extension is probed by NAME in the device's list before its
//     property struct is chained in, never assumed from a driver id;
//   * 0 means UNKNOWN and is never a budget: an unanswerable field is left
//     alone so the caller keeps its own measured constant, and no value is ever
//     borrowed from another vendor's part.
//
// Caller holds g_xpu_cuda_lock and has brought the device up.
static int cajeta_xpu_vk_fill_raw_device(CajetaXpuRawDevice* out) {
    if (!out || g_xpu_vk.loaded != 1 || !g_xpu_vk.instance ||
        !g_xpu_vk.phys || !g_xpu_vk.getInstanceProcAddr)
        return 0;

    PFN_vkGetPhysicalDeviceProperties getProps =
        (PFN_vkGetPhysicalDeviceProperties) g_xpu_vk.getInstanceProcAddr(
            g_xpu_vk.instance, "vkGetPhysicalDeviceProperties");
    PFN_vkGetPhysicalDeviceProperties2 getProps2 =
        (PFN_vkGetPhysicalDeviceProperties2) g_xpu_vk.getInstanceProcAddr(
            g_xpu_vk.instance, "vkGetPhysicalDeviceProperties2");
    if (!getProps && !getProps2) return 0;

    // Which vendor property structs this ICD will answer. Chaining an
    // unsupported one is undefined, so the name list gates every pNext below.
    int hasAmdCore = 0, hasNvSm = 0;
    PFN_vkEnumerateDeviceExtensionProperties enumDevExt =
        (PFN_vkEnumerateDeviceExtensionProperties) g_xpu_vk.getInstanceProcAddr(
            g_xpu_vk.instance, "vkEnumerateDeviceExtensionProperties");
    if (enumDevExt) {
        uint32_t extCount = 0;
        enumDevExt(g_xpu_vk.phys, NULL, &extCount, NULL);
        if (extCount > 0 && extCount <= 4096) {
            VkExtensionProperties* exts = (VkExtensionProperties*)
                malloc(sizeof(VkExtensionProperties) * extCount);
            if (exts) {
                enumDevExt(g_xpu_vk.phys, NULL, &extCount, exts);
                for (uint32_t i = 0; i < extCount; ++i) {
#if defined(VK_AMD_shader_core_properties)
                    if (!strcmp(exts[i].extensionName,
                                VK_AMD_SHADER_CORE_PROPERTIES_EXTENSION_NAME))
                        hasAmdCore = 1;
#endif
#if defined(VK_NV_shader_sm_builtins)
                    if (!strcmp(exts[i].extensionName,
                                VK_NV_SHADER_SM_BUILTINS_EXTENSION_NAME))
                        hasNvSm = 1;
#endif
                }
                free(exts);
            }
        }
    }

    VkPhysicalDeviceProperties props;
    memset(&props, 0, sizeof(props));
    uint32_t subgroupSize = 0;
#if defined(VK_AMD_shader_core_properties)
    VkPhysicalDeviceShaderCorePropertiesAMD amd;
    memset(&amd, 0, sizeof(amd));
    amd.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_CORE_PROPERTIES_AMD;
#endif
#if defined(VK_NV_shader_sm_builtins)
    VkPhysicalDeviceShaderSMBuiltinsPropertiesNV nv;
    memset(&nv, 0, sizeof(nv));
    nv.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_SM_BUILTINS_PROPERTIES_NV;
#endif
    if (getProps2) {
        void* chain = NULL;
#if defined(VK_AMD_shader_core_properties)
        if (hasAmdCore) { amd.pNext = chain; chain = &amd; }
#endif
#if defined(VK_NV_shader_sm_builtins)
        if (hasNvSm) { nv.pNext = chain; chain = &nv; }
#endif
#if defined(VK_VERSION_1_1)
        VkPhysicalDeviceSubgroupProperties sg;
        memset(&sg, 0, sizeof(sg));
        sg.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES;
        sg.pNext = chain;
        chain = &sg;
#endif
        VkPhysicalDeviceProperties2 p2;
        memset(&p2, 0, sizeof(p2));
        p2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        p2.pNext = chain;
        getProps2(g_xpu_vk.phys, &p2);
        props = p2.properties;
#if defined(VK_VERSION_1_1)
        subgroupSize = sg.subgroupSize;
#endif
    } else {
        getProps(g_xpu_vk.phys, &props);
        hasAmdCore = 0;      // no properties2, no vendor chain
        hasNvSm = 0;
    }
    if (props.deviceName[0] == '\0' &&
        props.limits.maxComputeWorkGroupInvocations == 0)
        return 0;            // nothing came back: not a device we read

    // --- core Vulkan, portable across every vendor -------------------------
    // The DEVICE NAME, not a gfx/sm token: Vulkan has no arch token, and
    // inventing one would hand the arch table a key it must not match on.
    // deviceName is up to VK_MAX_PHYSICAL_DEVICE_NAME_SIZE (256); truncating to
    // the 64-byte field is deliberate, so the cut is spelled out rather than
    // left to a format string.
    {
        size_t n = strlen(props.deviceName);
        if (n > sizeof(out->archName) - 1) n = sizeof(out->archName) - 1;
        memcpy(out->archName, props.deviceName, n);
        out->archName[n] = '\0';
    }

    // The width kernels ACTUALLY run at. caj_vk_pipe_get pins
    // requiredSubgroupSize to 32 whenever subgroup-size control is usable
    // (RADV's gfx11 wave64 default hangs the cooperating kernels), so the
    // driver's advertised default describes a width no cajeta kernel executes
    // at — measured 64 on RADV/gfx1151, where HIP reports 32 for the same part.
    {
        uint32_t wave = g_xpu_vk.subgroupCtl ? 32u : subgroupSize;
        if (wave >= 4u && wave <= 128u && (wave & (wave - 1u)) == 0u)
            out->waveSize = wave;
    }
    if (props.limits.maxComputeWorkGroupInvocations >= 1 &&
        props.limits.maxComputeWorkGroupInvocations <= 4096)
        out->maxThreadsPerBlock = props.limits.maxComputeWorkGroupInvocations;
    if (props.limits.maxComputeWorkGroupSize[0] >= 1 &&
        props.limits.maxComputeWorkGroupSize[0] <= 4096)
        out->maxBlockDimX = props.limits.maxComputeWorkGroupSize[0];
    if (props.limits.maxComputeWorkGroupCount[0] >= 1)
        out->maxGridDimX = props.limits.maxComputeWorkGroupCount[0];
    if (props.limits.maxComputeSharedMemorySize >= 1024 &&
        props.limits.maxComputeSharedMemorySize <= (1u << 20))
        out->ldsBytesPerBlock = props.limits.maxComputeSharedMemorySize;
    out->integrated =
        props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 1 : 0;

    // Device memory is the sum of the DEVICE_LOCAL heaps: a discrete part has
    // one, an APU reports a carve-out beside its host-visible heap.
    {
        uint64_t devLocal = 0;
        for (uint32_t i = 0; i < g_xpu_vk.memProps.memoryHeapCount &&
                             i < VK_MAX_MEMORY_HEAPS; ++i)
            if (g_xpu_vk.memProps.memoryHeaps[i].flags &
                VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
                devLocal += (uint64_t) g_xpu_vk.memProps.memoryHeaps[i].size;
        out->totalGlobalMemBytes = devLocal;
    }

    // --- vendor extensions, absent => 0 ------------------------------------
#if defined(VK_AMD_shader_core_properties)
    if (hasAmdCore && amd.shaderEngineCount && amd.shaderArraysPerEngineCount &&
        amd.computeUnitsPerShaderArray && amd.simdPerComputeUnit) {
        const uint32_t cus = amd.shaderEngineCount *
                             amd.shaderArraysPerEngineCount *
                             amd.computeUnitsPerShaderArray;
        // WHICH UNIT THIS COUNTS. RDNA pairs two CUs into a work-group
        // processor and the HIP driver reports WGPs as multiprocessorCount
        // (20 on gfx1151, 40 physical CUs); GCN/CDNA has no WGP and reports
        // CUs. simdPerComputeUnit is the MEASURED discriminator — 2 on gfx10+,
        // 4 on GCN — so the pairing is read off the device, never off a name,
        // and the value matches what HIP reports for the same part.
        const uint32_t cusPerMp = amd.simdPerComputeUnit == 2u ? 2u : 1u;
        const uint32_t simdsPerMp = amd.simdPerComputeUnit * cusPerMp;
        if (cus >= cusPerMp && cus <= 4096u) {
            out->multiprocessorCount = cus / cusPerMp;
            out->simdsPerMP = simdsPerMp;      // 4 on RDNA and on GCN alike
        }
        // Register FILE per MP, in 32-bit registers. A VGPR spans wavefrontSize
        // lanes, so vgprsPerSimd * wavefrontSize is the per-SIMD file and the
        // product is invariant under which wave width the driver expresses it
        // in. Measured on gfx1151: 768 * 64 * 4 = 196608, exactly HIP's
        // MaxRegistersPerMultiprocessor.
        if (out->simdsPerMP && amd.vgprsPerSimd &&
            (amd.wavefrontSize == 32u || amd.wavefrontSize == 64u)) {
            const uint64_t regs = (uint64_t) amd.vgprsPerSimd *
                                  amd.wavefrontSize * out->simdsPerMP;
            if (regs >= 1024u && regs <= (1u << 22))
                out->regsPerMP = (uint32_t) regs;
        }
        // Thread residency per MP: the wave cap per SIMD times the SIMDs in one
        // MP times the wave width. Measured on gfx1151: 16 * 4 * 32 = 2048,
        // exactly HIP's MaxThreadsPerMultiProcessor. CAVEAT: on GCN this is the
        // ARCHITECTED cap (10 waves/SIMD -> 2560) and HIP reports its own 2048.
        if (out->simdsPerMP && out->waveSize && amd.wavefrontsPerSimd) {
            const uint64_t th = (uint64_t) amd.wavefrontsPerSimd *
                                out->simdsPerMP * out->waveSize;
            if (th >= 64u && th <= 8192u) out->threadsPerMP = (uint32_t) th;
        }
        // ldsBytesPerMP stays 0 on purpose: VkPhysicalDeviceShaderCorePropertiesAMD
        // carries no LDS size, and reading the per-WORKGROUP cap as the per-MP
        // budget is exactly the substitution rule 1 forbids (on NVIDIA the two
        // differ by 2x). The caller keeps its own constant.
    }
#endif
#if defined(VK_NV_shader_sm_builtins)
    if (hasNvSm && nv.shaderSMCount && nv.shaderSMCount <= 4096u) {
        // NVIDIA's multiprocessor is the SM, reported directly and with no
        // folding — the same unit the CUDA branch reports.
        out->multiprocessorCount = nv.shaderSMCount;
        if (out->waveSize && nv.shaderWarpsPerSM) {
            const uint64_t th = (uint64_t) nv.shaderWarpsPerSM * out->waveSize;
            if (th >= 64u && th <= 8192u) out->threadsPerMP = (uint32_t) th;
        }
        // regsPerMP and simdsPerMP stay 0: Vulkan exposes neither the register
        // file nor the SM's scheduler-partition count on NVIDIA, and an RTX
        // part must never inherit an AMD register file.
    }
#endif

    out->valid = 1;
    return 1;
}

int32_t __cajeta_xpu_vk_built(void) { return 1; }

// Status is VK_SUCCESS only once a device is up.
uint32_t    __cajeta_xpu_vk_driver_id(void)   { return g_xpu_vk.driverId; }
const char* __cajeta_xpu_vk_driver_name(void) { return g_xpu_vk.driverName; }
const char* __cajeta_xpu_vk_driver_info(void) { return g_xpu_vk.driverInfo; }
int32_t __cajeta_xpu_vk_init_status(void) {
    return g_xpu_vk.loaded == 1 ? VK_SUCCESS
         : g_xpu_vk.loaded == 0 ? VK_ERROR_INITIALIZATION_FAILED
                                : g_xpu_vk.initStatus;
}

#else  // no Vulkan SDK header at runtime-build time — Vulkan unavailable.
int32_t __cajeta_xpu_vk_lane_map(void) { return 0; }
static int cajeta_xpu_vulkan_init_locked(void) { return 0; }
static int cajeta_xpu_vk_fill_raw_device(CajetaXpuRawDevice* out) {
    (void) out; return 0;
}
int32_t __cajeta_xpu_vk_built(void)                 { return 0; }
uint32_t    __cajeta_xpu_vk_driver_id(void)   { return 0; }
const char* __cajeta_xpu_vk_driver_name(void) { return ""; }
const char* __cajeta_xpu_vk_driver_info(void) { return ""; }
int32_t __cajeta_xpu_vk_init_status(void)     { return -9; }  // INCOMPATIBLE_DRIVER
int32_t __cajeta_xpu_vk_has_host_query_reset(void) { return 0; }
int32_t __cajeta_xpu_vk_has_sync2(void)            { return 0; }
int32_t __cajeta_xpu_vk_has_calibrated_ts(void)    { return 0; }
int64_t __cajeta_xpu_vk_free_memory_bytes(void)    { return 0; }
static int64_t cajeta_xpu_vk_alloc(uint64_t b) { (void) b; return 0; }
static int64_t caj_vk_alloc_pref(uint64_t b, int s) { (void) b; (void) s; return 0; }
static int64_t cajeta_xpu_vk_slice(int64_t p, uint64_t o) { (void) p; (void) o; return 0; }
static void cajeta_xpu_vk_view_release(int64_t h) { (void) h; }
static void cajeta_xpu_vk_scalar_begin_launch(void) {}
static void cajeta_xpu_vk_scalar_end_launch(void) {}
static int64_t cajeta_xpu_vk_scalar_push(const void* p, uint32_t sz) {
    (void) p; (void) sz; return 0;
}
static void cajeta_xpu_vk_read(int64_t h, void* d, uint64_t b) {
    (void) h; (void) d; (void) b;
}
static void cajeta_xpu_vk_write(int64_t h, const void* s, uint64_t o, uint64_t b) {
    (void) h; (void) s; (void) o; (void) b;
}
static void cajeta_xpu_vk_flush(void) {}
static int64_t cajeta_xpu_vk_event_create(void) { return 1; }
static void cajeta_xpu_vk_event_record(int64_t h) { (void) h; }
static void cajeta_xpu_vk_event_wait(int64_t h) { (void) h; }
static int cajeta_xpu_vk_event_query(int64_t h) { (void) h; return 1; }
static void cajeta_xpu_vk_event_destroy(int64_t h) { (void) h; }
static void cajeta_xpu_vk_note_host_access(int64_t h, int w) { (void) h; (void) w; }
static void* cajeta_xpu_vk_mapped(int64_t h) { (void) h; return NULL; }
static void cajeta_xpu_vk_free(int64_t h) { (void) h; }
static int64_t cajeta_xpu_vk_tex_alloc(uint32_t w, uint32_t h, int storage,
                                       int32_t format, uint32_t depth, int imageKind,
                                       uint32_t arrayLayers, uint32_t mipLevels) {
    (void) w; (void) h; (void) storage; (void) format; (void) depth; (void) imageKind;
    (void) arrayLayers; (void) mipLevels;
    return 0;
}
static void cajeta_xpu_vk_tex_upload(int64_t h, const float* src,
                                     uint32_t w, uint32_t ht, int32_t format) {
    (void) h; (void) src; (void) w; (void) ht; (void) format;
}
static void cajeta_xpu_vk_tex_upload_level(int64_t h, const float* src,
                                           uint32_t lw, uint32_t lh,
                                           uint32_t level, int32_t format) {
    (void) h; (void) src; (void) lw; (void) lh; (void) level; (void) format;
}
static void cajeta_xpu_vk_tex_download(int64_t h, void* d,
                                       uint32_t w, uint32_t ht) {
    (void) h; (void) d; (void) w; (void) ht;
}
static void cajeta_xpu_vk_tex_free(int64_t h) { (void) h; }
static int64_t cajeta_xpu_vk_make_sampler(int32_t f, int32_t a) {
    (void) f; (void) a; return 0;
}
static void cajeta_xpu_vk_destroy_sampler(int64_t h) { (void) h; }
static int64_t cajeta_xpu_vk_accel_build_aabbs(const float* a, uint32_t c) {
    (void) a; (void) c; return 0;
}
static int64_t cajeta_xpu_vk_accel_build_triangles(const float* v, uint32_t t,
                                                   uint32_t s) {
    (void) v; (void) t; (void) s; return 0;
}
static void cajeta_xpu_vk_accel_free(int64_t h) { (void) h; }
static int cajeta_xpu_vk_pipe_builds(const void* s, uint64_t l, const char* e,
                                     const uint8_t* k, int n, unsigned bx, unsigned by,
                                     unsigned bz, unsigned sharedBytes, int userSpecCount,
                                     const int32_t* userSpecValues) {
    (void) s; (void) l; (void) e; (void) k; (void) n; (void) bx; (void) by; (void) bz;
    (void) sharedBytes; (void) userSpecCount; (void) userSpecValues; return 0;
}
static int cajeta_xpu_vk_launch(const void* s, uint64_t l, const char* e,
                                const int64_t* b, const uint8_t* k, int n,
                                unsigned gx, unsigned gy, unsigned gz,
                                unsigned bx, unsigned by, unsigned bz,
                                unsigned sharedBytes,
                                int userSpecCount, const int32_t* userSpecValues) {
    (void) s; (void) l; (void) e; (void) b; (void) k; (void) n;
    (void) gx; (void) gy; (void) gz; (void) bx; (void) by; (void) bz;
    (void) sharedBytes; (void) userSpecCount; (void) userSpecValues; return 0;
}
#endif  // CAJETA_RT_HAS_VULKAN

// The Vulkan branch of the device query, addressable whatever the process
// selected. cajeta_xpu_query_raw_device reaches it through the same helper; a
// box with a working CUDA/HIP stack answers from that stack there, so this is
// how the geometry suite gets at the Vulkan reading on such a box.
int32_t cajeta_xpu_query_raw_device_vulkan(CajetaXpuRawDevice* out) {
    if (!out) return 0;
    memset(out, 0, sizeof(*out));
    const char* dis = getenv("CAJETA_XPU_DEVICE_PROFILE_DISABLE");
    if (dis && dis[0] && dis[0] != '0') return 0;
    pthread_mutex_lock(&g_xpu_cuda_lock);
    const int ok = cajeta_xpu_vulkan_init_locked()
                 ? cajeta_xpu_vk_fill_raw_device(out) : 0;
    pthread_mutex_unlock(&g_xpu_cuda_lock);
    if (!ok) memset(out, 0, sizeof(*out));
    return ok ? 1 : 0;
}

// --- registered kernel modules (cubin images keyed by PTX entry name) -------
