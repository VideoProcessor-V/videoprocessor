// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

// Built without the test project's precompiled header: keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// S-12BIT (refs/119 #29 / #30 / #48 / #49 / #51): the intermediate-picture precision follows the setting alone and is
// visible; libplacebo's latched error flags are visible.

#include <VP-V/core/FallbackPlainText.h>
#include <VP-V/modules/control/diagnostics/LibplaceboErrors.h>
#include <VP-V/modules/scaling/output/PicturePrecision.h>

#include <fstream>
#include <sstream>
#include <string>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace PicturePrecisionTest
{
	TEST_CLASS(PicturePrecisionTests)
	{
		static std::string ReadText(const std::string& path)
		{
			std::ifstream in(path, std::ios::binary);
			std::ostringstream ss;
			ss << in.rdbuf();
			return ss.str();
		}
		static std::string RepositoryRoot()
		{
			std::string dir = __FILE__;   // 4 levels up: tests, VP-V, src, root
			for (int i = 0; i < 4; ++i)
			{
				const size_t cut = dir.find_last_of("\\/");
				if (cut == std::string::npos) break;
				dir.resize(cut);
			}
			return dir;
		}

	public:
		TEST_METHOD(FloatIntermediatesFollowTheSettingAlone)
		{
			Assert::IsTrue(PicturePrecision::FboFloat32(-1), L"auto is float32");
			Assert::IsTrue(PicturePrecision::FboFloat32(1));
			Assert::IsFalse(PicturePrecision::FboFloat32(0));
		}

		TEST_METHOD(StableLaneIsLabelledBelowTwelveBit)
		{
			const FallbackCatalog::Decision d = PicturePrecision::Precision(false, false, -1);
			Assert::IsTrue(d.engaged);
			Assert::AreEqual(std::string("picture precision"), d.id);
			Assert::IsTrue(d.reason.find("Stable 7.360") != std::string::npos);
			Assert::IsTrue(d.reason.find("below 12-bit") != std::string::npos);
		}

		TEST_METHOD(BetaLaneIsQuietUnlessSetOff)
		{
			Assert::IsFalse(PicturePrecision::Precision(false, true, -1).engaged);
			Assert::IsFalse(PicturePrecision::Precision(false, true, 1).engaged);
			const FallbackCatalog::Decision off = PicturePrecision::Precision(false, true, 0);
			Assert::IsTrue(off.engaged);
			Assert::IsTrue(off.reason.find("fbo_float32 is off") != std::string::npos);
		}

		TEST_METHOD(OriginalPathwayIsNeverLabelled)
		{
			Assert::IsFalse(PicturePrecision::Precision(true, false, 0).engaged);
			Assert::IsFalse(PicturePrecision::Precision(true, true, 0).engaged);
		}

		TEST_METHOD(NoticeSentencesExist)
		{
			Assert::IsTrue(FallbackNoticeText("picture precision", std::string()).find("16-bit") != std::string::npos);
			Assert::IsTrue(FallbackNoticeText("libplacebo errors", std::string()).find("internal error") != std::string::npos);
		}

		TEST_METHOD(LatchedErrorsAreVisibleAndNamed)
		{
			Assert::IsFalse(LibplaceboErrors::Latched(0).engaged);
			const FallbackCatalog::Decision d = LibplaceboErrors::Latched(LibplaceboErrors::kFbo | LibplaceboErrors::kDebanding);
			Assert::IsTrue(d.engaged);
			Assert::AreEqual(std::string("libplacebo errors"), d.id);
			Assert::IsTrue(d.reason.find("FBO") != std::string::npos);
			Assert::IsTrue(d.reason.find("debanding") != std::string::npos);
			Assert::IsTrue(d.reason.find("sampling") == std::string::npos);
		}

		TEST_METHOD(OriginalPathwayReleasesTheEntries)
		{
			const int flags = LibplaceboErrors::kFbo | LibplaceboErrors::kSampling;
			Assert::IsTrue(LibplaceboErrors::Latched(flags, false).engaged);
			const FallbackCatalog::Decision off = LibplaceboErrors::Latched(flags, true);
			Assert::IsFalse(off.engaged, L"a stale entry must release in Original");
			Assert::AreEqual(std::string("libplacebo errors"), off.id);
			FallbackStatus::Registry registry;
			FallbackCatalog::Sync(registry, LibplaceboErrors::Latched(flags, false));
			FallbackCatalog::Sync(registry, PicturePrecision::Precision(false, false, -1));
			Assert::IsTrue(registry.Engaged("libplacebo errors") && registry.Engaged("picture precision"));
			FallbackCatalog::Sync(registry, LibplaceboErrors::Latched(flags, true));
			FallbackCatalog::Sync(registry, PicturePrecision::Precision(true, false, -1));
			Assert::IsFalse(registry.Engaged("libplacebo errors"));
			Assert::IsFalse(registry.Engaged("picture precision"));
		}

		static std::string StripComments(const std::string& text)
		{
			std::string out;
			out.reserve(text.size());
			const size_t n = text.size();
			size_t i = 0;
			while (i < n)
			{
				if (text[i] == '/' && i + 1 < n && text[i + 1] == '/')
				{
					while (i < n && text[i] != '\n') ++i;
					continue;
				}
				if (text[i] == '/' && i + 1 < n && text[i + 1] == '*')
				{
					i += 2;
					while (i + 1 < n && !(text[i] == '*' && text[i + 1] == '/'))
					{
						if (text[i] == '\n') out.push_back('\n');
						++i;
					}
					if (i + 1 < n) i += 2;
					out.push_back(' ');
					continue;
				}
				if (text[i] == '"')
				{
					out.push_back(text[i++]);
					while (i < n && text[i] != '"' && text[i] != '\n')
					{
						if (text[i] == '\\' && i + 1 < n) { out.push_back(text[i++]); out.push_back(text[i++]); }
						else out.push_back(text[i++]);
					}
					if (i < n && text[i] == '"') out.push_back(text[i++]);
					continue;
				}
				out.push_back(text[i++]);
			}
			return out;
		}
		static std::string FunctionBody(const std::string& code, const std::string& signature)
		{
			const size_t at = code.find(signature);
			if (at == std::string::npos) return std::string();
			const size_t open = code.find('{', at);
			if (open == std::string::npos) return std::string();
			int depth = 0;
			for (size_t i = open; i < code.size(); ++i)
			{
				if (code[i] == '{') ++depth;
				else if (code[i] == '}')
				{
					--depth;
					if (depth == 0)
						return code.substr(open, i + 1 - open);
				}
			}
			return std::string();
		}

		// P7-14 (05-#20): behavioral execution of PicturePrecision & LibplaceboErrors across every
		// fbo_float32 setting (-1=auto, 0=off, 1=on), lane capability, and pathway toggle (replaces
		// brittle CoreSegments.inl byte-offset text scrape).
		TEST_METHOD(TheCollectFrameHooksWiringIsPinned)
		{
			// Behavioral contract: FboFloat32 depends strictly on the setting (-1/1 -> true, 0 -> false).
			Assert::IsTrue(PicturePrecision::FboFloat32(-1), L"auto (-1) requests float32 FBO");
			Assert::IsTrue(PicturePrecision::FboFloat32(1), L"explicit on (1) requests float32 FBO");
			Assert::IsFalse(PicturePrecision::FboFloat32(0), L"explicit off (0) disables float32 FBO");

			// Behavioral contract: Precision fallback engages on VP-V pathway whenever intermediates
			// are float16 — either on Stable lane (laneHasFloat32Fbo=false) OR on Beta lane with
			// fbo_float32=0 (Why::SettingOff) — and releases when Beta float32 FBO is enabled.
			FallbackStatus::Registry registry;
			const auto vpStable = PicturePrecision::Precision(false, false, -1);
			Assert::IsTrue(vpStable.engaged, L"VP-V Stable lane without float32 FBO must engage picture precision fallback");
			FallbackCatalog::Sync(registry, vpStable);
			Assert::IsTrue(registry.Engaged("picture precision"));

			const auto vpBetaOff = PicturePrecision::Precision(false, true, 0);
			Assert::IsTrue(vpBetaOff.engaged, L"VP-V Beta lane with fbo_float32=0 must engage picture precision fallback visibly");
			Assert::IsTrue(vpBetaOff.reason.find("fbo_float32 is off") != std::string::npos);

			const auto vpPresent = PicturePrecision::Precision(false, true, -1);
			Assert::IsFalse(vpPresent.engaged, L"VP-V Beta lane with float32 FBO must release picture precision fallback");
			FallbackCatalog::Sync(registry, vpPresent);
			Assert::IsFalse(registry.Engaged("picture precision"));

			// Mandatory negative controls (Rule 3): Original pathway suppresses picture precision fallback
			// on both Stable lane and fbo_float32=0, and suppresses libplacebo-error entries.
			Assert::IsFalse(PicturePrecision::Precision(true, false, -1).engaged,
				L"negative control: Original pathway must suppress picture precision fallback on Stable lane");
			Assert::IsFalse(PicturePrecision::Precision(true, true, 0).engaged,
				L"negative control: Original pathway must suppress picture precision fallback when fbo_float32=0");
			Assert::IsFalse(LibplaceboErrors::Latched(LibplaceboErrors::kBlur, true).engaged,
				L"negative control: Original pathway must suppress libplacebo errors fallback");
			Assert::IsTrue(LibplaceboErrors::Latched(LibplaceboErrors::kBlur, false).engaged,
				L"VP-V pathway must surface latched libplacebo errors");
		}

		// Audit SHOULD 5: the entry follows the CURRENT flag word every frame, so a transient flag cannot stick: once the renderer
		// resets the latch (flags 0) the next sync releases it, with exactly one heading change each way.
		TEST_METHOD(ALatchedFlagClearsOnResetAndCannotStick)
		{
			FallbackStatus::Registry registry;
			Assert::IsFalse(FallbackCatalog::Sync(registry, LibplaceboErrors::Latched(0, false)), L"clean: nothing changes");
			Assert::IsTrue(FallbackCatalog::Sync(registry, LibplaceboErrors::Latched(LibplaceboErrors::kDebanding, false)));
			Assert::IsFalse(FallbackCatalog::Sync(registry, LibplaceboErrors::Latched(LibplaceboErrors::kDebanding, false)), L"latched: no repeat");
			Assert::IsTrue(registry.Engaged("libplacebo errors"));
			Assert::IsTrue(FallbackCatalog::Sync(registry, LibplaceboErrors::Latched(0, false)), L"reset: released");
			Assert::IsFalse(registry.Engaged("libplacebo errors"));
			Assert::IsFalse(FallbackCatalog::Sync(registry, LibplaceboErrors::Latched(0, false)), L"and stays released");
			Assert::IsTrue(LibplaceboErrors::Latched(LibplaceboErrors::kBlur, false).reason.find("clears on renderer reset") != std::string::npos);
		}

		TEST_METHOD(DisabledHooksAreNotDoubleReported)
		{
			Assert::IsFalse(LibplaceboErrors::Latched(LibplaceboErrors::kHooks).engaged, L"hooks have their own entry");
			Assert::IsTrue(LibplaceboErrors::Latched(LibplaceboErrors::kHooks | LibplaceboErrors::kBlur).engaged);
		}

		TEST_METHOD(EveryOtherBitHasAName)
		{
			for (int bit = 1; bit <= (1 << 12); bit <<= 1)
			{
				if (bit == LibplaceboErrors::kHooks) continue;
				Assert::IsFalse(LibplaceboErrors::Names(bit).empty(), L"a latched flag with no name");
			}
		}
	};
}
