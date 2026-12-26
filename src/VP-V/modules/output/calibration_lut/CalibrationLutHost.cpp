// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include <pch.h>
#include "CalibrationLutHost.h"

#include <DebugLog.h>

#include <libplacebo/d3d11.h>
#include <libplacebo/shaders/colorspace.h>

#include <atlbase.h>

#include <chrono>
#include <cstring>

namespace CalibrationLutHost
{
	void EndPatternsForTeardown(Adapter* adapter, std::atomic_bool& patternsActive, const PatternLifecycle& lifecycle)
	{
		if (adapter)
		{
			Calibration::PatternRequest offReq{};
			offReq.active = false;
			(void)adapter->SetPatterns(offReq, patternsActive, lifecycle);
			return;
		}
		if (patternsActive.exchange(false, std::memory_order_acq_rel))
		{
			if (lifecycle.beginQueueGeneration)
				lifecycle.beginQueueGeneration("calibration patterns ended");
			if (lifecycle.notifyQueue)
				lifecycle.notifyQueue();
			if (lifecycle.resumeDrive)
				lifecycle.resumeDrive();
			if (lifecycle.releasePatchFallback)
				lifecycle.releasePatchFallback();
		}
	}

	TakeOver TakeOverPresentation(const std::atomic_bool& patternsActive, const TakeOverEnv& env)
	{
		if (!IsTakingOver(patternsActive))
			return TakeOver::NotTaking;
		{
			std::lock_guard<std::mutex> queueGuard(env.queueMutex);
			if (env.stopRequested) return TakeOver::Stop;
		}
		bool presented = false;
		{
			std::lock_guard<std::mutex> renderGuard(env.renderMutex);
			presented = env.present();
		}
		if (!presented)
		{
			std::unique_lock<std::mutex> idle(env.queueMutex);
			env.queueChanged.wait_for(idle, std::chrono::milliseconds(20));
		}
		return TakeOver::Handled;
	}

	bool Adapter::SetPatterns(const Calibration::PatternRequest& request, std::atomic_bool& patternsActive,
		const PatternLifecycle& lifecycle)
	{
		std::lock_guard<std::mutex> lifecycleGuard(lifecycleMutex);
		if (request.active)
		{
			SetPattern(request);
			if (!patternsActive.load(std::memory_order_acquire))
			{
				const bool driveStopped = lifecycle.suspendDrive();
				ResetPatternLogs();
				patternsActive.store(true, std::memory_order_release);
				lifecycle.beginQueueGeneration("calibration patterns");
				DebugLog::Log("Calibration patterns: started (video paused, Dynamic Drive %s)",
					driveStopped ? "stopped at full light" : "not running");
			}
			lifecycle.notifyQueue();
			return true;
		}
		if (!patternsActive.exchange(false, std::memory_order_acq_rel))
			return true;
		EndPattern();
		lifecycle.beginQueueGeneration("calibration patterns ended");
		lifecycle.notifyQueue();
		lifecycle.resumeDrive();
		lifecycle.releasePatchFallback();
		DebugLog::Log("Calibration patterns: ended (video resumes)");
		return true;
	}

	bool Adapter::CollectOutputInfo(std::mutex& renderMutex, bool patternsActive,
		const std::function<OutputFacts()>& gather, Calibration::PatternOutputInfo& info)
	{
		// The format fields are render-thread state: read under renderMutex, which the loop releases
		// between refreshes; a cached copy answers when it stays busy.
		bool fresh = false;
		const int attempts = FreshOutputAttempts(patternsActive);
		for (int attempt = 0; attempt < attempts && !fresh; ++attempt)
		{
			std::unique_lock<std::mutex> guard(renderMutex, std::try_to_lock);
			if (!guard.owns_lock())
			{
				if (attempts > 1) Sleep(2);
				continue;
			}
			PublishOutputFacts(gather());
			fresh = true;
		}
		return FillOutputInfo(info, fresh);
	}

	// ---- output.calibration_lut: the VP stage ----------------------------------------------------

