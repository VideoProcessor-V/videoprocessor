// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include <pch.h>
#include "LedDriveModule.h"

#include <fstream>

#include <DebugLog.h>

#include <VP-V/core/Products.h>
#include <VP-V/modules/control/skeleton/SceneRecordReader.h>
#include <VP-V/modules/control/skeleton/SkeletonFacts.h>   // Demand(); not SkeletonAccess.h (hub header: no libplacebo in Lib)
#include <VP-V/modules/input/source_analysis/SourceFrameTap.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <iterator>
#include <sstream>

namespace LedDrive
{
	namespace
	{
		const char* ModeName(Mode mode)
		{
			return mode == Mode::Compensate ? "compensate" : mode == Mode::Script ? "script" :
				mode == Mode::PictureOnly ? "picture_only" : "log_only";
		}

		// Predictions are kept this many frames behind the current one, long
		// enough for the exact measurement of the same frame to come back.
		constexpr uint64_t PREDICTION_HISTORY = 64;
		// The correction ratio's smoothing window.
		constexpr double CORRECTION_WINDOW_MS = 3000.0;

		double Scaled(double code, double ratio)
		{
			return std::max(0.0, std::min(16.0 + (code - 16.0) * ratio, 255.0));
		}

		using Commands = std::vector<std::pair<std::string, int>>;
		const char* const CUSTOM_CHANNELS[3] = { "LDCR", "LDCG", "LDCB" };

		// Into the custom dim: all three colours to the value that matches
		// LPW1 at the fade-to-black floor, custom mode on, then down - in one
		// move for all three, or the colours taking turns in small steps so
		// they are never more than one step apart.
		Commands CustomDimDown(const LedDriveConfig& led)
		{
			Commands commands;
			for (const char* channel : CUSTOM_CHANNELS) commands.push_back({ channel, led.ftbCustomStart });
			commands.push_back({ "LDMM", 1 });
			if (led.ftbCustomDim == FtbCustomDim::Turns)
			{
				for (int level = led.ftbCustomStart - led.ftbTurnStep; ; level -= led.ftbTurnStep)
				{
					level = std::max(level, led.ftbCustomFloor);
					for (const char* channel : CUSTOM_CHANNELS) commands.push_back({ channel, level });
					if (level == led.ftbCustomFloor) break;
				}
			}
			else
				for (const char* channel : CUSTOM_CHANNELS) commands.push_back({ channel, led.ftbCustomFloor });
			return commands;
		}

		// Out again as the picture returns: one command, standard dim mode,
		// back on LPW1 (the colour values are set again on the next entry).
		Commands CustomDimUp(const LedDriveConfig&)
		{
			return { { "LDMM", 0 } };
		}
	}

	LedDriveModule::LedDriveModule(const ProjectorConfig& projectorIn, const LedDriveConfig& ledIn,
		SerialPortFactory portFactoryIn, ClockPtr clockIn)
		: clock(clockIn ? std::move(clockIn) : SteadyClock()),
		projector(projectorIn), led(ledIn), portFactory(std::move(portFactoryIn)),
		flux(projectorIn.fluxTable), statsBuilder(ledIn), created(clock->Now()),
		compensator(ledIn, flux), modelledLevel(ledIn.ledCeiling), lookahead(*this),
		rawTransfer(std::make_shared<const RawTransfer>(IdentityRawTransfer()))
	{
		gain.knee = led.knee;
		gain.eotf = led.compensationEotf;
		cameraUseDriveAtomic.store(led.cameraUseDrive, std::memory_order_relaxed);
		idleRestoreEnabledAtomic.store(led.idleRestoreS > 0, std::memory_order_release);
		compensator.Reset(led.ledCeiling);
		ConfigureModelsLocked();
	}

	void LedDriveModule::ConfigureModelsLocked()
	{
		ledModel.SetSettle(projector.ledSettleMs);
		contrastModel.SetSettle(projector.cntrSettleMs);
		// The assist's ceiling: cntr_assist_max (62 until 7c-2's dump, the
		// planner's 7c-1 answer 3), never above cntr_max_usable.
		const int assistMax = std::max(50, std::min(led.cntrAssistMax, projector.cntrMaxUsable));
		pairing.Configure(led.compensationEotf, assistMax, led.cntrAssist, led.softwareFirst);
		// The highlight floor may use CNTR's headroom only up to where white
		// still fits on the DMD (dmd_clip_cntr; 7c-2).
		compensator.SetContrastHeadroom(led.cntrAssist ?
			std::pow(std::min(assistMax, DmdClipLocked()) / 50.0, led.compensationEotf) : 1.0);
		recovery.Configure(led, flux);
	}

	void LedDriveModule::FillLedLandingsLocked(int pendingLevel, std::vector<std::pair<double, double>>& landings,
		const DriverStatus* frameStatus) const
	{
		landings.clear();
		landings.reserve(commands.size() + 1);
		const int latency = LatencyFramesLocked();
		const double period = std::max(1.0, framePeriodMs);
		for (const Command& command : commands)
		{
			const double atMs = command.landMs >= 0.0 && lastFrameMs >= 0.0 ? command.landMs - lastFrameMs :
				(static_cast<double>(command.frame + latency) - static_cast<double>(frameIndex)) * period;
			landings.push_back({ std::max(0.0, atMs), LedFractionLocked(command.level) });
		}
		// This tick's LPW1, or (bug hunt 2) the one queued earlier and not yet
		// written, which this tick's replaces in the driver: lands led_latency_ms
		// after it goes out, at the driver's next send slot (from now, not from the
		// frame's display time).
		const int queued = pendingLevel >= 0 ? pendingLevel : queuedLight;
		if (queued >= 0 && driver)
		{
			const DriverStatus status = frameStatus ? *frameStatus : driver->Status();
			landings.push_back({ QueuedLightLandingMsLocked(status), LedFractionLocked(queued) });
		}
		std::stable_sort(landings.begin(), landings.end(),
			[](const std::pair<double, double>& a, const std::pair<double, double>& b) { return a.first < b.first; });
	}

	int LedDriveModule::CutLevelLocked() const
	{
		// audit 2026-10-16: never above the assist's ceiling (cntr_assist_max,
		// itself within cntr_max_usable), as for every other CNTR command.
		const int assistMax = std::max(50, std::min(led.cntrAssistMax, projector.cntrMaxUsable));
		return std::min(led.cutCntrLevel >= 50 ? led.cutCntrLevel : DmdClipLocked(), assistMax);
	}

	int LedDriveModule::DmdClipLocked() const
	{
		return projector.dmdClipCntr >= 50 ? projector.dmdClipCntr : std::max(50, projector.cntrMaxUsable);
	}

	bool LedDriveModule::Recovering() const
	{
		std::lock_guard<std::mutex> guard(mutex);
		return recovery.Active() || pendingRecovery;
	}

	double LedDriveModule::RecoveryDisplayed() const
	{
		std::lock_guard<std::mutex> guard(mutex);
		return recovery.Active() ? recovery.Displayed() : 1.0;
	}

	double LedDriveModule::IntentFloorShare(double shadowMinimumShare, double ambientBlackNits, double displayBlackNits)
	{
		double share = std::isfinite(shadowMinimumShare) ? std::max(0.0, std::min(1.0, shadowMinimumShare)) : 0.0;
		if (std::isfinite(ambientBlackNits) && std::isfinite(displayBlackNits) && displayBlackNits > 0.0 &&
			ambientBlackNits > displayBlackNits)
		{
			// One 1/6-stop step of the visible black (AmbientAdapt::kStepsPerStop).
			const double step = std::pow(2.0, 1.0 / 6.0) - 1.0;
			share = std::max(share, std::min(1.0, step * (ambientBlackNits - displayBlackNits) / displayBlackNits));
		}
		return share;
	}

	void LedDriveModule::ApplyIntentLimitsLocked()
	{
		intentFloorShare = IntentFloorShare(intentShadowShare, intentAmbientBlackNits, intentDisplayBlackNits);
		// The lowest whole level with at least that share of the ceiling's flux;
		// never above led_ceiling (the peak drive is never raised).
		intentFloorLevel = intentFloorShare > 0.0 ? flux.LevelFor(intentFloorShare, 0, led.ledCeiling) : 0;
		// No picture compensation / measurement / HDR output without measured curve: hold full drive.
		holdingFull = (hdrHold || !compensationAvailable || !measurementAvailable) && led.mode == Mode::Compensate;
		if (holdingFull || hdrHold)
		{
			intentFloorShare = 1.0;
			intentFloorLevel = led.ledCeiling;
		}
		compensator.SetIntentFloor(intentFloorLevel);
		UpdateHoldFallbackLocked();
	}

	void LedDriveModule::UpdateHoldFallbackLocked()
	{
		if (holdingFull && !compensationAvailable)
		{
			if (fallbacks.Engage(kHoldFallbackId, "held at full: picture compensation unavailable (" +
				(compensationUnavailableReason.empty() ? std::string("unknown") : compensationUnavailableReason) + ")"))
				DebugLog::Log("Dynamic Drive: LED held at full drive; picture compensation unavailable (%s)",
					compensationUnavailableReason.c_str());
		}
		else if (holdingFull && !measurementAvailable)
		{
			if (fallbacks.Engage(kHoldFallbackId, "held at full: measurement off (" +
				(measurementUnavailableReason.empty() ? std::string("unknown") : measurementUnavailableReason) + ")"))
				DebugLog::Log("Dynamic Drive: LED held at full drive; measurement off (%s)",
					measurementUnavailableReason.c_str());
		}
		else if (fallbacks.Release(kHoldFallbackId))
			DebugLog::Log("Dynamic Drive: picture compensation and measurement available again; the LED hold at full drive ends");
	}

	void LedDriveModule::UpdateCutJudgeFallbackLocked(bool known, const char* why)
	{
		// FIX-LED-CUT-U7: the cut comes only from the shared scene product (get-or-compute). A frame whose scene could not be got judges no
		// cut: a visible step down (Ctrl+I / Config "Fallbacks engaged", one event), released as soon as a scene is got again.
		if (!known)
		{
			const std::string cause = (why != nullptr && why[0] != 0) ? why : "unknown";
			if (fallbacks.Engage(kCutJudgeFallbackId, "no scene for the measured frame (" + cause + "): no cut judged"))
				DebugLog::Log("Dynamic Drive: no shared scene for the measured frame (%s); no cut judged until one is available", cause.c_str());
		}
		else if (fallbacks.Release(kCutJudgeFallbackId))
			DebugLog::Log("Dynamic Drive: shared scene available again; cuts judged");
	}

	void LedDriveModule::UpdateCutJudgeAheadFallbackLocked(bool known, const char* why)
	{
		// The look-ahead acquires the scene for the frame ahead (get-or-compute-and-publish); only a genuine failure lands here.
		// Judged once per walk: the first failing frame of a walk engages (its cause kept); known frames never release mid-walk.
		walkHadPredictions = true;
		if (known || walkFailed)
			return;
		walkFailed = true;
		const std::string cause = (why != nullptr && why[0] != 0) ? why : "unknown";
		if (fallbacks.Engage(kCutJudgeAheadFallbackId, "no scene for a look-ahead frame (" + cause + "): no cut predicted"))
			DebugLog::Log("Dynamic Drive: no shared scene for a look-ahead frame (%s); no cut predicted until one is available", cause.c_str());
	}

	void LedDriveModule::DeclareSceneDemand()
	{
		// FIX-LED-CUT-U7 C-4 (coordinator ruling 2026-11-15): the LED declares the P4 it needs for the scene verdict (the pair for frame n
		// is P4 at lag 0 and lag 1) as an external demand on the ONE registered renderer, so the lane keeps those records for the frames
		// the look-ahead asks about. Cheap no-op once declared (same host, generation and ahead need) or while no skeleton/renderer.
		// A renderer change (the skeleton erases the demand at GpuReleased / a dead renderer) shows as another host or another
		// registration generation: the declaration is then made again on the current one. Never per frame without a change.
		// GF-P3 (lead ruling, one ahead-depth mechanism; owner OD 2026-11-14): the declaration also carries the walk's need as
		// ConsumerDecl::aheadDepth (AheadNeedLocked: the walk's real frame count, 0 when this mode does not look ahead); the binder
		// caps it at its ceiling and shows the ceiling notice. A changed need is a changed declaration (made again, not per frame).
		// Called with `mutex` held (Start, SubmitMeasurement, SetLookaheadDepth).
		const uint8_t aheadNeed = AheadNeedLocked();
		const std::vector<const void*> owners = VpFrameAnalysis::SourceFrameTap::StoreOwners();
		const void* declared = demandHost.load(std::memory_order_acquire);
		Vpv::Skeleton::IExternalDemand* demand = owners.size() == 1 ? Vpv::Skeleton::Demand() : nullptr;
		// GF-P2b S3: a GPU-only reset of the same renderer erases the demand (GpuReleased) without moving the registration generation:
		// the skeleton's erase count of that host is part of the key, so the declaration is made again.
		if (declared != nullptr && owners.size() == 1 && owners[0] == declared &&
			VpFrameAnalysis::SourceFrameTap::Generation(declared) == demandGen.load(std::memory_order_acquire) &&
			aheadNeed == demandAhead && (demand == nullptr || demand->ExternalErasures(declared) == demandErasures))
			return;
		if (demand == nullptr)
			return;
		// GF-P3 MUST-10: a declaration on another renderer withdraws the old one first (one entry per module, never a dangling owner).
		if (declared != nullptr && declared != owners[0])
		{
			demand->ClearExternalDemand(declared, this);
			demandHost.store(nullptr, std::memory_order_release);
		}
		VpSkeleton::ConsumerDecl d;
		d.id = kSceneConsumerId;
		d.name = "LED look-ahead cut";
		VpSkeleton::AddConsume(d, VpSkeleton::kP4SourceStats, 0);
		VpSkeleton::AddConsume(d, VpSkeleton::kP4SourceStats, 1);
		d.aheadDepth = aheadNeed;
		// 15c-c8 (coordinator ruling 2026-11-15, the owner's demand-driven principle): an ENABLED drive (this module runs only then) needs the
		// lane's results, so its demand RAISES the lane and the frame-analysis store while declared (Ctrl+I "(demand: LED drive)"); Stop()
		// withdraws it. The configuration (analysis_lane, frame_analysis_store) is not changed.
		// GF-P2b S3: the erase count is read BEFORE the declaration, so an erase that races it moves the count and the next call re-declares.
		const uint64_t erasuresBefore = demand->ExternalErasures(owners[0]);
		demand->SetRaisingExternalDemand(owners[0], this, std::vector<VpSkeleton::ConsumerDecl>(1, d), std::vector<VpSkeleton::ProductId>(),
			std::string("LED drive"));
		demandGen.store(VpFrameAnalysis::SourceFrameTap::Generation(owners[0]), std::memory_order_release);
		demandErasures = erasuresBefore;
		demandAhead = aheadNeed;
		demandHost.store(owners[0], std::memory_order_release);
	}

	uint8_t LedDriveModule::AheadNeedLocked() const
	{
		// The frames past the frame on screen whose scene the walk asks for: the held walk depth (SetLookaheadDepth: raised at once,
		// lowered after the hold window), capped by led_lookahead_ms when set; 0 when this mode
		// does not look ahead (the walk measures nothing then, WantsPredictions). Not capped at the skeleton's ceiling: the binder does.
		if (!LookaheadWantedLocked())
			return 0;
		size_t depth = walkAheadSeen;
		if (led.ledLookaheadMs > 0)
			depth = std::min(depth, LedLookaheadFramesLocked());
		return static_cast<uint8_t>(std::min<size_t>(depth, UINT8_MAX));
	}

	double LedDriveModule::LookaheadHoldMsLocked() const
	{
		// How long the walks must stay shallower before the held need drops: led_lookahead_ms when set (the span the look-ahead is
		// asked to cover), else the span of the held depth at the source rate (the time the deeper walk's frames covered).
		if (led.ledLookaheadMs > 0)
			return static_cast<double>(led.ledLookaheadMs);
		const double periodMs = sourceFps > 0.0 ? 1000.0 / sourceFps : framePeriodMs;
		return static_cast<double>(walkAheadSeen) * std::max(1.0, periodMs);
	}

	void LedDriveModule::WithdrawSceneDemand()
	{
		const void* host = demandHost.exchange(nullptr, std::memory_order_acq_rel);
		if (host == nullptr)
			return;
		if (Vpv::Skeleton::IExternalDemand* demand = Vpv::Skeleton::Demand())
			demand->ClearExternalDemand(host, this);
	}

	void LedDriveModule::SetSceneReaderForTesting(SceneCutFn reader)
	{
		std::lock_guard<std::mutex> guard(sceneReaderMutex);
		sceneReader_ = std::move(reader);
	}

	SceneCutFn LedDriveModule::SceneReader() const
	{
		std::lock_guard<std::mutex> guard(sceneReaderMutex);
		return sceneReader_;
	}

	void LedDriveModule::SetSceneVerdictReaderForTesting(SceneVerdictFn reader)
	{
		std::lock_guard<std::mutex> guard(sceneReaderMutex);
		sceneVerdictReader_ = std::move(reader);
	}

	SceneVerdictFn LedDriveModule::SceneVerdictReader() const
	{
		std::lock_guard<std::mutex> guard(sceneReaderMutex);
		return sceneVerdictReader_;
	}

	bool LedDriveModule::ReadP11Blocks(uint64_t sourceSequence, P11BlockStats& out,
		std::vector<float>& scratchMean, std::vector<float>& scratchMax, std::vector<float>& scratchCov) const
	{
		if (sourceSequence == 0u || out.frameW <= 0 || out.frameH <= 0)
			return false;
		int gridW = 0, gridH = 0, blockSize = 16;
		if (!VpSkeleton::SceneRecordReader::AcquireP11BlockMeans(
			sourceSequence, out.frameW, out.frameH, scratchMean, scratchMax, scratchCov, gridW, gridH, blockSize))
			return false;
		out.blockMeanY = scratchMean.empty() ? nullptr : scratchMean.data();
		out.blockMaxY = scratchMax.empty() ? nullptr : scratchMax.data();
		out.blockCoverage = scratchCov.empty() ? nullptr : scratchCov.data();
		out.gridW = gridW;
		out.gridH = gridH;
		out.blockSize = blockSize;
		out.fullRange = false;   // RegionEvidence kMeanY is always 10-bit studio codes (64..940)
		return out.blockMeanY != nullptr && out.gridW > 0 && out.gridH > 0;
	}

