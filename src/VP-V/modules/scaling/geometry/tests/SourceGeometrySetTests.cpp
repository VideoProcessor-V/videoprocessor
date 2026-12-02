// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// SC-17 (scaling.geometry): CPU unit and negative-control tests for SourceGeometrySet.h —
// specifically RecogniseParked, IndexOf, DetectMask gating, and ParseDetect / ConventionalPair invariants.
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/modules/scaling/geometry/SourceGeometrySet.h>

#include <cmath>
#include <cstddef>
#include <limits>
#include <string>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	TEST_CLASS(SourceGeometrySetTests)
	{
	public:
		TEST_METHOD(RecogniseParkedMatchesEveryParkedEntryAndIndexOfReturnsExactSlot)
		{
			using namespace Scaling::GeometrySet;

			std::size_t count = 0;
			const Geometry* table = Geometries(count);
			Assert::IsTrue(table != nullptr && count >= 11u, L"Geometries table must be populated");

			const DetectMask allMask = DefaultDetectMask();
			int parkedSeen = 0;
			int conventionalSeen = 0;

			// Sweep every entry on a 3840x2160 16:9 delivered raster (and 1920x1080 for 960x720).
			for (std::size_t i = 0; i < count; ++i)
			{
				Assert::AreEqual(static_cast<int>(i), IndexOf(&table[i]), L"IndexOf must return exact table index");

				double rx[2] = {}, ry[2] = {};
				const int forms = RatioForms(table[i], 3840, 2160, rx, ry);
				Assert::IsTrue(forms >= 1, L"every listed geometry must have at least one ratio form on 3840x2160");

				if (!table[i].apply)
				{
					++parkedSeen;
					// Positive: RecogniseParked returns exact pointer into table for every parked anamorphic entry.
					const Geometry* hit = RecogniseParked(rx[0], ry[0], 3840, 2160, allMask);
					Assert::IsTrue(hit == &table[i], L"RecogniseParked must return exact table pointer for parked entry");
					Assert::AreEqual(static_cast<int>(i), IndexOf(hit), L"IndexOf(RecogniseParked) must match table index");

					// Negative control 1: clearing this entry's bit in DetectMask must suppress recognition.
					const DetectMask clearedMask = allMask & ~(1u << i);
					Assert::IsNull(RecogniseParked(rx[0], ry[0], 3840, 2160, clearedMask),
						L"negative control: clearing bit in DetectMask must return nullptr");

					// Negative control 2: shifting ratio outside 0.6% tolerance must return nullptr.
					Assert::IsNull(RecogniseParked(rx[0] * 1.05, ry[0], 3840, 2160, allMask),
						L"negative control: ratio outside tolerance must not match parked entry");
				}
				else
				{
					++conventionalSeen;
					// Negative control 3: conventional (apply == true) entries must NEVER be returned by RecogniseParked.
					Assert::IsNull(RecogniseParked(rx[0], ry[0], 3840, 2160, allMask),
						L"negative control: RecogniseParked must return nullptr for apply==true conventional entries");
				}
			}

			Assert::AreEqual(3, parkedSeen, L"table must carry the 3 parked anamorphic HD entries");
			Assert::IsTrue(conventionalSeen >= 8, L"table must carry conventional apply==true entries");

			// Crop-aware recognition on 2.39:1 wide raster (3840x1606): parked 1440x1080 width-fits cleanly.
			{
				const Geometry* hdv = RecogniseParked(1440.0 / 3840.0, 1080.0 / 2160.0, 3840, 1606, allMask);
				Assert::IsNotNull(hdv, L"crop-aware 2.39:1 raster must still recognise parked HDV 1440x1080");
				Assert::AreEqual(std::string("hdv_1440x1080"), std::string(hdv->id));
			}
		}

		TEST_METHOD(RecogniseParkedAndIndexOfRejectInvalidInputsAndForeignPointers)
		{
			using namespace Scaling::GeometrySet;

			const DetectMask allMask = DefaultDetectMask();
			const double nan = std::numeric_limits<double>::quiet_NaN();

			// Invalid rasters and ratios -> nullptr.
			Assert::IsNull(RecogniseParked(0.375, 0.5, 0, 2160, allMask), L"rasterW <= 0 -> nullptr");
			Assert::IsNull(RecogniseParked(0.375, 0.5, 3840, 0, allMask), L"rasterH <= 0 -> nullptr");
			Assert::IsNull(RecogniseParked(-0.375, 0.5, 3840, 2160, allMask), L"negative rH -> nullptr");
			Assert::IsNull(RecogniseParked(0.375, 0.0, 3840, 2160, allMask), L"zero rV -> nullptr");
			Assert::IsNull(RecogniseParked(nan, 0.5, 3840, 2160, allMask), L"NaN rH -> nullptr");
			Assert::IsNull(RecogniseParked(0.375, nan, 3840, 2160, allMask), L"NaN rV -> nullptr");
			Assert::IsNull(RecogniseParked(0.375, 0.5, 3840, 2160, 0u), L"empty mask -> nullptr");

			// IndexOf negative controls: nullptr and stack copy of an entry must return -1.
			Assert::AreEqual(-1, IndexOf(nullptr), L"IndexOf(nullptr) == -1");
			std::size_t count = 0;
			const Geometry* table = Geometries(count);
			const Geometry stackCopy = table[0];
			Assert::AreEqual(-1, IndexOf(&stackCopy), L"IndexOf(&stackCopy) outside static table == -1");
			Assert::AreEqual(-1, IndexOf(table + count), L"IndexOf(one-past-end) == -1");

			// ParseDetect("conventional") omits all parked entries, while ParseDetect("all") includes them.
			DetectMask convMask = 0u;
			std::string unknown;
			Assert::IsTrue(ParseDetect("conventional", convMask, unknown) && unknown.empty());
			Assert::IsNull(RecogniseParked(1440.0 / 3840.0, 1080.0 / 2160.0, 3840, 2160, convMask),
				L"negative control: conventional DetectMask excludes parked HDV 1440x1080");
			Assert::IsNotNull(RecogniseParked(1440.0 / 3840.0, 1080.0 / 2160.0, 3840, 2160, allMask),
				L"positive control: all DetectMask includes parked HDV 1440x1080");
		}
	};
}
