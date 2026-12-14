// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// scaling/rebase: the READER side of kRebasedPlanes (CF-D D1 / D2). The grain owners (P10 / P10c, kBandMemo, P11 / P12) compute from the
// frame's planes; at stage 0 those are the P13 source planes, at StageAfter(scaling.rebase) they are the re-based slot planes the
// re-base stage published (RebaseOwnerFills.h PublishRebasedPlanes). This one helper hands an owner the plane set of the stage its key
// names, so no owner copies a kernel or a source lookup: the same kernels run on whichever planes the key's stage selects.
//
//   stage 0     the P13 source ring view of the frame (the default key, exactly the owners' former lookup); a ONE-PLANE RGB frame is not a ring
//               frame (P13 declines it: "RGB source has no luma plane"), so it is read from the provider's offered set of the render frame
//               (SourcePlanes::Find), the same view the Entrance image is.
//   stage != 0  kRebasedPlanes with the key the owner names: the first plane of the re-based frame at its own size, or plane `plane1`.
// A decline says which product refused and why (P13's or the re-base stage's cause); the caller prefixes its own unit name.
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/modules/input/capture/SourcePlanes.h>
#include <VP-V/modules/scaling/rebase/RebaseOwnerFills.h>

#include <cstdint>
#include <memory>
#include <string>

namespace VpRebase
{
	namespace RebasedPlanes
	{
		struct SourceSetRef
		{
			VpSkeleton::AcquireResult res;                                  // keeps the memo spot (and its view) alive
			std::shared_ptr<const Vpv::Capture::SourcePlaneSet> hold;       // the offered set of a one-plane RGB frame
			const Vpv::Capture::SourcePlaneSet* facts = nullptr;            // the frame's planes, colour representation and range
			pl_tex first = nullptr;                                         // the asked plane's texture (plane `plane1`)
			std::string why;                                                // set when facts == nullptr || first == nullptr
			bool Ok() const { return facts != nullptr && first != nullptr; }
			bool Rgb() const { return facts != nullptr && facts->rgb; }
		};

		// The texture component of a one-plane RGB frame's plane `planeIndex` that holds logical channel `channel` (0 = R, 1 = G, 2 = B), from the
		// frame's component mapping (a BGRA texture is not R, G, B in order); -1 when the plane carries no such channel.
		inline int ComponentOfChannel(const Vpv::Capture::SourcePlaneSet& facts, int planeIndex, int channel)
		{
			if (planeIndex < 0 || planeIndex >= facts.planes)
				return -1;
			const int comps = facts.components[size_t(planeIndex)];
			for (int i = 0; i < comps && i < 4; ++i)
				if (facts.componentMapping[size_t(planeIndex)][size_t(i)] == channel)
					return i;
			return -1;
		}

