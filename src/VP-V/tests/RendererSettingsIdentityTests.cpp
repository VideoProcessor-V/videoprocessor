// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// M2 P3-0 identity kit, settings layer (doc 52 section 1.4). The renderer's own loader evaluates every
// case of the frozen corpus tests/vpv/settings-identity-corpus.txt (tools/gen_settings_identity_corpus.py:
// every renderer key at probe, boundary and invalid values, every sample configuration, every key at
// once); the settings dump (every field of RendererSettings, Bill fields first, name=value) of each case is
// compared with the checked-in golden as a DIFF against the first (empty) case, and the two effective
// fingerprints (live and restart-relevant) are compared as an equivalence PARTITION: for all i, j
// fp(i) == fp(j) is unchanged (the string order may change). Moving the VP-V settings out of the host
// file must leave this golden byte-identical.
//
// A mismatch is either a bug or an intended settings change; review every line, then regenerate with
// VP_TEST_REGOLDEN=1 and commit the golden with the change that caused it.

#include "SettingsTestSupport.h"

#include <cstdlib>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace RendererSettingsIdentityTest
{
	using namespace SettingsTestSupport;

	namespace
	{
		std::string GoldenPath() { return RepoRoot() + "src\\VP-V\\tests\\golden\\settings-identity.golden.txt"; }

		std::string Normalise(std::string text)
		{
			text.erase(std::remove(text.begin(), text.end(), '\r'), text.end());
			return text;
		}

		struct Case { std::string name, text; };

		std::vector<Case> LoadCorpus()
		{
			std::vector<Case> cases;
			const std::string corpus = Normalise(ReadFile(RepoRoot() + "tests\\vpv\\settings-identity-corpus.txt"));
			for (const std::string& line : Split(corpus, '\n'))
			{
				if (line.rfind("### ", 0) == 0) { cases.push_back({ line.substr(4), std::string() }); continue; }
				if (cases.empty() || (line.rfind("# ", 0) == 0 && cases.empty())) continue;
				cases.back().text += line + "\n";
			}
			return cases;
		}

		class DumpRenderer
		{
		public:
			DumpRenderer()
			{
				const std::string dll = ResolveBesideOrParent(Here(), "vprenderer\\VideoProcessorVPRenderer.dll");
				module_ = LoadLibraryExA(dll.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
				if (!module_) return;
				dump_ = reinterpret_cast<Export>(GetProcAddress(module_, "VideoProcessorLibplaceboSettingsDumpForTest"));
				static std::atomic<unsigned long long> sFolderSeq{ 0 };
				char temp[MAX_PATH] = {};
				GetTempPathA(MAX_PATH, temp);
				folder_ = std::string(temp) + "vp-identity-tests-" +
					std::to_string(GetCurrentProcessId()) + "-" + std::to_string(++sFolderSeq) + "\\";
				CreateDirectoryA(folder_.c_str(), nullptr);
			}
			~DumpRenderer()
			{
				for (const std::string& file : written_) DeleteFileA(file.c_str());
				for (auto it = dirs_.rbegin(); it != dirs_.rend(); ++it) RemoveDirectoryA(it->c_str());
				if (!folder_.empty()) RemoveDirectoryA(folder_.c_str());
				if (module_)
				{
					FreeLibrary(module_);
					module_ = nullptr;
				}
			}
			DumpRenderer(const DumpRenderer&) = delete;
			DumpRenderer& operator=(const DumpRenderer&) = delete;
			bool Ready() const { return module_ && dump_; }

			// "" when the configuration did not load.
			// Stage C: writes each corpus case split into pure-Bill VideoProcessor.cfg + sibling vpv.cfg
			// inside a per-case subfolder so sibling vpv.cfg never leaks across cases.
			std::string Evaluate(const std::string& text)
			{
				const std::string caseDir = folder_ + "c" + std::to_string(counter_++);
				CreateDirectoryA(caseDir.c_str(), nullptr);
				dirs_.push_back(caseDir);
				const std::string path = caseDir + "\\VideoProcessor.cfg";
				const std::string vpvPath = WriteSplitConfigFiles(path, text);
				written_.push_back(path);
				if (!vpvPath.empty()) written_.push_back(vpvPath);
				std::vector<char> buffer(1 << 20);
				const int n = dump_(path.c_str(), buffer.data(), static_cast<int>(buffer.size()));
				if (n <= 0) return std::string();
				std::string result = Normalise(buffer.data());
				// The per-case temp folder is not part of the identity: written as %TMP%\ (deterministic dump).
				const std::string casePrefix = caseDir + "\\";
				for (size_t at; (at = result.find(casePrefix)) != std::string::npos;) result.replace(at, casePrefix.size(), "%TMP%\\");
				for (size_t at; (at = result.find(folder_)) != std::string::npos;) result.replace(at, folder_.size(), "%TMP%\\");
				return result;
			}

		private:
			using Export = int(__cdecl*)(const char*, char*, int);
			HMODULE module_ = nullptr;
			Export dump_ = nullptr;
			std::string folder_;
			std::vector<std::string> written_;
			std::vector<std::string> dirs_;
			int counter_ = 0;
		};

		struct Parsed
		{
			std::vector<std::string> lines;   // dump lines without the machine-dependent configuration identity / path
			std::string live, restart;       // fingerprints without their first two fields
		};

		std::string DropLeadingFields(const std::string& fingerprint)
		{
			const std::vector<std::string> fields = Split(fingerprint, '|');
			std::string out;
			for (size_t i = 2; i < fields.size(); ++i) out += (i > 2 ? "|" : "") + fields[i];
			return out;
		}

		Parsed Parse(const std::string& dump)
		{
			Parsed p;
			const size_t live = dump.find("@@fingerprint-live\n");
			const size_t restart = dump.find("@@fingerprint-restart\n");
			Assert::IsTrue(live != std::string::npos && restart != std::string::npos, L"dump sections");
			const std::string head = dump.substr(0, live);
			for (const std::string& line : Split(head, '\n'))
			{
				if (line.empty() || line.rfind("configurationIdentity=", 0) == 0 || line.rfind("configurationPath=", 0) == 0) continue;
				p.lines.push_back(line);
			}
			auto section = [&](size_t from, size_t after, size_t to) {
				std::string s = dump.substr(after, to - after);
				while (!s.empty() && s.back() == '\n') s.pop_back();
				(void)from;
				return DropLeadingFields(s);
			};
			p.live = section(live, live + 19, restart);
			p.restart = section(restart, restart + 22, dump.size());
			return p;
		}

		std::string KeyOfDumpLine(const std::string& line)
		{
			const size_t eq = line.find('=');
			return eq == std::string::npos ? line : line.substr(0, eq);
		}

		// CC-13: Symmetric diff helper. Emits "- <baseline line>" whenever a baseline key is completely
		// dropped from a non-baseline case (0 lines changed on healthy goldens where every key is present
		// with either its baseline or updated value), and "+ <line>" for every added/changed line.
		std::vector<std::string> BuildCaseDiffLines(
			const std::vector<std::string>& baselineOrder,
			const std::set<std::string>& baselineSet,
			const std::vector<std::string>& currentLines)
		{
			std::set<std::string> currentKeys;
			for (const std::string& line : currentLines)
				currentKeys.insert(KeyOfDumpLine(line));
			std::vector<std::string> diff;
			for (const std::string& baseLine : baselineOrder)
			{
				if (!currentKeys.count(KeyOfDumpLine(baseLine)))
					diff.push_back("- " + baseLine);
			}
			for (const std::string& line : currentLines)
			{
				if (!baselineSet.count(line))
					diff.push_back("+ " + line);
			}
			return diff;
		}

		std::string BuildGolden(DumpRenderer& renderer)
		{
			const std::vector<Case> cases = LoadCorpus();
			Assert::IsTrue(cases.size() > 100, L"the settings identity corpus");
			std::ostringstream out;
			out << "# settings identity golden (RendererSettingsIdentityTests); regenerate with VP_TEST_REGOLDEN=1 after review\n";
			std::vector<std::string> baselineOrder;
			std::set<std::string> baseline;
			std::map<std::string, int> liveGroups, restartGroups;
			bool first = true;
			for (const Case& c : cases)
			{
				const std::string dump = renderer.Evaluate(c.text);
				out << "### " << c.name << "\n";
				if (dump.empty()) { out << "(not loaded)\n"; continue; }
				const Parsed p = Parse(dump);
				const int liveGroup = liveGroups.emplace(p.live, static_cast<int>(liveGroups.size())).first->second;
				const int restartGroup = restartGroups.emplace(p.restart, static_cast<int>(restartGroups.size())).first->second;
				out << "fp live=g" << liveGroup << " restart=g" << restartGroup << "\n";
				if (first)
				{
					baselineOrder = p.lines;
					baseline.insert(p.lines.begin(), p.lines.end());
					for (const std::string& line : p.lines) out << line << "\n";
					first = false;
					continue;
				}
				for (const std::string& diffLine : BuildCaseDiffLines(baselineOrder, baseline, p.lines))
					out << diffLine << "\n";
			}
			return out.str();
		}
	}

	TEST_CLASS(RendererSettingsIdentityTests)
	{
	public:
		// CC-13: unit test + negative control proving symmetric "- <line>" key-deletion detection.
		TEST_METHOD(CaseDiffDetectsDroppedBaselineKeyWithoutBreakingValueChanges)
		{
			const std::vector<std::string> baselineOrder = { "alpha=off", "beta=1", "gamma=auto" };
			const std::set<std::string> baselineSet(baselineOrder.begin(), baselineOrder.end());

			// Positive control: value change emits "+ alpha=on" only (preserves existing golden format).
			const std::vector<std::string> valueChanged = { "alpha=on", "beta=1", "gamma=auto" };
			const std::vector<std::string> changedDiff = BuildCaseDiffLines(baselineOrder, baselineSet, valueChanged);
			Assert::AreEqual<size_t>(1, changedDiff.size());
			Assert::AreEqual(std::string("+ alpha=on"), changedDiff[0]);

			// Negative control: silently dropping "beta=1" from a non-baseline case MUST emit "- beta=1".
			const std::vector<std::string> keyDropped = { "alpha=off", "gamma=auto" };
			const std::vector<std::string> droppedDiff = BuildCaseDiffLines(baselineOrder, baselineSet, keyDropped);
			Assert::AreEqual<size_t>(1, droppedDiff.size(), L"dropped baseline key must produce an explicit deletion line");
			Assert::AreEqual(std::string("- beta=1"), droppedDiff[0]);
		}

		// W6 fix A3 R1: the edge-blank terms moved from the host's viewport terms into the VP-V fingerprint seam
		// (VpvRendererSettings::Fingerprint, includeLive). Derived bar: the host had them only under
		// includeViewportSettings, so an edge-blank change must split the LIVE fingerprint and leave the RESTART one.
		TEST_METHOD(EdgeBlankingIsALiveFingerprintTermOnly)
		{
			DumpRenderer renderer;
			Assert::IsTrue(renderer.Ready(), L"the renderer DLL and its settings dump export");
			for (const char* key : { "blank_left", "blank_top", "blank_right", "blank_bottom" })
			{
				const std::string plain = renderer.Evaluate(std::string("[vprenderer]\n") + key + ": 0\n");
				const std::string blanked = renderer.Evaluate(std::string("[vprenderer]\n") + key + ": 48\n");
				Assert::IsFalse(plain.empty() || blanked.empty(), L"both configurations load");
				const Parsed a = Parse(plain), b = Parse(blanked);
				const std::wstring wkey(key, key + std::strlen(key));
				Assert::IsTrue(a.live != b.live, (wkey + L" changes the live fingerprint").c_str());
				Assert::IsTrue(a.restart == b.restart, (wkey + L" does not change the restart fingerprint").c_str());
			}
		}
		TEST_METHOD(SettingsDumpAndFingerprintPartitionMatchTheGolden)
		{
			DumpRenderer renderer;
			Assert::IsTrue(renderer.Ready(), L"the renderer DLL and its settings dump export");
			const std::string actual = BuildGolden(renderer);
			Assert::IsTrue(actual.size() > 10000, L"the golden text was produced");

			char* regolden = nullptr;
			size_t regoldenLength = 0;
			const bool regenerate = _dupenv_s(&regolden, &regoldenLength, "VP_TEST_REGOLDEN") == 0 && regolden && std::string(regolden) == "1";
			std::free(regolden);
			if (regenerate)
			{
				std::ofstream file(GoldenPath(), std::ios::binary | std::ios::trunc);
				file << actual;
				Logger::WriteMessage(("REGOLDEN wrote " + GoldenPath() + "\n").c_str());
				return;
			}

			const std::string expected = Normalise(ReadFile(GoldenPath()));
			Assert::IsTrue(!expected.empty(), L"src\\VP-V\\tests\\golden\\settings-identity.golden.txt exists (generate with VP_TEST_REGOLDEN=1)");
			if (expected == actual) return;
			const std::vector<std::string> a = Split(actual, '\n'), e = Split(expected, '\n');
			std::ostringstream diff;
			int shown = 0, total = 0;
			std::string caseName;
			for (size_t i = 0; i < std::max(a.size(), e.size()); ++i)
			{
				const std::string got = i < a.size() ? a[i] : std::string("(end)");
				const std::string want = i < e.size() ? e[i] : std::string("(end)");
				if (want.rfind("### ", 0) == 0) caseName = want;
				if (got == want) continue;
				++total;
				if (shown++ < 25) diff << "\n  " << caseName << " line " << (i + 1) << ": golden '" << want << "' now '" << got << "'";
			}
			const std::string message = "settings identity differs from the golden in " + std::to_string(total) + " line(s):" + diff.str();
			Logger::WriteMessage((message + "\n").c_str());
			Assert::Fail(std::wstring(message.begin(), message.end()).c_str());
		}
	};
}
