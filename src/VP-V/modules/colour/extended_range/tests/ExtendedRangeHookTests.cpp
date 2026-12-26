// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// VP-V GPU hook tests (moved out of Bill's LibplaceboLutParserTests.cpp; test names unchanged).
#include "pch.h"
#include <VP-V/core/StatusText.h>
#include <VP-V/tests/SettingsTestSupport.h>
#include <VP-V/tests/VpLutGpuTestSupport.h>
#include <VP-V/tests/support/HardwarePrerequisites.h>
#include <VP-V/modules/colour/extended_range/ExtendedRangeStage.h>
#include <VP-V/core/vprenderer/PassTimerHook.h>

#if defined(_WIN64)
#include <libplacebo/d3d11.h>
#endif

#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>
#include <thread>
#include <vector>

namespace VideoProcessorTest
{
	TEST_CLASS(ExtendedRangeHookTests)
	{
	public:

		// A2 (OD 11-11 15:09 "BTB/WTW shown as a status line with its cost"): the Ctrl+I BTB/WTW line. CPU only (no GPU
		// pass runs: the pass timer is fed by hand). Derived bar: the line states kept / not needed with the MEASURED
		// cost of the passes carrying a "VP extended range:" shader, "cost not measured yet" without a sample, the
		// timer's own sampling rate, and nothing on the Original pathway (preserve off).
		TEST_METHOD(ExtendedRangeStatusLineShowsTheMeasuredCostAndIsSilentOnOriginal)
		{
			auto space = [](enum pl_color_primaries p, enum pl_color_transfer t)
			{
				pl_color_space c{};
				c.primaries = p;
				c.transfer = t;
				return c;
			};
			const pl_color_space target = space(PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA22);
			ExtendedRangeStage::Frame f;
			f.preserve = f.moreCases = true;
			PassTimerHook::Hook timers;
			timers.sampler.SetEveryN(4);
			ExtendedRangeStage::Stage stage;
			std::vector<const pl_hook*> hooks;
			pl_color_space source = space(PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA24);
			// First/paused Ctrl+I open (statusTimers still nullptr during Prepare): non-cost status publishes immediately.
			Assert::IsTrue(stage.Prepare(f, source, target, hooks), L"an SDR power-gamma frame is carried");
			Assert::AreEqual(std::string("kept (cost not measured yet)"), stage.StatusShown(&timers),
				L"first/paused Ctrl+I open must show non-cost status even before statusTimers is bound");
			source = space(PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA24);
			hooks.clear();
			Assert::IsTrue(stage.Prepare(f, source, target, hooks), L"an SDR power-gamma frame is carried");
			Assert::AreEqual(std::string("kept (cost not measured yet)"), stage.StatusShown(&timers));

			ExtendedRangeStage::Stage measured;
			timers.acc.AddGpuPassNs("VP extended range: clipped picture + remainder", 500000);
			timers.acc.AddGpuPassNs("VP extended range: clipped picture + remainder", 300000);
			timers.acc.AddGpuPassNs("scaling (ewa_lanczos), VP extended range: restore", 200000);
			timers.acc.AddGpuPassNs("scaling (ewa_lanczos)", 900000);   // not ours: never counted
			measured.StatusShown(&timers);
			source = space(PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA24);
			hooks.clear();
			measured.Prepare(f, source, target, hooks);
			const std::string expectedCost = "kept (GPU 0.600 ms avg per timed frame over 2 passes, 1 in 4 sampled)";
			const std::string kept = measured.StatusShown(&timers);
			Assert::AreEqual(expectedCost, kept, std::wstring(kept.begin(), kept.end()).c_str());

			// SHOULD-7: 30 s PassTimerHook::DueReadout() clears acc; once the 1 s readout throttle expires,
			// PublishStatus must retain the last measured costText instead of flickering back to unmeasured.
			timers.acc.Clear();
			{
				// Negative control: a fresh stage querying the cleared accumulator sees no sample.
				ExtendedRangeStage::Stage freshAfterClear;
				freshAfterClear.StatusShown(&timers);
				pl_color_space negSrc = space(PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA24);
				std::vector<const pl_hook*> negHooks;
				freshAfterClear.Prepare(f, negSrc, target, negHooks);
				Assert::AreEqual(std::string("kept (cost not measured yet)"), freshAfterClear.StatusShown(&timers),
					L"negative control: cleared accumulator genuinely has no measured cost");
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(1050));
			source = space(PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA24);
			hooks.clear();
			measured.Prepare(f, source, target, hooks);
			const std::string retained = measured.StatusShown(&timers);
			Assert::AreEqual(expectedCost, retained,
				L"clearing passTimerHook.acc (30 s DueReadout) must retain the last measured costText");

			// SHOULD-7: Release() clears shown, published, costText, costNextSeconds, and statusTimers.
			measured.Release();
			Assert::IsTrue(measured.StatusShown(&timers).empty(), L"Release() must clear published BTB/WTW status");
			source = space(PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA24);
			hooks.clear();
			measured.Prepare(f, source, target, hooks);
			Assert::AreEqual(std::string("kept (cost not measured yet)"), measured.StatusShown(&timers),
				L"after Release(), costText must be cleared so a fresh empty timer reports unmeasured");

			// MUST-1: live VP-V -> Original switch while paused (no new Prepare) must be silent on Original
			// and never emit a stale btb_wtw value or empty btb_wtw= key on the status wire.
			{
				// String-literal-safe C/C++ comment stripper: verify the real !originalPath gate covers
				// both lines.appearance.Set( and lines.btbWtw.Set( in StatusMethods.inl.
				const std::string rawMethods = SettingsTestSupport::ReadFile(
					SettingsTestSupport::RepoRoot() + "src\\VP-V\\modules\\control\\diagnostics\\StatusMethods.inl");
				Assert::IsFalse(rawMethods.empty(), L"StatusMethods.inl must be readable");
				auto isIdentChar = [](char c) -> bool {
					return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
						(c >= '0' && c <= '9') || c == '_';
				};
				auto isHexDigit = [](char c) -> bool {
					return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
				};
				auto isRawStringStart = [&](const std::string& src, size_t i) -> bool {
					if (i >= src.size() || src[i] != 'R' || i + 1 >= src.size() || src[i + 1] != '"')
						return false;
					if (i == 0 || !isIdentChar(src[i - 1]))
						return true;
					if (src[i - 1] == 'L' || src[i - 1] == 'u' || src[i - 1] == 'U')
						return i == 1 || !isIdentChar(src[i - 2]);
					if (i >= 2 && src[i - 2] == 'u' && src[i - 1] == '8')
						return i == 2 || !isIdentChar(src[i - 3]);
					return false;
				};
				auto skipQuotedLiteral = [&](const std::string& src, size_t i) -> size_t {
					if (i >= src.size())
						return std::string::npos;
					const char ch = src[i];
					if (isRawStringStart(src, i))
					{
						// Raw string literal [L|u|U|u8]R"delim(...)delim"
						const size_t openParen = src.find('(', i + 2);
						if (openParen != std::string::npos)
						{
							const std::string rawDelim = src.substr(i + 2, openParen - (i + 2));
							bool validDelim = rawDelim.size() <= size_t(16);
							for (char dc : rawDelim)
							{
								if (dc == ' ' || dc == '\t' || dc == '\r' || dc == '\n' ||
									dc == '\v' || dc == '\f' || dc == '\\' || dc == ')')
								{
									validDelim = false;
									break;
								}
							}
							if (validDelim)
							{
								const std::string closeDelim = ")" + rawDelim + "\"";
								const size_t closePos = src.find(closeDelim, openParen + 1);
								if (closePos != std::string::npos)
									return closePos + closeDelim.size() - 1;
							}
						}
					}
					if (ch == '"' || ch == '\'')
					{
						if (ch == '\'' && i > 0)
						{
							// Walk the preceding token backward so C++14 digit separators (e.g. 1'000, 0x1'a'b, .5'0,
							// 1e1'0, 0b1'0101) stay numeric while char literals after keywords/prefixes (e.g. case'{',
							// case'"':, else'a', u8'x', L'x') are skipped as quoted literals.
							size_t k = i;
							while (k > 0)
							{
								if (isIdentChar(src[k - 1]))
									--k;
								else if (src[k - 1] == '\'' && k >= 2 && isHexDigit(src[k - 2]))
									k -= 2;
								else
									break;
							}
							if (k < i && ((src[k] >= '0' && src[k] <= '9') ||
								((src[k] == 'e' || src[k] == 'E') && k >= 2 && src[k - 1] == '.' && src[k - 2] >= '0' && src[k - 2] <= '9')))
								return std::string::npos;
						}
						const char quote = ch;
						for (size_t j = i + 1; j < src.size(); ++j)
						{
							if (src[j] == '\\' && j + 1 < src.size())
								++j;
							else if (src[j] == quote)
								return j;
						}
						return src.size() - 1;
					}
					return std::string::npos;
				};
				auto isAsciiSpace = [](char c) -> bool {
					return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f';
				};
				auto countCallOutsideLiterals = [&](const std::string& src, const char* callee) -> size_t {
					const size_t calleeLen = std::strlen(callee);
					size_t count = 0;
					for (size_t i = 0; i < src.size(); ++i)
					{
						const size_t litEnd = skipQuotedLiteral(src, i);
						if (litEnd != std::string::npos)
						{
							i = litEnd;
							continue;
						}
						if (i > 0 && isIdentChar(src[i - 1]))
							continue;
						size_t pos = i;
						size_t ci = 0;
						bool matched = true;
						while (ci < calleeLen)
						{
							if (callee[ci] == '.')
							{
								while (pos < src.size() && isAsciiSpace(src[pos]))
									++pos;
								if (pos >= src.size() || src[pos] != '.')
								{
									matched = false;
									break;
								}
								++pos;
								while (pos < src.size() && isAsciiSpace(src[pos]))
									++pos;
								++ci;
							}
							else
							{
								if (pos >= src.size() || src[pos] != callee[ci])
								{
									matched = false;
									break;
								}
								++pos;
								++ci;
							}
						}
						if (matched)
						{
							while (pos < src.size() && isAsciiSpace(src[pos]))
								++pos;
							if (pos < src.size() && src[pos] == '(')
							{
								++count;
								i = pos;
							}
						}
					}
					return count;
				};
				auto countIdentOutsideLiterals = [&](const std::string& src, const char* ident) -> size_t {
					const size_t identLen = std::strlen(ident);
					if (identLen == 0)
						return 0;
					size_t count = 0;
					for (size_t i = 0; i < src.size(); ++i)
					{
						const size_t litEnd = skipQuotedLiteral(src, i);
						if (litEnd != std::string::npos)
						{
							i = litEnd;
							continue;
						}
						if (i > 0 && isIdentChar(src[i - 1]))
							continue;
						if (identLen > src.size() - i)
							break;
						if (src.compare(i, identLen, ident) != 0)
							continue;
						const size_t endPos = i + identLen;
						if (endPos < src.size() && isIdentChar(src[endPos]))
							continue;
						++count;
						i = endPos - 1;
					}
					return count;
				};
				std::string stripped;
				stripped.reserve(rawMethods.size());
				auto pushSpace = [&]() {
					if (stripped.empty() || stripped.back() != ' ')
						stripped.push_back(' ');
				};
				for (size_t i = 0; i < rawMethods.size(); ++i)
				{
					const size_t litEnd = skipQuotedLiteral(rawMethods, i);
					if (litEnd != std::string::npos)
					{
						stripped.append(rawMethods, i, litEnd - i + 1);
						i = litEnd;
						continue;
					}
					const char ch = rawMethods[i];
					if (i + 1 < rawMethods.size() && ch == '/' && rawMethods[i + 1] == '/')
					{
						i += 2;
						while (i < rawMethods.size())
						{
							if (rawMethods[i] == '\n')
							{
								const size_t prev = (i > 0 && rawMethods[i - 1] == '\r') ? i - 1 : i;
								if (prev == 0 || rawMethods[prev - 1] != '\\')
									break;
							}
							++i;
						}
						pushSpace();
						continue;
					}
					if (i + 1 < rawMethods.size() && ch == '/' && rawMethods[i + 1] == '*')
					{
						i += 2;
						while (i + 1 < rawMethods.size() && !(rawMethods[i] == '*' && rawMethods[i + 1] == '/')) ++i;
						++i;
						pushSpace();
						continue;
					}
					const bool ws = isAsciiSpace(ch);
					if (!ws) stripped.push_back(ch);
					else pushSpace();
				}
				auto findMatchingBrace = [&](const std::string& src, size_t openBrace) -> size_t {
					if (openBrace == std::string::npos || openBrace >= src.size() || src[openBrace] != '{')
						return std::string::npos;
					int depth = 0;
					for (size_t i = openBrace; i < src.size(); ++i)
					{
						const size_t litEnd = skipQuotedLiteral(src, i);
						if (litEnd != std::string::npos)
						{
							i = litEnd;
							continue;
						}
						if (src[i] == '{') ++depth;
						else if (src[i] == '}' && --depth == 0) return i;
					}
					return std::string::npos;
				};
				const size_t fnPos = stripped.find("RendererState::GetModuleStatus(");
				Assert::IsTrue(fnPos != std::string::npos,
					L"StatusMethods.inl must define RendererState::GetModuleStatus(");
				const size_t fnOpen = stripped.find('{', fnPos);
				const size_t fnClose = findMatchingBrace(stripped, fnOpen);
				Assert::IsTrue(fnOpen != std::string::npos && fnClose != std::string::npos && fnClose > fnOpen,
					L"StatusMethods.inl RendererState::GetModuleStatus body must close cleanly");
				const std::string methodBody = stripped.substr(fnPos, fnClose - fnPos + 1);

				const size_t hoistPos = methodBody.find("const bool originalPath = m_unattachedOriginalLock.load(");
				Assert::IsTrue(hoistPos != std::string::npos,
					L"GetModuleStatus must hoist originalPath from m_unattachedOriginalLock.load(");
				const size_t initEnd = methodBody.find(';', hoistPos);
				Assert::IsTrue(initEnd != std::string::npos,
					L"GetModuleStatus originalPath declaration must terminate");
				const std::string originalPathExpr = methodBody.substr(hoistPos, initEnd - hoistPos);
				auto skipSpace = [&](size_t& p) {
					while (p < originalPathExpr.size() && originalPathExpr[p] == ' ') ++p;
				};
				auto expectLiteral = [&](size_t& p, const char* tok) -> bool {
					skipSpace(p);
					const size_t len = std::strlen(tok);
					if (originalPathExpr.compare(p, len, tok) != 0)
						return false;
					p += len;
					return true;
				};
				auto expectLoadCall = [&](size_t& p, const char* prefix) -> bool {
					if (!expectLiteral(p, prefix))
						return false;
					if (p == 0 || originalPathExpr[p - 1] != '(')
						return false;
					int depth = 1;
					for (; p < originalPathExpr.size() && depth > 0; ++p)
					{
						if (originalPathExpr[p] == '(') ++depth;
						else if (originalPathExpr[p] == ')') --depth;
					}
					return depth == 0;
				};
				size_t p = 0;
				const bool originalPathOrValid =
					expectLiteral(p, "const bool originalPath =") &&
					expectLoadCall(p, "m_unattachedOriginalLock.load(") &&
					expectLiteral(p, "||") &&
					expectLiteral(p, "!impl") &&
					expectLiteral(p, "||") &&
					expectLoadCall(p, "impl->unattachedOriginalLock.load(") &&
					expectLiteral(p, "||") &&
					expectLiteral(p, "impl->pipelineSlots.OriginalPathway()");
				skipSpace(p);
				Assert::IsTrue(originalPathOrValid && p == originalPathExpr.size(),
					L"GetModuleStatus must compute originalPath as m_unattachedOriginalLock.load(...) || !impl || impl->unattachedOriginalLock.load(...) || impl->pipelineSlots.OriginalPathway()");
				const size_t gatePos = methodBody.find("if (impl && !originalPath) {", hoistPos);
				Assert::IsTrue(gatePos != std::string::npos && gatePos > initEnd,
					L"GetModuleStatus must gate VP-V module status lines on if (impl && !originalPath) {");
				const std::string betweenInitAndGate = methodBody.substr(initEnd + 1, gatePos - (initEnd + 1));
				// Verify originalPath remains in the exact same block scope (balanced nested blocks such as
				// if (!originalPath) { ... } are allowed; exiting originalPath's scope via '}' or leaving
				// an unclosed '{' before gatePos is not).
				int relDepth = 0;
				bool scopeExitedBeforeGate = false;
				for (size_t i = 0; i < betweenInitAndGate.size(); ++i)
				{
					const size_t litEnd = skipQuotedLiteral(betweenInitAndGate, i);
					if (litEnd != std::string::npos)
					{
						i = litEnd;
						continue;
					}
					if (betweenInitAndGate[i] == '{')
						++relDepth;
					else if (betweenInitAndGate[i] == '}')
					{
						--relDepth;
						if (relDepth < 0)
						{
							scopeExitedBeforeGate = true;
							break;
						}
					}
				}
				Assert::IsTrue(!scopeExitedBeforeGate && relDepth == 0,
					L"GetModuleStatus must not exit originalPath's scope with '}' or leave an unclosed '{' before if (impl && !originalPath)");
				// Verify originalPath is not re-declared, shadowed, assigned, address-taken, or cast between initEnd and gatePos.
				auto isAssignOrIncAt = [&](const std::string& src, size_t pos) -> bool {
					if (pos >= src.size())
						return false;
					const char ch = src[pos];
					if (ch == '=')
						return pos + 1 >= src.size() || src[pos + 1] != '=';
					if ((ch == '&' || ch == '|' || ch == '^' || ch == '+' || ch == '-' ||
						ch == '*' || ch == '/' || ch == '%') &&
						pos + 1 < src.size() && src[pos + 1] == '=')
						return true;
					if ((ch == '<' || ch == '>') && pos + 2 < src.size() &&
						src[pos + 1] == ch && src[pos + 2] == '=')
						return true;
					if ((ch == '+' || ch == '-') && pos + 1 < src.size() && src[pos + 1] == ch)
						return true;
					return false;
				};
				auto isParenBeforeGroupingExpr = [&](const std::string& src, size_t openParenIdx) -> bool {
					size_t q = openParenIdx;
					while (q > 0 && isAsciiSpace(src[q - 1]))
						--q;
					if (q == 0 || !isIdentChar(src[q - 1]))
						return true;
					const size_t tokEnd = q;
					while (q > 0 && isIdentChar(src[q - 1]))
						--q;
					const std::string tok = src.substr(q, tokEnd - q);
					return tok == "return" || tok == "else" || tok == "do" || tok == "case" || tok == "throw";
				};
				auto isTypeCastExpr = [&](const std::string& src, size_t openPos, size_t closePos, bool requirePtrOrRef) -> bool {
					if (openPos >= closePos || closePos >= src.size() || src[openPos] != '(' || src[closePos] != ')')
						return false;
					if (!isParenBeforeGroupingExpr(src, openPos))
						return false;
					bool sawIdent = false;
					bool lastWasPtrOrRef = false;
					size_t idx = openPos + 1;
					while (idx < closePos)
					{
						if (isAsciiSpace(src[idx]))
						{
							++idx;
							continue;
						}
						const char tc = src[idx];
						if ((tc >= 'a' && tc <= 'z') || (tc >= 'A' && tc <= 'Z') || tc == '_')
						{
							const size_t tStart = idx;
							while (idx < closePos && isIdentChar(src[idx]))
								++idx;
							const std::string tok = src.substr(tStart, idx - tStart);
							if (tok == "decltype")
							{
								while (idx < closePos && isAsciiSpace(src[idx]))
									++idx;
								if (idx >= closePos || src[idx] != '(')
									return false;
								int dp = 0;
								while (idx < closePos)
								{
									const size_t litEnd = skipQuotedLiteral(src, idx);
									if (litEnd != std::string::npos)
									{
										idx = litEnd + 1;
										continue;
									}
									if (src[idx] == '(') ++dp;
									else if (src[idx] == ')' && --dp == 0) { ++idx; break; }
									++idx;
								}
								if (dp != 0)
									return false;
								sawIdent = true;
								lastWasPtrOrRef = false;
								continue;
							}
							sawIdent = true;
							if (tok != "const" && tok != "volatile")
								lastWasPtrOrRef = false;
							continue;
						}
						if (tc == ':' && idx + 1 < closePos && src[idx + 1] == ':')
						{
							idx += 2;
							continue;
						}
						if (tc == '*')
						{
							lastWasPtrOrRef = true;
							++idx;
							continue;
						}
						if (tc == '&' && (idx + 1 >= closePos || src[idx + 1] != '&'))
						{
							lastWasPtrOrRef = true;
							++idx;
							continue;
						}
						if (tc == '<')
						{
							int aDepth = 0;
							int ap = 0;
							while (idx < closePos)
							{
								const size_t litEnd = skipQuotedLiteral(src, idx);
								if (litEnd != std::string::npos)
								{
									idx = litEnd + 1;
									continue;
								}
								const char ac = src[idx];
								if (ac == '(') ++ap;
								else if (ac == ')' && ap > 0) --ap;
								else if (ap == 0)
								{
									if (aDepth == 1 && idx + 1 < closePos &&
										((ac == '&' && src[idx + 1] == '&') || (ac == '|' && src[idx + 1] == '|')))
										return false;
									if (ac == '<') ++aDepth;
									else if (ac == '>' && --aDepth == 0) { ++idx; break; }
								}
								++idx;
							}
							if (aDepth != 0)
								return false;
							sawIdent = true;
							lastWasPtrOrRef = false;
							continue;
						}
						return false;
					}
					return sawIdent && (!requirePtrOrRef || lastWasPtrOrRef);
				};
				auto hasCStylePtrOrRefCast = [&](const std::string& src) -> bool {
					for (size_t idx = 0; idx < src.size(); ++idx)
					{
						const size_t litEnd = skipQuotedLiteral(src, idx);
						if (litEnd != std::string::npos)
						{
							idx = litEnd;
							continue;
						}
						if (src[idx] != '(' || !isParenBeforeGroupingExpr(src, idx))
							continue;
						int depth = 0;
						size_t closePos = std::string::npos;
						for (size_t scan = idx; scan < src.size(); ++scan)
						{
							const size_t innerLit = skipQuotedLiteral(src, scan);
							if (innerLit != std::string::npos)
							{
								scan = innerLit;
								continue;
							}
							if (src[scan] == '(') ++depth;
							else if (src[scan] == ')' && --depth == 0)
							{
								closePos = scan;
								break;
							}
						}
						if (closePos != std::string::npos && isTypeCastExpr(src, idx, closePos, true))
							return true;
					}
					return false;
				};
				auto findMatchingOpenParen = [&](const std::string& src, size_t closePos) -> size_t {
					std::vector<size_t> openStack;
					for (size_t idx = 0; idx <= closePos && idx < src.size(); ++idx)
					{
						const size_t litEnd = skipQuotedLiteral(src, idx);
						if (litEnd != std::string::npos)
						{
							idx = litEnd;
							continue;
						}
						if (src[idx] == '(')
							openStack.push_back(idx);
						else if (src[idx] == ')')
						{
							if (idx == closePos)
								return openStack.empty() ? std::string::npos : openStack.back();
							if (!openStack.empty())
								openStack.pop_back();
						}
					}
					return std::string::npos;
				};
				auto isUnaryAmpContext = [&](const std::string& src, size_t ampBefore) -> bool {
					if (ampBefore == 0)
						return true;
					const char bc = src[ampBefore - 1];
					if (bc == ')')
					{
						const size_t openPos = findMatchingOpenParen(src, ampBefore - 1);
						return openPos != std::string::npos && isTypeCastExpr(src, openPos, ampBefore - 1, false);
					}
					if (bc == ']')
						return false;
					if (isIdentChar(bc))
					{
						size_t tokStart = ampBefore;
						while (tokStart > 0 && isIdentChar(src[tokStart - 1]))
							--tokStart;
						const std::string tok = src.substr(tokStart, ampBefore - tokStart);
						return tok == "return" || tok == "else" || tok == "do" || tok == "case" || tok == "throw";
					}
					return true;
				};
				auto isCommaDeclBefore = [&](const std::string& src, size_t commaPos) -> bool {
					size_t stmtStart = 0;
					int ternaryDepth = 0;
					int pDepth = 0;
					int bDepth = 0;
					for (size_t idx = 0; idx < commaPos; ++idx)
					{
						const size_t litEnd = skipQuotedLiteral(src, idx);
						if (litEnd != std::string::npos)
						{
							idx = litEnd;
							continue;
						}
						const char sc = src[idx];
						if (sc == '(') ++pDepth;
						else if (sc == ')' && pDepth > 0) --pDepth;
						else if (sc == '[') ++bDepth;
						else if (sc == ']' && bDepth > 0) --bDepth;
						else if (pDepth == 0 && bDepth == 0)
						{
							if (sc == ';' || sc == '{' || sc == '}')
							{
								stmtStart = idx + 1;
								ternaryDepth = 0;
							}
							else if (sc == '?')
								++ternaryDepth;
							else if (sc == ':')
							{
								if (idx + 1 < src.size() && src[idx + 1] == ':')
									++idx;
								else if (ternaryDepth > 0)
									--ternaryDepth;
								else
									stmtStart = idx + 1;
							}
						}
					}
					size_t q = stmtStart;
					while (q < commaPos && isAsciiSpace(src[q]))
						++q;
					if (q + 1 < commaPos && src[q] == ':' && src[q + 1] == ':')
						q += 2;
					while (q < commaPos && isAsciiSpace(src[q]))
						++q;
					if (q >= commaPos || !((src[q] >= 'a' && src[q] <= 'z') || (src[q] >= 'A' && src[q] <= 'Z') || src[q] == '_'))
						return false;
					const size_t tokStart = q;
					while (q < commaPos && isIdentChar(src[q]))
						++q;
					const std::string firstTok = src.substr(tokStart, q - tokStart);
					const bool isExprLead =
						firstTok == "return" || firstTok == "throw" || firstTok == "delete" || firstTok == "new" ||
						firstTok == "sizeof" || firstTok == "alignof" || firstTok == "typeid" || firstTok == "if" ||
						firstTok == "else" || firstTok == "while" || firstTok == "for" || firstTok == "switch" ||
						firstTok == "do" || firstTok == "static_cast" || firstTok == "const_cast" ||
						firstTok == "reinterpret_cast" || firstTok == "dynamic_cast" ||
						firstTok == "true" || firstTok == "false" || firstTok == "nullptr";
					if (isExprLead)
						return false;
					const bool isDeclLead =
						firstTok == "bool" || firstTok == "char" || firstTok == "wchar_t" || firstTok == "char16_t" ||
						firstTok == "char32_t" || firstTok == "short" || firstTok == "int" || firstTok == "long" ||
						firstTok == "signed" || firstTok == "unsigned" || firstTok == "float" || firstTok == "double" ||
						firstTok == "void" || firstTok == "auto" || firstTok == "const" || firstTok == "volatile" ||
						firstTok == "static" || firstTok == "register" || firstTok == "mutable" ||
						firstTok == "thread_local" || firstTok == "extern" || firstTok == "inline" ||
						firstTok == "constexpr" || firstTok == "struct" || firstTok == "class" ||
						firstTok == "enum" || firstTok == "union" || firstTok == "typename" || firstTok == "decltype";
					if (isDeclLead)
						return true;
					for (;;)
					{
						while (q < commaPos && isAsciiSpace(src[q]))
							++q;
						if (q + 1 < commaPos && src[q] == ':' && src[q + 1] == ':')
						{
							q += 2;
							while (q < commaPos && isAsciiSpace(src[q]))
								++q;
							if (q >= commaPos || !isIdentChar(src[q]))
								return false;
							while (q < commaPos && isIdentChar(src[q]))
								++q;
							continue;
						}
						if (q < commaPos && src[q] == '<')
						{
							int aDepth = 0;
							int ap = 0;
							size_t scan = q;
							while (scan < commaPos)
							{
								const size_t litEnd = skipQuotedLiteral(src, scan);
								if (litEnd != std::string::npos)
								{
									scan = litEnd + 1;
									continue;
								}
								const char ac = src[scan];
								if (ac == '(') ++ap;
								else if (ac == ')' && ap > 0) --ap;
								else if (ap == 0)
								{
									if (aDepth == 1 && scan + 1 < commaPos &&
										((ac == '&' && src[scan + 1] == '&') || (ac == '|' && src[scan + 1] == '|')))
										return false;
									if (ac == '<') ++aDepth;
									else if (ac == '>' && --aDepth == 0) { ++scan; break; }
								}
								++scan;
							}
							if (aDepth != 0)
								return false;
							q = scan;
							continue;
						}
						break;
					}
					while (q < commaPos && isAsciiSpace(src[q]))
						++q;
					if (q >= commaPos)
						return false;
					const char afterType = src[q];
					if (isIdentChar(afterType) || afterType == '*')
						return true;
					if (afterType == '&' && (q + 1 >= commaPos || src[q + 1] != '&'))
					{
						for (size_t scan = q + 1; scan < commaPos; ++scan)
						{
							const size_t litEnd = skipQuotedLiteral(src, scan);
							if (litEnd != std::string::npos)
							{
								scan = litEnd;
								continue;
							}
							if (src[scan] == '=' || src[scan] == '{' || src[scan] == '(')
								return true;
						}
					}
					return false;
				};
				bool originalPathMutatedOrShadowed =
					countIdentOutsideLiterals(betweenInitAndGate, "const_cast") > 0 ||
					countIdentOutsideLiterals(betweenInitAndGate, "reinterpret_cast") > 0 ||
					countIdentOutsideLiterals(betweenInitAndGate, "addressof") > 0 ||
					hasCStylePtrOrRefCast(betweenInitAndGate);
				const char* opIdent = "originalPath";
				const size_t opIdentLen = std::strlen(opIdent);
				for (size_t i = 0; !originalPathMutatedOrShadowed && i < betweenInitAndGate.size(); ++i)
				{
					const size_t litEnd = skipQuotedLiteral(betweenInitAndGate, i);
					if (litEnd != std::string::npos)
					{
						i = litEnd;
						continue;
					}
					if (i > 0 && isIdentChar(betweenInitAndGate[i - 1]))
						continue;
					if (opIdentLen > betweenInitAndGate.size() - i)
						break;
					if (betweenInitAndGate.compare(i, opIdentLen, opIdent) != 0)
						continue;
					const size_t endPos = i + opIdentLen;
					if (endPos < betweenInitAndGate.size() && isIdentChar(betweenInitAndGate[endPos]))
						continue;
					size_t prev = i;
					while (prev > 0 && isAsciiSpace(betweenInitAndGate[prev - 1]))
						--prev;
					size_t next = endPos;
					while (next < betweenInitAndGate.size() && isAsciiSpace(betweenInitAndGate[next]))
						++next;
					// Only unwrap trailing ')' when its matching '(' directly groups originalPath
					// (not an enclosing if/while/for/switch condition or function call argument list).
					size_t wrapLeft = prev;
					size_t wrapRight = next;
					while (wrapLeft > 0 && wrapRight < betweenInitAndGate.size())
					{
						if (betweenInitAndGate[wrapLeft - 1] != '(' || betweenInitAndGate[wrapRight] != ')')
							break;
						if (!isParenBeforeGroupingExpr(betweenInitAndGate, wrapLeft - 1))
							break;
						--wrapLeft;
						while (wrapLeft > 0 && isAsciiSpace(betweenInitAndGate[wrapLeft - 1]))
							--wrapLeft;
						++wrapRight;
						while (wrapRight < betweenInitAndGate.size() && isAsciiSpace(betweenInitAndGate[wrapRight]))
							++wrapRight;
					}
					const size_t afterParen = wrapRight;
					const bool prefixIncDec = prev >= 2 &&
						((betweenInitAndGate[prev - 2] == '+' && betweenInitAndGate[prev - 1] == '+') ||
							(betweenInitAndGate[prev - 2] == '-' && betweenInitAndGate[prev - 1] == '-'));
					const bool prevIsIdent = prev > 0 && isIdentChar(betweenInitAndGate[prev - 1]);
					const bool nextIsInitOrBrace = next < betweenInitAndGate.size() &&
						(betweenInitAndGate[next] == '{' || betweenInitAndGate[next] == '(');
					const bool declBeforeSemi = prev > 0 &&
						next < betweenInitAndGate.size() && betweenInitAndGate[next] == ';' &&
						(betweenInitAndGate[prev - 1] == '*' || betweenInitAndGate[prev - 1] == '>' ||
							(betweenInitAndGate[prev - 1] == ',' && isCommaDeclBefore(betweenInitAndGate, prev - 1)));
					bool inAddressOrCast = false;
					size_t beforeOp = prev;
					for (;;)
					{
						while (beforeOp > 0 && isAsciiSpace(betweenInitAndGate[beforeOp - 1]))
							--beforeOp;
						if (beforeOp > 0 && betweenInitAndGate[beforeOp - 1] == '(')
						{
							--beforeOp;
							continue;
						}
						if (beforeOp > 0 && betweenInitAndGate[beforeOp - 1] == '&' &&
							!(beforeOp >= 2 && betweenInitAndGate[beforeOp - 2] == '&'))
						{
							size_t ampBefore = beforeOp - 1;
							while (ampBefore > 0 && isAsciiSpace(betweenInitAndGate[ampBefore - 1]))
								--ampBefore;
							if (isUnaryAmpContext(betweenInitAndGate, ampBefore))
								inAddressOrCast = true;
							break;
						}
						break;
					}
					if (prefixIncDec || prevIsIdent || nextIsInitOrBrace || declBeforeSemi || inAddressOrCast ||
						isAssignOrIncAt(betweenInitAndGate, next) ||
						isAssignOrIncAt(betweenInitAndGate, afterParen))
					{
						originalPathMutatedOrShadowed = true;
						break;
					}
					i = endPos - 1;
				}
				Assert::IsFalse(originalPathMutatedOrShadowed,
					L"GetModuleStatus must not re-declare, shadow, or assign originalPath between its initializer and if (impl && !originalPath)");
				const size_t blockOpen = methodBody.find('{', gatePos);
				const size_t blockEnd = findMatchingBrace(methodBody, blockOpen);
				Assert::IsTrue(blockEnd != std::string::npos && blockEnd > gatePos,
					L"GetModuleStatus OriginalPathway guard block must close");
				const std::string guardedBlock = methodBody.substr(gatePos, blockEnd - gatePos + 1);
				const size_t appearanceInGuarded = countCallOutsideLiterals(guardedBlock, "lines.appearance.Set");
				const size_t btbWtwInGuarded = countCallOutsideLiterals(guardedBlock, "lines.btbWtw.Set");
				const size_t btbWtwInMethod = countCallOutsideLiterals(methodBody, "lines.btbWtw.Set");
				Assert::IsTrue(
					appearanceInGuarded > 0 && btbWtwInGuarded > 0,
					L"GetModuleStatus must gate lines.btbWtw on !originalPath matching lines.appearance");
				Assert::AreEqual(btbWtwInGuarded, btbWtwInMethod,
					L"GetModuleStatus must not call lines.btbWtw.Set( outside the !originalPath guarded block");
				const size_t btbWtwIdentInGuarded = countIdentOutsideLiterals(guardedBlock, "btbWtw");
				const size_t btbWtwIdentInMethod = countIdentOutsideLiterals(methodBody, "btbWtw");
				Assert::AreEqual(btbWtwIdentInGuarded, btbWtwIdentInMethod,
					L"GetModuleStatus must not reference btbWtw outside the !originalPath guarded block");

				// Negative controls: without the !OriginalPathway() gate, a paused switch leaks stale VP-V text
				// and a cold Original start leaks an empty btb_wtw= wire entry.
				const std::string stale = stage.StatusShown(&timers);
				Assert::IsFalse(stale.empty(), L"negative control: stage retains VP-V status when paused without a new frame");
				VpStatusText::RendererLines<char> unguardedPaused;
				unguardedPaused.btbWtw.Set(true, stale);
				const std::string unguardedWire = VpStatusText::ComposeRendererModule(unguardedPaused);
				Assert::IsTrue(unguardedWire.find("btb_wtw=kept") != std::string::npos,
					L"negative control: unguarded paused switch leaks stale btb_wtw onto Original");
				const VpStatusText::RendererLines<char> unguardedParsed = VpStatusText::ReadRendererModule(unguardedWire);
				Assert::IsTrue(unguardedParsed.btbWtw.known,
					L"positive control: unguarded paused wire parses btbWtw as known");
				VpStatusText::CtrlILines<char> unguardedCtrlI;
				unguardedCtrlI.btbWtw = unguardedParsed.btbWtw.text;
				const VpStatusText::CtrlIRows<char> unguardedRows = VpStatusText::BuildCtrlIRows(unguardedCtrlI);
				bool sawBtbWtwRow = false;
				for (const auto& row : unguardedRows.afterShaders)
					if (row.label == "BTB/WTW:")
						sawBtbWtwRow = true;
				Assert::IsTrue(sawBtbWtwRow,
					L"positive control: BuildCtrlIRows emits a BTB/WTW: row when unguardedPaused leaks stale status");
				VpStatusText::RendererLines<char> unguardedCold;
				unguardedCold.btbWtw.Set(true, "");
				Assert::AreEqual(std::string("btb_wtw="), VpStatusText::ComposeRendererModule(unguardedCold),
					L"negative control: unguarded cold Original emits empty btb_wtw= wire key");

				// Guarded Original pathway (!OriginalPathway() is false): lines.btbWtw stays unknown -> absent on wire & Ctrl+I.
				VpStatusText::RendererLines<char> guardedOriginal;
				const std::string wire = VpStatusText::ComposeRendererModule(guardedOriginal);
				Assert::IsTrue(wire.find("btb_wtw") == std::string::npos,
					L"guarded Original pathway must omit btb_wtw completely from the status wire");
				const VpStatusText::RendererLines<char> parsed = VpStatusText::ReadRendererModule(wire);
				Assert::IsFalse(parsed.btbWtw.known);
				VpStatusText::CtrlILines<char> ctrlI;
				ctrlI.btbWtw = parsed.btbWtw.text;
				const VpStatusText::CtrlIRows<char> rows = VpStatusText::BuildCtrlIRows(ctrlI);
				for (const auto& row : rows.afterShaders)
					Assert::IsTrue(row.label != "BTB/WTW:", L"Original pathway must not display a BTB/WTW Ctrl+I row");
			}

			ExtendedRangeStage::Stage hdr;
			hdr.StatusShown(&timers);
			source = space(PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ);
			hooks.clear();
			ExtendedRangeStage::Frame narrow = f;
			narrow.moreCases = false;
			hdr.Prepare(narrow, source, target, hooks);
			const std::string notNeeded = hdr.StatusShown(&timers);
			// F53: HDR/DV -> SDR is explicitly labelled "not kept in this build (HDR/DV to SDR): ".
			Assert::IsTrue(notNeeded.rfind("not kept in this build (HDR/DV to SDR): ", 0) == 0, std::wstring(notNeeded.begin(), notNeeded.end()).c_str());

			ExtendedRangeStage::Stage original;
			original.StatusShown(&timers);
			ExtendedRangeStage::Frame off = f;
			off.preserve = false;   // ApplyOriginal: the Original pathway's internal off
			off.slotRuns = false;
			source = space(PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA24);
			hooks.clear();
			original.Prepare(off, source, target, hooks);
			Assert::IsTrue(original.StatusShown(&timers).empty(), L"Original pathway: no BTB/WTW line");
		}

		// Stage 10: when preserve_extended_range is active, and why not.
		TEST_METHOD(ExtendedRangeDecision)
		{
			using namespace ExtendedRange;
			auto space = [](enum pl_color_primaries p, enum pl_color_transfer t)
			{
				pl_color_space c{};
				c.primaries = p;
				c.transfer = t;
				return c;
			};
			const pl_color_space source = space(PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA22);
			const pl_color_space p3 = space(PL_COLOR_PRIM_DISPLAY_P3, PL_COLOR_TRC_GAMMA24);
			Assert::IsTrue(Decide(false, source, p3, false).reason == Reason::Off);
			const Decision on = Decide(true, source, p3, false);
			Assert::IsTrue(on.Active());
			Assert::IsTrue(on.convertGamma && on.convertPrimaries);
			Assert::AreEqual(2.2f, on.sourceGamma);
			Assert::AreEqual(2.4f, on.outputGamma);
			// White stays white: each row of the BT.709 -> P3 matrix sums to 1.
			for (int row = 0; row < 3; ++row)
				Assert::AreEqual(1.0, static_cast<double>(on.matrix[row] + on.matrix[3 + row] + on.matrix[6 + row]), 1e-5);
			Assert::IsTrue(on.matrix[0] < 1.0f && on.matrix[0] > 0.7f);   // red: 0.8225
			const Decision same = Decide(true, source, space(PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA22), false);
			Assert::IsTrue(same.Active() && !same.convertGamma && !same.convertPrimaries);
			Assert::IsTrue(Decide(true, space(PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_GAMMA22),
				space(PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_GAMMA24), false).Active());
			Assert::IsTrue(Decide(true, space(PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ), p3, false).reason == Reason::HdrSource);
			Assert::IsTrue(Decide(true, source, space(PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ), false).reason == Reason::HdrOutput);
			Assert::IsTrue(Decide(true, source, p3, true).reason == Reason::CalibrationLut);
			// The Stage 10 eligibility (the audit 2026-10-16 extensions off) ...
			const ExtendedRange::Settings stage10{ false, false, false, false };
			Assert::IsTrue(Decide(true, stage10, space(PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_BT_1886), p3, nullptr, PL_LUT_UNKNOWN).reason == Reason::SourceTransfer);
			Assert::IsTrue(Decide(true, stage10, source, space(PL_COLOR_PRIM_DISPLAY_P3, PL_COLOR_TRC_SRGB), nullptr, PL_LUT_UNKNOWN).reason == Reason::OutputTransfer);
			Assert::IsTrue(Decide(true, stage10, space(PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_GAMMA22), p3, nullptr, PL_LUT_UNKNOWN).reason == Reason::SourcePrimaries);
			Assert::IsTrue(Decide(true, stage10, source, space(PL_COLOR_PRIM_DCI_P3, PL_COLOR_TRC_GAMMA24), nullptr, PL_LUT_UNKNOWN).reason == Reason::OutputPrimaries);
			// ... and with them (the default): all four carried.
			Assert::IsTrue(Decide(true, space(PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_BT_1886), p3, false).Active());
			Assert::IsTrue(Decide(true, source, space(PL_COLOR_PRIM_DISPLAY_P3, PL_COLOR_TRC_SRGB), false).Active());
			Assert::IsTrue(Decide(true, space(PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_GAMMA22), p3, false).Active());
			Assert::IsTrue(Decide(true, source, space(PL_COLOR_PRIM_DCI_P3, PL_COLOR_TRC_GAMMA24), false).Active());
			// Prepare: nothing for an inactive decision; for an active one the
			// source is declared in the output's space, the restore goes first
			// (first at SCALED) and the carry last (last at RGB, after NLS).
			Hooks hooks;
			std::vector<const pl_hook*> list = { nullptr };
			pl_color_space declared = source;
			Prepare(Decide(false, source, p3, false), hooks, declared, p3, list);
			Assert::AreEqual(size_t(1), list.size());
			Assert::IsTrue(declared.primaries == PL_COLOR_PRIM_BT_709);
			Prepare(on, hooks, declared, p3, list);
			Assert::AreEqual(size_t(3), list.size());
			Assert::IsTrue(list[0] == hooks.Restore(true) && list[2] == hooks.Carry());
			Assert::IsTrue(hooks.Carry()->stages == PL_HOOK_RGB && hooks.Restore()->stages == PL_HOOK_SCALED);
			Assert::IsTrue(declared.primaries == PL_COLOR_PRIM_DISPLAY_P3 && declared.transfer == PL_COLOR_TRC_GAMMA24);
			Assert::IsTrue(hooks.Owns(hooks.Carry()->signature) && !hooks.Owns(1));
		}

		// Stage 10 (probe tables, docs/VP-btb-wtw-investigation.md): BTB and
		// WTW greys survive 1:1, sigmoid upscaling and linear-light
		// downscaling with the switch on; off is libplacebo's own path.
		TEST_METHOD(ExtendedRangeKeepsBtbAndWtwThroughScaling)
		{
			using namespace ExtendedRangeGpuProbe;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create());
			std::string log;
			fixture.CaptureLog(&log);
			const std::vector<int> codes = { 4, 16, 40, 64, 100, 502, 900, 940, 980, 1019 };
			const Planes greys = Greys(codes);
			std::string report;
			auto run = [&](const char* name, Case c)
			{
				const Result r = Render(fixture.Gpu(), fixture.Renderer(), greys, c);
				Assert::IsTrue(r.ok, ToWide(std::string(name) + ": " + r.error).c_str());
				report += std::string(name) + ": " + Join(Columns(r, static_cast<int>(codes.size()), c.scale)) + "\n";
				return r;
			};
			{
				Case offUp;
				offUp.on = false;
				offUp.scale = 1.5;
				const auto offUpCodes = Columns(run("off up 1.5", offUp), static_cast<int>(codes.size()), offUp.scale);
				Assert::AreEqual(codes.size(), offUpCodes.size());
				Assert::IsTrue(offUpCodes.front() >= 63 && offUpCodes.back() <= 941 && std::abs(offUpCodes[5] - 502) <= 2,
					ToWide("off up 1.5 negative control must clip BTB/WTW to studio range\n" + report).c_str());
			}
			for (double scale : { 1.0, 1.5, 0.5 })
				for (bool owner : { false, true })
				{
					if (owner && scale != 1.5) continue;
					Case c;
					c.scale = scale;
					c.ownerScaling = owner;
					const Result r = run(owner ? "on up 1.5 ewa_lanczossharp" : scale == 1.0 ? "on 1:1" : scale > 1.0 ? "on up 1.5" : "on down 0.5", c);
					Assert::IsTrue(r.decision.Active() && r.restores > 0, ToWide("the hooks did not run\n" + report).c_str());
					for (size_t i = 0; i < codes.size(); ++i)
					{
						const int x = static_cast<int>((i * 32 + 16) * scale);
						for (int ch = 0; ch < 3; ++ch)
							Assert::IsTrue(std::abs(r.Channel(x, r.height / 2, ch) - codes[i]) <= 1,
								ToWide("709->P3 grey " + std::to_string(codes[i]) + " not kept\n" + report).c_str());
					}
				}
			for (double scale : { 1.0, 1.5 })
			{
				Case c;
				c.scale = scale;
				c.outputTransfer = PL_COLOR_TRC_GAMMA24;
				const auto got = Columns(run(scale == 1.0 ? "on 2.2->2.4 1:1" : "on 2.2->2.4 up 1.5", c),
					static_cast<int>(codes.size()), scale);
				for (size_t i = 0; i < codes.size(); ++i)
				{
					const int ideal = Ideal(codes[i], 2.2, 2.4);
					Assert::IsTrue(ideal < 4 ? got[i] <= 4 : std::abs(got[i] - ideal) <= 1,
						ToWide("2.2->2.4 grey " + std::to_string(codes[i]) + " expected " + std::to_string(ideal) + "\n" + report).c_str());
				}
			}
			// Audit stage10-6d: a user MAIN shader that writes alpha 1 must not
			// change the picture. Since 10b alpha carries nothing: every code,
			// below black and above white included, is kept.
			{
				// A hook at the RGB stage after the carry that writes alpha 1,
				// as a user shader returning vec4(rgb, 1.0) would.
				pl_hook writer{};
				writer.stages = PL_HOOK_RGB;
				writer.input = PL_HOOK_SIG_COLOR;
				writer.hook = [](void*, const pl_hook_params* hp)
				{
					pl_custom_shader custom{};
					custom.description = "test: user shader writing alpha";
					custom.input = PL_SHADER_SIG_COLOR;
					custom.output = PL_SHADER_SIG_COLOR;
					custom.body = "color.a = 1.0;\n";
					pl_hook_res res{};
					res.failed = !pl_shader_custom(hp->sh, &custom);
					res.output = PL_HOOK_SIG_COLOR;
					res.sh = hp->sh;
					res.repr = hp->repr;
					res.color = hp->color;
					res.components = 4;
					res.rect = hp->rect;
					return res;
				};
				Case c;
				c.extraHook = &writer;
				const auto got = Columns(run("on 1:1, alpha-writing hook", c), static_cast<int>(codes.size()), 1.0);
				for (size_t i = 0; i < codes.size(); ++i)
					Assert::IsTrue(std::abs(got[i] - codes[i]) <= 2, ToWide("alpha writer changed the picture\n" + report).c_str());
			}
			fixture.CaptureLog(nullptr);
			Logger::WriteMessage(report.c_str());
			AssertCleanLibplaceboLog(log);
		}

