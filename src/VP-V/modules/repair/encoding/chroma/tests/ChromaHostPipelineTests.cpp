// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// ChromaHostPipelineTests.cpp (2026-12-26 RELEASE)
// Host-path wiring (REAL runtime EntranceSegment GpuWarp execution!), STEADY default-ON,
// BasicChroma fallback, distinct VRAM user IDs, Dolby Vision/RGB guards, Original/off
// negative controls, and log-only player-upsample undo MSTest suite.

#include "pch.h"
#include "CppUnitTest.h"
#include "ChromaTestFixtures.h"

#include <VP-V/core/PipelineSlots.h>
#include <VP-V/core/SlotRegistry.h>
#include <VP-V/core/VramGovernor.h>
#include <VP-V/core/VramUsers.h>
#include <VP-V/modules/control/config/VpvRendererFields.h>
#include <VP-V/modules/input/source_analysis/identity/SourceGeometryProduct.h>
#include <VP-V/modules/repair/encoding/chroma/ChromaRepairModule.h>
#include <VP-V/modules/repair/encoding/chroma/PlayerUpsampleUndo.h>
#include <VP-V/modules/repair/encoding/chroma/PlayerUpsampleUndoGpu.h>
#include <VP-V/segments/EntranceSegment.h>
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>

#include <libplacebo/d3d11.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/gpu.h>
#include <libplacebo/renderer.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;
using namespace Vpv::Chroma;
using namespace Vpv::Chroma::TestFixtures;

namespace Tests
{
	namespace
	{
		class RuntimeTestHost final : public EntranceSegment::Host
		{
		public:
			pl_gpu gpu = nullptr;
			pl_dispatch dispatch = nullptr;
			std::vector<std::pair<std::string, std::string>> engagedFallbacks;
			std::vector<std::string> releasedFallbacks;

			pl_gpu Gpu() const override { return gpu; }
			pl_dispatch Dispatch() override { return dispatch; }
			void EngageFallback(const std::string& id, const std::string& text) override
			{
				engagedFallbacks.push_back(std::make_pair(id, text));
			}
			void ReleaseFallback(const std::string& id) override
			{
				releasedFallbacks.push_back(id);
			}
			bool FieldAhead(uint64_t, uint64_t, std::string&) override { return false; }
			Field FieldOf(uint64_t) const override { return Field(); }
			NextUpload Next() const override { return NextUpload(); }
		};

		struct ScopedPlDevice
		{
			pl_log log = nullptr;
			pl_d3d11 d3d11 = nullptr;
			pl_dispatch dispatch = nullptr;
			std::string adapterName;

			bool Create()
			{
				pl_log_params lp{};
				lp.log_level = PL_LOG_WARN;
				log = pl_log_create(PL_API_VER, &lp);
				const pl_d3d11_params params = ExtendedRangeGpuProbe::TestDeviceParams(&adapterName);
				d3d11 = pl_d3d11_create(log, &params);
				if (!d3d11)
					return false;
				dispatch = pl_dispatch_create(log, d3d11->gpu);
				return dispatch != nullptr;
			}
			pl_gpu Gpu() const { return d3d11 ? d3d11->gpu : nullptr; }
			~ScopedPlDevice()
			{
				if (dispatch) pl_dispatch_destroy(&dispatch);
				if (d3d11) pl_d3d11_destroy(&d3d11);
				if (log) pl_log_destroy(&log);
			}
		};

		struct ScopedPlTex
		{
			pl_gpu gpu = nullptr;
			pl_tex tex = nullptr;
			ScopedPlTex(pl_gpu g, pl_tex t) : gpu(g), tex(t) {}
			~ScopedPlTex() { if (gpu && tex) pl_tex_destroy(gpu, &tex); }
		};

		pl_tex MakeUnorm16Tex(pl_gpu gpu, int w, int h, int comps, uint16_t fill)
		{
			std::vector<uint16_t> buf(static_cast<size_t>(w) * static_cast<size_t>(h) * static_cast<size_t>(comps), fill);
			pl_tex_params p{};
			p.w = w;
			p.h = h;
			p.format = pl_find_named_fmt(gpu, comps == 1 ? "r16" : "rg16");
			p.sampleable = true;
			p.initial_data = buf.data();
			return pl_tex_create(gpu, &p);
		}

                pl_tex MakeUnorm16TexData(pl_gpu gpu, int w, int h, int comps, const std::vector<uint16_t>& buf)
                {
                        pl_tex_params p{};
                        p.w = w;
                        p.h = h;
                        p.format = pl_find_named_fmt(gpu, comps == 1 ? "r16" : "rg16");
                        p.sampleable = true;
                        p.initial_data = buf.data();
                        return pl_tex_create(gpu, &p);
                }

                pl_tex MakeFloat32TexData(pl_gpu gpu, int w, int h, const std::vector<float>& buf)
                {
                        pl_tex_params p{};
                        p.w = w;
                        p.h = h;
                        p.format = pl_find_fmt(gpu, PL_FMT_FLOAT, 1, 32, 32, PL_FMT_CAP_SAMPLEABLE);
                        p.sampleable = true;
                        p.initial_data = buf.data();
                        return pl_tex_create(gpu, &p);
                }

