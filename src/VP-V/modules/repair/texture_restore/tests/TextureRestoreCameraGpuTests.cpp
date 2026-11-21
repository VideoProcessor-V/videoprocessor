// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "pch.h"
#include <VP-V/tests/VpLutGpuTestSupport.h>

// Camera consumers, lane A (T9, T21): texture restore's camera vectors on the GPU. The scene is a grainy texture panning 3 px a frame
// over eight consecutive source frames, with the block field either TRUSTED (vector (3, 0): today's best case) or UNTRUSTED (no
// vector today). The camera's labels carry the same motion as Camera blocks, so a camera run over the untrusted field must land
// where the measured run over the trusted field lands, and the untrusted run without the camera must not. The hub's query slot is
// swapped for a fake directory (RAII). The restore reads the field only while the frame has valid vectors, so every run has one.
#include <VP-V/core/hub/HubQuery.h>
#include <VP-V/modules/repair/CameraConsumerInterface.h>
#include <VP-V/modules/repair/texture_restore/TextureRestore.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <random>
#include <string>
#include <vector>

namespace VideoProcessorTest
{
	namespace
	{
		constexpr int kW = 256, kH = 128;
		constexpr int kGw = kW / 16, kGh = kH / 16;   // the field's 16 px block grid
		constexpr int kFrames = 8;
		constexpr uint64_t kFirstSequence = 900;
		constexpr int kPan = 3;

		bool NoCutReader(uint64_t, FrameAnalysis::Scene& scene) { scene = FrameAnalysis::Scene(); return true; }

		struct FakeConsumer : VpRepair::ICameraConsumer
		{
			int prepares = 0, passFailed = 0;
			VpRepair::CameraConsumerKind lastKind = VpRepair::CameraConsumerKind::GrainMap;
			uint64_t firstSeq = 0, lastSeq = 0;
			VpRepair::CameraConsumerOutcome answer = VpRepair::CameraConsumerOutcome::Applied;
			VpRepair::CameraConsumerInput fill;
			VpRepair::CameraConsumerOutcome Prepare(VpRepair::CameraConsumerKind kind, uint64_t seq, VpRepair::CameraConsumerInput& out,
				uint64_t = 0) override
			{
				if (prepares == 0) firstSeq = seq;
				++prepares;
				lastKind = kind;
				lastSeq = seq;
				out = (answer == VpRepair::CameraConsumerOutcome::Applied) ? fill : VpRepair::CameraConsumerInput();
				return answer;
			}
			void NotePassFailed(VpRepair::CameraConsumerKind) override { ++passFailed; }
		};

		struct FakeDirectory : VpRepair::ICameraConsumerDirectory
		{
			FakeConsumer consumer;
			int asks = 0;
			const void* lastHost = nullptr;
			VpRepair::ICameraConsumer* ConsumersFor(const void* host) override
			{
				++asks;
				lastHost = host;
				return &consumer;
			}
		};

		FakeDirectory* g_directory = nullptr;

		void* FakeQuery(const char* iid)
		{
			if (std::string(iid) != VpRepair::kCameraConsumerQueryId)
				return nullptr;
			return static_cast<VpRepair::ICameraConsumerDirectory*>(g_directory);
		}

		struct HubGuard
		{
			Vpv::Hub::QueryFn previous;
			explicit HubGuard(FakeDirectory* dir)
			{
				g_directory = dir;
				previous = Vpv::Hub::QuerySlot().exchange(&FakeQuery);
			}
			~HubGuard() { Vpv::Hub::QuerySlot().store(previous); g_directory = nullptr; }
		};

		struct Result
		{
			std::vector<double> out;   // 10-bit codes of the last frame
			unsigned long long frames = 0, late = 0;
			bool wanted = false, lateNow = false;
		};

		struct Rig
		{
			TargetLutGpuFixture fixture;
			pl_gpu gpu = nullptr;
			pl_dispatch dispatch = nullptr;
			pl_tex trustedField = nullptr, untrustedField = nullptr, cameraLabels = nullptr, holdLabels = nullptr, otherModelLabels = nullptr;
			std::vector<std::vector<int>> frames;   // the eight source frames, 10-bit codes
			int dummyHost = 0;