		// Stage 10: in-range content is scaled as without the switch (planner:
		// max 1 code, mean <= 0.03 at up 1.5 and down 0.5; 10a measured <= 0.01.
		// 10b: max 1 code kept, mean up to 0.083 measured - libplacebo stores the
		// scaled picture in its half-float texture before the texture-form
		// restore, about 1/4 code; accepted by the planner 2026-10-12),
		// also with a gamma change, and in-gamut BT.709 colours come out as
		// libplacebo's own conversion. With ewa_lanczossharp the polar
		// sampler's four-channel path rounds differently (max 1 code, mean
		// 0.034 measured): bounded at 0.05.
		TEST_METHOD(ExtendedRangeKeepsTodaysScalingAndColours)
		{
			using namespace ExtendedRangeGpuProbe;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create());
			std::string report;
			const Planes edges = Edges();
			auto compare = [&](const char* name, Case c)
			{
				Case off = c;
				off.on = false;
				const Result a = Render(fixture.Gpu(), fixture.Renderer(), edges, off);
				const Result b = Render(fixture.Gpu(), fixture.Renderer(), edges, c);
				Assert::IsTrue(a.ok && b.ok, ToWide(std::string(name) + ": render failed").c_str());
				const Difference d = Compare(a, b);
				char line[160];
				std::snprintf(line, sizeof(line), "%s: max %d, mean %.4f\n", name, d.max, d.mean);
				report += line;
				return d;
			};
			bool fail = false;
			for (enum pl_color_primaries prim : { PL_COLOR_PRIM_BT_709, PL_COLOR_PRIM_DISPLAY_P3 })
			for (double scale : { 1.5, 0.5, 0.75 })
			{
				Case c;
				c.scale = scale;
				c.outputPrimaries = prim;
				const Difference d = compare((std::string(prim == PL_COLOR_PRIM_BT_709 ? "709 " : "P3 ") +
					(scale == 1.5 ? "edges up 1.5" : scale == 0.5 ? "edges down 0.5" : "edges down 0.75")).c_str(), c);
				fail |= !(d.max <= 1 && d.mean <= 0.1);   // 10b: see the note above
			}
			{
				Case c;
				c.scale = 1.5;
				c.ownerScaling = true;
				const Difference d = compare("edges up 1.5 ewa_lanczossharp", c);
				fail |= !(d.max <= 1 && d.mean <= 0.1);   // 10b: see the note above
			}
			// A gamma change: the carry re-encodes to the output gamma, so
			// libplacebo's linear light is the same as without the switch.
			for (double scale : { 1.5, 0.5 })
			{
				Case c;
				c.scale = scale;
				c.outputTransfer = PL_COLOR_TRC_GAMMA24;
				const Difference d = compare(scale == 1.5 ? "edges up 1.5, 2.2->2.4" : "edges down 0.5, 2.2->2.4", c);
				fail |= !(d.max <= 1 && d.mean <= 0.1);   // 10b: see the note above
			}
			// In-gamut BT.709 colours, 1:1 into P3 with a gamma change.
			const std::vector<Patch> patches = { { 502, 512, 512 }, { 560, 440, 600 }, { 400, 450, 700 },
				{ 600, 350, 450 }, { 300, 700, 480 }, { 700, 560, 380 }, { 250, 560, 560 } };
			const Planes colours = Patches(patches);
			for (enum pl_color_transfer output : { PL_COLOR_TRC_GAMMA22, PL_COLOR_TRC_GAMMA24 })
			{
				Case c;
				c.outputTransfer = output;
				Case off = c;
				off.on = false;
				const Result a = Render(fixture.Gpu(), fixture.Renderer(), colours, off);
				const Result b = Render(fixture.Gpu(), fixture.Renderer(), colours, c);
				Assert::IsTrue(a.ok && b.ok);
				int worst = 0;
				for (size_t i = 0; i < patches.size(); ++i)
				{
					const int x = static_cast<int>(i * 32 + 16), y = a.height / 2;
					report += "colour " + std::to_string(i) + (output == PL_COLOR_TRC_GAMMA22 ? " 2.2" : " 2.4") + ": off ";
					for (int ch = 0; ch < 3; ++ch) report += std::to_string(a.Channel(x, y, ch)) + (ch < 2 ? "," : "");
					report += " on ";
					for (int ch = 0; ch < 3; ++ch)
					{
						report += std::to_string(b.Channel(x, y, ch)) + (ch < 2 ? "," : "");
						worst = std::max(worst, std::abs(a.Channel(x, y, ch) - b.Channel(x, y, ch)));
					}
					report += "\n";
				}
				fail |= worst > 2;
			}
			Assert::IsFalse(fail, ToWide(report).c_str());
			Logger::WriteMessage(report.c_str());
		}

		// Delta 5 (D5-3): the match tolerance means the same for full-range
		// sources. B is A moved by (8, 4) (whole pixels at the matcher's half
		// resolution, so no interpolation error) with every luma sample 3.2 8-bit codes
		// brighter: over the default tolerance (3 codes) as limited-range codes,
		// within it as full-range luma (3.2 x 219 / 255 = 2.75
		// limited-equivalent codes).
		// Stage 10: the first frame with the carry after frames without it is
		// right (scaling, light domain, Mitchell). After the SSIM user shader
		// too: AdaptiveDownscaleBlendsEdgesTextureAndGrain.
		TEST_METHOD(ExtendedRangeFirstFrameAfterOtherFrames)
		{
			using namespace ExtendedRangeGpuProbe;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create());
			pl_gpu gpu = fixture.Gpu();
			const std::vector<int> codes = { 4, 16, 40, 64, 100, 502, 900, 940, 980, 1019 };
			std::string report;
			auto run = [&](const char* name, Case c)
			{
				const Result r = Render(gpu, fixture.Renderer(), Greys(codes, 64), c);
				Assert::IsTrue(r.ok);
				const auto got = Columns(r, static_cast<int>(codes.size()), c.scale, 64);
				report += std::string(name) + ": " + Join(got) + "\n";
				return got;
			};
			Case off;
			off.on = false;
			off.scale = 0.5;
			Case on;
			on.scale = 0.5;
			run("off down", off);
			const auto first1 = run("on down (1st)", on);
			run("on down (2nd)", on);
			Case offUp = off;
			offUp.scale = 1.5;
			run("off up", offUp);
			const auto first2 = run("on down after off up", on);
			Case gammaOff = off;
			gammaOff.linear = false;
			run("off down, gamma light", gammaOff);
			const auto first3 = run("on down after gamma light", on);
			Case mitchellOff = off;
			mitchellOff.mitchell = true;
			run("off down, mitchell", mitchellOff);
			Case mitchellOn = on;
			mitchellOn.mitchell = true;
			const auto first4 = run("on down mitchell after off mitchell", mitchellOn);
			Logger::WriteMessage(report.c_str());
			const std::vector<std::pair<const char*, std::vector<int>>> checked = {
				{ "on down (1st)", first1 },
				{ "on down after off up", first2 },
				{ "on down after gamma light", first3 },
				{ "on down mitchell after off mitchell", first4 },
			};
			for (const auto& entry : checked)
			{
				Assert::AreEqual(codes.size(), entry.second.size(),
					ExtendedRangeGpuProbe::ToWide(std::string(entry.first) + " column count\n" + report).c_str());
				for (size_t i = 0; i < codes.size(); ++i)
					Assert::IsTrue(std::abs(entry.second[i] - codes[i]) <= (i < 8 ? 0 : 1),
						ExtendedRangeGpuProbe::ToWide(std::string(entry.first) + " code[" + std::to_string(i) + (i < 8 ? "] exactly " : "] within 1 of ") +
							std::to_string(codes[i]) + " got " + std::to_string(entry.second[i]) + "\n" + report).c_str());
			}
		}

		TEST_METHOD(ExtendedRangeBt1886Carry)
		{
			using namespace ExtendedRangeGpuProbe;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create());
			std::string log, report;
			fixture.CaptureLog(&log);
			ErTransferCarry(fixture, PL_COLOR_TRC_BT_1886, { PL_COLOR_TRC_GAMMA24, PL_COLOR_TRC_BT_1886, PL_COLOR_TRC_GAMMA22 }, report);
			fixture.CaptureLog(nullptr);
			Logger::WriteMessage(report.c_str());
			AssertCleanLibplaceboLogExceptPreOutputBug(log);   // 7.360: texture PRE_OUTPUT hook note (repaired)
		}

		TEST_METHOD(ExtendedRangeSrgbCarry)
		{
			using namespace ExtendedRangeGpuProbe;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create());
			std::string log, report;
			fixture.CaptureLog(&log);
			ErTransferCarry(fixture, PL_COLOR_TRC_SRGB, { PL_COLOR_TRC_GAMMA22, PL_COLOR_TRC_SRGB, PL_COLOR_TRC_BT_1886 }, report);
			fixture.CaptureLog(nullptr);
			Logger::WriteMessage(report.c_str());
			AssertCleanLibplaceboLogExceptPreOutputBug(log);   // 7.360: texture PRE_OUTPUT hook note (repaired)
		}

		// 2: an SDR BT.2020 source on a BT.709 output keeps libplacebo's gamut
		// mapping: in-range saturated colours (out of BT.709's gamut) as
		// switch-off (<= 1 code per channel), greys incl. BTB/WTW kept (<= 1),
		// a WTW red above 940 and not below switch-off, a BTB blue below 64 and
		// not above switch-off; no SCALED restore, the late restore ran.
		TEST_METHOD(ExtendedRangeWideGamutLateRestore)
		{
			using namespace ExtendedRangeGpuProbe;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create());
			std::string log, report;
			fixture.CaptureLog(&log);
			const double kr = 0.2627, kb = 0.0593;
			const std::vector<Patch> patches = { ErPatch(0.1, 0.9, 0.1, kr, kb), ErPatch(0.9, 0.1, 0.1, kr, kb),
				ErPatch(0.1, 0.1, 0.9, kr, kb), ErPatch(0.6, 0.6, 0.6, kr, kb),
				ErPatch(1.06, 0.5, 0.5, kr, kb), ErPatch(0.5, 0.5, -0.06, kr, kb) };
			const Planes colours = Patches(patches);
			const Planes greys = Greys(ErCodes());
			for (double scale : { 1.0, 1.5 })
			{
				ErMoreCase m;
				m.c.sourcePrimaries = PL_COLOR_PRIM_BT_2020;
				m.c.outputPrimaries = PL_COLOR_PRIM_BT_709;
				m.c.scale = scale;
				m.bt2020Matrix = true;
				ErMoreCase off = m;
				off.c.on = false;
				const ErMoreResult on = ErRender(fixture.Gpu(), fixture.Renderer(), colours, m);
				const ErMoreResult ref = ErRender(fixture.Gpu(), fixture.Renderer(), colours, off);
				Assert::IsTrue(on.r.ok && ref.r.ok);
				const ExtendedRange::Decision& d = on.r.decision;
				Assert::IsTrue(d.Active() && d.libplaceboMapsPrimaries && d.LateRestore() && !d.ScaledRestore() && on.r.restores > 0,
					ToWide(ExtendedRange::Describe(d)).c_str());
				const int y = on.r.height / 2;
				for (size_t i = 0; i < patches.size(); ++i)
				{
					const int x = static_cast<int>((i * 32 + 16) * scale);
					report += "x" + std::to_string(scale) + " patch " + std::to_string(i) + ": on ";
					for (int ch = 0; ch < 3; ++ch) report += std::to_string(on.r.Channel(x, y, ch)) + (ch < 2 ? "," : "");
					report += " off ";
					for (int ch = 0; ch < 3; ++ch) report += std::to_string(ref.r.Channel(x, y, ch)) + (ch < 2 ? "," : "");
					report += "\n";
				}
				for (size_t i = 0; i < 4; ++i)
				{
					const int x = static_cast<int>((i * 32 + 16) * scale);
					for (int ch = 0; ch < 3; ++ch)
						Assert::IsTrue(std::abs(on.r.Channel(x, y, ch) - ref.r.Channel(x, y, ch)) <= 1,
							ToWide("in-range colour changed\n" + report).c_str());
				}
				const int xr = static_cast<int>((4 * 32 + 16) * scale), xb = static_cast<int>((5 * 32 + 16) * scale);
				Assert::IsTrue(on.r.Channel(xr, y, 0) > 940 && on.r.Channel(xr, y, 0) >= ref.r.Channel(xr, y, 0),
					ToWide("WTW red not restored\n" + report).c_str());
				Assert::IsTrue(on.r.Channel(xb, y, 2) < 64 && on.r.Channel(xb, y, 2) <= ref.r.Channel(xb, y, 2),
					ToWide("BTB blue not restored\n" + report).c_str());
				const ErMoreResult g = ErRender(fixture.Gpu(), fixture.Renderer(), greys, m);
				Assert::IsTrue(g.r.ok);
				const auto got = Columns(g.r, static_cast<int>(ErCodes().size()), scale);
				report += "greys x" + std::to_string(scale) + ": " + Join(got) + "\n";
				for (size_t i = 0; i < got.size(); ++i)
					Assert::IsTrue(std::abs(got[i] - ErCodes()[i]) <= 1, ToWide("grey not kept\n" + report).c_str());
				// Switch off: the old eligibility refuses this source.
				ErMoreCase old = m;
				old.settings.wideSourcePrimaries = false;
				Assert::IsTrue(ErRender(fixture.Gpu(), fixture.Renderer(), greys, old).r.decision.reason ==
					ExtendedRange::Reason::SourcePrimaries);
			}
			fixture.CaptureLog(nullptr);
			Logger::WriteMessage(report.c_str());
			AssertCleanLibplaceboLogExceptPreOutputBug(log);   // 7.360: texture PRE_OUTPUT hook note (repaired)
		}

		// 2: a contained gamut (BT.601 EBU SDR on a BT.2020 output; Display P3
		// is not contained for libplacebo: its red is ~0.0017 outside) converts in
		// the carry: greys incl. BTB/WTW kept (<= 1), in-range colours as
		// switch-off (<= 2, as the BT.709 -> P3 colours test).
		TEST_METHOD(ExtendedRangeContainedGamut)
		{
			using namespace ExtendedRangeGpuProbe;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create());
			std::string log, report;
			fixture.CaptureLog(&log);
			const std::vector<Patch> patches = { { 502, 512, 512 }, { 560, 440, 600 }, { 400, 450, 700 },
				{ 600, 350, 450 }, { 300, 700, 480 }, { 700, 560, 380 } };
			const Planes colours = Patches(patches);
			const Planes greys = Greys(ErCodes());
			for (double scale : { 1.0, 1.5 })
			{
				ErMoreCase m;
				m.c.sourcePrimaries = PL_COLOR_PRIM_BT_601_625;
				m.c.outputPrimaries = PL_COLOR_PRIM_BT_2020;
				m.c.scale = scale;
				ErMoreCase off = m;
				off.c.on = false;
				const ErMoreResult on = ErRender(fixture.Gpu(), fixture.Renderer(), colours, m);
				const ErMoreResult ref = ErRender(fixture.Gpu(), fixture.Renderer(), colours, off);
				Assert::IsTrue(on.r.ok && ref.r.ok);
				const ExtendedRange::Decision& d = on.r.decision;
				Assert::IsTrue(d.Active() && d.convertPrimaries && !d.libplaceboMapsPrimaries && d.ScaledRestore() && !d.LateRestore(),
					ToWide(ExtendedRange::Describe(d)).c_str());
				int worst = 0;
				const int y = on.r.height / 2;
				for (size_t i = 0; i < patches.size(); ++i)
					for (int ch = 0; ch < 3; ++ch)
					{
						const int x = static_cast<int>((i * 32 + 16) * scale);
						worst = std::max(worst, std::abs(on.r.Channel(x, y, ch) - ref.r.Channel(x, y, ch)));
					}
				report += "x" + std::to_string(scale) + ": colours worst " + std::to_string(worst) + "\n";
				Assert::IsTrue(worst <= 2, ToWide("in-range colours changed\n" + report).c_str());
				const ErMoreResult g = ErRender(fixture.Gpu(), fixture.Renderer(), greys, m);
				Assert::IsTrue(g.r.ok);
				const auto got = Columns(g.r, static_cast<int>(ErCodes().size()), scale);
				report += "greys: " + Join(got) + "\n";
				for (size_t i = 0; i < got.size(); ++i)
					Assert::IsTrue(std::abs(got[i] - ErCodes()[i]) <= 1, ToWide("grey not kept\n" + report).c_str());
			}
			fixture.CaptureLog(nullptr);
			Logger::WriteMessage(report.c_str());
			AssertCleanLibplaceboLogExceptPreOutputBug(log);   // 7.360: texture PRE_OUTPUT hook note (repaired)
		}

		// 3: a calibration LUT. Identity 17^3 LUT: the whole picture (BTB/WTW
		// greys) as without a LUT (max 1 code), in-range edges as switch-off
		// with the LUT (max 1, mean 0.1). Affine 17^3 LUT with cross-talk: every
		// grey channel (BTB/WTW included) = A v + t extrapolated (<= 1 code);
		// switch-off clamps there (logged). The SCALED and late restores ran.
		TEST_METHOD(ExtendedRangeLutLateRestore)
		{
			using namespace ExtendedRangeGpuProbe;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create());
			std::string log, report;
			fixture.CaptureLog(&log);
			ErLut identity;
			identity.Build(17, 0x4552494431370001ull);
			ErLut affine;
			const float a[3][3] = { { 0.90f, 0.05f, 0.01f }, { 0.03f, 0.92f, 0.02f }, { 0.02f, 0.04f, 0.88f } };
			const float t[3] = { 0.02f, 0.01f, 0.03f };
			std::memcpy(affine.a, a, sizeof(a));
			std::memcpy(affine.t, t, sizeof(t));
			affine.Build(17, 0x4552414631370001ull);
			const std::vector<int>& codes = ErCodes();
			const Planes greys = Greys(codes);
			const Planes edges = Edges();
			for (double scale : { 1.0, 1.5 })
			{
				ErMoreCase m;
				m.c.outputPrimaries = PL_COLOR_PRIM_BT_709;
				m.c.scale = scale;
				// Identity LUT vs no LUT, both on.
				ErMoreCase withLut = m;
				withLut.lut = &identity.lut;
				const ErMoreResult noLut = ErRender(fixture.Gpu(), fixture.Renderer(), greys, m);
				const ErMoreResult lut = ErRender(fixture.Gpu(), fixture.Renderer(), greys, withLut);
				Assert::IsTrue(noLut.r.ok && lut.r.ok);
				Assert::IsTrue(lut.r.decision.Active() && lut.r.decision.lut == &identity.lut &&
					lut.r.decision.LateRestore() && lut.r.decision.ScaledRestore() && lut.r.restores >= 2,
					ToWide(ExtendedRange::Describe(lut.r.decision)).c_str());
				const Difference d = Compare(noLut.r, lut.r);
				report += "identity LUT x" + std::to_string(scale) + ": " + Join(Columns(lut.r, static_cast<int>(codes.size()), scale)) +
					" (max " + std::to_string(d.max) + ")\n";
				Assert::IsTrue(d.max <= 1, ToWide("identity LUT changed the picture\n" + report).c_str());
				// GPU run 2026-10-16 (360): in-range pixels differed by max 1, mean
				// 0.39 up 1.5: before a texture PRE_OUTPUT hook libplacebo stores
				// the finished picture in its half-float texture (~1/2 code near
				// white), which switch-off without such a hook never does (an
				// inline form is rejected by libplacebo). In VP the LED hooks are
				// texture PRE_OUTPUT hooks already, so the like-for-like check has
				// one in both renders: max 1, mean 0.25 (measured 0.17: what is left
				// is the texture-form SCALED restore's half-float cost, the accepted
				// 1/4 code of ExtendedRangeTransferCarry). Without it the 360 cost is
				// bounded at max 1, mean 0.5 (377 + output_fbo_float32 stores it in
				// float32). Ringing overshoot outside 64..940 is extrapolated by the
				// carry and clamped by switch-off's LUT, so only pixels switch-off
				// leaves strictly inside 64..940 are compared.
				for (int withHook = 1; withHook >= 0; --withHook)
				{
					ErMoreCase lutOn = withLut, lutOff = withLut, noLutOff = m;
					lutOff.c.on = false;
					noLutOff.c.on = false;
					if (withHook)
						lutOn.preOutputHook = lutOff.preOutputHook = noLutOff.preOutputHook = ErTexturePreOutputHook();
					const ErMoreResult ea = ErRender(fixture.Gpu(), fixture.Renderer(), edges, lutOff);
					const ErMoreResult eb = ErRender(fixture.Gpu(), fixture.Renderer(), edges, lutOn);
					const ErMoreResult en = ErRender(fixture.Gpu(), fixture.Renderer(), edges, noLutOff);
					Assert::IsTrue(ea.r.ok && eb.r.ok && en.r.ok);
					int insideMax = 0, inside = 0;
					double insideSum = 0.0;
					for (size_t i = 0; i < ea.r.pixels.size(); ++i)
						for (int ch = 0; ch < 3; ++ch)
						{
							const int a = static_cast<int>((ea.r.pixels[i] >> (10 * ch)) & 1023u);
							const int b = static_cast<int>((eb.r.pixels[i] >> (10 * ch)) & 1023u);
							if (a <= 64 || a >= 940)
								continue;
							insideMax = std::max(insideMax, std::abs(a - b));
							insideSum += std::abs(a - b);
							++inside;
						}
					const double insideMean = inside ? insideSum / inside : 0.0;
					const Difference e = Compare(en.r, eb.r);
					const double bound = withHook ? 0.25 : 0.5;
					report += std::string("identity LUT edges x") + std::to_string(scale) + (withHook ? " (texture PRE_OUTPUT hook)" : " (no other hook)") +
						": in range vs LUT off max " + std::to_string(insideMax) + " mean " + std::to_string(insideMean) +
						"; vs no LUT off max " + std::to_string(e.max) + " mean " + std::to_string(e.mean) + "\n";
					Assert::IsTrue(insideMax <= 1 && insideMean <= bound, ToWide("in-range edges changed with the LUT\n" + report).c_str());
					Assert::IsTrue(e.max <= 1 && e.mean <= bound, ToWide("identity LUT on differs from no LUT off\n" + report).c_str());
				}
				// Affine LUT: the extrapolation is exact for an affine LUT.
				ErMoreCase withAffine = m;
				withAffine.lut = &affine.lut;
				ErMoreCase offAffine = withAffine;
				offAffine.c.on = false;
				const ErMoreResult on = ErRender(fixture.Gpu(), fixture.Renderer(), greys, withAffine);
				const ErMoreResult ref = ErRender(fixture.Gpu(), fixture.Renderer(), greys, offAffine);
				Assert::IsTrue(on.r.ok && ref.r.ok);
				const int y = on.r.height / 2;
				for (size_t i = 0; i < codes.size(); ++i)
				{
					const int x = static_cast<int>((i * 32 + 16) * scale);
					const double v = (codes[i] - 64) / 876.0;
					report += "affine x" + std::to_string(scale) + " grey " + std::to_string(codes[i]) + ": on ";
					for (int ch = 0; ch < 3; ++ch) report += std::to_string(on.r.Channel(x, y, ch)) + (ch < 2 ? "," : "");
					report += " off ";
					for (int ch = 0; ch < 3; ++ch) report += std::to_string(ref.r.Channel(x, y, ch)) + (ch < 2 ? "," : "");
					report += "\n";
					for (int ch = 0; ch < 3; ++ch)
					{
						const int expected = static_cast<int>(std::lround(64 + 876 * affine.Grey(v, ch)));
						Assert::IsTrue(std::abs(on.r.Channel(x, y, ch) - expected) <= 1,
							ToWide("affine LUT grey " + std::to_string(codes[i]) + " channel " + std::to_string(ch) +
								" expected " + std::to_string(expected) + "\n" + report).c_str());
					}
				}
				// Switch off: the old eligibility (CalibrationLut).
				ErMoreCase old = withAffine;
				old.settings.calibrationLut = false;
				Assert::IsTrue(ErRender(fixture.Gpu(), fixture.Renderer(), greys, old).r.decision.reason ==
					ExtendedRange::Reason::CalibrationLut);
			}
			fixture.CaptureLog(nullptr);
			Logger::WriteMessage(report.c_str());
			AssertCleanLibplaceboLogExceptPreOutputBug(log);   // 7.360: texture PRE_OUTPUT hook note (repaired)
		}

		// 2 + 3: a BT.2020 SDR source, BT.709 output and a LUT: the carry clips
		// the gamut (logged), the LUT carry applies. Identity LUT: greys incl.
		// BTB/WTW kept (<= 1); low-saturation in-gamut colours as switch-off
		// without a LUT (<= 2).
		TEST_METHOD(ExtendedRangeLutGamutClip)
		{
			using namespace ExtendedRangeGpuProbe;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create());
			std::string log, report;
			fixture.CaptureLog(&log);
			ErLut identity;
			identity.Build(17, 0x4552494431370002ull);
			const double kr = 0.2627, kb = 0.0593;
			const std::vector<Patch> patches = { ErPatch(0.5, 0.45, 0.4, kr, kb), ErPatch(0.4, 0.45, 0.5, kr, kb),
				ErPatch(0.45, 0.5, 0.42, kr, kb) };
			const Planes colours = Patches(patches);
			const Planes greys = Greys(ErCodes());
			ErMoreCase m;
			m.c.sourcePrimaries = PL_COLOR_PRIM_BT_2020;
			m.c.outputPrimaries = PL_COLOR_PRIM_BT_709;
			m.bt2020Matrix = true;
			m.lut = &identity.lut;
			const ErMoreResult g = ErRender(fixture.Gpu(), fixture.Renderer(), greys, m);
			Assert::IsTrue(g.r.ok);
			const ExtendedRange::Decision& d = g.r.decision;
			Assert::IsTrue(d.Active() && d.gamutClip && d.convertPrimaries && !d.libplaceboMapsPrimaries && d.LateRestore() &&
				d.ScaledRestore(), ToWide(ExtendedRange::Describe(d)).c_str());
			const auto got = Columns(g.r, static_cast<int>(ErCodes().size()), 1.0);
			report += "greys: " + Join(got) + "\n";
			for (size_t i = 0; i < got.size(); ++i)
				Assert::IsTrue(std::abs(got[i] - ErCodes()[i]) <= 1, ToWide("grey not kept\n" + report).c_str());
			ErMoreCase off = m;
			off.c.on = false;
			off.lut = nullptr;
			const ErMoreResult on = ErRender(fixture.Gpu(), fixture.Renderer(), colours, m);
			const ErMoreResult ref = ErRender(fixture.Gpu(), fixture.Renderer(), colours, off);
			Assert::IsTrue(on.r.ok && ref.r.ok);
			int worst = 0;
			for (size_t i = 0; i < patches.size(); ++i)
				for (int ch = 0; ch < 3; ++ch)
					worst = std::max(worst, std::abs(on.r.Channel(static_cast<int>(i * 32 + 16), on.r.height / 2, ch) -
						ref.r.Channel(static_cast<int>(i * 32 + 16), ref.r.height / 2, ch)));
			report += "low-saturation colours worst " + std::to_string(worst) + "\n";
			Assert::IsTrue(worst <= 2, ToWide("in-gamut colours changed\n" + report).c_str());
			fixture.CaptureLog(nullptr);
			Logger::WriteMessage(report.c_str());
			AssertCleanLibplaceboLogExceptPreOutputBug(log);   // 7.360: texture PRE_OUTPUT hook note (repaired)
		}

		// 4: limited-range PQ into an identical PQ output (identity tone
		// mapping): every grey code 4..1019 kept (<= 1 at 1:1 and up 1.5, <= 2
		// down 0.5, where libplacebo linearises and switch-off clips BTB - logged).
		// Tone-mapped cases stay off: HdrSource (SDR output), HdrMapped (other
		// HDR metadata), and with hdrPassthrough off.
		TEST_METHOD(ExtendedRangeHdrPassthrough)
		{
			using namespace ExtendedRangeGpuProbe;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create());
			std::string log, report;
			fixture.CaptureLog(&log);
			const std::vector<int>& codes = ErCodes();
			const Planes greys = Greys(codes);
			for (double scale : { 1.0, 1.5, 0.5 })
			{
				ErMoreCase m;
				m.c.hdrSource = true;
				m.c.scale = scale;
				m.hdrSameOutput = true;
				// GPU run 2026-10-16: with libplacebo's default peak detection even
				// equal colour spaces are tone-mapped (502 -> 371, 1019 -> 723, on
				// = off): identity needs peak detection off.
				m.peakDetection = false;
				ErMoreCase off = m;
				off.c.on = false;
				const ErMoreResult on = ErRender(fixture.Gpu(), fixture.Renderer(), greys, m);
				const ErMoreResult ref = ErRender(fixture.Gpu(), fixture.Renderer(), greys, off);
				Assert::IsTrue(on.r.ok && ref.r.ok);
				Assert::IsTrue(on.r.decision.Active() && on.r.decision.hdrPassthrough && on.r.restores > 0,
					ToWide(ExtendedRange::Describe(on.r.decision)).c_str());
				const auto got = Columns(on.r, static_cast<int>(codes.size()), scale);
				const auto offCodes = Columns(ref.r, static_cast<int>(codes.size()), scale);
				report += "PQ x" + std::to_string(scale) + ": on " + Join(got) + " | off " + Join(offCodes) + "\n";
				const int tolerance = scale < 1.0 ? 2 : 1;
				for (size_t i = 0; i < codes.size(); ++i)
				{
					Assert::IsTrue(std::abs(got[i] - codes[i]) <= tolerance, ToWide("PQ code not kept\n" + report).c_str());
					if (codes[i] >= 64 && codes[i] <= 940)
						Assert::IsTrue(std::abs(got[i] - offCodes[i]) <= 1, ToWide("in-range PQ differs from switch-off\n" + report).c_str());
				}
				// Peak detection on: dynamic tone mapping, the carry stays off
				// (HdrMapped) and the picture is switch-off's.
				ErMoreCase dynamic = m;
				dynamic.peakDetection = true;
				const ErMoreResult dyn = ErRender(fixture.Gpu(), fixture.Renderer(), greys, dynamic);
				Assert::IsTrue(dyn.r.ok && dyn.r.decision.reason == ExtendedRange::Reason::HdrMapped,
					ToWide(ExtendedRange::Describe(dyn.r.decision)).c_str());
				ErMoreCase old = m;
				old.settings.hdrPassthrough = false;
				Assert::IsTrue(ErRender(fixture.Gpu(), fixture.Renderer(), greys, old).r.decision.reason ==
					ExtendedRange::Reason::HdrSource);
			}
			ErMoreCase toned;
			toned.c.hdrSource = true;
			toned.c.outputPrimaries = PL_COLOR_PRIM_BT_709;
			Assert::IsTrue(ErRender(fixture.Gpu(), fixture.Renderer(), greys, toned).r.decision.reason ==
				ExtendedRange::Reason::HdrSource);
			pl_color_space pq{};
			pq.primaries = PL_COLOR_PRIM_BT_2020;
			pq.transfer = PL_COLOR_TRC_PQ;
			pq.hdr.min_luma = 0.005f;
			pq.hdr.max_luma = 1000.0f;
			pl_color_space display = pq;
			display.hdr.max_luma = 600.0f;
			Assert::IsTrue(ExtendedRange::Decide(true, ExtendedRange::Settings{}, pq, display, nullptr, PL_LUT_UNKNOWN).reason ==
				ExtendedRange::Reason::HdrMapped);
			fixture.CaptureLog(nullptr);
			Logger::WriteMessage(report.c_str());
			AssertCleanLibplaceboLogExceptPreOutputBug(log);   // 7.360: texture PRE_OUTPUT hook note (repaired)
		}

		// The late restore with a texture-input PRE_OUTPUT hook after it (as
		// the LED shader), frames alternating with switch-off frames, 1:1, up
		// and down: libplacebo disables no hook (0 disabled), the hooks run every
		// on-frame, the limited output encoding is intact (greys 64/502/940
		// within 1 code; on 7.360 with the repair) and BTB stays below 64.
		TEST_METHOD(ExtendedRangeLateHookNotDisabled)
		{
			using namespace ExtendedRangeGpuProbe;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create());
			std::string log, report;
			fixture.CaptureLog(&log);
			ErLut identity;
			identity.Build(17, 0x4552494431370003ull);
			const std::vector<int>& codes = ErCodes();
			const Planes greys = Greys(codes);
			for (int mode = 0; mode < 2; ++mode)
				for (double scale : { 1.0, 1.5, 0.5 })
					for (int frame = 0; frame < 3; ++frame)
					{
						ErMoreCase m;
						m.c.outputPrimaries = PL_COLOR_PRIM_BT_709;
						m.c.scale = scale;
						m.preOutputHook = ErTexturePreOutputHook();
						if (mode == 0)
							m.lut = &identity.lut;
						else
						{
							m.c.sourcePrimaries = PL_COLOR_PRIM_BT_2020;
							m.bt2020Matrix = true;
						}
						ErMoreCase off = m;
						off.c.on = false;
						const ErMoreResult on = ErRender(fixture.Gpu(), fixture.Renderer(), greys, m);
						const ErMoreResult ref = ErRender(fixture.Gpu(), fixture.Renderer(), greys, off);
						Assert::IsTrue(on.r.ok && ref.r.ok);
						const std::string name = std::string(mode == 0 ? "LUT" : "gamut") + " x" + std::to_string(scale) +
							" frame " + std::to_string(frame);
						const auto got = Columns(on.r, static_cast<int>(codes.size()), scale);
						report += name + ": " + Join(got) + (on.repaired ? " (repaired)" : "") + " disabled " +
							std::to_string(on.disabledHooks) + "\n";
						Assert::IsTrue(on.r.decision.Active() && on.r.decision.LateRestore(), ToWide(name).c_str());
						Assert::IsFalse(on.erHookDisabled, ToWide(name + ": an extended-range hook was disabled\n" + report + "log: " + log).c_str());
						Assert::AreEqual(0, on.disabledHooks, ToWide(name + ": a hook was disabled\n" + report).c_str());
						Assert::IsTrue(on.r.restores >= static_cast<unsigned long long>(mode == 0 ? 2 : 1),
							ToWide(name + ": the hooks did not run\n" + report).c_str());
#if PL_API_VER < 377
						Assert::IsTrue(on.repaired, ToWide(name + ": the output-encoding repair is needed on 7.360").c_str());
#endif
						for (size_t i = 0; i < codes.size(); ++i)
							if (codes[i] == 64 || codes[i] == 502 || codes[i] == 940)
								Assert::IsTrue(std::abs(got[i] - codes[i]) <= 1, ToWide(name + ": output encoding wrong\n" + report).c_str());
						Assert::IsTrue(got.front() < 64, ToWide(name + ": BTB lost\n" + report).c_str());
					}
			fixture.CaptureLog(nullptr);
			Logger::WriteMessage(report.c_str());
			AssertCleanLibplaceboLogExceptPreOutputBug(log);   // 7.360: texture PRE_OUTPUT hook note (repaired)
		}

		// The late restore's position mapping with an offset target crop
		// (blanking 13/3/7/5) and narrow alternating BTB/WTW columns. LUT mode:
		// identity LUT vs no LUT (SCALED restore only), every pixel max 1 code,
		// mean 0.1, at 1:1 and up 1.5 (the late restore reads v back exactly).
		// Gamut mode: BT.2020 greys vs the same greys as BT.709 (SCALED restore
		// path), column centres <= 1 code (edges differ by the remainder's
		// linear vs. signal footprint averaging, not checked).
		TEST_METHOD(ExtendedRangeLateRestoreCropAlignment)
		{
			using namespace ExtendedRangeGpuProbe;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create());
			std::string log, report;
			fixture.CaptureLog(&log);
			ErLut identity;
			identity.Build(17, 0x4552494431370004ull);
			const std::vector<int> codes = { 4, 1019, 4, 1019, 64, 940, 16, 980, 502, 4, 1019, 40 };
			const int width = 16;
			const Planes greys = Greys(codes, width, 16);
			for (double scale : { 1.0, 1.5 })
			{
				ErMoreCase m;
				m.c.outputPrimaries = PL_COLOR_PRIM_BT_709;
				m.c.scale = scale;
				m.c.blank[0] = 13; m.c.blank[1] = 3; m.c.blank[2] = 7; m.c.blank[3] = 5;
				ErMoreCase withLut = m;
				withLut.lut = &identity.lut;
				const ErMoreResult a = ErRender(fixture.Gpu(), fixture.Renderer(), greys, m);
				const ErMoreResult b = ErRender(fixture.Gpu(), fixture.Renderer(), greys, withLut);
				Assert::IsTrue(a.r.ok && b.r.ok && b.r.decision.LateRestore());
				const Difference d = Compare(a.r, b.r);
				report += "LUT x" + std::to_string(scale) + ": max " + std::to_string(d.max) + " mean " + std::to_string(d.mean) + "\n";
				Assert::IsTrue(d.max <= 1 && d.mean <= 0.1, ToWide("the late LUT restore is misaligned\n" + report).c_str());

				ErMoreCase wide = m;
				wide.c.sourcePrimaries = PL_COLOR_PRIM_BT_2020;
				wide.bt2020Matrix = true;
				const ErMoreResult w = ErRender(fixture.Gpu(), fixture.Renderer(), greys, wide);
				Assert::IsTrue(w.r.ok && w.r.decision.libplaceboMapsPrimaries);
				const double cropW = a.r.width - m.c.blank[0] - m.c.blank[2];
				const double cropH = a.r.height - m.c.blank[1] - m.c.blank[3];
				const int y = static_cast<int>(m.c.blank[1] + cropH / 2);
				std::string line = "gamut x" + std::to_string(scale) + ":";
				for (size_t i = 0; i < codes.size(); ++i)
				{
					const int x = static_cast<int>(m.c.blank[0] + (i * width + width / 2.0) * cropW / greys.width);
					line += " " + std::to_string(w.r.Channel(x, y, 1)) + "/" + std::to_string(a.r.Channel(x, y, 1));
					for (int ch = 0; ch < 3; ++ch)
						Assert::IsTrue(std::abs(w.r.Channel(x, y, ch) - a.r.Channel(x, y, ch)) <= 1,
							ToWide("the late gamut restore is misaligned\n" + report + line).c_str());
				}
				report += line + "\n";
			}
			fixture.CaptureLog(nullptr);
			Logger::WriteMessage(report.c_str());
			AssertCleanLibplaceboLogExceptPreOutputBug(log);   // 7.360: texture PRE_OUTPUT hook note (repaired)
		}

		// Audit stage8-rs232 note: the owner's chain NLS (scope profile) +
		// Stage 10 + SSIM. NLS hooks the picture at RGB after the carry (so it
		// warps the offset in alpha with the picture), SSIM at POST_KERNEL (the
		// texture restore). With the carry on, the same chain keeps in-range
		// codes as with it off and keeps below black / above white; no hook is
		// disabled, on the first frame and after.
		TEST_METHOD(ExtendedRangeKeepsBtbThroughNlsAndSsim)
		{
			using namespace ExtendedRangeGpuProbe;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create());
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			fixture.CaptureLog(&log);
			const pl_hook* nls = ParseBundledNlsShader(gpu, "NLS.glsl", 0.0);
			BindNlsShader(nls, 1.32f, 0.0f);
			const std::string source = LoadBundledShader("SSimDownscaler.glsl");
			const pl_hook* ssim = pl_mpv_user_shader_parse(gpu, source.data(), source.size());
			Assert::IsNotNull(ssim);
			const std::vector<int> codes = { 4, 16, 40, 64, 100, 502, 900, 940, 980, 1019 };
			Case c;
			c.scale = 0.5;
			c.mitchell = true;
			c.extraHooks = { nls, ssim };
			Case off = c;
			off.on = false;
			std::string report;
			for (int frame = 0; frame < 2; ++frame)
			{
				const Result on = Render(gpu, fixture.Renderer(), Greys(codes, 64), c);
				const Result plain = Render(gpu, fixture.Renderer(), Greys(codes, 64), off);
				Assert::IsTrue(on.ok && plain.ok);
				const auto got = Columns(on, static_cast<int>(codes.size()), 0.5, 64);
				const auto ref = Columns(plain, static_cast<int>(codes.size()), 0.5, 64);
				report += "frame " + std::to_string(frame) + " on:  " + Join(got) + "\n";
				report += "frame " + std::to_string(frame) + " off: " + Join(ref) + "\n";
				for (size_t i = 0; i < codes.size(); ++i)
				{
					if (codes[i] >= 64 && codes[i] <= 940)
						Assert::IsTrue(std::abs(got[i] - ref[i]) <= 2, ToWide("in-range changed\n" + report).c_str());
					else if (codes[i] < 64)
						Assert::IsTrue(got[i] <= ref[i] - 8, ToWide("below black lost\n" + report).c_str());
					else
						// Kept (the plain chain keeps it here too: NLS's float texture).
						Assert::IsTrue(got[i] > 940 && got[i] >= ref[i] - 2, ToWide("above white lost\n" + report).c_str());
				}
				Assert::IsTrue(on.restores > 0, ToWide("the restore did not run\n" + report).c_str());
			}
			fixture.CaptureLog(nullptr);
			Logger::WriteMessage(report.c_str());
			pl_mpv_user_shader_destroy(&ssim);
			pl_mpv_user_shader_destroy(&nls);
			AssertCleanLibplaceboLog(log);
			Assert::AreEqual(0, pl_renderer_get_errors(fixture.Renderer()).num_disabled_hooks, L"A hook was disabled");
		}

		// The whole chain with motion (the matcher's look-ahead vectors, the
		// grain map following them, the occlusion mask, the sigma-delta's motion
		// compensation), a de-judder extra, and the LED drive's gain sequence
		// (ChainGpuProbe::RunMotion).
		// The Stage 10 carry on a single-plane RGB source (the subtitle move's
		// composed picture, an RGB capture): libplacebo 7.360 asserted
		// (renderer.c:457) after the inline colour carry; the carry's texture form
		// renders, with and without NLS / SSIM, cropped or not, 3 or 4 components.
		TEST_METHOD(ExtendedRangeOnASinglePlaneRgbSource)
		{
			for (unsigned mode : { 0u, 1u, 2u, 3u, 4u, 8u })
			{
			using namespace ExtendedRangeGpuProbe;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create());
			pl_gpu gpu = fixture.Gpu();
			pl_fmt f16 = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 16, 0, static_cast<pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_RENDERABLE));
			std::vector<uint16_t> px(static_cast<size_t>(640) * 96 * 4, 0x3800);   // 0.5
			pl_tex_params tp{}; tp.w = 640; tp.h = 96; tp.format = f16; tp.sampleable = true; tp.renderable = true; tp.initial_data = px.data();
			pl_tex tex = pl_tex_create(gpu, &tp);
			pl_frame rgb{};
			rgb.num_planes = 1; rgb.planes[0].texture = tex; rgb.planes[0].components = 4;
			for (int i = 0; i < 4; ++i) rgb.planes[0].component_mapping[i] = i;
			rgb.repr.sys = PL_COLOR_SYSTEM_RGB; rgb.repr.levels = PL_COLOR_LEVELS_FULL; rgb.repr.alpha = PL_ALPHA_NONE;
			rgb.color.primaries = PL_COLOR_PRIM_BT_709; rgb.color.transfer = PL_COLOR_TRC_GAMMA22;
			rgb.crop = { 0.0f, 16.0f, 640.0f, 80.0f };
			const std::string nlsText = LoadBundledShader("SSimDownscaler.glsl");
			const pl_hook* ssim = pl_mpv_user_shader_parse(gpu, nlsText.data(), nlsText.size());
			const pl_hook* nls = ParseBundledNlsShader(gpu, "NLS.glsl", 0.0);
			BindNlsShader(nls, 1.0f, 0.0f);
			Case c; c.scale = 0.5; c.mitchell = true; c.on = true; c.image = &rgb;
			c.sourceCrop[0] = 0; c.sourceCrop[1] = 16; c.sourceCrop[2] = 640; c.sourceCrop[3] = 80;
			if (mode & 1u) c.extraHooks.push_back(nls);
			if (mode & 2u) c.extraHooks.push_back(ssim);
			if (mode & 4u) { c.sourceCrop[1] = 0; c.sourceCrop[3] = 96; rgb.crop = { 0.0f, 0.0f, 640.0f, 96.0f }; }
			if (mode & 8u) rgb.planes[0].components = 3;
			Planes size; size.width = 640; size.height = 96;
			const Result r = Render(gpu, fixture.Renderer(), size, c);
			pl_tex_destroy(gpu, &tex);
			pl_mpv_user_shader_destroy(&ssim);
			pl_mpv_user_shader_destroy(&nls);
			Assert::IsTrue(r.ok && r.restores > 0, (L"mode " + std::to_wstring(mode)).c_str());
			Assert::AreEqual(0, pl_renderer_get_errors(fixture.Renderer()).num_disabled_hooks);
			// Interior RGB pixels of a constant 0.5 full-range source must land at limited-range 10-bit code 502 (+/-2).
			for (int y : { r.height / 4, r.height / 2, (3 * r.height) / 4 })
				for (int x : { r.width / 4, r.width / 2, (3 * r.width) / 4 })
					for (int ch = 0; ch < 3; ++ch)
					{
						const int got = r.Channel(x, y, ch);
						Assert::IsTrue(std::abs(got - 502) <= 2,
							(L"mode " + std::to_wstring(mode) + L" pixel (" + std::to_wstring(x) + L"," + std::to_wstring(y) +
								L") ch " + std::to_wstring(ch) + L" got " + std::to_wstring(got)).c_str());
					}
			}
		}

		// Upscaling with every hook (ChainGpuProbe::RunUpscale), FSRCNNX and ArtCNN.
		// The Stage 10 carry after hooks on the planes before RGB: libplacebo 7.360
		// asserted (renderer.c:457) after the inline carry with CfL chroma
		// prediction; Prepare picks the carry's texture form then. CfL, the LUMA
		// prescaler and SSimSuperRes, alone and together, on a 2x upscale.
		// Stage 10b on saturated colours (10a's open item: its one-offset shift
		// made steps that SSIM enhanced, 46 codes). 10b hands libplacebo the
		// clipped picture and converts the primaries where libplacebo does, so
		// wherever no out-of-range source pixel lies within the filters' reach
		// (12 source pixels: Mitchell at 0.5 plus SSIM's window), Stage 10 must
		// give the picture without the switch.
		// Near out-of-range content the outputs legitimately differ (the true
		// values are mixed in instead of clipped ones); that is reported.
		// Plain scaling and with SSIM, down 0.5, a strongly coloured texture.
		TEST_METHOD(ExtendedRangeOnSaturatedColourWithSsim)
		{
			using namespace ExtendedRangeGpuProbe;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create());
			const std::vector<int> ramp = { 4, 16, 40, 64, 100, 502, 900, 940, 980, 1019 };
			Planes a = ChainGpuProbe::MovingFrame(0, ramp);
			ChainGpuProbe::Colourise(a, 0, 64);
			// Which source pixels leave 0..1 in a channel (BT.709 Y'CbCr -> R'G'B').
			std::vector<char> outOfRange(static_cast<size_t>(a.width) * a.height, 0);
			for (int y = 0; y < a.height; ++y)
				for (int x = 0; x < a.width; ++x)
				{
					const double yv = ((a.luma[static_cast<size_t>(y) * a.width + x] >> 6) - 64) / 876.0;
					const size_t ci = (static_cast<size_t>(y) * (a.width / 2) + x / 2) * 2;
					const double cb = ((a.chroma[ci] >> 6) - 512) / 896.0, cr = ((a.chroma[ci + 1] >> 6) - 512) / 896.0;
					const double r = yv + 1.5748 * cr, g = yv - 0.1873 * cb - 0.4681 * cr, b = yv + 1.8556 * cb;
					outOfRange[static_cast<size_t>(y) * a.width + x] =
						(std::min)({ r, g, b }) < -0.002 || (std::max)({ r, g, b }) > 1.002;
				}
			auto nearOutOfRange = [&](int ox, int oy)
			{
				const int cx = ox * 2 + 1, cy = oy * 2 + 1;
				for (int y = (std::max)(0, cy - 12); y <= (std::min)(a.height - 1, cy + 12); ++y)
					for (int x = (std::max)(0, cx - 12); x <= (std::min)(a.width - 1, cx + 12); ++x)
						if (outOfRange[static_cast<size_t>(y) * a.width + x])
							return true;
				return false;
			};
			const std::string ssimText = LoadBundledShader("SSimDownscaler.glsl");
			const pl_hook* ssim = pl_mpv_user_shader_parse(fixture.Gpu(), ssimText.data(), ssimText.size());
			Assert::IsNotNull(ssim);
			std::string report;
			bool ok = true;
			for (enum pl_color_primaries primaries : { PL_COLOR_PRIM_DISPLAY_P3, PL_COLOR_PRIM_BT_709 })
				for (bool withSsim : { false, true })
				{
					Case on; on.scale = 0.5; on.mitchell = true; on.outputPrimaries = primaries;
					if (withSsim) on.extraHooks.push_back(ssim);
					Case off = on; off.on = false;
					const Result r = Render(fixture.Gpu(), fixture.Renderer(), a, on);
					const Result o = Render(fixture.Gpu(), fixture.Renderer(), a, off);
					Assert::IsTrue(r.ok && o.ok && r.restores > 0);
					int clearMax = 0, clear = 0, nearMax = 0, closeBy = 0;
					for (int y = 2; y < 30; ++y)   // the texture rows, clear of the ramp
						for (int x = 2; x < r.width - 2; ++x)
						{
							int d = 0;
							for (int ch = 0; ch < 3; ++ch)
								d = (std::max)(d, std::abs(r.Channel(x, y, ch) - o.Channel(x, y, ch)));
							if (nearOutOfRange(x, y)) { nearMax = (std::max)(nearMax, d); ++closeBy; }
							else { clearMax = (std::max)(clearMax, d); ++clear; }
						}
					// 10a: 46 codes here (P3, SSIM). The residual with SSIM is its
					// magnification of the two conversions' rounding.
					const int allowed = withSsim ? 3 : 1;
					ok = ok && clearMax <= allowed && clear > 1000;
					report += std::string(primaries == PL_COLOR_PRIM_BT_709 ? "BT.709 output, " : "P3 output, ") +
						(withSsim ? "SSIM" : "plain") + ": clear of out-of-range content " + std::to_string(clearMax) +
						" codes at most (" + std::to_string(clear) + " pixels, allowed " + std::to_string(allowed) + "); near it " +
						std::to_string(nearMax) + " (" + std::to_string(closeBy) + " pixels, the true values mixed in)\n";
				}
			pl_mpv_user_shader_destroy(&ssim);
			Logger::WriteMessage(report.c_str());
			Assert::IsTrue(ok, ToWide(report).c_str());
		}

		TEST_METHOD(ExtendedRangeAfterPlaneHooks)
		{
			using namespace ExtendedRangeGpuProbe;
			for (unsigned mode : { 1u, 2u, 3u, 7u })
			{
				TargetLutGpuFixture fixture;
				Assert::IsTrue(fixture.Create());
				pl_gpu gpu = fixture.Gpu();
				std::string error;
				auto src = [](const char* file) { return LoadBundledShader(file); };
				auto pre = ChainGpuProbe::Load(gpu, src, "FSRCNNX_x2_16-0-4-1.glsl", 1280, 192, {}, error);
				auto cfl = ChainGpuProbe::Load(gpu, src, "CfL_Prediction.glsl", 1280, 192, {}, error);
				auto sr = ChainGpuProbe::Load(gpu, src, "SSimSuperRes.glsl", 1280, 192, {}, error);
				Assert::IsTrue(pre && cfl && sr, ToWide(error).c_str());
				const std::vector<int> ramp = { 4, 16, 40, 64, 100, 502, 900, 940, 980, 1019 };
				Planes a = ChainGpuProbe::MovingFrame(0, ramp);
				ChainGpuProbe::Colourise(a, 0, 64);
				Case c;
				c.scale = 2.0;
				if (mode & 1u) c.extraHooks.push_back(pre->hook);
				if (mode & 2u) c.extraHooks.push_back(cfl->hook);
				if (mode & 4u) c.extraHooks.push_back(sr->hook);
				const Result r = Render(gpu, fixture.Renderer(), a, c);
				Assert::IsTrue(r.ok && r.restores > 0, (L"mode " + std::to_wstring(mode)).c_str());
				{ const pl_render_errors e = pl_renderer_get_errors(fixture.Renderer()); Assert::AreEqual(0, e.num_disabled_hooks, (L"mode " + std::to_wstring(mode) + L" disabled " + (e.num_disabled_hooks ? std::to_wstring(e.disabled_hooks[0]) : L"")).c_str()); }
				// MovingFrame places the 10-column (64 px wide) static grey ramp in source rows 64..95 (midpoint y=80); rows 0..63 are coloured texture.
				const int rampY = static_cast<int>(80 * c.scale);
				std::vector<int> got;
				got.reserve(ramp.size());
				for (size_t i = 0; i < ramp.size(); ++i)
					got.push_back(r.Channel(static_cast<int>((static_cast<int>(i) * 64 + 32) * c.scale), rampY, 1));
				Assert::AreEqual(ramp.size(), got.size(), (L"mode " + std::to_wstring(mode) + L" columns").c_str());
				Assert::IsTrue(got.front() < 64, (L"mode " + std::to_wstring(mode) + L" BTB lost: " + std::to_wstring(got.front())).c_str());
				Assert::IsTrue(got.back() > 940, (L"mode " + std::to_wstring(mode) + L" WTW lost: " + std::to_wstring(got.back())).c_str());
				for (size_t i = 0; i < ramp.size(); ++i)
					Assert::IsTrue(std::abs(got[i] - ramp[i]) <= 3,
						(L"mode " + std::to_wstring(mode) + L" col " + std::to_wstring(i) + L" expected " +
							std::to_wstring(ramp[i]) + L" got " + std::to_wstring(got[i])).c_str());
			}
		}

		// P7-10 (05-#16): deterministic BTB/WTW ramp + non-linear 3D LUT parity gate in GpuWarp lane;
		// the 960x540 wall-clock timing loop is split into GemErSpeedupTimingBench (Category=Bench).
		TEST_METHOD(GemErBtbWtwRampGate)
		{
			using namespace ExtendedRangeGpuProbe;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			std::string log, report;
			fixture.CaptureLog(&log);

			// 1. Mandatory BTB/WTW ramp gate: 1:1 aligned, 1.5x upscale, 0.5x downscale across pure-power, BT.1886, and sRGB.
			const std::vector<int> ramp = { 4, 16, 32, 48, 64, 128, 300, 502, 750, 940, 960, 980, 1000, 1019 };
			const Planes greys = Greys(ramp, 32, 16);
			auto checkTransferRamp = [&](const char* name, enum pl_color_transfer srcT, enum pl_color_transfer outT, double scale)
			{
				Case c;
				c.sourcePrimaries = PL_COLOR_PRIM_BT_709;
				c.outputPrimaries = PL_COLOR_PRIM_DISPLAY_P3;
				c.sourceTransfer = srcT;
				c.outputTransfer = outT;
				c.scale = scale;
				const Result r = Render(gpu, fixture.Renderer(), greys, c);
				Assert::IsTrue(r.ok && r.decision.Active() && r.restores > 0, ToWide(std::string(name) + ": " + r.error).c_str());
				const auto got = Columns(r, static_cast<int>(ramp.size()), scale);
				int maxDelta = 0;
				for (size_t i = 0; i < ramp.size(); ++i)
				{
					const double v = (ramp[i] - 64) / 876.0;
					const double outV = ExtendedRange::FromLinear(r.decision.output, ExtendedRange::ToLinear(r.decision.source, v));
					const int ideal = static_cast<int>(std::lround(64.0 + 876.0 * outV));
					const int clampedIdeal = (std::min)(1023, (std::max)(0, ideal));
					const int d = std::abs(got[i] - clampedIdeal);
					if (ideal >= 4 && ideal <= 1019)
						maxDelta = (std::max)(maxDelta, d);
					Assert::IsTrue(ideal < 4 ? got[i] <= 4 : d <= 1,
						ToWide(std::string(name) + " code " + std::to_string(ramp[i]) + " got " + std::to_string(got[i]) +
							" expected " + std::to_string(clampedIdeal)).c_str());
				}
				report += std::string(name) + " maxDelta=" + std::to_string(maxDelta) + "\n";
			};
			checkTransferRamp("1:1 2.2->2.4 709->P3", PL_COLOR_TRC_GAMMA22, PL_COLOR_TRC_GAMMA24, 1.0);
			checkTransferRamp("1:1 BT1886->2.4 709->P3", PL_COLOR_TRC_BT_1886, PL_COLOR_TRC_GAMMA24, 1.0);
			checkTransferRamp("1:1 sRGB->BT1886 709->P3", PL_COLOR_TRC_SRGB, PL_COLOR_TRC_BT_1886, 1.0);
			checkTransferRamp("up1.5 2.2->2.4 709->P3", PL_COLOR_TRC_GAMMA22, PL_COLOR_TRC_GAMMA24, 1.5);
			checkTransferRamp("down0.5 2.2->2.4 709->P3", PL_COLOR_TRC_GAMMA22, PL_COLOR_TRC_GAMMA24, 0.5);

			// 2. Non-linear 3D LUT BTB/WTW face, edge, and corner exactness pin vs CPU ExtendedRange::LutExtrapolate
			//    on both power-of-2 (17^3) and non-power-of-2 (11^3) LUTs.
			for (int lutN : { 17, 11 })
			{
				std::vector<float> lutData(static_cast<size_t>(lutN) * lutN * lutN * 3);
				for (int b = 0; b < lutN; ++b)
					for (int g = 0; g < lutN; ++g)
						for (int r = 0; r < lutN; ++r)
						{
							const float fr = static_cast<float>(r) / (lutN - 1);
							const float fg = static_cast<float>(g) / (lutN - 1);
							const float fb = static_cast<float>(b) / (lutN - 1);
							const size_t idx = (static_cast<size_t>(b) * lutN + g) * lutN + r;
							// Smooth non-linear LUT with cross-channel terms so 2D face/edge/corner slopes are non-trivial.
							lutData[idx * 3 + 0] = 0.03f + 0.84f * fr + 0.05f * fr * fr + 0.04f * fg + 0.02f * fb;
							lutData[idx * 3 + 1] = 0.02f + 0.03f * fr + 0.85f * fg + 0.04f * fg * fg + 0.03f * fb;
							lutData[idx * 3 + 2] = 0.04f + 0.02f * fr + 0.04f * fg + 0.82f * fb + 0.05f * fb * fb;
						}
				pl_custom_lut customLut{};
				customLut.signature = 0x45524E4C00000000ull + static_cast<uint64_t>(lutN);
				customLut.size[0] = customLut.size[1] = customLut.size[2] = lutN;
				customLut.data = lutData.data();
				ExtendedRange::LutView view{};
				view.size[0] = view.size[1] = view.size[2] = lutN;
				view.data = lutData.data();

				// Face (1 axis OOB), edge (2 axes OOB), and corner (3 axes OOB) BTB & WTW test colours.
				const double kr = 0.2126, kb = 0.0722;
				const float rgbProbes[][3] = {
					{ -0.05f, 0.50f, 0.50f },   // face: R BTB
					{ 1.06f, 0.45f, 0.55f },    // face: R WTW
					{ -0.04f, -0.05f, 0.40f },  // edge: R,G BTB
					{ 1.05f, 1.04f, 0.60f },    // edge: R,G WTW
					{ -0.05f, -0.05f, -0.05f }, // corner: all BTB
					{ 1.06f, 1.06f, 1.06f },    // corner: all WTW
				};
				std::vector<Patch> patches;
				for (const auto& p : rgbProbes)
					patches.push_back(ErPatch(p[0], p[1], p[2], kr, kb));
				const Planes pFrame = Patches(patches, 32, 16);
				ErMoreCase mc;
				mc.c.outputPrimaries = PL_COLOR_PRIM_BT_709;
				mc.c.scale = 1.0;
				mc.lut = &customLut;
				const ErMoreResult res = ErRender(gpu, fixture.Renderer(), pFrame, mc);
				Assert::IsTrue(res.r.ok && res.r.restores >= 2, L"non-linear LUT late restore failed");
				int worstLut = 0;
				const int y = res.r.height / 2;
				for (size_t i = 0; i < patches.size(); ++i)
				{
					// Reconstruct the exact YCbCr->RGB value libplacebo sees for this patch.
					const double yv = (patches[i].y - 64) / 876.0;
					const double cb = (patches[i].cb - 512) / 896.0;
					const double cr = (patches[i].cr - 512) / 896.0;
					const float inRgb[3] = {
						static_cast<float>(yv + 2.0 * (1.0 - kr) * cr),
						static_cast<float>(yv - 2.0 * kb * (1.0 - kb) / (1.0 - kr - kb) * cb - 2.0 * kr * (1.0 - kr) / (1.0 - kr - kb) * cr),
						static_cast<float>(yv + 2.0 * (1.0 - kb) * cb)
					};
					float expectedRgb[3]{};
					ExtendedRange::LutExtrapolate(view, inRgb, expectedRgb);
					const int x = static_cast<int>(i * 32 + 16);
					for (int ch = 0; ch < 3; ++ch)
					{
						const int expCode = static_cast<int>(std::lround(64.0 + 876.0 * expectedRgb[ch]));
						const int gotCode = res.r.Channel(x, y, ch);
						const int diff = std::abs(gotCode - expCode);
						worstLut = (std::max)(worstLut, diff);
						Assert::IsTrue(diff <= 1,
							ToWide("LUT " + std::to_string(lutN) + "^3 probe " + std::to_string(i) + " ch " + std::to_string(ch) +
								" got " + std::to_string(gotCode) + " exp " + std::to_string(expCode)).c_str());
					}
				}
				// Mandatory in-test negative control (M1): exact same 6-probe BTB/WTW frame + 3D LUT with c.on = false
				// proves libplacebo's unextended 3D LUT clips BTB probes up to LUT(0) and WTW probes down to LUT(1).
				ErMoreCase mcOff = mc;
				mcOff.c.on = false;
				const ErMoreResult resOff = ErRender(gpu, fixture.Renderer(), pFrame, mcOff);
				Assert::IsTrue(resOff.r.ok && !resOff.r.decision.Active(), L"unextended LUT negative control render failed");
				int worstOff = 0;
				for (size_t i = 0; i < patches.size(); ++i)
				{
					const double yv = (patches[i].y - 64) / 876.0;
					const double cb = (patches[i].cb - 512) / 896.0;
					const double cr = (patches[i].cr - 512) / 896.0;
					const float inRgb[3] = {
						static_cast<float>(yv + 2.0 * (1.0 - kr) * cr),
						static_cast<float>(yv - 2.0 * kb * (1.0 - kb) / (1.0 - kr - kb) * cb - 2.0 * kr * (1.0 - kr) / (1.0 - kr - kb) * cr),
						static_cast<float>(yv + 2.0 * (1.0 - kb) * cb)
					};
					float expectedRgb[3]{};
					ExtendedRange::LutExtrapolate(view, inRgb, expectedRgb);
					const int x = static_cast<int>(i * 32 + 16);
					for (int ch = 0; ch < 3; ++ch)
					{
						const int expCode = static_cast<int>(std::lround(64.0 + 876.0 * expectedRgb[ch]));
						worstOff = (std::max)(worstOff, std::abs(resOff.r.Channel(x, y, ch) - expCode));
					}
				}
				Assert::IsTrue(worstOff > 25,
					ToWide("M1 negative control: unextended 3D LUT (c.on=false) must clip BTB/WTW probes by > 25 codes, got " +
						std::to_string(worstOff)).c_str());
				report += "LUT " + std::to_string(lutN) + "^3 BTB/WTW face+edge+corner maxDelta=" + std::to_string(worstLut) +
					" (off clipped maxDelta=" + std::to_string(worstOff) + ")\n";
			}

			fixture.CaptureLog(nullptr);
			Logger::WriteMessage(report.c_str());
			AssertCleanLibplaceboLogExceptPreOutputBug(log);
		}

		// P7-10 (05-#16): 960x540 GPU timing harness split cleanly into dedicated Bench lane.
		BEGIN_TEST_METHOD_ATTRIBUTE(GemErSpeedupTimingBench)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Bench")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GemErSpeedupTimingBench)
		{
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Bench, "GemErSpeedupTimingBench",
				HardwarePrerequisites::BenchOptedIn(), "set VP_TEST_BENCH=1"))
				return;
			using namespace ExtendedRangeGpuProbe;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			std::string log, report;
			fixture.CaptureLog(&log);

			const int bw = 960, bh = 540;
			Planes benchPlanes;
			benchPlanes.width = bw; benchPlanes.height = bh;
			benchPlanes.luma.assign(static_cast<size_t>(bw) * bh, Code(990));   // WTW corner to stress all 3 axes in LUT & restore
			benchPlanes.chroma.assign(static_cast<size_t>(bw / 2) * bh * 2, Code(512));
			ErLut benchLut;
			benchLut.Build(17, 0x4552424E43480001ull);

			auto timeCase = [&](const char* label, const ErMoreCase& mc)
			{
				const ErMoreResult warm = ErRender(gpu, fixture.Renderer(), benchPlanes, mc);
				Assert::IsTrue(warm.r.ok && warm.r.decision.Active() && warm.r.restores > 0);
				Assert::IsTrue(warm.r.Channel(warm.r.width / 2, warm.r.height / 2, 0) > 940,
					L"M1: WTW timing frame centre pixel must preserve super-white > 940");
				pl_gpu_finish(gpu);
				const int kRuns = 7;
				std::vector<double> ms(kRuns);
				for (int i = 0; i < kRuns; ++i)
				{
					const auto t0 = std::chrono::steady_clock::now();
					const ErMoreResult rr = ErRender(gpu, fixture.Renderer(), benchPlanes, mc);
					pl_gpu_finish(gpu);
					ms[i] = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
					Assert::IsTrue(rr.r.ok && rr.r.Channel(rr.r.width / 2, rr.r.height / 2, 0) > 940);
				}
				std::sort(ms.begin(), ms.end());
				char buf[160];
				std::snprintf(buf, sizeof(buf), "GEM-ER timing %s (960x540): median %.3f ms (min %.3f max %.3f)\n",
					label, ms[kRuns / 2], ms.front(), ms.back());
				report += buf;
			};
			{
				ErMoreCase m1;
				m1.c.sourceTransfer = PL_COLOR_TRC_BT_1886;
				m1.c.outputTransfer = PL_COLOR_TRC_GAMMA24;
				m1.c.outputPrimaries = PL_COLOR_PRIM_DISPLAY_P3;
				m1.c.scale = 1.0;
				timeCase("1:1 BT1886->2.4 709->P3", m1);
			}
			{
				ErMoreCase m2;
				m2.c.sourceTransfer = PL_COLOR_TRC_GAMMA22;
				m2.c.outputTransfer = PL_COLOR_TRC_GAMMA24;
				m2.c.outputPrimaries = PL_COLOR_PRIM_DISPLAY_P3;
				m2.c.scale = 1.5;
				timeCase("up1.5 2.2->2.4 709->P3", m2);
			}
			{
				ErMoreCase m3;
				m3.c.outputPrimaries = PL_COLOR_PRIM_BT_709;
				m3.c.scale = 1.0;
				m3.lut = &benchLut.lut;
				timeCase("1:1 WTW-corner 17^3 LUT", m3);
			}

			fixture.CaptureLog(nullptr);
			Logger::WriteMessage(report.c_str());
			AssertCleanLibplaceboLogExceptPreOutputBug(log);
		}

		// H4 part 2: External .cube 3D LUTs with flat (0.0) or slightly negative (-0.05) top/bottom outer-cell
		// slopes (e.g. clipped peak or spline overshoot in third-party .cube files) must never fold BTB upward
		// above reference black (64) or fold WTW downward below reference white (940).
		BEGIN_TEST_METHOD_ATTRIBUTE(ExternalCubeNonPositiveBoundarySlopeDoesNotInvertBtbOrWtw)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ExternalCubeNonPositiveBoundarySlopeDoesNotInvertBtbOrWtw)
		{
			using namespace ExtendedRangeGpuProbe;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			fixture.CaptureLog(&log);

			const int lutN = 17;
			const std::vector<int> codes = { 4, 32, 64, 502, 940, 980, 1019 };
			const Planes greys = Greys(codes, 32, 16);

			auto buildBoundaryLut = [&](float outerStepDelta, uint64_t sig, std::vector<float>& outData) -> pl_custom_lut
			{
				// Interior [1..lutN-2] maps [1/16..15/16] monotonically across [0.08..0.92];
				// outer cells [0..1] and [lutN-2..lutN-1] have cell delta = outerStepDelta (0.0 flat or -0.05 inverted).
				auto axisVal = [&](int idx) -> float
				{
					if (idx == 0) return 0.08f - outerStepDelta;
					if (idx == lutN - 1) return 0.92f + outerStepDelta;
					const float t = static_cast<float>(idx - 1) / static_cast<float>(lutN - 3);
					return 0.08f + 0.84f * t;
				};
				outData.assign(static_cast<size_t>(lutN) * lutN * lutN * 3u, 0.0f);
				for (int b = 0; b < lutN; ++b)
					for (int g = 0; g < lutN; ++g)
						for (int r = 0; r < lutN; ++r)
						{
							const size_t idx = (static_cast<size_t>(b) * lutN + g) * lutN + r;
							outData[idx * 3 + 0] = axisVal(r);
							outData[idx * 3 + 1] = axisVal(g);
							outData[idx * 3 + 2] = axisVal(b);
						}
				pl_custom_lut lut{};
				lut.signature = sig;
				lut.size[0] = lut.size[1] = lut.size[2] = lutN;
				lut.data = outData.data();
				return lut;
			};

			// Positive control: positive outerStepDelta (+0.05) extrapolates BTB strictly below mapped(64) and WTW strictly above mapped(940).
			{
				std::vector<float> posData;
				const pl_custom_lut posLut = buildBoundaryLut(+0.05f, 0x45524834504F5301ull, posData);
				ErMoreCase mc;
				mc.c.outputPrimaries = PL_COLOR_PRIM_BT_709;
				mc.c.scale = 1.0;
				mc.lut = &posLut;
				const ErMoreResult res = ErRender(gpu, fixture.Renderer(), greys, mc);
				Assert::IsTrue(res.r.ok && res.r.restores >= 2);
				const auto got = Columns(res.r, static_cast<int>(codes.size()), 1.0);
				Assert::IsTrue(got[0] < got[2] && got[6] > got[4], L"positive boundary slope must extrapolate BTB < black and WTW > white");
			}

			// Case A: Flat (0.0) outer boundary cell -> BTB must stay <= mapped(64) and WTW must stay >= mapped(940).
			{
				std::vector<float> flatData;
				const pl_custom_lut flatLut = buildBoundaryLut(0.0f, 0x45524834464C5401ull, flatData);
				ErMoreCase mc;
				mc.c.outputPrimaries = PL_COLOR_PRIM_BT_709;
				mc.c.scale = 1.0;
				mc.lut = &flatLut;
				const ErMoreResult res = ErRender(gpu, fixture.Renderer(), greys, mc);
				Assert::IsTrue(res.r.ok && res.r.restores >= 2);
				const auto got = Columns(res.r, static_cast<int>(codes.size()), 1.0);
				Assert::IsTrue(got[0] <= got[1] && got[1] <= got[2],
					ToWide("flat boundary cell inverted BTB above black: " + Join(got)).c_str());
				Assert::IsTrue(got[6] >= got[5] && got[5] >= got[4],
					ToWide("flat boundary cell inverted WTW below white: " + Join(got)).c_str());
			}

			// Case B: Negative (-0.05) outer boundary cell -> BTB must never fold brighter than mapped(64)
			// and WTW must never fold darker than mapped(940) (monotonicity / non-inversion invariant).
			{
				std::vector<float> negData;
				const pl_custom_lut negLut = buildBoundaryLut(-0.05f, 0x455248344E454701ull, negData);
				ErMoreCase mc;
				mc.c.outputPrimaries = PL_COLOR_PRIM_BT_709;
				mc.c.scale = 1.0;
				mc.lut = &negLut;
				const ErMoreResult res = ErRender(gpu, fixture.Renderer(), greys, mc);
				Assert::IsTrue(res.r.ok && res.r.restores >= 2);
				const auto got = Columns(res.r, static_cast<int>(codes.size()), 1.0);
				fixture.CaptureLog(nullptr);
				AssertCleanLibplaceboLogExceptPreOutputBug(log);
				Assert::IsTrue(got[0] <= got[2] && got[1] <= got[2],
					ToWide("H4: negative outer-cell slope folded BTB brighter than reference black (got " + Join(got) + ")").c_str());
				Assert::IsTrue(got[6] >= got[4] && got[5] >= got[4],
					ToWide("H4: negative outer-cell slope folded WTW darker than reference white (got " + Join(got) + ")").c_str());
			}
		}

		// T3-P1-3 + T3-P2-2: NoteDisabledHooks immediately latches HookFailed, engages Fallback(true), and
		// updates StatusShown away from "kept" even while paused (without waiting for another Prepare);
		// unowned hook IDs are ignored; Release() resets decision, fallback, mixClipsBtb, and LUT scan state.
		TEST_METHOD(ExtendedRangeStageHookFailureAndRelease)
		{
			auto space = [](enum pl_color_primaries p, enum pl_color_transfer t)
			{
				pl_color_space c{};
				c.primaries = p;
				c.transfer = t;
				return c;
			};
			const pl_color_space target = space(PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA22);
			PassTimerHook::Hook timers;
			timers.sampler.SetEveryN(4);
			timers.acc.AddGpuPassNs("VP extended range: restore", 250000);

			ExtendedRangeStage::Stage stage;
			stage.StatusShown(&timers);
			ExtendedRangeStage::Frame f;
			f.preserve = f.moreCases = true;
			pl_color_space source = space(PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA24);
			std::vector<const pl_hook*> hooks;
			Assert::IsTrue(stage.Prepare(f, source, target, hooks));
			const std::string activeStatus = stage.StatusShown(&timers);
			Assert::AreEqual(std::string("kept (GPU 0.250 ms avg per timed frame over 1 pass, 1 in 4 sampled)"), activeStatus);
			Assert::IsFalse(stage.HookFailed());
			Assert::IsFalse(stage.Fallback(true).engaged);

			// Unowned and empty disabled-hook lists must be ignored.
			const uint64_t unowned[] = { 0x1111222233334444ull, 0xdeadbeefull };
			stage.NoteDisabledHooks(nullptr, 0);
			stage.NoteDisabledHooks(unowned, 2);
			Assert::IsFalse(stage.HookFailed());
			Assert::IsFalse(stage.Fallback(true).engaged);
			Assert::AreEqual(activeStatus, stage.StatusShown(&timers));

			// Owned hook failure while paused (no subsequent Prepare call): Fallback and StatusShown update immediately.
			const uint64_t ownedLate = stage.CarryHooks().LateRestore()->signature;
			stage.NoteDisabledHooks(&ownedLate, 1);
			Assert::IsTrue(stage.HookFailed());
			Assert::IsTrue(stage.LastDecision().reason == ExtendedRange::Reason::HookFailed);
			const FallbackCatalog::Decision fb = stage.Fallback(true);
			Assert::IsTrue(fb.engaged);
			const std::string failedStatus = stage.StatusShown(&timers);
			Assert::IsFalse(failedStatus.empty());
			Assert::IsTrue(failedStatus.rfind("kept", 0) != 0, L"paused hook failure must immediately replace 'kept' status");
			Assert::AreEqual(fb.reason, failedStatus);

			// Release() resets HookFailed, LastDecision, Fallback, StatusShown, and temporal/LUT state.
			stage.Release();
			Assert::IsFalse(stage.HookFailed());
			Assert::IsTrue(stage.LastDecision().reason == ExtendedRange::Reason::Off);
			Assert::IsFalse(stage.Fallback(true).engaged);
			Assert::IsFalse(stage.MixClipsBtb());
			Assert::IsTrue(stage.StatusShown(&timers).empty());

			// Verify MixClipsBtb and LUT scan state also clear cleanly on Release().
			ErLut identity;
			identity.Build(17, 0x4552535447303031ull);
			ExtendedRangeStage::Frame mixFrame = f;
			mixFrame.temporalActive = mixFrame.temporalMixing = true;
			source = space(PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA24);
			hooks.clear();
			Assert::IsTrue(stage.Prepare(mixFrame, source, target, hooks));
			Assert::IsTrue(stage.MixClipsBtb());
			Assert::IsTrue(stage.Fallback(true).engaged);

			ExtendedRangeStage::Frame lutFrame = f;
			lutFrame.targetLut = &identity.lut;
			lutFrame.targetLutType = PL_LUT_NORMALIZED;
			source = space(PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA24);
			hooks.clear();
			Assert::IsTrue(stage.Prepare(lutFrame, source, target, hooks));
			stage.Release();
			Assert::IsFalse(stage.MixClipsBtb());
			Assert::IsFalse(stage.Fallback(true).engaged);
			Assert::IsTrue(stage.LastDecision().reason == ExtendedRange::Reason::Off);
		}

		// T3-P0-1: Letterbox/pillarbox black bars outside target.crop must stay at exact black (zero WTW/BTB smearing)
		// across LATE_GAMUT_BODY, LATE_LUT_BODY, and RESTORE_BODY, and 1088-style macroblock padding outside image.crop
		// (as well as flipped output rects) must not bleed into active pixels.
		TEST_METHOD(ExtendedRangeLetterboxBlackBarsStayClean)
		{
			using namespace ExtendedRangeGpuProbe;
			std::string log, report;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create());
			struct ScopedLogCapture
			{
				TargetLutGpuFixture* fx = nullptr;
				~ScopedLogCapture() { if (fx) fx->CaptureLog(nullptr); }
			} logGuard{ &fixture };
			pl_gpu gpu = fixture.Gpu();
			fixture.CaptureLog(&log);

			ErLut affine;
			const float a[3][3] = { { 0.94f, 0.03f, 0.01f }, { 0.02f, 0.95f, 0.02f }, { 0.01f, 0.02f, 0.96f } };
			std::memcpy(affine.a, a, sizeof(a));
			affine.Build(17, 0x45524C5442580001ull);

			const std::vector<int> extremeCodes = { 1000, 20, 1000, 20 };
			const Planes barsInput = Greys(extremeCodes, 48, 128);   // 192x128 active source

			for (int geometry = 0; geometry < 2; ++geometry)   // 0 = letterbox (top/bottom 20), 1 = pillarbox (left/right 24)
				for (int mode = 0; mode < 2; ++mode)           // 0 = LATE_GAMUT_BODY (BT.2020->709), 1 = LATE_LUT_BODY
				{
					ErMoreCase mc;
					mc.c.outputPrimaries = PL_COLOR_PRIM_BT_709;
					mc.c.scale = 1.0;
					if (geometry == 0)
					{
						mc.c.blank[1] = 20;
						mc.c.blank[3] = 20;
					}
					else
					{
						mc.c.blank[0] = 24;
						mc.c.blank[2] = 24;
					}
					if (mode == 0)
					{
						mc.c.sourcePrimaries = PL_COLOR_PRIM_BT_2020;
						mc.bt2020Matrix = true;
					}
					else
					{
						mc.lut = &affine.lut;
					}
					const ErMoreResult res = ErRender(gpu, fixture.Renderer(), barsInput, mc);
					Assert::IsTrue(res.r.ok && res.r.decision.Active() && res.r.decision.LateRestore());

					const int x0 = mc.c.blank[0], y0 = mc.c.blank[1];
					const int x1 = res.r.width - mc.c.blank[2], y1 = res.r.height - mc.c.blank[3];
					const std::string tag = std::string(geometry == 0 ? "letterbox " : "pillarbox ") + (mode == 0 ? "gamut" : "lut");

					// Every black-bar sample outside [x0..x1) x [y0..y1) must remain at studio black (code 64 +/- 1).
					if (geometry == 0)
					{
						for (int by : { 2, 10, 18, y1 + 1, y1 + 10, res.r.height - 3 })
							for (int bx : { 24, 72, 120, 168 })
								for (int ch = 0; ch < 3; ++ch)
									Assert::IsTrue(std::abs(res.r.Channel(bx, by, ch) - 64) <= 1,
										ToWide(tag + " black bar smeared at (" + std::to_string(bx) + "," + std::to_string(by) +
											") got " + std::to_string(res.r.Channel(bx, by, ch))).c_str());
					}
					else
					{
						for (int bx : { 2, 12, 22, x1 + 1, x1 + 12, res.r.width - 3 })
							for (int by : { 16, 64, 112 })
								for (int ch = 0; ch < 3; ++ch)
									Assert::IsTrue(std::abs(res.r.Channel(bx, by, ch) - 64) <= 1,
										ToWide(tag + " black bar smeared at (" + std::to_string(bx) + "," + std::to_string(by) +
											") got " + std::to_string(res.r.Channel(bx, by, ch))).c_str());
					}

					// Interior active-rect WTW and BTB columns must still preserve super-white and below-black.
					const int midY = (y0 + y1) / 2;
					const double activeW = static_cast<double>(x1 - x0);
					const int wtwX = x0 + static_cast<int>((0.5 / 4.0) * activeW);
					const int btbX = x0 + static_cast<int>((1.5 / 4.0) * activeW);
					Assert::IsTrue(res.r.Channel(wtwX, midY, 1) > 960, ToWide(tag + " active WTW lost").c_str());
					Assert::IsTrue(res.r.Channel(btbX, midY, 1) < 40, ToWide(tag + " active BTB lost").c_str());
					report += tag + ": bars=64 activeWTW=" + std::to_string(res.r.Channel(wtwX, midY, 1)) +
						" activeBTB=" + std::to_string(res.r.Channel(btbX, midY, 1)) + "\n";
				}

