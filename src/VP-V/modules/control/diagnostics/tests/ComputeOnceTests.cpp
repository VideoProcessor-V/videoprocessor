// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Built without the test project's precompiled header: keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <VP-V/core/ComputeOnce.h>
#include <VP-V/core/GpuAttribution.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/modules/control/diagnostics/ComputeOnceModule.h>
#include <VP-V/modules/control/diagnostics/ComputeOnceReport.h>
#include <VP-V/tests/support/HardwarePrerequisites.h>

#include <windows.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <thread>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

// COMPUTE-ONCE detectors 2 and 3 (iface-L-DET): the unit call counters, the frame scopes, the skeleton Acquire
// fold-in, the GPU pass attribution, the report lines and the cost of the counters while off.
namespace ComputeOnceTestsNs
{
	// Two distinct callers of one "entry point" (noinline: each keeps its own return address).
	__declspec(noinline) void EntryPoint(int64_t seq, uint64_t variant)
	{
		VPV_COMPUTE_ONCE_AT("U1.grain_split", seq, variant);
	}
	__declspec(noinline) void EntryPointScoped(uint64_t variant)
	{
		VPV_COMPUTE_ONCE("U1.grain_split", variant);
	}
	// Distinct bodies with work after the call: no identical-COMDAT folding, no tail call (each keeps its return address).
	volatile int g_sink = 0;
	__declspec(noinline) void CallerA(int64_t seq) { EntryPoint(seq, 0); g_sink = g_sink + 1; }
	__declspec(noinline) void CallerB(int64_t seq) { EntryPoint(seq, 0); g_sink = g_sink + 2; }
	__declspec(noinline) void PrivateCopy(int64_t seq)
	{
		VPV_COMPUTE_ONCE_PRIVATE_AT("U3.half_luma", seq, "matcher");
	}
	__declspec(noinline) void EntryOff(int i)
	{
		VPV_COMPUTE_ONCE_AT("U3.half_luma", i, 0);
	}
	// The CostWhenOff baseline: the same noinline call with no entry point. A plain store keeps the call (an inlinable empty
	// lambda was folded away, so the baseline read 0 ns and the call itself was charged to the detector).
	int g_emptySink = 0;
	__declspec(noinline) void EntryEmpty(int i) { g_emptySink = i; }

	struct EnabledScope
	{
		EnabledScope()
		{
			ComputeOnce::SetEnabled(true);
			ComputeOnce::Global().Reset();
			GpuAttribution::Global().Reset();
			ComputeOnce::Current() = ComputeOnce::ThreadFrame();
		}
		~EnabledScope()
		{
			ComputeOnce::Global().Reset();
			GpuAttribution::Global().Reset();
			ComputeOnce::Current() = ComputeOnce::ThreadFrame();
			ComputeOnce::SetEnabled(false);
		}
	};

	const ComputeOnce::UnitRow* Find(const std::vector<ComputeOnce::UnitRow>& rows, const std::string& unit, const std::string& variant)
	{
		for (const ComputeOnce::UnitRow& r : rows)
			if (r.unit == unit && r.variant == variant)
				return &r;
		return nullptr;
	}

	bool AnyLineStarts(const std::vector<std::string>& lines, const std::string& prefix)
	{
		for (const std::string& l : lines)
			if (l.compare(0, prefix.size(), prefix) == 0)
				return true;
		return false;
	}

