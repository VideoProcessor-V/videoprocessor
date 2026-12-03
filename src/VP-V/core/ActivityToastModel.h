// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Live Activity Corner Toast — pure C++14 model declarations, config parsing, POD snapshot
// contract, edge-triggered debounced plain-English event generator, independent hold/fade-out
// stack, and bottom-left / bottom-right anamorphic-aware placement math.
//
// Zero Win32, zero MFC, zero GPU/libplacebo dependencies. Out-of-line bodies live in
// ActivityToastModel.cpp (VideoProcessor-Lib, Config, ConfigTests) so headers stay lean.

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <set>
#include <string>
#include <vector>

namespace VpvActivityToast
{
	enum class Mode : uint8_t
	{
		Off = 0,
		Brief = 1,
		Detailed = 2
	};

	enum class Corner : uint8_t
	{
		BottomLeft = 0,
		BottomRight = 1
	};

	enum class Category : uint8_t
	{
		LensAspect = 0,
		Subtitles,
		CadenceRefresh,
		SourceRebase,
		Resync,
		DolbyVision,
		Hdr,
		LedDrive,
		Fallback,
		System
	};

	enum class HdrMode : uint8_t
	{
		Unknown = 0,
		Sdr = 1,
		Pq = 2,
		Hlg = 3,
		DolbyVision = 4
	};

	enum class NlsState : uint8_t
	{
		Off = 0,
		Waiting = 1,
		LinearPassthrough = 2,
		Active = 3,
		SafeFit = 4
	};

	static constexpr int kMinDisplaySeconds = 1;
	static constexpr int kMaxDisplaySeconds = 60;
	static constexpr int kDefaultDisplaySeconds = 4;
	static constexpr size_t kMaxVisibleEntries = 4;
	static constexpr uint32_t kFadeTimerIntervalMs = 50;
	static constexpr uint64_t kFadeOutDurationMs = 500;
	static constexpr int kDefaultDebounceSamples = 2;

	// Derived rate-agnostic proportional refresh threshold: half of the 1000/1001 fractional
	// spacing (0.5 / 1001 ~= 499.5 ppm), separating N vs N*1000/1001 at any rate (23.976/24,
	// 59.94/60, 119.88/120, ...) while rejecting sub-100 ppm measurement jitter at all rates.
	static constexpr double kRefreshChangeRatioThreshold = 0.5 / 1001.0;
	static constexpr double kAspectChangeEpsilon = 0.02;
	static constexpr double kAnamorphicScaleEpsilon = 0.01;
	static constexpr double kRebaseFactorEpsilon = 0.01;
	static constexpr int32_t kSubtitleShiftEpsilonPx = 2;
	static constexpr int32_t kCropChangeEpsilonPx = 4;
	static constexpr int32_t kLedLevelBucketPercent = 5;

	static constexpr float kReferenceHeight1080 = 1080.0f;
	static constexpr float kReferenceHeight2160 = 2160.0f;
	static constexpr float kBaseInsetPixels1080 = 36.0f;
	static constexpr float kMinScaleFactor = 0.5f;
	static constexpr float kMaxScaleFactor = 3.0f;
	static constexpr double kMinValidAnamorphicScale = 0.5;
	static constexpr double kMaxValidAnamorphicScale = 2.0;
	static constexpr uint8_t kCardPeakAlpha = 224;

	struct Config
	{
		Mode mode = Mode::Off;
		Corner corner = Corner::BottomLeft;
		int displaySeconds = kDefaultDisplaySeconds;

		bool operator==(const Config& other) const
		{
			return mode == other.mode && corner == other.corner && displaySeconds == other.displaySeconds;
		}
		bool operator!=(const Config& other) const { return !(*this == other); }
	};

	bool ParseMode(const std::string& raw, Mode& out);
	const char* ModeName(Mode mode);
	const char* ModeDisplayName(Mode mode);
	bool ParseCorner(const std::string& raw, Corner& out);
	const char* CornerName(Corner corner);
	int ClampSeconds(int seconds);
	bool ParseSeconds(const std::string& raw, int& out);
	Mode CycleMode(Mode current);
	bool RatesWithinTolerance(double a, double b);