                bool ReadbackUnorm16(pl_gpu gpu, pl_tex tex, int comps, std::vector<uint16_t>& out)
                {
                        if (!gpu || !tex) return false;
                        out.assign(static_cast<size_t>(tex->params.w) * static_cast<size_t>(tex->params.h) * static_cast<size_t>(comps), 0u);
                        pl_tex_transfer_params tp{};
                        tp.tex = tex;
                        tp.ptr = out.data();
                        tp.row_pitch = static_cast<size_t>(tex->params.w) * static_cast<size_t>(comps) * sizeof(uint16_t);
                        return pl_tex_download(gpu, &tp);
                }

                bool ReadbackFloat32(pl_gpu gpu, pl_tex tex, std::vector<float>& out)
                {
                        if (!gpu || !tex) return false;
                        out.assign(static_cast<size_t>(tex->params.w) * static_cast<size_t>(tex->params.h), 0.0f);
                        pl_tex_transfer_params tp{};
                        tp.tex = tex;
                        tp.ptr = out.data();
                        tp.row_pitch = static_cast<size_t>(tex->params.w) * sizeof(float);
                        return pl_tex_download(gpu, &tp);
                }

                bool ReadbackPlaneAsFloat(pl_gpu gpu, pl_tex tex, std::vector<float>& out)
                {
                        if (!gpu || !tex || !tex->params.format) return false;
                        if (tex->params.format->type == PL_FMT_FLOAT)
                                return ReadbackFloat32(gpu, tex, out);
                        std::vector<uint16_t> u16;
                        if (!ReadbackUnorm16(gpu, tex, 1, u16)) return false;
                        out.resize(u16.size());
                        for (size_t i = 0; i < u16.size(); ++i)
                                out[i] = static_cast<float>(u16[i]) / 65535.0f;
                        return true;
                }
	} // namespace