			~Rig()
			{
				// the fixture (declared first) is still alive here
				if (gpu)
				{
					pl_tex_destroy(gpu, &trustedField);
					pl_tex_destroy(gpu, &untrustedField);
					pl_tex_destroy(gpu, &cameraLabels);
					pl_tex_destroy(gpu, &holdLabels);
					pl_tex_destroy(gpu, &otherModelLabels);
					pl_dispatch_destroy(&dispatch);
				}
			}

			pl_tex Rgba32f(const std::vector<float>& data)
			{
				pl_tex_params p{};
				p.w = kGw; p.h = kGh; p.format = pl_find_named_fmt(gpu, "rgba32f"); p.sampleable = true; p.initial_data = data.data();
				pl_tex t = pl_tex_create(gpu, &p);
				Assert::IsNotNull(t, L"cannot create the texture");
				return t;
			}

			pl_tex Upload(const std::vector<int>& codes)
			{
				std::vector<uint16_t> data(codes.size());
				for (size_t i = 0; i < codes.size(); ++i) data[i] = static_cast<uint16_t>((std::min)(1023, (std::max)(0, codes[i])) << 6);
				pl_tex_params p{};
				p.w = kW; p.h = kH; p.format = pl_find_named_fmt(gpu, "r16"); p.sampleable = true; p.initial_data = data.data();
				pl_tex t = pl_tex_create(gpu, &p);
				Assert::IsNotNull(t, L"cannot create the picture texture");
				return t;
			}

			void Start()
			{
				Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
				gpu = fixture.Gpu();
				dispatch = pl_dispatch_create(fixture.Log(), gpu);
				// A wide textured picture; frame t shows it moved right by kPan * t (content at x comes from x - kPan * t).
				const int bigW = kW + kPan * kFrames + 8;
				std::vector<double> big(static_cast<size_t>(bigW) * kH);
				for (int y = 0; y < kH; ++y)
					for (int x = 0; x < bigW; ++x)
						big[static_cast<size_t>(y) * bigW + x] = 500.0 + 80.0 * std::sin(x * 0.21) * std::cos(y * 0.17) + 60.0 * std::sin(x * 0.07 + y * 0.11);
				std::mt19937 rng(151u);
				std::normal_distribution<double> grain(0.0, 6.0);
				frames.assign(kFrames, std::vector<int>(static_cast<size_t>(kW) * kH));
				for (int t = 0; t < kFrames; ++t)
					for (int y = 0; y < kH; ++y)
						for (int x = 0; x < kW; ++x)
							frames[t][static_cast<size_t>(y) * kW + x] = static_cast<int>(std::lround(
								big[static_cast<size_t>(y) * bigW + (x + kPan * (kFrames - 1 - t))] + grain(rng)));
				std::vector<float> trusted, untrusted, cam, hold, other;
				for (int i = 0; i < kGw * kGh; ++i)
				{
					trusted.insert(trusted.end(), { static_cast<float>(kPan), 0.0f, 1.0f, 0.0f });
					untrusted.insert(untrusted.end(), { 0.0f, 0.0f, 0.0f, 0.0f });
					cam.insert(cam.end(), { static_cast<float>(kPan), 0.0f, 0.0f, 1.0f });
					hold.insert(hold.end(), { static_cast<float>(kPan), 0.0f, 0.0f, 3.0f });
					other.insert(other.end(), { 0.0f, 0.0f, 0.0f, 1.0f });   // Camera blocks whose model vector disagrees with the measured pan
				}
				trustedField = Rgba32f(trusted);
				untrustedField = Rgba32f(untrusted);
				cameraLabels = Rgba32f(cam);
				holdLabels = Rgba32f(hold);
				otherModelLabels = Rgba32f(other);
			}

			pl_frame FrameOf(pl_tex tex) const
			{
				pl_frame f{};
				f.num_planes = 1;
				f.planes[0].texture = tex; f.planes[0].components = 1; f.planes[0].component_mapping[0] = PL_CHANNEL_Y;
				f.repr.sys = PL_COLOR_SYSTEM_BT_709; f.repr.levels = PL_COLOR_LEVELS_LIMITED;
				f.repr.bits.sample_depth = 16; f.repr.bits.color_depth = 10; f.repr.bits.bit_shift = 6;
				f.color = pl_color_space_bt709;
				return f;
			}

