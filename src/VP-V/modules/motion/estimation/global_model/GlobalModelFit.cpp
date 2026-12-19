// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Global camera model: the per-pair fitter (implementation plan section 1, steps 1-11).
// Pure C++14, deterministic: fixed loop orders, double sums, splitmix64, no clocks except the
// injected Config::clock, no unordered containers, no threads.
#include "GlobalModelFit.h"
#include "PhotometricVerdict.h"
#include <VP-V/core/Ramp.h>
#include <VP-V/core/RobustStats.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <exception>
#include <limits>
#include <vector>

#ifndef NOMINMAX
#define VPV_GLOBAL_MODEL_FIT_DEFINED_NOMINMAX 1
#define NOMINMAX
#endif
#include <DebugLog.h>
#ifdef VPV_GLOBAL_MODEL_FIT_DEFINED_NOMINMAX
#undef NOMINMAX
#undef VPV_GLOBAL_MODEL_FIT_DEFINED_NOMINMAX
#endif

#ifdef CAMERA_MODEL_PROFILE
// Test-only per-step profile (defined only by a profiling build of the tests; never in the product).
#include <chrono>
namespace CameraModel
{
	double g_profileMs[8] = {};
	static std::chrono::steady_clock::time_point g_profileLast;
}
#define CM_PROF_RESET() (CameraModel::g_profileLast = std::chrono::steady_clock::now())
#define CM_PROF_MARK(slot) do { const auto cmNow = std::chrono::steady_clock::now(); \
	CameraModel::g_profileMs[slot] += std::chrono::duration<double, std::milli>(cmNow - CameraModel::g_profileLast).count(); \
	CameraModel::g_profileLast = cmNow; } while (0)
#else
#define CM_PROF_RESET() ((void)0)
#define CM_PROF_MARK(slot) ((void)0)
#endif

namespace CameraModel
{
	namespace
	{
		const double kSqrt2 = 1.4142135623730951;

		inline bool FiniteF(float v) { return IsFiniteBits(v); }

		// Expected vector precision of a pair (source px): the caller's, else a quarter px per 16 px of block size.
		// Camfix R2: an NVOF field (quantumPx > 0) never assumes a precision finer than its own rounding (the robust residual scale may
		// raise it further after the winner, Fitter::Run); without a quantum this is unchanged.
		// Camfix R2F: a vector rounded to a quantum q carries an error uniform over one quantum, whose standard deviation is
		// q / sqrt(12). R2 used q itself as the sigma: a gate 3.5 x too wide, so movers one quantum off the camera joined its inliers and
		// biased the winner (real set crowd, nvof: 0.4 % -> 2.6 % confident-wrong).
		inline double QuantumSigma(double quantumPx) { return quantumPx / std::sqrt(12.0); }

		inline double PairPrecision(const PairInput& in)
		{
			const double base = in.precisionPx > 0 ? in.precisionPx : 0.25 * in.blockSize / 16.0;
			return in.quantumPx > 0 ? std::max(base, QuantumSigma(in.quantumPx)) : base;
		}


		// The usable, stratified sample set of one pair (picture-centred positions).
		struct Field
		{
			int gridW = 0, gridH = 0;
			double blockSize = 0;
			Rect pic;
			double prec = 0;                 // vector precision, source px
			double quantumPx = 0;            // source vector quantization step (0 = continuous)
			double halfDiag = 0;             // picture half diagonal
			double diag = 0;
			double absThr = 0;               // absThresholdSigmas * prec
			double rel = 0;                  // relThreshold
			std::vector<Sample> s;           // w = trust
			std::vector<int> blk;            // block index per sample
			std::vector<uint8_t> excluded;   // per block: strictly bars or text guard (NEVER water)
			const std::vector<uint8_t>* waterExcluded = nullptr;   // CE-WATER-C1: separate per-block water mask (not Overlay/Excluded)
			double preWaterRingMass = 0;     // border-ring stratified trust mass before water exclusion (for remaining-rigid-support guard)
			double preWaterTrustedMass = 0;  // total stratified trust mass before water exclusion (for remaining-rigid-support guard)
			int bx0 = 0, bx1 = 0, by0 = 0, by1 = 0;   // grid rectangle whose block centres lie inside the picture
			int cellsX = 1, cellsY = 1, cellsWithSample = 0;
			double trustSum = 0;
		};

		struct Score
		{
			int inliers = 0;
			double cost = 0;
		};

		inline bool Better(const Score& a, const Score& b)
		{
			if (a.inliers != b.inliers)
				return a.inliers > b.inliers;
			return a.cost < b.cost;
		}

		// The ambiguity below which a record is Ambiguous (a competing motion with about a third or more of the camera's support,
		// on the 0.5 ratio scale of the competitor tests). One value for the verdict (Finish) and the round-3 dominance test.
		constexpr double kAmbiguousGate = 0.35;

		// Squared agreement threshold from the squared predicted magnitude: max(abs, rel * |pred|)^2.
		inline double Threshold2(const Field& f, double pm2)
		{
			return std::max(f.absThr * f.absThr, f.rel * f.rel * pm2);
		}

		// The same squared agreement threshold for an explicit absolute threshold and relative factor (no Field): used where a gate must
		// measure a layer's noise under the floor threshold rather than the possibly raised one of f.
		inline double Threshold2At(double absThr, double rel, double pm2)
		{
			return std::max(absThr * absThr, rel * rel * pm2);
		}

		// True when p has no perspective row (h6 = h7 = 0, h8 = 1): the division by w is skipped.
		inline bool AffineRow(const Params& p) { return p.h[6] == 0.0 && p.h[7] == 0.0 && p.h[8] == 1.0; }

		// Model displacement at a point (Displacement(); the affine-row case skips the 1/w).
		inline void Disp(const Params& p, bool affine, double x, double y, double* dx, double* dy)
		{
			if (affine)
			{
				*dx = p.h[0] * x + p.h[1] * y + p.h[2] - x;
				*dy = p.h[3] * x + p.h[4] * y + p.h[5] - y;
			}
			else
				Displacement(p, x, y, dx, dy);
		}

		// Squared residual and squared predicted magnitude (no square roots).
		inline void ResidualSq(const Params& p, bool affine, const Sample& s, double* r2, double* pm2)
		{
			double dx, dy;
			Disp(p, affine, s.x, s.y, &dx, &dy);
			const double ex = s.dx - dx, ey = s.dy - dy;
			*r2 = ex * ex + ey * ey;
			*pm2 = dx * dx + dy * dy;
		}

		// erfc on [0, 3/sqrt(2)] from a fixed table with linear interpolation (abs error < 1e-6; built once,
		// deterministic). The MAGSAC++-style weight only needs it below 3 sigma.
		const int kErfcTable = 4096;
		const double kErfcMax = 3.0 / kSqrt2;
		struct ErfcTable
		{
			double v[kErfcTable + 2];
			ErfcTable() { for (int i = 0; i <= kErfcTable + 1; ++i) v[i] = std::erfc(kErfcMax * i / kErfcTable); }
		};
		inline double ErfcFast(double x)
		{
			static const ErfcTable t;
			const double u = x * (kErfcTable / kErfcMax);
			if (!(u < kErfcTable))
				return t.v[kErfcTable];
			const int i = static_cast<int>(u);
			const double a = u - i;
			return t.v[i] + a * (t.v[i + 1] - t.v[i]);
		}

		// MAGSAC++-style sigma-marginalised weight: 1 at 0, 0 beyond 3 sigma (squared inputs).
		// kMagCutoffSq = 3^2 = 9 matches kErfcMax = 3 / sqrt(2); dividing Threshold2 by kMagCutoffSq
		// aligns MagW2's support boundary to exact 1 * Threshold2 for inlier-band IRLS refinement.
		constexpr double kMagCutoffSq = 9.0;
		inline double MagW2(double r2, double sigma2)
		{
			if (!(r2 < kMagCutoffSq * sigma2))
				return 0.0;
			return ErfcFast(std::sqrt(r2 / (2.0 * sigma2)));
		}

		Score ScoreOn(const Field& f, const Params& p, const int* idx, int n)
		{
			Score sc;
			const bool aff = AffineRow(p);
			const Sample* const samples = f.s.data();
			if (idx != nullptr)
			{
				for (int k = 0; k < n; ++k)
				{
					const Sample& s = samples[idx[k]];
					double r2, pm2;
					ResidualSq(p, aff, s, &r2, &pm2);
					const double t2 = Threshold2(f, pm2);
					if (r2 <= t2)
						++sc.inliers;
					sc.cost += s.w * ((r2 < t2) ? r2 : t2);
				}
			}
			else
			{
				const int count = static_cast<int>(f.s.size());
				for (int k = 0; k < count; ++k)
				{
					const Sample& s = samples[k];
					double r2, pm2;
					ResidualSq(p, aff, s, &r2, &pm2);
					const double t2 = Threshold2(f, pm2);
					if (r2 <= t2)
						++sc.inliers;
					sc.cost += s.w * ((r2 < t2) ? r2 : t2);
				}
			}
			return sc;
		}

		// MAGSAC weights of the samples under an explicit absolute threshold (BuildWeighted passes f's own).
		void BuildWeightedAt(const Field& f, double absThr, const std::vector<Sample>& samples, const Params& p, std::vector<Sample>& out)
		{
			out.clear();
			const bool aff = AffineRow(p);
			for (size_t i = 0; i < samples.size(); ++i)
			{
				double r2, pm2;
				ResidualSq(p, aff, samples[i], &r2, &pm2);
				const double w = samples[i].w * MagW2(r2, Threshold2At(absThr, f.rel, pm2));
				if (w > 0.0)
				{
					Sample q = samples[i];
					q.w = w;
					out.push_back(q);
				}
			}
		}

		void BuildWeighted(const Field& f, const std::vector<Sample>& samples, const Params& p, std::vector<Sample>& out)
		{
			BuildWeightedAt(f, f.absThr, samples, p, out);
		}

		// Inlier-band MAGSAC weights: sigma2 = Threshold2 / kMagCutoffSq so the support cutoff is exact 1 * Threshold2.
		// On quantized Translation fields (quantumPx > 0), keep the hard cutoff strictly at 1 * Threshold2At(absThr, ...)
		// while flooring the Gaussian kernel variance at 2 * quantumPx^2 (the squared 2D lattice cell diagonal) so IRLS
		// averages all enclosing lattice vertices without mode-seeking collapse onto a single grid point.
		void BuildWeightedInBandAt(const Field& f, double absThr, const std::vector<Sample>& samples, const Params& p, std::vector<Sample>& out)
		{
			out.clear();
			const bool aff = AffineRow(p);
			const double qSigma2 = (f.quantumPx > 0.0 && p.type == ModelType::Translation)
				? (2.0 * f.quantumPx * f.quantumPx)
				: 0.0;
			for (size_t i = 0; i < samples.size(); ++i)
			{
				double r2, pm2;
				ResidualSq(p, aff, samples[i], &r2, &pm2);
				const double t2 = Threshold2At(absThr, f.rel, pm2);
				if (!(r2 < t2))
					continue;
				const double sig2 = (std::max)(t2 / kMagCutoffSq, qSigma2);
				const double w = samples[i].w * MagW2(r2, sig2);
				if (w > 0.0)
				{
					Sample q = samples[i];
					q.w = w;
					out.push_back(q);
				}
			}
		}

		void BuildWeightedInBand(const Field& f, const std::vector<Sample>& samples, const Params& p, std::vector<Sample>& out)
		{
			BuildWeightedInBandAt(f, f.absThr, samples, p, out);
		}

		uint32_t CountWeightedInBand(const Field& f, const std::vector<Sample>& samples, const Params& p)
		{
			uint32_t count = 0;
			const bool aff = AffineRow(p);
			for (size_t i = 0; i < samples.size(); ++i)
			{
				double r2, pm2;
				ResidualSq(p, aff, samples[i], &r2, &pm2);
				if (samples[i].w * MagW2(r2, Threshold2(f, pm2) / kMagCutoffSq) > 0.0)
					++count;
			}
			return count;
		}

		bool FitFieldWeighted(const Field& f, double prec, ModelType type, const Sample* s, int count, Params& out)
		{
			if (type == ModelType::Rotation3D)
			{
				if (s == nullptr || count < MinimalCount(ModelType::Rotation3D))
					return false;
				double fisherCond = 0.0;
				if (!FitRotation3DWeighted(s, count, (std::max)(256.0, f.diag), prec,
					static_cast<double>(f.pic.Width()), static_cast<double>(f.pic.Height()), out, &fisherCond))
					return false;
				return fisherCond >= 0.01;
			}
			return FitWeighted(type, s, count, f.halfDiag, out);
		}

		// IRLS refinement of p (its own type) under an explicit absolute threshold and vector precision (Refine passes f's own; the
		// object layer passes the floor, so the camera layer's samples inside a raised band do not keep pulling it).
		// True when at least one iteration was accepted.
		bool RefineAt(const Field& f, double absThr, double prec, const std::vector<Sample>& samples, Params& p, int iterations,
			std::vector<Sample>* scratchBuf = nullptr)
		{
			if (p.type == ModelType::None)
				return false;
			bool any = false;
			std::vector<Sample> localBuf;
			std::vector<Sample>& buf = scratchBuf ? *scratchBuf : localBuf;
			buf.reserve(samples.size());
			for (int it = 0; it < iterations; ++it)
			{
				BuildWeightedAt(f, absThr, samples, p, buf);
				if (static_cast<int>(buf.size()) < MinimalCount(p.type))
					break;
				Params q;
				if (!FitFieldWeighted(f, prec, p.type, buf.data(), static_cast<int>(buf.size()), q))
					break;
				q.type = p.type;
				if (IsDegenerate(q, f.pic))
					break;
				// Converged: the step moved no picture corner by more than 1% of the vector precision; further
				// iterations would change the model by less than that, so they are skipped (a stopping rule,
				// not a fixed point).
				const bool converged = MaxCornerDifference(q, p, f.pic) * f.diag <= 0.01 * prec;
				p = q;
				any = true;
				if (converged)
					break;
			}
			return any;
		}

		bool Refine(const Field& f, const std::vector<Sample>& samples, Params& p, int iterations, std::vector<Sample>* scratchBuf = nullptr)
		{
			return RefineAt(f, f.absThr, f.prec, samples, p, iterations, scratchBuf);
		}

		// IRLS refinement restricted strictly to the 1 * Threshold2 inlier band (MagW2 cutoff aligned via kMagCutoffSq).
		bool RefineInBandAt(const Field& f, double absThr, double prec, const std::vector<Sample>& samples, Params& p, int iterations,
			std::vector<Sample>* scratchBuf = nullptr)
		{
			if (p.type == ModelType::None)
				return false;
			bool any = false;
			std::vector<Sample> localBuf;
			std::vector<Sample>& buf = scratchBuf ? *scratchBuf : localBuf;
			buf.reserve(samples.size());
			for (int it = 0; it < iterations; ++it)
			{
				BuildWeightedInBandAt(f, absThr, samples, p, buf);
				if (static_cast<int>(buf.size()) < MinimalCount(p.type))
					break;
				Params q;
				if (!FitFieldWeighted(f, prec, p.type, buf.data(), static_cast<int>(buf.size()), q))
					break;
				q.type = p.type;
				if (IsDegenerate(q, f.pic))
					break;
				const bool converged = MaxCornerDifference(q, p, f.pic) * f.diag <= 0.01 * prec;
				p = q;
				any = true;
				if (converged)
					break;
			}
			return any;
		}

		bool RefineInBand(const Field& f, const std::vector<Sample>& samples, Params& p, int iterations, std::vector<Sample>* scratchBuf = nullptr)
		{
			// On quantized Translation fields (quantumPx > 0), floor bandThr at the exact 2D lattice cell diagonal
			// sqrt(2) * quantumPx (matching Voronoi EM's layerBand) so all enclosing lattice vertices stay in-band
			// without widening Similarity/Affine/Homography bands across separate motion layers.
			const double bandThr = (f.quantumPx > 0.0 && p.type == ModelType::Translation)
				? (std::max)(f.absThr, kSqrt2 * f.quantumPx)
				: f.absThr;
			return RefineInBandAt(f, bandThr, f.prec, samples, p, iterations, scratchBuf);
		}

		int ParamCount(ModelType t)
		{
			switch (t)
			{
			case ModelType::Translation: return 2;
			case ModelType::Rotation3D: return 4;
			case ModelType::Similarity: return 4;
			case ModelType::Affine: return 6;
			case ModelType::Homography: return 8;
			default: return 0;
			}
		}

		inline int Quadrant(double x, double y) { return (x >= 0 ? 1 : 0) + (y >= 0 ? 2 : 0); }

		int CountQuadrants(const std::vector<Sample>& samples, double quadrantMinShare)
		{
			double qMass[4] = { 0.0, 0.0, 0.0, 0.0 }, massTotal = 0.0;
			for (size_t i = 0; i < samples.size(); ++i)
			{
				qMass[Quadrant(samples[i].x, samples[i].y)] += samples[i].w;
				massTotal += samples[i].w;
			}
			int quadrants = 0;
			for (int q = 0; q < 4; ++q)
				if (massTotal > 0.0 && qMass[q] / massTotal >= quadrantMinShare)
					++quadrants;
			return quadrants;
		}

		enum class BendRejectKind : uint8_t
		{
			None = 0,
			Step = 1,
			Hinge = 2
		};

		// Exact 3x3 Gaussian elimination with partial pivoting and numerical conditioning guard (1e-12 * max diag).
		bool Solve3x3(const double G[3][3], const double rhs[3], double out[3])
		{
			double a[3][3];
			double b[3];
			double scale = 0.0;
			for (int r = 0; r < 3; ++r)
			{
				b[r] = rhs[r];
				for (int c = 0; c < 3; ++c)
					a[r][c] = G[r][c];
				scale = std::max(scale, std::fabs(a[r][r]));
			}
			if (!(scale > 0.0) || !IsFiniteBits(scale))
				return false;
			for (int c = 0; c < 3; ++c)
			{
				int piv = c;
				for (int r = c + 1; r < 3; ++r)
					if (std::fabs(a[r][c]) > std::fabs(a[piv][c]))
						piv = r;
				if (!(std::fabs(a[piv][c]) > 1e-12 * scale) || !IsFiniteBits(a[piv][c]))
					return false;
				if (piv != c)
				{
					for (int k = c; k < 3; ++k)
						std::swap(a[c][k], a[piv][k]);
					std::swap(b[c], b[piv]);
				}
				for (int r = c + 1; r < 3; ++r)
				{
					const double f = a[r][c] / a[c][c];
					for (int k = c; k < 3; ++k)
						a[r][k] -= f * a[c][k];
					b[r] -= f * b[c];
				}
			}
			for (int r = 2; r >= 0; --r)
			{
				double v = b[r];
				for (int k = r + 1; k < 3; ++k)
					v -= a[r][k] * out[k];
				out[r] = v / a[r][r];
				if (!IsFiniteBits(out[r]))
					return false;
			}
			return true;
		}

