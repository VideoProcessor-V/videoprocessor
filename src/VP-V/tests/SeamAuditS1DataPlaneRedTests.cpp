#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <fstream>
#include <sstream>
#include <string>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace SeamAuditS1DataPlaneRedTestsNs
{
	std::string ReadRepoFile(const char* relPath)
	{
		const char* prefixes[] = {
			"",
			"../",
			"../../",
			"../../../",
			"../../../../"
		};
		for (const char* prefix : prefixes)
		{
			std::ifstream in(std::string(prefix) + relPath, std::ios::in | std::ios::binary);
			if (in)
			{
				std::ostringstream ss;
				ss << in.rdbuf();
				return ss.str();
			}
		}
		return std::string();
	}

	std::string ExtractBetween(const std::string& text, const std::string& startMarker, const std::string& endMarker)
	{
		const size_t s = text.find(startMarker);
		if (s == std::string::npos)
			return std::string();
		const size_t e = text.find(endMarker, s + startMarker.size());
		if (e == std::string::npos)
			return text.substr(s);
		return text.substr(s, e - s);
	}
}

namespace VideoProcessorTest
{
	TEST_CLASS(SeamAuditS1DataPlaneRedTests)
	{
	public:
		// Seam 1A (LiveHw01): verify FrameInterpolator pullback covers >2-block steps ([-3,3]),
		// retains trusted moving neighbour fn.xy when lp - phase*fn.xy lands in StillZero, and
		// returns false (instead of forcing v=0, return true) when no moving sweep hits lp.
		BEGIN_TEST_METHOD_ATTRIBUTE(Seam1A_FrameInterpolatorPullbackCoversOverTwoBlocksAndFailsOpen)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Seam1A_FrameInterpolatorPullbackCoversOverTwoBlocksAndFailsOpen)
		{
			const std::string src = SeamAuditS1DataPlaneRedTestsNs::ReadRepoFile(
				"src/VP-V/modules/motion/consumers/FrameInterpolator.cpp");
			Assert::IsFalse(src.empty(), L"FrameInterpolator.cpp must be readable");
			const std::string fn = SeamAuditS1DataPlaneRedTestsNs::ExtractBetween(
				src, "bool resolve_phase_vector(", "bool in_pic(");
			Assert::IsFalse(fn.empty(), L"resolve_phase_vector must exist");
			Assert::IsTrue(fn.find("for (int dy = -3; dy <= 3; ++dy)") != std::string::npos,
				L"LiveHw01: pullback dy radius must cover >= 3 blocks (>32 px step on 16 px pitch)");
			Assert::IsTrue(fn.find("for (int dx = -3; dx <= 3; ++dx)") != std::string::npos,
				L"LiveHw01: pullback dx radius must cover >= 3 blocks (>32 px step on 16 px pitch)");
			Assert::IsTrue(fn.find("bestV = fn.xy;") != std::string::npos,
				L"LiveHw01: pullback must fall back to trusted moving neighbour fn.xy when pullback clips StillZero");
			Assert::IsTrue(fn.find("if (ownStillZero) {\n        v = vec2(0.0);\n        return true;\n    }") == std::string::npos,
				L"LiveHw01: ownStillZero must not return true with v=0 and suppress occlusion/homography fallbacks");
		}

