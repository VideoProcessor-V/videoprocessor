// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "pch.h"
#include <VP-V/modules/motion/estimation/global_model/GlobalModelFit.h>
#include <VP-V/modules/motion/estimation/global_model/GlobalModelGeometry.h>
#include <VP-V/modules/motion/estimation/global_model/StaticHypothesis.h>
#include <VP-V/modules/motion/estimation/global_model/PhotometricVerdict.h>
#include "PhotometricRefineScenes.h"
#include "SyntheticCameraFields.h"
#include "SyntheticBoatPhysics.h"
#include <VP-V/modules/motion/estimation/global_model/GlobalModelTemporal.h>
#include <VP-V/modules/motion/estimation/global_model/link/AheadFlow.h>
#include <VP-V/core/RobustStats.h>
#include <VP-V/tests/support/D0Time.h>
#include <VP-V/tests/support/HardwarePrerequisites.h>
#include "CppUnitTest.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <set>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	using namespace CameraModel;
	using namespace CameraSynth;

	namespace
	{
		const double kPairSeconds = 1.0 / 24;
		const double kTol = 1e-3;   // of the picture diagonal

		void Require(bool ok, const std::string& what)
		{
			if (ok) return;
			Logger::WriteMessage(what.c_str());
			Assert::Fail(std::wstring(what.begin(), what.end()).c_str());
		}

		std::string Fmt(const char* name, const CameraMotion& r)
		{
			return std::string(name) + ": " + Describe(r);
		}

		// Expect a clean, confident, correct camera fit with (almost) every block labelled Camera.
		void ExpectGoodFit(const char* name, const CameraMotion& r, const Params& truth, const Field& f, int minType)
		{
			Require(r.valid, Fmt(name, r));
			Require(r.reason == Reason::Ok, Fmt(name, r));
			Require(r.confidence >= 0.5, Fmt(name, r));
			Require(static_cast<int>(r.params.type) >= minType, Fmt(name, r));
			const double err = ModelError(r, truth, f.picture);
			Require(err < kTol, Fmt(name, r) + " corner error/diag=" + std::to_string(err));
			Require(r.blocks != nullptr, name);
			const int cam = CountLabel(r, Label::Camera);
			Require(cam >= static_cast<int>(0.95 * f.Count()), Fmt(name, r) + " camera blocks=" + std::to_string(cam));
		}

		void KnownModel(const char* name, const GridSpec& g, const Params& truth, double noise, int minType, uint64_t seed)
		{
			Field f(g);
			f.FromModel(truth);
			if (noise > 0) f.AddNoise(noise, seed);
			Fitter fitter;
			const CameraMotion r = fitter.Fit(f.Input(kPairSeconds, 5));
			ExpectGoodFit(name, r, truth, f, minType);
		}

		const int kTrans = static_cast<int>(ModelType::Translation);
		const int kSim = static_cast<int>(ModelType::Similarity);
		const int kHom = static_cast<int>(ModelType::Homography);

		Params Pan4K() { return PanModel(12.3, -4.7); }
		Params Persp4K() { return PerspectiveModel(3840.0, 3.0, -2.0); }
		Params Rot1Deg() { return SimilarityModel(1.0, 0.01745329252, 0, 0); }

		bool SameBlocks(const CameraMotion& a, const CameraMotion& b)
		{
			if (!a.blocks || !b.blocks) return a.blocks == b.blocks;
			return a.blocks->label == b.blocks->label && a.blocks->resX == b.blocks->resX && a.blocks->resY == b.blocks->resY
				&& a.blocks->modelX == b.blocks->modelX && a.blocks->modelY == b.blocks->modelY
				&& a.blocks->objectId == b.blocks->objectId && a.blocks->tinyMover == b.blocks->tinyMover;
		}

		// Field-by-field, bitwise per double: Params and Signals have padding bytes, so no memcmp over the structs.
		bool SameParams(const Params& a, const Params& b)
		{
			return a.type == b.type && std::memcmp(a.h, b.h, sizeof(a.h)) == 0;
		}

		bool SameBits(double a, double b) { return std::memcmp(&a, &b, sizeof(double)) == 0; }

		bool SameSignals(const Signals& a, const Signals& b)
		{
			return SameBits(a.inlierShare, b.inlierShare) && SameBits(a.precision, b.precision) && SameBits(a.coverage, b.coverage)
				&& SameBits(a.temporal, b.temporal) && SameBits(a.conditioning, b.conditioning) && SameBits(a.engineAgreement, b.engineAgreement)
				&& SameBits(a.inverse, b.inverse) && SameBits(a.ambiguity, b.ambiguity) && SameBits(a.logit, b.logit)
				&& a.haveBackward == b.haveBackward && a.haveEngine == b.haveEngine
				&& SameBits(a.border, b.border) && SameBits(a.continuity, b.continuity)
				&& SameBits(a.staticRing, b.staticRing) && SameBits(a.staticFit, b.staticFit);
		}

		int64_t g_fakeNow = 0;
		int64_t FakeClock() { g_fakeNow += 1000000; return g_fakeNow; }

		// Option (c) fixture arithmetic (owner 2026-11-29: the larger coherent layer is the camera, the smaller the objectLayer;
		// Ambiguous only where |z| < layerSplitSigmas or a layer is not coherent). The fit keeps one sample per cell of a
		// cellsX x cellsY grid: cellsX = round(sqrt(targetCells * W / H)), cellsY = targetCells / cellsX (Grid4K: 48 x 27 cells of
		// 5 x 5 blocks). With uniform trust a cell's sample is its FIRST block (a later block needs strictly more trust), the block
		// bx whose centre (bx + 0.5) is the first at or past the cell's left edge. A vertical strip from block column x0 to the right
		// edge therefore holds every cell column whose first block is >= x0, with cellsY samples each. The fixtures' vector noise is
		// uniform (AddNoise), at most sqrt(3) * sigma per axis, so every sample of a two-layer fixture with sigma <= 0.25 px stays
		// within 0.61 px of its own layer, inside the 3-sigma band (0.75 px at the default precision): each layer's support is its
		// sample count exactly, and z = (nLarger - nSmaller) / sqrt(nLarger + nSmaller).
		struct StripSplit
		{
			int strip = 0;    // samples in the strip [x0, gridW)
			int rest = 0;     // samples left of it
			double Z() const
			{
				const int n = strip + rest;
				return n > 0 ? std::fabs(static_cast<double>(strip - rest)) / std::sqrt(static_cast<double>(n)) : 0.0;
			}
			int Larger() const { return std::max(strip, rest); }
		};

		StripSplit SplitAt(const GridSpec& g, int x0)
		{
			const Config c;
			const double aspect = static_cast<double>(g.w) / static_cast<double>(g.h);   // square blocks: the picture's W / H
			int cellsX = static_cast<int>(std::floor(std::sqrt(c.targetCells * aspect) + 0.5));
			cellsX = std::min(std::max(1, cellsX), g.w);
			const int cellsY = std::min(std::max(1, c.targetCells / cellsX), g.h);
			StripSplit s;
			for (int cx = 0; cx < cellsX; ++cx)
			{
				const double leftEdgeBlocks = cx * static_cast<double>(g.w) / cellsX;
				const int firstBlock = static_cast<int>(std::ceil(leftEdgeBlocks - 0.5));
				if (firstBlock >= x0)
					s.strip += cellsY;
				else
					s.rest += cellsY;
			}
			return s;
		}

		// Option (c) published: usable, the larger-layer flag, the camera within maxErrPx of the larger layer's truth, and the
		// smaller layer in objectLayer within the same bar.
		void ExpectLargerLayerPublished(const std::string& tag, const CameraMotion& r, const Params& larger, const Params& smaller,
			const Field& f, double maxErrPx)
		{
			Require(r.valid && r.reason == Reason::Ok && r.confidence >= 0.5, Fmt((tag + ": usable").c_str(), r));
			Require((r.verdictFlags & kVerdictLargerLayer) != 0, Fmt((tag + ": kVerdictLargerLayer").c_str(), r));
			const double camErrPx = ModelError(r, larger, f.picture) * f.Diagonal();
			Require(camErrPx < maxErrPx, Fmt((tag + ": the camera is the larger layer").c_str(), r) + " errPx=" + std::to_string(camErrPx));
			Require(r.haveObjectLayer, Fmt((tag + ": the smaller layer is the objectLayer").c_str(), r));
			const Params objP = MakeParams(r.objectLayer.type, r.objectLayer.h);
			const double objErrPx = MaxCornerDifference(objP, smaller, f.picture) * f.Diagonal();
			Require(objErrPx < maxErrPx, Fmt((tag + ": objectLayer").c_str(), r) + " errPx=" + std::to_string(objErrPx));
		}

		// The round-4 accuracy bar (0.05 px for a rigid layer fitted from 16-px-block vectors with noise 0.15, the noise of
		// ASmallerSeparatedLayerKeepsTheCameraWithoutTheBend), scaled with the vector noise: at a fixed sample count a least-squares
		// layer's error is proportional to the noise of its samples.
		double NoiseScaledBar(double noise) { return 0.05 * noise / 0.15; }

		// Option (c)'s coin-flip guard: |z| < layerSplitSigmas stays Ambiguous, no flag, no objectLayer.
		void ExpectUnresolvedAmbiguous(const std::string& tag, const CameraMotion& r)
		{
			Require(r.valid && r.reason == Reason::Ambiguous && r.confidence < 0.5, Fmt((tag + ": Ambiguous").c_str(), r));
			Require((r.verdictFlags & kVerdictLargerLayer) == 0 && !r.haveObjectLayer, Fmt((tag + ": nothing published").c_str(), r));
		}

		// ---- P-MOTION SPLIT (2026-12-05) helpers ----

		// One sample of the fit's stratified sample set, as the fit builds it (picture-centred position, measured vector, trust).
		struct SplitSample
		{
			double x = 0, y = 0, dx = 0, dy = 0, w = 0;
			int bx = 0, by = 0;
		};

		// Replica of the fit's sample selection (BuildField, GlobalModelFit.cpp:318-328 cell sizing, :343-353 cell of a block centre,
		// :393-400 strict trust improvement, :414-424 the sample) for a fixture with uniform trust, no text guard, no water mask and
		// a picture covering the whole grid: a cell's sample is the first block in row-major scan order whose centre lies in the cell.
		std::vector<SplitSample> SplitSamples(const Field& f, const Config& c)
		{
			const double W = f.picture.Width(), H = f.picture.Height();
			const double target = std::max(1, c.targetCells);
			int cellsX = static_cast<int>(std::floor(std::sqrt(target * W / H) + 0.5));
			const int maxX = std::max(1, static_cast<int>(std::floor(W / f.blockSize)));
			cellsX = std::min(std::max(1, cellsX), maxX);
			int cellsY = std::max(1, static_cast<int>(target / cellsX));
			const int maxY = std::max(1, static_cast<int>(std::floor(H / f.blockSize)));
			cellsY = std::min(cellsY, maxY);
			const double cw = W / cellsX, ch = H / cellsY;
			std::vector<int> best(static_cast<size_t>(cellsX) * cellsY, -1);
			for (int by = 0; by < f.gridH; ++by)
			{
				const double fy = (by + 0.5) * f.blockSize - f.picture.top;
				const int cy = std::min(std::max(static_cast<int>(std::floor(fy / ch)), 0), cellsY - 1);
				for (int bx = 0; bx < f.gridW; ++bx)
				{
					const double fx = (bx + 0.5) * f.blockSize - f.picture.left;
					const int cx = std::min(std::max(static_cast<int>(std::floor(fx / cw)), 0), cellsX - 1);
					int& b = best[static_cast<size_t>(cy) * cellsX + cx];
					if (b < 0 && f.trust[f.Index(bx, by)] > 0.0f)
						b = static_cast<int>(f.Index(bx, by));
				}
			}
			std::vector<SplitSample> out;
			for (const int b : best)
			{
				if (b < 0)
					continue;
				SplitSample s;
				s.bx = b % f.gridW;
				s.by = b / f.gridW;
				f.Centre(s.bx, s.by, &s.x, &s.y);
				s.dx = f.fx[static_cast<size_t>(b)];
				s.dy = f.fy[static_cast<size_t>(b)];
				s.w = f.trust[static_cast<size_t>(b)];
				out.push_back(s);
			}
			return out;
		}

		// Threshold2 (GlobalModelFit.cpp:98-101): max(abs, rel * |predicted|)^2.
		double SplitThreshold2(double absThr, double rel, double pm2)
		{
			return std::max(absThr * absThr, rel * rel * pm2);
		}

		// ResidualSq (GlobalModelFit.cpp:119-126) through Displacement (the affine-row shortcut gives the same values).
		void SplitResidualSq(const Params& p, const SplitSample& s, double* r2, double* pm2)
		{
			double dx = 0, dy = 0;
			Displacement(p, s.x, s.y, &dx, &dy);
			const double ex = s.dx - dx, ey = s.dy - dy;
			*r2 = ex * ex + ey * ey;
			*pm2 = dx * dx + dy * dy;
		}

		// TEMPORARY (P-MOTION SPLIT diagnosis; remove when the job lands): on only with VP_PMOTION_DIAG=1, off by default.
		bool PmotionDiagOn()
		{
			char* v = nullptr;
			size_t n = 0;
			const bool on = _dupenv_s(&v, &n, "VP_PMOTION_DIAG") == 0 && v != nullptr && std::string(v) == "1";
			std::free(v);
			return on;
		}

		// TEMPORARY. RobustResidualScale (GlobalModelFit.cpp:801-822): 1.4826 x MAD of the pooled x / y residual components of the
		// samples within 9 x Threshold2 of the winner; 0 below 16 components.
		double DiagRobustScale(const std::vector<SplitSample>& ss, const Params& winner, double absThr, double rel)
		{
			std::vector<double> r;
			for (const SplitSample& s : ss)
			{
				double r2 = 0, pm2 = 0;
				SplitResidualSq(winner, s, &r2, &pm2);
				if (!(r2 <= 9.0 * SplitThreshold2(absThr, rel, pm2)))
					continue;
				double dx = 0, dy = 0;
				Displacement(winner, s.x, s.y, &dx, &dy);
				r.push_back(s.dx - dx);
				r.push_back(s.dy - dy);
			}
			if (r.size() < 16)
				return 0.0;
			const double med = RobustStats::MedianInPlace(r, RobustStats::MedianRule::Upper);
			for (double& v : r)
				v = std::fabs(v - med);
			return RobustStats::MadSigma(RobustStats::MedianInPlace(r, RobustStats::MedianRule::Upper));
		}

		// TEMPORARY. Copy of the round-5 layerStats lambda (GlobalModelFit.cpp:1892-1920) over one layer's samples, with la / lb the
		// fixture's truth layers instead of the split's refits and the threshold given.
		struct DiagLayer
		{
			int n = 0;
			double dep = 0, band = 0, costW = 0, costL = 0, sep = 0;
		};

		DiagLayer DiagLayerStats(const std::vector<SplitSample>& ss, const Params& layer, const Params& winner, const Params& la,
			const Params& lb, double absThr, double rel)
		{
			DiagLayer d;
			for (const SplitSample& s : ss)
			{
				double lx = 0, ly = 0, wx = 0, wy = 0, ax = 0, ay = 0, bx = 0, by = 0, r2 = 0, pm2 = 0;
				Displacement(layer, s.x, s.y, &lx, &ly);
				Displacement(winner, s.x, s.y, &wx, &wy);
				Displacement(la, s.x, s.y, &ax, &ay);
				Displacement(lb, s.x, s.y, &bx, &by);
				d.dep += std::hypot(lx - wx, ly - wy);
				d.sep += std::hypot(ax - bx, ay - by);
				SplitResidualSq(winner, s, &r2, &pm2);
				const double t2 = SplitThreshold2(absThr, rel, pm2);
				d.band += std::sqrt(t2);
				d.costW += s.w * ((r2 < t2) ? r2 : t2);
				const double ex = s.dx - lx, ey = s.dy - ly;
				const double rl2 = ex * ex + ey * ey;
				d.costL += s.w * ((rl2 < t2) ? rl2 : t2);
				++d.n;
			}
			return d;
		}

		// TEMPORARY. The round-5 step-bend gate (GlobalModelFit.cpp:1889 distinct, :1925 strongDep, :1932-1940 stepBend) evaluated
		// on the truth layers around the unsplit bent winner at one absolute threshold, plus the bendOnly seeding precondition
		// (outer-band inliers r2 > 0.25 t2, :1727-1733). Written to the TRX StdOut.
		void DiagStepBendGate(const std::string& tag, const Field& f, const std::vector<SplitSample>& all, int stripX0,
			const Params& strip, const Params& rest, const Params& winner, double absThr, const Config& c)
		{
			const double rel = c.relThreshold;
			std::vector<SplitSample> sa, sb;   // A = the strip's truth layer, B = the rest's
			int outer = 0;
			for (const SplitSample& s : all)
			{
				(s.bx >= stripX0 ? sa : sb).push_back(s);
				double r2 = 0, pm2 = 0;
				SplitResidualSq(winner, s, &r2, &pm2);
				const double t2 = SplitThreshold2(absThr, rel, pm2);
				if (r2 <= t2 && r2 > 0.25 * t2)
					++outer;
			}
			const DiagLayer a = DiagLayerStats(sa, strip, winner, strip, rest, absThr, rel);
			const DiagLayer b = DiagLayerStats(sb, rest, winner, strip, rest, absThr, rel);
			const int splitParams = 4;   // ParamCount(Similarity), GlobalModelFit.cpp:255-265 (splitTy = Similarity under Homography)
			const double costW = a.costW + b.costW, costSplit = a.costL + b.costL;
			const double relCost = (costW - costSplit) / std::max(costW, 1e-9);
			const double relBar = c.complexityPenaltyPerParam * splitParams;
			const bool distinct = MaxCornerDifference(strip, rest, f.picture) * f.Diagonal() > absThr;
			const bool gSep = (a.sep + b.sep) > 2.0 * (a.band + b.band);
			const bool gDepA = a.dep > 0.5 * a.band, gDepB = b.dep > 0.5 * b.band;
			const bool gCostA = a.costW > a.costL, gCostB = b.costW > b.costL;
			const bool gRel = relCost > relBar;
			const bool strongDep = a.dep > a.band && b.dep > b.band;
			std::string failing;
			if (!distinct) failing += " distinct";
			if (!gSep) failing += " sep>2band";
			if (!gDepA) failing += " depA>0.5bandA";
			if (!gDepB) failing += " depB>0.5bandB";
			if (!gCostA) failing += " costWA>costLA";
			if (!gCostB) failing += " costWB>costLB";
			if (!gRel) failing += " relCost>penalty";
			std::string m = "TEMPORARY VP_PMOTION_DIAG step-bend gate | " + tag + " | absThr=" + std::to_string(absThr);
			m += " outerBandInliers=" + std::to_string(outer) + " distinct=" + std::to_string(distinct);
			m += "\n  A(strip) n=" + std::to_string(a.n) + " sep=" + std::to_string(a.sep) + " dep=" + std::to_string(a.dep);
			m += " band=" + std::to_string(a.band) + " costW=" + std::to_string(a.costW) + " costL=" + std::to_string(a.costL);
			m += "\n  B(rest)  n=" + std::to_string(b.n) + " sep=" + std::to_string(b.sep) + " dep=" + std::to_string(b.dep);
			m += " band=" + std::to_string(b.band) + " costW=" + std::to_string(b.costW) + " costL=" + std::to_string(b.costL);
			m += "\n  sepSum=" + std::to_string(a.sep + b.sep) + " vs 2*bandSum=" + std::to_string(2.0 * (a.band + b.band));
			m += " relCost=" + std::to_string(relCost) + " vs penalty*ParamCount=" + std::to_string(relBar);
			m += " strongDep=" + std::to_string(strongDep) + " stepBend=" + std::to_string(gSep && gDepA && gDepB && gCostA && gCostB && gRel);
			m += "\n  failing:" + (failing.empty() ? std::string(" none") : failing) + "\n";
			Logger::WriteMessage(m.c_str());
		}

		// TEMPORARY. The three thresholds the step-bend gate may have seen: the floor (absThresholdSigmas x the pair precision), the
		// record's published absThresholdPx, and the Camfix-R2 robust raise of the floor on the bent winner (Fitter::Run,
		// GlobalModelFit.cpp:1512-1522: up to 3 passes, a pass raises when 1.4826 x MAD > 1.05 x the current sigma; the R2F
		// refine-moved revert is not replicated).
		void DiagStepBend(const std::string& tag, const Field& f, const PairInput& in, int stripX0, const Params& strip,
			const Params& rest, const CameraMotion& bent)
		{
			const Config c;
			const std::vector<SplitSample> all = SplitSamples(f, c);
			const double base = in.precisionPx > 0 ? in.precisionPx : 0.25 * in.blockSize / 16.0;   // PairPrecision, :51-55
			const double floorPrec = in.quantumPx > 0 ? std::max(base, in.quantumPx / std::sqrt(12.0)) : base;
			double prec = floorPrec;
			for (int pass = 0; pass < 3; ++pass)
			{
				const double robust = DiagRobustScale(all, bent.params, c.absThresholdSigmas * prec, c.relThreshold);
				if (!(robust > prec * 1.05))
					break;
				prec = robust;
			}
			std::string m = "TEMPORARY VP_PMOTION_DIAG bent record | " + tag + " | " + Describe(bent);
			m += " h=[" + std::to_string(bent.params.h[0]) + " " + std::to_string(bent.params.h[1]) + " " + std::to_string(bent.params.h[2]);
			m += " / " + std::to_string(bent.params.h[3]) + " " + std::to_string(bent.params.h[4]) + " " + std::to_string(bent.params.h[5]) + "]";
			m += " samples=" + std::to_string(all.size()) + " floorPrec=" + std::to_string(floorPrec) + " robustPrec=" + std::to_string(prec);
			m += " record absThresholdPx=" + std::to_string(bent.absThresholdPx) + "\n";
			Logger::WriteMessage(m.c_str());
			DiagStepBendGate(tag + " [floor]", f, all, stripX0, strip, rest, bent.params, c.absThresholdSigmas * floorPrec, c);
			if (bent.absThresholdPx > 0)
				DiagStepBendGate(tag + " [record]", f, all, stripX0, strip, rest, bent.params, bent.absThresholdPx, c);
			if (in.quantumPx > 0 && prec != floorPrec)
				DiagStepBendGate(tag + " [robust raise]", f, all, stripX0, strip, rest, bent.params, c.absThresholdSigmas * prec, c);
		}

		// TEMPORARY. The published objectLayer against the static strip's truth: params, sample count vs the strip's true count,
		// centroid vs the strip samples' centroid, and the corner error from the static truth.
		void DiagObjectLayer(const std::string& tag, const Field& f, int stripX0, const Params& staticTruth, const CameraMotion& r)
		{
			const std::vector<SplitSample> all = SplitSamples(f, Config());
			int n = 0;
			double cx = 0, cy = 0;
			for (const SplitSample& s : all)
				if (s.bx >= stripX0)
				{
					++n;
					cx += s.x;
					cy += s.y;
				}
			cx = n > 0 ? cx / n : 0.0;
			cy = n > 0 ? cy / n : 0.0;
			std::string m = "TEMPORARY VP_PMOTION_DIAG objectLayer | " + tag + " | " + Describe(r);
			if (r.haveObjectLayer)
			{
				const ObjectModel& o = r.objectLayer;
				const double errPx = MaxCornerDifference(MakeParams(o.type, o.h), staticTruth, f.picture) * f.Diagonal();
				m += "\n  type=" + std::to_string(static_cast<int>(o.type)) + " h=[" + std::to_string(o.h[0]) + " " + std::to_string(o.h[1]);
				m += " " + std::to_string(o.h[2]) + " / " + std::to_string(o.h[3]) + " " + std::to_string(o.h[4]) + " " + std::to_string(o.h[5]) + "]";
				m += " samples=" + std::to_string(o.blocks) + " (static truth " + std::to_string(n) + ")";
				m += " centroid=(" + std::to_string(o.cx) + ", " + std::to_string(o.cy) + ") (static truth (" + std::to_string(cx) + ", ";
				m += std::to_string(cy) + ")) static-layer errPx=" + std::to_string(errPx);
			}
			else
				m += "\n  no objectLayer (static truth samples " + std::to_string(n) + ")";
			m += "\n";
			Logger::WriteMessage(m.c_str());
		}
	}

	TEST_CLASS(CameraFitTests)
	{
	public:
		// ---- known models ----
		TEST_METHOD(KnownPan) { KnownModel("pan", Grid4K(), Pan4K(), 0, kTrans, 1); }
		TEST_METHOD(KnownPanNoisy) { KnownModel("pan noisy", Grid4K(), Pan4K(), 0.05, kTrans, 2); }
		TEST_METHOD(KnownZoomIn) { KnownModel("zoom 1.02", Grid4K(), ZoomModel(1.02), 0, kSim, 3); }
		TEST_METHOD(KnownZoomInNoisy) { KnownModel("zoom 1.02 noisy", Grid4K(), ZoomModel(1.02), 0.05, kSim, 4); }
		TEST_METHOD(KnownZoomOut) { KnownModel("zoom 0.97", Grid4K(), ZoomModel(0.97), 0, kSim, 5); }
		TEST_METHOD(KnownZoomOutNoisy) { KnownModel("zoom 0.97 noisy", Grid4K(), ZoomModel(0.97), 0.05, kSim, 6); }
		TEST_METHOD(KnownRotation) { KnownModel("rotation", Grid4K(), Rot1Deg(), 0, kSim, 7); }
		TEST_METHOD(KnownRotationNoisy) { KnownModel("rotation noisy", Grid4K(), Rot1Deg(), 0.05, kSim, 8); }
		TEST_METHOD(KnownPerspective) { KnownModel("perspective", Grid4K(), Persp4K(), 0, kHom, 9); }
		TEST_METHOD(KnownPerspectiveNoisy) { KnownModel("perspective noisy", Grid4K(), Persp4K(), 0.05, kHom, 10); }

		// ---- other grids ----
		TEST_METHOD(Grid8KPan)
		{
			const GridSpec g = Grid8K();
			KnownModel("8k pan", g, PanModel(0.77 * g.blockSize, -0.29 * g.blockSize), 0.05, kTrans, 11);
			KnownModel("8k zoom", g, ZoomModel(1.02), 0.05, kSim, 12);
		}
		TEST_METHOD(Grid8KPerspective)
		{
			const GridSpec g = Grid8K();
			KnownModel("8k perspective", g, PerspectiveModel(g.w * g.blockSize, 6.0, -4.0), 0.05, kHom, 13);
		}
		TEST_METHOD(GridOddPan)
		{
			const GridSpec g = GridOdd();
			KnownModel("odd pan", g, PanModel(0.77 * g.blockSize, -0.29 * g.blockSize), 0.05, kTrans, 14);
			KnownModel("odd zoom", g, ZoomModel(0.97), 0.05, kSim, 15);
			KnownModel("odd perspective", g, PerspectiveModel(g.w * g.blockSize, 1.0, -1.0), 0.05, kHom, 16);
		}

		// ---- moving objects ----
		TEST_METHOD(ObjectBlockPatch)
		{
			Field f(Grid4K());
			const Params truth = Pan4K();
			f.FromModel(truth);
			f.AddNoise(0.05, 20);
			f.AddObject(100, 60, 6, 4, -20, 15);
			Fitter fitter;
			const CameraMotion r = fitter.Fit(f.Input(kPairSeconds, 5));
			Require(r.valid && r.confidence >= 0.5, Fmt("object patch", r));
			Require(ModelError(r, truth, f.picture) < kTol, Fmt("object patch model", r));
			Require(CountLabelInRect(r, f, 100, 60, 6, 4, Label::Object) == 24, Fmt("object patch object blocks", r));
			Require(CountLabel(r, Label::Camera) == static_cast<int>(f.Count()) - 24, Fmt("object patch camera blocks", r));
		}

		TEST_METHOD(TinyFastObjectOneAndTwoBlocks)
		{
			const Params truth = Pan4K();
			{
				Field f(Grid4K());
				f.FromModel(truth);
				f.AddNoise(0.05, 21);
				f.AddTinyObject(50, 40, 1, -90, 60);
				Fitter fitter;
				const CameraMotion r = fitter.Fit(f.Input(kPairSeconds, 5));
				Require(r.valid && ModelError(r, truth, f.picture) < kTol, Fmt("tiny one", r));
				Require(r.blocks->label[f.Index(50, 40)] == static_cast<uint8_t>(Label::Object), Fmt("tiny one block label", r));
			}
			{
				Field f(Grid4K());
				f.FromModel(truth);
				f.AddNoise(0.05, 22);
				f.AddTinyObject(50, 40, 2, -90, 60);
				Fitter fitter;
				const CameraMotion r = fitter.Fit(f.Input(kPairSeconds, 5));
				Require(r.valid && ModelError(r, truth, f.picture) < kTol, Fmt("tiny two", r));
				Require(CountLabelInRect(r, f, 50, 40, 2, 1, Label::Object) == 2, Fmt("tiny two block labels", r));
				Require(CountLabelInRect(r, f, 50, 40, 2, 1, Label::Camera) == 0, Fmt("tiny two never camera", r));
			}
		}

		TEST_METHOD(SubBlockBallThroughPixelResidual)
		{
			const Params truth = Pan4K();
			Field f(Grid4K());
			f.FromModel(truth);
			f.AddNoise(0.05, 23);
			f.SetPixelResidual(70, 70, 0.05);   // camera-like measured vector, but pixels disagree
			f.SetUntrusted(120, 100, 1, 1, 1.0);   // untrusted textured block
			f.SetPixelResidual(120, 100, 0.05);
			Fitter fitter;
			const CameraMotion r = fitter.Fit(f.Input(kPairSeconds, 5));
			Require(r.valid && ModelError(r, truth, f.picture) < kTol, Fmt("ball model", r));
			Require(r.blocks->label[f.Index(70, 70)] == static_cast<uint8_t>(Label::Object), Fmt("ball trusted label", r));
			Require(r.blocks->tinyMover[f.Index(70, 70)] == 1, Fmt("ball tinyMover", r));
			Require(r.blocks->label[f.Index(120, 100)] == static_cast<uint8_t>(Label::Object), Fmt("ball untrusted label", r));
			Require(r.blocks->label[f.Index(120, 100)] != static_cast<uint8_t>(Label::Camera), Fmt("ball untrusted not camera", r));
		}

		// ---- flat sky ----
		TEST_METHOD(FlatSkyIsFilledAsCamera)
		{
			const Params truth = Pan4K();
			Field full(Grid4K());
			full.FromModel(truth);
			full.AddNoise(0.05, 24);
			Fitter fa;
			const CameraMotion rFull = fa.Fit(full.Input(kPairSeconds, 5));

			Field sky(Grid4K());
			sky.FromModel(truth);
			sky.AddNoise(0.05, 24);
			const int skyRows = sky.gridH / 3;
			sky.SetUntrusted(0, 0, sky.gridW, skyRows, 0.05);
			Fitter fb;
			const CameraMotion rSky = fb.Fit(sky.Input(kPairSeconds, 5));
			Require(rSky.valid && rSky.confidence >= 0.5, Fmt("sky", rSky));
			Require(ModelError(rSky, truth, sky.picture) < kTol, Fmt("sky model", rSky));
			Require(CountLabelInRect(rSky, sky, 0, 0, sky.gridW, skyRows, Label::Camera) == sky.gridW * skyRows, Fmt("sky labels", rSky));
			Require(rSky.confidence <= rFull.confidence, Fmt("sky confidence", rSky) + " vs full " + std::to_string(rFull.confidence));
		}

		// ---- cut / fade / flash ----
		TEST_METHOD(CutWithoutNext)
		{
			Field a(Grid4K());
			a.FromModel(PanModel(10, 0));
			Fitter f;
			f.Fit(a.Input(kPairSeconds, 5));
			PairInput c = a.Input(kPairSeconds, 6);
			c.cut = true;
			const CameraMotion r = f.Fit(c);
			Require(r.reason == Reason::Cut && !r.valid && r.confidence == 0, Fmt("cut", r));
		}

		TEST_METHOD(CutSeededFromNext)
		{
			const Params pa = PanModel(10, 0), pb = PanModel(-8, 2);
			Field a(Grid4K()), b(Grid4K());
			a.FromModel(pa); a.AddNoise(0.05, 30);
			b.FromModel(pb); b.AddNoise(0.05, 31);
			const PairInput bin = b.Input(kPairSeconds, 7);
			Fitter f;
			f.Fit(a.Input(kPairSeconds, 5));
			PairInput c = a.Input(kPairSeconds, 6);
			c.cut = true;
			c.next = &bin;
			const CameraMotion r = f.Fit(c);
			Require(r.reason == Reason::PostCutSeeded && r.valid && r.seededFromNext, Fmt("seeded", r));
			Require(ModelError(r, pb, a.picture) < kTol, Fmt("seeded model", r));

			// The next normal pair starts from the seed: far fewer hypotheses than a cold search.
			const CameraMotion after = f.Fit(bin);
			Fitter cold;
			const CameraMotion coldRec = cold.Fit(bin);
			Logger::WriteMessage((Fmt("after seed", after) + " | cold hyp=" + std::to_string(coldRec.hypotheses)).c_str());
			Require(after.valid && ModelError(after, pb, a.picture) < kTol, Fmt("after seed", after));
			Require(after.hypotheses <= coldRec.hypotheses, Fmt("after seed hypotheses", after));
			Require(after.hypotheses <= 4, Fmt("after seed small hypotheses", after));
		}

		TEST_METHOD(FadeStaysValid)
		{
			Field a(Grid4K());
			a.FromModel(Pan4K()); a.AddNoise(0.05, 32);
			Fitter plain;
			const CameraMotion r0 = plain.Fit(a.Input(kPairSeconds, 5));
			PairInput fd = a.Input(kPairSeconds, 5);
			fd.fade = true; fd.fadeGain = 0.7; fd.fadeOffset = 0.02;
			Fitter faded;
			const CameraMotion r1 = faded.Fit(fd);
			Require(r1.valid && r1.inFade, Fmt("fade", r1));
			Require(r1.confidence > 0 && std::fabs(r1.confidence - r0.confidence) < 0.1, Fmt("fade", r1) + " vs plain " + std::to_string(r0.confidence));
		}

		TEST_METHOD(FlashLeavesStateUntouched)
		{
			Field a(Grid4K()), a2(Grid4K());
			a.FromModel(PanModel(10, 0)); a.AddNoise(0.05, 33);
			a2.FromModel(PanModel(10.4, 0.1)); a2.AddNoise(0.05, 34);
			Fitter withFlash, without;
			withFlash.Fit(a.Input(kPairSeconds, 5));
			without.Fit(a.Input(kPairSeconds, 5));
			const CameraMotion beforePrev = *withFlash.Previous();
			PairInput fl = a.Input(kPairSeconds, 6);
			fl.flash = true;
			const CameraMotion rf = withFlash.Fit(fl);
			Require(rf.reason == Reason::Flash && !rf.valid && rf.confidence == 0, Fmt("flash", rf));
			Require(withFlash.Previous() != nullptr && withFlash.Previous()->seq == beforePrev.seq
				&& SameParams(withFlash.Previous()->params, beforePrev.params)
				&& withFlash.Previous()->confidence == beforePrev.confidence, "flash changed Previous()");
			const CameraMotion r1 = withFlash.Fit(a2.Input(kPairSeconds, 7));
			const CameraMotion r2 = without.Fit(a2.Input(kPairSeconds, 7));
			Require(SameParams(r1.params, r2.params) && r1.confidence == r2.confidence
				&& r1.hypotheses == r2.hypotheses && SameSignals(r1.signals, r2.signals) && SameBlocks(r1, r2),
				Fmt("after flash", r1) + " vs " + Fmt("no flash", r2));
		}

		TEST_METHOD(FlashBridgedWithNext)
		{
			Field a(Grid4K()), n(Grid4K());
			a.FromModel(PanModel(10, 0)); a.AddNoise(0.05, 35);
			n.FromModel(PanModel(14, 0)); n.AddNoise(0.05, 36);
			const PairInput nin = n.Input(kPairSeconds, 7);
			Fitter f;
			f.Fit(a.Input(kPairSeconds, 5));
			PairInput fl = a.Input(kPairSeconds, 6);
			fl.flash = true;
			fl.next = &nin;
			const CameraMotion r = f.Fit(fl);
			Require(r.reason == Reason::FlashBridged && r.valid && r.bridged, Fmt("bridged", r));
			Require(r.params.h[2] > 10.2 && r.params.h[2] < 13.8, Fmt("bridged between", r) + " tx=" + std::to_string(r.params.h[2]));
			Require(f.Previous()->seq == 5, "bridged changed Previous()");
		}

		// ---- ambiguous scenes ----
		TEST_METHOD(ParallaxLowConfidence)
		{
			Field f(Grid4K());
			f.FromModel(PanModel(4, 0));
			f.AddObject(0, f.gridH / 2, f.gridW, f.gridH - f.gridH / 2, 14, 0);
			f.AddNoise(0.05, 40);
			Fitter fitter;
			const CameraMotion r = fitter.Fit(f.Input(kPairSeconds, 5));
			Require(r.confidence < 0.5, Fmt("parallax", r));
		}

		// The owner requires a pan behind many scattered movers to be FOUND (phase 1 called it "no dominant motion").
		static Config Phase1Config()
		{
			Config c;
			c.inlierShareLo = 0.4; c.inlierShareHi = 0.9;
			c.temporalNoiseFloor = false; c.verdictGatesConfidence = false;
			return c;
		}

		TEST_METHOD(CrowdUnderPanIsDominant)
		{
			Field f(Grid4K());
			const Params truth = Pan4K();
			f.FromModel(truth);
			SplitMix64 rng(41);
			int scattered = 0;
			// Many small (2x2 block) movers, each with its own vector, on about 45% of the picture.
			for (int y = 0; y + 1 < f.gridH; y += 2)
				for (int x = 0; x + 1 < f.gridW; x += 2)
					if (rng.Unit() < 0.45)
					{
						f.AddObject(x, y, 2, 2, (rng.Unit() - 0.5) * 80, (rng.Unit() - 0.5) * 80);
						scattered += 4;
					}
			f.AddNoise(0.05, 42);
			Fitter fitter;
			const CameraMotion r = fitter.Fit(f.Input(kPairSeconds, 5));
			const std::string msg = Fmt("crowd", r) + " scattered=" + std::to_string(scattered);
			Require(r.valid && r.reason == Reason::Ok && r.confidence >= 0.5, msg);
			Require(ModelError(r, truth, f.picture) < kTol, msg + " err=" + std::to_string(ModelError(r, truth, f.picture)));
			// Documents the phase-1 failure: the same field was "no dominant motion" (confidence could not reach 0.5).
			Fitter old(Phase1Config());
			const CameraMotion r1 = old.Fit(f.Input(kPairSeconds, 5));
			Require(r1.confidence < 0.5, Fmt("crowd phase1", r1) + " scattered=" + std::to_string(scattered));
		}

		TEST_METHOD(NoDominantMotionRandomField)
		{
			Field f(Grid4K());
			SplitMix64 rng(51);
			for (size_t i = 0; i < f.Count(); ++i)
			{
				f.fx[i] = static_cast<float>((rng.Unit() - 0.5) * 80);
				f.fy[i] = static_cast<float>((rng.Unit() - 0.5) * 80);
			}
			Fitter fitter;
			const CameraMotion r = fitter.Fit(f.Input(kPairSeconds, 5));
			Require(r.confidence < 0.5, Fmt("random field", r));
		}

		TEST_METHOD(TwoLayerHalfAndHalfIsAmbiguous)
		{
			Field f(Grid4K());
			f.FromModel(PanModel(12, 0));
			f.AddObject(f.gridW / 2, 0, f.gridW - f.gridW / 2, f.gridH, -12, 3);
			f.AddNoise(0.05, 52);
			Fitter fitter;
			const CameraMotion r = fitter.Fit(f.Input(kPairSeconds, 5));
			Require(r.confidence < 0.5 && r.reason == Reason::Ambiguous, Fmt("two layers 50/50", r));
		}

		// Camera fix round 3 (restored from r2/fix-camera c54a2f696; owner 2026-11-28 ~15:00, C4; Config::exclusiveDominance). The boat
		// case: a static region on 45 % of the picture beside a 1.5 + 1.5 px move, at 30 pairs/s.
		static Field BoatLikeTwoLayers(double noise)
		{
			Field f(Grid4K());
			f.FromModel(PanModel(1.5, 1.5));
			const int w = static_cast<int>(0.45 * f.gridW);
			f.AddObject(f.gridW - w, 0, w, f.gridH, 0, 0);
			f.AddNoise(noise, 77);
			return f;
		}

		// Round 3 called this field Ambiguous (the static layer shares the move's inlier band and has comparable exclusive
		// support). Re-expected to owner option (c) (2026-11-29): both layers are contiguous strips (coherent), and by the fixture
		// arithmetic (SplitAt) the static strip x0 = 240 - int(0.45 * 240) = 132 holds the cell columns whose first block is >= 132,
		// 21 of 48, so the move has 27 * 27 = 729 samples and the static strip 21 * 27 = 567: z = 162 / 36 = 4.5 >= layerSplitSigmas
		// (2). The larger layer (the move) is the camera, the static strip the objectLayer, within 0.05 px (the round-4 bar of
		// ASmallerSeparatedLayerKeepsTheCameraWithoutTheBend at noise 0.15, scaled with the noise: NoiseScaledBar).
		TEST_METHOD(TwoLayersSharingTheInlierBandPublishTheLargerLayer)
		{
			const GridSpec g = Grid4K();
			const StripSplit s = SplitAt(g, g.w - static_cast<int>(0.45 * g.w));
			Require(s.Z() >= Config().layerSplitSigmas && s.rest > s.strip, "premise: the move is significantly the larger layer");
			for (const double noise : { 0.15, 0.25 })
			{
				const Field f = BoatLikeTwoLayers(noise);
				Fitter fitter;
				const CameraMotion r = fitter.Fit(f.Input(1.0 / 30, 5));
				const std::string tag = "static 45 % beside a 1.5 px move, noise=" + std::to_string(noise);
				ExpectLargerLayerPublished(tag, r, PanModel(1.5, 1.5), PanModel(0.0, 0.0), f, NoiseScaledBar(noise));
			}
		}

		// The exclusive test only demotes (round-3 statement). Option (c) (layerChoiceBySize) and the round-4 split
		// (exclusiveLayerSplit) DO change the model of a resolvable two-layer record by design, so "only demotes" is stated for the
		// round-3 configuration (both off): exclusiveDominance on never raises ambiguity or confidence and never changes the model
		// on any field of the set (two layers, one noisy motion, the crowd case's single pan, and a partial-overlap two-translation
		// field where raw searchCompetitor rejects the competitor due to ov*2 >= sup so off is confident while exclusiveDominance
		// demotes on). With the defaults field 0 is TwoLayersSharingTheInlierBandPublishTheLargerLayer's option-(c) record.
		TEST_METHOD(ExclusiveDominanceOnlyDemotes)
		{
			Config round3;
			round3.layerChoiceBySize = false;
			round3.exclusiveLayerSplit = false;
			Config off = round3;
			off.exclusiveDominance = false;
			Assert::IsTrue(round3.exclusiveDominance, L"premise: the exclusive test is on by default");
			std::vector<Field> fields;
			fields.push_back(BoatLikeTwoLayers(0.15));
			{
				Field f(Grid4K());
				f.FromModel(PanModel(1.5, 1.5));
				f.AddNoise(0.35, 78);
				fields.push_back(f);
			}
			{
				Field f(Grid4K());
				f.FromModel(Pan4K());
				f.AddNoise(0.05, 79);
				fields.push_back(f);
			}
			{
				// Field 3 (non-vacuous exclusiveDominance discriminator): 55% Pan(3.0, 0.0) + 45% Pan(3.92, 0.0) with 0.25 px
				// uniform noise (range +-0.43 px, both non-static so StaticHypothesis does not fire). Separation 0.92 px is
				// just above the ~0.79 px band, so ~36% of each layer overlaps the other's inlier band (ov*2 > sup) while
				// ~64% of the smaller layer lies outside the winner's band (searchCompetitor = true). Thus raw
				// searchCompetitor (exclusiveDominance=false) rejects the competitor and stays confident, while
				// exclusiveDominance=true assigns the 45% strip exclusively (xB/xA = 45/55 > 0.5, depart 0.92 > 0.79)
				// and demotes to Ambiguous.
				Field f(Grid4K());
				f.FromModel(PanModel(3.0, 0.0));
				const Params pan = PanModel(3.92, 0.0);
				const int seamX = static_cast<int>(0.55 * f.gridW);
				for (int y = 0; y < f.gridH; ++y)
					for (int x = seamX; x < f.gridW; ++x)
					{
						f.fx[f.Index(x, y)] = static_cast<float>(pan.h[2]);
						f.fy[f.Index(x, y)] = static_cast<float>(pan.h[5]);
					}
				f.AddNoise(0.25, 80);
				fields.push_back(f);
			}
			for (size_t k = 0; k < fields.size(); ++k)
			{
				Fitter a(round3), b(off);
				const CameraMotion on = a.Fit(fields[k].Input(1.0 / 30, 5));
				const CameraMotion was = b.Fit(fields[k].Input(1.0 / 30, 5));
				Require(on.signals.ambiguity <= was.signals.ambiguity && on.confidence <= was.confidence,
					"field " + std::to_string(k) + ": " + Fmt("on", on) + " / " + Fmt("off", was));
				Require(SameParams(on.params, was.params), "field " + std::to_string(k) + ": the model is unchanged (confidence only)");
			}
			// Field 0 (55/45 1.5 px step two-layer) is already demoted under Mechanism 1A even with exclusiveDominance off,
			// while Field 3 (partial-overlap two-translation field) is confident with exclusiveDominance off and demoted ONLY when on,
			// and single-motion controls (fields 1 and 2) stay confident on both.
			{
				Fitter a(round3), b(off);
				const CameraMotion on = a.Fit(fields[0].Input(1.0 / 30, 5));
				const CameraMotion was = b.Fit(fields[0].Input(1.0 / 30, 5));
				Require(was.valid && was.reason == Reason::Ambiguous && was.confidence < 0.5, Fmt("field 0 off (Mechanism 1A unbent): demoted", was));
				Require(on.valid && on.reason == Reason::Ambiguous && on.confidence < 0.5, Fmt("field 0 on: demoted", on));
			}
			{
				Fitter a(round3), b(off);
				const CameraMotion on = a.Fit(fields[3].Input(1.0 / 30, 5));
				const CameraMotion was = b.Fit(fields[3].Input(1.0 / 30, 5));
				Require(was.valid && was.reason == Reason::Ok && was.confidence >= 0.5, Fmt("field 3 off (ov*2 >= sup): confident", was));
				Require(on.valid && on.reason == Reason::Ambiguous && on.confidence < 0.5, Fmt("field 3 on (exclusiveDominance): demoted", on));
			}
			for (size_t k = 1; k <= 2; ++k)
			{
				Fitter ak(round3), bk(off);
				const CameraMotion onk = ak.Fit(fields[k].Input(1.0 / 30, 5));
				const CameraMotion wask = bk.Fit(fields[k].Input(1.0 / 30, 5));
				Require(wask.valid && wask.reason == Reason::Ok && wask.confidence >= 0.5, Fmt("single-motion off control stays confident", wask));
				Require(onk.valid && onk.reason == Reason::Ok && onk.confidence >= 0.5, Fmt("single-motion on control stays confident", onk));
			}
		}

		// Camera fix round 4 (restored from r2/fix-camera caa9a683e; owner 2026-11-28 ~20:00; Config::exclusiveLayerSplit). A static
		// region beside a 1.5 + 1.5 px move at 30 pairs/s, the static share given. Without a split the winner bends from the move into
		// the static region (a 30 % static share gives a model of about 1.33 / 1.09 px instead of 1.5 / 1.5).
		static Field StaticBesideMove(double staticShare, double noise)
		{
			Field f(Grid4K());
			f.FromModel(PanModel(1.5, 1.5));
			const int w = static_cast<int>(staticShare * f.gridW);
			f.AddObject(f.gridW - w, 0, w, f.gridH, 0, 0);
			f.AddNoise(noise, 77);
			return f;
		}

		// Round 3 demoted every band-sharing rival with about a third of the winner's exclusive support, so a static region of
		// 30-35 % beside the camera's move cost the record. Separated, the move is significantly the larger layer: the record
		// keeps its camera, and the camera is the move itself (the bend into the static region removed).
		TEST_METHOD(ASmallerSeparatedLayerKeepsTheCameraWithoutTheBend)
		{
			for (const double share : { 0.30, 0.35 })
			{
				const Field f = StaticBesideMove(share, 0.15);
				Fitter fitter;
				const CameraMotion r = fitter.Fit(f.Input(1.0 / 30, 5));
				const std::string what = Fmt("static beside a 1.5 px move", r) + " share=" + std::to_string(share);
				Require(r.valid && r.reason == Reason::Ok && r.confidence >= 0.5, what);
				Require(std::fabs(r.params.h[2] - 1.5) < 0.05 && std::fabs(r.params.h[5] - 1.5) < 0.05, "the move itself: " + what);
			}
		}

		// Round 4 kept 40-45 % static beside the move Ambiguous. Re-expected to owner option (c) (2026-11-29), split by the
		// fixture arithmetic (SplitAt, z in samples, layerSplitSigmas = 2):
		//   share 0.40: x0 = 144, static columns 19 of 48 -> 783 vs 513 samples, z = 270 / 36 = 7.5  -> the move is the camera
		//   share 0.45: x0 = 132, static columns 21 of 48 -> 729 vs 567 samples, z = 162 / 36 = 4.5  -> the move is the camera
		//   share 0.48: x0 = 125, static columns 23 of 48 -> 675 vs 621 samples, z =  54 / 36 = 1.5  -> Ambiguous (coin flip)
		//   share 0.50: x0 = 120, static columns 24 of 48 -> 648 vs 648 samples, z =   0             -> Ambiguous (coin flip)
		// The split's decision layers are rigid (the rival's type), so a winner that bends from one layer into the other can never
		// pass as the larger layer: the published camera is the move, and the objectLayer the static strip, within NoiseScaledBar.
		TEST_METHOD(ComparableSeparatedLayersResolveBySupportOrStayAmbiguous)
		{
			const GridSpec g = Grid4K();
			for (const double share : { 0.40, 0.45, 0.48, 0.50 })
			{
				const StripSplit s = SplitAt(g, g.w - static_cast<int>(share * g.w));
				const bool resolvable = s.Z() >= Config().layerSplitSigmas;
				Require(!resolvable || s.rest > s.strip, "premise: where resolvable, the move is the larger layer");
				for (const double noise : { 0.15, 0.25 })
				{
					const Field f = StaticBesideMove(share, noise);
					Fitter fitter;
					const CameraMotion r = fitter.Fit(f.Input(1.0 / 30, 5));
					const std::string tag = "static beside a 1.5 px move share=" + std::to_string(share) + " noise=" + std::to_string(noise)
						+ " z=" + std::to_string(s.Z());
					if (resolvable)
						ExpectLargerLayerPublished(tag, r, PanModel(1.5, 1.5), PanModel(0.0, 0.0), f, NoiseScaledBar(noise));
					else
						ExpectUnresolvedAmbiguous(tag, r);
				}
			}
		}

		// P-MOTION SPLIT (2026-12-05, H2 discriminator). At noise 0.25 the option-(c) record of a static strip beside a 1.5 + 1.5 px move
		// keeps the move as camera but publishes an objectLayer about (0.55, 0.46) px, some 1.9 px off the static strip: the smaller
		// layer is not refined on the static strip's own samples. The objectLayer must be the static strip: within NoiseScaledBar(noise)
		// of the static truth (the round-4 bar, as ComparableSeparatedLayersResolveBySupportOrStayAmbiguous), and its sample count
		// the strip's true sample count (SplitAt) within a margin derived from the field itself. The fit's band is absThresholdSigmas x
		// the floor precision (Field::Input sets neither precisionPx nor quantumPx, so 0.25 x blockSize / 16 and no robust raise), the
		// threshold max(band, relThreshold x |predicted|) (Threshold2). With both fitted layers within the bar of their truth (corner
		// error bounds the error inside the picture for these rigid layers), a sample's split label can differ from its truth label
		// only if it lies within the bar of a band edge: inside a band by less than the bar, or outside the other layer's band by
		// no more than the bar. The margin is the number of such samples (0 on these fields: the uniform noise stays within
		// sqrt(6) x sigma = 0.61 px of its own layer, and the layers are 2.12 px apart against a 0.75 px band).
		// Shares 0.40 and 0.45 (z = 7.5 and 4.5, both resolvable). Noise 0.15 is the control (passes on c9a7edae8), 0.25 fails there.
		TEST_METHOD(PmotionSplitStaticBesideMoveObjectLayerIsTheStaticStrip)
		{
			const GridSpec g = Grid4K();
			const Config c;
			const Params move = PanModel(1.5, 1.5);
			const Params still = PanModel(0.0, 0.0);
			const bool diag = PmotionDiagOn();   // TEMPORARY diagnostic switch
			for (const double share : { 0.40, 0.45 })
			{
				const int x0 = g.w - static_cast<int>(share * g.w);
				const StripSplit s = SplitAt(g, x0);
				Require(s.Z() >= c.layerSplitSigmas && s.rest > s.strip, "premise: the move is significantly the larger layer");
				for (const double noise : { 0.15, 0.25 })
				{
					const Field f = StaticBesideMove(share, noise);
					const std::vector<SplitSample> all = SplitSamples(f, c);
					int stripCount = 0;
					for (const SplitSample& sm : all)
						stripCount += sm.bx >= x0 ? 1 : 0;
					Require(stripCount == s.strip, "premise: the sample replica matches SplitAt's strip count");
					const double bar = NoiseScaledBar(noise);
					const double band = c.absThresholdSigmas * 0.25 * f.blockSize / 16.0;
					int margin = 0;
					for (const SplitSample& sm : all)
					{
						double rs2 = 0, ps2 = 0, rm2 = 0, pmm2 = 0;
						SplitResidualSq(still, sm, &rs2, &ps2);
						SplitResidualSq(move, sm, &rm2, &pmm2);
						const double ts = std::sqrt(SplitThreshold2(band, c.relThreshold, ps2));
						const double tm = std::sqrt(SplitThreshold2(band, c.relThreshold, pmm2));
						const double rs = std::sqrt(rs2), rm = std::sqrt(rm2);
						const bool nearStaticEdge = std::fabs(rs - ts) <= bar;
						const bool nearMoveEdge = std::fabs(rm - tm) <= bar;
						const bool wrongSideStatic = (sm.bx >= x0) != (rs <= ts);
						const bool wrongSideMove = (sm.bx < x0) != (rm <= tm);
						if (nearStaticEdge || nearMoveEdge || wrongSideStatic || wrongSideMove)
							++margin;
					}
					const std::string tag = "static " + std::to_string(share) + " beside a 1.5 px move, noise=" + std::to_string(noise);
					Fitter fitter;
					const CameraMotion r = fitter.Fit(f.Input(1.0 / 30, 5));
					if (diag)
						DiagObjectLayer(tag, f, x0, still, r);
					Require(r.haveObjectLayer, Fmt((tag + ": the static strip is the objectLayer").c_str(), r));
					const int count = static_cast<int>(r.objectLayer.blocks);
					Require(std::abs(count - s.strip) <= margin, Fmt((tag + ": objectLayer sample count").c_str(), r) + " count="
						+ std::to_string(count) + " static strip=" + std::to_string(s.strip) + " margin=" + std::to_string(margin));
					ExpectLargerLayerPublished(tag, r, move, still, f, bar);
				}
			}
		}

		// No rival from noise (restored from r2/fix-camera c54a2f696): one motion with vector noise up to the inlier band stays a
		// confident camera with the test on (a near-copy of the winner that splits the noise departs by less than the winner's band).
		TEST_METHOD(OneNoisyMotionIsNoRival)
		{
			for (const double noise : { 0.15, 0.25, 0.35 })
			{
				Field f(Grid4K());
				f.FromModel(PanModel(1.5, 1.5));
				f.AddNoise(noise, 80);
				Fitter fitter;
				const CameraMotion r = fitter.Fit(f.Input(1.0 / 30, 5));
				Require(r.valid && r.reason == Reason::Ok && r.confidence >= 0.5, Fmt("one noisy pan", r) + " noise=" + std::to_string(noise));
			}
		}

		// C4-B2 regression test: single-motion depth parallax whose residuals lie in the outer half-band (0.375 < 0.45 < 0.75 px)
		// triggers bandCands + bendOnly, which rejects the split (demote = false). Neither the z >= 2.0 refit nor layerChoiceBySize
		// may fall through and mutate the camera model. Negative control: a genuine 55/45 2-layer bend DOES split cleanly.
		TEST_METHOD(OneMotionParallaxNeverFallsThroughBendCheck)
		{
			// 55/45 and 60/40 single-motion parallax (+0.45 vs -0.45 px around (0, 0), absThr = 0.75 px, half-band = 0.375 px):
			// 100% of inliers sit in the outer half-band and the two halves differ by 0.90 > 0.75 px, yet the winner departs from
			// each half by 0.45 < 0.75 px (not a bend -> demote = false). Without `if (demote)` both 55/45 (layerChoiceBySize)
			// and 60/40 (z >= 2.0 refit) fall through and corrupt inlierShare / params / kVerdictLargerLayer.
			for (const double leftShare : { 0.55, 0.60 })
			{
				Field f(Grid4K());
				const int splitX = static_cast<int>(leftShare * f.gridW);
				for (int y = 0; y < f.gridH; ++y)
					for (int x = 0; x < f.gridW; ++x)
					{
						const size_t idx = static_cast<size_t>(y) * f.gridW + x;
						f.fx[idx] = (x < splitX) ? 0.45f : -0.45f;
						f.fy[idx] = 0.0f;
					}
				Config cfgR5;
				Config cfgR4;
				cfgR4.layerChoiceBySize = false;
				cfgR4.exclusiveLayerSplit = false;
				Fitter fR5(cfgR5), fR4(cfgR4);
				const CameraMotion r5 = fR5.Fit(f.Input(1.0 / 30, 5));
				const CameraMotion r4 = fR4.Fit(f.Input(1.0 / 30, 5));
				const std::string tag = "parallax leftShare=" + std::to_string(leftShare);
				Require(r5.valid && r5.reason == Reason::Ok && r5.confidence >= 0.5, Fmt((tag + " r5").c_str(), r5));
				Require((r5.verdictFlags & kVerdictLargerLayer) == 0, tag + ": one-motion parallax must not set kVerdictLargerLayer");
				Require(!r5.haveObjectLayer, tag + ": one-motion parallax must not emit objectLayer");
				Require(r5.signals.inlierShare > 0.99, tag + ": one-motion parallax must keep full inlierShare");
				Require(SameParams(r5.params, r4.params), tag + ": round-5 output must match round-4 on rejected bend");
			}

			// Negative control 1: genuine 55/45 2-layer bend (static 45% beside 1.5 + 1.5 px pan) splits and picks the larger layer.
			{
				Field f(Grid4K());
				f.FromModel(PanModel(1.5, 1.5));
				const int w = static_cast<int>(0.45 * f.gridW);
				f.AddObject(f.gridW - w, 0, w, f.gridH, 0, 0);
				f.AddNoise(0.15, 77);
				Fitter fitter;
				const CameraMotion r = fitter.Fit(f.Input(1.0 / 30, 5));
				Require(r.valid && r.reason == Reason::Ok && r.confidence >= 0.5 && (r.verdictFlags & kVerdictLargerLayer) != 0,
					Fmt("negative control: 55/45 two-layer bend splits cleanly", r));
				Require(std::fabs(r.params.h[2] - 1.5) < 0.05 && std::fabs(r.params.h[5] - 1.5) < 0.05,
					Fmt("negative control: larger layer is the 1.5 px pan", r));
				Require(r.haveObjectLayer, Fmt("negative control: smaller layer published as objectLayer", r));
			}

			// Negative control 2 (BLOCKER-2): genuine 60%/40% asymmetric 2-layer bend (static 40% beside 1.5 + 1.5 px pan,
			// 2.12 px step). Without a prohibited >= 50% outer-band gate, bandCands splits the asymmetric bend and recovers
			// the 60% (1.5, 1.5) camera pan cleanly while rejecting the 40% static layer.
			{
				Field f(Grid4K());
				f.FromModel(PanModel(1.5, 1.5));
				const int w = static_cast<int>(0.40 * f.gridW);
				f.AddObject(f.gridW - w, 0, w, f.gridH, 0, 0);
				f.AddNoise(0.15, 79);
				Fitter fitter;
				const CameraMotion r = fitter.Fit(f.Input(1.0 / 30, 5));
				const double errPx = ModelError(r, PanModel(1.5, 1.5), f.picture) * f.Diagonal();
				const double rawCamShare = static_cast<double>(CountLabel(r, Label::Camera)) / static_cast<double>(f.Count());
				Require(r.valid && r.reason == Reason::Ok && r.confidence >= 0.5,
					Fmt("negative control: 60/40 asymmetric bend fit usable", r));
				Require(errPx < 0.15,
					Fmt("negative control: 60/40 asymmetric bend must recover 60% (1.5, 1.5) pan (not bent Homography)", r) +
					" errPx=" + std::to_string(errPx));
				Require(rawCamShare < 0.85,
					Fmt("negative control: 60/40 asymmetric bend must reject 40% layer rather than bridging 100%", r) +
					" rawCamShare=" + std::to_string(rawCamShare));
			}
		}

		// C4-H1 regression test: LayerCoherenceZFromGrid counts each undirected 4-neighbour edge incident to L once
		// against p = (nL - 1) / (2*N - nL - 1). Proves a borderline 50/50 grid sits below 2.0 sigma under the exact
		// undirected formula while the buggy double-counted formula inflates z by sqrt(2 - q) = sqrt(1.5) past 2.0 sigma,
		// and verifies end-to-end coherent vs scattered 55/45 split gating.
		TEST_METHOD(LayerCoherenceZUndirectedEdgesAndCoherentVsScatteredControl)
		{
			// Build a 16x16 grid (N = 256, nL = 128, q = 0.5) with mild clustering (180 undirected edges incident to L,
			// 71 undirected (L,L) edges => exact undirected z = (71 - 180*(127/383)) / sqrt(180*(127/383)*(256/383)) = 1.79 < 2.0,
			// whereas double-counting (L,L) gives m_bug = 251, k_bug = 142, p_bug = 127/255 => z_bug = 2.15 > 2.0!).
			// Start with an alternating 2x2-striped checkerboard (exact 128 zeros, 128 ones) and swap deterministic pairs
			// until we hit an exact borderline grid with 1.65 < z_undirected < 1.95 and z_buggy > 2.0.
			const int W = 16, H = 16;
			std::vector<int8_t> grid(static_cast<size_t>(W) * H, 0);
			for (int y = 0; y < H; ++y)
				for (int x = 0; x < W; ++x)
					grid[static_cast<size_t>(y) * W + x] = static_cast<int8_t>(((x + y) & 1) ? 1 : 0);
			// Make top 3 rows + part of row 3 clustered into 2x1 runs while keeping exact nL == 128.
			auto buggyDoubleCountZ = [&](const std::vector<int8_t>& g, int L) -> double
			{
				int N = 0, nL = 0;
				for (int8_t v : g) if (v >= 0) { ++N; if (v == L) ++nL; }
				const double p = static_cast<double>(nL - 1) / (N - 1);
				double m = 0, k = 0;
				auto pairOf = [&](int8_t a, int8_t b)
				{
					if (a < 0 || b < 0) return;
					if (a == L) { m += 1; if (b == L) k += 1; }
					if (b == L) { m += 1; if (a == L) k += 1; }
				};
				for (int y = 0; y < H; ++y)
					for (int x = 0; x < W; ++x)
					{
						const int8_t a = g[static_cast<size_t>(y) * W + x];
						if (x + 1 < W) pairOf(a, g[static_cast<size_t>(y) * W + x + 1]);
						if (y + 1 < H) pairOf(a, g[static_cast<size_t>(y + 1) * W + x]);
					}
				const double var = m * p * (1.0 - p);
				return var > 0 ? (k - m * p) / std::sqrt(var) : 0.0;
			};
			// Deterministically build a 16x16 grid with exact nL = 128 whose undirected z lies in (1.70, 1.95):
			// Place layer 1 in the first `band` rows + checkerboard in the remaining rows (exact 50% ones in every row!).
			int chosenBand = -1;
			double zFixed = 0.0, zBuggy = 0.0;
			for (int y = 0; y < H; ++y)
				for (int x = 0; x < W; ++x)
					grid[static_cast<size_t>(y) * W + x] = static_cast<int8_t>((x < W / 2) ? 1 : 0);
			// Shuffle deterministic pairs from the fully-coherent half-frame until undirected z enters (1.70, 1.95).
			SplitMix64 rng(0xC04E2E17ull);
			for (int step = 0; step < 600; ++step)
			{
				const size_t a = rng.Below(static_cast<uint32_t>(grid.size()));
				const size_t b = rng.Below(static_cast<uint32_t>(grid.size()));
				std::swap(grid[a], grid[b]);
				const double zf = LayerCoherenceZFromGrid(grid.data(), W, H, 1);
				const double zb = buggyDoubleCountZ(grid, 1);
				if (zf > 1.70 && zf < 1.95 && zb > 2.05)
				{
					chosenBand = step;
					zFixed = zf;
					zBuggy = zb;
					break;
				}
			}
			Assert::IsTrue(chosenBand >= 0, L"found deterministic borderline 16x16 grid");
			Assert::IsTrue(zFixed < 2.0, L"undirected LayerCoherenceZ stays below 2.0 sigma on borderline grid");
			Assert::IsTrue(zBuggy > 2.0, L"negative control: buggy double-counted variance inflates the same grid past 2.0 sigma");
			Assert::IsTrue(zBuggy > zFixed * 1.15, L"double-counted z-score inflation exceeds 1.15x on q=0.5 grid");

			// Coherent half-frame scores >> 2.0 sigma; checkerboard scores << 0.
			std::vector<int8_t> half(static_cast<size_t>(W) * H, 0), checker(static_cast<size_t>(W) * H, 0);
			for (int y = 0; y < H; ++y)
				for (int x = 0; x < W; ++x)
				{
					half[static_cast<size_t>(y) * W + x] = static_cast<int8_t>(x < W / 2 ? 1 : 0);
					checker[static_cast<size_t>(y) * W + x] = static_cast<int8_t>((x + y) & 1);
				}
			Assert::IsTrue(LayerCoherenceZFromGrid(half.data(), W, H, 1) > 10.0, L"coherent half-frame has high z");
			Assert::IsTrue(LayerCoherenceZFromGrid(checker.data(), W, H, 1) < -10.0, L"checkerboard has strongly negative z");

			// End-to-end coherent vs scattered 55/45 split negative control.
			for (const uint64_t seed : { 91ull, 95ull, 99ull })
			{
				Field scat(Grid4K());
				scat.FromModel(PanModel(1.5, 1.5));
				SplitMix64 srng(seed);
				for (int y = 0; y + 3 < scat.gridH; y += 4)
					for (int x = 0; x + 3 < scat.gridW; x += 4)
						if (srng.Unit() < 0.55)
							scat.AddObject(x, y, 4, 4, 0, 0);
				scat.AddNoise(0.15, 92);
				Fitter fScat;
				const CameraMotion rScat = fScat.Fit(scat.Input(1.0 / 30, 5));
				Require((rScat.verdictFlags & kVerdictLargerLayer) == 0 && !(rScat.valid && rScat.confidence >= 0.5),
					Fmt("scattered 55% static must not become larger-layer camera", rScat));

				Field coh(Grid4K());
				coh.FromModel(PanModel(1.5, 1.5));
				const int w = static_cast<int>(0.55 * coh.gridW);
				coh.AddObject(coh.gridW - w, 0, w, coh.gridH, 0, 0);
				coh.AddNoise(0.15, 92);
				Fitter fCoh;
				const CameraMotion rCoh = fCoh.Fit(coh.Input(1.0 / 30, 5));
				Require(rCoh.valid && rCoh.reason == Reason::Ok && rCoh.confidence >= 0.5 && (rCoh.verdictFlags & kVerdictLargerLayer) != 0 &&
					std::fabs(rCoh.params.h[2]) < 0.05 && std::fabs(rCoh.params.h[5]) < 0.05,
					Fmt("coherent 55% static becomes larger-layer camera", rCoh));
			}
		}

		// Re-expected to owner option (c) (2026-11-29; was: Ambiguous). The object strip x0 = int(0.4 * 240) = 96 holds the cell
		// columns whose first block is >= 96 (SplitAt): 28 of 48, 756 samples against the pan's 540, z = 216 / 36 = 6 >=
		// layerSplitSigmas, both strips coherent. The larger coherent layer (the 60 % object) is the camera and the 40 % pan the
		// objectLayer, judged with the file's accuracy bar (kTol of the diagonal). Coin-flip control on the same two motions: a 50/50
		// split (x0 = 120, 648 vs 648 samples, z = 0) stays Ambiguous.
		TEST_METHOD(ObjectOverBackgroundSixtyForty)
		{
			Field f(Grid4K());
			f.FromModel(PanModel(12, 0));
			const int x0 = static_cast<int>(0.4 * f.gridW);
			f.AddObject(x0, 0, f.gridW - x0, f.gridH, -30, 8);
			f.AddNoise(0.05, 53);
			const StripSplit s = SplitAt(Grid4K(), x0);
			Require(s.Z() >= Config().layerSplitSigmas && s.strip > s.rest, "premise: the 60 % object is significantly the larger layer");
			Fitter fitter;
			const CameraMotion r = fitter.Fit(f.Input(kPairSeconds, 5));
			ExpectLargerLayerPublished("60% object over 40% pan", r, PanModel(-30, 8), PanModel(12, 0), f, kTol * f.Diagonal());
			{
				Field half(Grid4K());
				half.FromModel(PanModel(12, 0));
				const int hx0 = half.gridW / 2;
				half.AddObject(hx0, 0, half.gridW - hx0, half.gridH, -30, 8);
				half.AddNoise(0.05, 53);
				Require(SplitAt(Grid4K(), hx0).Z() < Config().layerSplitSigmas, "premise: the 50/50 split is a coin flip");
				Fitter fHalf;
				ExpectUnresolvedAmbiguous("50% object over 50% pan", fHalf.Fit(half.Input(kPairSeconds, 5)));
			}
			// Is the verdict gate what keeps it below 0.5? (documentation: logged, not asserted either way)
			Config noGate;
			noGate.verdictGatesConfidence = false;
			Fitter ungated(noGate);
			const CameraMotion u = ungated.Fit(f.Input(kPairSeconds, 5));
			Logger::WriteMessage((Fmt("without verdict gate", u)).c_str());
			Require(u.confidence >= r.confidence, Fmt("gate must never raise confidence", u));
		}

		// Known limitation: a coherent object over ~50% of the picture, over a background of incoherent vectors, is
		// indistinguishable from a pan behind a crowd: it IS the dominant motion. The ambiguity signal only catches a
		// coherent competitor with at least about a third of the camera's support. The verdict is logged.
		TEST_METHOD(CoherentObjectOverRandomBackgroundIsFittedAsDominant)
		{
			Field f(Grid4K());
			SplitMix64 rng(71);
			for (size_t i = 0; i < f.Count(); ++i)
			{
				f.fx[i] = static_cast<float>((rng.Unit() - 0.5) * 80);
				f.fy[i] = static_cast<float>((rng.Unit() - 0.5) * 80);
			}
			const int x0 = f.gridW / 2;
			f.AddObject(x0, 0, f.gridW - x0, f.gridH, -20, 6);
			f.AddNoise(0.05, 72);
			Fitter fitter;
			const CameraMotion r = fitter.Fit(f.Input(kPairSeconds, 5));
			Logger::WriteMessage(Fmt("50% coherent object over random background", r).c_str());
			Require(r.valid && std::fabs(r.params.h[2] + 20) < 1.0 && std::fabs(r.params.h[5] - 6) < 1.0, Fmt("the object's motion is the fitted model", r));
			Require(r.reason == Reason::Ok && r.confidence >= 0.5, Fmt("documented limitation: confident", r));
		}

		TEST_METHOD(NewDefaultsAreDeterministic)
		{
			Field f(Grid4K());
			f.FromModel(Pan4K());
			SplitMix64 rng(61);
			for (int y = 0; y + 1 < f.gridH; y += 2)
				for (int x = 0; x + 1 < f.gridW; x += 2)
					if (rng.Unit() < 0.45) f.AddObject(x, y, 2, 2, (rng.Unit() - 0.5) * 80, (rng.Unit() - 0.5) * 80);
			f.AddNoise(0.05, 62);
			Fitter f1, f2;
			for (uint64_t i = 0; i < 4; ++i)
			{
				const CameraMotion a = f1.Fit(f.Input(kPairSeconds, 5 + i));
				const CameraMotion b = f2.Fit(f.Input(kPairSeconds, 5 + i));
				Require(SameParams(a.params, b.params), "params differ");
				Require(a.confidence == b.confidence && a.reason == b.reason && a.valid == b.valid, "confidence / reason differ");
				Require(SameSignals(a.signals, b.signals), "signals differ");
			}
		}

		// Re-expected to owner option (c) (2026-11-29; was: confidence < 0.5). The object strip x0 = int(0.3 * 240) = 72 holds 33 of
		// the 48 cell columns (SplitAt): 891 samples against the pan's 405, z = 486 / 36 = 13.5 >= layerSplitSigmas, both strips
		// coherent. The 70 % object is the camera and the 30 % pan the objectLayer, within the file's accuracy bar (kTol).
		TEST_METHOD(ObjectFillingMostOfFrameIsTheLargerLayer)
		{
			Field f(Grid4K());
			const int x0 = static_cast<int>(0.3 * f.gridW);
			f.FromModel(PanModel(12, 0));
			f.AddObject(x0, 0, f.gridW - x0, f.gridH, -30, 8);
			f.AddNoise(0.05, 43);
			const StripSplit s = SplitAt(Grid4K(), x0);
			Require(s.Z() >= Config().layerSplitSigmas && s.strip > s.rest, "premise: the 70 % object is significantly the larger layer");
			Fitter fitter;
			const CameraMotion r = fitter.Fit(f.Input(kPairSeconds, 5));
			ExpectLargerLayerPublished("70% object", r, PanModel(-30, 8), PanModel(12, 0), f, kTol * f.Diagonal());
		}

		// ---- overlays ----
		TEST_METHOD(StaticLogoOverPan)
		{
			const Params truth = Pan4K();
			for (int guarded = 0; guarded < 2; ++guarded)
			{
				Field f(Grid4K());
				f.FromModel(truth);
				f.AddNoise(0.05, 50);
				f.AddLogo(10, 8, 4, 4, guarded == 1);
				Fitter fitter;
				const CameraMotion r = fitter.Fit(f.Input(kPairSeconds, 5));
				const std::string tag = guarded ? "logo guarded" : "logo unguarded";
				Require(r.valid && r.confidence >= 0.5 && ModelError(r, truth, f.picture) < kTol, Fmt(tag.c_str(), r));
				Require(CountLabelInRect(r, f, 10, 8, 4, 4, Label::Overlay) == 16, Fmt(tag.c_str(), r) + " overlay blocks");
				// Only a text guard excludes; an unguarded static logo is an Overlay that stays searchable.
				const BlockData& bd = *r.blocks;
				int excluded = 0;
				for (int y = 8; y < 12; ++y)
					for (int x = 10; x < 14; ++x)
						excluded += bd.excluded[static_cast<size_t>(y) * bd.gridW + x];
				Require(excluded == (guarded ? 16 : 0), Fmt(tag.c_str(), r) + " excluded flag");
				Require(bd.absThresholdPx > 0.0f && bd.relThreshold > 0.0f, Fmt(tag.c_str(), r) + " stored thresholds");
			}
		}

		TEST_METHOD(CreditsOverStaticPicture)
		{
			Field f(Grid4K());
			f.FromModel(PanModel(0, 0));
			f.AddNoise(0.02, 51);
			f.AddTextTiles(60, 90, 120, 6, 52);
			Fitter fitter;
			const CameraMotion r = fitter.Fit(f.Input(kPairSeconds, 5));
			Require(r.valid && r.confidence >= 0.5, Fmt("credits", r));
			Require(ModelError(r, PanModel(0, 0), f.picture) < kTol, Fmt("credits model", r));
			Require(CountLabelInRect(r, f, 60, 90, 120, 6, Label::Overlay) == 120 * 6, Fmt("credits overlay", r));
			{
				const BlockData& bd = *r.blocks;
				int excluded = 0;
				for (int x = 60; x < 180; ++x) excluded += bd.excluded[static_cast<size_t>(90) * bd.gridW + x];
				Require(excluded == 120, Fmt("credits", r) + " guarded tiles excluded");
			}
		}

		TEST_METHOD(LetterboxWithPan)
		{
			const Params truth = Pan4K();
			Field plain(Grid4K());
			plain.FromModel(truth);
			plain.AddNoise(0.05, 53);
			Field bars(Grid4K());
			bars.FromModel(truth);
			bars.AddNoise(0.05, 53);
			bars.AddBars(17, 17);
			Fitter fp, fb;
			PairInput inPlain = plain.Input(kPairSeconds, 5);
			inPlain.picture = bars.picture;   // same active picture, bars carry the model's vectors
			const CameraMotion rp = fp.Fit(inPlain);
			const CameraMotion rb = fb.Fit(bars.Input(kPairSeconds, 5));
			Require(rb.valid && rb.confidence >= 0.5, Fmt("bars", rb));
			Require(ModelError(rb, truth, bars.picture) < kTol, Fmt("bars model", rb));
			Require(MaxCornerDifference(rb.params, rp.params, bars.picture) < kTol, Fmt("bars vs no bars", rb) + " / " + Fmt("plain", rp));
			Require(CountLabelInRect(rb, bars, 0, 0, bars.gridW, 17, Label::Overlay) == bars.gridW * 17, Fmt("bars top", rb));
			Require(CountLabelInRect(rb, bars, 0, bars.gridH - 17, bars.gridW, 17, Label::Overlay) == bars.gridW * 17, Fmt("bars bottom", rb));
		}

		// ---- temporal behaviour ----
		TEST_METHOD(HandheldShakeTracksEveryFrame)
		{
			const GridSpec g = Grid4K();
			SplitMix64 rng(60);
			Fitter fitter;
			for (int i = 0; i < 60; ++i)
			{
				const Params truth = ShakeModel(rng, g.w * g.blockSize);
				Field f(g);
				f.FromModel(truth);
				f.AddNoise(0.05, 100 + i);
				const CameraMotion r = fitter.Fit(f.Input(1.0 / 60, 10 + i));
				const std::string tag = "shake frame " + std::to_string(i);
				Require(r.valid, Fmt(tag.c_str(), r));
				Require(r.confidence >= 0.5, Fmt(tag.c_str(), r));
				const double err = ModelError(r, truth, f.picture);
				Require(err < kTol, Fmt(tag.c_str(), r) + " err=" + std::to_string(err));
			}
		}

		TEST_METHOD(PulldownRatesAgree)
		{
			// The same camera motion per second over a 1/24 and a 2.5/24 pair gives equal rates.
			const double logScaleRate = 0.4, angleRate = 0.12, txRate = 90, tyRate = -30;
			SimilarityRates rates;
			rates.logScale = logScaleRate; rates.angle = angleRate; rates.tx = txRate; rates.ty = tyRate;
			const double secs[2] = { 1.0 / 24, 2.5 / 24 };
			CameraMotion rec[2];
			for (int i = 0; i < 2; ++i)
			{
				Field f(Grid4K());
				Params p = FromSimilarity(rates, secs[i]);
				p.type = ModelType::Similarity;
				f.FromModel(p);
				
				Fitter fitter;
				rec[i] = fitter.Fit(f.Input(secs[i], 5));
				Require(rec[i].valid && rec[i].confidence >= 0.5, Fmt("pulldown", rec[i]));
			}
			auto rel = [](double a, double b) { return std::fabs(a - b) / std::max(1e-9, std::max(std::fabs(a), std::fabs(b))); };
			Require(rel(rec[0].rates.logScale, rec[1].rates.logScale) < kTol, "logScale rate " + std::to_string(rec[0].rates.logScale) + " vs " + std::to_string(rec[1].rates.logScale));
			Require(rel(rec[0].rates.angle, rec[1].rates.angle) < kTol, "angle rate " + std::to_string(rec[0].rates.angle) + " vs " + std::to_string(rec[1].rates.angle));
			Require(rel(rec[0].rates.tx, rec[1].rates.tx) < kTol, "tx rate " + std::to_string(rec[0].rates.tx) + " vs " + std::to_string(rec[1].rates.tx));
			Require(rel(rec[0].rates.ty, rec[1].rates.ty) < kTol, "ty rate " + std::to_string(rec[0].rates.ty) + " vs " + std::to_string(rec[1].rates.ty));
		}

		TEST_METHOD(ZeroPairSecondsIsNoInput)
		{
			Field f(Grid4K());
			f.FromModel(Pan4K());
			Fitter fitter;
			PairInput bad = f.Input(0.0, 5);
			CameraMotion r = fitter.Fit(bad);
			Require(r.reason == Reason::NoInput && !r.valid, Fmt("zero seconds", r));
			bad.pairSeconds = -1.0 / 24;
			r = fitter.Fit(bad);
			Require(r.reason == Reason::NoInput && !r.valid, Fmt("negative seconds", r));
		}

		// ---- forward / backward ----
		TEST_METHOD(BackwardConsistencyAndCorruption)
		{
			const Params truth = ZoomModel(1.02);
			Field good(Grid4K());
			good.FromModel(truth, true);
			good.AddNoise(0.05, 80);
			Fitter fg;
			const CameraMotion rg = fg.Fit(good.Input(kPairSeconds, 5));
			Require(rg.valid && rg.signals.haveBackward && rg.signals.inverse > 0.8, Fmt("backward consistent", rg));

			Field bad(Grid4K());
			bad.FromModel(truth, true);
			bad.AddNoise(0.05, 80);
			bad.CorruptBackward(30, 81);
			Fitter fb;
			const CameraMotion rb = fb.Fit(bad.Input(kPairSeconds, 5));
			Require(rb.signals.haveBackward && rb.signals.inverse < 0.4, Fmt("backward corrupt", rb));
			Require(rb.confidence < rg.confidence, Fmt("backward corrupt", rb) + " vs " + std::to_string(rg.confidence));
		}

		// ---- determinism ----
		TEST_METHOD(DeterministicRecords)
		{
			Field f(Grid4K());
			f.FromModel(PerspectiveModel(3840.0, 3.0, -2.0), true);
			f.AddNoise(0.2, 90);
			f.AddObject(100, 60, 6, 4, -20, 15);
			f.AddTinyObject(30, 30, 1, -70, 50);
			f.SetPixelResidual(70, 70, 0.05);
			Config cfg;
			cfg.objects = true;
			Fitter f1(cfg), f2(cfg);
			const PairInput in = f.Input(kPairSeconds, 5);
			const CameraMotion a = f1.Fit(in);
			const CameraMotion b = f2.Fit(in);
			Require(SameParams(a.params, b.params), "params differ");
			Require(a.confidence == b.confidence && a.hypotheses == b.hypotheses && a.samples == b.samples && a.reason == b.reason, "scalars differ");
			Require(SameSignals(a.signals, b.signals), "signals differ");
			Require(SameBlocks(a, b), "block data differ");
			Require(a.objects.size() == b.objects.size(), "object count differs");
			for (size_t i = 0; i < a.objects.size(); ++i)
				Require(a.objects[i].id == b.objects[i].id && std::memcmp(a.objects[i].h, b.objects[i].h, sizeof(a.objects[i].h)) == 0, "object differs");
		}

		// ---- generations ----
		static void GenerationChange(bool resync)
		{
			Field f(Grid4K());
			f.FromModel(Pan4K());
			f.AddNoise(0.05, 110);
			Fitter fitter;
			for (int i = 0; i < 3; ++i) fitter.Fit(f.Input(kPairSeconds, 5 + i));
			const CameraMotion warm = fitter.Fit(f.Input(kPairSeconds, 8));

			PairInput changed = f.Input(kPairSeconds, 9);
			if (resync) changed.resyncGeneration = 1; else changed.rebaseGeneration = 1;
			const CameraMotion after = fitter.Fit(changed);
			Fitter fresh;
			const CameraMotion cold = fresh.Fit(changed);
			Logger::WriteMessage((Fmt("warm", warm) + " | " + Fmt("after change", after) + " | " + Fmt("cold", cold)).c_str());
			Require(after.valid, Fmt("after change", after));
			Require(after.hypotheses == cold.hypotheses, Fmt("after change", after) + " cold hyp=" + std::to_string(cold.hypotheses));
			Require(warm.hypotheses <= cold.hypotheses, Fmt("warm", warm));
			Require(after.resyncGeneration == changed.resyncGeneration && after.rebaseGeneration == changed.rebaseGeneration, "generation not carried");

			// Too few samples straight after another change: GenerationReset, not TooFewSamples.
			Field sparse(Grid4K());
			sparse.FromModel(Pan4K());
			sparse.SetUntrusted(0, 0, sparse.gridW, sparse.gridH, 1.0);
			sparse.trust[sparse.Index(5, 5)] = 1.0f;
			sparse.trust[sparse.Index(50, 50)] = 1.0f;
			sparse.trust[sparse.Index(100, 100)] = 1.0f;
			PairInput again = sparse.Input(kPairSeconds, 10);
			again.resyncGeneration = changed.resyncGeneration + (resync ? 1 : 0);
			again.rebaseGeneration = changed.rebaseGeneration + (resync ? 0 : 1);
			const CameraMotion rr = fitter.Fit(again);
			Require(!rr.valid && rr.reason == Reason::GenerationReset, Fmt("sparse after change", rr));
			Require(rr.resyncGeneration == again.resyncGeneration && rr.rebaseGeneration == again.rebaseGeneration, "sparse generation not carried");
			// Same sparse field without a change: plain TooFewSamples.
			const CameraMotion plain = fitter.Fit(again);
			Require(!plain.valid && plain.reason == Reason::TooFewSamples, Fmt("sparse without change", plain));
		}
		TEST_METHOD(ResyncGenerationResetsState) { GenerationChange(true); }
		TEST_METHOD(RebaseGenerationResetsState) { GenerationChange(false); }

		// ---- deadline ----
		TEST_METHOD(DeadlineMissAndNoClock)
		{
			Field f(Grid4K());
			f.FromModel(Pan4K());
			SplitMix64 rng(119);
			for (int y = 0; y + 1 < f.gridH; y += 2)
				for (int x = 0; x + 1 < f.gridW; x += 2)
					if (rng.Unit() < 0.45)
						f.AddObject(x, y, 2, 2, (rng.Unit() - 0.5) * 80, (rng.Unit() - 0.5) * 80);
			f.AddNoise(0.3, 120);
			PairInput in = f.Input(kPairSeconds, 5);
			in.deadlineMicros = 1;

			// A deadline that has passed when the fit completes yields no model (valid=false,
			// DeadlineMissed); the hypothesis search is also truncated once the deadline has passed.
			Config cfg;
			cfg.clock = &FakeClock;
			g_fakeNow = 0;
			Fitter late(cfg);
			const CameraMotion r = late.Fit(in);

			Fitter noClock;   // clock == nullptr: the deadline is not enforced
			const CameraMotion ok = noClock.Fit(in);
			Logger::WriteMessage((Fmt("deadline", r) + " | " + Fmt("no clock", ok)).c_str());
			Require(ok.valid && ok.reason != Reason::DeadlineMissed, Fmt("no clock", ok));
			Require(ok.hypotheses > 100, Fmt("no clock full search", ok));
			Require(r.hypotheses < ok.hypotheses, Fmt("deadline truncated the search", r) + " vs " + std::to_string(ok.hypotheses));
			Require(!r.valid && r.reason == Reason::DeadlineMissed && r.confidence == 0, Fmt("deadline missed -> no model", r));
		}

		// ---- object tracker through the fitter ----
		TEST_METHOD(ObjectsPersistentIds)
		{
			Config cfg;
			cfg.objects = true;
			Fitter fitter(cfg);
			std::vector<uint8_t> idsPerFrame[2];
			for (int i = 0; i < 2; ++i)
			{
				Field f(Grid4K());
				f.FromModel(Pan4K());
				f.AddNoise(0.05, 130 + i);
				f.AddObject(30 + i, 20, 24, 16, -25, 14);
				f.AddObject(170 - i, 90, 24, 16, 30, -22);
				const CameraMotion r = fitter.Fit(f.Input(kPairSeconds, 5 + i));
				Require(r.valid, Fmt("objects", r));
				Require(r.objects.size() == 2, Fmt("objects", r) + " count=" + std::to_string(r.objects.size()));
				for (const ObjectModel& o : r.objects) idsPerFrame[i].push_back(o.id);
				std::sort(idsPerFrame[i].begin(), idsPerFrame[i].end());
			}
			Require(idsPerFrame[0] == idsPerFrame[1], "object ids not persistent");
			Require(idsPerFrame[0][0] != 0 && idsPerFrame[0][1] != 0, "object id zero");

			Fitter off;   // objects == false
			Field f(Grid4K());
			f.FromModel(Pan4K());
			f.AddObject(30, 20, 24, 16, -25, 14);
			const CameraMotion r = off.Fit(f.Input(kPairSeconds, 5));
			Require(r.objects.empty(), Fmt("objects off", r));
		}

		// ---- model type step-down on the early-exit path ----
		TEST_METHOD(HomographyStepsDownWhenTheMotionBecomesAPurePan)
		{
			// Perspective strength fades out over a few pairs (so every pair's previous model is a good start and the
			// early-exit path is taken), then the motion is a pure pan: the model must relax by one type per pair.
			const GridSpec g = Grid4K();
			const double W = g.w * g.blockSize;
			auto model = [&](double a)
			{
				const double h[9] = { 1, 0, 3.0, 0, 1, -2.0, 0.04 / W * a, 0.02 / W * a, 1 };
				return MakeParams(a > 0 ? ModelType::Homography : ModelType::Translation, h);
			};
			const double strength[] = { 1.0, 0.6, 0.3, 0.1, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0 };
			Fitter fitter;
			std::string types;
			int firstLow = -1, firstZero = -1, sawHomography = 0;
			for (int i = 0; i < 10; ++i)
			{
				Field f(g);
				f.FromModel(model(strength[i]));
				f.AddNoise(0.05, 300 + i);
				const CameraMotion r = fitter.Fit(f.Input(kPairSeconds, 5 + i));
				const std::string tag = "pair " + std::to_string(i);
				Require(r.valid && r.confidence >= 0.5, Fmt(tag.c_str(), r));
				Require(ModelError(r, model(strength[i]), f.picture) < kTol, Fmt(tag.c_str(), r));
				types += std::to_string(static_cast<int>(r.params.type));
				if (r.params.type == ModelType::Homography) sawHomography = 1;
				if (strength[i] == 0.0)
				{
					if (firstZero < 0) firstZero = i;
					if (firstLow < 0 && static_cast<int>(r.params.type) <= kSim) firstLow = i;
				}
			}
			Logger::WriteMessage(("CAMERA_STEPDOWN model types per pair (1 trans, 2 sim, 3 affine, 4 homography): " + types + "\n").c_str());
			Require(sawHomography == 1, "the sequence never reached a homography: " + types);
			Require(firstLow >= 0 && firstLow - firstZero <= 3, "the model did not relax to Similarity or Translation within 4 pure-pan pairs: " + types);
		}

		// ---- recycled block data while an earlier record is held ----
		struct Snapshot
		{
			double h[9];
			double confidence;
			std::vector<uint8_t> label, objectId, tinyMover, excluded;
			std::vector<float> resX, resY, modelX, modelY;
			float absThr, relThr;
			explicit Snapshot(const CameraMotion& r)
			{
				std::memcpy(h, r.params.h, sizeof(h));
				confidence = r.confidence;
				const BlockData& b = *r.blocks;
				label = b.label; objectId = b.objectId; tinyMover = b.tinyMover; excluded = b.excluded;
				resX = b.resX; resY = b.resY; modelX = b.modelX; modelY = b.modelY;
				absThr = b.absThresholdPx; relThr = b.relThreshold;
			}
			bool operator==(const Snapshot& o) const
			{
				return std::memcmp(h, o.h, sizeof(h)) == 0 && std::memcmp(&confidence, &o.confidence, sizeof(confidence)) == 0 &&
					label == o.label && objectId == o.objectId && tinyMover == o.tinyMover && excluded == o.excluded &&
					resX == o.resX && resY == o.resY && modelX == o.modelX && modelY == o.modelY &&
					std::memcmp(&absThr, &o.absThr, 4) == 0 && std::memcmp(&relThr, &o.relThr, 4) == 0;
			}
		};

		static Field PairFor(int i)
		{
			Field f(Grid4K());
			f.FromModel(PanModel(10.0 + 0.7 * i, -4.0 + 0.3 * i));
			f.AddNoise(0.05, 400 + i);
			if (i % 2 == 1) f.AddObject(100 + i, 60, 6, 4, -20, 15);
			if (i % 3 == 0) f.AddLogo(10, 8, 4, 4, false);
			return f;
		}

		TEST_METHOD(HeldRecordSurvivesPoolRecyclingAndRefitIsBitwiseEqual)
		{
			std::vector<Snapshot> first;
			Fitter fitter;
			CameraMotion held;
			std::vector<const BlockData*> addresses;
			for (int i = 0; i < 6; ++i)
			{
				Field f = PairFor(i);
				CameraMotion r = fitter.Fit(f.Input(kPairSeconds, 5 + i));
				Require(r.valid && r.blocks != nullptr, Fmt("pair", r));
				first.push_back(Snapshot(r));
				if (i == 0)
					held = r;   // HOLD pair 1's record (keeps its BlockData alive); the rest are dropped
				else
					addresses.push_back(r.blocks.get());
			}
			Require(held.blocks != nullptr, "held record has blocks");
			for (const BlockData* a : addresses)
				Require(a != held.blocks.get(), "a held BlockData was recycled");
			// Pool recycling happened for the unheld records: fewer distinct buffers than records.
			std::set<const BlockData*> distinct(addresses.begin(), addresses.end());
			Require(distinct.size() < addresses.size(), "no BlockData was recycled (" + std::to_string(distinct.size()) + " distinct of " +
				std::to_string(addresses.size()) + ")");
			// The held record is bitwise what it was right after fitting.
			Require(Snapshot(held) == first[0], "the held record's blocks changed after pool recycling");

			// A fresh Fitter over the same sequence gives bitwise-equal records for every pair.
			Fitter again;
			for (int i = 0; i < 6; ++i)
			{
				Field f = PairFor(i);
				const CameraMotion r = again.Fit(f.Input(kPairSeconds, 5 + i));
				Require(Snapshot(r) == first[static_cast<size_t>(i)], "refit differs at pair " + std::to_string(i));
			}
		}

		// Gemini SHOULD-3 (69d48423c): with the full-resolution final refine the signals Finish publishes are rebuilt on the REFINED model.
		// Sampling keeps the highest-trust block of every 5 x 5 cell, here the lattice blocks (bx and by multiples of 4, trust 1, vector
		// M_a: one lies in every cell). Every other block (trust 0.3) is 0.5 px away from M_a. The sampled fit is M_a exactly (zero
		// residual, precision 1); the refine over every cell, weighted by trust, moves toward the bulk. Before the fix the published
		// precision/inlier signals were still those of M_a on the sampled blocks (rms 0, precision 1.0); after it they are measured
		// against the published, moved model, so the sampled blocks show the shift as a residual and the precision falls.
		TEST_METHOD(FullFinalRefineRefreshesSignalsForPublishedModel)
		{
			const double ax = 6.0, ay = -2.0;
			Field f(Grid4K());
			f.FromModel(PanModel(ax, ay));
			for (int y = 0; y < f.gridH; ++y)
				for (int x = 0; x < f.gridW; ++x)
				{
					const size_t i = f.Index(x, y);
					if (x % 4 == 0 && y % 4 == 0)
						f.trust[i] = 1.0f;
					else
					{
						f.fx[i] = static_cast<float>(ax + 0.5);
						f.trust[i] = 0.3f;
					}
				}
			PairInput in = f.Input(kPairSeconds, 5);
			Fitter plain;
			const CameraMotion s = plain.Fit(in);
			Require(s.valid && s.finalRefineCells == 0, "premise: the sampled fit has no full refine: " + Describe(s));
			Require(s.signals.precision > 0.97, "premise: the sampled fit is M_a on its own samples, precision " + std::to_string(s.signals.precision));
			in.fullFinalRefine = true;
			Fitter full;
			const CameraMotion r = full.Fit(in);
			Require(r.valid && r.finalRefineCells > 0, "premise: the full final refine ran: " + Describe(r));
			double dx = 0, dy = 0;
			Displacement(r.params, 0.0, 0.0, &dx, &dy);
			const double shift = std::sqrt((dx - ax) * (dx - ax) + (dy - ay) * (dy - ay));
			Require(shift >= 0.25 && shift <= 0.55, "premise: the refine moved the model toward the bulk by " + std::to_string(shift) + " px: " + Describe(r));
			// The signal must be the one measured on the sampled blocks against the PUBLISHED model: rms = shift for every sampled block.
			const double expected = 1.0 / (1.0 + (shift / (2.0 * 0.25)) * (shift / (2.0 * 0.25)));
			Require(r.signals.precision < 0.9, "stale signal: precision still " + std::to_string(r.signals.precision) + " after a refine of " + std::to_string(shift) + " px");
			Require(std::fabs(r.signals.precision - expected) < 0.1, "precision " + std::to_string(r.signals.precision) + " vs the published-model value "
				+ std::to_string(expected));
			Require(r.signals.precision < s.signals.precision, "the full refine reports the shift the sampled fit cannot see");
		}

		// ---- Camera R&D Mechanism 3 (3A + 3B): inliers-only step/1-hinge bend guard, order-invariant Rayleigh Voronoi EM & Identity rival ----

		TEST_METHOD(StepBend_TwoLayerOutliers_DoesNotCollapseGenuineHomography)
		{
			// 3A: inliers-only step/hinge guard preserves genuine Homography & Similarity in the presence of coherent outliers.
			const Params trueHom = PerspectiveModel(3840.0, 5.0, -3.0);
			Field fHom(Grid4K());
			fHom.FromModel(trueHom);
			const int rightObjX = static_cast<int>(0.76 * fHom.gridW);
			fHom.AddObject(rightObjX, 0, fHom.gridW - rightObjX, fHom.gridH, -18.0, 12.0);
			fHom.AddNoise(0.12, 1001);

			const double mildH[9] = { 1.0, 0.0, 4.0, 0.0, 1.0, -2.0, 0.0010 / 3840.0, 0.0005 / 3840.0, 1.0 };
			const Params mildHom = MakeParams(ModelType::Homography, mildH);
			Field fHom2(Grid4K());
			fHom2.FromModel(mildHom);
			fHom2.AddObject(rightObjX, 0, fHom2.gridW - rightObjX, fHom2.gridH, -14.0, 9.0);
			fHom2.AddNoise(0.10, 1004);

			// In-test negative control: all-sample 2-Similarity step check on mildHom sees massive spurious drop from the outlier quartile.
			{
				const std::vector<SplitSample> raw = SplitSamples(fHom2, Config());
				std::vector<Sample> ss;
				ss.reserve(raw.size());
				for (const SplitSample& r : raw) ss.push_back(Sample{ r.x, r.y, r.dx, r.dy, r.w });
				std::sort(ss.begin(), ss.end(), [](const Sample& a, const Sample& b) { return a.x < b.x; });
				const size_t M = ss.size(), cut = (M * 3u) / 4u;
				const double absThr = 0.75, rel = 0.05;
				auto msac = [&](const Params& p, size_t lo, size_t hi)
				{
					double cost = 0.0;
					for (size_t i = lo; i < hi; ++i)
					{
						double dx = 0, dy = 0;
						Displacement(p, ss[i].x, ss[i].y, &dx, &dy);
						const double ex = ss[i].dx - dx, ey = ss[i].dy - dy;
						const double r2 = ex * ex + ey * ey;
						const double t2 = std::max(absThr * absThr, rel * rel * (dx * dx + dy * dy));
						cost += ss[i].w * (r2 < t2 ? r2 : t2);
					}
					return cost;
				};
				std::vector<Sample> hiInl;
				for (size_t i = cut; i < M; ++i)
					if (ss[i].dx < 0.0) hiInl.push_back(ss[i]);
				Params hiS, loS;
				Require(FitWeighted(ModelType::Similarity, hiInl.data(), static_cast<int>(hiInl.size()), 0.5 * fHom2.Diagonal(), hiS), "negCtrl hiS");
				Require(FitWeighted(ModelType::Similarity, ss.data(), static_cast<int>(cut), 0.5 * fHom2.Diagonal(), loS), "negCtrl loS");
				hiS.type = loS.type = ModelType::Similarity;
				const double cPlaneAll = msac(mildHom, 0, M);
				const double cStepAll = msac(loS, 0, cut) + msac(hiS, cut, M);
				Require((cPlaneAll - cStepAll) / cPlaneAll > 0.02, "negative control: all-sample step check must trigger on outlier quartile");
			}

			// Regression 1A: genuine Similarity + coherent movers must not be rejected by IsStepBendUpgrade.
			const Params trueSim = SimilarityModel(1.00055, 0.00035, 3.0, -1.5);
			Field fSim(Grid4K());
			fSim.FromModel(trueSim);
			fSim.AddObject(0, 0, static_cast<int>(0.08 * fSim.gridW), fSim.gridH, 14.0, -6.0);
			const int rightSimX = static_cast<int>(0.78 * fSim.gridW);
			fSim.AddObject(rightSimX, 0, fSim.gridW - rightSimX, fSim.gridH, -16.0, 9.0);
			fSim.AddNoise(0.08, 1002);

			Fitter fitHom, fitHom2, fitSim;
			const CameraMotion rHom = fitHom.Fit(fHom.Input(kPairSeconds, 10));
			const CameraMotion rHom2 = fitHom2.Fit(fHom2.Input(kPairSeconds, 11));
			const CameraMotion rSim = fitSim.Fit(fSim.Input(kPairSeconds, 12));
			Require(rHom.valid && rHom.reason == Reason::Ok && rHom.params.type == ModelType::Homography
				&& ModelError(rHom, trueHom, fHom.picture) * fHom.Diagonal() < 0.5 && fitHom.BendStepRejected() == 0,
				"genuine Homography preserved: " + Describe(rHom));
			Require(rHom2.valid && rHom2.reason == Reason::Ok && rHom2.params.type == ModelType::Homography
				&& ModelError(rHom2, mildHom, fHom2.picture) * fHom2.Diagonal() < 0.5 && fitHom2.BendStepRejected() == 0,
				"mild Homography preserved: " + Describe(rHom2));
			Require(rSim.valid && rSim.reason == Reason::Ok && rSim.params.type == ModelType::Similarity
				&& ModelError(rSim, trueSim, fSim.picture) * fSim.Diagonal() < 0.5 && fitSim.BendStepRejected() == 0,
				"genuine Similarity preserved (Regression 1A): " + Describe(rSim));
		}

		TEST_METHOD(StepBend_MildStepAndSmoothSigmoidRamp_RejectsBentAffine)
		{
			// 3A-1 (3.1-B): Mild 0.90 px step (> absThr = 0.75 px, still absorbed 100% inside Affine's band)
			// rejected by 5-DOF 2-Translation.
			Field fMild(Grid4K());
			fMild.FromModel(PanModel(0.0, 0.0));
			const int midX = fMild.gridW / 2;
			fMild.AddObject(midX, 0, fMild.gridW - midX, fMild.gridH, 0.90, 0.0);
			fMild.AddNoise(0.04, 2001);
			PairInput inMild = fMild.Input(kPairSeconds, 20);
			inMild.precisionPx = 0.25;
			// Negative control: without bend guard, bent Affine beats Translation by >50% on all samples.
			const std::vector<SplitSample> mildSamples = SplitSamples(fMild, Config());
			Params mildAff, mildTr;
			{
				std::vector<Sample> ms;
				ms.reserve(mildSamples.size());
				for (const SplitSample& s : mildSamples) ms.push_back({ s.x, s.y, s.dx, s.dy, s.w });
				Require(FitWeighted(ModelType::Affine, ms.data(), static_cast<int>(ms.size()), 0.5 * fMild.Diagonal(), mildAff), "fit Affine");
				Require(FitWeighted(ModelType::Translation, ms.data(), static_cast<int>(ms.size()), 0.5 * fMild.Diagonal(), mildTr), "fit Translation");
			}
			mildAff.type = ModelType::Affine;
			mildTr.type = ModelType::Translation;
			double affCost = 0.0, trCost = 0.0;
			for (const SplitSample& s : mildSamples)
			{
				double ax = 0, ay = 0, tx = 0, ty = 0;
				Displacement(mildAff, s.x, s.y, &ax, &ay);
				Displacement(mildTr, s.x, s.y, &tx, &ty);
				affCost += s.w * ((s.dx - ax) * (s.dx - ax) + (s.dy - ay) * (s.dy - ay));
				trCost += s.w * ((s.dx - tx) * (s.dx - tx) + (s.dy - ty) * (s.dy - ty));
			}
			Require(trCost > 0.0 && (trCost - affCost) / trCost > 0.50, "negative control: bent Affine beats Translation >50%");
			Fitter fitMild;
			const CameraMotion rMild = fitMild.Fit(inMild);
			Require(rMild.valid && rMild.params.type < ModelType::Affine && fitMild.BendStepRejected() > 0,
				"mild 0.90 px step must reject bent Affine/Homography: " + Describe(rMild));

			// 3A-3: Wide smooth NVOF sigmoid ramp rejected by 3-DOF 1-Hinge piecewise-linear ramp guard.
			Field fSig(Grid4K());
			for (int y = 0; y < fSig.gridH; ++y)
				for (int x = 0; x < fSig.gridW; ++x)
				{
					double cx = 0, cy = 0;
					fSig.Centre(x, y, &cx, &cy);
					const double u = cx / 3840.0;
					fSig.fx[fSig.Index(x, y)] = static_cast<float>(2.4 / (1.0 + std::exp(-9.0 * (u - 0.20))));
					fSig.fy[fSig.Index(x, y)] = 0.0f;
				}
			fSig.AddNoise(0.04, 2002);
			PairInput inSig = fSig.Input(kPairSeconds, 21);
			inSig.precisionPx = 0.25;
			Fitter fitSig;
			const CameraMotion rSig = fitSig.Fit(inSig);
			Require(rSig.valid && rSig.params.type < ModelType::Affine && fitSig.BendHingeRejected() > 0,
				"smooth sigmoid ramp must reject bent Affine/Homography via 1-Hinge: " + Describe(rSig));
		}

		TEST_METHOD(StepBend_TruePlanarMonteCarlo_ZeroFalseRejections)
		{
			// 3A Monte Carlo: 200 true planar Affines (100) + Homographies (100) -> 0/200 false rejections.
			auto gauss = [](SplitMix64& r) { double u = r.Unit(); if (u < 1e-12) u = 1e-12; return std::sqrt(-2.0 * std::log(u)) * std::cos(2.0 * 3.14159265358979323846 * r.Unit()); };
			auto addGaussRect = [&](Field& fld, int x0, int y0, int x1, int y1, double sigma, uint64_t seed) {
				SplitMix64 gr(seed);
				for (int y = y0; y < y1; ++y) for (int x = x0; x < x1; ++x) { const size_t i = fld.Index(x, y); fld.fx[i] += static_cast<float>(gauss(gr) * sigma); fld.fy[i] += static_cast<float>(gauss(gr) * sigma); }
			};
			SplitMix64 rng(3003);
			int falseRej = 0, naiveFalseRej = 0;
			GridSpec g; g.w = 120; g.h = 68; g.blockSize = 16.0;
			for (int t = 0; t < 200; ++t)
			{
				Field f(g);
				Params truth;
				const double W = f.picture.Width();
				const bool isHom = (t >= 100);
				if (!isHom)
				{
					const double sx = 1.0 + (rng.Unit() < 0.5 ? 1.0 : -1.0) * (0.004 + 0.006 * rng.Unit());
					const double sy = 1.0 + (rng.Unit() < 0.5 ? 1.0 : -1.0) * (0.004 + 0.006 * rng.Unit());
					const double shx = (rng.Unit() < 0.5 ? 1.0 : -1.0) * (0.004 + 0.006 * rng.Unit());
					const double shy = (rng.Unit() - 0.5) * 0.004;
					const double h[9] = { sx, shx, (rng.Unit() - 0.5) * 20.0, shy, sy, (rng.Unit() - 0.5) * 12.0, 0.0, 0.0, 1.0 };
					truth = MakeParams(ModelType::Affine, h);
				}
				else
				{
					const double h6 = (rng.Unit() < 0.5 ? 1.0 : -1.0) * (0.03 + 0.04 * rng.Unit()) / W;
					const double h7 = (rng.Unit() - 0.5) * 0.04 / W;
					const double h[9] = { 1.0, 0.0, (rng.Unit() - 0.5) * 16.0, 0.0, 1.0, (rng.Unit() - 0.5) * 10.0, h6, h7, 1.0 };
					truth = MakeParams(ModelType::Homography, h);
				}
				f.FromModel(truth);
				addGaussRect(f, 0, 0, f.gridW, f.gridH, 0.18, 31000ull + static_cast<uint64_t>(t));
				PairInput in = f.Input(kPairSeconds, 300ull + static_cast<uint64_t>(t));
				in.precisionPx = 0.25;
				Fitter fitter;
				const CameraMotion r = fitter.Fit(in);
				if (fitter.BendStepRejected() + fitter.BendHingeRejected() > 0) ++falseRej;
				Require(r.valid && r.reason == Reason::Ok && r.confidence >= 0.5
					&& r.params.type >= (isHom ? ModelType::Homography : ModelType::Affine)
					&& ModelError(r, truth, f.picture) * f.Diagonal() < 0.75,
					"planar trial " + std::to_string(t) + ": " + Describe(r));

				// In-test negative control: unpenalized 2-half residual-shift MSAC split (no complexity penalty / SE floor)
				// strictly reduces MSAC cost on noisy planes when the two halves fit independent residual means.
				const std::vector<SplitSample> ss = SplitSamples(f, Config());
				const double tau2 = (2.5 * 0.25) * (2.5 * 0.25);
				double mLoX = 0, mLoY = 0, mHiX = 0, mHiY = 0; int nLo = 0, nHi = 0;
				double cPlane = 0.0;
				for (const SplitSample& s : ss)
				{
					double dx = 0, dy = 0; Displacement(r.params, s.x, s.y, &dx, &dy);
					const double rx = s.dx - dx, ry = s.dy - dy;
					cPlane += std::min(rx * rx + ry * ry, tau2);
					if (s.x < 0.0) { mLoX += rx; mLoY += ry; ++nLo; } else { mHiX += rx; mHiY += ry; ++nHi; }
				}
				if (nLo > 0 && nHi > 0)
				{
					mLoX /= nLo; mLoY /= nLo; mHiX /= nHi; mHiY /= nHi;
					double cSplit = 0.0;
					for (const SplitSample& s : ss)
					{
						double dx = 0, dy = 0; Displacement(r.params, s.x, s.y, &dx, &dy);
						const double rx = (s.dx - dx) - (s.x < 0.0 ? mLoX : mHiX);
						const double ry = (s.dy - dy) - (s.x < 0.0 ? mLoY : mHiY);
						cSplit += std::min(rx * rx + ry * ry, tau2);
					}
					// Derived half-quantum variance unit (0.5 * precisionPx)^2: 0/200 on a noiseless plane, >100/200 under sigma = 0.18 noise.
					const double halfQuantumVar = (0.5 * in.precisionPx) * (0.5 * in.precisionPx);
					if (cPlane - cSplit > halfQuantumVar) ++naiveFalseRej;
				}
			}
			Require(falseRej == 0, "expected 0/200 false bend rejections, got " + std::to_string(falseRej));
			Require(naiveFalseRej > 100, "negative control: naive unpenalized 2-half MSAC split must reduce cost on noisy planes");
		}

		TEST_METHOD(LayerSplit_AsymmetricNoiseCrossing_OrderInvariant_NoisyWinnerFirst)
		{
			// 3B: 56% quiet crossing Similarity boat vs 44% noisy water; order-invariant whether noisy water or boat wins RANSAC first.
			auto gauss = [](SplitMix64& r) { double u = r.Unit(); if (u < 1e-12) u = 1e-12; return std::sqrt(-2.0 * std::log(u)) * std::cos(2.0 * 3.14159265358979323846 * r.Unit()); };
			auto addGaussRect = [&](Field& fld, int x0, int y0, int x1, int y1, double sigma, uint64_t seed) {
				SplitMix64 gr(seed);
				for (int y = y0; y < y1; ++y) for (int x = x0; x < x1; ++x) { const size_t i = fld.Index(x, y); fld.fx[i] += static_cast<float>(gauss(gr) * sigma); fld.fy[i] += static_cast<float>(gauss(gr) * sigma); }
			};
			auto quantize = [](Field& fld, double q) {
				for (size_t i = 0; i < fld.Count(); ++i) { fld.fx[i] = static_cast<float>(std::floor(static_cast<double>(fld.fx[i]) / q + 0.5) * q); fld.fy[i] = static_cast<float>(std::floor(static_cast<double>(fld.fy[i]) / q + 0.5) * q); }
			};
			const Params boatTruth = SimilarityModel(1.0022, 0.0, 2.0, 0.0);
			Field f(Grid4K());
			const int splitX = static_cast<int>(0.5625 * f.gridW);
			for (int y = 0; y < f.gridH; ++y)
				for (int x = 0; x < f.gridW; ++x)
				{
					double cx = 0, cy = 0, dx = 0, dy = 0;
					f.Centre(x, y, &cx, &cy);
					if (x < splitX)
					{
						Displacement(boatTruth, cx, cy, &dx, &dy);
						f.fx[f.Index(x, y)] = static_cast<float>(dx);
						f.fy[f.Index(x, y)] = static_cast<float>(dy);
					}
					else { f.fx[f.Index(x, y)] = 0.0f; f.fy[f.Index(x, y)] = 0.0f; }
				}
			addGaussRect(f, 0, 0, splitX, f.gridH, 0.12, 4001);
			{
				SplitMix64 rng(4002);
				for (int y = 0; y < f.gridH; ++y)
					for (int x = splitX; x < f.gridW; ++x)
					{
						const double sig = (rng.Unit() < 0.55) ? 0.15 : 1.15;
						f.fx[f.Index(x, y)] += static_cast<float>(gauss(rng) * sig);
						f.fy[f.Index(x, y)] += static_cast<float>(gauss(rng) * sig);
					}
			}
			quantize(f, 0.5);

			// In-test negative control: single raised 1.80 px band exclusive gate starves the crossing boat (exBoat < exWater).
			{
				const std::vector<SplitSample> ss = SplitSamples(f, Config());
				int exB = 0, exW = 0;
				for (const SplitSample& s : ss)
				{
					double bdx = 0, bdy = 0; Displacement(boatTruth, s.x, s.y, &bdx, &bdy);
					const bool inB = (s.dx - bdx) * (s.dx - bdx) + (s.dy - bdy) * (s.dy - bdy) <= 1.80 * 1.80;
					const bool inW = s.dx * s.dx + s.dy * s.dy <= 1.80 * 1.80;
					if (inB && !inW) ++exB; else if (inW && !inB) ++exW;
				}
				Require(exB < exW, "negative control: raised single-band exclusive count must invert boat/water");
			}

			PairInput inWaterFirst = f.Input(kPairSeconds, 41);
			inWaterFirst.quantumPx = 0.5;
			inWaterFirst.haveEngineGlobal = true;
			inWaterFirst.engineGx = 0.0; inWaterFirst.engineGy = 0.0;
			Config cfgWaterFirst; cfgWaterFirst.preemptiveBudget = 1;
			Fitter fitNoisy(cfgWaterFirst), fitFresh;
			const CameraMotion rNoisy = fitNoisy.Fit(inWaterFirst);
			PairInput inFresh = f.Input(kPairSeconds, 42);
			inFresh.quantumPx = 0.5;
			const CameraMotion rFresh = fitFresh.Fit(inFresh);
			Require(rNoisy.valid && rNoisy.reason == Reason::Ok && rNoisy.confidence >= 0.5 && rNoisy.haveObjectLayer
				&& ModelError(rNoisy, boatTruth, f.picture) * f.Diagonal() < 0.6, "noisy-winner-first: " + Describe(rNoisy));
			Require(rFresh.valid && rFresh.reason == Reason::Ok && rFresh.confidence >= 0.5 && rFresh.haveObjectLayer
				&& ModelError(rFresh, boatTruth, f.picture) * f.Diagonal() < 0.6, "fresh order: " + Describe(rFresh));
		}

		TEST_METHOD(LayerSplit_AsymmetricNoiseCrossing_OrderInvariant_QuietWinnerFirst)
		{
			// 3B + 3.1-A: Under Camfix R2 (quantumPx = 0.5), estimateLayerSigma tightens clean layers down to floorPrec
			// while keeping noisy layers strictly <= f.prec (full-field f.s R2F validated), preserving order invariance.
			auto gauss = [](SplitMix64& r) { double u = r.Unit(); if (u < 1e-12) u = 1e-12; return std::sqrt(-2.0 * std::log(u)) * std::cos(2.0 * 3.14159265358979323846 * r.Unit()); };
			auto addGaussRect = [&](Field& fld, int x0, int y0, int x1, int y1, double sigma, uint64_t seed) {
				SplitMix64 gr(seed);
				for (int y = y0; y < y1; ++y) for (int x = x0; x < x1; ++x) { const size_t i = fld.Index(x, y); fld.fx[i] += static_cast<float>(gauss(gr) * sigma); fld.fy[i] += static_cast<float>(gauss(gr) * sigma); }
			};
			auto quantize = [](Field& fld, double q) {
				for (size_t i = 0; i < fld.Count(); ++i) { fld.fx[i] = static_cast<float>(std::floor(static_cast<double>(fld.fx[i]) / q + 0.5) * q); fld.fy[i] = static_cast<float>(std::floor(static_cast<double>(fld.fy[i]) / q + 0.5) * q); }
			};

			// Case 5a: 74% noisy water (3.2, 0) + 26% quiet boat (0, 0), quantumPx = 0.5 -> recovers water without runaway.
			const Params waterTruth5a = PanModel(3.2, 0.0);
			Field f5a(Grid4K());
			const int boatCols5a = static_cast<int>(0.26 * f5a.gridW);
			f5a.FromModel(waterTruth5a);
			f5a.AddObject(0, 0, boatCols5a, f5a.gridH, 0.0, 0.0);
			addGaussRect(f5a, 0, 0, boatCols5a, f5a.gridH, 0.08, 5001);
			{
				SplitMix64 wr(5002);
				for (int y = 0; y < f5a.gridH; ++y)
					for (int x = boatCols5a; x < f5a.gridW; ++x)
					{
						const double sig = (wr.Unit() < 0.55) ? 0.15 : 0.95;
						f5a.fx[f5a.Index(x, y)] += static_cast<float>(gauss(wr) * sig);
						f5a.fy[f5a.Index(x, y)] += static_cast<float>(gauss(wr) * sig);
					}
			}
			quantize(f5a, 0.5);
			PairInput in5a = f5a.Input(kPairSeconds, 50);
			in5a.quantumPx = 0.5;
			const std::vector<SplitSample> ss5a = SplitSamples(f5a, Config());
			int wTot = 0, wFloor = 0;
			for (const SplitSample& s : ss5a)
			{
				if (s.x > (boatCols5a * f5a.blockSize - f5a.picture.CentreX()))
				{
					++wTot;
					if ((s.dx - 3.2) * (s.dx - 3.2) + s.dy * s.dy <= 0.75 * 0.75) ++wFloor;
				}
			}
			Require(wTot > 0 && static_cast<double>(wFloor) / wTot < 0.75, "negative control: noisy water loses >25% at floor");
			Fitter fit5a;
			const CameraMotion r5a = fit5a.Fit(in5a);
			Require(r5a.valid && r5a.reason == Reason::Ok && r5a.confidence >= 0.5
				&& ModelError(r5a, waterTruth5a, f5a.picture) * f5a.Diagonal() < 0.6 && r5a.absThresholdPx <= 3.5,
				"5a 74/26 water: " + Describe(r5a));

			// Case 5b: 56% quiet boat crossing 0 + 44% noisy water -> quiet-first and noisy-first agree to < 0.25 px at floorThr.
			const Params boatTruth5b = SimilarityModel(1.0020, 0.0, 2.0, 0.0);
			Field f5b(Grid4K());
			const int splitX5b = static_cast<int>(0.5625 * f5b.gridW);
			for (int y = 0; y < f5b.gridH; ++y)
				for (int x = 0; x < f5b.gridW; ++x)
				{
					double cx = 0, cy = 0, dx = 0, dy = 0;
					f5b.Centre(x, y, &cx, &cy);
					if (x < splitX5b) { Displacement(boatTruth5b, cx, cy, &dx, &dy); f5b.fx[f5b.Index(x, y)] = static_cast<float>(dx); f5b.fy[f5b.Index(x, y)] = static_cast<float>(dy); }
					else { f5b.fx[f5b.Index(x, y)] = 0.0f; f5b.fy[f5b.Index(x, y)] = 0.0f; }
				}
			addGaussRect(f5b, 0, 0, splitX5b, f5b.gridH, 0.10, 5003);
			{
				SplitMix64 wr(5004);
				for (int y = 0; y < f5b.gridH; ++y)
					for (int x = splitX5b; x < f5b.gridW; ++x)
					{
						const double sig = (wr.Unit() < 0.55) ? 0.15 : 1.05;
						f5b.fx[f5b.Index(x, y)] += static_cast<float>(gauss(wr) * sig);
						f5b.fy[f5b.Index(x, y)] += static_cast<float>(gauss(wr) * sig);
					}
			}
			quantize(f5b, 0.5);
			PairInput inQuiet = f5b.Input(kPairSeconds, 51); inQuiet.quantumPx = 0.5;
			Fitter fitQuiet;
			const CameraMotion rQuiet = fitQuiet.Fit(inQuiet);
			PairInput inNoisy = f5b.Input(kPairSeconds, 52); inNoisy.quantumPx = 0.5;
			inNoisy.haveEngineGlobal = true; inNoisy.engineGx = 0.0; inNoisy.engineGy = 0.0;
			Config cfgNF; cfgNF.preemptiveBudget = 1;
			Fitter fitNoisy(cfgNF);
			const CameraMotion rNoisy = fitNoisy.Fit(inNoisy);
			const double floorThr = 3.0 * std::max(0.25, 0.5 / std::sqrt(12.0));
			Require(rQuiet.valid && rQuiet.reason == Reason::Ok && rQuiet.confidence >= 0.5
				&& ModelError(rQuiet, boatTruth5b, f5b.picture) * f5b.Diagonal() < 0.5
				&& rNoisy.valid && rNoisy.reason == Reason::Ok && rNoisy.confidence >= 0.5
				&& ModelError(rNoisy, boatTruth5b, f5b.picture) * f5b.Diagonal() < 0.5
				&& MaxCornerDifference(rQuiet.params, rNoisy.params, f5b.picture) * f5b.Diagonal() < 0.25
				&& rNoisy.absThresholdPx <= floorThr + 0.15,
				"5b order invariance: quiet=" + Describe(rQuiet) + " noisy=" + Describe(rNoisy));
		}

		TEST_METHOD(LayerSplit_Phase2MajorityBoat_RecoversCoverage)
		{
			// 3B: 61% zero-crossing Similarity boat / 39% water -> biased zEx inverts, unbiased Voronoi zVor recovers boat.
			auto gauss = [](SplitMix64& r) { double u = r.Unit(); if (u < 1e-12) u = 1e-12; return std::sqrt(-2.0 * std::log(u)) * std::cos(2.0 * 3.14159265358979323846 * r.Unit()); };
			auto addGaussRect = [&](Field& fld, int x0, int y0, int x1, int y1, double sigma, uint64_t seed) {
				SplitMix64 gr(seed);
				for (int y = y0; y < y1; ++y) for (int x = x0; x < x1; ++x) { const size_t i = fld.Index(x, y); fld.fx[i] += static_cast<float>(gauss(gr) * sigma); fld.fy[i] += static_cast<float>(gauss(gr) * sigma); }
			};
			auto quantize = [](Field& fld, double q) {
				for (size_t i = 0; i < fld.Count(); ++i) { fld.fx[i] = static_cast<float>(std::floor(static_cast<double>(fld.fx[i]) / q + 0.5) * q); fld.fy[i] = static_cast<float>(std::floor(static_cast<double>(fld.fy[i]) / q + 0.5) * q); }
			};
			const Params boatTruth = SimilarityModel(1.0012, 0.0, 0.70, 0.0);
			Field f(Grid4K());
			const int splitX = static_cast<int>(0.6125 * f.gridW);
			for (int y = 0; y < f.gridH; ++y)
				for (int x = 0; x < f.gridW; ++x)
				{
					double cx = 0, cy = 0, dx = 0, dy = 0;
					f.Centre(x, y, &cx, &cy);
					if (x < splitX)
					{
						Displacement(boatTruth, cx, cy, &dx, &dy);
						f.fx[f.Index(x, y)] = static_cast<float>(dx);
						f.fy[f.Index(x, y)] = static_cast<float>(dy);
					}
					else { f.fx[f.Index(x, y)] = 0.0f; f.fy[f.Index(x, y)] = 0.0f; }
				}
			addGaussRect(f, 0, 0, splitX, f.gridH, 0.12, 6001);
			addGaussRect(f, splitX, 0, f.gridW, f.gridH, 0.25, 6002);
			quantize(f, 1.0);

			// Negative control: biased zEx under emAbsThr = sqrt(2)*1.0 is strongly negative while zVor is >= 2.0.
			{
				const std::vector<SplitSample> ss = SplitSamples(f, Config());
				const double emT2 = 2.0;
				int exB = 0, exW = 0, vorB = 0, vorW = 0;
				for (const SplitSample& s : ss)
				{
					double bdx = 0, bdy = 0; Displacement(boatTruth, s.x, s.y, &bdx, &bdy);
					const double rb2 = (s.dx - bdx) * (s.dx - bdx) + (s.dy - bdy) * (s.dy - bdy);
					const double rw2 = s.dx * s.dx + s.dy * s.dy;
					const bool inB = rb2 <= emT2, inW = rw2 <= emT2;
					if (inB && !inW) ++exB; else if (inW && !inB) ++exW;
					if (inW && (!inB || rw2 < rb2)) ++vorW; else if (inB) ++vorB;
				}
				const double zEx = (exB - exW) / std::sqrt(static_cast<double>(std::max(1, exB + exW)));
				const double zVor = (vorB - vorW) / std::sqrt(static_cast<double>(std::max(1, vorB + vorW)));
				Require(zEx < 0.0 && zVor >= 2.0, "negative control: biased zEx must invert while zVor preserves 61% boat");
			}

			PairInput in = f.Input(kPairSeconds, 60);
			in.quantumPx = 1.0;
			Fitter fitter;
			const CameraMotion r = fitter.Fit(in);
			Require(r.valid && r.reason == Reason::Ok && r.confidence >= 0.5 && (r.verdictFlags & kVerdictLargerLayer) != 0
				&& r.haveObjectLayer && ModelError(r, boatTruth, f.picture) * f.Diagonal() < 0.6,
				"Phase2 majority boat recovered: " + Describe(r));
		}

		TEST_METHOD(ExclusiveRival_IdentityWithFloorDeparture_EntersSplitUnderRaisedBand)
		{
			// 3B: 54% stationary / 46% noisy water under raised band enters split via explicit Identity rival + floor departure;
			// 77% water / 23% stationary boat stays outside exclusiveLayerSplit.
			auto gauss = [](SplitMix64& r) { double u = r.Unit(); if (u < 1e-12) u = 1e-12; return std::sqrt(-2.0 * std::log(u)) * std::cos(2.0 * 3.14159265358979323846 * r.Unit()); };
			auto addGaussRect = [&](Field& fld, int x0, int y0, int x1, int y1, double sigma, uint64_t seed) {
				SplitMix64 gr(seed);
				for (int y = y0; y < y1; ++y) for (int x = x0; x < x1; ++x) { const size_t i = fld.Index(x, y); fld.fx[i] += static_cast<float>(gauss(gr) * sigma); fld.fy[i] += static_cast<float>(gauss(gr) * sigma); }
			};
			auto quantize = [](Field& fld, double q) {
				for (size_t i = 0; i < fld.Count(); ++i) { fld.fx[i] = static_cast<float>(std::floor(static_cast<double>(fld.fx[i]) / q + 0.5) * q); fld.fy[i] = static_cast<float>(std::floor(static_cast<double>(fld.fy[i]) / q + 0.5) * q); }
			};
			const Params statTruth = PanModel(0.0, 0.0);
			Field f7a(Grid4K());
			const int statCols = static_cast<int>(0.5417 * f7a.gridW);
			f7a.FromModel(PanModel(1.40, 0.0));
			f7a.AddObject(0, 0, statCols, f7a.gridH, 0.0, 0.0);
			addGaussRect(f7a, 0, 0, statCols, f7a.gridH, 0.32, 7001);
			addGaussRect(f7a, statCols, 0, f7a.gridW, f7a.gridH, 0.12, 7002);
			{
				SplitMix64 rng(7003);
				for (int y = 0; y < f7a.gridH; ++y)
					for (int x = statCols; x < f7a.gridW; ++x)
						if (rng.Unit() < 0.45)
						{
							const size_t i = f7a.Index(x, y);
							f7a.fx[i] += static_cast<float>(gauss(rng) * 0.90);
							f7a.fy[i] += static_cast<float>(gauss(rng) * 0.90);
						}
			}
			quantize(f7a, 0.5);

			// In-test negative control: raised 1.80 px departure band suppresses the 1.40 px stationary rival, while floor 0.75 px accepts it.
			{
				const std::vector<SplitSample> ss = SplitSamples(f7a, Config());
				double dep = 0, bRaised = 0, bFloor = 0;
				for (const SplitSample& s : ss)
				{
					const double rId2 = s.dx * s.dx + s.dy * s.dy;
					const double rW2 = (s.dx - 1.40) * (s.dx - 1.40) + s.dy * s.dy;
					if (rId2 <= 1.80 * 1.80 && rId2 < rW2) { dep += 1.40; bRaised += 1.80; bFloor += 0.75; }
				}
				Require(!(dep > bRaised) && (dep > bFloor), "negative control: raised band must suppress while floor band accepts");
			}

			PairInput in7a = f7a.Input(kPairSeconds, 70);
			in7a.quantumPx = 0.5;
			Fitter fit7a;
			const CameraMotion r7a = fit7a.Fit(in7a);
			Require(r7a.valid && r7a.reason == Reason::Ok && r7a.confidence >= 0.5
				&& (r7a.verdictFlags & kVerdictLargerLayer) != 0
				&& ModelError(r7a, statTruth, f7a.picture) * f7a.Diagonal() < 0.5,
				"54/46 enters split under raised band: " + Describe(r7a));

			// Phase 0 (77% water / 23% boat) must stay outside exclusiveLayerSplit.
			Field f7b(Grid4K());
			const int boatCols7b = static_cast<int>(0.229 * f7b.gridW);
			f7b.FromModel(PanModel(2.20, 0.0));
			f7b.AddObject(0, 0, boatCols7b, f7b.gridH, 0.0, 0.0);
			addGaussRect(f7b, 0, 0, boatCols7b, f7b.gridH, 0.10, 7006);
			addGaussRect(f7b, boatCols7b, 0, f7b.gridW, f7b.gridH, 0.18, 7007);
			quantize(f7b, 0.5);
			f7b.SetEngine(2.20, 0.0);
			PairInput in7b = f7b.Input(kPairSeconds, 72);
			in7b.quantumPx = 0.5;
			Fitter fit7b;
			const CameraMotion r7b = fit7b.Fit(in7b);
			Require(r7b.valid && r7b.reason == Reason::Ok && r7b.confidence >= 0.5
				&& (r7b.verdictFlags & kVerdictLargerLayer) == 0 && !r7b.haveObjectLayer
				&& ModelError(r7b, PanModel(2.20, 0.0), f7b.picture) * f7b.Diagonal() < 0.5,
				"77/23 Phase 0 stays outside split: " + Describe(r7b));
		}

		// Camera R&D Mechanism 3.1-A: continuous 15-px depth-parallax on disref (quantumPx == 0) must keep f.prec == floorPrec
		// and abstain ambiguously (zero runaway sigma inflation).
		TEST_METHOD(ContinuousParallaxDisrefNoRunawaySigmaInflation)
		{
			auto gauss = [](SplitMix64& r) { double u = r.Unit(); if (u < 1e-12) u = 1e-12; return std::sqrt(-2.0 * std::log(u)) * std::cos(2.0 * 3.14159265358979323846 * r.Unit()); };
			Field f(Grid4K());
			const double W = f.picture.Width(), H = f.picture.Height();
			for (int y = 0; y < f.gridH; ++y)
				for (int x = 0; x < f.gridW; ++x)
				{
					double cx = 0, cy = 0;
					f.Centre(x, y, &cx, &cy);
					const double u = (cx + 0.5 * W) / W, v = (cy + 0.5 * H) / H;
					f.fx[f.Index(x, y)] = static_cast<float>(15.0 * (v * v) + 2.5 * std::sin(2.0 * 3.14159265358979323846 * u));
					f.fy[f.Index(x, y)] = static_cast<float>(0.8 * std::sin(3.14159265358979323846 * v));
				}
			{
				SplitMix64 gr(9101);
				for (size_t i = 0; i < f.Count(); ++i)
				{
					f.fx[i] += static_cast<float>(gauss(gr) * 0.15);
					f.fy[i] += static_cast<float>(gauss(gr) * 0.15);
				}
			}
			PairInput in = f.Input(kPairSeconds, 901);
			in.precisionPx = 0.25;
			in.quantumPx = 0.0;

			// In-test negative control: uncapped Rayleigh sigma inflation loop inflates sigma > 2*floorPrec on the same field.
			const std::vector<SplitSample> ss = SplitSamples(f, Config());
			double uncappedSig = 0.25;
			Params simP = PanModel(3.75, 0.0);
			const double kRay = std::sqrt(2.0 * std::log(2.0));
			for (int it = 0; it < 5; ++it)
			{
				const double t2 = (3.0 * uncappedSig) * (3.0 * uncappedSig);
				std::vector<Sample> sub;
				for (const SplitSample& s : ss)
				{
					double px = 0, py = 0; Displacement(simP, s.x, s.y, &px, &py);
					if ((s.dx - px) * (s.dx - px) + (s.dy - py) * (s.dy - py) <= t2)
						sub.push_back({ s.x, s.y, s.dx, s.dy, s.w });
				}
				if (sub.size() < 8u) break;
				FitWeighted(ModelType::Similarity, sub.data(), static_cast<int>(sub.size()), 0.5 * f.Diagonal(), simP);
				simP.type = ModelType::Similarity;
				std::vector<double> rs;
				for (const Sample& s : sub)
				{
					double px = 0, py = 0; Displacement(simP, s.x, s.y, &px, &py);
					rs.push_back(std::hypot(s.dx - px, s.dy - py));
				}
				std::sort(rs.begin(), rs.end());
				uncappedSig = std::max(0.25, rs[rs.size() / 2] / kRay);
			}
			Require(uncappedSig > 2.0 * 0.25, "negative control: uncapped layer sigma must inflate on continuous parallax");

			Fitter fitter;
			const CameraMotion r = fitter.Fit(in);
			Require(r.valid && std::fabs(r.absThresholdPx - 0.75) < 1e-3 && (r.reason == Reason::Ambiguous || r.confidence < 0.5),
				"disref continuous parallax must keep floor absThresholdPx=0.75 and abstain: " + Describe(r));
		}

		// Camera R&D Mechanism 3.1-B: genuine perspective water Homography with correlated ~0.35 px ripples must not be over-rejected.
		TEST_METHOD(WavyPerspectiveHomographyNotOverRejected)
		{
			auto gauss = [](SplitMix64& r) { double u = r.Unit(); if (u < 1e-12) u = 1e-12; return std::sqrt(-2.0 * std::log(u)) * std::cos(2.0 * 3.14159265358979323846 * r.Unit()); };
			const double W = 3840.0;
			const double hHom[9] = { 1.0010, 0.0, 6.0, 0.0, 1.0010, -2.0, 0.00060 / W, 0.0, 1.0 };
			const Params trueHom = MakeParams(ModelType::Homography, hHom);
			Field f(Grid4K());
			f.FromModel(trueHom);
			for (int y = 0; y < f.gridH; ++y)
				for (int x = 0; x < f.gridW; ++x)
				{
					double cx = 0, cy = 0; f.Centre(x, y, &cx, &cy);
					f.fx[f.Index(x, y)] += static_cast<float>(cx < 0.0 ? 0.20 : -0.20);
				}
			{
				SplitMix64 gr(10001);
				for (size_t i = 0; i < f.Count(); ++i)
				{
					f.fx[i] += static_cast<float>(gauss(gr) * 0.20);
					f.fy[i] += static_cast<float>(gauss(gr) * 0.20);
				}
			}
			PairInput in = f.Input(kPairSeconds, 1001);
			in.precisionPx = 0.25;
			in.quantumPx = 0.0;

			// In-test negative control: M3.0 > prec (0.25 px) + 9-DOF reqDrop2S (0.02) falsely rejects this Homography.
			const std::vector<SplitSample> ss = SplitSamples(f, Config());
			std::vector<Sample> sx;
			sx.reserve(ss.size());
			for (const SplitSample& s : ss) sx.push_back({ s.x, s.y, s.dx, s.dy, s.w });
			std::sort(sx.begin(), sx.end(), [](const Sample& a, const Sample& b) { return a.x < b.x; });
			Params fitH;
			Require(FitWeighted(ModelType::Homography, sx.data(), static_cast<int>(sx.size()), 0.5 * f.Diagonal(), fitH), "fit Homography");
			fitH.type = ModelType::Homography;
			auto msac = [&](const Params& p, size_t lo, size_t hi) {
				double cost = 0.0;
				for (size_t i = lo; i < hi; ++i)
				{
					double dx = 0, dy = 0; Displacement(p, sx[i].x, sx[i].y, &dx, &dy);
					const double r2 = (sx[i].dx - dx) * (sx[i].dx - dx) + (sx[i].dy - dy) * (sx[i].dy - dy);
					const double t2 = std::max(0.75 * 0.75, 0.05 * 0.05 * (dx * dx + dy * dy));
					cost += sx[i].w * (r2 < t2 ? r2 : t2);
				}
				return cost;
			};
			const double cPlane = msac(fitH, 0, sx.size());
			double bestDrop = 0.0, bestStep = 0.0;
			for (int q = 1; q <= 3; ++q)
			{
				const size_t cut = (sx.size() * static_cast<size_t>(q)) / 4u;
				Params loS, hiS;
				if (!FitWeighted(ModelType::Similarity, sx.data(), static_cast<int>(cut), 0.5 * f.Diagonal(), loS)) continue;
				if (!FitWeighted(ModelType::Similarity, sx.data() + cut, static_cast<int>(sx.size() - cut), 0.5 * f.Diagonal(), hiS)) continue;
				loS.type = hiS.type = ModelType::Similarity;
				const double cLo = msac(loS, 0, cut), cHi = msac(hiS, cut, sx.size());
				const double pLo = msac(fitH, 0, cut), pHi = msac(fitH, cut, sx.size());
				const double drop = (cPlane - (cLo + cHi)) / std::max(cPlane, 1e-9);
				const double stepPx = MaxCornerDifference(loS, hiS, f.picture) * f.Diagonal();
				if (cLo < pLo && cHi < pHi && drop > bestDrop) { bestDrop = drop; bestStep = stepPx; }
			}
			Require(bestStep > 0.25 && bestDrop > Config().complexityPenaltyPerParam * (9 - 8),
				"negative control: M3.0 9-DOF step check must falsely reject wavy water Homography");

			Fitter fitter;
			const CameraMotion r = fitter.Fit(in);
			Require(r.valid && r.reason == Reason::Ok && r.confidence >= 0.5
				&& r.params.type == ModelType::Homography && fitter.BendStepRejected() == 0
				&& ModelError(r, trueHom, f.picture) * f.Diagonal() < 0.75,
				"wavy perspective Homography must be accepted with 0 step rejections: " + Describe(r));
		}

		// Camera R&D Mechanism 3.1-B: crowd shear bridge degrading pLow's static core S_low must be rejected to rigid Translation/Similarity.
		TEST_METHOD(CrowdShearBridgeDegradesPLowCoreRejected)
		{
			auto gauss = [](SplitMix64& r) { double u = r.Unit(); if (u < 1e-12) u = 1e-12; return std::sqrt(-2.0 * std::log(u)) * std::cos(2.0 * 3.14159265358979323846 * r.Unit()); };
			Field f(Grid4K());
			const double H = f.picture.Height();
			const int staticRows = static_cast<int>(0.55 * f.gridH);
			for (int y = 0; y < f.gridH; ++y)
				for (int x = 0; x < f.gridW; ++x)
				{
					if (y < staticRows) { f.fx[f.Index(x, y)] = 0.0f; f.fy[f.Index(x, y)] = 0.0f; }
					else
					{
						double cx = 0, cy = 0; f.Centre(x, y, &cx, &cy);
						const double t = (cy - (0.05 * H)) / (0.45 * H);
						const double u = std::max(0.0, std::min(1.0, t));
						f.fx[f.Index(x, y)] = static_cast<float>(-0.78 - 1.20 * u);
						f.fy[f.Index(x, y)] = 0.0f;
					}
				}
			{
				SplitMix64 gr1(11001), gr2(11002);
				for (int y = 0; y < f.gridH; ++y)
					for (int x = 0; x < f.gridW; ++x)
					{
						const size_t i = f.Index(x, y);
						const double sig = (y < staticRows) ? 0.04 : 0.65;
						SplitMix64& gr = (y < staticRows) ? gr1 : gr2;
						f.fx[i] += static_cast<float>(gauss(gr) * sig);
						f.fy[i] += static_cast<float>(gauss(gr) * sig);
					}
			}
			PairInput in = f.Input(kPairSeconds, 1101);
			in.precisionPx = 0.25;
			in.quantumPx = 0.0;

			// In-test negative control: bent Affine degrades pLow's static core S_low by >100% (ratio > 2.0).
			const std::vector<SplitSample> ss = SplitSamples(f, Config());
			std::vector<Sample> allS;
			allS.reserve(ss.size());
			for (const SplitSample& s : ss) allS.push_back({ s.x, s.y, s.dx, s.dy, s.w });
			Params bentAff;
			Require(FitWeighted(ModelType::Affine, allS.data(), static_cast<int>(allS.size()), 0.5 * f.Diagonal(), bentAff), "fit Affine");
			bentAff.type = ModelType::Affine;
			double costLowOnLow = 0.0, costAffOnLow = 0.0;
			const double t2 = 0.75 * 0.75;
			for (const Sample& s : allS)
			{
				const double rL2 = s.dx * s.dx + s.dy * s.dy;
				if (rL2 <= t2)
				{
					double ax = 0, ay = 0; Displacement(bentAff, s.x, s.y, &ax, &ay);
					const double rH2 = (s.dx - ax) * (s.dx - ax) + (s.dy - ay) * (s.dy - ay);
					costLowOnLow += s.w * rL2;
					costAffOnLow += s.w * std::min(rH2, t2);
				}
			}
			Require(costLowOnLow > 0.0 && costAffOnLow > 2.0 * costLowOnLow, "negative control: bent Affine must degrade S_low >100%");

			Fitter fitter;
			const CameraMotion r = fitter.Fit(in);
			Require(r.valid && r.params.type < ModelType::Affine
				&& (fitter.BendStepRejected() + fitter.BendHingeRejected()) > 0
				&& ModelError(r, PanModel(0.0, 0.0), f.picture) * f.Diagonal() < 0.35,
				"crowd shear bridge must be rejected back to rigid Translation/Similarity: " + Describe(r));
		}

		// Camera R&D Mechanism 3.2-A1 + 3.2-A2: perspective water expanding from a calm narrow Similarity strip
		// across a curved outer water wing (wingGain >> coreLoss, core cost floored by tinyLow) must be accepted
		// as Homography, whereas M3.1's un-floored/non-expansion-aware 3.1-B check falsely rejects the upgrade.
		TEST_METHOD(PerspectiveWaterNarrowStripExpansionAccepted)
		{
			auto gauss = [](SplitMix64& r) { double u = r.Unit(); if (u < 1e-12) u = 1e-12; return std::sqrt(-2.0 * std::log(u)) * std::cos(2.0 * 3.14159265358979323846 * r.Unit()); };
			const double W = 3840.0;
			const double hHom[9] = { 1.0005, 0.0, 5.0, 0.0, 1.0005, -2.0, 0.0014 / W, 0.0, 1.0 };
			const Params trueHom = MakeParams(ModelType::Homography, hHom);
			Field f(Grid4K());
			f.FromModel(trueHom);
			const int boatX0 = static_cast<int>(0.24 * f.gridW);
			const int boatX1 = static_cast<int>(0.66 * f.gridW);
			{
				std::vector<Sample> rightSamples;
				for (int y = 0; y < f.gridH; y += 4)
					for (int x = boatX1; x < f.gridW; x += 4)
					{
						Sample s;
						f.Centre(x, y, &s.x, &s.y);
						s.dx = f.fx[f.Index(x, y)];
						s.dy = f.fy[f.Index(x, y)];
						s.w = 1.0;
						rightSamples.push_back(s);
					}
				Params locSim;
				Require(FitWeighted(ModelType::Similarity, rightSamples.data(), static_cast<int>(rightSamples.size()), 0.5 * f.Diagonal(), locSim), "fit right tangent Similarity");
				locSim.type = ModelType::Similarity;
				for (int y = 0; y < f.gridH; ++y)
					for (int x = boatX1; x < f.gridW; ++x)
					{
						double cx = 0.0, cy = 0.0, sx = 0.0, sy = 0.0;
						f.Centre(x, y, &cx, &cy);
						Displacement(locSim, cx, cy, &sx, &sy);
						const size_t idx = f.Index(x, y);
						f.fx[idx] = static_cast<float>(0.78 * sx + 0.22 * f.fx[idx]);
						f.fy[idx] = static_cast<float>(0.78 * sy + 0.22 * f.fy[idx]);
					}
			}
			f.AddObject(boatX0, 0, boatX1 - boatX0, f.gridH, 0.0, 0.0);
			for (int y = 0; y < f.gridH; ++y)
				for (int x = 0; x < f.gridW; ++x)
					f.trust[f.Index(x, y)] = (x < boatX0) ? 0.88f : 1.0f;
			{
				SplitMix64 gr1(13001), gr2(13002), gr3(13003);
				for (int y = 0; y < f.gridH; ++y)
					for (int x = boatX0; x < boatX1; ++x)
					{
						const size_t idx = f.Index(x, y);
						f.fx[idx] += static_cast<float>(gauss(gr1) * 0.04);
						f.fy[idx] += static_cast<float>(gauss(gr1) * 0.04);
					}
				for (int y = 0; y < f.gridH; ++y)
					for (int x = boatX1; x < f.gridW; ++x)
					{
						const size_t idx = f.Index(x, y);
						f.fx[idx] += static_cast<float>(gauss(gr2) * 0.04);
						f.fy[idx] += static_cast<float>(gauss(gr2) * 0.04);
					}
				for (int y = 0; y < f.gridH; ++y)
					for (int x = 0; x < boatX0; ++x)
					{
						const size_t idx = f.Index(x, y);
						f.fx[idx] += static_cast<float>(gauss(gr3) * 0.14);
						f.fy[idx] += static_cast<float>(gauss(gr3) * 0.14);
					}
			}
			PairInput in = f.Input(kPairSeconds, 1301);
			in.precisionPx = 0.25;
			in.quantumPx = 0.0;

			// In-test negative control: M3.1's un-floored/non-expansion-aware check rejects Similarity->Homography
			// on the calm strip (costHighOnLow > 1.08 * costLowOnLow), whereas M3.2's tinyLow + wingGain guard accepts.
			const std::vector<SplitSample> ss = SplitSamples(f, Config());
			const double bx0 = boatX0 * f.blockSize - f.picture.CentreX();
			const double bx1 = boatX1 * f.blockSize - f.picture.CentreX();
			std::vector<Sample> coreWater, allWater;
			for (const SplitSample& s : ss)
			{
				if (s.x < bx0 || s.x >= bx1)
				{
					allWater.push_back({ s.x, s.y, s.dx, s.dy, s.w });
					if (s.x >= bx1) coreWater.push_back({ s.x, s.y, s.dx, s.dy, s.w });
				}
			}
			Params pSim, pHom;
			Require(FitWeighted(ModelType::Similarity, coreWater.data(), static_cast<int>(coreWater.size()), 0.5 * f.Diagonal(), pSim), "fit core Similarity");
			Require(FitWeighted(ModelType::Homography, allWater.data(), static_cast<int>(allWater.size()), 0.5 * f.Diagonal(), pHom), "fit all-water Homography");
			pSim.type = ModelType::Similarity;
			pHom.type = ModelType::Homography;
			const double t2 = 0.75 * 0.75;
			double costLowOnLow = 0.0, costHighOnLow = 0.0, costLowOnUnion = 0.0, costPlane = 0.0, tinyLow = 0.0;
			for (const Sample& s : allWater)
			{
				double lx = 0.0, ly = 0.0, hx = 0.0, hy = 0.0;
				Displacement(pSim, s.x, s.y, &lx, &ly);
				Displacement(pHom, s.x, s.y, &hx, &hy);
				const double rL2 = (s.dx - lx) * (s.dx - lx) + (s.dy - ly) * (s.dy - ly);
				const double rH2 = (s.dx - hx) * (s.dx - hx) + (s.dy - hy) * (s.dy - hy);
				const bool inL = (rL2 <= t2), inH = (rH2 <= t2);
				if (inL) { costLowOnLow += s.w * rL2; costHighOnLow += s.w * std::min(rH2, t2); tinyLow += s.w * 0.125 * 0.125; }
				if (inL || inH) { costLowOnUnion += s.w * std::min(rL2, t2); costPlane += s.w * std::min(rH2, t2); }
			}
			const double margin = Config().complexityPenaltyPerParam * 4.0;
			const double coreLoss = costHighOnLow - costLowOnLow;
			const double wingGain = (costLowOnUnion - costPlane) + coreLoss;
			const double baseLow = std::max(costLowOnLow, tinyLow);
			Require(costLowOnLow > 0.0 && costHighOnLow > (1.0 + margin) * costLowOnLow
				&& !(costHighOnLow > (1.0 + margin) * baseLow && coreLoss > margin * std::max(wingGain, 0.0)),
				"negative control: M3.1 un-floored check must reject while M3.2 expansion-aware check accepts");

			Fitter fitter;
			const CameraMotion r = fitter.Fit(in);
			Require(r.valid && r.reason == Reason::Ok && r.confidence >= 0.5
				&& r.params.type == ModelType::Homography
				&& ModelError(r, trueHom, f.picture) * f.Diagonal() < 0.75,
				"perspective water expansion must accept Homography: " + Describe(r));
		}

		// Camera R&D Mechanism 3.2-B1 + 3.2-B3: mild 0.38 px (< absThr=0.75 px) 55/45 crowd half-step
		// must be rejected to rigid Translation/Similarity via 2-sample statistical 2-Translation step floor,
		// while a true planar linear Affine with identical 0.38 px shear span must pass with 0 rejections.
		TEST_METHOD(MildCrowdShearHalfStep035PxRejectedToRigid)
		{
			auto gauss = [](SplitMix64& r) { double u = r.Unit(); if (u < 1e-12) u = 1e-12; return std::sqrt(-2.0 * std::log(u)) * std::cos(2.0 * 3.14159265358979323846 * r.Unit()); };
			Field fCrowd(Grid4K());
			fCrowd.FromModel(PanModel(0.0, 0.0));
			const int staticRows = static_cast<int>(0.55 * fCrowd.gridH);
			fCrowd.AddObject(0, staticRows, fCrowd.gridW, fCrowd.gridH - staticRows, -0.38, 0.0);
			{
				SplitMix64 gr(14001);
				for (int y = 0; y < fCrowd.gridH; ++y)
					for (int x = 0; x < fCrowd.gridW; ++x)
					{
						const size_t idx = fCrowd.Index(x, y);
						fCrowd.fx[idx] += static_cast<float>(gauss(gr) * 0.03);
						fCrowd.fy[idx] += static_cast<float>(gauss(gr) * 0.03);
					}
			}
			PairInput inCrowd = fCrowd.Input(kPairSeconds, 1401);
			inCrowd.precisionPx = 0.25;
			inCrowd.quantumPx = 0.0;

			// In-test negative control: 0.38 px step is strictly below M3.1's absThr=0.75 px and bent Affine
			// slashes OLS cost by >50% over Translation without 3.2-B1's 2-sample statistical step floor.
			const std::vector<SplitSample> ssC = SplitSamples(fCrowd, Config());
			std::vector<Sample> allC;
			allC.reserve(ssC.size());
			for (const SplitSample& s : ssC) allC.push_back({ s.x, s.y, s.dx, s.dy, s.w });
			Params affC, trC;
			Require(FitWeighted(ModelType::Affine, allC.data(), static_cast<int>(allC.size()), 0.5 * fCrowd.Diagonal(), affC), "fit Affine");
			Require(FitWeighted(ModelType::Translation, allC.data(), static_cast<int>(allC.size()), 0.5 * fCrowd.Diagonal(), trC), "fit Translation");
			affC.type = ModelType::Affine;
			trC.type = ModelType::Translation;
			double cAff = 0.0, cTr = 0.0;
			for (const Sample& s : allC)
			{
				double ax = 0.0, ay = 0.0, tx = 0.0, ty = 0.0;
				Displacement(affC, s.x, s.y, &ax, &ay);
				Displacement(trC, s.x, s.y, &tx, &ty);
				cAff += s.w * ((s.dx - ax) * (s.dx - ax) + (s.dy - ay) * (s.dy - ay));
				cTr += s.w * ((s.dx - tx) * (s.dx - tx) + (s.dy - ty) * (s.dy - ty));
			}
			Require(0.38 < 3.0 * inCrowd.precisionPx && cTr > 0.0 && (cTr - cAff) / cTr > 0.50,
				"negative control: sub-absThr 0.38 px step must strongly prefer bent Affine without 3.2-B1");

			Fitter fitCrowd;
			const CameraMotion rCrowd = fitCrowd.Fit(inCrowd);
			Require(rCrowd.valid && rCrowd.params.type < ModelType::Affine && fitCrowd.BendStepRejected() > 0,
				"mild 0.38 px crowd step must be rejected to rigid Translation/Similarity: " + Describe(rCrowd));

			// Positive control: true planar linear Affine with identical 0.38 px shear span must pass with 0 rejections.
			const double hAff[9] = { 1.0, -0.38 / 1080.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0 };
			const Params trueLinAff = MakeParams(ModelType::Affine, hAff);
			Field fLin(Grid4K());
			fLin.FromModel(trueLinAff);
			{
				SplitMix64 gr(14002);
				for (int y = 0; y < fLin.gridH; ++y)
					for (int x = 0; x < fLin.gridW; ++x)
					{
						const size_t idx = fLin.Index(x, y);
						fLin.fx[idx] += static_cast<float>(gauss(gr) * 0.03);
						fLin.fy[idx] += static_cast<float>(gauss(gr) * 0.03);
					}
			}
			PairInput inLin = fLin.Input(kPairSeconds, 1402);
			inLin.precisionPx = 0.25;
			inLin.quantumPx = 0.0;

			Fitter fitLin;
			const CameraMotion rLin = fitLin.Fit(inLin);
			Require(rLin.valid && rLin.reason == Reason::Ok && rLin.confidence >= 0.5
				&& rLin.params.type == ModelType::Affine
				&& fitLin.BendStepRejected() == 0 && fitLin.BendHingeRejected() == 0
				&& ModelError(rLin, trueLinAff, fLin.picture) * fLin.Diagonal() < 0.10,
				"true planar linear Affine positive control must pass cleanly with 0 rejections: " + Describe(rLin));
		}
	};

	// Two-layer foreground fix (K10a, Config::twoLayer). Every test states its Config explicitly.
	TEST_CLASS(CameraTwoLayerTests)
	{
	public:
		static Config TL() { Config c; c.twoLayer = true; return c; }

		static void RandomField(Field& f, uint64_t seed, double amplitude)
		{
			SplitMix64 rng(seed);
			for (size_t i = 0; i < f.Count(); ++i)
			{
				f.fx[i] = static_cast<float>((rng.Unit() - 0.5) * 2 * amplitude);
				f.fy[i] = static_cast<float>((rng.Unit() - 0.5) * 2 * amplitude);
			}
		}

		static std::string Flags(const CameraMotion& r)
		{
			return Describe(r) + " flags=" + std::to_string(static_cast<int>(r.layerFlags)) + " risk=" + std::to_string(r.layerRisk)
				+ " obj=" + std::to_string(r.haveObjectLayer ? r.objectLayer.id : 0);
		}

		static double ObjectError(const CameraMotion& r, const Params& truth, const Rect& pic)
		{
			Params p;
			p.type = r.objectLayer.type;
			for (int i = 0; i < 9; ++i) p.h[i] = r.objectLayer.h[i];
			return MaxCornerDifference(p, truth, pic);
		}

		// (a) twoLayer off keeps today's verdict on a coherent object over a random background (documented limitation);
		// the original test CoherentObjectOverRandomBackgroundIsFittedAsDominant holds it. (b) The same field, twoLayer on:
		// a right-half object touches three picture edges, so there is no border evidence against it. The verdict is logged.
		TEST_METHOD(RightHalfObjectOverRandomBackgroundTwoLayerVerdictIsLogged)
		{
			Field f(Grid4K());
			RandomField(f, 71, 40);
			const int x0 = f.gridW / 2;
			f.AddObject(x0, 0, f.gridW - x0, f.gridH, -20, 6);
			f.AddNoise(0.05, 72);
			Fitter off;
			const CameraMotion ro = off.Fit(f.Input(kPairSeconds, 5));
			Require(ro.layerFlags == 0 && !ro.haveObjectLayer && ro.layerRisk == 0, "twoLayer off: no layer fields " + Flags(ro));
			Fitter on(TL());
			const CameraMotion r = on.Fit(f.Input(kPairSeconds, 5));
			Logger::WriteMessage(("right-half object over random background, twoLayer on: " + Flags(r)).c_str());
			Require((r.layerFlags & 1) != 0, "the two-layer path ran " + Flags(r));
			// Known limitation (no border evidence, no camera in the field): the object is still reported as dominant. The
			// two-layer path must never be MORE confident than today.
			Require(r.confidence <= ro.confidence + 1e-12, "no more lenient than off: " + Flags(r) + " vs " + Flags(ro));
		}

		// (c) A centred object (~50 % of the picture, away from the border) over a random background: the border evidence
		// makes the verdict Ambiguous, never usable, and the record says why (ForegroundSuspect).
		TEST_METHOD(CentredObjectOverRandomBackgroundIsForegroundSuspect)
		{
			Field f(Grid4K());
			RandomField(f, 71, 40);
			f.AddObject(36, 19, 168, 97, -20, 6);   // 70 % x 72 % of the grid, inside the border ring
			f.AddNoise(0.05, 73);
			Fitter fitter(TL());
			const CameraMotion r = fitter.Fit(f.Input(kPairSeconds, 5));
			Require(r.reason == Reason::Ambiguous && r.confidence < 0.5, "centred object: " + Flags(r));
			Require((r.layerFlags & 8) != 0, "ForegroundSuspect flag: " + Flags(r));
			Require(r.haveObjectLayer && r.objectLayer.id >= 1, "the suspect layer is reported as the object layer: " + Flags(r));
			Require(r.signals.border < 0.35, "border signal " + std::to_string(r.signals.border));
			Fitter off;
			const CameraMotion ro = off.Fit(f.Input(kPairSeconds, 5));
			Logger::WriteMessage(("same field, twoLayer off: " + Flags(ro)).c_str());
			Require(ro.valid && ReasonUsable(ro.reason) && ro.confidence >= 0.5 && ModelError(ro, PanModel(-20, 6), f.picture) < 2e-3,
				"negative control (twoLayer off) must falsely adopt centred mover as camera: " + Flags(ro));
		}

		// (d) A centred object over a pan background with 40 % of the background random: the object is the RANSAC dominant
		// motion but the camera is the pan (the layer touching the border).
		TEST_METHOD(CentredObjectOverPanWithRandomPartKeepsThePanAsCamera)
		{
			const Params pan = PanModel(12, -3);
			Field f(Grid4K());
			f.FromModel(pan);
			SplitMix64 rng(81);
			for (int y = 0; y < f.gridH; ++y)
				for (int x = 0; x < f.gridW; ++x)
					if (rng.Unit() < 0.4)
					{
						f.fx[f.Index(x, y)] = static_cast<float>((rng.Unit() - 0.5) * 80);
						f.fy[f.Index(x, y)] = static_cast<float>((rng.Unit() - 0.5) * 80);
					}
			f.AddObject(36, 19, 168, 97, -20, 6);
			f.AddNoise(0.05, 82);
			Fitter fitter(TL());
			const CameraMotion r = fitter.Fit(f.Input(kPairSeconds, 5));
			Require(r.valid && ModelError(r, pan, f.picture) < kTol, "camera is the pan: " + Flags(r) + " err=" + std::to_string(ModelError(r, pan, f.picture)));
			Require((r.layerFlags & 4) != 0, "camera is the RANSAC runner-up: " + Flags(r));
			Require(r.haveObjectLayer && ObjectError(r, PanModel(-20, 6), f.picture) < 2e-3, "object layer is the object motion: " + Flags(r));
			Fitter off;
			const CameraMotion ro = off.Fit(f.Input(kPairSeconds, 5));
			Logger::WriteMessage(("same field, twoLayer off: " + Flags(ro) + " err=" + std::to_string(ModelError(ro, pan, f.picture))).c_str());
			Require(!ro.valid || !ReasonUsable(ro.reason) || ro.confidence < 0.5 || ModelError(ro, pan, f.picture) > 5.0 * kTol,
				"negative control (twoLayer off) must fail to recover true pan: " + Flags(ro));
		}

		// A centred coherent boat over water (small random vectors plus a weak drift): never a usable fit.
		TEST_METHOD(BoatLikeForegroundOverWaterIsNeverUsable)
		{
			for (uint64_t seed = 0; seed < 4; ++seed)
			{
				Field f(Grid4K());
				RandomField(f, 90 + seed, 3.0);
				for (size_t i = 0; i < f.Count(); ++i) { f.fx[i] += 0.3f; }
				f.AddObject(78, 44, 84, 47, 4, -1);     // ~12 % of the grid, centred
				f.AddNoise(0.05, 95 + seed);
				Fitter fitter(TL());
				const CameraMotion r = fitter.Fit(f.Input(kPairSeconds, 5 + seed));
				Require(!(r.valid && r.confidence >= 0.5), "boat over water must not be usable: " + Flags(r));
			}
		}

		// The camera follows a nearly static subject: the subject (120 x 108 of 240 x 135 blocks = 40 %, centred) is the minority layer, the panning
		// background is the camera.
		TEST_METHOD(TrackedSubjectPanningBackground)
		{
			const Params pan = PanModel(-12, 2);
			Field f(Grid4K());
			f.FromModel(pan);
			f.AddObject(60, 14, 120, 108, 0, 0);
			f.AddNoise(0.05, 101);
			Fitter fitter(TL());
			const CameraMotion r = fitter.Fit(f.Input(kPairSeconds, 5));
			Require(r.valid && ModelError(r, pan, f.picture) < kTol, "camera is the pan: " + Flags(r));
			Require(r.haveObjectLayer && ObjectError(r, PanModel(0, 0), f.picture) < 2e-3, "object layer is the static subject: " + Flags(r));
			// 60/40 stays Ambiguous exactly as with twoLayer off: continuity and border evidence choose the layer, they never
			// make a record confident.
			Fitter off;
			const CameraMotion ro = off.Fit(f.Input(kPairSeconds, 5));
			Require(r.confidence <= ro.confidence + 1e-12, "no more lenient than off: " + Flags(r) + " vs " + Flags(ro));
		}

		// An object enters from the right edge and grows to ~55 % of the picture over a pan: the camera stays the pan.
		TEST_METHOD(ObjectEntersFromEdgeCameraStaysThePan)
		{
			const Params pan = PanModel(12, -3);
			Fitter fitter(TL());
			for (int i = 0; i < 14; ++i)
			{
				Field f(Grid4K());
				f.FromModel(pan);
				const int w = std::min(static_cast<int>(0.55 * f.gridW), 4 * i * f.gridW / 100 * 2);
				if (w > 0) f.AddObject(f.gridW - w, 4, w, f.gridH - 8, -30, 8);
				f.AddNoise(0.05, 110 + i);
				const CameraMotion r = fitter.Fit(f.Input(kPairSeconds, 5 + i));
				const double e = ModelError(r, pan, f.picture);
				Logger::WriteMessage(("enter pair " + std::to_string(i) + " w=" + std::to_string(w) + ": " + Flags(r) + " err=" + std::to_string(e)).c_str());
				Require(r.valid && e < kTol, "pair " + std::to_string(i) + ": camera must stay the pan: " + Flags(r) + " err=" + std::to_string(e));
			}
		}

		// Sequence P (pan) 80 % / Q (-12, 3) 20 %, then Q 85 % / P 15 %: Q now wins the score but is not continuous with the
		// reference, P still is. P is held for M-1 pairs, Q is accepted at pair M (flags 32, layerRisk 1, decaying to 0 over M pairs).
		static void SwapHysteresisAt(double pairSeconds, uint64_t seqBase)
		{
			const Params P = PanModel(12, 0), Q = PanModel(-12, 3);
			const int M = std::max(1, static_cast<int>(std::lround(Config().layerSwapSeconds / pairSeconds)));
			Fitter fitter(TL());
			auto fieldPQ = [&](int pFraction100, uint64_t seed)
			{
				Field f(Grid4K());
				f.FromModel(P);
				const int qw = f.gridW * (100 - pFraction100) / 100;
				f.AddObject(f.gridW - qw, 0, qw, f.gridH, -12, 3);
				f.AddNoise(0.05, seed);
				return f;
			};
			uint64_t seq = seqBase;
			for (int i = 0; i < 3; ++i)
			{
				Field f = fieldPQ(80, 120 + i);
				const CameraMotion r = fitter.Fit(f.Input(pairSeconds, seq++));
				Require(r.valid && r.reason == Reason::Ok && r.confidence >= 0.5 && ModelError(r, P, f.picture) < kTol, "establish P: " + Flags(r));
			}
			double prevRisk = 2;
			for (int i = 1; i <= 2 * M + 2; ++i)
			{
				Field f = fieldPQ(15, 130 + i);
				const CameraMotion r = fitter.Fit(f.Input(pairSeconds, seq++));
				const std::string tag = "M=" + std::to_string(M) + " pair " + std::to_string(i) + ": " + Flags(r);
				Logger::WriteMessage(tag.c_str());
				if (i < M)
				{
					Require(ModelError(r, P, f.picture) < kTol, "held on P " + tag);
					Require((r.layerFlags & 16) != 0 && (r.layerFlags & 32) == 0, "SwapPending " + tag);
				}
				else if (i == M)
				{
					Require(ModelError(r, Q, f.picture) < kTol, "accepted Q " + tag);
					Require((r.layerFlags & 32) != 0 && (r.layerFlags & 16) == 0 && r.layerRisk == 1.0, "Swapped, layerRisk 1 " + tag);
					prevRisk = r.layerRisk;
				}
				else
				{
					Require(ModelError(r, Q, f.picture) < kTol, "stays Q " + tag);
					Require((r.layerFlags & 32) == 0, "swap reported once " + tag);
					if (i - M < M)
						Require(r.layerRisk < prevRisk && r.layerRisk > 0, "risk decays " + tag);
					else
						Require(r.layerRisk == 0, "risk gone " + tag);
					prevRisk = r.layerRisk;
				}
			}
		}

		TEST_METHOD(SwapHysteresisAt24PairsPerSecond) { SwapHysteresisAt(1.0 / 24, 200); }
		TEST_METHOD(SwapHysteresisAt60PairsPerSecond) { SwapHysteresisAt(1.0 / 60, 300); }

		// A single layer that changes its motion (a whip pan) is accepted at once: no hold, no risk.
		TEST_METHOD(WhipPanSingleLayerAcceptedAtOnce)
		{
			Fitter fitter(TL());
			const Params slow = PanModel(8, 0), fast = PanModel(70, -20);
			for (int i = 0; i < 4; ++i)
			{
				Field f(Grid4K());
				f.FromModel(slow);
				f.AddNoise(0.05, 140 + i);
				const CameraMotion r = fitter.Fit(f.Input(kPairSeconds, 5 + i));
				Require(r.valid && r.confidence >= 0.5, "establish: " + Flags(r));
			}
			Field w(Grid4K());
			w.FromModel(fast);
			w.AddNoise(0.05, 150);
			const CameraMotion r = fitter.Fit(w.Input(kPairSeconds, 20));
			Require(r.valid && ModelError(r, fast, w.picture) < kTol, "whip pan fitted at once: " + Flags(r));
			Require((r.layerFlags & 16) == 0 && r.layerRisk == 0, "no hold, no risk: " + Flags(r));
		}

		// Two layers present, the reference layer vanishes (both layers change motion): the new layer is accepted at once.
		TEST_METHOD(WhipPanTwoLayersReferenceVanishesAcceptedAtOnce)
		{
			Fitter fitter(TL());
			const Params P = PanModel(12, 0), P2 = PanModel(60, -15);
			for (int i = 0; i < 3; ++i)
			{
				Field f(Grid4K());
				f.FromModel(P);
				const int qw = f.gridW * 20 / 100;
				f.AddObject(f.gridW - qw, 0, qw, f.gridH, -12, 3);
				f.AddNoise(0.05, 160 + i);
				const CameraMotion r = fitter.Fit(f.Input(kPairSeconds, 5 + i));
				Require(r.valid && r.confidence >= 0.5, "establish: " + Flags(r));
			}
			Field f(Grid4K());
			f.FromModel(P2);
			const int qw = f.gridW * 20 / 100;
			f.AddObject(f.gridW - qw, 0, qw, f.gridH, -40, 20);
			f.AddNoise(0.05, 170);
			const CameraMotion r = fitter.Fit(f.Input(kPairSeconds, 20));
			Require(ModelError(r, P2, f.picture) < kTol, "new layer accepted at once: " + Flags(r));
			Require((r.layerFlags & 32) != 0 && (r.layerFlags & 16) == 0, "Swapped, not held: " + Flags(r));
		}

		// A cut clears the two-layer state (reference, hold count, risk), also with a queued next pair for the post-cut seed.
		TEST_METHOD(CutClearsTwoLayerState)
		{
			const Params P = PanModel(12, 0);
			auto fieldPQ = [&](int pPercent, uint64_t seed)
			{
				Field f(Grid4K());
				f.FromModel(P);
				const int qw = f.gridW * (100 - pPercent) / 100;
				f.AddObject(f.gridW - qw, 0, qw, f.gridH, -12, 3);
				f.AddNoise(0.05, seed);
				return f;
			};
			Fitter fitter(TL());
			uint64_t seq = 5;
			for (int i = 0; i < 3; ++i)
				fitter.Fit(fieldPQ(80, 180 + i).Input(kPairSeconds, seq++));
			const CameraMotion held = fitter.Fit(fieldPQ(15, 190).Input(kPairSeconds, seq++));
			Require((held.layerFlags & 16) != 0 && (held.layerFlags & 64) != 0, "hold in progress before the cut: " + Flags(held));
			Field after = fieldPQ(15, 191);
			PairInput cut = fieldPQ(15, 192).Input(kPairSeconds, seq++);
			cut.cut = true;
			const PairInput nextIn = after.Input(kPairSeconds, seq++);
			cut.next = &nextIn;
			const CameraMotion rc = fitter.Fit(cut);
			Require(rc.reason == Reason::PostCutSeeded || rc.reason == Reason::Cut, "cut record: " + Flags(rc));
			const CameraMotion r = fitter.Fit(after.Input(kPairSeconds, seq++));
			Require((r.layerFlags & (16 | 64)) == 0 && r.layerRisk == 0, "no hold, no continuity reference after the cut: " + Flags(r));
		}

		static std::vector<CameraMotion> Sequence(const Config& c)
		{
			Fitter fitter(c);
			std::vector<CameraMotion> out;
			for (int i = 0; i < 8; ++i)
			{
				Field f(Grid4K());
				f.FromModel(PanModel(10.0 + 0.7 * i, -4.0 + 0.3 * i));
				f.AddNoise(0.05, 400 + i);
				if (i % 2 == 1) f.AddObject(100 + i, 60, 6, 4, -20, 15);
				if (i % 3 == 0) f.AddLogo(10, 8, 4, 4, false);
				if (i >= 4) f.AddObject(36, 19, 100, 60, -25, 7);
				out.push_back(fitter.Fit(f.Input(kPairSeconds, 5 + i)));
			}
			return out;
		}

		static bool SameRecord(const CameraMotion& a, const CameraMotion& b)
		{
			return a.valid == b.valid && a.reason == b.reason && SameBits(a.confidence, b.confidence) && SameParams(a.params, b.params)
				&& SameSignals(a.signals, b.signals) && SameBlocks(a, b) && a.layerFlags == b.layerFlags
				&& a.haveObjectLayer == b.haveObjectLayer && a.objectLayer.id == b.objectLayer.id && SameBits(a.layerRisk, b.layerRisk)
				&& SameBits(a.objectLayer.h[2], b.objectLayer.h[2]) && SameBits(a.objectLayer.h[5], b.objectLayer.h[5]);
		}

		// Identity with the pre-change fitter is shown by the camf comparison of camera_eval vs camera_eval_base.exe (real clips,
		// bit-identical .camf); this test shows that, with twoLayer off, the other two-layer constants change nothing and that
		// the layer fields stay empty.
		// twoLayer = false: the records equal the default-configuration records bit for bit, whatever the other two-layer
		// constants are, and carry no layer fields.
		TEST_METHOD(TwoLayerOffIsByteIdentical)
		{
			Config odd;
			odd.twoLayer = false;
			odd.borderRingFraction = 0.3; odd.layerSwapSeconds = 2; odd.borderVetoRatio = 0.9; odd.continuityFloor = 0.9; odd.competitorMinRatio = 0.9;
			const std::vector<CameraMotion> a = Sequence(Config()), b = Sequence(odd);
			for (size_t i = 0; i < a.size(); ++i)
			{
				Require(SameRecord(a[i], b[i]), "record " + std::to_string(i) + " differs");
				Require(a[i].layerFlags == 0 && !a[i].haveObjectLayer && a[i].layerRisk == 0, "no layer fields when off: " + Flags(a[i]));
				Require(a[i].signals.border == 0.5 && a[i].signals.continuity == 0.5, "neutral diagnostics when off");
			}
		}

		TEST_METHOD(TwoLayerIsDeterministic)
		{
			const std::vector<CameraMotion> a = Sequence(TL()), b = Sequence(TL());
			for (size_t i = 0; i < a.size(); ++i)
				Require(SameRecord(a[i], b[i]), "record " + std::to_string(i) + " differs between two runs");
		}

		// The verdicts of the existing single-layer tests survive twoLayer on.
		TEST_METHOD(ExistingVerdictsSurviveTwoLayerOn)
		{
			{
				Field f(Grid4K());
				f.FromModel(PanModel(12, 0));
				f.AddObject(f.gridW / 2, 0, f.gridW - f.gridW / 2, f.gridH, -12, 3);
				f.AddNoise(0.05, 52);
				Fitter fitter(TL());
				const CameraMotion r = fitter.Fit(f.Input(kPairSeconds, 5));
				Require(r.confidence < 0.5 && r.reason == Reason::Ambiguous, Fmt("50/50", r));
			}
			{
				Field f(Grid4K());
				f.FromModel(PanModel(12, 0));
				const int x0 = static_cast<int>(0.4 * f.gridW);
				f.AddObject(x0, 0, f.gridW - x0, f.gridH, -30, 8);
				f.AddNoise(0.05, 53);
				Fitter fitter(TL());
				const CameraMotion r = fitter.Fit(f.Input(kPairSeconds, 5));
				Require(r.confidence < 0.5 && r.reason == Reason::Ambiguous, Fmt("60/40", r));
			}
			{
				Field f(Grid4K());
				f.FromModel(PanModel(12, 0));
				f.AddObject(static_cast<int>(0.3 * f.gridW), 0, f.gridW - static_cast<int>(0.3 * f.gridW), f.gridH, -30, 8);
				f.AddNoise(0.05, 43);
				Fitter fitter(TL());
				const CameraMotion r = fitter.Fit(f.Input(kPairSeconds, 5));
				Require(r.confidence < 0.5, Fmt("70% object", r));
			}
			{
				const Params truth = Pan4K();
				Field f(Grid4K());
				f.FromModel(truth);
				SplitMix64 rng(41);
				for (int y = 0; y + 1 < f.gridH; y += 2)
					for (int x = 0; x + 1 < f.gridW; x += 2)
						if (rng.Unit() < 0.45) f.AddObject(x, y, 2, 2, (rng.Unit() - 0.5) * 80, (rng.Unit() - 0.5) * 80);
				f.AddNoise(0.05, 42);
				Fitter fitter(TL());
				const CameraMotion r = fitter.Fit(f.Input(kPairSeconds, 5));
				Require(r.valid && r.reason == Reason::Ok && r.confidence >= 0.5 && ModelError(r, truth, f.picture) < kTol, Fmt("crowd under pan", r));
			}
			{
				const Params truth = Pan4K();
				Field bars(Grid4K());
				bars.FromModel(truth);
				bars.AddNoise(0.05, 53);
				bars.AddBars(17, 17);
				Fitter fitter(TL());
				const CameraMotion rb = fitter.Fit(bars.Input(kPairSeconds, 5));
				Require(rb.valid && rb.confidence >= 0.5 && ModelError(rb, truth, bars.picture) < kTol, Fmt("letterbox", rb));
			}
		}
	};

	// R1-GATES: the dynamic-texture (water-like) detector (Config::dynTexture).
	TEST_CLASS(CameraDynTextureTests)
	{
	public:
		static Config DT() { Config c; c.dynTexture = true; return c; }

		// A pan whose reliable block per cell (trust 1) follows the camera while every other block is water: random vectors
		// (amplitude 3 px) of lower trust, different in every pair. The fitter samples one block per cell, so the fit itself is
		// clean; the detector sees the whole block field.
		static Field AnchoredWater(uint64_t seed, double amplitude, double waterShareOfBlocks = 1.0)
		{
			Field f(Grid4K());
			f.FromModel(Pan4K());
			SplitMix64 rng(seed);
			for (int y = 0; y < f.gridH; ++y)
				for (int x = 0; x < f.gridW; ++x)
				{
					const size_t i = f.Index(x, y);
					const bool anchor = (x % 5 == 2) && (y % 5 == 2);
					if (anchor) continue;
					f.trust[i] = 0.9f;
					if (rng.Unit() <= waterShareOfBlocks)
					{
						f.fx[i] += static_cast<float>((rng.Unit() - 0.5) * 2 * amplitude);
						f.fy[i] += static_cast<float>((rng.Unit() - 0.5) * 2 * amplitude);
					}
				}
			return f;
		}

		static std::vector<CameraMotion> WaterSequence(const Config& c, int pairs)
		{
			Fitter fitter(c);
			std::vector<CameraMotion> out;
			for (int i = 0; i < pairs; ++i)
			{
				Field f = AnchoredWater(700 + i, 3.0);
				out.push_back(fitter.Fit(f.Input(kPairSeconds, 5 + i)));
			}
			return out;
		}

		TEST_METHOD(WaterLikeFieldIsAmbiguousWithReasonCode)
		{
			// Premise: without the detector the clean anchors make the fit usable.
			const std::vector<CameraMotion> off = WaterSequence(Config(), 3);
			for (const CameraMotion& r : off)
				Require(r.valid && r.reason == Reason::Ok && r.confidence >= 0.5 && r.verdictFlags == 0, "premise (detector off): " + Describe(r));
			const std::vector<CameraMotion> on = WaterSequence(DT(), 3);
			for (size_t i = 0; i < on.size(); ++i)
			{
				const CameraMotion& r = on[i];
				Require(r.valid && r.reason == Reason::Ambiguous && r.confidence < 0.5 && (r.verdictFlags & kVerdictDynamicTexture) != 0,
					"water-like field must be Ambiguous with the dynamic-texture flag, pair " + std::to_string(i) + ": " + Describe(r));
				Require(!ReasonUsable(r.reason), "never usable by a consumer");
				Require(std::string(ReasonTextOf(r.reason, r.verdictFlags)).find("dynamic texture") != std::string::npos, "status text names the cause");
				Require(r.signals.dynShare >= 0.5 && r.signals.dynSpatial >= 0.5, "statistics recorded: share=" + std::to_string(r.signals.dynShare)
					+ " spatial=" + std::to_string(r.signals.dynSpatial));
				if (i > 0)
					Require(r.signals.dynTemporal >= 0.6, "temporal incoherence recorded: " + std::to_string(r.signals.dynTemporal));
			}
		}

		// An invalid fit between two water pairs resets the detector history: the pair after it has no previous residual field.
		TEST_METHOD(InvalidFitResetsTheDetectorHistory)
		{
			Fitter fitter(DT());
			const CameraMotion a = fitter.Fit(AnchoredWater(900, 3.0).Input(kPairSeconds, 5));
			Require(a.valid, "premise: first water pair fits: " + Describe(a));
			Field empty(Grid4K());
			empty.FromModel(Pan4K());
			for (size_t i = 0; i < empty.trust.size(); ++i) empty.trust[i] = 0.0f;
			const CameraMotion bad = fitter.Fit(empty.Input(kPairSeconds, 6));
			Require(!bad.valid, "premise: a field without trusted blocks is not a valid fit: " + Describe(bad));
			const CameraMotion c = fitter.Fit(AnchoredWater(901, 3.0).Input(kPairSeconds, 7));
			Require(c.valid && c.signals.dynTemporal == 0.0, "no temporal term across an invalid pair, got " + std::to_string(c.signals.dynTemporal));
			Fitter control(DT());
			control.Fit(AnchoredWater(900, 3.0).Input(kPairSeconds, 5));
			const CameraMotion d = control.Fit(AnchoredWater(901, 3.0).Input(kPairSeconds, 6));
			Require(d.signals.dynTemporal > 0.0, "control: consecutive valid pairs do have a temporal term");
		}

		// Real-looking content stays usable: a pan, a pan with a coherent 40 % foreground, a pan with a small-object crowd
		// (45 % of the blocks in 2 x 2 movers with random vectors).
		TEST_METHOD(PansCrowdsAndForegroundsAreNotFlagged)
		{
			Fitter fitter(DT());
			for (int i = 0; i < 4; ++i)
			{
				Field f(Grid4K());
				f.FromModel(Pan4K());
				f.AddNoise(0.05, 800 + i);
				const CameraMotion r = fitter.Fit(f.Input(kPairSeconds, 5 + i));
				Require(r.valid && r.reason == Reason::Ok && r.confidence >= 0.5 && r.verdictFlags == 0, "pan: " + Describe(r));
			}
			{
				Fitter fc(DT());
				for (int i = 0; i < 3; ++i)
				{
					Field f(Grid4K());
					f.FromModel(Pan4K());
					SplitMix64 rng(41 + i);
					for (int y = 0; y + 1 < f.gridH; y += 2)
						for (int x = 0; x + 1 < f.gridW; x += 2)
							if (rng.Unit() < 0.45) f.AddObject(x, y, 2, 2, (rng.Unit() - 0.5) * 80, (rng.Unit() - 0.5) * 80);
					f.AddNoise(0.05, 42 + i);
					const CameraMotion r = fc.Fit(f.Input(kPairSeconds, 5 + i));
					Require(r.valid && r.reason == Reason::Ok && r.confidence >= 0.5 && r.verdictFlags == 0, "crowd under pan: " + Describe(r));
				}
			}
			{
				Fitter ff(DT());
				for (int i = 0; i < 3; ++i)
				{
					Field f(Grid4K());
					f.FromModel(Pan4K());
					f.AddObject(10, 10, 60, 60, -12, 9);
					f.AddNoise(0.05, 60 + i);
					const CameraMotion r = ff.Fit(f.Input(kPairSeconds, 5 + i));
					Require(r.valid && r.reason == Reason::Ok && r.confidence >= 0.5 && r.verdictFlags == 0, "coherent foreground: " + Describe(r));
				}
			}
		}

		// Off: the detector state is never touched, the record carries no detector fields, whatever the thresholds are.
		TEST_METHOD(DetectorOffIsBitIdentical)
		{
			Config odd;
			odd.dynTexture = false;
			odd.dynTextureCfg.minShare = 0.0; odd.dynTextureCfg.minTemporal = 0.0; odd.dynTextureCfg.minSpatial = 0.0; odd.dynTextureCfg.agreeRatio = 0.01;
			const std::vector<CameraMotion> a = WaterSequence(Config(), 4), b = WaterSequence(odd, 4);
			for (size_t i = 0; i < a.size(); ++i)
			{
				Require(a[i].valid == b[i].valid && a[i].reason == b[i].reason && SameBits(a[i].confidence, b[i].confidence)
					&& SameParams(a[i].params, b[i].params) && SameSignals(a[i].signals, b[i].signals) && SameBlocks(a[i], b[i]), "record " + std::to_string(i) + " differs");
				Require(a[i].verdictFlags == 0 && a[i].signals.dynShare == 0 && a[i].signals.dynTemporal == 0 && a[i].signals.dynSpatial == 0, "no detector fields when off");
			}
		}

		TEST_METHOD(DetectorIsDeterministic)
		{
			const std::vector<CameraMotion> a = WaterSequence(DT(), 4), b = WaterSequence(DT(), 4);
			for (size_t i = 0; i < a.size(); ++i)
				Require(a[i].valid == b[i].valid && a[i].reason == b[i].reason && SameBits(a[i].confidence, b[i].confidence) && SameParams(a[i].params, b[i].params)
					&& SameBits(a[i].signals.dynShare, b[i].signals.dynShare) && SameBits(a[i].signals.dynTemporal, b[i].signals.dynTemporal)
					&& SameBits(a[i].signals.dynSpatial, b[i].signals.dynSpatial) && a[i].verdictFlags == b[i].verdictFlags, "record " + std::to_string(i) + " differs between runs");
		}

		// A cut clears the previous residual field: the first water pair after a cut has no temporal term (detected on share and spatial alone).
		TEST_METHOD(CutClearsDetectorHistory)
		{
			Fitter fitter(DT());
			Field w = AnchoredWater(900, 3.0);
			fitter.Fit(w.Input(kPairSeconds, 5));
			PairInput cut = w.Input(kPairSeconds, 6);
			cut.cut = true;
			fitter.Fit(cut);
			Field w2 = AnchoredWater(901, 3.0);
			const CameraMotion r = fitter.Fit(w2.Input(kPairSeconds, 7));
			Require(r.reason == Reason::Ambiguous && r.signals.dynTemporal == 0.0, "after a cut: " + Describe(r) + " temporal=" + std::to_string(r.signals.dynTemporal));
		}

		// Gemini SHOULD-2 (5bf62a248): the detector verdict is applied BEFORE Labels, so a demoted pair (confidence x 0.495) stamps no
		// Overlay (which needs a confident record) and does not run the object tracker. Before the fix Labels ran on the confident
		// pre-verdict record: a zero-motion logo over the water became Overlay and the objects were tracked, then the demotion followed.
		TEST_METHOD(DemotedDynTextureAndStaticDoNotStampOverlayOrPolluteObjects)
		{
			auto make = [](uint64_t seed)
			{
				Field f = AnchoredWater(seed, 3.0);
				f.AddLogo(100, 60, 6, 4, false);          // a static logo: zero vectors, trust 1
				f.AddObject(30, 20, 48, 32, -25, 14);     // a coherent mover for the object tracker (1536 blocks: above its 1 % support floor with margin)
				return f;
			};
			// Control: detector off, the confident pair stamps the logo as Overlay and tracks the object.
			Config offCfg; offCfg.objects = true;
			Fitter off(offCfg);
			Field f0 = make(1000);
			const CameraMotion a = off.Fit(f0.Input(kPairSeconds, 5));
			Require(a.valid && a.confidence >= 0.5 && ReasonUsable(a.reason), "premise (detector off): the pair is confident: " + Describe(a));
			Require(CountLabelInRect(a, f0, 100, 60, 6, 4, Label::Overlay) > 0, "premise (detector off): the logo is stamped Overlay: " + Describe(a));
			Require(!a.objects.empty(), "premise (detector off): the object tracker ran: " + Describe(a));
			// Detector on: the pair is demoted, and none of the above happens.
			Config onCfg = DT(); onCfg.objects = true;
			Fitter on(onCfg);
			for (int i = 0; i < 2; ++i)
			{
				Field f = make(1000 + i);
				const CameraMotion r = on.Fit(f.Input(kPairSeconds, 5 + i));
				Require(r.valid && r.reason == Reason::Ambiguous && (r.verdictFlags & kVerdictDynamicTexture) != 0, "demoted, pair " + std::to_string(i) + ": " + Describe(r));
				Require(CountLabel(r, Label::Overlay) == 0, "a demoted pair stamps no Overlay, pair " + std::to_string(i) + ": " + Describe(r) + " overlay="
					+ std::to_string(CountLabel(r, Label::Overlay)));
				Require(r.objects.empty(), "a demoted pair does not run the object tracker, pair " + std::to_string(i) + ": " + Describe(r));
			}
		}

		// Gemini NIT-1 (840f28a02): a record that carries a verdict flag seeds no h0 and so triggers no early exit on the next pair.
		// rec.hypotheses counts the candidates tried: an h0 that explains the field exits early after one (the refined h0), no h0 runs the
		// full search (more than one). Control: after a clean pan the next clean pan exits early; after a demoted water pair it does not.
		TEST_METHOD(DemotedPreviousDoesNotTriggerEarlyExit)
		{
			Fitter ctl(DT());
			Field c1(Grid4K()); c1.FromModel(Pan4K()); c1.AddNoise(0.05, 3000);
			const CameraMotion p1 = ctl.Fit(c1.Input(kPairSeconds, 5));
			Require(p1.valid && p1.verdictFlags == 0, "premise: a clean pan carries no verdict: " + Describe(p1));
			Field c2(Grid4K()); c2.FromModel(Pan4K()); c2.AddNoise(0.05, 3001);
			const CameraMotion p2 = ctl.Fit(c2.Input(kPairSeconds, 6));
			Require(p2.valid && p2.hypotheses == 1, "premise (control): a clean previous seeds h0 and the pair exits early, hypotheses=" + std::to_string(p2.hypotheses));
			Fitter on(DT());
			Field w = AnchoredWater(3002, 3.0);
			const CameraMotion d = on.Fit(w.Input(kPairSeconds, 5));
			Require(d.valid && d.reason == Reason::Ambiguous && (d.verdictFlags & kVerdictDynamicTexture) != 0, "premise: the first pair is demoted: " + Describe(d));
			double mx = 0, my = 0;
			Displacement(d.params, 0.0, 0.0, &mx, &my);
			Require(std::fabs(mx - 12.3) < 0.5 && std::fabs(my + 4.7) < 0.5, "premise: the demoted record's model would explain the pan, model=(" + std::to_string(mx) + ", " + std::to_string(my) + ")");
			Field c3(Grid4K()); c3.FromModel(Pan4K()); c3.AddNoise(0.05, 3001);
			const CameraMotion n = on.Fit(c3.Input(kPairSeconds, 6));
			Require(n.valid && n.reason == Reason::Ok && n.verdictFlags == 0, "the pair after the demotion is a clean fit: " + Describe(n));
			Require(n.hypotheses > 1, "a demoted previous seeds no h0 and no early exit, hypotheses=" + std::to_string(n.hypotheses));
		}

		// Audit4 (2de379b5b, SHOULD-4): the previous pair's residual is read where this block's content WAS (centre minus its own vector /
		// k), not at the same index. The detector is run directly, one state, on the exact model.
		static std::vector<DynTextureResult> RunDetector(const std::vector<Field>& fields, const Params& model)
		{
			DynTextureState state;
			std::vector<DynTextureResult> out;
			for (size_t i = 0; i < fields.size(); ++i)
				out.push_back(DetectDynamicTexture(DynTextureConfig(), fields[i].Input(kPairSeconds, 5 + i), model, state));
			return out;
		}

		// (a) a uniform pan: nothing disagrees, the advected raw-vector comparison is coherent everywhere (field == 0), no verdict.
		TEST_METHOD(DynTextureRejectsInfTrustAndAdvectsTemporalResidualsUnderPan)
		{
			std::vector<Field> fields;
			for (int i = 0; i < 3; ++i) { Field f(Grid4K()); f.FromModel(Pan4K()); fields.push_back(f); }
			const std::vector<DynTextureResult> r = RunDetector(fields, Pan4K());
			for (size_t i = 0; i < r.size(); ++i)
				Require(r[i].computed && r[i].share == 0.0 && r[i].field == 0.0 && r[i].temporal == 0.0 && !r[i].detected,
					"uniform pan, pair " + std::to_string(i) + ": share=" + std::to_string(r[i].share) + " field=" + std::to_string(r[i].field)
					+ " temporal=" + std::to_string(r[i].temporal));
			// An infinite trust is not a trusted block: one block in seven carries trust +inf and a vector 50 px off the pan. They are
			// skipped (share stays 0); counted, they would be 14 % disagreeing blocks.
			std::vector<Field> bad;
			for (int i = 0; i < 3; ++i)
			{
				Field f(Grid4K());
				f.FromModel(Pan4K());
				for (size_t b = 0; b < f.Count(); b += 7) { f.trust[b] = std::numeric_limits<float>::infinity(); f.fx[b] += 50.0f; f.fy[b] -= 50.0f; }
				bad.push_back(f);
			}
			const std::vector<DynTextureResult> rb = RunDetector(bad, Pan4K());
			for (size_t i = 0; i < rb.size(); ++i)
				Require(rb[i].computed && rb[i].share == 0.0 && !rb[i].detected, "infinite-trust blocks are skipped, pair " + std::to_string(i) + " share=" + std::to_string(rb[i].share));
		}

		// (b) a coherent mover (25 % patch, about 6 px per pair relative to the camera) over a panned background. The mover is TEXTURED: each
		// block carries a content-attached residual offset (+-3 px, a fixed pattern indexed by its position inside the patch) that moves with
		// the object, one block per pair. Only the advected lookup (this block's centre minus its own vector) finds the same content in the
		// previous pair; the same-index lookup of the earlier code compares different content. Sensitivity control: the same mover with the
		// pattern re-drawn at random every pair must read as incoherent.
		static Field TexturedMover(int pair, bool randomPattern)
		{
			Field f(Grid4K());
			f.FromModel(Pan4K());
			SplitMix64 rng(3300 + pair);
			const int x0 = 40 + pair, y0 = 50, w = 120, h = 68;
			for (int v = 0; v < h; ++v)
				for (int u = 0; u < w; ++u)
				{
					const size_t i = f.Index(x0 + u, y0 + v);
					double ox = ((u * 7 + v * 13) % 5 - 2) * 1.5, oy = ((u * 3 + v * 7) % 5 - 2) * 1.5;
					if (randomPattern) { ox = (rng.Unit() - 0.5) * 12.0; oy = (rng.Unit() - 0.5) * 12.0; }
					f.fx[i] = static_cast<float>(18.3 + ox);
					f.fy[i] = static_cast<float>(-4.7 + oy);
					f.trust[i] = 1.0f;
				}
			return f;
		}

		TEST_METHOD(CamfixR2FDynTextureCoherentMoverIsNotIncoherent)
		{
			std::vector<Field> fields, shuffled;
			for (int i = 0; i < 4; ++i) { fields.push_back(TexturedMover(i, false)); shuffled.push_back(TexturedMover(i, true)); }
			// Premise: a same-index lookup would call this textured mover incoherent (the old comparison), so the advected one earns the pass.
			{
				const Field& a = fields[0];
				const Field& b = fields[1];
				int compared = 0, incoh = 0;
				for (int v = 0; v < 68; ++v)
					for (int u = 0; u < 120; ++u)
					{
						const size_t i = b.Index(41 + u, 50 + v);
						const double rx = b.fx[i] - 12.3, ry = b.fy[i] + 4.7, px = a.fx[i] - 12.3, py = a.fy[i] + 4.7;
						const double rm = std::sqrt(rx * rx + ry * ry), pm = std::sqrt(px * px + py * py);
						++compared;
						if (std::sqrt((rx - px) * (rx - px) + (ry - py) * (ry - py)) > std::max(0.75, 0.5 * std::max(rm, pm))) ++incoh;
					}
				Require(static_cast<double>(incoh) / compared >= 0.4, "premise: a same-index lookup sees this mover as incoherent, share=" + std::to_string(static_cast<double>(incoh) / compared));
			}
			const std::vector<DynTextureResult> r = RunDetector(fields, Pan4K());
			const std::vector<DynTextureResult> s = RunDetector(shuffled, Pan4K());
			for (size_t i = 1; i < r.size(); ++i)
			{
				Require(r[i].computed && r[i].share > 0.15 && r[i].share < 0.4, "premise: the mover is about a quarter of the blocks, pair " + std::to_string(i)
					+ " share=" + std::to_string(r[i].share));
				Require(r[i].haveTemporal, "premise: the mover blocks are compared with the previous pair, pair " + std::to_string(i));
				Require(r[i].temporal < 0.2 && !r[i].detected, "a coherent textured mover must stay coherent, pair " + std::to_string(i) + " temporal=" + std::to_string(r[i].temporal));
				Require(s[i].haveTemporal && s[i].temporal >= 0.6, "sensitivity control: a re-drawn pattern is incoherent, pair " + std::to_string(i) + " temporal=" + std::to_string(s[i].temporal));
			}
		}

		// (c) water over the same pan: random residuals, no coherence across pairs or neighbours.
		TEST_METHOD(CamfixR2FDynTextureWaterIsDetectedUnderPan)
		{
			std::vector<Field> fields;
			for (int i = 0; i < 3; ++i) fields.push_back(AnchoredWater(3100 + i, 3.0));
			const std::vector<DynTextureResult> r = RunDetector(fields, Pan4K());
			for (size_t i = 1; i < r.size(); ++i)
				Require(r[i].computed && r[i].haveTemporal && r[i].share >= 0.5 && r[i].temporal >= 0.6 && r[i].spatial >= 0.5 && r[i].detected,
					"water, pair " + std::to_string(i) + " share=" + std::to_string(r[i].share) + " temporal=" + std::to_string(r[i].temporal)
					+ " spatial=" + std::to_string(r[i].spatial));
		}

		// Gemini SHOULD-1 (e34f08a3e): with resolvedPrecPx > 0 the detector uses the fit's final precision for its threshold (3 x it); 0 keeps
		// the nominal precision. Water of +-1.2 px: against the nominal 0.25 px (threshold 0.75) it disagrees; against a final precision
		// of 1.0 px (threshold 3) every residual agrees.
		TEST_METHOD(CamfixR2FDynTextureAndStaticUseFitPrecision)
		{
			Field f = AnchoredWater(3200, 1.2);
			auto run = [&](double resolved)
			{
				DynTextureState s;
				const PairInput in = f.Input(kPairSeconds, 5);
				return DetectDynamicTexture(DynTextureConfig(), in, Pan4K(), s, resolved);
			};
			const DynTextureResult nominal = run(0.0), same = run(0.25), widened = run(1.0);
			Require(nominal.computed && nominal.share >= 0.5, "premise: against the nominal precision the water disagrees, share=" + std::to_string(nominal.share));
			Require(same.share == nominal.share, "premise: an explicit 0.25 is the nominal value");
			Require(widened.computed && widened.share == 0.0 && !widened.detected, "the fit's final precision sets the threshold, share=" + std::to_string(widened.share));
		}

		// F-05: Per-scene physical invariants across pans, zooms, rotation, perspective, multi-object, dynamic texture,
		// coherent/incoherent movers, near-threshold boundary, and 4K 8-px FullFinalRefine / DynamicTexture / ObjectTracker.
		// Replaces brittle raw-double FNV-1a pin with derived pose error, verdict, object-count, and negative-control checks.
		TEST_METHOD(McCpuCameraCorpusPhysicalInvariants)
		{
			Config cfg = DT();
			cfg.staticCamera = true;
			cfg.objects = true;
			cfg.maxObjects = 4;

			// Rigid synthetic camera motions: pose error <= 0.25 px (2x NVOF 1/8-px grid precision) & usable.
			const Params rigidTruths[4] = { Pan4K(), ZoomModel(1.02), Rot1Deg(), Persp4K() };
			for (int i = 0; i < 4; ++i)
			{
				Field f(Grid4K());
				f.FromModel(rigidTruths[i]);
				f.AddNoise(0.05, 1001 + i);
				Fitter fitter(cfg);
				PairInput in = f.Input(kPairSeconds, 50 + i);
				in.fullFinalRefine = true;
				const CameraMotion r = fitter.Fit(in);
				const double errPx = ModelError(r, rigidTruths[i], f.picture) * std::hypot(f.picture.Width(), f.picture.Height());
				Require(r.valid && ReasonUsable(r.reason) && r.confidence >= 0.5 && r.finalRefineCells > 0,
					Fmt(("rigid scene " + std::to_string(i)).c_str(), r));
				Require(errPx <= 0.25, "rigid scene " + std::to_string(i) + " pose error px=" + std::to_string(errPx));
				Require((r.verdictFlags & kVerdictDynamicTexture) == 0, "rigid scene has no dynamic-texture flag");
			}

			// Multi-object pan: recovers true camera pan + >= 3 distinct movers (each >= 1% of 240x135 = 324 blocks).
			{
				Field f(Grid4K());
				f.FromModel(Pan4K());
				f.AddObject(20, 15, 24, 20, -15.0, 8.0);
				f.AddObject(100, 20, 24, 20, 18.0, -6.0);
				f.AddObject(180, 70, 24, 20, -9.0, -14.0);
				f.AddNoise(0.05, 1005);
				Fitter fitter(cfg);
				PairInput in = f.Input(kPairSeconds, 54);
				in.fullFinalRefine = true;
				const CameraMotion r = fitter.Fit(in);
				const double errPx = ModelError(r, Pan4K(), f.picture) * std::hypot(f.picture.Width(), f.picture.Height());
				Require(r.valid && ReasonUsable(r.reason) && r.confidence >= 0.5 && errPx <= 0.25,
					Fmt("multi-object pan", r) + " errPx=" + std::to_string(errPx));
				Require(r.objects.size() >= 3, "expected >= 3 tracked objects");
			}

			// Anchored water sequence (3 frames): demoted by dynamic-texture detector.
			{
				Fitter fitter(cfg);
				CameraMotion last;
				for (uint64_t s = 0; s < 3; ++s)
				{
					Field f = AnchoredWater(1100 + s, 3.0);
					PairInput in = f.Input(kPairSeconds, 55 + s);
					in.fullFinalRefine = true;
					last = fitter.Fit(in);
				}
				Require(last.valid && (!ReasonUsable(last.reason) || last.confidence < 0.5),
					Fmt("anchored water must not be usable", last));
			}

			// Textured movers (coherent vs incoherent) + near-threshold boundary:
			// Use a 100x64 local textured mover on Grid4K (19.8% area -> ratio 0.247 < 0.325 kAmbiguousGate and
			// dynShare ~ 0.20 > 0.15) so the coherent mover remains a genuinely usable camera pan (ReasonUsable,
			// confidence >= 0.5, no static/dynTexture veto, errPx <= 0.25, dynTemporal < 0.2), while the matching
			// randomly re-drawn mover on the exact same region shows high temporal incoherence (dynTemporal >= 0.5).
			{
				auto makeMover20 = [](int pair, bool randomPattern) {
					Field f(Grid4K());
					f.FromModel(Pan4K());
					SplitMix64 rng(3300 + pair);
					const int x0 = 40 + pair, y0 = 35, w = 100, h = 64;
					for (int v = 0; v < h; ++v)
						for (int u = 0; u < w; ++u)
						{
							const size_t i = f.Index(x0 + u, y0 + v);
							double ox = ((u * 7 + v * 13) % 5 - 2) * 1.5;
							double oy = ((u * 3 + v * 7) % 5 - 2) * 1.5;
							if (randomPattern)
							{
								ox = (rng.Unit() - 0.5) * 12.0;
								oy = (rng.Unit() - 0.5) * 12.0;
							}
							f.fx[i] = static_cast<float>(18.3 + ox);
							f.fy[i] = static_cast<float>(-4.7 + oy);
							f.trust[i] = 1.0f;
						}
					return f;
				};

				Fitter coherentFitter(cfg);
				double coherentLastTemp = 0.0;
				for (int p = 0; p < 3; ++p)
				{
					Field f = makeMover20(p, false);
					PairInput in = f.Input(kPairSeconds, 60 + p);
					in.fullFinalRefine = true;
					const CameraMotion r = coherentFitter.Fit(in);
					const double errPx = ModelError(r, Pan4K(), f.picture) * std::hypot(f.picture.Width(), f.picture.Height());
					Require(r.valid && ReasonUsable(r.reason) && r.confidence >= 0.5 &&
						(r.verdictFlags & kVerdictStaticCamera) == 0 &&
						(r.verdictFlags & kVerdictDynamicTexture) == 0 &&
						errPx <= 0.25,
						Fmt(("coherent mover pair " + std::to_string(p)).c_str(), r) + " errPx=" + std::to_string(errPx));
					if (p >= 1)
					{
						Require(std::isfinite(r.signals.dynTemporal) && r.signals.dynTemporal < 0.2,
							"coherent mover must stay temporally coherent, dynTemporal=" + std::to_string(r.signals.dynTemporal));
						coherentLastTemp = r.signals.dynTemporal;
					}
				}

				Fitter incoherentFitter(cfg);
				for (int p = 0; p < 3; ++p)
				{
					Field f = makeMover20(p, true);
					PairInput in = f.Input(kPairSeconds, 70 + p);
					in.fullFinalRefine = true;
					const CameraMotion r = incoherentFitter.Fit(in);
					Require(r.valid && std::isfinite(r.confidence) && std::isfinite(r.signals.dynShare) &&
						r.signals.dynShare > 0.15,
						"incoherent mover must show elevated dynShare, got=" + std::to_string(r.signals.dynShare));
					if (p >= 1)
					{
						Require(std::isfinite(r.signals.dynTemporal) && r.signals.dynTemporal >= 0.5 &&
							r.signals.dynTemporal > coherentLastTemp + 0.3,
							"incoherent mover must have high dynTemporal vs coherent mover, incoh=" +
							std::to_string(r.signals.dynTemporal) + " coh=" + std::to_string(coherentLastTemp));
					}
				}

				Fitter boundaryFitter(cfg);
				Field fb(Grid4K());
				fb.FromModel(PanModel(4.0, 3.0));
				const double thr = std::max(cfg.dynTextureCfg.absSigmas * 0.25, cfg.dynTextureCfg.rel * 5.0);
				for (size_t i = 0; i < fb.Count(); ++i)
				{
					const double eps = (static_cast<int>(i % 7) - 3) * 1e-6;
					fb.fx[i] = static_cast<float>(4.0 + (thr + eps) * ((i & 1) ? 0.6 : 1.0));
					fb.fy[i] = static_cast<float>(3.0 + (thr + eps) * ((i & 1) ? 0.8 : 0.0));
				}
				PairInput inB = fb.Input(kPairSeconds, 80);
				inB.fullFinalRefine = true;
				const CameraMotion rB = boundaryFitter.Fit(inB);
				const double errBPx = ModelError(rB, PanModel(4.0, 3.0), fb.picture) * std::hypot(fb.picture.Width(), fb.picture.Height());
				Require(rB.valid && std::isfinite(rB.confidence) && std::isfinite(rB.signals.dynShare) && errBPx <= 1.0,
					Fmt("boundary scene well-formed", rB) + " errPx=" + std::to_string(errBPx));
			}

			// 4K 8-px functional parity: 3-object pan + 15% dynamic texture + zero-noise rigid negative control.
			GridSpec g4k8;
			g4k8.w = 480; g4k8.h = 270; g4k8.blockSize = 8;
			Field fPan(g4k8);
			fPan.FromModel(Pan4K());
			fPan.AddObject(20, 20, 96, 72, -14.0, 9.0);
			fPan.AddObject(280, 30, 88, 68, 17.0, -7.0);
			fPan.AddObject(120, 140, 100, 76, -8.0, -13.0);
			fPan.AddNoise(0.05, 2001);

			Config fitCfg;
			fitCfg.maxObjects = 4;
			Fitter fit4k(fitCfg);
			PairInput pin = fPan.Input(kPairSeconds, 1);
			pin.fullFinalRefine = true;
			const CameraMotion ref4k = fit4k.Fit(pin);
			const double err4kPx = ModelError(ref4k, Pan4K(), fPan.picture) * std::hypot(fPan.picture.Width(), fPan.picture.Height());
			Require(ref4k.valid && ReasonUsable(ref4k.reason) && ref4k.finalRefineCells > 0 && err4kPx <= 0.25,
				Fmt("4k8 3-object pan", ref4k) + " errPx=" + std::to_string(err4kPx));

			ObjectInput oIn;
			oIn.fwdX = fPan.fx.data(); oIn.fwdY = fPan.fy.data(); oIn.trust = fPan.trust.data();
			oIn.label = ref4k.blocks->label.data();
			oIn.gridW = g4k8.w; oIn.gridH = g4k8.h; oIn.blockSize = g4k8.blockSize;
			oIn.picture = fPan.picture; oIn.precisionPx = 0.125; oIn.seed = 42;
			ObjectConfig oCfg; oCfg.maxObjects = 4;
			ObjectTracker tracker;
			std::vector<uint8_t> objIds;
			const std::vector<ObjectModel> oRef = tracker.Update(oIn, oCfg, objIds);
			Require(oRef.size() >= 3, "4k8 objects found >= 3");

			Field fDynA(g4k8), fDynB(g4k8);
			fDynA.FromModel(Pan4K()); fDynA.AddNoise(0.05, 2002);
			fDynB.FromModel(Pan4K()); fDynB.AddNoise(0.05, 2003);
			{
				SplitMix64 rng(2004);
				for (size_t i = 0; i < fDynA.Count(); ++i)
					if (rng.Unit() < 0.15)
					{
						fDynA.fx[i] += static_cast<float>((rng.Unit() - 0.5) * 16.0);
						fDynA.fy[i] += static_cast<float>((rng.Unit() - 0.5) * 16.0);
						fDynB.fx[i] += static_cast<float>((rng.Unit() - 0.5) * 16.0);
						fDynB.fy[i] += static_cast<float>((rng.Unit() - 0.5) * 16.0);
					}
			}
			DynTextureState dtState;
			const DynTextureConfig dtCfg;
			DetectDynamicTexture(dtCfg, fDynA.Input(kPairSeconds, 1), Pan4K(), dtState, 0.25);
			const DynTextureResult dtRef = DetectDynamicTexture(dtCfg, fDynB.Input(kPairSeconds, 2), Pan4K(), dtState, 0.25);
			Require(dtRef.computed && std::isfinite(dtRef.share) && dtRef.share > 0.05, "4k8 dynamic-texture share elevated");

			// Negative control: zero-noise rigid 4K pan yields zero dynamic texture and zero objects.
			Field fClean(g4k8);
			fClean.FromModel(Pan4K());
			Fitter cleanFit(fitCfg);
			PairInput cleanIn = fClean.Input(kPairSeconds, 1);
			cleanIn.fullFinalRefine = true;
			const CameraMotion cleanRec = cleanFit.Fit(cleanIn);
			Require(cleanRec.valid && ReasonUsable(cleanRec.reason) && cleanRec.objects.empty(), "negative control: clean pan has no objects");
			DynTextureState dtCleanState;
			DetectDynamicTexture(dtCfg, fClean.Input(kPairSeconds, 1), Pan4K(), dtCleanState, 0.25);
			const DynTextureResult dtClean = DetectDynamicTexture(dtCfg, fClean.Input(kPairSeconds, 2), Pan4K(), dtCleanState, 0.25);
			Require(dtClean.computed && !dtClean.detected && dtClean.share < 0.01, "negative control: clean pan is not dynamic texture");
		}

		// F-05: 15-iteration 4K 8-px timing harness moved out of Cpu into dedicated Bench lane.
		BEGIN_TEST_METHOD_ATTRIBUTE(McCpuCamera4KCostBench)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Bench")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(McCpuCamera4KCostBench)
		{
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Bench, "McCpuCamera4KCostBench",
				HardwarePrerequisites::BenchOptedIn(), "set VP_TEST_BENCH=1 to run 4K CPU camera timing benchmark"))
				return;
			GridSpec g4k8;
			g4k8.w = 480; g4k8.h = 270; g4k8.blockSize = 8;
			Field fPan(g4k8);
			fPan.FromModel(Pan4K());
			fPan.AddObject(20, 20, 96, 72, -14.0, 9.0);
			fPan.AddObject(280, 30, 88, 68, 17.0, -7.0);
			fPan.AddObject(120, 140, 100, 76, -8.0, -13.0);
			fPan.AddNoise(0.05, 2001);

			Field fDynA(g4k8), fDynB(g4k8);
			fDynA.FromModel(Pan4K()); fDynA.AddNoise(0.05, 2002);
			fDynB.FromModel(Pan4K()); fDynB.AddNoise(0.05, 2003);
			{
				SplitMix64 rng(2004);
				for (size_t i = 0; i < fDynA.Count(); ++i)
					if (rng.Unit() < 0.15)
					{
						fDynA.fx[i] += static_cast<float>((rng.Unit() - 0.5) * 16.0);
						fDynA.fy[i] += static_cast<float>((rng.Unit() - 0.5) * 16.0);
						fDynB.fx[i] += static_cast<float>((rng.Unit() - 0.5) * 16.0);
						fDynB.fy[i] += static_cast<float>((rng.Unit() - 0.5) * 16.0);
					}
			}

			Config fitCfg;
			fitCfg.maxObjects = 4;
			Fitter benchFit(fitCfg);
			PairInput pin = fPan.Input(kPairSeconds, 1);
			pin.fullFinalRefine = true;
			const CameraMotion ref4k = benchFit.Fit(pin);
			const int kIters = 15;
			std::vector<double> fitUs(kIters), dynUs(kIters), objUs(kIters);
			for (int it = 0; it < kIters; ++it)
			{
				PairInput p = fPan.Input(kPairSeconds, 2 + it);
				p.fullFinalRefine = true;
				const auto t0 = std::chrono::steady_clock::now();
				const CameraMotion r = benchFit.Fit(p);
				fitUs[it] = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count();
				Require(r.valid && r.finalRefineCells > 0, "4k8 fit valid");
			}

			DynTextureState dtState;
			const DynTextureConfig dtCfg;
			const PairInput dInA = fDynA.Input(kPairSeconds, 1);
			const PairInput dInB = fDynB.Input(kPairSeconds, 2);
			DetectDynamicTexture(dtCfg, dInA, Pan4K(), dtState, 0.25);
			for (int it = 0; it < kIters; ++it)
			{
				const auto t0 = std::chrono::steady_clock::now();
				const DynTextureResult r = DetectDynamicTexture(dtCfg, (it & 1) ? dInA : dInB, Pan4K(), dtState, 0.25);
				dynUs[it] = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count();
				Require(r.computed, "4k8 dyn computed");
			}

			ObjectInput oIn;
			oIn.fwdX = fPan.fx.data(); oIn.fwdY = fPan.fy.data(); oIn.trust = fPan.trust.data();
			oIn.label = ref4k.blocks->label.data();
			oIn.gridW = g4k8.w; oIn.gridH = g4k8.h; oIn.blockSize = g4k8.blockSize;
			oIn.picture = fPan.picture; oIn.precisionPx = 0.125; oIn.seed = 42;
			ObjectConfig oCfg; oCfg.maxObjects = 4;
			ObjectTracker tracker;
			std::vector<uint8_t> objIds;
			const std::vector<ObjectModel> oRef = tracker.Update(oIn, oCfg, objIds);
			Require(oRef.size() >= 3, "4k8 objects found");
			for (int it = 0; it < kIters; ++it)
			{
				tracker.Reset();
				const auto t0 = std::chrono::steady_clock::now();
				const std::vector<ObjectModel> om = tracker.Update(oIn, oCfg, objIds);
				objUs[it] = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count();
				Require(om.size() == oRef.size(), "4k8 objects stable");
			}

			std::sort(fitUs.begin(), fitUs.end());
			std::sort(dynUs.begin(), dynUs.end());
			std::sort(objUs.begin(), objUs.end());
			char report[512];
			std::snprintf(report, sizeof(report),
				"MC-CPU-CAMERA 4K-8px timing (p50/p95 us): Fit+FullFinalRefine %.1f/%.1f, DynamicTexture %.1f/%.1f, ObjectTracker %.1f/%.1f\n",
				fitUs[kIters / 2], fitUs[(kIters * 95) / 100],
				dynUs[kIters / 2], dynUs[(kIters * 95) / 100],
				objUs[kIters / 2], objUs[(kIters * 95) / 100]);
			Logger::WriteMessage(report);
		}

		// ---- Round 4/5 Red-Team adversarial tests (N1, M1, and Option (c) two-layer resolution + negative controls) ----

		TEST_METHOD(CamfixR5N1VectorConsistencyAndHistoryRatesPreservedAcrossGrainyR3)
		{
			// Synthetic low-light, heavy-grain 1080p pair (s = 2.0, 960 x 540 luma, mean luma ~83 codes, +-8 codes film grain)
			// where the true pixel motion is static (0.0, 0.0) while the forward/backward vector fields carry a self-consistent
			// estimator bias (+0.45, +0.45) px (hypot = 0.636 px <= 3 * precisionPx = 0.66 px at precisionPx = 0.22 px, while
			// 0.636 / (4 * 0.22) = 0.723 -> devTerm = 0.277 < 0.30 would falsely trigger InverseMismatch if Finish judged
			// backward consistency against the R3-refined model instead of the vector fit's model).
			const int frameW = 1920, frameH = 1080;
			const double s = 2.0;
			const int lw = static_cast<int>(frameW / s), lh = static_cast<int>(frameH / s);
			GridSpec g1080;
			g1080.w = (frameW + 15) / 16;
			g1080.h = (frameH + 15) / 16;
			g1080.blockSize = 16.0;
			const Rect pic1080 = R3Scenes::Pic(frameW, frameH);

			const double trueTx = 0.0, trueTy = 0.0;
			const double biasX = 0.45, biasY = 0.45;
			const double precPx = 0.22;   // 3 * 0.22 = 0.66 px > 0.636 px R3 gate; 4 * 0.22 = 0.88 px backward gate

			const std::vector<R3Scenes::Wave> waves = R3Scenes::MakeWaves(21, s, 60.0);
			const std::vector<uint8_t> lumA1 = R3Scenes::To8(
				R3Scenes::RenderD(lw, lh, s, std::vector<R3Scenes::Layer>(1, R3Scenes::Shifted(waves, 0.0, 0.0)), 1.0, -45.0, 101, 8.0));
			const std::vector<uint8_t> lumB1 = R3Scenes::To8(
				R3Scenes::RenderD(lw, lh, s, std::vector<R3Scenes::Layer>(1, R3Scenes::Shifted(waves, trueTx, trueTy)), 1.0, -45.0, 102, 8.0));
			const std::vector<uint8_t> lumB2 = R3Scenes::To8(
				R3Scenes::RenderD(lw, lh, s, std::vector<R3Scenes::Layer>(1, R3Scenes::Shifted(waves, trueTx, trueTy)), 1.0, -45.0, 103, 8.0));

			auto makeBiasedCrowdField = [&](uint64_t noiseSeed)
			{
				Field f(g1080, pic1080);
				f.FromModel(PanModel(trueTx + biasX, trueTy + biasY), true);
				f.AddNoise(0.12, noiseSeed);
				// 40% scattered crowd movers so background vector rawShare is ~0.60 (>= inlierShareHi = 0.55 -> inlierShare == 1.0),
				// whereas shifting the candidate by -0.636 px without N1 drops background blocks near the positive noise edge.
				SplitMix64 crng(noiseSeed ^ 0x55AA1234ull);
				for (int y = 0; y + 1 < f.gridH; y += 2)
					for (int x = 0; x + 1 < f.gridW; x += 2)
						if (crng.Unit() < 0.40)
							f.AddObject(x, y, 2, 2, (crng.Unit() - 0.5) * 60.0, (crng.Unit() - 0.5) * 60.0);
				return f;
			};

			const Field f1 = makeBiasedCrowdField(5101);
			const Field f2 = makeBiasedCrowdField(5102);

			// Same-input vector-only negative control: without R3 luma refinement, the fitter stays stuck at (+0.45, +0.45) px.
			CameraMotion vecOnly;
			{
				Fitter fVec;
				PairInput inVec = f1.Input(kPairSeconds, 5);
				inVec.precisionPx = precPx;
				vecOnly = fVec.Fit(inVec);
				Require(vecOnly.valid && vecOnly.reason == Reason::Ok && vecOnly.confidence >= 0.5, Fmt("vector-only baseline", vecOnly));
				const double vecBiasErr = std::hypot(vecOnly.params.h[2] - trueTx, vecOnly.params.h[5] - trueTy);
				Assert::IsTrue(vecBiasErr > 0.50, L"same-input negative control: vector-only fit retains the > 0.5 px vector bias");
			}

			// Pair 1 + Pair 2 + post-cut seeded Pair 3->4 under grainy R3 refinement:
			Fitter fitter;
			PhotometricInput photo1;
			photo1.luma = R3Scenes::View8(lumA1, lumB1, lw, lh, s);
			PairInput in1 = f1.Input(kPairSeconds, 5);
			in1.precisionPx = precPx;
			in1.photometric = &photo1;
			const CameraMotion r1 = fitter.Fit(in1);
			Assert::IsTrue(photo1.outcome == PhotometricOutcome::Refined, L"grainy low-light R3 must refine the biased vector model");
			Assert::IsTrue(photo1.result.status == RefineStatus::Refined, L"grainy low-light R3 status must be Refined");
			// Verify the heavy film grain genuinely exceeds the legacy 8.0 codes^2 floor while staying inside M1's Huber knee cost.
			const double sigma1Sq = photo1.result.robustSigma * photo1.result.robustSigma;
			Assert::IsTrue(photo1.result.residualAfter > kPhotometricBrightnessFloorCodes2,
				L"premise: grainy low-light residual exceeds the legacy 8.0 codes^2 floor");
			Assert::IsTrue(photo1.result.residualAfter <= kPhotometricKneeCostPerSigma2 * sigma1Sq,
				L"M1: grainy low-light residual lies within kPhotometricKneeCostPerSigma2 * sigma^2");
			Require(r1.valid && r1.reason == Reason::Ok && r1.confidence >= 0.5, Fmt("N1 grainy R3 pair 1", r1));
			Assert::AreEqual<uint8_t>(0, static_cast<uint8_t>(r1.verdictFlags & kVerdictPhotometricDisagreement),
				L"agreeing grainy R3 refine must not flag photometric disagreement");
			Assert::IsTrue(std::hypot(r1.params.h[2] - trueTx, r1.params.h[5] - trueTy) < 0.12,
				L"R3 recovers the true pixel luma motion within 0.12 px despite heavy film grain");
			// N1: vector self-consistency signals (inlierShare, inverse) are evaluated on the vector fit, not the R3-shifted model.
			Assert::IsTrue(SameBits(r1.signals.inlierShare, vecOnly.signals.inlierShare),
				L"N1: vector inlierShare is preserved bit-for-bit across R3 refinement");
			Assert::IsTrue(r1.signals.inverse > 0.90,
				L"N1: backward-field consistency is judged on the vector model (not penalized into InverseMismatch)");

			// Pair 2: steady continuation of the same biased vector stream. HistoryRates() fed Pair 1's vector rates into m_temporal,
			// so Pair 2's vector rates match the temporal prediction like-with-like (temporal > 0.95).
			PhotometricInput photo2;
			photo2.luma = R3Scenes::View8(lumB1, lumB2, lw, lh, s);
			PairInput in2 = f2.Input(kPairSeconds, 6);
			in2.precisionPx = precPx;
			in2.photometric = &photo2;
			const CameraMotion r2 = fitter.Fit(in2);
			Require(r2.valid && r2.reason == Reason::Ok && r2.confidence >= 0.5, Fmt("N1 grainy R3 pair 2", r2));
			Assert::IsTrue(r2.signals.temporal > 0.95,
				L"N1 HistoryRates(): consecutive R3-refined pair preserves like-with-like vector temporal consistency (> 0.95)");

			// Negative control for HistoryRates(): if m_temporal held the un-biased luma rate (0, 0) (pre-N1 bug) and then saw f2's
			// (+0.45, +0.45) vector rate, temporal consistency drops sharply (~0.59 vs > 0.95).
			{
				Field fZero(g1080, pic1080);
				fZero.FromModel(PanModel(trueTx, trueTy), true);
				fZero.AddNoise(0.03, 5199);
				Fitter fNoHist;
				PairInput inZero = fZero.Input(kPairSeconds, 5);
				inZero.precisionPx = precPx;
				(void)fNoHist.Fit(inZero);
				PairInput inJump = f2.Input(kPairSeconds, 6);
				inJump.precisionPx = precPx;
				const CameraMotion rJump = fNoHist.Fit(inJump);
				Assert::IsTrue(rJump.signals.temporal < 0.70 && r2.signals.temporal > rJump.signals.temporal + 0.25,
					L"HistoryRates() negative control: feeding refined (0,0) instead of vector rates degrades next-pair temporal signal");
			}

			// Post-cut seed path (GlobalModelFit.cpp:2737): HistoryRates(seed) must also feed vector rates across a seeded cut.
			PhotometricInput photoSeed, photoPost;
			photoSeed.luma = R3Scenes::View8(lumA1, lumB1, lw, lh, s);
			photoPost.luma = R3Scenes::View8(lumA1, lumB1, lw, lh, s);
			PairInput inNext = f1.Input(kPairSeconds, 8);
			inNext.precisionPx = precPx;
			inNext.photometric = &photoSeed;
			PairInput inCut = f1.Input(kPairSeconds, 7);
			inCut.precisionPx = precPx;
			inCut.cut = true;
			inCut.next = &inNext;
			const CameraMotion rCut = fitter.Fit(inCut);
			Require(rCut.valid && rCut.reason == Reason::PostCutSeeded && rCut.confidence >= 0.5, Fmt("N1 post-cut seed", rCut));

			PairInput inAfterCut = f2.Input(kPairSeconds, 8);
			inAfterCut.precisionPx = precPx;
			inAfterCut.photometric = &photoPost;
			const CameraMotion rAfterCut = fitter.Fit(inAfterCut);
			Require(rAfterCut.valid && rAfterCut.reason == Reason::Ok && rAfterCut.confidence >= 0.5, Fmt("N1 after seeded cut", rAfterCut));
			Assert::IsTrue(rAfterCut.signals.temporal > 0.95,
				L"N1 HistoryRates(seed): post-cut seed preserves vector temporal consistency on the following pair");

			// Fitter::Reset() clears m_haveConsistencyRates so the first pair after Reset() has neutral temporal == 0.5.
			fitter.Reset();
			PhotometricInput photoReset;
			photoReset.luma = R3Scenes::View8(lumA1, lumB1, lw, lh, s);
			PairInput inReset = f1.Input(kPairSeconds, 9);
			inReset.precisionPx = precPx;
			inReset.photometric = &photoReset;
			const CameraMotion rReset = fitter.Fit(inReset);
			Assert::AreEqual(0.5, rReset.signals.temporal, 0.0, L"Fitter::Reset clears consistency rate history to neutral 0.5");

			// Mandatory same-input negative controls: genuine structural photometric disagreement (mismatched warped images!)
			// on the exact same biased vector field f1 MUST be rejected by PhotometricVerdict and demoted to Ambiguous (< 0.5).
			{
				// (i) Discordant warped image shifted by (+1.85, +0.45) px (1.40 px away from vector fit > 3 * 0.22 = 0.66 px):
				const std::vector<uint8_t> lumDiscordant = R3Scenes::To8(
					R3Scenes::RenderD(lw, lh, s, std::vector<R3Scenes::Layer>(1, R3Scenes::Shifted(waves, 1.85, 0.45)), 1.0, -45.0, 104, 8.0));
				PhotometricInput photoBadWarp;
				photoBadWarp.luma = R3Scenes::View8(lumA1, lumDiscordant, lw, lh, s);
				Fitter fBadWarp;
				PairInput inBadWarp = f1.Input(kPairSeconds, 5);
				inBadWarp.precisionPx = precPx;
				inBadWarp.photometric = &photoBadWarp;
				const CameraMotion rBadWarp = fBadWarp.Fit(inBadWarp);
				Assert::IsTrue(photoBadWarp.outcome == PhotometricOutcome::FellBack,
					L"negative control (discordant warp): PhotometricVerdict refuses > 3-sigma warp as FellBack");
				Assert::IsTrue(photoBadWarp.result.status == RefineStatus::FellBackTooFar,
					L"negative control (discordant warp): status set to FellBackTooFar");
				Assert::IsTrue(rBadWarp.valid && rBadWarp.reason == Reason::Ambiguous && rBadWarp.confidence < 0.5,
					L"negative control (discordant warp): record demoted to Ambiguous with confidence < 0.5");
				Assert::IsTrue((rBadWarp.verdictFlags & kVerdictPhotometricDisagreement) != 0,
					L"negative control (discordant warp): kVerdictPhotometricDisagreement bit set");
			}
			{
				// (ii) Contrast-inverted / structurally mismatched warped image violating brightness constancy:
				std::vector<uint8_t> lumInverted(lumB1.size());
				for (size_t idx = 0; idx < lumB1.size(); ++idx)
					lumInverted[idx] = static_cast<uint8_t>(255u - lumB1[idx]);
				PhotometricInput photoInverted;
				photoInverted.luma = R3Scenes::View8(lumA1, lumInverted, lw, lh, s);
				Fitter fInverted;
				PairInput inInverted = f1.Input(kPairSeconds, 5);
				inInverted.precisionPx = precPx;
				inInverted.photometric = &photoInverted;
				const CameraMotion rInverted = fInverted.Fit(inInverted);
				Assert::IsTrue(photoInverted.outcome == PhotometricOutcome::FellBack,
					L"negative control (mismatched inverted image): R3 falls back");
				Assert::IsTrue(rInverted.valid && rInverted.reason == Reason::Ambiguous && rInverted.confidence < 0.5,
					L"negative control (mismatched inverted image): record demoted to Ambiguous with confidence < 0.5");
				Assert::IsTrue((rInverted.verdictFlags & kVerdictPhotometricDisagreement) != 0,
					L"negative control (mismatched inverted image): kVerdictPhotometricDisagreement bit set");
			}
		}

		TEST_METHOD(CamfixR5M1NoiseRelativeHuberKneeAcceptsGrainAndRejectsStructuralMismatch)
		{
			// 1. Verify exact contract derivation: kPhotometricKneeCostPerSigma2 == 0.5 * huberK^2.
			Assert::AreEqual(0.5 * RefineOptions().huberK * RefineOptions().huberK, kPhotometricKneeCostPerSigma2, 1e-15,
				L"kPhotometricKneeCostPerSigma2 must equal 0.5 * huberK^2");

			// 2. Direct PhotometricVerdict boundary invariants on FellBackNoImprovement (worsened == false, elevated active):
			const Params vecModel = PanModel(0.0, 0.0);
			{
				RefineResult grainyExact;
				grainyExact.status = RefineStatus::FellBackNoImprovement;
				grainyExact.model = vecModel;
				grainyExact.robustSigma = 6.0;    // knee cost = 0.9045125 * 36 = 32.56 codes^2
				grainyExact.residualBefore = 16.5;
				grainyExact.residualAfter = 16.5; // > 8.0 (legacy brightness floor), <= 32.56 (M1 Huber knee cost)
				bool disagreed = true;
				(void)PhotometricVerdict(vecModel, grainyExact, 0.25, &disagreed);
				Assert::IsFalse(disagreed, L"M1: noise-level grainy residual (<= knee * sigma^2) must be accepted");

				RefineResult structMismatch = grainyExact;
				structMismatch.robustSigma = 3.0; // knee cost = 0.9045125 * 9 = 8.14 codes^2 < 16.5
				bool structDisagreed = false;
				(void)PhotometricVerdict(vecModel, structMismatch, 0.25, &structDisagreed);
				Assert::IsTrue(structDisagreed, L"M1 negative control: residual above both 8.0 and knee * sigma^2 must be rejected");

				RefineResult worsenedGrain = grainyExact;
				worsenedGrain.residualBefore = 16.0;
				worsenedGrain.residualAfter = 16.5; // strictly worsened > kPhotometricQuantFloorCodes2 (1.125)
				bool worsenedDisagreed = false;
				(void)PhotometricVerdict(vecModel, worsenedGrain, 0.25, &worsenedDisagreed);
				Assert::IsTrue(worsenedDisagreed, L"worsened branch still rejects strictly worsening residuals regardless of sigma");
			}

			// 3. End-to-end Fitter::Fit test on real 1080p 8-bit luma planes (44,352 candidate gradient pixels < targetPixels = 50,000)
			// where symmetric paired tiles give zero Gauss-Newton gradient at the exact vector fit (FellBackNoImprovement with
			// residualAfter == residualBefore):
			//  * (A, B_grain): heavy film grain |r| in {5, 6} codes -> sigma = 7.413, cost = 10.68 > 8.0, <= 49.71 -> ACCEPTED (Ok).
			//  * (A, B_struct): same template A & same vector field, 55% clean (|r|=1) + 45% structural mismatch (|r|=32) ->
			//    sigma = 1.4826, cost = 20.74 > max(8.0, 1.99) -> REJECTED (Ambiguous + kVerdictPhotometricDisagreement).
			const int frameW = 1920, frameH = 1080;
			const double s = 2.0;
			const int lw = static_cast<int>(frameW / s), lh = static_cast<int>(frameH / s);
			GridSpec g1080;
			g1080.w = (frameW + 15) / 16;
			g1080.h = (frameH + 15) / 16;
			g1080.blockSize = 16.0;
			Field fStatic(g1080, R3Scenes::Pic(frameW, frameH));
			fStatic.FromModel(PanModel(0.0, 0.0), true);

			static const int kTx8[8] = { 0, 8, 16, 24, 24, 16, 8, 0 };
			static const int kTy8[8] = { 0, 8, 16, 24, 24, 16, 8, 0 };
			std::vector<uint8_t> planeA(static_cast<size_t>(lw) * lh, 96u);
			std::vector<uint8_t> planeGrain(static_cast<size_t>(lw) * lh, 96u);
			std::vector<uint8_t> planeStruct(static_cast<size_t>(lw) * lh, 96u);
			for (int q = 0; q < 14; ++q)
			{
				const int j0 = 150 + q * 12;
				for (int pair = 0; pair < 18; ++pair)
				{
					const int ampGrain = ((pair + q) % 5 < 3) ? 5 : 6;
					const int ampStruct = ((pair + q) % 20 < 11) ? 1 : 32;
					for (int side = 0; side < 2; ++side)
					{
						const int i0 = 200 + (pair * 2 + side) * 14;
						const int sgn = (side == 0) ? 1 : -1;
						for (int dj = 0; dj < 8; ++dj)
							for (int di = 0; di < 8; ++di)
							{
								const int v = 96 + kTx8[di] + kTy8[dj];
								const size_t idx = static_cast<size_t>(j0 + dj) * lw + static_cast<size_t>(i0 + di);
								planeA[idx] = static_cast<uint8_t>(v);
								planeGrain[idx] = static_cast<uint8_t>(v - sgn * ampGrain);
								planeStruct[idx] = static_cast<uint8_t>(v - sgn * ampStruct);
							}
					}
				}
			}

			PhotometricInput photoGrain;
			photoGrain.luma = R3Scenes::View8(planeA, planeGrain, lw, lh, s);
			Fitter fGrain;
			PairInput inGrain = fStatic.Input(kPairSeconds, 5);
			inGrain.photometric = &photoGrain;
			const CameraMotion rGrain = fGrain.Fit(inGrain);

			Assert::IsTrue(photoGrain.outcome == PhotometricOutcome::FellBack
				&& photoGrain.result.status == RefineStatus::FellBackNoImprovement,
				L"exact grainy vector fit hits FellBackNoImprovement");
			const double grainSigma2 = photoGrain.result.robustSigma * photoGrain.result.robustSigma;
			Assert::IsTrue(photoGrain.result.residualAfter > kPhotometricBrightnessFloorCodes2,
				L"grainy cost (~10.68) sits above legacy 8.0 brightness floor");
			Assert::IsTrue(photoGrain.result.residualAfter <= kPhotometricKneeCostPerSigma2 * grainSigma2,
				L"grainy cost (~10.68) sits below M1 Huber knee cost (~49.71)");
			Require(rGrain.valid && rGrain.reason == Reason::Ok && rGrain.confidence >= 0.5, Fmt("M1 grainy exact fit", rGrain));
			Assert::AreEqual<uint8_t>(0, static_cast<uint8_t>(rGrain.verdictFlags & kVerdictPhotometricDisagreement),
				L"M1: noise-level grainy FellBackNoImprovement must not demote an exact camera fit");

			PhotometricInput photoStruct;
			photoStruct.luma = R3Scenes::View8(planeA, planeStruct, lw, lh, s);
			Fitter fStruct;
			PairInput inStruct = fStatic.Input(kPairSeconds, 5);
			inStruct.photometric = &photoStruct;
			const CameraMotion rStruct = fStruct.Fit(inStruct);

			Assert::IsTrue(photoStruct.outcome == PhotometricOutcome::FellBack
				&& photoStruct.result.status == RefineStatus::FellBackNoImprovement,
				L"same-template structural mismatch hits FellBackNoImprovement");
			const double structSigma2 = photoStruct.result.robustSigma * photoStruct.result.robustSigma;
			Assert::IsTrue(photoStruct.result.residualAfter > kPhotometricBrightnessFloorCodes2
				&& photoStruct.result.residualAfter > kPhotometricKneeCostPerSigma2 * structSigma2,
				L"structural mismatch cost (~20.74) exceeds both 8.0 and Huber knee cost (~1.99)");
			Assert::IsTrue(rStruct.valid && rStruct.reason == Reason::Ambiguous && rStruct.confidence < 0.5,
				L"M1 negative control: structural mismatch on same template/vectors demotes to Ambiguous (< 0.5)");
			Assert::IsTrue((rStruct.verdictFlags & kVerdictPhotometricDisagreement) != 0,
				L"M1 negative control: kVerdictPhotometricDisagreement set on structural mismatch");
		}

		TEST_METHOD(CamfixR5OptionCSeparatedAndSimilarityTwoLayerResolution)
		{
			// (a) Cleanly separated 2.5 px two-layer (58/42) in both orientations (58% pan / 42% static and 58% static / 42% pan):
			for (int orient = 0; orient < 2; ++orient)
			{
				const Params largerTruth = (orient == 0) ? PanModel(2.5, 0.0) : PanModel(0.0, 0.0);
				const Params smallerTruth = (orient == 0) ? PanModel(0.0, 0.0) : PanModel(2.5, 0.0);
				Field f(Grid4K());
				f.FromModel(largerTruth);
				const int xSplit = static_cast<int>(0.58 * f.gridW);   // left 58% largerTruth, right 42% smallerTruth
				f.AddObject(xSplit, 0, f.gridW - xSplit, f.gridH, smallerTruth.h[2], smallerTruth.h[5]);
				f.AddNoise(0.03, 6100u + orient);

				// Same-input pre-Option-(c) negative control: the true round-3 baseline (layerChoiceBySize = false AND
				// exclusiveLayerSplit = false; with the round-4 split left on, its z >= layerSplitSigmas refit publishes the larger
				// separated layer by design, so "Ambiguous" was never the round-4 answer). The 42% second layer crushes
				// ambiguity to 0.0 (ratio = 42/58 = 0.724 > 0.5) and forces Reason::Ambiguous with confidence < 0.5.
				Config cfgOff;
				cfgOff.layerChoiceBySize = false;
				cfgOff.exclusiveLayerSplit = false;
				Fitter fOff(cfgOff);
				const CameraMotion rOff = fOff.Fit(f.Input(kPairSeconds, 5));
				// With Mechanism 1A (IsStepBendUpgrade + bestTransSeed), ChooseModel blocks the bent compromise and locks onto
				// the larger rigid layer even with Option (c) off, so exclusiveDominance sees the 42% rival (ratio 0.724 > 0.5)
				// and demotes to Reason::Ambiguous (confidence < 0.5) with no larger-layer flag and no objectLayer.
				const double offErrPx = ModelError(rOff, largerTruth, f.picture) * f.Diagonal();
				Require(!rOff.haveObjectLayer && (rOff.verdictFlags & kVerdictLargerLayer) == 0 &&
					rOff.reason == Reason::Ambiguous && rOff.confidence < 0.5,
					Fmt("58/42 off control", rOff) + " errPx=" + std::to_string(offErrPx));

				// Default Config (Option (c) ON): resolves larger coherent layer, recomputes ambA against any 3rd motion (none -> 1.0),
				// stamps kVerdictLargerLayer, and publishes the smaller 42% layer in objectLayer.
				Fitter fitter;
				const CameraMotion r = fitter.Fit(f.Input(kPairSeconds, 5));
				Require(r.valid && r.reason == Reason::Ok && r.confidence >= 0.5, Fmt("58/42 separated 2.5px", r));
				// Option (c) recomputes the ambiguity against third motions only: thirdAmb = 1 - clamp01((thirdSup / own) / 0.5), own =
				// the larger layer's samples (SplitAt: 28 of 48 columns x 27 = 756). The fixture has exactly two motions, so a single
				// third-motion sample would already cost 1 / (0.5 * own); the bound is "no third-motion support at all".
				const StripSplit split = SplitAt(Grid4K(), xSplit);
				const double oneThirdSample = 1.0 / (0.5 * split.Larger());
				Assert::IsTrue(r.signals.ambiguity > 1.0 - oneThirdSample,
					L"Option (c): ambiguity is recomputed against 3rd competitors and NOT crushed to 0 by the resolved 2nd layer");
				Assert::IsTrue((r.verdictFlags & kVerdictLargerLayer) != 0, L"Option (c): kVerdictLargerLayer flag set");
				Assert::AreEqual<uint8_t>(0, static_cast<uint8_t>(r.verdictFlags & kVerdictAnyDemotion),
					L"kVerdictLargerLayer is informative, never a demotion");
				const double camErrPx = ModelError(r, largerTruth, f.picture) * f.Diagonal();
				Assert::IsTrue(camErrPx < 0.10, L"Option (c): recovers larger rigid layer within < 0.1 px");
				Assert::IsTrue(r.haveObjectLayer, L"Option (c): smaller coherent layer published in objectLayer");
				const Params objP = MakeParams(r.objectLayer.type, r.objectLayer.h);
				const double objErrPx = MaxCornerDifference(objP, smallerTruth, f.picture) * f.Diagonal();
				Assert::IsTrue(objErrPx < 0.10, L"Option (c): objectLayer recovers smaller rigid layer within < 0.1 px");
				Assert::IsTrue(r.objectLayer.cx > 0.0 && r.objectLayer.blocks > 450u,
					L"Option (c): objectLayer centroid and sample support match the right-42% strip");
			}

			// (b) Zooming/rotating 2D Similarity two-layer (58/42) in BOTH directions:
			//  * Direction 1: 58% zooming+rotating Similarity camera + 42% static Translation foreground
			//    (catches pre-fix `ty = xP.type == Translation` crippling the 58% Similarity layer to 2 DOF during the 3-pass split!).
			{
				const Params simCam = SimilarityModel(1.004, 0.0025, 8.0, -4.0);
				const Params staticFg = PanModel(0.0, 0.0);
				Field f(Grid4K());
				f.FromModel(simCam);
				const int wFg = static_cast<int>(0.42 * f.gridW);   // left 42% static, right 58% zooming+rotating Similarity
				f.AddObject(0, 0, wFg, f.gridH, 0.0, 0.0);
				f.AddNoise(0.02, 6201);

				Fitter fitter;
				const CameraMotion r = fitter.Fit(f.Input(kPairSeconds, 5));
				Require(r.valid && r.reason == Reason::Ok && r.confidence >= 0.5, Fmt("58% Similarity camera / 42% static fg", r));
				Assert::IsTrue(r.signals.ambiguity > 0.99, L"58/42 Similarity camera: ambiguity not crushed to 0");
				Assert::IsTrue((r.verdictFlags & kVerdictLargerLayer) != 0, L"58/42 Similarity camera: kVerdictLargerLayer set");
				Assert::IsTrue(r.params.type == ModelType::Similarity, L"58/42 Similarity camera keeps 4-DOF Similarity model");
				const double camErrPx = ModelError(r, simCam, f.picture) * f.Diagonal();
				Assert::IsTrue(camErrPx < 0.10, L"58/42 Similarity camera recovered within < 0.1 px at all 4 corners");
				Assert::IsTrue(r.haveObjectLayer, L"58/42 Similarity camera publishes 42% static foreground as objectLayer");
				const Params objP = MakeParams(r.objectLayer.type, r.objectLayer.h);
				const double objErrPx = MaxCornerDifference(objP, staticFg, f.picture) * f.Diagonal();
				Assert::IsTrue(objErrPx < 0.10, L"42% static objectLayer recovered within < 0.1 px");
				Assert::IsTrue(r.objectLayer.cx < 0.0, L"42% static objectLayer centroid lies in the left half");
			}

			//  * Direction 2: 58% panning Translation camera + 42% zooming+rotating Similarity object
			//    (catches `haveBest` inclusion in `exclusive()` + 4-DOF `FitWeighted(splitTy, sb)` on the object layer!).
			{
				const Params panCam = PanModel(-5.0, 2.0);
				const Params simObj = SimilarityModel(1.004, -0.0025, 8.0, -4.0);
				Field f(Grid4K());
				f.FromModel(panCam);
				const int xObj = static_cast<int>(0.58 * f.gridW);   // left 58% panCam, right 42% zooming+rotating simObj
				for (int y = 0; y < f.gridH; ++y)
					for (int x = xObj; x < f.gridW; ++x)
					{
						double cx = 0.0, cy = 0.0, dx = 0.0, dy = 0.0;
						f.Centre(x, y, &cx, &cy);
						Displacement(simObj, cx, cy, &dx, &dy);
						f.fx[f.Index(x, y)] = static_cast<float>(dx);
						f.fy[f.Index(x, y)] = static_cast<float>(dy);
					}
				f.AddNoise(0.02, 6202);

				Fitter fitter;
				const CameraMotion r = fitter.Fit(f.Input(kPairSeconds, 5));
				Require(r.valid && r.reason == Reason::Ok && r.confidence >= 0.5, Fmt("58% pan camera / 42% Similarity object", r));
				Assert::IsTrue(r.signals.ambiguity > 0.99, L"58/42 Similarity object: ambiguity not crushed to 0");
				Assert::IsTrue((r.verdictFlags & kVerdictLargerLayer) != 0, L"58/42 Similarity object: kVerdictLargerLayer set");
				const double camErrPx = ModelError(r, panCam, f.picture) * f.Diagonal();
				Assert::IsTrue(camErrPx < 0.10, L"58% pan camera recovered within < 0.1 px");
				Assert::IsTrue(r.haveObjectLayer && r.objectLayer.type == ModelType::Similarity,
					L"42% zooming/rotating objectLayer fitted as 4-DOF Similarity");
				const Params objP = MakeParams(r.objectLayer.type, r.objectLayer.h);
				const double objErrPx = MaxCornerDifference(objP, simObj, f.picture) * f.Diagonal();
				Assert::IsTrue(objErrPx < 0.10, L"42% zooming/rotating Similarity objectLayer recovered within < 0.1 px");
			}
		}

		TEST_METHOD(CamfixR5OptionCTriangleInequalityStepBendSplitsBentCompromise)
		{
			// Band-sharing bent compromise (55/45 beside 1.5 px pan): inside ChooseModel's 3*band (2.25 px) support radius,
			// an Affine/Homography linear ramp bridges both layers with mean departure (13/48)*H in (0.5*band, 1.0*band) on
			// the 55% side (defeating `dep > band`, caught cleanly by the triangle-inequality `stepBend` check!).
			const Params pans[2] = { PanModel(1.5, 1.5), PanModel(1.8, 0.0) };
			for (int pIdx = 0; pIdx < 2; ++pIdx)
			{
				const Params panLayer = pans[pIdx];
				for (int staticLarger = 0; staticLarger < 2; ++staticLarger)
				{
					const Params largerTruth = (staticLarger != 0) ? PanModel(0.0, 0.0) : panLayer;
					const Params smallerTruth = (staticLarger != 0) ? panLayer : PanModel(0.0, 0.0);
					Field f(Grid4K());
					f.FromModel(smallerTruth);
					const int wLarger = static_cast<int>(0.55 * f.gridW);   // right 55% largerTruth, left 45% smallerTruth
					f.AddObject(f.gridW - wLarger, 0, wLarger, f.gridH, largerTruth.h[2], largerTruth.h[5]);
					f.AddNoise(0.02, 6300u + static_cast<uint64_t>(pIdx * 2 + staticLarger));

					// Same-input unprotected negative control (unconstrained Affine over all blocks, simulating pre-M1 3*band pooling):
					// proves the 55/45 field genuinely admits a bent Affine ramp whose centre blends > 0.45 px toward smallerTruth.
					std::vector<Sample> pooledSamples;
					pooledSamples.reserve(static_cast<size_t>(f.gridW) * static_cast<size_t>(f.gridH));
					for (int by = 0; by < f.gridH; ++by)
						for (int bx = 0; bx < f.gridW; ++bx)
						{
							const size_t idx = static_cast<size_t>(by) * static_cast<size_t>(f.gridW) + static_cast<size_t>(bx);
							double sx = 0.0, sy = 0.0;
							BlockCentre(bx, by, f.blockSize, f.picture, &sx, &sy);
							pooledSamples.push_back({ sx, sy, static_cast<double>(f.fx[idx]), static_cast<double>(f.fy[idx]), 1.0 });
						}
					Params affineBent;
					Assert::IsTrue(FitWeighted(ModelType::Affine, pooledSamples.data(), static_cast<int>(pooledSamples.size()),
						0.5 * f.Diagonal(), affineBent), L"same-input negative control: unconstrained Affine fit succeeds");
					const double bentCentreShiftFromLarger =
						std::hypot(affineBent.h[2] - largerTruth.h[2], affineBent.h[5] - largerTruth.h[5]);
					Assert::IsTrue(bentCentreShiftFromLarger > 0.45,
						L"same-input negative control: unconstrained Affine compromise centre blends > 0.45 px away from the larger layer");

					// Under M1+M2's in-band ChooseModel + step-bend guard, even with exclusiveLayerSplit=false & layerChoiceBySize=false,
					// Fitter never adopts a bent Affine/Homography compromise (stays <= Similarity; abstains or recovers unbent largerTruth).
					Config cfgUnsplit;
					cfgUnsplit.exclusiveLayerSplit = false;
					cfgUnsplit.layerChoiceBySize = false;
					Fitter fUnsplit(cfgUnsplit);
					const CameraMotion rUnsplit = fUnsplit.Fit(f.Input(1.0 / 30, 5));
					Assert::IsTrue(static_cast<int>(rUnsplit.params.type) <= static_cast<int>(ModelType::Similarity),
						L"M1+M2 in-band ChooseModel prevents bent Affine/Homography compromise even when exclusiveLayerSplit=false");
					const bool unsplitUnbentOrAbstained = !ReasonUsable(rUnsplit.reason) ||
						(ModelError(rUnsplit, largerTruth, f.picture) * f.Diagonal() < 0.08);
					Assert::IsTrue(unsplitUnbentOrAbstained,
						L"M1+M2 unsplit path either abstains cleanly or recovers unbent larger layer (< 0.08 px)");

					// Default Config (Round-5 stepBend + Option (c)): catches the bent compromise and splits with ZERO blend.
					Fitter fitter;
					const CameraMotion r = fitter.Fit(f.Input(1.0 / 30, 5));
					Require(r.valid && r.reason == Reason::Ok && r.confidence >= 0.5, Fmt("55/45 stepBend split", r));
					Assert::IsTrue((r.verdictFlags & kVerdictLargerLayer) != 0,
						L"55/45 stepBend split must set kVerdictLargerLayer");
					Assert::IsTrue(static_cast<int>(r.params.type) <= static_cast<int>(ModelType::Similarity),
						L"55/45 stepBend split publishes an unbent rigid camera layer");
					const double camErrPx = ModelError(r, largerTruth, f.picture) * f.Diagonal();
					Assert::IsTrue(camErrPx < 0.08,
						L"55/45 stepBend split recovers exact larger layer within < 0.08 px (zero compromise blend)");
					Assert::IsTrue(r.haveObjectLayer, L"55/45 stepBend split publishes smaller 45% layer as objectLayer");
					const Params objP = MakeParams(r.objectLayer.type, r.objectLayer.h);
					const double objErrPx = MaxCornerDifference(objP, smallerTruth, f.picture) * f.Diagonal();
					Assert::IsTrue(objErrPx < 0.08, L"55/45 stepBend objectLayer recovers exact smaller layer within < 0.08 px");
				}
			}
		}

		// P-MOTION SPLIT (2026-12-05, H1 discriminator). CamfixR5OptionCTriangleInequalityStepBendSplitsBentCompromise fits through
		// Field::Input, which leaves PairInput::quantumPx = 0: the Camfix-R2 robust-scale raise (Fitter::Run, GlobalModelFit.cpp:1512,
		// only when quantumPx > 0) never runs on it. Here the same 55/45 step-bend fields (same pans, orientations, noise and seeds)
		// are fitted twice: as given (quantumPx = 0, no raise: the control leg, the existing test's exact input) and with a declared
		// NVOF quantum of 0.25 px (a quarter pel at 1:1). That quantum's rounding sigma 0.25 / sqrt(12) = 0.072 px is below the
		// 16-px-block floor precision 0.25 px (PairPrecision), so both legs start from the same floor threshold; the quantum opens only
		// the robust raise and the competitor separation max(3 sigma, 2 quanta) = 0.75 px, below the layers' 1.8 / 2.12 px. H1 (the
		// split gates measure their band at the raised threshold) predicts: the no-raise leg splits on c9a7edae8 and the quantum leg
		// does not. The fix must split both, to the existing test's bars (rigid camera within 0.08 px of the larger layer, objectLayer
		// within 0.08 px of the smaller). Every leg is fitted and reported before the test fails. TEMPORARY: VP_PMOTION_DIAG=1 also
		// fits the unsplit bent record (exclusiveLayerSplit = false, layerChoiceBySize = false) and prints the step-bend gate terms.
		TEST_METHOD(PmotionSplitStepBendSplitsWithAndWithoutTheRobustRaise)
		{
			const Params pans[2] = { PanModel(1.5, 1.5), PanModel(1.8, 0.0) };
			const double quanta[2] = { 0.0, 0.25 };
			const bool diag = PmotionDiagOn();   // TEMPORARY diagnostic switch
			std::string failures;
			for (int pIdx = 0; pIdx < 2; ++pIdx)
			{
				for (int staticLarger = 0; staticLarger < 2; ++staticLarger)
				{
					const Params largerTruth = (staticLarger != 0) ? PanModel(0.0, 0.0) : pans[pIdx];
					const Params smallerTruth = (staticLarger != 0) ? pans[pIdx] : PanModel(0.0, 0.0);
					Field f(Grid4K());
					f.FromModel(smallerTruth);
					const int wLarger = static_cast<int>(0.55 * f.gridW);   // right 55% largerTruth, left 45% smallerTruth
					const int x0 = f.gridW - wLarger;
					f.AddObject(x0, 0, wLarger, f.gridH, largerTruth.h[2], largerTruth.h[5]);
					f.AddNoise(0.02, 6300u + static_cast<uint64_t>(pIdx * 2 + staticLarger));
					for (const double q : quanta)
					{
						PairInput in = f.Input(1.0 / 30, 5);
						in.quantumPx = q;
						const std::string tag = "55/45 step bend pan=(" + std::to_string(pans[pIdx].h[2]) + ", "
							+ std::to_string(pans[pIdx].h[5]) + ") staticLarger=" + std::to_string(staticLarger) + " quantumPx=" + std::to_string(q);
						if (diag)
						{
							Config cfgUnsplit;
							cfgUnsplit.exclusiveLayerSplit = false;
							cfgUnsplit.layerChoiceBySize = false;
							Fitter fUnsplit(cfgUnsplit);
							const CameraMotion bent = fUnsplit.Fit(in);
							DiagStepBend(tag, f, in, x0, largerTruth, smallerTruth, bent);
						}
						Fitter fitter;
						const CameraMotion r = fitter.Fit(in);
						const double camErrPx = ModelError(r, largerTruth, f.picture) * f.Diagonal();
						double objErrPx = -1.0;
						if (r.haveObjectLayer)
							objErrPx = MaxCornerDifference(MakeParams(r.objectLayer.type, r.objectLayer.h), smallerTruth, f.picture) * f.Diagonal();
						const std::string line = Fmt(tag.c_str(), r) + " camErrPx=" + std::to_string(camErrPx) + " objErrPx="
							+ std::to_string(objErrPx) + " absThresholdPx=" + std::to_string(r.absThresholdPx);
						Logger::WriteMessage((line + "\n").c_str());
						const bool split = r.valid && r.reason == Reason::Ok && r.confidence >= 0.5
							&& (r.verdictFlags & kVerdictLargerLayer) != 0
							&& static_cast<int>(r.params.type) <= static_cast<int>(ModelType::Similarity)
							&& camErrPx < 0.08 && r.haveObjectLayer && objErrPx >= 0.0 && objErrPx < 0.08;
						if (!split)
							failures += "NOT SPLIT: " + line + "\n";
					}
				}
			}
			Require(failures.empty(), failures);
		}

		TEST_METHOD(CamfixR5OptionCMandatoryNegativeControls)
		{
			// (a) 50/50 exact tie (z == 0) AND borderline 52/48 split (25 vs 23 sample columns -> |z| = 1.50 < layerSplitSigmas = 2.0):
			// MUST stay Reason::Ambiguous with !(verdictFlags & kVerdictLargerLayer), !haveObjectLayer, and confidence < 0.5.
			for (const int leftBlocks : { 120, 125 })   // 120/240 = exact 50/50 (z = 0.0); 125/240 = 25/23 sample cols (|z| = 1.50 < 2.0)
			{
				for (int bandCase = 0; bandCase < 2; ++bandCase)
				{
					const Params pLeft = (bandCase == 0) ? PanModel(2.5, 0.0) : PanModel(1.5, 1.5);
					Field f(Grid4K());
					f.FromModel(pLeft);
					f.AddObject(leftBlocks, 0, f.gridW - leftBlocks, f.gridH, 0.0, 0.0);
					f.AddNoise(0.03, 6400u + static_cast<uint64_t>(leftBlocks + bandCase));
					Fitter fitter;
					const CameraMotion r = fitter.Fit(f.Input(kPairSeconds, 5));
					Require(r.valid && r.reason == Reason::Ambiguous && r.confidence < 0.5,
						Fmt("negative control (a): |z| < layerSplitSigmas must stay Ambiguous", r));
					Assert::AreEqual<uint8_t>(0, static_cast<uint8_t>(r.verdictFlags & kVerdictLargerLayer),
						L"negative control (a): |z| < layerSplitSigmas must NOT set kVerdictLargerLayer");
					Assert::IsFalse(r.haveObjectLayer,
						L"negative control (a): |z| < layerSplitSigmas must NOT publish objectLayer");
				}
			}

			// (b) 3-way motion split (40 / 30 / 30): even though 40% vs 30% has z > 2.0 and both are spatially coherent,
			// the resolvable 3rd 30% competitor keeps thirdAmb < 0.35, so the record MUST stay Ambiguous with haveObjectLayer == false.
			{
				Field f3Way(Grid4K());
				f3Way.FromModel(PanModel(0.0, 0.0));   // left 40% (0..95)
				const int x1 = static_cast<int>(0.40 * f3Way.gridW);   // 96
				const int x2 = static_cast<int>(0.70 * f3Way.gridW);   // 168
				f3Way.AddObject(x1, 0, x2 - x1, f3Way.gridH, 8.0, 0.0);          // middle 30%
				f3Way.AddObject(x2, 0, f3Way.gridW - x2, f3Way.gridH, -8.0, 5.0);// right 30%
				f3Way.AddNoise(0.03, 6410);

				Fitter f3;
				const CameraMotion r3 = f3.Fit(f3Way.Input(kPairSeconds, 5));
				Require(r3.valid && r3.reason == Reason::Ambiguous && r3.confidence < 0.5,
					Fmt("negative control (b): 40/30/30 3-way split must stay Ambiguous", r3));
				Assert::AreEqual<uint8_t>(0, static_cast<uint8_t>(r3.verdictFlags & kVerdictLargerLayer),
					L"negative control (b): 3-way split must NOT set kVerdictLargerLayer");
				Assert::IsFalse(r3.haveObjectLayer,
					L"negative control (b): 3-way split must keep haveObjectLayer == false");

				// Same-grid 2-way positive control (merging right 30% into left 40% -> 70/30): proves the 3rd layer caused the veto.
				Field f2Way = f3Way;
				f2Way.AddObject(x2, 0, f2Way.gridW - x2, f2Way.gridH, 0.0, 0.0);
				f2Way.AddNoise(0.01, 6411);
				Fitter f2;
				const CameraMotion r2 = f2.Fit(f2Way.Input(kPairSeconds, 5));
				Require(r2.valid && r2.reason == Reason::Ok && r2.confidence >= 0.5
					&& (r2.verdictFlags & kVerdictLargerLayer) != 0 && r2.haveObjectLayer,
					Fmt("positive control for (b): 70/30 without 3rd competitor resolves cleanly", r2));
			}

			// (c) Scattered non-coherent 55/45 (on cleanly separated 2.5 px pan AND 1.5+1.5 px pan):
			// Build a deterministic 5x5-block sample-cell checkerboard (with 5% extra cells set to layer 0 for exact 55/45)
			// so LayerCoherenceZFromGrid < 0 << layerSplitSigmas (2.0), plus a coherent 55/45 positive control on the same motions.
			{
				const int cxN = 48, cyN = 27;
				std::vector<int8_t> cellGrid(static_cast<size_t>(cxN) * cyN, 0);
				int ones = 0;
				const int targetOnes = static_cast<int>(std::lround(0.45 * cxN * cyN));   // 583 (exact 45%)
				for (int cy = 0; cy < cyN; ++cy)
					for (int cx = 0; cx < cxN; ++cx)
						if (((cx + cy) & 1) != 0 && ones < targetOnes)
						{
							cellGrid[static_cast<size_t>(cy) * cxN + cx] = 1;
							++ones;
						}
				Assert::IsTrue(LayerCoherenceZFromGrid(cellGrid.data(), cxN, cyN, 0) < Config().layerSplitSigmas
					&& LayerCoherenceZFromGrid(cellGrid.data(), cxN, cyN, 1) < Config().layerSplitSigmas,
					L"premise (c): scattered 55/45 cell grid has LayerCoherenceZ < layerSplitSigmas on both layers");

				Field fScat(Grid4K());
				fScat.FromModel(PanModel(0.0, 0.0));
				for (int cy = 0; cy < cyN; ++cy)
					for (int cx = 0; cx < cxN; ++cx)
						if (cellGrid[static_cast<size_t>(cy) * cxN + cx] == 1)
							fScat.AddObject(cx * 5, cy * 5, 5, 5, 2.5, 0.0);
				fScat.AddNoise(0.03, 6420);
				Fitter fitterScat;
				const CameraMotion rScat = fitterScat.Fit(fScat.Input(kPairSeconds, 5));
				Require(rScat.valid && rScat.reason == Reason::Ambiguous && rScat.confidence < 0.5,
					Fmt("negative control (c): scattered non-coherent 55/45 must stay Ambiguous", rScat));
				Assert::AreEqual<uint8_t>(0, static_cast<uint8_t>(rScat.verdictFlags & kVerdictLargerLayer),
					L"negative control (c): scattered 55/45 must NOT set kVerdictLargerLayer");
				Assert::IsFalse(rScat.haveObjectLayer,
					L"negative control (c): scattered 55/45 must NOT publish objectLayer");

				Field fCoh(Grid4K());
				fCoh.FromModel(PanModel(0.0, 0.0));
				const int xObj = static_cast<int>(0.55 * fCoh.gridW);
				fCoh.AddObject(xObj, 0, fCoh.gridW - xObj, fCoh.gridH, 2.5, 0.0);
				fCoh.AddNoise(0.03, 6420);
				Fitter fitterCoh;
				const CameraMotion rCoh = fitterCoh.Fit(fCoh.Input(kPairSeconds, 5));
				Require(rCoh.valid && rCoh.reason == Reason::Ok && rCoh.confidence >= 0.5
					&& (rCoh.verdictFlags & kVerdictLargerLayer) != 0 && rCoh.haveObjectLayer,
					Fmt("positive control for (c): coherent 55/45 on same 2.5 px motions resolves cleanly", rCoh));
			}

			// (d) One-motion parallax (+0.45 / -0.45, 55/45) & noisy true planar Homography (with outer-band residuals >= 2
			// so bandCands + bendOnly actively runs!): BOTH must stay Reason::Ok with !(verdictFlags & kVerdictLargerLayer) and untouched!
			{
				Field fPar(Grid4K());
				const int splitX = static_cast<int>(0.55 * fPar.gridW);
				for (int y = 0; y < fPar.gridH; ++y)
					for (int x = 0; x < fPar.gridW; ++x)
					{
						const size_t idx = static_cast<size_t>(y) * fPar.gridW + x;
						fPar.fx[idx] = (x < splitX) ? 0.45f : -0.45f;
						fPar.fy[idx] = 0.0f;
					}
				Config cfgBase;
				cfgBase.layerChoiceBySize = false;
				cfgBase.exclusiveLayerSplit = false;
				Fitter fR5, fBase(cfgBase);
				const CameraMotion rPar = fR5.Fit(fPar.Input(kPairSeconds, 5));
				const CameraMotion rParBase = fBase.Fit(fPar.Input(kPairSeconds, 5));
				Require(rPar.valid && rPar.reason == Reason::Ok && rPar.confidence >= 0.5,
					Fmt("negative control (d1): +0.45/-0.45 55/45 parallax stays Ok", rPar));
				Assert::AreEqual<uint8_t>(0, static_cast<uint8_t>(rPar.verdictFlags & kVerdictLargerLayer),
					L"negative control (d1): one-motion parallax must NOT set kVerdictLargerLayer");
				Assert::IsFalse(rPar.haveObjectLayer, L"negative control (d1): one-motion parallax must NOT emit objectLayer");
				Assert::IsTrue(SameParams(rPar.params, rParBase.params) && SameSignals(rPar.signals, rParBase.signals),
					L"negative control (d1): one-motion parallax record is bit-identical (untouched)");

				const Params homTruth = PerspectiveModel(3840.0, 3.0, -2.0);
				Field fHom(Grid4K());
				fHom.FromModel(homTruth);
				fHom.AddNoise(0.18, 6430);   // puts ~10% of inliers into the outer half-band (r > 0.375 px) so bandCands runs!
				Fitter fHomR5, fHomBase(cfgBase);
				const CameraMotion rHom = fHomR5.Fit(fHom.Input(kPairSeconds, 5));
				const CameraMotion rHomBase = fHomBase.Fit(fHom.Input(kPairSeconds, 5));
				Require(rHom.valid && rHom.reason == Reason::Ok && rHom.confidence >= 0.5
					&& rHom.params.type == ModelType::Homography,
					Fmt("negative control (d2): true planar Homography stays Ok Homography", rHom));
				Assert::AreEqual<uint8_t>(0, static_cast<uint8_t>(rHom.verdictFlags & kVerdictLargerLayer),
					L"negative control (d2): true planar Homography must NOT set kVerdictLargerLayer");
				Assert::IsFalse(rHom.haveObjectLayer, L"negative control (d2): true planar Homography must NOT emit objectLayer");
				Assert::IsTrue(ModelError(rHom, homTruth, fHom.picture) * fHom.Diagonal() < 0.15,
					L"negative control (d2): true planar Homography recovered within < 0.15 px");
				Assert::IsTrue(SameParams(rHom.params, rHomBase.params) && SameSignals(rHom.signals, rHomBase.signals),
					L"negative control (d2): true planar Homography record is bit-identical (untouched)");
			}

			// (e) Config::twoLayer = true MUST NOT trigger sizeChoice (!(verdictFlags & kVerdictLargerLayer)) on either
			// cleanly separated 58/42 or band-sharing 55/45 scenes where default twoLayer = false sets kVerdictLargerLayer.
			for (int mode = 0; mode < 2; ++mode)
			{
				Field f(Grid4K());
				if (mode == 0)
				{
					f.FromModel(PanModel(2.5, 0.0));
					const int xObj = static_cast<int>(0.58 * f.gridW);
					f.AddObject(xObj, 0, f.gridW - xObj, f.gridH, 0.0, 0.0);
				}
				else
				{
					f.FromModel(PanModel(1.5, 1.5));
					const int wStatic = static_cast<int>(0.55 * f.gridW);
					f.AddObject(f.gridW - wStatic, 0, wStatic, f.gridH, 0.0, 0.0);
				}
				f.AddNoise(0.03, 6440u + static_cast<uint64_t>(mode));

				Fitter fSingle;
				const CameraMotion rSingle = fSingle.Fit(f.Input(kPairSeconds, 5));
				Assert::IsTrue((rSingle.verdictFlags & kVerdictLargerLayer) != 0,
					L"premise (e): twoLayer == false sets kVerdictLargerLayer on the same input");

				Config cfgTl;
				cfgTl.twoLayer = true;
				Fitter fTl(cfgTl);
				const CameraMotion rTl = fTl.Fit(f.Input(kPairSeconds, 5));
				Assert::AreEqual<uint8_t>(0, static_cast<uint8_t>(rTl.verdictFlags & kVerdictLargerLayer),
					L"negative control (e): twoLayer == true must NEVER set kVerdictLargerLayer");
				Assert::IsTrue((rTl.layerFlags & 1u) != 0,
					L"negative control (e): twoLayer == true runs K10a TwoLayer path instead of sizeChoice");
			}
		}
	};

	// Static-camera hypothesis (R1-STATIC, Config::staticCamera). Every test states its Config explicitly.
	TEST_CLASS(CameraStaticHypothesisTests)
	{
	public:
		// The shipped thresholds (StaticCameraConfig defaults) are tuned on the real clips (README, tuning table). The synthetic fields
		// below make the fitter confident only when the water is strong enough that static explains about a third of the ring, so the
		// end-to-end tests lower minStaticShare to 0.3 (margin as shipped). The evaluator test uses the shipped defaults.
		static Config SC() { Config c; c.staticCamera = true; c.staticCfg.minStaticShare = 0.3; return c; }

		static bool Usable(const CameraMotion& r) { return r.valid && r.confidence >= 0.5 && ReasonUsable(r.reason); }

		// A near-static camera over water (random vectors of +-1.15 px in every block, so the identity model explains about a third of any
		// block set) with a coherent foreground object that does not touch the border: 168 x 95 of 240 x 135 blocks = 49 %, 36 blocks
		// from the side edges, 20 from top and bottom, moving (1.2, -0.36) px. Without the hypothesis the object is fitted as the camera.
		static Field BoatLike(uint64_t seed)
		{
			Field f(Grid4K());
			SplitMix64 rng(seed);
			for (size_t i = 0; i < f.Count(); ++i)
			{
				f.fx[i] = static_cast<float>((rng.Unit() - 0.5) * 2.3);
				f.fy[i] = static_cast<float>((rng.Unit() - 0.5) * 2.3);
			}
			f.AddObject(36, 20, 168, 95, 1.2, -0.36);
			f.AddNoise(0.05, seed + 1000);
			return f;
		}

		static std::string Flags(const CameraMotion& r)
		{
			return Describe(r) + " verdictFlags=" + std::to_string(static_cast<int>(r.verdictFlags)) + " staticRing=" + std::to_string(r.signals.staticRing)
				+ " staticFit=" + std::to_string(r.signals.staticFit);
		}

		TEST_METHOD(BoatLikeForegroundOverWater)
		{
			int staticDemoted = 0;
			for (uint64_t seed = 0; seed < 4; ++seed)
			{
				Field f = BoatLike(40 + seed);
				Fitter off;
				const CameraMotion a = off.Fit(f.Input(kPairSeconds, 5 + seed));
				Fitter on(SC());
				const CameraMotion r = on.Fit(f.Input(kPairSeconds, 5 + seed));
				Require(!Usable(r) && r.valid && r.reason == Reason::Ambiguous && r.confidence < 0.5, "never usable: " + Flags(r));
				Require(r.signals.staticRing >= 0.3 && r.signals.staticRing >= r.signals.staticFit - 0.2, "static explains the ring: " + Flags(r));
				if (Usable(a))
				{
					// Off-baseline took the coherent boat as camera: static-camera hypothesis must demote it with kVerdictStaticCamera.
					Require(std::fabs(a.params.h[2] - 1.2) < 0.3 && std::fabs(a.params.h[5] + 0.36) < 0.3, "premise (off): " + Flags(a));
					Require((r.verdictFlags & kVerdictStaticCamera) != 0, "demoted by static-camera: " + Flags(r));
					Require(std::string(ReasonTextOf(r.reason, r.verdictFlags)).find("static background") != std::string::npos, "status text names the cause");
					++staticDemoted;
				}
				else
				{
					// With in-band refinement (RefineInBand), off-baseline may already reject the boat over water via exclusiveDominance;
					// an already-Ambiguous record is left unjudged (verdictFlags == 0) while still recording staticRing.
					Require(a.valid && a.reason == Reason::Ambiguous && a.confidence < 0.5, "off already ambiguous: " + Flags(a));
					Require(r.verdictFlags == 0, "already-ambiguous off record is not re-demoted: " + Flags(r));
				}
			}
			Require(staticDemoted >= 1, "at least one boat-like seed must be usable off and demoted by kVerdictStaticCamera");
		}

		TEST_METHOD(AlreadyAmbiguousRecordsAreNotJudged)
		{
			// Exact 50/50 tie control (36x18 = 648 object samples vs 648 static ring samples, z = 0 < layerSplitSigmas):
			// Option (c) stays Ambiguous, so the static-camera hypothesis does not judge it and leaves the record unchanged.
			{
				Field fTie(Grid4K());
				fTie.AddObject(30, 25, 180, 90, 5, 2);
				fTie.AddNoise(0.05, 7);
				Fitter off, on(SC());
				const CameraMotion a = off.Fit(fTie.Input(kPairSeconds, 5)), r = on.Fit(fTie.Input(kPairSeconds, 5));
				ExpectUnresolvedAmbiguous("50/50 static ring off", a);
				Require(r.reason == a.reason && SameBits(r.confidence, a.confidence) && SameParams(r.params, a.params) && r.verdictFlags == 0 && r.signals.staticRing > 0.9,
					"unchanged, statistics recorded: " + Flags(r));
			}
			// Original 56/44 centred object over static ring: under Option (c) (layerChoiceBySize=true), off resolves the
			// dominant 56% layer (kVerdictLargerLayer + haveObjectLayer), and SC() then demotes that usable fit via staticRing.
			{
				Field f56(Grid4K());
				f56.AddObject(30, 17, 180, 101, 5, 2);
				f56.AddNoise(0.05, 7);
				Fitter off, on(SC());
				const CameraMotion a = off.Fit(f56.Input(kPairSeconds, 5)), r = on.Fit(f56.Input(kPairSeconds, 5));
				Require(Usable(a) && (a.verdictFlags & kVerdictLargerLayer) != 0 && a.haveObjectLayer,
					"Option (c) resolves 56/44 dominant layer off: " + Flags(a));
				Require(!Usable(r) && r.reason == Reason::Ambiguous && r.confidence < 0.5 &&
					(r.verdictFlags & kVerdictStaticCamera) != 0 && r.signals.staticRing > 0.9,
					"SC() demotes Option-(c)-resolved 56/44 object over static ring: " + Flags(r));
			}
		}

		TEST_METHOD(RealPanStillFitted)
		{
			// A global pan, a pan with a crowd (40 % random blocks), a pan with a centred mover and a zoom: the ring follows the camera, static never wins.
			std::vector<std::string> names;
			std::vector<Field> fields;
			{ Field f(Grid4K()); f.FromModel(Pan4K()); f.AddNoise(0.05, 1); names.push_back("pan"); fields.push_back(f); }
			{
				Field f(Grid4K()); f.FromModel(Pan4K());
				SplitMix64 rng(2);
				for (size_t i = 0; i < f.Count(); ++i)
					if (rng.Unit() < 0.4) { f.fx[i] = static_cast<float>((rng.Unit() - 0.5) * 30); f.fy[i] = static_cast<float>((rng.Unit() - 0.5) * 30); }
				f.AddNoise(0.05, 3); names.push_back("crowd pan"); fields.push_back(f);
			}
			{ Field f(Grid4K()); f.FromModel(Pan4K()); f.AddObject(80, 40, 80, 50, -9, 6); f.AddNoise(0.05, 4); names.push_back("pan + centred mover"); fields.push_back(f); }
			{ Field f(Grid4K()); f.FromModel(ZoomModel(1.02)); f.AddNoise(0.05, 5); names.push_back("zoom"); fields.push_back(f); }
			for (size_t i = 0; i < fields.size(); ++i)
			{
				Fitter off, on(SC());
				const CameraMotion a = off.Fit(fields[i].Input(kPairSeconds, 5)), r = on.Fit(fields[i].Input(kPairSeconds, 5));
				Require(Usable(a), names[i] + " premise: " + Flags(a));
				Require(Usable(r) && r.verdictFlags == 0 && r.reason == a.reason && SameBits(r.confidence, a.confidence) && SameParams(r.params, a.params),
					"real camera motion must stay fitted: " + names[i] + ": " + Flags(r));
			}
		}

		TEST_METHOD(SubNoisePanIsLeftAlone)
		{
			// A pan below the vector noise floor (0.2 px, under 3 x precision): static and fit are the same model within noise; nothing is demoted.
			Field f(Grid4K());
			f.FromModel(PanModel(0.2, 0.0));
			f.AddNoise(0.02, 9);
			Fitter off, on(SC());
			const CameraMotion a = off.Fit(f.Input(kPairSeconds, 5)), r = on.Fit(f.Input(kPairSeconds, 5));
			Require(a.reason == r.reason && SameBits(a.confidence, r.confidence) && SameParams(a.params, r.params) && r.verdictFlags == 0, "unchanged: " + Flags(r));
		}

		TEST_METHOD(OffIsByteIdentical)
		{
			Config odd;
			odd.staticCamera = false;
			odd.staticCfg.margin = 5.0; odd.staticCfg.minStaticShare = 0.0; odd.staticCfg.minRingBlocks = 1; odd.staticCfg.requireMotion = false;
			for (uint64_t seed = 0; seed < 3; ++seed)
			{
				Field f = BoatLike(60 + seed);
				Fitter a, b(odd);
				const CameraMotion x = a.Fit(f.Input(kPairSeconds, 5)), y = b.Fit(f.Input(kPairSeconds, 5));
				Require(x.valid == y.valid && x.reason == y.reason && SameBits(x.confidence, y.confidence) && SameParams(x.params, y.params)
					&& SameSignals(x.signals, y.signals) && SameBlocks(x, y)
					&& x.verdictFlags == y.verdictFlags
					&& (x.verdictFlags & kVerdictStaticCamera) == 0 && (y.verdictFlags & kVerdictStaticCamera) == 0
					&& x.signals.staticRing == 0 && y.signals.staticRing == 0 && y.signals.staticFit == 0, "off must not touch the record");
			}
		}

		TEST_METHOD(IsDeterministic)
		{
			for (int rep = 0; rep < 2; ++rep)
			{
				Fitter a(SC()), b(SC());
				for (uint64_t seed = 0; seed < 4; ++seed)
				{
					Field f = BoatLike(80 + seed);
					const CameraMotion x = a.Fit(f.Input(kPairSeconds, 5 + seed)), y = b.Fit(f.Input(kPairSeconds, 5 + seed));
					Require(x.valid == y.valid && x.reason == y.reason && SameBits(x.confidence, y.confidence) && SameParams(x.params, y.params)
						&& SameBits(x.signals.staticRing, y.signals.staticRing) && SameBits(x.signals.staticFit, y.signals.staticFit) && x.verdictFlags == y.verdictFlags, "differs between runs");
				}
			}
		}

		TEST_METHOD(NeverCreatesAUsableVerdict)
		{
			// Over a mixed set (pans, crowds, boat-like, random, object over static, letterbox) the hypothesis only ever demotes: wherever it is
			// on and the record is usable, the same pair without it is usable with the same parameters.
			std::vector<Field> set;
			for (uint64_t s = 0; s < 3; ++s) set.push_back(BoatLike(100 + s));
			{ Field f(Grid4K()); f.FromModel(Pan4K()); f.AddNoise(0.05, 11); set.push_back(f); }
			{ Field f(Grid4K()); f.FromModel(PanModel(1.5, 0.5)); f.AddObject(80, 40, 80, 50, -3, 2); f.AddNoise(0.05, 12); set.push_back(f); }
			{
				Field f(Grid4K());
				SplitMix64 rng(13);
				for (size_t i = 0; i < f.Count(); ++i) { f.fx[i] = static_cast<float>((rng.Unit() - 0.5) * 20); f.fy[i] = static_cast<float>((rng.Unit() - 0.5) * 20); }
				set.push_back(f);
			}
			{ Field f(Grid4K()); f.AddObject(30, 17, 180, 101, 5, 2); f.AddNoise(0.05, 14); set.push_back(f); }
			Rect lb; lb.left = 0; lb.top = 160; lb.right = 3840; lb.bottom = 2000;
			{ Field f(Grid4K(), lb); f.FromModel(PanModel(2.0, 0.0)); f.AddNoise(0.05, 15); set.push_back(f); }
			int demoted = 0, usableCount = 0;
			for (size_t i = 0; i < set.size(); ++i)
			{
				Fitter off, on(SC());   // a fresh pair of fitters per case: no state carries over
				const CameraMotion a = off.Fit(set[i].Input(kPairSeconds, 5 + i)), r = on.Fit(set[i].Input(kPairSeconds, 5 + i));
				if (Usable(r))
				{
					++usableCount;
					Require(Usable(a) && SameParams(a.params, r.params) && r.verdictFlags == 0, "no new usable verdict, case " + std::to_string(i) + ": " + Flags(r));
				}
				if ((r.verdictFlags & kVerdictStaticCamera) != 0)
				{
					++demoted;
					Require(i < 3 || i == 6, "static-camera demotion only on boat-like or 56/44 static-ring cases, unexpected case " + std::to_string(i) + ": " + Flags(r));
					Require(Usable(a) && r.reason == Reason::Ambiguous && r.confidence < 0.5, "a demotion only follows a usable record, case " + std::to_string(i));
				}
			}
			// Under Option (c) (layerChoiceBySize=true), set[6] (56/44 centred object over static ring, matching
			// AlreadyAmbiguousRecordsAreNotJudged) is also usable off and demoted by SC(), alongside the 3 BoatLike cases (set[0..2]).
			Require(demoted > 0 && demoted <= 4, "expected 1..4 static-ring/boat-like demotions, got " + std::to_string(demoted));
			Require(usableCount > 0, "expected at least one usable non-demoted case, got 0");
		}

		TEST_METHOD(DemotedPairDoesNotFeedTheCameraPrediction)
		{
			// After a demoted pair, a clean pan is accepted at once and sees the neutral temporal signal (0.5):
			// the temporal filter never learned the demoted object's motion. Same-input negative control (staticCamera off):
			// without demotion, the boat fit feeds m_temporal and drives the following pan's temporal consistency near 0.
			Field boat = BoatLike(120);
			Field pan(Grid4K()); pan.FromModel(Pan4K()); pan.AddNoise(0.05, 21);
			Fitter off;
			const CameraMotion dOff = off.Fit(boat.Input(kPairSeconds, 5));
			Require(Usable(dOff) && dOff.verdictFlags == 0, "negative control premise (off): " + Flags(dOff));
			const CameraMotion rOff = off.Fit(pan.Input(kPairSeconds, 6));
			Require(rOff.signals.temporal < 0.1, "negative control (off): un-demoted boat must pollute temporal prediction, got " + std::to_string(rOff.signals.temporal));
			Fitter on(SC());
			const CameraMotion d = on.Fit(boat.Input(kPairSeconds, 5));
			Require((d.verdictFlags & kVerdictStaticCamera) != 0, "premise: " + Flags(d));
			const CameraMotion r = on.Fit(pan.Input(kPairSeconds, 6));
			Require(Usable(r) && std::fabs(r.params.h[2] - 12.3) < 0.2, "clean pan after a demotion: " + Flags(r));
			Assert::AreEqual(0.5, r.signals.temporal, 0.0, L"demoted pair must not feed m_temporal (expected exact neutral 0.5)");
		}

		// F-27: deterministic unit checks stay in Cpu; 200+200 iter wall-clock loops move to Bench.
		TEST_METHOD(EvaluatorUnitBehaviour)
		{
			Field f(Grid4K());
			f.AddObject(30, 17, 180, 101, 5, 2);
			const PairInput in = f.Input(kPairSeconds, 5);
			const Params obj = PanModel(5, 2), none = PanModel(0, 0);
			const StaticCameraConfig cfg;
			const StaticCameraResult w = EvaluateStaticCamera(cfg, in, obj);
			Require(w.computed && w.detected && w.staticShare > 0.99 && w.fitShare < 0.01, "object model on a static ring: static wins");
			const StaticCameraResult same = EvaluateStaticCamera(cfg, in, none);
			Require(same.computed && !same.detected, "an identity fit is left alone (requireMotion)");
			Params nothing; nothing.type = ModelType::None;
			Require(!EvaluateStaticCamera(cfg, in, nothing).computed, "no model, no verdict");
			StaticCameraConfig few = cfg; few.minRingBlocks = 1000000;
			Require(!EvaluateStaticCamera(few, in, obj).computed, "too few ring blocks, no verdict");
			GridSpec g1080; g1080.w = 120; g1080.h = 68; g1080.blockSize = 16;
			Field f2(g1080);
			f2.AddObject(15, 9, 90, 50, 5, 2);
			const StaticCameraResult w1080 = EvaluateStaticCamera(cfg, f2.Input(kPairSeconds, 5), obj);
			Require(w1080.computed && w1080.detected && w1080.staticShare > 0.99, "1080p grid static ring detected");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(EvaluatorCostBench)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Bench")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(EvaluatorCostBench)
		{
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Bench, "EvaluatorCostBench",
				HardwarePrerequisites::BenchOptedIn(), "set VP_TEST_BENCH=1 to run EvaluateStaticCamera timing benchmark"))
				return;
			Field f(Grid4K());
			f.AddObject(30, 17, 180, 101, 5, 2);
			const PairInput in = f.Input(kPairSeconds, 5);
			const Params obj = PanModel(5, 2);
			const StaticCameraConfig cfg;
			const auto t0 = std::chrono::steady_clock::now();
			int hits = 0;
			for (int i = 0; i < 200; ++i) hits += EvaluateStaticCamera(cfg, in, obj).detected ? 1 : 0;
			const double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count() / 200;
			Logger::WriteMessage(("EvaluateStaticCamera on the 240 x 135 grid: " + std::to_string(us) + " us per call (hits " + std::to_string(hits) + ")").c_str());
			Require(hits == 200 && us < 40000.0, "cost bound (loose; indicative only): " + std::to_string(us) + " us");
			GridSpec g1080; g1080.w = 120; g1080.h = 68; g1080.blockSize = 16;
			Field f2(g1080);
			f2.AddObject(15, 9, 90, 50, 5, 2);
			const PairInput in2 = f2.Input(kPairSeconds, 5);
			const auto t1 = std::chrono::steady_clock::now();
			int hits2 = 0;
			for (int i = 0; i < 200; ++i) hits2 += EvaluateStaticCamera(cfg, in2, obj).detected ? 1 : 0;
			const double us2 = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t1).count() / 200;
			Logger::WriteMessage(("EvaluateStaticCamera on the 120 x 68 grid: " + std::to_string(us2) + " us per call (hits " + std::to_string(hits2) + ")").c_str());
			Require(hits2 == 200 && us2 < 20000.0, "1080p cost bound (loose; indicative only): " + std::to_string(us2) + " us");
		}

		// ---- Camfix R2 (doc 103 s4 R2): an NVOF field's precision floor is its quantum; competitors need max(3 sigma, 2 quanta). ----

		// Round every forward vector to the quantum q (the NVOF output grid in source px).
		static void QuantizeField(Field& f, double q)
		{
			for (size_t i = 0; i < f.Count(); ++i)
			{
				f.fx[i] = static_cast<float>(std::floor(f.fx[i] / q + 0.5) * q);
				f.fy[i] = static_cast<float>(std::floor(f.fy[i] / q + 0.5) * q);
			}
		}

		// A pan between two quanta splits the vectors into two clusters one quantum apart; with the quantum declared they are
		// one motion, not a second layer.
		TEST_METHOD(CamfixR2QuantizedPanIsNotAmbiguous)
		{
			Field f(Grid4K());
			f.FromModel(PanModel(12.4, -4.6));
			f.AddNoise(0.3, 71);
			QuantizeField(f, 1.0);
			Fitter plain;
			const CameraMotion r0 = plain.Fit(f.Input(kPairSeconds, 5));
			Logger::WriteMessage(Fmt("quantized pan, no quantum declared (negative control)", r0).c_str());
			Assert::IsFalse(Usable(r0), L"negative control: quantized pan with quantumPx == 0 must not be usable");
			Assert::IsTrue(r0.reason == Reason::Ambiguous, L"negative control: quantized pan with quantumPx == 0 must report Reason::Ambiguous");
			PairInput in = f.Input(kPairSeconds, 5);
			in.quantumPx = 1.0;
			Fitter fitter;
			const CameraMotion r = fitter.Fit(in);
			Logger::WriteMessage(Fmt("quantized pan, quantum 1.0", r).c_str());
			Require(r.valid && r.reason == Reason::Ok && r.confidence >= 0.5, Fmt("quantized pan, quantum 1.0", r));
			const double err = ModelError(r, PanModel(12.4, -4.6), f.picture);
			Require(err * f.Diagonal() < 0.25, Fmt("quantized pan error", r) + " corner error px=" + std::to_string(err * f.Diagonal()));
		}

		// A real second motion far beyond the separation is never hidden by the quantum: Option (c) resolves 60/40 into
		// dominant camera + objectLayer (kVerdictLargerLayer), while an exact 50/50 tie stays Reason::Ambiguous.
		TEST_METHOD(CamfixR2TwoMotionsStayAmbiguousWithQuantum)
		{
			{
				Field f(Grid4K());
				f.FromModel(PanModel(12, 0));
				const int x0 = static_cast<int>(0.4 * f.gridW);
				f.AddObject(x0, 0, f.gridW - x0, f.gridH, -30, 8);
				f.AddNoise(0.3, 72);
				QuantizeField(f, 1.0);
				PairInput in = f.Input(kPairSeconds, 5);
				in.quantumPx = 1.0;
				Fitter fitter;
				const CameraMotion r = fitter.Fit(in);
				ExpectLargerLayerPublished("60/40 quantized 1.0", r, PanModel(-30, 8), PanModel(12, 0), f, 0.25);
			}
			{
				Field fTie(Grid4K());
				fTie.FromModel(PanModel(12, 0));
				const int x0 = fTie.gridW / 2;
				fTie.AddObject(x0, 0, fTie.gridW - x0, fTie.gridH, -30, 8);
				fTie.AddNoise(0.3, 72);
				QuantizeField(fTie, 1.0);
				PairInput in = fTie.Input(kPairSeconds, 5);
				in.quantumPx = 1.0;
				Fitter fitter;
				const CameraMotion rTie = fitter.Fit(in);
				ExpectUnresolvedAmbiguous("50/50 tie, quantum 1.0", rTie);
			}
		}

		// Camfix audit SHOULD 4: the 1080p-half quantum (0.5 px) with two layers far beyond the separation resolves 60/40
		// via Option (c) (kVerdictLargerLayer + objectLayer) and stays Reason::Ambiguous on a 50/50 exact tie.
		TEST_METHOD(CamfixR2TwoLayersStayAmbiguousWithHalfPixelQuantum)
		{
			{
				Field f(Grid4K());
				f.FromModel(PanModel(12, 0));
				const int x0 = static_cast<int>(0.4 * f.gridW);
				f.AddObject(x0, 0, f.gridW - x0, f.gridH, -30, 8);
				f.AddNoise(0.3, 76);
				QuantizeField(f, 0.5);
				PairInput in = f.Input(kPairSeconds, 5);
				in.quantumPx = 0.5;
				Fitter fitter;
				const CameraMotion r = fitter.Fit(in);
				ExpectLargerLayerPublished("60/40 quantized 0.5", r, PanModel(-30, 8), PanModel(12, 0), f, 0.25);
			}
			{
				Field fTie(Grid4K());
				fTie.FromModel(PanModel(12, 0));
				const int x0 = fTie.gridW / 2;
				fTie.AddObject(x0, 0, fTie.gridW - x0, fTie.gridH, -30, 8);
				fTie.AddNoise(0.3, 76);
				QuantizeField(fTie, 0.5);
				PairInput in = fTie.Input(kPairSeconds, 5);
				in.quantumPx = 0.5;
				Fitter fitter;
				const CameraMotion rTie = fitter.Fit(in);
				ExpectUnresolvedAmbiguous("50/50 tie, quantum 0.5", rTie);
			}
		}

		// Camfix audit SHOULD 4: at noise sigma about 2 px (separation max(3 sigma, 2 quanta) about 8 px) a real second motion 42 px away
		// is still a second layer: the widened separation must not hide it.
		TEST_METHOD(CamfixR2WidenedSeparationDoesNotHideARealSecondLayer)
		{
			Field f(Grid4K());
			f.FromModel(PanModel(12, 0));
			const int x0 = static_cast<int>(0.4 * f.gridW);
			f.AddObject(x0, 0, f.gridW - x0, f.gridH, -30, 8);
			f.AddNoise(2.0, 77);
			PairInput in = f.Input(kPairSeconds, 5);
			in.quantumPx = 0.5;
			Fitter fitter;
			const CameraMotion r = fitter.Fit(in);
			Require(r.confidence < 0.5 && r.reason == Reason::Ambiguous, Fmt("noisy two motions, quantum 0.5", r));
		}

		// Noise well above the quantum floor: the threshold follows 1.4826 x MAD of the residuals, not the floor.
		// Camfix R8D: the d = 0 GPU-time tolerance grows with the A/A spread but is capped at max(5% of off, 0.25 ms); a spread above
		// the cap is a noisy run (INCONCLUSIVE in the harness), never a widened limit.
		TEST_METHOD(CamfixR8DTimeToleranceIsCappedAndNoisyIsFlagged)
		{
			using CameraAccuracy::GpuTimeToleranceFor;
			const auto quiet = GpuTimeToleranceFor(10.0, 0.05);
			Assert::AreEqual(0.2, quiet.tolerance, 1e-9, L"2% of 10 ms");
			Assert::IsFalse(quiet.noisy);
			const auto floorTol = GpuTimeToleranceFor(1.0, 0.0);
			Assert::AreEqual(0.1, floorTol.tolerance, 1e-9, L"0.1 ms floor");
			const auto spread = GpuTimeToleranceFor(10.0, 0.4);
			Assert::AreEqual(0.4, spread.tolerance, 1e-9, L"A/A spread within the cap (0.5 ms)");
			Assert::IsFalse(spread.noisy);
			const auto noisy = GpuTimeToleranceFor(10.0, 2.0);
			Assert::AreEqual(0.5, noisy.tolerance, 1e-9, L"capped at 5% of off");
			Assert::IsTrue(noisy.noisy, L"a 2 ms A/A spread is noisy: INCONCLUSIVE, never PASS");
			const auto smallOff = GpuTimeToleranceFor(1.0, 0.3);
			Assert::AreEqual(0.25, smallOff.tolerance, 1e-9, L"0.25 ms absolute cap");
			Assert::IsTrue(smallOff.noisy);
		}

		TEST_METHOD(CamfixR2RobustScaleRaisesThreshold)
		{
			Field f(Grid4K());
			f.FromModel(Pan4K());
			f.AddNoise(2.0, 73);   // uniform, sigma 2 px (MAD-scale about 2.6 px)
			PairInput in = f.Input(kPairSeconds, 5);
			in.quantumPx = 0.5;
			Fitter fitter;
			const CameraMotion r = fitter.Fit(in);
			Require(r.valid && r.blocks != nullptr, Fmt("noisy pan, quantum 0.5", r));
			Logger::WriteMessage((Fmt("noisy pan, quantum 0.5", r) + " absThresholdPx=" + std::to_string(r.blocks->absThresholdPx)).c_str());
			// Camfix R2F: uniform noise has no mode, so the floor winner sits anywhere on the plateau (about 2.8 px off here) and
			// moves when refined under the raised gate; the scale is then kept at the floor and the pair is not confident. Either
			// outcome is allowed - the raised scale with the camera's share and model, or no confident fit - never a confident
			// wrong one. The raise itself on a stable winner is CamfixR2FStableWinnerStillRaisesTheScale.
			const double err = ModelError(r, Pan4K(), f.picture) * f.Diagonal();
			if (r.blocks->absThresholdPx >= 4.5)
			{
				const int cam = CountLabel(r, Label::Camera);
				Require(cam >= static_cast<int>(0.9 * f.Count()), Fmt("noisy pan camera share", r) + " camera blocks=" + std::to_string(cam));
				Require(err < 0.5, Fmt("noisy pan, raised scale", r) + " corner error px=" + std::to_string(err));
			}
			else
				Require(r.confidence < 0.5, Fmt("noisy pan at the floor must not be confident", r) + " corner error px=" + std::to_string(err));
		}

		// Camfix R2 audit (sigma ratchet, GlobalModelFit.cpp Fitter::Run): a slow mover a few quanta off the camera (a quarter of the
		// picture, 2.5 px and 4.5 px at a 1.0 px quantum) must not raise the robust scale until it is absorbed: the camera model stays
		// on the pan, the threshold stays near the quantum floor, and the 4.5 px mover stays an object.
		static void SlowMover(double offsetPx, unsigned seed, CameraMotion* out, Field* field)
		{
			Field& f = *field;
			f.FromModel(PanModel(12.4, -4.6));
			const int x0 = static_cast<int>(0.6 * f.gridW), w = f.gridW / 4;
			f.AddObject(x0, 0, w, f.gridH, 12.4 + offsetPx, -4.6);
			f.AddNoise(0.3, seed);
			QuantizeField(f, 1.0);
			PairInput in = f.Input(kPairSeconds, 5);
			in.quantumPx = 1.0;
			Fitter fitter;
			*out = fitter.Fit(in);
		}

		TEST_METHOD(CamfixR2SlowMoverDoesNotRatchetTheScale)
		{
			for (const double offset : { 2.5, 4.5 })
			{
				Field f(Grid4K());
				CameraMotion r;
				SlowMover(offset, 74, &r, &f);
				const std::string tag = "slow mover " + std::to_string(offset) + " px, quantum 1.0";
				Require(r.valid && r.blocks != nullptr, Fmt(tag.c_str(), r));
				Logger::WriteMessage((Fmt(tag.c_str(), r) + " absThresholdPx=" + std::to_string(r.blocks->absThresholdPx)).c_str());
				const double err = ModelError(r, PanModel(12.4, -4.6), f.picture) * f.Diagonal();
				Require(err < 0.25, tag + ": camera model corner error px=" + std::to_string(err));
				Require(r.blocks->absThresholdPx <= 3.0 * 1.5, tag + ": threshold ratcheted by the mover: " + std::to_string(r.blocks->absThresholdPx));
			}
			Field f(Grid4K());
			CameraMotion r;
			SlowMover(4.5, 75, &r, &f);
			const int x0 = static_cast<int>(0.6 * f.gridW), w = f.gridW / 4;
			const int moverBlocks = w * f.gridH;
			const int notCamera = moverBlocks - CountLabelInRect(r, f, x0, 0, w, f.gridH, Label::Camera);
			Require(notCamera >= static_cast<int>(0.9 * moverBlocks), Fmt("4.5 px mover", r) + " not-camera blocks=" + std::to_string(notCamera) +
				" of " + std::to_string(moverBlocks));
		}

		// ---- Camfix R2F (CE-FIX-R2, regression of R2 on the real sets "sol" and "crowd") ----

		// sol: a winner that only a minority of the field supports at the floor (8-19 % on sol_1080p_vlow nvof) must not become
		// confident because the robust scale measured its own gate. R2 raised sigma 0.5 -> 1.96 -> 5.9 -> 9.0 px there (never settling),
		// the gate then admitted 85-98 % of the blocks and 11 pairs became confident 2.9-11.6 px away from the true camera. Here a
		// 15 % strip moves exactly with pan A and the dominant 85 % moves 4 px away with uniform noise (sigma 2 px): reporting A as the
		// camera with the whole field as its inliers is a confident-wrong fit.
		TEST_METHOD(CamfixR2FRobustScaleDoesNotAdoptADifferentMotion)
		{
			Field f(Grid4K());
			const Params a = PanModel(12.4, -4.6), bulk = PanModel(16.4, -4.6);
			f.FromModel(bulk);
			SplitMix64 rng(81);
			const double amp = 2.0 * std::sqrt(12.0);
			const int strip = static_cast<int>(0.15 * f.gridW);
			for (int y = 0; y < f.gridH; ++y)
				for (int x = 0; x < f.gridW; ++x)
				{
					const size_t i = static_cast<size_t>(y) * f.gridW + x;
					if (x < strip) { f.fx[i] = 12.4f; f.fy[i] = -4.6f; }
					else { f.fx[i] += static_cast<float>((rng.Unit() - 0.5) * amp); f.fy[i] += static_cast<float>((rng.Unit() - 0.5) * amp); }
				}
			f.AddNoise(0.1, 82);
			QuantizeField(f, 0.5);
			PairInput in = f.Input(kPairSeconds, 5);
			in.quantumPx = 0.5;
			Fitter fitter;
			const CameraMotion r = fitter.Fit(in);
			const double errBulk = ModelError(r, bulk, f.picture) * f.Diagonal();
			Logger::WriteMessage((Fmt("minority winner over a 4 px-offset noisy bulk, quantum 0.5", r) + " bulk corner error px=" + std::to_string(errBulk) +
				(r.blocks ? " absThresholdPx=" + std::to_string(r.blocks->absThresholdPx) : std::string())).c_str());
			Require(!(r.confidence >= 0.5 && errBulk > 1.5), Fmt("confident-wrong: the robust scale adopted the bulk as the winner's noise", r) +
				" bulk corner error px=" + std::to_string(errBulk));
			if (r.blocks != nullptr)
				Require(r.blocks->absThresholdPx < 4.0, "the gate opened over a different motion: " + std::to_string(r.blocks->absThresholdPx));
		}

		// crowd: movers about one quantum off the camera over 40 % of the picture. R2 used the quantum itself as sigma (gate 3 x 0.5 =
		// 1.5 px at the 1080 half quantum), so the movers joined the camera's inliers and pulled the winner about 0.5 px (crowd_1080p_vlow
		// nvof: 12 confident pairs 1.0-1.2 px off, 0.4 % -> 2.6 %). A rounding error is uniform over one quantum: sigma = q / sqrt(12).
		TEST_METHOD(CamfixR2FQuantumFloorIsTheRoundingSigma)
		{
			Field f(Grid4K());
			const Params cam = PanModel(12.4, -4.6);
			f.FromModel(cam);
			SplitMix64 rng(83);
			for (size_t i = 0; i < f.Count(); ++i)   // scattered movers (people in a crowd), 40 % of the blocks, one 1080-half quantum x 2 off
				if (rng.Unit() < 0.4)
					f.fx[i] += 1.0f;
			f.AddNoise(0.1, 85);
			QuantizeField(f, 0.5);
			PairInput in = f.Input(kPairSeconds, 5);
			in.quantumPx = 0.5;
			Fitter fitter;
			const CameraMotion r = fitter.Fit(in);
			const double err = ModelError(r, cam, f.picture) * f.Diagonal();
			Logger::WriteMessage((Fmt("pan with 1 px movers over 40 %, quantum 0.5", r) + " corner error px=" + std::to_string(err) +
				(r.blocks ? " absThresholdPx=" + std::to_string(r.blocks->absThresholdPx) : std::string())).c_str());
			Require(r.valid && r.blocks != nullptr, Fmt("pan with 1 px movers", r));
			Require(!(r.confidence >= 0.5 && err >= 0.25), Fmt("confident-wrong: the movers pulled the camera", r) + " corner error px=" + std::to_string(err));
			Require(r.blocks->absThresholdPx < 3.0 * 0.5, "gate at the quantum itself: " + std::to_string(r.blocks->absThresholdPx));
		}

		// R2's intent is kept: noise above the floor around a winner that the widened inlier set does not move still raises the
		// threshold (a peaked field: most vectors within a quantum, a wide noisy share around the same camera).
		TEST_METHOD(CamfixR2FStableWinnerStillRaisesTheScale)
		{
			Field f(Grid4K());
			f.FromModel(PanModel(12.4, -4.6));
			SplitMix64 rng(84);
			for (size_t i = 0; i < f.Count(); ++i)
			{
				const double amp = (rng.Unit() < 0.5 ? 0.6 : 3.0) * std::sqrt(12.0);
				f.fx[i] += static_cast<float>((rng.Unit() - 0.5) * amp);
				f.fy[i] += static_cast<float>((rng.Unit() - 0.5) * amp);
			}
			QuantizeField(f, 0.5);
			PairInput in = f.Input(kPairSeconds, 5);
			in.quantumPx = 0.5;
			Fitter fitter;
			const CameraMotion r = fitter.Fit(in);
			Require(r.valid && r.blocks != nullptr, Fmt("peaked noisy pan, quantum 0.5", r));
			const double err = ModelError(r, PanModel(12.4, -4.6), f.picture) * f.Diagonal();
			// Audit 55ec5b497 SHOULD 3: the raise is bounded from the field itself. The generated noise's robust sigma (1.4826 x MAD of
			// the per-axis residuals from the true pan, quantisation included) is measured here; the raised gate must reach
			// absThresholdSigmas x 0.8 x that sigma (0.8: the fitter's MAD runs on its gated inliers, a little narrower than the
			// whole field). The floor gate (3 x 0.25 px) is far below it, so a token rise no longer passes.
			Field truth(Grid4K());
			truth.FromModel(PanModel(12.4, -4.6));
			std::vector<double> res;
			res.reserve(f.Count() * 2);
			for (size_t i = 0; i < f.Count(); ++i)
			{
				res.push_back(static_cast<double>(f.fx[i]) - truth.fx[i]);
				res.push_back(static_cast<double>(f.fy[i]) - truth.fy[i]);
			}
			std::sort(res.begin(), res.end());
			const double med = res[res.size() / 2];
			for (double& v : res) v = std::fabs(v - med);
			std::sort(res.begin(), res.end());
			const double noiseSigma = 1.4826 * res[res.size() / 2];
			const double wanted = Config().absThresholdSigmas * 0.8 * noiseSigma;
			Logger::WriteMessage((Fmt("peaked noisy pan, quantum 0.5", r) + " corner error px=" + std::to_string(err) + " absThresholdPx=" +
				std::to_string(r.blocks->absThresholdPx) + " field noise sigma px=" + std::to_string(noiseSigma) + " bound px=" +
				std::to_string(wanted)).c_str());
			Require(noiseSigma > 2.0 * 0.25, "the generated field is not noisier than the floor: sigma " + std::to_string(noiseSigma));
			Require(r.blocks->absThresholdPx >= wanted, "the scale did not follow the noise: " + std::to_string(r.blocks->absThresholdPx) +
				" < " + std::to_string(wanted));
			Require(err < 0.25, "corner error px=" + std::to_string(err));
		}

		// Gemini SHOULD-2 (5bf62a248), static-camera side: the verdict is applied before Labels, so the demoted boat-like pair stamps no
		// Overlay and runs no object tracker (before the fix the confident pre-verdict record did, then was demoted).
		TEST_METHOD(DemotedDynTextureAndStaticDoNotStampOverlayOrPolluteObjects)
		{
			auto make = [](uint64_t seed)
			{
				Field f = BoatLike(seed);
				f.AddLogo(5, 5, 6, 4, false);   // a zero-motion logo in the static water margin, outside the object
				f.AddObject(2, 30, 32, 48, -25, 14);   // a coherent mover in the free left margin (the boat spans blocks 36-203), for the object tracker (1536 blocks)
				return f;
			};
			Config offCfg; offCfg.objects = true;
			Fitter off(offCfg);
			Field f0 = make(40);
			const CameraMotion a = off.Fit(f0.Input(kPairSeconds, 5));
			Require(Usable(a), "premise (off): the boat is taken as the camera, confidently: " + Flags(a));
			Require(CountLabelInRect(a, f0, 5, 5, 6, 4, Label::Overlay) > 0, "premise (off): the logo is stamped Overlay: " + Flags(a));
			Require(!a.objects.empty(), "premise (off): the object tracker ran: " + Flags(a));
			Config onCfg = SC(); onCfg.objects = true;
			Fitter on(onCfg);
			const CameraMotion r = on.Fit(f0.Input(kPairSeconds, 5));
			Require(r.valid && r.reason == Reason::Ambiguous && (r.verdictFlags & kVerdictStaticCamera) != 0, "demoted: " + Flags(r));
			Require(CountLabel(r, Label::Overlay) == 0, "a demoted pair stamps no Overlay: " + Flags(r) + " overlay=" + std::to_string(CountLabel(r, Label::Overlay)));
			Require(r.objects.empty(), "a demoted pair does not run the object tracker: " + Flags(r));
		}

		// Gemini SHOULD-1 (e34f08a3e), static-camera side: resolvedPrecPx > 0 sets the ring threshold (3 x it); 0 keeps the nominal 0.25 px.
		TEST_METHOD(CamfixR2FDynTextureAndStaticUseFitPrecision)
		{
			Field f = BoatLike(40);
			const PairInput in = f.Input(kPairSeconds, 5);
			const Params model = PanModel(1.2, -0.36);
			const StaticCameraConfig cfg;
			const StaticCameraResult nominal = EvaluateStaticCamera(cfg, in, model);
			const StaticCameraResult same = EvaluateStaticCamera(cfg, in, model, 0.25);
			const StaticCameraResult widened = EvaluateStaticCamera(cfg, in, model, 3.0);
			Require(nominal.computed && nominal.staticShare < 0.6, "premise: against the nominal precision the water margin is not static, staticShare=" + std::to_string(nominal.staticShare));
			Require(same.staticShare == nominal.staticShare, "premise: an explicit 0.25 is the nominal value");
			Require(widened.computed && widened.staticShare > 0.99, "the fit's final precision sets the threshold, staticShare=" + std::to_string(widened.staticShare));
		}
	};

	// ---- P-MOTION R3-GRAIN (red, tests only): the R3 photometric refiner on the N1 grainy low-light pair ----
	// The c9a7edae8 run of CamfixR5N1VectorConsistencyAndHistoryRatesPreservedAcrossGrainyR3 ends FellBackNoImprovement on
	// this pair (correctionPx 0.53, Huber cost 18.33 -> 19.41 codes^2, robustSigma 6.74): the +-8 code film grain dominates
	// the template gradients, so the Gauss-Newton step does not lower the cost and the 0.636 px vector bias stays.
	// Contract under test: PhotometricRefiner pre-filters A and B with the separable binomial [1 2 1]/4 3x3 kernel
	// (edge-clamped) before candidate selection, template values, gradients and B sampling (public API unchanged).
	// These tests call PhotometricRefiner::Refine directly. The Fitter is used only to capture the exact inputs the R3
	// stage receives on the N1 pair (the vector fit's model and its inlier mask) through PhotometricInput::refineHook;
	// the hook returns false, so the Fitter itself runs unchanged.
	TEST_CLASS(PMotionR3GrainPrefilterTests)
	{
		// The N1 scene, built exactly as CamfixR5N1VectorConsistencyAndHistoryRatesPreservedAcrossGrainyR3 builds it
		// (1080p, s = 2, waves seed 21 amplitude 60, offset -45, grain +-8 codes seeds 101 / 102, truth (0, 0), vector
		// bias (+0.45, +0.45), 40% crowd movers, precisionPx 0.22, field noise seed 5101).
		struct GrainyN1Scene
		{
			static const int kFrameW = 1920;
			static const int kFrameH = 1080;
			const double s = 2.0;
			const double trueTx = 0.0, trueTy = 0.0;
			const double biasX = 0.45, biasY = 0.45;
			const double precPx = 0.22;
			int lw = 0, lh = 0;
			Rect pic;
			std::vector<R3Scenes::Wave> waves;
			std::vector<uint8_t> lumA, lumB;
			// Captured R3 inputs.
			int hookCalls = 0;
			Params model;
			Rect hookPicture;
			std::vector<uint8_t> label, excluded;
			InlierMask mask;

			GrainyN1Scene()
			{
				lw = static_cast<int>(kFrameW / s);
				lh = static_cast<int>(kFrameH / s);
				pic = R3Scenes::Pic(kFrameW, kFrameH);
				waves = R3Scenes::MakeWaves(21, s, 60.0);
				const std::vector<R3Scenes::Layer> layerA(1, R3Scenes::Shifted(waves, 0.0, 0.0));
				const std::vector<R3Scenes::Layer> layerB(1, R3Scenes::Shifted(waves, trueTx, trueTy));
				lumA = R3Scenes::To8(R3Scenes::RenderD(lw, lh, s, layerA, 1.0, -45.0, 101, 8.0));
				lumB = R3Scenes::To8(R3Scenes::RenderD(lw, lh, s, layerB, 1.0, -45.0, 102, 8.0));
				CaptureR3Inputs();
			}

			Field BiasedCrowdField(uint64_t noiseSeed) const
			{
				GridSpec g;
				g.w = (kFrameW + 15) / 16;
				g.h = (kFrameH + 15) / 16;
				g.blockSize = 16.0;
				Field f(g, pic);
				f.FromModel(PanModel(trueTx + biasX, trueTy + biasY), true);
				f.AddNoise(0.12, noiseSeed);
				SplitMix64 crng(noiseSeed ^ 0x55AA1234ull);
				for (int y = 0; y + 1 < f.gridH; y += 2)
					for (int x = 0; x + 1 < f.gridW; x += 2)
						if (crng.Unit() < 0.40)
							f.AddObject(x, y, 2, 2, (crng.Unit() - 0.5) * 60.0, (crng.Unit() - 0.5) * 60.0);
				return f;
			}

			void CaptureR3Inputs()
			{
				const Field f1 = BiasedCrowdField(5101);
				PhotometricInput photo;
				photo.luma = R3Scenes::View8(lumA, lumB, lw, lh, s);
				photo.refineHook = [this](const Params& m, const LumaPairView&, const Rect& p, const InlierMask& k, RefineResult&)
				{
					++hookCalls;
					model = m;
					hookPicture = p;
					const size_t cells = static_cast<size_t>(k.gridW) * static_cast<size_t>(k.gridH);
					label.assign(cells, 0);
					excluded.clear();
					if (k.label != nullptr)
						label.assign(k.label, k.label + cells);
					if (k.excluded != nullptr)
						excluded.assign(k.excluded, k.excluded + cells);
					mask = k;
					mask.label = k.label != nullptr ? label.data() : nullptr;
					mask.excluded = k.excluded != nullptr ? excluded.data() : nullptr;
					return false;   // the Fitter runs its own CPU reference: the capture changes nothing
				};
				Fitter fitter;
				PairInput in = f1.Input(kPairSeconds, 5);
				in.precisionPx = precPx;
				in.photometric = &photo;
				(void)fitter.Fit(in);
			}

			int CameraBlocks() const
			{
				int n = 0;
				for (size_t b = 0; b < label.size(); ++b)
					if (label[b] == static_cast<uint8_t>(Label::Camera) && (excluded.empty() || excluded[b] == 0))
						++n;
				return n;
			}

			double ErrorPx(const Params& p) const { return std::hypot(p.h[2] - trueTx, p.h[5] - trueTy); }
		};

		static std::string DescribeRefine(const char* name, const RefineResult& r, double errPx)
		{
			char line[512];
			std::snprintf(line, sizeof(line),
				"%s: status=%s candidates=%u pixels=%u iterations=%d lastStepPx=%.4f correctionPx=%.4f"
				" residualBefore=%.3f residualAfter=%.3f robustSigma=%.3f tx=%.4f ty=%.4f errPx=%.4f\n",
				name, RefineStatusText(r.status), r.candidates, r.pixels, r.iterations, r.lastStepPx, r.correctionPx,
				r.residualBefore, r.residualAfter, r.robustSigma, r.model.h[2], r.model.h[5], errPx);
			return std::string(line);
		}

		// TEMPORARY (P-MOTION train diagnostics; removed before landing). Separable binomial [1 2 1]/4 x [1 2 1]/4,
		// edge-clamped, written in the test (independent of production). Output in source codes (fractions of 1/16).
		static std::vector<double> TestBinomial3x3(const std::vector<uint8_t>& src, int w, int h)
		{
			std::vector<double> rows(src.size()), out(src.size());
			for (int j = 0; j < h; ++j)
				for (int i = 0; i < w; ++i)
				{
					const int il = i > 0 ? i - 1 : 0;
					const int ir = i + 1 < w ? i + 1 : w - 1;
					const size_t row = static_cast<size_t>(j) * w;
					rows[row + i] = 0.25 * src[row + il] + 0.5 * src[row + i] + 0.25 * src[row + ir];
				}
			for (int j = 0; j < h; ++j)
				for (int i = 0; i < w; ++i)
				{
					const int jt = j > 0 ? j - 1 : 0;
					const int jb = j + 1 < h ? j + 1 : h - 1;
					const size_t idx = static_cast<size_t>(j) * w + i;
					out[idx] = 0.25 * rows[static_cast<size_t>(jt) * w + i] + 0.5 * rows[idx] + 0.25 * rows[static_cast<size_t>(jb) * w + i];
				}
			return out;
		}

		// TEMPORARY (P-MOTION train diagnostics; removed before landing). VP_PMOTION_DIAG=1 only (off by default): the
		// refiner's numbers on the raw N1 inputs and on test-pre-smoothed inputs (R16 so the 1/16-code smoothing survives),
		// written to the TRX StdOut. On the pre-filtering code the smoothed run is filtered twice: it is a reading aid only.
		static void TemporaryDiagnostic(const GrainyN1Scene& sc, const RefineResult& rawResult)
		{
			if (R3Scenes::EnvText("VP_PMOTION_DIAG") != "1")
				return;
			Logger::WriteMessage("TEMPORARY P-MOTION R3-GRAIN diagnostic (VP_PMOTION_DIAG=1; removed before landing)\n");
			char head[256];
			std::snprintf(head, sizeof(head), "input model: type=%d tx=%.4f ty=%.4f errPx=%.4f cameraBlocks=%d hookCalls=%d\n",
				static_cast<int>(sc.model.type), sc.model.h[2], sc.model.h[5], sc.ErrorPx(sc.model), sc.CameraBlocks(), sc.hookCalls);
			Logger::WriteMessage(head);
			Logger::WriteMessage(DescribeRefine("raw inputs", rawResult, sc.ErrorPx(rawResult.model)).c_str());
			const std::vector<uint16_t> smA = R3Scenes::To16(TestBinomial3x3(sc.lumA, sc.lw, sc.lh));
			const std::vector<uint16_t> smB = R3Scenes::To16(TestBinomial3x3(sc.lumB, sc.lw, sc.lh));
			LumaPairView v;
			v.from.data16 = smA.data(); v.from.width = sc.lw; v.from.height = sc.lh; v.from.stride = sc.lw;
			v.to.data16 = smB.data(); v.to.width = sc.lw; v.to.height = sc.lh; v.to.stride = sc.lw;
			v.sourcePxPerPixel = sc.s;
			v.codeScale = 255.0 / 65535.0;
			PhotometricRefiner refiner;
			const RefineResult sm = refiner.Refine(sc.model, v, sc.hookPicture, sc.mask);
			Logger::WriteMessage(DescribeRefine("test-pre-smoothed inputs", sm, sc.ErrorPx(sm.model)).c_str());
		}

		TEST_METHOD(GrainyN1PairRefinesWithinN1BarOnDirectRefiner)
		{
			// Bar: 0.12 px (hypot of the refined translation vs truth), the N1 test's own bar for "R3 recovers the true pixel
			// luma motion despite heavy film grain". A fall-back returns the input model, 0.636 px off: it cannot pass.
			GrainyN1Scene sc;
			Require(sc.hookCalls == 1, "premise: the N1 fit reaches the R3 stage once, hookCalls=" + std::to_string(sc.hookCalls));
			Require(sc.ErrorPx(sc.model) > 0.5, "premise: the R3 input is the biased vector model, errPx=" + std::to_string(sc.ErrorPx(sc.model)));
			Require(sc.mask.label != nullptr && sc.CameraBlocks() > 0,
				"premise: the R3 input carries the fit's inlier mask, cameraBlocks=" + std::to_string(sc.CameraBlocks()));

			PhotometricRefiner refiner;
			const RefineResult r = refiner.Refine(sc.model, R3Scenes::View8(sc.lumA, sc.lumB, sc.lw, sc.lh, sc.s), sc.hookPicture, sc.mask);
			TemporaryDiagnostic(sc, r);
			const std::string line = DescribeRefine("grainy N1 direct refine", r, sc.ErrorPx(r.model));
			Require(r.status == RefineStatus::Refined, "grainy N1 pair must refine (c9a7edae8: FellBackNoImprovement). " + line);
			Require(r.residualAfter < r.residualBefore, "the refined model lowers the Huber cost. " + line);
			Require(sc.ErrorPx(r.model) < 0.12, "refined translation within the N1 bar 0.12 px of truth. " + line);
		}

		TEST_METHOD(GrainyN1PairInvertedBStillRefusedOnDirectRefiner)
		{
			// Negative control (a): B contrast-inverted (255 - B) breaks brightness constancy; a pre-filter does not change the
			// sign of the structure, so the refiner must still refuse and return the input model unchanged.
			GrainyN1Scene sc;
			Require(sc.hookCalls == 1 && sc.mask.label != nullptr, "premise: R3 inputs captured");
			std::vector<uint8_t> inverted(sc.lumB.size());
			for (size_t k = 0; k < sc.lumB.size(); ++k)
				inverted[k] = static_cast<uint8_t>(255u - sc.lumB[k]);
			PhotometricRefiner refiner;
			const RefineResult r = refiner.Refine(sc.model, R3Scenes::View8(sc.lumA, inverted, sc.lw, sc.lh, sc.s), sc.hookPicture, sc.mask);
			const std::string line = DescribeRefine("inverted B", r, sc.ErrorPx(r.model));
			Require(RefineFellBack(r.status), "contrast-inverted B must fall back. " + line);
			Require(std::memcmp(r.model.h, sc.model.h, sizeof(r.model.h)) == 0, "a fall-back returns the input model bit-for-bit. " + line);
		}

		TEST_METHOD(CleanFourKPanKeepsBiasedFourKPanBarOnDirectRefiner)
		{
			// Negative control (b): the grain-free 4K quarter-form pan of BiasedFourKPanRefinesToTrueLumaPanAcrossFitAndProducer
			// (CameraPhotometricWiringTests.cpp: waves seed 21 amplitude 90, offset 0, +-1 code noise seeds 1 / 2, s = 4,
			// truth (10, 0), vector model biased by +0.6 px) keeps that test's bar: Refined and within 0.05 px on each axis.
			const int frameW = 3840, frameH = 2160;
			const double s = 4.0, trueTx = 10.0, trueTy = 0.0, bias = 0.6;
			const int w = static_cast<int>(frameW / s), h = static_cast<int>(frameH / s);
			const std::vector<R3Scenes::Wave> waves = R3Scenes::MakeWaves(21, s, 90.0);
			const std::vector<R3Scenes::Layer> layerA(1, R3Scenes::Shifted(waves, 0, 0));
			const std::vector<R3Scenes::Layer> layerB(1, R3Scenes::Shifted(waves, trueTx, trueTy));
			const std::vector<uint8_t> a = R3Scenes::To8(R3Scenes::RenderD(w, h, s, layerA, 1.0, 0.0, 1, 1.0));
			const std::vector<uint8_t> b = R3Scenes::To8(R3Scenes::RenderD(w, h, s, layerB, 1.0, 0.0, 2, 1.0));
			PhotometricRefiner refiner;
			const RefineResult r = refiner.Refine(R3Scenes::Translation(trueTx + bias, trueTy), R3Scenes::View8(a, b, w, h, s),
				R3Scenes::Pic(frameW, frameH), InlierMask());
			const double err = std::hypot(r.model.h[2] - trueTx, r.model.h[5] - trueTy);
			const std::string line = DescribeRefine("clean 4K pan", r, err);
			Require(r.status == RefineStatus::Refined, "clean 4K pan must refine. " + line);
			Require(std::fabs(r.model.h[2] - trueTx) < 0.05 && std::fabs(r.model.h[5] - trueTy) < 0.05,
				"clean 4K pan within the BiasedFourKPan bar 0.05 px per axis. " + line);
		}
	};

	// =========================================================================
	// Camera R&D M1+M2 synthetic physics unit tests (ported from synth_m1.cpp).
	// Deterministic: fixed SplitMix64 PRNG, exact Box-Muller Gaussian noise, zero real-clip dependencies.
	// =========================================================================
	namespace CameraRdSynth
	{
		constexpr double kPi = 3.14159265358979323846;

		struct Rng
		{
			SplitMix64 s;
			bool haveSpare = false;
			double spare = 0.0;
			explicit Rng(uint64_t seed) : s(seed) {}
			double Normal(double sigma)
			{
				if (sigma <= 0.0)
					return 0.0;
				if (haveSpare)
				{
					haveSpare = false;
					return spare * sigma;
				}
				double u1 = s.Unit();
				if (u1 < 1e-15)
					u1 = 1e-15;
				const double u2 = s.Unit();
				const double r = std::sqrt(-2.0 * std::log(u1));
				const double theta = 2.0 * kPi * u2;
				spare = r * std::sin(theta);
				haveSpare = true;
				return r * std::cos(theta) * sigma;
			}
		};

		struct FieldBuf
		{
			int gridW = 120;
			int gridH = 68;
			double blockSize = 16.0;
			Rect picture{ 0, 0, 1920, 1080 };
			double precisionPx = 0.25;
			double quantumPx = 0.0;
			double pairSeconds = 1.0 / 24.0;
			uint64_t seq = 1;
			double engineGx = 0.0, engineGy = 0.0;
			bool haveEngineGlobal = false;
			bool fullFinalRefine = false;
			std::vector<float> fwdX, fwdY, fwdTrust;
			std::vector<float> bwdX, bwdY, bwdTrust;
			bool useBwd = false;

			void Init(int gw = 120, int gh = 68, double bs = 16.0, Rect pic = { 0, 0, 1920, 1080 })
			{
				gridW = gw;
				gridH = gh;
				blockSize = bs;
				picture = pic;
				haveEngineGlobal = false;
				fullFinalRefine = false;
				const size_t n = static_cast<size_t>(gw) * static_cast<size_t>(gh);
				fwdX.assign(n, 0.0f);
				fwdY.assign(n, 0.0f);
				fwdTrust.assign(n, 1.0f);
				bwdX.clear();
				bwdY.clear();
				bwdTrust.clear();
				useBwd = false;
			}

			void EnableBwd()
			{
				const size_t n = static_cast<size_t>(gridW) * static_cast<size_t>(gridH);
				bwdX.assign(n, 0.0f);
				bwdY.assign(n, 0.0f);
				bwdTrust.assign(n, 1.0f);
				useBwd = true;
			}

			PairInput Input() const
			{
				PairInput in;
				in.gridW = gridW;
				in.gridH = gridH;
				in.blockSize = blockSize;
				in.picture = picture;
				in.fwdX = fwdX.data();
				in.fwdY = fwdY.data();
				in.fwdTrust = fwdTrust.data();
				if (useBwd)
				{
					in.bwdX = bwdX.data();
					in.bwdY = bwdY.data();
					in.bwdTrust = bwdTrust.data();
				}
				in.precisionPx = precisionPx;
				in.quantumPx = quantumPx;
				in.pairSeconds = pairSeconds;
				in.haveEngineGlobal = haveEngineGlobal;
				in.engineGx = engineGx;
				in.engineGy = engineGy;
				in.fullFinalRefine = fullFinalRefine;
				in.seq = seq;
				in.pairFrom = seq;
				in.pairTo = seq + 1;
				return in;
			}
		};

		Params MakeTranslation(double dx, double dy)
		{
			Params p = IdentityParams(ModelType::Translation);
			p.h[2] = dx;
			p.h[5] = dy;
			return p;
		}

		Params MakeSimilarity(double scale, double angleRad, double tx, double ty)
		{
			Params p = IdentityParams(ModelType::Similarity);
			const double c = scale * std::cos(angleRad);
			const double s = scale * std::sin(angleRad);
			p.h[0] = c;  p.h[1] = -s; p.h[2] = tx;
			p.h[3] = s;  p.h[4] = c;  p.h[5] = ty;
			return p;
		}

		Params MakeCornerHomography(const Rect& pic,
			double tlx, double tly, double trx, double try_,
			double brx, double bry, double blx, double bly)
		{
			const double hw = 0.5 * pic.Width();
			const double hh = 0.5 * pic.Height();
			Sample ms[4];
			ms[0] = { -hw, -hh, tlx, tly, 1.0 };
			ms[1] = {  hw, -hh, trx, try_, 1.0 };
			ms[2] = {  hw,  hh, brx, bry, 1.0 };
			ms[3] = { -hw,  hh, blx, bly, 1.0 };
			Params p;
			Require(SolveMinimal(ModelType::Homography, ms, 4, p), "MakeCornerHomography SolveMinimal failed");
			p.type = ModelType::Homography;
			return p;
		}

		bool IsUsable(const CameraMotion& rec)
		{
			return rec.valid && ReasonUsable(rec.reason) && rec.confidence >= 0.5;
		}

		double CornerP90Error(const Params& est, const Params& gt, const Rect& pic)
		{
			const double hw = 0.5 * pic.Width(), hh = 0.5 * pic.Height();
			const double xs[9] = { -hw, 0, hw, -hw, 0, hw, -hw, 0, hw };
			const double ys[9] = { -hh, -hh, -hh, 0, 0, 0, hh, hh, hh };
			std::vector<double> errs;
			errs.reserve(9);
			for (int i = 0; i < 9; ++i)
			{
				double ex = 0, ey = 0, gx = 0, gy = 0;
				Displacement(est, xs[i], ys[i], &ex, &ey);
				Displacement(gt, xs[i], ys[i], &gx, &gy);
				errs.push_back(std::hypot(ex - gx, ey - gy));
			}
			std::sort(errs.begin(), errs.end());
			return errs[static_cast<size_t>((std::min)(8, static_cast<int>(std::ceil(0.9 * 9.0)) - 1))];
		}

		template <typename Pred>
		double RegionP90Error(const FieldBuf& fb, const Params& est, const Params& gt, Pred inRegion)
		{
			std::vector<double> errs;
			for (int by = 0; by < fb.gridH; ++by)
			{
				for (int bx = 0; bx < fb.gridW; ++bx)
				{
					const double cx = (bx + 0.5) * fb.blockSize;
					const double cy = (by + 0.5) * fb.blockSize;
					if (cx < fb.picture.left || cx >= fb.picture.right || cy < fb.picture.top || cy >= fb.picture.bottom)
						continue;
					double x = 0, y = 0;
					BlockCentre(bx, by, fb.blockSize, fb.picture, &x, &y);
					if (!inRegion(x, y))
						continue;
					double ex = 0, ey = 0, gx = 0, gy = 0;
					Displacement(est, x, y, &ex, &ey);
					Displacement(gt, x, y, &gx, &gy);
					errs.push_back(std::hypot(ex - gx, ey - gy));
				}
			}
			if (errs.empty())
				return 999.0;
			std::sort(errs.begin(), errs.end());
			const size_t idx = (std::min)(errs.size() - 1, static_cast<size_t>(std::floor(0.9 * static_cast<double>(errs.size()))));
			return errs[idx];
		}

		double Quantize(double v, double q)
		{
			return q > 0.0 ? std::floor(v / q + 0.5) * q : v;
		}
	}

	TEST_CLASS(CameraRdM1M2PhysicsTests)
	{
	public:
		// Test 1: Perspective background (60%) beats flat foreground (40%), Similarity-capped negative control,
		// and Kish unweighted-area vs trust-weighted-mass disagreement abstention.
		TEST_METHOD(BoatPhysicsPerspectiveBackgroundBeatsFlatForegroundAndKishAbstains)
		{
			using namespace CameraRdSynth;
			FieldBuf fb;
			fb.Init();
			fb.EnableBwd();
			fb.precisionPx = 0.25;
			fb.seq = 101;

			const Params H_bg = MakeCornerHomography(fb.picture,
				1.8, -0.2,
				2.4,  0.3,
				5.6,  1.6,
				3.8, -1.0);
			const Params H_fg = MakeTranslation(-4.0, 0.8);
			const Params H_bgInv = Invert(H_bg);
			const Params H_fgInv = Invert(H_fg);

			auto isFg = [](double x, double y) { return std::fabs(x) <= 600.0 && y >= -140.0; };
			auto isBg = [&](double x, double y) { return !isFg(x, y); };

			Rng rng(0xB0A70001ull);
			for (int by = 0; by < fb.gridH; ++by)
			{
				for (int bx = 0; bx < fb.gridW; ++bx)
				{
					const int idx = by * fb.gridW + bx;
					double x = 0, y = 0;
					BlockCentre(bx, by, fb.blockSize, fb.picture, &x, &y);
					double dx = 0, dy = 0, bdx = 0, bdy = 0;
					if (isFg(x, y))
					{
						Displacement(H_fg, x, y, &dx, &dy);
						Displacement(H_fgInv, x, y, &bdx, &bdy);
					}
					else
					{
						Displacement(H_bg, x, y, &dx, &dy);
						Displacement(H_bgInv, x, y, &bdx, &bdy);
					}
					fb.fwdX[idx] = static_cast<float>(dx + rng.Normal(0.15));
					fb.fwdY[idx] = static_cast<float>(dy + rng.Normal(0.15));
					fb.fwdTrust[idx] = 1.0f;
					fb.bwdX[idx] = static_cast<float>(bdx + rng.Normal(0.15));
					fb.bwdY[idx] = static_cast<float>(bdy + rng.Normal(0.15));
					fb.bwdTrust[idx] = 1.0f;
				}
			}

			// In-test negative control: Similarity-capped baseline locks onto 40% flat foreground (proving hazard is real).
			{
				Config cfgNeg;
				cfgNeg.maxModel = ModelType::Similarity;
				Fitter fNeg(cfgNeg);
				const CameraMotion rNeg = fNeg.Fit(fb.Input());
				const double bgErrNeg = RegionP90Error(fb, rNeg.params, H_bg, isBg);
				const double fgErrNeg = RegionP90Error(fb, rNeg.params, H_fg, isFg);
				Require(fgErrNeg < 0.3 && bgErrNeg > 3.0 && rNeg.reason != Reason::Ambiguous,
					"BoatPhysics negative control: Similarity-capped baseline must lock onto 40% flat foreground");
			}

			// Full Fitter: recovers 60% perspective background as usable Homography (< 0.3 px).
			{
				Config cfg;
				Fitter fitter(cfg);
				const CameraMotion rec = fitter.Fit(fb.Input());
				const double bgErr = RegionP90Error(fb, rec.params, H_bg, isBg);
				Require(IsUsable(rec) && bgErr < 0.3 && rec.params.type == ModelType::Homography,
					Fmt("BoatPhysics: must recover 60% perspective background as Homography < 0.3 px", rec));
			}

			// Kish trust disagreement: 55% area at lower trust vs 45% area at higher trust must abstain as Ambiguous.
			{
				FieldBuf fbKish;
				fbKish.Init();
				fbKish.precisionPx = 0.25;
				fbKish.seq = 102;
				Rng rngK(0xB0A70002ull);
				const Params H_top = MakeTranslation(3.0, 0.0);
				const Params H_bot = MakeTranslation(-3.0, 0.5);
				for (int by = 0; by < fbKish.gridH; ++by)
				{
					for (int bx = 0; bx < fbKish.gridW; ++bx)
					{
						const int idx = by * fbKish.gridW + bx;
						double x = 0, y = 0, dx = 0, dy = 0;
						BlockCentre(bx, by, fbKish.blockSize, fbKish.picture, &x, &y);
						if (y < 0.08 * fbKish.picture.Height())
						{
							Displacement(H_top, x, y, &dx, &dy);
							fbKish.fwdTrust[idx] = 0.62f;
						}
						else
						{
							Displacement(H_bot, x, y, &dx, &dy);
							fbKish.fwdTrust[idx] = 1.0f;
						}
						fbKish.fwdX[idx] = static_cast<float>(dx + rngK.Normal(0.15));
						fbKish.fwdY[idx] = static_cast<float>(dy + rngK.Normal(0.15));
					}
				}
				Fitter fitter;
				const CameraMotion rec = fitter.Fit(fbKish.Input());
				Require(!IsUsable(rec) && rec.reason == Reason::Ambiguous,
					Fmt("BoatPhysics Kish trust disagreement must abstain as Ambiguous", rec));
				Require(fitter.LayerTrustDisagreed() > 0,
					"BoatPhysics Kish trust disagreement must increment LayerTrustDisagreed diagnostic counter");
			}
		}

		// Test 2: Genuine 60% flat rigid foreground vs 40% perspective background still wins cleanly.
		TEST_METHOD(BoatPhysicsGenuineMajorityForegroundPreserved)
		{
			using namespace CameraRdSynth;
			FieldBuf fb;
			fb.Init();
			fb.precisionPx = 0.25;
			fb.seq = 201;

			const Params H_flat = MakeTranslation(-4.0, 0.8);
			const Params H_persp = MakeCornerHomography(fb.picture,
				1.5, -0.3,
				2.5,  0.4,
				8.0,  2.5,
				4.5, -1.8);

			auto isFlat = [](double x, double y) { return std::fabs(x) <= 768.0 && y >= -270.0; };
			Rng rng(0xB0A70201ull);
			for (int by = 0; by < fb.gridH; ++by)
			{
				for (int bx = 0; bx < fb.gridW; ++bx)
				{
					const int idx = by * fb.gridW + bx;
					double x = 0, y = 0, dx = 0, dy = 0;
					BlockCentre(bx, by, fb.blockSize, fb.picture, &x, &y);
					Displacement(isFlat(x, y) ? H_flat : H_persp, x, y, &dx, &dy);
					fb.fwdX[idx] = static_cast<float>(dx + rng.Normal(0.15));
					fb.fwdY[idx] = static_cast<float>(dy + rng.Normal(0.15));
					fb.fwdTrust[idx] = 1.0f;
				}
			}

			Fitter fitter;
			const CameraMotion rec = fitter.Fit(fb.Input());
			const double flatErr = RegionP90Error(fb, rec.params, H_flat, isFlat);
			Require(IsUsable(rec) && flatErr < 0.3,
				Fmt("Genuine 60% flat rigid layer must win as usable < 0.3 px", rec));
		}

		// Test 3: Blurred crowd step (3a) and tight step (3b) cannot bend Affine; unconstrained Affine negative control proves hazard.
		TEST_METHOD(CrowdPhysicsBlurredStepAndTightStepNoAffineBend)
		{
			using namespace CameraRdSynth;
			const double prec = 0.25;
			const double absThr = 3.0 * prec;

			// 3a: Crowd in [1*absThr, 3*absThr]
			{
				FieldBuf fb;
				fb.Init();
				fb.precisionPx = prec;
				fb.seq = 301;
				const Params H_pan = MakeTranslation(4.0, 0.0);
				const double splitY = 0.05 * fb.picture.Height();
				auto isBg = [&](double, double y) { return y < splitY; };

				Rng rng(0xC00D0301ull);
				for (int by = 0; by < fb.gridH; ++by)
					for (int bx = 0; bx < fb.gridW; ++bx)
					{
						const int idx = by * fb.gridW + bx;
						double x = 0, y = 0;
						BlockCentre(bx, by, fb.blockSize, fb.picture, &x, &y);
						double dx = 4.0, dy = 0.0;
						if (y >= splitY)
						{
							dx += 1.8 * absThr + 0.25 * std::sin(2.0 * kPi * x / fb.picture.Width());
							dy += 0.25 * absThr * std::cos(2.0 * kPi * x / fb.picture.Width());
							fb.fwdX[idx] = static_cast<float>(dx + rng.Normal(0.18));
							fb.fwdY[idx] = static_cast<float>(dy + rng.Normal(0.18));
						}
						else
						{
							fb.fwdX[idx] = static_cast<float>(dx + rng.Normal(0.12));
							fb.fwdY[idx] = static_cast<float>(dy + rng.Normal(0.12));
						}
					}

				Fitter fitter;
				const CameraMotion rec = fitter.Fit(fb.Input());
				const double bgErr = RegionP90Error(fb, rec.params, H_pan, isBg);
				Require(IsUsable(rec) && rec.params.type <= ModelType::Similarity && bgErr < 0.25,
					Fmt("CrowdPhysics 3a: must stay Translation/Similarity, usable, bgP90 < 0.25 px", rec));
			}

			// 3b: Tight step at 1.45*absThr (with same-input unconstrained Affine negative control)
			{
				FieldBuf fb;
				fb.Init();
				fb.precisionPx = prec;
				fb.seq = 302;
				const Params H_pan = MakeTranslation(4.0, 0.0);
				const double splitY = 0.05 * fb.picture.Height();
				auto isBg = [&](double, double y) { return y < splitY; };

				Rng rng(0xC00D0302ull);
				std::vector<Sample> allS;
				allS.reserve(static_cast<size_t>(fb.gridW) * static_cast<size_t>(fb.gridH));
				for (int by = 0; by < fb.gridH; ++by)
					for (int bx = 0; bx < fb.gridW; ++bx)
					{
						const int idx = by * fb.gridW + bx;
						double x = 0, y = 0;
						BlockCentre(bx, by, fb.blockSize, fb.picture, &x, &y);
						double dx = 4.0, dy = 0.0;
						if (y >= splitY)
							dx += 1.45 * absThr;
						fb.fwdX[idx] = static_cast<float>(dx + rng.Normal(0.10));
						fb.fwdY[idx] = static_cast<float>(dy + rng.Normal(0.10));
						allS.push_back({ x, y, fb.fwdX[idx], fb.fwdY[idx], 1.0 });
					}

				Params naiveAff;
				Require(FitWeighted(ModelType::Affine, allS.data(), static_cast<int>(allS.size()),
					0.5 * std::hypot(fb.picture.Width(), fb.picture.Height()), naiveAff),
					"CrowdPhysics 3b negative control: unconstrained Affine fit succeeds");
				const double naiveBgErr = RegionP90Error(fb, naiveAff, H_pan, isBg);
				Require(naiveBgErr > 0.35,
					"CrowdPhysics 3b negative control: unconstrained Affine bends background > 0.35 px");

				Fitter fitter;
				const CameraMotion rec = fitter.Fit(fb.Input());
				const double bgErr = RegionP90Error(fb, rec.params, H_pan, isBg);
				Require(IsUsable(rec) && rec.params.type <= ModelType::Similarity && bgErr < 0.25,
					Fmt("CrowdPhysics 3b: tight step must reject Affine bend, stay <= Similarity, bgP90 < 0.25 px", rec));
				Require(fitter.BendStepRejected() > 0,
					"CrowdPhysics 3b: BendStepRejected counter must be > 0 when H_step guard rejects bend");
			}
		}

		// Test 4: Planar Homography anti-overfit (tos grainy quantized + sol 25% mover): BendStepRejected() == 0.
		TEST_METHOD(PlanarHomographyAntiOverfitTosAndSolPhysics)
		{
			using namespace CameraRdSynth;
			const Rect pic{ 0, 0, 1920, 1080 };
			const Params H_plane = MakeCornerHomography(pic,
				-3.5, -1.2,
				-1.0,  0.8,
				 4.2,  3.1,
				 0.5, -2.0);

			// 4a: Grainy quantized planar Homography (tos)
			{
				FieldBuf fb;
				fb.Init();
				fb.precisionPx = 0.25;
				fb.quantumPx = 0.25;
				fb.seq = 401;
				Rng rng(0x50170401ull);
				for (int by = 0; by < fb.gridH; ++by)
					for (int bx = 0; bx < fb.gridW; ++bx)
					{
						const int idx = by * fb.gridW + bx;
						double x = 0, y = 0, dx = 0, dy = 0;
						BlockCentre(bx, by, fb.blockSize, fb.picture, &x, &y);
						Displacement(H_plane, x, y, &dx, &dy);
						fb.fwdX[idx] = static_cast<float>(Quantize(dx + rng.Normal(0.35), fb.quantumPx));
						fb.fwdY[idx] = static_cast<float>(Quantize(dy + rng.Normal(0.35), fb.quantumPx));
					}
				Fitter fitter;
				const CameraMotion rec = fitter.Fit(fb.Input());
				const double cErr = CornerP90Error(rec.params, H_plane, fb.picture);
				Require(IsUsable(rec) && rec.params.type == ModelType::Homography && cErr < 0.4 && fitter.BendStepRejected() == 0,
					Fmt("PlanarHomography 4a (tos): must select Homography, cornerP90 < 0.4 px, BendStepRejected == 0", rec));
			}

			// 4b: Planar Homography + 25% centered mover (sol)
			{
				FieldBuf fb;
				fb.Init();
				fb.precisionPx = 0.25;
				fb.seq = 402;
				const Params H_mover = MakeTranslation(-7.0, 2.5);
				auto isMover = [](double x, double y) { return std::fabs(x) <= 480.0 && std::fabs(y) <= 270.0; };
				Rng rng(0x50170402ull);
				for (int by = 0; by < fb.gridH; ++by)
					for (int bx = 0; bx < fb.gridW; ++bx)
					{
						const int idx = by * fb.gridW + bx;
						double x = 0, y = 0, dx = 0, dy = 0;
						BlockCentre(bx, by, fb.blockSize, fb.picture, &x, &y);
						Displacement(isMover(x, y) ? H_mover : H_plane, x, y, &dx, &dy);
						fb.fwdX[idx] = static_cast<float>(dx + rng.Normal(0.18));
						fb.fwdY[idx] = static_cast<float>(dy + rng.Normal(0.18));
					}
				Fitter fitter;
				const CameraMotion rec = fitter.Fit(fb.Input());
				const double cErr = CornerP90Error(rec.params, H_plane, fb.picture);
				Require(IsUsable(rec) && rec.params.type == ModelType::Homography && cErr < 0.4 && fitter.BendStepRejected() == 0,
					Fmt("PlanarHomography 4b (sol): must select Homography, cornerP90 < 0.4 px, BendStepRejected == 0", rec));
			}
		}

		// Test 5: Core invariants (pan + heavy grain, zoom + rotation, 30% mover, 12% letterbox, quantized NVOF 0.25 px).
		TEST_METHOD(InvariantsPanZoomGrainLetterboxQuantized)
		{
			using namespace CameraRdSynth;

			// 5a: Pan + heavy grain
			{
				FieldBuf fb;
				fb.Init();
				fb.precisionPx = 0.25;
				fb.quantumPx = 0.25;
				fb.seq = 501;
				const Params gt = MakeTranslation(5.2, -2.1);
				Rng rng(0x1A750501ull);
				for (int by = 0; by < fb.gridH; ++by)
					for (int bx = 0; bx < fb.gridW; ++bx)
					{
						const int idx = by * fb.gridW + bx;
						fb.fwdX[idx] = static_cast<float>(5.2 + rng.Normal(0.45));
						fb.fwdY[idx] = static_cast<float>(-2.1 + rng.Normal(0.45));
					}
				Fitter fitter;
				const CameraMotion rec = fitter.Fit(fb.Input());
				Require(IsUsable(rec) && CornerP90Error(rec.params, gt, fb.picture) < 0.3,
					Fmt("Invariants 5a: pure pan + heavy grain usable < 0.3 px", rec));
			}

			// 5b: Zoom + rotation
			{
				FieldBuf fb;
				fb.Init();
				fb.precisionPx = 0.25;
				fb.seq = 502;
				const Params gt = MakeSimilarity(1.012, 0.010, 3.0, -1.5);
				Rng rng(0x1A750502ull);
				for (int by = 0; by < fb.gridH; ++by)
					for (int bx = 0; bx < fb.gridW; ++bx)
					{
						const int idx = by * fb.gridW + bx;
						double x = 0, y = 0, dx = 0, dy = 0;
						BlockCentre(bx, by, fb.blockSize, fb.picture, &x, &y);
						Displacement(gt, x, y, &dx, &dy);
						fb.fwdX[idx] = static_cast<float>(dx + rng.Normal(0.15));
						fb.fwdY[idx] = static_cast<float>(dy + rng.Normal(0.15));
					}
				Fitter fitter;
				const CameraMotion rec = fitter.Fit(fb.Input());
				Require(IsUsable(rec) && rec.params.type == ModelType::Similarity && CornerP90Error(rec.params, gt, fb.picture) < 0.3,
					Fmt("Invariants 5b: zoom + rotation selects Similarity < 0.3 px", rec));
			}

			// 5c: 30% centered mover
			{
				FieldBuf fb;
				fb.Init();
				fb.precisionPx = 0.25;
				fb.seq = 503;
				const Params gt = MakeTranslation(4.0, 1.0);
				const Params mv = MakeTranslation(-5.0, -2.5);
				auto isMover = [](double x, double y) { return std::fabs(x) <= 526.0 && std::fabs(y) <= 296.0; };
				Rng rng(0x1A750503ull);
				for (int by = 0; by < fb.gridH; ++by)
					for (int bx = 0; bx < fb.gridW; ++bx)
					{
						const int idx = by * fb.gridW + bx;
						double x = 0, y = 0, dx = 0, dy = 0;
						BlockCentre(bx, by, fb.blockSize, fb.picture, &x, &y);
						Displacement(isMover(x, y) ? mv : gt, x, y, &dx, &dy);
						fb.fwdX[idx] = static_cast<float>(dx + rng.Normal(0.15));
						fb.fwdY[idx] = static_cast<float>(dy + rng.Normal(0.15));
					}
				Fitter fitter;
				const CameraMotion rec = fitter.Fit(fb.Input());
				Require(IsUsable(rec) && CornerP90Error(rec.params, gt, fb.picture) < 0.3,
					Fmt("Invariants 5c: 30% centered mover usable < 0.3 px", rec));
			}

			// 5d: Letterbox 12% bars
			{
				FieldBuf fb;
				const Rect lbPic{ 0, 130, 1920, 950 };
				fb.Init(120, 68, 16.0, lbPic);
				fb.precisionPx = 0.25;
				fb.seq = 504;
				const Params gt = MakeSimilarity(1.008, -0.006, 2.5, 1.2);
				Rng rng(0x1A750504ull);
				for (int by = 0; by < fb.gridH; ++by)
					for (int bx = 0; bx < fb.gridW; ++bx)
					{
						const int idx = by * fb.gridW + bx;
						const double cy = (by + 0.5) * fb.blockSize;
						if (cy < lbPic.top || cy >= lbPic.bottom)
						{
							fb.fwdX[idx] = 0.0f;
							fb.fwdY[idx] = 0.0f;
							continue;
						}
						double x = 0, y = 0, dx = 0, dy = 0;
						BlockCentre(bx, by, fb.blockSize, fb.picture, &x, &y);
						Displacement(gt, x, y, &dx, &dy);
						fb.fwdX[idx] = static_cast<float>(dx + rng.Normal(0.15));
						fb.fwdY[idx] = static_cast<float>(dy + rng.Normal(0.15));
					}
				Fitter fitter;
				const CameraMotion rec = fitter.Fit(fb.Input());
				Require(IsUsable(rec) && CornerP90Error(rec.params, gt, fb.picture) < 0.3,
					Fmt("Invariants 5d: letterbox 12% bars usable < 0.3 px", rec));
			}

			// 5e: Quantized NVOF 0.25 px lattice
			{
				FieldBuf fb;
				fb.Init();
				fb.precisionPx = 0.25;
				fb.quantumPx = 0.25;
				fb.seq = 505;
				const Params gt = MakeTranslation(3.12, -1.37);
				Rng rng(0x1A750505ull);
				for (int by = 0; by < fb.gridH; ++by)
					for (int bx = 0; bx < fb.gridW; ++bx)
					{
						const int idx = by * fb.gridW + bx;
						fb.fwdX[idx] = static_cast<float>(Quantize(3.12 + rng.Normal(0.12), 0.25));
						fb.fwdY[idx] = static_cast<float>(Quantize(-1.37 + rng.Normal(0.12), 0.25));
					}
				Fitter fitter;
				const CameraMotion rec = fitter.Fit(fb.Input());
				Require(IsUsable(rec) && CornerP90Error(rec.params, gt, fb.picture) < 0.3,
					Fmt("Invariants 5e: quantized NVOF 0.25 px lattice usable < 0.3 px", rec));
			}
		}

		// Test 6: 4-axis step-bend geometry coverage (vertical 16:9, diagonal 45 deg, square 1080x1080,
		// earlyExit inherited Affine -> step bend, and 75% Homography + 25% edge mover anti-overfit).
		TEST_METHOD(StepBendVerticalDiagonalSquareEarlyExitAndEdgeMover)
		{
			using namespace CameraRdSynth;
			const double prec = 0.25;
			const double absThr = 3.0 * prec;

			// 6a: Vertical 16:9 step bend
			{
				FieldBuf fb;
				fb.Init();
				fb.precisionPx = prec;
				fb.seq = 601;
				const Params H_pan = MakeTranslation(4.0, 0.0);
				const double splitX = 0.05 * fb.picture.Width();
				auto isBg = [&](double x, double) { return x < splitX; };
				Rng rng(0x60010001ull);
				for (int by = 0; by < fb.gridH; ++by)
					for (int bx = 0; bx < fb.gridW; ++bx)
					{
						const int idx = by * fb.gridW + bx;
						double x = 0, y = 0;
						BlockCentre(bx, by, fb.blockSize, fb.picture, &x, &y);
						double dx = 4.0, dy = 0.0;
						if (x >= splitX)
							dx += 1.45 * absThr;
						fb.fwdX[idx] = static_cast<float>(dx + rng.Normal(0.10));
						fb.fwdY[idx] = static_cast<float>(dy + rng.Normal(0.10));
					}
				Fitter fitter;
				const CameraMotion rec = fitter.Fit(fb.Input());
				const double bgErr = RegionP90Error(fb, rec.params, H_pan, isBg);
				Require(IsUsable(rec) && rec.params.type <= ModelType::Similarity && bgErr < 0.25 && fitter.BendStepRejected() > 0,
					Fmt("StepBend 6a: vertical 16:9 step bend must be rejected", rec));
			}

			// 6b: Diagonal 45-deg step bend on 16:9
			{
				FieldBuf fb;
				fb.Init();
				fb.precisionPx = prec;
				fb.seq = 602;
				const Params H_pan = MakeTranslation(3.0, -1.0);
				const double offset = 75.0;
				auto isBg = [&](double x, double y) { return (x + y) < offset; };
				Rng rng(0x60010002ull);
				for (int by = 0; by < fb.gridH; ++by)
					for (int bx = 0; bx < fb.gridW; ++bx)
					{
						const int idx = by * fb.gridW + bx;
						double x = 0, y = 0;
						BlockCentre(bx, by, fb.blockSize, fb.picture, &x, &y);
						double dx = 3.0, dy = -1.0;
						if ((x + y) >= offset)
						{
							dx += 1.05 * absThr;
							dy += 1.05 * absThr;
						}
						fb.fwdX[idx] = static_cast<float>(dx + rng.Normal(0.10));
						fb.fwdY[idx] = static_cast<float>(dy + rng.Normal(0.10));
					}
				Fitter fitter;
				const CameraMotion rec = fitter.Fit(fb.Input());
				const double bgErr = RegionP90Error(fb, rec.params, H_pan, isBg);
				Require(IsUsable(rec) && rec.params.type <= ModelType::Similarity && bgErr < 0.25 && fitter.BendStepRejected() > 0,
					Fmt("StepBend 6b: diagonal 45deg step bend must be rejected", rec));
			}

			// 6c: Square 1080x1080 step bend
			{
				FieldBuf fb;
				fb.Init(68, 68, 16.0, { 0, 0, 1080, 1080 });
				fb.precisionPx = prec;
				fb.seq = 603;
				const Params H_pan = MakeTranslation(4.0, 0.0);
				const double splitY = 0.05 * fb.picture.Height();
				auto isBg = [&](double, double y) { return y < splitY; };
				Rng rng(0x60010003ull);
				for (int by = 0; by < fb.gridH; ++by)
					for (int bx = 0; bx < fb.gridW; ++bx)
					{
						const int idx = by * fb.gridW + bx;
						double x = 0, y = 0;
						BlockCentre(bx, by, fb.blockSize, fb.picture, &x, &y);
						double dx = 4.0, dy = 0.0;
						if (y >= splitY)
							dx += 1.45 * absThr;
						fb.fwdX[idx] = static_cast<float>(dx + rng.Normal(0.10));
						fb.fwdY[idx] = static_cast<float>(dy + rng.Normal(0.10));
					}
				Fitter fitter;
				const CameraMotion rec = fitter.Fit(fb.Input());
				const double bgErr = RegionP90Error(fb, rec.params, H_pan, isBg);
				Require(IsUsable(rec) && rec.params.type <= ModelType::Similarity && bgErr < 0.25 && fitter.BendStepRejected() > 0,
					Fmt("StepBend 6c: square 1080x1080 step bend must be rejected", rec));
			}

			// 6d: earlyExit inherited Affine suddenly sees a two-layer step bend on frame 2
			{
				FieldBuf fb1, fb2;
				fb1.Init();
				fb1.precisionPx = prec;
				fb1.seq = 604;
				Params H_aff = IdentityParams(ModelType::Affine);
				H_aff.h[1] = 1.5 * absThr / fb1.picture.Height();
				H_aff.h[2] = 4.0 + 0.65 * absThr;
				H_aff.h[5] = 0.0;
				Rng rng1(0x60010004ull);
				for (int by = 0; by < fb1.gridH; ++by)
					for (int bx = 0; bx < fb1.gridW; ++bx)
					{
						const int idx = by * fb1.gridW + bx;
						double x = 0, y = 0, dx = 0, dy = 0;
						BlockCentre(bx, by, fb1.blockSize, fb1.picture, &x, &y);
						Displacement(H_aff, x, y, &dx, &dy);
						fb1.fwdX[idx] = static_cast<float>(dx + rng1.Normal(0.08));
						fb1.fwdY[idx] = static_cast<float>(dy + rng1.Normal(0.08));
					}

				fb2.Init();
				fb2.precisionPx = prec;
				fb2.seq = 605;
				const Params H_pan = MakeTranslation(4.0, 0.0);
				const double splitY = 0.05 * fb2.picture.Height();
				auto isBg = [&](double, double y) { return y < splitY; };
				Rng rng2(0x60010005ull);
				for (int by = 0; by < fb2.gridH; ++by)
					for (int bx = 0; bx < fb2.gridW; ++bx)
					{
						const int idx = by * fb2.gridW + bx;
						double x = 0, y = 0;
						BlockCentre(bx, by, fb2.blockSize, fb2.picture, &x, &y);
						double dx = 4.0, dy = 0.0;
						if (y >= splitY)
							dx += 1.45 * absThr;
						fb2.fwdX[idx] = static_cast<float>(dx + rng2.Normal(0.10));
						fb2.fwdY[idx] = static_cast<float>(dy + rng2.Normal(0.10));
					}

				Fitter fitter;
				const CameraMotion r1 = fitter.Fit(fb1.Input());
				const CameraMotion r2 = fitter.Fit(fb2.Input());
				const double bgErr2 = RegionP90Error(fb2, r2.params, H_pan, isBg);
				Require(r1.params.type == ModelType::Affine && r2.hypotheses <= 2,
					Fmt("StepBend 6d: Frame 1 must establish Affine and Frame 2 must hit earlyExit (hyps <= 2)", r2));
				Require(IsUsable(r2) && r2.params.type <= ModelType::Similarity && bgErr2 < 0.25 && fitter.BendStepRejected() > 0,
					Fmt("StepBend 6d: earlyExit inherited Affine must be rejected on Frame 2 step bend", r2));
			}

			// 6e: Anti-overfit: 75% planar Homography + 25% left-edge rigid mover
			{
				FieldBuf fb;
				fb.Init();
				fb.precisionPx = prec;
				fb.seq = 606;
				const Params H_plane = MakeCornerHomography(fb.picture,
					-3.5, -1.2,
					-1.0,  0.8,
					 4.2,  3.1,
					 0.5, -2.0);
				const Params H_mover = MakeTranslation(-7.0, 2.5);
				const double edgeX = -0.25 * fb.picture.Width();
				Rng rng(0x60010006ull);
				for (int by = 0; by < fb.gridH; ++by)
					for (int bx = 0; bx < fb.gridW; ++bx)
					{
						const int idx = by * fb.gridW + bx;
						double x = 0, y = 0, dx = 0, dy = 0;
						BlockCentre(bx, by, fb.blockSize, fb.picture, &x, &y);
						Displacement(x < edgeX ? H_mover : H_plane, x, y, &dx, &dy);
						fb.fwdX[idx] = static_cast<float>(dx + rng.Normal(0.18));
						fb.fwdY[idx] = static_cast<float>(dy + rng.Normal(0.18));
					}
				Fitter fitter;
				const CameraMotion rec = fitter.Fit(fb.Input());
				const double cErr = CornerP90Error(rec.params, H_plane, fb.picture);
				Require(IsUsable(rec) && rec.params.type == ModelType::Homography && cErr < 0.4 && fitter.BendStepRejected() == 0,
					Fmt("StepBend 6e: 75% planar Homography + 25% edge mover must NOT be falsely rejected", rec));
			}
		}

		// Test 7: FullFinalRefine in-band crowd-drag protection (with same-input wide-band negative control).
		TEST_METHOD(FullFinalRefineInBandCrowdDragProtection)
		{
			using namespace CameraRdSynth;
			const double prec = 0.25;
			const double absThr = 3.0 * prec;
			FieldBuf fb;
			fb.Init();
			fb.precisionPx = prec;
			fb.seq = 701;
			const Params H_pan = MakeTranslation(4.0, 0.0);
			const double splitY = 0.05 * fb.picture.Height();
			auto isBg = [&](double, double y) { return y < splitY; };
			Rng rng(0x70010001ull);
			std::vector<Sample> wideBandSamples;
			wideBandSamples.reserve(static_cast<size_t>(fb.gridW) * static_cast<size_t>(fb.gridH));
			for (int by = 0; by < fb.gridH; ++by)
				for (int bx = 0; bx < fb.gridW; ++bx)
				{
					const int idx = by * fb.gridW + bx;
					double x = 0, y = 0;
					BlockCentre(bx, by, fb.blockSize, fb.picture, &x, &y);
					double dx = 4.0, dy = 0.0;
					if (y >= splitY)
					{
						dx += 1.25 * absThr + 0.15 * std::sin(2.0 * kPi * x / fb.picture.Width());
						dy += 0.15 * std::cos(2.0 * kPi * x / fb.picture.Width());
						fb.fwdX[idx] = static_cast<float>(dx + rng.Normal(0.12));
						fb.fwdY[idx] = static_cast<float>(dy + rng.Normal(0.12));
					}
					else
					{
						fb.fwdX[idx] = static_cast<float>(dx + rng.Normal(0.08));
						fb.fwdY[idx] = static_cast<float>(dy + rng.Normal(0.08));
					}
					if (std::hypot(fb.fwdX[idx] - 4.0, fb.fwdY[idx]) <= 3.0 * absThr)
						wideBandSamples.push_back({ x, y, fb.fwdX[idx], fb.fwdY[idx], 1.0 });
				}

			// In-test negative control: wide 3*absThr refine pulls Translation > 0.15 px away from true pan.
			Params wideEst;
			Require(FitWeighted(ModelType::Translation, wideBandSamples.data(), static_cast<int>(wideBandSamples.size()),
				0.5 * std::hypot(fb.picture.Width(), fb.picture.Height()), wideEst),
				"FullFinalRefine negative control: wide-band fit succeeds");
			const double wideDrag = RegionP90Error(fb, wideEst, H_pan, isBg);
			Require(wideDrag > 0.15, "FullFinalRefine negative control: wide 3*absThr refine must exhibit > 0.15 px crowd drag");

			// Protected FullFinalRefine=true (RefineInBand): cuts drag > 5x (< 0.03 px) while actually running final refine.
			fb.fullFinalRefine = true;
			Fitter fFull;
			const CameraMotion rFull = fFull.Fit(fb.Input());
			const double errFull = RegionP90Error(fb, rFull.params, H_pan, isBg);
			Require(rFull.finalRefineCells > 0 && IsUsable(rFull) && rFull.params.type <= ModelType::Similarity && errFull < 0.03,
				Fmt("FullFinalRefine 2C: in-band refine must resist 1.25*absThr crowd (bgP90 < 0.03 px)", rFull));
		}

		// Test 8: Overlap-zone theft protection (53/47 & 60/40 stationary majority vs tapering Homography).
		TEST_METHOD(OverlapZoneTheftProtectionStationaryMajority)
		{
			using namespace CameraRdSynth;
			const Params H_stat = MakeTranslation(0.0, 0.0);
			const Params H_statInv = Invert(H_stat);

			// 8a: 53% stationary right half vs 47% tapering left Homography -> never locks onto minority Homography.
			{
				FieldBuf fb;
				fb.Init();
				fb.EnableBwd();
				fb.precisionPx = 0.25;
				fb.seq = 801;
				const Params H_left = MakeCornerHomography(fb.picture,
					 4.6, -0.6,
					-3.8,  0.4,
					-3.6, -0.4,
					 5.2,  0.8);
				const Params H_leftInv = Invert(H_left);
				const double splitX = -0.03 * fb.picture.Width();
				auto isRight = [&](double x, double) { return x >= splitX; };

				Rng rng(0x80010001ull);
				for (int by = 0; by < fb.gridH; ++by)
					for (int bx = 0; bx < fb.gridW; ++bx)
					{
						const int idx = by * fb.gridW + bx;
						double x = 0, y = 0, dx = 0, dy = 0, bdx = 0, bdy = 0;
						BlockCentre(bx, by, fb.blockSize, fb.picture, &x, &y);
						if (isRight(x, y))
						{
							Displacement(H_stat, x, y, &dx, &dy);
							Displacement(H_statInv, x, y, &bdx, &bdy);
						}
						else
						{
							Displacement(H_left, x, y, &dx, &dy);
							Displacement(H_leftInv, x, y, &bdx, &bdy);
						}
						fb.fwdX[idx] = static_cast<float>(dx + rng.Normal(0.12));
						fb.fwdY[idx] = static_cast<float>(dy + rng.Normal(0.12));
						fb.bwdX[idx] = static_cast<float>(bdx + rng.Normal(0.12));
						fb.bwdY[idx] = static_cast<float>(bdy + rng.Normal(0.12));
					}
				Fitter fitter;
				const CameraMotion rec = fitter.Fit(fb.Input());
				const double rightErr = RegionP90Error(fb, rec.params, H_stat, isRight);
				Require(!IsUsable(rec) || rightErr < 0.3,
					Fmt("OverlapTheft 8a: 47% tapering Homography must never steal 53% stationary majority", rec));
			}

			// 8b: 60% stationary right half vs 40% tapering left Homography -> recovers clear stationary majority (< 0.25 px).
			{
				FieldBuf fb2;
				fb2.Init();
				fb2.EnableBwd();
				fb2.precisionPx = 0.25;
				fb2.seq = 802;
				const double splitX2 = -0.10 * fb2.picture.Width();
				const Params H_left2 = MakeCornerHomography(fb2.picture,
					 4.6, -0.6,
					-6.8,  0.6,
					-6.6, -0.6,
					 5.2,  0.8);
				const Params H_left2Inv = Invert(H_left2);
				auto isRight2 = [&](double x, double) { return x >= splitX2; };
				Rng rng2(0x80010002ull);
				for (int by = 0; by < fb2.gridH; ++by)
					for (int bx = 0; bx < fb2.gridW; ++bx)
					{
						const int idx = by * fb2.gridW + bx;
						double x = 0, y = 0, dx = 0, dy = 0, bdx = 0, bdy = 0;
						BlockCentre(bx, by, fb2.blockSize, fb2.picture, &x, &y);
						if (isRight2(x, y))
						{
							Displacement(H_stat, x, y, &dx, &dy);
							Displacement(H_statInv, x, y, &bdx, &bdy);
						}
						else
						{
							Displacement(H_left2, x, y, &dx, &dy);
							Displacement(H_left2Inv, x, y, &bdx, &bdy);
						}
						fb2.fwdX[idx] = static_cast<float>(dx + rng2.Normal(0.12));
						fb2.fwdY[idx] = static_cast<float>(dy + rng2.Normal(0.12));
						fb2.bwdX[idx] = static_cast<float>(bdx + rng2.Normal(0.12));
						fb2.bwdY[idx] = static_cast<float>(bdy + rng2.Normal(0.12));
					}
				Fitter fitter2;
				const CameraMotion rec2 = fitter2.Fit(fb2.Input());
				const double rightErr2 = RegionP90Error(fb2, rec2.params, H_stat, isRight2);
				Require(IsUsable(rec2) && rightErr2 < 0.25,
					Fmt("OverlapTheft 8b: 60% stationary majority must recover stationary (< 0.25 px)", rec2));
			}
		}

		// Test 9: Asymmetric lb Homography discovery (curved background + strongly nonlinear keystone in lb),
		// with Similarity-capped negative control proving flat 42% foreground wins la initially.
		TEST_METHOD(SymmetricLbHomographyDiscoveryInTwoLayerFit)
		{
			using namespace CameraRdSynth;
			const Params H_fg = MakeTranslation(-6.0, 1.5);
			const Params H_fgInv = Invert(H_fg);
			auto isFg = [](double x, double y) { return std::fabs(x) <= 614.0 && y >= -168.0; };
			auto isBg = [&](double x, double y) { return !isFg(x, y); };

			// 9a: 42% flat rigid foreground in la vs 58% curved perspective background in lb
			{
				FieldBuf fb;
				fb.Init();
				fb.EnableBwd();
				fb.precisionPx = 0.25;
				fb.seq = 901;
				const Params H_bg = MakeCornerHomography(fb.picture,
					 1.0, -1.5,
					 3.5,  1.8,
					11.5,  4.2,
					 5.0, -3.5);
				const Params H_bgInv = Invert(H_bg);
				fb.haveEngineGlobal = true;
				fb.engineGx = -6.0;
				fb.engineGy = 1.5;

				Rng rng(0x90010001ull);
				for (int by = 0; by < fb.gridH; ++by)
					for (int bx = 0; bx < fb.gridW; ++bx)
					{
						const int idx = by * fb.gridW + bx;
						double x = 0, y = 0, dx = 0, dy = 0, bdx = 0, bdy = 0;
						BlockCentre(bx, by, fb.blockSize, fb.picture, &x, &y);
						if (isFg(x, y))
						{
							Displacement(H_fg, x, y, &dx, &dy);
							Displacement(H_fgInv, x, y, &bdx, &bdy);
						}
						else
						{
							Displacement(H_bg, x, y, &dx, &dy);
							Displacement(H_bgInv, x, y, &bdx, &bdy);
						}
						fb.fwdX[idx] = static_cast<float>(dx + rng.Normal(0.15));
						fb.fwdY[idx] = static_cast<float>(dy + rng.Normal(0.15));
						fb.bwdX[idx] = static_cast<float>(bdx + rng.Normal(0.15));
						fb.bwdY[idx] = static_cast<float>(bdy + rng.Normal(0.15));
					}

				// Negative control: without Homography upgrade on lb, Similarity-capped fitter locks onto 42% flat foreground.
				{
					Config cfgNeg;
					cfgNeg.maxHypotheses = 2;
					cfgNeg.maxModel = ModelType::Similarity;
					Fitter fNeg(cfgNeg);
					const CameraMotion rNeg = fNeg.Fit(fb.Input());
					const double fgErrNeg = RegionP90Error(fb, rNeg.params, H_fg, isFg);
					const double bgErrNeg = RegionP90Error(fb, rNeg.params, H_bg, isBg);
					Require(fgErrNeg < 0.3 && bgErrNeg > 3.0,
						"SymmetricLb 9a negative control: Similarity-capped la locks onto 42% flat foreground");
				}

				Config cfg;
				cfg.maxHypotheses = 2;
				Fitter fitter(cfg);
				const CameraMotion rec = fitter.Fit(fb.Input());
				const double bgErr = RegionP90Error(fb, rec.params, H_bg, isBg);
				Require(IsUsable(rec) && rec.params.type == ModelType::Homography && bgErr < 0.3,
					Fmt("SymmetricLb 9a: must upgrade lb to 58% curved background Homography (< 0.3 px)", rec));
			}

			// 9b: Strongly nonlinear receding keystone Homography in lb
			{
				FieldBuf fb2;
				fb2.Init();
				fb2.EnableBwd();
				fb2.precisionPx = 0.25;
				fb2.seq = 902;
				const Params H_key = MakeCornerHomography(fb2.picture,
					 0.2, -0.2,
					 0.4,  0.2,
					11.0,  5.5,
					-6.5,  5.5);
				const Params H_keyInv = Invert(H_key);
				fb2.haveEngineGlobal = true;
				fb2.engineGx = -6.0;
				fb2.engineGy = 1.5;
				Rng rng2(0x90010002ull);
				for (int by = 0; by < fb2.gridH; ++by)
					for (int bx = 0; bx < fb2.gridW; ++bx)
					{
						const int idx = by * fb2.gridW + bx;
						double x = 0, y = 0, dx = 0, dy = 0, bdx = 0, bdy = 0;
						BlockCentre(bx, by, fb2.blockSize, fb2.picture, &x, &y);
						if (isFg(x, y))
						{
							Displacement(H_fg, x, y, &dx, &dy);
							Displacement(H_fgInv, x, y, &bdx, &bdy);
						}
						else
						{
							Displacement(H_key, x, y, &dx, &dy);
							Displacement(H_keyInv, x, y, &bdx, &bdy);
						}
						fb2.fwdX[idx] = static_cast<float>(dx + rng2.Normal(0.15));
						fb2.fwdY[idx] = static_cast<float>(dy + rng2.Normal(0.15));
						fb2.bwdX[idx] = static_cast<float>(bdx + rng2.Normal(0.15));
						fb2.bwdY[idx] = static_cast<float>(bdy + rng2.Normal(0.15));
					}
				Config cfg2;
				cfg2.maxHypotheses = 2;
				Fitter fitter2(cfg2);
				const CameraMotion rec2 = fitter2.Fit(fb2.Input());
				const double bgErr2 = RegionP90Error(fb2, rec2.params, H_key, isBg);
				Require(IsUsable(rec2) && rec2.params.type == ModelType::Homography && bgErr2 < 0.3,
					Fmt("SymmetricLb 9b: must recover strongly nonlinear keystone Homography in lb (< 0.3 px)", rec2));
			}
		}
	};

	TEST_CLASS(MarineRotation3DBoatPhysicsTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(MarineSkyAndDispersiveOceanWavePhysicsRecovers3DRotationAndRejects2DRoll)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(MarineSkyAndDispersiveOceanWavePhysicsRecovers3DRotationAndRejects2DRoll)
		{
			// PROD-09 / PROD-17 / TEST-02: Non-circular ground truth from exact 3D camera rotation K*R*K^-1
			// (PureRotationHomography) + 12-mode capillary-gravity dispersive wave spectrum (DispersiveWaveFlowPx).
			const int W = 1920, H = 1088, bs = 16;
			const int gw = W / bs, gh = H / bs;
			const Rect pic{ 0, 0, W, H };
			const double fTrue = 1600.0;
			const double diag = std::hypot(static_cast<double>(W), static_cast<double>(H));

			// 1. Direct FitRotation3DWeighted vs non-circular PureRotationHomography ground truth on upper-frame rigid sky:
			//    focal length fTrue = 1600 px differs from prior f0 = diag = 2206.9 px, proving Gauss-Newton log-focal
			//    convergence and Schur-complement Fisher conditioning >= 0.25.
			const double wxTrue = -0.008, wyTrue = 0.015, wzTrue = 0.012;
			const BoatPhysics::Mat3 Hgt = BoatPhysics::PureRotationHomography(wxTrue, wyTrue, wzTrue, fTrue, 0.0, 0.0);
			std::vector<Sample> skySamples;
			for (int by = 0; by < gh; ++by)
			{
				if ((by + 0.5) * bs > 560.0)
					continue;
				for (int bx = 0; bx < gw; ++bx)
				{
					Sample s;
					BlockCentre(bx, by, bs, pic, &s.x, &s.y);
					BoatPhysics::ApplyHomographyDelta(Hgt, s.x, s.y, s.dx, s.dy);
					s.w = 1.0;
					skySamples.push_back(s);
				}
			}
			Params fitted3D;
			double fisherCond3D = 0.0;
			Assert::IsTrue(FitRotation3DWeighted(skySamples.data(), static_cast<int>(skySamples.size()),
				diag, 0.25, static_cast<double>(W), static_cast<double>(H), fitted3D, &fisherCond3D));
			Assert::IsTrue(fisherCond3D >= 0.25, L"3D yaw/pitch/roll must satisfy Schur-complement Fisher conditioning >= 0.25");
			double maxSkyErr = 0.0;
			for (size_t i = 0; i < skySamples.size(); ++i)
			{
				double pdx = 0.0, pdy = 0.0;
				Displacement(fitted3D, skySamples[i].x, skySamples[i].y, &pdx, &pdy);
				maxSkyErr = (std::max)(maxSkyErr, std::hypot(pdx - skySamples[i].dx, pdy - skySamples[i].dy));
			}
			Assert::IsTrue(maxSkyErr < 0.05, L"FitRotation3DWeighted must match non-circular PureRotationHomography to < 0.05 px");

			// Negative control 1: pure 2D rotation (wx = wy = 0, wz = 1 deg) carries zero perspective quadratic signal,
			// so focal length u is unobservable and Schur-complement fisherCond MUST fall below 0.25 (preventing Rotation3D hijack).
			std::vector<Sample> pure2DRoll;
			const double th2d = BoatPhysics::kPi / 180.0;
			for (int by = 0; by < gh; by += 2)
			{
				for (int bx = 0; bx < gw; bx += 2)
				{
					Sample s;
					BlockCentre(bx, by, bs, pic, &s.x, &s.y);
					s.dx = (std::cos(th2d) - 1.0) * s.x - std::sin(th2d) * s.y;
					s.dy = std::sin(th2d) * s.x + (std::cos(th2d) - 1.0) * s.y;
					s.w = 1.0;
					pure2DRoll.push_back(s);
				}
			}
			Params fitted2D;
			double fisherCond2D = 1.0;
			Assert::IsTrue(FitRotation3DWeighted(pure2DRoll.data(), static_cast<int>(pure2DRoll.size()),
				diag, 0.25, static_cast<double>(W), static_cast<double>(H), fitted2D, &fisherCond2D));
			Assert::IsTrue(fisherCond2D < 0.25, L"Negative control: pure 2D roll has unobservable focal length (fisherCond < 0.25)");

			// 2. Full Fitter + multi-stride smooth water exclusion on marine horizon (rigid sky y <= 512 px [47.1% sky,
			//    leaving > H/3 surviving sky height after horizon-stencil bleed], dispersive ocean waves y > 512 px [52.9% ocean]).
			const double horizonY = 512.0, camHeightM = 2.5, dt = 1.0 / 24.0, swellBiasMps = 1.5;
			Config cfgWater;
			cfgWater.maxModel = ModelType::Homography;
			cfgWater.waterBlockExclude = true;
			cfgWater.dynTexture = false;
			Fitter fitterWater(cfgWater);

			Config cfgNoWater = cfgWater;
			cfgNoWater.waterBlockExclude = false;
			Fitter fitterNoWater(cfgNoWater);

			std::vector<float> fx(static_cast<size_t>(gw * gh)), fy(static_cast<size_t>(gw * gh)), tr(static_cast<size_t>(gw * gh), 1.0f);
			double lastSkyRmsWater = 999.0, lastSkyRmsNoWater = 0.0, maxWaterExcludedShare = 0.0;
			CameraMotion lastRec, lastNoWater;
			for (int frame = 1; frame <= 5; ++frame)
			{
				const double tSec = frame * dt;
				for (int by = 0; by < gh; ++by)
				{
					for (int bx = 0; bx < gw; ++bx)
					{
						double x = 0.0, y = 0.0, dx = 0.0, dy = 0.0;
						BlockCentre(bx, by, bs, pic, &x, &y);
						BoatPhysics::MarineHorizonFlowCenteredPx(
							x, y, pic, wxTrue, wyTrue, wzTrue, horizonY, fTrue, camHeightM, tSec, dt, swellBiasMps, dx, dy);
						const size_t idx = static_cast<size_t>(by * gw + bx);
						fx[idx] = static_cast<float>(dx);
						fy[idx] = static_cast<float>(dy);
					}
				}
				PairInput in;
				in.seq = static_cast<uint64_t>(frame);
				in.pairFrom = static_cast<uint64_t>(frame - 1);
				in.pairTo = static_cast<uint64_t>(frame);
				in.pairSeconds = dt;
				in.gridW = gw;
				in.gridH = gh;
				in.blockSize = bs;
				in.picture = pic;
				in.fwdX = fx.data();
				in.fwdY = fy.data();
				in.fwdTrust = tr.data();
				in.precisionPx = 0.25;

				lastRec = fitterWater.Fit(in);
				lastNoWater = fitterNoWater.Fit(in);
				maxWaterExcludedShare = (std::max)(maxWaterExcludedShare, lastRec.signals.waterExcludedShare);

				double sqSum = 0.0, sqSumNoWater = 0.0;
				int skyCount = 0;
				for (int by = 0; by < gh; ++by)
				{
					if ((by + 0.5) * bs > horizonY)
						continue;
					for (int bx = 0; bx < gw; ++bx)
					{
						double x = 0.0, y = 0.0, gdx = 0.0, gdy = 0.0, pdx = 0.0, pdy = 0.0, ndx = 0.0, ndy = 0.0;
						BlockCentre(bx, by, bs, pic, &x, &y);
						BoatPhysics::ApplyHomographyDelta(Hgt, x, y, gdx, gdy);
						Displacement(lastRec.params, x, y, &pdx, &pdy);
						Displacement(lastNoWater.params, x, y, &ndx, &ndy);
						const double e = std::hypot(pdx - gdx, pdy - gdy);
						const double en = std::hypot(ndx - gdx, ndy - gdy);
						sqSum += e * e;
						sqSumNoWater += en * en;
						++skyCount;
					}
				}
				lastSkyRmsWater = std::sqrt(sqSum / (std::max)(1, skyCount));
				lastSkyRmsNoWater = std::sqrt(sqSumNoWater / (std::max)(1, skyCount));
			}
			Require(CameraRdSynth::IsUsable(lastRec), Fmt("Marine horizon Rotation3D fit usable", lastRec));
			Assert::IsTrue(maxWaterExcludedShare >= 0.20,
				L"Multi-stride smooth curvature must exclude >= 20% dispersive ocean wave blocks");
			Assert::IsTrue(lastSkyRmsWater < 0.25,
				L"Marine horizon camera fit must recover rigid sky 3D rotation within 0.25 px RMS");
			Assert::AreEqual(0.0, lastNoWater.signals.waterExcludedShare, 0.0,
				L"Negative control (waterBlockExclude=false) must exclude 0% water blocks");
			Assert::IsTrue(!CameraRdSynth::IsUsable(lastNoWater) || (lastSkyRmsNoWater > 2.0 * lastSkyRmsWater && lastSkyRmsNoWater > 0.35),
				L"Negative control (waterBlockExclude=false) must either become unusable or suffer >2x sky RMS degradation (>0.35 px)");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Rotation3DAlgebraTemporalRateClampAndAheadFlowCycleTrust)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Rotation3DAlgebraTemporalRateClampAndAheadFlowCycleTrust)
		{
			const Rect pic{ 0, 0, 1920, 1088 };
			const Params r3d = ComposeRotation3D(-0.007, 0.013, 0.009, 1600.0);
			const Params pan = PanModel(6.0, -3.5);

			// 1. PROD-09: Invert(Rotation3D) & Compose(Rotation3D, Translation) preserve exact projective H without dropping h[6], h[7].
			const Params r3dInv = Invert(r3d);
			bool okId = false;
			const Params idCheck = Compose(r3d, r3dInv, &okId);
			Assert::IsTrue(okId);
			Assert::IsTrue(MaxCornerDifference(idCheck, IdentityParams(ModelType::Homography), pic) * 2206.9 < 1e-6);

			bool okComp = false;
			const Params comp = Compose(pan, r3d, &okComp);
			Assert::IsTrue(okComp);
			Assert::IsTrue(comp.type == ModelType::Homography,
				L"Compose(Translation, Rotation3D) must upgrade type to Homography so projective denominator is evaluated");
			// Verify composition point-by-point: (pan o r3d)(x) == pan(r3d(x)).
			double dx1 = 0.0, dy1 = 0.0, dx2 = 0.0, dy2 = 0.0, dxC = 0.0, dyC = 0.0;
			Displacement(r3d, 640.0, -360.0, &dx1, &dy1);
			Displacement(pan, 640.0 + dx1, -360.0 + dy1, &dx2, &dy2);
			Displacement(comp, 640.0, -360.0, &dxC, &dyC);
			Assert::AreEqual(dx1 + dx2, dxC, 1e-6);
			Assert::AreEqual(dy1 + dy2, dyC, 1e-6);

			// 2. PROD-09: FixedLagSmoother handles pure Rotation3D window AND mixed Rotation3D + Translation window without degenerating.
			{
				FixedLagSmoother pureSmoother(1);
				for (uint64_t seq = 1; seq <= 3; ++seq)
				{
					CameraMotion m;
					m.seq = seq;
					m.pairFrom = seq - 1;
					m.pairTo = seq;
					m.valid = true;
					m.reason = Reason::Ok;
					m.confidence = 0.9;
					m.pairSeconds = 1.0 / 24.0;
					m.picture = pic;
					m.params = r3d;
					pureSmoother.Push(m);
				}
				Params smPure;
				Assert::IsTrue(pureSmoother.Smoothed(2, smPure));
				Assert::IsTrue(smPure.type == ModelType::Rotation3D);
				Assert::IsTrue(MaxCornerDifference(smPure, r3d, pic) * 2206.9 < 0.05,
					L"Pure Rotation3D smoother window must preserve corner displacements within 0.05 px");

				FixedLagSmoother mixedSmoother(1);
				for (uint64_t seq = 1; seq <= 3; ++seq)
				{
					CameraMotion m;
					m.seq = seq;
					m.pairFrom = seq - 1;
					m.pairTo = seq;
					m.valid = true;
					m.reason = Reason::Ok;
					m.confidence = 0.9;
					m.pairSeconds = 1.0 / 24.0;
					m.picture = pic;
					m.params = (seq == 2) ? r3d : pan;
					mixedSmoother.Push(m);
				}
				Params smMixed;
				Assert::IsTrue(mixedSmoother.Smoothed(2, smMixed));
				Assert::IsTrue(smMixed.type == ModelType::Homography,
					L"Mixed Rotation3D + Translation window must solve 4-corner Homography rather than averaging linear coefficients");
			}

			// 3. PROD-09: TemporalFilter physical acceleration clamp (kRateLimit * m_env) prevents 60fps step blow-up.
			{
				TemporalFilter tf;
				const double dt60 = 1.0 / 60.0;
				SimilarityRates steady{};
				steady.tx = 100.0;
				for (int k = 0; k < 6; ++k)
					tf.Update(dt60, steady, nullptr);
				SimilarityRates reversal{};
				reversal.tx = -100.0;
				tf.Update(dt60, reversal, nullptr);
				SimilarityRates pred{};
				Assert::IsTrue(tf.Predict(dt60, pred));
				// Under the old (pi/2)/dt = 94.25x rate limit, predicted tx overshot past -250 px/s in a single 16.7ms step;
				// under physical kRateLimit = 4 s^-1, predicted tx stays bounded within [-150, +150] px/s.
				Assert::IsTrue(std::fabs(pred.tx) < 150.0,
					L"TemporalFilter acceleration clamp must stay physically bounded at 60 fps");
			}

			// 4. PROD-19: AheadToSourceGrid computes genuine forward-backward cycle-consistency bwdTrust instead of copying fwdTrust.
			{
				CameraLink::AheadCopy ac;
				ac.seq = 10;
				ac.pairFrom = 9;
				ac.pairTo = 10;
				ac.gridW = 16;
				ac.gridH = 16;
				ac.cellEnginePx = 8;
				ac.engineW = 128;
				ac.engineH = 128;
				ac.unitsPerEnginePx = 32.0;
				ac.enginePxToSource = 2.0;   // cellSourcePx = 16 px
				ac.trustToleranceEnginePx = 1.5f;
				const size_t cells = ac.Cells();
				// Uniform +1 cell (+8 engine px = +256 raw units) forward, -1 cell (-256 raw units) backward -> cycle-consistent!
				ac.forward.assign(cells * 2, 0);
				ac.backward.assign(cells * 2, 0);
				for (size_t i = 0; i < cells; ++i)
				{
					ac.forward[i * 2] = 256;
					ac.backward[i * 2] = -256;
				}
				// Corrupt cell (8, 8)'s backward vector to +512 (+16 engine px -> 24 engine px cycle error >> 2 * 1.5 px tolerance)!
				const size_t badIdx = 8u * 16u + 8u;
				ac.backward[badIdx * 2] = 512;
				ac.forwardCost.assign(cells, 10u);
				ac.trust.assign(cells, 0.9f);

				CameraLink::FieldCopy fc;
				Assert::IsTrue(CameraLink::AheadToSourceGrid(ac, 16, 16, fc));
				const size_t goodIdx = 8u * 16u + 4u;
				Assert::AreEqual(0.9f, fc.fwdTrust[goodIdx], 1e-5f);
				Assert::AreEqual(0.9f, fc.bwdTrust[goodIdx], 1e-5f, L"Cycle-consistent interior cell preserves full bwdTrust");
				Assert::AreEqual(0.9f, fc.fwdTrust[badIdx], 1e-5f, L"fwdTrust remains untouched");
				Assert::AreEqual(0.0f, fc.bwdTrust[badIdx], 1e-5f,
					L"Negative control: cycle-inconsistent backward vector must get bwdTrust == 0 instead of blind fwdTrust copy");
			}
		}

		// GAP-04 (Batch 3): BuildSyntheticModelBlocks populates CPU labels & dtRatio-scaled model vectors
		// on PostCutSeeded and FlashBridged even when cfg.cpuLabels == false, labelling in.next movers as Object
		// and excluding bars/textGuard as Overlay.
		BEGIN_TEST_METHOD_ATTRIBUTE(PostCutSeededAndFlashBridgedBuildSyntheticModelBlocksWithGpuLabelsOff)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(PostCutSeededAndFlashBridgedBuildSyntheticModelBlocksWithGpuLabelsOff)
		{
			GridSpec g;
			g.w = 60; g.h = 34; g.blockSize = 16.0;
			const Params pan = PanModel(10.0, -4.0);

			// Part A: PostCutSeeded with cfg.cpuLabels = false, dtRatio = 0.5, letterbox bars + textGuard + moving object.
			{
				Config cfg;
				cfg.cpuLabels = false;
				Fitter fitter(cfg);

				Field fPrev(g);
				fPrev.FromModel(pan);
				fPrev.AddBars(3, 3);
				Assert::IsTrue(fitter.Fit(fPrev.Input(kPairSeconds, 1)).valid, L"warmup frame 1 valid");

				Field fNext(g);
				fNext.FromModel(pan);
				fNext.AddBars(3, 3);
				fNext.AddTextTiles(10, 10, 4, 3, 19);
				fNext.AddObject(24, 14, 8, 6, -15.0, 8.0);
				const PairInput inNext = fNext.Input(kPairSeconds, 3);

				Field fCut(g);
				fCut.FromModel(PanModel(0.0, 0.0));
				fCut.AddBars(3, 3);
				fCut.AddTextTiles(10, 10, 4, 3, 19);
				PairInput inCut = fCut.Input(0.5 * kPairSeconds, 2);
				inCut.cut = true;
				inCut.next = &inNext;

				const CameraMotion rSeed = fitter.Fit(inCut);
				Require(rSeed.valid && rSeed.reason == Reason::PostCutSeeded && rSeed.seededFromNext,
					Fmt("PostCutSeeded with cpuLabels=false", rSeed));
				Assert::IsFalse(rSeed.labelsOnGpu, L"PostCutSeeded synthetic blocks must clear labelsOnGpu");
				Assert::IsTrue(rSeed.blocks != nullptr, L"PostCutSeeded must allocate synthetic BlockData");
				const size_t n = static_cast<size_t>(g.w) * static_cast<size_t>(g.h);
				Assert::AreEqual(n, rSeed.blocks->label.size(), L"synthetic BlockData carries full CPU label plane");
				Assert::AreEqual(n, rSeed.blocks->modelX.size());
				Assert::AreEqual(n, rSeed.blocks->excluded.size());

				// Active camera block: dtRatio = 0.5 scales pan (10, -4) -> (5, -2).
				const size_t camIdx = static_cast<size_t>(16) * g.w + 45;
				Assert::AreEqual(uint8_t(Label::Camera), rSeed.blocks->label[camIdx], L"active interior block is Camera");
				Assert::AreEqual(5.0f, rSeed.blocks->modelX[camIdx], 0.25f, L"dtRatio=0.5 scaled modelX");
				Assert::AreEqual(-2.0f, rSeed.blocks->modelY[camIdx], 0.25f, L"dtRatio=0.5 scaled modelY");

				// Moving object block in fNext (24..31, 14..19): BuildSyntheticModelBlocks labels it Label::Object from nextIn.
				const size_t objIdx = static_cast<size_t>(16) * g.w + 27;
				Assert::AreEqual(uint8_t(Label::Object), rSeed.blocks->label[objIdx],
					L"moving object in in.next must be labelled Label::Object on PostCutSeeded");

				// Top letterbox bar & textGuard blocks: excluded == 1, Label::Overlay.
				const size_t barIdx = static_cast<size_t>(1) * g.w + 30;
				const size_t tgIdx = static_cast<size_t>(11) * g.w + 11;
				Assert::AreEqual(uint8_t(1), rSeed.blocks->excluded[barIdx], L"letterbox bar excluded");
				Assert::AreEqual(uint8_t(Label::Overlay), rSeed.blocks->label[barIdx], L"letterbox bar labelled Overlay");
				Assert::AreEqual(uint8_t(1), rSeed.blocks->excluded[tgIdx], L"textGuard block excluded");
				Assert::AreEqual(uint8_t(Label::Overlay), rSeed.blocks->label[tgIdx], L"textGuard block labelled Overlay");
			}

			// Part B: FlashBridged with cfg.cpuLabels = false + corrupted +999 px flash optical flow.
			{
				Config cfg;
				cfg.cpuLabels = false;
				Fitter fitter(cfg);

				Field fPrev(g);
				fPrev.FromModel(pan);
				fPrev.AddBars(3, 3);
				Assert::IsTrue(fitter.Fit(fPrev.Input(kPairSeconds, 1)).valid, L"pre-flash frame 1 valid");

				Field fAfter(g);
				fAfter.FromModel(pan);
				fAfter.AddBars(3, 3);
				const PairInput inAfter = fAfter.Input(kPairSeconds, 3);

				Field fFlash(g);
				fFlash.FromModel(PanModel(999.0, 999.0));
				fFlash.AddBars(3, 3);
				fFlash.AddTextTiles(10, 10, 4, 3, 23);
				PairInput inFlash = fFlash.Input(kPairSeconds, 2);
				inFlash.flash = true;
				inFlash.next = &inAfter;

				const CameraMotion rFlash = fitter.Fit(inFlash);
				Require(rFlash.valid && rFlash.reason == Reason::FlashBridged && rFlash.bridged,
					Fmt("FlashBridged with cpuLabels=false", rFlash));
				Assert::IsFalse(rFlash.labelsOnGpu, L"FlashBridged synthetic blocks must clear labelsOnGpu");
				Assert::IsTrue(rFlash.blocks != nullptr);
				const size_t camIdx = static_cast<size_t>(16) * g.w + 45;
				Assert::AreEqual(uint8_t(Label::Camera), rFlash.blocks->label[camIdx], L"active block on FlashBridged is Camera");
				Assert::AreEqual(10.0f, rFlash.blocks->modelX[camIdx], 0.25f, L"bridged modelX ignores +999 px flash flow");
				Assert::AreEqual(-4.0f, rFlash.blocks->modelY[camIdx], 0.25f, L"bridged modelY ignores +999 px flash flow");
				const size_t barIdx = static_cast<size_t>(1) * g.w + 30;
				const size_t tgIdx = static_cast<size_t>(11) * g.w + 11;
				Assert::AreEqual(uint8_t(1), rFlash.blocks->excluded[barIdx]);
				Assert::AreEqual(uint8_t(Label::Overlay), rFlash.blocks->label[barIdx]);
				Assert::AreEqual(uint8_t(1), rFlash.blocks->excluded[tgIdx]);
				Assert::AreEqual(uint8_t(Label::Overlay), rFlash.blocks->label[tgIdx]);
			}
		}

		// GAP-16 (Batch 3): GlobalModelFit.cpp:2652 splitTy under maxModel == ModelType::Rotation3D (ordinal 2 < Similarity 3).
		// When a dominant centred foreground mover (>50% of grid, strictly inside the border ring) triggers exclusiveLayerSplit
		// over a 3D-tilting camera background, splitTy = ModelType::Translation cleanly separates the two layers and
		// maxModel > splitTy upgrades the border-supported camera layer to Rotation3D (whereas twoLayer=false rejects/mislocks
		// and maxModel=Translation misses perspective corners).
		BEGIN_TEST_METHOD_ATTRIBUTE(Rotation3DMaxModelTwoLayerSplitRecoversTiltOverDominantMoverWithControls)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Rotation3DMaxModelTwoLayerSplitRecoversTiltOverDominantMoverWithControls)
		{
			const Params truth = ComposeRotation3D(0.005, -0.007, 0.002, 1600.0);
			Field f(Grid4K());
			f.FromModel(truth, /*withBackward=*/true);
			// Dominant centred foreground mover (175x95 = 51.3% of 240x135 grid and 665/1296 sampled cells, strictly inside
			// border ring [30..209]x[17..117]) forces two-layer exclusiveLayerSplit with border-weighted scoreAmb ~= 0.473 >= 0.35.
			f.AddObject(30, 20, 175, 95, -20.0, 6.0);
			for (int y = 20; y < 20 + 95; ++y)
				for (int x = 30; x < 30 + 175; ++x)
				{
					f.bx[f.Index(x, y)] = 20.0f;
					f.by[f.Index(x, y)] = -6.0f;
				}
			f.AddNoise(0.05, 82);
			const PairInput in = f.Input(kPairSeconds, 5);

			Config cfgR3d;
			cfgR3d.twoLayer = true;
			cfgR3d.maxModel = ModelType::Rotation3D;
			Fitter fitR3d(cfgR3d);
			const CameraMotion rR3d = fitR3d.Fit(in);
			Require(rR3d.valid && ReasonUsable(rR3d.reason), Fmt("Rotation3D two-layer split fit", rR3d));
			Assert::AreEqual(int(ModelType::Rotation3D), int(rR3d.params.type),
				L"maxModel > splitTy must promote border-supported camera layer to Rotation3D");
			Assert::IsTrue((rR3d.layerFlags & 4) != 0 && rR3d.haveObjectLayer,
				L"exclusiveLayerSplit must identify camera as runner-up over dominant centred mover");
			const double errR3d = ModelError(rR3d, truth, f.picture);
			Require(errR3d < kTol, "Rotation3D split must recover true 3D tilt within kTol, err=" + std::to_string(errR3d));

			// Same-input negative control 1: twoLayer = false fails to recover the 3D tilt background.
			Config cfgNoTl = cfgR3d;
			cfgNoTl.twoLayer = false;
			Fitter fitNoTl(cfgNoTl);
			const CameraMotion rNoTl = fitNoTl.Fit(in);
			Require(!rNoTl.valid || !ReasonUsable(rNoTl.reason) || ModelError(rNoTl, truth, f.picture) > 5.0 * kTol,
				"negative control (twoLayer=false) must fail to recover background 3D tilt");

			// Same-input negative control 2: maxModel = ModelType::Translation cannot match 3D tilt perspective keystone.
			Config cfgTrans = cfgR3d;
			cfgTrans.maxModel = ModelType::Translation;
			Fitter fitTrans(cfgTrans);
			const CameraMotion rTrans = fitTrans.Fit(in);
			const double errTrans = ModelError(rTrans, truth, f.picture);
			Require(!rTrans.valid || !ReasonUsable(rTrans.reason) || errTrans > 3.0 * errR3d,
				"negative control (maxModel=Translation) cannot match 3D tilt keystone corners");
		}
	};
}
