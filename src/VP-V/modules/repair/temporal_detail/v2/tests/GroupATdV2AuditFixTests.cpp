// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Group A (Subagent 4) TD v2 Live Picture Pass & Core Math Audit Regression Tests:
//   - M4-01: Live motion atlas VerifiedField block trust, camera-relative velocity, true F/B disagreement mask,
//            SourceRebase vector-grid mapping, and forward-only vfPrev.fwd landing inversion.
//   - M4-02: perPictureOnly synthesized de-judder phase-picture early bypass (zero aFrame overwrite / 1-hop warp).
//   - M4-03 & M4-04: codeRing same-seq in-place P10 upgrade + bandRing invalidation + 6-slot codeRing / 3-future
//            P3 spare precompute horizon stability (zero 4-slot self-eviction limit cycle; kBandRingSlots == 4).
//   - M4-05 & M3-07: 2.39:1 letterbox crop & SourceRebase cell-grid remapping (neutral bars, zero bottom-34%
//            fail-closed faceMask=1) + backward trk.backVx/backVy and streakLenPx swept-corridor protection.
//   - M4-06: bandRing_ projective Rotation3D keystone fallback & prepacked GPU motion shear commutator guard.
//   - M4-07: Exact Parseval BandWarpVarianceGain (M/H, bilinear & bicubic) avoiding false half-pel blur/focus vetoes.
//   - M4-08: Native 1-LSB step prior parity across 8/10/12-bit + TdHostConnection forensic QuantStepCodes scaling.
//   - M4-09: TdV2GpuLateCarryController 3*cw*ch atlas support, sequence-gap expiry, and fast-object corridor zeroing.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <VP-V/core/ScratchArena.h>
#include <VP-V/core/VramUsers.h>
#include <VP-V/modules/control/skeleton/PlTexBackend.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectTypes.h>
#include <VP-V/modules/repair/temporal_detail/host/TdHostConnection.h>
#include <VP-V/modules/repair/temporal_detail/host/tests/TdHostTestSupport.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2BlendMath.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Gpu.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2GpuLateCarry.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ReferenceEngine.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2StandIns.h>
#if defined(_WIN32)
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>
#include <libplacebo/d3d11.h>
#include <VP-V/tests/support/SharedTestPlCache.h>
#else
#include <libplacebo/dummy.h>
#endif

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <map>
#include <random>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;
using namespace TdV2;
using namespace TdV2::Gpu;

namespace Tests
{
namespace GroupATdV2AuditFixNs
{
	constexpr double kPi = 3.14159265358979323846;

	static bool IsLibplaceboSlowTimingNote(std::string line)
	{
		while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
			line.pop_back();
		static const std::string kSlow = "(slow!)";
		return line.compare(0, 6, "Spent ") == 0
			&& line.find(" ms ") != std::string::npos
			&& line.size() >= kSlow.size()
			&& line.compare(line.size() - kSlow.size(), kSlow.size(), kSlow) == 0;
	}

	struct WarpContext
	{
		std::string capturedLog;
		pl_log log = nullptr;
#if defined(_WIN32)
		pl_d3d11 d3d11 = nullptr;
#endif
		pl_gpu gpu = nullptr;
		pl_dispatch dispatch = nullptr;

		static void OnPlLog(void* priv, enum pl_log_level level, const char* msg)
		{
			if (priv != nullptr && msg != nullptr && level <= PL_LOG_WARN)
			{
				auto* self = static_cast<WarpContext*>(priv);
				if (self->capturedLog.size() < 65536u)
				{
					self->capturedLog += msg;
					self->capturedLog += "\n";
				}
			}
		}

		WarpContext()
		{
			pl_log_params lp = pl_log_default_params;
			lp.log_level = PL_LOG_WARN;
			lp.log_cb = &WarpContext::OnPlLog;
			lp.log_priv = this;
			log = pl_log_create(PL_API_VER, &lp);
			if (log == nullptr)
				return;
#if defined(_WIN32)
			const pl_d3d11_params dp = ExtendedRangeGpuProbe::TestDeviceParams();
			d3d11 = ::vpv::tests::AttachSharedTestPlCacheOnCreate(pl_d3d11_create(log, &dp));
			if (d3d11 == nullptr)
				return;
			gpu = d3d11->gpu;
#else
			pl_gpu_dummy_params dp = pl_gpu_dummy_default_params;
			gpu = pl_gpu_dummy_create(log, &dp);
#endif
			if (gpu == nullptr)
				return;
			dispatch = pl_dispatch_create(log, gpu);
		}

		~WarpContext()
		{
			if (dispatch)
				pl_dispatch_destroy(&dispatch);
#if defined(_WIN32)
			if (d3d11)
				::vpv::tests::DetachCacheAndDestroyD3d11(&d3d11);
#else
			if (gpu)
				pl_gpu_dummy_destroy(&gpu);
#endif
			if (log)
				pl_log_destroy(&log);
		}

		void AssertReady() const
		{
			Assert::IsNotNull(log, L"pl_log_create failed on WARP");
#if defined(_WIN32)
			Assert::IsNotNull(d3d11, L"pl_d3d11_create failed on WARP");
#endif
			Assert::IsNotNull(gpu, L"WARP pl_gpu is null");
			Assert::IsNotNull(dispatch, L"pl_dispatch_create failed on WARP");
		}

		void AssertCleanLog(const char* context = nullptr) const
		{
			std::string remaining;
			size_t pos = 0;
			while (pos < capturedLog.size())
			{
				size_t nl = capturedLog.find('\n', pos);
				if (nl == std::string::npos)
					nl = capturedLog.size();
				std::string line = capturedLog.substr(pos, nl - pos);
				pos = (nl < capturedLog.size()) ? (nl + 1) : nl;
				if (!line.empty() && !IsLibplaceboSlowTimingNote(line))
				{
					remaining += line;
					remaining += "\n";
				}
			}
			if (!remaining.empty())
			{
				const std::string msg = (context != nullptr ? (std::string(context) + ": ") : std::string())
					+ "libplacebo logged warning/error:\n" + remaining;
				Assert::Fail(std::wstring(msg.begin(), msg.end()).c_str());
			}
		}

		WarpContext(const WarpContext&) = delete;
		WarpContext& operator=(const WarpContext&) = delete;
	};

	struct OwnedTex
	{
		pl_gpu gpu = nullptr;
		pl_tex tex = nullptr;
		explicit OwnedTex(pl_gpu g = nullptr) : gpu(g) {}
		~OwnedTex()
		{
			if (gpu && tex)
				pl_tex_destroy(gpu, &tex);
		}
		OwnedTex(const OwnedTex&) = delete;
		OwnedTex& operator=(const OwnedTex&) = delete;
		OwnedTex(OwnedTex&& o) noexcept : gpu(o.gpu), tex(o.tex) { o.tex = nullptr; }
	};

	template <typename T>
	struct ScopedGpuRelease
	{
		T* obj = nullptr;
		pl_gpu gpu = nullptr;
		~ScopedGpuRelease() { if (obj) obj->Release(gpu); }
	};

	template <typename T>
	struct ScopedGpuReset
	{
		T* obj = nullptr;
		pl_gpu gpu = nullptr;
		~ScopedGpuReset() { if (obj) obj->Reset(gpu); }
	};

	pl_tex CreateFloatTex(pl_gpu gpu, int w, int h, int comps, bool storable, const float* initData = nullptr)
	{
		pl_fmt fmt = pl_find_fmt(gpu, PL_FMT_FLOAT, comps, 32, 32,
			static_cast<pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | (storable ? PL_FMT_CAP_STORABLE : 0)));
		Assert::IsNotNull(fmt);
		pl_tex_params tp{};
		tp.w = w;
		tp.h = h;
		tp.format = fmt;
		tp.sampleable = true;
		tp.storable = storable;
		tp.host_readable = true;
		tp.host_writable = (initData == nullptr);
		tp.initial_data = initData;
		pl_tex t = pl_tex_create(gpu, &tp);
		Assert::IsNotNull(t);
		return t;
	}

	pl_tex CreateUnorm16Tex(pl_gpu gpu, int w, int h, int comps, const uint16_t* initData = nullptr)
	{
		pl_fmt fmt = pl_find_fmt(gpu, PL_FMT_UNORM, comps, 16, 16,
			static_cast<pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE));
		Assert::IsNotNull(fmt);
		pl_tex_params tp{};
		tp.w = w;
		tp.h = h;
		tp.format = fmt;
		tp.sampleable = true;
		tp.storable = true;
		tp.host_readable = true;
		tp.initial_data = initData;
		pl_tex t = pl_tex_create(gpu, &tp);
		Assert::IsNotNull(t);
		return t;
	}

	std::vector<uint16_t> DownloadUnorm16(pl_gpu gpu, pl_tex tex, int comps)
	{
		std::vector<uint16_t> out(static_cast<size_t>(tex->params.w) * static_cast<size_t>(tex->params.h) * static_cast<size_t>(comps), 0u);
		if (tex->params.host_readable)
		{
			pl_tex_transfer_params dl{};
			dl.tex = tex;
			dl.ptr = out.data();
			Assert::IsTrue(pl_tex_download(gpu, &dl));
			return out;
		}
		pl_tex_params sp{};
		sp.w = tex->params.w;
		sp.h = tex->params.h;
		sp.format = tex->params.format;
		sp.blit_dst = true;
		sp.host_readable = true;
		OwnedTex stage(gpu);
		stage.tex = pl_tex_create(gpu, &sp);
		Assert::IsNotNull(stage.tex);
		pl_tex_blit_params bp{};
		bp.src = tex;
		bp.dst = stage.tex;
		bp.sample_mode = PL_TEX_SAMPLE_NEAREST;
		pl_tex_blit(gpu, &bp);
		pl_tex_transfer_params dl{};
		dl.tex = stage.tex;
		dl.ptr = out.data();
		Assert::IsTrue(pl_tex_download(gpu, &dl));
		return out;
	}

	std::vector<float> PlaneToFloats(const TdV2Plane& p)
	{
		std::vector<float> f(p.v.size(), 0.0f);
		for (size_t i = 0; i < p.v.size(); ++i)
			f[i] = static_cast<float>(p.v[i]);
		return f;
	}

	pl_frame MakeYuv420Frame10Bit(pl_tex yTex, pl_tex uvTex, float cx0, float cy0, float cx1, float cy1)
	{
		pl_frame f{};
		f.num_planes = 2;
		f.planes[0].texture = yTex;
		f.planes[0].components = 1;
		f.planes[0].component_mapping[0] = 0;
		f.planes[1].texture = uvTex;
		f.planes[1].components = 2;
		f.planes[1].component_mapping[0] = 1;
		f.planes[1].component_mapping[1] = 2;
		f.repr.sys = PL_COLOR_SYSTEM_BT_709;
		f.repr.levels = PL_COLOR_LEVELS_LIMITED;
		f.repr.bits.sample_depth = 16;
		f.repr.bits.color_depth = 10;
		f.repr.bits.bit_shift = 6;
		f.color.primaries = PL_COLOR_PRIM_BT_709;
		f.crop = { cx0, cy0, cx1, cy1 };
		return f;
	}

	class MockVectorEngine final : public VpMotion::IVectorEngine
	{
	public:
		std::map<uint64_t, VpMotion::VerifiedField> fields;
		uint64_t era = 1u;

		uint64_t LatestVerifiedFieldSeq() const override { return fields.empty() ? 0u : fields.rbegin()->first; }
		uint64_t FieldEra() const override { return era; }
		bool FieldOf(uint64_t seqTo, VpMotion::VerifiedField& out) const override
		{
			const auto it = fields.find(seqTo);
			if (it == fields.end())
				return false;
			out = it->second;
			return true;
		}
		float FieldScale() const override { return 1.0f; }
		bool GlobalFromEngine() const override { return false; }
		bool EngineGlobal(uint64_t, VpMotion::GlobalVec& out) const override { out = {}; return false; }
		bool PairSpansSlip(uint64_t, uint64_t) const override { return false; }
		bool FlowIsCpuResident() const override { return false; }
		bool FlowOf(uint64_t, VpMotion::FlowView& out) const override { out = {}; return false; }
		void SetPreEstimateHook(VpMotion::IPreEstimateHook*) override {}
	};

	struct FakeSharedProducts final : ITdSharedProducts
	{
		std::map<uint64_t, QualityPattern::Record> p15;
		std::map<uint64_t, VpUnit::CodingEvidence::SummaryEntry> p16;
		std::map<uint64_t, std::vector<uint8_t>> focus;
		std::map<uint64_t, std::vector<uint8_t>> face;

		bool ReadP15(uint64_t seq, QualityPattern::Record& rec, bool& causal) override
		{
			causal = false;
			const auto it = p15.find(seq);
			if (it == p15.end())
				return false;
			rec = it->second;
			return true;
		}
		bool ReadP16(uint64_t seq, VpUnit::CodingEvidence::SummaryEntry& entry) override
		{
			const auto it = p16.find(seq);
			if (it == p16.end())
				return false;
			entry = it->second;
			return true;
		}
		bool ReadFocus(uint64_t seq, std::vector<uint8_t>& bytes) override
		{
			const auto it = focus.find(seq);
			if (it == focus.end())
				return false;
			bytes = it->second;
			return true;
		}
		bool ReadFace(uint64_t seq, std::vector<uint8_t>& bytes) override
		{
			const auto it = face.find(seq);
			if (it == face.end())
				return false;
			bytes = it->second;
			return true;
		}
	};

	TdV2Plane RenderTexturedMaster(int w, int h, double shiftX, double shiftY)
	{
		TdV2Plane p(w, h, 0.0);
		for (int y = 0; y < h; ++y)
		{
			for (int x = 0; x < w; ++x)
			{
				const double sx = static_cast<double>(x) - shiftX;
				const double sy = static_cast<double>(y) - shiftY;
				const double v = 512.0
					+ 85.0 * std::sin(2.0 * kPi * sx / 7.5) * std::cos(2.0 * kPi * sy / 8.5)
					+ 55.0 * std::cos(2.0 * kPi * (sx / 3.4 - sy / 3.9))
					+ 35.0 * std::sin(2.0 * kPi * (sx + sy) / 4.2);
				p.at(x, y) = (std::max)(64.0, (std::min)(940.0, v));
			}
		}
		return p;
	}
} // namespace GroupATdV2AuditFixNs

