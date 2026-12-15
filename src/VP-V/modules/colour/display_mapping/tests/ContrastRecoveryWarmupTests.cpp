// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// L2 Stage B Red-Team adversarial tests for VpContrastRecoveryWarmup (private-device shader warm-up across
// contrast_recovery 0 <-> >0 polarity crossings):
//  1. Pure-CPU contract/key sensitivity, gate hold/timeout/failure/cache-off visible bypass, controller polarity
//     crossing (0.3 -> 0.0 and 0.0 -> 0.3) hold-until-adopted & steady-state, and EnterOriginalPathway cancellation.
//  2. Live GpuWarp end-to-end proof (0.3 -> 0.0 and 0.0 -> 0.3) on pl_gpu + pl_renderer + pl_cache +
//     ShaderCompileCounter with in-test unprotected negative controls proving >= 1 compile without warm-up vs
//     0 compiles after private-device warm-up + between-window Controller::Adopt.
#include "pch.h"
#include <VP-V/tests/VpLutGpuTestSupport.h>
#include <VP-V/modules/colour/display_mapping/ContrastRecoveryWarmup.h>
#include <VP-V/modules/colour/display_mapping/ContrastRecoveryWarmupJob.h>
#include <VP-V/core/ShaderCompileCounter.h>
#include <VP-V/core/WarmupWorkerReaper.h>
#include <VP-V/tests/support/HardwarePrerequisites.h>