		// Mechanism 3A + 3.1-B: Union-inlier Affine/Homography step, 1-hinge, and nested-model core-preservation
		// bend verification (zero magic numbers).
		// Runs strictly on in(pHigh) U in(pLow) finite samples (truncated MSAC costs) and ONLY for Affine / Homography,
		// over the 4 elementary symmetry axes {(1,0), (0,1), (1/sqrt(2),1/sqrt(2)), (1/sqrt(2),-1/sqrt(2))} and quartile cuts
		// q in {1, 2, 3}, testing four complementary zero-magic-number criteria:
		//  - 3A-1 (5-DOF 2-Translation): catches steps > absThr with 1-cut-DOF complexity penalty.
		//  - 3A-2 (10-DOF 2-Similarity: 4+4+2 cut DOF): catches two rotating/zooming halves > absThr when both halves
		//    strictly beat pHigh with exact (10 - ParamCount(pHigh)) extra-DOF complexity penalty.
		//  - 3A-3 (3-DOF 1-Hinge piecewise-linear ramp): fits r(u) ~ c0 + c1*u_n + g*max(0, u_n) via exact 3x3 normal
		//    equations on union support; catches wide smooth NVOF sigmoid/hinge ramps with 3*complexityPenaltyPerParam
		//    drop, kinkPx > absThr, and kinkPx > 0.5 * highLowRmsPx (sample-weighted RMS upgrade over union support).
		//  - 3.1-B Nested-Model Core-Preservation: pLow is nested inside pHigh, so a genuine planar upgrade preserves or
		//    improves pLow's own inlier core S_low; if pHigh degrades S_low beyond (1 + complexityPenaltyPerParam * extraDOF),
		//    reject pHigh as a shear bridge off the camera core.
		BendRejectKind IsStepBendUpgradeAt(const Field& f, double absThr, double prec, const Config& c,
			const std::vector<Sample>& samples, const Params& pHigh, const Params& pLow, int irls)
		{
			if (pHigh.type != ModelType::Rotation3D && pHigh.type != ModelType::Similarity && pHigh.type != ModelType::Affine && pHigh.type != ModelType::Homography)
				return BendRejectKind::None;
			if (samples.size() < 4u || !(prec > 0.0) || !(absThr > 0.0))
				return BendRejectKind::None;
			const bool isSim = (pHigh.type == ModelType::Similarity);

			const bool hiAff = AffineRow(pHigh);
			const bool haveLow = (pLow.type != ModelType::None);
			const bool loAff = haveLow ? AffineRow(pLow) : true;
			std::vector<Sample> inl;
			std::vector<double> inlCost, inlT2, inlRx, inlRy;
			inl.reserve(samples.size());
			inlCost.reserve(samples.size());
			inlT2.reserve(samples.size());
			inlRx.reserve(samples.size());
			inlRy.reserve(samples.size());
			double costPlane = 0.0, tinyS = 0.0;
			int nLowCore = 0;
			double costLowOnLow = 0.0, costHighOnLow = 0.0, tinyLow = 0.0, costLowOnUnion = 0.0;
			double sumHighLowW = 0.0, sumHighLowD2 = 0.0;
			for (size_t i = 0; i < samples.size(); ++i)
			{
				const Sample& s = samples[i];
				if (!IsFiniteBits(s.x) || !IsFiniteBits(s.y) || !IsFiniteBits(s.dx) || !IsFiniteBits(s.dy)
					|| !IsFiniteBits(s.w) || !(s.w > 0.0))
					continue;
				double dx = 0.0, dy = 0.0;
				Disp(pHigh, hiAff, s.x, s.y, &dx, &dy);
				if (!IsFiniteBits(dx) || !IsFiniteBits(dy))
					continue;
				const double rx = s.dx - dx, ry = s.dy - dy;
				const double r2 = rx * rx + ry * ry;
				const double pm2 = dx * dx + dy * dy;
				const double t2 = Threshold2At(absThr, f.rel, pm2);
				const bool inHigh = (r2 <= t2);

				bool inLow = false;
				bool lowFinite = false;
				double ldx = 0.0, ldy = 0.0;
				double rLow2 = 0.0;
				double lowTrunc = t2;
				if (haveLow)
				{
					Disp(pLow, loAff, s.x, s.y, &ldx, &ldy);
					if (IsFiniteBits(ldx) && IsFiniteBits(ldy))
					{
						lowFinite = true;
						const double lrx = s.dx - ldx, lry = s.dy - ldy;
						rLow2 = lrx * lrx + lry * lry;
						const double lpm2 = ldx * ldx + ldy * ldy;
						const double lt2 = Threshold2At(absThr, f.rel, lpm2);
						inLow = (rLow2 <= lt2);
						lowTrunc = (rLow2 < lt2) ? rLow2 : lt2;
					}
				}
				if (inLow)
				{
					++nLowCore;
					costLowOnLow += s.w * rLow2;
					costHighOnLow += s.w * ((r2 < t2) ? r2 : t2);
					tinyLow += s.w * (0.5 * prec) * (0.5 * prec);
				}
				if (!inHigh && !inLow)
					continue;
				if (lowFinite)
				{
					const double dhlx = dx - ldx, dhly = dy - ldy;
					sumHighLowW += s.w;
					sumHighLowD2 += s.w * (dhlx * dhlx + dhly * dhly);
				}
				// Union support in(pHigh) U in(pLow) with truncated MSAC cost so 3A-1/3A-2/3A-3 see the full divergence.
				const double sc = s.w * ((r2 < t2) ? r2 : t2);
				inl.push_back(s);
				inlCost.push_back(sc);
				inlT2.push_back(t2);
				inlRx.push_back(rx);
				inlRy.push_back(ry);
				costPlane += sc;
				costLowOnUnion += s.w * lowTrunc;
				tinyS += s.w * (0.5 * prec) * (0.5 * prec);
			}
			const size_t M = inl.size();
			if (M < 4u || !(std::max(costPlane, tinyS) > 0.0))
				return BendRejectKind::None;

			// Sample-weighted RMS displacement upgrade from pLow to pHigh over the exact union support `inl` on which
			// 3A-3 evaluates `kinkPx` (matched to `kinkPx`'s distribution rather than worst-case single-corner
			// extrapolation when `pLow` anchors on one plateau of a ramp/sigmoid).
			const double highLowRmsPx = (haveLow && sumHighLowW > 0.0)
				? std::sqrt(sumHighLowD2 / sumHighLowW)
				: 0.0;
			const double reqDrop2T = c.complexityPenaltyPerParam;                                              // 1 cut DOF
			const double reqDrop2S = c.complexityPenaltyPerParam * static_cast<double>(10 - ParamCount(pHigh.type)); // 4+4+2 cut DOF
			const double reqDropHinge = 3.0 * c.complexityPenaltyPerParam;                                     // 3 DOF: gx, gy, u_c
			const int polishIters = std::min(2, std::max(0, irls));

			const double kInvSqrt2 = 1.0 / kSqrt2;
			const double kAxes[4][2] = {
				{ 1.0, 0.0 },
				{ 0.0, 1.0 },
				{ kInvSqrt2, kInvSqrt2 },
				{ kInvSqrt2, -kInvSqrt2 }
			};

			struct ProjEntry
			{
				double proj;
				size_t pos;
			};
			std::vector<ProjEntry> proj;
			proj.reserve(M);
			std::vector<Sample> sortedS(M);
			std::vector<double> sortedPlaneCost(M), sortedT2(M), sortedRx(M), sortedRy(M);
			std::vector<Sample> halfBuf, refineBuf;
			halfBuf.reserve(M);
			refineBuf.reserve(M);

			auto evalHalfCost = [&](const Params& p, size_t lo, size_t hi)
			{
				double cost = 0.0;
				for (size_t i = lo; i < hi; ++i)
				{
					double r2, pm2;
					ResidualSq(p, true, sortedS[i], &r2, &pm2);
					const double t2 = Threshold2At(absThr, f.rel, pm2);
					cost += sortedS[i].w * ((r2 < t2) ? r2 : t2);
				}
				return cost;
			};

			auto fitHalfModel = [&](ModelType halfTy, size_t lo, size_t hi, Params& outHalf, double& outCost) -> bool
			{
				const int n = static_cast<int>(hi - lo);
				if (n < MinimalCount(halfTy) + 1)
					return false;
				halfBuf.assign(sortedS.begin() + static_cast<std::ptrdiff_t>(lo),
					sortedS.begin() + static_cast<std::ptrdiff_t>(hi));
				Params p;
				if (!FitWeighted(halfTy, halfBuf.data(), n, f.halfDiag, p))
					return false;
				p.type = halfTy;
				if (IsDegenerate(p, f.pic))
					return false;
				double bestC = evalHalfCost(p, lo, hi);
				Params bestP = p;
				if (polishIters > 0)
				{
					Params pol = p;
					if (RefineInBandAt(f, absThr, prec, halfBuf, pol, polishIters, &refineBuf) && !IsDegenerate(pol, f.pic))
					{
						const double cPol = evalHalfCost(pol, lo, hi);
						if (cPol < bestC)
						{
							bestP = pol;
							bestC = cPol;
						}
					}
				}
				outHalf = bestP;
				outCost = bestC;
				return true;
			};

			bool anyHinge = false;
			for (int ai = 0; ai < 4; ++ai)
			{
				const double ux = kAxes[ai][0], uy = kAxes[ai][1];
				proj.clear();
				for (size_t pos = 0; pos < M; ++pos)
				{
					const double pVal = ux * inl[pos].x + uy * inl[pos].y;
					if (!IsFiniteBits(pVal))
						continue;
					proj.push_back({ pVal, pos });
				}
				const size_t Mp = proj.size();
				if (Mp < 4u)
					continue;
				std::sort(proj.begin(), proj.end(), [](const ProjEntry& lhs, const ProjEntry& rhs)
				{
					if (lhs.proj != rhs.proj)
						return lhs.proj < rhs.proj;
					return lhs.pos < rhs.pos;
				});
				double axisPlaneCost = 0.0, axisTinyS = 0.0;
				for (size_t i = 0; i < Mp; ++i)
				{
					const size_t pos = proj[i].pos;
					sortedS[i] = inl[pos];
					sortedPlaneCost[i] = inlCost[pos];
					sortedT2[i] = inlT2[pos];
					sortedRx[i] = inlRx[pos];
					sortedRy[i] = inlRy[pos];
					axisPlaneCost += inlCost[pos];
					axisTinyS += inl[pos].w * (0.5 * prec) * (0.5 * prec);
				}
				const double axisDenom = std::max(axisPlaneCost, axisTinyS);
				if (!(axisDenom > 0.0))
					continue;
				const double uMin = proj[0].proj;
				const double uMax = proj[Mp - 1u].proj;
				const double span = uMax - uMin;
				// Mechanism 3.2-A2: orthogonal axis range [vMin, vMax] over inl for cut-seam jump evaluation.
				const double vx = -uy, vy = ux;
				double vMin = 0.0, vMax = 0.0;
				bool haveV = false;
				for (size_t i = 0; i < Mp; ++i)
				{
					const double vVal = vx * sortedS[i].x + vy * sortedS[i].y;
					if (!IsFiniteBits(vVal))
						continue;
					if (!haveV) { vMin = vMax = vVal; haveV = true; }
					else { if (vVal < vMin) vMin = vVal; if (vVal > vMax) vMax = vVal; }
				}

				for (int qNum = 1; qNum <= 3; ++qNum)
				{
					const size_t cut = (Mp * static_cast<size_t>(qNum)) / 4u;
					if (cut < 2u || Mp - cut < 2u)
						continue;
					const double uc = 0.5 * (proj[cut - 1u].proj + proj[cut].proj);

					// 3A-1 + 3.2-B1 (5-DOF 2-Translation):
					// For Similarity (4 DOF vs 5 DOF = 1 extra DOF), require step > absThr and both halves strictly beating
					// pHigh on union inliers (blocking two-layer step bends while preserving genuine Similarity + movers).
					// For Affine/Homography, use the exact 2-sample statistical step floor with 1-cut-DOF drop.
					{
						Params loT, hiT;
						double cLo = 0.0, cHi = 0.0;
						if (fitHalfModel(ModelType::Translation, 0, cut, loT, cLo)
							&& fitHalfModel(ModelType::Translation, cut, Mp, hiT, cHi))
						{
							const double stepThr = isSim
								? absThr
								: std::max(0.5 * prec,
									absThr * std::sqrt(2.0 / static_cast<double>(cut) + 2.0 / static_cast<double>(Mp - cut)));
							if (MaxCornerDifference(loT, hiT, f.pic) * f.diag > stepThr
								&& (axisPlaneCost - (cLo + cHi)) / axisDenom > reqDrop2T)
							{
								if (!isSim)
									return BendRejectKind::Step;
								double pLo = 0.0, pHi = 0.0;
								for (size_t i = 0; i < cut; ++i) pLo += sortedPlaneCost[i];
								for (size_t i = cut; i < Mp; ++i) pHi += sortedPlaneCost[i];
								if (cLo < pLo && cHi < pHi)
									return BendRejectKind::Step;
							}
						}
					}

					// 3A-2 + 3.2-A2 (10-DOF 2-Similarity: 4+4+2 cut DOF): require real displacement jump > absThr
					// across the cut seam u = uc (not just far-corner tangent extrapolation!), both halves strictly
					// beat pHigh, and exact (10 - ParamCount) drop.
					if (!isSim && cut >= 3u && Mp - cut >= 3u && haveV && IsFiniteBits(uc))
					{
						Params loS, hiS;
						double cLo = 0.0, cHi = 0.0;
						if (fitHalfModel(ModelType::Similarity, 0, cut, loS, cLo)
							&& fitHalfModel(ModelType::Similarity, cut, Mp, hiS, cHi))
						{
							double seamJumpPx = 0.0;
							const double exPts[2] = { ux * uc + vx * vMin, ux * uc + vx * vMax };
							const double eyPts[2] = { uy * uc + vy * vMin, uy * uc + vy * vMax };
							for (int ep = 0; ep < 2; ++ep)
							{
								if (!IsFiniteBits(exPts[ep]) || !IsFiniteBits(eyPts[ep]))
									continue;
								double lx = 0.0, ly = 0.0, hx = 0.0, hy = 0.0;
								Disp(loS, true, exPts[ep], eyPts[ep], &lx, &ly);
								Disp(hiS, true, exPts[ep], eyPts[ep], &hx, &hy);
								if (IsFiniteBits(lx) && IsFiniteBits(ly) && IsFiniteBits(hx) && IsFiniteBits(hy))
									seamJumpPx = std::max(seamJumpPx, std::hypot(lx - hx, ly - hy));
							}
							if (MaxCornerDifference(loS, hiS, f.pic) * f.diag > absThr && seamJumpPx > absThr)
							{
								double pLo = 0.0, pHi = 0.0;
								for (size_t i = 0; i < cut; ++i) pLo += sortedPlaneCost[i];
								for (size_t i = cut; i < Mp; ++i) pHi += sortedPlaneCost[i];
								if (cLo < pLo && cHi < pHi
									&& (axisPlaneCost - (cLo + cHi)) / axisDenom > reqDrop2S)
									return BendRejectKind::Step;
							}
						}
					}

					// 3A-3 (3-DOF 1-Hinge piecewise-linear ramp): exact weighted 3x3 OLS on inlier residuals.
					// Recorded and returned after step checks across all axes/quartiles so pure steps classify as Step.
					if (!isSim && !anyHinge && span > 0.0 && IsFiniteBits(span))
					{
						if (uc > uMin && uc < uMax)
						{
							double G[3][3] = { { 0.0, 0.0, 0.0 }, { 0.0, 0.0, 0.0 }, { 0.0, 0.0, 0.0 } };
							double rhsX[3] = { 0.0, 0.0, 0.0 };
							double rhsY[3] = { 0.0, 0.0, 0.0 };
							for (size_t i = 0; i < Mp; ++i)
							{
								const double w = sortedS[i].w;
								const double un = (proj[i].proj - uc) / span;
								const double h = (un > 0.0) ? un : 0.0;
								const double b[3] = { 1.0, un, h };
								for (int r = 0; r < 3; ++r)
								{
									const double wb = w * b[r];
									rhsX[r] += wb * sortedRx[i];
									rhsY[r] += wb * sortedRy[i];
									for (int col = r; col < 3; ++col)
										G[r][col] += wb * b[col];
								}
							}
							G[1][0] = G[0][1];
							G[2][0] = G[0][2];
							G[2][1] = G[1][2];
							double coefX[3] = {}, coefY[3] = {};
							if (Solve3x3(G, rhsX, coefX) && Solve3x3(G, rhsY, coefY))
							{
								double ssrHinge = 0.0;
								for (size_t i = 0; i < Mp; ++i)
								{
									const double un = (proj[i].proj - uc) / span;
									const double h = (un > 0.0) ? un : 0.0;
									const double ex = sortedRx[i] - (coefX[0] + coefX[1] * un + coefX[2] * h);
									const double ey = sortedRy[i] - (coefY[0] + coefY[1] * un + coefY[2] * h);
									const double eh2 = ex * ex + ey * ey;
									ssrHinge += sortedS[i].w * ((eh2 < sortedT2[i]) ? eh2 : sortedT2[i]);
								}
								// Coordinate-invariant, reflection-symmetric, scale-invariant peak hinge deflection (source px):
								// exact end-of-span displacement divergence between the two hinged linear arms over the shorter side.
								const double kinkPx = std::hypot(coefX[2], coefY[2]) * std::min(uMax - uc, uc - uMin) / span;
								if ((axisPlaneCost - ssrHinge) / axisDenom > reqDropHinge
									&& kinkPx > absThr
									&& kinkPx > 0.5 * highLowRmsPx)
									anyHinge = true;
							}
						}
					}
				}
			}
			if (anyHinge)
				return BendRejectKind::Hinge;
			// 3.1-B + 3.2-A1 Noise-floored, expansion-aware Nested-Model Core-Preservation Invariant
			// (run after 3A-1/3A-2/3A-3 so smooth hinges still record Hinge):
			// Allows true perspective upgrades expanding onto large newly-explained wings (coreLoss << margin * wingGain),
			// while still rejecting shear bridges where coreLoss dominates (coreLoss > margin * wingGain).
			if (!isSim && haveLow && ParamCount(pHigh.type) > ParamCount(pLow.type)
				&& nLowCore >= MinimalCount(pHigh.type) + 1)
			{
				const double extraDof = static_cast<double>(ParamCount(pHigh.type) - ParamCount(pLow.type));
				const double margin = c.complexityPenaltyPerParam * extraDof;
				const double baseLow = std::max(costLowOnLow, tinyLow);
				const double coreLoss = costHighOnLow - costLowOnLow;
				const double wingGain = (costLowOnUnion - costPlane) + coreLoss;
				if (baseLow > 0.0
					&& costHighOnLow > (1.0 + margin) * baseLow
					&& coreLoss > margin * std::max(wingGain, 0.0))
					return BendRejectKind::Step;
			}
			return BendRejectKind::None;
		}

		BendRejectKind IsStepBendUpgrade(const Field& f, const Config& c, const std::vector<Sample>& samples,
			const Params& pHigh, const Params& pLow, int irls)
		{
			return IsStepBendUpgradeAt(f, f.absThr, f.prec, c, samples, pHigh, pLow, irls);
		}

		bool BuildField(const PairInput& in, const Config& c, Field& f, const std::vector<uint8_t>* waterMask = nullptr)
		{
			if (in.gridW <= 0 || in.gridH <= 0 || in.picture.Empty() || !std::isfinite(in.blockSize) || !(in.blockSize > 0.0) || !std::isfinite(in.pairSeconds) || !(in.pairSeconds > 0.0)
				|| in.fwdX == nullptr || in.fwdY == nullptr || in.fwdTrust == nullptr)
				return false;
			f.gridW = in.gridW;
			f.gridH = in.gridH;
			f.blockSize = in.blockSize;
			f.pic = in.picture;
			f.prec = PairPrecision(in);
			f.quantumPx = (in.quantumPx > 0.0 && std::isfinite(in.quantumPx)) ? in.quantumPx : 0.0;
			const double W = in.picture.Width(), H = in.picture.Height();
			f.diag = std::sqrt(W * W + H * H);
			f.halfDiag = 0.5 * f.diag;
			f.absThr = c.absThresholdSigmas * f.prec;
			f.rel = c.relThreshold;
			f.s.clear();
			f.blk.clear();
			f.trustSum = 0;
			f.cellsWithSample = 0;
			f.waterExcluded = nullptr;
			f.preWaterRingMass = 0;
			f.preWaterTrustedMass = 0;

			const int nb = in.gridW * in.gridH;
			const bool haveWaterMask = waterMask != nullptr && waterMask->size() == static_cast<size_t>(nb);
			if (haveWaterMask)
				f.waterExcluded = waterMask;
			const double bs = in.blockSize;
			// Blocks whose centre lies inside the picture form one rectangle of the grid (bars lie outside it).
			// The ranges are estimated and then fixed up with the exact per-centre predicate.
			auto inside = [&](int bx, int by)
			{
				const double cx = (bx + 0.5) * bs, cy = (by + 0.5) * bs;
				return !(cx < in.picture.left || cx >= in.picture.right || cy < in.picture.top || cy >= in.picture.bottom);
			};
			auto colOk = [&](int bx) { const double cx = (bx + 0.5) * bs; return !(cx < in.picture.left || cx >= in.picture.right); };
			auto rowOk = [&](int by) { const double cy = (by + 0.5) * bs; return !(cy < in.picture.top || cy >= in.picture.bottom); };
			(void)inside;
			int bx0 = std::min(std::max(static_cast<int>(std::floor(in.picture.left / bs)), 0), in.gridW);
			int bx1 = std::min(std::max(static_cast<int>(std::ceil(in.picture.right / bs)), 0), in.gridW);
			int by0 = std::min(std::max(static_cast<int>(std::floor(in.picture.top / bs)), 0), in.gridH);
			int by1 = std::min(std::max(static_cast<int>(std::ceil(in.picture.bottom / bs)), 0), in.gridH);
			while (bx0 < bx1 && !colOk(bx0)) ++bx0;
			while (bx1 > bx0 && !colOk(bx1 - 1)) --bx1;
			while (by0 < by1 && !rowOk(by0)) ++by0;
			while (by1 > by0 && !rowOk(by1 - 1)) --by1;
			f.excluded.assign(static_cast<size_t>(nb), 1);
			f.bx0 = bx0; f.bx1 = bx1; f.by0 = by0; f.by1 = by1;

			// Cells: sized from targetCells, aspect-scaled to the picture, never smaller than a block.
			const double target = std::max(1, c.targetCells);
			int cellsX = static_cast<int>(std::floor(std::sqrt(target * W / H) + 0.5));
			const int maxX = std::max(1, static_cast<int>(std::floor(W / in.blockSize)));
			cellsX = std::min(std::max(1, cellsX), maxX);
			int cellsY = std::max(1, static_cast<int>(target / cellsX));
			const int maxY = std::max(1, static_cast<int>(std::floor(H / in.blockSize)));
			cellsY = std::min(cellsY, maxY);
			f.cellsX = cellsX;
			f.cellsY = cellsY;
			const double cw = W / cellsX, ch = H / cellsY;

			const int cells = cellsX * cellsY;
			std::vector<int> best(static_cast<size_t>(cells), -1);
			std::vector<float> bestTrust(static_cast<size_t>(cells), 0.0f);
			std::vector<float> preRingTrust;
			std::vector<float> preTrusted;
			std::vector<int> cellWaterCount;
			std::vector<int> cellRigidCount;
			int ringX = 0, ringY = 0;
			if (haveWaterMask)
			{
				preRingTrust.assign(static_cast<size_t>(cells), 0.0f);
				preTrusted.assign(static_cast<size_t>(cells), 0.0f);
				cellWaterCount.assign(static_cast<size_t>(cells), 0);
				cellRigidCount.assign(static_cast<size_t>(cells), 0);
				ringX = std::max(1, static_cast<int>(std::lround(c.borderRingFraction * (bx1 - bx0))));
				ringY = std::max(1, static_cast<int>(std::lround(c.borderRingFraction * (by1 - by0))));
			}
			std::vector<int> colCell(static_cast<size_t>(std::max(0, bx1 - bx0)));
			for (int bx = bx0; bx < bx1; ++bx)
			{
				const double fx = (bx + 0.5) * bs - in.picture.left;
				colCell[static_cast<size_t>(bx - bx0)] = std::min(std::max(static_cast<int>(std::floor(fx / cw)), 0), cellsX - 1);
			}
			for (int by = by0; by < by1; ++by)
			{
				const double fy = (by + 0.5) * bs - in.picture.top;
				const int cy = std::min(std::max(static_cast<int>(std::floor(fy / ch)), 0), cellsY - 1);
				const int rowCell = cy * cellsX;
				const int rowBase = by * in.gridW;
				uint8_t* const exRow = f.excluded.data() + rowBase;
				const uint8_t* const guardRow = in.textGuard != nullptr ? in.textGuard + rowBase : nullptr;
				const uint8_t* const waterRow = haveWaterMask ? waterMask->data() + rowBase : nullptr;
				const float* const trustRow = in.fwdTrust + rowBase;
				const int* const cc = colCell.data();
				int* const bestP = best.data();
				float* const bestT = bestTrust.data();
				float* const preRingP = haveWaterMask ? preRingTrust.data() : nullptr;
				float* const preTrustedP = haveWaterMask ? preTrusted.data() : nullptr;
				const bool rowInRing = haveWaterMask && (by < by0 + ringY || by >= by1 - ringY);
				for (int bx = bx0; bx < bx1; ++bx)
				{
					if (guardRow != nullptr && guardRow[bx] == 1)
						continue;                              // excluded stays 1 (strictly bars + text-guard)
					exRow[bx] = 0;                             // NEVER mark water blocks in f.excluded (Overlay/BlockHint::Excluded)
					const float tr = trustRow[bx];
					if (!(tr > 0.0f))
						continue;                              // also rejects NaN
					const int ci = rowCell + cc[bx - bx0];
					if (preTrustedP != nullptr && FiniteF(tr))
					{
						const bool inRing = rowInRing || bx < bx0 + ringX || bx >= bx1 - ringX;
						const bool needTrusted = tr > preTrustedP[ci];
						const bool needRing = inRing && tr > preRingP[ci];
						if (needTrusted || needRing)
						{
							const int b = rowBase + bx;
							if (FiniteF(in.fwdX[b]) && FiniteF(in.fwdY[b]))
							{
								if (needTrusted)
									preTrustedP[ci] = tr;
								if (needRing)
									preRingP[ci] = tr;
							}
						}
					}
					if (waterRow != nullptr)
					{
						if (waterRow[bx] != 0)
						{
							++cellWaterCount[static_cast<size_t>(ci)];
							continue;                          // CE-WATER-C1: skip incoherent water block during sampling
						}
						const int bChk = rowBase + bx;
						if (FiniteF(tr) && FiniteF(in.fwdX[bChk]) && FiniteF(in.fwdY[bChk]))
							++cellRigidCount[static_cast<size_t>(ci)];
					}
					// Validity (finite trust and vector) is tested only for a block that would win its cell;
					// an invalid block never wins, so the chosen samples are the same as testing every block.
					if ((bestP[ci] < 0 || tr > bestT[ci]) && FiniteF(tr))
					{
						const int b = rowBase + bx;
						if (FiniteF(in.fwdX[b]) && FiniteF(in.fwdY[b]))
						{
							bestP[ci] = b;
							bestT[ci] = tr;
						}
					}
				}
			}
			if (haveWaterMask)
			{
				for (int ci = 0; ci < cells; ++ci)
				{
					f.preWaterRingMass += preRingTrust[static_cast<size_t>(ci)];
					f.preWaterTrustedMass += preTrusted[static_cast<size_t>(ci)];
				}
			}
			for (int ci = 0; ci < cells; ++ci)
			{
				const int b = best[static_cast<size_t>(ci)];
				if (b < 0)
					continue;
				if (haveWaterMask && cellWaterCount[static_cast<size_t>(ci)] > 3 * cellRigidCount[static_cast<size_t>(ci)])
					continue;
				const int bx = b % in.gridW, by = b / in.gridW;
				Sample s;
				BlockCentre(bx, by, in.blockSize, in.picture, &s.x, &s.y);
				s.dx = in.fwdX[b];
				s.dy = in.fwdY[b];
				s.w = in.fwdTrust[b];
				f.s.push_back(s);
				f.blk.push_back(b);
				f.trustSum += s.w;
				++f.cellsWithSample;
			}
			return true;
		}

		void SortedByTrust(const Field& f, std::vector<int>& order)
		{
			order.resize(f.s.size());
			for (size_t i = 0; i < order.size(); ++i)
				order[i] = static_cast<int>(i);
			std::sort(order.begin(), order.end(), [&f](int a, int b)
			{
				if (f.s[static_cast<size_t>(a)].w != f.s[static_cast<size_t>(b)].w)
					return f.s[static_cast<size_t>(a)].w > f.s[static_cast<size_t>(b)].w;
				return a < b;
			});
		}

		// Draw k distinct indices from order[0..pool).
		void Draw(SplitMix64& rng, const std::vector<int>& order, int pool, int k, int* out)
		{
			for (int i = 0; i < k; ++i)
			{
				for (;;)
				{
					const int v = order[rng.Below(static_cast<uint32_t>(pool))];
					bool dup = false;
					for (int j = 0; j < i; ++j)
						if (out[j] == v)
							dup = true;
					if (!dup)
					{
						out[i] = v;
						break;
					}
				}
			}
		}

		struct Hyp
		{
			Params p;
			Score s1;
		};

		double InliersSpreadConditioning(const Field& f, const std::vector<uint8_t>& inl)
		{
			double sw = 0, mx = 0, my = 0;
			for (size_t i = 0; i < f.s.size(); ++i)
				if (inl[i])
				{
					sw += f.s[i].w;
					mx += f.s[i].w * f.s[i].x;
					my += f.s[i].w * f.s[i].y;
				}
			if (!(sw > 0))
				return 0.0;
			mx /= sw;
			my /= sw;
			double vx = 0, vy = 0;
			for (size_t i = 0; i < f.s.size(); ++i)
				if (inl[i])
				{
					vx += f.s[i].w * (f.s[i].x - mx) * (f.s[i].x - mx);
					vy += f.s[i].w * (f.s[i].y - my) * (f.s[i].y - my);
				}
			const double sx = std::sqrt(vx / sw) / (0.3 * f.pic.Width());
			const double sy = std::sqrt(vy / sw) / (0.3 * f.pic.Height());
			return RampMath::Clamp01<double>(std::min(sx, sy));
		}

		// Temporal noise floor per similarity-rate component (per second): one vector precision as a
		// translation, and as scale / angle at a quarter of the picture diagonal.
		void TemporalFloor(double prec, const Rect& pic, double pairSeconds, double* out)
		{
			const double W = pic.Width(), H = pic.Height();
			const double r = 0.25 * std::sqrt(W * W + H * H);
			const double t = (std::isfinite(pairSeconds) && pairSeconds > 0.0) ? pairSeconds : 1.0;
			out[0] = out[1] = (r > 0 ? prec / r : 0.0) / t;
			out[2] = out[3] = prec / t;
		}

		// C4: RMS vector difference (source px) between a chosen Affine/Homography model and its best 4-DOF Similarity
		// approximation over the four picture corners + picture centre (0 for Translation / Similarity).
		double ComputeShearEnergy(const Params& model, const Rect& pic)
		{
			if ((model.type != ModelType::Rotation3D && model.type != ModelType::Affine && model.type != ModelType::Homography) || pic.Empty())
				return 0.0;
			SimilarityRates rates;
			if (!ToSimilarity(model, pic, 1.0, rates))
				return 0.0;
			const Params sim = FromSimilarity(rates, 1.0);
			const double hw = 0.5 * pic.Width(), hh = 0.5 * pic.Height();
			const double px[5] = { -hw, hw, hw, -hw, 0.0 };
			const double py[5] = { -hh, -hh, hh, hh, 0.0 };
			const bool mAff = AffineRow(model);
			double sumSq = 0.0;
			for (int k = 0; k < 5; ++k)
			{
				double mx = 0.0, my = 0.0, sx = 0.0, sy = 0.0;
				Disp(model, mAff, px[k], py[k], &mx, &my);
				Disp(sim, true, px[k], py[k], &sx, &sy);
				const double dx = mx - sx, dy = my - sy;
				sumSq += dx * dx + dy * dy;
			}
			return std::sqrt(sumSq / 5.0);
		}

