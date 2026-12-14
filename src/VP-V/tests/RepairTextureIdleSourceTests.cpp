// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Built without the test project's precompiled header: keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// P6-IDLE (p3-audit\p6-idle-spec.md, red contract, source structure; not a line count): the FeatureTextureIdle.h comment
// claims only features that are wired to a Releaser, and it names the host's wired ones. At c9a7edae8 the comment claims
// "the debander" and "texture restore" (and AdaptiveDownscale and the re-base) while VpvHostState.h has only
// extendedRangeIdle, and the detail pulse is not named at all. CPU only: reads the source text (FindFirstFileA, not
// std::filesystem, so the file builds under any LanguageStandard).

#include "SettingsTestSupport.h"

#include <algorithm>
#include <cctype>
#include <regex>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace RepairTextureIdleSourceTestsNs
{
	std::wstring Wide(const std::string& s) { return std::wstring(s.begin(), s.end()); }

	// TD-33: Strip // line comments, /* ... */ block comments, quoted strings/chars, and C++ raw strings.
	std::string StripCommentsAndStrings(const std::string& text)
	{
		std::string out;
		out.reserve(text.size());
		size_t i = 0;
		const size_t n = text.size();
		while (i < n)
		{
			// Line comment
			if (i + 1 < n && text[i] == '/' && text[i + 1] == '/')
			{
				i += 2;
				while (i < n && text[i] != '\n') ++i;
				continue;
			}
			// Block comment
			if (i + 1 < n && text[i] == '/' && text[i + 1] == '*')
			{
				i += 2;
				while (i + 1 < n && !(text[i] == '*' && text[i + 1] == '/'))
				{
					if (text[i] == '\n') out += '\n';
					++i;
				}
				if (i + 1 < n) i += 2;
				out += ' ';
				continue;
			}
			// Raw string literal: R"delim(...)delim"
			if (i + 1 < n && text[i] == 'R' && text[i + 1] == '"')
			{
				const size_t paren = text.find('(', i + 2);
				if (paren != std::string::npos && paren - (i + 2) <= 16)
				{
					const std::string delim = text.substr(i + 2, paren - (i + 2));
					const std::string endTok = ")" + delim + "\"";
					const size_t close = text.find(endTok, paren + 1);
					if (close != std::string::npos)
					{
						out += "\"\"";
						i = close + endTok.size();
						continue;
					}
				}
			}
			// Quoted string or character literal
			if (text[i] == '"' || text[i] == '\'')
			{
				const char q = text[i++];
				out += q;
				while (i < n && text[i] != q)
				{
					if (text[i] == '\\' && i + 1 < n) i += 2;
					else ++i;
				}
				if (i < n) ++i;
				out += q;
				continue;
			}
			out += text[i++];
		}
		return out;
	}

	// The header's comment before `namespace FeatureTextureIdle`, as one line of prose.
	std::string HeaderProse(const std::string& header)
	{
		const size_t ns = header.find("namespace FeatureTextureIdle");
		const std::string head = header.substr(0, ns == std::string::npos ? header.size() : ns);
		std::string prose;
		size_t at = 0;
		while (at < head.size())
		{
			const size_t eol = head.find('\n', at);
			const size_t end = eol == std::string::npos ? head.size() : eol;
			const std::string line = head.substr(at, end - at);
			const size_t first = line.find_first_not_of(" \t");
			if (first != std::string::npos && line.compare(first, 2, "//") == 0)
				prose += line.substr(first + 2) + " ";
			at = end + 1;
		}
		return prose;
	}

	// Members declared as FeatureTextureIdle::Releaser (one or a comma list: `FeatureTextureIdle::Releaser a, b{};`).
	// A constructor call `FeatureTextureIdle::Releaser(s)` is not a declaration.
	std::vector<std::string> ReleaserMembers(const std::string& source)
	{
		std::vector<std::string> names;
		const std::string code = StripCommentsAndStrings(source);
		const std::regex decl(R"(FeatureTextureIdle::Releaser\s+([A-Za-z_][^;(]*);)");
		for (std::sregex_iterator it(code.begin(), code.end(), decl), end; it != end; ++it)
		{
			const std::string list = (*it)[1].str();
			size_t at = 0;
			while (at <= list.size())
			{
				const size_t comma = list.find(',', at);
				std::string item = list.substr(at, comma == std::string::npos ? std::string::npos : comma - at);
				const size_t init = item.find_first_of("{=");
				if (init != std::string::npos)
					item.resize(init);
				const size_t b = item.find_first_not_of(" \t\r\n"), e = item.find_last_not_of(" \t\r\n");
				if (b != std::string::npos)
					names.push_back(item.substr(b, e - b + 1));
				if (comma == std::string::npos)
					break;
				at = comma + 1;
			}
		}
		return names;
	}

	bool Contains(const std::vector<std::string>& v, const std::string& s) { return std::find(v.begin(), v.end(), s) != v.end(); }

	// The features the comment can name, how it names them (lower case, '-' and '_' read as spaces, matched at a word
	// start) and where a wired one has its Releaser: a VpvHostState member, or a Releaser member in the module's header.
	struct Feature
	{
		const char* name;
		std::vector<const char*> phrases;
		const char* hostMember;   // nullptr: wired when every moduleHeader declares a Releaser member AND invokes .Note(
		std::vector<const char*> moduleHeaders;
	};

	const std::vector<Feature>& Features()
	{
		static const std::vector<Feature> features = {
			{ "ExtendedRange", { "extendedrange", "extended range" }, "extendedRangeIdle", {} },
			{ "debander", { "debander", "deband" }, "debanderIdle", {} },
			{ "detail pulse", { "detailpulse", "detail pulse" }, "detailPulseIdle", {} },
			{ "texture restore", { "texturerestore", "texture restore" }, "textureRestoreIdle", {} },
			{ "CrossfadeMix", { "crossfademix", "crossfade" }, nullptr, { "src\\VP-V\\modules\\repair\\texture_restore\\CrossfadeMix.h" } },
			{ "AdaptiveDownscale", { "adaptivedownscale", "adaptive downscale" }, nullptr, { "src\\VP-V\\modules\\scaling\\output\\AdaptiveDownscale.h" } },
			{ "re-base", { "re base", "rebase" }, nullptr, { "src\\VP-V\\modules\\scaling\\rebase\\SourceRebase.h" } },
			{ "temporal detail", { "tdv2", "temporal detail" }, nullptr, {
				"src\\VP-V\\modules\\repair\\temporal_detail\\v2\\TdV2Gpu.h",
				"src\\VP-V\\modules\\repair\\temporal_detail\\v2\\TdV2ChromaGpu.h",
				"src\\VP-V\\modules\\repair\\temporal_detail\\v2\\TdV2GpuLateCarry.h" } },
		};
		return features;
	}

	std::string Normalised(const std::string& text)
	{
		std::string n;
		for (char c : text)
		{
			char l = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
			if (l == '-' || l == '_' || l == '\t' || l == '\r' || l == '\n')
				l = ' ';
			if (l == ' ' && !n.empty() && n.back() == ' ')
				continue;   // comment lines are joined with spaces: "texture" / "restore" across a line break is one phrase
			n += l;
		}
		return n;
	}

	bool NamesAtWordStart(const std::string& normalised, const char* phrase)
	{
		const std::string p(phrase);
		for (size_t at = normalised.find(p); at != std::string::npos; at = normalised.find(p, at + 1))
			if (at == 0 || !std::isalnum(static_cast<unsigned char>(normalised[at - 1])))
				return true;
		return false;
	}

	// A sentence that says a feature is NOT covered is no claim ("the re-base is not covered", "no Releaser yet").
	bool Negated(const std::string& sentence)
	{
		for (const char* word : { " not ", "n't ", " no releaser", " unwired", " excluded" })
			if ((" " + sentence + " ").find(word) != std::string::npos)
				return true;
		return false;
	}

	// The features the prose claims (named in a sentence that does not negate it).
	std::vector<std::string> Claimed(const std::string& prose)
	{
		std::vector<std::string> claimed;
		const std::string text = Normalised(prose);
		size_t at = 0;
		while (at < text.size())
		{
			size_t end = text.find_first_of(".;", at);
			// "e.g." and decimals do not end a sentence: only a stop followed by a space or the end does.
			while (end != std::string::npos && end + 1 < text.size() && text[end + 1] != ' ')
				end = text.find_first_of(".;", end + 1);
			const std::string sentence = text.substr(at, end == std::string::npos ? std::string::npos : end - at);
			// TD-33: Scope Negated() to sub-clauses (; , ( )) so contrasting clauses like
			// "CrossfadeMix is wired through its own releaser, not a VpvHostState member" do not falsely negate CrossfadeMix.
			size_t clauseAt = 0;
			while (clauseAt <= sentence.size())
			{
				const size_t clauseEnd = sentence.find_first_of(";,()", clauseAt);
				const std::string clause = sentence.substr(clauseAt, clauseEnd == std::string::npos ? std::string::npos : clauseEnd - clauseAt);
				if (!Negated(clause))
					for (const Feature& f : Features())
						for (const char* phrase : f.phrases)
							if (NamesAtWordStart(clause, phrase) && !Contains(claimed, f.name))
								claimed.push_back(f.name);
				if (clauseEnd == std::string::npos)
					break;
				clauseAt = clauseEnd + 1;
			}
			if (end == std::string::npos)
				break;
			at = end + 1;
		}
		return claimed;
	}

	// Production sources under src\VP-V (tests excluded) that use `name` as an identifier, comments stripped.
	void CountUses(const std::string& dir, const std::regex& word, size_t& uses)
	{
		WIN32_FIND_DATAA fd{};
		HANDLE h = FindFirstFileA((dir + "\\*").c_str(), &fd);
		if (h == INVALID_HANDLE_VALUE)
			return;
		do
		{
			const std::string name = fd.cFileName;
			if (name == "." || name == "..")
				continue;
			const std::string path = dir + "\\" + name;
			if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
			{
				if (name != "tests" && name != "x64" && name != "build")
					CountUses(path, word, uses);
				continue;
			}
			const size_t dot = name.rfind('.');
			const std::string ext = dot == std::string::npos ? "" : name.substr(dot);
			const bool testFile = name.size() > 9 && name.compare(name.size() - 9, 9, "Tests.cpp") == 0;
			if ((ext != ".h" && ext != ".inl" && ext != ".cpp") || testFile)
				continue;
			const std::string code = StripCommentsAndStrings(SettingsTestSupport::ReadFile(path));
			uses += static_cast<size_t>(std::distance(std::sregex_iterator(code.begin(), code.end(), word), std::sregex_iterator()));
		} while (FindNextFileA(h, &fd));
		FindClose(h);
	}

	size_t ProductionUses(const std::string& identifier)
	{
		const std::regex word("\\b" + identifier + "\\b");
		size_t uses = 0;
		CountUses(SettingsTestSupport::RepoRoot() + "src\\VP-V", word, uses);
		return uses;
	}

	// The features wired in the tree: a host member declared in VpvHostState.h AND used beyond its declaration in
	// production code, or a Releaser member in the module's own header.
	std::vector<std::string> WiredInTree()
	{
		const std::string root = SettingsTestSupport::RepoRoot();
		const std::vector<std::string> hostMembers = ReleaserMembers(SettingsTestSupport::ReadFile(root + "src\\VP-V\\host\\VpvHostState.h"));
		std::vector<std::string> wired;
		for (const Feature& f : Features())
		{
			if (f.hostMember)
			{
				if (Contains(hostMembers, f.hostMember) && ProductionUses(f.hostMember) >= 2)
					wired.push_back(f.name);
			}
			else if (!f.moduleHeaders.empty())
			{
				bool allWired = true;
				for (const char* hdr : f.moduleHeaders)
				{
					const std::string hdrText = SettingsTestSupport::ReadFile(root + hdr);
					const std::vector<std::string> hdrMembers = ReleaserMembers(hdrText);
					if (hdrMembers.empty())
					{
						allWired = false;
						break;
					}
					std::string combinedCode = StripCommentsAndStrings(hdrText);
					std::string siblingCpp = root + hdr;
					if (siblingCpp.size() > 2 && siblingCpp.compare(siblingCpp.size() - 2, 2, ".h") == 0)
					{
						siblingCpp.replace(siblingCpp.size() - 2, 2, ".cpp");
						const std::string cppText = SettingsTestSupport::ReadFile(siblingCpp);
						if (!cppText.empty())
							combinedCode += "\n" + StripCommentsAndStrings(cppText);
					}
					bool hasNoteCall = false;
					for (const std::string& m : hdrMembers)
					{
						const std::regex noteRx("\\b" + m + "\\s*\\.\\s*Note\\s*\\(");
						if (std::regex_search(combinedCode, noteRx))
						{
							hasNoteCall = true;
							break;
						}
					}
					if (!hasNoteCall)
					{
						allWired = false;
						break;
					}
				}
				if (allWired)
					wired.push_back(f.name);
			}
		}
		return wired;
	}

	std::vector<std::string> Unwired(const std::vector<std::string>& claimed, const std::vector<std::string>& wired)
	{
		std::vector<std::string> out;
		for (const std::string& c : claimed)
			if (!Contains(wired, c))
				out.push_back(c);
		return out;
	}

	std::string Join(const std::vector<std::string>& v)
	{
		std::string s;
		for (const std::string& x : v)
			s += (s.empty() ? "" : ", ") + x;
		return s.empty() ? "(none)" : s;
	}

	// The c9a7edae8 claim sentence (negative-control fixture: the old text the checker must reject).
	const char* const kC9a7Prose =
		" Efficiency audit 2026-10-24 #8b: a VP feature's GPU textures (ExtendedRange's two source-size"
		" rgba32f textures, AdaptiveDownscale, CrossfadeMix scratch, the re-base, the debander, texture"
		" restore) used to stay allocated until device teardown after the feature went idle or was"
		" switched off (e.g. ExtendedRange ~266 MB at 4K after SDR -> HDR).";

	TEST_CLASS(RepairTextureIdleSourceTests)
	{
	public:
		TEST_METHOD(VpvHostStateHasOneWiredReleaserPerRepairFeature)
		{
			// Parser controls: a comma list with initialisers is three members; a constructor call is none.
			const std::vector<std::string> parsed = ReleaserMembers("FeatureTextureIdle::Releaser a, b{}, c = {};\n");
			Assert::AreEqual(size_t(3), parsed.size(), L"control: comma list parsed");
			Assert::IsTrue(ReleaserMembers("x = FeatureTextureIdle::Releaser(s);\n").empty(), L"control: a constructor call is no member");
			Assert::IsTrue(ReleaserMembers("// FeatureTextureIdle::Releaser commented;\n").empty(), L"control: a comment is no member");

			const std::string root = SettingsTestSupport::RepoRoot();
			const std::string host = SettingsTestSupport::ReadFile(root + "src\\VP-V\\host\\VpvHostState.h");
			Assert::IsFalse(host.empty(), L"VpvHostState.h read");
			const std::vector<std::string> members = ReleaserMembers(host);
			Logger::WriteMessage(("VpvHostState Releaser members: " + Join(members) + "\n").c_str());
			// Control: the member wired before this package is found and used (CoreSegments.inl).
			Assert::IsTrue(Contains(members, "extendedRangeIdle"), L"control: extendedRangeIdle found");
			Assert::IsTrue(ProductionUses("extendedRangeIdle") >= 2, L"control: extendedRangeIdle used beyond its declaration");
			Assert::AreEqual(size_t(0), ProductionUses("p6IdleNoSuchReleaserMember"), L"control: an absent name has no uses");
			for (const char* member : { "debanderIdle", "detailPulseIdle", "textureRestoreIdle" })
			{
				const std::wstring m = Wide(member);
				Assert::IsTrue(Contains(members, member), (m + L": a FeatureTextureIdle::Releaser member of VpvHostState").c_str());
				Assert::IsTrue(ProductionUses(member) >= 2, (m + L": fed every frame (used beyond its declaration)").c_str());
			}
		}

		TEST_METHOD(FeatureTextureIdleCommentNamesOnlyWiredFeatures)
		{
			// Negative control: the c9a7 claim with c9a7's wiring (ExtendedRange host member; CrossfadeMix and TdV2 own
			// theirs) claims four unwired features.
			const std::vector<std::string> oldWired = { "ExtendedRange", "CrossfadeMix", "temporal detail" };
			const std::vector<std::string> oldUnwired = Unwired(Claimed(kC9a7Prose), oldWired);
			Logger::WriteMessage(("c9a7 comment, unwired claims: " + Join(oldUnwired) + "\n").c_str());
			for (const char* f : { "AdaptiveDownscale", "re-base", "debander", "texture restore" })
				Assert::IsTrue(Contains(oldUnwired, f), (L"control: the c9a7 comment's unwired claim is caught: " + Wide(f)).c_str());
			// Control: a sentence saying a feature is not covered is no claim.
			Assert::IsTrue(Claimed(" The re-base and AdaptiveDownscale are not covered yet.").empty(), L"control: a negated mention is no claim");

			const std::string root = SettingsTestSupport::RepoRoot();
			const std::string header = SettingsTestSupport::ReadFile(root + "src\\VP-V\\core\\vprenderer\\FeatureTextureIdle.h");
			Assert::IsFalse(header.empty(), L"FeatureTextureIdle.h read");
			const std::string prose = HeaderProse(header);
			const std::vector<std::string> claimed = Claimed(prose);
			const std::vector<std::string> wired = WiredInTree();
			const std::vector<std::string> unwired = Unwired(claimed, wired);
			Logger::WriteMessage(("claimed: " + Join(claimed) + "\nwired: " + Join(wired) + "\nunwired claims: " + Join(unwired) + "\n").c_str());
			Assert::IsTrue(unwired.empty(), Wide("the comment claims unwired features: " + Join(unwired)).c_str());
			// TD-33 negative controls: block comments & strings do not count as code; contrasting sub-clause preserves claim.
			Assert::IsTrue(ReleaserMembers("/* FeatureTextureIdle::Releaser blockCommented_; */\n").empty(),
				L"TD-33 negative control: block-commented Releaser declaration must be ignored");
			Assert::IsTrue(StripCommentsAndStrings("/* idleReleaser_.Note(a, b, c, d); */ const char* s = \"idleReleaser_.Note(\";").find("Note(") == std::string::npos,
				L"TD-33 negative control: block-commented or string-literal .Note( must be stripped");
			Assert::IsTrue(Contains(Claimed("CrossfadeMix is wired through its own releaser, not a VpvHostState member."), "CrossfadeMix"),
				L"TD-33 control: contrasting sub-clause must not negate CrossfadeMix");

			// TD-33: Full set equality claimed == wired (no wired feature omitted from FeatureTextureIdle.h comment).
			const std::vector<std::string> omitted = Unwired(wired, claimed);
			Assert::IsTrue(omitted.empty(), Wide("TD-33: FeatureTextureIdle.h comment omits wired features: " + Join(omitted)).c_str());
			for (const char* f : { "ExtendedRange", "debander", "detail pulse", "texture restore", "CrossfadeMix", "temporal detail" })
				Assert::IsTrue(Contains(claimed, f), (L"the comment names the wired feature: " + Wide(f)).c_str());
		}
	};
}