	TEST_CLASS(ChromaHostPipelineTests)
	{
	public:
		TEST_METHOD(Defaults_SteadyIsVpvDefaultOn_RepairOff_DistinctVramIds)
		{
			const VpvRenderer::Fields defaults{};
			Assert::AreEqual(std::string("steady"), defaults.chromaUpscaleVp, L"STEADY must be VP-V default ON");
			Assert::AreEqual(std::string("off"), defaults.chromaRepair, L"slot 70 repair/undo must stay off/log-only until approved");
			Assert::AreNotEqual(static_cast<int>(VpSkeleton::kUserBasicChroma), static_cast<int>(VpSkeleton::kUserChromaUndo),
				L"PlayerUpsampleUndoGpu must use a distinct VRAM user ID, never kUserBasicChroma");
			Assert::AreNotEqual(static_cast<int>(VpSkeleton::kUserBasicChroma), static_cast<int>(VpSkeleton::kUserSteadyChroma),
				L"SteadyChromaGpu must use a distinct VRAM user ID kUserSteadyChroma");
			Assert::AreNotEqual(static_cast<int>(VpSkeleton::kUserChromaUndo), static_cast<int>(VpSkeleton::kUserSteadyChroma),
				L"SteadyChromaGpu and PlayerUpsampleUndoGpu must use distinct VRAM user IDs");
			Assert::IsTrue(std::string(VpSkeleton::VramUserName(VpSkeleton::kUserChromaUndo)).size() > 0);
			Assert::IsTrue(std::string(VpSkeleton::VramUserName(VpSkeleton::kUserSteadyChroma)).size() > 0);

                        // RED on a0abc2fb5 -> GREEN after F4-09 prod fix: both IDs must appear in DeclarableVramUsers().
                        size_t declCount = 0;
                        const uint16_t* declIds = VpSkeleton::DeclarableVramUsers(&declCount);
                        Assert::IsNotNull(declIds);
                        bool hasSteady = false, hasUndo = false;
                        for (size_t i = 0; i < declCount; ++i)
                        {
                                if (declIds[i] == VpSkeleton::kUserSteadyChroma) hasSteady = true;
                                if (declIds[i] == VpSkeleton::kUserChromaUndo) hasUndo = true;
                        }
                        Assert::IsTrue(hasSteady, L"kUserSteadyChroma must be listed in DeclarableVramUsers()");
                        Assert::IsTrue(hasUndo, L"kUserChromaUndo must be listed in DeclarableVramUsers()");
		}

		// REAL runtime host-path test: instantiates EntranceSegment::Segment, executes Stage::RepairEncoding +
		// Stage::Chroma on a live 4:2:0 frame, and FAILS immediately at runtime if STEADY / BasicChroma / zero-shift
                // bypass / DV guard / RGB guard / off mode / Original bypass is broken or removed.
		BEGIN_TEST_METHOD_ATTRIBUTE(HostPath_EntranceSegmentRunsSteadyAndFallbacks_GpuWarp)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(HostPath_EntranceSegmentRunsSteadyAndFallbacks_GpuWarp)
		{
			ScopedPlDevice dev;
                        // F3-01: never silently skip on device-creation failure.
                        Assert::IsTrue(dev.Create(), L"Failed to create libplacebo D3D11/WARP device");
			pl_gpu gpu = dev.Gpu();
			const int W = 64, H = 64, cw = 32, ch = 32;

                        // Non-flat patterned luma and chroma textures (10-bit code shifted left by 6 into 16-bit UNORM).
                        std::vector<uint16_t> yData(static_cast<size_t>(W) * static_cast<size_t>(H));
                        for (int y = 0; y < H; ++y)
                                for (int x = 0; x < W; ++x)
                                {
                                        const uint16_t code10 = static_cast<uint16_t>(128 + ((x * 9 + y * 5) % 640));
                                        yData[static_cast<size_t>(y) * static_cast<size_t>(W) + static_cast<size_t>(x)] = static_cast<uint16_t>(code10 << 6);
                                }
                        std::vector<uint16_t> cData(static_cast<size_t>(cw) * static_cast<size_t>(ch) * 2u);
                        for (int y = 0; y < ch; ++y)
                                for (int x = 0; x < cw; ++x)
                                {
                                        const uint16_t cb10 = static_cast<uint16_t>(220 + ((x * 19 + y * 7) % 520));
                                        const uint16_t cr10 = static_cast<uint16_t>(740 - ((x * 11 + y * 17) % 500));
                                        const size_t idx = (static_cast<size_t>(y) * static_cast<size_t>(cw) + static_cast<size_t>(x)) * 2u;
                                        cData[idx + 0] = static_cast<uint16_t>(cb10 << 6);
                                        cData[idx + 1] = static_cast<uint16_t>(cr10 << 6);
                                }
                        ScopedPlTex texY(gpu, MakeUnorm16TexData(gpu, W, H, 1, yData));
                        ScopedPlTex texC(gpu, MakeUnorm16TexData(gpu, cw, ch, 2, cData));
			Assert::IsNotNull(texY.tex);
			Assert::IsNotNull(texC.tex);

                        auto makeFrame = [&](pl_tex tC, pl_color_system sys, float shiftX, float shiftY) {
				pl_frame f{};
				f.num_planes = 2;
				f.repr.sys = sys;
				f.repr.levels = PL_COLOR_LEVELS_LIMITED;
				f.repr.bits.sample_depth = 16;
				f.repr.bits.color_depth = 10;
				f.repr.bits.bit_shift = 6;
				f.planes[0].texture = texY.tex;
				f.planes[0].components = 1;
				f.planes[0].component_mapping[0] = PL_CHANNEL_Y;
                                f.planes[1].texture = tC;
				f.planes[1].components = 2;
				f.planes[1].component_mapping[0] = PL_CHANNEL_CB;
				f.planes[1].component_mapping[1] = PL_CHANNEL_CR;
				f.planes[1].shift_x = shiftX;
				f.planes[1].shift_y = shiftY;
				return f;
			};

			RuntimeTestHost host;
			host.gpu = gpu;
			host.dispatch = dev.dispatch;

			PipelineSlots::Registry slots;
			slots.SetComponent(PipelineSlots::Id::RepairEncoding, true);
			slots.SetEnabled(PipelineSlots::Id::RepairEncoding, true);
			slots.SetComponent(PipelineSlots::Id::ScalingChromaUpscale, true);
			slots.SetEnabled(PipelineSlots::Id::ScalingChromaUpscale, true);

			bool entranceOnce = false;
			double rebaseFactor = 1.0, rebaseFactorX = 1.0;
			double rebaseFromFactor = 1.0, rebaseFromFactorX = 1.0;
			double debandThreshold = 0.0;
			VpDebander::Params vpDebandParams{};
			DetailPulse::Params detailPulseParams{};
			TextureRestore::Params textureRestoreParams{};
			bool detailPulseRuns = false, textureRestoreRuns = false;
			std::string detailPulseInactive, textureRestoreInactive;
			uint64_t detailPulseAheadSequence = 0;
			std::string chromaRepair = "baseline";
			std::string chromaUpscaleVp = "steady";
			bool bypassShift = false;
			bool hasExplicitSiting = false; // exercise SDR Left / PQ TopLeft fallback on host path

			EntranceSegment::Bindings bindings{};
			bindings.slots = &slots;
			bindings.entranceOnceSetting = &entranceOnce;
			bindings.rebaseFactor = &rebaseFactor;
			bindings.rebaseFactorX = &rebaseFactorX;
			bindings.rebaseFromFactor = &rebaseFromFactor;
			bindings.rebaseFromFactorX = &rebaseFromFactorX;
			bindings.debandThreshold = &debandThreshold;
			bindings.vpDebandParams = &vpDebandParams;
			bindings.detailPulseParams = &detailPulseParams;
			bindings.textureRestoreParams = &textureRestoreParams;
			bindings.detailPulseRuns = &detailPulseRuns;
			bindings.textureRestoreRuns = &textureRestoreRuns;
			bindings.detailPulseInactive = &detailPulseInactive;
			bindings.textureRestoreInactive = &textureRestoreInactive;
			bindings.detailPulseAheadSequence = &detailPulseAheadSequence;
			bindings.chromaRepair = &chromaRepair;
			bindings.chromaUpscaleVp = &chromaUpscaleVp;
			bindings.bypassLibplaceboChromaShift = &bypassShift;
			bindings.hasExplicitChromaSiting = &hasExplicitSiting;

			EntranceSegment::Segment seg(host, bindings);
			struct ScopedRelease {
				EntranceSegment::Segment& s;
				pl_gpu g;
				~ScopedRelease() { s.ReleaseDevice(g); }
			} releaseGuard{ seg, gpu };

                        // (a) Default VP-V mode (SDR BT.709, hasExplicitSiting = false -> Left fallback):
                        //     STEADY runs once, outputs full-size zero-shift non-constant chroma, sets bypassShift=true.
                        pl_frame frameSdr = makeFrame(texC.tex, PL_COLOR_SYSTEM_BT_709, -0.5f, 0.0f);
			EntranceSegment::Request rq;
			rq.sequence = 1;
			Assert::AreEqual(0ull, seg.SteadyChromaCalls());
			Assert::AreEqual(0ull, seg.ChromaRepairCalls());
                        Assert::IsTrue(seg.Run(rq, frameSdr));
			Assert::AreEqual(1ull, seg.SteadyChromaCalls(), L"STEADY must actually be called by EntranceSegment");
			Assert::AreEqual(1ull, seg.ChromaRepairCalls(), L"slot 70 log-only repair pass must actually be called");
			Assert::AreEqual(std::string("steady"), seg.LastChromaEnlarger());
			Assert::IsTrue(bypassShift, L"STEADY must suppress duplicate libplacebo chroma enlargement/shift");
                        Assert::AreEqual(W, frameSdr.planes[1].texture->params.w);
                        Assert::AreEqual(H, frameSdr.planes[1].texture->params.h);
                        Assert::AreEqual(0.0f, frameSdr.planes[1].shift_x);
                        Assert::AreEqual(0.0f, frameSdr.planes[1].shift_y);

                        std::vector<uint16_t> sdrOut;
                        Assert::IsTrue(ReadbackUnorm16(gpu, frameSdr.planes[1].texture, 2, sdrOut));
                        uint16_t minCb = 65535u, maxCb = 0u;
                        for (size_t i = 0; i < sdrOut.size(); i += 2)
                        {
                                minCb = (std::min)(minCb, sdrOut[i]);
                                maxCb = (std::max)(maxCb, sdrOut[i]);
                        }
                        Assert::IsTrue(maxCb > minCb + 1000u, L"upsampled chroma output must be non-constant for patterned input");

                        // (a2) BT.2020 with PQ transfer and hasExplicitSiting = false -> TopLeft default siting differs from SDR Left.
                        pl_frame framePq = makeFrame(texC.tex, PL_COLOR_SYSTEM_BT_2020_NC, -0.5f, 0.0f);
                        framePq.color.transfer = PL_COLOR_TRC_PQ;
                        rq.sequence = 2;
                        Assert::IsTrue(seg.Run(rq, framePq));
                        Assert::AreEqual(std::string("steady"), seg.LastChromaEnlarger());
                        std::vector<uint16_t> pqOut;
                        Assert::IsTrue(ReadbackUnorm16(gpu, framePq.planes[1].texture, 2, pqOut));
                        size_t diffPixels = 0;
                        for (size_t i = 0; i < sdrOut.size(); ++i)
                                if (std::abs(static_cast<int>(sdrOut[i]) - static_cast<int>(pqOut[i])) > 64)
                                        ++diffPixels;
                        Assert::IsTrue(diffPixels > 0, L"BT.2020 PQ default siting (TopLeft) must differ from SDR default siting (Left) on patterned chroma");

			// (b) Selectable "lanczos3" (BasicChroma) runs directly with zero shift.
			chromaUpscaleVp = "lanczos3";
			bypassShift = false;
                        pl_frame frameL3 = makeFrame(texC.tex, PL_COLOR_SYSTEM_BT_709, -0.5f, 0.0f);
                        rq.sequence = 3;
			Assert::IsTrue(seg.Run(rq, frameL3));
			Assert::AreEqual(std::string("lanczos3"), seg.LastChromaEnlarger());
			Assert::IsTrue(bypassShift);
			Assert::AreEqual(W, frameL3.planes[1].texture->params.w);
			Assert::AreEqual(H, frameL3.planes[1].texture->params.h);

                        // (c) Dolby Vision must NOT fall through to BasicChroma or STEADY.
			chromaUpscaleVp = "steady";
                        pl_frame frameDv = makeFrame(texC.tex, PL_COLOR_SYSTEM_DOLBYVISION, -0.5f, 0.0f);
                        rq.sequence = 4;
			Assert::IsTrue(seg.Run(rq, frameDv));
			Assert::AreEqual(std::string("libplacebo-fallback"), seg.LastChromaEnlarger());
			Assert::IsFalse(bypassShift);
			Assert::IsTrue(frameDv.planes[1].texture == texC.tex);

                        // (c2) PL_COLOR_SYSTEM_RGB must NOT run STEADY/BasicChroma and must NOT set bypassShift.
                        const unsigned long long steadyBeforeRgb = seg.SteadyChromaCalls();
                        const unsigned long long basicBeforeRgb = seg.BasicChromaCalls();
                        bypassShift = true;
                        pl_frame frameRgb = makeFrame(texC.tex, PL_COLOR_SYSTEM_RGB, -0.5f, 0.0f);
                        rq.sequence = 5;
                        Assert::IsTrue(seg.Run(rq, frameRgb));
                        Assert::AreEqual(steadyBeforeRgb, seg.SteadyChromaCalls(), L"PL_COLOR_SYSTEM_RGB must bypass STEADY");
                        Assert::AreEqual(basicBeforeRgb, seg.BasicChromaCalls(), L"PL_COLOR_SYSTEM_RGB must bypass BasicChroma");
                        Assert::AreEqual(std::string("libplacebo-fallback"), seg.LastChromaEnlarger());
                        Assert::IsFalse(bypassShift, L"PL_COLOR_SYSTEM_RGB must clear bypassLibplaceboChromaShift");
                        Assert::IsTrue(frameRgb.planes[1].texture == texC.tex);

                        // (c3) chromaUpscaleVp = "off" must report "off" and leave frame untouched.
                        chromaUpscaleVp = "off";
                        bypassShift = true;
                        const unsigned long long steadyBeforeOff = seg.SteadyChromaCalls();
                        pl_frame frameOff = makeFrame(texC.tex, PL_COLOR_SYSTEM_BT_709, -0.5f, 0.0f);
                        rq.sequence = 6;
                        Assert::IsTrue(seg.Run(rq, frameOff));
                        Assert::AreEqual(steadyBeforeOff, seg.SteadyChromaCalls(), L"chromaUpscaleVp='off' must not call STEADY");
                        Assert::AreEqual(std::string("off"), seg.LastChromaEnlarger());
                        Assert::IsFalse(bypassShift, L"chromaUpscaleVp='off' must clear bypassLibplaceboChromaShift");
                        Assert::IsTrue(frameOff.planes[1].texture == texC.tex);

                        // (c4) Unsupported subsampling (4:1:1: cw=W/4, ch=H) triggers visible fallback (BasicChroma or libplacebo).
                        // On a0abc2fb5 STEADY lacks subsampling validation (F4-01); after prod fix it visibly falls back.
                        chromaUpscaleVp = "steady";
                        host.engagedFallbacks.clear();
                        std::vector<uint16_t> c411Data(static_cast<size_t>(W / 4) * static_cast<size_t>(H) * 2u, 32768u);
                        ScopedPlTex texC411(gpu, MakeUnorm16TexData(gpu, W / 4, H, 2, c411Data));
                        Assert::IsNotNull(texC411.tex);
                        pl_frame frame411 = makeFrame(texC411.tex, PL_COLOR_SYSTEM_BT_709, -0.5f, 0.0f);
                        rq.sequence = 7;
                        Assert::IsTrue(seg.Run(rq, frame411));
                        Assert::AreNotEqual(std::string("steady"), seg.LastChromaEnlarger(),
                                L"unsupported 4:1:1 subsampling must trigger STEADY -> BasicChroma/libplacebo fallback");
                        Assert::IsFalse(host.engagedFallbacks.empty(),
                                L"fallback from STEADY on unsupported subsampling must be visibly reported to host");

			// (d) Original pathway leaves frame untouched and clears stale bypassShift.
			slots.ApplyOriginalPathway();
			bypassShift = true;
                        pl_frame frameOrig = makeFrame(texC.tex, PL_COLOR_SYSTEM_BT_709, -0.5f, 0.0f);
                        rq.sequence = 8;
			const unsigned long long steadyBeforeOrig = seg.SteadyChromaCalls();
			Assert::IsTrue(seg.Run(rq, frameOrig));
			Assert::AreEqual(steadyBeforeOrig, seg.SteadyChromaCalls(), L"Original pathway must never call STEADY");
			Assert::IsFalse(bypassShift, L"Original pathway must reset stale bypassLibplaceboChromaShift");
			Assert::IsTrue(frameOrig.planes[1].texture == texC.tex);
		}

                // F3-04: Direct GpuWarp coverage for PlayerUpsampleUndoGpu::BuildConstants and DispatchSamplePickAndCheck.
                // RED on a0abc2fb5 for siting shift (F1-01), unsupported-filter silent zero mask (F1-02),
                // float BTB/WTW clipping (F1-03), and unpopulated activeCodedLo/Hi (F1-04).
                BEGIN_TEST_METHOD_ATTRIBUTE(PlayerUpsampleUndoGpu_SitingFloatRangeActiveSpanAndFilterGate_GpuWarp)
                        TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
                END_TEST_METHOD_ATTRIBUTE()
                TEST_METHOD(PlayerUpsampleUndoGpu_SitingFloatRangeActiveSpanAndFilterGate_GpuWarp)
                {
                        ScopedPlDevice dev;
                        Assert::IsTrue(dev.Create(), L"Failed to create libplacebo D3D11/WARP device");
                        pl_gpu gpu = dev.Gpu();

                        // (1) BuildConstants must populate activeCodedLo/Hi for letterboxed active rect (F1-04).
                        {
                                UndoParams p;
                                p.enabled = true;
                                p.lumaWidth = 64;
                                p.lumaHeight = 64;
                                p.activeLumaRect = { 8, 8, 56, 56 };
                                p.chain.deliveredSubsampling = SourceGeometry::ChromaSubsampling::Yuv444;
                                p.chain.deliveredBitDepth = 10;
                                p.chain.estimatedPlayerFilter = SourceGeometry::PlayerChromaFilter::NearestRepeat;
                                p.chain.statedSiting = SourceGeometry::ChromaSitingKind::Left;

                                const UndoGpuConstants cb = PlayerUpsampleUndoGpu::BuildConstants(p, 64, 64, 32, 32);
                                Assert::AreEqual(4, cb.activeCodedLoX, L"activeCodedLoX must reflect subsampled active rect");
                                Assert::AreEqual(4, cb.activeCodedLoY, L"activeCodedLoY must reflect subsampled active rect");
                                Assert::AreEqual(28, cb.activeCodedHiX, L"activeCodedHiX must reflect subsampled active rect");
                                Assert::AreEqual(28, cb.activeCodedHiY, L"activeCodedHiY must reflect subsampled active rect");
                        }

                        // (2) Siting sample alignment (Left / TopLeft / Center) on non-flat NearestRepeat-style pattern (F1-01).
                        {
                                const int codedW = 4, codedH = 4, delivW = 8, delivH = 8;
                                const SourceGeometry::ChromaSitingKind sitings[] = {
                                        SourceGeometry::ChromaSitingKind::Left,
                                        SourceGeometry::ChromaSitingKind::TopLeft,
                                        SourceGeometry::ChromaSitingKind::Center
                                };
                                for (auto s : sitings)
                                {
                                        // Encode distinct column/row values at coded resolution and forward-expand using CPU reference.
                                        PlaneBufferF32 codedCb(codedW, codedH, 0.0f), codedCr(codedW, codedH, 0.0f);
                                        for (int y = 0; y < codedH; ++y)
                                                for (int x = 0; x < codedW; ++x)
                                                {
                                                        codedCb.At(x, y) = 0.1f + 0.2f * static_cast<float>(x) + 0.05f * static_cast<float>(y);
                                                        codedCr.At(x, y) = 0.9f - 0.15f * static_cast<float>(x) - 0.05f * static_cast<float>(y);
                                                }
                                        const ActiveRect fullCoded = { 0, 0, codedW, codedH };
                                        PlaneBufferF32 delivCb, delivCr;
                                        ApplyForwardCpu(codedCb, delivW, delivH, SourceGeometry::PlayerChromaFilter::NearestRepeat, s, fullCoded, delivCb);
                                        ApplyForwardCpu(codedCr, delivW, delivH, SourceGeometry::PlayerChromaFilter::NearestRepeat, s, fullCoded, delivCr);

                                        ScopedPlTex tCb(gpu, MakeFloat32TexData(gpu, delivW, delivH, delivCb.data));
                                        ScopedPlTex tCr(gpu, MakeFloat32TexData(gpu, delivW, delivH, delivCr.data));
                                        Assert::IsNotNull(tCb.tex);
                                        Assert::IsNotNull(tCr.tex);

                                        UndoParams p;
                                        p.enabled = true;
                                        p.lumaWidth = delivW;
                                        p.lumaHeight = delivH;
                                        p.chain.deliveredSubsampling = SourceGeometry::ChromaSubsampling::Yuv444;
                                        p.chain.deliveredBitDepth = 10;
                                        p.chain.estimatedPlayerFilter = SourceGeometry::PlayerChromaFilter::NearestRepeat;
                                        p.chain.statedSiting = s;

                                        PlayerUpsampleUndoGpu undoGpu;
                                        const UndoGpuConstants cb = PlayerUpsampleUndoGpu::BuildConstants(p, delivW, delivH, codedW, codedH);
                                        pl_tex outCb = nullptr, outCr = nullptr, outMask = nullptr;
                                        Assert::IsTrue(undoGpu.DispatchSamplePickAndCheck(gpu, dev.dispatch, tCb.tex, tCr.tex, cb, outCb, outCr, outMask),
                                                L"NearestRepeat DispatchSamplePickAndCheck must succeed");
                                        std::vector<float> gotCb;
                                        Assert::IsTrue(ReadbackPlaneAsFloat(gpu, outCb, gotCb));
                                        double maxErr = 0.0;
                                        for (size_t i = 0; i < codedCb.data.size(); ++i)
                                                maxErr = (std::max)(maxErr, std::fabs(static_cast<double>(gotCb[i]) - static_cast<double>(codedCb.data[i])));
                                        Assert::IsTrue(maxErr < 0.02, L"GPU sample-pick siting must match CPU Forward NearestRepeat alignment");
                                        undoGpu.Release(gpu);
                                }
                        }

                        // (3) PL_FMT_FLOAT BTB (< 0.0) and WTW (> 1.0) values must not be clamped to [0, 1] (F1-03).
                        {
                                const int codedW = 2, codedH = 2, delivW = 4, delivH = 4;
                                std::vector<float> btbWtw(static_cast<size_t>(delivW) * static_cast<size_t>(delivH), 1.25f);
                                for (int y = 0; y < delivH; ++y)
                                        for (int x = 0; x < 2; ++x)
                                                btbWtw[static_cast<size_t>(y) * static_cast<size_t>(delivW) + static_cast<size_t>(x)] = -0.25f;
                                ScopedPlTex tCb(gpu, MakeFloat32TexData(gpu, delivW, delivH, btbWtw));
                                ScopedPlTex tCr(gpu, MakeFloat32TexData(gpu, delivW, delivH, btbWtw));
                                Assert::IsNotNull(tCb.tex);
                                Assert::IsNotNull(tCr.tex);

                                UndoParams p;
                                p.enabled = true;
                                p.lumaWidth = delivW;
                                p.lumaHeight = delivH;
                                p.chain.deliveredSubsampling = SourceGeometry::ChromaSubsampling::Yuv444;
                                p.chain.deliveredBitDepth = 10;
                                p.chain.estimatedPlayerFilter = SourceGeometry::PlayerChromaFilter::NearestRepeat;
                                p.chain.statedSiting = SourceGeometry::ChromaSitingKind::Center;

                                PlayerUpsampleUndoGpu undoGpu;
                                const UndoGpuConstants cb = PlayerUpsampleUndoGpu::BuildConstants(p, delivW, delivH, codedW, codedH);
                                pl_tex outCb = nullptr, outCr = nullptr, outMask = nullptr;
                                Assert::IsTrue(undoGpu.DispatchSamplePickAndCheck(gpu, dev.dispatch, tCb.tex, tCr.tex, cb, outCb, outCr, outMask));
                                std::vector<float> gotCb;
                                Assert::IsTrue(ReadbackPlaneAsFloat(gpu, outCb, gotCb));
                                bool sawBtb = false, sawWtw = false;
                                for (float v : gotCb)
                                {
                                        if (v < -0.1f) sawBtb = true;
                                        if (v > 1.1f) sawWtw = true;
                                }
                                Assert::IsTrue(sawBtb && sawWtw, L"PL_FMT_FLOAT BTB (<0) and WTW (>1) must not be clipped to [0,1] on GPU");
                                undoGpu.Release(gpu);
                        }

                        // (4) Non-NearestRepeat filter (Bilinear) must NOT be silently reported as all-zero verified mask (F1-02).
                        {
                                const int codedW = 4, codedH = 4, delivW = 8, delivH = 8;
                                std::vector<float> grad(static_cast<size_t>(delivW) * static_cast<size_t>(delivH), 0.0f);
                                for (int y = 0; y < delivH; ++y)
                                        for (int x = 0; x < delivW; ++x)
                                                grad[static_cast<size_t>(y) * static_cast<size_t>(delivW) + static_cast<size_t>(x)] =
                                                        static_cast<float>(x) / static_cast<float>(delivW - 1);
                                ScopedPlTex tCb(gpu, MakeFloat32TexData(gpu, delivW, delivH, grad));
                                ScopedPlTex tCr(gpu, MakeFloat32TexData(gpu, delivW, delivH, grad));
                                Assert::IsNotNull(tCb.tex);
                                Assert::IsNotNull(tCr.tex);

                                UndoParams p;
                                p.enabled = true;
                                p.lumaWidth = delivW;
                                p.lumaHeight = delivH;
                                p.chain.deliveredSubsampling = SourceGeometry::ChromaSubsampling::Yuv444;
                                p.chain.deliveredBitDepth = 10;
                                p.chain.estimatedPlayerFilter = SourceGeometry::PlayerChromaFilter::Bilinear;
                                p.chain.statedSiting = SourceGeometry::ChromaSitingKind::Left;

                                PlayerUpsampleUndoGpu undoGpu;
                                const UndoGpuConstants cb = PlayerUpsampleUndoGpu::BuildConstants(p, delivW, delivH, codedW, codedH);
                                pl_tex outCb = nullptr, outCr = nullptr, outMask = nullptr;
                                const bool ok = undoGpu.DispatchSamplePickAndCheck(gpu, dev.dispatch, tCb.tex, tCr.tex, cb, outCb, outCr, outMask);
                                if (ok)
                                {
                                        std::vector<float> mask;
                                        Assert::IsTrue(ReadbackPlaneAsFloat(gpu, outMask, mask));
                                        bool anyNonZero = false;
                                        for (float m : mask)
                                                if (m > 0.5f) anyNonZero = true;
                                        Assert::IsTrue(anyNonZero, L"non-NearestRepeat filter must NOT silently return an all-zero verified mask");
                                }
                                else
                                {
                                        Assert::IsFalse(undoGpu.LastError().empty(), L"rejected non-NearestRepeat filter must report a clear error message");
                                }
                                undoGpu.Release(gpu);
                        }
                }

		TEST_METHOD(MatrixCaseA_Native420_SteadyDefaultOn_SingleEnlargeZeroShift)
		{
			const MasterFrame444 m = GenerateMaster444(64, 64, 10, false, 0, 1101ULL);
			const PlaneBufferF32 cb420 = Downsample(m.cb, 32, 32);
			const PlaneBufferF32 cr420 = Downsample(m.cr, 32, 32);

			UndoParams p;
			p.enabled = true;
			p.lumaWidth = 64;
			p.lumaHeight = 64;
			p.chain.deliveredSubsampling = SourceGeometry::ChromaSubsampling::Yuv420;
			p.chain.deliveredBitDepth = 10;
			p.chain.gridState = SourceGeometry::ChromaGridState::Native;

			ChromaRepairModule mod;
			int spyCalls = 0;
			mod.SetInvocationSpy([&](const ChromaRepairStatus&) { ++spyCalls; });

			ChromaRepairSettings settings = ParseChromaRepairSettings("baseline", "steady", false);
			const ChromaRepairOutput out = mod.ProcessFrame(cb420, cr420, m.y, nullptr, 0.0f, p, settings);

			Assert::AreEqual(1, spyCalls);
			Assert::IsTrue(out.status.undoStatus == UndoStatus::PassThroughNative);
			Assert::AreEqual(0, out.undoDiag.resampleCount);
			Assert::IsTrue(out.status.singleEnlargementActive);
			Assert::AreEqual(std::string("steady"), std::string(out.status.enlargerName));
			Assert::AreEqual(0.0, out.status.shiftXOut);
			Assert::AreEqual(0.0, out.status.shiftYOut);
			Assert::IsTrue(out.bypassLibplaceboChromaShift);
		}

		TEST_METHOD(MatrixCaseB_RgbInput_BitExactNoop)
		{
			const MasterFrame444 m = GenerateMaster444(32, 32, 10, false, 0, 1102ULL);
			UndoParams p;
			p.enabled = true;
			p.lumaWidth = 32;
			p.lumaHeight = 32;
			p.chain.deliveredSubsampling = SourceGeometry::ChromaSubsampling::Rgb;
			p.chain.deliveredBitDepth = 10;

			ChromaRepairModule mod;
			ChromaRepairSettings settings = ParseChromaRepairSettings("baseline", "steady", false);
			const ChromaRepairOutput out = mod.ProcessFrame(m.cb, m.cr, m.y, nullptr, 0.0f, p, settings);

			Assert::AreEqual(std::string("rgb-input-noop"), out.status.fallbackReason);
			Assert::IsFalse(out.bypassLibplaceboChromaShift);
			Assert::IsFalse(out.status.singleEnlargementActive);
			Assert::AreEqual(0, std::memcmp(m.cb.data.data(), out.cb.data.data(), m.cb.data.size() * sizeof(float)));
			for (float d : out.deltaMap)
				Assert::AreEqual(0.0f, d);
		}

		TEST_METHOD(MatrixCaseC_Lanczos3SelectableFallback_ZeroShift)
		{
			const MasterFrame444 m = GenerateMaster444(64, 64, 10, false, 0, 1103ULL);
			const PlaneBufferF32 cb420 = Downsample(m.cb, 32, 32);
			const PlaneBufferF32 cr420 = Downsample(m.cr, 32, 32);

			UndoParams p;
			p.enabled = false;
			p.lumaWidth = 64;
			p.lumaHeight = 64;
			p.chain.deliveredSubsampling = SourceGeometry::ChromaSubsampling::Yuv420;
			p.chain.deliveredBitDepth = 10;

			ChromaRepairModule mod;
			ChromaRepairSettings settings = ParseChromaRepairSettings("off", "lanczos3", false);
			const ChromaRepairOutput out = mod.ProcessFrame(cb420, cr420, m.y, nullptr, 0.0f, p, settings);
			Assert::AreEqual(std::string("lanczos3"), std::string(out.status.enlargerName));
			Assert::IsTrue(out.status.singleEnlargementActive);
			Assert::IsTrue(out.bypassLibplaceboChromaShift);
		}

		TEST_METHOD(MatrixCaseD_1080pIn4K_CombinedSingleResample_WhenApproved)
		{
			const MasterFrame444 m = GenerateMaster444(64, 64, 10, false, 0, 1104ULL);
			const PlaneBufferF32 coded = Downsample(m.cb, 16, 16);
			const ActiveRect full = { 0, 0, 16, 16 };
			PlaneBufferF32 deliv;
			ApplyForwardCpu(coded, 64, 64, SourceGeometry::PlayerChromaFilter::Bilinear, SourceGeometry::ChromaSitingKind::Left, full, deliv);

			UndoParams p;
			p.enabled = true;
			p.logOnly = false;
			p.lumaWidth = 64;
			p.lumaHeight = 64;
			p.rebaseTargetChromaW = 16;
			p.rebaseTargetChromaH = 16;
			p.chain.deliveredSubsampling = SourceGeometry::ChromaSubsampling::Yuv444;
			p.chain.deliveredBitDepth = 10;
			p.chain.gridState = SourceGeometry::ChromaGridState::PlayerEnlarged;
			p.chain.estimatedPlayerFilter = SourceGeometry::PlayerChromaFilter::Bilinear;
			p.chain.statedSiting = SourceGeometry::ChromaSitingKind::Left;
			p.chain.logOnly = false;

			const UndoResult ur = ApplyUndoCpu(deliv, deliv, p);
			Assert::IsTrue(ur.diag.status == UndoStatus::Ok);
			Assert::AreEqual(1, ur.diag.resampleCount);
			Assert::IsTrue(ur.diag.usedCombinedRebase);
		}

		TEST_METHOD(HostPath_OriginalMode_BitExactNegativeControl)
		{
			const MasterFrame444 m = GenerateMaster444(32, 32, 10, false, 0, 1106ULL);
			UndoParams p;
			p.enabled = true;
			p.lumaWidth = 32;
			p.lumaHeight = 32;
			p.chain.deliveredSubsampling = SourceGeometry::ChromaSubsampling::Yuv420;
			p.chain.deliveredBitDepth = 10;

			ChromaRepairModule mod;
			ChromaRepairSettings settings = ParseChromaRepairSettings("baseline", "steady", true);
			const ChromaRepairOutput out = mod.ProcessFrame(m.cb, m.cr, m.y, nullptr, 0.0f, p, settings);

			Assert::AreEqual(std::string("original-pathway-active"), out.status.fallbackReason);
                        Assert::IsFalse(out.status.fallbackEngaged, L"Original pathway is an intentional mode, not a fallback");
			Assert::IsFalse(out.bypassLibplaceboChromaShift);
			Assert::IsFalse(out.status.singleEnlargementActive);
			Assert::AreEqual(0, std::memcmp(m.cb.data.data(), out.cb.data.data(), m.cb.data.size() * sizeof(float)));
			Assert::AreEqual(0, std::memcmp(m.cr.data.data(), out.cr.data.data(), m.cr.data.size() * sizeof(float)));
		}

		TEST_METHOD(HostPath_DisabledByConfig_BitExactNegativeControl)
		{
			const MasterFrame444 m = GenerateMaster444(32, 32, 10, false, 0, 1107ULL);
			UndoParams p;
			p.enabled = true;
			p.lumaWidth = 32;
			p.lumaHeight = 32;
			p.chain.deliveredSubsampling = SourceGeometry::ChromaSubsampling::Yuv420;
			p.chain.deliveredBitDepth = 10;

			ChromaRepairModule mod;
			ChromaRepairSettings settings = ParseChromaRepairSettings("off", "off", false);
			const ChromaRepairOutput out = mod.ProcessFrame(m.cb, m.cr, m.y, nullptr, 0.0f, p, settings);

			Assert::AreEqual(std::string("disabled-by-config"), out.status.fallbackReason);
                        Assert::IsFalse(out.status.fallbackEngaged, L"disabled-by-config is an intentional setting, not a fallback");
			Assert::IsFalse(out.bypassLibplaceboChromaShift);
			Assert::AreEqual(0, std::memcmp(m.cb.data.data(), out.cb.data.data(), m.cb.data.size() * sizeof(float)));
			Assert::AreEqual(0, std::memcmp(m.cr.data.data(), out.cr.data.data(), m.cr.data.size() * sizeof(float)));
		}
	};
}
