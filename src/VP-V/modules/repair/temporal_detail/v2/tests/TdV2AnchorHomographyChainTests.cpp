// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// TD-ANCHOR-H (TD lead 2026-11-28, fix-not-defer): the Pass 3C single-resample anchor homography H_{cur->anchor}.
// Intent: at re-anchor the homography is valid only when a chain of P7 step homographies (stepCameraHomography) exists;
// otherwise it is invalid, so the anchor's camera cells fall back to the vectors and dpbHomographyUsed stays false. With
// step homographies supplied the chain stays composed across frames (H_{cur->anchor} = H_{prev->anchor} * H_{cur->prev});
// a frame without a step breaks the chain until the next re-anchor (a stale H is never used).
// Defect closed: the re-anchor set H = Identity(valid) unconditionally and a missing step left H stale, so without any P7
// producer the camera cells of the anchor were warped by the identity (vectors ignored) and dpbHomographyUsed was true.
// Also: the adapters StepHomographyFromCamera / ForwardStepHomographyFromCamera (TdV2CameraStep.h) from the shared camera product.
//
// Scene: a texture moving right by kShiftPx per frame (master_t(x, y) = f(x - kShiftPx t, y)), camera-class cells, the
// confirmed peak at t = 0 as the anchor (DPB bank v2 + anchored carry on), valleys t >= 1 with the exact composed vector
// field to the anchor (vx = -kShiftPx t) and a measured step prior, no other reference. Step homographies, when supplied,
// are exact: H_{t->t-1} = translation(-kShiftPx, 0).
// Audit fixes (2026-11-29_td-opt-opus-audit.md, brief I): HIGH-1 a P4 flash frame breaks the chain on all three engine paths
// (CPU, GPU CPU-input ProcessFrame, GPU zero-copy ProcessFrameGpu); MEDIUM-1 the vectors fallback engages the visible, counted
// stand-in AnchorHomographyChainAbsent; LOW-2 the step adapter's inverse agrees with the shared CameraModel::Invert.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <libplacebo/d3d11.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/log.h>

#include <VP-V/core/GpuAllocator.h>
#include <VP-V/core/ScratchArena.h>
#include <VP-V/modules/control/skeleton/PlTexBackend.h>
#include <VP-V/modules/motion/estimation/global_model/GlobalModelGeometry.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2CameraStep.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Gpu.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ReferenceEngine.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2StandIns.h>

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
namespace TdV2AnchorHomographyChainNs
{
	using namespace TdV2;
	using namespace TdV2::Gpu;

	constexpr double kPi = 3.14159265358979323846;
	constexpr int kW = 96;
	constexpr int kH = 64;
	constexpr int kCellPx = 16;
	constexpr int kCw = kW / kCellPx;
	constexpr int kCh = kH / kCellPx;
	constexpr double kShiftPx = 2.0;          // integer shift: the bilinear warp samples exactly
	constexpr double kLumaParityTol = 1e-3;   // the TD v2 luma CPU/GPU parity contract (TdV2GpuWarpTests)
	constexpr double kHomographyTol = 1e-9;

	static std::wstring Msg(const char* fmt, ...)
	{
		char buf[1024];
		va_list ap;
		va_start(ap, fmt);
		std::vsnprintf(buf, sizeof(buf), fmt, ap);
		va_end(ap);
		const std::string s(buf);
		return std::wstring(s.begin(), s.end());
	}

	static double MaxAbsDiff(const TdV2Plane& a, const TdV2Plane& b)
	{
		if (a.w != b.w || a.h != b.h || a.Empty())
			return std::numeric_limits<double>::infinity();
		double m = 0.0;
		for (size_t i = 0; i < a.v.size(); ++i)
		{
			const double d = a.v[i] - b.v[i];
			if (!std::isfinite(d))
				return std::numeric_limits<double>::infinity();
			m = (std::max)(m, std::fabs(d));
		}
		return m;
	}

	static bool BitIdentical(const TdV2Plane& a, const TdV2Plane& b)
	{
		return a.w == b.w && a.h == b.h && a.v == b.v;
	}

	// Smooth texture with mid and fine detail, 10-bit codes.
	static double Texture(double x, double y)
	{
		return 512.0 + 120.0 * std::sin(2.0 * kPi * x / 23.0) * std::cos(2.0 * kPi * y / 17.0) +
		       60.0 * std::sin(2.0 * kPi * (x + y) / 11.0) + 25.0 * std::cos(2.0 * kPi * (x - 2.0 * y) / 7.0);
	}

	static TdV2Plane Master(int t)
	{
		TdV2Plane p(kW, kH, 0.0);
		for (int y = 0; y < kH; ++y)
			for (int x = 0; x < kW; ++x)
				p.at(x, y) = Texture(static_cast<double>(x) - kShiftPx * t, static_cast<double>(y));
		return p;
	}

	// Deterministic coding-like error (uniform +-amp, LCG) on top of the master.
	static TdV2Plane Received(int t, double amp)
	{
		TdV2Plane p = Master(t);
		uint32_t s = 2654435761u * static_cast<uint32_t>(t + 17);
		for (double& v : p.v)
		{
			s = s * 1664525u + 1013904223u;
			const double u = (static_cast<double>(s >> 8) / 16777216.0) * 2.0 - 1.0;
			v = std::round(v + amp * u);
		}
		return p;
	}

	static Config AnchorConfig(bool homographyTracking)
	{
		Config cfg = MakePreset(Preset::Reference, Mode::On);
		cfg.enableLongAnchor = false;
		cfg.enableAnchoredCarry = true;
		cfg.enableDpbDetailBankV2 = true;
		cfg.enableDpbHomographyTracking = homographyTracking;
		cfg.pixelBoundKappa = 2.0;
		return cfg;
	}

	static Homography3x3 StepHomography()
	{
		const double m[9] = { 1.0, 0.0, -kShiftPx, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0 };
		return Homography3x3::FromRowMajor9(m, true);
	}