	namespace
	{
		bool HasNonIdentityShaperOut(const pl_custom_lut* lut)
		{
			if (!lut) return false;
			auto isNonIdentityMatrix = [](const pl_matrix3x3& mat) -> bool {
				bool anyNonZero = false;
				for (int r = 0; r < 3; ++r)
					for (int c = 0; c < 3; ++c)
						if (mat.m[r][c] != 0.0f) anyNonZero = true;
				if (!anyNonZero) return false;   // zero-initialized pl_matrix3x3 means no shaper in libplacebo
				for (int r = 0; r < 3; ++r)
					for (int c = 0; c < 3; ++c)
						if (std::fabs(mat.m[r][c] - (r == c ? 1.0f : 0.0f)) > 1e-6f)
							return true;
				return false;
			};
			return isNonIdentityMatrix(lut->shaper_in) || isNonIdentityMatrix(lut->shaper_out);
		}
	}

	FallbackCatalog::Decision Adapter::DomainFallbackDecision() const
	{
		return domainRefused
			? FallbackCatalog::Engaged("calibration LUT stage", domainRefusedReason)
			: FallbackCatalog::Released("calibration LUT stage");
	}

	TakeResult Adapter::TakeLut(const pl_custom_lut* lut, const StageFacts& facts, const std::string& path,
		std::string& status, enum pl_lut_type lutType)
	{
		TakeResult result;
		if (!lut)
		{
			domainRefused = false;
			domainRefusedReason.clear();
			stageLogged = false;
			stage.SetLut(nullptr);
			return result;
		}
		// R1 (calibration_lut_stage = vp): VP applies the LUT as its last colour hook, after the
		// LED compensation, instead of libplacebo's target LUT (which runs before VP's hooks).
		// The Original pathway keeps libplacebo's target LUT, as upstream did.
		const bool isAuto = !facts.configuredAuto ? false : (noteConfiguredOverride ? autoConfigured : facts.configuredAuto);
		noteConfiguredOverride = false;
		autoConfigured = isAuto;
		StageFacts effective = facts;   // CF1-FIN SHOULD A: auto keeps the VP stage only while a step wants it
		effective.configuredAuto = isAuto;
		effective.vpStageWanted = facts.vpStageWanted && AutoKeepsVpStage(isAuto, autoStepWants);
		const bool typeSupported = (lutType == PL_LUT_UNKNOWN || lutType == PL_LUT_NORMALIZED);
		const bool shaperOutUnsupported = HasNonIdentityShaperOut(lut);
		if (!typeSupported || shaperOutUnsupported)
		{
			effective.normalizedLutDomain = false;
			if (effective.vpStageWanted && !effective.originalPathway && effective.slotRuns && !stageFailed)
			{
				domainRefused = true;
				domainRefusedReason = !typeSupported
					? "non-normalized LUT domain kept on libplacebo target LUT"
					: "non-identity output shaper LUT kept on libplacebo target LUT";
			}
			else
			{
				domainRefused = false;
				domainRefusedReason.clear();
			}
		}
		else
		{
			domainRefused = false;
			domainRefusedReason.clear();
		}
		if (UseVpStage(effective, stageFailed))
		{
			stage.SetLut(lut);
			result.vpStage = true;
			result.statusChanged = VpStageStatus(status, FileName(path));
			if (!stageLogged)
			{
				if (autoConfigured && autoDynamicDrive)
					DebugLog::Log("display calibration LUT: applied by VP as its last colour hook (calibration_lut_stage auto, "
						"for Dynamic Drive's measurement; after the LED compensation)");
				else
					DebugLog::Log("display calibration LUT: applied by VP as its last colour hook (calibration_lut_stage vp; "
						"after the LED compensation)");
			}
			stageLogged = true;
			return result;
		}
		stage.SetLut(nullptr);
		if (stageLogged)
			DebugLog::Log("display calibration LUT: libplacebo target LUT (calibration_lut_stage libplacebo)");
		stageLogged = false;
		result.statusChanged = LibplaceboStageStatus(status);
		return result;
	}

