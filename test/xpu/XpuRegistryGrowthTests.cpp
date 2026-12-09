// gpu-kernel-parity 9.2.7.4.1: the runtime's kernel-keyed registries keep every entry past their old fixed sizes
// (1024 modules, 2048 manifests, 1024 kparams, 256 dynamic-shared, 2048 census, 1024 rungs, 256 calibration records).
#include "gtest/gtest.h"

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

extern "C" {
int32_t __cajeta_rt_epoch_push(void);
void __cajeta_rt_epoch_pop_to(int32_t depth);
int32_t __cajeta_xpu_active_backend_id(void);
void __cajeta_xpu_register_module_be(const char* kernelName, const void* image, uint64_t len, int32_t backend);
void __cajeta_xpu_register_cpu_kernel(const char* name, void* fn);
int32_t __cajeta_xpu_kernel_registry_count(void);
int64_t __cajeta_xpu_kernel_registry_name(int32_t index, void* outArr, int64_t cap);
void __cajeta_xpu_register_kernel_manifest(const char* kernelName, int32_t backend, const char* arch, const void* json,
                                           uint64_t len);
uint64_t __cajeta_xpu_kernel_manifest_lds(const char* kernelName, int32_t backend);
void __cajeta_xpu_register_kernel_params(const char* name, int32_t count, const uint8_t* kind,
                                         const uint32_t* byteSize);
void __cajeta_xpu_register_dynamic_shared(const char* name, uint32_t bytes);
void cajeta_xpu_census_note_launch(const char* name);
int64_t __cajeta_xpu_kernel_launch_count(void* nameArr, int64_t len);
void cajeta_xpu_rung_note(const char* name, const char* rung);
int64_t __cajeta_xpu_rung_launch_count(void* nameArr, int64_t len, void* rungArr, int64_t rlen);
void __cajeta_xpu_register_calibration_record(const char* slot, const uint8_t* bytes, int64_t len);
void* __cajeta_xpu_calibration_embedded(void* slotArr, int64_t len);
}

namespace {

// A backend id no real backend uses, so these entries reach no launch path.
constexpr int32_t kBackend = 97;
constexpr int32_t kCpu = 3;

// `n` distinct names with `prefix`, kept alive for the registries that hold them by pointer.
std::vector<std::string> names(const char* prefix, int n) {
    std::vector<std::string> v;
    for (int i = 0; i < n; ++i) v.push_back(std::string(prefix) + std::to_string(i));
    return v;
}

// The runtime's int8[] layout: an 8-byte header, then the payload.
std::vector<char> arr(const std::string& s) {
    std::vector<char> a(8 + s.size());
    std::memcpy(a.data() + 8, s.data(), s.size());
    return a;
}

void dummyKernel() {}

} // namespace

TEST(XpuRegistryGrowth, everyModulePastTheOldCapIsRegisteredAndEnumerated) {
    const int32_t depth = __cajeta_rt_epoch_push();
    ASSERT_GT(depth, 0);
    const int32_t before = __cajeta_xpu_kernel_registry_count();
    const int32_t backend = __cajeta_xpu_active_backend_id();
    static const auto ks = names("regGrowModule", 1300);
    static const char image[16] = {3, 2, 35, 7};
    testing::internal::CaptureStderr();
    for (const std::string& k : ks) {
        if (backend == kCpu) __cajeta_xpu_register_cpu_kernel(k.c_str(), (void*) &dummyKernel);
        else __cajeta_xpu_register_module_be(k.c_str(), image, sizeof image, backend);
    }
    const std::string err = testing::internal::GetCapturedStderr();
    const int32_t after = __cajeta_xpu_kernel_registry_count();
    std::vector<char> last(8 + 256);
    const int64_t n = __cajeta_xpu_kernel_registry_name(after - 1, last.data(), 256);
    __cajeta_rt_epoch_pop_to(depth);
    EXPECT_EQ(err.find("FULL"), std::string::npos) << err;
    EXPECT_EQ(after, before + 1300);
    EXPECT_EQ(std::string(last.data() + 8, (size_t) n), ks.back());
}

TEST(XpuRegistryGrowth, aManifestPastTheOldCapIsRead) {
    const int32_t depth = __cajeta_rt_epoch_push();
    ASSERT_GT(depth, 0);
    static const auto ks = names("regGrowManifest", 2300);
    static const std::string json = "{\"footprint\":{\"ldsStaticBytes\":4096}}";
    testing::internal::CaptureStderr();
    for (const std::string& k : ks)
        __cajeta_xpu_register_kernel_manifest(k.c_str(), kBackend, "probe", json.data(), json.size());
    const std::string err = testing::internal::GetCapturedStderr();
    const uint64_t lds = __cajeta_xpu_kernel_manifest_lds(ks.back().c_str(), kBackend);
    __cajeta_rt_epoch_pop_to(depth);
    EXPECT_EQ(err.find("FULL"), std::string::npos) << err;
    EXPECT_EQ(lds, 4096u);
}

TEST(XpuRegistryGrowth, paramsAndDynamicSharedPastTheOldCapsAreKept) {
    const int32_t depth = __cajeta_rt_epoch_push();
    ASSERT_GT(depth, 0);
    static const auto ks = names("regGrowParams", 1300);
    static const uint8_t kind[1] = {0};
    static const uint32_t size[1] = {4};
    testing::internal::CaptureStderr();
    for (const std::string& k : ks) {
        __cajeta_xpu_register_kernel_params(k.c_str(), 1, kind, size);
        __cajeta_xpu_register_dynamic_shared(k.c_str(), 65536);
    }
    const std::string err = testing::internal::GetCapturedStderr();
    __cajeta_rt_epoch_pop_to(depth);
    EXPECT_EQ(err.find("FULL"), std::string::npos) << err;
}

TEST(XpuRegistryGrowth, launchesAndRungsPastTheOldCapsAreCounted) {
    const int32_t depth = __cajeta_rt_epoch_push();
    ASSERT_GT(depth, 0);
    static const auto ks = names("regGrowCensus", 2300);
    for (const std::string& k : ks) {
        cajeta_xpu_census_note_launch(k.c_str());
        cajeta_xpu_rung_note(k.c_str(), "$probe");
    }
    std::vector<char> name = arr(ks.back()), rung = arr("$probe");
    const int64_t launches = __cajeta_xpu_kernel_launch_count(name.data(), (int64_t) ks.back().size());
    const int64_t rungs = __cajeta_xpu_rung_launch_count(name.data(), (int64_t) ks.back().size(), rung.data(), 6);
    __cajeta_rt_epoch_pop_to(depth);
    EXPECT_EQ(launches, 1);
    EXPECT_EQ(rungs, 1);
}

TEST(XpuRegistryGrowth, aCalibrationRecordPastTheOldCapIsRead) {
    const int32_t depth = __cajeta_rt_epoch_push();
    ASSERT_GT(depth, 0);
    static const auto ks = names("regGrowCalib", 300);
    static const uint8_t bytes[4] = {1, 2, 3, 4};
    for (const std::string& k : ks) __cajeta_xpu_register_calibration_record(k.c_str(), bytes, sizeof bytes);
    std::vector<char> slot = arr(ks.back());
    void* got = __cajeta_xpu_calibration_embedded(slot.data(), (int64_t) ks.back().size());
    __cajeta_rt_epoch_pop_to(depth);
    EXPECT_NE(got, nullptr);
}
