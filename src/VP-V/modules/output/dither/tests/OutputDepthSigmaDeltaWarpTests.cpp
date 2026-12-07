// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Wave A T-A5 Independent Red Team GPU (WARP + Hardware) tests for Output-Depth Auto-Match
// (Blueprint 3 Section 3.5 #7 & #8).
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/modules/colour/VpvRenderParameters.h>
#include <VP-V/modules/output/dither/CustomHookChain.h>
#include <VP-V/modules/output/dither/HdmiLinkDepthQuery.h>
#include <VP-V/modules/output/dither/OutputDepthPolicy.h>
#include <VP-V/modules/output/dither/SigmaDeltaDomain.h>
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>
#include <VP-V/tests/support/HardwarePrerequisites.h>

#include <libplacebo/d3d11.h>
#include <libplacebo/renderer.h>
#include <libplacebo/shaders/custom.h>

#include <algorithm>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <set>
#include <sstream>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace OutputDepthSigmaDeltaWarpTestsNs
{
	using OutputDepthPolicy::CachedLinkDepthQuery;
	using OutputDepthPolicy::ILinkDepthBackend;
	using OutputDepthPolicy::LinkDepthQueryStatus;
	using OutputDepthPolicy::LinkDepthResult;
	using OutputDepthPolicy::MapNvBpcToBits;
	using OutputDepthPolicy::NvBpcCode;
	using OutputDepthPolicy::NvapiLinkDepthBackend;
	using OutputDepthPolicy::OutputDepthDecision;
	using OutputDepthPolicy::OutputDepthMode;
	using OutputDepthPolicy::Resolve;

	namespace
	{
		class FixedLinkDepthBackend final : public ILinkDepthBackend
		{
		public:
			explicit FixedLinkDepthBackend(NvBpcCode bpc) : bpc_(bpc) {}

			LinkDepthResult QueryLinkDepth(HMONITOR) override
			{
				LinkDepthResult r;
				r.status = LinkDepthQueryStatus::Ok;
				r.rawNvBpc = static_cast<int>(bpc_);
				r.linkBpc = MapNvBpcToBits(bpc_);
				r.nvapiStatus = 0;
				r.displayName = "\\\\.\\DISPLAY1";
				return r;
			}

		private:
			NvBpcCode bpc_;
		};

		std::string LoadBundledShaderFromSourceTree(const char* fileName)
		{
			std::string dir = __FILE__;
			for (int level = 0; level < 10; ++level)
			{
				const size_t sep = dir.find_last_of("\\/");
				if (sep == std::string::npos)
					break;
				dir.resize(sep);
				const std::string candidate = dir + "\\shaders\\" + fileName;
				std::ifstream input(candidate, std::ios::binary);
				if (input.is_open())
				{
					return std::string{
						std::istreambuf_iterator<char>(input),
						std::istreambuf_iterator<char>()
					};
				}
			}
			return {};
		}

		bool IsLibplaceboSlowTimingNote(std::string line)
		{
			while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
				line.pop_back();
			static const std::string kSlow = "(slow!)";
			return line.compare(0, 6, "Spent ") == 0
				&& line.find(" ms ") != std::string::npos
				&& line.size() >= kSlow.size()
				&& line.compare(line.size() - kSlow.size(), kSlow.size(), kSlow) == 0;
		}

		void AssertCleanLibplaceboLog(const std::string& log, const std::string& context)
		{
			std::string remaining;
			std::istringstream lines(log);
			for (std::string entry; std::getline(lines, entry);)
			{
				if (!entry.empty() && !IsLibplaceboSlowTimingNote(entry))
					remaining += entry + "\n";
			}
			if (!remaining.empty())
			{
				const std::string msg = context + ": libplacebo logged warning/error: " + remaining;
				Assert::Fail(ExtendedRangeGpuProbe::ToWide(msg).c_str());
			}
		}

		class ScopedLibplaceboD3d11
		{
		public:
			ScopedLibplaceboD3d11() noexcept = default;
			ScopedLibplaceboD3d11(const ScopedLibplaceboD3d11&) = delete;
			ScopedLibplaceboD3d11& operator=(const ScopedLibplaceboD3d11&) = delete;
			ScopedLibplaceboD3d11(ScopedLibplaceboD3d11&&) = delete;
			ScopedLibplaceboD3d11& operator=(ScopedLibplaceboD3d11&&) = delete;

			~ScopedLibplaceboD3d11()
			{
				if (renderer_)
					pl_renderer_destroy(&renderer_);
				if (d3d11_)
					pl_d3d11_destroy(&d3d11_);
				if (log_)
					pl_log_destroy(&log_);
			}

			bool Create(std::string* capturedLog)
			{
				capturedLog_ = capturedLog;
				pl_log_params logParams{};
				logParams.log_level = PL_LOG_WARN;
				logParams.log_cb = &LogCallback;
				logParams.log_priv = this;
				log_ = pl_log_create(PL_API_VER, &logParams);
				if (!log_)
					return false;

				std::string deviceName;
				const pl_d3d11_params deviceParams = ExtendedRangeGpuProbe::TestDeviceParams(&deviceName);
				Logger::WriteMessage(("OutputDepthSigmaDeltaWarpTests GPU: " + deviceName + "\n").c_str());
				d3d11_ = pl_d3d11_create(log_, &deviceParams);
				if (!d3d11_)
					return false;

				renderer_ = pl_renderer_create(log_, d3d11_->gpu);
				return renderer_ != nullptr;
			}

			pl_gpu PlGpu() const noexcept { return d3d11_ ? d3d11_->gpu : nullptr; }
			pl_renderer Renderer() const noexcept { return renderer_; }

		private:
			static void LogCallback(void* priv, enum pl_log_level level, const char* msg)
			{
				auto* self = static_cast<ScopedLibplaceboD3d11*>(priv);
				if (self && self->capturedLog_ && msg && level <= PL_LOG_WARN)
				{
					*self->capturedLog_ += msg;
					self->capturedLog_->push_back('\n');
				}
			}

			pl_log log_ = nullptr;
			pl_d3d11 d3d11_ = nullptr;
			pl_renderer renderer_ = nullptr;
			std::string* capturedLog_ = nullptr;
		};

		class ScopedPlTex
		{
		public:
			ScopedPlTex(pl_gpu gpu, pl_tex tex) noexcept : gpu_(gpu), tex_(tex) {}
			ScopedPlTex(const ScopedPlTex&) = delete;
			ScopedPlTex& operator=(const ScopedPlTex&) = delete;
			ScopedPlTex(ScopedPlTex&&) = delete;
			ScopedPlTex& operator=(ScopedPlTex&&) = delete;

			~ScopedPlTex()
			{
				if (gpu_ && tex_)
					pl_tex_destroy(gpu_, &tex_);
			}

			pl_tex Get() const noexcept { return tex_; }

		private:
			pl_gpu gpu_ = nullptr;
			pl_tex tex_ = nullptr;
		};

		class ScopedHModule
		{
		public:
			explicit ScopedHModule(HMODULE module = nullptr) noexcept : module_(module) {}
			ScopedHModule(const ScopedHModule&) = delete;
			ScopedHModule& operator=(const ScopedHModule&) = delete;
			ScopedHModule(ScopedHModule&&) = delete;
			ScopedHModule& operator=(ScopedHModule&&) = delete;

			~ScopedHModule()
			{
				if (module_)
					FreeLibrary(module_);
			}

			HMODULE Get() const noexcept { return module_; }

		private:
			HMODULE module_ = nullptr;
		};

		template <typename T>
		class ScopedComPtr
		{
		public:
			ScopedComPtr() noexcept = default;
			ScopedComPtr(const ScopedComPtr&) = delete;
			ScopedComPtr& operator=(const ScopedComPtr&) = delete;
			ScopedComPtr(ScopedComPtr&&) = delete;
			ScopedComPtr& operator=(ScopedComPtr&&) = delete;

			~ScopedComPtr()
			{
				Reset();
			}

			void Reset() noexcept
			{
				if (ptr_)
				{
					ptr_->Release();
					ptr_ = nullptr;
				}
			}

			T** Put() noexcept
			{
				Reset();
				return &ptr_;
			}

			T* Get() const noexcept { return ptr_; }
			T* operator->() const noexcept { return ptr_; }
			explicit operator bool() const noexcept { return ptr_ != nullptr; }

		private:
			T* ptr_ = nullptr;
		};

		struct DxgiAttachedMonitors
		{
			HMONITOR nvidiaMonitor = nullptr;
			HMONITOR nonNvidiaMonitor = nullptr;
			bool hasNvidiaAdapter = false;
		};

		DxgiAttachedMonitors EnumerateAttachedDxgiMonitors()
		{
			DxgiAttachedMonitors found;
			ScopedHModule dxgi(LoadLibraryW(L"dxgi.dll"));
			if (!dxgi.Get())
				return found;

			using CreateFactoryFn = HRESULT(WINAPI*)(REFIID, void**);
			const auto createFactory = reinterpret_cast<CreateFactoryFn>(
				GetProcAddress(dxgi.Get(), "CreateDXGIFactory1"));
			if (!createFactory)
				return found;

			ScopedComPtr<IDXGIFactory1> factory;
			if (FAILED(createFactory(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(factory.Put()))) || !factory)
				return found;

			for (UINT adapterIndex = 0;; ++adapterIndex)
			{
				ScopedComPtr<IDXGIAdapter1> adapter;
				if (factory->EnumAdapters1(adapterIndex, adapter.Put()) == DXGI_ERROR_NOT_FOUND || !adapter)
					break;

				DXGI_ADAPTER_DESC1 adapterDesc{};
				if (FAILED(adapter->GetDesc1(&adapterDesc)))
					continue;
				if ((adapterDesc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0)
					continue;

				const bool isNvidia = (adapterDesc.VendorId == 0x10DE);
				if (isNvidia)
					found.hasNvidiaAdapter = true;

				for (UINT outputIndex = 0;; ++outputIndex)
				{
					ScopedComPtr<IDXGIOutput> output;
					if (adapter->EnumOutputs(outputIndex, output.Put()) == DXGI_ERROR_NOT_FOUND || !output)
						break;

					DXGI_OUTPUT_DESC outputDesc{};
					if (FAILED(output->GetDesc(&outputDesc)))
						continue;
					if (!outputDesc.AttachedToDesktop || outputDesc.Monitor == nullptr)
						continue;

					if (isNvidia)
					{
						if (!found.nvidiaMonitor)
							found.nvidiaMonitor = outputDesc.Monitor;
					}
					else
					{
						if (!found.nonNvidiaMonitor)
							found.nonNvidiaMonitor = outputDesc.Monitor;
					}
				}
			}

			return found;
		}

		pl_fmt FindHostReadableRgb10A2(pl_gpu gpu)
		{
			const auto caps = static_cast<enum pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE);
			for (int i = 0; i < gpu->num_formats; ++i)
			{
				pl_fmt f = gpu->formats[i];
				if (f->type == PL_FMT_UNORM
					&& f->num_components == 4
					&& f->component_depth[0] == 10
					&& f->texel_size == 4
					&& (f->caps & caps) == caps
					&& f->host_bits[0] == 10)
				{
					return f;
				}
			}
			return nullptr;
		}

		pl_frame BuildRgbPlFrame(pl_tex tex, pl_color_levels levels)
		{
			pl_frame frame{};
			frame.num_planes = 1;
			frame.planes[0].texture = tex;
			frame.planes[0].components = 4;
			frame.planes[0].component_mapping[0] = 0;
			frame.planes[0].component_mapping[1] = 1;
			frame.planes[0].component_mapping[2] = 2;
			frame.planes[0].component_mapping[3] = 3;
			frame.repr.sys = PL_COLOR_SYSTEM_RGB;
			frame.repr.levels = levels;
			frame.color.primaries = PL_COLOR_PRIM_BT_709;
			frame.color.transfer = PL_COLOR_TRC_SRGB;
			return frame;
		}

		struct GradientRenderResult
		{
			std::vector<std::vector<uint32_t>> frames;
		};

		GradientRenderResult RenderTenBitGradientWithSigmaDelta(
			ScopedLibplaceboD3d11& ctx,
			pl_tex sourceTex,
			pl_tex targetTex,
			int width,
			int height,
			const pl_color_repr& targetRepr,
			int numFrames)
		{
			const SigmaDeltaDomain::Domain domain = SigmaDeltaDomain::FromTarget(targetRepr);
			Assert::IsTrue(domain.supported, L"Target domain must be supported by SigmaDeltaDomain");

			pl_gpu gpu = ctx.PlGpu();
			CustomHookChain::Chain chain({
				[](const std::string& file, std::string& source, std::string& reason)
				{
					source = LoadBundledShaderFromSourceTree(file.c_str());
					reason = "bundled shader not found";
					return !source.empty();
				},
				[gpu](const std::string& source) -> const pl_hook*
				{
					return pl_mpv_user_shader_parse(gpu, source.data(), source.size());
				},
				[](const pl_hook*& hook) { pl_mpv_user_shader_destroy(&hook); }
			});

			ConfiguredShaderRule sigma;
			sigma.name = "sigma_delta";
			sigma.filename = "Temporal sigma-delta.glsl";
			sigma.parameters = {
				{ "enabled", "1" },
				{ "levels_full", domain.full ? "1" : "0" },
				{ "swapchain_bits", std::to_string(domain.sample) },
				{ "color_bits", std::to_string(domain.color) },
				{ "noise_amplitude", "0.15" },
#if defined(PL_RENDER_PARAMS_OUTPUT_FBO_FLOAT32)
				{ "output_float32", "1" },
#else
				{ "output_float32", "0" },
#endif
			};
			chain.Configure({ sigma });

			CustomHookChain::TemplateValues templates;
			templates.outputWidth = templates.sourceWidth = width;
			templates.outputHeight = templates.sourceHeight = height;
			chain.Ensure(templates);

			std::vector<const pl_hook*> hooks;
			chain.Collect(false, hooks);
			Assert::AreEqual(size_t{ 1 }, hooks.size(), L"libplacebo rejected Temporal sigma-delta.glsl");

			// Mirror OutputFinishSegment::PrepareDither parameter binding from SigmaDeltaDomain::FromTarget.
			Assert::IsTrue(CustomHookChain::SetHookParameter(hooks[0], "levels_full", domain.full ? 1.0 : 0.0));
			Assert::IsTrue(CustomHookChain::SetHookParameter(hooks[0], "swapchain_bits", static_cast<double>(domain.sample)));
			Assert::IsTrue(CustomHookChain::SetHookParameter(hooks[0], "color_bits", static_cast<double>(domain.color)));

			pl_frame image = BuildRgbPlFrame(sourceTex, PL_COLOR_LEVELS_FULL);
			pl_frame output = BuildRgbPlFrame(targetTex, targetRepr.levels);
			output.repr = targetRepr;

			pl_render_params params = pl_render_fast_params;
			params.dither_params = nullptr;
			params.error_diffusion = nullptr;
#if defined(PL_RENDER_PARAMS_OUTPUT_FBO_FLOAT32)
			params.output_fbo_float32 = true;
#endif
			params.hooks = hooks.data();
			params.num_hooks = static_cast<int>(hooks.size());

			GradientRenderResult result;
			result.frames.resize(static_cast<size_t>(numFrames));
			for (int f = 0; f < numFrames; ++f)
			{
				Assert::IsTrue(pl_render_image(ctx.Renderer(), &image, &output, &params),
					L"pl_render_image failed during sigma-delta gradient render");
				pl_gpu_finish(gpu);

				std::vector<uint32_t> pixels(static_cast<size_t>(width) * height, 0u);
				pl_tex_transfer_params download{};
				download.tex = targetTex;
				download.ptr = pixels.data();
				Assert::IsTrue(pl_tex_download(gpu, &download), L"pl_tex_download failed");
				result.frames[static_cast<size_t>(f)] = std::move(pixels);
			}
			return result;
		}
	}

	TEST_CLASS(OutputDepthSigmaDeltaWarpTests)
	{
	public:
		// Blueprint 3.5 #7: Real libplacebo 10-bit surface + Temporal sigma-delta.glsl.
		// Verifies BOTH limited range (PL_COLOR_LEVELS_LIMITED, [64..940]) and full range
		// (PL_COLOR_LEVELS_FULL, [0..1020]): applying OutputDepthPolicy::Resolve(Auto, 8-bit link,
		// 10-bit swapchain) + ApplyResolvedOutputDepth quantises every rendered pixel strictly onto
		// the 8-bit lattice (* 4 via bit_shift == 2) matching SigmaDeltaDomain::Limits(8, full).
		// Negative control: exact same 10-bit gradient without auto-match populates hundreds
		// of intermediate 10-bit codes off the 8-bit lattice (code % 4 != 0).
		BEGIN_TEST_METHOD_ATTRIBUTE(SigmaDeltaQuantisesToMatched8BitOn10BitSurface)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SigmaDeltaQuantisesToMatched8BitOn10BitSurface)
		{
			std::string log;
			ScopedLibplaceboD3d11 ctx;
			Assert::IsTrue(ctx.Create(&log), L"Could not create libplacebo D3D11 test device");
			pl_gpu gpu = ctx.PlGpu();

			pl_fmt sourceFmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32, PL_FMT_CAP_SAMPLEABLE);
			pl_fmt targetFmt = FindHostReadableRgb10A2(gpu);
			Assert::IsNotNull(sourceFmt, L"No RGBA32F source format available");
			Assert::IsNotNull(targetFmt, L"No host-readable RGB10A2 target format available");

			// 512x16 continuous greyscale gradient spanning [0.0, 1.0]: densely visits
			// intermediate 10-bit codes strictly between adjacent 8-bit lattice steps (* 4)
			// in both limited range ([64..940], step ~1.714) and full range ([0..1023], step ~2.002).
			constexpr int kWidth = 512;
			constexpr int kHeight = 16;
			constexpr int kRefreshes = 4;

			std::vector<float> sourcePixels(static_cast<size_t>(kWidth) * kHeight * 4u, 0.0f);
			for (int y = 0; y < kHeight; ++y)
			{
				for (int x = 0; x < kWidth; ++x)
				{
					const float v = static_cast<float>(x) / static_cast<float>(kWidth - 1);
					const size_t idx = (static_cast<size_t>(y) * kWidth + x) * 4u;
					sourcePixels[idx + 0] = v;
					sourcePixels[idx + 1] = v;
					sourcePixels[idx + 2] = v;
					sourcePixels[idx + 3] = 1.0f;
				}
			}

			pl_tex_params sp{};
			sp.w = kWidth;
			sp.h = kHeight;
			sp.format = sourceFmt;
			sp.sampleable = true;
			sp.initial_data = sourcePixels.data();
			ScopedPlTex sourceTex(gpu, pl_tex_create(gpu, &sp));
			Assert::IsNotNull(sourceTex.Get(), L"Failed to create RGBA32F gradient source texture");

			pl_tex_params tp{};
			tp.w = kWidth;
			tp.h = kHeight;
			tp.format = targetFmt;
			tp.renderable = true;
			tp.host_readable = true;
			ScopedPlTex targetTex(gpu, pl_tex_create(gpu, &tp));
			Assert::IsNotNull(targetTex.Get(), L"Failed to create RGB10A2 target texture");

			FixedLinkDepthBackend fake8BitLink(NvBpcCode::Bpc8);
			CachedLinkDepthQuery cachedQuery(&fake8BitLink);
			const LinkDepthResult link = cachedQuery.Query(reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(0x8008)));
			const OutputDepthDecision decision = Resolve(OutputDepthMode::Auto, link, 10, false);
			Assert::AreEqual(8, decision.effectiveColorDepth, L"Auto must resolve to 8-bit on 8-bit HDMI link");
			Assert::IsTrue(decision.autoMatched);

			for (const bool fullRange : { false, true })
			{
				const pl_color_levels levels = fullRange ? PL_COLOR_LEVELS_FULL : PL_COLOR_LEVELS_LIMITED;
				const std::wstring rangeLabel = fullRange ? L"[full]" : L"[limited]";

				// 1. Auto-matched 8-bit path: OutputDepthPolicy::Resolve -> ApplyResolvedOutputDepth -> SigmaDeltaDomain.
				pl_color_repr matchedRepr{};
				matchedRepr.sys = PL_COLOR_SYSTEM_RGB;
				matchedRepr.levels = levels;
				matchedRepr.bits.sample_depth = 10;
				matchedRepr.bits.color_depth = 10;
				matchedRepr.bits.bit_shift = 0;
				Vpv::RenderParameters::ApplyResolvedOutputDepth(decision.effectiveColorDepth, matchedRepr);
				Assert::AreEqual(8, matchedRepr.bits.color_depth);
				Assert::AreEqual(2, matchedRepr.bits.bit_shift);

				const GradientRenderResult matched = RenderTenBitGradientWithSigmaDelta(
					ctx, sourceTex.Get(), targetTex.Get(), kWidth, kHeight, matchedRepr, kRefreshes);

				const SigmaDeltaDomain::CodeLimits limits8 = SigmaDeltaDomain::Limits(8, fullRange);
				int offLatticeSamples = 0;
				int outOfRangeSamples = 0;
				std::set<int> matchedDistinctCodes;
				int minMatchedCode = 1024;
				int maxMatchedCode = -1;

				for (const std::vector<uint32_t>& frame : matched.frames)
				{
					for (const uint32_t px : frame)
					{
						const int channels[3] = {
							static_cast<int>(px & 1023u),
							static_cast<int>((px >> 10) & 1023u),
							static_cast<int>((px >> 20) & 1023u),
						};
						for (const int code10 : channels)
						{
							if ((code10 % 4) != 0)
								++offLatticeSamples;
							const int code8 = code10 / 4;
							if (code8 < static_cast<int>(limits8.min) || code8 > static_cast<int>(limits8.max))
								++outOfRangeSamples;
							matchedDistinctCodes.insert(code10);
							minMatchedCode = (std::min)(minMatchedCode, code10);
							maxMatchedCode = (std::max)(maxMatchedCode, code10);
						}
					}
				}

				Assert::AreEqual(0, offLatticeSamples,
					(rangeLabel + L" Auto-matched 8-bit sigma-delta on 10-bit surface must emit ONLY 8-bit lattice codes (multiples of 4)").c_str());
				Assert::AreEqual(0, outOfRangeSamples,
					(rangeLabel + L" All emitted 8-bit codes must stay strictly within SigmaDeltaDomain::Limits(8, full)").c_str());
				Assert::AreEqual(fullRange ? 0 : 64, minMatchedCode,
					(rangeLabel + L" Black endpoint must land on expected 8-bit lattice code").c_str());
				Assert::AreEqual(fullRange ? 1020 : 940, maxMatchedCode,
					(rangeLabel + L" White endpoint must land on expected 8-bit lattice code").c_str());
				const size_t minExpectedDistinct = fullRange ? 240u : 200u;
				const size_t maxExpectedDistinct = fullRange ? 256u : 220u;
				Assert::IsTrue(matchedDistinctCodes.size() >= minExpectedDistinct,
					(rangeLabel + L" Gradient must span across the 8-bit lattice (non-degenerate output)").c_str());
				Assert::IsTrue(matchedDistinctCodes.size() <= maxExpectedDistinct,
					(rangeLabel + L" Emitted distinct codes must not exceed the 8-bit lattice cardinality").c_str());

				// 2. In-test negative control (Rule 3): exact same gradient source texture, target texture,
				// and sigma-delta shader WITHOUT auto-match (unmatched 10-bit swapchain, color_depth == 10).
				pl_color_repr unmatchedRepr{};
				unmatchedRepr.sys = PL_COLOR_SYSTEM_RGB;
				unmatchedRepr.levels = levels;
				unmatchedRepr.bits.sample_depth = 10;
				unmatchedRepr.bits.color_depth = 10;
				unmatchedRepr.bits.bit_shift = 0;

				const GradientRenderResult unmatched = RenderTenBitGradientWithSigmaDelta(
					ctx, sourceTex.Get(), targetTex.Get(), kWidth, kHeight, unmatchedRepr, 2);

				const SigmaDeltaDomain::CodeLimits limits10 = SigmaDeltaDomain::Limits(10, fullRange);
				int unmatchedOffLatticeSamples = 0;
				int unmatchedOutOfRangeSamples = 0;
				std::set<int> unmatchedDistinctCodes;
				std::set<int> unmatchedOffLatticeCodes;

				for (const std::vector<uint32_t>& frame : unmatched.frames)
				{
					for (const uint32_t px : frame)
					{
						const int channels[3] = {
							static_cast<int>(px & 1023u),
							static_cast<int>((px >> 10) & 1023u),
							static_cast<int>((px >> 20) & 1023u),
						};
						for (const int code10 : channels)
						{
							if ((code10 % 4) != 0)
							{
								++unmatchedOffLatticeSamples;
								unmatchedOffLatticeCodes.insert(code10);
							}
							if (code10 < static_cast<int>(limits10.min) || code10 > static_cast<int>(limits10.max))
								++unmatchedOutOfRangeSamples;
							unmatchedDistinctCodes.insert(code10);
						}
					}
				}

				Assert::AreEqual(0, unmatchedOutOfRangeSamples,
					(rangeLabel + L" Negative control 10-bit codes must stay within SigmaDeltaDomain::Limits(10, full)").c_str());
				Assert::IsTrue(unmatchedOffLatticeSamples > 0,
					(rangeLabel + L" Negative control: unmatched 10-bit surface MUST populate intermediate codes off the 8-bit lattice").c_str());
				Assert::IsTrue(unmatchedOffLatticeCodes.size() >= 250u,
					(rangeLabel + L" Negative control: expected >= 250 distinct off-lattice 10-bit codes on the gradient, got "
						+ std::to_wstring(unmatchedOffLatticeCodes.size())).c_str());
				Assert::IsTrue(unmatchedDistinctCodes.size() > matchedDistinctCodes.size(),
					(rangeLabel + L" Negative control: unmatched 10-bit render must produce strictly more distinct codes than 8-bit lattice").c_str());

				Logger::WriteMessage(("SigmaDeltaQuantisesToMatched8BitOn10BitSurface["
					+ std::string(fullRange ? "full" : "limited") + "]: matched distinct="
					+ std::to_string(matchedDistinctCodes.size())
					+ " (offLattice=" + std::to_string(offLatticeSamples)
					+ "), unmatched distinct=" + std::to_string(unmatchedDistinctCodes.size())
					+ " (offLatticeDistinct=" + std::to_string(unmatchedOffLatticeCodes.size()) + ")\n").c_str());
			}

			AssertCleanLibplaceboLog(log, "SigmaDeltaQuantisesToMatched8BitOn10BitSurface");
		}
	};

	TEST_CLASS(OutputDepthNvapiHardwareTests)
	{
	public:
		// Blueprint 3.5 #8: Real NVAPI query on NVIDIA hardware (Optimus / dual-GPU safe).
		// Dedicated GpuHardware lane: requires VP_TEST_GPU=hardware (never runs on CPU/WARP CI).
		BEGIN_TEST_METHOD_ATTRIBUTE(RealNvapiQuerySucceedsOnNvidiaDisplay)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(RealNvapiQuerySucceedsOnNvidiaDisplay)
		{
			if (!HardwarePrerequisites::RequireOrSkip(
				HardwarePrerequisites::Kind::Gpu,
				"RealNvapiQuerySucceedsOnNvidiaDisplay",
				ExtendedRangeGpuProbe::OnHardwareGpu(),
				"needs VP_TEST_GPU=hardware (real NVIDIA display output)"))
			{
				return;
			}

			const DxgiAttachedMonitors monitors = EnumerateAttachedDxgiMonitors();

			NvapiLinkDepthBackend backend;
			Assert::IsFalse(backend.IsInitialized(), L"NvapiLinkDepthBackend must initialize lazily on first query");

			// In-test negative control (Rule 3): invalid null HMONITOR on the exact same real backend
			// must fail visibly with InvalidMonitor (proves backend does not fabricate Ok / BPC).
			const LinkDepthResult invalidResult = backend.QueryLinkDepth(nullptr);
			Assert::AreEqual(static_cast<int>(LinkDepthQueryStatus::InvalidMonitor),
				static_cast<int>(invalidResult.status),
				L"Negative control: null HMONITOR must return InvalidMonitor");
			Assert::IsFalse(invalidResult.HasValidLinkDepth());
			Assert::AreEqual(0, invalidResult.linkBpc);
			Assert::IsFalse(invalidResult.errorDetail.empty(),
				L"Negative control: InvalidMonitor must populate diagnostic errorDetail");

			auto formatDiag = [](const LinkDepthResult& r)
			{
				return "status=" + std::string(OutputDepthPolicy::ToString(r.status))
					+ " linkBpc=" + std::to_string(r.linkBpc)
					+ " rawNvBpc=" + std::to_string(r.rawNvBpc)
					+ " nvapiStatus=" + std::to_string(r.nvapiStatus)
					+ " display=" + r.displayName
					+ " detail=" + r.errorDetail;
			};

			if (monitors.nvidiaMonitor != nullptr)
			{
				// Attached NVIDIA output: query that NVIDIA HMONITOR via CachedLinkDepthQuery.
				CachedLinkDepthQuery cached(&backend);
				const LinkDepthResult result = cached.Query(monitors.nvidiaMonitor);
				const std::string diag = formatDiag(result);
				Logger::WriteMessage(("RealNvapiQuerySucceedsOnNvidiaDisplay[attached-nvidia]: " + diag + "\n").c_str());

				Assert::AreEqual(static_cast<int>(LinkDepthQueryStatus::Ok), static_cast<int>(result.status),
					ExtendedRangeGpuProbe::ToWide("Real NVAPI query failed on attached NVIDIA monitor: " + diag).c_str());
				Assert::IsTrue(result.HasValidLinkDepth(),
					ExtendedRangeGpuProbe::ToWide("Real NVAPI query returned invalid depth: " + diag).c_str());
				Assert::IsTrue(
					result.linkBpc == 6 || result.linkBpc == 8 || result.linkBpc == 10
						|| result.linkBpc == 12 || result.linkBpc == 16,
					ExtendedRangeGpuProbe::ToWide("Real NVAPI linkBpc expected in {6, 8, 10, 12, 16}: " + diag).c_str());
				Assert::IsFalse(result.displayName.empty(),
					L"Real NVAPI query must populate non-empty GDI displayName");
				Assert::IsTrue(backend.IsInitialized(),
					L"Successful NVAPI query must leave backend initialized until Shutdown()");

				// Steady-state cached hit on the real NVIDIA monitor executes 0 additional NVAPI calls.
				const LinkDepthResult second = cached.Query(monitors.nvidiaMonitor);
				Assert::AreEqual(result.linkBpc, second.linkBpc);
				Assert::AreEqual(result.displayName, second.displayName);
				Assert::AreEqual(uint64_t{ 1 }, cached.BackendQueryCount(),
					L"Second query on same attached NVIDIA HMONITOR must be served from cache");

				// Co-present non-NVIDIA monitor (Optimus / dual-GPU): real hardware negative control
				// asserting DeviceNotFound + visible swapchain fallback.
				if (monitors.nonNvidiaMonitor != nullptr)
				{
					const LinkDepthResult nonNvResult = backend.QueryLinkDepth(monitors.nonNvidiaMonitor);
					const std::string nonNvDiag = formatDiag(nonNvResult);
					Logger::WriteMessage(("RealNvapiQuerySucceedsOnNvidiaDisplay[co-present-non-nvidia]: " + nonNvDiag + "\n").c_str());
					Assert::AreEqual(static_cast<int>(LinkDepthQueryStatus::DeviceNotFound),
						static_cast<int>(nonNvResult.status),
						ExtendedRangeGpuProbe::ToWide("Co-present non-NVIDIA display must return DeviceNotFound: " + nonNvDiag).c_str());
					Assert::IsFalse(nonNvResult.HasValidLinkDepth());
					Assert::AreEqual(0, nonNvResult.linkBpc);
					Assert::IsFalse(nonNvResult.errorDetail.empty());

					const OutputDepthDecision fallback = Resolve(OutputDepthMode::Auto, nonNvResult, 10, false);
					Assert::AreEqual(10, fallback.effectiveColorDepth);
					Assert::IsFalse(fallback.autoMatched);
					Assert::IsTrue(fallback.hasQueryNotice);
					Assert::IsFalse(fallback.queryNotice.empty());
				}
			}
			else
			{
				// Headless Optimus dGPU (0 outputs attached to 0x10DE; e.g. laptop internal panel
				// driven by iGPU): verify real NVAPI returns clean DeviceNotFound and
				// OutputDepthPolicy::Resolve falls back visibly to swapchain depth without false failure.
				const HMONITOR primaryMonitor = monitors.nonNvidiaMonitor
					? monitors.nonNvidiaMonitor
					: MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
				Assert::IsNotNull(primaryMonitor, L"No attached desktop monitor found for headless Optimus fallback check");

				CachedLinkDepthQuery cached(&backend);
				const LinkDepthResult result = cached.Query(primaryMonitor);
				const std::string diag = formatDiag(result);
				Logger::WriteMessage(("RealNvapiQuerySucceedsOnNvidiaDisplay[headless-optimus]: " + diag + "\n").c_str());

				Assert::AreEqual(static_cast<int>(LinkDepthQueryStatus::DeviceNotFound),
					static_cast<int>(result.status),
					ExtendedRangeGpuProbe::ToWide("Non-NVIDIA primary display on headless Optimus host must return DeviceNotFound: " + diag).c_str());
				Assert::IsFalse(result.HasValidLinkDepth());
				Assert::AreEqual(0, result.linkBpc);
				Assert::IsFalse(result.displayName.empty(),
					L"Real monitor query must still populate GDI displayName on DeviceNotFound");
				Assert::IsFalse(result.errorDetail.empty(),
					L"DeviceNotFound must populate diagnostic errorDetail");

				const LinkDepthResult second = cached.Query(primaryMonitor);
				Assert::AreEqual(static_cast<int>(result.status), static_cast<int>(second.status));
				Assert::AreEqual(uint64_t{ 1 }, cached.BackendQueryCount(),
					L"Repeated query on same monitor must be served from cache");

				const OutputDepthDecision fallback = Resolve(OutputDepthMode::Auto, result, 10, false);
				Assert::AreEqual(10, fallback.effectiveColorDepth,
					L"Headless Optimus fallback must follow 10-bit swapchain");
				Assert::IsFalse(fallback.autoMatched);
				Assert::IsTrue(fallback.hasQueryNotice,
					L"Headless Optimus fallback must remain visible (hasQueryNotice == true)");
				Assert::IsFalse(fallback.queryNotice.empty());
			}

			// Clean NvAPI_Unload() + FreeLibrary() lifecycle.
			backend.Shutdown();
			Assert::IsFalse(backend.IsInitialized(), L"Shutdown() must cleanly unload NVAPI");
			backend.Shutdown();
			Assert::IsFalse(backend.IsInitialized(), L"Repeated Shutdown() must remain cleanly idempotent");
		}
	};
}
