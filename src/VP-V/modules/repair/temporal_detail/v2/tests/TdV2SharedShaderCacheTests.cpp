#include "CppUnitTest.h"
#include "../../../../../tests/support/SharedTestPlCache.h"

#include <libplacebo/dispatch.h>
#include <libplacebo/log.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace {

constexpr int kTestWidth = 64;
constexpr int kTestHeight = 64;

// Separable H-band style Gaussian difference compute shader exercising the exact
// GLSL -> SPIR-V -> HLSL -> DXBC compilation & pl_cache lookup path used by TD v2.
const char* kTdStyleComputeGlsl =
    "#version 450\n"
    "layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;\n"
    "layout(binding = 0, r32f) uniform readonly image2D uSrc;\n"
    "layout(binding = 1, r32f) uniform writeonly image2D uDst;\n"
    "int clampCoord(int v, int hi) { return v < 0 ? 0 : (v > hi ? hi : v); }\n"
    "void main() {\n"
    "    ivec2 p = ivec2(gl_GlobalInvocationID.xy);\n"
    "    ivec2 sz = imageSize(uSrc);\n"
    "    if (p.x >= sz.x || p.y >= sz.y) return;\n"
    "    float c  = imageLoad(uSrc, p).r;\n"
    "    float l  = imageLoad(uSrc, ivec2(clampCoord(p.x - 1, sz.x - 1), p.y)).r;\n"
    "    float r  = imageLoad(uSrc, ivec2(clampCoord(p.x + 1, sz.x - 1), p.y)).r;\n"
    "    float u  = imageLoad(uSrc, ivec2(p.x, clampCoord(p.y - 1, sz.y - 1))).r;\n"
    "    float d  = imageLoad(uSrc, ivec2(p.x, clampCoord(p.y + 1, sz.y - 1))).r;\n"
    "    float blur = 0.40 * c + 0.15 * (l + r + u + d);\n"
    "    float detail = c - blur;\n"
    "    imageStore(uDst, p, vec4(blur + 0.75 * detail, 0.0, 0.0, 1.0));\n"
    "}\n";

std::vector<float> MakeDeterministicFrame() {
    std::vector<float> src(static_cast<size_t>(kTestWidth * kTestHeight), 0.0f);
    uint32_t state = 0x9E3779B9u;
    for (int y = 0; y < kTestHeight; ++y) {
        for (int x = 0; x < kTestWidth; ++x) {
            state ^= state << 13;
            state ^= state >> 17;
            state ^= state << 5;
            const float grain = (static_cast<float>(state & 0xFFFFu) / 65535.0f - 0.5f) * 0.08f;
            const float ramp = 0.2f + 0.5f * (static_cast<float>(x) / static_cast<float>(kTestWidth));
            const float edge = (x >= kTestWidth / 2) ? 0.15f : 0.0f;
            src[static_cast<size_t>(y * kTestWidth + x)] = ramp + edge + grain;
        }
    }
    return src;
}