		// The planes of frame `seq` at `stage` (0 = the source planes, else VariantKey::StageAfter(scaling.rebase)); `plane1` = the P13 plane
		// number of the plane the caller computes from (1 = luma / first plane, 2 = Cb, 3 = Cr), `width` x `height` = that plane's size the
		// key names (0 = any; the stage-0 lookup ignores it, the owner checks the size itself).
		inline SourceSetRef AcquireSourceSet(VpSkeleton::SkeletonMemo& memo, const void* host, uint64_t seq, uint8_t stage, int plane1,
			uint32_t width, uint32_t height)
		{
			SourceSetRef r;
			if (plane1 < 1 || plane1 > 4)
			{
				r.why = "plane " + std::to_string(plane1) + " is out of range (1..4)";
				return r;
			}
			const int index = plane1 - 1;
			if (stage != 0)
			{
				if (stage != OwnerFills::RebasedStage())
				{
					r.why = "stage " + std::to_string(unsigned(stage)) + " is not a stage the planes are published for (only the stage after scaling.rebase)";
					return r;
				}
				r.res = memo.Acquire(VpSkeleton::kRebasedPlanes, seq, VpSkeleton::AcquireForm::Gpu, OwnerFills::RebasedPlaneKey(plane1, width, height));
				r.facts = OwnerFills::RebasedFactsOf(r.res);
				if (!r.res.Ok() || r.res.gpu.resource == nullptr)
				{
					r.facts = nullptr;
					r.why = "no re-based plane for the frame (rebased planes: " + memo.LastCause(VpSkeleton::kRebasedPlanes) + ")";
					return r;
				}
				if (r.facts == nullptr || !OwnerFills::RebasedStampCurrent(host, r.facts)
					|| index < 0 || index >= r.facts->planes || index >= 4
					|| r.facts->tex[size_t(index)] != static_cast<pl_tex>(r.res.gpu.resource))
				{
					r.facts = nullptr;
					r.why = "no re-based plane for the frame (rebased planes: the slot was re-used by a later entrance run)";
					return r;
				}
				r.first = static_cast<pl_tex>(r.res.gpu.resource);
				return r;
			}
			const std::shared_ptr<const Vpv::Capture::SourcePlaneSet> offered = Vpv::Capture::SourcePlanes::Find(host, seq);
			if (offered && offered->rgb)
			{
				r.hold = offered;
				r.facts = offered.get();   // the facts are known even when the asked plane is absent (the caller says RGB has no such plane)
				if (index < 0 || index >= offered->planes || index >= 4 || offered->tex[size_t(index)] == nullptr)
					r.why = "the RGB frame has no plane " + std::to_string(plane1);
				else
					r.first = offered->tex[size_t(index)];
				return r;
			}
			VpSkeleton::VariantKey p13Key;
			if (plane1 > 1)
				p13Key.plane = static_cast<uint8_t>(plane1);
			r.res = memo.Acquire(VpSkeleton::kP13SourceRing, seq, VpSkeleton::AcquireForm::Gpu, p13Key);
			r.facts = Vpv::Capture::SourcePlanes::FactsOf(r.res);
			std::string planeCause;
			bool defFallbackOk = false;
			if (plane1 > 1 && (!r.res.Ok() || r.res.gpu.resource == nullptr))
			{
				planeCause = memo.LastCause(VpSkeleton::kP13SourceRing);
				// Fallback to default plane-1 acquire when P13 packs secondary planes into SourcePlaneSet::tex[index].
				VpSkeleton::AcquireResult defRes = memo.Acquire(VpSkeleton::kP13SourceRing, seq, VpSkeleton::AcquireForm::Gpu);
				const Vpv::Capture::SourcePlaneSet* defFacts = Vpv::Capture::SourcePlanes::FactsOf(defRes);
				if (defRes.Ok() && defFacts != nullptr && index >= 0 && index < defFacts->planes && index < 4 &&
					defFacts->tex[size_t(index)] != nullptr)
				{
					r.res = std::move(defRes);
					r.facts = defFacts;
					r.first = defFacts->tex[size_t(index)];
					return r;
				}
				defFallbackOk = defRes.Ok();
			}
			if (!r.res.Ok() || r.res.gpu.resource == nullptr)
			{
				r.facts = nullptr;
				const std::string cause = !planeCause.empty() ? planeCause : memo.LastCause(VpSkeleton::kP13SourceRing);
				if (plane1 > 1 && defFallbackOk)
					r.why = "the source frame has no plane " + std::to_string(plane1) + " (P13: " + cause + ")";
				else
					r.why = "no source plane for the frame (P13: " + cause + ")";
				return r;
			}
			if (plane1 > 1)
			{
				r.first = static_cast<pl_tex>(r.res.gpu.resource);
			}
			else
			{
				if (r.facts == nullptr)
				{
					r.why = "no source plane for the frame (P13: " + memo.LastCause(VpSkeleton::kP13SourceRing) + ")";
					return r;
				}
				r.first = (index >= 0 && index < r.facts->planes && index < 4)
					? (index == 0 ? static_cast<pl_tex>(r.res.gpu.resource) : r.facts->tex[size_t(index)])
					: nullptr;
			}
			if (r.first == nullptr)
				r.why = "the source frame has no plane " + std::to_string(plane1);
			return r;
		}
	}
}
