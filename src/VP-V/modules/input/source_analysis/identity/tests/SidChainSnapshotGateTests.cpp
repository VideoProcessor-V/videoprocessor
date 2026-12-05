// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// SW-FACESID FS-9 (audit-face-sid row 9, gate leak): with the chain estimator enabled, the source-resolution monitor's worker
// captured the trackers' reference details (CaptureTrackerReferenceDetails walks every scaling geometry) and built the classical
// fresh snapshot for the chain (BuildClassicalFreshForChain -> ChainEstimator::SetClassicalFresh) on EVERY analysed frame, even
// though the snapshot's only consumers - the joint latch and the step mark - were both off. The fix guards the capture/build
// with "joint latch enabled || step mark enabled" (atomic reads) and counts each build in
// Monitor::ChainSnapshotsBuilt() (contract, swc-facesid-spec.md item 4).
//
// Each test drives the production worker path (Monitor::AnalyseTilesForTest, synchronous) with the chain on in Shadow mode.
// Fails on base because: base has no ChainSnapshotsBuilt() (compile), and base builds the snapshot on every analysed frame with
// both consumers off (the "stays 0" assertion). The "either on -> increments" tests are the production negative control: a
// counter that is never incremented, or a guard that never opens, fails them.
#include "pch.h"
#include "CppUnitTest.h"

#include "ChainEstimatorFixtures.h"

#include <VP-V/modules/input/source_analysis/SourceResolutionMonitor.h>
#include <VP-V/modules/input/source_analysis/identity/chain/ChainEstimator.h>
#include <VP-V/modules/input/source_analysis/identity/chain/ChainJointLatch.h>
#include <VP-V/modules/input/source_analysis/identity/chain/ChainStepMark.h>