	void Adapter::NoteSlopeFallbackLogged()
	{
		const pl_custom_lut* curLut = stage.Lut();
		if (curLut && !stageFailed && stage.ClampedBoundarySlopes() > 0 &&
			(curLut != boundaryLoggedLut || curLut->signature != boundaryLoggedSig))
		{
			boundaryLoggedLut = curLut;
			boundaryLoggedSig = curLut->signature;
			// VPV-FALLBACK lut_boundary_clamp: external .cube outer-cell white/black ceiling protection (input-table clamp, not a stage downgrade)
			DebugLog::Log("display calibration LUT: %dx%dx%d LUT has %zu non-positive outer-cell boundary slopes; BTB/WTW extrapolation clamps those boundaries flat to prevent inversion",
				curLut->size[0], curLut->size[1], curLut->size[2], stage.ClampedBoundarySlopes());
		}
		else if (!curLut)
		{
			boundaryLoggedLut = nullptr;
			boundaryLoggedSig = 0;
		}
		const bool active = curLut != nullptr && !stageFailed && stage.SlopeFallbackActive();
		if (!active)
		{
			slopeFallbackLogged = false;
			return;
		}
		if (!slopeFallbackLogged)
		{
			slopeFallbackLogged = true;
			DebugLog::Log("display calibration LUT: BTB/WTW carried at slope 1");
		}
	}

	const pl_hook* Adapter::HookForFrame()
	{
		NoteSlopeFallbackLogged();
		return stage.Lut() ? stage.Get() : nullptr;
	}

	FallbackCatalog::Decision Adapter::AfterRender(const pl_render_errors& errors)
	{
		// A disabled or failing hook reverts to libplacebo's target LUT for the rest of the
		// renderer instance, visibly (skeleton audit item 5).
		FallbackCatalog::Decision decision;
		decision.id = "calibration LUT";
		if (stageFailed || !stage.Lut())
		{
			NoteSlopeFallbackLogged();
			return decision;
		}
		bool disabled = stage.Failures() > 0;
		if (errors.disabled_hooks && stage.Get())
		{
			for (int i = 0; !disabled && i < errors.num_disabled_hooks; ++i)
				disabled = errors.disabled_hooks[i] == stage.Get()->signature;
		}
		if (!disabled)
		{
			NoteSlopeFallbackLogged();
			return decision;
		}
		stageFailed = true;
		NoteSlopeFallbackLogged();
		return FallbackCatalog::Engaged("calibration LUT",
			"the VP stage failed; libplacebo's target LUT (before the LED compensation)");
	}

	unsigned long long Adapter::SlopeFallbacks() const
	{
		return stage.SlopeFallbacks();
	}

	FallbackCatalog::Decision Adapter::SlopeFallbackDecision()
	{
		NoteSlopeFallbackLogged();
		const bool active = stage.Lut() != nullptr && !stageFailed && stage.SlopeFallbackActive();
		return CalibrationLutHost::SlopeFallbackDecision(active ? 1ull : 0ull);
	}

	FallbackCatalog::Decision Adapter::LutDropped(const std::string& path) const
	{
		return FallbackCatalog::CalibrationLutDropped(true, FileName(path));
	}

	bool Adapter::LutAttached(bool rendered, bool targetLutApplied) const
	{
		return CalibrationLutHost::LutAttached(rendered, targetLutApplied, stage.Lut() != nullptr && !stageFailed);
	}

	void Adapter::NoteLutFileVersion(const LibplaceboDisplayLut::FileVersion& version, uint64_t nowMs)
	{
		reload.NoteLoaded(version.available, version.fileBytes, version.fileWriteTime, nowMs);
	}

	std::string Adapter::LastCalibrationReloadNotice() const
	{
		std::lock_guard<std::mutex> lock(reloadNoticeMutex);
		return lastCalibrationReloadNotice;
	}

	bool Adapter::LutReloadDue(const std::string& path, bool enabled, uint64_t nowMs)
	{
		if (!path.empty() && enabled && reload.TakeCalibrationReload())
		{
			const std::string notice = std::string(ReloadPolicy::CalibrationReloadNotice()) + ": " + FileName(path);
			{
				std::lock_guard<std::mutex> lock(reloadNoticeMutex);
				lastCalibrationReloadNotice = notice;
			}
			DebugLog::Log("display calibration LUT: %s: file=%s", ReloadPolicy::CalibrationReloadNotice(), path.c_str());
			return true;
		}
		if (!reload.ProbeDue(!path.empty(), enabled, nowMs))
			return false;
		const LibplaceboDisplayLut::FileVersion observed = LibplaceboDisplayLut::ProbeFileVersion(path);
		if (!reload.Changed(observed.available, observed.fileBytes, observed.fileWriteTime))
			return false;
		DebugLog::Log(
			"display calibration LUT file changed in place: file=%s; validating transactional reload",
			path.c_str());
		return true;
	}