	// Standard-layout POD snapshot across plugin DLL ABI boundary (no STL members).
	struct LiveActivitySnapshot
	{
		uint32_t structSize = sizeof(LiveActivitySnapshot);
		uint64_t frameSeq = 0;
		bool active = false;
		bool originalPathway = false;

		double activePictureAspect = 0.0;
		double screenPhysicalAspect = 0.0;
		double anamorphicScale = 1.0;
		bool configuredScreenActive = false;
		uint8_t nlsMode = 0;
		bool nlsSubmitted = false;
		bool trustedActivePicture = false;
		int32_t sourceCropWidth = 0;
		int32_t sourceCropHeight = 0;
		int32_t targetCropWidth = 0;
		int32_t targetCropHeight = 0;
		int32_t sourceWidth = 0;
		int32_t sourceHeight = 0;

		bool subtitleDetected = false;
		bool subtitleMoved = false;
		int32_t subtitleDeltaY = 0;
		bool subtitleFromTopBar = false;

		double pulldownFilmHz = 0.0;
		bool pulldownAcquiring = false;
		double displayRefreshHz = 0.0;
		double captureRateHz = 0.0;
		uint8_t dejudderReason = 1;
		bool dejudderActive = false;

		double rebaseFactorY = 1.0;
		double rebaseFactorX = 1.0;
		double rebaseFade = 1.0;
		bool rebaseWarmupPending = false;
		uint64_t resyncSeq = 0;
		uint64_t dvRelatchCount = 0;
		bool dvTunnelActive = false;
		bool dvTunnelRgbFallback = false;
		bool dvVpMapping = false;
		bool dvDolbyStyle = false;
		bool dvTunnelHandedOff = false;

		uint8_t inputHdrMode = 0;
		uint8_t outputHdrMode = 0;
		bool hdrInferred = false;
		bool ledDriveActive = false;
		bool ledDrivingProjector = false;
		int32_t ledLevel = -1;
		double ledGain = 1.0;
		char fallbackHeading[256] = {};
	};

	void CopyFallbackHeading(LiveActivitySnapshot& snap, const std::string& heading);
	std::string MergeFallbackHeadings(const std::string& primaryHeading, const std::string& secondaryHeading);

	struct ToastEntry
	{
		uint64_t id = 0;
		Category category = Category::System;
		std::string text;
		uint64_t createdMs = 0;
		uint64_t fadeStartMs = 0;
		uint64_t expiresMs = 0;
		float alpha = 1.0f;
	};

	struct RectF
	{
		float left = 0.0f;
		float top = 0.0f;
		float right = 0.0f;
		float bottom = 0.0f;

		float Width() const { return right - left; }
		float Height() const { return bottom - top; }
		bool IsValid() const
		{
			return std::isfinite(left) && std::isfinite(top) &&
				std::isfinite(right) && std::isfinite(bottom) &&
				std::isfinite(Width()) && std::isfinite(Height()) &&
				Width() > 0.0f && Height() > 0.0f;
		}
	};

	struct PlacementInput
	{
		RectF pictureRect;
		RectF outputRect;
		RectF screenRect;
		int bitmapWidth = 0;
		int bitmapHeight = 0;
		Corner corner = Corner::BottomLeft;
		double anamorphicScale = 1.0;
		bool scaleOsd = false;
		float screenHeight = 0.0f;
	};

	struct PlacementResult
	{
		RectF visiblePicture;
		RectF dstRect;
		float scale = 0.0f;
		bool clamped = false;
		bool usedScreenFallback = false;
		bool valid = false;
	};

	RectF IntersectRect(const RectF& a, const RectF& b);
	bool ValidAnamorphicScale(double scale);
	float CompensateAnamorphicWidth(float width, double anamorphicScale);
	PlacementResult ComputePlacement(const PlacementInput& in);

	template <class T>
	class DebounceChannel
	{
	public:
		void Reset(const T& initial) { committed_ = initial; pending_ = initial; pendingCount_ = 0; }

