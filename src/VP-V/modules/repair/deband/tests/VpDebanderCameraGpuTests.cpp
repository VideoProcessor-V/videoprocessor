// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "pch.h"
#include <VP-V/tests/VpLutGpuTestSupport.h>

// Camera consumers, lane A (T13, T22): the debander's hold along the vectors with the camera's P8 labels, on the GPU. The scene is
// the hold test's: frame 1 is banded on its left half (fully blurred there), frame 2 is texture; the content moves 64 px right, so
// where the banded half went the hold keeps blurring partly, and nowhere else. The measured field here is UNTRUSTED everywhere
// (no hold today); the camera's labels carry the motion instead. The hub's query slot is swapped for a fake directory (RAII).
#include <VP-V/core/hub/HubQuery.h>
#include <VP-V/modules/repair/CameraConsumerInterface.h>
#include <VP-V/modules/repair/deband/VpDebander.h>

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
		constexpr int kW = 512, kH = 256;
		constexpr int kGw = kW / 16, kGh = kH / 16;   // the field's 16 px block grid

		struct FakeConsumer : VpRepair::ICameraConsumer
		{
			int prepares = 0, passFailed = 0;
			VpRepair::CameraConsumerKind lastKind = VpRepair::CameraConsumerKind::GrainMap;
			uint64_t lastSeq = 0;
			VpRepair::CameraConsumerOutcome answer = VpRepair::CameraConsumerOutcome::Applied;
			VpRepair::CameraConsumerInput fill;
			VpRepair::CameraConsumerOutcome Prepare(VpRepair::CameraConsumerKind kind, uint64_t seq, VpRepair::CameraConsumerInput& out,
				uint64_t = 0) override
			{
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

		float HalfToFloat(uint16_t h)
		{
			const int sign = (h >> 15) & 1, exponent = (h >> 10) & 31, mantissa = h & 1023;
			const float value = exponent == 0 ? std::ldexp(static_cast<float>(mantissa), -24) :
				exponent == 31 ? (mantissa ? NAN : INFINITY) : std::ldexp(static_cast<float>(mantissa | 1024), exponent - 25);
			return sign ? -value : value;
		}

		struct Result
		{
			std::vector<double> out;   // 10-bit codes
			double moved = 0, beyond = 0;
			unsigned long long frames = 0, late = 0, held = 0;
			bool lateNow = false;
		};

		struct Rig
		{
			TargetLutGpuFixture fixture;
			pl_gpu gpu = nullptr;
			pl_dispatch dispatch = nullptr;
			pl_tex halfTex = nullptr, texTex = nullptr, untrustedField = nullptr, trustedField = nullptr;
			pl_tex cameraLabels = nullptr, holdLabels = nullptr, otherModelLabels = nullptr;
			std::vector<int> texture;
			int dummyHost = 0;
			VpDebander::Params params;

			~Rig()
			{
				// the fixture (declared first) is still alive here
				if (gpu)
				{
					pl_tex_destroy(gpu, &halfTex);
					pl_tex_destroy(gpu, &texTex);
					pl_tex_destroy(gpu, &untrustedField);
					pl_tex_destroy(gpu, &trustedField);
					pl_tex_destroy(gpu, &cameraLabels);
					pl_tex_destroy(gpu, &holdLabels);
					pl_tex_destroy(gpu, &otherModelLabels);
					pl_dispatch_destroy(&dispatch);
				}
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

			pl_tex Rgba32f(int w, int h, const std::vector<float>& data)
			{
				pl_tex_params p{};
				p.w = w; p.h = h; p.format = pl_find_named_fmt(gpu, "rgba32f"); p.sampleable = true; p.initial_data = data.data();
				pl_tex t = pl_tex_create(gpu, &p);
				Assert::IsNotNull(t, L"cannot create the texture");
				return t;
			}

			void Start()
			{
				Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
				gpu = fixture.Gpu();
				dispatch = pl_dispatch_create(fixture.Log(), gpu);
				std::vector<int> ramp(static_cast<size_t>(kW) * kH), half(ramp.size());
				texture.resize(ramp.size());
				std::mt19937 rng(9);
				std::normal_distribution<double> noise(0.0, 12.0);
				for (int y = 0; y < kH; ++y)
					for (int x = 0; x < kW; ++x)
					{
						const size_t i = static_cast<size_t>(y) * kW + x;
						ramp[i] = 4 * (100 + x / 32);
						texture[i] = static_cast<int>(std::lround(500 + noise(rng)));
						half[i] = x < kW / 2 ? ramp[i] : texture[i];
					}
				halfTex = Upload(half);
				texTex = Upload(texture);
				// Measured fields: (vx, vy, trust, error) per block, content moving 64 px right. Untrusted: no vector today.
				std::vector<float> trusted, untrusted;
				for (int i = 0; i < kGw * kGh; ++i)
				{
					trusted.insert(trusted.end(), { 64.0f, 0.0f, 1.0f, 0.0f });
					untrusted.insert(untrusted.end(), { 0.0f, 0.0f, 0.0f, 0.0f });
				}
				trustedField = Rgba32f(kGw, kGh, trusted);
				untrustedField = Rgba32f(kGw, kGh, untrusted);
				// P8 labels: every block Camera (code 1) with the model vector (64, 0); or every block Hold (code 3).
				std::vector<float> cam, hold, other;
				for (int i = 0; i < kGw * kGh; ++i)
				{
					cam.insert(cam.end(), { 64.0f, 0.0f, 0.0f, 1.0f });
					hold.insert(hold.end(), { 64.0f, 0.0f, 0.0f, 3.0f });
					other.insert(other.end(), { 0.0f, 0.0f, 0.0f, 1.0f });   // Camera blocks whose model vector disagrees with the measured (64, 0)
				}
				cameraLabels = Rgba32f(kGw, kGh, cam);
				holdLabels = Rgba32f(kGw, kGh, hold);
				otherModelLabels = Rgba32f(kGw, kGh, other);
				params.thresholdCodes = VpDebander::Strength(8.0, 10, 1.0, true);
				params.colorDepth = 10;
				params.radiusScale = 1080.0 / kH;
				params.grainGuard = false;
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

			std::vector<double> Readback(pl_tex tex)
			{
				pl_tex_params rp{};
				rp.w = kW; rp.h = kH; rp.format = tex->params.format; rp.host_readable = true; rp.blit_dst = true;
				pl_tex readable = pl_tex_create(gpu, &rp);
				Assert::IsNotNull(readable);
				pl_tex_blit_params bp{}; bp.src = tex; bp.dst = readable;
				pl_tex_blit(gpu, &bp);
				std::vector<double> v(static_cast<size_t>(kW) * kH);
				std::vector<uint16_t> raw(v.size());
				pl_tex_transfer_params d{}; d.tex = readable; d.ptr = raw.data();
				pl_gpu_finish(gpu);
				Assert::IsTrue(pl_tex_download(gpu, &d));
				const bool isFloat = readable->params.format->type == PL_FMT_FLOAT;
				for (size_t i = 0; i < v.size(); ++i)
					v[i] = isFloat ? HalfToFloat(raw[i]) * 65535.0 / 64.0 : raw[i] / 64.0;
				pl_tex_destroy(gpu, &readable);
				return v;
			}

			double Change(const std::vector<double>& o, int x0, int x1) const
			{
				double sum = 0; int count = 0;
				for (int y = 40; y < kH - 40; ++y)
					for (int x = x0; x < x1; ++x) { sum += std::fabs(o[static_cast<size_t>(y) * kW + x] - texture[static_cast<size_t>(y) * kW + x]); ++count; }
				return sum / count;
			}

			// Source frames 10 (banded half) and 11 (texture) through one fresh module. `dir` null: no host key and no hub query.
			Result Scene(pl_tex field, FakeDirectory* dir, bool withHost = true, int slot = 0)
			{
				Result r;
				VpDebander::Module m;
				VpDebander::Params p = params;
				p.field = field;
				p.hostId = (dir && withHost) ? &dummyHost : nullptr;
				std::unique_ptr<HubGuard> guard;
				if (dir) guard.reset(new HubGuard(dir));
				pl_frame out{};
				p.sequence = 10;
				Assert::IsTrue(m.Apply(gpu, dispatch, FrameOf(halfTex), p, out, slot), ExtendedRangeGpuProbe::ToWide(m.LastError()).c_str());
				p.sequence = 11;
				Assert::IsTrue(m.Apply(gpu, dispatch, FrameOf(texTex), p, out, slot), ExtendedRangeGpuProbe::ToWide(m.LastError()).c_str());
				r.out = Readback(out.planes[0].texture);
				r.moved = Change(r.out, 80, kW / 2 - 80);
				r.beyond = Change(r.out, kW / 2 + 160, kW - 16);
				r.frames = m.CameraFrames();
				r.late = m.CameraLateFrames();
				r.held = m.HeldFrames();
				r.lateNow = m.CameraLateNow();
				char line[200];
				snprintf(line, sizeof(line), "deband camera scene: change where the banded half was %.2f, where texture was %.2f; camera frames %llu late %llu held %llu\n",
					r.moved, r.beyond, r.frames, r.late, r.held);
				Logger::WriteMessage(line);
				m.Release(gpu);
				return r;
			}

			// One module: the main frame (slot 0) twice, then a slot-1 Apply on the same module. The camera counters and wanted state of
			// the main frame must survive the secondary slot (VpDebander.cpp resets them only for mainFrame).
			struct SlotState { unsigned long long framesAfterMain, framesAfterSlot, lateAfterSlot; bool wantedAfterMain, lateNowAfterSlot; int asksAfterMain; };
			SlotState SlotOneAfterMain(pl_tex field, FakeDirectory* dir)
			{
				SlotState st{};
				VpDebander::Module m;
				VpDebander::Params p = params;
				p.field = field;
				p.hostId = &dummyHost;
				HubGuard guard(dir);
				pl_frame out{};
				p.sequence = 10;
				Assert::IsTrue(m.Apply(gpu, dispatch, FrameOf(halfTex), p, out, 0), ExtendedRangeGpuProbe::ToWide(m.LastError()).c_str());
				p.sequence = 11;
				Assert::IsTrue(m.Apply(gpu, dispatch, FrameOf(texTex), p, out, 0), ExtendedRangeGpuProbe::ToWide(m.LastError()).c_str());
				st.framesAfterMain = m.CameraFrames();
				st.asksAfterMain = dir->asks;
				st.wantedAfterMain = !m.CameraLateNow();   // applied this frame: not late
				p.sequence = 11;
				Assert::IsTrue(m.Apply(gpu, dispatch, FrameOf(texTex), p, out, 1), ExtendedRangeGpuProbe::ToWide(m.LastError()).c_str());
				st.framesAfterSlot = m.CameraFrames();
				st.lateAfterSlot = m.CameraLateFrames();
				st.lateNowAfterSlot = m.CameraLateNow();
				m.Release(gpu);
				return st;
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

	TEST_CLASS(VpDebanderCameraGpuTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(CameraLabelsHoldTheBlurAlongTheModelVectorWhereTheMeasuredFieldIsUntrusted)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CameraLabelsHoldTheBlurAlongTheModelVectorWhereTheMeasuredFieldIsUntrusted)
		{
			Rig rig;
			rig.Start();
			const Result today = rig.Scene(rig.untrustedField, nullptr);
			Assert::AreEqual(1ull, today.held, L"the hold ran on frame 2 (a field and a consecutive frame)");
			Assert::IsTrue(today.moved < 1.0 && today.beyond < 1.0, L"today: no trusted vector, per-frame decisions (texture almost untouched)");

			FakeDirectory dir;
			dir.consumer.answer = VpRepair::CameraConsumerOutcome::Applied;
			dir.consumer.fill = rig.Input(rig.cameraLabels);
			const Result cam = rig.Scene(rig.untrustedField, &dir);
			Assert::AreEqual(1, dir.consumer.prepares, L"asked once, on the hold's frame only");
			Assert::IsTrue(dir.consumer.lastKind == VpRepair::CameraConsumerKind::Debander);
			Assert::IsTrue(dir.consumer.lastSeq == 11);
			Assert::IsTrue(dir.lastHost != nullptr);
			Assert::AreEqual(1ull, cam.frames, L"the camera's vectors drove the hold");
			Assert::AreEqual(0ull, cam.late);
			Assert::IsFalse(cam.lateNow);
			Assert::AreEqual(0, dir.consumer.passFailed);
			Assert::IsTrue(cam.moved > 1.5 * cam.beyond, L"the blur weight followed the camera's motion");
			Assert::IsTrue(cam.moved > today.moved, L"steadier blur where the banded area was");
			Assert::IsTrue(cam.beyond <= 1.05 * today.beyond + 0.02, L"never more blur on texture than this frame's own decisions give");

			// The same motion measured and trusted (no camera) holds the same way: the model vector took the measured one's place.
			const Result measured = rig.Scene(rig.trustedField, nullptr);
			Assert::IsTrue(MeanAbsDiff(measured.out, cam.out) < 0.05, L"camera on an untrusted field = the measured hold on the same motion");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(LateOrMissingLabelsRunTodaysHoldAndAreCountedLate)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LateOrMissingLabelsRunTodaysHoldAndAreCountedLate)
		{
			Rig rig;
			rig.Start();
			const Result today = rig.Scene(rig.untrustedField, nullptr);

			// Applied, but the labels are absent.
			{
				FakeDirectory dir;
				dir.consumer.answer = VpRepair::CameraConsumerOutcome::Applied;
				dir.consumer.fill = rig.Input(nullptr);
				const Result r = rig.Scene(rig.untrustedField, &dir);
				AssertIdentical(today.out, r.out, L"absent labels: today's hold exactly");
				Assert::AreEqual(0ull, r.frames);
				Assert::AreEqual(1ull, r.late);
				Assert::IsTrue(r.lateNow, L"the late is visible");
				Assert::AreEqual(1, dir.consumer.passFailed, L"an Applied answer that could not be used is reported to the consumer");
			}
			// Applied, but the labels' grid is not the field's block grid (wider, then shorter).
			{
				FakeDirectory dir;
				dir.consumer.answer = VpRepair::CameraConsumerOutcome::Applied;
				dir.consumer.fill = rig.Input(rig.cameraLabels, kGw + 1, kGh);
				const Result r = rig.Scene(rig.untrustedField, &dir);
				AssertIdentical(today.out, r.out, L"a grid that is not the field's: today's hold exactly");
				Assert::AreEqual(0ull, r.frames);
				Assert::AreEqual(1ull, r.late);
				Assert::IsTrue(r.lateNow);
				Assert::AreEqual(1, dir.consumer.passFailed);
				FakeDirectory dir2;
				dir2.consumer.answer = VpRepair::CameraConsumerOutcome::Applied;
				dir2.consumer.fill = rig.Input(rig.cameraLabels, kGw, kGh - 1);
				const Result r2 = rig.Scene(rig.untrustedField, &dir2);
				AssertIdentical(today.out, r2.out, L"a grid that is not the field's: today's hold exactly");
				Assert::AreEqual(1ull, r2.late);
			}
			// No record for the frame: wanted but not available. Late, and nothing to report as a failed pass.
			{
				FakeDirectory dir;
				dir.consumer.answer = VpRepair::CameraConsumerOutcome::NoRecord;
				const Result r = rig.Scene(rig.untrustedField, &dir);
				AssertIdentical(today.out, r.out, L"no record: today's hold exactly");
				Assert::AreEqual(0ull, r.frames);
				Assert::AreEqual(1ull, r.late);
				Assert::IsTrue(r.lateNow);
				Assert::AreEqual(0, dir.consumer.passFailed);
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(CameraOffAndNoHoldAreNotWantedAndNeverLate)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CameraOffAndNoHoldAreNotWantedAndNeverLate)
		{
			Rig rig;
			rig.Start();
			const Result today = rig.Scene(rig.untrustedField, nullptr);
			Assert::AreEqual(0ull, today.late);
			Assert::IsFalse(today.lateNow);
			FakeDirectory off;
			off.consumer.answer = VpRepair::CameraConsumerOutcome::Off;
			const Result r = rig.Scene(rig.untrustedField, &off);
			AssertIdentical(today.out, r.out, L"switch off: today's hold exactly");
			Assert::AreEqual(0ull, r.frames);
			Assert::AreEqual(0ull, r.late, L"off is not late");
			Assert::IsFalse(r.lateNow);
			Assert::AreEqual(1, off.consumer.prepares);
			// No hold (no field): the debander never asks the camera.
			FakeDirectory idle;
			idle.consumer.answer = VpRepair::CameraConsumerOutcome::Applied;
			idle.consumer.fill = rig.Input(rig.cameraLabels);
			const Result none = rig.Scene(nullptr, &idle);
			Assert::AreEqual(0, idle.asks, L"no field = no hold = no camera ask");
			Assert::AreEqual(0ull, none.late);
			Assert::AreEqual(0ull, none.frames);
			// No host key: a directory is installed but the module has no hostId, so it is never asked.
			FakeDirectory keyless;
			keyless.consumer.answer = VpRepair::CameraConsumerOutcome::Applied;
			keyless.consumer.fill = rig.Input(rig.cameraLabels);
			const Result nokey = rig.Scene(rig.untrustedField, &keyless, false);
			Assert::AreEqual(0, keyless.asks, L"no host key = no camera ask");
			Assert::AreEqual(0, keyless.consumer.prepares);
			Assert::AreEqual(0ull, nokey.frames);
			Assert::AreEqual(0ull, nokey.late);
			Assert::IsFalse(nokey.lateNow);
			AssertIdentical(today.out, nokey.out, L"no host key: today's hold exactly");
			// A secondary slot (not the main frame) never queries, whatever the directory would answer.
			const Result todaySlot = rig.Scene(rig.untrustedField, nullptr, true, 1);
			FakeDirectory side;
			side.consumer.answer = VpRepair::CameraConsumerOutcome::Applied;
			side.consumer.fill = rig.Input(rig.cameraLabels);
			const Result slot1 = rig.Scene(rig.untrustedField, &side, true, 1);
			Assert::AreEqual(0, side.asks, L"slot != 0 never queries");
			Assert::AreEqual(0, side.consumer.prepares);
			Assert::AreEqual(0ull, slot1.frames);
			Assert::AreEqual(0ull, slot1.late);
			Assert::IsFalse(slot1.lateNow);
			AssertIdentical(todaySlot.out, slot1.out, L"slot 1: the same output as without a directory");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(ASecondarySlotApplyKeepsTheMainFramesCameraState)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ASecondarySlotApplyKeepsTheMainFramesCameraState)
		{
			Rig rig;
			rig.Start();
			FakeDirectory dir;
			dir.consumer.answer = VpRepair::CameraConsumerOutcome::Applied;
			dir.consumer.fill = rig.Input(rig.cameraLabels);
			const Rig::SlotState st = rig.SlotOneAfterMain(rig.untrustedField, &dir);
			Assert::IsTrue(st.framesAfterMain > 0, L"the main frame applied the camera");
			Assert::IsTrue(st.wantedAfterMain, L"the main frame was not late");
			Assert::AreEqual(st.framesAfterMain, st.framesAfterSlot, L"a slot-1 Apply leaves the camera frame count as the main frame had it");
			Assert::AreEqual(0ull, st.lateAfterSlot);
			Assert::IsFalse(st.lateNowAfterSlot, L"a slot-1 Apply does not clear or flip the main frame's wanted/applied state");
			Assert::IsTrue(st.asksAfterMain > 0, L"the main frames asked");
			Assert::AreEqual(st.asksAfterMain, dir.asks, L"the slot-1 Apply never asked");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(AHoldLabelGivesNoHoldOnAnUntrustedBlockAndTrustedBlocksKeepTheirVector)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(AHoldLabelGivesNoHoldOnAnUntrustedBlockAndTrustedBlocksKeepTheirVector)
		{
			Rig rig;
			rig.Start();
			const Result today = rig.Scene(rig.untrustedField, nullptr);
			const Result measured = rig.Scene(rig.trustedField, nullptr);
			Assert::IsTrue(measured.moved > 1.5 * measured.beyond, L"the trusted field does hold along its motion");
			// Untrusted blocks labelled Hold: no vector, no hold, exactly today's decisions.
			{
				FakeDirectory dir;
				dir.consumer.answer = VpRepair::CameraConsumerOutcome::Applied;
				dir.consumer.fill = rig.Input(rig.holdLabels);
				const Result r = rig.Scene(rig.untrustedField, &dir);
				Assert::AreEqual(1ull, r.frames, L"the camera variant ran");
				Assert::AreEqual(0ull, r.late);
				AssertIdentical(today.out, r.out, L"Hold = no hold, as an untrusted block today");
			}
			// Trusted blocks with prefer off keep their measured vector, whatever the labels say.
			{
				FakeDirectory dir;
				dir.consumer.answer = VpRepair::CameraConsumerOutcome::Applied;
				dir.consumer.fill = rig.Input(rig.holdLabels);
				const Result r = rig.Scene(rig.trustedField, &dir);
				Assert::AreEqual(1ull, r.frames);
				AssertIdentical(measured.out, r.out, L"a trusted block keeps its measured vector (prefer off)");
			}
			// The same with Camera labels (code 1, residual 0) whose model vector (0, 0) differs from the measured (64, 0): the
			// measured vector must still win with prefer off (a Hold label alone cannot show that).
			{
				FakeDirectory dir;
				dir.consumer.answer = VpRepair::CameraConsumerOutcome::Applied;
				dir.consumer.fill = rig.Input(rig.otherModelLabels);
				const Result r = rig.Scene(rig.trustedField, &dir);
				Assert::AreEqual(1ull, r.frames);
				AssertIdentical(measured.out, r.out, L"a trusted block keeps its measured vector against a disagreeing Camera model (prefer off)");
			}
		}
	};
}