	void Adapter::DropPatchTexture(pl_gpu gpu)
	{
		if (patchTexture && gpu && gpu == patchOwner)
			pl_tex_destroy(gpu, &patchTexture);
		patchTexture = nullptr;
		patchOwner = nullptr;
	}

	void Adapter::ReleaseGpu(pl_gpu gpu)
	{
		DropPatchTexture(gpu);
		stage.Release(gpu);   // R1: the VP calibration stage's LUT texture
		slopeFallbackLogged = false;
		stageFailed = false;
		stageLogged = false;
		boundaryLoggedLut = nullptr;
		boundaryLoggedSig = 0;
	}

	// ---- automatic calibration: patterns (docs/calibration/AUTO-CALIBRATION.md) -------------------
	//
	// The patch the render loop presents instead of video, as raw codes written to the backbuffer.
	// No libplacebo pass runs for it, so the sigma-delta, dither, LUT, tone / gamut mapping and every
	// hook are bypassed for the patch only; the swapchain, its DXGI colour space and HDR signalling
	// stay as they are.

	void Adapter::SetPattern(const Calibration::PatternRequest& request)
	{
		std::lock_guard<std::mutex> guard(patternMutex);
		pattern = request;
	}

	void Adapter::EndPattern()
	{
		std::lock_guard<std::mutex> guard(patternMutex);
		pattern.active = false;
	}

	void Adapter::ResetPatternLogs()
	{
		windowFallbackLogged.store(false, std::memory_order_release);
		failureLogged.store(false, std::memory_order_release);
	}

	// Tests (PatternReadback): the filled backbuffer's centre and corner pixels.
	void Adapter::ReadBack(const Surface& surface, ID3D11Texture2D* backbuffer, uint64_t generation)
	{
		std::vector<uint32_t> pixels;
		D3D11_TEXTURE2D_DESC desc{};
		std::string error = "no reader";
		if (!surface.readR10 || !surface.readR10(backbuffer, pixels, desc, error) ||
			desc.Width == 0 || desc.Height == 0 ||
			pixels.size() < static_cast<size_t>(desc.Height) * static_cast<size_t>(desc.Width))
		{
			DebugLog::Log("Calibration patterns: readback unavailable (%s)", error.c_str());
			return;
		}
		const DXGI_FORMAT rbFmt = desc.Format != DXGI_FORMAT_UNKNOWN ? desc.Format : surface.format;
		const uint32_t centre = pixels[static_cast<size_t>(desc.Height / 2) * desc.Width + desc.Width / 2];
		{
			std::lock_guard<std::mutex> guard(telemetryMutex);
			readbackFormat.store(static_cast<int>(rbFmt), std::memory_order_release);
			readbackCenter.store(centre, std::memory_order_release);
			readbackCorner.store(pixels[0], std::memory_order_release);
			readbackGeneration.store(generation, std::memory_order_release);
		}
		uint16_t centreRgb[3] = {}, cornerRgb[3] = {};
		UnpackReadbackPixel(rbFmt, centre, centreRgb);
		UnpackReadbackPixel(rbFmt, pixels[0], cornerRgb);
		DebugLog::Log("Calibration patterns: read back generation %llu (%ux%u): centre %u,%u,%u corner %u,%u,%u",
			static_cast<unsigned long long>(generation), desc.Width, desc.Height,
			centreRgb[0], centreRgb[1], centreRgb[2], cornerRgb[0], cornerRgb[1], cornerRgb[2]);
	}

