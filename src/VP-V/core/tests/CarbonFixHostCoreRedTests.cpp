// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Carbon-Fix Team A independent adversarial Red-Team tests (Rule 8):
//  1. ExtensionHub::OnLifecycle(GpuReleased / Shutdown) staged teardown ordering
//     (dependent fill modules -> "skeleton" -> "input.capture" -> "compute_once"; GpuCreated negative control).
//  2. ShaderCompileCounter: !rendered Frame 1 (latchFirst = false), leaked-window FrameResult + sequence +
//     no premature latch, and Disarm() preserving monotonic render/worker totals without gap attribution.
//  3. ContrastRecoveryWarmup: NeedsToneAdaptation SDR guard, !dynamic_constants positive-to-positive hold,
//     beta film_strength triggers + [0, 2] clamping, Submit failure preserving prior cancel token, and
//     beta mastering_clip two-pass GPU warm-up (0 Frame 2 render compiles vs >= 1 unprotected negative control).
//  4. SkeletonMemo::NoteAcquireFill canonical VariantKey hash covering stage, crop, and (param0, param1).
//  5. InvalidChoice::SessionGeneration() monotonic tracking of actual SessionText() changes and ResetSessionForTests().
#include "pch.h"
#ifdef small
#undef small
#endif
#include "CppUnitTest.h"

#include <VP-V/core/ComputeOnce.h>
#include <VP-V/core/ShaderCompileCounter.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/core/WarmupWorkerReaper.h>
#include <VP-V/core/hub/ExtensionHub.h>
#include <VP-V/core/lib/InvalidChoiceNotice.h>
#include <VP-V/host/RendererExtension.h>
#include <VP-V/modules/colour/display_mapping/ContrastRecoveryWarmup.h>
#include <VP-V/modules/colour/display_mapping/ContrastRecoveryWarmupJob.h>
#include <VP-V/tests/VpLutGpuTestSupport.h>
#include <VP-V/tests/support/HardwarePrerequisites.h>

#include <libplacebo/cache.h>
#include <libplacebo/colorspace.h>
#include <libplacebo/filters.h>
#include <libplacebo/gamut_mapping.h>
#include <libplacebo/renderer.h>
#include <libplacebo/shaders/colorspace.h>
#include <libplacebo/tone_mapping.h>

