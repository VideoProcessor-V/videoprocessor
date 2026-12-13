// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Stage C pure header-only consumer accessors for FastObjectTrackSet:
//  * SampleObjectWarp / SampleObjectVector: exact curved/impulse mid-frame position p(phaseT)
//    + swept disocclusion capsule check (FrameInterpolator / De-Judder, zero double-ghosting).
//  * IsProtectedForTemporalDetail: dilated (r_est + 2 px) ball + swept trail protection mask
//    (Temporal Detail G5 / TD-36 / TD-37).
//  * BuildTinyMoverRois: populates CameraModel::SearchHints::Roi boxes (CameraGuidanceGpu).
//  * MicroRoiDeblurHint: exposes streak axis and deconvolved length L_est for opt-in micro-ROI
//    directional sharpening.
// Pure C++14/17, header-only, zero Windows headers, zero allocations (except optional BuildTinyMoverRois output vector).
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

#include "../global_model/GlobalModelSearchHints.h"
#include "FastObjectTypes.h"

namespace FastObjects
{
	// Audit H1: the ONE consumer test for a usable object vector: Valid (look-ahead measured) and never causal. Predicted /
	// Uncertain / Coasting / Clutter tracks never drive a warp, a vector, a search ROI or a deblur hint.
	inline bool IsMeasuredValid(const FastObjectTrack& trk)
	{
		return trk.type != TrajectoryType::Clutter &&
			trk.state == ValidityState::Valid && (trk.flags & TrackFlags::kCausalMode) == 0u;
	}

	// Audit M2: the tracks the TD protection mask covers: every real object hypothesis (Valid, Predicted, Uncertain, Coasting).
	// A veto is one-sided: protecting a doubtful ball costs a little temporal detail, skipping it smears the ball.
	inline bool IsProtectableTrack(const FastObjectTrack& trk)
	{
		return trk.type != TrajectoryType::Clutter &&
			(trk.state == ValidityState::Valid || trk.state == ValidityState::Predicted ||
			 trk.state == ValidityState::Uncertain || trk.state == ValidityState::Coasting);
	}

	// Audit M3: which frame a disoccluded (trail) pixel must be filled from at output phase phi. The ball covers p0's footprint
	// in frame t and p1's in frame t+1: a pixel under the ball at t shows background only at t+1 (FromNext), one under it at
	// t+1 only at t (FromPrev). Under it in both: no clean source (Neither: the caller keeps its own fallback). Under it in
	// neither (the middle of a long streak): both frames show background (Either).
	enum class DisocclusionFill : uint8_t
	{
		None = 0,     // not in any trail
		FromPrev = 1, // take frame t
		FromNext = 2, // take frame t+1
		Either = 3,
		Neither = 4
	};

	// Evaluates the exact trajectory position p(phaseT) in source px for phaseT in [0, 1] across pair [t, t+1].
	// LinearGlide: exact linear chord.
	// Ballistic: exact parabolic arc p0 + v*phi - 0.5*a_pair*phi*(1 - phi) passing through p(0) and p(1).
	// Impulse: exact two-leg curve passing through p(0), vertex (impulseX, impulseY) at impulseTau, and p(1) with zero overshoot.
	inline void EvaluateTrackPosition(const FastObjectTrack& trk, float phaseT, float& outX, float& outY)
	{
		const float phi = std::min(std::max(phaseT, 0.0f), 1.0f);
		const float p0x = trk.cx;
		const float p0y = trk.cy;
		const float p1x = trk.cx + trk.vx;
		const float p1y = trk.cy + trk.vy;
		const float dt2 = trk.pairSeconds * trk.pairSeconds;
		const float axPair = trk.ax * dt2;
		const float ayPair = trk.ay * dt2;

		if (trk.type == TrajectoryType::Impulse && trk.hasImpulse &&
			trk.impulseTau > 1e-4f && trk.impulseTau < 1.0f - 1e-4f)
		{
			const float tau = trk.impulseTau;
			const float psx = trk.impulseX;
			const float psy = trk.impulseY;
			if (phi <= tau)
			{
				const float u = phi / tau;
				outX = p0x + u * (psx - p0x) - 0.5f * axPair * phi * (tau - phi);
				outY = p0y + u * (psy - p0y) - 0.5f * ayPair * phi * (tau - phi);
			}
			else
			{
				const float u = (phi - tau) / (1.0f - tau);
				outX = psx + u * (p1x - psx) - 0.5f * axPair * (phi - tau) * (1.0f - phi);
				outY = psy + u * (p1y - psy) - 0.5f * ayPair * (phi - tau) * (1.0f - phi);
			}
			return;
		}

		if (trk.type == TrajectoryType::Ballistic || (trk.type == TrajectoryType::LinearGlide && (axPair != 0.0f || ayPair != 0.0f)))
		{
			const float arch = 0.5f * phi * (1.0f - phi);
			outX = p0x + phi * trk.vx - axPair * arch;
			outY = p0y + phi * trk.vy - ayPair * arch;
			return;
		}

		outX = p0x + phi * trk.vx;
		outY = p0y + phi * trk.vy;
	}

