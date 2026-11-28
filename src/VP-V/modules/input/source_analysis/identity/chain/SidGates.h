// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Source-identity MEASUREMENT GATES (SID fix 2026-11-28, audit H2 / H3 / M7; owner OD 11-12 18:09: "sid-rules stay in the build
// DEFAULT OFF until E1c passes or the loop session proves them"; OD 11-28: the Gemini SID work is owner-authorised, merge or enable
// needs the E1c gate and the owner's go).
//
// A gate is a compile-time constant. It opens ONLY by a reviewed code change that cites the passing evidence (and the owner's go):
// no Config key, setting or setter can open it. While a gate is closed:
//   * runtime setters (ChainEstimator::Set*, SourceResolutionMonitor::SetChain*: the only paths product code can reach) refuse to switch
//     the feature on, count the refusal and show it on the status line ("held off by measurement gate: ...");
//   * settings passed at CONSTRUCTION are the offline-evaluation path (the replay harness, unit tests): they are honoured so the
//     feature can be measured, and the status line says "EVALUATION ONLY" for them. The product constructs its estimator with defaults
//     (SourceResolutionMonitor), so no product path reaches them;
//   * the three statistics that have no calibrated native null at all (step-mark classical-pair confirmation, the TPDF dither-floor
//     starvation, the HDR perceptual floor) are refused everywhere, including construction: they are computed and counted, never applied.
#include <cstdint>
#include <string>

namespace SourceIdentity
{
	namespace Chain
	{
		namespace Gates
		{
			// H2: ChainJointLatch (doc 100:280 "P2 Joint latch starts only after ... E1c passes"). E1c FAILED criteria (1) and (4)
			// (D:\testclips\sourceid\eval\e1c\results.md, 2026-11-11). Opens after an E1c re-run against this C++ passes.
			constexpr bool kJointLatchE1cPassed = false;
			// H2: ChainStepMark's ConfirmedByClassicalPair: the C++ form of E1c's quality-proxy confirmation, which fired 47 false
			// confirmations on 8-bit natives and 4 on static upscales (2 released a correct latch): E1c criterion (4).
			constexpr bool kStepMarkClassicalPairE1cPassed = false;
			// H3: SOTA #1-#5 (HdrNoiseFloor, NeuralSrWitness, InterlacedForensics, StaticPatchRankProbe, EwaJincProbe): not in doc 100 /
			// doc 91 E / doc 115; frozen, measured on the corpus replay (fix log), keep / prune is an owner decision.
			constexpr bool kSotaOwnerKept = false;
			// M7 (guardrail 1, OD 11-08 23:25): a statistic that moves readings towards "upscaled" needs its OWN calibrated native null
			// before it may affect a latch. None exists for these two:
			constexpr bool kDitherFloorNullCalibrated = false;          // Tracker::Settings::ditherFloorDetailAbove
			constexpr bool kHdrPerceptualFloorNullCalibrated = false;   // TileInput::hdrPerceptualNoiseFloor

			// Review M3: gated features given at CONSTRUCTION are honoured only in an evaluation build (the test / replay project
			// defines VP_SID_EVALUATION_BUILD; the renderer, Lib and GUI projects do not). In a production build they are refused like
			// a runtime request, so no seam compiled into the product can open a gate.
#if defined(VP_SID_EVALUATION_BUILD)
			constexpr bool kEvaluationBuild = true;
#else
			constexpr bool kEvaluationBuild = false;
#endif

			enum GateBit : uint32_t
			{
				kGateJointLatch = 1u << 0,
				kGateStepMarkClassicalPair = 1u << 1,
				kGateHdrNoise = 1u << 2,
				kGateNeuralSr = 1u << 3,
				kGateInterlaced = 1u << 4,
				kGateStaticPatchRank = 1u << 5,
				kGateEwaJinc = 1u << 6
			};

			inline bool Open(uint32_t bit)
			{
				switch (bit)
				{
				case kGateJointLatch: return kJointLatchE1cPassed;
				case kGateStepMarkClassicalPair: return kStepMarkClassicalPairE1cPassed;
				case kGateHdrNoise:
				case kGateNeuralSr:
				case kGateInterlaced:
				case kGateStaticPatchRank:
				case kGateEwaJinc: return kSotaOwnerKept;
				default: return false;
				}
			}

			inline std::string Names(uint32_t mask)
			{
				static const char* const kNames[7] = { "joint latch (E1c)", "step-mark classical confirm (E1c)", "SOTA #1 HDR noise floor",
					"SOTA #2 neural SR", "SOTA #3 interlaced", "SOTA #4 static rank", "SOTA #5 EWA-Jinc" };
				std::string s;
				for (int i = 0; i < 7; ++i)
					if (mask & (1u << i))
					{
						if (!s.empty())
							s += ", ";
						s += kNames[i];
					}
				return s;
			}
		}
	}
}