		// C4: Top-vs-Bottom (y < 0 vs y >= 0) and Left-vs-Right (x < 0 vs x >= 0) trust-weighted mean signed residual
		// dipole norms (source px). Each sample's residual vector is capped at the existing 3 * threshold support radius
		// (sqrt(9 * Threshold2), matching MagW2 and ChooseModel) so a tiny extreme outlier cannot mimic a half-frame drift.
		void ComputeDipoles(const Field& f, const Params& model, double* tbOut, double* lrOut)
		{
			double rxT = 0.0, ryT = 0.0, wT = 0.0;
			double rxB = 0.0, ryB = 0.0, wB = 0.0;
			double rxL = 0.0, ryL = 0.0, wL = 0.0;
			double rxR = 0.0, ryR = 0.0, wR = 0.0;
			const bool aff = AffineRow(model);
			for (size_t i = 0; i < f.s.size(); ++i)
			{
				const Sample& s = f.s[i];
				double dx = 0.0, dy = 0.0;
				Disp(model, aff, s.x, s.y, &dx, &dy);
				double ex = s.dx - dx, ey = s.dy - dy;
				const double r2 = ex * ex + ey * ey;
				const double pm2 = dx * dx + dy * dy;
				const double cap2 = 9.0 * Threshold2(f, pm2);
				if (r2 > cap2 && r2 > 0.0)
				{
					const double scale = std::sqrt(cap2 / r2);
					ex *= scale;
					ey *= scale;
				}
				const double w = s.w;
				if (s.y < 0.0) { rxT += w * ex; ryT += w * ey; wT += w; }
				else { rxB += w * ex; ryB += w * ey; wB += w; }
				if (s.x < 0.0) { rxL += w * ex; ryL += w * ey; wL += w; }
				else { rxR += w * ex; ryR += w * ey; wR += w; }
			}
			*tbOut = (wT > 0.0 && wB > 0.0) ? std::hypot(rxT / wT - rxB / wB, ryT / wT - ryB / wB) : 0.0;
			*lrOut = (wL > 0.0 && wR > 0.0) ? std::hypot(rxL / wL - rxR / wR, ryL / wL - ryR / wR) : 0.0;
		}

		// CE-WATER spatial-spread / leverage check: 2x2 covariance eigenvalues of surviving rigid block centres
		// normalized by picture half-extents (aspect-ratio invariant: full 2D uniform support has lambdaMin = lambdaMax = 1/3,
		// ratio = 1.0; a thin strip of relative thickness h has ratio = h^2, perpendicular lever arm 1/h = sqrt(lambdaMax / lambdaMin)).
		struct SpatialSpread
		{
			double lambdaMin = 0.0;
			double lambdaMax = 0.0;
			double ratio = 0.0;   // lambdaMin / lambdaMax in [0, 1]
		};

		SpatialSpread ComputeSpatialSpread(const std::vector<Sample>& samples, const Rect& pic,
			const std::vector<uint8_t>* mask = nullptr)
		{
			SpatialSpread sp;
			const double hw = 0.5 * pic.Width();
			const double hh = 0.5 * pic.Height();
			if (!(hw > 0.0) || !(hh > 0.0))
				return sp;
			double sw = 0.0, mx = 0.0, my = 0.0;
			for (size_t i = 0; i < samples.size(); ++i)
			{
				if (mask && !(*mask)[i])
					continue;
				const double w = samples[i].w;
				if (!(w > 0.0))
					continue;
				sw += w;
				mx += w * (samples[i].x / hw);
				my += w * (samples[i].y / hh);
			}
			if (!(sw > 0.0))
				return sp;
			mx /= sw;
			my /= sw;
			double cxx = 0.0, cxy = 0.0, cyy = 0.0;
			for (size_t i = 0; i < samples.size(); ++i)
			{
				if (mask && !(*mask)[i])
					continue;
				const double w = samples[i].w;
				if (!(w > 0.0))
					continue;
				const double dx = samples[i].x / hw - mx;
				const double dy = samples[i].y / hh - my;
				cxx += w * dx * dx;
				cxy += w * dx * dy;
				cyy += w * dy * dy;
			}
			cxx /= sw;
			cxy /= sw;
			cyy /= sw;
			const double tr = cxx + cyy;
			const double diff = cxx - cyy;
			const double disc = std::sqrt(std::max(0.0, diff * diff + 4.0 * cxy * cxy));
			sp.lambdaMax = std::max(0.0, 0.5 * (tr + disc));
			sp.lambdaMin = std::max(0.0, 0.5 * (tr - disc));
			sp.ratio = sp.lambdaMax > 1e-12 ? (sp.lambdaMin / sp.lambdaMax) : 0.0;
			return sp;
		}

		struct ChosenModel
		{
			Params model;
			bool ok = false;
		};

		// Local optimisation + model choice from a start model (the RANSAC winner, or a competing layer's model): refine,
		// build the support set, then the complexity-penalised ladder. Every layer goes through this one function.
		ChosenModel ChooseModel(const Field& f, const Config& c, const Params& start, bool earlyExit, ModelType maxModel, int irls,
			std::vector<Sample>* refineScratch = nullptr, std::vector<Sample>* wbufScratch = nullptr, std::vector<uint8_t>* supportScratch = nullptr,
			uint64_t* bendStepRejectedOut = nullptr, uint64_t* bendHingeRejectedOut = nullptr, const Params* bestTransSeed = nullptr)
		{
			Params w = start;
			if (!earlyExit)
				Refine(f, f.s, w, irls, refineScratch);          // initial basin-capture refine preserved (e.g. heavy-grain planar Homography)
			std::vector<Sample> localWbuf;
			std::vector<Sample>& wbuf = wbufScratch ? *wbufScratch : localWbuf;
			BuildWeightedInBand(f, f.s, w, wbuf);
			if (static_cast<int>(wbuf.size()) < 1)
				wbuf = f.s;

			// Support set of the winner (exact 1 * Threshold2 inlier band) and its quadrant mass.
			std::vector<uint8_t> localSupport;
			std::vector<uint8_t>& support = supportScratch ? *supportScratch : localSupport;
			support.assign(f.s.size(), 0);
			double tiny = 0;
			double supW = 0.0, supDx = 0.0, supDy = 0.0;
			const bool wAff = AffineRow(w);
			for (size_t i = 0; i < f.s.size(); ++i)
			{
				double r2, pm2;
				ResidualSq(w, wAff, f.s[i], &r2, &pm2);
				if (r2 <= Threshold2(f, pm2))
				{
					support[i] = 1;
					tiny += f.s[i].w * (0.5 * f.prec) * (0.5 * f.prec);
					supW += f.s[i].w;
					supDx += f.s[i].w * f.s[i].dx;
					supDy += f.s[i].w * f.s[i].dy;
				}
			}
			Params supportMeanTrans;
			bool haveSupportMeanTrans = false;
			if (supW > 1e-300 && IsFiniteBits(supDx / supW) && IsFiniteBits(supDy / supW))
			{
				supportMeanTrans = IdentityParams(ModelType::Translation);
				supportMeanTrans.h[2] = supDx / supW;
				supportMeanTrans.h[5] = supDy / supW;
				haveSupportMeanTrans = !IsDegenerate(supportMeanTrans, f.pic);
			}
			const int quadrants = CountQuadrants(wbuf, c.quadrantMinShare);

			auto supportCost = [&](const Params& p)
			{
				double cost = 0;
				const bool aff = AffineRow(p);
				for (size_t i = 0; i < f.s.size(); ++i)
					if (support[i])
					{
						double r2, pm2;
						ResidualSq(p, aff, f.s[i], &r2, &pm2);
						const double t2 = Threshold2(f, pm2);
						cost += f.s[i].w * ((r2 < t2) ? r2 : t2);
					}
				return cost;
			};

			// CE-WATER rigid-block spatial-spread / leverage cap (zero magic numbers, derived from Config::absThresholdSigmas):
			// When surviving rigid blocks collapse into a thin strip (perpendicular lever arm sqrt(lambdaMax/lambdaMin) > absThresholdSigmas,
			// i.e. lambdaMin / lambdaMax < 1 / absThresholdSigmas^2 = 1/9), cap the model ladder at 4-DOF Similarity so weak perpendicular
			// leverage cannot swing corners under 6-DOF Affine or 8-DOF Homography; when even the major axis spans < 1/absThresholdSigmas
			// of the picture (lambdaMax < (1/3) / absThresholdSigmas^2 = 1/27), cap at 2-DOF Translation.
			ModelType ladderMax = maxModel;
			bool blockProjectiveNarrowBand = false;
			{
				const double sig = (std::max)(1.0, c.absThresholdSigmas);
				const double minRatio = 1.0 / (sig * sig);
				const double minMajorVar = minRatio / 3.0;
				const SpatialSpread sp = ComputeSpatialSpread(wbuf, f.pic);
				if (sp.lambdaMax < minMajorVar || sp.ratio < minMajorVar)
				{
					ladderMax = (std::min)(ladderMax, ModelType::Translation);
					blockProjectiveNarrowBand = true;
				}
				else if (c.waterBlockExclude && sp.ratio < minRatio)
				{
					ladderMax = (std::min)(ladderMax, ModelType::Similarity);
					blockProjectiveNarrowBand = true;
				}
			}
			const bool runEarly = earlyExit && w.type <= ladderMax
				&& !(blockProjectiveNarrowBand && w.type == ModelType::Rotation3D);

			static const ModelType kAll[5] = { ModelType::Translation, ModelType::Rotation3D, ModelType::Similarity, ModelType::Affine, ModelType::Homography };
			Params chosen;
			bool haveChosen = false;
			double chosenCost = 0;
			Params chosenRigid;
			bool haveRigid = false;
			uint64_t localBendStepRej = 0;
			uint64_t localBendHingeRej = 0;
			// Early exit: keep H0's (refined) type and try ONE step up from the same weighted set under the same
			// complexity-penalty test; otherwise run the whole ladder from translation.
			int tiFirst = 0, tiLast = 4;
			if (runEarly)
			{
				tiFirst = static_cast<int>(w.type) - static_cast<int>(ModelType::Translation);
				tiLast = std::min(4, tiFirst + 1);
				chosen = w;
				chosenCost = supportCost(w);
				haveChosen = true;
				if (w.type == ModelType::Translation || w.type == ModelType::Similarity)
				{
					chosenRigid = w;
					haveRigid = true;
				}
			}
			for (int ti = tiFirst + (runEarly ? 1 : 0); ti <= tiLast; ++ti)
			{
				const ModelType ty = kAll[ti];
				if (ty > ladderMax)
					break;
				if (ty == ModelType::Rotation3D && (blockProjectiveNarrowBand || (quadrants < 2 && haveChosen)))
					continue;
				if (ty == ModelType::Affine && quadrants < 2 && haveChosen)
					continue;
				if (ty == ModelType::Homography && quadrants < 3 && haveChosen)
					continue;
				Params p;
				bool haveP = false;
				if (static_cast<int>(wbuf.size()) >= MinimalCount(ty) &&
					FitFieldWeighted(f, f.prec, ty, wbuf.data(), static_cast<int>(wbuf.size()), p))
				{
					p.type = ty;
					if (!IsDegenerate(p, f.pic))
					{
						const Params pPre = p;
						const double cPre = supportCost(pPre);
						haveP = true;
						RefineInBand(f, f.s, p, irls, refineScratch);
						if (IsDegenerate(p, f.pic) || (ty >= ModelType::Affine && supportCost(p) > cPre))
							p = pPre;
					}
				}
				// When `w` was a higher-DOF bent compromise spanning two disjoint motion layers, FitWeighted(Translation, wbuf)
				// lands in empty midpoint no-man's-land with < 1/2 of a single-layer RANSAC Translation's support. Rescue with
				// `bestTransSeed` ONLY in that midpoint-collapse regime so valid in-band translations are never overwritten.
				if (ty == ModelType::Translation && bestTransSeed != nullptr && !IsDegenerate(*bestTransSeed, f.pic))
				{
					Params pSeed = *bestTransSeed;
					pSeed.type = ModelType::Translation;
					RefineInBand(f, f.s, pSeed, irls, refineScratch);
					if (!IsDegenerate(pSeed, f.pic))
					{
						if (!haveP || ScoreOn(f, p, nullptr, 0).inliers * 2 < ScoreOn(f, pSeed, nullptr, 0).inliers)
						{
							p = pSeed;
							haveP = true;
						}
					}
				}
				// Zero-constant MSAC collapse guard: narrow-sigma IRLS (sigma = absThr / 3) can walk uphill in 1-band
				// truncated MSAC cost on bimodal single-motion parallax (H < absThr / sqrt(p)), shedding inliers from
				// one half while making truncated MSAC cost strictly worse. When the trust-weighted 1-band mean
				// translation retains strictly more inliers AND strictly lower MSAC cost, keep it; genuine steps
				// (H > absThr / sqrt(p)) have lower MSAC cost on the dominant mode and stay locked to `p`.
				if (ty == ModelType::Translation && haveSupportMeanTrans)
				{
					if (!haveP || (ScoreOn(f, p, nullptr, 0).inliers < ScoreOn(f, supportMeanTrans, nullptr, 0).inliers
						&& supportCost(p) > supportCost(supportMeanTrans)))
					{
						p = supportMeanTrans;
						haveP = true;
					}
				}
				if (!haveP)
					continue;
				const double cost = supportCost(p);
				if (!haveChosen)
				{
					chosen = p;
					chosenCost = cost;
					haveChosen = true;
					if (ty == ModelType::Translation || ty == ModelType::Similarity)
					{
						chosenRigid = p;
						haveRigid = true;
					}
					continue;
				}
				const double extra = ParamCount(ty) - ParamCount(chosen.type);
				const double drop = (chosenCost - cost) / std::max(chosenCost, tiny);
				if (drop > c.complexityPenaltyPerParam * extra)
				{
					// Mechanism 3A + 3.2-B3: verify Rotation3D/Similarity/Affine/Homography upgrades anchored to the rigid baseline.
					if (ty >= ModelType::Rotation3D)
					{
						const BendRejectKind rej = IsStepBendUpgrade(f, c, f.s, p, haveRigid ? chosenRigid : chosen, irls);
						if (rej != BendRejectKind::None)
						{
							if (rej == BendRejectKind::Hinge) ++localBendHingeRej;
							else ++localBendStepRej;
							continue;
						}
					}
					// If a higher-DOF model (e.g. true planar Homography) genuinely passes the bend check, any earlier
					// intermediate Affine rejection was merely under-parameterisation, not a blocked bend.
					if (ty >= ModelType::Affine)
					{
						localBendStepRej = 0;
						localBendHingeRej = 0;
					}
					chosen = p;
					chosenCost = cost;
					if (ty == ModelType::Translation || ty == ModelType::Similarity)
					{
						chosenRigid = p;
						haveRigid = true;
					}
				}
			}
			if (bendStepRejectedOut != nullptr)
				*bendStepRejectedOut += localBendStepRej;
			if (bendHingeRejectedOut != nullptr)
				*bendHingeRejectedOut += localBendHingeRej;
			// Early exit, step down: the loop above only tries one step UP from H0's type, so a model that was a
			// homography would never relax when the motion becomes a pure pan. When the type is still H0's and
			// above Translation, fit ONE type down from the same weighted set; the lower type wins when the
			// higher one does not earn its extra parameters under the same complexity-penalty test.
			if (c.stepDownOnEarlyExit && runEarly && haveChosen && chosen.type == w.type && chosen.type > ModelType::Translation)
			{
				ModelType lowerTy = kAll[static_cast<int>(chosen.type) - static_cast<int>(ModelType::Translation) - 1];
				if (lowerTy == ModelType::Rotation3D && (blockProjectiveNarrowBand || quadrants < 2))
					lowerTy = ModelType::Translation;
				Params lp;
				if (static_cast<int>(wbuf.size()) >= MinimalCount(lowerTy) &&
					FitFieldWeighted(f, f.prec, lowerTy, wbuf.data(), static_cast<int>(wbuf.size()), lp))
				{
					lp.type = lowerTy;
					if (!IsDegenerate(lp, f.pic))
					{
						RefineInBand(f, f.s, lp, irls, refineScratch);
						if (!IsDegenerate(lp, f.pic))
						{
							const double costLower = supportCost(lp);
							const double extra = ParamCount(chosen.type) - ParamCount(lowerTy);
							if ((costLower - chosenCost) / std::max(chosenCost, tiny) <= c.complexityPenaltyPerParam * extra)
							{
								chosen = lp;
								chosenCost = costLower;
							}
						}
					}
				}
			}
			// Mechanism 2C + 3A: guard inherited early-exit Similarity/Affine/Homography models against step/hinge bends (union inliers).
			if (runEarly && haveChosen && chosen.type >= ModelType::Rotation3D)
			{
				Params rigid;
				bool haveRigid = false;
				double rigidCost = 0.0;
				static const ModelType kRigid[2] = { ModelType::Translation, ModelType::Similarity };
				const int maxRigidIdx = (chosen.type == ModelType::Similarity || chosen.type == ModelType::Rotation3D) ? 0 : 1;
				for (int ri = 0; ri <= maxRigidIdx; ++ri)
				{
					const ModelType ty = kRigid[ri];
					if (ty > ladderMax)
						break;
					Params rp;
					bool haveRp = false;
					if (static_cast<int>(wbuf.size()) >= MinimalCount(ty)
						&& FitFieldWeighted(f, f.prec, ty, wbuf.data(), static_cast<int>(wbuf.size()), rp))
					{
						rp.type = ty;
						if (!IsDegenerate(rp, f.pic))
						{
							RefineInBand(f, f.s, rp, irls, refineScratch);
							if (!IsDegenerate(rp, f.pic))
								haveRp = true;
						}
					}
					if (ty == ModelType::Translation && bestTransSeed != nullptr && !IsDegenerate(*bestTransSeed, f.pic))
					{
						Params pSeed = *bestTransSeed;
						pSeed.type = ModelType::Translation;
						RefineInBand(f, f.s, pSeed, irls, refineScratch);
						if (!IsDegenerate(pSeed, f.pic))
						{
							if (!haveRp || ScoreOn(f, rp, nullptr, 0).inliers * 2 < ScoreOn(f, pSeed, nullptr, 0).inliers)
							{
								rp = pSeed;
								haveRp = true;
							}
						}
					}
					if (ty == ModelType::Translation && haveSupportMeanTrans)
					{
						if (!haveRp || (ScoreOn(f, rp, nullptr, 0).inliers < ScoreOn(f, supportMeanTrans, nullptr, 0).inliers
							&& supportCost(rp) > supportCost(supportMeanTrans)))
						{
							rp = supportMeanTrans;
							haveRp = true;
						}
					}
					if (!haveRp)
						continue;
					if (ty == ModelType::Similarity
						&& IsStepBendUpgrade(f, c, f.s, rp, haveRigid ? rigid : Params{}, irls) != BendRejectKind::None)
						continue;
					const double rc = supportCost(rp);
					if (!haveRigid)
					{
						rigid = rp;
						rigidCost = rc;
						haveRigid = true;
					}
					else
					{
						const double extra = ParamCount(ty) - ParamCount(rigid.type);
						if ((rigidCost - rc) / std::max(rigidCost, tiny) > c.complexityPenaltyPerParam * extra)
						{
							rigid = rp;
							rigidCost = rc;
						}
					}
				}
				const Params pLowRef = haveRigid ? rigid : Params{};
				const BendRejectKind rej = IsStepBendUpgrade(f, c, f.s, chosen, pLowRef, irls);
				if (rej != BendRejectKind::None)
				{
					if (rej == BendRejectKind::Hinge)
					{
						if (bendHingeRejectedOut != nullptr)
							++(*bendHingeRejectedOut);
					}
					else if (bendStepRejectedOut != nullptr)
					{
						++(*bendStepRejectedOut);
					}
					if (haveRigid)
					{
						chosen = rigid;
						chosenCost = rigidCost;
					}
					else
					{
						chosen = Params{};
						haveChosen = false;
					}
				}
			}
			// The legacy C4 shear/dipole step-back is REMOVED (camera audit H1 / R-L1, 2026-11-28): measured on the
			// coded-picture yardstick it cost tos usable -0.023 and lowered no miss count.
			ChosenModel r;
			r.ok = haveChosen;
			r.model = chosen;
			return r;
		}

		// One layer's model, inlier set and the signals that depend only on them.
		// Camfix R2: 1.4826 x the median absolute deviation of the residual components (x and y pooled, source px) of the samples around
		// the winner: within 3 x its current threshold (9 x Threshold2, as the floor-cost gate), so a floor that is too tight cannot truncate
		// the scale it measures, while a second motion far from the winner stays out. 0 when fewer than 8 samples. Deterministic.
		inline double RobustResidualScale(const Field& f, const Params& model, std::vector<double>* rScratch = nullptr)
		{
			std::vector<double> localR;
			std::vector<double>& r = rScratch ? *rScratch : localR;
			r.clear();
			r.reserve(f.s.size() * 2);
			const bool aff = AffineRow(model);
			for (size_t i = 0; i < f.s.size(); ++i)
			{
				double r2, pm2;
				ResidualSq(model, aff, f.s[i], &r2, &pm2);
				if (!(r2 <= 9.0 * Threshold2(f, pm2)))
					continue;
				double dx, dy;
				Disp(model, aff, f.s[i].x, f.s[i].y, &dx, &dy);
				r.push_back(f.s[i].dx - dx);
				r.push_back(f.s[i].dy - dy);
			}
			if (r.size() < 16)
				return 0.0;
			const double med = RobustStats::MedianInPlace(r, RobustStats::MedianRule::Upper);
			for (size_t i = 0; i < r.size(); ++i)
				r[i] = std::fabs(r[i] - med);
			return RobustStats::MadSigma(RobustStats::MedianInPlace(r, RobustStats::MedianRule::Upper));
		}

		struct Cand
		{
			Params model;
			std::vector<uint8_t> inl;
			double inlierMass = 0, rawShare = 0;
			int inlierCount = 0;
			Signals sg;
		};

		void BuildCand(const Field& f, const Config& c, const PairInput& in, int cellsTotal, const Params& model, Cand& cd)
		{
			cd.inl.assign(f.s.size(), 0);
			double inlierMass = 0, resSq = 0;
			int inlierCount = 0;
			const bool mAff = AffineRow(model);
			for (size_t i = 0; i < f.s.size(); ++i)
			{
				double r2, pm2;
				ResidualSq(model, mAff, f.s[i], &r2, &pm2);
				if (r2 <= Threshold2(f, pm2))
				{
					cd.inl[i] = 1;
					++inlierCount;
					inlierMass += f.s[i].w;
					resSq += f.s[i].w * r2;
				}
			}
			Signals sg;
			// Signal: the trusted share of vectors the camera explains, 0 at inlierShareLo, full at inlierShareHi.
			// A camera behind many movers (a crowd under a pan) explains about half the vectors and is still the
			// dominant motion when no other motion competes; a competing motion is the ambiguity signal's job.
			const double rawShare = f.trustSum > 0 ? RampMath::Clamp01<double>(inlierMass / f.trustSum) : 0.0;
			sg.rawShare = rawShare;
			sg.shearEnergy = ComputeShearEnergy(model, f.pic);
			ComputeDipoles(f, model, &sg.dipoleTB, &sg.dipoleLR);
			{
				const double lo = c.inlierShareLo, span = std::max(1e-6, c.inlierShareHi - c.inlierShareLo);
				sg.inlierShare = f.trustSum > 0 ? RampMath::Clamp01<double>((inlierMass / f.trustSum - lo) / span) : 0.0;
			}
			const double rms = inlierMass > 0 ? std::sqrt(resSq / inlierMass) : 0.0;
			{
				const double q = rms / (2.0 * f.prec);
				sg.precision = 1.0 / (1.0 + q * q);
			}
			sg.coverage = std::min(1.0, 1.5 * static_cast<double>(f.cellsWithSample) / cellsTotal);
			sg.conditioning = InliersSpreadConditioning(f, cd.inl);

			// Engine agreement.
			if (in.haveEngineGlobal && std::isfinite(in.engineGx) && std::isfinite(in.engineGy))
			{
				double dx = 0, dy = 0;
				Displacement(model, 0.0, 0.0, &dx, &dy);
				const double d = std::hypot(dx - in.engineGx, dy - in.engineGy);
				const double mag = std::max(std::hypot(in.engineGx, in.engineGy), std::hypot(dx, dy));
				const double t = std::max(f.absThr, f.rel * mag);
				const double q = d / (2.0 * t);
				sg.engineAgreement = std::exp(-q * q);
				sg.haveEngine = true;
			}
			cd.model = model;
			cd.inlierMass = inlierMass;
			cd.inlierCount = inlierCount;
			cd.rawShare = rawShare;
			cd.sg = sg;
		}

		// Two-layer state changes of one pair, applied by Fitter::Fit only when the pair's record is kept.
		struct TlNext
		{
			bool have = false;
			bool swapped = false;                    // the camera layer changed: the reference follows it at once
			int holdCount = 0;
			int swapAge = -1;
			double camShare = 0;
			bool haveObj = false;
			Params obj;
			uint8_t objId = 0;
			uint8_t nextId = 1;
		};

