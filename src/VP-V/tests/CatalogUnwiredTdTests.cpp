// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Built without the test project's precompiled header: keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// FP4 T6 (fp4-spec.md scope 3; conformance-motion row 34): once temporal detail has a renderer call site (TdHostConnection, shadow read
// path), the catalog must stop saying "no renderer call site" for exactly the rows whose declared reads that call site PERFORMS
// (UnwiredConsumers' own definition: an unwired row's every declared read is "not read", AUDIT-R2 F1):
//   wired  - the vector-demand row (VectorDemand::Consumer::TemporalDetail: BuildVectorDemandInput wants vectors while TD is active),
//            the camera row (CameraLink::CameraConsumer::TemporalDetail: declared in the unit's raising demand), and the TD face readers
//            (rows 32 / 33: kFaceMask is read while face_detect is on).
//   stays  - the module row 10 (its reads P10 / P11 / P13 / td.analysis / td.refstore / td.admission / band memo belong to the picture
//            pass, which is not connected: scope 6), the reserved engine rows 24 / 25 (no engine call), the source-geometry row 26 (the
//            read path does not read kSourceGeometry) and row 31 (the TD focus RULE, owner 2026-11-12 22:16 / 22:18, applies at the
//            picture pass; the spec keeps it declared).
// NOTE: the spec's T6 text lists rows 10 / 26 as wired; the call site reads none of their declared products, so removing them would make
// ActualReads() claim reads the code does not do (integrator ruling requested; this test follows the code's actual reads).
//
// RED on 74653bd4b: the vector-demand, camera and face rows are still listed in UnwiredConsumers(), so the wired assertions fail.
// Negative controls: the rows that stay are still listed with their reasons; the non-TD unwired rows (chroma_upscale placeholders 11 / 21,
// the scaler / sharpening / dither face readers 34-36) are untouched - the removal is exactly the wired rows, not a blanket clear.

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
		TEST_METHOD(RowsReadByTheTdHostUnitAreNoLongerListedAsUnwired)
		{
			// Fixture: the rows still exist in the catalog (wiring removes the "unwired" entry, never the row).
			for (uint16_t id : { VectorTd(), CameraTd(), Row(32), Row(33) })
				Assert::IsTrue(RowExists(id), L"fixture: the TD row is in the catalog");
			Assert::IsNull(UnwiredConsumerOf(VectorTd()), L"TD vector-demand row: wired (want(C::TemporalDetail, tdActive))");
			Assert::IsNull(UnwiredConsumerOf(CameraTd()), L"TD camera row: wired (declared in the TD raising demand)");
			Assert::IsNull(UnwiredConsumerOf(Row(32)), L"TD face (luma) row 32: wired (kFaceMask read while face_detect is on)");
			Assert::IsNull(UnwiredConsumerOf(Row(33)), L"TD face (chroma) row 33: wired (kFaceMask read while face_detect is on)");
		}

		TEST_METHOD(PicturePassEngineAndFocusRuleRowsStayDeclaredOnly)
		{
			const UnwiredConsumer* m10 = UnwiredConsumerOf(Row(10));
			const UnwiredConsumer* e24 = UnwiredConsumerOf(Row(24));
			const UnwiredConsumer* e25 = UnwiredConsumerOf(Row(25));
			const UnwiredConsumer* g26 = UnwiredConsumerOf(Row(26));
			const UnwiredConsumer* f31 = UnwiredConsumerOf(Row(31));
			Assert::IsNotNull(m10, L"module row (10) stays listed: its reads are the picture pass's (scope 6)");
			Assert::IsNotNull(e24, L"engine precursors row (24) stays listed: no engine call (scope 6)");
			Assert::IsNotNull(e25, L"engine outputs row (25) stays listed: no engine call (scope 6)");
			Assert::IsNotNull(g26, L"source-geometry row (26) stays listed: the read path does not read it");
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
