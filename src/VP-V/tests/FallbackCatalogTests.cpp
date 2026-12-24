// Built without the test project's precompiled header: keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// The silent-fallbacks batch (module findings 2026-10-24; ADR-0001): every builder in
// src/VP-V/core/FallbackCatalog.h engages exactly when the downgrade is in force, releases
// otherwise, keeps its stable id, and Sync() changes the heading only on a real change.

#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/FallbackPlainText.h>
#include <VP-V/modules/motion/estimation/ProducerRecovery.h>
#include <VP-V/modules/control/diagnostics/DiagnosticOverrides.h>
#include <VideoFrameEncoding.h>   // PKG-INA2 B1: the source range override row names the RGB encoding

#include <algorithm>
#include <cctype>
#include <cmath>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;
using namespace FallbackCatalog;

namespace FallbackCatalogTest
{
	namespace
	{
		bool Has(const Decision& d, const char* text) { return d.reason.find(text) != std::string::npos; }

		// The decimal digits of `text`, in order (SW-FALLBACK item 1: the count is the only number in the reason).
		std::string Digits(const std::string& text)
		{
			std::string digits;
			for (const char c : text)
				if (std::isdigit(static_cast<unsigned char>(c)))
					digits += c;
			return digits;
		}

		bool Listed(const char* id)
		{
			const std::vector<std::string> ids = AllIds();
			return std::find(ids.begin(), ids.end(), std::string(id)) != ids.end();
		}

		// A catalog id is complete when AllIds() lists it and it has its own plain sentence (not the generic default).
		void AssertListedWithSentence(const char* id)
		{
			const std::string name(id);
			const std::wstring w(name.begin(), name.end());
			Assert::IsTrue(Listed(id), (L"AllIds() lists " + w).c_str());
			Assert::IsFalse(std::string(FallbackPlainText::Sentence(name)).empty(), (L"plain sentence for " + w).c_str());
		}

		// The text of a VP-V source file (path relative to src\VP-V), line and block comments removed.
		std::string VpvSourceWithoutComments(const char* relative)
		{
			std::string path = __FILE__;
			std::replace(path.begin(), path.end(), '/', '\\');
			path.resize(path.rfind("\\tests\\") + 1);
			std::ifstream file(path + relative, std::ios::binary);
			const std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
			std::string out;
			out.reserve(text.size());
			for (size_t i = 0; i < text.size(); ++i)
			{
				if (text[i] == '/' && i + 1 < text.size() && text[i + 1] == '/')
				{
					while (i < text.size() && text[i] != '\n')
						++i;
					out += '\n';
				}
				else if (text[i] == '/' && i + 1 < text.size() && text[i + 1] == '*')
				{
					i += 2;
					while (i + 1 < text.size() && !(text[i] == '*' && text[i + 1] == '/'))
						++i;
					++i;
				}
				else
					out += text[i];
			}
			return out;
		}
	}

