// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include "ActivityToastModel.h"

#include <VP-V/core/Ramp.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace VpvActivityToast
{
	namespace
	{
		std::string NormalizeToken(const std::string& raw)
		{
			size_t start = 0;
			while (start < raw.size() && std::isspace(static_cast<unsigned char>(raw[start])))
				++start;
			size_t end = raw.size();
			while (end > start && std::isspace(static_cast<unsigned char>(raw[end - 1])))
				--end;
			std::string out;
			out.reserve(end - start);
			for (size_t i = start; i < end; ++i)
				out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(raw[i]))));
			return out;
		}

		std::string FormatFixed(double value, int decimals)
		{
			char buf[64] = {};
			if (!std::isfinite(value))
				return "0";
			std::snprintf(buf, sizeof(buf), "%.*f", decimals, value);
			return std::string(buf);
		}

		std::string FormatHz(double hz)
		{
			if (!std::isfinite(hz) || hz <= 0.0)
				return "0 Hz";
			const double nearestInt = std::floor(hz + 0.5);
			if (std::fabs(hz - nearestInt) < 0.005)
				return std::to_string(static_cast<long long>(nearestInt)) + " Hz";
			const double nearestTwo = std::floor(hz * 100.0 + 0.5) / 100.0;
			if (std::fabs(hz - nearestTwo) < 0.0005)
				return FormatFixed(hz, 2) + " Hz";
			return FormatFixed(hz, 3) + " Hz";
		}

		std::string FormatAspect(double ratio)
		{
			if (!std::isfinite(ratio) || ratio <= 0.0)
				return "unknown";
			return FormatFixed(ratio, 2) + ":1";
		}

		std::string FormatFactor(double factor)
		{
			if (!std::isfinite(factor) || factor <= 0.0)
				return "1.00x";
			return FormatFixed(factor, 2) + "x";
		}

		const char* HdrModeLabel(HdrMode mode)
		{
			switch (mode)
			{
			case HdrMode::Sdr: return "SDR";
			case HdrMode::Pq: return "HDR10 (PQ)";
			case HdrMode::Hlg: return "HLG";
			case HdrMode::DolbyVision: return "Dolby Vision";
			default: return "Unknown";
			}
		}

		const char* NlsStateLabel(NlsState state)
		{
			switch (state)
			{
			case NlsState::Off: return "off";
			case NlsState::Waiting: return "waiting";
			case NlsState::LinearPassthrough: return "linear";
			case NlsState::Active: return "active";
			case NlsState::SafeFit: return "safe fit";
			default: return "off";
			}
		}

		const char* DejudderReasonLabel(uint8_t reason)
		{
			switch (reason)
			{
			case 0: return "active";
			case 1: return "off";
			case 2: return "off (low latency)";
			case 3: return "off (interlaced)";
			case 4: return "waiting for cadence";
			case 5: return "off (video cadence)";
			case 6: return "mask only";
			case 7: return "off (RGB input)";
			case 8: return "off (plane format)";
			case 9: return "waiting for next frame";
			case 10: return "holding across format change";
			case 11: return "off (smooth motion)";
			default: return "off";
			}
		}

		int32_t BucketLedLevel(int32_t rawLevel)
		{
			if (rawLevel < 0)
				return -1;
			const int32_t clamped = rawLevel > 100 ? 100 : rawLevel;
			const int32_t rounded = ((clamped + kLedLevelBucketPercent / 2) / kLedLevelBucketPercent) * kLedLevelBucketPercent;
			return rounded > 100 ? 100 : rounded;
		}

		std::string TrimSpaces(const std::string& s)
		{
			const size_t start = s.find_first_not_of(" \t\r\n");
			if (start == std::string::npos)
				return std::string();
			const size_t end = s.find_last_not_of(" \t\r\n");
			return s.substr(start, end - start + 1);
		}

		struct HeadingEntry
		{
			std::string id;
			std::string rawSegment;
		};

		std::vector<HeadingEntry> ExtractHeadingEntries(const std::string& heading)
		{
			std::vector<HeadingEntry> out;
			if (heading.empty())
				return out;
			const std::string prefix = "Fallbacks engaged: ";
			std::string body = heading.compare(0, prefix.size(), prefix) == 0
				? heading.substr(prefix.size()) : heading;
			body = TrimSpaces(body);
			if (body.empty() || body == "none")
				return out;

			int depth = 0;
			bool inReason = false;
			std::string curId;
			std::string curSeg;
			for (size_t i = 0; i <= body.size(); ++i)
			{
				const bool atEnd = (i == body.size());
				const bool atSep = (!atEnd && depth == 0 && body[i] == ';' &&
					i + 1 < body.size() && body[i + 1] == ' ');
				if (atEnd || atSep)
				{
					const std::string trimmedId = TrimSpaces(curId);
					const std::string trimmedSeg = TrimSpaces(curSeg);
					if (!trimmedId.empty() && trimmedId != "none")
						out.push_back({ trimmedId, trimmedSeg });
					curId.clear();
					curSeg.clear();
					inReason = false;
					if (atSep)
						++i;
					continue;
				}
				const char c = body[i];
				curSeg.push_back(c);
				if (c == '(')
				{
					if (depth++ == 0)
						inReason = true;
					continue;
				}
				if (c == ')')
				{
					if (depth > 0)
						--depth;
					continue;
				}
				if (depth == 0 && !inReason)
					curId.push_back(c);
			}
			return out;
		}
	}

	bool ParseMode(const std::string& raw, Mode& out)
	{
		const std::string token = NormalizeToken(raw);
		if (token == "off") { out = Mode::Off; return true; }
		if (token == "brief") { out = Mode::Brief; return true; }
		if (token == "detailed") { out = Mode::Detailed; return true; }
		return false;
	}

	const char* ModeName(Mode mode)
	{
		switch (mode)
		{
		case Mode::Brief: return "brief";
		case Mode::Detailed: return "detailed";
		default: return "off";
		}
	}

	const char* ModeDisplayName(Mode mode)
	{
		switch (mode)
		{
		case Mode::Brief: return "Brief";
		case Mode::Detailed: return "Detailed";
		default: return "Off";
		}
	}

	bool ParseCorner(const std::string& raw, Corner& out)
	{
		const std::string token = NormalizeToken(raw);
		if (token == "bottom-left") { out = Corner::BottomLeft; return true; }
		if (token == "bottom-right") { out = Corner::BottomRight; return true; }
		return false;
	}

	const char* CornerName(Corner corner)
	{
		return corner == Corner::BottomRight ? "bottom-right" : "bottom-left";
	}

	int ClampSeconds(int seconds)
	{
		if (seconds < kMinDisplaySeconds) return kMinDisplaySeconds;
		if (seconds > kMaxDisplaySeconds) return kMaxDisplaySeconds;
		return seconds;
	}

	bool ParseSeconds(const std::string& raw, int& out)
	{
		const std::string token = NormalizeToken(raw);
		if (token.empty())
			return false;
		for (char c : token)
			if (c < '0' || c > '9')
				return false;
		char* end = nullptr;
		const long parsed = std::strtol(token.c_str(), &end, 10);
		if (end != token.c_str() + token.size())
			return false;
		if (parsed < kMinDisplaySeconds || parsed > kMaxDisplaySeconds)
			return false;
		out = static_cast<int>(parsed);
		return true;
	}

	Mode CycleMode(Mode current)
	{
		switch (current)
		{
		case Mode::Off: return Mode::Brief;
		case Mode::Brief: return Mode::Detailed;
		default: return Mode::Off;
		}
	}

	bool RatesWithinTolerance(double a, double b)
	{
		if (!(a > 0.0) && !(b > 0.0))
			return true;
		if (!(a > 0.0) || !(b > 0.0))
			return false;
		const double base = (std::min)(a, b);
		return std::fabs(a - b) < base * kRefreshChangeRatioThreshold;
	}

	void CopyFallbackHeading(LiveActivitySnapshot& snap, const std::string& heading)
	{
		const size_t cap = sizeof(snap.fallbackHeading) - 1;
		const size_t n = heading.size() < cap ? heading.size() : cap;
		if (n > 0)
			std::memcpy(snap.fallbackHeading, heading.data(), n);
		snap.fallbackHeading[n] = '\0';
	}

	std::string MergeFallbackHeadings(const std::string& primaryHeading, const std::string& secondaryHeading)
	{
		const std::vector<HeadingEntry> primary = ExtractHeadingEntries(primaryHeading);
		const std::vector<HeadingEntry> secondary = ExtractHeadingEntries(secondaryHeading);
		if (primary.empty() && secondary.empty())
			return primaryHeading.empty() ? secondaryHeading : primaryHeading;

		std::set<std::string> seen;
		std::string merged = "Fallbacks engaged: ";
		bool first = true;
		auto append = [&](const std::vector<HeadingEntry>& list)
		{
			for (const HeadingEntry& item : list)
			{
				if (!seen.insert(item.id).second)
					continue;
				if (!first)
					merged += "; ";
				merged += item.rawSegment;
				first = false;
			}
		};
		append(primary);
		append(secondary);
		return merged;
	}

	RectF IntersectRect(const RectF& a, const RectF& b)
	{
		if (!a.IsValid() || !b.IsValid())
			return {};
		const RectF out{
			(std::max)(a.left, b.left),
			(std::max)(a.top, b.top),
			(std::min)(a.right, b.right),
			(std::min)(a.bottom, b.bottom)
		};
		return out.IsValid() ? out : RectF{};
	}

	bool ValidAnamorphicScale(double scale)
	{
		return std::isfinite(scale) && scale >= kMinValidAnamorphicScale && scale <= kMaxValidAnamorphicScale;
	}

	float CompensateAnamorphicWidth(float width, double anamorphicScale)
	{
		return ValidAnamorphicScale(anamorphicScale)
			? static_cast<float>(width / anamorphicScale)
			: width;
	}

	PlacementResult ComputePlacement(const PlacementInput& in)
	{
		PlacementResult out;
		if (!in.outputRect.IsValid() || in.bitmapWidth <= 0 || in.bitmapHeight <= 0)
			return out;

		const RectF visibleScreen = in.screenRect.IsValid()
			? IntersectRect(in.screenRect, in.outputRect)
			: in.outputRect;
		const RectF container = visibleScreen.IsValid() ? visibleScreen : in.outputRect;

		out.visiblePicture = IntersectRect(in.pictureRect, container);
		if (!out.visiblePicture.IsValid())
		{
			out.visiblePicture = container;
			out.usedScreenFallback = true;
		}
		if (!out.visiblePicture.IsValid())
			return out;

		const float outputHeight = in.outputRect.Height();
		const float refScreenHeight = (std::isfinite(in.screenHeight) && in.screenHeight > 0.0f)
			? (std::min)(in.screenHeight, outputHeight)
			: container.Height();
		const float visibleHeight = out.visiblePicture.Height();

		float requestedScale = 1.0f;
		float verticalInset = kBaseInsetPixels1080;
		if (in.scaleOsd)
		{
			const float geomScale = refScreenHeight / kReferenceHeight2160;
			requestedScale = (std::max)(kMinScaleFactor, (std::min)(kMaxScaleFactor, 2.0f * geomScale)); // VPV-FALLBACK not-a-fallback: OSD corner toast display scale clamp [kMinScaleFactor, kMaxScaleFactor]
			verticalInset = (2.0f * kBaseInsetPixels1080) * geomScale;
		}
		else
		{
			const float rel = visibleHeight / kReferenceHeight1080;
			requestedScale = (std::max)(kMinScaleFactor, (std::min)(kMaxScaleFactor, rel)); // VPV-FALLBACK not-a-fallback: OSD corner toast display scale clamp [kMinScaleFactor, kMaxScaleFactor]
			verticalInset = kBaseInsetPixels1080 * requestedScale;
		}

		const float horizontalInset = CompensateAnamorphicWidth(verticalInset, in.anamorphicScale);
		const float nominalWidth = CompensateAnamorphicWidth(static_cast<float>(in.bitmapWidth), in.anamorphicScale);
		const float nominalHeight = static_cast<float>(in.bitmapHeight);

		const float availWidth = out.visiblePicture.Width();
		const float availHeight = out.visiblePicture.Height();
		// Continuous inset bounding (at most 1/10 of available axis per side) avoids scale
		// discontinuity on tiny viewports where availWidth crosses 2 * horizontalInset.
		float effHInset = (std::min)(horizontalInset, availWidth / 10.0f);
		float effVInset = (std::min)(verticalInset, availHeight / 10.0f);
		if (effHInset < horizontalInset || effVInset < verticalInset)
			out.clamped = true;

		const float innerWidth = availWidth - 2.0f * effHInset;
		const float innerHeight = availHeight - 2.0f * effVInset;
		const float scale = (std::min)(requestedScale, (std::min)(innerWidth / nominalWidth, innerHeight / nominalHeight));
		if (scale < requestedScale)
			out.clamped = true;
		if (!(scale > 0.0f) || !std::isfinite(scale))
			return out;

		const float drawW = nominalWidth * scale;
		const float drawH = nominalHeight * scale;
		if (drawW + effHInset > availWidth)
		{
			effHInset = (std::max)(0.0f, (availWidth - drawW) * 0.5f);
			out.clamped = true;
		}
		if (drawH + effVInset > availHeight)
		{
			effVInset = (std::max)(0.0f, (availHeight - drawH) * 0.5f);
			out.clamped = true;
		}

		float left = (in.corner == Corner::BottomRight)
			? (out.visiblePicture.right - effHInset - drawW)
			: (out.visiblePicture.left + effHInset);
		if (left < out.visiblePicture.left)
		{
			left = out.visiblePicture.left;
			out.clamped = true;
		}
		if (left + drawW > out.visiblePicture.right)
		{
			left = (std::max)(out.visiblePicture.left, out.visiblePicture.right - drawW);
			out.clamped = true;
		}
		const float right = (std::min)(out.visiblePicture.right, left + drawW);

		float bottom = out.visiblePicture.bottom - effVInset;
		float top = bottom - drawH;
		if (top < out.visiblePicture.top)
		{
			top = out.visiblePicture.top;
			bottom = (std::min)(out.visiblePicture.bottom, top + drawH);
			out.clamped = true;
		}
		if (bottom > out.visiblePicture.bottom)
		{
			bottom = out.visiblePicture.bottom;
			top = (std::max)(out.visiblePicture.top, bottom - drawH);
			out.clamped = true;
		}

		out.dstRect = { left, top, right, bottom };
		out.scale = scale;
		out.valid = out.dstRect.IsValid();
		return out;
	}

	Model::Model(int debounceSamples)
		: debounceSamples_(debounceSamples < 1 ? 1 : debounceSamples)
	{
	}

	void Model::SetConfig(const Config& config)
	{
		config_ = config;
		config_.displaySeconds = ClampSeconds(config_.displaySeconds);
		if (config_.mode == Mode::Off)
		{
			entries_.clear();
			ResetBaseline();
		}
	}

	void Model::SetDebounceSamples(int samples)
	{
		debounceSamples_ = samples < 1 ? 1 : samples;
	}

	void Model::ResetBaseline()
	{
		hasBaseline_ = false;
		lastResyncSeq_ = 0;
		lastDvRelatchCount_ = 0;
		lastFallbackHeading_.clear();
		activeFallbackIds_.clear();
	}

	void Model::Clear()
	{
		entries_.clear();
	}

	bool Model::PushNotice(Category category, const std::string& text, uint64_t nowMs)
	{
		if (text.empty() || config_.mode == Mode::Off)
			return false;
		Emit(category, text, nowMs);
		return true;
	}

	bool Model::Observe(const LiveActivitySnapshot& snap, uint64_t nowMs, FallbackFormatter formatFallback)
	{
		if (config_.mode == Mode::Off || !snap.active || snap.originalPathway)
		{
			if (snap.originalPathway)
			{
				const bool had = !entries_.empty();
				entries_.clear();
				ResetBaseline();
				return had;
			}
			return false;
		}

		const StateKey key = ExtractState(snap);
		if (!hasBaseline_)
		{
			hasBaseline_ = true;
			InitChannels(key, snap);
			return false;
		}

		const bool detailed = config_.mode == Mode::Detailed;
		const uint64_t beforeSerial = emitSerial_;

		// 1. Lens / Aspect / Screen / NLS
		if (aspectCh_.Update(key.activeAspect, debounceSamples_,
			[](double a, double b) { return std::fabs(a - b) < kAspectChangeEpsilon; }))
		{
			if (key.activeAspect > 0.0)
			{
				std::string msg = "Aspect: " + FormatAspect(key.activeAspect);
				if (key.anamorphicScale > 1.0 + kAnamorphicScaleEpsilon ||
					key.anamorphicScale < 1.0 - kAnamorphicScaleEpsilon)
					msg += " (" + FormatFactor(key.anamorphicScale) + " lens)";
				Emit(Category::LensAspect, msg, nowMs);
			}
		}

		if (anamorphicCh_.Update(key.anamorphicScale, debounceSamples_,
			[](double a, double b) { return std::fabs(a - b) < kAnamorphicScaleEpsilon; }))
		{
			if (std::fabs(key.anamorphicScale - 1.0) >= kAnamorphicScaleEpsilon)
				Emit(Category::LensAspect, "Anamorphic lens: " + FormatFactor(key.anamorphicScale), nowMs);
			else
				Emit(Category::LensAspect, "Anamorphic lens: off (1.00x)", nowMs);
		}

		if (screenCh_.Update(key.screen, debounceSamples_,
			[](const ScreenState& a, const ScreenState& b)
			{
				return a.configured == b.configured &&
					(!a.configured || std::fabs(a.aspect - b.aspect) < kAspectChangeEpsilon);
			}))
		{
			if (key.screen.configured && key.screen.aspect > 0.0)
				Emit(Category::LensAspect, "Screen: " + FormatAspect(key.screen.aspect), nowMs);
			else
				Emit(Category::LensAspect, "Screen: native panel", nowMs);
		}

		if (nlsCh_.Update(key.nlsMode, debounceSamples_,
			[](NlsState a, NlsState b) { return a == b; }))
		{
			if (key.nlsMode != NlsState::Waiting)
				Emit(Category::LensAspect, std::string("NLS: ") + NlsStateLabel(key.nlsMode), nowMs);
		}

		if (cropCh_.Update(key.crop, debounceSamples_,
			[](const CropState& a, const CropState& b)
			{
				return std::abs(a.srcW - b.srcW) < kCropChangeEpsilonPx &&
					std::abs(a.srcH - b.srcH) < kCropChangeEpsilonPx &&
					std::abs(a.dstW - b.dstW) < kCropChangeEpsilonPx &&
					std::abs(a.dstH - b.dstH) < kCropChangeEpsilonPx;
			}))
		{
			if (detailed && key.crop.srcW > 0 && key.crop.srcH > 0)
			{
				std::string msg = "Active crop: " + std::to_string(key.crop.srcW) + "x" + std::to_string(key.crop.srcH);
				if (key.crop.dstW > 0 && key.crop.dstH > 0 &&
					(key.crop.dstW != key.crop.srcW || key.crop.dstH != key.crop.srcH))
					msg += " -> " + std::to_string(key.crop.dstW) + "x" + std::to_string(key.crop.dstH);
				Emit(Category::LensAspect, msg, nowMs);
			}
		}

		// 2. Subtitles (detailed mode only)
		const SubtitleState prevSub = subtitleCh_.Value();
		if (subtitleCh_.Update(key.subtitle, debounceSamples_,
			[](const SubtitleState& a, const SubtitleState& b)
			{
				if (a.detected != b.detected || a.moved != b.moved || a.fromTopBar != b.fromTopBar)
					return false;
				if (a.moved && std::abs(a.deltaY - b.deltaY) >= kSubtitleShiftEpsilonPx)
					return false;
				return true;
			}))
		{
			if (detailed)
			{
				if (key.subtitle.moved)
				{
					const int32_t mag = std::abs(key.subtitle.deltaY);
					std::string msg;
					if (key.subtitle.deltaY < 0)
						msg = "Subtitles: moved up " + std::to_string(mag) + " px into picture";
					else if (key.subtitle.deltaY > 0)
						msg = "Subtitles: moved down " + std::to_string(mag) + " px" +
							(key.subtitle.fromTopBar ? " from top bar" : " into picture");
					else
						msg = "Subtitles: positioned inside picture";
					Emit(Category::Subtitles, msg, nowMs);
				}
				else if (key.subtitle.detected)
				{
					Emit(Category::Subtitles, "Subtitles: detected", nowMs);
				}
				else if (prevSub.detected || prevSub.moved)
				{
					Emit(Category::Subtitles, "Subtitles: cleared", nowMs);
				}
			}
		}

		// 3. Cadence & Display Refresh & De-judder
		const CadenceState prevCadence = cadenceCh_.Value();
		if (cadenceCh_.Update(key.cadence, debounceSamples_,
			[](const CadenceState& a, const CadenceState& b)
			{
				return a.locked == b.locked &&
					a.acquiring == b.acquiring &&
					(!a.locked || RatesWithinTolerance(a.filmHz, b.filmHz));
			}))
		{
			if (key.cadence.locked)
				Emit(Category::CadenceRefresh, "Cadence: " + FormatHz(key.cadence.filmHz) + " film locked", nowMs);
			else if (prevCadence.locked)
				Emit(Category::CadenceRefresh, "Cadence: film lock released", nowMs);
			else if (detailed && key.cadence.acquiring)
				Emit(Category::CadenceRefresh, "Cadence: acquiring film lock", nowMs);
		}

		const double prevRefresh = refreshCh_.Value();
		if (refreshCh_.Update(key.displayRefreshHz, debounceSamples_, &RatesWithinTolerance))
		{
			if (key.displayRefreshHz > 0.0)
			{
				if (prevRefresh > 0.0)
					Emit(Category::CadenceRefresh, "Display refresh: " + FormatHz(prevRefresh) + " -> " + FormatHz(key.displayRefreshHz), nowMs);
				else
					Emit(Category::CadenceRefresh, "Display refresh: " + FormatHz(key.displayRefreshHz), nowMs);
			}
		}

		if (dejudderCh_.Update(key.dejudderReason, debounceSamples_,
			[](uint8_t a, uint8_t b) { return a == b; }))
		{
			if (detailed)
				Emit(Category::CadenceRefresh, std::string("De-judder: ") + DejudderReasonLabel(key.dejudderReason), nowMs);
		}

		// 4. Source Re-base & Warmup
		const RebaseState prevRebase = rebaseCh_.Value();
		if (rebaseCh_.Update(key.rebase, debounceSamples_,
			[](const RebaseState& a, const RebaseState& b)
			{
				return a.engaged == b.engaged &&
					std::fabs(a.factorY - b.factorY) < kRebaseFactorEpsilon &&
					std::fabs(a.factorX - b.factorX) < kRebaseFactorEpsilon;
			}))
		{
			if (key.rebase.engaged)
			{
				std::string msg = "Re-base: engaged " + FormatFactor(key.rebase.factorY);
				if (std::fabs(key.rebase.factorX - key.rebase.factorY) >= kRebaseFactorEpsilon)
					msg += " x " + FormatFactor(key.rebase.factorX);
				Emit(Category::SourceRebase, msg, nowMs);
			}
			else if (prevRebase.engaged)
			{
				Emit(Category::SourceRebase, "Re-base: released (native)", nowMs);
			}
		}

		if (rebaseWarmupCh_.Update(snap.rebaseWarmupPending, debounceSamples_,
			[](bool a, bool b) { return a == b; }))
		{
			if (detailed && snap.rebaseWarmupPending)
				Emit(Category::SourceRebase, "Re-base: warming up shaders", nowMs);
		}

		// 5. Resync & DV Relatch
		if (snap.resyncSeq > lastResyncSeq_)
		{
			lastResyncSeq_ = snap.resyncSeq;
			if (detailed)
				Emit(Category::Resync, "Resync: stream re-latched", nowMs);
		}
		else if (snap.resyncSeq < lastResyncSeq_)
		{
			lastResyncSeq_ = snap.resyncSeq;
		}

		if (snap.dvRelatchCount > lastDvRelatchCount_)
		{
			lastDvRelatchCount_ = snap.dvRelatchCount;
			if (detailed)
				Emit(Category::DolbyVision, "Dolby Vision: metadata re-latched", nowMs);
		}
		else if (snap.dvRelatchCount < lastDvRelatchCount_)
		{
			lastDvRelatchCount_ = snap.dvRelatchCount;
		}

		// 6. Dolby Vision tunnel / mapping / handoff
		if (dvCh_.Update(key.dv, debounceSamples_,
			[](const DvState& a, const DvState& b)
			{
				return a.tunnelActive == b.tunnelActive &&
					a.rgbFallback == b.rgbFallback &&
					a.vpMapping == b.vpMapping &&
					a.dolbyStyle == b.dolbyStyle &&
					a.handedOff == b.handedOff;
			}))
		{
			if (key.dv.handedOff)
				Emit(Category::DolbyVision, "Dolby Vision: handed off to HDR10 path", nowMs);
			else if (key.dv.rgbFallback)
				Emit(Category::DolbyVision, "Dolby Vision: SDR passthrough", nowMs);
			else if (key.dv.tunnelActive)
			{
				if (key.dv.vpMapping && key.dv.dolbyStyle)
					Emit(Category::DolbyVision, "Dolby Vision: tunnel locked (VP Dolby-style)", nowMs);
				else if (key.dv.vpMapping)
					Emit(Category::DolbyVision, "Dolby Vision: tunnel locked (VP mapping)", nowMs);
				else
					Emit(Category::DolbyVision, "Dolby Vision: tunnel locked (standard)", nowMs);
			}
			else
				Emit(Category::DolbyVision, "Dolby Vision: tunnel off", nowMs);
		}

		// 7. Effective HDR / SDR signal mode
		if (hdrCh_.Update(key.hdr, debounceSamples_,
			[](const HdrState& a, const HdrState& b)
			{
				return a.inputMode == b.inputMode && a.inferred == b.inferred;
			}))
		{
			if (key.hdr.inputMode != HdrMode::Unknown)
			{
				std::string msg = std::string("Signal: ") + HdrModeLabel(key.hdr.inputMode);
				if (key.hdr.inferred && key.hdr.inputMode != HdrMode::Sdr)
					msg += " (inferred)";
				Emit(Category::Hdr, msg, nowMs);
			}
		}

		// 8. LED Dynamic Drive
		const LedState prevLed = ledCh_.Value();
		if (ledCh_.Update(key.led, debounceSamples_,
			[](const LedState& a, const LedState& b)
			{
				return a.active == b.active &&
					a.drivingProjector == b.drivingProjector &&
					a.levelBucket == b.levelBucket;
			}))
		{
			if (key.led.active != prevLed.active || key.led.drivingProjector != prevLed.drivingProjector)
			{
				if (key.led.active)
				{
					std::string msg = key.led.drivingProjector ? "Dynamic Drive: active" : "Dynamic Drive: dry-run";
					if (key.led.levelBucket >= 0)
						msg += " (" + std::to_string(key.led.levelBucket) + "%)";
					Emit(Category::LedDrive, msg, nowMs);
				}
				else
				{
					Emit(Category::LedDrive, "Dynamic Drive: off", nowMs);
				}
			}
			else if (detailed && key.led.active && key.led.levelBucket >= 0 && key.led.levelBucket != prevLed.levelBucket)
			{
				Emit(Category::LedDrive, "Dynamic Drive: LED " + std::to_string(key.led.levelBucket) + "%", nowMs);
			}
		}

		// 9. Plain-English fallback notices
		const std::string heading(snap.fallbackHeading);
		if (heading != lastFallbackHeading_)
		{
			lastFallbackHeading_ = heading;
			const std::vector<HeadingEntry> currentEntries = ExtractHeadingEntries(heading);
			std::set<std::string> nextActive;
			for (const HeadingEntry& item : currentEntries)
			{
				nextActive.insert(item.id);
				if (activeFallbackIds_.count(item.id) == 0)
				{
					const std::string plain = formatFallback ? formatFallback(item.id, heading) : item.id;
					Emit(Category::Fallback, "Fallback: " + plain, nowMs);
				}
			}
			activeFallbackIds_.swap(nextActive);
		}

		return emitSerial_ != beforeSerial;
	}

	bool Model::Tick(uint64_t nowMs)
	{
		if (entries_.empty())
			return false;

		bool changed = false;
		std::vector<ToastEntry> alive;
		alive.reserve(entries_.size());
		for (ToastEntry& entry : entries_)
		{
			if (nowMs >= entry.expiresMs)
			{
				changed = true;
				continue;
			}
			float nextAlpha = 1.0f;
			if (nowMs > entry.fadeStartMs && entry.expiresMs > entry.fadeStartMs)
			{
				const double remaining = static_cast<double>(entry.expiresMs - nowMs);
				const double span = static_cast<double>(entry.expiresMs - entry.fadeStartMs);
				nextAlpha = static_cast<float>(RampMath::Clamp01(remaining / span));
			}
			const int prevByte = static_cast<int>(std::lround(entry.alpha * 255.0f));
			const int nextByte = static_cast<int>(std::lround(nextAlpha * 255.0f));
			if (prevByte != nextByte)
				changed = true;
			entry.alpha = nextAlpha;
			alive.push_back(std::move(entry));
		}
		entries_.swap(alive);
		return changed;
	}

	Model::StateKey Model::ExtractState(const LiveActivitySnapshot& snap)
	{
		StateKey k;
		k.activeAspect = std::isfinite(snap.activePictureAspect) && snap.activePictureAspect > 0.0
			? snap.activePictureAspect : 0.0;
		k.anamorphicScale = ValidAnamorphicScale(snap.anamorphicScale) ? snap.anamorphicScale : 1.0;
		k.screen.configured = snap.configuredScreenActive;
		k.screen.aspect = std::isfinite(snap.screenPhysicalAspect) && snap.screenPhysicalAspect > 0.0
			? snap.screenPhysicalAspect : 0.0;
		k.nlsMode = snap.nlsMode <= static_cast<uint8_t>(NlsState::SafeFit)
			? static_cast<NlsState>(snap.nlsMode) : NlsState::Off;
		k.crop = { snap.sourceCropWidth, snap.sourceCropHeight, snap.targetCropWidth, snap.targetCropHeight };
		k.subtitle = { snap.subtitleDetected, snap.subtitleMoved, snap.subtitleDeltaY, snap.subtitleFromTopBar };
		k.cadence.locked = std::isfinite(snap.pulldownFilmHz) && snap.pulldownFilmHz > 0.0;
		k.cadence.acquiring = !k.cadence.locked && snap.pulldownAcquiring;
		k.cadence.filmHz = k.cadence.locked ? snap.pulldownFilmHz : 0.0;
		k.displayRefreshHz = std::isfinite(snap.displayRefreshHz) && snap.displayRefreshHz > 0.0
			? snap.displayRefreshHz : 0.0;
		k.dejudderReason = snap.dejudderReason;
		const double fy = std::isfinite(snap.rebaseFactorY) && snap.rebaseFactorY > 0.0 ? snap.rebaseFactorY : 1.0;
		const double fx = std::isfinite(snap.rebaseFactorX) && snap.rebaseFactorX > 0.0 ? snap.rebaseFactorX : fy;
		k.rebase.engaged = std::fabs(fy - 1.0) >= kRebaseFactorEpsilon || std::fabs(fx - 1.0) >= kRebaseFactorEpsilon;
		k.rebase.factorY = k.rebase.engaged ? fy : 1.0;
		k.rebase.factorX = k.rebase.engaged ? fx : 1.0;
		k.dv = { snap.dvTunnelActive, snap.dvTunnelRgbFallback, snap.dvVpMapping, snap.dvDolbyStyle, snap.dvTunnelHandedOff };
		k.hdr.inputMode = snap.inputHdrMode <= static_cast<uint8_t>(HdrMode::DolbyVision)
			? static_cast<HdrMode>(snap.inputHdrMode) : HdrMode::Unknown;
		k.hdr.inferred = snap.hdrInferred;
		k.led.active = snap.ledDriveActive;
		k.led.drivingProjector = snap.ledDrivingProjector;
		k.led.levelBucket = BucketLedLevel(snap.ledLevel);
		return k;
	}

	void Model::InitChannels(const StateKey& key, const LiveActivitySnapshot& snap)
	{
		aspectCh_.Reset(key.activeAspect);
		anamorphicCh_.Reset(key.anamorphicScale);
		screenCh_.Reset(key.screen);
		nlsCh_.Reset(key.nlsMode);
		cropCh_.Reset(key.crop);
		subtitleCh_.Reset(key.subtitle);
		cadenceCh_.Reset(key.cadence);
		refreshCh_.Reset(key.displayRefreshHz);
		dejudderCh_.Reset(key.dejudderReason);
		rebaseCh_.Reset(key.rebase);
		rebaseWarmupCh_.Reset(snap.rebaseWarmupPending);
		dvCh_.Reset(key.dv);
		hdrCh_.Reset(key.hdr);
		ledCh_.Reset(key.led);
		lastResyncSeq_ = snap.resyncSeq;
		lastDvRelatchCount_ = snap.dvRelatchCount;
		lastFallbackHeading_ = snap.fallbackHeading;
		activeFallbackIds_.clear();
		for (const HeadingEntry& item : ExtractHeadingEntries(lastFallbackHeading_))
			activeFallbackIds_.insert(item.id);
	}

	void Model::Emit(Category category, const std::string& text, uint64_t nowMs)
	{
		const uint64_t totalMs = static_cast<uint64_t>(ClampSeconds(config_.displaySeconds)) * 1000ull;
		const uint64_t fadeMs = totalMs / 2ull < kFadeOutDurationMs ? (totalMs / 2ull) : kFadeOutDurationMs;
		const uint64_t expiresMs = nowMs + totalMs;
		const uint64_t fadeStartMs = expiresMs - fadeMs;

		if (!entries_.empty() && entries_.back().text == text && entries_.back().category == category)
		{
			entries_.back().createdMs = nowMs;
			entries_.back().fadeStartMs = fadeStartMs;
			entries_.back().expiresMs = expiresMs;
			entries_.back().alpha = 1.0f;
			++emitSerial_;
			return;
		}

		while (entries_.size() >= kMaxVisibleEntries)
			entries_.erase(entries_.begin());

		ToastEntry entry;
		entry.id = ++nextEntryId_;
		entry.category = category;
		entry.text = text;
		entry.createdMs = nowMs;
		entry.fadeStartMs = fadeStartMs;
		entry.expiresMs = expiresMs;
		entry.alpha = 1.0f;
		entries_.push_back(std::move(entry));
		++emitSerial_;
	}
}