	// Evaluates whether point (x, y) lies inside an oriented shutter-integrated pill/capsule of minor radius `radiusPx`,
	// deconvolved shutter travel `streakLenPx`, and sensor exposure axis `streakAngleRad` centered at (cx, cy).
	// Total major extent is L_tot = 2 * radiusPx + max(0, streakLenPx) (centerline segment half-length = 0.5 * streakLenPx).
	inline bool ShutterCapsuleContains(
		float cx, float cy,
		float radiusPx,
		float streakLenPx,
		float streakAngleRad,
		float x, float y,
		float extraRadiusPx = 0.0f)
	{
		const float r = (std::max)(radiusPx, 1.0f) + extraRadiusPx;
		if (!(r > 0.0f))
			return false;
		if (!(streakLenPx > radiusPx))
		{
			const float dx = x - cx;
			const float dy = y - cy;
			return (dx * dx + dy * dy) <= (r * r);
		}
		const float halfChord = 0.5f * streakLenPx;
		const float ex = std::cos(streakAngleRad);
		const float ey = std::sin(streakAngleRad);
		return DistanceSqToSegment(
			x, y,
			cx - halfChord * ex, cy - halfChord * ey,
			cx + halfChord * ex, cy + halfChord * ey) <= (r * r);
	}

	// Checks whether point (x, y) lies inside a track's swept disocclusion hull (handling both single-leg
	// capsules and two-leg Impulse hulls through the bounce vertex).
	inline bool IsInsideSweptHull(const FastObjectTrack& trk, float x, float y, float extraRadiusPx = 0.0f)
	{
		// A track without a capsule (non-Valid: zero-vector contract) has no swept hull; the dilation never makes one at (0, 0).
		if (!(trk.disocclusionCapsule.radiusPx > 0.0f))
			return false;
		const float r = trk.disocclusionCapsule.radiusPx + extraRadiusPx;
		if (!(r > 0.0f))
			return false;
		const float r2 = r * r;
		if (trk.type == TrajectoryType::Impulse && trk.hasImpulse &&
			trk.impulseTau > 1e-4f && trk.impulseTau < 1.0f - 1e-4f)
		{
			const float d0 = DistanceSqToSegment(x, y, trk.cx, trk.cy, trk.impulseX, trk.impulseY);
			const float d1 = DistanceSqToSegment(x, y, trk.impulseX, trk.impulseY, trk.cx + trk.vx, trk.cy + trk.vy);
			return (d0 <= r2) || (d1 <= r2);
		}
		return CapsuleContains(trk.disocclusionCapsule, x, y, extraRadiusPx);
	}