	TEST_CLASS(FallbackCatalogTests)
	{
	public:
		TEST_METHOD(SyncEngagesReleasesAndReportsChangesOnce)
		{
			FallbackStatus::Registry registry;
			const Decision on = Dither(true, DitherDrop::ShaderNotLoaded);
			Assert::IsTrue(Sync(registry, on));
			Assert::IsFalse(Sync(registry, on), L"the same decision again changes nothing");
			Assert::IsTrue(registry.Engaged("dither"));
			Assert::IsTrue(Sync(registry, Dither(true, DitherDrop::None)));
			Assert::IsFalse(registry.Engaged("dither"));
			Assert::IsFalse(Sync(registry, Dither(true, DitherDrop::None)), L"releasing twice changes nothing");
			Assert::AreEqual(std::string("Fallbacks engaged: none"), registry.Heading());
		}

		TEST_METHOD(SourceResolutionHeldEngagesOnlyWithANote)
		{
			const Decision off = SourceResolutionHeld(std::string());
			Assert::AreEqual(std::string("source resolution held"), off.id);
			Assert::IsFalse(off.engaged);
			const Decision on = SourceResolutionHeld("single-axis re-base held (H 0.7500; two axes are required)");
			Assert::AreEqual(std::string("source resolution held"), on.id);
			Assert::IsTrue(on.engaged);
			Assert::IsTrue(on.reason.find("single-axis re-base held") == 0 && on.reason.find("native size") != std::string::npos);
			FallbackStatus::Registry registry;
			Assert::IsTrue(Sync(registry, on));
			Assert::IsFalse(Sync(registry, on), L"one notice per episode");
			Assert::IsTrue(Sync(registry, off));
		}

		TEST_METHOD(DitherNeedEngagesOnlyWhenRequestedAndAnInputIsMissing)
		{
			Assert::IsFalse(DitherNeed(false, "no grain split").engaged, L"not requested");
			Assert::IsFalse(DitherNeed(true, "").engaged, L"nothing missing");
			const Decision d = DitherNeed(true, "no grain split");
			Assert::IsTrue(d.engaged);
			Assert::AreEqual(std::string("dither need"), d.id);
			Assert::AreEqual(std::string("Dither need: unavailable (no grain split); sigma-delta at its base amplitude"), d.reason);
		}

		// P-N4-VISIBLE (owner decision OD-2, 2026-12-05): VP-V replacing an explicit Bill chroma_upscaler /
		// dithering is shown under "bill settings replaced"; the wording comes from one builder.
		TEST_METHOD(BillChoicesReplacedEngagesOnlyWhenNonEmpty)
		{
			Assert::AreEqual(std::string("lanczos replaced by auto (VP-V)"), BillChoiceReplacedText("lanczos", "auto"));
			Assert::AreEqual(std::string("white_noise replaced by blue_noise (VP-V)"),
				BillChoiceReplacedText("white_noise", "blue_noise"));
			Assert::AreEqual(std::string("bicubic replaced by catmull_rom (VP-V)"),
				BillChoiceReplacedText("bicubic", "catmull_rom"), L"the builder names its arguments, not fixed words");

			const Decision off = BillChoicesReplaced(std::string());
			Assert::AreEqual(std::string("bill settings replaced"), off.id);
			Assert::IsFalse(off.engaged, L"nothing replaced: released");
			Assert::IsTrue(off.reason.empty());

			const std::string both = BillChoiceReplacedText("lanczos", "auto") + "; " +
				BillChoiceReplacedText("white_noise", "blue_noise");
			const Decision on = BillChoicesReplaced(both);
			Assert::AreEqual(std::string("bill settings replaced"), on.id);
			Assert::IsTrue(on.engaged);
			Assert::AreEqual(both, on.reason, L"the reason is the list of replacements as given");

			FallbackStatus::Registry registry;
			Assert::IsTrue(Sync(registry, on));
			Assert::IsFalse(Sync(registry, on), L"one notice per episode");
			Assert::IsTrue(registry.Engaged("bill settings replaced"));
			Assert::IsTrue(Sync(registry, off), L"an empty list releases the entry");
			Assert::IsFalse(registry.Engaged("bill settings replaced"));
			Assert::AreEqual(std::string("Fallbacks engaged: none"), registry.Heading());
		}

		// P-N4-VISIBLE: "bill settings replaced" is a catalog id like every other (AllIds, so the
		// one-time notice and the plain-text coverage see it) and has its own plain sentence, not the
		// generic fall-through. Same API as FallbackPlainTextTests::EveryCatalogIdHasItsOwnSentence;
		// the sentence wording is not pinned here.
		TEST_METHOD(BillChoicesReplacedIsCataloguedWithItsOwnSentence)
		{
			const std::string id = BillChoicesReplaced("lanczos replaced by auto (VP-V)").id;
			Assert::AreEqual(std::string("bill settings replaced"), id);
			const std::vector<std::string> ids = AllIds();
			Assert::IsTrue(std::find(ids.begin(), ids.end(), id) != ids.end(),
				L"FallbackCatalog::AllIds must list 'bill settings replaced'");
			Assert::AreEqual(1, static_cast<int>(std::count(ids.begin(), ids.end(), id)), L"listed once");

			const std::string direct = FallbackPlainText::Sentence(id);
			Assert::IsFalse(direct.empty(), L"FallbackPlainText::Sentence must have a sentence for 'bill settings replaced'");
			const std::string unknownPrefix = "A processing step was switched off";
			const std::string text = FallbackNoticeText(id, std::string());
			Assert::IsFalse(text.empty(), L"sentence is empty");
			Assert::IsTrue(text.compare(0, unknownPrefix.size(), unknownPrefix) != 0, L"id fell through to the generic default");
			Assert::IsTrue(text != id, L"sentence is the raw id");
			Assert::IsTrue(text.find(' ') != std::string::npos, L"sentence is not a sentence");
		}

		TEST_METHOD(DitherOnlyWhenTheSigmaDeltaWasAskedFor)
		{
			Assert::IsFalse(Dither(false, DitherDrop::UnsupportedDomain).engaged, L"not requested: libplacebo's dither is the setting");
			Assert::IsFalse(Dither(true, DitherDrop::None).engaged);
			const Decision domain = Dither(true, DitherDrop::UnsupportedDomain, "limited range, 16-bit");
			Assert::IsTrue(domain.engaged);
			Assert::AreEqual(std::string("dither"), domain.id);
			Assert::IsTrue(Has(domain, "8- or 10-bit") && Has(domain, "16-bit"));
			Assert::IsTrue(Has(Dither(true, DitherDrop::DisabledByLibplacebo), "disabled by libplacebo"));
		}

		TEST_METHOD(BtbWtwNamesWhatClips)
		{
			Assert::IsFalse(BtbWtw(false, BtbWtwClip::HookFailed).engaged, L"preserve off: nothing promised");
			Assert::IsFalse(BtbWtw(true, BtbWtwClip::None).engaged);
			Assert::IsTrue(Has(BtbWtw(true, BtbWtwClip::HookFailed), "hook"));
			Assert::IsTrue(Has(BtbWtw(true, BtbWtwClip::FrameMixing), "frame mix"));
			const Decision mix = BtbWtw(true, BtbWtwClip::MixClipsBtb);
			Assert::AreEqual(std::string("BTB/WTW"), mix.id);
			Assert::IsTrue(Has(mix, "BTB clipped") && Has(mix, "smooth motion"));
		}

		// SW-COLOUR SCO-C-6 contract (sw-colour-spec.md): BtbWtwClip::Refused is appended after MixClipsBtb;
		// BtbWtw(true, Refused, detail) engages the "BTB/WTW" entry with a reason containing `detail` (the refusal's
		// Describe text). Fails at e25669215: the enumerator does not exist (compile).
		// Negative controls: preserve off promises nothing (released); the refusal text is not one of the clip texts.
		TEST_METHOD(BtbWtwRefusedEngagesAndNamesTheRefusal)
		{
			Assert::AreEqual(static_cast<int>(BtbWtwClip::MixClipsBtb) + 1, static_cast<int>(BtbWtwClip::Refused),
				L"Refused is appended after MixClipsBtb");
			const std::string detail = "off: HDR source tone/gamut mapped to the output";
			const Decision refused = BtbWtw(true, BtbWtwClip::Refused, detail);
			Assert::IsTrue(refused.engaged, L"a refusal clips BTB/WTW: engaged");
			Assert::AreEqual(std::string("BTB/WTW"), refused.id);
			Assert::IsTrue(Has(refused, detail.c_str()), L"the reason names the refusal");
			Assert::IsFalse(Has(refused, "hook was disabled") || Has(refused, "frame mix") || Has(refused, "smooth motion"),
				L"a refusal is not worded as one of the clip kinds");
			Assert::IsFalse(BtbWtw(false, BtbWtwClip::Refused, detail).engaged, L"preserve off: nothing promised");
		}

		TEST_METHOD(RebaseFactorsAreOneWhenTheRebaseDoesNotRun)
		{
			const RebaseFactors off = EffectiveRebaseFactors(false, 2.0, 2.0);
			Assert::AreEqual(1.0, off.x);
			Assert::AreEqual(1.0, off.y);
			const RebaseFactors on = EffectiveRebaseFactors(true, 2.0, 1.5);
			Assert::AreEqual(2.0, on.x);
			Assert::AreEqual(1.5, on.y);
			const RebaseFactors bad = EffectiveRebaseFactors(true, 0.0, -1.0);
			Assert::AreEqual(1.0, bad.x);
			Assert::AreEqual(1.0, bad.y);
			Assert::IsTrue(RebasePaused(true, 20.0, "no format").engaged);
			Assert::IsTrue(Has(RebasePaused(true, 20.0, ""), "20 s"));
			Assert::IsFalse(RebasePaused(false, 20.0, "x").engaged);
		}

		TEST_METHOD(DebandSubstitutesOnlyForAFailedVpDebander)
		{
			// VP's debander runs: libplacebo yields as configured, nothing engaged.
			DebandPlan plan = PlanDeband(true, true, false, false);
			Assert::IsTrue(plan.libplaceboYields);
			Assert::IsFalse(plan.fallback.engaged);
			// VP's failed: libplacebo debands, visibly.
			plan = PlanDeband(true, true, true, false, "texture");
			Assert::IsFalse(plan.libplaceboYields);
			Assert::IsTrue(plan.fallback.engaged);
			Assert::AreEqual(std::string("deband"), plan.fallback.id);
			Assert::IsTrue(Has(plan.fallback, "failed") && Has(plan.fallback, "texture"));
			// The slot switched off is a choice: no substitute, no entry (even after a failure).
			plan = PlanDeband(true, false, false, false);
			Assert::IsTrue(plan.libplaceboYields);
			Assert::IsFalse(plan.fallback.engaged);
			plan = PlanDeband(true, false, true, false);
			Assert::IsTrue(plan.libplaceboYields);
			Assert::IsFalse(plan.fallback.engaged);
			// Dolby Vision tunnel pictures: never substituted.
			plan = PlanDeband(true, true, true, true);
			Assert::IsTrue(plan.libplaceboYields);
			Assert::IsFalse(plan.fallback.engaged);
			// No yield by the settings: libplacebo's deband is the user's own setting, nothing engaged.
			plan = PlanDeband(false, true, true, false);
			Assert::IsFalse(plan.libplaceboYields);
			Assert::IsFalse(plan.fallback.engaged);
		}

		TEST_METHOD(VpDebandEngagesOnlyWhenActiveWithoutYieldAndFailed)
		{
			// Engaged when VP deband runs without libplacebo yielding and fails (empty error).
			const Decision emptyErr = VpDeband(true, false, true, true, false);
			Assert::IsTrue(emptyErr.engaged);
			Assert::AreEqual(std::string("vp deband"), emptyErr.id);
			Assert::IsTrue(Has(emptyErr, "rendered without VP deband"));
			Assert::AreEqual(std::string("rendered without VP deband (VP debander failed)"), emptyErr.reason);

			// Engaged with a non-empty error string: carries both the fallback wording and the error text.
			const Decision withErr = VpDeband(true, false, true, true, false, "no dummy weight texture");
			Assert::IsTrue(withErr.engaged);
			Assert::AreEqual(std::string("vp deband"), withErr.id);
			Assert::IsTrue(Has(withErr, "rendered without VP deband") && Has(withErr, "no dummy weight texture"));

			// Released when each guard flips individually.
			const Decision notActive = VpDeband(false, false, true, true, false, "err");
			Assert::IsFalse(notActive.engaged, L"vpActive=false releases");
			Assert::AreEqual(std::string("vp deband"), notActive.id);

			const Decision yields = VpDeband(true, true, true, true, false, "err");
			Assert::IsFalse(yields.engaged, L"libplaceboYieldsToVp=true releases (handled by 'deband')");
			Assert::AreEqual(std::string("vp deband"), yields.id);

			const Decision slotOff = VpDeband(true, false, false, true, false, "err");
			Assert::IsFalse(slotOff.engaged, L"slotRuns=false releases");
			Assert::AreEqual(std::string("vp deband"), slotOff.id);

			const Decision notFailed = VpDeband(true, false, true, false, false, "err");
			Assert::IsFalse(notFailed.engaged, L"vpFailed=false releases");
			Assert::AreEqual(std::string("vp deband"), notFailed.id);

			const Decision dvTunnel = VpDeband(true, false, true, true, true, "err");
			Assert::IsFalse(dvTunnel.engaged, L"dvTunnelPicture=true releases");
			Assert::AreEqual(std::string("vp deband"), dvTunnel.id);

			// Sync engage + release round-trip.
			FallbackStatus::Registry registry;
			Assert::IsTrue(Sync(registry, withErr));
			Assert::IsTrue(registry.Engaged("vp deband"));
			Assert::IsFalse(Sync(registry, withErr), L"same decision again changes nothing");
			Assert::IsTrue(Sync(registry, notFailed));
			Assert::IsFalse(registry.Engaged("vp deband"));
			Assert::IsFalse(Sync(registry, notFailed), L"releasing twice changes nothing");
		}

		TEST_METHOD(MotionPresentationAndRefresh)
		{
			Assert::IsFalse(Motion(true, false, false).engaged);
			Assert::IsFalse(Motion(false, true, true).engaged, L"optical flow not requested");
			Assert::IsTrue(Has(Motion(true, true, false, "NvOFExecute"), "matcher only"));
			Assert::IsTrue(Has(Motion(true, false, true), "look-ahead"));
			// SK-MV: the no-pair causes. A deliberate choice is informational (released); the others are engaged with their own words.
			Assert::IsFalse(Motion(true, false, false, "", NoPairCause::None).engaged);
			Assert::IsFalse(Motion(true, false, false, "", NoPairCause::Deliberate).engaged, L"motion_ahead_frames 0 is a choice, not a fallback");
			Assert::IsTrue(std::string(NoPairNote(NoPairCause::Deliberate)).find("by setting") != std::string::npos);
			Assert::IsTrue(Has(Motion(true, false, false, "nvofapi64.dll not found", NoPairCause::ProducerNotRunning), "producer is not running"));
			Assert::IsTrue(Has(Motion(true, false, false, "nvofapi64.dll not found", NoPairCause::ProducerNotRunning), "nvofapi64.dll not found"));
			Assert::IsTrue(Has(Motion(true, false, false, "", NoPairCause::SizeMismatch), "does not fit"));
			Assert::IsTrue(Has(Motion(true, false, false, "", NoPairCause::Missing), "no optical-flow pair"));
			// W2-C5b: the on-demand request causes are engaged fallbacks, each in its own words.
			Assert::IsTrue(Has(Motion(true, false, false, "", NoPairCause::OnDemandLate), "not ready within the frame budget"));
			Assert::IsTrue(Has(Motion(true, false, false, "", NoPairCause::OnDemandUnavailable), "could not be made"));
			Assert::IsTrue(Has(Motion(true, false, false, "", NoPairCause::OnDemandNoBudget), "no time left in the frame"));
			Assert::IsFalse(Motion(false, false, false, "", NoPairCause::Missing).engaged, L"optical flow not requested");
			Assert::IsTrue(Has(Motion(true, true, false, "NvOFExecute", NoPairCause::Missing), "optical flow failed"), L"a real failure wins");
			Assert::IsFalse(MotionEnginePressure(false).engaged);
			Assert::IsTrue(Has(MotionEnginePressure(true), "standing optical-flow demand is dropped"), L"dropping the standing demand is visible");
			{
				// W2-C1 (B9): the one motion-engine entry, from the engine state.
				using VectorDemand::MotionEngineReason;
				using VectorDemand::MotionEngineState;
				VectorDemand::MotionEngineStatus st;
				Assert::IsFalse(MotionEngine(st).engaged, L"off with nothing affected: released");
				Assert::AreEqual(std::string("motion engine"), MotionEngine(st).id);
				st.reason = MotionEngineReason::NoStarter;
				st.reasons = 1u << static_cast<int>(MotionEngineReason::NoStarter);
				st.affected = (1u << static_cast<int>(VectorDemand::Consumer::DetailPulse)) |
					(1u << static_cast<int>(VectorDemand::Consumer::SourceMonitorPan));
				const Decision off = MotionEngine(st);
				Assert::IsTrue(off.engaged && off.id == "motion engine");
				Assert::IsTrue(Has(off, "motion engine off: no starter"), L"state and leading reason");
				Assert::IsTrue(Has(off, "take their non-motion path"), L"what runs instead");
				Assert::IsTrue(Has(off, VectorDemand::Name(VectorDemand::Consumer::DetailPulse)), L"the consumers are named");
				st.reasons |= 1u << static_cast<int>(MotionEngineReason::VramRelease);
				Assert::IsTrue(Has(MotionEngine(st), "video memory pressure"), L"every reason is listed");
				st.state = MotionEngineState::Degraded;
				st.reason = MotionEngineReason::OpticalFlowOff;
				st.reasons = 1u << static_cast<int>(MotionEngineReason::OpticalFlowOff);
				Assert::IsFalse(MotionEngine(st).engaged, L"optical_flow off is a deliberate setting: no fallback");
				st.reason = MotionEngineReason::NvofUnavailable;
				st.reasons |= 1u << static_cast<int>(MotionEngineReason::NvofUnavailable);
				Assert::IsTrue(Has(MotionEngine(st), "motion engine degraded: NVIDIA optical flow is not available"));
				Assert::IsTrue(Has(MotionEngine(st), "block searches without optical-flow pairs"));
				st.reason = MotionEngineReason::None;
				st.reasons = 0;
				Assert::IsFalse(MotionEngine(st).engaged, L"the producer's first frames: no fallback");
				st.state = MotionEngineState::On;
				st.reasons = 1u << static_cast<int>(MotionEngineReason::Resync);
				Assert::IsFalse(MotionEngine(st).engaged, L"on: released");
			}
			{
				SnapshotLeaseNotes notes;
				Assert::IsFalse(notes.Note(1000, 0).engaged, L"no lost read: released");
				Assert::IsTrue(Has(notes.Note(2000, 3), "replaced or invalidated"), L"a lost snapshot lease is visible with its count");
				Assert::IsTrue(notes.Note(2000 + 4999, 3).engaged, L"still shown while recent");
				Assert::IsFalse(notes.Note(2000 + 5000, 3).engaged, L"released after the hold without a new lost read");
				Assert::IsTrue(notes.Note(9000, 4).engaged, L"a new lost read engages it again");
			}
			// The one-engine guard's entry.
			Assert::IsFalse(NvofSessions(0, 0).engaged);
			Assert::IsFalse(NvofSessions(1, 0).engaged, L"one session per GPU is the rule");
			Assert::IsTrue(Has(NvofSessions(2, 1), "2 optical-flow engine sessions"));
			Assert::IsFalse(Presentation(false, false).engaged);
			Assert::IsTrue(Has(Presentation(true, false), "open loop"));
			Assert::IsTrue(Has(Presentation(false, true), "de-judder held"));
			const Decision kept = RefreshRate(true, 23.976, 60.0, "no matching mode");
			Assert::IsTrue(kept.engaged);
			Assert::IsTrue(Has(kept, "60.000") && Has(kept, "23.976") && Has(kept, "no matching mode"));
			Assert::IsFalse(RefreshRate(false, 23.976, 60.0, "x").engaged);
			Assert::IsFalse(RefreshRate(true, 0.0, 60.0, "x").engaged, L"unknown input rate: nothing to claim");
		}

		TEST_METHOD(HandedOffSitesHaveStableIds)
		{
			Assert::AreEqual(std::string("calibration LUT"), CalibrationLutDropped(true, "e").id);
			Assert::AreEqual(std::string("calibration patch"), CalibrationPatchFullField(true, "").id);
			Assert::AreEqual(std::string("output range"), OutputRangeComposed(true, "").id);
			Assert::AreEqual(std::string("output request"), OutputRequestRejected(true, "Limited/2.4", "").id);
			Assert::AreEqual(std::string("geometry"), GeometrySafeFit(true).id);
			Assert::AreEqual(std::string("subtitle detection"), SubtitleDetection(SubtitleLoss::CueDropped).id);
			Assert::AreEqual(std::string("SDR tone shape"), SdrToneShape(true, false, "shader did not load").id);
			// SW-FALLBACK item 3 (CB-A-6): a GPU failure of the adaptive downscale has its own id (was "output scaling").
			Assert::AreEqual(std::string("output scaling: GPU failure"), OutputScaling(true, 1, false).id);
			Assert::AreEqual(std::string("output scaling"), OutputScaling(true, 0, true).id, L"SSimDownscaler missing keeps the id");
			Assert::AreEqual(std::string("early upload"), EarlyUpload(true, false, "device").id);
			Assert::IsFalse(CalibrationLutDropped(false, "e").engaged);
			Assert::IsFalse(SubtitleDetection(SubtitleLoss::None).engaged);
			Assert::IsFalse(SdrToneShape(false, false, "").engaged, L"not requested");
			Assert::IsFalse(SdrToneShape(true, true, "").engaged);
			Assert::IsFalse(OutputScaling(false, 3, true).engaged);
			Assert::IsTrue(Has(OutputScaling(true, 0, true), "SSimDownscaler"));
			Assert::IsFalse(EarlyUpload(true, true, "").engaged);
		}

		TEST_METHOD(NativeReadbackNamesAMissingFenceAndALateFlush)
		{
			Assert::AreEqual(std::string("native readback"), NativeReadback(0, 0).id);
			Assert::IsFalse(NativeReadback(0, 0).engaged, L"fences everywhere and the flush ran: nothing to show");
			const Decision noFence = NativeReadback(2, 0);
			Assert::IsTrue(noFence.engaged);
			Assert::IsTrue(Has(noFence, "no D3D11 fence") && Has(noFence, "2 readback(s)"));
			Assert::IsFalse(Has(noFence, "late"), L"only the missing fence is named");
			const Decision late = NativeReadback(0, 3);
			Assert::IsTrue(late.engaged);
			Assert::IsTrue(Has(late, "3 readback copy") && Has(late, "a frame late"));
			Assert::IsFalse(Has(late, "no D3D11 fence"));
			const Decision both = NativeReadback(1, 1);
			Assert::IsTrue(Has(both, "no D3D11 fence") && Has(both, " and 1 readback copy"));
			Assert::IsTrue(both.reason.find("; ") == std::string::npos, L"the catalog splits on a top-level semicolon");
		}

		TEST_METHOD(ExtraRebaseAndDetailFailuresAreVisible)
		{
			const Decision extra = RebaseExtraNative("no format");
			Assert::IsTrue(extra.engaged);
			Assert::AreEqual(std::string("re-base"), extra.id, L"shares RebasePaused's id");
			Assert::AreEqual(std::string("extra picture: native frame (no format)"), extra.reason);
			Assert::AreEqual(std::string("extra picture: native frame"), RebaseExtraNative("").reason);
			FallbackStatus::Registry registry;
			Assert::IsTrue(Sync(registry, extra));
			Assert::IsTrue(Sync(registry, RebasePaused(true, 5.0, "no format")), L"the pause takes the entry over");
			Assert::IsTrue(Sync(registry, RebasePaused(false, 5.0, "")));
			Assert::IsFalse(registry.Engaged("re-base"));

			const Decision pulse = DetailPulseFailed(true, "gpu");
			Assert::IsTrue(pulse.engaged);
			Assert::AreEqual(std::string("detail pulse"), pulse.id);
			Assert::IsTrue(Has(pulse, "(gpu)"));
			Assert::IsFalse(DetailPulseFailed(false, "gpu").engaged);
			Assert::AreEqual(std::string("detail pulse"), DetailPulseFailed(false, "").id);
			const Decision restore = TextureRestoreFailed(true, "");
			Assert::IsTrue(restore.engaged);
			Assert::AreEqual(std::string("texture restore"), restore.id);
			Assert::IsFalse(TextureRestoreFailed(false, "x").engaged);
			Assert::AreEqual(std::string("texture restore"), TextureRestoreFailed(false, "x").id);
		}

		TEST_METHOD(SceneJudgeUnavailableIsVisibleAndReleases)
		{
			const Decision d = SceneJudgeUnavailable("detail pulse", true, "no frame analysis store");
			Assert::IsTrue(d.engaged);
			Assert::AreEqual(std::string("detail pulse scene judge"), d.id);
			Assert::IsTrue(Has(d, "scene judge unavailable (no frame analysis store)"));
			FallbackStatus::Registry registry;
			Assert::IsTrue(Sync(registry, d));
			Assert::IsTrue(registry.Engaged("detail pulse scene judge"));
			Assert::IsTrue(Sync(registry, SceneJudgeUnavailable("detail pulse", false, "")));
			Assert::IsFalse(registry.Engaged("detail pulse scene judge"));
			Assert::AreEqual(std::string("texture restore scene judge"), SceneJudgeUnavailable("texture restore", false, "").id);
		}

		TEST_METHOD(CustomHooksNotLoadedListsTheFailedHooks)
		{
			const Decision none = CustomHooksNotLoaded({});
			Assert::IsFalse(none.engaged);
			Assert::AreEqual(std::string("custom hooks"), none.id);
			const Decision two = CustomHooksNotLoaded({ "a.glsl", "b.glsl" });
			Assert::IsTrue(two.engaged);
			Assert::AreEqual(std::string("custom hooks"), two.id);
			Assert::AreEqual(std::string("not loaded: a.glsl, b.glsl (the picture renders without them)"), two.reason);
			const Decision many = CustomHooksNotLoaded({ "a", "b", "c", "d", "e" });
			Assert::AreEqual(std::string("not loaded: a, b, c +2 more (the picture renders without them)"), many.reason);
			Assert::AreEqual(std::string("not loaded: a, b, c (the picture renders without them)"),
				CustomHooksNotLoaded({ "a", "b", "c" }).reason);
		}

		// Batch B review M2: a gated camera fit alone (nothing else wants vectors) is Off with the gate's cause named; Off with an affected
		// consumer is an entry even for the deliberate OpticalFlowOff reason (only Degraded-by-setting is released). Never a blank reason.
		TEST_METHOD(MotionEngineOffForAGatedCameraFitNamesTheCause)
		{
			using VectorDemand::MotionEngineReason;
			using VectorDemand::MotionEngineState;
			VectorDemand::MotionEngineStatus st;
			st.state = MotionEngineState::Off;
			st.affected = 1u << static_cast<int>(VectorDemand::Consumer::CameraFit);
			st.reason = MotionEngineReason::OpticalFlowOff;
			st.reasons = 1u << static_cast<int>(MotionEngineReason::OpticalFlowOff);
			const Decision of = MotionEngine(st);
			Assert::IsTrue(of.engaged, L"off with the camera fit affected: engaged");
			Assert::AreEqual(std::string("motion engine off: optical flow is off (the matcher runs alone); camera fit take their non-motion path"),
				of.reason);
			st.reason = MotionEngineReason::NvofUnavailable;
			st.reasons = 1u << static_cast<int>(MotionEngineReason::NvofUnavailable);
			Assert::AreEqual(std::string("motion engine off: NVIDIA optical flow is not available; camera fit take their non-motion path"),
				MotionEngine(st).reason, L"the start back-off gate names NVOF");
			st.state = MotionEngineState::Degraded;
			st.reason = MotionEngineReason::OpticalFlowOff;
			st.reasons = 1u << static_cast<int>(MotionEngineReason::OpticalFlowOff);
			Assert::IsFalse(MotionEngine(st).engaged, L"degraded by the setting alone: released (unchanged)");
		}

		// Bug hunt 35 #1: the vector producer restarts with a back-off instead of stopping for the
		// session, and the stop is visible to every vector consumer while it waits.
		TEST_METHOD(VectorProducerRestartBackOffAndEntry)
		{
			using MotionAhead::ProducerRecovery;
			const unsigned long long first = ProducerRecovery::kFirstDelayMs, later = ProducerRecovery::kLaterDelayMs,
				healthy = ProducerRecovery::kHealthyMs;
			ProducerRecovery r;
			Assert::IsFalse(r.Recovering());
			Assert::AreEqual(first, static_cast<unsigned long long>(r.OnStopped(1000)));
			Assert::IsTrue(r.Recovering());
			Assert::AreEqual(first - 1000, static_cast<unsigned long long>(r.RemainingMs(2000)));
			r.OnRestarted(6000);
			Assert::IsFalse(r.Recovering());
			Assert::AreEqual(0ull, static_cast<unsigned long long>(r.RemainingMs(6000)));
			// Failing again soon after the restart: the long wait, and it stays long.
			Assert::AreEqual(later, static_cast<unsigned long long>(r.OnStopped(7000)));
			r.OnRestarted(67000);
			Assert::AreEqual(later, static_cast<unsigned long long>(r.OnStopped(67000 + healthy - 1)));
			// A restart that ran healthy for the healthy interval forgives: the short wait again.
			const uint64_t t = 200000;
			r.OnRestarted(t);
			Assert::AreEqual(first, static_cast<unsigned long long>(r.OnStopped(t + healthy)));
			Assert::AreEqual(4u, r.Stops());
			Assert::AreEqual(3u, r.Restarts());
			// A stop that never restarted (no device) keeps growing the wait.
			ProducerRecovery n;
			n.OnStopped(0);
			Assert::AreEqual(later, static_cast<unsigned long long>(n.OnStopped(first)));

			const Decision off = VectorProducer(false, true, 1, "x");
			Assert::IsFalse(off.engaged);
			Assert::AreEqual(std::string("vector producer"), off.id);
			Assert::IsFalse(VectorProducer(true, false, 3, "x").engaged);   // running again: released
			const Decision on = VectorProducer(true, true, 2, "cannot create its textures");
			Assert::IsTrue(on.engaged);
			Assert::AreEqual(std::string("vector producer"), on.id);
			Assert::IsTrue(Has(on, "cannot create its textures"));
			Assert::IsTrue(Has(on, "restarting with back-off (stop 2)"));
			FallbackStatus::Registry registry;
			Assert::IsTrue(Sync(registry, on));
			Assert::IsFalse(Sync(registry, on));   // the same stop: no heading churn
			Assert::IsTrue(Sync(registry, VectorProducer(true, false, 2)));
			Assert::IsFalse(registry.Engaged("vector producer"));
		}

		TEST_METHOD(VectorProducerBehindIsVisibleAndNeverSilent)
		{
			const Decision offNotWanted = VectorProducerBehind(false, true, 22.4, 16.7, 3);
			Assert::IsFalse(offNotWanted.engaged);
			Assert::AreEqual(std::string("vector producer behind"), offNotWanted.id);
			Assert::IsFalse(VectorProducerBehind(true, false, 10.0, 16.7, 0).engaged);

			const Decision on = VectorProducerBehind(true, true, 24.5, 16.7, 5);
			Assert::IsTrue(on.engaged);
			Assert::AreEqual(std::string("vector producer behind"), on.id);
			Assert::IsTrue(Has(on, "vector producer: behind (service 24.5 ms > period 16.7 ms"));
			Assert::IsTrue(Has(on, "5 late skipped, luma kept"));

			FallbackStatus::Registry registry;
			Assert::IsTrue(Sync(registry, on));
			Assert::IsFalse(Sync(registry, on), L"idempotent sync does not churn");
			Assert::IsTrue(Sync(registry, VectorProducerBehind(true, false, 12.0, 16.7, 5)));
			Assert::IsFalse(registry.Engaged("vector producer behind"));
		}

		// Bug hunt 31 H3: a look-ahead worker exception is visible at once and released after a run of
		// good batches (each batch retries on its own).
		TEST_METHOD(LookAheadWorkerExceptionsAreVisibleThenRecover)
		{
			LookAheadFailures motion = MotionAheadWorker();
			Assert::IsFalse(motion.Note(false).engaged);
			const Decision failed = motion.Note(true, "bad allocation");
			Assert::IsTrue(failed.engaged);
			Assert::AreEqual(std::string("motion look-ahead"), failed.id);
			Assert::IsTrue(Has(failed, "worker exception: bad allocation"));
			for (int i = 0; i < 7; ++i)
				Assert::IsTrue(motion.Note(false).engaged, L"held through seven good batches");
			Assert::IsFalse(motion.Note(false).engaged, L"released after eight");
			Assert::IsTrue(motion.Note(true).engaged);
			Assert::IsTrue(motion.Note(false).engaged, L"a new failure restarts the count");
			LookAheadFailures source = SourceResolutionWorker();
			const Decision s = source.Note(true, "x");
			Assert::AreEqual(std::string("source resolution look-ahead"), s.id);
			Assert::IsTrue(Has(s, "resolution judged on arrival only"));
			Assert::IsFalse(source.Note(false, std::string(), 1).engaged);
		}

		// Bug hunt 39 #6/#7: test and debug switches are visible outside a test harness; numbers
		// from the environment are parsed strictly.
		TEST_METHOD(DiagnosticOverridesAreVisibleAndNumbersStrict)
		{
			using namespace VpDiagnostics;
			const wchar_t block[] = L"=C:=C:\\x\0PATH=C:\\Windows\0vp_test_adapter=Intel\0VP_DEBUG_PHASE_AB=1\0"
				L"VP_CROP_TRACE_FRAMES=10\0VP_RAW_CAPTURE_PATH=D:\\raw\0VP_TEST_EMPTY=\0VP_DISABLE_AVX2=1\0"
				L"VP_RENDERER_FILTER_LOG=x\0VP_TEST_ADAPTER=dup\0\0";
			const std::vector<std::string> names = ScanEnvironmentBlock(block);
			const std::vector<std::string> want = { "VP_DEBUG_PHASE_AB", "VP_DISABLE_AVX2", "VP_RAW_CAPTURE_PATH", "VP_TEST_ADAPTER" };
			Assert::IsTrue(names == want, L"overrides only: no trace/log switches, no empty values, unique, sorted");
			Assert::IsTrue(ScanEnvironmentBlock(nullptr).empty());
			Assert::IsTrue(IsTestHarnessImage("testhost.exe") && IsTestHarnessImage("vstest.console.exe") &&
				IsTestHarnessImage("TE.ProcessHost.exe"));
			Assert::IsFalse(IsTestHarnessImage("VideoProcessor.exe"));
			Assert::IsTrue(OverridesToShow(names, true).empty(), L"inside the harness: nothing shown");
			Assert::AreEqual(std::string("diagnostic override active: VP_DEBUG_PHASE_AB, VP_DISABLE_AVX2, VP_RAW_CAPTURE_PATH, VP_TEST_ADAPTER"),
				StatusLine(OverridesToShow(names, false)));
			Assert::AreEqual(std::string(), StatusLine({}));
			const Decision d = DiagnosticOverrides(names);
			Assert::IsTrue(d.engaged);
			Assert::AreEqual(std::string("diagnostic override"), d.id);
			Assert::IsTrue(Has(d, "active: VP_DEBUG_PHASE_AB, "));
			Assert::IsFalse(DiagnosticOverrides({}).engaged);
			// This process is a test host: nothing to show whatever is set.
			Assert::IsTrue(IsTestHarnessProcess());
			Assert::IsTrue(OverridesToShow().empty());

			double v = 0.0;
			Assert::IsTrue(ParseStrictNumber(" 12.5 ", v));
			Assert::AreEqual(12.5, v);
			Assert::IsTrue(ParseStrictNumber("-1", v) && v == -1.0);
			Assert::IsTrue(ParseStrictNumber("1e3", v) && v == 1000.0);
			for (const char* bad : { "", " ", "nan", "NaN", "inf", "-inf", "infinity", "12abc", "0x10", "1e999", "1.2.3x", "--" })
				Assert::IsFalse(ParseStrictNumber(bad, v), L"rejected");
			Assert::AreEqual(7.0, StrictNumber("nan", 7.0, 0.0, 10.0), L"the fallback");
			Assert::AreEqual(10.0, StrictNumber("1e30", 7.0, 0.0, 10.0), L"clamped, never an undefined cast");
			Assert::AreEqual(0.0, StrictNumber("-5", 7.0, 0.0, 10.0));

			// AG-01..AG-05: every production env override & dump switch is visible outside a test harness.
			// Negative control: an unrelated/unset var and a *_TRACE switch must NOT be flagged.
			const wchar_t agBlock[] =
				L"VP_UNRELATED_VAR=1\0VP_CAMERA_FIT_TRACE=1\0"
				L"VP_SOURCE_ID_CONSENSUS=shadow\0VP_SOURCE_ID_EVIDENCE=log\0"
				L"VP_NVOF_TEMPORAL_HINTS=1\0VP_R6_ASYNC_EXTRAS=1\0"
				L"VP_CAMERA_DUMP=1\0VP_MOTION_BENCH=D:\\m.csv\0"
				L"VP_SID_DUMP_V4_DIR=D:\\sid\0VP_SID_R4_DUMP_PATH=D:\\r4.txt\0\0";
			const std::vector<std::string> agNames = ScanEnvironmentBlock(agBlock);
			const std::vector<std::string> agWant = {
				"VP_CAMERA_DUMP", "VP_MOTION_BENCH", "VP_NVOF_TEMPORAL_HINTS", "VP_R6_ASYNC_EXTRAS",
				"VP_SID_DUMP_V4_DIR", "VP_SID_R4_DUMP_PATH", "VP_SOURCE_ID_CONSENSUS", "VP_SOURCE_ID_EVIDENCE"
			};
			Assert::IsTrue(agNames == agWant, L"AG-01..AG-05: all 8 env switches detected; unrelated/TRACE excluded");
			Assert::IsTrue(OverridesToShow(agNames, true).empty(), L"inside the harness: nothing shown");
			Assert::IsTrue(DiagnosticOverrides(OverridesToShow(agNames, false)).engaged,
				L"outside the harness: DiagnosticOverrides engages for all 8 switches");
		}

		TEST_METHOD(MotionConsumerDeviceFailuresAreVisibleWhileRecent)
		{
			// Group D audit D3: warp / interpolation failures are listed, timing reasons are not.
			MotionConsumerFailures f;
			Assert::IsFalse(f.Note(1000, nullptr).engaged);
			Assert::IsFalse(f.Note(1100, "too late for the refresh").engaged);
			Decision d = f.Note(1200, "interpolation failed");
			Assert::IsTrue(d.engaged);
			Assert::AreEqual(std::string("motion consumers"), d.id);
			Assert::IsTrue(Has(d, "interpolation failed"));
			Assert::IsTrue(Has(d, "source frame"));
			Assert::IsTrue(f.Note(3000, nullptr).engaged);           // still recent
			Assert::IsTrue(Has(f.Note(4000, "rendered warp failed"), "rendered warp failed"));
			Assert::IsFalse(f.Note(9001, nullptr).engaged);          // 5 s without a failure
			Assert::IsTrue(f.Note(9100, "warp failed").engaged);
			Assert::IsFalse(f.Current(14100).engaged);
		}

		TEST_METHOD(CaptureUnboundIsVisibleAndReleased)
		{
			const FallbackCatalog::Decision on = FallbackCatalog::CaptureUnbound(true);
			Assert::IsTrue(on.engaged);
			Assert::AreEqual(std::string("capture extension"), on.id);
			Assert::IsTrue(on.reason.find("CPU formatters") != std::string::npos);
			const FallbackCatalog::Decision off = FallbackCatalog::CaptureUnbound(false);
			Assert::IsFalse(off.engaged);
			Assert::AreEqual(std::string("capture extension"), off.id);
		}

		TEST_METHOD(EarlyUploadRenderUploadsAreVisibleAboveTheShare)
		{
			FallbackCatalog::EarlyUploadRenderUploads f;
			// Window 1 (0..2000 ms): 100 payloads, 1 late: at or below 5 %, and below the 2-frame floor.
			for (int i = 0; i < 100; ++i)
				Assert::IsFalse(f.Note(static_cast<unsigned long long>(i) * 20 + (i == 99 ? 100 : 0), i == 10, false, false).engaged);
			// Window 2: 40 payloads, 3 late + 2 no slot + 1 waited: 5 of 40 > 5 %: engaged at the window's end.
			FallbackCatalog::Decision d;
			for (int i = 0; i < 40; ++i)
				d = f.Note(2100 + static_cast<unsigned long long>(i) * 50 + (i == 39 ? 100 : 0), i < 3, i == 5 || i == 6, i == 9);
			Assert::IsTrue(d.engaged);
			Assert::AreEqual(std::string("early upload frames"), d.id);
			Assert::IsTrue(d.reason.find("5 of 40 frames took the render upload (3 before the early upload started, 2 no slot), 1 waited") == 0,
				std::wstring(d.reason.begin(), d.reason.end()).c_str());
			// Still engaged between windows; released after a clean window.
			Assert::IsTrue(f.Note(4300, false, false, false).engaged);
			for (int i = 0; i < 50; ++i)
				d = f.Note(4400 + static_cast<unsigned long long>(i) * 50, false, false, false);
			Assert::IsFalse(d.engaged);
			// Engaged again, then no eligible payloads for two windows: released by Current.
			for (int i = 0; i < 10; ++i)
				d = f.Note(7000 + static_cast<unsigned long long>(i) * 250, true, false, false);
			Assert::IsTrue(d.engaged);
			Assert::IsTrue(f.Current(10000).engaged);
			Assert::IsFalse(f.Current(14000).engaged);
		}

		// Owner 2026-11-11 22:39 (doc 91:108): the motion compensation fallback row.
		TEST_METHOD(DitherMotionCompensationRowHasAStableIdAndText)
		{
			const Decision on = DitherMotionCompensationOff(true, "a dropped frame");
			Assert::AreEqual(std::string("dither motion compensation"), on.id);
			Assert::IsTrue(on.engaged);
			Assert::IsTrue(on.reason.find("dither: motion compensation off: a dropped frame") != std::string::npos);
			Assert::IsTrue(DitherMotionCompensationOff(true, "").engaged && !DitherMotionCompensationOff(true, "").reason.empty());
			const Decision off = DitherMotionCompensationOff(false, "x");
			Assert::AreEqual(std::string("dither motion compensation"), off.id);
			Assert::IsFalse(off.engaged);
		}

		TEST_METHOD(DitherVectorRowsHaveStableIdsAndTexts)
		{
			// W2-C8: the four automatic steps down of the sigma-delta's vector chain (motion.estimation DitherVectorSource.h).
			const Decision matcher = DitherVectorsMatcherField(true);
			const Decision onDemand = DitherVectorsOnDemand(true);
			const Decision own = DitherVectorsOwnSearch(true, "no field for this pair");
			const Decision unvalidated = DitherVectorsUnvalidated(true);
			Assert::AreEqual(std::string("dither vectors matcher"), matcher.id);
			Assert::AreEqual(std::string("dither vectors on demand"), onDemand.id);
			Assert::AreEqual(std::string("dither vectors own search"), own.id);
			Assert::AreEqual(std::string("dither vectors unvalidated"), unvalidated.id);
			Assert::IsTrue(matcher.engaged && onDemand.engaged && own.engaged && unvalidated.engaged);
			Assert::IsFalse(matcher.reason.empty());
			Assert::IsFalse(onDemand.reason.empty());
			Assert::IsFalse(own.reason.empty());
			Assert::IsFalse(unvalidated.reason.empty());
			// The own-search entry carries the reason it was passed.
			Assert::IsTrue(own.reason.find("no field for this pair") != std::string::npos);

			// Released: same ids, not engaged.
			const Decision released[4] = { DitherVectorsMatcherField(false), DitherVectorsOnDemand(false),
				DitherVectorsOwnSearch(false, "ignored"), DitherVectorsUnvalidated(false) };
			const char* ids[4] = { "dither vectors matcher", "dither vectors on demand", "dither vectors own search",
				"dither vectors unvalidated" };
			for (int i = 0; i < 4; ++i)
			{
				Assert::AreEqual(std::string(ids[i]), released[i].id);
				Assert::IsFalse(released[i].engaged);
			}
		}

		// GEM-025(a) (G-T3): OcclusionMaskDisabled catalog decision and FallbackPlainText sentence.
		TEST_METHOD(OcclusionMaskDisabledCatalogAndPlainText)
		{
			const Decision on = OcclusionMaskDisabled(true);
			Assert::IsTrue(on.engaged);
			Assert::AreEqual(std::string("occlusion mask"), on.id);
			Assert::IsTrue(Has(on, "disabled by libplacebo"));
			const Decision off = OcclusionMaskDisabled(false);
			Assert::IsFalse(off.engaged);
			Assert::AreEqual(std::string("occlusion mask"), off.id);
			const std::string plain = FallbackPlainText::Sentence("occlusion mask");
			Assert::IsFalse(plain.empty(), L"FallbackPlainText must define a plain sentence for occlusion mask");
			Assert::IsTrue(plain.find("occlusion mask") != std::string::npos);
		}

		// W6-SEAL (PROD-H-02): MotionAheadP1Deferral catalog decision has stable id and clear reason.
		TEST_METHOD(MotionAheadP1DeferralRowHasStableIdAndText)
		{
			const Decision on = MotionAheadP1Deferral(true, 42u, 4ull);
			Assert::AreEqual(std::string("motion ahead P1"), on.id);
			Assert::IsTrue(on.engaged);
			Assert::IsTrue(Has(on, "42") && Has(on, "4"));
			const Decision off = MotionAheadP1Deferral(false, 42u, 4ull);
			Assert::AreEqual(std::string("motion ahead P1"), off.id);
			Assert::IsFalse(off.engaged);
		}

		// PKG-INA2 B1 (IN-A-03; D:\codex\vp-handover\p3-audit\ina2-spec.md s5 commit B). Assumed builder:
		//   Decision SourceRangeOverride(bool notApplied, const std::string& setting, VideoFrameEncoding enc,
		//       bool nativeRgbIngestOn, bool gpuUnpackFailed);
		// Wording from the spec: reason "source_range <setting> is not applied: <enc> is converted on the CPU to 10-bit 4:2:0
		// with the format's own range", suffix "; turn native_rgb_ingest on to apply it" (ingest off) or "; the GPU unpack
		// failed this session" (the session fallback). RED on c9a7edae8 by compile (no builder).
		TEST_METHOD(Ina2SourceRangeOverrideRowNamesTheSettingTheFormatAndTheCause)
		{
			const char* const id = "source range override";
			struct Format { VideoFrameEncoding encoding; const char* name; };
			const Format formats[] = { { VideoFrameEncoding::R210, "r210" }, { VideoFrameEncoding::R10b, "R10b" },
				{ VideoFrameEncoding::R10l, "R10l" }, { VideoFrameEncoding::R12B, "R12B" }, { VideoFrameEncoding::R12L, "R12L" } };
			for (const Format& f : formats)
				for (const char* setting : { "full", "limited" })
				{
					const std::string what = std::string(f.name) + " " + setting;
					const std::wstring w(what.begin(), what.end());
					const Decision off = SourceRangeOverride(true, setting, f.encoding, false, false);
					Assert::AreEqual(std::string(id), off.id, (w + L": stable id").c_str());
					Assert::IsTrue(off.engaged, (w + L": engaged while not applied").c_str());
					const std::string head = std::string("source_range ") + setting + " is not applied: " + f.name + " is converted";
					Assert::IsTrue(off.reason.compare(0, head.size(), head) == 0, (w + L": names the setting and the format").c_str());
					Assert::IsTrue(Has(off, "10-bit 4:2:0") && Has(off, "the format's own range"), (w + L": says what runs").c_str());
					Assert::IsTrue(Has(off, "; turn native_rgb_ingest on to apply it"), (w + L": ingest off: the remedy").c_str());
					Assert::IsFalse(Has(off, "GPU unpack failed"), (w + L": ingest off: no failure suffix").c_str());
					const Decision failed = SourceRangeOverride(true, setting, f.encoding, true, true);
					Assert::AreEqual(std::string(id), failed.id, (w + L": stable id after a failure").c_str());
					Assert::IsTrue(failed.engaged, (w + L": engaged after the session fallback").c_str());
					Assert::IsTrue(failed.reason.compare(0, head.size(), head) == 0, (w + L": the same head after a failure").c_str());
					Assert::IsTrue(Has(failed, "; the GPU unpack failed this session"), (w + L": failure suffix").c_str());
					Assert::IsFalse(Has(failed, "turn native_rgb_ingest on"), (w + L": ingest is on: no remedy suffix").c_str());
					const Decision honoured = SourceRangeOverride(false, setting, f.encoding, true, false);
					Assert::AreEqual(std::string(id), honoured.id, (w + L": released under the same id").c_str());
					Assert::IsFalse(honoured.engaged, (w + L": released when applied").c_str());
				}
			// Constant while the state lasts: the heading changes once, not per frame; release changes it back once.
			FallbackStatus::Registry registry;
			const Decision a = SourceRangeOverride(true, "full", VideoFrameEncoding::R210, false, false);
			const Decision b = SourceRangeOverride(true, "full", VideoFrameEncoding::R210, false, false);
			Assert::AreEqual(a.reason, b.reason, L"the same facts give the same reason");
			Assert::IsTrue(Sync(registry, a), L"first engage changes the heading");
			Assert::IsFalse(Sync(registry, b), L"the same state again changes nothing");
			Assert::IsTrue(registry.Engaged(id), L"listed");
			Assert::IsTrue(Sync(registry, SourceRangeOverride(false, "full", VideoFrameEncoding::R210, false, false)), L"release changes it");
			Assert::IsFalse(registry.Engaged(id), L"released");
			// The plain sentence (spec, FallbackPlainText).
			Assert::AreEqual(std::string("Your source range setting is not applied on the processor conversion path; the format's own range is used"),
				std::string(FallbackPlainText::Sentence(id)), L"plain sentence");
		}

		// SW-FALLBACK item 1 (CB-A-4; D:\codex\vp-handover\p3-audit\swc-fallback-spec.md CONTRACT): a failed de-judder pair
		// GPU unpack was counted (DvGpuUnpackSession m_dejudderFailures) and logged, never shown. Contract factory:
		//   LookAheadFailures FallbackCatalog::DejudderPairUnpackFailures()
		//     = LookAheadFailures("de-judder pair unpack", "de-judder pair unpack failed: frames shown without the GPU pair")
		// with the failure count N in the engaged reason. RED on e25669215 by compile: the factory does not exist.
		TEST_METHOD(DejudderPairUnpackFailuresAreVisibleWithTheirCountThenRelease)
		{
			const char* const id = "de-judder pair unpack";
			LookAheadFailures pair = DejudderPairUnpackFailures();
			const Decision clean = pair.Note(false);
			Assert::AreEqual(std::string(id), clean.id, L"stable id while clean");
			Assert::IsFalse(clean.engaged, L"good pairs alone never engage");
			// Derivation of the count bar: the contract's `without` text and the `what` texts below carry no digit, so the
			// digits of the reason are exactly the decimal failure count noted so far.
			Decision failed;
			for (int i = 0; i < 3; ++i)
				failed = pair.Note(true);
			Assert::IsTrue(failed.engaged, L"a failed pair engages");
			Assert::AreEqual(std::string(id), failed.id);
			Assert::IsTrue(Has(failed, "de-judder pair unpack failed: frames shown without the GPU pair"), L"says what runs instead");
			Assert::AreEqual(std::string("3"), Digits(failed.reason), L"the reason carries the count of three failures");
			failed = pair.Note(true, "device removed");
			Assert::AreEqual(std::string("4"), Digits(failed.reason), L"the count follows the failures");
			Assert::IsTrue(Has(failed, "device removed"), L"the unpacker's error is shown");
			// Release: held through releaseAfterGood - 1 good pairs, released on the releaseAfterGood-th.
			const unsigned releaseAfterGood = 3;
			for (unsigned i = 0; i + 1 < releaseAfterGood; ++i)
				Assert::IsTrue(pair.Note(false, std::string(), releaseAfterGood).engaged, L"held while good pairs accumulate");
			const Decision released = pair.Note(false, std::string(), releaseAfterGood);
			Assert::IsFalse(released.engaged, L"released after releaseAfterGood good pairs");
			Assert::AreEqual(std::string(id), released.id, L"released under the same id");
			// Through the registry: the heading carries the entry with its count, then shows none.
			FallbackStatus::Registry registry;
			LookAheadFailures shown = DejudderPairUnpackFailures();
			Assert::IsTrue(Sync(registry, shown.Note(true)));
			Assert::IsTrue(Sync(registry, shown.Note(true)));
			const std::string heading = registry.Heading();
			Assert::IsTrue(heading.find(id) != std::string::npos, L"listed in the heading");
			Assert::AreEqual(std::string("2"), Digits(heading), L"the heading carries the count of two failures");
			Assert::IsTrue(Sync(registry, shown.Note(false, std::string(), 1)));
			Assert::AreEqual(std::string("Fallbacks engaged: none"), registry.Heading());
			AssertListedWithSentence(id);
		}

		// SW-FALLBACK item 3 (CB-A-6): about eight downgrades shared the id "output scaling" and the one-time notice is per id,
		// so after a missing-input notice a GPU failure was never announced. Contract ids: "output scaling: GPU failure" for
		// the GPU failures, "output scaling: missing input" for per-frame missing inputs (no vectors, no cut verdict, no grain
		// level), "output scaling" for the rest. RED on e25669215: both builders return "output scaling"; the second Take is
		// empty.
		// CPU only: tests FallbackCatalog pure string decisions; no GPU device is created.
		BEGIN_TEST_METHOD_ATTRIBUTE(OutputScalingGpuFailureAfterAMissingInputGetsItsOwnNotice)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(OutputScalingGpuFailureAfterAMissingInputGetsItsOwnNotice)
		{
			const Decision noVectors = OutputScalingUpscale(true, false, std::string(), true, "no motion map");
			Assert::IsTrue(noVectors.engaged);
			Assert::AreEqual(std::string("output scaling: missing input"), noVectors.id, L"no vectors is a missing input");
			const Decision upGpu = OutputScalingUpscale(true, true, "ScalerPass failed", false, std::string());
			Assert::IsTrue(upGpu.engaged);
			Assert::AreEqual(std::string("output scaling: GPU failure"), upGpu.id, L"adaptive upscale failed on the GPU");
			const Decision downGpu = OutputScaling(true, 1, false);
			Assert::IsTrue(downGpu.engaged);
			Assert::AreEqual(std::string("output scaling: GPU failure"), downGpu.id, L"adaptive downscale failed on the GPU");

			FallbackStatus::Registry registry;
			FallbackStatus::Notices notices;
			Assert::IsTrue(Sync(registry, noVectors));
			const std::vector<std::string> first = notices.Take(registry.Heading());
			Assert::AreEqual(size_t(1), first.size(), L"the missing input is announced");
			Assert::AreEqual(noVectors.id, first[0]);
			Assert::IsTrue(Sync(registry, upGpu));
			const std::vector<std::string> second = notices.Take(registry.Heading());
			Assert::AreEqual(size_t(1), second.size(), L"the GPU failure that follows is announced too");
			Assert::AreEqual(std::string("output scaling: GPU failure"), second[0]);
			// Negative control: another missing-input cause is the same downgrade, so no further notice.
			Assert::IsTrue(Sync(registry, OutputScalingUpscale(true, false, std::string(), true, "NLS active")));
			Assert::AreEqual(size_t(0), notices.Take(registry.Heading()).size(), L"one notice per id");
			// Negative control: the rest keep "output scaling" (SSimDownscaler missing is a shader-list choice).
			Assert::AreEqual(std::string("output scaling"), OutputScaling(true, 0, true).id);
			Assert::IsFalse(OutputScalingUpscale(false, true, "x", true, "y").engaged, L"not requested: released");
			AssertListedWithSentence("output scaling: GPU failure");
			AssertListedWithSentence("output scaling: missing input");
			AssertListedWithSentence("output scaling");
		}

		// SW-FALLBACK item 5 (CB-B-8): the re-base forced to factor 1 while smooth motion or deinterlacing runs reached only
		// DebugLog (EntrancePlanner.inl). Contract builder:
		//   Decision FallbackCatalog::RebaseForcedToOne(bool rebaseWanted, bool forced, const std::string& cause)
		// id "re-base factor"; the engaged reason names the cause. RED on e25669215 by compile: no builder.
		TEST_METHOD(RebaseForcedToOneIsVisibleAndNamesTheCause)
		{
			const char* const id = "re-base factor";
			const Decision smooth = RebaseForcedToOne(true, true, "smooth motion");
			Assert::IsTrue(smooth.engaged, L"wanted and forced: engaged");
			Assert::AreEqual(std::string(id), smooth.id);
			Assert::IsTrue(Has(smooth, "smooth motion"), L"names the cause");
			const Decision deinterlace = RebaseForcedToOne(true, true, "deinterlace");
			Assert::IsTrue(deinterlace.engaged);
			Assert::AreEqual(std::string(id), deinterlace.id);
			Assert::IsTrue(Has(deinterlace, "deinterlace"), L"names its own cause");
			Assert::IsFalse(Has(deinterlace, "smooth motion"), L"the cause is the argument, not fixed words");
			// Negative controls: not forced, or no re-base wanted, is no downgrade.
			const Decision notForced = RebaseForcedToOne(true, false, "smooth motion");
			Assert::IsFalse(notForced.engaged, L"not forced: released");
			Assert::AreEqual(std::string(id), notForced.id, L"released under the same id");
			Assert::IsFalse(RebaseForcedToOne(false, true, "smooth motion").engaged, L"not wanted: released");
			Assert::IsFalse(RebaseForcedToOne(false, false, std::string()).engaged);
			FallbackStatus::Registry registry;
			Assert::IsTrue(Sync(registry, smooth));
			Assert::IsFalse(Sync(registry, RebaseForcedToOne(true, true, "smooth motion")), L"steady state: no heading change");
			Assert::IsTrue(Sync(registry, notForced));
			Assert::AreEqual(std::string("Fallbacks engaged: none"), registry.Heading());
			AssertListedWithSentence(id);
		}

		// SW-REPAIR TD-12 (b) (p3-audit\sw-repair-spec.md, pinned contract): temporal_detail = on does nothing at runtime (TD v2 is
		// not wired), and nothing visible said so. Contract: FallbackCatalog::TemporalDetailNotWired(bool settingOn), id
		// "repair.temporal_detail.unwired", engaged iff settingOn with the reason "temporal detail: not wired in this build", listed
		// in AllIds() (so FallbackPlainText has a sentence for it). RED at e25669215 by compile (no builder).
		// Negative control: the setting off releases the entry, and a registry that only ever sees "off" never lists it.
		TEST_METHOD(TemporalDetailNotWiredIsVisibleOnlyWhileTheSettingIsOn)
		{
			const char* const id = "repair.temporal_detail.unwired";
			const Decision on = TemporalDetailNotWired(true);
			Assert::AreEqual(std::string(id), on.id, L"stable id");
			Assert::IsTrue(on.engaged, L"the setting on: engaged");
			Assert::AreEqual(std::string("temporal detail: not wired in this build"), on.reason, L"the pinned reason");
			const Decision off = TemporalDetailNotWired(false);
			Assert::AreEqual(std::string(id), off.id, L"released under the same id");
			Assert::IsFalse(off.engaged, L"the setting off: released");
			const std::vector<std::string> ids = AllIds();
			Assert::IsTrue(std::find(ids.begin(), ids.end(), std::string(id)) != ids.end(), L"AllIds lists the entry");
			Assert::IsFalse(std::string(FallbackPlainText::Sentence(id)).empty(), L"FallbackPlainText has a sentence for the entry");

			FallbackStatus::Registry registry;
			Assert::IsTrue(Sync(registry, on), L"engaging changes the heading");
			Assert::IsFalse(Sync(registry, TemporalDetailNotWired(true)), L"the same state every frame changes nothing");
			Assert::IsTrue(registry.Engaged(id), L"listed while the setting is on");
			Assert::IsTrue(Sync(registry, off), L"switching the setting off releases it");
			Assert::IsFalse(registry.Engaged(id), L"released");

			FallbackStatus::Registry neverOn;
			Assert::IsFalse(Sync(neverOn, off), L"negative control: off from the start changes nothing");
			Assert::IsFalse(Sync(neverOn, TemporalDetailNotWired(false)), L"negative control: off every frame changes nothing");
			Assert::IsFalse(neverOn.Engaged(id), L"negative control: off never lists the entry");
		}

		// SW-REPAIR TD-12 (b): the entry is synced at the existing per-frame fallback sync point of the VP-V host
		// (segments\CoreSegments.inl, where the per-frame SyncFallback calls are, e.g. FallbackCatalog::RateAssumed; no Bill
		// file), from the temporal_detail setting (VpvRendererFields::temporalDetail). RED at e25669215: no call site.
		// Control: the same reader finds the existing RateAssumed sync in that file, so a miss is not a read failure.
		TEST_METHOD(TemporalDetailNotWiredIsSyncedAtThePerFrameSyncPoint)
		{
			const std::string text = VpvSourceWithoutComments("segments\\CoreSegments.inl");
			Assert::IsTrue(text.find("SyncFallback(FallbackCatalog::RateAssumed(") != std::string::npos,
				L"control: the reader finds the existing per-frame RateAssumed sync in CoreSegments.inl");
			const size_t call = text.find("FallbackCatalog::TemporalDetailNotWired(");
			Assert::IsTrue(call != std::string::npos, L"CoreSegments.inl calls FallbackCatalog::TemporalDetailNotWired");
			// Handed to SyncFallback directly (SyncFallback(FallbackCatalog::TemporalDetailNotWired(...))) or through a local
			// decision synced in the next statements.
			const size_t before = call >= 40 ? call - 40 : 0;
			const bool direct = text.substr(before, call - before).find("SyncFallback(") != std::string::npos;
			const bool next = text.substr(call, 300).find("SyncFallback(") != std::string::npos;
			Assert::IsTrue(direct || next, L"the decision is handed to SyncFallback at the call site");
			const size_t from = call >= 400 ? call - 400 : 0;
			Assert::IsTrue(text.substr(from, 800).find("temporalDetail") != std::string::npos,
				L"the decision is taken from the temporal_detail setting (temporalDetail)");
		}
	};
}