#include <cmath>
#include <cstdint>
#include <memory>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
	namespace SidChainSnapshotGate
	{
		namespace C = SourceIdentity::Chain;
		typedef SourceResolutionMonitor::Monitor Mon;

		// Source-time spacing of the analysed frames (the ChainRevertBoundTests cadence).
		constexpr double kFrameDt = 0.5;

		// K, the frames fed per phase. Base builds one snapshot per analysed frame, so any K >= 1 shows the leak; K spans three of the
		// estimator's acquiring intervals (ChainGovernor default 1.0 s) so that a build tied to the estimator's evaluation cadence,
		// rather than to every frame, would also be seen at least once per phase: K = ceil(3 * interval / dt) + 1.
		inline int FramesPerPhase()
		{
			const double interval = C::EstimatorSettings().governor.acquiringIntervalSec;
			return static_cast<int>(std::ceil(3.0 * interval / kFrameDt)) + 1;
		}

		// One analysed 4K frame of eight 128 px tiles with seeded mid-grey texture (informative), as ChainRevertBoundTests::MonitorFrame.
		inline void Frame(Mon& m, double seconds, uint64_t seq)
		{
			const int T = 128;
			const int tiles = 8;
			std::vector<float> data(static_cast<size_t>(T) * T * tiles);
			uint32_t x = 12345u + static_cast<uint32_t>(seq);
			for (size_t i = 0; i < data.size(); ++i)
			{
				x = x * 1664525u + 1013904223u;
				data[i] = static_cast<float>(0.3 + 0.4 * (static_cast<double>(x >> 8) / 16777216.0));
			}
			const std::vector<float> none;
			m.AnalyseTilesForTest(data, tiles, seconds, 3840, 2160, none, none, tiles, T, 64.0 / 1023.0, seq);
		}

		// Feeds `count` frames from (seq, t) on, advancing both, with the estimator's clock following the source clock.
		inline void Feed(Mon& m, Tests::ChainFx::ManualClock& clk, int count, uint64_t& seq, double& t)
		{
			for (int i = 0; i < count; ++i)
			{
				clk.Set(t * 1000.0);
				Frame(m, t, seq);
				++seq;
				t += kFrameDt;
			}
		}

		// A monitor with the chain enabled in Shadow (the estimator runs, the trackers decide as in Off), using an estimator built
		// from `es` with a manual clock (synchronous: no evaluation thread).
		inline void Start(Mon& m, Tests::ChainFx::ManualClock& clk, const C::EstimatorSettings& es)
		{
			std::unique_ptr<C::ChainEstimator> owner(new C::ChainEstimator(es, clk.Fn()));
			owner->SetSynchronous(true);
			m.SetChainEstimatorForTest(std::move(owner));
			m.SetSourceIdMode(Mon::SourceIdMode::Shadow);
			m.SetChainEnabled(true);
			Assert::IsTrue(m.ChainEnabled(), L"fixture: the chain is enabled");
		}
	}

	TEST_CLASS(SidChainSnapshotGateTests)
	{
	public:
		// Chain on, joint latch and step mark both off (their defaults): no snapshot is built over K analysed frames.
		TEST_METHOD(FS9_ChainOnWithJointLatchAndStepMarkOffBuildsNoSnapshot)
		{
			using namespace SidChainSnapshotGate;
			Tests::ChainFx::ManualClock clk;
			Mon m;
			Start(m, clk, C::EstimatorSettings());
			Assert::IsFalse(m.ChainEstimatorRef().GetJointLatchSettings().enabled, L"fixture: the joint latch is off");
			Assert::IsFalse(m.ChainEstimatorRef().GetStepMarkSettings().enabled, L"fixture: the step mark is off");
			uint64_t seq = 2;
			double t = 10.0;
			Feed(m, clk, FramesPerPhase(), seq, t);
			Assert::AreEqual<uint64_t>(0, m.ChainSnapshotsBuilt(), L"no consumer is on: no classical snapshot may be built for the chain");
		}

		// The step mark (an ungated runtime setter) switched on mid-run opens the guard; switched off again it closes it.
		TEST_METHOD(FS9_StepMarkOnBuildsSnapshotsAndOffStopsThem)
		{
			using namespace SidChainSnapshotGate;
			Tests::ChainFx::ManualClock clk;
			Mon m;
			Start(m, clk, C::EstimatorSettings());
			uint64_t seq = 2;
			double t = 10.0;
			const int k = FramesPerPhase();
			Feed(m, clk, k, seq, t);
			Assert::AreEqual<uint64_t>(0, m.ChainSnapshotsBuilt(), L"both consumers off: nothing built");

			C::StepMarkSettings on;
			on.enabled = true;
			m.SetChainStepMark(on);
			Assert::IsTrue(m.ChainEstimatorRef().GetStepMarkSettings().enabled, L"fixture: the step mark request was taken");
			Feed(m, clk, k, seq, t);
			const uint64_t builtWhileOn = m.ChainSnapshotsBuilt();
			Assert::IsTrue(builtWhileOn > 0, L"step mark on: the classical snapshot is built for it");

			m.SetChainStepMark(C::StepMarkSettings());
			Assert::IsFalse(m.ChainEstimatorRef().GetStepMarkSettings().enabled, L"fixture: the step mark is off again");
			Feed(m, clk, k, seq, t);
			Assert::AreEqual<uint64_t>(builtWhileOn, m.ChainSnapshotsBuilt(), L"both off again: no further snapshot is built");
		}

		// The joint latch on (the evaluation-build construction route; runtime requests are held off by the E1c gate) opens the guard.
		TEST_METHOD(FS9_JointLatchOnBuildsSnapshots)
		{
			using namespace SidChainSnapshotGate;
			Tests::ChainFx::ManualClock clk;
			C::EstimatorSettings es;
			es.jointLatch.enabled = true;
			Mon m;
			Start(m, clk, es);
			Assert::IsTrue(m.ChainEstimatorRef().GetJointLatchSettings().enabled, L"fixture: the evaluation build honours the joint latch");
			Assert::IsFalse(m.ChainEstimatorRef().GetStepMarkSettings().enabled, L"fixture: the step mark is off");
			uint64_t seq = 2;
			double t = 10.0;
			Feed(m, clk, FramesPerPhase(), seq, t);
			Assert::IsTrue(m.ChainSnapshotsBuilt() > 0, L"joint latch on: the classical snapshot is built for it");
		}
	};
}