			std::vector<double> Download(pl_tex tex)
			{
				pl_tex_params rp{};
				rp.w = tex->params.w; rp.h = tex->params.h; rp.format = tex->params.format; rp.host_readable = true; rp.blit_dst = true;
				pl_tex readable = pl_tex_create(gpu, &rp);
				Assert::IsNotNull(readable);
				pl_tex_blit_params bp{}; bp.src = tex; bp.dst = readable;
				pl_tex_blit(gpu, &bp);
				const int nc = tex->params.format->num_components;
				std::vector<uint16_t> raw(static_cast<size_t>(rp.w) * rp.h * nc);
				pl_tex_transfer_params d{}; d.tex = readable; d.ptr = raw.data();
				pl_gpu_finish(gpu);
				Assert::IsTrue(pl_tex_download(gpu, &d));
				pl_tex_destroy(gpu, &readable);
				std::vector<double> v(static_cast<size_t>(rp.w) * rp.h);
				for (size_t i = 0; i < v.size(); ++i) v[i] = raw[i * nc] / 64.0;
				return v;
			}

			// The eight frames through one fresh module. `dir` null: no host key and no hub query.
			Result Scene(pl_tex field, FakeDirectory* dir, bool withHost = true)
			{
				Result r;
				TextureRestore::Module m;
				std::unique_ptr<HubGuard> guard;
				if (dir) guard.reset(new HubGuard(dir));
				for (int t = 0; t < kFrames; ++t)
				{
					pl_tex tex = Upload(frames[t]);
					TextureRestore::Params p;
					p.colorDepth = 10;
					p.sourceHz = 24.0;
					p.bitrateQuality = 1.0;
					p.sequence = kFirstSequence + t;
					p.sceneReader = &NoCutReader;   // no frame is a cut or a fade
					p.field = field;
					p.fieldScale = 1.0;
					p.hostId = (dir && withHost) ? &dummyHost : nullptr;
					pl_frame out{};
					Assert::IsTrue(m.Apply(gpu, dispatch, FrameOf(tex), p, out), ExtendedRangeGpuProbe::ToWide(m.LastError()).c_str());
					if (t == kFrames - 1)
					{
						const pl_fmt of = out.planes[0].texture->params.format;
						Assert::IsTrue(of->type == PL_FMT_UNORM && of->component_depth[0] == 16, L"readback assumes r16 unorm");
						r.out = Download(out.planes[0].texture);
					}
					pl_tex_destroy(gpu, &tex);
				}
				r.frames = m.CameraFrames();
				r.late = m.CameraLateFrames();
				r.wanted = m.CameraWanted();
				r.lateNow = m.CameraLateNow();
				m.Release(gpu);
				return r;
			}

			// The eight frames, then the last frame again with the same sequence (a repeat). Returns the asks before and after the repeat.
			void RepeatAfterScene(pl_tex field, FakeDirectory* dir, int& before, int& after, unsigned long long& framesBefore,
				unsigned long long& framesAfter)
			{
				TextureRestore::Module m;
				HubGuard guard(dir);
				for (int t = 0; t < kFrames + 1; ++t)
				{
					const int idx = t < kFrames ? t : kFrames - 1;   // the extra pass repeats the last frame and sequence
					if (t == kFrames)
					{
						before = dir->consumer.prepares;
						framesBefore = m.CameraFrames();
					}
					pl_tex tex = Upload(frames[idx]);
					TextureRestore::Params p;
					p.colorDepth = 10;
					p.sourceHz = 24.0;
					p.bitrateQuality = 1.0;
					p.sequence = kFirstSequence + idx;
					p.sceneReader = &NoCutReader;
					p.field = field;
					p.fieldScale = 1.0;
					p.hostId = &dummyHost;
					pl_frame out{};
					Assert::IsTrue(m.Apply(gpu, dispatch, FrameOf(tex), p, out), ExtendedRangeGpuProbe::ToWide(m.LastError()).c_str());
					pl_tex_destroy(gpu, &tex);
				}
				after = dir->consumer.prepares;
				framesAfter = m.CameraFrames();
				m.Release(gpu);
			}

			VpRepair::CameraConsumerInput Input(pl_tex labels, int gridW = kGw, int gridH = kGh) const
			{
				VpRepair::CameraConsumerInput in;
				in.labels = labels;
				in.gridW = gridW;
				in.gridH = gridH;
				in.weight = 1.0f;
				in.prefer = 0;
				in.absThr = 0.5f;
				in.relThr = 0.0625f;
				return in;
			}
		};

