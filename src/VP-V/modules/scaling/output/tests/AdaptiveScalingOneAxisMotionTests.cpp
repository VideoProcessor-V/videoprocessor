// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Stage 8b one-axis (N9-P12) and the motion-adapted scaler blend (owner 2026-10-31):
//  - AdaptiveScalingOneAxisMotionTests (CPU): the either-axis gate, the motion weight's CPU mirror,
//    the LUMA prescaler recognition, and the stage's hook list / status lines; SW-SCALE S-9: no production string
//    literal names the removed ExternalView fallback (source scan).
//  - AdaptiveScalingMotionHookTests (GpuWarp, WARP unless VP_TEST_GPU=hardware): the motion map on
//    the GPU, the blend on fast / steady motion and the one-axis upscale = the faithful branch.
#include "pch.h"
#include <VP-V/tests/VpLutGpuTestSupport.h>
#include <VP-V/tests/support/HardwarePrerequisites.h>
#include <VP-V/modules/output/dither/CustomHookChain.h>
#include <VP-V/modules/scaling/output/AdaptiveDownscaleStage.h>
#include <VP-V/modules/scaling/shared/HybridBlend.h>
#include <VP-V/modules/scaling/shared/KernelTable.h>
#include <VP-V/modules/scaling/shared/ScalerReference.h>
#include <VP-V/modules/scaling/output/tests/HybridWeightOracle.h>
#include <VP-V/core/PipelineSlots.h>
#include <VP-V/core/Products.h>
#include <VP-V/core/OnePole.h>
#include <VP-V/core/hub/CurrentFrame.h>
#include <VP-V/core/hub/ExtensionHub.h>
#include <VP-V/modules/input/source_analysis/SourceFrameTap.h>
#include <VP-V/modules/input/source_analysis/regions/RegionEvidence.h>
#include <VP-V/modules/repair/grain_split/GrainLevelGpu.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#if __has_include(<VP-V/modules/scaling/output/AdaptiveDownscaleCut.h>)
#define X5AB_TIP_CUT 1
#include <VP-V/modules/scaling/output/AdaptiveDownscaleCut.h>
#include <VP-V/modules/input/source_analysis/lane/shared/SourceStats.h>
#include <VP-V/modules/input/source_analysis/events/shared/CutFadeJudge.h>   // the X5 A/B harness models the scene product with U7's CutTracker
#endif

namespace VideoProcessorTest
{
	namespace
	{
		pl_rect2df OneAxisRect(float w, float h) { return pl_rect2df{ 0.0f, 0.0f, w, h }; }

		bool HasLine(const std::vector<std::string>& lines, const char* part)
		{
			for (const std::string& l : lines)
				if (l.find(part) != std::string::npos) return true;
			return false;
		}

		struct OneAxisStageFixture
		{
			AdaptiveDownscale::Module module;
			AdaptiveDownscaleStage::Stage stage{ module };
			AdaptiveDownscale::Settings settings;
			double weight = 1.0;
			bool grainWanted = false;
			bool noSsim = false;
			int published = 0;
			bool ssim = true;
			const pl_hook* prescaler = nullptr;
			AdaptiveDownscaleStage::Host host;
			OneAxisStageFixture()
			{
				host.fallbackFramePeriod = []() { return 1.0f / 24.0f; };
				host.bitrate = [](double& q) { q = 1.0; return false; };
				host.nlsMapping = []() { return NlsMaskMapping::Mapping(); };
				host.ssimInChain = [this]() { return ssim; };
				host.motion = []() { return AdaptiveDownscaleStage::MotionSource(); };
				host.publishStatus = [this]() { ++published; };
				host.isPrescaler = [this](const pl_hook* h) { return h != nullptr && h == prescaler; };
			}
			AdaptiveDownscaleStage::Frame Frame(float sw, float sh, float tw, float th)
			{
				AdaptiveDownscaleStage::Frame f;
				f.adaptive = &settings;
				f.sourceSequence = 3;
				f.nominalSourceRateHz = 24.0;
				f.sourceCrop = OneAxisRect(sw, sh);
				f.targetCrop = OneAxisRect(tw, th);
				return f;
			}
			void Run(const AdaptiveDownscaleStage::Frame& f, std::vector<const pl_hook*>& hooks)
			{
				stage.Register(f, host, { weight, grainWanted, noSsim }, hooks);
			}
		};
	}

	// SW-SCALE S-9: a minimal source scan for user text (string literals) holding a word. Win32 directory walk: this file
	// builds as C++14 (no std::filesystem).
	namespace OneAxisSourceScan
	{
		// The number of occurrences of `word` that lie inside a string literal on one source line. A `//` outside a literal
		// ends the scan (a comment); a backslash escapes the next character inside a literal.
		inline int LiteralHits(const std::string& line, const char* word)
		{
			const size_t wordSize = std::strlen(word);
			int hits = 0;
			bool inLiteral = false;
			size_t literalStart = 0;
			for (size_t i = 0; i < line.size(); ++i)
			{
				const char c = line[i];
				if (inLiteral)
				{
					if (c == '\\')
					{
						++i;
						continue;
					}
					if (c != '"')
						continue;
					const std::string literal = line.substr(literalStart, i - literalStart);
					for (size_t at = literal.find(word); at != std::string::npos; at = literal.find(word, at + wordSize))
						++hits;
					inLiteral = false;
					continue;
				}
				if (c == '/' && i + 1 < line.size() && line[i + 1] == '/')
					break;
				if (c == '\'')
				{
					// A character literal ('"' or '\\'): skip it whole.
					const size_t close = line.find('\'', i + (i + 1 < line.size() && line[i + 1] == '\\' ? 3 : 2));
					i = close == std::string::npos ? line.size() : close;
					continue;
				}
				if (c == '"')
				{
					inLiteral = true;
					literalStart = i + 1;
				}
			}
			return hits;
		}

		inline std::string RepositoryRoot()
		{
			std::string root = __FILE__;
			std::replace(root.begin(), root.end(), '/', '\\');
			root.resize(root.rfind("\\src\\VP-V\\"));
			return root;
		}

		inline bool IsSourceFile(const std::string& name)
		{
			const size_t dot = name.rfind('.');
			if (dot == std::string::npos)
				return false;
			std::string ext = name.substr(dot);
			std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
			return ext == ".cpp" || ext == ".h" || ext == ".inl" || ext == ".hpp";
		}

		// Every production source file below `dir` (test folders and vendored third_party skipped).
		inline void CollectSources(const std::string& dir, std::vector<std::string>& out)
		{
			WIN32_FIND_DATAA found{};
			HANDLE h = FindFirstFileA((dir + "\\*").c_str(), &found);
			if (h == INVALID_HANDLE_VALUE)
				return;
			do
			{
				const std::string name = found.cFileName;
				if (name == "." || name == "..")
					continue;
				std::string lower = name;
				std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
				if (found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
				{
					if (lower != "tests" && lower != "test" && lower != "third_party")
						CollectSources(dir + "\\" + name, out);
				}
				else if (IsSourceFile(name))
					out.push_back(dir + "\\" + name);
			} while (FindNextFileA(h, &found));
			FindClose(h);
		}
	}

