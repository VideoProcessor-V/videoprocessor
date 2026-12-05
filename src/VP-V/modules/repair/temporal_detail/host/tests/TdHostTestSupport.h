// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// FP4 test support: a recording IExternalDemand and a recording ITdSharedProducts for the temporal-detail host unit
// (repair/temporal_detail/host/TdHostConnection.h). Every call is counted, so "off = nothing happens" is an observable zero and
// "shadow = the shared products are declared and read" an observable count. The products are SYNTHETIC records / bytes made with the
// products' own packers (QualityPattern::Record fields, FaceMask::Pack, FocusMap::Pack), never TD output written by hand.
#pragma once

#include <VP-V/modules/control/skeleton/SkeletonFacts.h>
#include <VP-V/modules/input/source_analysis/face/FaceMask.h>
#include <VP-V/modules/input/source_analysis/focus_map/FocusMap.h>
#include <VP-V/modules/input/source_analysis/identity/quality_pattern/QualityPatternRecord.h>
#include <VP-V/modules/input/source_analysis/regions/CodingEvidence.h>
#include <VP-V/modules/repair/temporal_detail/host/TdHostConnection.h>

#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <vector>

namespace TdHostTestSupport
{
	// Records every call the host unit can make on the skeleton facade.
	struct RecordingDemand : public Vpv::Skeleton::IExternalDemand
	{
		struct Declaration
		{
			const void* host = nullptr;
			const void* owner = nullptr;
			std::vector<VpSkeleton::ConsumerDecl> consumers;
			std::string reason;
		};

		bool faceWanted = false;
		unsigned long long setPlain = 0, setRaising = 0, clears = 0, memoFor = 0, leaseFor = 0, erasureQueries = 0, faceQueries = 0,
			patternQueries = 0, sceneQueries = 0;
		std::vector<Declaration> declarations;
		std::map<const void*, bool> registered;   // host -> an entry is registered now

		unsigned long long TotalCalls() const
		{
			return setPlain + setRaising + clears + memoFor + leaseFor + erasureQueries + faceQueries + patternQueries + sceneQueries;
		}

		void SetExternalDemand(const void* host, const void* owner, const std::vector<VpSkeleton::ConsumerDecl>& consumers,
			const std::vector<VpSkeleton::ProductId>&) override
		{
			++setPlain;
			declarations.push_back(Declaration{ host, owner, consumers, std::string() });
			registered[host] = true;
		}
		void ClearExternalDemand(const void* host, const void*) override
		{
			++clears;
			registered[host] = false;
		}
		void SetRaisingExternalDemand(const void* host, const void* owner, const std::vector<VpSkeleton::ConsumerDecl>& consumers,
			const std::vector<VpSkeleton::ProductId>&, const std::string& reason) override
		{
			++setRaising;
			declarations.push_back(Declaration{ host, owner, consumers, reason });
			registered[host] = true;
		}
		VpSkeleton::LaneLease LeaseFor(const void*, VpSkeleton::ProductId) override
		{
			++leaseFor;
			return VpSkeleton::LaneLease();
		}
		Vpv::Skeleton::FrameMemo MemoFor(const void*, uint64_t) override
		{
			++memoFor;
			return Vpv::Skeleton::FrameMemo();
		}
		Vpv::Skeleton::SceneAnswer SceneOf(const void*, uint64_t) const override
		{
			++const_cast<RecordingDemand*>(this)->sceneQueries;
			return Vpv::Skeleton::SceneAnswer();
		}
		uint64_t ExternalErasures(const void*) const override
		{
			++const_cast<RecordingDemand*>(this)->erasureQueries;
			return 0;
		}
		std::string QualityPatternStatusOf(const void*) const override
		{
			++const_cast<RecordingDemand*>(this)->patternQueries;
			return std::string();
		}
		bool FaceMaskWantedOf(const void*) const override
		{
			++const_cast<RecordingDemand*>(this)->faceQueries;
			return faceWanted;
		}

		// The products the LAST declaration names (all of its consumer decls).
		bool LastDeclares(VpSkeleton::ProductId p) const
		{
			if (declarations.empty())
				return false;
			for (const VpSkeleton::ConsumerDecl& d : declarations.back().consumers)
				for (size_t k = 0; k < d.count; ++k)
					if (d.consumes[k].product == p)
						return true;
			return false;
		}
	};

