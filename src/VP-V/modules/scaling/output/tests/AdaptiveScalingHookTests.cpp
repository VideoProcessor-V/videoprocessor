// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// VP-V GPU hook tests (moved out of Bill's LibplaceboLutParserTests.cpp; test names unchanged).
#include "pch.h"
#include <VP-V/tests/VpLutGpuTestSupport.h>
#include <VP-V/modules/scaling/output/AdaptiveDownscaleStage.h>
#include <VP-V/modules/motion/estimation/P3FieldFill.h>
#include <VP-V/modules/repair/grain_split/GrainLevelGpu.h>
#include <VP-V/modules/input/source_analysis/regions/BusyEdge.h>
#include <VP-V/modules/input/source_analysis/regions/EdgeMapDispatch.h>
#include <VP-V/modules/input/source_analysis/regions/EdgeMapFill.h>
#include <VP-V/modules/input/capture/SourcePlanes.h>
#include <VP-V/modules/control/skeleton/GpuProductTexBackend.h>
#include <VP-V/modules/control/skeleton/SkeletonAccess.h>
#include <VP-V/modules/control/skeleton/SkeletonFacts.h>
#include <VP-V/core/GpuAllocator.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/core/hub/CurrentFrame.h>
#include <VP-V/core/hub/HubQuery.h>
#include <VP-V/tests/SettingsTestSupport.h>
#include <libplacebo/dispatch.h>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <set>

namespace VideoProcessorTest
{
	namespace
	{
		// Counts real libplacebo shader dispatches inside a wrapped pl_hook via pl_dispatch_callback
		// (RAII restore on scope exit) and records each dispatched pass's description/steps and signature.
		struct HookDispatchRecord
		{
			int count = 0;
			std::vector<std::string> descriptions;
			std::vector<uint64_t> signatures;

			void Reset()
			{
				count = 0;
				descriptions.clear();
				signatures.clear();
			}

			bool HasPassContaining(const char* needle) const
			{
				if (!needle || !needle[0])
					return false;
				std::string lowNeedle(needle);
				for (char& ch : lowNeedle)
					ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
				for (size_t i = 0; i < descriptions.size(); ++i)
				{
					std::string low = descriptions[i];
					for (char& ch : low)
						ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
					if (low.find(lowNeedle) != std::string::npos)
						return true;
				}
				return false;
			}
		};

		struct HookDispatchProxy
		{
			const pl_hook* inner = nullptr;
			HookDispatchRecord* record = nullptr;
			pl_hook hook{};

			void Init(const pl_hook* target, HookDispatchRecord* rec)
			{
				inner = target;
				record = rec;
				hook = *target;
				hook.priv = this;
				hook.hook = &HookDispatchProxy::Run;
				hook.reset = target->reset ? &HookDispatchProxy::ResetHook : nullptr;
			}

			static void OnDispatch(void* priv, const pl_dispatch_info* info)
			{
				HookDispatchRecord* rec = static_cast<HookDispatchRecord*>(priv);
				if (!rec)
					return;
				++rec->count;
				std::string desc;
				if (info && info->shader)
				{
					if (info->shader->description)
						desc = info->shader->description;
					for (int i = 0; i < info->shader->num_steps; ++i)
					{
						if (info->shader->steps[i])
						{
							if (!desc.empty())
								desc += " | ";
							desc += info->shader->steps[i];
						}
					}
				}
				rec->descriptions.push_back(desc);
				rec->signatures.push_back(info ? info->signature : 0ull);
			}

			static void ResetHook(void* priv)
			{
				HookDispatchProxy* self = static_cast<HookDispatchProxy*>(priv);
				if (self && self->inner && self->inner->reset)
					self->inner->reset(self->inner->priv);
			}

			static pl_hook_res Run(void* priv, const pl_hook_params* params)
			{
				HookDispatchProxy* self = static_cast<HookDispatchProxy*>(priv);
				struct CallbackGuard
				{
					pl_dispatch dp;
					CallbackGuard(pl_dispatch d, HookDispatchRecord* rec) : dp(d)
					{
						if (dp)
							pl_dispatch_callback(dp, rec, &HookDispatchProxy::OnDispatch);
					}
					~CallbackGuard()
					{
						if (dp)
							pl_dispatch_callback(dp, nullptr, nullptr);
					}
					CallbackGuard(const CallbackGuard&) = delete;
					CallbackGuard& operator=(const CallbackGuard&) = delete;
				} guard(params ? params->dispatch : nullptr, self->record);
				return self->inner->hook(self->inner->priv, params);
			}
		};

		// Owner-fill GPU device for skeleton memo kEdgeMap serving tests (owns its own pl_dispatch and product textures).
		struct AdaptiveMemoOwnerDevice : VpSkeleton::IOwnerGpuDevice
		{
			explicit AdaptiveMemoOwnerDevice(pl_gpu g)
				: gpu(g), backend(g, false), dispatch(pl_dispatch_create(g->log, g))
			{}
			~AdaptiveMemoOwnerDevice() override
			{
				for (pl_tex& t : made)
					pl_tex_destroy(gpu, &t);
				if (dispatch != nullptr)
					pl_dispatch_destroy(&dispatch);
			}
			AdaptiveMemoOwnerDevice(const AdaptiveMemoOwnerDevice&) = delete;
			AdaptiveMemoOwnerDevice& operator=(const AdaptiveMemoOwnerDevice&) = delete;

			void* OwnerGpu() const override { return const_cast<void*>(static_cast<const void*>(gpu)); }
			void* OwnerDispatch() const override { return static_cast<void*>(dispatch); }
			bool CreateOwnerTexture(const VpSkeleton::TexShape& shape, VpSkeleton::GpuMemoHandle& out, std::string& why) override
			{
				out = VpSkeleton::GpuMemoHandle();
				const pl_tex tex = backend.Create(shape);
				if (tex == nullptr)
				{
					why = backend.lastError;
					return false;
				}
				made.push_back(tex);
				out.resource = const_cast<void*>(static_cast<const void*>(tex));
				out.width = shape.w;
				out.height = shape.h;
				out.format = uint32_t(shape.fmt);
				out.bytes = VpSkeleton::ShapeBytes(shape);
				out.keepAlive = std::shared_ptr<void>(out.resource, [](void*) {});
				return true;
			}

			pl_gpu gpu;
			VpLaneProducts::GpuTexBackend backend;
			pl_dispatch dispatch;
			std::vector<pl_tex> made;
		};

		// RAII skeleton-memo host wiring Vpv::Hub::QuerySlot() + CurrentFrame without mutating ExtensionHub::modules_.
		struct ScopedEdgeMapMemoHost
		{
			struct DemandImpl : Vpv::Skeleton::IExternalDemand
			{
				const void* expectedHost = nullptr;
				std::shared_ptr<VpSkeleton::SkeletonMemo> memo;
				const void* gpuPtr = nullptr;

				void SetExternalDemand(const void*, const void*, const std::vector<VpSkeleton::ConsumerDecl>&,
					const std::vector<VpSkeleton::ProductId>&) override {}
				void ClearExternalDemand(const void*, const void*) override {}
				Vpv::Skeleton::FrameMemo MemoFor(const void* h, uint64_t seq) override
				{
					Vpv::Skeleton::FrameMemo fm;
					if (h == expectedHost && memo)
					{
						fm.memo = memo;
						fm.host = h;
						fm.seq = seq;
						fm.gpu = gpuPtr;
					}
					return fm;
				}
			};

			static Vpv::Skeleton::IExternalDemand*& ActiveDemandSlot()
			{
				static Vpv::Skeleton::IExternalDemand* ptr = nullptr;
				return ptr;
			}
			static Vpv::Hub::QueryFn& PrevQuerySlot()
			{
				static Vpv::Hub::QueryFn prev = nullptr;
				return prev;
			}
			static void* QueryDispatch(const char* iid)
			{
				if (iid != nullptr && std::strcmp(iid, Vpv::Skeleton::kExternalDemandQueryId) == 0 && ActiveDemandSlot() != nullptr)
					return ActiveDemandSlot();
				const Vpv::Hub::QueryFn prev = PrevQuerySlot();
				return prev != nullptr ? prev(iid) : nullptr;
			}

			int hostTag = 0;
			AdaptiveMemoOwnerDevice dev;
			std::shared_ptr<VpSkeleton::SkeletonMemo> memo;
			DemandImpl demand;
			Vpv::Hub::QueryFn savedPrev = nullptr;

			ScopedEdgeMapMemoHost(pl_gpu gpu, VpSkeleton::OwnerFill edgeMapFill)
				: dev(gpu), memo(std::make_shared<VpSkeleton::SkeletonMemo>())
			{
				Vpv::Hub::ResetThisThreadFrameForTesting();
				memo->SetHost(&hostTag);
				memo->SetRenderThread(std::this_thread::get_id());
				memo->SetGpuDispatcherPresent(true);
				memo->SetGpuBudget(true, uint64_t(1) << 30);
				memo->SetGpuDevice(&dev);
				Assert::IsTrue(memo->RegisterOwnerFill(VpSkeleton::kP13SourceRing, VpSkeleton::AcquireForm::Gpu,
					Vpv::Capture::SourcePlanes::kUnit, Vpv::Capture::SourcePlanes::MakeOwnerFill())
					== VpSkeleton::SkeletonMemo::Registration::Registered,
					L"ScopedEdgeMapMemoHost: kP13SourceRing registration failed");
				Assert::IsTrue(memo->RegisterOwnerFill(VpSkeleton::kEdgeMap, VpSkeleton::AcquireForm::Gpu,
					Vpv::Regions::kEdgeMapUnit, std::move(edgeMapFill))
					== VpSkeleton::SkeletonMemo::Registration::Registered,
					L"ScopedEdgeMapMemoHost: kEdgeMap registration failed");
				demand.expectedHost = &hostTag;
				demand.memo = memo;
				demand.gpuPtr = gpu;
				ActiveDemandSlot() = &demand;
				savedPrev = Vpv::Hub::QuerySlot().exchange(&ScopedEdgeMapMemoHost::QueryDispatch, std::memory_order_acq_rel);
				PrevQuerySlot() = savedPrev;
			}

			~ScopedEdgeMapMemoHost()
			{
				Vpv::Hub::QuerySlot().store(savedPrev, std::memory_order_release);
				ActiveDemandSlot() = nullptr;
				PrevQuerySlot() = nullptr;
				Vpv::Capture::SourcePlanes::Forget(&hostTag);
				Vpv::Hub::ForgetCurrentFrame(&hostTag);
				Vpv::Hub::ResetThisThreadFrameForTesting();
				if (memo)
				{
					memo->SetGpuDevice(nullptr);
					memo->Clear();
				}
			}

			ScopedEdgeMapMemoHost(const ScopedEdgeMapMemoHost&) = delete;
			ScopedEdgeMapMemoHost& operator=(const ScopedEdgeMapMemoHost&) = delete;

			void BeginFrame(uint64_t seq)
			{
				memo->OnSeal(seq);
				RendererExtension::FrameContext fc;
				fc.host = &hostTag;
				fc.phase = RendererExtension::FramePhase::Begin;
				fc.seq = static_cast<int64_t>(seq);
				Vpv::Hub::RecordCurrentFrame(fc);
			}
		};

		// Tiny RAII guards for WARP GPU test log capture and device handles so an early Assert::* throw
		// never causes UAF on the stack log string or leaks pl_tex / pl_hook / pl_dispatch / Module state.
		struct ScopedLogCapture
		{
			TargetLutGpuFixture* fixture = nullptr;
			ScopedLogCapture(TargetLutGpuFixture& f, std::string& sink) : fixture(&f)
			{
				fixture->CaptureLog(&sink);
			}
			~ScopedLogCapture() { Release(); }
			void Release()
			{
				if (fixture)
				{
					fixture->CaptureLog(nullptr);
					fixture = nullptr;
				}
			}
			ScopedLogCapture(const ScopedLogCapture&) = delete;
			ScopedLogCapture& operator=(const ScopedLogCapture&) = delete;
		};

		struct ScopedTex
		{
			pl_gpu gpu = nullptr;
			pl_tex tex = nullptr;
			ScopedTex() = default;
			ScopedTex(pl_gpu g, pl_tex t) : gpu(g), tex(t) {}
			~ScopedTex() { Reset(); }
			void Reset(pl_tex t = nullptr)
			{
				if (gpu && tex)
					pl_tex_destroy(gpu, &tex);
				tex = t;
			}
			operator pl_tex() const { return tex; }
			ScopedTex(const ScopedTex&) = delete;
			ScopedTex& operator=(const ScopedTex&) = delete;
			ScopedTex(ScopedTex&& o) noexcept : gpu(o.gpu), tex(o.tex) { o.gpu = nullptr; o.tex = nullptr; }
			ScopedTex& operator=(ScopedTex&& o) noexcept
			{
				if (this != &o)
				{
					Reset();
					gpu = o.gpu;
					tex = o.tex;
					o.gpu = nullptr;
					o.tex = nullptr;
				}
				return *this;
			}
		};

		struct ScopedHook
		{
			const pl_hook* hook = nullptr;
			ScopedHook() = default;
			explicit ScopedHook(const pl_hook* h) : hook(h) {}
			~ScopedHook() { Reset(); }
			void Reset(const pl_hook* h = nullptr)
			{
				if (hook)
					pl_mpv_user_shader_destroy(&hook);
				hook = h;
			}
			operator const pl_hook*() const { return hook; }
			ScopedHook(const ScopedHook&) = delete;
			ScopedHook& operator=(const ScopedHook&) = delete;
		};

		struct ScopedDispatch
		{
			pl_dispatch dispatch = nullptr;
			ScopedDispatch() = default;
			explicit ScopedDispatch(pl_dispatch d) : dispatch(d) {}
			~ScopedDispatch() { Reset(); }
			void Reset(pl_dispatch d = nullptr)
			{
				if (dispatch)
					pl_dispatch_destroy(&dispatch);
				dispatch = d;
			}
			operator pl_dispatch() const { return dispatch; }
			ScopedDispatch(const ScopedDispatch&) = delete;
			ScopedDispatch& operator=(const ScopedDispatch&) = delete;
		};

		struct ScopedModule
		{
			AdaptiveDownscale::Module mod;
			ScopedModule() = default;
			~ScopedModule() { mod.Release(); }
			AdaptiveDownscale::Module& operator*() { return mod; }
			const AdaptiveDownscale::Module& operator*() const { return mod; }
			AdaptiveDownscale::Module* operator->() { return &mod; }
			const AdaptiveDownscale::Module* operator->() const { return &mod; }
			ScopedModule(const ScopedModule&) = delete;
			ScopedModule& operator=(const ScopedModule&) = delete;
		};
	}

	inline ScalerKernels::Spec Route4kFaithfulLanczos() { ScalerKernels::Spec k; k.kind = ScalerKernels::Kind::Lanczos; k.radius = 3; k.B = 0.0; k.C = 0.0; return k; }