#if defined(_WIN64)
			// Macroblock-padding (active height 88 inside 96-row texture filled with +25.0f poison in rows 88..95)
			// across 1.5x upscale (2X2), 0.5x downscale (4X4), and vertically flipped target.crop.
			const pl_fmt fmt32 = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE | PL_FMT_CAP_LINEAR));
			Assert::IsNotNull(fmt32);
			const int srcW = 64, activeH = 88, paddedH = 96;
			std::vector<float> srcRgba(static_cast<size_t>(srcW) * paddedH * 4u, 0.0f);
			for (int y = 0; y < paddedH; ++y)
				for (int x = 0; x < srcW; ++x)
				{
					const size_t idx = (static_cast<size_t>(y) * srcW + x) * 4u;
					const float val = (y < activeH) ? (x < srcW / 2 ? 1.08f : -0.05f) : 25.0f;
					srcRgba[idx + 0] = val;
					srcRgba[idx + 1] = val;
					srcRgba[idx + 2] = val;
					srcRgba[idx + 3] = 1.0f;
				}
			struct ScopedPlTex
			{
				pl_gpu g = nullptr;
				pl_tex t = nullptr;
				~ScopedPlTex() { if (g && t) pl_tex_destroy(g, &t); }
			};
			pl_tex_params sp{};
			sp.w = srcW; sp.h = paddedH; sp.format = fmt32; sp.sampleable = true; sp.initial_data = srcRgba.data();
			ScopedPlTex srcTexGuard{ gpu, pl_tex_create(gpu, &sp) };
			pl_tex srcTex = srcTexGuard.t;
			Assert::IsNotNull(srcTex);

			for (int variant = 0; variant < 3; ++variant)   // 0 = 1.5x upscale, 1 = 0.5x downscale, 2 = flipped 0.5x downscale
			{
				const int dstW = variant == 0 ? 96 : 32;
				const int dstH = variant == 0 ? 132 : 44;
				pl_tex_params dp{};
				dp.w = dstW; dp.h = dstH; dp.format = fmt32; dp.renderable = true; dp.host_readable = true;
				ScopedPlTex dstTexGuard{ gpu, pl_tex_create(gpu, &dp) };
				pl_tex dstTex = dstTexGuard.t;
				Assert::IsNotNull(dstTex);

				pl_frame image{};
				image.num_planes = 1;
				image.planes[0].texture = srcTex;
				image.planes[0].components = 4;
				for (int c = 0; c < 4; ++c) image.planes[0].component_mapping[c] = c;
				image.repr.sys = PL_COLOR_SYSTEM_RGB;
				image.repr.levels = PL_COLOR_LEVELS_FULL;
				image.repr.alpha = PL_ALPHA_NONE;
				image.color.primaries = PL_COLOR_PRIM_BT_709;
				image.color.transfer = PL_COLOR_TRC_GAMMA22;
				image.crop = { 0.0f, 0.0f, static_cast<float>(srcW), static_cast<float>(activeH) };

				pl_frame target = image;
				target.planes[0].texture = dstTex;
				target.color.primaries = PL_COLOR_PRIM_DISPLAY_P3;
				target.color.transfer = PL_COLOR_TRC_GAMMA22;
				target.crop = (variant == 2)
					? pl_rect2df{ 0.0f, static_cast<float>(dstH), static_cast<float>(dstW), 0.0f }
					: pl_rect2df{ 0.0f, 0.0f, static_cast<float>(dstW), static_cast<float>(dstH) };

				const ExtendedRange::Decision d = ExtendedRange::Decide(true, ExtendedRange::Settings{}, image.color, target.color,
					nullptr, PL_LUT_UNKNOWN);
				Assert::IsTrue(d.Active());
				ExtendedRange::Hooks hooks;
				struct ScopedErHooks
				{
					ExtendedRange::Hooks* h = nullptr;
					~ScopedErHooks() { if (h) h->Release(); }
				} hooksGuard{ &hooks };
				std::vector<const pl_hook*> hookList;
				ExtendedRange::Prepare(d, hooks, image.color, target.color, hookList, true);

				pl_render_params rparams = pl_render_default_params;
				rparams.dither_params = nullptr;
				rparams.error_diffusion = nullptr;
				rparams.hooks = hookList.data();
				rparams.num_hooks = hookList.size();
				Assert::IsTrue(pl_render_image(fixture.Renderer(), &image, &target, &rparams));
				pl_gpu_finish(gpu);

				std::vector<float> out(static_cast<size_t>(dstW) * dstH * 4u, 0.0f);
				pl_tex_transfer_params dl{};
				dl.tex = dstTex; dl.ptr = out.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl));

				// Check bottom-edge (and top-edge for flipped) pixels never absorb +25.0f padding poison.
				for (int y : { 0, dstH / 2, dstH - 1 })
				{
					const float wtwSample = out[(static_cast<size_t>(y) * dstW + dstW / 4) * 4u + 1];
					const float btbSample = out[(static_cast<size_t>(y) * dstW + (3 * dstW) / 4) * 4u + 1];
					Assert::IsTrue(std::isfinite(wtwSample) && wtwSample > 1.05f && wtwSample < 1.12f,
						ToWide("padding poison leaked into WTW edge row y=" + std::to_string(y) + " got " + std::to_string(wtwSample)).c_str());
					Assert::IsTrue(std::isfinite(btbSample) && btbSample < -0.03f && btbSample > -0.08f,
						ToWide("padding poison leaked into BTB edge row y=" + std::to_string(y) + " got " + std::to_string(btbSample)).c_str());
				}
			}