TEST_CLASS(GroupATdV2AuditFixTests)
{
public:
	// =========================================================================
	// M4-05 + M3-07 (CPU): 2.39:1 Letterbox Crop & SourceRebase Cell-Grid Remapping
	// + Backward trk.backVx/backVy & streakLenPx Swept-Corridor Protection
	// =========================================================================
	BEGIN_TEST_METHOD_ATTRIBUTE(M4_05_M3_07_LetterboxCropRebaseRemapAndBackwardSweptFastObjectCorridor_Cpu)
		TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(M4_05_M3_07_LetterboxCropRebaseRemapAndBackwardSweptFastObjectCorridor_Cpu)
	{
		using namespace GroupATdV2AuditFixNs;

		// 1. M3-07: Backward swept corridor (backVx, backVy) + streakLenPx expansion in TdHostConnection::OnFrame.
		{
			const int w = 256, h = 160;
			const int hostTag = 101;
			VpvRenderer::Fields s;
			s.temporalDetail = "on";
			FakeSharedProducts prods;

			FastObjects::FastObjectTrack trkWithBack{};
			trkWithBack.id = 1u;
			trkWithBack.type = FastObjects::TrajectoryType::Ballistic;
			trkWithBack.state = FastObjects::ValidityState::Valid;
			trkWithBack.confidence = 0.92f;
			trkWithBack.cx = 120.0f;
			trkWithBack.cy = 80.0f;
			trkWithBack.radiusPx = 6.0f;
			trkWithBack.vx = -48.0f;
			trkWithBack.vy = 0.0f;
			trkWithBack.hasBackVector = true;
			trkWithBack.backVx = -52.0f; // Backward vector -> right swept corridor up to (172, 80), cell cx = 10!
			trkWithBack.backVy = 0.0f;
			trkWithBack.streakLenPx = 36.0f;
			trkWithBack.streakAngleRad = 0.0f;

			FastObjects::FastObjectTrack trkNoBack = trkWithBack;
			trkNoBack.hasBackVector = false;
			trkNoBack.backVx = 0.0f;
			trkNoBack.streakLenPx = 0.0f;

			FastObjects::FastObjectTrackSet setWithBack{}, setNoBack{};
			setWithBack.hasFrame = true;
			setWithBack.frameIndex = 5u;
			setWithBack.count = 1u;
			setWithBack.tracks[0] = trkWithBack;

			setNoBack = setWithBack;
			setNoBack.tracks[0] = trkNoBack;

			TdHostConnection connBack, connNoBack;
			ScopedGpuRelease<TdHostConnection> connBackGuard{ &connBack, nullptr };
			ScopedGpuRelease<TdHostConnection> connNoBackGuard{ &connNoBack, nullptr };
			TdHostConnection::Frame f{};
			f.settings = &s;
			f.host = &hostTag;
			f.seq = 5u;
			f.width = w;
			f.height = h;
			f.products = &prods;
			f.fastObjects = &setWithBack;
			connBack.OnFrame(f);

			f.fastObjects = &setNoBack;
			connNoBack.OnFrame(f);

			const auto* maskBack = connBack.LastInput().FastObjectMaskCells();
			const auto* maskNoBack = connNoBack.LastInput().FastObjectMaskCells();
			Assert::IsNotNull(maskBack);
			Assert::IsNotNull(maskNoBack);

			const int cw = connBack.LastInput().grid.cellsW;
			const size_t backCorridorCell = static_cast<size_t>(5 * cw + 10); // pixel center (168, 88) along backward corridor
			Assert::AreEqual(uint8_t(1u), (*maskBack)[backCorridorCell],
				L"M3-07: Backward swept corridor cell (cx=10, cy=5) must be protected when hasBackVector is true");
			Assert::AreEqual(uint8_t(0u), (*maskNoBack)[backCorridorCell],
				L"Negative control: Without backVx/streakLenPx, opposite-side cell (cx=10, cy=5) must remain 0");

			connBack.Release();
			connNoBack.Release();
		}

		// 2. M4-05: 2.39:1 letterbox crop (3840x1608 inside 3840x2160, cropOriginY=276) + 0.5x SourceRebase (1920x1080).
		{
			const int actW = 3840, actH = 1608;
			const float cropX = 0.0f, cropY = 276.0f;
			const TdCellGrid actGrid = TdCellGrid::ForFrame(actW, actH); // 240 x 101 = 24240 cells
			Assert::AreEqual(240, actGrid.cellsW);
			Assert::AreEqual(101, actGrid.cellsH);

			std::vector<uint8_t> actFace(actGrid.Cells(), 0u);
			std::vector<double> actFocus(actGrid.Cells(), 0.85);
			// Put a single isolated 16x16 face cell at active (cx=121, cy=25) -> active px (1944, 408) -> full src px (1944, 684)
			actFace[static_cast<size_t>(25 * actGrid.cellsW + 121)] = 1u;
			actFocus[static_cast<size_t>(25 * actGrid.cellsW + 121)] = 0.12;

			// (a) Remap to uncropped 4K target cell grid (240 x 135 = 32400 cells, factor = 1.0):
			const auto fullFace = RemapCellMaskToTargetGrid(
				actFace, actGrid, actW, actH, cropX, cropY, 240, 135, 16, 1.0, 1.0);
			const auto fullFocus = RemapFocusConfToTargetGrid(
				actFocus, actGrid, actW, actH, cropX, cropY, 240, 135, 16, 1.0, 1.0);
			Assert::AreEqual(size_t(240 * 135), fullFace.size());
			Assert::AreEqual(size_t(240 * 135), fullFocus.size());

			// Top black bar (ty = 0..16) and bottom black bar (ty = 118..134) MUST emit neutral 0u / 1.0!
			for (int ty : { 0, 8, 16, 118, 126, 134 })
			{
				Assert::AreEqual(uint8_t(0u), fullFace[static_cast<size_t>(ty * 240 + 121)],
					L"M4-05: Baked-in 2.39:1 letterbox black bars must emit faceMask = 0");
				Assert::AreEqual(1.0, fullFocus[static_cast<size_t>(ty * 240 + 121)], 1e-12,
					L"M4-05: Baked-in 2.39:1 letterbox black bars must emit neutral focusConf = 1.0");
			}
			// Bottom 34% of active picture (e.g. ty = 105 -> src y = 1688 -> act y = 1412 < 1608) MUST NOT fail-closed to 1!
			Assert::AreEqual(uint8_t(0u), fullFace[static_cast<size_t>(105 * 240 + 121)],
				L"M4-05: Bottom 34% of active 2.39:1 picture must NEVER fail-closed to faceMask = 1");
			Assert::AreEqual(0.85, fullFocus[static_cast<size_t>(105 * 240 + 121)], 1e-12);
			// Face cell at src y = 684 -> ty = 684 / 16 = 42 must be preserved!
			Assert::AreEqual(uint8_t(1u), fullFace[static_cast<size_t>(42 * 240 + 121)]);
			Assert::AreEqual(0.12, fullFocus[static_cast<size_t>(42 * 240 + 121)], 1e-12);

			// (b) Remap under 0.5x SourceRebase (1920 x 1080 -> 120 x 68 = 8160 cells, factor = 0.5):
			// Odd-indexed single cell (cx=121, cy=25) MUST NOT be dropped by point-subsampling!
			const auto rebFace = RemapCellMaskToTargetGrid(
				actFace, actGrid, actW, actH, cropX, cropY, 120, 68, 16, 0.5, 0.5);
			const auto rebFocus = RemapFocusConfToTargetGrid(
				actFocus, actGrid, actW, actH, cropX, cropY, 120, 68, 16, 0.5, 0.5);
			Assert::AreEqual(size_t(120 * 68), rebFace.size());
			// Target px = (1944 * 0.5, 684 * 0.5) = (972, 342) -> target cell (60, 21)
			Assert::AreEqual(uint8_t(1u), rebFace[static_cast<size_t>(21 * 120 + 60)],
				L"M4-05: Conservative box footprint under 0.5x SourceRebase must preserve odd-cell face protection");
			Assert::AreEqual(0.12, rebFocus[static_cast<size_t>(21 * 120 + 60)], 1e-12,
				L"M4-05: Conservative box min under 0.5x SourceRebase must preserve bokeh focus protection");
		}
	}

	// =========================================================================
	// M4-08 (CPU): Native 1-LSB Step Prior Across 8/10/12-Bit + Scaling Invariance
	// + TdHostConnection Forensic QuantStepCodes Depth Scaling
	// =========================================================================
	BEGIN_TEST_METHOD_ATTRIBUTE(M4_08_NativeLsbStepPriorParityAcross8Bit10Bit12BitAndHostForensicScaling_Cpu)
		TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(M4_08_NativeLsbStepPriorParityAcross8Bit10Bit12BitAndHostForensicScaling_Cpu)
	{
		using namespace GroupATdV2AuditFixNs;

		// 1. ResolveA2StepPrior(hasStepPrior=false) must scale 1-LSB by DepthScale(sourceBits) across 8, 10, and 12-bit!
		for (int bits : { 8, 10, 12 })
		{
			StandInRegistry st;
			const double ds = DepthScale(bits);
			const TdV2::Gpu::Detail::ResolvedA2StepPrior r = TdV2::Gpu::Detail::ResolveA2StepPrior(false, 0.0, 0.5, 0.0, &st, bits);
			Assert::IsTrue(r.stats.valid);
			Assert::AreEqual(ds, r.effStepDelta, 1e-12, L"M4-08: Default step prior must scale by DepthScale(sourceBits)");
			Assert::AreEqual((ds * ds) / 12.0, r.stats.totalVar, 1e-12, L"M4-08: Default 1-LSB variance must scale by DepthScale^2");
			Assert::IsTrue(st.IsActive(StandInKind::StepPriorDefault));
		}

		// 2. Homogeneous degree-1 scaling invariance between 10-bit and 12-bit (out12 == 4.0 * out10 to < 1e-6)!
		{
			const int w = 64, h = 48;
			const int cw = w / 16, ch = h / 16;
			const TdV2Plane master10 = RenderTexturedMaster(w, h, 0.0, 0.0);
			std::mt19937 rng(408u);
			std::uniform_real_distribution<double> err(-3.0, 3.0);
			TdV2Plane cur10 = master10, prev10 = master10, next10 = master10;
			for (size_t i = 0; i < master10.v.size(); ++i)
			{
				cur10.v[i] += err(rng);
				prev10.v[i] += 0.25 * err(rng);
				next10.v[i] += 0.25 * err(rng);
			}
			TdV2Plane cur12(w, h, 0.0), prev12(w, h, 0.0), next12(w, h, 0.0);
			for (size_t i = 0; i < master10.v.size(); ++i)
			{
				cur12.v[i] = 4.0 * cur10.v[i];
				prev12.v[i] = 4.0 * prev10.v[i];
				next12.v[i] = 4.0 * next10.v[i];
			}
			const CellMotionField zeroMv = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);

			Config c10 = MakePreset(Preset::Reference, Mode::On);
			c10.sourceBits = 10;
			c10.enableCarryForward = false;
			Config c12 = c10;
			c12.sourceBits = 12;

			TdV2ReferenceEngine e10(c10), e12(c12);
			FrameProcessInput in10{}, in12{};
			in10.seq = 1u;
			in10.receivedY = cur10;
			in10.cleanY = cur10;
			in10.hasCleanSplit = true;
			in10.hasStepPrior = true;
			in10.estimatedStepDelta = 2.0; // below 4.0 (DepthScale(12)) to exercise baseQuantVar floor scaling!
			in10.prevPeak = { &prev10, &zeroMv, false };
			in10.nextPeak = { &next10, &zeroMv, false };

			in12 = in10;
			in12.receivedY = cur12;
			in12.cleanY = cur12;
			in12.estimatedStepDelta = 8.0; // 4.0 * 2.0
			in12.prevPeak = { &prev12, &zeroMv, false };
			in12.nextPeak = { &next12, &zeroMv, false };

			const FrameProcessResult r10 = e10.ProcessFrame(in10);
			const FrameProcessResult r12 = e12.ProcessFrame(in12);
			double maxScaleErr = 0.0;
			for (size_t i = 0; i < r10.outputY.v.size(); ++i)
				maxScaleErr = (std::max)(maxScaleErr, std::fabs(r12.outputY.v[i] - 4.0 * r10.outputY.v[i]));
			Assert::IsTrue(maxScaleErr < 1e-6, L"M4-08: 12-bit output must equal exact 4.0 * 10-bit output (< 1e-6)");
		}

		// 3. TdHostConnection::OnFrame forensic QuantStepCodes() scaling across 8-bit, 10-bit, and 12-bit P16 sourceBits.
		{
			const int hostTag = 202;
			VpvRenderer::Fields s;
			s.temporalDetail = "on";
			FakeSharedProducts prods;
			QualityPattern::Record rec = TdHostTestSupport::P15Record(10u, QualityPattern::FrameRole::NonReference, true);
			rec.SetBitDepthForensics(12.0f, 0u); // 12.0 codes in 10-bit domain

			const double expectedSteps[3][2] = { { 8.0, 3.0 }, { 10.0, 12.0 }, { 12.0, 48.0 } };
			for (int idx = 0; idx < 3; ++idx)
			{
				const int bits = static_cast<int>(expectedSteps[idx][0]);
				const double expStep = expectedSteps[idx][1];
				prods.p15[10u] = rec;
				VpUnit::CodingEvidence::SummaryEntry se{};
				se.sourceBits = static_cast<uint8_t>(bits);
				prods.p16[10u] = se;

				TdHostConnection conn;
				ScopedGpuRelease<TdHostConnection> connGuard{ &conn, nullptr };
				TdHostConnection::Frame f{};
				f.settings = &s;
				f.host = &hostTag;
				f.seq = 10u;
				f.width = 64;
				f.height = 48;
				f.products = &prods;
				conn.OnFrame(f);
				Assert::IsTrue(conn.LastInput().hasStepPrior);
				Assert::AreEqual(expStep, conn.LastInput().estimatedStepDelta, 0.05,
					L"M4-08: TdHostConnection must scale 10-bit forensic QuantStepCodes by DepthScale(sourceBits)");
				conn.Release();
			}
		}
	}

	// =========================================================================
	// M4-07 (CPU + GpuWarp): Exact Parseval BandWarpVarianceGain (M/H, Bilinear & Bicubic)
	// Suppresses False Half-Pel (0.5, 0.5) Blur & Matched-Focus Vetoes While Preserving Real Blur Veto
	// =========================================================================
	BEGIN_TEST_METHOD_ATTRIBUTE(M4_07_HalfPelBilinearAndBicubicBandWarpVarianceGainNoFalseBlurOrFocusVeto_GpuWarp)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(M4_07_HalfPelBilinearAndBicubicBandWarpVarianceGainNoFalseBlurOrFocusVeto_GpuWarp)
	{
		using namespace GroupATdV2AuditFixNs;

		// 1. Empirical Parseval verification of BandWarpVarianceGain(1|2, false|true, 0.5, 0.5) on 2D impulse response!
		{
			Assert::AreEqual(1.0, BandWarpVarianceGain(1, false, 0.0, 0.0), 1e-14);
			Assert::AreEqual(1.0, BandWarpVarianceGain(1, true, -2.0, 3.0), 1e-14);
			Assert::AreEqual(FineBandBicubicWarpVarianceGain(0.37, -0.41), BandWarpVarianceGain(2, false, 0.37, -0.41), 1e-12);

			const int N = 64;
			const ActiveRect full = ActiveRect::Full(N, N);
			TdV2Plane delta(N, N, 0.0);
			delta.at(N / 2, N / 2) = 100.0;
			StandInRegistry st;
			const ThreeBandPlanes b0 = DecomposeActiveBands(delta, full, &st);
			double e0M = 0.0, e0H = 0.0;
			for (double v : b0.M.v) e0M += v * v;
			for (double v : b0.H.v) e0H += v * v;

			// 2x2 bilinear half-pel (0.5, 0.5) impulse = four 25.0 taps at (N/2, N/2)..(N/2+1, N/2+1)
			TdV2Plane bilHalf(N, N, 0.0);
			bilHalf.at(N / 2, N / 2) = 25.0;
			bilHalf.at(N / 2 + 1, N / 2) = 25.0;
			bilHalf.at(N / 2, N / 2 + 1) = 25.0;
			bilHalf.at(N / 2 + 1, N / 2 + 1) = 25.0;
			const ThreeBandPlanes bBil = DecomposeActiveBands(bilHalf, full, &st);
			double eBilM = 0.0, eBilH = 0.0;
			for (double v : bBil.M.v) eBilM += v * v;
			for (double v : bBil.H.v) eBilH += v * v;

			Assert::AreEqual(eBilM / e0M, BandWarpVarianceGain(1, true, 0.5, 0.5), 1e-6,
				L"M4-07: BandWarpVarianceGain(M, bilinear, 0.5, 0.5) must match exact impulse Parseval ratio");
			Assert::AreEqual(eBilH / e0H, BandWarpVarianceGain(2, true, 0.5, 0.5), 1e-6,
				L"M4-07: BandWarpVarianceGain(H, bilinear, 0.5, 0.5) must match exact impulse Parseval ratio");
		}

		// 2. End-to-end CPU + GPU RealTime bilinear half-pel (0.5, 0.5) crisp peak recovery vs genuinely blurry ref negative control.
		WarpContext wc;
		wc.AssertReady();
		VpSkeleton::PlTexBackend backend(wc.gpu);
		const int w = 64, h = 64, cellPx = 16;
		const int cw = w / cellPx, ch = h / cellPx;
		const ActiveRect full = ActiveRect::Full(w, h);

		auto renderHalfPelMaster = [&](double shiftX, double shiftY) -> TdV2Plane
		{
			TdV2Plane p(w, h, 0.0);
			for (int y = 0; y < h; ++y)
			{
				for (int x = 0; x < w; ++x)
				{
					const double sx = static_cast<double>(x) - shiftX;
					const double sy = static_cast<double>(y) - shiftY;
					const double v = 512.0
						+ 45.0 * std::sin(2.0 * kPi * sx / 7.2) * std::cos(2.0 * kPi * sy / 7.8)
						+ 12.0 * std::cos(2.0 * kPi * (sx / 4.2 - sy / 4.6));
					p.at(x, y) = (std::max)(64.0, (std::min)(940.0, v));
				}
			}
			return p;
		};
		const TdV2Plane curTrue = renderHalfPelMaster(0.0, 0.0);
		const TdV2Plane refPrevCrisp = renderHalfPelMaster(0.5, 0.5);   // warped at (x+0.5, y+0.5) -> matches curTrue
		const TdV2Plane refNextCrisp = renderHalfPelMaster(-0.5, -0.5); // warped at (x-0.5, y-0.5) -> matches curTrue

		// Degrade curValley with realistic quantization noise
		std::mt19937 rng(407u);
		std::normal_distribution<double> qn(0.0, 6.5);
		TdV2Plane curValley = curTrue;
		for (size_t i = 0; i < curValley.v.size(); ++i)
			curValley.v[i] += qn(rng);

		// Genuinely blurred reference negative control (low-band L only of refPrevCrisp -> strong optical/encoder blur!)
		StandInRegistry stBlur;
		const TdV2Plane refPrevBlurred = DecomposeActiveBands(refPrevCrisp, full, &stBlur).L;
		const TdV2Plane refNextBlurred = DecomposeActiveBands(refNextCrisp, full, &stBlur).L;

		const CellMotionField mvPrev = CellMotionField::Uniform(cw, ch, 0.5, 0.5, 0.5, 0.5, RegionMotionClass::Camera);
		const CellMotionField mvNext = CellMotionField::Uniform(cw, ch, -0.5, -0.5, -0.5, -0.5, RegionMotionClass::Camera);

		Config cfg = MakeRealTime4k60Preset(Mode::On);
		cfg.enableBandRingCache = false;
		cfg.enableNorm16RealTimeBands = false;
		cfg.enableBilinearHardwareWarp = true;
		cfg.enableAsymmetricBlindC = true;
		cfg.enableRegionTailoring = true;
		cfg.bokehMatchDelta = 0.35;
		cfg.enableCarryForward = false;

		TdV2ReferenceEngine cpuEng(cfg);
		FrameProcessInput ciCrisp{};
		ciCrisp.seq = 1u;
		ciCrisp.receivedY = curValley;
		ciCrisp.cleanY = curValley;
		ciCrisp.hasCleanSplit = true;
		ciCrisp.hasStepPrior = true;
		ciCrisp.estimatedStepDelta = 22.0;
		ciCrisp.prevPeak = { &refPrevCrisp, &mvPrev, false };
		ciCrisp.nextPeak = { &refNextCrisp, &mvNext, false };
		const FrameProcessResult cpuCrispRes = cpuEng.ProcessFrame(ciCrisp);

		FrameProcessInput ciBlur = ciCrisp;
		ciBlur.prevPeak.cleanPlane = &refPrevBlurred;
		ciBlur.nextPeak.cleanPlane = &refNextBlurred;
		const FrameProcessResult cpuBlurRes = cpuEng.ProcessFrame(ciBlur);

		auto interiorMse = [&](const TdV2Plane& a, const TdV2Plane& b) -> double
		{
			double s = 0.0;
			size_t n = 0;
			for (int y = 8; y < h - 8; ++y)
			{
				for (int x = 8; x < w - 8; ++x)
				{
					const double d = a.at(x, y) - b.at(x, y);
					s += d * d;
					++n;
				}
			}
			return n > 0 ? (s / static_cast<double>(n)) : 0.0;
		};

		const double mseIn = interiorMse(curValley, curTrue);
		const double mseCrispCpu = interiorMse(cpuCrispRes.outputY, curTrue);
		const double mseBlurVsTrue = interiorMse(cpuBlurRes.outputY, curTrue);
		wchar_t m407Diag[256];
		swprintf_s(m407Diag, L"M4-07: mseIn=%.2f mseCrisp=%.2f ratio=%.3f blurRatio=%.3f",
			mseIn, mseCrispCpu, mseCrispCpu / mseIn, mseBlurVsTrue / mseIn);
		Assert::IsTrue(mseCrispCpu < 0.78 * mseIn, m407Diag);
		Assert::IsTrue(mseBlurVsTrue <= 1.05 * mseIn,
			L"Negative control: Genuinely blurred half-pel references must still be rejected without blurring curValley");

		// GPU parity verification on the same half-pel bilinear crisp case
		VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend> arena(backend);
		Assert::IsTrue(arena.Reserve(VpSkeleton::PlanArena(
			TdV2GpuEngine::ArenaRequestsForConfig(wc.gpu, w, h, cfg), VpSkeleton::Tier::T2)));
		TdV2GpuEngine gpuEng(cfg);
		ScopedGpuRelease<TdV2GpuEngine> gpuEngGuard{ &gpuEng, wc.gpu };
		const auto fCur = PlaneToFloats(curValley), fP = PlaneToFloats(refPrevCrisp), fN = PlaneToFloats(refNextCrisp);
		OwnedTex tCur(wc.gpu), tP(wc.gpu), tN(wc.gpu), tOut(wc.gpu);
		tCur.tex = CreateFloatTex(wc.gpu, w, h, 1, false, fCur.data());
		tP.tex = CreateFloatTex(wc.gpu, w, h, 1, false, fP.data());
		tN.tex = CreateFloatTex(wc.gpu, w, h, 1, false, fN.data());
		tOut.tex = CreateFloatTex(wc.gpu, w, h, 1, true, nullptr);

		GpuFrameInput gi{};
		gi.seq = 1u;
		gi.w = w;
		gi.h = h;
		gi.activeRect = full;
		gi.receivedYTex = tCur.tex;
		gi.cleanYTex = tCur.tex;
		gi.hasCleanSplit = true;
		gi.hasStepPrior = true;
		gi.estimatedStepDelta = 22.0;
		gi.prevPeak.cleanTex = tP.tex;
		gi.prevPeak.motion = &mvPrev;
		gi.nextPeak.cleanTex = tN.tex;
		gi.nextPeak.motion = &mvNext;
		GpuFrameOutput go{};
		go.outputYTex = tOut.tex;
		arena.BeginFrame();
		Assert::IsTrue(gpuEng.ProcessFrameGpu(wc.gpu, wc.dispatch, gi, go, &arena) && go.succeeded);
		TdV2Plane gpuOut;
		Assert::IsTrue(TdV2::Gpu::Detail::DownloadPlaneR32F(wc.gpu, tOut.tex, w, h, gpuOut));
		Assert::IsTrue(interiorMse(gpuOut, curTrue) < 0.78 * mseIn,
			L"M4-07 GPU: Half-pel bilinear crisp peaks must recover detail without false blur/focus veto");
		gpuEng.Release(wc.gpu);
		wc.AssertCleanLog("M4_07_HalfPelBilinearAndBicubicBandWarpVarianceGainNoFalseBlurOrFocusVeto_GpuWarp");
	}

	// =========================================================================
	// M4-06 (GpuWarp): bandRing_ Projective Rotation3D Keystone Fallback
	// + Prepacked GPU Motion Shear Commutator [D, W] != 0 Silhouette Halo Guard
	// =========================================================================
	BEGIN_TEST_METHOD_ATTRIBUTE(M4_06_BandRingProjectiveKeystoneFallbackAndPrepackedGpuShearCommutatorGuard_GpuWarp)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(M4_06_BandRingProjectiveKeystoneFallbackAndPrepackedGpuShearCommutatorGuard_GpuWarp)
	{
		using namespace GroupATdV2AuditFixNs;
		WarpContext wc;
		wc.AssertReady();
		VpSkeleton::PlTexBackend backend(wc.gpu);
		const int w = 96, h = 64, cellPx = 16;
		const int cw = w / cellPx, ch = h / cellPx;
		const ActiveRect full = ActiveRect::Full(w, h);

		Config cfgRing = MakeRealTime4k60Preset(Mode::On);
		cfgRing.enableNorm16RealTimeBands = false;
		cfgRing.enableCarryForward = false;
		Config cfgUncached = cfgRing;
		cfgUncached.enableBandRingCache = false;

		VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend> arena(backend);
		Assert::IsTrue(arena.Reserve(VpSkeleton::PlanArena(
			TdV2GpuEngine::ArenaRequestsForConfig(wc.gpu, w, h, cfgRing), VpSkeleton::Tier::T2)));

		// Part A: Rotation3D projective keystone (h[0]=1, h[4]=1, h[1]=h[3]=0, but |h[6]|*w = 0.002 * 96 = 0.192 > 1/16)
		// MUST route through exact warp->decompose fallback!
		{
			const TdV2Plane master = RenderTexturedMaster(w, h, 0.0, 0.0);
			const auto fM = PlaneToFloats(master);
			OwnedTex tCur(wc.gpu), tRefA(wc.gpu), tRefB(wc.gpu), tOut(wc.gpu);
			tCur.tex = CreateFloatTex(wc.gpu, w, h, 1, false, fM.data());
			tRefA.tex = CreateFloatTex(wc.gpu, w, h, 1, false, fM.data());
			tRefB.tex = CreateFloatTex(wc.gpu, w, h, 1, false, fM.data());
			tOut.tex = CreateFloatTex(wc.gpu, w, h, 1, true, nullptr);

			const CellMotionField camMv = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Camera);
			Homography3x3 hKeystone{};
			hKeystone.valid = true;
			hKeystone.h[0] = 1.0; hKeystone.h[4] = 1.0; hKeystone.h[6] = 0.002; hKeystone.h[8] = 1.0; // |h6| * w = 0.192 > 1/16!

			TdV2GpuEngine eng(cfgRing);
			ScopedGpuRelease<TdV2GpuEngine> engGuard{ &eng, wc.gpu };
			arena.BeginFrame();
			Assert::IsTrue(eng.PrecomputeBandRingFrame(wc.gpu, wc.dispatch, 10u, tRefA.tex, full, 10, &arena));
			Assert::IsTrue(eng.PrecomputeBandRingFrame(wc.gpu, wc.dispatch, 12u, tRefB.tex, full, 10, &arena));

			GpuFrameInput gi{};
			gi.seq = 11u;
			gi.w = w;
			gi.h = h;
			gi.activeRect = full;
			gi.receivedYTex = tCur.tex;
			gi.cleanYTex = tCur.tex;
			gi.hasCleanSplit = true;
			gi.hasStepPrior = true;
			gi.estimatedStepDelta = 12.0;
			gi.prevPeak.cleanTex = tRefA.tex;
			gi.prevPeak.cleanSeq = 10u;
			gi.prevPeak.motion = &camMv;
			gi.prevPeak.cameraHomography = hKeystone;
			gi.nextPeak.cleanTex = tRefB.tex;
			gi.nextPeak.cleanSeq = 12u;
			gi.nextPeak.motion = &camMv;
			gi.nextPeak.cameraHomography = hKeystone;

			GpuFrameOutput go{};
			go.outputYTex = tOut.tex;
			arena.BeginFrame();
			Assert::IsTrue(eng.ProcessFrameGpu(wc.gpu, wc.dispatch, gi, go, &arena) && go.succeeded);
			Assert::AreEqual(uint64_t(0u), go.bandRingServedRefs,
				L"M4-06: Projective Rotation3D keystone homography must bypass pre-decomposed bandRing_");
			Assert::AreEqual(uint64_t(2u), go.bandRingWarpFallbackRefs,
				L"M4-06: Projective Rotation3D keystone homography must increment bandRingWarpFallbackRefs");
			eng.Release(wc.gpu);
		}

		// Part B: Prepacked GPU motionVecTex with warm bandRing_ slots: rigid background cells use warm bandRing_
		// while high-shear moving foreground silhouette boundary cells suppress [D, W] != 0 pre-decomposed halo!
		{
			auto makeScene = [&](int fgX0) -> TdV2Plane
			{
				TdV2Plane p(w, h, 200.0);
				for (int y = 0; y < h; ++y)
					for (int x = 0; x < w; ++x)
						p.at(x, y) = 200.0 + 18.0 * std::sin(2.0 * kPi * x / 5.0) * std::cos(2.0 * kPi * y / 6.0);
				for (int y = 16; y < 48; ++y)
					for (int x = fgX0; x < fgX0 + 32; ++x)
						if (x >= 0 && x < w)
							p.at(x, y) = 860.0; // High-contrast bright foreground block
				return p;
			};

			const TdV2Plane curTrue = makeScene(32); // Foreground in cells cx = 2..3, cy = 1..2
			const TdV2Plane prevRef = makeScene(24); // Shifted -8 px in prev frame (true backward mv = -8 on fg, 0 on bg)
			const TdV2Plane nextRef = makeScene(40); // Shifted +8 px in next frame (true forward mv = +8 on fg, 0 on bg)

			TdV2Plane curNoisy = curTrue;
			std::mt19937 rng(406u);
			std::normal_distribution<double> nz(0.0, 4.0);
			for (int y = 0; y < h; ++y)
				for (int x = 0; x < 16; ++x) // Add noise strictly on rigid far-left background column cx=0
					curNoisy.at(x, y) += nz(rng);

			// Build prepacked 3*cw x ch GPU motionVecTex & motionMetaTex (with self-canceling camV=mv on fg to test commutator guard!)
			std::vector<float> mvAtlas(static_cast<size_t>(3 * cw * ch * 4), 0.0f);
			std::vector<float> mmAtlas(static_cast<size_t>(3 * cw * ch * 4), 0.0f);
			for (int slot = 0; slot < 3; ++slot)
			{
				const float fgVx = (slot == 1) ? 8.0f : -8.0f;
				for (int cy = 0; cy < ch; ++cy)
				{
					for (int cx = 0; cx < cw; ++cx)
					{
						const bool isFg = (cx >= 2 && cx <= 3 && cy >= 1 && cy <= 2);
						const float vx = isFg ? fgVx : 0.0f;
						const size_t idx = (static_cast<size_t>(cy) * static_cast<size_t>(3 * cw) + static_cast<size_t>(slot * cw + cx)) * 4u;
						mvAtlas[idx + 0] = vx;
						mvAtlas[idx + 1] = 0.0f;
						mvAtlas[idx + 2] = vx; // Even if camera vector equaled vx (zero relVec), commutator shear guard must catch raw jump!
						mvAtlas[idx + 3] = 0.0f;
						mmAtlas[idx + 0] = static_cast<float>(RegionMotionClass::Camera);
						mmAtlas[idx + 1] = 1.0f;
						mmAtlas[idx + 2] = 1.0f;
						mmAtlas[idx + 3] = 0.0f;
					}
				}
			}

			const auto fCur = PlaneToFloats(curNoisy), fPrev = PlaneToFloats(prevRef), fNext = PlaneToFloats(nextRef);
			OwnedTex tCur(wc.gpu), tPrev(wc.gpu), tNext(wc.gpu), tMv(wc.gpu), tMm(wc.gpu), tOutRing(wc.gpu);
			tCur.tex = CreateFloatTex(wc.gpu, w, h, 1, false, fCur.data());
			tPrev.tex = CreateFloatTex(wc.gpu, w, h, 1, false, fPrev.data());
			tNext.tex = CreateFloatTex(wc.gpu, w, h, 1, false, fNext.data());
			tMv.tex = CreateFloatTex(wc.gpu, 3 * cw, ch, 4, false, mvAtlas.data());
			tMm.tex = CreateFloatTex(wc.gpu, 3 * cw, ch, 4, false, mmAtlas.data());
			tOutRing.tex = CreateFloatTex(wc.gpu, w, h, 1, true, nullptr);

			Config cfgNoEv = cfgRing;
			cfgNoEv.enableEvidenceMotionGate = false;
			TdV2GpuEngine engRing(cfgNoEv);
			ScopedGpuRelease<TdV2GpuEngine> engRingGuard{ &engRing, wc.gpu };
			arena.BeginFrame();
			Assert::IsTrue(engRing.PrecomputeBandRingFrame(wc.gpu, wc.dispatch, 20u, tPrev.tex, full, 10, &arena));
			Assert::IsTrue(engRing.PrecomputeBandRingFrame(wc.gpu, wc.dispatch, 22u, tNext.tex, full, 10, &arena));

			GpuFrameInput gi{};
			gi.seq = 21u;
			gi.w = w;
			gi.h = h;
			gi.activeRect = full;
			gi.receivedYTex = tCur.tex;
			gi.cleanYTex = tCur.tex;
			gi.hasCleanSplit = true;
			gi.hasStepPrior = true;
			gi.estimatedStepDelta = 16.0;
			gi.prevPeak.cleanTex = tPrev.tex;
			gi.prevPeak.cleanSeq = 20u;
			gi.nextPeak.cleanTex = tNext.tex;
			gi.nextPeak.cleanSeq = 22u;
			gi.motionVecTex = tMv.tex;
			gi.motionMetaTex = tMm.tex;

			GpuFrameOutput go{};
			go.outputYTex = tOutRing.tex;
			arena.BeginFrame();
			Assert::IsTrue(engRing.ProcessFrameGpu(wc.gpu, wc.dispatch, gi, go, &arena) && go.succeeded);
			Assert::AreEqual(uint64_t(2u), go.bandRingServedRefs,
				L"M4-06: Prepacked GPU motion must keep 4K60 bandRing_ active on rigid background cells");
			Assert::IsTrue(go.bandRingHits >= 2u);

			TdV2Plane outRing;
			Assert::IsTrue(TdV2::Gpu::Detail::DownloadPlaneR32F(wc.gpu, tOutRing.tex, w, h, outRing));

			// Background cells immediately adjacent to silhouette (x in [26..31], y in [20..44], cell cx=1) must have ZERO 660-code halo bleed!
			double maxSilhouetteBleed = 0.0;
			for (int y = 20; y < 44; ++y)
				for (int x = 26; x <= 31; ++x)
					maxSilhouetteBleed = (std::max)(maxSilhouetteBleed, std::fabs(outRing.at(x, y) - curNoisy.at(x, y)));
			Assert::IsTrue(maxSilhouetteBleed < 1.0,
				L"M4-06: High-shear silhouette cells must suppress pre-decomposed bandRing_ 17x17 halo bleed");

			// Rigid far-left background column cx=0 (zero shear!) MUST still receive genuine temporal repair!
			double bgRepairDiff = 0.0;
			for (int y = 8; y < h - 8; ++y)
				for (int x = 2; x < 12; ++x)
					bgRepairDiff = (std::max)(bgRepairDiff, std::fabs(outRing.at(x, y) - curNoisy.at(x, y)));
			Assert::IsTrue(bgRepairDiff > 1.0,
				L"M4-06: Zero-shear background cells must retain active bandRing_ temporal detail repair");

			engRing.Release(wc.gpu);
		}
		wc.AssertCleanLog("M4_06_BandRingProjectiveKeystoneFallbackAndPrepackedGpuShearCommutatorGuard_GpuWarp");
	}

	// =========================================================================
	// M4-09 (GpuWarp): TdV2GpuLateCarryController 3*cw*ch Motion Atlas Support,
	// Sequence-Gap Immediate Expiry, Fast-Object Corridor Zeroing & 1:1 VRAM Budget
	// =========================================================================
	BEGIN_TEST_METHOD_ATTRIBUTE(M4_09_GpuLateCarryPackedAtlasSequenceGapExpiryAndFastObjectZeroing_GpuWarp)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(M4_09_GpuLateCarryPackedAtlasSequenceGapExpiryAndFastObjectZeroing_GpuWarp)
	{
		using namespace GroupATdV2AuditFixNs;
		WarpContext wc;
		wc.AssertReady();
		constexpr int w = 64, h = 48, cellPx = 16;
		const int cw = w / cellPx, ch = h / cellPx;

		TdV2GpuLateCarryController lc;
		ScopedGpuReset<TdV2GpuLateCarryController> lcGuard{ &lc, wc.gpu };
		StandInRegistry standIns;

		const auto fClean10 = PlaneToFloats(TdV2Plane(w, h, 300.0));
		const auto fDelta10 = PlaneToFloats(TdV2Plane(w, h, 3.0));
		const auto fClean11 = PlaneToFloats(TdV2Plane(w, h, 295.0)); // desiredDir = 300 - 295 = +5.0 > +2.0
		OwnedTex tClean10(wc.gpu), tDelta10(wc.gpu), tClean11(wc.gpu), tOut(wc.gpu), tMvAtlas(wc.gpu), tMmAtlas(wc.gpu);
		tClean10.tex = CreateFloatTex(wc.gpu, w, h, 1, false, fClean10.data());
		tDelta10.tex = CreateFloatTex(wc.gpu, w, h, 1, false, fDelta10.data());
		tClean11.tex = CreateFloatTex(wc.gpu, w, h, 1, false, fClean11.data());
		tOut.tex = CreateFloatTex(wc.gpu, w, h, 1, true, nullptr);

		// Build 3*cw x ch packed motion atlas (slot 0 = valid zero camera motion)
		std::vector<float> mvAtlas(static_cast<size_t>(3 * cw * ch * 4), 0.0f);
		std::vector<float> mmAtlas(static_cast<size_t>(3 * cw * ch * 4), 0.0f);
		for (int cy = 0; cy < ch; ++cy)
		{
			for (int sx = 0; sx < 3 * cw; ++sx)
			{
				const size_t idx = (static_cast<size_t>(cy) * static_cast<size_t>(3 * cw) + static_cast<size_t>(sx)) * 4u;
				mmAtlas[idx + 0] = static_cast<float>(RegionMotionClass::Camera);
				mmAtlas[idx + 1] = 1.0f;
				mmAtlas[idx + 2] = 1.0f;
			}
		}
		tMvAtlas.tex = CreateFloatTex(wc.gpu, 3 * cw, ch, 4, false, mvAtlas.data());
		tMmAtlas.tex = CreateFloatTex(wc.gpu, 3 * cw, ch, 4, false, mmAtlas.data());

		std::vector<uint8_t> fastMask(static_cast<size_t>(cw * ch), 0u);
		fastMask[static_cast<size_t>(1 * cw + 2)] = 1u; // Protect cell (cx=2, cy=1) -> pixels [32..47, 16..31]

		Assert::IsTrue(lc.OnOnTimeFrameGpu(wc.gpu, wc.dispatch, 10u, tDelta10.tex, tClean10.tex, &standIns));

		GpuLateCarryInput in11{};
		in11.seq = 11u;
		in11.curCleanTex = tClean11.tex;
		in11.motionVecTex = tMvAtlas.tex;  // 3 * cw x ch packed atlas, cpuMotion == nullptr!
		in11.motionMetaTex = tMmAtlas.tex;
		in11.fastObjectMask = &fastMask;
		in11.stepTotalVar = 16.0;
		in11.pixelBoundKappa = 1.0;
		in11.cellPx = cellPx;

		const GpuLateCarryDecision d1 = lc.OnLateFrameGpu(wc.gpu, wc.dispatch, in11, tOut.tex, &standIns);
		Assert::IsTrue(d1.carried && !d1.expired && d1.lateStreak == 1,
			L"M4-09: OnLateFrameGpu must accept 3*cw x ch packed motion atlas without expiring");
		Assert::AreEqual(TdV2GpuLateCarryController::EstimatedPersistentVramBytes(w, h, cellPx),
			lc.AllocatedPersistentVramBytes(),
			L"M4-09: AllocatedPersistentVramBytes must match EstimatedPersistentVramBytes 1:1 on packed atlas path");

		TdV2Plane out1;
		Assert::IsTrue(TdV2::Gpu::Detail::DownloadPlaneR32F(wc.gpu, tOut.tex, w, h, out1));
		Assert::AreEqual(0.0, out1.at(36, 20), 1e-6,
			L"M4-09: Fast-object protected cell (2, 1) must be strictly zeroed on late carry");
		Assert::AreEqual(2.0, out1.at(8, 8), 1e-4,
			L"M4-09: Unmasked background cell (0, 0) must carry 2/3 * 3.0 = +2.0 from 3*cw*ch atlas");

		// Sequence-gap test: re-seed on-time at seq = 30, then present seq = 32 (skipped seq 31!) -> MUST expire!
		Assert::IsTrue(lc.OnOnTimeFrameGpu(wc.gpu, wc.dispatch, 30u, tDelta10.tex, tClean10.tex, &standIns));
		GpuLateCarryInput inGap = in11;
		inGap.seq = 32u; // Gap! 32 != 30 + 1
		const GpuLateCarryDecision dGap = lc.OnLateFrameGpu(wc.gpu, wc.dispatch, inGap, tOut.tex, &standIns);
		Assert::IsTrue(!dGap.carried && dGap.expired && standIns.IsActive(StandInKind::LateCarryExpired),
			L"M4-09: Sequence gap (30 -> 32) during late carry must immediately expire");
		TdV2Plane outGap;
		Assert::IsTrue(TdV2::Gpu::Detail::DownloadPlaneR32F(wc.gpu, tOut.tex, w, h, outGap));
		Assert::AreEqual(0.0, outGap.at(8, 8), 1e-6, L"M4-09: Sequence-gap expiry must zero output delta");

		lc.Reset(wc.gpu);
		wc.AssertCleanLog("M4_09_GpuLateCarryPackedAtlasSequenceGapExpiryAndFastObjectZeroing_GpuWarp");
	}

	// =========================================================================
	// M4-01 + M4-02 + M4-04 + M4-05 (GpuWarp): Live TdHostConnection Picture Pass
	// - VerifiedField Trust & SAD-Not-FB & Forward-Grid Landing Inversion & Rebase Scaling (M4-01)
	// - perPictureOnly De-Judder Phase-Picture Bypass (M4-02)
	// - 4-Slot bandRing_ Invariant & Letterbox 2.39:1 Bottom-34% Active Repair (M4-04, M4-05)
	// =========================================================================
	BEGIN_TEST_METHOD_ATTRIBUTE(M4_01_M4_02_M4_04_M4_05_LiveHostMotionTrustFwdInversionDeJudderAndLetterboxRepair_GpuWarp)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(M4_01_M4_02_M4_04_M4_05_LiveHostMotionTrustFwdInversionDeJudderAndLetterboxRepair_GpuWarp)
	{
		using namespace GroupATdV2AuditFixNs;
		Assert::AreEqual(6, TdV2GpuEngine::kBandRingSlots, L"Pinned invariant: kBandRingSlots must equal DelayBudget::kDesignDepth + 2 == 6");

		WarpContext wc;
		wc.AssertReady();
		const int w = 96, h = 64;
		const int cw = w / 2, ch = h / 2;
		const int mcw = w / 16, mch = h / 16;

		// Build crisp peak frame 1 (object at x in [16..48)) and noisy valley frame 2 (object moved +16 px right to x in [32..64))
		auto buildYUnorm = [&](int objX0, double noiseAmp, uint32_t seed) -> std::vector<uint16_t>
		{
			std::mt19937 rng(seed);
			std::normal_distribution<double> nz(0.0, noiseAmp);
			std::vector<uint16_t> y(static_cast<size_t>(w * h), 0u);
			for (int py = 0; py < h; ++py)
			{
				for (int px = 0; px < w; ++px)
				{
					const bool inObj = (px >= objX0 && px < objX0 + 32 && py >= 16 && py < 48);
					const double localX = inObj ? static_cast<double>(px - objX0) : static_cast<double>(px);
					double code10 = inObj
						? (640.0 + 70.0 * std::sin(2.0 * kPi * localX / 6.0) * std::cos(2.0 * kPi * py / 6.0))
						: (280.0 + 45.0 * std::cos(2.0 * kPi * px / 7.0) * std::sin(2.0 * kPi * py / 8.0));
					code10 = (std::max)(64.0, (std::min)(940.0, code10 + nz(rng)));
					y[static_cast<size_t>(py * w + px)] = static_cast<uint16_t>(std::lround((code10 / 1023.0) * 65535.0));
				}
			}
			return y;
		};

		const auto yPeak1 = buildYUnorm(16, 0.0, 1u);
		const auto yValley2 = buildYUnorm(32, 8.0, 2u);
		const auto yPhaseInterp = buildYUnorm(24, 0.0, 3u); // Distinct halfway interpolated de-judder phase picture!
		const std::vector<uint16_t> uvNeutral(static_cast<size_t>(cw * ch * 2), 32768u);

		OwnedTex tY1(wc.gpu), tY2(wc.gpu), tYPhase(wc.gpu), tUv(wc.gpu), tFwdOnly(wc.gpu), tZeroTrust(wc.gpu);
		tY1.tex = CreateUnorm16Tex(wc.gpu, w, h, 1, yPeak1.data());
		tY2.tex = CreateUnorm16Tex(wc.gpu, w, h, 1, yValley2.data());
		tYPhase.tex = CreateUnorm16Tex(wc.gpu, w, h, 1, yPhaseInterp.data());
		tUv.tex = CreateUnorm16Tex(wc.gpu, cw, ch, 2, uvNeutral.data());

		// Build forward-only VerifiedField on frame 1's grid (t-1 -> t):
		// Object at frame 1 cells cx in [1..2], cy in [1..2] has forward vector (+16, 0), trust = 0.95, huge 8-bit SAD w = 250.0!
		std::vector<float> fwdData(static_cast<size_t>(mcw * mch * 4), 0.0f);
		std::vector<float> zeroTrustData(static_cast<size_t>(mcw * mch * 4), 0.0f);
		for (int cy = 0; cy < mch; ++cy)
		{
			for (int cx = 0; cx < mcw; ++cx)
			{
				const bool inObj1 = (cx >= 1 && cx <= 2 && cy >= 1 && cy <= 2);
				const size_t idx = static_cast<size_t>(cy * mcw + cx) * 4u;
				fwdData[idx + 0] = inObj1 ? 16.0f : 0.0f;
				fwdData[idx + 1] = 0.0f;
				fwdData[idx + 2] = 0.95f;
				fwdData[idx + 3] = 250.0f; // Large 8-bit block SAD that MUST NOT trigger pixel F/B occlusion kill!

				zeroTrustData[idx + 0] = fwdData[idx + 0];
				zeroTrustData[idx + 2] = 0.01f; // Untrusted negative control
			}
		}
		tFwdOnly.tex = CreateFloatTex(wc.gpu, mcw, mch, 4, false, fwdData.data());
		tZeroTrust.tex = CreateFloatTex(wc.gpu, mcw, mch, 4, false, zeroTrustData.data());

		MockVectorEngine vecEng;
		VpMotion::VerifiedField vf2{};
		vf2.pairFrom = 1u;
		vf2.pairTo = 2u;
		vf2.fwd = tFwdOnly.tex;
		vf2.bwd = nullptr; // Forward-only: exercises M4-01 forward-landing inversion + SAD-not-FB!
		vf2.gridW = mcw;
		vf2.gridH = mch;
		vf2.blockSize = 16;
		vf2.scaleToSourcePx = 1.0f;
		vecEng.fields[2u] = vf2;

		const pl_frame frame1 = MakeYuv420Frame10Bit(tY1.tex, tUv.tex, 0.0f, 0.0f, float(w), float(h));
		const pl_frame frame2 = MakeYuv420Frame10Bit(tY2.tex, tUv.tex, 0.0f, 0.0f, float(w), float(h));
		const pl_frame framePhase = MakeYuv420Frame10Bit(tYPhase.tex, tUv.tex, 0.0f, 0.0f, float(w), float(h));

		// M4-03 & M4-04 direct bandRing_ invalidation & 1-protected + 3-future zero-self-eviction check (kBandRingSlots == 4):
		{
			VpSkeleton::PlTexBackend bRing(wc.gpu);
			Config cfgBr = MakeRealTime4k60Preset(Mode::On);
			VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend> arBr(bRing);
			Assert::IsTrue(arBr.Reserve(VpSkeleton::PlanArena(
				TdV2GpuEngine::ArenaRequestsForConfig(wc.gpu, w, h, cfgBr), VpSkeleton::Tier::T2)));
			std::vector<float> fInit(static_cast<size_t>(w * h), 320.0f);
			OwnedTex tB0(wc.gpu), tB1(wc.gpu), tB2(wc.gpu), tB3(wc.gpu);
			tB0.tex = CreateFloatTex(wc.gpu, w, h, 1, false, fInit.data());
			tB1.tex = CreateFloatTex(wc.gpu, w, h, 1, false, fInit.data());
			tB2.tex = CreateFloatTex(wc.gpu, w, h, 1, false, fInit.data());
			tB3.tex = CreateFloatTex(wc.gpu, w, h, 1, false, fInit.data());
			const ActiveRect fullAr = ActiveRect::Full(w, h);
			TdV2GpuEngine brEng(cfgBr);
			ScopedGpuRelease<TdV2GpuEngine> brEngGuard{ &brEng, wc.gpu };
			arBr.BeginFrame();
			Assert::IsTrue(brEng.PrecomputeBandRingFrame(wc.gpu, wc.dispatch, 100u, tB0.tex, fullAr, 10, &arBr));
			const uint64_t protBase[1] = { 100u };
			brEng.SetProtectedBandRingSeqs(protBase, 1u);
			// Precompute kBandRingSlots - 1 == 3 futures {101, 102, 103}: ALL 4 slots {100..103} must stay warm (zero self-eviction)!
			Assert::IsTrue(brEng.PrecomputeBandRingFrame(wc.gpu, wc.dispatch, 101u, tB1.tex, fullAr, 10, &arBr));
			Assert::IsTrue(brEng.PrecomputeBandRingFrame(wc.gpu, wc.dispatch, 102u, tB2.tex, fullAr, 10, &arBr));
			Assert::IsTrue(brEng.PrecomputeBandRingFrame(wc.gpu, wc.dispatch, 103u, tB3.tex, fullAr, 10, &arBr));
			Assert::IsTrue(brEng.HasWarmBandRingFrame(100u, tB0.tex, 10, fullAr));
			Assert::IsTrue(brEng.HasWarmBandRingFrame(101u, tB1.tex, 10, fullAr));
			Assert::IsTrue(brEng.HasWarmBandRingFrame(102u, tB2.tex, 10, fullAr));
			Assert::IsTrue(brEng.HasWarmBandRingFrame(103u, tB3.tex, 10, fullAr));
			// M4-03: InvalidateBandRingSeq evicts upgraded P10 seq cleanly without disturbing neighbor slots.
			brEng.InvalidateBandRingSeq(101u);
			Assert::IsFalse(brEng.HasWarmBandRingFrame(101u, tB1.tex, 10, fullAr));
			Assert::IsTrue(brEng.HasWarmBandRingFrame(102u, tB2.tex, 10, fullAr));
			brEng.Release(wc.gpu);
		}

		const int hostTag = 401;
		TdHostTestSupport::RecordingDemand recDemand;
		VpvRenderer::Fields s;
		s.temporalDetail = "on";
		FakeSharedProducts prods;
		QualityPattern::Record rPeak = TdHostTestSupport::P15Record(1u, QualityPattern::FrameRole::Peak, true);
		rPeak.SetBitDepthForensics(1.0f, 0u);
		QualityPattern::Record rVal = TdHostTestSupport::P15Record(2u, QualityPattern::FrameRole::NonReference, true);
		rVal.SetBitDepthForensics(14.0f, 0u);
		prods.p15[1u] = rPeak;
		prods.p15[2u] = rVal;

		TdHostConnection conn;
		ScopedGpuRelease<TdHostConnection> connGuard{ &conn, wc.gpu };
		TdHostConnection::Frame f1{};
		f1.settings = &s;
		f1.host = &hostTag;
		f1.seq = 1u;
		f1.width = w;
		f1.height = h;
		f1.demand = &recDemand;
		f1.products = &prods;
		f1.backwardOnly = true;
		conn.OnFrame(f1);
		conn.ArmRenderContext(wc.gpu, wc.dispatch, frame1, &vecEng, 24.0, false, nullptr);
		pl_frame out1{};
		Assert::IsTrue(conn.ApplyEntrancePicturePass(wc.gpu, wc.dispatch, frame1, out1, 1u, 1.0, 1.0, 0, false, false, nullptr));

		// M4-02 + AUD-05 check: immediately invoke perPictureOnly = true on synthesized de-judder phase picture with SAME seq = 1u!
		// AUD-05 runs perPictureOnly safely on scratch without overwriting codeRing[1] or mutating carry/anchor.
		pl_frame outPhase{};
		const bool phaseApplied = conn.ApplyEntrancePicturePass(
			wc.gpu, wc.dispatch, framePhase, outPhase, 1u, 1.0, 1.0, 1, false, /*perPictureOnly=*/true, nullptr);
		Assert::IsTrue(phaseApplied, L"M4-02 + AUD-05: perPictureOnly de-judder phase picture runs isolated on scratch");
		const auto yOutPhase = DownloadUnorm16(wc.gpu, outPhase.planes[0].texture, 1);
		double maxPhaseErrCodes = 0.0;
		double meanPhaseShiftStrip = 0.0;
		double meanPeakShiftStrip = 0.0;
		for (int py = 16; py < 48; ++py)
		{
			for (int px = 16; px < 56; ++px)
			{
				const size_t idx = static_cast<size_t>(py * w + px);
				const double gotCode = static_cast<double>(yOutPhase[idx]) / 64.0;
				const double expCode = static_cast<double>(yPhaseInterp[idx]) / 64.0;
				maxPhaseErrCodes = (std::max)(maxPhaseErrCodes, std::fabs(gotCode - expCode));
				if (px >= 48 && px < 56)
				{
					meanPhaseShiftStrip += gotCode;
					meanPeakShiftStrip += static_cast<double>(yPeak1[idx]) / 64.0;
				}
			}
		}
		meanPhaseShiftStrip /= (32.0 * 8.0);
		meanPeakShiftStrip /= (32.0 * 8.0);
		Assert::IsTrue(maxPhaseErrCodes <= 2.0 && (meanPhaseShiftStrip - meanPeakShiftStrip) > 200.0,
			L"M4-02 + AUD-05: perPictureOnly must preserve synthesized phase luma (~640 at shifted strip), never stale codeRing[1] (~280)");

		// Frame 2: forward-only vfPrev.fwd with trust=0.95 and SAD=250.0 MUST repair BOTH static background AND shifted object at x in [32..64)!
		TdHostConnection::Frame f2 = f1;
		f2.seq = 2u;
		conn.OnFrame(f2);
		conn.ArmRenderContext(wc.gpu, wc.dispatch, frame2, &vecEng, 24.0, false, nullptr);
		pl_frame out2{};
		Assert::IsTrue(conn.ApplyEntrancePicturePass(wc.gpu, wc.dispatch, frame2, out2, 2u, 1.0, 1.0, 0, false, false, nullptr));
		const auto yOut2 = DownloadUnorm16(wc.gpu, out2.planes[0].texture, 1);

		int changedBgPx = 0, changedShiftedObjPx = 0;
		for (int py = 20; py < 44; ++py)
		{
			for (int px = 4; px < 14; ++px)
				if (yOut2[static_cast<size_t>(py * w + px)] != yValley2[static_cast<size_t>(py * w + px)])
					++changedBgPx;
			for (int px = 36; px < 60; ++px) // Object at frame 2 (cx=2..3, landed from frame 1 cx=1..2 via +16 px fwd!)
				if (yOut2[static_cast<size_t>(py * w + px)] != yValley2[static_cast<size_t>(py * w + px)])
					++changedShiftedObjPx;
		}
		const std::string st2 = conn.StatusLine();
		std::wstring st2w(st2.begin(), st2.end());
		std::wstring m401Diag = L"M4-01: bg=" + std::to_wstring(changedBgPx) +
			L" obj=" + std::to_wstring(changedShiftedObjPx) + L" status=" + st2w;
		Assert::IsTrue(changedBgPx > 20, m401Diag.c_str());
		Assert::IsTrue(changedShiftedObjPx > 20,
			L"M4-01: Forward-only vfPrev.fwd landing search must reconstruct backward vector at frame-2 object position");

		// Negative control on M4-01: zero-trust VerifiedField (trust = 0.01) on same frame 2 must suppress temporal blend!
		vecEng.fields[2u].fwd = tZeroTrust.tex;
		pl_frame out2Untrusted{};
		Assert::IsTrue(conn.ApplyEntrancePicturePass(wc.gpu, wc.dispatch, frame2, out2Untrusted, 2u, 1.0, 1.0, 1, false, false, nullptr));
		const auto yOut2Untrusted = DownloadUnorm16(wc.gpu, out2Untrusted.planes[0].texture, 1);
		int changedUntrusted = 0;
		for (int py = 20; py < 44; ++py)
			for (int px = 36; px < 60; ++px)
				if (yOut2Untrusted[static_cast<size_t>(py * w + px)] != yValley2[static_cast<size_t>(py * w + px)])
					++changedUntrusted;
		Assert::AreEqual(0, changedUntrusted, L"Negative control: Untrusted VerifiedField (f.z <= 0.05) must apply 0 delta");

		// M4-05 GPU live check: 2.39:1 letterbox crop (active height 40 inside 64, cropOriginY = 12) with faceWanted=true
		// and empty active face mask MUST repair the bottom 34% of active picture (y in [38..50)) instead of fail-closed faceMask=1!
		// Seed sharp peak at seq=3 (tY1) and evaluate degraded letterboxed valley at seq=4 (tY2) so prev != cur!
		vecEng.fields[2u].fwd = tFwdOnly.tex;
		recDemand.faceWanted = true;
		prods.face[3u] = TdHostTestSupport::FaceBytes(w, 40, {});
		prods.face[4u] = TdHostTestSupport::FaceBytes(w, 40, {}); // Active-crop FaceMask (6 x 3 = 18 cells < 6 x 4 = 24 full-frame cells!)
		QualityPattern::Record rPeak3 = TdHostTestSupport::P15Record(3u, QualityPattern::FrameRole::Peak, true);
		rPeak3.SetBitDepthForensics(1.0f, 0u);
		QualityPattern::Record rVal4 = TdHostTestSupport::P15Record(4u, QualityPattern::FrameRole::NonReference, true);
		rVal4.SetBitDepthForensics(14.0f, 0u);
		prods.p15[3u] = rPeak3;
		prods.p15[4u] = rVal4;
		VpMotion::VerifiedField vf4 = vf2;
		vf4.pairFrom = 3u;
		vf4.pairTo = 4u;
		vecEng.fields[4u] = vf4;

		const pl_frame frame3PeakCrop = MakeYuv420Frame10Bit(tY1.tex, tUv.tex, 0.0f, 12.0f, float(w), 52.0f);
		const pl_frame frame4Crop = MakeYuv420Frame10Bit(tY2.tex, tUv.tex, 0.0f, 12.0f, float(w), 52.0f);
		TdHostConnection::Frame f3 = f1;
		f3.seq = 3u;
		f3.width = w;
		f3.height = 40;
		f3.sourceWidth = w;
		f3.sourceHeight = h;
		f3.cropOriginX = 0.0f;
		f3.cropOriginY = 12.0f;
		conn.OnFrame(f3);
		conn.ArmRenderContext(wc.gpu, wc.dispatch, frame3PeakCrop, &vecEng, 24.0, false, nullptr);
		pl_frame out3Peak{};
		Assert::IsTrue(conn.ApplyEntrancePicturePass(wc.gpu, wc.dispatch, frame3PeakCrop, out3Peak, 3u, 1.0, 1.0, 0, false, false, nullptr));

		TdHostConnection::Frame f4 = f3;
		f4.seq = 4u;
		conn.OnFrame(f4);
		conn.ArmRenderContext(wc.gpu, wc.dispatch, frame4Crop, &vecEng, 24.0, false, nullptr);
		pl_frame out4{};
		Assert::IsTrue(conn.ApplyEntrancePicturePass(wc.gpu, wc.dispatch, frame4Crop, out4, 4u, 1.0, 1.0, 0, false, false, nullptr));
		const auto yOut4 = DownloadUnorm16(wc.gpu, out4.planes[0].texture, 1);
		int changedBottomActive = 0;
		for (int py = 38; py < 50; ++py) // Bottom 34% of active crop [12..52) (cell row cy=2..3 of full 64-px frame!)
			for (int px = 4; px < 28; ++px)
				if (yOut4[static_cast<size_t>(py * w + px)] != yValley2[static_cast<size_t>(py * w + px)])
					++changedBottomActive;
		Assert::IsTrue(changedBottomActive > 10,
			L"M4-05 Live GPU: Bottom 34% of 2.39:1 letterbox active picture must receive repair, never fail-closed faceMask=1");

		conn.Release(wc.gpu);
		wc.AssertCleanLog("M4_01_M4_02_M4_04_M4_05_LiveHostMotionTrustFwdInversionDeJudderAndLetterboxRepair_GpuWarp");
	}

	BEGIN_TEST_METHOD_ATTRIBUTE(M4_06_07_UncachedParityAndShearHaloNegativeControl_GpuWarp)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(M4_06_07_UncachedParityAndShearHaloNegativeControl_GpuWarp)
	{
		using namespace GroupATdV2AuditFixNs;

		struct CheckedWarpCtx
		{
			std::string capturedLog;
			WarpContext base;
			pl_gpu gpu = nullptr;
			pl_dispatch dispatch = nullptr;

			static void LogCb(void* priv, enum pl_log_level level, const char* msg)
			{
				if (level > PL_LOG_WARN || !priv || !msg)
					return;
				const std::string s(msg);
				if (s.find("Spent ") != std::string::npos &&
				    s.find(" ms ") != std::string::npos &&
				    s.find("(slow!)") != std::string::npos)
					return;
				auto* out = static_cast<std::string*>(priv);
				if (!out->empty())
					out->push_back('\n');
				out->append(s);
			}

			CheckedWarpCtx()
			{
				gpu = base.gpu;
				dispatch = base.dispatch;
				if (base.log != nullptr)
				{
					pl_log_params lp = pl_log_default_params;
					lp.log_level = PL_LOG_WARN;
					lp.log_cb = &LogCb;
					lp.log_priv = &capturedLog;
					pl_log_update(base.log, &lp);
				}
			}

			void AssertReady() const
			{
				Assert::IsNotNull(base.log, L"pl_log_create failed");
				Assert::IsNotNull(gpu, L"gpu is null");
				Assert::IsNotNull(dispatch, L"pl_dispatch_create failed");
			}

			void AssertCleanLog() const
			{
				const std::wstring wmsg(capturedLog.begin(), capturedLog.end());
				Assert::IsTrue(capturedLog.empty(),
					(L"Unexpected libplacebo warning/error: " + wmsg).c_str());
			}
		};

		CheckedWarpCtx wc;
		wc.AssertReady();
		VpSkeleton::PlTexBackend backend(wc.gpu);

		auto maxAbsDiff = [](const TdV2Plane& a, const TdV2Plane& b) -> double {
			double m = 0.0;
			for (size_t i = 0; i < a.v.size(); ++i)
				m = (std::max)(m, std::fabs(a.v[i] - b.v[i]));
			return m;
		};

		// 1. M4-06 Part A & Part B uncached parity (enableBandRingCache = false) + zero-shear halo negative control.
		{
			const int w = 96, h = 64, cellPx = 16;
			const int cw = w / cellPx, ch = h / cellPx;
			const ActiveRect full = ActiveRect::Full(w, h);

			Config cfgRing = MakeRealTime4k60Preset(Mode::On);
			cfgRing.enableNorm16RealTimeBands = false;
			cfgRing.enableCarryForward = false;
			Config cfgUncached = cfgRing;
			cfgUncached.enableBandRingCache = false;

			VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend> arena(backend);
			Assert::IsTrue(arena.Reserve(VpSkeleton::PlanArena(
				TdV2GpuEngine::ArenaRequestsForConfig(wc.gpu, w, h, cfgRing), VpSkeleton::Tier::T2)));

			// Part A: projective keystone uncached baseline matches ring fallback exactly.
			{
				const TdV2Plane master = RenderTexturedMaster(w, h, 0.0, 0.0);
				const auto fM = PlaneToFloats(master);
				OwnedTex tCur(wc.gpu), tRefA(wc.gpu), tRefB(wc.gpu), tOutRing(wc.gpu), tOutUnc(wc.gpu);
				tCur.tex = CreateFloatTex(wc.gpu, w, h, 1, false, fM.data());
				tRefA.tex = CreateFloatTex(wc.gpu, w, h, 1, false, fM.data());
				tRefB.tex = CreateFloatTex(wc.gpu, w, h, 1, false, fM.data());
				tOutRing.tex = CreateFloatTex(wc.gpu, w, h, 1, true, nullptr);
				tOutUnc.tex = CreateFloatTex(wc.gpu, w, h, 1, true, nullptr);

				const CellMotionField camMv = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Camera);
				Homography3x3 hKeystone{};
				hKeystone.valid = true;
				hKeystone.h[0] = 1.0; hKeystone.h[4] = 1.0; hKeystone.h[6] = 0.002; hKeystone.h[8] = 1.0;

				TdV2GpuEngine engRing(cfgRing), engUnc(cfgUncached);
				ScopedGpuRelease<TdV2GpuEngine> gRing{ &engRing, wc.gpu }, gUnc{ &engUnc, wc.gpu };
				arena.BeginFrame();
				Assert::IsTrue(engRing.PrecomputeBandRingFrame(wc.gpu, wc.dispatch, 10u, tRefA.tex, full, 10, &arena));
				Assert::IsTrue(engRing.PrecomputeBandRingFrame(wc.gpu, wc.dispatch, 12u, tRefB.tex, full, 10, &arena));

				GpuFrameInput gi{};
				gi.seq = 11u; gi.w = w; gi.h = h; gi.activeRect = full;
				gi.receivedYTex = tCur.tex; gi.cleanYTex = tCur.tex;
				gi.hasCleanSplit = true; gi.hasStepPrior = true; gi.estimatedStepDelta = 12.0;
				gi.prevPeak.cleanTex = tRefA.tex; gi.prevPeak.cleanSeq = 10u; gi.prevPeak.motion = &camMv; gi.prevPeak.cameraHomography = hKeystone;
				gi.nextPeak.cleanTex = tRefB.tex; gi.nextPeak.cleanSeq = 12u; gi.nextPeak.motion = &camMv; gi.nextPeak.cameraHomography = hKeystone;

				GpuFrameOutput goRing{}, goUnc{};
				goRing.outputYTex = tOutRing.tex;
				goUnc.outputYTex = tOutUnc.tex;
				arena.BeginFrame();
				Assert::IsTrue(engRing.ProcessFrameGpu(wc.gpu, wc.dispatch, gi, goRing, &arena) && goRing.succeeded);
				arena.BeginFrame();
				Assert::IsTrue(engUnc.ProcessFrameGpu(wc.gpu, wc.dispatch, gi, goUnc, &arena) && goUnc.succeeded);
				Assert::AreEqual(uint64_t(0u), goUnc.bandRingServedRefs, L"cfgUncached must never serve from bandRing_");

				TdV2Plane pRing, pUnc;
				Assert::IsTrue(TdV2::Gpu::Detail::DownloadPlaneR32F(wc.gpu, tOutRing.tex, w, h, pRing));
				Assert::IsTrue(TdV2::Gpu::Detail::DownloadPlaneR32F(wc.gpu, tOutUnc.tex, w, h, pUnc));
				Assert::AreEqual(0.0, maxAbsDiff(pRing, pUnc), 1e-6,
					L"M4-06 Part A: projective keystone fallback must match cfgUncached bit-for-bit");
			}

			// Part B: uncached background parity (<= 1e-3) + zero-shear negative control bleeding > 10.0 codes into adjacent background.
			{
				const int bw = 160, bh = 64;
				const int bcw = bw / cellPx, bch = bh / cellPx;
				const ActiveRect bFull = ActiveRect::Full(bw, bh);

				VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend> arenaB(backend);
				Assert::IsTrue(arenaB.Reserve(VpSkeleton::PlanArena(
					TdV2GpuEngine::ArenaRequestsForConfig(wc.gpu, bw, bh, cfgRing), VpSkeleton::Tier::T2)));

				auto makeScene = [&](int fgX0) -> TdV2Plane {
					TdV2Plane p(bw, bh, 200.0);
					for (int y = 0; y < bh; ++y)
						for (int x = 0; x < bw; ++x)
							p.at(x, y) = 200.0 + 18.0 * std::sin(2.0 * kPi * x / 5.0) * std::cos(2.0 * kPi * y / 6.0);
					for (int y = 16; y < 48; ++y)
						for (int x = fgX0; x < fgX0 + 32; ++x)
							if (x >= 0 && x < bw)
								p.at(x, y) = 860.0;
					return p;
				};

				// Place foreground at cx in [5..6] (fgX0 = 80, prev = 72, next = 88) so rigid background cx = 0's
				// 5x5 L-band pool (cx <= 2, x <= 47) clears the half-res L-band kernel (16 px) strictly (47 + 17 < 72).
				const TdV2Plane curTrue = makeScene(80);
				const TdV2Plane prevRef = makeScene(72);
				const TdV2Plane nextRef = makeScene(88);
				TdV2Plane curNoisy = curTrue;
				std::mt19937 rng(406u);
				std::normal_distribution<double> nz(0.0, 4.0);
				for (int y = 0; y < bh; ++y)
					for (int x = 0; x < 16; ++x)
						curNoisy.at(x, y) += nz(rng);

				std::vector<float> mvAtlas(static_cast<size_t>(3 * bcw * bch * 4), 0.0f);
				std::vector<float> mvZeroShear(static_cast<size_t>(3 * bcw * bch * 4), 0.0f);
				std::vector<float> mmAtlas(static_cast<size_t>(3 * bcw * bch * 4), 0.0f);
				for (int slot = 0; slot < 3; ++slot)
				{
					const float fgVx = (slot == 1) ? 8.0f : -8.0f;
					for (int cy = 0; cy < bch; ++cy)
					{
						for (int cx = 0; cx < bcw; ++cx)
						{
							const bool isFg = (cx >= 5 && cx <= 6 && cy >= 1 && cy <= 2);
							const float vx = isFg ? fgVx : 0.0f;
							const size_t idx = (static_cast<size_t>(cy) * static_cast<size_t>(3 * bcw) + static_cast<size_t>(slot * bcw + cx)) * 4u;
							mvAtlas[idx + 0] = vx;
							mvAtlas[idx + 2] = vx;
							mmAtlas[idx + 0] = static_cast<float>(RegionMotionClass::Camera);
							mmAtlas[idx + 1] = 1.0f;
							mmAtlas[idx + 2] = 1.0f;
						}
					}
				}

				const auto fCur = PlaneToFloats(curNoisy), fPrev = PlaneToFloats(prevRef), fNext = PlaneToFloats(nextRef);
				OwnedTex tCur(wc.gpu), tPrev(wc.gpu), tNext(wc.gpu), tMv(wc.gpu), tMvZero(wc.gpu), tMm(wc.gpu);
				OwnedTex tOutRing(wc.gpu), tOutUnc(wc.gpu), tOutZeroShear(wc.gpu);
				tCur.tex = CreateFloatTex(wc.gpu, bw, bh, 1, false, fCur.data());
				tPrev.tex = CreateFloatTex(wc.gpu, bw, bh, 1, false, fPrev.data());
				tNext.tex = CreateFloatTex(wc.gpu, bw, bh, 1, false, fNext.data());
				tMv.tex = CreateFloatTex(wc.gpu, 3 * bcw, bch, 4, false, mvAtlas.data());
				tMvZero.tex = CreateFloatTex(wc.gpu, 3 * bcw, bch, 4, false, mvZeroShear.data());
				tMm.tex = CreateFloatTex(wc.gpu, 3 * bcw, bch, 4, false, mmAtlas.data());
				tOutRing.tex = CreateFloatTex(wc.gpu, bw, bh, 1, true, nullptr);
				tOutUnc.tex = CreateFloatTex(wc.gpu, bw, bh, 1, true, nullptr);
				tOutZeroShear.tex = CreateFloatTex(wc.gpu, bw, bh, 1, true, nullptr);

				// Disable frame-global EB shrinkage so gating out the 4 shear foreground cells in engRing
				// does not perturb the frame-level tau^2 denominator on the unaffected rigid background cx = 0.
				Config cfgNoEvRing = cfgRing;
				cfgNoEvRing.enableEvidenceMotionGate = false;
				cfgNoEvRing.enableEmpiricalBayesShrinkage = false;
				// Use A1_ThreeCorneredHat and pixelBoundKappa = 3.0 on ALL engines so the Delta = 16.0
				// A2 prior cap does not suppress bleed independently of the shear gate.
				cfgNoEvRing.estimator = VarianceEstimator::A1_ThreeCorneredHat;
				cfgNoEvRing.pixelBoundKappa = 3.0;
				Config cfgNoEvUnc = cfgUncached;
				cfgNoEvUnc.enableEvidenceMotionGate = false;
				cfgNoEvUnc.enableEmpiricalBayesShrinkage = false;
				cfgNoEvUnc.estimator = VarianceEstimator::A1_ThreeCorneredHat;
				cfgNoEvUnc.pixelBoundKappa = 3.0;

				TdV2GpuEngine engRing(cfgNoEvRing), engUnc(cfgNoEvUnc), engZero(cfgNoEvRing);
				ScopedGpuRelease<TdV2GpuEngine> gRing{ &engRing, wc.gpu }, gUnc{ &engUnc, wc.gpu }, gZero{ &engZero, wc.gpu };
				arenaB.BeginFrame();
				Assert::IsTrue(engRing.PrecomputeBandRingFrame(wc.gpu, wc.dispatch, 20u, tPrev.tex, bFull, 10, &arenaB));
				Assert::IsTrue(engRing.PrecomputeBandRingFrame(wc.gpu, wc.dispatch, 22u, tNext.tex, bFull, 10, &arenaB));
				arenaB.BeginFrame();
				Assert::IsTrue(engZero.PrecomputeBandRingFrame(wc.gpu, wc.dispatch, 20u, tPrev.tex, bFull, 10, &arenaB));
				Assert::IsTrue(engZero.PrecomputeBandRingFrame(wc.gpu, wc.dispatch, 22u, tNext.tex, bFull, 10, &arenaB));

				GpuFrameInput gi{};
				gi.seq = 21u; gi.w = bw; gi.h = bh; gi.activeRect = bFull;
				gi.receivedYTex = tCur.tex; gi.cleanYTex = tCur.tex;
				gi.hasCleanSplit = true; gi.hasStepPrior = true; gi.estimatedStepDelta = 16.0;
				gi.prevPeak.cleanTex = tPrev.tex; gi.prevPeak.cleanSeq = 20u;
				gi.nextPeak.cleanTex = tNext.tex; gi.nextPeak.cleanSeq = 22u;
				gi.motionVecTex = tMv.tex; gi.motionMetaTex = tMm.tex;

				GpuFrameOutput goRing{}, goUnc{}, goZero{};
				goRing.outputYTex = tOutRing.tex;
				goUnc.outputYTex = tOutUnc.tex;
				goZero.outputYTex = tOutZeroShear.tex;

				arenaB.BeginFrame();
				Assert::IsTrue(engRing.ProcessFrameGpu(wc.gpu, wc.dispatch, gi, goRing, &arenaB) && goRing.succeeded);
				arenaB.BeginFrame();
				Assert::IsTrue(engUnc.ProcessFrameGpu(wc.gpu, wc.dispatch, gi, goUnc, &arenaB) && goUnc.succeeded);
				Assert::AreEqual(uint64_t(0u), goUnc.bandRingServedRefs, L"cfgUncached Part B must have bandRingServedRefs == 0");

				GpuFrameInput giZero = gi;
				giZero.motionVecTex = tMvZero.tex;
				arenaB.BeginFrame();
				Assert::IsTrue(engZero.ProcessFrameGpu(wc.gpu, wc.dispatch, giZero, goZero, &arenaB) && goZero.succeeded);

				TdV2Plane pRing, pUnc, pZero;
				Assert::IsTrue(TdV2::Gpu::Detail::DownloadPlaneR32F(wc.gpu, tOutRing.tex, bw, bh, pRing));
				Assert::IsTrue(TdV2::Gpu::Detail::DownloadPlaneR32F(wc.gpu, tOutUnc.tex, bw, bh, pUnc));
				Assert::IsTrue(TdV2::Gpu::Detail::DownloadPlaneR32F(wc.gpu, tOutZeroShear.tex, bw, bh, pZero));

				double maxBgDiff = 0.0;
				for (int y = 8; y < bh - 8; ++y)
					for (int x = 0; x < 16; ++x)
						maxBgDiff = (std::max)(maxBgDiff, std::fabs(pRing.at(x, y) - pUnc.at(x, y)));
				Assert::IsTrue(maxBgDiff <= 1e-3,
					L"M4-06 Part B: warm bandRing_ rigid background must match cfgUncached within <= 1e-3");

				double maxZeroShearBleed = 0.0;
				for (int y = 20; y < 44; ++y)
					for (int x = 74; x <= 79; ++x)
						maxZeroShearBleed = (std::max)(maxZeroShearBleed, std::fabs(pZero.at(x, y) - curNoisy.at(x, y)));
				Assert::IsTrue(maxZeroShearBleed > 10.0,
					L"M4-06 negative control: zero-shear MV atlas on 860.0 foreground block must bleed > 10.0 codes into x in [74..79]");
			}
		}

		// 2. M4-07 half-pel bilinear scene: explicit CPU==GPU parity (<= 2e-3) and dispatchCount > 0.
		{
			const int w = 64, h = 64, cellPx = 16;
			const int cw = w / cellPx, ch = h / cellPx;
			const ActiveRect full = ActiveRect::Full(w, h);

			auto renderHalfPelMaster = [&](double shiftX, double shiftY) -> TdV2Plane {
				TdV2Plane p(w, h, 0.0);
				for (int y = 0; y < h; ++y)
				{
					for (int x = 0; x < w; ++x)
					{
						const double sx = static_cast<double>(x) - shiftX;
						const double sy = static_cast<double>(y) - shiftY;
						const double v = 512.0
							+ 45.0 * std::sin(2.0 * kPi * sx / 7.2) * std::cos(2.0 * kPi * sy / 7.8)
							+ 12.0 * std::cos(2.0 * kPi * (sx / 4.2 - sy / 4.6));
						p.at(x, y) = (std::max)(64.0, (std::min)(940.0, v));
					}
				}
				return p;
			};

			const TdV2Plane curTrue = renderHalfPelMaster(0.0, 0.0);
			const TdV2Plane refPrevCrisp = renderHalfPelMaster(0.5, 0.5);
			const TdV2Plane refNextCrisp = renderHalfPelMaster(-0.5, -0.5);
			std::mt19937 rng(407u);
			std::normal_distribution<double> qn(0.0, 6.5);
			TdV2Plane curValley = curTrue;
			for (size_t i = 0; i < curValley.v.size(); ++i)
				curValley.v[i] += qn(rng);

			const CellMotionField mvPrev = CellMotionField::Uniform(cw, ch, 0.5, 0.5, 0.5, 0.5, RegionMotionClass::Camera);
			const CellMotionField mvNext = CellMotionField::Uniform(cw, ch, -0.5, -0.5, -0.5, -0.5, RegionMotionClass::Camera);

			Config cfg = MakeRealTime4k60Preset(Mode::On);
			cfg.enableBandRingCache = false;
			cfg.enableNorm16RealTimeBands = false;
			cfg.enableBilinearHardwareWarp = true;
			cfg.enableAsymmetricBlindC = true;
			cfg.enableRegionTailoring = true;
			cfg.bokehMatchDelta = 0.35;
			cfg.enableCarryForward = false;

			TdV2ReferenceEngine cpuEng(cfg);
			FrameProcessInput ciCrisp{};
			ciCrisp.seq = 1u;
			ciCrisp.receivedY = curValley;
			ciCrisp.cleanY = curValley;
			ciCrisp.hasCleanSplit = true;
			ciCrisp.hasStepPrior = true;
			ciCrisp.estimatedStepDelta = 22.0;
			ciCrisp.prevPeak = { &refPrevCrisp, &mvPrev, false };
			ciCrisp.nextPeak = { &refNextCrisp, &mvNext, false };
			const FrameProcessResult cpuCrispRes = cpuEng.ProcessFrame(ciCrisp);

			VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend> arena(backend);
			Assert::IsTrue(arena.Reserve(VpSkeleton::PlanArena(
				TdV2GpuEngine::ArenaRequestsForConfig(wc.gpu, w, h, cfg), VpSkeleton::Tier::T2)));
			TdV2GpuEngine gpuEng(cfg);
			ScopedGpuRelease<TdV2GpuEngine> gpuEngGuard{ &gpuEng, wc.gpu };
			const auto fCur = PlaneToFloats(curValley), fP = PlaneToFloats(refPrevCrisp), fN = PlaneToFloats(refNextCrisp);
			OwnedTex tCur(wc.gpu), tP(wc.gpu), tN(wc.gpu), tOut(wc.gpu);
			tCur.tex = CreateFloatTex(wc.gpu, w, h, 1, false, fCur.data());
			tP.tex = CreateFloatTex(wc.gpu, w, h, 1, false, fP.data());
			tN.tex = CreateFloatTex(wc.gpu, w, h, 1, false, fN.data());
			tOut.tex = CreateFloatTex(wc.gpu, w, h, 1, true, nullptr);

			GpuFrameInput gi{};
			gi.seq = 1u; gi.w = w; gi.h = h; gi.activeRect = full;
			gi.receivedYTex = tCur.tex; gi.cleanYTex = tCur.tex;
			gi.hasCleanSplit = true; gi.hasStepPrior = true; gi.estimatedStepDelta = 22.0;
			gi.prevPeak.cleanTex = tP.tex; gi.prevPeak.motion = &mvPrev;
			gi.nextPeak.cleanTex = tN.tex; gi.nextPeak.motion = &mvNext;
			GpuFrameOutput go{};
			go.outputYTex = tOut.tex;
			arena.BeginFrame();
			Assert::IsTrue(gpuEng.ProcessFrameGpu(wc.gpu, wc.dispatch, gi, go, &arena) && go.succeeded);
			Assert::IsTrue(go.dispatchCount > 0, L"M4-07 GPU: dispatchCount must be > 0");
			TdV2Plane gpuOut;
			Assert::IsTrue(TdV2::Gpu::Detail::DownloadPlaneR32F(wc.gpu, tOut.tex, w, h, gpuOut));
			Assert::IsTrue(maxAbsDiff(cpuCrispRes.outputY, gpuOut) <= 2e-3,
				L"M4-07: CPU==GPU parity on ciCrisp half-pel bilinear scene must stay <= 2e-3");
		}

		wc.AssertCleanLog();
	}
};
} // namespace Tests