	TEST_CLASS(AdaptiveScalingOneAxisMotionTests)
	{
	public:
		TEST_METHOD(UpscaleGateIsEitherAxisAndOneAxisIsExactlyOne)
		{
			using AdaptiveDownscale::UpscaleAxesOf;
			AdaptiveDownscale::UpscaleAxes a = UpscaleAxesOf(1920, 1080, 2560, 1440);
			Assert::IsTrue(a.any && !a.oneAxis, L"both axes");
			a = UpscaleAxesOf(2560, 1080, 2560, 1440);
			Assert::IsTrue(a.any && a.oneAxis, L"height only (V)");
			a = UpscaleAxesOf(1920, 1440, 2560, 1440);
			Assert::IsTrue(a.any && a.oneAxis, L"width only (H): missed by the old height-only gate");
			a = UpscaleAxesOf(3840, 1080, 2560, 1440);
			Assert::IsTrue(a.any && !a.oneAxis, L"mixed (V up, H down): today's two-axis upscale blend");
			a = UpscaleAxesOf(1920, 2160, 2560, 1440);
			Assert::IsFalse(a.any, L"mixed (H up, V down): today's downscale form");
			a = UpscaleAxesOf(3840, 2160, 2560, 1440);
			Assert::IsFalse(a.any, L"a downscale");
			a = UpscaleAxesOf(2560.3f, 1440.2f, 2560, 1440);
			Assert::IsFalse(a.any, L"within half a pixel: 1:1");
			a = UpscaleAxesOf(0, 1080, 2560, 1440);
			Assert::IsTrue(a.any && !a.oneAxis, L"no width given: the height decides (today's gate)");
		}

		TEST_METHOD(MotionTargetRampsBySpeedAndFloorsUntrusted)
		{
			AdaptiveDownscale::Settings s;
			s.motionSpeedLo = 0.1f;
			s.motionSpeedHi = 0.4f;
			s.motionFloor = 0.25f;
			using AdaptiveDownscale::MotionTarget;
			// Rigid pan (shearSpeed = 0) holds full sharp weight up to 0.8 heights/s (SCALING #55).
			Assert::AreEqual(1.0f, MotionTarget(true, 0.0f, 0.0f, 1.0f, s), 1e-6f, L"steady: full sharp weight");
			Assert::AreEqual(1.0f, MotionTarget(true, 0.4f, 0.0f, 1.0f, s), 1e-6f, L"rigid pan 0.4 heights/s holds 1.0");
			Assert::AreEqual(1.0f, MotionTarget(true, 0.8f, 0.0f, 1.0f, s), 1e-6f, L"rigid pan 0.8 heights/s holds 1.0");
			// Local motion shear above motionSpeedLo ramps down smoothly to motionFloor.
			Assert::AreEqual(1.0f, MotionTarget(true, 0.0f, 0.1f, 1.0f, s), 1e-6f, L"shear at lo knee: full weight");
			Assert::AreEqual(0.25f + 0.75f * 0.5f, MotionTarget(true, 0.0f, 0.25f, 1.0f, s), 1e-6f, L"shear halfway: smoothstep 0.5");
			Assert::AreEqual(0.25f, MotionTarget(true, 0.0f, 0.4f, 1.0f, s), 1e-6f, L"shear at hi knee: floor");
			Assert::AreEqual(0.25f, MotionTarget(true, 0.0f, 5.0f, 1.0f, s), 1e-6f, L"extreme shear: floor");
			// Continuous confidence ramp (no binary cliff at 0.5) and untrusted frame negative control.
			Assert::AreEqual(0.25f + 0.75f * 0.5f, MotionTarget(true, 0.0f, 0.0f, 0.5f, s), 1e-6f, L"confidence 0.5 scales smoothly");
			Assert::AreEqual(0.25f + 0.75f * 0.49f, MotionTarget(true, 0.0f, 0.0f, 0.49f, s), 1e-6f, L"no binary cliff below 0.5 confidence");
			Assert::AreEqual(0.25f, MotionTarget(false, 0.0f, 0.0f, 1.0f, s), 1e-6f, L"negative control: untrusted frame takes floor");
			// Monotone in shear speed.
			float last = 2.0f;
			for (int i = 0; i <= 50; ++i)
			{
				const float t = MotionTarget(true, 0.0f, i * 0.01f, 1.0f, s);
				Assert::IsTrue(t <= last + 1e-7f);
				last = t;
			}
		}

		TEST_METHOD(MotionSpeedIsGeneralOverSizesAndRates)
		{
			using AdaptiveDownscale::MotionSpeed;
			// The same motion in picture heights per second at 1080p24, 2160p24 (2x the pixels) and
			// 1080p48 (half the pixels per frame): no hard-coded size or rate.
			const float a = MotionSpeed(4.0f, 0.0f, 1080.0f, 1.0f / 24.0f);
			Assert::AreEqual(a, MotionSpeed(8.0f, 0.0f, 2160.0f, 1.0f / 24.0f), 1e-6f);
			Assert::AreEqual(a, MotionSpeed(2.0f, 0.0f, 1080.0f, 1.0f / 48.0f), 1e-6f);
			Assert::AreEqual(5.0f * 24.0f / 1080.0f, MotionSpeed(3.0f, 4.0f, 1080.0f, 1.0f / 24.0f), 1e-6f);
			Assert::AreEqual(0.0f, MotionSpeed(4.0f, 0.0f, 0.0f, 1.0f / 24.0f), L"no crop: no speed");
		}

		TEST_METHOD(MotionStepIsAOnePoleThatResets)
		{
			using namespace AdaptiveDownscale;
			float aAtk24 = 0.0f, aRel24 = 0.0f;
			float aAtk60 = 0.0f, aRel60 = 0.0f;
			float aAtk0 = 0.0f, aRel0 = 0.0f;
			MotionAttackReleaseAlphas(1.0f / 24.0f, 250.0f, aAtk24, aRel24);
			MotionAttackReleaseAlphas(1.0f / 60.0f, 250.0f, aAtk60, aRel60);
			MotionAttackReleaseAlphas(1.0f / 24.0f, 0.0f, aAtk0, aRel0);
			const float exactAtk24 = 1.0f - std::exp(-(1000.0f / 24.0f) / (250.0f / 4.0f));
			const float exactRel24 = 1.0f - std::exp(-(1000.0f / 24.0f) / 250.0f);
			Assert::AreEqual(exactAtk24, aAtk24, 1e-5f, L"fast-attack alpha matches 1 - exp(-dt / (tau/4))");
			Assert::AreEqual(exactRel24, aRel24, 1e-5f, L"smooth-release alpha matches 1 - exp(-dt / tau)");
			Assert::AreEqual(1.0f, aAtk0, 1e-6f, L"0 ms: no attack smoothing");
			Assert::AreEqual(1.0f, aRel0, 1e-6f, L"0 ms: no release smoothing");
			// Same time constant at 24 and 60 fps for BOTH fast-attack and smooth-release over 250 ms.
			float atk24 = 1.0f, atk60 = 1.0f;
			float rel24 = 0.0f, rel60 = 0.0f;
			for (int i = 0; i < 6; ++i)
			{
				atk24 = MotionStepAsymmetric(atk24, 0.0f, aAtk24, aRel24, false);
				rel24 = MotionStepAsymmetric(rel24, 1.0f, aAtk24, aRel24, false);
			}
			for (int i = 0; i < 15; ++i)
			{
				atk60 = MotionStepAsymmetric(atk60, 0.0f, aAtk60, aRel60, false);
				rel60 = MotionStepAsymmetric(rel60, 1.0f, aAtk60, aRel60, false);
			}
			Assert::AreEqual(atk24, atk60, 1e-4f, L"attack framerate invariance");
			Assert::AreEqual(rel24, rel60, 1e-4f, L"release framerate invariance");
			Assert::IsTrue(atk24 < 0.05f && (1.0f - rel24) > 0.30f, L"attack drops strictly faster than release rises");
			Assert::AreEqual(0.25f, MotionStepAsymmetric(1.0f, 0.25f, aAtk24, aRel24, true), 1e-6f,
				L"negative control: reset == true snaps directly to target");
		}

		TEST_METHOD(MotionAdaptiveIsOffByDefaultAndPartOfTheSettings)
		{
			AdaptiveDownscale::Settings a, b;
			Assert::AreEqual(0.0f, a.motionStrength);
			Assert::IsTrue(a == b);
			b.motionStrength = 1.0f;
			Assert::IsFalse(a == b);
			b = a; b.motionSpeedLo = 0.2f; Assert::IsFalse(a == b);
			b = a; b.motionSpeedHi = 0.6f; Assert::IsFalse(a == b);
			b = a; b.motionFloor = 0.5f; Assert::IsFalse(a == b);
			b = a; b.motionSmoothMs = 100.0f; Assert::IsFalse(a == b);
		}

		TEST_METHOD(LumaPrescalerRecognisedBySourceNotName)
		{
			using CustomHookChain::IsLumaPrescaler;
			Assert::IsTrue(IsLumaPrescaler(LoadBundledShader("FSRCNNX_x2_16-0-4-1.glsl")), L"FSRCNNX");
			Assert::IsTrue(IsLumaPrescaler(LoadBundledShader("ArtCNN_C4F16.glsl")), L"ArtCNN");
			for (const char* other : { "CfL_Prediction.glsl", "SSimDownscaler.glsl", "SSimSuperRes.glsl", "NLS.glsl",
				"Temporal sigma-delta.glsl" })
			{
				const std::string src = LoadBundledShader(other);
				Assert::IsFalse(src.empty(), L"bundled shader missing");
				Assert::IsFalse(IsLumaPrescaler(src), std::wstring(other, other + strlen(other)).c_str());
			}
			Assert::IsTrue(IsLumaPrescaler("//!HOOK LUMA\r\n//!BIND HOOKED\r\n//!WIDTH HOOKED.w 2 *\r\n//!HEIGHT HOOKED.h 2 *\r\nvec4 hook() { return HOOKED_tex(HOOKED_pos); }\r\n"),
				L"a HOOKED-form doubler with CRLF");
			Assert::IsFalse(IsLumaPrescaler("//!HOOK LUMA\n//!WIDTH LUMA.w 1.0 *\n//!HEIGHT LUMA.h 1.0 *\n"), L"1x: not a prescaler");
			Assert::IsFalse(IsLumaPrescaler("//!HOOK MAIN\n//!WIDTH MAIN.w 2 *\n"), L"MAIN: not a LUMA prescaler");
			Assert::IsFalse(IsLumaPrescaler("//!HOOK LUMA\n//!SAVE X\n//!WIDTH LUMA.w 2 * 1 +\n"), L"a longer expression");
			Assert::IsFalse(IsLumaPrescaler("//!HOOK CHROMA\n//!WIDTH LUMA.w 2 *\n//!HOOK LUMA\n//!DESC plain\n"),
				L"the size belongs to a CHROMA pass");
		}

		TEST_METHOD(OneAxisUpscaleDropsThePrescalerAndSaysSo)
		{
			OneAxisStageFixture x;
			const pl_hook doubler{}, other{};
			x.prescaler = &doubler;
			std::vector<const pl_hook*> hooks{ &doubler, &other };
			AdaptiveDownscaleStage::Frame f = x.Frame(2560, 1080, 2560, 1440);   // V only
			f.adaptiveUpscale = true;
			x.Run(f, hooks);
			Assert::IsTrue(x.stage.UpscaleThisFrame());
			Assert::IsTrue(x.stage.OneAxisThisFrame());
			Assert::AreEqual(1, x.stage.DroppedPrescalers());
			Assert::AreEqual(size_t(3), hooks.size());
			Assert::IsTrue(hooks[0] == x.module.Measure() && hooks[1] == &other && hooks[2] == x.module.Blend(),
				L"measure, the other hook, blend; the doubler gone");
			const std::vector<std::string> lines = x.stage.StatusLines();
			// No GPU here: the module never measured, so the line says the blend did not run yet (never a claim).
			Assert::IsTrue(HasLine(lines, "Adaptive upscale: not applied") && HasLine(lines, "CNN doubler skipped: one-axis"));
			Assert::AreEqual(1, x.published, L"the new status is published once");
			std::vector<const pl_hook*> again{ &doubler, &other };
			x.Run(f, again);
			Assert::AreEqual(1, x.published, L"unchanged status: not republished");
		}

		TEST_METHOD(BothAxesUpscaleKeepsThePrescaler)
		{
			OneAxisStageFixture x;
			const pl_hook doubler{}, other{};
			x.prescaler = &doubler;
			std::vector<const pl_hook*> hooks{ &doubler, &other };
			AdaptiveDownscaleStage::Frame f = x.Frame(1920, 1080, 2560, 1440);
			f.adaptiveUpscale = true;
			x.Run(f, hooks);
			Assert::IsTrue(x.stage.UpscaleThisFrame());
			Assert::IsFalse(x.stage.OneAxisThisFrame());
			Assert::AreEqual(0, x.stage.DroppedPrescalers());
			Assert::AreEqual(size_t(4), hooks.size());
			Assert::IsTrue(hooks[1] == &doubler, L"the doubler stays");
			Assert::IsTrue(HasLine(x.stage.StatusLines(), "Adaptive upscale: not applied") && !HasLine(x.stage.StatusLines(), "skipped"));
		}

		TEST_METHOD(WidthOnlyUpscaleTakesTheUpscaleForm)
		{
			// The height-only gate missed it; now either axis opens the gate.
			OneAxisStageFixture x;
			std::vector<const pl_hook*> hooks;
			AdaptiveDownscaleStage::Frame f = x.Frame(1920, 1440, 2560, 1440);
			f.adaptiveUpscale = true;
			x.Run(f, hooks);
			Assert::IsTrue(x.stage.UpscaleThisFrame());
			Assert::IsTrue(x.stage.OneAxisThisFrame());
			Assert::AreEqual(0, x.stage.DroppedPrescalers(), L"no prescaler in the list");
			Assert::IsTrue(HasLine(x.stage.StatusLines(), "Adaptive upscale: not applied") && !HasLine(x.stage.StatusLines(), "skipped"));
		}

		TEST_METHOD(UpscaleOffOrSlotOffIsUnchanged)
		{
			OneAxisStageFixture x;
			const pl_hook doubler{};
			x.prescaler = &doubler;
			std::vector<const pl_hook*> hooks{ &doubler };
			AdaptiveDownscaleStage::Frame f = x.Frame(2560, 1080, 2560, 1440);
			x.Run(f, hooks);   // adaptive_upscale off
			Assert::AreEqual(size_t(1), hooks.size());
			Assert::IsFalse(x.stage.UpscaleThisFrame());
			Assert::IsTrue(x.stage.StatusLines().empty());
			Assert::AreEqual(0, x.published);
			f.adaptiveUpscale = true;
			f.slotRuns = false;   // the Original pathway
			x.Run(f, hooks);
			Assert::AreEqual(size_t(1), hooks.size());
			Assert::IsFalse(x.stage.OneAxisThisFrame());
			Assert::IsTrue(x.stage.StatusLines().empty());
		}

		TEST_METHOD(MotionAdaptiveStatusIsVisibleWithoutVectors)
		{
			OneAxisStageFixture x;
			static int dummyGrainTex = 0;
			x.host.acquire = [](VpSkeleton::ProductId id, uint64_t, const VpSkeleton::VariantKey&)
			{
				VpSkeleton::AcquireResult r;
				if (id == VpSkeleton::kP10gGrainLevel)
				{
					r.status = VpSkeleton::AcquireStatus::Reused;
					r.gpu.resource = &dummyGrainTex;
					r.gpu.width = 1;
					r.gpu.height = 1;
				}
				return r;
			};
			std::vector<const pl_hook*> hooks;
			AdaptiveDownscaleStage::Frame f = x.Frame(3840, 2160, 2560, 1440);
			f.adaptiveDownscale = true;
			x.Run(f, hooks);
			Assert::IsTrue(x.stage.StatusLines().empty(), L"off: no line");
			x.settings.motionStrength = 1.0f;
			hooks.clear();
			x.Run(f, hooks);
			Assert::IsTrue(HasLine(x.stage.StatusLines(), "Motion-adapted blend: idle"), L"no silent fallback: the module has not measured");
			f.slotRuns = false;
			hooks.clear();
			x.Run(f, hooks);
			Assert::IsTrue(x.stage.StatusLines().empty(), L"slot off: nothing");
		}

		// ---- CF-2 B1 (refs/123 v2 N1.2 / N1.4): the hybrid law, the edge / grain seams, the motion fallbacks ----
		// GPU rows the W4 build must prove (not provable on the CPU): (G1) the published kEdgeMap sampled at the output
		// pixel's source position (AD_EDGE_PUBLISHED) gives the private term's ramp within FIX-UPS-edge's domain note;
		// (G2) the shader motion floor (AD_MOTION_FLOOR) gives the CPU Weight() below; (G3) coded-input grain bands
		// (flat / dark-flat >= 0.95, texture >= 0.90 retention) on a real encode; (G4) OriginalPathwayByteIdenticalToBill
		// unchanged; (G5) AdaptiveUpscaleBlendsCnnAndFaithfulByGrain with the edge term now in the law.

		TEST_METHOD(HybridBaseRatioIsGeneralOverOutputRatiosAndUnequalAxes)
		{
			using AdaptiveDownscale::UpscaleBaseRatioOf;
			// No prescaler (PRE_KERNEL = the native source): ratio 1 whatever the output ratio, equal or unequal axes.
			const float ratios[][2] = { { 1.48f, 1.48f }, { 2.0f, 2.0f }, { 2.22f, 2.22f }, { 3.0f, 3.0f }, { 3.75f, 3.75f },
				{ 1.48f, 2.22f }, { 3.75f, 1.48f }, { 2.0f, 3.0f }, { 1.0f, 2.0f }, { 2.0f, 1.0f } };
			const float nw = 1024.0f, nh = 576.0f;
			for (const auto& r : ratios)
			{
				const int dw = static_cast<int>(std::lround(nw * r[0])), dh = static_cast<int>(std::lround(nh * r[1]));
				const std::wstring m = L"output ratio " + std::to_wstring(r[0]) + L" x " + std::to_wstring(r[1]);
				Assert::AreEqual(1, UpscaleBaseRatioOf(nw, nh, nw, nh, dw, dh), m.c_str());
				// A 2x LUMA prescaler (the CNN evaluation arm): ratio 2 at every output ratio.
				Assert::AreEqual(2, UpscaleBaseRatioOf(nw, nh, 2.0f * nw, 2.0f * nh, dw, dh), m.c_str());
				// Any other PRE_KERNEL size: not applied (the visible "not applied" line, never a guessed ratio).
				Assert::AreEqual(0, UpscaleBaseRatioOf(nw, nh, 1.5f * nw, 1.5f * nh, dw, dh), m.c_str());
				Assert::AreEqual(0, UpscaleBaseRatioOf(nw, nh, 2.0f * nw, nh, dw, dh), (m + L": a one-axis prescale").c_str());
			}
			// SC-20 (PROD-BUG-4): derived half-texel (<= 0.5 px) tolerance matching HALVE_BODY, not 1% relative!
			// 1080p with 2x prescaler: within <= 0.5 px passes, ±2 px (previously accepted by 0.01f!) rejects.
			Assert::AreEqual(2, UpscaleBaseRatioOf(1920.0f, 1080.0f, 3840.25f, 2160.25f, 3840, 2160),
				L"1080p 2x within <= 0.5 px tolerance: ratio 2");
			Assert::AreEqual(2, UpscaleBaseRatioOf(1920.0f, 1080.0f, 3839.75f, 2159.75f, 3840, 2160),
				L"1080p 2x within -0.25 px tolerance: ratio 2");
			Assert::AreEqual(0, UpscaleBaseRatioOf(1920.0f, 1080.0f, 3840.0f, 2162.0f, 3840, 2160),
				L"1080p 2x +2 px mismatch (> 0.5 px): must reject (0)");
			Assert::AreEqual(0, UpscaleBaseRatioOf(1920.0f, 1080.0f, 3840.0f, 2158.0f, 3840, 2160),
				L"1080p 2x -2 px mismatch (> 0.5 px): must reject (0)");
			Assert::AreEqual(0, UpscaleBaseRatioOf(1920.0f, 1080.0f, 3842.0f, 2160.0f, 3840, 2160),
				L"1080p 2x +2 px width mismatch (> 0.5 px): must reject (0)");
			// 4K 2x prescaler with ±10 px mismatch (0.23% < old 1%): must reject!
			Assert::AreEqual(0, UpscaleBaseRatioOf(3840.0f, 2160.0f, 7680.0f, 4330.0f, 7680, 4320),
				L"4K 2x +10 px mismatch (> 0.5 px): must reject (0)");
			Assert::AreEqual(0, UpscaleBaseRatioOf(3840.0f, 2160.0f, 7680.0f, 4310.0f, 7680, 4320),
				L"4K 2x -10 px mismatch (> 0.5 px): must reject (0)");
			// 1x native boundary: ±0.25 px passes, ±2 px rejects.
			Assert::AreEqual(1, UpscaleBaseRatioOf(1920.0f, 1080.0f, 1920.25f, 1080.25f, 3840, 2160),
				L"1080p 1x within <= 0.5 px tolerance: ratio 1");
			Assert::AreEqual(0, UpscaleBaseRatioOf(1920.0f, 1080.0f, 1920.0f, 1082.0f, 3840, 2160),
				L"1080p 1x +2 px mismatch (> 0.5 px): must reject (0)");
			Assert::AreEqual(0, UpscaleBaseRatioOf(1920.0f, 1080.0f, 1920.0f, 1078.0f, 3840, 2160),
				L"1080p 1x -2 px mismatch (> 0.5 px): must reject (0)");
			// LOW #16: non-finite nativeW / nativeH / preW / preH must return 0 cleanly.
			const float qnan = std::numeric_limits<float>::quiet_NaN();
			Assert::AreEqual(0, UpscaleBaseRatioOf(qnan, 1080.0f, 1920.0f, 1080.0f, 3840, 2160),
				L"non-finite nativeW must return 0");
			Assert::AreEqual(0, UpscaleBaseRatioOf(1920.0f, qnan, 1920.0f, 1080.0f, 3840, 2160),
				L"non-finite nativeH must return 0");
			// No upscale on either axis: 0 (the downscale and native forms are untouched).
			Assert::AreEqual(0, UpscaleBaseRatioOf(nw, nh, nw, nh, static_cast<int>(nw), static_cast<int>(nh)));
			Assert::AreEqual(0, UpscaleBaseRatioOf(nw, nh, nw, nh, 512, 288));
			// The gate agrees on unequal axes (either axis upscaled; the other 1:1 = one axis).
			Assert::IsTrue(AdaptiveDownscale::UpscaleAxesOf(1024, 576, 3840, 853).any);
			Assert::IsFalse(AdaptiveDownscale::UpscaleAxesOf(1024, 576, 3840, 853).oneAxis);
			Assert::IsTrue(AdaptiveDownscale::UpscaleAxesOf(1024, 576, 3840, 576).oneAxis);
		}

		TEST_METHOD(HybridWeightOrderMotionAfterTheClampAndTheEdgeTerm)
		{
			using namespace HybridBlend;
			Terms t;
			Assert::AreEqual(1.0f, Weight(t), L"defaults: the sharp branch");
			t.wBase = 1.6f;   // an over-unity setting x bitrate term clamps first ...
			t.motion = 0.5f;  // ... then the motion term scales (today's order)
			Assert::AreEqual(0.5f, Weight(t), 1e-6f);
			// Owner-confirmed H4 polarity (C2-scaler-rebase.md:35): eg = 1 - (1 - e)(1 - g) (clean edges lean SHARP; grain lean only).
			t.wBase = 0.8f;
			t.edge = 0.25f;
			t.grain = 0.5f;
			t.motion = 1.0f;
			Assert::AreEqual(0.8f * (1.0f - 0.75f * 0.5f), Weight(t), 1e-6f, L"eg = 1 - (1 - e)(1 - g)");
			t.edge = 1.0f;
			Assert::AreEqual(0.8f, Weight(t), 1e-6f, L"full edge leans SHARP (eg = 1.0 even when grainy)");
			t.edge = 2.0f;
			Assert::AreEqual(0.8f, Weight(t), 1e-6f, L"e clamps to 1");
			t.edge = -1.0f;
			Assert::AreEqual(0.4f, Weight(t), 1e-6f, L"e clamps to 0 -> eg = g = 0.5 -> w = 0.4");
			t.edge = 0.0f;
			t.grain = 0.0f;
			Assert::AreEqual(0.0f, Weight(t), 1e-6f, L"flat heavy grain (e=0, g=0) leans fully alias-safe");
			Assert::AreEqual(0.3f, MotionTerm(true, 0.3f, 0.25f), 1e-6f, L"valid vectors: the map's factor");
			Assert::AreEqual(0.25f, MotionTerm(false, 0.9f, 0.25f), 1e-6f, L"no or invalid vectors: the floor (alias-safe lean)");
			Assert::AreEqual(1.0f, MotionTerm(false, 0.0f, 3.0f), L"the floor clamps");
			// Monotone: more edge NEVER lowers sharp weight; more grain (lower g) NEVER raises sharp weight.
			for (int i = 0; i < 20; ++i)
			{
				Terms a, b;
				a.wBase = b.wBase = 0.9f;
				a.grain = b.grain = 0.4f;
				a.edge = i * 0.05f;
				b.edge = a.edge + 0.05f;
				Assert::IsTrue(Weight(b) >= Weight(a) - 1e-7f, L"clean edges monotonically lean sharp");
			}
			// The GLSL text is the same law (order and clamps).
			const std::string glsl = WeightGlsl();
			Assert::IsTrue(glsl.find("float eg = 1.0 - (1.0 - ec) * (1.0 - gc);") != std::string::npos);
			Assert::IsTrue(glsl.find("clamp(w_base * eg, 0.0, 1.0) * clamp(m, 0.0, 1.0)") != std::string::npos);
		}

		TEST_METHOD(HybridBlendPassesBtbWtwAndTwelveBitCodes)
		{
			using namespace HybridBlend;
			const float kw[3] = { 0.2627f, 0.6780f, 0.0593f };   // BT.2020 luma weights (the probe is R = G = B)
			const float ws[] = { 0.0f, 0.25f, 0.5f, 0.75f, 1.0f };
			// Below black (40 of 1023 < 64) and above white (960, 1023 > 940): no clamp of the output, exact through the blend.
			const float probes[] = { 4.0f / 1023.0f, 40.0f / 1023.0f, 960.0f / 1023.0f, 1023.0f / 1023.0f };
			for (float w : ws)
				for (float v : probes)
				{
					Assert::AreEqual(v, BlendLuma(v, v, w), L"equal branches: the code itself");
					const float sharp[3] = { v, v, v }, safe[3] = { v, v, v };
					float out[3];
					BlendRgb(sharp, safe, kw, w, out);
					for (int c = 0; c < 3; ++c)
						Assert::AreEqual(v, out[c], 1e-7f, L"BTB and WTW survive exactly");
				}
			// An excursion between branches stays where the branches put it (no 0..1 clamp, no limited-range clamp).
			Assert::AreEqual(-0.02f, BlendLuma(-0.02f, -0.02f, 0.3f), 1e-7f);
			Assert::AreEqual(1.03f, BlendLuma(1.05f, 1.01f, 0.5f), 1e-6f);
			// 12-bit ramp 0..4095: equal branches exact; a one-code branch difference lands between the two codes.
			for (int code = 0; code <= 4095; ++code)
			{
				const float v = code / 4095.0f;
				const int up = (std::min)(code + 1, 4095);
				const float v1 = up / 4095.0f;
				for (float w : ws)
				{
					Assert::AreEqual(code, static_cast<int>(std::lround(BlendLuma(v, v, w) * 4095.0f)));
					const float y = BlendLuma(v, v1, w) * 4095.0f;
					Assert::IsTrue(y >= code - 1e-3f && y <= up + 1e-3f);
				}
			}
		}

		TEST_METHOD(HybridGrainRetentionIsTheWeightedBranchMixCpuModel)
		{
			// S3-B1: Convolve synthetic 2D passband film grain patches through real KernelTable.h scalers
			// (Lanczos(3) sharp vs Hermite & CatmullRom alias-safe via ScalerReference::Resample, zero invented
			// safeGain literals!) across flat, dark-flat, and texture zones and across BOTH static (m = 1.0)
			// and fast-motion / missing-vector (m = motionFloor, m = 0.0) weights. Verify two-sided retention
			// against the analytical weighted branch mix: [0.95, maxRet] on flat / dark-flat, [0.90, maxRet] on texture,
			// maxRet = min(1.05, peak sharp passband power + 0.01) (derived below), plus a box-blur grain-wiping
			// negative control.
			// SW-SCALE S04 F2 (follow-up row 2): the grain used to sit at [0.083 pi, 0.208 pi], where Lanczos(3), Hermite and
			// Catmull-Rom are all near unit gain, so the blend weight did not matter and a module blending at the wrong
			// weight passed; the "1.08x mutant" scaled the test's own number. Now:
			//  - the grain band is DERIVED from the kernel responses: the frequencies where the sharp kernel still passes the
			//    grain (1-D power >= 0.95, the flat retention floor) and BOTH alias-safe kernels keep at most 0.95 of the
			//    sharp kernel's 1-D power, so that a pure alias-safe blend where the law asks for the sharp branch lands
			//    below the floor on a 2-D mode (amplitude ratio <= 0.95);
			//  - the frequencies are whole cycles over the measured interior (period = its span in source pixels), so
			//    the cross terms of different modes cancel exactly over it and the analytic mix is the right denominator;
			//  - the expected weight comes from the test-side oracle HybridWeightOracle.h (the law re-implemented in double
			//    from the settings, never calling HybridBlend), and the mutant is a PRODUCTION-SETTINGS mutation: the blend
			//    run through HybridBlend::Weight with the upscale weight setting w_base at 0 (pure alias-safe), normalised by
			//    the oracle's expectation for the true settings. It must leave the bars at some grid point of every zone.
			using namespace HybridBlend;
			const int sw = 48, sh = 48, ow = 96, oh = 96;
			const int margin = 8;                     // output pixels skipped at each edge (> Lanczos(3) reach x 2)
			const int period = (ow - 2 * margin) / 2;  // the measured interior's span in source pixels (40)

			ScalerKernels::Spec sharpSpec;
			sharpSpec.kind = ScalerKernels::Kind::Lanczos;
			sharpSpec.radius = 3;
			ScalerKernels::Spec safeSpecs[2] = {};
			safeSpecs[0].kind = ScalerKernels::Kind::Hermite;
			safeSpecs[0].radius = 2;
			safeSpecs[1].kind = ScalerKernels::Kind::CatmullRom;
			safeSpecs[1].radius = 2;

			// SC-02 / HIGH #7 (PRINCIPLE #35 & C2 S7): derive passband ceiling and ONE analytical weighted-mix
			// denominator directly from ScalerKernels::Weight complex 2D frequency response (<= 1.05 across ALL bands).
			struct ComplexGain { double re; double im; };
			auto gain1DComplex = [](const ScalerKernels::Spec& spec, double omega) -> ComplexGain {
				const int r = static_cast<int>(std::ceil(ScalerKernels::Radius(spec))) + 1;
				double re = 0.0, im = 0.0, wsum = 0.0;
				for (int n = -r; n <= r; ++n)
				{
					const double d = static_cast<double>(n) - 0.25;
					const double wt = ScalerKernels::Weight(spec, d);
					wsum += wt;
					re += wt * std::cos(omega * d);
					im += wt * std::sin(omega * d);
				}
				return { re / wsum, im / wsum };
			};
			auto power1D = [&](const ScalerKernels::Spec& spec, double omega) {
				const ComplexGain g = gain1DComplex(spec, omega);
				return g.re * g.re + g.im * g.im;
			};
			auto mulC = [](ComplexGain a, ComplexGain b) -> ComplexGain {
				return { a.re * b.re - a.im * b.im, a.re * b.im + a.im * b.re };
			};
			double maxSharpPassband = 0.0;
			for (int wi = 0; wi <= 40; ++wi)
				maxSharpPassband = (std::max)(maxSharpPassband, power1D(sharpSpec, 3.14159265358979323846 * static_cast<double>(wi) / 40.0));
			const double derivedMaxRet = (std::min)(1.05, maxSharpPassband + 0.01);
			Assert::IsTrue(derivedMaxRet <= 1.05 && derivedMaxRet > 1.0,
				L"SC-02: derived passband ceiling must be <= 1.05 (PRINCIPLE #35)");

			// F2: the grain band, from the kernel responses (whole cycles per `period` source pixels, below Nyquist).
			const double kFloor = 0.95;   // the flat / dark-flat retention floor
			std::vector<int> band;
			for (int m = 1; 2 * m < period; ++m)
			{
				const double om = 6.28318530717958647692 * static_cast<double>(m) / static_cast<double>(period);
				const double ps = power1D(sharpSpec, om);
				bool differs = ps >= kFloor;
				for (const ScalerKernels::Spec& safeSpec : safeSpecs)
					differs = differs && power1D(safeSpec, om) <= kFloor * ps;
				if (differs)
					band.push_back(m);
			}
			Assert::IsTrue(band.size() >= 4, L"F2: the kernels must differ on at least four whole-cycle frequencies");
			int pick[4] = {};
			for (int j = 0; j < 4; ++j)
				pick[j] = band[static_cast<size_t>(std::lround(j * (band.size() - 1) / 3.0))];

			struct Harmonic { double wx; double wy; double ph; };
			Harmonic modes[16] = {};
			uint32_t rng = 0x9e3779b9u;
			for (int k = 0; k < 16; ++k)
			{
				rng = rng * 1664525u + 1013904223u;
				modes[k].wx = 6.28318530717958647692 * static_cast<double>(pick[k % 4]) / static_cast<double>(period);
				modes[k].wy = 6.28318530717958647692 * static_cast<double>(pick[(k / 4) % 4]) / static_cast<double>(period);
				modes[k].ph = 6.28318530717958647692 * ((static_cast<double>(rng >> 8) + 0.5) / 16777216.0);
			}
			const double sigmaGrain = 4.0 / 1023.0;
			const double ampScale = sigmaGrain / std::sqrt(8.0);   // 16 cosines -> variance = 16/2 = 8
			auto evalGrain = [&](double sxPos, double syPos) -> double {
				double s = 0.0;
				for (int k = 0; k < 16; ++k)
					s += std::cos(modes[k].wx * sxPos + modes[k].wy * syPos + modes[k].ph);
				return s * ampScale;
			};

			ScalerReference::Image gtGrain2x(ow, oh);
			double gtEnergy = 0.0;
			for (int qy = margin; qy < oh - margin; ++qy)
				for (int qx = margin; qx < ow - margin; ++qx)
				{
					const double g = evalGrain((qx + 0.5) * 0.5, (qy + 0.5) * 0.5);
					gtGrain2x.at(qx, qy) = g;
					gtEnergy += g * g;
				}
			Assert::IsTrue(gtEnergy > 0.0);

			struct Band { const wchar_t* name; double base; double texture; double minRet; double maxRet; };
			const Band bands[] = {
				{ L"flat", 512.0 / 1023.0, 0.0, kFloor, derivedMaxRet },
				{ L"dark flat", 80.0 / 1023.0, 0.0, kFloor, derivedMaxRet },
				{ L"texture", 512.0 / 1023.0, 0.06, 0.90, derivedMaxRet }
			};

			// Sobel gradient (8-bit codes) of a source image, so blend weights w(x,y) are content-adaptive per pixel
			// (preventing fixed-w linear outNoisy - outClean cancellation!). The production edge term is EdgeRamp of it;
			// the oracle's is HybridWeightOracle::Smoothstep of the same gradient, in double.
			auto sobelGrad8 = [](const ScalerReference::Image& img, int sx, int sy) -> double {
				auto atC = [&](int x, int y) {
					return img.at((std::max)(0, (std::min)(img.w - 1, x)), (std::max)(0, (std::min)(img.h - 1, y)));
				};
				const double gx = -atC(sx - 1, sy - 1) - 2.0 * atC(sx - 1, sy) - atC(sx - 1, sy + 1)
					+ atC(sx + 1, sy - 1) + 2.0 * atC(sx + 1, sy) + atC(sx + 1, sy + 1);
				const double gy = -atC(sx - 1, sy - 1) - 2.0 * atC(sx, sy - 1) - atC(sx + 1, sy - 1)
					+ atC(sx - 1, sy + 1) + 2.0 * atC(sx, sy + 1) + atC(sx + 1, sy + 1);
				return 0.25 * std::hypot(gx, gy) * 255.0;
			};

			// The settings (AdaptiveDownscale defaults the oracle mirrors) and the production-settings mutant.
			HybridWeightOracle::Law law;   // wBase 1, edge 8 .. 40
			const float kMotionFloor = 0.25f;
			const float kMutantWBase = 0.0f;   // the upscale weight setting at 0: the alias-safe branch alone

			float wMin = 1.0f, wMax = 0.0f;
			for (const ScalerKernels::Spec& safeSpec : safeSpecs)
			{
				auto mixAnalyticRms = [&](double wBlend) -> double {
					double energy = 0.0;
					for (int k = 0; k < 16; ++k)
					{
						const ComplexGain hs = mulC(gain1DComplex(sharpSpec, modes[k].wx), gain1DComplex(sharpSpec, modes[k].wy));
						const ComplexGain hf = mulC(gain1DComplex(safeSpec, modes[k].wx), gain1DComplex(safeSpec, modes[k].wy));
						const double re = wBlend * hs.re + (1.0 - wBlend) * hf.re;
						const double im = wBlend * hs.im + (1.0 - wBlend) * hf.im;
						energy += 0.5 * ampScale * ampScale * (re * re + im * im);
					}
					return std::sqrt(energy);
				};
				for (const Band& b : bands)
				{
					ScalerReference::Image cleanSrc(sw, sh), noisySrc(sw, sh);
					for (int y = 0; y < sh; ++y)
						for (int x = 0; x < sw; ++x)
						{
							const double base = b.base + b.texture * std::sin((x + 0.5) * 0.41) * std::cos((y + 0.5) * 0.37);
							cleanSrc.at(x, y) = base;
							noisySrc.at(x, y) = base + evalGrain(x + 0.5, y + 0.5);
						}

					const ScalerReference::Image sharpClean = ScalerReference::Resample(cleanSrc, ow, oh, sharpSpec);
					const ScalerReference::Image sharpNoisy = ScalerReference::Resample(noisySrc, ow, oh, sharpSpec);
					const ScalerReference::Image safeClean = ScalerReference::Resample(cleanSrc, ow, oh, safeSpec);
					const ScalerReference::Image safeNoisy = ScalerReference::Resample(noisySrc, ow, oh, safeSpec);

					// Negative control 1: heavy 11x11 spatial box wipe fails lower bound (< minRet - 0.15).
					double wipedEnergy = 0.0;
					for (int qy = margin; qy < oh - margin; ++qy)
						for (int qx = margin; qx < ow - margin; ++qx)
						{
							double boxDiff = 0.0;
							for (int dy = -5; dy <= 5; ++dy)
								for (int dx = -5; dx <= 5; ++dx)
									boxDiff += safeNoisy.at(qx + dx, qy + dy) - safeClean.at(qx + dx, qy + dy);
							boxDiff /= 121.0;
							wipedEnergy += boxDiff * boxDiff;
						}
					Assert::IsTrue(std::sqrt(wipedEnergy / gtEnergy) < b.minRet - 0.15,
						L"negative control: spatial grain wipe must fail ground-truth retention lower bound");

					// Content-adaptive per-pixel weights (noisy vs clean Sobel edges) + the production-settings mutant.
					bool mutantCaught = false;
					std::wstring mutantSeen;
					for (int gi = 0; gi <= 4; ++gi)
						for (int mi = 0; mi <= 4; ++mi)
						{
							const double g = gi * 0.25;
							const double mOracle = mi < 4 ? HybridWeightOracle::Unit(mi / 3.0) :
								HybridWeightOracle::MotionFloorTerm(kMotionFloor, 1.0);
							double blendEnergy = 0.0, mutantEnergy = 0.0, sumW = 0.0, sumOracle = 0.0;
							int count = 0;
							for (int qy = margin; qy < oh - margin; ++qy)
								for (int qx = margin; qx < ow - margin; ++qx)
								{
									const int sx = qx / 2, sy = qy / 2;
									const double gradN = sobelGrad8(noisySrc, sx, sy);
									const double gradC = sobelGrad8(cleanSrc, sx, sy);
									Terms tNoisy, tClean;
									tNoisy.wBase = tClean.wBase = static_cast<float>(law.wBase);
									tNoisy.edge = EdgeRamp(static_cast<float>(gradN), static_cast<float>(law.edgeLo), static_cast<float>(law.edgeHi));
									tClean.edge = EdgeRamp(static_cast<float>(gradC), static_cast<float>(law.edgeLo), static_cast<float>(law.edgeHi));
									tNoisy.grain = tClean.grain = static_cast<float>(g);
									tNoisy.motion = tClean.motion = MotionTerm(mi < 4, mi / 3.0f, kMotionFloor);
									const float wN = Weight(tNoisy);
									const float wC = Weight(tClean);
									Terms mNoisy = tNoisy, mClean = tClean;
									mNoisy.wBase = mClean.wBase = kMutantWBase;
									const float wMutN = Weight(mNoisy);
									const float wMutC = Weight(mClean);
									wMin = (std::min)(wMin, wN);
									wMax = (std::max)(wMax, wN);
									sumW += static_cast<double>(wN);
									sumOracle += HybridWeightOracle::Weight(law.wBase,
										HybridWeightOracle::Smoothstep(law.edgeLo, law.edgeHi, gradN), g, mOracle);
									const float sN = static_cast<float>(sharpNoisy.at(qx, qy));
									const float fN = static_cast<float>(safeNoisy.at(qx, qy));
									const float sC = static_cast<float>(sharpClean.at(qx, qy));
									const float fC = static_cast<float>(safeClean.at(qx, qy));
									const double gOut = static_cast<double>(BlendLuma(sN, fN, wN)) - static_cast<double>(BlendLuma(sC, fC, wC));
									const double gMut = static_cast<double>(BlendLuma(sN, fN, wMutN)) - static_cast<double>(BlendLuma(sC, fC, wMutC));
									blendEnergy += gOut * gOut;
									mutantEnergy += gMut * gMut;
									++count;
								}
							const double meanW = sumW / static_cast<double>(count);
							const double meanOracle = sumOracle / static_cast<double>(count);
							// The production law at the true settings agrees with the oracle (fp32 law: <= 8 roundings of unit-range
							// values, 4.8e-7; the float gradient moves the ramp by < 1e-6): 1e-5 bounds it.
							Assert::IsTrue(std::fabs(meanW - meanOracle) <= 1e-5,
								(std::wstring(b.name) + L": production mean weight " + std::to_wstring(meanW) + L" vs oracle " +
									std::to_wstring(meanOracle)).c_str());
							const double denom = mixAnalyticRms(meanOracle);
							const double retention = std::sqrt(blendEnergy / static_cast<double>(count)) / denom;
							const double mutantRet = std::sqrt(mutantEnergy / static_cast<double>(count)) / denom;
							Assert::IsTrue(retention >= b.minRet && retention <= b.maxRet,
								(std::wstring(b.name) + L" content-adaptive grain retention out of bounds: " +
									std::to_wstring(retention) + L" at meanW=" + std::to_wstring(meanW)).c_str());
							if (mutantRet < b.minRet || mutantRet > b.maxRet)
								mutantCaught = true;
							else
								mutantSeen += L" " + std::to_wstring(mutantRet);
						}
					// Negative control (rule 14): the production-settings mutant (w_base 0) leaves the bars in this zone.
					Assert::IsTrue(mutantCaught,
						(L"F2 negative control: the w_base = 0 production-settings mutant must fail the " + std::wstring(b.name) +
							L" retention bars at some grid point (retentions:" + mutantSeen + L")").c_str());
				}
			}
			Assert::AreEqual(0.0f, wMin, L"the grid reaches w = 0 (the alias-safe branch alone)");
			Assert::AreEqual(1.0f, wMax, L"the grid reaches w = 1 (the sharp branch alone)");
		}

		// CF-2 switch-over + M1#1 (WAIVER): the stage acquires kP10gGrainLevel and kP3AnalysisField (each once per
		// 2-axis upscale frame, default key); the edge term is the module measure's own kEdgeMap stage variant (S18),
		// so the stage asks no kEdgeMap. Name kept (rule 12).
		TEST_METHOD(HybridEdgeSeamAsksOncePerFrameForTheStageVariant)
		{
			OneAxisStageFixture x;
			int p10gAsks = 0, p3Asks = 0, edgeAsks = 0, otherAsks = 0, motionReads = 0;
			VpSkeleton::VariantKey p10gKey, p3Key;
			uint64_t p10gSeq = 0, p3Seq = 0;
			x.host.acquire = [&](VpSkeleton::ProductId id, uint64_t seq, const VpSkeleton::VariantKey& key)
			{
				if (id == VpSkeleton::kP10gGrainLevel)
				{
					++p10gAsks;
					p10gKey = key;
					p10gSeq = seq;
				}
				else if (id == VpSkeleton::kP3AnalysisField)
				{
					++p3Asks;
					p3Key = key;
					p3Seq = seq;
				}
				else if (id == VpSkeleton::kEdgeMap)
					++edgeAsks;
				else
					++otherAsks;
				VpSkeleton::AcquireResult r;
				r.cause = VpSkeleton::AcquireCause::VariantUndeclared;   // not served: the grain / motion floor
				return r;
			};
			x.host.motion = [&]() { ++motionReads; return AdaptiveDownscaleStage::MotionSource(); };
			std::vector<const pl_hook*> hooks;
			AdaptiveDownscaleStage::Frame f = x.Frame(1920, 1080, 2560, 1440);
			f.adaptiveUpscale = true;
			x.Run(f, hooks);
			Assert::AreEqual(1, p10gAsks, L"one Acquire per frame for kP10gGrainLevel");
			Assert::AreEqual(1, p3Asks, L"one Acquire per frame for kP3AnalysisField");
			Assert::AreEqual(0, edgeAsks, L"the stage asks no kEdgeMap (the module measure's stage variant, S18)");
			Assert::AreEqual(0, otherAsks, L"no other product Acquire calls");
			Assert::AreEqual(0, motionReads, L"declined kP3AnalysisField does not fall back to host.motion");
			Assert::IsTrue(p10gKey.IsDefault(), L"the default key for kP10gGrainLevel");
			Assert::IsTrue(p3Key.IsDefault(), L"the default key for kP3AnalysisField");
			Assert::IsTrue(p10gSeq == 3);
			Assert::IsTrue(p3Seq == 3);
			Assert::IsFalse(x.stage.GrainTerm().published);
			Assert::IsTrue(x.stage.GrainTerm().cause.find("variant not served by the owner") != std::string::npos);
			Assert::IsTrue(HasLine(x.stage.StatusLines(), "Adaptive upscale grain: no grain level (alias-safe weight; kP10gGrainLevel"),
				L"no silent fallback: the grain floor is on the status");
			Assert::IsFalse(HasLine(x.stage.StatusLines(), "private interim"));
			f.sourceSequence = 4;
			hooks.clear();
			x.Run(f, hooks);
			Assert::AreEqual(2, p10gAsks);
			Assert::AreEqual(2, p3Asks);
			Assert::AreEqual(0, otherAsks);
			Assert::AreEqual(0, motionReads);
			// W4-3d G9: the downscale form asks once per frame for kP10gGrainLevel (default key), never kP3AnalysisField.
			AdaptiveDownscaleStage::Frame d = x.Frame(3840, 2160, 2560, 1440);
			d.adaptiveDownscale = true;
			hooks.clear();
			x.Run(d, hooks);
			Assert::AreEqual(3, p10gAsks, L"W4-3d G9: downscale asks once per frame for kP10gGrainLevel");
			Assert::AreEqual(2, p3Asks, L"the downscale form is unchanged: no P3 upscale Acquire ask");
			Assert::IsFalse(HasLine(x.stage.StatusLines(), "Adaptive upscale grain"));
		}

		// CF-2 switch-over (WAIVER): a published kP10gGrainLevel clears the grain floor's cause and line; an Ok result without a
		// texture is not published. The InterimLine checks are deleted with InterimLine. Name kept (rule 12).
		TEST_METHOD(HybridPublishedEdgeClearsItsInterimCause)
		{
			OneAxisStageFixture x;
			static int dummyTexture = 0;
			x.host.acquire = [](VpSkeleton::ProductId, uint64_t, const VpSkeleton::VariantKey&)
			{
				VpSkeleton::AcquireResult r;
				r.status = VpSkeleton::AcquireStatus::Reused;
				r.gpu.resource = &dummyTexture;   // never sampled here (no GPU): only the seam's choice is checked
				return r;
			};
			std::vector<const pl_hook*> hooks;
			AdaptiveDownscaleStage::Frame f = x.Frame(1920, 1080, 2560, 1440);
			f.adaptiveUpscale = true;
			x.Run(f, hooks);
			Assert::IsTrue(x.stage.GrainTerm().published, L"published: the module reads kP10gGrainLevel");
			Assert::IsTrue(x.stage.GrainTerm().cause.empty());
			Assert::IsFalse(HasLine(x.stage.StatusLines(), "Adaptive upscale grain"), L"published: no grain-floor line");
			Assert::IsFalse(x.stage.Fallback().reason.find("no grain level") != std::string::npos);
			// An Ok result without a texture is not published.
			x.host.acquire = [](VpSkeleton::ProductId, uint64_t, const VpSkeleton::VariantKey&)
			{
				VpSkeleton::AcquireResult r;
				r.status = VpSkeleton::AcquireStatus::Reused;
				return r;
			};
			f.sourceSequence = 4;
			hooks.clear();
			x.Run(f, hooks);
			Assert::IsFalse(x.stage.GrainTerm().published);
			Assert::IsTrue(HasLine(x.stage.StatusLines(), "kP10gGrainLevel has no GPU texture"));
		}

		TEST_METHOD(HybridMotionFallbacksNameTheirCause)
		{
			using AdaptiveDownscaleStage::MotionDiscontinuity;
			Assert::AreEqual("motion vectors off", MotionDiscontinuity(false, false, true, true, 3, 4));
			Assert::AreEqual("NLS active", MotionDiscontinuity(true, true, true, true, 3, 4));
			Assert::AreEqual("resync", MotionDiscontinuity(true, false, true, true, 5, 4));
			Assert::AreEqual("dropped source frames", MotionDiscontinuity(true, false, true, true, 3, 5));
			Assert::AreEqual("no live estimate", MotionDiscontinuity(true, false, false, true, 3, 4));
			Assert::IsNull(MotionDiscontinuity(true, false, true, true, 3, 4), L"the next frame with a live estimate");
			Assert::IsNull(MotionDiscontinuity(true, false, true, false, 0, 9), L"the first frame has no history");

			// The stage: adaptive_motion on, the upscale form; the cause is on the status and on the Fallbacks entry.
			OneAxisStageFixture x;
			x.settings.motionStrength = 1.0f;
			static int tex = 0;
			bool live = false;
			x.host.acquire = [&](VpSkeleton::ProductId id, uint64_t, const VpSkeleton::VariantKey&)
			{
				VpSkeleton::AcquireResult r;
				if (id == VpSkeleton::kP10gGrainLevel)
				{
					r.status = VpSkeleton::AcquireStatus::Reused;
					r.gpu.resource = &tex;
				}
				else if (id == VpSkeleton::kP3AnalysisField)
				{
					if (live)
					{
						r.status = VpSkeleton::AcquireStatus::Reused;
						r.gpu.resource = &tex;
					}
					else
						r.cause = VpSkeleton::AcquireCause::OwnerDeclined;
				}
				return r;
			};
			x.host.motion = [&]()
			{
				AdaptiveDownscaleStage::MotionSource m;
				m.live = live;
				m.field = m.frameTrust = live ? reinterpret_cast<pl_tex>(&tex) : nullptr;
				return m;
			};
			std::vector<const pl_hook*> hooks;
			AdaptiveDownscaleStage::Frame f = x.Frame(1920, 1080, 2560, 1440);
			f.adaptiveUpscale = true;
			x.Run(f, hooks);
			Assert::IsTrue(HasLine(x.stage.StatusLines(), "Adaptive upscale motion: no vectors (alias-safe weight) (kP3AnalysisField owner fill declined)"));
			const FallbackCatalog::Decision d = x.stage.Fallback();
			Assert::IsTrue(d.engaged && d.reason.find("alias-safe weight (kP3AnalysisField owner fill declined)") != std::string::npos);
			live = true;
			f.sourceSequence = 4;
			hooks.clear();
			x.Run(f, hooks);
			Assert::IsTrue(x.stage.UpscaleMotionCause().empty(), L"live and in sequence: the vectors are used");
			Assert::IsFalse(HasLine(x.stage.StatusLines(), "Adaptive upscale motion: no vectors"));
			hooks.clear();
			x.Run(f, hooks);   // a repeat of 4: keeps the verdict
			Assert::IsTrue(x.stage.UpscaleMotionCause().empty(), L"a repeated frame keeps its verdict");
			f.sourceSequence = 6;   // 5 dropped
			hooks.clear();
			x.Run(f, hooks);
			Assert::AreEqual(std::string("dropped source frames"), x.stage.UpscaleMotionCause());
			Assert::IsTrue(HasLine(x.stage.StatusLines(), "(alias-safe weight) (dropped source frames)"));
			hooks.clear();
			x.Run(f, hooks);   // a repeat of 6: still the drop's verdict (no flicker)
			Assert::AreEqual(std::string("dropped source frames"), x.stage.UpscaleMotionCause());
			f.sourceSequence = 5;   // back in time: a resync
			hooks.clear();
			x.Run(f, hooks);
			Assert::AreEqual(std::string("resync"), x.stage.UpscaleMotionCause());
			f.sourceSequence = 6;
			hooks.clear();
			x.Run(f, hooks);
			Assert::IsTrue(x.stage.UpscaleMotionCause().empty());
			f.vectorsRun = false;
			f.sourceSequence = 7;
			hooks.clear();
			x.Run(f, hooks);
			Assert::AreEqual(std::string("motion vectors off"), x.stage.UpscaleMotionCause());
			// One axis: faithful only already; no motion line.
			AdaptiveDownscaleStage::Frame o = x.Frame(1920, 1440, 2560, 1440);
			o.adaptiveUpscale = true;
			o.vectorsRun = false;
			hooks.clear();
			x.Run(o, hooks);
			Assert::IsFalse(HasLine(x.stage.StatusLines(), "Adaptive upscale motion: no vectors"));
			// The downscale form: unchanged (no upscale motion cause, today's lines).
			AdaptiveDownscaleStage::Frame dn = x.Frame(3840, 2160, 2560, 1440);
			dn.adaptiveDownscale = true;
			hooks.clear();
			x.Run(dn, hooks);
			Assert::IsTrue(x.stage.UpscaleMotionCause().empty());
			Assert::IsTrue(HasLine(x.stage.StatusLines(), "Motion-adapted blend: idle"));
		}

		TEST_METHOD(HybridFallbackCatalogEntries)
		{
			using FallbackCatalog::OutputScalingUpscale;
			Assert::IsFalse(OutputScalingUpscale(false, true, "x", true, "y").engaged, L"not requested: released");
			FallbackCatalog::Decision d = OutputScalingUpscale(true, true, "shader compile", true, "resync");
			Assert::IsTrue(d.engaged && d.id == "output scaling: GPU failure");
			Assert::AreEqual(std::string("libplacebo main scaler alone (adaptive upscale failed on the GPU: alias-safe ScalerPass: shader compile)"), d.reason);
			d = OutputScalingUpscale(true, true, "", false, "");
			Assert::AreEqual(std::string("libplacebo main scaler alone (adaptive upscale failed on the GPU)"), d.reason);
			d = OutputScalingUpscale(true, false, "", true, "resync");
			Assert::IsTrue(d.engaged && d.id == "output scaling: missing input");
			Assert::AreEqual(std::string("adaptive upscale: no vectors, alias-safe weight (resync)"), d.reason);
			d = OutputScalingUpscale(true, false, "", true, "");
			Assert::AreEqual(std::string("adaptive upscale: no vectors, alias-safe weight (no motion map)"), d.reason);
			Assert::IsFalse(OutputScalingUpscale(true, false, "", false, "").engaged);
		}

		// CF-2 FIX1 (gate M1): the module's own motion floor (no usable factor map while the stage found the vectors usable)
		// engages the "output scaling" entry with its cause. Before FIX1 the entry read only the stage's cause, so this case
		// was Released (a floor shown on Ctrl+I only). N2: every precedence pair at once. S2: the grain floor is last (switch-over
		// WAIVER: the edge/grain interim it replaced is deleted; kP10gGrainLevel not read = the grain floor, never on one axis).
		TEST_METHOD(HybridModuleMotionFloorReachesTheCatalog)
		{
			using AdaptiveDownscale::MotionFloorCause;
			using AdaptiveDownscale::MotionState;
			Assert::AreEqual("vectors invalid", MotionFloorCause(true, MotionState::Used, true, true, true));
			Assert::AreEqual("motion map not built on this frame", MotionFloorCause(false, MotionState::Off, true, true, true));
			Assert::AreEqual("no motion map for this source frame", MotionFloorCause(false, MotionState::NoVectors, true, true, true));
			Assert::AreEqual("motion map not ready", MotionFloorCause(false, MotionState::Used, false, true, true));
			Assert::AreEqual("motion map from another source frame", MotionFloorCause(false, MotionState::Used, true, false, true));
			Assert::AreEqual("motion map texture missing", MotionFloorCause(false, MotionState::Used, true, true, false));
			Assert::IsNull(MotionFloorCause(false, MotionState::Used, true, true, true), L"the map is used: no floor");

			using AdaptiveDownscaleStage::UpscaleFallbackInputs;
			using AdaptiveDownscaleStage::UpscaleScalingFallback;
			UpscaleFallbackInputs in;
			in.requested = true;
			in.motionAdaptiveOn = true;
			in.moduleFloorUsed = true;
			in.moduleFloorCause = "motion map not ready";
			FallbackCatalog::Decision d = UpscaleScalingFallback(in);
			Assert::IsTrue(d.engaged && d.id == "output scaling: missing input", L"M1: the stage cause is empty, the module floor still engages");
			Assert::AreEqual(std::string("adaptive upscale: no vectors, alias-safe weight (motion map not ready)"), d.reason);
			in.stageMotionCause = "resync";
			Assert::AreEqual(std::string("adaptive upscale: no vectors, alias-safe weight (resync)"), UpscaleScalingFallback(in).reason,
				L"the stage's verdict names the cause when both are set");

			// N2: failure + floor + no cut + grain floor: the failure first; then the floor; then the cut; then the grain floor.
			in.failureHeld = true;
			in.scalerError = "shader compile";
			in.cutAvailable = false;
			in.cutCause = "no scene group";
			in.grainCause = "x";
			Assert::AreEqual(std::string("libplacebo main scaler alone (adaptive upscale failed on the GPU: alias-safe ScalerPass: shader compile)"),
				UpscaleScalingFallback(in).reason);
			in.failureHeld = false;
			Assert::AreEqual(std::string("adaptive upscale: no vectors, alias-safe weight (resync)"), UpscaleScalingFallback(in).reason);
			in.stageMotionCause.clear();
			in.moduleFloorUsed = false;
			Assert::AreEqual(std::string("adaptive downscale: no cut verdict this frame (no scene group)"), UpscaleScalingFallback(in).reason);
			in.cutAvailable = true;
			d = UpscaleScalingFallback(in);
			Assert::IsTrue(d.engaged && d.id == "output scaling: missing input");
			Assert::AreEqual(std::string("adaptive upscale: no grain level, alias-safe grain weight (x)"), d.reason,
				L"S2: the grain floor on Config status");
			in.oneAxis = true;
			Assert::IsFalse(UpscaleScalingFallback(in).engaged, L"one axis is faithful only: no grain floor");
			in.oneAxis = false;
			in.grainCause.clear();
			Assert::IsFalse(UpscaleScalingFallback(in).engaged, L"nothing stands in: released");
			// A stage cause on one axis is faithful only already (no floor); the module floor flag is never set there.
			in.stageMotionCause = "resync";
			in.oneAxis = true;
			Assert::IsFalse(UpscaleScalingFallback(in).engaged);
			in.oneAxis = false;
			in.motionAdaptiveOn = false;
			Assert::IsFalse(UpscaleScalingFallback(in).engaged, L"adaptive_motion off: the stage cause is no floor");
			in.requested = false;
			in.moduleFloorUsed = true;
			in.failureHeld = true;
			in.grainCause = "x";
			Assert::IsFalse(UpscaleScalingFallback(in).engaged, L"not requested: released");

			// The stage, CPU fixture (no skeleton memo): the upscale form's entry carries the grain floor.
			OneAxisStageFixture x;
			std::vector<const pl_hook*> hooks;
			AdaptiveDownscaleStage::Frame f = x.Frame(1920, 1080, 2560, 1440);
			f.adaptiveUpscale = true;
			x.Run(f, hooks);
			d = x.stage.Fallback();
			Assert::IsTrue(d.engaged && d.reason.find("no grain level") != std::string::npos);
		}

		// CF-2 G-T3 M2/M4/S2/S4: CPU lock on derived GrainLevelEnergyScale (kEdgeEnergyPerSigma * codeToEightBit, no 1.0f
		// placeholder), S4 edgeMapStatus in UpscaleScalingFallback, and M4 host.motion ExternalView visibility.
		TEST_METHOD(GrainLevelEnergyScaleAndFallbacksLock)
		{
			const float expectedDefault = AdaptiveDownscale::kEdgeEnergyPerSigma * (255.0f / 1023.0f);
			Assert::IsTrue(std::fabs(AdaptiveDownscale::GrainLevelEnergyScale() - expectedDefault) < 1e-6f,
				L"M2/S2: default GrainLevelEnergyScale must equal kEdgeEnergyPerSigma * (255/1023)");
			const float scale12 = 255.0f / 4095.0f;
			Assert::IsTrue(std::fabs(AdaptiveDownscale::GrainLevelEnergyScale(scale12) - AdaptiveDownscale::kEdgeEnergyPerSigma * scale12) < 1e-6f,
				L"M2/S2: custom codeToEightBit scales kEdgeEnergyPerSigma linearly");

			using AdaptiveDownscaleStage::UpscaleFallbackInputs;
			using AdaptiveDownscaleStage::UpscaleScalingFallback;
			UpscaleFallbackInputs in;
			in.requested = true;
			in.edgeMapStatus = "edge map computed in the module (no skeleton memo)";
			FallbackCatalog::Decision d = UpscaleScalingFallback(in);
			Assert::IsTrue(d.engaged && d.id == "output scaling", L"S4: edgeMapStatus engages output scaling");
			Assert::AreEqual(std::string("adaptive upscale: edge map computed in the module (no skeleton memo)"), d.reason);

			// SW-SCALE S-9 (= S04 N4, Gemini G8): the M4 "P3 read through the ExternalView" entry was dead (its stage flag
			// upscaleMotionExternalView was only ever assigned false) and is removed; this pin is now "never engaged". With
			// every cause clear, a requested upscale engages nothing on either form and no reason names the ExternalView.
			// It deliberately does not name the removed input; the source-level proof that no production text can still
			// produce it is UpscaleFallbackNeverNamesTheExternalView below (red at e25669215).
			in.edgeMapStatus.clear();
			d = UpscaleScalingFallback(in);
			Assert::IsFalse(d.engaged, L"S-9: no cause, no 'output scaling' entry (the ExternalView entry is never engaged)");
			Assert::IsTrue(d.reason.find("ExternalView") == std::string::npos, L"S-9: no reason names the ExternalView");
			in.oneAxis = true;
			d = UpscaleScalingFallback(in);
			Assert::IsFalse(d.engaged, L"one-axis is faithful only: nothing engaged");
			Assert::IsTrue(d.reason.find("ExternalView") == std::string::npos, L"S-9: no one-axis reason names the ExternalView");
		}

		// SW-SCALE S-9 contract: no status or reason text containing "ExternalView" can be produced anywhere in production.
		// The only producers at e25669215 are two string literals in scaling/output/AdaptiveDownscaleStage.cpp (the
		// UpscaleScalingFallback reason and the status line behind the dead flag), so a scan of every production source file
		// under src/VP-V for a STRING LITERAL holding the word is the complete check: an identifier (FlagKind::ExternalView,
		// ProductCatalog.h) or a comment is not text that reaches a user. Test folders and vendored third_party are skipped.
		// Fails at e25669215 (both literals present). Negative control (rule 14): the scanner is first run on planted text and
		// must find a literal, and must ignore an identifier and a comment, so a blind scanner cannot pass.
		TEST_METHOD(UpscaleFallbackNeverNamesTheExternalView)
		{
			const char* const word = "ExternalView";
			// Negative controls of the scanner itself.
			Assert::AreEqual(1, OneAxisSourceScan::LiteralHits("return Engaged(\"output scaling\", \"motion: P3 read through the ExternalView\");", word),
				L"scanner control: a string literal holding the word must be found");
			Assert::AreEqual(0, OneAxisSourceScan::LiteralHits("case FlagKind::ExternalView: return \"external view (not declared)\";", word),
				L"scanner control: an identifier is not user text");
			Assert::AreEqual(0, OneAxisSourceScan::LiteralHits("x = 1; // M4: P3 read via \"host.motion\" ExternalView", word),
				L"scanner control: a comment is not user text");
			Assert::AreEqual(1, OneAxisSourceScan::LiteralHits("s = \"a \\\" b ExternalView\"; // \"ExternalView\"", word),
				L"scanner control: an escaped quote stays inside the literal; the comment after it is ignored");

			std::vector<std::string> files;
			const std::string root = OneAxisSourceScan::RepositoryRoot() + "\\src\\VP-V";
			OneAxisSourceScan::CollectSources(root, files);
			Assert::IsTrue(files.size() > 100, L"scan precondition: the production tree was found and walked");
			std::string hits;
			for (const std::string& path : files)
			{
				std::ifstream in(path, std::ios::binary);
				std::string line;
				int number = 0;
				while (std::getline(in, line))
				{
					++number;
					if (OneAxisSourceScan::LiteralHits(line, word) > 0)
						hits += path.substr(root.size()) + ":" + std::to_string(number) + "\n";
				}
			}
			Assert::IsTrue(hits.empty(),
				(L"S-9: production text naming the ExternalView can still be produced at:\n" + std::wstring(hits.begin(), hits.end())).c_str());
		}
	};

