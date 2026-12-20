// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// CF-C SHADERSEL (red): the user shader selection reaches VP's custom-hook chain again.
// W6 (57f9a545a) stored the resolved selection in Bill's SetConfiguredShaderSelection and fed
// TemporalDitherSelection(requested, temporal_dither); REGRAFT-1 (d17f10f0d) took Bill's v2 function
// verbatim and the VP-V fields were never set, so the chain configured from an always-empty list.
// Contract pinned by p3-audit\cf-c-spec.md "Job SHADERSEL": ShaderSelectionRecord.h
// (Vpv::RendererHost::ShaderSelectionRecord, RecordShaderSelection, ChainNeedsConfigure) and one
// guarded // VPV-HOOK call from Bill's v2 SetConfiguredShaderSelection (or its caller) into VP-V.
// Pure CPU; zero GPU device creation.
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/modules/control/skeleton/RendererHostHelpers.h>
#include <VP-V/modules/control/skeleton/ShaderSelectionRecord.h>
#include <VP-V/tests/SettingsTestSupport.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace ShaderSelectionRecordTestsNs
{
	using Vpv::RendererHost::ChainNeedsConfigure;
	using Vpv::RendererHost::IsSigmaDeltaRule;
	using Vpv::RendererHost::RecordShaderSelection;
	using Vpv::RendererHost::ShaderSelectionRecord;
	using Vpv::RendererHost::TemporalDitherSelection;

	ConfiguredShaderRule UserRule(const char* name, const char* filename)
	{
		ConfiguredShaderRule rule;
		rule.name = name;
		rule.label = name;
		rule.filename = filename;
		return rule;
	}

	size_t CountNamed(const std::vector<ConfiguredShaderRule>& rules, const std::string& name)
	{
		return static_cast<size_t>(std::count_if(rules.begin(), rules.end(),
			[&](const ConfiguredShaderRule& r) { return r.name == name; }));
	}

	size_t CountSigmaDelta(const std::vector<ConfiguredShaderRule>& rules)
	{
		return static_cast<size_t>(std::count_if(rules.begin(), rules.end(),
			[](const ConfiguredShaderRule& r) { return IsSigmaDeltaRule(r); }));
	}

	// The source text with CR removed (the checkout may be CRLF), so anchors use '\n' only.
	std::string ReadSourceLf(const char* relative)
	{
		std::string text = SettingsTestSupport::ReadFile(SettingsTestSupport::RepoRoot() + relative);
		text.erase(std::remove(text.begin(), text.end(), '\r'), text.end());
		return text;
	}

	// Lines of text[begin, end) that call into VpvHostAccess with "ShaderSelection" in the call.
	std::vector<std::string> HookCallLines(const std::string& text, size_t begin, size_t end)
	{
		std::vector<std::string> lines;
		size_t pos = begin;
		while (pos < end)
		{
			size_t eol = text.find('\n', pos);
			if (eol == std::string::npos || eol > end)
				eol = end;
			const std::string line = text.substr(pos, eol - pos);
			const size_t access = line.find("VpvHostAccess::");
			if (access != std::string::npos && line.find("ShaderSelection", access) != std::string::npos)
				lines.push_back(line);
			pos = eol + 1;
		}
		return lines;
	}

	TEST_CLASS(ShaderSelectionRecordTests)
	{
	public:
		// VP-V stores the selection, marks it set and bumps the generation on every call.
		// Fails on base: ShaderSelectionRecord.h / RecordShaderSelection do not exist.
		TEST_METHOD(RecordShaderSelectionStoresAndBumpsGenerationOnVpv)
		{
			ShaderSelectionRecord record;
			Assert::IsFalse(record.set, L"a fresh record is not set");
			Assert::AreEqual(uint64_t(0), record.generation, L"a fresh record starts at generation 0");
			Assert::IsTrue(record.requested.empty() && record.selectorRaw.empty());

			const std::vector<ConfiguredShaderRule> first = {
				UserRule("custom.sharpen", "Sharpen.glsl"), UserRule("custom.grain", "Grain.glsl") };
			Assert::IsTrue(RecordShaderSelection(record, "Profile A", first, false), L"VP-V records the selection");
			Assert::IsTrue(record.set);
			Assert::AreEqual(uint64_t(1), record.generation, L"++generation from 0");
			Assert::AreEqual(std::string("Profile A"), record.selectorRaw, L"selector stored as handed in");
			Assert::AreEqual(first.size(), record.requested.size());
			for (size_t i = 0; i < first.size(); ++i)
			{
				Assert::AreEqual(first[i].name, record.requested[i].name, L"rules stored in order");
				Assert::AreEqual(first[i].filename, record.requested[i].filename);
			}

			// A second selection replaces the first (not appended) and bumps again, even when it is the same selector.
			const std::vector<ConfiguredShaderRule> second = { UserRule("custom.deband", "Deband.glsl") };
			Assert::IsTrue(RecordShaderSelection(record, "Profile A", second, false));
			Assert::AreEqual(uint64_t(2), record.generation, L"every recorded selection is a new generation");
			Assert::AreEqual(size_t(1), record.requested.size(), L"the new list replaces the old one");
			Assert::AreEqual(std::string("custom.deband"), record.requested[0].name);

			// An empty selection is still a selection: set, stored empty, new generation.
			Assert::IsTrue(RecordShaderSelection(record, "", {}, false));
			Assert::AreEqual(uint64_t(3), record.generation);
			Assert::IsTrue(record.set);
			Assert::IsTrue(record.requested.empty(), L"an empty selection clears the stored list");
			Assert::IsTrue(record.selectorRaw.empty());
		}

		// Negative control: on the Original pathway RecordShaderSelection returns false and leaves the record
		// untouched (same values, same storage). Fails on base: no symbol.
		TEST_METHOD(RecordShaderSelectionLeavesRecordUntouchedOnOriginal)
		{
			ShaderSelectionRecord fresh;
			Assert::IsFalse(RecordShaderSelection(fresh, "Profile B",
				{ UserRule("custom.sharpen", "Sharpen.glsl") }, true), L"Original: not recorded");
			Assert::IsFalse(fresh.set, L"Original: a fresh record stays unset");
			Assert::AreEqual(uint64_t(0), fresh.generation, L"Original: generation unchanged");
			Assert::IsTrue(fresh.requested.empty() && fresh.selectorRaw.empty(), L"Original: nothing stored");

			ShaderSelectionRecord held;
			Assert::IsTrue(RecordShaderSelection(held, "Profile A",
				{ UserRule("custom.grain", "Grain.glsl"), UserRule("custom.deband", "Deband.glsl") }, false));
			const ConfiguredShaderRule* const dataBefore = held.requested.data();
			const size_t capacityBefore = held.requested.capacity();
			const std::string selectorBefore = held.selectorRaw;
			const uint64_t generationBefore = held.generation;

			Assert::IsFalse(RecordShaderSelection(held, "Profile C",
				{ UserRule("custom.sharpen", "Sharpen.glsl") }, true), L"Original: not recorded");
			Assert::IsTrue(held.set, L"Original: set flag unchanged");
			Assert::AreEqual(generationBefore, held.generation, L"Original: generation unchanged");
			Assert::AreEqual(selectorBefore, held.selectorRaw, L"Original: selector unchanged");
			Assert::IsTrue(held.requested.data() == dataBefore, L"Original: the stored list's storage is untouched");
			Assert::AreEqual(capacityBefore, held.requested.capacity());
			Assert::AreEqual(size_t(2), held.requested.size());
			Assert::AreEqual(std::string("custom.grain"), held.requested[0].name);
			Assert::AreEqual(std::string("custom.deband"), held.requested[1].name);
		}

		// Table: Original never configures; on VP-V a mode change or a new selection generation does.
		// Fails on base: ChainNeedsConfigure does not exist.
		TEST_METHOD(ChainNeedsConfigureTable)
		{
			// VP-V.
			Assert::IsFalse(ChainNeedsConfigure("auto", "auto", 3, 3, false), L"same mode, same generation: nothing to do");
			Assert::IsTrue(ChainNeedsConfigure("auto", "", 0, 0, false), L"first frame: mode not applied yet");
			Assert::IsTrue(ChainNeedsConfigure("libplacebo", "sigma_delta", 3, 3, false), L"mode changed");
			Assert::IsTrue(ChainNeedsConfigure("sigma_delta", "sigma_delta", 4, 3, false),
				L"same mode + new selection generation -> configure (the lost W6 behaviour)");
			Assert::IsTrue(ChainNeedsConfigure("off", "off", 1, 0, false), L"first recorded selection under an applied mode");
			Assert::IsTrue(ChainNeedsConfigure("off", "auto", 5, 2, false), L"both changed");
			Assert::IsTrue(ChainNeedsConfigure("auto", "auto", 2, 3, false), L"any generation difference counts");

			Assert::IsTrue(ChainNeedsConfigure("auto", "auto", 3, 3, false, true),
				L"customParamsChanged forces configure on VP-V even when mode and generation match");

			// Original pathway: never (negative control for every true row above).
			Assert::IsFalse(ChainNeedsConfigure("auto", "", 0, 0, true));
			Assert::IsFalse(ChainNeedsConfigure("libplacebo", "sigma_delta", 3, 3, true));
			Assert::IsFalse(ChainNeedsConfigure("sigma_delta", "sigma_delta", 4, 3, true));
			Assert::IsFalse(ChainNeedsConfigure("off", "auto", 5, 2, true));
			Assert::IsFalse(ChainNeedsConfigure("auto", "auto", 3, 3, true));
			Assert::IsFalse(ChainNeedsConfigure("auto", "auto", 3, 3, true, true),
				L"Original pathway suppresses configure even when customParamsChanged is true");
		}

		// End-to-end of the pure pieces: a configured user rule list recorded on VP-V reaches the chain's
		// selection for every dither mode; recording it marks the chain for configuring at the applied mode.
		// Fails on base: no ShaderSelectionRecord / RecordShaderSelection / ChainNeedsConfigure.
		TEST_METHOD(RecordedUserRulesReachTemporalDitherSelectionOnVpv)
		{
			const ConfiguredShaderRule sharpen = UserRule("custom.sharpen", "Sharpen.glsl");
			const ConfiguredShaderRule grain = UserRule("custom.grain", "Grain.glsl");
			ShaderSelectionRecord record;
			uint64_t appliedGeneration = record.generation;
			Assert::IsTrue(RecordShaderSelection(record, "Profile A", { sharpen, grain }, false));
			Assert::IsTrue(ChainNeedsConfigure("auto", "auto", record.generation, appliedGeneration, false),
				L"a new user selection under an unchanged mode reconfigures the chain");

			for (const char* mode : { "auto", "sigma_delta", "libplacebo", "off" })
			{
				const auto chain = TemporalDitherSelection(record.requested, mode);
				const std::wstring m(mode, mode + std::string(mode).size());
				Assert::AreEqual(size_t(1), CountNamed(chain, sharpen.name), (L"user rule 1 reaches the chain: " + m).c_str());
				Assert::AreEqual(size_t(1), CountNamed(chain, grain.name), (L"user rule 2 reaches the chain: " + m).c_str());
			}
			Assert::AreEqual(size_t(1), CountSigmaDelta(TemporalDitherSelection(record.requested, "auto")),
				L"auto: VP's sigma-delta added once beside the user rules");
			Assert::AreEqual(size_t(0), CountSigmaDelta(TemporalDitherSelection(record.requested, "libplacebo")),
				L"libplacebo: no sigma-delta");

			// A user sigma-delta rule in the selection is kept once, not doubled by VP's rule.
			const ConfiguredShaderRule userSd = UserRule("user.sd", "Temporal Sigma-Delta.glsl");
			appliedGeneration = record.generation;
			Assert::IsTrue(RecordShaderSelection(record, "Profile B", { sharpen, userSd }, false));
			Assert::IsTrue(ChainNeedsConfigure("sigma_delta", "sigma_delta", record.generation, appliedGeneration, false));
			const auto withUserSd = TemporalDitherSelection(record.requested, "sigma_delta");
			Assert::AreEqual(size_t(1), CountSigmaDelta(withUserSd), L"exactly one sigma-delta rule");
			Assert::AreEqual(size_t(1), CountNamed(withUserSd, userSd.name), L"it is the user's rule");
			Assert::AreEqual(size_t(1), CountNamed(withUserSd, sharpen.name));

			// Negative control: the Original pathway records nothing, so no user rule reaches a chain
			// (and the chain is never configured there).
			ShaderSelectionRecord original;
			Assert::IsFalse(RecordShaderSelection(original, "Profile A", { sharpen, grain }, true));
			Assert::IsFalse(ChainNeedsConfigure("auto", "", original.generation, 0, true));
			const auto originalChain = TemporalDitherSelection(original.requested, "libplacebo");
			Assert::AreEqual(size_t(0), CountNamed(originalChain, sharpen.name), L"Original: no user rule stored");
			Assert::AreEqual(size_t(0), CountNamed(originalChain, grain.name));
		}

		// Source guard: Bill's v2 SetConfiguredShaderSelection (or its one caller) hands the selection to a
		// VP-V seam through exactly one VpvHostAccess::...ShaderSelection... call tagged // VPV-HOOK, and Bill's
		// v2 lines around it are present verbatim. Fails on base: no such call (REGRAFT-1 dropped W6's store).
		// Negative control: the Bill anchors are present on base too (they are checked first).
		BEGIN_TEST_METHOD_ATTRIBUTE(BillSetConfiguredShaderSelectionCallsTheVpvSeam)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(BillSetConfiguredShaderSelectionCallsTheVpvSeam)
		{
			const std::string lvr = ReadSourceLf("src\\VideoProcessor-Lib\\vprenderer\\LibplaceboVideoRenderer.cpp");
			Assert::IsFalse(lvr.empty(), L"LibplaceboVideoRenderer.cpp readable");

			// Bill v2 anchors (verbatim, 246353416 / REGRAFT-1).
			const std::string signature =
				"\tvoid SetConfiguredShaderSelection(const std::string& selector,\n"
				"\t\tconst std::vector<ConfiguredShaderRule>& selection,\n"
				"\t\tuint64_t rendererGeneration)\n";
			const std::string canonical =
				"\t\trequestedShaderSelector =\n"
				"\t\t\tMadVRShaderLoader::CanonicalizeRuleSelector(selector);\n"
				"\t\tnlsRendererGeneration = rendererGeneration;\n";
			const std::string armed =
				"\t\tnlsRule = *nls;\n"
				"\t\tnlsTransition.SetStableGeometryDeadbandPercent(\n"
				"\t\t\tnlsRule.stableGeometryDeadbandPercent);\n";
			const std::string nextFunction = "\tstatic std::map<std::string, std::string> FixedNlsParameters(";
			const std::string callerResolve =
				"\t\t!MadVRShaderLoader::ResolveConfiguredRuleSelection(shaderConfig,\n"
				"\t\t\tselector, ShaderRendererBackend::LIBPLACEBO, selection, reason))\n";
			const std::string caller =
				"\tm_impl->SetConfiguredShaderSelection(\n"
				"\t\tselector, selection, m_shaderRendererGeneration);\n";
			const std::string callerEnd = "\t\t\"Alpha shaders: applied queued selector \\\"%s\\\" on render thread\",\n";

			const size_t fn = lvr.find(signature);
			Assert::IsTrue(fn != std::string::npos, L"Bill's v2 SetConfiguredShaderSelection signature verbatim");
			Assert::IsTrue(lvr.find(signature, fn + 1) == std::string::npos, L"one definition");
			const size_t fnEnd = lvr.find(nextFunction, fn);
			Assert::IsTrue(fnEnd != std::string::npos, L"Bill's next function (FixedNlsParameters) follows");
			const size_t canonicalAt = lvr.find(canonical, fn);
			Assert::IsTrue(canonicalAt != std::string::npos && canonicalAt < fnEnd, L"Bill's selector lines verbatim");
			const size_t armedAt = lvr.find(armed, fn);
			Assert::IsTrue(armedAt != std::string::npos && armedAt < fnEnd, L"Bill's NLS arming lines verbatim");

			const size_t resolveAt = lvr.find(callerResolve);
			Assert::IsTrue(resolveAt != std::string::npos, L"Bill's caller resolves the selection verbatim");
			const size_t callAt = lvr.find(caller, resolveAt);
			Assert::IsTrue(callAt != std::string::npos, L"Bill's caller line verbatim");
			const size_t callerEndAt = lvr.find(callerEnd, callAt);
			Assert::IsTrue(callerEndAt != std::string::npos, L"Bill's caller log line verbatim");

			std::vector<std::string> hooks = HookCallLines(lvr, fn, fnEnd);
			const std::vector<std::string> callerHooks = HookCallLines(lvr, resolveAt, callerEndAt);
			hooks.insert(hooks.end(), callerHooks.begin(), callerHooks.end());
			Assert::AreEqual(size_t(1), hooks.size(),
				L"exactly one VpvHostAccess::...ShaderSelection... call in Bill's v2 function or its caller");
			Assert::IsTrue(hooks[0].find("// VPV-HOOK") != std::string::npos, L"the seam call is tagged // VPV-HOOK");
			Assert::IsTrue(hooks[0].size() <= 160, L"no line packing");

			// Only one such seam call in the whole file (no second, untagged route).
			Assert::AreEqual(size_t(1), HookCallLines(lvr, 0, lvr.size()).size(),
				L"one VpvHostAccess shader-selection seam call in LibplaceboVideoRenderer.cpp");

			// Behavioral contract: state transition sequence driven by OnShaderSelection + CoreSegments.inl.
			const ConfiguredShaderRule sharpen = UserRule("custom.sharpen", "Sharpen.glsl");
			const ConfiguredShaderRule grain = UserRule("custom.grain", "Grain.glsl");
			ShaderSelectionRecord rec;
			uint64_t appliedGen = 0;
			std::string appliedMode;

			Assert::IsTrue(RecordShaderSelection(rec, "A", { sharpen }, false));
			Assert::IsTrue(ChainNeedsConfigure("auto", appliedMode, rec.generation, appliedGen, false, false));
			appliedGen = rec.generation;
			appliedMode = "auto";
			Assert::IsFalse(ChainNeedsConfigure("auto", appliedMode, rec.generation, appliedGen, false, false));

			// Re-selecting the same selector/list bumps generation and requires reconfigure.
			Assert::IsTrue(RecordShaderSelection(rec, "A", { sharpen }, false));
			Assert::IsTrue(ChainNeedsConfigure("auto", appliedMode, rec.generation, appliedGen, false, false));
			appliedGen = rec.generation;

			// customParamsChanged alone forces reconfigure even with matching mode and generation.
			Assert::IsTrue(ChainNeedsConfigure("auto", appliedMode, rec.generation, appliedGen, false, true));

			// Original pathway suppresses both recording and configure (even with customParamsChanged).
			const uint64_t heldGen = rec.generation;
			Assert::IsFalse(RecordShaderSelection(rec, "B", { grain }, true));
			Assert::AreEqual(heldGen, rec.generation);
			Assert::AreEqual(std::string("A"), rec.selectorRaw);
			Assert::AreEqual(size_t(1), rec.requested.size());
			Assert::AreEqual(std::string("custom.sharpen"), rec.requested[0].name);
			Assert::IsFalse(ChainNeedsConfigure("auto", appliedMode, rec.generation, appliedGen, true, true));
		}
	};
}