	struct Sequence
	{
		std::vector<TdV2Plane> recv;
		std::vector<CellMotionField> toAnchor;
	};

	static Sequence BuildSequence(int frames)
	{
		Sequence s;
		s.recv.resize(static_cast<size_t>(frames));
		s.toAnchor.resize(static_cast<size_t>(frames));
		for (int t = 0; t < frames; ++t)
		{
			s.recv[static_cast<size_t>(t)] = (t == 0) ? Received(0, 0.5) : Received(t, 6.0);
			const double v = -kShiftPx * static_cast<double>(t);
			s.toAnchor[static_cast<size_t>(t)] = CellMotionField::Uniform(kCw, kCh, v, 0.0, v, 0.0, RegionMotionClass::Camera);
		}
		return s;
	}

	// Frame t of the sequence: t == 0 (and every t in `peaks`) is a confirmed peak; the valleys carry the composed field to
	// the anchor and a measured step prior; `withStep` attaches the exact P7 step homography H_{t->t-1}.
	static FrameProcessInput FrameInput(const Sequence& s, int t, bool isPeak, bool withStep, int anchorT)
	{
		FrameProcessInput in;
		in.seq = static_cast<uint64_t>(t);
		in.receivedY = s.recv[static_cast<size_t>(t)];
		in.isConfirmedPeak = isPeak;
		if (t > anchorT)
		{
			in.hasAnchorComposedMotion = true;
			const double v = -kShiftPx * static_cast<double>(t - anchorT);
			in.anchorComposedMotion = CellMotionField::Uniform(kCw, kCh, v, 0.0, v, 0.0, RegionMotionClass::Camera);
			in.anchorFrameSpan = t - anchorT;
			in.hasStepPrior = true;
			in.estimatedStepDelta = 12.0;
			in.zeroCoeffFraction = 0.5;
		}
		if (withStep)
			in.stepCameraHomography = StepHomography();
		return in;
	}

	static bool IsTranslationX(const Homography3x3& hm, double tx)
	{
		const double want[9] = { 1.0, 0.0, tx, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0 };
		if (!hm.valid)
			return false;
		for (int i = 0; i < 9; ++i)
			if (!(std::fabs(hm.h[i] - want[i]) <= kHomographyTol))
				return false;
		return true;
	}

	struct WarpCtx
	{
		pl_log log = nullptr;
		pl_d3d11 d3d11 = nullptr;
		pl_gpu gpu = nullptr;
		pl_dispatch dispatch = nullptr;

		WarpCtx()
		{
			pl_log_params lp = pl_log_default_params;
			lp.log_level = PL_LOG_ERR;
			log = pl_log_create(PL_API_VER, &lp);
			Assert::IsNotNull(log, L"pl_log_create failed");
			pl_d3d11_params dp = pl_d3d11_default_params;
			dp.force_software = true;
			dp.allow_software = true;
			d3d11 = pl_d3d11_create(log, &dp);
			Assert::IsNotNull(d3d11, L"pl_d3d11_create (WARP) failed");
			gpu = d3d11->gpu;
			Assert::IsNotNull(gpu, L"WARP pl_gpu is null");
			dispatch = pl_dispatch_create(log, gpu);
			Assert::IsNotNull(dispatch, L"pl_dispatch_create failed");
		}

		~WarpCtx()
		{
			if (dispatch != nullptr)
				pl_dispatch_destroy(&dispatch);
			if (d3d11 != nullptr)
				pl_d3d11_destroy(&d3d11);
			if (log != nullptr)
				pl_log_destroy(&log);
		}

		WarpCtx(const WarpCtx&) = delete;
		WarpCtx& operator=(const WarpCtx&) = delete;
	};

	struct LumaGpuGuard
	{
		pl_gpu gpu = nullptr;
		TdV2GpuEngine engine;
		LumaGpuGuard(pl_gpu g, const Config& cfg) : gpu(g), engine(cfg) {}
		~LumaGpuGuard() { engine.Release(gpu); }
		LumaGpuGuard(const LumaGpuGuard&) = delete;
		LumaGpuGuard& operator=(const LumaGpuGuard&) = delete;
	};

	struct ArenaGuard
	{
		VpSkeleton::PlTexBackend backend;
		VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend> arena;
		explicit ArenaGuard(pl_gpu g) : backend(g), arena(backend) {}
		~ArenaGuard() { arena.Release(); }
		ArenaGuard(const ArenaGuard&) = delete;
		ArenaGuard& operator=(const ArenaGuard&) = delete;
	};

	struct TexGuard
	{
		pl_gpu gpu = nullptr;
		pl_tex tex = nullptr;
		TexGuard(pl_gpu g, pl_tex t) : gpu(g), tex(t) {}
		~TexGuard() { if (tex != nullptr && gpu != nullptr) pl_tex_destroy(gpu, &tex); }
		TexGuard(const TexGuard&) = delete;
		TexGuard& operator=(const TexGuard&) = delete;
	};