		// Shared object-layer publisher (K10a two-layer and round-5 layerChoiceBySize).
		void SetObjectLayer(const TwoLayerState& st, const PairInput& in, const Field& f, const Params& p, int count, double cx, double cy,
			ObjectModel& objLayer, TlNext& tl)
		{
			objLayer.type = p.type;
			for (int k = 0; k < 9; ++k)
				objLayer.h[k] = p.h[k];
			objLayer.blocks = static_cast<uint32_t>(count);
			objLayer.cx = cx;
			objLayer.cy = cy;
			bool cont = false;
			if (st.haveObj && st.objSeconds > 0)
			{
				const Params pr = TimeScale(st.obj, in.pairSeconds / st.objSeconds, in.picture);
				const double hw = 0.5 * in.picture.Width(), hh = 0.5 * in.picture.Height();
				const double cxs[4] = { -hw, hw, hw, -hw }, cys[4] = { -hh, -hh, hh, hh };
				double pmax = 0;
				for (int k = 0; k < 4; ++k)
				{
					double dx, dy;
					Displacement(pr, cxs[k], cys[k], &dx, &dy);
					pmax = std::max(pmax, std::hypot(dx, dy));
				}
				const double d = MaxCornerDifference(p, pr, f.pic) * f.diag;
				cont = d <= 5.0 * f.prec + 0.25 * pmax;
			}
			if (cont)
				objLayer.id = st.objId;
			else
			{
				objLayer.id = st.nextId;
				tl.nextId = st.nextId >= 255 ? 1 : static_cast<uint8_t>(st.nextId + 1);
			}
			tl.haveObj = true;
			tl.obj = p;
			tl.objId = objLayer.id;
		}

		// Spatial coherence z-score of separated layer L on the stratified sample cell grid.
		// Writes every assigned sample to cell[] first, then counts N and nL from the final grid (so cell overwrites
		// never corrupt nL), and counts each undirected 4-neighbour edge incident to L ONCE against the exact
		// conditional null probability p = (nL - 1) / (2 * N - nL - 1) (no double-counting of (L, L) edges).
		double LayerCoherenceZ(const Field& f, const std::vector<int8_t>& lab, int L, std::vector<int8_t>& cell)
		{
			const int cxN = std::max(1, f.cellsX), cyN = std::max(1, f.cellsY);
			cell.assign(static_cast<size_t>(cxN) * cyN, -1);
			const double W = f.pic.Width(), H = f.pic.Height();
			const double cw = W / cxN, ch = H / cyN;
			for (size_t i = 0; i < f.s.size() && i < lab.size(); ++i)
			{
				if (lab[i] < 0)
					continue;
				const int x = std::min(std::max(static_cast<int>(std::floor((f.s[i].x + 0.5 * W) / cw)), 0), cxN - 1);
				const int y = std::min(std::max(static_cast<int>(std::floor((f.s[i].y + 0.5 * H) / ch)), 0), cyN - 1);
				cell[static_cast<size_t>(y) * cxN + x] = lab[i];
			}
			return LayerCoherenceZFromGrid(cell.data(), cxN, cyN, L);
		}
	}

	double LayerCoherenceZFromGrid(const int8_t* cell, int cxN, int cyN, int L)
	{
		if (cell == nullptr || cxN <= 0 || cyN <= 0)
			return 0.0;
		const size_t total = static_cast<size_t>(cxN) * static_cast<size_t>(cyN);
		int N = 0, nL = 0;
		for (size_t idx = 0; idx < total; ++idx)
		{
			if (cell[idx] >= 0)
			{
				++N;
				if (cell[idx] == L)
					++nL;
			}
		}
		if (N < 2 || nL < 2 || nL >= N)
			return 0.0;
		// Exact conditional probability P(a == L && b == L | a == L || b == L) under random assignment without replacement:
		// P(L, L) = nL*(nL - 1) / (N*(N - 1)), P(L, ~L) + P(~L, L) = 2*nL*(N - nL) / (N*(N - 1)),
		// so P(L, L | incident to L) = (nL - 1) / ((nL - 1) + 2*(N - nL)) = (nL - 1) / (2*N - nL - 1).
		const double p = static_cast<double>(nL - 1) / static_cast<double>(2 * N - nL - 1);
		double m = 0.0, k = 0.0;
		auto edgeOf = [&](int8_t a, int8_t b)
		{
			if (a < 0 || b < 0)
				return;
			if (a == L || b == L)
			{
				m += 1.0;
				if (a == L && b == L)
					k += 1.0;
			}
		};
		for (int y = 0; y < cyN; ++y)
			for (int x = 0; x < cxN; ++x)
			{
				const int8_t a = cell[static_cast<size_t>(y) * cxN + x];
				if (x + 1 < cxN)
					edgeOf(a, cell[static_cast<size_t>(y) * cxN + x + 1]);
				if (y + 1 < cyN)
					edgeOf(a, cell[static_cast<size_t>(y + 1) * cxN + x]);
			}
		const double var = m * p * (1.0 - p);
		return var > 0.0 ? (k - m * p) / std::sqrt(var) : 0.0;
	}

	struct Fitter::Impl
	{
		static void FillIdentity(CameraMotion& rec, const PairInput& in)
		{
			rec.seq = in.seq;
			rec.pairFrom = in.pairFrom;
			rec.pairTo = in.pairTo;
			rec.pairSeconds = in.pairSeconds;
			rec.resyncGeneration = in.resyncGeneration;
			rec.rebaseGeneration = in.rebaseGeneration;
			rec.picture = in.picture;
			rec.fadeGain = in.fadeGain;
			rec.fadeOffset = in.fadeOffset;
			rec.inFade = in.fade;
		}

		static bool DeadlinePassed(const Config& c, const PairInput& in)
		{
			return c.clock != nullptr && in.deadlineMicros > 0 && c.clock() > in.deadlineMicros;
		}

		// Backward check, temporal consistency, confidence and verdict of one layer's candidate fit.
		// FULL-RESOLUTION FINAL REFINE (PairInput::fullFinalRefine): every field cell inside the picture rectangle the sampling uses, not
		// excluded (bars / text guard), with trust > 0 and finite values, is a sample; the chosen model is refined over them with the same
		// IRLS (sigma-marginalised inlier weights, its own type, the same convergence rule). Returns the cells that carried a weight > 0 in the
		// last weighting (the inliers the final estimate saw). The model is left unchanged when the refine finds no accepted step.
		static uint32_t FullFinalRefine(const PairInput& in, const Field& f, Params& model, int irls,
			std::vector<Sample>& all, std::vector<Sample>& refineBuf)
		{
			all.clear();
			all.reserve(static_cast<size_t>(std::max(0, f.bx1 - f.bx0)) * static_cast<size_t>(std::max(0, f.by1 - f.by0)));
			for (int by = f.by0; by < f.by1; ++by)
				for (int bx = f.bx0; bx < f.bx1; ++bx)
				{
					const int b = by * in.gridW + bx;
					if (f.excluded[static_cast<size_t>(b)] != 0)
						continue;
					if (f.waterExcluded != nullptr && (*f.waterExcluded)[static_cast<size_t>(b)] != 0)
						continue;
					const float tr = in.fwdTrust[b];
					if (!(tr > 0.0f) || !FiniteF(tr) || !FiniteF(in.fwdX[b]) || !FiniteF(in.fwdY[b]))
						continue;
					Sample s;
					BlockCentre(bx, by, in.blockSize, in.picture, &s.x, &s.y);
					s.dx = in.fwdX[b];
					s.dy = in.fwdY[b];
					s.w = tr;
					all.push_back(s);
				}
			Params p = model;
			if (RefineInBand(f, all, p, std::max(1, irls), &refineBuf))
			{
				// Never accept a narrow-sigma IRLS polish that simultaneously sheds full-grid inliers AND strictly
				// increases 1-band truncated MSAC cost (same bimodal single-motion parallax invariant as ChooseModel).
				auto fullEval = [&](const Params& m, uint32_t& inlOut, double& costOut)
				{
					inlOut = 0;
					costOut = 0.0;
					const bool aff = AffineRow(m);
					for (size_t i = 0; i < all.size(); ++i)
					{
						double r2, pm2;
						ResidualSq(m, aff, all[i], &r2, &pm2);
						const double t2 = Threshold2(f, pm2);
						if (r2 <= t2)
							++inlOut;
						costOut += all[i].w * ((r2 < t2) ? r2 : t2);
					}
				};
				uint32_t oldInl = 0, newInl = 0;
				double oldCost = 0.0, newCost = 0.0;
				fullEval(model, oldInl, oldCost);
				fullEval(p, newInl, newCost);
				if (!(newInl < oldInl && newCost > oldCost))
					model = p;
			}
			// GEM-149 (P2-3): counter loop instead of allocating a 5 MB `used` vector solely for its size.
			return CountWeightedInBand(f, all, model);
		}

		// DIRECT PHOTOMETRIC REFINEMENT (R3). Runs only when the pair carries a PhotometricInput. The measured resolution rule first (a luma
		// form too coarse for the accuracy target at this frame size is a counted skip, never a refine), then the refine over the camera-
		// inlier blocks (every native cell the model explains within the fit's own threshold; bars / text guard excluded), then the verdict
		// stub. Returns true when the model was replaced (the caller rebuilds the candidate on it). The outcome is always written back.
		static bool ApplyPhotometric(Fitter& F, const PairInput& in, const Field& f, Params& model, bool* disagreedOut = nullptr)
		{
			if (disagreedOut != nullptr)
				*disagreedOut = false;
			PhotometricInput* pi = in.photometric;
			if (pi == nullptr)
				return false;
			pi->result = RefineResult();
			pi->outcome = PhotometricOutcome::SkippedNoLuma;
			const LumaPairView& lv = pi->luma;
			if (!lv.from.Valid() || !lv.to.Valid() || lv.from.width != lv.to.width || lv.from.height != lv.to.height || !(lv.sourcePxPerPixel > 0))
				return false;
			// The frame's source rows: the field grid covers the whole frame (blocks anchored at its top-left).
			if (!PhotometricFormPasses(lv.sourcePxPerPixel, static_cast<double>(in.gridH) * in.blockSize))
			{
				pi->outcome = PhotometricOutcome::SkippedResolution;
				return false;
			}
			const size_t cells = static_cast<size_t>(in.gridW) * static_cast<size_t>(in.gridH);
			if (cells == 0 || f.excluded.size() != cells)
			{
				pi->outcome = PhotometricOutcome::SkippedOther;
				return false;
			}
			std::vector<uint8_t>& label = F.m_photoLabel;
			label.assign(cells, static_cast<uint8_t>(Label::Unknown));
			const bool aff = AffineRow(model);
			for (int by = f.by0; by < f.by1; ++by)
				for (int bx = f.bx0; bx < f.bx1; ++bx)
				{
					const int b = by * in.gridW + bx;
					if (f.excluded[static_cast<size_t>(b)] != 0)
						continue;
					if (f.waterExcluded != nullptr && (*f.waterExcluded)[static_cast<size_t>(b)] != 0)
						continue;
					const float tr = in.fwdTrust[b];
					if (!(tr > 0.0f) || !FiniteF(tr) || !FiniteF(in.fwdX[b]) || !FiniteF(in.fwdY[b]))
						continue;
					Sample s;
					BlockCentre(bx, by, in.blockSize, in.picture, &s.x, &s.y);
					s.dx = in.fwdX[b];
					s.dy = in.fwdY[b];
					s.w = tr;
					double r2, pm2;
					ResidualSq(model, aff, s, &r2, &pm2);
					if (r2 <= Threshold2(f, pm2))
						label[static_cast<size_t>(b)] = static_cast<uint8_t>(Label::Camera);
				}
			InlierMask mask;
			mask.label = label.data();
			mask.excluded = f.excluded.data();
			mask.gridW = in.gridW;
			mask.gridH = in.gridH;
			mask.blockSize = in.blockSize;
			F.m_photometric.SetFadePrior(in.fade, in.fadeGain, in.fadeOffset);
			RefineResult raw;
			if (!pi->refineHook || !pi->refineHook(model, lv, in.picture, mask, raw))
				raw = F.m_photometric.Refine(model, lv, in.picture, mask);
			// The one call site of the verdict unit (plan lead20 W3, CE-WATER-C3).
			const RefineResult r = PhotometricVerdict(model, raw, f.prec, disagreedOut, in.fade);
			pi->result = r;
			if (r.status == RefineStatus::Refined)
			{
				pi->outcome = PhotometricOutcome::Refined;
				model = r.model;
				return true;
			}
			pi->outcome = RefineFellBack(r.status) ? PhotometricOutcome::FellBack
				: (r.status == RefineStatus::SkippedNoLuma ? PhotometricOutcome::SkippedNoLuma
					: (r.status == RefineStatus::SkippedLate ? PhotometricOutcome::SkippedLate : PhotometricOutcome::SkippedOther));
			return false;
		}

		// consistency: the model the VECTOR self-consistency signals (backward check, temporal consistency) are judged on; null = cd.model.
		// N1 (camera fix 2026-11-28): after R3 moved the model on the pixels, these signals still compare against the unrefined VECTOR
		// fields, so judging the refined model there penalised the very bias R3 removed (crowd usable -0.067). They describe the vector
		// fit; the refine is verified on the pixels by PhotometricVerdict.
		static void Finish(Fitter& F, const PairInput& in, const Config& c, const Field& f, bool temporalRead, Cand& cd, double ambiguity, CameraMotion& rec,
			const Params* consistency = nullptr)
		{
			Signals sg = cd.sg;
			sg.ambiguity = ambiguity;
			const Params& model = consistency ? *consistency : cd.model;
			const Params& published = cd.model;
			const double rawShare = cd.rawShare;
			// Backward check.
			if (in.bwdX != nullptr && in.bwdY != nullptr && in.bwdTrust != nullptr)
			{
				std::vector<Sample>& bs = F.m_scratchSplitA;
				bs.clear();
				bs.reserve(f.s.size());
				double bTrust = 0;
				for (size_t i = 0; i < f.s.size(); ++i)
				{
					const int b = f.blk[i];
					if (!FiniteF(in.bwdTrust[b]) || !(in.bwdTrust[b] > 0.0f) || !FiniteF(in.bwdX[b]) || !FiniteF(in.bwdY[b]))
						continue;
					Sample s = f.s[i];
					s.dx = in.bwdX[b];
					s.dy = in.bwdY[b];
					s.w = in.bwdTrust[b];
					bs.push_back(s);
					bTrust += s.w;
				}
				if (static_cast<int>(bs.size()) >= std::max(3, MinimalCount(model.type) + 2))
				{
					bool invOk = true;
					Params inv = Invert(model, &invOk);
					inv.type = model.type;
					sg.haveBackward = true;
					if (!invOk)
						sg.inverse = 0.0;
					else
					{
						double inMass = 0;
						const bool iAff = AffineRow(inv);
						for (size_t i = 0; i < bs.size(); ++i)
						{
							double r2, pm2;
							ResidualSq(inv, iAff, bs[i], &r2, &pm2);
							if (r2 <= Threshold2(f, pm2))
								inMass += bs[i].w;
						}
						const double bShare = bTrust > 0 ? inMass / bTrust : 0.0;
						double devTerm = 0.0;
						Params B = inv;
						if (Refine(f, bs, B, 1, &F.m_scratchRefineBuf))
						{
							// GEM-136 AMEND-2: a composition that cannot be normalised fails the inverse check (devTerm stays 0, so
							// sg.inverse is 0 and the record's reason is InverseMismatch: counted and shown like any refusal).
							bool composeOk = true;
							Params BM = Compose(B, model, &composeOk);
							// Test-only seam (CameraTestSeams.h, GEM-136): unarmed = one relaxed load reading 0, zero behaviour change.
							if (CameraTestSeams::TakeComposeFail(CameraTestSeams::ComposeFailSite::GlobalModelFitInverse))
							{
								BM.h[8] = 0.0;
								composeOk = false;
							}
							if (composeOk)
							{
								const double dev = MaxCornerDifference(BM, IdentityParams(model.type), f.pic);
								const double tol = 4.0 * f.prec / f.diag;
								devTerm = 1.0 - RampMath::Clamp01<double>(dev / tol);
							}
						}
						const double shareTerm = std::min(1.0, bShare / (0.7 * rawShare + 1e-9));
						sg.inverse = RampMath::Clamp01<double>(devTerm * shareTerm);
					}
				}
			}

			SimilarityRates rates;
			const bool haveRates = ToSimilarity(model, in.picture, in.pairSeconds, rates);
			SimilarityRates publishedRates;
			const bool havePublished = consistency ? ToSimilarity(published, in.picture, in.pairSeconds, publishedRates) : haveRates;
			if (consistency == nullptr)
				publishedRates = rates;
			if (havePublished)
				rec.rates = publishedRates;
			// R-M3 / N1: remember the vector rates of a refined record for the temporal history (HistoryRates).
			F.m_haveConsistencyRates = consistency != nullptr && haveRates;
			F.m_consistencySeq = in.seq;
			if (F.m_haveConsistencyRates)
				F.m_consistencyRates = rates;
			if (haveRates)
			{
				if (temporalRead && F.m_temporal.Valid())
				{
					double fl[4];
					TemporalFloor(f.prec, in.picture, in.pairSeconds, fl);
					sg.temporal = RampMath::Clamp01<double>(F.m_temporal.Consistency(in.pairSeconds, rates, c.temporalNoiseFloor ? fl : nullptr));
				}
			}

			double logit = c.b[0] + c.b[1] * sg.inlierShare + c.b[2] * sg.precision + c.b[3] * sg.coverage
				+ c.b[4] * sg.temporal + c.b[5] * sg.conditioning + c.b[6] * sg.engineAgreement
				+ c.b[7] * sg.inverse + c.b[8] * sg.ambiguity;
			sg.logit = logit;
			rec.signals = sg;
			rec.confidence = 1.0 / (1.0 + std::exp(-logit));
			rec.params = published;
			rec.valid = true;
			if (sg.ambiguity < kAmbiguousGate)
				rec.reason = Reason::Ambiguous;
			else if (sg.haveBackward && sg.inverse < 0.3)
				rec.reason = Reason::InverseMismatch;
			else if (rec.confidence < 0.5)
				rec.reason = Reason::LowConfidence;
			else
				rec.reason = Reason::Ok;
			// A failed verdict is never a usable fit: an Ambiguous record (a competing motion with about a third
			// or more of the camera's support) or an InverseMismatch record keeps its model for diagnostics, but
			// its confidence is halved and scaled by how far the signal fell below its gate, so it stays < 0.5.
			if (c.verdictGatesConfidence && (rec.reason == Reason::Ambiguous || rec.reason == Reason::InverseMismatch))
			{
				const double g = rec.reason == Reason::Ambiguous ? RampMath::Clamp01<double>(sg.ambiguity / kAmbiguousGate) : RampMath::Clamp01<double>(sg.inverse / 0.3);
				rec.confidence *= 0.5 * g;
			}
		}

		// Two-layer state after one pair (see Config::twoLayer). The reference follows usable records (and any accepted
		// layer change); it ages out after 2M pairs without a refresh.
		static void ApplyTl(Fitter& F, const PairInput& in, const CameraMotion& fit, const TlNext& n)
		{
			TwoLayerState& s = F.m_tl;
			const double mRaw = (std::isfinite(in.pairSeconds) && in.pairSeconds > 0.0 && std::isfinite(F.m_config.layerSwapSeconds)) ? (F.m_config.layerSwapSeconds / in.pairSeconds) : 1.0;
			const int M = std::max(1, static_cast<int>(std::lround(std::min(mRaw, 1.0e6))));
			const bool ran = n.have && fit.valid;
			if (ran)
			{
				s.holdCount = n.holdCount;
				s.swapAge = n.swapAge;
				s.haveObj = n.haveObj;
				if (n.haveObj)
				{
					s.obj = n.obj;
					s.objSeconds = in.pairSeconds;
					s.objId = n.objId;
				}
				s.nextId = n.nextId;
			}
			const bool usable = fit.valid && fit.reason == Reason::Ok && fit.confidence >= 0.5;
			if (ran && (usable || n.swapped))
			{
				s.haveRef = true;
				s.ref = fit.params;
				s.refSeconds = in.pairSeconds;
				s.refShare = n.camShare;
				s.age = 0;
			}
			else if (s.haveRef && ++s.age > 2 * M)
				s.haveRef = false;
		}

