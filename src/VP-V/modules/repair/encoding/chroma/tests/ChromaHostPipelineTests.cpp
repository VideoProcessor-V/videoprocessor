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
#include <VP-V/segments/EntranceSegment.h>
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>

#include <libplacebo/d3d11.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/gpu.h>
#include <libplacebo/renderer.h>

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
		}

		// REAL runtime host-path test: instantiates EntranceSegment::Segment, executes Stage::RepairEncoding +
		// Stage::Chroma on a live 4:2:0 frame, and FAILS immediately at runtime if STEADY / BasicChroma / zero-shift
		// bypass / DV guard / Original bypass is broken or removed.
		BEGIN_TEST_METHOD_ATTRIBUTE(HostPath_EntranceSegmentRunsSteadyAndFallbacks_GpuWarp)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(HostPath_EntranceSegmentRunsSteadyAndFallbacks_GpuWarp)
		{
			ScopedPlDevice dev;
			if (!dev.Create())
			{
				Logger::WriteMessage("Skipping HostPath_EntranceSegmentRunsSteadyAndFallbacks_GpuWarp: no D3D11/WARP GPU available");
				return;
			}
			pl_gpu gpu = dev.Gpu();
			const int W = 64, H = 64, cw = 32, ch = 32;
			ScopedPlTex texY(gpu, MakeUnorm16Tex(gpu, W, H, 1, 32768u));
			ScopedPlTex texC(gpu, MakeUnorm16Tex(gpu, cw, ch, 2, 32768u));
			Assert::IsNotNull(texY.tex);
			Assert::IsNotNull(texC.tex);

			auto makeFrame420 = [&](pl_color_system sys, float shiftX, float shiftY) {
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
				f.planes[1].texture = texC.tex;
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

			// (a) Default VP-V mode: STEADY runs once, outputs full-size zero-shift chroma, sets bypassShift=true.
			pl_frame frame = makeFrame420(PL_COLOR_SYSTEM_BT_709, -0.5f, 0.0f);
			EntranceSegment::Request rq;
			rq.sequence = 1;
			Assert::AreEqual(0ull, seg.SteadyChromaCalls());
			Assert::AreEqual(0ull, seg.ChromaRepairCalls());
			Assert::IsTrue(seg.Run(rq, frame));
			Assert::AreEqual(1ull, seg.SteadyChromaCalls(), L"STEADY must actually be called by EntranceSegment");
			Assert::AreEqual(1ull, seg.ChromaRepairCalls(), L"slot 70 log-only repair pass must actually be called");
			Assert::AreEqual(std::string("steady"), seg.LastChromaEnlarger());
			Assert::IsTrue(bypassShift, L"STEADY must suppress duplicate libplacebo chroma enlargement/shift");
			Assert::AreEqual(W, frame.planes[1].texture->params.w);
			Assert::AreEqual(H, frame.planes[1].texture->params.h);
			Assert::AreEqual(0.0f, frame.planes[1].shift_x);
			Assert::AreEqual(0.0f, frame.planes[1].shift_y);

			// (b) Selectable "lanczos3" (BasicChroma) runs directly with zero shift.
			chromaUpscaleVp = "lanczos3";
			bypassShift = false;
			pl_frame frameL3 = makeFrame420(PL_COLOR_SYSTEM_BT_709, -0.5f, 0.0f);
			rq.sequence = 2;
			Assert::IsTrue(seg.Run(rq, frameL3));
			Assert::AreEqual(std::string("lanczos3"), seg.LastChromaEnlarger());
			Assert::IsTrue(bypassShift);
			Assert::AreEqual(W, frameL3.planes[1].texture->params.w);
			Assert::AreEqual(H, frameL3.planes[1].texture->params.h);

			// (c) Dolby Vision and RGB must NOT fall through to BasicChroma or STEADY.
			chromaUpscaleVp = "steady";
			pl_frame frameDv = makeFrame420(PL_COLOR_SYSTEM_DOLBYVISION, -0.5f, 0.0f);
			rq.sequence = 3;
			Assert::IsTrue(seg.Run(rq, frameDv));
			Assert::AreEqual(std::string("libplacebo-fallback"), seg.LastChromaEnlarger());
			Assert::IsFalse(bypassShift);
			Assert::IsTrue(frameDv.planes[1].texture == texC.tex);

			// (d) Original pathway leaves frame untouched and clears stale bypassShift.
			slots.ApplyOriginalPathway();
			bypassShift = true;
			pl_frame frameOrig = makeFrame420(PL_COLOR_SYSTEM_BT_709, -0.5f, 0.0f);
			rq.sequence = 4;
			const unsigned long long steadyBeforeOrig = seg.SteadyChromaCalls();
			Assert::IsTrue(seg.Run(rq, frameOrig));
			Assert::AreEqual(steadyBeforeOrig, seg.SteadyChromaCalls(), L"Original pathway must never call STEADY");
			Assert::IsFalse(bypassShift, L"Original pathway must reset stale bypassLibplaceboChromaShift");
			Assert::IsTrue(frameOrig.planes[1].texture == texC.tex);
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
			Assert::IsFalse(out.bypassLibplaceboChromaShift);
			Assert::AreEqual(0, std::memcmp(m.cb.data.data(), out.cb.data.data(), m.cb.data.size() * sizeof(float)));
			Assert::AreEqual(0, std::memcmp(m.cr.data.data(), out.cr.data.data(), m.cr.data.size() * sizeof(float)));
		}
	};
}
