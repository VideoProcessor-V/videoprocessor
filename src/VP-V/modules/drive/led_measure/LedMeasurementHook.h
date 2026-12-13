// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <VP-V/modules/drive/led_measure/LedMeasurement.h>
#include <VP-V/modules/drive/led_measure/ReadbackRing.h>
#include <VP-V/modules/scaling/output/NlsMaskMapping.h>

#include <libplacebo/gpu.h>
#include <libplacebo/shaders/custom.h>

#include <deque>
#include <memory>
#include <string>
#include <vector>

// Layer 1 of the LED drive module, GPU side: a native libplacebo hook at
// PL_HOOK_PRE_OUTPUT (after tone mapping, gamut mapping and the normalized
// target LUT; before the limited-range encode, the compensation hook's
// successors and the OUTPUT-stage sigma-delta). A GLSL user shader cannot
// hand results back to the host, so this is C++: one compute pass writes the
// block statistics into a storage buffer, read back a few frames later
// without ever waiting on the GPU. It never modifies the picture.
//
// Module findings 2026-10-24 (part 3 item 1): on D3D11 libplacebo's buffer
// poll always says "ready" and pl_buf_read is CopyResource + a blocking Map,
// so the old Collect made the render thread wait for the whole GPU frame. On
// D3D11 the results are now copied, right after the measurement pass, into a
// VP-owned RGBA8 texture per slot (a small copy pass: one word per texel), then natively into a
// staging texture (LedDrive::NativeTexReadback: the copy and its D3D11 fence signal are issued
// AFTER the frame's submit, never between libplacebo's passes; fx/dv-frame-quiet, no event query).
// Collect reads a slot only once the fence reports the copy complete and maps it with DO_NOT_WAIT
// (ReadbackRing schedules). Other backends keep pl_buf_poll / pl_buf_read, which do not block there.
namespace VpSkeleton
{
	struct VariantKey;
}

namespace LedDrive
{
	class NativeTexReadback;
	namespace SourceStatsDisplay
	{
		struct DisplayRecord;
	}

	// O#4 (L2b): pipeline stage variant for the GPU display-domain P4 measurement pass.
	enum class MeasurementStageVariant : uint8_t
	{
		PreOutput = 0
	};

	class MeasurementHook
	{
	public:
		static constexpr int RING = 4;
		static constexpr int MAX_BLOCKS_X = 320;
		static constexpr int MAX_BLOCKS_Y = 180;

		MeasurementHook();
		explicit MeasurementHook(MeasurementStageVariant stageVariant);
		~MeasurementHook();
		MeasurementHook(const MeasurementHook&) = delete;
		MeasurementHook& operator=(const MeasurementHook&) = delete;

