// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// TD v2 evaluation harness inputs from the SHARED units, used by both real-clip harnesses (the Step-0 tool
// tools/eval/td_step0/td_step0_harness.cpp and TdV2RealClipEvalTests.cpp), so neither builds a private copy:
//   - U14 composed vectors (motion/estimation/composed/ComposedVectors.h): the anchor's composed field current -> last
//     confirmed peak is the CHAIN of the adjacent pairs, sampled at the TD cells - not the direct field to that peak. The
//     direct peak-to-peak field is a separate measurement, so the engine's kDrift (composed vs direct at a confirmed
//     peak) is real (before 11-28 both harnesses passed the same field twice: kDrift == 0 by construction).
//   - U7 cut judge (events/shared/CutFadeJudge.h CutTracker) on U6 source statistics (lane/shared/SourceStats.h) of the
//     U3 half luma (lane/LaneCpuProducts.h HalfLumaRows): the engine's isCutOrSpanInvalid, the role detector's isCut,
//     and references never offered across a cut.
// The adjacent pairs come from the harness's own motion (a documented stand-in for VP's vector engine, P3): the
// adapter below is the IPairSource the lanes are meant to supply (ComposedVectors.h "CALLERS NOT BUILT HERE").
#pragma once

#include <VP-V/core/RobustStats.h>
#include <VP-V/modules/input/source_analysis/events/shared/CutFadeJudge.h>
#include <VP-V/modules/input/source_analysis/lane/LaneCpuProducts.h>
#include <VP-V/modules/motion/estimation/composed/ComposedVectors.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ReferenceEngine.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace TdV2::EvalInputs
{
	// The harness's adjacent pairs served to U14 (from -> to on from's grid, displacement into `to`, TD's convention).
	// trust = 1 on valid cells, 0 elsewhere: U14's uncertainty then accumulates only the landing consistency (the
	// forward/backward disagreement along the chain), the same quantity the harness puts in fbErrorPx.
	class PairSource final : public VpComposed::IPairSource
	{
	public:
		using Getter = std::function<std::shared_ptr<const CellMotionField>(int from, int to)>;
		PairSource(Getter get, int cellPx) : get_(std::move(get)), cellPx_(cellPx) {}

		bool Adjacent(uint64_t from, uint64_t to, VpComposed::PairField& out, std::string* why) const override
		{
			const std::shared_ptr<const CellMotionField> f = get_(static_cast<int>(from), static_cast<int>(to));
			if (!f || f->cellsW <= 0 || f->cellsH <= 0)
			{
				if (why != nullptr) *why = "harness pair absent";
				return false;
			}
			out = VpComposed::PairField();
			out.valid = true;
			out.gridW = f->cellsW;
			out.gridH = f->cellsH;
			out.cellPx = static_cast<double>(cellPx_);
			const size_t n = static_cast<size_t>(f->cellsW) * f->cellsH;
			out.vx.resize(n); out.vy.resize(n); out.trust.resize(n);
			for (size_t i = 0; i < n; ++i)
			{
				out.vx[i] = static_cast<float>(f->vx[i]);
				out.vy[i] = static_cast<float>(f->vy[i]);
				out.trust[i] = (i < f->valid.size() && f->valid[i] != 0u) ? 1.0f : 0.0f;
			}
			return true;
		}

	private:
		Getter get_;
		int cellPx_ = 16;
	};

	// A U14 plane (current -> current - k) sampled at the TD cell centres into the engine's field type. Camera vector and
	// cell class follow the harness's per-pair rule (median vector = camera; |v - cam| >= 0.5 px = Object, else Camera when
	// |cam| >= 0.25 px, else Still), so composed and direct fields are classified the same way.
	inline CellMotionField CellFieldFromPlane(const VpComposed::Plane& p, int cellsW, int cellsH, int cellPx)
	{
		CellMotionField mf;
		mf.cellsW = cellsW; mf.cellsH = cellsH;
		const size_t n = static_cast<size_t>(cellsW) * cellsH;
		mf.vx.assign(n, 0.0); mf.vy.assign(n, 0.0);
		mf.valid.assign(n, 0u);
		mf.confidence.assign(n, 0.0);
		mf.fbErrorPx.assign(n, 0.0);
		mf.cls.assign(n, RegionMotionClass::Still);
		std::vector<double> sx, sy;
		for (int cy = 0; cy < cellsH; ++cy)
			for (int cx = 0; cx < cellsW; ++cx)
			{
				const size_t i = static_cast<size_t>(cy) * cellsW + cx;
				const double x = (cx + 0.5) * cellPx - 0.5, y = (cy + 0.5) * cellPx - 0.5;
				const VpComposed::Plane::Warped w = p.Warp(x, y);
				mf.vx[i] = w.x - x;
				mf.vy[i] = w.y - y;
				mf.valid[i] = w.valid ? 1u : 0u;
				mf.confidence[i] = w.valid ? static_cast<double>(w.trust) : 0.0;
				mf.fbErrorPx[i] = w.valid ? static_cast<double>(w.unc) : 1.0e9;
				if (w.valid) { sx.push_back(mf.vx[i]); sy.push_back(mf.vy[i]); }
			}
		const double mx = sx.empty() ? 0.0 : RobustStats::Median(sx, RobustStats::MedianRule::MeanOfMiddle);
		const double my = sy.empty() ? 0.0 : RobustStats::Median(sy, RobustStats::MedianRule::MeanOfMiddle);
		const double camMag = std::hypot(mx, my);
		mf.camVx.assign(n, mx); mf.camVy.assign(n, my);
		for (size_t i = 0; i < n; ++i)
		{
			const double obj = std::hypot(mf.vx[i] - mx, mf.vy[i] - my);
			mf.cls[i] = (obj >= 0.5) ? RegionMotionClass::Object : (camMag >= 0.25 ? RegionMotionClass::Camera : RegionMotionClass::Still);
		}
		return mf;
	}

	// U14 product over the harness pairs, TD reader active (standard plan: 8 back + 4 ahead). One caller at a time.
	class Composer
	{
	public:
		Composer(PairSource::Getter get, int width, int height, int cellPx)
			: source_(std::move(get), cellPx), product_(&source_, MakeConfig()), w_(width), h_(height), cellPx_(cellPx)
		{
			product_.SetSourceSize(width, height);
			product_.Activate(VpComposed::Reader::TemporalDetail, true);
			product_.SetWindow(VpComposed::kAheadStandard, VpComposed::kBackStandard);
		}

		// Composed field current t -> t - k (k in 1..8). False when U14 refuses or a pair is missing (then never a guess).
		bool ComposedBack(int t, int k, CellMotionField& out, std::string* why = nullptr)
		{
			if (k < 1) return false;
			VpComposed::PlanePtr plane;
			const VpComposed::Got g = product_.Acquire(static_cast<uint64_t>(t), VpComposed::Dir::Back, static_cast<uint16_t>(k), plane, why);
			if (g != VpComposed::Got::Ok || !plane) return false;
			const int cw = (w_ + cellPx_ - 1) / cellPx_, ch = (h_ + cellPx_ - 1) / cellPx_;
			out = CellFieldFromPlane(*plane, cw, ch, cellPx_);
			return true;
		}
		// An epoch cause (cut): no plane is ever served across it.
		void Invalidate() { product_.Invalidate(); }
		// Release the planes of frames before keepFrom (the harness moves forward one frame at a time).
		void Prune(int keepFrom) { product_.Prune(static_cast<uint64_t>(keepFrom < 0 ? 0 : keepFrom), UINT64_MAX); }

	private:
		static VpComposed::Product::Config MakeConfig()
		{
			VpComposed::Product::Config c;
			c.budgetBytes = 512ull << 20; // bounded: planes of frames far behind are dropped first
			return c;
		}
		PairSource source_;
		VpComposed::Product product_;
		int w_ = 0, h_ = 0, cellPx_ = 16;
	};

	// U7 cuts from the shared judge on the received luma, exactly as the live lane computes it (U3 half luma -> U6 record
	// -> U7 CutTracker). The verdict for frame s arrives when frame s + 1 is pushed (the judge's one-frame look-ahead).
	class CutDetector
	{
	public:
		// Push the received luma of frame seq (code values at `bits`). Returns true when a verdict for an earlier frame arrived.
		bool Push(uint64_t seq, const TdV2Plane& recvY, int bits)
		{
			const uint32_t w = static_cast<uint32_t>(recvY.w), h = static_cast<uint32_t>(recvY.h);
			raw_.resize(static_cast<size_t>(w) * h);
			const double maxCode = static_cast<double>((1 << bits) - 1);
			for (size_t i = 0; i < raw_.size(); ++i)
				raw_[i] = static_cast<uint16_t>(std::lround((std::min)(maxCode, (std::max)(0.0, recvY.v[i]))));
			VpSkeleton::SourceFrameView v;
			v.seq = seq; v.luma = raw_.data(); v.width = w; v.height = h; v.strideSamples = w;
			v.msbShift = static_cast<uint8_t>(16 - bits);
			const uint32_t hw = VpLaneProducts::HalfDim(w), hh = VpLaneProducts::HalfDim(h);
			half_.resize(static_cast<size_t>(hw) * hh);
			VpLaneProducts::HalfLumaRows(v, half_.data(), 0, hh);
			std::vector<uint8_t> rec(sizeof(VpUnit::SourceStats::Record), 0u);
			VpSkeleton::Dims d; d.width = w; d.height = h;
			if (!VpLaneProducts::ComputeSourceStats(reinterpret_cast<const uint8_t*>(half_.data()), d, rec.data(), rec.size()))
				return false;
			VpUnit::SourceStats::Record r;
			std::memcpy(&r, rec.data(), sizeof(r));
			const VpUnit::CutFadeJudge::CutVerdict cv = tracker_.Push(seq, r);
			if (cv.confirmed)
			{
				cut_[cv.seq] = cv.cut;
				return true;
			}
			return false;
		}
		// Frame seq starts a new shot (a confirmed U7 cut between seq - 1 and seq). Unknown = false.
		bool CutAt(uint64_t seq) const { auto it = cut_.find(seq); return it != cut_.end() && it->second; }
		bool Known(uint64_t seq) const { return cut_.count(seq) != 0; }
		const std::map<uint64_t, bool>& All() const { return cut_; }
		void SetKnown(uint64_t seq, bool cut) { cut_[seq] = cut; }

	private:
		VpUnit::CutFadeJudge::CutTracker tracker_;
		std::vector<uint16_t> raw_, half_;
		std::map<uint64_t, bool> cut_;
	};
} // namespace TdV2::EvalInputs
