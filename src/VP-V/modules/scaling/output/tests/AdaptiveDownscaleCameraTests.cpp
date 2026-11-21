// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Uses the test project's precompiled header (the stage header needs CustomHookChain.h -> MFC CString).
#include "pch.h"
#include "CppUnitTest.h"

// Camera consumers, lane A (T19): the adaptive-downscale stage's camera ask. CPU only: the stage asks the hub's camera consumer
// directory ONCE per source frame, from both of its registration sites (the downscale form and the upscale form), only while the
// host has a key and the grain map is on; a switch-off or a missing host key forgets the frame, so the same frame is asked again
// when the camera returns. The hub's query slot is swapped for a fake directory and restored (RAII).
#include <VP-V/core/hub/HubQuery.h>
#include <VP-V/modules/repair/CameraConsumerInterface.h>
#include <VP-V/modules/repair/CameraLateStatus.h>
#include <VP-V/modules/scaling/output/AdaptiveDownscaleStage.h>
#include <VP-V/tests/CameraShaderTextSupport.h>

#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace
	{
		struct FakeConsumer : VpRepair::ICameraConsumer
		{
			int prepares = 0;
			VpRepair::CameraConsumerKind lastKind = VpRepair::CameraConsumerKind::Debander;
			uint64_t lastSeq = 0, lastPairFrom = 99;
			std::vector<uint64_t> seqs;
			VpRepair::CameraConsumerOutcome answer = VpRepair::CameraConsumerOutcome::NoRecord;
			VpRepair::CameraConsumerInput fill;   // handed out on Applied
			int passFailed = 0;
			VpRepair::CameraConsumerOutcome Prepare(VpRepair::CameraConsumerKind kind, uint64_t seq, VpRepair::CameraConsumerInput& out,
				uint64_t pairFrom = 0) override
			{
				++prepares;
				lastKind = kind; lastSeq = seq; lastPairFrom = pairFrom;
				seqs.push_back(seq);
				out = (answer == VpRepair::CameraConsumerOutcome::Applied) ? fill : VpRepair::CameraConsumerInput();
				return answer;
			}
			void NotePassFailed(VpRepair::CameraConsumerKind) override { ++passFailed; }
		};

		struct FakeDirectory : VpRepair::ICameraConsumerDirectory
		{
			FakeConsumer consumer;
			bool hasConsumer = true;
			int asks = 0;
			const void* lastHost = nullptr;
			VpRepair::ICameraConsumer* ConsumersFor(const void* host) override
			{
				++asks;
				lastHost = host;
				return hasConsumer ? &consumer : nullptr;
			}
		};

		FakeDirectory* g_directory = nullptr;
		int g_queries = 0;
		bool g_wrongIdAsked = false;

		void* FakeQuery(const char* iid)
		{
			if (std::string(iid) != VpRepair::kCameraConsumerQueryId)
			{
				g_wrongIdAsked = true;
				return nullptr;
			}
			++g_queries;
			return static_cast<VpRepair::ICameraConsumerDirectory*>(g_directory);
		}

		// Installs the fake query for the scope; the previous function (the extension hub's) comes back on exit.
		struct HubGuard
		{
			Vpv::Hub::QueryFn previous;
			explicit HubGuard(FakeDirectory* dir)
			{
				g_directory = dir; g_queries = 0; g_wrongIdAsked = false;
				previous = Vpv::Hub::QuerySlot().exchange(&FakeQuery);
			}
			~HubGuard() { Vpv::Hub::QuerySlot().store(previous); g_directory = nullptr; }
		};

		pl_rect2df CamRect(float x0, float y0, float x1, float y1) { return pl_rect2df{ x0, y0, x1, y1 }; }

		struct CameraStageFixture
		{
			AdaptiveDownscale::Module module;
			AdaptiveDownscaleStage::Stage stage{ module };
			AdaptiveDownscale::Settings settings;
			double weight = 7.0;
			bool grainWanted = true;
			bool noSsim = false;
			bool ssim = true;
			int dummyHost = 0;
			AdaptiveDownscaleStage::Host host;
			CameraStageFixture()
			{
				host.fallbackFramePeriod = []() { return 1.0f / 24.0f; };
				host.bitrate = [](double& q) { q = 1.0; return false; };
				host.nlsMapping = []() { return NlsMaskMapping::Mapping(); };
				host.ssimInChain = [this]() { return ssim; };
				host.motion = []() { return AdaptiveDownscaleStage::MotionSource(); };
				host.publishStatus = []() {};
			}
			AdaptiveDownscaleStage::Frame DownFrame(uint64_t seq, bool withHost = true)
			{
				AdaptiveDownscaleStage::Frame f;
				f.adaptive = &settings;
				f.adaptiveDownscale = true;
				f.sourceSequence = seq;
				f.nominalSourceRateHz = 24.0;
				f.sourceCrop = CamRect(0, 0, 3840, 2160);
				f.targetCrop = CamRect(0, 0, 1920, 1080);
				f.hostId = withHost ? &dummyHost : nullptr;
				return f;
			}
			AdaptiveDownscaleStage::Frame UpFrame(uint64_t seq, bool withHost = true)
			{
				AdaptiveDownscaleStage::Frame f;
				f.adaptive = &settings;
				f.adaptiveUpscale = true;
				f.sourceSequence = seq;
				f.nominalSourceRateHz = 24.0;
				f.sourceCrop = CamRect(0, 0, 1920, 1080);
				f.targetCrop = CamRect(0, 0, 3840, 2160);
				f.hostId = withHost ? &dummyHost : nullptr;
				return f;
			}
			void Run(const AdaptiveDownscaleStage::Frame& f)
			{
				std::vector<const pl_hook*> hooks;
				stage.Register(f, host, { weight, grainWanted, noSsim }, hooks);
			}
		};
	}

	TEST_CLASS(AdaptiveDownscaleCameraTests)
	{
	public:
		TEST_METHOD(DownscaleAsksOncePerSourceFrameForTheGrainMapKind)
		{
			FakeDirectory dir;
			HubGuard guard(&dir);
			CameraStageFixture x;
			x.Run(x.DownFrame(5));
			Assert::AreEqual(1, dir.consumer.prepares);
			Assert::IsTrue(dir.consumer.lastKind == VpRepair::CameraConsumerKind::GrainMap);
			Assert::AreEqual(uint64_t(5), dir.consumer.lastSeq);
			Assert::AreEqual(uint64_t(0), dir.consumer.lastPairFrom, L"the grain map has no pair to match");
			Assert::IsTrue(dir.lastHost == &x.dummyHost, L"the directory is asked for THIS renderer's consumers");
			Assert::IsFalse(g_wrongIdAsked);
			x.Run(x.DownFrame(5));
			x.Run(x.DownFrame(5));
			Assert::AreEqual(1, dir.consumer.prepares, L"a repeat of the frame reuses the answer");
			Assert::AreEqual(1, g_queries, L"and does not even query the hub");
			x.Run(x.DownFrame(6));
			Assert::AreEqual(2, dir.consumer.prepares, L"a new source frame asks again");
			Assert::AreEqual(uint64_t(6), dir.consumer.lastSeq);
		}

		TEST_METHOD(UpscaleFormAsksOncePerSourceFrameToo)
		{
			FakeDirectory dir;
			HubGuard guard(&dir);
			CameraStageFixture x;
			x.Run(x.UpFrame(8));
			x.Run(x.UpFrame(8));
			Assert::AreEqual(1, dir.consumer.prepares, L"the second registration site asks once per frame as well");
			Assert::IsTrue(dir.consumer.lastKind == VpRepair::CameraConsumerKind::GrainMap);
			x.Run(x.UpFrame(9));
			Assert::AreEqual(2, dir.consumer.prepares);
		}

		TEST_METHOD(NoHostKeyNeverAsksAndForgetsTheFrame)
		{
			FakeDirectory dir;
			HubGuard guard(&dir);
			CameraStageFixture x;
			x.Run(x.DownFrame(5, false));
			Assert::AreEqual(0, g_queries, L"no host key: the hub is not queried");
			Assert::AreEqual(0, dir.consumer.prepares);
			x.Run(x.DownFrame(5, true));
			Assert::AreEqual(1, dir.consumer.prepares);
			x.Run(x.DownFrame(5, false));
			x.Run(x.DownFrame(5, true));
			Assert::AreEqual(2, dir.consumer.prepares, L"the keyless frame forgot the answer: the same frame is asked again");
		}

		TEST_METHOD(GrainMapSwitchOffNeverAsksAndForgetsTheFrame)
		{
			FakeDirectory dir;
			HubGuard guard(&dir);
			CameraStageFixture x;
			x.settings.grainMap = false;
			x.settings.motionAdaptive = true;   // the motion-adaptive-only form (grain map off) must not ask either
			x.Run(x.DownFrame(5));
			x.Run(x.UpFrame(5));
			Assert::AreEqual(0, g_queries, L"grain map off: no camera ask in either form");
			Assert::AreEqual(0, dir.consumer.prepares);
			x.settings.grainMap = true;
			x.Run(x.DownFrame(5));
			Assert::AreEqual(1, dir.consumer.prepares);
			x.settings.grainMap = false;
			x.Run(x.DownFrame(5));
			x.settings.grainMap = true;
			x.Run(x.DownFrame(5));
			Assert::AreEqual(2, dir.consumer.prepares, L"switching off forgets the frame");
		}

		TEST_METHOD(NoDirectoryOrNoConsumerForTheHostIsQuietAndAskedOncePerFrame)
		{
			{
				// no camera extension: the hub answers null
				HubGuard guard(nullptr);
				CameraStageFixture x;
				x.Run(x.DownFrame(5));
				x.Run(x.DownFrame(5));
				Assert::AreEqual(1, g_queries, L"asked once for the frame");
			}
			{
				// a directory with no consumers for this renderer (every camera switch off)
				FakeDirectory dir;
				dir.hasConsumer = false;
				HubGuard guard(&dir);
				CameraStageFixture x;
				x.Run(x.DownFrame(5));
				x.Run(x.DownFrame(5));
				Assert::AreEqual(1, dir.asks);
				Assert::AreEqual(0, dir.consumer.prepares);
			}
		}

		static VpRepair::CameraConsumerInput DistinctiveLabels()
		{
			VpRepair::CameraConsumerInput in;
			in.labels = reinterpret_cast<pl_tex>(static_cast<uintptr_t>(0x1230));
			in.gridW = 240; in.gridH = 135;
			in.weight = 0.5f; in.prefer = 1;
			in.absThr = 0.75f; in.relThr = 0.125f;
			return in;
		}

		TEST_METHOD(AppliedCopiesEveryFieldIntoTheGrainMapsCameraInput)
		{
			FakeDirectory dir;
			dir.consumer.answer = VpRepair::CameraConsumerOutcome::Applied;
			dir.consumer.fill = DistinctiveLabels();
			HubGuard guard(&dir);
			CameraStageFixture x;
			x.Run(x.DownFrame(5));
			const AdaptiveDownscale::CameraGrain& g = x.stage.CameraGrainForTest();
			Assert::IsTrue(g.wanted);
			Assert::IsTrue(g.labels == dir.consumer.fill.labels);
			Assert::AreEqual(240, g.gridW);
			Assert::AreEqual(135, g.gridH);
			Assert::AreEqual(0.5f, g.weight);
			Assert::AreEqual(1, g.prefer);
			Assert::AreEqual(0.75f, g.absThr);
			Assert::AreEqual(0.125f, g.relThr);
			Assert::AreEqual(0, dir.consumer.passFailed, L"the failure of a pass is the module's report, not the ask's");
		}

		TEST_METHOD(NoRecordAndNoLabelsAreWantedButLateWithNoLabels)
		{
			const VpRepair::CameraConsumerOutcome late[] = { VpRepair::CameraConsumerOutcome::NoRecord, VpRepair::CameraConsumerOutcome::NoLabels };
			for (VpRepair::CameraConsumerOutcome o : late)
			{
				FakeDirectory dir;
				dir.consumer.answer = o;
				dir.consumer.fill = DistinctiveLabels();   // must not leak through a late answer
				HubGuard guard(&dir);
				CameraStageFixture x;
				x.Run(x.DownFrame(5));
				const AdaptiveDownscale::CameraGrain& g = x.stage.CameraGrainForTest();
				Assert::IsTrue(g.wanted, L"the grain map wants the camera: the module counts the uncompensated map as late");
				Assert::IsTrue(g.labels == nullptr);
				Assert::AreEqual(0, g.gridW);
				Assert::AreEqual(0.0f, g.weight);
				Assert::AreEqual(0, dir.consumer.passFailed);
			}
		}

		TEST_METHOD(OffAnswerLeavesTheDefaultCameraInput)
		{
			FakeDirectory dir;
			dir.consumer.answer = VpRepair::CameraConsumerOutcome::Off;
			dir.consumer.fill = DistinctiveLabels();
			HubGuard guard(&dir);
			CameraStageFixture x;
			x.Run(x.DownFrame(5));
			Assert::AreEqual(1, dir.consumer.prepares);
			const AdaptiveDownscale::CameraGrain& g = x.stage.CameraGrainForTest();
			Assert::IsFalse(g.wanted, L"Off: the map is exactly today's");
			Assert::IsTrue(g.labels == nullptr);
			Assert::AreEqual(0.0f, g.weight);
		}

		TEST_METHOD(NoDirectoryOrNoConsumerLeavesTheDefaultCameraInput)
		{
			{
				HubGuard guard(nullptr);
				CameraStageFixture x;
				x.Run(x.DownFrame(5));
				Assert::IsFalse(x.stage.CameraGrainForTest().wanted);
			}
			{
				FakeDirectory dir;
				dir.hasConsumer = false;
				HubGuard guard(&dir);
				CameraStageFixture x;
				x.Run(x.DownFrame(5));
				Assert::IsFalse(x.stage.CameraGrainForTest().wanted);
			}
		}

		TEST_METHOD(AFrameWithNoHostOrGrainMapOffResetsAnAppliedInputToTheDefault)
		{
			FakeDirectory dir;
			dir.consumer.answer = VpRepair::CameraConsumerOutcome::Applied;
			dir.consumer.fill = DistinctiveLabels();
			HubGuard guard(&dir);
			CameraStageFixture x;
			x.Run(x.DownFrame(5));
			Assert::IsTrue(x.stage.CameraGrainForTest().wanted);
			x.Run(x.DownFrame(6, false));
			Assert::IsFalse(x.stage.CameraGrainForTest().wanted, L"no host key: back to the default");
			Assert::IsTrue(x.stage.CameraGrainForTest().labels == nullptr);
			x.Run(x.DownFrame(7));
			Assert::IsTrue(x.stage.CameraGrainForTest().wanted);
			x.settings.grainMap = false;
			x.Run(x.DownFrame(8));
			Assert::IsFalse(x.stage.CameraGrainForTest().wanted, L"grain map off: back to the default");
			Assert::IsTrue(x.stage.CameraGrainForTest().labels == nullptr);
			Assert::AreEqual(0.0f, x.stage.CameraGrainForTest().weight);
		}

		TEST_METHOD(BaseMapBodyIsPinnedToThePreCameraTextWithNoCameraToken)
		{
			const std::string base = AdaptiveDownscale::MapBodyTextForTest(false);
			Assert::IsFalse(CameraShaderText::HasAnyCameraToken(base), L"camera off: the map body is today's");
			Assert::IsTrue(CameraShaderText::Has(base, "vec2 pc = trusted ? c - f.xy : c;"), L"today's previous-centre line");
			Assert::AreEqual(size_t(1128), CameraShaderText::StrippedSize(base), L"same length as MAP_BODY at dbbef8c07");
			Assert::IsTrue(0xc335b96f7f38ba0dULL == CameraShaderText::Fnv1a64(base), L"byte-identical to the pre-camera MAP_BODY (and so the pass key)");
		}

		TEST_METHOD(CameraMapBodyIsBuiltAndDiffersFromTheBaseByExactlyThePreviousCentreLine)
		{
			const std::string camera = AdaptiveDownscale::MapBodyTextForTest(true);
			Assert::IsFalse(camera.empty(), L"an empty camera body means the variant did not build (counted late, audit S1)");
			Assert::IsTrue(CameraShaderText::Has(camera, "bool cam_comp; vec2 pc = gcr_prev_centre(b, c, trusted ? f.xy : vec2(0.0), cam_comp);"));
			Assert::IsFalse(CameraShaderText::Has(camera, "vec2 pc = trusted ? c - f.xy : c;"));
			const size_t changed = CameraShaderText::ChangedBaseBytes(AdaptiveDownscale::MapBodyTextForTest(false), camera);
			Assert::IsTrue(changed > 0 && changed <= std::string("vec2 pc = trusted ? c - f.xy : c;").size(), L"no more than the one line is replaced");
		}

		TEST_METHOD(CameraMapHeaderDefinesTheGridTheAccessorAndTheGrainRule)
		{
			const std::string header = AdaptiveDownscale::MapHeaderCameraTextForTest();
			Assert::IsFalse(header.empty());
			Assert::IsTrue(CameraShaderText::Has(header, "#define camera_grid ivec2(camera_grid_w, camera_grid_h)"));
			Assert::IsTrue(CameraShaderText::Has(header, "int camera_field_vector("));
			Assert::IsTrue(CameraShaderText::Has(header, "gcr_prev_centre("), L"the grain rule the body calls");
		}

		TEST_METHOD(GrainLateLineIsExactWhenLateAndEmptyOtherwise)
		{
			using VpRepair::CameraLateLine;
			Assert::AreEqual(std::string("grain: camera late (uncompensated map, 0 frames)"), VpRepair::CameraLateStatusText(CameraLateLine::GrainLine, true, 0));
			Assert::AreEqual(std::string("grain: camera late (uncompensated map, 3 frames)"), VpRepair::CameraLateStatusText(CameraLateLine::GrainLine, true, 3));
			Assert::AreEqual(std::string(), VpRepair::CameraLateStatusText(CameraLateLine::GrainLine, false, 3));
		}

		TEST_METHOD(AModuleThatHasMadeNoMapHasNoVariantStamp)
		{
			// The stamp says which variant produced a map; with no map yet there is nothing to stamp, so a reader sees 0 and never a
			// stale or invented variant (the stamp is written only where a map is made).
			AdaptiveDownscale::Module module;
			Assert::AreEqual(0u, module.MapVariantStamp(), L"no map made: no variant stamp");
			Assert::AreEqual(0ull, module.CameraGrainFrames());
			Assert::AreEqual(0ull, module.CameraGrainLateFrames());
		}

		TEST_METHOD(TheHubSlotIsRestoredAfterTheGuard)
		{
			const Vpv::Hub::QueryFn before = Vpv::Hub::QuerySlot().load();
			{
				FakeDirectory dir;
				HubGuard guard(&dir);
				Assert::IsTrue(Vpv::Hub::QuerySlot().load() == &FakeQuery);
			}
			Assert::IsTrue(Vpv::Hub::QuerySlot().load() == before, L"later tests see the extension hub again");
		}
	};
}