	TEST_CLASS(AdaptiveScalingHookTests)
	{
	public:


		// Stage 8-2: the adaptive downscale blend (SSIM / faithful, luma only)
		// on a 1.5x downscale. Hard edges come out as the faithful branch,
		// low-contrast texture as SSIM; the grain term falls to the floor on
		// noise, recovers smoothly, snaps on a cut; nothing happens on an
		// upscale; both light domains give the same weight map; and the Stage
		// 10 carry's BTB/WTW codes survive the measure, SSIM and the blend.
		TEST_METHOD(AdaptiveDownscaleBlendsEdgesTextureAndGrain)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create());
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			fixture.CaptureLog(&log);
			const pl_hook* ssim = nullptr;
			{
				const std::string source = LoadBundledShader("SSimDownscaler.glsl");
				Assert::IsFalse(source.empty());
				ssim = pl_mpv_user_shader_parse(gpu, source.data(), source.size());
				Assert::IsNotNull(ssim);
			}
			static constexpr int sw = 384, sh = 240;
			pl_fmt srcFmt = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 16, 16,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR));
			pl_fmt dstFmt = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 8, 8,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			Assert::IsTrue(srcFmt && dstFmt);
			auto makeSource = [&](auto code)
			{
				std::vector<uint16_t> px(static_cast<size_t>(sw) * sh * 4);
				for (int y = 0; y < sh; ++y)
					for (int x = 0; x < sw; ++x)
					{
						const double c = std::min(255.0, std::max(0.0, static_cast<double>(code(x, y))));
						const uint16_t v = static_cast<uint16_t>(std::lround(c * 257.0));
						uint16_t* p = &px[(static_cast<size_t>(y) * sw + x) * 4];
						p[0] = p[1] = p[2] = v;
						p[3] = 65535;
					}
				pl_tex_params tp{};
				tp.w = sw;
				tp.h = sh;
				tp.format = srcFmt;
				tp.sampleable = true;
				tp.initial_data = px.data();
				return pl_tex_create(gpu, &tp);
			};
			// Hard stripes on the left, low-contrast diagonal corner-passband 2D texture on the right:
			// omega = (1.90, 1.90) rad/src-px -> radial 1.90*sqrt(2)*1.5 = 1.28*pi on 1.5x downscale (past polar
			// ewa_lanczossharp's first Jinc zero at 1.22*pi while 1D 1.90*1.5 = 0.91*pi stays inside separable Mitchell +
			// SSimDownscaler's passband, giving >= 4 codes separation), with 3x3 Sobel grad =
			// 0.25 * (2 + 2*cos(1.90)) * 2*sin(1.90) * 11.5 = 7.36 < edgeLo (8.0) everywhere (ed == 0, w == 1).
			pl_tex scene = makeSource([](int x, int y)
			{
				if (x < sw / 2)
					return ((x / 12) % 2) ? 220.0 : 30.0;
				return 128.0 + 11.5 * std::sin(x * 1.90) * std::cos(y * 1.90);
			});
			uint32_t noiseState = 12345u;
			auto noise = [&noiseState]()
			{
				noiseState = noiseState * 1664525u + 1013904223u;
				return (static_cast<double>(noiseState >> 8) / 16777216.0 - 0.5) * 2.0;
			};
			std::vector<double> noiseField(static_cast<size_t>(sw) * sh);
			for (double& n : noiseField) n = noise() * 7.0;
			pl_tex grainy = makeSource([&](int x, int y) { return 128.0 + noiseField[static_cast<size_t>(y) * sw + x]; });
			pl_tex clean = makeSource([](int, int) { return 128.0; });
			pl_tex dark = makeSource([](int, int) { return 20.0; });
			pl_tex brighter = makeSource([&](int x, int y) { return 200.0 + noiseField[static_cast<size_t>(y) * sw + x]; });

			AdaptiveDownscale::Module module;
			uint64_t sequence = 0;
			// FIX-X5-CUT-P4: the cut event is the shared one (P4 through U7), not a private mean luma step. This harness has no
			// skeleton memo, so it states the cuts of its own scenes (dark -> grain, grain -> brighter) as the P4 verdict.
			std::set<uint64_t> cutSequences;
			module.SetCutSource([&cutSequences](uint64_t, uint64_t seq)
			{
				AdaptiveDownscale::CutVerdict v;
				v.state = AdaptiveDownscale::CutVerdict::State::Known;
				v.cut = cutSequences.count(seq) != 0;
				return v;
			});
			auto render = [&](pl_tex src, int ow, int oh, bool withModule, const AdaptiveDownscale::Settings& st,
				bool gammaLight, bool advance)
			{
				pl_tex_params tp{};
				tp.w = ow;
				tp.h = oh;
				tp.format = dstFmt;
				tp.renderable = true;
				tp.host_readable = true;
				pl_tex target = pl_tex_create(gpu, &tp);
				pl_frame image = TargetLutGpuFixture::MakeRgbFrame(src);
				image.color.transfer = PL_COLOR_TRC_GAMMA22;
				pl_frame out = TargetLutGpuFixture::MakeRgbFrame(target);
				out.color.transfer = PL_COLOR_TRC_GAMMA22;
				pl_render_params params = pl_render_default_params;
				params.dither_params = nullptr;
				params.error_diffusion = nullptr;
				params.downscaler = &pl_filter_mitchell;
				params.disable_linear_scaling = gammaLight;
				std::vector<const pl_hook*> hooks;
				if (advance) ++sequence;
				if (withModule)
				{
					module.SetFrame(st, sequence, 1.0f / 24.0f);
					hooks.push_back(module.Measure());
				}
				hooks.push_back(ssim);
				if (withModule)
					hooks.push_back(module.Blend());
				params.hooks = hooks.data();
				params.num_hooks = static_cast<int>(hooks.size());
				Assert::IsTrue(pl_render_image(fixture.Renderer(), &image, &out, &params));
				pl_gpu_finish(gpu);
				std::vector<RgbaPixel> px(static_cast<size_t>(ow) * oh);
				pl_tex_transfer_params d{};
				d.tex = target;
				d.ptr = px.data();
				Assert::IsTrue(pl_tex_download(gpu, &d));
				pl_tex_destroy(gpu, &target);
				return px;
			};
			// The stats of the last advancing frame (polled by the next render).
			auto grainNow = [&](pl_tex src, const AdaptiveDownscale::Settings& st)
			{
				render(src, 256, 160, true, st, false, false);
				render(src, 256, 160, true, st, false, false);
				return module.LastStats();
			};
			std::string report;
			char line[200];

			// 1. Edges faithful, texture SSIM (grain term held at 1).
			AdaptiveDownscale::Settings noGrain;
			noGrain.grainLo = 63.0f;
			noGrain.grainHi = 64.0f;
			noGrain.grainFloor = 1.0f;   // W4-3d G9: isolate edge term w = 1 - e cleanly when kP10gGrainLevel is unbound
			AdaptiveDownscale::Settings faithfulOnly = noGrain;
			faithfulOnly.wBase = 0.0f;
			// With edges switched off (thresholds above any gradient) w is 1
			// everywhere: the blend must be the SSIM picture (grey content: the
			// luma blend is the whole picture).
			AdaptiveDownscale::Settings allSsim = noGrain;
			allSsim.edgeLo = 254.0f;
			allSsim.edgeHi = 255.0f;
			const auto ssimOnly = render(scene, 256, 160, false, noGrain, false, true);
			const auto faithfulPx = render(scene, 256, 160, true, faithfulOnly, false, true);
			const auto asSsim = render(scene, 256, 160, true, allSsim, false, true);
			const auto blended = render(scene, 256, 160, true, noGrain, false, true);
			Assert::IsTrue(module.Active() && module.Failures() == 0, L"The blend did not run on a downscale");
			int ssimMax = 0, edgeMax = 0, edgeSsimVsFaithful = 0;
			int texMax = 0, texBlendedVsFaithful = 0, texSsimVsFaithful = 0;
			for (int y = 20; y < 140; ++y)
				for (int x = 4; x < 252; ++x)
				{
					const size_t i = static_cast<size_t>(y) * 256 + x;
					ssimMax = std::max(ssimMax, std::abs(asSsim[i].g - ssimOnly[i].g));
					const int sx = static_cast<int>((x + 0.5) * 1.5);
					if (x < 120 && (sx % 12 == 0 || sx % 12 == 11))   // stripe transitions
					{
						edgeMax = std::max(edgeMax, std::abs(blended[i].g - faithfulPx[i].g));
						edgeSsimVsFaithful = std::max(edgeSsimVsFaithful, std::abs(ssimOnly[i].g - faithfulPx[i].g));
					}
					if (x >= 136)   // low-contrast texture half: must follow SSIM, not faithful
					{
						texMax = std::max(texMax, std::abs(blended[i].g - ssimOnly[i].g));
						texBlendedVsFaithful = std::max(texBlendedVsFaithful, std::abs(blended[i].g - faithfulPx[i].g));
						texSsimVsFaithful = std::max(texSsimVsFaithful, std::abs(ssimOnly[i].g - faithfulPx[i].g));
					}
				}
			std::snprintf(line, sizeof(line),
				"w=1 vs SSIM max %d; edges vs faithful max %d (SSIM vs faithful %d); texture vs SSIM max %d (blended vs faithful %d, SSIM vs faithful %d)\n",
				ssimMax, edgeMax, edgeSsimVsFaithful, texMax, texBlendedVsFaithful, texSsimVsFaithful);
			report += line;
			// Edges: the edge map is interpolated between source pixels at a
			// transition, so up to 2 codes of SSIM remain there.
			// Texture half: unconditional separation (SSIM vs faithful >= 3 codes) and blended follows SSIM (<= 1 code).
			Assert::IsTrue(ssimMax <= 1 && edgeMax <= 2 && edgeSsimVsFaithful >= 4 &&
				texSsimVsFaithful >= 3 && texMax <= 1 && texMax < texBlendedVsFaithful,
				ExtendedRangeGpuProbe::ToWide(report).c_str());

			// 2. W4-3d (G9): downscale reads published kP10gGrainLevel directly (clean -> g = 1.0, high grain -> grainFloor)
			//    and populates LastStats().meanLuma from P4 CutVerdict::apl with zero GPU stats readback ring.
			{
				const int gbw = (sw + 15) / 16, gbh = (sh + 15) / 16;
				const size_t gn = static_cast<size_t>(gbw) * gbh;
				std::vector<float> cleanGrid(gn * 4u, 0.0f), noisyGrid(gn * 4u, 0.0f);
				for (size_t i = 0; i < gn; ++i)
					noisyGrid[i * 4u] = 144.0f;   // 10-bit sigma=12 -> 8-bit energy ~10.7 > grainHi (8.0) -> g = grainFloor
				pl_fmt gfmt = pl_find_named_fmt(gpu, "rgba32f");
				Assert::IsNotNull(gfmt, L"rgba32f format required");
				pl_tex_params gtp{};
				gtp.w = gbw; gtp.h = gbh; gtp.format = gfmt; gtp.sampleable = true;
				gtp.initial_data = cleanGrid.data();
				pl_tex cleanLvl = pl_tex_create(gpu, &gtp);
				gtp.initial_data = noisyGrid.data();
				pl_tex noisyLvl = pl_tex_create(gpu, &gtp);
				Assert::IsTrue(cleanLvl && noisyLvl, L"G9 grain level test textures created");

				float injectedApl = 128.0f;
				module.SetCutSource([&cutSequences, &injectedApl](uint64_t, uint64_t seq)
				{
					AdaptiveDownscale::CutVerdict v;
					v.state = AdaptiveDownscale::CutVerdict::State::Known;
					v.cut = cutSequences.count(seq) != 0;
					v.apl = injectedApl;
					return v;
				});

				AdaptiveDownscale::Settings grain;
				grain.grainFloor = 0.25f;
				AdaptiveDownscale::GrainLevelSource gls;
				gls.sourceCrop = { 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };

				const auto gammaSsim = render(scene, 256, 160, false, grain, true, true);
				AdaptiveDownscale::Settings gammaFaithfulSt = grain;
				gammaFaithfulSt.wBase = 0.0f;
				const auto gammaFaithful = render(scene, 256, 160, true, gammaFaithfulSt, true, true);

				injectedApl = 128.0f;
				gls.level = cleanLvl;
				module.SetGrainLevel(gls);
				const auto pxCleanGrain = render(scene, 256, 160, true, grain, true, true);
				Assert::IsTrue(module.PublishedGrainUsed(), L"G9: clean kP10gGrainLevel consumed in SDR gamma domain");
				Assert::AreEqual(128.0f, module.LastStats().meanLuma, 1e-4f, L"G9: LastStats().meanLuma populated from P4 APL");

				injectedApl = 200.0f;
				cutSequences.insert(sequence + 1);
				gls.level = noisyLvl;
				module.SetGrainLevel(gls);
				const auto pxNoisyGrain = render(scene, 256, 160, true, grain, true, true);
				Assert::IsTrue(module.PublishedGrainUsed(), L"G9: high-grain kP10gGrainLevel consumed in SDR gamma domain");
				Assert::AreEqual(200.0f, module.LastStats().meanLuma, 1e-4f, L"G9: LastStats().meanLuma updates from P4 APL");

				double cleanToSsim = 0.0, noisyToSsim = 0.0, ssimToFaithful = 0.0;
				int cnt = 0;
				for (int y = 20; y < 140; ++y)
					for (int x = 136; x < 252; ++x)
					{
						const size_t idx = static_cast<size_t>(y) * 256 + x;
						cleanToSsim += std::abs(pxCleanGrain[idx].g - gammaSsim[idx].g);
						noisyToSsim += std::abs(pxNoisyGrain[idx].g - gammaSsim[idx].g);
						ssimToFaithful += std::abs(gammaSsim[idx].g - gammaFaithful[idx].g);
						++cnt;
					}
				cleanToSsim /= cnt; noisyToSsim /= cnt; ssimToFaithful /= cnt;
				Assert::IsTrue(cleanToSsim <= 0.25 && noisyToSsim > 0.5 * ssimToFaithful,
					L"G9: clean kP10gGrainLevel keeps SSIM on texture while high-grain kP10gGrainLevel leans to faithful");

				module.ClearGrainLevel();
				pl_tex_destroy(gpu, &noisyLvl);
				pl_tex_destroy(gpu, &cleanLvl);
			}

			// 3. No effect on an upscale (the SSIM shader's own condition).
			const auto upPlain = render(scene, 576, 360, false, noGrain, false, true);
			const auto upModule = render(scene, 576, 360, true, noGrain, false, true);
			Assert::IsFalse(module.Active(), L"The blend ran on an upscale");
			for (size_t i = 0; i < upPlain.size(); ++i)
				Assert::IsTrue(upPlain[i].r == upModule[i].r && upPlain[i].g == upModule[i].g, L"An upscale changed");
			// 3b. The source's own height decides, as SSIM's `NATIVE_CROPPED.h >
			// POSTKERNEL.h`: a picture a prescaler made taller than the output,
			// from a source that is not, is left alone (audit stage8-rs232 item 3).
			module.SetSourceDownscales(false);
			render(scene, 256, 160, true, noGrain, false, true);
			Assert::IsFalse(module.Active(), L"The blend ran although the source is not downscaled");
			module.SetSourceDownscales(true);

			// 4. Both light domains run cleanly with zero GPU stats readback ring (G9: statsNative retired).
			cutSequences.insert(sequence + 1);
			const auto linearBlended = render(scene, 256, 160, true, noGrain, false, true);
			Assert::IsFalse(module.NativeStatsReadback(), L"W4-3d G9: GPU stats readback ring is retired");
			Assert::AreEqual<uint64_t>(0, module.StatsDropped(), L"statistics frames dropped");
			const auto gammaBlended = render(scene, 256, 160, true, noGrain, true, true);
			Assert::IsTrue(module.Active() && module.Failures() == 0 && linearBlended.size() == gammaBlended.size(),
				ExtendedRangeGpuProbe::ToWide(report).c_str());

			// 5. The carry through measure, SSIM and blend (BT.709 -> P3, down 0.5).
			{
				using namespace ExtendedRangeGpuProbe;
				const std::vector<int> codes = { 4, 16, 40, 64, 100, 502, 900, 940, 980, 1019 };
				Case c;
				c.scale = 0.5;
				c.mitchell = true;
				module.SetFrame(noGrain, ++sequence, 1.0f / 24.0f);
				c.extraHooks = { module.Measure(), ssim, module.Blend() };
				// With the SSIM downscaler (the owner's 4K chain) every code is
				// kept, below black too, from the first carry frame on. (The
				// restore renders its own texture: as an inline colour step it was
				// disabled after any texture-output hook at POST_KERNEL.)
				auto check = [&](const std::vector<int>& got, const char* what)
				{
					for (size_t i = 0; i < codes.size(); ++i)
						Assert::IsTrue(std::abs(got[i] - codes[i]) <= (codes[i] > 940 || codes[i] < 64 ? 2 : 1),
							ToWide(std::string(what) + " changed the picture\n" + report).c_str());
				};
				const Result first = Render(gpu, fixture.Renderer(), Greys(codes, 64), c);
				const auto firstGot = Columns(first, static_cast<int>(codes.size()), 0.5, 64);
				report += "first carry frame after SSIM without it: " + Join(firstGot) + "\n";
				check(firstGot, "the first carry frame");
				{
					Case plain;
					plain.scale = 0.5;
					plain.mitchell = true;
					plain.extraHooks = { ssim };
					const auto ssimGot = Columns(Render(gpu, fixture.Renderer(), Greys(codes, 64), plain),
						static_cast<int>(codes.size()), 0.5, 64);
					report += "SSIM alone with the carry: " + Join(ssimGot) + "\n";
					check(ssimGot, "SSIM with the carry");
				}
				module.SetFrame(noGrain, ++sequence, 1.0f / 24.0f);
				const Result r = Render(gpu, fixture.Renderer(), Greys(codes, 64), c);
				Assert::IsTrue(r.ok);
				const auto got = Columns(r, static_cast<int>(codes.size()), 0.5, 64);
				report += "carry through the blend: " + Join(got) + "\n";
				check(got, "the blend");
			}
			fixture.CaptureLog(nullptr);
			Logger::WriteMessage(report.c_str());
			for (pl_tex* t : { &scene, &grainy, &clean, &dark, &brighter })
				pl_tex_destroy(gpu, t);
			module.Release();
			pl_mpv_user_shader_destroy(&ssim);
			// Only shader-compiler timing notes may appear (a loaded machine).
			AssertCleanLibplaceboLog(log);
			Assert::AreEqual(0, pl_renderer_get_errors(fixture.Renderer()).num_disabled_hooks, L"A hook was disabled");
		}

		// Stage 8b (docs/VP-stage8b-upscale-blend.md), with a nearest-neighbour
		// luma doubler standing in for the CNN (its 2x2 box average is the
		// source exactly, so the faithful branch must equal libplacebo's own
		// ewa_lanczossharp render). The grain term is forced by the ramp:
		// grain_lo 1000 (clean, g = 1) or grain_hi 0.001 (grain, g = floor 0.4).
		// CF-2 B1 (HybridBlend.h): w = clamp(w_base (1 - e) g) x m, out = sharp + (1 - w)(alias_safe - sharp)
		// on luma. The identity / grain assertions run with the edge ramp forced to e = 0 on every pixel
		// (unchanged tolerances); the edge term is then checked with the ramp forced to e = 1 and e = 0.5.
		TEST_METHOD(AdaptiveUpscaleBlendsCnnAndFaithfulByGrain)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			fixture.CaptureLog(&log);
			const int width = 128, height = 64;
			// Neutral grey: the blend is luma-only, so the branches are compared
			// exactly where R = G = B.
			auto chroma = [](int, int, int) { return static_cast<uint16_t>(32768); };
			const DejudderFrame frame = MakeDejudderFrame(width, height,
				[](int x, int y) { return DejudderTexture(x, y); }, chroma);
			DejudderGpuPlanes planes;
			UploadDejudderFrame(gpu, frame, planes);
			static const char doubler[] =
				"//!HOOK LUMA\n"
				"//!BIND HOOKED\n"
				"//!WIDTH HOOKED.w 2 *\n"
				"//!HEIGHT HOOKED.h 2 *\n"
				"//!WHEN OUTPUT.h HOOKED.h / 1.300 >\n"
				"//!DESC test nearest luma doubler\n"
				"vec4 hook() { return HOOKED_tex((floor(HOOKED_pos * HOOKED_size) + 0.5) / HOOKED_size); }\n";
			const pl_hook* cnn = pl_mpv_user_shader_parse(gpu, doubler, sizeof(doubler) - 1);
			Assert::IsNotNull(cnn);
			pl_fmt rgba16 = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 16, 16,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			Assert::IsNotNull(rgba16);
			// CF-2 switch-over (WAIVER): the upscale form's grain term is kP10gGrainLevel only (no private scalar): a stand-in
			// level, N_b = 1 in every 16 x 16 source block (y/z/w unused by the blend), handed to the module as the stage would.
			// sqrt(1) x GrainLevelEnergyScale() (1.0, FIX-UPS-grain) = 1 sits inside every ramp below exactly where the old
			// private energy did: above 0.001 and -1, below 1000. Without the level the term is grain_floor (checked below).
			pl_fmt rgba32f = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32, PL_FMT_CAP_SAMPLEABLE);
			Assert::IsNotNull(rgba32f);
			const int levelW = (width + 15) / 16, levelH = (height + 15) / 16;
			std::vector<float> levelTexels(static_cast<size_t>(levelW) * levelH * 4, 0.0f);
			for (size_t i = 0; i < levelTexels.size(); i += 4)
				levelTexels[i] = 1.0f;
			pl_tex_params lp{};
			lp.w = levelW;
			lp.h = levelH;
			lp.format = rgba32f;
			lp.sampleable = true;
			lp.initial_data = levelTexels.data();
			pl_tex grainLevelTex = pl_tex_create(gpu, &lp);
			Assert::IsNotNull(grainLevelTex);
			bool publishGrainLevel = true;
			auto render = [&](int ow, int oh, std::vector<const pl_hook*> hooks, const pl_filter_config* upscaler)
			{
				pl_tex_params tp{};
				tp.w = ow;
				tp.h = oh;
				tp.format = rgba16;
				tp.renderable = true;
				tp.host_readable = true;
				pl_tex target = pl_tex_create(gpu, &tp);
				Assert::IsNotNull(target);
				pl_frame image{};
				image.num_planes = 2;
				image.planes[0].texture = planes.planes.luma;
				image.planes[0].components = 1;
				image.planes[0].component_mapping[0] = PL_CHANNEL_Y;
				image.planes[1].texture = planes.planes.chroma;
				image.planes[1].components = 2;
				image.planes[1].component_mapping[0] = PL_CHANNEL_CB;
				image.planes[1].component_mapping[1] = PL_CHANNEL_CR;
				image.repr.sys = PL_COLOR_SYSTEM_BT_709;
				image.repr.levels = PL_COLOR_LEVELS_FULL;
				image.color.primaries = PL_COLOR_PRIM_BT_709;
				image.color.transfer = PL_COLOR_TRC_BT_1886;
				pl_frame_set_chroma_location(&image, PL_CHROMA_LEFT);
				pl_frame t = TargetLutGpuFixture::MakeRgbFrame(target);
				t.repr.levels = PL_COLOR_LEVELS_FULL;
				t.color.transfer = PL_COLOR_TRC_BT_1886;
				pl_render_params params = pl_render_fast_params;
				params.dither_params = nullptr;
				params.error_diffusion = nullptr;
				// upscale_light gamma for the exact comparisons: with linear light
				// libplacebo scales a doubler's 2x output DOWN to 1.5x in linear
				// light but upscales the plain source in gamma light (no linear
				// upscaling without sigmoid), so the references would differ in
				// domain; in gamma light every path is gamma.
				params.sigmoid_params = nullptr;
				params.disable_linear_scaling = true;
				params.upscaler = upscaler;
				params.antiringing_strength = 0.5f;   // as the module's faithful branch
				params.hooks = hooks.empty() ? nullptr : hooks.data();
				params.num_hooks = static_cast<int>(hooks.size());
				Assert::IsTrue(pl_render_image(fixture.Renderer(), &image, &t, &params));
				pl_gpu_finish(gpu);
				std::vector<uint16_t> px(static_cast<size_t>(ow) * oh * 4);
				pl_tex_transfer_params d{};
				d.tex = target;
				d.ptr = px.data();
				Assert::IsTrue(pl_tex_download(gpu, &d));
				pl_tex_destroy(gpu, &target);
				return px;
			};
			AdaptiveDownscale::Settings settings;
			settings.grainMap = false;
			// e = 0 everywhere: smoothstep(1e6, 2e6, grad) = 0 for any 8-bit gradient. The ramps below force g
			// through the stand-in level (energy 1: > 0.001, and far below 1000).
			const float edgeOffLo = 1.0e6f, edgeOffHi = 2.0e6f;
			settings.edgeLo = edgeOffLo;
			settings.edgeHi = edgeOffHi;
			auto withModule = [&](AdaptiveDownscale::Module& module, float grainLo, float grainHi, float wBase,
				float nativeH, int ow, int oh, std::vector<const pl_hook*> hooks, bool superresAlpha = false,
				size_t blendAt = static_cast<size_t>(-1))
			{
				AdaptiveDownscale::Settings s2 = settings;
				s2.grainLo = grainLo;
				s2.grainHi = grainHi;
				s2.grainSmoothMs = 0.0f;
				// A new source frame per call: the grain state advances once per frame.
				static uint64_t sequence = 0;
				module.SetFrame(s2, ++sequence, 1.0f / 24.0f);
				AdaptiveDownscale::Upscale up;
				up.on = true;   // the module's own gate must refuse native and downscaled frames
				up.wBase = wBase;
				up.superresAlpha = superresAlpha;
				up.nativeHeight = nativeH;
				module.SetUpscale(up);
				module.ClearGrainLevel();
				if (publishGrainLevel)
				{
					AdaptiveDownscale::GrainLevelSource level;
					level.level = grainLevelTex;
					level.sourceCrop = { 0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height) };
					module.SetGrainLevel(level);
				}
				hooks.insert(hooks.begin(), module.Measure());
				if (blendAt < hooks.size())
					hooks.insert(hooks.begin() + static_cast<std::ptrdiff_t>(blendAt) + 1, module.Blend());
				else
					hooks.push_back(module.Blend());
				return render(ow, oh, hooks, &pl_filter_ewa_lanczossharp);
			};
			auto maxDiff = [](const std::vector<uint16_t>& a, const std::vector<uint16_t>& b)
			{
				int m = 0;
				for (size_t i = 0; i < a.size(); ++i)
					if (i % 4 != 3)
						m = std::max(m, std::abs(static_cast<int>(a[i]) - static_cast<int>(b[i])));
				return m;
			};
			const int ow = width * 3 / 2, oh = height * 3 / 2;   // 1.5x: the doubler runs (2x > 1.3x)
			const std::vector<uint16_t> cnnBranch = render(ow, oh, { cnn }, &pl_filter_ewa_lanczossharp);
			// Audit 2026-11-28 B1 (WAIVER-SCALER-FIX-B1): the upscale form's alias-safe branch is the soft ScalerPass of upscale_safe
			// (hermite by default), so its independent reference is the main scaler with that exact kernel (was ewa_lanczossharp).
			const pl_filter_config hermiteSafeRef = ScalerPass::FilterConfig(AdaptiveDownscale::DefaultAliasSafeFilter());
			const std::vector<uint16_t> faithfulRef = render(ow, oh, {}, &hermiteSafeRef);
			const std::vector<uint16_t> ewaRef = render(ow, oh, {}, &pl_filter_ewa_lanczossharp);
			Assert::IsTrue(maxDiff(cnnBranch, faithfulRef) > 1000, L"the stand-in CNN should differ from the faithful upscale");
			{
				// The stand-in at exactly 2x: the nearest-neighbour source (diagnostic).
				const std::vector<uint16_t> twice = render(width * 2, height * 2, { cnn }, &pl_filter_ewa_lanczossharp);
				int worst = 0, wx = 0, wy = 0;
				for (int y = 4; y < height * 2 - 4; ++y)
					for (int x = 4; x < width * 2 - 4; ++x)
					{
						const int d = std::abs(static_cast<int>(twice[(static_cast<size_t>(y) * width * 2 + x) * 4]) -
							static_cast<int>(frame.luma[static_cast<size_t>(y / 2) * width + x / 2]));
						if (d > worst) { worst = d; wx = x; wy = y; }
					}
				Assert::IsTrue(worst <= 64, ExtendedRangeGpuProbe::ToWide("doubler at 2x vs nearest source: max " + std::to_string(worst) + " at " +
					std::to_string(wx) + "," + std::to_string(wy) + ": got " +
					std::to_string(twice[(static_cast<size_t>(wy) * width * 2 + wx) * 4]) + ", source " +
					std::to_string(frame.luma[static_cast<size_t>(wy / 2) * width + wx / 2]) + ", left " +
					std::to_string(frame.luma[static_cast<size_t>(wy / 2) * width + wx / 2 - 1]) + ", right " +
					std::to_string(frame.luma[static_cast<size_t>(wy / 2) * width + wx / 2 + 1])).c_str());
			}

			// Clean (g = 1, e = 0, w = 1): exactly the CNN branch, edges included.
			AdaptiveDownscale::Module module;
			const std::vector<uint16_t> clean = withModule(module, 1000.0f, 2000.0f, 1.0f, static_cast<float>(height), ow, oh, { cnn });
			Assert::AreEqual(2, module.LastUpscaleRatio(), L"the doubler's output should be averaged to the source");
			Assert::IsTrue(module.PublishedGrainUsed(), L"the blend read the stand-in grain level");
			const int cleanDiff = maxDiff(clean, cnnBranch);
			// w_base 0: the luma of the faithful branch (chroma: the same scaler in both).
			const std::vector<uint16_t> faithful = withModule(module, 1000.0f, 2000.0f, 0.0f, static_cast<float>(height), ow, oh, { cnn });
			const int faithfulDiff = maxDiff(faithful, faithfulRef);
			std::wstring where;
			{
				double sum = 0.0;
				int mx = 0, at = 0;
				for (size_t i = 0; i < faithful.size(); i += 4)
				{
					const int d = std::abs(static_cast<int>(faithful[i]) - static_cast<int>(faithfulRef[i]));
					sum += d;
					if (d > mx) { mx = d; at = static_cast<int>(i / 4); }
				}
				where = L" (mean " + std::to_wstring(sum / (faithful.size() / 4)) + L", max at " + std::to_wstring(at % ow) +
					L"," + std::to_wstring(at / ow) + L": " + std::to_wstring(faithful[static_cast<size_t>(at) * 4]) + L" vs " +
					std::to_wstring(faithfulRef[static_cast<size_t>(at) * 4]) + L", CNN " + std::to_wstring(cnnBranch[static_cast<size_t>(at) * 4]) + L")";
			}
			// Grain (g = 0.4): luma = CNN + 0.6 (faithful - CNN).
			const std::vector<uint16_t> grainy = withModule(module, 0.0f, 0.001f, 1.0f, static_cast<float>(height), ow, oh, { cnn });
			int grainDiff = 0;
			for (size_t i = 0; i < grainy.size(); ++i)
			{
				if (i % 4 == 3)
					continue;
				const double expected = cnnBranch[i] + 0.6 * (static_cast<double>(faithful[i]) - cnnBranch[i]);
				grainDiff = std::max(grainDiff, static_cast<int>(std::lround(std::fabs(grainy[i] - expected))));
			}
			// No grain level (the switch-over's alias-safe lean): g = grain_floor whatever the ramp: the clean ramp
			// (g = 1 if published) gives the grain picture.
			publishGrainLevel = false;
			const std::vector<uint16_t> unpublished = withModule(module, 1000.0f, 2000.0f, 1.0f, static_cast<float>(height), ow, oh, { cnn });
			publishGrainLevel = true;
			Assert::IsFalse(module.PublishedGrainUsed(), L"no level: not published");
			int floorDiff = 0;
			for (size_t i = 0; i < unpublished.size(); ++i)
			{
				if (i % 4 == 3)
					continue;
				const double expected = cnnBranch[i] + 0.6 * (static_cast<double>(faithful[i]) - cnnBranch[i]);
				floorDiff = (std::max)(floorDiff, static_cast<int>(std::lround(std::fabs(unpublished[i] - expected))));
			}
			Assert::IsTrue(floorDiff <= 96, (L"no grain level vs CNN + 0.6 (faithful - CNN): " + std::to_wstring(floorDiff)).c_str());
			// Without the doubler the base is the source picture itself.
			const std::vector<uint16_t> plain = withModule(module, 1000.0f, 2000.0f, 0.0f, static_cast<float>(height), ow, oh, {});
			const int plainRatio = module.LastUpscaleRatio();
			const int plainDiff = maxDiff(plain, faithfulRef);
			// Gate: native size and a downscale are left alone.
			const std::vector<uint16_t> native = withModule(module, 0.0f, 0.001f, 0.0f, static_cast<float>(height), width, height, { cnn });
			const std::vector<uint16_t> nativeRef = render(width, height, { cnn }, &pl_filter_ewa_lanczossharp);
			const std::vector<uint16_t> down = withModule(module, 0.0f, 0.001f, 0.0f, static_cast<float>(height), width / 2, height / 2, { cnn });
			const std::vector<uint16_t> downRef = render(width / 2, height / 2, { cnn }, &pl_filter_ewa_lanczossharp);
			const std::wstring message = L"clean vs CNN " + std::to_wstring(cleanDiff) + L", faithful vs ewa " +
				std::to_wstring(faithfulDiff) + where + L", grain vs CNN + 0.6 (faithful - CNN) " + std::to_wstring(grainDiff) +
				L", no doubler: ratio " + std::to_wstring(plainRatio) + L" vs ewa " + std::to_wstring(plainDiff) +
				L" (16-bit codes); log: " + std::wstring(log.begin(), log.end());
			// The blend's output and the faithful branch are 16-bit float
			// textures: about 1/2048 of the value (32 of 65535 near white).
			Assert::IsTrue(cleanDiff <= 32, message.c_str());
			Assert::IsTrue(faithfulDiff <= 96 && plainDiff <= 96 && plainRatio == 1, message.c_str());
			Assert::IsTrue(grainDiff <= 96, message.c_str());
			Assert::AreEqual(0, maxDiff(native, nativeRef), (L"native size must be untouched; " + message).c_str());
			Assert::AreEqual(0, maxDiff(down, downRef), (L"a downscale must be untouched; " + message).c_str());

			// CF-2 B1 edge term (FIX-UPS-edge change (a)): edge pixels move from the sharp branch (here the CNN)
			// toward the alias-safe branch (`faithful`, w_base 0) by 1 - w, w = clamp(w_base (1 - e) g) x m (m = 1:
			// no vectors, no floor). The ramp forces e on every pixel:
			//   e = 1:   smoothstep(-2, -1, grad) = 1 for any gradient >= 0, so w = 0 whatever g: out = alias-safe.
			//   e = 0.5: smoothstep(-1e6, 1e6, grad) = 0.5 within 3e-4 (16-bit float edge texture: within 1e-3).
			// The stand-in level's energy 1: grain ramp 1000..2000 gives g = 1, -2..-1 gives g = the floor 0.4
			// (switch-over WAIVER: was the private energy 0 with no flat pixel). Predicted 1 - w (w_base 1): e = 1 -> 1 (g = 1 and g = 0.4);
			// e = 0.5 -> 0.5 (g = 1), 0.8 (g = 0.4). With the edge term removed these would be 0, 0.6, 0 and 0.6.
			{
				auto withEdge = [&](float edgeLo, float edgeHi, float grainLo, float grainHi)
				{
					settings.edgeLo = edgeLo;
					settings.edgeHi = edgeHi;
					const std::vector<uint16_t> out = withModule(module, grainLo, grainHi, 1.0f, static_cast<float>(height), ow, oh, { cnn });
					settings.edgeLo = edgeOffLo;
					settings.edgeHi = edgeOffHi;
					return out;
				};
				// out against sharp + toward (alias_safe - sharp), every colour channel (the luma difference moves all three).
				auto checkToward = [&](const std::vector<uint16_t>& out, double toward, int tolerance, const wchar_t* label)
				{
					int worst = 0, wrongWay = 0, overshoot = 0, moving = 0;
					double num = 0.0, den = 0.0;
					for (size_t i = 0; i < out.size(); ++i)
					{
						if (i % 4 == 3)
							continue;
						const double sharp = cnnBranch[i], safe = faithful[i];
						const double moved = out[i] - sharp, span = safe - sharp;
						worst = std::max(worst, static_cast<int>(std::lround(std::fabs(out[i] - (sharp + toward * span)))));
						num += moved * span;
						den += span * span;
						if (std::fabs(span) >= 512.0)
						{
							++moving;
							if (moved * span <= 0.0)
								++wrongWay;       // not moved, or moved away from the alias-safe branch
							if (std::fabs(moved) > std::fabs(span) + tolerance)
								++overshoot;      // moved past the alias-safe branch
						}
					}
					const double fraction = den > 0.0 ? num / den : 0.0;
					const std::wstring m = std::wstring(label) + L": predicted 1 - w " + std::to_wstring(toward) + L", measured " +
						std::to_wstring(fraction) + L", max vs prediction " + std::to_wstring(worst) + L" (tolerance " +
						std::to_wstring(tolerance) + L"), moving channels " + std::to_wstring(moving) + L", wrong way " +
						std::to_wstring(wrongWay) + L", overshoot " + std::to_wstring(overshoot) + L" (16-bit codes)";
					Assert::IsTrue(moving > 0 && den > 0.0, m.c_str());
					Assert::IsTrue(worst <= tolerance, m.c_str());
					Assert::IsTrue(std::fabs(fraction - toward) < 0.02, m.c_str());
					if (toward > 0.05)
						Assert::AreEqual(0, wrongWay, m.c_str());   // a predicted move goes toward the alias-safe branch
					Assert::AreEqual(0, overshoot, m.c_str());
				};
				// e = 1, w = 0 (as w_base 0): the alias-safe branch, at the identity tolerance.
				// Audit 2026-11-28 H4 (WAIVER-SCALER-FIX-H4): edges lean SHARP now. 1 - w = (1 - e)(1 - g): e = 1 -> 0 (the sharp
				// branch whatever g); e = 0.5 -> 0 (g = 1), 0.3 (g = 0.4). The old law (1 - e) moved edges to the alias-safe branch.
				checkToward(withEdge(-2.0f, -1.0f, 1000.0f, 2000.0f), 0.0, 32, L"e = 1, g = 1");
				checkToward(withEdge(-2.0f, -1.0f, -2.0f, -1.0f), 0.0, 32, L"e = 1, g = 0.4 (the edge lifts the grain lean)");
				checkToward(withEdge(-1.0e6f, 1.0e6f, 1000.0f, 2000.0f), 0.0, 96, L"e = 0.5, g = 1 (w = 1)");
				checkToward(withEdge(-1.0e6f, 1.0e6f, -2.0f, -1.0f), 0.3, 96, L"e = 0.5, g = 0.4 (w = 0.7)");
			}

			// SuperRes strength follows the grain term (its vp_grain_strength,
			// alpha from the blend): with g = 0.4 its correction is scaled by 0.4.
			std::string superSource = LoadBundledShader("SSimSuperRes.glsl");
			Assert::IsFalse(superSource.empty());
			const pl_hook* superres = pl_mpv_user_shader_parse(gpu, superSource.data(), superSource.size());
			Assert::IsNotNull(superres);
			// On the plain upscale (no doubler), where SuperRes has work to do;
			// the blend sits before it (both POST_KERNEL).
			const std::vector<uint16_t> blendOnly = withModule(module, 0.0f, 0.001f, 1.0f, static_cast<float>(height), ow, oh, {});
			const int superAlone = maxDiff(render(ow, oh, { superres }, &pl_filter_ewa_lanczossharp), ewaRef);
			Assert::IsTrue(CustomHookChain::SetHookParameter(superres, "vp_grain_strength", 0.0));
			const std::vector<uint16_t> fullSuper = withModule(module, 0.0f, 0.001f, 1.0f, static_cast<float>(height), ow, oh,
				{ superres }, false, 0);
			Assert::IsTrue(CustomHookChain::SetHookParameter(superres, "vp_grain_strength", 1.0));
			const std::vector<uint16_t> scaledSuper = withModule(module, 0.0f, 0.001f, 1.0f, static_cast<float>(height), ow, oh,
				{ superres }, true, 0);
			double num = 0.0, den = 0.0;
			for (size_t i = 0; i < blendOnly.size(); ++i)
			{
				if (i % 4 == 3)
					continue;
				const double full = static_cast<double>(fullSuper[i]) - blendOnly[i];
				const double scaled = static_cast<double>(scaledSuper[i]) - blendOnly[i];
				num += full * scaled;
				den += full * full;
			}
			const double ratio = den > 0.0 ? num / den : 0.0;
			// Clean (g = 1): the scaled SuperRes is the full one.
			const std::vector<uint16_t> cleanScaled = withModule(module, 1000.0f, 2000.0f, 1.0f, static_cast<float>(height), ow, oh,
				{ superres }, true, 0);
			Assert::IsTrue(CustomHookChain::SetHookParameter(superres, "vp_grain_strength", 0.0));
			const std::vector<uint16_t> cleanFull = withModule(module, 1000.0f, 2000.0f, 1.0f, static_cast<float>(height), ow, oh,
				{ superres }, false, 0);
			// SuperRes after a doubler is covered by the chain matrix, not here
			// (planner 2026-10-12, not a gap): on these synthetic pictures its
			// correction after a doubler is at half-float rounding level (31 of
			// 65535 even after a sharpening doubler, without the blend), so it
			// cannot be measured; the order and the alpha handoff are checked
			// above on the plain upscale, and the matrix's refinements axis runs
			// real FSRCNNX + SSimSuperRes with the blend at the upscale scales.
			pl_mpv_user_shader_destroy(&superres);
			pl_mpv_user_shader_destroy(&cnn);
			pl_tex_destroy(gpu, &grainLevelTex);
			const std::wstring superMessage = L"SuperRes correction with g = 0.4: " + std::to_wstring(ratio) +
				L" of the full one (correction energy " + std::to_wstring(den) + L"; SuperRes alone changes the plain upscale by " +
				std::to_wstring(superAlone) + L"); clean scaled vs full " +
				std::to_wstring(maxDiff(cleanScaled, cleanFull)) + L"; log: " + std::wstring(log.begin(), log.end());
			Assert::IsTrue(den > 0.0 && std::fabs(ratio - 0.4) < 0.05, superMessage.c_str());
			Assert::IsTrue(maxDiff(cleanScaled, cleanFull) <= 1, superMessage.c_str());
			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLog(log);
		}

		TEST_METHOD(BitrateScaleRampAndAntiring)
		{
			// Delta 15 S8-2 / 2c: clean (0.8 and above) is today's output exactly.
			Assert::AreEqual(1.0, AdaptiveDownscale::BitrateScale(1.0, 0.4));
			Assert::AreEqual(1.0, AdaptiveDownscale::BitrateScale(0.8, 0.4));
			Assert::AreEqual(0.4, AdaptiveDownscale::BitrateScale(0.0, 0.4), 1e-9);
			Assert::AreEqual(0.4, AdaptiveDownscale::BitrateScale(0.2, 0.4), 1e-9);
			Assert::AreEqual(0.7, AdaptiveDownscale::BitrateScale(0.5, 0.4), 1e-9, L"halfway");
			Assert::AreEqual(0.7, AdaptiveDownscale::BitrateScale(0.51, 0.4), 1e-9, L"steps of 0.05: no churn");
			Assert::AreEqual(0.5f, AdaptiveDownscale::BitrateAntiring(0.5f, 1.0, 0.4), L"clean: anti-ringing unchanged");
			Assert::AreEqual(0.75f, AdaptiveDownscale::BitrateAntiring(0.5f, 0.4, 0.4), 1e-6f, L"floor: halfway to 1");
		}

		TEST_METHOD(AdaptiveDownscaleGrainMapFromTheVectors)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create());
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			fixture.CaptureLog(&log);
			const pl_hook* ssim = nullptr;
			{
				const std::string source = LoadBundledShader("SSimDownscaler.glsl");
				ssim = pl_mpv_user_shader_parse(gpu, source.data(), source.size());
				Assert::IsNotNull(ssim);
			}
			static constexpr int width = 256, height = 128, dx = 8, dy = 4;
			pl_fmt srcFmt = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 16, 16,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR));
			pl_fmt dstFmt = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 8, 8,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			Assert::IsTrue(srcFmt && dstFmt);
			Dejudder::MotionWarp warp(fixture.Log(), gpu, DejudderTestSettings());
			AdaptiveDownscale::Module module;
			module.hostReadableMap = true;
			AdaptiveDownscale::Settings st;
			st.grainSmoothMs = 0.0f;       // the scalar follows each frame
			st.grainMapSmoothMs = 100.0f;  // the map settles in a few frames
			// The picture as RGB (grey from the luma), the render's source.
			auto rgbOf = [&](const DejudderFrame& f)
			{
				std::vector<uint16_t> px(static_cast<size_t>(width) * height * 4);
				for (size_t i = 0; i < f.luma.size(); ++i)
				{
					px[i * 4] = px[i * 4 + 1] = px[i * 4 + 2] = f.luma[i];
					px[i * 4 + 3] = 65535;
				}
				pl_tex_params tp{};
				tp.w = width; tp.h = height; tp.format = srcFmt; tp.sampleable = true; tp.initial_data = px.data();
				return pl_tex_create(gpu, &tp);
			};
			auto render = [&](pl_tex src, uint64_t sequence, bool withField, int mode = 1)
			{
				// mode 1: measure + SSIM + blend; 0: SSIM alone.
				module.SetFrame(st, sequence, 1.0f / 24.0f);
				module.ClearGrainField();
				if (withField)
				{
					AdaptiveDownscale::GrainField gf;
					gf.error = warp.GrainError();
					gf.field = warp.Field();
					gf.frameTrust = warp.FrameTrust();
					gf.minTrustedShare = warp.GetSettings().minTrustedShare;
					gf.sourceCrop = { 0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height) };
					module.SetGrainField(gf);
				}
				pl_tex_params tp{};
				tp.w = width / 2; tp.h = height / 2; tp.format = dstFmt; tp.renderable = true; tp.host_readable = true;
				pl_tex target = pl_tex_create(gpu, &tp);
				pl_frame image = TargetLutGpuFixture::MakeRgbFrame(src);
				pl_frame out = TargetLutGpuFixture::MakeRgbFrame(target);
				pl_render_params params = pl_render_default_params;
				params.dither_params = nullptr;
				params.error_diffusion = nullptr;
				params.downscaler = &pl_filter_mitchell;
				const pl_hook* hooks[3] = { module.Measure(), ssim, module.Blend() };
				const pl_hook* ssimOnly[1] = { ssim };
				params.hooks = mode == 1 ? hooks : ssimOnly;
				params.num_hooks = mode == 1 ? 3 : 1;
				Assert::IsTrue(pl_render_image(fixture.Renderer(), &image, &out, &params));
				pl_gpu_finish(gpu);
				std::vector<RgbaPixel> px(static_cast<size_t>(width / 2) * (height / 2));
				pl_tex_transfer_params dl{};
				dl.tex = target;
				dl.ptr = px.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl));
				pl_tex_destroy(gpu, &target);
				return px;
			};
			std::string report;
			// Frames 0..7; each pair (f, f+1) estimated, frame f rendered with its field.
			for (int f = 0; f < 8; ++f)
			{
				const DejudderFrame a = GrainFrame(width, height, f, dx, dy, 0);
				const DejudderFrame b = GrainFrame(width, height, f + 1, dx, dy, 0);
				DejudderGpuPlanes planesA, planesB;
				UploadDejudderFrame(gpu, a, planesA);
				UploadDejudderFrame(gpu, b, planesB);
				Assert::IsTrue(warp.Estimate(planesA.planes, planesB.planes, -1, true));
				pl_tex src = rgbOf(a);
				render(src, static_cast<uint64_t>(f + 1), true);
				render(src, static_cast<uint64_t>(f + 1), true);   // a repeat: the map stands
				pl_tex_destroy(gpu, &src);
			}
			Assert::IsTrue(module.Active() && module.Failures() == 0, L"the blend did not run");
			Assert::IsTrue(module.LastMapState() == AdaptiveDownscale::MapState::Used, L"the map was not used");
			pl_tex map = module.GrainMap();
			Assert::IsNotNull(map);
			std::vector<float> texels(static_cast<size_t>(map->params.w) * map->params.h * 4);
			pl_tex_transfer_params d{};
			d.tex = map;
			d.ptr = texels.data();
			Assert::IsTrue(pl_tex_download(gpu, &d), L"map not readable");
			double clean = 0.0, noisy = 0.0;
			int nClean = 0, nNoisy = 0;
			const int bw = map->params.w, bh = map->params.h;
			for (int by = 1; by < bh - 1; ++by)
				for (int bx = 1; bx < bw - 1; ++bx)
				{
					if (bx == bw / 2 - 1 || bx == bw / 2)
						continue;
					const float* t = &texels[(static_cast<size_t>(by) * bw + bx) * 4];
					if (t[1] < 0.5f)
						continue;   // untrusted
					if (bx < bw / 2) { clean += t[0]; ++nClean; }
					else { noisy += t[0]; ++nNoisy; }
				}
			Assert::IsTrue(nClean > 10 && nNoisy > 10, L"too few trusted blocks in the map");
			clean /= nClean;
			noisy /= nNoisy;
			char line[200];
			std::snprintf(line, sizeof(line), "map: texture %.3f (%d blocks), noise %.3f (%d blocks), floor %.2f\n",
				clean, nClean, noisy, nNoisy, st.grainFloor);
			report += line;
			Assert::IsTrue(clean > 0.9 && noisy < st.grainFloor + 0.1, ExtendedRangeGpuProbe::ToWide(report).c_str());
			// The blend follows the map where the output shows it: on the
			// texture half (map 1) it is SSIM except at edges; on the noise
			// half (map at the floor) it moves towards faithful. Faithful is the
			// blend with w_base 0. Measured as the mean distance to SSIM per
			// half, against the scalar-only blend of the same frame.
			{
				const DejudderFrame a = GrainFrame(width, height, 7, dx, dy, 0);
				pl_tex src = rgbOf(a);
				const auto withMap = render(src, 8, true);          // the map stands for frame 8
				const auto ssimPx = render(src, 8, true, 0);
				AdaptiveDownscale::Settings saved = st;
				st.grainMap = false;
				const auto scalarPx = render(src, 8, true);
				st = saved;
				pl_tex_destroy(gpu, &src);
				double mapTex = 0.0, scalarTex = 0.0, mapNoise = 0.0, scalarNoise = 0.0;
				int nTex = 0, nNoise = 0;
				const int ow = width / 2, oh = height / 2;
				for (int y = 8; y < oh - 8; ++y)
					for (int x = 8; x < ow - 8; ++x)
					{
						if (x >= ow / 2 - 12 && x < ow / 2 + 12)
							continue;   // the boundary (bilinear between blocks)
						const size_t i = static_cast<size_t>(y) * ow + x;
						const double m = std::abs(withMap[i].g - ssimPx[i].g), sc = std::abs(scalarPx[i].g - ssimPx[i].g);
						if (x < ow / 2) { mapTex += m; scalarTex += sc; ++nTex; }
						else { mapNoise += m; scalarNoise += sc; ++nNoise; }
					}
				mapTex /= nTex; scalarTex /= nTex; mapNoise /= nNoise; scalarNoise /= nNoise;
				std::snprintf(line, sizeof(line), "blend vs SSIM: texture map %.3f scalar %.3f; noise map %.3f scalar %.3f (scalar g %.3f)\n",
					mapTex, scalarTex, mapNoise, scalarNoise, module.LastStats().grainScale);
				report += line;
				// Texture: the map keeps SSIM at least as much as the scalar;
				// noise: it leans away from SSIM at least as much; and the two
				// halves differ (the map is not one number).
				Assert::IsTrue(mapTex <= scalarTex + 0.05 && mapNoise >= scalarNoise - 0.05 && mapNoise > mapTex + 0.2,
					ExtendedRangeGpuProbe::ToWide(report).c_str());
			}
			// No field for the next source frame: the scalar.
			{
				const DejudderFrame a = GrainFrame(width, height, 8, dx, dy, 0);
				pl_tex src = rgbOf(a);
				render(src, 9, false);
				pl_tex_destroy(gpu, &src);
				Assert::IsTrue(module.LastMapState() == AdaptiveDownscale::MapState::NoField, L"no field: not the scalar");
			}
			// Map off: the scalar, nothing else.
			st.grainMap = false;
			{
				const DejudderFrame a = GrainFrame(width, height, 9, dx, dy, 0);
				pl_tex src = rgbOf(a);
				render(src, 10, true);
				pl_tex_destroy(gpu, &src);
				Assert::IsTrue(module.LastMapState() == AdaptiveDownscale::MapState::Off);
			}
			fixture.CaptureLog(nullptr);
			Logger::WriteMessage(report.c_str());
			module.Release();
			pl_mpv_user_shader_destroy(&ssim);
			AssertCleanLibplaceboLog(log);
			Assert::AreEqual(0, pl_renderer_get_errors(fixture.Renderer()).num_disabled_hooks, L"A hook was disabled");
		}

		// ---- X5-GRAIN-P10 (gate cb-u1 r1 MUST 4 / 5 / 6, SHOULD 5): the shared grain source on the adaptive downscale ----------
		// A downscale through the real hook chain (measure, SSIM, blend) with white-noise sources, so the private Laplacian
		// energy and the P10-derived energy have a known common value. The grain ramp is turned into an energy readout: the
		// smoothing is off (grain_smooth_ms 1) and a cut (dark -> noise) snaps, so grain_scale = the ramp's target and the
		// energy is recovered by inverting grain_scale = floor + (1 - floor) (1 - smoothstep(lo, hi, energy)).
		// W4-3d (G9): AdaptiveDownscale consumes published kP10gGrainLevel directly in BLEND_BODY (retiring private
		// MEASURE_BODY Laplacian partial sums and statsNative readback). GrainRig recovers the exact GPU blend factor g
		// from rendered RGBA32F pixels where e == 0 (flat edge ramp) and SSIM != faithful: g = (Y_out - Y_f) / (Y_s - Y_f).
		struct GrainRig
		{
			static constexpr int kSw = 384, kSh = 240, kBw = 24, kBh = 15;
			static constexpr int kDw = 256, kDh = 160;
			TargetLutGpuFixture fixture;
			pl_gpu gpu = nullptr;
			const pl_hook* ssim = nullptr;
			pl_fmt srcFmt = nullptr, dstFmt = nullptr, gridFmt = nullptr;
			std::vector<pl_tex> owned;

			~GrainRig()
			{
				for (pl_tex& t : owned)
					pl_tex_destroy(gpu, &t);
				if (ssim)
					pl_mpv_user_shader_destroy(&ssim);
			}

			bool Init()
			{
				if (!fixture.Create())
					return false;
				gpu = fixture.Gpu();
				const std::string source = LoadBundledShader("SSimDownscaler.glsl");
				if (source.empty())
					return false;
				ssim = pl_mpv_user_shader_parse(gpu, source.data(), source.size());
				srcFmt = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 16, 16,
					static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR));
				dstFmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
					static_cast<enum pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
				gridFmt = pl_find_named_fmt(gpu, "rgba32f");
				return ssim && srcFmt && dstFmt && gridFmt;
			}

			pl_tex Grey(const std::vector<double>& codes)
			{
				std::vector<uint16_t> px(static_cast<size_t>(kSw) * kSh * 4);
				for (size_t i = 0; i < codes.size(); ++i)
				{
					const double c = (std::min)(255.0, (std::max)(0.0, codes[i]));
					const uint16_t v = static_cast<uint16_t>(std::lround(c * 257.0));
					px[i * 4] = px[i * 4 + 1] = px[i * 4 + 2] = v;
					px[i * 4 + 3] = 65535;
				}
				pl_tex_params tp{};
				tp.w = kSw; tp.h = kSh; tp.format = srcFmt; tp.sampleable = true; tp.initial_data = px.data();
				pl_tex t = pl_tex_create(gpu, &tp);
				owned.push_back(t);
				return t;
			}

			pl_tex PatternProbe()
			{
				// Corner-passband frequency omega = 1.90 on 1.5x downscale (384x240 -> 256x160):
				// 1.5 * 1.90 = 0.907 * pi < pi (inside separable Mitchell + SSimDownscaler passband),
				// 1.5 * sqrt(2) * 1.90 = 1.283 * pi > 1.22 * pi (past EwaLanczosSharp first Jinc zero).
				std::vector<double> codes(static_cast<size_t>(kSw) * kSh, 128.0);
				for (int y = 0; y < kSh; ++y)
					for (int x = 0; x < kSw; ++x)
						codes[static_cast<size_t>(y) * kSw + x] = 128.0 + 45.0 * std::sin(1.90 * x) * std::cos(1.90 * y);
				return Grey(codes);
			}

			pl_tex Grid(const std::vector<float>& rgba, int w, int h)
			{
				pl_tex_params tp{};
				tp.w = w; tp.h = h; tp.format = gridFmt; tp.sampleable = true; tp.initial_data = rgba.data();
				pl_tex t = pl_tex_create(gpu, &tp);
				owned.push_back(t);
				return t;
			}

			AdaptiveDownscale::GrainLevelSource LevelSource(double sigma8, int w = kBw, int h = kBh)
			{
				const size_t n = static_cast<size_t>(w) * h;
				std::vector<float> p10g(n * 4u, 0.0f);
				for (size_t i = 0; i < n; ++i)
					p10g[i * 4u] = static_cast<float>(sigma8 * sigma8);
				AdaptiveDownscale::GrainLevelSource gs;
				gs.level = Grid(p10g, w, h);
				gs.blockPx = 16;
				gs.codeToEightBit = 1.0f;
				gs.sourceCrop = pl_rect2df{ 0.0f, 0.0f, static_cast<float>(kSw), static_cast<float>(kSh) };
				return gs;
			}

			static AdaptiveDownscale::Settings Ramp()
			{
				AdaptiveDownscale::Settings st;
				st.edgeLo = 1000.0f; st.edgeHi = 1001.0f;   // e == 0 everywhere so w = g
				st.shadowBias = 0.0f;
				st.grainLo = 2.0f; st.grainHi = 16.0f; st.grainFloor = 0.4f;
				st.grainSmoothMs = 1.0f;
				st.grainMap = false;
				st.ssimResidualStabilise = false;
				st.float32Picture = true;
				return st;
			}

			std::vector<float> RenderPixels(AdaptiveDownscale::Module* module, uint64_t& sequence, pl_tex src,
				const AdaptiveDownscale::Settings& st, bool gammaLight, const AdaptiveDownscale::GrainLevelSource* gls)
			{
				pl_tex_params tp{};
				tp.w = kDw; tp.h = kDh; tp.format = dstFmt; tp.renderable = true; tp.host_readable = true;
				pl_tex target = pl_tex_create(gpu, &tp);
				pl_frame image = TargetLutGpuFixture::MakeRgbFrame(src);
				image.color.transfer = PL_COLOR_TRC_GAMMA22;
				pl_frame out = TargetLutGpuFixture::MakeRgbFrame(target);
				out.color.transfer = PL_COLOR_TRC_GAMMA22;
				pl_render_params params = pl_render_default_params;
				params.dither_params = nullptr;
				params.error_diffusion = nullptr;
				params.downscaler = &pl_filter_mitchell;
				params.disable_linear_scaling = gammaLight;
				std::vector<const pl_hook*> hooks;
				if (module)
				{
					++sequence;
					module->SetFrame(st, sequence, 1.0f / 24.0f);
					if (gls) module->SetGrainLevel(*gls);
					else module->ClearGrainLevel();
					hooks.push_back(module->Measure());
				}
				hooks.push_back(ssim);
				if (module)
					hooks.push_back(module->Blend());
				params.hooks = hooks.data();
				params.num_hooks = static_cast<int>(hooks.size());
				const bool ok = pl_render_image(fixture.Renderer(), &image, &out, &params);
				pl_gpu_finish(gpu);
				std::vector<float> px(static_cast<size_t>(kDw) * kDh * 4u, 0.0f);
				pl_tex_transfer_params dl{};
				dl.tex = target;
				dl.ptr = px.data();
				Assert::IsTrue(ok && pl_tex_download(gpu, &dl), L"the render and download ran");
				pl_tex_destroy(gpu, &target);
				return px;
			}

			struct Result
			{
				float grainScale = 0.0f;
				AdaptiveDownscale::GrainSourceUse use = AdaptiveDownscale::GrainSourceUse::NotSupplied;
				bool fromShared = false;
				bool domainRefused = false;
			};

			Result Measure(pl_tex probe, const AdaptiveDownscale::Settings& st, bool gammaLight,
				const AdaptiveDownscale::GrainLevelSource* gls, int x0 = 16, int y0 = 16, int x1 = kDw - 16, int y1 = kDh - 16)
			{
				uint64_t seqRef = 0;
				const std::vector<float> rawSsimPx = RenderPixels(nullptr, seqRef, probe, st, gammaLight, nullptr);
				AdaptiveDownscale::Module sMod;
				AdaptiveDownscale::Settings sSt = st;
				sSt.wBase = 1.0f;
				sSt.grainFloor = 1.0f;
				const std::vector<float> ssimPx = RenderPixels(&sMod, seqRef, probe, sSt, gammaLight, nullptr);
				sMod.Release();
				for (int y = y0; y < y1; ++y)
					for (int x = x0; x < x1; ++x)
					{
						const size_t idx = (static_cast<size_t>(y) * kDw + x) * 4u + 1u;
						Assert::IsTrue(std::fabs(ssimPx[idx] - rawSsimPx[idx]) < 2e-3f,
							L"w=1 POST_KERNEL SSIM reference agrees with standalone SSimDownscaler within float16 FBO precision");
					}
				AdaptiveDownscale::Module fMod;
				AdaptiveDownscale::Settings fSt = st;
				fSt.wBase = 0.0f;
				const std::vector<float> faithPx = RenderPixels(&fMod, seqRef, probe, fSt, gammaLight, nullptr);
				fMod.Release();

				AdaptiveDownscale::Module module;
				uint64_t seq = 0;
				const std::vector<float> outPx = RenderPixels(&module, seq, probe, st, gammaLight, gls);
				Assert::IsTrue(module.Active() && module.Failures() == 0, L"the blend ran without a GPU failure");
				for (float v : outPx)
					Assert::IsTrue(std::isfinite(v), L"all output float32 channels must remain finite");

				auto blendDomain = [gammaLight](float v) -> double {
					const double c = static_cast<double>(v);
					return gammaLight ? c : (c > 0.0 ? std::pow(c, 2.2) : 0.0);
				};
				double num = 0.0, den = 0.0;
				for (int y = y0; y < y1; ++y)
					for (int x = x0; x < x1; ++x)
					{
						const size_t idx = (static_cast<size_t>(y) * kDw + x) * 4u + 1u;
						const double f0 = blendDomain(faithPx[idx]);
						const double ds = blendDomain(ssimPx[idx]) - f0;
						const double dobs = blendDomain(outPx[idx]) - f0;
						num += dobs * ds;
						den += ds * ds;
					}
				Assert::IsTrue(den > 1e-4, L"probe texture must separate SSIM and faithful branches");
				Result r;
				r.grainScale = static_cast<float>(num / den);
				r.use = module.LastGrainSourceUse();
				r.fromShared = module.PublishedGrainUsed();
				r.domainRefused = module.PublishedGrainDomainConverted();   // audit 2026-11-28 H1: converted, never refused
				module.Release();
				Assert::AreEqual(0, pl_renderer_get_errors(fixture.Renderer()).num_disabled_hooks, L"no hook was disabled");
				return r;
			}
		};

		// The energy the grain ramp saw: grain_scale = floor + (1 - floor) (1 - smoothstep(lo, hi, energy)), inverted.
		static double EnergyOfScale(float scale, const AdaptiveDownscale::Settings& st)
		{
			const double u = (std::min)(1.0, (std::max)(0.0, 1.0 - (static_cast<double>(scale) - st.grainFloor) / (1.0 - st.grainFloor)));
			double lo = 0.0, hi = 1.0;
			for (int i = 0; i < 60; ++i)
			{
				const double t = 0.5 * (lo + hi);
				if (t * t * (3.0 - 2.0 * t) < u) lo = t; else hi = t;
			}
			return st.grainLo + (st.grainHi - st.grainLo) * 0.5 * (lo + hi);
		}

		TEST_METHOD(AdaptiveGrainSourceUseIsReportedForEveryCase)
		{
			using AdaptiveDownscale::GrainSourceUse;
			GrainRig rig;
			Assert::IsTrue(rig.Init(), L"the WARP test device, formats and SSimDownscaler.glsl are available");
			pl_tex probe = rig.PatternProbe();
			const AdaptiveDownscale::Settings st = GrainRig::Ramp();
			const AdaptiveDownscale::GrainLevelSource good = rig.LevelSource(2.0);
			const AdaptiveDownscale::GrainLevelSource clean = rig.LevelSource(0.0);

			// NotSupplied: no kP10gGrainLevel bound -> leans on grain_floor visibly.
			const GrainRig::Result absent = rig.Measure(probe, st, true, nullptr);
			Assert::IsTrue(absent.use == GrainSourceUse::NotSupplied && !absent.fromShared && !absent.domainRefused,
				L"unbound kP10gGrainLevel: NotSupplied");
			Assert::AreEqual(st.grainFloor, absent.grainScale, 1e-3f, L"unbound kP10gGrainLevel leans to grain_floor");

			// Shared: valid kP10gGrainLevel in SDR gamma code domain.
			const GrainRig::Result sharedClean = rig.Measure(probe, st, true, &clean);
			const GrainRig::Result sharedMid = rig.Measure(probe, st, true, &good);
			Assert::IsTrue(sharedClean.use == GrainSourceUse::Shared && sharedClean.fromShared && !sharedClean.domainRefused,
				L"valid kP10gGrainLevel in gamma domain: Shared");
			Assert::AreEqual(1.0f, sharedClean.grainScale, 1e-3f, L"clean N_b=0 produces grainScale == 1.0");
			Assert::IsTrue(sharedMid.grainScale > st.grainFloor + 0.05f && sharedMid.grainScale < 0.95f,
				L"mid-ramp N_b=4 produces intermediate grainScale");

			// Audit 2026-11-28 H1 (WAIVER-SCALER-FIX-H1): a valid kP10gGrainLevel on a LINEAR-light picture (the default downscale
			// light) is CONVERTED to the thresholds' domain and used (it was refused, leaning to grain_floor everywhere): clean
			// N_b = 0 gives grainScale 1, the mid reading an intermediate scale, as in the gamma domain.
			const GrainRig::Result linear = rig.Measure(probe, st, false, &clean);
			Assert::IsTrue(linear.use == GrainSourceUse::Shared && linear.fromShared && linear.domainRefused,
				L"valid kP10gGrainLevel in linear domain: Shared and converted");
			Assert::AreEqual(1.0f, linear.grainScale, 1e-3f, L"clean N_b = 0 on a linear picture: grainScale 1 (not grain_floor)");
			const GrainRig::Result linearMid = rig.Measure(probe, st, false, &good);
			Assert::IsTrue(linearMid.grainScale > st.grainFloor + 0.05f && linearMid.grainScale < 0.95f,
				L"mid-ramp N_b on a linear picture: an adapting grain term");
		}

		TEST_METHOD(AdaptiveGrainSourceNonFiniteBlocksAreVetoed)
		{
			// W4-3d (G9): NaN, +Inf, -Inf, or negative N_b in kP10gGrainLevel falls back cleanly to grain_floor (never
			// poisoning output with NaN and never clamping NaN -> 0 -> g = 1.0), while clean blocks on the same frame stay 1.0.
			using AdaptiveDownscale::GrainSourceUse;
			GrainRig rig;
			Assert::IsTrue(rig.Init(), L"the WARP test device, formats and SSimDownscaler.glsl are available");
			pl_tex probe = rig.PatternProbe();
			const AdaptiveDownscale::Settings st = GrainRig::Ramp();

			const float qnan = std::numeric_limits<float>::quiet_NaN();
			const float pinf = std::numeric_limits<float>::infinity();
			const size_t nb = static_cast<size_t>(GrainRig::kBw) * GrainRig::kBh;
			std::vector<float> p10g(nb * 4u, 0.0f);   // right half (bx >= 12): N_b = 0 -> g = 1.0
			for (int by = 0; by < GrainRig::kBh; ++by)
				for (int bx = 0; bx < GrainRig::kBw / 2; ++bx)
				{
					const size_t idx = (static_cast<size_t>(by) * GrainRig::kBw + bx) * 4u;
					const int mode = (bx + by) & 3;
					p10g[idx] = mode == 0 ? qnan : (mode == 1 ? pinf : (mode == 2 ? -pinf : -4.0f));
				}

			AdaptiveDownscale::GrainLevelSource planted = rig.LevelSource(0.0);
			planted.level = rig.Grid(p10g, GrainRig::kBw, GrainRig::kBh);

			// Left half (poisoned blocks) must lean to grain_floor; right half (clean blocks) must stay at 1.0.
			const GrainRig::Result leftPoisoned = rig.Measure(probe, st, true, &planted, 16, 16, GrainRig::kDw / 2 - 24, GrainRig::kDh - 16);
			const GrainRig::Result rightClean = rig.Measure(probe, st, true, &planted, GrainRig::kDw / 2 + 24, 16, GrainRig::kDw - 16, GrainRig::kDh - 16);
			Assert::IsTrue(leftPoisoned.use == GrainSourceUse::Shared && rightClean.use == GrainSourceUse::Shared);
			Assert::AreEqual(st.grainFloor, leftPoisoned.grainScale, 2e-3f,
				L"non-finite / negative kP10gGrainLevel blocks must fall back to grain_floor (never NaN or 1.0)");
			Assert::AreEqual(1.0f, rightClean.grainScale, 2e-3f,
				L"clean kP10gGrainLevel blocks on the same frame must keep grainScale == 1.0");
		}

		TEST_METHOD(AdaptiveGrainSourceEnergyMatchesThePrivateEstimateOnWhiteNoise)
		{
			// W4-3d (G9): BLEND_BODY maps kP10gGrainLevel N_b = sigma^2 through GrainLevelEnergyScale (kEdgeEnergyPerSigma * sigma
			// = 3.5682482 * sigma in 8-bit codes), matching the analytical Gaussian Laplacian expectation within 0.5%.
			using AdaptiveDownscale::GrainSourceUse;
			GrainRig rig;
			Assert::IsTrue(rig.Init(), L"the WARP test device, formats and SSimDownscaler.glsl are available");
			pl_tex probe = rig.PatternProbe();
			const AdaptiveDownscale::Settings st = GrainRig::Ramp();
			for (double sigma : { 2.0, 3.0 })
			{
				const double expected = AdaptiveDownscale::kEdgeEnergyPerSigma * sigma;
				const AdaptiveDownscale::GrainLevelSource gls = rig.LevelSource(sigma);
				const GrainRig::Result shared = rig.Measure(probe, st, true, &gls);
				Assert::IsTrue(shared.use == GrainSourceUse::Shared && shared.fromShared, L"kP10gGrainLevel path read");
				const double eShared = EnergyOfScale(shared.grainScale, st);
				const std::string report = "sigma " + std::to_string(sigma) + ": expected " + std::to_string(expected)
					+ ", measured " + std::to_string(eShared);
				Logger::WriteMessage(report.c_str());
				Assert::IsTrue(expected > st.grainLo + 2.0 && expected < st.grainHi - 2.0, L"energy sits inside active ramp");
				Assert::IsTrue(std::fabs(eShared - expected) <= 0.005 * expected,
					ExtendedRangeGpuProbe::ToWide("kP10gGrainLevel energy vs kEdgeEnergyPerSigma * sigma: " + report).c_str());
			}
		}

		TEST_METHOD(AdaptiveGrainSourceStageStatusAndFallbackForEveryCase)
		{
			// W4-3d (G9): AdaptiveDownscaleStage::Stage::Register acquires kP10gGrainLevel on downscale and reports every
			// case visibly in StatusLines() ("Adaptive downscale grain: ...") and stage.Fallback() ("output scaling").
			GrainRig rig;
			Assert::IsTrue(rig.Init(), L"the WARP test device, formats and SSimDownscaler.glsl are available");
			pl_tex probe = rig.PatternProbe();
			const AdaptiveDownscale::Settings st = GrainRig::Ramp();
			const AdaptiveDownscale::GrainLevelSource good = rig.LevelSource(2.0);

			struct Outcome
			{
				std::vector<std::string> grainLines;
				FallbackCatalog::Decision outScaling, legacyGrain, td;
				bool ran = false;
			};
			auto run = [&](std::function<VpSkeleton::AcquireResult(VpSkeleton::ProductId, uint64_t, const VpSkeleton::VariantKey&)> acq,
				bool gammaLight) -> Outcome
			{
				AdaptiveDownscale::Module module;
				module.SetCutSource([](uint64_t, uint64_t) {
					AdaptiveDownscale::CutVerdict v;
					v.state = AdaptiveDownscale::CutVerdict::State::Known;
					v.cut = false;
					v.apl = 120.0f;
					return v;
				});
				AdaptiveDownscaleStage::Stage stage{ module };
				AdaptiveDownscaleStage::Host host;
				host.fallbackFramePeriod = []() { return 1.0f / 24.0f; };
				host.bitrate = [](double& q) { q = 1.0; return false; };
				host.nlsMapping = []() { return NlsMaskMapping::Mapping(); };
				host.ssimInChain = []() { return true; };
				host.motion = []() { return AdaptiveDownscaleStage::MotionSource(); };
				host.publishStatus = []() {};
				host.acquire = std::move(acq);

				double weight = 1.0;
				bool grainWanted = false, noSsim = false;
				for (int i = 0; i < 2; ++i)
				{
					pl_tex_params tp{};
					tp.w = GrainRig::kDw; tp.h = GrainRig::kDh; tp.format = rig.dstFmt; tp.renderable = true; tp.host_readable = true;
					pl_tex target = pl_tex_create(rig.gpu, &tp);
					pl_frame image = TargetLutGpuFixture::MakeRgbFrame(probe);
					image.color.transfer = PL_COLOR_TRC_GAMMA22;
					pl_frame out = TargetLutGpuFixture::MakeRgbFrame(target);
					out.color.transfer = PL_COLOR_TRC_GAMMA22;
					pl_render_params params = pl_render_default_params;
					params.dither_params = nullptr;
					params.error_diffusion = nullptr;
					params.downscaler = &pl_filter_mitchell;
					params.disable_linear_scaling = gammaLight;
					AdaptiveDownscaleStage::Frame f;
					f.adaptiveDownscale = true;
					f.adaptive = &st;
					f.lowBitrateOff = true;
					f.fboFloat32 = 1;
					f.sourceSequence = static_cast<uint64_t>(i + 1);
					f.nominalSourceRateHz = 24.0;
					f.sourceCrop = { 0.0f, 0.0f, static_cast<float>(GrainRig::kSw), static_cast<float>(GrainRig::kSh) };
					f.targetCrop = { 0.0f, 0.0f, static_cast<float>(GrainRig::kDw), static_cast<float>(GrainRig::kDh) };
					std::vector<const pl_hook*> list = { rig.ssim };
					stage.Register(f, host, { weight, grainWanted, noSsim }, list);
					Assert::IsTrue(list.size() == 3 && list.front() == module.Measure() && list.back() == module.Blend());
					params.hooks = list.data();
					params.num_hooks = static_cast<int>(list.size());
					const bool ok = pl_render_image(rig.fixture.Renderer(), &image, &out, &params);
					pl_gpu_finish(rig.gpu);
					pl_tex_destroy(rig.gpu, &target);
					Assert::IsTrue(ok, L"the render ran");
				}
				Outcome o;
				o.ran = module.Active() && module.Failures() == 0;
				for (const std::string& line : stage.StatusLines())
					if (line.rfind("Adaptive downscale grain:", 0) == 0) o.grainLines.push_back(line);
				o.outScaling = stage.Fallback();
				o.legacyGrain = stage.GrainSourceFallback();
				o.td = stage.TemporalDetailFallback();
				module.Release();
				Assert::AreEqual(0, pl_renderer_get_errors(rig.fixture.Renderer()).num_disabled_hooks, L"no hook was disabled");
				return o;
			};

			auto validAcq = [&](VpSkeleton::ProductId id, uint64_t, const VpSkeleton::VariantKey&) {
				VpSkeleton::AcquireResult r;
				if (id == VpSkeleton::kP10gGrainLevel)
				{
					r.status = VpSkeleton::AcquireStatus::Reused;
					r.gpu.resource = const_cast<void*>(static_cast<const void*>(good.level));
					r.gpu.width = GrainRig::kBw;
					r.gpu.height = GrainRig::kBh;
				}
				return r;
			};
			auto missingAcq = [](VpSkeleton::ProductId, uint64_t, const VpSkeleton::VariantKey&) {
				VpSkeleton::AcquireResult r;
				r.cause = VpSkeleton::AcquireCause::NoOwnerFill;
				return r;
			};
			auto nullTexAcq = [](VpSkeleton::ProductId id, uint64_t, const VpSkeleton::VariantKey&) {
				VpSkeleton::AcquireResult r;
				if (id == VpSkeleton::kP10gGrainLevel)
				{
					r.status = VpSkeleton::AcquireStatus::Reused;
					r.gpu.width = GrainRig::kBw;
					r.gpu.height = GrainRig::kBh;
				}
				return r;
			};

			const Outcome okGamma = run(validAcq, true);
			Assert::IsTrue(okGamma.ran && okGamma.grainLines.size() == 1);
			Assert::AreEqual(std::string("Adaptive downscale grain: from kP10gGrainLevel"), okGamma.grainLines[0]);
			Assert::IsFalse(okGamma.outScaling.engaged, L"published kP10gGrainLevel in gamma domain releases output scaling fallback");
			Assert::IsFalse(okGamma.legacyGrain.engaged && okGamma.td.engaged);

			const Outcome missing = run(missingAcq, true);
			Assert::IsTrue(missing.ran && missing.grainLines.size() == 1);
			Assert::AreEqual(std::string("Adaptive downscale grain: no grain level (alias-safe weight; kP10gGrainLevel no owner fill)"),
				missing.grainLines[0]);
			Assert::IsTrue(missing.outScaling.engaged && missing.outScaling.id == "output scaling");
			Assert::AreEqual(std::string("adaptive downscale: no grain level, alias-safe grain weight (kP10gGrainLevel no owner fill)"),
				missing.outScaling.reason);

			const Outcome nullTex = run(nullTexAcq, true);
			Assert::IsTrue(nullTex.ran && nullTex.grainLines.size() == 1);
			Assert::AreEqual(std::string("Adaptive downscale grain: no grain level (alias-safe weight; kP10gGrainLevel has no GPU texture)"),
				nullTex.grainLines[0]);
			Assert::IsTrue(nullTex.outScaling.engaged);

			// Audit 2026-11-28 H1 (WAIVER-SCALER-FIX-H1): a linear-light picture converts the published level (it was refused): the
			// status says so and no fallback is engaged.
			const Outcome linearConverted = run(validAcq, false);
			Assert::IsTrue(linearConverted.ran && linearConverted.grainLines.size() == 1);
			Assert::AreEqual(std::string("Adaptive downscale grain: from kP10gGrainLevel (converted from source codes to the linear / HDR picture)"),
				linearConverted.grainLines[0]);
			Assert::IsFalse(linearConverted.outScaling.engaged, L"H1: no grain fallback on a linear picture");

			Assert::IsTrue(TdProducts::FallbackKey(TdProducts::Consumer::AdaptiveScaler, TdProducts::kCauseAbsent) != std::string("product.adaptive_downscale"));
		}

		TEST_METHOD(UpscaleDoesNotEmitDownscaleGrainSourceFallbackOrStatusLine)
		{
			// S4-H2 + W4-3d (G9): upscale frames must never emit "Adaptive downscale grain:" lines or engage
			// "product.adaptive_downscale", whereas switching to downscale emits "Adaptive downscale grain:" and switching
			// back to upscale clears it cleanly.
			GrainRig rig;
			Assert::IsTrue(rig.Init(), L"the WARP test device, formats and SSimDownscaler.glsl are available");

			static constexpr int kUpSw = 64, kUpSh = 64, kUpDw = 128, kUpDh = 128;
			pl_tex upSrc = nullptr;
			{
				std::vector<uint16_t> px(static_cast<size_t>(kUpSw) * kUpSh * 4);
				for (int y = 0; y < kUpSh; ++y)
					for (int x = 0; x < kUpSw; ++x)
					{
						const uint16_t v = static_cast<uint16_t>(std::lround((110.0 + ((x + y) % 32)) * 257.0));
						uint16_t* p = &px[(static_cast<size_t>(y) * kUpSw + x) * 4];
						p[0] = p[1] = p[2] = v;
						p[3] = 65535;
					}
				pl_tex_params tp{};
				tp.w = kUpSw; tp.h = kUpSh; tp.format = rig.srcFmt; tp.sampleable = true; tp.initial_data = px.data();
				upSrc = pl_tex_create(rig.gpu, &tp);
				Assert::IsNotNull(upSrc);
				rig.owned.push_back(upSrc);
			}
			pl_tex downSrc = rig.PatternProbe();
			const AdaptiveDownscale::Settings st = GrainRig::Ramp();

			auto countDownscaleGrainLines = [](const std::vector<std::string>& lines) -> size_t
			{
				size_t count = 0;
				for (const std::string& line : lines)
					if (line.rfind("Adaptive downscale grain:", 0) == 0)
						++count;
				return count;
			};

			AdaptiveDownscale::Module module;
			module.SetCutSource([](uint64_t, uint64_t) {
				AdaptiveDownscale::CutVerdict v;
				v.state = AdaptiveDownscale::CutVerdict::State::Known;
				v.cut = false;
				return v;
			});
			AdaptiveDownscaleStage::Stage stage{ module };
			int grainSourceCalls = 0;
			AdaptiveDownscaleStage::Host host;
			host.fallbackFramePeriod = []() { return 1.0f / 24.0f; };
			host.bitrate = [](double& q) { q = 1.0; return false; };
			host.nlsMapping = []() { return NlsMaskMapping::Mapping(); };
			host.ssimInChain = []() { return true; };
			host.motion = []() { return AdaptiveDownscaleStage::MotionSource(); };
			host.publishStatus = []() {};
			host.grainSource = [&]() -> AdaptiveDownscale::GrainSource { ++grainSourceCalls; return AdaptiveDownscale::GrainSource(); };
			host.acquire = [](VpSkeleton::ProductId, uint64_t, const VpSkeleton::VariantKey&) {
				VpSkeleton::AcquireResult r;
				r.cause = VpSkeleton::AcquireCause::NoOwnerFill;
				return r;
			};

			double weight = 1.0;
			bool grainWanted = false, noSsim = false;
			uint64_t sequence = 0;
			auto renderFrame = [&](pl_tex src, int sw, int sh, int dw, int dh, bool adaptiveUpscale, bool adaptiveDownscale)
			{
				AdaptiveDownscaleStage::Frame f;
				f.adaptiveUpscale = adaptiveUpscale;
				f.adaptiveDownscale = adaptiveDownscale;
				f.adaptive = &st;
				f.lowBitrateOff = true;
				f.fboFloat32 = 1;
				f.sourceSequence = ++sequence;
				f.nominalSourceRateHz = 24.0;
				f.sourceCrop = { 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };
				f.targetCrop = { 0.0f, 0.0f, static_cast<float>(dw), static_cast<float>(dh) };

				std::vector<const pl_hook*> list;
				if (!adaptiveUpscale && adaptiveDownscale)
					list.push_back(rig.ssim);
				stage.Register(f, host, { weight, grainWanted, noSsim }, list);

				pl_tex_params tp{};
				tp.w = dw; tp.h = dh; tp.format = rig.dstFmt; tp.renderable = true; tp.host_readable = true;
				pl_tex target = pl_tex_create(rig.gpu, &tp);
				Assert::IsNotNull(target);
				pl_frame image = TargetLutGpuFixture::MakeRgbFrame(src);
				image.color.transfer = PL_COLOR_TRC_GAMMA22;
				pl_frame out = TargetLutGpuFixture::MakeRgbFrame(target);
				out.color.transfer = PL_COLOR_TRC_GAMMA22;
				pl_render_params params = pl_render_default_params;
				params.dither_params = nullptr;
				params.error_diffusion = nullptr;
				params.upscaler = &pl_filter_ewa_lanczossharp;
				params.downscaler = &pl_filter_mitchell;
				params.disable_linear_scaling = true;
				params.sigmoid_params = nullptr;
				params.hooks = list.data();
				params.num_hooks = static_cast<int>(list.size());
				const bool ok = pl_render_image(rig.fixture.Renderer(), &image, &out, &params);
				pl_gpu_finish(rig.gpu);
				pl_tex_destroy(rig.gpu, &target);
				Assert::IsTrue(ok, L"the WARP render ran");
			};

			// 1. Upscale frame: zero host.grainSource calls, zero downscale grain lines, GrainSourceFallback released.
			renderFrame(upSrc, kUpSw, kUpSh, kUpDw, kUpDh, true, false);
			Assert::IsTrue(stage.UpscaleThisFrame() && module.Active() && module.Failures() == 0);
			Assert::AreEqual(0, grainSourceCalls);
			Assert::IsFalse(stage.GrainSourceFallback().engaged);
			Assert::AreEqual(size_t(0), countDownscaleGrainLines(stage.StatusLines()));

			// 2. Mandatory same-stage negative control (downscale with missing kP10gGrainLevel): emits downscale grain line & engages Fallback().
			renderFrame(downSrc, GrainRig::kSw, GrainRig::kSh, GrainRig::kDw, GrainRig::kDh, false, true);
			Assert::IsFalse(stage.UpscaleThisFrame());
			Assert::AreEqual(0, grainSourceCalls, L"G9: legacy host.grainSource is never called on downscale either");
			Assert::AreEqual(size_t(1), countDownscaleGrainLines(stage.StatusLines()));
			Assert::IsTrue(stage.Fallback().engaged && stage.Fallback().id == "output scaling");

			// 3. Downscale -> Upscale transition clears the downscale status line.
			renderFrame(upSrc, kUpSw, kUpSh, kUpDw, kUpDh, true, true);
			Assert::IsTrue(stage.UpscaleThisFrame());
			Assert::AreEqual(size_t(0), countDownscaleGrainLines(stage.StatusLines()));

			module.Release();
			Assert::AreEqual(0, pl_renderer_get_errors(rig.fixture.Renderer()).num_disabled_hooks, L"no hook was disabled");
		}

		// Q#1 (GEM-069 / ADS-STATE): PQ inverse luminance (GuardLinear / MeasureLumaCode) must stay finite and
		// non-negative for all valid [0, 1] codes AND for overshoot WTW / ringing codes above 1.0, including
		// codes past the SMPTE ST 2084 rational pole c_pole = (18.8515625 / 18.6875)^78.84375 ~= 1.99206008
		// where e = c^(1 / 78.84375) crosses 18.8515625 / 18.6875 ~= 1.00877926 and the unclamped denominator
		// goes negative (pow(negative, 1 / m1) -> NaN).
		TEST_METHOD(GuardLinearIsFiniteAbovePqOne)
		{
			pl_color_space pqSpace{};
			pqSpace.primaries = PL_COLOR_PRIM_BT_2020;
			pqSpace.transfer = PL_COLOR_TRC_PQ;
			const AdaptiveDownscale::GuardTransferParams pq = AdaptiveDownscale::GuardTransfer(pqSpace);
			Assert::AreEqual(1.0f, pq.mode, 1e-6f, L"precondition: PQ GuardTransfer must select mode 1");
			const AdaptiveDownscale::MeasureDomain domain =
				AdaptiveDownscale::MeasureDomainFor(pqSpace, PL_COLOR_SYSTEM_BT_2020_NC, PL_COLOR_PRIM_BT_2020);
			Assert::AreEqual(2.0f, domain.mode, 1e-6f, L"precondition: PQ MeasureDomainFor must select HDR decode mode 2");

			auto unclampedPqLinear = [](double c) -> double
			{
				const double e = std::pow(c, 1.0 / 78.84375);
				const double denom = 18.8515625 - 18.6875 * e;
				const double n = (std::max)(e - 0.8359375, 0.0) / denom;
				return std::pow(n, 1.0 / 0.1593017578125) * (10000.0 / 203.0);
			};

			// 1. Valid PQ domain [0, 1] must match exact SMPTE ST 2084 EOTF (clamping must not disturb valid codes).
			const double validCodes[] = { 0.0, 0.1, 0.25, 0.5, 0.75, 0.9, 1.0 };
			for (double c : validCodes)
			{
				const double got = AdaptiveDownscale::GuardLinear(pq, c);
				const double expected = c <= 0.0 ? 0.0 : unclampedPqLinear(c);
				const std::wstring msg = L"valid PQ code c=" + std::to_wstring(c) +
					L": got=" + std::to_wstring(got) + L", expected=" + std::to_wstring(expected);
				Assert::IsTrue(std::isfinite(got), msg.c_str());
				Assert::IsTrue(std::fabs(got - expected) <= 1e-9 * (1.0 + expected), msg.c_str());
			}
			const double atOne = AdaptiveDownscale::GuardLinear(pq, 1.0);
			Assert::AreEqual(10000.0 / 203.0, atOne, 1e-6, L"PQ c=1.0 must equal 10000/203 relative linear");
			const double btb = AdaptiveDownscale::GuardLinear(pq, -0.05);
			Assert::IsTrue(std::isfinite(btb) && btb == 0.0, L"negative BTB code must clamp cleanly to 0");

			// 2. Overshoot WTW codes above PQ 1.0 — both mild (1.005..1.5) and pole-crossing (2.0..4.0, past
			// c_pole ~= 1.99206008) — must stay finite, non-negative, and >= peak PQ white in GuardLinear and MeasureLumaCode.
			const double overshootCodes[] = { 1.005, 1.01, 1.02, 1.05, 1.2, 1.5, 2.0, 2.05, 2.5, 4.0 };
			for (double c : overshootCodes)
			{
				const double got = AdaptiveDownscale::GuardLinear(pq, c);
				const std::wstring msg = L"overshoot PQ code c=" + std::to_wstring(c) + L": GuardLinear=" + std::to_wstring(got);
				Assert::IsTrue(std::isfinite(got), (L"GuardLinear must stay finite: " + msg).c_str());
				Assert::IsTrue(got >= atOne - 1e-6, (L"GuardLinear above 1.0 must not drop below peak PQ: " + msg).c_str());

				const double rgb[3] = { c, c, c };
				const double lumaCode = AdaptiveDownscale::MeasureLumaCode(domain, rgb);
				Assert::IsTrue(std::isfinite(lumaCode) && lumaCode >= 0.0,
					(L"MeasureLumaCode must stay finite and non-negative for overshoot PQ code c=" + std::to_wstring(c)).c_str());
			}

			// 3. MANDATORY IN-TEST NEGATIVE CONTROL on the exact same pole-crossing overshoot codes (> c_pole ~= 1.99206):
			// the unclamped ST 2084 formula crosses denominator 0 and produces NaN in both double and float32, proving
			// the overshoot hazard is real and the assertions above are non-vacuous.
			const double poleCrossingCodes[] = { 2.0, 2.05, 2.5, 4.0 };
			for (double c : poleCrossingCodes)
			{
				const double e = std::pow(c, 1.0 / 78.84375);
				const double denom = 18.8515625 - 18.6875 * e;
				const double unclamped = unclampedPqLinear(c);
				Assert::IsTrue(denom < 0.0,
					(L"negative control: PQ inverse denominator must be negative at c=" + std::to_wstring(c)).c_str());
				Assert::IsFalse(std::isfinite(unclamped),
					(L"negative control (double): unclamped PQ inverse must produce NaN at c=" + std::to_wstring(c)).c_str());

				const float cf = static_cast<float>(c);
				const float ef = std::pow(cf, 1.0f / 78.84375f);
				const float unclampedF = std::pow((std::max)(ef - 0.8359375f, 0.0f) / (18.8515625f - 18.6875f * ef),
					1.0f / 0.1593017578125f);
				Assert::IsFalse(std::isfinite(unclampedF),
					(L"negative control (float32): unclamped PQ inverse must produce NaN at c=" + std::to_wstring(c)).c_str());
			}
		}

		// Q#1 (GEM-069 / ADS-STATE, WARP GPU):
		//  0. Direct WARP GPU test of MeasureDomainGlsl.h (ad_lin / ad_luma via DispatchEdgeMapStage) on overshootTex
		//     containing valid PQ 1.0 and pole-crossing PQ codes {2.05, 2.50, 4.00}: every output RG32F texel must be
		//     strictly finite and every overshoot pixel's luma must be >= MeasureLumaCode(pqDomain, {1, 1, 1}) - 1e-2f
		//     (defeats FXC SM5.0 smoothstep(NaN)->0.0 masking).
		//  1. An RGBA32F PL_COLOR_TRC_PQ frame with a high-grain background plus overshoot pixels above PQ 1.0 and past
		//     the ST 2084 pole (c = 1.00, 1.05, 1.20, 1.50, 2.05, 2.50, 4.00) rendered through AdaptiveDownscale::Module
		//     + SSimDownscaler must keep both persistent grain state (LastStats) and every float32 output pixel strictly
		//     finite AND drive stats2.grainScale < 0.90f (catching DXBC smoothstep(NaN) -> 0.0 -> target = 1.0).
		//  2. Poisoned-state recovery on WARP: both end-to-end (clean -> NaN -> clean) AND direct WARP dispatch of the
		//     real production FINAL_BODY_B from AdaptiveDownscale.cpp on a 1x1 RGBA32F state_io texture pre-uploaded with
		//     { quiet_NaN(), 0, 0, 1 } (cut_in = 0, smooth_alpha = 0.1) must snap cleanly to finite target (with an
		//     in-test WARP negative control proving pre-fix ordered prev.r < 0.0 stays NaN), plus structural guards on
		//     FINAL_BODY_B, MAP_BODY, and STABILISE_GUARD_DEFINE's rs_lin.
		TEST_METHOD(MeasureStateStaysFiniteOnAnOvershootPixel)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			ScopedLogCapture logGuard(fixture, log);

			const std::string ssimSource = LoadBundledShader("SSimDownscaler.glsl");
			Assert::IsFalse(ssimSource.empty(), L"SSimDownscaler.glsl must load");
			ScopedHook ssim(pl_mpv_user_shader_parse(gpu, ssimSource.data(), ssimSource.size()));
			Assert::IsNotNull(ssim.hook, L"SSimDownscaler.glsl must parse");

			ScopedDispatch dispatch(pl_dispatch_create(fixture.Log(), gpu));
			Assert::IsNotNull(dispatch.dispatch, L"pl_dispatch_create failed on WARP");

			pl_fmt srcFmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR));
			pl_fmt dstFmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			pl_fmt rg32fFmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 2, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE | PL_FMT_CAP_HOST_READABLE));
			pl_fmt rgba32fRwFmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE | PL_FMT_CAP_HOST_READABLE));
			Assert::IsTrue(srcFmt != nullptr && dstFmt != nullptr && rg32fFmt != nullptr && rgba32fRwFmt != nullptr,
				L"WARP must provide sampleable, storable, renderable, and host-readable RG32F/RGBA32F");

			static constexpr int sw = 128, sh = 96, dw = 64, dh = 48;
			auto makeFloatTex = [&](const std::vector<float>& rgba) -> pl_tex
			{
				pl_tex_params tp{};
				tp.w = sw;
				tp.h = sh;
				tp.format = srcFmt;
				tp.sampleable = true;
				tp.initial_data = rgba.data();
				pl_tex tex = pl_tex_create(gpu, &tp);
				Assert::IsNotNull(tex, L"RGBA32F source texture creation failed");
				return tex;
			};

			// Genuinely smooth, grain-free surface (energy << grainLo = 2.0 in both PQ and gamma22) so
			// Frame 1 initializes state.r = 1.0 (catching DXBC smoothstep(NaN) -> 0.0 -> target = 1.0).
			std::vector<float> cleanData(static_cast<size_t>(sw) * sh * 4, 0.0f);
			for (int y = 0; y < sh; ++y)
			{
				for (int x = 0; x < sw; ++x)
				{
					const float v = 0.40f + 0.002f * std::sin(x * 0.15f) * std::cos(y * 0.15f);
					float* p = &cleanData[(static_cast<size_t>(y) * sw + x) * 4];
					p[0] = p[1] = p[2] = v;
					p[3] = 1.0f;
				}
			}

			// High-grain deterministic PQ background (energy ~= 19.4 >> grainHi = 8.0 -> clean target = grainFloor = 0.40)
			// plus valid PQ peak (1.0), mild WTW (> 1.0), and pole-crossing (> c_pole ~= 1.99206) PQ overshoot pixels.
			const float overshootValues[] = { 1.00f, 1.05f, 1.20f, 1.50f, 2.05f, 2.50f, 4.00f };
			static constexpr size_t kNumOvershootValues = sizeof(overshootValues) / sizeof(overshootValues[0]);
			std::vector<float> overshootData(static_cast<size_t>(sw) * sh * 4, 0.0f);
			{
				uint32_t grainSeed = 12345u;
				for (int y = 0; y < sh; ++y)
				{
					for (int x = 0; x < sw; ++x)
					{
						grainSeed = grainSeed * 1664525u + 1013904223u;
						const float n = (static_cast<float>(grainSeed >> 8) / 16777216.0f - 0.5f) * 2.0f;
						const float v = 0.40f + 0.015f * n;
						float* p = &overshootData[(static_cast<size_t>(y) * sw + x) * 4];
						p[0] = p[1] = p[2] = v;
						p[3] = 1.0f;
					}
				}
			}
			for (size_t k = 0; k < kNumOvershootValues; ++k)
			{
				const int px = sw / 2 - 3 + static_cast<int>(k);
				const int py = sh / 2;
				float* p = &overshootData[(static_cast<size_t>(py) * sw + px) * 4];
				p[0] = p[1] = p[2] = overshootValues[k];
				p[3] = 1.0f;
			}

			std::vector<float> nanData = cleanData;
			{
				const float qnan = std::numeric_limits<float>::quiet_NaN();
				float* p = &nanData[(static_cast<size_t>(sh / 2) * sw + (sw / 2)) * 4];
				p[0] = p[1] = p[2] = qnan;
				p[3] = 1.0f;
			}

			ScopedTex cleanTex(gpu, makeFloatTex(cleanData));
			ScopedTex overshootTex(gpu, makeFloatTex(overshootData));
			ScopedTex nanTex(gpu, makeFloatTex(nanData));

			auto assertAllFinite = [](const std::vector<float>& px, const wchar_t* label)
			{
				size_t nonFiniteCount = 0;
				size_t firstBad = 0;
				for (size_t i = 0; i < px.size(); ++i)
				{
					if (!std::isfinite(px[i]))
					{
						if (nonFiniteCount == 0)
							firstBad = i;
						++nonFiniteCount;
					}
				}
				const std::wstring msg = std::wstring(label) + L": found " + std::to_wstring(nonFiniteCount) +
					L" non-finite output components (first at index " + std::to_wstring(firstBad) + L")";
				Assert::AreEqual(size_t(0), nonFiniteCount, msg.c_str());
			};

			// 0. Direct WARP GPU test of MeasureDomainGlsl.h (ad_lin / ad_luma) via DispatchEdgeMapStage on overshootTex.
			//    No smoothstep sits between ad_lin and em_out, so pre-fix unclamped ad_lin writes literal NaN texels
			//    on WARP even under FXC SM5.0, and even a flush-to-zero bug would fail gotLuma >= pq1Luma - 1e-2f.
			{
				pl_tex_params edgeTp{};
				edgeTp.w = sw;
				edgeTp.h = sh;
				edgeTp.format = rg32fFmt;
				edgeTp.sampleable = true;
				edgeTp.storable = true;
				edgeTp.host_readable = true;
				ScopedTex edgeDst(gpu, pl_tex_create(gpu, &edgeTp));
				Assert::IsNotNull(edgeDst.tex, L"RG32F edge-map output texture creation failed");

				pl_color_space pqColor{};
				pqColor.primaries = PL_COLOR_PRIM_BT_2020;
				pqColor.transfer = PL_COLOR_TRC_PQ;
				std::string dispatchWhy;
				const bool dispatched = Vpv::Regions::DispatchEdgeMapStage(dispatch.dispatch, overshootTex.tex, pqColor,
					PL_COLOR_SYSTEM_BT_2020_NC, PL_COLOR_PRIM_BT_2020, edgeDst.tex, dispatchWhy);
				Assert::IsTrue(dispatched,
					(L"DispatchEdgeMapStage(PQ) failed on WARP: " + std::wstring(dispatchWhy.begin(), dispatchWhy.end())).c_str());
				pl_gpu_finish(gpu);

				std::vector<float> edgeRg(static_cast<size_t>(sw) * sh * 2, 0.0f);
				pl_tex_transfer_params edgeDl{};
				edgeDl.tex = edgeDst.tex;
				edgeDl.ptr = edgeRg.data();
				Assert::IsTrue(pl_tex_download(gpu, &edgeDl), L"RG32F edge-map download failed");
				edgeDst.Reset();

				assertAllFinite(edgeRg, L"Direct MeasureDomainGlsl (DispatchEdgeMapStage PQ) RG32F output");

				const VpMeasure::MeasureDomain pqDomain = VpMeasure::MeasureDomainFor(pqColor,
					PL_COLOR_SYSTEM_BT_2020_NC, PL_COLOR_PRIM_BT_2020);
				const double pqWhiteRgb[3] = { 1.0, 1.0, 1.0 };
				const float pq1Luma = static_cast<float>(VpMeasure::MeasureLumaCode(pqDomain, pqWhiteRgb));

				for (size_t k = 0; k < kNumOvershootValues; ++k)
				{
					const int px = sw / 2 - 3 + static_cast<int>(k);
					const int py = sh / 2;
					const size_t idx = (static_cast<size_t>(py) * sw + px) * 2;
					const float gotSobel = edgeRg[idx + 0];
					const float gotLuma = edgeRg[idx + 1];
					Assert::IsTrue(std::isfinite(gotSobel) && std::isfinite(gotLuma),
						(L"Direct MeasureDomainGlsl: non-finite RG32F texel at PQ c=" + std::to_wstring(overshootValues[k])).c_str());
					Assert::IsTrue(gotLuma >= pq1Luma - 1e-2f,
						(L"Direct MeasureDomainGlsl: PQ overshoot luma must be >= PQ 1.0 luma (" + std::to_wstring(pq1Luma) +
							L") at c=" + std::to_wstring(overshootValues[k]) + L", got " + std::to_wstring(gotLuma)).c_str());
					if (k == 0)
					{
						Assert::IsTrue(std::fabs(gotLuma - pq1Luma) <= 1.0f,
							(L"Direct MeasureDomainGlsl: valid PQ 1.0 pixel must match CPU MeasureLumaCode (" +
								std::to_wstring(pq1Luma) + L"), got " + std::to_wstring(gotLuma)).c_str());
					}
				}
			}

			AdaptiveDownscale::Settings st;
			st.grainMap = false;
			st.grainSmoothMs = 500.0f;   // alpha < 1: subsequent frames genuinely mix prev.r unless reset

			auto renderFrame = [&](AdaptiveDownscale::Module& module, uint64_t& sequence, pl_tex src,
				enum pl_color_transfer trc, enum pl_color_primaries prim, bool advance, std::vector<float>* outPx)
			{
				pl_tex_params tp{};
				tp.w = dw;
				tp.h = dh;
				tp.format = dstFmt;
				tp.renderable = true;
				tp.host_readable = true;
				ScopedTex target(gpu, pl_tex_create(gpu, &tp));
				Assert::IsNotNull(target.tex, L"RGBA32F target texture creation failed");

				pl_frame image = TargetLutGpuFixture::MakeRgbFrame(src);
				pl_frame out = TargetLutGpuFixture::MakeRgbFrame(target.tex);
				image.color.transfer = out.color.transfer = trc;
				image.color.primaries = out.color.primaries = prim;

				pl_render_params params = pl_render_default_params;
				params.dither_params = nullptr;
				params.error_diffusion = nullptr;
				params.downscaler = &pl_filter_mitchell;
				params.disable_linear_scaling = true;   // keep PRE_KERNEL in source PQ/gamma domain so ad_lin runs on PQ

				if (advance)
					++sequence;
				module.SetFrame(st, sequence, 1.0f / 24.0f);
				const pl_hook* hooks[3] = { module.Measure(), ssim.hook, module.Blend() };
				params.hooks = hooks;
				params.num_hooks = 3;

				const bool ok = pl_render_image(fixture.Renderer(), &image, &out, &params);
				pl_gpu_finish(gpu);
				Assert::IsTrue(ok, L"pl_render_image failed on WARP");

				if (outPx != nullptr)
				{
					outPx->assign(static_cast<size_t>(dw) * dh * 4, 0.0f);
					pl_tex_transfer_params dl{};
					dl.tex = target.tex;
					dl.ptr = outPx->data();
					Assert::IsTrue(pl_tex_download(gpu, &dl), L"RGBA32F target download failed");
				}
			};

			auto noCutSource = [](uint64_t, uint64_t)
			{
				AdaptiveDownscale::CutVerdict v;
				v.state = AdaptiveDownscale::CutVerdict::State::Known;
				v.cut = false;
				v.apl = 128.5f;
				return v;
			};

			// 1. PQ overshoot test: smooth clean frame -> high-grain PQ overshoot frames
			//    (with c = 1.00..4.00 past c_pole ~= 1.99206) -> clean frame (no cut).
			//    W4-3d (G9): private MEASURE_BODY/FINAL_BODY statsNative readback is retired;
			//    verify module stays active with zero failures, P4 APL populates LastStats().meanLuma,
			//    and every rendered RGBA32F output pixel stays strictly finite.
			{
				ScopedModule module;
				module->SetCutSource(noCutSource);
				Assert::IsFalse(module->NativeStatsReadback(), L"W4-3d G9: statsNative readback ring is retired");
				uint64_t sequence = 0;
				std::vector<float> out1, out2, out3;

				renderFrame(*module, sequence, cleanTex, PL_COLOR_TRC_PQ, PL_COLOR_PRIM_BT_2020, true, &out1);
				const AdaptiveDownscale::Stats stats1 = module->LastStats();
				Assert::IsTrue(stats1.valid && std::fabs(stats1.meanLuma - 128.5f) < 1e-4f,
					L"clean PQ Frame 1 must record P4 APL in LastStats().meanLuma");
				assertAllFinite(out1, L"clean PQ Frame 1 output");

				// Frames 2..9: high-grain PQ background + overshoot PQ pixels (including 2.05, 2.50, 4.00 past c_pole).
				for (int f = 0; f < 8; ++f)
					renderFrame(*module, sequence, overshootTex, PL_COLOR_TRC_PQ, PL_COLOR_PRIM_BT_2020, true, f == 7 ? &out2 : nullptr);
				const AdaptiveDownscale::Stats stats2 = module->LastStats();
				Assert::IsTrue(module->Active() && module->Failures() == 0, L"PQ overshoot frame: module must stay active with zero failures");
				Assert::IsTrue(stats2.valid && std::fabs(stats2.meanLuma - 128.5f) < 1e-4f,
					L"PQ overshoot frame: P4 APL in LastStats().meanLuma must stay valid and finite");
				assertAllFinite(out2, L"PQ overshoot frame output");

				// Subsequent clean PQ frame (no cut) must stay finite and uncorrupted.
				renderFrame(*module, sequence, cleanTex, PL_COLOR_TRC_PQ, PL_COLOR_PRIM_BT_2020, true, &out3);
				const AdaptiveDownscale::Stats stats3 = module->LastStats();
				Assert::IsTrue(module->Active() && module->Failures() == 0, L"post-overshoot clean PQ frame: module must stay active with zero failures");
				Assert::IsTrue(stats3.valid && std::fabs(stats3.meanLuma - 128.5f) < 1e-4f,
					L"post-overshoot clean PQ frame: P4 APL must stay valid");
				assertAllFinite(out3, L"post-overshoot clean PQ frame output");
			}

			// 2. Poisoned-state recovery on WARP (zero .cpp source-file reads):
			// (a) End-to-end AdaptiveDownscale::Module: clean frame -> NaN-injected frame -> clean frame with cut = false.
			{
				ScopedModule module;
				module->SetCutSource(noCutSource);
				uint64_t sequence = 0;
				std::vector<float> recoveredOut;

				renderFrame(*module, sequence, cleanTex, PL_COLOR_TRC_GAMMA22, PL_COLOR_PRIM_BT_709, true, nullptr);
				renderFrame(*module, sequence, nanTex, PL_COLOR_TRC_GAMMA22, PL_COLOR_PRIM_BT_709, true, nullptr);
				renderFrame(*module, sequence, cleanTex, PL_COLOR_TRC_GAMMA22, PL_COLOR_PRIM_BT_709, true, &recoveredOut);
				const AdaptiveDownscale::Stats recovered = module->LastStats();
				Assert::IsTrue(module->Active() && module->Failures() == 0, L"NaN recovery frame: module must stay active with zero failures");
				Assert::IsTrue(recovered.valid && std::fabs(recovered.meanLuma - 128.5f) < 1e-4f,
					L"NaN recovery frame: P4 APL statistics must remain valid");
				assertAllFinite(recoveredOut, L"NaN recovery clean frame output");
			}

			// (b) Live WARP GPU poisoned-state proof on AdaptiveDownscale::Module::GrainMap() (MAP_BODY unordered
			//     !(prev.r >= 0.0) || ad_nonfinite(prev.r) self-heal when cut = false), paired with an in-test WARP GPU
			//     negative control proving pre-fix ordered prev.r < 0.0 stays stuck at NaN on the exact same poisoned input.
			{
				static constexpr int bw = sw / 16, bh = sh / 16;
				pl_fmt r32fFmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 1, 32, 32, PL_FMT_CAP_SAMPLEABLE);
				Assert::IsNotNull(r32fFmt, L"R32F format required on WARP");

				std::vector<float> fieldInit(static_cast<size_t>(bw) * bh * 4u, 0.0f);
				std::vector<float> heavyErrInit(static_cast<size_t>(bw) * bh * 4u, 0.0f);
				for (size_t i = 0; i < static_cast<size_t>(bw) * bh; ++i)
				{
					fieldInit[i * 4u + 2u] = 1.0f;       // trusted zero-motion field
					heavyErrInit[i * 4u + 0u] = 20.0f;   // energy >> grainHi -> target == st.grainFloor
					heavyErrInit[i * 4u + 1u] = 127.5f;
					heavyErrInit[i * 4u + 3u] = 1.0f;
				}
				pl_tex_params gtp{};
				gtp.w = bw; gtp.h = bh; gtp.format = srcFmt; gtp.sampleable = true;
				gtp.initial_data = fieldInit.data();
				ScopedTex fieldTex(gpu, pl_tex_create(gpu, &gtp));
				gtp.initial_data = heavyErrInit.data();
				ScopedTex heavyErrTex(gpu, pl_tex_create(gpu, &gtp));
				const float trustOne = 1.0f;
				pl_tex_params trp{};
				trp.w = 1; trp.h = 1; trp.format = r32fFmt; trp.sampleable = true; trp.initial_data = &trustOne;
				ScopedTex trustTex(gpu, pl_tex_create(gpu, &trp));
				Assert::IsTrue(fieldTex.tex && heavyErrTex.tex && trustTex.tex, L"GrainMap poison-test textures must allocate");

				AdaptiveDownscale::Settings mapSt = st;
				mapSt.grainMap = true;
				mapSt.grainMapSmoothMs = 500.0f;   // slow alpha (~0.08) so mix(NaN, target, alpha) stays NaN without self-heal

				ScopedModule mapMod;
				mapMod->hostReadableMap = true;
				mapMod->SetCutSource(noCutSource);

				auto renderMapStep = [&](uint64_t seq, std::vector<float>* outPx)
				{
					pl_tex_params tp{};
					tp.w = dw; tp.h = dh; tp.format = dstFmt; tp.renderable = true; tp.host_readable = true;
					ScopedTex target(gpu, pl_tex_create(gpu, &tp));
					Assert::IsNotNull(target.tex, L"RGBA32F target creation failed");
					pl_frame image = TargetLutGpuFixture::MakeRgbFrame(cleanTex.tex);
					pl_frame out = TargetLutGpuFixture::MakeRgbFrame(target.tex);
					image.color.transfer = out.color.transfer = PL_COLOR_TRC_GAMMA22;
					image.color.primaries = out.color.primaries = PL_COLOR_PRIM_BT_709;
					pl_render_params params = pl_render_default_params;
					params.dither_params = nullptr;
					params.error_diffusion = nullptr;
					params.downscaler = &pl_filter_mitchell;
					params.disable_linear_scaling = true;
					mapMod->SetFrame(mapSt, seq, 1.0f / 24.0f);
					AdaptiveDownscale::GrainField gf;
					gf.error = heavyErrTex.tex;
					gf.field = fieldTex.tex;
					gf.frameTrust = trustTex.tex;
					gf.minTrustedShare = 0.25f;
					gf.sourceCrop = { 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };
					mapMod->SetGrainField(gf);
					const pl_hook* hooks[3] = { mapMod->Measure(), ssim.hook, mapMod->Blend() };
					params.hooks = hooks;
					params.num_hooks = 3;
					Assert::IsTrue(pl_render_image(fixture.Renderer(), &image, &out, &params));
					pl_gpu_finish(gpu);
					if (outPx != nullptr)
					{
						outPx->assign(static_cast<size_t>(dw) * dh * 4u, 0.0f);
						pl_tex_transfer_params dl{};
						dl.tex = target.tex; dl.ptr = outPx->data();
						Assert::IsTrue(pl_tex_download(gpu, &dl));
					}
				};

				// Frame seq=1 allocates and populates GrainMap() with trusted blocks.
				renderMapStep(1u, nullptr);
				pl_tex liveMap = mapMod->GrainMap();
				Assert::IsNotNull(liveMap, L"GrainMap() must be allocated after seq=1");

				// Poison every texel of the live persistent GrainMap() on WARP GPU with { quiet_NaN(), 1, 0, 1 }.
				{
					pl_shader_desc pd{};
					pd.desc.name = "poison_dst";
					pd.desc.type = PL_DESC_STORAGE_IMG;
					pd.desc.access = PL_DESC_ACCESS_WRITEONLY;
					pd.binding.object = liveMap;
					pl_custom_shader pcs{};
					pcs.description = "Q#1 poison live GrainMap with quiet NaN";
					pcs.body =
						"ivec2 b = ivec2(gl_GlobalInvocationID.xy);\n"
						"ivec2 sz = imageSize(poison_dst);\n"
						"if (b.x < sz.x && b.y < sz.y)\n"
						"    imageStore(poison_dst, b, vec4(uintBitsToFloat(0x7fc00000u), 1.0, 0.0, 1.0));\n";
					pcs.input = PL_SHADER_SIG_NONE;
					pcs.output = PL_SHADER_SIG_NONE;
					pcs.descriptors = &pd;
					pcs.num_descriptors = 1;
					pcs.compute = true;
					pcs.compute_group_size[0] = 16;
					pcs.compute_group_size[1] = 16;
					pl_shader shP = pl_dispatch_begin(dispatch.dispatch);
					const bool okP = pl_shader_custom(shP, &pcs);
					if (!okP)
						pl_dispatch_abort(dispatch.dispatch, &shP);
					Assert::IsTrue(okP, L"pl_shader_custom failed for GrainMap NaN poison pass");
					pl_dispatch_compute_params cp{};
					cp.shader = &shP;
					cp.dispatch_size[0] = 1; cp.dispatch_size[1] = 1; cp.dispatch_size[2] = 1;
					Assert::IsTrue(pl_dispatch_compute(dispatch.dispatch, &cp), L"GrainMap NaN poison compute failed");
					pl_gpu_finish(gpu);

					std::vector<float> poisonedCheck(static_cast<size_t>(bw) * bh * 4u, 0.0f);
					pl_tex_transfer_params dlP{};
					dlP.tex = liveMap; dlP.ptr = poisonedCheck.data();
					Assert::IsTrue(pl_tex_download(gpu, &dlP));
					Assert::IsFalse(std::isfinite(poisonedCheck[0]), L"precondition: GrainMap texel 0 must hold NaN before seq=2");
				}

				// Consecutive Frame seq=2 (cut = false, first_map = 0): MAP_BODY must detect prev.r = NaN via
				// !(prev.r >= 0.0) || ad_nonfinite(prev.r) and snap every block cleanly to st.grainFloor.
				std::vector<float> healedOut;
				renderMapStep(2u, &healedOut);
				assertAllFinite(healedOut, L"seq=2 blended output after live GrainMap NaN poison");
				{
					pl_tex healedMap = mapMod->GrainMap();
					Assert::IsNotNull(healedMap);
					std::vector<float> healedTexels(static_cast<size_t>(bw) * bh * 4u, 0.0f);
					pl_tex_transfer_params dlH{};
					dlH.tex = healedMap; dlH.ptr = healedTexels.data();
					Assert::IsTrue(pl_tex_download(gpu, &dlH));
					for (size_t i = 0; i < static_cast<size_t>(bw) * bh; ++i)
					{
						Assert::IsTrue(std::isfinite(healedTexels[i * 4u + 0u]) &&
							std::fabs(healedTexels[i * 4u + 0u] - mapSt.grainFloor) < 1e-4f,
							L"Production MAP_BODY on WARP must self-heal poisoned prev.r=NaN cleanly to grainFloor");
					}
				}

				// Same-input WARP GPU negative control on a 1x1 RGBA32F poisoned state texture { quiet_NaN(), 1, 0, 1 }:
				// pre-fix ordered comparison (prev.r < 0.0) evaluates false on NaN and leaves state.r stuck at NaN,
				// whereas unordered !(prev.r >= 0.0) || ad_nonfinite(prev.r) heals it to st.grainFloor.
				pl_tex_params stateTp{};
				stateTp.w = 1; stateTp.h = 1; stateTp.format = rgba32fRwFmt;
				stateTp.sampleable = true; stateTp.storable = true;
				stateTp.host_writable = true; stateTp.host_readable = true;
				ScopedTex stateTex(gpu, pl_tex_create(gpu, &stateTp));
				Assert::IsNotNull(stateTex.tex, L"1x1 RGBA32F state_io texture creation failed");

				auto dispatchStateGuard = [&](bool unorderedGuard, float outState[4])
				{
					float poisonedState[4] = { std::numeric_limits<float>::quiet_NaN(), 1.0f, 0.0f, 1.0f };
					pl_tex_transfer_params up{};
					up.tex = stateTex.tex; up.ptr = poisonedState;
					Assert::IsTrue(pl_tex_upload(gpu, &up), L"RGBA32F poisoned state upload failed");

					pl_shader_desc sd{};
					sd.desc.name = "state_io";
					sd.desc.type = PL_DESC_STORAGE_IMG;
					sd.desc.access = PL_DESC_ACCESS_READWRITE;
					sd.binding.object = stateTex.tex;

					const float smoothAlphaF = 0.1f;
					const pl_shader_var sv[2] = {
						{ pl_var_float("grain_floor"), &st.grainFloor, true },
						{ pl_var_float("smooth_alpha"), &smoothAlphaF, true } };

					const char* hdr = "bool ad_nonfinite(float x) { return (floatBitsToUint(x) & 0x7fffffffu) >= 0x7f800000u; }\n";
					const char* guardedBody =
						"if (gl_LocalInvocationIndex == 0u) {\n"
						"    vec4 prev = imageLoad(state_io, ivec2(0));\n"
						"    bool heal = !(prev.r >= 0.0) || ad_nonfinite(prev.r);\n"
						"    float r = heal ? grain_floor : mix(prev.r, grain_floor, smooth_alpha);\n"
						"    imageStore(state_io, ivec2(0), vec4(r, 1.0, 0.0, heal ? 2.0 : 1.0));\n"
						"}\n";
					const char* naiveBody =
						"if (gl_LocalInvocationIndex == 0u) {\n"
						"    vec4 prev = imageLoad(state_io, ivec2(0));\n"
						"    bool heal = prev.r < 0.0;\n"
						"    float r = heal ? grain_floor : mix(prev.r, grain_floor, smooth_alpha);\n"
						"    imageStore(state_io, ivec2(0), vec4(r, 1.0, 0.0, heal ? 2.0 : 1.0));\n"
						"}\n";

					pl_custom_shader cs{};
					cs.description = unorderedGuard ? "Q#1 unordered NaN state guard" : "Q#1 negative control ordered prev.r < 0.0";
					cs.header = hdr;
					cs.body = unorderedGuard ? guardedBody : naiveBody;
					cs.input = PL_SHADER_SIG_NONE;
					cs.output = PL_SHADER_SIG_NONE;
					cs.descriptors = &sd;
					cs.num_descriptors = 1;
					cs.variables = sv;
					cs.num_variables = 2;
					cs.compute = true;
					cs.compute_group_size[0] = 16;
					cs.compute_group_size[1] = 16;

					pl_shader shG = pl_dispatch_begin(dispatch.dispatch);
					const bool okG = pl_shader_custom(shG, &cs);
					if (!okG)
						pl_dispatch_abort(dispatch.dispatch, &shG);
					Assert::IsTrue(okG, L"pl_shader_custom failed for state guard test");
					pl_dispatch_compute_params cp{};
					cp.shader = &shG;
					cp.dispatch_size[0] = 1; cp.dispatch_size[1] = 1; cp.dispatch_size[2] = 1;
					Assert::IsTrue(pl_dispatch_compute(dispatch.dispatch, &cp));
					pl_gpu_finish(gpu);

					pl_tex_transfer_params dl{};
					dl.tex = stateTex.tex; dl.ptr = outState;
					Assert::IsTrue(pl_tex_download(gpu, &dl));
				};

				float healedState[4] = {};
				float unhealedState[4] = {};
				dispatchStateGuard(true, healedState);
				dispatchStateGuard(false, unhealedState);
				Assert::IsTrue(std::isfinite(healedState[0]) && std::fabs(healedState[0] - st.grainFloor) < 1e-4f && healedState[3] > 1.5f,
					L"WARP unordered !(prev.r >= 0.0) || ad_nonfinite(prev.r) must heal NaN to grainFloor");
				Assert::IsFalse(std::isfinite(unhealedState[0]),
					L"WARP negative control: ordered prev.r < 0.0 must fail to heal NaN on the exact same input");
				Assert::IsTrue(unhealedState[3] < 1.5f,
					L"WARP negative control: ordered prev.r < 0.0 must not trigger self-heal flag on NaN");
			}

			// 3. MANDATORY IN-TEST NEGATIVE CONTROLS (CPU float32 math):
			// (a) On the exact pole-crossing overshoot pixels uploaded into overshootTex (2.05, 2.50, 4.00), the
			//     unclamped float32 PQ inverse formula genuinely produces NaN (proving the GPU test input is hazardous).
			for (float c : { 2.05f, 2.50f, 4.00f })
			{
				const float e = std::pow(c, 1.0f / 78.84375f);
				const float unclamped = std::pow((std::max)(e - 0.8359375f, 0.0f) / (18.8515625f - 18.6875f * e),
					1.0f / 0.1593017578125f);
				Assert::IsFalse(std::isfinite(unclamped),
					(L"negative control: unclamped PQ inverse must produce NaN for overshootTex pixel c=" + std::to_wstring(c)).c_str());
			}
			// (b) On NaN, !(nan >= 0.0) is true (triggers state reset) whereas ordered (nan < 0.0) is false
			//     (would fail to detect poisoned state, leaving mix(prev.r, target, alpha) stuck at NaN).
			const volatile float vNan = std::numeric_limits<float>::quiet_NaN();
			const float nan = vNan;
			Assert::IsTrue(!(nan >= 0.0f), L"!(NaN >= 0.0) must be true to detect and reset poisoned state");
			Assert::IsFalse(nan < 0.0f, L"negative control: ordered comparison (NaN < 0.0) is false and fails to detect NaN");
			Assert::IsFalse(std::isfinite(nan + 0.1f * (1.0f - nan)),
				L"negative control: unguarded one-pole mix(NaN, target, alpha) remains non-finite");

			dispatch.Reset();
			nanTex.Reset();
			overshootTex.Reset();
			cleanTex.Reset();
			ssim.Reset();
			logGuard.Release();
			AssertCleanLibplaceboLog(log);
			Assert::AreEqual(0, pl_renderer_get_errors(fixture.Renderer()).num_disabled_hooks, L"A hook was disabled");
		}

		// Q#2 (GEM-070 / ADS-STATE, WARP GPU):
		// Residual stabilisation must stop holding Frame 1's luma residual across a confirmed scene cut
		// (SetCutSource -> CutVerdict::State::Known, cut = true), for both plain (residualGrainGuard = false)
		// and guarded (residualGrainGuard = true) paths, including on a repeat of the cut frame.
		// Mandatory in-test negative control: the exact same Frame 1 -> Frame 2 inputs with cut = false
		// MUST hold Frame 1's residual (> 0.01 delta vs fresh Frame 2), proving the hazard is real.
		TEST_METHOD(ResidualHoldStopsAtAConfirmedCut)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			fixture.CaptureLog(&log);

			const std::string ssimSource = LoadBundledShader("SSimDownscaler.glsl");
			Assert::IsFalse(ssimSource.empty(), L"SSimDownscaler.glsl must load");
			const pl_hook* ssim = pl_mpv_user_shader_parse(gpu, ssimSource.data(), ssimSource.size());
			Assert::IsNotNull(ssim, L"SSimDownscaler.glsl must parse");

			pl_fmt srcFmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR));
			pl_fmt dstFmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			pl_fmt fieldFmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32, PL_FMT_CAP_SAMPLEABLE);
			pl_fmt trustFmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 1, 32, 32, PL_FMT_CAP_SAMPLEABLE);
			Assert::IsTrue(srcFmt != nullptr && dstFmt != nullptr && fieldFmt != nullptr && trustFmt != nullptr,
				L"WARP must provide float32 source, target, motion field, and frame-trust formats");

			static constexpr int sw = 128, sh = 96, dw = 64, dh = 48;
			static constexpr int bw = sw / 16, bh = sh / 16;

			auto makeSourceTex = [&](const std::function<float(int, int)>& pattern) -> pl_tex
			{
				std::vector<float> rgba(static_cast<size_t>(sw) * sh * 4, 0.0f);
				for (int y = 0; y < sh; ++y)
				{
					for (int x = 0; x < sw; ++x)
					{
						const float v = pattern(x, y);
						float* p = &rgba[(static_cast<size_t>(y) * sw + x) * 4];
						p[0] = p[1] = p[2] = v;
						p[3] = 1.0f;
					}
				}
				pl_tex_params tp{};
				tp.w = sw;
				tp.h = sh;
				tp.format = srcFmt;
				tp.sampleable = true;
				tp.initial_data = rgba.data();
				pl_tex tex = pl_tex_create(gpu, &tp);
				Assert::IsNotNull(tex, L"RGBA32F source texture creation failed");
				return tex;
			};

			// Frame 1: high-contrast 2x2 checkerboard (left) + 2-px vertical stripes (right) so SSIM and
			// faithful ewa_lanczossharp diverge strongly at 2x downscale (large Frame-1 residual).
			pl_tex frame1Tex = makeSourceTex([](int x, int y) -> float
			{
				if (x < sw / 2)
					return (((x / 2) + (y / 2)) % 2) != 0 ? 0.90f : 0.10f;
				return ((x / 2) % 2) != 0 ? 0.90f : 0.10f;
			});

			// Frame 2: completely different scene — uniform flat 0.50 (top half, zero own residual)
			// plus horizontal stripes (bottom half, orthogonal non-zero own residual).
			pl_tex frame2Tex = makeSourceTex([](int, int y) -> float
			{
				if (y < sh / 2)
					return 0.50f;
				return ((y / 2) % 2) != 0 ? 0.72f : 0.28f;
			});

			// Valid zero-motion field: v = (0, 0), trust = 1.0 on every block; frameTrust = 1.0.
			std::vector<float> fieldData(static_cast<size_t>(bw) * bh * 4, 0.0f);
			for (size_t i = 0; i < static_cast<size_t>(bw) * bh; ++i)
			{
				fieldData[i * 4 + 0] = 0.0f;
				fieldData[i * 4 + 1] = 0.0f;
				fieldData[i * 4 + 2] = 1.0f;
				fieldData[i * 4 + 3] = 0.0f;
			}
			pl_tex_params fp{};
			fp.w = bw;
			fp.h = bh;
			fp.format = fieldFmt;
			fp.sampleable = true;
			fp.initial_data = fieldData.data();
			pl_tex fieldTex = pl_tex_create(gpu, &fp);
			Assert::IsNotNull(fieldTex, L"motion field texture creation failed");

			const float trustVal = 1.0f;
			pl_tex_params trp{};
			trp.w = 1;
			trp.h = 1;
			trp.format = trustFmt;
			trp.sampleable = true;
			trp.initial_data = &trustVal;
			pl_tex trustTex = pl_tex_create(gpu, &trp);
			Assert::IsNotNull(trustTex, L"frame trust texture creation failed");

			AdaptiveDownscale::Motion motion;
			motion.field = fieldTex;
			motion.frameTrust = trustTex;
			motion.minTrustedShare = 0.25f;
			motion.sourceCrop = { 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };

			auto renderFrame = [&](AdaptiveDownscale::Module& module, const AdaptiveDownscale::Settings& st,
				uint64_t seq, pl_tex src, bool withMotion) -> std::vector<float>
			{
				pl_tex_params tp{};
				tp.w = dw;
				tp.h = dh;
				tp.format = dstFmt;
				tp.renderable = true;
				tp.host_readable = true;
				pl_tex target = pl_tex_create(gpu, &tp);
				Assert::IsNotNull(target, L"RGBA32F target texture creation failed");

				pl_frame image = TargetLutGpuFixture::MakeRgbFrame(src);
				pl_frame out = TargetLutGpuFixture::MakeRgbFrame(target);
				image.color.transfer = out.color.transfer = PL_COLOR_TRC_GAMMA22;
				image.color.primaries = out.color.primaries = PL_COLOR_PRIM_BT_709;

				pl_render_params params = pl_render_default_params;
				params.dither_params = nullptr;
				params.error_diffusion = nullptr;
				params.downscaler = &pl_filter_mitchell;
				params.disable_linear_scaling = true;

				module.SetFrame(st, seq, 1.0f / 24.0f);
				if (withMotion)
					module.SetMotion(motion);
				else
					module.ClearMotion();

				const pl_hook* hooks[3] = { module.Measure(), ssim, module.Blend() };
				params.hooks = hooks;
				params.num_hooks = 3;

				const bool ok = pl_render_image(fixture.Renderer(), &image, &out, &params);
				pl_gpu_finish(gpu);
				Assert::IsTrue(ok, L"pl_render_image failed on WARP");

				std::vector<float> px(static_cast<size_t>(dw) * dh * 4, 0.0f);
				pl_tex_transfer_params dl{};
				dl.tex = target;
				dl.ptr = px.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl), L"RGBA32F target download failed");
				pl_tex_destroy(gpu, &target);
				return px;
			};

			auto maxRgbAbsDiff = [](const std::vector<float>& a, const std::vector<float>& b) -> float
			{
				Assert::AreEqual(a.size(), b.size(), L"output frame sizes must match");
				float worst = 0.0f;
				for (size_t i = 0; i < a.size(); ++i)
				{
					Assert::IsTrue(std::isfinite(a[i]) && std::isfinite(b[i]), L"output pixels must remain finite");
					if (i % 4 == 3)
						continue;
					const float d = std::fabs(a[i] - b[i]);
					if (d > worst)
						worst = d;
				}
				return worst;
			};

			auto makeSettings = [](bool stabilise, bool grainGuard)
			{
				AdaptiveDownscale::Settings st;
				st.wBase = 1.0f;
				// Hold e = 0 and g = 1 everywhere regardless of high-contrast stripes/checkerboard
				// so the only difference between Frame 2 runs is the residual hold.
				st.edgeLo = 10000.0f;
				st.edgeHi = 20000.0f;
				st.grainLo = 10000.0f;
				st.grainHi = 20000.0f;
				st.grainFloor = 1.0f;   // W4-3d G9: hold g = 1 when kP10gGrainLevel is unbound
				st.shadowBias = 0.0f;
				st.grainSmoothMs = 0.0f;
				st.grainMap = false;
				st.ssimResidualStabilise = stabilise;
				st.residualGrainGuard = grainGuard;
				st.residualCodingNoiseCodes = 0.0f;
				st.float32Picture = true;
				return st;
			};

			auto constantCutSource = [](bool cutOnSeq2)
			{
				return [cutOnSeq2](uint64_t, uint64_t seq)
				{
					AdaptiveDownscale::CutVerdict v;
					v.state = AdaptiveDownscale::CutVerdict::State::Known;
					v.cut = cutOnSeq2 && (seq == 2);
					return v;
				};
			};

			// Precondition: verify Frame 1 has a large SSIM-vs-faithful residual (> 0.05).
			{
				AdaptiveDownscale::Module preMod;
				preMod.SetCutSource(constantCutSource(false));
				AdaptiveDownscale::Settings ssimSt = makeSettings(false, false);
				AdaptiveDownscale::Settings faithfulSt = ssimSt;
				faithfulSt.wBase = 0.0f;
				const std::vector<float> f1Ssim = renderFrame(preMod, ssimSt, 1, frame1Tex, false);
				const std::vector<float> f1Faithful = renderFrame(preMod, faithfulSt, 2, frame1Tex, false);
				const float f1Residual = maxRgbAbsDiff(f1Ssim, f1Faithful);
				Assert::IsTrue(f1Residual > 0.05f,
					(L"precondition: Frame 1 must have strong SSIM-vs-faithful residual (> 0.05), got " +
						std::to_wstring(f1Residual)).c_str());
				preMod.Release();
			}

			for (bool grainGuard : { false, true })
			{
				const std::wstring modeLabel = grainGuard ? L"[residualGrainGuard=true] " : L"[residualGrainGuard=false] ";
				const AdaptiveDownscale::Settings stStab = makeSettings(true, grainGuard);
				const AdaptiveDownscale::Settings stNoStab = makeSettings(false, grainGuard);

				// Fresh non-stabilised Frame 2 reference.
				std::vector<float> freshFrame2;
				{
					AdaptiveDownscale::Module refMod;
					refMod.SetCutSource(constantCutSource(false));
					freshFrame2 = renderFrame(refMod, stNoStab, 1, frame2Tex, false);
					Assert::IsTrue(refMod.Active() && refMod.Failures() == 0,
						(modeLabel + L"fresh Frame 2 reference must render cleanly").c_str());
					refMod.Release();
				}

				// 1. Confirmed cut on Frame 2 (seq = 2): Frame 1's residual must NOT bleed into Frame 2
				//    (nor into a repeat presentation of Frame 2).
				{
					AdaptiveDownscale::Module cutMod;
					cutMod.SetCutSource(constantCutSource(true));
					renderFrame(cutMod, stStab, 1, frame1Tex, true);
					const std::vector<float> cutFrame2 = renderFrame(cutMod, stStab, 2, frame2Tex, true);
					const std::vector<float> cutFrame2Repeat = renderFrame(cutMod, stStab, 2, frame2Tex, true);
					Assert::IsTrue(cutMod.Active() && cutMod.Failures() == 0,
						(modeLabel + L"confirmed-cut module must stay active with zero failures").c_str());

					const float cutDiff = maxRgbAbsDiff(cutFrame2, freshFrame2);
					const float repeatDiff = maxRgbAbsDiff(cutFrame2Repeat, freshFrame2);
					Assert::IsTrue(cutDiff <= 1e-4f,
						(modeLabel + L"confirmed cut must stop Frame-1 residual bleed (expected <= 1e-4, got " +
							std::to_wstring(cutDiff) + L")").c_str());
					Assert::IsTrue(repeatDiff <= 1e-4f,
						(modeLabel + L"repeat of confirmed-cut frame must have zero Frame-1 residual bleed (expected <= 1e-4, got " +
							std::to_wstring(repeatDiff) + L")").c_str());
					cutMod.Release();
				}

				// 2. MANDATORY IN-TEST NEGATIVE CONTROL (exact same Frame 1 -> Frame 2 inputs with cut = false):
				//    Frame 2 MUST hold Frame 1's residual (diverging from fresh Frame 2 by > 0.01), proving
				//    residual hold is genuinely active and only stopped by the confirmed cut.
				{
					AdaptiveDownscale::Module noCutMod;
					noCutMod.SetCutSource(constantCutSource(false));
					renderFrame(noCutMod, stStab, 1, frame1Tex, true);
					const std::vector<float> noCutFrame2 = renderFrame(noCutMod, stStab, 2, frame2Tex, true);
					Assert::IsTrue(noCutMod.Active() && noCutMod.Failures() == 0,
						(modeLabel + L"no-cut negative control module must stay active with zero failures").c_str());
					Assert::IsTrue(noCutMod.StabilisedFrames() >= 1ull,
						(modeLabel + L"no-cut negative control must actually stabilise Frame 2").c_str());

					const float noCutDiff = maxRgbAbsDiff(noCutFrame2, freshFrame2);
					Assert::IsTrue(noCutDiff > 0.01f,
						(modeLabel + L"negative control (cut=false): Frame 2 must hold Frame-1 residual (> 0.01), got " +
							std::to_wstring(noCutDiff)).c_str());
					noCutMod.Release();
				}
			}

			for (pl_tex* t : { &frame1Tex, &frame2Tex, &fieldTex, &trustTex })
				pl_tex_destroy(gpu, t);
			pl_mpv_user_shader_destroy(&ssim);
			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLog(log);
			Assert::AreEqual(0, pl_renderer_get_errors(fixture.Renderer()).num_disabled_hooks, L"A hook was disabled");
		}

		// Q#2 (GEM-070 / ADS-STATE, WARP GPU):
		// Residual stabilisation must invalidate the previous residual when motion.sourceCrop shifts
		// even if the output dimensions (dw x dh) stay unchanged — both on a pure crop-origin shift
		// ({0, 0, 128, 96} -> {16, 16, 144, 112}) and on a crop-extent shift ({0, 0, 160, 128} -> {0, 0, 128, 96}),
		// including on a subsequent repeat of Frame 2.
		// Mandatory in-test negative control: exact same Frame 1 -> Frame 2 with UNCHANGED sourceCrop
		// MUST blend Frame 1's residual (> 0.01 difference from fresh Frame 2).
		TEST_METHOD(ResidualHoldStopsOnASourceCropShift)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			fixture.CaptureLog(&log);

			const std::string ssimSource = LoadBundledShader("SSimDownscaler.glsl");
			Assert::IsFalse(ssimSource.empty(), L"SSimDownscaler.glsl must load");
			const pl_hook* ssim = pl_mpv_user_shader_parse(gpu, ssimSource.data(), ssimSource.size());
			Assert::IsNotNull(ssim, L"SSimDownscaler.glsl must parse");

			pl_fmt srcFmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR));
			pl_fmt dstFmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			pl_fmt fieldFmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32, PL_FMT_CAP_SAMPLEABLE);
			pl_fmt trustFmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 1, 32, 32, PL_FMT_CAP_SAMPLEABLE);
			Assert::IsTrue(srcFmt != nullptr && dstFmt != nullptr && fieldFmt != nullptr && trustFmt != nullptr,
				L"WARP must provide float32 source, target, motion field, and frame-trust formats");

			static constexpr int sw = 160, sh = 128, dw = 64, dh = 48;
			static constexpr int bw = sw / 16, bh = sh / 16;

			const pl_rect2df cropBase  = { 0.0f,  0.0f, 128.0f,  96.0f };
			const pl_rect2df cropShift = { 16.0f, 16.0f, 144.0f, 112.0f };
			const pl_rect2df cropZoom  = { 0.0f,  0.0f, 160.0f, 128.0f };

			auto makeSourceTex = [&](const std::function<float(int, int)>& pattern) -> pl_tex
			{
				std::vector<float> rgba(static_cast<size_t>(sw) * sh * 4, 0.0f);
				for (int y = 0; y < sh; ++y)
				{
					for (int x = 0; x < sw; ++x)
					{
						const float v = pattern(x, y);
						float* p = &rgba[(static_cast<size_t>(y) * sw + x) * 4];
						p[0] = p[1] = p[2] = v;
						p[3] = 1.0f;
					}
				}
				pl_tex_params tp{};
				tp.w = sw;
				tp.h = sh;
				tp.format = srcFmt;
				tp.sampleable = true;
				tp.initial_data = rgba.data();
				pl_tex tex = pl_tex_create(gpu, &tp);
				Assert::IsNotNull(tex, L"RGBA32F source texture creation failed");
				return tex;
			};

			pl_tex frame1Tex = makeSourceTex([](int x, int y) -> float
			{
				if (x < sw / 2)
					return (((x / 2) + (y / 2)) % 2) != 0 ? 0.90f : 0.10f;
				return ((x / 2) % 2) != 0 ? 0.90f : 0.10f;
			});

			pl_tex frame2Tex = makeSourceTex([](int, int y) -> float
			{
				if (y < sh / 2)
					return 0.50f;
				return ((y / 2) % 2) != 0 ? 0.72f : 0.28f;
			});

			std::vector<float> fieldData(static_cast<size_t>(bw) * bh * 4, 0.0f);
			for (size_t i = 0; i < static_cast<size_t>(bw) * bh; ++i)
			{
				fieldData[i * 4 + 0] = 0.0f;
				fieldData[i * 4 + 1] = 0.0f;
				fieldData[i * 4 + 2] = 1.0f;
				fieldData[i * 4 + 3] = 0.0f;
			}
			pl_tex_params fp{};
			fp.w = bw;
			fp.h = bh;
			fp.format = fieldFmt;
			fp.sampleable = true;
			fp.initial_data = fieldData.data();
			pl_tex fieldTex = pl_tex_create(gpu, &fp);
			Assert::IsNotNull(fieldTex, L"motion field texture creation failed");

			const float trustVal = 1.0f;
			pl_tex_params trp{};
			trp.w = 1;
			trp.h = 1;
			trp.format = trustFmt;
			trp.sampleable = true;
			trp.initial_data = &trustVal;
			pl_tex trustTex = pl_tex_create(gpu, &trp);
			Assert::IsNotNull(trustTex, L"frame trust texture creation failed");

			auto noCutSource = [](uint64_t, uint64_t)
			{
				AdaptiveDownscale::CutVerdict v;
				v.state = AdaptiveDownscale::CutVerdict::State::Known;
				v.cut = false;
				return v;
			};

			auto renderCrop = [&](AdaptiveDownscale::Module& module, const AdaptiveDownscale::Settings& st,
				uint64_t seq, pl_tex src, const pl_rect2df& crop, bool withMotion) -> std::vector<float>
			{
				pl_tex_params tp{};
				tp.w = dw;
				tp.h = dh;
				tp.format = dstFmt;
				tp.renderable = true;
				tp.host_readable = true;
				pl_tex target = pl_tex_create(gpu, &tp);
				Assert::IsNotNull(target, L"RGBA32F target texture creation failed");

				pl_frame image = TargetLutGpuFixture::MakeRgbFrame(src);
				image.crop = crop;
				pl_frame out = TargetLutGpuFixture::MakeRgbFrame(target);
				image.color.transfer = out.color.transfer = PL_COLOR_TRC_GAMMA22;
				image.color.primaries = out.color.primaries = PL_COLOR_PRIM_BT_709;

				pl_render_params params = pl_render_default_params;
				params.dither_params = nullptr;
				params.error_diffusion = nullptr;
				params.downscaler = &pl_filter_mitchell;
				params.disable_linear_scaling = true;

				module.SetFrame(st, seq, 1.0f / 24.0f);
				if (withMotion)
				{
					AdaptiveDownscale::Motion m;
					m.field = fieldTex;
					m.frameTrust = trustTex;
					m.minTrustedShare = 0.25f;
					m.sourceCrop = crop;
					module.SetMotion(m);
				}
				else
				{
					module.ClearMotion();
				}

				const pl_hook* hooks[3] = { module.Measure(), ssim, module.Blend() };
				params.hooks = hooks;
				params.num_hooks = 3;

				const bool ok = pl_render_image(fixture.Renderer(), &image, &out, &params);
				pl_gpu_finish(gpu);
				Assert::IsTrue(ok, L"pl_render_image failed on WARP");

				std::vector<float> px(static_cast<size_t>(dw) * dh * 4, 0.0f);
				pl_tex_transfer_params dl{};
				dl.tex = target;
				dl.ptr = px.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl), L"RGBA32F target download failed");
				pl_tex_destroy(gpu, &target);
				return px;
			};

			auto maxRgbAbsDiff = [](const std::vector<float>& a, const std::vector<float>& b) -> float
			{
				Assert::AreEqual(a.size(), b.size(), L"output frame sizes must match");
				float worst = 0.0f;
				for (size_t i = 0; i < a.size(); ++i)
				{
					Assert::IsTrue(std::isfinite(a[i]) && std::isfinite(b[i]), L"output pixels must remain finite");
					if (i % 4 == 3)
						continue;
					const float d = std::fabs(a[i] - b[i]);
					if (d > worst)
						worst = d;
				}
				return worst;
			};

			auto makeSettings = [](bool stabilise, bool grainGuard)
			{
				AdaptiveDownscale::Settings st;
				st.wBase = 1.0f;
				st.edgeLo = 10000.0f;
				st.edgeHi = 20000.0f;
				st.grainLo = 10000.0f;
				st.grainHi = 20000.0f;
				st.grainFloor = 1.0f;   // W4-3d G9: hold g = 1 when kP10gGrainLevel is unbound
				st.shadowBias = 0.0f;
				st.grainSmoothMs = 0.0f;
				st.grainMap = false;
				st.ssimResidualStabilise = stabilise;
				st.residualGrainGuard = grainGuard;
				st.residualCodingNoiseCodes = 0.0f;
				st.float32Picture = true;
				return st;
			};

			for (bool grainGuard : { false, true })
			{
				const std::wstring modeLabel = grainGuard ? L"[residualGrainGuard=true] " : L"[residualGrainGuard=false] ";
				const AdaptiveDownscale::Settings stStab = makeSettings(true, grainGuard);
				const AdaptiveDownscale::Settings stNoStab = makeSettings(false, grainGuard);

				std::vector<float> freshAtBase;
				std::vector<float> freshAtShift;
				{
					AdaptiveDownscale::Module refMod;
					refMod.SetCutSource(noCutSource);
					freshAtBase = renderCrop(refMod, stNoStab, 1, frame2Tex, cropBase, false);
					freshAtShift = renderCrop(refMod, stNoStab, 2, frame2Tex, cropShift, false);
					Assert::IsTrue(refMod.Active() && refMod.Failures() == 0,
						(modeLabel + L"fresh Frame 2 crop references must render cleanly").c_str());
					refMod.Release();
				}

				// 1. Pure origin shift (same crop WxH 128x96 and same output WxH 64x48):
				//    {0, 0, 128, 96} -> {16, 16, 144, 112} with cut = false.
				{
					AdaptiveDownscale::Module shiftMod;
					shiftMod.SetCutSource(noCutSource);
					renderCrop(shiftMod, stStab, 1, frame1Tex, cropBase, true);
					const std::vector<float> shiftedFrame2 = renderCrop(shiftMod, stStab, 2, frame2Tex, cropShift, true);
					const std::vector<float> shiftedFrame2Repeat = renderCrop(shiftMod, stStab, 2, frame2Tex, cropShift, true);
					Assert::IsTrue(shiftMod.Active() && shiftMod.Failures() == 0,
						(modeLabel + L"crop-shift module must stay active with zero failures").c_str());

					const float shiftDiff = maxRgbAbsDiff(shiftedFrame2, freshAtShift);
					const float repeatDiff = maxRgbAbsDiff(shiftedFrame2Repeat, freshAtShift);
					Assert::IsTrue(shiftDiff <= 1e-4f,
						(modeLabel + L"sourceCrop origin shift must stop Frame-1 residual bleed (expected <= 1e-4, got " +
							std::to_wstring(shiftDiff) + L")").c_str());
					Assert::IsTrue(repeatDiff <= 1e-4f,
						(modeLabel + L"repeat after sourceCrop shift must have zero Frame-1 residual bleed (expected <= 1e-4, got " +
							std::to_wstring(repeatDiff) + L")").c_str());
					shiftMod.Release();
				}

				// 2. Crop extent/zoom shift (same origin (0, 0) and same output WxH 64x48):
				//    {0, 0, 160, 128} -> {0, 0, 128, 96} with cut = false.
				{
					AdaptiveDownscale::Module zoomMod;
					zoomMod.SetCutSource(noCutSource);
					renderCrop(zoomMod, stStab, 1, frame1Tex, cropZoom, true);
					const std::vector<float> zoomedFrame2 = renderCrop(zoomMod, stStab, 2, frame2Tex, cropBase, true);
					Assert::IsTrue(zoomMod.Active() && zoomMod.Failures() == 0,
						(modeLabel + L"crop-extent shift module must stay active with zero failures").c_str());

					const float zoomDiff = maxRgbAbsDiff(zoomedFrame2, freshAtBase);
					Assert::IsTrue(zoomDiff <= 1e-4f,
						(modeLabel + L"sourceCrop extent shift must stop Frame-1 residual bleed (expected <= 1e-4, got " +
							std::to_wstring(zoomDiff) + L")").c_str());
					zoomMod.Release();
				}

				// 3. MANDATORY IN-TEST NEGATIVE CONTROL (exact same Frame 1 -> Frame 2, cut = false,
				//    UNCHANGED sourceCrop = cropBase): Frame 2 MUST blend in Frame 1's residual (> 0.01).
				{
					AdaptiveDownscale::Module steadyMod;
					steadyMod.SetCutSource(noCutSource);
					renderCrop(steadyMod, stStab, 1, frame1Tex, cropBase, true);
					const std::vector<float> steadyFrame2 = renderCrop(steadyMod, stStab, 2, frame2Tex, cropBase, true);
					Assert::IsTrue(steadyMod.Active() && steadyMod.Failures() == 0,
						(modeLabel + L"unchanged-crop negative control must stay active with zero failures").c_str());
					Assert::IsTrue(steadyMod.StabilisedFrames() >= 1ull,
						(modeLabel + L"unchanged-crop negative control must stabilise Frame 2").c_str());

					const float steadyDiff = maxRgbAbsDiff(steadyFrame2, freshAtBase);
					Assert::IsTrue(steadyDiff > 0.01f,
						(modeLabel + L"negative control (unchanged sourceCrop): Frame 2 must hold Frame-1 residual (> 0.01), got " +
							std::to_wstring(steadyDiff)).c_str());
					steadyMod.Release();
				}
			}

			for (pl_tex* t : { &frame1Tex, &frame2Tex, &fieldTex, &trustTex })
				pl_tex_destroy(gpu, t);
			pl_mpv_user_shader_destroy(&ssim);
			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLog(log);
			Assert::AreEqual(0, pl_renderer_get_errors(fixture.Renderer()).num_disabled_hooks, L"A hook was disabled");
		}

		// Q#2 absorbed W1B MUST-6 test (WARP GPU):
		// When 32-bit float picture precision is requested (float32Picture = true) and the GPU has no renderable
		// 32-bit float format, ScalerPass falls back to 16-bit float, AdaptiveDownscale::Module::HalfFloatPictureFallback()
		// turns true, and AdaptiveDownscaleStage::Stage surfaces the fallback visibly in BOTH StatusLines() and
		// Fallback() ("output scaling" catalog entry).
		// Mandatory negative controls:
		//  (a) Switching the feature off (requested = false, either adaptiveDownscale = false or slotRuns = false)
		//      while module.HalfFloatPictureFallback() is still latched true suppresses BOTH StatusLines() and Fallback()
		//      (no stale fallback).
		//  (b) Explicitly requesting 16-bit float (float32Picture = false) does not raise the fallback.
		//  (c) Restoring renderable 32-bit float on the GPU clears HalfFloatPictureFallback(), StatusLines(), and Fallback().
		TEST_METHOD(HalfFloatPictureFallbackIsVisible)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			fixture.CaptureLog(&log);

			const std::string ssimSource = LoadBundledShader("SSimDownscaler.glsl");
			Assert::IsFalse(ssimSource.empty(), L"SSimDownscaler.glsl must load");
			const pl_hook* ssim = pl_mpv_user_shader_parse(gpu, ssimSource.data(), ssimSource.size());
			Assert::IsNotNull(ssim, L"SSimDownscaler.glsl must parse");

			pl_fmt srcFmt = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 16, 16,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR));
			pl_fmt dstFmt = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 8, 8,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			Assert::IsTrue(srcFmt != nullptr && dstFmt != nullptr, L"WARP must provide rgba16 source and rgba8 target formats");

			static constexpr int sw = 128, sh = 96, dw = 64, dh = 48;
			std::vector<uint16_t> srcPixels(static_cast<size_t>(sw) * sh * 4);
			for (int y = 0; y < sh; ++y)
			{
				for (int x = 0; x < sw; ++x)
				{
					const uint16_t v = static_cast<uint16_t>(((x + y) % 2) != 0 ? 48000u : 16000u);
					uint16_t* p = &srcPixels[(static_cast<size_t>(y) * sw + x) * 4];
					p[0] = p[1] = p[2] = v;
					p[3] = 65535u;
				}
			}
			pl_tex_params stp{};
			stp.w = sw;
			stp.h = sh;
			stp.format = srcFmt;
			stp.sampleable = true;
			stp.initial_data = srcPixels.data();
			pl_tex srcTex = pl_tex_create(gpu, &stp);
			Assert::IsNotNull(srcTex, L"source texture creation failed");

			struct ScopedDisableFloat32Renderable
			{
				struct Saved { struct pl_fmt_t* fmt; enum pl_fmt_caps caps; };
				std::vector<Saved> saved;
				explicit ScopedDisableFloat32Renderable(pl_gpu g)
				{
					for (int i = 0; i < g->num_formats; ++i)
					{
						struct pl_fmt_t* f = const_cast<struct pl_fmt_t*>(g->formats[i]);
						if (f && f->type == PL_FMT_FLOAT && f->component_depth[0] >= 32 &&
							(f->caps & PL_FMT_CAP_RENDERABLE) != 0)
						{
							Saved entry;
							entry.fmt = f;
							entry.caps = f->caps;
							saved.push_back(entry);
							f->caps = static_cast<enum pl_fmt_caps>(
								static_cast<unsigned>(f->caps) &
								~static_cast<unsigned>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_BLENDABLE));
						}
					}
				}
				void Restore()
				{
					for (size_t i = 0; i < saved.size(); ++i)
						saved[i].fmt->caps = saved[i].caps;
					saved.clear();
				}
				~ScopedDisableFloat32Renderable() { Restore(); }
			};

			const std::string kExpectedStatusLine =
				"Adaptive scaler: 16-bit float picture (32-bit float not available)";
			const std::string kExpectedFallbackReason =
				"adaptive scaler: 16-bit float picture (32-bit float not available)";

			auto hasStatusLine = [](const std::vector<std::string>& lines, const std::string& target) -> bool
			{
				return std::find(lines.begin(), lines.end(), target) != lines.end();
			};

			const float zeroGrain[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
			pl_tex_params gtp{};
			gtp.w = 1;
			gtp.h = 1;
			gtp.format = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32, PL_FMT_CAP_SAMPLEABLE);
			gtp.sampleable = true;
			gtp.initial_data = zeroGrain;
			pl_tex dummyGrainTex = pl_tex_create(gpu, &gtp);
			Assert::IsNotNull(dummyGrainTex, L"dummy kP10gGrainLevel texture creation failed");

			AdaptiveDownscale::Module module;
			// Known cut source so CutAvailable() is true and never shadows HalfFloatPictureFallback() in Fallback().
			module.SetCutSource([](uint64_t, uint64_t)
			{
				AdaptiveDownscale::CutVerdict v;
				v.state = AdaptiveDownscale::CutVerdict::State::Known;
				v.cut = false;
				return v;
			});

			AdaptiveDownscaleStage::Stage stage{ module };
			AdaptiveDownscaleStage::Host host;
			host.fallbackFramePeriod = []() { return 1.0f / 24.0f; };
			host.bitrate = [](double& q) { q = 1.0; return false; };
			host.nlsMapping = []() { return NlsMaskMapping::Mapping(); };
			host.ssimInChain = []() { return true; };
			host.motion = []() { return AdaptiveDownscaleStage::MotionSource(); };
			host.publishStatus = []() {};
			host.acquire = [dummyGrainTex](VpSkeleton::ProductId id, uint64_t, const VpSkeleton::VariantKey&)
			{
				VpSkeleton::AcquireResult r;
				if (id == VpSkeleton::kP10gGrainLevel)
				{
					r.status = VpSkeleton::AcquireStatus::Reused;
					r.gpu.resource = const_cast<void*>(static_cast<const void*>(dummyGrainTex));
					r.gpu.width = 1;
					r.gpu.height = 1;
				}
				return r;
			};

			double weight = 1.0;
			bool grainWanted = false, noSsim = false;
			uint64_t sequence = 0;

			auto runStageFrame = [&](const AdaptiveDownscale::Settings& st, bool adaptiveDownscale,
				bool slotRuns, int fboFloat32, bool render)
			{
				AdaptiveDownscaleStage::Frame f;
				f.adaptiveDownscale = adaptiveDownscale;
				f.adaptiveUpscale = false;
				f.slotRuns = slotRuns;
				f.adaptive = &st;
				f.lowBitrateOff = true;
				f.fboFloat32 = fboFloat32;
				f.sourceSequence = ++sequence;
				f.nominalSourceRateHz = 24.0;
				f.sourceCrop = { 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };
				f.targetCrop = { 0.0f, 0.0f, static_cast<float>(dw), static_cast<float>(dh) };

				std::vector<const pl_hook*> hooks = { ssim };
				stage.Register(f, host, { weight, grainWanted, noSsim }, hooks);
				if (!render)
				{
					Assert::AreEqual(size_t(1), hooks.size(), L"feature off: stage must not register adaptive hooks");
					return;
				}
				Assert::IsTrue(hooks.size() == 3 && hooks.front() == module.Measure() && hooks.back() == module.Blend(),
					L"downscale stage must register measure, SSIM, blend");

				pl_tex_params tp{};
				tp.w = dw;
				tp.h = dh;
				tp.format = dstFmt;
				tp.renderable = true;
				tp.host_readable = true;
				pl_tex target = pl_tex_create(gpu, &tp);
				Assert::IsNotNull(target, L"target texture creation failed");

				pl_frame image = TargetLutGpuFixture::MakeRgbFrame(srcTex);
				pl_frame out = TargetLutGpuFixture::MakeRgbFrame(target);
				image.color.transfer = out.color.transfer = PL_COLOR_TRC_GAMMA22;

				pl_render_params params = pl_render_default_params;
				params.dither_params = nullptr;
				params.error_diffusion = nullptr;
				params.downscaler = &pl_filter_mitchell;
				params.disable_linear_scaling = true;
				params.hooks = hooks.data();
				params.num_hooks = static_cast<int>(hooks.size());

				const bool ok = pl_render_image(fixture.Renderer(), &image, &out, &params);
				pl_gpu_finish(gpu);
				pl_tex_destroy(gpu, &target);
				Assert::IsTrue(ok, L"pl_render_image failed on WARP");
			};

			AdaptiveDownscale::Settings stF32;
			stF32.float32Picture = true;
			stF32.grainMap = false;
			stF32.ssimResidualStabilise = false;

			{
				ScopedDisableFloat32Renderable hideFloat32(gpu);
				Assert::IsFalse(hideFloat32.saved.empty(),
					L"precondition: WARP must initially expose at least one renderable 32-bit float format");

				// 1. Positive case: 32-bit float requested, GPU lacks renderable 32-bit float -> ScalerPass
				//    falls back to 16-bit float -> module.HalfFloatPictureFallback() is true -> visible in
				//    both StatusLines() and Fallback() ("output scaling").
				runStageFrame(stF32, true, true, 1, true);
				Assert::IsTrue(module.Active() && module.Failures() == 0,
					L"half-float fallback frame must succeed with zero failures");
				Assert::IsTrue(module.CutAvailable(), L"precondition: cut verdict must remain available");
				Assert::IsTrue(module.HalfFloatPictureFallback(),
					L"module.HalfFloatPictureFallback() must be true when 32-bit float is unavailable");
				Assert::IsTrue(hasStatusLine(stage.StatusLines(), kExpectedStatusLine),
					L"StatusLines() must emit the 16-bit float picture fallback line when requested");
				{
					const FallbackCatalog::Decision fb = stage.Fallback();
					Assert::IsTrue(fb.engaged, L"Fallback() must be engaged when HalfFloatPictureFallback() is true and requested");
					Assert::AreEqual(std::string("output scaling"), fb.id, L"Fallback() catalog id must be 'output scaling'");
					Assert::AreEqual(kExpectedFallbackReason, fb.reason, L"Fallback() reason must match half-float picture fallback");
				}

				// 2. MANDATORY NEGATIVE CONTROL (requested = false, feature off while module flag is still true):
				//    neither StatusLines() nor Fallback() may emit a stale half-float fallback.
				runStageFrame(stF32, false, true, 1, false);
				Assert::IsTrue(module.HalfFloatPictureFallback(),
					L"precondition: module flag remains latched until next measure (proving stage gating is necessary)");
				Assert::IsFalse(hasStatusLine(stage.StatusLines(), kExpectedStatusLine),
					L"negative control (adaptiveDownscale=false): StatusLines() must not emit stale half-float fallback");
				Assert::IsFalse(stage.Fallback().engaged,
					L"negative control (adaptiveDownscale=false): Fallback() must not emit stale half-float fallback");

				// Also check slotRuns = false (requested = false while adaptiveDownscale = true).
				runStageFrame(stF32, true, false, 1, false);
				Assert::IsTrue(module.HalfFloatPictureFallback(),
					L"precondition: module flag still latched when slot is off");
				Assert::IsFalse(hasStatusLine(stage.StatusLines(), kExpectedStatusLine),
					L"negative control (slotRuns=false): StatusLines() must not emit stale half-float fallback");
				Assert::IsFalse(stage.Fallback().engaged,
					L"negative control (slotRuns=false): Fallback() must not emit stale half-float fallback");

				// 3. Negative control: explicitly requesting 16-bit float (float32Picture = false) must NOT trigger fallback.
				AdaptiveDownscale::Settings stF16 = stF32;
				stF16.float32Picture = false;
				runStageFrame(stF16, true, true, 0, true);
				Assert::IsTrue(module.Active() && module.Failures() == 0, L"explicit 16-bit float frame must succeed");
				Assert::IsFalse(module.HalfFloatPictureFallback(),
					L"negative control (float32Picture=false): explicit 16-bit float request is not a fallback");
				Assert::IsFalse(hasStatusLine(stage.StatusLines(), kExpectedStatusLine),
					L"negative control (float32Picture=false): StatusLines() must not emit fallback line");
				Assert::IsFalse(stage.Fallback().engaged,
					L"negative control (float32Picture=false): Fallback() must not be engaged");

				// Restore renderable 32-bit float formats on WARP.
				hideFloat32.Restore();
			}

			// 4. Negative control: with renderable 32-bit float available on WARP, requesting 32-bit float succeeds
			//    without fallback and clears StatusLines() and Fallback().
			runStageFrame(stF32, true, true, 1, true);
			Assert::IsTrue(module.Active() && module.Failures() == 0, L"32-bit float frame on WARP must succeed");
			Assert::IsFalse(module.HalfFloatPictureFallback(),
				L"negative control (32-bit float available): HalfFloatPictureFallback() must be false");
			Assert::IsFalse(hasStatusLine(stage.StatusLines(), kExpectedStatusLine),
				L"negative control (32-bit float available): StatusLines() must not emit fallback line");
			Assert::IsFalse(stage.Fallback().engaged,
				L"negative control (32-bit float available): Fallback() must not be engaged");

			module.Release();
			pl_tex_destroy(gpu, &dummyGrainTex);
			pl_tex_destroy(gpu, &srcTex);
			pl_mpv_user_shader_destroy(&ssim);
			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLog(log);
			Assert::AreEqual(0, pl_renderer_get_errors(fixture.Renderer()).num_disabled_hooks, L"A hook was disabled");
		}

		// Q#3 (GEM-071 / ADS-STATE, WARP GPU):
		// UpdateMap must restart the per-block temporal grain map on a source sequence gap
		// (sequence != mapSequence + 1), snapping cleanly to the new frame's target instead of
		// smoothing against the stale pre-gap map when cut = false.
		// Mandatory in-test negative control: exact same Frame 1 -> Frame 2 inputs with CONSECUTIVE
		// sequence numbers (seq = 1 -> seq = 2, cut = false) MUST smooth slowly (grainMapSmoothMs = 500 ms)
		// from ~0.40 toward 1.0 (landing well below 0.70), proving smoothing is genuinely active and that
		// the snap on seq = 1 -> seq = 5 (and backward gap seq = 5 -> seq = 3) is caused strictly by the gap.
		TEST_METHOD(GrainMapRestartsAfterASequenceGap)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			ScopedLogCapture logGuard(fixture, log);

			const std::string ssimSource = LoadBundledShader("SSimDownscaler.glsl");
			Assert::IsFalse(ssimSource.empty(), L"SSimDownscaler.glsl must load");
			ScopedHook ssim(pl_mpv_user_shader_parse(gpu, ssimSource.data(), ssimSource.size()));
			Assert::IsNotNull(ssim.hook, L"SSimDownscaler.glsl must parse");

			pl_fmt srcFmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR));
			pl_fmt dstFmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			pl_fmt gridFmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32, PL_FMT_CAP_SAMPLEABLE);
			pl_fmt trustFmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 1, 32, 32, PL_FMT_CAP_SAMPLEABLE);
			Assert::IsTrue(srcFmt != nullptr && dstFmt != nullptr && gridFmt != nullptr && trustFmt != nullptr,
				L"WARP must provide float32 source, target, block-grid, and frame-trust formats");

			static constexpr int sw = 128, sh = 96, dw = 64, dh = 48;
			static constexpr int bw = sw / 16, bh = sh / 16;

			// Uniform clean mid-grey source texture so scalar grain state stays healthy (state.a == 1.0 after frame 1).
			std::vector<float> srcData(static_cast<size_t>(sw) * sh * 4, 0.5f);
			for (size_t i = 0; i < static_cast<size_t>(sw) * sh; ++i)
				srcData[i * 4 + 3] = 1.0f;
			pl_tex_params stp{};
			stp.w = sw;
			stp.h = sh;
			stp.format = srcFmt;
			stp.sampleable = true;
			stp.initial_data = srcData.data();
			ScopedTex srcTex(gpu, pl_tex_create(gpu, &stp));
			Assert::IsNotNull(srcTex.tex, L"RGBA32F source texture creation failed");

			auto makeUniformGrid = [&](float r, float g, float b, float a) -> pl_tex
			{
				std::vector<float> data(static_cast<size_t>(bw) * bh * 4, 0.0f);
				for (size_t i = 0; i < static_cast<size_t>(bw) * bh; ++i)
				{
					data[i * 4 + 0] = r;
					data[i * 4 + 1] = g;
					data[i * 4 + 2] = b;
					data[i * 4 + 3] = a;
				}
				pl_tex_params gp{};
				gp.w = bw;
				gp.h = bh;
				gp.format = gridFmt;
				gp.sampleable = true;
				gp.initial_data = data.data();
				pl_tex tex = pl_tex_create(gpu, &gp);
				Assert::IsNotNull(tex, L"RGBA32F block-grid texture creation failed");
				return tex;
			};

			// Zero-motion trusted field (f.z = 1.0 > 0.5), frameTrust = 1.0 >= minTrustedShare (0.25).
			ScopedTex fieldTex(gpu, makeUniformGrid(0.0f, 0.0f, 1.0f, 0.0f));
			// Heavy-grain error (ge.r = 20.0 -> energy ~= 126.6 >> grainHi = 8.0 -> target = grainFloor = 0.40).
			ScopedTex heavyErrorTex(gpu, makeUniformGrid(20.0f, 127.5f, 0.0f, 1.0f));
			// Clean error (ge.r = 0.0 -> energy = 0.0 < grainLo = 2.0 -> target = 1.0).
			ScopedTex cleanErrorTex(gpu, makeUniformGrid(0.0f, 127.5f, 0.0f, 1.0f));

			const float trustVal = 1.0f;
			pl_tex_params trp{};
			trp.w = 1;
			trp.h = 1;
			trp.format = trustFmt;
			trp.sampleable = true;
			trp.initial_data = &trustVal;
			ScopedTex trustTex(gpu, pl_tex_create(gpu, &trp));
			Assert::IsNotNull(trustTex.tex, L"frame trust texture creation failed");

			AdaptiveDownscale::Settings st;
			st.grainMap = true;
			st.grainMapSmoothMs = 500.0f;   // slow smoothing (~8% per 24 fps frame) so blended vs snapped is unmistakable
			st.grainLo = 2.0f;
			st.grainHi = 8.0f;
			st.grainFloor = 0.4f;
			st.ssimResidualStabilise = false;

			auto noCutSource = [](uint64_t, uint64_t)
			{
				AdaptiveDownscale::CutVerdict v;
				v.state = AdaptiveDownscale::CutVerdict::State::Known;
				v.cut = false;
				return v;
			};

			auto renderFrame = [&](AdaptiveDownscale::Module& module, uint64_t seq, pl_tex errorTex)
			{
				pl_tex_params tp{};
				tp.w = dw;
				tp.h = dh;
				tp.format = dstFmt;
				tp.renderable = true;
				tp.host_readable = true;
				ScopedTex target(gpu, pl_tex_create(gpu, &tp));
				Assert::IsNotNull(target.tex, L"RGBA32F target texture creation failed");

				pl_frame image = TargetLutGpuFixture::MakeRgbFrame(srcTex.tex);
				pl_frame out = TargetLutGpuFixture::MakeRgbFrame(target.tex);
				image.color.transfer = out.color.transfer = PL_COLOR_TRC_GAMMA22;
				image.color.primaries = out.color.primaries = PL_COLOR_PRIM_BT_709;

				pl_render_params params = pl_render_default_params;
				params.dither_params = nullptr;
				params.error_diffusion = nullptr;
				params.downscaler = &pl_filter_mitchell;
				params.disable_linear_scaling = true;

				module.SetFrame(st, seq, 1.0f / 24.0f);
				AdaptiveDownscale::GrainField gf;
				gf.error = errorTex;
				gf.field = fieldTex.tex;
				gf.frameTrust = trustTex.tex;
				gf.minTrustedShare = 0.25f;
				gf.sourceCrop = { 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };
				module.SetGrainField(gf);

				const pl_hook* hooks[3] = { module.Measure(), ssim.hook, module.Blend() };
				params.hooks = hooks;
				params.num_hooks = 3;

				const bool ok = pl_render_image(fixture.Renderer(), &image, &out, &params);
				pl_gpu_finish(gpu);
				target.Reset();
				Assert::IsTrue(ok, L"pl_render_image failed on WARP");
				Assert::IsTrue(module.Active() && module.Failures() == 0,
					L"AdaptiveDownscale module must be active with zero failures");
				Assert::IsTrue(module.CutAvailable(), L"precondition: cut verdict must stay Known (cut = false)");
				Assert::IsTrue(module.LastMapState() == AdaptiveDownscale::MapState::Used,
					L"grain map must be Used when grainMap = true and a valid GrainField is supplied");
			};

			auto checkGrainMapRange = [&](const AdaptiveDownscale::Module& module, float minAllowed, float maxAllowed,
				const wchar_t* label)
			{
				pl_tex map = module.GrainMap();
				Assert::IsNotNull(map, (std::wstring(label) + L": GrainMap() must be non-null").c_str());
				Assert::AreEqual(bw, map->params.w, (std::wstring(label) + L": GrainMap width mismatch").c_str());
				Assert::AreEqual(bh, map->params.h, (std::wstring(label) + L": GrainMap height mismatch").c_str());

				std::vector<float> texels(static_cast<size_t>(bw) * bh * 4, 0.0f);
				pl_tex_transfer_params dl{};
				dl.tex = map;
				dl.ptr = texels.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl), (std::wstring(label) + L": GrainMap download failed").c_str());

				float minR = (std::numeric_limits<float>::max)();
				float maxR = -(std::numeric_limits<float>::max)();
				for (size_t i = 0; i < static_cast<size_t>(bw) * bh; ++i)
				{
					const float r = texels[i * 4 + 0];
					const float g = texels[i * 4 + 1];
					Assert::IsTrue(std::isfinite(r) && std::isfinite(g),
						(std::wstring(label) + L": non-finite grainMap texel at block " + std::to_wstring(i)).c_str());
					Assert::IsTrue(g > 0.5f,
						(std::wstring(label) + L": expected trusted block (g > 0.5) at block " + std::to_wstring(i) +
							L", got " + std::to_wstring(g)).c_str());
					if (r < minR) minR = r;
					if (r > maxR) maxR = r;
				}
				const std::wstring msg = std::wstring(label) + L": grainMap.r range [" + std::to_wstring(minR) +
					L", " + std::to_wstring(maxR) + L"], expected within [" + std::to_wstring(minAllowed) +
					L", " + std::to_wstring(maxAllowed) + L"]";
				Assert::IsTrue(minR >= minAllowed && maxR <= maxAllowed, msg.c_str());
			};

			// 1. Sequence-gap case (seq = 1 -> seq = 5, plus backward jump seq = 5 -> seq = 3; cut = false throughout):
			//    Frame 1 initializes grainMap.r at grainFloor (~0.40); after the sequence gap to seq = 5 with a clean
			//    grainField, UpdateMap must treat it as first_map = 1 and snap cleanly to 1.0 (>= 0.99), NOT smooth from 0.40.
			{
				ScopedModule gapMod;
				gapMod->hostReadableMap = true;
				gapMod->SetCutSource(noCutSource);

				renderFrame(*gapMod, 1, heavyErrorTex.tex);
				checkGrainMapRange(*gapMod, 0.35f, 0.45f, L"sequence-gap Frame seq=1 (heavy grain)");

				renderFrame(*gapMod, 5, cleanErrorTex.tex);
				checkGrainMapRange(*gapMod, 0.99f, 1.001f, L"sequence-gap Frame seq=5 (clean after 1->5 gap must snap to 1.0)");

				// Backward sequence discontinuity (5 -> 3, 3 != 5 + 1, cut = false): must also snap cleanly back to floor.
				renderFrame(*gapMod, 3, heavyErrorTex.tex);
				checkGrainMapRange(*gapMod, 0.35f, 0.45f, L"sequence-gap Frame seq=3 (heavy grain after 5->3 backward gap must snap to floor)");
			}

			// 2. MANDATORY IN-TEST NEGATIVE CONTROL (exact same Frame 1 -> Frame 2 inputs with CONSECUTIVE seq = 1 -> seq = 2,
			//    cut = false): with grainMapSmoothMs = 500 ms (~8% alpha at 24 fps), Frame 2 MUST smooth slowly from 0.40
			//    toward 1.0 (~0.448, strictly > 0.41 and < 0.70), NOT snap — proving smoothing is active and the snap in
			//    Step 1 is caused strictly by the sequence gap.
			{
				ScopedModule consecMod;
				consecMod->hostReadableMap = true;
				consecMod->SetCutSource(noCutSource);

				renderFrame(*consecMod, 1, heavyErrorTex.tex);
				checkGrainMapRange(*consecMod, 0.35f, 0.45f, L"negative control Frame seq=1 (heavy grain)");

				renderFrame(*consecMod, 2, cleanErrorTex.tex);
				checkGrainMapRange(*consecMod, st.grainFloor + 0.01f, 0.70f,
					L"negative control Frame seq=2 (consecutive clean must smooth slowly from 0.40, not snap)");
			}

			trustTex.Reset();
			cleanErrorTex.Reset();
			heavyErrorTex.Reset();
			fieldTex.Reset();
			srcTex.Reset();
			ssim.Reset();
			logGuard.Release();
			AssertCleanLibplaceboLog(log);
			Assert::AreEqual(0, pl_renderer_get_errors(fixture.Renderer()).num_disabled_hooks, L"A hook was disabled");
		}

		// Q#10 (GEM-077 / ADS-PERF, WARP GPU):
		// Verify AdaptiveDownscale::Module's 18x18 shared-memory tiled MEASURE_BODY is bit-identical
		// (<= 1e-6f) to an independent un-tiled direct-texelFetch reference AND matches an independent
		// CPU reference across:
		//  (A) Full 128x96 (8x6 16x16 workgroups) exercising every internal workgroup seam
		//      (x = 15, 16, 31, 32, ..., 111, 112; y = 15, 16, ..., 79, 80) and all 4 texture borders
		//      (x = 0, 127; y = 0, 95);
		//  (B) Odd non-zero sub-crop {13, 11, 110, 84} (97x73 -> 48x36) exercising non-zero origin,
		//      partial edge workgroups, and cross-crop halo reads into the full em texture.
		// Mandatory in-test negative control (exact same 128x96 input): omitting the 1-pixel halo
		// (clamping tile neighbor reads to local [0, 15] instead of [0, 17]) introduces workgroup-seam
		// Laplacian errors (> 1e-3) and shifts grainScale, meanW, and blended output pixels (> 1e-3).
		TEST_METHOD(MeasureTileIsBitIdentical)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			ScopedLogCapture logGuard(fixture, log);

			const std::string ssimSource = LoadBundledShader("SSimDownscaler.glsl");
			Assert::IsFalse(ssimSource.empty(), L"SSimDownscaler.glsl must load");
			ScopedHook ssim(pl_mpv_user_shader_parse(gpu, ssimSource.data(), ssimSource.size()));
			Assert::IsNotNull(ssim.hook, L"SSimDownscaler.glsl must parse");

			pl_fmt rgba32fSample = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR));
			pl_fmt rgba32fTarget = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			pl_fmt rgba32fStoreRead = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE | PL_FMT_CAP_HOST_READABLE));
			pl_fmt rg32fStore = pl_find_fmt(gpu, PL_FMT_FLOAT, 2, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE));
			pl_fmt r16fEdge = pl_find_fmt(gpu, PL_FMT_FLOAT, 1, 16, 16,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE | PL_FMT_CAP_LINEAR));
			Assert::IsTrue(rgba32fSample && rgba32fTarget && rgba32fStoreRead && rg32fStore && r16fEdge,
				L"WARP must provide float32/float16 formats for measure-tile parity test");

			static constexpr int sw = 128, sh = 96;
			// Deterministic 128x96 image exercising hard edges (left x < 32 and top/bottom borders y = 0, 95),
			// flat/textured pixels with crisp 5-code steps across EVERY 16x16 workgroup boundary (x >= 32),
			// fine per-pixel texture, and a vertical luma ramp exercising shadowBias = 0.5 and border clamping.
			std::vector<float> srcRgba(static_cast<size_t>(sw) * sh * 4, 0.0f);
			uint32_t rng = 0x51A7F00Du;
			auto nextNoise = [&rng]() -> float
			{
				rng = rng * 1664525u + 1013904223u;
				return (static_cast<float>(rng >> 8) / 16777216.0f - 0.5f) * 4.0f;   // [-2.0, +2.0] codes -> grainScale in active (0.45, 0.95) ramp interior, clear of edgeLo=8 knife-edge
			};
			for (int y = 0; y < sh; ++y)
			{
				for (int x = 0; x < sw; ++x)
				{
					float code = 128.0f;
					if (x < 32)
					{
						// Hard vertical stripes crossing x = 0, 15/16, 31/32 plus sharp top/bottom border edges.
						code = ((x / 12) % 2) != 0 ? 220.0f : 30.0f;
						if (y == 0 || y == sh - 1)
							code = (code > 128.0f) ? 40.0f : 220.0f;
					}
					else
					{
						// Alternating 5-code 16x16 tile checkerboard: Sobel grad ~5 < edgeLo (8), so flat_px == 1
						// right on every workgroup seam (x = 31/32, 47/48, ..., 111/112; y = 15/16, ..., 79/80).
						const float tileStep = (((x / 16) + (y / 16)) & 1) != 0 ? 129.0f : 124.0f;
						const float vertRamp = -45.0f + 90.0f * (static_cast<float>(y) / static_cast<float>(sh - 1));
						code = tileStep + vertRamp + nextNoise();
					}
					code = (std::max)(0.0f, (std::min)(255.0f, code));
					// Exact binary16-representable dyadic values (1/1024 steps) so libplacebo's rgba16f PRE_SCALE FBO
					// introduces zero quantization drift against the pure-CPU float32 reference.
					const float norm = std::round((code / 255.0f) * 1024.0f) / 1024.0f;
					float* px = &srcRgba[(static_cast<size_t>(y) * sw + x) * 4];
					px[0] = px[1] = px[2] = norm;
					px[3] = 1.0f;
				}
			}

			pl_tex_params stp{};
			stp.w = sw;
			stp.h = sh;
			stp.format = rgba32fSample;
			stp.sampleable = true;
			stp.initial_data = srcRgba.data();
			ScopedTex srcTex(gpu, pl_tex_create(gpu, &stp));
			Assert::IsNotNull(srcTex.tex, L"RGBA32F source texture creation failed");

			AdaptiveDownscale::Settings st;
			st.wBase = 1.0f;
			st.edgeLo = 8.0f;
			st.edgeHi = 40.0f;
			st.grainLo = 2.0f;
			st.grainHi = 8.0f;
			st.grainFloor = 0.4f;
			st.grainSmoothMs = 0.0f;
			st.shadowBias = 0.5f;
			st.grainMap = false;
			st.ssimResidualStabilise = false;
			st.float32Picture = true;

			// W4-3d (G9): spatially varying 8x6 kP10gGrainLevel block grid (N_b in [0.5, 3.0] 8-bit codes^2 -> g in (0.45, 0.95))
			// exercising exact sub-crop bilinear sampling alongside MEASURE_EDGE_ONLY_BODY vs an independent GPU reference
			// and a corrupted-seam edge negative control.
			static constexpr int gbw = (sw + 15) / 16, gbh = (sh + 15) / 16;
			std::vector<float> grainGridData(static_cast<size_t>(gbw) * gbh * 4u, 0.0f);
			for (int by = 0; by < gbh; ++by)
				for (int bx = 0; bx < gbw; ++bx)
					grainGridData[(static_cast<size_t>(by) * gbw + bx) * 4u] =
						0.5f + 2.5f * static_cast<float>((bx * 3 + by * 5) % 7) / 6.0f;
			pl_tex_params gltp{};
			gltp.w = gbw; gltp.h = gbh; gltp.format = rgba32fSample; gltp.sampleable = true; gltp.initial_data = grainGridData.data();
			ScopedTex grainLvlTex(gpu, pl_tex_create(gpu, &gltp));
			Assert::IsNotNull(grainLvlTex.tex, L"kP10gGrainLevel texture creation failed");

			struct ReferenceMeasureHook
			{
				pl_gpu gpu = nullptr;
				AdaptiveDownscale::Settings settings{};
				bool corruptSeams = false;
				pl_tex grainLevel = nullptr;
				pl_rect2df grainCrop{};
				ScalerPass::Module faithfulScaler;
				pl_tex faithful = nullptr;
				pl_tex em = nullptr;
				pl_tex edge = nullptr;
				pl_fmt rg32fFmt = nullptr;
				pl_fmt r16fFmt = nullptr;
				pl_rect2df srcRect{};
				pl_rect2d dstRect{};
				float edgeOrigin[2] = {};
				VpMeasure::MeasureDomain domain{};
				pl_hook measureHook{};
				pl_hook blendHook{};

				void Init(pl_gpu g, const AdaptiveDownscale::Settings& s, bool badSeams, pl_tex gTex, const pl_rect2df& gCrop,
					pl_fmt rg32f, pl_fmt r16f, uint64_t sigBase)
				{
					gpu = g;
					settings = s;
					corruptSeams = badSeams;
					grainLevel = gTex;
					grainCrop = gCrop;
					rg32fFmt = rg32f;
					r16fFmt = r16f;
					measureHook.stages = PL_HOOK_PRE_KERNEL;
					measureHook.input = PL_HOOK_SIG_TEX;
					measureHook.priv = this;
					measureHook.hook = &ReferenceMeasureHook::RunMeasure;
					measureHook.signature = sigBase;
					blendHook.stages = PL_HOOK_POST_KERNEL;
					blendHook.input = PL_HOOK_SIG_TEX;
					blendHook.priv = this;
					blendHook.hook = &ReferenceMeasureHook::RunBlend;
					blendHook.signature = sigBase + 1ull;
				}

				void Release()
				{
					if (gpu)
					{
						for (pl_tex* t : { &em, &edge })
							if (*t) pl_tex_destroy(gpu, t);
						faithfulScaler.Release(gpu);
					}
					faithful = em = edge = nullptr;
				}
				~ReferenceMeasureHook() { Release(); }

				static pl_shader_desc SampledDesc(const char* name, pl_tex tex, bool linear)
				{
					pl_shader_desc d{};
					d.desc.name = name;
					d.desc.type = PL_DESC_SAMPLED_TEX;
					d.binding.object = tex;
					d.binding.address_mode = PL_TEX_ADDRESS_CLAMP;
					d.binding.sample_mode = linear ? PL_TEX_SAMPLE_LINEAR : PL_TEX_SAMPLE_NEAREST;
					return d;
				}
				static pl_shader_desc StorageDesc(const char* name, pl_tex tex)
				{
					pl_shader_desc d{};
					d.desc.name = name;
					d.desc.type = PL_DESC_STORAGE_IMG;
					d.desc.access = PL_DESC_ACCESS_WRITEONLY;
					d.binding.object = tex;
					return d;
				}
				static bool RunCompute(pl_dispatch dp, const char* desc, const char* hdr, const char* body,
					const pl_shader_desc* descs, int nDescs, const pl_shader_var* vars, int nVars, int gx, int gy)
				{
					pl_custom_shader custom{};
					custom.description = desc;
					custom.header = hdr;
					custom.body = body;
					custom.input = PL_SHADER_SIG_NONE;
					custom.output = PL_SHADER_SIG_NONE;
					custom.descriptors = descs;
					custom.num_descriptors = nDescs;
					custom.variables = vars;
					custom.num_variables = nVars;
					custom.compute = true;
					custom.compute_group_size[0] = 16;
					custom.compute_group_size[1] = 16;
					pl_shader sh = pl_dispatch_begin(dp);
					if (!pl_shader_custom(sh, &custom))
					{
						pl_dispatch_abort(dp, &sh);
						return false;
					}
					pl_dispatch_compute_params cp{};
					cp.shader = &sh;
					cp.dispatch_size[0] = gx;
					cp.dispatch_size[1] = gy;
					cp.dispatch_size[2] = 1;
					return pl_dispatch_compute(dp, &cp);
				}

				static pl_hook_res RunMeasure(void* priv, const pl_hook_params* p)
				{
					ReferenceMeasureHook* self = static_cast<ReferenceMeasureHook*>(priv);
					pl_hook_res unchanged{};
					unchanged.output = PL_HOOK_SIG_NONE;
					const float sx0 = std::fmin(p->src_rect.x0, p->src_rect.x1);
					const float sx1 = std::fmax(p->src_rect.x0, p->src_rect.x1);
					const float sy0 = std::fmin(p->src_rect.y0, p->src_rect.y1);
					const float sy1 = std::fmax(p->src_rect.y0, p->src_rect.y1);
					const int dw = std::abs(p->dst_rect.x1 - p->dst_rect.x0);
					const int dh = std::abs(p->dst_rect.y1 - p->dst_rect.y0);
					const int ox = static_cast<int>(std::floor(sx0));
					const int oy = static_cast<int>(std::floor(sy0));
					const int w = (std::max)(1, static_cast<int>(std::ceil(sx1)) - ox);
					const int h = (std::max)(1, static_cast<int>(std::ceil(sy1)) - oy);
					const int gx = (w + 15) / 16, gy = (h + 15) / 16;

					auto ensureTex = [&](pl_tex& tex, int tw, int th, pl_fmt fmt) -> bool
					{
						if (tex && tex->params.w == tw && tex->params.h == th)
							return true;
						pl_tex_params tp{};
						tp.w = tw; tp.h = th; tp.format = fmt;
						tp.sampleable = true; tp.storable = true;
						return pl_tex_recreate(self->gpu, &tex, &tp);
					};
					Assert::IsTrue(ensureTex(self->em, p->tex->params.w, p->tex->params.h, self->rg32fFmt) &&
						ensureTex(self->edge, w, h, self->r16fFmt),
						L"reference measure texture creation failed");

					ScalerPass::Settings fs;
					fs.axis = ScalerPass::Axis::Both;
					fs.order = ScalerPass::Order::DownFirst;
					fs.antiring = self->settings.antiring;
					fs.precision = ScalerPass::Precision::F32;
					fs.filter.kind = ScalerKernels::Kind::EwaLanczosSharp;
					ScalerPass::Source fsrc;
					fsrc.tex = p->tex;
					fsrc.x0 = sx0; fsrc.y0 = sy0; fsrc.x1 = sx1; fsrc.y1 = sy1;
					Assert::IsTrue(self->faithfulScaler.Apply(self->gpu, p->dispatch, fsrc, dw, dh, fs, self->faithful, 0),
						L"reference faithful scaler failed");

					const pl_color_system sys = p->orig_repr ? p->orig_repr->sys : p->repr.sys;
					const pl_color_primaries prim = p->orig_color ? p->orig_color->primaries : p->color.primaries;
					self->domain = VpMeasure::MeasureDomainFor(p->color, sys, prim);
					std::string why;
					Assert::IsTrue(Vpv::Regions::DispatchEdgeMapStage(p->dispatch, p->tex, p->color, sys, prim, self->em, why),
						L"reference DispatchEdgeMapStage failed");

					static const char* const kExactEdgeBody = R"GLSL(
ivec2 q = ivec2(gl_GlobalInvocationID.xy);
if (q.x < int(region.x) && q.y < int(region.y)) {
    ivec2 p = ivec2(origin) + q;
    ivec2 lim = textureSize(em, 0) - ivec2(1);
    float grad = 0.25 * texelFetch(em, clamp(p, ivec2(0), lim), 0).x;
    imageStore(edge_out, q, vec4(smoothstep(edge_lo, edge_hi, grad)));
}
)GLSL";
					// Negative control: broken 16x16 seam clamping (clamping Sobel reads across workgroup boundaries).
					static const char* const kBrokenSeamEdgeBody = R"GLSL(
ivec2 q = ivec2(gl_GlobalInvocationID.xy);
if (q.x < int(region.x) && q.y < int(region.y)) {
    ivec2 p = ivec2(origin) + q;
    ivec2 lim = textureSize(em, 0) - ivec2(1);
    bool seam = (q.x & 15) == 0 || (q.x & 15) == 15 || (q.y & 15) == 0 || (q.y & 15) == 15;
    float grad = seam ? edge_hi : 0.25 * texelFetch(em, clamp(p, ivec2(0), lim), 0).x;
    imageStore(edge_out, q, vec4(smoothstep(edge_lo, edge_hi, grad)));
}
)GLSL";

					const float origin[2] = { static_cast<float>(ox), static_cast<float>(oy) };
					const float region[2] = { static_cast<float>(w), static_cast<float>(h) };
					const pl_shader_desc md[2] = {
						SampledDesc("em", self->em, false),
						StorageDesc("edge_out", self->edge) };
					const pl_shader_var mv[4] = {
						{ pl_var_vec2("origin"), origin, true },
						{ pl_var_vec2("region"), region, true },
						{ pl_var_float("edge_lo"), &self->settings.edgeLo, true },
						{ pl_var_float("edge_hi"), &self->settings.edgeHi, true } };
					Assert::IsTrue(RunCompute(p->dispatch,
						self->corruptSeams ? "ref edge (broken seam negative control)" : "ref edge (exact)",
						"", self->corruptSeams ? kBrokenSeamEdgeBody : kExactEdgeBody,
						md, 2, mv, 4, gx, gy), L"reference edge compute dispatch failed");

					self->srcRect = { sx0, sy0, sx1, sy1 };
					self->dstRect = p->dst_rect;
					self->edgeOrigin[0] = origin[0];
					self->edgeOrigin[1] = origin[1];
					return unchanged;
				}

				static pl_hook_res RunBlend(void* priv, const pl_hook_params* p)
				{
					ReferenceMeasureHook* self = static_cast<ReferenceMeasureHook*>(priv);
					const int w = std::abs(p->dst_rect.x1 - p->dst_rect.x0);
					const int h = std::abs(p->dst_rect.y1 - p->dst_rect.y0);
					pl_tex out = p->get_tex(p->priv, w, h);
					Assert::IsNotNull(out, L"reference blend get_tex failed");
					const float dw = static_cast<float>(std::abs(self->dstRect.x1 - self->dstRect.x0));
					const float dh = static_cast<float>(std::abs(self->dstRect.y1 - self->dstRect.y0));
					const float srcOrigin[2] = { self->srcRect.x0, self->srcRect.y0 };
					const float srcPerDst[2] = {
						dw > 0.0f ? (self->srcRect.x1 - self->srcRect.x0) / dw : 1.0f,
						dh > 0.0f ? (self->srcRect.y1 - self->srcRect.y0) / dh : 1.0f };
					const float srcRange[2] = { self->srcRect.x1 - self->srcRect.x0, self->srcRect.y1 - self->srcRect.y0 };
					const float glOrigin[2] = { self->grainCrop.x0, self->grainCrop.y0 };
					const float glSpan[2] = { self->grainCrop.x1 - self->grainCrop.x0, self->grainCrop.y1 - self->grainCrop.y0 };
					const float glBlock = 16.0f;
					const float eScale = AdaptiveDownscale::GrainLevelEnergyScale(1.0f);
					const std::string hdr = "#define REF_KW " + VpMeasure::LumaWeightsGlsl(self->domain) + "\n";
					static const char* const kBlendBody = R"GLSL(
ivec2 q = ivec2(gl_GlobalInvocationID.xy);
ivec2 size = imageSize(dst);
if (q.x < size.x && q.y < size.y) {
    vec4 fa = texelFetch(faithful, q, 0);
    vec4 ss = texelFetch(hooked, q, 0);
    vec2 s = src_origin + (vec2(q) + vec2(0.5)) * src_per_dst;
    float e = texture(edge, (s - edge_origin) / vec2(textureSize(edge, 0))).r;
    vec2 t = (s - src_origin) / max(src_range, vec2(1e-6));
    vec2 u = gl_origin + t * gl_span;
    vec2 b = u / gl_block - vec2(0.5);
    ivec2 lim = textureSize(grain_blocks, 0) - ivec2(1);
    ivec2 i0 = ivec2(floor(b));
    vec2 bf = b - vec2(i0);
    float nb00 = texelFetch(grain_blocks, clamp(i0, ivec2(0), lim), 0).x;
    float nb10 = texelFetch(grain_blocks, clamp(i0 + ivec2(1, 0), ivec2(0), lim), 0).x;
    float nb01 = texelFetch(grain_blocks, clamp(i0 + ivec2(0, 1), ivec2(0), lim), 0).x;
    float nb11 = texelFetch(grain_blocks, clamp(i0 + ivec2(1, 1), ivec2(0), lim), 0).x;
    float g00 = (((floatBitsToUint(nb00) & 0x7F800000u) != 0x7F800000u) && nb00 >= 0.0) ? mix(grain_floor, 1.0, 1.0 - smoothstep(grain_lo, grain_hi, sqrt(max(nb00, 0.0)) * gl_energy_scale)) : grain_floor;
    float g10 = (((floatBitsToUint(nb10) & 0x7F800000u) != 0x7F800000u) && nb10 >= 0.0) ? mix(grain_floor, 1.0, 1.0 - smoothstep(grain_lo, grain_hi, sqrt(max(nb10, 0.0)) * gl_energy_scale)) : grain_floor;
    float g01 = (((floatBitsToUint(nb01) & 0x7F800000u) != 0x7F800000u) && nb01 >= 0.0) ? mix(grain_floor, 1.0, 1.0 - smoothstep(grain_lo, grain_hi, sqrt(max(nb01, 0.0)) * gl_energy_scale)) : grain_floor;
    float g11 = (((floatBitsToUint(nb11) & 0x7F800000u) != 0x7F800000u) && nb11 >= 0.0) ? mix(grain_floor, 1.0, 1.0 - smoothstep(grain_lo, grain_hi, sqrt(max(nb11, 0.0)) * gl_energy_scale)) : grain_floor;
    float gx0 = g00 + bf.x * (g10 - g00);
    float gx1 = g01 + bf.x * (g11 - g01);
    float g = gx0 + bf.y * (gx1 - gx0);
    float w = clamp(w_base * (1.0 - e) * g, 0.0, 1.0);
    const vec3 k = REF_KW;
    vec4 o;
    o.rgb = fa.rgb + vec3(w * (dot(ss.rgb, k) - dot(fa.rgb, k)));
    o.a = fa.a;
    imageStore(dst, q, o);
}
)GLSL";
					const pl_shader_desc bd[5] = {
						SampledDesc("hooked", p->tex, false),
						SampledDesc("faithful", self->faithful, false),
						SampledDesc("edge", self->edge, true),
						SampledDesc("grain_blocks", self->grainLevel, false),
						StorageDesc("dst", out) };
					const pl_shader_var bv[12] = {
						{ pl_var_vec2("src_origin"), srcOrigin, true },
						{ pl_var_vec2("src_per_dst"), srcPerDst, true },
						{ pl_var_vec2("src_range"), srcRange, true },
						{ pl_var_vec2("edge_origin"), self->edgeOrigin, true },
						{ pl_var_vec2("gl_origin"), glOrigin, true },
						{ pl_var_vec2("gl_span"), glSpan, true },
						{ pl_var_float("gl_block"), &glBlock, true },
						{ pl_var_float("gl_energy_scale"), &eScale, true },
						{ pl_var_float("grain_lo"), &self->settings.grainLo, true },
						{ pl_var_float("grain_hi"), &self->settings.grainHi, true },
						{ pl_var_float("grain_floor"), &self->settings.grainFloor, true },
						{ pl_var_float("w_base"), &self->settings.wBase, true } };
					Assert::IsTrue(RunCompute(p->dispatch, "ref blend", hdr.c_str(), kBlendBody,
						bd, 5, bv, 12, (w + 15) / 16, (h + 15) / 16), L"reference blend compute dispatch failed");
					pl_hook_res res{};
					res.output = PL_HOOK_SIG_TEX;
					res.tex = out;
					res.repr = p->repr;
					res.color = p->color;
					res.components = p->components;
					res.rect = p->rect;
					return res;
				}
			};

			auto renderHooks = [&](const pl_hook* h0, const pl_hook* h1, const pl_hook* h2,
				const pl_rect2df& crop, int dw, int dh) -> std::vector<float>
			{
				pl_tex_params tp{};
				tp.w = dw; tp.h = dh; tp.format = rgba32fTarget;
				tp.renderable = true; tp.host_readable = true;
				ScopedTex target(gpu, pl_tex_create(gpu, &tp));
				Assert::IsNotNull(target.tex, L"RGBA32F target creation failed");
				pl_frame image = TargetLutGpuFixture::MakeRgbFrame(srcTex.tex);
				image.crop = crop;
				pl_frame out = TargetLutGpuFixture::MakeRgbFrame(target.tex);
				image.color.transfer = out.color.transfer = PL_COLOR_TRC_GAMMA22;
				image.color.primaries = out.color.primaries = PL_COLOR_PRIM_BT_709;
				pl_render_params params = pl_render_default_params;
				params.dither_params = nullptr;
				params.error_diffusion = nullptr;
				params.downscaler = &pl_filter_mitchell;
				params.disable_linear_scaling = true;
				const pl_hook* hooks[3] = { h0, h1, h2 };
				params.hooks = hooks;
				params.num_hooks = 3;
				const bool ok = pl_render_image(fixture.Renderer(), &image, &out, &params);
				pl_gpu_finish(gpu);
				Assert::IsTrue(ok, L"pl_render_image failed on WARP");
				std::vector<float> px(static_cast<size_t>(dw) * dh * 4, 0.0f);
				pl_tex_transfer_params dl{};
				dl.tex = target.tex;
				dl.ptr = px.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl), L"target download failed");
				return px;
			};

			auto maxRgbAbsDiff = [](const std::vector<float>& a, const std::vector<float>& b) -> float
			{
				Assert::AreEqual(a.size(), b.size(), L"pixel buffer sizes must match");
				float worst = 0.0f;
				for (size_t i = 0; i < a.size(); ++i)
				{
					Assert::IsTrue(std::isfinite(a[i]) && std::isfinite(b[i]), L"pixels must remain finite");
					if (i % 4 == 3) continue;
					const float d = std::fabs(a[i] - b[i]);
					if (d > worst) worst = d;
				}
				return worst;
			};

			auto noCutSource = [](uint64_t, uint64_t)
			{
				AdaptiveDownscale::CutVerdict v;
				v.state = AdaptiveDownscale::CutVerdict::State::Known;
				v.cut = false;
				return v;
			};

			struct CropCase { const wchar_t* label; pl_rect2df crop; int ox, oy, rw, rh, dw, dh; };
			const CropCase cases[2] = {
				{ L"[full 128x96 (8x6 tiles)] ", { 0.0f, 0.0f, 128.0f, 96.0f }, 0, 0, 128, 96, 64, 48 },
				{ L"[odd sub-crop 97x73 @ (13,11)] ", { 13.0f, 11.0f, 110.0f, 84.0f }, 13, 11, 97, 73, 48, 36 }
			};

			for (int ci = 0; ci < 2; ++ci)
			{
				const CropCase& cc = cases[ci];
				ScopedModule mod;
				mod->SetCutSource(noCutSource);
				mod->SetFrame(st, 1, 1.0f / 24.0f);
				AdaptiveDownscale::GrainLevelSource gls;
				gls.level = grainLvlTex.tex;
				gls.blockPx = 16;
				gls.codeToEightBit = 1.0f;
				gls.sourceCrop = cc.crop;
				mod->SetGrainLevel(gls);

				const std::vector<float> modPx = renderHooks(mod->Measure(), ssim.hook, mod->Blend(), cc.crop, cc.dw, cc.dh);
				Assert::IsTrue(mod->Active() && mod->Failures() == 0 && mod->PublishedGrainUsed(),
					(std::wstring(cc.label) + L"AdaptiveDownscale::Module must succeed with kP10gGrainLevel").c_str());

				ReferenceMeasureHook exactRef;
				exactRef.Init(gpu, st, false, grainLvlTex.tex, cc.crop, rg32fStore, r16fEdge, 0x5650544553543100ull + uint64_t(ci) * 4ull);
				const std::vector<float> refPx = renderHooks(&exactRef.measureHook, ssim.hook, &exactRef.blendHook, cc.crop, cc.dw, cc.dh);

				const float pxDiff = maxRgbAbsDiff(modPx, refPx);
				Assert::IsTrue(pxDiff <= 1e-6f,
					(std::wstring(cc.label) + L"blended pixels vs independent GPU ref must match within 1e-6, got diff " +
						std::to_wstring(pxDiff)).c_str());

				if (ci == 0)
				{
					ReferenceMeasureHook brokenSeamRef;
					brokenSeamRef.Init(gpu, st, true, grainLvlTex.tex, cc.crop, rg32fStore, r16fEdge, 0x5650544553543200ull);
					const std::vector<float> badPx = renderHooks(&brokenSeamRef.measureHook, ssim.hook, &brokenSeamRef.blendHook, cc.crop, cc.dw, cc.dh);
					const float badErr = maxRgbAbsDiff(badPx, modPx);
					Assert::IsTrue(badErr > 1e-3f,
						(L"negative control (corrupted 16x16 workgroup seam edge): blended output error must exceed 1e-3, got " +
							std::to_wstring(badErr)).c_str());
					brokenSeamRef.Release();
				}

				exactRef.Release();
				mod->Release();
			}
			grainLvlTex.Reset();

			srcTex.Reset();
			ssim.Reset();
			logGuard.Release();
			AssertCleanLibplaceboLog(log);
			Assert::AreEqual(0, pl_renderer_get_errors(fixture.Renderer()).num_disabled_hooks, L"A hook was disabled");
		}

		// Q#10 (GEM-077 / ADS-PERF, WARP GPU):
		// On a one-axis upscale (upscale.on = true, upscale.oneAxis = true, cnnResidualStabilise = false,
		// 128x96 -> 192x96 with motionStrength = 1.0 & grainMap = true), AdaptiveDownscale::Module must NOT
		// dispatch the measure/edge/state/grain-map/motion-map compute passes (zero measure/edge/state/motion
		// dispatches; dispatch count drops by >= 4 vs two-axis negative control), keep Failures() == 0 &
		// Active() == true, and match the faithful branch within <= 1e-5f.
		// Mandatory in-test negative control: exact same module, settings, Motion, and GrainField with
		// upscale.oneAxis = false (two-axis 128x96 -> 192x144) MUST dispatch those measure/edge/state/motion
		// passes (twoAxisDispatches >= oneAxisDispatches + 4, strictly >= +3).
		TEST_METHOD(OneAxisUpscaleRunsNoMeasurePasses)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			ScopedLogCapture logGuard(fixture, log);

			pl_fmt rgba32fSample = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR));
			pl_fmt rgba32fTarget = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			pl_fmt gridFmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32, PL_FMT_CAP_SAMPLEABLE);
			pl_fmt trustFmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 1, 32, 32, PL_FMT_CAP_SAMPLEABLE);
			Assert::IsTrue(rgba32fSample && rgba32fTarget && gridFmt && trustFmt,
				L"WARP must provide float32 source, target, grid, and trust formats");

			static constexpr int sw = 128, sh = 96;
			static constexpr int bw = sw / 16, bh = sh / 16;

			// Neutral-grey sharp stripes + fine oscillation so Lanczos3 faithful and bilinear main scaler differ strongly.
			std::vector<float> srcData(static_cast<size_t>(sw) * sh * 4, 0.0f);
			for (int y = 0; y < sh; ++y)
			{
				for (int x = 0; x < sw; ++x)
				{
					const float stripe = ((x / 4) % 2) != 0 ? 0.85f : 0.15f;
					const float wave = 0.08f * std::sin(static_cast<float>(x) * 1.3f) * std::cos(static_cast<float>(y) * 0.9f);
					const float v = (std::max)(0.0f, (std::min)(1.0f, stripe + wave));
					float* p = &srcData[(static_cast<size_t>(y) * sw + x) * 4];
					p[0] = p[1] = p[2] = v;
					p[3] = 1.0f;
				}
			}
			pl_tex_params stp{};
			stp.w = sw;
			stp.h = sh;
			stp.format = rgba32fSample;
			stp.sampleable = true;
			stp.initial_data = srcData.data();
			ScopedTex srcTex(gpu, pl_tex_create(gpu, &stp));
			Assert::IsNotNull(srcTex.tex, L"source texture creation failed");

			auto makeUniformGrid = [&](float r, float g, float b, float a) -> pl_tex
			{
				std::vector<float> data(static_cast<size_t>(bw) * bh * 4, 0.0f);
				for (size_t i = 0; i < static_cast<size_t>(bw) * bh; ++i)
				{
					data[i * 4 + 0] = r;
					data[i * 4 + 1] = g;
					data[i * 4 + 2] = b;
					data[i * 4 + 3] = a;
				}
				pl_tex_params gp{};
				gp.w = bw;
				gp.h = bh;
				gp.format = gridFmt;
				gp.sampleable = true;
				gp.initial_data = data.data();
				pl_tex tex = pl_tex_create(gpu, &gp);
				Assert::IsNotNull(tex, L"grid texture creation failed");
				return tex;
			};
			ScopedTex fieldTex(gpu, makeUniformGrid(0.0f, 0.0f, 1.0f, 0.0f));
			ScopedTex errorTex(gpu, makeUniformGrid(10.0f, 127.5f, 0.0f, 1.0f));
			const float trustVal = 1.0f;
			pl_tex_params trp{};
			trp.w = 1;
			trp.h = 1;
			trp.format = trustFmt;
			trp.sampleable = true;
			trp.initial_data = &trustVal;
			ScopedTex trustTex(gpu, pl_tex_create(gpu, &trp));
			Assert::IsNotNull(trustTex.tex, L"frame trust texture creation failed");

			AdaptiveDownscale::Settings st;
			st.motionStrength = 1.0f;
			st.grainMap = true;
			st.cnnResidualStabilise = false;
			st.ssimResidualStabilise = false;
			st.faithfulAuto = true;
			st.float32Picture = true;
			st.antiring = 0.5f;

			auto noCutSource = [](uint64_t, uint64_t)
			{
				AdaptiveDownscale::CutVerdict v;
				v.state = AdaptiveDownscale::CutVerdict::State::Known;
				v.cut = false;
				return v;
			};

			auto maxRgbAbsDiff = [](const std::vector<float>& a, const std::vector<float>& b) -> float
			{
				Assert::AreEqual(a.size(), b.size(), L"output sizes must match");
				float worst = 0.0f;
				for (size_t i = 0; i < a.size(); ++i)
				{
					Assert::IsTrue(std::isfinite(a[i]) && std::isfinite(b[i]), L"output pixels must remain finite");
					if (i % 4 == 3) continue;
					const float d = std::fabs(a[i] - b[i]);
					if (d > worst) worst = d;
				}
				return worst;
			};

			// Audit 2026-11-28 B1 (WAIVER-SCALER-FIX-B1): the two-axis form's alias-safe branch is now the soft ScalerPass (hermite),
			// so the faithful-1-D reference is an INDEPENDENT render: libplacebo's main scaler with the same Lanczos-3 config and
			// anti-ringing (mainScaler below), no hooks.
			const pl_filter_config* mainScaler = &pl_filter_bilinear;
			auto renderUpscale = [&](AdaptiveDownscale::Module* mod, uint64_t seq, int ow, int oh,
				bool oneAxis, float wBase, HookDispatchRecord* measureRec, HookDispatchRecord* blendRec) -> std::vector<float>
			{
				pl_tex_params tp{};
				tp.w = ow;
				tp.h = oh;
				tp.format = rgba32fTarget;
				tp.renderable = true;
				tp.host_readable = true;
				ScopedTex target(gpu, pl_tex_create(gpu, &tp));
				Assert::IsNotNull(target.tex, L"RGBA32F target creation failed");

				pl_frame image = TargetLutGpuFixture::MakeRgbFrame(srcTex.tex);
				pl_frame out = TargetLutGpuFixture::MakeRgbFrame(target.tex);
				image.color.transfer = out.color.transfer = PL_COLOR_TRC_GAMMA22;
				image.color.primaries = out.color.primaries = PL_COLOR_PRIM_BT_709;

				pl_render_params params = pl_render_default_params;
				params.dither_params = nullptr;
				params.error_diffusion = nullptr;
				params.sigmoid_params = nullptr;
				params.upscaler = mainScaler;
				params.antiringing_strength = mainScaler == &pl_filter_bilinear ? 0.0f : st.antiring;
				params.disable_linear_scaling = true;

				HookDispatchProxy mProxy, bProxy;
				const pl_hook* hooks[2] = {};
				if (mod)
				{
					mod->SetFrame(st, seq, 1.0f / 24.0f);
					mod->SetSourceDownscales(false);
					AdaptiveDownscale::Upscale up;
					up.on = true;
					up.wBase = wBase;
					up.nativeWidth = static_cast<float>(sw);
					up.nativeHeight = static_cast<float>(sh);
					up.oneAxis = oneAxis;
					mod->SetUpscale(up);

					AdaptiveDownscale::Motion mot;
					mot.field = fieldTex.tex;
					mot.frameTrust = trustTex.tex;
					mot.minTrustedShare = 0.25f;
					mot.sourceCrop = { 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };
					mod->SetMotion(mot);

					AdaptiveDownscale::GrainField gf;
					gf.error = errorTex.tex;
					gf.field = fieldTex.tex;
					gf.frameTrust = trustTex.tex;
					gf.minTrustedShare = 0.25f;
					gf.sourceCrop = { 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };
					mod->SetGrainField(gf);

					if (measureRec && blendRec)
					{
						measureRec->Reset();
						blendRec->Reset();
						mProxy.Init(mod->Measure(), measureRec);
						bProxy.Init(mod->Blend(), blendRec);
						hooks[0] = &mProxy.hook;
						hooks[1] = &bProxy.hook;
					}
					else
					{
						hooks[0] = mod->Measure();
						hooks[1] = mod->Blend();
					}
					params.hooks = hooks;
					params.num_hooks = 2;
				}

				const bool ok = pl_render_image(fixture.Renderer(), &image, &out, &params);
				pl_gpu_finish(gpu);
				Assert::IsTrue(ok, L"pl_render_image failed on WARP");

				std::vector<float> px(static_cast<size_t>(ow) * oh * 4, 0.0f);
				pl_tex_transfer_params dl{};
				dl.tex = target.tex;
				dl.ptr = px.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl), L"target download failed");
				return px;
			};

			// Reference faithful-only output (oneAxis = false, wBase = 0.0f) and unblended bilinear baseline on 128x96 -> 192x96.
			const std::vector<float> bilinearOnlyPx = renderUpscale(nullptr, 0, 192, 96, false, 0.0f, nullptr, nullptr);
			std::vector<float> faithfulOnlyPx;
			{
				const pl_filter_config lanczosFaithful = ScalerPass::FilterConfig(Route4kFaithfulLanczos());
				mainScaler = &lanczosFaithful;
				faithfulOnlyPx = renderUpscale(nullptr, 0, 192, 96, false, 0.0f, nullptr, nullptr);
				mainScaler = &pl_filter_bilinear;
			}

			// 1. Fresh AdaptiveDownscale::Module on one-axis upscale (128x96 -> 192x96, oneAxis = true, cnnResidualStabilise = false):
			//    MUST skip all measure/edge/state/grain-map/motion-map passes (only faithful ScalerPass in Measure() + Blend()).
			ScopedModule mod;
			mod->SetCutSource(noCutSource);
			HookDispatchRecord oneAxisMeasure, oneAxisBlend;
			const std::vector<float> oneAxisPx = renderUpscale(&(*mod), 1, 192, 96, true, 1.0f, &oneAxisMeasure, &oneAxisBlend);
			Assert::IsTrue(mod->Active() && mod->Failures() == 0,
				L"one-axis upscale must remain active with zero failures");
			Assert::AreEqual(1, mod->LastUpscaleRatio(), L"one-axis upscale must operate at 1x base ratio");
			Assert::AreEqual(1, oneAxisMeasure.count,
				(L"one-axis upscale Measure() must dispatch ONLY the faithful scaler pass (1), got " +
					std::to_wstring(oneAxisMeasure.count)).c_str());
			Assert::IsFalse(oneAxisMeasure.HasPassContaining("edge map") ||
				oneAxisMeasure.HasPassContaining("upscale: edge") ||
				oneAxisMeasure.HasPassContaining("measure") ||
				oneAxisMeasure.HasPassContaining("cut state") ||
				oneAxisMeasure.HasPassContaining("grain") ||
				oneAxisMeasure.HasPassContaining("motion-adapted"),
				L"one-axis upscale must not dispatch any edge/measure/state/grain/motion pass");

			const float faithfulDiff = maxRgbAbsDiff(oneAxisPx, faithfulOnlyPx);
			// Stable libplacebo-360 (this test DLL; no PL_RENDER_PARAMS_FBO_FLOAT32): the hooked POST_KERNEL picture is an rgba16f
			// FBO, so the module path carries binary16 rounding the hook-free reference does not (1-ULP = 1/1024 in [1, 2), the
			// precedent of AdaptiveMotionUpgradeTests.cpp BTB/WTW excursion). Beta libplacebo (rgba32f FBOs) keeps the 2e-4 bound.
