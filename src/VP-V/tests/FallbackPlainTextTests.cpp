// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

// Built without the test project's precompiled header: keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// Every id in src/VP-V/core/FallbackCatalog.h has its own plain sentence.

#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/FallbackPlainText.h>

#include <algorithm>
#include <fstream>
#include <iterator>
#include <set>
#include <string>
#include <vector>
#include <VP-V/core/FallbackStatus.h>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace FallbackPlainTextTest
{
	// PKG-INA1 T5: the repository root from this file's path (as SettingsTestSupport.h does), and a whole-file read.
	inline std::string RepoRoot()
	{
		std::string path = __FILE__;
		std::replace(path.begin(), path.end(), '/', '\\');
		const size_t src = path.rfind("\\src\\");
		return src == std::string::npos ? std::string() : path.substr(0, src + 1);
	}
	inline std::string ReadSource(const std::string& relative)
	{
		std::ifstream file(RepoRoot() + relative, std::ios::binary);
		return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
	}

	TEST_CLASS(FallbackPlainTextTests)
	{
	public:
		TEST_METHOD(EveryCatalogIdHasItsOwnSentence)
		{
			const std::vector<std::string> ids = FallbackCatalog::AllIds();
			Assert::IsTrue(ids.size() >= 102u, L"FallbackCatalog::AllIds must list all static and dynamic catalog ids");
			const std::string unknownPrefix = "A processing step was switched off";
			std::set<std::string> seen;
			for (const std::string& id : ids)
			{
				Assert::IsTrue(seen.insert(id).second, L"FallbackCatalog::AllIds must not contain duplicates");
				const std::string direct = FallbackPlainText::Sentence(id);
				Assert::IsFalse(direct.empty(), L"FallbackPlainText::Sentence must be non-empty for every catalog id");
				const std::string text = FallbackNoticeText(id, std::string());
				Assert::IsFalse(text.empty(), L"sentence is empty");
				Assert::IsTrue(text.compare(0, unknownPrefix.size(), unknownPrefix) != 0, L"id fell through to the default");
				Assert::IsTrue(text != id, L"sentence is the raw id");
				Assert::IsTrue(text.find(' ') != std::string::npos, L"sentence is not a sentence");
				if (id.find('_') != std::string::npos || id.find('.') != std::string::npos)
					Assert::IsTrue(text.find(id) == std::string::npos, L"technical id must not leak verbatim into plain text");
			}

			// Every product.* entry in ProductEntries also resolves to a plain sentence rather than leaking "product.*".
			size_t productCount = 0;
			const FallbackCatalog::ProductEntry* products = FallbackCatalog::ProductEntries(&productCount);
			Assert::IsTrue(products != nullptr && productCount >= 30u, L"ProductEntries must be non-empty");
			for (size_t i = 0; i < productCount; ++i)
			{
				const std::string pid = products[i].id;
				const std::string direct = FallbackPlainText::Sentence(pid);
				Assert::IsFalse(direct.empty(), L"product.* id must resolve to a plain sentence");
				const std::string text = FallbackNoticeText(pid, std::string());
				Assert::IsTrue(text.compare(0, unknownPrefix.size(), unknownPrefix) != 0, L"product.* fell through to default");
				Assert::IsTrue(text.find("product.") == std::string::npos, L"raw product.* prefix must not leak");
			}

			// Extra non-catalog host, module, and segment runtime ids kept mapped in FallbackPlainText.
			const char* extras[] = {
				"re-base warm-up", "timeline", "picture precision", "libplacebo errors",
				"motion.u7_scene", "refresh rate", "skeleton_scene_no_grid",
				"global shortcuts", "frame analysis", "entrance segment S1", "output segment S2", "output segment S3",
				"entrance once", "entrance once fill", "re-base precision", "ingress switches",
				"extended range one-pass carry", "temporal entrance", "presentation owner", "repeat reuse",
				"LED measurement", "gamma boost", "Dynamic Drive", "LED drive", "projector",
				"LED cut judge", "LED look-ahead cut judge", "projector framing",
				"nets: bypassed", "nets: degraded",
				"capture GPU unpack", "native RGB GPU unpack", "delay budget", "look-ahead",
				"queue analysis floor", "render-ahead", "calibration LUT BTB/WTW", "calibration LUT stage",
				"calibration LUT slope", "vector_engine_refined_field", "vector_engine_long_pair",
				"grain_level_temporal", "Dolby Vision metadata", "Dolby Vision source range",
				"Dolby Vision scene metadata", "Dolby Vision GPU unpack", "Dolby Vision trims",
				"DV tone mapping", "VP deband", "4K route", "display repeat",
				"source range override"   // PKG-INA2 B1 (IN-A-03)
			};
			for (const char* id : extras)
			{
				const std::string sid(id);
				const std::string sentence = FallbackPlainText::Sentence(sid);
				Assert::IsFalse(sentence.empty(), L"extra runtime id must stay mapped");
				const std::string notice = FallbackNoticeText(sid, std::string());
				Assert::IsTrue(notice.compare(0, unknownPrefix.size(), unknownPrefix) != 0,
					L"runtime id must not fall through to generic template");
				if (sid.find('_') != std::string::npos || sid.find('.') != std::string::npos)
					Assert::IsTrue(notice.find(sid) == std::string::npos, L"technical id must not leak verbatim");
			}
		}

		// PKG-INA1 T5: the lost-DV-metadata row is "Dolby Vision metadata" (mapped above, engaged by DvHostStage); the
		// test-only id "dv_metadata_lost" is retired with its builder and the MetadataHolder adapter. No source in the
		// signal module emits it as a string literal, it is not a catalog id, and it has no sentence of its own.
		// Fails on c9a7edae8: DvFallbacks.h still returns "dv_metadata_lost" from DvMetadataLostId().
		TEST_METHOD(RetiredDvMetadataLostIdAppearsNowhere)
		{
			const std::string quoted = "\"dv_metadata_lost\"";
			const char* sources[] = { "src\\VP-V\\modules\\input\\signal\\DvFallbacks.h",
				"src\\VP-V\\modules\\input\\signal\\DvResyncReader.h", "src\\VP-V\\modules\\input\\signal\\ResyncCore.cpp",
				"src\\VP-V\\core\\FallbackCatalog.h", "src\\VP-V\\core\\FallbackPlainText.h" };
			for (const char* relative : sources)
			{
				const std::string text = ReadSource(relative);
				const std::wstring name(relative, relative + std::char_traits<char>::length(relative));
				Assert::IsFalse(text.empty(), (L"source found from __FILE__: " + name).c_str());
				Assert::IsTrue(text.find(quoted) == std::string::npos, (L"retired id still emitted in " + name).c_str());
			}
			// Negative control on the same reader: the live id is found where it is mapped.
			Assert::IsTrue(ReadSource("src\\VP-V\\core\\FallbackPlainText.h").find("\"Dolby Vision metadata\"") != std::string::npos,
				L"the live row's id is read from FallbackPlainText.h");
			const std::vector<std::string> ids = FallbackCatalog::AllIds();
			Assert::IsTrue(std::find(ids.begin(), ids.end(), "dv_metadata_lost") == ids.end(), L"not a catalog id");
			Assert::AreEqual(std::string(""), std::string(FallbackPlainText::Sentence("dv_metadata_lost")), L"no sentence of its own");
			Assert::IsFalse(std::string(FallbackPlainText::Sentence("Dolby Vision metadata")).empty(), L"the live row keeps its sentence");
		}

		TEST_METHOD(PRepairM3CropBandsMissingIdsAreCatalogued)
		{
			// P-REPAIR M3 (C4): the crop success is a status-line suffix, not a fallback. The .crop product ids are fallbacks for
			// the one degraded case, a crop product read WITHOUT grain-split bands; their catalogue texts say so, they differ
			// from the parent entries, and they resolve to plain sentences.
			struct Want { const char* id; const char* parent; const char* text; };
			const Want wants[] = {
				{ "product.detail_pulse.crop", "product.detail_pulse", "detail pulse reads a crop product without grain-split bands for the active picture" },
				{ "product.debander.crop", "product.debander", "debander reads a crop product without grain-split bands for the active picture" },
			};
			const std::string unknownPrefix = "A processing step was switched off";
			for (const Want& w : wants)
			{
				const FallbackCatalog::ProductEntry* e = FallbackCatalog::FindProductEntry(w.id);
				Assert::IsTrue(e != nullptr, L"M3 crop id must be in ProductEntries");
				Assert::AreEqual(std::string(w.text), std::string(e->text), L"M3 crop catalog text must be exact");
				Assert::IsTrue(std::string(e->text).find("reads the shared crop products") == std::string::npos,
					L"the catalogue text is the missing-bands case, not the success wording");
				const FallbackCatalog::ProductEntry* parent = FallbackCatalog::FindProductEntry(w.parent);
				Assert::IsTrue(parent != nullptr, L"parent product id stays catalogued");
				Assert::IsTrue(std::string(parent->text) != std::string(e->text), L"crop line differs from the parent decline line");

				const std::string note = "P11 crop rect (0,16)-(256,112) block 8: no grain-split bands for the crop grid (no P10 crop blocks); "
					"default display facts for terms 3 zw / 4 z";
				const FallbackCatalog::Decision d = FallbackCatalog::ProductFallback(w.id, note);
				Assert::IsTrue(d.engaged, L"ProductFallback engages the crop id");
				Assert::AreEqual(std::string(w.id), std::string(d.id));
				Assert::AreEqual(std::string(w.text) + ": " + note, std::string(d.reason), L"reason = catalog text + ': ' + note");

				const std::string notice = FallbackNoticeText(w.id, std::string());
				Assert::IsTrue(notice.compare(0, unknownPrefix.size(), unknownPrefix) != 0, L"crop id must not fall through to the default sentence");
				Assert::IsTrue(notice.find(w.id) == std::string::npos, L"crop id must not leak verbatim");
			}
		}

		TEST_METHOD(ReasonIsAppendedInBrackets)
		{
			const std::string plain = FallbackNoticeText("deband", std::string());
			Assert::AreEqual(plain + " (shader failed)", FallbackNoticeText("deband", "shader failed"));
		}

		TEST_METHOD(FormatHeadingNoticeExtractsReasonAndHidesRawIds)
		{
			const std::string heading = FallbackStatus::Format({
				{ "skeleton_gpu_light_pending", "warming up (pass 1; wait)" },
				{ "output.encoding_repair", "repair hook disabled" },
				{ "global shortcuts", "hotkey hook refused" },
				{ "projector framing", "" },
			});
			const std::string light = FallbackPlainText::FormatHeadingNotice("skeleton_gpu_light_pending", heading);
			Assert::IsTrue(light.find("skeleton_gpu_light_pending") == std::string::npos, L"raw snake_case id must not leak");
			Assert::IsTrue(light.find("(warming up (pass 1; wait))") != std::string::npos, L"nested parens and '; ' preserved");

			const std::string encoding = FallbackPlainText::FormatHeadingNotice("output.encoding_repair", heading);
			Assert::IsTrue(encoding.find("output.encoding_repair") == std::string::npos, L"raw dotted id must not leak");
			Assert::IsTrue(encoding.find("(repair hook disabled)") != std::string::npos, L"matching reason appended");

			const std::string shortcuts = FallbackPlainText::FormatHeadingNotice("global shortcuts", heading);
			Assert::AreEqual(std::string("Global keyboard shortcuts could not be registered (hotkey hook refused)"), shortcuts);

			const std::string framing = FallbackPlainText::FormatHeadingNotice("projector framing", heading);
			Assert::AreEqual(std::string("Projector command framing fell back to script mode after no response"), framing);

			// Negative control: unknown id in heading falls back to the generic template.
			const std::string unknown = FallbackPlainText::FormatHeadingNotice("__unknown_heading_id__", heading);
			Assert::AreEqual(std::string("A processing step was switched off: __unknown_heading_id__"), unknown);
		}

		// SW-FALLBACK item 2 (CB-A-5): the GUI re-parses ids from the heading text (FallbackStatus::Ids / Notices::Take and
		// ExtractReasonFromHeading), so an unbalanced "(" in embedded external error text left the parser inside a reason
		// for the rest of the heading: every later entry lost its one-time notice. The public path is unchanged: Registry ->
		// Heading() -> Notices::Take / FormatHeadingNotice. RED on e25669215: Take returns only the first id.
		TEST_METHOD(UnbalancedParenthesisInAReasonDoesNotHideLaterNotices)
		{
			FallbackStatus::Registry registry;
			registry.Engage("capture GPU unpack", "CPU formatters for the session: foo (bar");
			registry.Engage("vp deband", "shader failed");
			FallbackStatus::Notices notices;
			const std::string heading = registry.Heading();
			const std::vector<std::string> fresh = notices.Take(heading);
			Assert::AreEqual(size_t(2), fresh.size(), L"both engaged entries are announced");
			Assert::AreEqual(std::string("capture GPU unpack"), fresh[0]);
			Assert::AreEqual(std::string("vp deband"), fresh[1]);
			Assert::AreEqual(FallbackNoticeText("vp deband", "shader failed"),
				FallbackPlainText::FormatHeadingNotice("vp deband", heading), L"the later notice keeps its own reason");
			const std::string first = FallbackPlainText::FormatHeadingNotice("capture GPU unpack", heading);
			Assert::IsTrue(first.find("foo") != std::string::npos && first.find("bar") != std::string::npos,
				L"the external error text still reaches the first notice");
			// Entries engaged later are announced as well.
			registry.Engage("dither", "shader did not load");
			registry.Engage("geometry", "safe fit");
			const std::vector<std::string> later = notices.Take(registry.Heading());
			Assert::AreEqual(size_t(2), later.size(), L"entries after the unbalanced one are announced");
			Assert::AreEqual(std::string("dither"), later[0]);
			Assert::AreEqual(std::string("geometry"), later[1]);
		}

		// SW-FALLBACK item 2 negative control (passes on e25669215 and must stay green): balanced parentheses in a reason
		// keep both notices and the exact reason text in the notice.
		TEST_METHOD(BalancedParenthesesInAReasonKeepNoticesAndText)
		{
			FallbackStatus::Registry registry;
			registry.Engage("capture GPU unpack", "CPU formatters for the session: foo (bar)");
			registry.Engage("vp deband", "shader failed");
			FallbackStatus::Notices notices;
			const std::string heading = registry.Heading();
			const std::vector<std::string> fresh = notices.Take(heading);
			Assert::AreEqual(size_t(2), fresh.size());
			Assert::AreEqual(std::string("capture GPU unpack"), fresh[0]);
			Assert::AreEqual(std::string("vp deband"), fresh[1]);
			Assert::AreEqual(FallbackNoticeText("capture GPU unpack", "CPU formatters for the session: foo (bar)"),
				FallbackPlainText::FormatHeadingNotice("capture GPU unpack", heading), L"balanced text unchanged");
			Assert::AreEqual(FallbackNoticeText("vp deband", "shader failed"),
				FallbackPlainText::FormatHeadingNotice("vp deband", heading));
			Assert::AreEqual(size_t(0), notices.Take(heading).size(), L"announced once");
		}

		// SW-DRIVE R4 MEDIUM: the runtime id LedDriveModule::kRestoreFallbackId
		// (src/VP-V/modules/drive/led_compensation/LedDriveModule.h) has its own plain sentence.
		// The literal is used here: that header pulls in the projector driver, LED controller and measurement modules.
		// Fails on 7e3460057: FallbackPlainText.h has no "LED restore" row, so Sentence() returns "".
		TEST_METHOD(LedRestoreHasItsOwnSentence)
		{
			const std::string id = "LED restore";
			const std::string expected = "The projector LED could not be returned to its level from before VP started, "
				"so it was set to the configured LED ceiling";
			Assert::AreEqual(expected, std::string(FallbackPlainText::Sentence(id)), L"LED restore has its own sentence");

			const std::string reason = "restored to led_ceiling (pre-VP level unknown)";
			const std::string notice = FallbackNoticeText(id, reason);
			const std::string unknownPrefix = "A processing step was switched off:";
			Assert::IsTrue(notice.compare(0, unknownPrefix.size(), unknownPrefix) != 0, L"LED restore fell through to the default");
			const std::string suffix = " (" + reason + ")";
			Assert::IsTrue(notice.size() > suffix.size(), L"notice longer than its reason");
			Assert::IsTrue(notice.compare(notice.size() - suffix.size(), suffix.size(), suffix) == 0, L"reason appended in brackets");

			// Negative control (see also UnknownIdUsesTheDefaultSentence): a near-miss id has no sentence.
			Assert::AreEqual(std::string(""), std::string(FallbackPlainText::Sentence("LED restored")), L"near-miss id is unmapped");
		}

		TEST_METHOD(UnknownIdUsesTheDefaultSentence)
		{
			// Mandatory negative control: an unregistered sentinel id must fall through to the generic template.
			Assert::AreEqual(std::string(""), std::string(FallbackPlainText::Sentence("__unknown_sentinel_id__")));
			Assert::AreEqual(std::string("A processing step was switched off: __unknown_sentinel_id__"),
				FallbackNoticeText("__unknown_sentinel_id__", "x"));
			Assert::AreEqual(std::string("A processing step was switched off: nope"), FallbackNoticeText("nope", "x"));
		}
	};

	TEST_CLASS(FallbackPlainTextCameraSkeletonAndMergeTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(CameraSkeletonAndHubIdsResolveToPlainSentencesWithReasons)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CameraSkeletonAndHubIdsResolveToPlainSentencesWithReasons)
		{
			const char* mappedIds[] = {
				"camera_fault", "camera_engine", "camera_fit", "camera_graph", "camera_gpu",
				"camera_guidance", "camera_scene", "camera_lag_bridge", "camera_settings",
				"camera_model", "camera_model_overlay", "camera_dump",
				"camera.no_model.late", "camera.no_model.ambiguous", "camera.no_model.timing",
				"camera.no_model.readback", "camera.no_model.slip", "camera.no_model.depth0",
				"camera.no_model.queue", "camera.no_model.future_subreason",
				"camera.photometric.not_running", "camera.photometric.gpu_failed", "camera.photometric.gpu_late",
				"camera.guidance.escalations_high", "camera.guidance.refused",
				"camera.guidance.narrow_idle", "camera.guidance.unguided",
				"camera.ahead.no_target", "camera.smoothed.causal",
				"skeleton_fault", "skeleton acquire grain_split", "hub"
			};
			const std::string unknownPrefix = "A processing step was switched off";
			for (const char* rawId : mappedIds)
			{
				const std::string id(rawId);
				const std::string sentence = FallbackPlainText::Sentence(id);
				Assert::IsFalse(sentence.empty(), L"runtime fallback id must map to a plain sentence");
				const std::string notice = FallbackNoticeText(id, "specific cause");
				Assert::IsTrue(notice.compare(0, unknownPrefix.size(), unknownPrefix) != 0);
				Assert::IsTrue(notice.find("(specific cause)") != std::string::npos, L"mapped notice must preserve technical reason");
				if (id.find('_') != std::string::npos || id.find('.') != std::string::npos)
					Assert::IsTrue(sentence.find(id) == std::string::npos, L"technical id must not leak verbatim into sentence");
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(MergeStatusLinesCombinesDuplicateAndPreEngagedReasons)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(MergeStatusLinesCombinesDuplicateAndPreEngagedReasons)
		{
			std::vector<FallbackStatus::Entry> entries = {
				{ "skeleton_lane", "waiting for resync seal" }
			};
			const std::vector<std::string> extra = {
				"skeleton_lane: queue depth below floor",
				"skeleton_lane (no source frames yet)",
				"skeleton_lane: queue depth below floor",   // duplicate reason deduplicated
				"skeleton_fault: 1 callback exception contained"
			};
			FallbackStatus::MergeStatusLines(entries, extra);
			Assert::AreEqual(size_t(2), entries.size(), L"shared skeleton_lane entries must merge under one id");
			const std::string heading = FallbackStatus::Format(entries);
			const std::vector<std::string> ids = FallbackStatus::Ids(heading);
			Assert::AreEqual(size_t(2), ids.size());
			Assert::AreEqual(std::string("skeleton_lane"), ids[0]);
			Assert::AreEqual(std::string("skeleton_fault"), ids[1]);

			const std::string mergedReason = FallbackPlainText::ExtractReasonFromHeading("skeleton_lane", heading);
			Assert::IsTrue(mergedReason.find("waiting for resync seal") != std::string::npos);
			Assert::IsTrue(mergedReason.find("queue depth below floor") != std::string::npos);
			Assert::IsTrue(mergedReason.find("no source frames yet") != std::string::npos);
		}
	};
}