		template <class EqualFn>
		bool Update(const T& candidate, int requiredSamples, EqualFn&& same)
		{
			const int need = requiredSamples < 1 ? 1 : requiredSamples;
			if (same(candidate, committed_)) { pending_ = committed_; pendingCount_ = 0; return false; }
			if (pendingCount_ > 0 && same(candidate, pending_)) ++pendingCount_;
			else { pending_ = candidate; pendingCount_ = 1; }
			if (pendingCount_ >= need) { committed_ = candidate; pendingCount_ = 0; return true; }
			return false;
		}

		const T& Value() const { return committed_; }

	private:
		T committed_{};
		T pending_{};
		int pendingCount_ = 0;
	};

	class Model
	{
	public:
		using FallbackFormatter = std::string(*)(const std::string& id, const std::string& heading);

		explicit Model(int debounceSamples = kDefaultDebounceSamples);

		void SetConfig(const Config& config);
		const Config& GetConfig() const { return config_; }
		void SetDebounceSamples(int samples);
		int DebounceSamples() const { return debounceSamples_; }
		void ResetBaseline();
		void Clear();
		bool PushNotice(Category category, const std::string& text, uint64_t nowMs);
		bool Observe(const LiveActivitySnapshot& snap, uint64_t nowMs, FallbackFormatter formatFallback = nullptr);
		bool Tick(uint64_t nowMs);

		const std::vector<ToastEntry>& Entries() const { return entries_; }
		bool HasVisibleEntries() const { return !entries_.empty(); }
		bool HasBaseline() const { return hasBaseline_; }

	private:
		struct ScreenState { bool configured = false; double aspect = 0.0; };
		struct CropState { int32_t srcW = 0; int32_t srcH = 0; int32_t dstW = 0; int32_t dstH = 0; };
		struct SubtitleState { bool detected = false; bool moved = false; int32_t deltaY = 0; bool fromTopBar = false; };
		struct CadenceState { bool locked = false; bool acquiring = false; double filmHz = 0.0; };
		struct RebaseState { bool engaged = false; double factorY = 1.0; double factorX = 1.0; };
		struct DvState { bool tunnelActive = false; bool rgbFallback = false; bool vpMapping = false; bool dolbyStyle = false; bool handedOff = false; };
		struct HdrState { HdrMode inputMode = HdrMode::Unknown; bool inferred = false; };
		struct LedState { bool active = false; bool drivingProjector = false; int32_t levelBucket = -1; };

		struct StateKey
		{
			double activeAspect = 0.0;
			double anamorphicScale = 1.0;
			ScreenState screen;
			NlsState nlsMode = NlsState::Off;
			CropState crop;
			SubtitleState subtitle;
			CadenceState cadence;
			double displayRefreshHz = 0.0;
			uint8_t dejudderReason = 1;
			RebaseState rebase;
			DvState dv;
			HdrState hdr;
			LedState led;
		};

		static StateKey ExtractState(const LiveActivitySnapshot& snap);
		void InitChannels(const StateKey& key, const LiveActivitySnapshot& snap);
		void Emit(Category category, const std::string& text, uint64_t nowMs);

		Config config_;
		int debounceSamples_ = kDefaultDebounceSamples;
		bool hasBaseline_ = false;
		uint64_t nextEntryId_ = 0;
		uint64_t emitSerial_ = 0;

		DebounceChannel<double> aspectCh_;
		DebounceChannel<double> anamorphicCh_;
		DebounceChannel<ScreenState> screenCh_;
		DebounceChannel<NlsState> nlsCh_;
		DebounceChannel<CropState> cropCh_;
		DebounceChannel<SubtitleState> subtitleCh_;
		DebounceChannel<CadenceState> cadenceCh_;
		DebounceChannel<double> refreshCh_;
		DebounceChannel<uint8_t> dejudderCh_;
		DebounceChannel<RebaseState> rebaseCh_;
		DebounceChannel<bool> rebaseWarmupCh_;
		DebounceChannel<DvState> dvCh_;
		DebounceChannel<HdrState> hdrCh_;
		DebounceChannel<LedState> ledCh_;

		uint64_t lastResyncSeq_ = 0;
		uint64_t lastDvRelatchCount_ = 0;
		std::string lastFallbackHeading_;
		std::set<std::string> activeFallbackIds_;
		std::vector<ToastEntry> entries_;
	};
}