	// Exact object-layer curved/impulse warp accessor for FrameInterpolator at output phase `phaseT` in [0, 1].
	// Returns true if (x, y) (source px) lies inside a Valid track's footprint at phaseT, providing exact
	// backward warp (outToPrev = p(0) - p(phaseT)) and forward warp (outToNext = p(1) - p(phaseT)).
	// When outside all Valid object footprints at phaseT, sets outDisoccluded = true if (x, y) lies in a
	// Valid track's swept disocclusion trail (so the caller fills uncovered background cleanly from the
	// unoccluded frame). Outside all Valid tracks & trails: returns false with outDisoccluded = false.
	inline bool SampleObjectWarp(
		const FastObjectTrackSet& trackSet,
		float x,
		float y,
		float phaseT,
		float& outToPrevX,
		float& outToPrevY,
		float& outToNextX,
		float& outToNextY,
		bool& outDisoccluded,
		uint32_t* outTrackId = nullptr,
		DisocclusionFill* outFill = nullptr)
	{
		outToPrevX = 0.0f;
		outToPrevY = 0.0f;
		outToNextX = 0.0f;
		outToNextY = 0.0f;
		outDisoccluded = false;
		if (outTrackId)
			*outTrackId = 0;
		if (outFill)
			*outFill = DisocclusionFill::None;
		bool anyPrev = false, anyNext = false, anyNeither = false, anyEither = false;

		const uint32_t n = std::min(trackSet.count, kMaxTracksHardCap);   // VPV-FALLBACK none: array bound (count never exceeds the fixed capacity)
		int bestIdx = -1;
		float bestConf = -1.0f;
		float bestPx = 0.0f, bestPy = 0.0f;
		bool anyDisocc = false;

		for (uint32_t i = 0; i < n; ++i)
		{
			const FastObjectTrack& trk = trackSet.tracks[i];
			if (!IsMeasuredValid(trk))
				continue;

			float px = 0.0f, py = 0.0f;
			EvaluateTrackPosition(trk, phaseT, px, py);

			// Map query pixel back into frame-A mask coordinates by subtracting shift (p(phaseT) - p(0)).
			const float ax = x - (px - trk.cx);
			const float ay = y - (py - trk.cy);
			const float p1X = trk.cx + trk.vx;
			const float p1Y = trk.cy + trk.vy;
			const float endStreakLen = trk.hasNextStreak ? trk.nextStreakLenPx : trk.streakLenPx;
			float endStreakAng = trk.hasNextStreak ? trk.nextStreakAngleRad : trk.streakAngleRad;
			if (!trk.hasNextStreak && trk.hasImpulse && std::isfinite(trk.impulseX) && std::isfinite(trk.impulseY))
			{
				const float postDx = p1X - trk.impulseX;
				const float postDy = p1Y - trk.impulseY;
				if (postDx * postDx + postDy * postDy > 1e-6f)
					endStreakAng = std::atan2(postDy, postDx);
			}
			const bool postImpulsePhase = (trk.type == TrajectoryType::Impulse && trk.hasImpulse && phaseT > trk.impulseTau);
			bool hitMask = false;
			if (!postImpulsePhase && trk.hasMaskBits && !trk.maskBox.Empty())
			{
				hitMask = MaskContainsPoint(trk.maskBox, trk.maskBits, true, ax, ay);
			}
			else
			{
				const float hitLen = postImpulsePhase ? endStreakLen : trk.streakLenPx;
				const float hitAng = postImpulsePhase ? endStreakAng : trk.streakAngleRad;
				hitMask = ShutterCapsuleContains(px, py, trk.radiusPx, hitLen, hitAng, x, y, 0.0f);
			}

			// Endpoint shutter-capsule footprints at t (p0) and t+1 (p1): includes elongated shutter-blur wings so
			// frame t / t+1 streak tails are cleanly classified as disoccluded rather than blended as ghost wings.
			const float rFoot = (std::max)(trk.disocclusionCapsule.radiusPx, (std::max)(trk.radiusPx, 1.0f));
			const bool under0 = ShutterCapsuleContains(trk.cx, trk.cy, rFoot, trk.streakLenPx, trk.streakAngleRad, x, y, 0.0f);
			const bool under1 = ShutterCapsuleContains(p1X, p1Y, rFoot, endStreakLen, endStreakAng, x, y, 0.0f);

			if (hitMask)
			{
				if (trk.confidence > bestConf)
				{
					bestConf = trk.confidence;
					bestIdx = static_cast<int>(i);
					bestPx = px;
					bestPy = py;
				}
			}
			else if (under0 || under1 || IsInsideSweptHull(trk, x, y, 0.0f))
			{
				anyDisocc = true;
				// M3: the phase-correct source side from the ball's shutter-capsule footprints at t (p0) and t+1 (p1).
				if (under0 && !under1) anyNext = true;
				else if (under1 && !under0) anyPrev = true;
				else if (under0 && under1) anyNeither = true;
				else anyEither = true;
			}
		}

		if (bestIdx >= 0)
		{
			const FastObjectTrack& trk = trackSet.tracks[bestIdx];
			outToPrevX = trk.cx - bestPx;
			outToPrevY = trk.cy - bestPy;
			outToNextX = (trk.cx + trk.vx) - bestPx;
			outToNextY = (trk.cy + trk.vy) - bestPy;
			outDisoccluded = false;
			if (outTrackId)
				*outTrackId = trk.id;
			return true;
		}

		outDisoccluded = anyDisocc;
		if (outFill && anyDisocc)
		{
			// Several trails over one pixel: a side both need wins; conflicting needs have no clean source.
			if (anyNeither || (anyPrev && anyNext)) *outFill = DisocclusionFill::Neither;
			else if (anyPrev) *outFill = DisocclusionFill::FromPrev;
			else if (anyNext) *outFill = DisocclusionFill::FromNext;
			else if (anyEither) *outFill = DisocclusionFill::Either;
		}
		return false;
	}