	static pl_tex MakeR32Tex(pl_gpu gpu, const TdV2Plane& p, bool storable)
	{
		pl_tex_params tp{};
		tp.w = p.w;
		tp.h = p.h;
		tp.format = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::R32F);
		tp.sampleable = true;
		tp.storable = storable;
		tp.host_writable = true;
		tp.host_readable = true;
		pl_tex t = pl_tex_create(gpu, &tp);
		Assert::IsNotNull(t, L"R32F texture create failed");
		std::vector<float> buf(p.v.size());
		for (size_t i = 0; i < p.v.size(); ++i)
			buf[i] = static_cast<float>(p.v[i]);
		pl_tex_transfer_params x{};
		x.tex = t;
		x.ptr = buf.data();
		Assert::IsTrue(pl_tex_upload(gpu, &x), L"R32F texture upload failed");
		return t;
	}

	static TdV2Plane ReadR32Tex(pl_gpu gpu, pl_tex t)
	{
		TdV2Plane p(t->params.w, t->params.h, 0.0);
		std::vector<float> buf(p.v.size(), 0.0f);
		pl_tex_transfer_params x{};
		x.tex = t;
		x.ptr = buf.data();
		Assert::IsTrue(pl_tex_download(gpu, &x), L"R32F texture download failed");
		for (size_t i = 0; i < p.v.size(); ++i)
			p.v[i] = static_cast<double>(buf[i]);
		return p;
	}

	// Flash scene: t = 0 anchor (live chain), t = 1 composed, t = kFlashT a P4 flash (with a step), then valid steps again.
	constexpr int kFlashFrames = 5;
	constexpr int kFlashT = 2;

	static FrameProcessInput FlashFrameInput(const Sequence& s, int t)
	{
		FrameProcessInput in = FrameInput(s, t, t == 0, true, 0);
		in.isFlash = (t == kFlashT);
		return in;
	}

	// The anchor's homography after each frame of the flash scene and the anchor's use of it, per engine path.
	struct FlashObservation
	{
		bool hValid = false;
		double hTx = 0.0;
		bool anchoredCarryUsed = false;
		bool dpbHomographyUsed = false;
		bool flashAbstained = false;
		uint64_t absentHits = 0;
		TdV2Plane outputY;
	};

	static void ExpectFlashBreaksTheChain(const char* path, int t, const FlashObservation& o)
	{
		if (t == 1)
		{
			Assert::IsTrue(o.hValid && std::fabs(o.hTx + kShiftPx) <= kHomographyTol && o.dpbHomographyUsed,
				Msg("%s t=1: before the flash the chain must be live (valid=%d tx=%.4f used=%d)", path, o.hValid ? 1 : 0, o.hTx,
					o.dpbHomographyUsed ? 1 : 0).c_str());
			Assert::AreEqual(static_cast<uint64_t>(0), o.absentHits,
				Msg("%s t=1: a valid chain must not engage AnchorHomographyChainAbsent", path).c_str());
		}
		else if (t == kFlashT)
		{
			Assert::IsTrue(o.flashAbstained, Msg("%s t=%d: non-vacuity - the flash must abstain", path, t).c_str());
			Assert::IsFalse(o.hValid,
				Msg("%s t=%d: a flash frame must break the chain (got valid tx=%.4f; a stale H skips the flash step)", path, t, o.hTx).c_str());
		}
		else if (t > kFlashT)
		{
			Assert::IsFalse(o.hValid,
				Msg("%s t=%d: after a flash the chain stays broken until the next re-anchor (got valid tx=%.4f, true chain %.1f)", path, t,
					o.hTx, -kShiftPx * t).c_str());
			Assert::IsTrue(o.anchoredCarryUsed && !o.dpbHomographyUsed,
				Msg("%s t=%d: the anchor must serve on the vectors (anchored=%d used=%d)", path, t, o.anchoredCarryUsed ? 1 : 0,
					o.dpbHomographyUsed ? 1 : 0).c_str());
			Assert::AreEqual(static_cast<uint64_t>(t - kFlashT), o.absentHits,
				Msg("%s t=%d: AnchorHomographyChainAbsent engaged once per anchored frame after the flash", path, t).c_str());
		}
	}

	// Independent 3x3 inverse (adjugate / det, row-major) for the LOW-2 agreement test.
	static bool AdjugateInverse(const double p[9], double out[9])
	{
		const double det = p[0] * (p[4] * p[8] - p[5] * p[7]) - p[1] * (p[3] * p[8] - p[5] * p[6]) + p[2] * (p[3] * p[7] - p[4] * p[6]);
		if (!(std::fabs(det) > 0.0))
			return false;
		const double inv[9] = {
			(p[4] * p[8] - p[5] * p[7]) / det, -(p[1] * p[8] - p[2] * p[7]) / det, (p[1] * p[5] - p[2] * p[4]) / det,
			-(p[3] * p[8] - p[5] * p[6]) / det, (p[0] * p[8] - p[2] * p[6]) / det, -(p[0] * p[5] - p[2] * p[3]) / det,
			(p[3] * p[7] - p[4] * p[6]) / det, -(p[0] * p[7] - p[1] * p[6]) / det, (p[0] * p[4] - p[1] * p[3]) / det
		};
		for (int i = 0; i < 9; ++i)
			out[i] = inv[i];
		return true;
	}

	static void Mul3(const double a[9], const double b[9], double o[9])
	{
		for (int r = 0; r < 3; ++r)
			for (int c = 0; c < 3; ++c)
				o[r * 3 + c] = a[r * 3 + 0] * b[0 * 3 + c] + a[r * 3 + 1] * b[1 * 3 + c] + a[r * 3 + 2] * b[2 * 3 + c];
	}
}

	TEST_CLASS(TdV2AnchorHomographyChainTests)
	{
	public:
		// No P7 producer (no step homography on any frame): the anchor homography is invalid from the re-anchor on, the camera
		// cells of the anchor are warped by the vectors, so homography tracking ON gives the same output as tracking OFF, and
		// dpbHomographyUsed stays false while the anchor serves as a reference.
		TEST_METHOD(AnchorHomographyInvalidWithoutAStepChain)
		{
			using namespace TdV2AnchorHomographyChainNs;
			const int frames = 5;
			const Sequence s = BuildSequence(frames);
			TdV2ReferenceEngine engOn(AnchorConfig(true)), engOff(AnchorConfig(false));
			StandInRegistry regOn, regOff;
			for (int t = 0; t < frames; ++t)
			{
				const FrameProcessInput in = FrameInput(s, t, t == 0, false, 0);
				const FrameProcessResult rOn = engOn.ProcessFrame(in, &regOn);
				const FrameProcessResult rOff = engOff.ProcessFrame(in, &regOff);
				Assert::IsTrue(engOn.HasAnchor(), Msg("t=%d: the confirmed peak must be the anchor", t).c_str());
				Assert::IsFalse(engOn.AnchorHomography().valid,
					Msg("t=%d: without a P7 step chain the anchor homography must be invalid (got valid, h[2]=%.3f)", t,
						engOn.AnchorHomography().h[2]).c_str());
				if (t >= 1)
				{
					Assert::IsTrue(rOn.anchoredCarryUsed && rOff.anchoredCarryUsed,
						Msg("t=%d: non-vacuity - the anchor must serve as the reference", t).c_str());
					Assert::IsFalse(rOn.dpbHomographyUsed, Msg("t=%d: dpbHomographyUsed must stay false without a step chain", t).c_str());
					Assert::IsTrue(BitIdentical(rOn.outputY, rOff.outputY),
						Msg("t=%d: camera cells must fall back to the vectors (max |on - off| %.4f)", t, MaxAbsDiff(rOn.outputY, rOff.outputY)).c_str());
					Assert::IsTrue(MaxAbsDiff(rOn.outputY, in.receivedY) > 0.5,
						Msg("t=%d: non-vacuity - the anchor must repair the valley", t).c_str());
				}
				// MEDIUM-1: the vectors fallback is visible, counted once per frame that uses the anchor without H; with tracking
				// off no H is wanted, so nothing engages.
				Assert::AreEqual(static_cast<uint64_t>(t), regOn.HitCount(StandInKind::AnchorHomographyChainAbsent),
					Msg("t=%d: AnchorHomographyChainAbsent must be engaged once per anchored frame without a chain", t).c_str());
				Assert::AreEqual(static_cast<uint64_t>(0), regOff.HitCount(StandInKind::AnchorHomographyChainAbsent),
					Msg("t=%d: tracking off must not engage AnchorHomographyChainAbsent", t).c_str());
			}
			Assert::IsTrue(regOn.FormatStatusSummary().find("anchor: no P7 step chain - camera cells on vectors") != std::string::npos,
				L"the status line must name the vectors fallback");
		}

		// Step homographies on every frame compose (H_{t->0} = translation(-kShiftPx t)); a frame without a step breaks the
		// chain until the next re-anchor (never a stale H); a re-anchor with a live chain restarts it at Identity.
		TEST_METHOD(AnchorHomographyComposesTheStepChainAndABreakInvalidatesIt)
		{
			using namespace TdV2AnchorHomographyChainNs;
			const int frames = 8;
			const Sequence s = BuildSequence(frames);
			TdV2ReferenceEngine eng(AnchorConfig(true));
			StandInRegistry reg;
			const auto absentHits = [&reg]() { return reg.HitCount(StandInKind::AnchorHomographyChainAbsent); };
			// t = 0: re-anchor with a live chain -> Identity.
			(void)eng.ProcessFrame(FrameInput(s, 0, true, true, 0), &reg);
			Assert::IsTrue(IsTranslationX(eng.AnchorHomography(), 0.0), L"re-anchor with a step chain: Identity");
			// t = 1, 2: composed.
			for (int t = 1; t <= 2; ++t)
			{
				const FrameProcessResult r = eng.ProcessFrame(FrameInput(s, t, false, true, 0), &reg);
				Assert::IsTrue(IsTranslationX(eng.AnchorHomography(), -kShiftPx * t),
					Msg("t=%d: H must be the composed chain translation(%.1f) (valid=%d h[2]=%.4f)", t, -kShiftPx * t,
						eng.AnchorHomography().valid ? 1 : 0, eng.AnchorHomography().h[2]).c_str());
				Assert::IsTrue(r.anchoredCarryUsed && r.dpbHomographyUsed, Msg("t=%d: the anchor must use the composed homography", t).c_str());
				Assert::AreEqual(static_cast<uint64_t>(0), absentHits(), Msg("t=%d: a valid chain must not engage AnchorHomographyChainAbsent", t).c_str());
			}
			// t = 3: no step -> chain broken: invalid, not stale.
			{
				const FrameProcessResult r = eng.ProcessFrame(FrameInput(s, 3, false, false, 0), &reg);
				Assert::IsFalse(eng.AnchorHomography().valid,
					Msg("t=3: a missing step must break the chain (got valid h[2]=%.4f)", eng.AnchorHomography().h[2]).c_str());
				Assert::IsTrue(r.anchoredCarryUsed && !r.dpbHomographyUsed, L"t=3: the anchor must fall back to the vectors");
				Assert::AreEqual(static_cast<uint64_t>(1), absentHits(), L"t=3: the broken chain must engage AnchorHomographyChainAbsent");
			}
			// t = 4: a step again -> still broken until the next re-anchor.
			{
				const FrameProcessResult r = eng.ProcessFrame(FrameInput(s, 4, false, true, 0), &reg);
				Assert::IsFalse(eng.AnchorHomography().valid,
					Msg("t=4: a broken chain must not resume (got valid h[2]=%.4f)", eng.AnchorHomography().h[2]).c_str());
				Assert::IsTrue(r.anchoredCarryUsed && !r.dpbHomographyUsed, L"t=4: the anchor must stay on the vectors");
				Assert::AreEqual(static_cast<uint64_t>(2), absentHits(), L"t=4: AnchorHomographyChainAbsent counted per frame");
			}
			// t = 5: confirmed peak with a live chain -> re-anchor, Identity; t = 6: composed from the new anchor.
			// The peak at t = 5 still uses the old anchor (broken chain, vectors) before it re-anchors: counted once more.
			const FrameProcessResult r5 = eng.ProcessFrame(FrameInput(s, 5, true, true, 0), &reg);
			Assert::IsTrue(r5.anchoredCarryUsed && !r5.dpbHomographyUsed, L"t=5: the old anchor must serve on the vectors");
			const uint64_t hitsAfterReanchor = 3u;
			Assert::AreEqual(hitsAfterReanchor, absentHits(), L"t=5: the old anchor serves on the vectors (counted) before the re-anchor");
			Assert::IsTrue(eng.HasAnchor() && IsTranslationX(eng.AnchorHomography(), 0.0),
				Msg("t=5: the re-anchor restarts the chain at Identity (valid=%d)", eng.AnchorHomography().valid ? 1 : 0).c_str());
			{
				const FrameProcessResult r = eng.ProcessFrame(FrameInput(s, 6, false, true, 5), &reg);
				Assert::IsTrue(IsTranslationX(eng.AnchorHomography(), -kShiftPx),
					Msg("t=6: H composed from the new anchor (valid=%d h[2]=%.4f)", eng.AnchorHomography().valid ? 1 : 0, eng.AnchorHomography().h[2]).c_str());
				Assert::IsTrue(r.anchoredCarryUsed && r.dpbHomographyUsed, L"t=6: the anchor must use the restarted chain");
				Assert::AreEqual(hitsAfterReanchor, absentHits(), L"t=6: the restarted chain must not engage AnchorHomographyChainAbsent");
			}
		}

		// A re-anchor on a frame without a step (e.g. after a cut) leaves H invalid; the chain starts on the next frame with
		// a step (the anchor is then the previous unique frame: H_{t->anchor} = H_{t->t-1}).
		TEST_METHOD(AnchorHomographyChainStartsAfterAReanchorWithoutAStep)
		{
			using namespace TdV2AnchorHomographyChainNs;
			const int frames = 4;
			const Sequence s = BuildSequence(frames);
			TdV2ReferenceEngine eng(AnchorConfig(true));
			(void)eng.ProcessFrame(FrameInput(s, 0, true, false, 0), nullptr);
			Assert::IsTrue(eng.HasAnchor() && !eng.AnchorHomography().valid,
				Msg("re-anchor without a step chain: invalid (got valid=%d)", eng.AnchorHomography().valid ? 1 : 0).c_str());
			for (int t = 1; t < frames; ++t)
			{
				const FrameProcessResult r = eng.ProcessFrame(FrameInput(s, t, false, true, 0), nullptr);
				Assert::IsTrue(IsTranslationX(eng.AnchorHomography(), -kShiftPx * t),
					Msg("t=%d: chain from the anchor = translation(%.1f) (valid=%d h[2]=%.4f)", t, -kShiftPx * t,
						eng.AnchorHomography().valid ? 1 : 0, eng.AnchorHomography().h[2]).c_str());
				Assert::IsTrue(r.anchoredCarryUsed && r.dpbHomographyUsed, Msg("t=%d: the anchor must use the chain", t).c_str());
			}
		}

		// The ONE adapter from the shared camera product (CameraModel::CameraMotion: Params map frame N-1 -> N, picture-centred
		// source px) to TD's step H_{cur->prev} in absolute pixel-index coordinates: H = T(+c) inverse(Params) T(-c). Translation
		// and similarity about the picture centre; invalid records, model None and singular Params stay invalid; the adapter's
		// steps compose in the engine like the exact ones.
		TEST_METHOD(StepHomographyFromCameraFollowsTheSharedConvention)
		{
			using namespace TdV2AnchorHomographyChainNs;
			const ActiveRect ar = ActiveRect::Full(kW, kH);
			CameraModel::CameraMotion cm;
			cm.valid = true;
			cm.picture.left = 0.0;
			cm.picture.top = 0.0;
			cm.picture.right = static_cast<double>(kW);
			cm.picture.bottom = static_cast<double>(kH);
			// Translation: content moves (+2, -1) from N-1 to N -> cur (x, y) was at (x - 2, y + 1).
			cm.params.type = CameraModel::ModelType::Translation;
			const double tr[9] = { 1.0, 0.0, 2.0, 0.0, 1.0, -1.0, 0.0, 0.0, 1.0 };
			for (int i = 0; i < 9; ++i)
				cm.params.h[i] = tr[i];
			const Homography3x3 hT = StepHomographyFromCamera(cm, ar);
			double sx = 0.0, sy = 0.0;
			Assert::IsTrue(hT.valid && hT.Project(10.0, 20.0, sx, sy) && std::fabs(sx - 8.0) <= 1e-12 && std::fabs(sy - 21.0) <= 1e-12,
				Msg("translation: (10, 20) -> (%.6f, %.6f), want (8, 21) (valid=%d)", sx, sy, hT.valid ? 1 : 0).c_str());
			// Similarity: scale 1.25 about the picture centre (pixel-index centre (47.5, 31.5)): cur x maps to c + (x - c) / 1.25.
			cm.params.type = CameraModel::ModelType::Similarity;
			const double sc[9] = { 1.25, 0.0, 0.0, 0.0, 1.25, 0.0, 0.0, 0.0, 1.0 };
			for (int i = 0; i < 9; ++i)
				cm.params.h[i] = sc[i];
			const Homography3x3 hS = StepHomographyFromCamera(cm, ar);
			Assert::IsTrue(hS.valid && hS.Project(67.5, 11.5, sx, sy) && std::fabs(sx - 63.5) <= 1e-12 && std::fabs(sy - 15.5) <= 1e-12,
				Msg("similarity: (67.5, 11.5) -> (%.6f, %.6f), want (63.5, 15.5)", sx, sy).c_str());
			// Round trip through the shared Apply(): prev (TD) -> picture-centred -> Apply -> back to TD = the cur point.
			double ox = 0.0, oy = 0.0;
			CameraModel::Apply(cm.params, sx + 0.5 - cm.picture.CentreX(), sy + 0.5 - cm.picture.CentreY(), &ox, &oy);
			Assert::IsTrue(std::fabs(ox + cm.picture.CentreX() - 0.5 - 67.5) <= 1e-9 && std::fabs(oy + cm.picture.CentreY() - 0.5 - 11.5) <= 1e-9,
				L"the adapter must invert the shared Apply() exactly");
			// Invalid inputs stay invalid.
			CameraModel::CameraMotion bad = cm;
			bad.valid = false;
			Assert::IsFalse(StepHomographyFromCamera(bad, ar).valid, L"an invalid camera record gives no step");
			bad = cm;
			bad.params.type = CameraModel::ModelType::None;
			Assert::IsFalse(StepHomographyFromCamera(bad, ar).valid, L"model type None gives no step");
			bad = cm;
			for (double& v : bad.params.h)
				v = 0.0;
			Assert::IsFalse(StepHomographyFromCamera(bad, ar).valid, L"singular Params give no step");
			// End to end: the adapter's steps for the scene's motion (+kShiftPx per frame) compose in the engine.
			cm.params.type = CameraModel::ModelType::Translation;
			const double mv[9] = { 1.0, 0.0, kShiftPx, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0 };
			for (int i = 0; i < 9; ++i)
				cm.params.h[i] = mv[i];
			const Sequence s = BuildSequence(3);
			TdV2ReferenceEngine eng(AnchorConfig(true));
			for (int t = 0; t < 3; ++t)
			{
				FrameProcessInput in = FrameInput(s, t, t == 0, false, 0);
				in.stepCameraHomography = StepHomographyFromCamera(cm, ar);
				(void)eng.ProcessFrame(in, nullptr);
				Assert::IsTrue(IsTranslationX(eng.AnchorHomography(), -kShiftPx * t),
					Msg("t=%d: adapter chain = translation(%.1f) (valid=%d h[2]=%.4f)", t, -kShiftPx * t,
						eng.AnchorHomography().valid ? 1 : 0, eng.AnchorHomography().h[2]).c_str());
			}
		}

		// The record's own direction (H_{N-1 -> N}, e.g. cur -> next for a nextPeak camera homography): the forward adapter is
		// the inverse of the step adapter (their composition is the identity), maps the shared Apply() exactly, and follows
		// the same validity rules.
		TEST_METHOD(ForwardStepHomographyFromCameraIsTheRecordsDirection)
		{
			using namespace TdV2AnchorHomographyChainNs;
			const ActiveRect ar = ActiveRect::Full(kW, kH);
			CameraModel::CameraMotion cm;
			cm.valid = true;
			cm.picture.left = 0.0;
			cm.picture.top = 0.0;
			cm.picture.right = static_cast<double>(kW);
			cm.picture.bottom = static_cast<double>(kH);
			cm.params.type = CameraModel::ModelType::Affine;
			const double af[9] = { 1.1, 0.05, 3.0, -0.04, 0.95, -2.0, 0.0, 0.0, 1.0 };
			for (int i = 0; i < 9; ++i)
				cm.params.h[i] = af[i];
			const Homography3x3 fwd = ForwardStepHomographyFromCamera(cm, ar);
			const Homography3x3 back = StepHomographyFromCamera(cm, ar);
			Assert::IsTrue(fwd.valid && back.valid, Msg("both directions must be valid (fwd=%d back=%d)", fwd.valid ? 1 : 0, back.valid ? 1 : 0).c_str());
			// N-1 point (20.0, 40.0) in pixel-index coords -> the shared Apply() in picture-centred coords -> N.
			double ox = 0.0, oy = 0.0;
			CameraModel::Apply(cm.params, 20.0 + 0.5 - cm.picture.CentreX(), 40.0 + 0.5 - cm.picture.CentreY(), &ox, &oy);
			const double wantX = ox + cm.picture.CentreX() - 0.5, wantY = oy + cm.picture.CentreY() - 0.5;
			double fx = 0.0, fy = 0.0;
			Assert::IsTrue(fwd.Project(20.0, 40.0, fx, fy) && std::fabs(fx - wantX) <= 1e-9 && std::fabs(fy - wantY) <= 1e-9,
				Msg("forward: (20, 40) -> (%.9f, %.9f), want (%.9f, %.9f)", fx, fy, wantX, wantY).c_str());
			const Homography3x3 id = Homography3x3::Compose(back, fwd);
			double ix = 0.0, iy = 0.0;
			Assert::IsTrue(id.valid && id.Project(33.0, 17.0, ix, iy) && std::fabs(ix - 33.0) <= 1e-9 && std::fabs(iy - 17.0) <= 1e-9,
				Msg("step * forward must be the identity: (33, 17) -> (%.9f, %.9f)", ix, iy).c_str());
			CameraModel::CameraMotion bad = cm;
			bad.valid = false;
			Assert::IsFalse(ForwardStepHomographyFromCamera(bad, ar).valid, L"an invalid camera record gives no forward homography");
			bad = cm;
			bad.params.type = CameraModel::ModelType::None;
			Assert::IsFalse(ForwardStepHomographyFromCamera(bad, ar).valid, L"model type None gives no forward homography");
			bad = cm;
			for (double& v : bad.params.h)
				v = 0.0;
			Assert::IsFalse(ForwardStepHomographyFromCamera(bad, ar).valid, L"singular Params give no forward homography");
		}

		// GPU twin (WARP, CPU-input path): the same validity, the same dpbHomographyUsed, and CPU/GPU parity, without and
		// with a step chain.
		BEGIN_TEST_METHOD_ATTRIBUTE(AnchorHomographyGpuTwinMatchesTheCpuWarp)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(AnchorHomographyGpuTwinMatchesTheCpuWarp)
		{
			using namespace TdV2AnchorHomographyChainNs;
			WarpCtx ctx;
			const int frames = 4;
			const Sequence s = BuildSequence(frames);
			for (int withSteps = 0; withSteps <= 1; ++withSteps)
			{
				const Config cfg = AnchorConfig(true);
				TdV2ReferenceEngine cpuEng(cfg);
				LumaGpuGuard g(ctx.gpu, cfg);
				for (int t = 0; t < frames; ++t)
				{
					const FrameProcessInput in = FrameInput(s, t, t == 0, withSteps != 0, 0);
					const FrameProcessResult cpu = cpuEng.ProcessFrame(in, nullptr);
					const GpuProcessResult gpu = g.engine.ProcessFrame(ctx.gpu, ctx.dispatch, in, nullptr, nullptr);
					Assert::IsTrue(gpu.succeeded, Msg("steps=%d t=%d: GPU run failed: %s", withSteps, t, gpu.lastError.c_str()).c_str());
					if (t == 0)
						continue;
					Assert::IsTrue(cpu.anchoredCarryUsed && gpu.anchoredCarryUsed,
						Msg("steps=%d t=%d: non-vacuity - both engines must use the anchor", withSteps, t).c_str());
					Assert::IsTrue(gpu.dpbHomographyUsed == (withSteps != 0) && cpu.dpbHomographyUsed == (withSteps != 0),
						Msg("steps=%d t=%d: dpbHomographyUsed cpu=%d gpu=%d (want %d)", withSteps, t, cpu.dpbHomographyUsed ? 1 : 0,
							gpu.dpbHomographyUsed ? 1 : 0, withSteps).c_str());
					const double d = MaxAbsDiff(cpu.outputY, gpu.outputY);
					Assert::IsTrue(d <= kLumaParityTol, Msg("steps=%d t=%d: CPU/GPU parity |dY| %.6f (tol %.4f)", withSteps, t, d, kLumaParityTol).c_str());
				}
			}
		}

		// HIGH-1 (CPU): a flash frame ages the anchor; it must also break the P7 chain (both steps that straddle the flash are
		// fitted across a photometric break), so the H after the flash is invalid - never H_{t-1 -> anchor} * H_{t -> f}
		// with the flash step missing - and the anchor serves on the vectors exactly as with tracking off, visibly.
		TEST_METHOD(AnchorHomographyFlashFrameBreaksTheChain)
		{
			using namespace TdV2AnchorHomographyChainNs;
			const Sequence s = BuildSequence(kFlashFrames);
			TdV2ReferenceEngine eng(AnchorConfig(true)), engOff(AnchorConfig(false));
			StandInRegistry reg, regOff;
			for (int t = 0; t < kFlashFrames; ++t)
			{
				const FrameProcessInput in = FlashFrameInput(s, t);
				const FrameProcessResult r = eng.ProcessFrame(in, &reg);
				const FrameProcessResult rOff = engOff.ProcessFrame(in, &regOff);
				FlashObservation o;
				o.hValid = eng.AnchorHomography().valid;
				o.hTx = eng.AnchorHomography().h[2];
				o.anchoredCarryUsed = r.anchoredCarryUsed;
				o.dpbHomographyUsed = r.dpbHomographyUsed;
				o.flashAbstained = r.flashAbstained;
				o.absentHits = reg.HitCount(StandInKind::AnchorHomographyChainAbsent);
				ExpectFlashBreaksTheChain("cpu", t, o);
				if (t > kFlashT)
					Assert::IsTrue(BitIdentical(r.outputY, rOff.outputY),
						Msg("t=%d: after the flash the camera cells must use the vectors (max |on - off| %.4f)", t,
							MaxAbsDiff(r.outputY, rOff.outputY)).c_str());
			}
			Assert::AreEqual(static_cast<uint64_t>(0), regOff.HitCount(StandInKind::AnchorHomographyChainAbsent),
				L"tracking off must not engage AnchorHomographyChainAbsent");
		}

		// HIGH-1 + MEDIUM-1 on all three engine paths (WARP): CPU, GPU CPU-input ProcessFrame and GPU zero-copy ProcessFrameGpu
		// give the same H validity, the same dpbHomographyUsed, the same stand-in count and the same output (luma parity 1e-3).
		BEGIN_TEST_METHOD_ATTRIBUTE(AnchorHomographyFlashBreaksTheChainOnAllThreePathsWarp)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(AnchorHomographyFlashBreaksTheChainOnAllThreePathsWarp)
		{
			using namespace TdV2AnchorHomographyChainNs;
			WarpCtx ctx;
			const Sequence s = BuildSequence(kFlashFrames);
			const Config cfg = AnchorConfig(true);
			TdV2ReferenceEngine cpuEng(cfg);
			LumaGpuGuard gIn(ctx.gpu, cfg);
			LumaGpuGuard gZc(ctx.gpu, cfg);
			ArenaGuard ag(ctx.gpu);
			Assert::IsTrue(ag.arena.Reserve(VpSkeleton::PlanArena(
				TdV2GpuEngine::ArenaRequestsForConfig(ctx.gpu, kW, kH, cfg), VpSkeleton::Tier::T2)), L"arena reserve failed");
			StandInRegistry regCpu, regIn, regZc;
			const TdV2Plane zero(kW, kH, 0.0);
			TexGuard outTex(ctx.gpu, MakeR32Tex(ctx.gpu, zero, true));
			for (int t = 0; t < kFlashFrames; ++t)
			{
				const FrameProcessInput in = FlashFrameInput(s, t);
				const FrameProcessResult cpu = cpuEng.ProcessFrame(in, &regCpu);
				const GpuProcessResult gpu = gIn.engine.ProcessFrame(ctx.gpu, ctx.dispatch, in, nullptr, &regIn);
				Assert::IsTrue(gpu.succeeded, Msg("t=%d: GPU ProcessFrame failed: %s", t, gpu.lastError.c_str()).c_str());

				TexGuard recTex(ctx.gpu, MakeR32Tex(ctx.gpu, in.receivedY, false));
				GpuFrameInput gi{};
				gi.seq = in.seq;
				gi.w = kW;
				gi.h = kH;
				gi.receivedYTex = recTex.tex;
				gi.isConfirmedPeak = in.isConfirmedPeak;
				gi.hasAnchorComposedMotion = in.hasAnchorComposedMotion;
				gi.anchorComposedMotion = in.anchorComposedMotion;
				gi.anchorFrameSpan = in.anchorFrameSpan;
				gi.hasStepPrior = in.hasStepPrior;
				gi.estimatedStepDelta = in.estimatedStepDelta;
				gi.zeroCoeffFraction = in.zeroCoeffFraction;
				gi.isFlash = in.isFlash;
				gi.stepCameraHomography = in.stepCameraHomography;
				GpuFrameOutput go{};
				go.outputYTex = outTex.tex;
				go.readbackCellDiagnostics = true;
				ag.arena.BeginFrame();
				Assert::IsTrue(gZc.engine.ProcessFrameGpu(ctx.gpu, ctx.dispatch, gi, go, &ag.arena, &regZc),
					Msg("t=%d: GPU ProcessFrameGpu failed: %s", t, go.lastError.c_str()).c_str());

				FlashObservation oc, oi, oz;
				oc.hValid = cpuEng.AnchorHomography().valid;
				oc.hTx = cpuEng.AnchorHomography().h[2];
				oc.anchoredCarryUsed = cpu.anchoredCarryUsed;
				oc.dpbHomographyUsed = cpu.dpbHomographyUsed;
				oc.flashAbstained = cpu.flashAbstained;
				oc.absentHits = regCpu.HitCount(StandInKind::AnchorHomographyChainAbsent);
				oc.outputY = cpu.outputY;
				oi.hValid = gIn.engine.AnchorHomography().valid;
				oi.hTx = gIn.engine.AnchorHomography().h[2];
				oi.anchoredCarryUsed = gpu.anchoredCarryUsed;
				oi.dpbHomographyUsed = gpu.dpbHomographyUsed;
				oi.flashAbstained = gpu.flashAbstained;
				oi.absentHits = regIn.HitCount(StandInKind::AnchorHomographyChainAbsent);
				oi.outputY = gpu.outputY;
				oz.hValid = gZc.engine.AnchorHomography().valid;
				oz.hTx = gZc.engine.AnchorHomography().h[2];
				oz.anchoredCarryUsed = go.anchoredCarryUsed;
				oz.dpbHomographyUsed = go.dpbHomographyUsed;
				oz.flashAbstained = go.flashAbstained;
				oz.absentHits = regZc.HitCount(StandInKind::AnchorHomographyChainAbsent);
				oz.outputY = ReadR32Tex(ctx.gpu, outTex.tex);
				ExpectFlashBreaksTheChain("cpu", t, oc);
				ExpectFlashBreaksTheChain("gpu-ProcessFrame", t, oi);
				ExpectFlashBreaksTheChain("gpu-ProcessFrameGpu", t, oz);
				if (t == 0)
					continue;
				const double dIn = MaxAbsDiff(oc.outputY, oi.outputY);
				const double dZc = MaxAbsDiff(oc.outputY, oz.outputY);
				Assert::IsTrue(dIn <= kLumaParityTol && dZc <= kLumaParityTol,
					Msg("t=%d: three-path parity |cpu - ProcessFrame| %.6f, |cpu - ProcessFrameGpu| %.6f (tol %.4f)", t, dIn, dZc,
						kLumaParityTol).c_str());
			}
		}

		// LOW-2: the step adapter's inverse is the shared CameraModel::Invert; it agrees with an independent adjugate inverse
		// on a non-trivial projective homography (directly, and through the picture-centre conjugation).
		TEST_METHOD(StepHomographyInverseAgreesWithTheSharedCameraInvert)
		{
			using namespace TdV2AnchorHomographyChainNs;
			CameraModel::Params prm;
			prm.type = CameraModel::ModelType::Homography;
			const double hp[9] = { 1.03, 0.04, 3.5, -0.025, 0.97, -2.25, 2.0e-4, -1.5e-4, 1.0 };
			for (int i = 0; i < 9; ++i)
				prm.h[i] = hp[i];
			bool ok = false;
			const CameraModel::Params shared = CameraModel::Invert(prm, &ok);
			double local[9] = {};
			Assert::IsTrue(ok && AdjugateInverse(hp, local), L"both inverses must exist");
			for (int i = 0; i < 9; ++i)
			{
				const double want = local[i] / local[8];
				const double got = shared.h[i] / shared.h[8];
				Assert::IsTrue(std::fabs(got - want) <= 1e-12 * (1.0 + std::fabs(want)),
					Msg("inverse h[%d]: shared %.15g vs adjugate %.15g", i, got, want).c_str());
			}
			// Through the adapter: H = T(+c) inverse(Params) T(-c), c = the picture centre in pixel-index coordinates.
			CameraModel::CameraMotion cm;
			cm.valid = true;
			cm.picture.left = 0.0;
			cm.picture.top = 0.0;
			cm.picture.right = static_cast<double>(kW);
			cm.picture.bottom = static_cast<double>(kH);
			cm.params = prm;
			const Homography3x3 step = StepHomographyFromCamera(cm, ActiveRect::Full(kW, kH));
			Assert::IsTrue(step.valid, L"the adapter must give a valid step");
			const double cx = cm.picture.CentreX() - 0.5, cy = cm.picture.CentreY() - 0.5;
			const double tPlus[9] = { 1.0, 0.0, cx, 0.0, 1.0, cy, 0.0, 0.0, 1.0 };
			const double tMinus[9] = { 1.0, 0.0, -cx, 0.0, 1.0, -cy, 0.0, 0.0, 1.0 };
			double tmp[9] = {}, want[9] = {};
			Mul3(local, tMinus, tmp);
			Mul3(tPlus, tmp, want);
			for (int i = 0; i < 9; ++i)
			{
				const double w = want[i] / want[8];
				Assert::IsTrue(std::fabs(step.h[i] - w) <= 1e-10 * (1.0 + std::fabs(w)),
					Msg("adapter h[%d]: %.15g vs independent %.15g", i, step.h[i], w).c_str());
			}
		}

	};
}