	bool LedDriveModule::ReadPanSpeed(uint64_t sourceSequence, float& panSpeedPxPerFrame, int& frameWidth) const
	{
		if (sourceSequence == 0u || !cameraUseDriveAtomic.load(std::memory_order_relaxed))
			return false;
		return VpSkeleton::SceneRecordReader::AcquireCameraPan(sourceSequence, panSpeedPxPerFrame, frameWidth);
	}

	void LedDriveModule::SetCameraUseDrive(bool enabled)
	{
		std::lock_guard<std::mutex> guard(mutex);
		if (led.cameraUseDrive == enabled)
			return;
		led.cameraUseDrive = enabled;
		cameraUseDriveAtomic.store(enabled, std::memory_order_relaxed);
		compensator.Reconfigure(led, flux);
	}

	double LedDriveModule::LastPanDamping() const
	{
		std::lock_guard<std::mutex> guard(mutex);
		return compensator.LastPanDamping();
	}

	void LedDriveModule::SetCompensationAvailable(bool available, const std::string& reason)
	{
		std::lock_guard<std::mutex> guard(mutex);
		const std::string why = available ? std::string() : reason;
		if (available == compensationAvailable && why == compensationUnavailableReason)
			return;
		const bool wasHolding = holdingFull;
		compensationAvailable = available;
		compensationUnavailableReason = why;
		ApplyIntentLimitsLocked();
		StartHoldJumpLocked(wasHolding);
	}

	void LedDriveModule::StartHoldJumpLocked(bool wasHolding)
	{
		// The hold starts at once in Compensate mode: straight to full drive (a jump), not up the
		// ramp, so the uncompensated picture is dark for no longer than the LED's latency.
		// F137 / D-S1: in Script mode holdingFull is false so the script thread remains the single
		// owner of serial commands (sending ceiling + CNTR 50 once on hdrHold engage).
		if (holdingFull && !wasHolding && started && driver && applyGain)
		{
			compensator.Reset(led.ledCeiling);
			RecordInFlightLightLocked(led.ledCeiling, nullptr, nullptr);
			driver->SetLightJump(led.ledCeiling);
			queuedLight = led.ledCeiling;
		}
	}

	void LedDriveModule::SetHdrHold(bool hold)
	{
		{
			std::lock_guard<std::mutex> guard(mutex);
			if (hdrHold == hold)
				return;
			const bool wasHolding = holdingFull;
			hdrHold = hold;
			ApplyIntentLimitsLocked();
			StartHoldJumpLocked(wasHolding);
		}
		wake.notify_all();
	}

	bool LedDriveModule::HdrHoldActive() const
	{
		std::lock_guard<std::mutex> guard(mutex);
		return hdrHold;
	}

	void LedDriveModule::SetMeasurementAvailable(bool available, const std::string& reason)
	{
		std::lock_guard<std::mutex> guard(mutex);
		const std::string why = available ? std::string() : reason;
		if (available == measurementAvailable && why == measurementUnavailableReason)
			return;
		const bool wasHolding = holdingFull;
		measurementAvailable = available;
		measurementUnavailableReason = why;
		ApplyIntentLimitsLocked();
		StartHoldJumpLocked(wasHolding);
	}

	bool LedDriveModule::MeasurementAvailable() const
	{
		std::lock_guard<std::mutex> guard(mutex);
		return measurementAvailable;
	}

	bool LedDriveModule::CompensationAvailable() const
	{
		std::lock_guard<std::mutex> guard(mutex);
		return compensationAvailable;
	}

	bool LedDriveModule::HoldingFullForCompensation() const
	{
		std::lock_guard<std::mutex> guard(mutex);
		return holdingFull;
	}

	std::string LedDriveModule::CompensationUnavailableReason(bool slotOn, bool shaderLoaded, bool shaderEnabled)
	{
		if (!slotOn)
			return "slot drive.led_compensation is off";
		if (!shaderLoaded)
			return "the LED compensation shader did not load";
		if (!shaderEnabled)
			return "the LED compensation shader is disabled";
		return std::string();
	}

	namespace
	{
		template <typename StatusT>
		auto ReadDriverLinkLost(const StatusT& s, int) -> decltype(static_cast<bool>(s.linkLost))
		{
			return s.linkLost;
		}
		template <typename StatusT>
		bool ReadDriverLinkLost(const StatusT&, long)
		{
			return false;
		}
		double SafeLedFractionValue(double fraction, const LedDriveConfig& cfg)
		{
			if (std::isfinite(fraction) && fraction > 0.0)
				return (std::max)(fraction, 1e-4);
			const double maxLevel = static_cast<double>((std::max)(1, cfg.ledCeiling));
			return (std::min)(1.0, 1.0 / maxLevel);
		}
	}

	void LedDriveModule::SyncDriverFallbacks(bool framingDowngraded) const
	{
		if (framingDowngraded)
			fallbacks.Engage(kFramingFallbackId,
				"projector did not answer auto framing; downgraded to unacknowledged script bytes");
		else
			fallbacks.Release(kFramingFallbackId);
	}

	std::vector<FallbackStatus::Entry> LedDriveModule::FallbackEntries() const
	{
		std::vector<FallbackStatus::Entry> out;
		FallbackEntriesInto(out);
		return out;
	}

	void LedDriveModule::FallbackEntriesInto(std::vector<FallbackStatus::Entry>& out) const
	{
		bool hasDriver = false;
		bool framingDowngraded = false;
		bool linkLost = false;
		bool readBack = false;
		{
			std::lock_guard<std::mutex> guard(mutex);
			readBack = projector.readBack;
			if (driver)
			{
				hasDriver = true;
				const DriverStatus st = driver->Status();
				framingDowngraded = st.framingDowngraded;
				linkLost = live && ReadDriverLinkLost(st, 0);
			}
		}
		if (hasDriver)
		{
			SyncDriverFallbacks(framingDowngraded);
			// F129: on link loss, report "projector not following" when read-back is ON
			// and "projector connection lost" when read-back is OFF. With read-back OFF on a
			// healthy link, "unverified light" is reported in DynamicDriveHost::StatusText() only
			// (no permanent on-screen fallback notice).
			if (linkLost)
				fallbacks.Engage(kLinkFallbackId,
					readBack
						? "projector not following; holding lower of confirmed and in-flight gain while reconnecting"
						: "projector connection lost; holding lower of confirmed and in-flight gain while reconnecting");
			else
				fallbacks.Release(kLinkFallbackId);
		}
		fallbacks.EntriesInto(out);
	}

	void LedDriveModule::SetIntentLimits(double shadowMinimumShare, double ambientBlackNits)
	{
		std::lock_guard<std::mutex> guard(mutex);
		intentShadowShare = shadowMinimumShare;
		intentAmbientBlackNits = ambientBlackNits;
		ApplyIntentLimitsLocked();
	}

	void LedDriveModule::SetIntentLimits(double shadowMinimumShare, double ambientBlackNits, double displayBlackNits)
	{
		std::lock_guard<std::mutex> guard(mutex);
		intentShadowShare = shadowMinimumShare;
		intentAmbientBlackNits = ambientBlackNits;
		intentDisplayBlackNits = displayBlackNits;
		ApplyIntentLimitsLocked();
	}

	int LedDriveModule::IntentFloorLevel() const
	{
		std::lock_guard<std::mutex> guard(mutex);
		return intentFloorLevel;
	}

	double LedDriveModule::IntentFloorShareNow() const
	{
		std::lock_guard<std::mutex> guard(mutex);
		return intentFloorShare;
	}

	double LedDriveModule::LedFractionLocked(double level) const
	{
		const double ceiling = flux.Flux(led.ledCeiling);
		return ceiling > 0.0 ? flux.Flux(level) / ceiling : 1.0;
	}

	// Drops a CNTR still waiting for the port and puts the pairing back on
	// the last value the driver really sent, so model and projector agree.
	void LedDriveModule::HoldContrastLocked()
	{
		if (!driver) return;
		driver->SetContrastAsync(-1);
		const DriverStatus status = driver->Status();
		pairing.Reset(status.lastSentContrast >= 0 ? status.lastSentContrast : 50);
	}

	int LedDriveModule::LatencyFramesForLocked(int ms) const
	{
		return static_cast<int>(std::lround(ms / framePeriodMs));
	}

	LedDriveModule::~LedDriveModule()
	{
		Stop();
		// GF-P3 MUST-10: Stop() returns early for a module that never started, so a declaration it made (or a late one) is withdrawn
		// here unconditionally: no "LED drive" demand and no owner key outlive the module.
		WithdrawSceneDemand();
	}

	double LedDriveModule::NowMs() const
	{
		return std::chrono::duration<double, std::milli>(clock->Now() - created).count();
	}

	int LedDriveModule::LatencyFramesLocked() const
	{
		return static_cast<int>(std::lround(projector.ledLatencyMs / framePeriodMs));
	}

	// led_latency_ms in source frames, for finding the queued frame a command
	// is for (predictions are keyed by source sequence; 24p film in a 60 Hz
	// output shows each source frame for 2-3 output frames).
	// Bug hunt 2 (render-ahead, a correctness fix): counted from now, when the
	// command is written, not from the current frame's display time - a frame
	// rendered frameAheadMs ahead is shown that much after now, so the frame the
	// LED lands on is led_latency_ms - frameAheadMs after it (unchanged without a
	// lead).
	int LedDriveModule::LatencySourceFramesLocked() const
	{
		const double leadMs = CommandLeadMs(projector.ledLatencyMs, frameAheadMs);
		return sourceFps > 0.0 ? static_cast<int>(std::lround(leadMs * sourceFps / 1000.0)) :
			static_cast<int>(std::lround(leadMs / framePeriodMs));
	}

	int LedDriveModule::CommandLatencySourceFrames() const
	{
		std::lock_guard<std::mutex> guard(mutex);
		return LatencySourceFramesLocked();
	}

	double LedDriveModule::QueuedLightLandingMsLocked(const DriverStatus& status) const
	{
		// The driver writes it at its next slot; a CNTR waiting or in flight takes
		// that slot first and the LPW1 follows a command gap later.
		const auto now = clock->Now();
		double delayMs = 0.0;
		if (status.nextSendAt != std::chrono::steady_clock::time_point() && status.nextSendAt > now)
			delayMs = std::chrono::duration<double, std::milli>(status.nextSendAt - now).count();
		if (status.contrastBusy && driver) delayMs += driver->CommandGapMs();
		return std::max(0.0, delayMs + projector.ledLatencyMs - std::max(0.0, frameAheadMs));
	}

	double LedDriveModule::SourceFramePeriodMs() const
	{
		std::lock_guard<std::mutex> guard(mutex);
		return sourceFps > 0.0 ? 1000.0 / sourceFps : framePeriodMs;
	}

	bool LedDriveModule::WantsPredictions() const
	{
		std::lock_guard<std::mutex> guard(mutex);
		// Module findings 2026-10-24 item 7: compensate with lookahead: off never reads a
		// prediction (StepCompensateLocked and the custom-dim fade use the exact statistics, depth
		// 0), so the walk's raw-frame measuring (about 2-3 ms per new 4K frame) was wasted work.
		return LookaheadWantedLocked();
	}

	LedDriveConfig LedDriveModule::Config() const
	{
		std::lock_guard<std::mutex> guard(mutex);
		LedDriveConfig effective = led;
		effective.peakFullCoverage = led.peakFullCoverage && PeakConsumed(led.mode);
		return effective;
	}

	LedDriveModule::MeasurementSettings LedDriveModule::MeasurementConfig() const
	{
		std::lock_guard<std::mutex> guard(mutex);
		MeasurementSettings s;
		for (int i = 0; i < 3; ++i) s.aplWeights[i] = led.aplWeights[i];
		s.peakFullCoverage = led.peakFullCoverage && PeakConsumed(led.mode);
		s.pictureOnly = led.pictureOnly;
		s.highlightGrainSuppress = led.highlightGrainSuppress;
		return s;
	}

	LedDriveConfig LedDriveModule::ConfiguredSettings() const
	{
		std::lock_guard<std::mutex> guard(mutex);
		return led;
	}

	uint64_t LedDriveModule::ConfigGeneration() const
	{
		std::lock_guard<std::mutex> guard(mutex);
		return configGeneration;
	}

	namespace
	{
		// Everything the driver was built from except the two values the
		// module reads live (latency, flux table).
		bool SameConnection(const ProjectorConfig& a, const ProjectorConfig& b)
		{
			return a.protocol == b.protocol && a.port == b.port && a.baud == b.baud &&
				a.lightMin == b.lightMin && a.lightMax == b.lightMax && a.ackTimeoutMs == b.ackTimeoutMs &&
				a.minCommandGapMs == b.minCommandGapMs && a.maxLevelsPerCommand == b.maxLevelsPerCommand &&
				a.burstCommands == b.burstCommands && a.burstPauseMs == b.burstPauseMs &&
				a.readBack == b.readBack && a.echo == b.echo && a.terminator == b.terminator;
		}
	}

	bool LedDriveModule::Reconfigure(const ProjectorConfig& projectorIn, const LedDriveConfig& ledIn)
	{
		std::lock_guard<std::mutex> guard(mutex);
		if (!ledIn.enabled || !SameConnection(projector, projectorIn) ||
			EffectiveProtocol(projector, led) != EffectiveProtocol(projectorIn, ledIn))
			return false;
		const bool wasCompensating = led.mode == Mode::Compensate;
		const bool wasScript = led.mode == Mode::Script;
		projector = projectorIn;
		led = ledIn;
		cameraUseDriveAtomic.store(led.cameraUseDrive, std::memory_order_relaxed);
		idleRestoreEnabledAtomic.store(led.idleRestoreS > 0, std::memory_order_release);
		flux = FluxModel(projector.fluxTable);
		statsBuilder = StatsBuilder(led);
		compensator.Reconfigure(led, flux);
		ConfigureModelsLocked();
		ApplyIntentLimitsLocked();   // flux_table / led_ceiling may have changed
		gain.knee = led.knee;
		gain.eotf = led.compensationEotf;
		if (started && driver)
		{
			const bool nowCompensating = led.mode == Mode::Compensate;
			if (nowCompensating && !wasCompensating)
			{
				// From script: carry on from the LED's current level.
				const DriverStatus status = driver->Status();
				compensator.Reset(status.lastSentLight >= 0 ? status.lastSentLight : modelledLevel);
				seenSends = status.lightSends;
				// The models start from the LED's level and CNTR 50 (script
				// mode puts CNTR back to 50 as it leaves).
				modelledLevel = status.lastSentLight >= 0 ? status.lastSentLight : modelledLevel;
				commands.clear();
				queuedLight = -1;
				ledModel.Reset(LedFractionLocked(modelledLevel));
				contrastCommands.clear();
				seenContrastSends = status.contrastSends;
				pairing.Reset(50);
				pairing.SetCeiling(-1);
				contrastModel.Reset(1.0);
				recovery.Stop();
				pendingRecovery = false;
				pendingRecoverySequence = 0;
				pendingBrightCutSequence = 0;
				pendingBrightCutCeiling = 1e9;
				recoveryLimit = 1e9;
				smoothing = false;
				policy = ControllerOutput();
				holding = false;
				wasInFadeHold = false;
				currentFrameFade = false;
				// From script: compensate starts only once the script thread
				// has put CNTR back to 50 (it wakes for the new settings).
				// Meanwhile the picture is untouched: no smoothing gain either.
				awaitingContrastReset = wasScript;
				gain.active = false;
				gain.gain = 1.0;
				const int confirmedLight = status.lastLight >= 0 ? status.lastLight : modelledLevel;
				lastConfirmedGain = CompensationGainForLightLevelLocked(confirmedLight);
				if (status.lastSentLight >= 0 && status.lastSentLight != confirmedLight)
					inFlightGain = (std::min)(lastConfirmedGain, CompensationGainForLightLevelLocked(status.lastSentLight));
				else
					inFlightGain = lastConfirmedGain;
			}
			if (!nowCompensating && wasCompensating)
			{
				gain.active = false;
				gain.gain = 1.0;
				lastConfirmedGain = 1.0;
				inFlightGain = 1.0;
				holding = false;
				wasInFadeHold = false;
				currentFrameFade = false;
				// A CNTR still waiting for the port is compensate's; the
				// script thread puts CNTR back to 50 (7c-1).
				driver->SetContrastAsync(-1);
				// Bug hunt 2026-10-17: and compensate's LPW1 queue (the rest of a
				// split dimming drop kept landing under the script, which starts
				// from the last level written).
				driver->CancelLight();
				queuedLight = -1;
			}
			if (!nowCompensating || !led.lookahead)
			{
				pendingBrightCutSequence = 0;
				pendingBrightCutCeiling = 1e9;
			}
			compensating = nowCompensating;
			// picture_only (delta 12): the gain stays exactly 1.
			applyGain = live && led.mode != Mode::LogOnly && led.mode != Mode::PictureOnly;
			// The smoothing gain ends with the settings that wanted it, not at
			// the worker's next pass (audit 2026-10-14b: picture_only must be
			// exactly 1 from the switch).
			const bool smoothNow = led.mode == Mode::Script && led.scriptSmoothing &&
				applyGain && led.adaptiveGamma;
			if (smoothing && !smoothNow)
			{
				smoothing = false;
				if (!compensating)
				{
					gain.active = false;
					gain.gain = 1.0;
				}
			}
			// Only the compensate step leaves the custom dim, so a switch away
			// from it (or the experiment switched off) leaves here: LDMM 0 jumps
			// the driver's queue, ahead of any LPW1 the new mode sends.
			if (fadeToBlack != FadeToBlack::Normal &&
				(!compensating || !applyGain || led.ftbCustomDim == FtbCustomDim::Off))
			{
				if (fadeToBlack == FadeToBlack::Deep)
					driver->QueueSequenceNow(CustomDimUp(led), led.ftbStepMs);
				fadeToBlack = FadeToBlack::Normal;
				blackSinceMs = -1.0;
				DebugLog::Log("Dynamic Drive: fade to black - custom dim off (settings changed)");
			}
		}
		++configGeneration;
		// GF-P3: the ahead need follows the new settings (look-ahead on / off, led_lookahead_ms); re-declared only if it changed.
		if (started && !stopping)
			DeclareSceneDemand();
		wake.notify_all();
		DebugLog::Log("Dynamic Drive: settings applied to the running module (mode=%s); the LED carries on from its current level",
			ModeName(led.mode));
		return true;
	}

