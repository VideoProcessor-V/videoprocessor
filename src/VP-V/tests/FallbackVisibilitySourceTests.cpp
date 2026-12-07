// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

// Built without the test project's precompiled header: keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// SW-FALLBACK (D:\codex\vp-handover\p3-audit\swc-fallback-spec.md): source-structure checks of the downgrade
// visibility package. CPU only: reads source text found from this file's path (as CrossfadeMixFallbackSourceTests does).
//   item 7 (S06 N9): every literal id passed to FallbackCatalog::Engaged / Released in src/VP-V (comments stripped, test
//          folders skipped) is listed by FallbackCatalog::AllIds() (product.* rows: by ProductEntries, as AllIds() documents);
//   item 4 (CB-A-8): no id in FallbackPlainText.h is split into concatenated literals (a checker-evasion shape);
//   items 1, 5, 6: the new visibility builders are reached from production code, not only from tests.
// Each scanner has a fixture negative control in this file, so a broken scanner cannot pass silently.

#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/FallbackPlainText.h>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace FallbackVisibilitySourceTest
{
	namespace
	{
		const size_t npos = std::string::npos;

		std::wstring Wide(const std::string& s) { return std::wstring(s.begin(), s.end()); }

		std::string ReadText(const std::filesystem::path& path)
		{
			std::ifstream in(path, std::ios::binary);
			return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
		}

		std::string RepositoryRoot()
		{
			std::string root = __FILE__;
			std::replace(root.begin(), root.end(), '/', '\\');
			root.resize(root.rfind("\\src\\VP-V\\tests\\"));
			return root;
		}

		bool IsIdentChar(char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_'; }

		// A ' inside a number (C++14 digit separator, 1'000 or 0xFF'FF): the token before it starts with a digit.
		bool IsDigitSeparator(const std::string& t, size_t i)
		{
			if (i == 0 || i + 1 >= t.size() || !IsIdentChar(t[i - 1]) || !std::isxdigit(static_cast<unsigned char>(t[i + 1])))
				return false;
			size_t start = i;
			while (start > 0 && (IsIdentChar(t[start - 1]) || t[start - 1] == '\''))
				--start;
			return std::isdigit(static_cast<unsigned char>(t[start])) != 0;
		}

		// One past the end of the quoted literal opening at `open` (a " or '), honouring backslash escapes.
		size_t QuotedEnd(const std::string& t, size_t open)
		{
			const char quote = t[open];
			size_t j = open + 1;
			while (j < t.size() && t[j] != quote && t[j] != '\n')
			{
				if (t[j] == '\\')
					++j;
				++j;
			}
			return (std::min)(j + 1, t.size());
		}

		// One past the end of the raw string literal whose R is at `r` (R"delim( ... )delim"), or npos when none starts there.
		size_t RawEnd(const std::string& t, size_t r)
		{
			if (t[r] != 'R' || r + 1 >= t.size() || t[r + 1] != '"')
				return npos;
			if (r > 0 && IsIdentChar(t[r - 1]) && std::string("8uUL").find(t[r - 1]) == npos)
				return npos;
			const size_t paren = t.find('(', r + 2);
			if (paren == npos)
				return npos;
			const std::string close = ")" + t.substr(r + 2, paren - r - 2) + "\"";
			const size_t end = t.find(close, paren + 1);
			return end == npos ? t.size() : end + close.size();
		}

		// The text with // and /* */ comments replaced by one space each; string, character and raw literals kept verbatim
		// (a // inside a literal is not a comment).
		std::string StripComments(const std::string& t)
		{
			std::string out;
			out.reserve(t.size());
			size_t i = 0;
			while (i < t.size())
			{
				const size_t raw = RawEnd(t, i);
				if (raw != npos)
				{
					out.append(t, i, raw - i);
					i = raw;
					continue;
				}
				const char c = t[i];
				if (c == '"' || (c == '\'' && !IsDigitSeparator(t, i)))
				{
					const size_t end = QuotedEnd(t, i);
					out.append(t, i, end - i);
					i = end;
					continue;
				}
				if (c == '/' && i + 1 < t.size() && t[i + 1] == '/')
				{
					const size_t newline = t.find('\n', i);
					i = newline == npos ? t.size() : newline;
					out += ' ';
					continue;
				}
				if (c == '/' && i + 1 < t.size() && t[i + 1] == '*')
				{
					const size_t close = t.find("*/", i + 2);
					i = close == npos ? t.size() : close + 2;
					out += ' ';
					continue;
				}
				out += c;
				++i;
			}
			return out;
		}

		size_t SkipSpace(const std::string& t, size_t i)
		{
			while (i < t.size() && std::isspace(static_cast<unsigned char>(t[i])))
				++i;
			return i;
		}

		// The ids given as a literal first argument to the FallbackCatalog free functions Engaged / Released in
		// comment-stripped code. Member calls (registry.Engaged("x"), p->Released("x")) are registry queries and are
		// skipped; adjacent literals concatenate ("a" "b" is the id "ab"); text inside literals is never code.
		std::vector<std::string> LiteralCatalogIds(const std::string& code)
		{
			std::vector<std::string> ids;
			size_t i = 0;
			while (i < code.size())
			{
				const char c = code[i];
				if (c == '"' || (c == '\'' && !IsDigitSeparator(code, i)))
				{
					i = QuotedEnd(code, i);
					continue;
				}
				if (!IsIdentChar(c))
				{
					++i;
					continue;
				}
				size_t j = i;
				while (j < code.size() && IsIdentChar(code[j]))
					++j;
				const std::string word = code.substr(i, j - i);
				if (word.back() == 'R' && j < code.size() && code[j] == '"')
				{
					const size_t raw = RawEnd(code, j - 1);
					if (raw != npos)
					{
						i = raw;
						continue;
					}
				}
				const bool member = i > 0 && (code[i - 1] == '.' || (i > 1 && code[i - 1] == '>' && code[i - 2] == '-'));
				i = j;
				if (member || (word != "Engaged" && word != "Released"))
					continue;
				size_t k = SkipSpace(code, j);
				if (k >= code.size() || code[k] != '(')
					continue;
				k = SkipSpace(code, k + 1);
				std::string id;
				bool literal = false;
				while (k < code.size() && code[k] == '"')
				{
					const size_t end = QuotedEnd(code, k);
					id += code.substr(k + 1, end - k - 2);
					literal = true;
					k = SkipSpace(code, end);
				}
				if (literal)
					ids.push_back(id);
			}
			return ids;
		}

		// Listed: in AllIds(), or a product.* row found by FindProductEntry (AllIds() excludes product.* by its own
		// contract in FallbackCatalog.h: "listed by ProductEntries").
		bool Listed(const std::string& id, const std::vector<std::string>& allIds)
		{
			if (std::find(allIds.begin(), allIds.end(), id) != allIds.end())
				return true;
			return id.compare(0, 8, "product.") == 0 && FallbackCatalog::FindProductEntry(id.c_str()) != nullptr;
		}

		std::vector<std::string> UnlistedIds(const std::string& source)
		{
			const std::vector<std::string> allIds = FallbackCatalog::AllIds();
			std::vector<std::string> unlisted;
			for (const std::string& id : LiteralCatalogIds(StripComments(source)))
				if (!Listed(id, allIds))
					unlisted.push_back(id);
			return unlisted;
		}

		// Table ids split into concatenated literals, in comment-stripped code: a literal that directly follows another
		// literal (only white space between them) where that run of literals opens a table row ("{" before it: the id
		// field of { id, sentence }). Each find is "<previous> <next>". A sentence (second field) may wrap across lines.
		std::vector<std::string> ConcatenatedLiterals(const std::string& code)
		{
			std::vector<std::string> found;
			size_t previousEnd = npos;
			std::string previous;
			bool runIsId = false;
			size_t i = 0;
			while (i < code.size())
			{
				const char c = code[i];
				if (c == '"')
				{
					const size_t end = QuotedEnd(code, i);
					const std::string text = code.substr(i, end - i);
					const bool continues = previousEnd != npos && SkipSpace(code, previousEnd) == i;
					if (!continues)
					{
						const size_t before = code.find_last_not_of(" \t\r\n", i == 0 ? npos : i - 1);
						runIsId = i > 0 && before != npos && code[before] == '{';
					}
					if (continues && runIsId)
						found.push_back(previous + " " + text);
					previous = text;
					previousEnd = end;
					i = end;
					continue;
				}
				if (c == '\'' && !IsDigitSeparator(code, i))
				{
					i = QuotedEnd(code, i);
					previousEnd = npos;
					continue;
				}
				if (!std::isspace(static_cast<unsigned char>(c)))
					previousEnd = npos;
				++i;
			}
			return found;
		}

		struct SourceFile
		{
			std::string relative;
			std::string code;   // comments stripped
		};

		// Every C++ source under src\VP-V except test folders (any folder named "tests"), comments stripped.
		std::vector<SourceFile> ProductionSources()
		{
			namespace fs = std::filesystem;
			const fs::path root = fs::path(RepositoryRoot()) / "src" / "VP-V";
			std::vector<SourceFile> files;
			for (auto it = fs::recursive_directory_iterator(root); it != fs::recursive_directory_iterator(); ++it)
			{
				if (it->is_directory())
				{
					if (it->path().filename() == "tests")
						it.disable_recursion_pending();
					continue;
				}
				const std::string ext = it->path().extension().string();
				if (ext != ".cpp" && ext != ".h" && ext != ".inl" && ext != ".hpp")
					continue;
				files.push_back({ fs::relative(it->path(), root).string(), StripComments(ReadText(it->path())) });
			}
			return files;
		}

		bool IsCatalogFile(const std::string& relative)
		{
			return relative == "core\\FallbackCatalog.cpp" || relative == "core\\FallbackCatalog.h";
		}

		// The production files (outside the catalog itself) whose code calls `call`.
		std::vector<std::string> CallersOutsideCatalog(const std::vector<SourceFile>& files, const char* call)
		{
			std::vector<std::string> callers;
			for (const SourceFile& f : files)
				if (!IsCatalogFile(f.relative) && f.code.find(call) != npos)
					callers.push_back(f.relative);
			return callers;
		}

		// True when the builder call at `call` is synced: wrapped in SyncFallback( in the same statement, or assigned to a
		// local that a later SyncFallback( takes.
		bool SyncedDecision(const std::string& code, size_t call)
		{
			if (call == npos)
				return false;
			const size_t boundary = code.find_last_of(";{}", call);
			const size_t start = boundary == npos ? 0 : boundary + 1;
			const std::string head = code.substr(start, call - start);
			if (head.find("SyncFallback(") != npos)
				return true;
			const size_t equals = head.rfind('=');
			if (equals == npos)
				return false;
			size_t nameEnd = equals;
			while (nameEnd > 0 && std::isspace(static_cast<unsigned char>(head[nameEnd - 1])))
				--nameEnd;
			size_t nameStart = nameEnd;
			while (nameStart > 0 && IsIdentChar(head[nameStart - 1]))
				--nameStart;
			const std::string name = head.substr(nameStart, nameEnd - nameStart);
			return !name.empty() && code.find("SyncFallback(" + name, call) != npos;
		}

		// The text from `signature` to the first `closing` after it ("" when the signature is absent).
		std::string FunctionBody(const std::string& code, const char* signature, const char* closing)
		{
			const size_t start = code.find(signature);
			if (start == npos)
				return std::string();
			const size_t end = code.find(closing, start);
			return code.substr(start, end == npos ? npos : end - start);
		}
	}

	TEST_CLASS(FallbackVisibilitySourceTests)
	{
	public:
		// Item 7 (S06 N9): AllIds() is a hand list, so an id engaged in a module can be missing from it (and from the
		// sentence check of FallbackPlainTextTests::EveryCatalogIdHasItsOwnSentence). RED on e25669215: the scan finds ids
		// engaged by literal and listed nowhere (e.g. "picture precision", "motion warm-up", "re-base warm-up",
		// "scratch_arena", "light_level_frame", "rate assumed": 27 ids at e25669215, 26 at e1b1def2d, which lists "bill settings replaced").
		TEST_METHOD(EveryLiteralEngagedOrReleasedIdIsListedByAllIds)
		{
			const std::vector<SourceFile> files = ProductionSources();
			const std::vector<std::string> allIds = FallbackCatalog::AllIds();
			std::vector<std::string> seen;
			std::string missing;
			for (const SourceFile& f : files)
				for (const std::string& id : LiteralCatalogIds(f.code))
				{
					seen.push_back(id);
					if (!Listed(id, allIds) && missing.find("\"" + id + "\"") == npos)
						missing += "\n  \"" + id + "\" (" + f.relative + ")";
				}
			// Fail closed: the scan must have read the tree and found the catalog's own literal ids.
			Assert::IsTrue(files.size() > 100u, L"src\\VP-V sources found from __FILE__");
			for (const char* known : { "dither", "BTB/WTW", "vp deband" })
				Assert::IsTrue(std::find(seen.begin(), seen.end(), std::string(known)) != seen.end(),
					(L"the scan sees the catalog's own literal id " + Wide(known)).c_str());
			Assert::IsTrue(missing.empty(), (L"ids engaged or released by literal but not in FallbackCatalog::AllIds():" +
				Wide(missing)).c_str());
		}

		// Item 7 negative control (fixtures; passes on e25669215): the scanner reports an unlisted id, and ignores ids in
		// comments, in other literals and in registry member queries.
		TEST_METHOD(TheIdScanReportsAnUnlistedIdAndIgnoresCommentsAndQueries)
		{
			const std::string unlisted =
				"void F(Registry& registry)\n"
				"{\n"
				"    SyncFallback(FallbackCatalog::Engaged(\"sw-fallback fixture unlisted id\", \"why\"));\n"
				"    SyncFallback(Released(\"dither\"));\n"
				"}\n";
			const std::vector<std::string> reported = UnlistedIds(unlisted);
			Assert::AreEqual(size_t(1), reported.size(), L"exactly the unlisted id is reported");
			Assert::AreEqual(std::string("sw-fallback fixture unlisted id"), reported[0]);

			const std::string ignored =
				"// FallbackCatalog::Engaged(\"line comment id\", \"x\");\n"
				"/* Released(\"block comment id\") */\n"
				"const bool on = registry.Engaged(\"member query id\");\n"
				"const bool off = holder->Released(\"pointer member id\");\n"
				"const char* text = \"Engaged(\\\"inside a literal\\\")\";\n"
				"const char* raw = R\"x(Released(\"inside a raw literal\"))x\";\n"
				"const int big = 1'000; const char quote = '\"';\n"
				"Decision d = NotEngaged(\"other function id\");\n";
			Assert::AreEqual(size_t(0), LiteralCatalogIds(StripComments(ignored)).size(), L"none of these is a catalog call");

			const std::vector<std::string> split = LiteralCatalogIds(StripComments(
				"int k = 1'000;\nauto d = FallbackCatalog::Released(\"LED cut\" \" judge\");\n"));
			Assert::AreEqual(size_t(1), split.size(), L"a call after a digit separator is still seen");
			Assert::AreEqual(std::string("LED cut judge"), split[0], L"adjacent literals form one id");
			Assert::AreEqual(size_t(0), UnlistedIds("x = Engaged(\"product.unit_version\", why);").size(),
				L"a product.* row listed by ProductEntries counts as listed");
			Assert::AreEqual(size_t(1), UnlistedIds("x = Engaged(\"product.sw_fallback_fixture\", why);").size(),
				L"a product.* id listed nowhere is reported");
		}

		// Item 4 (CB-A-8): FallbackPlainText.h split three ids into concatenated literals ("LED cut" " judge", "LED
		// look-ahead cut" " judge", "grain_" "level_temporal"), which hides them from literal-id checkers. RED on e25669215:
		// those three concatenations are found.
		TEST_METHOD(PlainTextIdsAreWholeLiterals)
		{
			const std::string text = ReadText(RepositoryRoot() + "\\src\\VP-V\\core\\FallbackPlainText.h");
			Assert::IsFalse(text.empty(), L"FallbackPlainText.h found from __FILE__");
			Assert::IsTrue(text.find("\"global shortcuts\"") != npos, L"the reader sees the table");
			const std::vector<std::string> found = ConcatenatedLiterals(StripComments(text));
			std::string list;
			for (const std::string& f : found)
				list += "\n  " + f;
			Assert::IsTrue(found.empty(), (L"concatenated literals in FallbackPlainText.h:" + Wide(list)).c_str());
			// The ids keep their sentences once written as whole literals.
			for (const char* id : { "LED cut judge", "LED look-ahead cut judge", "grain_level_temporal" })
				Assert::IsFalse(std::string(FallbackPlainText::Sentence(id)).empty(), (L"sentence for " + Wide(id)).c_str());
		}

		// Item 4 negative control (fixture; passes on e25669215): the detector finds a split id and nothing else.
		TEST_METHOD(TheConcatenationDetectorFindsASplitIdOnly)
		{
			const std::string fixture =
				"{ \"LED cut\" \" judge\", \"sentence\" },\n"
				"{ \"whole id\", \"a sentence\" },\n"
				"{ \"long id\",\n  \"a sentence on the next line\" },\n"
				"{ \"wrapped sentence id\", \"a long sentence, \"\n  \"wrapped onto the next line\" },\n"
				"// { \"commented\" \" split\", \"x\" },\n"
				"const char c = '\"'; const char* s = \"after a quote character\";\n";
			const std::vector<std::string> found = ConcatenatedLiterals(StripComments(fixture));
			Assert::AreEqual(size_t(1), found.size(), L"exactly the split id");
			Assert::AreEqual(std::string("\"LED cut\" \" judge\""), found[0]);
		}

		// Item 1 (CB-A-4): FallbackCatalog::DejudderPairUnpackFailures() is fed by the de-judder pair read sites
		// (VectorEngineEstimate.inl / GpuCaptureUnpack.cpp per the spec). RED on e25669215: no production caller.
		TEST_METHOD(DejudderPairUnpackFailuresIsFedByProductionCode)
		{
			const std::vector<SourceFile> files = ProductionSources();
			Assert::IsTrue(files.size() > 100u, L"src\\VP-V sources found from __FILE__");
			const std::vector<std::string> callers = CallersOutsideCatalog(files, "DejudderPairUnpackFailures(");
			Assert::IsFalse(callers.empty(), L"a de-judder read site feeds its pair results through DejudderPairUnpackFailures()");
			// Negative control on the same reader: an existing look-ahead factory is found at its production caller.
			Assert::IsFalse(CallersOutsideCatalog(files, "MotionAheadWorker(").empty(), L"the reader finds MotionAheadWorker()");
		}

		// Item 5 (CB-B-8): the entrance planner syncs FallbackCatalog::RebaseForcedToOne where it forces factor 1 under
		// smooth motion / deinterlacing. RED on e25669215: EntrancePlanner.inl only logs it.
		TEST_METHOD(RebaseForcedToOneIsSyncedByTheEntrancePlanner)
		{
			const std::string code = StripComments(ReadText(RepositoryRoot() + "\\src\\VP-V\\segments\\EntrancePlanner.inl"));
			Assert::IsFalse(code.empty(), L"EntrancePlanner.inl found from __FILE__");
			// Negative control on the same reader: the neighbouring re-base pause is synced through the catalog.
			Assert::IsTrue(code.find("SyncFallback(FallbackCatalog::RebasePaused(") != npos, L"the reader sees the planner");
			const size_t call = code.find("FallbackCatalog::RebaseForcedToOne(");
			Assert::IsTrue(call != npos, L"the planner builds the re-base factor decision");
			Assert::IsTrue(SyncedDecision(code, call), L"the decision is synced (visible), not only built");
			// Negative control of the sync reader: a decision built into a local that is never synced does not count.
			const std::string unsynced = "{ const FallbackCatalog::Decision forced = FallbackCatalog::RebaseForcedToOne(a, b, c); }";
			Assert::IsFalse(SyncedDecision(unsynced, unsynced.find("FallbackCatalog::RebaseForcedToOne(")));
			const std::string local = "{ const FallbackCatalog::Decision forced = FallbackCatalog::RebaseForcedToOne(a, b, c);"
				" SyncFallback(forced); }";
			Assert::IsTrue(SyncedDecision(local, local.find("FallbackCatalog::RebaseForcedToOne(")));
		}

		// Item 6 (CB-D-3): every rejected live reload of vpv.cfg in VpvGuiHost.cpp reaches Vpv::Gui::LiveReloadStatus
		// (NoteRejected), and an accepted load clears it (NoteAccepted). Each rejection block of ReloadAndApplyVpvConfig ends
		// in "return false;" and logs "live configuration reload rejected": the block must also call NoteRejected. RED on
		// e25669215: the three rejection blocks only log.
		TEST_METHOD(EveryLiveReloadRejectionReachesTheStatus)
		{
			const std::string code = StripComments(ReadText(RepositoryRoot() + "\\src\\VP-V\\gui\\VpvGuiHost.cpp"));
			Assert::IsFalse(code.empty(), L"VpvGuiHost.cpp found from __FILE__");
			const std::string rejHelper = FunctionBody(code, "static void NoteLiveReloadRejected(", "\n\t}");
			Assert::IsFalse(rejHelper.empty(), L"NoteLiveReloadRejected helper found");
			Assert::IsTrue(rejHelper.find("NoteRejected(") != npos, L"NoteLiveReloadRejected calls NoteRejected(");
			const std::string accHelper = FunctionBody(code, "static void NoteLiveReloadAccepted(", "\n\t}");
			Assert::IsFalse(accHelper.empty(), L"NoteLiveReloadAccepted helper found");
			Assert::IsTrue(accHelper.find("NoteAccepted(") != npos, L"NoteLiveReloadAccepted calls NoteAccepted(");
			const std::string body = FunctionBody(code, "static bool ReloadAndApplyVpvConfig(", "\n\t}");
			Assert::IsFalse(body.empty(), L"ReloadAndApplyVpvConfig found");
			const std::string rejectedLog = "live configuration reload rejected";
			const std::string blockEnd = "return false;";
			size_t from = 0;
			int rejectionBlocks = 0;
			for (size_t end = body.find(blockEnd); end != npos; end = body.find(blockEnd, from))
			{
				const std::string block = body.substr(from, end - from);
				if (block.find(rejectedLog) != npos)
				{
					++rejectionBlocks;
					Assert::IsTrue(block.find("NoteRejected(") != npos || block.find("NoteLiveReloadRejected(") != npos,
						(L"a rejection block without NoteRejected / NoteLiveReloadRejected:\n" + Wide(block)).c_str());
				}
				from = end + blockEnd.size();
			}
			// Derived from e25669215: three rejection sites (parse warning, sidecar validation, staging). Fail closed.
			Assert::IsTrue(rejectionBlocks >= 3, L"the three rejection blocks are found");
			Assert::IsTrue(body.substr(from).find("NoteAccepted(") != npos || body.substr(from).find("NoteLiveReloadAccepted(") != npos,
				L"the accepted path clears the status");
		}
	};
}
