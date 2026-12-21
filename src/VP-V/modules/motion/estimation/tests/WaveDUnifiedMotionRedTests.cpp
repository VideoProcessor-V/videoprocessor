// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Wave D (Pack #1 + #1B) Unified Motion Seam — Independent Red-Team CPU + GPU WARP Suite.
// Verifies with non-circular ground truth and mandatory in-test negative controls:
//   T1 (Cpu):     Pure C++14 MotionSampleMeta + FlowToField.h anisotropic .w FB scaling, -1.0f sentinel, and distinct failure reasons
//   T2 (Cpu):     Off-thread FlowExtras backward CostWeights + FbError precompute (0 render-thread recomputes on BOTH shared & Flow::camera)
//   T3 (Cpu):     VerifiedField::matcherSlot + IMatcherView::SnapSubFieldAt/SnapCameraAt multi-slot isolation (never aliasing slot 0)
//   T4 (GpuWarp): TdFlowBridge canonical key, NaN rejection, hit/miss, FieldEra, any-thread MarkDirty, UploadCpuFallback invalidation,
//                 2-slot VRAM accounting, kUserTemporalDetail-only VRAM shedding (negative control: kUserMotionMatcher shed does NOT shed),
//                 and ownerGpu mismatch safe teardown
//   T5 (GpuWarp): -1.0f unmeasured FB sentinel CPU + GPU Pass 1A parity (does NOT trip NonFiniteClosure, does NOT claim lockedInterior;
//                 negative control: NaN in fbErrorPx MUST trip NonFiniteClosure)
//   T6 (GpuWarp): kShaderPackMotionAtlasBody P3 .w non-FB safety, P2 .w FB propagation + rebase scaling, u_prev_is_fwd !found fail-closed,
//                 and asymmetric occluder true-backward vs forward-invert proof
#ifndef NOMINMAX
#define NOMINMAX
#endif
// Include pure C++14 MotionSampleMeta.h FIRST before CppUnitTest / libplacebo / Windows headers to prove header purity.
#include <VP-V/modules/motion/estimation/MotionSampleMeta.h>

#include "CppUnitTest.h"

#include <VP-V/modules/motion/estimation/FlowToField.h>
#include <VP-V/modules/motion/estimation/MotionAheadProducer.h>
#include <VP-V/modules/motion/estimation/OpticalFlowTrust.h>
#include <VP-V/modules/motion/estimation/VectorEngine.h>
#include <VP-V/modules/repair/temporal_detail/host/TdFlowBridge.h>
#include <VP-V/modules/repair/temporal_detail/host/TdHostInternal.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Gpu.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ReferenceEngine.h>
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>
#include <VP-V/tests/support/SharedTestPlCache.h>

#include <libplacebo/d3d11.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/log.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
namespace WaveDUnifiedMotionRedNs
{
	struct WarpCtx
	{
		std::string capturedLog;
		pl_log log = nullptr;
		pl_d3d11 d3d11 = nullptr;
		pl_gpu gpu = nullptr;
		pl_dispatch dispatch = nullptr;

		static void OnPlLog(void* priv, enum pl_log_level level, const char* msg)
		{
			auto* out = static_cast<std::string*>(priv);
			if (out && msg && level <= PL_LOG_WARN)
			{
				if (std::strstr(msg, "Spent ") != nullptr && std::strstr(msg, "(slow!)") != nullptr)
					return;
				out->append(msg);
				out->push_back('\n');
			}
		}

		WarpCtx()
		{
			pl_log_params lp = pl_log_default_params;
			lp.log_level = PL_LOG_WARN;
			lp.log_cb = &OnPlLog;
			lp.log_priv = &capturedLog;
			log = pl_log_create(PL_API_VER, &lp);
			if (!log) return;
			const pl_d3d11_params dp = ExtendedRangeGpuProbe::TestDeviceParams();
			d3d11 = ::vpv::tests::AttachSharedTestPlCacheOnCreate(pl_d3d11_create(log, &dp));
			if (!d3d11) return;
			gpu = d3d11->gpu;
			if (!gpu) return;
			dispatch = pl_dispatch_create(log, gpu);
		}

		~WarpCtx()
		{
			if (dispatch) pl_dispatch_destroy(&dispatch);
			if (d3d11) ::vpv::tests::DetachCacheAndDestroyD3d11(&d3d11);
			if (log) pl_log_destroy(&log);
		}

		void AssertReady() const
		{
			Assert::IsNotNull(log, L"pl_log_create failed on WARP");
			Assert::IsNotNull(d3d11, L"pl_d3d11_create failed on WARP");
			Assert::IsNotNull(gpu, L"WARP pl_gpu is null");
			Assert::IsNotNull(dispatch, L"pl_dispatch_create failed on WARP");
		}

		void AssertCleanLog(const wchar_t* tag) const
		{
			if (!capturedLog.empty())
			{
				const std::wstring w(capturedLog.begin(), capturedLog.end());
				Assert::Fail((std::wstring(tag) + L": unexpected PL_LOG_WARN/ERR: " + w).c_str());
			}
		}
	};

	struct ScopedTex
	{
		pl_gpu gpu = nullptr;
		pl_tex tex = nullptr;
		explicit ScopedTex(pl_gpu g) : gpu(g) {}
		~ScopedTex() { if (gpu && tex) pl_tex_destroy(gpu, &tex); }
		ScopedTex(const ScopedTex&) = delete;
		ScopedTex& operator=(const ScopedTex&) = delete;
	};

	struct ScopedGovernorClear
	{
		const void* owner = nullptr;
		explicit ScopedGovernorClear(const void* o) : owner(o) {}
		~ScopedGovernorClear()
		{
			if (owner != nullptr)
				VpSkeleton::VramUsers::Instance().ClearGovernorPlan(owner);
		}
		ScopedGovernorClear(const ScopedGovernorClear&) = delete;
		ScopedGovernorClear& operator=(const ScopedGovernorClear&) = delete;
	};

	struct ScopedBridgeRelease
	{
		TdV2::TdFlowBridge* bridge = nullptr;
		pl_gpu gpu = nullptr;
		ScopedBridgeRelease(TdV2::TdFlowBridge* b, pl_gpu g) : bridge(b), gpu(g) {}
		~ScopedBridgeRelease()
		{
			if (bridge != nullptr)
				bridge->Release(gpu);
		}
		ScopedBridgeRelease(const ScopedBridgeRelease&) = delete;
		ScopedBridgeRelease& operator=(const ScopedBridgeRelease&) = delete;
	};

	struct ScopedSsboPool
	{
		pl_gpu gpu = nullptr;
		VpvGpu::ParamSsboPool pool;
		explicit ScopedSsboPool(pl_gpu g) : gpu(g) {}
		~ScopedSsboPool()
		{
			if (gpu != nullptr)
				pool.Destroy(gpu);
		}
		ScopedSsboPool(const ScopedSsboPool&) = delete;
		ScopedSsboPool& operator=(const ScopedSsboPool&) = delete;
	};

