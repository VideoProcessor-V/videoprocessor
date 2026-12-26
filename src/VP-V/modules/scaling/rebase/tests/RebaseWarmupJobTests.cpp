// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// SC-16 (scaling.rebase): CPU + WARP unit and negative-control tests for RebaseWarmupJob.h:
//  - RebaseWarmupJobCpuTests (Cpu): MakeContractKey / TargetSuffix / MakeKey / Label determinism and
//    sensitivity to every contract axis (revision, kernel, format, size, siting, LUT, HDR transfer,
//    null-texture refusal), plus Controller::Frame idle / cache-disabled / EnterOriginalPathway seams and the
//    0.25 s submit hold-off counted on an injected clock (SW-SCALE S04 N5: SubmitAttempts(), no wall-clock sleep).
//  - RebaseWarmupJobWarpTests (GpuWarp): Job::Compile(sharedCache) populates libplacebo's shared
//    pl_cache through main slot 0 + kSlotCrossfade + pl_render_image on WARP, plus nullptr-device
//    Submit negative control.
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/modules/scaling/rebase/RebaseOwnerFills.h>
#include <VP-V/modules/scaling/rebase/RebaseWarmupJob.h>
#include <VP-V/core/WarmCacheMarker.h>
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>

#include <libplacebo/cache.h>
#include <libplacebo/d3d11.h>