		// Fits one pair. Reads (never writes) the Fitter's history; objects are updated only when asked.
		static CameraMotion Run(Fitter& F, const PairInput& in, const Params* h0, bool temporalRead, bool runObjects, bool genReset, TlNext* tlOut, bool detect = false, double* precOut = nullptr)
		{
			const Config& c = F.m_config;
			CameraMotion rec;
			FillIdentity(rec, in);
			rec.valid = false;
			rec.reason = Reason::NoInput;
			rec.confidence = 0;

			CM_PROF_RESET();
			Field f;
			struct ScratchGuard
			{
				Fitter& F;
				Field& f;
				ScratchGuard(Fitter& fitter, Field& field) : F(fitter), f(field)
				{
					f.s.swap(F.m_scratchSamples);
					f.blk.swap(F.m_scratchBlk);
					f.excluded.swap(F.m_scratchExcluded);
				}
				~ScratchGuard()
				{
					f.s.swap(F.m_scratchSamples);
					f.blk.swap(F.m_scratchBlk);
					f.excluded.swap(F.m_scratchExcluded);
				}
			} scratchGuard(F, f);
			const std::vector<uint8_t>* waterMask = nullptr;
			double waterExcludedShare = 0.0;
			if (c.waterBlockExclude)
			{
				const WaterExcludeStats ws = ComputeWaterExclusionMask(c.waterExcludeCfg, in, F.m_waterPrev, PairPrecision(in), F.m_scratchWaterMask, h0);
				waterExcludedShare = ws.evaluated > 0 ? static_cast<double>(ws.excluded) / static_cast<double>(ws.evaluated) : 0.0;
				waterMask = &F.m_scratchWaterMask;
			}
			if (!BuildField(in, c, f, waterMask))
				return rec;
			rec.signals.waterExcludedShare = waterExcludedShare;
			CM_PROF_MARK(0);
			const int N = static_cast<int>(f.s.size());
			rec.samples = static_cast<uint32_t>(N);
			const int cellsTotal = f.cellsX * f.cellsY;
			const int minSamples = std::max(8, static_cast<int>(std::ceil(0.01 * cellsTotal)));
			if (N < minSamples)
			{
				rec.reason = genReset ? Reason::GenerationReset : Reason::TooFewSamples;
				return rec;
			}

			const ModelType maxModel = (c.maxModel == ModelType::None) ? ModelType::Translation : c.maxModel;
			const uint64_t seed = in.seq ^ (in.pairFrom * 0x9E3779B97F4A7C15ull);
			SplitMix64 rng(seed);
			int cap = std::max(1, c.maxHypotheses);
			if (c.preemptiveBudget > 0)
				cap = std::min(cap, c.preemptiveBudget);
			const int irls = std::max(0, c.irlsIterations);
			bool deadlineHit = false;

			// ---- Hypotheses ----
			int count = 0;
			bool haveWinner = false;
			Params winner;
			Score winnerScore;
			bool haveBestTrans = false;
			Params bestTrans;
			Score bestTransScore;

			auto consider = [&](const Params& p, const Score& s)
			{
				if (!haveWinner || Better(s, winnerScore))
				{
					winner = p;
					winnerScore = s;
					haveWinner = true;
				}
				if (p.type == ModelType::Translation && (!haveBestTrans || Better(s, bestTransScore)))
				{
					bestTrans = p;
					bestTransScore = s;
					haveBestTrans = true;
				}
			};

			bool earlyExit = false;
			Score h1Score;
			bool haveH1 = false;
			if (h0 != nullptr && h0->type != ModelType::None && h0->type <= maxModel && !IsDegenerate(*h0, f.pic))
			{
				++count;
				Params h0r = *h0;
				Refine(f, f.s, h0r, 3, &F.m_scratchRefineBuf);
				const Score s0 = ScoreOn(f, h0r, nullptr, 0);
				consider(h0r, s0);
				// H1 below is scored first for the early-exit comparison.
				if (in.haveEngineGlobal && std::isfinite(in.engineGx) && std::isfinite(in.engineGy))
				{
					Params h1 = IdentityParams(ModelType::Translation);
					h1.h[2] = in.engineGx;
					h1.h[5] = in.engineGy;
					h1Score = ScoreOn(f, h1, nullptr, 0);
					haveH1 = true;
					++count;
					consider(h1, h1Score);
				}
				const double floorCost = f.trustSum * (0.25 * f.prec) * (0.25 * f.prec);
				if (static_cast<double>(s0.inliers) >= 0.8 * N && (!haveH1 || s0.cost <= 1.1 * h1Score.cost + floorCost))
				{
					winner = h0r;
					winnerScore = s0;
					earlyExit = true;
				}
			}
			else if (in.haveEngineGlobal && std::isfinite(in.engineGx) && std::isfinite(in.engineGy))
			{
				Params h1 = IdentityParams(ModelType::Translation);
				h1.h[2] = in.engineGx;
				h1.h[5] = in.engineGy;
				h1Score = ScoreOn(f, h1, nullptr, 0);
				haveH1 = true;
				++count;
				consider(h1, h1Score);
			}

			if (!earlyExit)
			{
				std::vector<int> order;
				SortedByTrust(f, order);
				std::vector<int> sub;
				if (N > c.stage1Subset && c.stage1Subset > 0)
				{
					const int m = c.stage1Subset;
					const uint32_t off = rng.Below(static_cast<uint32_t>(N));
					sub.resize(static_cast<size_t>(m));
					for (int k = 0; k < m; ++k)
						sub[static_cast<size_t>(k)] = static_cast<int>((static_cast<int64_t>(k) * N + off) / m);
				}
				const int* subPtr = sub.empty() ? nullptr : sub.data();
				const int subN = static_cast<int>(sub.size());

				static const ModelType kTypes[5] = { ModelType::Translation, ModelType::Rotation3D, ModelType::Similarity, ModelType::Affine, ModelType::Homography };
				const int ntypes = static_cast<int>(maxModel) - static_cast<int>(ModelType::Translation) + 1;
				const int maxAttempts = 4 * cap + 8;
				const int halfCap = std::max(1, cap / 2);
				std::vector<Hyp> hyps;
				hyps.reserve(static_cast<size_t>(cap));
				int biTrans = -1;
				for (int attempt = 0; count < cap && attempt < maxAttempts; ++attempt)
				{
					if ((attempt & 15) == 15 && DeadlinePassed(c, in))
					{
						deadlineHit = true;
						break;
					}
					const ModelType ty = kTypes[attempt % ntypes];
					const int k = MinimalCount(ty);
					int poolSize = k + static_cast<int>(static_cast<int64_t>(N - k) * std::min(attempt, halfCap) / halfCap);
					poolSize = std::min(N, std::max(k, poolSize));
					int idx[4];
					Draw(rng, order, poolSize, k, idx);
					Sample ms[4];
					for (int j = 0; j < k; ++j)
						ms[j] = f.s[static_cast<size_t>(idx[j])];
					Params p;
					if (!SolveMinimal(ty, ms, k, p))
						continue;
					p.type = ty;
					if (IsDegenerate(p, f.pic))
						continue;
					Hyp h;
					h.p = p;
					h.s1 = ScoreOn(f, p, subPtr, subN);
					const int idxHyp = static_cast<int>(hyps.size());
					if (ty == ModelType::Translation && (biTrans < 0 || Better(h.s1, hyps[static_cast<size_t>(biTrans)].s1)))
						biTrans = idxHyp;
					hyps.push_back(h);
					++count;
				}

				// Stage 2: the best stage2Best by stage-1 score are scored on all samples.
				const int nb2 = std::min(std::max(1, c.stage2Best), static_cast<int>(hyps.size()));
				std::vector<uint8_t>& taken = F.m_scratchZero;
				taken.assign(hyps.size(), 0);
				for (int k = 0; k < nb2; ++k)
				{
					int bi = -1;
					for (size_t i = 0; i < hyps.size(); ++i)
						if (!taken[i] && (bi < 0 || Better(hyps[i].s1, hyps[static_cast<size_t>(bi)].s1)))
							bi = static_cast<int>(i);
					if (bi < 0)
						break;
					taken[static_cast<size_t>(bi)] = 1;
					const Params& p = hyps[static_cast<size_t>(bi)].p;
					consider(p, ScoreOn(f, p, nullptr, 0));
				}
				if (biTrans >= 0 && !taken[static_cast<size_t>(biTrans)])
				{
					const Params& p = hyps[static_cast<size_t>(biTrans)].p;
					const Score s = ScoreOn(f, p, nullptr, 0);
					if (!haveBestTrans || Better(s, bestTransScore))
					{
						bestTrans = p;
						bestTransScore = s;
						haveBestTrans = true;
					}
				}
			}
			rec.hypotheses = static_cast<uint32_t>(count);
			CM_PROF_MARK(1);

			if (!haveWinner)
			{
				rec.reason = deadlineHit ? Reason::DeadlineMissed : (genReset ? Reason::GenerationReset : Reason::Degenerate);
				return rec;
			}

			// ---- Local optimisation + model choice (layer A: the RANSAC winner) ----
			const ChosenModel chA = ChooseModel(f, c, winner, earlyExit, maxModel, irls,
				&F.m_scratchRefineBuf, &F.m_scratchSplitA, &F.m_scratchZero, &F.m_bendStepRejected, &F.m_bendHingeRejected,
				haveBestTrans ? &bestTrans : nullptr);
			if (!chA.ok)
			{
				rec.reason = Reason::Degenerate;
				return rec;
			}
			CM_PROF_MARK(2);

			// ---- Inliers, signals ----
			Cand cdA;
			BuildCand(f, c, in, cellsTotal, chA.model, cdA);
			// Camfix R2: an NVOF field's sigma is max(the quantum floor, 1.4826 x MAD of the winner's inlier residuals); when the real
			// noise is above the floor, the threshold follows it and the winner's inliers are counted again under it.
			// The floor (the precision and threshold before any raise) is kept in this scope: the layer-split gates below measure the
			// layers' own noise under it (equal to f.prec / f.absThr when no raise happened or the raise was rejected).
			const double floorPrec = f.prec, floorAbsThr = f.absThr;
			if (in.quantumPx > 0)
			{
				bool raised = false;
				for (int pass = 0; pass < 3; ++pass)   // the gate widens with the scale; 3 passes settle it
				{
					const double robust = RobustResidualScale(f, chA.model, &F.m_scratchDomR2);
					if (!(robust > f.prec * 1.05))
						break;
					f.prec = robust;
					f.absThr = c.absThresholdSigmas * f.prec;
					raised = true;
				}
				if (raised)
				{
					BuildCand(f, c, in, cellsTotal, chA.model, cdA);
					// Camfix R2F: the raised scale is the winner's noise only if the samples it admits are the winner's motion. Refined
					// under the raised gate, the winner must stay within the precision a fit of its parameter count has over those n
					// inliers at that noise (absThresholdSigmas x sigma x sqrt(params / n), at the picture corners). If it moves further,
					// the scale measured another motion or its own gate (real set sol, nvof: 0.5 -> 2.0 -> 5.9 -> 9.0 px, never
					// settling; 11 pairs confident 2.9-11.6 px off): the floor stays and the winner is counted under it again.
					Params refined = chA.model;
					// A refine that fails proves nothing about the winner under the raised gate: treated as moved (the floor stays).
					const bool refinedOk = Refine(f, f.s, refined, std::max(1, irls), &F.m_scratchRefineBuf);
					const double movedPx = MaxCornerDifference(refined, chA.model, f.pic) * f.diag;
					const double fitPrecPx = c.absThresholdSigmas * f.prec *
						std::sqrt(static_cast<double>(ParamCount(chA.model.type)) / std::max(1, cdA.inlierCount));
					if (!refinedOk || !(movedPx <= fitPrecPx))
					{
						f.prec = floorPrec;
						f.absThr = floorAbsThr;
						BuildCand(f, c, in, cellsTotal, chA.model, cdA);
					}
				}
			}
			// Camfix R2: the separation a competitor needs from the winner (source px at the corners): max(3 sigma, 2 quanta); 0 = none
			// (not an NVOF field: unchanged).
			const double competitorSeparationPx = in.quantumPx > 0 ? std::max(3.0 * f.prec, 2.0 * in.quantumPx) : 0.0;
			auto separated = [&](const Params& p) {
				return !(competitorSeparationPx > 0) || MaxCornerDifference(p, cdA.model, f.pic) * f.diag > competitorSeparationPx;
			};
			const std::vector<uint8_t>& inl = cdA.inl;
			const int inlierCount = cdA.inlierCount;
			const double inlierMass = cdA.inlierMass;
			CM_PROF_MARK(3);
			double ambA = 1.0;
			Params splitCamera;                 // round 4: the camera's own layer after the two-layer split (exclusiveLayerSplit)
			bool haveSplitCamera = false;
			bool sizeChoice = false;            // round 5: the camera is the larger of two similar coherent layers (layerChoiceBySize)
			Params sizeObj;                     // round 5: the other layer (the record's object layer)
			int sizeObjCount = 0;
			double sizeObjCx = 0, sizeObjCy = 0;
			int bestSup = 0;
			Params bestP;
			bool haveBest = false;
			// Ambiguity: best disjoint-ish competitor.
			{
				std::vector<int> nonIn;
				for (size_t i = 0; i < f.s.size(); ++i)
					if (!inl[i])
						nonIn.push_back(static_cast<int>(i));
				std::vector<Params> cands;
				const double nonInlierShare = f.trustSum > 0 ? 1.0 - inlierMass / f.trustSum : 0.0;
				const bool searchCompetitor = nonInlierShare >= 2.0 * c.objectMinShare;
				if (searchCompetitor && nonIn.size() >= 2)
				{
					SplitMix64 r2(seed ^ 0xA5A5A5A5DEADBEEFull);
					const ModelType highTy = (maxModel >= ModelType::Similarity) ? ModelType::Similarity
						: (maxModel == ModelType::Rotation3D ? ModelType::Rotation3D : ModelType::Translation);
					for (int k = 0; k < 24; ++k)
					{
						const ModelType ty = (k & 1) ? highTy : ModelType::Translation;
						if (ty > maxModel)
							continue;
						const int kk = MinimalCount(ty);
						int idx[2];
						int tries = 0;
						bool ok = false;
						while (tries++ < 8 && !ok)
						{
							for (int j = 0; j < kk; ++j)
								idx[j] = nonIn[r2.Below(static_cast<uint32_t>(nonIn.size()))];
							ok = (kk == 1) || (idx[0] != idx[1]);
						}
						if (!ok)
							continue;
						Sample ms[2];
						for (int j = 0; j < kk; ++j)
							ms[j] = f.s[static_cast<size_t>(idx[j])];
						Params p;
						if (SolveMinimal(ty, ms, kk, p))
						{
							p.type = ty;
							if (!IsDegenerate(p, f.pic))
								cands.push_back(p);
						}
					}
				}
				auto evalCand = [&](const Params& p, int* support, int* overlap)
				{
					int sup = 0, ov = 0;
					const bool aff = AffineRow(p);
					for (size_t i = 0; i < f.s.size(); ++i)
					{
						double r2, pm2;
						ResidualSq(p, aff, f.s[i], &r2, &pm2);
						if (r2 <= Threshold2(f, pm2))
						{
							++sup;
							if (inl[i])
								++ov;
						}
					}
					*support = sup;
					*overlap = ov;
				};
				// Cheap pre-selection on a deterministic subset, then full evaluation of the best few.
				std::vector<int> csub;
				if (N > c.stage1Subset && c.stage1Subset > 0)
				{
					const int m = c.stage1Subset;
					csub.resize(static_cast<size_t>(m));
					for (int k = 0; k < m; ++k)
						csub[static_cast<size_t>(k)] = static_cast<int>((static_cast<int64_t>(k) * N + (N >> 1)) / m);
				}
				auto evalSub = [&](const Params& p, int* support, int* overlap)
				{
					int sup = 0, ov = 0;
					const int cnt = csub.empty() ? N : static_cast<int>(csub.size());
					const bool aff = AffineRow(p);
					for (int k = 0; k < cnt; ++k)
					{
						const size_t i = static_cast<size_t>(csub.empty() ? k : csub[static_cast<size_t>(k)]);
						double r2, pm2;
						ResidualSq(p, aff, f.s[i], &r2, &pm2);
						if (r2 <= Threshold2(f, pm2))
						{
							++sup;
							if (inl[i])
								++ov;
						}
					}
					*support = sup;
					*overlap = ov;
				};
				const int keep = 3;
				int topIdx[keep] = { -1, -1, -1 };
				int topSup[keep] = { 0, 0, 0 };
				for (size_t k = 0; k < cands.size(); ++k)
				{
					int sup, ov;
					evalSub(cands[k], &sup, &ov);
					if (!(sup > 0 && ov * 2 < sup) || !separated(cands[k]))
						continue;
					for (int j = 0; j < keep; ++j)
						if (topIdx[j] < 0 || sup > topSup[j])
						{
							for (int m2 = keep - 1; m2 > j; --m2)
							{
								topIdx[m2] = topIdx[m2 - 1];
								topSup[m2] = topSup[m2 - 1];
							}
							topIdx[j] = static_cast<int>(k);
							topSup[j] = sup;
							break;
						}
				}
				for (int j = 0; j < keep; ++j)
				{
					if (topIdx[j] < 0)
						continue;
					const Params& cp = cands[static_cast<size_t>(topIdx[j])];
					int sup, ov;
					evalCand(cp, &sup, &ov);
					if (sup > 0 && ov * 2 < sup && sup > bestSup)
					{
						bestSup = sup;
						bestP = cp;
						haveBest = true;
					}
				}
				if (haveBest)
				{
					Params q = bestP;
					if (Refine(f, f.s, q, 2, &F.m_scratchRefineBuf))
					{
						int sup, ov;
						evalCand(q, &sup, &ov);
						if (sup > 0 && ov * 2 < sup && sup > bestSup && separated(q))
						{
							bestSup = sup;
							bestP = q;                          // the refined competitor (second layer, Config::twoLayer)
						}
					}
				}
				const double ratio = inlierCount > 0 ? static_cast<double>(bestSup) / inlierCount : 1.0;
				ambA = searchCompetitor ? 1.0 - RampMath::Clamp01<double>(ratio / 0.5) : 1.0;
				// Camera fix round 3-5 (Config::exclusiveDominance / exclusiveLayerSplit / layerChoiceBySize):
				// Exclusive dominance over competitor hypotheses, plus outer-band rivals whenever at least 2 inliers
				// sit in the outer half-band (r > 0.5 * threshold). One-motion records (noise or parallax)
				// whose bendOnly check rejects the split (demote = false) NEVER fall through into the refit or size-choice blocks.
				const bool bandRivals = c.layerChoiceBySize && c.exclusiveDominance;
				if (c.exclusiveDominance && (searchCompetitor || bandRivals))
				{
					std::vector<double>& rA2 = F.m_scratchDomR2;
					std::vector<double>& tA2 = F.m_scratchDomT2;
					rA2.resize(f.s.size());
					tA2.resize(f.s.size());
					const bool aAff = AffineRow(cdA.model);
					for (size_t i = 0; i < f.s.size(); ++i)
					{
						double pm2;
						ResidualSq(cdA.model, aAff, f.s[i], &rA2[i], &pm2);
						tA2[i] = Threshold2(f, pm2);
					}
					if (!searchCompetitor)
						cands.clear();
					std::vector<Params> bandCands;
					if (bandRivals)
					{
						std::vector<int> outer;
						for (size_t i = 0; i < f.s.size(); ++i)
							if (inl[i] && rA2[i] > 0.25 * tA2[i])
								outer.push_back(static_cast<int>(i));
						// Seed outer-band rivals from distinct pairs whenever at least 2 outer-band inliers exist
						// (no >= 50% outer-band gate so asymmetric 70%/30% two-layer bends still split cleanly).
						if (outer.size() >= 2)
						{
							SplitMix64 r3(seed ^ 0x5A5A5A5AC0FFEE11ull);
							const uint32_t nOuter = static_cast<uint32_t>(outer.size());
							const ModelType highTy = (maxModel >= ModelType::Similarity) ? ModelType::Similarity
								: (maxModel == ModelType::Rotation3D ? ModelType::Rotation3D : ModelType::Translation);
							for (int k = 0; k < 24; ++k)
							{
								const ModelType ty = (k & 1) ? highTy : ModelType::Translation;
								if (ty > maxModel)
									continue;
								const int kk = MinimalCount(ty);
								Sample ms[2];
								const uint32_t i0 = r3.Below(nOuter);
								ms[0] = f.s[static_cast<size_t>(outer[i0])];
								if (kk > 1)
								{
									uint32_t i1 = r3.Below(nOuter - 1u);
									if (i1 >= i0)
										++i1;
									ms[1] = f.s[static_cast<size_t>(outer[i1])];
								}
								Params p;
								if (SolveMinimal(ty, ms, kk, p))
								{
									p.type = ty;
									if (!IsDegenerate(p, f.pic))
										bandCands.push_back(p);
								}
							}
						}
					}
					const double floorCompetitorSeparationPx = in.quantumPx > 0 ? std::max(floorAbsThr, 2.0 * in.quantumPx) : 0.0;
					auto floorSeparated = [&](const Params& p) {
						return !(floorCompetitorSeparationPx > 0) || MaxCornerDifference(p, cdA.model, f.pic) * f.diag > floorCompetitorSeparationPx;
					};
					auto exclusive = [&](const Params& p, int* exA, int* rawB = nullptr, bool allowFloorIdentity = false) -> int
					{
						const bool sep = separated(p);
						const bool useFloorId = !sep && allowFloorIdentity && floorSeparated(p);
						int b = 0, a = 0;
						double depart = 0, band = 0;
						const bool aff = AffineRow(p);
						for (size_t i = 0; i < f.s.size(); ++i)
						{
							double r2, pm2;
							ResidualSq(p, aff, f.s[i], &r2, &pm2);
							const double gate2 = useFloorId ? Threshold2At(floorAbsThr, f.rel, pm2) : Threshold2(f, pm2);
							if (r2 <= gate2 && r2 < rA2[i])
							{
								++b;
								double px, py, qx, qy;
								Disp(p, aff, f.s[i].x, f.s[i].y, &px, &py);
								Disp(cdA.model, aAff, f.s[i].x, f.s[i].y, &qx, &qy);
								const double pmA2 = qx * qx + qy * qy;
								depart += std::hypot(px - qx, py - qy);
								// Mechanism 3B: anchor departure band strictly to floorAbsThr (matching floor-noise invariants)
								// so Camfix R2's water-inflated threshold never suppresses a genuine stationary rival.
								band += std::sqrt(Threshold2At(floorAbsThr, f.rel, pmA2));
							}
							else if (inl[i])
								++a;
						}
						*exA = a;
						const bool sepOk = sep || useFloorId;
						if (rawB != nullptr)
							*rawB = sepOk ? b : 0;
						return (b > 0 && depart > band && sepOk) ? b : 0;
					};
					int xB = 0, xA = 0;
					Params xP;
					int xBr = 0, xAr = 0;
					Params xPr;
					for (size_t k = 0; k < cands.size(); ++k)
					{
						int a = 0, raw = 0;
						const int b = exclusive(cands[k], &a, &raw);
						if (b > xB) { xB = b; xA = a; xP = cands[k]; }
						if (raw > xBr) { xBr = raw; xAr = a; xPr = cands[k]; }
					}
					if (haveBest)
					{
						int a = 0, raw = 0;
						const int b = exclusive(bestP, &a, &raw);
						if (b > xB) { xB = b; xA = a; xP = bestP; }
						if (raw > xBr) { xBr = raw; xAr = a; xPr = bestP; }
					}
					const ModelType splitTy = (maxModel >= ModelType::Similarity) ? ModelType::Similarity : ModelType::Translation;
					const int minRivalSupport = MinimalCount(splitTy) + 1; // >= 3 for Similarity, >= 2 for Translation
					// Mechanism 3.1-A: inject explicit zero-DOF Identity (0,0) rival ONLY when Camfix R2 actually widened
					// f.prec > floorPrec (matching exclusive()'s floor-departure rationale), requiring non-trivial support.
					if (f.prec > floorPrec)
					{
						const Params idP = IdentityParams(ModelType::Translation);
						int a = 0, raw = 0;
						const int b = exclusive(idP, &a, &raw, true);
						if (b >= minRivalSupport && b > xB) { xB = b; xA = a; xP = idP; }
						if (raw >= minRivalSupport && raw > xBr) { xBr = raw; xAr = a; xPr = idP; }
					}
					for (size_t k = 0; k < bandCands.size(); ++k)
					{
						int a = 0, raw = 0;
						exclusive(bandCands[k], &a, &raw);
						if (raw > xBr) { xBr = raw; xAr = a; xPr = bandCands[k]; }
					}
					bool bendOnly = false;
					auto demotes = [](int b, int a) { return b > 0 && 1.0 - RampMath::Clamp01<double>((a > 0 ? static_cast<double>(b) / a : 1.0) / 0.5) < kAmbiguousGate; };
					// Do not let an outer-band bendOnly rival overwrite a genuine out-of-band rival when
					// searchCompetitor already drove ambA below kAmbiguousGate (exclusiveLayerSplit resolves it directly).
					const bool ambDemotesRival = ambA < kAmbiguousGate && xB >= minRivalSupport;
					if (bandRivals && c.exclusiveLayerSplit && !ambDemotesRival && xBr > xB && demotes(xBr, xAr) && !demotes(xB, xA))
					{
						xB = xBr; xA = xAr; xP = xPr;
						bendOnly = true;
					}
					if (xB > 0)
					{
						Params q = xP;
						if (!bendOnly && Refine(f, f.s, q, 2, &F.m_scratchRefineBuf))
						{
							int a = 0;
							const int b = exclusive(q, &a);
							if (b > xB) { xB = b; xA = a; xP = q; }
						}
						const double xRatio = xA > 0 ? static_cast<double>(xB) / xA : 1.0;
						const double xAmb = 1.0 - RampMath::Clamp01<double>(xRatio / 0.5);
						bool demote = xAmb < kAmbiguousGate;
						bool resolveSplit = demote || (ambA < kAmbiguousGate && !bendOnly);
						if (resolveSplit && c.exclusiveLayerSplit && xB >= minRivalSupport)
						{
							// Mechanism 3B + 3.1-A: order-invariant symmetric per-layer Rayleigh noise scale capped strictly
							// in [floorPrec, f.prec] + unbiased Euclidean midpoint Voronoi EM (strictly no 2*ln(sigma) bias).
							Params la = cdA.model, lb = xP;
							int na = 0, nb = 0;
							bool ok = true;
							std::vector<Sample>& sa = F.m_scratchSplitA;
							std::vector<Sample>& sb = F.m_scratchSplitB;
							std::vector<int8_t>& lab = F.m_scratchSplitLab;
							lab.assign(f.s.size(), -1);
							const double kRayleighMedian = std::sqrt(2.0 * std::log(2.0));
							auto layerBand = [&](double sig) -> double
							{
								const double absT = c.absThresholdSigmas * sig;
								return in.quantumPx > 0 ? std::max(absT, kSqrt2 * in.quantumPx) : absT;
							};
							std::vector<double> rayScratch;
							rayScratch.reserve(f.s.size());
							// Mechanism 3.1-A: 2D Rayleigh median-to-sigma estimator capped strictly in [floorPrec, f.prec].
							// Never inflates above the already-R2F-validated field scale f.prec (identically floorPrec on disref
							// quantumPx == 0). On nvof (f.prec > floorPrec), clean layers tighten to floorPrec while any candidate
							// sig > floorPrec must pass the exact Camfix R2F stability check against the FULL field f.s.
							auto estimateLayerSigma = [&](const Params& layer, const std::vector<Sample>& sL) -> double
							{
								if (!(f.prec > floorPrec) || sL.size() < 8u || layer.type == ModelType::None)
									return floorPrec;
								rayScratch.clear();
								const bool affL = AffineRow(layer);
								for (const Sample& s : sL)
								{
									double r2, pm2;
									ResidualSq(layer, affL, s, &r2, &pm2);
									if (IsFiniteBits(r2) && r2 >= 0.0)
										rayScratch.push_back(std::sqrt(r2));
								}
								if (rayScratch.size() < 8u)
									return floorPrec;
								const double medR = RobustStats::MedianInPlace(rayScratch, RobustStats::MedianRule::Upper);
								double sig = std::min(f.prec, std::max(floorPrec, medR / kRayleighMedian));
								if (sig > floorPrec)
								{
									const double candT = layerBand(sig);
									int fullInl = 0;
									for (const Sample& s : f.s)
									{
										double r2, pm2;
										ResidualSq(layer, affL, s, &r2, &pm2);
										if (r2 <= Threshold2At(candT, f.rel, pm2))
											++fullInl;
									}
									Params testP = layer;
									const bool refOk = RefineAt(f, candT, sig, f.s, testP, std::max(1, irls), &F.m_scratchRefineBuf);
									const double movedPx = MaxCornerDifference(testP, layer, f.pic) * f.diag;
									const double fitPrecPx = c.absThresholdSigmas * sig *
										std::sqrt(static_cast<double>(ParamCount(layer.type)) / static_cast<double>(std::max(1, fullInl)));
									if (!refOk || !(movedPx <= fitPrecPx))
										sig = floorPrec;
								}
								return sig;
							};
							double sigmaA = f.prec, sigmaB = f.prec;
							double tA = layerBand(sigmaA), tB = layerBand(sigmaB);
							const int emPasses = 2 * std::max(1, irls);
							const double stopPx = 0.01 * floorPrec;
							bool converged = false;
							for (int pass = 0; pass <= emPasses && ok; ++pass)
							{
								sa.clear();
								sb.clear();
								const bool affA = AffineRow(la), affB = AffineRow(lb);
								for (size_t i = 0; i < f.s.size(); ++i)
								{
									double ra2, pa2, rb2, pb2;
									ResidualSq(la, affA, f.s[i], &ra2, &pa2);
									ResidualSq(lb, affB, f.s[i], &rb2, &pb2);
									const bool inA = ra2 <= Threshold2At(tA, f.rel, pa2);
									const bool inB = rb2 <= Threshold2At(tB, f.rel, pb2);
									lab[i] = -1;
									if (inB && (!inA || rb2 < ra2))
									{
										sb.push_back(f.s[i]);
										lab[i] = 1;
									}
									else if (inA)
									{
										sa.push_back(f.s[i]);
										lab[i] = 0;
									}
								}
								na = static_cast<int>(sa.size());
								nb = static_cast<int>(sb.size());
								if (pass == emPasses || converged)
								{
									ok = na >= MinimalCount(splitTy) && nb >= MinimalCount(splitTy);
									break;
								}
								Params ra, rb;
								ok = na >= MinimalCount(splitTy) && nb >= MinimalCount(splitTy)
									&& FitWeighted(splitTy, sa.data(), na, f.halfDiag, ra)
									&& FitWeighted(splitTy, sb.data(), nb, f.halfDiag, rb);
								if (!ok)
									break;
								ra.type = splitTy;
								rb.type = splitTy;
								ok = !IsDegenerate(ra, f.pic) && !IsDegenerate(rb, f.pic);
								const double nextSigmaA = ok ? estimateLayerSigma(ra, sa) : floorPrec;
								const double nextSigmaB = ok ? estimateLayerSigma(rb, sb) : floorPrec;
								converged = ok
									&& MaxCornerDifference(ra, la, f.pic) * f.diag <= stopPx
									&& MaxCornerDifference(rb, lb, f.pic) * f.diag <= stopPx
									&& std::fabs(nextSigmaA - sigmaA) <= stopPx
									&& std::fabs(nextSigmaB - sigmaB) <= stopPx;
								la = ra;
								lb = rb;
								sigmaA = nextSigmaA;
								sigmaB = nextSigmaB;
								tA = layerBand(sigmaA);
								tB = layerBand(sigmaB);
							}
							// Mechanism 1B + 2B + 3A + 3B: symmetric model-class layer competition using each layer's own (sigmaL, tL).
							if (ok && maxModel > splitTy)
							{
								const Params simLa = la, simLb = lb;
								const std::vector<Sample> simSa = sa, simSb = sb;
								const std::vector<int8_t> simLab = lab;
								const int simNa = na, simNb = nb;
								const double simSigmaA = sigmaA, simSigmaB = sigmaB;
								const double simTA = tA, simTB = tB;

								std::vector<Sample> notB, notA;
								notB.reserve(f.s.size());
								notA.reserve(f.s.size());
								for (size_t i = 0; i < f.s.size(); ++i)
								{
									if (lab[i] != 1)
										notB.push_back(f.s[i]);
									if (lab[i] != 0)
										notA.push_back(f.s[i]);
								}
								auto requiredQuadrants = [](ModelType ty) -> int
								{
									if (ty == ModelType::Homography) return 3;
									if (ty == ModelType::Affine || ty == ModelType::Rotation3D) return 2;
									return 0;
								};
								auto upgradeLayer = [&](const Params& baseLayer, const Params& otherBase, const Params* priorSeed,
									const std::vector<Sample>& pool, const std::vector<Sample>& initSet,
									double sigmaL, double tL, uint64_t layerSeed) -> Params
								{
									Params best = baseLayer;
									double tinyPool = 0.0;
									for (const Sample& s : pool)
										tinyPool += s.w * (0.5 * sigmaL) * (0.5 * sigmaL);
									auto poolCost = [&](const Params& p)
									{
										double cost = 0.0;
										const bool aff = AffineRow(p);
										for (const Sample& s : pool)
										{
											double r2, pm2;
											ResidualSq(p, aff, s, &r2, &pm2);
											const double t2 = Threshold2At(tL, f.rel, pm2);
											cost += s.w * ((r2 < t2) ? r2 : t2);
										}
										return cost;
									};
									// Identity-preservation guard (zero magic numbers: elementary majority >= 1/2 of own
									// converged core initSet under layer's own band tL, plus distinct from otherBase under floorAbsThr).
									auto preservesLayer = [&](const Params& p) -> bool
									{
										if (!(MaxCornerDifference(p, otherBase, f.pic) * f.diag > floorAbsThr))
											return false;
										if (initSet.empty())
											return true;
										size_t retained = 0;
										const bool aff = AffineRow(p);
										for (const Sample& s : initSet)
										{
											double r2, pm2;
											ResidualSq(p, aff, s, &r2, &pm2);
											if (r2 <= Threshold2At(tL, f.rel, pm2))
												++retained;
										}
										return retained * 2u >= initSet.size();
									};
									double bestCost = poolCost(best);
									static const ModelType kUpgrades[3] = { ModelType::Rotation3D, ModelType::Affine, ModelType::Homography };
									std::vector<Sample> seedSet, inlSet;
									seedSet.reserve(pool.size());
									inlSet.reserve(pool.size());
									uint64_t lStep = 0, lHinge = 0;
									for (int ui = 0; ui < 3; ++ui)
									{
										const ModelType ty = kUpgrades[ui];
										if (ty <= baseLayer.type || ty > maxModel)
											continue;
										const int kk = MinimalCount(ty);
										seedSet.clear();
										const bool bAff = AffineRow(best);
										for (const Sample& s : pool)
										{
											double r2, pm2;
											ResidualSq(best, bAff, s, &r2, &pm2);
											if (r2 <= Threshold2At(tL, f.rel, pm2))
												seedSet.push_back(s);
										}
										const std::vector<Sample>& fitSrc =
											(static_cast<int>(seedSet.size()) >= kk) ? seedSet : initSet;
										Params cand;
										bool haveCand = false;
										double candCost = 0.0;
										if (static_cast<int>(fitSrc.size()) >= kk
											&& FitFieldWeighted(f, sigmaL, ty, fitSrc.data(), static_cast<int>(fitSrc.size()), cand))
										{
											cand.type = ty;
											if (!IsDegenerate(cand, f.pic))
											{
												if (irls > 0)
												{
													RefineAt(f, tL, sigmaL, pool, cand, 1, &F.m_scratchRefineBuf);
													RefineInBandAt(f, tL, sigmaL, pool, cand, irls, &F.m_scratchRefineBuf);
												}
												if (!IsDegenerate(cand, f.pic) && preservesLayer(cand))
												{
													haveCand = true;
													candCost = poolCost(cand);
												}
											}
										}
										const bool havePriorOfType = priorSeed != nullptr && priorSeed->type == ty && !IsDegenerate(*priorSeed, f.pic);
										if (havePriorOfType)
										{
											Params p2 = *priorSeed;
											if (irls > 0)
												RefineInBandAt(f, tL, sigmaL, pool, p2, irls, &F.m_scratchRefineBuf);
											if (!IsDegenerate(p2, f.pic) && preservesLayer(p2))
											{
												const double c2 = poolCost(p2);
												if (!haveCand || c2 < candCost)
												{
													cand = p2;
													candCost = c2;
													haveCand = true;
												}
											}
										}
										else if (static_cast<int>(pool.size()) >= kk)
										{
											// Mechanism 2B: deterministic 24-draw minimal-sample RANSAC seed pass on `pool`.
											SplitMix64 rUp(layerSeed ^ ((static_cast<uint64_t>(ty) - 1u) * 0x9E3779B97F4A7C15ull));
											const uint32_t poolN = static_cast<uint32_t>(pool.size());
											Params bestMp;
											bool haveMp = false;
											double bestMpCost = 0.0;
											for (int draw = 0; draw < 24; ++draw)
											{
												uint32_t idx[4];
												bool uniq = true;
												for (int j = 0; j < kk; ++j)
												{
													bool got = false;
													for (int tries = 0; tries < 8; ++tries)
													{
														const uint32_t v = rUp.Below(poolN);
														bool dup = false;
														for (int m = 0; m < j; ++m)
															if (idx[m] == v)
																dup = true;
														if (!dup)
														{
															idx[j] = v;
															got = true;
															break;
														}
													}
													if (!got)
													{
														uniq = false;
														break;
													}
												}
												if (!uniq)
													continue;
												Sample ms[4];
												for (int j = 0; j < kk; ++j)
													ms[j] = pool[idx[j]];
												Params mp;
												if (!SolveMinimal(ty, ms, kk, mp))
													continue;
												mp.type = ty;
												if (IsDegenerate(mp, f.pic) || !preservesLayer(mp))
													continue;
												const double mc = poolCost(mp);
												if (!haveMp || mc < bestMpCost)
												{
													bestMp = mp;
													bestMpCost = mc;
													haveMp = true;
												}
											}
											if (haveMp)
											{
												if (irls > 0)
												{
													RefineAt(f, tL, sigmaL, pool, bestMp, 1, &F.m_scratchRefineBuf);
													RefineInBandAt(f, tL, sigmaL, pool, bestMp, irls, &F.m_scratchRefineBuf);
												}
												if (!IsDegenerate(bestMp, f.pic) && preservesLayer(bestMp))
												{
													const double c3 = poolCost(bestMp);
													if (!haveCand || c3 < candCost)
													{
														cand = bestMp;
														candCost = c3;
														haveCand = true;
													}
												}
											}
										}
										if (!haveCand)
											continue;
										inlSet.clear();
										const bool cAff = AffineRow(cand);
										for (const Sample& s : pool)
										{
											double r2, pm2;
											ResidualSq(cand, cAff, s, &r2, &pm2);
											if (r2 <= Threshold2At(tL, f.rel, pm2))
												inlSet.push_back(s);
										}
										if (CountQuadrants(inlSet, c.quadrantMinShare) < requiredQuadrants(ty))
											continue;
										const double extra = ParamCount(ty) - ParamCount(best.type);
										const double drop = (bestCost - candCost) / std::max(bestCost, tinyPool);
										if (!(drop > c.complexityPenaltyPerParam * extra))
											continue;
										const BendRejectKind rej = IsStepBendUpgradeAt(f, tL, sigmaL, c, pool, cand, baseLayer, irls);
										if (rej != BendRejectKind::None)
										{
											if (rej == BendRejectKind::Hinge) ++lHinge; else ++lStep;
											continue;
										}
										lStep = lHinge = 0;
										best = cand;
										bestCost = candCost;
									}
									F.m_bendStepRejected += lStep; F.m_bendHingeRejected += lHinge;
									return best;
								};
								const Params upA = upgradeLayer(la, lb, &cdA.model, notB, sa, sigmaA, tA, seed ^ 0x1111222233334444ull);
								const Params upB = upgradeLayer(lb, la, &xP, notA, sb, sigmaB, tB, seed ^ 0x5555666677778888ull);
								if (upA.type != la.type || upB.type != lb.type)
								{
									la = upA;
									lb = upB;
									const int finalPasses = 2;
									bool finalConv = false;
									bool finalRefitOk = true;
									std::vector<Sample> exSa, exSb;
									exSa.reserve(f.s.size());
									exSb.reserve(f.s.size());
									for (int pass = 0; pass <= finalPasses; ++pass)
									{
										sa.clear();
										sb.clear();
										exSa.clear();
										exSb.clear();
										const bool affA = AffineRow(la), affB = AffineRow(lb);
										const double crossThr = std::min(tA, tB);
										for (size_t i = 0; i < f.s.size(); ++i)
										{
											double ra2, pa2, rb2, pb2;
											ResidualSq(la, affA, f.s[i], &ra2, &pa2);
											ResidualSq(lb, affB, f.s[i], &rb2, &pb2);
											const bool inA = ra2 <= Threshold2At(tA, f.rel, pa2);
											const bool inB = rb2 <= Threshold2At(tB, f.rel, pb2);
											const bool inACross = ra2 <= Threshold2At(crossThr, f.rel, pa2);
											const bool inBCross = rb2 <= Threshold2At(crossThr, f.rel, pb2);
											if (inA && !inBCross)
												exSa.push_back(f.s[i]);
											else if (inB && !inACross)
												exSb.push_back(f.s[i]);
											lab[i] = -1;
											if (inB && (!inA || rb2 < ra2))
											{
												sb.push_back(f.s[i]);
												lab[i] = 1;
											}
											else if (inA)
											{
												sa.push_back(f.s[i]);
												lab[i] = 0;
											}
										}
										na = static_cast<int>(sa.size());
										nb = static_cast<int>(sb.size());
										if (pass == finalPasses || finalConv)
											break;
										// Mechanism 2A + 3B: refit upgraded layers strictly on per-layer EXCLUSIVE samples
										// (using symmetric min(tA, tB) cross-exclusion so an inflated rival sigma cannot
										// starve or truncate the tighter layer, and a higher-DOF Affine/Homography cannot
										// bend into an overlap zone and steal samples from a lower-DOF stationary layer),
										// while recomputing per-layer (sigmaA, sigmaB) symmetrically on sa / sb.
										Params ra = la, rb = lb;
										bool okA = false, okB = false;
										if (static_cast<int>(exSa.size()) >= MinimalCount(la.type)
											&& CountQuadrants(exSa, c.quadrantMinShare) >= requiredQuadrants(la.type)
											&& FitFieldWeighted(f, sigmaA, la.type, exSa.data(), static_cast<int>(exSa.size()), ra))
										{
											ra.type = la.type;
											okA = !IsDegenerate(ra, f.pic);
										}
										if (static_cast<int>(exSb.size()) >= MinimalCount(lb.type)
											&& CountQuadrants(exSb, c.quadrantMinShare) >= requiredQuadrants(lb.type)
											&& FitFieldWeighted(f, sigmaB, lb.type, exSb.data(), static_cast<int>(exSb.size()), rb))
										{
											rb.type = lb.type;
											okB = !IsDegenerate(rb, f.pic);
										}
										if (!okA || !okB)
										{
											finalRefitOk = false;
											break;
										}
										const double nextSigmaA = estimateLayerSigma(ra, sa);
										const double nextSigmaB = estimateLayerSigma(rb, sb);
										const bool convA = MaxCornerDifference(ra, la, f.pic) * f.diag <= stopPx;
										const bool convB = MaxCornerDifference(rb, lb, f.pic) * f.diag <= stopPx;
										const bool convSig = std::fabs(nextSigmaA - sigmaA) <= stopPx
											&& std::fabs(nextSigmaB - sigmaB) <= stopPx;
										la = ra;
										lb = rb;
										sigmaA = nextSigmaA;
										sigmaB = nextSigmaB;
										tA = layerBand(sigmaA);
										tB = layerBand(sigmaB);
										finalConv = convA && convB && convSig;
									}
									const bool upgradeOk = finalRefitOk
										&& na >= MinimalCount(la.type) && nb >= MinimalCount(lb.type)
										&& static_cast<int>(exSa.size()) >= MinimalCount(la.type)
										&& static_cast<int>(exSb.size()) >= MinimalCount(lb.type)
										&& CountQuadrants(exSa, c.quadrantMinShare) >= requiredQuadrants(la.type)
										&& CountQuadrants(exSb, c.quadrantMinShare) >= requiredQuadrants(lb.type)
										&& !IsDegenerate(la, f.pic) && !IsDegenerate(lb, f.pic);
									if (!upgradeOk)
									{
										// Revert cleanly to the converged Similarity snapshot on collapse/degeneracy.
										la = simLa;
										lb = simLb;
										sa = simSa;
										sb = simSb;
										lab = simLab;
										na = simNa;
										nb = simNb;
										sigmaA = simSigmaA;
										sigmaB = simSigmaB;
										tA = simTA;
										tB = simTB;
									}
								}
							}
							// Mechanism 3B: unweighted area dominance zVor and Kish trust-weighted dominance zwVor
							// strictly on the unbiased Euclidean midpoint Voronoi partition (dropping biased zEx).
							double wVorA = 0.0, wVorB = 0.0, wVorSq = 0.0;
							for (const Sample& s : sa) { wVorA += s.w; wVorSq += s.w * s.w; }
							for (const Sample& s : sb) { wVorB += s.w; wVorSq += s.w * s.w; }
							const double zVor = (na + nb) > 0 ? (na - nb) / std::sqrt(static_cast<double>(na + nb)) : 0.0;
							const double wVorSum = wVorA + wVorB;
							const double nEffVor = wVorSq > 0.0 ? (wVorSum * wVorSum) / wVorSq : 0.0;
							const double zwVor = (wVorSum > 0.0 && nEffVor > 0.0) ? ((wVorA - wVorB) / wVorSum) * std::sqrt(nEffVor) : 0.0;
							const double z = zVor;
							const double zw = zwVor;
							const bool areaSig = std::fabs(zVor) >= c.layerSplitSigmas;
							const bool trustSig = std::fabs(zwVor) >= c.layerSplitSigmas && (zVor * zwVor > 0.0);
							// The split gates compare the separation of the two layers with each layer's OWN noise band. A scale raised on the
							// winner's residuals (Camfix R2) includes the step between the layers when the winner is bent across it, so a gate
							// measured under that scale would defeat itself for a smaller step: they use the floor threshold instead.
							const bool distinct = MaxCornerDifference(la, lb, f.pic) * f.diag > floorAbsThr;
							if (bendOnly)
							{
								auto layerStats = [&](const Params& layer, const std::vector<Sample>& ss, double* depOut, double* bandOut,
									double* costWOut, double* costLOut, double* sepOut)
								{
									double dep = 0.0, band = 0.0, costW = 0.0, costL = 0.0, sep = 0.0;
									const bool affL = AffineRow(layer), affW = AffineRow(cdA.model);
									const bool affA2 = AffineRow(la), affB2 = AffineRow(lb);
									for (const Sample& s : ss)
									{
										double lx, ly, wx, wy, ax, ay, bx, by, r2, pm2;
										Disp(layer, affL, s.x, s.y, &lx, &ly);
										Disp(cdA.model, affW, s.x, s.y, &wx, &wy);
										Disp(la, affA2, s.x, s.y, &ax, &ay);
										Disp(lb, affB2, s.x, s.y, &bx, &by);
										dep += std::hypot(lx - wx, ly - wy);
										sep += std::hypot(ax - bx, ay - by);
										ResidualSq(cdA.model, affW, s, &r2, &pm2);
										const double t2 = Threshold2At(floorAbsThr, f.rel, pm2);   // the layers' noise, not the bend's
										band += std::sqrt(t2);
										costW += s.w * ((r2 < t2) ? r2 : t2);
										const double ex = s.dx - lx, ey = s.dy - ly;
										const double rl2 = ex * ex + ey * ey;
										costL += s.w * ((rl2 < t2) ? rl2 : t2);
									}
									*depOut = dep;
									*bandOut = band;
									*costWOut = costW;
									*costLOut = costL;
									*sepOut = sep;
								};
								double depA = 0, bandA = 0, costWA = 0, costLA = 0, sepA = 0;
								double depB = 0, bandB = 0, costWB = 0, costLB = 0, sepB = 0;
								layerStats(la, sa, &depA, &bandA, &costWA, &costLA, &sepA);
								layerStats(lb, sb, &depB, &bandB, &costWB, &costLB, &sepB);
								const bool strongDep = !sa.empty() && !sb.empty() && depA > bandA && depB > bandB;
								// Triangle-inequality step-bend check (zero new constants):
								// When la and lb separate beyond 2 * band over their samples (no unbent rigid model can lie within
								// 1 band of both), an OLS linear ramp bridging a step of height H >= 2 * band has minimum L1 mean
								// departure >= 0.193 * H >= 0.386 * band > (1 / absThresholdSigmas) * band = 1 sigma on each layer
								// across all reachable split fractions (p in [0.25, 0.75] under kAmbiguousGate; 5/24 * H = 5/12 * band
								// at 50/50, 0.197 * H on the 45% side of 55/45), and higher residual cost than the two-layer split by
								// more than complexityPenaltyPerParam * ParamCount. True planar Homographies fail the cost check
								// (costW <= costSplit); one-motion parallax (< 2*band) fails the triangle-inequality separation check.
								const double costW = costWA + costWB;
								const double costSplit = costLA + costLB;
								const double tinyCost = (bandA + bandB) > 0.0 ? 1e-9 : 1.0;
								const double depFloor = 1.0 / std::max(1.0, c.absThresholdSigmas);
								const int extraSplitParams = std::max(ParamCount(splitTy),
									ParamCount(la.type) + ParamCount(lb.type) - ParamCount(cdA.model.type));
								const bool stepBend = !sa.empty() && !sb.empty()
									&& (sepA + sepB) > 2.0 * (bandA + bandB)
									&& depA > depFloor * bandA && depB > depFloor * bandB
									&& costWA > costLA && costWB > costLB
									&& (costW - costSplit) / std::max(costW, tinyCost) > c.complexityPenaltyPerParam * extraSplitParams;
								if (!(ok && distinct && (strongDep || stepBend)))
								{
									demote = false;   // round 5: not a bend (noise or parallax of one motion): leave record untouched
									resolveSplit = false;
								}
							}
							// C4-B2 fix: guard BOTH the coherent larger-layer choice AND the z >= layerSplitSigmas refit with
							// `if (resolveSplit)` so a rejected bendOnly (one-motion parallax) NEVER falls through and mutates the camera.
							if (resolveSplit)
							{
								const bool coherentLayers = ok && distinct && c.layerChoiceBySize && !c.twoLayer
									&& LayerCoherenceZ(f, lab, 0, F.m_scratchCellLab) >= c.layerSplitSigmas
									&& LayerCoherenceZ(f, lab, 1, F.m_scratchCellLab) >= c.layerSplitSigmas;
								// Round 5 + Mechanism 1B: require BOTH unweighted area |z| >= layerSplitSigmas AND Kish
								// trust-weighted |z_w| >= layerSplitSigmas with agreeing sign; when they disagree, abstain cleanly.
								if (coherentLayers && areaSig && trustSig)
								{
									const bool winnerLarger = na > nb;
									const std::vector<Sample>& own = winnerLarger ? sa : sb;
									const std::vector<Sample>& other = winnerLarger ? sb : sa;
									const double ownSigma = winnerLarger ? sigmaA : sigmaB;
									const double ownT = winnerLarger ? tA : tB;
									const double otherSigma = winnerLarger ? sigmaB : sigmaA;
									const double otherT = winnerLarger ? tB : tA;
									// Check for a genuine resolvable third competing motion outside {la, lb} before accepting.
									// Audit A-2: scan cands, bandCands (when !searchCompetitor && bendOnly cleared cands),
									// and IRLS-refined bestP (when haveBest) so a 3rd motion band is never missed.
									int thirdSup = 0;
									const int ownCount = static_cast<int>(own.size());
									const bool affA2 = AffineRow(la), affB2 = AffineRow(lb);
									auto evalThird = [&](const Params& cp)
									{
										const double dA = MaxCornerDifference(cp, la, f.pic) * f.diag;
										const double dB = MaxCornerDifference(cp, lb, f.pic) * f.diag;
										if (dA <= f.absThr || dB <= f.absThr)
											return;
										if (competitorSeparationPx > 0 && (dA <= competitorSeparationPx || dB <= competitorSeparationPx))
											return;
										int sup = 0, ov = 0;
										double dep3 = 0.0, band3 = 0.0;
										const bool cAff = AffineRow(cp);
										for (size_t i = 0; i < f.s.size(); ++i)
										{
											double r2, pm2;
											ResidualSq(cp, cAff, f.s[i], &r2, &pm2);
											const double t2 = Threshold2(f, pm2);
											if (r2 <= t2)
											{
												++sup;
												if (lab[i] >= 0)
													++ov;
												else
												{
													double cx, cy, ax, ay, bx, by;
													Disp(cp, cAff, f.s[i].x, f.s[i].y, &cx, &cy);
													Disp(la, affA2, f.s[i].x, f.s[i].y, &ax, &ay);
													Disp(lb, affB2, f.s[i].x, f.s[i].y, &bx, &by);
													dep3 += std::min(std::hypot(cx - ax, cy - ay), std::hypot(cx - bx, cy - by));
													band3 += std::sqrt(t2);
												}
											}
										}
										const int ex3 = sup - ov;
										if (sup > 0 && ov * 2 < sup && ex3 > 0 && dep3 > band3 && ex3 > thirdSup)
											thirdSup = ex3;
									};
									for (size_t k = 0; k < cands.size(); ++k)
										evalThird(cands[k]);
									for (size_t k = 0; k < bandCands.size(); ++k)
										evalThird(bandCands[k]);
									if (haveBest)
										evalThird(bestP);
									const double thirdRatio = ownCount > 0 ? static_cast<double>(thirdSup) / ownCount : 1.0;
									const double thirdAmb = 1.0 - RampMath::Clamp01<double>(thirdRatio / 0.5);
									// Audit HIGH #2 + HIGH #3 + Mechanism 3B: shared quadrant-capped fit + safe fallback + per-layer
									// threshold ladder step-down used symmetrically for both chosen camera layer and object layer.
									auto fitAndStepDown = [&](ModelType startTy, const std::vector<Sample>& set, double layerSig, double layerAbsT, Params& outModel) -> bool
									{
										static const ModelType kStepLadder[5] = {
											ModelType::Translation, ModelType::Rotation3D, ModelType::Similarity, ModelType::Affine, ModelType::Homography
										};
										ModelType ty = startTy;
										const int quads = CountQuadrants(set, c.quadrantMinShare);
										if (ty == ModelType::Homography && quads < 3)
											ty = ModelType::Affine;
										if (ty == ModelType::Affine && quads < 2)
											ty = ModelType::Similarity;
										if (ty == ModelType::Rotation3D && quads < 2)
											ty = ModelType::Translation;
										// Safe fallback down the ladder if a higher-DOF fit fails or is degenerate (HIGH #3).
										bool fitted = false;
										Params cur;
										int curIdx = static_cast<int>(ty) - static_cast<int>(ModelType::Translation);
										for (; curIdx >= 0; --curIdx)
										{
											const ModelType tryTy = kStepLadder[curIdx];
											if (tryTy == ModelType::Rotation3D && quads < 2)
												continue;
											if (static_cast<int>(set.size()) >= MinimalCount(tryTy)
												&& FitFieldWeighted(f, layerSig, tryTy, set.data(), static_cast<int>(set.size()), cur)
												&& !IsDegenerate(cur, f.pic))
											{
												cur.type = tryTy;
												fitted = true;
												break;
											}
										}
										if (!fitted)
											return false;
										if (cur.type > ModelType::Translation)
										{
											double tiny = 0.0;
											for (const Sample& s : set)
												tiny += s.w * (0.5 * layerSig) * (0.5 * layerSig);
											auto setCost = [&](const Params& p)
											{
												double cost = 0.0;
												const bool aff = AffineRow(p);
												for (const Sample& s : set)
												{
													double r2, pm2;
													ResidualSq(p, aff, s, &r2, &pm2);
													const double t2 = Threshold2At(layerAbsT, f.rel, pm2);
													cost += s.w * ((r2 < t2) ? r2 : t2);
												}
												return cost;
											};
											double curCost = setCost(cur);
											while (cur.type > ModelType::Translation)
											{
												const int idx = static_cast<int>(cur.type) - static_cast<int>(ModelType::Translation);
												ModelType lowerTy = kStepLadder[idx - 1];
												if (lowerTy == ModelType::Rotation3D && quads < 2)
													lowerTy = ModelType::Translation;
												if (static_cast<int>(set.size()) < MinimalCount(lowerTy))
													break;
												Params lowerModel;
												if (!FitFieldWeighted(f, layerSig, lowerTy, set.data(), static_cast<int>(set.size()), lowerModel)
													|| IsDegenerate(lowerModel, f.pic))
													break;
												lowerModel.type = lowerTy;
												const double lowerCost = setCost(lowerModel);
												const double extra = ParamCount(cur.type) - ParamCount(lowerTy);
												const double denom = std::max(curCost, tiny);
												if (lowerCost <= curCost
													|| (denom > 0.0 && (lowerCost - curCost) / denom <= c.complexityPenaltyPerParam * extra))
												{
													cur = lowerModel;
													curCost = lowerCost;
												}
												else
													break;
											}
										}
										outModel = cur;
										return true;
									};
									Params cam = winnerLarger ? la : lb;
									Params fittedCam;
									if (thirdAmb >= kAmbiguousGate && fitAndStepDown(cam.type, own, ownSigma, ownT, fittedCam))
									{
										cam = fittedCam;
										demote = false;
										splitCamera = cam;
										haveSplitCamera = true;
										sizeChoice = true;
										ambA = thirdAmb;
										// Mechanism 3B: adopt the winning camera layer's own validated noise scale so BuildCand,
										// FullFinalRefine, and Labels are strictly order-invariant regardless of which layer won RANSAC first.
										f.prec = ownSigma;
										f.absThr = c.absThresholdSigmas * ownSigma;
										sizeObj = winnerLarger ? lb : la;
										// The object is the samples that are the object's inliers and NOT the final camera's, both under the
										// floor threshold (the layers' own noise): the camera's samples inside a raised band must not pull the
										// object (a compromise between the layers). Iterated with FitWeighted until the floor-exclusive set
										// and object model agree, so count and centroid match the converged object layer.
										std::vector<Sample>& objSet = F.m_scratchSplitObj;
										const bool affCam = AffineRow(cam);
										auto collectFloorObj = [&](const Params& objModel)
										{
											objSet.clear();
											const bool affObj = AffineRow(objModel);
											for (const Sample& s : f.s)
											{
												double ro2, po2, rc2, pc2;
												ResidualSq(objModel, affObj, s, &ro2, &po2);
												ResidualSq(cam, affCam, s, &rc2, &pc2);
												if (ro2 <= Threshold2At(floorAbsThr, f.rel, po2)
													&& !(rc2 <= Threshold2At(floorAbsThr, f.rel, pc2)))
													objSet.push_back(s);
											}
										};
										collectFloorObj(sizeObj);
										const Params unflooredObj = sizeObj;
										ModelType objTy = sizeObj.type;
										const int objSetQuads = CountQuadrants(objSet, c.quadrantMinShare);
										if (objTy == ModelType::Homography && objSetQuads < 3)
											objTy = ModelType::Affine;
										if (objTy == ModelType::Affine && objSetQuads < 2)
											objTy = ModelType::Similarity;
										if (objTy == ModelType::Rotation3D && objSetQuads < 2)
											objTy = ModelType::Translation;
										bool objFloorOk = false;
										if (static_cast<int>(objSet.size()) >= MinimalCount(objTy))
										{
											const double objStopPx = 0.01 * floorPrec;
											for (int objPass = 0; objPass < std::max(1, irls); ++objPass)
											{
												Params fittedObj;
												if (static_cast<int>(objSet.size()) < MinimalCount(objTy)
													|| !FitFieldWeighted(f, floorPrec, objTy, objSet.data(), static_cast<int>(objSet.size()), fittedObj))
													break;
												fittedObj.type = objTy;
												if (IsDegenerate(fittedObj, f.pic))
													break;
												const bool objConv = MaxCornerDifference(fittedObj, sizeObj, f.pic) * f.diag <= objStopPx;
												sizeObj = fittedObj;
												objFloorOk = true;
												collectFloorObj(sizeObj);
												if (objConv)
													break;
											}
										}
										const std::vector<Sample>* objSamples = &objSet;
										if (!objFloorOk || static_cast<int>(objSet.size()) < MinimalCount(objTy))
										{
											// counted; shown in status ("object layer kept unfloored") via FitCounters::sizeObjFloorRefineSkipped
											++F.m_sizeObjFloorRefineSkipped;
											sizeObj = unflooredObj;
											objSamples = &other;
											Params fittedObj;
											if (fitAndStepDown(sizeObj.type, other, otherSigma, otherT, fittedObj))
												sizeObj = fittedObj;
										}
										else
										{
											// Audit HIGH #2: apply quadrant guard + ladder step-down to floored sizeObj.
											Params steppedObj;
											if (fitAndStepDown(sizeObj.type, objSet, floorPrec, floorAbsThr, steppedObj))
												sizeObj = steppedObj;
										}
										sizeObjCount = static_cast<int>(objSamples->size());
										double sw = 0;
										for (const Sample& s : *objSamples)
										{
											sw += s.w;
											sizeObjCx += s.w * s.x;
											sizeObjCy += s.w * s.y;
										}
										sizeObjCx = sw > 0 ? sizeObjCx / sw : 0.0;
										sizeObjCy = sw > 0 ? sizeObjCy / sw : 0.0;
									}
								}
								else if (coherentLayers && areaSig && !trustSig)
								{
									// Unweighted area and Kish trust-weighted support disagreed: abstain cleanly as Ambiguous (Rule 4).
									++F.m_layerTrustDisagreed;
								}
								else if (demote)
								{
									Params pub = cdA.model;
									if (ok && distinct && z >= c.layerSplitSigmas && !(zw >= c.layerSplitSigmas))
									{
										++F.m_layerTrustDisagreed;
									}
									else if (ok && distinct && z >= c.layerSplitSigmas && zw >= c.layerSplitSigmas
										&& Refine(f, sa, pub, std::max(1, irls), &F.m_scratchRefineBuf)
										&& !IsDegenerate(pub, f.pic))
									{
										demote = false;
										splitCamera = pub;
										haveSplitCamera = true;
									}
								}
							}
						}
						if (demote)
							ambA = std::min(ambA, xAmb);
					}
				}
			}
			if (haveSplitCamera)
				BuildCand(f, c, in, cellsTotal, splitCamera, cdA);

			CM_PROF_MARK(4);

			Cand* cam = &cdA;
			Cand cdB;
			double ambiguity = ambA;
			TlNext tl;
			uint8_t flags = 0;
			double layerRisk = 0;
			bool haveObj = false;
			ObjectModel objLayer;
			if (sizeChoice && !c.twoLayer)
			{
				tl.nextId = F.m_tl.nextId;
				SetObjectLayer(F.m_tl, in, f, sizeObj, sizeObjCount, sizeObjCx, sizeObjCy, objLayer, tl);
				haveObj = true;
			}
			if (c.twoLayer)
			{
				flags = 1;
				const TwoLayerState& st = F.m_tl;
				const double mRaw = (std::isfinite(in.pairSeconds) && in.pairSeconds > 0.0 && std::isfinite(c.layerSwapSeconds)) ? (c.layerSwapSeconds / in.pairSeconds) : 1.0;
				const int M = std::max(1, static_cast<int>(std::lround(std::min(mRaw, 1.0e6))));
				const int ringX = std::max(1, static_cast<int>(std::lround(c.borderRingFraction * (f.bx1 - f.bx0))));
				const int ringY = std::max(1, static_cast<int>(std::lround(c.borderRingFraction * (f.by1 - f.by0))));
				std::vector<uint8_t> ringMask(f.s.size(), 0);
				double allMass = 0, allRing = 0;
				for (size_t i = 0; i < f.s.size(); ++i)
				{
					const int b = f.blk[i];
					const int bx = b % f.gridW, by = b / f.gridW;
					const bool r = bx < f.bx0 + ringX || bx >= f.bx1 - ringX || by < f.by0 + ringY || by >= f.by1 - ringY;
					ringMask[i] = r ? 1 : 0;
					allMass += f.s[i].w;
					if (r)
						allRing += f.s[i].w;
				}
				const double allRingShare = allMass > 0 ? allRing / allMass : 0.0;

				// Continuity reference: the last usable camera layer, time-scaled to this pair.
				const bool haveRef = st.haveRef && st.refSeconds > 0;
				Params refScaled;
				double refMax = 0, floorPx = 0;
				if (haveRef)
				{
					refScaled = TimeScale(st.ref, in.pairSeconds / st.refSeconds, in.picture);
					const double hw = 0.5 * in.picture.Width(), hh = 0.5 * in.picture.Height();
					const double cxs[4] = { -hw, hw, hw, -hw }, cys[4] = { -hh, -hh, hh, hh };
					for (int k = 0; k < 4; ++k)
					{
						double dx, dy;
						Displacement(refScaled, cxs[k], cys[k], &dx, &dy);
						refMax = std::max(refMax, std::hypot(dx, dy));
					}
					double fl[4];
					TemporalFloor(f.prec, in.picture, in.pairSeconds, fl);
					floorPx = fl[2] * in.pairSeconds;   // reduces to f.prec, so tol = 5 * prec + 0.25 * refMax
				}

				struct Layer
				{
					bool present = false;
					Params p;
					int count = 0;
					double mass = 0, border = 1, share = 0, f = 1, a = 1, score = 0;
					const std::vector<uint8_t>* mask = nullptr;
				};
				Layer L[2];
				auto fillLayer = [&](Layer& Ly, const Params& p, const std::vector<uint8_t>& mask, int count)
				{
					Ly.present = true;
					Ly.p = p;
					Ly.count = count;
					Ly.mask = &mask;
					double mass = 0, ring = 0;
					for (size_t i = 0; i < f.s.size(); ++i)
						if (mask[i])
						{
							mass += f.s[i].w;
							if (ringMask[i])
								ring += f.s[i].w;
						}
					Ly.mass = mass;
					Ly.border = allRingShare > 0 ? (mass > 0 ? (ring / mass) / allRingShare : 0.0) : 1.0;
					Ly.share = f.trustSum > 0 ? RampMath::Clamp01<double>(mass / f.trustSum) : 0.0;
					if (haveRef)
					{
						const double d = MaxCornerDifference(p, refScaled, f.pic) * f.diag;
						const double tol = 4.0 * f.prec + 0.25 * refMax + floorPx;
						const double q = d / tol;
						Ly.f = std::max(c.continuityFloor, std::exp(-q * q));
						Ly.a = 1.0 - 0.5 * RampMath::Clamp01<double>(std::fabs(Ly.share - st.refShare) / std::max(st.refShare, 0.1));
					}
					Ly.score = Ly.count * Ly.f * (0.25 + 0.75 * RampMath::Clamp01<double>(Ly.border)) * Ly.a;
				};
				fillLayer(L[0], cdA.model, cdA.inl, cdA.inlierCount);
				std::vector<uint8_t> maskB;
				if (haveBest)
				{
					maskB.assign(f.s.size(), 0);
					int cntB = 0;
					const bool bAff = AffineRow(bestP);
					for (size_t i = 0; i < f.s.size(); ++i)
					{
						double r2, pm2;
						ResidualSq(bestP, bAff, f.s[i], &r2, &pm2);
						if (r2 <= Threshold2(f, pm2))
						{
							maskB[i] = 1;
							++cntB;
						}
					}
					if (cdA.inlierCount > 0 && cntB >= c.competitorMinRatio * cdA.inlierCount)
						fillLayer(L[1], bestP, maskB, cntB);
				}

				int ci = 0;
				bool held = false, swapped = false, riskSwap = false;
				int newHold = 0;
				if (L[1].present)
				{
					flags |= 2;
					const int win = L[1].score > L[0].score ? 1 : 0;
					const double ws = L[win].score, ls = L[1 - win].score;
					(void)ws; (void)ls;
					ci = win;
					if (haveRef && L[win].f < 0.5)
					{
						if (L[1 - win].f >= 0.5)
						{
							newHold = st.holdCount + 1;
							if (newHold >= M)
							{
								swapped = riskSwap = true;
								newHold = 0;
							}
							else
							{
								ci = 1 - win;
								held = true;
							}
						}
						else
							swapped = true;      // the reference layer is gone: a real change of camera motion, accepted at once
					}
				}
				if (ci == 1)
				{
					const ChosenModel chB = ChooseModel(f, c, bestP, false, maxModel, irls,
						&F.m_scratchRefineBuf, &F.m_scratchSplitA, &F.m_scratchZero, &F.m_bendStepRejected, &F.m_bendHingeRejected);
					if (chB.ok)
					{
						BuildCand(f, c, in, cellsTotal, chB.model, cdB);
						cam = &cdB;
						flags |= 4;
					}
					else
					{
						ci = 0;
						held = swapped = riskSwap = false;
						newHold = 0;
					}
				}
				// Ambiguity. Continuity may CHOOSE the layer but never makes the record confident: the score ratio is taken
				// without the continuity factor, and a record on layer A is never more lenient than the support-based value.
				if (L[1].present)
				{
					const double sa = L[0].count * (0.25 + 0.75 * RampMath::Clamp01<double>(L[0].border)) * L[0].a;
					const double sb = L[1].count * (0.25 + 0.75 * RampMath::Clamp01<double>(L[1].border)) * L[1].a;
					const double hi = std::max(sa, sb), lo = std::min(sa, sb);
					const double scoreAmb = hi > 0 ? 1.0 - RampMath::Clamp01<double>((lo / hi) / 0.5) : 0.0;
					ambiguity = ci == 1 ? scoreAmb : std::min(ambiguity, scoreAmb);
				}
				// ForegroundSuspect: the FINAL camera layer touches no border, explains < 3/4 of the vectors and has no agreeing reference.
				if (L[ci].border < c.borderVetoRatio && L[ci].share < 0.75 && !(haveRef && L[ci].f >= 0.8))
				{
					flags |= 8;
					ambiguity = std::min(ambiguity, 0.34 * RampMath::Clamp01<double>(L[ci].border / c.borderVetoRatio));
				}
				if (held)
					flags |= 16;
				if (swapped)
					flags |= 32;
				if (haveRef)
					flags |= 64;
				cam->sg.border = RampMath::Clamp01<double>(L[ci].border);
				cam->sg.continuity = haveRef ? L[ci].f : 0.5;

				int newSwapAge = -1;
				if (riskSwap)
					newSwapAge = 0;
				else if (st.swapAge >= 0 && st.swapAge + 1 < M)
					newSwapAge = st.swapAge + 1;
				if (newSwapAge >= 0)
					layerRisk = 1.0 - static_cast<double>(newSwapAge) / M;

				// The other layer (or the suspect single layer) is the object layer.
				const Layer* ob = L[1 - ci].present ? &L[1 - ci] : ((flags & 8) ? &L[0] : nullptr);
				tl.have = true;
				tl.swapped = swapped;
				tl.holdCount = newHold;
				tl.swapAge = newSwapAge;
				tl.camShare = cam->rawShare;
				tl.nextId = st.nextId;
				if (ob != nullptr)
				{
					haveObj = true;
					double sw = 0, mx = 0, my = 0;
					for (size_t i = 0; i < f.s.size(); ++i)
						if ((*ob->mask)[i])
						{
							sw += f.s[i].w;
							mx += f.s[i].w * f.s[i].x;
							my += f.s[i].w * f.s[i].y;
						}
					SetObjectLayer(st, in, f, ob->p, ob->count, sw > 0 ? mx / sw : 0.0, sw > 0 ? my / sw : 0.0, objLayer, tl);
				}
			}
			uint32_t fullCells = 0;
			if (in.fullFinalRefine)
				fullCells = FullFinalRefine(in, f, cam->model, irls, F.m_scratchFullAll, F.m_scratchRefineBuf);   // the chosen model over every native cell (owner)
			bool photoDisagreed = false;
			const Params vectorModel = cam->model;   // N1: the vector fit's model (after the full-resolution refine), before R3
			const Signals vectorSignals = cam->sg;
			const double vectorRawShare = cam->rawShare;
			const bool photoMoved = ApplyPhotometric(F, in, f, cam->model, &photoDisagreed);   // R3: after the full-resolution refine, before the signals are built
			if (fullCells > 0 || photoMoved)
			{
				// The refine moved the model: the inliers, the share and every signal Finish publishes are rebuilt on the refined model.
				// W23-NEON-H3: preserve two-layer border & continuity signals computed above (BuildCand resets Signals to 0.5).
				const double savedBorder = cam->sg.border;
				const double savedContinuity = cam->sg.continuity;
				const Params refined = cam->model;
				BuildCand(f, c, in, cellsTotal, refined, *cam);
				if (c.twoLayer)
				{
					cam->sg.border = savedBorder;
					cam->sg.continuity = savedContinuity;
				}
			}
			if (photoMoved)
			{
				// N1: the inlier share is a vector statistic too: the vector fit's (the labels and inliers stay on the refined model).
				cam->sg.inlierShare = vectorSignals.inlierShare;
				cam->rawShare = vectorRawShare;
			}
			Finish(F, in, c, f, temporalRead, *cam, ambiguity, rec, photoMoved ? &vectorModel : nullptr);
			rec.signals.waterExcludedShare = waterExcludedShare;
			rec.finalRefineCells = fullCells;
			if (c.twoLayer)
			{
				if (layerRisk > 0)
					rec.confidence *= 1.0 - 0.5 * layerRisk;
				if (rec.reason == Reason::Ok && rec.confidence < 0.5)
					rec.reason = Reason::LowConfidence;
				rec.layerFlags = flags;
				rec.layerRisk = layerRisk;
				rec.haveObjectLayer = haveObj;
				if (haveObj)
					rec.objectLayer = objLayer;
				if (tlOut != nullptr)
					*tlOut = tl;
			}
			else if (sizeChoice)
			{
				rec.haveObjectLayer = haveObj;
				if (haveObj)
					rec.objectLayer = objLayer;
				if (tlOut != nullptr)
					*tlOut = tl;
				rec.verdictFlags |= kVerdictLargerLayer;
			}

			CM_PROF_MARK(6);
			// SHOULD-2 (Gemini audit): the dynamic-texture / static-camera / photometric / water-support verdicts are known BEFORE
			// Labels and the object tracker run, so a demoted record stamps no Overlay and does not update the tracker's history.
			if (precOut != nullptr)
				*precOut = f.prec;   // the FINAL precision (quantum floor, raised noise scale): the detectors and the temporal floor use it
			bool demoted = false;
			// CE-WATER-C3: pixel-domain photometric brightness-constancy or > 3-sigma geometric disagreement demotes cleanly.
			if (photoDisagreed && rec.valid && (rec.reason == Reason::Ok || rec.reason == Reason::LowConfidence))
			{
				rec.reason = Reason::Ambiguous;
				rec.verdictFlags |= kVerdictPhotometricDisagreement;
				rec.confidence *= 0.495;   // below 0.5 for any logistic confidence <= 1
				demoted = true;
			}
			// CE-WATER-C1 mandatory remaining-rigid-support guard (Rule 1 — derived strictly from existing contract constants):
			// When > 1/4 (1 quadrant, supportGuardMinWaterShare) of trusted blocks were excluded as water, verify the remaining
			// rigid inliers satisfy all three global-support invariants:
			//  1. rigidQuadrants >= 2 (each >= Config::quadrantMinShare): a true shoreline/bridge spans >= 2 quadrants, while an
			//     isolated 1-quadrant rigid patch cannot anchor a global model;
			//  2. borderSupport >= Config::borderVetoRatio (0.35 of pre-water border-ring mass): rejects centered moving ships
			//     surrounded by water (e.g. 70% water + 30% centered ship);
			//  3. preWaterInlierShare >= Config::inlierShareLo (0.25 of pre-water stratified trusted picture mass): matches the
			//     fitter's minimum trusted-share contract and rejects small moving boats even on a border (e.g. 80% water + 15%
			//     boat -> 0.15 < 0.25 demoted; 60% water + 40% horizontal shoreline -> 2Q, border >= 0.35, 0.40 >= 0.25 recovered).
			if (c.waterBlockExclude && waterExcludedShare > c.waterExcludeCfg.supportGuardMinWaterShare
				&& rec.valid && (rec.reason == Reason::Ok || rec.reason == Reason::LowConfidence))
			{
				const int ringX = std::max(1, static_cast<int>(std::lround(c.borderRingFraction * (f.bx1 - f.bx0))));
				const int ringY = std::max(1, static_cast<int>(std::lround(c.borderRingFraction * (f.by1 - f.by0))));
				double qMass[4] = { 0.0, 0.0, 0.0, 0.0 }, inlMass = 0.0, inlRingMass = 0.0;
				int inlCount = 0;
				bool touchL = false, touchR = false, touchT = false, touchB = false;
				for (size_t i = 0; i < f.s.size(); ++i)
				{
					if (!cam->inl[i])
						continue;
					const double w = f.s[i].w;
					qMass[Quadrant(f.s[i].x, f.s[i].y)] += w;
					inlMass += w;
					++inlCount;
					const int b = f.blk[i];
					const int bx = b % f.gridW, by = b / f.gridW;
					const bool onL = bx < f.bx0 + ringX;
					const bool onR = bx >= f.bx1 - ringX;
					const bool onT = by < f.by0 + ringY;
					const bool onB = by >= f.by1 - ringY;
					if (onL) touchL = true;
					if (onR) touchR = true;
					if (onT) touchT = true;
					if (onB) touchB = true;
					if (bx >= f.bx0 && bx < f.bx1 && by >= f.by0 && by < f.by1 && (onL || onR || onT || onB))
						inlRingMass += w;
				}
				int rigidQuadrants = 0;
				for (int q = 0; q < 4; ++q)
					if (inlMass > 0.0 && qMass[q] / inlMass >= c.quadrantMinShare)
						++rigidQuadrants;
				const double sig = std::max(1.0, c.absThresholdSigmas);
				const double minMajorVar = 1.0 / (3.0 * sig * sig);
				const double postWaterInlierShare = f.trustSum > 0.0 ? (inlMass / f.trustSum) : 0.0;
				const double preWaterInlierShare = f.preWaterTrustedMass > 0.0 ? (inlMass / f.preWaterTrustedMass) : postWaterInlierShare;
				const int minStatInliers = std::max(1, MinimalCount(rec.params.type)) * static_cast<int>(std::lround(sig * sig));
				const bool oppositeBorderSpan = (touchL && touchR) || (touchT && touchB);
				const bool borderSupportOk = !(f.preWaterRingMass > 0.0) || (inlRingMass >= c.borderVetoRatio * f.preWaterRingMass);
				const SpatialSpread inlSpread = ComputeSpatialSpread(f.s, f.pic, &cam->inl);
				if (rigidQuadrants < 2 || !oppositeBorderSpan || !borderSupportOk || postWaterInlierShare < (2.0 * c.inlierShareLo)
					|| (f.preWaterTrustedMass > 0.0 && preWaterInlierShare < (0.5 * c.inlierShareLo))
					|| inlCount < minStatInliers || inlSpread.lambdaMax < minMajorVar)
				{
					rec.reason = Reason::Ambiguous;
					rec.verdictFlags |= kVerdictDynamicTexture;
					rec.confidence *= 0.495;   // below 0.5 for any logistic confidence <= 1
					demoted = true;
				}
			}
			if (detect && ApplyDetectors(F, in, rec, f.prec))
				demoted = true;
			Labels(F, in, f, rec, seed, runObjects && !demoted);
			CM_PROF_MARK(7);
			return rec;
		}