	double LedDriveModule::ModelledLight() const
	{
		std::lock_guard<std::mutex> guard(mutex);
		// Settled: exactly the landed level (no round trip through the flux).
		if (ledModel.Value() == ledModel.Target()) return modelledLevel;
		return flux.LevelOf(ledModel.Value() * flux.Flux(led.ledCeiling));
	}

	int LedDriveModule::AssistContrast() const
	{
		std::lock_guard<std::mutex> guard(mutex);
		return pairing.Contrast();
	}

	double LedDriveModule::ModelledContrastLight() const
	{
		std::lock_guard<std::mutex> guard(mutex);
		return contrastModel.Value();
	}

	double LedDriveModule::FramePeriodMs() const
	{
		std::lock_guard<std::mutex> guard(mutex);
		return framePeriodMs;
	}

	int LedDriveModule::LatencyFrames() const
	{
		std::lock_guard<std::mutex> guard(mutex);
		return LatencyFramesLocked();
	}

	size_t LedDriveModule::LookaheadDepth() const
	{
		std::lock_guard<std::mutex> guard(mutex);
		return lookaheadDepth;
	}

	size_t LedDriveModule::LedLookaheadFramesLocked() const
	{
		if (led.ledLookaheadMs <= 0) return 0;
		const double periodMs = sourceFps > 0.0 ? 1000.0 / sourceFps : framePeriodMs;
		return static_cast<size_t>(std::lround(led.ledLookaheadMs / std::max(1.0, periodMs)));
	}

	bool LedDriveModule::LookaheadWantedLocked() const
	{
		return (led.mode == Mode::Compensate && led.lookahead) || (led.mode == Mode::Script && led.scriptLookahead);
	}

	size_t LedDriveModule::WantedLookaheadFrames() const
	{
		std::lock_guard<std::mutex> guard(mutex);
		if (!LookaheadWantedLocked()) return 0;
		// Owner 2026-10-17: queue = look-ahead - every frame the active queue
		// profile has queued (not active_picture_lookahead_frames, which governs
		// the active picture alone); led_lookahead_ms is an optional cap.
		return led.ledLookaheadMs > 0 ? LedLookaheadFramesLocked() : WHOLE_QUEUE;
	}

	size_t LedDriveModule::LookaheadDepthLocked() const
	{
		const bool walkStale = lastWalkWallMs < 0.0 || NowMs() - lastWalkWallMs > 1000.0;
		size_t depth = walkStale ? 0 : lookaheadDepth;
		if (led.ledLookaheadMs > 0) depth = std::min(depth, LedLookaheadFramesLocked());
		return depth;
	}

	void LedDriveModule::UpdateLookaheadWarningLocked()
	{
		// Owner 2026-10-17: no queue (Low Latency) or a short one is the reactive
		// fallback, not a fault. A fault: the walk has queued frames ahead but no
		// statistics come from them for a second.
		if (!LookaheadWantedLocked())
		{
			lookaheadWaitStartWallMs = -1.0;
			lookaheadWarnState = -1;
			lastLookaheadWarning.clear();
			return;
		}
		const double now = NowMs();
		if (lastWalkWallMs >= 0.0)
		{
			lookaheadWaitStartWallMs = -1.0;
		}
		else
		{
			// LE-06 / D-S4: wait 1.0 s (same 1000 ms grace window as state 1 starvation) before
			// raising "look-ahead never started" so normal startup before the first queue walk
			// never triggers a false alarm.
			if (lookaheadWaitStartWallMs < 0.0)
				lookaheadWaitStartWallMs = now;
			if (now - lookaheadWaitStartWallMs < 1000.0)
				return;
		}
		const bool walking = LookaheadDepthLocked() > 0;
		const bool starved = walking && (lastPredictionWallMs < 0.0 || now - lastPredictionWallMs > 1000.0) &&
			now - lastWalkWallMs <= 1000.0;
		const int state = starved ? 1 : walking ? 0 : 2;
		if (state == lookaheadWarnState) return;
		const char* who = led.mode == Mode::Script ? "the script copy" : "compensate";
		if (state == 1)
			pendingWarning = std::string("Dynamic Drive: WARNING - ") + who + " looks ahead and " +
				std::to_string(lookaheadDepth) + " frame(s) are queued, but no statistics come from them: "
				"every cut and exit from black is reactive";
		else if (state == 0)
			pendingWarning = std::string("Dynamic Drive: look-ahead over ") + std::to_string(LookaheadDepthLocked()) +
				" queued frame(s) (" + who + ")";
		// LE-06: fire "reactive" notice in Low Latency, depth == 0, OR when look-ahead never started after 1.0 s.
		else if (state == 2)
			pendingWarning = std::string(lastWalkWallMs < 0.0
				? "Dynamic Drive: look-ahead never started (reactive): "
				: "Dynamic Drive: no frames queued ahead (Low Latency, reactive): ") + who +
				" reacts to the frame on screen";
		if (!pendingWarning.empty())
			lastLookaheadWarning = pendingWarning;
		lookaheadWarnState = state;
	}

	// led_landing_ms (review 2026-10-17): the write time onto the frame clock.
	// The send came after the previous frame (its status read saw nothing
	// newer), so it is placed that long after the previous frame's time,
	// within the frame interval; with the module's own clock (BeginFrame)
	// this is exactly the write time.
	double LedDriveModule::LandingMsLocked(std::chrono::steady_clock::time_point sentAt, int latencyMs,
		double timeMs, double previousFrameMs, double previousWallMs) const
	{
		if (!led.ledLandingMs || sentAt == std::chrono::steady_clock::time_point()) return -1.0;
		const double sentWallMs = std::chrono::duration<double, std::milli>(sentAt - created).count();
		// Render-ahead (BeginFrameAhead): a frame's time is its display time, aheadMs
		// after its wall time; a send lands by the wall clock, so each frame's time is
		// taken back to its wall time here (both 0 otherwise: unchanged).
		const double previousMs = previousFrameMs - previousFrameAheadMs;
		const double currentMs = timeMs - frameAheadMs;
		double sentMs = currentMs;
		if (previousFrameMs >= 0.0 && previousWallMs >= 0.0)
			sentMs = previousMs + std::max(0.0, std::min(sentWallMs - previousWallMs, currentMs - previousMs));
		else
		{
			// Integration 2026-10-17: the first frame. Its wall time (lastFrameWallMs, set by
			// BeginFrameAt just before) anchors timeMs; with a test or replay clock timeMs is
			// not the wall clock, so "now" must not be assumed to be timeMs.
			const double frameWallMs = lastFrameWallMs >= 0.0 ? lastFrameWallMs : NowMs();
			sentMs = currentMs - std::max(0.0, frameWallMs - sentWallMs);
		}
		return sentMs + latencyMs;
	}

	// A send lands on the frame nearest its landing time (by milliseconds), or
	// latency whole frames after the frame it was written during (by frames).
	bool LedDriveModule::LandsLocked(uint64_t frame, double landMs, int latencyFrames, double timeMs) const
	{
		if (landMs >= 0.0) return landMs <= timeMs + framePeriodMs * 0.5;
		return frame + latencyFrames <= frameIndex;
	}

	double LedDriveModule::CorrectionRatio() const
	{
		std::lock_guard<std::mutex> guard(mutex);
		return correction;
	}

	void LedDriveModule::Start()
	{
		std::lock_guard<std::mutex> guard(mutex);
		if (started) return;
		started = true;
		stopping = false;
		restoreConfirmed = true;
		thread = std::thread(&LedDriveModule::Run, this);
		DeclareSceneDemand();
	}

	// Bug hunt 2 2026-10-17: the forced-shutdown restore (a detached thread)
	// can race UpdateLedDrive / the connection test's suspend. `started` was
	// checked under the mutex but the join was outside it, so a second caller
	// joined the same std::thread (undefined behaviour). Now the caller that
	// sets `stopping` joins; any other waits for it and reports the same
	// restore result.
	bool LedDriveModule::Stop()
	{
		std::unique_lock<std::mutex> lock(mutex);
		if (!started) return restoreConfirmed;
		if (stopping)
		{
			// Waits for this stop only (a Start() right after it does not hold us).
			const uint64_t generation = stopGeneration;
			stopped.wait(lock, [this, generation] { return stopGeneration != generation; });
			return stoppedConfirmed;
		}
		stopping = true;
		if (openingDriver)
			openingDriver->BeginShutdown();
		lock.unlock();
		wake.notify_all();
		if (thread.joinable()) thread.join();
		lock.lock();
		started = false;
		WithdrawSceneDemand();   // disabled / shut down: the demand is withdrawn with the module
		const bool confirmed = restoreConfirmed;
		stoppedConfirmed = confirmed;
		++stopGeneration;
		lock.unlock();
		stopped.notify_all();
		return confirmed;
	}

	void LedDriveModule::SubmitMeasurement(const RawMeasurement& raw, uint64_t sequence)
	{
		std::lock_guard<std::mutex> guard(mutex);
		// A source frame shown again (24p in a 60 Hz output) adds nothing and
		// would hide fades (APL "unchanged" on every repeat).
		if (sequence != 0 && sequence == lastMeasuredSequence) return;
		// R3: a readback of the old source after a FULL resync (resync_event on only; 0 otherwise).
		if (sequence != 0 && restartSequence != 0 && sequence < restartSequence) return;
		lastMeasuredSequence = sequence;
		// The renderer may register after Start(): declared with the first measurement at the latest. GF-P3 MUST-10: only while
		// running; a measurement submitted after Stop() (DynamicDriveFrame holds a shared_ptr) or before Start() declares nothing.
		if (started && !stopping)
			DeclareSceneDemand();
		statsBuilder.SetSceneReader(SceneReader());   // applied before every Build (Reconfigure re-creates the builder)
		statsBuilder.SetSceneVerdictReader(SceneVerdictReader());
		FrameStats stats = statsBuilder.Build(raw, NowMs(), sourceFps > 0.0 ? 1000.0 / sourceFps : 0.0, sequence);   // unmeasured: the 24p values
		if (stats.blocks == 0) return;
		if (sequence != 0)
		{
			float panSpeed = 0.0f;
			int panWidth = 0;
			if (ReadPanSpeed(sequence, panSpeed, panWidth) && std::isfinite(panSpeed) && panSpeed >= 0.0f)
			{
				// W4-SEAL-FIX (M-3): fall back to real active/frame width when camera picture rect is empty;
				// decline pan damping rather than fabricating a hardcoded 1920.0 width if still unknown.
				const int effectiveWidth = panWidth > 0 ? panWidth : sourceFrameWidth.load(std::memory_order_relaxed);
				if (effectiveWidth > 0)
				{
					stats.panSpeedPxPerFrame = panSpeed;
					stats.panFrameWidth = effectiveWidth;
					stats.panValid = true;
				}
			}
		}
		UpdateCutJudgeFallbackLocked(stats.sceneKnown, stats.sceneWhy);
		latest = stats;
		haveStats = true;
		// A cut or fade between two controller steps must still reach it.
		pendingCut = pendingCut || stats.cut;
		pendingFade = pendingFade || stats.fade;
		// Self-correction: the exact APL of this frame against what the raw
		// path predicted for it, smoothed over a few seconds.
		const auto predicted = sequence != 0 ? predictions.find(sequence) : predictions.end();
		if (predicted != predictions.end() && predicted->second.apl > 20.0 && stats.apl > 17.0)
		{
			const double ratio = std::max(0.25, std::min((stats.apl - 16.0) / (predicted->second.apl - 16.0), 4.0));
			// audit 2026-10-16: weighted by the output frames rendered since the
			// last correction update (frameIndex advances once per BeginFrame;
			// SubmitMeasurement runs per distinct measured sequence and updates
			// here only when a prediction matches above the dark APL floor),
			// clamped to at least 1 output frame (e.g. batched readbacks on one
			// frame) and at most 250 ms of framePeriodMs. Behind
			// correction_weight_by_time (default on); off = one output frame
			// period per update, as before.
			const uint64_t frames = std::max<uint64_t>(1, frameIndex - std::min(frameIndex, lastCorrectionFrame));
			const double elapsedMs = led.correctionWeightByTime ?
				std::min(static_cast<double>(frames) * framePeriodMs, 250.0) : framePeriodMs;
			lastCorrectionFrame = frameIndex;
			const double weight = std::min(1.0, elapsedMs / CORRECTION_WINDOW_MS);
			correction = correctionSeeded ? correction + (ratio - correction) * weight : ratio;
			correctionSeeded = true;
		}
	}

	void LedDriveModule::SetRawTransfer(std::shared_ptr<const RawTransfer> transfer)
	{
		if (!transfer || transfer->size() != RAW_TRANSFER_SIZE) return;
		std::lock_guard<std::mutex> guard(mutex);
		rawTransfer = std::move(transfer);
		// A new profile: the old correction no longer applies.
		correction = 1.0;
		correctionSeeded = false;
	}

	std::shared_ptr<const RawTransfer> LedDriveModule::CurrentRawTransfer() const
	{
		std::lock_guard<std::mutex> guard(mutex);
		return rawTransfer;
	}

	void LedDriveModule::SetLookaheadDepth(size_t futureFrames)
	{
		std::lock_guard<std::mutex> guard(mutex);
		lookaheadDepth = futureFrames;
		lastWalkWallMs = NowMs();   // review 2026-10-17
		// GF-P3 (lead ruling; owner OD 2026-11-14: derived from what the active consumer asks): the walk's real frame count is the
		// look-ahead's ahead need. A deeper walk raises the held need at once. A shallower one lowers it only after the walks have
		// stayed below it for a hold window (LookaheadHoldMsLocked), to the deepest walk seen in that window, so a queue whose fill
		// moves by a frame does not flap the declaration. DeclareSceneDemand re-declares only when the held need changed (running only).
		if (LookaheadWantedLocked())
		{
			const double now = NowMs();
			bool moved = false;
			if (futureFrames > walkAheadSeen)
			{
				walkAheadSeen = futureFrames;
				walkLowSinceMs = -1.0;
				moved = true;
			}
			else if (futureFrames == walkAheadSeen)
				walkLowSinceMs = -1.0;
			else if (walkLowSinceMs < 0.0)
			{
				walkLowSinceMs = now;
				walkLowMax = futureFrames;
			}
			else
			{
				walkLowMax = std::max(walkLowMax, futureFrames);
				if (now - walkLowSinceMs >= LookaheadHoldMsLocked())
				{
					walkAheadSeen = walkLowMax;
					walkLowSinceMs = -1.0;
					moved = true;
				}
			}
			if (moved && started && !stopping)
				DeclareSceneDemand();
		}
		// A new walk begins: the previous one is judged as a whole (release only after a complete walk with every scene known).
		if (walkHadPredictions && !walkFailed && fallbacks.Release(kCutJudgeAheadFallbackId))
			DebugLog::Log("Dynamic Drive: shared scene available for look-ahead frames again; cuts predicted");
		walkHadPredictions = false;
		walkFailed = false;
		// LE-06 / Audit B S8: refresh look-ahead warning/reactive notice immediately when walk depth changes.
		UpdateLookaheadWarningLocked();
	}

	void LedDriveModule::SubmitPrediction(uint64_t sequence, const FrameStats& predicted)
	{
		std::lock_guard<std::mutex> guard(mutex);
		predictions[sequence] = predicted;
		// Hunt 3: bounded whatever the frame sequence does.
		while (predictions.size() > MAX_PREDICTIONS)
			predictions.erase(predictions.begin());
		lastPredictionWallMs = NowMs();
		UpdateCutJudgeAheadFallbackLocked(predicted.sceneKnown, predicted.sceneWhy);
		// LE-06 / Audit B S8: refresh look-ahead warning immediately once predictions arrive.
		UpdateLookaheadWarningLocked();
	}

	void LedDriveModule::ResetLookahead()
	{
		std::lock_guard<std::mutex> guard(mutex);
		ResetLookaheadLocked();
	}

	void LedDriveModule::ResetLookaheadLocked()
	{
		predictions.clear();
		lastMeasuredSequence = 0;
		lastFrameSequence = 0;
		lastBrightCutSequence = 0;   // POD1-L2: reset bright-cut dedup sequence across stream restarts
		pendingBrightCutSequence = 0;
		pendingBrightCutCeiling = 1e9;
		pendingRecovery = false;
		pendingRecoverySequence = 0;
		pendingRecoveryCeiling = 1.0;
		restartSequence = 0;
		walkAheadSeen = 0;   // GF-P3: a new stream re-measures the walk depth (the next walk re-declares only if the need moved)
		walkLowSinceMs = -1.0;
		walkLowMax = 0;
		lookaheadWaitStartWallMs = -1.0;
		lookaheadEpoch.fetch_add(1, std::memory_order_acq_rel);
	}

	void LedDriveModule::OnSourceRestart(uint64_t sequence, double sourceFpsIn)
	{
		std::lock_guard<std::mutex> guard(mutex);
		ResetLookaheadLocked();
		restartSequence = sequence;
		ResetPeriodSmoothingLocked(sourceFpsIn);
		// The gain: held (GainLocked returns the last confirmed gain) until a measurement of the new
		// source arrives; the controller does not step on the old source's statistics.
		haveStats = false;
		pendingCut = pendingFade = false;
		currentFrameFade = false;
		wasInFadeHold = false;
		lastMeasuredSequence = 0;
		if (!compensating)
			return;
		// SCO-D-3: a CNTR landing queued before the restart (one the old source asked for) must never land
		// after it: that queue is dropped here and contrastModel takes the reset value below. The LPW1 queue
		// is kept: those levels were already written to the port and still land physically, and the restart
		// sends no light reset, so ledModel must keep following them.
		contrastCommands.clear();
		// CNTR: the safe baseline at once; never the old source's level held above the new need.
		if (driver)
		{
			const DriverStatus status = driver->Status();
			if (pairing.Contrast() != 50 || status.contrastBusy ||
				(status.lastSentContrast >= 0 && status.lastSentContrast != 50))
				driver->SetContrastAsync(50);
		}
		pairing.Reset(50);
		pairing.SetCeiling(-1);
		// SCO-D-3: CNTR 50 lands in the model now (the reset command is sent above).
		contrastModel.Reset(pairing.Light(50));
		recovery.Stop();
		pendingRecovery = false;
		pendingRecoverySequence = 0;
		recoveryLimit = 1e9;
		DebugLog::Log("Dynamic Drive: resync (FULL) at source frame %llu: look-ahead reset, gain held until the new "
			"source's first measurement, CNTR to its baseline (50)", static_cast<unsigned long long>(sequence));
	}