#endif

			fixture.CaptureLog(nullptr);
			Logger::WriteMessage(report.c_str());
			AssertCleanLibplaceboLogExceptPreOutputBug(log);
		}

		// T3-P0-2: BT.2020 -> BT.709 + calibration LUT (d.gamutClip == true) must relative-colorimetric clip
		// legal [0, 1]^3 saturated BT.2020 primaries without creating fake negative BTB remainders, and
		// LATE_GAMUT_BODY must never sign-invert single-channel BTB into positive glowing magenta or single-channel
		// WTW into negative fake BTB via off-diagonal matrix entries.
		TEST_METHOD(ExtendedRangeWideGamutLutSaturatedAndSubBlackCrossTalk)
		{
			using namespace ExtendedRangeGpuProbe;
			std::string log, report;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create());
			struct ScopedLogCapture
			{
				TargetLutGpuFixture* fx = nullptr;
				~ScopedLogCapture() { if (fx) fx->CaptureLog(nullptr); }
			} logGuard{ &fixture };
			pl_gpu gpu = fixture.Gpu();
			fixture.CaptureLog(&log);

			ErLut identity;
			identity.Build(17, 0x455247434C500001ull);
			const double kr = 0.2627, kb = 0.0593;

			// 1. Wide gamut + LUT (d.gamutClip == true): saturated legal [0, 1]^3 BT.2020 primaries + genuine BTB/WTW greys.
			{
				const std::vector<Patch> lutPatches = {
					ErPatch(0.0, 1.0, 0.0, kr, kb),       // pure BT.2020 green (off-diagonal M_rg = -0.5876)
					ErPatch(1.0, 0.0, 0.0, kr, kb),       // pure BT.2020 red   (off-diagonal M_gr = -0.1246)
					ErPatch(0.0, 0.0, 1.0, kr, kb),       // pure BT.2020 blue  (off-diagonal M_rb = -0.0728)
					ErPatch(-0.05, -0.05, -0.05, kr, kb), // genuine neutral BTB
					ErPatch(1.08, 1.08, 1.08, kr, kb),    // genuine neutral WTW
				};
				const Planes lutPlanes = Patches(lutPatches, 32, 16);
				ErMoreCase mc;
				mc.c.sourcePrimaries = PL_COLOR_PRIM_BT_2020;
				mc.c.outputPrimaries = PL_COLOR_PRIM_BT_709;
				mc.bt2020Matrix = true;
				mc.lut = &identity.lut;
				const ErMoreResult res = ErRender(gpu, fixture.Renderer(), lutPlanes, mc);
				Assert::IsTrue(res.r.ok && res.r.decision.Active() && res.r.decision.gamutClip && res.r.restores >= 2);
				const int y = res.r.height / 2;
				for (size_t i = 0; i < 3; ++i)
				{
					const int x = static_cast<int>(i * 32 + 16);
					for (int ch = 0; ch < 3; ++ch)
					{
						const int got = res.r.Channel(x, y, ch);
						Assert::IsTrue(got >= 63 && got <= 941,
							ToWide("gamutClip primary " + std::to_string(i) + " ch " + std::to_string(ch) +
								" produced fake BTB/WTW code " + std::to_string(got)).c_str());
					}
				}
				Assert::IsTrue(res.r.Channel(3 * 32 + 16, y, 1) < 30, L"gamutClip neutral BTB must still be preserved");
				Assert::IsTrue(res.r.Channel(4 * 32 + 16, y, 1) > 1000, L"gamutClip neutral WTW must still be preserved");
			}

			// 2. Wide gamut without LUT (LATE_GAMUT_BODY): sub-black (64, 20, 64) and saturated super-white (1019, 64, 64).
			{
				const double btbG = (20.0 - 64.0) / 876.0;
				const double wtwR = (1019.0 - 64.0) / 876.0;
				const std::vector<Patch> gamutPatches = {
					ErPatch(0.0, btbG, 0.0, kr, kb),   // sub-black green: R and B must stay <= 65 (no +35-code magenta glow)
					ErPatch(wtwR, 0.0, 0.0, kr, kb),   // super-white red: G and B must stay >= 63 (no -103-code fake BTB)
				};
				const Planes gamutPlanes = Patches(gamutPatches, 32, 16);
				ErMoreCase mc;
				mc.c.sourcePrimaries = PL_COLOR_PRIM_BT_2020;
				mc.c.outputPrimaries = PL_COLOR_PRIM_BT_709;
				mc.bt2020Matrix = true;
				const ErMoreResult res = ErRender(gpu, fixture.Renderer(), gamutPlanes, mc);
				Assert::IsTrue(res.r.ok && res.r.decision.Active() && res.r.decision.libplaceboMapsPrimaries && res.r.restores >= 1);
				const int y = res.r.height / 2;

				const int rSub = res.r.Channel(16, y, 0), gSub = res.r.Channel(16, y, 1), bSub = res.r.Channel(16, y, 2);
				report += "sub-black (64,20,64) -> (" + std::to_string(rSub) + "," + std::to_string(gSub) + "," + std::to_string(bSub) + ")\n";
				Assert::IsTrue(rSub <= 65 && bSub <= 65 && gSub < 30,
					ToWide("sub-black green cross-talk glowed magenta: " + report).c_str());

				const int rSup = res.r.Channel(48, y, 0), gSup = res.r.Channel(48, y, 1), bSup = res.r.Channel(48, y, 2);
				report += "super-white (1019,64,64) -> (" + std::to_string(rSup) + "," + std::to_string(gSup) + "," + std::to_string(bSup) + ")\n";
				Assert::IsTrue(rSup > 1000 && gSup >= 63 && bSup >= 63,
					ToWide("super-white red created fake BTB in G/B: " + report).c_str());
			}

			fixture.CaptureLog(nullptr);
			Logger::WriteMessage(report.c_str());
			AssertCleanLibplaceboLogExceptPreOutputBug(log);
		}

		// T3-P1-1 + T3-P1-2 + T3-P2-1 + T4-P1-4:
		// - Additive 3-axis LUT extrapolation agrees with auto-calibration end slopes and applies continuous directional clamping across s.r = 0,
		// - Non-finite NaN/Inf inputs & LUT knots sanitize cleanly without 3x3 NaN bilinear bloom,
		// - Independent ITU-R BT.1886 & IEC 61966-2-1 sRGB reference formulas match ToLinear/FromLinear,
		// - HLG (PL_COLOR_TRC_HLG) passthrough decision & GPU downscale preserve BTB/WTW,
		// - RGBA alpha (0.37f) survives Restore / LateRestore and Hooks recreates cleanly across two D3D11 devices.
		TEST_METHOD(ExtendedRangePreservesRgbaAlphaAndSanitizesNonFinite)
		{
			// 1. Independent ITU-R BT.1886 & IEC 61966-2-1 sRGB reference formulas (no self-oracle).
			{
				const double b = 0.0596;
				const ExtendedRange::Transfer bt1886{ ExtendedRange::TransferKind::Bt1886, static_cast<float>(b) };
				const ExtendedRange::Transfer srgb{ ExtendedRange::TransferKind::Srgb, 0.0f };
				const double k1886 = std::pow(b, 2.4);
				const double span1886 = std::pow(1.0 + b, 2.4) - k1886;
				for (double v : { -0.08, -0.02, 0.0, 0.015, 0.04045, 0.25, 0.5, 0.9, 1.0, 1.09, 1.18 })
				{
					const double sgn = v < 0.0 ? -1.0 : 1.0;
					const double av = std::fabs(v);
					const double refBt1886 = sgn * ((std::pow(av + b, 2.4) - k1886) / span1886);
					const double refSrgb = sgn * (av <= 0.04045 ? av / 12.92 : std::pow((av + 0.055) / 1.055, 2.4));
					Assert::AreEqual(refBt1886, ExtendedRange::ToLinear(bt1886, v), 1e-6);
					Assert::AreEqual(v, ExtendedRange::FromLinear(bt1886, refBt1886), 1e-6);
					Assert::AreEqual(refSrgb, ExtendedRange::ToLinear(srgb, v), 1e-6);
					Assert::AreEqual(v, ExtendedRange::FromLinear(srgb, refSrgb), 1e-6);
				}
				// Zero-gamma safety guard in FromLinear(Power, 0.0f).
				const ExtendedRange::Transfer zeroPow{ ExtendedRange::TransferKind::Power, 0.0f };
				Assert::IsTrue(std::isfinite(ExtendedRange::FromLinear(zeroPow, 0.5)));
			}

			// 2. Coupled 3D gamut .cube LUT continuous directional clamping (zero C0 cliff across s.r = -1e-4 -> 0 -> +1e-4),
			//    auto-calibration additive 3-axis end-slope agreement (DisplayModel::BuildLut contract),
			//    and CPU NaN/Inf input & LUT knot finiteness guards.
			const int lutN = 17;
			std::vector<float> p3To709Data(static_cast<size_t>(lutN) * lutN * lutN * 3u, 0.0f);
			const pl_matrix3x3 mP3To709 = pl_get_color_mapping_matrix(
				pl_raw_primaries_get(PL_COLOR_PRIM_DISPLAY_P3),
				pl_raw_primaries_get(PL_COLOR_PRIM_BT_709),
				PL_INTENT_RELATIVE_COLORIMETRIC);
			for (int b = 0; b < lutN; ++b)
				for (int g = 0; g < lutN; ++g)
					for (int r = 0; r < lutN; ++r)
					{
						const double lin[3] = {
							std::pow(static_cast<double>(r) / (lutN - 1), 2.4),
							std::pow(static_cast<double>(g) / (lutN - 1), 2.4),
							std::pow(static_cast<double>(b) / (lutN - 1), 2.4)
						};
						const size_t idx = (static_cast<size_t>(b) * lutN + g) * lutN + r;
						for (int row = 0; row < 3; ++row)
						{
							const double mapped = mP3To709.m[row][0] * lin[0] + mP3To709.m[row][1] * lin[1] + mP3To709.m[row][2] * lin[2];
							const double clamped = (std::min)(1.0, (std::max)(0.0, mapped));
							p3To709Data[idx * 3u + row] = static_cast<float>(std::pow(clamped, 1.0 / 2.4));
						}
					}
			pl_custom_lut p3Cube{};
			p3Cube.signature = 0x4552503343554245ull;
			p3Cube.size[0] = p3Cube.size[1] = p3Cube.size[2] = lutN;
			p3Cube.data = p3To709Data.data();
			ExtendedRange::LutView p3View{ { lutN, lutN, lutN }, p3To709Data.data() };

			// (2a) Continuous directional clamping across s.r = -1e-4 -> 0 -> +1e-4 when off-diagonal s_g.r = -0.25 pulls backwards.
			{
				auto evalCoupledSlope = [](float srDiag, bool upper, float out[3])
				{
					std::vector<float> coupled(2u * 2u * 2u * 3u, 0.0f);
					for (int b = 0; b < 2; ++b)
						for (int g = 0; g < 2; ++g)
							for (int r = 0; r < 2; ++r)
							{
								const size_t idx = (static_cast<size_t>(b) * 2u + g) * 2u + r;
								coupled[idx * 3u + 0] = 0.5f + 0.4f * r;
								coupled[idx * 3u + 1] = 0.1f + 0.8f * g;
								coupled[idx * 3u + 2] = 0.1f + 0.8f * b;
							}
					if (upper)
					{
						// Corner (1, 1, b): base R = 0.9, step along R has slope srDiag, step along G has negative off-diagonal -0.25 in R.
						for (int b = 0; b < 2; ++b)
						{
							coupled[((b * 2 + 1) * 2 + 1) * 3 + 0] = 0.90f;
							coupled[((b * 2 + 1) * 2 + 0) * 3 + 0] = 0.90f - srDiag;
							coupled[((b * 2 + 0) * 2 + 1) * 3 + 0] = 0.90f - (-0.25f);
						}
						const ExtendedRange::LutView view{ { 2, 2, 2 }, coupled.data() };
						const float probe[3] = { 1.02f, 1.10f, 0.50f };
						ExtendedRange::LutExtrapolate(view, probe, out);
					}
					else
					{
						// Corner (0, 0, b): base R = 0.1, step along R has slope srDiag, step along G has negative off-diagonal -0.25 in R.
						for (int b = 0; b < 2; ++b)
						{
							coupled[((b * 2 + 0) * 2 + 0) * 3 + 0] = 0.10f;
							coupled[((b * 2 + 0) * 2 + 1) * 3 + 0] = 0.10f + srDiag;
							coupled[((b * 2 + 1) * 2 + 0) * 3 + 0] = 0.10f + (-0.25f);
						}
						const ExtendedRange::LutView view{ { 2, 2, 2 }, coupled.data() };
						const float probe[3] = { -0.02f, -0.10f, 0.50f };
						ExtendedRange::LutExtrapolate(view, probe, out);
					}
				};
				float outNeg[3]{}, outZero[3]{}, outPos[3]{};
				evalCoupledSlope(-1e-4f, true, outNeg);
				evalCoupledSlope(0.0f, true, outZero);
				evalCoupledSlope(+1e-4f, true, outPos);
				Assert::IsTrue(outNeg[0] >= 0.90f && outZero[0] >= 0.90f && outPos[0] >= 0.90f,
					L"WTW active axis folded backwards below boundary value");
				Assert::IsTrue(std::fabs(outPos[0] - outZero[0]) < 1e-4f && std::fabs(outZero[0] - outNeg[0]) < 1e-4f,
					L"C0 cliff detected across s.r = 0 on WTW directional clamp");

				evalCoupledSlope(-1e-4f, false, outNeg);
				evalCoupledSlope(0.0f, false, outZero);
				evalCoupledSlope(+1e-4f, false, outPos);
				Assert::IsTrue(outNeg[0] <= 0.10f && outZero[0] <= 0.10f && outPos[0] <= 0.10f,
					L"BTB active axis folded backwards above boundary value");
				Assert::IsTrue(std::fabs(outPos[0] - outZero[0]) < 1e-4f && std::fabs(outZero[0] - outNeg[0]) < 1e-4f,
					L"C0 cliff detected across s.r = 0 on BTB directional clamp");
			}

			// (2b) Auto-calibration additive 3-axis end-slope contract (DisplayModel::BuildLut):
			//      modifying only the three 1-axis neighbours of (N-1,N-1,N-1) and (0,0,0) reproduces
			//      sum_{a=0}^2 slope_a within 1e-6.
			{
				std::vector<float> calData(static_cast<size_t>(lutN) * lutN * lutN * 3u, 0.0f);
				const float scale = 1.0f / static_cast<float>(lutN - 1);
				for (int b = 0; b < lutN; ++b)
					for (int g = 0; g < lutN; ++g)
						for (int r = 0; r < lutN; ++r)
						{
							const size_t idx = (static_cast<size_t>(b) * lutN + g) * lutN + r;
							calData[idx * 3u + 0] = 0.04f + 0.92f * (r * scale);
							calData[idx * 3u + 1] = 0.04f + 0.92f * (g * scale);
							calData[idx * 3u + 2] = 0.04f + 0.92f * (b * scale);
						}
				const float slopeHigh[3] = { 0.84f, 0.87f, 0.90f };
				const float slopeLow[3] = { 0.75f, 0.78f, 0.81f };
				// Split target neutral slope across the 3 axial neighbours of white (16,16,16) and black (0,0,0),
				// leaving interior diagonal knots (15,15,15) and (1,1,1) untouched (exact DisplayModel::BuildLut encoding).
				const int last = lutN - 1;
				const size_t whiteIdx = (static_cast<size_t>(last) * lutN + last) * lutN + last;
				const size_t highAxisIdx[3] = {
					(static_cast<size_t>(last) * lutN + last) * lutN + (last - 1),
					(static_cast<size_t>(last) * lutN + (last - 1)) * lutN + last,
					(static_cast<size_t>(last - 1) * lutN + last) * lutN + last
				};
				const size_t lowAxisIdx[3] = { 1u, static_cast<size_t>(lutN), static_cast<size_t>(lutN) * lutN };
				for (int a = 0; a < 3; ++a)
					for (int ch = 0; ch < 3; ++ch)
					{
						const float shareHigh = (a == ch ? 0.80f : 0.10f) * slopeHigh[ch] * scale;
						const float shareLow = (a == ch ? 0.80f : 0.10f) * slopeLow[ch] * scale;
						calData[highAxisIdx[a] * 3u + ch] = calData[whiteIdx * 3u + ch] - shareHigh;
						calData[lowAxisIdx[a] * 3u + ch] = calData[ch] + shareLow;
					}
				const ExtendedRange::LutView calView{ { lutN, lutN, lutN }, calData.data() };
				const float over[3] = { 1.06f, 1.06f, 1.06f };
				const float under[3] = { -0.05f, -0.05f, -0.05f };
				float gotHigh[3]{}, gotLow[3]{};
				ExtendedRange::LutExtrapolate(calView, over, gotHigh);
				ExtendedRange::LutExtrapolate(calView, under, gotLow);
				for (int ch = 0; ch < 3; ++ch)
				{
					Assert::AreEqual(calData[whiteIdx * 3u + ch] + 0.06f * slopeHigh[ch], gotHigh[ch], 1e-6f);
					Assert::AreEqual(calData[ch] - 0.05f * slopeLow[ch], gotLow[ch], 1e-6f);
				}
			}
			{
				const float qnan = (std::numeric_limits<float>::quiet_NaN)();
				const float pinf = (std::numeric_limits<float>::infinity)();
				const float badIn[3] = { pinf, qnan, -pinf };
				float out[3]{ 1.0f, 1.0f, 1.0f };
				ExtendedRange::LutExtrapolate(p3View, badIn, out);
				Assert::IsTrue(std::isfinite(out[0]) && std::isfinite(out[1]) && std::isfinite(out[2]));

				std::vector<float> nanLutData = p3To709Data;
				nanLutData[((16u * lutN + 16u) * lutN + 15u) * 3u + 0u] = qnan;
				const ExtendedRange::LutView nanView{ { lutN, lutN, lutN }, nanLutData.data() };
				const float wtwIn[3] = { 1.08f, 1.0f, 1.0f };
				ExtendedRange::LutExtrapolate(nanView, wtwIn, out);
				Assert::IsTrue(std::isfinite(out[0]) && std::isfinite(out[1]) && std::isfinite(out[2]));
				Assert::AreEqual(1.0f, out[0], 1e-4f);
			}

#if defined(_WIN64)
			// 3. GPU checks across two independent D3D11 devices:
			//    - RGBA alpha = 0.37f preserved across Restore, LateRestore (LUT), and LateRestore (gamut),
			//    - GPU neutral WTW 1.09f on clamped P3->BT.709 .cube stays neutral,
			//    - +Inf / NaN source texel does not bloom into 3x3 NaN neighbours under 1.5x 2X2 upscale,
			//    - HLG passthrough preserves BTB/WTW across 0.5x downscale,
			//    - Same Hooks instance releases cleanly on device 1 and recreates textures/3D LUT on device 2.
			pl_log_params logParams{};
			logParams.log_level = PL_LOG_ERR;
			struct ScopedPlLog
			{
				pl_log l = nullptr;
				~ScopedPlLog() { if (l) pl_log_destroy(&l); }
			} logGuard{ pl_log_create(PL_API_VER, &logParams) };
			pl_log plLog = logGuard.l;
			ExtendedRange::Hooks sharedHooks;

			for (int devIdx = 0; devIdx < 2; ++devIdx)
			{
				std::string devName;
				const pl_d3d11_params devParams = ExtendedRangeGpuProbe::TestDeviceParams(&devName);
				struct ScopedPlDevice
				{
					pl_d3d11 d3d = nullptr;
					pl_renderer renderer = nullptr;
					ExtendedRange::Hooks* hooks = nullptr;
					~ScopedPlDevice()
					{
						if (hooks) hooks->Release();
						if (renderer) pl_renderer_destroy(&renderer);
						if (d3d) pl_d3d11_destroy(&d3d);
					}
				} devGuard;
				devGuard.hooks = &sharedHooks;
				devGuard.d3d = pl_d3d11_create(plLog, &devParams);
				Assert::IsNotNull(devGuard.d3d, L"Could not create D3D11 test device");
				pl_gpu gpu = devGuard.d3d->gpu;
				devGuard.renderer = pl_renderer_create(plLog, gpu);
				pl_renderer renderer = devGuard.renderer;
				Assert::IsNotNull(renderer);
				const pl_fmt fmt32 = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
					static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE | PL_FMT_CAP_LINEAR));
				Assert::IsNotNull(fmt32);

				auto runRgbaCase = [&](enum pl_color_primaries srcP, enum pl_color_transfer srcT,
					enum pl_color_primaries dstP, enum pl_color_transfer dstT,
					const pl_custom_lut* lut, int srcW, int srcH, int dstW, int dstH,
					const std::vector<float>& srcPixels) -> std::vector<float>
				{
					struct ScopedPlTex
					{
						pl_gpu g = nullptr;
						pl_tex t = nullptr;
						~ScopedPlTex() { if (g && t) pl_tex_destroy(g, &t); }
					};
					pl_tex_params sp{};
					sp.w = srcW; sp.h = srcH; sp.format = fmt32; sp.sampleable = true; sp.initial_data = srcPixels.data();
					pl_tex_params dp{};
					dp.w = dstW; dp.h = dstH; dp.format = fmt32; dp.renderable = true; dp.host_readable = true;
					ScopedPlTex srcTexGuard{ gpu, pl_tex_create(gpu, &sp) };
					ScopedPlTex dstTexGuard{ gpu, pl_tex_create(gpu, &dp) };
					pl_tex srcTex = srcTexGuard.t;
					pl_tex dstTex = dstTexGuard.t;
					Assert::IsNotNull(srcTex);
					Assert::IsNotNull(dstTex);

					pl_frame image{};
					image.num_planes = 1;
					image.planes[0].texture = srcTex;
					image.planes[0].components = 4;
					for (int c = 0; c < 4; ++c) image.planes[0].component_mapping[c] = c;
					image.repr.sys = PL_COLOR_SYSTEM_RGB;
					image.repr.levels = PL_COLOR_LEVELS_FULL;
					image.repr.alpha = PL_ALPHA_INDEPENDENT;
					image.color.primaries = srcP;
					image.color.transfer = srcT;
					image.crop = { 0.0f, 0.0f, static_cast<float>(srcW), static_cast<float>(srcH) };

					pl_frame target = image;
					target.planes[0].texture = dstTex;
					target.color.primaries = dstP;
					target.color.transfer = dstT;
					target.crop = { 0.0f, 0.0f, static_cast<float>(dstW), static_cast<float>(dstH) };
					if (lut)
					{
						target.lut = const_cast<pl_custom_lut*>(lut);
						target.lut_type = PL_LUT_NORMALIZED;
					}

					const ExtendedRange::Decision d = ExtendedRange::Decide(true, ExtendedRange::Settings{},
						image.color, target.color, lut, lut ? PL_LUT_NORMALIZED : PL_LUT_UNKNOWN);
					Assert::IsTrue(d.Active());
					std::vector<const pl_hook*> hookList;
					ExtendedRange::Prepare(d, sharedHooks, image.color, target.color, hookList, true);

					pl_render_params rparams = pl_render_default_params;
					rparams.dither_params = nullptr;
					rparams.error_diffusion = nullptr;
					rparams.peak_detect_params = nullptr;
					rparams.background_transparency = 1.0f;
#if defined(PL_RENDER_PARAMS_FBO_FLOAT32)
					rparams.fbo_float32 = true;
#endif
#if defined(PL_RENDER_PARAMS_OUTPUT_FBO_FLOAT32)
					rparams.output_fbo_float32 = true;
#endif
					rparams.hooks = hookList.data();
					rparams.num_hooks = hookList.size();
					Assert::IsTrue(pl_render_image(renderer, &image, &target, &rparams));
					Assert::AreEqual(0, pl_renderer_get_errors(renderer).num_disabled_hooks);
					pl_gpu_finish(gpu);

					std::vector<float> out(static_cast<size_t>(dstW) * dstH * 4u, 0.0f);
					pl_tex_transfer_params dl{};
					dl.tex = dstTex; dl.ptr = out.data();
					Assert::IsTrue(pl_tex_download(gpu, &dl));
					return out;
				};

				// (a) RGBA alpha = 0.37f + GPU == CPU LutExtrapolate parity through clamped P3->BT.709 .cube LUT (Restore + LateRestore LUT).
				{
					const float probe[3] = { 1.08f, 1.02f, -0.04f };
					float expected[3]{};
					ExtendedRange::LutExtrapolate(p3View, probe, expected);
					std::vector<float> px(8u * 8u * 4u, 0.0f);
					for (size_t i = 0; i < 8u * 8u; ++i)
					{
						px[i * 4u + 0] = probe[0];
						px[i * 4u + 1] = probe[1];
						px[i * 4u + 2] = probe[2];
						px[i * 4u + 3] = 0.37f;
					}
					const std::vector<float> out = runRgbaCase(
						PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA24,
						PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA24,
						&p3Cube, 8, 8, 8, 8, px);
					const size_t mid = (4u * 8u + 4u) * 4u;
					for (int ch = 0; ch < 3; ++ch)
						Assert::AreEqual(expected[ch], out[mid + ch], 2e-3f, L"GPU vs CPU LutExtrapolate mismatch on clamped .cube");
					Assert::IsTrue(out[mid + 0] >= 1.0f && out[mid + 1] >= 1.0f && out[mid + 2] <= 0.0f,
						L"GPU directional clamp allowed active OOB channel to fold backwards across 0..1");
					Assert::AreEqual(0.37f, out[mid + 3], 1e-4f, L"RGBA alpha must survive Restore + LateRestore (LUT)");
				}

				if (devIdx == 0)
				{
					// (b) RGBA alpha = 0.37f through LateRestore (gamut: BT.2020 -> BT.709) & plain Restore (BT.709 -> P3).
					std::vector<float> px(8u * 8u * 4u, 0.0f);
					for (size_t i = 0; i < 8u * 8u; ++i)
					{
						px[i * 4u + 0] = 1.07f;
						px[i * 4u + 1] = 0.50f;
						px[i * 4u + 2] = -0.04f;
						px[i * 4u + 3] = 0.37f;
					}
					const std::vector<float> outGamut = runRgbaCase(
						PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_GAMMA22,
						PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA22,
						nullptr, 8, 8, 8, 8, px);
					const std::vector<float> outScaled = runRgbaCase(
						PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA22,
						PL_COLOR_PRIM_DISPLAY_P3, PL_COLOR_TRC_GAMMA22,
						nullptr, 8, 8, 8, 8, px);
					const size_t mid = (4u * 8u + 4u) * 4u;
					Assert::AreEqual(0.37f, outGamut[mid + 3], 1e-4f, L"RGBA alpha must survive LateRestore (gamut)");
					Assert::AreEqual(0.37f, outScaled[mid + 3], 1e-4f, L"RGBA alpha must survive RestoreTexture");
					Assert::IsTrue(outGamut[mid + 0] > 1.05f && outGamut[mid + 2] < -0.02f);

					// (c) +Inf / NaN texel sanitization under 1.5x upscale (2X2 bilinear remainder filter): zero NaN bloom.
					std::vector<float> infPx(16u * 16u * 4u, 0.5f);
					for (size_t i = 0; i < 16u * 16u; ++i) infPx[i * 4u + 3] = 0.37f;
					const size_t bad = (8u * 16u + 8u) * 4u;
					infPx[bad + 0] = (std::numeric_limits<float>::infinity)();
					infPx[bad + 1] = (std::numeric_limits<float>::quiet_NaN)();
					infPx[bad + 2] = -(std::numeric_limits<float>::infinity)();
					const std::vector<float> outInf = runRgbaCase(
						PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA22,
						PL_COLOR_PRIM_DISPLAY_P3, PL_COLOR_TRC_GAMMA24,
						nullptr, 16, 16, 24, 24, infPx);
					for (float v : outInf)
						Assert::IsTrue(std::isfinite(v), L"non-finite source texel bloomed NaN/Inf into output");

					// (d) HLG (PL_COLOR_TRC_HLG) passthrough preserves BTB (-0.05) and WTW (1.08) across 0.5x downscale.
					std::vector<float> hlgPx(16u * 16u * 4u, 0.0f);
					for (int y = 0; y < 16; ++y)
						for (int x = 0; x < 16; ++x)
						{
							const size_t i = (static_cast<size_t>(y) * 16u + x) * 4u;
							const float val = x < 8 ? -0.05f : 1.08f;
							hlgPx[i + 0] = hlgPx[i + 1] = hlgPx[i + 2] = val;
							hlgPx[i + 3] = 0.37f;
						}
					const std::vector<float> outHlg = runRgbaCase(
						PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_HLG,
						PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_HLG,
						nullptr, 16, 16, 8, 8, hlgPx);
					Assert::AreEqual(-0.05f, outHlg[(4u * 8u + 1u) * 4u + 1], 2e-3f, L"HLG passthrough BTB lost on downscale");
					Assert::AreEqual(1.08f, outHlg[(4u * 8u + 6u) * 4u + 1], 2e-3f, L"HLG passthrough WTW lost on downscale");
					Assert::AreEqual(0.37f, outHlg[(4u * 8u + 6u) * 4u + 3], 1e-4f, L"HLG passthrough RGBA alpha lost");
				}

				Assert::IsTrue(sharedHooks.HoldsTextures());
				sharedHooks.Release();
				Assert::IsFalse(sharedHooks.HoldsTextures());
			}
