// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// The source-resolution worker's side of P14 (doc 61 section 2.2, SID-2): for each analysed frame, build the frame-level quality
// sample, run the ABR step detector, submit the classical votes, evaluate the consensus and publish the held-state record.
//
// Owned and called by ONE thread (the monitor's analysis worker, under its evidence mutex); the HeldState it publishes into is
// the only thing other threads touch. Rebase requests the consensus makes go through a DeferredIndicatorPort: they are recorded
// in the record as per-axis generations and the RENDER side applies each exactly once (RebaseApplier), so this thread never
// writes the Indicator. The one-time notice text is kept here for the render thread to take (TakeNotice).
//
// Quality field: the classical monitor's smoothed bitrate quality is combined with the event-anchored stream LEVEL (1 until an
// ABR event; a confirmed Drop lowers it by the event's magnitude, a Rise raises it), so a rendition switch reaches the quality
// tier within one dwell and does not drift back while the stream stays low. Header-only, C++14, no clock.
#include <VP-V/modules/input/source_analysis/identity/AbrNoticePolicy.h>
#include <VP-V/modules/input/source_analysis/identity/AbrStepDetector.h>
#include <VP-V/modules/input/source_analysis/identity/FrameQuality.h>
#include <VP-V/modules/input/source_analysis/identity/SourceGeometryProduct.h>
#include <VP-V/modules/input/source_analysis/identity/SourceGeometryView.h>
#include <VP-V/modules/input/source_analysis/identity/SourceIdConsensus.h>
#include <VP-V/modules/input/source_analysis/identity/SourceIdProduct.h>
#include <VP-V/modules/input/source_analysis/identity/SourceIdVote.h>
#include <VP-V/modules/input/source_analysis/identity/shared/SourceQuality.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace SourceIdentity
{
	struct PipelineSettings
	{
		Settings consensus;
		AbrStepDetector::Settings detector;
		NoticePolicy::Settings notice;
		VoteSettings vote;
		FrameQuality::Settings quality;

		PipelineSettings()
		{
			// The monitor analyses about 2 frames per second (not the detector's default 4): windows of 1 s keep >= 2 samples.
			detector.preWindowUs = 1000000;
			detector.postWindowUs = 1000000;
			detector.confirmUs = 500000;
			detector.minSamples = 2;
			detector.stableMad = 0.08;
		}
		// A record older than this is stale. 0 = derived: twice the longest classical vote expiry (never a fixed number).
		int64_t maxAgeUs = 0;

		int64_t MaxAgeUs() const
		{
			if (maxAgeUs > 0)
				return maxAgeUs;
			int64_t longest = 0;
			for (int v = 0; v <= static_cast<int>(VoterId::BitrateQuality); ++v)
				longest = (std::max)(longest, consensus.maxEvidenceAgeUs[v]);
			return 2 * longest;
		}
	};

	// Records the consensus's rebase requests instead of acting on them (the render side applies them, once per generation).
	class DeferredIndicatorPort : public IndicatorPort
	{
	public:
		struct Request { int axis; uint64_t fromSeq; uint8_t cause; };
		void AdvanceRebase(int axis, uint64_t fromSeq, const char* cause) override
		{
			Request r;
			r.axis = axis;
			r.fromSeq = fromSeq;
			r.cause = RebaseCauseCode(cause ? cause : "");
			requests_.push_back(r);
		}
		std::vector<Request> TakeRequests()
		{
			std::vector<Request> out;
			out.swap(requests_);
			return out;
		}

	private:
		std::vector<Request> requests_;
	};

	// The chain voter's view of a sealed P14g record: the CONFIDENT (applied) axes with the record's confidence, and the applied kernel when
	// it is verified (the reading sets an applied kernel only above its confidence setting) mapped to the classical kernel index. An UNSURE
	// axis carries no applied value and is not voted. `seq` is the EVALUATION the record came from: the consensus counts distinct ones.
	inline ChainReading ChainReadingOf(const Geometry::Record& g)
	{
		ChainReading r;
		r.valid = true;
		r.seq = g.evalSeq;
		r.timeUs = g.evalTimeUs;
		// Which axes carry a claim, and their applied values, is the view's definition (SourceGeometryView.h, ConfidentOf).
		const Geometry::ConfidentGeometry l = Geometry::ConfidentOf(g, Geometry::Delivered());
		for (int a = 0; a < 2; ++a)
			if (l.axis[a].confident)
			{
				r.axis[a].confident = true;
				r.axis[a].ratio = l.axis[a].ratio;
				r.axis[a].confidence = l.axis[a].conf;
			}
		for (int a = 0; a < 2 && r.kernelClassical < 0; ++a)
			if (l.axis[a].confident && l.axis[a].kernel.Known())
			{
				const int k = ChainKernelToClassical(l.axis[a].kernel.index);
				if (k >= 0)
				{
					r.kernelClassical = k;
					r.kernelConf = l.axis[a].kernel.conf;
				}
			}
		return r;
	}

	struct FrameInput
	{
		uint64_t seq = 0;
		int64_t timeUs = 0;                         // source (frame clock) time, non-decreasing
		uint64_t streamKey = 0;                     // the Indicator's FULL/era counter (0 = not driven)
		ClassicalReading classical;                 // the monitor snapshot, copied by the call site
		double deliveredRatio = 0.0;                // THIS frame's reading (<= 0 = none)
		std::vector<FrameQuality::TileNoise> noise; // the frame's informative tiles, measured by FrameQuality::MeasureNoise
		double apl = 0.5;                           // mean luma 0..1
		bool blank = false, cut = false, fade = false;
		int nativeHeight = 0;                       // for the notice wording (0 = unknown)
		float quantStepCodes = 1.0f;
		float effectiveBits = 10.0f;
		uint8_t bitDepthOrigin = 0;
		bool sprtActive = false;
	};

	class Pipeline
	{
	public:
		Pipeline() : Pipeline(PipelineSettings()) {}
		explicit Pipeline(const PipelineSettings& s)
			: s_(s), consensus_(s.consensus), detector_(s.detector), notice_(s.notice), signal_(s.quality) {}

		void SetConsensusOn(bool on) { consensusOn_ = on; }
		// Stage S2 (OD-1 = owner decision A): FORCES ON the block on ClassicalResolution entering upscaled alone; it is applied anyway whenever the chain voter is wired (SID fix M3), so false only matters without a chain.
		void SetBlockClassicalAloneEntry(bool on)
		{
			s_.consensus.blockClassicalAloneEntry = on;
			consensus_.SetBlockClassicalAloneEntry(on);
		}
		// The P14g holder the chain estimator publishes into (nullptr = no chain voter). Any thread; the worker reads it.
		void SetGeometrySource(const Geometry::HeldState* source) { geometry_.store(source, std::memory_order_release); }
		const Geometry::HeldState* GeometrySource() const { return geometry_.load(std::memory_order_acquire); }
		// The first source sequence of the current era (set by Discontinuity): a P14g record sealed below it is from before the
		// discontinuity and is never used, whatever its stream key (the ring keeps the old record until the writer publishes its
		// reset). Any thread (the monitor reads it too).
		uint64_t GeometryFloor() const { return geometryFloor_.load(std::memory_order_acquire); }
		// SHADOW: the record is published (P14) and the would-be changes are logged, but the classical decision stands.
		void SetShadow(bool on) { shadow_ = on; }
		void SetNoticeEnabled(bool on)
		{
			s_.notice.enabled = on;
			notice_.SetEnabled(on);
		}
		const PipelineSettings& Settings_() const { return s_; }

		// FULL / new title or source: everything back to native/unknown, the held records dropped. `streamKey` is the Indicator's
		// FULL/era counter (it re-arms the one-time notice).
		// `seq` = the first source sequence of the new era (records of the chain estimator sealed below it are ignored).
		void Discontinuity(uint64_t seq, uint64_t streamKey)
		{
			geometryFloor_.store(seq, std::memory_order_release);
			lastCutSeq_ = 0;
			consensus_.Discontinuity(seq);
			detector_.Reset();
			signal_.Reset();
			level_ = 1.0;
			haveEvent_ = false;
			latchedMask_ = 0;
			rebaseGen_[0] = rebaseGen_[1] = 0;
			rebaseCause_[0] = rebaseCause_[1] = 0;
			noticeFired_ = false;
			++discontinuities_;
			haveTitle_ = true;
			titleKey_ = streamKey;
			notice_.NewTitle(streamKey);
			held_.Reset();
			lastQuality_ = 1.0;
		}

		// One analysed frame. Publishes the record and returns it. `qualityOverride` (replay from the SRM history CSV): the
		// frame quality recorded then, used instead of measuring it from `in.noise`.
		Record Push(const FrameInput& in, const double* qualityOverride = nullptr)
		{
			if (!haveTitle_)
			{
				haveTitle_ = true;
				titleKey_ = in.streamKey;
				notice_.NewTitle(in.streamKey);
			}
			lastQuality_ = qualityOverride ? *qualityOverride : signal_.Push(in.deliveredRatio, in.noise);
			QualitySample sample;
			sample.seq = in.seq;
			sample.timeUs = in.timeUs;
			sample.quality = lastQuality_;
			sample.deliveredRatio = in.deliveredRatio;
			sample.apl = in.apl;
			sample.blank = in.blank;
			sample.cut = in.cut;
			sample.fade = in.fade;
			AbrEvent event;
			if (detector_.Push(sample, event))
			{
				lastEvent_ = event;
				haveEvent_ = true;
				eventCount_++;
				consensus_.NoteAbrBoundary(event);
				level_ = event.direction == AbrDirection::Drop ? (std::max)(0.0, level_ - event.magnitude)
					: (std::min)(1.0, level_ + event.magnitude);
			}

			ClassicalReading c = in.classical;
			c.seq = in.seq;
			c.timeUs = in.timeUs;
			if (c.reading)
				c.bitrateQuality = VpUnit::SourceQuality::Combine(c.bitrateQuality, level_);   // U12
			consensus_.Submit(ClassicalResolutionVote(c));
			consensus_.Submit(ClassicalKernelVote(c, s_.vote));
			consensus_.Submit(BitrateQualityVote(c, s_.vote));

			// The chain voter: the latest sealed P14g record with evalSeq <= this frame (lag <= one evaluation), when it is fresh, of this
			// stream and of this unit version. Anything else submits an empty vote: the classical voters decide. An UNSURE axis is not voted.
			if (in.cut)
				lastCutSeq_ = in.seq;
			bool chainVoted = false;
			float chainQuantStep = 0.0f;
			float chainEffectiveBits = 0.0f;
			uint8_t chainBitDepthOrigin = 0;
			const Geometry::HeldState* geometry = geometry_.load(std::memory_order_acquire);
			if (geometry != nullptr)
			{
				ChainReading cr;
				Geometry::Record g;
				if (geometry->ReadLatest(in.seq, g) && g.evalSeq >= geometryFloor_.load(std::memory_order_acquire) &&
					g.Cause(in.seq, in.timeUs) == 0u && (in.streamKey == 0 || g.streamKey == 0 || g.streamKey == in.streamKey))
				{
					cr = ChainReadingOf(g);
					cr.timeUs = in.timeUs;
					chainVoted = cr.axis[0].confident || cr.axis[1].confident;
					if ((shadow_ || (g.flags & Geometry::kFlagShadow) == 0) &&
						g.evalSeq >= lastCutSeq_ &&
						g.bitDepthOrigin != 0u && g.quantStepCodes > 0.0f && g.effectiveBits > 0.0f)
					{
						chainQuantStep = g.quantStepCodes;
						chainEffectiveBits = g.effectiveBits;
						chainBitDepthOrigin = g.bitDepthOrigin;
					}
				}
				consensus_.Submit(ChainVote(cr));
			}

			// SID fix M3 (owner decision A, OD 11-11 08:59 / 09:05, doc 115 row 8: classical alone never switches): whenever the chain
			// voter is wired (two detectors exist), classical alone may not step an axis lower; the explicit setter can still force it
			// on without a chain. With no chain voter the consensus keeps its W1 classical-only behaviour.
			consensus_.SetBlockClassicalAloneEntry(s_.consensus.blockClassicalAloneEntry || geometry != nullptr);
			DeferredIndicatorPort port;
			const Result result = consensus_.Evaluate(in.seq, in.timeUs, &port);
			latchedMask_ = static_cast<uint8_t>(latchedMask_ | result.changedMask);
			if (result.changedMask != 0)
				++consensusGen_;
			for (const DeferredIndicatorPort::Request& r : port.TakeRequests())
			{
				++rebaseGen_[r.axis];
				rebaseCause_[r.axis] = r.cause;
			}

			if (haveEvent_ && lastEvent_.direction == AbrDirection::Drop)
			{
				NoticeContext ctx;
				if (in.nativeHeight > 0 && result.Changed(Field::AxisV) && result.before.ratioV > result.value.ratioV)
				{
					ctx.fromHeight = static_cast<int>(result.before.ratioV * in.nativeHeight + 0.5);
					ctx.toHeight = static_cast<int>(result.value.ratioV * in.nativeHeight + 0.5);
				}
				std::string text;
				if (notice_.Consider(lastEvent_, result, text, ctx))
				{
					std::lock_guard<std::mutex> g(noticeMutex_);
					noticeText_ = text;
					++noticeSerial_;
					noticeFired_ = true;
				}
			}

			Record r;
			r.flags = static_cast<uint16_t>((consensusOn_ ? kFlagConsensusOn : 0) | (shadow_ ? kFlagShadow : 0) | (in.classical.reading ? kFlagReading : 0) |
				(haveEvent_ && lastEvent_.direction == AbrDirection::Drop ? kFlagDropEventSeen : 0) |
				(noticeFired_ ? kFlagNoticeFired : 0) | (chainVoted ? kFlagChainVote : 0));
			r.seq = in.seq;
			r.timeUs = in.timeUs;
			r.consensusGen = consensusGen_;
			r.streamKey = in.streamKey;
			r.maxAgeUs = s_.MaxAgeUs();
			r.ratioH = static_cast<float>(result.value.ratioH);
			r.ratioV = static_cast<float>(result.value.ratioV);
			r.kernel = result.value.kernel;
			r.codec = static_cast<uint8_t>(result.value.codec);
			r.tier = static_cast<int8_t>(result.value.qualityTier);
			r.quality = static_cast<float>(c.reading ? c.bitrateQuality : 1.0);
			r.level = static_cast<float>(level_);
			r.latched = latchedMask_;
			for (int i = 0; i < kFieldCount; ++i)
			{
				r.reason[i] = static_cast<uint8_t>(ReasonOf(result.field[i].reason));
				r.confidence[i] = static_cast<float>(result.field[i].support);
			}
			if (haveEvent_)
			{
				r.abrDirection = lastEvent_.direction == AbrDirection::Drop ? 1 : 2;
				r.abrTimeUs = lastEvent_.timeUs;
				r.abrMagnitude = static_cast<float>(lastEvent_.magnitude);
				r.abrRatioStep = static_cast<float>(lastEvent_.ratioStep);
				r.abrConfidence = static_cast<float>(lastEvent_.confidence);
			}
			r.noticeSerial = noticeSerial_;
			r.rebaseGen[0] = rebaseGen_[0];
			r.rebaseGen[1] = rebaseGen_[1];
			r.rebaseCause[0] = rebaseCause_[0];
			r.rebaseCause[1] = rebaseCause_[1];
			r.discontinuities = discontinuities_;
			r.quantStepCodes = (in.quantStepCodes > 0.0f) ? in.quantStepCodes : 1.0f;
			r.effectiveBits = (in.effectiveBits > 0.0f) ? in.effectiveBits : 10.0f;
			r.bitDepthOrigin = in.bitDepthOrigin;
			if (!in.sprtActive)
			{
				if (in.bitDepthOrigin == 0u && in.classical.reading && in.effectiveBits > 0.0f)
				{
					r.effectiveBits = in.effectiveBits;
					r.quantStepCodes = static_cast<float>(std::exp2(10.0 - static_cast<double>(in.effectiveBits)));
					r.bitDepthOrigin = 1u;
				}
				if (!in.fade && !in.blank && chainBitDepthOrigin != 0u &&
					(r.bitDepthOrigin == 0u || (chainBitDepthOrigin >= 2u && (r.bitDepthOrigin < 2u || chainQuantStep > r.quantStepCodes))))
				{
					r.quantStepCodes = chainQuantStep;
					r.effectiveBits = chainEffectiveBits > 0.0f ? chainEffectiveBits : static_cast<float>(10.0 - std::log2(chainQuantStep));
					r.bitDepthOrigin = chainBitDepthOrigin;
				}
			}
			held_.Publish(r);
			lastResult_ = result;
			return r;
		}

		HeldState& Held() { return held_; }
		const HeldState& Held() const { return held_; }
		double LastFrameQuality() const { return lastQuality_; }
		double LastNoise() const { return signal_.LastNoise(); }
		uint64_t Events() const { return eventCount_; }
		const AbrEvent& LastEvent() const { return lastEvent_; }
		bool HasEvent() const { return haveEvent_; }
		const Result& LastResult() const { return lastResult_; }
		const Stats& ConsensusStats() const { return consensus_.GetStats(); }
		const AbrStepDetector& Detector() const { return detector_; }

		// Render thread: the one-time notice. True once per firing (`seen` is the caller's last serial).
		bool TakeNotice(uint64_t& seen, std::string& text) const
		{
			std::lock_guard<std::mutex> g(noticeMutex_);
			if (noticeSerial_ == seen)
				return false;
			seen = noticeSerial_;
			text = noticeText_;
			return true;
		}

	private:
		PipelineSettings s_;
		Consensus consensus_;
		AbrStepDetector detector_;
		NoticePolicy notice_;
		FrameQuality::Signal signal_;
		HeldState held_;
		std::atomic<const Geometry::HeldState*> geometry_{ nullptr };
		std::atomic<uint64_t> geometryFloor_{ 0 };
		uint64_t lastCutSeq_ = 0;
		bool consensusOn_ = false;
		bool shadow_ = false;
		double level_ = 1.0;
		double lastQuality_ = 1.0;
		bool haveEvent_ = false;
		AbrEvent lastEvent_;
		uint64_t eventCount_ = 0;
		uint8_t latchedMask_ = 0;
		uint64_t consensusGen_ = 0;
		uint32_t rebaseGen_[2] = {};
		uint8_t rebaseCause_[2] = {};
		uint32_t discontinuities_ = 0;
		bool haveTitle_ = false;
		uint64_t titleKey_ = 0;
		bool noticeFired_ = false;
		mutable std::mutex noticeMutex_;
		std::string noticeText_;
		uint64_t noticeSerial_ = 0;
		Result lastResult_;
	};
}
