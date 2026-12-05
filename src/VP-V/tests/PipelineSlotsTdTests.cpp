// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Built without the test project's precompiled header: keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// FP4 T5 (fp4-spec.md scope 4; conformance-repair R2 "give TD its own slot; order temporal detail -> deband"): temporal detail gets
// its own pipeline slot "repair.temporal_detail" (Side::Input, HookPoint::Prepass, Status::Placeholder, Origin::Vp), placed after
// repair.encoding and before repair.deband, mirrored in docs/design/slots.json and listed in the modules/README.md slot table
// (no longer a draft row at 90, which collided with repair.texture_restore). Integrator ruling 12-05: the slot is a PLACEHOLDER until
// the picture pass exists, so it runs in no mode (off, Original, shadow) and changes no entrance list or net fingerprint key.
//
// RED on 74653bd4b: the slot does not exist - FromName("repair.temporal_detail") returns Id::Count (the tests look the slot up by
// name, never by an enum that would not compile on the base, so they fail at run time for that reason), slots.json has no entry and
// the README still lists the draft row "| 90 | Temporal detail".
//
// Bars (derived, not fitted):
//   order: strictly between repair.encoding and repair.deband, read from the table itself (R2: "temporal detail -> deband"; the
//          encoding repair precedes every repair stage, VP-pipeline-final.md 3.6). Not a pasted 75: any order in that open interval
//          satisfies the design rule; the spec's 75 is the midpoint of the 10-step gap.
//   drift: every field the drift check compares (order, status, side, hook_point, origin) read from slots.json equals the table.
// Negative controls: the same slots.json reader returns repair.deband's own order (80) for repair.deband, so it reads the entry it is
// asked for; a hand-enabled registry with the slot running DOES put the slot into UpstreamKey and the entrance list (the identity
// checks in TdHostConnectionOffIdentityTests can see it), and the Original pathway turns it off like every Origin::Vp slot.

#include <VP-V/core/PipelineSlots.h>
#include <VP-V/core/SlotContracts.h>
#include <VP-V/core/SlotRegistry.h>

#include "SettingsTestSupport.h"