#include <libplacebo/cache.h>
#include <libplacebo/colorspace.h>
#include <libplacebo/filters.h>
#include <libplacebo/gamut_mapping.h>
#include <libplacebo/renderer.h>
#include <libplacebo/shaders/colorspace.h>
#include <libplacebo/shaders/custom.h>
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
#include <string>
#include <thread>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace ContrastRecoveryWarmupTestDetail
	{
		// Standard C++14 explicit-instantiation private-member access for white-box CPU controller tests
		// (same pattern as MotionWarmupControllerTestDetail; zero production edits).
		template <class Tag, typename Tag::type Member>
		struct ExposeMember
		{
			friend typename Tag::type MemberOf(Tag) { return Member; }
		};

		struct ActiveWorkerTag
		{
			using type = std::shared_ptr<NlsPipelinePreparation> VpContrastRecoveryWarmup::Controller::*;
			friend type MemberOf(ActiveWorkerTag);
		};

		struct ActiveCancelTag
		{
			using type = std::shared_ptr<std::atomic<bool>> VpContrastRecoveryWarmup::Controller::*;
			friend type MemberOf(ActiveCancelTag);
		};

		struct PublishedTag
		{
			using type = std::shared_ptr<VpContrastRecoveryWarmup::Published> VpContrastRecoveryWarmup::Controller::*;
			friend type MemberOf(PublishedTag);
		};

		template struct ExposeMember<ActiveWorkerTag, &VpContrastRecoveryWarmup::Controller::activeWorker>;
		template struct ExposeMember<ActiveCancelTag, &VpContrastRecoveryWarmup::Controller::activeCancel>;
		template struct ExposeMember<PublishedTag, &VpContrastRecoveryWarmup::Controller::published>;

		inline std::shared_ptr<NlsPipelinePreparation>& ActiveWorkerOf(VpContrastRecoveryWarmup::Controller& c)
		{
			return c.*MemberOf(ActiveWorkerTag{});
		}

		inline std::shared_ptr<std::atomic<bool>>& ActiveCancelOf(VpContrastRecoveryWarmup::Controller& c)
		{
			return c.*MemberOf(ActiveCancelTag{});
		}

		inline std::shared_ptr<VpContrastRecoveryWarmup::Published>& PublishedOf(
			VpContrastRecoveryWarmup::Controller& c)
		{
			return c.*MemberOf(PublishedTag{});
		}

		constexpr std::chrono::milliseconds kWaitBound{ 5000 };
		constexpr std::chrono::milliseconds kGpuWarmBound{ 30000 };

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

		struct OwnedRenderer
		{
			pl_renderer renderer = nullptr;
			OwnedRenderer(pl_log log, pl_gpu gpu)
			{
				renderer = pl_renderer_create(log, gpu);
			}
			~OwnedRenderer()
			{
				pl_renderer_destroy(&renderer);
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

		struct ReaperDrainGuard
		{
			~ReaperDrainGuard()
			{
				VpWarmupReaper::ShutdownReaper(kWaitBound);
			}
		};

		inline std::vector<uint8_t> MakeSyntheticCacheBlob(uint64_t key)
		{
			OwnedCache priv;
			std::vector<unsigned char> payload(64, static_cast<unsigned char>(key & 0xFFu));
			pl_cache_obj obj{};
			obj.key = key;
			obj.data = payload.data();
			obj.size = payload.size();
			pl_cache_set(priv.cache, &obj);
			std::vector<uint8_t> blob(pl_cache_save(priv.cache, nullptr, 0), 0);
			if (!blob.empty())
				blob.resize(pl_cache_save(priv.cache, blob.data(), blob.size()));
			return blob;
		}

		template <class Pred>
		inline bool WaitFor(Pred done, std::chrono::milliseconds bound)
		{
			const auto deadline = std::chrono::steady_clock::now() + bound;
			for (;;)
			{
				if (done())
					return true;
				if (std::chrono::steady_clock::now() >= deadline)
					return false;
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
		}

		inline bool SubmitBounded(NlsPipelinePreparation& worker, const std::string& key, std::function<bool()> fn)
		{
			return WaitFor([&]() { return worker.Submit(key, fn); }, kWaitBound);
		}

		// Pure-CPU stack fixture for BuildContract / Controller::Evaluate tests (zero GPU objects).
		struct SyntheticFrameRig
		{
			SyntheticFrameRig(const SyntheticFrameRig&) = delete;
			SyntheticFrameRig& operator=(const SyntheticFrameRig&) = delete;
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

			SyntheticFrameRig()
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
			}
		};

		struct BlockedJobState
		{
			std::mutex mu;
			std::condition_variable cv;
			bool released = false;
			std::atomic<bool> started{ false };
			std::atomic<bool> finished{ false };
			std::atomic<int> secondRuns{ 0 };

			void Unblock()
			{
				{
					std::lock_guard<std::mutex> lk(mu);
					released = true;
				}
				cv.notify_all();
			}
		};

		struct ReleaseJobGuard
		{
			std::shared_ptr<BlockedJobState> state;
			~ReleaseJobGuard()
			{
				if (state)
					state->Unblock();
			}
		};

		inline unsigned long long RenderCompiles(const ShaderCompileCounter& counter)
		{
			return static_cast<unsigned long long>(counter.Snapshot().renderCompiles);
		}

		inline unsigned long long WorkerCompiles(const ShaderCompileCounter& counter)
		{
			return static_cast<unsigned long long>(counter.Snapshot().workerCompiles);
		}

		inline unsigned long long AmbiguousCompiles(const ShaderCompileCounter& counter)
		{
			return static_cast<unsigned long long>(counter.Snapshot().ambiguousCompiles);
		}

		// Live HDR PQ BT.2020 -> SDR BT.709 downscale rig exercising contrast_recovery 0 <-> >0 crossings.
		struct HdrDownscaleSurface
		{
			pl_gpu gpu = nullptr;
			pl_tex luma = nullptr;
			pl_tex chroma = nullptr;
			pl_tex targetTex = nullptr;
			pl_frame source{};
			pl_frame target{};

			bool Create(pl_gpu g)
			{
				gpu = g;
				const auto sampleCaps = static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR);
				const pl_fmt r16 = pl_find_fmt(gpu, PL_FMT_UNORM, 1, 16, 16, sampleCaps);
				const pl_fmt rg16 = pl_find_fmt(gpu, PL_FMT_UNORM, 2, 16, 16, sampleCaps);
				const auto targetCaps = static_cast<enum pl_fmt_caps>(
					PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE | PL_FMT_CAP_BLITTABLE);
				const pl_fmt rgba8 = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 8, 8, targetCaps);
				if (!r16 || !rg16 || !rgba8)
					return false;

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
				std::vector<uint16_t> chromaData(static_cast<size_t>(srcW / 2) * srcH * 2,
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
					return false;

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

			~HdrDownscaleSurface()
			{
				if (gpu)
				{
					pl_tex_destroy(gpu, &luma);
					pl_tex_destroy(gpu, &chroma);
					pl_tex_destroy(gpu, &targetTex);
				}
			}
		};

		inline pl_color_map_params MakeHdrColorMap(float recovery)
		{
			pl_color_map_params cm = pl_color_map_default_params;
			cm.tone_mapping_function = &pl_tone_map_bt2446a;
			cm.gamut_mapping = &pl_gamut_map_perceptual;
			cm.contrast_recovery = recovery;
			return cm;
		}

		inline pl_render_params MakeHdrRenderParams(pl_color_map_params& cm)
		{
			pl_render_params params = pl_render_default_params;
			params.color_map_params = &cm;
			params.downscaler = &pl_filter_hermite;
			params.dither_params = nullptr;
			params.error_diffusion = nullptr;
			params.peak_detect_params = nullptr;
			params.dynamic_constants = true;
			return params;
		}

		inline pl_hook_res PreOutputPassthroughBarrier(void*, const pl_hook_params*)
		{
			pl_hook_res none{};
			none.output = PL_HOOK_SIG_NONE;
			return none;
		}

		inline pl_hook MakePreOutputTexBarrier()
		{
			pl_hook h{};
			h.stages = PL_HOOK_PRE_OUTPUT;
			h.input = PL_HOOK_SIG_TEX;
			h.signature = 0x5445535450524530ull;
			h.hook = &PreOutputPassthroughBarrier;
			return h;
		}

		inline unsigned long long RenderFrameCounted(pl_gpu gpu, pl_renderer renderer, pl_cache cache,
			ShaderCompileCounter& counter, const pl_frame& source, const pl_frame& target,
			const pl_render_params& params, uint64_t seq)
		{
			pl_frame dst = target;
			const unsigned long long before = RenderCompiles(counter);
			counter.FrameBegin(cache);
			const bool ok = pl_render_image(renderer, &source, &dst, &params);
			pl_gpu_finish(gpu);
			counter.FrameEnd(cache, seq);
			Assert::IsTrue(ok, L"pl_render_image must succeed during contrast-recovery crossing test");
			return RenderCompiles(counter) - before;
		}

		inline void VerifyCrossingWithNegativeControl(TargetLutGpuFixture& fixture,
			float initialRecovery, float crossedRecovery, bool withLiveHooks, const std::wstring& tag)
		{
			ReaperDrainGuard reaperDrain;
			pl_gpu gpu = fixture.Gpu();
			HdrDownscaleSurface surf;
			Assert::IsTrue(surf.Create(gpu), L"precondition: HDR downscale surface creation failed");

			pl_hook preOutBarrier = MakePreOutputTexBarrier();
			OutputEncodingRepair::Hook repairHook;
			repairHook.SetTarget(surf.target.repr);
			std::vector<const pl_hook*> liveHooks;
			if (withLiveHooks)
			{
				liveHooks.push_back(&preOutBarrier);
				if (const pl_hook* rh = repairHook.Get())
					liveHooks.push_back(rh);
			}
			const pl_hook* const* hookPtr = liveHooks.empty() ? nullptr : liveHooks.data();
			const int hookCount = static_cast<int>(liveHooks.size());
			const pl_hook* repairPtr = withLiveHooks ? repairHook.Get() : nullptr;

			// Negative control (UNPROTECTED): warm initial polarity on fresh renderer + fresh cache,
			// then flip directly to crossed polarity WITHOUT VpContrastRecoveryWarmup.
			{
				OwnedCache coldCache;
				AttachCache attach(gpu, coldCache.cache);
				OwnedRenderer coldRenderer(fixture.Log(), gpu);
				Assert::IsNotNull(coldRenderer.renderer);
				ShaderCompileCounter coldCounter;

				pl_color_map_params cm1 = MakeHdrColorMap(initialRecovery);
				pl_render_params p1 = MakeHdrRenderParams(cm1);
				p1.hooks = hookPtr;
				p1.num_hooks = hookCount;
				const unsigned long long frame1Delta = RenderFrameCounted(
					gpu, coldRenderer.renderer, coldCache.cache, coldCounter, surf.source, surf.target, p1, 1);
				Assert::IsTrue(frame1Delta >= 1,
					(tag + L" negative control precondition: Frame 1 must compile initial polarity").c_str());

				const int objsBeforeFlip = pl_cache_objects(coldCache.cache);
				pl_color_map_params cm2 = MakeHdrColorMap(crossedRecovery);
				pl_render_params p2 = MakeHdrRenderParams(cm2);
				p2.hooks = hookPtr;
				p2.num_hooks = hookCount;
				const unsigned long long frame2Delta = RenderFrameCounted(
					gpu, coldRenderer.renderer, coldCache.cache, coldCounter, surf.source, surf.target, p2, 2);

				Assert::IsTrue(frame2Delta >= 1,
					(tag + L" negative control: unprotected polarity flip must trigger >= 1 render compile").c_str());
				Assert::IsTrue(pl_cache_objects(coldCache.cache) > objsBeforeFlip,
					(tag + L" negative control: unprotected flip must grow pl_cache").c_str());
			}

			// Protected leg: same inputs, driven through VpContrastRecoveryWarmup::Controller + private-device Job
			// + between-window Controller::Adopt.
			{
				OwnedCache mainCache;
				AttachCache attach(gpu, mainCache.cache);
				OwnedRenderer mainRenderer(fixture.Log(), gpu);
				Assert::IsNotNull(mainRenderer.renderer);
				ShaderCompileCounter counter;
				VpContrastRecoveryWarmup::Controller controller;

				// Frame 1: initial polarity establishes baseline and warms main cache.
				pl_color_map_params cm1 = MakeHdrColorMap(initialRecovery);
				pl_render_params p1 = MakeHdrRenderParams(cm1);
				p1.hooks = hookPtr;
				p1.num_hooks = hookCount;
				const VpContrastRecoveryWarmup::Context ctx1{
					surf.source, surf.target, p1, fixture.Device(), mainCache.cache, true, false
				};
				const bool initActive = initialRecovery > 0.0f;
				const auto baseOut = controller.Evaluate(1, initialRecovery, ctx1, [&]() {
					return VpContrastRecoveryWarmup::BuildContract(
						1, surf.source, surf.target, p1, hookPtr, hookCount, repairPtr, initActive, false);
				});
				Assert::IsFalse(baseOut.hold, (tag + L": initial frame must not hold").c_str());
				const unsigned long long frame1Delta = RenderFrameCounted(
					gpu, mainRenderer.renderer, mainCache.cache, counter, surf.source, surf.target, p1, 1);
				Assert::IsTrue(frame1Delta >= 1,
					(tag + L" protected precondition: Frame 1 compiles initial polarity").c_str());

				// Request polarity flip: controller submits private-device job and holds at initial polarity.
				pl_color_map_params cm2 = MakeHdrColorMap(crossedRecovery);
				pl_render_params p2 = MakeHdrRenderParams(cm2);
				p2.hooks = hookPtr;
				p2.num_hooks = hookCount;
				const VpContrastRecoveryWarmup::Context ctx2{
					surf.source, surf.target, p2, fixture.Device(), mainCache.cache, true, false
				};
				const bool targetActive = crossedRecovery > 0.0f;
				auto makeCrossContract = [&]() {
					return VpContrastRecoveryWarmup::BuildContract(
						1, surf.source, surf.target, p2, hookPtr, hookCount, repairPtr, targetActive, false);
				};
				const auto heldOut = controller.Evaluate(1, crossedRecovery, ctx2, makeCrossContract);
				Assert::IsTrue(heldOut.hold, (tag + L": crossing must hold while private warm-up compiles").c_str());
				Assert::AreEqual(initialRecovery, heldOut.heldRecovery,
					(tag + L": heldRecovery must stay on prior polarity").c_str());
				Assert::IsTrue(controller.Pending(), (tag + L": controller must report Pending while warming").c_str());
				Assert::IsTrue(heldOut.fallback.engaged,
					(tag + L": hold must visibly engage contrast recovery warm-up fallback").c_str());

				// Wait (bounded) for private-device worker to finish and adopt blob BETWEEN frame windows.
				const unsigned long long renderBeforeAdopt = RenderCompiles(counter);
				const unsigned long long workerBeforeAdopt = WorkerCompiles(counter);
				int adopted = 0;
				const bool gotBlob = WaitFor([&]() {
					adopted = controller.Adopt(counter, mainCache.cache);
					return adopted > 0;
				}, kGpuWarmBound);
				Assert::IsTrue(gotBlob, (tag + L": private-device warm-up must publish and adopt a blob").c_str());
				Assert::IsTrue(WorkerCompiles(counter) > workerBeforeAdopt,
					(tag + L": adopted shaders must be counted as worker compiles").c_str());
				Assert::AreEqual(renderBeforeAdopt, RenderCompiles(counter),
					(tag + L": between-window adoption must never count as a render compile").c_str());
				Assert::AreEqual(0ull, AmbiguousCompiles(counter),
					(tag + L": between-window adoption must never be ambiguous").c_str());

				// Re-evaluate after adoption: hold releases cleanly.
				const auto readyOut = controller.Evaluate(1, crossedRecovery, ctx2, makeCrossContract);
				Assert::IsFalse(readyOut.hold, (tag + L": hold must release once adopted").c_str());
				Assert::IsFalse(controller.Pending(), (tag + L": Pending must clear once ready").c_str());
				Assert::IsFalse(readyOut.fallback.engaged, (tag + L": fallback must release once ready").c_str());

				// Frame 2: render crossed polarity on main device -> MUST record 0 render compiles!
				const int objectsBeforeFrame2 = pl_cache_objects(mainCache.cache);
				const unsigned long long frame2Delta = RenderFrameCounted(
					gpu, mainRenderer.renderer, mainCache.cache, counter, surf.source, surf.target, p2, 2);
				controller.Stop();

				Assert::AreEqual(0ull, frame2Delta,
					(tag + L" protected: Frame 2 after warm-up + Adopt must record 0 render compiles").c_str());
				Assert::AreEqual(0ull, AmbiguousCompiles(counter),
					(tag + L" protected: Frame 2 must record 0 ambiguous compiles").c_str());
				Assert::AreEqual(objectsBeforeFrame2, pl_cache_objects(mainCache.cache),
					(tag + L" protected: main pl_cache must not grow on Frame 2").c_str());
			}
		}
	}

	TEST_CLASS(ContrastRecoveryWarmupCpuTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(PolarityCrossingHoldsUntilAdoptedAndSamePolarityStaysSteady)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(PolarityCrossingHoldsUntilAdoptedAndSamePolarityStaysSteady)
		{
			using namespace ContrastRecoveryWarmupTestDetail;
			ReaperDrainGuard reaperDrain;
			SyntheticFrameRig rig;
			rig.params.dynamic_constants = true;
			OwnedCache shared;
			ShaderCompileCounter counter;
			VpContrastRecoveryWarmup::Controller controller;

			const VpContrastRecoveryWarmup::Context ctx{
				rig.source, rig.target, rig.params, nullptr, shared.cache, true, false
			};
			int makeContractCalls = 0;

			// Frame 1: baseline polarity (> 0) sets prior polarity without holding or building a contract.
			const auto baseOut = controller.Evaluate(1, 0.3f, ctx, [&]() {
				++makeContractCalls;
				return VpContrastRecoveryWarmup::BuildContract(
					1, rig.source, rig.target, rig.params, nullptr, 0, nullptr, true, false);
			});
			Assert::IsFalse(baseOut.hold, L"first frame establishes baseline without holding");
			Assert::IsFalse(controller.Pending());
			Assert::AreEqual(0, makeContractCalls, L"baseline frame must not allocate/build contract");

			// Negative control (exact same controller & inputs): same-polarity change 0.3 -> 0.2 does NOT
			// trigger warm-up, does NOT invoke makeContract, and does NOT hold.
			const auto samePolOut = controller.Evaluate(1, 0.2f, ctx, [&]() {
				++makeContractCalls;
				return VpContrastRecoveryWarmup::BuildContract(
					1, rig.source, rig.target, rig.params, nullptr, 0, nullptr, true, false);
			});
			Assert::IsFalse(samePolOut.hold, L"negative control: 0.3 -> 0.2 same-polarity must not hold");
			Assert::IsFalse(controller.Pending(), L"negative control: 0.3 -> 0.2 must not be pending");
			Assert::AreEqual(0, makeContractCalls, L"negative control: same-polarity change must not build contract");

			// Crossing 0.2 -> 0.0: pre-install a controlled worker job for keyOff so Lookup sees Pending
			// without touching D3D11, then publish a real CPU pl_cache blob on release.
			const VpContrastRecoveryWarmup::Contract offContract = VpContrastRecoveryWarmup::BuildContract(
				1, rig.source, rig.target, rig.params, nullptr, 0, nullptr, false, false);
			const std::string offKey = VpContrastRecoveryWarmup::MakeKey(offContract);
			Assert::IsFalse(offKey.empty());

			auto worker = std::make_shared<NlsPipelinePreparation>();
			ActiveWorkerOf(controller) = worker;
			auto pub = PublishedOf(controller);

			auto offJob = std::make_shared<BlockedJobState>();
			ReleaseJobGuard releaseOff{ offJob };
			Assert::IsTrue(SubmitBounded(*worker, offKey, [offJob, pub, offKey]() {
				offJob->started.store(true, std::memory_order_release);
				std::unique_lock<std::mutex> lk(offJob->mu);
				offJob->cv.wait_for(lk, kWaitBound, [&]() { return offJob->released; });
				std::vector<uint8_t> blob = MakeSyntheticCacheBlob(0xC001ull);
				{
					std::lock_guard<std::mutex> plk(pub->mutex);
					pub->blobs[offKey] = std::move(blob);
					pub->any.store(true, std::memory_order_release);
				}
				offJob->finished.store(true, std::memory_order_release);
				return true;
			}), L"precondition: submit off-polarity job");
			Assert::IsTrue(WaitFor([&]() { return offJob->started.load(std::memory_order_acquire); }, kWaitBound));

			// While Pending: Evaluate holds at prior positive recovery (0.2f) and engages fallback visibly.
			const auto heldOff = controller.Evaluate(1, 0.0f, ctx, [&]() {
				++makeContractCalls;
				return offContract;
			});
			Assert::IsTrue(heldOff.hold, L"0.2 -> 0.0 crossing must hold while pending");
			Assert::AreEqual(0.2f, heldOff.heldRecovery, L"heldRecovery must remain at prior positive value (0.2f)");
			Assert::IsTrue(controller.Pending());
			Assert::IsTrue(heldOff.fallbackChanged);
			Assert::IsTrue(heldOff.fallback.engaged);
			Assert::AreEqual(std::string("contrast recovery warm-up"), heldOff.fallback.id);
			Assert::AreEqual(1, makeContractCalls);

			// Worker completes and publishes blob, but BEFORE Adopt it MUST STILL HOLD (Ready only after Adopt).
			offJob->Unblock();
			Assert::IsTrue(WaitFor([&]() {
				return worker->Get(offKey) == NlsPipelinePreparation::Status::Ready;
			}, kWaitBound));
			const auto preAdoptOff = controller.Evaluate(1, 0.0f, ctx, [&]() {
				++makeContractCalls;
				return offContract;
			});
			Assert::IsTrue(preAdoptOff.hold, L"crossing must keep holding until Adopt loads blob into shared cache");
			Assert::AreEqual(0.2f, preAdoptOff.heldRecovery);

			// Adopt between frame windows -> transitions to Ready -> hold releases.
			const int adoptedOff = controller.Adopt(counter, shared.cache);
			Assert::IsTrue(adoptedOff >= 1, L"Adopt must load the published blob into shared pl_cache");
			Assert::IsTrue(WorkerCompiles(counter) >= 1, L"adopted blob counts as worker compile");
			Assert::AreEqual(0ull, RenderCompiles(counter), L"Adopt never counts as render compile");

			const auto readyOff = controller.Evaluate(1, 0.0f, ctx, [&]() {
				++makeContractCalls;
				return offContract;
			});
			Assert::IsFalse(readyOff.hold, L"crossing must release once adopted");
			Assert::IsFalse(controller.Pending());
			Assert::IsTrue(readyOff.fallbackChanged);
			Assert::IsFalse(readyOff.fallback.engaged, L"fallback must release once ready");

			// Subsequent steady frames at 0.0f: no hold, zero new contract builds, zero submits.
			const int callsAfterReadyOff = makeContractCalls;
			const auto steadyOff = controller.Evaluate(1, 0.0f, ctx, [&]() {
				++makeContractCalls;
				return offContract;
			});
			Assert::IsFalse(steadyOff.hold, L"subsequent 0.0f frame stays steady without holding");
			Assert::AreEqual(callsAfterReadyOff, makeContractCalls, L"steady frame must not re-build contract");

			// Reverse crossing 0.0 -> 0.3: holds at 0.0f while Pending, releases on Adopt, then stays steady.
			const VpContrastRecoveryWarmup::Contract onContract = VpContrastRecoveryWarmup::BuildContract(
				1, rig.source, rig.target, rig.params, nullptr, 0, nullptr, true, false);
			const std::string onKey = VpContrastRecoveryWarmup::MakeKey(onContract);
			Assert::AreNotEqual(offKey, onKey, L"opposite polarities must produce distinct keys");

			auto onJob = std::make_shared<BlockedJobState>();
			ReleaseJobGuard releaseOn{ onJob };
			Assert::IsTrue(SubmitBounded(*worker, onKey, [onJob, pub, onKey]() {
				onJob->started.store(true, std::memory_order_release);
				std::unique_lock<std::mutex> lk(onJob->mu);
				onJob->cv.wait_for(lk, kWaitBound, [&]() { return onJob->released; });
				std::vector<uint8_t> blob = MakeSyntheticCacheBlob(0xC002ull);
				{
					std::lock_guard<std::mutex> plk(pub->mutex);
					pub->blobs[onKey] = std::move(blob);
					pub->any.store(true, std::memory_order_release);
				}
				onJob->finished.store(true, std::memory_order_release);
				return true;
			}), L"precondition: submit on-polarity job");
			Assert::IsTrue(WaitFor([&]() { return onJob->started.load(std::memory_order_acquire); }, kWaitBound));

			const auto heldOn = controller.Evaluate(1, 0.3f, ctx, [&]() {
				++makeContractCalls;
				return onContract;
			});
			Assert::IsTrue(heldOn.hold, L"0.0 -> 0.3 crossing must hold while pending");
			Assert::AreEqual(0.0f, heldOn.heldRecovery, L"heldRecovery must stay at 0.0f during 0.0 -> 0.3 hold");
			Assert::IsTrue(controller.Pending());
			Assert::IsTrue(heldOn.fallback.engaged);

			onJob->Unblock();
			Assert::IsTrue(WaitFor([&]() {
				return worker->Get(onKey) == NlsPipelinePreparation::Status::Ready;
			}, kWaitBound));
			Assert::IsTrue(controller.Adopt(counter, shared.cache) >= 1);

			const auto readyOn = controller.Evaluate(1, 0.3f, ctx, [&]() {
				++makeContractCalls;
				return onContract;
			});
			Assert::IsFalse(readyOn.hold, L"0.0 -> 0.3 crossing releases on adoption");
			Assert::IsFalse(controller.Pending());
			Assert::IsFalse(readyOn.fallback.engaged);

			const int callsAfterReadyOn = makeContractCalls;
			const auto steadyOn = controller.Evaluate(1, 0.3f, ctx, [&]() {
				++makeContractCalls;
				return onContract;
			});
			Assert::IsFalse(steadyOn.hold, L"subsequent 0.3f frame stays steady");
			Assert::AreEqual(callsAfterReadyOn, makeContractCalls, L"steady 0.3f frame must not re-submit");
			controller.Stop();
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(HoldBudgetTimeoutFailureAndCacheOffBypassVisibly)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(HoldBudgetTimeoutFailureAndCacheOffBypassVisibly)
		{
			using namespace ContrastRecoveryWarmupTestDetail;
			ReaperDrainGuard reaperDrain;

			// Negative control on Gate: wanted == false never holds, never submits, never engages fallback.
			{
				VpContrastRecoveryWarmup::Gate gate;
				const VpContrastRecoveryWarmup::Step idle = gate.Evaluate(
					false, "k-off", "contrast recovery off", VpContrastRecoveryWarmup::Status::Missing, 1.0);
				Assert::IsTrue(idle.allow);
				Assert::IsFalse(idle.submit);
				Assert::IsFalse(idle.pending);
				Assert::IsFalse(idle.bypass);
				Assert::IsTrue(idle.status.empty());
				const FallbackCatalog::Decision dec = VpContrastRecoveryWarmup::FallbackDecision(idle.status);
				Assert::IsFalse(dec.engaged);
				Assert::AreEqual(std::string("contrast recovery warm-up"), dec.id);
			}

			// Hold budget expiry (kHoldBudgetSeconds): holds strictly within budget, then releases with
			// visible bypass status and engaged FallbackDecision (never silent).
			{
				VpContrastRecoveryWarmup::Gate gate;
				const double t0 = 10.0;
				const double budget = VpContrastRecoveryWarmup::Gate::kHoldBudgetSeconds;
				VpContrastRecoveryWarmup::Step step = gate.Evaluate(
					true, "k-budget", "contrast recovery off", VpContrastRecoveryWarmup::Status::Missing, t0);
				Assert::IsFalse(step.allow, L"initial crossing must hold");
				Assert::IsTrue(step.submit);
				Assert::IsTrue(step.pending);
				Assert::IsFalse(step.status.empty());
				Assert::IsTrue(VpContrastRecoveryWarmup::FallbackDecision(step.status).engaged);

				bool releasedWithoutBypass = false;
				for (double t = t0 + 1.0; t < t0 + budget; t += 1.0)
				{
					step = gate.Evaluate(
						true, "k-budget", "contrast recovery off", VpContrastRecoveryWarmup::Status::Pending, t);
					if (step.allow && !step.bypass)
						releasedWithoutBypass = true;
				}
				Assert::IsFalse(releasedWithoutBypass, L"must never release as warmed before Ready");

				step = gate.Evaluate(true, "k-budget", "contrast recovery off",
					VpContrastRecoveryWarmup::Status::Pending, t0 + budget + 1.0);
				Assert::IsTrue(step.allow, L"hold budget expiry must release the hold");
				Assert::IsTrue(step.bypass, L"budget expiry must be flagged as bypass");
				Assert::IsFalse(step.status.empty(), L"budget bypass must surface non-empty status");
				const FallbackCatalog::Decision fb = VpContrastRecoveryWarmup::FallbackDecision(step.status);
				Assert::IsTrue(fb.engaged, L"budget bypass must stay visible in FallbackDecision");
				Assert::AreEqual(std::string("contrast recovery warm-up"), fb.id);
				Assert::AreEqual(step.status, fb.reason);
			}

			// Repeated worker failures up to kMaxFailures: holds and retries, then releases with visible bypass.
			{
				VpContrastRecoveryWarmup::Gate gate;
				double t = 50.0;
				VpContrastRecoveryWarmup::Step step = gate.Evaluate(
					true, "k-fail", "contrast recovery on", VpContrastRecoveryWarmup::Status::Missing, t);
				Assert::IsFalse(step.allow);

				int failSubmits = 0;
				for (int i = 0; i < 600 && !step.allow; ++i)
				{
					t += 1.0;
					step = gate.Evaluate(
						true, "k-fail", "contrast recovery on", VpContrastRecoveryWarmup::Status::Failed, t);
					if (step.submit)
						++failSubmits;
				}
				Assert::IsTrue(failSubmits >= 1, L"failure path must retry before giving up");
				Assert::IsTrue(step.allow, L"kMaxFailures must release hold so contrast recovery is never stuck");
				Assert::IsTrue(step.bypass, L"kMaxFailures release must be flagged as bypass");
				Assert::IsFalse(step.status.empty(), L"failure bypass must not be silent");
				const FallbackCatalog::Decision fb = VpContrastRecoveryWarmup::FallbackDecision(step.status);
				Assert::IsTrue(fb.engaged, L"failure bypass must surface engaged FallbackDecision");
				Assert::AreEqual(std::string("contrast recovery warm-up"), fb.id);
			}

			// Cache-off visible bypass on Controller::Evaluate vs negative control with cacheEnabled == true.
			{
				SyntheticFrameRig rig;
				OwnedCache shared;
				VpContrastRecoveryWarmup::Controller cacheOffCtrl;
				const VpContrastRecoveryWarmup::Context ctxOff{
					rig.source, rig.target, rig.params, nullptr, shared.cache, false, false
				};
				const auto base = cacheOffCtrl.Evaluate(1, 0.3f, ctxOff, [&]() {
					return VpContrastRecoveryWarmup::BuildContract(
						1, rig.source, rig.target, rig.params, nullptr, 0, nullptr, true, false);
				});
				Assert::IsFalse(base.hold);

				const auto bypass = cacheOffCtrl.Evaluate(1, 0.0f, ctxOff, [&]() {
					return VpContrastRecoveryWarmup::BuildContract(
						1, rig.source, rig.target, rig.params, nullptr, 0, nullptr, false, false);
				});
				Assert::IsFalse(bypass.hold, L"cache-off must release hold immediately");
				Assert::IsFalse(cacheOffCtrl.Pending(), L"cache-off must not submit or stay pending");
				Assert::IsTrue(bypass.fallbackChanged, L"cache-off bypass must publish fallback change");
				Assert::IsTrue(bypass.fallback.engaged, L"cache-off bypass must be visible (not silent)");
				Assert::IsFalse(bypass.fallback.reason.empty());
				Assert::AreEqual(std::string("contrast recovery warm-up"), bypass.fallback.id);

				// Negative control: exact same crossing with cacheEnabled == true and Pending job MUST hold.
				VpContrastRecoveryWarmup::Controller cacheOnCtrl;
				const VpContrastRecoveryWarmup::Contract offC = VpContrastRecoveryWarmup::BuildContract(
					1, rig.source, rig.target, rig.params, nullptr, 0, nullptr, false, false);
				const std::string offKey = VpContrastRecoveryWarmup::MakeKey(offC);
				auto worker = std::make_shared<NlsPipelinePreparation>();
				ActiveWorkerOf(cacheOnCtrl) = worker;
				auto blk = std::make_shared<BlockedJobState>();
				ReleaseJobGuard rel{ blk };
				Assert::IsTrue(SubmitBounded(*worker, offKey, [blk]() {
					blk->started.store(true, std::memory_order_release);
					std::unique_lock<std::mutex> lk(blk->mu);
					blk->cv.wait_for(lk, kWaitBound, [&]() { return blk->released; });
					return true;
				}));
				Assert::IsTrue(WaitFor([&]() { return blk->started.load(std::memory_order_acquire); }, kWaitBound));
				const VpContrastRecoveryWarmup::Context ctxOn{
					rig.source, rig.target, rig.params, nullptr, shared.cache, true, false
				};
				cacheOnCtrl.Evaluate(1, 0.3f, ctxOn, [&]() { return offC; });
				const auto held = cacheOnCtrl.Evaluate(1, 0.0f, ctxOn, [&]() { return offC; });
				Assert::IsTrue(held.hold, L"negative control: cacheEnabled=true holds on same crossing");
				cacheOnCtrl.Stop();
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(ContractKeyTracksShaderFieldsAndIgnoresDynamicFields)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ContractKeyTracksShaderFieldsAndIgnoresDynamicFields)
		{
			using namespace ContrastRecoveryWarmupTestDetail;
			SyntheticFrameRig baseRig;
			const VpContrastRecoveryWarmup::Contract base = VpContrastRecoveryWarmup::BuildContract(
				1, baseRig.source, baseRig.target, baseRig.params, nullptr, 0, nullptr, false, false);
			const std::string baseKey = VpContrastRecoveryWarmup::MakeKey(base);
			const unsigned long long baseSig = VpContrastRecoveryWarmup::Signature(base);
			Assert::IsFalse(baseKey.empty(), L"valid contract must produce non-empty key");
			Assert::AreNotEqual(0ull, baseSig, L"valid contract must produce non-zero signature");

			auto assertChanges = [&](const wchar_t* axis, const VpContrastRecoveryWarmup::Contract& other) {
				const std::string key = VpContrastRecoveryWarmup::MakeKey(other);
				const unsigned long long sig = VpContrastRecoveryWarmup::Signature(other);
				Assert::IsFalse(key.empty(), axis);
				Assert::AreNotEqual(baseKey, key, axis);
				Assert::AreNotEqual(baseSig, sig, axis);
			};

			// 1. Target polarity (false vs true)
			assertChanges(L"targetActive must change key", VpContrastRecoveryWarmup::BuildContract(
				1, baseRig.source, baseRig.target, baseRig.params, nullptr, 0, nullptr, true, false));

			// 2. Source plane format
			{
				SyntheticFrameRig r;
				r.lumaFmt.name = "r8";
				assertChanges(L"source format must change key", VpContrastRecoveryWarmup::BuildContract(
					1, r.source, r.target, r.params, nullptr, 0, nullptr, false, false));
			}

			// 3. Target plane format
			{
				SyntheticFrameRig r;
				r.targetFmt.name = "rgba16f";
				assertChanges(L"target format must change key", VpContrastRecoveryWarmup::BuildContract(
					1, r.source, r.target, r.params, nullptr, 0, nullptr, false, false));
			}

			// 4. Downscaler
			{
				SyntheticFrameRig r;
				r.params.downscaler = &pl_filter_mitchell;
				assertChanges(L"downscaler must change key", VpContrastRecoveryWarmup::BuildContract(
					1, r.source, r.target, r.params, nullptr, 0, nullptr, false, false));
			}

			// 5. Upscaler
			{
				SyntheticFrameRig r;
				r.params.upscaler = &pl_filter_spline36;
				assertChanges(L"upscaler must change key", VpContrastRecoveryWarmup::BuildContract(
					1, r.source, r.target, r.params, nullptr, 0, nullptr, false, false));
			}

			// 6. tone_mapping_function
			{
				SyntheticFrameRig r;
				r.colorMap.tone_mapping_function = &pl_tone_map_spline;
				assertChanges(L"tone_mapping_function must change key", VpContrastRecoveryWarmup::BuildContract(
					1, r.source, r.target, r.params, nullptr, 0, nullptr, false, false));
			}

			// 7. gamut_mapping
			{
				SyntheticFrameRig r;
				r.colorMap.gamut_mapping = &pl_gamut_map_clip;
				assertChanges(L"gamut_mapping must change key", VpContrastRecoveryWarmup::BuildContract(
					1, r.source, r.target, r.params, nullptr, 0, nullptr, false, false));
			}

			// 8. hookBarrierStages (PL_HOOK_SIG_TEX at PL_HOOK_PRE_OUTPUT)
			{
				SyntheticFrameRig r;
				pl_hook barrier{};
				barrier.stages = PL_HOOK_PRE_OUTPUT;
				barrier.input = PL_HOOK_SIG_TEX;
				barrier.signature = 0x12345678ull;
				const pl_hook* hooks[1] = { &barrier };
				const VpContrastRecoveryWarmup::Contract c = VpContrastRecoveryWarmup::BuildContract(
					1, r.source, r.target, r.params, hooks, 1, nullptr, false, false);
				Assert::AreNotEqual(0u, c.hookBarrierStages, L"PRE_OUTPUT TEX hook must set hookBarrierStages");
				assertChanges(L"hookBarrierStages must change key", c);
			}

			// 9. hasEncodingRepair (real OutputEncodingRepair::Hook uses PL_HOOK_SIG_TEX at PL_HOOK_OUTPUT)
			{
				SyntheticFrameRig r;
				pl_hook repair{};
				repair.stages = PL_HOOK_OUTPUT;
				repair.input = PL_HOOK_SIG_TEX;
				repair.signature = OutputEncodingRepair::kSignature;
				const pl_hook* hooks[1] = { &repair };
				const VpContrastRecoveryWarmup::Contract c = VpContrastRecoveryWarmup::BuildContract(
					1, r.source, r.target, r.params, hooks, 1, &repair, false, false);
				Assert::IsTrue(c.hasEncodingRepair, L"repair hook must set hasEncodingRepair");
				Assert::IsTrue((c.hookBarrierStages & static_cast<unsigned int>(PL_HOOK_OUTPUT)) != 0,
					L"PL_HOOK_SIG_TEX repair hook must also record PL_HOOK_OUTPUT barrier stage");
				assertChanges(L"hasEncodingRepair must change key", c);
			}

			// 10. contrast_smoothness (gates feature pyramid at <= 1.0 and sets SAMPLER_LOWPASS dimensions)
			{
				Assert::IsTrue(VpContrastRecoveryWarmup::EffectiveContrastRecoveryActive(0.3f, 3.5f));
				Assert::IsFalse(VpContrastRecoveryWarmup::EffectiveContrastRecoveryActive(0.3f, 1.0f));
				Assert::IsFalse(VpContrastRecoveryWarmup::EffectiveContrastRecoveryActive(0.0f, 3.5f));
				SyntheticFrameRig r;
				r.colorMap.contrast_smoothness = 6.0f;
				assertChanges(L"contrast_smoothness must change key", VpContrastRecoveryWarmup::BuildContract(
					1, r.source, r.target, r.params, nullptr, 0, nullptr, false, false));
			}

			// 11. dynamic_constants == false vs true with targetActive == true:
			//     when !dynamic_constants, contrast_recovery is baked into GLSL so 0.3 vs 0.2 changes the key;
			//     when dynamic_constants == true, 0.3 vs 0.2 share the same key.
			{
				SyntheticFrameRig staticA;
				staticA.params.dynamic_constants = false;
				staticA.colorMap.contrast_recovery = 0.3f;
				SyntheticFrameRig staticB;
				staticB.params.dynamic_constants = false;
				staticB.colorMap.contrast_recovery = 0.2f;
				const VpContrastRecoveryWarmup::Contract cStaticA = VpContrastRecoveryWarmup::BuildContract(
					1, staticA.source, staticA.target, staticA.params, nullptr, 0, nullptr, true, false);
				const VpContrastRecoveryWarmup::Contract cStaticB = VpContrastRecoveryWarmup::BuildContract(
					1, staticB.source, staticB.target, staticB.params, nullptr, 0, nullptr, true, false);
				Assert::AreNotEqual(VpContrastRecoveryWarmup::MakeKey(cStaticA),
					VpContrastRecoveryWarmup::MakeKey(cStaticB),
					L"when dynamic_constants=false and targetActive=true, 0.3 vs 0.2 must change key");

				SyntheticFrameRig dynA;
				dynA.params.dynamic_constants = true;
				dynA.colorMap.contrast_recovery = 0.3f;
				SyntheticFrameRig dynB;
				dynB.params.dynamic_constants = true;
				dynB.colorMap.contrast_recovery = 0.2f;
				const VpContrastRecoveryWarmup::Contract cDynA = VpContrastRecoveryWarmup::BuildContract(
					1, dynA.source, dynA.target, dynA.params, nullptr, 0, nullptr, true, false);
				const VpContrastRecoveryWarmup::Contract cDynB = VpContrastRecoveryWarmup::BuildContract(
					1, dynB.source, dynB.target, dynB.params, nullptr, 0, nullptr, true, false);
				Assert::AreEqual(VpContrastRecoveryWarmup::MakeKey(cDynA),
					VpContrastRecoveryWarmup::MakeKey(cDynB),
					L"when dynamic_constants=true and targetActive=true, 0.3 vs 0.2 must share key");
				Assert::AreNotEqual(VpContrastRecoveryWarmup::MakeKey(cStaticA),
					VpContrastRecoveryWarmup::MakeKey(cDynA),
					L"toggling dynamic_constants must change key");
			}

			// 12. colorHookStages & hasExtendedRangeRestore (twinned ExtendedRange vs untwinned color hook)
			{
				SyntheticFrameRig r;
				pl_hook erHook{};
				erHook.stages = PL_HOOK_PRE_OUTPUT;
				erHook.input = PL_HOOK_SIG_COLOR;
				erHook.signature = 0x5650585252535452ull;
				const pl_hook* erHooks[1] = { &erHook };
				const VpContrastRecoveryWarmup::Contract cEr = VpContrastRecoveryWarmup::BuildContract(
					1, r.source, r.target, r.params, erHooks, 1, nullptr, false, false);
				Assert::IsTrue(cEr.hasExtendedRangeRestore,
					L"ExtendedRange restore signature must set hasExtendedRangeRestore");
				Assert::AreNotEqual(0u, cEr.colorHookStages, L"PL_HOOK_SIG_COLOR must set colorHookStages");
				Assert::IsFalse(cEr.hasUntwinnedColorHook,
					L"ExtendedRange restore is twinned and must not flag hasUntwinnedColorHook");
				assertChanges(L"hasExtendedRangeRestore must change key", cEr);

				pl_hook customColorHook{};
				customColorHook.stages = PL_HOOK_SCALED;
				customColorHook.input = PL_HOOK_SIG_COLOR;
				customColorHook.signature = 0xABCD1234ull;
				const pl_hook* customHooks[1] = { &customColorHook };
				const VpContrastRecoveryWarmup::Contract cCustom = VpContrastRecoveryWarmup::BuildContract(
					1, r.source, r.target, r.params, customHooks, 1, nullptr, false, false);
				Assert::IsFalse(cCustom.hasExtendedRangeRestore);
				Assert::AreNotEqual(0u, cCustom.colorHookStages);
				Assert::IsTrue(cCustom.hasUntwinnedColorHook,
					L"untwinned PL_HOOK_SIG_COLOR hook must flag hasUntwinnedColorHook");
				assertChanges(L"untwinned colorHookStages must change key", cCustom);
				Assert::AreNotEqual(VpContrastRecoveryWarmup::MakeKey(cEr),
					VpContrastRecoveryWarmup::MakeKey(cCustom),
					L"twinned vs untwinned color hooks must produce distinct keys");
			}

			// 13. NeedsToneAdaptation: HDR (> target luma) activates vs SDR (<= target luma) skips cleanly
			//     without holding or poisoning Controller's lastPolarity.
			{
				Assert::IsTrue(VpContrastRecoveryWarmup::NeedsToneAdaptation(
					baseRig.source, baseRig.target, baseRig.params),
					L"HDR 1000-nit source to 100-nit SDR target must require tone adaptation");
				SyntheticFrameRig sdrRig;
				sdrRig.source.repr.sys = PL_COLOR_SYSTEM_BT_709;
				sdrRig.source.color.primaries = PL_COLOR_PRIM_BT_709;
				sdrRig.source.color.transfer = PL_COLOR_TRC_BT_1886;
				sdrRig.source.color.hdr.min_luma = 0.0f;
				sdrRig.source.color.hdr.max_luma = 100.0f;
				Assert::IsFalse(VpContrastRecoveryWarmup::NeedsToneAdaptation(
					sdrRig.source, sdrRig.target, sdrRig.params),
					L"SDR 100-nit source to 100-nit SDR target must not require tone adaptation");
				const VpContrastRecoveryWarmup::Contract cSdr = VpContrastRecoveryWarmup::BuildContract(
					1, sdrRig.source, sdrRig.target, sdrRig.params, nullptr, 0, nullptr, false, false);
				Assert::IsFalse(cSdr.needsToneAdaptation);
				assertChanges(L"needsToneAdaptation false vs true must change key", cSdr);

				// Controller check: SDR frame with 0.0f between HDR 0.3f frames must not hold or poison polarity.
				ReaperDrainGuard reaperDrain;
				OwnedCache shared;
				VpContrastRecoveryWarmup::Controller ctrl;
				int contractCalls = 0;
				const VpContrastRecoveryWarmup::Context hdrCtx{
					baseRig.source, baseRig.target, baseRig.params, nullptr, shared.cache, true, false
				};
				const VpContrastRecoveryWarmup::Context sdrCtx{
					sdrRig.source, sdrRig.target, sdrRig.params, nullptr, shared.cache, true, false
				};
				auto countContract = [&]() {
					++contractCalls;
					return base;
				};
				Assert::IsFalse(ctrl.Evaluate(1, 0.3f, hdrCtx, countContract).hold);
				Assert::AreEqual(0, contractCalls);
				const auto sdrOut = ctrl.Evaluate(1, 0.0f, sdrCtx, countContract);
				Assert::IsFalse(sdrOut.hold, L"SDR frame must skip warm-up without holding");
				Assert::IsFalse(ctrl.Pending(), L"SDR frame must not submit warm-up");
				Assert::AreEqual(0, contractCalls, L"SDR frame must not build a contract");
				// Returning to HDR at 0.3f must still match preserved lastPolarity (zero crossing / zero build).
				const auto hdrSame = ctrl.Evaluate(1, 0.3f, hdrCtx, countContract);
				Assert::IsFalse(hdrSame.hold, L"SDR frame must not poison lastPolarity");
				Assert::AreEqual(0, contractCalls,
					L"negative control: if SDR had poisoned lastPolarity to false, HDR 0.3f would trigger crossing");
				ctrl.Stop();
			}

			// 14. processedSource & revision
			assertChanges(L"processedSource must change key", VpContrastRecoveryWarmup::BuildContract(
				1, baseRig.source, baseRig.target, baseRig.params, nullptr, 0, nullptr, false, true));
			assertChanges(L"revision must change key", VpContrastRecoveryWarmup::BuildContract(
				2, baseRig.source, baseRig.target, baseRig.params, nullptr, 0, nullptr, false, false));

			// Negative control: dynamic non-shader fields (lut_size, tone_constants / dynamic trims,
			// dynamic HDR peak/scene_avg while still HDR > target) MUST NOT churn the key or signature.
			{
				SyntheticFrameRig dyn;
				dyn.colorMap.lut_size = 512;
				dyn.colorMap.contrast_recovery = 0.75f;
				dyn.colorMap.tone_constants.knee_adaptation = 0.85f;
				dyn.colorMap.tone_constants.spline_contrast = 1.2f;
				dyn.colorMap.tone_constants.slope_tuning = 3.0f;
				dyn.source.color.hdr.max_luma = 4000.0f;
				dyn.source.color.hdr.scene_avg = 120.0f;
				dyn.source.color.hdr.scene_max[0] = 1800.0f;
				const VpContrastRecoveryWarmup::Contract cDyn = VpContrastRecoveryWarmup::BuildContract(
					1, dyn.source, dyn.target, dyn.params, nullptr, 0, nullptr, false, false);
				Assert::AreEqual(baseKey, VpContrastRecoveryWarmup::MakeKey(cDyn),
					L"negative control: dynamic non-shader fields must not churn the warm-up key");
				Assert::AreEqual(baseSig, VpContrastRecoveryWarmup::Signature(cDyn),
					L"negative control: dynamic non-shader fields must not churn the warm-up signature");
			}

			// Unkeyable contract yields empty key and zero signature.
			{
				VpContrastRecoveryWarmup::Contract empty = base;
				empty.source.planes.clear();
				Assert::IsTrue(VpContrastRecoveryWarmup::MakeKey(empty).empty());
				Assert::AreEqual(0ull, VpContrastRecoveryWarmup::Signature(empty));
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(EnterOriginalPathwayCancelsPendingAndStaysInert)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(EnterOriginalPathwayCancelsPendingAndStaysInert)
		{
			using namespace ContrastRecoveryWarmupTestDetail;
			ReaperDrainGuard reaperDrain;
			SyntheticFrameRig rig;
			rig.params.dynamic_constants = true;
			OwnedCache shared;
			const std::string kFirst = "cr-orig-first";
			const std::string kQueued = "cr-orig-queued";

			// Protected leg: EnterOriginalPathway clears hold, Pending, fallback, cancel token, and queued work.
			{
				VpContrastRecoveryWarmup::Controller controller;
				auto worker = std::make_shared<NlsPipelinePreparation>();
				auto cancel = std::make_shared<std::atomic<bool>>(false);
				ActiveWorkerOf(controller) = worker;
				ActiveCancelOf(controller) = cancel;

				const VpContrastRecoveryWarmup::Contract offC = VpContrastRecoveryWarmup::BuildContract(
					1, rig.source, rig.target, rig.params, nullptr, 0, nullptr, false, false);
				const std::string offKey = VpContrastRecoveryWarmup::MakeKey(offC);
				Assert::IsFalse(offKey.empty());

				auto state = std::make_shared<BlockedJobState>();
				ReleaseJobGuard rel{ state };
				Assert::IsTrue(SubmitBounded(*worker, kFirst, [state]() {
					state->started.store(true, std::memory_order_release);
					std::unique_lock<std::mutex> lk(state->mu);
					state->cv.wait_for(lk, kWaitBound, [&]() { return state->released; });
					state->finished.store(true, std::memory_order_release);
					return true;
				}));
				Assert::IsTrue(WaitFor([&]() { return state->started.load(std::memory_order_acquire); }, kWaitBound));
				Assert::IsTrue(SubmitBounded(*worker, offKey, [state]() {
					state->secondRuns.fetch_add(1, std::memory_order_acq_rel);
					return true;
				}));
				Assert::IsTrue(worker->Get(offKey) == NlsPipelinePreparation::Status::Pending);

				// Engage pending state on controller via a crossing whose key is already queued (Pending).
				const VpContrastRecoveryWarmup::Context ctx{
					rig.source, rig.target, rig.params, nullptr, shared.cache, true, false
				};
				controller.Evaluate(1, 0.3f, ctx, [&]() { return offC; });
				const auto held = controller.Evaluate(1, 0.0f, ctx, [&]() { return offC; });
				Assert::IsTrue(held.hold, L"precondition: controller is holding before EnterOriginalPathway");
				Assert::IsTrue(controller.Pending());
				Assert::IsFalse(cancel->load(std::memory_order_acquire),
					L"precondition: cancel token is still false before EnterOriginalPathway");

				const auto orig = controller.EnterOriginalPathway();
				Assert::IsFalse(orig.hold, L"EnterOriginalPathway must never hold");
				Assert::IsFalse(controller.Pending(), L"EnterOriginalPathway must clear Pending");
				Assert::IsTrue(orig.fallbackChanged, L"EnterOriginalPathway must publish fallback release");
				Assert::IsFalse(orig.fallback.engaged, L"EnterOriginalPathway must release fallback");
				Assert::IsTrue(cancel->load(std::memory_order_acquire),
					L"EnterOriginalPathway must signal cooperative cancel");
				Assert::IsFalse(state->finished.load(std::memory_order_acquire),
					L"EnterOriginalPathway must return without joining the running worker");
				Assert::IsTrue(worker->Get(offKey) == NlsPipelinePreparation::Status::Missing,
					L"EnterOriginalPathway must cancel queued work");

				// Idempotent repeat call stays inert.
				const auto origAgain = controller.EnterOriginalPathway();
				Assert::IsFalse(origAgain.hold);
				Assert::IsFalse(origAgain.fallbackChanged);
				Assert::IsFalse(controller.Pending());

				state->Unblock();
				Assert::IsTrue(WaitFor([&]() { return state->finished.load(std::memory_order_acquire); }, kWaitBound));
				std::atomic<bool> fenceRan{ false };
				Assert::IsTrue(SubmitBounded(*worker, "fence-key", [&fenceRan]() {
					fenceRan.store(true, std::memory_order_release);
					return true;
				}));
				Assert::IsTrue(WaitFor([&]() {
					return fenceRan.load(std::memory_order_acquire) &&
						worker->Get("fence-key") == NlsPipelinePreparation::Status::Ready;
				}, kWaitBound), L"worker fence job must drain queue deterministically");
				Assert::AreEqual(0, state->secondRuns.load(std::memory_order_acquire),
					L"cancelled queued warm-up job must never start on Original pathway");

				// Returning from Original starts fresh (zero stale polarity hold, zero submit).
				int calls = 0;
				const auto fresh = controller.Evaluate(1, 0.0f, ctx, [&]() {
					++calls;
					return offC;
				});
				Assert::IsFalse(fresh.hold, L"first frame after Original sets fresh baseline without hold");
				Assert::AreEqual(0, calls, L"first frame after Original must not submit");
				controller.Stop();
			}

			// Negative control (same worker & queued job WITHOUT EnterOriginalPathway): queued job DOES run.
			{
				VpContrastRecoveryWarmup::Controller ctrl;
				auto worker = std::make_shared<NlsPipelinePreparation>();
				ActiveWorkerOf(ctrl) = worker;
				auto state = std::make_shared<BlockedJobState>();
				ReleaseJobGuard rel{ state };
				Assert::IsTrue(SubmitBounded(*worker, kFirst, [state]() {
					state->started.store(true, std::memory_order_release);
					std::unique_lock<std::mutex> lk(state->mu);
					state->cv.wait_for(lk, kWaitBound, [&]() { return state->released; });
					state->finished.store(true, std::memory_order_release);
					return true;
				}));
				Assert::IsTrue(WaitFor([&]() { return state->started.load(std::memory_order_acquire); }, kWaitBound));
				Assert::IsTrue(SubmitBounded(*worker, kQueued, [state]() {
					state->secondRuns.fetch_add(1, std::memory_order_acq_rel);
					return true;
				}));
				state->Unblock();
				Assert::IsTrue(WaitFor([&]() {
					return worker->Get(kQueued) == NlsPipelinePreparation::Status::Ready;
				}, kWaitBound), L"negative control: without EnterOriginalPathway the queued job runs");
				Assert::AreEqual(1, state->secondRuns.load(std::memory_order_acquire));
				ctrl.Stop();
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(RevisionChangeCancelsInFlightWarmupAndReseedsBaseline)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(RevisionChangeCancelsInFlightWarmupAndReseedsBaseline)
		{
			using namespace ContrastRecoveryWarmupTestDetail;
			ReaperDrainGuard reaperDrain;
			SyntheticFrameRig rig;
			rig.params.dynamic_constants = true;
			OwnedCache shared;
			const VpContrastRecoveryWarmup::Context ctx{
				rig.source, rig.target, rig.params, nullptr, shared.cache, true, false
			};
			const VpContrastRecoveryWarmup::Contract offRev1 = VpContrastRecoveryWarmup::BuildContract(
				1, rig.source, rig.target, rig.params, nullptr, 0, nullptr, false, false);
			const std::string offKey1 = VpContrastRecoveryWarmup::MakeKey(offRev1);

			// Same-input negative control: keeping revision == 1 preserves the in-flight hold and cancel == false.
			{
				VpContrastRecoveryWarmup::Controller negCtrl;
				auto negWorker = std::make_shared<NlsPipelinePreparation>();
				auto negCancel = std::make_shared<std::atomic<bool>>(false);
				ActiveWorkerOf(negCtrl) = negWorker;
				ActiveCancelOf(negCtrl) = negCancel;
				auto negJob = std::make_shared<BlockedJobState>();
				ReleaseJobGuard relNeg{ negJob };
				Assert::IsTrue(SubmitBounded(*negWorker, offKey1, [negJob, negCancel]() {
					negJob->started.store(true, std::memory_order_release);
					std::unique_lock<std::mutex> lk(negJob->mu);
					negJob->cv.wait_for(lk, kWaitBound, [&]() {
						return negJob->released || negCancel->load(std::memory_order_acquire);
					});
					negJob->finished.store(true, std::memory_order_release);
					return !negCancel->load(std::memory_order_acquire);
				}));
				Assert::IsTrue(WaitFor([&]() { return negJob->started.load(std::memory_order_acquire); }, kWaitBound));

				Assert::IsFalse(negCtrl.Evaluate(1, 0.3f, ctx, [&]() { return offRev1; }).hold);
				const auto held1 = negCtrl.Evaluate(1, 0.0f, ctx, [&]() { return offRev1; });
				Assert::IsTrue(held1.hold);
				const auto held2 = negCtrl.Evaluate(1, 0.0f, ctx, [&]() { return offRev1; });
				Assert::IsTrue(held2.hold, L"negative control: unchanged revision must keep holding");
				Assert::AreEqual(0.3f, held2.heldRecovery);
				Assert::IsTrue(negCtrl.Pending());
				Assert::IsFalse(negCancel->load(std::memory_order_acquire));
				negJob->Unblock();
				Assert::IsTrue(WaitFor([&]() { return negJob->finished.load(std::memory_order_acquire); }, kWaitBound));
				negCtrl.Stop();
			}

			// Revision invalidation leg: bumping revision 1 -> 2 cancels the in-flight hold and reseeds baseline at 0.0f.
			{
				VpContrastRecoveryWarmup::Controller ctrl;
				auto worker = std::make_shared<NlsPipelinePreparation>();
				auto cancelFlag = std::make_shared<std::atomic<bool>>(false);
				ActiveWorkerOf(ctrl) = worker;
				ActiveCancelOf(ctrl) = cancelFlag;
				auto job = std::make_shared<BlockedJobState>();
				ReleaseJobGuard relJob{ job };
				Assert::IsTrue(SubmitBounded(*worker, offKey1, [job, cancelFlag]() {
					job->started.store(true, std::memory_order_release);
					std::unique_lock<std::mutex> lk(job->mu);
					job->cv.wait_for(lk, kWaitBound, [&]() {
						return job->released || cancelFlag->load(std::memory_order_acquire);
					});
					job->finished.store(true, std::memory_order_release);
					return !cancelFlag->load(std::memory_order_acquire);
				}));
				Assert::IsTrue(WaitFor([&]() { return job->started.load(std::memory_order_acquire); }, kWaitBound));

				Assert::IsFalse(ctrl.Evaluate(1, 0.3f, ctx, [&]() { return offRev1; }).hold);
				const auto held = ctrl.Evaluate(1, 0.0f, ctx, [&]() { return offRev1; });
				Assert::IsTrue(held.hold);
				Assert::IsTrue(ctrl.Pending());
				Assert::IsTrue(held.fallback.engaged);

				const VpContrastRecoveryWarmup::Contract offRev2 = VpContrastRecoveryWarmup::BuildContract(
					2, rig.source, rig.target, rig.params, nullptr, 0, nullptr, false, false);
				int rev2ContractCalls = 0;
				const auto reseeded = ctrl.Evaluate(2, 0.0f, ctx, [&]() {
					++rev2ContractCalls;
					return offRev2;
				});
				Assert::IsTrue(cancelFlag->load(std::memory_order_acquire), L"revision bump must cancel in-flight job");
				Assert::IsFalse(reseeded.hold, L"revision bump must release stale hold and reseed baseline");
				Assert::IsFalse(ctrl.Pending());
				Assert::IsTrue(reseeded.fallbackChanged);
				Assert::IsFalse(reseeded.fallback.engaged);
				Assert::AreEqual(0, rev2ContractCalls, L"reseeding baseline on new revision must not build a crossing contract");

				const auto steady = ctrl.Evaluate(2, 0.0f, ctx, [&]() {
					++rev2ContractCalls;
					return offRev2;
				});
				Assert::IsFalse(steady.hold);
				Assert::IsFalse(ctrl.Pending());
				Assert::AreEqual(0, rev2ContractCalls);

				job->Unblock();
				Assert::IsTrue(WaitFor([&]() { return job->finished.load(std::memory_order_acquire); }, kWaitBound));
				ctrl.Stop();
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(BakedConstantsCrossingRewarmsOnNonZeroValueChange)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(BakedConstantsCrossingRewarmsOnNonZeroValueChange)
		{
			using namespace ContrastRecoveryWarmupTestDetail;
			ReaperDrainGuard reaperDrain;

			// Negative control: with dynamic_constants == true, changing non-zero 0.3f -> 0.2f neither holds nor builds a contract.
			{
				SyntheticFrameRig dynRig;
				dynRig.params.dynamic_constants = true;
				OwnedCache dynCache;
				VpContrastRecoveryWarmup::Controller dynCtrl;
				const VpContrastRecoveryWarmup::Context dynCtx{
					dynRig.source, dynRig.target, dynRig.params, nullptr, dynCache.cache, true, false
				};
				int dynCalls = 0;
				Assert::IsFalse(dynCtrl.Evaluate(1, 0.3f, dynCtx, [&]() {
					++dynCalls;
					return VpContrastRecoveryWarmup::BuildContract(
						1, dynRig.source, dynRig.target, dynRig.params, nullptr, 0, nullptr, true, false, 0.3f);
				}).hold);
				const auto dynStep = dynCtrl.Evaluate(1, 0.2f, dynCtx, [&]() {
					++dynCalls;
					return VpContrastRecoveryWarmup::BuildContract(
						1, dynRig.source, dynRig.target, dynRig.params, nullptr, 0, nullptr, true, false, 0.2f);
				});
				Assert::IsFalse(dynStep.hold, L"negative control: dynamic_constants=true must not hold on 0.3 -> 0.2");
				Assert::IsFalse(dynCtrl.Pending());
				Assert::AreEqual(0, dynCalls);
				dynCtrl.Stop();
			}

			// Baked constants leg: with dynamic_constants == false, 0.3f -> 0.2f triggers re-warm, holds at 0.3f, and releases on Adopt.
			{
				SyntheticFrameRig bakedRig;
				bakedRig.params.dynamic_constants = false;
				OwnedCache bakedCache;
				ShaderCompileCounter counter;
				VpContrastRecoveryWarmup::Controller bakedCtrl;
				const VpContrastRecoveryWarmup::Context bakedCtx{
					bakedRig.source, bakedRig.target, bakedRig.params, nullptr, bakedCache.cache, true, false
				};
				const VpContrastRecoveryWarmup::Contract c03 = VpContrastRecoveryWarmup::BuildContract(
					1, bakedRig.source, bakedRig.target, bakedRig.params, nullptr, 0, nullptr, true, false, 0.3f);
				const VpContrastRecoveryWarmup::Contract c02 = VpContrastRecoveryWarmup::BuildContract(
					1, bakedRig.source, bakedRig.target, bakedRig.params, nullptr, 0, nullptr, true, false, 0.2f);
				Assert::AreEqual(0.3, c03.contrastRecoveryValue, 1e-6);
				Assert::AreEqual(0.2, c02.contrastRecoveryValue, 1e-6);
				const std::string key02 = VpContrastRecoveryWarmup::MakeKey(c02);
				Assert::AreNotEqual(VpContrastRecoveryWarmup::MakeKey(c03), key02);

				auto worker = std::make_shared<NlsPipelinePreparation>();
				ActiveWorkerOf(bakedCtrl) = worker;
				auto pub = PublishedOf(bakedCtrl);
				auto job02 = std::make_shared<BlockedJobState>();
				ReleaseJobGuard rel02{ job02 };
				Assert::IsTrue(SubmitBounded(*worker, key02, [job02, pub, key02]() {
					job02->started.store(true, std::memory_order_release);
					std::unique_lock<std::mutex> lk(job02->mu);
					job02->cv.wait_for(lk, kWaitBound, [&]() { return job02->released; });
					std::vector<uint8_t> blob = MakeSyntheticCacheBlob(0xC020ull);
					{
						std::lock_guard<std::mutex> plk(pub->mutex);
						pub->blobs[key02] = std::move(blob);
						pub->any.store(true, std::memory_order_release);
					}
					job02->finished.store(true, std::memory_order_release);
					return true;
				}));
				Assert::IsTrue(WaitFor([&]() { return job02->started.load(std::memory_order_acquire); }, kWaitBound));

				int bakedCalls = 0;
				Assert::IsFalse(bakedCtrl.Evaluate(1, 0.3f, bakedCtx, [&]() {
					++bakedCalls;
					return c03;
				}).hold);
				Assert::AreEqual(0, bakedCalls);

				const auto held = bakedCtrl.Evaluate(1, 0.2f, bakedCtx, [&]() {
					++bakedCalls;
					return c02;
				});
				Assert::AreEqual(1, bakedCalls, L"dynamic_constants=false must build contract on 0.3 -> 0.2 change");
				Assert::IsTrue(held.hold, L"dynamic_constants=false must hold while warming new baked strength");
				Assert::AreEqual(0.3f, held.heldRecovery, L"heldRecovery must preserve prior 0.3f baked strength");
				Assert::IsTrue(bakedCtrl.Pending());

				job02->Unblock();
				Assert::IsTrue(WaitFor([&]() {
					return worker->Get(key02) == NlsPipelinePreparation::Status::Ready;
				}, kWaitBound));
				Assert::IsTrue(bakedCtrl.Adopt(counter, bakedCache.cache) >= 1);

				const auto ready = bakedCtrl.Evaluate(1, 0.2f, bakedCtx, [&]() {
					++bakedCalls;
					return c02;
				});
				Assert::IsFalse(ready.hold);
				Assert::IsFalse(bakedCtrl.Pending());
				const int callsAfterAdopt = bakedCalls;
				Assert::IsFalse(bakedCtrl.Evaluate(1, 0.2f, bakedCtx, [&]() {
					++bakedCalls;
					return c02;
				}).hold);
				Assert::AreEqual(callsAfterAdopt, bakedCalls, L"adopted 0.2f baked value must stay steady");
				bakedCtrl.Stop();
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(SatisfiedWarmCacheMarkerSkipsHoldAndSubmissionOnFreshController)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SatisfiedWarmCacheMarkerSkipsHoldAndSubmissionOnFreshController)
		{
			using namespace ContrastRecoveryWarmupTestDetail;
			ReaperDrainGuard reaperDrain;
			SyntheticFrameRig rig;
			rig.params.dynamic_constants = true;
			const VpContrastRecoveryWarmup::Contract offContract = VpContrastRecoveryWarmup::BuildContract(
				1, rig.source, rig.target, rig.params, nullptr, 0, nullptr, false, false);
			const std::string offKey = VpContrastRecoveryWarmup::MakeKey(offContract);
			Assert::IsFalse(offKey.empty());

			uint8_t shaderPayload[64] = { 0x56, 0x50, 0x56, 0x31 };
			pl_cache_obj shaderObjTemplate{};
			shaderObjTemplate.key = 0xCAFE123456780001ULL;
			shaderObjTemplate.data = shaderPayload;
			shaderObjTemplate.size = sizeof(shaderPayload);

			// Negative control: unmarked pl_cache holding the same shader object without VPVWARM1 marker holds and submits.
			{
				OwnedCache unmarkedCache;
				pl_cache_obj shaderObj = shaderObjTemplate;
				pl_cache_set(unmarkedCache.cache, &shaderObj);
				Assert::IsFalse(VpWarmCacheMarker::IsSatisfied(unmarkedCache.cache, "contrast_recovery", offKey));

				VpContrastRecoveryWarmup::Controller unmarkedCtrl;
				auto unmarkedWorker = std::make_shared<NlsPipelinePreparation>();
				ActiveWorkerOf(unmarkedCtrl) = unmarkedWorker;
				const VpContrastRecoveryWarmup::Context unmarkedCtx{
					rig.source, rig.target, rig.params, nullptr, unmarkedCache.cache, true, false
				};
				Assert::IsFalse(unmarkedCtrl.Evaluate(1, 0.3f, unmarkedCtx, [&]() { return offContract; }).hold);
				const auto unmarkedOut = unmarkedCtrl.Evaluate(1, 0.0f, unmarkedCtx, [&]() { return offContract; });
				Assert::IsTrue(unmarkedOut.hold, L"negative control: unmarked pl_cache must hold on polarity crossing");
				Assert::IsTrue(unmarkedCtrl.Pending());
				Assert::IsTrue(unmarkedWorker->Get(offKey) != NlsPipelinePreparation::Status::Missing,
					L"negative control: unmarked pl_cache must submit background job");
				Assert::IsTrue(WaitFor([&]() {
					return unmarkedWorker->Get(offKey) == NlsPipelinePreparation::Status::Failed;
				}, kWaitBound));
				unmarkedCtrl.Stop();
			}

			// Marked cache leg: verified VpWarmCacheMarker in pl_cache satisfies fresh Controller immediately without hold or submit.
			{
				OwnedCache markedCache;
				pl_cache_obj shaderObj = shaderObjTemplate;
				pl_cache_set(markedCache.cache, &shaderObj);
				const uint64_t markerKey = VpWarmCacheMarker::WriteMarker(markedCache.cache, "contrast_recovery", offKey);
				Assert::AreNotEqual(uint64_t{ 0 }, markerKey);
				Assert::IsTrue(VpWarmCacheMarker::IsSatisfied(markedCache.cache, "contrast_recovery", offKey));

				VpContrastRecoveryWarmup::Controller freshCtrl;
				auto freshWorker = std::make_shared<NlsPipelinePreparation>();
				ActiveWorkerOf(freshCtrl) = freshWorker;
				const VpContrastRecoveryWarmup::Context markedCtx{
					rig.source, rig.target, rig.params, nullptr, markedCache.cache, true, false
				};
				Assert::IsFalse(freshCtrl.Evaluate(1, 0.3f, markedCtx, [&]() { return offContract; }).hold);
				const auto satisfiedOut = freshCtrl.Evaluate(1, 0.0f, markedCtx, [&]() { return offContract; });
				Assert::IsFalse(satisfiedOut.hold, L"satisfied warm-cache marker must release immediately without holding");
				Assert::IsFalse(freshCtrl.Pending());
				Assert::IsFalse(satisfiedOut.fallback.engaged);
				Assert::IsTrue(freshWorker->Get(offKey) == NlsPipelinePreparation::Status::Missing,
					L"satisfied warm-cache marker must not submit redundant background work");
				freshCtrl.Stop();
			}
		}
	};

	TEST_CLASS(ContrastRecoveryWarmupWarpTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(CrossingActiveToZeroWarmsPrivatelyWithZeroRenderCompiles)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CrossingActiveToZeroWarmsPrivatelyWithZeroRenderCompiles)
		{
			using namespace ContrastRecoveryWarmupTestDetail;
			TargetLutGpuFixture fixture;
			if (!HardwarePrerequisites::RequireOrSkip(
				HardwarePrerequisites::Kind::Gpu,
				"ContrastRecoveryWarmup_ActiveToZero",
				fixture.Create(),
				"Could not create libplacebo D3D11 WARP/GPU device"))
				return;

			VerifyCrossingWithNegativeControl(fixture, 0.3f, 0.0f, false, L"0.3 -> 0.0");
			VerifyCrossingWithNegativeControl(fixture, 0.3f, 0.0f, true, L"0.3 -> 0.0 (live hooks)");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(CrossingZeroToActiveWarmsPrivatelyWithZeroRenderCompiles)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CrossingZeroToActiveWarmsPrivatelyWithZeroRenderCompiles)
		{
			using namespace ContrastRecoveryWarmupTestDetail;
			TargetLutGpuFixture fixture;
			if (!HardwarePrerequisites::RequireOrSkip(
				HardwarePrerequisites::Kind::Gpu,
				"ContrastRecoveryWarmup_ZeroToActive",
				fixture.Create(),
				"Could not create libplacebo D3D11 WARP/GPU device"))
				return;

			VerifyCrossingWithNegativeControl(fixture, 0.0f, 0.3f, false, L"0.0 -> 0.3");
			VerifyCrossingWithNegativeControl(fixture, 0.0f, 0.3f, true, L"0.0 -> 0.3 (live hooks)");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(CancelledContrastRecoveryJobNeverPublishesBlob)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CancelledContrastRecoveryJobNeverPublishesBlob)
		{
			using namespace ContrastRecoveryWarmupTestDetail;
			ReaperDrainGuard reaperDrain;
			TargetLutGpuFixture fixture;
			if (!HardwarePrerequisites::RequireOrSkip(
				HardwarePrerequisites::Kind::Gpu,
				"ContrastRecoveryWarmup_CancelledNoPublish",
				fixture.Create(),
				"Could not create libplacebo D3D11 WARP/GPU device"))
				return;

			HdrDownscaleSurface surf;
			Assert::IsTrue(surf.Create(fixture.Gpu()));
			pl_color_map_params cm = MakeHdrColorMap(0.0f);
			pl_render_params params = MakeHdrRenderParams(cm);
			const VpContrastRecoveryWarmup::Contract contract = VpContrastRecoveryWarmup::BuildContract(
				1, surf.source, surf.target, params, nullptr, 0, nullptr, false, false);
			const std::string key = VpContrastRecoveryWarmup::MakeKey(contract);
			OwnedCache shared;
			const VpContrastRecoveryWarmup::Context ctx{
				surf.source, surf.target, params, fixture.Device(), shared.cache, true, false
			};

			// Protected leg: pre-cancelled Submit must report Failed and publish zero blobs.
			{
				NlsPipelinePreparation worker;
				auto pub = std::make_shared<VpContrastRecoveryWarmup::Published>();
				auto cancel = std::make_shared<std::atomic<bool>>(true);
				Assert::IsTrue(VpContrastRecoveryWarmup::Submit(
					worker, key, "cancelled-off", ctx, contract, 0.0f, pub, cancel));
				Assert::IsTrue(WaitFor([&]() {
					return worker.Get(key) == NlsPipelinePreparation::Status::Failed;
				}, kGpuWarmBound), L"cancelled contrast-recovery job must complete as Failed");
				Assert::IsFalse(pub->any.load(std::memory_order_acquire),
					L"cancelled job must never flip published->any");
				std::lock_guard<std::mutex> lk(pub->mutex);
				Assert::IsTrue(pub->blobs.empty(), L"cancelled job must never publish a blob");
			}

			// Negative control (exact same inputs with cancel == false): compiles and publishes a non-empty blob.
			{
				NlsPipelinePreparation worker;
				auto pub = std::make_shared<VpContrastRecoveryWarmup::Published>();
				auto cancel = std::make_shared<std::atomic<bool>>(false);
				Assert::IsTrue(VpContrastRecoveryWarmup::Submit(
					worker, key, "uncancelled-off", ctx, contract, 0.0f, pub, cancel));
				Assert::IsTrue(WaitFor([&]() {
					return worker.Get(key) == NlsPipelinePreparation::Status::Ready;
				}, kGpuWarmBound), L"negative control: uncancelled job must become Ready");
				Assert::IsTrue(pub->any.load(std::memory_order_acquire),
					L"negative control: uncancelled job must flip published->any");
				std::lock_guard<std::mutex> lk(pub->mutex);
				Assert::IsFalse(pub->blobs[key].empty(),
					L"negative control: uncancelled job must publish non-empty blob");
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(GpuWarpCompileMatchesLiveExtendedRangeAndProcessedSourceSignatures)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GpuWarpCompileMatchesLiveExtendedRangeAndProcessedSourceSignatures)
		{
			using namespace ContrastRecoveryWarmupTestDetail;
			TargetLutGpuFixture fixture;
			if (!HardwarePrerequisites::RequireOrSkip(
				HardwarePrerequisites::Kind::Gpu,
				"ContrastRecoveryWarmup_ExtendedRangeAndProcessedSource",
				fixture.Create(),
				"Could not create libplacebo D3D11 WARP/GPU device"))
				return;

			struct ScopedLogCapture
			{
				TargetLutGpuFixture& f;
				ScopedLogCapture(TargetLutGpuFixture& fix, std::string* sink) : f(fix) { f.CaptureLog(sink); }
				~ScopedLogCapture() { f.CaptureLog(nullptr); }
			};

			struct ScopedPlTex
			{
				pl_gpu gpu = nullptr;
				pl_tex tex = nullptr;
				ScopedPlTex(pl_gpu g, pl_tex t) : gpu(g), tex(t) {}
				~ScopedPlTex() { if (gpu && tex) pl_tex_destroy(gpu, &tex); }
			};

			struct ScopedErHooks
			{
				ExtendedRange::Hooks hooks;
				~ScopedErHooks() { hooks.Release(); }
			};

			Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDevice;
			Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
			DXGI_ADAPTER_DESC adapterDesc{};
			Assert::IsTrue(SUCCEEDED(fixture.Device()->QueryInterface(IID_PPV_ARGS(dxgiDevice.GetAddressOf()))));
			Assert::IsTrue(SUCCEEDED(dxgiDevice->GetAdapter(adapter.GetAddressOf())));
			Assert::IsTrue(SUCCEEDED(adapter->GetDesc(&adapterDesc)));
			const int featureLevel = static_cast<int>(fixture.Device()->GetFeatureLevel());

			pl_gpu gpu = fixture.Gpu();
			HdrDownscaleSurface surf;
			Assert::IsTrue(surf.Create(gpu));

			// 1. Live ExtendedRange contract (contract.hasExtendedRangeRestore == true):
			//    equal HDR PQ colour spaces activate ExtendedRange Carry (PL_HOOK_RGB) + Restore (PL_HOOK_SCALED).
			{
				pl_frame erSource = surf.source;
				pl_frame erTarget = surf.target;
				erTarget.color = erSource.color;
				ExtendedRange::Settings erSettings;
				erSettings.hdrDynamicToneMapping = false;
				const ExtendedRange::Decision erDecision = ExtendedRange::Decide(
					true, erSettings, erSource.color, erTarget.color, nullptr, PL_LUT_UNKNOWN);
				Assert::IsTrue(erDecision.Active(), L"precondition: ExtendedRange HDR passthrough decision must be Active");
				Assert::IsTrue(erDecision.ScaledRestore());

				ScopedErHooks liveEr;
				liveEr.hooks.SetFrame(erDecision, erTarget.color);
				const pl_hook* erHooks[2] = { liveEr.hooks.Carry(), liveEr.hooks.Restore(false) };

				pl_color_map_params cm = MakeHdrColorMap(0.3f);
				pl_render_params params = MakeHdrRenderParams(cm);
				params.hooks = erHooks;
				params.num_hooks = 2;

				VpContrastRecoveryWarmup::Contract erContract = VpContrastRecoveryWarmup::BuildContract(
					1, erSource, erTarget, params, erHooks, 2, nullptr, true, false);
				erContract.adapterEnvTag = VpContrastRecoveryWarmup::ResolveAdapterEnvTag(fixture.Device(), false);
				Assert::IsTrue(erContract.hasExtendedRangeRestore);
				const std::string erKey = VpContrastRecoveryWarmup::MakeKey(erContract);
				Assert::IsFalse(erKey.empty());

				VpContrastRecoveryWarmup::Job erJob(erSource, erTarget, params, erContract, 0.3f);
				erJob.adapter = adapterDesc.AdapterLuid;
				erJob.featureLevel = featureLevel;
				erJob.noCompute = false;

				std::vector<uint8_t> erBlob;
				Assert::IsTrue(erJob.Compile(erBlob), L"Job::Compile with hasExtendedRangeRestore=true must succeed on WARP");
				Assert::IsFalse(erBlob.empty());

				OwnedCache erCache;
				ShaderCompileCounter erCounter;
				Assert::IsTrue(erCounter.AdoptWorkerCache(erCache.cache, erBlob.data(), erBlob.size()) >= 1);
				Assert::IsTrue(VpWarmCacheMarker::CountShaderObjects(erCache.cache) >= 1);
				Assert::IsTrue(VpWarmCacheMarker::IsSatisfied(erCache.cache, "contrast_recovery", erKey));

				AttachCache attach(gpu, erCache.cache);
				OwnedRenderer erRenderer(fixture.Log(), gpu);
				Assert::IsNotNull(erRenderer.renderer);
				std::string erLog;
				unsigned long long liveCompiles = 0;
				{
					ScopedLogCapture cap(fixture, &erLog);
					liveCompiles = RenderFrameCounted(
						gpu, erRenderer.renderer, erCache.cache, erCounter, erSource, erTarget, params, 1);
				}
				AssertCleanLibplaceboLog(erLog, "ExtendedRange live render after Job::Compile");
				Assert::AreEqual(0ull, liveCompiles,
					L"Job::Compile ExtendedRange twin must match live signature with 0 render compiles");
			}

			// 2. Processed-source contract (contract.processedSource == true):
			//    full-range RGBA16F intermediate target with dither/mixer/blend stripped.
			{
				const pl_fmt rgba16f = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 16, 0,
					static_cast<pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_BLITTABLE));
				Assert::IsNotNull(rgba16f);
				pl_tex_params tp{};
				tp.w = 128;
				tp.h = 72;
				tp.format = rgba16f;
				tp.sampleable = true;
				tp.renderable = true;
				tp.blit_dst = true;
				ScopedPlTex procTex(gpu, pl_tex_create(gpu, &tp));
				Assert::IsNotNull(procTex.tex);

				pl_frame procTarget = surf.target;
				procTarget.planes[0].texture = procTex.tex;
				procTarget.planes[0].components = 4;
				procTarget.planes[0].component_mapping[0] = 0;
				procTarget.planes[0].component_mapping[1] = 1;
				procTarget.planes[0].component_mapping[2] = 2;
				procTarget.planes[0].component_mapping[3] = 3;
				procTarget.repr = pl_color_repr_rgb;
				procTarget.repr.levels = PL_COLOR_LEVELS_FULL;
				procTarget.repr.alpha = PL_ALPHA_NONE;

				pl_color_map_params cm = MakeHdrColorMap(0.3f);
				pl_render_params params = MakeHdrRenderParams(cm);

				VpContrastRecoveryWarmup::Contract procContract = VpContrastRecoveryWarmup::BuildContract(
					1, surf.source, procTarget, params, nullptr, 0, nullptr, true, true);
				procContract.adapterEnvTag = VpContrastRecoveryWarmup::ResolveAdapterEnvTag(fixture.Device(), false);
				Assert::IsTrue(procContract.processedSource);
				const std::string procKey = VpContrastRecoveryWarmup::MakeKey(procContract);
				Assert::IsFalse(procKey.empty());

				VpContrastRecoveryWarmup::Job procJob(surf.source, surf.target, params, procContract, 0.3f);
				procJob.adapter = adapterDesc.AdapterLuid;
				procJob.featureLevel = featureLevel;
				procJob.noCompute = false;

				std::vector<uint8_t> procBlob;
				Assert::IsTrue(procJob.Compile(procBlob), L"Job::Compile with processedSource=true must succeed on WARP");
				Assert::IsFalse(procBlob.empty());

				OwnedCache procCache;
				ShaderCompileCounter procCounter;
				Assert::IsTrue(procCounter.AdoptWorkerCache(procCache.cache, procBlob.data(), procBlob.size()) >= 1);
				Assert::IsTrue(VpWarmCacheMarker::CountShaderObjects(procCache.cache) >= 1);
				Assert::IsTrue(VpWarmCacheMarker::IsSatisfied(procCache.cache, "contrast_recovery", procKey));

				AttachCache attach(gpu, procCache.cache);
				OwnedRenderer procRenderer(fixture.Log(), gpu);
				Assert::IsNotNull(procRenderer.renderer);
				std::string procLog;
				unsigned long long procCompiles = 0;
				{
					ScopedLogCapture cap(fixture, &procLog);
					procCompiles = RenderFrameCounted(
						gpu, procRenderer.renderer, procCache.cache, procCounter, surf.source, procTarget, params, 1);
				}
				AssertCleanLibplaceboLog(procLog, "processedSource live render after Job::Compile");
				Assert::AreEqual(0ull, procCompiles,
					L"Job::Compile processedSource=true must match live RGBA16F signature with 0 render compiles");
			}
		}
	};

	TEST_CLASS(ContrastRecoveryWarmupSeamAndStopTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(AdapterEnvTagDistinguishesContractsAndStopClearsPending)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(AdapterEnvTagDistinguishesContractsAndStopClearsPending)
		{
			using namespace ContrastRecoveryWarmupTestDetail;
			SyntheticFrameRig rig;
			rig.params.dynamic_constants = true;
			const std::string envCompute = VpContrastRecoveryWarmup::ResolveAdapterEnvTag(nullptr, false);
			const std::string envNoCompute = VpContrastRecoveryWarmup::ResolveAdapterEnvTag(nullptr, true);
			Assert::IsTrue(envCompute.empty(), L"ResolveAdapterEnvTag(nullptr, false) returns empty baseline tag");
			Assert::IsFalse(envNoCompute.empty(), L"ResolveAdapterEnvTag(nullptr, true) encodes nc=1");
			Assert::IsTrue(envNoCompute.find("nc=1") != std::string::npos);

			VpContrastRecoveryWarmup::Contract cA = VpContrastRecoveryWarmup::BuildContract(
				1, rig.source, rig.target, rig.params, nullptr, 0, nullptr, true, false);
			VpContrastRecoveryWarmup::Contract cB = cA;
			cA.adapterEnvTag = envCompute;
			cB.adapterEnvTag = envNoCompute;
			Assert::AreNotEqual(VpContrastRecoveryWarmup::MakeKey(cA), VpContrastRecoveryWarmup::MakeKey(cB),
				L"ResolveAdapterEnvTag compute vs noCompute must yield distinct persistent contract keys");

			const std::string tagAdapter1 = VpWarmCacheMarker::FormatAdapterEnvTag(0, 101u, 0xb100, false);
			const std::string tagAdapter2 = VpWarmCacheMarker::FormatAdapterEnvTag(0, 202u, 0xb100, false);
			cA.adapterEnvTag = tagAdapter1;
			cB.adapterEnvTag = tagAdapter2;
			Assert::AreNotEqual(VpContrastRecoveryWarmup::MakeKey(cA), VpContrastRecoveryWarmup::MakeKey(cB),
				L"distinct adapter LUID tags must yield distinct persistent contract keys");

			ReaperDrainGuard reaperDrain;
			OwnedCache shared;
			VpContrastRecoveryWarmup::Controller ctrl;
			const VpContrastRecoveryWarmup::Context ctx{
				rig.source, rig.target, rig.params, nullptr, shared.cache, true, false
			};
			const auto base = ctrl.Evaluate(1, 0.3f, ctx, [&]() {
				return VpContrastRecoveryWarmup::BuildContract(
					1, rig.source, rig.target, rig.params, nullptr, 0, nullptr, true, false);
			});
			Assert::IsFalse(base.hold);
			Assert::IsFalse(ctrl.Pending());

			const VpContrastRecoveryWarmup::Contract offContract = VpContrastRecoveryWarmup::BuildContract(
				1, rig.source, rig.target, rig.params, nullptr, 0, nullptr, false, false);
			const std::string offKey = VpContrastRecoveryWarmup::MakeKey(offContract);
			auto worker = std::make_shared<NlsPipelinePreparation>();
			auto cancelFlag = std::make_shared<std::atomic<bool>>(false);
			ActiveWorkerOf(ctrl) = worker;
			ActiveCancelOf(ctrl) = cancelFlag;

			auto blockedJob = std::make_shared<BlockedJobState>();
			ReleaseJobGuard releaseBlocked{ blockedJob };
			Assert::IsTrue(SubmitBounded(*worker, offKey, [blockedJob, cancelFlag]() {
				blockedJob->started.store(true, std::memory_order_release);
				std::unique_lock<std::mutex> lk(blockedJob->mu);
				blockedJob->cv.wait_for(lk, kWaitBound, [&]() {
					return blockedJob->released || cancelFlag->load(std::memory_order_acquire);
				});
				blockedJob->finished.store(true, std::memory_order_release);
				return !cancelFlag->load(std::memory_order_acquire);
			}));
			Assert::IsTrue(WaitFor([&]() { return blockedJob->started.load(std::memory_order_acquire); }, kWaitBound));

			const auto held = ctrl.Evaluate(1, 0.0f, ctx, [&]() { return offContract; });
			Assert::IsTrue(held.hold, L"0.3 -> 0.0 crossing must hold while worker job is in flight");
			Assert::IsTrue(ctrl.Pending(), L"precondition: ctrl.Pending() must be true before Stop()");

			ctrl.Stop();
			Assert::IsFalse(ctrl.Pending(), L"Stop() while Pending() == true must immediately clear Pending() to false");
			Assert::IsTrue(cancelFlag->load(std::memory_order_acquire), L"Stop() must signal cooperative cancel flag");
			blockedJob->Unblock();
			Assert::IsTrue(WaitFor([&]() { return blockedJob->finished.load(std::memory_order_acquire); }, kWaitBound));

			// Negative control while stopped == true: crossing holds and sets submitHoldoff without submitting to worker.
			auto stoppedWorker = std::make_shared<NlsPipelinePreparation>();
			ActiveWorkerOf(ctrl) = stoppedWorker;
			Assert::IsFalse(ctrl.Evaluate(1, 0.3f, ctx, [&]() { return cA; }).hold);
			const auto stoppedDecision = ctrl.Evaluate(1, 0.0f, ctx, [&]() { return offContract; });
			Assert::IsTrue(stoppedDecision.hold, L"stopped controller still holds on polarity crossing");
			Assert::IsTrue(stoppedWorker->Get(offKey) == NlsPipelinePreparation::Status::Missing,
				L"negative control: stopped == true must suppress background worker submission");

			// Stop() clears the 250 ms submitHoldoff and resets baseline; Resume() re-arms background worker submission.
			ctrl.Stop();
			ctrl.Resume();
			auto resumedWorker = std::make_shared<NlsPipelinePreparation>();
			ActiveWorkerOf(ctrl) = resumedWorker;
			Assert::IsFalse(ctrl.Evaluate(1, 0.3f, ctx, [&]() { return cA; }).hold);
			const auto resumedDecision = ctrl.Evaluate(1, 0.0f, ctx, [&]() { return offContract; });
			Assert::IsTrue(resumedDecision.hold, L"Resume() crossing must hold while background job compiles");
			Assert::IsTrue(ctrl.Pending(), L"Resume() crossing must mark controller Pending()");
			Assert::IsTrue(resumedWorker->Get(offKey) != NlsPipelinePreparation::Status::Missing,
				L"Resume() must re-enable background worker submission");
			Assert::IsTrue(WaitFor([&]() {
				const auto st = resumedWorker->Get(offKey);
				return st == NlsPipelinePreparation::Status::Ready || st == NlsPipelinePreparation::Status::Failed;
			}, kWaitBound));
			ctrl.Stop();
		}
	};
}