bool RunFreshD3d11ComputePass(
    pl_cache explicitCache,
    bool useProcessSharedHelper,
    const std::vector<float>& inputPixels,
    std::vector<float>* outPixels,
    bool* outHadAttachedSharedCache) {
    if (!outPixels || static_cast<int>(inputPixels.size()) != kTestWidth * kTestHeight) {
        return false;
    }
    outPixels->assign(static_cast<size_t>(kTestWidth * kTestHeight), -1.0f);

    pl_log_params logParams = pl_log_default_params;
    logParams.log_level = PL_LOG_ERR;
    pl_log log = pl_log_create(PL_API_VER, &logParams);
    if (!log) {
        return false;
    }

    pl_d3d11_params d3dParams;
    std::memset(&d3dParams, 0, sizeof(d3dParams));
    d3dParams.force_software = true;
    d3dParams.allow_software = true;

    pl_d3d11 d3d = useProcessSharedHelper
        ? ::vpv::tests::AttachSharedTestPlCacheOnCreate(pl_d3d11_create(log, &d3dParams), true)
        : pl_d3d11_create(log, &d3dParams);
    if (!d3d || !d3d->gpu) {
        if (d3d) {
            pl_d3d11_destroy(&d3d);
        }
        pl_log_destroy(&log);
        return false;
    }

    if (!useProcessSharedHelper && explicitCache) {
        pl_gpu_set_cache(d3d->gpu, explicitCache);
    }
    if (outHadAttachedSharedCache) {
        *outHadAttachedSharedCache = (::vpv::tests::GetAttachedSharedTestPlCache(d3d) != nullptr);
    }

    pl_dispatch dp = pl_dispatch_create(nullptr, d3d->gpu);
    pl_fmt r32f = pl_find_fmt(
        d3d->gpu,
        PL_FMT_FLOAT,
        1,
        32,
        32,
        static_cast<pl_fmt_caps>(PL_FMT_CAP_STORABLE | PL_FMT_CAP_HOST_READABLE));

    pl_tex srcTex = nullptr;
    pl_tex dstTex = nullptr;
    pl_pass pass = nullptr;
    bool ok = false;

    if (dp && r32f) {
        pl_tex_params srcParams;
        std::memset(&srcParams, 0, sizeof(srcParams));
        srcParams.w = kTestWidth;
        srcParams.h = kTestHeight;
        srcParams.format = r32f;
        srcParams.storable = true;
        srcParams.host_writable = true;
        srcParams.initial_data = inputPixels.data();
        srcTex = pl_tex_create(d3d->gpu, &srcParams);

        pl_tex_params dstParams;
        std::memset(&dstParams, 0, sizeof(dstParams));
        dstParams.w = kTestWidth;
        dstParams.h = kTestHeight;
        dstParams.format = r32f;
        dstParams.storable = true;
        dstParams.host_readable = true;
        dstTex = pl_tex_create(d3d->gpu, &dstParams);

        if (srcTex && dstTex) {
            pl_desc descs[2];
            std::memset(descs, 0, sizeof(descs));
            descs[0].name = "uSrc";
            descs[0].type = PL_DESC_STORAGE_IMG;
            descs[0].binding = 0;
            descs[0].access = PL_DESC_ACCESS_READONLY;

            descs[1].name = "uDst";
            descs[1].type = PL_DESC_STORAGE_IMG;
            descs[1].binding = 1;
            descs[1].access = PL_DESC_ACCESS_WRITEONLY;

            pl_pass_params passParams;
            std::memset(&passParams, 0, sizeof(passParams));
            passParams.type = PL_PASS_COMPUTE;
            passParams.glsl_shader = kTdStyleComputeGlsl;
            passParams.descriptors = descs;
            passParams.num_descriptors = 2;
            pass = pl_pass_create(d3d->gpu, &passParams);

            if (pass) {
                pl_desc_binding bindings[2];
                std::memset(bindings, 0, sizeof(bindings));
                bindings[0].object = srcTex;
                bindings[1].object = dstTex;

                pl_pass_run_params runParams;
                std::memset(&runParams, 0, sizeof(runParams));
                runParams.pass = pass;
                runParams.desc_bindings = bindings;
                runParams.compute_groups[0] = (kTestWidth + 7) / 8;
                runParams.compute_groups[1] = (kTestHeight + 7) / 8;
                runParams.compute_groups[2] = 1;
                pl_pass_run(d3d->gpu, &runParams);

                pl_tex_transfer_params dlParams;
                std::memset(&dlParams, 0, sizeof(dlParams));
                dlParams.tex = dstTex;
                dlParams.ptr = outPixels->data();
                ok = pl_tex_download(d3d->gpu, &dlParams);
            }
        }
    }

    if (pass) {
        pl_pass_destroy(d3d->gpu, &pass);
    }
    if (dstTex) {
        pl_tex_destroy(d3d->gpu, &dstTex);
    }
    if (srcTex) {
        pl_tex_destroy(d3d->gpu, &srcTex);
    }
    if (dp) {
        pl_dispatch_destroy(&dp);
    }
    if (!useProcessSharedHelper && explicitCache) {
        pl_gpu_set_cache(d3d->gpu, nullptr);
    }
    if (useProcessSharedHelper) {
        ::vpv::tests::DetachCacheAndDestroyD3d11(&d3d);
    } else {
        pl_d3d11_destroy(&d3d);
    }
    pl_log_destroy(&log);
    return ok;
}

}  // namespace