#include <algorithm>
#include <cstdlib>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace PipelineSlotsTdTestsNs
{
	using PipelineSlots::Id;

	const char* const kTdSlot = "repair.temporal_detail";

	std::string SlotsJson()
	{
		return SettingsTestSupport::ReadFile(SettingsTestSupport::RepoRoot() + "docs\\design\\slots.json");
	}

	// The text of the slots.json object whose "id" is `slotId`: from its id line to the next slot's id line (slot objects are the only
	// objects with an "id" key at the 6-space indent). Empty when absent.
	std::string SlotObject(const std::string& json, const std::string& slotId)
	{
		const std::string key = "\n      \"id\": \"" + slotId + "\"";
		const size_t at = json.find(key);
		if (at == std::string::npos)
			return std::string();
		const size_t next = json.find("\n      \"id\": \"", at + key.size());
		return json.substr(at, next == std::string::npos ? std::string::npos : next - at);
	}

	// The first `"field": "value"` (string) of an object; empty when absent.
	std::string StringField(const std::string& obj, const std::string& field)
	{
		const std::string key = "\"" + field + "\": \"";
		const size_t at = obj.find(key);
		if (at == std::string::npos)
			return std::string();
		const size_t from = at + key.size();
		const size_t to = obj.find('"', from);
		return to == std::string::npos ? std::string() : obj.substr(from, to - from);
	}

	// The first `"field": <int>` of an object; -1 when absent.
	int IntField(const std::string& obj, const std::string& field)
	{
		const std::string key = "\"" + field + "\": ";
		const size_t at = obj.find(key);
		if (at == std::string::npos)
			return -1;
		return std::atoi(obj.c_str() + at + key.size());
	}

	// The slots.json spellings of the table's enums (tools/check_module_manifests.py compares the same).
	const char* SideToken(PipelineSlots::Side s)
	{
		switch (s)
		{
		case PipelineSlots::Side::Input: return "input";
		case PipelineSlots::Side::Processing: return "processing";
		case PipelineSlots::Side::Output: return "output";
		default: return "control";
		}
	}
	const char* StatusToken(PipelineSlots::Status s)
	{
		switch (s)
		{
		case PipelineSlots::Status::Built: return "built";
		case PipelineSlots::Status::Partial: return "partial";
		default: return "placeholder";
		}
	}
	const char* OriginToken(PipelineSlots::Origin o)
	{
		switch (o)
		{
		case PipelineSlots::Origin::Upstream: return "upstream";
		case PipelineSlots::Origin::Mixed: return "mixed";
		default: return "vp";
		}
	}

	TEST_CLASS(PipelineSlotsTdTests)
	{
	public:
		TEST_METHOD(TemporalDetailHasItsOwnInputPrepassSlotBeforeDeband)
		{
			const Id td = PipelineSlots::FromName(kTdSlot);
			Assert::IsTrue(td != Id::Count, L"repair.temporal_detail is a pipeline slot (R2: TD gets its own slot)");
			const PipelineSlots::Info& info = PipelineSlots::Get(td);
			Assert::AreEqual(std::string(kTdSlot), std::string(info.name));
			Assert::IsTrue(info.side == PipelineSlots::Side::Input, L"input side");
			Assert::IsTrue(info.hook == PipelineSlots::HookPoint::Prepass, L"prepass: VP's own pass on the source planes");
			Assert::IsTrue(info.status == PipelineSlots::Status::Placeholder, L"placeholder: no picture pass, so it never runs");
			Assert::IsTrue(info.origin == PipelineSlots::Origin::Vp, L"a VP addition (bypassed in the Original pathway)");
			Assert::IsTrue(PipelineSlots::ZoneOf(td) == PipelineSlots::ZoneOf(Id::RepairDeband), L"same zone as deband (front end)");

			// Ids are append-only (StageAfter keys use uint8(slot id)): the new id comes after every id of the base table.
			Assert::IsTrue(static_cast<size_t>(td) > static_cast<size_t>(Id::ScalingShared), L"appended id; no existing id moved");

			// R2 order "temporal detail -> deband", after the encoding repair (bar: the open interval of the two neighbours' orders).
			const int encoding = PipelineSlots::Get(Id::RepairEncoding).order;
			const int deband = PipelineSlots::Get(Id::RepairDeband).order;
			Assert::IsTrue(info.order > encoding && info.order < deband, L"encoding < temporal detail < deband");
			const std::vector<Id> designed = PipelineSlots::DefaultOrder();
			const auto posTd = std::find(designed.begin(), designed.end(), td);
			const auto posDeband = std::find(designed.begin(), designed.end(), Id::RepairDeband);
			Assert::IsTrue(posTd != designed.end() && posTd + 1 == posDeband, L"temporal detail sits immediately before deband");

			// Negative control: the slot no longer shares texture restore's order (the README's draft 90 collided with it).
			Assert::AreNotEqual(PipelineSlots::Get(Id::RepairTextureRestore).order, info.order);
		}

		TEST_METHOD(ThePlaceholderTdSlotNeverRunsAndARunningSlotIsVisibleDownstream)
		{
			const Id td = PipelineSlots::FromName(kTdSlot);
			Assert::IsTrue(td != Id::Count, L"repair.temporal_detail is a pipeline slot");

			// A placeholder has no component: a bare registry never runs it, and enabling it alone does not either.
			PipelineSlots::Registry bare;
			Assert::IsFalse(bare.Runs(td), L"default registry: the TD slot does not run");
			bare.SetEnabled(td, true);
			Assert::IsFalse(bare.Runs(td), L"enabled without a component: still does not run");
			const std::vector<Id>& bareEntrance = bare.ActiveEntrance();
			Assert::IsTrue(std::find(bareEntrance.begin(), bareEntrance.end(), td) == bareEntrance.end(), L"not in the entrance list");
			for (const PipelineSlots::Info& other : PipelineSlots::Slots())
				Assert::IsTrue(bare.UpstreamKey(other.id).find(kTdSlot) == std::string::npos, L"in no UpstreamKey");

			// Negative control (a Partial / Built entry would have a component): a slot that RUNS shows up in the entrance list and in every downstream
			// UpstreamKey (net fingerprints), so an identity check on those can fail.
			PipelineSlots::Registry running;
			running.SetComponent(td, true);
			running.SetEnabled(td, true);
			Assert::IsTrue(running.Runs(td));
			const std::vector<Id>& entrance = running.ActiveEntrance();
			Assert::IsTrue(std::find(entrance.begin(), entrance.end(), td) != entrance.end(), L"a running TD slot is an entrance stage");
			Assert::IsTrue(running.UpstreamKey(Id::RepairDeband).find(kTdSlot) != std::string::npos,
				L"a running TD slot is in deband's upstream key");

			// ADR-0019: Origin::Vp -> off in the Original pathway, whatever its component says.
			PipelineSlots::Registry original;
			original.SetComponent(td, true);
			original.ApplyOriginalPathway();
			Assert::IsFalse(original.Runs(td), L"Original pathway: the TD slot never runs");
			const std::vector<Id>& originalEntrance = original.ActiveEntrance();
			Assert::IsTrue(std::find(originalEntrance.begin(), originalEntrance.end(), td) == originalEntrance.end());
		}

		TEST_METHOD(SlotsJsonAndModulesReadmeMirrorTheTdSlot)
		{
			const Id td = PipelineSlots::FromName(kTdSlot);
			Assert::IsTrue(td != Id::Count, L"repair.temporal_detail is a pipeline slot");
			const PipelineSlots::Info& info = PipelineSlots::Get(td);

			const std::string json = SlotsJson();
			Assert::IsFalse(json.empty(), L"fixture: docs/design/slots.json is readable");
			// Negative control: the reader returns the entry it is asked for (deband's own values, from the table).
			const std::string debandObj = SlotObject(json, "repair.deband");
			Assert::AreEqual(PipelineSlots::Get(Id::RepairDeband).order, IntField(debandObj, "order"), L"reader control: deband order");
			Assert::AreEqual(std::string("built"), StringField(debandObj, "status"), L"reader control: deband status");

			const std::string obj = SlotObject(json, kTdSlot);
			Assert::IsFalse(obj.empty(), L"slots.json has a repair.temporal_detail entry");
			Assert::AreEqual(info.order, IntField(obj, "order"), L"drift: order");
			Assert::AreEqual(std::string(StatusToken(info.status)), StringField(obj, "status"), L"drift: status");
			Assert::AreEqual(std::string(SideToken(info.side)), StringField(obj, "side"), L"drift: side");
			Assert::AreEqual(std::string("prepass"), StringField(obj, "hook_point"), L"drift: hook point");
			Assert::AreEqual(std::string(OriginToken(info.origin)), StringField(obj, "origin"), L"drift: origin");
			Assert::AreEqual(std::string("repair"), StringField(obj, "unit"), L"drift: unit");

			// modules/README.md: the slot table lists the slot at its order; the draft row at 90 is gone (R2 collision).
			const std::string readme = SettingsTestSupport::ReadFile(SettingsTestSupport::RepoRoot() + "src\\VP-V\\modules\\README.md");
			Assert::IsFalse(readme.empty(), L"fixture: modules/README.md is readable");
			const std::string row = "| " + std::to_string(info.order) + " | ";
			const size_t rowAt = readme.find(row);
			Assert::IsTrue(rowAt != std::string::npos, L"README slot table has a row at the TD order");
			const size_t rowEnd = readme.find('\n', rowAt);
			Assert::IsTrue(readme.substr(rowAt, rowEnd - rowAt).find("(`repair.temporal_detail`)") != std::string::npos,
				L"that row is repair.temporal_detail");
			Assert::IsTrue(readme.find("| 90 | Temporal detail") == std::string::npos, L"the colliding draft row at 90 is gone");
		}
	};
}