		// The dynamic-texture and static-camera detectors on the finished record (moved ahead of Labels). Returns true when either demoted the
		// record. Not evaluated for an invalid record or once the deadline passed (Fitter::Fit then drops the record and resets the history).
		static bool ApplyDetectors(Fitter& F, const PairInput& in, CameraMotion& fit, double resolvedPrecPx)
		{
			const Config& c = F.m_config;
			bool demoted = false;
			if (!fit.valid || DeadlinePassed(c, in))
				return false;
			if (c.dynTexture)
			{
				const DynTextureResult dt = DetectDynamicTexture(c.dynTextureCfg, in, fit.params, F.m_dyn, resolvedPrecPx);
				fit.signals.dynShare = dt.share;
				fit.signals.dynTemporal = dt.temporal;
				fit.signals.dynSpatial = dt.spatial;
				fit.signals.dynField = dt.field;
				fit.signals.dynCurvature = dt.spatialCurvature;
				fit.signals.dynRhoTemp = dt.rhoTemp;
				if (dt.detected && (fit.reason == Reason::Ok || fit.reason == Reason::LowConfidence))
				{
					fit.reason = Reason::Ambiguous;
					fit.verdictFlags |= kVerdictDynamicTexture;
					fit.confidence *= 0.495;   // below 0.5 for any logistic confidence <= 1
					demoted = true;
				}
			}
			if (c.staticCamera)
			{
				const StaticCameraResult sc = EvaluateStaticCamera(c.staticCfg, in, fit.params, resolvedPrecPx);
				fit.signals.staticRing = sc.staticShare;
				fit.signals.staticFit = sc.fitShare;
				// Only a record a consumer could use is judged: demote, never promote.
				if (sc.detected && (fit.reason == Reason::Ok || fit.reason == Reason::LowConfidence))
				{
					fit.reason = Reason::Ambiguous;
					fit.verdictFlags |= kVerdictStaticCamera;
					fit.confidence *= 0.495;
					demoted = true;
				}
			}
			return demoted;
		}

