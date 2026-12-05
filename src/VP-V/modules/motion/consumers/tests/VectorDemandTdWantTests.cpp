// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// FP4 T4 (fp4-spec.md scope 3): BuildVectorDemandInput asks the vector engine for temporal detail through
// VectorDemand::Consumer::TemporalDetail exactly while the TD read path is active (VectorDemandHost::temporalDetailActive, fed by
// TdHostConnection::WantsVectors()). Off: the want is false and the WHOLE Input equals the Input of the same host without the flag (the
// base build had no such field: its Input is the one with the flag at its default); shadow: the TD want is the only field that changes.
//
// RED on 74653bd4b: VectorDemandHost has no temporalDetailActive and BuildVectorDemandInput never sets wants[TemporalDetail]
// (compile-excluded in the red phase).
// Negative control: with the flag on, the Input differs from the base in exactly one field, so the "identical" comparison can fail.
// No numeric bar. Pure CPU (the host struct holds references only).
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/core/SlotRegistry.h>
#include <VP-V/modules/control/config/VpvRendererFields.h>
#include <VP-V/modules/motion/consumers/MotionHostHelpers.h>
#include <VP-V/modules/motion/estimation/VectorDemand.h>

#include <string>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VectorDemandTdWantTestsNs
{
	using VectorDemand::Consumer;

	// Field-by-field (every member of VectorDemand::Input); `skip` = a consumer index left out of the comparison (-1: none).
	bool SameInput(const VectorDemand::Input& a, const VectorDemand::Input& b, int skip = -1)
	{
		if (a.enabled != b.enabled || a.slotsRun != b.slotsRun || a.lowLatency != b.lowLatency || a.queueAheadCapacity != b.queueAheadCapacity ||
			a.smoothMotion != b.smoothMotion || a.interlaced != b.interlaced || a.pairsExpected != b.pairsExpected ||
			a.pairsDeliberatelyOff != b.pairsDeliberatelyOff)
			return false;
		for (int i = 0; i < VectorDemand::kConsumerCount; ++i)
			if (i != skip && a.wants[i] != b.wants[i])
				return false;
		return true;
	}

	const int kTd = static_cast<int>(Consumer::TemporalDetail);

	TEST_CLASS(VectorDemandTdWantTests)
	{
	public:
		TEST_METHOD(TdOffWantsNoVectorsAndTheInputIsTheBaseInput)
		{
			// Two hosts: the defaults, and one with other consumers wanting (so "identical" is not trivially all-false).
			VpvRenderer::Fields defaults;
			VpvRenderer::Fields busy;
			busy.occlusionMask = true;
			busy.sourceResolution = "auto";
			const PipelineSlots::Registry slots;
			for (const VpvRenderer::Fields* s : { &defaults, &busy })
			{
				const Vpv::MotionHost::VectorDemandHost base{ *s, slots };   // the flag at its default: the base build's Input
				Vpv::MotionHost::VectorDemandHost off{ *s, slots };
				off.temporalDetailActive = false;
				for (bool interlaced : { false, true })
				{
					const VectorDemand::Input a = Vpv::MotionHost::BuildVectorDemandInput(base, interlaced);
					const VectorDemand::Input b = Vpv::MotionHost::BuildVectorDemandInput(off, interlaced);
					Assert::IsFalse(b.wants[kTd], L"TD off: no TD want");
					Assert::IsTrue(SameInput(a, b), L"TD off: the Input is field-by-field the base Input");
				}
			}
			Assert::IsTrue(BusyHasOtherWants(busy, slots), L"fixture: the busy host wants vectors for something else");
		}

		TEST_METHOD(TdShadowWantsVectorsAndChangesOnlyThatWant)
		{
			VpvRenderer::Fields s;
			s.occlusionMask = true;
			const PipelineSlots::Registry slots;
			const Vpv::MotionHost::VectorDemandHost base{ s, slots };
			Vpv::MotionHost::VectorDemandHost td{ s, slots };
			td.temporalDetailActive = true;
			const VectorDemand::Input a = Vpv::MotionHost::BuildVectorDemandInput(base, false);
			const VectorDemand::Input b = Vpv::MotionHost::BuildVectorDemandInput(td, false);
			Assert::IsTrue(b.wants[kTd], L"TD shadow / on: VectorDemand::Consumer::TemporalDetail wants vectors");
			Assert::IsFalse(SameInput(a, b), L"control: the identity comparison sees the difference");
			Assert::IsTrue(SameInput(a, b, kTd), L"and the TD want is the only field that changed");
			Assert::IsTrue(VectorDemand::DomainOf(Consumer::TemporalDetail) == VectorDemand::Domain::SourceField,
				L"TD reads the source field (served by the engine's forward pairs, not a synthesis consumer)");
		}

	private:
		static bool BusyHasOtherWants(const VpvRenderer::Fields& s, const PipelineSlots::Registry& slots)
		{
			const Vpv::MotionHost::VectorDemandHost h{ s, slots };
			const VectorDemand::Input in = Vpv::MotionHost::BuildVectorDemandInput(h, false);
			for (int i = 0; i < VectorDemand::kConsumerCount; ++i)
				if (in.wants[i])
					return true;
			return false;
		}
	};
}