	void LedDriveModule::ResetPeriodSmoothing(double sourceFpsIn)
	{
		std::lock_guard<std::mutex> guard(mutex);
		ResetPeriodSmoothingLocked(sourceFpsIn);
	}

	void LedDriveModule::ResetPeriodSmoothingLocked(double sourceFpsIn)
	{
		// The next BeginFrame takes no interval from across the change; a known rate seeds the period
		// (BeginFrame's own 10..1000 frames per second bounds).
		lastFrameMs = -1.0;
		if (sourceFpsIn > 0.0 && sourceFpsIn < 1000.0)
			framePeriodMs = std::max(1.0, std::min(1000.0 / sourceFpsIn, 100.0));
	}

	int LedDriveModule::PairedContrastForTest() const
	{
		std::lock_guard<std::mutex> guard(mutex);
		return pairing.Contrast();
	}

	bool LedDriveModule::PredictionFor(uint64_t sequence, FrameStats& out) const
	{
		std::lock_guard<std::mutex> guard(mutex);
		const auto found = predictions.find(sequence);
		if (found == predictions.end()) return false;
		out = found->second;
		return true;
	}

	FrameStats LedDriveModule::Corrected(const FrameStats& predicted) const
	{
		if (correction == 1.0) return predicted;
		FrameStats stats = predicted;
		stats.apl = Scaled(predicted.apl, correction);
		stats.highlight = Scaled(predicted.highlight, correction);
		stats.sustainedApl = Scaled(predicted.sustainedApl, correction);
		stats.sustainedHighlight = Scaled(predicted.sustainedHighlight, correction);
		stats.histogram.fill(0);
		for (int code = 0; code < HISTOGRAM_BINS; ++code)
			stats.histogram[static_cast<int>(Scaled(code, correction))] += predicted.histogram[code];
		return stats;
	}

	CompensationGain LedDriveModule::BeginFrame(uint64_t sequence, double sourceFpsIn)
	{
		return BeginFrameAt(sequence, NowMs(), sourceFpsIn);
	}

	CompensationGain LedDriveModule::BeginFrameAhead(uint64_t sequence, double aheadMs, double sourceFpsIn)
	{
		const double ahead = aheadMs > 0.0 && aheadMs < 1000.0 ? aheadMs : 0.0;
		{
			std::lock_guard<std::mutex> guard(mutex);
			nextFrameAheadMs = ahead;
		}
		return BeginFrameAt(sequence, NowMs() + ahead, sourceFpsIn);
	}

	CompensationGain LedDriveModule::BeginFrameAt(uint64_t sequence, double timeMs, double sourceFpsIn)
	{
		std::lock_guard<std::mutex> guard(mutex);
		// Render-ahead: the previous and this frame's lead over the wall clock (0 for
		// BeginFrame / a test clock), so that a send's landing stays on the wall clock.
		previousFrameAheadMs = frameAheadMs;
		frameAheadMs = nextFrameAheadMs;
		nextFrameAheadMs = 0.0;
		sourceFps = sourceFpsIn > 0.0 && sourceFpsIn < 1000.0 ? sourceFpsIn : 0.0;
		double elapsed = framePeriodMs;
		const double previousFrameMs = lastFrameMs, previousWallMs = lastFrameWallMs;   // led_landing_ms
		if (lastFrameMs >= 0.0)
		{
			elapsed = std::max(1.0, std::min(timeMs - lastFrameMs, 250.0));
			framePeriodMs = std::max(1.0, std::min(framePeriodMs + (elapsed - framePeriodMs) * 0.1, 100.0));   // 10 to 1000 frames per second
		}
		lastFrameMs = timeMs;
		// Hunt 3 (LED2): the source sequence went backwards - a new stream
		// (a hold-over drive adopted by the next file): the last stream's
		// predictions and look-ahead state no longer apply. A small step back
		// (a repeated earlier frame) is not one: a restart at the stream's first
		// frames, or further back than the prediction history.
		if (sequence != 0 && lastFrameSequence != 0 && sequence < lastFrameSequence)
		{
			// Any backward sequence step invalidates a previously deferred bright-cut target.
			pendingBrightCutSequence = 0;
			pendingBrightCutCeiling = 1e9;
			if (sequence <= 2 || sequence + PREDICTION_HISTORY < lastFrameSequence)
			{
				DebugLog::Log("Dynamic Drive: source sequence restarted (%llu after %llu); look-ahead reset",
					static_cast<unsigned long long>(sequence), static_cast<unsigned long long>(lastFrameSequence));
				ResetLookaheadLocked();
			}
		}
		// F133: detect cadence/pause repeat draw of the same source frame before updating lastFrameSequence.
		const bool isRepeatDraw = (sequence != 0 && sequence == lastFrameSequence);
		lastFrameSequence = sequence;
		lastFrameWallMs = NowMs();   // audit 2026-10-16
		idleRestored = false;
		idleRestoreAwaitingNeutralRedraw = false;
		neutralRedrawRequestWallMs = -1.0;
		neutralRedrawAttempts = 0;
		scriptIdleRestorePending = false;
		// Levels the driver wrote since the last frame: they went out during
		// that frame. Snapshot once and reuse across StepCompensateLocked / StepFadeToBlackLocked (GEM-201).
		DriverStatus frameStatus;
		bool haveFrameStatus = false;
		if (compensating && applyGain && driver)
		{
			frameStatus = driver->Status();
			haveFrameStatus = true;
			const DriverStatus& status = frameStatus;
			const bool nowLinkLost = live && ReadDriverLinkLost(status, 0);
			if (nowLinkLost)
			{
				driverWasLinkLost = true;
			}
			else if (driverWasLinkLost)
			{
				driverWasLinkLost = false;
				const int liveLight = status.lastSentLight >= 0 ? status.lastSentLight : modelledLevel;
				const int liveCntr = status.lastSentContrast >= 0 ? status.lastSentContrast : 50;
				compensator.Reset(liveLight);
				seenSends = status.lightSends;
				modelledLevel = liveLight;
				commands.clear();
				queuedLight = -1;
				ledModel.Reset(LedFractionLocked(modelledLevel));
				contrastCommands.clear();
				seenContrastSends = status.contrastSends;
				pairing.Reset(liveCntr);
				pairing.SetCeiling(-1);
				contrastModel.Reset(pairing.Light(liveCntr));
				recovery.Stop();
				pendingRecovery = false;
				pendingRecoverySequence = 0;
				pendingBrightCutSequence = 0;
				pendingBrightCutCeiling = 1e9;
				recoveryLimit = 1e9;
				policy = ControllerOutput();
				holding = false;
				wasInFadeHold = false;
				currentFrameFade = false;
				const double recoveredGain = CompensationGainForLightLevelLocked(
					status.lastLight >= 0 ? status.lastLight : liveLight);
				lastConfirmedGain = recoveredGain;
				inFlightGain = recoveredGain;
			}
			// led_landing_ms (review 2026-10-17): each lands its latency after
			// the driver wrote it, in ms; off = by frames from this frame.
			if (status.lightSends != seenSends && status.lastSentLight >= 0)
				commands.push_back({ frameIndex, status.lastSentLight, LandingMsLocked(status.lastLightSentAt,
					projector.ledLatencyMs, timeMs, previousFrameMs, previousWallMs) });
			// Bug hunt 2: the queued LPW1 is a landing until written (then it is
			// one of the commands above) or dropped (nothing waiting any more).
			if (queuedLight >= 0 && (!status.busy ||
				(status.lightSends != seenSends && status.lastSentLight == queuedLight)))
				queuedLight = -1;
			seenSends = status.lightSends;
			// F130 (B5-CRIT-01): track confirmed projector light gain on live link; sync inFlightGain once settled.
			if (!nowLinkLost && status.lastLight >= 0)
			{
				lastConfirmedGain = CompensationGainForLightLevelLocked(status.lastLight);
				const bool lightInFlight = status.busy || queuedLight >= 0 ||
					(status.lastSentLight >= 0 && status.lastSentLight != status.lastLight);
				if (!lightInFlight)
					inFlightGain = lastConfirmedGain;
			}
			if (status.contrastSends != seenContrastSends && status.lastSentContrast >= 0)
				contrastCommands.push_back({ frameIndex, status.lastSentContrast, LandingMsLocked(
					status.lastContrastSentAt, projector.cntrLatencyMs, timeMs, previousFrameMs, previousWallMs) });
			seenContrastSends = status.contrastSends;
			// audit 2026-10-16: with no CNTR waiting or in flight, the pairing
			// believes what the projector was last sent. A CNTR the driver was
			// already writing when a hold dropped it, or one whose write failed,
			// would otherwise leave them apart: the pairing sends only when its
			// value changes, so CNTR could stay above the need (a stuck 51).
			if (!status.contrastBusy && status.lastSentContrast >= 0 && pairing.Contrast() != status.lastSentContrast)
				pairing.Reset(status.lastSentContrast);
		}
		++frameIndex;
		if (smoothing && !compensating)
		{
			// mode: script with script_smoothing: the bridge across the
			// projector's CNTR steps, on the encoded signal like CNTR itself.
			gain.active = true;
			gain.domain = GainDomain::Encoded;
			gain.gain = smoother.Gain(timeMs);
		}
		if (compensating && haveStats && !awaitingContrastReset)
		{
			const DriverStatus* statusPtr = haveFrameStatus ? &frameStatus : nullptr;
			StepCompensateLocked(sequence, elapsed, statusPtr, isRepeatDraw);
			StepFadeToBlackLocked(sequence, timeMs, statusPtr);
		}
		// Dead time: the LED reaches a commanded level led_latency_ms (in
		// whole frames) after the command, and the gain switches with it.
		const int latency = LatencyFramesLocked();
		while (!commands.empty() && LandsLocked(commands.front().frame, commands.front().landMs, latency, timeMs))
		{
			modelledLevel = commands.front().level;
			commands.pop_front();
			ledModel.Land(LedFractionLocked(modelledLevel));
		}
		// 7c-1: then the LED's light settles (led_settle_ms; 0 = at once).
		ledModel.Step(elapsed);
		const int contrastLatency = LatencyFramesForLocked(projector.cntrLatencyMs);
		while (!contrastCommands.empty() &&
			LandsLocked(contrastCommands.front().frame, contrastCommands.front().landMs, contrastLatency, timeMs))
		{
			contrastModel.Land(pairing.Light(contrastCommands.front().value));
			contrastCommands.pop_front();
		}
		contrastModel.Step(elapsed);
		// 7c-2: the fade-up starts on the cut frame itself (a seen cut is
		// known latency frames ahead) and limits VP's gain while it runs.
		if (pendingRecovery && compensating &&
			(pendingRecoverySequence == 0 || sequence == 0 || sequence >= pendingRecoverySequence))
		{
			pendingRecovery = false;
			// From the CNTR just sent, not the modelled one: before the dump
			// lands the limit simply trims the extra, so nothing steps down.
			recovery.Start(ledModel.Value(), pairing.Light(pairing.Contrast()), pendingRecoveryCeiling);
		}
		recoveryLimit = compensating ? recovery.Step(elapsed, ledModel.Value(), contrastModel.Value()) : 1e9;
		if (!recovery.Active() && !pendingRecovery && pairing.Ceiling() >= 0)
		{
			// The fade-up is over: CNTR pairs normally again.
			pairing.SetCeiling(-1);
		}
		if (holding && !policy.holdGain) holding = false;
		if (policy.holdGain && !holding)
		{
			const double cLight = contrastModel.Value();
			heldGain = CompensationGainForLed(1.0 / SafeLedFractionValue(ledModel.Value(), led), policy, cLight);
			heldContrastLight = cLight;
			heldGainProduct = (std::isfinite(cLight) && cLight > 0.0) ? (heldGain * cLight) : heldGain;
			holding = true;
		}
		else if (holding)
		{
			// F138 / D-S2: when downward-only CNTR steps land during an ordinary fade hold, adjust
			// heldGain so contrastModel * heldGain stays continuous instead of dipping on each step.
			const double cLight = contrastModel.Value();
			if (std::isfinite(cLight) && cLight > 0.0 && cLight != heldContrastLight)
			{
				heldGain = heldGainProduct / cLight;
				heldContrastLight = cLight;
			}
		}
		while (!predictions.empty() && predictions.begin()->first + PREDICTION_HISTORY < sequence)
			predictions.erase(predictions.begin());
		// Delta 11: the veil estimate from the latest statistics.
		if (haveStats)
		{
			// The frame's own highlight percentile (the slew below keeps a
			// flash from pumping it).
			const double level = std::max(0.0, std::min((latest.highlight - 16.0) / 219.0, 1.0));
			const double statistic = level * latest.highlightArea;
			const double lo = led.shadowLiftAnsiRampLo, hi = std::max(lo + 1e-6, led.shadowLiftAnsiRampHi);
			const double t = std::max(0.0, std::min((statistic - lo) / (hi - lo), 1.0));
			const double target = t * t * (3.0 - 2.0 * t);
			if (latest.cut || !veilValid || !std::isfinite(gain.veil))
				gain.veil = target;
			else
			{
				const double step = std::max(0.1, std::min(led.shadowLiftAnsiRate, 10.0)) * elapsed / 1000.0;
				gain.veil += std::max(-step, std::min(target - gain.veil, step));
			}
			veilValid = true;
		}
		return GainLocked();
	}