	// Writes the patch into fbo: the background, then the window (a cleared texture of the same
	// format blitted 1:1, so the codes stay exact).
	bool Adapter::FillPattern(pl_gpu gpu, pl_tex fbo, DXGI_FORMAT format, const Calibration::PatternRequest& request,
		bool& windowFallback, std::string& why)
	{
		windowFallback = false;
		if (!fbo || !gpu) return false;
		const double maxValue = PatchMaxCode(format);
		if (!(maxValue > 0.0) || !fbo->params.renderable) return false;
		const float patch[4] = {
			static_cast<float>(request.patch[0] / maxValue), static_cast<float>(request.patch[1] / maxValue),
			static_cast<float>(request.patch[2] / maxValue), 1.0f };
		const float background[4] = {
			static_cast<float>(request.background[0] / maxValue), static_cast<float>(request.background[1] / maxValue),
			static_cast<float>(request.background[2] / maxValue), 1.0f };
		const int width = fbo->params.w, height = fbo->params.h;
		const Calibration::PixelRect rect = Calibration::PatchWindowRect(width, height, request.windowAreaPercent);
		const bool fullField = rect.left == 0 && rect.top == 0 && rect.right == width && rect.bottom == height;
		if (fullField)
		{
			pl_tex_clear(gpu, fbo, patch);
			return true;
		}
		bool windowed = fbo->params.blit_dst;
		if (!windowed)
			why = "the surface takes no blit";
		if (windowed && (!patchTexture || patchOwner != gpu || patchTexture->params.w != rect.Width() ||
			patchTexture->params.h != rect.Height() || patchTexture->params.format != fbo->params.format))
		{
			DropPatchTexture(gpu);
			pl_tex_params params{};
			params.w = rect.Width();
			params.h = rect.Height();
			params.format = fbo->params.format;
			params.renderable = true;
			params.blit_src = true;
			// pl_tex_clear requires blit_dst on the cleared texture. Without it libplacebo rejected the
			// clear ("Validation failed: dst->params.blit_dst"), the patch texture stayed zero and the
			// window read back code 0 instead of the patch (2026-11-01 gate, windowed mid-grey shot).
			params.blit_dst = true;
			patchTexture = pl_tex_create(gpu, &params);
			patchOwner = patchTexture ? gpu : nullptr;
			windowed = patchTexture != nullptr;
			if (!windowed)
				why = "the patch texture could not be created";
		}
		if (!windowed)
		{
			// The surface cannot take a blit: full field (exact codes still).
			windowFallback = true;
			if (!windowFallbackLogged.exchange(true, std::memory_order_acq_rel))
				DebugLog::Log("Calibration patterns: windowed patch unavailable on this surface (blit_dst=%d); full field shown",
					fbo->params.blit_dst ? 1 : 0);
			pl_tex_clear(gpu, fbo, patch);
			return true;
		}
		pl_tex_clear(gpu, fbo, background);
		pl_tex_clear(gpu, patchTexture, patch);
		pl_tex_blit_params blit{};
		blit.src = patchTexture;
		blit.dst = fbo;
		blit.src_rc.x0 = 0; blit.src_rc.y0 = 0; blit.src_rc.z0 = 0;
		blit.src_rc.x1 = rect.Width(); blit.src_rc.y1 = rect.Height(); blit.src_rc.z1 = 1;
		blit.dst_rc.x0 = rect.left; blit.dst_rc.y0 = rect.top; blit.dst_rc.z0 = 0;
		blit.dst_rc.x1 = rect.right; blit.dst_rc.y1 = rect.bottom; blit.dst_rc.z1 = 1;
		blit.sample_mode = PL_TEX_SAMPLE_NEAREST;
		pl_tex_blit(gpu, &blit);
		return true;
	}