		double MeanAbsDiff(const std::vector<double>& a, const std::vector<double>& b)
		{
			Assert::AreEqual(a.size(), b.size());
			double s = 0;
			for (size_t i = 0; i < a.size(); ++i) s += std::fabs(a[i] - b[i]);
			return s / a.size();
		}

		void AssertIdentical(const std::vector<double>& a, const std::vector<double>& b, const wchar_t* what)
		{
			Assert::AreEqual(a.size(), b.size());
			for (size_t i = 0; i < a.size(); ++i)
				Assert::IsTrue(a[i] == b[i], what);
		}
	}

	TEST_CLASS(TextureRestoreCameraGpuTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(ARepeatedSequenceNeverAsksTheCamera)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ARepeatedSequenceNeverAsksTheCamera)
		{
			Rig rig;
			rig.Start();
			FakeDirectory dir;
			dir.consumer.answer = VpRepair::CameraConsumerOutcome::Applied;
			dir.consumer.fill = rig.Input(rig.cameraLabels);
			int before = 0, after = 0;
			unsigned long long framesBefore = 0, framesAfter = 0;
			rig.RepeatAfterScene(rig.untrustedField, &dir, before, after, framesBefore, framesAfter);
			Assert::IsTrue(before >= 2, L"the new frames asked");
			Assert::AreEqual(before, after, L"a repeated sequence does not ask the camera again");
			Assert::AreEqual(framesBefore, framesAfter, L"a repeat adds no camera frame");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(CameraLabelsGiveAnUntrustedPanTheMeasuredPansResult)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CameraLabelsGiveAnUntrustedPanTheMeasuredPansResult)
		{
			Rig rig;
			rig.Start();
			const Result measured = rig.Scene(rig.trustedField, nullptr);
			const Result today = rig.Scene(rig.untrustedField, nullptr);
			FakeDirectory dir;
			dir.consumer.answer = VpRepair::CameraConsumerOutcome::Applied;
			dir.consumer.fill = rig.Input(rig.cameraLabels);
			const Result cam = rig.Scene(rig.untrustedField, &dir);

			Assert::IsTrue(dir.consumer.lastKind == VpRepair::CameraConsumerKind::TextureRestore);
			Assert::IsTrue(dir.consumer.lastSeq == kFirstSequence + kFrames - 1, L"asked for the frame being processed");
			Assert::IsTrue(dir.lastHost == &rig.dummyHost, L"asked under this host's key");
			Assert::IsTrue(dir.consumer.prepares >= 2, L"asked on the frames that have valid vectors");
			Assert::IsTrue(cam.frames > 0, L"the camera's vectors were used");
			Assert::AreEqual(static_cast<unsigned long long>(dir.consumer.prepares), cam.frames, L"every ask was applied");
			Assert::AreEqual(0ull, cam.late);
			Assert::IsFalse(cam.lateNow);
			Assert::IsTrue(cam.wanted);
			Assert::AreEqual(0, dir.consumer.passFailed);

			const double withoutCamera = MeanAbsDiff(today.out, measured.out), withCamera = MeanAbsDiff(cam.out, measured.out);
			char line[160];
			snprintf(line, sizeof(line), "texture restore camera: vs the measured pan, mean |diff| %.4f codes without the camera, %.4f with it\n",
				withoutCamera, withCamera);
			Logger::WriteMessage(line);
			Assert::IsTrue(withoutCamera > 0.02, L"the scene must be sensitive to the vectors (untrusted differs from trusted)");
			Assert::IsTrue(withCamera < 0.25 * withoutCamera, L"with the camera the untrusted pan lands where the measured pan lands");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(AHalfWeightCameraBlendsBetweenTodaysAndTheFullCameraResult)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(AHalfWeightCameraBlendsBetweenTodaysAndTheFullCameraResult)
		{
			Rig rig;
			rig.Start();
			const Result today = rig.Scene(rig.untrustedField, nullptr);
			FakeDirectory full;
			full.consumer.answer = VpRepair::CameraConsumerOutcome::Applied;
			full.consumer.fill = rig.Input(rig.cameraLabels);
			const Result fullCam = rig.Scene(rig.untrustedField, &full);
			FakeDirectory half;
			half.consumer.answer = VpRepair::CameraConsumerOutcome::Applied;
			half.consumer.fill = rig.Input(rig.cameraLabels);
			half.consumer.fill.weight = 0.5f;
			const Result blend = rig.Scene(rig.untrustedField, &half);

			Assert::IsTrue(blend.frames > 0, L"the half-weight camera was used");
			Assert::AreEqual(static_cast<unsigned long long>(half.consumer.prepares), blend.frames, L"every ask was applied");
			Assert::AreEqual(0ull, blend.late);
			Assert::IsFalse(blend.lateNow);
			const double vsToday = MeanAbsDiff(blend.out, today.out), vsFull = MeanAbsDiff(blend.out, fullCam.out);
			char line[160];
			snprintf(line, sizeof(line), "texture restore camera blend: mean |diff| %.4f vs today, %.4f vs the full-weight camera\n", vsToday, vsFull);
			Logger::WriteMessage(line);
			Assert::IsTrue(vsToday > 0.02, L"half weight is not today's result");
			Assert::IsTrue(vsFull > 0.02, L"half weight is not the full camera result");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(LateOrMissingLabelsRunTodaysVectorsAndAreCountedLate)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LateOrMissingLabelsRunTodaysVectorsAndAreCountedLate)
		{
			Rig rig;
			rig.Start();
			const Result today = rig.Scene(rig.untrustedField, nullptr);
			Assert::AreEqual(0ull, today.late);
			Assert::IsFalse(today.wanted);

			// Applied, but the labels are absent: today's vectors, late on every asked frame, each reported to the consumer.
			{
				FakeDirectory dir;
				dir.consumer.answer = VpRepair::CameraConsumerOutcome::Applied;
				dir.consumer.fill = rig.Input(nullptr);
				const Result r = rig.Scene(rig.untrustedField, &dir);
				AssertIdentical(today.out, r.out, L"absent labels: today's output exactly");
				Assert::AreEqual(0ull, r.frames);
				Assert::IsTrue(dir.consumer.prepares >= 2);
				Assert::AreEqual(static_cast<unsigned long long>(dir.consumer.prepares), r.late);
				Assert::AreEqual(dir.consumer.prepares, dir.consumer.passFailed);
				Assert::IsTrue(r.wanted);
				Assert::IsTrue(r.lateNow, L"the late is visible");
			}
			// Applied, but the labels' grid is not the field's block grid.
			{
				FakeDirectory dir;
				dir.consumer.answer = VpRepair::CameraConsumerOutcome::Applied;
				dir.consumer.fill = rig.Input(rig.cameraLabels, kGw + 1, kGh);
				const Result r = rig.Scene(rig.untrustedField, &dir);
				AssertIdentical(today.out, r.out, L"a grid that is not the field's: today's output exactly");
				Assert::AreEqual(0ull, r.frames);
				Assert::AreEqual(static_cast<unsigned long long>(dir.consumer.prepares), r.late);
				Assert::IsTrue(r.lateNow);
				FakeDirectory dir2;
				dir2.consumer.answer = VpRepair::CameraConsumerOutcome::Applied;
				dir2.consumer.fill = rig.Input(rig.cameraLabels, kGw, kGh + 1);
				const Result r2 = rig.Scene(rig.untrustedField, &dir2);
				AssertIdentical(today.out, r2.out, L"a grid that is not the field's: today's output exactly");
				Assert::AreEqual(static_cast<unsigned long long>(dir2.consumer.prepares), r2.late);
			}
			// No record: wanted but not there. Late, with no failed pass to report.
			{
				FakeDirectory dir;
				dir.consumer.answer = VpRepair::CameraConsumerOutcome::NoRecord;
				const Result r = rig.Scene(rig.untrustedField, &dir);
				AssertIdentical(today.out, r.out, L"no record: today's output exactly");
				Assert::AreEqual(0ull, r.frames);
				Assert::AreEqual(static_cast<unsigned long long>(dir.consumer.prepares), r.late);
				Assert::AreEqual(0, dir.consumer.passFailed);
				Assert::IsTrue(r.lateNow);
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(CameraOffNoHostKeyAndNoFieldNeverAskOrCountLate)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CameraOffNoHostKeyAndNoFieldNeverAskOrCountLate)
		{
			Rig rig;
			rig.Start();
			const Result today = rig.Scene(rig.untrustedField, nullptr);
			// Switch off: asked, answered Off, nothing wanted and nothing late.
			FakeDirectory off;
			off.consumer.answer = VpRepair::CameraConsumerOutcome::Off;
			const Result r = rig.Scene(rig.untrustedField, &off);
			Assert::IsTrue(off.asks > 0, L"the directory was asked");
			Assert::IsTrue(off.consumer.prepares >= 2, L"the consumer was asked on the frames with valid vectors");
			Assert::IsTrue(off.consumer.lastKind == VpRepair::CameraConsumerKind::TextureRestore);
			AssertIdentical(today.out, r.out, L"switch off: today's output exactly");
			Assert::AreEqual(0ull, r.frames);
			Assert::AreEqual(0ull, r.late, L"off is not late");
			Assert::IsFalse(r.wanted);
			Assert::IsFalse(r.lateNow);
			// No host key: a directory is installed on the hub but the module has no hostId, so it is never asked.
			FakeDirectory keyless;
			keyless.consumer.answer = VpRepair::CameraConsumerOutcome::Applied;
			keyless.consumer.fill = rig.Input(rig.cameraLabels);
			const Result nokey = rig.Scene(rig.untrustedField, &keyless, false);
			Assert::AreEqual(0, keyless.asks, L"no host key = no camera ask");
			Assert::AreEqual(0, keyless.consumer.prepares);
			Assert::AreEqual(0ull, nokey.late);
			Assert::AreEqual(0ull, nokey.frames);
			Assert::IsFalse(nokey.lateNow);
			AssertIdentical(today.out, nokey.out, L"no host key: today's output exactly");
			// No field (no valid vectors): the camera only refines vectors the field already has, so it is never asked.
			FakeDirectory idle;
			idle.consumer.answer = VpRepair::CameraConsumerOutcome::Applied;
			idle.consumer.fill = rig.Input(rig.cameraLabels);
			const Result none = rig.Scene(nullptr, &idle);
			Assert::AreEqual(0, idle.asks, L"no field = no camera ask");
			Assert::AreEqual(0ull, none.late);
			Assert::AreEqual(0ull, none.frames);
			Assert::IsFalse(none.lateNow);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(AHoldLabelGivesNoVectorOnAnUntrustedBlockAndTrustedBlocksKeepTheirs)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(AHoldLabelGivesNoVectorOnAnUntrustedBlockAndTrustedBlocksKeepTheirs)
		{
			Rig rig;
			rig.Start();
			const Result today = rig.Scene(rig.untrustedField, nullptr);
			const Result measured = rig.Scene(rig.trustedField, nullptr);
			{
				// Untrusted blocks labelled Hold: no vector, today's decisions.
				FakeDirectory dir;
				dir.consumer.answer = VpRepair::CameraConsumerOutcome::Applied;
				dir.consumer.fill = rig.Input(rig.holdLabels);
				const Result r = rig.Scene(rig.untrustedField, &dir);
				Assert::IsTrue(r.frames > 0, L"the camera variant ran");
				Assert::AreEqual(0ull, r.late);
				AssertIdentical(today.out, r.out, L"Hold = no vector, as an untrusted block today");
			}
			{
				// Trusted blocks with prefer off keep their measured vector, whatever the labels say.
				FakeDirectory dir;
				dir.consumer.answer = VpRepair::CameraConsumerOutcome::Applied;
				dir.consumer.fill = rig.Input(rig.holdLabels);
				const Result r = rig.Scene(rig.trustedField, &dir);
				Assert::IsTrue(r.frames > 0);
				AssertIdentical(measured.out, r.out, L"a trusted block keeps its measured vector (prefer off)");
			}
			{
				// The same with Camera labels (code 1, residual 0) whose model vector (0, 0) disagrees with the measured pan.
				FakeDirectory dir;
				dir.consumer.answer = VpRepair::CameraConsumerOutcome::Applied;
				dir.consumer.fill = rig.Input(rig.otherModelLabels);
				const Result r = rig.Scene(rig.trustedField, &dir);
				Assert::IsTrue(r.frames > 0);
				AssertIdentical(measured.out, r.out, L"a trusted block keeps its measured vector against a disagreeing Camera model (prefer off)");
			}
		}
	};
}