		const pl_hook* Hook() const { return &hook; }
		MeasurementStageVariant StageVariant() const;
		uint64_t HookStagesMask() const;
		bool MatchesStage(uint64_t stage) const;
		VpSkeleton::VariantKey VariantKey() const;
		int StageMismatches() const;
		// Before rendering: which part of the picture to measure, the R, G, B
		// weights for the APL, and the gamma boost exponent (the statistics
		// describe the boosted picture, as the script's screenshots did), and
		// the frame's source sequence, handed back with its measurement.
		void SetFrame(const MeasurementRect& rect, const double weights[3], double boost = 1.0,
			uint64_t sequence = 0, double boostKnee = 0.0, double boostKneeWidth = 0.05);
		// Hunt 2 (owner 2026-10-17), led_peak_full_coverage: the peak
		// (RawMeasurement::maximum) as the largest area mean over boxes
		// tiling the whole measured rectangle, each the script's share of
		// the screen (AreaPeakGrid); screenWidth/Height: the output screen
		// in the hooked picture's pixels (0 = the hooked texture). Off: the
		// brightest 3x3 sample block, as before. Call every frame.
		void SetPeak(bool fullCoverage, double screenWidth = 0.0, double screenHeight = 0.0)
		{
			peakFullCoverage = fullCoverage;
			screenSize[0] = static_cast<float>(screenWidth);
			screenSize[1] = static_cast<float>(screenHeight);
		}
		// Hunt 2 (owner 2026-10-17), led_picture_only: rectangles of the
		// hooked picture (normalised like SetFrame's rect) left out of every
		// statistic - a detected subtitle. count 0 = nothing masked. At most
		// MAX_MASK_RECTS are used. Call every frame.
		void SetMask(const MeasurementRect* rects, int count)
		{
			maskCount = 0;
			for (int i = 0; rects && i < count && maskCount < MAX_MASK_RECTS; ++i)
				if (!Empty(rects[i])) masks[maskCount++] = rects[i];
		}
		// Delta 8 R2: the Stage 8 grain map (one texel per 16x16 source block;
		// r = grain scale grain_floor..1, g = trusted) and the source crop the
		// picture shows, or nullptr. A grainy block's histogram entry (the
		// highlight percentile) leans, by its grain amount, to the mean of the
		// 3x3 blocks around it, so grain averages out while a real highlight,
		// which spans a region, survives. The APL sums and the block maximum
		// (script mode, SF-4) are unchanged. Call every frame.
		void SetGrain(pl_tex map, float grainFloor, const pl_rect2df& sourceCrop, int sourceWidth = 0, int sourceHeight = 0)
		{
			grain = map;
			grainFloorValue = grainFloor;
			crop = sourceCrop;
			grainSourceW = sourceWidth;
			grainSourceH = sourceHeight;
			grainNls = NlsMaskMapping::Mapping{};
		}
		void SetGrainNls(const NlsMaskMapping::Mapping& nls)
		{
			grainNls = nls;
		}
		// After rendering: finished measurements in frame order, and their
		// sequences when asked. wait > 0 blocks up to that many milliseconds
		// for the oldest (tests only).
		int Collect(std::vector<RawMeasurement>& out, int waitMs = 0,
			std::vector<uint64_t>* sequences = nullptr);
		// O#4 (L2b): collect finished GPU measurements directly as display-domain P4 records.
		int CollectDisplay(std::vector<SourceStatsDisplay::DisplayRecord>& out, int waitMs = 0, std::vector<uint64_t>* sequences = nullptr, double highlightPercentile = 99.5, int scriptHighlightCode = 215);
		// Destroys the GPU buffers; call before the GPU is destroyed.
		void Release();
		void ForgetGpuHandles();
		int Dropped() const { return dropped; }
		int Measured() const { return measured; }
		// "" while results arrive in time; otherwise a short note for the
		// "Fallbacks engaged" line (results late or frames not measured).
		std::string LateNote() { return schedule.Note(); }
		// True when the non-blocking D3D11 readback is in use.
		bool NativeReadback() const { return nativeReadback; }
		// Bug hunt 31 M1: the non-blocking readback failed and libplacebo's (blocking) readback runs
		// for the session (until Release); the adapter shows it as a fallback entry.
		bool NativeReadbackFailed() const { return nativeFailed; }
		// A result still unread this many frames after its pass counts as late.
		static constexpr int LATE_FRAMES = 3;

	private:
		static pl_hook_res Run(void* priv, const struct pl_hook_params* params);
		pl_hook_res Measure(const struct pl_hook_params* params);
		// D3D11: create the per-slot readback textures and the fence (once per GPU).
		bool EnsureNativeReadback();
		// D3D11: the copy pass into the slot's texture; the native copy + fence signal are recorded for
		// the host's post-frame flush (NativeTexReadback::QueueDeferred).
		bool QueueNativeCopy(const struct pl_hook_params* params, int slot);
		void ReleaseNative();

		pl_hook hook{};
		MeasurementStageVariant stageVariant = MeasurementStageVariant::PreOutput;
		int stageMismatches = 0;
		bool stageMismatchLogged = false;
		pl_gpu gpu = nullptr;
		pl_buf ring[RING] = {};
		uint64_t slotSequence[RING] = {};
		uint64_t sequence = 0;
		MeasurementRect rect;
		float weights[3] = { 0.114f, 0.587f, 0.299f };
		float boost = 1.0f;
		float boostKnee = 0.0f;
		float boostKneeWidth = 0.05f;
		bool peakFullCoverage = true;
		float screenSize[2] = { 0.0f, 0.0f };
		MeasurementRect masks[MAX_MASK_RECTS];
		int maskCount = 0;
		pl_tex grain = nullptr;
		float grainFloorValue = 0.4f;
		pl_rect2df crop{};
		int grainSourceW = 0;
		int grainSourceH = 0;
		NlsMaskMapping::Mapping grainNls{};
		int dropped = 0;
		int measured = 0;
		uint64_t frames = 0;   // measurement passes queued (the schedule's clock)
		ReadbackRing schedule{ RING, LATE_FRAMES };
		bool nativeTried = false;
		bool nativeReadback = false;
		bool nativeFailed = false;
		std::unique_ptr<NativeTexReadback> native;
	};
}