	PresentResult Adapter::Present(const Surface& surface)
	{
		PresentResult result;
		result.patchWindow.id = "calibration patch";
		if (!surface.gpu || !surface.swapchain)
			return result;
		Calibration::PatternRequest request;
		{
			std::lock_guard<std::mutex> guard(patternMutex);
			request = pattern;
		}
		if (!request.active)
			return result;
		bool filled = false;
		bool presented = false;
		bool windowFallback = false;
		std::string why;
		uint32_t width = 0, height = 0;
		if (surface.vpOwned)
		{
			CComPtr<ID3D11Texture2D> backbuffer;
			if (FAILED(surface.vpOwned->GetBuffer(0, IID_PPV_ARGS(&backbuffer))) || !backbuffer)
				return result;
			pl_d3d11_wrap_params wrapParams{};
			wrapParams.tex = static_cast<ID3D11Resource*>(backbuffer.p);
			pl_tex targetTexture = pl_d3d11_wrap(surface.gpu, &wrapParams);
			if (targetTexture)
			{
				width = static_cast<uint32_t>(targetTexture->params.w);
				height = static_cast<uint32_t>(targetTexture->params.h);
				filled = FillPattern(surface.gpu, targetTexture, surface.format, request, windowFallback, why);
				pl_gpu_flush(surface.gpu);
				pl_tex_destroy(surface.gpu, &targetTexture);
				if (filled && (request.flags & Calibration::PatternReadback) &&
					readbackGeneration.load(std::memory_order_acquire) != request.generation)
					ReadBack(surface, backbuffer, request.generation);
			}
			backbuffer.Release();
			if (filled)
				presented = SUCCEEDED(surface.vpOwned->Present(1, 0));
		}
		else
		{
			struct pl_swapchain_frame frame{};
			if (!pl_swapchain_start_frame(surface.swapchain, &frame))
				return result;
			if (frame.fbo)
			{
				width = static_cast<uint32_t>(frame.fbo->params.w);
				height = static_cast<uint32_t>(frame.fbo->params.h);
			}
			filled = FillPattern(surface.gpu, frame.fbo, surface.format, request, windowFallback, why);
			if (filled && (request.flags & Calibration::PatternReadback) &&
				readbackGeneration.load(std::memory_order_acquire) != request.generation)
			{
				pl_gpu_flush(surface.gpu);
				CComPtr<ID3D11Texture2D> backbuffer;
				if (surface.swapchain)
				{
					CComPtr<IDXGISwapChain> chain;
					chain.Attach(pl_d3d11_swapchain_unwrap(surface.swapchain));
					if (chain)
						(void)chain->GetBuffer(0, IID_PPV_ARGS(&backbuffer));
				}
				ReadBack(surface, backbuffer, request.generation);
			}
			if (!filled)
			{
				struct pl_frame target{};
				pl_frame_from_swapchain(&target, &frame);
				const float black[] = { 0.0f, 0.0f, 0.0f };
				pl_frame_clear(surface.gpu, &target, black);
			}
			presented = pl_swapchain_submit_frame(surface.swapchain);
			if (presented)
				pl_swapchain_swap_buffers(surface.swapchain);
			presented = presented && filled;
		}
		if (!presented)
		{
			if (!failureLogged.exchange(true, std::memory_order_acq_rel))
				DebugLog::Log("Calibration patterns: present failed (filled=%d format=%d)", filled ? 1 : 0,
					static_cast<int>(surface.format));
			return result;
		}
		{
			std::lock_guard<std::mutex> guard(telemetryMutex);
			surfaceWidth.store(width, std::memory_order_release);
			surfaceHeight.store(height, std::memory_order_release);
			if (presentedGeneration.load(std::memory_order_acquire) != request.generation)
			{
				presentsOfGeneration.store(0, std::memory_order_release);
				presentedGeneration.store(request.generation, std::memory_order_release);
			}
			presentsOfGeneration.fetch_add(1, std::memory_order_acq_rel);
		}
		result.presented = true;
		// ADR-0001: a windowed patch shown full field is engaged under "Fallbacks engaged" (LCD/OLED
		// readings depend on the window size); the renderer releases it when the patterns end.
		if (windowFallback)
			result.patchWindow = FallbackCatalog::CalibrationPatchFullField(true, why);
		return result;
	}

	void Adapter::NoteToneCurve(const pl_color_space& source, const pl_color_space& target, const pl_color_map_params* map)
	{
		if (target.transfer != PL_COLOR_TRC_PQ)
			return;
		const pl_color_map_params* toneColorMap = map ? map : &pl_color_map_default_params;
		const uint64_t signature = LedDrive::RawTransferSignature(source, target, toneColorMap);
		if (signature == toneSignature)
			return;
		toneSignature = signature;
		const LedDrive::ToneCurveSamples samples = LedDrive::SampleToneCurve(source, target, toneColorMap);
		std::lock_guard<std::mutex> guard(toneMutex);
		tone = samples;
		sentHdr = target.hdr;
	}