	void LedDriveModule::StepCompensateLocked(uint64_t sequence, double elapsedMs, const DriverStatus* frameStatus, bool isRepeatDraw)
	{
		// The frame a command sent now is for: the one shown when the LED gets
		// there. Its predicted statistics when the walk has seen it (or the
		// furthest it has seen); otherwise the latest exact ones. Predictions
		// are by source frame, so the latency is counted in source frames.
		const double sourcePeriodMs = sourceFps > 0.0 ? 1000.0 / sourceFps : framePeriodMs;
		const int latency = LatencySourceFramesLocked();
		// R4b.1 (owner 2026-12-05): CNTR pre-position uses floor so a bright-cut CNTR write
		// never lands before the cut on a preceding black frame.
		const int cutLatency = led.cntrAssist
			? static_cast<int>(std::floor(
				CommandLeadMs((std::max)(projector.ledLatencyMs, projector.cntrLatencyMs), frameAheadMs) /
				(std::max)(1e-6, sourcePeriodMs)))
			: latency;
		// lookahead off (owner 2026-10-14): reactive, as with no queue.
		size_t depth = led.lookahead ? lookaheadDepth : 0;
		// led_lookahead_ms (review 2026-10-17): at most that far, when set.
		if (led.ledLookaheadMs > 0) depth = std::min(depth, LedLookaheadFramesLocked());
		const bool depthBounded = lastWalkWallMs >= 0.0;
		const uint64_t commandSpan = depthBounded
			? static_cast<uint64_t>(std::min<size_t>(static_cast<size_t>((std::max)(0, latency)), depth))
			: static_cast<uint64_t>((std::max)(0, latency));
		const uint64_t cutSpan = depthBounded
			? static_cast<uint64_t>(std::min<size_t>(static_cast<size_t>((std::max)(0, cutLatency)), depth))
			: static_cast<uint64_t>((std::max)(0, cutLatency));
		FrameStats target = latest;
		target.cut = pendingCut;
		// F133 / D-S3: preserve the current source frame's fade hold across cadence/pause repeat draws.
		const bool effectiveFade = isRepeatDraw ? (currentFrameFade || pendingFade) : pendingFade;
		currentFrameFade = effectiveFade;
		target.fade = effectiveFade;
		const auto first = predictions.upper_bound(sequence);
		const auto forCommand = predictions.upper_bound(sequence + commandSpan);
		const auto forCut = predictions.upper_bound(sequence + (std::max)(commandSpan, cutSpan));
		// lookahead off (owner 2026-10-14): the latest exact statistics only.
		const bool predicted = led.lookahead && sequence != 0 && first != forCommand;
		const bool cutPredicted = led.lookahead && sequence != 0 && first != forCut;
		// The look-ahead reaches the frame the LED will land on.
		const bool covered = predicted && std::prev(forCommand)->first >= sequence + static_cast<uint64_t>((std::max)(0, latency));
		uint64_t cutSequence = 0;
		if (predicted)
			target = Corrected(std::prev(forCommand)->second);
		if (cutPredicted)
		{
			for (auto it = first; it != forCut; ++it)
			{
				if (it->second.cut && cutSequence == 0)
				{
					cutSequence = it->first;
					if (!predicted || it->first > std::prev(forCommand)->first)
						target = Corrected(it->second);
				}
				target.cut = target.cut || it->second.cut;
			}
		}
		pendingCut = false;
		if (!isRepeatDraw)
			pendingFade = false;
		// The furthest queued frame, for early ramps.
		LedDrive::Lookahead ahead;
		bool haveAhead = false;
		// Owner 2026-10-17: the look-ahead log, a warning only for a real fault.
		UpdateLookaheadWarningLocked();
		const auto horizon = predictions.upper_bound(sequence + depth);
		if (sequence != 0 && first != horizon)
		{
			const auto furthest = std::prev(horizon);
			ahead.stats = Corrected(furthest->second);
			ahead.framesAhead = static_cast<int>(furthest->first - sequence);
			for (auto it = first; it != horizon; ++it) ahead.cutAhead = ahead.cutAhead || it->second.cut;
			haveAhead = true;
		}
		ControllerOutput out = compensator.Tick(target, elapsedMs, haveAhead ? &ahead : nullptr,
			predicted || (cutPredicted && cutSequence > 0), covered, pendingLog.empty());
		// F133 / D-S3: cadence/pause repeat draws of a fading source frame must not drop the active fade hold
		// merely because target.apl did not decrease again on the repeated frame.
		if (isRepeatDraw && currentFrameFade && holding)
			out.holdGain = true;
		lookaheadCovers = covered;
		// CNTR assist (7c-1): CNTR follows the LED's modelled light for what
		// VP's gain cannot do within the highlight tolerance, as a command
		// only when the paired whole value changes, on the modelled light now
		// (never ahead of the LED; policy 3.4). Not during a fade's gain hold
		// or the custom dim.
		int contrastCommand = -1;
		// F138 / D-S2: allow downward-only contrast steps during BOTH ordinary default fade holds
		// (out.holdGain) and custom-dim fade-to-black so CNTR never stays above need, while never
		// pumping upward during a fade. On fade entry, drop any queued upward CNTR so it cannot land.
		const bool inFadeHold = out.holdGain || fadeToBlack != FadeToBlack::Normal;
		if (inFadeHold && !wasInFadeHold && driver)
		{
			const DriverStatus st = frameStatus ? *frameStatus : driver->Status();
			if (st.contrastBusy && (st.lastSentContrast < 0 || pairing.Contrast() > st.lastSentContrast))
				HoldContrastLocked();
		}
		wasInFadeHold = inFadeHold;
		const bool fadeDownAllowed = inFadeHold && pairing.Contrast() > 50;
		const bool allowed = applyGain && (!inFadeHold || fadeDownAllowed);
		// A fade's gain hold (or the custom dim) begins: a CNTR still waiting
		// for the port must not land during it (audit stage7-step7c1).
		if (assistAllowed && !allowed) HoldContrastLocked();
		assistAllowed = allowed;
		// 7c-2, bright cut (control policy 3.3 as corrected by the owner,
		// 2026-10-11): once per cut, CNTR goes to cut_cntr_level (59 by
		// default; higher only to keep the fade-up's start at max_cut_dip;
		// never above where it is), never to 50 because of the cut: VP's gain
		// cannot add absolute light. Sent now so it lands with the LED's jump
		// on the cut frame (CNTR takes the slot ahead of the LPW1). During the
		// fade-up CNTR never rises; it descends paired as the LED rises, never
		// above the unbiased need (recovery_bias_pct is read, no effect: 12-05).
		const double cntrLeadMs = CommandLeadMs(projector.cntrLatencyMs, frameAheadMs);
		const double cutAheadMs = (cutPredicted && cutSequence > sequence)
			? static_cast<double>(cutSequence - sequence) * sourcePeriodMs
			: 0.0;
		// R4b.1 (owner 2026-12-05): when raising from black (CNTR <= 50), defer bright-cut CNTR pre-position
		// while cutAheadMs > cntrLeadMs (e.g. when LED lead > CNTR lead) so CNTR never lands on a preceding
		// black frame. Never defer a dump when CNTR > 50.
		const bool deferBrightCut = out.brightCut && cutSequence > 0 && cutSequence != lastBrightCutSequence &&
			pairing.Contrast() <= 50 && cutAheadMs > cntrLeadMs + 1e-6;
		if (deferBrightCut)
		{
			pendingBrightCutSequence = cutSequence;
			pendingBrightCutCeiling = out.cutCeiling;
		}
		if (pendingBrightCutSequence != 0 &&
			(!led.lookahead || sequence == 0 ||
				(sequence > pendingBrightCutSequence && sequence - pendingBrightCutSequence > 1) ||
				(pendingBrightCutSequence > sequence &&
					pendingBrightCutSequence - sequence > (std::max)(commandSpan, cutSpan) + 1)))
		{
			pendingBrightCutSequence = 0;
			pendingBrightCutCeiling = 1e9;
		}
		const bool deferredBrightCutDue = pendingBrightCutSequence != 0 &&
			pendingBrightCutSequence != lastBrightCutSequence &&
			static_cast<double>(pendingBrightCutSequence > sequence ? pendingBrightCutSequence - sequence : 0ull) *
				sourcePeriodMs <= cntrLeadMs + 1e-6;
		const bool immediateBrightCutDue = out.brightCut &&
			(cutSequence == 0 || cutSequence != lastBrightCutSequence) &&
			!deferBrightCut;
		const bool newBrightCut = immediateBrightCutDue || deferredBrightCutDue;
		const double cutCeiling = deferredBrightCutDue ? pendingBrightCutCeiling : out.cutCeiling;
		if (newBrightCut)
		{
			lastBrightCutSequence = deferredBrightCutDue ? pendingBrightCutSequence : cutSequence;
			pendingBrightCutSequence = 0;
			pendingBrightCutCeiling = 1e9;
			const int cutLevel = CutLevelLocked();
			if (allowed && led.cutCntrDump)
			{
				// 12-05: cut_cntr_level and max_cut_dip are UPPER limits; the target is never above the CNTR the cut
				// frame needs (the LED where this CNTR lands, VP's gain at the fade-up's ceiling).
				if (led.cntrPairPredict)
					FillLedLandingsLocked(out.lightCommand >= 0 && applyGain ? out.lightCommand : -1, landingsScratch,
						frameStatus);
				else
					landingsScratch.clear();
				const double cutLed = CntrPairLedFraction(led.cntrPairPredict, ledModel, landingsScratch,
					CommandLeadMs(projector.cntrLatencyMs, frameAheadMs));
				const int needCntr = pairing.NeedCntr(1.0 / SafeLedFractionValue(cutLed, led), std::max(1.0, cutCeiling));
				const int dump = std::min(pairing.DumpTarget(ledModel.Value(), cutCeiling, led.maxCutDip, cutLevel),
					needCntr);
				if (dump < pairing.Contrast())
				{
					pairing.Reset(dump);
					driver->SetContrastAsync(dump);
					contrastCommand = dump;
					pairing.SetCeiling(pairing.Contrast());
				}
			}
			if (contrastCommand < 0)
			{
				// Emerging from black (<= 50): lift ceiling so CNTR may rise to meet the bright scene.
				// Already dimmed above 50 (early dim ramp): retain current CNTR as ceiling so a bright cut never raises it.
				pairing.SetCeiling(pairing.Contrast() > 50 ? pairing.Contrast() : -1);
			}
			if (led.shapedRecovery)
			{
				pendingRecovery = true;
				pendingRecoverySequence = lastBrightCutSequence;
			}
		}
		else if (out.darkCut)
		{
			// Policy 3.4: no fade-up; CNTR pairs normally.
			recovery.Stop();
			pendingRecovery = false;
			pendingRecoverySequence = 0;
			pendingBrightCutSequence = 0;
			pendingBrightCutCeiling = 1e9;
			pairing.SetCeiling(-1);
		}
		// 12-05 (owner: CNTR above the need is a defect, no exceptions): no CNTR hold on black. Until the cut CNTR
		// pairs with the black frames' need above; the bright frame's CNTR (a dump to its need, or the pairing's
		// raise) is sent on the cut's tick and lands at its display time less cntr_latency_ms, i.e. with the frame
		// when the queue is long enough. A shorter queue still sends at once and counts it as late (below).
		// The LED command, after a cut's or a pre-position's CNTR (audit
		// stage7-step7c, Should fix 1): queued first, the CNTR takes the next
		// slot and the LPW1 follows a command gap later, so the CNTR lands with
		// the cut. Queued to the driver's thread, which keeps only the newest
		// and sends it when the command gap allows; the model follows what it
		// actually sends. Bug hunt 2: within a scene too, when the pairing's
		// CNTR (below) and this LPW1 both wait, the driver writes the CNTR
		// first and the LPW1 a command gap later (BarcoAsciiDriver's worker
		// takes pendingContrast first). That CNTR is never above the need: it
		// is paired against the LED now or where it will be, never a lower
		// LED; only the LED comes one command gap later.
		if (out.lightCommand >= 0 && applyGain && fadeToBlack != FadeToBlack::Deep)
		{
			// F130 (B5-CRIT-01): record in-flight gain immediately before issuing light write command.
			RecordInFlightLightLocked(out.lightCommand, &out, frameStatus);
			if (out.jump) driver->SetLightJump(out.lightCommand);
			else driver->SetLight(out.lightCommand);
			queuedLight = out.lightCommand;
		}
		if (allowed && contrastCommand < 0)
		{
			// CNTR is paired with the LED's modelled light now: never above the
			// paired value for the modelled LED (policy 3.4; planner's 7c-2
			// answer 4). While the scene has highlights (VP's headroom is
			// limited), CNTR stops at dmd_clip_cntr: above it more CNTR adds no
			// highlight light (the highlight floor keeps the LED where that
			// suffices). Feeding the clip into the headroom instead would make
			// each CNTR step ask for the next.
			int limit = out.vpHeadroom < 1e8 ? DmdClipLocked() : -1;
			if (newBrightCut)
			{
				const int cutLevel = led.cutCntrDump
					? CutLevelLocked()
					: (std::max)(CutLevelLocked(), pairing.Contrast());
				const int brightLimit = pairing.Contrast() > 50
					? (std::min)(cutLevel, pairing.Contrast())
					: cutLevel;
				limit = limit >= 50 ? (std::min)(limit, brightLimit) : brightLimit;
			}
			// cut_lead: window (review 2026-10-17): while a led cut is pending
			// CNTR does not rise (the port is kept for the cut); it may still
			// descend, never staying above the need.
			if (!newBrightCut && (out.cutLeadHold || pendingBrightCutSequence != 0))
				limit = limit >= 50 ? std::min(limit, pairing.Contrast()) : pairing.Contrast();
			// F138 / D-S2: during an ordinary fade hold or custom-dim fade-to-black, contrast may only
			// step DOWN (never pump upward).
			if (fadeDownAllowed)
				limit = limit >= 50 ? std::min(limit, pairing.Contrast()) : pairing.Contrast();
			// cntr_pair_predict (post-merge audit 2026-10-17, owner rule): paired against
			// the LED where it will be when this CNTR lands (cntr_latency_ms ahead), so
			// CNTR is never above the need at landing. Off: the LED now, as before.
			// Bug hunt 2 (render-ahead): the CNTR lands cntr_latency_ms after now,
			// which is the frame's display time less its lead.
			if (led.cntrPairPredict)
				FillLedLandingsLocked(out.lightCommand >= 0 && applyGain &&
					fadeToBlack != FadeToBlack::Deep ? out.lightCommand : -1, landingsScratch, frameStatus);
			else
				landingsScratch.clear();
			const double pairedLed = CntrPairLedFraction(led.cntrPairPredict, ledModel, landingsScratch,
				CommandLeadMs(projector.cntrLatencyMs, frameAheadMs));
			// cntr_pair_predict, bright cut's fade-up (cntr-cut fix 2026-10-18, owner rule: CNTR
			// never above need): VP's gain is held under the fade-up's gain ceiling (GainLocked:
			// min(recoveryLimit, ...), recoveryLimit <= the ceiling), so the software share the
			// pairing credits is at most that ceiling. vpHeadroom alone came from the sustained
			// highlight, which still held the previous scene's lower highlight for
			// highlight_persist_ms after the cut: CNTR fell to 50 on headroom the fade-up does
			// not allow, then rose again (55 50 54 ... at the real frame rate) once the window
			// saw the new scene. And during the fade-up CNTR never rises (7c-2): the ceiling
			// follows each descent down. Off = vpHeadroom and the dump point only, as before.
			double headroom = out.vpHeadroom;
			if (newBrightCut && (led.cntrPairPredict || led.cutCntrDump))
			{
				headroom = std::min(headroom, std::max(1.0, cutCeiling));
			}
			else if (led.cntrPairPredict && pairing.Ceiling() >= 0 && (recovery.Active() || pendingRecovery))
			{
				headroom = std::min(headroom, recovery.Active() ? recovery.GainCeiling() :
					std::max(1.0, pendingRecoveryCeiling));
				pairing.SetCeiling(std::min(pairing.Ceiling(), pairing.Contrast()));
			}
			contrastCommand = pairing.Update(1.0 / SafeLedFractionValue(pairedLed, led), headroom, limit);
			if (contrastCommand >= 0) driver->SetContrastAsync(contrastCommand);
		}
		if (newBrightCut)
		{
			pairing.SetCeiling(pairing.Contrast());
			if (led.shapedRecovery)
			{
				const double dmd = pairing.Light(DmdClipLocked());
				const double cLight = pairing.Light(pairing.Contrast());
				pendingRecoveryCeiling = cutCeiling *
					(cLight > 0.0 ? std::min(1.0, dmd / cLight) : 1.0);
			}
		}
		const double firedCutAheadMs = (lastBrightCutSequence > sequence)
			? static_cast<double>(lastBrightCutSequence - sequence) * sourcePeriodMs
			: cutAheadMs;
		if (newBrightCut && contrastCommand >= 0 && led.lookahead &&
			cntrLeadMs >= firedCutAheadMs + sourcePeriodMs)
			cntrPrepositionLate.fetch_add(1, std::memory_order_relaxed);
		if (contrastCommand > 50) assistContrastDriven = true;
		policy = out;
		gain.knee = out.knee;
		++ticks;
		if (out.lightCommand >= 0 || contrastCommand >= 0 || pendingLog.empty())
		{
			// The LED : CNTR command ratio for the owner (planner's step 7
			// answer 1).
			const DriverStatus status = frameStatus ? *frameStatus : driver->Status();
			std::ostringstream log;
			log << (out.log.empty() ? compensator.FormatLastLog(out) : out.log)
				<< " cntr=" << pairing.Contrast() << (contrastCommand >= 0 ? " sent" : "")
				<< " lpw1:cntr=" << status.lightSends << ":" << status.contrastSends;
			pendingLog = log.str();
			pendingLogSent = out.lightCommand >= 0 || contrastCommand >= 0;
		}
	}

	void LedDriveModule::StepFadeToBlackLocked(uint64_t sequence, double timeMs, const DriverStatus* frameStatus)
	{
		if ((led.ftbCustomDim == FtbCustomDim::Off && fadeToBlack == FadeToBlack::Normal) ||
			!applyGain || !driver)
			return;
		const bool black = IsTrueBlack(latest);
		if (!black) blackSinceMs = -1.0;
		else if (blackSinceMs < 0.0) blackSinceMs = timeMs;
		// Light coming in the queue: leave before it reaches the screen.
		bool lightAhead = false;
		if (sequence != 0)
			for (auto it = predictions.upper_bound(sequence);
				it != predictions.end() && it->first <= sequence + (led.lookahead ? lookaheadDepth : 0); ++it)
				lightAhead = lightAhead || Corrected(it->second).apl >= 17.5;
		const DriverStatus status = frameStatus ? *frameStatus : driver->Status();
		switch (fadeToBlack)
		{
		case FadeToBlack::Normal:
			// Only with look-ahead: leaving must be seen coming.
			if (led.ftbCustomDim != FtbCustomDim::Off && black && !lightAhead && lookaheadCovers &&
				timeMs - blackSinceMs >= led.ftbBlackMs && modelledLevel <= led.ledFloorBlack &&
				intentFloorLevel <= 0 &&   // intent limits: never below their floor
				!status.busy && !status.sequenceBusy &&
				driver->QueueSequence(CustomDimDown(led), led.ftbStepMs))
			{
				fadeToBlack = FadeToBlack::Deep;
				HoldContrastLocked();
				pendingLog = led.ftbCustomDim == FtbCustomDim::Turns ?
					"Dynamic Drive: fade to black - custom dim on, colours taking turns" :
					"Dynamic Drive: fade to black - custom dim on, colours together";
				pendingLogSent = true;
			}
			break;
		case FadeToBlack::Deep:
			if ((!black || lightAhead || led.ftbCustomDim == FtbCustomDim::Off || intentFloorLevel > 0) &&
				driver->QueueSequenceNow(CustomDimUp(led), led.ftbStepMs))
			{
				fadeToBlack = FadeToBlack::Leaving;
				// Then the LED straight to the coming scene's level.
				const int targetLight = compensator.Light();
				RecordInFlightLightLocked(targetLight, nullptr, frameStatus);
				driver->SetLightJump(targetLight);
				queuedLight = targetLight;
				pendingLog = "Dynamic Drive: fade to black - picture returning, custom dim off";
				pendingLogSent = true;
			}
			break;
		case FadeToBlack::Leaving:
			if (!status.sequenceBusy)
			{
				fadeToBlack = FadeToBlack::Normal;
				// The controller may have moved meanwhile: resend its level.
				const int targetLight = compensator.Light();
				RecordInFlightLightLocked(targetLight, nullptr, frameStatus);
				driver->SetLight(targetLight);
				queuedLight = targetLight;
			}
			break;
		}
	}

	double LedDriveModule::MsSinceLastFrame() const
	{
		std::lock_guard<std::mutex> guard(mutex);
		return MsSinceLastFrameLocked();
	}

	double LedDriveModule::MsSinceLastFrameLocked() const
	{
		// audit 2026-10-16: on the module's own clock when the frame arrived
		// (BeginFrameAt's time may be another clock, as in the tests).
		return lastFrameWallMs < 0.0 ? 1e12 : NowMs() - lastFrameWallMs;
	}

	// audit 2026-10-16: led_idle_restore_s in compensate - no video for that
	// long (pause, stop): out of the custom dim (LDMM 0, when configured or
	// engaged), CNTR to 50 when it is or may be elsewhere, the LED to the
	// ceiling; the controller and models start again from there, waiting for
	// a fresh measurement.
	// SCO-D-6 / RA2-L4: the level idle restores return to while VP-V still drives (the pre-VP light clamped to
	// led_ceiling, else led_ceiling), recorded for the status line and the "LED restore" fallback entry. Mutex held.
	RestoreChoice LedDriveModule::NoteRestoreChoiceLocked()
	{
		const RestoreChoice choice = ChooseIdleRestoreLevel(preVpLight, led.ledCeiling);
		restoreStatus = choice.status;
		if (choice.status.empty())
			fallbacks.Release(kRestoreFallbackId);
		else
			fallbacks.Engage(kRestoreFallbackId, choice.status);
		return choice;
	}

	void LedDriveModule::RestoreIdleCompensateLocked()
	{
		if (!driver) return;
		const int restoreLevel = NoteRestoreChoiceLocked().level;
		const DriverStatus status = driver->Status();
		if (fadeToBlack != FadeToBlack::Normal || led.ftbCustomDim != FtbCustomDim::Off)
			driver->QueueSequenceNow(CustomDimUp(led), led.ftbStepMs);
		fadeToBlack = FadeToBlack::Normal;
		blackSinceMs = -1.0;
		if (pairing.Contrast() != 50 || status.contrastBusy ||
			(status.lastSentContrast >= 0 && status.lastSentContrast != 50))
			driver->SetContrastAsync(50);
		driver->SetLightJump(restoreLevel);
		compensator.Reset(restoreLevel);
		pairing.Reset(50);
		pairing.SetCeiling(-1);
		recovery.Stop();
		pendingRecovery = false;
		pendingRecoverySequence = 0;
		pendingBrightCutSequence = 0;
		pendingBrightCutCeiling = 1e9;
		recoveryLimit = 1e9;
		policy = ControllerOutput();
		holding = false;
		wasInFadeHold = false;
		modelledLevel = restoreLevel;
		commands.clear();
		queuedLight = -1;
		ledModel.Reset(LedFractionLocked(modelledLevel));
		contrastCommands.clear();
		contrastModel.Reset(1.0);
		haveStats = false;
		pendingCut = pendingFade = false;
		currentFrameFade = false;
		gain.active = false;
		gain.gain = 1.0;
		lastConfirmedGain = 1.0;
		inFlightGain = 1.0;
	}