	TEST_CLASS(AdaptiveScalingMotionHookTests)
	{
		struct Gpu
		{
			TargetLutGpuFixture fixture;
			pl_gpu gpu = nullptr;
			pl_fmt srcFmt = nullptr, dstFmt = nullptr, f4 = nullptr, f1 = nullptr;
			bool Create()
			{
				if (!fixture.Create()) return false;
				gpu = fixture.Gpu();
				srcFmt = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 16, 16, static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR));
				dstFmt = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 8, 8, static_cast<enum pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
				f4 = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32, PL_FMT_CAP_SAMPLEABLE);
				f1 = pl_find_fmt(gpu, PL_FMT_FLOAT, 1, 32, 32, PL_FMT_CAP_SAMPLEABLE);
				return srcFmt && dstFmt && f4 && f1;
			}
			pl_tex Picture(int w, int h)
			{
				std::vector<uint16_t> px(static_cast<size_t>(w) * h * 4);
				for (int y = 0; y < h; ++y)
					for (int x = 0; x < w; ++x)
					{
						const double v = 0.45 + 0.2 * std::sin(x * 0.37) * std::cos(y * 0.29) + 0.1 * std::sin((x + 2 * y) * 0.9);
						const uint16_t c = static_cast<uint16_t>(std::lround(v * 65535.0));
						uint16_t* p = &px[(static_cast<size_t>(y) * w + x) * 4];
						p[0] = p[1] = p[2] = c;
						p[3] = 65535;
					}
				pl_tex_params tp{};
				tp.w = w; tp.h = h; tp.format = srcFmt; tp.sampleable = true; tp.initial_data = px.data();
				return pl_tex_create(gpu, &tp);
			}
			// A field of bw x bh blocks: (vx, vy, trust, error) per block from `cell`.
			pl_tex Field(int bw, int bh, const std::function<void(int, int, float*)>& cell)
			{
				std::vector<float> v(static_cast<size_t>(bw) * bh * 4);
				for (int y = 0; y < bh; ++y)
					for (int x = 0; x < bw; ++x)
						cell(x, y, &v[(static_cast<size_t>(y) * bw + x) * 4]);
				pl_tex_params tp{};
				tp.w = bw; tp.h = bh; tp.format = f4; tp.sampleable = true; tp.initial_data = v.data();
				return pl_tex_create(gpu, &tp);
			}
			pl_tex Trust(float share)
			{
				pl_tex_params tp{};
				tp.w = 1; tp.h = 1; tp.format = f1; tp.sampleable = true; tp.initial_data = &share;
				return pl_tex_create(gpu, &tp);
			}
			std::vector<RgbaPixel> Render(AdaptiveDownscale::Module& module, pl_tex src, int ow, int oh, bool upscale, bool gammaLight = false)
			{
				pl_tex_params tp{};
				tp.w = ow; tp.h = oh; tp.format = dstFmt; tp.renderable = true; tp.host_readable = true;
				pl_tex target = pl_tex_create(gpu, &tp);
				pl_frame image = TargetLutGpuFixture::MakeRgbFrame(src);
				pl_frame out = TargetLutGpuFixture::MakeRgbFrame(target);
				pl_render_params params = pl_render_default_params;
				params.dither_params = nullptr;
				params.error_diffusion = nullptr;
				params.downscaler = &pl_filter_bilinear;
				params.upscaler = &pl_filter_bilinear;
				params.disable_linear_scaling = gammaLight;
				(void)upscale;
				const pl_hook* hooks[2] = { module.Measure(), module.Blend() };
				params.hooks = hooks;
				params.num_hooks = 2;
				Assert::IsTrue(pl_render_image(fixture.Renderer(), &image, &out, &params));
				pl_gpu_finish(gpu);
				std::vector<RgbaPixel> px(static_cast<size_t>(ow) * oh);
				pl_tex_transfer_params dl{};
				dl.tex = target;
				dl.ptr = px.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl));
				pl_tex_destroy(gpu, &target);
				return px;
			}
		};

		static int MaxDiff(const std::vector<RgbaPixel>& a, const std::vector<RgbaPixel>& b)
		{
			int m = 0;
			for (size_t i = 0; i < a.size(); ++i)
				for (int c = 0; c < 3; ++c)
				{
					const int d = std::abs(int((&a[i].r)[c]) - int((&b[i].r)[c]));
					m = d > m ? d : m;
				}
			return m;
		}

	public:
		TEST_METHOD(MotionMapRampsBySpeedSmoothsAndFloorsUntrusted)
		{
			Gpu g;
			Assert::IsTrue(g.Create(), L"Could not create the libplacebo WARP test device");
			std::string log;
			g.fixture.CaptureLog(&log);
			const int w = 128, h = 64, bw = w / 16, bh = h / 16;
			AdaptiveDownscale::Module module;
			module.hostReadableMap = true;
			AdaptiveDownscale::Settings st;
			st.motionStrength = 1.0f;
			st.motionFloor = 0.25f;
			st.motionSmoothMs = 250.0f;
			st.ssimResidualStabilise = false;
			st.grainMap = false;
			pl_tex src = g.Picture(w, h);
			pl_tex trust = g.Trust(1.0f);
			// Frame 1: left half steady, right half fast (16 px/frame = 6 heights/s), row 0 untrusted.
			pl_tex field1 = g.Field(bw, bh, [&](int x, int y, float* c) {
				c[0] = x >= bw / 2 ? 16.0f : 0.0f; c[1] = 0.0f; c[2] = y == 0 ? 0.0f : 1.0f; c[3] = 0.0f; });
			// Frame 2: everything steady and trusted.
			pl_tex field2 = g.Field(bw, bh, [&](int, int, float* c) { c[0] = 0.0f; c[1] = 0.0f; c[2] = 1.0f; c[3] = 0.0f; });
			auto frame = [&](pl_tex field, uint64_t seq)
			{
				module.SetFrame(st, seq, 1.0f / 24.0f);
				AdaptiveDownscale::Motion m;
				m.field = field;
				m.frameTrust = trust;
				m.minTrustedShare = 0.25f;
				m.sourceCrop = { 0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h) };
				module.SetMotion(m);
				g.Render(module, src, w / 2, h / 2, false);
			};
			auto read = [&]()
			{
				pl_tex map = module.MotionMap();
				Assert::IsNotNull(map, L"no motion map");
				std::vector<float> t(static_cast<size_t>(map->params.w) * map->params.h * 4);
				pl_tex_transfer_params d{};
				d.tex = map;
				d.ptr = t.data();
				Assert::IsTrue(pl_tex_download(g.gpu, &d));
				return t;
			};
			frame(field1, 1);
			Assert::IsTrue(module.LastMotionState() == AdaptiveDownscale::MotionState::Used, L"the map was not used");
			std::vector<float> t = read();
			// Upgrade 4 (4-neighbor shear): column bw/2 - 1 (background side of the moving edge) also sees 6 heights/s shear -> floor.
			for (int y = 0; y < bh; ++y)
				for (int x = 0; x < bw; ++x)
				{
					const float v = t[(static_cast<size_t>(y) * bw + x) * 4];
					const float expected = y == 0 || x >= bw / 2 - 1 ? 0.25f : 1.0f;
					Assert::AreEqual(expected, v, 1e-4f, L"frame 1: steady 1, fast / shear boundary / untrusted the floor");
				}
			frame(field2, 1);   // a repeat of the same source frame with a different field: the map must stand unchanged
			t = read();
			for (int y = 0; y < bh; ++y)
				for (int x = 0; x < bw; ++x)
				{
					const float v = t[(static_cast<size_t>(y) * bw + x) * 4];
					const float expected = y == 0 || x >= bw / 2 - 1 ? 0.25f : 1.0f;
					Assert::AreEqual(expected, v, 1e-4f, L"repeat seq 1 with field2: frame 1 map must stay unchanged");
				}
			frame(field2, 2);
			t = read();
			float alphaAttack = 0.0f, alphaRelease = 0.0f;
			AdaptiveDownscale::MotionAttackReleaseAlphas(1.0f / 24.0f, 250.0f, alphaAttack, alphaRelease);
			for (int y = 0; y < bh; ++y)
				for (int x = 0; x < bw; ++x)
				{
					const float v = t[(static_cast<size_t>(y) * bw + x) * 4];
					const float expected = y == 0 || x >= bw / 2 - 1
						? AdaptiveDownscale::MotionStepAsymmetric(0.25f, 1.0f, alphaAttack, alphaRelease, false) : 1.0f;
					Assert::AreEqual(expected, v, 1e-4f, L"frame 2: the asymmetric one-pole (CPU mirror)");
				}
			// No field: factor 1, state visible.
			module.SetFrame(st, 3, 1.0f / 24.0f);
			module.ClearMotion();
			g.Render(module, src, w / 2, h / 2, false);
			Assert::IsTrue(module.LastMotionState() == AdaptiveDownscale::MotionState::NoVectors);
			// Off: nothing.
			st.motionStrength = 0.0f;
			module.SetFrame(st, 4, 1.0f / 24.0f);
			g.Render(module, src, w / 2, h / 2, false);
			Assert::IsTrue(module.LastMotionState() == AdaptiveDownscale::MotionState::Off);
			Assert::IsTrue(module.Failures() == 0, L"GPU failures");
			for (pl_tex* tex : { &src, &trust, &field1, &field2 }) pl_tex_destroy(g.gpu, tex);
			g.fixture.CaptureLog(nullptr);
			module.Release();
			AssertCleanLibplaceboLog(log);
		}

		TEST_METHOD(MotionAdaptedBlendIsFaithfulOnFastAndUnchangedOnSteady)
		{
			Gpu g;
			Assert::IsTrue(g.Create(), L"Could not create the libplacebo WARP test device");
			std::string log;
			g.fixture.CaptureLog(&log);
			const int w = 128, h = 64, bw = w / 16, bh = h / 16, ow = w * 2 / 3, oh = h * 2 / 3;
			pl_tex src = g.Picture(w, h);
			pl_tex trust = g.Trust(1.0f);
			pl_tex fast = g.Field(bw, bh, [](int, int, float* c) { c[0] = 16.0f; c[1] = 8.0f; c[2] = 1.0f; c[3] = 0.0f; });
			pl_tex steady = g.Field(bw, bh, [](int, int, float* c) { c[0] = 0.0f; c[1] = 0.0f; c[2] = 1.0f; c[3] = 0.0f; });
			AdaptiveDownscale::Settings base;
			base.ssimResidualStabilise = false;   // the comparison is the weight alone
			base.grainMap = false;
			base.motionFloor = 0.0f;
			auto run = [&](AdaptiveDownscale::Settings st, pl_tex field)
			{
				AdaptiveDownscale::Module module;
				module.SetFrame(st, 1, 1.0f / 24.0f);
				if (field)
				{
					AdaptiveDownscale::Motion m;
					m.field = field;
					m.frameTrust = trust;
					m.sourceCrop = { 0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h) };
					module.SetMotion(m);
				}
				std::vector<RgbaPixel> px = g.Render(module, src, ow, oh, false);
				Assert::IsTrue(module.Active() && module.Failures() == 0, L"the blend did not run");
				module.Release();
				return px;
			};
			AdaptiveDownscale::Settings faithful = base;
			faithful.wBase = 0.0f;
			const std::vector<RgbaPixel> plain = run(base, steady);
			const std::vector<RgbaPixel> faithfulOnly = run(faithful, steady);
			Assert::IsTrue(MaxDiff(plain, faithfulOnly) > 0, L"the branches must differ for the test to mean anything");
			AdaptiveDownscale::Settings on = base;
			on.motionStrength = 1.0f;
			Assert::AreEqual(0, MaxDiff(run(on, fast), faithfulOnly), L"fast motion, floor 0: the faithful branch");
			Assert::IsTrue(MaxDiff(run(on, steady), plain) <= 1, L"steady, trusted: today's blend");
			Assert::AreEqual(0, MaxDiff(run(on, nullptr), plain), L"no vectors: today's blend (factor 1)");
			for (pl_tex* tex : { &src, &trust, &fast, &steady }) pl_tex_destroy(g.gpu, tex);
			g.fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLog(log);
		}

		TEST_METHOD(OneAxisUpscaleIsTheFaithfulBranchAndWidthOnlyOpensTheGate)
		{
			Gpu g;
			Assert::IsTrue(g.Create(), L"Could not create the libplacebo WARP test device");
			std::string log;
			g.fixture.CaptureLog(&log);
			const int w = 128, h = 64;
			pl_tex src = g.Picture(w, h);
			AdaptiveDownscale::Settings st;
			st.cnnResidualStabilise = false;
			st.grainMap = false;
			auto run = [&](int ow, int oh, float wBase, float nativeW, bool oneAxis, bool& active, int& ratio)
			{
				AdaptiveDownscale::Module module;
				module.SetFrame(st, 1, 1.0f / 24.0f);
				AdaptiveDownscale::Upscale up;
				up.on = true;
				up.wBase = wBase;
				up.nativeHeight = static_cast<float>(h);
				up.nativeWidth = nativeW;
				up.oneAxis = oneAxis;
				module.SetUpscale(up);
				std::vector<RgbaPixel> px = g.Render(module, src, ow, oh, true);
				active = module.Active();
				ratio = module.LastUpscaleRatio();
				Assert::IsTrue(module.Failures() == 0, L"GPU failures");
				module.Release();
				return px;
			};
			bool active = false;
			int ratio = -1;
			// V only (128x64 -> 128x96).
			const auto oneAxis = run(w, h * 3 / 2, 1.0f, static_cast<float>(w), true, active, ratio);
			Assert::IsTrue(active && ratio == 1, L"one-axis: the module ran on the source picture");
			const auto faithfulOnly = run(w, h * 3 / 2, 0.0f, static_cast<float>(w), false, active, ratio);
			const auto cnnBlend = run(w, h * 3 / 2, 1.0f, static_cast<float>(w), false, active, ratio);
			Assert::IsTrue(MaxDiff(cnnBlend, faithfulOnly) > 0, L"the branches must differ for the test to mean anything");
			Assert::AreEqual(0, MaxDiff(oneAxis, faithfulOnly), L"one-axis = the faithful branch whatever w_base");
			// H only (128x64 -> 192x64): the height-only gate left it alone; with the width it runs.
			run(w * 3 / 2, h, 1.0f, 0.0f, false, active, ratio);
			Assert::IsFalse(active, L"no width given: today's height-only gate");
			run(w * 3 / 2, h, 1.0f, static_cast<float>(w), true, active, ratio);
			Assert::IsTrue(active && ratio == 1, L"width given: either axis opens the gate");
			pl_tex_destroy(g.gpu, &src);
			g.fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLog(log);
		}

		TEST_METHOD(ResidualResizeThenRepeatHasNoPreviousResidual)
		{
			// GEM-W1B V3 MUST-2: a new output size recreates both residual textures. Neither the present that resizes nor a
			// later repeat of the same source frame may read the "previous" residual (undefined memory); the next new frame
			// reads the residual the resize present wrote. Both orders: resize on a repeat, then a second repeat (the third
			// present of a 3:2 cadence); resize on a new frame, then a repeat.
			Gpu g;
			Assert::IsTrue(g.Create(), L"Could not create the libplacebo WARP test device");
			std::string log;
			g.fixture.CaptureLog(&log);
			const int w = 128, h = 64, bw = w / 16, bh = h / 16;
			const int smallW = w / 2, smallH = h / 2, largeW = w * 2 / 3, largeH = h * 2 / 3;
			pl_tex src = g.Picture(w, h);
			pl_tex trust = g.Trust(1.0f);
			pl_tex still = g.Field(bw, bh, [](int, int, float* c) { c[0] = 0.0f; c[1] = 0.0f; c[2] = 1.0f; c[3] = 0.0f; });
			AdaptiveDownscale::Settings st;
			st.ssimResidualStabilise = true;
			st.residualGrainGuard = false;
			st.grainMap = false;
			st.grainSmoothMs = 0.0f;
			AdaptiveDownscale::Module module;
			auto present = [&](uint64_t seq, int ow, int oh)
			{
				module.SetFrame(st, seq, 1.0f / 24.0f);
				AdaptiveDownscale::Motion m;
				m.field = still;
				m.frameTrust = trust;
				m.minTrustedShare = 0.25f;
				m.sourceCrop = { 0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h) };
				module.SetMotion(m);
				g.Render(module, src, ow, oh, false);
				Assert::IsTrue(module.Active(), L"the blend did not run");
				return module.StabilisedFrames();
			};
			Assert::AreEqual(0ull, present(1, smallW, smallH), L"first frame: nothing previous");
			Assert::AreEqual(1ull, present(2, smallW, smallH), L"consecutive frame: held");
			Assert::AreEqual(2ull, present(2, smallW, smallH), L"repeat at the same size: held against the same previous");
			Assert::AreEqual(3ull, present(3, smallW, smallH), L"consecutive frame: held");
			// Order 1: the resize lands on a repeat, then a second repeat.
			Assert::AreEqual(3ull, present(3, largeW, largeH), L"resize on a repeat: the recreated previous is not read");
			Assert::AreEqual(3ull, present(3, largeW, largeH), L"second repeat after the resize: still nothing previous");
			Assert::AreEqual(4ull, present(4, largeW, largeH), L"next frame: the residual the resize present wrote is read");
			// Order 2: the resize lands on a new frame, then a repeat.
			Assert::AreEqual(4ull, present(5, smallW, smallH), L"resize on a new frame: nothing previous");
			Assert::AreEqual(4ull, present(5, smallW, smallH), L"repeat after the resize: nothing previous");
			Assert::AreEqual(5ull, present(6, smallW, smallH), L"next frame: held again");
			Assert::AreEqual(6ull, present(6, smallW, smallH), L"repeat at the same size: held");
			Assert::IsTrue(module.Failures() == 0, L"GPU failures");
			module.Release();
			for (pl_tex* tex : { &src, &trust, &still }) pl_tex_destroy(g.gpu, tex);
			g.fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLog(log);
		}

		// CF-2 G9 (gate CF2-R2 SHOULD 2): the stage reads the module's own motion floor through Fallback() on a real Measure.
		// The host's vectors are live and consecutive, so the stage's verdict is usable (no stage cause); the map's input is
		// then withheld from the module (ClearMotion after Register), so the module's measure has no motion map and the blend
		// takes the motion floor (0: the alias-safe branch). Expected: the "output scaling" entry engaged with the module's
		// cause, the status line with that cause, and the floored picture = the alias-safe branch. Next frame, vectors kept:
		// the map is used, the floor and its line are gone. Before FIX1 (Fallback read the stage cause only) the entry would
		// name the cut verdict or the interim, not the floor.
		TEST_METHOD(StageFallbackCarriesTheModuleMotionFloorOnARealMeasure)
		{
			Gpu g;
			Assert::IsTrue(g.Create(), L"Could not create the libplacebo WARP test device");
			std::string log;
			g.fixture.CaptureLog(&log);
			auto wide = [](const std::string& s) { return std::wstring(s.begin(), s.end()); };
			const int w = 128, h = 64, bw = w / 16, bh = h / 16, ow = w * 3 / 2, oh = h * 3 / 2;
			pl_tex src = g.Picture(w, h);
			pl_tex trust = g.Trust(1.0f);
			pl_tex steady = g.Field(bw, bh, [](int, int, float* c) { c[0] = 0.0f; c[1] = 0.0f; c[2] = 1.0f; c[3] = 0.0f; });
			{
				AdaptiveDownscale::Module module;
				AdaptiveDownscaleStage::Stage stage{ module };
				AdaptiveDownscale::Settings settings;
				settings.cnnResidualStabilise = false;   // the comparison is the weight alone
				settings.ssimResidualStabilise = false;
				settings.grainMap = false;
				settings.motionStrength = 1.0f;
				settings.motionFloor = 0.0f;
				double weight = 1.0;
				bool grainWanted = false, noSsim = false;
				AdaptiveDownscaleStage::Host host;
				host.fallbackFramePeriod = []() { return 1.0f / 24.0f; };
				host.bitrate = [](double& q) { q = 1.0; return false; };
				host.nlsMapping = []() { return NlsMaskMapping::Mapping(); };
				host.ssimInChain = []() { return false; };
				host.publishStatus = []() {};
				host.acquire = [&](VpSkeleton::ProductId id, uint64_t, const VpSkeleton::VariantKey&)
				{
					VpSkeleton::AcquireResult r;
					if (id == VpSkeleton::kP3AnalysisField)
					{
						r.status = VpSkeleton::AcquireStatus::Reused;
						r.gpu.resource = const_cast<pl_tex_t*>(steady);
					}
					return r;
				};
				host.motion = [&]()
				{
					AdaptiveDownscaleStage::MotionSource m;
					m.live = true;
					m.field = steady;
					m.frameTrust = trust;
					return m;
				};
				uint64_t sequence = 0;
				// One source frame through the stage: Register, optionally withhold the map's input, render its hooks.
				auto frame = [&](double wBase, bool withhold)
				{
					AdaptiveDownscaleStage::Frame f;
					f.adaptive = &settings;
					f.adaptiveUpscale = true;
					f.upscaleWBase = wBase;
					f.upscaleSuperresScale = false;
					f.lowBitrateOff = true;
					f.sourceSequence = ++sequence;
					f.nominalSourceRateHz = 24.0;
					f.sourceCrop = pl_rect2df{ 0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h) };
					f.targetCrop = pl_rect2df{ 0.0f, 0.0f, static_cast<float>(ow), static_cast<float>(oh) };
					std::vector<const pl_hook*> hooks;
					stage.Register(f, host, { weight, grainWanted, noSsim }, hooks);
					Assert::IsTrue(stage.UpscaleThisFrame(), L"the upscale form registered");
					Assert::IsTrue(hooks.size() == 2 && hooks[0] == module.Measure() && hooks[1] == module.Blend(),
						L"the stage placed the measure and the blend (Render binds exactly these)");
					if (withhold)
						module.ClearMotion();
					std::vector<RgbaPixel> px = g.Render(module, src, ow, oh, true);
					Assert::IsTrue(module.Active() && module.LastUpscaleRatio() == 1 && module.Failures() == 0, L"the blend did not run");
					return px;
				};
				const std::string cause = "no motion map for this source frame";
				const std::string floorReason = "adaptive upscale: no vectors, alias-safe weight (" + cause + ")";
				const std::string floorLine = "Adaptive upscale motion: no vectors (alias-safe weight) (" + cause + ")";

				// Frame 1: the stage's verdict usable, the module without its map: the module's floor.
				const std::vector<RgbaPixel> floored = frame(1.0, true);
				Assert::IsTrue(module.MotionFloorUsed(), L"the module took the motion floor");
				Assert::AreEqual(cause, module.MotionFloorCauseText());
				FallbackCatalog::Decision d = stage.Fallback();
				Assert::IsTrue(d.engaged && d.id == "output scaling: missing input", wide("not engaged: " + d.reason).c_str());
				Assert::AreEqual(floorReason, d.reason, L"the module's floor and its cause reach the catalog through Fallback()");
				std::vector<std::string> lines = stage.StatusLines();
				Assert::IsTrue(HasLine(lines, floorLine.c_str()), L"the status line names the module's floor cause");

				// Frame 2: vectors kept: the map is built and used; no floor, no floor line, the entry no longer names it.
				const std::vector<RgbaPixel> mapped = frame(1.0, false);
				Assert::IsFalse(module.MotionFloorUsed(), L"the map is used: no floor");
				d = stage.Fallback();
				Assert::IsTrue(d.reason.find("no vectors") == std::string::npos, wide("still the floor: " + d.reason).c_str());
				lines = stage.StatusLines();
				Assert::IsFalse(HasLine(lines, "Adaptive upscale motion: no vectors"), L"no floor line with the map in use");

				// Frame 3: w_base 0, the alias-safe branch. The floored frame (floor 0) is that picture; the mapped one is not.
				const std::vector<RgbaPixel> aliasSafe = frame(0.0, false);
				Assert::IsTrue(MaxDiff(mapped, aliasSafe) > 0, L"the branches must differ for the test to mean anything");
				Assert::AreEqual(0, MaxDiff(floored, aliasSafe), L"floor 0: the alias-safe branch");
				module.Release();
			}
			for (pl_tex* tex : { &src, &trust, &steady }) pl_tex_destroy(g.gpu, tex);
			g.fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLog(log);
		}

		// CF-2 G-T3 S2: non-uniform N_b (clean left half vs noisy right half) and N_b < 0 sentinel (takes grain_floor).
		TEST_METHOD(GrainLevelNonUniformAndNegativeSentinel)
		{
			Gpu g;
			Assert::IsTrue(g.Create(), L"Could not create the libplacebo WARP test device");
			std::string log;
			g.fixture.CaptureLog(&log);
			const int w = 128, h = 64, bw = w / 16, bh = h / 16, ow = w * 3 / 2, oh = h * 3 / 2;
			pl_tex src = g.Picture(w, h);
			auto makeLevel = [&](auto fill)
			{
				return g.Field(bw, bh, fill);
			};
			// Non-uniform: left half N_b = 0 (clean -> g = 1, sharp), right half N_b = 10000 (noisy -> g = grain_floor = 0, alias-safe).
			pl_tex nonUniform = makeLevel([bw](int x, int, float* c) {
				c[0] = (x < bw / 2) ? 0.0f : 10000.0f;
				c[1] = c[2] = c[3] = 0.0f;
			});
			// Negative sentinel: N_b = -1 everywhere -> must take grain_floor (0, alias-safe).
			pl_tex negSentinel = makeLevel([](int, int, float* c) {
				c[0] = -1.0f;
				c[1] = c[2] = c[3] = 0.0f;
			});
			auto runWith = [&](pl_tex level, float wBase)
			{
				AdaptiveDownscale::Module module;
				AdaptiveDownscale::Settings settings;
				settings.cnnResidualStabilise = false;
				settings.ssimResidualStabilise = false;
				settings.grainMap = false;
				settings.motionStrength = 0.0f;
				// Hold e = 0 (under Owner H4 eg = 1 - (1 - e)(1 - g), non-zero picture edges lean sharp even at g = 0)
				// so this test cleanly isolates the non-uniform N_b and negative-sentinel grain term.
				settings.edgeLo = 1.0e6f;
				settings.edgeHi = 2.0e6f;
				settings.grainFloor = 0.0f;
				settings.grainLo = 2.0f;
				settings.grainHi = 8.0f;
				module.SetFrame(settings, 1, 1.0f / 24.0f);
				AdaptiveDownscale::Upscale up;
				up.on = true;
				up.wBase = wBase;
				up.nativeWidth = static_cast<float>(w);
				up.nativeHeight = static_cast<float>(h);
				module.SetUpscale(up);
				if (level)
				{
					AdaptiveDownscale::GrainLevelSource gs;
					gs.level = level;
					gs.sourceCrop = { 0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h) };
					module.SetGrainLevel(gs);
				}
				std::vector<RgbaPixel> px = g.Render(module, src, ow, oh, true, true);
				Assert::IsTrue(module.Active() && module.Failures() == 0, L"upscale blend must succeed");
				module.Release();
				return px;
			};
			const std::vector<RgbaPixel> aliasSafe = runWith(nullptr, 0.0f);
			const std::vector<RgbaPixel> nonUni = runWith(nonUniform, 1.0f);
			const std::vector<RgbaPixel> neg = runWith(negSentinel, 1.0f);
			// Interior of left half (well away from the block boundary): clean -> differs from alias-safe.
			int leftDiff = 0, rightDiff = 0;
			for (int y = 8; y < oh - 8; ++y)
			{
				for (int x = 8; x < ow / 4; ++x)
					leftDiff = (std::max)(leftDiff, std::abs(int(nonUni[y * ow + x].r) - int(aliasSafe[y * ow + x].r)));
				for (int x = ow * 3 / 4; x < ow - 8; ++x)
					rightDiff = (std::max)(rightDiff, std::abs(int(nonUni[y * ow + x].r) - int(aliasSafe[y * ow + x].r)));
			}
			Assert::IsTrue(leftDiff > 0, L"S2: clean left half (N_b=0) must differ from alias-safe");
			Assert::AreEqual(0, rightDiff, L"S2: noisy right half (N_b=10000) must fall to grain_floor=0 (alias-safe)");
			Assert::AreEqual(0, MaxDiff(neg, aliasSafe), L"S2: N_b < 0 sentinel must fall to grain_floor=0 (alias-safe)");
			for (pl_tex* tex : { &src, &nonUniform, &negSentinel }) pl_tex_destroy(g.gpu, tex);
			g.fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLog(log);
		}

		// SC-02 (WARP GPU): real AdaptiveDownscale::Module upscale over high-frequency [0.5*pi, 0.95*pi] film grain
		// across flat, dark-flat, and textured bands with live P10g, antiring, and real Lanczos3 vs CatmullRom branches.
		// Verifies content-adaptive weights genuinely diverge across bands (|w_flat - w_texture| > 0.05), two-sided
		// retention stays within [0.95, 1.05] (flat/dark-flat) and [0.90, 1.05] (texture) against analytic kernel
		// transfer bounds, and real GPU wipe / amplify negative controls both fail those bounds.
		// P6-SCALING-TESTS (S04 N1 / N8): the weight the module applied (wEff, regressed from its output) is asserted against
		// the EXPECTED weight of the shared test-side oracle (HybridWeightOracle.h: the production law re-implemented from the
		// settings, the test's own source picture and the published N_b), and the retention denominator is the analytic mix at
		// that EXPECTED weight, so a module blending at the wrong weight can no longer normalise itself to retention 1.0.
		// Negative controls through the production module's own settings: pure sharp (edge ramp a step at 0 with w_base 1, so
		// e = 1 and w = 1) and pure alias-safe (adaptive_motion 1, motion_floor 0, vectors invalid, so m = 0 and w = 0) must
		// each fail the weight check against the shipped expectation, and each must match the oracle at its own settings.
		TEST_METHOD(HybridGrainRetentionRealModuleMultiBandHighFreqGrainOnWarp)
		{
			Gpu g;
			Assert::IsTrue(g.Create(), L"Could not create the libplacebo WARP test device");
			std::string log;
			g.fixture.CaptureLog(&log);

			pl_fmt f4Sample = pl_find_fmt(g.gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR));
			pl_fmt f4Target = pl_find_fmt(g.gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			Assert::IsTrue(f4Sample && f4Target, L"RGBA32F formats required on WARP");

			const int sw = 192, sh = 64, ow = 384, oh = 128;
			const int bw = sw / 16, bh = sh / 16;

			// 24 deterministic high-frequency grain harmonics spanning radial omega in [0.5*pi, 0.95*pi] rad/src-px.
			struct Mode { double wx; double wy; double ph; };
			Mode modes[24] = {};
			uint32_t rng = 0x7a1c9e3bu;
			for (int k = 0; k < 24; ++k)
			{
				rng = rng * 1664525u + 1013904223u;
				const double u = (static_cast<double>(rng >> 8) + 0.5) / 16777216.0;
				const double r = (0.50 + 0.45 * (static_cast<double>(k) / 23.0)) * 3.14159265358979323846;
				const double ang = 1.57079632679489661923 * ((static_cast<double>((k * 7) % 24) + 0.5) / 24.0);
				modes[k].wx = r * std::cos(ang);
				modes[k].wy = r * std::sin(ang);
				modes[k].ph = 6.28318530717958647692 * u;
			}
			const double sigmaGrain = 10.0 / 1023.0;
			const double ampScale = sigmaGrain / std::sqrt(12.0);
			auto evalGrain = [&](double sx, double sy) -> double {
				double s = 0.0;
				for (int k = 0; k < 24; ++k)
					s += std::cos(modes[k].wx * sx + modes[k].wy * sy + modes[k].ph);
				return s * ampScale;
			};

			// Analytic closed-form complex 1D/2D kernel MTF (independent of AdaptiveDownscale::Module & GPU):
			// ONE analytical weighted-mix denominator per band rms(w * sharp + (1 - w) * safe) (HIGH #7).
			struct ComplexGain { double re; double im; };
			auto gain1DComplex = [](const ScalerKernels::Spec& spec, double omega) -> ComplexGain {
				const int r = static_cast<int>(std::ceil(ScalerKernels::Radius(spec))) + 1;
				double re = 0.0, im = 0.0, wsum = 0.0;
				for (int n = -r; n <= r; ++n)
				{
					const double d = static_cast<double>(n) - 0.25;
					const double wt = ScalerKernels::Weight(spec, d);
					wsum += wt;
					re += wt * std::cos(omega * d);
					im += wt * std::sin(omega * d);
				}
				return { re / wsum, im / wsum };
			};
			auto mulC = [](ComplexGain a, ComplexGain b) -> ComplexGain {
				return { a.re * b.re - a.im * b.im, a.re * b.im + a.im * b.re };
			};
			ScalerKernels::Spec sharpSpec{ ScalerKernels::Kind::Lanczos, 3, 0.0, 0.5 };
			ScalerKernels::Spec safeSpec{ ScalerKernels::Kind::CatmullRom, 2, 0.0, 0.5 };
			ComplexGain sharpModeH[24] = {}, safeModeH[24] = {};
			for (int k = 0; k < 24; ++k)
			{
				sharpModeH[k] = mulC(gain1DComplex(sharpSpec, modes[k].wx), gain1DComplex(sharpSpec, modes[k].wy));
				safeModeH[k] = mulC(gain1DComplex(safeSpec, modes[k].wx), gain1DComplex(safeSpec, modes[k].wy));
			}
			auto mixAnalyticRms = [&](double wBlend) -> double {
				const double wc = (std::max)(0.0, (std::min)(1.0, wBlend));
				double e = 0.0;
				for (int k = 0; k < 24; ++k)
				{
					const double re = wc * sharpModeH[k].re + (1.0 - wc) * safeModeH[k].re;
					const double im = wc * sharpModeH[k].im + (1.0 - wc) * safeModeH[k].im;
					e += 0.5 * ampScale * ampScale * (re * re + im * im);
				}
				return std::sqrt(e);
			};
			double maxSharpPassband = 0.0;
			for (int wi = 0; wi <= 40; ++wi)
			{
				const ComplexGain g1 = gain1DComplex(sharpSpec, 3.14159265358979323846 * static_cast<double>(wi) / 40.0);
				const double mag = std::hypot(g1.re, g1.im);
				maxSharpPassband = (std::max)(maxSharpPassband, mag * mag);
			}
			const double sharpAnalyticRms = mixAnalyticRms(1.0);
			const double safeAnalyticRms = mixAnalyticRms(0.0);
			const double maxCeiling = (std::min)(1.05, maxSharpPassband + 0.01);
			Assert::IsTrue(maxCeiling <= 1.05 && sharpAnalyticRms > safeAnalyticRms * 1.04,
				L"SC-02: sharp Lanczos3 and safe CatmullRom must analytically diverge on [0.5pi, 0.95pi] grain");

			auto baseAt = [sw](int x, int y) -> float {
				if (x < sw / 3) return 512.0f / 1023.0f;
				if (x < 2 * sw / 3) return 96.0f / 1023.0f;
				return 512.0f / 1023.0f + 0.11f * std::sin(x * 0.45f) * std::cos(y * 0.41f);
			};
			auto uploadF4 = [&](bool withGrain) -> pl_tex {
				std::vector<float> px(static_cast<size_t>(sw) * sh * 4u, 1.0f);
				for (int y = 0; y < sh; ++y)
					for (int x = 0; x < sw; ++x)
					{
						const float v = baseAt(x, y) + (withGrain ? static_cast<float>(evalGrain(x + 0.5, y + 0.5)) : 0.0f);
						float* p = &px[(static_cast<size_t>(y) * sw + x) * 4u];
						p[0] = p[1] = p[2] = v;
						p[3] = 1.0f;
					}
				pl_tex_params tp{};
				tp.w = sw; tp.h = sh; tp.format = f4Sample; tp.sampleable = true; tp.initial_data = px.data();
				return pl_tex_create(g.gpu, &tp);
			};
			pl_tex cleanTex = uploadF4(false);
			pl_tex noisyTex = uploadF4(true);
			pl_tex p10gTex = g.Field(bw, bh, [](int, int, float* c) { c[0] = 36.0f; c[1] = c[2] = c[3] = 0.0f; });
			Assert::IsTrue(cleanTex && noisyTex && p10gTex);

			// The shipped settings of this test, shared by the renders and by the weight oracle (one source of truth).
			auto shippedSettings = []() -> AdaptiveDownscale::Settings {
				AdaptiveDownscale::Settings st;
				st.float32Picture = true;
				st.cnnResidualStabilise = false;
				st.ssimResidualStabilise = false;
				st.grainMap = false;
				st.motionStrength = 0.0f;
				st.grainFloor = 0.40f;
				st.grainLo = 2.0f;
				st.grainHi = 8.0f;
				st.antiring = 0.8f;
				return st;
			};
			auto renderF4 = [&](pl_tex src, float wBase, const pl_hook* postHook, bool pureSharp = false,
				const AdaptiveDownscale::Settings* settingsIn = nullptr, bool vectorsInvalid = false) -> std::vector<float> {
				pl_tex_params tp{};
				tp.w = ow; tp.h = oh; tp.format = f4Target; tp.renderable = true; tp.host_readable = true;
				pl_tex dst = pl_tex_create(g.gpu, &tp);
				Assert::IsNotNull(dst);
				AdaptiveDownscale::Module mod;
				const AdaptiveDownscale::Settings st = settingsIn ? *settingsIn : shippedSettings();
				mod.SetFrame(st, 1, 1.0f / 24.0f);
				AdaptiveDownscale::Upscale up;
				up.on = true;
				up.wBase = wBase;
				up.vectorsInvalid = vectorsInvalid;
				up.nativeWidth = static_cast<float>(sw);
				up.nativeHeight = static_cast<float>(sh);
				up.hasSafeFilter = true;
				up.safeFilter = safeSpec;
				mod.SetUpscale(up);
				AdaptiveDownscale::GrainLevelSource gl;
				gl.level = p10gTex;
				gl.sourceCrop = { 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };
				mod.SetGrainLevel(gl);

				pl_frame in = TargetLutGpuFixture::MakeRgbFrame(src);
				pl_frame out = TargetLutGpuFixture::MakeRgbFrame(dst);
				in.color.transfer = out.color.transfer = PL_COLOR_TRC_GAMMA22;
				pl_render_params rp = pl_render_default_params;
				rp.dither_params = nullptr;
				rp.error_diffusion = nullptr;
				rp.upscaler = &pl_filter_lanczos;
				rp.disable_linear_scaling = true;
#if defined(PL_RENDER_PARAMS_FBO_FLOAT32)
				rp.fbo_float32 = true;
#endif
				const pl_hook* hooks[3] = { mod.Measure(), mod.Blend(), postHook };
				if (pureSharp)
				{
					rp.hooks = nullptr;
					rp.num_hooks = 0;
				}
				else if (postHook)
				{
					rp.hooks = hooks;
					rp.num_hooks = 3;
				}
				else
				{
					rp.hooks = hooks;
					rp.num_hooks = 2;
				}
				Assert::IsTrue(pl_render_image(g.fixture.Renderer(), &in, &out, &rp));
				pl_gpu_finish(g.gpu);
				if (!pureSharp)
					Assert::IsTrue(mod.Active() && mod.PublishedGrainUsed() && mod.Failures() == 0);
				if (vectorsInvalid)
					Assert::IsTrue(mod.MotionFloorUsed(), L"pure alias-safe control: the module must take the motion floor");
				std::vector<float> px(static_cast<size_t>(ow) * oh * 4u, 0.0f);
				pl_tex_transfer_params xfer{};
				xfer.tex = dst;
				xfer.ptr = px.data();
				Assert::IsTrue(pl_tex_download(g.gpu, &xfer));
				pl_tex_destroy(g.gpu, &dst);
				mod.Release();
				return px;
			};

			// Real GPU negative-control hooks attached AFTER mod.Blend() on the exact same AdaptiveDownscale::Module output:
			// wipeHook crushes grain below minRet; amp108Hook injects subtle ~1.08-1.12x high-freq amplification (> 1.05).
			static const char wipeHookSrc[] =
				"//!HOOK POSTKERNEL\n"
				"//!BIND HOOKED\n"
				"//!DESC test SC-02 high-freq grain wipe\n"
				"vec4 hook() {\n"
				"    return 0.20 * (HOOKED_tex(HOOKED_pos) + HOOKED_texOff(vec2(-2,0)) + HOOKED_texOff(vec2(2,0)) +\n"
				"                   HOOKED_texOff(vec2(0,-2)) + HOOKED_texOff(vec2(0,2)));\n"
				"}\n";
			static const char ampHookSrc[] =
				"//!HOOK POSTKERNEL\n"
				"//!BIND HOOKED\n"
				"//!DESC test SC-02 subtle 1.08x grain amplification mutant\n"
				"vec4 hook() {\n"
				"    vec4 c = HOOKED_tex(HOOKED_pos);\n"
				"    vec4 b = 0.20 * (c + HOOKED_texOff(vec2(-2,0)) + HOOKED_texOff(vec2(2,0)) +\n"
				"                     HOOKED_texOff(vec2(0,-2)) + HOOKED_texOff(vec2(0,2)));\n"
				"    return c + 0.14 * (c - b);\n"
				"}\n";
			const pl_hook* wipeHook = pl_mpv_user_shader_parse(g.gpu, wipeHookSrc, sizeof(wipeHookSrc) - 1);
			const pl_hook* ampHook = pl_mpv_user_shader_parse(g.gpu, ampHookSrc, sizeof(ampHookSrc) - 1);
			Assert::IsTrue(wipeHook != nullptr && ampHook != nullptr);

			const std::vector<float> adaptClean = renderF4(cleanTex, 0.90f, nullptr);
			const std::vector<float> adaptNoisy = renderF4(noisyTex, 0.90f, nullptr);
			const std::vector<float> safeNoisy = renderF4(noisyTex, 0.0f, nullptr);
			const std::vector<float> sharpNoisy = renderF4(noisyTex, 1.0f, nullptr, true);
			const std::vector<float> wipeClean = renderF4(cleanTex, 0.90f, wipeHook);
			const std::vector<float> wipeNoisy = renderF4(noisyTex, 0.90f, wipeHook);
			const std::vector<float> ampClean = renderF4(cleanTex, 0.90f, ampHook);
			const std::vector<float> ampNoisy = renderF4(noisyTex, 0.90f, ampHook);

			// Negative controls through the production module's settings (P6-SCALING-TESTS):
			//   pure sharp: edge_lo = edge_hi = 0 makes hb_edge_ramp a step at 0, so e = 1 for every |G| >= 0, eg = 1 and, with
			//               w_base 1, w = 1 (the POST_KERNEL picture exactly);
			//   pure alias-safe: adaptive_motion 1, motion_floor 0 and the vectors invalid make m = 1 - 1 (1 - 0) = 0, so w = 0 at
			//               the shipped w_base 0.90 (a different code path from the w_base 0 base render).
			AdaptiveDownscale::Settings pureSharpSettings = shippedSettings();
			pureSharpSettings.edgeLo = 0.0f;
			pureSharpSettings.edgeHi = 0.0f;
			AdaptiveDownscale::Settings pureSafeSettings = shippedSettings();
			pureSafeSettings.motionStrength = 1.0f;
			pureSafeSettings.motionFloor = 0.0f;
			const std::vector<float> pureSharpModule = renderF4(noisyTex, 1.0f, nullptr, false, &pureSharpSettings);
			const std::vector<float> pureSafeModule = renderF4(noisyTex, 0.90f, nullptr, false, &pureSafeSettings, true);

			// The expected weight (HybridWeightOracle.h): from the settings, the test's own noisy source picture (measure luma in
			// 8-bit codes, gamma measure domain: Y8 = 255 x grey value, the uploaded float) and the published N_b = 36.
			auto lawOf = [](const AdaptiveDownscale::Settings& s, float wBase) -> HybridWeightOracle::Law {
				HybridWeightOracle::Law l;
				l.wBase = wBase;
				l.edgeLo = s.edgeLo;
				l.edgeHi = s.edgeHi;
				l.grainLo = s.grainLo;
				l.grainHi = s.grainHi;
				l.grainFloor = s.grainFloor;
				return l;
			};
			const double publishedNb = 36.0;   // the P10g field uploaded above (x = N_b, 10-bit codes^2)
			std::vector<double> noisyLuma8(static_cast<size_t>(sw) * sh, 0.0);
			double maxLuma8 = 0.0;
			for (int y = 0; y < sh; ++y)
				for (int x = 0; x < sw; ++x)
				{
					const float v = baseAt(x, y) + static_cast<float>(evalGrain(x + 0.5, y + 0.5));
					noisyLuma8[static_cast<size_t>(y) * sw + x] = 255.0 * static_cast<double>(v);
					maxLuma8 = (std::max)(maxLuma8, std::fabs(255.0 * static_cast<double>(v)));
				}
			struct Expectation
			{
				HybridWeightOracle::Law law;
				double g = 1.0;
				double m = 1.0;
				std::vector<double> edge;
				double modelBound = 0.0;
			};
			auto expectationOf = [&](const AdaptiveDownscale::Settings& s, float wBase, bool vectorsInvalid) -> Expectation {
				Expectation x;
				x.law = lawOf(s, wBase);
				x.g = HybridWeightOracle::GrainTerm(publishedNb, x.law);
				x.m = vectorsInvalid ? HybridWeightOracle::MotionFloorTerm(s.motionFloor, s.motionStrength) : 1.0;
				x.edge = HybridWeightOracle::EdgeTermMap(noisyLuma8, sw, sh, x.law);
				x.modelBound = HybridWeightOracle::ModelBound(x.law, x.g, maxLuma8);
				return x;
			};
			const Expectation shipped = expectationOf(shippedSettings(), 0.90f, false);
			const Expectation sharpCtl = expectationOf(pureSharpSettings, 1.0f, false);
			const Expectation safeCtl = expectationOf(pureSafeSettings, 0.90f, true);
			auto weightAt = [&](const Expectation& x) {
				return [&x, sw, sh, ow, oh](int px, int py) -> double {
					const double sx = (px + 0.5) * static_cast<double>(sw) / ow;
					const double sy = (py + 0.5) * static_cast<double>(sh) / oh;
					const double e = HybridWeightOracle::SampleBilinear(x.edge, sw, sh, sx, sy);
					return HybridWeightOracle::Weight(x.law.wBase, e, x.g, x.m);
				};
			};

			struct Band { const wchar_t* name; int x0; int x1; double minRet; };
			const Band bands[3] = {
				{ L"flat", 16, ow / 3 - 16, 0.95 },
				{ L"dark-flat", ow / 3 + 16, 2 * ow / 3 - 16, 0.95 },
				{ L"texture", 2 * ow / 3 + 16, ow - 16, 0.90 }
			};
			double wEff[3] = {};
			for (int bi = 0; bi < 3; ++bi)
			{
				const Band& b = bands[bi];
				double ssAdapt = 0.0, ssWipe = 0.0, ssAmp = 0.0;
				double numW = 0.0, denW = 0.0;
				int count = 0;
				for (int y = 16; y < oh - 16; ++y)
					for (int x = b.x0; x < b.x1; ++x)
					{
						const size_t idx = (static_cast<size_t>(y) * ow + x) * 4u;
						const double gA = static_cast<double>(adaptNoisy[idx]) - adaptClean[idx];
						const double gW = static_cast<double>(wipeNoisy[idx]) - wipeClean[idx];
						const double gM = static_cast<double>(ampNoisy[idx]) - ampClean[idx];
						ssAdapt += gA * gA;
						ssWipe += gW * gW;
						ssAmp += gM * gM;
						const double dSharpSafe = static_cast<double>(sharpNoisy[idx]) - safeNoisy[idx];
						const double dAdaptSafe = static_cast<double>(adaptNoisy[idx]) - safeNoisy[idx];
						numW += dAdaptSafe * dSharpSafe;
						denW += dSharpSafe * dSharpSafe;
						++count;
					}
				Assert::IsTrue(count > 0 && denW > 1e-10, L"sharp and safe branches must diverge on high-freq grain");
				wEff[bi] = numW / denW;
				// (a) the applied weight against the oracle's expected weight within the derived tolerance (HybridWeightOracle.h).
				const HybridWeightOracle::BandWeightFit fit = HybridWeightOracle::FitBandWeight(adaptNoisy, safeNoisy, sharpNoisy, ow,
					b.x0, b.x1, 16, oh - 16, weightAt(shipped), shipped.modelBound);
				Assert::IsTrue(fit.count == count && fit.sumD2 > 1e-10 && fit.Within(),
					(std::wstring(b.name) + L" applied weight differs from the settings' expected weight: " + fit.Describe()).c_str());
				// Negative controls: each fails (a) against the shipped expectation and matches the oracle at its own settings.
				const HybridWeightOracle::BandWeightFit sharpVsShipped = HybridWeightOracle::FitBandWeight(pureSharpModule, safeNoisy,
					sharpNoisy, ow, b.x0, b.x1, 16, oh - 16, weightAt(shipped), shipped.modelBound);
				const HybridWeightOracle::BandWeightFit safeVsShipped = HybridWeightOracle::FitBandWeight(pureSafeModule, safeNoisy,
					sharpNoisy, ow, b.x0, b.x1, 16, oh - 16, weightAt(shipped), shipped.modelBound);
				Assert::IsFalse(sharpVsShipped.Within(),
					(std::wstring(b.name) + L" pure-sharp module output must fail the weight check: " + sharpVsShipped.Describe()).c_str());
				Assert::IsFalse(safeVsShipped.Within(),
					(std::wstring(b.name) + L" pure alias-safe module output must fail the weight check: " + safeVsShipped.Describe()).c_str());
				const HybridWeightOracle::BandWeightFit sharpOwn = HybridWeightOracle::FitBandWeight(pureSharpModule, safeNoisy,
					sharpNoisy, ow, b.x0, b.x1, 16, oh - 16, weightAt(sharpCtl), sharpCtl.modelBound);
				const HybridWeightOracle::BandWeightFit safeOwn = HybridWeightOracle::FitBandWeight(pureSafeModule, safeNoisy,
					sharpNoisy, ow, b.x0, b.x1, 16, oh - 16, weightAt(safeCtl), safeCtl.modelBound);
				Assert::IsTrue(sharpOwn.Within() && std::fabs(sharpOwn.expected - 1.0) < 1e-12,
					(std::wstring(b.name) + L" oracle must follow the pure-sharp settings: " + sharpOwn.Describe()).c_str());
				Assert::IsTrue(safeOwn.Within() && std::fabs(safeOwn.expected) < 1e-12,
					(std::wstring(b.name) + L" oracle must follow the pure alias-safe settings: " + safeOwn.Describe()).c_str());
				// (b) retention with the analytic denominator at the EXPECTED weight. The bars are the test's existing ones:
				// minRet 0.95 / 0.90 (SC-02, above) and the passband ceiling min(1.05, max|H_lanczos3|^2 + 0.01) (PRINCIPLE #35).
				const double bandDenom = mixAnalyticRms(fit.expected);
				const double retention = std::sqrt(ssAdapt / count) / bandDenom;
				const double wipeRatio = std::sqrt(ssWipe / count) / bandDenom;
				const double ampRatio = std::sqrt(ssAmp / count) / bandDenom;
				Assert::IsTrue(retention >= b.minRet && retention <= maxCeiling,
					(std::wstring(b.name) + L" real-module weighted-mix retention out of [" +
						std::to_wstring(b.minRet) + L", " + std::to_wstring(maxCeiling) + L"]: got " +
						std::to_wstring(retention) + L" (wEff=" + std::to_wstring(wEff[bi]) + L")").c_str());
				Assert::IsTrue(wipeRatio < b.minRet && ampRatio > maxCeiling,
					(std::wstring(b.name) + L" GPU negative controls must fail single-denominator bounds: wipe=" +
						std::to_wstring(wipeRatio) + L", amp108=" + std::to_wstring(ampRatio)).c_str());
			}
			Assert::IsTrue(std::fabs(wEff[0] - wEff[2]) > 0.05,
				(L"SC-02: flat vs texture must produce distinct adaptive blend weights: w_flat=" +
					std::to_wstring(wEff[0]) + L", w_texture=" + std::to_wstring(wEff[2])).c_str());

			pl_mpv_user_shader_destroy(&ampHook);
			pl_mpv_user_shader_destroy(&wipeHook);
			for (pl_tex* tex : { &cleanTex, &noisyTex, &p10gTex }) pl_tex_destroy(g.gpu, tex);
			g.fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLog(log);
		}
	};

	// FIX-X5-CUT-P4 / C5 (CPU; audit x5dup MUST 1, WAIVER-X5DUP-SCENE-READ): the grain term's cut event is the skeleton's published
	// scene product (FrameAnalysis::Scene, U7 v2/v3), read, never classified here. Snap on the DELIVERED cut only (Scene::cut, normally
	// one frame late), never on a provisional verdict, never on a fade; a missing group of the current frame is an Unavailable verdict
	// with its cause (never a made-up cut, never a private re-classification).
	TEST_CLASS(AdaptiveScalingCutP4Tests)
	{
	public:
		static VpLaneProducts::SourceStatsRecord FlatRecord(uint32_t mean, uint32_t spreadLow, uint32_t spreadHigh, uint32_t bin)
		{
			VpLaneProducts::SourceStatsRecord r;
			r.pixelCount = 1000;
			r.mean = mean;
			r.p01 = spreadLow;
			r.p99 = spreadHigh;
			r.hist[bin] = 1000;
			return r;
		}

		// A scene reader over a map of groups (the published product of each frame), counting the frames asked.
		struct GroupMap
		{
			std::map<uint64_t, FrameAnalysis::Scene> groups;
			int asked = 0;
			bool operator()(uint64_t seq, FrameAnalysis::Scene& scene)
			{
				++asked;
				const auto it = groups.find(seq);
				if (it == groups.end())
					return false;
				scene = it->second;
				return true;
			}
		};

		static FrameAnalysis::Scene Group(bool cut, bool cutLate = false)
		{
			FrameAnalysis::Scene s;
			s.origin = FrameAnalysis::SceneOrigin::Vp;
			s.cut = cut;
			s.cutLate = cutLate;
			s.confirmed = true;
			s.fadeKeep = 1.0f;
			return s;
		}

		TEST_METHOD(AdaptiveScalingCutP4FirstFrameIsACutWithoutPreviousRecord)
		{
			GroupMap read;
			const AdaptiveDownscale::CutVerdict v = AdaptiveDownscale::VerdictFromScene(0, 5, std::ref(read), 8, "missing");
			Assert::IsTrue(v.state == AdaptiveDownscale::CutVerdict::State::Known && v.cut && v.first, L"first frame: a cut by definition");
			Assert::AreEqual(0, read.asked, L"no scene group is needed for the definitional first-frame cut");
		}

		TEST_METHOD(AdaptiveScalingCutP4SnapsOnTheDeliveredCutOnly)
		{
			GroupMap read;
			read.groups[11] = Group(false);
			const AdaptiveDownscale::CutVerdict same = AdaptiveDownscale::VerdictFromScene(10, 11, std::ref(read), 8, "missing");
			Assert::IsTrue(same.state == AdaptiveDownscale::CutVerdict::State::Known && !same.cut, L"no delivered cut: no snap");
			read.groups[11] = Group(true, true);
			const AdaptiveDownscale::CutVerdict cut = AdaptiveDownscale::VerdictFromScene(10, 11, std::ref(read), 8, "missing");
			Assert::IsTrue(cut.state == AdaptiveDownscale::CutVerdict::State::Known && cut.cut && cut.cutLate && cut.cutGroup == 11,
				L"the delivered cut (late, with the frame after the cut): a snap");
			// Precision first (owner 08:35): the frame's own verdict, provisional or confirmed after its seal, never snaps by itself.
			FrameAnalysis::Scene provisional = Group(false);
			provisional.cutHere = true;
			provisional.confirmed = false;
			read.groups[11] = provisional;
			const AdaptiveDownscale::CutVerdict prov = AdaptiveDownscale::VerdictFromScene(10, 11, std::ref(read), 8, "missing");
			Assert::IsTrue(prov.state == AdaptiveDownscale::CutVerdict::State::Known && !prov.cut, L"a provisional cutHere: no snap");
			FrameAnalysis::Scene here = Group(false);
			here.cutHere = true;
			read.groups[11] = here;
			const AdaptiveDownscale::CutVerdict own = AdaptiveDownscale::VerdictFromScene(10, 11, std::ref(read), 8, "missing");
			Assert::IsTrue(own.state == AdaptiveDownscale::CutVerdict::State::Known && !own.cut,
				L"a confirmed cutHere without its delivery: no snap (it is delivered once, with the next group)");
		}

		TEST_METHOD(AdaptiveScalingCutP4NoSnapOnAFade)
		{
			GroupMap read;
			FrameAnalysis::Scene fade = Group(false);
			fade.fade = true;
			fade.fadeKeep = 0.4f;
			read.groups[11] = fade;
			const AdaptiveDownscale::CutVerdict v = AdaptiveDownscale::VerdictFromScene(10, 11, std::ref(read), 8, "missing");
			Assert::IsTrue(v.state == AdaptiveDownscale::CutVerdict::State::Known && !v.cut && v.fade,
				L"a fade with its keep: no snap (owner 09:20: partial reset, never a restart)");
			fade.fadeKeep = -1.0f;
			read.groups[11] = fade;
			const AdaptiveDownscale::CutVerdict noKeep = AdaptiveDownscale::VerdictFromScene(10, 11, std::ref(read), 8, "missing");
			Assert::IsTrue(noKeep.state == AdaptiveDownscale::CutVerdict::State::Known && !noKeep.cut && noKeep.fade,
				L"a fade without its keep: still no snap (x5dup gives no snap on any fade)");
		}

		TEST_METHOD(AdaptiveScalingCutP4UnavailableRecordIsVisibleNotACut)
		{
			GroupMap read;
			const AdaptiveDownscale::CutVerdict none = AdaptiveDownscale::VerdictFromScene(10, 11, std::ref(read), 8,
				"scene group not sealed for source frame 11");
			Assert::IsTrue(none.state == AdaptiveDownscale::CutVerdict::State::Unavailable && !none.cut, L"unavailable, no cut");
			Assert::IsTrue(none.cause.find("not sealed") != std::string::npos, L"the cause is carried");
			// The previous frame's group is not needed: the current frame's group alone decides (a missing older group is no fault).
			read.groups[11] = Group(false);
			const AdaptiveDownscale::CutVerdict noPrev = AdaptiveDownscale::VerdictFromScene(10, 11, std::ref(read), 8, "missing");
			Assert::IsTrue(noPrev.state == AdaptiveDownscale::CutVerdict::State::Known && !noPrev.cut,
				L"previous group missing: the current group decides");
			// C5 (WAIVER-C5-SCENEOF-X5): the production cause is the skeleton's (its SceneOf did not answer the frame), carried with the
			// frame. The store being off is no longer a cause: SceneOf answers live (AdaptiveScalingCutP4StoreOffACutStillSnapsThroughTheSkeleton).
			const std::string why = AdaptiveDownscale::SceneProductMissingWhy("the skeleton could not classify the frame", 11);
			Assert::IsTrue(why.find("source frame 11") != std::string::npos && why.find("could not classify") != std::string::npos,
				L"the skeleton's cause, with the frame");
			Assert::IsTrue(AdaptiveDownscale::SceneProductMissingWhy(nullptr, 11).find("no cause given") != std::string::npos);
			// The current frame not answered: Unavailable with exactly that cause, no cut, and the skipped frames are not scanned.
			GroupMap skipped;
			skipped.groups[10] = Group(true, true);
			const AdaptiveDownscale::CutVerdict notAnswered = AdaptiveDownscale::VerdictFromSceneProduct(9, 11,
				[&why](uint64_t, FrameAnalysis::Scene&, std::string& w) { w = why; return false; }, std::ref(skipped), 8);
			Assert::IsTrue(notAnswered.state == AdaptiveDownscale::CutVerdict::State::Unavailable && !notAnswered.cut
				&& notAnswered.cause == why, L"not answered: visible Unavailable, the skeleton's cause");
			Assert::AreEqual(0, skipped.asked, L"no skipped-frame scan without the current frame's answer");
			// Without a memo (no skeleton, the Original pathway) the production source answers Unavailable with its cause.
			const AdaptiveDownscale::CutVerdict noMemo = AdaptiveDownscale::SceneCutSource()(10, 11);
			Assert::IsTrue(noMemo.state == AdaptiveDownscale::CutVerdict::State::Unavailable && !noMemo.cause.empty() && !noMemo.cut,
				L"no memo on this thread: visible Unavailable");
		}

		// Frames the module did not advance through: a cut delivered with their group is not lost (within the store's ring); a group
		// that is not there is not a fault; reach 0 (or a discontinuity: the module then asks with previous = sequence - 1) reads none.
		TEST_METHOD(AdaptiveScalingCutP4ReadsSkippedFramesInTheRing)
		{
			GroupMap read;
			read.groups[11] = Group(false);
			read.groups[12] = Group(true, true);
			read.groups[13] = Group(false);
			const AdaptiveDownscale::CutVerdict v = AdaptiveDownscale::VerdictFromScene(10, 13, std::ref(read), 8, "missing");
			Assert::IsTrue(v.state == AdaptiveDownscale::CutVerdict::State::Known && v.cut && v.cutLate && v.cutGroup == 12,
				L"the cut delivered with skipped frame 12: a snap");
			const AdaptiveDownscale::CutVerdict near1 = AdaptiveDownscale::VerdictFromScene(10, 13, std::ref(read), 1, "missing");
			Assert::IsTrue(near1.cut && near1.cutGroup == 12, L"reach 1: frame 12 is still in reach");
			const AdaptiveDownscale::CutVerdict none = AdaptiveDownscale::VerdictFromScene(10, 13, std::ref(read), 0, "missing");
			Assert::IsTrue(none.state == AdaptiveDownscale::CutVerdict::State::Known && !none.cut, L"reach 0: only the frame's own group");
			const AdaptiveDownscale::CutVerdict afterForget = AdaptiveDownscale::VerdictFromScene(12, 13, std::ref(read), 8, "missing");
			Assert::IsTrue(afterForget.state == AdaptiveDownscale::CutVerdict::State::Known && !afterForget.cut,
				L"previous = sequence - 1 (after ForgetMap): skipped groups are not scanned");
			read.groups.erase(12);
			const AdaptiveDownscale::CutVerdict gap = AdaptiveDownscale::VerdictFromScene(10, 13, std::ref(read), 8, "missing");
			Assert::IsTrue(gap.state == AdaptiveDownscale::CutVerdict::State::Known && !gap.cut,
				L"a skipped frame without a group (never sealed): no cut, not a fault");
		}

		// The APL (diagnostic mean luma) is the CURRENT frame's P4 record through the memo (Acquire: get-or-compute-and-publish), and a
		// released frame is refused by the memo (FrameReleased, never recomputed): shown as the APL cause, not a cut fault.
		TEST_METHOD(AdaptiveScalingCutP4AplFromTheCurrentP4RecordThroughTheMemo)
		{
			using namespace VpSkeleton;
			SkeletonMemo memo;
			memo.SetKeepFrames(0);
			int fills = 0;
			OwnerFill fill;
			fill.fill = [&fills](const OwnerFillRequest&, SkeletonMemo&, OwnerFillOutput& out)
			{
				++fills;
				const VpLaneProducts::SourceStatsRecord rec = FlatRecord(257 * 100, 1000, 60000, 3);
				out.bytes.assign(VpLaneProducts::kStatsBytes, 0);
				VpLaneProducts::WriteStatsRecord(rec, out.bytes.data(), out.bytes.size());
				return true;
			};
			Assert::IsTrue(memo.RegisterOwnerFill(kP4SourceStats, AcquireForm::Cpu, SkeletonMemo::OwnerUnitOf(kP4SourceStats), fill)
				== SkeletonMemo::Registration::Registered, L"P4 owner fill registered under its catalog unit");
			memo.OnSeal(1);
			AdaptiveDownscale::CutVerdict v;
			AdaptiveDownscale::ReadAplFromMemo(memo, 1, v);
			Assert::IsTrue(std::fabs(v.apl - 100.0f) < 0.01f && v.aplCause.empty(), L"APL = the P4 mean in 8-bit codes");
			Assert::AreEqual(1, fills, L"the current frame's P4 computed once");
			memo.OnSeal(2);
			Assert::IsTrue(memo.Released(1), L"the seal of frame 2 released frame 1");
			AdaptiveDownscale::CutVerdict old;
			AdaptiveDownscale::ReadAplFromMemo(memo, 1, old);
			Assert::IsTrue(old.apl < 0.0f && old.aplCause.find("frame released") != std::string::npos,
				L"a released frame: APL not read, cause shown");
			Assert::IsTrue(old.state == AdaptiveDownscale::CutVerdict::State::Unavailable && !old.cut, L"the APL read never makes a cut");
			Assert::AreEqual(1, fills, L"the released frame is never recomputed");
		}

		// A REAL frame-analysis store, groups written as the skeleton's seal writes them for contiguous frames (SkeletonModule::FillScene):
		// a cut at frame 3 is confirmed by frame 4 and DELIVERED with frame 4's group (cutLate); frame 3's own group says cutHere once
		// confirmed. The module's advance loop (previous = the last advanced frame) snaps exactly on the first frame and on frame 4:
		// delivery offset +1 (the scorer's after-side offset). A frame whose group was not sealed, and a store switched off, are the
		// visible Unavailable with their causes, never a made-up cut.
		TEST_METHOD(AdaptiveScalingCutP4DetectsACutAcrossAMemoSeal)
		{
			FrameAnalysis::Store store(FrameAnalysis::RingDepth(4, 4));
			for (uint64_t s = 1; s <= 6; ++s)
			{
				FrameAnalysis::Identity id;
				id.seq = s;
				Assert::IsTrue(store.Begin(id, FrameAnalysis::kScene) != 0, L"record opened");
				FrameAnalysis::Scene g = Group(s == 4, s == 4);   // frame 4's group delivers the cut of frame 3
				g.cutHere = s == 3;                               // frame 3's own verdict, confirmed when frame 4 arrived
				Assert::IsTrue(store.PublishScene(s, g), L"group published");
			}
			auto reader = [&store](uint64_t seq, FrameAnalysis::Scene& scene) { return store.PeekScene(seq, scene); };
			// C5 (WAIVER-C5-SCENEOF-X5): the current frame as the skeleton's SceneOf answers it: the store's group, else the live
			// classification (`live`: what the skeleton classifies and publishes then); skipped frames stay a Peek of the store.
			std::map<uint64_t, FrameAnalysis::Scene> live;
			auto sceneOf = [&store, &live](uint64_t seq, FrameAnalysis::Scene& scene, std::string& why)
			{
				if (store.PeekScene(seq, scene))
					return true;
				const auto it = live.find(seq);
				if (it != live.end())
				{
					scene = it->second;
					return true;
				}
				why = AdaptiveDownscale::SceneProductMissingWhy("the skeleton could not classify the frame (no sealed pair of P4 records)", seq);
				return false;
			};
			uint64_t advanced = 0;
			std::vector<uint64_t> snaps;
			auto frame = [&](uint64_t seq)
			{
				const AdaptiveDownscale::CutVerdict v = AdaptiveDownscale::VerdictFromSceneProduct(advanced, seq, sceneOf, reader, store.Depth());
				if (v.state == AdaptiveDownscale::CutVerdict::State::Known)
					advanced = seq;   // Module::Measuring: the frame advanced
				if (v.cut)
					snaps.push_back(seq);
				return v;
			};
			const AdaptiveDownscale::CutVerdict f1 = frame(1);
			Assert::IsTrue(f1.state == AdaptiveDownscale::CutVerdict::State::Known && f1.cut && f1.first, L"frame 1: the first frame is a cut");
			Assert::IsFalse(frame(2).cut, L"frame 2: same scene, no snap");
			const AdaptiveDownscale::CutVerdict f3 = frame(3);
			Assert::IsTrue(f3.state == AdaptiveDownscale::CutVerdict::State::Known && !f3.cut,
				L"frame 3 (the cut's first frame): its own cutHere does not snap; the cut is delivered with frame 4");
			const AdaptiveDownscale::CutVerdict f4 = frame(4);
			Assert::IsTrue(f4.state == AdaptiveDownscale::CutVerdict::State::Known && f4.cut && f4.cutLate && f4.cutGroup == 4,
				L"frame 4: the delivered cut of frame 3 snaps (offset +1)");
			Assert::IsFalse(frame(5).cut, L"frame 5: no snap");
			Assert::IsFalse(frame(6).cut, L"frame 6: no snap");
			Assert::AreEqual(size_t(2), snaps.size(), L"exactly two snaps: the first frame and the one delivered cut");
			Assert::IsTrue(snaps[0] == 1 && snaps[1] == 4, L"snaps at frames 1 and 4");
			const AdaptiveDownscale::CutVerdict f7 = frame(7);
			Assert::IsTrue(f7.state == AdaptiveDownscale::CutVerdict::State::Unavailable && !f7.cut
				&& f7.cause.find("not answered for source frame 7") != std::string::npos,
				L"frame 7: neither a group nor a live answer: visible Unavailable");
			// The store OFF (C5, reversed by design: it was a visible Unavailable while the current frame was a Peek): SceneOf answers
			// live, so a delivered cut still snaps and a frame without one does not; a frame the skeleton cannot answer stays Unavailable.
			store.SetEnabled(false);
			live[8] = Group(true, true);
			const AdaptiveDownscale::CutVerdict off = frame(8);
			Assert::IsTrue(off.state == AdaptiveDownscale::CutVerdict::State::Known && off.cut && off.cutLate && off.cutGroup == 8,
				L"the store off: the live answer's delivered cut snaps");
			Assert::AreEqual(size_t(3), snaps.size(), L"store off: one more snap, the delivered cut");
			Assert::IsTrue(snaps[2] == 8, L"at frame 8");
			live[9] = Group(false);
			const AdaptiveDownscale::CutVerdict offNoCut = frame(9);
			Assert::IsTrue(offNoCut.state == AdaptiveDownscale::CutVerdict::State::Known && !offNoCut.cut, L"the store off: no cut, no snap");
			const AdaptiveDownscale::CutVerdict offMissing = frame(10);
			Assert::IsTrue(offMissing.state == AdaptiveDownscale::CutVerdict::State::Unavailable && !offMissing.cut
				&& offMissing.cause.find("could not classify") != std::string::npos, L"the store off, no live answer: visible Unavailable");
		}

		// C5 (WAIVER-C5-SCENEOF-X5; owner 2026-11-14 17:38 "Ask the skeleton for it same as everything else"): the PRODUCTION source
		// (SceneCutSource) asks the skeleton's SceneOf for the current frame of the renderer this thread renders. The Host's store is
		// registered DISABLED (frame_analysis_store=false); a skeleton module in the hub answers SceneOf LIVE, as the real module does
		// with the store off (pinned on the real module: SkeletonModuleTests "2. Store off"). A cut still snaps.
		struct LiveSceneSkeleton : Vpv::Hub::ISkeletonModule, Vpv::Skeleton::IExternalDemand
		{
			const char* Name() const override { return "test skeleton (scene product, live)"; }
			void* Query(const char* iid) override
			{
				return iid && std::strcmp(iid, Vpv::Skeleton::kExternalDemandQueryId) == 0 ? static_cast<Vpv::Skeleton::IExternalDemand*>(this) : nullptr;
			}
			void SetExternalDemand(const void*, const void*, const std::vector<VpSkeleton::ConsumerDecl>&, const std::vector<VpSkeleton::ProductId>&) override {}
			void ClearExternalDemand(const void*, const void*) override {}
			Vpv::Skeleton::FrameMemo MemoFor(const void* host, uint64_t seq) override
			{
				Vpv::Skeleton::FrameMemo fm;
				fm.memo = memo;
				fm.host = host;
				fm.seq = seq;
				return fm;
			}
			Vpv::Skeleton::SceneAnswer SceneOf(const void* host, uint64_t seq) const override
			{
				asks.push_back(std::make_pair(host, seq));
				Vpv::Skeleton::SceneAnswer a;
				const auto it = groups.find(seq);
				if (it == groups.end())
					return a;
				a.known = true;
				a.cut = it->second.cut; a.cutLate = it->second.cutLate; a.cutHere = it->second.cutHere; a.confirmed = it->second.confirmed;
				a.fade = it->second.fade; a.fadeKeep = it->second.fadeKeep;
				a.from = Vpv::Skeleton::SceneAnswer::From::Live;
				return a;
			}
			std::shared_ptr<VpSkeleton::SkeletonMemo> memo = std::make_shared<VpSkeleton::SkeletonMemo>();
			std::map<uint64_t, FrameAnalysis::Scene> groups;
			mutable std::vector<std::pair<const void*, uint64_t>> asks;
		};

		TEST_METHOD(AdaptiveScalingCutP4StoreOffACutStillSnapsThroughTheSkeleton)
		{
			struct Scope
			{
				Scope() { Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting(); Vpv::Hub::ResetThisThreadFrameForTesting(); }
				~Scope() { Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting(); Vpv::Hub::ResetThisThreadFrameForTesting(); }
			} scope;
			int renderer = 0;
			FrameAnalysis::Store offStore(FrameAnalysis::RingDepth(4, 4));
			offStore.SetEnabled(false);   // what frame_analysis_store=false leaves
			VpFrameAnalysis::SourceFrameTap::SetStore(&renderer, &offStore);
			struct StoreScope { const void* h; ~StoreScope() { VpFrameAnalysis::SourceFrameTap::SetStore(h, nullptr); } } storeScope{ &renderer };
			LiveSceneSkeleton* sk = new LiveSceneSkeleton();
			sk->groups[4] = Group(true, true);   // the cut of frame 3, delivered with frame 4's answer
			sk->groups[5] = Group(false);
			FrameAnalysis::Scene fade = Group(false);
			fade.fade = true;
			fade.fadeKeep = 0.5f;
			sk->groups[6] = fade;
			Vpv::Hub::ExtensionHub::Instance().AddModule(std::unique_ptr<Vpv::Hub::ISkeletonModule>(sk));
			const AdaptiveDownscale::CutSource source = AdaptiveDownscale::SceneCutSource();
			auto at = [&renderer, &source](uint64_t prev, uint64_t seq)
			{
				RendererExtension::FrameContext c;
				c.host = &renderer;
				c.phase = RendererExtension::FramePhase::Entrance;
				c.seq = int64_t(seq);
				Vpv::Hub::RecordCurrentFrame(c);
				return source(prev, seq);
			};
			const AdaptiveDownscale::CutVerdict cut = at(3, 4);
			Assert::IsTrue(cut.state == AdaptiveDownscale::CutVerdict::State::Known && cut.cut && cut.cutLate && cut.cutGroup == 4,
				Wide("store off: the delivered cut still snaps (" + cut.cause + ")").c_str());
			Assert::AreEqual(size_t(1), sk->asks.size(), L"one SceneOf call for the frame");
			Assert::IsTrue(sk->asks[0].first == &renderer && sk->asks[0].second == 4u, L"asked for this thread's renderer and frame");
			const AdaptiveDownscale::CutVerdict still = at(4, 5);
			Assert::IsTrue(still.state == AdaptiveDownscale::CutVerdict::State::Known && !still.cut, L"store off: no cut, no snap");
			const AdaptiveDownscale::CutVerdict onFade = at(5, 6);
			Assert::IsTrue(onFade.state == AdaptiveDownscale::CutVerdict::State::Known && !onFade.cut && onFade.fade,
				L"store off: a fade, no snap (owner 09:20)");
			const AdaptiveDownscale::CutVerdict missing = at(6, 7);
			Assert::IsTrue(missing.state == AdaptiveDownscale::CutVerdict::State::Unavailable && !missing.cut
				&& missing.cause.find("could not classify") != std::string::npos, Wide(missing.cause).c_str());
			// A skipped frame is a Peek of the store, never a SceneOf call: with the store off it finds nothing (no cut, no fault).
			sk->groups[9] = Group(false);
			const size_t before = sk->asks.size();
			const AdaptiveDownscale::CutVerdict skip = at(7, 9);
			Assert::IsTrue(skip.state == AdaptiveDownscale::CutVerdict::State::Known && !skip.cut, L"the skipped frame 8: no cut");
			Assert::AreEqual(before + 1, sk->asks.size(), L"only the current frame is asked through SceneOf");
		}

		static std::wstring Wide(const std::string& s) { return std::wstring(s.begin(), s.end()); }
	};

#include "X5AbCaptureTests.inl"
}