	int Adapter::FreshOutputAttempts(bool patternsActive) const
	{
		uint32_t cached = 0;
		{
			std::lock_guard<std::mutex> guard(outputCacheMutex);
			cached = outputCache.containerBits;
		}
		return CalibrationLutHost::FreshOutputAttempts(patternsActive, cached);
	}

	void Adapter::PublishOutputFacts(const OutputFacts& facts)
	{
		Calibration::PatternOutputInfo current;
		current.containerBits = ContainerBits(facts.format);
		current.codeBits = CodeBits(current.containerBits, facts.displayBitDepth);
		current.limitedRange = facts.limitedRange;
		current.bt2020 = facts.bt2020;
		const int transfer = targetTransfer.load(std::memory_order_acquire);
		current.transfer = transfer == PL_COLOR_TRC_PQ ? Calibration::SignalTransfer::Pq :
			transfer == PL_COLOR_TRC_HLG ? Calibration::SignalTransfer::Hlg : Calibration::SignalTransfer::Sdr;
		current.refreshHz = facts.refreshHz;
		current.available = facts.available;
		if (!current.available) strncpy_s(current.reason, sizeof(current.reason), "the output is not ready", _TRUNCATE);
		std::lock_guard<std::mutex> guard(outputCacheMutex);
		outputCache = current;
	}

	bool Adapter::FillOutputInfo(Calibration::PatternOutputInfo& info, bool fresh) const
	{
		{
			std::lock_guard<std::mutex> guard(outputCacheMutex);
			info = outputCache;
		}
		if (!fresh && info.containerBits == 0)
		{
			strncpy_s(info.reason, sizeof(info.reason), "the VP Renderer is busy; try again", _TRUNCATE);
			return false;
		}
		uint32_t center = 0;
		uint32_t corner = 0;
		DXGI_FORMAT rbFmt = DXGI_FORMAT_UNKNOWN;
		{
			std::lock_guard<std::mutex> guard(telemetryMutex);
			info.width = surfaceWidth.load(std::memory_order_acquire);
			info.height = surfaceHeight.load(std::memory_order_acquire);
			info.presentedGeneration = presentedGeneration.load(std::memory_order_acquire);
			info.presentsOfGeneration = presentsOfGeneration.load(std::memory_order_acquire);
			info.readbackGeneration = readbackGeneration.load(std::memory_order_acquire);
			center = readbackCenter.load(std::memory_order_acquire);
			corner = readbackCorner.load(std::memory_order_acquire);
			rbFmt = static_cast<DXGI_FORMAT>(readbackFormat.load(std::memory_order_acquire));
		}
		UnpackReadbackPixel(rbFmt, center, info.readbackCenter);
		UnpackReadbackPixel(rbFmt, corner, info.readbackCorner);
		if (info.transfer == Calibration::SignalTransfer::Pq)
		{
			std::lock_guard<std::mutex> guard(toneMutex);
			const uint32_t n = (std::min)(static_cast<uint32_t>((std::max)(tone.count, 0)),
				Calibration::PatternOutputInfo::ToneCurveMax);
			info.toneCurveCount = n;
			for (uint32_t i = 0; i < n; ++i)
			{
				info.toneCurveSourceNits[i] = tone.sourceNits[i];
				info.toneCurveOutputNits[i] = tone.outputNits[i];
			}
			info.sourcePeakNits = tone.sourcePeak;
			info.targetPeakNits = tone.targetPeak;
			info.targetBlackNits = tone.targetBlack;
			info.toneMappingActive = tone.active;
			strncpy_s(info.toneFunction, sizeof(info.toneFunction), tone.function ? tone.function : "", _TRUNCATE);
			info.sentMaxLuma = sentHdr.max_luma;
			info.sentMinLuma = sentHdr.min_luma;
			info.sentMaxCll = sentHdr.max_cll;
			info.sentMaxFall = sentHdr.max_fall;
		}
		return info.available;
	}
}