	double LedDriveModule::CompensationGainForLightLevelLocked(int level, const ControllerOutput& out) const
	{
		const double frac = SafeLedFractionValue(LedFractionLocked(level), led);
		const double raw = CompensationGainForLed(1.0 / frac, out, contrastModel.Value());
		const double limited = (std::min)(recoveryLimit, raw);
		return std::isfinite(limited) ? (std::max)(1.0, limited) : 1.0;
	}

	double LedDriveModule::CompensationGainForLightLevelLocked(int level) const
	{
		return CompensationGainForLightLevelLocked(level, policy);
	}

	void LedDriveModule::RecordInFlightLightLocked(int targetLevel, const ControllerOutput* out, const DriverStatus* frameStatus)
	{
		if (driverWasLinkLost)
			return;
		const double candidateGain = out
			? CompensationGainForLightLevelLocked(targetLevel, *out)
			: CompensationGainForLightLevelLocked(targetLevel);
		bool lightInFlight = queuedLight >= 0;
		if (!lightInFlight && driver)
		{
			const DriverStatus status = frameStatus ? *frameStatus : driver->Status();
			lightInFlight = status.busy ||
				(status.lastSentLight >= 0 && status.lastSentLight != status.lastLight);
		}
		// F130: when an earlier unconfirmed write is already in flight, never overwrite a lower
		// in-flight gain with a higher one (prevents flash if the earlier higher-light command landed).
		inFlightGain = lightInFlight ? (std::min)(inFlightGain, candidateGain) : candidateGain;
	}

	void LedDriveModule::SetIdleRepaintCallback(IdleRepaintCallback callback)
	{
		std::lock_guard<std::mutex> guard(mutex);
		idleRepaintCallback = std::move(callback);
	}

	CompensationGain LedDriveModule::BeginNonVideoRedraw()
	{
		// F131: non-video redraws (pause menu or idle-restore neutral repaint) must NEVER update
		// lastFrameWallMs (so menus do not reset the 10 s idle timer) and must never clear
		// idleRestored or step the controller.
		std::lock_guard<std::mutex> guard(mutex);
		return GainLocked();
	}

	bool LedDriveModule::IdleRestoreAwaitingNeutralRedraw() const
	{
		std::lock_guard<std::mutex> guard(mutex);
		return idleRestoreAwaitingNeutralRedraw;
	}

	void LedDriveModule::NotifyNeutralRedrawShown()
	{
		bool wakeThread = false;
		{
			std::lock_guard<std::mutex> guard(mutex);
			if (!idleRestoreAwaitingNeutralRedraw)
				return;
			idleRestoreAwaitingNeutralRedraw = false;
			neutralRedrawRequestWallMs = -1.0;
			neutralRedrawAttempts = 0;
			if (stopping || !live || !driver)
				return;
			idleRestored = true;
			if (compensating && applyGain)
			{
				RestoreIdleCompensateLocked();
				DebugLog::Log("Dynamic Drive: no video for %d s (neutral non-video redraw shown); LED back to %d, CNTR 50 (led_idle_restore_s)%s%s",
					led.idleRestoreS, modelledLevel,
					restoreStatus.empty() ? "" : "; ", restoreStatus.c_str());
			}
			else if (led.mode == Mode::Script && applyGain)
			{
				scriptIdleRestorePending = true;
				wakeThread = true;
			}
		}
		if (wakeThread)
			wake.notify_all();
	}

	std::string LedDriveModule::LookaheadWarning() const
	{
		std::lock_guard<std::mutex> guard(mutex);
		return lastLookaheadWarning;
	}

	bool LedDriveModule::ReadBackEnabled() const
	{
		std::lock_guard<std::mutex> guard(mutex);
		return projector.readBack;
	}

	bool LedDriveModule::CustomDimEngaged() const
	{
		std::lock_guard<std::mutex> guard(mutex);
		return fadeToBlack != FadeToBlack::Normal;
	}

	CompensationGain LedDriveModule::GainLocked() const
	{
		CompensationGain current = gain;
		const bool linkLost = live && driver && ReadDriverLinkLost(driver->Status(), 0);
		if (linkLost)
		{
			// F130 (fix-answers-4.md:19, reverses Prompt 25): when power/port dies mid-command,
			// take the LOWER of gainForPrevLight and gainForInFlightLight so the picture is never
			// flashed ~2.5x too bright if the projector light already rose. Briefly too dark is safer.
			current.knee = led.knee;
			current.eotf = led.compensationEotf;
			current.domain = GainDomain::Linear;
			current.veil = 0.0;
			if (!compensating || !applyGain || !led.adaptiveGamma || awaitingContrastReset || hdrHold)
			{
				current.active = false;
				current.gain = 1.0;
				return current;
			}
			const double lowerGain = (std::max)(1.0, (std::min)(lastConfirmedGain, inFlightGain));
			current.active = lowerGain > 1.0;
			current.gain = lowerGain;
			return current;
		}
		if (hdrHold || idleRestored || idleRestoreAwaitingNeutralRedraw)
		{
			current.active = false;
			current.gain = 1.0;
			return current;
		}
		// adaptive_gamma off (owner 2026-10-14): compensate still drives the
		// LED and CNTR; only the picture's gain stays at 1 (audit 2026-10-14b).
		if (compensating && applyGain && led.adaptiveGamma && !awaitingContrastReset)
		{
			// Follow the LED's modelled level every frame, never the target, so
			// content brightness stays constant while it moves.
			current.active = true;
			current.domain = GainDomain::Linear;
			current.gain = holding ? heldGain : std::min(recoveryLimit,
				CompensationGainForLed(1.0 / SafeLedFractionValue(ledModel.Value(), led), policy, contrastModel.Value()));
		}
		return current;
	}

	CompensationGain LedDriveModule::CurrentGain() const
	{
		std::lock_guard<std::mutex> guard(mutex);
		return GainLocked();
	}

	bool LedDriveModule::DrivingProjector() const
	{
		std::lock_guard<std::mutex> guard(mutex);
		return live && !(driver && ReadDriverLinkLost(driver->Status(), 0));
	}

	std::string LedDriveModule::RestoreStatus() const
	{
		std::lock_guard<std::mutex> guard(mutex);
		return restoreStatus;
	}

	DriverStatus LedDriveModule::ProjectorStatus() const
	{
		std::lock_guard<std::mutex> guard(mutex);
		return driver ? driver->Status() : DriverStatus{};
	}

	int LedDriveModule::Ticks() const
	{
		std::lock_guard<std::mutex> guard(mutex);
		return ticks;
	}

	bool LedDriveModule::WaitUntil(std::chrono::steady_clock::time_point when)
	{
		std::unique_lock<std::mutex> lock(mutex);
		return !clock->WaitUntil(wake, lock, when, [this] { return stopping; });
	}

	bool LedDriveModule::WaitUntil(std::chrono::steady_clock::time_point when, uint64_t generation)
	{
		std::unique_lock<std::mutex> lock(mutex);
		return !clock->WaitUntil(wake, lock, when, [this, generation] { return stopping || configGeneration != generation; });
	}

	bool LedDriveModule::WaitUntilScript(std::chrono::steady_clock::time_point when, uint64_t generation, bool expectedHdrHold)
	{
		std::unique_lock<std::mutex> lock(mutex);
		return !clock->WaitUntil(wake, lock, when, [this, generation, expectedHdrHold] {
			return stopping || configGeneration != generation ||
				(led.mode == Mode::Script && hdrHold != expectedHdrHold) || scriptIdleRestorePending;
		});
	}

