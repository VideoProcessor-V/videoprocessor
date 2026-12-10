#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/core/vprenderer/EarlyUploadPolicy.h>
#include <VP-V/core/vprenderer/FeatureTextureIdle.h>

#include <string>
#include <limits>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

// Efficiency audit 2026-10-24: #3 (early upload in all modes, VRAM guard, visible fallback) and
// #8b (feature textures freed after idle, with hysteresis). Byte identity of both on the GPU:
// docs/design/efficiency-byte-identical-tests.md.
namespace VideoProcessorTest
{
	namespace
	{
		constexpr uint64_t MB = uint64_t(1) << 20;
		constexpr uint64_t GB = uint64_t(1) << 30;
	}

	TEST_CLASS(EfficiencyPolicyTests)
	{
	public:
		TEST_METHOD(EarlyUploadAutoIsEarlyWithoutLowLatency)
		{
			EarlyUploadPolicy::Input in;
			in.mode = EarlyUploadPolicy::Mode::Auto;
			in.slots = 8;
			in.frameBytes = 33 * MB;          // 4K r210
			in.budgetBytes = 22 * GB;         // RTX 3090
			in.usageBytes = 3 * GB;
			const EarlyUploadPolicy::Decision d = EarlyUploadPolicy::Decide(in);
			Assert::IsTrue(d.early);
			Assert::IsTrue(d.reason == EarlyUploadPolicy::Reason::Active);
			Assert::IsTrue(d.FallbackReason().empty());
			Assert::AreEqual(static_cast<unsigned long long>(8 * 33 * MB), static_cast<unsigned long long>(d.needBytes));
		}

		TEST_METHOD(EarlyUploadMemoryShortIsAVisibleFallback)
		{
			EarlyUploadPolicy::Input in;
			in.slots = 10;
			in.frameBytes = 33 * MB;          // 330 MB by need
			in.budgetBytes = 3584 * MB;       // 4 GB laptop budget (reserve = min(25%, 256 MB) = 256 MB)
			in.usageBytes = 2800 * MB;        // 3584 - 2800 - 256 = 528 MB free -> 330 MB fits
			EarlyUploadPolicy::Decision d = EarlyUploadPolicy::Decide(in);
			Assert::IsTrue(d.early);
			Assert::IsTrue(d.reason == EarlyUploadPolicy::Reason::Active);
			in.usageBytes = 3100 * MB;        // 3584 - 3100 - 256 = 228 MB free < 330 MB -> MemoryShort
			d = EarlyUploadPolicy::Decide(in);
			Assert::IsFalse(d.early);
			Assert::IsTrue(d.reason == EarlyUploadPolicy::Reason::MemoryShort);
			const std::string why = d.FallbackReason();
			Assert::IsTrue(why.find("video memory short, needs 330 MB") == 0);
			// Sub-1 GB budget uses 25% reserve rather than 256 MB: 512 MB -> 128 MB reserve.
			EarlyUploadPolicy::Input smallGpu;
			smallGpu.slots = 4;
			smallGpu.frameBytes = 33 * MB;    // 132 MB by need
			smallGpu.budgetBytes = 512 * MB;  // reserve = 128 MB -> 256 MB free at 128 MB used
			smallGpu.usageBytes = 128 * MB;
			Assert::IsTrue(EarlyUploadPolicy::Decide(smallGpu).early);
			smallGpu.usageBytes = 260 * MB;   // 512 - 260 - 128 = 124 MB free < 132 MB -> MemoryShort
			Assert::IsTrue(EarlyUploadPolicy::Decide(smallGpu).reason == EarlyUploadPolicy::Reason::MemoryShort);
			// An open pool's own bytes are in the usage: it is not counted against itself.
			in.usageBytes = 2900 * MB + 330 * MB;
			in.poolBytesHeld = 330 * MB;
			d = EarlyUploadPolicy::Decide(in);
			Assert::IsTrue(d.early);
			// An explicit "early" is guarded too; "render" is never a fallback.
			in.mode = EarlyUploadPolicy::Mode::Early;
			in.usageBytes = 3500 * MB;
			in.poolBytesHeld = 0;
			Assert::IsTrue(EarlyUploadPolicy::Decide(in).reason == EarlyUploadPolicy::Reason::MemoryShort);
			in.mode = EarlyUploadPolicy::Mode::Render;
			d = EarlyUploadPolicy::Decide(in);
			Assert::IsFalse(d.early);
			Assert::IsTrue(d.FallbackReason().empty());
		}

		TEST_METHOD(EarlyUploadWithoutABudgetKeepsTheByteCap)
		{
			EarlyUploadPolicy::Input in;
			in.slots = 6;
			in.frameBytes = 12 * MB;
			EarlyUploadPolicy::Decision d = EarlyUploadPolicy::Decide(in);
			Assert::IsTrue(d.early && d.reason == EarlyUploadPolicy::Reason::NoBudget);
			in.openFailed = true;
			d = EarlyUploadPolicy::Decide(in);
			Assert::IsFalse(d.early);
			Assert::IsFalse(d.FallbackReason().empty());
			// Audit 2026-10-25: a frame size not known yet decides nothing (no pool, no entry).
			in.openFailed = false;
			in.frameBytes = 0;
			d = EarlyUploadPolicy::Decide(in);
			Assert::IsFalse(d.early);
			Assert::IsTrue(d.reason == EarlyUploadPolicy::Reason::FrameSizeUnknown);
			Assert::IsTrue(d.FallbackReason().empty());
			in.frameBytes = 12 * MB;
			in.device = false;
			Assert::IsTrue(EarlyUploadPolicy::Decide(in).reason == EarlyUploadPolicy::Reason::NoDevice);
		}

		// Modularity 2026-10-25: efficiency_fixes off restores the old rule and the unguarded open.
		TEST_METHOD(EarlyUploadFollowsEfficiencyFixes)
		{
			using EarlyUploadPolicy::Mode;
			Assert::IsTrue(EarlyUploadPolicy::Requested(Mode::Auto, true, false), L"on: every mode");
			Assert::IsFalse(EarlyUploadPolicy::Requested(Mode::Auto, false, false), L"off: not outside low latency");
			Assert::IsTrue(EarlyUploadPolicy::Requested(Mode::Auto, false, true), L"off: low latency as before");
			Assert::IsTrue(EarlyUploadPolicy::Requested(Mode::Early, false, false));
			Assert::IsFalse(EarlyUploadPolicy::Requested(Mode::Render, true, true));
			EarlyUploadPolicy::Input in;
			in.slots = 10;
			in.frameBytes = 33 * MB;
			in.budgetBytes = 3584 * MB;
			in.usageBytes = 3500 * MB;    // short: the guard would refuse
			in.guard = false;             // off: opened as before (EarlyUpload's own byte cap)
			EarlyUploadPolicy::Decision d = EarlyUploadPolicy::Decide(in);
			Assert::IsTrue(d.early && d.reason == EarlyUploadPolicy::Reason::Unguarded);
			Assert::IsTrue(d.FallbackReason().empty());
			in.frameBytes = 0;            // off: no wait for the frame size either
			Assert::IsTrue(EarlyUploadPolicy::Decide(in).early);
			in.guard = true;
			in.frameBytes = 33 * MB;
			Assert::IsTrue(EarlyUploadPolicy::Decide(in).reason == EarlyUploadPolicy::Reason::MemoryShort);
		}

		TEST_METHOD(IdleTexturesAreReleasedAfterTheIdleTime)
		{
			FeatureTextureIdle::Releaser r;
			Assert::IsFalse(r.Note(false, true, 0.0), L"never active: not this releaser's textures");
			Assert::IsFalse(r.Note(true, true, 1.0));
			Assert::IsFalse(r.Note(false, true, 5.0));
			Assert::IsFalse(r.Note(false, true, 10.9));
			Assert::IsTrue(r.Note(false, true, 11.0));
			Assert::IsFalse(r.Note(false, false, 12.0), L"released once");
			Assert::AreEqual(1ull, static_cast<unsigned long long>(r.Releases()));
		}

		TEST_METHOD(ThrashingDoublesTheIdleTime)
		{
			FeatureTextureIdle::Releaser r;
			double t = 0.0;
			// A feature that toggles every 12 s: released, back within 30 s -> idle doubles.
			for (int cycle = 0; cycle < 6; ++cycle)
			{
				r.Note(true, true, t);
				for (double s = 1.0; s <= 12.0; s += 1.0)
					r.Note(false, true, t + s);
				t += 13.0;
			}
			Assert::IsTrue(r.IdleSeconds() > 12.0, L"backed off past the toggle period");
			Assert::IsTrue(r.Releases() <= 2ull);
			Assert::IsTrue(r.ThrashBackoffs() >= 1ull);
			// Memory pressure uses the minimum idle time.
			FeatureTextureIdle::Releaser p;
			p.Note(true, true, 0.0);
			Assert::IsTrue(p.Note(false, true, 10.0, true));
		}
	};

