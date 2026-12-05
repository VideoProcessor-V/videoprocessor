// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Compiled VP-V renderer host implementation unit (COR-01).
// Compiles VpvHostState.h, LvrHostAccess.inl, and all 12 VP-V host .inl modules
// completely outside Bill's LibplaceboVideoRenderer.cpp translation unit, keeping
// LibplaceboVideoRenderer.cpp's VP-V TU footprint minimal while preserving all
// existing .inl files and zero out-of-line Bill-class method definitions.

#include <pch.h>

#include <vprenderer/LibplaceboVideoRenderer.h>

#include <ConfigFile.h>
#include <DebugLog.h>
#include <DolbyVisionTunnelInput.h>
#include <HdrTargetLuminance.h>
#include <MotionConfig.h>
#include <NlsGeometryPolicy.h>
#include <RendererConfigView.h>
#include <SceneDetector.h>
#include <SubtitleBoxDetector.h>
#include <SubtitleCutPaste.h>
#include <ToneMappingTuning.h>
#include <UnifiedProfileRuntime.h>
#include <microsoft_directshow/MadVRShaderLoader.h>
#include <video_frame_formatter/IVideoFrameFormatter.h>
#include <vprenderer/AlphaD3D11FrameGpuTimer.h>
#include <vprenderer/AlphaNativeRgbIngress.h>
#include <vprenderer/AlphaPresentationTelemetry.h>
#include <vprenderer/AlphaQueuePolicy.h>
#include <vprenderer/AlphaSourceCropPolicy.h>
#include <vprenderer/AnamorphicPresentation.h>
#include <vprenderer/HdrPeakAnalysisCrop.h>
#include <vprenderer/LibplaceboDisplayLut.h>
#include <vprenderer/LibplaceboOutputPolicy.h>
#include <vprenderer/LibplaceboRenderParameters.h>
#include <vprenderer/NlsHookRecovery.h>
#include <vprenderer/TemporalRenderer.h>

#include <d3d11.h>
#include <dxgi1_6.h>

#pragma warning(push)
#pragma warning(disable : 4201 4244 4324)
#include <libplacebo/cache.h>
#include <libplacebo/d3d11.h>
#include <libplacebo/filters.h>
#include <libplacebo/renderer.h>
#include <libplacebo/shaders/colorspace.h>
#include <libplacebo/shaders/custom.h>
#include <libplacebo/swapchain.h>
#include <libplacebo/tone_mapping.h>
#include <libplacebo/utils/upload.h>
#pragma warning(pop)

#include <VP-V/host/VpvHostBridge.h>
#include <VP-V/host/VpvLvrSeam.h>
#include <VP-V/modules/colour/VpvRenderParameters.h>
#include <VP-V/modules/control/diagnostics/DiagnosticsAdapter.h>
#include <VP-V/modules/motion/estimation/MatcherSettings.h>
#include <VP-V/modules/output/presentation/MonitorRefreshQuery.h>
#include <VP-V/modules/output/presentation/PresentationHostHelpers.h>

#include <chrono>
#include <cstdint>
#include <fstream>
#include <string>

namespace
{
	using SteadyClock = std::chrono::steady_clock;

	inline int64_t PerformanceCounterNow()
	{
		return Vpv::PresentationHost::PerformanceCounterNow();
	}

	inline bool IsNativeRgbUpload(
		VideoFrameEncoding encoding,
		VideoConversionOverride videoConversionOverride,
		bool dolbyVisionTunnel)
	{
		return videoConversionOverride == VideoConversionOverride::VIDEOCONVERSION_NONE &&
			AlphaCanUseNativeRgbUpload(encoding, dolbyVisionTunnel);
	}

	inline AlphaSourceCrop::VerticalPictureAlignment ResolveVerticalPictureAlignment(
		const std::string& alignment)
	{
		if (alignment == "top")
			return AlphaSourceCrop::VerticalPictureAlignment::TOP;
		if (alignment == "bottom")
			return AlphaSourceCrop::VerticalPictureAlignment::BOTTOM;
		return AlphaSourceCrop::VerticalPictureAlignment::CENTER;
	}
}

#include <VP-V/host/VpvHostState.h>

namespace
{
	// Matches Bill's MAX_USER_SHADER_BYTES (src/VideoProcessor-Lib/vprenderer/LibplaceboVideoRenderer.cpp:251).
	constexpr size_t kMaxUserShaderBytes = 4 * 1024 * 1024;

	bool ReadUserShader(
		const std::string& filename,
		std::string& source,
		std::string& resolvedPath,
		std::string& reason)
	{
		std::string testShaderDir;
		if (VpDiagnostics::TestFolderOverride(VpDiagnostics::TestFolder::Shaders, testShaderDir))
		{
			source.clear();
			resolvedPath.clear();
			reason.clear();
			if (!MadVRShaderLoader::ResolveShaderFilename(
				filename, testShaderDir + "\\vp_test.exe", resolvedPath, reason))
				return false;
			std::ifstream input(resolvedPath, std::ios::binary | std::ios::ate);
			if (!input.is_open())
			{
				reason = "cannot open shader file";
				return false;
			}
			const std::streamoff length = input.tellg();
			if (length <= 0 || static_cast<uint64_t>(length) > kMaxUserShaderBytes)
			{
				reason = "shader file is empty or exceeds 4 MiB";
				return false;
			}
			source.resize(static_cast<size_t>(length));
			input.seekg(0, std::ios::beg);
			if (!input.read(&source[0], static_cast<std::streamsize>(source.size())))
			{
				reason = "cannot read shader file";
				source.clear();
				return false;
			}
			return true;
		}
		const auto fn = VpvHostBridgeStore::LvrHooks().readUserShader;
		if (!fn)
		{
			source.clear();
			resolvedPath.clear();
			reason = "user shader reader not registered";
			return false;
		}
		return fn(filename, source, resolvedPath, reason);
	}

	uint64_t AlphaSourceFormatKey(const VideoState& state)
	{
		const auto fn = VpvHostBridgeStore::LvrHooks().alphaSourceFormatKey;
		return fn ? fn(state) : 0;
	}
}

#include <VP-V/host/LvrHostAccess.inl>