#endif
		}

		// T3-P2-1: External [0, 1]-clamped wide-to-narrow gamut .cube 3D LUTs (33^3 P3-D65 -> BT.709 in gamma 2.4
		// and sRGB, and BT.2020 -> BT.709 in gamma 2.4) must extrapolate neutral WTW (code 1019) and neutral BTB
		// (code 20) without pink/yellow/cyan tint (CPU spread < 1e-4f, GPU spread <= 1 code, GPU == CPU <= 1 code
		// across neutral, multi-axis chromatic, and mixed-sign probes), while non-D65 / unclamped calibrated LUTs
		// (DisplayModel::BuildLut contract) preserve exact additive 3-axis end slopes within 1e-6f.
		TEST_METHOD(ExtendedRangeClampedGamutCubePreservesNeutralBtbWtw)
		{
			using namespace ExtendedRangeGpuProbe;
			const int lutN = 33;
			const ExtendedRange::Transfer srgbTrc{ ExtendedRange::TransferKind::Srgb, 0.0f };
			const ExtendedRange::Transfer pow24Trc{ ExtendedRange::TransferKind::Power, 2.4f };

			auto buildClampedGamutCube = [&](enum pl_color_primaries srcPrim, const ExtendedRange::Transfer& trc,
				uint64_t sig, std::vector<float>& outData) -> pl_custom_lut
			{
				const pl_matrix3x3 m = pl_get_color_mapping_matrix(
					pl_raw_primaries_get(srcPrim),
					pl_raw_primaries_get(PL_COLOR_PRIM_BT_709),
					PL_INTENT_RELATIVE_COLORIMETRIC);
				outData.assign(static_cast<size_t>(lutN) * lutN * lutN * 3u, 0.0f);
				for (int b = 0; b < lutN; ++b)
					for (int g = 0; g < lutN; ++g)
						for (int r = 0; r < lutN; ++r)
						{
							const double lin[3] = {
								ExtendedRange::ToLinear(trc, static_cast<double>(r) / (lutN - 1)),
								ExtendedRange::ToLinear(trc, static_cast<double>(g) / (lutN - 1)),
								ExtendedRange::ToLinear(trc, static_cast<double>(b) / (lutN - 1))
							};
							const size_t idx = (static_cast<size_t>(b) * lutN + g) * lutN + r;
							for (int row = 0; row < 3; ++row)
							{
								const double mapped = m.m[row][0] * lin[0] + m.m[row][1] * lin[1] + m.m[row][2] * lin[2];
								const double clamped = (std::min)(1.0, (std::max)(0.0, mapped));
								outData[idx * 3u + row] = static_cast<float>(ExtendedRange::FromLinear(trc, clamped));
							}
						}
				pl_custom_lut lut{};
				lut.signature = sig;
				lut.size[0] = lut.size[1] = lut.size[2] = lutN;
				lut.data = outData.data();
				return lut;
			};

			std::vector<float> p3PowData, p3SrgbData, bt2020PowData;
			const pl_custom_lut p3PowLut = buildClampedGamutCube(PL_COLOR_PRIM_DISPLAY_P3, pow24Trc, 0x4552543332310001ull, p3PowData);
			const pl_custom_lut p3SrgbLut = buildClampedGamutCube(PL_COLOR_PRIM_DISPLAY_P3, srgbTrc, 0x4552543332310002ull, p3SrgbData);
			const pl_custom_lut bt2020PowLut = buildClampedGamutCube(PL_COLOR_PRIM_BT_2020, pow24Trc, 0x4552543332310003ull, bt2020PowData);

			const struct CubeCase
			{
				const char* name;
				const pl_custom_lut* lut;
				const float* data;
			} cubes[] = {
				{ "P3->709 g2.4 33^3", &p3PowLut, p3PowData.data() },
				{ "P3->709 sRGB 33^3", &p3SrgbLut, p3SrgbData.data() },
				{ "2020->709 g2.4 33^3", &bt2020PowLut, bt2020PowData.data() },
			};

			const float wtwGrey = static_cast<float>((1019.0 - 64.0) / 876.0);
			const float btbGrey = static_cast<float>((20.0 - 64.0) / 876.0);

			// 1. CPU verification: neutral WTW 1019 & BTB 20 stay neutral (< 1e-4f spread) across all 3 clamped .cube LUTs.
			for (const auto& cube : cubes)
			{
				const ExtendedRange::LutView view{ { lutN, lutN, lutN }, cube.data };
				for (float grey : { wtwGrey, btbGrey })
				{
					const float in[3] = { grey, grey, grey };
					float out[3]{};
					ExtendedRange::LutExtrapolate(view, in, out);
					const float hi = (std::max)(out[0], (std::max)(out[1], out[2]));
					const float lo = (std::min)(out[0], (std::min)(out[1], out[2]));
					Assert::IsTrue(hi - lo < 1e-4f,
						ToWide(std::string(cube.name) + " CPU neutral spread " + std::to_string(hi - lo)).c_str());
					Assert::AreEqual(grey, out[1], 1e-3f);
				}
			}

			// 2. CPU non-D65 calibrated LUT & unclamped-neighbour calibrated LUT (DisplayModel::BuildLut contract):
			//    must preserve exact additive 3-axis end slopes top + delta * slopeHigh within 1e-6f.
			{
				const float topNonD65[3] = { 1.0f, 0.964f, 0.939f };
				const float k1NonD65[3] = { 0.05325f, 0.04374f, 0.05404f };
				for (int calMode = 0; calMode < 2; ++calMode)   // 0 = non-D65 native white, 1 = D65 with neighbour > 1.0f
				{
					const float top[3] = {
						calMode == 0 ? topNonD65[0] : 1.0f,
						calMode == 0 ? topNonD65[1] : 1.0f,
						calMode == 0 ? topNonD65[2] : 1.0f
					};
					std::vector<float> calData(static_cast<size_t>(lutN) * lutN * lutN * 3u, 0.0f);
					const float scale = 1.0f / static_cast<float>(lutN - 1);
					for (int b = 0; b < lutN; ++b)
						for (int g = 0; g < lutN; ++g)
							for (int r = 0; r < lutN; ++r)
							{
								const size_t idx = (static_cast<size_t>(b) * lutN + g) * lutN + r;
								calData[idx * 3u + 0] = top[0] * (r * scale);
								calData[idx * 3u + 1] = top[1] * (g * scale);
								calData[idx * 3u + 2] = top[2] * (b * scale);
							}
					if (calMode == 0)
					{
						const size_t k1Idx = (1u * lutN + 1u) * lutN + 1u;
						for (int ch = 0; ch < 3; ++ch)
							calData[k1Idx * 3u + ch] = k1NonD65[ch];
					}
					const float slopeHigh[3] = { 0.85f, 0.93f, 0.79f };
					const int last = lutN - 1;
					const size_t whiteIdx = (static_cast<size_t>(last) * lutN + last) * lutN + last;
					const size_t highAxisIdx[3] = {
						(static_cast<size_t>(last) * lutN + last) * lutN + (last - 1),
						(static_cast<size_t>(last) * lutN + (last - 1)) * lutN + last,
						(static_cast<size_t>(last - 1) * lutN + last) * lutN + last
					};
					for (int a = 0; a < 3; ++a)
						for (int ch = 0; ch < 3; ++ch)
						{
							// For calMode == 1, off-diagonal negative share pushes Ka > 1.002f (unclamped fitted table).
							const float weight = calMode == 0 ? (a == ch ? 0.80f : 0.10f) : (a == ch ? 1.20f : -0.10f);
							calData[highAxisIdx[a] * 3u + ch] = calData[whiteIdx * 3u + ch] - weight * slopeHigh[ch] * scale;
						}
					const ExtendedRange::LutView calView{ { lutN, lutN, lutN }, calData.data() };
					const float over[3] = { 1.06f, 1.06f, 1.06f };
					float got[3]{};
					ExtendedRange::LutExtrapolate(calView, over, got);
					for (int ch = 0; ch < 3; ++ch)
						Assert::AreEqual(top[ch] + 0.06f * slopeHigh[ch], got[ch], 1e-6f);
				}
			}

			// 3. Real D3D11 GPU LateRestore verification across neutral WTW 1019, neutral BTB 20,
			//    mixed-sign (1.06, 1.04, -0.02), and multi-axis chromatic (1.08, 1.03, 0.50).
			std::string log, report;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create());
			struct ScopedLogCapture
			{
				TargetLutGpuFixture* fx = nullptr;
				~ScopedLogCapture() { if (fx) fx->CaptureLog(nullptr); }
			} logGuard{ &fixture };
			pl_gpu gpu = fixture.Gpu();
			fixture.CaptureLog(&log);

			const double kr = 0.2126, kb = 0.0722;
			const float probes[][3] = {
				{ wtwGrey, wtwGrey, wtwGrey },
				{ btbGrey, btbGrey, btbGrey },
				{ 1.06f, 1.04f, -0.02f },
				{ 1.08f, 1.03f, 0.50f },
			};
			std::vector<Patch> patches;
			for (const auto& p : probes)
				patches.push_back(ErPatch(p[0], p[1], p[2], kr, kb));
			// Force exact neutral chroma (512) on the two grey patches so YCbCr quantization introduces zero tint.
			patches[0] = Patch{ 1019, 512, 512 };
			patches[1] = Patch{ 20, 512, 512 };
			const Planes frame = Patches(patches, 32, 16);

			for (const auto& cube : cubes)
			{
				const ExtendedRange::LutView view{ { lutN, lutN, lutN }, cube.data };
				ErMoreCase mc;
				mc.c.outputPrimaries = PL_COLOR_PRIM_BT_709;
				mc.c.scale = 1.0;
				mc.lut = cube.lut;
				const ErMoreResult res = ErRender(gpu, fixture.Renderer(), frame, mc);
				Assert::IsTrue(res.r.ok && res.r.decision.Active() && res.r.restores >= 2);
				const int y = res.r.height / 2;

				// Neutral WTW 1019 (patch 0) and neutral BTB 20 (patch 1): spread <= 1 code.
				for (int gi = 0; gi < 2; ++gi)
				{
					const int x = gi * 32 + 16;
					const int r = res.r.Channel(x, y, 0), g = res.r.Channel(x, y, 1), b = res.r.Channel(x, y, 2);
					const int spread = (std::max)(r, (std::max)(g, b)) - (std::min)(r, (std::min)(g, b));
					const int targetCode = gi == 0 ? 1019 : 20;
					report += std::string(cube.name) + (gi == 0 ? " WTW1019=" : " BTB20=") +
						std::to_string(r) + "," + std::to_string(g) + "," + std::to_string(b) + "\n";
					Assert::IsTrue(spread <= 1 && std::abs(g - targetCode) <= 1,
						ToWide(std::string(cube.name) + " neutral tint spread=" + std::to_string(spread) + "\n" + report).c_str());
				}

				// GPU == CPU LutExtrapolate parity (<= 1 code) across all 4 probes.
				for (size_t i = 0; i < patches.size(); ++i)
				{
					const double yv = (patches[i].y - 64) / 876.0;
					const double cb = (patches[i].cb - 512) / 896.0;
					const double cr = (patches[i].cr - 512) / 896.0;
					const float inRgb[3] = {
						static_cast<float>(yv + 2.0 * (1.0 - kr) * cr),
						static_cast<float>(yv - 2.0 * kb * (1.0 - kb) / (1.0 - kr - kb) * cb - 2.0 * kr * (1.0 - kr) / (1.0 - kr - kb) * cr),
						static_cast<float>(yv + 2.0 * (1.0 - kb) * cb)
					};
					float expectedRgb[3]{};
					ExtendedRange::LutExtrapolate(view, inRgb, expectedRgb);
					const int x = static_cast<int>(i * 32 + 16);
					for (int ch = 0; ch < 3; ++ch)
					{
						const int expCode = (std::min)(1023, (std::max)(0, static_cast<int>(std::lround(64.0 + 876.0 * expectedRgb[ch]))));
						const int gotCode = res.r.Channel(x, y, ch);
						Assert::IsTrue(std::abs(gotCode - expCode) <= 1,
							ToWide(std::string(cube.name) + " probe " + std::to_string(i) + " ch " + std::to_string(ch) +
								" got " + std::to_string(gotCode) + " exp " + std::to_string(expCode)).c_str());
					}
				}
			}

			fixture.CaptureLog(nullptr);
			Logger::WriteMessage(report.c_str());
			AssertCleanLibplaceboLogExceptPreOutputBug(log);
		}

		TEST_METHOD(ExtendedRangePremulLateRestoreEdgeAndAlphaInf)
		{
			Assert::IsTrue(std::string(ExtendedRange::CarryBody()).find("er_sanitize_finite1(color.a)") != std::string::npos);
			TargetLutGpuFixture fx;
			Assert::IsTrue(fx.Create());
			pl_gpu gpu = fx.Gpu();
			ExtendedRange::Hooks hk;
			const pl_fmt fmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				pl_fmt_caps(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE | PL_FMT_CAP_LINEAR));
			auto run = [&](pl_color_primaries sp, pl_alpha_mode sa, pl_color_primaries op, pl_alpha_mode oa,
				const pl_custom_lut* lut, int sw, int dw, float r, float g, float b, float a, int md = 0) {
				std::vector<float> px(size_t(sw * sw * 4)), out(size_t(dw * dw * 4));
				for (int i = 0; i < sw * sw; ++i) {
					const float ea = md == 1 ? ((i & 1) ? 0.92f : 0.05f) : a, v = ((i & 1) ? 0.5f : 1.4f) * ea;
					px[i * 4] = md == 1 ? v : r; px[i * 4 + 1] = md == 1 ? v : g; px[i * 4 + 2] = md == 1 ? v : b; px[i * 4 + 3] = ea;
				}
				if (md == 2) { px[523] = (std::numeric_limits<float>::infinity)(); px[479] = (std::numeric_limits<float>::quiet_NaN)(); }
				pl_tex_params stp{}, dtp{};
				stp.w = stp.h = sw; stp.format = fmt; stp.sampleable = true; stp.initial_data = px.data();
				dtp.w = dtp.h = dw; dtp.format = fmt; dtp.renderable = dtp.host_readable = true;
				pl_tex sT = pl_tex_create(gpu, &stp), dT = pl_tex_create(gpu, &dtp);
				pl_frame im{}, tg{};
				im.num_planes = 1; im.planes[0].texture = sT; im.planes[0].components = 4;
				for (int c = 0; c < 4; ++c) im.planes[0].component_mapping[c] = c;
				im.repr.sys = PL_COLOR_SYSTEM_RGB; im.repr.levels = PL_COLOR_LEVELS_FULL; im.repr.alpha = sa;
				im.color.primaries = sp; im.color.transfer = PL_COLOR_TRC_GAMMA22; im.crop = { 0, 0, float(sw), float(sw) };
				tg = im; tg.planes[0].texture = dT; tg.repr.alpha = oa; tg.color.primaries = op; tg.crop = { 0, 0, float(dw), float(dw) };
				if (lut) { tg.lut = const_cast<pl_custom_lut*>(lut); tg.lut_type = PL_LUT_NORMALIZED; }
				std::vector<const pl_hook*> hl;
				if (md != 3) ExtendedRange::Prepare(ExtendedRange::Decide(true, {}, im.color, tg.color, lut, PL_LUT_NORMALIZED), hk, im.color, tg.color, hl, true);
				pl_render_params rp = pl_render_default_params;
				rp.dither_params = nullptr; rp.peak_detect_params = nullptr; rp.background_transparency = 1.0f;
				if (md == 1) { rp.disable_linear_scaling = true; rp.sigmoid_params = nullptr; rp.downscaler = &pl_filter_bilinear; }
				rp.hooks = hl.empty() ? nullptr : hl.data(); rp.num_hooks = hl.size();
				const bool ok = pl_render_image(fx.Renderer(), &im, &tg, &rp);
				pl_tex_transfer_params dl{}; dl.tex = dT; dl.ptr = out.data();
				const bool dlOk = ok && pl_tex_download(gpu, &dl);
				pl_tex_destroy(gpu, &sT); pl_tex_destroy(gpu, &dT);
				Assert::IsTrue(dlOk);
				return out;
			};
			float ld[24]{};
			for (int i = 0; i < 8; ++i) { ld[i * 3] = .8f * (i & 1); ld[i * 3 + 1] = .8f * ((i >> 1) & 1); ld[i * 3 + 2] = .8f * ((i >> 2) & 1); }
			pl_custom_lut lut{}; lut.signature = 0x50313039ull; lut.size[0] = lut.size[1] = lut.size[2] = 2; lut.data = ld;
			const auto P7 = PL_COLOR_PRIM_BT_709, P2 = PL_COLOR_PRIM_BT_2020, PP = PL_COLOR_PRIM_DISPLAY_P3;
			const auto AP = PL_ALPHA_PREMULTIPLIED, AI = PL_ALPHA_INDEPENDENT;
			const float a = 0.37f;
			Assert::AreEqual(0.8f * 1.08f * a, run(P7, AP, P7, AP, &lut, 8, 8, 1.08f * a, 1.02f * a, -0.04f * a, a)[144], 2e-3f);
			const float gs = run(P2, AI, P7, AI, nullptr, 8, 8, 1.08f, 1.02f, -0.04f, a)[144];
			Assert::AreEqual(gs * a, run(P2, AP, P7, AP, nullptr, 8, 8, 1.08f * a, 1.02f * a, -0.04f * a, a)[144], 2e-3f);
			Assert::AreEqual(0.265f, run(P7, AP, PP, AP, nullptr, 16, 8, 0, 0, 0, 0, 1)[145], 3e-3f);
			Assert::AreEqual(1.18f, run(P7, AP, PP, AI, nullptr, 8, 8, 1.18f * a, 1.18f * a, 1.18f * a, a)[145], 2e-3f);
			Assert::AreEqual(1.18f * a, run(P7, AI, PP, AP, nullptr, 8, 8, 1.18f, 1.18f, 1.18f, a)[145], 2e-3f);
			const float zeroAlphaBase = run(P7, AP, PP, AP, nullptr, 8, 8, 1.18f, 1.18f, 1.18f, 0.0f, 3)[145];
			const float zeroAlphaEr = run(P7, AP, PP, AP, nullptr, 8, 8, 1.18f, 1.18f, 1.18f, 0.0f)[145];
			Assert::IsTrue(std::isfinite(zeroAlphaEr));
			Assert::AreEqual(zeroAlphaBase, zeroAlphaEr, 2e-3f);
			for (float v : run(P2, AP, P7, AP, nullptr, 16, 24, 0.5f, 0.5f, 0.5f, 0.5f, 2)) Assert::IsTrue(std::isfinite(v));
			hk.Release();
		}

		// F53: ExtendedRangeStage distinguishes HDR/DV->SDR (HdrSource && !outputHdr) as "not kept in this build (HDR/DV to SDR): "
		// from SDR->HDR (HdrOutput) which stays "not needed: ".
		// F60: PassTimerHook::DueReadout fires once per 30 s and separates CPU recording vs GPU pass totals.
		TEST_METHOD(P1_F53_HdrToSdrLabelDistinctFromSdrToHdr_And_F60_PassTimerReadout30s)
		{
			auto space = [](enum pl_color_primaries p, enum pl_color_transfer t)
			{
				pl_color_space c{};
				c.primaries = p;
				c.transfer = t;
				return c;
			};
			ExtendedRangeStage::Frame f;
			f.preserve = true;
			f.moreCases = true;
			f.slotRuns = true;

			// HDR source -> SDR target (F53 target case).
			ExtendedRangeStage::Stage hdrToSdr;
			pl_color_space hdrSrc = space(PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ);
			const pl_color_space sdrDst = space(PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA22);
			std::vector<const pl_hook*> hooks;
			Assert::IsFalse(hdrToSdr.Prepare(f, hdrSrc, sdrDst, hooks), L"F53: HDR->SDR is not relabelled in Batch 1");
			const std::string hdrToSdrStatus = hdrToSdr.StatusShown(nullptr);
			Assert::IsTrue(hdrToSdrStatus.rfind("not kept in this build (HDR/DV to SDR): ", 0) == 0,
				std::wstring(hdrToSdrStatus.begin(), hdrToSdrStatus.end()).c_str());

			// Negative control 1: SDR source -> HDR target (HdrOutput) must NOT be mislabelled as HDR/DV to SDR.
			ExtendedRangeStage::Stage sdrToHdr;
			pl_color_space sdrSrc = space(PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA24);
			const pl_color_space hdrDst = space(PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ);
			hooks.clear();
			Assert::IsFalse(sdrToHdr.Prepare(f, sdrSrc, hdrDst, hooks));
			const std::string sdrToHdrStatus = sdrToHdr.StatusShown(nullptr);
			Assert::IsTrue(sdrToHdrStatus.find("HDR/DV to SDR") == std::string::npos,
				L"F53 negative control: SDR->HDR (HdrOutput) must not be labelled HDR/DV to SDR");
			Assert::IsTrue(sdrToHdrStatus.rfind("not needed: ", 0) == 0,
				std::wstring(sdrToHdrStatus.begin(), sdrToHdrStatus.end()).c_str());

			// Negative control 2: HDR passthrough (HdrSource && outputHdr) must NOT be mislabelled as HDR/DV to SDR.
			ExtendedRangeStage::Stage hdrToHdr;
			pl_color_space hdrSrc2 = space(PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ);
			hooks.clear();
			// f.moreCases=true enables settings.hdrPassthrough, so HDR->HDR actively preserves BTB/WTW.
			Assert::IsTrue(hdrToHdr.Prepare(f, hdrSrc2, hdrDst, hooks));
			const std::string hdrToHdrStatus = hdrToHdr.StatusShown(nullptr);
			Assert::IsTrue(hdrToHdrStatus.find("HDR/DV to SDR") == std::string::npos,
				L"F53 negative control: HDR->HDR must not be labelled HDR/DV to SDR");

			// F60: 30 s readout separates CPU recording from GPU pass time and clears acc after emitting.
			PassTimerHook::Hook timer;
			Assert::AreEqual(30.0, timer.intervalSeconds, 1e-9, L"F60: default readout cadence is 30 s");
			Assert::IsTrue(timer.BeginFrame(), L"frame 0 is sampled");
			timer.AddCpu("render_cpu_recording", PassTimers::Kind::CpuWork, 1.25);
			timer.acc.AddGpuPassNs("VP test shader pass", 2500000); // 2.5 ms
			// First call arms lastReadout; no readout yet.
			Assert::IsTrue(timer.DueReadout(100.0).empty(), L"F60: first DueReadout arms interval");
			// Negative control: 29.9 s later must NOT emit readout.
			Assert::IsTrue(timer.DueReadout(129.9).empty(), L"F60 negative control: before 30 s must not emit");
			// At 30.0 s: emits one readout containing both CPU work and GPU pass total separately.
			const std::string readout = timer.DueReadout(130.0);
			Assert::IsFalse(readout.empty(), L"F60: DueReadout must emit at 30 s");
			Assert::IsTrue(readout.find("render_cpu_recording") != std::string::npos,
				L"F60: readout must include CPU recording label");
			Assert::IsTrue(readout.find("GPU pass total") != std::string::npos,
				L"F60: readout must include separate GPU pass total section");
			Assert::IsTrue(readout.find("VP test shader pass") != std::string::npos,
				L"F60: readout must include GPU pass entry");
			// After emission acc is cleared, so another call immediately returns empty.
			Assert::IsTrue(timer.DueReadout(200.0).empty(), L"F60: acc cleared after readout");
		}

		// Bucket B negative control (AUDIT-3-8-A §4): with the libplacebo limited-range BTB/WTW
		// switch OFF (Original / library default), limited-range output clips BTB code 4 to 64 and
		// WTW code 1019 to 940; with the switch ON (VP-V runtime), both 4 and 1019 pass through.
		BEGIN_TEST_METHOD_ATTRIBUTE(LimitedRangeSwitchOffClipsBtbTo64AndWtwTo940NegativeControl)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LimitedRangeSwitchOffClipsBtbTo64AndWtwTo940NegativeControl)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create libplacebo WARP test device");
			const std::vector<int> inputCodes = { 4, 64, 500, 940, 1019 };
			const ExtendedRangeGpuProbe::Planes planes = ExtendedRangeGpuProbe::Greys(inputCodes);

			// Switch OFF: must clip BTB -> 64 and WTW -> 940 (or 960 on chroma).
			ExtendedRangeGpuProbe::Case offCase;
			offCase.sourcePrimaries = PL_COLOR_PRIM_BT_709;
			offCase.outputPrimaries = PL_COLOR_PRIM_BT_709;
			offCase.sourceTransfer = PL_COLOR_TRC_GAMMA22;
			offCase.outputTransfer = PL_COLOR_TRC_GAMMA22;
			offCase.scale = 1.5;
			offCase.on = false;
			offCase.btbWtwSwitch = false;
			const ExtendedRangeGpuProbe::Result offRes =
				ExtendedRangeGpuProbe::Render(fixture.Gpu(), fixture.Renderer(), planes, offCase);
			Assert::IsTrue(offRes.ok, L"switch-OFF probe render must succeed");
			const std::vector<int> offCols = ExtendedRangeGpuProbe::Columns(offRes, static_cast<int>(inputCodes.size()), 1.5);
			Assert::IsTrue(std::abs(offCols[0] - 64) <= 1, L"switch OFF must clip BTB code 4 to 64");
			Assert::IsTrue(std::abs(offCols[4] - 940) <= 1, L"switch OFF must clip WTW code 1019 to 940");

			// Positive control (switch ON): BTB code 4 and WTW code 1019 pass through unclipped.
			ExtendedRangeGpuProbe::Case onCase = offCase;
			onCase.on = true;
			onCase.btbWtwSwitch = true;
			const ExtendedRangeGpuProbe::Result onRes =
				ExtendedRangeGpuProbe::Render(fixture.Gpu(), fixture.Renderer(), planes, onCase);
			Assert::IsTrue(onRes.ok, L"switch-ON probe render must succeed");
			const std::vector<int> onCols = ExtendedRangeGpuProbe::Columns(onRes, static_cast<int>(inputCodes.size()), 1.5);
			Assert::IsTrue(std::abs(onCols[0] - 4) <= 1, L"switch ON must preserve BTB code 4");
			Assert::IsTrue(std::abs(onCols[4] - 1019) <= 1, L"switch ON must preserve WTW code 1019");
		}
	};
}