	TEST_CLASS(EarlyUploadSafetyValvePolicyTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(ReserveBytesEnforcesFivePercentPressureHeadroomOnLargeBudgets)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ReserveBytesEnforcesFivePercentPressureHeadroomOnLargeBudgets)
		{
			// Sub-1 GB and 4 GB laptop negative controls preserve min(25%, 256 MB).
			Assert::AreEqual(static_cast<unsigned long long>(128 * MB),
				static_cast<unsigned long long>(EarlyUploadPolicy::ReserveBytes(512 * MB)));
			Assert::AreEqual(static_cast<unsigned long long>(256 * MB),
				static_cast<unsigned long long>(EarlyUploadPolicy::ReserveBytes(3584 * MB)));

			// 8-24 GB cards enforce the 5% pressure headroom (1 - kPressureCeilingShare = 0.05)
			// rather than the flat 256 MB cap that previously admitted pools above 95% budget.
			for (uint64_t cardsGb : { uint64_t(8), uint64_t(12), uint64_t(16), uint64_t(24) })
			{
				const uint64_t budget = cardsGb * GB;
				const uint64_t expected5Pct = static_cast<uint64_t>(
					(1.0 - EarlyUploadPolicy::kPressureCeilingShare) * static_cast<double>(budget));
				Assert::AreEqual(static_cast<unsigned long long>(expected5Pct),
					static_cast<unsigned long long>(EarlyUploadPolicy::ReserveBytes(budget)));
				Assert::IsTrue(EarlyUploadPolicy::ReserveBytes(budget) > 256 * MB);
			}

			// Concrete 12 GB admission guard: at 11500 MB used (93.6% of 12288 MB), 5% reserve
			// leaves ~173.6 MB usable below the 95% ceiling, refusing a 330 MB 4K pool with MemoryShort
			// (the old 256 MB flat reserve left 532 MB and admitted the pool past 95%).
			EarlyUploadPolicy::Input in;
			in.mode = EarlyUploadPolicy::Mode::Auto;
			in.slots = 10;
			in.frameBytes = 33 * MB;
			in.budgetBytes = 12 * GB;
			in.usageBytes = 11500 * MB;
			EarlyUploadPolicy::Decision d = EarlyUploadPolicy::Decide(in);
			Assert::IsFalse(d.early);
			Assert::IsTrue(d.reason == EarlyUploadPolicy::Reason::MemoryShort);

			// Same-input positive control below the 95% ceiling: 11000 MB used leaves ~673.6 MB usable >= 330 MB.
			in.usageBytes = 11000 * MB;
			d = EarlyUploadPolicy::Decide(in);
			Assert::IsTrue(d.early);
			Assert::IsTrue(d.reason == EarlyUploadPolicy::Reason::Active);

			// Reconciled PoolCapBytes replaces EarlyUpload::Open's stale budget / 4 clamp (896 MB on 3584 MB).
			Assert::AreEqual(static_cast<unsigned long long>(1 * GB),
				static_cast<unsigned long long>(EarlyUploadPolicy::PoolCapBytes(3584 * MB)));
			Assert::AreEqual(static_cast<unsigned long long>(384 * MB),
				static_cast<unsigned long long>(EarlyUploadPolicy::PoolCapBytes(512 * MB)));
			Assert::AreEqual(static_cast<unsigned long long>(1 * GB),
				static_cast<unsigned long long>(EarlyUploadPolicy::PoolCapBytes(0)));
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(InvalidSlotsOverflowAndEmergencyShutdownLatchBehaveDeterministically)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(InvalidSlotsOverflowAndEmergencyShutdownLatchBehaveDeterministically)
		{
			// Upfront slots <= 0 validation rejects non-positive slot counts even when guard = false.
			EarlyUploadPolicy::Input badSlots;
			badSlots.mode = EarlyUploadPolicy::Mode::Early;
			badSlots.guard = false;
			badSlots.frameBytes = 33 * MB;
			badSlots.budgetBytes = 12 * GB;
			badSlots.slots = 0;
			EarlyUploadPolicy::Decision d = EarlyUploadPolicy::Decide(badSlots);
			Assert::IsFalse(d.early);
			Assert::IsTrue(d.reason == EarlyUploadPolicy::Reason::InvalidSlots);
			Assert::AreEqual(0ull, static_cast<unsigned long long>(d.needBytes));
			Assert::IsFalse(d.FallbackReason().empty());

			badSlots.slots = -4;
			Assert::IsTrue(EarlyUploadPolicy::Decide(badSlots).reason == EarlyUploadPolicy::Reason::InvalidSlots);

			// Positive control: slots > 0 with identical inputs is accepted.
			badSlots.slots = 4;
			Assert::IsTrue(EarlyUploadPolicy::Decide(badSlots).early);

			// Overflow-safe needBytes saturates to UINT64_MAX instead of wrapping modulo 2^64.
			EarlyUploadPolicy::Input huge;
			huge.slots = 16;
			huge.frameBytes = std::numeric_limits<uint64_t>::max() / 4;
			huge.budgetBytes = 24 * GB;
			d = EarlyUploadPolicy::Decide(huge);
			Assert::IsFalse(d.early);
			Assert::IsTrue(d.reason == EarlyUploadPolicy::Reason::MemoryShort);
			Assert::AreEqual(static_cast<unsigned long long>(std::numeric_limits<uint64_t>::max()),
				static_cast<unsigned long long>(d.needBytes));

			// Saturating freeBytes when usage exceeds budget + poolBytesHeld.
			EarlyUploadPolicy::Input overBudget;
			overBudget.slots = 4;
			overBudget.frameBytes = 33 * MB;
			overBudget.budgetBytes = 4 * GB;
			overBudget.poolBytesHeld = 128 * MB;
			overBudget.usageBytes = 5 * GB;
			d = EarlyUploadPolicy::Decide(overBudget);
			Assert::IsFalse(d.early);
			Assert::AreEqual(0ull, static_cast<unsigned long long>(d.freeBytes));
			Assert::IsTrue(d.reason == EarlyUploadPolicy::Reason::MemoryShort);

			// Runtime 95% emergency trip predicate requires live budget AND non-zero allocated pool bytes.
			Assert::IsFalse(EarlyUploadPolicy::ShouldTripEmergencyShutdown(960, 0, 64 * MB));
			Assert::IsFalse(EarlyUploadPolicy::ShouldTripEmergencyShutdown(960, 1000, 0));
			Assert::IsFalse(EarlyUploadPolicy::ShouldTripEmergencyShutdown(949, 1000, 64 * MB));
			Assert::IsTrue(EarlyUploadPolicy::ShouldTripEmergencyShutdown(950, 1000, 64 * MB));
			Assert::IsTrue(EarlyUploadPolicy::ShouldTripEmergencyShutdown(1050, 1000, 64 * MB));

			// Session emergency latch overrides Auto and Early (guarded or unguarded), while Render stays Off.
			EarlyUploadPolicy::Input latched;
			latched.mode = EarlyUploadPolicy::Mode::Early;
			latched.guard = false;
			latched.slots = 4;
			latched.frameBytes = 0;
			latched.emergencyLatched = true;
			d = EarlyUploadPolicy::Decide(latched);
			Assert::IsFalse(d.early);
			Assert::IsTrue(d.reason == EarlyUploadPolicy::Reason::EmergencyLatched);
			Assert::AreEqual(std::string("emergency VRAM valve latched off for session"), d.FallbackReason());

			latched.emergencyReason = "VRAM hit 97% on 4K120";
			d = EarlyUploadPolicy::Decide(latched);
			Assert::AreEqual(std::string("VRAM hit 97% on 4K120"), d.FallbackReason());

			latched.mode = EarlyUploadPolicy::Mode::Render;
			d = EarlyUploadPolicy::Decide(latched);
			Assert::IsFalse(d.early);
			Assert::IsTrue(d.reason == EarlyUploadPolicy::Reason::SettingRender);
			Assert::IsTrue(d.FallbackReason().empty());
		}
	};
}