#include <dxgi.h>
#include <wrl/client.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace CarbonFixHostCoreRedDetail
	{
		namespace RE = RendererExtension;
		namespace Hub = Vpv::Hub;

		constexpr std::chrono::milliseconds kWaitBound{ 5000 };

		// Standard C++14 explicit-instantiation private-member access for white-box CPU controller tests.
		template <class Tag, typename Tag::type Member>
		struct ExposeMember
		{
			friend typename Tag::type CfMemberOf(Tag)
			{
				return Member;
			}
		};

		struct CfActiveWorkerTag
		{
			using type = std::shared_ptr<NlsPipelinePreparation> VpContrastRecoveryWarmup::Controller::*;
			friend type CfMemberOf(CfActiveWorkerTag);
		};

		struct CfActiveCancelTag
		{
			using type = std::shared_ptr<std::atomic<bool>> VpContrastRecoveryWarmup::Controller::*;
			friend type CfMemberOf(CfActiveCancelTag);
		};

		struct CfPublishedTag
		{
			using type = std::shared_ptr<VpContrastRecoveryWarmup::Published> VpContrastRecoveryWarmup::Controller::*;
			friend type CfMemberOf(CfPublishedTag);
		};

		template struct ExposeMember<CfActiveWorkerTag, &VpContrastRecoveryWarmup::Controller::activeWorker>;
		template struct ExposeMember<CfActiveCancelTag, &VpContrastRecoveryWarmup::Controller::activeCancel>;
		template struct ExposeMember<CfPublishedTag, &VpContrastRecoveryWarmup::Controller::published>;

		inline std::shared_ptr<NlsPipelinePreparation>& CfActiveWorkerOf(VpContrastRecoveryWarmup::Controller& c)
		{
			return c.*CfMemberOf(CfActiveWorkerTag{});
		}

		inline std::shared_ptr<std::atomic<bool>>& CfActiveCancelOf(VpContrastRecoveryWarmup::Controller& c)
		{
			return c.*CfMemberOf(CfActiveCancelTag{});
		}

		inline std::shared_ptr<VpContrastRecoveryWarmup::Published>& CfPublishedOf(
			VpContrastRecoveryWarmup::Controller& c)
		{
			return c.*CfMemberOf(CfPublishedTag{});
		}

		struct HubLifecycleScope
		{
			HubLifecycleScope()
			{
				RE::ResetForTesting();
				Hub::ExtensionHub::Instance().ResetModulesForTesting();
			}

			~HubLifecycleScope()
			{
				RE::ResetForTesting();
				Hub::ExtensionHub::Instance().ResetModulesForTesting();
			}

			HubLifecycleScope(const HubLifecycleScope&) = delete;
			HubLifecycleScope& operator=(const HubLifecycleScope&) = delete;
		};

		struct ComputeOnceScope
		{
			bool prevEnabled = false;

			ComputeOnceScope()
			{
				prevEnabled = ComputeOnce::Enabled();
				ComputeOnce::Global().Reset();
				ComputeOnce::SetEnabled(true);
			}

			~ComputeOnceScope()
			{
				ComputeOnce::Global().Reset();
				ComputeOnce::SetEnabled(prevEnabled);
			}

			ComputeOnceScope(const ComputeOnceScope&) = delete;
			ComputeOnceScope& operator=(const ComputeOnceScope&) = delete;
		};

		struct InvalidChoiceScope
		{
			InvalidChoiceScope()
			{
				InvalidChoice::ResetSessionForTests();
			}

			~InvalidChoiceScope()
			{
				InvalidChoice::ResetSessionForTests();
			}

			InvalidChoiceScope(const InvalidChoiceScope&) = delete;
			InvalidChoiceScope& operator=(const InvalidChoiceScope&) = delete;
		};

		struct CfReaperDrainGuard
		{
			~CfReaperDrainGuard()
			{
				VpWarmupReaper::ShutdownReaper(kWaitBound);
			}
		};

		class LifecycleOrderProbeModule : public Hub::ISkeletonModule
		{
		public:
			LifecycleOrderProbeModule(const char* name, std::vector<std::string>& order, bool throwOnTeardown = false)
				: name_(name), order_(order), throwOnTeardown_(throwOnTeardown)
			{
			}

			const char* Name() const override
			{
				return name_.c_str();
			}

			void OnLifecycle(RE::LifecycleFacts& f) override
			{
				order_.push_back(name_);
				if (throwOnTeardown_
					&& (f.kind == RE::Lifecycle::GpuReleased || f.kind == RE::Lifecycle::Shutdown))
				{
					throw std::runtime_error("simulated teardown fault");
				}
			}

		private:
			std::string name_;
			std::vector<std::string>& order_;
			bool throwOnTeardown_ = false;
		};

		struct CfOwnedCache
		{
			pl_cache cache = nullptr;

			CfOwnedCache()
			{
				pl_cache_params params{};
				cache = pl_cache_create(&params);
			}

			~CfOwnedCache()
			{
				pl_cache_destroy(&cache);
			}

			CfOwnedCache(const CfOwnedCache&) = delete;
			CfOwnedCache& operator=(const CfOwnedCache&) = delete;
		};

		struct CfOwnedRenderer
		{
			pl_renderer renderer = nullptr;

			CfOwnedRenderer(pl_log log, pl_gpu gpu)
			{
				renderer = pl_renderer_create(log, gpu);
			}

			~CfOwnedRenderer()
			{
				pl_renderer_destroy(&renderer);
			}

			CfOwnedRenderer(const CfOwnedRenderer&) = delete;
			CfOwnedRenderer& operator=(const CfOwnedRenderer&) = delete;
		};

		struct CfAttachCache
		{
			pl_gpu gpu = nullptr;

			CfAttachCache(pl_gpu g, pl_cache c) : gpu(g)
			{
				pl_gpu_set_cache(gpu, c);
			}

			~CfAttachCache()
			{
				pl_gpu_set_cache(gpu, nullptr);
			}

			CfAttachCache(const CfAttachCache&) = delete;
			CfAttachCache& operator=(const CfAttachCache&) = delete;
		};

		inline void InsertCacheObject(pl_cache cache, uint64_t key, size_t size = 48)
		{
			std::vector<unsigned char> payload(size, static_cast<unsigned char>(key & 0xFFu));
			pl_cache_obj obj{};
			obj.key = key;
			obj.data = payload.data();
			obj.size = size;
			pl_cache_set(cache, &obj);
		}

		inline std::vector<uint8_t> BuildSerializedCacheBlob(uint64_t key)
		{
			CfOwnedCache priv;
			InsertCacheObject(priv.cache, key, 64);
			std::vector<uint8_t> blob(pl_cache_save(priv.cache, nullptr, 0), 0);
			if (!blob.empty())
			{
				const size_t written = pl_cache_save(priv.cache, blob.data(), blob.size());
				blob.resize(written);
			}
			return blob;
		}

		template <class Pred>
		inline bool CfWaitFor(Pred done, std::chrono::milliseconds bound)
		{
			const auto deadline = std::chrono::steady_clock::now() + bound;
			while (!done() && std::chrono::steady_clock::now() < deadline)
			{
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
			return done();
		}

		inline bool CfSubmitBounded(NlsPipelinePreparation& worker, const std::string& key, std::function<bool()> fn)
		{
			return CfWaitFor([&]() {
				return worker.Submit(key, fn);
			}, kWaitBound);
		}

		struct CfBlockedJobState
		{
			std::mutex mu;
			std::condition_variable cv;
			bool released = false;
			std::atomic<bool> started{ false };
			std::atomic<bool> finished{ false };

			void UnblockJob()
			{
				{
					std::lock_guard<std::mutex> lk(mu);
					released = true;
				}
				cv.notify_all();
			}
		};

		struct CfReleaseJobGuard
		{
			std::shared_ptr<CfBlockedJobState> state;

			~CfReleaseJobGuard()
			{
				if (state)
				{
					state->UnblockJob();
				}
			}
		};

		// Pure-CPU stack frame rig for VpContrastRecoveryWarmup::NeedsToneAdaptation & Controller::Evaluate tests.
		struct CfSyntheticFrameRig
		{
			pl_fmt_t lumaFmt{};
			pl_fmt_t chromaFmt{};
			pl_fmt_t targetFmt{};
			pl_tex_t lumaTex{};
			pl_tex_t chromaTex{};
			pl_tex_t targetTex{};
			pl_frame source{};
			pl_frame target{};
			pl_color_map_params colorMap{};
			pl_render_params params{};

			CfSyntheticFrameRig(const CfSyntheticFrameRig&) = delete;
			CfSyntheticFrameRig& operator=(const CfSyntheticFrameRig&) = delete;

			CfSyntheticFrameRig()
			{
				lumaFmt.name = "r16";
				lumaFmt.type = PL_FMT_UNORM;
				lumaFmt.num_components = 1;
				chromaFmt.name = "rg16";
				chromaFmt.type = PL_FMT_UNORM;
				chromaFmt.num_components = 2;
				targetFmt.name = "rgb10a2";
				targetFmt.type = PL_FMT_UNORM;
				targetFmt.num_components = 4;

				lumaTex.params.w = 1920;
				lumaTex.params.h = 1080;
				lumaTex.params.format = &lumaFmt;
				chromaTex.params.w = 960;
				chromaTex.params.h = 1080;
				chromaTex.params.format = &chromaFmt;
				targetTex.params.w = 1280;
				targetTex.params.h = 720;
				targetTex.params.format = &targetFmt;

				source.num_planes = 2;
				source.planes[0].texture = &lumaTex;
				source.planes[0].components = 1;
				source.planes[0].component_mapping[0] = PL_CHANNEL_Y;
				source.planes[1].texture = &chromaTex;
				source.planes[1].components = 2;
				source.planes[1].component_mapping[0] = PL_CHANNEL_CB;
				source.planes[1].component_mapping[1] = PL_CHANNEL_CR;
				source.repr.sys = PL_COLOR_SYSTEM_BT_2020_NC;
				source.repr.levels = PL_COLOR_LEVELS_LIMITED;
				source.repr.bits.sample_depth = 16;
				source.repr.bits.color_depth = 10;
				source.repr.bits.bit_shift = 6;
				source.color.primaries = PL_COLOR_PRIM_BT_2020;
				source.color.transfer = PL_COLOR_TRC_PQ;
				source.color.hdr.min_luma = 0.005f;
				source.color.hdr.max_luma = 1000.0f;

				target.num_planes = 1;
				target.planes[0].texture = &targetTex;
				target.planes[0].components = 3;
				target.planes[0].component_mapping[0] = 0;
				target.planes[0].component_mapping[1] = 1;
				target.planes[0].component_mapping[2] = 2;
				target.repr.sys = PL_COLOR_SYSTEM_RGB;
				target.repr.levels = PL_COLOR_LEVELS_LIMITED;
				target.repr.bits.sample_depth = 10;
				target.repr.bits.color_depth = 10;
				target.color.primaries = PL_COLOR_PRIM_BT_709;
				target.color.transfer = PL_COLOR_TRC_BT_1886;
				target.color.hdr.min_luma = 0.0f;
				target.color.hdr.max_luma = 100.0f;

				colorMap = pl_color_map_default_params;
				colorMap.tone_mapping_function = &pl_tone_map_bt2446a;
				colorMap.gamut_mapping = &pl_gamut_map_perceptual;
				colorMap.contrast_recovery = 0.3f;

				params = pl_render_default_params;
				params.color_map_params = &colorMap;
				params.upscaler = &pl_filter_ewa_lanczossharp;
				params.downscaler = &pl_filter_hermite;
				params.dither_params = nullptr;
				params.error_diffusion = nullptr;
				params.peak_detect_params = nullptr;
				params.dynamic_constants = true;
			}
		};

		// RAII GPU HDR10 PQ -> SDR surface for mastering_clip two-pass warm-up verification.
		struct HdrPeakDownscaleSurface
		{
			pl_gpu gpu = nullptr;
			pl_tex luma = nullptr;
			pl_tex chroma = nullptr;
			pl_tex targetTex = nullptr;
			pl_frame source{};
			pl_frame target{};

			HdrPeakDownscaleSurface() = default;
			HdrPeakDownscaleSurface(const HdrPeakDownscaleSurface&) = delete;
			HdrPeakDownscaleSurface& operator=(const HdrPeakDownscaleSurface&) = delete;

			bool Create(pl_gpu g)
			{
				gpu = g;
				const auto sampleCaps = static_cast<enum pl_fmt_caps>(
					PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR);
				const pl_fmt r16 = pl_find_fmt(gpu, PL_FMT_UNORM, 1, 16, 16, sampleCaps);
				const pl_fmt rg16 = pl_find_fmt(gpu, PL_FMT_UNORM, 2, 16, 16, sampleCaps);
				const auto targetCaps = static_cast<enum pl_fmt_caps>(
					PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE | PL_FMT_CAP_BLITTABLE);
				const pl_fmt rgba8 = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 8, 8, targetCaps);
				if (!r16 || !rg16 || !rgba8)
				{
					return false;
				}

				const int srcW = 256;
				const int srcH = 144;
				const int dstW = 128;
				const int dstH = 72;
				std::vector<uint16_t> lumaData(static_cast<size_t>(srcW) * srcH);
				for (int y = 0; y < srcH; ++y)
				{
					for (int x = 0; x < srcW; ++x)
					{
						const int code = ((x / 8 + y / 8) % 2 == 0) ? 720 : 280;
						lumaData[static_cast<size_t>(y) * srcW + x] = static_cast<uint16_t>(code << 6);
					}
				}
				std::vector<uint16_t> chromaData(
					static_cast<size_t>(srcW / 2) * srcH * 2,
					static_cast<uint16_t>(512 << 6));

				pl_tex_params lp{};
				lp.w = srcW;
				lp.h = srcH;
				lp.format = r16;
				lp.sampleable = true;
				lp.initial_data = lumaData.data();
				luma = pl_tex_create(gpu, &lp);

				pl_tex_params cp{};
				cp.w = srcW / 2;
				cp.h = srcH;
				cp.format = rg16;
				cp.sampleable = true;
				cp.initial_data = chromaData.data();
				chroma = pl_tex_create(gpu, &cp);

				pl_tex_params tp{};
				tp.w = dstW;
				tp.h = dstH;
				tp.format = rgba8;
				tp.renderable = true;
				tp.host_readable = true;
				tp.blit_dst = true;
				targetTex = pl_tex_create(gpu, &tp);

				if (!luma || !chroma || !targetTex)
				{
					return false;
				}

				source.num_planes = 2;
				source.planes[0].texture = luma;
				source.planes[0].components = 1;
				source.planes[0].component_mapping[0] = PL_CHANNEL_Y;
				source.planes[1].texture = chroma;
				source.planes[1].components = 2;
				source.planes[1].component_mapping[0] = PL_CHANNEL_CB;
				source.planes[1].component_mapping[1] = PL_CHANNEL_CR;
				source.repr.sys = PL_COLOR_SYSTEM_BT_2020_NC;
				source.repr.levels = PL_COLOR_LEVELS_LIMITED;
				source.repr.bits.sample_depth = 16;
				source.repr.bits.color_depth = 10;
				source.repr.bits.bit_shift = 6;
				source.color.primaries = PL_COLOR_PRIM_BT_2020;
				source.color.transfer = PL_COLOR_TRC_PQ;
				source.color.hdr.min_luma = 0.005f;
				source.color.hdr.max_luma = 1000.0f;
				pl_frame_set_chroma_location(&source, PL_CHROMA_LEFT);

				target.num_planes = 1;
				target.planes[0].texture = targetTex;
				target.planes[0].components = 3;
				target.planes[0].component_mapping[0] = 0;
				target.planes[0].component_mapping[1] = 1;
				target.planes[0].component_mapping[2] = 2;
				target.repr.sys = PL_COLOR_SYSTEM_RGB;
				target.repr.levels = PL_COLOR_LEVELS_LIMITED;
				target.repr.bits.sample_depth = 8;
				target.repr.bits.color_depth = 8;
				target.color.primaries = PL_COLOR_PRIM_BT_709;
				target.color.transfer = PL_COLOR_TRC_BT_1886;
				target.color.hdr.min_luma = 0.0f;
				target.color.hdr.max_luma = 100.0f;
				return true;
			}

			~HdrPeakDownscaleSurface()
			{
				if (gpu)
				{
					pl_tex_destroy(gpu, &luma);
					pl_tex_destroy(gpu, &chroma);
					pl_tex_destroy(gpu, &targetTex);
				}
			}
		};

		inline unsigned long long CfRenderFrameCounted(pl_gpu gpu, pl_renderer renderer, pl_cache cache,
			ShaderCompileCounter& counter, const pl_frame& source, const pl_frame& target,
			const pl_render_params& params, uint64_t seq)
		{
			pl_frame dst = target;
			const unsigned long long before = static_cast<unsigned long long>(counter.Snapshot().renderCompiles);
			counter.FrameBegin(cache, nullptr, seq);
			const bool ok = pl_render_image(renderer, &source, &dst, &params);
			pl_gpu_finish(gpu);
			counter.FrameEnd(cache, seq, true);
			Assert::IsTrue(ok, L"pl_render_image must succeed during mastering_clip warm-up test");
			const unsigned long long after = static_cast<unsigned long long>(counter.Snapshot().renderCompiles);
			return after - before;
		}
	}

	TEST_CLASS(CarbonFixHostCoreCpuRedTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(ExtensionHubStagedTeardownOrderingOnReleaseAndShutdown)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ExtensionHubStagedTeardownOrderingOnReleaseAndShutdown)
		{
			using namespace CarbonFixHostCoreRedDetail;
			HubLifecycleScope scope;
			Hub::ExtensionHub& hub = Hub::ExtensionHub::Instance();
			int host = 0;

			std::vector<std::string> order;
			// Register in HubBootstrap order: "skeleton" first, then "input.capture", "compute_once",
			// followed by dependent fill modules ("owner.p12_crop", "owner.face_mask").
			hub.AddModule(std::unique_ptr<Hub::ISkeletonModule>(
				new LifecycleOrderProbeModule("skeleton", order)));
			hub.AddModule(std::unique_ptr<Hub::ISkeletonModule>(
				new LifecycleOrderProbeModule("input.capture", order)));
			hub.AddModule(std::unique_ptr<Hub::ISkeletonModule>(
				new LifecycleOrderProbeModule("compute_once", order)));
			hub.AddModule(std::unique_ptr<Hub::ISkeletonModule>(
				new LifecycleOrderProbeModule("owner.p12_crop", order)));
			hub.AddModule(std::unique_ptr<Hub::ISkeletonModule>(
				new LifecycleOrderProbeModule("owner.face_mask", order)));

			// Negative control (GpuCreated): preserves registration order ("skeleton" runs FIRST).
			{
				order.clear();
				RE::LifecycleFacts created{};
				created.kind = RE::Lifecycle::GpuCreated;
				created.host = &host;
				hub.OnLifecycle(created);

				const std::vector<std::string> expectedCreated = {
					"skeleton", "input.capture", "compute_once", "owner.p12_crop", "owner.face_mask"
				};
				Assert::IsTrue(expectedCreated == order,
					L"negative control: GpuCreated must preserve registration order with skeleton first");
				Assert::IsTrue(hub.HasHost(&host),
					L"precondition: GpuCreated must register host in hub");
			}

			// Protected leg 1 (GpuReleased): dependent modules run FIRST, then skeleton -> input.capture -> compute_once.
			{
				order.clear();
				RE::LifecycleFacts released{};
				released.kind = RE::Lifecycle::GpuReleased;
				released.host = &host;
				hub.OnLifecycle(released);

				const std::vector<std::string> expectedTeardown = {
					"owner.p12_crop", "owner.face_mask", "skeleton", "input.capture", "compute_once"
				};
				Assert::IsTrue(expectedTeardown == order,
					L"GpuReleased must run dependent modules first, then skeleton, input.capture, compute_once");
				Assert::IsFalse(hub.HasHost(&host),
					L"GpuReleased must forget host after module teardown");
			}

			// Protected leg 2 (Shutdown with a throwing dependent module): containment preserves staged teardown order.
			{
				hub.ResetModulesForTesting();
				order.clear();
				hub.AddModule(std::unique_ptr<Hub::ISkeletonModule>(
					new LifecycleOrderProbeModule("skeleton", order)));
				hub.AddModule(std::unique_ptr<Hub::ISkeletonModule>(
					new LifecycleOrderProbeModule("input.capture", order)));
				hub.AddModule(std::unique_ptr<Hub::ISkeletonModule>(
					new LifecycleOrderProbeModule("compute_once", order)));
				hub.AddModule(std::unique_ptr<Hub::ISkeletonModule>(
					new LifecycleOrderProbeModule("owner.p12_crop", order, true)));
				hub.AddModule(std::unique_ptr<Hub::ISkeletonModule>(
					new LifecycleOrderProbeModule("owner.face_mask", order)));

				RE::LifecycleFacts created{};
				created.kind = RE::Lifecycle::GpuCreated;
				created.host = &host;
				hub.OnLifecycle(created);
				Assert::IsTrue(hub.HasHost(&host));

				order.clear();
				RE::LifecycleFacts shutdown{};
				shutdown.kind = RE::Lifecycle::Shutdown;
				shutdown.host = &host;
				hub.OnLifecycle(shutdown);

				const std::vector<std::string> expectedShutdown = {
					"owner.p12_crop", "owner.face_mask", "skeleton", "input.capture", "compute_once"
				};
				Assert::IsTrue(expectedShutdown == order,
					L"Shutdown must run dependent modules first (even on throw), then skeleton, input.capture, compute_once");
				Assert::IsFalse(hub.HasHost(&host),
					L"Shutdown must forget host after module teardown");
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(ShaderCompileCounterUnrenderedFrameOneDoesNotLatchFirstClosed)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ShaderCompileCounterUnrenderedFrameOneDoesNotLatchFirstClosed)
		{
			using namespace CarbonFixHostCoreRedDetail;

			// Protected leg: Frame 1 closes with latchFirst = false (!rendered).
			// Frame 2's compile must stay excluded from renderCompilesAfterFirstFrame, while Frame 3 IS counted.
			{
				CfOwnedCache cache;
				ShaderCompileCounter counter;

				counter.FrameBegin(cache.cache, nullptr, 1);
				InsertCacheObject(cache.cache, 0x1101ull);
				const ShaderCompileCounter::FrameResult r1 = counter.FrameEnd(cache.cache, 1, false);
				Assert::IsTrue(r1.grew, L"precondition: Frame 1 growth observed");
				Assert::AreEqual(1ull, static_cast<unsigned long long>(r1.sequence));
				Assert::AreEqual(0ull, static_cast<unsigned long long>(counter.Snapshot().renderCompilesAfterFirstFrame),
					L"Frame 1 growth is never after first frame");

				counter.FrameBegin(cache.cache, nullptr, 2);
				InsertCacheObject(cache.cache, 0x1102ull);
				const ShaderCompileCounter::FrameResult r2 = counter.FrameEnd(cache.cache, 2, true);
				Assert::IsTrue(r2.grew, L"precondition: Frame 2 growth observed");
				Assert::AreEqual(2ull, static_cast<unsigned long long>(r2.sequence));
				Assert::AreEqual(0ull, static_cast<unsigned long long>(counter.Snapshot().renderCompilesAfterFirstFrame),
					L"Frame 2 must stay excluded because !rendered Frame 1 did not latch firstClosed_");

				counter.FrameBegin(cache.cache, nullptr, 3);
				InsertCacheObject(cache.cache, 0x1103ull);
				const ShaderCompileCounter::FrameResult r3 = counter.FrameEnd(cache.cache, 3, true);
				Assert::IsTrue(r3.grew, L"precondition: Frame 3 growth observed");
				Assert::AreEqual(3ull, static_cast<unsigned long long>(r3.sequence));
				Assert::IsTrue(counter.Snapshot().renderCompilesAfterFirstFrame >= 1,
					L"Frame 3 must be counted after rendered Frame 2 latched firstClosed_");
				Assert::IsTrue(counter.Snapshot().renderCompiles >= 3);
			}

			// Negative control (exact same inserts with latchFirst = true on Frame 1):
			// Frame 1 latches firstClosed_, so Frame 2 IS counted in renderCompilesAfterFirstFrame.
			{
				CfOwnedCache cache;
				ShaderCompileCounter counter;

				counter.FrameBegin(cache.cache, nullptr, 1);
				InsertCacheObject(cache.cache, 0x1101ull);
				counter.FrameEnd(cache.cache, 1, true);
				Assert::AreEqual(0ull, static_cast<unsigned long long>(counter.Snapshot().renderCompilesAfterFirstFrame));

				counter.FrameBegin(cache.cache, nullptr, 2);
				InsertCacheObject(cache.cache, 0x1102ull);
				counter.FrameEnd(cache.cache, 2, true);
				Assert::IsTrue(counter.Snapshot().renderCompilesAfterFirstFrame >= 1,
					L"negative control: FrameEnd(cache, 1, true) latches firstClosed_ so Frame 2 IS counted");
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(ShaderCompileCounterLeakedWindowReportsResultSequenceAndNoEarlyLatch)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ShaderCompileCounterLeakedWindowReportsResultSequenceAndNoEarlyLatch)
		{
			using namespace CarbonFixHostCoreRedDetail;

			// Protected leg A: leaked Frame 1 populates leakedClosed with seq 1 and does NOT latch firstClosed_.
			{
				CfOwnedCache cache;
				ShaderCompileCounter counter;

				counter.FrameBegin(cache.cache, nullptr, 1);
				InsertCacheObject(cache.cache, 0x2101ull);
				counter.Mark(cache.cache, "leaked_f1_stage");

				ShaderCompileCounter::FrameResult leaked1;
				const ShaderCompileCounter::FrameResult gap2 = counter.FrameBegin(cache.cache, &leaked1, 2);
				Assert::IsTrue(leaked1.grew, L"leaked Frame 1 must report grew == true");
				Assert::IsTrue(leaked1.added >= 1);
				Assert::AreEqual(1ull, static_cast<unsigned long long>(leaked1.sequence),
					L"leaked Frame 1 must report sequence == 1");
				Assert::IsFalse(leaked1.stages.empty(), L"leaked Frame 1 must preserve stage attribution");
				Assert::AreEqual(std::string("leaked_f1_stage"), leaked1.stages[0].stage);
				Assert::IsTrue(leaked1.logLine, L"leaked Frame 1 must request logLine");
				Assert::IsFalse(gap2.grew, L"leaked window growth must not be double-counted as gap");

				InsertCacheObject(cache.cache, 0x2102ull);
				counter.FrameEnd(cache.cache, 2, true);
				Assert::AreEqual(0ull, static_cast<unsigned long long>(counter.Snapshot().renderCompilesAfterFirstFrame),
					L"leaked Frame 1 must NOT latch firstClosed_, so Frame 2 stays excluded");

				counter.FrameBegin(cache.cache, nullptr, 3);
				InsertCacheObject(cache.cache, 0x2103ull);
				counter.FrameEnd(cache.cache, 3, true);
				Assert::IsTrue(counter.Snapshot().renderCompilesAfterFirstFrame >= 1,
					L"Frame 3 must count after normal Frame 2 closed and latched firstClosed_");
			}

			// Protected leg B: leaked Frame 9 -> FrameBegin(cache, &leaked9, 10) reports seq 9, stages, and logLine.
			{
				CfOwnedCache cache;
				ShaderCompileCounter counter;

				counter.FrameBegin(cache.cache, nullptr, 1);
				counter.FrameEnd(cache.cache, 1, true);

				counter.FrameBegin(cache.cache, nullptr, 9);
				InsertCacheObject(cache.cache, 0x2109ull);
				counter.Mark(cache.cache, "leaked_f9_stage");

				ShaderCompileCounter::FrameResult leaked9;
				const ShaderCompileCounter::FrameResult gap10 = counter.FrameBegin(cache.cache, &leaked9, 10);
				Assert::IsTrue(leaked9.grew, L"leaked Frame 9 must report grew == true");
				Assert::IsTrue(leaked9.added >= 1);
				Assert::AreEqual(9ull, static_cast<unsigned long long>(leaked9.sequence),
					L"leaked Frame 9 must report sequence == 9");
				Assert::IsFalse(leaked9.stages.empty(), L"leaked Frame 9 must report non-empty stages");
				Assert::AreEqual(std::string("leaked_f9_stage"), leaked9.stages[0].stage);
				Assert::IsTrue(leaked9.logLine, L"leaked Frame 9 must set logLine == true");
				Assert::IsFalse(gap10.grew, L"leaked Frame 9 must not spill into gap10");
			}

			// Negative control (same Frame 9 properly closed via FrameEnd before Frame 10):
			// leakedClosed must remain empty/default (grew == false, sequence == 0, stages empty, logLine == false).
			{
				CfOwnedCache cache;
				ShaderCompileCounter counter;

				counter.FrameBegin(cache.cache, nullptr, 9);
				InsertCacheObject(cache.cache, 0x2209ull);
				counter.Mark(cache.cache, "closed_f9_stage");
				const ShaderCompileCounter::FrameResult closed9 = counter.FrameEnd(cache.cache, 9, true);
				Assert::IsTrue(closed9.grew);
				Assert::AreEqual(9ull, static_cast<unsigned long long>(closed9.sequence));

				ShaderCompileCounter::FrameResult leakedClean;
				leakedClean.grew = true;
				leakedClean.sequence = 999;
				leakedClean.logLine = true;
				counter.FrameBegin(cache.cache, &leakedClean, 10);
				Assert::IsFalse(leakedClean.grew, L"negative control: properly closed Frame 9 leaves leakedClosed.grew false");
				Assert::AreEqual(0ull, static_cast<unsigned long long>(leakedClean.sequence));
				Assert::IsTrue(leakedClean.stages.empty());
				Assert::IsFalse(leakedClean.logLine);
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(ShaderCompileCounterDisarmClearsOpenAndGapStatePreservingMonotonicTotals)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ShaderCompileCounterDisarmClearsOpenAndGapStatePreservingMonotonicTotals)
		{
			using namespace CarbonFixHostCoreRedDetail;

			// Protected leg: Disarm() clears open_, hasLast_, markValid_, and stages_ while preserving monotonic
			// renderCompiles and workerCompiles; cache growth during Original pathway produces ZERO gap compiles.
			{
				CfOwnedCache cache;
				ShaderCompileCounter counter;

				counter.FrameBegin(cache.cache, nullptr, 1);
				InsertCacheObject(cache.cache, 0x3101ull);
				counter.FrameEnd(cache.cache, 1, true);

				const std::vector<uint8_t> workerBlob = BuildSerializedCacheBlob(0x3102ull);
				const int adopted = counter.AdoptWorkerCache(cache.cache, workerBlob.data(), workerBlob.size());
				Assert::IsTrue(adopted >= 1, L"precondition: worker blob adopted");

				// Open Frame 2 and populate stages_/markValid_/open_ before switching to Original pathway.
				counter.FrameBegin(cache.cache, nullptr, 2);
				InsertCacheObject(cache.cache, 0x3103ull);
				counter.Mark(cache.cache, "pre_disarm_stage");
				Assert::IsTrue(counter.WindowOpen());

				const ShaderCompileCounter::Stats beforeDisarm = counter.Snapshot();
				Assert::IsTrue(beforeDisarm.renderCompiles >= 1);
				Assert::IsTrue(beforeDisarm.workerCompiles >= 1);

				counter.Disarm();
				Assert::IsFalse(counter.WindowOpen(), L"Disarm must clear open_");
				Assert::AreEqual(
					static_cast<unsigned long long>(beforeDisarm.renderCompiles),
					static_cast<unsigned long long>(counter.Snapshot().renderCompiles),
					L"Disarm must preserve monotonic renderCompiles");
				Assert::AreEqual(
					static_cast<unsigned long long>(beforeDisarm.workerCompiles),
					static_cast<unsigned long long>(counter.Snapshot().workerCompiles),
					L"Disarm must preserve monotonic workerCompiles");

				// Cache growth while disarmed (Original pathway compiles).
				InsertCacheObject(cache.cache, 0x3104ull);
				InsertCacheObject(cache.cache, 0x3105ull);

				ShaderCompileCounter::FrameResult leaked;
				const ShaderCompileCounter::FrameResult gap = counter.FrameBegin(cache.cache, &leaked, 3);
				Assert::IsFalse(leaked.grew, L"Disarm must prevent leaked-window billing on return");
				Assert::IsFalse(gap.grew, L"Disarm must prevent gap billing for Original-pathway compiles");
				Assert::IsTrue(gap.stages.empty(), L"Disarm must clear stale stages_");
				Assert::AreEqual(
					static_cast<unsigned long long>(beforeDisarm.renderCompiles),
					static_cast<unsigned long long>(counter.Snapshot().renderCompiles));
				Assert::AreEqual(
					static_cast<unsigned long long>(beforeDisarm.renderCompilesAfterFirstFrame),
					static_cast<unsigned long long>(counter.Snapshot().renderCompilesAfterFirstFrame));
				Assert::AreEqual(
					static_cast<unsigned long long>(beforeDisarm.workerCompiles),
					static_cast<unsigned long long>(counter.Snapshot().workerCompiles));

				const ShaderCompileCounter::FrameResult quiet3 = counter.FrameEnd(cache.cache, 3, true);
				Assert::IsFalse(quiet3.grew);

				// Counter remains fully functional on subsequent VP-V frames.
				counter.FrameBegin(cache.cache, nullptr, 4);
				InsertCacheObject(cache.cache, 0x3106ull);
				const ShaderCompileCounter::FrameResult frame4 = counter.FrameEnd(cache.cache, 4, true);
				Assert::IsTrue(frame4.grew);
				Assert::IsTrue(counter.Snapshot().renderCompiles > beforeDisarm.renderCompiles);
				Assert::IsTrue(counter.Snapshot().renderCompilesAfterFirstFrame > beforeDisarm.renderCompilesAfterFirstFrame);
			}

			// Negative control (exact same setup & between-window cache growth WITHOUT Disarm()):
			// gap growth IS billed to renderCompiles and renderCompilesAfterFirstFrame on the next FrameBegin.
			{
				CfOwnedCache cache;
				ShaderCompileCounter counter;

				counter.FrameBegin(cache.cache, nullptr, 1);
				InsertCacheObject(cache.cache, 0x3201ull);
				counter.FrameEnd(cache.cache, 1, true);

				const std::vector<uint8_t> workerBlob = BuildSerializedCacheBlob(0x3202ull);
				counter.AdoptWorkerCache(cache.cache, workerBlob.data(), workerBlob.size());
				const ShaderCompileCounter::Stats beforeGap = counter.Snapshot();

				InsertCacheObject(cache.cache, 0x3204ull);
				InsertCacheObject(cache.cache, 0x3205ull);

				ShaderCompileCounter::FrameResult leakedNeg;
				const ShaderCompileCounter::FrameResult gapNeg = counter.FrameBegin(cache.cache, &leakedNeg, 3);
				Assert::IsTrue(gapNeg.grew, L"negative control: without Disarm(), gap growth IS billed");
				Assert::IsTrue(counter.Snapshot().renderCompiles > beforeGap.renderCompiles);
				Assert::IsTrue(counter.Snapshot().renderCompilesAfterFirstFrame > beforeGap.renderCompilesAfterFirstFrame);
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(ContrastRecoveryNeedsToneAdaptationRejectsSdrSources)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ContrastRecoveryNeedsToneAdaptationRejectsSdrSources)
		{
			using namespace CarbonFixHostCoreRedDetail;

			// Protected leg 1: SDR 203-nit source -> 100-nit SDR target returns false (even with peak_detect_params).
			{
				CfSyntheticFrameRig sdrRig;
				sdrRig.source.repr.sys = PL_COLOR_SYSTEM_BT_709;
				sdrRig.source.color.primaries = PL_COLOR_PRIM_BT_709;
				sdrRig.source.color.transfer = PL_COLOR_TRC_BT_1886;
				sdrRig.source.color.hdr.min_luma = 0.0f;
				sdrRig.source.color.hdr.max_luma = 203.0f;
				sdrRig.target.color.hdr.max_luma = 100.0f;
				Assert::IsFalse(
					VpContrastRecoveryWarmup::NeedsToneAdaptation(sdrRig.source, sdrRig.target, sdrRig.params),
					L"SDR 203 -> 100 nits must not trigger HDR tone adaptation");

				sdrRig.params.peak_detect_params = &pl_peak_detect_default_params;
				Assert::IsFalse(
					VpContrastRecoveryWarmup::NeedsToneAdaptation(sdrRig.source, sdrRig.target, sdrRig.params),
					L"SDR source with peak_detect_params must still return false");
			}

			// Protected leg 2: SDR 100-nit source -> 1000-nit HDR target with inverse_tone_mapping = true returns false.
			{
				CfSyntheticFrameRig sdrInvRig;
				sdrInvRig.source.repr.sys = PL_COLOR_SYSTEM_BT_709;
				sdrInvRig.source.color.primaries = PL_COLOR_PRIM_BT_709;
				sdrInvRig.source.color.transfer = PL_COLOR_TRC_BT_1886;
				sdrInvRig.source.color.hdr.min_luma = 0.0f;
				sdrInvRig.source.color.hdr.max_luma = 100.0f;
				sdrInvRig.target.color.primaries = PL_COLOR_PRIM_BT_2020;
				sdrInvRig.target.color.transfer = PL_COLOR_TRC_PQ;
				sdrInvRig.target.color.hdr.min_luma = 0.005f;
				sdrInvRig.target.color.hdr.max_luma = 1000.0f;
				sdrInvRig.colorMap.inverse_tone_mapping = true;
				Assert::IsFalse(
					VpContrastRecoveryWarmup::NeedsToneAdaptation(sdrInvRig.source, sdrInvRig.target, sdrInvRig.params),
					L"SDR source with inverse_tone_mapping = true must return false");
			}

			// Negative control: HDR PQ 1000-nit source -> 100-nit SDR target returns true.
			{
				CfSyntheticFrameRig hdrRig;
				Assert::IsTrue(
					VpContrastRecoveryWarmup::NeedsToneAdaptation(hdrRig.source, hdrRig.target, hdrRig.params),
					L"negative control: HDR PQ 1000 -> 100 nits must require tone adaptation");

				// HDR PQ 400 -> 1000 nits with inverse_tone_mapping = true also returns true.
				hdrRig.source.color.hdr.max_luma = 400.0f;
				hdrRig.target.color.primaries = PL_COLOR_PRIM_BT_2020;
				hdrRig.target.color.transfer = PL_COLOR_TRC_PQ;
				hdrRig.target.color.hdr.max_luma = 1000.0f;
				hdrRig.colorMap.inverse_tone_mapping = true;
				Assert::IsTrue(
					VpContrastRecoveryWarmup::NeedsToneAdaptation(hdrRig.source, hdrRig.target, hdrRig.params),
					L"negative control: HDR PQ with inverse_tone_mapping = true must require tone adaptation");
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(ContrastRecoveryStaticConstantsHoldsPositiveToPositiveChange)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ContrastRecoveryStaticConstantsHoldsPositiveToPositiveChange)
		{
			using namespace CarbonFixHostCoreRedDetail;
			CfReaperDrainGuard reaperDrain;

			// Protected leg: dynamic_constants = false bakes contrast_recovery into GLSL, so 0.3f -> 0.2f
			// triggers warm-up and holds 0.3f until adopted into the shared cache.
			{
				CfSyntheticFrameRig rig;
				rig.params.dynamic_constants = false;
				CfOwnedCache shared;
				ShaderCompileCounter counter;
				VpContrastRecoveryWarmup::Controller controller;

				const VpContrastRecoveryWarmup::Context ctx{
					rig.source, rig.target, rig.params, nullptr, shared.cache, true, false
				};
				int makeContractCalls = 0;
				const VpContrastRecoveryWarmup::Contract c03 = VpContrastRecoveryWarmup::BuildContract(
					1, rig.source, rig.target, rig.params, nullptr, 0, nullptr, true, false, 0.3f);
				const VpContrastRecoveryWarmup::Contract c02 = VpContrastRecoveryWarmup::BuildContract(
					1, rig.source, rig.target, rig.params, nullptr, 0, nullptr, true, false, 0.2f);
				const std::string key03 = VpContrastRecoveryWarmup::MakeKey(c03);
				const std::string key02 = VpContrastRecoveryWarmup::MakeKey(c02);
				Assert::AreNotEqual(key03, key02,
					L"precondition: !dynamic_constants must produce distinct keys for 0.3f vs 0.2f");

				const auto baseOut = controller.Evaluate(1, 0.3f, ctx, [&]() {
					++makeContractCalls;
					return c03;
				});
				Assert::IsFalse(baseOut.hold);
				Assert::AreEqual(0, makeContractCalls);

				auto worker = std::make_shared<NlsPipelinePreparation>();
				CfActiveWorkerOf(controller) = worker;
				auto pub = CfPublishedOf(controller);
				auto jobState = std::make_shared<CfBlockedJobState>();
				CfReleaseJobGuard releaseGuard{ jobState };
				Assert::IsTrue(CfSubmitBounded(*worker, key02, [jobState, pub, key02]() {
					jobState->started.store(true, std::memory_order_release);
					std::unique_lock<std::mutex> lk(jobState->mu);
					jobState->cv.wait_for(lk, kWaitBound, [&]() {
						return jobState->released;
					});
					std::vector<uint8_t> blob = BuildSerializedCacheBlob(0xD002ull);
					{
						std::lock_guard<std::mutex> plk(pub->mutex);
						pub->blobs[key02] = std::move(blob);
						pub->any.store(true, std::memory_order_release);
					}
					jobState->finished.store(true, std::memory_order_release);
					return true;
				}));
				Assert::IsTrue(CfWaitFor([&]() {
					return jobState->started.load(std::memory_order_acquire);
				}, kWaitBound));

				const auto heldOut = controller.Evaluate(1, 0.2f, ctx, [&]() {
					++makeContractCalls;
					return c02;
				});
				Assert::IsTrue(heldOut.hold, L"!dynamic_constants 0.3f -> 0.2f must hold while warming");
				Assert::AreEqual(0.3f, heldOut.heldRecovery, L"heldRecovery must stay at 0.3f until adopted");
				Assert::IsTrue(controller.Pending());
				Assert::AreEqual(1, makeContractCalls);

				jobState->UnblockJob();
				Assert::IsTrue(CfWaitFor([&]() {
					return worker->Get(key02) == NlsPipelinePreparation::Status::Ready;
				}, kWaitBound));

				// Before Adopt, controller must still hold at 0.3f.
				const auto preAdopt = controller.Evaluate(1, 0.2f, ctx, [&]() {
					++makeContractCalls;
					return c02;
				});
				Assert::IsTrue(preAdopt.hold, L"must continue holding 0.3f before Adopt");
				Assert::AreEqual(0.3f, preAdopt.heldRecovery);

				const int adopted = controller.Adopt(counter, shared.cache);
				Assert::IsTrue(adopted >= 1);

				const auto readyOut = controller.Evaluate(1, 0.2f, ctx, [&]() {
					++makeContractCalls;
					return c02;
				});
				Assert::IsFalse(readyOut.hold, L"hold must release once 0.2f blob is adopted");
				Assert::IsFalse(controller.Pending());

				const int callsAfterReady = makeContractCalls;
				const auto steadyOut = controller.Evaluate(1, 0.2f, ctx, [&]() {
					++makeContractCalls;
					return c02;
				});
				Assert::IsFalse(steadyOut.hold);
				Assert::AreEqual(callsAfterReady, makeContractCalls,
					L"steady 0.2f after adoption must not rebuild contract");
				controller.Stop();
			}

			// Negative control (exact same 0.3f -> 0.2f transition with dynamic_constants = true):
			// MUST NOT hold and MUST NOT build a contract.
			{
				CfSyntheticFrameRig dynRig;
				dynRig.params.dynamic_constants = true;
				CfOwnedCache shared;
				VpContrastRecoveryWarmup::Controller ctrl;
				const VpContrastRecoveryWarmup::Context dynCtx{
					dynRig.source, dynRig.target, dynRig.params, nullptr, shared.cache, true, false
				};
				int dynCalls = 0;
				const VpContrastRecoveryWarmup::Contract cDyn = VpContrastRecoveryWarmup::BuildContract(
					1, dynRig.source, dynRig.target, dynRig.params, nullptr, 0, nullptr, true, false, 0.2f);
				Assert::IsFalse(ctrl.Evaluate(1, 0.3f, dynCtx, [&]() {
					++dynCalls;
					return cDyn;
				}).hold);
				const auto dynOut = ctrl.Evaluate(1, 0.2f, dynCtx, [&]() {
					++dynCalls;
					return cDyn;
				});
				Assert::IsFalse(dynOut.hold, L"negative control: dynamic_constants = true must NOT hold on 0.3f -> 0.2f");
				Assert::IsFalse(ctrl.Pending());
				Assert::AreEqual(0, dynCalls);
				ctrl.Stop();
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(ContrastRecoveryFilmStrengthChangesTriggerWarmupAndClampingAvoidsChurn)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ContrastRecoveryFilmStrengthChangesTriggerWarmupAndClampingAvoidsChurn)
		{
			using namespace CarbonFixHostCoreRedDetail;
			CfReaperDrainGuard reaperDrain;

#if defined(VP_LIBPLACEBO_BETA)
			// Protected leg A: Frame 1 with color_map_params == nullptr (defaults film_strength to 0.3f),
			// Frame 2 sets film_strength = 0.0f while contrast_smoothness = 1.0f (effective CR off).
			// Must still trigger warm-up and hold heldFilmStrength == 0.3f!
			{
				CfSyntheticFrameRig rig;
				rig.params.color_map_params = nullptr;
				CfOwnedCache shared;
				ShaderCompileCounter counter;
				VpContrastRecoveryWarmup::Controller controller;

				const VpContrastRecoveryWarmup::Context ctxNull{
					rig.source, rig.target, rig.params, nullptr, shared.cache, true, false
				};
				int calls = 0;
				const auto baseOut = controller.Evaluate(1, 0.0f, ctxNull, [&]() {
					++calls;
					return VpContrastRecoveryWarmup::BuildContract(
						1, rig.source, rig.target, rig.params, nullptr, 0, nullptr, false, false);
				});
				Assert::IsFalse(baseOut.hold);
				Assert::AreEqual(0, calls);

				// Frame 2: explicit color_map_params with contrast_smoothness = 1.0f (CR inactive) and film_strength = 0.0f.
				rig.colorMap.contrast_smoothness = 1.0f;
				rig.colorMap.contrast_recovery = 0.3f;
				rig.colorMap.film_strength = 0.0f;
				rig.params.color_map_params = &rig.colorMap;
				Assert::IsFalse(
					VpContrastRecoveryWarmup::EffectiveContrastRecoveryActive(0.3f, rig.colorMap.contrast_smoothness),
					L"precondition: contrast_smoothness = 1.0f keeps effective CR off");

				const VpContrastRecoveryWarmup::Contract cFilm0 = VpContrastRecoveryWarmup::BuildContract(
					1, rig.source, rig.target, rig.params, nullptr, 0, nullptr, false, false);
				const std::string keyFilm0 = VpContrastRecoveryWarmup::MakeKey(cFilm0);
				Assert::IsFalse(keyFilm0.empty());

				auto worker = std::make_shared<NlsPipelinePreparation>();
				CfActiveWorkerOf(controller) = worker;
				auto pub = CfPublishedOf(controller);
				auto jobState = std::make_shared<CfBlockedJobState>();
				CfReleaseJobGuard rel{ jobState };
				Assert::IsTrue(CfSubmitBounded(*worker, keyFilm0, [jobState, pub, keyFilm0]() {
					jobState->started.store(true, std::memory_order_release);
					std::unique_lock<std::mutex> lk(jobState->mu);
					jobState->cv.wait_for(lk, kWaitBound, [&]() {
						return jobState->released;
					});
					std::vector<uint8_t> blob = BuildSerializedCacheBlob(0xF001ull);
					{
						std::lock_guard<std::mutex> plk(pub->mutex);
						pub->blobs[keyFilm0] = std::move(blob);
						pub->any.store(true, std::memory_order_release);
					}
					jobState->finished.store(true, std::memory_order_release);
					return true;
				}));
				Assert::IsTrue(CfWaitFor([&]() {
					return jobState->started.load(std::memory_order_acquire);
				}, kWaitBound));

				const VpContrastRecoveryWarmup::Context ctxFilm0{
					rig.source, rig.target, rig.params, nullptr, shared.cache, true, false
				};
				const auto held = controller.Evaluate(1, 0.3f, ctxFilm0, [&]() {
					++calls;
					return cFilm0;
				});
				Assert::IsTrue(held.hold,
					L"film_strength 0.3f (from null color_map_params) -> 0.0f with smoothness=1.0f must hold");
				Assert::IsTrue(held.hasHeldFilmStrength, L"must populate hasHeldFilmStrength");
				Assert::AreEqual(pl_color_map_default_params.film_strength, held.heldFilmStrength,
					L"heldFilmStrength must preserve default 0.3f from Frame 1");
				Assert::IsTrue(controller.Pending());
				Assert::AreEqual(1, calls);

				jobState->UnblockJob();
				Assert::IsTrue(CfWaitFor([&]() {
					return worker->Get(keyFilm0) == NlsPipelinePreparation::Status::Ready;
				}, kWaitBound));
				Assert::IsTrue(controller.Adopt(counter, shared.cache) >= 1);
				const auto ready = controller.Evaluate(1, 0.3f, ctxFilm0, [&]() {
					++calls;
					return cFilm0;
				});
				Assert::IsFalse(ready.hold, L"film_strength 0.0f must release after Adopt");
				controller.Stop();
			}

			// Protected leg B: nonzero-to-nonzero film_strength 0.3f -> 0.5f triggers warm-up & holds 0.3f.
			{
				CfSyntheticFrameRig rig;
				rig.colorMap.film_strength = 0.3f;
				CfOwnedCache shared;
				ShaderCompileCounter counter;
				VpContrastRecoveryWarmup::Controller controller;

				const VpContrastRecoveryWarmup::Context ctx03{
					rig.source, rig.target, rig.params, nullptr, shared.cache, true, false
				};
				int calls = 0;
				Assert::IsFalse(controller.Evaluate(1, 0.3f, ctx03, [&]() {
					++calls;
					return VpContrastRecoveryWarmup::BuildContract(
						1, rig.source, rig.target, rig.params, nullptr, 0, nullptr, true, false);
				}).hold);
				Assert::AreEqual(0, calls);

				rig.colorMap.film_strength = 0.5f;
				const VpContrastRecoveryWarmup::Contract cFilm05 = VpContrastRecoveryWarmup::BuildContract(
					1, rig.source, rig.target, rig.params, nullptr, 0, nullptr, true, false);
				const std::string keyFilm05 = VpContrastRecoveryWarmup::MakeKey(cFilm05);

				auto worker = std::make_shared<NlsPipelinePreparation>();
				CfActiveWorkerOf(controller) = worker;
				auto pub = CfPublishedOf(controller);
				auto jobState = std::make_shared<CfBlockedJobState>();
				CfReleaseJobGuard rel{ jobState };
				Assert::IsTrue(CfSubmitBounded(*worker, keyFilm05, [jobState, pub, keyFilm05]() {
					jobState->started.store(true, std::memory_order_release);
					std::unique_lock<std::mutex> lk(jobState->mu);
					jobState->cv.wait_for(lk, kWaitBound, [&]() {
						return jobState->released;
					});
					std::vector<uint8_t> blob = BuildSerializedCacheBlob(0xF005ull);
					{
						std::lock_guard<std::mutex> plk(pub->mutex);
						pub->blobs[keyFilm05] = std::move(blob);
						pub->any.store(true, std::memory_order_release);
					}
					jobState->finished.store(true, std::memory_order_release);
					return true;
				}));
				Assert::IsTrue(CfWaitFor([&]() {
					return jobState->started.load(std::memory_order_acquire);
				}, kWaitBound));

				const VpContrastRecoveryWarmup::Context ctx05{
					rig.source, rig.target, rig.params, nullptr, shared.cache, true, false
				};
				const auto held = controller.Evaluate(1, 0.3f, ctx05, [&]() {
					++calls;
					return cFilm05;
				});
				Assert::IsTrue(held.hold, L"nonzero-to-nonzero film_strength 0.3f -> 0.5f must hold while warming");
				Assert::IsTrue(held.hasHeldFilmStrength);
				Assert::AreEqual(0.3f, held.heldFilmStrength);
				Assert::IsTrue(controller.Pending());
				Assert::AreEqual(1, calls);

				jobState->UnblockJob();
				Assert::IsTrue(CfWaitFor([&]() {
					return worker->Get(keyFilm05) == NlsPipelinePreparation::Status::Ready;
				}, kWaitBound));
				Assert::IsTrue(controller.Adopt(counter, shared.cache) >= 1);
				const auto ready = controller.Evaluate(1, 0.3f, ctx05, [&]() {
					++calls;
					return cFilm05;
				});
				Assert::IsFalse(ready.hold);
				const int steadyBefore = calls;
				const auto steady = controller.Evaluate(1, 0.3f, ctx05, [&]() {
					++calls;
					return cFilm05;
				});
				Assert::IsFalse(steady.hold);
				Assert::AreEqual(steadyBefore, calls);
				controller.Stop();
			}

			// Negative control: values clamping to the same [0.0, 2.0] bound (2.5f -> 3.0f, -0.5f -> 0.0f) MUST NOT churn.
			{
				CfSyntheticFrameRig rig;
				CfOwnedCache shared;
				VpContrastRecoveryWarmup::Controller ctrl;
				int churnCalls = 0;
				const VpContrastRecoveryWarmup::Context ctx{
					rig.source, rig.target, rig.params, nullptr, shared.cache, true, false
				};

				rig.colorMap.film_strength = 2.5f;
				Assert::IsFalse(ctrl.Evaluate(1, 0.3f, ctx, [&]() {
					++churnCalls;
					return VpContrastRecoveryWarmup::BuildContract(
						1, rig.source, rig.target, rig.params, nullptr, 0, nullptr, true, false);
				}).hold);

				rig.colorMap.film_strength = 3.0f;
				const auto highClamped = ctrl.Evaluate(1, 0.3f, ctx, [&]() {
					++churnCalls;
					return VpContrastRecoveryWarmup::BuildContract(
						1, rig.source, rig.target, rig.params, nullptr, 0, nullptr, true, false);
				});
				Assert::IsFalse(highClamped.hold, L"negative control: 2.5f -> 3.0f both clamp to 2.0f and must not churn");
				Assert::IsFalse(ctrl.Pending());
				Assert::AreEqual(0, churnCalls);

				ctrl.Reset();
				rig.colorMap.film_strength = -0.5f;
				Assert::IsFalse(ctrl.Evaluate(1, 0.3f, ctx, [&]() {
					++churnCalls;
					return VpContrastRecoveryWarmup::BuildContract(
						1, rig.source, rig.target, rig.params, nullptr, 0, nullptr, true, false);
				}).hold);
				rig.colorMap.film_strength = 0.0f;
				const auto lowClamped = ctrl.Evaluate(1, 0.3f, ctx, [&]() {
					++churnCalls;
					return VpContrastRecoveryWarmup::BuildContract(
						1, rig.source, rig.target, rig.params, nullptr, 0, nullptr, true, false);
				});
				Assert::IsFalse(lowClamped.hold, L"negative control: -0.5f -> 0.0f both clamp to 0.0f and must not churn");
				Assert::AreEqual(0, churnCalls);
				ctrl.Stop();
			}
#else
			Assert::Fail(L"Expected VP_LIBPLACEBO_BETA to be defined in VideoProcessor-Test");
#endif
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(ContrastRecoverySubmitFailurePreservesPriorCancelToken)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ContrastRecoverySubmitFailurePreservesPriorCancelToken)
		{
			using namespace CarbonFixHostCoreRedDetail;
			CfReaperDrainGuard reaperDrain;
			CfSyntheticFrameRig rig;
			CfOwnedCache shared;
			const VpContrastRecoveryWarmup::Contract cOff = VpContrastRecoveryWarmup::BuildContract(
				1, rig.source, rig.target, rig.params, nullptr, 0, nullptr, false, false);
			const VpContrastRecoveryWarmup::Context ctx{
				rig.source, rig.target, rig.params, nullptr, shared.cache, true, false
			};

			// Protected leg: when Submit fails (stopped worker), prior activeCancel token MUST stay false.
			{
				VpContrastRecoveryWarmup::Controller ctrl;
				auto stoppedWorker = std::make_shared<NlsPipelinePreparation>();
				stoppedWorker->Stop();
				auto priorCancel = std::make_shared<std::atomic<bool>>(false);
				CfActiveWorkerOf(ctrl) = stoppedWorker;
				CfActiveCancelOf(ctrl) = priorCancel;

				auto returnOff = [&]() {
					return cOff;
				};
				Assert::IsFalse(ctrl.Evaluate(1, 0.3f, ctx, returnOff).hold);
				const auto held = ctrl.Evaluate(1, 0.0f, ctx, returnOff);
				Assert::IsTrue(held.hold, L"crossing must hold when Submit fails due to contention/stop");
				Assert::IsFalse(priorCancel->load(std::memory_order_acquire),
					L"failed Submit must NOT prematurely cancel the prior running job's cancel token");
				Assert::IsTrue(CfActiveCancelOf(ctrl) == priorCancel,
					L"failed Submit must preserve prior activeCancel pointer");
				ctrl.Stop();
			}

			// Negative control (same crossing with a live worker where Submit succeeds):
			// AdoptCancelToken MUST flip the superseded prior cancel token to true.
			{
				VpContrastRecoveryWarmup::Controller ctrlOk;
				auto liveWorker = std::make_shared<NlsPipelinePreparation>();
				auto priorCancelOk = std::make_shared<std::atomic<bool>>(false);
				CfActiveWorkerOf(ctrlOk) = liveWorker;
				CfActiveCancelOf(ctrlOk) = priorCancelOk;

				auto returnOffOk = [&]() {
					return cOff;
				};
				Assert::IsFalse(ctrlOk.Evaluate(1, 0.3f, ctx, returnOffOk).hold);
				const auto heldOk = ctrlOk.Evaluate(1, 0.0f, ctx, returnOffOk);
				Assert::IsTrue(heldOk.hold);
				Assert::IsTrue(priorCancelOk->load(std::memory_order_acquire),
					L"negative control: accepted Submit must cancel superseded prior token");
				Assert::IsTrue(CfActiveCancelOf(ctrlOk) != priorCancelOk);
				ctrlOk.Stop();
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(SkeletonMemoNoteAcquireFillUsesCanonicalVariantKeyHash)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SkeletonMemoNoteAcquireFillUsesCanonicalVariantKeyHash)
		{
			using namespace CarbonFixHostCoreRedDetail;
			ComputeOnceScope computeOnceScope;

			const VpSkeleton::ProductId kProduct = VpSkeleton::kP11RegionBlockStats;
			const std::string unit = VpSkeleton::SkeletonMemo::OwnerUnitOf(kProduct);
			Assert::IsFalse(unit.empty(), L"precondition: kP11RegionBlockStats has a catalog owner unit");

			auto makeFill = []() {
				VpSkeleton::OwnerFill fill;
				fill.variantAxes = VpSkeleton::VariantKey::kAxisStage
					| VpSkeleton::VariantKey::kAxisCrop
					| VpSkeleton::VariantKey::kAxisParam0
					| VpSkeleton::VariantKey::kAxisParam1;
				fill.fill = [](const VpSkeleton::OwnerFillRequest&, VpSkeleton::SkeletonMemo&,
					VpSkeleton::OwnerFillOutput& out) {
					out.bytes = { 1, 2, 3, 4 };
					return true;
				};
				return fill;
			};

			VpSkeleton::SkeletonMemo memo;
			const auto reg = memo.RegisterOwnerFill(kProduct, VpSkeleton::AcquireForm::Cpu, unit, makeFill());
			Assert::IsTrue(reg == VpSkeleton::SkeletonMemo::Registration::Registered);

			const uint64_t kSeq = 42;
			VpSkeleton::VariantKey vBase;

			VpSkeleton::VariantKey vStage;
			vStage.stage = VpSkeleton::VariantKey::StageAfter(2);

			VpSkeleton::VariantKey vCrop;
			vCrop.cropX = 16;
			vCrop.cropY = 8;
			vCrop.cropW = 320;
			vCrop.cropH = 180;

			VpSkeleton::VariantKey vParamsA;
			vParamsA.param0 = 12;
			vParamsA.param1 = 34;

			VpSkeleton::VariantKey vParamsB;
			vParamsB.param0 = 12;
			vParamsB.param1 = 99;

			// Protected leg: acquiring 5 distinct variants (base, stage, crop, param0/1 A, param0/1 B)
			// for the same (unit, seq, form) must record ZERO false ComputeOnce duplicates.
			const VpSkeleton::VariantKey variants[5] = { vBase, vStage, vCrop, vParamsA, vParamsB };
			for (int i = 0; i < 5; ++i)
			{
				const auto r = memo.Acquire(kProduct, kSeq, VpSkeleton::AcquireForm::Cpu, variants[i]);
				Assert::IsTrue(r.status == VpSkeleton::AcquireStatus::FilledAtRead,
					L"each distinct variant must fill once");
			}

			size_t unitRowCount = 0;
			uint64_t totalCalls = 0;
			uint64_t totalDupFrames = 0;
			for (const ComputeOnce::UnitRow& row : ComputeOnce::Global().Rows())
			{
				if (row.unit != unit)
				{
					continue;
				}
				++unitRowCount;
				totalCalls += row.calls;
				totalDupFrames += row.dupFrames;
				Assert::AreEqual(1u, row.maxPerFrame, L"each distinct variant must have maxPerFrame == 1");
			}
			Assert::AreEqual(static_cast<size_t>(5), unitRowCount,
				L"stage, crop, and (param0, param1) must each hash to distinct ComputeOnce variant rows");
			Assert::AreEqual(5ull, static_cast<unsigned long long>(totalCalls));
			Assert::AreEqual(0ull, static_cast<unsigned long long>(totalDupFrames),
				L"distinct canonical VariantKeys must produce ZERO false ComputeOnce duplicates");

			// Negative control: filling the identical canonical VariantKey twice for the same (unit, seq, form)
			// via a second memo MUST record a ComputeOnce duplicate (both exact match and canonicalized crop).
			VpSkeleton::SkeletonMemo memoDup;
			Assert::IsTrue(
				memoDup.RegisterOwnerFill(kProduct, VpSkeleton::AcquireForm::Cpu, unit, makeFill())
					== VpSkeleton::SkeletonMemo::Registration::Registered);

			const auto dupStage = memoDup.Acquire(kProduct, kSeq, VpSkeleton::AcquireForm::Cpu, vStage);
			Assert::IsTrue(dupStage.status == VpSkeleton::AcquireStatus::FilledAtRead);

			// Zero-width crop canonicalizes to default variant vBase.
			VpSkeleton::VariantKey vZeroCropCanonicalBase;
			vZeroCropCanonicalBase.cropX = 77;
			vZeroCropCanonicalBase.cropW = 0;
			vZeroCropCanonicalBase.cropH = 180;
			const auto dupBase = memoDup.Acquire(
				kProduct, kSeq, VpSkeleton::AcquireForm::Cpu, vZeroCropCanonicalBase);
			Assert::IsTrue(dupBase.status == VpSkeleton::AcquireStatus::FilledAtRead);

			uint64_t dupFramesAfter = 0;
			for (const ComputeOnce::UnitRow& row : ComputeOnce::Global().Rows())
			{
				if (row.unit == unit)
				{
					dupFramesAfter += row.dupFrames;
				}
			}
			Assert::AreEqual(2ull, static_cast<unsigned long long>(dupFramesAfter),
				L"negative control: identical canonical VariantKeys filled twice MUST record duplicates");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(InvalidChoiceSessionGenerationTracksExactSessionTextChanges)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(InvalidChoiceSessionGenerationTracksExactSessionTextChanges)
		{
			using namespace CarbonFixHostCoreRedDetail;
			InvalidChoiceScope scope;

			const uint64_t gen0 = InvalidChoice::SessionGeneration();
			Assert::AreEqual(gen0, InvalidChoice::Generation());
			Assert::AreEqual(static_cast<size_t>(0), InvalidChoice::SessionCount());
			Assert::IsTrue(InvalidChoice::SessionText().empty());

			// Negative control 1: ResetSessionForTests() on an already-empty session must NOT bump generation.
			InvalidChoice::ResetSessionForTests();
			Assert::AreEqual(gen0, InvalidChoice::SessionGeneration(),
				L"negative control: ResetSessionForTests() when empty must keep SessionGeneration constant");

			// Recording a new invalid choice increments SessionGeneration() by 1.
			Assert::IsTrue(InvalidChoice::Report("Film", "source_resolution", "1234x", "native"));
			const uint64_t gen1 = InvalidChoice::SessionGeneration();
			Assert::AreEqual(gen0 + 1, gen1, L"new invalid choice must increment SessionGeneration");
			Assert::AreEqual(gen1, InvalidChoice::Generation());
			Assert::IsFalse(InvalidChoice::SessionText().empty());

			// Negative control 2: duplicate report leaves SessionText() unchanged and keeps generation constant.
			Assert::IsFalse(InvalidChoice::Report("Film", "source_resolution", "1234x", "native"));
			Assert::AreEqual(gen1, InvalidChoice::SessionGeneration(),
				L"negative control: duplicate report must not increment SessionGeneration");

			// Fill up to kMaxEntries (8) and verify overflow past cap also bumps generation ("and 1 more").
			uint64_t expectedGen = gen1;
			for (int i = 2; i <= 8; ++i)
			{
				const std::string bad = "bad_" + std::to_string(i);
				Assert::IsTrue(InvalidChoice::Report("Film", "source_resolution", bad, "native"));
				++expectedGen;
				Assert::AreEqual(expectedGen, InvalidChoice::SessionGeneration());
			}
			Assert::IsFalse(InvalidChoice::Report("Film", "source_resolution", "bad_9", "native"),
				L"9th distinct report exceeds kMaxEntries and returns false");
			++expectedGen;
			Assert::AreEqual(expectedGen, InvalidChoice::SessionGeneration(),
				L"overflow report changes SessionText ('and 1 more') and must increment SessionGeneration");

			// ResetSessionForTests() when non-empty increments SessionGeneration() and clears session.
			InvalidChoice::ResetSessionForTests();
			const uint64_t genAfterReset = InvalidChoice::SessionGeneration();
			Assert::AreEqual(expectedGen + 1, genAfterReset,
				L"ResetSessionForTests() when non-empty must increment SessionGeneration");
			Assert::AreEqual(static_cast<size_t>(0), InvalidChoice::SessionCount());
			Assert::IsTrue(InvalidChoice::SessionText().empty());

			// Negative control 3: second ResetSessionForTests() when now empty must NOT increment again.
			InvalidChoice::ResetSessionForTests();
			Assert::AreEqual(genAfterReset, InvalidChoice::SessionGeneration(),
				L"negative control: second ResetSessionForTests() on empty session keeps SessionGeneration constant");
		}
	};

	TEST_CLASS(CarbonFixHostCoreWarpRedTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(MasteringClipTwoPassWarmupEliminatesFrameTwoRenderCompiles)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(MasteringClipTwoPassWarmupEliminatesFrameTwoRenderCompiles)
		{
			using namespace CarbonFixHostCoreRedDetail;
			CfReaperDrainGuard reaperDrain;
			TargetLutGpuFixture fixture;
			if (!HardwarePrerequisites::RequireOrSkip(
				HardwarePrerequisites::Kind::Gpu,
				"CarbonFixHostCore_MasteringClipTwoPass",
				fixture.Create(),
				"Could not create libplacebo D3D11 WARP/GPU device"))
			{
				return;
			}

#if defined(VP_LIBPLACEBO_BETA)
			pl_gpu gpu = fixture.Gpu();
			HdrPeakDownscaleSurface surf;
			Assert::IsTrue(surf.Create(gpu), L"precondition: HDR10 PQ -> SDR surface creation failed");

			auto makeParams = [](pl_color_map_params& cm, float recovery) {
				cm = pl_color_map_default_params;
				cm.tone_mapping_function = &pl_tone_map_bt2446a;
				cm.gamut_mapping = &pl_gamut_map_perceptual;
				cm.contrast_recovery = recovery;
				cm.mastering_clip = 1.0f;

				pl_render_params p = pl_render_default_params;
				p.color_map_params = &cm;
				p.downscaler = &pl_filter_hermite;
				p.dither_params = nullptr;
				p.error_diffusion = nullptr;
				p.peak_detect_params = &pl_peak_detect_default_params;
				p.dynamic_constants = true;
				return p;
			};

			// Negative control (UNPROTECTED): Frame 1 (0.3f) populates peak detection (obj->peak.max_y_pq > 0)
			// after pl_gpu_finish; Frame 2 (0.0f) without warm-up MUST record >= 1 render compile.
			{
				CfOwnedCache coldCache;
				CfAttachCache attach(gpu, coldCache.cache);
				CfOwnedRenderer coldRenderer(fixture.Log(), gpu);
				Assert::IsNotNull(coldRenderer.renderer);
				ShaderCompileCounter coldCounter;

				pl_color_map_params cm1{};
				const pl_render_params p1 = makeParams(cm1, 0.3f);
				const unsigned long long f1Delta = CfRenderFrameCounted(
					gpu, coldRenderer.renderer, coldCache.cache, coldCounter, surf.source, surf.target, p1, 1);
				Assert::IsTrue(f1Delta >= 1,
					L"negative control precondition: Frame 1 must compile initial polarity");

				const int objsBeforeF2 = pl_cache_objects(coldCache.cache);
				pl_color_map_params cm2{};
				const pl_render_params p2 = makeParams(cm2, 0.0f);
				const unsigned long long f2Delta = CfRenderFrameCounted(
					gpu, coldRenderer.renderer, coldCache.cache, coldCounter, surf.source, surf.target, p2, 2);
				Assert::IsTrue(f2Delta >= 1,
					L"negative control: unprotected mastering_clip Frame 2 (0.0f) must record >= 1 render compile");
				Assert::IsTrue(pl_cache_objects(coldCache.cache) > objsBeforeF2,
					L"negative control: unprotected Frame 2 must grow pl_cache");
			}

			// Protected leg: Frame 1 (0.3f) populates peak detection on mainRenderer; VpContrastRecoveryWarmup::Job
			// warms target 0.0f with two-pass mastering_clip compile; adopting into mainCache gives 0 Frame 2 compiles.
			{
				CfOwnedCache mainCache;
				CfAttachCache attach(gpu, mainCache.cache);
				CfOwnedRenderer mainRenderer(fixture.Log(), gpu);
				Assert::IsNotNull(mainRenderer.renderer);
				ShaderCompileCounter counter;

				pl_color_map_params cm1{};
				const pl_render_params p1 = makeParams(cm1, 0.3f);
				const unsigned long long f1Delta = CfRenderFrameCounted(
					gpu, mainRenderer.renderer, mainCache.cache, counter, surf.source, surf.target, p1, 1);
				Assert::IsTrue(f1Delta >= 1,
					L"protected precondition: Frame 1 compiles initial 0.3f polarity and populates peak detect");

				pl_color_map_params cm2{};
				const pl_render_params p2 = makeParams(cm2, 0.0f);
				const VpContrastRecoveryWarmup::Contract contract = VpContrastRecoveryWarmup::BuildContract(
					1, surf.source, surf.target, p2, nullptr, 0, nullptr, false, false);
				VpContrastRecoveryWarmup::Job job(surf.source, surf.target, p2, contract, 0.0f);

				Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDevice;
				Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
				DXGI_ADAPTER_DESC desc{};
				Assert::IsTrue(SUCCEEDED(fixture.Device()->QueryInterface(IID_PPV_ARGS(dxgiDevice.GetAddressOf()))));
				Assert::IsTrue(SUCCEEDED(dxgiDevice->GetAdapter(adapter.GetAddressOf())));
				Assert::IsTrue(SUCCEEDED(adapter->GetDesc(&desc)));
				job.adapter = desc.AdapterLuid;
				job.featureLevel = fixture.Device()->GetFeatureLevel();
				job.noCompute = false;

				std::vector<uint8_t> blob;
				Assert::IsTrue(job.Compile(blob),
					L"VpContrastRecoveryWarmup::Job two-pass mastering_clip compile must succeed");
				Assert::IsFalse(blob.empty(), L"compiled warm-up blob must be non-empty");

				const unsigned long long renderBeforeAdopt =
					static_cast<unsigned long long>(counter.Snapshot().renderCompiles);
				const int adopted = counter.AdoptWorkerCache(mainCache.cache, blob.data(), blob.size());
				Assert::IsTrue(adopted > 0, L"AdoptWorkerCache must load compiled shaders into mainCache");
				Assert::AreEqual(
					renderBeforeAdopt,
					static_cast<unsigned long long>(counter.Snapshot().renderCompiles),
					L"between-window adoption must never count as a render compile");

				const int objsBeforeF2 = pl_cache_objects(mainCache.cache);
				const unsigned long long f2Delta = CfRenderFrameCounted(
					gpu, mainRenderer.renderer, mainCache.cache, counter, surf.source, surf.target, p2, 2);
				Assert::AreEqual(0ull, f2Delta,
					L"protected: Frame 2 (0.0f, mastering_clip=1.0f) after two-pass warm-up must record 0 render compiles");
				Assert::AreEqual(
					0ull,
					static_cast<unsigned long long>(counter.Snapshot().ambiguousCompiles),
					L"protected: Frame 2 must record 0 ambiguous compiles");
				Assert::AreEqual(objsBeforeF2, pl_cache_objects(mainCache.cache),
					L"protected: mainCache must not grow on Frame 2 after two-pass warm-up");
			}
#else
			Assert::Fail(L"Expected VP_LIBPLACEBO_BETA to be defined in VideoProcessor-Test");
#endif
		}
	};
}
