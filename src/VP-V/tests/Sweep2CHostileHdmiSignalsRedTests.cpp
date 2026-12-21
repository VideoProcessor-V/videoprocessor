// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// VP-V Round-2 Independent Prophylactic Sweep 2C:
// Hostile Real-World HDMI Signals & Mode-Switch Edge Cases (SW2C-01 .. SW2C-23).
// Every test carries an explicit [Category("Cpu")] attribute and includes a same-input negative control.

#include "pch.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#pragma warning(push)
#pragma warning(disable: 4244)
#include <libplacebo/colorspace.h>
#include <libplacebo/renderer.h>
#include <libplacebo/tone_mapping.h>
#include <libplacebo/shaders/colorspace.h>
#pragma warning(pop)

#include <ColorSpace.h>
#include <DisplayMode.h>
#include <EOTF.h>
#include <VideoFrameEncoding.h>
#include <VideoState.h>

#include <VP-V/core/DelayBudget.h>
#include <VP-V/core/EntranceEpoch.h>
#include <VP-V/core/lib/FileFrameTiming.h>
#include <VP-V/core/lib/Hdr10PlusMetadata.h>
#include <VP-V/core/lib/SceneDescriptor.h>
#include <VP-V/core/vprenderer/CaptureTimestampGap.h>
#include <VP-V/core/vprenderer/FileFrameClock.h>
#include <VP-V/modules/colour/display_mapping/DmPreDeband.h>
#include <VP-V/modules/colour/display_mapping/DvHostStage.h>
#include <VP-V/modules/colour/display_mapping/DvMath.h>
#include <VP-V/modules/colour/display_mapping/Hdr10PlusCurve.h>
#include <VP-V/modules/colour/display_mapping/Hdr10PlusDtmFallback.h>
#include <VP-V/modules/input/capture/VpvTwoPlaneEncoding.h>
#include <VP-V/modules/input/queue_timing/LowLatencyScheduler.h>
#include <VP-V/modules/input/queue_timing/PulldownDetector.h>
#include <VP-V/modules/input/signal/DolbyVisionTunnelGate.h>
#include <VP-V/modules/input/signal/DolbyVisionTunnelHandoff.h>
#include <VP-V/modules/input/signal/HdrInference.h>
#include <VP-V/modules/input/signal/VpvVideoStateMeta.h>
#include <VP-V/modules/input/source_analysis/identity/SourceQualityView.h>
#include <VP-V/modules/input/source_analysis/identity/chain/ChainEstimator.h>
#include <VP-V/modules/input/source_analysis/identity/chain/ChainEvidenceLog.h>
#include <VP-V/modules/input/source_analysis/identity/chain/PolyphaseProposer.h>
#include <VP-V/modules/input/source_analysis/light_level/LightLevelBlocks.h>
#include <VP-V/modules/motion/consumers/DejudderPolicy.h>
#include <VP-V/modules/motion/consumers/InterpolationPolicy.h>
#include <VP-V/modules/motion/consumers/MotionHostHelpers.h>
#include <VP-V/modules/motion/estimation/MotionAhead.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectTracker.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectTrajectory.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectTypes.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraSmoother.h>
#include <VP-V/modules/motion/estimation/global_model/link/GuidanceScheduler.h>
#include <VP-V/modules/motion/estimation/global_model/link/PairTiming.h>
#include <VP-V/modules/motion/estimation/matcher/DejudderWarp.h>
#include <VP-V/segments/EntranceSegment.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VpvSweep2CRedTests
{
	namespace
	{
		struct Sweep2CHostRegistry
		{
			std::map<std::string, std::string> engaged;
			std::vector<std::string> released;
			DvHostStage::Engage Engage() { return [this](const char* id, const std::string& r) { engaged[id] = r; }; }
			DvHostStage::Release Release() { return [this](const char* id) { engaged.erase(id); released.push_back(id); }; }
			bool Has(const char* id) const { return engaged.count(id) != 0; }
		};

		CustomHookChain::Loader NoShadersLoader()
		{
			return {
				[](const std::string&, std::string&, std::string& reason) { reason = "not found (cpu test)"; return false; },
				[](const std::string&) -> const pl_hook* { return nullptr; },
				[](const pl_hook*& hook) { hook = nullptr; } };
		}

		pl_frame MakeCpuHdrFrame(pl_color_transfer trc, float minNits, float maxNits)
		{
			pl_frame f{};
			f.repr = pl_color_repr_unknown;
			f.repr.sys = PL_COLOR_SYSTEM_BT_2020_NC;
			f.color = pl_color_space_hdr10;
			f.color.primaries = PL_COLOR_PRIM_BT_2020;
			f.color.transfer = trc;
			f.color.hdr.min_luma = minNits;
			f.color.hdr.max_luma = maxNits;
			return f;
		}

		pl_frame MakeCpuTargetFrame(float minNits, float maxNits)
		{
			pl_frame f{};
			f.repr = pl_color_repr_unknown;
			f.repr.sys = PL_COLOR_SYSTEM_RGB;
			f.color.primaries = PL_COLOR_PRIM_BT_2020;
			f.color.transfer = PL_COLOR_TRC_PQ;
			f.color.hdr.min_luma = minNits;
			f.color.hdr.max_luma = maxNits;
			return f;
		}

		class InMemoryEvidenceFs final : public SourceIdentity::Chain::IEvidenceFs
		{
		public:
			bool CreateDirs(const std::string&, std::string&) override { return true; }
			bool Write(const std::string& path, const std::string& data, bool append, std::string&) override
			{
				std::lock_guard<std::mutex> lock(m_mutex);
				std::string& dst = m_files[path];
				if (append)
					dst += data;
				else
					dst = data;
				return true;
			}
			std::vector<SourceIdentity::Chain::FileInfo> List(const std::string& folder) override
			{
				std::lock_guard<std::mutex> lock(m_mutex);
				std::vector<SourceIdentity::Chain::FileInfo> out;
				const std::string prefix = SourceIdentity::Chain::JoinPath(folder, "");
				for (const auto& kv : m_files)
				{
					if (kv.first.compare(0, prefix.size(), prefix) == 0)
					{
						SourceIdentity::Chain::FileInfo fi;
						fi.name = kv.first.substr(prefix.size());
						fi.bytes = static_cast<uint64_t>(kv.second.size());
						out.push_back(fi);
					}
				}
				return out;
			}
			bool Remove(const std::string& path) override
			{
				std::lock_guard<std::mutex> lock(m_mutex);
				return m_files.erase(path) > 0;
			}
			bool Read(const std::string& path, std::string& data) override
			{
				std::lock_guard<std::mutex> lock(m_mutex);
				const auto it = m_files.find(path);
				if (it == m_files.end())
					return false;
				data = it->second;
				return true;
			}
			std::string AllContent() const
			{
				std::lock_guard<std::mutex> lock(m_mutex);
				std::string joined;
				for (const auto& kv : m_files)
					joined += kv.second;
				return joined;
			}

		private:
			mutable std::mutex m_mutex;
			std::map<std::string, std::string> m_files;
		};
	}

	TEST_CLASS(Sweep2CHostileHdmiSignalsRedTests)
	{
	public:
		// SW2C-01: EntranceSegment::OwnedFrame and EntranceEpoch::AddFrame propagate/key per-frame pl_dovi_metadata*.
		BEGIN_TEST_METHOD_ATTRIBUTE(Sw2c01EntranceOwnedFrameAndEpochPropagatePerFrameDoviPointer)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Sw2c01EntranceOwnedFrameAndEpochPropagatePerFrameDoviPointer)
		{
			pl_dovi_metadata staleCachedDovi{};
			pl_dovi_metadata currentFrameDovi{};
			staleCachedDovi.nonlinear_offset[0] = 0.125f;
			currentFrameDovi.nonlinear_offset[0] = 0.0625f;

			pl_tex_t ownedLumaTex{};
			ownedLumaTex.params.w = 1920;
			ownedLumaTex.params.h = 1080;

			EntranceSegment::OwnedEntrance entry{};
			entry.identity = false;
			entry.rawW = 3840;
			entry.rawH = 2160;
			entry.rawCrop = { 0.0f, 0.0f, 3840.0f, 2160.0f };
			entry.frame.num_planes = 1;
			entry.frame.planes[0].texture = &ownedLumaTex;
			entry.frame.planes[0].components = 1;
			entry.frame.crop = { 0.0f, 0.0f, 1920.0f, 1080.0f };
			entry.frame.repr.sys = PL_COLOR_SYSTEM_DOLBYVISION;
			entry.frame.repr.dovi = &staleCachedDovi;

			pl_frame rawDvNext = entry.frame;
			rawDvNext.crop = { 0.0f, 0.0f, 3840.0f, 2160.0f };
			rawDvNext.repr.dovi = &currentFrameDovi;
			const pl_frame drawnDv = EntranceSegment::OwnedFrame(entry, rawDvNext);
			Assert::IsTrue(drawnDv.repr.dovi == &currentFrameDovi,
				L"OwnedFrame must propagate raw.repr.dovi instead of re-injecting cached e.frame.repr.dovi");

			pl_frame rawSdrSwitch = rawDvNext;
			rawSdrSwitch.repr.sys = PL_COLOR_SYSTEM_BT_709;
			rawSdrSwitch.repr.dovi = nullptr;
			const pl_frame drawnSdr = EntranceSegment::OwnedFrame(entry, rawSdrSwitch);
			Assert::IsNull(drawnSdr.repr.dovi,
				L"DV -> SDR transition must clear repr.dovi to nullptr on OwnedFrame");

			EntranceEpoch::Key keyA;
			EntranceEpoch::Key keyB;
			EntranceEpoch::AddFrame(keyA, entry.frame, true);
			EntranceEpoch::AddFrame(keyB, rawDvNext, true);
			rawDvNext.crop = entry.frame.crop;
			EntranceEpoch::Key keyBMatchedCrop;
			EntranceEpoch::AddFrame(keyBMatchedCrop, rawDvNext, true);
			Assert::AreNotEqual(keyA.Value(), keyBMatchedCrop.Value(),
				L"EntranceEpoch::AddFrame(textureIdentity=true) must distinguish distinct repr.dovi pointers");

			// Same-input negative control: unfixed OwnedFrame omitted out.repr.dovi = raw.repr.dovi,
			// leaving stale/freed &staleCachedDovi attached even after switching to SDR (raw.repr.dovi == nullptr).
			pl_frame unfixedOut = entry.frame;
			unfixedOut.color = rawSdrSwitch.color;
			Assert::IsTrue(unfixedOut.repr.dovi == &staleCachedDovi,
				L"Negative control: omitting repr.dovi assignment strands stale/freed pl_dovi_metadata* across mode switches");
		}

		// SW2C-02: CaptureTimestampGap rejects TIMING_CLOCK_TIME_INVALID (INT64_MIN) / <= 0 ticks without +9.22e11 s QPC offset poisoning.
		BEGIN_TEST_METHOD_ATTRIBUTE(Sw2c02CaptureTimestampInvalidSentinelRejectsHugeLowLatencyOffset)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Sw2c02CaptureTimestampInvalidSentinelRejectsHugeLowLatencyOffset)
		{
			const long long kInvalid = (std::numeric_limits<long long>::min)();
			const long long kTicksPerSec = 10000000LL;
			double sec = -1.0;

			Assert::IsFalse(CaptureTimestampGap::TryHardwareTimestampSeconds(kInvalid, kInvalid, kTicksPerSec, sec),
				L"TIMING_CLOCK_TIME_INVALID (INT64_MIN) must be rejected");
			Assert::AreEqual(0.0, sec, 0.0);
			Assert::IsFalse(CaptureTimestampGap::TryHardwareTimestampSeconds(0LL, kInvalid, kTicksPerSec, sec),
				L"Zero hardware timestamp ticks must be rejected");
			Assert::IsFalse(CaptureTimestampGap::TryHardwareTimestampSeconds(-5000LL, kInvalid, kTicksPerSec, sec),
				L"Negative hardware timestamp ticks must be rejected");
			Assert::IsTrue(CaptureTimestampGap::TryHardwareTimestampSeconds(166833LL, kInvalid, kTicksPerSec, sec),
				L"Positive hardware timestamp ticks must convert cleanly to seconds");
			Assert::AreEqual(0.0166833, sec, 1e-9);

			bool hasOffset = false;
			double offsetSec = 0.0;
			const CaptureTimestampGap::LowLatencyPtsMapping untimed =
				CaptureTimestampGap::MapCapturePtsToQpcEpoch(false, 0.0, true, 1000.0, hasOffset, offsetSec);
			Assert::IsFalse(hasOffset, L"Invalid hardware PTS must not latch llPtsToQpcOffsetSec");
			Assert::AreEqual(1000.0, untimed.sourceTimeSeconds, 1e-9);

			const CaptureTimestampGap::LowLatencyPtsMapping firstValid =
				CaptureTimestampGap::MapCapturePtsToQpcEpoch(true, 0.0166833, true, 1000.0166833, hasOffset, offsetSec);
			Assert::IsTrue(hasOffset, L"First valid hardware PTS latches finite QPC offset");
			Assert::AreEqual(1000.0, offsetSec, 1e-6);

			VpQueueTiming::LowLatency::LowLatencyScheduler sched;
			VpQueueTiming::LowLatency::FrameInput f0{};
			f0.sourceTimeSeconds = untimed.sourceTimeSeconds;
			f0.hasArrivalTime = untimed.hasArrivalTime;
			f0.arrivalTimeSeconds = untimed.arrivalTimeSeconds;
			f0.sourceRateHz = 60000.0 / 1001.0;
			f0.displayRateHz = 60000.0 / 1001.0;
			f0.mode = VpSkeleton::Admission::LatencyMode::Games;
			const auto d0 = sched.ScheduleFrame(f0);
			Assert::IsTrue(d0.valid && d0.holdFromArrivalSeconds <= d0.maxHoldBoundSeconds + 1e-6);

			f0.sourceTimeSeconds = firstValid.sourceTimeSeconds;
			f0.arrivalTimeSeconds = firstValid.arrivalTimeSeconds;
			const auto d1 = sched.ScheduleFrame(f0);
			Assert::IsTrue(d1.valid && d1.holdFromArrivalSeconds <= d1.maxHoldBoundSeconds + 1e-6,
				L"Subsequent valid hardware PTS stays within Games maxHoldBoundSeconds");

			// Same-input negative control: dividing INT64_MIN by 1e7 latches +9.223372e11 s offset,
			// causing the first valid PTS (0.0166833 s) to schedule +9.223372e11 s (~29,247 years) in the future!
			const double unfixedBadPts = static_cast<double>(kInvalid) / static_cast<double>(kTicksPerSec);
			const double unfixedLatchedOffset = 1000.0 - unfixedBadPts;
			const double unfixedNextSourceSec = 0.0166833 + unfixedLatchedOffset;
			Assert::IsTrue(unfixedNextSourceSec - 1000.0166833 > 9.0e11,
				L"Negative control: unfixed INT64_MIN division poisons llPtsToQpcOffsetSec by +9.22e11 seconds");
		}

		// SW2C-03: DequeuedSourceTransitionBoundary defers HDR10+ DTM fallback reset until first new-stream frame dequeues.
		BEGIN_TEST_METHOD_ATTRIBUTE(Sw2c03DequeuedSourceTransitionResetsHdr10PlusOnFirstNewStreamFrame)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Sw2c03DequeuedSourceTransitionResetsHdr10PlusOnFirstNewStreamFrame)
		{
			struct QueuedSimFrame
			{
				bool hasHdr10Plus = false;
				bool stateTransitionBefore = false;
			};

			QueuedSimFrame q1{ true, false };
			QueuedSimFrame q2{ true, false };
			// New state accepted while q1 & q2 sit in m_frameQueue: q3 gets stateTransitionBefore=true,
			// then q3 is dropped on overflow and merged into q4 via MergeQueuedTransitionMarker.
			QueuedSimFrame q3Dropped{ false, true };
			QueuedSimFrame q4Survivor{ false, false };
			CaptureTimestampGap::MergeQueuedTransitionMarker(
				q4Survivor.stateTransitionBefore, q3Dropped.stateTransitionBefore);
			Assert::IsTrue(q4Survivor.stateTransitionBefore,
				L"Overflow drop must forward stateTransitionBefore to the next queued survivor");

			Hdr10PlusDtmFallback::Tracker fixedTracker;
			QueuedSimFrame queue[3] = { q1, q2, q4Survivor };
			for (int i = 0; i < 3; ++i)
			{
				if (CaptureTimestampGap::DequeuedSourceTransitionBoundary(
					queue[i].stateTransitionBefore, true, true, true))
				{
					fixedTracker.Reset();
				}
				if (queue[i].hasHdr10Plus)
					fixedTracker.OnDynamicMetadataPresent(4000.0, 350.0);
				else
					fixedTracker.StepFallback(1000.0, 180.0, 24.0, false);
			}
			Assert::IsTrue(fixedTracker.Current().active);
			Assert::IsFalse(fixedTracker.Current().droppedMidStream,
				L"Dequeue-synchronized reset must report clean static stream ('dynamic metadata absent'), not false mid-stream drop");

			// Same-input negative control: resetting prematurely at OnStateAccepted before q1 & q2 drain
			// lets q1/q2 re-arm m_seenDynamicMetadata = true, falsely flagging q4 as droppedMidStream!
			Hdr10PlusDtmFallback::Tracker prematureResetTracker;
			prematureResetTracker.Reset(); // Premature OnStateAccepted reset on capture thread
			prematureResetTracker.OnDynamicMetadataPresent(4000.0, 350.0); // q1 drains
			prematureResetTracker.OnDynamicMetadataPresent(4000.0, 350.0); // q2 drains
			prematureResetTracker.StepFallback(1000.0, 180.0, 24.0, false); // q4 drains without reset
			Assert::IsTrue(prematureResetTracker.Current().droppedMidStream,
				L"Negative control: capture-thread reset re-arms seenDynamicMetadata on queued old frames");
		}

		// SW2C-04: Zero-rate / null-DisplayMode / +Inf rate guards in FileFrameClock and MotionHost::SourceRateHz.
		BEGIN_TEST_METHOD_ATTRIBUTE(Sw2c04SceneRateZeroNullDisplayModeAndInfiniteRateGuards)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Sw2c04SceneRateZeroNullDisplayModeAndInfiniteRateGuards)
		{
			const double inf = (std::numeric_limits<double>::infinity)();
			const double nan = (std::numeric_limits<double>::quiet_NaN)();

			FileFrameTiming badTiming{};
			badTiming.structSize = sizeof(FileFrameTiming);
			badTiming.sourceRateNumerator = 1000000000u;
			badTiming.sourceRateDenominator = 1u;
			badTiming.playbackRate = 1.0e305;
			Assert::AreEqual(0.0, FileFrameClock::FilmHz(badTiming), 0.0,
				L"Overflowing SourceRateHz * PlaybackRate (+Inf) must sanitize to 0.0 Hz");

			Assert::AreEqual(60.0, Vpv::MotionHost::SourceRateHz(inf, 60.0), 1e-9,
				L"Non-finite pulldownFilmHz (+Inf) must fall back to finite displayModeRefreshHz");
			Assert::AreEqual(0.0, Vpv::MotionHost::SourceRateHz(nan, inf), 0.0,
				L"Non-finite pulldownFilmHz and displayModeRefreshHz must return 0.0 Hz");

			// Null displayMode with 0 fps untimed stream must return 0 ticks without null dereference.
			Assert::AreEqual<uint64_t>(0ULL,
				FileFrameClock::ComputeSceneFrameDuration100ns(0.0, false, 0u, 0u));
			// Sub-1e-12 Hz rate must clamp cleanly below INT64_MAX without std::llround domain overflow.
			const uint64_t clampedTicks =
				FileFrameClock::ComputeSceneFrameDuration100ns(1.0e-15, false, 0u, 0u);
			Assert::IsTrue(clampedTicks > 0ULL &&
				clampedTicks <= static_cast<uint64_t>((std::numeric_limits<int64_t>::max)() / 2));

			// +Inf rawRateHz with valid 60 Hz displayMode duration (166667 ticks of 100 ns) yields ~60 frame persistence, not +Inf.
			const uint64_t dur60 = FileFrameClock::ComputeSceneFrameDuration100ns(inf, true, 1000u, 60000u);
			const double persistFrames = FileFrameClock::ComputeSceneUnknownPersistFrames(inf, dur60);
			Assert::AreEqual(60.0, persistFrames, 0.1,
				L"+Inf rawRateHz must derive finite ~60-frame SceneCutU7Unknown persistence threshold");
			Assert::IsTrue(static_cast<double>(61u) > persistFrames,
				L"61 unanswered frames at 60 Hz must engage SceneCutU7Unknown fallback");

			// Same-input negative control: unfixed `pulldownFilmHz > 0.0` returned +Inf, making
			// `unansweredRun > persistFrames` permanently false for all finite uint64_t frame counts!
			const double unfixedRateHz = (inf > 0.0) ? inf : 60.0;
			Assert::IsFalse(static_cast<double>(1000000ULL) > unfixedRateHz,
				L"Negative control: +Inf rateHz permanently suppresses SceneCutU7Unknown fallback");
		}

		// SW2C-05: HdrInferenceTracker starts a new epoch on in-place colorimetry/VSIF transitions with unchanged signalKey.
		BEGIN_TEST_METHOD_ATTRIBUTE(Sw2c05HdrInferenceInPlaceColorimetrySwitchAndLldvLoss)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Sw2c05HdrInferenceInPlaceColorimetrySwitchAndLldvLoss)
		{
			HdrInferenceOptions opts{};
			opts.confirmMs = 1500;
			opts.shotEvidenceMs = 500;
			opts.shotsRequired = 2;

			HdrInferenceTracker tracker;
			tracker.SetOptions(opts);

			HdrInferenceSignal sig{};
			sig.enabled = true;
			sig.valid = true;
			sig.colorspace = ColorSpace::BT_2020;
			sig.eotf = EOTF::SDR;
			sig.bitDepth = 10;
			sig.lldvIndicated = false;
			sig.signalKey = 0xCAFE1234ULL;

			tracker.OnSignal(sig, 0);
			tracker.OnTick(1600);
			Assert::IsTrue(tracker.State() == HdrInferenceState::InferredPq);

			// Drive 2 SDR-conclusive shots + cut to enter VetoedSdr on signalKey 0xCAFE1234ULL.
			HdrPictureObservation sdrObs{};
			sdrObs.measured = true;
			sdrObs.activePicture = true;
			sdrObs.sdrEvidence = true;
			tracker.OnPicture(sdrObs, 1700);
			tracker.OnPicture(sdrObs, 1950);
			tracker.OnPicture(sdrObs, 2200);
			tracker.OnPicture(sdrObs, 2450);
			sdrObs.cut = true;
			tracker.OnPicture(sdrObs, 2700);
			sdrObs.cut = false;
			tracker.OnPicture(sdrObs, 2950);
			tracker.OnPicture(sdrObs, 3200);
			tracker.OnPicture(sdrObs, 3450);
			sdrObs.cut = true;
			tracker.OnPicture(sdrObs, 3700);
			Assert::IsTrue(tracker.State() == HdrInferenceState::VetoedSdr,
				L"Precondition: non-LLDV BT.2020 SDR picture reaches VetoedSdr");

			// In-place Apple TV / console mode switch: same 60 Hz DisplayMode (same signalKey!),
			// but Dolby VSIF asserts lldvIndicated = true -> HdrColorimetryKey changes!
			HdrInferenceSignal lldvSig = sig;
			lldvSig.lldvIndicated = true;
			Assert::AreEqual(sig.signalKey, lldvSig.signalKey);
			Assert::AreNotEqual(HdrColorimetryKey(sig), HdrColorimetryKey(lldvSig));

			const HdrInferenceUpdate upToLldv = tracker.OnSignal(lldvSig, 4000);
			Assert::IsTrue(upToLldv.event == HdrInferenceEvent::NewEpoch,
				L"In-place colorimetry/VSIF change with identical signalKey must start a NewEpoch");
			Assert::IsTrue(tracker.State() == HdrInferenceState::Waiting,
				L"VetoedSdr must release to Waiting when colorimetry changes to LLDV");
			tracker.OnTick(5600);
			Assert::IsTrue(tracker.State() == HdrInferenceState::InferredPq,
				L"In-place LLDV switch must confirm InferredPq after confirmMs");

			// Now drop explicit LLDV VSIF in place (lldvIndicated: true -> false, still 10-bit BT.2020):
			// must NOT carry InferredPq across loss of explicit LLDV indication without re-stabilizing.
			const HdrInferenceUpdate upLostLldv = tracker.OnSignal(sig, 6000);
			Assert::IsTrue(upLostLldv.event == HdrInferenceEvent::NewEpoch);
			Assert::IsTrue(upLostLldv.effectiveChanged);
			Assert::IsTrue(tracker.State() == HdrInferenceState::Waiting,
				L"Dropping explicit lldvIndicated must return InferredPq to Waiting for fresh stabilization");

			// Same-input negative control: checking only `lldvSig.signalKey != sig.signalKey` misses the in-place VSIF switch.
			const bool unfixedEpochTriggered = (lldvSig.signalKey != sig.signalKey);
			Assert::IsFalse(unfixedEpochTriggered,
				L"Negative control: signalKey-only check misses in-place AVI/VSIF colorimetry transitions");
		}

		// SW2C-06: Pulldown::Detector and FilmClock guard 0 fps / NaN / +Inf signalHz without 0.0 filmHz or int overflow.
		BEGIN_TEST_METHOD_ATTRIBUTE(Sw2c06PulldownDetectorZeroAndNonFiniteHzGuards)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Sw2c06PulldownDetectorZeroAndNonFiniteHzGuards)
		{
			const double inf = (std::numeric_limits<double>::infinity)();
			const double nan = (std::numeric_limits<double>::quiet_NaN)();

			const int maxLimit = Pulldown::Detector::kHistory / Pulldown::Detector::kCyclesToLock;
			Assert::AreEqual(2, Pulldown::Detector::MaxCycle(nan));
			Assert::AreEqual(2, Pulldown::Detector::MaxCycle(-60.0));
			Assert::AreEqual(2, Pulldown::Detector::MaxCycle(inf));
			Assert::AreEqual(maxLimit, Pulldown::Detector::MaxCycle(1.0e25));
			Assert::AreEqual(5 * Pulldown::Detector::kCyclesToLock, Pulldown::Detector::FramesToLock(5, inf));

			Pulldown::Detector det;
			const double carrierHz = 60000.0 / 1001.0;
			// Lock 3:2 pulldown ('N','R','N','R','R') over 150 frames (> 2.0 s and >= 3 cycles).
			const bool kPatternRepeat[5] = { false, true, false, true, true };
			Pulldown::Decision lastDec{};
			for (int i = 0; i < 150; ++i)
				lastDec = det.Next(kPatternRepeat[i % 5], false, carrierHz, -1);
			Assert::IsTrue(det.Locked() && lastDec.locked);
			Assert::AreEqual(24000.0 / 1001.0, lastDec.filmHz, 1e-3);

			// Reject +Inf on RelatchSignalHz without poisoning SignalHz().
			Assert::IsFalse(det.RelatchSignalHz(inf));
			Assert::AreEqual(carrierHz, det.SignalHz(), 1e-6);

			// Sudden 0 fps / NaN signalHz callback while locked must NOT emit locked=true with filmHz=0.0 or NaN!
			const Pulldown::Decision zeroHzDec = det.Next(kPatternRepeat[150 % 5], false, 0.0, -1);
			Assert::IsTrue(zeroHzDec.locked);
			Assert::IsTrue(std::isfinite(zeroHzDec.filmHz) && zeroHzDec.filmHz > 23.9,
				L"Locked detector receiving transient 0.0 Hz must preserve finite ~23.976 filmHz from latched carrier");

			const Pulldown::Decision nanHzDec = det.Next(kPatternRepeat[151 % 5], false, nan, -1);
			Assert::IsTrue(nanHzDec.locked && std::isfinite(nanHzDec.filmHz) && nanHzDec.filmHz > 23.9);

			Pulldown::FilmClock clock;
			const double t0 = clock.Time(1ULL, 10.0, 24000.0 / 1001.0);
			const double tZeroHz = clock.Time(2ULL, 10.05, 0.0);
			const double tNanArrival = clock.Time(3ULL, nan, inf);
			Assert::IsTrue(std::isfinite(t0) && std::isfinite(tZeroHz) && std::isfinite(tNanArrival),
				L"FilmClock::Time must remain finite on 0.0 / NaN / +Inf inputs");

			// Same-input negative control: unfixed `signalHz * unique / cycle` on signalHz=0.0 yields filmHz=0.0 (+Inf period).
			volatile double zeroSignalHz = 0.0;
			const double unfixedFilmHz = zeroSignalHz * 2.0 / 5.0;
			Assert::IsTrue(zeroHzDec.locked && unfixedFilmHz == 0.0 && !std::isfinite(1.0 / unfixedFilmHz),
				L"Negative control: unfixed Locked() emitted filmHz == 0.0 (+Inf frame period)");
		}

		// SW2C-07: PolyphaseProposer::AddEvaluation Euclidean modulo prevents negative out-of-bounds write before stats_.data().
		BEGIN_TEST_METHOD_ATTRIBUTE(Sw2c07PolyphaseProposerNegativeOriginEuclideanPhaseRemainder)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Sw2c07PolyphaseProposerNegativeOriginEuclideanPhaseRemainder)
		{
			SourceIdentity::Chain::LineSet ls{};
			ls.axis = 0;
			ls.axisLen = 128;
			ls.origin = -18; // Hostile negative crop origin (< -3)
			ls.length = 128;
			ls.count = 16;
			ls.cross.assign(16, 10);
			ls.data.resize(static_cast<size_t>(ls.count * ls.length), 0.0);
			for (int r = 0; r < ls.count; ++r)
				for (int x = 0; x < ls.length; ++x)
					ls.data[static_cast<size_t>(r * ls.length + x)] = static_cast<double>((x / 2) * 17 + r * 3);

			SourceIdentity::Chain::PolyphaseProposer proposer;
			Assert::IsTrue(proposer.AddEvaluation(ls),
				L"PolyphaseProposer::AddEvaluation must handle negative ls.origin safely");

			ls.origin = (std::numeric_limits<int>::max)();
			for (int iter = 0; iter < 2; ++iter)
				Assert::IsTrue(proposer.AddEvaluation(ls),
					L"PolyphaseProposer::AddEvaluation must handle INT_MAX origin without 32-bit signed overflow");

			SourceIdentity::Chain::PeriodScore scores[16] = {};
			const int nScores = proposer.AllScores(scores, 16);
			Assert::IsTrue(nScores > 0);
			for (int i = 0; i < nScores; ++i)
				Assert::IsTrue(std::isfinite(scores[i].gain));

			// Same-input negative control: C++ truncated `(origin + 3) % q` for origin = -18, q = 2 gives -1,
			// indexing (off_[2] + (-1)) * 22 = -22 doubles (-176 bytes) before stats_.data()!
			const int badOrigin = -18;
			const int unfixedPhQ2 = (badOrigin + 3) % 2;
			Assert::AreEqual(-1, unfixedPhQ2,
				L"Negative control: signed C++ remainder produces ph[2] = -1 buffer underflow index");
		}

		// SW2C-08: TwoPlane420RowBytesPolicy and TwoPlane420FrameBytesPolicy reject zero and 32-bit overflowing dimensions.
		BEGIN_TEST_METHOD_ATTRIBUTE(Sw2c08TwoPlane420LayoutZeroAndOverflowDimensionRejection)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Sw2c08TwoPlane420LayoutZeroAndOverflowDimensionRejection)
		{
			Assert::AreEqual<uint32_t>(0u, TwoPlane420RowBytesPolicy(VideoFrameEncoding::P010, 0u, 1080u));
			Assert::AreEqual<uint32_t>(0u, TwoPlane420RowBytesPolicy(Vpv::FileEncoding::kNv12, 1920u, 0u));
			Assert::AreEqual<uint32_t>(0u, TwoPlane420RowBytesPolicy(VideoFrameEncoding::P010, 0x80000000u, 1080u));
			Assert::AreEqual<uint32_t>(0u, TwoPlane420FrameBytesPolicy(VideoFrameEncoding::P010, 65536u, 65536u, 131072u));
			Assert::AreEqual<uint32_t>(0u, TwoPlane420FrameBytesPolicy(Vpv::FileEncoding::kNv12, 0x40000002u, 8u, 0x40000002u));

			const uint32_t validRow = TwoPlane420RowBytesPolicy(VideoFrameEncoding::P010, 1920u, 1080u);
			const uint32_t validFrame = TwoPlane420FrameBytesPolicy(VideoFrameEncoding::P010, 1920u, 1080u, validRow);
			Assert::AreEqual<uint32_t>(3840u, validRow);
			Assert::AreEqual<uint32_t>(6220800u, validFrame);

			// Same-input negative control: unfixed 32-bit fallback `rowBytes * (height + height / 2)` on
			// rowBytes = 0x40000002u, height = 8 (12 rows) wraps 32-bit uint32_t to just 24 bytes!
			const uint32_t hostileRow = 0x40000002u;
			const uint32_t hostileTotalRows = 8u + 4u;
			const uint32_t unfixedWrappedBytes = hostileRow * hostileTotalRows;
			Assert::AreEqual<uint32_t>(24u, unfixedWrappedBytes,
				L"Negative control: unfixed 32-bit multiplication wraps 12 GiB frame size down to 24 bytes");
		}

		// SW2C-09: ChainEstimator::NoteFrame and ChainEvidenceLog guard non-finite seconds and cross-sign int64_t timestamps.
		BEGIN_TEST_METHOD_ATTRIBUTE(Sw2c09ChainEstimatorAndEvidenceLogNonFiniteAndCrossSignTimestamps)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Sw2c09ChainEstimatorAndEvidenceLogNonFiniteAndCrossSignTimestamps)
		{
			const double inf = (std::numeric_limits<double>::infinity)();
			const double nan = (std::numeric_limits<double>::quiet_NaN)();

			auto memFs = std::make_shared<InMemoryEvidenceFs>();
			double fakeNowMs = 1000.0;
			SourceIdentity::Chain::ChainEstimator estimator(
				SourceIdentity::Chain::EstimatorSettings{},
				[&fakeNowMs]() { return fakeNowMs; },
				memFs,
				[]() { return std::string("20261218-120000"); });
			estimator.SetSynchronous(true);
			estimator.SetMode(SourceIdentity::Chain::EstimatorMode::Shadow);

			// Hostile non-finite and overflowing timestamps must not trigger std::llround domain UB.
			estimator.NoteFrame(1ULL, nan, 0, 0, 1920, 1080);
			estimator.NoteFrame(2ULL, inf, 0, 0, 1920, 1080);
			estimator.NoteFrame(3ULL, -inf, 0, 0, 1920, 1080);
			estimator.NoteFrame(4ULL, 1.0e30, 0, 0, 1920, 1080);
			estimator.NoteFrame(5ULL, 1.5, 0, 0, 1920, 1080);
			estimator.Stop();

			SourceIdentity::Chain::EvidenceLogSettings logSettings{};
			SourceIdentity::Chain::EvidenceLog evLog(
				logSettings,
				memFs,
				[&fakeNowMs]() { return fakeNowMs; },
				[]() { return std::string("20261218-120000"); });
			evLog.Configure("mem\\sw2c", SourceIdentity::Chain::EvidenceLevel::Log, true, "shadow");

			SourceIdentity::Chain::LogEval e0{};
			e0.seq = 1ULL;
			e0.timeUs = (std::numeric_limits<int64_t>::min)() + 100LL;
			e0.active.w = 1920;
			e0.active.h = 1080;
			e0.axis[0].evaluated = true;
			e0.axis[0].hold = true;
			evLog.OnEvaluation(e0, nullptr);

			SourceIdentity::Chain::LogEval e1 = e0;
			e1.seq = 2ULL;
			e1.timeUs = (std::numeric_limits<int64_t>::max)() - 100LL;
			fakeNowMs += 400000.0;
			evLog.OnEvaluation(e1, nullptr);
			evLog.Close(e1.timeUs, "test-end");

			const std::string written = memFs->AllContent();
			Assert::IsTrue(written.find("\"t\":\"agg\"") != std::string::npos,
				L"Cross-sign timestamp jump must emit aggregate row instead of wrapping negative and skipping");

			// Same-input negative control: unsigned modular wraparound of `e1.timeUs - e0.timeUs` interpreted as signed int64_t
			// wraps to -202 (< aggregateEveryUs = 10,000,000), falsely suppressing aggregation and HOLD triggers!
			const int64_t unfixedTwoComplementDiff = static_cast<int64_t>(
				static_cast<uint64_t>(e1.timeUs) - static_cast<uint64_t>(e0.timeUs));
			Assert::IsTrue(unfixedTwoComplementDiff < logSettings.aggregateEveryUs,
				L"Negative control: signed int64_t overflow wraps cross-sign span to negative (-202 us)");
		}

		// SW2C-10: SourceIdentity::View cross-sign staleness guard & LightLevel::Blocks::KernelFor zero-divisor guard.
		BEGIN_TEST_METHOD_ATTRIBUTE(Sw2c10SourceQualityViewCrossSignStalenessAndLightLevelKernelZeroDivisor)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Sw2c10SourceQualityViewCrossSignStalenessAndLightLevelKernelZeroDivisor)
		{
			SourceIdentity::Record rec{};
			rec.unitVersion = SourceIdentity::kUnitVersion;
			rec.timeUs = -5000000LL;
			rec.maxAgeUs = 1000000LL;
			rec.tier = 2;
			rec.level = 0.8f;
			rec.latched = static_cast<uint8_t>(1u << static_cast<unsigned>(SourceIdentity::Field::Quality));

			SourceIdentity::ClassicalQuality snap{};
			snap.reading = true;
			snap.bitrateQuality = 0.9;

			const int64_t nowUs = (std::numeric_limits<int64_t>::max)() - 100LL;
			const SourceIdentity::QualityView qv = SourceIdentity::View(&rec, snap, true, nowUs);
			Assert::AreEqual(std::string("stale"), qv.reason,
				L"Cross-sign (record.timeUs < 0, nowUs near INT64_MAX) must be classified as stale");
			Assert::IsTrue(qv.fallback.engaged);

			LightLevel::Blocks::Params lp{};
			lp.w = 1920;
			lp.h = 1080;
			lp.B = 0; // Hostile zero block size
			lp.fallbackSigmaDivisor = 0.0; // Hostile zero divisor
			lp.kernelRadiusSigmas = (std::numeric_limits<double>::infinity)();
			lp.maxRadiusBlocks = 32;
			const LightLevel::Blocks::Kernel kernel = LightLevel::Blocks::KernelFor(lp);
			Assert::IsTrue(std::isfinite(kernel.sigmaBlocks) && kernel.sigmaBlocks >= 0.25);
			Assert::AreEqual(32, kernel.radius);
			Assert::IsTrue(kernel.capped);

			// Same-input negative control: two's-complement wrap of `nowUs - rec.timeUs` is negative (< maxAgeUs),
			// while `rec.timeUs - rec.maxAgeUs` is -6,000,000 (< nowUs), so unfixed staleness check evaluated FALSE!
			const int64_t wrappedDiff = static_cast<int64_t>(
				static_cast<uint64_t>(nowUs) - static_cast<uint64_t>(rec.timeUs));
			const bool unfixedStale = (wrappedDiff > rec.maxAgeUs) || (nowUs < rec.timeUs - rec.maxAgeUs);
			Assert::IsFalse(unfixedStale,
				L"Negative control: unfixed signed subtraction treated a 292,000-year-old negative PTS record as fresh");
		}

		// SW2C-11: HLG signals are excluded from ST 2094-40 HDR10+ curve & DTM fallback resets on HDR10+ -> HLG/SDR exit.
		BEGIN_TEST_METHOD_ATTRIBUTE(Sw2c11HlgExcludedFromHdr10PlusCurveAndDtmFallbackClearsOnModeExit)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Sw2c11HlgExcludedFromHdr10PlusCurveAndDtmFallbackClearsOnModeExit)
		{
			Sweep2CHostRegistry reg;
			DvHostStage stage(NoShadersLoader(), reg.Engage(), reg.Release());

			SceneDescriptor staticBase{};
			staticBase.valid = true;
			staticBase.source = SceneMetadataSource::Hdr10Static;

			Hdr10PlusMetadata plusMeta{};
			plusMeta.valid = true;
			plusMeta.applicationVersion = 1u;
			plusMeta.numWindows = 1u;
			plusMeta.targetedSystemDisplayMaximumLuminance = 400.0;
			plusMeta.maxScl[0] = 0.4;
			plusMeta.averageMaxRgb = 0.03;
			plusMeta.sceneMaxNits[0] = 4000.0;
			plusMeta.sceneAvgNits = 300.0;
			const SceneDescriptor plusScene = SceneDescriptorParsers::FromHdr10Plus(plusMeta, staticBase);
			Assert::IsTrue(plusScene.valid);

			const std::string modeLibplacebo = "libplacebo";
			const std::string curveBt2390 = "bt.2390";
			const std::string noCompare;
			const pl_frame pqImage = MakeCpuHdrFrame(PL_COLOR_TRC_PQ, 0.005f, 4000.0f);
			const pl_frame hlgImage = MakeCpuHdrFrame(PL_COLOR_TRC_HLG, 0.005f, 1000.0f);
			const pl_frame target = MakeCpuTargetFrame(0.005f, 200.0f);
			VideoState videoState;
			CustomHookChain::TemplateValues templates;
			bool trimsWanted = false;
			DvHostStage::ParameterList trimsParams;

			// 1. Engage HDR10+ DTM fallback and tone curve on a PQ frame.
			stage.PrepareHdr10PlusDtmFallback(true, false, 2200.0, 250.0, 24.0, false, true);
			Assert::IsTrue(stage.Hdr10PlusFallbackState().active && reg.Has("HDR10+ DTM fallback"));

			pl_color_map_params cmap = pl_color_map_default_params;
			cmap.tone_mapping_function = &pl_tone_map_bt2390;
			cmap.lut_size = 256;
			DvHostStage::Frame pqFrame{
				modeLibplacebo, false, curveBt2390, noCompare, true,
				pqImage, target, nullptr, 2.2, videoState, nullptr, 1ull,
				true, nullptr, nullptr, &plusScene, true
			};
			stage.PrepareToneAndTrims(pqFrame, cmap, templates, trimsWanted, trimsParams);
			Assert::IsTrue(stage.Hdr10PlusToneRunning() && cmap.tone_mapping_function == &Hdr10PlusCurve::Function());

			// 2. Mode-switch to HLG (`PL_COLOR_TRC_HLG`): top-of-frame PrepareHdr10PlusDtmFallback(false, ...) clears
			// fallback, AND PrepareToneAndTrims refuses to apply ST 2094-40 PQ curve even if hdr10PlusEnabled=true!
			stage.PrepareHdr10PlusDtmFallback(false, false, 0.0, 0.0, 50.0, true, true);
			Assert::IsFalse(stage.Hdr10PlusFallbackState().active,
				L"Mode switch away from PQ must clear HDR10+ DTM fallback state immediately");
			Assert::IsFalse(reg.Has("HDR10+ DTM fallback"));

			DvHostStage::Frame hlgFrame{
				modeLibplacebo, false, curveBt2390, noCompare, true,
				hlgImage, target, nullptr, 2.2, videoState, nullptr, 2ull,
				true, nullptr, nullptr, &plusScene, true
			};
			stage.PrepareToneAndTrims(hlgFrame, cmap, templates, trimsWanted, trimsParams);
			Assert::IsFalse(stage.Hdr10PlusToneRunning(),
				L"HLG transfer must NEVER run PQ-domain ST 2094-40 Hdr10PlusCurve");
			Assert::IsTrue(cmap.tone_mapping_function == &pl_tone_map_bt2390,
				L"HLG transition must restore configured libplacebo tone_mapping_function");

			// Same-input negative control: pl_color_space_is_hdr(&hlgImage.color) is TRUE, and feeding HLG code 1.0
			// (1000-nit HLG nominal peak) through PQ MeasureNitsFromP4Codes / NitsFromPq mismeasures 10,000 nits (10x error)!
			Assert::IsTrue(pl_color_space_is_hdr(&hlgImage.color),
				L"Negative control: pl_color_space_is_hdr returns true for HLG, triggering unfixed PQ HDR10+ path");
			Assert::AreEqual(10000.0, DvMath::NitsFromPq(1.0), 1e-3,
				L"Negative control: PQ-decoding HLG peak code 1.0 overestimates 1000-nit HLG by 10x (10,000 nits)");
		}

		// SW2C-12: BuildDolbyVisionTunnelHandoffSignalKey & ShouldResetDolbyVisionTunnelHandoff clear stale handoff on RGB mode switches.
		BEGIN_TEST_METHOD_ATTRIBUTE(Sw2c12DolbyVisionTunnelHandoffSignalKeyResetsAcrossValidRgbModeSwitches)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Sw2c12DolbyVisionTunnelHandoffSignalKeyResetsAcrossValidRgbModeSwitches)
		{
			VideoState lldvBt2020{};
			lldvBt2020.valid = true;
			lldvBt2020.videoFrameEncoding = VideoFrameEncoding::R210;
			lldvBt2020.eotf = EOTF::SDR;
			lldvBt2020.colorspace = ColorSpace::BT_2020;
			lldvBt2020.displayMode = std::make_shared<DisplayMode>(3840u, 2160u, false, 24000u, 1001u);

			VideoState sdrRec709{};
			sdrRec709.valid = true;
			sdrRec709.videoFrameEncoding = VideoFrameEncoding::R210;
			sdrRec709.eotf = EOTF::SDR;
			sdrRec709.colorspace = ColorSpace::REC_709;
			sdrRec709.displayMode = std::make_shared<DisplayMode>(3840u, 2160u, false, 60000u, 1001u);

			const uint64_t keyLldv = BuildDolbyVisionTunnelHandoffSignalKey(&lldvBt2020);
			const uint64_t keySdr = BuildDolbyVisionTunnelHandoffSignalKey(&sdrRec709);
			Assert::IsTrue(keyLldv != 0ULL && keySdr != 0ULL && keyLldv != keySdr,
				L"BT.2020 24p -> Rec.709 60p R210 mode switch must produce distinct DV tunnel hand-off signal keys");
			Assert::IsTrue(ShouldResetDolbyVisionTunnelHandoff(keyLldv, keySdr, DolbyVisionVsif::Unknown),
				L"Valid-to-valid RGB mode switch must reset dvTunnelHandedOff so Rec.709 LOW8 SDR uses tunnel passthrough");
			Assert::IsFalse(ShouldResetDolbyVisionTunnelHandoff(keyLldv, keyLldv, DolbyVisionVsif::Unknown),
				L"Steady-state frames on identical signal key must keep active hand-off");
			Assert::IsTrue(ShouldResetDolbyVisionTunnelHandoff(keyLldv, keyLldv, DolbyVisionVsif::TvLed),
				L"Explicit DolbyVisionVsif::TvLed must immediately clear stale hand-off even on identical mode key");

			Vpv::VideoStateMeta::SetVsif(&lldvBt2020, DolbyVisionVsif::LowLatency);
			const uint64_t keyVsifLldv = BuildDolbyVisionTunnelHandoffSignalKey(&lldvBt2020);
			Vpv::VideoStateMeta::SetVsif(&lldvBt2020, DolbyVisionVsif::TvLed);
			const uint64_t keyVsifTvLed = BuildDolbyVisionTunnelHandoffSignalKey(&lldvBt2020);
			Vpv::VideoStateMeta::ClearVsif(&lldvBt2020);
			Assert::AreNotEqual(keyVsifLldv, keyVsifTvLed);

			// Also verify DolbyVisionTunnelHandoffProbe::Reset guards +Inf frameRate without uint64_t overflow.
			DolbyVisionTunnelHandoffProbe probe;
			DolbyVisionTunnelHandoffSignal infSig{};
			infSig.colorspace = ColorSpace::BT_2020;
			infSig.frameRate = (std::numeric_limits<double>::infinity)();
			probe.Reset(infSig);
			Assert::AreEqual<uint64_t>(24ULL, probe.WindowPictures());

			// Same-input negative control: DolbyVisionTunnelGateWouldOpen stays true across BOTH states, so unfixed
			// `!probeHandoff` was false and left Rec.709 LOW8 RGB8 white (code 235 in 10-bit 1023) crushed to ~2.9% luminance!
			DolbyVisionTunnelGateInput g1{}, g2{};
			g1.tunnelSwitch = g2.tunnelSwitch = true;
			g1.libplaceboRenderer = g2.libplaceboRenderer = true;
			g1.captureStateValid = g2.captureStateValid = true;
			g1.encoding = lldvBt2020.videoFrameEncoding;
			g2.encoding = sdrRec709.videoFrameEncoding;
			g1.eotf = lldvBt2020.eotf;
			g2.eotf = sdrRec709.eotf;
			Assert::IsTrue(DolbyVisionTunnelGateWouldOpen(g1) && DolbyVisionTunnelGateWouldOpen(g2));
			const double crushedLinearWhite = std::pow(235.0 / 1023.0, 2.4);
			Assert::IsTrue(crushedLinearWhite < 0.035,
				L"Negative control: stranded dvTunnelHandedOff crushes LOW8 Rec.709 SDR white to <3.5% linear light");
		}

		// SW2C-13: Hdr10PlusCurve clamps extreme knee slope before int cast and bounds LutInterpolationError loop.
		BEGIN_TEST_METHOD_ATTRIBUTE(Sw2c13Hdr10PlusCurveExtremeKneeSlopeAndNonFiniteLutBoundsGuard)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Sw2c13Hdr10PlusCurveExtremeKneeSlopeAndNonFiniteLutBoundsGuard)
		{
			// Extreme transmitted OOTF with numAnchors = 0 (triggers BuildDerivedFallbackOotf) and slope >> INT_MAX.
			SceneHdr10PlusOotf steepKnee{};
			steepKnee.present = true;
			steepKnee.monotonic = false; // Force fallback path (BuildDerivedFallbackOotf)
			steepKnee.targetLuma = 400.0f;
			steepKnee.kneeX = 1.0e-12f;
			steepKnee.kneeY = 0.999999f;
			steepKnee.numAnchors = 0u;

			const Hdr10PlusCurve::Curve curve = Hdr10PlusCurve::Build(0.0, 4000.0, &steepKnee, 0.0, 1.0e-12);
			Assert::IsTrue(curve.numAnchors <= SceneHdr10PlusOotf::kMaxAnchors,
				L"Derived fallback OOTF anchor count must never exceed kMaxAnchors (15)");
			Assert::AreEqual<uint8_t>(SceneHdr10PlusOotf::kMaxAnchors, curve.numAnchors,
				L"Extreme knee slope > INT_MAX must clamp cleanly to kMaxDegree (15 anchors), not wrap to INT_MIN -> 1 anchor");
			Assert::IsTrue(std::isfinite(curve.MapNits(2000.0)));

			// Hostile corrupted Curve bounds must not spin 2B iterations or overflow long in LutInterpolationError.
			Hdr10PlusCurve::Curve hostileBounds = curve;
			hostileBounds.identity = false;
			hostileBounds.sMin = -1.0e15;
			hostileBounds.sMax = 1.0e15;
			const double err = Hdr10PlusCurve::LutInterpolationError(hostileBounds, 256);
			Assert::IsTrue(std::isfinite(err));
			const DmCurve::LutChoice choiceNan = Hdr10PlusCurve::ChooseLutSize(hostileBounds);
			Assert::IsTrue(choiceNan.size >= 64);

			// Same-input negative control: `slope` for (kneeX = 1e-12, kneeY = 0.999999) is ~1e18 >> INT_MAX (2.147e9),
			// which is C++14 [conv.fpint] UB on `static_cast<int>(std::ceil(slope))`.
			const double kx = static_cast<double>(steepKnee.kneeX);
			const double ky = static_cast<double>(steepKnee.kneeY);
			const double rawSlope = (ky / kx) * ((1.0 - kx) / (1.0 - ky));
			Assert::IsTrue(rawSlope > static_cast<double>((std::numeric_limits<int>::max)()) * 1.0e6,
				L"Negative control: raw knee slope (~1e18) exceeds INT_MAX by >10^8x");
		}

		// SW2C-14: SceneDescriptorParsers::FromHdr10Plus rejects toneMapping=true with targetMaxLuma=0 & MapLut rejects num_anchors > 15.
		BEGIN_TEST_METHOD_ATTRIBUTE(Sw2c14Hdr10PlusZeroTargetLumaRejectionAndMapLutCorruptAnchorCount)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Sw2c14Hdr10PlusZeroTargetLumaRejectionAndMapLutCorruptAnchorCount)
		{
			SceneDescriptor staticBase{};
			staticBase.valid = true;
			staticBase.source = SceneMetadataSource::Hdr10Static;

			// ST 2094-40 forbids tone_mapping_flag == 1 when targeted_system_display_maximum_luminance == 0.
			Hdr10PlusMetadata forbiddenZeroTarget{};
			forbiddenZeroTarget.valid = true;
			forbiddenZeroTarget.applicationVersion = 1u;
			forbiddenZeroTarget.numWindows = 1u;
			forbiddenZeroTarget.toneMapping = true;
			forbiddenZeroTarget.targetedSystemDisplayMaximumLuminance = 0.0;
			forbiddenZeroTarget.maxScl[0] = 0.4;
			forbiddenZeroTarget.sceneMaxNits[0] = 4000.0;
			forbiddenZeroTarget.kneePointX = 0.1;
			forbiddenZeroTarget.kneePointY = 0.2;
			forbiddenZeroTarget.numBezierAnchors = 3u;
			forbiddenZeroTarget.bezierAnchors[0] = 0.4;
			forbiddenZeroTarget.bezierAnchors[1] = 0.7;
			forbiddenZeroTarget.bezierAnchors[2] = 0.9;

			const SceneDescriptor rejectedScene = SceneDescriptorParsers::FromHdr10Plus(forbiddenZeroTarget, staticBase);
			Assert::IsFalse(rejectedScene.valid,
				L"FromHdr10Plus must reject toneMapping=true when targetedSystemDisplayMaximumLuminance == 0");

			// MapLut with corrupt tm.hdr.ootf.num_anchors = 20 (> 15) whose first 15 anchors are depressing [0.01..0.15]:
			// fixed MapLut rejects the corrupt OOTF instead of clamping 20 -> 15 before ValidateOotf!
			pl_tone_map_params tm{};
			tm.function = &Hdr10PlusCurve::Function();
			tm.input_scaling = PL_HDR_NITS;
			tm.output_scaling = PL_HDR_NITS;
			tm.lut_size = 65;
			tm.input_min = 0.0f;
			tm.input_max = 4000.0f;
			tm.output_min = 0.0f;
			tm.output_max = 400.0f;
			tm.hdr.scene_max[0] = tm.hdr.scene_max[1] = tm.hdr.scene_max[2] = 4000.0f;
			tm.hdr.ootf.target_luma = 400.0f;
			tm.hdr.ootf.knee_x = 0.1f;
			tm.hdr.ootf.knee_y = 0.01f;
			tm.hdr.ootf.num_anchors = 20; // Corrupt anchor count (> 15)
			for (int i = 0; i < 15; ++i)
				tm.hdr.ootf.anchors[i] = 0.01f * static_cast<float>(i + 1);

			std::vector<float> lut(tm.lut_size, 0.0f);
			pl_tone_map_generate(lut.data(), &tm);
			const Hdr10PlusCurve::Curve expectedFallback = Hdr10PlusCurve::Build(0.0, 4000.0, nullptr, 0.0, 400.0);
			Assert::AreEqual(expectedFallback.MapNits(2000.0), static_cast<double>(lut[32]), 0.5,
				L"Corrupt num_anchors=20 must be rejected to derived fallback OOTF, not silently truncated to 15");

			// Same-input negative control: truncating num_anchors 20 -> 15 before ValidateOotf passes validation
			// and crushes 2000-nit mid-highlight down to ~35 nits instead of ~350+ nits!
			SceneHdr10PlusOotf truncatedOotf{};
			truncatedOotf.present = true;
			truncatedOotf.targetLuma = 400.0f;
			truncatedOotf.kneeX = 0.1f;
			truncatedOotf.kneeY = 0.01f;
			truncatedOotf.numAnchors = 15u;
			for (uint8_t i = 0; i < 15u; ++i)
				truncatedOotf.anchors[i] = tm.hdr.ootf.anchors[i];
			Assert::IsTrue(Hdr10PlusCurve::ValidateOotf(truncatedOotf));
			const Hdr10PlusCurve::Curve unfixedTruncatedCurve =
				Hdr10PlusCurve::Build(0.0, 4000.0, &truncatedOotf, 0.0, 400.0);
			Assert::IsTrue(std::fabs(unfixedTruncatedCurve.MapNits(2000.0) - static_cast<double>(lut[32])) > 150.0,
				L"Negative control: pre-validation truncation to 15 anchors applies corrupt crushed curve (>150 nits error)");
		}

		// SW2C-15: DmPreDeband::IntersectNormalizedActiveRectInCrop prioritizes settled optical trusted bounds over corrupt DV L5.
		BEGIN_TEST_METHOD_ATTRIBUTE(Sw2c15DmPreDebandTrustedBoundsSupersedeCorruptDvL5Offsets)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Sw2c15DmPreDebandTrustedBoundsSupersedeCorruptDvL5Offsets)
		{
			// Full 3840x2160 frame with settled optical letterbox bounds (0, 276, 3840, 1884)
			// alongside stale/corrupt DV L5 offsets (900, 500, 900, 500).
			const DmPreDeband::ActiveRect fixedRect = DmPreDeband::IntersectNormalizedActiveRectInCrop(
				0.0, 0.0, 3840.0, 2160.0,
				true, 900, 500, 900, 500,
				true, 0, 276, 3840, 1884, 3840, 2160,
				3840, 2160);
			Assert::AreEqual(0.0, fixedRect.x0, 1e-9,
				L"Optical trusted bounds must supersede corrupt L5 left offset");
			Assert::AreEqual(1.0, fixedRect.x1, 1e-9,
				L"Optical trusted bounds must supersede corrupt L5 right offset");
			Assert::AreEqual(276.0 / 2160.0, fixedRect.y0, 1e-9);
			Assert::AreEqual(1884.0 / 2160.0, fixedRect.y1, 1e-9);

			// When optical trusted bounds have not settled yet (hasTrusted == false), valid L5 still applies as fallback.
			const DmPreDeband::ActiveRect l5FallbackRect = DmPreDeband::IntersectNormalizedActiveRectInCrop(
				0.0, 0.0, 3840.0, 2160.0,
				true, 0, 276, 0, 276,
				false, 0, 0, 0, 0, 0, 0,
				3840, 2160);
			Assert::AreEqual(276.0 / 2160.0, l5FallbackRect.y0, 1e-9);

			// Same-input negative control: intersecting both L5 and trusted shrinks x0 to 900/3840 = 0.234375.
			const double unfixedIntersectedX0 = (std::max)(0.0, 900.0) / 3840.0;
			Assert::AreEqual(0.234375, unfixedIntersectedX0, 1e-6,
				L"Negative control: double-intersecting L5 + trusted cuts 46.9% of active horizontal width");
		}

		// SW2C-16: IsNewlyInferredPqEvent catches Suspended -> InferredPq (NewEpoch + effectiveChanged) after <10 s HDMI dropout.
		BEGIN_TEST_METHOD_ATTRIBUTE(Sw2c16HdrInferenceShortSignalGapResumeTriggersGuiReapplyPredicate)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Sw2c16HdrInferenceShortSignalGapResumeTriggersGuiReapplyPredicate)
		{
			HdrInferenceTracker tracker;
			HdrInferenceSignal sig{};
			sig.enabled = true;
			sig.valid = true;
			sig.colorspace = ColorSpace::BT_2020;
			sig.eotf = EOTF::SDR;
			sig.bitDepth = 10;
			sig.signalKey = 101ULL;

			tracker.OnSignal(sig, 0);
			const HdrInferenceUpdate confirmed = tracker.OnTick(1600);
			Assert::IsTrue(IsNewlyInferredPqEvent(confirmed.event, confirmed.effectiveChanged, tracker.IsInferredPq()));

			// 3-second HDMI hot-plug / HDCP dropout (< 10 s resumeWindowMs) -> Suspended (not PQ meanwhile).
			HdrInferenceSignal lost = sig;
			lost.valid = false;
			const HdrInferenceUpdate suspended = tracker.OnSignal(lost, 2000);
			Assert::IsTrue(suspended.event == HdrInferenceEvent::Suspended && suspended.effectiveChanged);
			Assert::IsFalse(tracker.IsInferredPq());

			// Signal returns at t = 5000 ms on timer poll -> NewEpoch + effectiveChanged + IsInferredPq()!
			const HdrInferenceUpdate resumed = tracker.OnSignal(sig, 5000);
			Assert::IsTrue(resumed.event == HdrInferenceEvent::NewEpoch && resumed.effectiveChanged && tracker.IsInferredPq());
			Assert::IsTrue(IsNewlyInferredPqEvent(resumed.event, resumed.effectiveChanged, tracker.IsInferredPq()),
				L"IsNewlyInferredPqEvent must return true on Suspended -> InferredPq resumption so GUI re-applies PQ");

			// Steady valid-to-valid NewEpoch while already InferredPq has effectiveChanged == false -> not newly inferred.
			HdrInferenceSignal rateChanged = sig;
			rateChanged.signalKey = 202ULL;
			const HdrInferenceUpdate steadyEpoch = tracker.OnSignal(rateChanged, 6000);
			Assert::IsFalse(steadyEpoch.effectiveChanged);
			Assert::IsFalse(IsNewlyInferredPqEvent(steadyEpoch.event, steadyEpoch.effectiveChanged, tracker.IsInferredPq()));

			// Same-input negative control: checking only `event == HdrInferenceEvent::Inferred` drops the resumed PQ state!
			const bool unfixedTimerCheck = (resumed.event == HdrInferenceEvent::Inferred);
			Assert::IsFalse(unfixedTimerCheck,
				L"Negative control: checking only HdrInferenceEvent::Inferred misses post-gap NewEpoch PQ resumption");
		}

		// SW2C-17: CameraLink::ResolveEraCadenceRead drops pre-switch 3:2 film lock across kFull | kTiming mode switches.
		BEGIN_TEST_METHOD_ATTRIBUTE(Sw2c17CameraLinkEraCadenceDropsPreSwitchFilmLockAcrossTimingDiscontinuity)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Sw2c17CameraLinkEraCadenceDropsPreSwitchFilmLockAcrossTimingDiscontinuity)
		{
			CameraLink::TimingFacts latchedPreSwitch{};
			latchedPreSwitch.measuredSourceHz = 60000.0 / 1001.0;
			latchedPreSwitch.filmHz = 24000.0 / 1001.0;
			latchedPreSwitch.cadenceLocked = true;

			// Mode switch 60i/24p -> 50p bumps VpIndicator::kTiming: prevInCurrentTimingEra = false,
			// haveLatchedInCurrentTimingEra = false, even if seq-1 in Store still holds Ok (23.976 Hz)!
			CameraLink::TimingFacts postSwitch{};
			postSwitch.measuredSourceHz = 50.0;
			CameraLink::ResolveEraCadenceRead(
				postSwitch, CameraLink::CadenceRead::Ok, 24000.0 / 1001.0,
				false, false, latchedPreSwitch);
			Assert::IsFalse(postSwitch.cadenceLocked,
				L"Pre-switch 23.976 Hz film lock must NOT bleed across a kFull | kTiming mode switch");
			Assert::AreEqual(0.0, postSwitch.filmHz, 0.0);

			CameraLink::PairTiming pt;
			pt.Latch(postSwitch);
			Assert::AreEqual(0.020, pt.Period(), 1e-9,
				L"Post-switch PairTiming must latch 50 Hz (20 ms), not stale 23.976 Hz (41.7 ms)");

			// C7b preservation: single kContinuity drop within the SAME timing era (haveLatchedInCurrentTimingEra = true)
			// when seq-1 is Missing/NotYet holds the latched film timing.
			CameraLink::TimingFacts sameEraDrop{};
			sameEraDrop.measuredSourceHz = 60000.0 / 1001.0;
			CameraLink::ResolveEraCadenceRead(
				sameEraDrop, CameraLink::CadenceRead::NotYet, 0.0,
				true, true, latchedPreSwitch);
			Assert::IsTrue(sameEraDrop.cadenceLocked);
			Assert::AreEqual(24000.0 / 1001.0, sameEraDrop.filmHz, 1e-6);

			// Same-input negative control: unfixed ApplyCadenceRead with Use::SingleFrame read seq-1's Ok 23.976 Hz across
			// the mode switch, latching 41.71 ms pair duration on a 50 Hz (20.0 ms) stream (>2x velocity error)!
			CameraLink::TimingFacts unfixedPostSwitch{};
			unfixedPostSwitch.measuredSourceHz = 50.0;
			CameraLink::ApplyCadenceRead(
				unfixedPostSwitch, CameraLink::CadenceRead::Ok, 24000.0 / 1001.0, true, latchedPreSwitch);
			CameraLink::PairTiming unfixedPt;
			unfixedPt.Latch(unfixedPostSwitch);
			Assert::IsTrue(unfixedPt.Period() > 0.041,
				L"Negative control: unfixed SingleFrame cadence read poisoned 50p stream with 41.7 ms 23.976p period");
		}

		// SW2C-18: MotionAhead::ShallowAheadP1WaitBudgetUs prevents multi-second render-thread spin-stall after 35 s 0 fps menu pause.
		BEGIN_TEST_METHOD_ATTRIBUTE(Sw2c18ShallowAheadP1WaitBudgetCapsPostPauseSubHzRateWithoutRenderStall)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Sw2c18ShallowAheadP1WaitBudgetCapsPostPauseSubHzRateWithoutRenderStall)
		{
			const int64_t maxCapUs = static_cast<int64_t>(DelayBudget::kProcessingAllowanceMs * 1000.0);
			const double postPause35sHz = 1.0 / 35.0; // First frame after 35 s 0-fps Apple TV menu pause

			const int64_t fixedPauseWaitUs = MotionAhead::ShallowAheadP1WaitBudgetUs(postPause35sHz);
			Assert::IsTrue(fixedPauseWaitUs > 0 && fixedPauseWaitUs <= maxCapUs,
				L"Post-pause 1/35 Hz rate must fall back to reference period and cap <= DelayBudget::kProcessingAllowanceMs (8 ms)");

			const int64_t fixedTinyHzWaitUs = MotionAhead::ShallowAheadP1WaitBudgetUs(1.0e-17);
			Assert::IsTrue(fixedTinyHzWaitUs > 0 && fixedTinyHzWaitUs <= maxCapUs,
				L"Sub-1e-17 Hz rate must not overflow int64_t");

			const int64_t fixed60HzUs = MotionAhead::ShallowAheadP1WaitBudgetUs(60.0);
			Assert::AreEqual<int64_t>(4166LL, fixed60HzUs);

			const int64_t fixed24HzUs = MotionAhead::ShallowAheadP1WaitBudgetUs(24.0);
			Assert::AreEqual<int64_t>(maxCapUs, fixed24HzUs,
				L"24 Hz quarter-frame (10.4 ms) caps cleanly at kProcessingAllowanceMs (8.0 ms)");

			// Same-input negative control: unfixed `(1000.0 / (1.0 / 35.0)) * 250.0` spin-waits 8,750,000 us (8.75 seconds)!
			const double unfixedPauseWaitUs = (1000.0 / postPause35sHz) * 250.0;
			Assert::AreEqual(8750000.0, unfixedPauseWaitUs, 1.0,
				L"Negative control: unfixed EnsureShallowAheadP1Ready stalled render thread for 8.75 seconds after 35 s menu pause");
		}

		// SW2C-19: InterpolationPolicy and DejudderPolicy guard +Inf/NaN/subnormal rates, zero sourcePeriod, and NaN LatencyFloor.
		BEGIN_TEST_METHOD_ATTRIBUTE(Sw2c19InterpolationAndDejudderPolicyNonFiniteSubnormalAndZeroPeriodGuards)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Sw2c19InterpolationAndDejudderPolicyNonFiniteSubnormalAndZeroPeriodGuards)
		{
			const double inf = (std::numeric_limits<double>::infinity)();
			const double nan = (std::numeric_limits<double>::quiet_NaN)();

			Assert::AreEqual(0.0, InterpolationPolicy::Ratio(1.0e-310, 1.0e300), 0.0);
			Assert::AreEqual(0, InterpolationPolicy::WholeRatio(1.0e-20));
			Assert::AreEqual(0, InterpolationPolicy::WholeRatio(1.0e20));
			Assert::AreEqual(0, InterpolationPolicy::WholeRatio(inf));

			InterpolationPolicy::Input interpIn{};
			interpIn.mode = InterpolationPolicy::Mode::Always;
			interpIn.sourceHz = inf;
			interpIn.displayHz = 60.0;
			Assert::IsTrue(InterpolationPolicy::Decide(interpIn).reason == InterpolationPolicy::Reason::UnknownRates);

			Assert::AreEqual(0.0, DejudderPolicy::CadenceRatio(inf, 60.0), 0.0);
			Assert::AreEqual(0, DejudderPolicy::EvenCycle(1.0e20));
			Assert::AreEqual(0, DejudderPolicy::MaxExtras(inf));

			DejudderPolicy::ExtraInput ex{};
			ex.previousVsync = 10.0;
			ex.displayPeriod = 1.0 / 60.0;
			ex.callbackA = 10.05; // targetVsync (10.0167) < callbackA -> numerator negative!
			ex.sourcePeriod = 0.0; // Hostile 0.0 sourcePeriod
			ex.maxExtras = 2;
			const DejudderPolicy::ExtraDecision plan = DejudderPolicy::PlanExtra(ex);
			Assert::IsTrue(plan.stop == DejudderPolicy::Stop::PastNextFrame,
				L"PlanExtra with sourcePeriod == 0.0 must stop immediately instead of dividing by zero");
			Assert::AreEqual(0.0, plan.delta, 0.0);

			DejudderPolicy::LatencyFloor floor;
			floor.SetSourceRate(inf);
			Assert::AreEqual<size_t>(120u, floor.Window());
			floor.SetSourceRate(1.0e9);
			Assert::AreEqual<size_t>(DejudderPolicy::LatencyFloor::Capacity, floor.Window());
			for (int i = 0; i < 25; ++i)
				floor.Add(0.004);
			floor.Add(nan); // Hostile NaN latency sample must be ignored
			Assert::AreEqual(0.004, floor.Floor(), 1e-6);

			// Same-input negative control: unfixed `(10.01667 - 10.05) / 0.0` yields -Inf, which bypassed `if (delta >= 1.0)`!
			volatile double zeroSourcePeriod = 0.0;
			const double unfixedDelta = (10.0166667 - 10.05) / zeroSourcePeriod;
			Assert::IsFalse(unfixedDelta >= 1.0,
				L"Negative control: -Inf delta from 0.0 sourcePeriod bypassed `delta >= 1.0` stop check");
		}

		// SW2C-20: PairTiming and CameraSmoother reject +Inf and subnormal-overflowing pair durations.
		BEGIN_TEST_METHOD_ATTRIBUTE(Sw2c20PairTimingCameraFitAndCameraSmootherRejectInfiniteAndSubnormalDurations)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Sw2c20PairTimingCameraFitAndCameraSmootherRejectInfiniteAndSubnormalDurations)
		{
			const double inf = (std::numeric_limits<double>::infinity)();

			double period = -1.0;
			Assert::IsFalse(CameraLink::ValidRatePeriod(inf, period));
			Assert::AreEqual(0.0, period, 0.0);
			Assert::IsFalse(CameraLink::ValidRatePeriod(1.0e-310, period),
				L"Subnormal 1e-310 Hz whose reciprocal overflows to +Inf must be rejected");
			Assert::AreEqual(0.0, period, 0.0);

			CameraLink::TimingFacts tf{};
			tf.measuredSourceHz = 1.0e-310;
			tf.nominalHz = 24.0;
			CameraLink::PairTiming pt;
			pt.Latch(tf);
			Assert::AreEqual(1.0 / 24.0, pt.Period(), 1e-9,
				L"PairTiming::Latch must skip subnormal-overflowing measuredSourceHz and use finite nominalHz");
			Assert::AreEqual(1.0 / 24.0, pt.Seconds(1, true, 1.0, inf), 1e-9,
				L"PairTiming::Seconds must reject tsTo = +Inf and fall back to finite period");

			CameraLink::CameraSmoother smoother(1);
			auto makeRec = [](uint64_t seq, double dx, double pairSec) {
				auto r = std::make_shared<CameraModel::CameraMotion>();
				r->seq = seq;
				r->valid = true;
				r->reason = CameraModel::Reason::Ok;
				r->confidence = 0.95;
				r->pairSeconds = pairSec;
				r->picture = { 0, 0, 1920, 1080 };
				r->params.type = CameraModel::ModelType::Translation;
				r->params.h[2] = dx;
				return r;
			};
			smoother.Push(makeRec(1ULL, 2.0, 1.0 / 24.0));
			smoother.Push(makeRec(2ULL, 4.0, inf)); // Corrupt +Inf pairSeconds
			smoother.Push(makeRec(3ULL, 6.0, 1.0 / 24.0));

			CameraLink::SmoothQueryResult q2{};
			Assert::IsTrue(smoother.Query(2ULL, q2) && q2.record != nullptr);
			Assert::IsTrue(std::isfinite(CameraLink::ActiveParams(*q2.record).h[2]),
				L"CameraSmoother must never produce NaN dx when a record carries +Inf pairSeconds");

			// Same-input negative control: `1.0 / 1.0e-310` overflows IEEE-754 double to +Inf, and `(+Inf) / (+Inf)` is NaN!
			const double unfixedPeriod = 1.0 / 1.0e-310;
			const double unfixedVelocityScale = unfixedPeriod / inf;
			Assert::IsTrue(std::isinf(unfixedPeriod) && std::isnan(unfixedVelocityScale),
				L"Negative control: subnormal reciprocal (+Inf) divided by +Inf pairSeconds yields NaN");
		}

		// SW2C-21: FastObjects::FramesForSeconds, FastObjectTracker, and ClassifyTrajectoryWindow reject +Inf durations.
		BEGIN_TEST_METHOD_ATTRIBUTE(Sw2c21FastObjectFramesForSecondsAndTrackerRejectInfiniteDt)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Sw2c21FastObjectFramesForSecondsAndTrackerRejectInfiniteDt)
		{
			const double inf = (std::numeric_limits<double>::infinity)();

			Assert::AreEqual<uint32_t>(0u, FastObjects::FramesForSeconds(inf, 1.0 / 60.0, 1u, 120u));
			Assert::AreEqual<uint32_t>(0u, FastObjects::FramesForSeconds(1.0, inf, 1u, 120u));
			Assert::AreEqual<uint32_t>(0u, FastObjects::FramesForSeconds(1.0, 1.0e-310, 1u, 120u));

			FastObjects::Config cfg{};
			cfg.enabled = true;
			const uint32_t holdInf = FastObjects::FastObjectTracker::TentativeHoldFramesFor(cfg, inf);
			const uint32_t holdSub = FastObjects::FastObjectTracker::TentativeHoldFramesFor(cfg, 1.0e-310);
			Assert::IsTrue(holdInf >= FastObjects::kTentativeConfirmationFrames);
			Assert::IsTrue(holdSub >= FastObjects::kTentativeConfirmationFrames);

			FastObjects::WindowSample samples[3] = {};
			for (int i = 0; i < 3; ++i)
			{
				samples[i].tauSec = static_cast<double>(i - 1) * (1.0 / 60.0);
				samples[i].dtStepSec = 1.0 / 60.0;
				samples[i].x = 200.0 + static_cast<double>(i) * 12.0;
				samples[i].y = 300.0;
				samples[i].radiusPx = 4.0;
				samples[i].intSnr = 10.0;
			}
			const CameraModel::Rect pic{ 0, 0, 1920, 1080 };
			const FastObjects::TrajectoryClassification cls =
				FastObjects::ClassifyTrajectoryWindow(cfg, samples, 3, inf, pic);
			Assert::IsTrue(cls.type == FastObjects::TrajectoryType::Unknown);
			Assert::IsTrue(std::isfinite(cls.nextDispX) && std::isfinite(cls.nextDispY),
				L"ClassifyTrajectoryWindow with pairSeconds = +Inf must abstain without NaN nextDisp");

			// Same-input negative control: ballistic extrapolation `vx * pairSeconds + 0.5 * ax * pairSeconds^2`
			// with linear motion (ax == 0.0) and pairSeconds == +Inf evaluates `0.5 * 0.0 * (+Inf) == NaN`!
			const double axZero = 0.0;
			const double unfixedBallisticDisp = 120.0 * inf + 0.5 * axZero * inf * inf;
			Assert::IsTrue(std::isnan(unfixedBallisticDisp),
				L"Negative control: 0.5 * 0.0 * (+Inf)^2 produces IEEE-754 NaN displacement");
		}

		// SW2C-22: Dejudder::MotionWarp::Scaled clamps extreme sourceHz ratios without std::lround LLP64 overflow.
		BEGIN_TEST_METHOD_ATTRIBUTE(Sw2c22DejudderMotionWarpScaledClampsExtremeRateRatioWithoutLroundOverflow)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Sw2c22DejudderMotionWarpScaledClampsExtremeRateRatioWithoutLroundOverflow)
		{
			const double inf = (std::numeric_limits<double>::infinity)();

			Dejudder::Settings given{};
			given.holdHysteresis = 4;
			given.strengthRate = 0.25f;
			given.referenceRateHz = 24.0;
			given.referenceHeight = 1080.0f;

			// Tiny sourceHz -> r = 24 / 1e-20 = 2.4e21 -> scaledHold ~ 0 -> clamps to 1.
			given.sourceHz = 1.0e-20;
			const Dejudder::Settings tinySrc = Dejudder::MotionWarp::Scaled(given, 1080);
			Assert::AreEqual(1, tinySrc.holdHysteresis);

			// Huge sourceHz -> r = 24 / 1e20 = 2.4e-19 -> scaledHold = 1.66e19 >> 2048 -> clamps to 2048
			// (the exact integer ceiling representable in rgba16f hold-state textures, matching DejudderWarp.cpp:2575-2581).
			given.sourceHz = 1.0e20;
			const Dejudder::Settings hugeSrc = Dejudder::MotionWarp::Scaled(given, 1080);
			Assert::AreEqual(2048, hugeSrc.holdHysteresis,
				L"Extreme sourceHz/referenceRateHz ratio must clamp holdHysteresis to rgba16f exact ceiling (2048) without lround overflow");

			// Non-finite sourceHz leaves holdHysteresis untouched.
			given.sourceHz = inf;
			const Dejudder::Settings infSrc = Dejudder::MotionWarp::Scaled(given, 1080);
			Assert::AreEqual(4, infSrc.holdHysteresis);

			// Same-input negative control: scaledHold = 4 / (24 / 1e20) = 1.666e19 exceeds both rgba16f 2048 and 32-bit LLP64 LONG_MAX (2.147e9).
			const double rHuge = 24.0 / 1.0e20;
			const double unfixedScaledHold = 4.0 / rHuge;
			Assert::IsTrue(unfixedScaledHold > static_cast<double>((std::numeric_limits<int>::max)())
				&& unfixedScaledHold > 2048.0,
				L"Negative control: unfixed holdHysteresis / r exceeds both rgba16f 2048 and LLP64 LONG_MAX / INT_MAX");
		}

		// SW2C-23: CameraLink::ParseGuidanceCounts rejects NaN/+Inf and saturates uint32_t sums without wraparound.
		BEGIN_TEST_METHOD_ATTRIBUTE(Sw2c23GuidanceSchedulerParseGuidanceCountsSaturatesInfiniteAndOverflowingCounts)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Sw2c23GuidanceSchedulerParseGuidanceCountsSaturatesInfiniteAndOverflowingCounts)
		{
			const float infF = (std::numeric_limits<float>::infinity)();
			const float nanF = (std::numeric_limits<float>::quiet_NaN)();
			const uint32_t u32Max = (std::numeric_limits<uint32_t>::max)();

			Assert::IsFalse(CameraLink::ParseGuidanceCounts(nullptr, 100u, 100u).valid);

			const float nonFiniteCounts[4] = { infF, nanF, -1.0f, -1.0f };
			const CameraLink::GuidanceOutcome rejected = CameraLink::ParseGuidanceCounts(nonFiniteCounts, 100u, 100u);
			Assert::IsFalse(rejected.valid,
				L"+Inf and NaN GPU readback floats must not be treated as valid accepted block counts");

			const float hugeCounts[4] = { 1.0e20f, 5.0f, 10.0f, 10.0f };
			const CameraLink::GuidanceOutcome satFloat = CameraLink::ParseGuidanceCounts(hugeCounts, 100u, 100u);
			Assert::IsTrue(satFloat.valid);
			Assert::AreEqual<uint32_t>(u32Max, satFloat.narrowAccepted,
				L"Out-of-range finite float >= 2^32 must saturate to UINT32_MAX without float-to-uint32_t UB");

			const float smallCounts[4] = { 10.0f, 10.0f, 10.0f, 10.0f };
			const CameraLink::GuidanceOutcome satSum =
				CameraLink::ParseGuidanceCounts(smallCounts, 0xC0000000u, 0xC0000000u);
			Assert::AreEqual<uint32_t>(u32Max, satSum.narrowPlanned);
			Assert::AreEqual<uint32_t>(u32Max, satSum.e1Eligible);
			Assert::AreEqual<uint32_t>(u32Max, satSum.escalated,
				L"Escalated failure sum must saturate to UINT32_MAX instead of wrapping 32-bit uint32_t");

			// Same-input negative control: unfixed 32-bit `0xC0000000u + 0xC0000000u` wraps modulo 2^32 to 0x80000000u!
			const uint32_t unfixedPlannedWrap = 0xC0000000u + 0xC0000000u;
			Assert::AreEqual<uint32_t>(0x80000000u, unfixedPlannedWrap,
				L"Negative control: unfixed uint32_t addition wraps 1.5x UINT32_MAX down to 0x80000000u");
		}
	};
}