namespace VideoProcessorTests {

TEST_CLASS(TdV2SharedShaderCacheTests) {
public:
    BEGIN_TEST_METHOD_ATTRIBUTE(SecondFreshD3d11Instance_HitsSharedPlCacheAndMatchesColdBitForBit)
        TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
    END_TEST_METHOD_ATTRIBUTE()
    TEST_METHOD(SecondFreshD3d11Instance_HitsSharedPlCacheAndMatchesColdBitForBit) {
        const std::vector<float> srcPixels = MakeDeterministicFrame();

        // 1. Negative control: explicit opt-out forces an uncached cold compilation.
        std::vector<float> coldPixels;
        bool coldHadShared = true;
        {
            ::vpv::tests::ScopedSharedTestPlCacheOptOut optOut;
            Assert::IsTrue(::vpv::tests::IsSharedTestPlCacheOptedOut());
            const bool coldOk = RunFreshD3d11ComputePass(
                nullptr, true, srcPixels, &coldPixels, &coldHadShared);
            Assert::IsTrue(coldOk, L"Uncached cold WARP pass must compile and execute cleanly.");
            Assert::IsFalse(coldHadShared, L"Scoped opt-out must suppress shared pl_cache attachment.");
        }
        Assert::IsFalse(::vpv::tests::IsSharedTestPlCacheOptedOut());

        // 2. First cached instance populates an isolated pl_cache and round-trips via atomic disk save/load.
        pl_cache seedCache = ::vpv::tests::CreateIsolatedTestPlCache();
        Assert::IsNotNull(seedCache);
        Assert::AreEqual(0, pl_cache_objects(seedCache));

        std::vector<float> firstCachedPixels;
        const bool firstCachedOk = RunFreshD3d11ComputePass(
            seedCache, false, srcPixels, &firstCachedPixels, nullptr);
        Assert::IsTrue(firstCachedOk, L"First cached WARP pass must succeed.");
        const int populatedObjects = pl_cache_objects(seedCache);
        Assert::IsTrue(populatedObjects > 0, L"Compiled shader binaries must populate pl_cache (pl_cache_objects > 0).");

        const std::string tempDiskFile = ::vpv::tests::detail::JoinCachePath(
            ::vpv::tests::detail::GetCacheBaseDirectory(),
            "vpv_shared_cache_roundtrip_verify.bin");
        Assert::IsTrue(::vpv::tests::SavePlCacheToDiskAtomic(tempDiskFile, seedCache));
        pl_cache_destroy(&seedCache);
        Assert::IsNull(seedCache);

        pl_cache warmCache = ::vpv::tests::CreateIsolatedTestPlCache();
        Assert::IsNotNull(warmCache);
        const int loadedObjects = ::vpv::tests::LoadPlCacheFromDisk(tempDiskFile, warmCache);
        std::remove(tempDiskFile.c_str());
        Assert::AreEqual(populatedObjects, loadedObjects);
        Assert::AreEqual(populatedObjects, pl_cache_objects(warmCache));

        // 3. Second completely fresh pl_d3d11 + pl_dispatch instance hits the pre-populated cache
        // with zero new shader objects added and produces bit-identical float32 pixels to cold run.
        std::vector<float> warmPixels;
        const bool warmOk = RunFreshD3d11ComputePass(
            warmCache, false, srcPixels, &warmPixels, nullptr);
        Assert::IsTrue(warmOk, L"Warm cached WARP pass on fresh pl_d3d11 + pl_dispatch must succeed.");
        Assert::AreEqual(
            populatedObjects,
            pl_cache_objects(warmCache),
            L"Warm second instance must hit existing cached DXBC binaries without adding cold objects.");
        pl_cache_destroy(&warmCache);

        Assert::AreEqual(coldPixels.size(), warmPixels.size());
        Assert::AreEqual(
            0,
            std::memcmp(
                coldPixels.data(),
                warmPixels.data(),
                coldPixels.size() * sizeof(float)),
            L"Warm cached output must be bit-identical (0 ULP difference) to uncached cold output.");

        // 4. End-to-end process-wide AttachSharedTestPlCacheOnCreate + DetachCacheAndDestroyD3d11 verification.
        std::vector<float> processSharedPixels;
        bool sharedAttached = false;
        const bool sharedOk = RunFreshD3d11ComputePass(
            nullptr, true, srcPixels, &processSharedPixels, &sharedAttached);
        Assert::IsTrue(sharedOk);
        Assert::IsTrue(sharedAttached, L"Process-wide shared pl_cache must attach by default on WARP.");
        Assert::AreEqual(
            0,
            std::memcmp(
                coldPixels.data(),
                processSharedPixels.data(),
                coldPixels.size() * sizeof(float)),
            L"Process-wide shared cache run must match cold baseline bit-for-bit.");
    }

    BEGIN_TEST_METHOD_ATTRIBUTE(AdapterCacheKey_StrictlySeparatesWarpFromHardwareAndDriverVersions)
        TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
    END_TEST_METHOD_ATTRIBUTE()
    TEST_METHOD(AdapterCacheKey_StrictlySeparatesWarpFromHardwareAndDriverVersions) {
        ::vpv::tests::AdapterCacheKey warpKey;
        warpKey.isSoftwareAdapter = true;
        warpKey.vendorId = 0x1414u;
        warpKey.deviceId = 0x008Cu;
        warpKey.luidHigh = 0;
        warpKey.luidLow = 0x10203u;
        warpKey.umdDriverVersion = 0x000A000058B00001ull;

        ::vpv::tests::AdapterCacheKey rtx3050TiKey = warpKey;
        rtx3050TiKey.isSoftwareAdapter = false;
        rtx3050TiKey.vendorId = 0x10DEu;
        rtx3050TiKey.deviceId = 0x25A0u;
        rtx3050TiKey.luidLow = 0x99887u;
        rtx3050TiKey.umdDriverVersion = 0x001F0000000F1A2Bull;

        Assert::IsTrue(warpKey != rtx3050TiKey);
        Assert::IsTrue((warpKey < rtx3050TiKey) != (rtx3050TiKey < warpKey));
        Assert::AreNotEqual(
            ::vpv::tests::FormatAdapterCacheFilename(warpKey),
            ::vpv::tests::FormatAdapterCacheFilename(rtx3050TiKey));

        ::vpv::tests::AdapterCacheKey driverBumpKey = rtx3050TiKey;
        driverBumpKey.umdDriverVersion += 1ull;
        Assert::IsTrue(rtx3050TiKey != driverBumpKey);
        Assert::AreNotEqual(
            ::vpv::tests::FormatAdapterCacheFilename(rtx3050TiKey),
            ::vpv::tests::FormatAdapterCacheFilename(driverBumpKey));

        ::vpv::tests::AdapterCacheKey apiBumpKey = rtx3050TiKey;
        apiBumpKey.plApiVer += 1u;
        Assert::IsTrue(rtx3050TiKey != apiBumpKey);
        Assert::AreNotEqual(
            ::vpv::tests::FormatAdapterCacheFilename(rtx3050TiKey),
            ::vpv::tests::FormatAdapterCacheFilename(apiBumpKey));
    }
};

}  // namespace VideoProcessorTests