	// Convenience object-layer pair displacement accessor at output phase `phaseT` in [0, 1].
	// Returns true when (x, y) hits a Valid object at phaseT, outputting exact pair vector (vx, vy)
	// and optionally the exact mid-frame curved/impulse center (outPosX, outPosY).
	inline bool SampleObjectVector(
		const FastObjectTrackSet& trackSet,
		float x,
		float y,
		float phaseT,
		float& outVx,
		float& outVy,
		bool& outDisoccluded,
		uint32_t* outTrackId = nullptr)
	{
		float toPrevX = 0.0f, toPrevY = 0.0f, toNextX = 0.0f, toNextY = 0.0f;
		if (!SampleObjectWarp(trackSet, x, y, phaseT, toPrevX, toPrevY, toNextX, toNextY, outDisoccluded, outTrackId))
		{
			outVx = 0.0f;
			outVy = 0.0f;
			return false;
		}
		outVx = toNextX - toPrevX;
		outVy = toNextY - toPrevY;
		return true;
	}

	// Temporal Detail fast-object protection mask (spec C.2.3, Owner G5 / TD-36 / TD-37):
	// Returns true inside any protectable track's (audit M2: Valid, Predicted, Uncertain or Coasting; never Clutter) dilated
	// ball + swept trail footprint so TD sets temporal accumulation weight -> 0 and never erases a flying ball. The dilation is
	// dilatePx + 3 * posSigmaPx, so it grows with the track's position uncertainty (a coasting ball's region grows with time).
	inline bool IsProtectedForTemporalDetail(
		const FastObjectTrackSet& trackSet,
		float x,
		float y,
		float dilatePx = 2.0f)
	{
		const uint32_t n = std::min(trackSet.count, kMaxTracksHardCap);   // VPV-FALLBACK none: array bound (count never exceeds the fixed capacity)
		for (uint32_t i = 0; i < n; ++i)
		{
			const FastObjectTrack& trk = trackSet.tracks[i];
			if (!IsProtectableTrack(trk))
				continue;
			const float d = std::max(dilatePx, 0.0f) + 3.0f * std::max(trk.posSigmaPx, 0.0f);
			if (IsInsideSweptHull(trk, x, y, d))
				return true;
			// Wave-2 bidirectional TD corridor: protect the measured backward t-1 -> t swept capsule (also valid in causal
			// Predicted mode!) and the oriented shutter-streak pill at frame t so TD backward/recurrent carry never smears trails.
			const float rBase = (std::max)(trk.radiusPx, 1.0f);
			if (trk.hasBackVector)
			{
				const float rTot = rBase + d;
				if (DistanceSqToSegment(x, y, trk.cx - trk.backVx, trk.cy - trk.backVy, trk.cx, trk.cy) <= rTot * rTot)
					return true;
			}
			if (ShutterCapsuleContains(trk.cx, trk.cy, rBase, trk.streakLenPx, trk.streakAngleRad, x, y, d))
				return true;
			if (trk.hasNextStreak && IsMeasuredValid(trk) &&
				ShutterCapsuleContains(trk.cx + trk.vx, trk.cy + trk.vy, rBase, trk.nextStreakLenPx, trk.nextStreakAngleRad, x, y, d))
				return true;
			if (!trk.maskBox.Empty())
			{
				if (x >= static_cast<float>(trk.maskBox.left) - d &&
					x < static_cast<float>(trk.maskBox.right) + d &&
					y >= static_cast<float>(trk.maskBox.top) - d &&
					y < static_cast<float>(trk.maskBox.bottom) + d)
					return true;
			}
		}
		return false;
	}

