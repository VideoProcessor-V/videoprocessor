// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

// Built without the test project's precompiled header: keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include "CppUnitTest.h"

// P6-RATE (CB-A-3; same class MOB-7, SR-7, IN-A-07, TR-12): an assumed (unmeasured) rate must be
// visible, not log-only (ADR-0001 no silent fallbacks). Contract (p3-audit\p6-rate-spec.md):
// - GeneralRate::NoteFallback (core/lib/GeneralRateLog.h), the single point every unmeasured-rate
//   fallback goes through, keeps a process-wide registry of the sites currently assuming a rate:
//   GeneralRate::AssumedRatesSnapshot() returns { site, hz } per site. Entering the fallback adds
//   the site, measuring again removes it; repeated unmeasured calls change nothing.
// - FallbackCatalog::RateAssumed(snapshot) engages id "rate assumed" iff the snapshot is non-empty,
//   reason "assuming <hz %.3f> Hz for <site>" joined with "; " in sorted site order.
// - FallbackNotice's log behaviour (Use/Uses) is unchanged.
// - Exactly one renderer call site of RateAssumed; NoteFallback has one definition.
// The registry is process-wide (other tests and test-compiled production code may add sites), so
// every check filters the snapshot by this file's own unique "p6rate-test-" site names.

#include <VP-V/core/lib/GeneralRateLog.h>
#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/FallbackPlainText.h>
#include <VP-V/core/FallbackStatus.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <deque>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <regex>
#include <set>
#include <string>
#include <thread>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace RateAssumedTest
{
	namespace
	{
		// The entries of the live snapshot whose site is `site` (0, or 1 when tracked).
		std::vector<GeneralRate::AssumedRate> EntriesFor(const std::string& site)
		{
			std::vector<GeneralRate::AssumedRate> found;
			for (const GeneralRate::AssumedRate& entry : GeneralRate::AssumedRatesSnapshot())
				if (entry.site == site)
					found.push_back(entry);
			return found;
		}

		bool Contains(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }

		struct ScopedAssumedRateCleanup
		{
			std::vector<std::string> sites;
			ScopedAssumedRateCleanup(std::initializer_list<std::string> init) : sites(init) { Clear(); }
			~ScopedAssumedRateCleanup() { Clear(); }
			void Clear() const
			{
				for (const std::string& s : sites)
					GeneralRate::MarkMeasured(s.c_str());
			}
		};

		// ---- source text helpers for the structural checks -----------------------------------------
		std::string SrcRoot()
		{
			std::string path = __FILE__;
			std::replace(path.begin(), path.end(), '/', '\\');
			path.resize(path.rfind("\\src\\") + 5);
			return path;
		}

		std::string ReadFile(const std::string& path)
		{
			std::ifstream file(path, std::ios::binary);
			return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
		}

		bool Exists(const std::string& path)
		{
			std::ifstream file(path, std::ios::binary);
			return file.good();
		}

		std::string Normalise(std::string path)
		{
			std::replace(path.begin(), path.end(), '/', '\\');
			std::vector<std::string> parts;
			size_t start = 0;
			while (start <= path.size())
			{
				const size_t end = path.find('\\', start);
				const std::string part = path.substr(start, end == std::string::npos ? std::string::npos : end - start);
				if (part == "..")
				{
					if (!parts.empty())
						parts.pop_back();
				}
				else if (!part.empty() && part != ".")
					parts.push_back(part);
				if (end == std::string::npos)
					break;
				start = end + 1;
			}
			std::string joined;
			for (const std::string& part : parts)
				joined += (joined.empty() ? "" : "\\") + part;
			std::transform(joined.begin(), joined.end(), joined.begin(), [](char c) { return static_cast<char>(::tolower(c)); });
			return joined;
		}

		// Line comments and block comments removed (string literals are left as they are).
		std::string StripComments(const std::string& text)
		{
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

		// The ClCompile files of a VP-V items.props ($(MSBuildThisFileDirectory) = src\VP-V\build\).
		std::vector<std::string> PropsCompileFiles(const std::string& propsName)
		{
			const std::string buildDir = SrcRoot() + "VP-V\\build\\";
			const std::string text = ReadFile(buildDir + propsName);
			std::vector<std::string> files;
			const std::regex item("<ClCompile\\s+Include=\"\\$\\(MSBuildThisFileDirectory\\)([^\"]+)\"");
			for (std::sregex_iterator it(text.begin(), text.end(), item), end; it != end; ++it)
				files.push_back(buildDir + (*it)[1].str());
			return files;
		}

		// Every source file the renderer DLL compiles from src\VP-V: its ClCompile roots plus every
		// file they include (transitively) that resolves under src\ or next to the including file.
		std::vector<std::string> RendererSourceFiles()
		{
			std::deque<std::string> pending;
			for (const char* props : { "VpvRendererCommon.items.props", "VideoProcessor-VPRenderer.items.props" })
				for (const std::string& file : PropsCompileFiles(props))
					pending.push_back(file);
			std::set<std::string> seen;
			std::vector<std::string> files;
			const std::regex include("#\\s*include\\s*[<\"]([^>\"]+)[>\"]");
			while (!pending.empty())
			{
				const std::string path = pending.front();
				pending.pop_front();
				if (!seen.insert(Normalise(path)).second || !Exists(path))
					continue;
				files.push_back(path);
				const std::string text = ReadFile(path);
				const std::string dir = path.substr(0, path.find_last_of("\\/") + 1);
				for (std::sregex_iterator it(text.begin(), text.end(), include), end; it != end; ++it)
				{
					const std::string name = (*it)[1].str();
					if (name.compare(0, 5, "VP-V/") == 0 || name.compare(0, 5, "VP-V\\") == 0)
						pending.push_back(SrcRoot() + name);
					else if (Exists(dir + name))
						pending.push_back(dir + name);
				}
			}
			return files;
		}

		// Production sources under src\VP-V (tests, test support and build folders excluded).
		std::vector<std::string> ProductionSources()
		{
			std::vector<std::string> files;
			std::deque<std::string> dirs{ SrcRoot() + "VP-V" };
			while (!dirs.empty())
			{
				const std::string dir = dirs.front();
				dirs.pop_front();
				WIN32_FIND_DATAA data;
				const HANDLE find = ::FindFirstFileA((dir + "\\*").c_str(), &data);
				if (find == INVALID_HANDLE_VALUE)
					continue;
				do
				{
					const std::string name = data.cFileName;
					if (name == "." || name == "..")
						continue;
					const std::string full = dir + "\\" + name;
					if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
					{
						if (name != "tests" && name != "build" && name != "test_support")
							dirs.push_back(full);
						continue;
					}
					const size_t dot = name.find_last_of('.');
					const std::string ext = dot == std::string::npos ? std::string() : name.substr(dot);
					const bool source = ext == ".cpp" || ext == ".h" || ext == ".inl" || ext == ".hpp";
					if (source && !Contains(name, "Tests.") && !Contains(name, "TestSupport"))
						files.push_back(full);
				} while (::FindNextFileA(find, &data));
				::FindClose(find);
			}
			return files;
		}

		bool IsFallbackCatalogSource(const std::string& path)
		{
			const std::string n = Normalise(path);
			return Contains(n, "\\vp-v\\core\\fallbackcatalog.") || Contains(n, "\\vp-v\\core\\fallbackplaintext.");
		}

		size_t CountMatches(const std::string& text, const std::regex& pattern)
		{
			return static_cast<size_t>(std::distance(std::sregex_iterator(text.begin(), text.end(), pattern), std::sregex_iterator()));
		}
	}

	TEST_CLASS(RateAssumedRegistryTests)
	{
	public:
		TEST_METHOD(UnmeasuredSiteIsListedOnceAndRemovedWhenMeasured)
		{
			const std::string site = "p6rate-test-A";
			ScopedAssumedRateCleanup siteCleanup{ site };
			GeneralRate::FallbackNotice notice;
			Assert::IsTrue(EntriesFor(site).empty(), L"the site is not listed before its first fallback");

			Assert::IsFalse(GeneralRate::NoteFallback(notice, false, site.c_str(), 24.0), L"NoteFallback returns `measured`");
			std::vector<GeneralRate::AssumedRate> listed = EntriesFor(site);
			Assert::AreEqual(size_t(1), listed.size(), L"entering the fallback lists the site once");
			Assert::AreEqual(24.0, listed[0].hz, 0.0, L"the assumed value is the one the caller passed");

			Assert::IsFalse(GeneralRate::NoteFallback(notice, false, site.c_str(), 24.0));
			listed = EntriesFor(site);
			Assert::AreEqual(size_t(1), listed.size(), L"a second unmeasured call adds nothing");
			Assert::AreEqual(24.0, listed[0].hz, 0.0, L"a second unmeasured call changes nothing");

			Assert::IsTrue(GeneralRate::NoteFallback(notice, true, site.c_str(), 24.0), L"NoteFallback returns `measured`");
			Assert::IsTrue(EntriesFor(site).empty(), L"measuring again removes the site");
		}

		TEST_METHOD(SitesAreTrackedIndependently)
		{
			const std::string siteB = "p6rate-test-B";
			const std::string siteC = "p6rate-test-C";
			ScopedAssumedRateCleanup siteCleanup{ siteB, siteC };
			GeneralRate::FallbackNotice noticeB;
			GeneralRate::FallbackNotice noticeC;
			GeneralRate::NoteFallback(noticeB, false, siteB.c_str(), 60.0);
			GeneralRate::NoteFallback(noticeC, false, siteC.c_str(), 24000.0 / 1001.0);
			Assert::AreEqual(size_t(1), EntriesFor(siteB).size(), L"B listed");
			Assert::AreEqual(size_t(1), EntriesFor(siteC).size(), L"C listed");
			Assert::AreEqual(60.0, EntriesFor(siteB)[0].hz, 0.0, L"B keeps its own value");
			Assert::AreEqual(24000.0 / 1001.0, EntriesFor(siteC)[0].hz, 0.0, L"C keeps its own value");

			GeneralRate::NoteFallback(noticeB, true, siteB.c_str(), 60.0);
			Assert::IsTrue(EntriesFor(siteB).empty(), L"B measured: removed");
			Assert::AreEqual(size_t(1), EntriesFor(siteC).size(), L"C still assumed after B was measured");

			GeneralRate::NoteFallback(noticeC, true, siteC.c_str(), 24000.0 / 1001.0);
			Assert::IsTrue(EntriesFor(siteC).empty(), L"C measured: removed");
		}

		TEST_METHOD(ReenteringTheFallbackListsTheSiteAgain)
		{
			const std::string site = "p6rate-test-D";
			ScopedAssumedRateCleanup siteCleanup{ site };
			GeneralRate::FallbackNotice notice;
			GeneralRate::NoteFallback(notice, false, site.c_str(), 24.0);
			GeneralRate::NoteFallback(notice, true, site.c_str(), 24.0);
			Assert::IsTrue(EntriesFor(site).empty());
			GeneralRate::NoteFallback(notice, false, site.c_str(), 24.0);
			Assert::AreEqual(size_t(1), EntriesFor(site).size(), L"a second loss of the measured rate is visible again");
			GeneralRate::NoteFallback(notice, true, site.c_str(), 24.0);
			Assert::IsTrue(EntriesFor(site).empty());
		}

		// Negative control: a site that always has its measured rate never appears.
		TEST_METHOD(MeasuredSiteNeverAppears)
		{
			GeneralRate::FallbackNotice notice;
			const std::string site = "p6rate-test-M";
			for (int i = 0; i < 5; ++i)
			{
				Assert::IsTrue(GeneralRate::NoteFallback(notice, true, site.c_str(), 30.0));
				Assert::IsTrue(EntriesFor(site).empty(), L"a measured site is never listed");
			}
			Assert::AreEqual(uint64_t(0), notice.Uses(), L"a measured site never counts a fallback use");
		}

		// Negative control: the log notice (FallbackNotice) behaves exactly as before.
		TEST_METHOD(FallbackNoticeUsesUnchanged)
		{
			const std::string site = "p6rate-test-N";
			ScopedAssumedRateCleanup siteCleanup{ site };
			GeneralRate::FallbackNotice notice;
			GeneralRate::NoteFallback(notice, false, site.c_str(), 24.0);
			Assert::AreEqual(uint64_t(1), notice.Uses(), L"first fallback: one use");
			GeneralRate::NoteFallback(notice, false, site.c_str(), 24.0);
			GeneralRate::NoteFallback(notice, false, site.c_str(), 24.0);
			Assert::AreEqual(uint64_t(1), notice.Uses(), L"staying in the fallback: still one use");
			GeneralRate::NoteFallback(notice, true, site.c_str(), 24.0);
			Assert::AreEqual(uint64_t(1), notice.Uses(), L"measuring does not count a use");
			GeneralRate::NoteFallback(notice, false, site.c_str(), 24.0);
			Assert::AreEqual(uint64_t(2), notice.Uses(), L"re-entering the fallback: a second use");
			GeneralRate::NoteFallback(notice, true, site.c_str(), 24.0);
			Assert::IsTrue(EntriesFor(site).empty());
		}

		// Thread safety: sites toggled concurrently from several threads end in their last state.
		TEST_METHOD(ConcurrentSitesEndInTheirLastState)
		{
			const int kThreads = 4;
			const int kToggles = 500;
			ScopedAssumedRateCleanup siteCleanup{
				"p6rate-test-T0", "p6rate-test-T1", "p6rate-test-T2", "p6rate-test-T3"
			};
			std::atomic<int> ready{ 0 };
			std::atomic<bool> abortStart{ false };
			std::vector<std::thread> threads;
			threads.reserve(static_cast<size_t>(kThreads));
			struct ThreadJoinGuard
			{
				std::atomic<bool>& abortStart;
				std::vector<std::thread>& threads;
				void JoinAll()
				{
					for (std::thread& thread : threads)
						if (thread.joinable())
							thread.join();
				}
				~ThreadJoinGuard()
				{
					abortStart.store(true, std::memory_order_release);
					JoinAll();
				}
			} joinGuard{ abortStart, threads };
			for (int t = 0; t < kThreads; ++t)
				threads.emplace_back([t, kToggles, kThreads, &ready, &abortStart]() {
					GeneralRate::FallbackNotice notice;
					const std::string site = "p6rate-test-T" + std::to_string(t);
					ready.fetch_add(1);
					while (ready.load() < kThreads && !abortStart.load(std::memory_order_acquire))
						std::this_thread::yield();
					for (int i = 0; i < kToggles; ++i)
					{
						GeneralRate::NoteFallback(notice, false, site.c_str(), 24.0 + t);
						GeneralRate::NoteFallback(notice, true, site.c_str(), 24.0 + t);
					}
					// Odd threads end assumed, even threads end measured.
					GeneralRate::NoteFallback(notice, (t % 2) == 0, site.c_str(), 24.0 + t);
				});
			joinGuard.JoinAll();
			for (int t = 0; t < kThreads; ++t)
			{
				const std::vector<GeneralRate::AssumedRate> listed = EntriesFor("p6rate-test-T" + std::to_string(t));
				if (t % 2 == 0)
					Assert::IsTrue(listed.empty(), L"a thread that ended measured is not listed");
				else
				{
					Assert::AreEqual(size_t(1), listed.size(), L"a thread that ended assumed is listed once");
					Assert::AreEqual(24.0 + t, listed[0].hz, 0.0);
				}
			}
			siteCleanup.Clear();
		}

		// The registry feeds the catalog entry: what NoteFallback lists is what the entry says.
		TEST_METHOD(RegistryFeedsTheCatalogEntry)
		{
			const std::string site = "p6rate-test-E";
			ScopedAssumedRateCleanup siteCleanup{ site };
			GeneralRate::FallbackNotice notice;
			GeneralRate::NoteFallback(notice, false, site.c_str(), 24.0);
			FallbackCatalog::Decision d = FallbackCatalog::RateAssumed(EntriesFor(site));
			Assert::IsTrue(d.engaged, L"an assumed site engages the entry");
			Assert::IsTrue(Contains(d.reason, "24.000 Hz for p6rate-test-E"), L"the reason names the site and the value");

			FallbackStatus::Registry registry;
			Assert::IsTrue(FallbackCatalog::Sync(registry, d), L"engaging changes the heading");
			Assert::IsTrue(registry.Engaged("rate assumed"));

			GeneralRate::NoteFallback(notice, true, site.c_str(), 24.0);
			d = FallbackCatalog::RateAssumed(EntriesFor(site));
			Assert::IsFalse(d.engaged, L"measured again: the entry is released");
			Assert::IsTrue(FallbackCatalog::Sync(registry, d), L"releasing changes the heading");
			Assert::IsFalse(registry.Engaged("rate assumed"));
		}
	};

	TEST_CLASS(RateAssumedCatalogTests)
	{
	public:
		TEST_METHOD(EmptyListReleases)
		{
			const FallbackCatalog::Decision d = FallbackCatalog::RateAssumed(std::vector<GeneralRate::AssumedRate>());
			Assert::AreEqual(std::string("rate assumed"), d.id, L"stable id");
			Assert::IsFalse(d.engaged, L"no assumed site: released");
		}

		TEST_METHOD(AssumedSitesEngageInSortedSiteOrder)
		{
			const std::vector<GeneralRate::AssumedRate> assumed = { { "b", 60.0 }, { "a", 23.976 } };
			const FallbackCatalog::Decision d = FallbackCatalog::RateAssumed(assumed);
			Assert::AreEqual(std::string("rate assumed"), d.id, L"stable id");
			Assert::IsTrue(d.engaged, L"an assumed site engages the entry");
			const size_t a = d.reason.find("23.976 Hz for a");
			const size_t b = d.reason.find("60.000 Hz for b");
			Assert::IsTrue(a != std::string::npos, L"reason names site a with %.3f Hz");
			Assert::IsTrue(b != std::string::npos, L"reason names site b with %.3f Hz");
			Assert::IsTrue(a < b, L"sites are listed in sorted site order");
			Assert::IsTrue(Contains(d.reason, "; "), L"sites are joined with \"; \"");
			Assert::IsTrue(Contains(d.reason, "assuming "), L"reason says the rate is assumed");
		}

		// Negative control: the order of the input does not change the reason (sorted, stable).
		TEST_METHOD(InputOrderDoesNotChangeTheReason)
		{
			const std::vector<GeneralRate::AssumedRate> one = { { "b", 60.0 }, { "a", 23.976 } };
			const std::vector<GeneralRate::AssumedRate> two = { { "a", 23.976 }, { "b", 60.0 } };
			Assert::AreEqual(FallbackCatalog::RateAssumed(one).reason, FallbackCatalog::RateAssumed(two).reason);
			const std::vector<GeneralRate::AssumedRate> single = { { "a", 23.976 } };
			const FallbackCatalog::Decision d = FallbackCatalog::RateAssumed(single);
			Assert::IsTrue(d.engaged);
			Assert::IsFalse(Contains(d.reason, "; "), L"one site: nothing joined");
			Assert::IsFalse(Contains(d.reason, "Hz for b"), L"a site that is not assumed is not named");
		}

		TEST_METHOD(PlainTextExistsForTheId)
		{
			const std::string sentence = FallbackPlainText::Sentence("rate assumed");
			Assert::IsFalse(sentence.empty(), L"FallbackPlainText has a sentence for \"rate assumed\"");
			const std::vector<std::string> ids = FallbackCatalog::AllIds();
			Assert::IsTrue(std::find(ids.begin(), ids.end(), std::string("rate assumed")) != ids.end(),
				L"FallbackCatalog::AllIds lists \"rate assumed\"");
		}
	};

	TEST_CLASS(RateAssumedStructureTests)
	{
	public:
		// One policy: NoteFallback is defined once, in GeneralRateLog.h, FallbackNotice once, in
		// GeneralRate.h (no second private copy), and that single point (or the header it includes
		// for the registry) keeps the assumed-rate registry.
		TEST_METHOD(NoteFallbackIsTheSinglePointAndKeepsTheRegistry)
		{
			const std::regex definition("\\bbool\\s+NoteFallback\\s*\\(");
			const std::regex call("\\bNoteFallback\\s*\\(");
			const std::string logHeader = Normalise(SrcRoot() + "VP-V\\core\\lib\\GeneralRateLog.h");
			std::vector<std::string> definers;
			std::vector<std::string> callers;
			std::vector<std::string> noticeClasses;
			const std::regex noticeClass("\\bclass\\s+FallbackNotice\\b");
			for (const std::string& path : ProductionSources())
			{
				const std::string text = StripComments(ReadFile(path));
				if (CountMatches(text, noticeClass) > 0)
					noticeClasses.push_back(Normalise(path));
				if (CountMatches(text, definition) > 0)
					definers.push_back(Normalise(path));
				else if (CountMatches(text, call) > 0)
					callers.push_back(path);
			}
			Assert::AreEqual(size_t(1), definers.size(), L"NoteFallback is defined exactly once in production code");
			Assert::AreEqual(logHeader, definers[0], L"the definition is in core\\lib\\GeneralRateLog.h");
			Assert::IsTrue(callers.size() >= 5u, L"the scan found the known NoteFallback callers");
			Assert::AreEqual(size_t(1), noticeClasses.size(), L"FallbackNotice is defined exactly once in production code");
			Assert::AreEqual(Normalise(SrcRoot() + "VP-V\\core\\lib\\GeneralRate.h"), noticeClasses[0],
				L"the FallbackNotice policy is the one in core\\lib\\GeneralRate.h");

			// The single point keeps the registry: GeneralRateLog.h itself, or a VP-V header it includes.
			std::string policy = StripComments(ReadFile(SrcRoot() + "VP-V\\core\\lib\\GeneralRateLog.h"));
			const std::regex include("#\\s*include\\s*[<\"](VP-V/core/lib/[^>\"]+)[>\"]");
			const std::string header = policy;
			for (std::sregex_iterator it(header.begin(), header.end(), include), end; it != end; ++it)
				policy += StripComments(ReadFile(SrcRoot() + (*it)[1].str()));
			Assert::IsTrue(Contains(policy, "AssumedRate"), L"the single NoteFallback point keeps the AssumedRate registry");
			Assert::IsTrue(Contains(policy, "AssumedRatesSnapshot"), L"the registry's snapshot lives with the single point");
		}

		// The renderer surfaces the registry at exactly one per-frame sync point.
		TEST_METHOD(RendererCallsRateAssumedAtOneSite)
		{
			const std::vector<std::string> files = RendererSourceFiles();
			Assert::IsTrue(files.size() > 100u, L"the renderer's source set was resolved from its items.props");
			const std::regex call("\\bRateAssumed\\s*\\(");
			size_t sites = 0;
			std::wstring where;
			for (const std::string& path : files)
			{
				if (IsFallbackCatalogSource(path))
					continue;
				const size_t n = CountMatches(StripComments(ReadFile(path)), call);
				if (n == 0)
					continue;
				sites += n;
				where += std::wstring(path.begin(), path.end()) + L" ";
			}
			Assert::AreEqual(size_t(1), sites, (L"renderer RateAssumed call sites: " + where).c_str());
		}
	};
}