		static void Labels(Fitter& F, const PairInput& in, const Field& f, CameraMotion& rec, uint64_t seed, bool runObjects)
		{
			const Config& c = F.m_config;
			const int gw = in.gridW, gh = in.gridH;
			const size_t nb = static_cast<size_t>(gw) * static_cast<size_t>(gh);
			// A pooled buffer is reused only when the pool holds the sole reference (no record, consumer or
			// copy still points at it; nothing takes weak references). The acquire fence orders our writes
			// after the last holder's reads. Every element below is overwritten.
			std::shared_ptr<BlockData> bd;
			for (size_t i = 0; i < F.m_blockPool.size(); ++i)
				if (F.m_blockPool[i].use_count() == 1)
				{
					std::atomic_thread_fence(std::memory_order_acquire);
					bd = F.m_blockPool[i];
					break;
				}
			if (!bd)
			{
				bd = std::make_shared<BlockData>();
				const size_t kPool = 4;
				if (F.m_blockPool.size() < kPool)
					F.m_blockPool.push_back(bd);
			}
			bd->gridW = gw;
			bd->gridH = gh;
			bd->blockSize = in.blockSize;
			if (!c.cpuLabels && !c.objects)
			{
				// The GPU label pass produces label / residual / model / tiny; the arrays stay empty (size 0), which
				// the accessor and the search hints treat as "no model for this block" (today's behaviour).
				bd->label.clear();
				bd->resX.clear();
				bd->resY.clear();
				bd->modelX.clear();
				bd->modelY.clear();
				bd->objectId.clear();
				bd->tinyMover.clear();
				bd->excluded = f.excluded;
				bd->absThresholdPx = static_cast<float>(f.absThr);
				bd->relThreshold = static_cast<float>(f.rel);
				rec.absThresholdPx = f.absThr;
				rec.labelsOnGpu = true;
				rec.blocks = bd;
				rec.blockGridW = bd->gridW;
				rec.blockGridH = bd->gridH;
				return;
			}
			bd->label.resize(nb);                   // all written by labelRow
			bd->resX.resize(nb);                    // resX/resY/modelX/modelY/tinyMover: all written below
			bd->resY.resize(nb);
			bd->modelX.resize(nb);
			bd->modelY.resize(nb);
			bd->objectId.assign(nb, 0);
			bd->tinyMover.resize(nb);
			bd->excluded = f.excluded;
			bd->absThresholdPx = static_cast<float>(f.absThr);
			bd->relThreshold = static_cast<float>(f.rel);
			rec.absThresholdPx = f.absThr;

			// One pass over the blocks computes the model, residual and label of every block. The zero-motion
			// cluster test (Overlay, which takes precedence over every other label) needs the neighbours'
			// candidacy, so candidates are listed and resolved after the pass; a candidate that is not an
			// overlay keeps the label the pass gave it. All distance tests use squares.
			std::vector<uint8_t>& zeroCand = F.m_scratchZero;
			zeroCand.assign(nb, 0);
			std::vector<int> zeroList;
			const bool confident = rec.confidence >= 0.5;
			const double absThr2 = f.absThr * f.absThr, rel2 = f.rel * f.rel;
			const Params& P = rec.params;
			const bool persp = !AffineRow(P);
			const double bs = in.blockSize;
			const double cx0 = 0.5 * bs - in.picture.CentreX(), cy0 = 0.5 * bs - in.picture.CentreY();

			// Raw pointers hoisted out of the loop: byte stores would otherwise force the compiler to reload
			// every vector's data pointer after each label write (uint8_t aliases everything).
			uint8_t* const lab = bd->label.data();
			uint8_t* const tiny = bd->tinyMover.data();
			float* const resX = bd->resX.data();
			float* const resY = bd->resY.data();
			float* const modX = bd->modelX.data();
			float* const modY = bd->modelY.data();
			uint8_t* const zc = zeroCand.data();
			const uint8_t* const excl = f.excluded.data();
			const float* const fx = in.fwdX;
			const float* const fy = in.fwdY;
			const float* const ft = in.fwdTrust;
			const float* const pres = in.pixelResidual;
			const float* const tex = in.texture;
			const double pixMin = c.pixelResidualMinShare, flat = c.flatTexture;
			const size_t gws = static_cast<size_t>(gw);

			for (int by = 0; by < gh; ++by)
			{
				const size_t row = static_cast<size_t>(by) * gws;
				// Row start: numerators u, v and denominator w of the model at the first block centre; the
				// per-block step along the row is constant (no perspective row) or applied to the numerators
				// and the denominator (perspective: one division per block).
				const double y = cy0 + by * bs;
				double x = cx0;
				double u = P.h[0] * x + P.h[1] * y + P.h[2];
				double v = P.h[3] * x + P.h[4] * y + P.h[5];
				double w = P.h[6] * x + P.h[7] * y + P.h[8];
				const double du = P.h[0] * bs, dv = P.h[3] * bs, dw = P.h[6] * bs;
				for (int bx = 0; bx < gw; ++bx, x += bs, u += du, v += dv, w += dw)
				{
					const size_t b = row + static_cast<size_t>(bx);
					double dx, dy;
					if (persp)
					{
						const double iw = (w != 0.0) ? 1.0 / w : 0.0;
						dx = u * iw - x;
						dy = v * iw - y;
					}
					else
					{
						dx = u - x;
						dy = v - y;
					}
					if (!IsFiniteBits(dx) || !IsFiniteBits(dy))
						dx = dy = 0;
					const float mxf = static_cast<float>(dx), myf = static_cast<float>(dy);
					modX[b] = mxf;
					modY[b] = myf;
					const double mm2 = dx * dx + dy * dy;
					const double thr2 = std::max(absThr2, rel2 * mm2);
					const float vx = fx[b], vy = fy[b], vt = ft[b];
					const bool ex = excl[b] != 0;
					const bool tr = !ex && vt > 0.0f && FiniteF(vt) && FiniteF(vx) && FiniteF(vy);
					float rxf = 0.0f, ryf = 0.0f;
					if (tr)
					{
						rxf = static_cast<float>(vx - dx);
						ryf = static_cast<float>(vy - dy);
						const double vm2 = static_cast<double>(vx) * vx + static_cast<double>(vy) * vy;
						if (confident && vm2 <= absThr2 && mm2 > thr2)
						{
							zc[b] = 1;
							zeroList.push_back(static_cast<int>(b));
						}
					}
					resX[b] = rxf;
					resY[b] = ryf;

					uint8_t l, t = 0;
					if (ex)
						l = static_cast<uint8_t>(Label::Overlay);
					else if (pres != nullptr && FiniteF(pres[b]) && pres[b] >= pixMin)
					{
						l = static_cast<uint8_t>(Label::Object);
						t = 1;
					}
					else if (tr)
					{
						const double rx = rxf, ry = ryf;
						l = static_cast<uint8_t>(rx * rx + ry * ry <= thr2 ? Label::Camera : Label::Object);
					}
					else
					{
						bool cam = tex != nullptr && FiniteF(tex[b]) && tex[b] <= flat;
						if (!cam && FiniteF(vx) && FiniteF(vy))
						{
							const double rx = vx - mxf, ry = vy - myf;
							cam = rx * rx + ry * ry <= thr2;
						}
						l = static_cast<uint8_t>(cam ? Label::Camera : Label::Unknown);
					}
					lab[b] = l;
					tiny[b] = t;
				}
			}
			// Zero-motion clusters (static logos): 4-neighbour candidates; raster order, decisions read only zc.
			for (size_t k = 0; k < zeroList.size(); ++k)
			{
				const size_t b = static_cast<size_t>(zeroList[k]);
				const int bx = static_cast<int>(b % gws), by = static_cast<int>(b / gws);
				int nbrs = 0;
				if (bx > 0 && zc[b - 1]) ++nbrs;
				if (bx + 1 < gw && zc[b + 1]) ++nbrs;
				if (by > 0 && zc[b - gws]) ++nbrs;
				if (by + 1 < gh && zc[b + gws]) ++nbrs;
				if (nbrs >= c.overlayZeroClusterMin)
				{
					lab[b] = static_cast<uint8_t>(Label::Overlay);
					tiny[b] = 0;
				}
			}

			if (c.objects && runObjects)
			{
				ObjectConfig oc;
				oc.maxObjects = c.maxObjects;
				oc.objectMinShare = c.objectMinShare;
				oc.complexityPenaltyPerParam = c.complexityPenaltyPerParam;
				oc.relThreshold = c.relThreshold;
				oc.absThresholdSigmas = c.absThresholdSigmas;
				ObjectInput oi;
				oi.gridW = gw;
				oi.gridH = gh;
				oi.blockSize = in.blockSize;
				oi.picture = in.picture;
				oi.fwdX = in.fwdX;
				oi.fwdY = in.fwdY;
				oi.trust = in.fwdTrust;
				oi.label = bd->label.data();
				oi.precisionPx = f.prec;
				oi.seed = seed;
				rec.objects = F.m_objects.Update(oi, oc, bd->objectId);
				if (bd->objectId.size() != nb)
					bd->objectId.assign(nb, 0);
			}
			rec.blocks = bd;
			rec.blockGridW = bd->gridW;
			rec.blockGridH = bd->gridH;
		}

