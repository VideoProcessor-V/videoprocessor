// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

// Decode owner parity (AnalysisLumaSource + Vpv::AnalysisDomain): the decode owner carries the frame's shared luma
// plane and studio map. This verifies the owner against closed-form ITU-R BT.709 / BT.2020 analytical formulas and
// independent per-pixel Sample(x, y) decoding on synthetic fixtures (R210, R12B, R12L, BGRA, full-range P010 / decoded
// DV 4:2:2 / v210, and every other SyntheticAnalysisFrames kind), VP-V and Original pathway, BT.709 and BT.2020:
//   (1) the same formats need a decoded plane; (2) the plane's codes match per-pixel Sample(x, y) bit-for-bit;
//   (3) the 1024-entry studio map matches the analytical ITU-R narrow-range equation 64 + round(code * 876 / 1023);
//   (4) VpFrameAnalysis::Reduce (reading the owner) equals reducing the analytical reference plane + map. CPU only.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <VP-V/modules/input/source_analysis/VpvAnalysisLuma.h>
#include <VP-V/modules/repair/grain_split/GrainSplit.h>
#include <VP-V/modules/input/source_analysis/VpFrameAnalysis.h>
#include <VP-V/tests/SyntheticAnalysisFrames.h>
#include <VP-V/modules/input/source_analysis/tests/DvWideReference.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace DecodeOwnerIdentityTestsNs
{
	using namespace SyntheticAnalysisFrames;

	// ---- Closed-form analytical reference (ITU-R BT.709 / BT.2020 10-bit narrow-range law + independent per-pixel
	// Sample(x, y) decoding; does not call SampleLumaRow fast paths or copy VpFrameAnalysis::RoundDivide). ----
	namespace AnalyticalReference
	{
		// ITU-R BT.709 / BT.2020 10-bit narrow-range mapping: black = 16 * 4 = 64, excursion = 219 * 4 = 876, full max = 1023.
		uint16_t AnalyticalFullToLimited10(int code)
		{
			const long long mapped = std::llround(64.0 + static_cast<double>(code) * 876.0 / 1023.0);
			return static_cast<uint16_t>(mapped < 0LL ? 0 : (mapped > 1023LL ? 1023 : mapped));
		}

		std::array<uint16_t, 1024> StudioLumaMap(const VpvAnalysisLumaSource& source)
		{
			std::array<uint16_t, 1024> map{};
			const bool full = source.CodesFullRange();
			for (int code = 0; code < 1024; ++code)
				map[code] = full ? AnalyticalFullToLimited10(code) : static_cast<uint16_t>(code);
			return map;
		}

		// Independent per-pixel reference decoder: queries Sample(x, y) pixel-by-pixel without touching SampleLumaRow.
		bool DecodePerPixelReference(const VpvAnalysisLumaSource& source)
		{
			AnalysisLumaPlane* plane = source.sharedLuma.get();
			if (!plane || !source.IsValid() || plane->Ready() || !plane->TryClaim())
				return false;
			const int width = source.width, height = source.height;
			plane->Bind(source);
			plane->codes.resize(static_cast<size_t>(width) * static_cast<size_t>(height));
			for (int y = 0; y < height; ++y)
			{
				uint16_t* row = plane->codes.data() + static_cast<size_t>(y) * static_cast<size_t>(width);
				for (int x = 0; x < width; ++x)
				{
					AnalysisLumaSample sample;
					if (!source.Sample(x, y, sample))
					{
						plane->codes.clear();
						plane->codes.shrink_to_fit();
						return false;
					}
					row[x] = sample.luma;
				}
			}
			plane->Publish();
			return true;
		}

		bool Reduce(const VpvAnalysisLumaSource& source, const FrameAnalysis::Rect& picture, VpFrameAnalysis::Measured& out)
		{
			VpFrameAnalysis::Reducer reducer(picture, StudioLumaMap(source));
			VpFrameAnalysis::LumaRowReader reader(source);
			for (int y = picture.top; y < picture.bottom; ++y)
			{
				const uint16_t* row = reader.RowQ6(y, picture.left, picture.Width());
				if (!row) return false;
				reducer.AddRowQ6(y, row);
			}
			out = reducer.Finish();
			return true;
		}
	}

	std::wstring Name(Kind kind, bool limited, bool bt2020, int frame, const wchar_t* what)
	{
		return std::wstring(KindName(kind)) + (limited ? L" vp-v" : L" original") + (bt2020 ? L" bt2020" : L" bt709") +
			L" frame " + std::to_wstring(frame) + L": " + what;
	}

	void SameMeasured(const VpFrameAnalysis::Measured& a, const VpFrameAnalysis::Measured& b, const std::wstring& name)
	{
		Assert::IsTrue(a.luma.histogram == b.luma.histogram, (name + L" histogram").c_str());
		Assert::IsTrue(a.luma.samples == b.luma.samples, (name + L" samples").c_str());
		Assert::IsTrue(a.luma.mean == b.luma.mean, (name + L" mean").c_str());
		Assert::IsTrue(a.luma.apl == b.luma.apl, (name + L" apl").c_str());
		Assert::IsTrue(a.luma.minimum == b.luma.minimum && a.luma.maximum == b.luma.maximum, (name + L" extremes").c_str());
		Assert::IsTrue(a.luma.p1 == b.luma.p1 && a.luma.p50 == b.luma.p50 && a.luma.p99 == b.luma.p99, (name + L" percentiles").c_str());
		Assert::IsTrue(a.range.btb == b.range.btb && a.range.wtw == b.range.wtw, (name + L" btb/wtw").c_str());
		Assert::IsTrue(a.range.nearBlack == b.range.nearBlack && a.range.clipped == b.range.clipped, (name + L" near-black/clipped").c_str());
		// No grain comparison: jb2 (c359c921d, unit-5 grain split) retired the Reducer's CPU grain estimate, so Measured has
		// no grain field; grain is the grain split unit's product, not this reducer's. SameGrain below asserts it on that path.
	}

	// Grain on jb2's replacement path (unit-5 grain split, c359c921d): the grain split laws over the owner's plane equal
	// the same laws over the per-pixel reference plane, every band, the Wiener share, the clean / grain planes and every
	// block level and energy, exactly. Both the production CPU law (Compute, v3) and the V2 A/B baseline (ComputeV2).
	GrainSplit::Plane GrainInput(const std::vector<uint16_t>& codes)
	{
		GrainSplit::Plane y(kWidth, kHeight);
		for (size_t i = 0; i < codes.size() && i < y.v.size(); ++i)
			y.v[i] = static_cast<double>(codes[i]);
		return y;
	}

	void SameSplit(const GrainSplit::Split& a, const GrainSplit::Split& b, const std::wstring& name)
	{
		Assert::IsTrue(a.w == b.w && a.h == b.h && a.bw == b.bw && a.bh == b.bh && a.B == b.B, (name + L" grain geometry").c_str());
		const GrainSplit::Plane* pa[] = { &a.base, &a.d1, &a.d2, &a.d3, &a.f, &a.s1, &a.s2, &a.clean, &a.grain };
		const GrainSplit::Plane* pb[] = { &b.base, &b.d1, &b.d2, &b.d3, &b.f, &b.s1, &b.s2, &b.clean, &b.grain };
		for (size_t i = 0; i < sizeof(pa) / sizeof(pa[0]); ++i)
			Assert::IsTrue(pa[i]->w == pb[i]->w && pa[i]->h == pb[i]->h && pa[i]->v == pb[i]->v,
				(name + L" grain plane " + std::to_wstring(i)).c_str());
		Assert::IsTrue(a.N == b.N, (name + L" grain level N").c_str());
		Assert::IsTrue(a.e1 == b.e1 && a.e2 == b.e2 && a.e3 == b.e3, (name + L" grain block energies").c_str());
		Assert::IsFalse(a.N.empty(), (name + L" grain has blocks").c_str());
	}

	void SameGrain(const std::vector<uint16_t>& oracle, const std::vector<uint16_t>& owner, const std::wstring& name)
	{
		const GrainSplit::Plane yo = GrainInput(oracle), yw = GrainInput(owner);
		SameSplit(GrainSplit::Compute(yo, 1.0, 16), GrainSplit::Compute(yw, 1.0, 16), name + L" (v3)");
		SameSplit(GrainSplit::ComputeV2(yo, 1.0, 16, GrainSplit::ParamsV2()), GrainSplit::ComputeV2(yw, 1.0, 16, GrainSplit::ParamsV2()),
			name + L" (V2)");
	}

	TEST_CLASS(DecodeOwnerIdentityTests)
	{
	public:
		TEST_METHOD(OwnerDecodeAndMeasuredAreBitIdenticalToTheFormerPrivateDecode)
		{
			// The brief's fixtures first (R210 / R12B / R12L / BGRA / full-range YUV), then every other kind.
			const Kind named[] = { Kind::R210, Kind::R12B, Kind::R12L, Kind::Bgra, Kind::P010Full, Kind::DecodedDv422Full,
				Kind::V210Full };
			std::vector<Kind> kinds(named, named + sizeof(named) / sizeof(named[0]));
			for (int k = 0; k < static_cast<int>(Kind::Count); ++k)
			{
				bool listed = false;
				for (Kind n : named) listed = listed || n == static_cast<Kind>(k);
				if (!listed) kinds.push_back(static_cast<Kind>(k));
			}
			int decoded = 0, fullMaps = 0;
			for (Kind kind : kinds)
				for (int pathway = 0; pathway < 2; ++pathway)
					for (int matrix = 0; matrix < 2; ++matrix)
						for (int frame : { 0, 7 })
						{
							const bool limited = pathway == 0, bt2020 = matrix == 1;
							Frame fixture = Make(kind, frame);
							fixture.source.limitedDomain = limited;
							if (bt2020) fixture.source.colorspace = ColorSpace::BT_2020;
							const VpvAnalysisLumaSource base = fixture.source;
							Assert::IsTrue(base.IsValid(), Name(kind, limited, bt2020, frame, L"valid").c_str());

							// (1) expected decode requirement derived independently from the fixture Kind enum (only limited 16-bit
							// planar P010 and P210 have native readable 10-bit luma planes; NV12, full-range YUV, and packed/RGB decode).
							const bool expectedNeedsPlane = kind != Kind::P010 && kind != Kind::P210;
							Assert::AreEqual(expectedNeedsPlane, Vpv::AnalysisDomain::NeedsLumaPlane(base),
								Name(kind, limited, bt2020, frame, L"needs a plane").c_str());

							// (3) the studio map, every code.
							const auto refMap = AnalyticalReference::StudioLumaMap(base);
							Assert::IsTrue(refMap == Vpv::AnalysisDomain::StudioLumaMap(base),
								Name(kind, limited, bt2020, frame, L"studio map").c_str());
							Assert::IsTrue(refMap == VpFrameAnalysis::StudioLumaMap(base),
								Name(kind, limited, bt2020, frame, L"producer's studio map").c_str());
							fullMaps += base.CodesFullRange() ? 1 : 0;

							VpvAnalysisLumaSource ref = base;
							VpvAnalysisLumaSource owner = base;
							if (expectedNeedsPlane)
							{
								// (2) byte-equal planes against independent per-pixel Sample(x, y).
								ref.sharedLuma = std::make_shared<AnalysisLumaPlane>();
								owner.sharedLuma = std::make_shared<AnalysisLumaPlane>();
								const bool a = AnalyticalReference::DecodePerPixelReference(ref);
								const bool b = Vpv::AnalysisDomain::DecodeSharedLuma(owner);
								Assert::AreEqual(a, b, Name(kind, limited, bt2020, frame, L"decode result").c_str());
								Assert::IsTrue(a, Name(kind, limited, bt2020, frame, L"decoded").c_str());
								const std::vector<uint16_t>& x = ref.sharedLuma->codes;
								const std::vector<uint16_t>& y = owner.sharedLuma->codes;
								Assert::IsTrue(x.size() == y.size() && x.size() == static_cast<size_t>(kWidth) * kHeight,
									Name(kind, limited, bt2020, frame, L"plane size").c_str());
								Assert::IsTrue(std::memcmp(x.data(), y.data(), x.size() * sizeof(uint16_t)) == 0,
									Name(kind, limited, bt2020, frame, L"plane bytes").c_str());
								SameGrain(x, y, Name(kind, limited, bt2020, frame, L"grain split"));
								Assert::IsNotNull(owner.SharedLumaRow(0), Name(kind, limited, bt2020, frame, L"published").c_str());
								Assert::IsFalse(Vpv::AnalysisDomain::DecodeSharedLuma(owner),
									Name(kind, limited, bt2020, frame, L"decoded once").c_str());
								++decoded;
							}
							else
							{
								Assert::IsNull(owner.sharedLuma.get(),
									Name(kind, limited, bt2020, frame, L"native limited plane keeps sharedLuma null").c_str());
							}

							// (4) Measured through the production path equals the analytical reference, letterboxed and full raster.
							const FrameAnalysis::Rect pictures[] = { { 0, kBar, kWidth, kHeight - kBar }, { 0, 0, kWidth, kHeight } };
							for (const FrameAnalysis::Rect& picture : pictures)
							{
								VpFrameAnalysis::Measured want, got;
								// Packed DV tunnel is measured on its 12-bit tap (DvTunnelTapLaw code12 = Intensity >> 4,
								// tap16 = tap12 << 4, a 12-bit sample is Q6 on the 10-bit axis); reduce with DvWideReference.
								if (kind == Kind::PackedDvR210)
									Assert::IsTrue(DvWideReference::Reduce12(ref, picture, !DvWideReference::MapIsIdentity(refMap), want.luma, want.range),
										Name(kind, limited, bt2020, frame, L"reference reduce").c_str());
								else
									Assert::IsTrue(AnalyticalReference::Reduce(ref, picture, want), Name(kind, limited, bt2020, frame, L"reference reduce").c_str());
								Assert::IsTrue(VpFrameAnalysis::Reduce(owner, picture, got), Name(kind, limited, bt2020, frame, L"reduce").c_str());
								SameMeasured(want, got, Name(kind, limited, bt2020, frame, L"measured"));
							}
						}
			// The fixtures exercise both laws: decoded planes and the full -> studio map (Original pathway RGB).
			Assert::IsTrue(decoded > 0);
			Assert::IsTrue(fullMaps > 0);

			// Explicit contrast: 8-bit NV12 (carried under AnalysisLumaFormat::P010 with kNv12 encoding) requires a
			// decoded shared luma plane, whereas native limited 16-bit P010 does not.
			Frame nv12Fixture = Make(Kind::Nv12, 0);
			nv12Fixture.source.limitedDomain = true;
			Assert::IsTrue(Vpv::AnalysisDomain::NeedsLumaPlane(nv12Fixture.source), L"NV12 must require a decoded luma plane");
			nv12Fixture.source.sharedLuma = std::make_shared<AnalysisLumaPlane>();
			Assert::IsTrue(Vpv::AnalysisDomain::DecodeSharedLuma(nv12Fixture.source), L"NV12 must publish sharedLuma");
			Assert::IsNotNull(nv12Fixture.source.SharedLumaRow(0), L"NV12 sharedLuma row must be non-null after decode");

			Frame p010Fixture = Make(Kind::P010, 0);
			p010Fixture.source.limitedDomain = true;
			Assert::IsFalse(Vpv::AnalysisDomain::NeedsLumaPlane(p010Fixture.source), L"limited P010 must not require a decoded luma plane");
			Assert::IsNull(p010Fixture.source.sharedLuma.get(), L"limited P010 keeps sharedLuma null");
		}

		TEST_METHOD(StudioMapIsTheOneFullToLimitedLawForEveryCode)
		{
			// The owner's map under CodesFullRange matches the closed-form ITU-R BT.709/2020 narrow-range equation
			// (64 + round(code * 876 / 1023)) and FullLumaToLimited(code, 1) for all 1024 codes; studio codes stay identity.
			Frame original = Make(Kind::Bgra, 0);
			original.source.limitedDomain = false;
			Assert::IsTrue(original.source.CodesFullRange());
			const auto map = Vpv::AnalysisDomain::StudioLumaMap(original.source);
			const auto refMap = AnalyticalReference::StudioLumaMap(original.source);
			int nonIdentityCount = 0;
			for (int code = 0; code < 1024; ++code)
			{
				Assert::AreEqual(refMap[code], map[code]);
				Assert::AreEqual(Vpv::AnalysisDomain::FullLumaToLimited(code, 1), map[code]);
				if (map[code] != static_cast<uint16_t>(code))
					++nonIdentityCount;
			}
			Assert::AreEqual(64, static_cast<int>(map[0]));
			Assert::AreEqual(940, static_cast<int>(map[1023]));
			// Negative control: full-range studio mapping must NOT collapse to the identity map.
			Assert::IsTrue(nonIdentityCount > 900, L"full-to-limited map diverges from identity across the 10-bit range");
			const Frame vp = Make(Kind::Bgra, 0);
			Assert::IsFalse(vp.source.CodesFullRange());
			const auto identity = Vpv::AnalysisDomain::StudioLumaMap(vp.source);
			for (int code = 0; code < 1024; ++code)
				Assert::AreEqual(static_cast<uint16_t>(code), identity[code]);
			Assert::IsTrue(map != identity, L"full-range map and limited-domain identity map must differ");
		}

		TEST_METHOD(UnreadableSourceIsNeverPublished)
		{
			// Same failure behaviour as the analytical reference: an invalid source neither needs nor gets a plane.
			Frame fixture = Make(Kind::R210, 0);
			VpvAnalysisLumaSource broken = fixture.source;
			broken.dataBytes = 16;   // far too small for the raster
			Assert::IsFalse(broken.IsValid());
			Assert::IsFalse(Vpv::AnalysisDomain::NeedsLumaPlane(broken));
			broken.sharedLuma = std::make_shared<AnalysisLumaPlane>();
			VpvAnalysisLumaSource broken2 = broken;
			broken2.sharedLuma = std::make_shared<AnalysisLumaPlane>();
			Assert::AreEqual(AnalyticalReference::DecodePerPixelReference(broken2), Vpv::AnalysisDomain::DecodeSharedLuma(broken));
			Assert::IsFalse(broken.sharedLuma->Ready());
		}
	};
}