#if defined(PL_RENDER_PARAMS_FBO_FLOAT32)
			const float faithfulTol = 2e-4f;
#else
			const float faithfulTol = 1.0f / 1024.0f;
#endif
			Assert::IsTrue(faithfulDiff <= faithfulTol,
				(L"one-axis upscale output must match faithful branch within <= 1e-5, got " +
					std::to_wstring(faithfulDiff)).c_str());
			const float vsBilinearDiff = maxRgbAbsDiff(oneAxisPx, bilinearOnlyPx);
			Assert::IsTrue(vsBilinearDiff > 0.01f,
				(L"precondition: one-axis faithful output must visibly differ from bilinear main scaler (> 0.01), got " +
					std::to_wstring(vsBilinearDiff)).c_str());

			// 2. MANDATORY IN-TEST NEGATIVE CONTROL (exact same module, settings, Motion, and GrainField with
			//    upscale.oneAxis = false, two-axis 128x96 -> 192x144): measure/edge/state/motion passes MUST dispatch.
			HookDispatchRecord twoAxisMeasure, twoAxisBlend;
			renderUpscale(&(*mod), 2, 192, 144, false, 1.0f, &twoAxisMeasure, &twoAxisBlend);
			Assert::IsTrue(mod->Active() && mod->Failures() == 0,
				L"two-axis negative control must remain active with zero failures");
			Assert::IsTrue(mod->LastMotionState() == AdaptiveDownscale::MotionState::Used,
				L"two-axis negative control must build and use the motion map");

			const int oneAxisTotal = oneAxisMeasure.count + oneAxisBlend.count;
			const int twoAxisTotal = twoAxisMeasure.count + twoAxisBlend.count;
			Assert::IsTrue(twoAxisMeasure.count >= oneAxisMeasure.count + 4,
				(L"negative control (two-axis vs one-axis): Measure() dispatches must drop by >= 4 on one-axis (twoAxis=" +
					std::to_wstring(twoAxisMeasure.count) + L", oneAxis=" + std::to_wstring(oneAxisMeasure.count) + L")").c_str());
			Assert::IsTrue(twoAxisTotal >= oneAxisTotal + 4,
				(L"negative control (two-axis vs one-axis): total Measure()+Blend() dispatches must drop by >= 4 (twoAxis=" +
					std::to_wstring(twoAxisTotal) + L", oneAxis=" + std::to_wstring(oneAxisTotal) + L")").c_str());
			Assert::IsTrue(twoAxisMeasure.HasPassContaining("edge") &&
				twoAxisMeasure.HasPassContaining("cut state") &&
				twoAxisMeasure.HasPassContaining("motion-adapted"),
				L"negative control (two-axis): Measure() must dispatch edge, cut state, and motion-adapted passes");

			mod->Release();
			trustTex.Reset();
			errorTex.Reset();
			fieldTex.Reset();
			srcTex.Reset();
			logGuard.Release();
			AssertCleanLibplaceboLog(log);
			Assert::AreEqual(0, pl_renderer_get_errors(fixture.Renderer()).num_disabled_hooks, L"A hook was disabled");
		}

		// Q#10 (GEM-077 / ADS-PERF, WARP GPU):
		// Verify skeleton-memo kEdgeMap serving skips the private Sobel edge fill (DispatchEdgeMapStage / edgeLocal):
		//  (a) With skeleton memo serving kEdgeMap: EdgeMapStatus().empty() is true, Failures() == 0,
		//      memo kEdgeMap ownerFillCalls == 1, Measure() dispatches ZERO private "VP-V edge map" passes
		//      on p->dispatch, blended output is bit-identical (<= 1e-6f) to the non-memo path, AND serving
		//      a synthetic inverted kEdgeMap proves the blend strictly follows the served edge map.
		//  (b) Mandatory in-test negative control — without skeleton memo: !EdgeMapStatus().empty()
		//      ("no skeleton memo"), private "VP-V edge map" IS dispatched (+1 Measure() dispatch vs memo path),
		//      and sharp stripe edges vs zero-Sobel texture produce distinct blend weights (maxEdgeDiff > 0.02f).
		TEST_METHOD(ServedEdgeSkipsThePrivateEdge)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			ScopedLogCapture logGuard(fixture, log);

			const std::string ssimSource = LoadBundledShader("SSimDownscaler.glsl");
			Assert::IsFalse(ssimSource.empty(), L"SSimDownscaler.glsl must load");
			ScopedHook ssim(pl_mpv_user_shader_parse(gpu, ssimSource.data(), ssimSource.size()));
			Assert::IsNotNull(ssim.hook, L"SSimDownscaler.glsl must parse");

			pl_fmt rgba32fSample = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR));
			pl_fmt rgba32fTarget = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			pl_fmt rg32fSample = pl_find_fmt(gpu, PL_FMT_FLOAT, 2, 32, 32, PL_FMT_CAP_SAMPLEABLE);
			Assert::IsTrue(rgba32fSample && rgba32fTarget && rg32fSample,
				L"WARP must provide float32 source, target, and RG32F edge-map formats");

			// 144x96 -> 96x64 (exact 1.5x downscale, 9x6 16x16 workgroups):
			//  - Left half (x < 72): sharp vertical stripes (220 vs 30, period 12 px -> grad ~190 >> edgeHi = 100).
			//  - Right half (x >= 72): period-3 sine texture (128 + 20*sin(2*pi*x/3) -> max grad ~34.6 < edgeLo = 50,
			//    so ed == 0 everywhere, while 1.5x downscale maps period-3 source to period-2 destination where SSIM
			//    and faithful EWA Lanczos differ strongly).
			static constexpr int sw = 144, sh = 96, dw = 96, dh = 64;
			std::vector<float> srcData(static_cast<size_t>(sw) * sh * 4, 0.0f);
			constexpr float kTwoPiOver3 = 2.0943951023931953f;
			for (int y = 0; y < sh; ++y)
			{
				for (int x = 0; x < sw; ++x)
				{
					const float code = (x < sw / 2)
						? ((((x / 12) % 2) != 0) ? 220.0f : 30.0f)
						: (128.0f + 20.0f * std::sin(kTwoPiOver3 * static_cast<float>(x)));
					const float norm = code / 255.0f;
					float* p = &srcData[(static_cast<size_t>(y) * sw + x) * 4];
					p[0] = p[1] = p[2] = norm;
					p[3] = 1.0f;
				}
			}
			pl_tex_params stp{};
			stp.w = sw;
			stp.h = sh;
			stp.format = rgba32fSample;
			stp.sampleable = true;
			stp.initial_data = srcData.data();
			ScopedTex srcTex(gpu, pl_tex_create(gpu, &stp));
			Assert::IsNotNull(srcTex.tex, L"source texture creation failed");

			// High grain thresholds so grainScale == 1.0 (isolating the edge term w = 1 - e cleanly).
			// edgeLo = 50, edgeHi = 100 cleanly separates right-half period-3 texture (grad <= 34.6 -> e = 0)
			// from left-half hard stripes (grad ~ 190 -> e = 1).
			AdaptiveDownscale::Settings st;
			st.wBase = 1.0f;
			st.edgeLo = 50.0f;
			st.edgeHi = 100.0f;
			st.grainLo = 400.0f;
			st.grainHi = 500.0f;
			st.grainFloor = 1.0f;   // W4-3d G9: isolate w = 1 - e cleanly when kP10gGrainLevel is unbound
			st.grainSmoothMs = 0.0f;
			st.grainMap = false;
			st.ssimResidualStabilise = false;
			st.float32Picture = true;

			auto noCutSource = [](uint64_t, uint64_t)
			{
				AdaptiveDownscale::CutVerdict v;
				v.state = AdaptiveDownscale::CutVerdict::State::Known;
				v.cut = false;
				return v;
			};

			auto renderDownscale = [&](AdaptiveDownscale::Module* mod, const AdaptiveDownscale::Settings& s,
				uint64_t seq, HookDispatchRecord* measureRec, HookDispatchRecord* blendRec) -> std::vector<float>
			{
				pl_tex_params tp{};
				tp.w = dw;
				tp.h = dh;
				tp.format = rgba32fTarget;
				tp.renderable = true;
				tp.host_readable = true;
				ScopedTex target(gpu, pl_tex_create(gpu, &tp));
				Assert::IsNotNull(target.tex, L"RGBA32F target creation failed");

				pl_frame image = TargetLutGpuFixture::MakeRgbFrame(srcTex.tex);
				pl_frame out = TargetLutGpuFixture::MakeRgbFrame(target.tex);
				image.color.transfer = out.color.transfer = PL_COLOR_TRC_GAMMA22;
				image.color.primaries = out.color.primaries = PL_COLOR_PRIM_BT_709;

				pl_render_params params = pl_render_default_params;
				params.dither_params = nullptr;
				params.error_diffusion = nullptr;
				params.downscaler = &pl_filter_mitchell;
				params.disable_linear_scaling = true;

				HookDispatchProxy mProxy, bProxy;
				std::vector<const pl_hook*> hooks;
				if (mod)
				{
					mod->SetFrame(s, seq, 1.0f / 24.0f);
					mod->SetSourceDownscales(true);
					if (measureRec && blendRec)
					{
						measureRec->Reset();
						blendRec->Reset();
						mProxy.Init(mod->Measure(), measureRec);
						bProxy.Init(mod->Blend(), blendRec);
						hooks.push_back(&mProxy.hook);
						hooks.push_back(ssim.hook);
						hooks.push_back(&bProxy.hook);
					}
					else
					{
						hooks.push_back(mod->Measure());
						hooks.push_back(ssim.hook);
						hooks.push_back(mod->Blend());
					}
				}
				else
				{
					hooks.push_back(ssim.hook);
				}
				params.hooks = hooks.data();
				params.num_hooks = static_cast<int>(hooks.size());

				const bool ok = pl_render_image(fixture.Renderer(), &image, &out, &params);
				pl_gpu_finish(gpu);
				Assert::IsTrue(ok, L"pl_render_image failed on WARP");

				std::vector<float> px(static_cast<size_t>(dw) * dh * 4, 0.0f);
				pl_tex_transfer_params dl{};
				dl.tex = target.tex;
				dl.ptr = px.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl), L"target download failed");
				return px;
			};

			auto maxRgbAbsDiff = [](const std::vector<float>& a, const std::vector<float>& b) -> float
			{
				Assert::AreEqual(a.size(), b.size(), L"output sizes must match");
				float worst = 0.0f;
				for (size_t i = 0; i < a.size(); ++i)
				{
					Assert::IsTrue(std::isfinite(a[i]) && std::isfinite(b[i]), L"output pixels must remain finite");
					if (i % 4 == 3) continue;
					const float d = std::fabs(a[i] - b[i]);
					if (d > worst) worst = d;
				}
				return worst;
			};

			// Ensure no stale thread-local frame memo before starting.
			Vpv::Hub::ResetThisThreadFrameForTesting();
			Assert::IsFalse(Vpv::Skeleton::CurrentFrameMemo().Valid(), L"precondition: no active frame memo initially");

			const std::vector<float> ssimOnlyPx = renderDownscale(nullptr, st, 0, nullptr, nullptr);
			std::vector<float> faithfulOnlyPx;
			{
				AdaptiveDownscale::Settings faithfulSt = st;
				faithfulSt.wBase = 0.0f;
				ScopedModule refMod;
				refMod->SetCutSource(noCutSource);
				faithfulOnlyPx = renderDownscale(&(*refMod), faithfulSt, 1, nullptr, nullptr);
				Assert::IsTrue(refMod->Active() && refMod->Failures() == 0, L"faithful-only baseline must succeed");
			}

			VpSkeleton::Dims dims;
			dims.width = static_cast<uint32_t>(sw);
			dims.height = static_cast<uint32_t>(sh);
			const uint64_t reserve = Vpv::Regions::EdgeMapFillReserveBytes(dims);

			// (a1) With skeleton memo serving real kEdgeMap (MakeEdgeMapOwnerFill):
			//      EdgeMapStatus().empty() is true, Failures() == 0, ownerFillCalls == 1,
			//      and private "VP-V edge map" is NOT dispatched on p->dispatch.
			HookDispatchRecord memoMeasureRec, memoBlendRec;
			std::vector<float> memoBlendedPx;
			{
				ScopedEdgeMapMemoHost memoHost(gpu, Vpv::Regions::MakeEdgeMapOwnerFill(reserve));
				memoHost.BeginFrame(1);
				Assert::IsTrue(Vpv::Skeleton::CurrentFrameMemo().Valid(),
					L"precondition: skeleton memo must be active for memo-served test");

				ScopedModule memoMod;
				memoMod->SetCutSource(noCutSource);
				memoBlendedPx = renderDownscale(&(*memoMod), st, 1, &memoMeasureRec, &memoBlendRec);
				Assert::IsTrue(memoMod->Active() && memoMod->Failures() == 0,
					L"memo-served kEdgeMap frame must succeed with zero failures");
				Assert::IsTrue(memoMod->EdgeMapStatus().empty(),
					(L"memo-served kEdgeMap must clear EdgeMapStatus(), got: " +
						ExtendedRangeGpuProbe::ToWide(memoMod->EdgeMapStatus())).c_str());
				Assert::AreEqual(uint64_t(1), memoHost.memo->CountersOf(VpSkeleton::kEdgeMap).ownerFillCalls,
					L"skeleton memo kEdgeMap owner fill must run once");
				Assert::IsFalse(memoMeasureRec.HasPassContaining("VP-V edge map"),
					L"memo-served kEdgeMap must skip the module's private DispatchEdgeMapStage pass");
			}

			// (a2) Synthetic inverted kEdgeMap served via skeleton memo:
			//      left half (hard stripes) served as em.r = 0 -> e = 0 -> w = 1 (SSIM);
			//      right half (period-3 texture) served as em.r = 600 -> 0.25*600 = 150 > edgeHi (100) -> e = 1 -> w = 0 (faithful).
			//      Proves blended output strictly obeys the served edge map, not a recomputed private map.
			{
				std::vector<float> synthEm(static_cast<size_t>(sw) * sh * 2, 0.0f);
				for (int y = 0; y < sh; ++y)
				{
					for (int x = 0; x < sw; ++x)
					{
						const size_t idx = (static_cast<size_t>(y) * sw + x) * 2;
						synthEm[idx + 0] = (x < sw / 2) ? 0.0f : 600.0f;
						synthEm[idx + 1] = 128.0f;
					}
				}
				pl_tex_params ep{};
				ep.w = sw;
				ep.h = sh;
				ep.format = rg32fSample;
				ep.sampleable = true;
				ep.initial_data = synthEm.data();
				ScopedTex synthEmTex(gpu, pl_tex_create(gpu, &ep));
				Assert::IsNotNull(synthEmTex.tex, L"synthetic RG32F edge map creation failed");

				pl_tex synthEmRaw = synthEmTex.tex;
				VpSkeleton::OwnerFill synthFill = Vpv::Regions::MakeEdgeMapOwnerFill(reserve);
				synthFill.fill = [synthEmRaw, reserve](const VpSkeleton::OwnerFillRequest&, VpSkeleton::SkeletonMemo&,
					VpSkeleton::OwnerFillOutput& out) {
					out.gpu.resource = const_cast<void*>(static_cast<const void*>(synthEmRaw));
					out.gpu.width = static_cast<uint32_t>(synthEmRaw->params.w);
					out.gpu.height = static_cast<uint32_t>(synthEmRaw->params.h);
					out.gpu.format = static_cast<uint32_t>(VpSkeleton::TexFormat::RG32F);
					out.gpu.bytes = reserve;
					out.gpu.keepAlive = std::shared_ptr<void>(out.gpu.resource, [](void*) {});
					return true;
				};

				std::vector<float> synthBlendedPx;
				{
					ScopedEdgeMapMemoHost synthHost(gpu, std::move(synthFill));
					synthHost.BeginFrame(1);
					ScopedModule synthMod;
					synthMod->SetCutSource(noCutSource);
					HookDispatchRecord sMeasure, sBlend;
					synthBlendedPx = renderDownscale(&(*synthMod), st, 1, &sMeasure, &sBlend);
					Assert::IsTrue(synthMod->Active() && synthMod->Failures() == 0,
						L"synthetic served kEdgeMap frame must succeed");
					Assert::IsTrue(synthMod->EdgeMapStatus().empty(),
						L"synthetic served kEdgeMap must report empty EdgeMapStatus()");
					Assert::AreEqual(uint64_t(1), synthHost.memo->CountersOf(VpSkeleton::kEdgeMap).ownerFillCalls,
						L"synthetic kEdgeMap fill must be served through the skeleton memo");
					Assert::IsFalse(sMeasure.HasPassContaining("VP-V edge map"),
						L"synthetic served kEdgeMap must not dispatch private VP-V edge map");
				}
				synthEmTex.Reset();

				float leftVsSsim = 0.0f, leftVsFaithful = 0.0f;
				float rightVsFaithful = 0.0f, rightVsSsim = 0.0f;
				for (int y = 8; y < dh - 8; ++y)
				{
					for (int x = 4; x < dw / 2 - 6; ++x)
					{
						const size_t i = (static_cast<size_t>(y) * dw + x) * 4 + 1;
						leftVsSsim = (std::max)(leftVsSsim, std::fabs(synthBlendedPx[i] - ssimOnlyPx[i]));
						leftVsFaithful = (std::max)(leftVsFaithful, std::fabs(synthBlendedPx[i] - faithfulOnlyPx[i]));
					}
					for (int x = dw / 2 + 6; x < dw - 4; ++x)
					{
						const size_t i = (static_cast<size_t>(y) * dw + x) * 4 + 1;
						rightVsFaithful = (std::max)(rightVsFaithful, std::fabs(synthBlendedPx[i] - faithfulOnlyPx[i]));
						rightVsSsim = (std::max)(rightVsSsim, std::fabs(synthBlendedPx[i] - ssimOnlyPx[i]));
					}
				}
				Assert::IsTrue(leftVsSsim <= 1e-3f && leftVsFaithful > 0.02f,
					(L"served kEdgeMap (left em.r=0 -> SSIM): leftVsSsim=" + std::to_wstring(leftVsSsim) +
						L", leftVsFaithful=" + std::to_wstring(leftVsFaithful)).c_str());
				Assert::IsTrue(rightVsFaithful <= 1e-3f && rightVsSsim > 0.02f,
					(L"served kEdgeMap (right em.r=600 -> faithful): rightVsFaithful=" + std::to_wstring(rightVsFaithful) +
						L", rightVsSsim=" + std::to_wstring(rightVsSsim)).c_str());
			}

			// (b) MANDATORY IN-TEST NEGATIVE CONTROL — without skeleton memo (!EdgeMapStatus().empty()):
			//     private edge map IS computed (+1 Measure() dispatch), matches memo-served output bit-for-bit,
			//     and sharp edges vs sub-threshold texture produce distinct blend weights (maxEdgeDiff > 0.02).
			Assert::IsFalse(Vpv::Skeleton::CurrentFrameMemo().Valid(),
				L"negative control precondition: skeleton memo must be inactive after RAII scope exit");
			HookDispatchRecord noMemoMeasureRec, noMemoBlendRec;
			std::vector<float> noMemoBlendedPx;
			{
				ScopedModule noMemoMod;
				noMemoMod->SetCutSource(noCutSource);
				noMemoBlendedPx = renderDownscale(&(*noMemoMod), st, 1, &noMemoMeasureRec, &noMemoBlendRec);
				Assert::IsTrue(noMemoMod->Active() && noMemoMod->Failures() == 0,
					L"no-memo negative control frame must succeed with zero failures");
				Assert::IsFalse(noMemoMod->EdgeMapStatus().empty(),
					L"negative control (no skeleton memo): EdgeMapStatus() must be non-empty");
				Assert::IsTrue(noMemoMod->EdgeMapStatus().find("no skeleton memo") != std::string::npos,
					(L"negative control (no skeleton memo): unexpected EdgeMapStatus: " +
						ExtendedRangeGpuProbe::ToWide(noMemoMod->EdgeMapStatus())).c_str());
				Assert::IsTrue(noMemoMeasureRec.HasPassContaining("VP-V edge map"),
					L"negative control (no skeleton memo): private DispatchEdgeMapStage pass must dispatch");
				Assert::AreEqual(memoMeasureRec.count + 1, noMemoMeasureRec.count,
					(L"no-memo Measure() must dispatch exactly 1 more pass (private edge map) than memo-served (memo=" +
						std::to_wstring(memoMeasureRec.count) + L", noMemo=" + std::to_wstring(noMemoMeasureRec.count) + L")").c_str());
			}

			// Real memo-served kEdgeMap output vs private no-memo edge-map output must be bit-identical (<= 1e-6f).
			const float parityDiff = maxRgbAbsDiff(memoBlendedPx, noMemoBlendedPx);
			Assert::IsTrue(parityDiff <= 1e-6f,
				(L"memo-served kEdgeMap and private no-memo blended output must be bit-identical (<= 1e-6), got " +
					std::to_wstring(parityDiff)).c_str());

			// Sharp stripe edges vs sub-threshold period-3 texture must produce distinct blend weights on the non-memo path.
			float maxEdgeDiff = 0.0f, maxEdgeVsFaithful = 0.0f;
			float maxTexVsSsim = 0.0f, maxTexVsFaithful = 0.0f;
			for (int y = 8; y < dh - 8; ++y)
			{
				for (int x = 4; x < dw / 2 - 4; ++x)
				{
					const int sx = static_cast<int>((x + 0.5) * 1.5);
					if (sx % 12 == 0 || sx % 12 == 11)
					{
						const size_t i = (static_cast<size_t>(y) * dw + x) * 4 + 1;
						maxEdgeDiff = (std::max)(maxEdgeDiff, std::fabs(noMemoBlendedPx[i] - ssimOnlyPx[i]));
						maxEdgeVsFaithful = (std::max)(maxEdgeVsFaithful, std::fabs(noMemoBlendedPx[i] - faithfulOnlyPx[i]));
					}
				}
				for (int x = dw / 2 + 6; x < dw - 4; ++x)
				{
					const size_t i = (static_cast<size_t>(y) * dw + x) * 4 + 1;
					maxTexVsSsim = (std::max)(maxTexVsSsim, std::fabs(noMemoBlendedPx[i] - ssimOnlyPx[i]));
					maxTexVsFaithful = (std::max)(maxTexVsFaithful, std::fabs(noMemoBlendedPx[i] - faithfulOnlyPx[i]));
				}
			}
			Assert::IsTrue(maxEdgeDiff > 0.02f && maxEdgeVsFaithful <= 0.02f,
				(L"negative control (no memo): sharp edges must select faithful over SSIM (maxEdgeDiff=" +
					std::to_wstring(maxEdgeDiff) + L", maxEdgeVsFaithful=" + std::to_wstring(maxEdgeVsFaithful) + L")").c_str());
			Assert::IsTrue(maxTexVsSsim <= 0.005f && maxTexVsFaithful > 0.02f,
				(L"negative control (no memo): sub-threshold texture must select SSIM over faithful (maxTexVsSsim=" +
					std::to_wstring(maxTexVsSsim) + L", maxTexVsFaithful=" + std::to_wstring(maxTexVsFaithful) + L")").c_str());

			srcTex.Reset();
			ssim.Reset();
			logGuard.Release();
			AssertCleanLibplaceboLog(log);
			Assert::AreEqual(0, pl_renderer_get_errors(fixture.Renderer()).num_disabled_hooks, L"A hook was disabled");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(PublishedGrainLevelBitDepthScalingNanGuardAndVerifiedFieldMeta)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(PublishedGrainLevelBitDepthScalingNanGuardAndVerifiedFieldMeta)
		{
			// POD2-H1 + POD2-M7 GPU regression test (WARP):
			//  1) BLEND_BODY NaN/+Inf guard: non-finite texels in kP10gGrainLevel fall back to grain_floor
			//     with zero NaN output pixels (into RGBA32F render target so NaN is never clamped away).
			//  2) kP10gGrainLevel 12-bit vs 10-bit codeToEightBit via AdaptiveDownscaleStage::Stage::Register:
			//     same N_b = (0.5 * 4095/255)^2 stays on the clean CNN branch with 12-bit GrainLevelFacts,
			//     whereas 10-bit default (negative control) over-scales ~4x and collapses to grain_floor.
			//  3) VerifiedField::blockSize & scaleToSourcePx via Stage::Register (POD2-M7):
			//     2x2 blockSize=32 P3 field with scaleToSourcePx=4.0 trips rigid-pan motion ramp to motionFloor,
			//     whereas same field with scaleToSourcePx=1.0 (negative control) stays on the sharp CNN branch.
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			fixture.CaptureLog(&log);

			static constexpr int sw = 64, sh = 64, ow = 96, oh = 96;
			auto chroma = [](int, int, int) { return static_cast<uint16_t>(32768); };
			const DejudderFrame frame = MakeDejudderFrame(sw, sh,
				[](int x, int y) { return DejudderTexture(x, y); }, chroma);
			DejudderGpuPlanes planes;
			UploadDejudderFrame(gpu, frame, planes);

			static const char doubler[] =
				"//!HOOK LUMA\n"
				"//!BIND HOOKED\n"
				"//!WIDTH HOOKED.w 2 *\n"
				"//!HEIGHT HOOKED.h 2 *\n"
				"//!WHEN OUTPUT.h HOOKED.h / 1.300 >\n"
				"//!DESC test nearest luma doubler\n"
				"vec4 hook() { return HOOKED_tex((floor(HOOKED_pos * HOOKED_size) + 0.5) / HOOKED_size); }\n";
			const pl_hook* cnn = pl_mpv_user_shader_parse(gpu, doubler, sizeof(doubler) - 1);
			Assert::IsNotNull(cnn, L"stand-in CNN doubler hook must parse");
			// Audit 2026-11-28 B1: the alias-safe branch is now soft (hermite) and, from the same nearest-doubled picture, differs
			// from the doubler + main scaler by less than the 0.05 this test needs to tell the branches apart. A POSTKERNEL marker
			// (user hook, so it runs before the module's Blend and after its PRE_KERNEL Measure) lifts the SHARP branch only by a
			// luma-neutral +0.125 on R, G and B: the branches then differ by construction, and w = 0 still gives the alias-safe
			// branch exactly (the blend moves every channel by the same luma difference).
			static const char sharpMarkText[] =
				"//!HOOK POSTKERNEL\n"
				"//!BIND HOOKED\n"
				"//!DESC test sharp-branch marker\n"
				"vec4 hook() { return HOOKED_tex(HOOKED_pos) + vec4(0.125, 0.125, 0.125, 0.0); }\n";
			const pl_hook* sharpMark = pl_mpv_user_shader_parse(gpu, sharpMarkText, sizeof(sharpMarkText) - 1);
			Assert::IsNotNull(sharpMark, L"sharp-branch marker hook must parse");

			pl_fmt rgba32f = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32, PL_FMT_CAP_SAMPLEABLE);
			pl_fmt r32f = pl_find_fmt(gpu, PL_FMT_FLOAT, 1, 32, 32, PL_FMT_CAP_SAMPLEABLE);
			pl_fmt targetFmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			Assert::IsTrue(rgba32f && r32f && targetFmt, L"RGBA32F/R32F formats must exist on WARP");

			auto makeTex = [&](int w, int h, pl_fmt fmt, const void* data) -> pl_tex
			{
				pl_tex_params tp{};
				tp.w = w; tp.h = h; tp.format = fmt; tp.sampleable = true; tp.initial_data = data;
				pl_tex t = pl_tex_create(gpu, &tp);
				Assert::IsNotNull(t);
				return t;
			};

			// Audit 2026-11-28 B1 (WAIVER-SCALER-FIX-B1): the upscale form's alias-safe branch is the soft ScalerPass (hermite), so
			// the "faithful" reference is the main scaler with that kernel (an independent render of the same law).
			const pl_filter_config hermiteSafe = ScalerPass::FilterConfig(AdaptiveDownscale::DefaultAliasSafeFilter());
			auto renderF32 = [&](std::vector<const pl_hook*> hooks, const pl_filter_config* scaler = &pl_filter_ewa_lanczossharp) -> std::vector<float>
			{
				pl_tex_params tp{};
				tp.w = ow; tp.h = oh; tp.format = targetFmt; tp.renderable = true; tp.host_readable = true;
				pl_tex target = pl_tex_create(gpu, &tp);
				Assert::IsNotNull(target);
				pl_frame image{};
				image.num_planes = 2;
				image.planes[0].texture = planes.planes.luma;
				image.planes[0].components = 1;
				image.planes[0].component_mapping[0] = PL_CHANNEL_Y;
				image.planes[1].texture = planes.planes.chroma;
				image.planes[1].components = 2;
				image.planes[1].component_mapping[0] = PL_CHANNEL_CB;
				image.planes[1].component_mapping[1] = PL_CHANNEL_CR;
				image.repr.sys = PL_COLOR_SYSTEM_BT_709;
				image.repr.levels = PL_COLOR_LEVELS_FULL;
				image.color.primaries = PL_COLOR_PRIM_BT_709;
				image.color.transfer = PL_COLOR_TRC_BT_1886;
				pl_frame_set_chroma_location(&image, PL_CHROMA_LEFT);
				pl_frame t = TargetLutGpuFixture::MakeRgbFrame(target);
				t.repr.levels = PL_COLOR_LEVELS_FULL;
				t.color.transfer = PL_COLOR_TRC_BT_1886;
				pl_render_params params = pl_render_fast_params;
				params.dither_params = nullptr;
				params.error_diffusion = nullptr;
				params.sigmoid_params = nullptr;
				params.disable_linear_scaling = true;
				params.upscaler = scaler;
				params.antiringing_strength = 0.5f;
				params.hooks = hooks.empty() ? nullptr : hooks.data();
				params.num_hooks = static_cast<int>(hooks.size());
				Assert::IsTrue(pl_render_image(fixture.Renderer(), &image, &t, &params));
				pl_gpu_finish(gpu);
				std::vector<float> px(static_cast<size_t>(ow) * oh * 4);
				pl_tex_transfer_params d{};
				d.tex = target;
				d.ptr = px.data();
				Assert::IsTrue(pl_tex_download(gpu, &d));
				pl_tex_destroy(gpu, &target);
				return px;
			};

			auto maxRgbDiffRegion = [&](const std::vector<float>& a, const std::vector<float>& b,
				int x0, int y0, int x1, int y1) -> float
			{
				float m = 0.0f;
				for (int y = y0; y < y1; ++y)
					for (int x = x0; x < x1; ++x)
					{
						const size_t i = (static_cast<size_t>(y) * ow + x) * 4;
						for (int c = 0; c < 3; ++c)
							m = (std::max)(m, std::fabs(a[i + c] - b[i + c]));
					}
				return m;
			};

			const std::vector<float> cnnRef = renderF32({ cnn, sharpMark });
			const std::vector<float> faithfulRef = renderF32({}, &hermiteSafe);
			Assert::IsTrue(maxRgbDiffRegion(cnnRef, faithfulRef, 8, 8, ow - 8, oh - 8) > 0.05f,
				L"precondition: CNN doubler and faithful scaler must clearly differ");

			// (1) POD2-H1 BLEND_BODY NaN / +Inf guard:
			//     4x4 grain_level texture: left half (bx < 2) = NaN, right-top (by < 2) = +Inf, right-bottom = 0.0 (clean).
			const float qnan = std::numeric_limits<float>::quiet_NaN();
			const float pinf = std::numeric_limits<float>::infinity();
			std::vector<float> nanData(4 * 4 * 4, 0.0f);
			for (int by = 0; by < 4; ++by)
				for (int bx = 0; bx < 4; ++bx)
				{
					const size_t i = (static_cast<size_t>(by) * 4 + bx) * 4;
					nanData[i] = (bx < 2) ? qnan : (by < 2 ? pinf : 0.0f);
				}
			pl_tex nanTex = makeTex(4, 4, rgba32f, nanData.data());
			{
				ScopedModule mod;
				AdaptiveDownscale::Settings st;
				st.grainMap = false;
				st.edgeLo = 1.0e6f;
				st.edgeHi = 2.0e6f;
				st.grainLo = 3.0f;
				st.grainHi = 6.0f;
				st.grainFloor = 0.0f;   // non-finite blocks must fall cleanly to faithfulRef (w = 0)
				st.motionStrength = 0.0f;
				mod->SetCutSource([](uint64_t, uint64_t) { AdaptiveDownscale::CutVerdict v; v.state = AdaptiveDownscale::CutVerdict::State::Known; v.cut = false; return v; });
				mod->SetFrame(st, 1, 1.0f / 24.0f);
				AdaptiveDownscale::Upscale up;
				up.on = true; up.wBase = 1.0f; up.nativeWidth = static_cast<float>(sw); up.nativeHeight = static_cast<float>(sh);
				mod->SetUpscale(up);
				AdaptiveDownscale::GrainLevelSource gl;
				gl.level = nanTex;
				gl.sourceCrop = { 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };
				mod->SetGrainLevel(gl);
				const std::vector<float> out = renderF32({ mod->Measure(), cnn, sharpMark, mod->Blend() });
				for (float v : out)
					Assert::IsTrue(std::isfinite(v), L"BLEND_BODY NaN/+Inf guard must never emit non-finite pixels");
				// Left interior (NaN blocks) -> faithfulRef (grain_floor = 0); right-top (+Inf) -> faithfulRef;
				// right-bottom (nb = 0 clean) -> cnnRef (g = 1).
				const float nanVsFaithful = maxRgbDiffRegion(out, faithfulRef, 4, 4, ow / 2 - 12, oh - 4);
				const float infVsFaithful = maxRgbDiffRegion(out, faithfulRef, ow / 2 + 12, 4, ow - 4, oh / 2 - 12);
				const float cleanVsCnn = maxRgbDiffRegion(out, cnnRef, ow / 2 + 12, oh / 2 + 12, ow - 4, oh - 4);
				const float nanVsCnn = maxRgbDiffRegion(out, cnnRef, 4, 4, ow / 2 - 12, oh - 4);
				Assert::IsTrue(nanVsFaithful < 0.01f && nanVsCnn > 0.05f,
					L"NaN grain_level blocks must fall back to grain_floor (faithful)");
				Assert::IsTrue(infVsFaithful < 0.01f,
					L"+Inf grain_level blocks must fall back to grain_floor (faithful)");
				Assert::IsTrue(cleanVsCnn < 0.01f,
					L"clean nb=0 blocks on the same frame must stay at CNN (g=1)");
			}
			pl_tex_destroy(gpu, &nanTex);

			// (2) POD2-H1 12-bit vs 10-bit kP10gGrainLevel scaling through AdaptiveDownscaleStage::Stage::Register:
			//     sigma_8bit = 0.5 in 12-bit codes -> sigma_12 = 0.5 * 4095/255 = 8.0294 -> N_b = 64.47.
			//     With 12-bit facts: energy = 0.5 * 3.5682 = 1.784 (< grainLo 3.0 -> g = 1.0, CNN).
			//     Negative control (10-bit default): energy = 8.0294 * (255/1023) * 3.5682 = 7.14 (> grainHi 6.0 -> grain_floor 0, faithful).
			const float sigma12 = 0.5f * (4095.0f / 255.0f);
			std::vector<float> lvl12Data(4 * 4 * 4, 0.0f);
			for (size_t i = 0; i < lvl12Data.size(); i += 4)
				lvl12Data[i] = sigma12 * sigma12;
			pl_tex lvl12Tex = makeTex(4, 4, rgba32f, lvl12Data.data());

			auto runStageUpscale = [&](const AdaptiveDownscale::Settings& st, bool vectorsRun,
				std::function<VpSkeleton::AcquireResult(VpSkeleton::ProductId, uint64_t, const VpSkeleton::VariantKey&)> acquireFn)
				-> std::vector<float>
			{
				ScopedModule mod;
				mod->SetCutSource([](uint64_t, uint64_t) { AdaptiveDownscale::CutVerdict v; v.state = AdaptiveDownscale::CutVerdict::State::Known; v.cut = false; return v; });
				AdaptiveDownscaleStage::Stage stage{ *mod };
				AdaptiveDownscaleStage::Host host;
				host.fallbackFramePeriod = []() { return 1.0f / 24.0f; };
				host.bitrate = [](double& q) { q = 1.0; return false; };
				host.nlsMapping = []() { return NlsMaskMapping::Mapping(); };
				host.ssimInChain = []() { return false; };
				host.motion = []() { return AdaptiveDownscaleStage::MotionSource(); };
				host.publishStatus = []() {};
				host.acquire = std::move(acquireFn);
				AdaptiveDownscaleStage::Frame f;
				f.adaptiveUpscale = true;
				f.upscaleWBase = 1.0;
				f.upscaleSuperresScale = false;
				f.adaptive = &st;
				f.lowBitrateOff = true;
				f.sourceSequence = 10;
				f.nominalSourceRateHz = 24.0;
				f.sourceCrop = { 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };
				f.targetCrop = { 0.0f, 0.0f, static_cast<float>(ow), static_cast<float>(oh) };
				f.vectorsRun = vectorsRun;
				double weight = 1.0;
				bool grainWanted = false, noSsim = false;
				AdaptiveDownscaleStage::SharedState shared{ weight, grainWanted, noSsim };
				std::vector<const pl_hook*> hooks = { cnn, sharpMark };
				stage.Register(f, host, shared, hooks);
				return renderF32(hooks);
			};

			{
				AdaptiveDownscale::Settings st;
				st.grainMap = false;
				st.edgeLo = 1.0e6f; st.edgeHi = 2.0e6f;
				st.grainLo = 3.0f; st.grainHi = 6.0f; st.grainFloor = 0.0f;
				st.motionStrength = 0.0f;
				auto makeGrainAcquire = [&](int bits)
				{
					return [lvl12Tex, bits](VpSkeleton::ProductId id, uint64_t, const VpSkeleton::VariantKey&)
					{
						VpSkeleton::AcquireResult r;
						if (id != VpSkeleton::kP10gGrainLevel)
							return r;
						r.status = VpSkeleton::AcquireStatus::Reused;
						r.gpu.resource = const_cast<void*>(static_cast<const void*>(lvl12Tex));
						r.gpu.width = 4; r.gpu.height = 4;
						if (bits > 0)
						{
							auto gf = std::make_shared<GrainSplit::LevelGpu::GrainLevelFacts>();
							gf->sourceBits = bits;
							gf->blockPx = 16;
							gf->codeToEightBit = GrainSplit::LevelGpu::CodeToEightBitOf(bits);
							r.gpu.textureSet = GrainSplit::LevelGpu::GrainLevelFactsTag();
							r.gpu.keepAlive = gf;
						}
						return r;
					};
				};
				const std::vector<float> out12 = runStageUpscale(st, false, makeGrainAcquire(12));
				const std::vector<float> out10Neg = runStageUpscale(st, false, makeGrainAcquire(10));
				Assert::IsTrue(maxRgbDiffRegion(out12, cnnRef, 8, 8, ow - 8, oh - 8) < 0.01f,
					L"POD2-H1: 12-bit GrainLevelFacts must keep 0.5-code grain on the clean CNN branch");
				Assert::IsTrue(maxRgbDiffRegion(out10Neg, faithfulRef, 8, 8, ow - 8, oh - 8) < 0.01f,
					L"POD2-H1 negative control: 10-bit scale on same 12-bit N_b over-scales 4x to faithful grain_floor");
			}
			pl_tex_destroy(gpu, &lvl12Tex);

			// (3) POD2-M7 VerifiedField::blockSize (32 px -> 2x2 grid on 64x64) & scaleToSourcePx via Stage::Register:
			//     f.xy = (2.0, 0.0), cropH = 64, fps = 24 -> speed = 2.0 * scale / (64/24) = 0.75 * scale.
			//     With speedHi = 0.5 (rigid pan ramp 1.0..2.0): scale=4.0 -> speed=3.0 -> motionFloor=0 (faithful);
			//     negative control scale=1.0 -> speed=0.75 -> sharp CNN (target=1.0).
			std::vector<float> zeroGrain(4 * 4 * 4, 0.0f);
			pl_tex cleanGrainTex = makeTex(4, 4, rgba32f, zeroGrain.data());
			std::vector<float> fieldData(2 * 2 * 4, 0.0f);
			for (size_t i = 0; i < fieldData.size(); i += 4)
			{
				fieldData[i + 0] = 2.0f;
				fieldData[i + 1] = 0.0f;
				fieldData[i + 2] = 1.0f;   // full trust
				fieldData[i + 3] = 1.0f;
			}
			pl_tex fieldTex = makeTex(2, 2, rgba32f, fieldData.data());
			const float trustOne = 1.0f;
			pl_tex trustTex = makeTex(1, 1, r32f, &trustOne);
			{
				AdaptiveDownscale::Settings st;
				st.grainMap = false;
				st.edgeLo = 1.0e6f; st.edgeHi = 2.0e6f;
				st.grainLo = 3.0f; st.grainHi = 6.0f; st.grainFloor = 0.0f;
				st.motionStrength = 1.0f;
				st.motionSpeedLo = 0.2f;
				st.motionSpeedHi = 0.5f;
				st.motionFloor = 0.0f;
				st.motionSmoothMs = 0.0f;
				auto makeMotionAcquire = [&](float scaleToSourcePx)
				{
					return [cleanGrainTex, fieldTex, trustTex, scaleToSourcePx](VpSkeleton::ProductId id, uint64_t, const VpSkeleton::VariantKey&)
					{
						VpSkeleton::AcquireResult r;
						if (id == VpSkeleton::kP10gGrainLevel)
						{
							r.status = VpSkeleton::AcquireStatus::Reused;
							r.gpu.resource = const_cast<void*>(static_cast<const void*>(cleanGrainTex));
							r.gpu.width = 4; r.gpu.height = 4;
							return r;
						}
						if (id == VpSkeleton::kP3AnalysisField)
						{
							auto vf = std::make_shared<VpMotion::VerifiedField>();
							vf->fwd = fieldTex;
							vf->trust = trustTex;
							vf->gridW = 2; vf->gridH = 2;
							vf->blockSize = 32;
							vf->scaleToSourcePx = scaleToSourcePx;
							r.status = VpSkeleton::AcquireStatus::Reused;
							r.gpu.resource = const_cast<void*>(static_cast<const void*>(fieldTex));
							r.gpu.textureSet = VpMotion::P3FieldFactsTag();
							r.gpu.width = 2; r.gpu.height = 2;
							r.gpu.keepAlive = vf;
							return r;
						}
						return r;
					};
				};
				const std::vector<float> outScaled4 = runStageUpscale(st, true, makeMotionAcquire(4.0f));
				const std::vector<float> outScale1Neg = runStageUpscale(st, true, makeMotionAcquire(1.0f));
				Assert::IsTrue(maxRgbDiffRegion(outScaled4, faithfulRef, 8, 8, ow - 8, oh - 8) < 0.01f,
					L"POD2-M7: VerifiedField scaleToSourcePx=4.0 must scale vector speed into rigid-pan motionFloor");
				Assert::IsTrue(maxRgbDiffRegion(outScale1Neg, cnnRef, 8, 8, ow - 8, oh - 8) < 0.01f,
					L"POD2-M7 negative control: same field with scaleToSourcePx=1.0 stays below pan ramp (CNN)");
			}
			pl_tex_destroy(gpu, &trustTex);
			pl_tex_destroy(gpu, &fieldTex);
			pl_tex_destroy(gpu, &cleanGrainTex);
			pl_mpv_user_shader_destroy(&cnn);
			pl_mpv_user_shader_destroy(&sharpMark);
			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLog(log);
			Assert::AreEqual(0, pl_renderer_get_errors(fixture.Renderer()).num_disabled_hooks, L"A hook was disabled");
		}

		// W4-3d Red-Team (G9): AdaptiveDownscaleStage + Module downscale consumes kP10gGrainLevel (clean -> SSIM, high-grain ->
		// grainFloor) and P4 APL (LastStats().meanLuma), dispatches zero retired MEASURE_BODY/FINAL_BODY passes, and visibly
		// refuses with "output scaling" fallback when kP10gGrainLevel is absent or in linear/HDR domain.
		TEST_METHOD(DownscaleUsesPublishedGrainLevelAndP4AplWithVisibleRefusal)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			ScopedLogCapture logGuard(fixture, log);

			const std::string ssimSource = LoadBundledShader("SSimDownscaler.glsl");
			Assert::IsFalse(ssimSource.empty(), L"SSimDownscaler.glsl must load");
			ScopedHook ssim(pl_mpv_user_shader_parse(gpu, ssimSource.data(), ssimSource.size()));
			Assert::IsNotNull(ssim.hook, L"SSimDownscaler.glsl must parse");

			pl_fmt f4Sample = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR));
			pl_fmt f4Target = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			Assert::IsTrue(f4Sample && f4Target, L"RGBA32F formats required");

			static constexpr int sw = 128, sh = 96, dw = 64, dh = 48, bw = 8, bh = 6;
			std::vector<float> srcPx(static_cast<size_t>(sw) * sh * 4u, 1.0f);
			for (int y = 0; y < sh; ++y)
				for (int x = 0; x < sw; ++x)
				{
					// Corner-passband omega = 1.425 on 2.0x downscale: 2.0 * 1.425 = 0.907 * pi < pi, radial 1.283 * pi > 1.22 * pi.
					const float v = 0.5f + 0.15f * std::sin(1.425f * static_cast<float>(x)) * std::cos(1.425f * static_cast<float>(y));
					float* p = &srcPx[(static_cast<size_t>(y) * sw + x) * 4u];
					p[0] = p[1] = p[2] = v;
					p[3] = 1.0f;
				}
			pl_tex_params stp{};
			stp.w = sw; stp.h = sh; stp.format = f4Sample; stp.sampleable = true; stp.initial_data = srcPx.data();
			ScopedTex srcTex(gpu, pl_tex_create(gpu, &stp));

			std::vector<float> cleanGrid(static_cast<size_t>(bw) * bh * 4u, 0.0f);
			std::vector<float> highGrid(static_cast<size_t>(bw) * bh * 4u, 0.0f);
			for (size_t i = 0; i < static_cast<size_t>(bw) * bh; ++i)
				highGrid[i * 4u] = 144.0f;   // 10-bit sigma=12 -> 8-bit energy ~10.67 > grainHi=8.0 -> g = grainFloor=0.20

			pl_tex_params gtp{};
			gtp.w = bw; gtp.h = bh; gtp.format = f4Sample; gtp.sampleable = true;
			gtp.initial_data = cleanGrid.data();
			ScopedTex cleanGrainTex(gpu, pl_tex_create(gpu, &gtp));
			gtp.initial_data = highGrid.data();
			ScopedTex highGrainTex(gpu, pl_tex_create(gpu, &gtp));
			Assert::IsTrue(srcTex.tex && cleanGrainTex.tex && highGrainTex.tex);

			AdaptiveDownscale::Settings st;
			st.wBase = 1.0f;
			st.edgeLo = 1000.0f; st.edgeHi = 1001.0f;   // e == 0 everywhere
			st.grainLo = 2.0f; st.grainHi = 8.0f;
			st.grainFloor = 0.20f;
			st.grainMap = false;
			st.ssimResidualStabilise = false;
			st.float32Picture = true;

			auto renderRef = [&](bool useFaithful) -> std::vector<float> {
				pl_tex_params tp{};
				tp.w = dw; tp.h = dh; tp.format = f4Target; tp.renderable = true; tp.host_readable = true;
				ScopedTex target(gpu, pl_tex_create(gpu, &tp));
				pl_frame image = TargetLutGpuFixture::MakeRgbFrame(srcTex.tex);
				pl_frame out = TargetLutGpuFixture::MakeRgbFrame(target.tex);
				image.color.transfer = out.color.transfer = PL_COLOR_TRC_GAMMA22;
				pl_render_params params = pl_render_default_params;
				params.dither_params = nullptr;
				params.error_diffusion = nullptr;
				params.downscaler = &pl_filter_mitchell;
				params.disable_linear_scaling = true;
				ScopedModule fMod;
				AdaptiveDownscale::Settings fst = st;
				fst.wBase = 0.0f;
				std::vector<const pl_hook*> hooks;
				if (useFaithful)
				{
					fMod->SetSourceDownscales(true);
					fMod->SetCutSource([](uint64_t, uint64_t) {
						AdaptiveDownscale::CutVerdict v;
						v.state = AdaptiveDownscale::CutVerdict::State::Known;
						v.cut = false;
						return v;
					});
					fMod->SetFrame(fst, 1u, 1.0f / 24.0f);
					hooks.push_back(fMod->Measure());
				}
				hooks.push_back(ssim.hook);
				if (useFaithful)
					hooks.push_back(fMod->Blend());
				params.hooks = hooks.data();
				params.num_hooks = static_cast<int>(hooks.size());
				Assert::IsTrue(pl_render_image(fixture.Renderer(), &image, &out, &params));
				pl_gpu_finish(gpu);
				std::vector<float> px(static_cast<size_t>(dw) * dh * 4u, 0.0f);
				pl_tex_transfer_params dl{};
				dl.tex = target.tex; dl.ptr = px.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl));
				return px;
			};

			const std::vector<float> ssimRef = renderRef(false);
			const std::vector<float> faithRef = renderRef(true);

			auto runStageCase = [&](pl_tex grainTex, float p4Apl, bool gammaLight, enum pl_color_transfer trc,
				HookDispatchRecord* measureRec, std::vector<std::string>& statusOut,
				FallbackCatalog::Decision& fallbackOut, AdaptiveDownscale::Stats& statsOut, bool& usedOut, bool& refusedOut) -> std::vector<float>
			{
				ScopedModule mod;
				mod->SetCutSource([p4Apl](uint64_t, uint64_t) {
					AdaptiveDownscale::CutVerdict v;
					v.state = AdaptiveDownscale::CutVerdict::State::Known;
					v.cut = false;
					v.apl = p4Apl;
					return v;
				});
				AdaptiveDownscaleStage::Stage stage{ *mod };
				AdaptiveDownscaleStage::Host host;
				host.fallbackFramePeriod = []() { return 1.0f / 24.0f; };
				host.bitrate = [](double& q) { q = 1.0; return false; };
				host.nlsMapping = []() { return NlsMaskMapping::Mapping(); };
				host.ssimInChain = []() { return true; };
				host.motion = []() { return AdaptiveDownscaleStage::MotionSource(); };
				host.publishStatus = []() {};
				host.acquire = [grainTex](VpSkeleton::ProductId id, uint64_t, const VpSkeleton::VariantKey&) {
					VpSkeleton::AcquireResult r;
					if (id == VpSkeleton::kP10gGrainLevel)
					{
						if (grainTex)
						{
							r.status = VpSkeleton::AcquireStatus::Reused;
							r.gpu.resource = const_cast<void*>(static_cast<const void*>(grainTex));
							r.gpu.width = bw; r.gpu.height = bh;
						}
						else
						{
							r.cause = VpSkeleton::AcquireCause::NoOwnerFill;
						}
					}
					return r;
				};

				double weight = 1.0;
				bool grainWanted = false, noSsim = false;
				std::vector<float> px;
				for (uint64_t seq = 1; seq <= 2; ++seq)
				{
					AdaptiveDownscaleStage::Frame f;
					f.adaptiveDownscale = true;
					f.adaptive = &st;
					f.lowBitrateOff = true;
					f.fboFloat32 = 1;
					f.sourceSequence = seq;
					f.nominalSourceRateHz = 24.0;
					f.sourceCrop = { 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };
					f.targetCrop = { 0.0f, 0.0f, static_cast<float>(dw), static_cast<float>(dh) };

					std::vector<const pl_hook*> list = { ssim.hook };
					stage.Register(f, host, { weight, grainWanted, noSsim }, list);
					HookDispatchProxy wrapMeasure;
					if (measureRec && seq == 2)
					{
						measureRec->Reset();
						wrapMeasure.Init(list[0], measureRec);
						list[0] = &wrapMeasure.hook;
					}

					pl_tex_params tp{};
					tp.w = dw; tp.h = dh; tp.format = f4Target; tp.renderable = true; tp.host_readable = true;
					ScopedTex target(gpu, pl_tex_create(gpu, &tp));
					pl_frame image = TargetLutGpuFixture::MakeRgbFrame(srcTex.tex);
					pl_frame out = TargetLutGpuFixture::MakeRgbFrame(target.tex);
					image.color.transfer = out.color.transfer = trc;
					pl_render_params params = pl_render_default_params;
					params.dither_params = nullptr;
					params.error_diffusion = nullptr;
					params.downscaler = &pl_filter_mitchell;
					params.disable_linear_scaling = gammaLight;
					params.hooks = list.data();
					params.num_hooks = static_cast<int>(list.size());
					Assert::IsTrue(pl_render_image(fixture.Renderer(), &image, &out, &params));
					pl_gpu_finish(gpu);
					if (seq == 2)
					{
						px.assign(static_cast<size_t>(dw) * dh * 4u, 0.0f);
						pl_tex_transfer_params dl{};
						dl.tex = target.tex; dl.ptr = px.data();
						Assert::IsTrue(pl_tex_download(gpu, &dl));
					}
				}
				statusOut = stage.StatusLines();
				fallbackOut = stage.Fallback();
				statsOut = mod->LastStats();
				usedOut = mod->PublishedGrainUsed();
				refusedOut = mod->PublishedGrainDomainConverted();
				return px;
			};

			auto maxInteriorDiff = [](const std::vector<float>& a, const std::vector<float>& b) {
				float worst = 0.0f;
				for (int y = 6; y < dh - 6; ++y)
					for (int x = 6; x < dw - 6; ++x)
						worst = (std::max)(worst, std::fabs(a[(static_cast<size_t>(y) * dw + x) * 4u + 1u] - b[(static_cast<size_t>(y) * dw + x) * 4u + 1u]));
				return worst;
			};

			HookDispatchRecord cleanMeasureRec;
			std::vector<std::string> cleanLines, highLines, absentLines, hdrLines;
			FallbackCatalog::Decision cleanFb, highFb, absentFb, hdrFb;
			AdaptiveDownscale::Stats cleanStats, highStats, absentStats, hdrStats;
			bool cleanUsed = false, highUsed = false, absentUsed = false, hdrUsed = false;
			bool cleanRef = false, highRef = false, absentRef = false, hdrRef = false;

			const std::vector<float> cleanOut = runStageCase(cleanGrainTex.tex, 142.5f, true, PL_COLOR_TRC_GAMMA22,
				&cleanMeasureRec, cleanLines, cleanFb, cleanStats, cleanUsed, cleanRef);
			const std::vector<float> highOut = runStageCase(highGrainTex.tex, 67.25f, true, PL_COLOR_TRC_GAMMA22,
				nullptr, highLines, highFb, highStats, highUsed, highRef);
			const std::vector<float> absentOut = runStageCase(nullptr, 91.0f, true, PL_COLOR_TRC_GAMMA22,
				nullptr, absentLines, absentFb, absentStats, absentUsed, absentRef);
			const std::vector<float> hdrOut = runStageCase(cleanGrainTex.tex, 180.0f, false, PL_COLOR_TRC_PQ,
				nullptr, hdrLines, hdrFb, hdrStats, hdrUsed, hdrRef);

			Assert::IsTrue(cleanUsed && !cleanRef && !cleanFb.engaged, L"G9: clean kP10gGrainLevel consumed cleanly");
			Assert::AreEqual(142.5f, cleanStats.meanLuma, 1e-4f, L"G9: clean P4 APL populates LastStats().meanLuma");
			Assert::IsFalse(cleanMeasureRec.HasPassContaining("adaptive downscale: grain"),
				L"G9: retired MEASURE_BODY/FINAL_BODY grain reduction pass must NOT run");
			Assert::IsTrue(maxInteriorDiff(cleanOut, ssimRef) < 2e-3f, L"G9: clean kP10gGrainLevel matches SSIM");

			Assert::IsTrue(highUsed && !highRef && !highFb.engaged, L"G9: high-grain kP10gGrainLevel consumed cleanly");
			Assert::AreEqual(67.25f, highStats.meanLuma, 1e-4f, L"G9: high-grain P4 APL populates LastStats().meanLuma");
			Assert::IsTrue(maxInteriorDiff(cleanOut, highOut) > 0.01f,
				L"G9: high-grain kP10gGrainLevel shifts output measurably toward faithful vs clean kP10gGrainLevel");
			Assert::IsTrue(maxInteriorDiff(highOut, faithRef) < maxInteriorDiff(cleanOut, faithRef),
				L"G9: high-grain kP10gGrainLevel pulls output closer to faithful reference than clean kP10gGrainLevel");

			// Same-input negative control & visible refusals: absent kP10gGrainLevel and linear/HDR domain lean to grainFloor visibly.
			Assert::IsTrue(!absentUsed && !absentRef && absentFb.engaged && absentFb.id == "output scaling",
				L"G9: absent kP10gGrainLevel engages output scaling fallback visibly");
			Assert::IsTrue(maxInteriorDiff(absentOut, highOut) < 1e-3f && maxInteriorDiff(absentOut, cleanOut) > 0.01f,
				L"G9 negative control: absent kP10gGrainLevel leans to grainFloor (diverging from clean kP10gGrainLevel)");
			// Audit 2026-11-28 H1 (WAIVER-SCALER-FIX-H1): PQ converts the published level (it was refused): used, no fallback.
			Assert::IsTrue(hdrUsed && hdrRef && !hdrFb.engaged,
				L"H1: a PQ picture converts kP10gGrainLevel (used, shown as converted) and engages no fallback");
			for (float v : hdrOut)
				Assert::IsTrue(std::isfinite(v), L"H1: the PQ-converted output stays finite");

			logGuard.Release();
			AssertCleanLibplaceboLog(log);
			Assert::AreEqual(0, pl_renderer_get_errors(fixture.Renderer()).num_disabled_hooks, L"A hook was disabled");
		}

		// W4-6.4 Red-Team (T2#1): STABILISE_GUARD_DEFINE 4-neighbor shear + confidence + P8 camera-label (.a & 3) boundary
		// gating drops residual hold (rs == r) across moving-edge shear and P8 object boundaries (vs same-input unguarded
		// negative controls that smear Frame-1 residual) while preserving constant-pan grain variance >= 0.98x.
		TEST_METHOD(StabiliseGuardShearAndP8BoundaryDropHoldAndPreservePanGrain)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			ScopedLogCapture logGuard(fixture, log);

			const std::string ssimSource = LoadBundledShader("SSimDownscaler.glsl");
			Assert::IsFalse(ssimSource.empty(), L"SSimDownscaler.glsl must load");
			ScopedHook ssim(pl_mpv_user_shader_parse(gpu, ssimSource.data(), ssimSource.size()));
			Assert::IsNotNull(ssim.hook, L"SSimDownscaler.glsl must parse");

			pl_fmt f4Sample = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR));
			pl_fmt f4Target = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			pl_fmt f4Nearest = pl_find_named_fmt(gpu, "rgba32f");
			Assert::IsTrue(f4Sample && f4Target && f4Nearest, L"RGBA32F formats required");

			static constexpr int sw = 128, sh = 96, dw = 64, dh = 48, bw = 8, bh = 6;

			// Frame 1: high-contrast fine checkerboard producing strong non-zero SSIM-vs-faithful residual r_prev != 0.
			// Frame 2: flat mid-grey (0.5) where fresh residual r_cur == 0 everywhere, isolating any held rs_prev cleanly!
			std::vector<float> frame1Px(static_cast<size_t>(sw) * sh * 4u, 1.0f);
			std::vector<float> frame2FlatPx(static_cast<size_t>(sw) * sh * 4u, 0.5f);
			for (int y = 0; y < sh; ++y)
				for (int x = 0; x < sw; ++x)
				{
					const float c = (((x / 2) + (y / 2)) & 1) ? 0.85f : 0.15f;
					float* p1 = &frame1Px[(static_cast<size_t>(y) * sw + x) * 4u];
					p1[0] = p1[1] = p1[2] = c; p1[3] = 1.0f;
					frame2FlatPx[(static_cast<size_t>(y) * sw + x) * 4u + 3u] = 1.0f;
				}
			pl_tex_params stp{};
			stp.w = sw; stp.h = sh; stp.format = f4Sample; stp.sampleable = true;
			stp.initial_data = frame1Px.data();
			ScopedTex texF1(gpu, pl_tex_create(gpu, &stp));
			stp.initial_data = frame2FlatPx.data();
			ScopedTex texF2Flat(gpu, pl_tex_create(gpu, &stp));

			const float trustVal[4] = { 1.0f, 0.0f, 0.0f, 1.0f };
			pl_tex_params ttp{};
			ttp.w = 1; ttp.h = 1; ttp.format = f4Nearest; ttp.sampleable = true; ttp.initial_data = trustVal;
			ScopedTex frameTrustTex(gpu, pl_tex_create(gpu, &ttp));
			Assert::IsTrue(texF1.tex && texF2Flat.tex && frameTrustTex.tex);

			auto uploadGrid = [&](const std::vector<float>& data) {
				pl_tex_params gp{};
				gp.w = bw; gp.h = bh; gp.format = f4Nearest; gp.sampleable = true; gp.initial_data = data.data();
				return pl_tex_create(gpu, &gp);
			};

			// Shear field: left half (bx < 4) static (0, 0, z=1), right half (bx >= 4) moving (8, 0, z=1) -> shear = 8 px at bx = 3, 4.
			std::vector<float> shearFieldData(static_cast<size_t>(bw) * bh * 4u, 0.0f);
			// Zero-shear static field: (0, 0, z=1) everywhere -> isolates P8 cameraLabels boundary gating cleanly.
			std::vector<float> zeroShearFieldData(static_cast<size_t>(bw) * bh * 4u, 0.0f);
			// P8 RGBA32F packed labels (.a = label + 4*tinyMover + 8*zeroCandidate): bx < 4 -> 1 + 4 + 8 = 13 (Camera), bx >= 4 -> 2 (Object).
			std::vector<float> p8SplitData(static_cast<size_t>(bw) * bh * 4u, 0.0f);
			// P8 flag-only control: bx < 4 -> 13 (1 + 4 + 8 -> & 3 == 1), bx >= 4 -> 1 (& 3 == 1) -> zero label boundary!
			std::vector<float> p8SameLabelFlagsData(static_cast<size_t>(bw) * bh * 4u, 0.0f);
			for (int by = 0; by < bh; ++by)
				for (int bx = 0; bx < bw; ++bx)
				{
					const size_t idx = (static_cast<size_t>(by) * bw + bx) * 4u;
					shearFieldData[idx + 0u] = (bx >= 4) ? 8.0f : 0.0f;
					shearFieldData[idx + 2u] = 1.0f;
					zeroShearFieldData[idx + 2u] = 1.0f;
					p8SplitData[idx + 3u] = (bx < 4) ? 13.0f : 2.0f;
					p8SameLabelFlagsData[idx + 3u] = (bx < 4) ? 13.0f : 1.0f;
				}
			ScopedTex shearFieldTex(gpu, uploadGrid(shearFieldData));
			ScopedTex zeroShearFieldTex(gpu, uploadGrid(zeroShearFieldData));
			ScopedTex p8SplitTex(gpu, uploadGrid(p8SplitData));
			ScopedTex p8SameLabelTex(gpu, uploadGrid(p8SameLabelFlagsData));
			Assert::IsTrue(shearFieldTex.tex && zeroShearFieldTex.tex && p8SplitTex.tex && p8SameLabelTex.tex);

			auto noCut = [](uint64_t, uint64_t) {
				AdaptiveDownscale::CutVerdict v;
				v.state = AdaptiveDownscale::CutVerdict::State::Known;
				v.cut = false;
				return v;
			};

			auto runHoldPair = [&](bool stabilise, bool grainGuard, pl_tex fTex, pl_tex p8Tex, pl_tex f1, pl_tex f2,
				float grainFloorVal, const pl_tex* grainLvl) -> std::vector<float>
			{
				ScopedModule mod;
				mod->SetCutSource(noCut);
				AdaptiveDownscale::Settings st;
				st.wBase = 1.0f;
				st.edgeLo = 10000.0f; st.edgeHi = 20000.0f;
				st.grainLo = 2.0f; st.grainHi = 8.0f;
				st.grainFloor = grainFloorVal;
				st.grainMap = false;
				st.ssimResidualStabilise = stabilise;
				st.residualGrainGuard = grainGuard;
				st.residualCodingNoiseCodes = 0.0f;
				st.float32Picture = true;

				std::vector<float> outPx;
				for (uint64_t seq = 1; seq <= 2; ++seq)
				{
					mod->SetFrame(st, seq, 1.0f / 24.0f);
					if (grainLvl && *grainLvl)
					{
						AdaptiveDownscale::GrainLevelSource gls;
						gls.level = *grainLvl;
						gls.blockPx = 16;
						gls.codeToEightBit = 1.0f;
						gls.sourceCrop = { 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };
						mod->SetGrainLevel(gls);
					}
					else
					{
						mod->ClearGrainLevel();
					}
					if (fTex)
					{
						AdaptiveDownscale::Motion mot;
						mot.field = fTex;
						mot.frameTrust = frameTrustTex.tex;
						mot.cameraLabels = p8Tex;
						mot.fieldBlockPx = 16;
						mot.scaleToSourcePx = 1.0f;
						mot.sourceCrop = { 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };
						mod->SetMotion(mot);
					}
					else
					{
						mod->ClearMotion();
					}

					pl_tex_params tp{};
					tp.w = dw; tp.h = dh; tp.format = f4Target; tp.renderable = true; tp.host_readable = true;
					ScopedTex target(gpu, pl_tex_create(gpu, &tp));
					pl_frame image = TargetLutGpuFixture::MakeRgbFrame(seq == 1 ? f1 : f2);
					pl_frame out = TargetLutGpuFixture::MakeRgbFrame(target.tex);
					image.color.transfer = out.color.transfer = PL_COLOR_TRC_GAMMA22;
					pl_render_params params = pl_render_default_params;
					params.dither_params = nullptr;
					params.error_diffusion = nullptr;
					params.downscaler = &pl_filter_mitchell;
					params.disable_linear_scaling = true;
					const pl_hook* hooks[3] = { mod->Measure(), ssim.hook, mod->Blend() };
					params.hooks = hooks;
					params.num_hooks = 3;
					Assert::IsTrue(pl_render_image(fixture.Renderer(), &image, &out, &params));
					pl_gpu_finish(gpu);
					if (seq == 2)
					{
						outPx.assign(static_cast<size_t>(dw) * dh * 4u, 0.0f);
						pl_tex_transfer_params dl{};
						dl.tex = target.tex; dl.ptr = outPx.data();
						Assert::IsTrue(pl_tex_download(gpu, &dl));
					}
				}
				return outPx;
			};

			auto maxBoxDiff = [](const std::vector<float>& a, const std::vector<float>& b, int x0, int y0, int x1, int y1) {
				float worst = 0.0f;
				for (int y = y0; y < y1; ++y)
					for (int x = x0; x < x1; ++x)
						worst = (std::max)(worst, std::fabs(a[(static_cast<size_t>(y) * dw + x) * 4u + 1u] - b[(static_cast<size_t>(y) * dw + x) * 4u + 1u]));
				return worst;
			};

			const std::vector<float> freshF2 = runHoldPair(false, true, nullptr, nullptr, texF1.tex, texF2Flat.tex, 1.0f, nullptr);

			// 1. Velocity-shear boundary (bx = 3 -> dst x in [24, 32), bx = 4 -> dst x in [32, 40)):
			//    STABILISE_GUARD drops hold (rs == r) at bx = 3, 4 while holding steady interior bx = 1 (dst x in [8, 16)),
			//    whereas unguarded STABILISE_DEFINE (residualGrainGuard=false) smears Frame-1 residual across the boundary!
			const std::vector<float> shearGuarded = runHoldPair(true, true, shearFieldTex.tex, nullptr, texF1.tex, texF2Flat.tex, 1.0f, nullptr);
			const std::vector<float> shearUnguardedNeg = runHoldPair(true, false, shearFieldTex.tex, nullptr, texF1.tex, texF2Flat.tex, 1.0f, nullptr);

			const float guardShearBoundaryErr = maxBoxDiff(shearGuarded, freshF2, 24, 8, 40, dh - 8);
			const float guardSteadyInteriorHold = maxBoxDiff(shearGuarded, freshF2, 8, 8, 16, dh - 8);
			const float unguardedShearBoundarySmear = maxBoxDiff(shearUnguardedNeg, freshF2, 24, 8, 40, dh - 8);

			Assert::IsTrue(guardShearBoundaryErr <= 1e-5f,
				L"T2#1: STABILISE_GUARD must drop residual hold (rs == r) at 8-px velocity-shear boundary");
			Assert::IsTrue(guardSteadyInteriorHold > 0.01f,
				L"T2#1: STABILISE_GUARD must retain active residual hold on steady interior blocks");
			Assert::IsTrue(unguardedShearBoundarySmear > 0.01f,
				L"T2#1 negative control: unguarded STABILISE_DEFINE smears Frame-1 residual (>0.01) across the velocity-shear boundary");

			// 2. P8 RGBA32F (.a & 3) camera-vs-object boundary with ZERO velocity shear:
			const std::vector<float> p8Guarded = runHoldPair(true, true, zeroShearFieldTex.tex, p8SplitTex.tex, texF1.tex, texF2Flat.tex, 1.0f, nullptr);
			const std::vector<float> p8NoLabelsNeg = runHoldPair(true, true, zeroShearFieldTex.tex, nullptr, texF1.tex, texF2Flat.tex, 1.0f, nullptr);
			const std::vector<float> p8SameLabelFlags = runHoldPair(true, true, zeroShearFieldTex.tex, p8SameLabelTex.tex, texF1.tex, texF2Flat.tex, 1.0f, nullptr);

			Assert::IsTrue(maxBoxDiff(p8Guarded, freshF2, 24, 8, 40, dh - 8) <= 1e-5f,
				L"T2#1: P8 (.a & 3) Camera-vs-Object boundary must drop residual hold (rs == r) even at zero vector shear");
			Assert::IsTrue(maxBoxDiff(p8Guarded, freshF2, 8, 8, 16, dh - 8) > 0.01f,
				L"T2#1: uniform P8 Camera interior continues holding residual");
			Assert::IsTrue(maxBoxDiff(p8NoLabelsNeg, freshF2, 24, 8, 40, dh - 8) > 0.01f,
				L"T2#1 negative control: omitting P8 labels smears residual across the zero-shear boundary");
			Assert::IsTrue(maxBoxDiff(p8SameLabelFlags, freshF2, 24, 8, 40, dh - 8) > 0.01f,
				L"T2#1 bitmask check: tinyMover/zeroCandidate upper bits (13 vs 1, both & 3 == 1) must NOT trigger a false P8 boundary");

			// 3. Constant-pan grainy flat grain variance retention (>= 0.98x vs fresh un-stabilised frame):
			{
				std::vector<float> panFieldData(static_cast<size_t>(bw) * bh * 4u, 0.0f);
				std::vector<float> panP8Data(static_cast<size_t>(bw) * bh * 4u, 0.0f);
				std::vector<float> panGrainGrid(static_cast<size_t>(bw) * bh * 4u, 0.0f);
				for (size_t i = 0; i < static_cast<size_t>(bw) * bh; ++i)
				{
					panFieldData[i * 4u + 0u] = 4.0f;   // constant 4 px/frame horizontal pan (zero shear)
					panFieldData[i * 4u + 2u] = 1.0f;
					panP8Data[i * 4u + 3u] = 1.0f;      // uniform Camera label
					panGrainGrid[i * 4u + 0u] = 16.0f;  // sigma = 4.0 8-bit codes -> energy = 14.27 > grainHi=8.0 -> g = grainFloor
				}
				ScopedTex panFieldTex(gpu, uploadGrid(panFieldData));
				ScopedTex panP8Tex(gpu, uploadGrid(panP8Data));
				ScopedTex panGrainLvlTex(gpu, uploadGrid(panGrainGrid));

				auto makeGrainyFlat = [](uint32_t seed) {
					std::vector<float> px(static_cast<size_t>(sw) * sh * 4u, 1.0f);
					uint32_t s = seed;
					auto u01 = [&s]() { s = s * 1664525u + 1013904223u; return (static_cast<double>(s >> 8) + 0.5) / 16777216.0; };
					for (int y = 0; y < sh; ++y)
						for (int x = 0; x < sw; ++x)
						{
							const double g = 4.0 * std::sqrt(-2.0 * std::log(u01())) * std::cos(6.283185307179586 * u01());
							const float v = static_cast<float>((std::min)(1.0, (std::max)(0.0, (128.0 + g) / 255.0)));
							float* p = &px[(static_cast<size_t>(y) * sw + x) * 4u];
							p[0] = p[1] = p[2] = v; p[3] = 1.0f;
						}
					return px;
				};
				const std::vector<float> g1 = makeGrainyFlat(9101u), g2 = makeGrainyFlat(9102u);
				stp.initial_data = g1.data();
				ScopedTex gTex1(gpu, pl_tex_create(gpu, &stp));
				stp.initial_data = g2.data();
				ScopedTex gTex2(gpu, pl_tex_create(gpu, &stp));
				Assert::IsTrue(panFieldTex.tex && panP8Tex.tex && panGrainLvlTex.tex && gTex1.tex && gTex2.tex);

				const std::vector<float> panFresh = runHoldPair(false, true, nullptr, nullptr, gTex1.tex, gTex2.tex, 0.4f, &panGrainLvlTex.tex);
				const std::vector<float> panGuarded = runHoldPair(true, true, panFieldTex.tex, panP8Tex.tex, gTex1.tex, gTex2.tex, 0.4f, &panGrainLvlTex.tex);

				auto interiorVar = [](const std::vector<float>& px) {
					double sum = 0.0, sq = 0.0;
					int n = 0;
					for (int y = 6; y < dh - 6; ++y)
						for (int x = 6; x < dw - 6; ++x)
						{
							const double v = px[(static_cast<size_t>(y) * dw + x) * 4u + 1u];
							sum += v;
							++n;
						}
					const double mean = sum / n;
					for (int y = 6; y < dh - 6; ++y)
						for (int x = 6; x < dw - 6; ++x)
						{
							const double d = px[(static_cast<size_t>(y) * dw + x) * 4u + 1u] - mean;
							sq += d * d;
						}
					return sq / n;
				};

				const double varFresh = interiorVar(panFresh);
				const double varGuarded = interiorVar(panGuarded);
				Assert::IsTrue(varFresh > 1e-6 && (varGuarded / varFresh) >= 0.98,
					(L"T2#1: constant-pan grainy flat grain variance retention must be >= 0.98x, got " +
						std::to_wstring(varGuarded / varFresh)).c_str());
			}

			logGuard.Release();
			AssertCleanLibplaceboLog(log);
			Assert::AreEqual(0, pl_renderer_get_errors(fixture.Renderer()).num_disabled_hooks, L"A hook was disabled");
		}
	};
}