	// Synthetic shared products, keyed by seq. Absent keys = the product is not published for that frame.
	struct RecordingProducts : public TdV2::ITdSharedProducts
	{
		std::map<uint64_t, QualityPattern::Record> p15;
		std::map<uint64_t, VpUnit::CodingEvidence::SummaryEntry> p16;
		std::map<uint64_t, std::vector<uint8_t>> focus;
		std::map<uint64_t, std::vector<uint8_t>> face;
		unsigned long long p15Reads = 0, p16Reads = 0, focusReads = 0, faceReads = 0;

		unsigned long long TotalReads() const { return p15Reads + p16Reads + focusReads + faceReads; }

		bool ReadP15(uint64_t seq, QualityPattern::Record& rec, bool& causal) override
		{
			++p15Reads;
			causal = false;
			const auto it = p15.find(seq);
			if (it == p15.end())
				return false;
			rec = it->second;
			return true;
		}
		bool ReadP16(uint64_t seq, VpUnit::CodingEvidence::SummaryEntry& entry) override
		{
			++p16Reads;
			const auto it = p16.find(seq);
			if (it == p16.end())
				return false;
			entry = it->second;
			return true;
		}
		bool ReadFocus(uint64_t seq, std::vector<uint8_t>& bytes) override
		{
			++focusReads;
			const auto it = focus.find(seq);
			if (it == focus.end())
				return false;
			bytes = it->second;
			return true;
		}
		bool ReadFace(uint64_t seq, std::vector<uint8_t>& bytes) override
		{
			++faceReads;
			const auto it = face.find(seq);
			if (it == face.end())
				return false;
			bytes = it->second;
			return true;
		}
	};

	// A produced P15 record of `seq` (role inferred when `withRole`, else the role-less "abstained / evidence late" form).
	inline QualityPattern::Record P15Record(uint64_t seq, QualityPattern::FrameRole role, bool withRole)
	{
		QualityPattern::Record r;
		std::memset(&r, 0, sizeof(r));
		r.unit = QualityPattern::kUnitVersion;
		r.validityBits = QualityPattern::kValidScore | (withRole ? QualityPattern::kValidRole : 0u);
		r.seq = seq;
		r.role = withRole ? uint8_t(role) : uint8_t(QualityPattern::FrameRole::Unknown);
		r.leadUsed = 2;
		r.score = 0.9f;
		return r;
	}

	inline VpUnit::CodingEvidence::SummaryEntry P16Entry(uint64_t seq, double blockiness, double period, uint32_t hash)
	{
		VpUnit::CodingEvidence::SummaryEntry e;
		e.seq = seq;
		e.epoch = 1;
		e.summary.blockiness = blockiness;
		e.summary.dominantPeriod = period;
		e.summary.frameHash32 = hash;
		e.sourceBits = 10;
		return e;
	}

	// The kFocusMap CPU form of a frame (FocusMap::Geometry::Make: P11 blocks), every block valid and sharp except `marked`.
	inline std::vector<uint8_t> FocusBytes(int width, int height, int markX, int markY, uint16_t markFlags, float markDefocus)
	{
		const FocusMap::Geometry g = FocusMap::Geometry::Make(width, height);
		std::vector<uint8_t> bytes(g.Blocks() * size_t(FocusMap::kBytesPerBlock), 0);
		for (int y = 0; y < g.gh; ++y)
			for (int x = 0; x < g.gw; ++x)
			{
				FocusMap::Block b;
				b.confidence = 1.0f;
				b.flags = FocusMap::kValid;
				if (x == markX && y == markY)
				{
					b.flags = uint16_t(markFlags);
					b.defocus = markDefocus;
				}
				FocusMap::Pack(b, bytes.data() + (size_t(y) * size_t(g.gw) + size_t(x)) * size_t(FocusMap::kBytesPerBlock));
			}
		return bytes;
	}

	// The kFaceMask CPU form of a frame with the given boxes (the product's own packer).
	inline std::vector<uint8_t> FaceBytes(int width, int height, const std::vector<FaceMask::Box>& boxes)
	{
		FaceMask::Grid g;
		g.width = width;
		g.height = height;
		std::vector<uint8_t> out;
		FaceMask::Pack(g, boxes, FaceMask::kDetectorRan, out);
		return out;
	}

	inline FaceMask::Box BoxAt(float x0, float y0, float x1, float y1)
	{
		FaceMask::Box b;
		b.x0 = x0; b.y0 = y0; b.x1 = x1; b.y1 = y1; b.score = 1.0f;
		return b;
	}
}
