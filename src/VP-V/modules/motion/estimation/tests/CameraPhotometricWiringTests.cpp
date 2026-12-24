// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// R3 WIRING (b9ae2c34e, 0dc594f86; audit4 group D, gate-CE-camfix-tests MUST 2): the direct photometric refinement inside the per-pair
// fit and its link surfaces. The fit side: the outcome per path (no luma, the resolution rule at two frame heights and two forms),
// a refined model replaces the vector model and the record's signals are rebuilt on it, a fall-back keeps the vector model, and a pair
// without a PhotometricInput (or with a skipped one) gives the byte-identical record. The link side: one counter per outcome, the
// "cpu reference" status line with the four GPU failure counters, the two decisions' engage rules, the line in CollectStatus, and the
// producer passing the luma pair only at its exact size. CPU only.
#include "CameraLinkTestSupport.h"
#include "PhotometricRefineScenes.h"
#include <VP-V/modules/control/skeleton/SkeletonSettings.h>
#include <VP-V/modules/motion/estimation/global_model/PhotometricVerdict.h>
#include <VP-V/modules/motion/estimation/global_model/CameraTestSeams.h>
#include <VP-V/modules/motion/estimation/global_model/PhotometricWiring.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraFitProducer.h>
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraFitStatus.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraLinkCore.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraRecordPool.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraSettings.h>