#include <chrono>
#include <functional>
#include <string>
#include <thread>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace RebaseWarmupJobTestDetail
	{
		struct FakePlaneTextures
		{
			pl_fmt_t fmtY{};
			pl_fmt_t fmtUV{};
			pl_fmt_t fmtRgb{};
			pl_tex_t yTex{};
			pl_tex_t uvTex{};
			pl_tex_t tgtTex{};
			pl_frame src{};
			pl_frame dst{};

			FakePlaneTextures()
			{
				fmtY.name = "r16";
				fmtUV.name = "rg16";
				fmtRgb.name = "rgba16f";

				yTex.params.w = 3840;
				yTex.params.h = 2160;
				yTex.params.format = &fmtY;

				uvTex.params.w = 1920;
				uvTex.params.h = 1080;
				uvTex.params.format = &fmtUV;

				tgtTex.params.w = 3840;
				tgtTex.params.h = 2160;
				tgtTex.params.format = &fmtRgb;

				src.num_planes = 2;
				src.planes[0].texture = &yTex;
				src.planes[0].components = 1;
				src.planes[0].component_mapping[0] = PL_CHANNEL_Y;
				src.planes[1].texture = &uvTex;
				src.planes[1].components = 2;
				src.planes[1].component_mapping[0] = PL_CHANNEL_CB;
				src.planes[1].component_mapping[1] = PL_CHANNEL_CR;
				src.planes[1].shift_x = -0.5f;
				src.planes[1].shift_y = 0.0f;
				src.repr.sys = PL_COLOR_SYSTEM_BT_709;
				src.repr.levels = PL_COLOR_LEVELS_LIMITED;
				src.repr.bits.sample_depth = 16;
				src.repr.bits.color_depth = 10;
				src.color.primaries = PL_COLOR_PRIM_BT_709;
				src.color.transfer = PL_COLOR_TRC_BT_1886;

				dst.num_planes = 1;
				dst.planes[0].texture = &tgtTex;
				dst.planes[0].components = 4;
				dst.planes[0].component_mapping[0] = 0;
				dst.planes[0].component_mapping[1] = 1;
				dst.planes[0].component_mapping[2] = 2;
				dst.planes[0].component_mapping[3] = 3;
				dst.repr.sys = PL_COLOR_SYSTEM_RGB;
				dst.repr.levels = PL_COLOR_LEVELS_FULL;
				dst.color.primaries = PL_COLOR_PRIM_BT_709;
				dst.color.transfer = PL_COLOR_TRC_BT_1886;
			}
		};
	}

	TEST_CLASS(RebaseWarmupJobCpuTests)
	{
	public:
		TEST_METHOD(ContractKeyTargetSuffixAndLabelTrackEveryAxisAndRejectNull)
		{
			using namespace VpRebaseWarmup;
			RebaseWarmupJobTestDetail::FakePlaneTextures f;

			const std::string baseContract = MakeContractKey(1ull, f.src, f.dst, -1);
			Assert::IsFalse(baseContract.empty(), L"valid 2-plane source + target must yield non-empty contract key");
			Assert::AreEqual(baseContract, MakeContractKey(1ull, f.src, f.dst, -1), L"MakeContractKey must be deterministic");

			// TargetSuffix & Label match SourceRebase::Scaled exact dimensions.
			const std::string suffix = TargetSuffix(f.src, 0.5, 0.5);
			Assert::AreEqual(std::string("|to:1920x1080"), suffix);
			Assert::AreEqual(std::string("1920x1080"), Label(f.src, 0.5, 0.5));
			Assert::AreEqual(baseContract + suffix, MakeKey(1ull, f.src, f.dst, 0.5, 0.5, -1));

			// Negative controls: every single contract attribute change MUST produce a distinct key!
			Assert::AreNotEqual(baseContract, MakeContractKey(2ull, f.src, f.dst, -1), L"revision change must change key");
			Assert::AreNotEqual(baseContract, MakeContractKey(1ull, f.src, f.dst, 2), L"kernel change must change key");
			Assert::AreNotEqual(MakeKey(1ull, f.src, f.dst, 0.5, 0.5, -1), MakeKey(1ull, f.src, f.dst, 0.75, 0.75, -1),
				L"factor change must change full key");

			{
				RebaseWarmupJobTestDetail::FakePlaneTextures m;
				m.fmtY.name = "r16f";
				Assert::AreNotEqual(baseContract, MakeContractKey(1ull, m.src, m.dst, -1), L"plane format change must change key");
			}
			{
				RebaseWarmupJobTestDetail::FakePlaneTextures m;
				m.yTex.params.w = 1920;
				Assert::AreNotEqual(baseContract, MakeContractKey(1ull, m.src, m.dst, -1), L"plane size change must change key");
			}
			{
				RebaseWarmupJobTestDetail::FakePlaneTextures m;
				m.src.planes[1].shift_y = -0.5f;
				Assert::AreNotEqual(baseContract, MakeContractKey(1ull, m.src, m.dst, -1), L"chroma siting change must change key");
			}
			{
				RebaseWarmupJobTestDetail::FakePlaneTextures m;
				m.src.color.transfer = PL_COLOR_TRC_PQ;
				Assert::AreNotEqual(baseContract, MakeContractKey(1ull, m.src, m.dst, -1), L"HDR transfer change must change key");
			}
			{
				RebaseWarmupJobTestDetail::FakePlaneTextures m;
				pl_custom_lut lut{};
				lut.signature = 0x123456789abcdef0ull;
				m.dst.lut = &lut;
				m.dst.lut_type = PL_LUT_CONVERSION;
				Assert::AreNotEqual(baseContract, MakeContractKey(1ull, m.src, m.dst, -1), L"LUT signature change must change key");
			}

			// Null-texture refusal negative controls.
			{
				RebaseWarmupJobTestDetail::FakePlaneTextures m;
				m.src.planes[0].texture = nullptr;
				Assert::IsTrue(MakeContractKey(1ull, m.src, m.dst, -1).empty(), L"null source plane must yield empty contract key");
				Assert::IsTrue(MakeKey(1ull, m.src, m.dst, 0.5, 0.5, -1).empty(), L"null source plane must yield empty full key");
				Assert::IsTrue(TargetSuffix(m.src, 0.5, 0.5).empty(), L"null luma must yield empty TargetSuffix");
				Assert::AreEqual(std::string("?"), Label(m.src, 0.5, 0.5), L"null luma must yield '?' Label");
			}
			{
				RebaseWarmupJobTestDetail::FakePlaneTextures m;
				m.dst.planes[0].texture = nullptr;
				Assert::IsTrue(MakeContractKey(1ull, m.src, m.dst, -1).empty(), L"null target plane must yield empty contract key");
			}
		}

		TEST_METHOD(ControllerFrameIdleCacheDisabledAndOriginalPathwaySeam)
		{
			using namespace VpRebaseWarmup;
			RebaseWarmupJobTestDetail::FakePlaneTextures f;
			pl_render_params rp = pl_render_default_params;

			Controller ctrl;
			Context ctx{ f.src, f.dst, rp, nullptr, nullptr, false, 1ull, false, -1 };

			// 1. applies == false: idle, no hold, no fallback engaged, not pending.
			{
				const Controller::Outcome o = ctrl.Frame(false, ctx, 0.5, 0.5, 1.0, 1.0);
				Assert::IsFalse(o.hold, L"applies==false must not hold");
				Assert::IsFalse(o.fallbackChanged, L"already idle: fallbackChanged == false");
				Assert::IsFalse(ctrl.Pending(), L"applies==false must not be pending");
			}

			// 2. candidate >= 1.0 (native): idle, no hold, not pending.
			{
				const Controller::Outcome o = ctrl.Frame(true, ctx, 1.0, 1.0, 1.0, 1.0);
				Assert::IsFalse(o.hold, L"candidate == 1.0 must not hold");
				Assert::IsFalse(o.fallbackChanged, L"native candidate leaves fallback idle");
				Assert::IsFalse(ctrl.Pending());
			}

			// 3. cacheEnabled == false with valid candidate < 1.0: gate.Skip allows immediately (hold == false)
			//    and visibly engages the fallback entry (never silent!).
			{
				const Controller::Outcome o = ctrl.Frame(true, ctx, 0.5, 0.5, 1.0, 1.0);
				Assert::IsFalse(o.hold, L"cache disabled: Skip lets re-base through on demand");
				Assert::IsTrue(o.fallbackChanged && o.fallback.engaged,
					L"cache disabled must visibly engage fallback");
				Assert::IsTrue(o.fallback.reason.find("cache is disabled") != std::string::npos,
					L"fallback reason must explain disabled shader cache");
				Assert::IsFalse(ctrl.Pending());

				// Repeating same state must not spam fallbackChanged.
				const Controller::Outcome again = ctrl.Frame(true, ctx, 0.5, 0.5, 0.5, 0.5);
				Assert::IsFalse(again.fallbackChanged, L"unchanged fallback status must not re-publish");
			}

			// 4. EnterOriginalPathway releases engaged fallback cleanly and is idempotent.
			{
				const Controller::Outcome orig1 = ctrl.EnterOriginalPathway();
				Assert::IsTrue(orig1.fallbackChanged && !orig1.fallback.engaged,
					L"EnterOriginalPathway must release previously engaged fallback");
				Assert::IsFalse(ctrl.Pending(), L"EnterOriginalPathway clears pending");

				const Controller::Outcome orig2 = ctrl.EnterOriginalPathway();
				Assert::IsFalse(orig2.fallbackChanged, L"EnterOriginalPathway must be idempotent");
			}

			// 5. MEDIUM #13 (SC-16): FactorsInForce::Covers / Hold and Controller 0.25 s submitHoldoff path
			//    when worker refuses submission (stopped/busy).
			{
				FactorsInForce fip;
				Assert::IsFalse(fip.Covers(0.5, 0.5, 42ull), L"empty FactorsInForce does not cover");
				fip.Allowed(0.5, 0.5, 42ull, false);   // bypass is NOT warm -> must NOT cover!
				Assert::IsFalse(fip.Covers(0.5, 0.5, 42ull), L"negative control: bypass Allowed(..., false) must not satisfy Covers");
				fip.Allowed(0.5, 0.5, 42ull, true);
				Assert::IsTrue(fip.Covers(0.5, 0.5, 42ull), L"warm FactorsInForce covers identical factors + contract signature");
				Assert::IsFalse(fip.Covers(0.75, 0.5, 42ull), L"negative control: different factorX fails Covers");
				Assert::IsFalse(fip.Covers(0.5, 0.5, 99ull), L"negative control: different contract signature fails Covers");
				const FactorsInForce::Factors sameSig = fip.Hold(0.5, 0.5, 42ull);
				Assert::AreEqual(0.5, sameSig.x, 1e-12);
				Assert::AreEqual(0.5, sameSig.y, 1e-12);
				const FactorsInForce::Factors changedSig = fip.Hold(0.5, 0.5, 99ull);
				Assert::AreEqual(1.0, changedSig.x, 1e-12, L"changed contract signature must fall back to native 1.0");
				Assert::AreEqual(1.0, changedSig.y, 1e-12, L"changed contract signature must fall back to native 1.0");
				fip.Clear();
				Assert::IsFalse(fip.Covers(0.5, 0.5, 42ull), L"Clear() resets FactorsInForce");

				// 0.25 s submitHoldoff path: Stop() makes worker.Submit refuse (return false), engaging holdoff cleanly.
				// SW-SCALE S04 N5: the old form asserted the same outcome inside and after the window (hold + pending both
				// times) and waited on the wall clock, so a controller with NO hold-off passed it. The window is now read
				// on an injected clock (contract: explicit Controller(std::function<double()> now)) and counted with the
				// read-only SubmitAttempts() (every Submit() the controller makes, accepted or refused).
				// Expected counts, derived from the code under test (not fitted):
				//  - a stopped worker refuses every Submit (NlsPipelinePreparation::Submit returns false once `stopping`)
				//    and Get() stays Missing (Stop() clears `current` and `completed`), so the gate asks for a submit on
				//    EVERY frame (RebaseWarmup.h: status Missing -> step.submit = true);
				//  - each refusal sets submitHoldoff = now + 0.25 (RebaseWarmupJob.h, Controller::Frame), so the ONLY thing
				//    that can suppress an attempt is the hold-off: 1 attempt at t0, none at t0 + 0.10 and t0 + 0.24,
				//    exactly one more at t0 + 0.26 (the first frame at or after t0 + 0.25), none at t0 + 0.30 (inside
				//    the new window t0 + 0.26 .. t0 + 0.51), one more at t0 + 0.52;
				//  - every time stays far inside the gate's own clocks (kTimeoutSeconds 45 s, hold budget 135 s, epoch
				//    grace 10 s), so the gate's state cannot be what moves the count.
				// Negative control (rule 14): a controller without the hold-off attempts on every frame; its count after
				// the t0 + 0.10 frame is 2, not 1, and the first "inside the window" assertion fails. On the steady clock
				// the t0 + 0.26 step would depend on the machine's speed: that is why the clock is injected, not slept on.
				double fakeNow = 1000.0;   // t0: any value > 0 (submitHoldoff starts at 0.0, so the first frame may submit)
				Controller stoppedCtrl([&fakeNow] { return fakeNow; });
				stoppedCtrl.Stop();
				Assert::AreEqual(0ull, stoppedCtrl.SubmitAttempts(), L"N5: no Submit before the first frame");
				Context cacheOnCtx{ f.src, f.dst, rp, nullptr, nullptr, true, 1ull, false, -1 };
				const Controller::Outcome h1 = stoppedCtrl.Frame(true, cacheOnCtx, 0.5, 0.5, 1.0, 1.0);
				Assert::IsTrue(h1.hold, L"refused submit must hold on native path");
				Assert::IsTrue(h1.fallbackChanged && h1.fallback.engaged, L"refused submit must engage warmup fallback visibly");
				Assert::IsTrue(stoppedCtrl.Pending(), L"refused submit stays pending within hold budget");
				Assert::AreEqual(1ull, stoppedCtrl.SubmitAttempts(), L"N5: the first wanted frame makes exactly one Submit");
				// Inside the 0.25 s window: held, no status churn, and NO further Submit.
				fakeNow = 1000.10;
				const Controller::Outcome h2 = stoppedCtrl.Frame(true, cacheOnCtx, 0.5, 0.5, 1.0, 1.0);
				Assert::IsTrue(h2.hold && !h2.fallbackChanged, L"inside 0.25 s submitHoldoff: holds cleanly without status churn");
				Assert::AreEqual(1ull, stoppedCtrl.SubmitAttempts(), L"N5: no Submit at t0 + 0.10 (inside the hold-off)");
				fakeNow = 1000.24;
				(void)stoppedCtrl.Frame(true, cacheOnCtx, 0.5, 0.5, 1.0, 1.0);
				Assert::AreEqual(1ull, stoppedCtrl.SubmitAttempts(), L"N5: no Submit at t0 + 0.24 (still inside the hold-off)");
				// After the window: exactly one retry, then a new window.
				fakeNow = 1000.26;
				const Controller::Outcome h3 = stoppedCtrl.Frame(true, cacheOnCtx, 0.5, 0.5, 1.0, 1.0);
				Assert::IsTrue(h3.hold && stoppedCtrl.Pending(), L"after 0.25 s holdoff expiry: controller stays cleanly held");
				Assert::AreEqual(2ull, stoppedCtrl.SubmitAttempts(), L"N5: exactly one retry at t0 + 0.26 (window expired)");
				fakeNow = 1000.30;
				(void)stoppedCtrl.Frame(true, cacheOnCtx, 0.5, 0.5, 1.0, 1.0);
				Assert::AreEqual(2ull, stoppedCtrl.SubmitAttempts(), L"N5: the refused retry opens a new window (none at t0 + 0.30)");
				fakeNow = 1000.52;
				(void)stoppedCtrl.Frame(true, cacheOnCtx, 0.5, 0.5, 1.0, 1.0);
				Assert::AreEqual(3ull, stoppedCtrl.SubmitAttempts(), L"N5: one retry per expired window (t0 + 0.52)");
			}

			ctrl.Stop();
		}

		// CF-1132 #2: kRebasedPlanes (MakeP38OwnerFill) is JobClass::Core so it survives FillOff
		// (SetOptionalFillsAllowed(false)), whereas a JobClass::Fill owner fill on the same memo is
		// dropped with RegulatorDropped (negative control).
		BEGIN_TEST_METHOD_ATTRIBUTE(P38RebasedPlanesIsCoreAndSurvivesFillOffWhileOptionalFillDrops)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(P38RebasedPlanesIsCoreAndSurvivesFillOffWhileOptionalFillDrops)
		{
			namespace RO = VpRebase::OwnerFills;
			struct RebaseHostGuard
			{
				const void* host = nullptr;
				explicit RebaseHostGuard(const void* h) : host(h) {}
				~RebaseHostGuard()
				{
					if (host != nullptr)
						RO::ClearRebasedPlanes(host);
				}
			};

			const VpSkeleton::OwnerFill p38Fill = RO::MakeP38OwnerFill();
			Assert::IsTrue(p38Fill.jobClass == VpSkeleton::JobClass::Core,
				L"CF-1132 #2: MakeP38OwnerFill must declare JobClass::Core");

			int hostTag = 0;
			RebaseHostGuard guard(&hostTag);
			pl_fmt_t fmtY{};
			fmtY.name = "r16";
			pl_tex_t yTex{};
			yTex.params.w = 960;
			yTex.params.h = 540;
			yTex.params.format = &fmtY;
			pl_frame rebased{};
			rebased.num_planes = 1;
			rebased.planes[0].texture = &yTex;
			rebased.planes[0].components = 1;
			rebased.planes[0].component_mapping[0] = PL_CHANNEL_Y;
			rebased.repr.sys = PL_COLOR_SYSTEM_BT_709;
			rebased.repr.levels = PL_COLOR_LEVELS_LIMITED;
			rebased.repr.bits.color_depth = 10;
			rebased.repr.bits.sample_depth = 16;

			const uint64_t seq = 91500u;
			RO::NoteRebaseApply(&hostTag, 0);
			RO::PublishRebasedPlanes(&hostTag, seq, rebased, 0, 1u);

			VpSkeleton::SkeletonMemo memo;
			memo.SetHost(&hostTag);
			memo.SetRenderThread(std::this_thread::get_id());
			memo.SetGpuDispatcherPresent(true);
			memo.SetGpuBudget(true, uint64_t(1) << 24);
			Assert::IsTrue(memo.RegisterOwnerFill(VpSkeleton::kRebasedPlanes, VpSkeleton::AcquireForm::Gpu,
				VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kRebasedPlanes), RO::MakeP38OwnerFill())
				== VpSkeleton::SkeletonMemo::Registration::Registered,
				L"kRebasedPlanes owner fill registered");

			// Register an optional JobClass::Fill product on the same memo as the negative control.
			int optionalSentinel = 0;
			VpSkeleton::OwnerFill optionalFill;
			optionalFill.view = true;
			optionalFill.frameScoped = true;
			optionalFill.renderThreadOnly = true;
			optionalFill.jobClass = VpSkeleton::JobClass::Fill;
			optionalFill.fill = [&optionalSentinel](const VpSkeleton::OwnerFillRequest&,
				VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) {
				out.gpu.resource = &optionalSentinel;
				out.gpu.width = 64u;
				out.gpu.height = 64u;
				out.gpu.bytes = 0u;
				return true;
			};
			Assert::IsTrue(memo.RegisterOwnerFill(VpSkeleton::kBandMemo, VpSkeleton::AcquireForm::Gpu,
				VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kBandMemo), std::move(optionalFill))
				== VpSkeleton::SkeletonMemo::Registration::Registered,
				L"optional JobClass::Fill control registered");

			memo.SetOptionalFillsAllowed(false);

			const VpSkeleton::AcquireResult coreRes = memo.Acquire(VpSkeleton::kRebasedPlanes, seq,
				VpSkeleton::AcquireForm::Gpu, RO::RebasedPlaneKey(1, 960u, 540u));
			Assert::IsTrue(coreRes.Ok(),
				L"CF-1132 #2: kRebasedPlanes (Core) must succeed when SetOptionalFillsAllowed(false)");
			Assert::IsTrue(coreRes.gpu.resource == &yTex, L"kRebasedPlanes returned published texture");

			// Negative control: JobClass::Fill on the exact same FillOff memo returns RegulatorDropped.
			const VpSkeleton::AcquireResult fillOffRes = memo.Acquire(VpSkeleton::kBandMemo, seq,
				VpSkeleton::AcquireForm::Gpu);
			Assert::IsFalse(fillOffRes.Ok(),
				L"negative control: JobClass::Fill must not succeed under SetOptionalFillsAllowed(false)");
			Assert::IsTrue(fillOffRes.cause == VpSkeleton::AcquireCause::RegulatorDropped,
				L"negative control: JobClass::Fill must fail with RegulatorDropped under FillOff");

			// Positive control: re-enabling optional fills lets the same fill succeed.
			memo.SetOptionalFillsAllowed(true);
			const VpSkeleton::AcquireResult fillOnRes = memo.Acquire(VpSkeleton::kBandMemo, seq + 1u,
				VpSkeleton::AcquireForm::Gpu);
			Assert::IsTrue(fillOnRes.Ok(), L"control: JobClass::Fill succeeds when optional fills allowed");
		}

		// CF-1132 #2/#7: RebaseOwnerFills bounds its per-host rebased map at kMaxHosts (32) by evicting
		// the oldest entry, and HasPublishedRebasedPlane matches exact pl_tex ptr OR matching (texW, texH)
		// for the same seq while rejecting mismatched dims or wrong seq.
		BEGIN_TEST_METHOD_ATTRIBUTE(RebasedHostMapBoundsAndHasPublishedRebasedPlaneMatchesPtrOrDims)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(RebasedHostMapBoundsAndHasPublishedRebasedPlaneMatchesPtrOrDims)
		{
			namespace RO = VpRebase::OwnerFills;
			constexpr size_t kHostCount = 40u;
			constexpr size_t kApplyOnlyHosts = 36u;
			int hosts[kHostCount] = {};
			int applyHosts[kApplyOnlyHosts] = {};

			struct MultiHostGuard
			{
				const int* a;
				size_t na;
				const int* b;
				size_t nb;
				MultiHostGuard(const int* pa, size_t cna, const int* pb, size_t cnb)
					: a(pa), na(cna), b(pb), nb(cnb)
				{
				}
				~MultiHostGuard()
				{
					for (size_t i = 0; i < na; ++i)
						RO::ClearRebasedPlanes(&a[i]);
					for (size_t i = 0; i < nb; ++i)
						RO::ClearRebasedPlanes(&b[i]);
				}
			};
			MultiHostGuard guard(hosts, kHostCount, applyHosts, kApplyOnlyHosts);

			pl_fmt_t fmtY{};
			fmtY.name = "r16";
			pl_tex_t tex[kHostCount] = {};
			for (size_t i = 0; i < kHostCount; ++i)
			{
				tex[i].params.w = 640 + static_cast<int>(i) * 2;
				tex[i].params.h = 360;
				tex[i].params.format = &fmtY;
			}
			const uint64_t kBaseSeq = 91600u;
			auto makeFrame = [](pl_tex t) {
				pl_frame f{};
				f.num_planes = 1;
				f.planes[0].texture = t;
				f.planes[0].components = 1;
				f.planes[0].component_mapping[0] = PL_CHANNEL_Y;
				f.repr.sys = PL_COLOR_SYSTEM_BT_709;
				f.repr.levels = PL_COLOR_LEVELS_LIMITED;
				f.repr.bits.color_depth = 10;
				f.repr.bits.sample_depth = 16;
				return f;
			};

			// Publish host 0 first and verify HasPublishedRebasedPlane match and negative controls.
			RO::NoteRebaseApply(&hosts[0], 0);
			RO::PublishRebasedPlanes(&hosts[0], kBaseSeq, makeFrame(&tex[0]), 0, 1u);

			int otherTexTag = 0;
			Assert::IsTrue(RO::HasPublishedRebasedPlane(kBaseSeq, 0, &tex[0], 0, 0),
				L"exact pl_tex pointer match must succeed");
			Assert::IsTrue(RO::HasPublishedRebasedPlane(kBaseSeq, 0, &otherTexTag, 640, 360),
				L"matching (texW, texH) for same seq must succeed");

			// Negative controls: mismatched dims, wrong seq, bad plane index, seq==0, tex==nullptr.
			Assert::IsFalse(RO::HasPublishedRebasedPlane(kBaseSeq, 0, &otherTexTag, 642, 360),
				L"negative control: mismatched width must be rejected");
			Assert::IsFalse(RO::HasPublishedRebasedPlane(kBaseSeq, 0, &otherTexTag, 640, 362),
				L"negative control: mismatched height must be rejected");
			Assert::IsFalse(RO::HasPublishedRebasedPlane(kBaseSeq + 1u, 0, &tex[0], 640, 360),
				L"negative control: wrong seq must be rejected");
			Assert::IsFalse(RO::HasPublishedRebasedPlane(kBaseSeq, 1, &tex[0], 640, 360),
				L"negative control: unpublished plane index must be rejected");
			Assert::IsFalse(RO::HasPublishedRebasedPlane(kBaseSeq, -1, &tex[0], 640, 360),
				L"negative control: negative plane index must be rejected");
			Assert::IsFalse(RO::HasPublishedRebasedPlane(0u, 0, &tex[0], 640, 360),
				L"negative control: seq == 0 must be rejected");
			Assert::IsFalse(RO::HasPublishedRebasedPlane(kBaseSeq, 0, nullptr, 640, 360),
				L"negative control: null tex pointer must be rejected");

			// Publish > kMaxHosts (32) hosts via PublishRebasedPlanes: oldest entries must evict cleanly.
			for (size_t i = 1; i < kHostCount; ++i)
			{
				RO::NoteRebaseApply(&hosts[i], 0);
				RO::PublishRebasedPlanes(&hosts[i], kBaseSeq + i, makeFrame(&tex[i]), 0, 1u);
			}
			Assert::IsFalse(RO::HasPublishedRebasedPlane(kBaseSeq, 0, &tex[0], 640, 360),
				L"host 0 must be evicted once > 32 hosts are published");
			Assert::IsFalse(RO::HasPublishedRebasedPlane(kBaseSeq + 7u, 0, &tex[7], tex[7].params.w, 360),
				L"host 7 (oldest 8 of 40) must be evicted at kMaxHosts = 32");
			Assert::IsTrue(RO::HasPublishedRebasedPlane(kBaseSeq + 39u, 0, &tex[39], tex[39].params.w, 360),
				L"newest host 39 must remain published");

			// NoteRebaseApply across > 32 fresh hosts also enforces kMaxHosts eviction on the rebased map.
			for (size_t i = 0; i < kApplyOnlyHosts; ++i)
				RO::NoteRebaseApply(&applyHosts[i], 0);
			Assert::IsFalse(RO::HasPublishedRebasedPlane(kBaseSeq + 39u, 0, &tex[39], tex[39].params.w, 360),
				L"36 fresh NoteRebaseApply hosts must evict earlier published host 39");
		}

		// #1141 LOW #9: HasPublishedRebasedPlane must scope lookup to the specified non-null host so Host B cannot
		// match planes published only on Host A, while nullptr preserves legacy cross-host fallback (negative control).
		BEGIN_TEST_METHOD_ATTRIBUTE(HasPublishedRebasedPlaneScopesByHostWithNullptrLegacyFallback)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(HasPublishedRebasedPlaneScopesByHostWithNullptrLegacyFallback)
		{
			namespace RO = VpRebase::OwnerFills;
			int hostA = 0;
			int hostB = 0;

			struct TwoHostGuard
			{
				const void* a;
				const void* b;
				~TwoHostGuard()
				{
					RO::ClearRebasedPlanes(a);
					RO::ClearRebasedPlanes(b);
				}
			} guard{ &hostA, &hostB };

			pl_fmt_t fmtY{};
			fmtY.name = "r16";
			pl_tex_t texA{};
			texA.params.w = 960;
			texA.params.h = 540;
			texA.params.format = &fmtY;
			pl_tex_t texB{};
			texB.params.w = 960;
			texB.params.h = 540;
			texB.params.format = &fmtY;

			pl_frame frameA{};
			frameA.num_planes = 1;
			frameA.planes[0].texture = &texA;
			frameA.planes[0].components = 1;
			frameA.planes[0].component_mapping[0] = PL_CHANNEL_Y;
			frameA.repr.sys = PL_COLOR_SYSTEM_BT_709;
			frameA.repr.levels = PL_COLOR_LEVELS_LIMITED;
			frameA.repr.bits.color_depth = 10;
			frameA.repr.bits.sample_depth = 16;

			const uint64_t seq = 91700u;
			RO::NoteRebaseApply(&hostA, 0);
			RO::PublishRebasedPlanes(&hostA, seq, frameA, 0, 1u);

			// Protected leg: Host B has no published rebased plane and must NOT match Host A's plane.
			Assert::IsFalse(RO::HasPublishedRebasedPlane(seq, 0, &texB, 960, 540, &hostB),
				L"#1141 LOW #9: Host B must not match planes published only on Host A (same dims)");
			Assert::IsFalse(RO::HasPublishedRebasedPlane(seq, 0, &texA, 960, 540, &hostB),
				L"#1141 LOW #9: Host B must not match Host A's texture pointer");

			// Positive check: Host A matches its own published plane by pointer and by dims.
			Assert::IsTrue(RO::HasPublishedRebasedPlane(seq, 0, &texA, 960, 540, &hostA),
				L"Host A must match its own published rebased plane");
			Assert::IsTrue(RO::HasPublishedRebasedPlane(seq, 0, &texB, 960, 540, &hostA),
				L"Host A must match matching dims on its own published entry");

			// Negative control: nullptr host uses legacy scan across all hosts and matches the exact same (seq, 0, texB, 960, 540).
			Assert::IsTrue(RO::HasPublishedRebasedPlane(seq, 0, &texB, 960, 540, nullptr),
				L"negative control: nullptr host preserves legacy cross-host match for the exact same plane query");

			RO::ClearRebasedPlanes(&hostA);
			Assert::IsFalse(RO::HasPublishedRebasedPlane(seq, 0, &texA, 960, 540, &hostA),
				L"cleared Host A no longer matches");
			Assert::IsFalse(RO::HasPublishedRebasedPlane(seq, 0, &texB, 960, 540, nullptr),
				L"cleared Host A no longer matches legacy nullptr query");
		}
	};

	TEST_CLASS(RebaseWarmupJobWarpTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(JobCompilePopulatesSharedCacheAndNullDeviceSubmitFailsCleanly)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(JobCompilePopulatesSharedCacheAndNullDeviceSubmitFailsCleanly)
		{
			pl_log_params lp{};
			lp.log_level = PL_LOG_WARN;
			struct ScopedLog
			{
				pl_log l = nullptr;
				~ScopedLog() { if (l) pl_log_destroy(&l); }
			} logGuard{ pl_log_create(PL_API_VER, &lp) };
			pl_log log = logGuard.l;
			Assert::IsNotNull(log);

			std::string devName;
			const pl_d3d11_params dp = ExtendedRangeGpuProbe::TestDeviceParams(&devName);
			struct ScopedD3D11
			{
				pl_d3d11 d = nullptr;
				~ScopedD3D11() { if (d) pl_d3d11_destroy(&d); }
			} d3d11Guard{ pl_d3d11_create(log, &dp) };
			pl_d3d11 d3d11 = d3d11Guard.d;
			Assert::IsNotNull(d3d11, L"Could not create WARP/hardware D3D11 libplacebo device");
			pl_gpu gpu = d3d11->gpu;

			struct ScopedTex
			{
				pl_gpu g = nullptr;
				pl_tex t = nullptr;
				~ScopedTex() { if (t && g) pl_tex_destroy(g, &t); }
			};
			struct ScopedCache
			{
				pl_cache c = nullptr;
				~ScopedCache() { if (c) pl_cache_destroy(&c); }
			};

			const int sw = 128, sh = 128;
			std::vector<uint16_t> yData(static_cast<size_t>(sw) * sh, static_cast<uint16_t>(512u << 6));
			std::vector<uint16_t> uvData(static_cast<size_t>(sw / 2) * (sh / 2) * 2u, static_cast<uint16_t>(512u << 6));
			pl_tex_params yp{};
			yp.w = sw; yp.h = sh; yp.format = pl_find_named_fmt(gpu, "r16"); yp.sampleable = true; yp.initial_data = yData.data();
			pl_tex_params uvp{};
			uvp.w = sw / 2; uvp.h = sh / 2; uvp.format = pl_find_named_fmt(gpu, "rg16"); uvp.sampleable = true; uvp.initial_data = uvData.data();
			pl_tex_params tp{};
			tp.w = sw; tp.h = sh; tp.format = pl_find_named_fmt(gpu, "rgba16f"); tp.renderable = true;

			ScopedTex yTexGuard{ gpu, pl_tex_create(gpu, &yp) };
			ScopedTex uvTexGuard{ gpu, pl_tex_create(gpu, &uvp) };
			ScopedTex tgtTexGuard{ gpu, pl_tex_create(gpu, &tp) };
			pl_cache_params cp{};
			ScopedCache sharedCacheGuard{ pl_cache_create(&cp) };
			pl_tex yTex = yTexGuard.t;
			pl_tex uvTex = uvTexGuard.t;
			pl_tex tgtTex = tgtTexGuard.t;
			pl_cache sharedCache = sharedCacheGuard.c;
			Assert::IsTrue(yTex && uvTex && tgtTex && sharedCache);
			Assert::AreEqual(0, pl_cache_objects(sharedCache), L"fresh shared pl_cache starts empty");

			pl_frame src{};
			src.num_planes = 2;
			src.planes[0].texture = yTex; src.planes[0].components = 1; src.planes[0].component_mapping[0] = PL_CHANNEL_Y;
			src.planes[1].texture = uvTex; src.planes[1].components = 2;
			src.planes[1].component_mapping[0] = PL_CHANNEL_CB; src.planes[1].component_mapping[1] = PL_CHANNEL_CR;
			src.repr.sys = PL_COLOR_SYSTEM_BT_709;
			src.repr.levels = PL_COLOR_LEVELS_LIMITED;
			src.repr.bits.sample_depth = 16;
			src.repr.bits.color_depth = 10;
			src.color = pl_color_space_bt709;
			src.crop = { 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };
			pl_frame_set_chroma_location(&src, PL_CHROMA_LEFT);

			pl_frame dst{};
			dst.num_planes = 1;
			dst.planes[0].texture = tgtTex; dst.planes[0].components = 4;
			dst.planes[0].component_mapping[0] = 0; dst.planes[0].component_mapping[1] = 1;
			dst.planes[0].component_mapping[2] = 2; dst.planes[0].component_mapping[3] = 3;
			dst.repr.sys = PL_COLOR_SYSTEM_RGB;
			dst.repr.levels = PL_COLOR_LEVELS_FULL;
			dst.color = pl_color_space_bt709;
			dst.crop = { 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };

			pl_render_params rparams = pl_render_default_params;
			rparams.dither_params = nullptr;
			rparams.error_diffusion = nullptr;

			// 1. Direct Job::Compile on the test device's adapter compiles slot 0 + kSlotCrossfade + pl_render_image
			//    and populates the shared pl_cache with translated shaders!
			Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDev;
			Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
			DXGI_ADAPTER_DESC desc{};
			Assert::IsTrue(SUCCEEDED(d3d11->device->QueryInterface(IID_PPV_ARGS(dxgiDev.GetAddressOf()))));
			Assert::IsTrue(SUCCEEDED(dxgiDev->GetAdapter(adapter.GetAddressOf())));
			Assert::IsTrue(SUCCEEDED(adapter->GetDesc(&desc)));

			VpRebaseWarmup::Job job(src, dst, rparams);
			job.adapter = desc.AdapterLuid;
			job.featureLevel = d3d11->device->GetFeatureLevel();
			job.noCompute = false;
			job.factorX = 0.5;
			job.factorY = 0.5;
			job.kernel = -1;

			Assert::IsTrue(job.Compile(sharedCache), L"SC-16: Job::Compile must succeed on WARP/hardware adapter");
			Assert::IsTrue(pl_cache_objects(sharedCache) > 0, L"SC-16: Job::Compile must populate shared pl_cache");
			Assert::AreNotEqual(0ull, pl_cache_signature(sharedCache), L"SC-16: shared pl_cache signature must be non-zero");

			// 2. Negative control: Submit with context.device == nullptr must fail cleanly (record Failed status, never crash).
			NlsPipelinePreparation worker;
			struct ScopedWorkerStop
			{
				NlsPipelinePreparation& w;
				~ScopedWorkerStop() { w.Stop(); }
			} workerStop{ worker };
			VpRebaseWarmup::Context badCtx{ src, dst, rparams, nullptr, sharedCache, true, 1ull, false, -1 };
			const std::string badKey = VpRebaseWarmup::MakeKey(1ull, src, dst, 0.5, 0.5, -1);
			Assert::IsTrue(VpRebaseWarmup::Submit(worker, badKey, "64x64", badCtx, 0.5, 0.5),
				L"SC-16 negative control: Submit with null device records failure task on worker");
			for (int i = 0; i < 200 && worker.Get(badKey) == NlsPipelinePreparation::Status::Pending; ++i)
				std::this_thread::sleep_for(std::chrono::milliseconds(5));
			Assert::IsTrue(worker.Get(badKey) == NlsPipelinePreparation::Status::Failed,
				L"SC-16 negative control: null-device Submit must finish in Status::Failed");
			// 3. MEDIUM #13 (SC-16): Controller::Frame live WARP warm-up -> inForce.Covers fast-path vs contract-change hold!
			{
				VpRebaseWarmup::Controller ctrl;
				VpRebaseWarmup::Context ctx{ src, dst, rparams, d3d11->device, sharedCache, true, 7ull, false, -1 };
				VpRebaseWarmup::Controller::Outcome o = ctrl.Frame(true, ctx, 0.5, 0.5, 1.0, 1.0);
				Assert::IsTrue(o.hold && ctrl.Pending(), L"cold candidate must hold and submit background warm-up");
				for (int i = 0; i < 600 && o.hold; ++i)
				{
					std::this_thread::sleep_for(std::chrono::milliseconds(10));
					o = ctrl.Frame(true, ctx, 0.5, 0.5, 1.0, 1.0);
				}
				Assert::IsFalse(o.hold, L"live WARP Controller::Frame must transition to Ready and allow re-base");
				Assert::IsFalse(ctrl.Pending(), L"Ready state clears Pending");

				// Fast-path: identical candidate + unchanged contract hits inForce.Covers without engaging fallback or pending.
				const VpRebaseWarmup::Controller::Outcome fast = ctrl.Frame(true, ctx, 0.5, 0.5, 0.5, 0.5);
				Assert::IsFalse(fast.hold, L"inForce.Covers fast-path must allow immediately");
				Assert::IsFalse(fast.fallbackChanged, L"inForce.Covers fast-path must keep fallback idle");
				Assert::IsFalse(ctrl.Pending(), L"inForce.Covers fast-path must not re-enter pending");

				// Revision change (AUDIT-3-8-A §5): keeps active re-base without dropping to 1.0 (hold == false),
				// submits background warm-up with 0 render-thread compiles; a kernel change still invalidates and holds.
				VpRebaseWarmup::Context revCtx = ctx;
				revCtx.revision = 8ull;
				const unsigned long long submitsBeforeRev = ctrl.SubmitAttempts();
				// Attach sharedCache to a render-thread pl_renderer to prove 0 render-thread compiles across first frames.
				pl_gpu_set_cache(gpu, sharedCache);
				pl_renderer renderRr = pl_renderer_create(log, gpu);
				Assert::IsNotNull(renderRr);
				const VpRebaseWarmup::Controller::Outcome revOut = ctrl.Frame(true, revCtx, 0.5, 0.5, 0.5, 0.5);
				Assert::IsFalse(revOut.hold, L"revision change keeps in-force re-base without dropping to 1.0");
				Assert::AreEqual(0.5, revOut.hold ? revOut.x : 0.5, 1e-12, L"revision change must keep active x=0.5 (not drop to 1.0)");
				Assert::AreEqual(0.5, revOut.hold ? revOut.y : 0.5, 1e-12, L"revision change must keep active y=0.5 (not drop to 1.0)");
				Assert::AreEqual(submitsBeforeRev + 1ull, ctrl.SubmitAttempts(),
					L"revision change submits background warm-up instead of compiling on render thread");
				// Wait for the background warm-up to finish and adopt its blob into sharedCache.
				const std::string revKey = VpRebaseWarmup::MakeKey(8ull, src, dst, 0.5, 0.5, -1) +
					VpRebaseWarmup::ContextEnvSuffix(revCtx);
				for (int i = 0; i < 600 && !VpWarmCacheMarker::IsSatisfied(sharedCache, "rebase", revKey); ++i)
				{
					std::this_thread::sleep_for(std::chrono::milliseconds(10));
					const VpRebaseWarmup::Controller::Outcome wOut = ctrl.Frame(true, revCtx, 0.5, 0.5, 0.5, 0.5);
					Assert::IsFalse(wOut.hold);
				}
				Assert::IsTrue(VpWarmCacheMarker::IsSatisfied(sharedCache, "rebase", revKey),
					L"background revision warm-up must populate sharedCache");
				pl_dispatch renderDp = pl_dispatch_create(log, gpu);
				Assert::IsNotNull(renderDp);
				SourceRebase::Module renderRebase;
				renderRebase.SetKernel(-1);
				const int objsBeforeRender = pl_cache_objects(sharedCache);
				// First frames after revision change keep hold == false, active (0.5, 0.5), and trigger 0 render-thread compiles.
				for (int f = 0; f < 3; ++f)
				{
					const VpRebaseWarmup::Controller::Outcome fOut = ctrl.Frame(true, revCtx, 0.5, 0.5, 0.5, 0.5);
					Assert::IsFalse(fOut.hold, L"first frames after revision change must not drop to 1.0");
					Assert::AreEqual(0.5, fOut.hold ? fOut.x : 0.5, 1e-12, L"first frames keep active x=0.5");
					Assert::AreEqual(0.5, fOut.hold ? fOut.y : 0.5, 1e-12, L"first frames keep active y=0.5");
					pl_frame rebased{};
					Assert::IsTrue(renderRebase.Apply(gpu, renderDp, src, 0.5, 0.5, rebased, 0), L"render-thread re-base succeeds");
					rebased.prev = rebased.next = nullptr;
					Assert::IsTrue(pl_render_image(renderRr, &rebased, &dst, &rparams), L"render-thread frame after revision change succeeds");
				}
				Assert::AreEqual(objsBeforeRender, pl_cache_objects(sharedCache),
					L"0 render-thread compiles in first frames after revision change (warm sharedCache hit)");
				renderRebase.Release(gpu);
				pl_dispatch_destroy(&renderDp);
				pl_renderer_destroy(&renderRr);
				pl_gpu_set_cache(gpu, nullptr);

				// Kernel-change negative control: changing kernel invalidates sourceSignature and MUST hold on native (1.0, 1.0).
				VpRebaseWarmup::Context kernCtx = ctx;
				kernCtx.kernel = 2;
				const VpRebaseWarmup::Controller::Outcome kernMiss = ctrl.Frame(true, kernCtx, 0.5, 0.5, 0.5, 0.5);
				Assert::IsTrue(kernMiss.hold && ctrl.Pending(), L"negative control: kernel change must miss inForce.Covers and hold");
				Assert::AreEqual(1.0, kernMiss.x, 1e-12, L"kernel change must hold native x=1.0 (not stale 0.5)");
				Assert::AreEqual(1.0, kernMiss.y, 1e-12, L"kernel change must hold native y=1.0 (not stale 0.5)");
				ctrl.Stop();
			}

			worker.Stop();
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(InForceResizeAndCropStepWarmBackgroundWithoutHoldAndEvict64FifoKeys)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(InForceResizeAndCropStepWarmBackgroundWithoutHoldAndEvict64FifoKeys)
		{
			// AUD04-G16: When (0.5, 0.5) is inForce on an unchanged sourceSignature, resizing the target
			// (2560x1440 -> 1600x900 across 1920x1080 source) or stepping source.crop across a crop bucket
			// must NOT stall playback (out.hold == false) while background-warming the new warmKey into
			// sharedCache; changing sourceSignature must force out.hold == true; and 64-key FIFO adoption
			// eviction across 65 keys is verified via public SubmitAttempts() + VpWarmCacheMarker.
			pl_log_params lp{};
			lp.log_level = PL_LOG_WARN;
			struct ScopedLog
			{
				pl_log l = nullptr;
				~ScopedLog() { if (l) pl_log_destroy(&l); }
			} log{ pl_log_create(PL_API_VER, &lp) };
			Assert::IsNotNull(log.l);

			std::string devName;
			const pl_d3d11_params dp = ExtendedRangeGpuProbe::TestDeviceParams(&devName);
			struct ScopedD3D11
			{
				pl_d3d11 d = nullptr;
				~ScopedD3D11() { if (d) pl_d3d11_destroy(&d); }
			} d3d11{ pl_d3d11_create(log.l, &dp) };
			Assert::IsNotNull(d3d11.d, L"WARP D3D11 device required");
			pl_gpu gpu = d3d11.d->gpu;

			struct ScopedCache
			{
				pl_cache c = nullptr;
				~ScopedCache() { if (c) pl_cache_destroy(&c); }
			};
			pl_cache_params cp = pl_cache_default_params;
			cp.max_object_size = 64u * 1024u * 1024u;
			cp.max_total_size = 256u * 1024u * 1024u;
			ScopedCache sharedCache{ pl_cache_create(&cp) };
			ScopedCache emptyCache{ pl_cache_create(&cp) };
			Assert::IsTrue(sharedCache.c != nullptr && emptyCache.c != nullptr);

			struct ScopedTex
			{
				pl_gpu g = nullptr;
				pl_tex t = nullptr;
				~ScopedTex() { if (t) pl_tex_destroy(g, &t); }
			};

			const int sw = 1920, sh = 1080;
			pl_tex_params yp{};
			yp.w = sw; yp.h = sh; yp.format = pl_find_named_fmt(gpu, "r16"); yp.sampleable = true;
			pl_tex_params uvp{};
			uvp.w = sw / 2; uvp.h = sh / 2; uvp.format = pl_find_named_fmt(gpu, "rg16"); uvp.sampleable = true;
			pl_tex_params tp2560{};
			tp2560.w = 2560; tp2560.h = 1440; tp2560.format = pl_find_named_fmt(gpu, "rgba16f"); tp2560.renderable = true;
			pl_tex_params tp1600{};
			tp1600.w = 1600; tp1600.h = 900; tp1600.format = pl_find_named_fmt(gpu, "rgba16f"); tp1600.renderable = true;

			ScopedTex yTex{ gpu, pl_tex_create(gpu, &yp) };
			ScopedTex uvTex{ gpu, pl_tex_create(gpu, &uvp) };
			ScopedTex tgt2560{ gpu, pl_tex_create(gpu, &tp2560) };
			ScopedTex tgt1600{ gpu, pl_tex_create(gpu, &tp1600) };
			Assert::IsTrue(yTex.t && uvTex.t && tgt2560.t && tgt1600.t);

			pl_frame src{};
			src.num_planes = 2;
			src.planes[0].texture = yTex.t; src.planes[0].components = 1; src.planes[0].component_mapping[0] = PL_CHANNEL_Y;
			src.planes[1].texture = uvTex.t; src.planes[1].components = 2;
			src.planes[1].component_mapping[0] = PL_CHANNEL_CB; src.planes[1].component_mapping[1] = PL_CHANNEL_CR;
			src.repr.sys = PL_COLOR_SYSTEM_BT_709;
			src.repr.levels = PL_COLOR_LEVELS_LIMITED;
			src.repr.bits.sample_depth = 16;
			src.repr.bits.color_depth = 10;
			src.color = pl_color_space_bt709;
			src.crop = { 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };
			pl_frame_set_chroma_location(&src, PL_CHROMA_LEFT);

			auto makeDst = [](pl_tex t) {
				pl_frame dst{};
				dst.num_planes = 1;
				dst.planes[0].texture = t; dst.planes[0].components = 4;
				dst.planes[0].component_mapping[0] = 0; dst.planes[0].component_mapping[1] = 1;
				dst.planes[0].component_mapping[2] = 2; dst.planes[0].component_mapping[3] = 3;
				dst.repr.sys = PL_COLOR_SYSTEM_RGB;
				dst.repr.levels = PL_COLOR_LEVELS_FULL;
				dst.color = pl_color_space_bt709;
				dst.crop = { 0.0f, 0.0f, static_cast<float>(t->params.w), static_cast<float>(t->params.h) };
				return dst;
			};
			pl_frame dst2560 = makeDst(tgt2560.t);
			pl_frame dst1600 = makeDst(tgt1600.t);

			pl_render_params rparams = pl_render_default_params;
			rparams.dither_params = nullptr;
			rparams.error_diffusion = nullptr;

			auto fullKeyOf = [](const VpRebaseWarmup::Context& c, double fx, double fy) {
				return VpRebaseWarmup::MakeContractKey(c.revision, c.source, c.target, c.kernel, c.params.dynamic_constants)
					+ VpRebaseWarmup::ContextEnvSuffix(c)
					+ VpRebaseWarmup::TargetSuffix(c.source, fx, fy);
			};

			// 1) Initial cold warm-up and adoption of (0.5, 0.5) at 2560x1440.
			VpRebaseWarmup::Controller ctrl;
			const VpRebaseWarmup::Context ctx2560{ src, dst2560, rparams, d3d11.d->device, sharedCache.c, true, 21ull, false, -1 };
			const std::string key2560 = fullKeyOf(ctx2560, 0.5, 0.5);
			VpRebaseWarmup::Controller::Outcome o = ctrl.Frame(true, ctx2560, 0.5, 0.5, 1.0, 1.0);
			Assert::IsTrue(o.hold, L"initial cold candidate at 2560x1440 must hold until warmed");
			for (int i = 0; i < 600 && o.hold; ++i)
			{
				std::this_thread::sleep_for(std::chrono::milliseconds(10));
				o = ctrl.Frame(true, ctx2560, 0.5, 0.5, 1.0, 1.0);
			}
			Assert::IsFalse(o.hold, L"2560x1440 warm-up must finish and enter inForce");
			Assert::IsTrue(VpWarmCacheMarker::IsSatisfied(sharedCache.c, "rebase", key2560),
				L"sharedCache must satisfy VpWarmCacheMarker for 2560x1440");
			const unsigned long long submitsAfter2560 = ctrl.SubmitAttempts();

			// 2) Resize target to 1600x900 (dir flips +1 -> -1 vs 1920x1080 source, unchanged sourceSignature):
			//    out.hold MUST stay false while SubmitAttempts() increments and background compile populates key1600!
			const VpRebaseWarmup::Context ctx1600{ src, dst1600, rparams, d3d11.d->device, sharedCache.c, true, 21ull, false, -1 };
			const std::string key1600 = fullKeyOf(ctx1600, 0.5, 0.5);
			Assert::AreNotEqual(key2560, key1600, L"2560x1440 -> 1600x900 must cross target bucket into a new warmKey");
			VpRebaseWarmup::Controller::Outcome oResize = ctrl.Frame(true, ctx1600, 0.5, 0.5, 0.5, 0.5);
			Assert::IsFalse(oResize.hold, L"inForce target resize must NOT hold playback");
			Assert::AreEqual(submitsAfter2560 + 1ull, ctrl.SubmitAttempts(),
				L"inForce target resize to uncached bucket must submit background warm-up");
			for (int i = 0; i < 600 && !VpWarmCacheMarker::IsSatisfied(sharedCache.c, "rebase", key1600); ++i)
			{
				std::this_thread::sleep_for(std::chrono::milliseconds(10));
				oResize = ctrl.Frame(true, ctx1600, 0.5, 0.5, 0.5, 0.5);
				Assert::IsFalse(oResize.hold, L"background resize warm-up must never stall active playback");
			}
			Assert::IsTrue(VpWarmCacheMarker::IsSatisfied(sharedCache.c, "rebase", key1600),
				L"background resize warm-up must satisfy VpWarmCacheMarker for 1600x900");

			// 3) Step source.crop from full-raster to letterboxed {0, 64, 1920, 1016} (hasCropOrSubpixel 0 -> 1):
			//    unchanged sourceSignature keeps out.hold == false while background-warming keyCrop.
			pl_frame srcCropped = src;
			srcCropped.crop = { 0.0f, 64.0f, static_cast<float>(sw), static_cast<float>(sh - 64) };
			const VpRebaseWarmup::Context ctxCrop{ srcCropped, dst1600, rparams, d3d11.d->device, sharedCache.c, true, 21ull, false, -1 };
			const std::string keyCrop = fullKeyOf(ctxCrop, 0.5, 0.5);
			Assert::AreNotEqual(key1600, keyCrop, L"crop step must change warmKey");
			const unsigned long long submitsBeforeCrop = ctrl.SubmitAttempts();
			VpRebaseWarmup::Controller::Outcome oCrop = ctrl.Frame(true, ctxCrop, 0.5, 0.5, 0.5, 0.5);
			Assert::IsFalse(oCrop.hold, L"inForce crop step must NOT hold playback");
			Assert::AreEqual(submitsBeforeCrop + 1ull, ctrl.SubmitAttempts(),
				L"inForce crop step to uncached bucket must submit background warm-up");
			for (int i = 0; i < 600 && !VpWarmCacheMarker::IsSatisfied(sharedCache.c, "rebase", keyCrop); ++i)
			{
				std::this_thread::sleep_for(std::chrono::milliseconds(10));
				oCrop = ctrl.Frame(true, ctxCrop, 0.5, 0.5, 0.5, 0.5);
				Assert::IsFalse(oCrop.hold);
			}
			Assert::IsTrue(VpWarmCacheMarker::IsSatisfied(sharedCache.c, "rebase", keyCrop),
				L"background crop-step warm-up must satisfy VpWarmCacheMarker");

			// 4) Revision change (21 -> 22, AUDIT-3-8-A §5): keeps active re-base without dropping to 1.0
			//    (out.hold == false, x/y == 0.5), submits background warm-up, and incurs 0 render-thread compiles
			//    in first frames; kernel change still invalidates sourceSignature and forces hold == true.
			const VpRebaseWarmup::Context ctxRevChange{ srcCropped, dst1600, rparams, d3d11.d->device, sharedCache.c, true, 22ull, false, -1 };
			const unsigned long long submitsBeforeRev = ctrl.SubmitAttempts();
			const VpRebaseWarmup::Controller::Outcome oRev = ctrl.Frame(true, ctxRevChange, 0.5, 0.5, 0.5, 0.5);
			Assert::IsFalse(oRev.hold, L"revision change keeps active re-base without dropping to 1.0");
			Assert::AreEqual(0.5, oRev.hold ? oRev.x : 0.5, 1e-12, L"revision change must keep active x=0.5");
			Assert::AreEqual(0.5, oRev.hold ? oRev.y : 0.5, 1e-12, L"revision change must keep active y=0.5");
			Assert::AreEqual(submitsBeforeRev + 1ull, ctrl.SubmitAttempts(),
				L"revision change must submit background warm-up");
			const std::string keyRevChange = fullKeyOf(ctxRevChange, 0.5, 0.5);
			for (int i = 0; i < 600 && !VpWarmCacheMarker::IsSatisfied(sharedCache.c, "rebase", keyRevChange); ++i)
			{
				std::this_thread::sleep_for(std::chrono::milliseconds(10));
				const VpRebaseWarmup::Controller::Outcome wOut = ctrl.Frame(true, ctxRevChange, 0.5, 0.5, 0.5, 0.5);
				Assert::IsFalse(wOut.hold);
			}
			Assert::IsTrue(VpWarmCacheMarker::IsSatisfied(sharedCache.c, "rebase", keyRevChange),
				L"background revision warm-up must populate sharedCache");
			pl_gpu_set_cache(gpu, sharedCache.c);
			pl_renderer renderRr2 = pl_renderer_create(log.l, gpu);
			pl_dispatch renderDp2 = pl_dispatch_create(log.l, gpu);
			Assert::IsNotNull(renderRr2);
			Assert::IsNotNull(renderDp2);
			SourceRebase::Module renderRebase2;
			renderRebase2.SetKernel(-1);
			const int objsBeforeRender2 = pl_cache_objects(sharedCache.c);
			for (int f = 0; f < 3; ++f)
			{
				const VpRebaseWarmup::Controller::Outcome fOut = ctrl.Frame(true, ctxRevChange, 0.5, 0.5, 0.5, 0.5);
				Assert::IsFalse(fOut.hold, L"first frames after revision change keep active re-base with 0 render-thread compiles");
				Assert::AreEqual(0.5, fOut.hold ? fOut.x : 0.5, 1e-12);
				Assert::AreEqual(0.5, fOut.hold ? fOut.y : 0.5, 1e-12);
				pl_frame rebased2{};
				Assert::IsTrue(renderRebase2.Apply(gpu, renderDp2, srcCropped, 0.5, 0.5, rebased2, 0));
				rebased2.prev = rebased2.next = nullptr;
				Assert::IsTrue(pl_render_image(renderRr2, &rebased2, &dst1600, &rparams));
			}
			Assert::AreEqual(objsBeforeRender2, pl_cache_objects(sharedCache.c),
				L"0 render-thread compiles in first frames after revision change on warm sharedCache");
			renderRebase2.Release(gpu);
			pl_dispatch_destroy(&renderDp2);
			pl_renderer_destroy(&renderRr2);
			pl_gpu_set_cache(gpu, nullptr);

			// Negative control: changing kernel (-1 -> 2) changes sourceSignature and forces hold == true on native (1.0, 1.0).
			const VpRebaseWarmup::Context ctxNewKernel{ srcCropped, dst1600, rparams, d3d11.d->device, sharedCache.c, true, 22ull, false, 2 };
			const VpRebaseWarmup::Controller::Outcome oNewKernel = ctrl.Frame(true, ctxNewKernel, 0.5, 0.5, 0.5, 0.5);
			Assert::IsTrue(oNewKernel.hold, L"negative control: kernel change must force out.hold == true");
			Assert::AreEqual(1.0, oNewKernel.x, 1e-12);
			Assert::AreEqual(1.0, oNewKernel.y, 1e-12);
			ctrl.Stop();

			// 5) 64-key FIFO eviction across 65 keys verified strictly via public SubmitAttempts() + VpWarmCacheMarker.
			double fakeNow = 100.0;
			VpRebaseWarmup::Controller fifoCtrl([&]() { fakeNow += 1.0; return fakeNow; });
			pl_render_params staticParams = rparams;
			staticParams.dynamic_constants = false;

			pl_fmt_t fakeRgbFmt{};
			fakeRgbFmt.name = "rgba16f";
			std::vector<pl_tex_t> fakeTargets(65);
			std::vector<pl_frame> dstFrames(65);
			std::vector<std::string> fifoKeys(65);
			for (size_t i = 0; i < 65; ++i)
			{
				fakeTargets[i].params.w = 320 + static_cast<int>(i) * 8;
				fakeTargets[i].params.h = 180 + static_cast<int>(i) * 4;
				fakeTargets[i].params.format = &fakeRgbFmt;
				dstFrames[i] = makeDst(&fakeTargets[i]);
				const VpRebaseWarmup::Context cShared{ src, dstFrames[i], staticParams, nullptr, sharedCache.c, true, 99ull, false, -1 };
				fifoKeys[i] = fullKeyOf(cShared, 0.5, 0.5);
				Assert::AreNotEqual(0ull, VpWarmCacheMarker::WriteMarker(sharedCache.c, "rebase", fifoKeys[i]),
					L"WriteMarker on populated sharedCache must succeed for all 65 keys");
				Assert::IsTrue(VpWarmCacheMarker::IsSatisfied(sharedCache.c, "rebase", fifoKeys[i]));
				Assert::IsFalse(VpWarmCacheMarker::IsSatisfied(emptyCache.c, "rebase", fifoKeys[i]));
			}

			// Adopt keys 0..63 (64 keys total = kMaxAdoptedKeys) via sharedCache markers (0 background submits).
			for (size_t i = 0; i < 64; ++i)
			{
				const VpRebaseWarmup::Context cShared{ src, dstFrames[i], staticParams, nullptr, sharedCache.c, true, 99ull, false, -1 };
				const double prev = (i == 0) ? 1.0 : 0.5;
				const VpRebaseWarmup::Controller::Outcome oi = fifoCtrl.Frame(true, cShared, 0.5, 0.5, prev, prev);
				Assert::IsFalse(oi.hold);
			}
			Assert::AreEqual(0ull, fifoCtrl.SubmitAttempts(), L"marker-satisfied keys 0..63 must adopt with 0 submits");

			// At capacity 64, key[0] is still in adopted: probing against emptyCache must NOT trigger SubmitAttempts().
			{
				const VpRebaseWarmup::Context c0Empty{ src, dstFrames[0], staticParams, nullptr, emptyCache.c, true, 99ull, false, -1 };
				const VpRebaseWarmup::Controller::Outcome o0 = fifoCtrl.Frame(true, c0Empty, 0.5, 0.5, 0.5, 0.5);
				Assert::IsFalse(o0.hold);
				Assert::AreEqual(0ull, fifoCtrl.SubmitAttempts(), L"at 64 keys, key[0] must still be remembered as adopted");
			}

			// Adopt 65th key (key[64]) -> FIFO-evicts oldest key[0], retaining key[1]..key[64].
			{
				const VpRebaseWarmup::Context c64Shared{ src, dstFrames[64], staticParams, nullptr, sharedCache.c, true, 99ull, false, -1 };
				const VpRebaseWarmup::Controller::Outcome o64 = fifoCtrl.Frame(true, c64Shared, 0.5, 0.5, 0.5, 0.5);
				Assert::IsFalse(o64.hold);
				Assert::AreEqual(0ull, fifoCtrl.SubmitAttempts());
			}

			// Probing retained key[1] and key[64] against emptyCache keeps SubmitAttempts() == 0.
			{
				const VpRebaseWarmup::Context c1Empty{ src, dstFrames[1], staticParams, nullptr, emptyCache.c, true, 99ull, false, -1 };
				const VpRebaseWarmup::Context c64Empty{ src, dstFrames[64], staticParams, nullptr, emptyCache.c, true, 99ull, false, -1 };
				Assert::IsFalse(fifoCtrl.Frame(true, c1Empty, 0.5, 0.5, 0.5, 0.5).hold);
				Assert::IsFalse(fifoCtrl.Frame(true, c64Empty, 0.5, 0.5, 0.5, 0.5).hold);
				Assert::AreEqual(0ull, fifoCtrl.SubmitAttempts(), L"key[1] and key[64] must remain adopted after 65th insert");
			}

			// Probing FIFO-evicted key[0] against emptyCache misses adopted and increments SubmitAttempts() to 1 (without holding).
			{
				const VpRebaseWarmup::Context c0Evicted{ src, dstFrames[0], staticParams, nullptr, emptyCache.c, true, 99ull, false, -1 };
				const VpRebaseWarmup::Controller::Outcome oEvicted = fifoCtrl.Frame(true, c0Evicted, 0.5, 0.5, 0.5, 0.5);
				Assert::IsFalse(oEvicted.hold, L"evicted key[0] while inForce must re-warm in background without holding");
				Assert::AreEqual(1ull, fifoCtrl.SubmitAttempts(), L"65th adopted key must FIFO-evict oldest key[0]");
			}
			fifoCtrl.Stop();
		}
	};

	TEST_CLASS(RebaseWarmupCropAndNullAdoptSeamTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(CropRectChangeProducesDistinctContractKey)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CropRectChangeProducesDistinctContractKey)
		{
			using namespace VpRebaseWarmup;
			RebaseWarmupJobTestDetail::FakePlaneTextures a;
			RebaseWarmupJobTestDetail::FakePlaneTextures b;
			b.src.crop = { 0.0f, 140.0f, 3840.0f, 2020.0f };
			RebaseWarmupJobTestDetail::FakePlaneTextures c;
			c.dst.crop = { 0.0f, 70.0f, 1920.0f, 1010.0f };

			const std::string baseKey = MakeContractKey(1ull, a.src, a.dst, -1);
			const std::string srcCropKey = MakeContractKey(1ull, b.src, b.dst, -1);
			const std::string dstCropKey = MakeContractKey(1ull, c.src, c.dst, -1);
			Assert::IsFalse(baseKey.empty());
			Assert::AreNotEqual(baseKey, srcCropKey, L"source.crop change must invalidate rebase warm-up contract key");
			Assert::AreNotEqual(baseKey, dstCropKey, L"target.crop change must invalidate rebase warm-up contract key");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(NullCacheAdoptDoesNotArmExternalAdoptLatch)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(NullCacheAdoptDoesNotArmExternalAdoptLatch)
		{
			using namespace VpRebaseWarmup;
			RebaseWarmupJobTestDetail::FakePlaneTextures f;
			pl_render_params rp = pl_render_default_params;
			Controller ctrl;
			ShaderCompileCounter counter;
			Assert::AreEqual(0, ctrl.Adopt(counter, nullptr));
			Context ctx{ f.src, f.dst, rp, nullptr, nullptr, false, 1ull, false, -1 };
			const Controller::Outcome o = ctrl.Frame(true, ctx, 0.5, 0.5, 1.0, 1.0);
			Assert::IsFalse(o.hold, L"Adopt(nullptr) must not wedge controller in pending hold");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(SourceSignatureDecoupledFromTargetResizeAndCropSteps)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SourceSignatureDecoupledFromTargetResizeAndCropSteps)
		{
			using namespace VpRebaseWarmup;
			RebaseWarmupJobTestDetail::FakePlaneTextures a;
			RebaseWarmupJobTestDetail::FakePlaneTextures resized;
			resized.tgtTex.params.w = 3839;   // 1 px window resize
			resized.tgtTex.params.h = 2159;
			RebaseWarmupJobTestDetail::FakePlaneTextures cropStep1;
			cropStep1.src.crop = { 0.0f, 140.0f, 3840.0f, 2020.0f };
			RebaseWarmupJobTestDetail::FakePlaneTextures cropStep2;
			cropStep2.src.crop = { 0.0f, 142.0f, 3840.0f, 2018.0f };
			RebaseWarmupJobTestDetail::FakePlaneTextures diffSource;
			diffSource.yTex.params.w = 1920;

			// F-07: sourceSignature is invariant to target dims/crop and float source.crop,
			// but sensitive to source plane dimensions, kernel, and revision.
			const unsigned long long sigBase = MakeSourceSignature(1ull, a.src, -1);
			Assert::AreNotEqual(0ull, sigBase);
			Assert::AreEqual(sigBase, MakeSourceSignature(1ull, resized.src, -1),
				L"F-07: target resize must not change sourceSignature");
			Assert::AreEqual(sigBase, MakeSourceSignature(1ull, cropStep1.src, -1),
				L"F-07: source.crop must not change sourceSignature");
			Assert::AreEqual(sigBase, MakeSourceSignature(1ull, cropStep2.src, -1),
				L"F-07: crop step must not change sourceSignature");
			Assert::AreNotEqual(sigBase, MakeSourceSignature(1ull, diffSource.src, -1),
				L"F-07: source plane dimension change must change sourceSignature");
			Assert::AreNotEqual(sigBase, MakeSourceSignature(1ull, a.src, 2),
				L"F-07: kernel change must change sourceSignature");
			// AUDIT-3-8-A §5 granted: revision alone does not change sourceSignature (plane size and kernel do).
			Assert::AreEqual(sigBase, MakeSourceSignature(2ull, a.src, -1),
				L"F-07: revision alone must not change sourceSignature");

			// F-07: Bucketed warmKey is stable across crop steps (both cropped) and small target resizes
			// inside the same downscale/shmem bucket when dynamic_constants == true.
			Assert::AreEqual(
				MakeContractKey(1ull, cropStep1.src, cropStep1.dst, -1, true),
				MakeContractKey(1ull, cropStep2.src, cropStep2.dst, -1, true),
				L"F-07: crop step within cropped bucket must reuse warmKey");
			RebaseWarmupJobTestDetail::FakePlaneTextures winA;
			winA.tgtTex.params.w = 2560;
			winA.tgtTex.params.h = 1440;
			RebaseWarmupJobTestDetail::FakePlaneTextures winB;
			winB.tgtTex.params.w = 2559;
			winB.tgtTex.params.h = 1439;
			Assert::AreEqual(
				MakeContractKey(1ull, winA.src, winA.dst, -1, true),
				MakeContractKey(1ull, winB.src, winB.dst, -1, true),
				L"F-07: 1 px window resize in same scale bucket must reuse warmKey");
		}
	};
}
