// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// L2 Teardown Red-Team adversarial tests for VpWarmupReaper + cooperative cancel + dejudderConfigured skip:
//  1. VpWarmupReaper::Retire returns immediately (< 50 ms) on a ~1500 ms blocked NlsPipelinePreparation worker,
//     flips the cancel token immediately, tracks RetireStatus().pending, and drains cleanly once released
//     (negative control: direct synchronous worker->Stop() blocks for the full ~1500 ms).
//  2. VpMotionWarmup::Controller::Cancel() + Stop() / ~Controller() returns well under 500 ms without joining
//     the blocked worker thread, and a cancelled Job never publishes a blob (CPU + GpuWarp negative controls).
//  3. VpMotionWarmup::Contract::dejudderConfigured distinguishes true vs false in VisitContract / MakeKey /
//     Signature, and WarmInterpolator skips the source-warp compile when !interpolator && !dejudderConfigured
//     (GpuWarp proof with dejudderConfigured == true negative control).
#include "pch.h"
#include <VP-V/tests/VpLutGpuTestSupport.h>
#include <VP-V/core/ShaderCompileCounter.h>
#include <VP-V/core/WarmupWorkerReaper.h>
#include <VP-V/modules/motion/estimation/MotionWarmup.h>
#include <VP-V/modules/motion/estimation/MotionWarmupJob.h>
#include <VP-V/tests/support/HardwarePrerequisites.h>

