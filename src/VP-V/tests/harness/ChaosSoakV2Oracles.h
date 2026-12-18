// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Wave-A Chaos Soak Overhaul (Track 4 — Hardware & Runtime Invariant Oracles):
// Target destination: src/VP-V/tests/harness/ChaosSoakV2Oracles.h
//
// Six non-negotiable, fail-closed hardware & runtime invariant oracles for Chaos Soak V2:
//   Oracle 1: Zero Crashes / UAF / Access Violations / Unhandled Exceptions & Complete Leg Teardown
//   Oracle 2: Zero GpuScratchShortage Leaks & Scratch-Arena Balance (+ Overload -> Steady Recovery)
//   Oracle 3: Bounded VRAM Growth (4 GB RTX 3050 Ti Safe: Warmup vs Steady-State & Fail-Closed Telemetry)
//   Oracle 4: Zero NaN / Inf Pixel Leakage (FP32 & FP16 Bit-Patterns) & Black-Bar / Active-Crop Spill
//   Oracle 5: Zero Frame-Stall Deadlocks, Stall-Free Latency Window & RepeatRenderReuse Invalidation
//   Oracle 6: Clean Teardown, D3D11 Device-Recreate, Original-Pathway 0-Pass & FallbackCatalog Parity
//
// Engineering contracts:
//   - Rule 1: ZERO un-derived magic constants. Every bound carries an explicit physical frame/ring
//     geometry, IEEE-754 bit layout, WDDM/DXGI 4 GB RTX 3050 Ti budget, or contract constant derivation.
//   - Rule 3: Pure deterministic evaluators directly unit-tested with same-input negative controls in
//     ChaosSoakV2OracleTests.cpp (Category=Cpu, zero GPU required).
//   - Rule 4: Fail-closed on unreadable/spoofed telemetry, missing expected fault FallbackCatalog IDs,
//     or un-cleared zombie fallbacks after recovery.
//   - MSVC stdcpp17 & GCC C++17 clean: parenthesized (std::min)/(std::max), zero warnings.

#include <VP-V/core/AheadCeiling.h>
#include <VP-V/core/CardProfile.h>
#include <VP-V/core/DelayBudget.h>
#include <VP-V/core/FallbackStatus.h>
#include <VP-V/core/OriginalPathway.h>
#include <VP-V/core/PipelineSlots.h>
#include <VP-V/core/Products.h>
#include <VP-V/core/vprenderer/EarlyUploadPolicy.h>
#include <VP-V/core/vprenderer/RepeatRenderReuse.h>
#include <VP-V/modules/control/diagnostics/RendererDiagnosticCodes.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Config.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2StandIns.h>
#include <VP-V/tests/harness/VirtualHdmiSoakInvariants.h>