	// Populates CameraModel::SearchHints::Roi boxes (block units, right/bottom exclusive) covering both
	// current and predicted landing positions of every Valid track so CameraGuidanceGpu / matcher
	// marks those blocks as BlockHint::FinerGrid (never narrowing them to the background camera vector).
	inline void BuildTinyMoverRois(
		const FastObjectTrackSet& trackSet,
		int gridW,
		int gridH,
		double blockSize,
		std::vector<CameraModel::SearchHints::Roi>& outRois,
		uint32_t maxRois = kMaxBlobs)
	{
		outRois.clear();
		if (gridW <= 0 || gridH <= 0 || !(blockSize > 0.0) || maxRois == 0)
			return;
		const uint32_t n = std::min(trackSet.count, kMaxTracksHardCap);   // VPV-FALLBACK none: array bound (count never exceeds the fixed capacity)
		const double invBlock = 1.0 / blockSize;

		auto emitBox = [&](double x0, double y0, double x1, double y1)
		{
			if (outRois.size() >= maxRois)
				return;
			CameraModel::SearchHints::Roi r;
			r.bx0 = std::min(std::max(static_cast<int>(std::floor(x0 * invBlock)), 0), gridW);
			r.by0 = std::min(std::max(static_cast<int>(std::floor(y0 * invBlock)), 0), gridH);
			r.bx1 = std::min(std::max(static_cast<int>(std::ceil(x1 * invBlock)), 0), gridW);
			r.by1 = std::min(std::max(static_cast<int>(std::ceil(y1 * invBlock)), 0), gridH);
			if (r.bx1 > r.bx0 && r.by1 > r.by0)
				outRois.push_back(r);
		};

		for (uint32_t i = 0; i < n; ++i)
		{
			const FastObjectTrack& trk = trackSet.tracks[i];
			if (!IsMeasuredValid(trk))
				continue;
			const double pad = std::fmax(static_cast<double>(trk.radiusPx), 2.0);
			if (!trk.maskBox.Empty())
			{
				emitBox(
					static_cast<double>(trk.maskBox.left) - pad,
					static_cast<double>(trk.maskBox.top) - pad,
					static_cast<double>(trk.maskBox.right) + pad,
					static_cast<double>(trk.maskBox.bottom) + pad);
				emitBox(
					static_cast<double>(trk.maskBox.left) + static_cast<double>(trk.vx) - pad,
					static_cast<double>(trk.maskBox.top) + static_cast<double>(trk.vy) - pad,
					static_cast<double>(trk.maskBox.right) + static_cast<double>(trk.vx) + pad,
					static_cast<double>(trk.maskBox.bottom) + static_cast<double>(trk.vy) + pad);
			}
			else
			{
				emitBox(trk.cx - pad, trk.cy - pad, trk.cx + pad, trk.cy + pad);
				emitBox(trk.cx + trk.vx - pad, trk.cy + trk.vy - pad, trk.cx + trk.vx + pad, trk.cy + trk.vy + pad);
			}
		}
	}

	// Micro-ROI directional motion-blur cleanup hint (spec C.4.6, opt-in future sharpening hook):
	// Returns true iff (x, y) lies inside a Valid blur-stretched track, exposing unit streak axis
	// (cos(theta), sin(theta)) and deconvolved streak length L_est (source px).
	inline bool MicroRoiDeblurHint(
		const FastObjectTrackSet& trackSet,
		float x,
		float y,
		float& outAxisX,
		float& outAxisY,
		float& outStreakLenPx)
	{
		outAxisX = 0.0f;
		outAxisY = 0.0f;
		outStreakLenPx = 0.0f;
		const uint32_t n = std::min(trackSet.count, kMaxTracksHardCap);   // VPV-FALLBACK none: array bound (count never exceeds the fixed capacity)
		for (uint32_t i = 0; i < n; ++i)
		{
			const FastObjectTrack& trk = trackSet.tracks[i];
			if (!IsMeasuredValid(trk))
				continue;
			if ((trk.flags & TrackFlags::kBlurStretched) == 0u || !(trk.streakLenPx > trk.radiusPx))
				continue;
			if (!MaskContainsPoint(trk.maskBox, trk.maskBits, trk.hasMaskBits, x, y))
				continue;
			outAxisX = std::cos(trk.streakAngleRad);
			outAxisY = std::sin(trk.streakAngleRad);
			outStreakLenPx = trk.streakLenPx;
			return true;
		}
		return false;
	}
}