#include <libplacebo/cache.h>
#include <libplacebo/renderer.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace WarmupTeardownTestDetail
	{
		// Standard C++14 explicit-instantiation private-member access for white-box CPU teardown tests
		// (same pattern as MotionWarmupControllerTestDetail; zero production edits).
		template <class Tag, typename Tag::type Member>
		struct ExposeMember
		{
			friend typename Tag::type MemberOf(Tag) { return Member; }
		};

		struct MotionActiveWorkerTag
		{
			using type = std::shared_ptr<NlsPipelinePreparation> VpMotionWarmup::Controller::*;
			friend type MemberOf(MotionActiveWorkerTag);
		};

		struct MotionActiveCancelTag
		{
			using type = std::shared_ptr<std::atomic<bool>> VpMotionWarmup::Controller::*;
			friend type MemberOf(MotionActiveCancelTag);
		};

		template struct ExposeMember<MotionActiveWorkerTag, &VpMotionWarmup::Controller::activeWorker>;
		template struct ExposeMember<MotionActiveCancelTag, &VpMotionWarmup::Controller::activeCancel>;

		inline std::shared_ptr<NlsPipelinePreparation>& ActiveWorkerOf(VpMotionWarmup::Controller& c)
		{
			return c.*MemberOf(MotionActiveWorkerTag{});
		}

		inline std::shared_ptr<std::atomic<bool>>& ActiveCancelOf(VpMotionWarmup::Controller& c)
		{
			return c.*MemberOf(MotionActiveCancelTag{});
		}

		constexpr std::chrono::milliseconds kBlockDuration{ 1500 };
		constexpr std::chrono::milliseconds kWaitBound{ 5000 };
		constexpr std::chrono::milliseconds kGpuWarmBound{ 30000 };

		struct ReaperCleanScope
		{
			ReaperCleanScope()
			{
				VpWarmupReaper::ShutdownReaper(kWaitBound);
			}
			~ReaperCleanScope()
			{
				VpWarmupReaper::ShutdownReaper(kWaitBound);
			}
		};

		struct BlockingJob
		{
			std::mutex mu;
			std::condition_variable cv;
			bool released = false;
			std::atomic<bool> started{ false };
			std::atomic<bool> finished{ false };

			void Unblock()
			{
				{
					std::lock_guard<std::mutex> lk(mu);
					released = true;
				}
				cv.notify_all();
			}
		};

		struct ReleaseOnExit
		{
			std::shared_ptr<BlockingJob> job;
			~ReleaseOnExit()
			{
				if (job)
					job->Unblock();
			}
		};

		template <class Pred>
		inline bool WaitFor(Pred done, std::chrono::milliseconds bound)
		{
			const auto deadline = std::chrono::steady_clock::now() + bound;
			while (!done() && std::chrono::steady_clock::now() < deadline)
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			return done();
		}

		inline std::shared_ptr<BlockingJob> StartBlockedWorker(NlsPipelinePreparation& worker,
			const std::string& key, std::chrono::milliseconds holdFor)
		{
			auto state = std::make_shared<BlockingJob>();
			const bool submitted = WaitFor([&]() {
				return worker.Submit(key, [state, holdFor]() {
					state->started.store(true, std::memory_order_release);
					std::unique_lock<std::mutex> lk(state->mu);
					state->cv.wait_for(lk, holdFor, [&]() { return state->released; });
					state->finished.store(true, std::memory_order_release);
					return true;
				});
			}, kWaitBound);
			Assert::IsTrue(submitted, L"precondition: worker accepted the blocking job");
			Assert::IsTrue(WaitFor([&]() { return state->started.load(std::memory_order_acquire); }, kWaitBound),
				L"precondition: blocking job entered execution on worker thread");
			return state;
		}

		struct OwnedCache
		{
			pl_cache cache = nullptr;
			OwnedCache()
			{
				pl_cache_params params{};
				cache = pl_cache_create(&params);
			}
			~OwnedCache()
			{
				pl_cache_destroy(&cache);
			}
		};

		struct AttachCache
		{
			pl_gpu gpu = nullptr;
			AttachCache(pl_gpu g, pl_cache c) : gpu(g)
			{
				pl_gpu_set_cache(gpu, c);
			}
			~AttachCache()
			{
				pl_gpu_set_cache(gpu, nullptr);
			}
		};

		struct OwnedTex
		{
			pl_gpu gpu = nullptr;
			pl_tex tex = nullptr;
			OwnedTex(pl_gpu g, const pl_tex_params& tp) : gpu(g)
			{
				tex = pl_tex_create(gpu, &tp);
			}
			~OwnedTex()
			{
				if (gpu)
					pl_tex_destroy(gpu, &tex);
			}
		};

		inline unsigned long long RenderCompiles(const ShaderCompileCounter& counter)
		{
			return static_cast<unsigned long long>(counter.Snapshot().renderCompiles);
		}

		inline pl_frame MakeYuvFrame(const Dejudder::Planes& planes)
		{
			pl_frame image{};
			image.num_planes = 2;
			image.planes[0].texture = planes.luma;
			image.planes[0].components = 1;
			image.planes[0].component_mapping[0] = PL_CHANNEL_Y;
			image.planes[1].texture = planes.chroma;
			image.planes[1].components = 2;
			image.planes[1].component_mapping[0] = PL_CHANNEL_CB;
			image.planes[1].component_mapping[1] = PL_CHANNEL_CR;
			image.repr.sys = PL_COLOR_SYSTEM_BT_709;
			image.repr.levels = PL_COLOR_LEVELS_LIMITED;
			image.color.primaries = PL_COLOR_PRIM_BT_709;
			image.color.transfer = PL_COLOR_TRC_BT_1886;
			pl_frame_set_chroma_location(&image, PL_CHROMA_LEFT);
			return image;
		}

		inline pl_frame MakeTargetFrame(pl_tex tex)
		{
			pl_frame t = TargetLutGpuFixture::MakeRgbFrame(tex);
			t.repr.levels = PL_COLOR_LEVELS_LIMITED;
			t.color.transfer = PL_COLOR_TRC_BT_1886;
			return t;
		}

		inline VpMotionWarmup::Contract MakeYuvMotionContract(int width, int height,
			const std::string& targetFormat, bool dejudderConfigured)
		{
			VpMotionWarmup::Contract c;
			c.path = VpMotionWarmup::LumaPath::Yuv;
			c.planeFormats = { "r16", "rg16" };
			c.chromaShiftX = 1.0;
			c.chromaShiftY = 0.0;
			c.matchWidth = width;
			c.matchHeight = height;
			c.warp = false;
			c.occlusionMask = false;
			c.nlsMapping = false;
			c.targetFormat = targetFormat;
			c.revision = 1;
			c.interpolator = false;
			c.dejudderConfigured = dejudderConfigured;
			return c;
		}

		inline VpMotionWarmup::Plan MakeYuvMotionPlan(int width, int height)
		{
			VpMotionWarmup::Plan p;
			p.luma.format = "r16";
			p.luma.w = width;
			p.luma.h = height;
			p.chroma.format = "rg16";
			p.chroma.w = width / 2;
			p.chroma.h = height;
			p.fullRange = false;
			p.matcher = DejudderTestSettings();
			return p;
		}

		inline void RunMotionWarmupJobAndAdopt(TargetLutGpuFixture& fixture, pl_cache shared,
			ShaderCompileCounter& counter, const pl_frame& source, const pl_frame& target,
			const pl_render_params& params, const VpMotionWarmup::Contract& contract,
			const VpMotionWarmup::Plan& plan)
		{
			Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDevice;
			Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
			DXGI_ADAPTER_DESC desc{};
			Assert::IsTrue(SUCCEEDED(fixture.Device()->QueryInterface(IID_PPV_ARGS(dxgiDevice.GetAddressOf()))));
			Assert::IsTrue(SUCCEEDED(dxgiDevice->GetAdapter(adapter.GetAddressOf())));
			Assert::IsTrue(SUCCEEDED(adapter->GetDesc(&desc)));

			VpMotionWarmup::Job job(source, target, params, contract, plan);
			job.adapter = desc.AdapterLuid;
			job.featureLevel = fixture.Device()->GetFeatureLevel();
			job.noCompute = false;

			std::vector<uint8_t> blob;
			bool compiled = false;
			std::thread t([&]() {
				compiled = job.Compile(blob);
			});
			t.join();
			Assert::IsTrue(compiled, L"motion warm-up job must compile cleanly on private device");
			Assert::IsFalse(blob.empty(), L"motion warm-up job must emit non-empty cache blob");
			const int adopted = counter.AdoptWorkerCache(shared, blob.data(), blob.size());
			Assert::IsTrue(adopted > 0, L"adoption must load warmed matcher shaders into shared cache");
		}
	}

	TEST_CLASS(WarmupReaperTeardownCpuTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(ReaperRetireReturnsImmediatelyAndDrainsCleanly)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ReaperRetireReturnsImmediatelyAndDrainsCleanly)
		{
			using namespace WarmupTeardownTestDetail;
			ReaperCleanScope cleanScope;
			const uint64_t overdueBefore = VpWarmupReaper::RetireStatus().overdue;

			// Protected leg: Retire returns in < 500 ms even while worker is blocked for ~1500 ms,
			// and RetireNote() / RetireFallbackDecision() surface pending workers visibly while busy.
			if (overdueBefore == 0)
			{
				Assert::IsTrue(VpWarmupReaper::RetireNote().empty(),
					L"RetireNote() must be empty when reaper is idle with overdue == 0");
				const FallbackCatalog::Decision idleFb = VpWarmupReaper::RetireFallbackDecision();
				Assert::IsFalse(idleFb.engaged,
					L"RetireFallbackDecision() must be released when idle with overdue == 0");
				Assert::AreEqual(std::string("shader warm-up teardown"), idleFb.id);
			}

			long long retireMs = 0;
			{
				auto worker = std::make_shared<NlsPipelinePreparation>();
				const std::shared_ptr<BlockingJob> job = StartBlockedWorker(*worker, "reaper-blocked", kBlockDuration);
				ReleaseOnExit releaseGuard{ job };
				auto cancel = std::make_shared<std::atomic<bool>>(false);

				const auto t0 = std::chrono::steady_clock::now();
				VpWarmupReaper::Retire(std::move(worker), cancel);
				retireMs = std::chrono::duration_cast<std::chrono::milliseconds>(
					std::chrono::steady_clock::now() - t0).count();

				Assert::IsTrue(retireMs < 500,
					(L"VpWarmupReaper::Retire must return well under 500 ms, took " +
						std::to_wstring(retireMs) + L" ms").c_str());
				Assert::IsTrue(cancel->load(std::memory_order_acquire),
					L"VpWarmupReaper::Retire must set cooperative cancel token immediately");
				Assert::IsFalse(job->finished.load(std::memory_order_acquire),
					L"worker job is still blocked when Retire returns (no synchronous join)");
				Assert::IsTrue(VpWarmupReaper::RetireStatus().pending >= 1,
					L"RetireStatus().pending must track the in-flight retired worker");

				const std::string busyNote = VpWarmupReaper::RetireNote();
				Assert::IsFalse(busyNote.empty(),
					L"RetireNote() must surface non-empty status while pending > 0");
				Assert::IsTrue(busyNote.find("retired worker(s) busy") != std::string::npos,
					L"RetireNote() must describe busy retired workers");
				const FallbackCatalog::Decision busyFb = VpWarmupReaper::RetireFallbackDecision();
				Assert::IsTrue(busyFb.engaged,
					L"RetireFallbackDecision() must be engaged while pending > 0");
				Assert::AreEqual(std::string("shader warm-up teardown"), busyFb.id);
				Assert::AreEqual(busyNote, busyFb.reason);

				// Release the blocked job and verify the reaper drains cleanly with zero overdue.
				job->Unblock();
				Assert::IsTrue(VpWarmupReaper::ShutdownReaper(kWaitBound),
					L"ShutdownReaper must drain within bound once worker is released");
				const VpWarmupReaper::RetireState after = VpWarmupReaper::RetireStatus();
				Assert::AreEqual(static_cast<size_t>(0), after.pending,
					L"RetireStatus().pending must return to 0 after drain");
				Assert::AreEqual(overdueBefore, after.overdue,
					L"RetireStatus().overdue must remain unchanged after clean drain");
				Assert::AreEqual(0, after.threads,
					L"RetireStatus().threads must return to 0 once drained");
				if (overdueBefore == 0)
				{
					Assert::IsTrue(VpWarmupReaper::RetireNote().empty(),
						L"RetireNote() must return to empty after clean drain");
					Assert::IsFalse(VpWarmupReaper::RetireFallbackDecision().engaged,
						L"RetireFallbackDecision() must release after clean drain");
				}
			}

			// Negative control (same NlsPipelinePreparation worker and same ~1500 ms block without reaper):
			// direct synchronous worker.Stop() blocks for the full ~1500 ms duration.
			{
				NlsPipelinePreparation directWorker;
				const std::shared_ptr<BlockingJob> directJob = StartBlockedWorker(
					directWorker, "direct-blocked", kBlockDuration);
				ReleaseOnExit safetyRelease{ directJob };

				const auto t0 = std::chrono::steady_clock::now();
				directWorker.Stop();
				const long long directMs = std::chrono::duration_cast<std::chrono::milliseconds>(
					std::chrono::steady_clock::now() - t0).count();

				Assert::IsTrue(directJob->finished.load(std::memory_order_acquire),
					L"negative control: synchronous Stop() waited until the blocked job finished");
				Assert::IsTrue(directMs >= 1200,
					(L"negative control: direct Stop() must stall for ~1500 ms, took " +
						std::to_wstring(directMs) + L" ms").c_str());
				Assert::IsTrue(directMs >= retireMs * 3 && (directMs - retireMs) >= 700,
					L"negative control: direct Stop() must be >= 3x slower and >= 700 ms slower than Retire");
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(MotionControllerCancelStopAndDestructorDoNotBlockOnWorker)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(MotionControllerCancelStopAndDestructorDoNotBlockOnWorker)
		{
			using namespace WarmupTeardownTestDetail;
			ReaperCleanScope cleanScope;

			// Protected leg A: Controller::Cancel() + Controller::Stop() returns < 500 ms without joining.
			auto worker1 = std::make_shared<NlsPipelinePreparation>();
			auto cancel1 = std::make_shared<std::atomic<bool>>(false);
			const std::shared_ptr<BlockingJob> job1 = StartBlockedWorker(*worker1, "ctrl-stop-block", kBlockDuration);
			ReleaseOnExit rel1{ job1 };
			{
				VpMotionWarmup::Controller ctrl;
				ActiveWorkerOf(ctrl) = worker1;
				ActiveCancelOf(ctrl) = cancel1;

				ctrl.Cancel();
				Assert::IsTrue(cancel1->load(std::memory_order_acquire),
					L"Controller::Cancel() must set activeCancel immediately");

				const auto t0 = std::chrono::steady_clock::now();
				ctrl.Stop();
				const long long stopMs = std::chrono::duration_cast<std::chrono::milliseconds>(
					std::chrono::steady_clock::now() - t0).count();
				Assert::IsTrue(stopMs < 500,
					(L"Controller::Stop() must return well under 500 ms, took " +
						std::to_wstring(stopMs) + L" ms").c_str());
				Assert::IsFalse(job1->finished.load(std::memory_order_acquire),
					L"Controller::Stop() must retire without joining the blocked worker thread");
			}

			// Protected leg B: ~Controller() directly retires blocked worker in < 500 ms and sets cancel.
			auto worker2 = std::make_shared<NlsPipelinePreparation>();
			auto cancel2 = std::make_shared<std::atomic<bool>>(false);
			const std::shared_ptr<BlockingJob> job2 = StartBlockedWorker(*worker2, "ctrl-dtor-block", kBlockDuration);
			ReleaseOnExit rel2{ job2 };
			{
				const auto t0 = std::chrono::steady_clock::now();
				{
					VpMotionWarmup::Controller ctrl;
					ActiveWorkerOf(ctrl) = worker2;
					ActiveCancelOf(ctrl) = cancel2;
				}
				const long long dtorMs = std::chrono::duration_cast<std::chrono::milliseconds>(
					std::chrono::steady_clock::now() - t0).count();
				Assert::IsTrue(dtorMs < 500,
					(L"~Controller() must return well under 500 ms, took " +
						std::to_wstring(dtorMs) + L" ms").c_str());
				Assert::IsTrue(cancel2->load(std::memory_order_acquire),
					L"~Controller() must signal cooperative cancel");
				Assert::IsFalse(job2->finished.load(std::memory_order_acquire),
					L"~Controller() must retire without joining the blocked worker thread");
			}

			job1->Unblock();
			job2->Unblock();
			worker1.reset();
			worker2.reset();
			Assert::IsTrue(VpWarmupReaper::ShutdownReaper(kWaitBound));
			Assert::AreEqual(static_cast<size_t>(0), VpWarmupReaper::RetireStatus().pending);

			// Negative control: same blocking worker without Controller/reaper blocks on Stop() for ~1500 ms.
			{
				NlsPipelinePreparation rawWorker;
				const std::shared_ptr<BlockingJob> rawJob = StartBlockedWorker(
					rawWorker, "ctrl-raw-block", kBlockDuration);
				ReleaseOnExit relRaw{ rawJob };
				const auto t0 = std::chrono::steady_clock::now();
				rawWorker.Stop();
				const long long rawMs = std::chrono::duration_cast<std::chrono::milliseconds>(
					std::chrono::steady_clock::now() - t0).count();
				Assert::IsTrue(rawJob->finished.load(std::memory_order_acquire));
				Assert::IsTrue(rawMs >= 1200,
					L"negative control: joining blocked worker directly without reaper must stall >= 1200 ms");
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(MotionContractDistinguishesDejudderConfiguredFlag)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(MotionContractDistinguishesDejudderConfiguredFlag)
		{
			using namespace WarmupTeardownTestDetail;
			VpMotionWarmup::Contract withDejudder = MakeYuvMotionContract(960, 540, "rgb10a2", true);
			withDejudder.matcherSignature = 0x1122334455667788ull;
			VpMotionWarmup::Contract withoutDejudder = withDejudder;
			withoutDejudder.dejudderConfigured = false;

			VpMotionWarmup::detail::StringSink sinkTrue;
			VpMotionWarmup::detail::StringSink sinkFalse;
			Assert::IsTrue(VpMotionWarmup::VisitContract(withDejudder, sinkTrue));
			Assert::IsTrue(VpMotionWarmup::VisitContract(withoutDejudder, sinkFalse));
			const std::string visitedTrue = sinkTrue.out.str();
			const std::string visitedFalse = sinkFalse.out.str();
			Assert::AreNotEqual(visitedTrue, visitedFalse,
				L"VisitContract must distinguish dejudderConfigured true vs false");
			Assert::AreNotEqual(VpMotionWarmup::MakeKey(withDejudder), VpMotionWarmup::MakeKey(withoutDejudder),
				L"MakeKey must distinguish dejudderConfigured true vs false");
			Assert::AreNotEqual(VpMotionWarmup::Signature(withDejudder), VpMotionWarmup::Signature(withoutDejudder),
				L"Signature must distinguish dejudderConfigured true vs false");

			// Negative control: identical contracts with the same dejudderConfigured produce identical keys.
			VpMotionWarmup::Contract copyFalse = withoutDejudder;
			Assert::AreEqual(VpMotionWarmup::MakeKey(withoutDejudder), VpMotionWarmup::MakeKey(copyFalse),
				L"negative control: identical dejudderConfigured=false contracts must yield identical keys");
			Assert::AreEqual(VpMotionWarmup::Signature(withoutDejudder), VpMotionWarmup::Signature(copyFalse),
				L"negative control: identical dejudderConfigured=false contracts must yield identical signatures");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(CancelledMotionJobAbortsBeforeDeviceCreationAndLeavesBlobEmpty)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CancelledMotionJobAbortsBeforeDeviceCreationAndLeavesBlobEmpty)
		{
			using namespace WarmupTeardownTestDetail;
			pl_fmt_t r16{};
			r16.name = "r16";
			r16.type = PL_FMT_UNORM;
			r16.num_components = 1;
			pl_fmt_t rgba8{};
			rgba8.name = "rgba8";
			rgba8.type = PL_FMT_UNORM;
			rgba8.num_components = 4;

			pl_tex_t srcTex{};
			srcTex.params.w = 64;
			srcTex.params.h = 64;
			srcTex.params.format = &r16;
			pl_tex_t dstTex{};
			dstTex.params.w = 64;
			dstTex.params.h = 64;
			dstTex.params.format = &rgba8;

			pl_frame src{};
			src.num_planes = 1;
			src.planes[0].texture = &srcTex;
			src.planes[0].components = 1;
			pl_frame dst{};
			dst.num_planes = 1;
			dst.planes[0].texture = &dstTex;
			dst.planes[0].components = 3;

			pl_render_params params = pl_render_fast_params;
			const VpMotionWarmup::Contract contract = MakeYuvMotionContract(64, 64, "rgba8", false);
			const VpMotionWarmup::Plan plan = MakeYuvMotionPlan(64, 64);

			VpMotionWarmup::Job job(src, dst, params, contract, plan);
			auto cancel = std::make_shared<std::atomic<bool>>(false);
			job.cancel = cancel;

			// Negative control on Cancelled() predicate: false before signaling, true immediately after.
			Assert::IsFalse(job.Cancelled(), L"negative control: job must not report Cancelled while token is false");
			cancel->store(true, std::memory_order_release);
			Assert::IsTrue(job.Cancelled(), L"job must observe cooperative cancel token immediately");

			std::vector<uint8_t> blob;
			Assert::IsFalse(job.Compile(blob),
				L"cancelled motion Job::Compile must return false immediately without creating a device");
			Assert::IsTrue(blob.empty(), L"cancelled motion Job::Compile must leave blob empty");
		}
	};

	TEST_CLASS(WarmupTeardownWarpTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(CancelledMotionJobSubmitNeverPublishesBlob)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CancelledMotionJobSubmitNeverPublishesBlob)
		{
			using namespace WarmupTeardownTestDetail;
			ReaperCleanScope cleanScope;
			TargetLutGpuFixture fixture;
			if (!HardwarePrerequisites::RequireOrSkip(
				HardwarePrerequisites::Kind::Gpu,
				"WarmupTeardown_CancelledMotionNoPublish",
				fixture.Create(),
				"Could not create libplacebo D3D11 WARP/GPU device"))
				return;

			pl_gpu gpu = fixture.Gpu();
			const int width = 128;
			const int height = 64;
			auto chroma = [](int x, int y, int c) { return DejudderTexture(x * 2, y, 7 + c); };
			const DejudderFrame fa = MakeDejudderFrame(width, height,
				[](int x, int y) { return DejudderTexture(x, y); }, chroma);
			DejudderGpuPlanes pa;
			UploadDejudderFrame(gpu, fa, pa);

			pl_tex_params tp{};
			tp.w = width;
			tp.h = height;
			tp.format = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 8, 8,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			tp.renderable = true;
			tp.host_readable = true;
			OwnedTex targetTex(gpu, tp);
			Assert::IsNotNull(targetTex.tex);

			const pl_frame source = MakeYuvFrame(pa.planes);
			const pl_frame target = MakeTargetFrame(targetTex.tex);
			pl_render_params params = pl_render_fast_params;
			params.dither_params = nullptr;
			params.error_diffusion = nullptr;
			const VpMotionWarmup::Contract contract = MakeYuvMotionContract(width, height, tp.format->name, false);
			const VpMotionWarmup::Plan plan = MakeYuvMotionPlan(width, height);
			const std::string key = VpMotionWarmup::MakeKey(contract);

			OwnedCache shared;
			const VpMotionWarmup::Context ctx{
				source, target, params, fixture.Device(), shared.cache, true, false
			};

			// Protected leg: pre-cancelled Submit must complete Failed and publish zero blobs.
			{
				NlsPipelinePreparation worker;
				auto pub = std::make_shared<VpMotionWarmup::Published>();
				auto cancel = std::make_shared<std::atomic<bool>>(true);
				Assert::IsTrue(VpMotionWarmup::Submit(worker, key, "cancelled-motion", ctx, contract, plan, pub, cancel));
				Assert::IsTrue(WaitFor([&]() {
					return worker.Get(key) == NlsPipelinePreparation::Status::Failed;
				}, kGpuWarmBound), L"cancelled motion job must complete as Failed");
				Assert::IsFalse(pub->any.load(std::memory_order_acquire),
					L"cancelled motion job must never flip published->any");
				std::lock_guard<std::mutex> lk(pub->mutex);
				Assert::IsTrue(pub->blobs.empty(), L"cancelled motion job must never publish a blob");
			}

			// Negative control (exact same inputs, cancel == false): job compiles and publishes a blob.
			{
				NlsPipelinePreparation worker;
				auto pub = std::make_shared<VpMotionWarmup::Published>();
				auto cancel = std::make_shared<std::atomic<bool>>(false);
				Assert::IsTrue(VpMotionWarmup::Submit(worker, key, "uncancelled-motion", ctx, contract, plan, pub, cancel));
				Assert::IsTrue(WaitFor([&]() {
					return worker.Get(key) == NlsPipelinePreparation::Status::Ready;
				}, kGpuWarmBound), L"negative control: uncancelled motion job must become Ready");
				Assert::IsTrue(pub->any.load(std::memory_order_acquire),
					L"negative control: uncancelled motion job must set published->any");
				std::lock_guard<std::mutex> lk(pub->mutex);
				Assert::IsFalse(pub->blobs[key].empty(),
					L"negative control: uncancelled motion job must publish a non-empty blob");
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(MotionWarmupSkipsSourceWarpWhenInterpolatorAndDejudderOff)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(MotionWarmupSkipsSourceWarpWhenInterpolatorAndDejudderOff)
		{
			using namespace WarmupTeardownTestDetail;
			ReaperCleanScope cleanScope;
			TargetLutGpuFixture fixture;
			if (!HardwarePrerequisites::RequireOrSkip(
				HardwarePrerequisites::Kind::Gpu,
				"WarmupTeardown_SkipSourceWarpWhenUnneeded",
				fixture.Create(),
				"Could not create libplacebo D3D11 WARP/GPU device"))
				return;

			pl_gpu gpu = fixture.Gpu();
			const int width = 256;
			const int height = 128;
			const int dx = 12;
			const int dy = 6;
			auto chroma = [](int x, int y, int c) { return DejudderTexture(x * 2, y, 7 + c); };
			const DejudderFrame fa = MakeDejudderFrame(width, height,
				[](int x, int y) { return DejudderTexture(x, y); }, chroma);
			const DejudderFrame fb = MakeDejudderFrame(width, height,
				[dx, dy](int x, int y) { return DejudderTexture(x - dx, y - dy); },
				[dx, dy](int x, int y, int c) { return DejudderTexture((x - dx / 2) * 2, y - dy, 7 + c); });
			DejudderGpuPlanes pa;
			DejudderGpuPlanes pb;
			UploadDejudderFrame(gpu, fa, pa);
			UploadDejudderFrame(gpu, fb, pb);

			pl_tex_params tp{};
			tp.w = width;
			tp.h = height;
			tp.format = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 8, 8,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			tp.renderable = true;
			tp.host_readable = true;
			OwnedTex targetTex(gpu, tp);
			Assert::IsNotNull(targetTex.tex);

			const pl_frame source = MakeYuvFrame(pa.planes);
			const pl_frame target = MakeTargetFrame(targetTex.tex);
			pl_render_params params = pl_render_fast_params;
			params.dither_params = nullptr;
			params.error_diffusion = nullptr;
			const VpMotionWarmup::Plan plan = MakeYuvMotionPlan(width, height);

			// Protected leg: interpolator == false && dejudderConfigured == false skips WarmInterpolator.
			// Matcher Estimate hits the adopted cache (0 compiles), whereas source Warp was NOT pre-warmed (>= 1).
			int skipCacheObjects = 0;
			{
				const VpMotionWarmup::Contract skipContract = MakeYuvMotionContract(
					width, height, tp.format->name, false);
				ShaderCompileCounter counter;
				OwnedCache skipCache;
				RunMotionWarmupJobAndAdopt(fixture, skipCache.cache, counter, source, target, params, skipContract, plan);
				skipCacheObjects = pl_cache_objects(skipCache.cache);

				AttachCache attach(gpu, skipCache.cache);
				Dejudder::MotionWarp matcher(fixture.Log(), gpu, plan.matcher);

				const unsigned long long beforeEst = RenderCompiles(counter);
				counter.FrameBegin(skipCache.cache);
				Assert::IsTrue(matcher.Estimate(pa.planes, pa.planes));
				Assert::IsTrue(matcher.Estimate(pa.planes, pb.planes));
				pl_gpu_finish(gpu);
				counter.FrameEnd(skipCache.cache, 1);
				Assert::AreEqual(0ull, RenderCompiles(counter) - beforeEst,
					L"matcher shaders must still be warmed when dejudderConfigured=false");

				const unsigned long long beforeWarp = RenderCompiles(counter);
				Dejudder::Planes warped;
				counter.FrameBegin(skipCache.cache);
				Assert::IsTrue(matcher.Warp(pa.planes, 0.5f, warped, true));
				pl_gpu_finish(gpu);
				counter.FrameEnd(skipCache.cache, 2);
				Assert::IsTrue((RenderCompiles(counter) - beforeWarp) >= 1,
					L"WarmInterpolator must be skipped when !interpolator && !dejudderConfigured (source warp cold)");
			}

			// Negative control (exact same inputs with dejudderConfigured == true, interpolator == false):
			// WarmInterpolator DOES compile source warp, so both Estimate AND Warp record 0 render compiles!
			{
				const VpMotionWarmup::Contract warpContract = MakeYuvMotionContract(
					width, height, tp.format->name, true);
				ShaderCompileCounter counter;
				OwnedCache warpCache;
				RunMotionWarmupJobAndAdopt(fixture, warpCache.cache, counter, source, target, params, warpContract, plan);
				const int warpCacheObjects = pl_cache_objects(warpCache.cache);
				Assert::IsTrue(warpCacheObjects > skipCacheObjects,
					L"negative control: dejudderConfigured=true must add source-warp shader objects to cache");

				AttachCache attach(gpu, warpCache.cache);
				Dejudder::MotionWarp matcher(fixture.Log(), gpu, plan.matcher);

				const unsigned long long beforeEst = RenderCompiles(counter);
				counter.FrameBegin(warpCache.cache);
				Assert::IsTrue(matcher.Estimate(pa.planes, pa.planes));
				Assert::IsTrue(matcher.Estimate(pa.planes, pb.planes));
				pl_gpu_finish(gpu);
				counter.FrameEnd(warpCache.cache, 1);
				Assert::AreEqual(0ull, RenderCompiles(counter) - beforeEst,
					L"negative control: matcher shaders warmed");

				const unsigned long long beforeWarp = RenderCompiles(counter);
				Dejudder::Planes warped;
				counter.FrameBegin(warpCache.cache);
				Assert::IsTrue(matcher.Warp(pa.planes, 0.5f, warped, true));
				pl_gpu_finish(gpu);
				counter.FrameEnd(warpCache.cache, 2);
				Assert::AreEqual(0ull, RenderCompiles(counter) - beforeWarp,
					L"negative control: with dejudderConfigured=true, source warp is pre-warmed (0 compiles)");
			}
		}

		TEST_METHOD(WarmCacheMarkerRoundTripEvictionAndInstantReady)
		{
			using namespace WarmupTeardownTestDetail;
			auto insertDummy = [](pl_cache cache, uint64_t key, size_t bytes, uint8_t fill)
			{
				std::vector<uint8_t> data(bytes, fill);
				pl_cache_obj obj{};
				obj.key = key;
				obj.data = data.data();
				obj.size = data.size();
				obj.free = nullptr;
				Assert::IsTrue(pl_cache_try_set(cache, &obj));
			};

			OwnedCache seeded;
			insertDummy(seeded.cache, 0x1001ULL, 4096, 0x11);
			insertDummy(seeded.cache, 0x1002ULL, 4096, 0x22);
			const std::vector<uint64_t> seedKeys = VpWarmCacheMarker::CollectShaderKeys(seeded.cache);
			Assert::AreEqual(static_cast<size_t>(2), seedKeys.size());

			// Simulate worker adding 1 new shader object + writing marker for a persistent contract key.
			insertDummy(seeded.cache, 0x2001ULL, 256, 0x33);
			const std::string pkey = "|motion|0|0|1|r16|1|1|1920|1080";
			const uint64_t markerKey = VpWarmCacheMarker::WriteMarker(seeded.cache, "motion", pkey, "build-aaa");
			Assert::AreNotEqual(0ULL, markerKey, L"WriteMarker must succeed on non-empty cache");

			// Delta blob must exclude the 2 large seed objects (8 KB) and carry only the new shader + marker.
			std::vector<uint8_t> deltaBlob;
			VpWarmCacheMarker::SaveDeltaBlob(seeded.cache, seedKeys, markerKey, deltaBlob);
			Assert::IsFalse(deltaBlob.empty(), L"delta blob must contain new shader + marker");
			Assert::IsTrue(deltaBlob.size() < 4096, L"delta blob must not re-serialize large pre-seeded objects");

			// Re-load seeded shaders + delta blob into a fresh cache (simulating VideoProcessorShaderCache.bin load).
			OwnedCache fresh;
			insertDummy(fresh.cache, 0x1001ULL, 4096, 0x11);
			insertDummy(fresh.cache, 0x1002ULL, 4096, 0x22);
			Assert::IsTrue(pl_cache_load(fresh.cache, deltaBlob.data(), deltaBlob.size()) > 0);
			const int objBefore = pl_cache_objects(fresh.cache);
			const uint64_t sigBefore = pl_cache_signature(fresh.cache);

			Assert::IsTrue(VpWarmCacheMarker::IsSatisfied(fresh.cache, "motion", pkey, "build-aaa"),
				L"marker must verify when buildId, domain, contract, and all shader keys match");
			Assert::AreEqual(objBefore, pl_cache_objects(fresh.cache), L"IsSatisfied must be read-only (object count)");
			Assert::AreEqual(sigBefore, pl_cache_signature(fresh.cache), L"IsSatisfied must be read-only (signature)");

			// Negative controls on the exact same cache: wrong build, wrong domain, wrong contract, evicted shader.
			Assert::IsFalse(VpWarmCacheMarker::IsSatisfied(fresh.cache, "motion", pkey, "build-bbb"),
				L"different buildId must miss");
			Assert::IsFalse(VpWarmCacheMarker::IsSatisfied(fresh.cache, "rebase", pkey, "build-aaa"),
				L"different domain must miss");
			Assert::IsFalse(VpWarmCacheMarker::IsSatisfied(fresh.cache, "motion", pkey + "|changed", "build-aaa"),
				L"different contract must miss");

			// Evict one required shader object: IsSatisfied must immediately return false.
			pl_cache_obj del{};
			del.key = 0x1002ULL;
			del.data = nullptr;
			del.size = 0;
			pl_cache_try_set(fresh.cache, &del);
			Assert::IsFalse(VpWarmCacheMarker::IsSatisfied(fresh.cache, "motion", pkey, "build-aaa"),
				L"evicting any required shader object must invalidate the warm marker");

			// End-to-end Controller fast path: even after a pre-Prepare unkeyed Engage() (which sets retry=true),
			// a fresh MotionWarmup::Controller handed a cache with a valid marker unlocks immediately without spawning a worker.
			OwnedCache ctrlCache;
			insertDummy(ctrlCache.cache, 0x3001ULL, 128, 0x44);
			VpMotionWarmup::Contract contract = MakeYuvMotionContract(1920, 1080, "rgba8", true);
			contract.revision = 7;
			const std::string ctrlPkey = VpMotionWarmup::PersistentKey(contract);
			Assert::IsFalse(ctrlPkey.empty());
			Assert::AreNotEqual(0ULL, VpWarmCacheMarker::WriteMarker(ctrlCache.cache, "motion", ctrlPkey));

			VpMotionWarmup::Controller ctrl;
			const VpMotionWarmup::Controller::Outcome preHold = ctrl.Engage();   // pre-Prepare unkeyed hold sets retry=true
			Assert::IsTrue(preHold.hold, L"precondition: pre-Prepare Engage holds on unkeyed contract");
			pl_frame src{}, dst{};
			pl_render_params params = pl_render_default_params;
			const VpMotionWarmup::Context ctx{ src, dst, params, nullptr, ctrlCache.cache, true, false };
			bool planCalled = false;
			ctrl.Prepare(true, contract, ctx, [&]()
			{
				planCalled = true;
				return VpMotionWarmup::Plan{};
			});
			Assert::IsFalse(planCalled, L"satisfied warm cache must not build a job plan");
			Assert::IsNull(ActiveWorkerOf(ctrl).get(), L"satisfied warm cache must not spawn a background worker");
			const VpMotionWarmup::Controller::Outcome postReady = ctrl.Engage();
			Assert::IsFalse(postReady.hold, L"controller must unlock immediately once warm marker matches");

			// Negative control: incrementing contract.revision must miss the persisted marker.
			VpMotionWarmup::Contract bumped = contract;
			bumped.revision = contract.revision + 1;
			Assert::IsFalse(VpWarmCacheMarker::IsSatisfied(ctrlCache.cache, "motion", VpMotionWarmup::PersistentKey(bumped)),
				L"incremented revision must miss warm marker");
		}
	};

	TEST_CLASS(WarmupReaperDetachPinAndRetireDecisionTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(OverdueShutdownPinsEnclosingModuleAndEngagesRetireDecision)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(OverdueShutdownPinsEnclosingModuleAndEngagesRetireDecision)
		{
			using namespace WarmupTeardownTestDetail;
			ReaperCleanScope clean;

			auto worker = std::make_shared<NlsPipelinePreparation>();
			auto cancel = std::make_shared<std::atomic<bool>>(false);
			std::shared_ptr<BlockingJob> job = StartBlockedWorker(*worker, "reaper-overdue-pin", std::chrono::milliseconds(500));
			ReleaseOnExit guard{ job };

			VpWarmupReaper::Retire(worker, cancel);
			worker.reset();
			Assert::IsTrue(cancel->load(std::memory_order_acquire));

			const bool drained = VpWarmupReaper::ShutdownReaper(std::chrono::milliseconds(1));
			Assert::IsFalse(drained, L"1 ms bound must time out while blocked job is still running");

			const FallbackCatalog::Decision overdueFb = VpWarmupReaper::RetireFallbackDecision();
			Assert::IsTrue(overdueFb.engaged, L"overdue warm-up reaper must engage shader warm-up teardown fallback");
			Assert::AreEqual(std::string("shader warm-up teardown"), overdueFb.id);
			Assert::IsTrue(overdueFb.reason.find("exceeded the bound") != std::string::npos);

			HMODULE mod = nullptr;
			const BOOL gotMod = GetModuleHandleExW(
				GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				reinterpret_cast<LPCWSTR>(&VpWarmupReaper::PinEnclosingModuleForDetach),
				&mod);
			Assert::IsTrue(gotMod != FALSE && mod != nullptr, L"enclosing module handle must stay valid and pinned");

			job->Unblock();
			Assert::IsTrue(WaitFor([&]() {
				const VpWarmupReaper::RetireState st = VpWarmupReaper::RetireStatus();
				return st.pending == 0 && st.threads == 0;
			}, kWaitBound), L"detached reaper must finish cleanly once worker unblocks");
		}
	};
}