#if defined(_MSC_VER)
#include <excpt.h>
#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/GpuAllocator.h>
#include <VP-V/core/ScratchArena.h>
#include <VP-V/core/VramGovernor.h>
#include <VP-V/core/VramUsers.h>
#include <VP-V/tests/harness/SoakFallbackJudge.h>
#endif

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <functional>
#include <iomanip>
#include <limits>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace ChaosSoakV2
{
	// =========================================================================
	// Shared Verdict & Physical / Contract Constants (Rule 1)
	// =========================================================================
	struct OracleVerdict
	{
		bool passed = false;           // Fail-closed default: an un-evaluated verdict never passes
		int oracleId = 0;              // 1..6
		std::string failureCode;       // Machine-readable failure tag (empty when passed == true)
		std::string message;           // Actionable diagnostic with exact observed vs derived bound
		std::string derivationSummary; // Inline Rule 1 mathematical / contract derivation trace

		explicit operator bool() const noexcept { return passed; }
	};

	namespace Detail
	{
		inline OracleVerdict MakePass(int oracleId, const std::string& summary, const std::string& derivation)
		{
			OracleVerdict v;
			v.passed = true;
			v.oracleId = oracleId;
			v.message = summary;
			v.derivationSummary = derivation;
			return v;
		}

		inline OracleVerdict MakeFail(int oracleId, const char* code, const std::string& msg, const std::string& derivation)
		{
			OracleVerdict v;
			v.passed = false;
			v.oracleId = oracleId;
			v.failureCode = code ? code : "ORACLE_FAILURE";
			v.message = msg;
			v.derivationSummary = derivation;
			return v;
		}

		inline std::string TrimAscii(const std::string& s)
		{
			const size_t first = s.find_first_not_of(" \t\r\n");
			if (first == std::string::npos)
				return std::string();
			const size_t last = s.find_last_not_of(" \t\r\n");
			return s.substr(first, last - first + 1u);
		}
	}

	// -------------------------------------------------------------------------
	// Physical Byte/MiB & Architecture Constants (Rule 1)
	// -------------------------------------------------------------------------
	constexpr uint64_t kBytesPerKiB = 1024ULL;
	constexpr uint64_t kBytesPerMiB = 1024ULL * 1024ULL;
	constexpr uint64_t kBytesPerGiB = 1024ULL * 1024ULL * 1024ULL;

	// UHD 4K reference raster dimensions (ITU-R BT.2020 / SMPTE ST 2036-1): 3840 x 2160.
	constexpr uint32_t kUhd4kWidth = 3840u;
	constexpr uint32_t kUhd4kHeight = 2160u;
	constexpr uint64_t kUhd4kPixels = static_cast<uint64_t>(kUhd4kWidth) * static_cast<uint64_t>(kUhd4kHeight); // 8,294,400 px

	// Texel byte widths matching VpSkeleton::TexFormat (GpuAllocator.h:42):
	//   R16 = 2 B, RG16 = 4 B, RGBA16F = 8 B (4 x binary16), RGBA32F = 16 B (4 x binary32).
	constexpr uint64_t kBytesPerPixelR16 = 2ULL;
	constexpr uint64_t kBytesPerPixelRg16 = 4ULL;
	constexpr uint64_t kBytesPerPixelRgba16f = 8ULL;
	constexpr uint64_t kBytesPerPixelRgba32f = 16ULL;

	// Physical 4 GB NVIDIA GeForce RTX 3050 Ti Laptop GPU memory budget constants:
	//   - Physical GDDR6 = 4 GiB (4096 MiB).
	//   - Windows 10/11 WDDM 2.x local DXGI segment budget reserves 1/8 (512 MiB) for kernel/DWM page tables,
	//     leaving 7/8 * 4096 MiB = 3584 MiB (documented directly in EarlyUploadPolicy.h:74: "3584 MB (4 GB laptop)").
	constexpr uint64_t kRtx3050TiPhysicalVramBytes = 4ULL * kBytesPerGiB;               // 4,294,967,296 B (4096.0 MiB)
	constexpr uint64_t kRtx3050TiWddmLocalBudgetBytes = (kRtx3050TiPhysicalVramBytes * 7ULL) / 8ULL; // 3,758,096,384 B (3584.0 MiB)

	// Windows D3D11 / WDDM virtual-memory allocation quanta:
	//   - 64 KiB standard D3D11 tile/page granularity (VirtualHdmiSoakInvariants.h:2127).
	//   - 4 MiB D3D11/DXGI placed-heap & staging alignment quantum (64 x 64 KiB pages).
	//   - 64 MiB WDDM segment heap commitment block (16 x 4 MiB quanta).
	constexpr uint64_t kWddmPageQuantumBytes = 64ULL * kBytesPerKiB;
	constexpr uint64_t kD3d11HeapAlignmentBytes = 4ULL * kBytesPerMiB;
	constexpr uint64_t kWddmSegmentBlockBytes = 64ULL * kBytesPerMiB;

	// =========================================================================
	// ORACLE 1 — Zero Crashes / UAF / Access Violations / Unhandled Exceptions
	//            & Complete Leg Teardown
	// =========================================================================
	// Rule 1 Derivations:
	//   1. Fault/exception/UAF ceiling = 0 (strict memory and process safety invariant:
	//      any C++ exception, Win32 SEH fault, or post-destruction IUnknown::Release UAF is fatal).
	//   2. SourceBuffer alive sentinel = 0x56505642u ("VPVB" ASCII, matching RendererCaptureHarnessTests.cpp:166).
	//   3. Maximum teardown join time: derived from VpSkeleton::kAheadCeiling (6 max queued ahead frames,
	//      AheadCeiling.h) x 500.0 ms (1/4 of Windows 2.0 s WDDM TDR timeout per draining GPU frame)
	//      = 3000.0 ms, matching VirtualHdmiSoakCommon.h:2243 & VirtualHdmiExhaustiveSoakTests.cpp:204.
	constexpr uint32_t kSourceBufferAliveMagic = 0x56505642u;
	constexpr double kWddmQuarterTdrPerAheadFrameMs = 500.0;
	constexpr double kDerivedMaxTeardownJoinMs =
		static_cast<double>(VpSkeleton::kAheadCeiling) * kWddmQuarterTdrPerAheadFrameMs; // 3000.0 ms

	enum class LegLifecycleStage : uint8_t
	{
		NotStarted = 0,
		Opened = 1,
		Built = 2,
		Started = 3,
		MainLoopCompleted = 4,
		StoppedAndDestroyed = 5,
		TeardownVerified = 6
	};

	inline const char* LegLifecycleStageName(LegLifecycleStage s) noexcept
	{
		switch (s)
		{
		case LegLifecycleStage::NotStarted: return "NotStarted";
		case LegLifecycleStage::Opened: return "Opened";
		case LegLifecycleStage::Built: return "Built";
		case LegLifecycleStage::Started: return "Started";
		case LegLifecycleStage::MainLoopCompleted: return "MainLoopCompleted";
		case LegLifecycleStage::StoppedAndDestroyed: return "StoppedAndDestroyed";
		case LegLifecycleStage::TeardownVerified: return "TeardownVerified";
		}
		return "Unknown";
	}

	struct Oracle1LegTrace
	{
		std::string legName = "unnamed-leg";
		LegLifecycleStage stageReached = LegLifecycleStage::NotStarted;
		bool earlyExit = false;
		bool caughtCppException = false;
		std::string cppExceptionWhat;
		uint32_t sehExceptionCode = 0u;          // Non-zero = structured Win32 SEH fault (e.g. 0xC0000005 AV)
		int uncaughtExceptionsDelta = 0;         // std::uncaught_exceptions() delta at scope exit
		int sourceBufferUafCount = 0;            // Post-destruction Release() calls (aliveMagic != kSourceBufferAliveMagic)
		int liveSourceBufferRefsAtTeardown = 0;  // Leaked >1 refcounts above harness's own 1 reference after Destroy()
		int expectedFramesSubmitted = 0;
		int actualFramesSubmitted = 0;
		bool teardownVerified = false;
		double stopAndDestroyMs = 0.0;
	};

	// RAII fail-closed leg-completion & exception unwinding guard:
	// Tracks std::uncaught_exceptions() (C++17) across a leg's lifetime. Unless the caller explicitly
	// advances through CommitTeardownVerified(), the destructor marks earlyExit = true so an early
	// `return`, `break`, thrown exception, or skipped teardown check automatically fails Oracle 1 closed.
	class ScopedLegExecutionGuard
	{
		static int ActiveUncaughtExceptions() noexcept
		{
#if defined(__cpp_lib_uncaught_exceptions) && __cpp_lib_uncaught_exceptions >= 201411L
			return std::uncaught_exceptions();
#else
			return std::uncaught_exception() ? 1 : 0;
#endif
		}

	public:
		explicit ScopedLegExecutionGuard(Oracle1LegTrace& trace) noexcept
			: m_trace(trace), m_uncaughtOnEntry(ActiveUncaughtExceptions())
		{
			m_trace.earlyExit = true;
			m_trace.teardownVerified = false;
		}

		~ScopedLegExecutionGuard() noexcept
		{
			const int nowUncaught = ActiveUncaughtExceptions();
			if (nowUncaught > m_uncaughtOnEntry)
			{
				m_trace.uncaughtExceptionsDelta = nowUncaught - m_uncaughtOnEntry;
				m_trace.caughtCppException = true;
				if (m_trace.cppExceptionWhat.empty())
					m_trace.cppExceptionWhat = "stack unwinding via active uncaught C++ exception";
			}
			if (m_committed && m_trace.uncaughtExceptionsDelta == 0 && !m_trace.caughtCppException && m_trace.sehExceptionCode == 0u)
			{
				m_trace.earlyExit = false;
			}
			else
			{
				m_trace.earlyExit = true;
			}
		}

		void AdvanceStage(LegLifecycleStage next) noexcept
		{
			if (static_cast<uint8_t>(next) > static_cast<uint8_t>(m_trace.stageReached))
				m_trace.stageReached = next;
		}

		void NoteException(const char* what)
		{
			m_trace.caughtCppException = true;
			m_trace.cppExceptionWhat = what ? what : "unknown C++ exception";
		}

		void NoteSehFault(uint32_t code) noexcept
		{
			m_trace.sehExceptionCode = code;
		}

		void CommitTeardownVerified(double stopAndDestroyMs) noexcept
		{
			m_trace.stageReached = LegLifecycleStage::TeardownVerified;
			m_trace.stopAndDestroyMs = stopAndDestroyMs;
			m_trace.teardownVerified = true;
			m_committed = true;
		}

		ScopedLegExecutionGuard(const ScopedLegExecutionGuard&) = delete;
		ScopedLegExecutionGuard& operator=(const ScopedLegExecutionGuard&) = delete;

	private:
		Oracle1LegTrace& m_trace;
		int m_uncaughtOnEntry = 0;
		bool m_committed = false;
	};

#if defined(_MSC_VER)
	namespace Detail
	{
		// Isolated non-unwinding SEH trampoline (MSVC C2712 compliant: zero C++ destructors in __try frame).
		inline bool InvokeRawFnUnderSeh(void (*thunk)(void*), void* ctx, uint32_t& outSehCode) noexcept
		{
			outSehCode = 0u;
			__try
			{
				thunk(ctx);
				return true;
			}
			// Do not swallow MSTest CppUnitTestFramework assertion SEH (0xE3530001) so assertion
			// failures unwind C++ RAII handles cleanly and report their exact failure message.
			__except (_exception_code() == 0xE3530001u ? 0 : 1) // EXCEPTION_CONTINUE_SEARCH vs EXCEPTION_EXECUTE_HANDLER
			{
				outSehCode = static_cast<uint32_t>(_exception_code());
				return false;
			}
		}
	}
#endif

	// Executes `body(guard)` inside C++ exception handling (and MSVC hardware SEH protection on Windows)
	// so any access violation, illegal instruction, or thrown exception is captured into `trace` and fails closed.
	template <class Fn>
	inline void ExecuteLegFailClosed(Oracle1LegTrace& trace, Fn&& body)
	{
		struct Ctx
		{
			Oracle1LegTrace* tracePtr;
			Fn* fnPtr;
		} ctx{ &trace, &body };

		auto cppRunner = [](void* rawCtx) {
			Ctx* c = static_cast<Ctx*>(rawCtx);
			ScopedLegExecutionGuard guard(*c->tracePtr);
			try
			{
				(*c->fnPtr)(guard);
			}
			catch (const std::exception& ex)
			{
				guard.NoteException(ex.what());
			}
			catch (...)
			{
				guard.NoteException("non-std C++ exception");
			}
		};

#if defined(_MSC_VER)
		uint32_t sehCode = 0u;
		if (!Detail::InvokeRawFnUnderSeh(cppRunner, &ctx, sehCode))
		{
			trace.sehExceptionCode = sehCode;
			trace.earlyExit = true;
			trace.teardownVerified = false;
		}
#else
		cppRunner(&ctx);
#endif
	}

	inline OracleVerdict EvaluateOracle1LegSafetyAndTeardown(const Oracle1LegTrace& trace)
	{
		const std::string deriv =
			"Rule 1: required exceptions=0, SEH=0, UAF=0, leakedBufferRefs=0, stage==TeardownVerified, "
			"stopAndDestroyMs <= kAheadCeiling(6) * 500ms = 3000.0ms";

		if (trace.sehExceptionCode != 0u)
		{
			std::ostringstream os;
			os << "Oracle 1 [" << trace.legName << "]: structured SEH hardware fault 0x"
			   << std::hex << std::uppercase << trace.sehExceptionCode << std::dec
			   << " at stage " << LegLifecycleStageName(trace.stageReached);
			return Detail::MakeFail(1, "SEH_HARDWARE_FAULT", os.str(), deriv);
		}
		if (trace.caughtCppException || trace.uncaughtExceptionsDelta > 0)
		{
			std::ostringstream os;
			os << "Oracle 1 [" << trace.legName << "]: unhandled C++ exception caught (uncaughtDelta="
			   << trace.uncaughtExceptionsDelta << ", what='" << trace.cppExceptionWhat
			   << "') at stage " << LegLifecycleStageName(trace.stageReached);
			return Detail::MakeFail(1, "UNHANDLED_CPP_EXCEPTION", os.str(), deriv);
		}
		if (trace.sourceBufferUafCount != 0)
		{
			std::ostringstream os;
			os << "Oracle 1 [" << trace.legName << "]: IUnknown source-buffer Use-After-Free detected ("
			   << trace.sourceBufferUafCount << " post-destruction Release calls with aliveMagic != 0x56505642)";
			return Detail::MakeFail(1, "SOURCE_BUFFER_UAF", os.str(), deriv);
		}
		if (trace.liveSourceBufferRefsAtTeardown != 0)
		{
			std::ostringstream os;
			os << "Oracle 1 [" << trace.legName << "]: " << trace.liveSourceBufferRefsAtTeardown
			   << " source-buffer COM references remained retained after renderer Stop()+Destroy()";
			return Detail::MakeFail(1, "RETAINED_SOURCE_BUFFER_REFS", os.str(), deriv);
		}
		if (trace.earlyExit || !trace.teardownVerified || trace.stageReached != LegLifecycleStage::TeardownVerified)
		{
			std::ostringstream os;
			os << "Oracle 1 [" << trace.legName << "]: incomplete leg execution or skipped teardown verification "
			   << "(earlyExit=" << (trace.earlyExit ? 1 : 0)
			   << ", teardownVerified=" << (trace.teardownVerified ? 1 : 0)
			   << ", stageReached=" << LegLifecycleStageName(trace.stageReached) << ")";
			return Detail::MakeFail(1, "INCOMPLETE_LEG_TEARDOWN", os.str(), deriv);
		}
		if (trace.expectedFramesSubmitted > 0 && trace.actualFramesSubmitted < trace.expectedFramesSubmitted)
		{
			std::ostringstream os;
			os << "Oracle 1 [" << trace.legName << "]: leg submitted only " << trace.actualFramesSubmitted
			   << " of " << trace.expectedFramesSubmitted << " expected frames before teardown";
			return Detail::MakeFail(1, "EARLY_FRAME_LOOP_EXIT", os.str(), deriv);
		}
		if (!std::isfinite(trace.stopAndDestroyMs) || trace.stopAndDestroyMs < 0.0 ||
			trace.stopAndDestroyMs > kDerivedMaxTeardownJoinMs)
		{
			std::ostringstream os;
			os << std::fixed << std::setprecision(2)
			   << "Oracle 1 [" << trace.legName << "]: Stop()+Destroy() took " << trace.stopAndDestroyMs
			   << " ms, exceeding derived ceiling " << kDerivedMaxTeardownJoinMs << " ms";
			return Detail::MakeFail(1, "TEARDOWN_JOIN_TIMEOUT", os.str(), deriv);
		}
		return Detail::MakePass(1,
			"Oracle 1 [" + trace.legName + "]: 0 crashes/SEH/exceptions/UAF, complete teardown verified",
			deriv);
	}

	// =========================================================================
	// ORACLE 2 — Zero GpuScratchShortage Leaks & Scratch-Arena Balance
	// =========================================================================
	// Rule 1 & Rule 4 Derivations:
	//   - Production ScratchArena (ScratchArena.h) reserves pooled textures once per ArenaPlan; scopes run
	//     sequentially (BeginScope / EndScope), resetting per-slice usage to 0 at scope exit, and Release()
	//     destroys all pooled handles (ReservedBytes() == 0).
	//   - Production TD v2 (TdV2StandIns.h:137) surfaces any null ScratchArena::Acquire as
	//     TdV2::StandInKind::GpuScratchShortage ("td.gpu.scratch_shortage"), and ScratchArena::FrameDecision()
	//     engages FallbackCatalog id "scratch_arena".
	//   - Therefore, across every valid-budget leg:
	//       gpuScratchShortageDelta == 0, standInGpuScratchShortageActive == false,
	//       scratchArenaFallbackEngaged == false, exhaustedDelta == 0, shedDelta == 0,
	//       outsideScopeDelta == 0, crossThreadDelta == 0, nestedScopesDelta == 0, createFailuresDelta == 0,
	//       openScopesAtBoundary == 0, acquireCount == releaseCount, inUseBytesAtBoundary == 0,
	//       and (when full/paused teardown release ran) reservedBytesAfterRelease == 0.
	//   - After an intentional overload/under-budget fault leg that triggers GpuScratchShortage (which MUST
	//     be visibly observed on the overload leg per Rule 4), the immediately subsequent valid-budget leg
	//     MUST recover to 0 new shortages, 0 active shortage stand-ins/fallbacks, and 0 retained inUseBytes.
	struct Oracle2ScratchSnapshot
	{
		std::string legName = "unnamed-leg";
		bool intentionalOverloadLeg = false;

		// TdV2::StandInKind::GpuScratchShortage ("td.gpu.scratch_shortage") & FallbackCatalog "scratch_arena"
		uint64_t gpuScratchShortageCount = 0;
		bool standInGpuScratchShortageActive = false;
		bool scratchArenaFallbackEngaged = false;

		// VpSkeleton::ScratchArena monotonic counter deltas across this leg
		uint64_t arenaExhaustedDelta = 0;
		uint64_t arenaShedDelta = 0;
		uint64_t arenaOutsideScopeDelta = 0;
		uint64_t arenaCrossThreadDelta = 0;
		uint64_t arenaNestedScopesDelta = 0;
		uint32_t arenaCreateFailuresDelta = 0;

		// Scope & byte accounting at leg teardown / paused-teardown boundary
		uint64_t scopeAcquireCount = 0;
		uint64_t scopeReleaseCount = 0;
		uint32_t openScopesAtBoundary = 0;
		uint64_t inUseBytesAtBoundary = 0;
		bool expectPoolReleasedAtBoundary = true; // true on Stop()+Destroy(), pipeline_slots_off, or temporal_detail=off
		uint64_t reservedBytesAtBoundary = 0;
	};

	// Template adapter populating Oracle2ScratchSnapshot directly from any VpSkeleton::ScratchArena<TexBackend>
	// instance (plus optional TdV2::StandInRegistry) without coupling this header to a specific GPU backend.
	template <class ScratchArenaT>
	inline Oracle2ScratchSnapshot CaptureScratchArenaSnapshot(
		const std::string& legName,
		const ScratchArenaT& arena,
		uint64_t shortageCount,
		bool standInShortageActive,
		uint64_t scopeAcquires,
		uint64_t scopeReleases,
		uint32_t openScopes,
		uint64_t inUseBytes,
		bool expectPoolReleased)
	{
		Oracle2ScratchSnapshot s;
		s.legName = legName;
		s.gpuScratchShortageCount = shortageCount;
		s.standInGpuScratchShortageActive = standInShortageActive;
		s.scratchArenaFallbackEngaged = arena.FrameDecision().engaged;
		s.arenaExhaustedDelta = arena.Exhausted();
		s.arenaShedDelta = arena.Shed();
		s.arenaOutsideScopeDelta = arena.OutsideScopeAcquires();
		s.arenaCrossThreadDelta = arena.CrossThreadAcquires();
		s.arenaNestedScopesDelta = arena.NestedScopes();
		s.arenaCreateFailuresDelta = arena.CreateFailures();
		s.scopeAcquireCount = scopeAcquires;
		s.scopeReleaseCount = scopeReleases;
		s.openScopesAtBoundary = openScopes;
		s.inUseBytesAtBoundary = inUseBytes;
		s.expectPoolReleasedAtBoundary = expectPoolReleased;
		s.reservedBytesAtBoundary = arena.ReservedBytes();
		return s;
	}

	inline OracleVerdict EvaluateOracle2ScratchShortageAndBalance(const Oracle2ScratchSnapshot& snap)
	{
		const std::string deriv =
			std::string("Rule 1 & 4: ScratchArena contract (ScratchArena.h) + ") +
			TdV2::MetaOf(TdV2::StandInKind::GpuScratchShortage).catalogKey +
			": valid-budget shortage==0, openScopes==0, acquire==release, inUseBytes==0, releasedPoolBytes==0";

		if (!snap.intentionalOverloadLeg)
		{
			if (snap.gpuScratchShortageCount != 0 || snap.standInGpuScratchShortageActive)
			{
				std::ostringstream os;
				os << "Oracle 2 [" << snap.legName << "]: unexpected GpuScratchShortage ("
				   << TdV2::MetaOf(TdV2::StandInKind::GpuScratchShortage).catalogKey
				   << ") in valid-budget regime: count=" << snap.gpuScratchShortageCount
				   << ", active=" << (snap.standInGpuScratchShortageActive ? 1 : 0);
				return Detail::MakeFail(2, "GPU_SCRATCH_SHORTAGE_IN_VALID_REGIME", os.str(), deriv);
			}
			if (snap.scratchArenaFallbackEngaged || snap.arenaExhaustedDelta != 0 || snap.arenaShedDelta != 0 ||
				snap.arenaCreateFailuresDelta != 0)
			{
				std::ostringstream os;
				os << "Oracle 2 [" << snap.legName << "]: ScratchArena shortage/failure in valid-budget regime "
				   << "(fallbackEngaged=" << (snap.scratchArenaFallbackEngaged ? 1 : 0)
				   << ", exhausted=" << snap.arenaExhaustedDelta
				   << ", shed=" << snap.arenaShedDelta
				   << ", createFailures=" << snap.arenaCreateFailuresDelta << ")";
				return Detail::MakeFail(2, "SCRATCH_ARENA_EXHAUSTED_OR_SHED", os.str(), deriv);
			}
		}
		else
		{
			// Rule 4: an intentional overload leg designed to stress scratch capacity MUST surface the shortage visibly!
			const bool visible = (snap.gpuScratchShortageCount > 0) ||
				snap.standInGpuScratchShortageActive ||
				snap.scratchArenaFallbackEngaged ||
				(snap.arenaExhaustedDelta > 0) ||
				(snap.arenaShedDelta > 0);
			if (!visible)
			{
				return Detail::MakeFail(2, "OVERLOAD_SHORTAGE_NOT_VISIBLE",
					"Oracle 2 [" + snap.legName + "]: intentional overload leg did not visibly engage "
					"GpuScratchShortage or scratch_arena fallback (Rule 4 violation)",
					deriv);
			}
		}

		// Protocol misuse & scope/byte balance invariants hold unconditionally (even across overload legs!).
		if (snap.arenaOutsideScopeDelta != 0 || snap.arenaCrossThreadDelta != 0 || snap.arenaNestedScopesDelta != 0)
		{
			std::ostringstream os;
			os << "Oracle 2 [" << snap.legName << "]: ScratchArena scope/thread protocol violation "
			   << "(outsideScope=" << snap.arenaOutsideScopeDelta
			   << ", crossThread=" << snap.arenaCrossThreadDelta
			   << ", nestedScopes=" << snap.arenaNestedScopesDelta << ")";
			return Detail::MakeFail(2, "SCRATCH_ARENA_PROTOCOL_VIOLATION", os.str(), deriv);
		}
		if (snap.openScopesAtBoundary != 0 || snap.scopeAcquireCount != snap.scopeReleaseCount)
		{
			std::ostringstream os;
			os << "Oracle 2 [" << snap.legName << "]: unbalanced ScratchArena acquire/release at teardown boundary "
			   << "(acquires=" << snap.scopeAcquireCount
			   << ", releases=" << snap.scopeReleaseCount
			   << ", openScopes=" << snap.openScopesAtBoundary << ")";
			return Detail::MakeFail(2, "UNBALANCED_SCRATCH_SCOPES", os.str(), deriv);
		}
		if (snap.inUseBytesAtBoundary != 0)
		{
			std::ostringstream os;
			os << "Oracle 2 [" << snap.legName << "]: retained ScratchArena inUseBytes="
			   << snap.inUseBytesAtBoundary << " B != 0 at leg teardown / paused-teardown";
			return Detail::MakeFail(2, "RETAINED_SCRATCH_IN_USE_BYTES", os.str(), deriv);
		}
		if (snap.expectPoolReleasedAtBoundary && snap.reservedBytesAtBoundary != 0)
		{
			std::ostringstream os;
			os << "Oracle 2 [" << snap.legName << "]: ScratchArena retained reservedBytes="
			   << snap.reservedBytesAtBoundary << " B after full/paused teardown Release()";
			return Detail::MakeFail(2, "UNRELEASED_SCRATCH_POOL_BYTES", os.str(), deriv);
		}

		return Detail::MakePass(2,
			"Oracle 2 [" + snap.legName + "]: 0 scratch shortages/leaks and balanced arena teardown",
			deriv);
	}

	inline OracleVerdict EvaluateOracle2OverloadToSteadyRecovery(
		const Oracle2ScratchSnapshot& overloadLeg,
		const Oracle2ScratchSnapshot& subsequentSteadyLeg)
	{
		Oracle2ScratchSnapshot taggedOverload = overloadLeg;
		taggedOverload.intentionalOverloadLeg = true;
		const OracleVerdict vOver = EvaluateOracle2ScratchShortageAndBalance(taggedOverload);
		if (!vOver.passed)
			return vOver;

		Oracle2ScratchSnapshot taggedSteady = subsequentSteadyLeg;
		taggedSteady.intentionalOverloadLeg = false;
		const OracleVerdict vSteady = EvaluateOracle2ScratchShortageAndBalance(taggedSteady);
		if (!vSteady.passed)
		{
			return Detail::MakeFail(2, "UNRECOVERED_SCRATCH_SHORTAGE_AFTER_OVERLOAD",
				"Oracle 2 [Overload->Steady recovery '" + overloadLeg.legName + "' -> '" +
				subsequentSteadyLeg.legName + "']: failed immediate recovery on steady leg -> " + vSteady.message,
				vSteady.derivationSummary);
		}
		return Detail::MakePass(2,
			"Oracle 2: overload shortage visibly engaged on '" + overloadLeg.legName +
			"' and recovered immediately to 0 shortages & 0 retained bytes on '" + subsequentSteadyLeg.legName + "'",
			vSteady.derivationSummary);
	}

	// =========================================================================
	// ORACLE 3 — Bounded VRAM Growth (4 GB RTX 3050 Ti Safe)
	// =========================================================================
	// Rule 1 Physical & Contract Derivations:
	//   1. Source plane bytes per frame at raster (W, H):
	//      - 4:2:0 10/16-bit (P010): W*H*2 (R16 Y) + (W/2)*(H/2)*4 (RG16 UV) = 3 * W * H bytes
	//        (at 4K 3840x2160: 24,883,200 B = 23.730 MiB).
	//      - 4:2:2 10/16-bit (P210): W*H*2 + (W/2)*H*4 = 4 * W * H bytes (at 4K: 33,177,600 B = 31.641 MiB).
	//      - 4:4:4 / RGB 16F (RGBA16F): W*H*8 bytes (at 4K: 66,355,200 B = 63.281 MiB).
	//      - Full float32 FBO (RGBA32F, fbo_float32=on / Stage-4 bridge): W*H*16 bytes (at 4K: 132,710,400 B = 126.5625 MiB).
	//   2. Physical working-set geometry ceiling (DeriveVramWorkingSetBudget):
	//      - Raw source/upload ring: `sourceRingSlots` x `sourceFrameBytes` (default 16-slot soak/capture ring).
	//      - Main libplacebo FBO chain: 3 x full-res FBOs (RGBA32F when fbo_float32 active, else RGBA16F).
	//      - Swapchain + render-ahead backbuffers: (DelayBudget::kDesignDepth = 4) x targetW * targetH * 8 B (RGBA16F/R10A2).
	//      - TD v2 + Skeleton live carry/split/scratch pools:
	//        6 x full-res RGBA16F-equivalent surfaces (TdV2Config.h SC-06/SC-14b disables the 6-slot 4K bandRing_
	//        at >=3840x2160 to save 237.30 MiB on 4 GB cards!).
	//      - Fixed D3D11/DXGI/3D-LUT/NVOF context overhead:
	//        4 x kWddmSegmentBlockBytes (4 x 64 MiB = 256.0 MiB, covering 2x 65^3 RGBA32F 3D LUTs [8.38 MiB],
	//        D3D11 command buffers, shader bytecode heaps, and NVOF optical-flow context).
	//   3. 4 GB RTX 3050 Ti WDDM & VramGovernor ceilings:
	//      - WDDM local budget B_wddm = 3584.0 MiB (kRtx3050TiWddmLocalBudgetBytes).
	//      - EarlyUploadPolicy::ReserveBytes(B_wddm) = 256.0 MiB -> Safe usable ceiling = 3584.0 - 256.0 = 3328.0 MiB
	//        (strictly below EarlyUploadPolicy::kPressureCeilingShare * 3584.0 = 3404.8 MiB emergency trip!).
	//      - VpSkeleton::kHeadroomMax (0.90, CardProfile.h:98) * B_wddm = 3225.6 MiB;
	//        VpSkeleton::kHeadroomStart (0.80, CardProfile.h:99) * B_wddm = 2867.2 MiB.
	//   4. Mid-stream transition transient & steady-state monotonic leak bounds:
	//      - Transition transient rebuild allowance above post-warmup baseline:
	//        1x active FBO + 2x source planes + 1x kWddmSegmentBlockBytes (64 MiB) driver allocator slack.
	//      - Quiescent net retained drift across N full transition cycles (Live/Rebuild/LUT/slots_off/device-recreate):
	//        <= 2 x kD3d11HeapAlignmentBytes = 8.0 MiB (two 4 MiB D3D11 placed-heap alignment quanta).
	//      - Endurance OLS linear slope bound (>= 3000 steady frames):
	//        <= 0.005 MiB / 100 frames (VirtualHdmiSoakInvariants.h:2127: catches 4 KiB/frame slow leaks by >75x
	//        while rejecting +-64 KiB WDDM page jitter).
	//      - Short-run transition OLS slope bound (< 3000 steady frames, span S >= 60 frames):
	//        <= (2 * kD3d11HeapAlignmentBytes in MiB) * (100.0 / S) = 800.0 / S MiB/100f, paired with a strict
	//        monotonic step-ratchet detector rejecting rising steps (> 1.0 MiB = 16 x 64 KiB WDDM pages) on >= 75%
	//        of consecutive steady transition checkpoints (when >= 4 rising steps occur).
	constexpr double kEnduranceOlsVramSlopeBoundMiBPer100f = 0.005;
	constexpr int kEnduranceMinSteadyFrameSpan = 3000;
	constexpr double kRisingStepHysteresisMiB =
		static_cast<double>(16ULL * kWddmPageQuantumBytes) / static_cast<double>(kBytesPerMiB); // 1.0 MiB

	enum class VramTransitionKind : uint8_t
	{
		Warmup = 0,
		SteadyLive = 1,
		RendererRebuild = 2,
		LutHotReload = 3,
		PipelineSlotsOffToggle = 4,
		DeviceRecreate = 5,
		PostCycleQuiescent = 6
	};

	struct VramTelemetrySample
	{
		int frameIndex = 0;
		double vramMiB = 0.0;
		bool readable = false; // Fail-closed default: caller must explicitly mark hardware/DXGI read succeeded
		VramTransitionKind phase = VramTransitionKind::SteadyLive;
	};

	struct DerivedVramBudget
	{
		uint64_t sourceFrameBytes = 0;
		uint64_t fboFrameBytes = 0;
		uint64_t geometricWorkingSetBytes = 0;
		uint64_t wddmSafeCeilingBytes = 0;
		uint64_t governorMaxHeadroomBytes = 0;
		uint64_t effectiveHardCeilingBytes = 0;
		double effectiveHardCeilingMiB = 0.0;
		double transientRebuildAllowanceMiB = 0.0;
		double maxRetainedQuiescentDriftMiB = 0.0;
		std::string derivation;
	};

	struct VramWorkloadGeometry
	{
		uint32_t sourceWidth = kUhd4kWidth;
		uint32_t sourceHeight = kUhd4kHeight;
		uint32_t targetWidth = kUhd4kWidth;
		uint32_t targetHeight = kUhd4kHeight;
		uint32_t sourceBytesPerPixelNumerator = 3u; // P010 4:2:0 = 3 B/px; P210 4:2:2 = 4 B/px; RGBA16F = 8 B/px
		uint32_t sourceRingSlots = 16u;             // RunSoakLeg ringCount (VirtualHdmiSoakCommon.h:2060)
		bool fboFloat32Active = true;               // fbo_float32=on/auto -> 16 B/px RGBA32F FBOs, else 8 B/px RGBA16F
		bool temporalDetailActive = true;
		uint64_t adapterWddmBudgetBytes = kRtx3050TiWddmLocalBudgetBytes;
	};

	inline DerivedVramBudget DeriveRtx3050TiVramBudget(const VramWorkloadGeometry& g)
	{
		DerivedVramBudget b;
		const uint64_t srcPixels = static_cast<uint64_t>(g.sourceWidth) * static_cast<uint64_t>(g.sourceHeight);
		const uint64_t dstPixels = static_cast<uint64_t>(g.targetWidth) * static_cast<uint64_t>(g.targetHeight);
		const uint64_t fboBpp = g.fboFloat32Active ? kBytesPerPixelRgba32f : kBytesPerPixelRgba16f;

		b.sourceFrameBytes = srcPixels * static_cast<uint64_t>((std::max)(1u, g.sourceBytesPerPixelNumerator));
		b.fboFrameBytes = dstPixels * fboBpp;

		const uint64_t ringBytes = static_cast<uint64_t>((std::max)(1u, g.sourceRingSlots)) * b.sourceFrameBytes;
		const uint64_t fboChainBytes = 3ULL * b.fboFrameBytes;
		const uint64_t swapchainBytes =
			static_cast<uint64_t>(DelayBudget::kDesignDepth) * dstPixels * kBytesPerPixelRgba16f;
		const uint64_t tdAndSkeletonBytes = g.temporalDetailActive
			? (6ULL * srcPixels * kBytesPerPixelRgba16f)
			: (2ULL * srcPixels * kBytesPerPixelRgba16f);
		const uint64_t fixedDriverAndLutBytes = 4ULL * kWddmSegmentBlockBytes; // 4 x 64 MiB = 256 MiB

		b.geometricWorkingSetBytes =
			ringBytes + fboChainBytes + swapchainBytes + tdAndSkeletonBytes + fixedDriverAndLutBytes;

		const uint64_t wddmBudget = g.adapterWddmBudgetBytes > 0 ? g.adapterWddmBudgetBytes : kRtx3050TiWddmLocalBudgetBytes;
		const uint64_t reserveBytes = EarlyUploadPolicy::ReserveBytes(wddmBudget); // 256 MiB on 3584 MiB
		b.wddmSafeCeilingBytes = wddmBudget > reserveBytes ? (wddmBudget - reserveBytes) : 0ULL; // 3328 MiB on 4 GB card
		b.governorMaxHeadroomBytes = static_cast<uint64_t>(static_cast<double>(wddmBudget) * VpSkeleton::kHeadroomMax); // 3225.6 MiB

		// Effective hard ceiling on 4 GB RTX 3050 Ti: strictly bounded by BOTH the Governor max-headroom budget
		// (3225.6 MiB) and WDDM safe ceiling (3328.0 MiB), and tightened to the derived working-set geometry
		// (+ 2 x 64 MiB WDDM segment blocks for transient OS/DXGI residency) when running smaller rasters.
		const uint64_t geometricCeiling = b.geometricWorkingSetBytes + 2ULL * kWddmSegmentBlockBytes;
		b.effectiveHardCeilingBytes = (std::min)(b.wddmSafeCeilingBytes,
			(std::min)(b.governorMaxHeadroomBytes, (std::max)(geometricCeiling, uint64_t{ 8 } * kWddmSegmentBlockBytes)));
		b.effectiveHardCeilingMiB = static_cast<double>(b.effectiveHardCeilingBytes) / static_cast<double>(kBytesPerMiB);

		const uint64_t transientBytes = b.fboFrameBytes + 2ULL * b.sourceFrameBytes + kWddmSegmentBlockBytes;
		b.transientRebuildAllowanceMiB = static_cast<double>(transientBytes) / static_cast<double>(kBytesPerMiB);
		b.maxRetainedQuiescentDriftMiB =
			static_cast<double>(2ULL * kD3d11HeapAlignmentBytes) / static_cast<double>(kBytesPerMiB); // 8.0 MiB

		std::ostringstream os;
		os << std::fixed << std::setprecision(2)
		   << "Rule 1 VRAM budget (" << g.sourceWidth << "x" << g.sourceHeight
		   << "->" << g.targetWidth << "x" << g.targetHeight
		   << ", fbo=" << (g.fboFloat32Active ? "RGBA32F" : "RGBA16F") << "): workingSet="
		   << (static_cast<double>(b.geometricWorkingSetBytes) / static_cast<double>(kBytesPerMiB))
		   << " MiB, governorMax=" << (static_cast<double>(b.governorMaxHeadroomBytes) / static_cast<double>(kBytesPerMiB))
		   << " MiB, wddmSafe=" << (static_cast<double>(b.wddmSafeCeilingBytes) / static_cast<double>(kBytesPerMiB))
		   << " MiB => ceiling=" << b.effectiveHardCeilingMiB
		   << " MiB, transientAllowance=" << b.transientRebuildAllowanceMiB
		   << " MiB, maxQuiescentDrift=" << b.maxRetainedQuiescentDriftMiB << " MiB";
		b.derivation = os.str();
		return b;
	}

	struct Oracle3VramTrace
	{
		std::string traceName = "unnamed-vram-trace";
		bool hardwareRequired = true; // true on RTX 3050 Ti / GpuHardware; false ONLY on software WARP when local segment == 0
		int warmupEndFrame = 10;      // Samples with frameIndex < warmupEndFrame belong to initial shader-cache/ring warmup epoch
		size_t minSteadySamples = 3u;
		VramWorkloadGeometry geometry{};
		std::vector<VramTelemetrySample> samples;
	};

	inline OracleVerdict EvaluateOracle3BoundedVramGrowth(const Oracle3VramTrace& trace)
	{
		const DerivedVramBudget budget = DeriveRtx3050TiVramBudget(trace.geometry);
		if (trace.samples.empty())
		{
			return Detail::MakeFail(3, "VRAM_TELEMETRY_EMPTY",
				"Oracle 3 [" + trace.traceName + "]: zero VRAM telemetry samples recorded (fail closed)",
				budget.derivation);
		}

		// On GPU hardware (hardwareRequired == true), enforce geometry-derived effectiveHardCeilingMiB;
		// on CPU software WARP (hardwareRequired == false), telemetry measures process PrivateBytes
		// (testhost + libplacebo + WARP JIT), so enforce the 3225.60 MiB VramGovernor hard ceiling from frame 0
		// while keeping postWarmupBaseline + transientRebuildAllowance, OLS slope, and <= 8.0 MiB quiescent drift strict.
		const double effectiveTraceHardCeilingMiB = trace.hardwareRequired
			? budget.effectiveHardCeilingMiB
			: (static_cast<double>(budget.governorMaxHeadroomBytes) / static_cast<double>(kBytesPerMiB));

		std::vector<double> steadyFrames;
		std::vector<double> steadyMiB;
		std::vector<double> quiescentMiB;
		for (size_t i = 0; i < trace.samples.size(); ++i)
		{
			const VramTelemetrySample& s = trace.samples[i];
			if (!s.readable || !std::isfinite(s.vramMiB) || s.vramMiB < 0.0)
			{
				std::ostringstream os;
				os << "Oracle 3 [" << trace.traceName << "]: unreadable, negative, or NaN/Inf VRAM counter at sample #"
				   << i << " (frame=" << s.frameIndex << ", readable=" << (s.readable ? 1 : 0)
				   << ", vramMiB=" << s.vramMiB << ") — failing closed";
				return Detail::MakeFail(3, "VRAM_TELEMETRY_UNREADABLE_OR_NAN", os.str(), budget.derivation);
			}
			if (s.vramMiB <= 0.0)
			{
				std::ostringstream os;
				os << "Oracle 3 [" << trace.traceName << "]: zero-spoofed VRAM/PrivateBytes reading (0.0 MiB) at sample #"
				   << i << " (frame=" << s.frameIndex << ", hardwareRequired=" << (trace.hardwareRequired ? 1 : 0)
				   << ") — failing closed";
				return Detail::MakeFail(3, "VRAM_TELEMETRY_ZERO_SPOOFED", os.str(), budget.derivation);
			}
			// Enforce hard physical 4 GB RTX 3050 Ti ceiling across ALL frames from frame 0 (including Warmup/reconfigure).
			if (s.vramMiB > effectiveTraceHardCeilingMiB)
			{
				std::ostringstream os;
				os << std::fixed << std::setprecision(2)
				   << "Oracle 3 [" << trace.traceName << "]: VRAM " << s.vramMiB
				   << " MiB at frame " << s.frameIndex
				   << " exceeded 4 GB RTX 3050 Ti hard physical ceiling " << effectiveTraceHardCeilingMiB << " MiB";
				return Detail::MakeFail(3, "STEADY_VRAM_CEILING_EXCEEDED", os.str(), budget.derivation);
			}

			if (s.frameIndex >= trace.warmupEndFrame && s.phase != VramTransitionKind::Warmup)
			{
				steadyFrames.push_back(static_cast<double>(s.frameIndex));
				steadyMiB.push_back(s.vramMiB);
				if (s.phase == VramTransitionKind::PostCycleQuiescent)
					quiescentMiB.push_back(s.vramMiB);
			}
		}

		if (steadyMiB.size() < trace.minSteadySamples)
		{
			std::ostringstream os;
			os << "Oracle 3 [" << trace.traceName << "]: only " << steadyMiB.size()
			   << " steady-state VRAM samples after warmupEndFrame=" << trace.warmupEndFrame
			   << " (need >= " << trace.minSteadySamples << "; fail closed)";
			return Detail::MakeFail(3, "TOO_FEW_STEADY_VRAM_SAMPLES", os.str(), budget.derivation);
		}

		const double postWarmupBaselineMiB = steadyMiB.front();
		const double dynamicSteadyCeilingMiB = (std::min)(
			effectiveTraceHardCeilingMiB,
			postWarmupBaselineMiB + budget.transientRebuildAllowanceMiB);

		for (size_t i = 0; i < steadyMiB.size(); ++i)
		{
			if (steadyMiB[i] > effectiveTraceHardCeilingMiB || steadyMiB[i] > dynamicSteadyCeilingMiB)
			{
				std::ostringstream os;
				os << std::fixed << std::setprecision(2)
				   << "Oracle 3 [" << trace.traceName << "]: steady-state VRAM " << steadyMiB[i]
				   << " MiB at frame " << static_cast<int>(steadyFrames[i])
				   << " exceeded 4 GB RTX 3050 Ti derived ceiling " << dynamicSteadyCeilingMiB
				   << " MiB (hardBudget=" << effectiveTraceHardCeilingMiB
				   << " MiB, postWarmupBase=" << postWarmupBaselineMiB << " MiB)";
				return Detail::MakeFail(3, "STEADY_VRAM_CEILING_EXCEEDED", os.str(), budget.derivation);
			}
		}

		// Quiescent cycle-to-cycle retained drift guard (catches per-rebuild/per-LUT/per-recreate leaks).
		if (quiescentMiB.size() >= 2u)
		{
			const double netQuiescentDrift = quiescentMiB.back() - quiescentMiB.front();
			if (netQuiescentDrift > budget.maxRetainedQuiescentDriftMiB)
			{
				std::ostringstream os;
				os << std::fixed << std::setprecision(2)
				   << "Oracle 3 [" << trace.traceName << "]: retained post-transition quiescent VRAM grew by +"
				   << netQuiescentDrift << " MiB (" << quiescentMiB.front() << " -> " << quiescentMiB.back()
				   << " MiB), exceeding 2x4MiB D3D11 heap quantum bound (" << budget.maxRetainedQuiescentDriftMiB << " MiB)";
				return Detail::MakeFail(3, "QUIESCENT_VRAM_RETAINED_LEAK", os.str(), budget.derivation);
			}
		}

		// Monotonic step-ratchet & OLS linear-regression drift guard across steady-state samples.
		const double frameSpan = steadyFrames.back() - steadyFrames.front();
		const double olsSlope = SoakInvariants::ComputeOlsSlopePer100Frames(steadyFrames, steadyMiB);
		const int risingSteps = SoakInvariants::CountRisingSteps(steadyMiB, kRisingStepHysteresisMiB);
		const size_t intervals = steadyMiB.size() - 1u;

		if (frameSpan >= static_cast<double>(kEnduranceMinSteadyFrameSpan))
		{
			if (olsSlope > kEnduranceOlsVramSlopeBoundMiBPer100f)
			{
				std::ostringstream os;
				os << std::fixed << std::setprecision(5)
				   << "Oracle 3 [" << trace.traceName << "]: steady-state endurance VRAM OLS leak slope +"
				   << olsSlope << " MiB/100f exceeded derived bound " << kEnduranceOlsVramSlopeBoundMiBPer100f
				   << " MiB/100f over " << static_cast<int>(frameSpan) << " frames";
				return Detail::MakeFail(3, "ENDURANCE_VRAM_OLS_LEAK", os.str(), budget.derivation);
			}
		}
		else if (frameSpan > 0.0)
		{
			const double shortSpanSlopeBound = (budget.maxRetainedQuiescentDriftMiB * 100.0) / frameSpan;
			const bool monotonicRatchet = (intervals >= 4u) && (static_cast<size_t>(risingSteps) * 4u >= intervals * 3u) &&
				((steadyMiB.back() - steadyMiB.front()) > static_cast<double>(kD3d11HeapAlignmentBytes) / static_cast<double>(kBytesPerMiB));
			if (olsSlope > shortSpanSlopeBound || monotonicRatchet)
			{
				std::ostringstream os;
				os << std::fixed << std::setprecision(4)
				   << "Oracle 3 [" << trace.traceName << "]: monotonic steady-state VRAM drift detected "
				   << "(olsSlope=+" << olsSlope << " MiB/100f vs bound " << shortSpanSlopeBound
				   << ", risingSteps=" << risingSteps << "/" << intervals
				   << ", netDelta=+" << (steadyMiB.back() - steadyMiB.front()) << " MiB)";
				return Detail::MakeFail(3, "MONOTONIC_STEADY_VRAM_DRIFT", os.str(), budget.derivation);
			}
		}

		std::ostringstream ok;
		ok << std::fixed << std::setprecision(2)
		   << "Oracle 3 [" << trace.traceName << "]: steady VRAM bounded (" << postWarmupBaselineMiB
		   << ".." << *std::max_element(steadyMiB.begin(), steadyMiB.end())
		   << " MiB <= " << dynamicSteadyCeilingMiB << " MiB, OLS=" << std::setprecision(5) << olsSlope << " MiB/100f)";
		return Detail::MakePass(3, ok.str(), budget.derivation);
	}

	// =========================================================================
	// ORACLE 4 — Zero NaN / Inf Pixel Leakage & Black-Bar / Active-Crop Spill
	// =========================================================================
	// Rule 1 IEEE-754 & ITU-R Signal Derivations:
	//   1. Exact IEEE-754 bit-level non-finite detection (immune to -ffast-math / /fp:fast):
	//      - Binary32 (FP32, fbo_float32 / Stage-4 TD float bridges):
	//        sign = bit 31, biased exponent = bits [30:23] (mask 0x7F800000u), significand = bits [22:0] (mask 0x007FFFFFu).
	//        Exponent == 0xFF (0x7F800000u): significand == 0 => +-Inf; significand != 0 => qNaN / sNaN.
	//      - Binary16 (FP16 half-float, RGBA16F / RG16F / R16F textures):
	//        sign = bit 15, biased exponent = bits [14:10] (mask 0x7C00u), significand = bits [9:0] (mask 0x03FFu).
	//        Exponent == 0x1F (0x7C00u): significand == 0 => +-Inf; significand != 0 => FP16 qNaN / sNaN.
	//   2. Exact ITU-R BT.709 / BT.2020 / SMPTE ST 2084 black-bar reference level:
	//      - Full-range integer [0 .. 2^B - 1]: reference black code = 0 (0.0f in linear/normalized float).
	//      - Studio limited-range integer (ITU-R BT.2020 Table 5): reference black code = 16 << (B - 8)
	//        (16 at 8-bit, 64 at 10-bit = SoakInvariants::kLimitedBlack10, 256 at 12-bit).
	//      - Tolerance for bad pixels: strictly 0 non-finite pixels AND strictly 0 crop/bar spill pixels!
	constexpr uint32_t kFp32ExponentMask = 0x7F800000u;
	constexpr uint32_t kFp32MantissaMask = 0x007FFFFFu;
	constexpr uint16_t kFp16ExponentMask = 0x7C00u;
	constexpr uint16_t kFp16MantissaMask = 0x03FFu;
	constexpr uint16_t kFp16SignMask = 0x8000u;

	inline bool IsFp32BitsNan(uint32_t bits) noexcept
	{
		return (bits & kFp32ExponentMask) == kFp32ExponentMask && (bits & kFp32MantissaMask) != 0u;
	}

	inline bool IsFp32BitsInf(uint32_t bits) noexcept
	{
		return (bits & kFp32ExponentMask) == kFp32ExponentMask && (bits & kFp32MantissaMask) == 0u;
	}

	inline uint32_t FloatToRawBits32(float v) noexcept
	{
		uint32_t bits = 0u;
		std::memcpy(&bits, &v, sizeof(uint32_t));
		return bits;
	}

	inline bool IsFp16BitsNan(uint16_t bits) noexcept
	{
		return (bits & kFp16ExponentMask) == kFp16ExponentMask && (bits & kFp16MantissaMask) != 0u;
	}

	inline bool IsFp16BitsInf(uint16_t bits) noexcept
	{
		return (bits & kFp16ExponentMask) == kFp16ExponentMask && (bits & kFp16MantissaMask) == 0u;
	}

	// Exact IEEE-754 binary16 -> binary32 value decoder for finite half-floats (handles subnormals, +-0, normals).
	inline double DecodeFiniteFp16ToDouble(uint16_t bits) noexcept
	{
		const double sign = (bits & kFp16SignMask) ? -1.0 : 1.0;
		const uint16_t exp = static_cast<uint16_t>((bits & kFp16ExponentMask) >> 10);
		const uint16_t mant = static_cast<uint16_t>(bits & kFp16MantissaMask);
		if (exp == 0u)
		{
			if (mant == 0u)
				return 0.0;
			// Subnormal: (-1)^s * 2^-14 * (mant / 1024)
			return sign * std::ldexp(static_cast<double>(mant) / 1024.0, -14);
		}
		if (exp == 31u)
			return sign * std::numeric_limits<double>::infinity();
		// Normal: (-1)^s * 2^(exp - 15) * (1 + mant / 1024)
		return sign * std::ldexp(1.0 + static_cast<double>(mant) / 1024.0, static_cast<int>(exp) - 15);
	}

	// Encodes a finite float in [-65504, +65504] to IEEE-754 binary16 bits (for deterministic test construction).
	inline uint16_t EncodeFloatToFp16Bits(float value) noexcept
	{
		const uint32_t fbits = FloatToRawBits32(value);
		const uint16_t sign = static_cast<uint16_t>((fbits >> 16) & 0x8000u);
		if (IsFp32BitsNan(fbits))
			return static_cast<uint16_t>(sign | kFp16ExponentMask | 0x0200u);
		if (IsFp32BitsInf(fbits))
			return static_cast<uint16_t>(sign | kFp16ExponentMask);
		const int exp32 = static_cast<int>((fbits >> 23) & 0xFFu) - 127;
		const uint32_t mant32 = fbits & kFp32MantissaMask;
		if (exp32 > 15)
			return static_cast<uint16_t>(sign | kFp16ExponentMask);
		if (exp32 < -24)
			return sign;
		if (exp32 < -14)
		{
			const uint32_t fullMant = mant32 | 0x00800000u;
			const int shift = -14 - exp32 + 13;
			return static_cast<uint16_t>(sign | (fullMant >> shift));
		}
		const uint16_t exp16 = static_cast<uint16_t>((exp32 + 15) << 10);
		const uint16_t mant16 = static_cast<uint16_t>(mant32 >> 13);
		return static_cast<uint16_t>(sign | exp16 | mant16);
	}

	enum class SignalTransferDomain : uint8_t
	{
		Sdr8Bit = 0,
		Sdr10Bit = 1,
		Hdr10Pq = 2,
		Hlg = 3,
		DolbyVision = 4,
		Float16Bridge = 5, // RGBA16F / RG16F / R16F
		Float32Bridge = 6  // RGBA32F fbo_float32 / TD Stage-4 float bridge
	};

	inline const char* SignalTransferDomainName(SignalTransferDomain d) noexcept
	{
		switch (d)
		{
		case SignalTransferDomain::Sdr8Bit: return "SDR_8BIT";
		case SignalTransferDomain::Sdr10Bit: return "SDR_10BIT";
		case SignalTransferDomain::Hdr10Pq: return "HDR10_PQ";
		case SignalTransferDomain::Hlg: return "HLG";
		case SignalTransferDomain::DolbyVision: return "DOLBY_VISION";
		case SignalTransferDomain::Float16Bridge: return "RGBA16F_HALF_FLOAT";
		case SignalTransferDomain::Float32Bridge: return "FBO_FLOAT32_BRIDGE";
		}
		return "UNKNOWN";
	}

	inline uint16_t DeriveReferenceBlackCodeInt(int bitDepth, bool studioLimitedRange) noexcept
	{
		if (!studioLimitedRange || bitDepth < 8)
			return 0u;
		return static_cast<uint16_t>(16u << (bitDepth - 8));
	}

	struct CropBarMaskPolicy
	{
		bool checkActiveCropBars = false;
		SoakInvariants::RectInt activeRect{}; // Active picture bounds [x0, x1) x [y0, y1); outside = masked black bar
		bool studioLimitedRange = false;      // false = full-range black 0 / 0.0f; true = studio black (16 << (bits-8))
		int integerBitDepth = 10;             // 8, 10, or 12 for integer captures
		uint16_t allowedIntegerBarLsb = 0u;   // 0 = strict masked/blanked exact black; >0 only if unblanked post-dither LSB
		double referenceBlackFloat = 0.0;     // 0.0 for linear/full-range float bridges (or 64/1023 for studio-coded float)
		double allowedFloatBarEpsilon = 0.0;  // 0.0 = strict exact zero spill on masked float bridges
	};

	struct PixelIntegrityStats
	{
		size_t totalPixelsInspected = 0;
		size_t barPixelsInspected = 0;
		size_t nanPixels = 0;
		size_t infPixels = 0;
		size_t outOfDomainPixels = 0;
		size_t barSpillPixels = 0;
		int firstBadX = -1;
		int firstBadY = -1;
		int firstBadChannel = -1;
		std::string firstBadDetail;
	};

	namespace Detail
	{
		inline bool IsInsideRect(int x, int y, const SoakInvariants::RectInt& r) noexcept
		{
			return x >= r.x0 && x < r.x1 && y >= r.y0 && y < r.y1;
		}
	}

	// 4A. Inspects FP32 buffers (fbo_float32 / TD Stage-4 float bridges, 1..4 channels, e.g. RGBA32F).
	// Note: for 4-channel RGBA surfaces, alpha (c == 3) is still checked for NaN/Inf, while RGB (c < 3)
	// is additionally checked against black-bar spill outside activeRect.
	inline OracleVerdict EvaluateOracle4Float32Frame(
		const std::string& frameLabel,
		const float* pixels,
		int width,
		int height,
		int channels,
		const CropBarMaskPolicy& cropPolicy,
		SignalTransferDomain domain = SignalTransferDomain::Float32Bridge,
		PixelIntegrityStats* outStats = nullptr)
	{
		const std::string deriv =
			"Rule 1: IEEE-754 binary32 (expMask=0x7F800000, mantMask=0x007FFFFF): maxAllowedNaN=0, maxAllowedInf=0, maxAllowedBarSpill=0";
		PixelIntegrityStats st;
		if (!pixels || width <= 0 || height <= 0 || channels <= 0 || channels > 4)
		{
			if (outStats) *outStats = st;
			return Detail::MakeFail(4, "INVALID_FP32_FRAME_BUFFER",
				"Oracle 4 [" + frameLabel + "]: null or invalid FP32 buffer dimensions (fail closed)",
				deriv);
		}
		if (cropPolicy.checkActiveCropBars && cropPolicy.activeRect.Empty())
		{
			if (outStats) *outStats = st;
			return Detail::MakeFail(4, "INVALID_ACTIVE_CROP_RECT",
				"Oracle 4 [" + frameLabel + "]: checkActiveCropBars=true with empty activeRect (fail closed)",
				deriv);
		}

		const int colorCh = (std::min)(3, channels);
		for (int y = 0; y < height; ++y)
		{
			for (int x = 0; x < width; ++x)
			{
				++st.totalPixelsInspected;
				const size_t base = (static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x)) *
					static_cast<size_t>(channels);
				bool pixelHasNan = false;
				bool pixelHasInf = false;
				for (int c = 0; c < channels; ++c)
				{
					const uint32_t bits = FloatToRawBits32(pixels[base + static_cast<size_t>(c)]);
					if (IsFp32BitsNan(bits))
					{
						pixelHasNan = true;
						if (st.firstBadX < 0)
						{
							st.firstBadX = x; st.firstBadY = y; st.firstBadChannel = c;
							std::ostringstream d;
							d << "FP32 NaN bits=0x" << std::hex << std::uppercase << bits << std::dec;
							st.firstBadDetail = d.str();
						}
					}
					else if (IsFp32BitsInf(bits))
					{
						pixelHasInf = true;
						if (st.firstBadX < 0)
						{
							st.firstBadX = x; st.firstBadY = y; st.firstBadChannel = c;
							std::ostringstream d;
							d << "FP32 Inf bits=0x" << std::hex << std::uppercase << bits << std::dec;
							st.firstBadDetail = d.str();
						}
					}
				}
				if (pixelHasNan) ++st.nanPixels;
				if (pixelHasInf) ++st.infPixels;

				if (cropPolicy.checkActiveCropBars && !Detail::IsInsideRect(x, y, cropPolicy.activeRect))
				{
					++st.barPixelsInspected;
					if (!pixelHasNan && !pixelHasInf)
					{
						bool spilled = false;
						for (int c = 0; c < colorCh; ++c)
						{
							const double val = static_cast<double>(pixels[base + static_cast<size_t>(c)]);
							if (std::fabs(val - cropPolicy.referenceBlackFloat) > cropPolicy.allowedFloatBarEpsilon)
							{
								spilled = true;
								if (st.firstBadX < 0)
								{
									st.firstBadX = x; st.firstBadY = y; st.firstBadChannel = c;
									std::ostringstream d;
									d << std::fixed << std::setprecision(6)
									  << "FP32 bar spill value=" << val << " != refBlack=" << cropPolicy.referenceBlackFloat;
									st.firstBadDetail = d.str();
								}
								break;
							}
						}
						if (spilled) ++st.barSpillPixels;
					}
				}
			}
		}

		if (outStats) *outStats = st;
		if (st.nanPixels > 0 || st.infPixels > 0)
		{
			std::ostringstream os;
			os << "Oracle 4 [" << frameLabel << ", " << SignalTransferDomainName(domain) << "]: detected "
			   << st.nanPixels << " NaN pixels and " << st.infPixels << " Inf pixels (tolerance=0); first at ("
			   << st.firstBadX << "," << st.firstBadY << ") ch=" << st.firstBadChannel << " [" << st.firstBadDetail << "]";
			return Detail::MakeFail(4, st.nanPixels > 0 ? "FP32_NAN_PIXEL_LEAK" : "FP32_INF_PIXEL_LEAK", os.str(), deriv);
		}
		if (st.barSpillPixels > 0)
		{
			std::ostringstream os;
			os << "Oracle 4 [" << frameLabel << ", " << SignalTransferDomainName(domain) << "]: detected "
			   << st.barSpillPixels << " crop/black-bar spill pixels outside activeRect=["
			   << cropPolicy.activeRect.x0 << "," << cropPolicy.activeRect.y0 << ","
			   << cropPolicy.activeRect.x1 << "," << cropPolicy.activeRect.y1 << "] (tolerance=0); first at ("
			   << st.firstBadX << "," << st.firstBadY << ") ch=" << st.firstBadChannel << " [" << st.firstBadDetail << "]";
			return Detail::MakeFail(4, "FP32_CROP_BAR_SPILL", os.str(), deriv);
		}
		return Detail::MakePass(4,
			"Oracle 4 [" + frameLabel + "]: 0 FP32 NaN/Inf pixels and 0 crop-bar spill pixels",
			deriv);
	}

	// 4B. Inspects IEEE-754 FP16 half-float buffers (RGBA16F / RG16F / R16F raw uint16_t words, 1..4 channels).
	inline OracleVerdict EvaluateOracle4Float16Frame(
		const std::string& frameLabel,
		const uint16_t* halfPixels,
		int width,
		int height,
		int channels,
		const CropBarMaskPolicy& cropPolicy,
		SignalTransferDomain domain = SignalTransferDomain::Float16Bridge,
		PixelIntegrityStats* outStats = nullptr)
	{
		const std::string deriv =
			"Rule 1: IEEE-754 binary16 half-float (expMask=0x7C00, mantMask=0x03FF): maxAllowedNaN=0, maxAllowedInf=0, maxAllowedBarSpill=0";
		PixelIntegrityStats st;
		if (!halfPixels || width <= 0 || height <= 0 || channels <= 0 || channels > 4)
		{
			if (outStats) *outStats = st;
			return Detail::MakeFail(4, "INVALID_FP16_FRAME_BUFFER",
				"Oracle 4 [" + frameLabel + "]: null or invalid FP16 buffer dimensions (fail closed)",
				deriv);
		}
		if (cropPolicy.checkActiveCropBars && cropPolicy.activeRect.Empty())
		{
			if (outStats) *outStats = st;
			return Detail::MakeFail(4, "INVALID_ACTIVE_CROP_RECT",
				"Oracle 4 [" + frameLabel + "]: checkActiveCropBars=true with empty activeRect (fail closed)",
				deriv);
		}

		const int colorCh = (std::min)(3, channels);
		for (int y = 0; y < height; ++y)
		{
			for (int x = 0; x < width; ++x)
			{
				++st.totalPixelsInspected;
				const size_t base = (static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x)) *
					static_cast<size_t>(channels);
				bool pixelHasNan = false;
				bool pixelHasInf = false;
				for (int c = 0; c < channels; ++c)
				{
					const uint16_t bits = halfPixels[base + static_cast<size_t>(c)];
					if (IsFp16BitsNan(bits))
					{
						pixelHasNan = true;
						if (st.firstBadX < 0)
						{
							st.firstBadX = x; st.firstBadY = y; st.firstBadChannel = c;
							std::ostringstream d;
							d << "FP16 NaN bits=0x" << std::hex << std::uppercase << bits << std::dec;
							st.firstBadDetail = d.str();
						}
					}
					else if (IsFp16BitsInf(bits))
					{
						pixelHasInf = true;
						if (st.firstBadX < 0)
						{
							st.firstBadX = x; st.firstBadY = y; st.firstBadChannel = c;
							std::ostringstream d;
							d << "FP16 Inf bits=0x" << std::hex << std::uppercase << bits << std::dec;
							st.firstBadDetail = d.str();
						}
					}
				}
				if (pixelHasNan) ++st.nanPixels;
				if (pixelHasInf) ++st.infPixels;

				if (cropPolicy.checkActiveCropBars && !Detail::IsInsideRect(x, y, cropPolicy.activeRect))
				{
					++st.barPixelsInspected;
					if (!pixelHasNan && !pixelHasInf)
					{
						bool spilled = false;
						for (int c = 0; c < colorCh; ++c)
						{
							const double val = DecodeFiniteFp16ToDouble(halfPixels[base + static_cast<size_t>(c)]);
							if (std::fabs(val - cropPolicy.referenceBlackFloat) > cropPolicy.allowedFloatBarEpsilon)
							{
								spilled = true;
								if (st.firstBadX < 0)
								{
									st.firstBadX = x; st.firstBadY = y; st.firstBadChannel = c;
									std::ostringstream d;
									d << std::fixed << std::setprecision(6)
									  << "FP16 bar spill value=" << val << " != refBlack=" << cropPolicy.referenceBlackFloat;
									st.firstBadDetail = d.str();
								}
								break;
							}
						}
						if (spilled) ++st.barSpillPixels;
					}
				}
			}
		}

		if (outStats) *outStats = st;
		if (st.nanPixels > 0 || st.infPixels > 0)
		{
			std::ostringstream os;
			os << "Oracle 4 [" << frameLabel << ", " << SignalTransferDomainName(domain) << "]: detected "
			   << st.nanPixels << " FP16 NaN pixels and " << st.infPixels << " FP16 Inf pixels (tolerance=0); first at ("
			   << st.firstBadX << "," << st.firstBadY << ") ch=" << st.firstBadChannel << " [" << st.firstBadDetail << "]";
			return Detail::MakeFail(4, st.nanPixels > 0 ? "FP16_NAN_PIXEL_LEAK" : "FP16_INF_PIXEL_LEAK", os.str(), deriv);
		}
		if (st.barSpillPixels > 0)
		{
			std::ostringstream os;
			os << "Oracle 4 [" << frameLabel << ", " << SignalTransferDomainName(domain) << "]: detected "
			   << st.barSpillPixels << " FP16 crop/black-bar spill pixels outside activeRect (tolerance=0); first at ("
			   << st.firstBadX << "," << st.firstBadY << ") ch=" << st.firstBadChannel << " [" << st.firstBadDetail << "]";
			return Detail::MakeFail(4, "FP16_CROP_BAR_SPILL", os.str(), deriv);
		}
		return Detail::MakePass(4,
			"Oracle 4 [" + frameLabel + "]: 0 FP16 NaN/Inf pixels and 0 crop-bar spill pixels",
			deriv);
	}

	// 4C. Inspects integer captured output frames (CapturedImage10 across SDR 8/10-bit, HDR10 PQ, HLG, Dolby Vision)
	// plus any accompanying renderer diagnostic readback NaN/Inf count.
	inline OracleVerdict EvaluateOracle4CapturedImage10(
		const std::string& frameLabel,
		const SoakInvariants::CapturedImage10& img,
		SignalTransferDomain domain,
		const CropBarMaskPolicy& cropPolicy,
		int reportedReadbackNanOrInfCount = 0,
		PixelIntegrityStats* outStats = nullptr)
	{
		const int bitDepth = (domain == SignalTransferDomain::Sdr8Bit) ? 8 : cropPolicy.integerBitDepth;
		const uint16_t maxLegalCode = static_cast<uint16_t>((1u << (std::min)(16, (std::max)(8, bitDepth))) - 1u);
		const uint16_t refBlack = DeriveReferenceBlackCodeInt(bitDepth, cropPolicy.studioLimitedRange);
		const uint16_t barMaxAllowed = static_cast<uint16_t>(
			(std::min)(static_cast<uint32_t>(maxLegalCode),
				static_cast<uint32_t>(refBlack) + static_cast<uint32_t>(cropPolicy.allowedIntegerBarLsb)));
		const uint16_t barMinAllowed = refBlack > cropPolicy.allowedIntegerBarLsb
			? static_cast<uint16_t>(refBlack - cropPolicy.allowedIntegerBarLsb)
			: 0u;

		std::ostringstream derivOs;
		derivOs << "Rule 1: integer " << bitDepth << "-bit domain [0.." << maxLegalCode
		        << "], refBlack=" << refBlack << " (" << (cropPolicy.studioLimitedRange ? "ITU-R limited" : "full")
		        << "), barBand=[" << barMinAllowed << ".." << barMaxAllowed << "], maxBadPixels=0";
		const std::string deriv = derivOs.str();

		PixelIntegrityStats st;
		if (!img.Valid())
		{
			if (outStats) *outStats = st;
			return Detail::MakeFail(4, "INVALID_CAPTURED_IMAGE10",
				"Oracle 4 [" + frameLabel + "]: CapturedImage10 invalid or empty (fail closed)",
				deriv);
		}
		if (reportedReadbackNanOrInfCount != 0)
		{
			st.nanPixels = static_cast<size_t>((std::max)(1, reportedReadbackNanOrInfCount));
			if (outStats) *outStats = st;
			return Detail::MakeFail(4, "READBACK_REPORTED_NAN_OR_INF",
				"Oracle 4 [" + frameLabel + ", " + SignalTransferDomainName(domain) +
				"]: renderer diagnostic/log reported non-zero NaN/Inf count=" + std::to_string(reportedReadbackNanOrInfCount),
				deriv);
		}
		if (cropPolicy.checkActiveCropBars && cropPolicy.activeRect.Empty())
		{
			if (outStats) *outStats = st;
			return Detail::MakeFail(4, "INVALID_ACTIVE_CROP_RECT",
				"Oracle 4 [" + frameLabel + "]: checkActiveCropBars=true with empty activeRect (fail closed)",
				deriv);
		}

		for (int y = 0; y < img.height; ++y)
		{
			for (int x = 0; x < img.width; ++x)
			{
				++st.totalPixelsInspected;
				const size_t idx = (static_cast<size_t>(y) * static_cast<size_t>(img.width) + static_cast<size_t>(x)) * 3u;
				bool outOfDomain = false;
				for (int c = 0; c < 3; ++c)
				{
					const uint16_t code = img.rgb[idx + static_cast<size_t>(c)];
					if (code > maxLegalCode)
					{
						outOfDomain = true;
						if (st.firstBadX < 0)
						{
							st.firstBadX = x; st.firstBadY = y; st.firstBadChannel = c;
							st.firstBadDetail = "out-of-domain code=" + std::to_string(code) +
								" > maxLegalCode=" + std::to_string(maxLegalCode);
						}
					}
				}
				if (outOfDomain) ++st.outOfDomainPixels;

				if (cropPolicy.checkActiveCropBars && !Detail::IsInsideRect(x, y, cropPolicy.activeRect))
				{
					++st.barPixelsInspected;
					bool spilled = false;
					for (int c = 0; c < 3; ++c)
					{
						const uint16_t code = img.rgb[idx + static_cast<size_t>(c)];
						if (code < barMinAllowed || code > barMaxAllowed)
						{
							spilled = true;
							if (st.firstBadX < 0)
							{
								st.firstBadX = x; st.firstBadY = y; st.firstBadChannel = c;
								st.firstBadDetail = "crop-bar spill code=" + std::to_string(code) +
									" outside [" + std::to_string(barMinAllowed) + ".." + std::to_string(barMaxAllowed) + "]";
							}
							break;
						}
					}
					if (spilled) ++st.barSpillPixels;
				}
			}
		}

		if (outStats) *outStats = st;
		if (st.outOfDomainPixels > 0)
		{
			std::ostringstream os;
			os << "Oracle 4 [" << frameLabel << ", " << SignalTransferDomainName(domain) << "]: "
			   << st.outOfDomainPixels << " pixels exceeded domain [0.." << maxLegalCode << "] at ("
			   << st.firstBadX << "," << st.firstBadY << ") ch=" << st.firstBadChannel << " [" << st.firstBadDetail << "]";
			return Detail::MakeFail(4, "INTEGER_PIXEL_OUT_OF_DOMAIN", os.str(), deriv);
		}
		if (st.barSpillPixels > 0)
		{
			std::ostringstream os;
			os << "Oracle 4 [" << frameLabel << ", " << SignalTransferDomainName(domain) << "]: detected "
			   << st.barSpillPixels << " crop/black-bar spill pixels outside activeRect=["
			   << cropPolicy.activeRect.x0 << "," << cropPolicy.activeRect.y0 << ","
			   << cropPolicy.activeRect.x1 << "," << cropPolicy.activeRect.y1 << "] (tolerance=0); first at ("
			   << st.firstBadX << "," << st.firstBadY << ") ch=" << st.firstBadChannel << " [" << st.firstBadDetail << "]";
			return Detail::MakeFail(4, "CAPTURED_CROP_BAR_SPILL", os.str(), deriv);
		}
		return Detail::MakePass(4,
			"Oracle 4 [" + frameLabel + "]: 0 corrupt pixels and 0 crop-bar spill pixels",
			deriv);
	}

	// =========================================================================
	// ORACLE 5 — Zero Frame-Stall Deadlocks, Stall-Free Latency Window &
	//            RepeatRenderReuse Immediate Invalidation (Zero Stale Frames)
	// =========================================================================
	// Rule 1 Contract Derivations:
	//   1. Stall-free latency window: enforces SoakInvariants::EvaluateLatencyWindow +
	//      SoakInvariants::RateAwareMaxMedianLatencyMs(rateNum, rateDen, maxQueuedFrames)
	//      = max(120.0, maxQueuedFrames * (1000.0 * rateDen / rateNum) + 60.0) (VirtualHdmiSoakInvariants.h:2182).
	//      Any stale sample (!counterAdvanced || !gaugeRewritten) fails immediately as a render stall.
	//   2. Forward-progress across async source analysis, pipeline_slots_off pause/resume, and device-recreate:
	//      - Active segments MUST advance GPU sequence monotonically (finalGpuSourceSeq > initialGpuSourceSeq).
	//      - Post-resume / post-device-recreate recovery latency <= DelayBudget::kDesignDepth + 2 frames (4 + 2 = 6 frames).
	//   3. RepeatRenderReuse contract (RepeatRenderReuse.h:249 RepeatReuseRules::Compare):
	//      - Whenever settingsGeneration, colour (LUT generation), geometry, hookState, extension, or
	//        frameGeneration changes, RepeatReuseRules::Compare MUST refuse reuse (decision.reuse == false),
	//        the live draw MUST NOT serve the cached pre-OUTPUT texture (reusedCachedPictureAfterInvalidation == false),
	//        AND when the live mutation changes a visual stage (e.g. non-identity LUT, pathway toggle, tone-shape/param_*),
	//        the post-mutation captured output SHA-256 MUST differ from the pre-mutation cached SHA-256!
	constexpr int kMaxPostTransitionRecoveryFrames = DelayBudget::kDesignDepth + 2; // 6 frames

	struct RepeatReuseInvalidationCheck
	{
		std::string transitionLabel = "live-mutation";
		RepeatRenderReuse::RepeatFrameKey cachedKey{};
		bool cacheWasValid = true;
		RepeatRenderReuse::RepeatFrameKey postMutationRepeatKey{};
		bool runtimeServedCachedFrame = false; // Must be false whenever RepeatReuseRules::Compare refuses reuse!
		bool expectVisualOutputChange = true;
		std::string preMutationFrameSha256;
		std::string postMutationFrameSha256;
	};

	struct ForwardProgressSegment
	{
		std::string segmentLabel = "active-segment";
		bool pausedViaSlotsOffOrIdle = false;
		uint64_t initialGpuSourceSeq = 0;
		uint64_t finalGpuSourceSeq = 0;
		int framesToFirstPostResumePresent = 0; // Measured on resume / device-recreate segments
	};

	struct Oracle5ProgressAndLatencyTrace
	{
		std::string legName = "unnamed-leg";
		int rateNum = 60000;
		int rateDen = 1001;
		int maxQueuedFrames = 6;
		size_t minLatencySamples = 3u;
		std::vector<SoakInvariants::LatencyGaugeSample> latencySamples;
		std::vector<ForwardProgressSegment> segments;
		std::vector<RepeatReuseInvalidationCheck> reuseChecks;
	};

	inline OracleVerdict EvaluateOracle5StallFreeProgressAndReuse(const Oracle5ProgressAndLatencyTrace& trace)
	{
		const double maxMedianMs = SoakInvariants::RateAwareMaxMedianLatencyMs(
			trace.rateNum, trace.rateDen, trace.maxQueuedFrames);
		std::ostringstream derivOs;
		derivOs << std::fixed << std::setprecision(1)
		        << "Rule 1: VirtualHdmiSoakInvariants::EvaluateLatencyWindow (0 stale samples, minSamples="
		        << trace.minLatencySamples << ", RateAwareMaxMedianLatencyMs=" << maxMedianMs
		        << " ms), postResumeRecovery <= kDesignDepth+2 (" << kMaxPostTransitionRecoveryFrames
		        << " frames), RepeatRenderReuse::RepeatReuseRules::Compare stale-frame ceiling = 0";
		const std::string deriv = derivOs.str();

		const SoakInvariants::LatencyWindowSpec spec{ "Oracle 5 stall-free latency window", trace.minLatencySamples };
		const SoakInvariants::LatencyGaugeVerdict lv =
			SoakInvariants::EvaluateLatencyWindow(trace.latencySamples, spec, trace.legName, maxMedianMs);
		if (!lv.Passed())
		{
			const char* code =
				(lv.kind == SoakInvariants::LatencyGaugeVerdictKind::Stall) ? "RENDER_FRAME_STALL_DEADLOCK" :
				(lv.kind == SoakInvariants::LatencyGaugeVerdictKind::Latency) ? "MEDIAN_EXIT_LATENCY_BREACH" :
				(lv.kind == SoakInvariants::LatencyGaugeVerdictKind::CounterUnavailable) ? "LATENCY_COUNTER_UNAVAILABLE" :
				"LATENCY_WINDOW_UNPROVEN";
			return Detail::MakeFail(5, code, lv.message, deriv);
		}

		if (trace.segments.empty())
		{
			return Detail::MakeFail(5, "NO_FORWARD_PROGRESS_SEGMENTS",
				"Oracle 5 [" + trace.legName + "]: zero forward-progress segments recorded (fail closed)",
				deriv);
		}
		for (const ForwardProgressSegment& seg : trace.segments)
		{
			if (seg.pausedViaSlotsOffOrIdle)
				continue;
			if (seg.finalGpuSourceSeq <= seg.initialGpuSourceSeq)
			{
				std::ostringstream os;
				os << "Oracle 5 [" << trace.legName << "/" << seg.segmentLabel
				   << "]: GPU forward-progress deadlock (initialGpuSourceSeq=" << seg.initialGpuSourceSeq
				   << ", finalGpuSourceSeq=" << seg.finalGpuSourceSeq << ")";
				return Detail::MakeFail(5, "GPU_SEQUENCE_FORWARD_PROGRESS_DEADLOCK", os.str(), deriv);
			}
			if (seg.framesToFirstPostResumePresent > kMaxPostTransitionRecoveryFrames)
			{
				std::ostringstream os;
				os << "Oracle 5 [" << trace.legName << "/" << seg.segmentLabel
				   << "]: post-resume/recreate recovery took " << seg.framesToFirstPostResumePresent
				   << " frames > derived bound " << kMaxPostTransitionRecoveryFrames << " (kDesignDepth + 2)";
				return Detail::MakeFail(5, "POST_TRANSITION_RECOVERY_STALL", os.str(), deriv);
			}
		}

		for (const RepeatReuseInvalidationCheck& rc : trace.reuseChecks)
		{
			const RepeatRenderReuse::Decision contractDecision =
				RepeatRenderReuse::RepeatReuseRules::Compare(rc.cachedKey, rc.cacheWasValid, rc.postMutationRepeatKey);
			if (contractDecision.reuse)
			{
				std::ostringstream os;
				os << "Oracle 5 [" << trace.legName << "/" << rc.transitionLabel
				   << "]: RepeatFrameKey failed to change across invalidating mutation (RepeatReuseRules::Compare returned reuse=true)";
				return Detail::MakeFail(5, "REPEAT_REUSE_KEY_NOT_INVALIDATED", os.str(), deriv);
			}
			if (rc.runtimeServedCachedFrame)
			{
				std::ostringstream os;
				os << "Oracle 5 [" << trace.legName << "/" << rc.transitionLabel
				   << "]: runtime served stale cached repeat frame after invalidation (expected refusal='"
				   << RepeatRenderReuse::Describe(contractDecision.refusal) << "')";
				return Detail::MakeFail(5, "STALE_REPEAT_REUSE_FRAME_SERVED", os.str(), deriv);
			}
			if (rc.expectVisualOutputChange)
			{
				if (rc.preMutationFrameSha256.empty() || rc.postMutationFrameSha256.empty())
				{
					return Detail::MakeFail(5, "REPEAT_REUSE_SHA_MISSING",
						"Oracle 5 [" + trace.legName + "/" + rc.transitionLabel +
						"]: missing pre/post frame SHA-256 for visual invalidation proof (fail closed)",
						deriv);
				}
				if (rc.preMutationFrameSha256 == rc.postMutationFrameSha256)
				{
					std::ostringstream os;
					os << "Oracle 5 [" << trace.legName << "/" << rc.transitionLabel
					   << "]: output frame SHA-256 remained identical (" << rc.postMutationFrameSha256
					   << ") after visual settings/LUT/pathway invalidation — stale cached picture served!";
					return Detail::MakeFail(5, "STALE_OUTPUT_HASH_AFTER_REUSE_INVALIDATION", os.str(), deriv);
				}
			}
		}

		std::ostringstream ok;
		ok << std::fixed << std::setprecision(1)
		   << "Oracle 5 [" << trace.legName << "]: stall-free (freshMedian=" << lv.freshMedianMs
		   << " ms <= " << maxMedianMs << " ms), monotonic GPU progress, 0 stale repeat_render_reuse frames";
		return Detail::MakePass(5, ok.str(), deriv);
	}

	// =========================================================================
	// ORACLE 6 — Clean Teardown, Device-Recreate & FallbackCatalog Parity
	// =========================================================================
	// Rule 1 & Rule 4 Contract Derivations:
	//   1. FallbackStatus::Format heading parser (matching SoakFallbackJudge::ParseHeading, SoakFallbackJudge.h:64):
	//      top-level "; " splits entries while preserving nested parentheses and "; " inside reasons.
	//   2. Rule 4 Adversarial Fault -> Recovery Parity:
	//      - During an injected fault leg (invalid LUT, invalid setting choice, VRAM/compute overload, missing hook),
	//        EVERY expected FallbackCatalog ID for that fault MUST appear engaged in `faultFallbacksHeading`
	//        (0 silent fallbacks!).
	//      - On the subsequent healthy recovery leg (`recoveryFallbacksHeading`), EVERY transient fault ID
	//        (and any unexpected non-standing fallback ID) MUST clear cleanly (`zombieCount == 0`).
	//   3. Original Pathway Parity (`pipeline_original_pathway = on`, OriginalPathway.h / ADR-0019):
	//      - `vpvComputePassDispatches == 0`, `tdPassDispatches == 0`, `tdAllocatedGpuBytes == 0`,
	//        `computeOnceEngaged == false` (loggpuPasses == -1), `postWarmupVpvShaderCompiles == 0`.
	//   4. `pipeline_slots_off` & D3D11 Device-Recreate / Teardown Parity (PipelineSlots.h:25 & VramUsers.h):
	//      - Disabled slots in `pipeline_slots_off` execute 0 passes and retain 0 GPU bytes.
	//      - Teardown and D3D11 device-recreate leave 0 leaked GPU allocations, 0 declared VramUsers bytes
	//        for destroyed owners, and 0 hung worker threads.
	struct ParsedFallbackEntry
	{
		std::string id;
		std::string reason;
	};

	// Pure C++17 heading parser identical in grammar to SoakFallbackJudge::ParseHeading (SoakFallbackJudge.h:64)
	// so Oracle 6 works identically on both Windows MSVC and Linux g++ without platform-specific includes.
	inline std::vector<ParsedFallbackEntry> ParseFallbacksHeading(const std::string& heading)
	{
		std::vector<ParsedFallbackEntry> out;
		const std::string prefix = FallbackStatus::kHeading;
		const bool hasPrefix = (heading.compare(0, prefix.size(), prefix) == 0);
		const std::string body = Detail::TrimAscii(hasPrefix ? heading.substr(prefix.size()) : heading);
		if (body.empty() || body == FallbackStatus::kNone)
			return out;

		auto parseOne = [](const std::string& raw) -> ParsedFallbackEntry {
			ParsedFallbackEntry e;
			const std::string t = Detail::TrimAscii(raw);
			const size_t open = t.find(" (");
			if (open == std::string::npos || t.empty() || t.back() != ')')
			{
				e.id = t;
				return e;
			}
			e.id = Detail::TrimAscii(t.substr(0, open));
			e.reason = t.substr(open + 2u, t.size() - open - 3u);
			return e;
		};

		int depth = 0;
		std::string cur;
		for (size_t i = 0; i < body.size(); ++i)
		{
			const char c = body[i];
			if (c == '(') ++depth;
			else if (c == ')' && depth > 0) --depth;

			if (depth == 0 && c == ';' && i + 1u < body.size() && body[i + 1u] == ' ')
			{
				if (!Detail::TrimAscii(cur).empty())
					out.push_back(parseOne(cur));
				cur.clear();
				++i;
				continue;
			}
			cur.push_back(c);
		}
		if (!Detail::TrimAscii(cur).empty())
			out.push_back(parseOne(cur));
		return out;
	}

	struct FaultFallbackTransition
	{
		std::string faultLabel = "adversarial-fault";
		std::vector<std::string> expectedFaultFallbackIds; // Must ALL be present during fault (Rule 4)
		std::string faultFallbacksHeading;                 // Heading observed during fault leg
		std::string recoveryFallbacksHeading;              // Heading observed after returning to valid config
		std::set<std::string> exemptStandingCapabilityIds; // Optional standing headless OS/hardware capability IDs
		std::vector<ParsedFallbackEntry> exemptExactReasonEntries; // Exact (id, reason) non-fault standing observation strings
	};

	struct OriginalPathwayAudit
	{
		bool checked = false;
		std::string legLabel = "original-pathway";
		uint64_t vpvComputePassDispatches = 0;
		uint64_t tdPassDispatches = 0;
		uint64_t tdAllocatedGpuBytes = 0;
		bool computeOnceSummaryLogged = false;
		long long postWarmupVpvShaderCompiles = 0;
	};

	struct TeardownAndRecreateAudit
	{
		std::string eventLabel = "teardown-or-device-recreate";
		uint64_t disabledSlotsPassDispatches = 0;     // Passes run by slots listed in pipeline_slots_off
		uint64_t disabledSlotsRetainedGpuBytes = 0;   // VRAM bytes retained by slots listed in pipeline_slots_off
		uint64_t liveGpuAllocationsAfterTeardown = 0; // Unfreed pl_tex / D3D11 allocations after teardown / device-recreate
		uint64_t vramUsersBytesAfterTeardown = 0;     // Un-withdrawn VramUsers bytes for destroyed host/device
		uint32_t hungWorkerThreads = 0;               // Unjoined worker threads after Stop() / device-recreate
	};

	struct Oracle6ParityTrace
	{
		std::string traceName = "unnamed-parity-trace";
		std::vector<FaultFallbackTransition> faultTransitions;
		OriginalPathwayAudit originalPathway{};
		std::vector<TeardownAndRecreateAudit> teardownAudits;
	};

	inline OracleVerdict EvaluateOracle6TeardownRecreateAndFallbackParity(const Oracle6ParityTrace& trace)
	{
		const std::string deriv =
			"Rule 1 & 4: FallbackStatus::Format / FallbackCatalog (100% fault visibility, 0 zombie fallbacks on recovery), "
			"OriginalPathway (ADR-0019: 0 VP-V/TD dispatches, 0 TD bytes, 0 compute-once), "
			"PipelineSlots::Slots (pipeline_slots_off: 0 passes & 0 bytes), Teardown/Recreate (0 leaked GPU allocs, 0 hung threads)";

		if (trace.faultTransitions.empty() && !trace.originalPathway.checked && trace.teardownAudits.empty())
		{
			return Detail::MakeFail(6, "EMPTY_ORACLE6_AUDIT",
				"Oracle 6 [" + trace.traceName + "]: no fault transitions, Original-pathway checks, or teardown audits supplied (fail closed)",
				deriv);
		}

		// 1. Rule 4 fault visibility + clean 0-zombie recovery
		for (const FaultFallbackTransition& ft : trace.faultTransitions)
		{
			if (ft.expectedFaultFallbackIds.empty())
			{
				return Detail::MakeFail(6, "EMPTY_EXPECTED_FAULT_IDS",
					"Oracle 6 [" + trace.traceName + "/" + ft.faultLabel +
					"]: adversarial fault transition specified 0 expected FallbackCatalog IDs (fail closed)",
					deriv);
			}
			const std::vector<ParsedFallbackEntry> faultEntries = ParseFallbacksHeading(ft.faultFallbacksHeading);
			for (const std::string& expectedId : ft.expectedFaultFallbackIds)
			{
				bool found = false;
				for (const ParsedFallbackEntry& e : faultEntries)
				{
					if (e.id == expectedId)
					{
						found = true;
						break;
					}
				}
				if (!found)
				{
					std::ostringstream os;
					os << "Oracle 6 [" << trace.traceName << "/" << ft.faultLabel
					   << "]: Rule 4 violation — expected FallbackCatalog ID '" << expectedId
					   << "' was NOT visible during fault (heading='" << ft.faultFallbacksHeading << "')";
					return Detail::MakeFail(6, "MISSING_EXPECTED_FAULT_FALLBACK", os.str(), deriv);
				}
			}

			const std::vector<ParsedFallbackEntry> recEntries = ParseFallbacksHeading(ft.recoveryFallbacksHeading);
			std::string zombies;
			for (const ParsedFallbackEntry& e : recEntries)
			{
				if (ft.exemptStandingCapabilityIds.count(e.id) != 0u)
					continue;
				bool exactReasonExempt = false;
				for (const ParsedFallbackEntry& ex : ft.exemptExactReasonEntries)
				{
					if (ex.id == e.id && ex.reason == e.reason)
					{
						exactReasonExempt = true;
						break;
					}
				}
				if (exactReasonExempt)
					continue;
				if (!zombies.empty())
					zombies += "; ";
				zombies += e.reason.empty() ? e.id : (e.id + " (" + e.reason + ")");
			}
			if (!zombies.empty())
			{
				std::ostringstream os;
				os << "Oracle 6 [" << trace.traceName << "/" << ft.faultLabel
				   << "]: stuck/zombie FallbackCatalog entries remained engaged after recovery: " << zombies;
				return Detail::MakeFail(6, "ZOMBIE_FALLBACK_AFTER_RECOVERY", os.str(), deriv);
			}
		}

		// 2. Original pathway strictly 0 VP-V compute / TD passes
		if (trace.originalPathway.checked)
		{
			const OriginalPathwayAudit& orig = trace.originalPathway;
			if (orig.vpvComputePassDispatches != 0 || orig.tdPassDispatches != 0 ||
				orig.tdAllocatedGpuBytes != 0 || orig.computeOnceSummaryLogged ||
				orig.postWarmupVpvShaderCompiles != 0)
			{
				std::ostringstream os;
				os << "Oracle 6 [" << trace.traceName << "/" << orig.legLabel
				   << "]: pipeline_original_pathway executed VP-V work (vpvDispatches=" << orig.vpvComputePassDispatches
				   << ", tdDispatches=" << orig.tdPassDispatches
				   << ", tdGpuBytes=" << orig.tdAllocatedGpuBytes
				   << ", computeOnceLogged=" << (orig.computeOnceSummaryLogged ? 1 : 0)
				   << ", postWarmupCompiles=" << orig.postWarmupVpvShaderCompiles << "; strictly 0 required)";
				return Detail::MakeFail(6, "ORIGINAL_PATHWAY_NONZERO_VPV_WORK", os.str(), deriv);
			}
		}

		// 3. pipeline_slots_off, D3D11 device-recreate, and teardown zero leaks / zero hung workers
		for (const TeardownAndRecreateAudit& ta : trace.teardownAudits)
		{
			if (ta.disabledSlotsPassDispatches != 0 || ta.disabledSlotsRetainedGpuBytes != 0)
			{
				std::ostringstream os;
				os << "Oracle 6 [" << trace.traceName << "/" << ta.eventLabel
				   << "]: pipeline_slots_off violation (disabledSlotDispatches=" << ta.disabledSlotsPassDispatches
				   << ", disabledSlotGpuBytes=" << ta.disabledSlotsRetainedGpuBytes << "; strictly 0 required)";
				return Detail::MakeFail(6, "PIPELINE_SLOTS_OFF_RESIDUAL_ACTIVITY", os.str(), deriv);
			}
			if (ta.liveGpuAllocationsAfterTeardown != 0 || ta.vramUsersBytesAfterTeardown != 0)
			{
				std::ostringstream os;
				os << "Oracle 6 [" << trace.traceName << "/" << ta.eventLabel
				   << "]: leaked GPU allocations across teardown / D3D11 device-recreate (liveAllocations="
				   << ta.liveGpuAllocationsAfterTeardown
				   << ", vramUsersBytes=" << ta.vramUsersBytesAfterTeardown << "; strictly 0 required)";
				return Detail::MakeFail(6, "LEAKED_GPU_ALLOCATIONS_AFTER_TEARDOWN_OR_RECREATE", os.str(), deriv);
			}
			if (ta.hungWorkerThreads != 0)
			{
				std::ostringstream os;
				os << "Oracle 6 [" << trace.traceName << "/" << ta.eventLabel
				   << "]: " << ta.hungWorkerThreads << " hung worker threads failed to join on teardown / device-recreate";
				return Detail::MakeFail(6, "HUNG_WORKER_THREADS", os.str(), deriv);
			}
		}

		return Detail::MakePass(6,
			"Oracle 6 [" + trace.traceName + "]: 100% FallbackCatalog fault/recovery parity, 0 Original-pathway VP-V passes, 0 teardown/recreate leaks",
			deriv);
	}

	// =========================================================================
	// Aggregate All-6-Oracles Gate Helper for Chaos Soak V2 Runners
	// =========================================================================
	struct AllOraclesBundleResult
	{
		bool allPassed = false;
		std::array<OracleVerdict, 6> verdicts{};
		std::string combinedFailureReport;
	};

	inline AllOraclesBundleResult EvaluateAllSixOracles(
		const Oracle1LegTrace& o1,
		const Oracle2ScratchSnapshot& o2,
		const Oracle3VramTrace& o3,
		const OracleVerdict& o4FrameVerdict,
		const Oracle5ProgressAndLatencyTrace& o5,
		const Oracle6ParityTrace& o6)
	{
		AllOraclesBundleResult out;
		out.verdicts[0] = EvaluateOracle1LegSafetyAndTeardown(o1);
		out.verdicts[1] = EvaluateOracle2ScratchShortageAndBalance(o2);
		out.verdicts[2] = EvaluateOracle3BoundedVramGrowth(o3);
		out.verdicts[3] = o4FrameVerdict;
		out.verdicts[4] = EvaluateOracle5StallFreeProgressAndReuse(o5);
		out.verdicts[5] = EvaluateOracle6TeardownRecreateAndFallbackParity(o6);

		out.allPassed = true;
		std::ostringstream fail;
		for (const OracleVerdict& v : out.verdicts)
		{
			if (!v.passed)
			{
				out.allPassed = false;
				fail << "[ORACLE-" << v.oracleId << " FAIL " << v.failureCode << "] " << v.message << "\n";
			}
		}
		out.combinedFailureReport = fail.str();
		return out;
	}
}