	TEST_CLASS(ComputeOnceTests)
	{
	public:
		TEST_METHOD(OneCallPerFrameIsClean)
		{
			EnabledScope on;
			for (int64_t s = 0; s < 10; ++s)
				CallerA(s);
			const auto rows = ComputeOnce::Global().Rows();
			const ComputeOnce::UnitRow* r = Find(rows, "U1.grain_split", ComputeOnce::detail::HexVariant(0));
			Assert::IsNotNull(r);
			Assert::AreEqual<uint64_t>(10, r->frames);
			Assert::AreEqual<uint64_t>(10, r->calls);
			Assert::AreEqual<uint32_t>(1, r->maxPerFrame);
			Assert::AreEqual<uint64_t>(0, r->dupFrames);
			Assert::AreEqual<size_t>(1, r->callers.size(), L"one caller");
			Assert::IsTrue(ComputeOnceReport::StatusLine().empty(), L"clean: no status line");
		}

		TEST_METHOD(SecondCallOfAFrameIsADuplicateWithBothCallersNamed)
		{
			EnabledScope on;
			for (int64_t s = 0; s < 4; ++s)
			{
				CallerA(s);
				if (s % 2 == 1)
					CallerB(s);
			}
			const auto rows = ComputeOnce::Global().Rows();
			const ComputeOnce::UnitRow* r = Find(rows, "U1.grain_split", ComputeOnce::detail::HexVariant(0));
			Assert::IsNotNull(r);
			Assert::AreEqual<uint64_t>(4, r->frames);
			Assert::AreEqual<uint64_t>(6, r->calls);
			Assert::AreEqual<uint32_t>(2, r->maxPerFrame);
			Assert::AreEqual<uint64_t>(2, r->dupFrames);
			Assert::AreEqual<size_t>(2, r->dupCallers.size(), L"both callers of the duplicate");
			Assert::IsTrue(r->dupCallers[0].address != r->dupCallers[1].address);
			const std::vector<std::string> lines = ComputeOnceReport::Lines();
			Assert::IsTrue(AnyLineStarts(lines, "Compute-once DUPLICATE U1.grain_split variant "));
			bool named = false;
			for (const std::string& l : lines)
				if (l.find("DUPLICATE") != std::string::npos && l.find("CallerA") != std::string::npos && l.find("CallerB") != std::string::npos)
					named = true;
			Assert::IsTrue(named, L"the duplicate line names both callers (PDB symbols)");
			Assert::IsFalse(ComputeOnceReport::StatusLine().empty());
			Assert::IsTrue(AnyLineStarts(lines, "Compute-once summary units 1 duplicates 1 "));
		}

		TEST_METHOD(VariantsAreCountedSeparately)
		{
			EnabledScope on;
			EntryPoint(5, ComputeOnce::Variant(1, 960, 540, 3000));
			EntryPoint(5, ComputeOnce::Variant(1, 960, 540, 6000));
			EntryPoint(5, ComputeOnce::Variant(2, 960, 540, 3000));
			const auto rows = ComputeOnce::Global().Rows();
			Assert::AreEqual<size_t>(3, rows.size());
			for (const ComputeOnce::UnitRow& r : rows)
				Assert::AreEqual<uint32_t>(1, r.maxPerFrame);
			Assert::AreNotEqual<uint64_t>(0, ComputeOnce::Variant(0, 0, 0, 1));
			Assert::AreEqual<uint64_t>(0, ComputeOnce::Variant(0));
		}

		TEST_METHOD(ThreadScopeGivesTheFrameAndNoScopeIsAGap)
		{
			EnabledScope on;
			EntryPointScoped(0);   // no scope on this thread yet
			{
				const ComputeOnce::FrameScope lane(7, "lane", 3);
				EntryPointScoped(0);
				{
					const ComputeOnce::FrameScope inner(8, "lane", 4);
					Assert::AreEqual<int64_t>(8, ComputeOnce::CurrentSeq());
				}
				Assert::AreEqual<int64_t>(7, ComputeOnce::CurrentSeq(), L"the inner scope restores the outer one");
			}
			Assert::AreEqual<int64_t>(-1, ComputeOnce::CurrentSeq(), L"the scope restores 'no frame'");
			ComputeOnce::SetThreadFrame(9, "hub", 4);
			EntryPointScoped(0);
			EntryPointScoped(0);
			const auto gaps = ComputeOnce::Global().Gaps();
			Assert::AreEqual<size_t>(1, gaps.size());
			Assert::AreEqual<uint64_t>(1, gaps[0].calls);
			const auto rows = ComputeOnce::Global().Rows();
			Assert::AreEqual<size_t>(1, rows.size());
			Assert::AreEqual<uint64_t>(2, rows[0].frames, L"frames 7 and 9");
			Assert::AreEqual<uint32_t>(2, rows[0].maxPerFrame, L"two calls under the sticky hub frame 9");
			const std::vector<std::string> lines = ComputeOnceReport::Lines();
			Assert::IsTrue(AnyLineStarts(lines, "Compute-once gap U1.grain_split calls 1 "));
			bool hub = false;
			for (const std::string& l : lines)
				if (l.find("@hub:Begin") != std::string::npos)
					hub = true;
			Assert::IsTrue(hub, L"the hub phase is named in the caller context");
		}

		TEST_METHOD(PrivateCopyIsAHiddenCopyRow)
		{
			EnabledScope on;
			PrivateCopy(1);
			PrivateCopy(2);
			const std::vector<std::string> lines = ComputeOnceReport::Lines();
			Assert::IsTrue(AnyLineStarts(lines, "Compute-once HIDDEN-COPY U3.half_luma variant private:matcher frames 2 calls 2 "));
			Assert::IsTrue(ComputeOnceReport::StatusLine().find("1 hidden copies") != std::string::npos);
		}

		TEST_METHOD(OldFramesArePruned)
		{
			EnabledScope on;
			for (int64_t s = 0; s < 20000; ++s)
				EntryPoint(s, 0);
			Assert::IsTrue(ComputeOnce::Global().LiveCells() <= ComputeOnce::kPruneAbove + 1);
			EntryPoint(19999, 0);   // the newest frame is still known
			const auto rows = ComputeOnce::Global().Rows();
			Assert::AreEqual<uint32_t>(2, rows[0].maxPerFrame);
			Assert::AreEqual<uint64_t>(20000, rows[0].frames);
		}

		TEST_METHOD(AcquireOwnerFillsAreFoldedIn)
		{
			EnabledScope on;
			using namespace VpSkeleton;
			SkeletonMemo m;
			int calls = 0;
			OwnerFill f;
			f.fill = [&calls](const OwnerFillRequest&, SkeletonMemo&, OwnerFillOutput& out) {
				++calls;
				out.bytes.assign(16, 1);
				return true;
			};
			Assert::IsTrue(m.RegisterOwnerFill(kP10GrainSplit, AcquireForm::Cpu, "repair/grain_split", f) == SkeletonMemo::Registration::Registered);
			m.Acquire(kP10GrainSplit, 3, AcquireForm::Cpu);
			m.Acquire(kP10GrainSplit, 3, AcquireForm::Cpu);   // reused: not a fill
			m.Acquire(kP10GrainSplit, 4, AcquireForm::Cpu);
			Assert::AreEqual(2, calls);
			const auto rows = ComputeOnce::Global().Rows();
			Assert::AreEqual<size_t>(1, rows.size());
			Assert::IsTrue(rows[0].unit.compare(0, 8, "acquire:") == 0, L"unit acquire:<product>");
			Assert::AreEqual<uint64_t>(2, rows[0].frames);
			Assert::AreEqual<uint32_t>(1, rows[0].maxPerFrame);
		}

		TEST_METHOD(PassAttributionTableListsUnattributedWithCost)
		{
			EnabledScope on;
			GpuAttribution::Registry& g = GpuAttribution::Global();
			const char* lib[] = { "color decoding", "ewa_lanczos polar scaling (luma)", "dithering (8 bits)" };
			g.Note(lib, 3, "color decoding, ewa_lanczos polar scaling (luma), dithering (8 bits)", 2000000, nullptr);
			const char* hidden[] = { "VP mystery pass" };
			g.Note(hidden, 1, "VP mystery pass", 500000, nullptr);
			g.Note(hidden, 1, "VP mystery pass", 700000, nullptr);
			const char* watched[] = { "some lane step" };
			g.Note(watched, 1, "some lane step", 100000, "camera_model");
			g.Note(nullptr, 0, nullptr, 100000, nullptr);   // a pass naming nothing
			const auto un = g.Unattributed();
			Assert::AreEqual<size_t>(2, un.size());
			Assert::AreEqual<uint64_t>(5, g.Passes());
			Assert::AreEqual<uint64_t>(3, g.UnattributedPasses());
			bool mystery = false;
			for (const auto& s : un)
				if (s.step == "VP mystery pass")
				{
					mystery = true;
					Assert::AreEqual<uint64_t>(2, s.passes);
					Assert::AreEqual<uint64_t>(1200000, s.ns);
				}
			Assert::IsTrue(mystery);
			const std::vector<std::string> lines = ComputeOnceReport::Lines();
			Assert::IsTrue(AnyLineStarts(lines, "Compute-once gpu UNATTRIBUTED \"VP mystery pass\" passes 2 ms 0.600 "));
			Assert::IsTrue(AnyLineStarts(lines, "Compute-once gpu owner pathway:libplacebo_render passes 1 ms 2.000"));
			Assert::IsTrue(AnyLineStarts(lines, "Compute-once gpu owner camera_model passes 1 "));
		}

		TEST_METHOD(ExternalPassesRecordSubmitCountAndResolvedTime)
		{
			EnabledScope on;
			GpuAttribution::NoteExternal("engine luma", "source_analysis_luma");
			GpuAttribution::NoteExternal("engine luma", "source_analysis_luma");
			GpuAttribution::NoteExternalTimed("engine luma", "source_analysis_luma", 1500000);   // 1.5 ms resolved later
			GpuAttribution::NoteExternalTimed("engine luma", "source_analysis_luma", 2500000);   // 2.5 ms resolved later
			GpuAttribution::NoteExternal("nvof execute", "motion_engine_nvof");
			GpuAttribution::NoteExternalTimed("nvof execute (wall)", "motion_engine_nvof", 3200000);

			const auto owners = GpuAttribution::Global().Owners();
			bool foundLuma = false, foundNvof = false;
			for (const auto& o : owners)
			{
				if (o.owner == "source_analysis_luma")
				{
					foundLuma = true;
					Assert::AreEqual<uint64_t>(2, o.passes, L"NoteExternalTimed does not double-count passes");
					Assert::AreEqual<uint64_t>(4000000, o.ns, L"resolved ns accumulated");
				}
				else if (o.owner == "motion_engine_nvof")
				{
					foundNvof = true;
					Assert::AreEqual<uint64_t>(1, o.passes);
					Assert::AreEqual<uint64_t>(3200000, o.ns);
				}
			}
			Assert::IsTrue(foundLuma);
			Assert::IsTrue(foundNvof);
			const std::vector<std::string> lines = ComputeOnceReport::Lines();
			Assert::IsTrue(AnyLineStarts(lines, "Compute-once gpu owner source_analysis_luma passes 2 ms 2.000"));
			Assert::IsTrue(AnyLineStarts(lines, "Compute-once gpu owner motion_engine_nvof passes 1 ms 3.200"));
		}

		TEST_METHOD(AttributionRulesFirstVpOwnerWinsAndPrivateCopiesAreListed)
		{
			EnabledScope on;
			GpuAttribution::Registry g;
			g.AddRule("VideoProcessor deband", "vp_debander");
			g.AddRule("half luma copy", "dejudder_matcher", GpuAttribution::Kind::PrivateCopy, "U3.half_luma");
			const char* steps[] = { "color decoding", "VideoProcessor deband: grain guard" };
			g.Note(steps, 2, "color decoding, VideoProcessor deband: grain guard", 1000, nullptr);
			const char* copy[] = { "half luma copy" };
			g.Note(copy, 1, "half luma copy", 3000, nullptr);
			const auto owners = g.Owners();
			Assert::AreEqual<size_t>(2, owners.size());
			bool deband = false;
			for (const auto& o : owners)
				if (o.owner == "vp_debander")
					deband = true;
			Assert::IsTrue(deband, L"the VP owner of a mixed pass, not the pathway");
			Assert::AreEqual<size_t>(1, g.PrivateCopies().size());
			Assert::AreEqual<size_t>(0, g.Unattributed().size());
		}

		TEST_METHOD(OffRecordsNothingAndIsSilent)
		{
			ComputeOnce::SetEnabled(false);
			ComputeOnce::Global().Reset();
			GpuAttribution::Global().Reset();
			CallerA(1);
			CallerA(1);
			GpuAttribution::Note(nullptr, 0, "x", 1, nullptr);
			{
				const ComputeOnce::FrameScope s(3, "lane", 1);
				Assert::AreEqual<int64_t>(-1, ComputeOnce::CurrentSeq(), L"no scope while off");
			}
			Assert::AreEqual<size_t>(0, ComputeOnce::Global().Rows().size());
			Assert::AreEqual<uint64_t>(0, GpuAttribution::Global().Passes());
			Assert::IsTrue(ComputeOnceReport::Lines().empty());
			Assert::IsTrue(ComputeOnceReport::StatusLine().empty());
		}

		TEST_METHOD(ModuleShowsTheStatusLineAndAnswersTheReportCommand)
		{
			namespace RE = RendererExtension;
			Vpv::Diagnostics::ComputeOnceModule module;
			RE::Context ctx;
			std::vector<std::string> lines;
			std::string reply;
			ComputeOnce::SetEnabled(false);
			module.OnStatus(ctx, RE::StatusKind::Fallbacks, lines, nullptr, nullptr);
			Assert::IsTrue(lines.empty(), L"off: no status line");
			Assert::IsTrue(module.OnCommand(ctx, "compute_once", "report", reply));
			Assert::IsTrue(reply.find("compute-once: off") == 0);
			Assert::IsFalse(module.OnCommand(ctx, "other", "report", reply));
			EnabledScope on;
			CallerA(1);
			CallerB(1);
			module.OnStatus(ctx, RE::StatusKind::Fallbacks, lines, nullptr, nullptr);
			Assert::AreEqual<size_t>(1, lines.size());
			Assert::IsTrue(lines[0].find("compute-once: 1 duplicate units") == 0);
			module.OnStatus(ctx, RE::StatusKind::Lines, lines, nullptr, nullptr);
			Assert::AreEqual<size_t>(1, lines.size(), L"only the Fallbacks kind");
			Assert::IsTrue(module.OnCommand(ctx, "compute_once", "report", reply));
			Assert::IsTrue(reply.find("Compute-once DUPLICATE U1.grain_split") != std::string::npos);
			Assert::IsTrue(reply.find("Compute-once summary ") != std::string::npos);
		}

		// Deterministic pure-CPU contract check split from CostWhenOff (CC-10): off records 0 rows, on records > 0.
		TEST_METHOD(OffEntryLeavesZeroRows)
		{
			ComputeOnce::SetEnabled(false);
			ComputeOnce::Global().Reset();
			EntryOff(0);
			Assert::AreEqual<size_t>(0, ComputeOnce::Global().Rows().size(), L"off entry leaves 0 rows");
			// Negative control: enabling ComputeOnce on the exact same entry records a row.
			EnabledScope on;
			EntryOff(0);
			Assert::IsTrue(!ComputeOnce::Global().Rows().empty(), L"negative control: enabled entry records rows");
		}

		// Near-zero cost when off: one relaxed load and a branch per entry point. Measured against an empty call.
		// CC-10: wall-clock timing loop runs in dedicated Bench lane only (RequireOrSkip Kind::Bench).
		BEGIN_TEST_METHOD_ATTRIBUTE(CostWhenOff)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Bench")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CostWhenOff)
		{
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Bench,
				"CostWhenOff", HardwarePrerequisites::BenchOptedIn(), "set VP_TEST_BENCH=1")) return;
			ComputeOnce::SetEnabled(false);
			ComputeOnce::Global().Reset();
			const int n = 20000000;
			auto time = [](void (*fn)(int), int count) {
				const auto t0 = std::chrono::steady_clock::now();
				for (int i = 0; i < count; ++i)
					fn(i);
				return std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t0).count() / count;
			};
			void (*emptyFn)(int) = &EntryEmpty;
			double best = 1e9, bestEmpty = 1e9;
			for (int round = 0; round < 3; ++round)
			{
				best = (std::min)(best, time(&EntryOff, n));
				bestEmpty = (std::min)(bestEmpty, time(emptyFn, n));
			}
			char text[160];
			sprintf_s(text, "compute-once off: %.3f ns per entry call, %.3f ns per empty call, overhead %.3f ns", best, bestEmpty, best - bestEmpty);
			Logger::WriteMessage(text);
			Assert::AreEqual<size_t>(0, ComputeOnce::Global().Rows().size());
			Assert::IsTrue(best - bestEmpty < 3.0, L"off cost under 3 ns per entry point");
		}

		TEST_METHOD(U13IsNotInNotInstrumentedWhileU14Remains)
		{
			const auto& uncounted = ComputeOnceReport::NotInstrumented();
			bool foundU13 = false;
			bool foundU14 = false;
			for (const ComputeOnceReport::Uncounted& u : uncounted)
			{
				if (u.unit && std::string(u.unit) == "U13")
					foundU13 = true;
				if (u.unit && std::string(u.unit) == "U14")
				{
					foundU14 = true;
					Assert::IsNotNull(u.name);
					Assert::AreEqual(std::string("trail_compose"), std::string(u.name), L"U14 entry names trail_compose");
				}
			}
			Assert::IsFalse(foundU13, L"U13 has its own VPV_COMPUTE_ONCE counter and must not be listed in NotInstrumented()");
			// In-test negative control: uninstrumented U14 must still be reported so absence of U13 is not vacuous.
			Assert::IsTrue(foundU14, L"negative control: U14 (trail_compose) remains in NotInstrumented()");

			EnabledScope on;
			const std::vector<std::string> lines = ComputeOnceReport::Lines();
			Assert::IsFalse(AnyLineStarts(lines, "Compute-once not-instrumented U13"),
				L"ComputeOnceReport::Lines() must not emit a not-instrumented row for U13");
			Assert::IsTrue(AnyLineStarts(lines, "Compute-once not-instrumented U14 "),
				L"negative control: ComputeOnceReport::Lines() still emits the not-instrumented row for U14");
			const std::string expectedToken = "not-instrumented " + std::to_string(uncounted.size());
			bool summaryMatches = false;
			for (const std::string& l : lines)
				if (l.compare(0, 21, "Compute-once summary ") == 0 && l.find(expectedToken) != std::string::npos)
					summaryMatches = true;
			Assert::IsTrue(summaryMatches, L"summary line carries exact not-instrumented count");
		}

		TEST_METHOD(CrossfadeSignalDomainMixStepAttributesToCrossfadeMix)
		{
			EnabledScope on;
			GpuAttribution::Registry& g = GpuAttribution::Global();

			// Positive path (Pod B H2 / W23-IR-M4): "VP crossfade: signal-domain mix" inside pl_render_image
			// (where PassTimerHook has no defaultOwner) attributes to "crossfade_mix" with 0 unattributed passes.
			const char* xfadeStep[] = { "VP crossfade: signal-domain mix" };
			g.Note(xfadeStep, 1, "VP crossfade: signal-domain mix", 420000, nullptr);
			Assert::AreEqual<uint64_t>(1, g.Passes());
			Assert::AreEqual<uint64_t>(0, g.UnattributedPasses(),
				L"VP crossfade: signal-domain mix must be attributed by SeedRules() without defaultOwner");
			Assert::AreEqual<size_t>(0, g.Unattributed().size());

			bool foundCrossfade = false;
			for (const auto& o : g.Owners())
			{
				if (o.owner == "crossfade_mix")
				{
					foundCrossfade = true;
					Assert::AreEqual<uint64_t>(1, o.passes);
					Assert::AreEqual<uint64_t>(420000, o.ns);
				}
			}
			Assert::IsTrue(foundCrossfade, L"VP crossfade: signal-domain mix must attribute to owner 'crossfade_mix'");
			const std::vector<std::string> lines = ComputeOnceReport::Lines();
			Assert::IsTrue(AnyLineStarts(lines, "Compute-once gpu owner crossfade_mix passes 1 ms 0.420"));

			// In-test negative control: an unrecognised step with nullptr defaultOwner on the same registry
			// lands in Unattributed() rather than crossfade_mix.
			const char* unownedStep[] = { "VP unseeded custom stage: signal-domain mix" };
			g.Note(unownedStep, 1, "VP unseeded custom stage: signal-domain mix", 180000, nullptr);
			Assert::AreEqual<uint64_t>(1, g.UnattributedPasses(),
				L"negative control: unseeded step without defaultOwner must be flagged unattributed");
			Assert::AreEqual<size_t>(1, g.Unattributed().size());
		}

		TEST_METHOD(RefreshFromEnvironmentTracksLiveProcessEnvAndPreservesExplicitEnable)
		{
			struct EnvRestoreGuard
			{
				bool hadPrev = false;
				std::string prev;
				EnvRestoreGuard()
				{
					char buf[256] = {};
					const DWORD n = ::GetEnvironmentVariableA(ComputeOnce::kEnvName, buf, static_cast<DWORD>(sizeof(buf)));
					if (n > 0 && n < sizeof(buf))
					{
						hadPrev = true;
						prev.assign(buf, n);
					}
				}
				~EnvRestoreGuard()
				{
					::SetEnvironmentVariableA(ComputeOnce::kEnvName, hadPrev ? prev.c_str() : nullptr);
					ComputeOnce::SetEnabled(false);
					ComputeOnce::Global().Reset();
					GpuAttribution::Global().Reset();
					ComputeOnce::Current() = ComputeOnce::ThreadFrame();
				}
			} guard;

			ComputeOnce::Global().Reset();
			GpuAttribution::Global().Reset();

			// 1. Baseline off (Flag == 0 via SetEnabled(false)) + env unset -> RefreshFromEnvironment() returns false.
			ComputeOnce::SetEnabled(false);
			Assert::IsTrue(::SetEnvironmentVariableA(ComputeOnce::kEnvName, nullptr) != 0 || ::GetLastError() == ERROR_ENVVAR_NOT_FOUND);
			Assert::IsFalse(ComputeOnce::RefreshFromEnvironment(), L"unset VP_DEBUG_COMPUTE_ONCE refreshes to false");
			Assert::IsFalse(ComputeOnce::Enabled());

			// 2. Negative control: stale cached Flag stays false when env changes to "1" BEFORE RefreshFromEnvironment(),
			//    then RefreshFromEnvironment() flips Enabled() to true and records live calls.
			Assert::IsTrue(::SetEnvironmentVariableA(ComputeOnce::kEnvName, "1") != 0);
			Assert::IsFalse(ComputeOnce::Enabled(),
				L"negative control: cached Flag does not re-query OS env until RefreshFromEnvironment()");
			Assert::IsTrue(ComputeOnce::RefreshFromEnvironment(),
				L"VP_DEBUG_COMPUTE_ONCE=1 must enable ComputeOnce upon RefreshFromEnvironment()");
			Assert::IsTrue(ComputeOnce::Enabled());
			CallerA(77);
			Assert::AreEqual<size_t>(1, ComputeOnce::Global().Rows().size(),
				L"env-enabled ComputeOnce must record unit invocations");

			// 3. Non-'1' values ("0") disable again upon RefreshFromEnvironment().
			Assert::IsTrue(::SetEnvironmentVariableA(ComputeOnce::kEnvName, "0") != 0);
			Assert::IsFalse(ComputeOnce::RefreshFromEnvironment(), L"VP_DEBUG_COMPUTE_ONCE=0 disables ComputeOnce");
			Assert::IsFalse(ComputeOnce::Enabled());

			// 4. Explicit SetEnabled(true) (Flag == 2) is preserved across RefreshFromEnvironment() even when env == "0".
			ComputeOnce::SetEnabled(true);
			Assert::IsTrue(ComputeOnce::RefreshFromEnvironment(),
				L"explicit SetEnabled(true) override must survive RefreshFromEnvironment() when env is 0");
			Assert::IsTrue(ComputeOnce::Enabled());
		}
	};

	// ---- Soak-detector fixes, section B (soak-detectors-spec.md, B-T1 .. B-T9) -----------------
	// CPU tests on the real GpuAttribution::Registry and its seed rules. A seed Owner row must not take a pass away from the
	// dispatch's own default owner (B-P1); "(unknown shader)" is no longer Bill's pathway (B-P3); the sigma-delta's own motion
	// search is a hidden copy of the motion engine, unit U22 (B-P5, lead decision: U22 for all three passes).
	uint64_t OwnerPasses(const GpuAttribution::Registry& g, const std::string& owner)
	{
		for (const GpuAttribution::OwnerRow& o : g.Owners())
			if (o.owner == owner)
				return o.passes;
		return 0;
	}

	const GpuAttribution::StepRow* FindPrivate(const std::vector<GpuAttribution::StepRow>& rows, const std::string& step)
	{
		for (const GpuAttribution::StepRow& r : rows)
			if (r.step == step)
				return &r;
		return nullptr;
	}

	std::string SummaryLine(const std::vector<std::string>& lines)
	{
		for (const std::string& l : lines)
			if (l.compare(0, 21, "Compute-once summary ") == 0)
				return l;
		return std::string();
	}

	bool EndsWith(const std::string& s, const std::string& tail)
	{
		return s.size() >= tail.size() && s.compare(s.size() - tail.size(), tail.size(), tail) == 0;
	}

	TEST_CLASS(SoakDetectorAttributionTests)
	{
	public:
		// B-T1 (RED on c9a7edae8: the seed "(unknown shader)" row takes the pass to pathway:libplacebo_render).
		TEST_METHOD(SoakDetB1UndescribedPassOnAWatchedDispatchStaysWithItsOwner)
		{
			GpuAttribution::Registry g;
			g.Note(nullptr, 0, "(unknown shader)", 7000, "lane_gpu");
			Assert::AreEqual<uint64_t>(1, g.Passes(), L"the pass was noted");
			Assert::AreEqual<uint64_t>(1, OwnerPasses(g, "lane_gpu"), L"a 0-step pass on a watched dispatch is its owner's");
			Assert::AreEqual<uint64_t>(0, OwnerPasses(g, "pathway:libplacebo_render"), L"Bill's pathway row is not charged");
			// Control on the same registry: a libplacebo step with no default owner still goes to the pathway row.
			const char* dither[] = { "dithering" };
			g.Note(dither, 1, "dithering", 1000, nullptr);
			Assert::AreEqual<uint64_t>(1, OwnerPasses(g, "pathway:libplacebo_render"), L"control: the pathway rule is live");
			Assert::AreEqual<uint64_t>(1, OwnerPasses(g, "lane_gpu"));
			Assert::AreEqual<size_t>(0, g.Unattributed().size());
		}

		// B-T2 (RED on c9a7edae8): an undescribed 0-step pass with no owner and no scope gets its own visible row and summary
		// field, appended at the END of the summary line (existing parsers keep working), and is not unattributed.
		TEST_METHOD(SoakDetB2UndescribedPassHasItsOwnVisibleRowAndSummaryField)
		{
			EnabledScope on;
			GpuAttribution::Registry& g = GpuAttribution::Global();
			g.Note(nullptr, 0, "(unknown shader)", 7000, nullptr);
			Assert::AreEqual<uint64_t>(1, g.Passes(), L"the pass was noted");
			Assert::AreEqual<uint64_t>(1, OwnerPasses(g, "pathway:libplacebo_undescribed"));
			Assert::AreEqual<uint64_t>(0, OwnerPasses(g, "pathway:libplacebo_render"), L"not charged to Bill's pathway");
			Assert::AreEqual<uint64_t>(0, g.UnattributedPasses(), L"counted on its own row, not as unattributed");
			Assert::AreEqual<size_t>(0, g.Unattributed().size());
			const std::vector<std::string> lines = ComputeOnceReport::Lines();
			Assert::IsTrue(AnyLineStarts(lines, "Compute-once gpu owner pathway:libplacebo_undescribed passes 1 ms 0.007"),
				L"the ms row of the undescribed passes");
			const std::string summary = SummaryLine(lines);
			Assert::IsFalse(summary.empty(), L"the summary line is built");
			Assert::IsTrue(summary.find(" gpu-passes 1 ") != std::string::npos, L"the parsers' gpu-passes field is unchanged");
			Assert::IsTrue(summary.find(" gpu-unattributed 0 ") != std::string::npos, L"the parsers' gpu-unattributed field");
			Assert::IsTrue(EndsWith(summary, " gpu-undescribed 1"), std::wstring(summary.begin(), summary.end()).c_str());
		}

		// B-T4 (RED on c9a7edae8: the seed "VideoProcessor sigma-delta" row renames the pass temporal_sigma_delta).
		TEST_METHOD(SoakDetB4SigmaDeltaVectorsStayWithTheRenderedWarpField)
		{
			GpuAttribution::Registry g;
			const char* step[] = { "VideoProcessor sigma-delta vectors to the next frame (de-judder field)" };
			g.Note(step, 1, step[0], 3000, "rendered_warp_field");
			Assert::AreEqual<uint64_t>(1, g.Passes());
			Assert::AreEqual<uint64_t>(1, OwnerPasses(g, "rendered_warp_field"), L"the Watch() owner of the dispatch");
			Assert::AreEqual<uint64_t>(0, OwnerPasses(g, "temporal_sigma_delta"), L"no renamed owner");
			Assert::AreEqual<size_t>(0, g.PrivateCopies().size(), L"a reuse of the engine field, not a private copy");
			// Control on the same registry: a seed label with no default owner is still attributed by its rule.
			const char* cam[] = { "VideoProcessor CAM16 appearance (colour.appearance)" };
			g.Note(cam, 1, cam[0], 1000, nullptr);
			Assert::AreEqual<uint64_t>(1, OwnerPasses(g, "cam16_appearance"), L"control: the seed rules are live");
		}

		// B-T5 (RED on c9a7edae8: the seed "VideoProcessor capture:" row merges the unpack owners into gpu_capture_unpack).
		TEST_METHOD(SoakDetB5CaptureStepStaysWithTheWatchedUnpackOwner)
		{
			GpuAttribution::Registry g;
			const char* step[] = { "VideoProcessor capture: x" };
			g.Note(step, 1, step[0], 2000, "capture_rgb_unpack");
			Assert::AreEqual<uint64_t>(1, g.Passes());
			Assert::AreEqual<uint64_t>(1, OwnerPasses(g, "capture_rgb_unpack"));
			Assert::AreEqual<uint64_t>(0, OwnerPasses(g, "gpu_capture_unpack"), L"the precise owner is not merged");
			const char* cam[] = { "VideoProcessor CAM16 appearance (colour.appearance)" };
			g.Note(cam, 1, cam[0], 1000, nullptr);
			Assert::AreEqual<uint64_t>(1, OwnerPasses(g, "cam16_appearance"), L"control: the seed rules are live");
		}

		// B-T6 control (green before and after): a PrivateCopy rule still matches first, whatever the dispatch's owner.
		TEST_METHOD(SoakDetB6PrivateCopyStillBeatsTheDefaultOwner)
		{
			GpuAttribution::Registry g;
			const char* step[] = { "motion (D1 block match)" };
			g.Note(step, 1, step[0], 4000, "x");
			const std::vector<GpuAttribution::StepRow> copies = g.PrivateCopies();
			Assert::AreEqual<size_t>(1, copies.size(), L"the hidden copy is listed");
			Assert::AreEqual(std::string("dejudder"), copies[0].owner);
			Assert::AreEqual(std::string("U10"), copies[0].unit);
			Assert::AreEqual<uint64_t>(1, copies[0].passes);
		}

		// B-T7 (RED on c9a7edae8: no private rows; the passes are plain temporal_sigma_delta Owner work). Lead decision: U22 for
		// all three OwnSearch passes. Control on the same registry: the reused "vectors" pass is not a private copy.
		TEST_METHOD(SoakDetB7SigmaDeltaOwnSearchIsAHiddenCopyOfTheMotionEngine)
		{
			GpuAttribution::Registry g;
			const char* const steps[] = { "VideoProcessor sigma-delta: quarter-resolution luma",
				"VideoProcessor sigma-delta: coarse (1/16) luma", "VideoProcessor sigma-delta: block motion search" };
			for (const char* s : steps)
				g.Note(&s, 1, s, 1000, nullptr);
			Assert::AreEqual<uint64_t>(3, g.Passes());
			const std::vector<GpuAttribution::StepRow> copies = g.PrivateCopies();
			Assert::AreEqual<size_t>(3, copies.size(), L"one hidden-copy row per OwnSearch pass");
			for (const char* s : steps)
			{
				const GpuAttribution::StepRow* r = FindPrivate(copies, s);
				const std::wstring name(s, s + std::strlen(s));
				Assert::IsNotNull(r, name.c_str());
				Assert::AreEqual(std::string("U22"), r->unit, name.c_str());
				Assert::AreEqual(std::string("temporal_sigma_delta"), r->owner, name.c_str());
				Assert::AreEqual<uint64_t>(1, r->passes, name.c_str());
			}
			Assert::AreEqual<uint64_t>(3, OwnerPasses(g, "temporal_sigma_delta"));
			Assert::AreEqual<size_t>(0, g.Unattributed().size());
			const char* vectors[] = { "VideoProcessor sigma-delta vectors to the next frame (de-judder field)" };
			g.Note(vectors, 1, vectors[0], 1000, "rendered_warp_field");
			Assert::AreEqual<size_t>(3, g.PrivateCopies().size(), L"control: the engine-field reuse is not a hidden copy");
		}

		// B-T8 controls (green before and after): no default owner -> the seed rules attribute as before.
		TEST_METHOD(SoakDetB8SeedRulesStillAttributePassesWithoutADefaultOwner)
		{
			GpuAttribution::Registry g;
			const char* cam[] = { "VideoProcessor CAM16 appearance (colour.appearance)" };
			g.Note(cam, 1, cam[0], 1000, nullptr);
			const char* dither[] = { "dithering" };
			g.Note(dither, 1, dither[0], 1000, nullptr);
			Assert::AreEqual<uint64_t>(2, g.Passes());
			Assert::AreEqual<uint64_t>(1, OwnerPasses(g, "cam16_appearance"));
			Assert::AreEqual<uint64_t>(1, OwnerPasses(g, "pathway:libplacebo_render"));
			Assert::AreEqual<size_t>(0, g.Unattributed().size());
		}

		// B-T9 control (green before and after): a lane's own AddRule Owner row beats the dispatch's default owner.
		TEST_METHOD(SoakDetB9LaneRuleStillBeatsTheDefaultOwner)
		{
			GpuAttribution::Registry g;
			g.AddRule("lane step X", "lane_owner");
			const char* lane[] = { "lane step X: pass 1" };
			g.Note(lane, 1, lane[0], 1000, "dispatch_owner");
			Assert::AreEqual<uint64_t>(1, OwnerPasses(g, "lane_owner"), L"the lane's precise row");
			Assert::AreEqual<uint64_t>(0, OwnerPasses(g, "dispatch_owner"));
			// Control on the same registry: a step no rule matches takes the default owner.
			const char* other[] = { "unmatched lane work" };
			g.Note(other, 1, other[0], 1000, "dispatch_owner");
			Assert::AreEqual<uint64_t>(1, OwnerPasses(g, "dispatch_owner"), L"control: the default owner is live");
		}
	};
	// SW-HOSTCORE item 1 (CORE-4): a note more than kKeepFrames behind the row's newest wipes the row ONLY on an era change
	// (a restart); in the same era it is counted in place, so an already-counted frame noted again stays a duplicate.
	// Every bar is derived from the registry's own constants (ComputeOnce.h): the base wipes when seq + kKeepFrames < newest.
	namespace BackwardJump
	{
		// The newest frame of the run: two keep windows ahead of frame 0, so kOld is well past the keep window behind it.
		constexpr int64_t kNewest = 2 * ComputeOnce::kKeepFrames;
		// An old frame that was counted: kOld + kKeepFrames < kNewest (the base's wipe condition holds by kKeepFrames - 10).
		constexpr int64_t kOld = 10;
		static_assert(kOld + ComputeOnce::kKeepFrames < kNewest, "the old note must be a backward jump past the keep window");
		// All cells of the run stay below the registry's prune threshold, so pruning never removes a counted cell.
		static_assert(kNewest + 1 < static_cast<int64_t>(ComputeOnce::kPruneAbove), "no prune inside the run");

		ComputeOnce::Caller TestCaller(int id)
		{
			ComputeOnce::Caller c;
			c.address = reinterpret_cast<const void*>(static_cast<uintptr_t>(0x1000 + id));
			c.context = "test";
			c.contextId = id;
			return c;
		}

		// Frames from..to (inclusive, step `step`), one note each, era `era`.
		void NoteRun(ComputeOnce::Registry& r, int64_t from, int64_t to, int64_t step, uint64_t era)
		{
			for (int64_t s = from; s <= to; s += step)
				r.Note("U1.backward_jump", "v", s, TestCaller(1), era);
		}

		ComputeOnce::UnitRow OnlyRow(const ComputeOnce::Registry& r)
		{
			const std::vector<ComputeOnce::UnitRow> rows = r.Rows();
			Assert::AreEqual<size_t>(1, rows.size(), L"one (unit, variant) row");
			return rows[0];
		}
	}

	TEST_CLASS(ComputeOnceBackwardJumpTests)
	{
	public:
		// RED on e25669215: the old note wipes the row's cells, so it and the repeat of kNewest both count as first calls
		// (dupFrames 0, frames kNewest + 3, LiveCells 2).
		TEST_METHOD(SameEraOldNoteIsCountedInPlaceAndARepeatStaysADuplicate)
		{
			using namespace BackwardJump;
			ComputeOnce::Registry r;
			NoteRun(r, 0, kNewest, 1, 0);
			const uint64_t distinct = static_cast<uint64_t>(kNewest + 1);
			Assert::AreEqual<uint64_t>(distinct, OnlyRow(r).frames, L"the run: one note per frame");
			r.Note("U1.backward_jump", "v", kOld, TestCaller(2), 0);      // an old, already-counted frame, same era
			r.Note("U1.backward_jump", "v", kNewest, TestCaller(3), 0);   // the newest frame noted again
			const ComputeOnce::UnitRow row = OnlyRow(r);
			Assert::AreEqual<uint64_t>(distinct, row.frames, L"no frame is counted twice as a first call");
			Assert::AreEqual<uint64_t>(2, row.dupFrames, L"kOld and kNewest are both duplicates (one second call each)");
			Assert::AreEqual<uint32_t>(2, row.maxPerFrame);
			Assert::AreEqual<uint64_t>(distinct + 2, row.calls);
			Assert::AreEqual<size_t>(static_cast<size_t>(distinct), r.LiveCells(), L"the row's cells were not wiped");
		}

		// Guard (passes on e25669215): the same backward jump in a NEW era is a restart: the row's cells start fresh.
		TEST_METHOD(NewEraOldNoteIsARestartWithFreshCells)
		{
			using namespace BackwardJump;
			ComputeOnce::Registry r;
			NoteRun(r, 0, kNewest, 1, 0);
			r.Note("U1.backward_jump", "v", kOld, TestCaller(2), 1);
			Assert::AreEqual<size_t>(1, r.LiveCells(), L"the restart wiped the row's old cells");
			r.Note("U1.backward_jump", "v", kNewest, TestCaller(3), 1);
			const ComputeOnce::UnitRow row = OnlyRow(r);
			Assert::AreEqual<uint64_t>(0, row.dupFrames, L"a recompute after a restart is not a second consumer");
			Assert::AreEqual<uint32_t>(1, row.maxPerFrame);
			Assert::AreEqual<uint64_t>(static_cast<uint64_t>(kNewest + 1) + 2, row.frames);
		}

		// Negative control (passes on e25669215): an old frame that was never noted stays a first call in the same era.
		TEST_METHOD(SameEraOldNeverNotedFrameStaysAFirstCall)
		{
			using namespace BackwardJump;
			ComputeOnce::Registry r;
			NoteRun(r, 0, kNewest, 2, 0);   // even frames only (kNewest is even)
			const uint64_t evens = static_cast<uint64_t>(kNewest / 2 + 1);
			const int64_t neverNoted = kOld + 1;   // odd: never noted, and still a backward jump past the keep window
			static_assert((kOld + 1) % 2 == 1, "the frame must be one the run skipped");
			r.Note("U1.backward_jump", "v", neverNoted, TestCaller(2), 0);
			const ComputeOnce::UnitRow row = OnlyRow(r);
			Assert::AreEqual<uint64_t>(evens + 1, row.frames, L"a new frame");
			Assert::AreEqual<uint64_t>(0, row.dupFrames, L"not a duplicate");
			Assert::AreEqual<uint32_t>(1, row.maxPerFrame);
		}
	};

	// SW-HOSTCORE item 7 (SK-8): ComputeOnceModule resets the process-global registries only when the LAST active host is torn
	// down; a second renderer's teardown must not erase the rows of a renderer that is still running.
	namespace ModuleHosts
	{
		void Lifecycle(Vpv::Diagnostics::ComputeOnceModule& m, RendererExtension::Lifecycle kind, const void* host)
		{
			RendererExtension::LifecycleFacts f;
			f.kind = kind;
			f.host = host;
			m.OnLifecycle(f);
		}

		// One unit row and one GPU pass, recorded after both hosts were created (GpuCreated resets the registries).
		void RecordActivity()
		{
			ComputeOnce::Global().Note("U1.module_hosts", "v", 1, ComputeOnce::Caller());
			const char* steps[] = { "module hosts pass" };
			GpuAttribution::Global().Note(steps, 1, steps[0], 1000, "module_hosts");
		}
	}

	TEST_CLASS(ComputeOnceModuleHostTests)
	{
	public:
		// RED on e25669215: GpuReleased of host A (still one active host, B) resets both registries.
		TEST_METHOD(TeardownOfOneOfTwoActiveHostsKeepsTheRegistries)
		{
			using namespace ModuleHosts;
			EnabledScope on;
			Vpv::Diagnostics::ComputeOnceModule module;
			int hostA = 0;
			int hostB = 0;
			Lifecycle(module, RendererExtension::Lifecycle::GpuCreated, &hostA);
			Lifecycle(module, RendererExtension::Lifecycle::GpuCreated, &hostB);
			RecordActivity();
			Lifecycle(module, RendererExtension::Lifecycle::GpuReleased, &hostA);
			Assert::AreEqual<size_t>(1, ComputeOnce::Global().Rows().size(), L"B is still active: its rows survive A's teardown");
			Assert::AreEqual<uint64_t>(1, GpuAttribution::Global().Passes(), L"B's GPU attribution survives A's teardown");
			Lifecycle(module, RendererExtension::Lifecycle::Shutdown, &hostB);
			Assert::AreEqual<size_t>(0, ComputeOnce::Global().Rows().size(), L"the last active host's teardown resets");
			Assert::AreEqual<uint64_t>(0, GpuAttribution::Global().Passes());
		}

		// RED without f3d322c3c: GpuCreated of a second host resets the registries while the first host is still active.
		// CPU only: "Gpu" is the GpuCreated lifecycle event in the name; no GPU device is created.
		BEGIN_TEST_METHOD_ATTRIBUTE(GpuCreatedOfASecondHostKeepsTheFirstHostsRegistries)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GpuCreatedOfASecondHostKeepsTheFirstHostsRegistries)
		{
			using namespace ModuleHosts;
			EnabledScope on;
			Vpv::Diagnostics::ComputeOnceModule module;
			int hostA = 0;
			int hostB = 0;
			Lifecycle(module, RendererExtension::Lifecycle::GpuCreated, &hostA);
			RecordActivity();
			Lifecycle(module, RendererExtension::Lifecycle::GpuCreated, &hostB);
			Assert::AreEqual<size_t>(1, ComputeOnce::Global().Rows().size(), L"A is active: B's GpuCreated keeps A's rows");
			Assert::AreEqual<uint64_t>(1, GpuAttribution::Global().Passes(), L"A is active: B's GpuCreated keeps A's GPU attribution");
			Lifecycle(module, RendererExtension::Lifecycle::GpuReleased, &hostA);
			Lifecycle(module, RendererExtension::Lifecycle::GpuReleased, &hostB);
		}

		// Negative control: with no active host, a GpuCreated starts a fresh session (the registries reset).
		// CPU only: "Gpu" is the GpuCreated lifecycle event in the name; no GPU device is created.
		BEGIN_TEST_METHOD_ATTRIBUTE(GpuCreatedWithNoActiveHostResetsTheRegistries)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GpuCreatedWithNoActiveHostResetsTheRegistries)
		{
			using namespace ModuleHosts;
			EnabledScope on;
			Vpv::Diagnostics::ComputeOnceModule module;
			int host = 0;
			RecordActivity();   // left over from an earlier session
			Lifecycle(module, RendererExtension::Lifecycle::GpuCreated, &host);
			Assert::AreEqual<size_t>(0, ComputeOnce::Global().Rows().size(), L"the first active host's GpuCreated resets");
			Assert::AreEqual<uint64_t>(0, GpuAttribution::Global().Passes());
			Lifecycle(module, RendererExtension::Lifecycle::GpuReleased, &host);
		}

		// Negative control (passes on e25669215): one active host; its teardown resets both registries.
		TEST_METHOD(TeardownOfTheOnlyActiveHostResetsTheRegistries)
		{
			using namespace ModuleHosts;
			EnabledScope on;
			Vpv::Diagnostics::ComputeOnceModule module;
			int host = 0;
			int stranger = 0;
			Lifecycle(module, RendererExtension::Lifecycle::GpuCreated, &host);
			RecordActivity();
			Lifecycle(module, RendererExtension::Lifecycle::GpuReleased, &stranger);
			Assert::AreEqual<size_t>(1, ComputeOnce::Global().Rows().size(), L"a host that never started changes nothing");
			Lifecycle(module, RendererExtension::Lifecycle::GpuReleased, &host);
			Assert::AreEqual<size_t>(0, ComputeOnce::Global().Rows().size(), L"the only active host's teardown resets");
			Assert::AreEqual<uint64_t>(0, GpuAttribution::Global().Passes());
		}
	};

	TEST_CLASS(ComputeOnceOriginalPathwayAndConcurrencyTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(OriginalPathwayHostIsIgnoredAndConcurrentFramesDoNotRace)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(OriginalPathwayHostIsIgnoredAndConcurrentFramesDoNotRace)
		{
			using namespace ModuleHosts;
			EnabledScope on;
			Vpv::Diagnostics::ComputeOnceModule module;
			int hostVp = 0;
			int hostOrig = 0;
			struct HubPathwayCleanup
			{
				const void* a;
				const void* b;
				~HubPathwayCleanup()
				{
					Vpv::Hub::ExtensionHub::Instance().NoteOriginalPathway(a, false);
					Vpv::Hub::ExtensionHub::Instance().NoteOriginalPathway(b, false);
				}
			} cleanup{ &hostVp, &hostOrig };

			Vpv::Hub::ExtensionHub::Instance().NoteOriginalPathway(&hostVp, false);
			Vpv::Hub::ExtensionHub::Instance().NoteOriginalPathway(&hostOrig, true);

			// Original-pathway host creation must not register or reset active VP-V host rows.
			Lifecycle(module, RendererExtension::Lifecycle::GpuCreated, &hostVp);
			RecordActivity();
			Assert::AreEqual<size_t>(1, ComputeOnce::Global().Rows().size());

			Lifecycle(module, RendererExtension::Lifecycle::GpuCreated, &hostOrig);
			Assert::AreEqual<size_t>(1, ComputeOnce::Global().Rows().size(),
				L"Original-pathway host creation must not touch active VP-V registries");
			Lifecycle(module, RendererExtension::Lifecycle::GpuReleased, &hostOrig);
			Assert::AreEqual<size_t>(1, ComputeOnce::Global().Rows().size(),
				L"Original-pathway host release must not wipe active VP-V registries");

			// Concurrent AfterRender frames across multiple threads must not data-race on started_/last_.
			std::vector<std::thread> workers;
			for (int t = 0; t < 4; ++t)
			{
				workers.emplace_back([&]() {
					for (int i = 0; i < 64; ++i)
					{
						RendererExtension::FrameContext fc;
						fc.phase = RendererExtension::FramePhase::AfterRender;
						fc.host = (i & 1) ? static_cast<const void*>(&hostVp) : static_cast<const void*>(&hostOrig);
						fc.seq = i + 1;
						module.OnFrame(fc);
					}
				});
			}
			for (std::thread& th : workers)
				th.join();

			// Live switch of hostVp to Original pathway (SettingsApplied code=1) retires hostVp cleanly.
			RendererExtension::LifecycleFacts sw;
			sw.kind = RendererExtension::Lifecycle::SettingsApplied;
			sw.host = &hostVp;
			sw.code = 1;
			module.OnLifecycle(sw);
			Assert::AreEqual<size_t>(0, ComputeOnce::Global().Rows().size(),
				L"switching the last active VP-V host to Original pathway must retire and reset registries");
		}
	};
}