	static pl_tex CreateRgba32Tex(pl_gpu gpu, int w, int h, const std::vector<float>* initData, bool storable)
	{
		const pl_fmt fmt = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RGBA32F);
		Assert::IsNotNull(fmt, L"RGBA32F format unavailable on WARP");
		pl_tex_params tp{};
		tp.w = w;
		tp.h = h;
		tp.format = fmt;
		tp.sampleable = true;
		tp.storable = storable;
		tp.host_writable = (initData != nullptr);
		tp.host_readable = true;
		tp.initial_data = initData ? initData->data() : nullptr;
		pl_tex t = pl_tex_create(gpu, &tp);
		Assert::IsNotNull(t, L"pl_tex_create RGBA32F failed");
		return t;
	}

	static std::vector<float> DownloadRgba32(pl_gpu gpu, pl_tex tex, int w, int h)
	{
		std::vector<float> out(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u, 0.0f);
		pl_tex_transfer_params xp{};
		xp.tex = tex;
		xp.ptr = out.data();
		Assert::IsTrue(pl_tex_download(gpu, &xp), L"pl_tex_download RGBA32F failed");
		return out;
	}

	static std::shared_ptr<MotionAhead::Flow> BuildFlowGrid(int engineW, int engineH, int16_t fwdX, int16_t fwdY, int16_t bwdX, int16_t bwdY)
	{
		auto flow = std::make_shared<MotionAhead::Flow>();
		flow->halfW = engineW;
		flow->halfH = engineH;
		flow->gridW = (engineW + 3) / 4;
		flow->gridH = (engineH + 3) / 4;
		const size_t cells = static_cast<size_t>(flow->gridW) * static_cast<size_t>(flow->gridH);
		flow->forward.reserve(cells * 2u);
		flow->backward.reserve(cells * 2u);
		for (size_t i = 0; i < cells; ++i)
		{
			flow->forward.push_back(fwdX);
			flow->forward.push_back(fwdY);
			flow->backward.push_back(bwdX);
			flow->backward.push_back(bwdY);
		}
		flow->forwardCost.assign(cells, 4u);
		flow->backwardCost.assign(cells, 5u);
		MotionAhead::FlowGlobals(*flow, true);
		return flow;
	}

	TEST_CLASS(WaveDUnifiedMotionRedTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(T1_PureCpp14MotionSampleMetaAndFlowToFieldScalingAndReasons)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(T1_PureCpp14MotionSampleMetaAndFlowToFieldScalingAndReasons)
		{
			// Pure C++14 MotionSampleMeta defaults and enum contracts.
			VpMotion::MotionSampleMeta meta{};
			Assert::IsTrue(meta.source == VpMotion::MotionSourceKind::None);
			Assert::IsTrue(meta.stream == VpMotion::MotionStreamId::Shared);
			Assert::IsFalse(meta.hasOppositeField);
			Assert::IsFalse(meta.hasFbError);
			Assert::IsFalse(meta.hasFrameTrust);
			Assert::AreEqual(1.0, meta.scaleToSourcePxX, 1e-12);
			Assert::AreEqual(1.0, meta.scaleToSourcePxY, 1e-12);

			// Anisotropic 1920x802 (480x201 engine): exact scaleX=4.0, scaleY=802/201=3.99004975.
			// Forward = (+2.0, -1.0) engine px, Backward = (-1.0, +1.0) engine px ->
			// exact FB error = |(2 - 1, -1 + 1)| = 1.0 engine px -> source px = 1.0 * max(scaleX, scaleY) = 4.0 px!
			// (Note: must NOT divide by rawUnitsPerEnginePx=32.0 which would wrongly give 0.125 px.)
			const int srcW = 1920, srcH = 802;
			const int engW = 480, engH = 201;
			auto flow = BuildFlowGrid(engW, engH, 64, -32, -32, 32);
			MotionAhead::FlowExtras(*flow, /*computeBackward=*/true);

			VpMotion::VectorEngine engine;
			engine.PublishProducer(std::make_shared<MotionAhead::Producer>());
			engine.NoteFlowSourceSize(srcW, srcH, engW, engH);
			engine.motionValidity.NoteKept(10);
			engine.motionValidity.NoteKept(11);
			Assert::IsTrue(engine.p2Slot->Publish(10, 11, engine.p2Slot->Generation(), flow));

			VpMotion::FlowView view;
			Assert::IsTrue(engine.FlowOf(11, view));
			Assert::IsNotNull(view.fbErrorBackward);

			std::vector<float> rgba;
			int cw = 0, ch = 0;
			bool hasFb = false;
			const char* why = nullptr;
			Assert::IsTrue(VpMotion::ResampleFlowViewToRgbaField(
				view, /*backward=*/true, VpMotion::kDefaultFlowTrustToleranceEnginePx,
				srcW, srcH, 16, rgba, cw, ch, &hasFb, &why));
			Assert::IsTrue(hasFb, L"Backward FlowView with fbErrorBackward must report outHasFbError == true");
			Assert::AreEqual(std::string(""), std::string(why ? why : "null"));

			const double scaleX = static_cast<double>(srcW) / static_cast<double>(engW);
			const double scaleY = static_cast<double>(srcH) / static_cast<double>(engH);
			const float expectedFbSrcPx = static_cast<float>(1.0 * (std::max)(scaleX, scaleY));
			Assert::AreEqual(expectedFbSrcPx, rgba[3], 1e-4f,
				L"FlowToField .w must scale engine-px FbError by max(scaleX, scaleY) into source px");
			Assert::IsTrue(rgba[3] > 3.5f,
				L"Negative check: must NOT divide engine-px FbError by extrasUnitsPerEnginePx (32.0)");

			// Asymmetric Y-dominant case (scaleY > scaleX): 640x400 on 160x96 engine ->
			// scaleX = 4.0, scaleY = 400/96 = 4.16667 > scaleX -> proves max(scaleX, scaleY) picks scaleY, not hardcoded scaleX!
			{
				const int ySrcW = 640, ySrcH = 400, yEngW = 160, yEngH = 96;
				auto yFlow = BuildFlowGrid(yEngW, yEngH, 64, -32, -32, 32);
				MotionAhead::FlowExtras(*yFlow, /*computeBackward=*/true);
				VpMotion::VectorEngine yEng;
				yEng.PublishProducer(std::make_shared<MotionAhead::Producer>());
				yEng.NoteFlowSourceSize(ySrcW, ySrcH, yEngW, yEngH);
				yEng.motionValidity.NoteKept(10);
				yEng.motionValidity.NoteKept(11);
				Assert::IsTrue(yEng.p2Slot->Publish(10, 11, yEng.p2Slot->Generation(), yFlow));
				VpMotion::FlowView yView;
				Assert::IsTrue(yEng.FlowOf(11, yView));
				std::vector<float> yRgba;
				int yCw = 0, yCh = 0;
				bool yHasFb = false;
				Assert::IsTrue(VpMotion::ResampleFlowViewToRgbaField(
					yView, /*backward=*/true, VpMotion::kDefaultFlowTrustToleranceEnginePx,
					ySrcW, ySrcH, 16, yRgba, yCw, yCh, &yHasFb, &why));
				Assert::IsTrue(yHasFb);
				const double yScaleX = static_cast<double>(ySrcW) / static_cast<double>(yEngW);
				const double yScaleY = static_cast<double>(ySrcH) / static_cast<double>(yEngH);
				Assert::IsTrue(yScaleY > yScaleX + 0.1);
				Assert::AreEqual(static_cast<float>(1.0 * yScaleY), yRgba[3], 1e-4f,
					L"When scaleY > scaleX, .w FB scaling must pick max(scaleX, scaleY) == scaleY");
			}

			// Negative control 1: missing fbErrorBackward writes explicit -1.0f sentinel and outHasFbError == false.
			VpMotion::FlowView noFbView = view;
			noFbView.fbErrorBackward = nullptr;
			hasFb = true;
			Assert::IsTrue(VpMotion::ResampleFlowViewToRgbaField(
				noFbView, /*backward=*/true, VpMotion::kDefaultFlowTrustToleranceEnginePx,
				srcW, srcH, 16, rgba, cw, ch, &hasFb, &why));
			Assert::IsFalse(hasFb, L"Absent fbErrorBackward must set outHasFbError == false");
			Assert::AreEqual(-1.0f, rgba[3], 0.0f, L"Unmeasured FB must write exact -1.0f sentinel in .w");

			// Negative control 2: distinct visible failure reasons.
			Assert::IsFalse(VpMotion::ResampleFlowViewToRgbaField(view, true, 0.0f, srcW, srcH, 16, rgba, cw, ch, &hasFb, &why));
			Assert::AreEqual(std::string("invalid trust tolerance"), std::string(why));

			Assert::IsFalse(VpMotion::ResampleFlowViewToRgbaField(view, true, 2.0f, 0, srcH, 16, rgba, cw, ch, &hasFb, &why));
			Assert::AreEqual(std::string("invalid dimensions"), std::string(why));

			VpMotion::FlowView noBwdRaw = view;
			noBwdRaw.rawBackward = nullptr;
			Assert::IsFalse(VpMotion::ResampleFlowViewToRgbaField(noBwdRaw, true, 2.0f, srcW, srcH, 16, rgba, cw, ch, &hasFb, &why));
			Assert::AreEqual(std::string("missing raw backward"), std::string(why));

			VpMotion::FlowView noFwdRaw = view;
			noFwdRaw.rawForward = nullptr;
			Assert::IsFalse(VpMotion::ResampleFlowViewToRgbaField(noFwdRaw, false, 2.0f, srcW, srcH, 16, rgba, cw, ch, &hasFb, &why));
			Assert::AreEqual(std::string("missing raw forward"), std::string(why));

			VpMotion::FlowView noMemo = view;
			noMemo.trustMemo = nullptr;
			Assert::IsFalse(VpMotion::ResampleFlowViewToRgbaField(noMemo, true, 2.0f, srcW, srcH, 16, rgba, cw, ch, &hasFb, &why));
			Assert::AreEqual(std::string("missing backward cell trust"), std::string(why));
			Assert::IsFalse(VpMotion::ResampleFlowViewToRgbaField(noMemo, false, 2.0f, srcW, srcH, 16, rgba, cw, ch, &hasFb, &why));
			Assert::AreEqual(std::string("missing forward cell trust"), std::string(why));
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(T2_FlowExtrasOffThreadBackwardPrecomputeZeroRenderRecomputeSharedAndCamera)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(T2_FlowExtrasOffThreadBackwardPrecomputeZeroRenderRecomputeSharedAndCamera)
		{
			auto sharedFlow = BuildFlowGrid(64, 32, 64, -32, -64, 32);
			auto camFlow = BuildFlowGrid(64, 32, 32, 16, -32, -16);
			MotionAhead::FlowExtras(*sharedFlow, /*computeBackward=*/true);
			MotionAhead::FlowExtras(*camFlow, /*computeBackward=*/true);
			sharedFlow->camera = camFlow;

			Assert::IsFalse(sharedFlow->costWeightBackward.empty());
			Assert::IsFalse(sharedFlow->fbErrorBackward.empty());
			Assert::IsFalse(camFlow->costWeightBackward.empty());
			Assert::IsFalse(camFlow->fbErrorBackward.empty());

			VpMotion::VectorEngine engine;
			engine.PublishProducer(std::make_shared<MotionAhead::Producer>());
			engine.NoteFlowSourceSize(256, 128, 64, 32);
			engine.motionValidity.NoteKept(20);
			engine.motionValidity.NoteKept(21);
			Assert::IsTrue(engine.p2Slot->Publish(20, 21, engine.p2Slot->Generation(), sharedFlow));

			// Shared stream backward trust: 0 render-thread recomputes!
			VpMotion::FlowView sharedView;
			Assert::IsTrue(engine.FlowOf(21, sharedView));
			Assert::IsNotNull(sharedView.costWeightBackward);
			Assert::IsNotNull(sharedView.fbErrorBackward);
			const float* sharedBwdTrust = sharedView.CellTrustBackward(2.0f);
			Assert::IsNotNull(sharedBwdTrust);

			// Camera stream backward trust (Owner Decision #2): 0 render-thread recomputes!
			VpMotion::FlowView camView;
			Assert::IsTrue(engine.CameraFlowOf(21, camView));
			Assert::IsNotNull(camView.costWeightBackward);
			Assert::IsNotNull(camView.fbErrorBackward);
			const float* camBwdTrust = camView.CellTrustBackward(2.0f);
			Assert::IsNotNull(camBwdTrust);

			const auto reads = engine.FlowReads();
			Assert::AreEqual(0ull, reads.costWeightRecomputes,
				L"Precomputed backward CostWeights must result in 0 render-thread recomputes on shared & camera");
			Assert::AreEqual(0ull, reads.fbErrorRecomputes,
				L"Precomputed backward FbError must result in 0 render-thread recomputes on shared & camera");

			// Bit-exact numerical match against direct OpticalFlowTrust backward math.
			std::vector<float> refTrust;
			Assert::IsTrue(OpticalFlowTrust::CellTrust(
				camFlow->costWeightBackward, camFlow->blocksX, camFlow->blocksY,
				camFlow->fbErrorBackward, camFlow->gridW, camFlow->gridH,
				NvOpticalFlow::Engine::Grid, MotionAhead::Flow::kBlockPx, 2.0f, refTrust));
			for (size_t i = 0; i < refTrust.size(); ++i)
				Assert::AreEqual(refTrust[i], camBwdTrust[i], 1e-6f);

			// Mandatory Rule-3 Negative Control: computeBackward=false MUST trigger render-thread recomputes!
			auto noBwdFlow = BuildFlowGrid(64, 32, 64, -32, -64, 32);
			MotionAhead::FlowExtras(*noBwdFlow, /*computeBackward=*/false);
			Assert::IsTrue(noBwdFlow->costWeightBackward.empty());
			Assert::IsTrue(noBwdFlow->fbErrorBackward.empty());
			VpMotion::VectorEngine negEngine;
			negEngine.PublishProducer(std::make_shared<MotionAhead::Producer>());
			negEngine.NoteFlowSourceSize(256, 128, 64, 32);
			negEngine.motionValidity.NoteKept(30);
			negEngine.motionValidity.NoteKept(31);
			Assert::IsTrue(negEngine.p2Slot->Publish(30, 31, negEngine.p2Slot->Generation(), noBwdFlow));
			VpMotion::FlowView negView;
			Assert::IsTrue(negEngine.FlowOf(31, negView));
			Assert::IsNull(negView.costWeightBackward);
			Assert::IsNull(negView.fbErrorBackward);
			Assert::IsNotNull(negView.CellTrustBackward(2.0f));
			const auto negReads = negEngine.FlowReads();
			Assert::IsTrue(negReads.costWeightRecomputes >= 1ull,
				L"Negative control: absent backward CostWeights must visibly increment costWeightRecomputes");
			Assert::IsTrue(negReads.fbErrorRecomputes >= 1ull,
				L"Negative control: absent backward FbError must visibly increment fbErrorRecomputes");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(T3_MatcherSlotAndIndexedSnapshotAccessorsMultiSlotIsolation)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(T3_MatcherSlotAndIndexedSnapshotAccessorsMultiSlotIsolation)
		{
			struct MultiSlotMatcher final : VpMotion::IMatcherView
			{
				pl_tex_t liveFieldObj{};
				pl_tex_t snapFieldObj[3]{};
				pl_tex_t snapSubObj[3]{};
				pl_tex_t snapCamObj[3]{};
				uint64_t snapFrom[3] = { 10u, 11u, 12u };
				uint64_t snapTo[3] = { 11u, 12u, 13u };

				MultiSlotMatcher()
				{
					liveFieldObj.params.w = 16;
					liveFieldObj.params.h = 8;
					for (int i = 0; i < 3; ++i)
					{
						snapFieldObj[i].params.w = 16;
						snapFieldObj[i].params.h = 8;
						snapSubObj[i].params.w = 16;
						snapSubObj[i].params.h = 8;
						snapCamObj[i].params.w = 16;
						snapCamObj[i].params.h = 8;
					}
				}

				pl_tex LiveField() const override { return &liveFieldObj; }
				uint64_t LiveFieldFrom() const override { return 13u; }
				bool MatcherGlobalFromEngine() const override { return false; }
				pl_tex SnapField() const override { return &snapFieldObj[0]; }
				uint64_t SnapFieldFrom() const override { return snapFrom[0]; }
				pl_tex SnapFieldAt(int s) const override { return (s >= 0 && s < 3) ? &snapFieldObj[s] : nullptr; }
				uint64_t SnapFieldFromAt(int s) const override { return (s >= 0 && s < 3) ? snapFrom[s] : 0u; }
				uint64_t SnapFieldToAt(int s) const override { return (s >= 0 && s < 3) ? snapTo[s] : 0u; }
				pl_tex SnapSubFieldAt(int s) const override { return (s >= 0 && s < 3) ? &snapSubObj[s] : nullptr; }
				pl_tex SnapCameraAt(int s) const override { return (s >= 0 && s < 3) ? &snapCamObj[s] : nullptr; }
			};

			MultiSlotMatcher matcher;
			VpMotion::VectorEngine engine;
			engine.BindMatcher(&matcher);
			for (uint64_t s = 10u; s <= 14u; ++s)
				engine.motionValidity.NoteKept(s);
			const uint64_t epoch = engine.motionValidity.Epoch();
			engine.NoteAheadField(10u, 11u, epoch, /*slot=*/0);
			engine.NoteAheadField(11u, 12u, epoch, /*slot=*/1);
			engine.NoteAheadField(12u, 13u, epoch, /*slot=*/2);

			for (int s = 0; s < 3; ++s)
			{
				VpMotion::VerifiedField vf{};
				Assert::IsTrue(engine.FieldOf(11u + static_cast<uint64_t>(s), vf));
				Assert::AreEqual(s, vf.matcherSlot, L"VerifiedField::matcherSlot must report exact snapshot slot");
				Assert::IsTrue(engine.SnapSubFieldAt(vf.matcherSlot) == &matcher.snapSubObj[s],
					L"SnapSubFieldAt must return the exact slot texture without aliasing slot 0");
				Assert::IsTrue(engine.SnapCameraAt(vf.matcherSlot) == &matcher.snapCamObj[s],
					L"SnapCameraAt must return the exact slot camera texture without aliasing slot 0");
			}

			// Negative controls: out-of-range slots and unbound engine never alias slot 0.
			Assert::IsNull(engine.SnapSubFieldAt(-1));
			Assert::IsNull(engine.SnapSubFieldAt(3));
			Assert::IsNull(engine.SnapCameraAt(-1));
			Assert::IsNull(engine.SnapCameraAt(3));
			engine.BindMatcher(nullptr);
			Assert::IsNull(engine.SnapSubFieldAt(0));
			Assert::IsNull(engine.SnapCameraAt(0));
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(T4_TdFlowBridgeKeyCanonicalizationNanRejectionInvalidationAndVramShed)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(T4_TdFlowBridgeKeyCanonicalizationNanRejectionInvalidationAndVramShed)
		{
			WarpCtx wf;
			wf.AssertReady();
			const pl_fmt fmtRGBA32 = VpSkeleton::PlTexBackend::FindFormat(wf.gpu, VpSkeleton::TexFormat::RGBA32F);
			Assert::IsNotNull(fmtRGBA32);

			// Key canonicalization (-0.0 == +0.0) and NaN/Inf rejection.
			uint64_t bPos = 0, bNeg = 0;
			Assert::IsTrue(TdV2::TdFlowBridge::CanonicalDoubleBits(0.0, bPos));
			Assert::IsTrue(TdV2::TdFlowBridge::CanonicalDoubleBits(-0.0, bNeg));
			Assert::AreEqual(bPos, bNeg, L"-0.0 must canonicalize identically to +0.0");
			Assert::IsFalse(TdV2::TdFlowBridge::CanonicalDoubleBits(std::numeric_limits<double>::quiet_NaN(), bPos));
			Assert::IsFalse(TdV2::TdFlowBridge::CanonicalDoubleBits(std::numeric_limits<double>::infinity(), bPos));

			auto flow = BuildFlowGrid(64, 32, 64, -32, -64, 32);
			MotionAhead::FlowExtras(*flow, /*computeBackward=*/true);
			VpMotion::VectorEngine engine;
			engine.PublishProducer(std::make_shared<MotionAhead::Producer>());
			engine.NoteFlowSourceSize(256, 128, 64, 32);
			engine.motionValidity.NoteKept(10);
			engine.motionValidity.NoteKept(11);
			Assert::IsTrue(engine.p2Slot->Publish(10, 11, engine.p2Slot->Generation(), flow));
			VpMotion::FlowView view;
			Assert::IsTrue(engine.FlowOf(11, view));

			// Reject NaN trust tolerance & NaN enginePxToSourceY visibly.
			TdV2::TdFlowBridge::SlotKey badKey{};
			const char* keyWhy = "";
			Assert::IsFalse(TdV2::TdFlowBridge::MakeKey(
				view, 1u, 1u, true, false, std::numeric_limits<float>::quiet_NaN(), 256, 128, 16, badKey, &keyWhy));
			Assert::AreEqual(std::string("invalid trust tolerance"), std::string(keyWhy));
			VpMotion::FlowView nanScaleView = view;
			nanScaleView.enginePxToSourceY = std::numeric_limits<double>::quiet_NaN();
			Assert::IsFalse(TdV2::TdFlowBridge::MakeKey(
				nanScaleView, 1u, 1u, true, false, 2.0f, 256, 128, 16, badKey, &keyWhy));
			Assert::AreEqual(std::string("invalid engine scale y"), std::string(keyWhy));

			TdV2::TdFlowBridge bridge;
			ScopedBridgeRelease bridgeGuard(&bridge, wf.gpu);
			const int hostKey = 777;

			// 1. First resolve = MISS, second identical resolve = HIT (same pl_tex).
			auto r1 = bridge.ResolveFlowSlot(wf.gpu, fmtRGBA32, TdV2::TdFlowBridge::kSlotPrev, view, 1u, true, false, 2.0f, 256, 128, 16, &hostKey);
			Assert::IsTrue(r1.ok && !r1.cacheHit && r1.hasFbError && r1.tex != nullptr);
			Assert::AreEqual(1ull, bridge.GetStats().cacheMisses);
			Assert::AreEqual(0ull, bridge.GetStats().cacheHits);

			auto r2 = bridge.ResolveFlowSlot(wf.gpu, fmtRGBA32, TdV2::TdFlowBridge::kSlotPrev, view, 1u, true, false, 2.0f, 256, 128, 16, &hostKey);
			Assert::IsTrue(r2.ok && r2.cacheHit && r2.tex == r1.tex);
			Assert::AreEqual(1ull, bridge.GetStats().cacheHits);

			// 2. FieldEra bump forces MISS.
			auto rEra = bridge.ResolveFlowSlot(wf.gpu, fmtRGBA32, TdV2::TdFlowBridge::kSlotPrev, view, 2u, true, false, 2.0f, 256, 128, 16, &hostKey);
			Assert::IsTrue(rEra.ok && !rEra.cacheHit);
			Assert::AreEqual(2ull, bridge.GetStats().cacheMisses);

			// 3. Any-thread MarkDirty() consumed via exchange(false, acq_rel) forces MISS.
			{
				std::thread dirtyWorker([&bridge]() { bridge.MarkDirty(); });
				dirtyWorker.join();
			}
			auto rDirty = bridge.ResolveFlowSlot(wf.gpu, fmtRGBA32, TdV2::TdFlowBridge::kSlotPrev, view, 2u, true, false, 2.0f, 256, 128, 16, &hostKey);
			Assert::IsTrue(rDirty.ok && !rDirty.cacheHit);
			Assert::AreEqual(1ull, bridge.GetStats().invalidations);
			Assert::AreEqual(3ull, bridge.GetStats().cacheMisses);

			// 4. UploadCpuFallback invalidates slot key BEFORE writing CPU data (HIGH-3).
			TdV2::CellMotionField cpuMf = TdV2::CellMotionField::Uniform(16, 8, 1.0, 0.0, 0.0, 0.0);
			pl_tex cpuTex = bridge.UploadCpuFallback(wf.gpu, fmtRGBA32, TdV2::TdFlowBridge::kSlotPrev, &cpuMf, &hostKey);
			Assert::IsNotNull(cpuTex);
			Assert::IsFalse(bridge.IsSlotValid(TdV2::TdFlowBridge::kSlotPrev),
				L"UploadCpuFallback must invalidate cached P2 slot key so subsequent P2 resolve never aliases CPU pixels");
			auto rAfterCpu = bridge.ResolveFlowSlot(wf.gpu, fmtRGBA32, TdV2::TdFlowBridge::kSlotPrev, view, 2u, true, false, 2.0f, 256, 128, 16, &hostKey);
			Assert::IsTrue(rAfterCpu.ok && !rAfterCpu.cacheHit);
			Assert::AreEqual(4ull, bridge.GetStats().cacheMisses);

			// 5. Resolve next slot too and verify strict 2-slot VRAM accounting (0 net growth).
			auto rNext = bridge.ResolveFlowSlot(wf.gpu, fmtRGBA32, TdV2::TdFlowBridge::kSlotNext, view, 2u, false, false, 2.0f, 256, 128, 16, &hostKey);
			Assert::IsTrue(rNext.ok && rNext.tex != nullptr && rNext.tex != rAfterCpu.tex);
			const uint64_t expectedTwoSlotBytes = 2ull * 16ull * 8ull * 16ull;
			Assert::AreEqual(expectedTwoSlotBytes, bridge.AllocatedBytes(),
				L"TdFlowBridge must hold strictly 2 cw*ch RGBA32F textures");

			// 6. VRAM shedding (HIGH-2):
			// Negative control: shedding kUserMotionMatcher must NOT shed TdFlowBridge!
			const int planOwner = 888;
			ScopedGovernorClear govGuard(&planOwner);
			{
				auto matcherPlan = std::make_shared<VpSkeleton::GovernorPlan>();
				VpSkeleton::UserGrant mg{};
				mg.id = VpSkeleton::kUserMotionMatcher;
				mg.shed = true;
				mg.reduced = true;
				mg.bytes = 0u;
				matcherPlan->grants.push_back(mg);
				VpSkeleton::VramUsers::Instance().SetGovernorPlan(&planOwner, matcherPlan, &hostKey);

				auto rNotShed = bridge.ResolveFlowSlot(wf.gpu, fmtRGBA32, TdV2::TdFlowBridge::kSlotPrev, view, 2u, true, false, 2.0f, 256, 128, 16, &hostKey);
				Assert::IsTrue(rNotShed.ok && rNotShed.cacheHit,
					L"Negative control: shedding kUserMotionMatcher must NOT shed TdFlowBridge");
				Assert::AreEqual(0ull, bridge.GetStats().vramSheds);
			}
			// Positive control: shedding kUserTemporalDetail MUST release textures to 0 bytes and report vram-shed.
			{
				auto tdPlan = std::make_shared<VpSkeleton::GovernorPlan>();
				VpSkeleton::UserGrant tg{};
				tg.id = VpSkeleton::kUserTemporalDetail;
				tg.shed = true;
				tg.reduced = true;
				tg.bytes = 0u;
				tdPlan->grants.push_back(tg);
				VpSkeleton::VramUsers::Instance().SetGovernorPlan(&planOwner, tdPlan, &hostKey);

				auto rShed = bridge.ResolveFlowSlot(wf.gpu, fmtRGBA32, TdV2::TdFlowBridge::kSlotPrev, view, 2u, true, false, 2.0f, 256, 128, 16, &hostKey);
				Assert::IsFalse(rShed.ok);
				Assert::AreEqual(std::string("vram-shed"), std::string(rShed.reason));
				Assert::AreEqual(uint64_t(0), bridge.AllocatedBytes(), L"kUserTemporalDetail shed must free 100% of TdFlowBridge textures");
				Assert::AreEqual(1ull, bridge.GetStats().vramSheds);
			}

			// 7. Mismatched pl_gpu teardown safety (HIGH-1): allocate on wf.gpu, then call Release(wf2.gpu)
			// on a distinct pl_gpu device — must NOT destroy wf.gpu's texture via wf2.gpu, must zero AllocatedBytes(),
			// and must bump DeviceGeneration(); leakGuard cleans up the dropped wf.gpu texture cleanly afterward.
			VpSkeleton::VramUsers::Instance().ClearGovernorPlan(&planOwner);
			auto rRestored = bridge.ResolveFlowSlot(wf.gpu, fmtRGBA32, TdV2::TdFlowBridge::kSlotPrev, view, 2u, true, false, 2.0f, 256, 128, 16, &hostKey);
			Assert::IsTrue(rRestored.ok && rRestored.tex != nullptr);
			Assert::IsTrue(bridge.OwnerGpu() == wf.gpu);
			const uint64_t genBeforeMismatch = bridge.DeviceGeneration();
			{
				WarpCtx wf2;
				wf2.AssertReady();
				Assert::IsTrue(wf2.gpu != wf.gpu);
				ScopedTex droppedTexCleanup(wf.gpu);
				droppedTexCleanup.tex = rRestored.tex;
				bridge.Release(wf2.gpu); // ownerGpu_ == wf.gpu != wf2.gpu -> drops handle safely without cross-device destroy!
				Assert::AreEqual(uint64_t(0), bridge.AllocatedBytes());
				Assert::IsNull(bridge.OwnerGpu());
				Assert::AreEqual(genBeforeMismatch + 1u, bridge.DeviceGeneration());
				wf2.AssertCleanLog(L"T4_TdFlowBridge_SecondDevice");
			}
			// Also verify matching-device Release(wf.gpu) cleanly destroys and bumps generation.
			auto rRebuilt = bridge.ResolveFlowSlot(wf.gpu, fmtRGBA32, TdV2::TdFlowBridge::kSlotPrev, view, 2u, true, false, 2.0f, 256, 128, 16, &hostKey);
			Assert::IsTrue(rRebuilt.ok && rRebuilt.tex != nullptr);
			const uint64_t genBeforeMatch = bridge.DeviceGeneration();
			bridge.Release(wf.gpu);
			Assert::AreEqual(uint64_t(0), bridge.AllocatedBytes());
			Assert::AreEqual(genBeforeMatch + 1u, bridge.DeviceGeneration());
			wf.AssertCleanLog(L"T4_TdFlowBridge");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(T5_NegativeOneFbSentinelCpuAndGpuParityWithoutNonFiniteClosure)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(T5_NegativeOneFbSentinelCpuAndGpuParityWithoutNonFiniteClosure)
		{
			// 4x4 cell field:
			//   - cell (0,0): fbErrorPx = 0.0  (measured, locked)
			//   - cell (1,0): fbErrorPx = 1.5  (measured, > 1.0 hard FB occlusion -> gate = 0.0!)
			//   - cell (3,3): fbErrorPx = -1.0 (unmeasured sentinel -> MUST NOT trip NonFiniteClosure, gate = 1.0!)
			const int cw = 4, ch = 4;
			TdV2::CellMotionField mf = TdV2::CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, TdV2::RegionMotionClass::Camera);
			mf.fbErrorPx.assign(static_cast<size_t>(cw * ch), 0.0);
			mf.fbErrorPx[1] = 1.5;   // (1,0) occluded
			mf.fbErrorPx[15] = -1.0; // (3,3) unmeasured sentinel

			// CPU verification (both non-evidence and evidence motion gate).
			TdV2::StandInRegistry cpuStandIns;
			const TdV2::MotionGateResult cpuGate = TdV2::EvaluateCameraRelativeMotionGate(
				mf, &cpuStandIns, /*enableHardFbOcclusionGate=*/true, 1, nullptr, true, 16, /*enableEvidenceMotionGate=*/true);
			Assert::AreEqual(size_t(0), cpuGate.nonFiniteCells,
				L"Finite -1.0f FB sentinel must NOT trigger nonFiniteCells");
			Assert::IsFalse(cpuStandIns.IsActive(TdV2::StandInKind::NonFiniteClosure),
				L"Finite -1.0f FB sentinel must NOT engage NonFiniteClosure");
			Assert::AreEqual(0.0, cpuGate.gateL[1], 1e-9, L"Measured fbErrorPx=1.5 must hard-zero gate");
			Assert::AreEqual(1.0, cpuGate.gateL[15], 1e-9, L"Unmeasured -1.0f cell far from occlusion must retain gate=1.0");

			// Evidence-gate lockedInterior check: cell (2,0) adjacent to occluded cell (1,0):
			//   - with fbErrorPx[2] = 0.0 (measured locked): lockedInterior = true -> NOT dilated by neighbor (1,0)!
			//   - with fbErrorPx[2] = -1.0 (unmeasured):     lockedInterior = false -> MUST receive dilation from (1,0)!
			TdV2::CellMotionField mfUnmeasuredAdj = mf;
			mfUnmeasuredAdj.fbErrorPx[2] = -1.0;
			const TdV2::MotionGateResult gateMeasuredAdj = TdV2::EvaluateCameraRelativeMotionGate(
				mf, nullptr, true, 1, nullptr, false, 16, /*enableEvidenceMotionGate=*/true);
			const TdV2::MotionGateResult gateUnmeasuredAdj = TdV2::EvaluateCameraRelativeMotionGate(
				mfUnmeasuredAdj, nullptr, true, 1, nullptr, false, 16, /*enableEvidenceMotionGate=*/true);
			Assert::AreEqual(1.0, gateMeasuredAdj.gateL[2], 1e-9, L"Measured fb=0 cell locks interior against neighbor FB dilation");
			Assert::IsTrue(gateUnmeasuredAdj.gateL[2] < 0.25,
				L"Unmeasured -1.0 cell must NOT falsely claim lockedInterior next to an occluded neighbor");

			// GPU Pass 1A parity verification on D3D11 WARP!
			WarpCtx wf;
			wf.AssertReady();
			std::vector<float> mvBuf(static_cast<size_t>(3 * cw * ch * 4), 0.0f);
			std::vector<float> mmBuf(static_cast<size_t>(3 * cw * ch * 4), 0.0f);
			for (int cy = 0; cy < ch; ++cy)
			{
				for (int cx = 0; cx < cw; ++cx)
				{
					const size_t srcI = static_cast<size_t>(cy * cw + cx);
					const size_t dstI = static_cast<size_t>((cy * (3 * cw) + cx) * 4);
					mmBuf[dstI + 0] = static_cast<float>(TdV2::RegionMotionClass::Camera);
					mmBuf[dstI + 1] = 1.0f;
					mmBuf[dstI + 2] = 1.0f;
					mmBuf[dstI + 3] = static_cast<float>(mfUnmeasuredAdj.fbErrorPx[srcI]);
				}
			}
			ScopedTex mvTex(wf.gpu), mmTex(wf.gpu), foTex(wf.gpu), gateOut(wf.gpu);
			mvTex.tex = CreateRgba32Tex(wf.gpu, 3 * cw, ch, &mvBuf, false);
			mmTex.tex = CreateRgba32Tex(wf.gpu, 3 * cw, ch, &mmBuf, false);
			std::vector<float> zeroFo(static_cast<size_t>(cw * ch * 4), 0.0f);
			foTex.tex = CreateRgba32Tex(wf.gpu, cw, ch, &zeroFo, false);
			gateOut.tex = CreateRgba32Tex(wf.gpu, 3 * cw, ch, nullptr, true);

			auto runPass1A = [&](pl_tex metaTex) -> std::vector<float>
			{
				std::string hdr = VpvGpu::DefineInt("TD_CW", cw) +
					VpvGpu::DefineInt("TD_CH", ch) +
					VpvGpu::DefineInt("TD_CELL_PX", 16) +
					VpvGpu::DefineInt("TD_MAX_TRAJ_CELLS", TdV2::kMaxTrajectoryDilationCells) +
					VpvGpu::DefineInt("TD_CLS_CAMERA", static_cast<int>(TdV2::RegionMotionClass::Camera)) +
					VpvGpu::DefineInt("TD_CLS_OBJECT", static_cast<int>(TdV2::RegionMotionClass::Object)) +
					VpvGpu::DefineInt("TD_CLS_OVERLAY", static_cast<int>(TdV2::RegionMotionClass::Overlay)) +
					VpvGpu::DefineInt("TD_CLS_DYN_TEX", static_cast<int>(TdV2::RegionMotionClass::DynamicTexture)) +
					VpvGpu::Define("TD_STILL_SPEED", TdV2::kStillObjectSpeedPx) +
					VpvGpu::Define("TD_FAST_CUTOFF", TdV2::kFastObjectCutoffPx) +
					VpvGpu::Define("TD_FAST_FINE_CUTOFF", TdV2::kFastFineCutoffPx) +
					VpvGpu::Define("TD_HARD_FB_OCCLUSION_PX", TdV2::kHardFbOcclusionPx);
				hdr += TdV2::Gpu::Shaders::CachedBandTapsHeader();
				hdr += TdV2::Gpu::Shaders::kCoreHelpers;
				hdr += TdV2::Gpu::Shaders::kPass1MotionGateHeader;
				pl_shader_desc d[4] = {
					VpvGpu::Sampled("motion_vec", mvTex.tex),
					VpvGpu::Sampled("motion_meta", metaTex),
					VpvGpu::Sampled("fast_object_mask", foTex.tex),
					VpvGpu::Storage("motion_gate", gateOut.tex)
				};
				float uK = 1.0f, uS0 = 0.0f, uS1 = 1.0f, uS2 = 2.0f;
				float uF0 = 1.0f, uF1 = 1.0f, uF2 = 1.0f;
				float uHasConf = 1.0f, uHasFb = 1.0f, uHardFb = 1.0f, uTraj = 0.0f, uFo = 0.0f, uEv = 1.0f, uRing = 0.0f;
				pl_shader_var v[14] = {
					VpvGpu::Var("u_k", &uK),
					VpvGpu::Var("u_ref_motion_slot_0", &uS0),
					VpvGpu::Var("u_ref_motion_slot_1", &uS1),
					VpvGpu::Var("u_ref_motion_slot_2", &uS2),
					VpvGpu::Var("u_frame_span_0", &uF0),
					VpvGpu::Var("u_frame_span_1", &uF1),
					VpvGpu::Var("u_frame_span_2", &uF2),
					VpvGpu::Var("u_motion_meta_has_conf", &uHasConf),
					VpvGpu::Var("u_motion_meta_has_fb", &uHasFb),
					VpvGpu::Var("u_enable_hard_fb_gate", &uHardFb),
					VpvGpu::Var("u_enable_traj_dilation", &uTraj),
					VpvGpu::Var("u_has_fast_obj_mask", &uFo),
					VpvGpu::Var("u_enable_evidence_motion_gate", &uEv),
					VpvGpu::Var("u_band_ring_ref_mask", &uRing)
				};
				ScopedSsboPool ssboGuard(wf.gpu);
				ssboGuard.pool.BeginRenderFrame(1u);
				Assert::IsTrue(VpvGpu::PassWithParamSsboOverflow(
					wf.gpu, wf.dispatch, ssboGuard.pool, "wave_d_t5_pass1a", hdr, TdV2::Gpu::Shaders::kPass1MotionGate,
					d, 4, v, 14, 1, 1, 0, 16, 16));
				return DownloadRgba32(wf.gpu, gateOut.tex, 3 * cw, ch);
			};

			const std::vector<float> gpuOut = runPass1A(mmTex.tex);
			for (int cy = 0; cy < ch; ++cy)
			{
				for (int cx = 0; cx < cw; ++cx)
				{
					const size_t ci = static_cast<size_t>(cy * cw + cx);
					const size_t gi = static_cast<size_t>((cy * (3 * cw) + cx) * 4);
					Assert::AreEqual(static_cast<float>(gateUnmeasuredAdj.gateL[ci]), gpuOut[gi + 0], 1e-4f,
						L"GPU Pass 1A gateL must match CPU on measured, occluded, and -1.0 unmeasured cells");
					Assert::AreEqual(0.0f, gpuOut[gi + 2], 1e-6f,
						L"GPU Pass 1A must NOT flag nonFiniteCell (z==1) for finite -1.0 FB sentinel");
				}
			}

			// Mandatory Rule-3 Negative Control: NaN in fbErrorPx MUST trip NonFiniteClosure on BOTH CPU and GPU!
			TdV2::CellMotionField mfNan = mf;
			mfNan.fbErrorPx[15] = std::numeric_limits<double>::quiet_NaN();
			TdV2::StandInRegistry nanStandIns;
			const TdV2::MotionGateResult nanCpu = TdV2::EvaluateCameraRelativeMotionGate(
				mfNan, &nanStandIns, true, 1, nullptr, false, 16, true);
			Assert::AreEqual(size_t(1), nanCpu.nonFiniteCells, L"Negative control: NaN fbErrorPx must increment nonFiniteCells on CPU");
			Assert::IsTrue(nanStandIns.IsActive(TdV2::StandInKind::NonFiniteClosure),
				L"Negative control: NaN fbErrorPx must engage NonFiniteClosure on CPU");

			mmBuf[static_cast<size_t>((3 * (3 * cw) + 3) * 4) + 3] = std::numeric_limits<float>::quiet_NaN();
			ScopedTex mmNanTex(wf.gpu);
			mmNanTex.tex = CreateRgba32Tex(wf.gpu, 3 * cw, ch, &mmBuf, false);
			const std::vector<float> gpuNanOut = runPass1A(mmNanTex.tex);
			const size_t gNanIdx = static_cast<size_t>((3 * (3 * cw) + 3) * 4);
			Assert::AreEqual(0.0f, gpuNanOut[gNanIdx + 0], 1e-6f, L"Negative control: NaN fbErrorPx must zero gateL on GPU");
			Assert::AreEqual(1.0f, gpuNanOut[gNanIdx + 2], 1e-6f, L"Negative control: NaN fbErrorPx must set nonFiniteCell=1 on GPU");
			wf.AssertCleanLog(L"T5_NegativeOneFbSentinel");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(T6_PackMotionAtlasP3WNonFbSafetyP2FbPropagationAndAsymmetricOccluder)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(T6_PackMotionAtlasP3WNonFbSafetyP2FbPropagationAndAsymmetricOccluder)
		{
			WarpCtx wf;
			wf.AssertReady();
			const int cw = 8, ch = 4;

			auto runAtlas = [&](
				pl_tex prevTex, pl_tex nextTex,
				bool prevHasOpp, bool prevWIsFb,
				bool prevIsFwd, float prevSign,
				float scaleX, float scaleY,
				std::vector<float>& outMv, std::vector<float>& outMm)
			{
				ScopedTex mvAtlas(wf.gpu), mmAtlas(wf.gpu);
				mvAtlas.tex = CreateRgba32Tex(wf.gpu, 3 * cw, ch, nullptr, true);
				mmAtlas.tex = CreateRgba32Tex(wf.gpu, 3 * cw, ch, nullptr, true);

				std::string mvHdr = VpvGpu::DefineInt("TD_BR_MCW", cw) +
					VpvGpu::DefineInt("TD_BR_MCH", ch) +
					VpvGpu::DefineInt("TD_BR_CELL_PX", 16) +
					VpvGpu::DefineInt("TD_BR_PREV_HAS_OPP", prevHasOpp ? 1 : 0) +
					VpvGpu::DefineInt("TD_BR_NEXT_HAS_OPP", 0) +
					VpvGpu::DefineInt("TD_BR_PREV_W_IS_FB", prevWIsFb ? 1 : 0) +
					VpvGpu::DefineInt("TD_BR_NEXT_W_IS_FB", 0) +
					VpvGpu::DefineInt("TD_BR_HAS_PREV_CAM", 0) +
					VpvGpu::DefineInt("TD_BR_HAS_NEXT_CAM", 0) +
					VpvGpu::DefineInt("TD_BR_HAS_CARRY_CAM", 0) +
					VpvGpu::DefineInt("TD_BR_CLS_CAMERA", static_cast<int>(TdV2::RegionMotionClass::Camera)) +
					VpvGpu::DefineInt("TD_BR_CLS_OBJECT", static_cast<int>(TdV2::RegionMotionClass::Object)) +
					VpvGpu::Define("TD_BR_STILL_SPEED", TdV2::kStillObjectSpeedPx) +
					VpvGpu::Define("TD_BR_HOMOG_W_FLOOR", TdV2::kHomographyDenominatorFloor);
				mvHdr += "bool td_br_is_bad(float v) { return (floatBitsToUint(v) & 0x7F800000u) == 0x7F800000u; }\n";

				pl_shader_desc descs[4] = {
					VpvGpu::Sampled("prev_field_tex", prevTex),
					VpvGpu::Sampled("next_field_tex", nextTex),
					VpvGpu::Storage("out_mv", mvAtlas.tex),
					VpvGpu::Storage("out_mm", mmAtlas.tex)
				};
				float uHasPrev = 1.0f, uHasNext = 0.0f;
				float uPrevIsFwd = prevIsFwd ? 1.0f : 0.0f;
				float uHasCarry1 = 0.0f;
				float uPrevSign = prevSign, uNextSign = 1.0f;
				float uSx = scaleX, uSy = scaleY;
				pl_shader_var vars[8] = {
					VpvGpu::Var("u_has_prev", &uHasPrev),
					VpvGpu::Var("u_has_next", &uHasNext),
					VpvGpu::Var("u_prev_is_fwd", &uPrevIsFwd),
					VpvGpu::Var("u_has_carry1", &uHasCarry1),
					VpvGpu::Var("u_prev_sign", &uPrevSign),
					VpvGpu::Var("u_next_sign", &uNextSign),
					VpvGpu::Var("u_vec_scale_x", &uSx),
					VpvGpu::Var("u_vec_scale_y", &uSy)
				};
				ScopedSsboPool ssboGuard(wf.gpu);
				ssboGuard.pool.BeginRenderFrame(1u);
				Assert::IsTrue(VpvGpu::PassWithParamSsboOverflow(
					wf.gpu, wf.dispatch, ssboGuard.pool, "wave_d_t6_atlas", mvHdr, TdV2::kShaderPackMotionAtlasBody,
					descs, 4, vars, 8, 1, 1, 0, 16, 16));
				outMv = DownloadRgba32(wf.gpu, mvAtlas.tex, 3 * cw, ch);
				outMm = DownloadRgba32(wf.gpu, mmAtlas.tex, 3 * cw, ch);
			};

			std::vector<float> dummyData(4u, 0.0f);
			ScopedTex dummyNext(wf.gpu);
			dummyNext.tex = CreateRgba32Tex(wf.gpu, 1, 1, &dummyData, false);

			// Scenario A (BLKR-2): P3 texture carries huge outSad_=500.0 in .w -> MUST write -1.0 (unmeasured), NEVER 500.0!
			{
				std::vector<float> p3Data(static_cast<size_t>(cw * ch * 4), 0.0f);
				for (int i = 0; i < cw * ch; ++i)
				{
					p3Data[static_cast<size_t>(i * 4 + 0)] = -4.0f;
					p3Data[static_cast<size_t>(i * 4 + 1)] = 2.0f;
					p3Data[static_cast<size_t>(i * 4 + 2)] = 0.9f;
					p3Data[static_cast<size_t>(i * 4 + 3)] = 500.0f; // P3 outSad_!
				}
				ScopedTex p3Tex(wf.gpu);
				p3Tex.tex = CreateRgba32Tex(wf.gpu, cw, ch, &p3Data, false);
				std::vector<float> mv, mm;
				runAtlas(p3Tex.tex, dummyNext.tex, /*prevHasOpp=*/false, /*prevWIsFb=*/false, false, 1.0f, 1.0f, 1.0f, mv, mm);
				Assert::AreEqual(1.0f, mm[1], 1e-6f);
				Assert::AreEqual(-1.0f, mm[3], 1e-6f, L"BLKR-2: P3 .w (outSad_) must NEVER be interpreted as fbPx");
			}

			// Scenario B (BLKR-2 + Asymmetric Rebase): At vScale=(0.5, 0.75), max(vScale.x, vScale.y) == 0.75 (distinct from 0.5!).
			// Output p=(0,0) samples srcP=(floor(0.5/0.5), floor(0.5/0.75)) = (1, 0) and p=(1,0) samples srcP=(3, 0).
			// Set srcP=(1,0) .w=1.6 and srcP=(3,0) .w=-1.0 -> cell (0,0) mm.w == 1.6 * 0.75 == 1.2f, cell (1,0) mm.w == -1.0f!
			{
				std::vector<float> p2Data(static_cast<size_t>(cw * ch * 4), 0.0f);
				const int srcMeasuredIdx = 0 * cw + 1;
				for (int i = 0; i < cw * ch; ++i)
				{
					p2Data[static_cast<size_t>(i * 4 + 0)] = -2.0f;
					p2Data[static_cast<size_t>(i * 4 + 1)] = 0.0f;
					p2Data[static_cast<size_t>(i * 4 + 2)] = 0.85f;
					p2Data[static_cast<size_t>(i * 4 + 3)] = (i == srcMeasuredIdx) ? 1.6f : -1.0f;
				}
				ScopedTex p2Tex(wf.gpu);
				p2Tex.tex = CreateRgba32Tex(wf.gpu, cw, ch, &p2Data, false);
				std::vector<float> mv, mm;
				runAtlas(p2Tex.tex, dummyNext.tex, /*prevHasOpp=*/false, /*prevWIsFb=*/true, false, 1.0f, 0.5f, 0.75f, mv, mm);
				Assert::AreEqual(1.2f, mm[3], 1e-4f, L"P2 .w FB must propagate and scale by max(vScale.x, vScale.y) == 0.75");
				Assert::AreEqual(-1.0f, mm[4 + 3], 1e-6f, L"P2 .w == -1.0 sentinel must stay -1.0");
			}

			// Scenario C (BLKR-2 !found fail-closed + Asymmetric Occluder True-Backward Proof):
			// Uniform +64 px (+4 cells) forward shift leaves x in [0..2] disoccluded on frame t, while x=5 receives landing from x=1!
			// On u_prev_is_fwd=1.0: cell (1,1) has NO forward vector landing within 1.5 cells -> MUST output ok=0.0, fb=-1.0 (NOT wrong-grid sp!);
			// meanwhile landed cell (5,1) MUST succeed (ok=1.0, mv.x=-64.0, fb=-1.0).
			// On true backward (u_prev_is_fwd=0.0): cell (1,1) on t's grid directly reports valid background vector (0, 0), ok=1.0!
			{
				std::vector<float> fwdField(static_cast<size_t>(cw * ch * 4), 0.0f);
				std::vector<float> bwdField(static_cast<size_t>(cw * ch * 4), 0.0f);
				for (int y = 0; y < ch; ++y)
				{
					for (int x = 0; x < cw; ++x)
					{
						const size_t off = static_cast<size_t>((y * cw + x) * 4);
						// All cells in frame t-1 jump +64 px (+4 cells) right -> nothing lands on x=0..2 in frame t; x=1 lands on x=5!
						fwdField[off + 0] = 64.0f;
						fwdField[off + 1] = 0.0f;
						fwdField[off + 2] = 0.95f;
						fwdField[off + 3] = 0.0f;

						// True backward on frame t's grid at x=1 knows exact t->t-1 motion (0,0) for revealed background.
						bwdField[off + 0] = 0.0f;
						bwdField[off + 1] = 0.0f;
						bwdField[off + 2] = 0.95f;
						bwdField[off + 3] = 0.0f;
					}
				}
				ScopedTex fwdTex(wf.gpu), bwdTex(wf.gpu);
				fwdTex.tex = CreateRgba32Tex(wf.gpu, cw, ch, &fwdField, false);
				bwdTex.tex = CreateRgba32Tex(wf.gpu, cw, ch, &bwdField, false);

				std::vector<float> mvFwd, mmFwd, mvBwd, mmBwd;
				runAtlas(fwdTex.tex, dummyNext.tex, false, false, /*prevIsFwd=*/true, -1.0f, 1.0f, 1.0f, mvFwd, mmFwd);
				runAtlas(bwdTex.tex, dummyNext.tex, false, true,  /*prevIsFwd=*/false, 1.0f, 1.0f, 1.0f, mvBwd, mmBwd);

				const size_t disoccCell = static_cast<size_t>((1 * (3 * cw) + 1) * 4);
				const size_t landedCell = static_cast<size_t>((1 * (3 * cw) + 5) * 4);
				Assert::AreEqual(0.0f, mmFwd[disoccCell + 1], 1e-6f,
					L"BLKR-2: u_prev_is_fwd !found must set ok=false instead of silently using wrong-grid sp vector");
				Assert::AreEqual(-1.0f, mmFwd[disoccCell + 3], 1e-6f,
					L"BLKR-2: u_prev_is_fwd !found must set fb=-1.0");
				Assert::AreEqual(1.0f, mmFwd[landedCell + 1], 1e-6f,
					L"u_prev_is_fwd landed cell (5,1) must report ok=1.0");
				Assert::AreEqual(-64.0f, mvFwd[landedCell + 0], 1e-4f,
					L"u_prev_is_fwd landed cell (5,1) must invert +64 px forward vector to -64 px backward");
				Assert::AreEqual(-1.0f, mmFwd[landedCell + 3], 1e-6f,
					L"u_prev_is_fwd landed cell must keep unmeasured fb=-1.0");
				Assert::AreEqual(1.0f, mmBwd[disoccCell + 1], 1e-6f,
					L"True backward field must deliver valid t->t-1 vector on cell (1,1)");
				Assert::AreEqual(0.0f, mvBwd[disoccCell + 0], 1e-5f);
			}
			wf.AssertCleanLog(L"T6_PackMotionAtlas");
		}
	};
}
}
