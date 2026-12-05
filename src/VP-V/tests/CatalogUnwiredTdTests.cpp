// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Built without the test project's precompiled header: keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// FP4 T6 (fp4-spec.md scope 3; conformance-motion row 34): once temporal detail has a renderer call site (TdHostConnection, shadow read
// path), the catalog must stop saying "no renderer call site" for the rows that call site now serves: the TD module row (10), its
// vector-demand row (VectorDemand::Consumer::TemporalDetail) and its camera row (CameraLink::CameraConsumer::TemporalDetail), and the
// source-geometry read path row (26). The rows that stay DECLARED ONLY until the picture pass lands keep their entries: the reserved
// engine rows 24 / 25 (no engine call: TdV2GpuEngine is out of scope, spec scope 6) and row 31 (the TD focus RULE, owner 2026-11-12
// 22:16 / 22:18, waits for the picture pass).
//
// RED on 74653bd4b: every TD row is still listed in UnwiredConsumers() (ProductCatalog.h:743-751), so the "wired rows are gone"
// assertions fail.
// Negative controls: rows 24 / 25 / 31 are still listed with their reasons; the non-TD unwired rows (the chroma_upscale placeholders 11
// and 21, the face readers of the scaler / sharpening / dither 34-36) are untouched - the removal is exactly the wired TD rows, not a
// blanket clear. No bar here is numeric.

#include <VP-V/core/ProductCatalog.h>

#include <string>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace CatalogUnwiredTdTestsNs
{
	using namespace VpSkeleton;
	using namespace VpSkeleton::Catalog;

	uint16_t Row(int index) { return uint16_t(kCatalogConsumerIdBase + index); }
	uint16_t VectorTd() { return uint16_t(VectorDemand::kConsumerIdBase + int(VectorDemand::Consumer::TemporalDetail)); }
	uint16_t CameraTd() { return uint16_t(CameraLink::kCameraConsumerIdBase + int(CameraLink::CameraConsumer::TemporalDetail)); }

	bool RowExists(uint16_t id)
	{
		for (const ConsumerRow& r : ConsumerRows())
			if (r.decl.id == id)
				return true;
		return false;
	}

	TEST_CLASS(CatalogUnwiredTdTests)
	{
	public:
		TEST_METHOD(WiredTemporalDetailRowsAreNoLongerListedAsUnwired)
		{
			// Fixture: the rows still exist in the catalog (wiring removes the "unwired" entry, never the row).
			for (uint16_t id : { Row(10), VectorTd(), CameraTd(), Row(26) })
				Assert::IsTrue(RowExists(id), L"fixture: the TD row is in the catalog");
			Assert::IsNull(UnwiredConsumerOf(Row(10)), L"TD module row (10): wired (shadow read path)");
			Assert::IsNull(UnwiredConsumerOf(VectorTd()), L"TD vector-demand row: wired (want(C::TemporalDetail, tdActive))");
			Assert::IsNull(UnwiredConsumerOf(CameraTd()), L"TD camera row: wired");
			Assert::IsNull(UnwiredConsumerOf(Row(26)), L"TD source-geometry read path row (26): wired");
		}

		TEST_METHOD(ReservedEngineAndFocusRuleRowsStayDeclaredOnly)
		{
			const UnwiredConsumer* e24 = UnwiredConsumerOf(Row(24));
			const UnwiredConsumer* e25 = UnwiredConsumerOf(Row(25));
			const UnwiredConsumer* f31 = UnwiredConsumerOf(Row(31));
			Assert::IsNotNull(e24, L"engine precursors row (24) stays listed: no engine call (scope 6)");
			Assert::IsNotNull(e25, L"engine outputs row (25) stays listed: no engine call (scope 6)");
			Assert::IsNotNull(f31, L"TD focus rule row (31) stays listed until the picture pass");
			Assert::IsTrue(std::string(e24->note).find("engine reserved") != std::string::npos, L"row 24 keeps its reason");
			Assert::IsTrue(std::string(e25->note).find("engine reserved") != std::string::npos, L"row 25 keeps its reason");
			Assert::IsTrue(std::string(f31->item).find("focus") != std::string::npos, L"row 31 is the focus rule entry");

			// Negative control: the removal is exactly the wired TD rows; the non-TD unwired rows are untouched.
			for (int index : { 11, 21, 34, 35, 36 })
				Assert::IsNotNull(UnwiredConsumerOf(Row(index)), L"non-TD unwired rows (chroma placeholders, non-TD face readers) stay");
			// And every remaining entry still names a catalog row.
			for (const UnwiredConsumer& u : UnwiredConsumers())
				Assert::IsTrue(RowExists(u.consumerId), L"every unwired id names a catalog row");
		}
	};
}