	void LedDriveModule::Run()
	{
		// Bug hunt 2026-10-17: the start-up below (open, handshake, light
		// range) can take seconds; Reconfigure reassigns the members under the
		// mutex meanwhile, so the start-up works on copies taken under it.
		// Review 2026-10-17: named apart from the members, which the loop
		// below keeps reading under the mutex (a shadowing copy there would
		// reload the start-up settings after every Reconfigure).
		ProjectorConfig startProjector;
		LedDriveConfig startLed;
		{
			std::lock_guard<std::mutex> guard(mutex);
			startProjector = projector;
			startLed = led;
		}
		const FluxModel startFlux(startProjector.fluxTable);
		const std::string protocol = EffectiveProtocol(startProjector, startLed);
		// Retired source (owner 2026-10-15): an older file naming it runs
		// VP's own copy of the script.
		if (startLed.pythonSourceRetired)
			DebugLog::Log("Dynamic Drive: command_source: python / mode: listen is retired; this configuration runs VP's "
				"copy of the script (internal_script), which drives the port itself");
		std::unique_ptr<IProjectorDriver> opened = CreateProjectorDriver(protocol, startProjector, portFactory, clock);
		struct OpeningDriverScope
		{
			std::mutex& mu;
			IProjectorDriver*& slot;
			OpeningDriverScope(std::mutex& m, IProjectorDriver*& s, IProjectorDriver* d, bool& abortNow)
				: mu(m), slot(s)
			{
				std::lock_guard<std::mutex> g(mu);
				slot = d;
				if (abortNow && slot)
					slot->BeginShutdown();
			}
			~OpeningDriverScope()
			{
				std::lock_guard<std::mutex> g(mu);
				slot = nullptr;
			}
		};
		std::string error;
		bool driving = protocol != "none";
		// F132: when the serial port is missing at startup, retry opening with the existing
		// exponential reopen back-off schedule (2000 ms doubling to 30000 ms) and run normal
		// startup baseline (BringToKnownState) once when it succeeds.
		constexpr int kInitialStartupRetryBackoffMs = 2000;
		constexpr int kMaxStartupRetryBackoffMs = 30000;
		bool startupOpenPending = false;
		int startupRetryBackoffMs = 0;
		std::chrono::steady_clock::time_point startupRetryAt{};
		{
			OpeningDriverScope openScope(mutex, openingDriver, opened.get(), stopping);
			if (!opened->Open(error))
			{
				bool stopNow = false;
				{
					std::lock_guard<std::mutex> g(mutex);
					stopNow = stopping;
					openingDriver = nullptr;
				}
				if (stopNow)
				{
					opened->Close();
					return;
				}
				opened->Close();
				startupOpenPending = (protocol != "none");
				startupRetryBackoffMs = startupOpenPending ? kInitialStartupRetryBackoffMs : 0;
				startupRetryAt = startupOpenPending
					? (clock->Now() + std::chrono::milliseconds(startupRetryBackoffMs))
					: std::chrono::steady_clock::time_point{};
				startupRetryingPort.store(startupOpenPending, std::memory_order_release);
				DebugLog::Log("Dynamic Drive: %s; startup port open failed, continuing as a dry run (retrying with back-off: %d ms)",
					error.c_str(), startupRetryBackoffMs);
				// F132 / LE-02: keep dry-run fallback visible and truthful (retrying port with back-off).
				fallbacks.Engage(kDryRunFallbackId,
					"not connected: " + error + "; Dynamic Drive in dry run (retrying port with back-off)");
				opened = CreateProjectorDriver("none", startProjector, portFactory, clock);
				opened->Open(error);
				driving = false;
			}
		}
		{
			std::lock_guard<std::mutex> g(mutex);
			if (stopping)
			{
				opened->Close();
				return;
			}
		}
		// GEM-192: surface auto-framing downgrade to unacknowledged script bytes immediately after Open().
		SyncDriverFallbacks(opened->Status().framingDowngraded);
		// audit 2026-10-16: LDMM 0 at every start on a driven projector (one
		// command), not only while the custom dim is configured: a crash during
		// the custom dim with the setting later switched off left the
		// projector in custom mode.
		int takeoverLight = -1;
		if (!startupOpenPending)
		{
			OpeningDriverScope knownStateScope(mutex, openingDriver, opened.get(), stopping);
			// F128 (Owner 2026-12-24 20:51/20:57): always send CNTR 50 and starting light level once at startup
			// in BOTH Script and Compensate modes when Dynamic Drive is ON.
			BringToKnownState(*opened, startLed.ledCeiling, driving || startLed.ftbCustomDim != FtbCustomDim::Off,
				driving || startLed.mode == Mode::Script, &takeoverLight);
		}
		const LightRange range = opened->QueryLightRange();
		DebugLog::Log("Dynamic Drive: running mode=%s protocol=%s tick=%d ms gamma_boost=%.2f led_latency=%d ms",
			ModeName(startLed.mode), driving ? protocol.c_str() : "none (dry run)", startLed.tickMs, startLed.gammaBoost,
			startProjector.ledLatencyMs);
		if (startFlux.Linear())
			DebugLog::Log("Dynamic Drive: no flux_table; assuming flux proportional to LPW1 (lpw_max=%d%s)",
				range.known ? range.maximum : startLed.ledCeiling, range.known ? "" : ", from led_ceiling");
		bool framingDowngraded = false;
		{
			std::lock_guard<std::mutex> guard(mutex);
			driver = std::move(opened);
			preVpLight = takeoverLight;   // SCO-D-6: what every restore returns the LED to
			restoreStatus.clear();
			const DriverStatus driverStatus = driver->Status();
			seenSends = driverStatus.lightSends;
			framingDowngraded = driverStatus.framingDowngraded;
			live = driving;
			// The settings now in force (a Reconfigure during the start-up
			// found no driver and only stored them).
			compensating = led.mode == Mode::Compensate;
			// Compensation is applied to the picture only while the projector
			// is really being driven; a dry run never changes the picture.
			applyGain = driving && led.mode != Mode::LogOnly && led.mode != Mode::PictureOnly;
			// F130 (B5-CRIT-01): baseline startup just set ledCeiling & CNTR 50 -> neutral 1.0 gain.
			lastConfirmedGain = 1.0;
			inFlightGain = 1.0;
		}
		SyncDriverFallbacks(framingDowngraded);

		LedDriveConfig current;
		uint64_t generation = 0;
		{
			std::lock_guard<std::mutex> guard(mutex);
			current = led;
			generation = configGeneration;
		}
		ScriptController controller(current);
		controller.Reset(current.ledCeiling, 50);
		// Set once script mode has sent a CNTR other than 50: the exit, or a
		// switch to compensate, puts it back to 50.
		bool contrastDriven = false;
		bool restoreAssist = false;
		// Bug hunt 2026-10-17: a script LPW1/CNTR whose write failed is sent
		// again at the next tick (the controller already believes it, so the
		// script itself would never repeat it: CNTR stuck at 51).
		int resendLight = -1;
		int resendContrast = -1;
		// Bug hunt 2 (2026-10-17): a script CNTR schedule cut short by new
		// settings (the controller already believed its final value; the
		// projector kept the last value written): that value is sent at the next
		// tick, completing the schedule - CNTR is never left above the need
		// (a stuck 51). Not a failed write, so not under
		// script_resend_failed_writes; the script itself was never interrupted.
		int completeContrast = -1;
		// Hunt 3 (LED4): the cut-short schedule's LPW1, when the settings came
		// before it was written (script_pacing's measure window): sent before
		// completeContrast, so the step keeps the script's order (LPW1 first).
		int completeLight = -1;
		// Set when this tick's sends were cut short by new settings.
		bool cutShort = false;
		// Bug hunt 2: idle-restore passes that found a write failed and tried again.
		int idleRetries = 0;
		// F137 / D-S1: single-owner HDR hold state tracked on the Script thread.
		bool scriptHdrHolding = false;
		// Bug hunt 2: in mode: script, the start-up's full light and CNTR 50
		// (BringToKnownState) that failed to write are sent at the first tick
		// like a failed script write (the controller starts from them).
		if (driving && (current.mode == Mode::Script || current.mode == Mode::Compensate))
		{
			const DriverStatus status = driver->Status();
			if (current.mode == Mode::Script)
			{
				if (status.lastSentLight < 0) resendLight = current.ledCeiling;
				if (status.lastSentContrast != 50) resendContrast = 50;
			}
			else
			{
				// F126: Compensate mode retries failed initial startup writes so baseline lands.
				if (status.lastSentLight < 0)
				{
					std::lock_guard<std::mutex> guard(mutex);
					RecordInFlightLightLocked(current.ledCeiling, nullptr, &status);
					driver->SetLightJump(current.ledCeiling);
					queuedLight = current.ledCeiling;
				}
				if (status.lastSentContrast != 50) driver->SetContrastAsync(50);
			}
		}
		// Post-merge audit 2026-10-17: a script send's resend value - only when the
		// write itself did not happen. A missing reply is not a failed write (the
		// projector may well have taken it; the driver keeps Barco's 2 s after it).
		auto scriptSend = [this](const char* mnemonic, int value) -> int
		{
			bool written = false;
			driver->SendScript(mnemonic, value, &written);
			return written ? -1 : value;
		};
		// The resend log: at most once per 10 s, with the count since the last line.
		std::chrono::steady_clock::time_point resendLogTime{};
		int resendsNotLogged = 0;
		auto logResend = [&](const char* mnemonic, int value)
		{
			++resendsNotLogged;
			const auto now = clock->Now();
			if (resendLogTime == std::chrono::steady_clock::time_point{} ||
				now - resendLogTime >= std::chrono::seconds(10))
			{
				DebugLog::Log("Dynamic Drive: re-sending %s %d (the last write failed; %d re-send(s) since the last report)",
					mnemonic, value, resendsNotLogged);
				resendLogTime = now;
				resendsNotLogged = 0;
			}
		};
		auto setSmoothing = [this](bool on, int contrast)
		{
			std::lock_guard<std::mutex> guard(mutex);
			if (on != smoothing) smoother.Reset(contrast);
			smoothing = on;
			if (!on && !compensating)
			{
				gain.active = false;
				gain.gain = 1.0;
			}
		};
		auto smoothingWanted = [&] {
			return current.mode == Mode::Script && current.scriptSmoothing && applyGain &&
				current.adaptiveGamma;
		};
		setSmoothing(smoothingWanted(), 50);
		std::string lastLog;
		auto lastLogTime = clock->Now();
		for (;;)
		{
			const auto tickStart = clock->Now();
			// F132: retry opening a missing serial port at startup with exponential back-off
			// (2 s doubling to 30 s); once open succeeds, run normal startup baseline once.
			if (startupOpenPending && tickStart >= startupRetryAt)
			{
				ProjectorConfig retryProjector;
				LedDriveConfig retryLed;
				bool stopBeforeRetry = false;
				{
					std::lock_guard<std::mutex> guard(mutex);
					stopBeforeRetry = stopping;
					retryProjector = projector;
					retryLed = led;
				}
				if (stopBeforeRetry)
					break;
				const std::string retryProtocol = EffectiveProtocol(retryProjector, retryLed);
				if (retryProtocol == "none")
				{
					startupOpenPending = false;
					startupRetryingPort.store(false, std::memory_order_release);
				}
				else
				{
					std::unique_ptr<IProjectorDriver> retryDriver =
						CreateProjectorDriver(retryProtocol, retryProjector, portFactory, clock);
					std::string retryError;
					bool retryOpened = false;
					{
						OpeningDriverScope retryScope(mutex, openingDriver, retryDriver.get(), stopping);
						retryOpened = retryDriver->Open(retryError);
					}
					bool stopAfterOpen = false;
					{
						std::lock_guard<std::mutex> guard(mutex);
						stopAfterOpen = stopping;
					}
					if (stopAfterOpen)
					{
						retryDriver->Close();
						break;
					}
					if (!retryOpened)
					{
						retryDriver->Close();
						startupRetryBackoffMs = std::min(startupRetryBackoffMs * 2, kMaxStartupRetryBackoffMs);
						startupRetryAt = clock->Now() + std::chrono::milliseconds(startupRetryBackoffMs);
						DebugLog::Log("Dynamic Drive: %s; startup port retry failed, retrying in %d ms",
							retryError.c_str(), startupRetryBackoffMs);
						fallbacks.Engage(kDryRunFallbackId,
							"not connected: " + retryError + "; Dynamic Drive in dry run (retrying port with back-off)");
					}
					else
					{
						{
							std::lock_guard<std::mutex> guard(mutex);
							retryLed = led;
						}
						int retryTakeoverLight = -1;
						{
							OpeningDriverScope knownStateScope(mutex, openingDriver, retryDriver.get(), stopping);
							BringToKnownState(*retryDriver, retryLed.ledCeiling, true, true, &retryTakeoverLight);
						}
						bool stopAfterBaseline = false;
						{
							std::lock_guard<std::mutex> guard(mutex);
							stopAfterBaseline = stopping;
						}
						if (stopAfterBaseline)
						{
							RestoreFullLight(*retryDriver, ChooseRestoreLevel(retryTakeoverLight, retryLed.ledCeiling).level,
								true, true, nullptr);
							retryDriver->Close();
							break;
						}
						(void)retryDriver->QueryLightRange();
						std::unique_ptr<IProjectorDriver> oldDriver;
						bool retryFramingDowngraded = false;
						{
							std::lock_guard<std::mutex> guard(mutex);
							oldDriver = std::move(driver);
							driver = std::move(retryDriver);
							preVpLight = retryTakeoverLight;
							restoreStatus.clear();
							const DriverStatus st = driver->Status();
							seenSends = st.lightSends;
							seenContrastSends = st.contrastSends;
							retryFramingDowngraded = st.framingDowngraded;
							modelledLevel = led.ledCeiling;
							commands.clear();
							queuedLight = -1;
							ledModel.Reset(LedFractionLocked(modelledLevel));
							contrastCommands.clear();
							pairing.Reset(50);
							pairing.SetCeiling(-1);
							contrastModel.Reset(1.0);
							compensator.Reset(led.ledCeiling);
							recovery.Stop();
							pendingRecovery = false;
							pendingRecoverySequence = 0;
							pendingBrightCutSequence = 0;
							pendingBrightCutCeiling = 1e9;
							recoveryLimit = 1e9;
							policy = ControllerOutput();
							holding = false;
							wasInFadeHold = false;
							currentFrameFade = false;
							driverWasLinkLost = false;
							lastConfirmedGain = 1.0;
							inFlightGain = 1.0;
							live = true;
							compensating = led.mode == Mode::Compensate;
							applyGain = led.mode != Mode::LogOnly && led.mode != Mode::PictureOnly;
							ApplyIntentLimitsLocked();
							current = led;
							generation = configGeneration;
						}
						if (oldDriver)
							oldDriver->Close();
						driving = true;
						startupOpenPending = false;
						startupRetryingPort.store(false, std::memory_order_release);
						fallbacks.Release(kDryRunFallbackId);
						SyncDriverFallbacks(retryFramingDowngraded);
						controller = ScriptController(current);
						controller.Reset(current.ledCeiling, 50);
						scriptHdrHolding = false;
						if (current.mode == Mode::Script || current.mode == Mode::Compensate)
						{
							const DriverStatus status = driver->Status();
							if (current.mode == Mode::Script)
							{
								if (status.lastSentLight < 0) resendLight = current.ledCeiling;
								if (status.lastSentContrast != 50) resendContrast = 50;
							}
							else
							{
								if (status.lastSentLight < 0)
								{
									std::lock_guard<std::mutex> guard(mutex);
									RecordInFlightLightLocked(current.ledCeiling, nullptr, &status);
									driver->SetLightJump(current.ledCeiling);
									queuedLight = current.ledCeiling;
								}
								if (status.lastSentContrast != 50) driver->SetContrastAsync(50);
							}
						}
						DebugLog::Log("Dynamic Drive: port %s opened on retry; running mode=%s protocol=%s",
							retryProjector.port.c_str(), ModeName(current.mode), retryProtocol.c_str());
					}
				}
			}
			FrameStats stats;
			bool have = false;
			bool restoreScriptIdle = false;   // audit 2026-10-16
			bool hdrHoldNow = false;          // F137 / D-S1
			IdleRepaintCallback repaintToInvoke;
			// script_lookahead (owner 2026-10-17): this tick's queued frames.
			bool scriptAhead = false;
			ScriptLookaheadInput aheadInput;
			std::string scriptWarning;
			{
				std::lock_guard<std::mutex> guard(mutex);
				if (stopping) break;
				if (generation != configGeneration)
				{
					// New settings: the script controller carries on from the
					// LED's current level and the projector's current CNTR
					// (step 7b: CNTR is real, so it is not reset to 50 here).
					generation = configGeneration;
					current = led;
					if (current.mode != Mode::Script)
						scriptHdrHolding = false;
					const DriverStatus status = driver->Status();
					const int contrastNow = controller.Contrast();
					const int lightNow = controller.Light();
					controller = ScriptController(current);
					controller.Reset(status.lastSentLight >= 0 ? status.lastSentLight : current.ledCeiling,
						contrastNow);
					// Bug hunt 2: a schedule these settings cut short (or a CNTR
					// skipped for them) left the port on another value than the
					// controller believes: complete it at the next tick. A failed
					// write is already queued as a resend (not sent twice).
					completeContrast = -1;
					completeLight = -1;
					if (cutShort && status.lastSentContrast >= 0 && status.lastSentContrast != contrastNow &&
						resendContrast < 0 && !status.contrastBusy)
					{
						// Hunt 3 (LED4): the schedule's LPW1 was not written either
						// (Apply inside script_pacing's measure window): it is
						// completed too, ahead of the CNTR, and the controller
						// carries on from it.
						if (status.lastSentLight >= 0 && status.lastSentLight != lightNow && resendLight < 0 &&
							!status.busy)
						{
							completeLight = lightNow;
							controller.Reset(lightNow, contrastNow);
						}
						completeContrast = contrastNow;
						// script_smoothing: the cut schedule's unsent landings never
						// come; the bridge restarts from the projector's value.
						if (smoothing) smoother.Reset(status.lastSentContrast);
					}
					cutShort = false;
					// The controller's light is the port's (lastSentLight): an
					// LPW1 resend would repeat what the projector already has.
					if (status.lastSentLight >= 0) resendLight = -1;
					// From compensate with CNTR assist above 50: back to 50
					// first (7c-1), which the script controller assumes.
					if (current.mode != Mode::Compensate && assistContrastDriven)
					{
						restoreAssist = true;
						assistContrastDriven = false;
						pairing.Reset(50);
						contrastModel.Reset(1.0);
						controller.Reset(controller.Light(), 50);
					}
				}
				hdrHoldNow = hdrHold;
				// audit 2026-10-16: led_idle_restore_s (0 = off) - no video for
				// that long after frames had come (pause, stop): the projector
				// goes back to full light once, and internal_script no longer
				// acts on the last frame's statistics until frames return.
				// F131: when a host repaint callback is wired, request one neutral
				// non-video repaint FIRST and defer raising projector light until
				// NotifyNeutralRedrawShown() confirms neutral output is on screen.
				const bool idle = driving && current.idleRestoreS > 0 && lastFrameWallMs >= 0.0 &&
					MsSinceLastFrameLocked() >= current.idleRestoreS * 1000.0;
				if (idle && !idleRestored && !idleRestoreAwaitingNeutralRedraw)
				{
					const bool alreadyNeutral = lastFrameNeutral.load(std::memory_order_acquire);
					if (!alreadyNeutral && idleRepaintCallback && ((compensating && applyGain) || (current.mode == Mode::Script && applyGain)))
					{
						idleRestoreAwaitingNeutralRedraw = true;
						neutralRedrawRequestWallMs = NowMs();
						neutralRedrawAttempts = 1;
						repaintToInvoke = idleRepaintCallback;
					}
					else
					{
						idleRestored = true;
						if (compensating && applyGain)
						{
							RestoreIdleCompensateLocked();
							DebugLog::Log("Dynamic Drive: no video for %d s%s; LED back to %d, CNTR 50 (led_idle_restore_s)%s%s",
								current.idleRestoreS,
								alreadyNeutral ? " (last frame already neutral; no repaint needed)" : "",
								modelledLevel,
								restoreStatus.empty() ? "" : "; ", restoreStatus.c_str());
						}
						else if (current.mode == Mode::Script && applyGain)
							restoreScriptIdle = true;
					}
				}
				else if (idle && !idleRestored && idleRestoreAwaitingNeutralRedraw)
				{
					// S1 (F131): if the neutral repaint fails or is not shown within 2 control-loop ticks,
					// retry requesting repaint once, then raise projector light anyway with a visible log line.
					const double retryIntervalMs =
						static_cast<double>((std::max)(current.tickMs, 1)) * kNeutralRedrawRetryTicks;
					const double nowMs = NowMs();
					if (neutralRedrawRequestWallMs < 0.0)
						neutralRedrawRequestWallMs = nowMs;
					if (nowMs - neutralRedrawRequestWallMs >= retryIntervalMs)
					{
						if (idleRepaintCallback && neutralRedrawAttempts < kMaxNeutralRedrawAttempts &&
							((compensating && applyGain) || (current.mode == Mode::Script && applyGain)))
						{
							++neutralRedrawAttempts;
							neutralRedrawRequestWallMs = nowMs;
							repaintToInvoke = idleRepaintCallback;
							DebugLog::Log("Dynamic Drive: neutral idle repaint not shown after %.0f ms; retrying (attempt %d of %d, led_idle_restore_s)",
								retryIntervalMs, neutralRedrawAttempts, kMaxNeutralRedrawAttempts);
						}
						else
						{
							const int attemptsMade = neutralRedrawAttempts;
							idleRestoreAwaitingNeutralRedraw = false;
							neutralRedrawRequestWallMs = -1.0;
							neutralRedrawAttempts = 0;
							idleRestored = true;
							if (compensating && applyGain)
							{
								RestoreIdleCompensateLocked();
								DebugLog::Log("Dynamic Drive: neutral idle repaint not shown after %d attempt(s); raising LED to %d, CNTR 50 anyway (led_idle_restore_s)%s%s",
									attemptsMade, modelledLevel,
									restoreStatus.empty() ? "" : "; ", restoreStatus.c_str());
							}
							else if (current.mode == Mode::Script && applyGain)
							{
								restoreScriptIdle = true;
								DebugLog::Log("Dynamic Drive: neutral idle repaint not shown after %d attempt(s); restoring projector light anyway (led_idle_restore_s)",
									attemptsMade);
							}
						}
					}
				}
				if (scriptIdleRestorePending)
				{
					scriptIdleRestorePending = false;
					if (driving && current.mode == Mode::Script && applyGain)
						restoreScriptIdle = true;
				}
				have = haveStats && !idle;
				if (!compensating)
				{
					stats = latest;
					stats.cut = pendingCut;
					stats.fade = pendingFade;
					pendingCut = pendingFade = false;
				}
				if (current.mode == Mode::Script && current.scriptLookahead)
				{
					// The frames queued after the one being shown, corrected
					// like compensate's predictions (and their maximum, the
					// script's highlight test, by the same ratio).
					scriptAhead = true;
					UpdateLookaheadWarningLocked();
					scriptWarning.swap(pendingWarning);
					const size_t depth = LookaheadDepthLocked();
					if (lastFrameSequence != 0 && depth > 0)
						for (auto it = predictions.upper_bound(lastFrameSequence);
							it != predictions.end() && it->first <= lastFrameSequence + depth; ++it)
						{
							FrameStats predicted = Corrected(it->second);
							predicted.maximum = Scaled(it->second.maximum, correction);
							aheadInput.ahead.push_back({ it->first, predicted });
						}
					aheadInput.onScreenSequence = lastFrameSequence;
					aheadInput.onScreenMs = lastFrameMs;
					aheadInput.nowMs = NowMs() -
						std::chrono::duration<double, std::milli>(clock->Now() - tickStart).count();
					aheadInput.sourcePeriodMs = sourceFps > 0.0 ? 1000.0 / sourceFps : framePeriodMs;
					aheadInput.sendOffsetMs = current.scriptPacing ? current.scriptMeasureMs : 0.0;
					aheadInput.nextTickMs = ScriptTickBoundMs(current);
					aheadInput.ledLatencyMs = projector.ledLatencyMs;
					aheadInput.ledSettleMs = projector.ledSettleMs;
					aheadInput.cntrLatencyMs = projector.cntrLatencyMs;
					aheadInput.commandGapMs = std::max(projector.minCommandGapMs, current.scriptEchoMs);
				}
			}
			if (!scriptWarning.empty()) DebugLog::Log("%s", scriptWarning.c_str());
			// F131: invoke host neutral-repaint request strictly outside mutex (never lock-invert).
			if (repaintToInvoke)
				repaintToInvoke();
			auto sendsDone = tickStart;
			// The script's sleep after an LPW1 when no CNTR follows it.
			auto scriptFloor = tickStart;
			if (restoreAssist)
			{
				restoreAssist = false;
				completeContrast = -1;   // the controller now starts from 50
				// Bug hunt 2: a failed write is re-sent at the next tick (the
				// controller believes 50 and would never send it itself).
				bool written = false;
				const bool ok = driver->SendScript("CNTR", 50, &written);
				resendContrast = written ? -1 : 50;
				DebugLog::Log("Dynamic Drive: left compensate; contrast set to 50%s", ok ? "" : " (not confirmed)");
			}
			if (have) idleRetries = 0;
			if (restoreScriptIdle)
			{
				// audit 2026-10-16: led_idle_restore_s in internal_script - full
				// light and CNTR 50 (only what differs from what the script
				// believes), and the script carries on from there when video
				// returns.
				// Bug hunt 2026-10-17: decided from what the port last saw too,
				// not only the controller's belief (a failed write of 50 left
				// the projector at 51 while the script believed 50).
				const DriverStatus status = driver->Status();
				int idleLevel = current.ledCeiling;
				std::string idleStatus;
				{
					std::lock_guard<std::mutex> guard(mutex);
					const RestoreChoice choice = NoteRestoreChoiceLocked();   // SCO-D-6 / RA2-L4: pre-VP clamped to ceiling
					idleLevel = choice.level;
					idleStatus = choice.status;
				}
				// Bug hunt 2: a pending resend counts only while the port has not
				// seen the value since (the driver's reopen resync may have
				// written it): never sent twice.
				const bool lightAt = controller.Light() == idleLevel && !status.busy &&
					(status.lastSentLight < 0 ? resendLight < 0 : status.lastSentLight == idleLevel);
				const bool contrastAt = controller.Contrast() == 50 && !status.contrastBusy &&
					(status.lastSentContrast < 0 ? resendContrast < 0 : status.lastSentContrast == 50);
				bool lightWritten = lightAt, contrastWritten = contrastAt;
				const bool light = lightAt || driver->SendScript("LPW1", idleLevel, &lightWritten);
				const bool contrast = contrastAt || driver->SendScript("CNTR", 50, &contrastWritten);
				// Bug hunt 2: a write that failed (not a missing reply) is tried
				// again - at the next pass while video is still away, or as a
				// resend at the first tick once it returns (the controller
				// believes full light and 50 and would never send them itself).
				resendLight = lightWritten ? -1 : idleLevel;
				resendContrast = contrastWritten ? -1 : 50;
				completeContrast = -1;
				const bool retry = !lightWritten || !contrastWritten;
				controller.Reset(idleLevel, 50);
				{
					std::lock_guard<std::mutex> guard(mutex);
					if (smoothing) smoother.Reset(50);
					if (retry) idleRestored = false;
				}
				sendsDone = clock->Now();
				if (idleRetries == 0)
					DebugLog::Log("Dynamic Drive: no video for %d s; LED back to %d%s, CNTR 50%s (led_idle_restore_s)%s%s",
						current.idleRestoreS, idleLevel, light ? "" : " (not confirmed)",
						contrast ? "" : " (not confirmed)",
						idleStatus.empty() ? "" : "; ", idleStatus.c_str());
				else if (!retry)
					DebugLog::Log("Dynamic Drive: idle restore written after %d more attempt(s) (led_idle_restore_s)",
						idleRetries);
				idleRetries = retry ? idleRetries + 1 : 0;
			}

			if (current.mode == Mode::Compensate)
			{
				if (contrastDriven)
				{
					// Leaving script mode for compensate: CNTR back to 50, which
					// compensate assumes. (log_only and disable restore on exit.)
					bool written = false;
					const bool ok = driver->SendScript("CNTR", 50, &written);
					// Bug hunt 2: a failed write goes to the driver's own queue,
					// which repeats a failed write at its next slot until written
					// (compensate assumes 50; with cntr_assist off it never sends
					// CNTR itself). A newer compensate CNTR replaces it.
					if (!written) driver->SetContrastAsync(50);
					DebugLog::Log("Dynamic Drive: left script mode; contrast set to 50%s", ok ? "" : " (not confirmed)");
					controller.Reset(controller.Light(), 50);
					contrastDriven = false;
				}
				// Only now may compensate start (Should fix 6).
				std::lock_guard<std::mutex> guard(mutex);
				awaitingContrastReset = false;
			}
			setSmoothing(smoothingWanted(), controller.Contrast());
			if (compensating)
			{
				// mode: compensate steps per frame in BeginFrame(); this thread
				// only logs, so the render thread never writes the log.
				std::string log, warning;
				bool sent = false;
				{
					std::lock_guard<std::mutex> guard(mutex);
					warning.swap(pendingWarning);   // review 2026-10-17
					log.swap(pendingLog);
					sent = pendingLogSent;
					pendingLogSent = false;
				}
				if (!warning.empty()) DebugLog::Log("%s", warning.c_str());
				const auto now = clock->Now();
				if (!log.empty() && (sent || now - lastLogTime >= std::chrono::seconds(10)))
				{
					DebugLog::Log("%s%s", log.c_str(), applyGain ? "" : " (dry run)");
					lastLogTime = now;
				}
			}
			else if (current.mode == Mode::PictureOnly)
			{
				// Delta 12: no port, no controller; the statistics feed the
				// picture terms in BeginFrame(). A heartbeat in the log only.
				const auto now = clock->Now();
				if (now - lastLogTime >= std::chrono::seconds(10))
				{
					double veil = 0.0;
					{
						std::lock_guard<std::mutex> guard(mutex);
						veil = gain.veil;
					}
					DebugLog::Log("Dynamic Drive: picture only (RS-232 port not opened; veil %.2f)", veil);
					lastLogTime = now;
				}
			}
			else if (current.mode == Mode::Script && hdrHoldNow)
			{
				// F137 / D-S1: Script thread is the single owner of serial commands in Script mode.
				// Send ceiling light + CNTR 50 once when hdrHold engages, then send nothing else until release.
				if (!scriptHdrHolding)
				{
					scriptHdrHolding = true;
					if (driving && applyGain)
					{
						const DriverStatus status = driver->Status();
						const bool needLight = controller.Light() != current.ledCeiling ||
							status.lastSentLight < 0 || status.lastSentLight != current.ledCeiling;
						const bool needContrast = controller.Contrast() != 50 ||
							status.lastSentContrast < 0 || status.lastSentContrast != 50;
						if (needLight)
							(void)scriptSend("LPW1", current.ledCeiling);
						if (needContrast)
							(void)scriptSend("CNTR", 50);
						controller.Reset(current.ledCeiling, 50);
						contrastDriven = false;
						resendLight = -1;
						resendContrast = -1;
						completeLight = -1;
						completeContrast = -1;
						{
							std::lock_guard<std::mutex> guard(mutex);
							if (smoothing) smoother.Reset(50);
						}
						sendsDone = clock->Now();
						DebugLog::Log("Dynamic Drive: HDR output hold engaged (script); LED at %d, CNTR 50",
							current.ledCeiling);
					}
				}
			}
			else if (have)
			{
				if (current.mode == Mode::Script && scriptHdrHolding)
				{
					scriptHdrHolding = false;
					DebugLog::Log("Dynamic Drive: HDR output hold released (script)");
				}
				// Intent limits (2026-10-17): the script's lowest light level.
				{
					std::lock_guard<std::mutex> guard(mutex);
					controller.SetIntentFloor(intentFloorLevel);
				}
				// script_lookahead (owner 2026-10-17): decide from the frame on screen
				// when the command lands; no queued frames: the frame on screen.
				if (scriptAhead)
				{
					aheadInput.light = controller.Light();
					aheadInput.contrast = controller.Contrast();
					const ScriptLookaheadPlan plan = PlanScriptLookahead(current, controller, stats, aheadInput);
					controller.SetFloor(plan.floor);
					controller.SetLightHold(plan.kind == ScriptLookaheadPlan::Kind::PreLift ? plan.lightHold : -1);
					const auto atClock = [&](double ms)
					{
						return tickStart + std::chrono::microseconds(static_cast<long long>(
							std::max(0.0, ms - aheadInput.nowMs) * 1000.0));
					};
					if (plan.kind == ScriptLookaheadPlan::Kind::Ahead)
					{
						const bool cut = stats.cut, fade = stats.fade;
						stats = plan.stats;
						stats.cut = cut;
						stats.fade = fade;
					}
					else if (plan.kind == ScriptLookaheadPlan::Kind::CutJump)
					{
						// The cut's targets, each landing on its first frame.
						bool smoothNow = false;
						{
							std::lock_guard<std::mutex> guard(mutex);
							smoothNow = smoothing;
						}
						for (const ScriptTimedSend& send : plan.sends)
						{
							if (!WaitUntilScript(std::max(sendsDone, atClock(send.atMs)), generation, false))
								break;
							if (send.light)
							{
								if (CustomDimEngaged()) continue;
								resendLight = scriptSend("LPW1", send.value);
								controller.Reset(send.value, controller.Contrast());
							}
							else
							{
								if (smoothNow)
								{
									std::lock_guard<std::mutex> guard(mutex);
									smoother.Plan({ { send.atMs + projector.cntrLatencyMs, send.value } });
								}
								resendContrast = scriptSend("CNTR", send.value);
								controller.Reset(controller.Light(), send.value);
								if (send.value != 50) contrastDriven = true;
								if (smoothNow)
								{
									std::lock_guard<std::mutex> guard(mutex);
									smoother.Sent(NowMs() + projector.cntrLatencyMs);
								}
							}
							sendsDone = clock->Now();
						}
						DebugLog::Log("LED script: look-ahead cut in %.0f ms (frame %llu): light %d contrast %d%s",
							plan.cutMs - aheadInput.nowMs, static_cast<unsigned long long>(plan.targetSequence),
							controller.Light(), controller.Contrast(), applyGain ? "" : " (dry run)");
						lastLogTime = clock->Now();
						{
							std::lock_guard<std::mutex> guard(mutex);
							++ticks;
						}
						WaitUntilScript(std::max(sendsDone, tickStart + std::chrono::milliseconds(
							current.scriptPacing ? std::max(current.scriptMeasureMs, 10) : current.tickMs)), generation, false);
						continue;
					}
					else if (plan.kind == ScriptLookaheadPlan::Kind::PreLift && plan.preliftTarget >= 0 &&
						!CustomDimEngaged())
					{
						// Black until the bright scene: the light comes up to the
						// pre-lift cap now, the rest lands with the cut.
						if (!WaitUntilScript(std::max(sendsDone, atClock(aheadInput.nowMs + aheadInput.sendOffsetMs)), generation, false))
							continue;
						resendLight = scriptSend("LPW1", plan.preliftTarget);
						controller.Reset(plan.preliftTarget, controller.Contrast());
						sendsDone = clock->Now();
						DebugLog::Log("LED script: look-ahead exit from black in %.0f ms: pre-lift to %d%s",
							plan.cutMs - aheadInput.nowMs, plan.preliftTarget, applyGain ? "" : " (dry run)");
					}
				}
				const ControllerOutput out = controller.Tick(stats);
				// Bug hunt 2026-10-17: repeat a failed write with what the script
				// now believes, at the next tick's start. Review 2026-10-17: after
				// its decision (which never depends on the port) and only for a
				// command this tick does not send itself, so the script's own
				// command stream is unchanged.
				// script_resend_failed_writes off (restore switch): the pure script stream.
				if (!current.scriptResendFailedWrites)
					resendLight = resendContrast = -1;
				if (resendLight >= 0 && (out.lightCommand >= 0 || CustomDimEngaged()))
					resendLight = -1;
				if (!out.contrastSchedule.empty())
					resendContrast = completeContrast = -1;
				// Bug hunt 2: nothing to repeat when the port already has the value
				// (the driver's resync after a reopen writes what the script
				// intended): never sent twice.
				if (resendLight >= 0 || resendContrast >= 0 || completeContrast >= 0)
				{
					const DriverStatus status = driver->Status();
					if (!status.busy && status.lastSentLight >= 0 && status.lastSentLight == controller.Light())
						resendLight = -1;
					if (!status.contrastBusy && status.lastSentContrast >= 0 &&
						status.lastSentContrast == controller.Contrast())
						resendContrast = completeContrast = -1;
				}
				// The cut schedule's LPW1 is not needed once the port has it.
				if (completeLight >= 0)
				{
					const DriverStatus status = driver->Status();
					if (!status.busy && status.lastSentLight == completeLight)
						completeLight = -1;
				}
				// Bug hunt 2 (#10): nothing more is sent once new settings have
				// come (as for each CNTR of a schedule): a script LPW1 written after
				// a switch to compensate would be taken as compensate's own.
				auto settingsUnchanged = [&]
				{
					std::lock_guard<std::mutex> guard(mutex);
					if (stopping)
						return false;
					if (current.mode == Mode::Script && hdrHold)
						return false;
					if (generation == configGeneration)
						return true;
					cutShort = true;
					return false;
				};
				if (resendLight >= 0 && settingsUnchanged())
				{
					logResend("LPW1", controller.Light());
					resendLight = scriptSend("LPW1", controller.Light());
					sendsDone = clock->Now();
				}
				// Hunt 3 (LED4): the cut schedule's LPW1 first - before its CNTR, or
				// before this tick's own schedule (the controller already believes it,
				// so the tick would not send it).
				if (completeLight >= 0 && settingsUnchanged())
				{
					DebugLog::Log("Dynamic Drive: LPW1 %d sent (its schedule was cut short by new settings)", completeLight);
					if (!CustomDimEngaged())
						resendLight = scriptSend("LPW1", completeLight);
					sendsDone = clock->Now();
				}
				completeLight = -1;
				if ((resendContrast >= 0 || completeContrast >= 0) && settingsUnchanged())
				{
					if (resendContrast >= 0)
						logResend("CNTR", controller.Contrast());
					else
						DebugLog::Log("Dynamic Drive: CNTR %d sent (its schedule was cut short by new settings)",
							controller.Contrast());
					const bool completing = resendContrast < 0;
					completeContrast = -1;
					resendContrast = scriptSend("CNTR", controller.Contrast());
					if (controller.Contrast() != 50) contrastDriven = true;
					if (completing && resendContrast < 0)
					{
						std::lock_guard<std::mutex> guard(mutex);
						if (smoothing)
						{
							const double landMs = NowMs() + projector.cntrLatencyMs;
							smoother.Plan({ { landMs, controller.Contrast() } });
							smoother.Sent(landMs);
						}
					}
					sendsDone = clock->Now();
				}
				if (current.scriptPacing)
				{
					// script_pacing: script (fix under test, owner 2026-10-15): the
					// script's own rhythm - its screenshot time before acting,
					// each echo's time, its sleeps, and the next loop at once.
					std::vector<ScriptSend> sends;
					const int lengthMs = PaceScriptTick(out, current.scriptMeasureMs, current.scriptEchoMs, sends);
					const double tickStartMs = NowMs() -
						std::chrono::duration<double, std::milli>(clock->Now() - tickStart).count();
					bool smoothNow = false;
					{
						std::lock_guard<std::mutex> guard(mutex);
						smoothNow = smoothing;
						if (smoothNow && !out.contrastSchedule.empty())
						{
							std::vector<std::pair<double, int>> landings;
							for (const ScriptSend& send : sends)
								if (!send.light)
									landings.push_back({ tickStartMs + send.offsetMs + projector.cntrLatencyMs, send.value });
							smoother.Plan(landings);
						}
					}
					for (const ScriptSend& send : sends)
					{
						if (!WaitUntilScript(std::max(sendsDone, tickStart + std::chrono::milliseconds(send.offsetMs)), generation, false))
						{
							std::lock_guard<std::mutex> guard(mutex);
							if (generation != configGeneration)
								cutShort = true;   // bug hunt 2 (only on settings change, never on HDR hold)
							break;
						}
						if (send.light)
						{
							if (CustomDimEngaged()) continue;
							resendLight = scriptSend("LPW1", send.value);
						}
						else
						{
							resendContrast = scriptSend("CNTR", send.value);
							if (send.value != 50) contrastDriven = true;
							if (smoothNow)
							{
								std::lock_guard<std::mutex> guard(mutex);
								smoother.Sent(NowMs() + projector.cntrLatencyMs);
							}
						}
						sendsDone = clock->Now();
					}
					scriptFloor = tickStart + std::chrono::milliseconds(std::max(lengthMs, 10));   // never a spin
					const auto now = clock->Now();
					if (out.lightCommand >= 0 || !out.contrastSchedule.empty() ||
						now - lastLogTime >= std::chrono::seconds(10))
					{
						if (out.log != lastLog || now - lastLogTime >= std::chrono::seconds(10))
							DebugLog::Log("%s (script pacing)%s", out.log.c_str(), applyGain ? "" : " (dry run)");
						lastLog = out.log;
						lastLogTime = now;
					}
					{
						std::lock_guard<std::mutex> guard(mutex);
						++ticks;
					}
					// No tick_ms floor: the script starts its next loop at once.
					WaitUntilScript(std::max(sendsDone, scriptFloor), generation, false);
					continue;
				}
				// Step 7b: the script's own commands, sent synchronously in its
				// own timing - LPW1 at the tick start, then each CNTR after the
				// script's sleep, counted from the end of the previous send
				// (the planner's step 7 answer 3). Every scheduled CNTR is sent,
				// repeats included, as the script did.
				bool smoothNow = false;
				{
					std::lock_guard<std::mutex> guard(mutex);
					smoothNow = smoothing;
					if (smoothNow && !out.contrastSchedule.empty())
					{
						// Planned landings, moved to the real times as each goes out.
						std::vector<std::pair<double, int>> landings;
						const double base = NowMs() + projector.cntrLatencyMs;
						for (const ContrastStep& step : out.contrastSchedule)
							landings.push_back({ base + step.offsetMs, step.contrast });
						smoother.Plan(landings);
					}
				}
				// Never LPW1 while the custom dim is on (Reconfigure leaves it
				// before script mode runs; this only guards the order).
				if (out.lightCommand >= 0 && !CustomDimEngaged() && settingsUnchanged())
				{
					resendLight = scriptSend("LPW1", out.lightCommand);
					sendsDone = clock->Now();
					// The script slept 200 ms after LPW1 even with no CNTR to
					// follow; keep that with a tick_ms below it (audit note 4).
					if (out.contrastSchedule.empty())
						scriptFloor = sendsDone + std::chrono::milliseconds(out.durationMs);
				}
				int previousOffset = 0;
				for (const ContrastStep& step : out.contrastSchedule)
				{
					// New settings end the tick at once (Should fix 6): the
					// rest of a schedule is not sent under the new mode.
					if (!WaitUntilScript(sendsDone + std::chrono::milliseconds(step.offsetMs - previousOffset), generation, false))
					{
						std::lock_guard<std::mutex> guard(mutex);
						if (generation != configGeneration)
							cutShort = true;   // bug hunt 2 (only on settings change, never on HDR hold)
						break;
					}
					previousOffset = step.offsetMs;
					resendContrast = scriptSend("CNTR", step.contrast);
					sendsDone = clock->Now();
					if (step.contrast != 50) contrastDriven = true;
					if (smoothNow)
					{
						std::lock_guard<std::mutex> guard(mutex);
						smoother.Sent(NowMs() + projector.cntrLatencyMs);
					}
				}
				const auto now = clock->Now();
				// Log changes, plus a heartbeat every ten seconds.
				if (out.lightCommand >= 0 || !out.contrastSchedule.empty() ||
					now - lastLogTime >= std::chrono::seconds(10))
				{
					if (out.log != lastLog || now - lastLogTime >= std::chrono::seconds(10))
						DebugLog::Log("%s%s", out.log.c_str(), applyGain ? "" : " (dry run)");
					lastLog = out.log;
					lastLogTime = now;
				}
				std::lock_guard<std::mutex> guard(mutex);
				++ticks;
			}
			if (current.mode == Mode::Script && !hdrHoldNow && scriptHdrHolding)
			{
				scriptHdrHolding = false;
				DebugLog::Log("Dynamic Drive: HDR output hold released (script)");
			}
			// The next tick: tick_ms after this one started, and never before
			// this tick's last command went out (or the script's sleep after
			// an LPW1). New settings, HDR hold toggle, or startup retry wake early;
			// a stop ends the loop at its top.
			auto nextWake = std::max({ tickStart + std::chrono::milliseconds(current.tickMs), sendsDone, scriptFloor });
			if (startupOpenPending && startupRetryAt < nextWake)
				nextWake = std::max(tickStart, startupRetryAt);
			WaitUntilScript(nextWake, generation, scriptHdrHolding);
		}
		startupRetryingPort.store(false, std::memory_order_release);

		FadeToBlack fadeSnapshot = FadeToBlack::Normal;
		int restoreTakeover = -1;
		{
			std::lock_guard<std::mutex> guard(mutex);
			gain.active = false;
			gain.gain = 1.0;
			lastConfirmedGain = 1.0;
			inFlightGain = 1.0;
			smoothing = false;
			compensating = false;
			contrastDriven = contrastDriven || assistContrastDriven;
			fadeSnapshot = fadeToBlack;   // SCO-D-4: read under the mutex (the render thread writes it there)
			restoreTakeover = preVpLight;
		}
		// Bug hunt 2026-10-17: also restore CNTR when the port last saw
		// anything but 50 (a failed or stray write), whatever the flags say.
		{
			const DriverStatus status = driver->Status();
			if (status.contrastBusy || (status.lastSentContrast >= 0 && status.lastSentContrast != 50))
				contrastDriven = true;
		}
		if (driving)
		{
			RestoreOutcome restored;
			// SCO-D-6 (OQ-3): back to the level the projector had before VP took over; the ceiling, with a
			// visible status, when it could not report one.
			const RestoreChoice choice = ChooseRestoreLevel(restoreTakeover, current.ledCeiling);
			RestoreFullLight(*driver, choice.level,
				current.ftbCustomDim != FtbCustomDim::Off || fadeSnapshot != FadeToBlack::Normal, contrastDriven, &restored);
			std::lock_guard<std::mutex> guard(mutex);
			restoreConfirmed = restored.Confirmed();   // bug hunt 2: reported by Stop()
			restoreStatus = choice.status;
			if (choice.preVpKnown)
				fallbacks.Release(kRestoreFallbackId);
			else
				fallbacks.Engage(kRestoreFallbackId, choice.status);
		}
		driver->Close();
	}
}