#ifdef _WIN32
#include <d3d11.h>
#include <wrl/client.h>
#pragma comment(lib, "d3d11.lib")
#endif

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace
	{
		using namespace CameraModel;
		using CameraSynth::Field;
		using CameraSynth::GridSpec;

		// A frame of `frameW` x `frameH` source px on the 16-px grid that covers it (the field grid rows give the rule's frame rows).
		struct Frame
		{
			int frameW, frameH;
			GridSpec Grid() const { GridSpec g; g.w = (frameW + 15) / 16; g.h = (frameH + 15) / 16; g.blockSize = 16; return g; }
			int Rows() const { return Grid().h * 16; }
		};

		// The luma pair of a pan by tx source px at form s (sourcePxPerPixel), rendered from the R3 scene waves.
		struct LumaPair
		{
			std::vector<uint8_t> a, b;
			int w = 0, h = 0;
			double s = 0;
			LumaPair(const Frame& fr, double s_, double tx, double ty, uint64_t seed = 21)
			{
				s = s_;
				w = static_cast<int>(fr.frameW / s);
				h = static_cast<int>(fr.frameH / s);
				const std::vector<R3Scenes::Wave> waves = R3Scenes::MakeWaves(seed, s, 90.0);
				a = R3Scenes::To8(R3Scenes::RenderD(w, h, s, std::vector<R3Scenes::Layer>(1, R3Scenes::Shifted(waves, 0, 0)), 1.0, 0.0, 1, 1.0));
				b = R3Scenes::To8(R3Scenes::RenderD(w, h, s, std::vector<R3Scenes::Layer>(1, R3Scenes::Shifted(waves, tx, ty)), 1.0, 0.0, 2, 1.0));
			}
			LumaPairView View() const { return R3Scenes::View8(a, b, w, h, s); }
		};

		// The vector field of the pan (tx, ty) on the frame's grid, light noise, picture = the frame.
		Field PanField(const Frame& fr, double tx, double ty)
		{
			Field f(fr.Grid(), R3Scenes::Pic(fr.frameW, fr.frameH));
			f.FromModel(CameraSynth::PanModel(tx, ty));
			f.AddNoise(0.05, 4242);
			return f;
		}

		// One fit of the field's pair, with or without a PhotometricInput (fresh fitter: no history).
		CameraMotion FitOnce(const Field& f, PhotometricInput* photo)
		{
			Fitter fitter;
			PairInput in = f.Input(1.0 / 24, 5);
			in.photometric = photo;
			return fitter.Fit(in);
		}

		std::vector<uint8_t> Pod(const CameraMotion& r)
		{
			std::vector<uint8_t> b(CameraLink::RecordPodBytesOf(r), 0);
			const size_t n = CameraLink::EncodeRecordPod(r, b.data(), b.size());
			b.resize(n);
			return b;
		}

		std::wstring OutcomeWide(PhotometricOutcome o)
		{
			const char* text = CameraModel::PhotometricOutcomeText(o);
			if (text != nullptr && *text != '\0')
				return std::wstring(text, text + std::strlen(text));
			return std::to_wstring(static_cast<int>(o));
		}

		// R-H2 / R-M4 (restored from r2/fix-camera 1757b900c; camera fix review 2026-11-28): the shared WARP rig of the GPU worker
		// tests below.
		struct GpuRig
		{
			Microsoft::WRL::ComPtr<ID3D11Device> dev;
			Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx;
			int w = 0, h = 0;
			double s = 4.0, trueTx = 10.0, bias = 0.6;
			std::shared_ptr<const std::vector<uint8_t>> luma[6];
			GpuRig()
			{
				const D3D_FEATURE_LEVEL levels[2] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
				std::string devName;
				HRESULT hr = ExtendedRangeGpuProbe::CreateTestD3d11Device(0, levels, 2,
					dev.GetAddressOf(), nullptr, ctx.GetAddressOf(), &devName);
				if (FAILED(hr))
					hr = ExtendedRangeGpuProbe::CreateTestD3d11Device(0, levels + 1, 1,
						dev.GetAddressOf(), nullptr, ctx.GetAddressOf(), &devName);
				Assert::IsTrue(SUCCEEDED(hr) && dev != nullptr && ctx != nullptr, L"D3D11 device required");
				const Frame uhd{ 3840, 2160 };
				w = static_cast<int>(uhd.frameW / s);
				h = static_cast<int>(uhd.frameH / s);
				const std::vector<R3Scenes::Wave> waves = R3Scenes::MakeWaves(29, s, 90.0);
				for (int i = 0; i < 6; ++i)
				{
					const std::vector<R3Scenes::Layer> layer(1, R3Scenes::Shifted(waves, trueTx * i, 0.0));
					const uint64_t dither = static_cast<uint64_t>(10 + i);
					luma[i] = std::make_shared<const std::vector<uint8_t>>(R3Scenes::To8(R3Scenes::RenderD(w, h, s, layer, 1.0, 0.0, dither, 1.0)));
				}
			}
			CameraLink::CameraFitJob Job(uint64_t seq, uint64_t fromId, uint64_t toId) const
			{
				CameraLink::CameraFitJob j = CameraLinkTest::PanJob(seq, trueTx + bias);
				auto f = std::make_shared<CameraLink::FieldCopy>(*j.field);
				f->pairFrom = fromId;
				f->pairTo = toId;
				f->haveP2 = true;
				f->p2Epoch = 1;
				j.field = std::move(f);
				j.lumaFrom = luma[fromId];
				j.lumaTo = luma[toId];
				j.lumaW = w;
				j.lumaH = h;
				j.lumaStep = s;
				return j;
			}
			// The WARP adapter's LUID (IDXGIDevice of the WARP device).
			bool Luid(uint32_t* low, int32_t* high, std::string* name) const
			{
				Microsoft::WRL::ComPtr<IDXGIDevice> dxgi;
				Microsoft::WRL::ComPtr<IDXGIAdapter> ad;
				DXGI_ADAPTER_DESC desc = {};
				if (FAILED(dev.As(&dxgi)) || FAILED(dxgi->GetAdapter(ad.GetAddressOf())) || FAILED(ad->GetDesc(&desc)))
					return false;
				*low = desc.AdapterLuid.LowPart;
				*high = desc.AdapterLuid.HighPart;
				name->clear();
				for (const wchar_t* p = desc.Description; *p; ++p)
					*name += (*p < 128) ? static_cast<char>(*p) : '?';
				return true;
			}
		};
	}

	TEST_CLASS(CameraPhotometricWiringTests)
	{
	public:
		TEST_METHOD(TheOutcomeFollowsTheLumaAndTheResolutionRulePerPath)
		{
			const Frame hd{ 1920, 1080 }, uhd{ 3840, 2160 };
			// The rule itself, from its own constants (no resolution literal in the product): s 4 fails at the 1080 grid's rows and passes at
			// 2160; s 2 passes at 1080.
			Assert::IsFalse(PhotometricFormPasses(4.0, hd.Rows()), L"premise: the quarter form is too coarse at 1080");
			Assert::IsTrue(PhotometricFormPasses(4.0, uhd.Rows()), L"premise: the quarter form is fine at 2160");
			Assert::IsTrue(PhotometricFormPasses(2.0, hd.Rows()), L"premise: the half form is fine at 1080");
			const double tx = 6.0, ty = -2.0;
			// (a) no luma: a PhotometricInput without planes.
			{
				const Field f = PanField(hd, tx, ty);
				PhotometricInput photo;
				FitOnce(f, &photo);
				Assert::IsTrue(photo.outcome == PhotometricOutcome::SkippedNoLuma, L"no luma pair: skipped (no luma)");
			}
			// (b) s 4 at 1080 rows: the resolution rule skips it.
			{
				const Field f = PanField(hd, tx, ty);
				const LumaPair lp(hd, 4.0, tx, ty);
				PhotometricInput photo;
				photo.luma = lp.View();
				FitOnce(f, &photo);
				Assert::IsTrue(photo.outcome == PhotometricOutcome::SkippedResolution, L"quarter form at 1080: skipped (resolution)");
			}
			// (c) s 4 at 2160 rows and (d) s 2 at 1080 rows: vectors biased by 0.6 px (strictly inside R3's
			// 3 * 0.25 = 0.75 px PhotometricVerdict agreement gate) must actively refine back to the true luma pan
			// while the same-input vector-only negative control remains stuck at the biased pan.
			const double bias = 0.6;
			{
				const Field f = PanField(uhd, tx + bias, ty);
				const CameraMotion vecOnly = FitOnce(f, nullptr);
				Assert::IsTrue(vecOnly.valid && std::fabs(vecOnly.params.h[2] - tx) > 0.4,
					L"same-input negative control (4K): vector-only fit stays stuck on biased pan");
				const LumaPair lp(uhd, 4.0, tx, ty);
				PhotometricInput photo;
				photo.luma = lp.View();
				const CameraMotion r = FitOnce(f, &photo);
				Assert::IsTrue(photo.outcome == PhotometricOutcome::Refined,
					(L"quarter form at 2160 must refine biased vectors, outcome " + OutcomeWide(photo.outcome)).c_str());
				Assert::IsTrue(photo.result.status == RefineStatus::Refined,
					L"quarter form at 2160 must report RefineStatus::Refined");
				Assert::IsTrue(r.valid && (r.verdictFlags & kVerdictPhotometricDisagreement) == 0,
					L"quarter form at 2160 agreeing refine must not flag photometric disagreement");
				Assert::IsTrue(std::fabs(r.params.h[2] - tx) < 0.05 && std::fabs(r.params.h[5] - ty) < 0.05,
					L"quarter form at 2160 recovers true luma pan within 0.05 px");
			}
			{
				const Field f = PanField(hd, tx + bias, ty);
				const CameraMotion vecOnly = FitOnce(f, nullptr);
				Assert::IsTrue(vecOnly.valid && std::fabs(vecOnly.params.h[2] - tx) > 0.4,
					L"same-input negative control (1080): vector-only fit stays stuck on biased pan");
				const LumaPair lp(hd, 2.0, tx, ty);
				PhotometricInput photo;
				photo.luma = lp.View();
				const CameraMotion r = FitOnce(f, &photo);
				Assert::IsTrue(photo.outcome == PhotometricOutcome::Refined,
					(L"half form at 1080 must refine biased vectors, outcome " + OutcomeWide(photo.outcome)).c_str());
				Assert::IsTrue(photo.result.status == RefineStatus::Refined,
					L"half form at 1080 must report RefineStatus::Refined");
				Assert::IsTrue(r.valid && (r.verdictFlags & kVerdictPhotometricDisagreement) == 0,
					L"half form at 1080 agreeing refine must not flag photometric disagreement");
				Assert::IsTrue(std::fabs(r.params.h[2] - tx) < 0.05 && std::fabs(r.params.h[5] - ty) < 0.05,
					L"half form at 1080 recovers true luma pan within 0.05 px");
			}
		}

		TEST_METHOD(ARefinedModelReplacesTheVectorModelAndTheSignalsAreRebuiltOnIt)
		{
			// The vectors say the pan is 0.6 px longer than the luma shows: the refine moves the model to the luma's pan.
			const Frame hd{ 1920, 1080 };
			const double tx = 6.0, ty = -2.0, bias = 0.6;
			const Field f = PanField(hd, tx + bias, ty);
			const CameraMotion vectorOnly = FitOnce(f, nullptr);
			Assert::IsTrue(vectorOnly.valid && std::fabs(vectorOnly.params.h[2] - (tx + bias)) < 0.1, L"premise: the vector fit takes the biased pan");
			const LumaPair lp(hd, 2.0, tx, ty);
			PhotometricInput photo;
			photo.luma = lp.View();
			const CameraMotion r = FitOnce(f, &photo);
			Assert::IsTrue(photo.outcome == PhotometricOutcome::Refined, L"the refine is applied");
			Assert::IsTrue(photo.result.status == RefineStatus::Refined);
			Assert::IsTrue(std::fabs(r.params.h[2] - tx) < 0.1 && std::fabs(r.params.h[5] - ty) < 0.1, L"the record carries the refined (luma) model");
			Assert::IsTrue(std::fabs(r.params.h[2] - photo.result.model.h[2]) < 1e-9, L"exactly the refine's model");
			// The signals are rebuilt on the refined model: against the biased vectors its residuals are larger than the vector model's, so
			// the precision signal drops (built from the vector model it would be unchanged).
			Assert::IsTrue(r.signals.precision < vectorOnly.signals.precision,
				(L"the precision signal is rebuilt on the refined model (" + std::to_wstring(r.signals.precision) + L" vs "
					+ std::to_wstring(vectorOnly.signals.precision) + L")").c_str());
		}

		// Restored from r2/fix-camera ea0bb8fc6 (N1 production present at c9a7: GlobalModelFit.cpp Finish(consistency)).
		TEST_METHOD(TheVectorConsistencySignalsStayTheVectorFitsAfterARefine)
		{
			// N1 (camera fix 2026-11-28): the backward-check and inlier-share signals measure the VECTOR fields' self-consistency.
			// Judged on the refined model against the unrefined (biased) vectors they fell, and real crowd pairs lost usable
			// (0.898 -> 0.831 on the coded yardstick). They stay the vector fit's; the published model is the refined one.
			const Frame hd{ 1920, 1080 };
			const double tx = 6.0, ty = -2.0, bias = 0.6;
			Field f(hd.Grid(), R3Scenes::Pic(hd.frameW, hd.frameH));
			f.FromModel(CameraSynth::PanModel(tx + bias, ty), true);   // forward AND backward vectors carry the same bias
			f.AddNoise(0.05, 4242);
			const CameraMotion vectorOnly = FitOnce(f, nullptr);
			Assert::IsTrue(vectorOnly.valid && vectorOnly.signals.haveBackward, L"premise: a vector fit with a backward check");
			const LumaPair lp(hd, 2.0, tx, ty);
			PhotometricInput photo;
			photo.luma = lp.View();
			const CameraMotion r = FitOnce(f, &photo);
			Assert::IsTrue(photo.outcome == PhotometricOutcome::Refined, L"the refine is applied");
			Assert::IsTrue(std::fabs(r.params.h[2] - tx) < 0.1, L"the record publishes the refined model");
			Assert::AreEqual(vectorOnly.signals.inverse, r.signals.inverse, 1e-12, L"the backward check is the vector fit's");
			Assert::AreEqual(vectorOnly.signals.inlierShare, r.signals.inlierShare, 1e-12, L"the inlier share is the vector fit's");
			Assert::IsTrue(r.confidence >= 0.5 && ReasonUsable(r.reason), L"a verified refine does not cost the record its usability");
		}

		// Restored from r2/fix-camera 1757b900c + d2f6fb209 (R-M3 production present at c9a7: HistoryRates).
		TEST_METHOD(TheTemporalHistoryTakesTheVectorRatesWhenTheRefineMovedTheModel)
		{
			// R-M3 (camera fix review 2026-11-28): after N1 a refined record's temporal consistency is judged on the VECTOR fit's rates,
			// so the history must hold vector rates too (like with like). Over a sequence whose vectors carry a steady bias that R3
			// removes, the signals of the refined run equal those of the vector-only run pair for pair, while every published model is
			// the refined one.
			const Frame hd{ 1920, 1080 };
			const double tx = 6.0, ty = -2.0, bias = 0.6;
			Field f(hd.Grid(), R3Scenes::Pic(hd.frameW, hd.frameH));
			f.FromModel(CameraSynth::PanModel(tx + bias, ty), true);
			f.AddNoise(0.05, 4242);
			const LumaPair lp(hd, 2.0, tx, ty);
			Fitter vec, ref;
			int refinedPairs = 0;
			for (uint64_t seq = 5; seq < 11; ++seq)
			{
				PairInput a = f.Input(1.0 / 24, seq);
				const CameraMotion rv = vec.Fit(a);
				PhotometricInput photo;
				photo.luma = lp.View();
				PairInput b = f.Input(1.0 / 24, seq);
				b.photometric = &photo;
				const CameraMotion rr = ref.Fit(b);
				if (photo.outcome == PhotometricOutcome::Refined)
				{
					++refinedPairs;
					Assert::IsTrue(std::fabs(rr.params.h[2] - tx) < 0.1, L"the published model is the refined one");
				}
				Assert::AreEqual(rv.signals.temporal, rr.signals.temporal, 1e-9,
					(L"temporal signal like with like at seq " + std::to_wstring(seq)).c_str());
				// The early-exit seed of each fit is the PUBLISHED previous record (refined in one run), so the two runs' vector models
				// differ by ~1e-5 px from the second pair on; the backward check follows that within 1e-4 (r2 waiver
				// WAIVER-CAM-RM3-SEED-TOL, d2f6fb209).
				Assert::AreEqual(rv.signals.inverse, rr.signals.inverse, 1e-4);
				Assert::AreEqual(rv.confidence >= 0.5, rr.confidence >= 0.5, L"the same usability");
			}
			Assert::IsTrue(refinedPairs >= 4, L"premise: R3 moved the model on most pairs");
		}

		TEST_METHOD(AFallBackKeepsTheVectorModelAndTheRecord)
		{
			// The luma pair moves the OTHER way (a pan the vectors do not show): the verification refuses the warp,
			// keeps the vector model bit-for-bit, and visibly demotes the record via kVerdictPhotometricDisagreement (CE-WATER-C3).
			const Frame hd{ 1920, 1080 };
			const double tx = 6.0, ty = -2.0;
			const Field f = PanField(hd, tx, ty);
			const CameraMotion vectorOnly = FitOnce(f, nullptr);
			Assert::IsTrue(vectorOnly.valid && ReasonUsable(vectorOnly.reason) && vectorOnly.confidence >= 0.5,
				L"same-input negative control: vector-only fit is usable without photometric check");
			const LumaPair lp(hd, 2.0, -tx, -ty, 33);
			PhotometricInput photo;
			photo.luma = lp.View();
			const CameraMotion r = FitOnce(f, &photo);
			Assert::IsTrue(photo.outcome == PhotometricOutcome::FellBack, (L"the refine fell back, outcome " + OutcomeWide(photo.outcome)).c_str());
			Assert::IsTrue(photo.result.status != RefineStatus::Refined, L"its own status says why (not refined)");
			Assert::IsTrue(vectorOnly.params.type == r.params.type, L"the vector model type is kept");
			for (int k = 0; k < 9; ++k)
				Assert::AreEqual(vectorOnly.params.h[k], r.params.h[k], L"the vector model is kept, bit for bit");
			Assert::IsTrue(r.reason == Reason::Ambiguous, L"opposite-direction luma disagreement demotes reason to Ambiguous");
			Assert::IsTrue((r.verdictFlags & kVerdictPhotometricDisagreement) != 0, L"kVerdictPhotometricDisagreement is visibly set");
			Assert::IsFalse(ReasonUsable(r.reason), L"demoted record is not usable");
			Assert::IsTrue(r.confidence < 0.5, L"demoted confidence drops below 0.5");
		}

		TEST_METHOD(WithoutAPhotometricInputOrWithASkipTheRecordIsByteIdentical)
		{
			const Frame hd{ 1920, 1080 };
			const Field f = PanField(hd, 6.0, -2.0);
			const std::vector<uint8_t> none = Pod(FitOnce(f, nullptr));
			Assert::IsTrue(!none.empty(), L"premise: the record encodes");
			PhotometricInput noLuma;
			Assert::IsTrue(Pod(FitOnce(f, &noLuma)) == none, L"a skipped (no luma) refine changes nothing");
			const LumaPair lp(hd, 4.0, 6.0, -2.0);
			PhotometricInput coarse;
			coarse.luma = lp.View();
			Assert::IsTrue(Pod(FitOnce(f, &coarse)) == none, L"a skipped (resolution) refine changes nothing");
			Assert::IsTrue(coarse.outcome == PhotometricOutcome::SkippedResolution, L"premise: it was the resolution skip");
		}

		// Renamed to what it tests (r2/fix-camera c54a2f696, audit L4; body unchanged).
		TEST_METHOD(TheVerdictPassesAnAgreeingRefineAndDemotesAGeometricOrBrightnessDisagreement)
		{
			// 1. Agreeing sub-3-sigma refine (correctionPx = 0.3 <= 3 * 0.25 = 0.75): passes through unchanged.
			const Params vecModel = R3Scenes::Translation(1.5, -0.5);
			RefineResult in;
			in.status = RefineStatus::Refined;
			in.model = R3Scenes::Translation(1.25, -0.5);
			in.correctionPx = 0.3;
			in.residualBefore = 4.0;
			in.residualAfter = 2.0;
			bool disagreed = true;
			const RefineResult out = PhotometricVerdict(vecModel, in, 0.25, &disagreed);
			Assert::IsFalse(disagreed, L"agreeing refine does not flag disagreement");
			Assert::IsTrue(out.status == in.status);
			for (int k = 0; k < 9; ++k)
				Assert::AreEqual(in.model.h[k], out.model.h[k]);
			Assert::AreEqual(in.correctionPx, out.correctionPx);
			Assert::AreEqual(in.residualBefore, out.residualBefore);
			Assert::AreEqual(in.residualAfter, out.residualAfter);

			// 2. Live PhotometricVerdict (CE-WATER-C3): > 3-sigma geometric disagreement refuses the warp and restores vecModel.
			RefineResult farIn = in;
			farIn.model = R3Scenes::Translation(3.0, -0.5);
			farIn.correctionPx = 1.5;   // > 3 * 0.25 = 0.75 px
			bool farDisagreed = false;
			const RefineResult farOut = PhotometricVerdict(vecModel, farIn, 0.25, &farDisagreed);
			Assert::IsTrue(farDisagreed, L"> 3-sigma geometric correction flags disagreement");
			Assert::IsTrue(farOut.status == RefineStatus::FellBackTooFar, L"discordant warp demoted to FellBackTooFar");
			for (int k = 0; k < 9; ++k)
				Assert::AreEqual(vecModel.h[k], farOut.model.h[k], L"vector model restored bit-for-bit on geometric disagreement");

			// 3. Brightness-constancy disagreement on FellBackNoImprovement above gradient floor vs quantization-floor negative control.
			RefineResult brightFail;
			brightFail.status = RefineStatus::FellBackNoImprovement;
			brightFail.model = vecModel;
			brightFail.residualBefore = 12.0;
			brightFail.residualAfter = 14.0;   // > kPhotometricBrightnessFloorCodes2 (8.0)
			bool brightDisagreed = false;
			(void)PhotometricVerdict(vecModel, brightFail, 0.25, &brightDisagreed);
			Assert::IsTrue(brightDisagreed, L"brightness-constancy failure flags disagreement");

			RefineResult quantNoise = brightFail;
			quantNoise.residualBefore = 0.2;
			quantNoise.residualAfter = 0.25;   // <= kPhotometricQuantFloorCodes2 (1.125)
			bool quantDisagreed = true;
			(void)PhotometricVerdict(vecModel, quantNoise, 0.25, &quantDisagreed);
			Assert::IsFalse(quantDisagreed, L"quantization-floor rounding wobble must not false-trigger disagreement");
		}

		// Restored from r2/fix-camera 94d4b2846 + 1757b900c (H3; the removed shear guard is not a switch any more, owner 2026-11-28).
		TEST_METHOD(TheFitRefinementsLineShowsEverySwitchThatIsOn)
		{
			// H3: a fitter refinement that is on changes what the camera publishes, so it is never silent.
			Assert::IsTrue(CameraLink::FitRefinementsLine(false, false, false).empty(), L"all off: no line");
			const std::string one = CameraLink::FitRefinementsLine(false, false, true);
			Assert::IsTrue(one.find("static-camera hypothesis") != std::string::npos && one.find("water") == std::string::npos,
				L"only the one that is on");
			const std::string all = CameraLink::FitRefinementsLine(true, true, true);
			for (const char* part : { "water block exclusion", "dynamic-texture detector", "static-camera hypothesis" })
				Assert::IsTrue(all.find(part) != std::string::npos, L"each refinement that is on is named");
			Assert::IsTrue(all.back() != ';', L"no trailing separator");
		}

		// Restored from r2/fix-camera 94d4b2846 (M1 production present at c9a7: kPhotometricKneeCostPerSigma2).
		TEST_METHOD(GrainyExactFitIsNotAPhotometricDisagreement)
		{
			// M1 (camera audit 2026-11-28): an EXACT model on a grainy pair (grain sigma ~4 codes per frame, the content mix's
			// 24p film) must not be called a brightness-constancy failure. A real refine over the true translation measures the
			// grain's own cost and robust sigma; the verdict sees them on the "already at the optimum" exit (FellBackNoImprovement).
			// Before M1 the absolute 8 codes^2 floor flagged it (demoting the record to Ambiguous); now the cost is compared with the
			// Huber knee cost at the refine's own sigma. Positive control: a structured residual above the knee cost still flags.
			const int w = 480, h = 270;
			const double s = 2.0, tx = 3.0, ty = -1.0;
			const double grainAmp = 4.0 * std::sqrt(3.0);   // uniform +-amp: sigma = amp / sqrt(3) = 4 codes per frame
			const std::vector<R3Scenes::Wave> waves = R3Scenes::MakeWaves(11, s, 90.0);
			const std::vector<R3Scenes::Layer> layerA(1, R3Scenes::Shifted(waves, 0, 0));
			const std::vector<R3Scenes::Layer> layerB(1, R3Scenes::Shifted(waves, tx, ty));
			const std::vector<uint8_t> a = R3Scenes::To8(R3Scenes::RenderD(w, h, s, layerA, 1.0, 0.0, 21, grainAmp));
			const std::vector<uint8_t> b = R3Scenes::To8(R3Scenes::RenderD(w, h, s, layerB, 1.0, 0.0, 22, grainAmp));
			const Params exact = R3Scenes::Translation(tx, ty);
			InlierMask none;
			const Rect pic = R3Scenes::Pic(static_cast<int>(w * s), static_cast<int>(h * s));
			const RefineResult real = PhotometricRefine(exact, R3Scenes::View8(a, b, w, h, s), pic, none);
			Assert::IsTrue(real.status == RefineStatus::Refined || real.status == RefineStatus::FellBackNoImprovement,
				L"the refine ran on the grainy pair");
			Assert::IsTrue(real.robustSigma > 4.0, L"the grain's temporal residual sigma is above 4 codes (two frames of sigma 4)");
			Assert::IsTrue(real.residualBefore > kPhotometricBrightnessFloorCodes2,
				L"the grain alone costs more than the old absolute floor (8 codes^2)");
			bool realDisagreed = true;
			(void)PhotometricVerdict(exact, real, 0.25, &realDisagreed);
			Assert::IsFalse(realDisagreed, L"the real refine of an exact grainy fit is not a disagreement");

			RefineResult atOptimum = real;   // the exact fit's own exit when the refine finds nothing better
			atOptimum.status = RefineStatus::FellBackNoImprovement;
			atOptimum.model = exact;
			atOptimum.correctionPx = 0.0;
			atOptimum.residualAfter = real.residualBefore;
			atOptimum.residualBefore = real.residualBefore;
			bool optDisagreed = true;
			(void)PhotometricVerdict(exact, atOptimum, 0.25, &optDisagreed);
			Assert::IsFalse(optDisagreed, L"grain at the optimum is noise, not a brightness-constancy failure (M1)");

			RefineResult structured = atOptimum;   // the same sigma, a cost well above the knee: structure the model leaves behind
			const double kneeCost = kPhotometricKneeCostPerSigma2 * real.robustSigma * real.robustSigma;
			structured.residualAfter = structured.residualBefore = 1.5 * kneeCost;
			bool structDisagreed = false;
			(void)PhotometricVerdict(exact, structured, 0.25, &structDisagreed);
			Assert::IsTrue(structDisagreed, L"a residual above the Huber knee cost at the refine's own sigma still flags");
		}

		TEST_METHOD(EachOutcomeHasItsCounterAndTheLineAndDecisionsShowThem)
		{
			using O = PhotometricOutcome;
			CameraLink::FitCounters c;
			c.NotePhotometric(O::NotAttempted);
			Assert::AreEqual(uint64_t(0), c.photoRefined.load() + c.photoFellBack.load() + c.photoSkippedNoLuma.load()
				+ c.photoSkippedResolution.load() + c.photoSkippedOther.load(), L"not attempted counts nothing");
			const O outs[] = { O::Refined, O::FellBack, O::SkippedNoLuma, O::SkippedResolution, O::SkippedOther };
			for (O o : outs)
				c.NotePhotometric(o);
			Assert::AreEqual(uint64_t(1), c.photoRefined.load());
			Assert::AreEqual(uint64_t(1), c.photoFellBack.load());
			Assert::AreEqual(uint64_t(1), c.photoSkippedNoLuma.load());
			Assert::AreEqual(uint64_t(1), c.photoSkippedResolution.load());
			Assert::AreEqual(uint64_t(1), c.photoSkippedOther.load());
			const std::string line = CameraLink::PhotometricStatusLine(c);
			Assert::IsTrue(line.find("cpu reference") != std::string::npos, L"the line says the path is the CPU reference");
			for (const char* gpu : { "unavailable", "limit", "ensure", "readback" })
				Assert::IsTrue(line.find(gpu) != std::string::npos, L"the line shows each GPU failure counter");

			auto Engaged = [](const std::vector<FallbackCatalog::Decision>& d, const char* id) {
				for (const FallbackCatalog::Decision& x : d)
					if (x.id == id)
						return x.engaged;
				Assert::Fail(L"decision missing");
				return false;
			};
			// not_running: only when nothing ran and something was skipped, and only with P7 in the graph.
			CameraLink::FitCounters fresh;
			Assert::IsFalse(Engaged(CameraLink::PhotometricDecisions(fresh, true), CameraLink::kIdPhotometricNotRunning), L"nothing at all: released");
			CameraLink::FitCounters skipped;
			skipped.NotePhotometric(O::SkippedNoLuma);
			Assert::IsTrue(Engaged(CameraLink::PhotometricDecisions(skipped, true), CameraLink::kIdPhotometricNotRunning), L"only skips: engaged");
			Assert::IsFalse(Engaged(CameraLink::PhotometricDecisions(skipped, false), CameraLink::kIdPhotometricNotRunning), L"no P7 in the graph: released");
			skipped.NotePhotometric(O::FellBack);
			Assert::IsFalse(Engaged(CameraLink::PhotometricDecisions(skipped, true), CameraLink::kIdPhotometricNotRunning), L"one ran: released");
			// gpu_failed: when any GPU failure counter is non-zero (each one alone), with P7 in the graph.
			Assert::IsFalse(Engaged(CameraLink::PhotometricDecisions(fresh, true), CameraLink::kIdPhotometricGpuFailed));
			std::atomic<uint64_t> CameraLink::FitCounters::* const gpuCounters[] = { &CameraLink::FitCounters::photoGpuUnavailable,
				&CameraLink::FitCounters::photoGpuLimit, &CameraLink::FitCounters::photoGpuEnsure, &CameraLink::FitCounters::photoGpuReadback };
			for (auto m : gpuCounters)
			{
				CameraLink::FitCounters g;
				(g.*m).store(1);
				Assert::IsTrue(Engaged(CameraLink::PhotometricDecisions(g, true), CameraLink::kIdPhotometricGpuFailed), L"a GPU failure engages it");
				Assert::IsFalse(Engaged(CameraLink::PhotometricDecisions(g, false), CameraLink::kIdPhotometricGpuFailed), L"not without P7");
			}
		}

		TEST_METHOD(TheActiveLinkCollectsThePhotometricLine)
		{
			CameraLinkTest::Rig rig;
			FrameAnalysis::Store store;
			CameraLink::CameraLinkCore core(store);
			CameraLink::CameraLinkSettings s;
			s.p7Wanted = true;
			s.deterministic = true;
			core.OnSettings(s);
			core.AttachGraph(rig.table.get(), rig.bytes.get(), rig.indicator.get());
			std::vector<std::string> lines;
			core.CollectStatus(lines);
			const std::string expected = CameraLink::PhotometricStatusLine(core.Counters());
			bool found = false;
			for (const std::string& l : lines)
				found = found || l == expected;
			Assert::IsTrue(found, L"CollectStatus carries the photometric line while the link is active");
		}

		TEST_METHOD(PmotionSplitObjectLayerKeptUnflooredIsCountedAndShown)
		{
			// P-MOTION SPLIT-VIS (123dac8ce): an option-(c) size choice whose exclusive object set (object-seed inliers that are not
			// camera inliers, both under the FLOOR threshold) is below MinimalCount keeps the old refine of the object layer. That case
			// is counted (Fitter::SizeObjFloorRefineSkipped) and must reach the link: FitCounters::sizeObjFloorRefineSkipped and the
			// token "object layer kept unfloored" on the camera fit status line, only while the count is > 0.
			//
			// Fixture (derived; 4K grid, 16-px blocks, NVOF quantum 0.25 px so the Camfix-R2 robust raise is open):
			// - floor precision = max(0.25 x 16 / 16, 0.25 / sqrt(12)) = 0.25 px (PairPrecision); floor band = absThresholdSigmas x it.
			// - camera: a pan (6, 6) on the left 60 % with uniform noise sigma 0.5 px per component (half-width sqrt(3) x 0.5). Its
			//   residuals all lie within 9 x Threshold2 of the floor (radius 3 x floor band), so RobustResidualScale is 1.4826 x MAD of
			//   a uniform component = 1.4826 x sqrt(3) x 0.5 / 2; the raised band is absThresholdSigmas x that.
			// - object: the static right 40 % strip (z = 7.5 against the move, see ComparableSeparatedLayersResolveBySupportOrStay-
			//   Ambiguous), every vector exactly R from (0, 0), R midway between the floor band and the raised band, directions
			//   equidistributed (a Weyl sequence in the block coordinates, so any sampling stride keeps them balanced). Under the raised
			//   threshold the whole ring is the object layer (fitted at its centre); under the floor NO ring vector is within the object
			//   model's band, and no camera vector is either (the layers are 6 sqrt(2) px apart): the exclusive set is empty.
			// - the ring stays outside the raised robust-scale window of the camera (3 x the raised band), so the raise is the
			//   camera's own noise and settles in one pass.
			// Negative control: the round-4 static strip beside a 1.5 px move (40 %, noise 0.15, no quantum): a normal size choice whose
			// exclusive set is the static strip itself. Its count stays 0 and the token is absent.
			const CameraModel::Config c;
			const char* token = "object layer kept unfloored";
			const double quantum = 0.25, noise = 0.5, moveX = 6.0, moveY = 6.0, share = 0.40;
			const double floorPrec = std::max(0.25 * 16.0 / 16.0, quantum / std::sqrt(12.0));
			const double floorBand = c.absThresholdSigmas * floorPrec;
			const double raisedPrec = 1.4826 * (std::sqrt(3.0) * noise / 2.0);
			const double raisedBand = c.absThresholdSigmas * raisedPrec;
			const double ringR = 0.5 * (floorBand + raisedBand);
			const double moveLen = std::hypot(moveX, moveY);
			const double cameraNoiseRadius = std::sqrt(6.0) * noise;
			Assert::IsTrue(raisedPrec > 1.05 * floorPrec, L"premise: the camera's noise raises the scale (Camfix R2)");
			Assert::IsTrue(cameraNoiseRadius < 3.0 * floorBand, L"premise: every camera residual is inside the first robust-scale window");
			Assert::IsTrue(cameraNoiseRadius < raisedBand, L"premise: every camera vector is a raised-band inlier of the camera");
			Assert::IsTrue(moveLen - ringR > 3.0 * raisedBand, L"premise: the ring stays outside the raised robust-scale window");
			Assert::IsTrue(c.relThreshold * (moveLen + ringR) < floorBand, L"premise: the absolute band governs every threshold");
			Assert::IsTrue(ringR > floorBand && ringR < raisedBand, L"premise: the ring is outside the floor band, inside the raised band");

			CameraSynth::Field ring(CameraSynth::Grid4K());
			ring.FromModel(CameraSynth::PanModel(moveX, moveY));
			ring.AddNoise(noise, 91);
			const int x0 = ring.gridW - static_cast<int>(share * ring.gridW);
			const double twoPi = 2.0 * std::acos(-1.0);
			for (int y = 0; y < ring.gridH; ++y)
				for (int x = x0; x < ring.gridW; ++x)
				{
					const double u = 0.6180339887498949 * x + 0.7548776662466927 * y;
					const double theta = twoPi * (u - std::floor(u));
					ring.fx[ring.Index(x, y)] = static_cast<float>(ringR * std::cos(theta));
					ring.fy[ring.Index(x, y)] = static_cast<float>(ringR * std::sin(theta));
				}

			CameraSynth::Field strip(CameraSynth::Grid4K());
			strip.FromModel(CameraSynth::PanModel(1.5, 1.5));
			const int w = static_cast<int>(share * strip.gridW);
			strip.AddObject(strip.gridW - w, 0, w, strip.gridH, 0, 0);
			strip.AddNoise(0.15, 77);

			// The fitter itself: both fields take the size choice; only the ring's exclusive set is too small.
			const double pairSeconds = 1.0 / 24.0;
			Fitter ringFitter;
			PairInput ringIn = ring.Input(pairSeconds, 5);
			ringIn.quantumPx = quantum;
			const CameraMotion ringRec = ringFitter.Fit(ringIn);
			Assert::IsTrue((ringRec.verdictFlags & kVerdictLargerLayer) != 0, L"premise: the ring field takes the option-(c) size choice");
			Assert::IsTrue(ringFitter.SizeObjFloorRefineSkipped() > 0, L"the ring's exclusive object set is below MinimalCount");
			Fitter stripFitter;
			const CameraMotion stripRec = stripFitter.Fit(strip.Input(pairSeconds, 5));
			Assert::IsTrue((stripRec.verdictFlags & kVerdictLargerLayer) != 0, L"premise: the control takes the option-(c) size choice");
			Assert::AreEqual(uint64_t(0), stripFitter.SizeObjFloorRefineSkipped(), L"control: the static strip is its exclusive set");

			// The link: the producer's counters and the camera fit status line.
			auto runProducer = [&](const CameraSynth::Field& f, double q, CameraLink::FitCounters& counters) {
				CameraLink::CameraFitProducer producer(CameraModel::Config(), &counters);
				CameraLink::TimingFacts tf;
				tf.measuredSourceHz = 24.0;
				producer.SetTimingFacts(tf);
				producer.NoteTiming();
				std::shared_ptr<CameraLink::FieldCopy> copy = CameraLinkTest::CopyOf(f, 5);
				copy->quantumPx = q;
				CameraLink::CameraFitJob job;
				job.seq = 5;
				job.field = copy;
				job.facts.pairSeconds = pairSeconds;
				job.stamp = job.field->stamp;
				return producer.Fit(job);
			};
			CameraLink::FitCounters ringCounters;
			const CameraLink::CameraFitResult ringRes = runProducer(ring, quantum, ringCounters);
			Assert::IsTrue(ringRes.record != nullptr, L"premise: the producer fitted the ring pair");
			Assert::IsTrue(ringCounters.sizeObjFloorRefineSkipped.load() > 0, L"the link counts the unfloored object layer");
			const std::string ringLine = CameraLink::StatusLine(ringCounters);
			Assert::IsTrue(ringLine.find(token) != std::string::npos,
				(L"the camera fit status line names it, got: " + std::wstring(ringLine.begin(), ringLine.end())).c_str());

			CameraLink::FitCounters stripCounters;
			const CameraLink::CameraFitResult stripRes = runProducer(strip, 0.0, stripCounters);
			Assert::IsTrue(stripRes.record != nullptr, L"premise: the producer fitted the control pair");
			Assert::AreEqual(uint64_t(0), stripCounters.sizeObjFloorRefineSkipped.load(), L"control: nothing counted");
			const std::string stripLine = CameraLink::StatusLine(stripCounters);
			Assert::IsTrue(stripLine.find(token) == std::string::npos,
				(L"control: the token is absent, got: " + std::wstring(stripLine.begin(), stripLine.end())).c_str());
		}

		TEST_METHOD(TheProducerPassesTheLumaPairOnlyAtItsExactSize)
		{
			// The 4K pan job of the link tests (240 x 135 blocks, 2160 rows): vectors are biased by +0.6 px (10.6 vs true
			// luma pan 10.0, strictly inside R3's 3 * 0.25 = 0.75 px PhotometricVerdict agreement gate). A quarter-form luma
			// pair of exact size 960 x 540 must actively refine (photoRefined == 1, photoFellBack == 0, h[2] ~= 10.0); the
			// same-input vector-only control and mismatched-size / zero-step planes skip luma and stay stuck at ~10.6.
			const Frame uhd{ 3840, 2160 };
			const double trueTx = 10.0, bias = 0.6;
			const LumaPair lp(uhd, 4.0, trueTx, 0.0);
			auto from = std::make_shared<const std::vector<uint8_t>>(lp.a), to = std::make_shared<const std::vector<uint8_t>>(lp.b);
			const CameraLink::CameraFitJob baseJob = CameraLinkTest::PanJob(1, trueTx + bias);
			auto run = [&](bool attachLuma, int w, int h, double step, CameraLink::FitCounters& counters) -> CameraLink::CameraFitResult {
				CameraLink::CameraFitProducer producer(CameraModel::Config(), &counters);
				CameraLink::TimingFacts tf;
				tf.measuredSourceHz = 24.0;
				producer.SetTimingFacts(tf);
				producer.NoteTiming();
				CameraLink::CameraFitJob job = baseJob;
				if (attachLuma)
				{
					job.lumaFrom = from;
					job.lumaTo = to;
					job.lumaW = w;
					job.lumaH = h;
					job.lumaStep = step;
				}
				return producer.Fit(job);
			};
			CameraLink::FitCounters vecOnlyCounters;
			const CameraLink::CameraFitResult vecOnlyRes = run(false, 0, 0, 0.0, vecOnlyCounters);
			Assert::AreEqual(uint64_t(1), vecOnlyCounters.photoSkippedNoLuma.load(), L"no luma attached: counted as no luma");
			Assert::AreEqual(uint64_t(0), vecOnlyCounters.photoRefined.load());
			Assert::AreEqual(uint64_t(0), vecOnlyCounters.photoFellBack.load());
			Assert::IsTrue(vecOnlyRes.record != nullptr && vecOnlyRes.record->valid
				&& std::fabs(vecOnlyRes.record->params.h[2] - trueTx) > 0.4,
				L"same-input negative control: producer without luma stays stuck at biased pan ~10.6");

			CameraLink::FitCounters exact;
			const CameraLink::CameraFitResult exactRes = run(true, lp.w, lp.h, lp.s, exact);
			Assert::AreEqual(uint64_t(1), exact.photoRefined.load(), L"the exact-size biased pair must be refined");
			Assert::AreEqual(uint64_t(0), exact.photoFellBack.load(), L"the exact-size biased pair must not fall back");
			Assert::AreEqual(uint64_t(0), exact.photoSkippedNoLuma.load());
			Assert::IsTrue(exactRes.record != nullptr && exactRes.record->valid
				&& (exactRes.record->verdictFlags & kVerdictPhotometricDisagreement) == 0,
				L"exact-size agreeing refine produces a valid record without disagreement");
			Assert::IsTrue(std::fabs(exactRes.record->params.h[2] - trueTx) < 0.05
				&& std::fabs(exactRes.record->params.h[5]) < 0.05,
				L"exact-size producer fit recovers true luma pan 10.0 within 0.05 px");

			CameraLink::FitCounters wrong;
			const CameraLink::CameraFitResult wrongRes = run(true, lp.w - 1, lp.h, lp.s, wrong);
			Assert::AreEqual(uint64_t(1), wrong.photoSkippedNoLuma.load(), L"a size that is not the planes' own: no luma");
			Assert::AreEqual(uint64_t(0), wrong.photoRefined.load());
			Assert::AreEqual(uint64_t(0), wrong.photoFellBack.load());
			Assert::IsTrue(wrongRes.record != nullptr && wrongRes.record->valid
				&& std::fabs(wrongRes.record->params.h[2] - trueTx) > 0.4,
				L"mismatched-size luma is not applied: record stays at biased pan ~10.6");

			CameraLink::FitCounters noStep;
			const CameraLink::CameraFitResult noStepRes = run(true, lp.w, lp.h, 0.0, noStep);
			Assert::AreEqual(uint64_t(1), noStep.photoSkippedNoLuma.load(), L"no source step: no luma");
			Assert::AreEqual(uint64_t(0), noStep.photoRefined.load());
			Assert::AreEqual(uint64_t(0), noStep.photoFellBack.load());
			Assert::IsTrue(noStepRes.record != nullptr && noStepRes.record->valid
				&& std::fabs(noStepRes.record->params.h[2] - trueTx) > 0.4,
				L"zero-step luma is not applied: record stays at biased pan ~10.6");
		}

		TEST_METHOD(BiasedFourKPanRefinesToTrueLumaPanAcrossFitAndProducer)
		{
			// CT-M5 end-to-end proof: vectors biased by 0.6 px (tx = 10.6 vs true luma pan 10.0, strictly inside R3's
			// 3 * 0.25 = 0.75 px PhotometricVerdict agreement gate) actively refine to 10.0 (< 0.05 px) on both
			// Fitter::Fit and CameraFitProducer::Fit, while the exact same biased field without luma stays stuck at ~10.6.
			const Frame uhd{ 3840, 2160 };
			const double trueTx = 10.0, trueTy = 0.0, bias = 0.6;
			const Field biasedField = PanField(uhd, trueTx + bias, trueTy);
			const LumaPair lp(uhd, 4.0, trueTx, trueTy);

			// Same-input negative control via Fitter::Fit (no photometric input).
			const CameraMotion vecOnly = FitOnce(biasedField, nullptr);
			Assert::IsTrue(vecOnly.valid, L"negative control: vector-only fit is valid");
			Assert::IsTrue(std::fabs(vecOnly.params.h[2] - trueTx) > 0.4,
				L"same-input negative control: FitOnce(biasedField, nullptr) stays stuck at biased ~10.6");

			// Direct Fitter::Fit with quarter-form 4K luma pair.
			PhotometricInput photo;
			photo.luma = lp.View();
			const CameraMotion r = FitOnce(biasedField, &photo);
			Assert::IsTrue(photo.outcome == PhotometricOutcome::Refined, L"biased 4K pan outcome must be Refined");
			Assert::IsTrue(photo.result.status == RefineStatus::Refined, L"biased 4K pan status must be RefineStatus::Refined");
			Assert::IsTrue(photo.result.residualAfter < photo.result.residualBefore,
				L"photometric refinement strictly lowers the Huber luma residual");
			Assert::IsTrue(r.valid && (r.verdictFlags & kVerdictPhotometricDisagreement) == 0,
				L"agreeing 0.6 px refine does not trigger photometric disagreement");
			Assert::IsTrue(std::fabs(r.params.h[2] - trueTx) < 0.05 && std::fabs(r.params.h[5] - trueTy) < 0.05,
				L"refined Fitter::Fit recovers true luma pan 10.0 within 0.05 px");
			Assert::IsTrue(std::fabs(r.params.h[2] - photo.result.model.h[2]) < 1e-9,
				L"record carries exact refined model");
			Assert::IsTrue(r.signals.precision < vecOnly.signals.precision,
				L"signals are rebuilt on the refined model against the biased vectors");

			// Same biased field through CameraFitProducer counters + record output.
			CameraLink::FitCounters counters;
			CameraLink::CameraFitProducer producer(CameraModel::Config(), &counters);
			CameraLink::TimingFacts tf;
			tf.measuredSourceHz = 24.0;
			producer.SetTimingFacts(tf);
			producer.NoteTiming();
			CameraLink::CameraFitJob job;
			job.seq = 5;
			job.field = CameraLinkTest::CopyOf(biasedField, 5);
			job.facts.pairSeconds = 1.0 / 24.0;
			job.stamp = job.field->stamp;
			job.lumaFrom = std::make_shared<const std::vector<uint8_t>>(lp.a);
			job.lumaTo = std::make_shared<const std::vector<uint8_t>>(lp.b);
			job.lumaW = lp.w;
			job.lumaH = lp.h;
			job.lumaStep = lp.s;
			const CameraLink::CameraFitResult prodRes = producer.Fit(job);
			Assert::AreEqual(uint64_t(1), counters.photoRefined.load(), L"producer counts photoRefined == 1");
			Assert::AreEqual(uint64_t(0), counters.photoFellBack.load(), L"producer counts photoFellBack == 0");
			Assert::AreEqual(uint64_t(0), counters.photoSkippedNoLuma.load());
			Assert::AreEqual(uint64_t(0), counters.photoSkippedResolution.load());
			Assert::AreEqual(uint64_t(0), counters.photoSkippedOther.load());
			Assert::IsTrue(prodRes.record != nullptr && prodRes.record->valid
				&& std::fabs(prodRes.record->params.h[2] - trueTx) < 0.05
				&& std::fabs(prodRes.record->params.h[5] - trueTy) < 0.05,
				L"producer fit recovers true luma pan 10.0 within 0.05 px");
		}

		// W5-3 CE-R3-GPU-FORM (CPU + Rule 4 negative control): camera defaults stay strictly OFF; camera-OFF and ineligible-luma
		// runs create 0 PhotometricRefinerGpu instances; forced device Unavailable visibly increments failure/fallback counters,
		// engages kIdPhotometricGpuFailed, switches status line to "cpu fallback", and refines accurately via CPU reference.
		TEST_METHOD(CameraOffAndInactiveLumaCreateZeroRefinersWhileUnavailableFallsBackVisibly)
		{
			// Hard Wave 5 invariant: camera defaults remain strictly OFF.
			const Vpv::Skeleton::Settings skDefaults;
			const Vpv::Camera::CameraSettings camDefaults;
			Assert::IsTrue(skDefaults.camera == Vpv::Skeleton::CameraLinkMode::Off, L"camera_link default must remain Off");
			Assert::IsFalse(skDefaults.CameraWanted());
			Assert::IsFalse(camDefaults.model, L"camera_model default must remain false");
			Assert::IsFalse(camDefaults.aheadFit, L"camera_ahead_fit default must remain false");

			const int refinersBefore = CameraLink::CameraFitWorker::GpuRefinersCreated();
			const int threadsBefore = CameraLink::CameraFitWorker::ThreadsEverStarted();

			// 1. Camera OFF: 0 threads, 0 refiners created.
			{
				FrameAnalysis::Store store;
				CameraLink::CameraLinkCore offCore(store);
				offCore.OnSettings(CameraLink::CameraLinkSettings());
				VpSkeleton::Graph g = VpSkeleton::BuildGraph(VpSkeleton::SkeletonProducts(), {}, CameraLinkTest::Settings());
				VpSkeleton::SlotTable table(g);
				offCore.AttachGraph(&table, nullptr, nullptr);
				CameraLink::FramePhaseFacts f;
				for (uint64_t s = 1; s <= 8; ++s)
				{
					f.seq = s;
					offCore.OnFrameStart(f);
					offCore.OnPostSubmitGap();
				}
				Assert::AreEqual(threadsBefore, CameraLink::CameraFitWorker::ThreadsEverStarted());
				Assert::AreEqual(refinersBefore, CameraLink::CameraFitWorker::GpuRefinersCreated(),
					L"camera OFF must create 0 PhotometricRefinerGpu objects");
			}

			// 2. Active worker with gpuPhotometric == true, but job carries NO luma (or fails resolution rule): lazy init stays uncalled!
			const Frame hd{ 1920, 1080 }, uhd{ 3840, 2160 };
			const double trueTx = 10.0, bias = 0.6;
			CameraLinkTest::Rig rig;
			CameraLink::CameraRecordPool pool(16);
			int factoryCalls = 0;
			{
				CameraLink::FitCounters cNoInit;
				CameraLink::CameraFitProducer prod(CameraModel::Config(), &cNoInit);
				CameraLink::TimingFacts tf;
				tf.measuredSourceHz = 24.0;
				prod.SetTimingFacts(tf);
				prod.NoteTiming();

				CameraLink::CameraFitEnv env = rig.Env(&pool, &cNoInit);
				env.gpuPhotometric = true;
				env.gpuDeviceFactory = [&factoryCalls](ID3D11Device**, ID3D11DeviceContext**, std::string* why) -> bool {
					++factoryCalls;
					if (why) *why = "should not be called when luma is absent or skipped by resolution rule";
					return false;
				};
				CameraLink::CameraFitWorker worker(prod, env);

				// (a) No luma attached (same-input biased 4K pan negative control: stays at ~10.6 without calling factory).
				rig.PublishInputs(1);
				CameraLink::CameraFitJob noLumaJob = CameraLinkTest::PanJob(1, trueTx + bias);
				Assert::IsTrue(worker.Submit(noLumaJob));
				Assert::AreEqual(size_t(1), worker.ProcessQueued());
				Assert::AreEqual(0, factoryCalls, L"lazy init must not run when job carries no luma");
				CameraLink::PoolEntry vecOnlyEntry;
				Assert::IsTrue(pool.Get(1, vecOnlyEntry, true) && vecOnlyEntry.record && vecOnlyEntry.record->valid);
				Assert::IsTrue(std::fabs(vecOnlyEntry.record->params.h[2] - trueTx) > 0.4,
					L"same-input negative control: without R3 luma, worker fit stays stuck on biased ~10.6 pan");

				// (b) 1080p quarter-res luma (skipped by PhotometricFormPasses BEFORE refineHook): factory still uncalled!
				rig.PublishInputs(2);
				const Field hdField = PanField(hd, 6.0 + bias, 0.0);
				const LumaPair hdCoarse(hd, 4.0, 6.0, 0.0);
				CameraLink::CameraFitJob coarseJob;
				coarseJob.seq = 2;
				coarseJob.field = CameraLinkTest::CopyOf(hdField, 2);
				coarseJob.facts.pairSeconds = 1.0 / 24.0;
				coarseJob.stamp = coarseJob.field->stamp;
				coarseJob.lumaFrom = std::make_shared<const std::vector<uint8_t>>(hdCoarse.a);
				coarseJob.lumaTo = std::make_shared<const std::vector<uint8_t>>(hdCoarse.b);
				coarseJob.lumaW = hdCoarse.w;
				coarseJob.lumaH = hdCoarse.h;
				coarseJob.lumaStep = hdCoarse.s;
				Assert::IsTrue(worker.Submit(coarseJob));
				Assert::AreEqual(size_t(1), worker.ProcessQueued());
				Assert::AreEqual(0, factoryCalls, L"lazy init must not run when PhotometricFormPasses skips resolution");
				Assert::AreEqual(refinersBefore, CameraLink::CameraFitWorker::GpuRefinersCreated());
			}

			// 3. Forced Unavailable failure on eligible 4K quarter-res luma pair: Rule 4 visible fallback + CPU accuracy recovery.
			{
				CameraLink::FitCounters cFail;
				CameraLink::CameraFitProducer prod(CameraModel::Config(), &cFail);
				CameraLink::TimingFacts tf;
				tf.measuredSourceHz = 24.0;
				prod.SetTimingFacts(tf);
				prod.NoteTiming();

				int unavailCalls = 0;
				CameraLink::CameraFitEnv env = rig.Env(&pool, &cFail);
				env.gpuPhotometric = true;
				env.gpuDeviceFactory = [&unavailCalls](ID3D11Device**, ID3D11DeviceContext**, std::string* why) -> bool {
					++unavailCalls;
					if (why) *why = "simulated D3D11 compute device unavailable";
					return false;
				};
				CameraLink::CameraFitWorker worker(prod, env);

				const LumaPair lp(uhd, 4.0, trueTx, 0.0);
				rig.PublishInputs(3);
				CameraLink::CameraFitJob job = CameraLinkTest::PanJob(3, trueTx + bias);
				job.lumaFrom = std::make_shared<const std::vector<uint8_t>>(lp.a);
				job.lumaTo = std::make_shared<const std::vector<uint8_t>>(lp.b);
				job.lumaW = lp.w;
				job.lumaH = lp.h;
				job.lumaStep = lp.s;
				Assert::IsTrue(worker.Submit(job));
				Assert::AreEqual(size_t(1), worker.ProcessQueued());

				Assert::AreEqual(1, unavailCalls, L"device factory attempted once on eligible R3 pair");
				Assert::AreEqual(refinersBefore, CameraLink::CameraFitWorker::GpuRefinersCreated(),
					L"failed device creation increments GpuRefinersCreated by 0");
				Assert::AreEqual(uint64_t(1), worker.PhotoGpuFailures().Of(RefineGpuFailure::Unavailable),
					L"PhotoGpuFailures() records RefineGpuFailure::Unavailable");
				Assert::AreEqual(uint64_t(1), cFail.photoGpuUnavailable.load());
				Assert::AreEqual(uint64_t(1), cFail.photoGpuCpuFallbacks.load(), L"CPU fallback visibly counted");
				Assert::AreEqual(uint64_t(0), cFail.photoGpuRuns.load());
				Assert::AreEqual(uint64_t(1), cFail.photoRefined.load(), L"CPU fallback completed refinement");

				const std::string status = CameraLink::PhotometricStatusLine(cFail);
				Assert::IsTrue(status.find("(cpu fallback):") != std::string::npos,
					(L"PhotometricStatusLine must show '(cpu fallback):', got: " + std::wstring(status.begin(), status.end())).c_str());
				Assert::IsTrue(status.find("cpu fallbacks 1") != std::string::npos && status.find("1 unavailable") != std::string::npos);

				bool gpuFailedEngaged = false;
				for (const FallbackCatalog::Decision& d : CameraLink::PhotometricDecisions(cFail, true))
					if (std::string(d.id) == CameraLink::kIdPhotometricGpuFailed)
						gpuFailedEngaged = d.engaged;
				Assert::IsTrue(gpuFailedEngaged, L"Rule 4: kIdPhotometricGpuFailed fallback decision must engage");

				CameraLink::PoolEntry recEntry;
				Assert::IsTrue(pool.Get(3, recEntry, true) && recEntry.record && recEntry.record->valid);
				Assert::IsTrue(std::fabs(recEntry.record->params.h[2] - trueTx) < 0.05,
					L"CPU fallback recovers true 10.0 px luma pan despite GPU Unavailable");
			}
		}

#ifdef _WIN32
		// W5-3 CE-R3-GPU-FORM (WARP end-to-end): active CameraFitWorker lazily creates 1 PhotometricRefinerGpu on the fitting
		// thread, matches CPU PhotometricRefine within 1e-4 px, reuses the 1-plane upload cache on consecutive (pairFrom, pairTo)
		// pairs, and calls InvalidateCache() on cut and ResetRenderPosition() (backed by same-ID stale-cache negative control).
		BEGIN_TEST_METHOD_ATTRIBUTE(GpuWorkerReusesOnePlaneUploadCacheAndInvalidatesOnCutAndReset)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GpuWorkerReusesOnePlaneUploadCacheAndInvalidatesOnCutAndReset)
		{
			const D3D_FEATURE_LEVEL levels[2] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
			Microsoft::WRL::ComPtr<ID3D11Device> warpDev;
			Microsoft::WRL::ComPtr<ID3D11DeviceContext> warpCtx;
			std::string devName;
			HRESULT hr = ExtendedRangeGpuProbe::CreateTestD3d11Device(0, levels, 2,
				warpDev.GetAddressOf(), nullptr, warpCtx.GetAddressOf(), &devName);
			if (FAILED(hr))
				hr = ExtendedRangeGpuProbe::CreateTestD3d11Device(0, levels + 1, 1,
					warpDev.GetAddressOf(), nullptr, warpCtx.GetAddressOf(), &devName);
			Assert::IsTrue(SUCCEEDED(hr) && warpDev != nullptr && warpCtx != nullptr, L"D3D11 device required");

			const Frame uhd{ 3840, 2160 };
			const double s = 4.0;
			const int w = static_cast<int>(uhd.frameW / s);
			const int h = static_cast<int>(uhd.frameH / s);
			const double trueTx = 10.0, bias = 0.6;
			const std::vector<R3Scenes::Wave> waves = R3Scenes::MakeWaves(29, s, 90.0);
			auto renderAt = [&](double shiftX, uint64_t ditherSeed) -> std::shared_ptr<const std::vector<uint8_t>> {
				return std::make_shared<const std::vector<uint8_t>>(R3Scenes::To8(
					R3Scenes::RenderD(w, h, s, std::vector<R3Scenes::Layer>(1, R3Scenes::Shifted(waves, shiftX, 0.0)), 1.0, 0.0, ditherSeed, 1.0)));
			};

			// Continuous 6-frame pan trajectory (frames 0..5 shifting by +10 px per frame).
			std::shared_ptr<const std::vector<uint8_t>> luma[6];
			for (int i = 0; i < 6; ++i)
				luma[i] = renderAt(trueTx * i, static_cast<uint64_t>(10 + i));

			const int refinersBefore = CameraLink::CameraFitWorker::GpuRefinersCreated();
			{
				CameraLinkTest::Rig rig;
				CameraLink::CameraRecordPool pool(32);
				CameraLink::FitCounters gpuCounters;
				CameraLink::CameraFitProducer gpuProd(CameraModel::Config(), &gpuCounters);
				CameraLink::TimingFacts tf;
				tf.measuredSourceHz = 24.0;
				gpuProd.SetTimingFacts(tf);
				gpuProd.NoteTiming();

				CameraLink::CameraFitEnv env = rig.Env(&pool, &gpuCounters);
				env.gpuPhotometric = true;
				env.gpuDeviceFactory = [&warpDev, &warpCtx](ID3D11Device** outDev, ID3D11DeviceContext** outCtx, std::string*) -> bool {
					warpDev.CopyTo(outDev);
					warpCtx.CopyTo(outCtx);
					return *outDev != nullptr && *outCtx != nullptr;
				};
				CameraLink::CameraFitWorker worker(gpuProd, env);
				Assert::AreEqual(refinersBefore, CameraLink::CameraFitWorker::GpuRefinersCreated(),
					L"lazy init: constructing CameraFitWorker creates 0 GPU refiners");

				auto makeJob = [&](uint64_t seq, uint64_t fromId, uint64_t toId, double vecTx,
					const std::shared_ptr<const std::vector<uint8_t>>& lf,
					const std::shared_ptr<const std::vector<uint8_t>>& lt, bool cut = false) {
					CameraLink::CameraFitJob j = CameraLinkTest::PanJob(seq, vecTx);
					auto mutableField = std::make_shared<CameraLink::FieldCopy>(*j.field);
					mutableField->pairFrom = fromId;
					mutableField->pairTo = toId;
					mutableField->haveP2 = true;
					mutableField->p2Epoch = 1;
					j.field = std::move(mutableField);
					j.facts.cut = cut;
					j.lumaFrom = lf;
					j.lumaTo = lt;
					j.lumaW = w;
					j.lumaH = h;
					j.lumaStep = s;
					return j;
				};

				// Pair 1 (1 -> 2): cold start uploads 2 planes, creates 1 GPU refiner, and matches CPU reference within 1e-4 px.
				rig.PublishInputs(2);
				const CameraLink::CameraFitJob j1 = makeJob(2, 1, 2, trueTx + bias, luma[1], luma[2]);
				CameraLink::FitCounters cpuCounters;
				CameraLink::CameraFitProducer cpuProd(CameraModel::Config(), &cpuCounters);
				cpuProd.SetTimingFacts(tf);
				cpuProd.NoteTiming();
				const CameraLink::CameraFitResult cpuRes1 = cpuProd.Fit(j1);

				Assert::IsTrue(worker.Submit(j1));
				Assert::AreEqual(size_t(1), worker.ProcessQueued());
				Assert::AreEqual(refinersBefore + 1, CameraLink::CameraFitWorker::GpuRefinersCreated(),
					L"first eligible R3 job lazily creates exactly 1 PhotometricRefinerGpu");
				Assert::AreEqual(2, worker.LastPhotoUploadedPlanesForTest(), L"cold pair (1->2) uploads both luma planes");
				Assert::AreEqual(uint64_t(1), gpuCounters.photoGpuRuns.load());
				Assert::AreEqual(uint64_t(0), gpuCounters.photoGpuCpuFallbacks.load());
				CameraLink::PoolEntry gpuEntry1;
				Assert::IsTrue(pool.Get(2, gpuEntry1, true) && gpuEntry1.record && gpuEntry1.record->valid && cpuRes1.record);
				Assert::IsTrue(std::fabs(gpuEntry1.record->params.h[2] - trueTx) < 0.05, L"GPU R3 recovers true 10.0 px pan");
				Assert::IsTrue(std::fabs(gpuEntry1.record->params.h[2] - cpuRes1.record->params.h[2]) < 1e-4,
					L"GPU-wired worker matches CPU PhotometricRefine within 1e-4 px");
				Assert::IsTrue(CameraLink::PhotometricStatusLine(gpuCounters).find("(gpu):") != std::string::npos);
				rig.Retire(2);

				// Pair 2 (2 -> 3): consecutive pair reuses frame 2's cached GPU texture -> uploads ONLY 1 plane!
				rig.PublishInputs(3);
				Assert::IsTrue(worker.Submit(makeJob(3, 2, 3, trueTx + bias, luma[2], luma[3])));
				Assert::AreEqual(size_t(1), worker.ProcessQueued());
				Assert::AreEqual(1, worker.LastPhotoUploadedPlanesForTest(),
					L"steady consecutive pair (2->3) must reuse cached plane 2 and upload only 1 plane");
				Assert::AreEqual(uint64_t(2), gpuCounters.photoGpuRuns.load());
				rig.Retire(3);

				// Pair 3 (3 -> 4) with cut = true: GlobalModelFit skips photometric refinement on a scene cut (0 uploads,
				// photoGpuRuns unchanged) AND CameraFitWorker calls InvalidateCache(), evicting Pair 2's cached plane 3.
				rig.PublishInputs(4);
				Assert::IsTrue(worker.Submit(makeJob(4, 3, 4, trueTx + bias, luma[3], luma[4], true)));
				Assert::AreEqual(size_t(1), worker.ProcessQueued());
				Assert::AreEqual(0, worker.LastPhotoUploadedPlanesForTest(),
					L"cut = true skips photometric refinement and resets last uploaded plane count to 0");
				Assert::AreEqual(uint64_t(2), gpuCounters.photoGpuRuns.load(), L"cut = true does not run GPU photometric refinement");
				rig.Retire(4);

				// Pair 4 (3 -> 5, post-cut, reusing fromId = 3 that was cached as id[1] in Pair 2): proves cut = true genuinely
				// called InvalidateCache() (without invalidation, fromId = 3 would hit cache and upload only 1 plane instead of 2!).
				rig.PublishInputs(5);
				Assert::IsTrue(worker.Submit(makeJob(5, 3, 5, trueTx + bias, luma[3], luma[4], false)));
				Assert::AreEqual(size_t(1), worker.ProcessQueued());
				Assert::AreEqual(2, worker.LastPhotoUploadedPlanesForTest(), L"first pair after cut uploads 2 fresh planes even when reusing prior id 3");
				Assert::AreEqual(uint64_t(3), gpuCounters.photoGpuRuns.load());
				rig.Retire(5);

				// Pair 5 (5 -> 6): resumes 1-plane steady cache reuse (reusing cached plane 5 holding luma[4], uploading luma[5] as id 6).
				rig.PublishInputs(6);
				Assert::IsTrue(worker.Submit(makeJob(6, 5, 6, trueTx + bias, luma[4], luma[5], false)));
				Assert::AreEqual(size_t(1), worker.ProcessQueued());
				Assert::AreEqual(1, worker.LastPhotoUploadedPlanesForTest(), L"pair (5->6) resumes 1-plane steady cache reuse");
				Assert::AreEqual(uint64_t(4), gpuCounters.photoGpuRuns.load());
				rig.Retire(6);

				// Same-ID stale-cache negative control vs ResetRenderPosition() invalidation:
				// Construct a brand-new opposite pan (-8.0 px) reusing sequence IDs (fromId = 5, toId = 6).
				const double revTx = -8.0;
				const auto revA = renderAt(0.0, 91);
				const auto revB = renderAt(revTx, 92);

				// Negative control (WITHOUT ResetRenderPosition): repeating (5, 6) hits cached textures (0 planes uploaded)
				// and cannot refine to -8.0 because GPU textures still hold the +10.0 pair!
				rig.PublishInputs(7);
				Assert::IsTrue(worker.Submit(makeJob(7, 5, 6, revTx + 0.5, revA, revB, false)));
				Assert::AreEqual(size_t(1), worker.ProcessQueued());
				Assert::AreEqual(0, worker.LastPhotoUploadedPlanesForTest(),
					L"negative control: without ResetRenderPosition(), reused IDs (5,6) hit stale GPU cache (0 uploads)");
				CameraLink::PoolEntry staleEntry;
				Assert::IsTrue(pool.Get(7, staleEntry, true) && staleEntry.record);
				Assert::IsTrue((staleEntry.record->verdictFlags & kVerdictPhotometricDisagreement) != 0
					|| std::fabs(staleEntry.record->params.h[2] - revTx) > 0.25,
					L"negative control: stale +10.0 cached textures fail/disagree on -8.0 pan");
				rig.Retire(7);

				// Now call ResetRenderPosition(): InvalidateCache() fires, uploading 2 fresh planes and refining to -8.0!
				worker.ResetRenderPosition(0);
				gpuProd.NoteReset();
				rig.PublishInputs(8);
				Assert::IsTrue(worker.Submit(makeJob(8, 5, 6, revTx + 0.5, revA, revB, false)));
				Assert::AreEqual(size_t(1), worker.ProcessQueued());
				Assert::AreEqual(2, worker.LastPhotoUploadedPlanesForTest(),
					L"ResetRenderPosition() must call InvalidateCache() and upload 2 fresh planes even on reused IDs (5,6)");
				CameraLink::PoolEntry freshEntry;
				Assert::IsTrue(pool.Get(8, freshEntry, true) && freshEntry.record && freshEntry.record->valid);
				Assert::AreEqual(uint8_t(0), uint8_t(freshEntry.record->verdictFlags & kVerdictPhotometricDisagreement));
				Assert::IsTrue(std::fabs(freshEntry.record->params.h[2] - revTx) < 0.05,
					L"after ResetRenderPosition(), fresh GPU upload refines to true -8.0 px pan within 0.05 px");
			}
			warpCtx->ClearState();
			warpCtx->Flush();
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(ALateGpuRefineIsSkippedVisiblyAndNeverQueuesASecondJob)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ALateGpuRefineIsSkippedVisiblyAndNeverQueuesASecondJob)
		{
			// R-H2 (restored from r2/fix-camera 1757b900c): a GPU later than the budget skips R3 for the pair (the vector model stands,
			// no CPU refine on top), and while that job is still running the next pair is skipped WITHOUT a new submission or upload:
			// work never piles up on the render GPU.
			GpuRig g;
			CameraLinkTest::Rig rig;
			CameraLink::CameraRecordPool pool(32);
			CameraLink::FitCounters c;
			CameraLink::CameraFitProducer prod(CameraModel::Config(), &c);
			CameraLink::TimingFacts tf;
			tf.measuredSourceHz = 24.0;
			prod.SetTimingFacts(tf);
			prod.NoteTiming();
			CameraLink::CameraFitEnv env = rig.Env(&pool, &c);
			env.gpuPhotometric = true;
			env.gpuDeviceFactory = [&g](ID3D11Device** d, ID3D11DeviceContext** x, std::string*) -> bool {
				g.dev.CopyTo(d);
				g.ctx.CopyTo(x);
				return *d != nullptr && *x != nullptr;
			};
			env.gpuCollectBudgetOverrideSeconds = 0.0;   // one non-blocking poll: the seam below decides "not finished yet"
			CameraLink::CameraFitWorker worker(prod, env);
			CameraModel::CameraTestSeams::GpuCollectNotReadyArmed().store(1000000);
			struct Disarm { ~Disarm() { CameraModel::CameraTestSeams::GpuCollectNotReadyArmed().store(0); } } disarm;

			rig.PublishInputs(2);
			Assert::IsTrue(worker.Submit(g.Job(2, 1, 2)));
			Assert::AreEqual(size_t(1), worker.ProcessQueued());
			Assert::AreEqual(uint64_t(1), c.photoSkippedLate.load(), L"pair 1: the GPU is late: R3 skipped (counted)");
			Assert::AreEqual(uint64_t(0), c.photoGpuRuns.load() + c.photoGpuCpuFallbacks.load(), L"no GPU result used, no CPU refine added");
			CameraLink::PoolEntry e1;
			Assert::IsTrue(pool.Get(2, e1, true) && e1.record && e1.record->valid);
			Assert::IsTrue(std::fabs(e1.record->params.h[2] - (g.trueTx + g.bias)) < 0.1, L"the vector model stands");
			rig.Retire(2);

			rig.PublishInputs(3);
			Assert::IsTrue(worker.Submit(g.Job(3, 2, 3)));
			Assert::AreEqual(size_t(1), worker.ProcessQueued());
			Assert::AreEqual(uint64_t(1), c.photoGpuBusy.load(), L"pair 2: the previous job still runs: skipped without a submission");
			Assert::AreEqual(uint64_t(2), c.photoSkippedLate.load());
			Assert::AreEqual(0, worker.LastPhotoUploadedPlanesForTest(), L"nothing uploaded or queued while the GPU is busy");
			rig.Retire(3);

			bool late = false;
			for (const FallbackCatalog::Decision& d : CameraLink::PhotometricDecisions(c, true))
				if (std::string(d.id) == CameraLink::kIdPhotometricGpuLate)
					late = d.engaged;
			Assert::IsTrue(late, L"the late GPU refine is a Fallbacks decision");
			Assert::IsTrue(CameraLink::PhotometricStatusLine(c).find("(gpu late)") != std::string::npos,
				L"the status line names the gpu-late path");
		}

		TEST_METHOD(ALateOnlyRefineIsShownAsNotRunningAndLate)
		{
			// R-M1 (restored from r2/fix-camera 1757b900c): counters only (CPU). A refine that is late on every pair is not running:
			// both decisions engage, and the path is "gpu late", never "cpu reference".
			CameraLink::FitCounters c;
			c.photoSkippedLate.store(3);
			c.photoGpuBusy.store(1);
			bool notRunning = false, late = false;
			std::string lateText;
			for (const FallbackCatalog::Decision& d : CameraLink::PhotometricDecisions(c, true))
			{
				if (std::string(d.id) == CameraLink::kIdPhotometricNotRunning)
					notRunning = d.engaged;
				if (std::string(d.id) == CameraLink::kIdPhotometricGpuLate)
				{
					late = d.engaged;
					lateText = d.reason;
				}
			}
			Assert::IsTrue(notRunning, L"late on every pair = not running");
			Assert::IsTrue(late && lateText.find("late on 3 pairs (1 with the previous job still running)") != std::string::npos,
				L"the late decision with its counts");
			const std::string line = CameraLink::PhotometricStatusLine(c);
			Assert::IsTrue(line.find("(gpu late)") != std::string::npos && line.find("cpu reference") == std::string::npos, L"path gpu late");
			Assert::IsTrue(line.find("3 late") != std::string::npos, L"the late count on the line");
			CameraLink::FitCounters none;
			for (const FallbackCatalog::Decision& d : CameraLink::PhotometricDecisions(none, true))
				if (std::string(d.id) == CameraLink::kIdPhotometricGpuLate)
					Assert::IsFalse(d.engaged, L"nothing late: released");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(TheGpuDeviceIsMadeOnTheRenderAdapterOnlyOnceItIsKnown)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(TheGpuDeviceIsMadeOnTheRenderAdapterOnlyOnceItIsKnown)
		{
			// H2 / R-M4 (restored from r2/fix-camera 1757b900c; D7 camera half): no injected factory = the production path. Until the
			// render adapter is known no device is made (visible "unavailable": the CPU reference refines); then the device is made on
			// THAT adapter (matched by LUID; here the WARP one). D7: the production path reads no test environment variable, so
			// VP_TEST_ADAPTER naming another adapter changes nothing.
			GpuRig g;
			struct TestAdapterEnv
			{
				std::string saved;
				bool had = false;
				TestAdapterEnv()
				{
					char* v = nullptr;
					size_t n = 0;
					if (_dupenv_s(&v, &n, "VP_TEST_ADAPTER") == 0 && v != nullptr)
					{
						had = true;
						saved = v;
						free(v);
					}
					_putenv_s("VP_TEST_ADAPTER", "vp-d7-an-adapter-that-is-not-the-render-adapter");
				}
				~TestAdapterEnv() { _putenv_s("VP_TEST_ADAPTER", had ? saved.c_str() : ""); }
			} testAdapterEnv;

			CameraLinkTest::Rig rig;
			CameraLink::CameraRecordPool pool(32);
			CameraLink::FitCounters c;
			CameraLink::CameraFitProducer prod(CameraModel::Config(), &c);
			CameraLink::TimingFacts tf;
			tf.measuredSourceHz = 24.0;
			prod.SetTimingFacts(tf);
			prod.NoteTiming();
			CameraLink::CameraFitEnv env = rig.Env(&pool, &c);
			env.gpuPhotometric = true;
			bool known = false;
			uint32_t low = 0;
			int32_t high = 0;
			std::string warpName;
			Assert::IsTrue(g.Luid(&low, &high, &warpName), L"premise: the WARP adapter's LUID");
			env.renderAdapter = [&](uint32_t* l, int32_t* hi, std::string* n) {
				if (!known)
					return false;
				*l = low;
				*hi = high;
				*n = warpName;
				return true;
			};
			env.gpuCollectBudgetOverrideSeconds = 30.0;   // generous: this test is about the device, not the deadline
			const int refinersBefore = CameraLink::CameraFitWorker::GpuRefinersCreated();
			CameraLink::CameraFitWorker worker(prod, env);

			rig.PublishInputs(2);
			Assert::IsTrue(worker.Submit(g.Job(2, 1, 2)));
			Assert::AreEqual(size_t(1), worker.ProcessQueued());
			Assert::AreEqual(std::string("none (the render adapter is not known yet)"), worker.PhotoGpuAdapter());
			Assert::AreEqual(refinersBefore, CameraLink::CameraFitWorker::GpuRefinersCreated(), L"nothing is created while unknown");
			Assert::AreEqual(uint64_t(1), c.photoGpuUnavailable.load(), L"no render adapter yet: visible unavailable");
			Assert::AreEqual(uint64_t(1), c.photoGpuCpuFallbacks.load(), L"... and the CPU reference refined the pair");
			rig.Retire(2);

			known = true;
			rig.PublishInputs(3);
			Assert::IsTrue(worker.Submit(g.Job(3, 2, 3)));
			Assert::AreEqual(size_t(1), worker.ProcessQueued());
			Assert::AreEqual(warpName + " (the render adapter)", worker.PhotoGpuAdapter(),
				L"made on the render adapter, retried once known; VP_TEST_ADAPTER has no effect");
			Assert::AreEqual(refinersBefore + 1, CameraLink::CameraFitWorker::GpuRefinersCreated(), L"one refiner, on that adapter");
			Assert::AreEqual(uint64_t(1), c.photoGpuRuns.load(), L"the GPU form ran on it");
			CameraLink::PoolEntry e3;
			Assert::IsTrue(pool.Get(3, e3, true) && e3.record && e3.record->valid);
			Assert::IsTrue(std::fabs(e3.record->params.h[2] - g.trueTx) < 0.05, L"the GPU refine on the render adapter recovers the true pan");
			rig.Retire(3);
		}
#endif
	};
}
