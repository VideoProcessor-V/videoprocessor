// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "DejudderCameraBindings.h"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace VpMotion
{
	namespace detail
	{
		double ModelCharacteristicSpeed(const CameraModel::Params& p, const CameraModel::Rect& pic)
		{
			if (pic.Empty() || p.type == CameraModel::ModelType::None)
				return 0.0;
			const double hw = 0.5 * pic.Width(), hh = 0.5 * pic.Height();
			const double px[5] = { 0.0, -hw, hw, hw, -hw };
			const double py[5] = { 0.0, -hh, -hh, hh, hh };
			double sumSq = 0.0;
			int ok = 0;
			for (int i = 0; i < 5; ++i)
			{
				double dx = 0.0, dy = 0.0;
				if (CameraPhase::detail::ModelDisp(p, px[i], py[i], dx, dy))
				{
					sumSq += dx * dx + dy * dy;
					++ok;
				}
			}
			return ok > 0 ? std::sqrt(sumSq / static_cast<double>(ok)) : 0.0;
		}

		double RollOffScale(double speedPx, double rollLo, double rollHi, double rollFloor)
		{
			const double floorClamped = RampMath::Clamp01NanToZero(rollFloor);
			if (!(rollHi > rollLo) || !(speedPx > rollLo))
				return 1.0;
			const double t = RampMath::Clamp01NanToZero((speedPx - rollLo) / (rollHi - rollLo));
			const double s = t * t * (3.0 - 2.0 * t);
			return 1.0 - s * (1.0 - floorClamped);
		}
	}

	void DejudderCameraState::Reset()
	{
		blend.Reset();
		stats = DejudderCameraStats();
		lastStageOrder.clear();
	}

	DejudderCameraFrame DejudderCameraState::Prepare(const CameraLink::ICameraLink* link, uint64_t seq, double phase)
	{
		DejudderCameraFrame f;
		f.wanted = config.enabled;
		f.phase = phase;
		lastStageOrder.clear();
		stats.lastAnyStageApplied = false;
		if (!config.enabled)
			return f;

		++stats.queries;
		const CameraModel::Policy policy = CameraPhase::StrictPolicy(true);
		bool isSmoothed = false;
		std::shared_ptr<const CameraModel::CameraMotion> rec = link ? link->SmoothedRecord(seq, &isSmoothed) : nullptr;
		const double w = blend.Update(policy, rec.get());
		stats.lastWeight = w;

		if (!rec || !rec->valid || !CameraModel::ReasonUsable(rec->reason) || !(w > 0.0))
		{
			f.late = true;
			stats.lastLate = true;
			stats.lastSmoothed = false;
			stats.lastCausalFallback = false;
			++stats.lateFrames;
			return f;
		}

		const CameraModel::Params& active = CameraLink::ActiveParams(*rec);
		const CameraPhase::PhaseField pf = CameraPhase::AtPhase(active, rec->picture, phase);
		if (!pf.Ok())
		{
			// Degenerate model (NaN / horizon / extreme scale): refuse visibly, never warp.
			blend.Reset();
			f.late = true;
			stats.lastWeight = 0.0;
			stats.lastLate = true;
			stats.lastSmoothed = false;
			stats.lastCausalFallback = false;
			++stats.lateFrames;
			return f;
		}

		f.active = true;
		f.smoothed = isSmoothed;
		f.late = false;
		f.weight = w;
		f.cameraSpeedPx = detail::ModelCharacteristicSpeed(active, rec->picture);
		f.field = pf;
		f.record = std::move(rec);

		stats.lastLate = false;
		stats.lastSmoothed = isSmoothed;
		stats.lastCausalFallback = !isSmoothed;
		if (isSmoothed)
			++stats.smoothedFrames;
		else
			++stats.causalFrames;
		return f;
	}

	void DejudderCameraState::ApplyHiccup(const DejudderCameraFrame& f, double cx, double cy, float measuredVx, float measuredVy,
		float& outVx, float& outVy)
	{
		outVx = measuredVx;
		outVy = measuredVy;
		if (!config.enabled || !f.active || !config.hiccup)
			return;
		double cdx = 0.0, cdy = 0.0;
		f.field.Displacement(cx, cy, cdx, cdy);
		const double w = f.weight;
		outVx = static_cast<float>((1.0 - w) * measuredVx + w * cdx);
		outVy = static_cast<float>((1.0 - w) * measuredVy + w * cdy);
		++stats.hiccupApplied;
		stats.lastAnyStageApplied = true;
		lastStageOrder.push_back(DejudderCameraStage::Hiccup);
	}

	double DejudderCameraState::ApplyRollOffRA(const DejudderCameraFrame& f, double measuredSpeedPx)
	{
		if (!config.enabled || !f.active || !config.rolloffRA)
			return detail::RollOffScale(measuredSpeedPx, config.rollLo, config.rollHi, config.rollFloor);
		const double speed = (1.0 - f.weight) * measuredSpeedPx + f.weight * f.cameraSpeedPx;
		++stats.rolloffApplied;
		stats.lastAnyStageApplied = true;
		lastStageOrder.push_back(DejudderCameraStage::RollOffRA);
		return detail::RollOffScale(speed, config.rollLo, config.rollHi, config.rollFloor);
	}

	void DejudderCameraState::ApplyDejudderPhaseGrid(const DejudderCameraFrame& f, int gridW, int gridH, double blockSize,
		const std::vector<float>& measVx, const std::vector<float>& measVy, const std::vector<uint8_t>& trusted,
		std::vector<float>& outVx, std::vector<float>& outVy)
	{
		outVx = measVx;
		outVy = measVy;
		const size_t n = static_cast<size_t>(gridW > 0 ? gridW : 0) * static_cast<size_t>(gridH > 0 ? gridH : 0);
		if (!config.enabled || !f.active || !config.dejudderWarp || !f.record || n == 0 ||
			measVx.size() < n || measVy.size() < n || trusted.size() < n)
			return;
		const CameraModel::BlockData* bd = f.record->blocks.get();
		const bool hasLabels = bd && bd->gridW == gridW && bd->gridH == gridH && bd->label.size() >= n;
		const double w = f.weight;
		for (int by = 0; by < gridH; ++by)
		{
			for (int bx = 0; bx < gridW; ++bx)
			{
				const size_t i = static_cast<size_t>(by) * static_cast<size_t>(gridW) + static_cast<size_t>(bx);
				if (hasLabels && bd->label[i] != static_cast<uint8_t>(CameraModel::Label::Camera))
					continue;   // object / overlay / unknown: never overwritten with camera warp
				if (!hasLabels && trusted[i] == 0)
					continue;
				double cx = 0.0, cy = 0.0, cdx = 0.0, cdy = 0.0;
				CameraModel::BlockCentre(bx, by, blockSize, f.record->picture, &cx, &cy);
				f.field.Displacement(cx, cy, cdx, cdy);
				outVx[i] = static_cast<float>((1.0 - w) * measVx[i] + w * cdx);
				outVy[i] = static_cast<float>((1.0 - w) * measVy[i] + w * cdy);
			}
		}
		++stats.warpApplied;
		stats.lastAnyStageApplied = true;
		lastStageOrder.push_back(DejudderCameraStage::DejudderWarp);
	}

	void DejudderCameraState::ApplyObjectSplitRB(const DejudderCameraFrame& f, double cx, double cy, float measuredVx, float measuredVy,
		float& outVx, float& outVy)
	{
		outVx = measuredVx;
		outVy = measuredVy;
		const double os = RampMath::Clamp01NanToZero(config.objectStrength);
		if (!config.enabled || !f.active || !config.objectSplitRB || os >= 1.0)
			return;
		double cdx = 0.0, cdy = 0.0;
		f.field.Displacement(cx, cy, cdx, cdy);
		const double splitVx = cdx + os * (static_cast<double>(measuredVx) - cdx);
		const double splitVy = cdy + os * (static_cast<double>(measuredVy) - cdy);
		const double w = f.weight;
		outVx = static_cast<float>((1.0 - w) * measuredVx + w * splitVx);
		outVy = static_cast<float>((1.0 - w) * measuredVy + w * splitVy);
		++stats.objectSplitApplied;
		stats.lastAnyStageApplied = true;
		lastStageOrder.push_back(DejudderCameraStage::ObjectSplitRB);
	}

	void DejudderCameraState::RunStages(const DejudderCameraFrame& f, const DejudderCameraStageInputs& in, DejudderCameraStageOutputs& out)
	{
		lastStageOrder.clear();
		stats.lastAnyStageApplied = false;

		// 1. Hiccup repair
		ApplyHiccup(f, in.hiccupCx, in.hiccupCy, in.hiccupMeasuredVx, in.hiccupMeasuredVy,
			out.hiccupOutVx, out.hiccupOutVy);
		// 2. R-A motion roll-off
		out.rollOffScale = ApplyRollOffRA(f, in.rollOffMeasuredSpeedPx);
		// 3. De-judder phase warp grid
		ApplyDejudderPhaseGrid(f, in.gridW, in.gridH, in.blockSize,
			in.gridMeasuredVx, in.gridMeasuredVy, in.gridTrusted,
			out.gridOutVx, out.gridOutVy);
		// 4. R-B camera/object split
		ApplyObjectSplitRB(f, in.objectSplitCx, in.objectSplitCy, in.objectSplitMeasuredVx, in.objectSplitMeasuredVy,
			out.objectSplitOutVx, out.objectSplitOutVy);
	}

	DejudderCameraFrame DejudderCameraState::RunFrame(const CameraLink::ICameraLink* link, uint64_t seq, double phase,
		const DejudderCameraStageInputs& in, DejudderCameraStageOutputs& out)
	{
		DejudderCameraFrame f = Prepare(link, seq, phase);
		RunStages(f, in, out);
		return f;
	}

	std::string DejudderCameraState::StatusSuffix() const
	{
		if (!config.enabled)
			return std::string();
		if (stats.lastLate && stats.lateFrames > 0)
		{
			char b[128];
			std::snprintf(b, sizeof(b), ", de-judder: camera late (%llu frames): uncompensated path used",
				static_cast<unsigned long long>(stats.lateFrames));
			return b;
		}
		if (stats.lastCausalFallback)
			return std::string(", ") + CameraLink::kCausalShortQueueText;
		if (stats.lastSmoothed)
		{
			if (!stats.lastAnyStageApplied)
				return std::string(", ") + kDejudderCameraStandbyText;
			char b[96];
			std::snprintf(b, sizeof(b), ", camera P9 weight %.2f", stats.lastWeight);
			return b;
		}
		return std::string();
	}
}