		// AUD03-P1-14: Synthesize complete CPU BlockData for FlashBridged and PostCutSeeded records so consumers and
		// GPU label upload always have valid picture-centred model vectors and labels without comparing against cross-cut/flash flow.
		static void BuildSyntheticModelBlocks(Fitter& F, const PairInput& in, CameraMotion& rec,
			const CameraMotion* seed, const PairInput* nextIn, double dtRatio)
		{
			if (in.gridW <= 0 || in.gridH <= 0 || !(in.blockSize > 0.0))
				return;
			const size_t n = static_cast<size_t>(in.gridW) * static_cast<size_t>(in.gridH);
			std::shared_ptr<BlockData> bd;
			for (size_t i = 0; i < F.m_blockPool.size(); ++i)
				if (F.m_blockPool[i].use_count() == 1)
				{
					std::atomic_thread_fence(std::memory_order_acquire);
					bd = F.m_blockPool[i];
					break;
				}
			if (!bd)
			{
				bd = std::make_shared<BlockData>();
				const size_t kPool = 4;
				if (F.m_blockPool.size() < kPool)
					F.m_blockPool.push_back(bd);
			}
			const double absThr = rec.absThresholdPx > 0.0 ? rec.absThresholdPx : 0.75;
			const double relThr = F.m_config.relThreshold;
			const double absThr2 = absThr * absThr;
			const double rel2 = relThr * relThr;
			bd->gridW = in.gridW;
			bd->gridH = in.gridH;
			bd->blockSize = in.blockSize;
			bd->absThresholdPx = static_cast<float>(absThr);
			bd->relThreshold = static_cast<float>(relThr);
			bd->label.assign(n, static_cast<uint8_t>(Label::Camera));
			bd->excluded.assign(n, 0);
			bd->modelX.assign(n, 0.0f);
			bd->modelY.assign(n, 0.0f);
			bd->resX.assign(n, 0.0f);
			bd->resY.assign(n, 0.0f);
			bd->objectId.assign(n, 0);
			bd->tinyMover.assign(n, 0);

			const bool seedSameGrid = seed != nullptr && seed->blocks != nullptr &&
				seed->blocks->gridW == in.gridW && seed->blocks->gridH == in.gridH && seed->picture == in.picture;
			const bool seedHasLabels = seedSameGrid && seed->blocks->label.size() == n;
			const bool nextSameGrid = nextIn != nullptr && nextIn->gridW == in.gridW && nextIn->gridH == in.gridH &&
				nextIn->picture == in.picture && nextIn->fwdX != nullptr && nextIn->fwdY != nullptr && nextIn->fwdTrust != nullptr;
			if (seed != nullptr && !seedSameGrid)
				rec.objects.clear();

			for (int by = 0; by < in.gridH; ++by)
			{
				for (int bx = 0; bx < in.gridW; ++bx)
				{
					const size_t idx = static_cast<size_t>(by) * static_cast<size_t>(in.gridW) + static_cast<size_t>(bx);
					const double px = (bx + 0.5) * in.blockSize;
					const double py = (by + 0.5) * in.blockSize;
					const bool bar = !in.picture.Empty() &&
						(px < in.picture.left || px >= in.picture.right || py < in.picture.top || py >= in.picture.bottom);
					const bool tg = (in.textGuard != nullptr && in.textGuard[idx] != 0);
					if (bar || tg)
					{
						bd->excluded[idx] = 1;
						bd->label[idx] = static_cast<uint8_t>(Label::Overlay);
						continue;
					}
					double x = 0.0, y = 0.0, dx = 0.0, dy = 0.0;
					BlockCentre(bx, by, in.blockSize, in.picture, &x, &y);
					Displacement(rec.params, x, y, &dx, &dy);
					if (!IsFiniteBits(dx) || !IsFiniteBits(dy))
						dx = dy = 0.0;
					bd->modelX[idx] = static_cast<float>(dx);
					bd->modelY[idx] = static_cast<float>(dy);
					if (seed == nullptr)
					{
						bd->label[idx] = static_cast<uint8_t>(Label::Camera);
					}
					else if (seedHasLabels)
					{
						bd->label[idx] = seed->blocks->label[idx];
						if (seed->blocks->resX.size() == n && seed->blocks->resY.size() == n)
						{
							bd->resX[idx] = static_cast<float>(seed->blocks->resX[idx] * dtRatio);
							bd->resY[idx] = static_cast<float>(seed->blocks->resY[idx] * dtRatio);
						}
						if (seed->blocks->objectId.size() == n)
							bd->objectId[idx] = seed->blocks->objectId[idx];
						if (seed->blocks->tinyMover.size() == n)
							bd->tinyMover[idx] = seed->blocks->tinyMover[idx];
					}
					else if (nextSameGrid)
					{
						const float vx = nextIn->fwdX[idx], vy = nextIn->fwdY[idx], vt = nextIn->fwdTrust[idx];
						if (vt > 0.0f && FiniteF(vt) && FiniteF(vx) && FiniteF(vy))
						{
							const double svx = static_cast<double>(vx) * dtRatio;
							const double svy = static_cast<double>(vy) * dtRatio;
							const double rx = svx - dx, ry = svy - dy;
							bd->resX[idx] = static_cast<float>(rx);
							bd->resY[idx] = static_cast<float>(ry);
							const double thr2 = std::max(absThr2, rel2 * (dx * dx + dy * dy));
							bd->label[idx] = static_cast<uint8_t>((rx * rx + ry * ry <= thr2) ? Label::Camera : Label::Object);
						}
						else
						{
							bd->label[idx] = static_cast<uint8_t>(Label::Camera);
						}
					}
					else
					{
						bd->label[idx] = static_cast<uint8_t>(Label::Camera);
					}
				}
			}
			rec.blocks = bd;
			rec.blockGridW = in.gridW;
			rec.blockGridH = in.gridH;
			rec.labelsOnGpu = false;
		}
	};

	Fitter::Fitter(const Config& config) : m_config(config) {}

	void Fitter::Reset()
	{
		m_previous = CameraMotion();
		m_havePrevious = false;
		m_temporal.Reset();
		m_objects.Reset();
		m_resyncGeneration = 0;
		m_rebaseGeneration = 0;
		m_haveGenerations = false;
		m_seedPending = false;
		m_tl = TwoLayerState();
		m_haveConsistencyRates = false;
		m_consistencySeq = 0;
		m_dyn.Reset();
		m_waterPrev.Reset();
	}

	CameraMotion Fitter::Fit(const PairInput& in)
	{
		const int64_t t0 = m_config.clock ? m_config.clock() : 0;
		CameraMotion rec;
		Impl::FillIdentity(rec, in);
		auto finish = [&](CameraMotion& r)
		{
			r.costMicros = m_config.clock ? (m_config.clock() - t0) : 0;
		};
		try
		{
			if (!std::isfinite(in.pairSeconds) || !(in.pairSeconds > 0.0) || in.gridW <= 0 || in.gridH <= 0 || in.picture.Empty() || !std::isfinite(in.blockSize) || !(in.blockSize > 0.0)
				|| in.fwdX == nullptr || in.fwdY == nullptr || in.fwdTrust == nullptr)
			{
				rec.valid = false;
				rec.reason = Reason::NoInput;
				finish(rec);
				return rec;
			}

			double floorBuf[4];
			auto updateFloor = [&](const PairInput& p, double resolvedPrecPx) -> const double*
			{
				if (!m_config.temporalNoiseFloor)
					return nullptr;
				const double prec = resolvedPrecPx > 0 ? resolvedPrecPx : PairPrecision(p);   // SHOULD-1: the final f.prec of the fit
				TemporalFloor(prec, p.picture, p.pairSeconds, floorBuf);
				return floorBuf;
			};

			bool genReset = false;
			if (m_haveGenerations && (in.resyncGeneration != m_resyncGeneration || in.rebaseGeneration != m_rebaseGeneration))
			{
				Reset();
				genReset = true;
			}
			m_resyncGeneration = in.resyncGeneration;
			m_rebaseGeneration = in.rebaseGeneration;
			m_haveGenerations = true;

			if (in.cut)
			{
				m_havePrevious = false;
				m_previous = CameraMotion();
				m_temporal.Reset();
				m_waterPrev.Reset();
				if (m_config.objects)
					m_objects.Reset();
				m_seedPending = false;
				m_tl = TwoLayerState();     // before the post-cut seed Run, which reads it
				m_dyn.Reset();
				rec.valid = false;
				rec.reason = Reason::Cut;
				rec.confidence = 0;
				if (in.next != nullptr)
				{
					double seedPrec = 0;
					const bool runDetect = m_config.dynTexture || m_config.staticCamera;
					CameraMotion seed = Impl::Run(*this, *in.next, nullptr, false, m_config.objects, false, nullptr, runDetect, &seedPrec);
					m_dyn.Reset();   // look-ahead peek on in.next must not seed the real next pair's detector history with itself
					m_waterPrev.Reset();
					if (seed.valid && ReasonUsable(seed.reason))   // GEM-131: a seed fit that is itself unusable (Ambiguous, ...) seeds nothing
					{
						rec.valid = true;
						rec.seededFromNext = true;
						rec.reason = Reason::PostCutSeeded;
						const double dtRatio = (std::isfinite(in.next->pairSeconds) && in.next->pairSeconds > 0.0 && std::isfinite(in.pairSeconds) && in.pairSeconds > 0.0)
							? (in.pairSeconds / in.next->pairSeconds) : 1.0;
						rec.params = seed.params;
						if (in.next->pairSeconds != in.pairSeconds && std::isfinite(in.next->pairSeconds) && in.next->pairSeconds > 0.0)
							rec.params = TimeScale(seed.params, dtRatio, in.picture);
						rec.rates = seed.rates;
						rec.confidence = seed.confidence;
						rec.signals = seed.signals;
						rec.samples = seed.samples;
						rec.hypotheses = seed.hypotheses;
						rec.objects = seed.objects;
						rec.absThresholdPx = seed.absThresholdPx;   // W23-NEON-M2: preserve R2F threshold across CRD2 POD serialization
						Impl::BuildSyntheticModelBlocks(*this, in, rec, &seed, in.next, dtRatio);
						m_previous = rec;
						m_havePrevious = true;
						m_temporal.Update(in.next->pairSeconds, HistoryRates(seed), updateFloor(*in.next, seedPrec));
						m_seedPending = true;
					}
					else if (seed.verdictFlags != 0)
					{
						rec.verdictFlags = seed.verdictFlags;   // keep detector refusal cause visible (Rule 4)
						rec.signals = seed.signals;
					}
				}
				finish(rec);
				return rec;
			}

			if (in.flash)
			{
				m_dyn.Reset();   // the pair after a flash has a different intensity field
				m_waterPrev.Reset();
				rec.valid = false;
				rec.reason = Reason::Flash;
				rec.confidence = 0;
				if (in.next != nullptr && m_havePrevious && m_previous.valid && ReasonUsable(m_previous.reason)
					&& std::isfinite(m_previous.pairSeconds) && m_previous.pairSeconds > 0.0 && std::isfinite(in.next->pairSeconds) && in.next->pairSeconds > 0.0)
				{
					const Params pre = TimeScale(m_previous.params, in.pairSeconds / m_previous.pairSeconds, in.picture);
					const Params preForNext = TimeScale(m_previous.params, in.next->pairSeconds / m_previous.pairSeconds, in.next->picture);
					const bool runDetect = m_config.dynTexture || m_config.staticCamera;
					CameraMotion nx = Impl::Run(*this, *in.next, &preForNext, false, false, false, nullptr, runDetect);
					m_dyn.Reset();   // look-ahead peek on in.next must not seed the real next pair's detector history with itself
					m_waterPrev.Reset();
					if (nx.valid && ReasonUsable(nx.reason))   // GEM-131: the same verdict gate for the flash bridge
					{
						const Params nextP = TimeScale(nx.params, in.pairSeconds / in.next->pairSeconds, in.picture);
						const double hw = 0.5 * in.picture.Width(), hh = 0.5 * in.picture.Height();
						const double cxs[4] = { -hw, hw, hw, -hw }, cys[4] = { -hh, -hh, hh, hh };
						Sample s[4];
						for (int i = 0; i < 4; ++i)
						{
							double ax, ay, bx, by;
							Displacement(pre, cxs[i], cys[i], &ax, &ay);
							Displacement(nextP, cxs[i], cys[i], &bx, &by);
							s[i].x = cxs[i];
							s[i].y = cys[i];
							s[i].dx = 0.5 * (ax + bx);
							s[i].dy = 0.5 * (ay + by);
							s[i].w = 1;
						}
						const ModelType ty = PromoteComposedModelType(pre.type, nextP.type);
						Params br;
						bool ok = ty != ModelType::None && FitWeighted(ty, s, 4, 0.5 * std::sqrt(4 * hw * hw + 4 * hh * hh), br);
						if (!ok && ty == ModelType::Homography) ok = SolveMinimal(ModelType::Homography, s, 4, br);
						br.type = ty;
						if (ok && !IsDegenerate(br, in.picture))
						{
							rec.valid = true;
							rec.bridged = true;
							rec.reason = Reason::FlashBridged;
							rec.params = br;
							SimilarityRates rr;
							if (ToSimilarity(br, in.picture, in.pairSeconds, rr))
								rec.rates = rr;
							rec.confidence = std::min(m_previous.confidence, nx.confidence);
							rec.signals = nx.signals;
							rec.samples = nx.samples;
							rec.hypotheses = nx.hypotheses;
							rec.absThresholdPx = (std::max)(m_previous.absThresholdPx, nx.absThresholdPx);   // W23-NEON-M2
							Impl::BuildSyntheticModelBlocks(*this, in, rec, nullptr, nullptr, 1.0);
						}
					}
					else if (nx.verdictFlags != 0)
					{
						rec.verdictFlags = nx.verdictFlags;   // keep detector refusal cause visible (Rule 4)
						rec.signals = nx.signals;
					}
				}
				finish(rec);
				return rec;
			}

			Params h0;
			const Params* h0p = nullptr;
			if (m_havePrevious && m_previous.valid && ReasonUsable(m_previous.reason)
				&& std::isfinite(m_previous.pairSeconds) && m_previous.pairSeconds > 0.0 && m_previous.picture == in.picture
				&& m_previous.params.type != ModelType::None
				&& (m_previous.verdictFlags & kVerdictAnyDemotion) == 0)   // NIT-1: any unusable or demoted record seeds nothing (no h0, no early exit)
			{
				h0 = TimeScale(m_previous.params, in.pairSeconds / m_previous.pairSeconds, in.picture);
				h0.type = m_previous.params.type;
				h0p = &h0;
			}
			TlNext tlNext;
			double fitPrec = 0;
			CameraMotion fit = Impl::Run(*this, in, h0p, true, m_config.objects, genReset, &tlNext, m_config.dynTexture || m_config.staticCamera, &fitPrec);
			if (fit.valid && Impl::DeadlinePassed(m_config, in))
			{
				// The consumers' slot has passed: no model for this frame (visible fallback); state is not updated.
				fit.valid = false;
				fit.confidence = 0;
				fit.reason = Reason::DeadlineMissed;
				fit.verdictFlags &= static_cast<uint8_t>(~kVerdictAnyDemotion);   // a verdict reached before the clock ran out
			}
			if (m_config.dynTexture && !fit.valid)
				m_dyn.Reset();   // an invalid pair breaks the sequence: the next pair has no previous residual field to compare against
			if (m_config.waterBlockExclude)
				RecordRawFieldForWaterExclusion(in, m_waterPrev);
			if (fit.valid)
			{
				m_previous = fit;
				m_havePrevious = true;
				m_seedPending = false;
				if (ReasonUsable(fit.reason) && (fit.verdictFlags & kVerdictAnyDemotion) == 0)
					m_temporal.Update(in.pairSeconds, HistoryRates(fit), updateFloor(in, fitPrec));   // an unusable or demoted fit never feeds the camera prediction
			}
			if (m_config.twoLayer)
				Impl::ApplyTl(*this, in, fit, tlNext);
			else if (fit.valid && tlNext.haveObj)
			{
				m_tl.haveObj = true;
				m_tl.obj = tlNext.obj;
				m_tl.objSeconds = in.pairSeconds;
				m_tl.objId = tlNext.objId;
				m_tl.nextId = tlNext.nextId;
			}
			else
				m_tl.haveObj = false;
			fit.inFade = in.fade;
			finish(fit);
			return fit;
		}
		catch (const std::exception& e)
		{
			static std::atomic<uint64_t> s_fitFaults(0);
			const uint64_t n = s_fitFaults.fetch_add(1u, std::memory_order_relaxed) + 1u;
			if (n <= 3u || (n & 255u) == 0u)
			{
				try
				{
					DebugLog::Log("GlobalModelFit: internal exception (fault_count=%llu): %s",
						static_cast<unsigned long long>(n),
						e.what() ? e.what() : "unknown");
				}
				catch (...) {}
			}
			CameraMotion bad;
			Impl::FillIdentity(bad, in);
			bad.valid = false;
			bad.reason = Reason::NoInput;
			return bad;
		}
		catch (...)
		{
			static std::atomic<uint64_t> s_fitUnknownFaults(0);
			const uint64_t n = s_fitUnknownFaults.fetch_add(1u, std::memory_order_relaxed) + 1u;
			if (n <= 3u || (n & 255u) == 0u)
			{
				try
				{
					DebugLog::Log("GlobalModelFit: internal unknown exception (fault_count=%llu)",
						static_cast<unsigned long long>(n));
				}
				catch (...) {}
			}
			CameraMotion bad;
			Impl::FillIdentity(bad, in);
			bad.valid = false;
			bad.reason = Reason::NoInput;
			return bad;
		}
	}
}