		// Seam 1A: PhaseTimeline null-guards d3d11->gpu before LogDebugPhaseAb and pl_tex_destroy.
		BEGIN_TEST_METHOD_ATTRIBUTE(Seam1A_PhaseTimelineGuardsD3d11GpuPointer)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Seam1A_PhaseTimelineGuardsD3d11GpuPointer)
		{
			const std::string src = SeamAuditS1DataPlaneRedTestsNs::ReadRepoFile(
				"src/VP-V/modules/motion/consumers/PhaseTimeline.inl");
			Assert::IsFalse(src.empty(), L"PhaseTimeline.inl must be readable");
			Assert::IsTrue(src.find("if (d3d11 && d3d11->gpu)\n\t\t\t\tVpv::MotionHost::LogDebugPhaseAb(") != std::string::npos,
				L"PhaseTimeline.inl must guard d3d11->gpu before LogDebugPhaseAb");
			Assert::IsTrue(src.find("if (tex && d3d11) pl_tex_destroy(") == std::string::npos,
				L"PhaseTimeline.inl must not call pl_tex_destroy without checking d3d11->gpu");
			Assert::IsTrue(src.find("if (dejudderRgbScratch && d3d11) pl_tex_destroy(") == std::string::npos,
				L"PhaseTimeline.inl must not destroy dejudderRgbScratch without checking d3d11->gpu");
		}

		// Seam 1B (SWEEP2B-04/05): AdaptiveDownscale must not use sequence==0 as an uninitialized sentinel.
		BEGIN_TEST_METHOD_ATTRIBUTE(Seam1B_AdaptiveDownscaleTracksHasAdvancedNotZeroSentinel)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Seam1B_AdaptiveDownscaleTracksHasAdvancedNotZeroSentinel)
		{
			const std::string hdr = SeamAuditS1DataPlaneRedTestsNs::ReadRepoFile(
				"src/VP-V/modules/scaling/output/AdaptiveDownscale.h");
			const std::string cpp = SeamAuditS1DataPlaneRedTestsNs::ReadRepoFile(
				"src/VP-V/modules/scaling/output/AdaptiveDownscale.cpp");
			Assert::IsFalse(hdr.empty() || cpp.empty(), L"AdaptiveDownscale.{h,cpp} must be readable");
			Assert::IsTrue(hdr.find("bool hasAdvanced = false;") != std::string::npos,
				L"SWEEP2B-04/05: AdaptiveDownscale.h must declare bool hasAdvanced = false");
			Assert::IsTrue(cpp.find("const bool doAdvance = !hasAdvanced || sequence != advancedSequence;") != std::string::npos,
				L"SWEEP2B-04/05: doAdvance must fire on sequence 0 when !hasAdvanced");
			Assert::IsTrue(cpp.find("const bool doAdvance = sequence != advancedSequence;") == std::string::npos,
				L"SWEEP2B-04/05: no bare sequence != advancedSequence sentinel remains");
			Assert::IsTrue(cpp.find("mapSequence == 0 ||") == std::string::npos,
				L"SWEEP2B-05: UpdateMap must not force first=true when mapSequence==0 and mapReady==true");
			Assert::IsTrue(cpp.find("motionSequence == 0 ||") == std::string::npos,
				L"SWEEP2B-05: UpdateMotionMap must not force first=true when motionSequence==0 and motionReady==true");
		}

		// Seam 1C: verify Temporal Detail v2 lifecycle, lazy late-carry seed invalidation,
		// host latency override propagation, trailValid freshness, and EpochSignature rebase flags.
		BEGIN_TEST_METHOD_ATTRIBUTE(Seam1C_TdHostLifecycleAndOverrideSeamInvariants)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Seam1C_TdHostLifecycleAndOverrideSeamInvariants)
		{
			const std::string bridges = SeamAuditS1DataPlaneRedTestsNs::ReadRepoFile(
				"src/VP-V/host/LvrHostSubsystemBridges.cpp");
			const std::string conn = SeamAuditS1DataPlaneRedTestsNs::ReadRepoFile(
				"src/VP-V/modules/repair/temporal_detail/host/TdHostConnection.cpp");
			const std::string life = SeamAuditS1DataPlaneRedTestsNs::ReadRepoFile(
				"src/VP-V/modules/repair/temporal_detail/host/TdHostLifecycle.cpp");
			Assert::IsFalse(bridges.empty() || conn.empty() || life.empty(),
				L"Temporal Detail host files must be readable");
			Assert::IsTrue(bridges.find("f.hasLatencyModeOverride = true;") != std::string::npos,
				L"LvrHostSubsystemBridges.cpp must set f.hasLatencyModeOverride = true");
			Assert::IsTrue(conn.find("gpu_->ClearLazyLcSeed();") != std::string::npos,
				L"TdHostConnection.cpp must clear lazy LC seed when outPlanes[0][0] is recreated");
			Assert::IsTrue(conn.find("pubIn.trailValid = (go.activeRefCount > 0u) || pubHasFreshLumaExports;") != std::string::npos,
				L"TdHostConnection.cpp must populate trailValid from current frame go.activeRefCount");
			Assert::IsTrue(life.find("(gpu == nullptr || gpu != gpu_->ownerGpu) && gpu_->ownerGpu != nullptr && gpu_->HoldsAnyGpu()") != std::string::npos,
				L"TdHostLifecycle.cpp must retire cross-device gpu_ handles instead of leaking them");
			Assert::IsTrue(life.find("flags |= (rebaseActive_ ? 1ull : 0ull) << 61;") != std::string::npos,
				L"TdHostLifecycle.cpp EpochSignature must mix rebaseActive_");
		}

		// Seam 1D: Cam16LutCache kBakeHeaderGlsl, vp_cam16_appearance.glsl, ExtendedRange.cpp,
		// DV trims.glsl, vp_dm_pre_deband.glsl, LED compensation.glsl, and Temporal sigma-delta.glsl.
		BEGIN_TEST_METHOD_ATTRIBUTE(Seam1D_ColourAndSigmaDeltaMirrorGuardsPresent)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Seam1D_ColourAndSigmaDeltaMirrorGuardsPresent)
		{
			const std::string cam16Cache = SeamAuditS1DataPlaneRedTestsNs::ReadRepoFile(
				"src/VP-V/modules/colour/appearance/Cam16LutCache.cpp");
			const std::string cam16Glsl = SeamAuditS1DataPlaneRedTestsNs::ReadRepoFile(
				"shaders/vp_cam16_appearance.glsl");
			const std::string extRange = SeamAuditS1DataPlaneRedTestsNs::ReadRepoFile(
				"src/VP-V/modules/colour/extended_range/ExtendedRange.cpp");
			const std::string dvTrims = SeamAuditS1DataPlaneRedTestsNs::ReadRepoFile(
				"shaders/DV trims.glsl");
			const std::string dmDeband = SeamAuditS1DataPlaneRedTestsNs::ReadRepoFile(
				"shaders/vp_dm_pre_deband.glsl");
			const std::string ledComp = SeamAuditS1DataPlaneRedTestsNs::ReadRepoFile(
				"shaders/LED compensation.glsl");
			const std::string sigmaDelta = SeamAuditS1DataPlaneRedTestsNs::ReadRepoFile(
				"shaders/Temporal sigma-delta.glsl");

			Assert::IsTrue(cam16Cache.find("float ap_pow_pos(") != std::string::npos,
				L"Cam16LutCache kBakeHeaderGlsl must define ap_pow_pos");
			Assert::IsTrue(cam16Glsl.find("pow(C / k, 1.0 / 0.9)") == std::string::npos,
				L"vp_cam16_appearance.glsl must route pow(C / k, ...) through ap_pow_pos");
			Assert::IsTrue(cam16Glsl.find("aps_aw * pow(jr,") == std::string::npos,
				L"vp_cam16_appearance.glsl must route aps_aw * pow(jr, ...) through ap_pow_pos");
			Assert::IsTrue(extRange.find("vec3 er_pow_pos(") != std::string::npos,
				L"ExtendedRange.cpp TRANSFER_GLSL must define er_pow_pos");
			Assert::IsTrue(dvTrims.find("float dv_pow_pos(") != std::string::npos,
				L"DV trims.glsl must define dv_pow_pos");
			Assert::IsTrue(dmDeband.find("float dm_pow_pos(") != std::string::npos,
				L"vp_dm_pre_deband.glsl must define dm_pow_pos");
			Assert::IsTrue(ledComp.find("max(a, vec3(1e-30))") != std::string::npos,
				L"LED compensation.glsl spow must guard zero base before pow()");
			Assert::IsTrue(sigmaDelta.find("if (lq0_valid && lq_size.x > 1)") == std::string::npos,
				L"Temporal sigma-delta.glsl must fail closed when lq_size.x <= 1");
		}

		// Seam 1D: LedController::Tick must never invoke UB via unguarded static_cast<int>(stats.maximum)
		// or static_cast<int>(ahead->stats.apl) for NaN, +Inf, -Inf, negative, or huge values.
		BEGIN_TEST_METHOD_ATTRIBUTE(Seam1D_LedControllerGuardsNonFiniteAndOverflowStatsCasts)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Seam1D_LedControllerGuardsNonFiniteAndOverflowStatsCasts)
		{
			const std::string src = SeamAuditS1DataPlaneRedTestsNs::ReadRepoFile(
				"src/VP-V/modules/drive/led_compensation/LedController.cpp");
			Assert::IsFalse(src.empty(), L"LedController.cpp must be readable");
			Assert::IsTrue(src.find("static_cast<int>(stats.maximum)") != std::string::npos &&
				src.find("!std::isfinite(stats.maximum)") != std::string::npos,
				L"LedController.cpp:479 must guard stats.maximum with std::isfinite and [0,255] clamp");
			Assert::IsTrue(src.find("std::max(0, static_cast<int>(ahead->stats.apl))") == std::string::npos,
				L"LedController.cpp must not unguardedly cast ahead->stats.apl to int");
		}
	};
}
