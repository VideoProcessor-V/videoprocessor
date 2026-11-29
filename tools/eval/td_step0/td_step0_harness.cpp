// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// TD v2 Step 0 measurement harness (design: gemini-handoff reviews\2026-11-28_td-step0-harness-design.md).
// Standalone tool: links the production TD v2 headers UNCHANGED (TdV2ReferenceEngine, TdV2Chroma, TdV2FrameRole,
// TdV2StandIns, GrainSplit), so every engine arm is the production CPU reference engine. Built by build_harness.cmd
// (one translation unit, the v142 toolset and flags of the test project).
//
// Inputs: a key=value config written by run_harness.py from prep.py's labels (window, true peaks/refs) and frames.csv.
// Reads D:\testclips strictly read-only via an ffmpeg rawvideo pipe; writes only per-cell statistics (no pixels).
//
// Pass 1: the production blind frame-role detector (AlignedSharpnessA2e, as TdV2RealClipEvalTests) over the decoded
//         range -> blind peaks (+ the old harness's forced peak every kContractBackRefs frames).
// Pass 2: per frame, shared inputs once (grain split, motion to each needed reference), then every selected arm:
//         engine arms (production ProcessFrame with blind or TRUE references), oracle arms (c from the master),
//         and the per-cell LS oracle. Window frames are scored per 16x16 cell.
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <VP-V/modules/repair/grain_split/GrainSplit.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Chroma.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Config.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2FrameRole.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Metrics.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ReferenceEngine.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Settings.h>
#include <VP-V/modules/repair/temporal_detail/v2/tests/TdV2EvalCommon.h>
#include <VP-V/modules/repair/temporal_detail/v2/tests/TdV2EvalInputs.h>
#if defined(TD_HAS_OPT) && !defined(TD_HAS_FABLE)
#define TD_HAS_FABLE 1
#endif
#ifdef TD_HAS_OPT
// opt track r2/td-opt (ccef8c658+): one settings mapping, the camera-step adapter, the shared camera fitter
#include <VP-V/modules/control/config/VpvTdV2Settings.h>
#include <VP-V/modules/motion/estimation/global_model/GlobalModelFit.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2CameraStep.h>
#endif
#include <VP-V/modules/repair/temporal_detail/v2/TdV2StandIns.h>

// GPU mode (production TdV2GpuEngine / TdV2ChromaGpuEngine through libplacebo on D3D11)
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_4.h>
#include <libplacebo/d3d11.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ChromaGpu.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Gpu.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <numeric>
#include <set>
#include <sstream>
#include <string>
#include <vector>
#include <atomic>
#include <mutex>
#include <thread>

using namespace TdV2;

namespace
{
	using Clock = std::chrono::steady_clock;
	double Secs(Clock::time_point a) { return std::chrono::duration<double>(Clock::now() - a).count(); }

	// ------------------------------------------------------------------ config
	struct KeyValues
	{
		std::map<std::string, std::string> kv;
		bool Load(const std::string& path)
		{
			std::ifstream f(path);
			if (!f.good()) return false;
			std::string line;
			while (std::getline(f, line))
			{
				if (!line.empty() && line.back() == '\r') line.pop_back();
				if (line.empty() || line[0] == '#') continue;
				const size_t eq = line.find('=');
				if (eq == std::string::npos) continue;
				kv[line.substr(0, eq)] = line.substr(eq + 1);
			}
			return true;
		}
		std::string S(const std::string& k, const std::string& d = "") const { auto it = kv.find(k); return it == kv.end() ? d : it->second; }
		int I(const std::string& k, int d = 0) const { auto it = kv.find(k); return it == kv.end() ? d : std::atoi(it->second.c_str()); }
		double D(const std::string& k, double d = 0.0) const { auto it = kv.find(k); return it == kv.end() ? d : std::atof(it->second.c_str()); }
	};

	std::vector<std::string> Split(const std::string& s, char sep)
	{
		std::vector<std::string> out;
		std::stringstream ss(s);
		std::string t;
		while (std::getline(ss, t, sep)) if (!t.empty()) out.push_back(t);
		return out;
	}

	// a CSV row with its empty fields kept (frames.csv: AV1 rows have an empty qp column)
	std::vector<std::string> SplitCsvRow(const std::string& s)
	{
		std::vector<std::string> out;
		std::string t;
		for (char ch : s)
		{
			if (ch == ',') { out.push_back(t); t.clear(); }
			else if (ch != '\r' && ch != '\n') t.push_back(ch);
		}
		out.push_back(t);
		return out;
	}

	// ------------------------------------------------------------------ decoding (ffmpeg pipe, full frame, 10-bit)
	struct Raw10
	{
		std::vector<uint16_t> y, u, v;
	};

	class PipeDecoder
	{
	public:
		~PipeDecoder() { Close(); }
		bool Open(const std::string& ffmpeg, const std::string& path, bool av1, int w, int h)
		{
			w_ = w; h_ = h;
			const std::string dec = av1 ? " -c:v libaom-av1" : "";
			const std::string cmd = "\"\"" + ffmpeg + "\" -hide_banner -loglevel error -nostdin -threads 1" + dec + " -i \"" + path +
				"\" -map 0:v:0 -fps_mode passthrough -pix_fmt yuv420p10le -f rawvideo -\"";
			p_ = _popen(cmd.c_str(), "rb");
			return p_ != nullptr;
		}
		bool Next(Raw10& r)
		{
			if (p_ == nullptr) return false;
			const size_t ys = static_cast<size_t>(w_) * h_, cs = static_cast<size_t>(w_ / 2) * (h_ / 2);
			r.y.resize(ys); r.u.resize(cs); r.v.resize(cs);
			if (std::fread(r.y.data(), 2, ys, p_) != ys || std::fread(r.u.data(), 2, cs, p_) != cs || std::fread(r.v.data(), 2, cs, p_) != cs)
				return false;
			return true;
		}
		void Close() { if (p_ != nullptr) { _pclose(p_); p_ = nullptr; } }
	private:
		FILE* p_ = nullptr;
		int w_ = 0, h_ = 0;
	};

	TdV2Plane ToPlane(const std::vector<uint16_t>& v, int w, int h)
	{
		TdV2Plane p(w, h, 0.0);
		for (size_t i = 0; i < v.size(); ++i) p.v[i] = static_cast<double>(v[i] & 0x03FFu);
		return p;
	}

	// ------------------------------------------------------------------ harness motion (identical to TdV2RealClipEvalTests)
	// Block-motion stand-in: the ONE shared copy (v2/tests/TdV2EvalCommon.h, moved from TdV2RealClipEvalTests.cpp; DUP-4).
	inline CellMotionField EstimateFbMotion(const TdV2Plane& cur, const TdV2Plane& ref, int cellPx, int searchRangePx)
	{
		return TdV2::EvalCommon::EstimateForwardBackwardMotionField(cur, ref, cellPx, searchRangePx);
	}
	using TdV2::EvalCommon::SampleBilinearClamped;

	// ------------------------------------------------------------------ per-frame data
	struct FrameData
	{
		int idx = -1;
		TdV2Plane recvY, recvCb, recvCr, clean;
		std::vector<double> retGrain;     // per cell, as TdV2RealClipEvalTests
		std::vector<uint16_t> mY, mU, mV; // master (window frames only; empty otherwise)
		bool hasMaster = false;
	};

	std::vector<double> RetainedGrainVar(const GrainSplit::Split& sp, int w, int h, int cellPx)
	{
		const int cw = (w + cellPx - 1) / cellPx, ch = (h + cellPx - 1) / cellPx;
		std::vector<double> out(static_cast<size_t>(cw) * ch, 0.0);
		for (int cy = 0; cy < ch; ++cy)
			for (int cx = 0; cx < cw; ++cx)
			{
				const int gx = (std::min)(sp.bw - 1, MapCellToGrainGrid(cx, cellPx, sp.B));
				const int gy = (std::min)(sp.bh - 1, MapCellToGrainGrid(cy, cellPx, sp.B));
				double s = 0.0; size_t c = 0;
				for (int y = cy * cellPx; y < (std::min)(h, (cy + 1) * cellPx); ++y)
					for (int x = cx * cellPx; x < (std::min)(w, (cx + 1) * cellPx); ++x) { const double f = sp.f.at(x, y); s += f * f; ++c; }
				out[static_cast<size_t>(cy) * cw + cx] = sp.N[static_cast<size_t>(gy) * sp.bw + gx] * (c ? s / c : 0.0);
			}
		return out;
	}

	std::shared_ptr<FrameData> MakeFrame(int idx, const Raw10& r, int w, int h, int cellPx)
	{
		auto fd = std::make_shared<FrameData>();
		fd->idx = idx;
		fd->recvY = ToPlane(r.y, w, h);
		fd->recvCb = ToPlane(r.u, w / 2, h / 2);
		fd->recvCr = ToPlane(r.v, w / 2, h / 2);
		GrainSplit::Params gp = GrainSplit::DefaultParams();
		gp.sourceBits = 10;
		GrainSplit::Plane g(w, h);
		g.v = fd->recvY.v;
		const GrainSplit::Split sp = GrainSplit::Compute(g, 1.0, cellPx, gp);
		fd->clean = TdV2Plane(w, h);
		fd->clean.v = sp.clean.v;
		fd->retGrain = RetainedGrainVar(sp, w, h, cellPx);
		return fd;
	}

	// ------------------------------------------------------------------ oracle family
	struct OracleOpts
	{
		bool engineLike = true;  // pooled stats per cfg, motion/focus gates, kappa bound, Huber taper
		bool useSplit = true;    // fuse the grain-free layer (TD design) vs the full received picture
		double kappa = 3.0;
		// engine-like parts (used only when engineLike): which of the engine's structures the oracle keeps
		bool gate = true;   // camera-relative motion gate (speed ramps, FB occlusion, trajectory dilation)
		bool focus = true;  // focus guard (rack-focus veto)
		bool pool = true;   // per-band moment pooling radius of cfg
		bool huber = true;  // bilinear per-corner Huber weight upsample (else per-cell constant weights)
		bool bound = true;  // per-band + joint kappa * sqrt(U) bounds
		bool lmDefocus = false;                        // H band weight 0 on the true defocus cells (L + M only there)
		const std::vector<uint8_t>* defocusMask = nullptr; // per-cell true defocus label of the current frame (set per frame)
		// Band sweep (owner 11-28 late: "an L/M/H threshold that recovers most of the gain and protects grain"), oracle only:
		//   sigmaFine / sigmaBase = the M/H and L/M crossovers of the U2 split (0 = the U2 table, kSigmaFine 1.0 / kSigmaBase
		//   2.5), built with the U2 unit's own Taps / BlurTaps exactly as DecomposeActiveBands; bandMask = bands allowed
		//   (bit 0 L, 1 M, 2 H); hGrainK > 0 = H allowed only on cells whose grain-free H energy exceeds hGrainK x the
		//   cell's retained grain variance (the P10g stand-in the engine gets).
		double sigmaFine = 0.0;
		double sigmaBase = 0.0;
		int bandMask = 7;
		double hGrainK = 0.0;
		// +l4: the engine's Layer-4 output grain rule on the oracle output (TdGuardPort::Evaluate, the shared 0.98 RMS bar), with
		// the strict target = the RECEIVED fine band of each 16-px cell (the engine's !splitActive form) and a hard per-cell
		// add-back of frac x (H_in - H_out) on the U2 H band. Lead 3, 11-29: the faithful ceiling under the engine's own guard.
		bool l4 = false;
		// +eqSplit (TD lead 4, 11-29, design item 3): the per-cell, per-band weights are constrained EQUAL across the active references
		// (w = sum(c) / sum(C), clipped to [0, 1 / K]): the share of the ceiling that needs only the import AMOUNT, not which reference.
		bool eqSplit = false;
		// +lmDark<p> (TD lead 4, 11-29, band answer): H weight 0 on cells whose RECEIVED mean luma is below 64 + p% x 876 codes
		// (10-bit nominal range): L + M only in the dark, where the P10g stand-in under-reads grain (bs3 / bs6). 0 = off.
		double lmDarkPct = 0.0;
		// +blindC (TD lead 4, 11-29, design item 3): c from the RECEIVED statistics only (three-cornered hat: c_i = mean over the
		// other active references j of E[d_i d_j] = the current frame's own error variance when errors are independent, >= 0),
		// no master. With +eqSplit it is a blind import-AMOUNT estimator. Same cells, folds and solver as the oracle.
		bool blindC = false;
		// +wc<n> (TD lead 5, 11-29, ceiling robustness c): the oracle's WEIGHT cells are n x n px (4 / 8 / 16) instead of the
		// 16-px motion cells; the warp keeps the 16-px vectors. 0 = 16. ORP_none (unstructured) only.
		int wCellPx = 0;
		// +pool3 / +loco (TD lead 6, 11-29, fitting-optimism check of the master-informed weights): the per-cell statistics of
		// the solve are pooled over the 3 x 3 cells around the cell (+pool3, centre included) or over its 8 neighbours only
		// (+loco, leave-one-cell-out: the cell's own pixels never enter its own weights). The 2 x 2-block folds already
		// cross-fit the H band, but L / M are spatially correlated across folds; +loco vs +pool3 is the optimism, ORP_none vs
		// +pool3 the locality. With engineLike the radius is max(the engine's band radius, 1).
		int ringR = 0;
		bool loco = false;
		// +kb<L><M><H> (TD lead 6, 11-29, owner hypothesis "L / M are safer at K 2 than H"): per-band reference count = the FIRST
		// k references of the arm's set on that band (0 = band off; e.g. kb221 = K2 on L / M, K1 on H; kb220 = H off). -1 = all.
		int bandK[3] = { -1, -1, -1 };
		// TD-GA (coder GA, 11-29, design item 1): motion-gate relaxation on BLIND alignment evidence (engine-like oracle only).
		// Per reference k, cell, band b the engine gate g is lifted toward its reliability-only value gRel (confidence x F/B ramp:
		// what the gate is at zero camera-relative speed) by an evidence weight e in [0, 1]:  g' = g + (gRel - g) x e.
		//   +grF<p>  : e_F = 1 - Smoothstep(p / 2, p, fbErrorPx)              (forward/backward consistency of the cell's vector)
		//   +grR<k>  : e_R = 1 - Smoothstep(k, 2 k, C_kk,b / N_b)             (own-cell band residual of the warped reference vs
		//              N_b = the frame-level noise floor of that reference and band: the median own-cell C_kk,b over the cells the
		//              engine gate passes fully (g >= 0.99) - the residual an ALIGNED pair shows on this frame; blind, no master)
		//   both     : e = e_F x e_R (+grF<p>+grR<k>);  +grOr: e = max(e_F, e_R).   +grBand<mask>: relax only bands in mask (bit 0 L).
		double grFbPx = 0.0;
		double grResK = 0.0;
		bool grAbsOnly = false; // +grRa<k>: absolute floor N_b only (bin1 form); +grR<k> (bin2+): max(N_b, m_b x E_x,cell)
		bool grOr = false;
		int grBandMask = 7;
		// +calC<file> (TD-GA, design item 3): c = r_hat x C_kk (pooled, per fold) instead of the master's c; r_hat from a calibrated
		// map of BLIND statistics only (CalModel below; fitted on another clip by tools\eval\td_step0\ga_calib.py).
		int calModel = -1;
		// +fdump: per cell / band / reference feature rows (blind statistics + the oracle c) for the calibration fit (no pixels).
		std::FILE* fdump = nullptr;
		bool CustomSplit() const { return sigmaFine > 0.0 || sigmaBase > 0.0; }
	};

	// ------------------------------------------------------------------ TD-GA calibrated import amount (design item 3)
	// Blind features of one (cell, band, reference k) from the POOLED statistics the solve uses (both folds; no master):
	//   C_kk, the partner's C_jj and C_kj (partner = the active reference most correlated with k; none with one reference),
	//   E_x / E_k = band energies of the current clean band and of the warped reference over the same pixels, G = the cell's
	//   retained grain variance (the P10g stand-in), the camera-relative speed per frame and the F/B error of k's vector.
	// The SAME function feeds the dump (+fdump, fitted offline by ga_calib.py) and the calibrated arm (+calC): bit-identical features.
	constexpr int kGaNumFeat = 11;
	inline std::array<double, kGaNumFeat> GaFeatures(double ckk, double cjj, double ckj, bool partner, double ex, double ek, double g,
	                                                 double speed, double fb)
	{
		const double eps = 1e-2;
		const double kk = (std::max)(0.0, ckk) + eps, jj = (std::max)(0.0, cjj) + eps;
		std::array<double, kGaNumFeat> f{};
		f[0] = 1.0;
		f[1] = std::log(kk / ((std::max)(0.0, ex) + eps));                   // normalised residual (1 - NCC-like)
		f[2] = partner ? ckj / std::sqrt(kk * jj) : 0.0;                      // partner correlation (three-cornered hat sign)
		f[3] = partner ? std::log(jj / kk) : 0.0;                             // partner residual relative to k's
		f[4] = std::log(((std::max)(0.0, g) + eps) / kk);                     // grain relative to the residual
		f[5] = std::log(((std::max)(0.0, ek) + eps) / ((std::max)(0.0, ex) + eps)); // reference sharper than the current frame?
		f[6] = partner ? 1.0 : 0.0;
		f[7] = partner ? (std::max)(0.0, ckj) / kk : 0.0;                     // A1-implied weight C_kj+ / C_kk
		f[8] = (std::min)(4.0, (std::max)(0.0, speed));
		f[9] = (std::min)(2.0, (std::max)(0.0, fb));
		f[10] = std::log(kk);                                                 // absolute residual level
		return f;
	}
	// Single-index monotone map per band: idx = beta . f, r = piecewise-linear isotonic table (knots ascending), clipped to [0, 1].
	struct GaCalModel
	{
		std::string path;
		std::array<std::array<double, kGaNumFeat>, 3> beta{};
		std::array<std::vector<double>, 3> kx, ky;
		bool Load(const std::string& p)
		{
			path = p;
			std::ifstream f(p);
			if (!f) return false;
			for (int b = 0; b < 3; ++b)
			{
				int band = -1, nf = 0, nk = 0;
				if (!(f >> band >> nf) || band != b || nf != kGaNumFeat) return false;
				for (int i = 0; i < nf; ++i) if (!(f >> beta[b][i])) return false;
				if (!(f >> nk) || nk < 2) return false;
				kx[b].resize(nk); ky[b].resize(nk);
				for (int i = 0; i < nk; ++i) if (!(f >> kx[b][i])) return false;
				for (int i = 0; i < nk; ++i) if (!(f >> ky[b][i])) return false;
			}
			return true;
		}
		double R(int b, const std::array<double, kGaNumFeat>& fe) const
		{
			double idx = 0.0;
			for (int i = 0; i < kGaNumFeat; ++i) idx += beta[b][i] * fe[i];
			const auto& x = kx[b]; const auto& y = ky[b];
			double r;
			if (!std::isfinite(idx)) r = 0.0;
			else if (idx <= x.front()) r = y.front();
			else if (idx >= x.back()) r = y.back();
			else
			{
				const size_t j = static_cast<size_t>(std::upper_bound(x.begin(), x.end(), idx) - x.begin());
				const double t = (idx - x[j - 1]) / (std::max)(1e-12, x[j] - x[j - 1]);
				r = y[j - 1] + t * (y[j] - y[j - 1]);
			}
			return (std::min)(1.0, (std::max)(0.0, r));
		}
	};
	std::vector<GaCalModel> g_gaCal;
	std::string g_gaCalDir = "D:\\codex\\reviews-scratch\\r2-td-gate\\cal"; // overridden by the run config key cal_dir
	std::mutex g_gaDumpMu;

	// The U2 L / M / H split with explicit crossovers (the same Taps(sigma, 3.0, true, 0), Replicate edges and band
	// algebra as DecomposeActiveBands on the full active rect; D3 is not built: the band-sweep oracles are ungated).
	ThreeBandPlanes DecomposeBandsSigma(const TdV2Plane& p, double sigmaFine, double sigmaBase)
	{
		const double sF = sigmaFine > 0.0 ? sigmaFine : VpUnit::BandFromBase::kSigmaFine;
		const double sB = sigmaBase > 0.0 ? sigmaBase : VpUnit::BandFromBase::kSigmaBase;
		ThreeBandPlanes out;
		out.L = TdV2Plane(p.w, p.h, 0.0); out.M = TdV2Plane(p.w, p.h, 0.0); out.H = TdV2Plane(p.w, p.h, 0.0); out.D3 = TdV2Plane(p.w, p.h, 0.0);
		const auto tF = VpUnit::BandFromBase::Taps<double>(sF, 3.0, true, 0.0);
		const auto tB = VpUnit::BandFromBase::Taps<double>(sB, 3.0, true, 0.0);
		std::vector<double> gF, gB;
		VpUnit::BandFromBase::BlurTaps(p.v, gF, p.w, p.h, tF, VpUnit::BandFromBase::EdgeMode::Replicate);
		VpUnit::BandFromBase::BlurTaps(p.v, gB, p.w, p.h, tB, VpUnit::BandFromBase::EdgeMode::Replicate);
		for (size_t i = 0; i < p.v.size(); ++i)
		{
			out.L.v[i] = gB[i];
			out.M.v[i] = gF[i] - gB[i];
			out.H.v[i] = p.v[i] - gF[i];
		}
		return out;
	}

	const TdV2Plane& BandOf(const ThreeBandPlanes& b, int i) { return i == 0 ? b.L : (i == 1 ? b.M : b.H); }

	struct RefIn
	{
		const FrameData* fd = nullptr;
		const CellMotionField* mf = nullptr;
		// TD lead 5 (11-29): the warp cache is keyed by (t, reference, kind); a reference warped with a DIFFERENT field (the U14
		// composed field of +rsCarry*) must not share the direct-field entry: fieldTag 1 = composed (cache kind + 16).
		int fieldTag = 0;
	};

	// Per-frame cache shared by the oracle arms (several arms use the same references): warped references with their
	// band split, and band splits of the current / master planes. Thread-safe; each entry is computed exactly once.
	struct WarpOut
	{
		TdV2Plane warped;
		std::vector<uint8_t> valid;
		ThreeBandPlanes bands;
	};
	class SharedCache
	{
	public:
		// kind: 0 = clean luma, 1 = received luma, 2 = Cb (half vectors), 3 = Cr (half vectors); +8 = smooth warp vectors
		std::shared_ptr<const WarpOut> Warp(int t, int r, int kind, const std::function<void(WarpOut&)>& make)
		{
			std::shared_ptr<Slot<WarpOut>> sl;
			{
				std::lock_guard<std::mutex> lk(mu_);
				auto& e = warps_[std::make_tuple(t, r, kind)];
				if (!e) e = std::make_shared<Slot<WarpOut>>();
				sl = e;
			}
			std::call_once(sl->once, [&]() { auto v = std::make_shared<WarpOut>(); make(*v); sl->v = v; });
			return sl->v;
		}
		// kind: 0 = clean, 1 = received Y, 2 = master Y, 3 = recv Cb, 4 = recv Cr, 5 = master Cb, 6 = master Cr
		std::shared_ptr<const ThreeBandPlanes> Bands(int t, int kind, const TdV2Plane& plane)
		{
			std::shared_ptr<Slot<ThreeBandPlanes>> sl;
			{
				std::lock_guard<std::mutex> lk(mu_);
				auto& e = bands_[std::make_pair(t, kind)];
				if (!e) e = std::make_shared<Slot<ThreeBandPlanes>>();
				sl = e;
			}
			std::call_once(sl->once, [&]()
			{
				sl->v = std::make_shared<ThreeBandPlanes>(DecomposeActiveBands(plane, ActiveRect::Full(plane.w, plane.h), nullptr));
			});
			return sl->v;
		}
		void Clear()
		{
			std::lock_guard<std::mutex> lk(mu_);
			warps_.clear();
			bands_.clear();
		}
	private:
		template <class T> struct Slot { std::once_flag once; std::shared_ptr<T> v; };
		std::mutex mu_;
		std::map<std::tuple<int, int, int>, std::shared_ptr<Slot<WarpOut>>> warps_;
		std::map<std::pair<int, int>, std::shared_ptr<Slot<ThreeBandPlanes>>> bands_;
	};

	std::shared_ptr<const WarpOut> CachedLumaWarp(SharedCache& cache, const Config& cfg, const FrameData& cur, const RefIn& ri, bool clean)
	{
		const int cellPx = kCanonicalBlockPx;
		const int cw = (cur.recvY.w + cellPx - 1) / cellPx, ch = (cur.recvY.h + cellPx - 1) / cellPx;
		return cache.Warp(cur.idx, ri.fd->idx, (clean ? 0 : 1) + (cfg.enableSmoothWarpVectors ? 8 : 0) + 16 * ri.fieldTag, [&](WarpOut& o)
		{
			const ActiveRect active = ActiveRect::Full(cur.recvY.w, cur.recvY.h);
			WarpCleanReference(clean ? ri.fd->clean : ri.fd->recvY, clean ? cur.clean : cur.recvY, active, ri.mf->vx, ri.mf->vy, cw, ch, cellPx,
			                   o.warped, o.valid, nullptr, &ri.mf->valid, &ri.mf->cls, nullptr, nullptr, cfg.enableSmoothWarpVectors);
			o.bands = DecomposeActiveBands(o.warped, active, nullptr);
		});
	}

	// Convex per-band fusion with c from the master, 2-fold checkerboard cross-validated (fit on one half of each
	// cell's pixels, apply on the other). Target per band = band(Y) - band(T) (includes the own-grain cross term).
	TdV2Plane RunOracleConvex(const Config& cfg, const OracleOpts& o, const FrameData& cur, const TdV2Plane& masterY,
	                          const std::vector<RefIn>& refsIn, SharedCache& cache)
	{
		const int w = cur.recvY.w, h = cur.recvY.h;
		const int cellPx = (o.wCellPx > 0 && !o.engineLike) ? o.wCellPx : kCanonicalBlockPx; // weight cells (+wc<n>)
		const int cw = (w + cellPx - 1) / cellPx, ch = (h + cellPx - 1) / cellPx;
		const int mcw = (w + kCanonicalBlockPx - 1) / kCanonicalBlockPx, mch = (h + kCanonicalBlockPx - 1) / kCanonicalBlockPx; // motion cells
		const size_t nCells = static_cast<size_t>(cw) * ch;
		const ActiveRect active = ActiveRect::Full(w, h);
		const TdV2Plane& X = o.useSplit ? cur.clean : cur.recvY;
		const bool custom = o.CustomSplit();
		struct R
		{
			std::shared_ptr<const WarpOut> keep;
			std::shared_ptr<const ThreeBandPlanes> own; // band-sweep split of the warped reference (else the cached U2 split)
			const ThreeBandPlanes& bands;
			const std::vector<uint8_t>& valid;
			MotionGateResult gate;
			R(std::shared_ptr<const WarpOut> k, std::shared_ptr<const ThreeBandPlanes> ob, MotionGateResult g)
				: keep(std::move(k)), own(std::move(ob)), bands(own ? *own : keep->bands), valid(keep->valid), gate(std::move(g)) {}
		};
		std::vector<R> refs;
		for (const RefIn& ri : refsIn)
		{
			if (ri.fd == nullptr || ri.mf == nullptr || !ri.mf->IsWellFormed(mcw, mch)) continue;
			// the engine's gate call with the engine's arguments: frame span |t - ref| (speed per frame), no fast-object mask
			// (none supplied to the engine either), the arm's trajectory-dilation switch, canonical cells
			const int span = std::abs(cur.idx - ri.fd->idx);
			auto wk = CachedLumaWarp(cache, cfg, cur, ri, o.useSplit);
			std::shared_ptr<const ThreeBandPlanes> ob;
			if (custom) ob = std::make_shared<ThreeBandPlanes>(DecomposeBandsSigma(wk->warped, o.sigmaFine, o.sigmaBase));
			refs.emplace_back(std::move(wk), std::move(ob),
			                  o.engineLike ? EvaluateCameraRelativeMotionGate(*ri.mf, nullptr, cfg.enableHardFbOcclusionGate, span, nullptr,
			                                                                  cfg.enableTrajectoryMotionDilation, cellPx)
			                               : MotionGateResult{});
		}
		const int K = static_cast<int>(refs.size());
		if (K == 0) return cur.recvY;
		(void)X;
		// TD-GA: per reference, per motion cell: the reliability-only gate (zero-speed value), the F/B error and the speed per frame
		const bool gaRelax = o.engineLike && o.gate && (o.grFbPx > 0.0 || o.grResK > 0.0);
		const bool gaFeat = o.engineLike && (o.fdump != nullptr || o.calModel >= 0);
		std::vector<std::vector<double>> gaRel, gaFb, gaSpd;
		if (gaRelax || gaFeat)
		{
			int kk = 0;
			for (const RefIn& ri : refsIn)
			{
				if (ri.fd == nullptr || ri.mf == nullptr || !ri.mf->IsWellFormed(mcw, mch)) continue;
				const CellMotionField& mf = *ri.mf;
				const size_t nm = static_cast<size_t>(mcw) * mch;
				const double invSpan = 1.0 / static_cast<double>(NormalizeFrameSpan(std::abs(cur.idx - ri.fd->idx)));
				gaRel.emplace_back(nm, 0.0); gaFb.emplace_back(nm, 0.0); gaSpd.emplace_back(nm, 0.0);
				for (size_t i = 0; i < nm; ++i)
				{
					const double fb = mf.fbErrorPx.empty() ? 0.0 : mf.fbErrorPx[i];
					const double conf = mf.confidence.empty() ? 1.0 : RampMath::Clamp01(mf.confidence[i]);
					const double fbG = cfg.enableHardFbOcclusionGate ? 1.0 - RampMath::Smoothstep(kStillObjectSpeedPx, kHardFbOcclusionPx, fb) : 1.0;
					const bool ok = mf.valid[i] && std::isfinite(fb) && std::isfinite(conf) && mf.cls[i] != RegionMotionClass::Overlay;
					gaRel[kk][i] = ok ? conf * fbG : 0.0;
					gaFb[kk][i] = std::isfinite(fb) ? fb : 1e9;
					gaSpd[kk][i] = std::hypot(mf.vx[i] - mf.camVx[i], mf.vy[i] - mf.camVy[i]) * invSpan;
				}
				++kk;
			}
		}
		const GaCalModel* gaCal = (o.calModel >= 0 && o.calModel < static_cast<int>(g_gaCal.size())) ? &g_gaCal[o.calModel] : nullptr;
		std::vector<float> gaRows;
		const auto xBp = custom ? std::make_shared<const ThreeBandPlanes>(DecomposeBandsSigma(o.useSplit ? cur.clean : cur.recvY, o.sigmaFine, o.sigmaBase))
		                        : cache.Bands(cur.idx, o.useSplit ? 0 : 1, o.useSplit ? cur.clean : cur.recvY);
		const auto yBp = custom ? std::make_shared<const ThreeBandPlanes>(DecomposeBandsSigma(cur.recvY, o.sigmaFine, o.sigmaBase)) : cache.Bands(cur.idx, 1, cur.recvY);
		const auto tBp = custom ? std::make_shared<const ThreeBandPlanes>(DecomposeBandsSigma(masterY, o.sigmaFine, o.sigmaBase)) : cache.Bands(cur.idx, 2, masterY);
		const ThreeBandPlanes& xB = *xBp;
		const ThreeBandPlanes& yB = *yBp;
		const ThreeBandPlanes& tB = *tBp;
		std::vector<FocusCellInfo> focus;
		if (o.engineLike)
		{
			std::vector<ThreeBandPlanes> rb;
			for (const auto& r : refs) rb.push_back(r.bands);
			focus = EvaluateFocusGuardStandIn(xB, rb, active, cw, ch, cellPx, cfg.sourceBits, 1.0 / 12.0, nullptr, nullptr);
		}
		// per band, per fold (0 = A pixels, 1 = B pixels): weights fitted on that fold
		std::array<std::array<std::array<std::vector<double>, kMaxBlendRefs>, 2>, 3> wFold;
		std::array<std::array<std::vector<double>, kMaxBlendRefs>, 3> diagC;
		std::array<std::vector<double>, 3> ownU;
		for (int b = 0; b < 3; ++b)
		{
			ownU[b].assign(nCells, 0.0);
			for (int k = 0; k < K; ++k)
			{
				wFold[b][0][k].assign(nCells, 0.0);
				wFold[b][1][k].assign(nCells, 0.0);
				diagC[b][k].assign(nCells, 0.0);
			}
		}
		// band sweep: H allowed only where the current grain-free H energy exceeds hGrainK x the cell's retained grain variance
		std::vector<uint8_t> darkCell;
		if (o.lmDarkPct > 0.0)
		{
			darkCell.assign(nCells, 0u);
			const double thr = 64.0 + o.lmDarkPct * 0.01 * 876.0;
			for (int cy = 0; cy < ch; ++cy)
				for (int cx = 0; cx < cw; ++cx)
				{
					double sm = 0.0; size_t n = 0;
					for (int y = cy * cellPx; y < (std::min)(h, (cy + 1) * cellPx); ++y)
						for (int x = cx * cellPx; x < (std::min)(w, (cx + 1) * cellPx); ++x) { sm += cur.recvY.v[static_cast<size_t>(y) * w + x]; ++n; }
					darkCell[static_cast<size_t>(cy) * cw + cx] = (n > 0 && sm / n < thr) ? 1u : 0u;
				}
		}
		std::vector<uint8_t> hAboveGrain;
		if (o.hGrainK > 0.0)
		{
			hAboveGrain.assign(nCells, 0u);
			const TdV2Plane& xh = xB.H;
			for (int cy = 0; cy < ch; ++cy)
				for (int cx = 0; cx < cw; ++cx)
				{
					double e = 0.0; size_t n = 0;
					for (int y = cy * cellPx; y < (std::min)(h, (cy + 1) * cellPx); ++y)
						for (int x = cx * cellPx; x < (std::min)(w, (cx + 1) * cellPx); ++x) { const double v = xh.v[static_cast<size_t>(y) * w + x]; e += v * v; ++n; }
					const size_t ci = static_cast<size_t>(cy) * cw + cx;
					const double g = ci < cur.retGrain.size() ? cur.retGrain[ci] : 0.0;
					hAboveGrain[ci] = (n > 0 && e / n > o.hGrainK * g) ? 1u : 0u;
				}
		}
		// Per-cell, per-fold sufficient statistics first (one pass over the pixels), then pooling at cell level: identical
		// sums to pooling the pixels directly, O(pixels) instead of O(pixels x pool area) (needed at 4K).
		struct CellSums { double C[2][kMaxBlendRefs][kMaxBlendRefs]; double cv[2][kMaxBlendRefs]; double ee; size_t n[2]; double xx, sx; double rr[kMaxBlendRefs], sr[kMaxBlendRefs]; };
		std::vector<CellSums> sums(nCells);
		for (int b = 0; b < 3; ++b)
		{
			const int poolR = (std::max)((o.engineLike && o.pool) ? cfg.PoolRadiusForBand(b) : 0, o.ringR);
			const TdV2Plane& xb = BandOf(xB, b);
			const TdV2Plane& yb = BandOf(yB, b);
			const TdV2Plane& tb = BandOf(tB, b);
			std::memset(sums.data(), 0, sums.size() * sizeof(CellSums));
			for (int y = 0; y < h; ++y)
			{
				const int cy = y / cellPx;
				for (int x = 0; x < w; ++x)
				{
					const size_t p = static_cast<size_t>(y) * w + x;
					bool ok = true;
					for (int k = 0; k < K; ++k) if (!refs[k].valid[p]) { ok = false; break; }
					if (!ok) continue;
					CellSums& s = sums[static_cast<size_t>(cy) * cw + x / cellPx];
					const int fold = (((y >> 1) + (x >> 1)) & 1);
					const double xv = xb.v[p];
					const double e = yb.v[p] - tb.v[p];
					double d[kMaxBlendRefs];
					for (int k = 0; k < K; ++k) { const double rv = BandOf(refs[k].bands, b).v[p]; d[k] = xv - rv; s.rr[k] += rv * rv; s.sr[k] += rv; }
					for (int i = 0; i < K; ++i)
					{
						s.cv[fold][i] += e * d[i];
						for (int j = 0; j < K; ++j) s.C[fold][i][j] += d[i] * d[j];
					}
					s.ee += e * e;
					s.xx += xv * xv;
					s.sx += xv;
					++s.n[fold];
				}
			}
			// TD-GA: own-cell (1 x 1, both folds) residual C_kk,b per reference and the frame-level aligned-pair noise floor N_b
			const auto ownCkk = [&](size_t ci, int k) -> double
			{
				const CellSums& s = sums[ci];
				const size_t nn = s.n[0] + s.n[1];
				return nn ? (s.C[0][k][k] + s.C[1][k][k]) / static_cast<double>(nn) : -1.0;
			};
			// own-cell (both folds) centred energy of the current clean band
			const auto ownEx = [&](size_t ci) -> double
			{
				const CellSums& s = sums[ci];
				const double nn = static_cast<double>(s.n[0] + s.n[1]);
				return nn > 0.0 ? (std::max)(0.0, s.xx / nn - (s.sx / nn) * (s.sx / nn)) : 0.0;
			};
			// Expected ALIGNED residual of cell ci for reference k (bin2+): max(N_b, m_b x E_x,cell): an absolute floor N_b (median
			// own C_kk of the fully-gated cells) and a texture-relative floor m_b (median own C_kk / E_x over the same cells: coding error
			// grows with the content). +grRa<k> keeps the absolute floor only (bin1's +grR form).
			double gaNoise[kMaxBlendRefs] = {}, gaNoiseRel[kMaxBlendRefs] = {};
			if (gaRelax || gaFeat)
			{
				for (int k = 0; k < K; ++k)
				{
					std::vector<double> full, still, fullRel, stillRel;
					for (size_t ci = 0; ci < nCells; ++ci)
					{
						if (sums[ci].n[0] + sums[ci].n[1] < 16u) continue;
						const double c = ownCkk(ci, k);
						const double rel = c / (ownEx(ci) + 1e-2);
						const double g = (b == 0) ? refs[k].gate.gateL[ci] : ((b == 1) ? refs[k].gate.gateMH[ci] : refs[k].gate.gateH[ci]);
						if (g >= 0.99) { full.push_back(c); fullRel.push_back(rel); }
						if (gaFb[k][ci] <= kStillObjectSpeedPx) { still.push_back(c); stillRel.push_back(rel); }
					}
					const bool useFull = full.size() >= 32u;
					std::vector<double>& use = useFull ? full : still;
					std::vector<double>& useRel = useFull ? fullRel : stillRel;
					gaNoise[k] = use.size() >= 32u ? ComputeActiveA2ePriorQ3(use) : 0.0; // median-first over the positive samples
					gaNoiseRel[k] = useRel.size() >= 32u ? ComputeActiveA2ePriorQ3(useRel) : 0.0;
				}
			}
			const auto expectedResidual = [&](size_t ci, int k) -> double
			{
				return o.grAbsOnly ? gaNoise[k] : (std::max)(gaNoise[k], gaNoiseRel[k] * ownEx(ci));
			};
			for (int cy = 0; cy < ch; ++cy)
				for (int cx = 0; cx < cw; ++cx)
				{
					const size_t ci = static_cast<size_t>(cy) * cw + cx;
					if (o.engineLike && o.focus && focus[ci].focusChange) continue;
					double C[2][kMaxBlendRefs][kMaxBlendRefs] = {};
					double cv[2][kMaxBlendRefs] = {};
					double uSum = 0.0, cAll[kMaxBlendRefs][kMaxBlendRefs] = {};
					double pxx = 0.0, psx = 0.0, prr[kMaxBlendRefs] = {}, psr[kMaxBlendRefs] = {};
					size_t n[2] = { 0, 0 }, nAll = 0;
					for (int py = (std::max)(0, cy - poolR); py <= (std::min)(ch - 1, cy + poolR); ++py)
						for (int px = (std::max)(0, cx - poolR); px <= (std::min)(cw - 1, cx + poolR); ++px)
						{
							const size_t pi = static_cast<size_t>(py) * cw + px;
							if (o.loco && pi == ci) continue; // +loco: leave the cell's own pixels out of its weights
							if (o.engineLike && o.focus && focus[pi].focusChange) continue;
							const CellSums& s = sums[pi];
							for (int fold = 0; fold < 2; ++fold)
							{
								for (int i = 0; i < K; ++i)
								{
									cv[fold][i] += s.cv[fold][i];
									for (int j = 0; j < K; ++j) { C[fold][i][j] += s.C[fold][i][j]; cAll[i][j] += s.C[fold][i][j]; }
								}
								n[fold] += s.n[fold];
								nAll += s.n[fold];
							}
							uSum += s.ee;
							pxx += s.xx; psx += s.sx;
							for (int k = 0; k < K; ++k) { prr[k] += s.rr[k]; psr[k] += s.sr[k]; }
						}
					if (nAll < 16u || n[0] < 8u || n[1] < 8u) continue;
					for (int k = 0; k < K; ++k) diagC[b][k][ci] = cAll[k][k] / nAll;
					ownU[b][ci] = uSum / nAll;
					// the engine's order (RE effRefGate / subMap / wFinal): per band its own gate (L: gateL, M: gateMH, H: gateH);
					// references gated to 0 here leave the QP, the survivors are solved, then scaled by their gate
					double gk[kMaxBlendRefs] = {}, gEng[kMaxBlendRefs] = {};
					int sub[kMaxBlendRefs] = {};
					int subK = 0;
					for (int k = 0; k < K; ++k)
					{
						double g = (o.engineLike && o.gate)
							? ((b == 0) ? refs[k].gate.gateL[ci] : ((b == 1) ? refs[k].gate.gateMH[ci] : refs[k].gate.gateH[ci]))
							: 1.0;
						gEng[k] = g;
						if (gaRelax && (o.grBandMask & (1 << b)) != 0 && gaRel[k][ci] > g)
						{
							const double eF = (o.grFbPx > 0.0) ? 1.0 - RampMath::Smoothstep(0.5 * o.grFbPx, o.grFbPx, gaFb[k][ci]) : -1.0;
							double eR = -1.0;
							if (o.grResK > 0.0)
							{
								const double nExp = expectedResidual(ci, k);
								const double q = (nExp > 0.0) ? ownCkk(ci, k) / nExp : 1e9;
								eR = 1.0 - RampMath::Smoothstep(o.grResK, 2.0 * o.grResK, q);
							}
							double e;
							if (eF >= 0.0 && eR >= 0.0) e = o.grOr ? (std::max)(eF, eR) : eF * eR;
							else e = (eF >= 0.0) ? eF : eR;
							g = g + (gaRel[k][ci] - g) * RampMath::Clamp01(e);
						}
						if (o.lmDefocus && b == 2 && o.defocusMask != nullptr && ci < o.defocusMask->size() && (*o.defocusMask)[ci]) g = 0.0;
						if ((o.bandMask & (1 << b)) == 0) g = 0.0;
						if (o.bandK[b] >= 0 && k >= o.bandK[b]) g = 0.0; // +kb: per-band K (first k references of the set)
						if (b == 2 && o.hGrainK > 0.0 && !hAboveGrain[ci]) g = 0.0;
						if (b == 2 && o.lmDarkPct > 0.0 && darkCell[ci]) g = 0.0;
						gk[k] = g;
						if (g > 0.0) sub[subK++] = k;
					}
					// TD-GA blind features (pooled, both folds) for the dump and the calibrated amount
					double rHat[kMaxBlendRefs] = {};
					if (gaFeat)
					{
						const double inv = 1.0 / static_cast<double>(nAll);
						const double ex = (std::max)(0.0, pxx * inv - (psx * inv) * (psx * inv));
						const double gcell = ci < cur.retGrain.size() ? cur.retGrain[ci] : 0.0;
						for (int k = 0; k < K; ++k)
						{
							const double ckk = cAll[k][k] * inv;
							int pj = -1; double best = -1e300;
							for (int j = 0; j < K; ++j)
							{
								if (j == k || !(gk[j] > 0.0)) continue;
								const double rho = cAll[k][j] / std::sqrt((cAll[k][k] + 1e-9) * (cAll[j][j] + 1e-9));
								if (rho > best) { best = rho; pj = j; }
							}
							const double cjj = pj >= 0 ? cAll[pj][pj] * inv : 0.0, ckj = pj >= 0 ? cAll[k][pj] * inv : 0.0;
							const double ek = (std::max)(0.0, prr[k] * inv - (psr[k] * inv) * (psr[k] * inv));
							const auto fe = GaFeatures(ckk, cjj, ckj, pj >= 0, ex, ek, gcell, gaSpd[k][ci], gaFb[k][ci]);
							if (gaCal != nullptr) rHat[k] = gaCal->R(b, fe);
							if (o.fdump != nullptr && cur.hasMaster)
							{
								const float row[] = { static_cast<float>(cur.idx), static_cast<float>(ci), static_cast<float>(b), static_cast<float>(k),
								                      static_cast<float>(gEng[k]), static_cast<float>(gk[k]), static_cast<float>(gaRel[k][ci]),
								                      static_cast<float>(ownCkk(ci, k)), static_cast<float>(expectedResidual(ci, k)),
								                      static_cast<float>((cv[0][k] + cv[1][k]) * inv), static_cast<float>(ckk), static_cast<float>(cjj),
								                      static_cast<float>(ckj), static_cast<float>(pj >= 0 ? 1 : 0), static_cast<float>(ex), static_cast<float>(ek),
								                      static_cast<float>(gcell), static_cast<float>(gaSpd[k][ci]), static_cast<float>(gaFb[k][ci]),
								                      static_cast<float>(nAll) };
								gaRows.insert(gaRows.end(), row, row + sizeof(row) / sizeof(row[0]));
							}
						}
					}
					if (subK == 0) continue;
					for (int fold = 0; fold < 2; ++fold)
					{
						double Cm[kMaxBlendRefs][kMaxBlendRefs] = {}, cm[kMaxBlendRefs] = {};
						for (int i = 0; i < subK; ++i)
						{
							cm[i] = cv[fold][sub[i]] / n[fold];
							for (int j = 0; j < subK; ++j) Cm[i][j] = C[fold][sub[i]][sub[j]] / n[fold];
						}
						if (gaCal != nullptr)
							for (int i = 0; i < subK; ++i) cm[i] = rHat[sub[i]] * Cm[i][i]; // TD-GA +calC: blind calibrated amount
						if (o.blindC)
						{
							if (subK < 2) continue; // no partner: the three-cornered hat has no estimate (abstain)
							for (int i = 0; i < subK; ++i)
							{
								double acc = 0.0;
								for (int j = 0; j < subK; ++j) if (j != i) acc += Cm[i][j];
								cm[i] = (std::max)(0.0, acc / (subK - 1));
							}
						}
						if (o.eqSplit)
						{
							double sc = 0.0, sC = 0.0;
							for (int i = 0; i < subK; ++i) { sc += cm[i]; for (int j = 0; j < subK; ++j) sC += Cm[i][j]; }
							if (!(sC > 0.0) || !std::isfinite(sc)) continue;
							const double wq = (std::min)(1.0 / subK, (std::max)(0.0, sc / sC));
							for (int i = 0; i < subK; ++i) wFold[b][fold][sub[i]][ci] = wq * gk[sub[i]];
							continue;
						}
						const BlendSolveResult s = SolveConvexWeights(Cm, cm, subK, kDefaultTraceRegScale, nullptr, SolverMode::ActiveSetExact);
						if (s.nonFiniteClosed || s.singular) continue;
						for (int i = 0; i < subK; ++i) wFold[b][fold][sub[i]][ci] = s.weights[i] * gk[sub[i]];
					}
				}
		}
		if (o.fdump != nullptr && !gaRows.empty())
		{
			// 20 floats per row: t, cell, band, ref, engine gate, used gate, reliability-only gate, own C_kk, expected aligned residual (bin1: N_b), oracle c,
			// pooled C_kk, C_jj, C_kj, partner, E_x, E_k, grain, speed / frame, F/B px, pooled pixel count
			std::lock_guard<std::mutex> lk(g_gaDumpMu);
			std::fwrite(gaRows.data(), sizeof(float), gaRows.size(), o.fdump);
		}
		TdV2Plane out = cur.recvY;
		for (int y = 0; y < h; ++y)
		{
			const int cy = (std::min)(ch - 1, y / cellPx);
			for (int x = 0; x < w; ++x)
			{
				const int cx = (std::min)(cw - 1, x / cellPx);
				const size_t ci = static_cast<size_t>(cy) * cw + cx;
				const size_t p = static_cast<size_t>(y) * w + x;
				const int applyFold = 1 - (((y >> 1) + (x >> 1)) & 1); // weights fitted on the OTHER fold
				double sumDelta = 0.0, sumU = 0.0;
				for (int b = 0; b < 3; ++b)
				{
					const TdV2Plane& xb = BandOf(xB, b);
					double db = 0.0;
					for (int k = 0; k < K; ++k)
					{
						if (!refs[k].valid[p]) continue;
						const double diff = BandOf(refs[k].bands, b).v[p] - xb.v[p];
						const double wEff = (o.engineLike && o.huber)
							? SpatialBilinearHuberWeight(wFold[b][applyFold][k].data(), diagC[b][k].data(), cw, ch, x, y, cellPx, diff)
							: SpatialBilinearWeight(wFold[b][applyFold][k].data(), cw, ch, x, y, cellPx);
						db += wEff * diff;
					}
					if (o.engineLike && o.bound)
					{
						const double uB = (std::max)(0.0, ownU[b][ci]);
						sumU += uB;
						const double cap = o.kappa * std::sqrt(uB);
						if (std::fabs(db) > cap) db = (db >= 0.0) ? cap : -cap;
					}
					sumDelta += db;
				}
				if (o.engineLike && o.bound)
				{
					const double jc = o.kappa * std::sqrt(sumU);
					if (std::fabs(sumDelta) > jc) sumDelta = (sumDelta >= 0.0) ? jc : -jc;
				}
				out.v[p] = cur.recvY.v[p] + sumDelta;
			}
		}
		if (o.l4)
		{
			const ActiveRect full = ActiveRect::Full(w, h);
			const auto inB = cache.Bands(cur.idx, 1, cur.recvY);
			const ThreeBandPlanes outB = DecomposeActiveBands(out, full, nullptr);
			for (int cy = 0; cy < ch; ++cy)
				for (int cx = 0; cx < cw; ++cx)
				{
					const int x0 = cx * cellPx, x1 = (std::min)(w, x0 + cellPx), y0 = cy * cellPx, y1 = (std::min)(h, y0 + cellPx);
					double inE = 0.0, outE = 0.0; size_t n = 0;
					for (int y = y0; y < y1; ++y)
						for (int x = x0; x < x1; ++x)
						{
							const size_t p = static_cast<size_t>(y) * w + x;
							inE += inB->H.v[p] * inB->H.v[p]; outE += outB.H.v[p] * outB.H.v[p]; ++n;
						}
					if (n == 0) continue;
					const TdGuardPort::Decision d = TdGuardPort::Evaluate(inE / n, outE / n, nullptr);
					if (!d.violated || d.addBackFraction <= 0.0) continue;
					for (int y = y0; y < y1; ++y)
						for (int x = x0; x < x1; ++x)
						{
							const size_t p = static_cast<size_t>(y) * w + x;
							out.v[p] += d.addBackFraction * (inB->H.v[p] - outB.H.v[p]);
						}
				}
		}
		return out;
	}

	// Unconstrained per-cell least squares on [Y, y_p, y_n, 1] (full band, no split), 2-fold CV: the analogue of
	// td-oracle2's MFonly_lscv (outside the convex S3 family: may scale Y, add a constant, extrapolate).
	// Chroma ceiling (owner: chroma counts on every tier): per plane (Cb, Cr) convex per-band fusion at the coded 4:2:0
	// resolution with c from the master, ungated, 2-fold CV; references warped with the LUMA vectors halved (8-px chroma
	// cells = the same cell grid as the 16-px luma cells). No grain split on chroma (as the production chroma path).
	void RunOracleChroma(const Config& cfg, const FrameData& cur, const TdV2Plane& mCb, const TdV2Plane& mCr,
	                     const std::vector<RefIn>& refsIn, TdV2Plane& outCb, TdV2Plane& outCr, SharedCache& cache)
	{
		outCb = cur.recvCb; outCr = cur.recvCr;
		const int cwL = (cur.recvY.w + kCanonicalBlockPx - 1) / kCanonicalBlockPx, chL = (cur.recvY.h + kCanonicalBlockPx - 1) / kCanonicalBlockPx;
		const int w = cur.recvCb.w, h = cur.recvCb.h, cpx = kCanonicalBlockPx / 2;
		const int cw = (w + cpx - 1) / cpx, ch = (h + cpx - 1) / cpx;
		if (cw != cwL || ch != chL) return; // cell grids must coincide (4:2:0, even sizes)
		const size_t nCells = static_cast<size_t>(cw) * ch;
		const ActiveRect active = ActiveRect::Full(w, h);
		for (int plane = 0; plane < 2; ++plane)
		{
			const TdV2Plane& X = plane == 0 ? cur.recvCb : cur.recvCr;
			const TdV2Plane& T = plane == 0 ? mCb : mCr;
			struct R
			{
				std::shared_ptr<const WarpOut> keep;
				const ThreeBandPlanes& bands;
				const std::vector<uint8_t>& valid;
				explicit R(std::shared_ptr<const WarpOut> k) : keep(std::move(k)), bands(keep->bands), valid(keep->valid) {}
			};
			std::vector<R> refs;
			for (const RefIn& ri : refsIn)
			{
				if (ri.fd == nullptr || ri.mf == nullptr || !ri.mf->IsWellFormed(cw, ch)) continue;
				refs.emplace_back(cache.Warp(cur.idx, ri.fd->idx, 2 + plane + (cfg.enableSmoothWarpVectors ? 8 : 0) + 16 * ri.fieldTag, [&](WarpOut& o)
				{
					std::vector<double> hx(ri.mf->vx.size()), hy(ri.mf->vy.size());
					for (size_t i = 0; i < hx.size(); ++i) { hx[i] = 0.5 * ri.mf->vx[i]; hy[i] = 0.5 * ri.mf->vy[i]; }
					WarpCleanReference(plane == 0 ? ri.fd->recvCb : ri.fd->recvCr, X, active, hx, hy, cw, ch, cpx, o.warped, o.valid, nullptr,
					                   &ri.mf->valid, &ri.mf->cls, nullptr, nullptr, cfg.enableSmoothWarpVectors);
					o.bands = DecomposeActiveBands(o.warped, active, nullptr);
				}));
			}
			const int K = static_cast<int>(refs.size());
			if (K == 0) continue;
			const auto xBp = cache.Bands(cur.idx, 3 + plane, X);
			const auto tBp = cache.Bands(cur.idx, 5 + plane, T);
			const ThreeBandPlanes& xB = *xBp;
			const ThreeBandPlanes& tB = *tBp;
			std::array<std::array<std::array<std::vector<double>, kMaxBlendRefs>, 2>, 3> wFold;
			for (int b = 0; b < 3; ++b)
				for (int k = 0; k < K; ++k) { wFold[b][0][k].assign(nCells, 0.0); wFold[b][1][k].assign(nCells, 0.0); }
			for (int b = 0; b < 3; ++b)
			{
				const TdV2Plane& xb = BandOf(xB, b);
				const TdV2Plane& tb = BandOf(tB, b);
				struct CS { double C[2][kMaxBlendRefs][kMaxBlendRefs]; double cv[2][kMaxBlendRefs]; size_t n[2]; };
				std::vector<CS> sums(nCells);
				std::memset(sums.data(), 0, sums.size() * sizeof(CS));
				for (int y = 0; y < h; ++y)
					for (int x = 0; x < w; ++x)
					{
						const size_t q = static_cast<size_t>(y) * w + x;
						bool ok = true;
						for (int k = 0; k < K; ++k) if (!refs[k].valid[q]) { ok = false; break; }
						if (!ok) continue;
						CS& c = sums[static_cast<size_t>(y / cpx) * cw + x / cpx];
						const int fold = (((y >> 1) + (x >> 1)) & 1);
						const double e = xb.v[q] - tb.v[q];
						double d[kMaxBlendRefs];
						for (int k = 0; k < K; ++k) d[k] = xb.v[q] - BandOf(refs[k].bands, b).v[q];
						for (int i = 0; i < K; ++i) { c.cv[fold][i] += e * d[i]; for (int j = 0; j < K; ++j) c.C[fold][i][j] += d[i] * d[j]; }
						++c.n[fold];
					}
				for (size_t ci = 0; ci < nCells; ++ci)
				{
					const CS& c = sums[ci];
					if (c.n[0] < 4u || c.n[1] < 4u) continue;
					for (int fold = 0; fold < 2; ++fold)
					{
						double Cm[kMaxBlendRefs][kMaxBlendRefs] = {}, cm[kMaxBlendRefs] = {};
						for (int i = 0; i < K; ++i) { cm[i] = c.cv[fold][i] / c.n[fold]; for (int j = 0; j < K; ++j) Cm[i][j] = c.C[fold][i][j] / c.n[fold]; }
						const BlendSolveResult sres = SolveConvexWeights(Cm, cm, K, kDefaultTraceRegScale, nullptr, SolverMode::ActiveSetExact);
						if (sres.nonFiniteClosed || sres.singular) continue;
						for (int k = 0; k < K; ++k) wFold[b][fold][k][ci] = sres.weights[k];
					}
				}
			}
			TdV2Plane& out = plane == 0 ? outCb : outCr;
			for (int y = 0; y < h; ++y)
				for (int x = 0; x < w; ++x)
				{
					const size_t q = static_cast<size_t>(y) * w + x;
					const int applyFold = 1 - (((y >> 1) + (x >> 1)) & 1);
					double delta = 0.0;
					for (int b = 0; b < 3; ++b)
						for (int k = 0; k < K; ++k)
						{
							if (!refs[k].valid[q]) continue;
							const double wEff = SpatialBilinearWeight(wFold[b][applyFold][k].data(), cw, ch, x, y, cpx);
							delta += wEff * (BandOf(refs[k].bands, b).v[q] - BandOf(xB, b).v[q]);
						}
					out.v[q] = X.v[q] + delta;
				}
		}
	}

	TdV2Plane RunLsOracleCv(const Config& cfg, const FrameData& cur, const TdV2Plane& masterY, const std::vector<RefIn>& refsIn, SharedCache& cache)
	{
		const int w = cur.recvY.w, h = cur.recvY.h, cellPx = kCanonicalBlockPx;
		const int cw = (w + cellPx - 1) / cellPx, ch = (h + cellPx - 1) / cellPx;
		const ActiveRect active = ActiveRect::Full(w, h);
		std::vector<TdV2Plane> feats;
		feats.push_back(cur.recvY);
		for (const RefIn& ri : refsIn)
		{
			if (ri.fd == nullptr || ri.mf == nullptr || !ri.mf->IsWellFormed(cw, ch)) continue;
			const auto wo = CachedLumaWarp(cache, cfg, cur, ri, false);
			TdV2Plane warped = wo->warped;
			const std::vector<uint8_t>& valid = wo->valid;
			(void)active;
			for (size_t p = 0; p < warped.v.size(); ++p) if (!valid[p]) warped.v[p] = cur.recvY.v[p];
			feats.push_back(std::move(warped));
		}
		const int k = static_cast<int>(feats.size()) + 1; // + constant
		if (k <= 2) return cur.recvY;
		TdV2Plane out = cur.recvY;
		std::vector<double> G(2 * k * k), bv(2 * k), coef(2 * k);
		for (int cy = 0; cy < ch; ++cy)
			for (int cx = 0; cx < cw; ++cx)
			{
				std::fill(G.begin(), G.end(), 0.0);
				std::fill(bv.begin(), bv.end(), 0.0);
				const int x0 = cx * cellPx, x1 = (std::min)(w, x0 + cellPx), y0 = cy * cellPx, y1 = (std::min)(h, y0 + cellPx);
				double f[kMaxBlendRefs + 2];
				for (int y = y0; y < y1; ++y)
					for (int x = x0; x < x1; ++x)
					{
						const size_t p = static_cast<size_t>(y) * w + x;
						const int fold = (((y >> 1) + (x >> 1)) & 1);
						for (int i = 0; i < k - 1; ++i) f[i] = feats[i].v[p];
						f[k - 1] = 1.0;
						for (int i = 0; i < k; ++i)
						{
							bv[fold * k + i] += f[i] * masterY.v[p];
							for (int j = 0; j < k; ++j) G[(fold * k + i) * k + j] += f[i] * f[j];
						}
					}
				for (int fold = 0; fold < 2; ++fold)
				{
					// ridge 1e-3 * trace / k (as td-oracle2), Gaussian elimination with partial pivoting
					double A[kMaxBlendRefs + 2][kMaxBlendRefs + 3];
					double tr = 0.0;
					for (int i = 0; i < k; ++i) tr += G[(fold * k + i) * k + i];
					for (int i = 0; i < k; ++i)
					{
						for (int j = 0; j < k; ++j) A[i][j] = G[(fold * k + i) * k + j] + (i == j ? 1e-3 * tr / k : 0.0);
						A[i][k] = bv[fold * k + i];
					}
					bool ok = true;
					for (int c = 0; c < k && ok; ++c)
					{
						int piv = c;
						for (int r = c + 1; r < k; ++r) if (std::fabs(A[r][c]) > std::fabs(A[piv][c])) piv = r;
						if (std::fabs(A[piv][c]) < 1e-12) { ok = false; break; }
						if (piv != c) for (int j = 0; j <= k; ++j) std::swap(A[c][j], A[piv][j]);
						for (int r = 0; r < k; ++r)
						{
							if (r == c) continue;
							const double m = A[r][c] / A[c][c];
							for (int j = c; j <= k; ++j) A[r][j] -= m * A[c][j];
						}
					}
					for (int i = 0; i < k; ++i) coef[fold * k + i] = ok ? A[i][k] / A[i][i] : (i == 0 ? 1.0 : 0.0);
				}
				for (int y = y0; y < y1; ++y)
					for (int x = x0; x < x1; ++x)
					{
						const size_t p = static_cast<size_t>(y) * w + x;
						const int applyFold = 1 - (((y >> 1) + (x >> 1)) & 1);
						double v = coef[applyFold * k + (k - 1)];
						for (int i = 0; i < k - 1; ++i) v += coef[applyFold * k + i] * feats[i].v[p];
						out.v[p] = v;
					}
			}
		return out;
	}

	// Own-cell (1x1, no CV) oracle c per band/ref on the SAME warps the engine uses (Reference preset: clean layer,
	// smooth warp vectors), for the per-cell blind-vs-oracle comparison. Also returns the harness own-cell C_kk for the
	// equality self-check against the engine's exported own-cell C_kk.
	void OwnCellOracleC(const Config& cfg, const FrameData& cur, const TdV2Plane& masterY, const std::vector<RefIn>& refsIn,
	                    std::array<std::array<std::vector<double>, kMaxBlendRefs>, 3>& cOr,
	                    std::array<std::array<std::vector<double>, kMaxBlendRefs>, 3>& ckk, SharedCache& cache)
	{
		const int w = cur.recvY.w, h = cur.recvY.h, cellPx = kCanonicalBlockPx;
		const int cw = (w + cellPx - 1) / cellPx, ch = (h + cellPx - 1) / cellPx;
		const size_t nCells = static_cast<size_t>(cw) * ch;
		const ActiveRect active = ActiveRect::Full(w, h);
		std::vector<std::shared_ptr<const WarpOut>> keep;
		for (const RefIn& ri : refsIn) keep.push_back(CachedLumaWarp(cache, cfg, cur, ri, true));
		(void)active;
		const int K = static_cast<int>(keep.size());
		auto rbOf = [&](int k) -> const ThreeBandPlanes& { return keep[k]->bands; };
		auto rvOf = [&](int k) -> const std::vector<uint8_t>& { return keep[k]->valid; };
		const auto xBp = cache.Bands(cur.idx, 0, cur.clean);
		const auto yBp = cache.Bands(cur.idx, 1, cur.recvY);
		const auto tBp = cache.Bands(cur.idx, 2, masterY);
		const ThreeBandPlanes& xB = *xBp;
		const ThreeBandPlanes& yB = *yBp;
		const ThreeBandPlanes& tB = *tBp;
		for (int b = 0; b < 3; ++b)
			for (int k = 0; k < kMaxBlendRefs; ++k)
			{
				cOr[b][k].assign(nCells, std::numeric_limits<double>::quiet_NaN());
				ckk[b][k].assign(nCells, std::numeric_limits<double>::quiet_NaN());
			}
		for (int b = 0; b < 3; ++b)
			for (int cy = 0; cy < ch; ++cy)
				for (int cx = 0; cx < cw; ++cx)
				{
					double cs[kMaxBlendRefs] = {}, cc[kMaxBlendRefs] = {};
					size_t n = 0;
					for (int y = cy * cellPx; y < (std::min)(h, (cy + 1) * cellPx); ++y)
						for (int x = cx * cellPx; x < (std::min)(w, (cx + 1) * cellPx); ++x)
						{
							const size_t p = static_cast<size_t>(y) * w + x;
							bool ok = true;
							for (int k = 0; k < K; ++k) if (!rvOf(k)[p]) { ok = false; break; }
							if (!ok) continue;
							const double e = BandOf(yB, b).v[p] - BandOf(tB, b).v[p];
							for (int k = 0; k < K; ++k)
							{
								const double d = BandOf(xB, b).v[p] - BandOf(rbOf(k), b).v[p];
								cs[k] += d * e;
								cc[k] += d * d;
							}
							++n;
						}
					if (n == 0) continue;
					const size_t ci = static_cast<size_t>(cy) * cw + cx;
					for (int k = 0; k < K; ++k) { cOr[b][k][ci] = cs[k] / n; ckk[b][k][ci] = cc[k] / n; }
				}
	}

	// ------------------------------------------------------------------ box-style chroma upsample (owner 11-28)
	// The source box upsamples coded 4:2:0 chroma before HDMI. Model: Catmull-Rom, MPEG-2 "left" siting (horizontally
	// co-sited with even luma columns, vertically centred between luma rows). fmt 444 -> w x h; fmt 422 -> w/2 x h
	// (vertical only, as the DV tunnel). Applied identically to the received, reference and master chroma.
	double CatmullRom(double t, int i)
	{
		const double t2 = t * t, t3 = t2 * t;
		switch (i)
		{
		case 0: return 0.5 * (-t3 + 2.0 * t2 - t);
		case 1: return 0.5 * (3.0 * t3 - 5.0 * t2 + 2.0);
		case 2: return 0.5 * (-3.0 * t3 + 4.0 * t2 + t);
		default: return 0.5 * (t3 - t2);
		}
	}

	TdV2Plane BoxUpsample(const TdV2Plane& c420, int lumaW, int lumaH, int fmt, bool centreH = false)
	{
		const int ow = (fmt == 444) ? lumaW : c420.w, oh = lumaH;
		// vertical pass: rows at luma resolution, centred siting v = (y - 0.5) / 2
		TdV2Plane vert(c420.w, oh, 0.0);
		for (int y = 0; y < oh; ++y)
		{
			const double v = (y - 0.5) / 2.0;
			const int j0 = static_cast<int>(std::floor(v));
			const double t = v - j0;
			for (int x = 0; x < c420.w; ++x)
			{
				double acc = 0.0;
				for (int i = 0; i < 4; ++i) acc += CatmullRom(t, i) * c420.at(x, (std::max)(0, (std::min)(c420.h - 1, j0 - 1 + i)));
				vert.v[static_cast<size_t>(y) * c420.w + x] = acc;
			}
		}
		if (fmt != 444) return vert;
		// horizontal pass: co-sited u = x / 2
		TdV2Plane out(ow, oh, 0.0);
		for (int y = 0; y < oh; ++y)
			for (int x = 0; x < ow; ++x)
			{
				const double u = centreH ? (x - 0.5) / 2.0 : x / 2.0;
				const int i0 = static_cast<int>(std::floor(u));
				const double t = u - i0;
				double acc = 0.0;
				for (int i = 0; i < 4; ++i) acc += CatmullRom(t, i) * vert.at((std::max)(0, (std::min)(vert.w - 1, i0 - 1 + i)), y);
				out.v[static_cast<size_t>(y) * ow + x] = acc;
			}
		return out;
	}

	// per 16x16 luma cell: Cb+Cr SSE of a delivered-format chroma pair vs the delivered-format truth
	void ChromaCellSse(const TdV2Plane& cb, const TdV2Plane& cr, const TdV2Plane& tb, const TdV2Plane& tr, int lumaW, int lumaH,
	                   std::vector<double>& sse)
	{
		const int cellPx = kCanonicalBlockPx, cw = (lumaW + cellPx - 1) / cellPx, ch = (lumaH + cellPx - 1) / cellPx;
		const int sx = lumaW / cb.w, sy = lumaH / cb.h;
		sse.assign(static_cast<size_t>(cw) * ch, 0.0);
		for (int y = 0; y < cb.h; ++y)
			for (int x = 0; x < cb.w; ++x)
			{
				const double eb = cb.at(x, y) - tb.at(x, y), er = cr.at(x, y) - tr.at(x, y);
				sse[static_cast<size_t>((y * sy) / cellPx) * cw + (x * sx) / cellPx] += eb * eb + er * er;
			}
	}

	// chroma 2x2 dump: header {W, H, cw, ch, kind}, then Y (W x H), Cb, Cr (cw x ch) as float32 codes
	void DumpC2x2(const std::string& dir, int t, int kind, const TdV2Plane& y, const TdV2Plane& cb, const TdV2Plane& cr)
	{
		std::FILE* f = std::fopen((dir + "\\" + std::to_string(t) + ".bin").c_str(), "wb");
		if (f == nullptr) return;
		const int32_t hdr[5] = { y.w, y.h, cb.w, cb.h, kind };
		std::fwrite(hdr, sizeof(int32_t), 5, f);
		std::vector<float> buf;
		for (const TdV2Plane* p : { &y, &cb, &cr })
		{
			buf.resize(p->v.size());
			for (size_t i = 0; i < buf.size(); ++i) buf[i] = static_cast<float>(p->v[i]);
			std::fwrite(buf.data(), sizeof(float), buf.size(), f);
		}
		std::fclose(f);
	}

	// ------------------------------------------------------------------ scoring (per 16x16 cell)
	// arm record per cell: sseY, meanErrY, sseC (Cb+Cr over the 8x8 chroma block), lapE (Laplacian energy of output)
	void ScoreCells(const TdV2Plane& outY, const TdV2Plane& outCb, const TdV2Plane& outCr, const FrameData& cur, const TdV2Plane& mY,
	                const TdV2Plane& mCb, const TdV2Plane& mCr, std::vector<float>& rec, bool withMasterLap)
	{
		const int w = outY.w, h = outY.h, cellPx = kCanonicalBlockPx;
		const int cw = (w + cellPx - 1) / cellPx, ch = (h + cellPx - 1) / cellPx;
		const int F = withMasterLap ? 5 : 4;
		rec.assign(static_cast<size_t>(cw) * ch * F, 0.0f);
		auto lap = [&](const TdV2Plane& p, int x, int y)
		{
			const int xm = (std::max)(0, x - 1), xp = (std::min)(w - 1, x + 1), ym = (std::max)(0, y - 1), yp = (std::min)(h - 1, y + 1);
			return 4.0 * p.at(x, y) - p.at(xm, y) - p.at(xp, y) - p.at(x, ym) - p.at(x, yp);
		};
		for (int cy = 0; cy < ch; ++cy)
			for (int cx = 0; cx < cw; ++cx)
			{
				double sse = 0.0, me = 0.0, le = 0.0, lm = 0.0, sc = 0.0;
				size_t n = 0;
				for (int y = cy * cellPx; y < (std::min)(h, (cy + 1) * cellPx); ++y)
					for (int x = cx * cellPx; x < (std::min)(w, (cx + 1) * cellPx); ++x)
					{
						const double e = outY.at(x, y) - mY.at(x, y);
						sse += e * e; me += e; ++n;
						const double l = lap(outY, x, y); le += l * l;
						if (withMasterLap) { const double l2 = lap(mY, x, y); lm += l2 * l2; }
					}
				for (int y = cy * cellPx / 2; y < (std::min)(h / 2, (cy + 1) * cellPx / 2); ++y)
					for (int x = cx * cellPx / 2; x < (std::min)(w / 2, (cx + 1) * cellPx / 2); ++x)
					{
						const double eb = outCb.at(x, y) - mCb.at(x, y), er = outCr.at(x, y) - mCr.at(x, y);
						sc += eb * eb + er * er;
					}
				const size_t o = (static_cast<size_t>(cy) * cw + cx) * F;
				rec[o + 0] = static_cast<float>(sse);
				rec[o + 1] = static_cast<float>(n ? me / n : 0.0);
				rec[o + 2] = static_cast<float>(sc);
				rec[o + 3] = static_cast<float>(le);
				if (withMasterLap) rec[o + 4] = static_cast<float>(lm);
			}
		(void)cur;
	}

	// ------------------------------------------------------------------ GPU context (adapter: "nvidia" = hardware NVIDIA only, "warp")
	struct GpuCtx
	{
		pl_log log = nullptr;
		pl_d3d11 d3d11 = nullptr;
		pl_gpu gpu = nullptr;
		pl_dispatch dispatch = nullptr;
		std::string adapter;
		bool software = false;
		bool Init(const std::string& mode)
		{
			pl_log_params lp = pl_log_default_params;
			lp.log_level = PL_LOG_ERR;
			lp.log_cb = pl_log_simple; // libplacebo errors (shader compile / dispatch) to stderr -> stdout.txt
			log = pl_log_create(PL_API_VER, &lp);
			pl_d3d11_params dp = pl_d3d11_default_params;
			dp.min_feature_level = D3D_FEATURE_LEVEL_11_0;
			IDXGIAdapter1* chosen = nullptr;
			if (mode == "warp")
			{
				dp.force_software = true;
				dp.allow_software = true;
			}
			else
			{
				IDXGIFactory1* f = nullptr;
				if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&f))) || f == nullptr) return false;
				for (UINT i = 0;; ++i)
				{
					IDXGIAdapter1* c = nullptr;
					if (f->EnumAdapters1(i, &c) == DXGI_ERROR_NOT_FOUND) break;
					DXGI_ADAPTER_DESC1 d{};
					if (SUCCEEDED(c->GetDesc1(&d)) && d.VendorId == 0x10DE && (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0) { chosen = c; break; }
					c->Release();
				}
				f->Release();
				if (chosen == nullptr) return false;
				dp.adapter = chosen;
				dp.allow_software = false;
			}
			d3d11 = pl_d3d11_create(log, &dp);
			if (chosen) chosen->Release();
			if (d3d11 == nullptr) return false;
			gpu = d3d11->gpu;
			software = d3d11->software;
			dispatch = pl_dispatch_create(log, gpu);
			IDXGIDevice* dd = nullptr;
			if (SUCCEEDED(d3d11->device->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dd))) && dd)
			{
				IDXGIAdapter* ad = nullptr;
				if (SUCCEEDED(dd->GetAdapter(&ad)) && ad)
				{
					DXGI_ADAPTER_DESC d{};
					if (SUCCEEDED(ad->GetDesc(&d)))
					{
						char n[256] = {};
						WideCharToMultiByte(CP_UTF8, 0, d.Description, -1, n, sizeof(n) - 1, nullptr, nullptr);
						adapter = n;
					}
					ad->Release();
				}
				dd->Release();
			}
			return dispatch != nullptr;
		}
		~GpuCtx()
		{
			if (dispatch) pl_dispatch_destroy(&dispatch);
			if (d3d11) pl_d3d11_destroy(&d3d11);
			if (log) pl_log_destroy(&log);
		}
	};

	// ------------------------------------------------------------------ arms
	enum class ArmKind { Engine, OracleConvex, OracleLs, Received };
	struct Arm
	{
		std::string name;
		ArmKind kind = ArmKind::Engine;
		Config cfg;
		bool trueRefs = false;
		bool adjRefs = false;
		// intended inputs (P0_prod family, ORP_*): U7 cuts honoured, no forced peaks, prevPeak2 when no next peak, anchor
		// from U14 composed vectors + direct field (real kDrift). Legacy arms keep the pre-11-28 inputs (labelled).
		bool intended = false;
		bool refsAll = false;   // variant: references = Peak + Reference roles (true: I/P/B), confirmed = Peak (true: I/P)
		bool refsAllTargets = false; // refsAllT: refsAll references, but Reference-role frames stay TD targets (only Peaks pass through)
		bool noCamH = false;    // variant: no P7 camera homographies (step / reference) even when the fitter has them
		int focusMap = 0;       // 0 none; 1 blind focus maps (received clean bands); 2 current frame from the master (label oracle)
		int explDef = 0;        // explicitDefocusedCells (the kFocusMap bokeh mask, governed by bokehMode): 0 none; 1 blind
		                        // (engine focus law on the received clean bands); 2 the master's defocus label (label oracle)
		// carry / drift telemetry (proves the memory reference and kDrift are exercised; CPU engine arms)
		size_t nAnchorUsed = 0, nDriftBarredCells = 0, nHeldOutRejectCells = 0, nDriftReduced = 0;
		size_t nPrevPeak2 = 0, nDirectField = 0, nCutFrames = 0, nComposedField = 0;
		// ceiling robustness (TD lead 5, 11-29; coordinator a / b / d / f): +rs<set> = the oracle's reference SET (ORP_* only):
		//   1 rsP1 {prev}            2 rsN1 {next}             3 rsP2 {prev, prev2}        4 rsP4 {prev .. prev4} (reach 8 back)
		//   5 rsA4 {prev, next <= t+4 (the 4-ahead queue)}     6 rsK4 {prev, prev2, next, next2} (ahead reach 6)
		//   7 rsK4a4 = rsK4 with the ahead reach 4             8 rsN2a4 {next, next2} (forward only, <= t+4)
		//   9 rsAdj4 {t-2, t-1, t+1, t+2} any frame (peaks are TD targets too)              10 rsAdj2 {t-1, t+1} any frame
		//  11 rsCarry {last confirmed peak, U14 COMPOSED field}  12 rsCarryD {last confirmed peak, DIRECT field}
		//  13 rsCarryBest {the recent window frame (t-8..t-1) with the best received PSNR vs its master, composed}
		//  14 rsFwd {next confirmed peak <= t+4, direct}       15 rsBlendCarry {prev, next, last confirmed peak composed}
		//  16 rsBlendBest {prev, next, best recent frame composed}
		//  17 rsMix4 {t-1, t+1, prev peak, next peak <= t+4} any frame (filled to 4 with t+2, t-2 after de-duplication; peaks are
		//     TD targets too)      18 rsMix3 {t-1, t+1, next peak <= t+4 (else prev peak)} (filled to 3 the same way)
		//  (TD lead 6, 11-29: the selector candidates of the next build item inside the engine's 4 slots, K 3 / 4 tiers)
		//  19 rsNear2 {prev peak, next peak <= t+4} ordered NEARER FIRST (tie: prev) = rsA4 reordered, so +kb<..1> keeps the nearer
		//  peak on a K1 band. Order matters only for +kb (per-band K = the FIRST k references of the set).
		// "peaks" follow the arm's roles (true peaks by default, +blindRefs = the detector's, +refsAll adds Reference roles).
		// +allF (d): peak frames are TD targets too (their references exclude themselves); the report scores all window frames.
		int refSet = 0;
		bool allFrames = false;
		size_t nOxFrames = 0, nOxRefs = 0, nOxComposedMissing = 0;
		std::FILE* oxLog = nullptr; // <arm>.refs.csv: t, K, ref:composed ... (frames since the anchor for the carry analysis)
		bool chromaOracle = false;   // oracle arms: also run the chroma ceiling (Cb, Cr)        // references = the adjacent frames t-1, t+1 (every frame processed)
		bool chroma = false;
		bool cdiag = false;
		bool gaDump = false; // TD-GA +fdump (oracle arms): <arm>.feat.f32
		bool c2x2 = false;   // dump output planes per window frame for the chroma 2x2 (TD chroma x chroma upscale)
		bool gt = false;     // dump the output luma of the grain regions per window frame (band / grain sweep)
		std::FILE* gtf = nullptr;
		bool ctr = false;    // centre chroma siting for the TD chroma inputs and the set-top-box upsample model
		int boxFmt = 0;              // 0 = direct 4:2:0 delivery; 444 / 422 = box-upsampled delivery (chroma-only arm)
		bool boxUnidentified = false; // box arm with the coded grid NOT identified (coarse-band chroma mode)
		OracleOpts oo;
		std::unique_ptr<TdV2ReferenceEngine> eng;
		bool gpu = false;
		std::unique_ptr<Gpu::TdV2GpuEngine> geng;
		std::unique_ptr<Gpu::TdV2ChromaGpuEngine> gceng;
		size_t gpuFailures = 0;
		std::unique_ptr<TdV2ChromaEngine> ceng;
		FILE* out = nullptr;
		FILE* cdg = nullptr;
		double secs = 0.0;
		size_t processed = 0;
	};

	Config BaseCfg()
	{
		// identical to TdV2RealClipEvalTests makeBaseCfg (the Pass-3..5 "D1_D7 default")
		Config c = MakePreset(Preset::Reference, Mode::On);
		c.sourceBits = 10;
		c.pixelBoundKappa = 1.0;
		c.solverMode = SolverMode::ActiveSetExact;
		c.qualitySignalMode = QualitySignalMode::AlignedSharpnessA2e;
		c.enableA2eEmpiricalPrior = true;
		c.enableBandDependentPool = true;
		c.enableEmpiricalBayesShrinkage = true;
		c.enableTwoFrameSameRoleStatsPool = false;
		c.enableCarryForward = false;
		c.enableAnchoredCarry = false;
		c.enableSmoothWarpVectors = true;
		c.enableHardFbOcclusionGate = true;
		return c;
	}

	// INTENDED OPERATING POINT (owner rule 11-28): what VP-V would run with every TD setting at its default and
	// temporal_detail = on, built through the production mapping (TdV2Settings.h ParseTdV2Settings defaults ->
	// BuildTdV2Config), not hand-assembled: RealTime preset, kappa 1.0, A3 + exact QP, A2e prior, band pooling + EB.
	// sourceBits is the stream's (production: SourcePlanes::SourceBitsOf, G8); 10 for every Step-0 stream.
	Config ProdDefaultCfg()
	{
#ifdef TD_HAS_OPT
		// the renderer's own path (opt track TD-SET-1): profile fields at their defaults, temporal_detail = on
		VpvRenderer::Fields f;
		std::string problem;
		const VpvTdV2Settings::FieldRef* ref = VpvTdV2Settings::Find("temporal_detail");
		if (ref == nullptr || !VpvTdV2Settings::Assign(f, *ref, "on", problem))
			std::fprintf(stderr, "P0_prod: cannot set temporal_detail=on through the field path (%s)\n", problem.c_str());
		Config c = VpvTdV2Settings::ToTdV2Config(f, false);
#else
		TdV2RuntimeSettings st;
		st.mode = Mode::On;
		Config c = BuildTdV2Config(st, false);
#endif
		c.sourceBits = 10;
		return c;
	}

	std::string ConfigDump(const Config& c)
	{
		std::ostringstream o;
		o << "mode=" << static_cast<int>(c.mode) << " preset=" << (c.preset == Preset::RealTime ? "RealTime" : "Reference")
		  << " kappa=" << c.pixelBoundKappa << " joint=" << c.enableJointCrossBandBound
		  << " estimator=" << static_cast<int>(c.estimator) << " solver=" << static_cast<int>(c.solverMode)
		  << " a2e=" << c.enableA2eEmpiricalPrior << " bandDepPool=" << c.enableBandDependentPool
		  << " poolR=" << c.momentPoolRadiusCells << " eb=" << c.enableEmpiricalBayesShrinkage
		  << " twoFrame=" << c.enableTwoFrameSameRoleStatsPool << " carry=" << c.enableCarryForward
		  << " anchored=" << c.enableAnchoredCarry << " longAnchor=" << c.enableLongAnchor << " dpb=" << c.enableDpbDetailBankV2
		  << " lmOnly=" << c.realTimeLmOnly << " smoothWarp=" << c.enableSmoothWarpVectors << " hardFb=" << c.enableHardFbOcclusionGate
		  << " trajDil=" << c.enableTrajectoryMotionDilation << " huber=" << c.enablePerCornerHuber
		  << " huberRenorm=" << c.enableActiveCornerHuberRenorm << " edgeUp=" << c.enableEdgeAwareWeightUpsample
		  << " softClamp=" << c.enableNeighborhoodSoftClamp << " subpixDebias=" << c.enableSubpixelHAttenuationDebias
		  << " region=" << c.enableRegionTailoring << " bokehDelta=" << c.bokehMatchDelta << " deband=" << c.enableRegionDeband
		  << " chromaReuse=" << c.chromaReuseLumaWeights << " lean=" << c.enableLeanChromaLumaReuse
		  << " norm16=" << c.enableNorm16RealTimeBands << " halfChromaL=" << c.enableHalfResChromaL
		  << " phaseA=" << c.enablePhaseATileEarlyOut << " ring=" << c.enableBandRingCache
		  << " bilinear=" << c.enableBilinearHardwareWarp << " roleK=" << c.enableRoleAdaptiveK
		  << " cov K=" << c.enableCoverageAdaptiveK << " auto4k60=" << c.enableAuto4k60SingleRef
		  << " forensicV2=" << c.enableForensicGopPeakV2 << " smoothL4=" << c.enableSmoothLayer4Guard
		  << " skipHbokeh=" << c.skipFineBandInBokeh << " aq=" << c.enableAqStepScaling << " cellProjIt=" << c.cellProjIterations
		  << " sourceBits=" << c.sourceBits << " sourceHz=" << c.sourceHz;
		return o.str();
	}

	// one-factor modifiers on any arm's Config (P0_prod+<mod>...)
	bool ApplyConfigModifier(const std::string& m, Arm& a)
	{
		Config& c = a.cfg;
		if (m == "k2") c.pixelBoundKappa = 2.0;
		else if (m == "k3") c.pixelBoundKappa = 3.0;
		else if (m == "ref") { const Config r = MakePreset(Preset::Reference, c.mode); c.preset = r.preset; c.momentPoolRadiusCells = r.momentPoolRadiusCells; c.enableLongAnchor = r.enableLongAnchor; c.cellProjIterations = r.cellProjIterations; }
		else if (m == "A1") c.estimator = VarianceEstimator::A1_ThreeCorneredHat;
		else if (m == "A2") c.estimator = VarianceEstimator::A2_RoundingCells;
		else if (m == "legacySolver") c.solverMode = SolverMode::LegacyClipRescale;
		else if (m == "1x1") { c.enableBandDependentPool = false; c.enableEmpiricalBayesShrinkage = false; c.enableTwoFrameSameRoleStatsPool = false; c.momentPoolRadiusCells = 0; }
		else if (m == "noEB") c.enableEmpiricalBayesShrinkage = false;
		else if (m == "noBandDep") c.enableBandDependentPool = false;
		else if (m == "noA2e") c.enableA2eEmpiricalPrior = false;
		else if (m == "twoFrame") c.enableTwoFrameSameRoleStatsPool = true;
		else if (m == "anchored") c.enableAnchoredCarry = true;
		else if (m == "dpb") { c.enableAnchoredCarry = true; c.enableDpbDetailBankV2 = true; }
		else if (m == "lmOnly") c.realTimeLmOnly = true;
		else if (m == "reuse") { c.chromaReuseLumaWeights = true; a.chroma = true; }
		else if (m == "region") { c.enableRegionTailoring = true; c.bokehMatchDelta = kBokehMatchDeltaNormal; c.enableRegionDeband = true; }
		else if (m == "noSmoothWarp") c.enableSmoothWarpVectors = false;
		else if (m == "noHardFb") c.enableHardFbOcclusionGate = false;
		else if (m == "noTrajDil") c.enableTrajectoryMotionDilation = false;
		else if (m == "noHuber") c.enablePerCornerHuber = false;
		else if (m == "huberRenorm") c.enableActiveCornerHuberRenorm = true;
		else if (m == "edgeUp") c.enableEdgeAwareWeightUpsample = true;
		else if (m == "softClamp") c.enableNeighborhoodSoftClamp = true;
		else if (m == "subpix") c.enableSubpixelHAttenuationDebias = true;
		else if (m == "noJoint") c.enableJointCrossBandBound = false;
		else if (m == "4k60") ApplyRealTime4k60Speedups(c);
		else if (m.rfind("rs", 0) == 0 && m.size() > 2 && std::isupper(static_cast<unsigned char>(m[2])))
		{
			static const char* kSets[] = { "", "rsP1", "rsN1", "rsP2", "rsP4", "rsA4", "rsK4", "rsK4a4", "rsN2a4", "rsAdj4", "rsAdj2",
			                               "rsCarry", "rsCarryD", "rsCarryBest", "rsFwd", "rsBlendCarry", "rsBlendBest", "rsMix4", "rsMix3", "rsNear2" };
			int found = 0;
			for (int i = 1; i < static_cast<int>(sizeof(kSets) / sizeof(kSets[0])); ++i) if (m == kSets[i]) found = i;
			if (found == 0) return false;
			a.refSet = found;
		}
		else if (m == "allF") a.allFrames = true;
		else if (m.size() == 5 && m.rfind("kb", 0) == 0 && std::isdigit(static_cast<unsigned char>(m[2])) && std::isdigit(static_cast<unsigned char>(m[3])) &&
		         std::isdigit(static_cast<unsigned char>(m[4])))
		{
			for (int b = 0; b < 3; ++b) a.oo.bandK[b] = m[2 + b] - '0'; // oracle arms: per-band K (L, M, H)
		}
		else if (m == "pool3") a.oo.ringR = 1;                      // oracle arms: 3 x 3-cell statistics (centre included)
		else if (m == "loco") { a.oo.ringR = 1; a.oo.loco = true; } // oracle arms: leave-one-cell-out (8 neighbours only)
		else if (m.rfind("wc", 0) == 0 && m.size() > 2 && std::isdigit(static_cast<unsigned char>(m[2]))) a.oo.wCellPx = std::atoi(m.c_str() + 2);
		else if (m == "refsAll") a.refsAll = true;
		else if (m == "refsAllT") { a.refsAll = true; a.refsAllTargets = true; }
		else if (m == "noCamH") a.noCamH = true;
		else if (m == "focusMap") a.focusMap = 1;
		else if (m == "focusTrue") a.focusMap = 2;
		else if (m == "explDef") a.explDef = 1;
		else if (m == "explDefTrue") a.explDef = 2;
		else if (m == "bokehMatch") c.bokehMatchDelta = kBokehMatchDeltaNormal;
		else if (m == "lmDefocus") a.oo.lmDefocus = true;
		else if (m == "blindRefs") a.trueRefs = false; // ORP_* oracle on the detector's roles (intended inputs) instead of true peaks
		// band sweep (oracle arms only; checked in MakeArm): xf<sigma> M/H crossover, xb<sigma> L/M crossover, bL / bLM / bLMH
		// band permission, hg<k> H only above k x the cell's retained grain variance
		else if (m.size() > 2 && m.rfind("xf", 0) == 0) a.oo.sigmaFine = std::atof(m.c_str() + 2);
		else if (m.size() > 2 && m.rfind("xb", 0) == 0) a.oo.sigmaBase = std::atof(m.c_str() + 2);
		else if (m == "bL") a.oo.bandMask = 1;
		else if (m == "bLM") a.oo.bandMask = 3;
		else if (m == "bLMH") a.oo.bandMask = 7;
		else if (m.size() > 2 && m.rfind("hg", 0) == 0) a.oo.hGrainK = std::atof(m.c_str() + 2);
		else if (m.size() > 6 && m.rfind("lmDark", 0) == 0) a.oo.lmDarkPct = std::atof(m.c_str() + 6); // H off on dark cells (received mean < p % of range)
		else if (m == "blindC") a.oo.blindC = true; // oracle arms: c from the received statistics only (no master)
		else if (m == "eqSplit") a.oo.eqSplit = true; // oracle arms: equal weights across the active references (import amount only)
		else if (m == "l4") a.oo.l4 = true; // oracle arms: the engine's Layer-4 grain rule on the oracle output (checked in MakeArm)
		// TD-GA (design items 1 + 3): gate relaxation on blind alignment evidence, the calibrated amount, the feature dump
		else if (m.size() > 3 && m.rfind("grF", 0) == 0) a.oo.grFbPx = std::atof(m.c_str() + 3);
		else if (m.size() > 4 && m.rfind("grRa", 0) == 0) { a.oo.grResK = std::atof(m.c_str() + 4); a.oo.grAbsOnly = true; }
		else if (m.size() > 3 && m.rfind("grR", 0) == 0) a.oo.grResK = std::atof(m.c_str() + 3);
		else if (m == "grOr") a.oo.grOr = true;
		else if (m.size() > 6 && m.rfind("grBand", 0) == 0) a.oo.grBandMask = std::atoi(m.c_str() + 6);
		else if (m.size() > 4 && m.rfind("calC", 0) == 0)
		{
			GaCalModel cm;
			const std::string path = g_gaCalDir + "\\" + m.substr(4) + ".txt";
			if (!cm.Load(path)) { std::fprintf(stderr, "calC: cannot load %s\n", path.c_str()); return false; }
			g_gaCal.push_back(cm);
			a.oo.calModel = static_cast<int>(g_gaCal.size()) - 1;
		}
		else if (m == "fdump") a.gaDump = true;
		else if (m == "gt") a.gt = true; // dump the output luma of the grain tiles (<out>\grain_regions.txt) per window frame
#ifdef TD_HAS_FABLE
		else if (m == "fable" || m == "fableFull" || m == "fableMin")
		{
			c.estimator = VarianceEstimator::FableEnergy;
			c.fableForm = (m == "fableFull") ? FableForm::Full : (m == "fableMin" ? FableForm::MinGuarded : FableForm::Antisymmetric);
		}
#endif
#ifdef TD_HAS_BOKEH
		// package B (r2/td-bokeh 169665880, design note C1-C3): one factor each on the P0 Config
		else if (m == "focusFeed") c.enableFocusStandInFeed = true;              // engine's own focus stand-in -> skipFineBandInBokeh
		else if (m == "lowMid") c.bokehMode = BokehMode::LowMidCellOnly;         // explicit bokeh keeps L + M, never H
		else if (m == "keepMid") c.bokehMatchKeepsMid = true;                    // with +bokehMatch: out-of-focus cell keeps M
		else if (m == "noChromaRackFb") { c.enableChromaRackFocusFallback = false; a.chroma = true; } // CHR-MEDIUM-3 off
#endif
#ifdef TD_HAS_PARITY
		// package G (r2/td-parity 9e0c31231): SC-05 CPU twin switch and the luma-to-chroma focus-change handoff
		else if (m == "noHalfResSplit") c.enableHalfResLowBandSplit = false;  // CPU RealTime splits L / D3 at full resolution (pre-G)
		else if (m == "chromaFollowsLuma") { c.chromaFollowsLumaFocusChange = true; a.chroma = true; } // CHR-MEDIUM-3 (b)
#endif
		else return false;
		return true;
	}

	bool MakeArm(const std::string& spec, Arm& a)
	{
		// spec = name[+true][+chroma][+cdiag]
		std::vector<std::string> parts = Split(spec, '+');
		if (parts.empty()) return false;
		a.name = spec;
		std::vector<std::string> mods;
		const std::string n = parts[0];
		for (size_t i = 1; i < parts.size(); ++i)
		{
			if (parts[i] == "true") a.trueRefs = true;
			else if (parts[i] == "adj") a.adjRefs = true;
			else if (parts[i] == "gpu") a.gpu = true;
			else if (parts[i] == "box444") { a.boxFmt = 444; a.chroma = true; }
			else if (parts[i] == "box444u") { a.boxFmt = 444; a.boxUnidentified = true; a.chroma = true; }
			else if (parts[i] == "box422") { a.boxFmt = 422; a.chroma = true; }
			else if (parts[i] == "chroma") a.chroma = true;
			else if (parts[i] == "cor") a.chromaOracle = true; // oracle arms: also run the chroma ceiling (checked below)
			else if (parts[i] == "cdiag") a.cdiag = true;
			else if (parts[i] == "c2x2") a.c2x2 = true;
			else if (parts[i] == "ctr") a.ctr = true;
			else mods.push_back(parts[i]);  // config modifiers, applied after the base arm (below)
		}
		Config k2 = BaseCfg(); k2.pixelBoundKappa = 2.0;
		Config k3 = BaseCfg(); k3.pixelBoundKappa = 3.0;
		a.kind = ArmKind::Engine;
		if (n == "Off") { a.cfg = MakePreset(Preset::Reference, Mode::Off); }
		else if (n == "P0_prod") { a.cfg = ProdDefaultCfg(); a.intended = true; }
		else if (n == "B1_default_k1") a.cfg = BaseCfg();
		else if (n == "B2_default_k2") a.cfg = k2;
		else if (n == "B3_default_k3") a.cfg = k3;
		else if (n == "B4_A1_k2") { a.cfg = k2; a.cfg.estimator = VarianceEstimator::A1_ThreeCorneredHat; }
		else if (n == "B5_A2e_k2") { a.cfg = k2; a.cfg.estimator = VarianceEstimator::A2_RoundingCells; }
		else if (n == "B8_legacySolver_k2") { a.cfg = k2; a.cfg.solverMode = SolverMode::LegacyClipRescale; }
		else if (n == "B9_1x1_k2") { a.cfg = k2; a.cfg.enableBandDependentPool = false; a.cfg.enableEmpiricalBayesShrinkage = false; a.cfg.momentPoolRadiusCells = 0; }
		else if (n == "A_pool0_k2") { a.cfg = k2; a.cfg.enableBandDependentPool = false; a.cfg.momentPoolRadiusCells = 0; }
		else if (n == "A_ebOff_k2") { a.cfg = k2; a.cfg.enableEmpiricalBayesShrinkage = false; }
		else if (n == "A_bandDepOff_k2") { a.cfg = k2; a.cfg.enableBandDependentPool = false; }
		else if (n == "B10_twoFrame_k2") { a.cfg = k2; a.cfg.enableTwoFrameSameRoleStatsPool = true; }
		else if (n == "B11_anchored_k2") { a.cfg = k2; a.cfg.enableAnchoredCarry = true; }
		else if (n == "B12_chromaReuse_k2") { a.cfg = k2; a.cfg.chromaReuseLumaWeights = true; a.chroma = true; }
		else if (n == "B14_region_k1" || n == "B15_region_k2" || n == "B16_region_k3")
		{
			a.cfg = (n == "B14_region_k1") ? BaseCfg() : (n == "B15_region_k2" ? k2 : k3);
			a.cfg.enableRegionTailoring = true; a.cfg.bokehMatchDelta = kBokehMatchDeltaNormal; a.cfg.enableRegionDeband = true;
		}
		else if (n == "B17_dpb_k2") { a.cfg = k2; a.cfg.enableAnchoredCarry = true; a.cfg.enableDpbDetailBankV2 = true; }
		else if (n == "B18_rt_lm_k2")
		{
			a.cfg = MakePreset(Preset::RealTime, Mode::On); a.cfg.sourceBits = 10; a.cfg.pixelBoundKappa = 2.0; a.cfg.realTimeLmOnly = true;
		}
#ifdef TD_HAS_FABLE
		// Fable's antisymmetric band-energy estimator (rulings s5; opt track r2/td-opt), 1x1 statistics, three forms
		else if (n == "F_anti_k2" || n == "F_full_k2" || n == "F_min_k2" || n == "F_anti_k1" || n == "F_anti_k3")
		{
			a.cfg = (n == "F_anti_k1") ? BaseCfg() : (n == "F_anti_k3" ? k3 : k2);
			a.cfg.estimator = VarianceEstimator::FableEnergy;
			a.cfg.fableForm = (n == "F_full_k2") ? FableForm::Full : (n == "F_min_k2" ? FableForm::MinGuarded : FableForm::Antisymmetric);
			a.cfg.enableBandDependentPool = false;
			a.cfg.momentPoolRadiusCells = 0;
		}
#endif
		else if (n == "OR_same") { a.kind = ArmKind::OracleConvex; a.cfg = k3; a.oo = OracleOpts{ true, true, 3.0 }; }
		else if (n == "OR_true") { a.kind = ArmKind::OracleConvex; a.cfg = k3; a.oo = OracleOpts{ true, true, 3.0 }; a.trueRefs = true; }
		else if (n == "OR_true_ungated") { a.kind = ArmKind::OracleConvex; a.cfg = k3; a.oo = OracleOpts{ false, true, 3.0 }; a.trueRefs = true; a.chromaOracle = true; }
		else if (n == "OR_true_nosplit") { a.kind = ArmKind::OracleConvex; a.cfg = k3; a.oo = OracleOpts{ false, false, 3.0 }; a.trueRefs = true; }
		else if (n == "LS_true_cv") { a.kind = ArmKind::OracleLs; a.cfg = k3; a.trueRefs = true; }
		else if (n == "OR_blind_ungated") { a.kind = ArmKind::OracleConvex; a.cfg = k3; a.oo = OracleOpts{ false, true, 3.0 }; a.chromaOracle = true; }
		else if (n == "OR_adj_ungated") { a.kind = ArmKind::OracleConvex; a.cfg = k3; a.oo = OracleOpts{ false, true, 3.0 }; a.adjRefs = true; a.chromaOracle = true; }
		else if (n == "LS_adj_cv") { a.kind = ArmKind::OracleLs; a.cfg = k3; a.adjRefs = true; }
		// engine-like oracle split into its parts, true peaks, at the production default config (P0: kappa 1, RealTime
		// pooling) - which part of the engine's structure costs the ceiling
		else if (n.rfind("ORP_", 0) == 0)
		{
			a.kind = ArmKind::OracleConvex; a.trueRefs = true; a.cfg = ProdDefaultCfg(); a.intended = true;
			OracleOpts o{ true, true, a.cfg.pixelBoundKappa };
			if (n == "ORP_all") {}
			else if (n == "ORP_none") o.engineLike = false;
			else if (n == "ORP_noGate") { o.gate = false; o.focus = false; }
			else if (n == "ORP_noMotionGate") o.gate = false;
			else if (n == "ORP_noFocus") o.focus = false;
			else if (n == "ORP_noPool") o.pool = false;
			else if (n == "ORP_noHuber") o.huber = false;
			else if (n == "ORP_noBound") o.bound = false;
			else if (n == "ORP_gateOnly") { o.pool = false; o.huber = false; o.bound = false; }
			else if (n == "ORP_poolOnly") { o.gate = false; o.focus = false; o.huber = false; o.bound = false; }
			else if (n == "ORP_huberOnly") { o.gate = false; o.focus = false; o.pool = false; o.bound = false; }
			else if (n == "ORP_boundOnly") { o.gate = false; o.focus = false; o.pool = false; o.huber = false; }
			else return false;
			a.oo = o;
		}
		else return false;
		for (const std::string& m : mods)
		{
			if (!ApplyConfigModifier(m, a)) return false;
			if (a.kind == ArmKind::OracleConvex && (m == "k2" || m == "k3")) a.oo.kappa = a.cfg.pixelBoundKappa;
		}
		const bool sweep = a.oo.CustomSplit() || a.oo.bandMask != 7 || a.oo.hGrainK > 0.0 || a.oo.l4 || a.oo.eqSplit || a.oo.lmDarkPct > 0.0 || a.oo.blindC ||
		                   a.oo.bandK[0] >= 0 || a.oo.bandK[1] >= 0 || a.oo.bandK[2] >= 0 || a.oo.ringR > 0 ||
		                   a.oo.grFbPx > 0.0 || a.oo.grResK > 0.0 || a.oo.calModel >= 0 || a.gaDump;
		if (sweep && a.kind != ArmKind::OracleConvex) return false; // the engine's split is the U2 table: oracle arms only
		if (a.chromaOracle && a.kind != ArmKind::OracleConvex) return false; // +cor: oracle arms only
		// ceiling robustness: reference sets / all frames on the intended oracle (ORP_*) only; finer weight cells on the
		// UNSTRUCTURED ceiling only (ORP_none: no gates / pools, whose 16-px statistics would not match) and not with the
		// per-cell band rules that read 16-px cell state (hg / lmDark / l4)
		if ((a.refSet != 0 || a.allFrames) && !(a.kind == ArmKind::OracleConvex && a.intended)) return false;
		if (a.oo.wCellPx != 0)
		{
			if (!(a.kind == ArmKind::OracleConvex && !a.oo.engineLike)) return false;
			if (a.oo.wCellPx != 4 && a.oo.wCellPx != 8 && a.oo.wCellPx != 16) return false;
			if (a.oo.hGrainK > 0.0 || a.oo.lmDarkPct > 0.0 || a.oo.l4) return false;
		}
		if (a.oo.CustomSplit())
		{
			const double sF = a.oo.sigmaFine > 0.0 ? a.oo.sigmaFine : VpUnit::BandFromBase::kSigmaFine;
			const double sB = a.oo.sigmaBase > 0.0 ? a.oo.sigmaBase : VpUnit::BandFromBase::kSigmaBase;
			if (!(sF > 0.0 && sB > sF)) return false;
		}
		return true;
	}
} // namespace

int main(int argc, char** argv)
{
	if (argc < 2)
	{
		std::fprintf(stderr, "usage: td_step0_harness <harness.cfg>\n");
		return 2;
	}
	KeyValues cfgKv;
	if (!cfgKv.Load(argv[1])) { std::fprintf(stderr, "cannot read %s\n", argv[1]); return 2; }
	const std::string ffmpeg = cfgKv.S("ffmpeg", "D:\\tools\\ffmpeg\\bin\\ffmpeg.exe");
	const std::string masterPath = cfgKv.S("master"), encPath = cfgKv.S("encoded"), outDir = cfgKv.S("out");
	const bool av1 = cfgKv.I("codec_av1", 0) != 0, masterAv1 = cfgKv.I("master_av1", 0) != 0;
	const int W = cfgKv.I("width"), H = cfgKv.I("height");
	const double fps = cfgKv.D("fps", 24.0);
	const int decodeFrom = cfgKv.I("decode_from"), engineFrom = cfgKv.I("engine_from");
	const int winStart = cfgKv.I("window_start"), winLen = cfgKv.I("window_len");
	const int winEnd = winStart + winLen;
	const int cellPx = kCanonicalBlockPx;
	const int cw = (W + cellPx - 1) / cellPx, ch = (H + cellPx - 1) / cellPx;
	const size_t nCells = static_cast<size_t>(cw) * ch;
	const int lastNeeded = winEnd - 1 + kContractAheadCeiling;
	const std::vector<std::string> armSpecs = Split(cfgKv.S("arms"), ',');
	g_gaCalDir = cfgKv.S("cal_dir", g_gaCalDir); // TD-GA +calC<tag>: <cal_dir>\<tag>.txt

	// ---- frames.csv (labels from prep: true peaks / refs)
	std::map<int, std::array<int, 3>> truth; // idx -> {truePeak, truePrev, trueNext}
	std::map<int, char> frameType;           // idx -> encoder / decoder picture type (I, P, B = referenced B, b)
	{
		std::ifstream f(cfgKv.S("frames_csv"));
		std::string line;
		std::getline(f, line);
		while (std::getline(f, line))
		{
			auto c = SplitCsvRow(line);
			if (c.size() < 11) continue;
			truth[std::atoi(c[0].c_str())] = { std::atoi(c[7].c_str()), std::atoi(c[8].c_str()), std::atoi(c[9].c_str()) };
			frameType[std::atoi(c[0].c_str())] = c[2].empty() ? '?' : c[2][0];
		}
	}
	auto isTruePeak = [&](int t) { auto it = truth.find(t); return it != truth.end() && it->second[0] != 0; };
	auto truePrev = [&](int t) { auto it = truth.find(t); return it == truth.end() ? -1 : it->second[1]; };
	auto trueNext = [&](int t) { auto it = truth.find(t); return it == truth.end() ? -1 : it->second[2]; };

	std::FILE* logf = std::fopen((outDir + "\\harness.log").c_str(), "a");
	std::mutex logMu;
	auto LOG = [&](const char* fmt, auto... args)
	{
		std::lock_guard<std::mutex> lk(logMu);
		char buf[1024];
		std::snprintf(buf, sizeof(buf), fmt, args...);
		std::fprintf(stdout, "%s\n", buf); std::fflush(stdout);
		if (logf) { std::fprintf(logf, "%s\n", buf); std::fflush(logf); }
	};
	LOG("td_step0_harness: %s | %dx%d %.3f fps | decode_from %d engine_from %d window %d-%d | arms %s",
	    encPath.c_str(), W, H, fps, decodeFrom, engineFrom, winStart, winEnd - 1, cfgKv.S("arms").c_str());

	const int nThreads = (std::max)(1, cfgKv.I("threads", 1));
	// run n independent tasks on nThreads threads (tasks must not share mutable state)
	auto parallelFor = [&](int n, const std::function<void(int)>& fn)
	{
		if (nThreads <= 1 || n <= 1) { for (int i = 0; i < n; ++i) fn(i); return; }
		std::atomic<int> next{ 0 };
		std::vector<std::thread> th;
		for (int k = 0; k < (std::min)(nThreads, n); ++k)
			th.emplace_back([&]() { for (int i = next++; i < n; i = next++) fn(i); });
		for (auto& x : th) x.join();
	};
	// ================================================================ PASS 0: U7 cuts (shared judge, received luma)
	TdV2::EvalInputs::CutDetector cuts;
	{
		const std::string cutsPath = outDir + "\\cuts.csv";
		std::ifstream cf(cutsPath);
		if (cf.good())
		{
			std::string line; std::getline(cf, line);
			while (std::getline(cf, line)) { auto c = Split(line, ','); if (c.size() >= 2) cuts.SetKnown(static_cast<uint64_t>(std::atoll(c[0].c_str())), std::atoi(c[1].c_str()) != 0); }
		}
		else
		{
			const auto t0c = Clock::now();
			PipeDecoder dec;
			if (!dec.Open(ffmpeg, encPath, av1, W, H)) { LOG("cannot open %s", encPath.c_str()); return 3; }
			TdV2Plane y(W, H, 0.0);
			for (int t = 0; t <= lastNeeded + 1; ++t)
			{
				Raw10 raw;
				if (!dec.Next(raw)) break;
				if (t < decodeFrom - kContractBackRefs - 1) continue;
				for (size_t i = 0; i < y.v.size(); ++i) y.v[i] = raw.y[i];
				cuts.Push(static_cast<uint64_t>(t), y, 10);
			}
			dec.Close();
			std::FILE* cfo = std::fopen(cutsPath.c_str(), "w");
			std::fprintf(cfo, "idx,cut\n");
			int nCut = 0;
			for (const auto& kv : cuts.All()) { std::fprintf(cfo, "%llu,%d\n", static_cast<unsigned long long>(kv.first), kv.second ? 1 : 0); nCut += kv.second ? 1 : 0; }
			std::fclose(cfo);
			LOG("pass0: U7 cut judge over %zu frames: %d cut(s) in %.1f s", cuts.All().size(), nCut, Secs(t0c));
		}
	}
	auto cutBetween = [&](int a, int b) // a cut at any frame s with a < s <= b (a reference at a must not serve b)
	{
		if (a > b) std::swap(a, b);
		for (int s2 = a + 1; s2 <= b; ++s2) if (cuts.CutAt(static_cast<uint64_t>(s2))) return true;
		return false;
	};

	// ================================================================ PASS 1: blind roles (production detector)
	const std::string rolesPath = outDir + "\\blind_roles.csv";
	std::map<int, int> blindRole;   // idx -> QualityPattern::FrameRole as int
	std::map<int, double> blindScore;
	// Role source (TD lead 11-28 late, brief F prerequisite): aligned = the production AlignedSharpness detector (default,
	// unchanged); forensic_v2 = the same TdV2FrameRoleDetector with the Pass-3B ForensicPeakV2 cues and the cadence lock
	// (FR ForensicPeakV2Config; Config enableForensicGopPeakV2 / enablePeakV2CadenceLock, OFF in every preset, no VP-V key);
	// forensic_v2_nolock = the cues without the lock. The cues get the warped t-1 (raw + clean) and the warped t+1 (clean)
	// through the harness motion stand-in; no reference across a U7 cut. The source is recorded next to the roles file.
	const std::string roleSource = cfgKv.S("role_source", "aligned");
	ForensicPeakV2Config forensicCfg;
	if (roleSource == "forensic_v2" || roleSource == "forensic_v2_nolock")
	{
		forensicCfg.enableForensicGopPeakV2 = true;
		forensicCfg.enableCadenceLock = (roleSource == "forensic_v2");
	}
#ifdef TD_HAS_ROLES
	// coder F's repair (r2/td-roles c030687c6) at its recommended point: harmonic period resolution, 128-sample lock
	// history, cadence peak arbitration, phase-correct temporal cues (late-Peak relocation); IDR seed and hysteresis off
	else if (roleSource == "forensic_v2_rep" || roleSource == "forensic_v2_rep_no6")
	{
		forensicCfg.enableForensicGopPeakV2 = true;
		forensicCfg.enableCadenceLock = true;
		forensicCfg.enableHarmonicPeriodResolution = true;
		forensicCfg.cadenceHistorySamples = 128;
		forensicCfg.enableCadencePeakArbitration = true;
		forensicCfg.enablePhaseCorrectTemporalCues = (roleSource == "forensic_v2_rep"); // _no6: F's items 1-4 without item 6
	}
#endif
	else if (roleSource != "aligned") { LOG("unknown role_source '%s' (aligned | forensic_v2 | forensic_v2_nolock | forensic_v2_rep | forensic_v2_rep_no6 with TD_HAS_ROLES)", roleSource.c_str()); return 2; }
	const bool forensic = forensicCfg.enableForensicGopPeakV2;
	const std::string roleSrcPath = outDir + "\\blind_roles.src";
	{
		std::ifstream rf(rolesPath);
		std::string had = "aligned";
		{ std::ifstream sf(roleSrcPath); if (sf.good()) std::getline(sf, had); }
		if (rf.good() && had != roleSource) { LOG("pass1: %s was made with role_source %s, this run asks for %s: remove it or use another run folder", rolesPath.c_str(), had.c_str(), roleSource.c_str()); return 2; }
		if (rf.good())
		{
			std::string line; std::getline(rf, line);
			while (std::getline(rf, line)) { auto c = Split(line, ','); if (c.size() >= 3) { blindRole[std::atoi(c[0].c_str())] = std::atoi(c[1].c_str()); blindScore[std::atoi(c[0].c_str())] = std::atof(c[2].c_str()); } }
			LOG("pass1: reused %s (%zu frames)", rolesPath.c_str(), blindRole.size());
		}
	}
	if (blindRole.empty())
	{
		const auto t0 = Clock::now();
		PipeDecoder dec;
		if (!dec.Open(ffmpeg, encPath, av1, W, H)) { LOG("cannot open %s", encPath.c_str()); return 3; }
		TdV2NonBlockStepEstimator nonBlockEst;
		AlignedSharpnessTracker tracker;
		TdV2FrameRoleDetector det(2, forensicCfg);
		std::map<int, QualityPattern::Record> recs;
		int nCadenceLocked = 0, nCadencePromoted = 0, nPostCutSeeded = 0, nForensicValid = 0;
		std::map<int, int> lockedPeriods;
		auto record = [&](const FrameRoleDecision& d)
		{
			for (const auto& fl : d.flushedBeforeCut) if (fl.produced) recs[static_cast<int>(fl.record.seq)] = fl.record;
			if (d.produced) recs[static_cast<int>(d.record.seq)] = d.record;
			if (d.cadenceLocked) { ++nCadenceLocked; ++lockedPeriods[d.lockedGopPeriod]; }
			if (d.cadencePromotedPeak) ++nCadencePromoted;
			if (d.postCutIFrameSeeded) ++nPostCutSeeded;
		};
		// Heavy per-frame work (grain split, motion t -> t-1, warp, bands, cell energies) runs in parallel batches;
		// the stateful parts (non-block summary, sharpness tracker, role detector) stay strictly sequential.
		struct P1 { std::shared_ptr<FrameData> fd; bool hasPrev = false; CellMotionField mv; std::vector<double> cM, cH, pM, pH; std::vector<uint8_t> trust; ForensicFrameSignals fs; };
		const int B = (std::max)(1, nThreads * 2);
		std::vector<double> p1, p2; // raw luma of t-1, t-2
		std::shared_ptr<FrameData> prev;
		// forensic_v2: frame t's cues need t+1, so the last frame of a batch waits for the next batch (pending)
		std::unique_ptr<P1> pending;
		std::shared_ptr<FrameData> pendingPrev;
		auto computeForensic = [&](P1& b, const FrameData* pv, const FrameData* nx)
		{
			const FrameData& fd = *b.fd;
			const bool prevOk = pv != nullptr && b.hasPrev && !cuts.CutAt(static_cast<uint64_t>(fd.idx));
			const bool nextOk = nx != nullptr && !cuts.CutAt(static_cast<uint64_t>(nx->idx));
			TdV2Plane pwRaw, pwClean, nwClean;
			std::vector<uint8_t> v1, v2, v3;
			if (prevOk)
			{
				WarpCleanReference(pv->recvY, fd.recvY, ActiveRect::Full(W, H), b.mv.vx, b.mv.vy, cw, ch, cellPx, pwRaw, v1,
				                   nullptr, &b.mv.valid, &b.mv.cls, nullptr, nullptr, true);
				WarpCleanReference(pv->clean, fd.clean, ActiveRect::Full(W, H), b.mv.vx, b.mv.vy, cw, ch, cellPx, pwClean, v2,
				                   nullptr, &b.mv.valid, &b.mv.cls, nullptr, nullptr, true);
			}
			if (nextOk)
			{
				const CellMotionField mn = EstimateFbMotion(fd.clean, nx->clean, cellPx, 16);
				WarpCleanReference(nx->clean, fd.clean, ActiveRect::Full(W, H), mn.vx, mn.vy, cw, ch, cellPx, nwClean, v3,
				                   nullptr, &mn.valid, &mn.cls, nullptr, nullptr, true);
			}
			b.fs = ComputeForensicFrameSignals(forensicCfg, fd.recvY.v.data(), prevOk ? pwRaw.v.data() : nullptr, fd.clean.v.data(),
			                                   prevOk ? pwClean.v.data() : nullptr, nextOk ? nwClean.v.data() : nullptr, W, H,
			                                   fd.retGrain.data(), 0.0, cellPx, 10);
		};
		auto pushOne = [&](P1& b) // the sequential, stateful part, strictly in display order
		{
			const double* pp1 = p1.empty() ? nullptr : p1.data();
			const double* pp2 = p2.empty() ? nullptr : p2.data();
			const CodingGridSummary nb = nonBlockEst.MeasureWithOverlay(b.fd->recvY.v.data(), pp1, pp2, W, H, 10, nullptr, cellPx, nullptr);
			AlignedSharpnessSummary as;
			as.exactCopyFracPrev1 = nb.exactCopyFracPrev1;
			as.exactCopyFracPrev2 = nb.exactCopyFracPrev2;
			if (b.hasPrev)
				as = MeasureAlignedSharpnessFromCellEnergies(b.cM, b.cH, b.pM, b.pH, b.mv.vx, b.mv.vy, b.trust, nullptr, &b.fd->retGrain, 10,
				                                             nb.exactCopyFracPrev1, nb.exactCopyFracPrev2);
			FrameRoleEvidence ev = tracker.PushPairAndBuildEvidence(static_cast<uint64_t>(b.fd->idx), as, nullptr,
			                                                        cuts.CutAt(static_cast<uint64_t>(b.fd->idx)), false, 10);
			if (forensic)
			{
				ev.ApplyForensicSignals(b.fs);
				if (b.fs.valid) ++nForensicValid;
			}
			record(det.PushAndClassify(ev));
			p2 = p1; p1 = b.fd->recvY.v;
		};
		int t = 0;
		bool eof = false;
		while (!eof && t <= lastNeeded)
		{
			std::vector<Raw10> raws;
			std::vector<int> idxs;
			while (static_cast<int>(raws.size()) < B && t <= lastNeeded)
			{
				Raw10 raw;
				if (!dec.Next(raw)) { eof = true; break; }
				if (t >= decodeFrom) { raws.push_back(std::move(raw)); idxs.push_back(t); }
				++t;
			}
			const int n = static_cast<int>(raws.size());
			if (n == 0) continue;
			std::vector<P1> batch(static_cast<size_t>(n));
			parallelFor(n, [&](int i) { batch[i].fd = MakeFrame(idxs[i], raws[i], W, H, cellPx); });
			parallelFor(n, [&](int i)
			{
				const FrameData* pv = (i == 0) ? prev.get() : batch[i - 1].fd.get();
				if (pv == nullptr) return;
				P1& b = batch[i];
				const FrameData& fd = *b.fd;
				b.hasPrev = true;
				b.mv = EstimateFbMotion(fd.clean, pv->clean, cellPx, 16);
				TdV2Plane warped; std::vector<uint8_t> valid;
				WarpCleanReference(pv->clean, fd.clean, ActiveRect::Full(W, H), b.mv.vx, b.mv.vy, cw, ch, cellPx, warped, valid,
				                   nullptr, &b.mv.valid, &b.mv.cls, nullptr, nullptr, true);
				const ThreeBandPlanes pb = DecomposeActiveBands(warped, ActiveRect::Full(W, H), nullptr);
				const ThreeBandPlanes cb = DecomposeActiveBands(fd.clean, ActiveRect::Full(W, H), nullptr);
				b.cM.assign(nCells, 0.0); b.cH.assign(nCells, 0.0); b.pM.assign(nCells, 0.0); b.pH.assign(nCells, 0.0);
				for (int cy = 0; cy < ch; ++cy)
					for (int cx = 0; cx < cw; ++cx)
					{
						const size_t ci = static_cast<size_t>(cy) * cw + cx;
						double a = 0, bb = 0, c = 0, d = 0; size_t m = 0;
						for (int y = cy * cellPx; y < (std::min)(H, (cy + 1) * cellPx); ++y)
							for (int x = cx * cellPx; x < (std::min)(W, (cx + 1) * cellPx); ++x)
							{
								const size_t q = static_cast<size_t>(y) * W + x;
								if (!valid[q]) continue;
								a += cb.M.v[q] * cb.M.v[q]; bb += cb.H.v[q] * cb.H.v[q];
								c += pb.M.v[q] * pb.M.v[q]; d += pb.H.v[q] * pb.H.v[q]; ++m;
							}
						if (m) { b.cM[ci] = a / m; b.cH[ci] = bb / m; b.pM[ci] = c / m; b.pH[ci] = d / m; }
					}
				b.trust = b.mv.valid;
				for (size_t k = 0; k < nCells; ++k) if (b.mv.fbErrorPx[k] > 1.0) b.trust[k] = 0u;
			});
			const bool lastBatch = eof || t > lastNeeded;
			if (forensic)
			{
				struct FJ { P1* b; const FrameData* pv; const FrameData* nx; };
				std::vector<FJ> jobs;
				if (pending) jobs.push_back({ pending.get(), pendingPrev.get(), batch[0].fd.get() });
				for (int i = 0; i < n; ++i)
				{
					if (i + 1 == n && !lastBatch) continue; // its t+1 comes with the next batch
					jobs.push_back({ &batch[i], (i == 0) ? prev.get() : batch[i - 1].fd.get(), (i + 1 < n) ? batch[i + 1].fd.get() : nullptr });
				}
				parallelFor(static_cast<int>(jobs.size()), [&](int j) { computeForensic(*jobs[j].b, jobs[j].pv, jobs[j].nx); });
			}
			if (pending) { pushOne(*pending); pending.reset(); pendingPrev.reset(); }
			const std::shared_ptr<FrameData> lastFd = batch[n - 1].fd;
			for (int i = 0; i < n; ++i)
			{
				if (forensic && i + 1 == n && !lastBatch)
				{
					pendingPrev = (i == 0) ? prev : batch[i - 1].fd;
					pending = std::make_unique<P1>(std::move(batch[i]));
					break;
				}
				pushOne(batch[i]);
			}
			prev = lastFd;
		}
		if (pending)
		{
			// the stream ended at a batch boundary: the pending frame has no t+1
			computeForensic(*pending, pendingPrev.get(), nullptr);
			pushOne(*pending);
			pending.reset();
		}
		for (const auto& d : det.FlushEndOfStream()) if (d.produced) recs[static_cast<int>(d.record.seq)] = d.record;
		dec.Close();
		std::FILE* rf = std::fopen(rolesPath.c_str(), "w");
		std::fprintf(rf, "idx,role,score\n");
		for (int i = decodeFrom; i < t; ++i)
		{
			const auto it = recs.find(i);
			const int role = (it == recs.end()) ? static_cast<int>(QualityPattern::FrameRole::Unknown) : static_cast<int>(it->second.role);
			const double score = (it == recs.end()) ? 0.0 : static_cast<double>(it->second.score);
			blindRole[i] = role; blindScore[i] = score;
			std::fprintf(rf, "%d,%d,%.6f\n", i, role, score);
		}
		std::fclose(rf);
		if (std::FILE* sf = std::fopen(roleSrcPath.c_str(), "w")) { std::fprintf(sf, "%s\n", roleSource.c_str()); std::fclose(sf); }
		LOG("pass1: blind roles for %d frames in %.1f s (role_source %s)", t - decodeFrom, Secs(t0), roleSource.c_str());
		if (forensic)
		{
			std::string per;
			for (const auto& kv : lockedPeriods) per += " " + std::to_string(kv.first) + ":" + std::to_string(kv.second);
			LOG("pass1: forensic cues valid on %d frames; cadence locked on %d decisions (period:count%s); %d cadence-promoted peaks; %d post-cut I-frame seeds",
			    nForensicValid, nCadenceLocked, per.empty() ? " none" : per.c_str(), nCadencePromoted, nPostCutSeeded);
		}
	}
	// blind peaks exactly as TdV2RealClipEvalTests: detector peaks, first frame seeded, forced peak every kContractBackRefs
	std::map<int, bool> isBlindPeak;
	{
		int lastP = decodeFrom;
		for (int t = decodeFrom; t <= lastNeeded; ++t)
		{
			bool pk = (t == decodeFrom) || (blindRole.count(t) && static_cast<QualityPattern::FrameRole>(blindRole[t]) == QualityPattern::FrameRole::Peak);
			if (!pk && t - lastP >= kContractBackRefs) pk = true;
			if (pk) lastP = t;
			isBlindPeak[t] = pk;
		}
	}
	auto blindPrev = [&](int t) { for (int j = t - 1; j >= decodeFrom; --j) if (isBlindPeak[j]) return j; return -1; };
	auto blindNext = [&](int t) { for (int j = t + 1; j <= (std::min)(lastNeeded, t + kContractAheadCeiling); ++j) if (isBlindPeak[j]) return j; return -1; };
	// intended inputs: the detector's peaks only (no forced peak: the P15 producer reports roles, it never invents a peak),
	// references within the reach and never across a U7 cut; refsAll variant also takes Reference-role frames (true: I/P/B)
	auto isPeakI = [&](int t, bool truth_, bool all) -> bool
	{
		if (truth_)
		{
			if (!all) return isTruePeak(t);
			const auto it = frameType.find(t);
			return it != frameType.end() && (it->second == 'I' || it->second == 'P' || it->second == 'B');
		}
		const auto it = blindRole.find(t);
		if (it == blindRole.end()) return false;
		const auto role = static_cast<QualityPattern::FrameRole>(it->second);
		return role == QualityPattern::FrameRole::Peak || (all && role == QualityPattern::FrameRole::Reference);
	};
	auto isConfirmedI = [&](int t, bool truth_, bool all) -> bool
	{
		if (!all) return isPeakI(t, truth_, false); // every peak is confirmed at the 4-ahead design point (lead >= 2)
		if (truth_) { const auto it = frameType.find(t); return it != frameType.end() && (it->second == 'I' || it->second == 'P'); }
		const auto it = blindRole.find(t);
		return it != blindRole.end() && static_cast<QualityPattern::FrameRole>(it->second) == QualityPattern::FrameRole::Peak;
	};
	auto prevI = [&](int t, bool truth_, bool all, int reach) -> int
	{
		for (int j = t - 1; j >= (std::max)(decodeFrom, t - reach); --j)
		{
			if (cuts.CutAt(static_cast<uint64_t>(j + 1))) return -1; // a cut between j and t
			if (isPeakI(j, truth_, all)) return j;
		}
		return -1;
	};
	auto nextI = [&](int t, bool truth_, bool all) -> int
	{
		for (int j = t + 1; j <= (std::min)(lastNeeded, t + kContractAheadCeiling); ++j)
		{
			if (cuts.CutAt(static_cast<uint64_t>(j))) return -1;
			if (isPeakI(j, truth_, all)) return j;
		}
		return -1;
	};
	auto lastConfirmedI = [&](int t, bool truth_, bool all, int maxAge) -> int
	{
		for (int j = t - 1; j >= (std::max)(decodeFrom, t - maxAge); --j)
		{
			if (cuts.CutAt(static_cast<uint64_t>(j + 1))) return -1;
			if (isConfirmedI(j, truth_, all)) return j;
		}
		return -1;
	};
	{
		std::FILE* pf = std::fopen((outDir + "\\peaks.csv").c_str(), "w");
		std::fprintf(pf, "idx,blind_peak,blind_prev,blind_next,true_peak,true_prev,true_next\n");
		for (int t = decodeFrom; t <= lastNeeded; ++t)
			std::fprintf(pf, "%d,%d,%d,%d,%d,%d,%d\n", t, isBlindPeak[t] ? 1 : 0, isBlindPeak[t] ? -1 : blindPrev(t), isBlindPeak[t] ? -1 : blindNext(t),
			             isTruePeak(t) ? 1 : 0, truePrev(t), trueNext(t));
		std::fclose(pf);
	}

	// ================================================================ PASS 2: arms
	std::vector<std::unique_ptr<Arm>> arms;
	std::unique_ptr<GpuCtx> G;
	// one luma scratch arena per preset and one chroma arena, shared by the GPU arms (engines run one after another)
	std::map<int, std::unique_ptr<VpSkeleton::PlTexBackend>> backends;
	std::map<int, std::unique_ptr<VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend>>> arenas;
	auto arenaFor = [&](int key, const std::vector<VpSkeleton::ArenaRequest>& reqs) -> VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend>*
	{
		auto it = arenas.find(key);
		if (it != arenas.end()) return it->second.get();
		backends[key] = std::make_unique<VpSkeleton::PlTexBackend>(G->gpu);
		auto ar = std::make_unique<VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend>>(*backends[key]);
		if (!ar->Reserve(VpSkeleton::PlanArena(reqs, VpSkeleton::Tier::T2))) return nullptr;
		auto* raw = ar.get();
		arenas[key] = std::move(ar);
		return raw;
	};
	for (const auto& s : armSpecs)
	{
		auto a = std::make_unique<Arm>();
		if (!MakeArm(s, *a)) { LOG("unknown arm spec %s", s.c_str()); return 4; }
		a->cfg.sourceHz = fps;
		if (a->kind == ArmKind::Engine && a->gpu)
		{
			if (!G)
			{
				G = std::make_unique<GpuCtx>();
				if (!G->Init(cfgKv.S("gpu", "nvidia"))) { LOG("GPU init failed (mode %s)", cfgKv.S("gpu", "nvidia").c_str()); return 5; }
				LOG("GPU: %s%s", G->adapter.c_str(), G->software ? " (SOFTWARE/WARP)" : "");
			}
			a->geng = std::make_unique<Gpu::TdV2GpuEngine>(a->cfg);
			if (a->chroma) a->gceng = std::make_unique<Gpu::TdV2ChromaGpuEngine>(a->cfg);
		}
		else if (a->kind == ArmKind::Engine)
		{
			a->eng = std::make_unique<TdV2ReferenceEngine>(a->cfg);
			if (a->chroma) a->ceng = std::make_unique<TdV2ChromaEngine>(a->cfg);
		}
		a->out = std::fopen((outDir + "\\" + a->name + ".cells.f32").c_str(), "wb");
		if (a->cdiag) a->cdg = std::fopen((outDir + "\\" + a->name + ".cdiag.f32").c_str(), "wb");
		if (a->gaDump) a->oo.fdump = std::fopen((outDir + "\\" + a->name + ".feat.f32").c_str(), "wb");
		if (a->refSet != 0) a->oxLog = std::fopen((outDir + "\\" + a->name + ".refs.csv").c_str(), "w");
		if (a->c2x2)
		{
			CreateDirectoryA((outDir + "\\c2x2").c_str(), nullptr);
			CreateDirectoryA((outDir + "\\c2x2\\" + a->name).c_str(), nullptr);
		}
		if (a->gt)
		{
			CreateDirectoryA((outDir + "\\grain").c_str(), nullptr);
			a->gtf = std::fopen((outDir + "\\grain\\" + a->name + ".f32").c_str(), "wb");
		}
		arms.push_back(std::move(a));
	}
	// grain regions (band / grain sweep): rectangles "y0 x0 h w" chosen by grain_tiles.py from the master with the
	// tools/eval eval_metrics flat-tile rule (plus a lowpass margin); per window frame the master, the received picture and
	// every +gt arm's output luma are written region by region, row-major float32 (no full frames)
	std::vector<std::array<int, 4>> gtRegions;
	std::FILE* gtMaster = nullptr;
	std::FILE* gtRecv = nullptr;
	{
		bool anyGt = false;
		for (const auto& ap : arms) anyGt = anyGt || ap->gt;
		if (anyGt)
		{
			std::ifstream rf(outDir + "\\grain_regions.txt");
			std::string line;
			while (std::getline(rf, line))
			{
				std::istringstream is(line);
				std::array<int, 4> r{};
				if (is >> r[0] >> r[1] >> r[2] >> r[3] && r[0] >= 0 && r[1] >= 0 && r[2] > 0 && r[3] > 0 && r[0] + r[2] <= H && r[1] + r[3] <= W) gtRegions.push_back(r);
			}
			if (gtRegions.empty()) { LOG("+gt arms need %s\\grain_regions.txt (grain_tiles.py)", outDir.c_str()); return 2; }
			gtMaster = std::fopen((outDir + "\\grain\\master.f32").c_str(), "wb");
			gtRecv = std::fopen((outDir + "\\grain\\recv.f32").c_str(), "wb");
			LOG("grain regions: %zu", gtRegions.size());
		}
	}
	auto dumpRegions = [&](std::FILE* f, const TdV2Plane& p)
	{
		if (f == nullptr) return;
		std::vector<float> row;
		for (const auto& r : gtRegions)
			for (int y = r[0]; y < r[0] + r[2]; ++y)
			{
				row.resize(static_cast<size_t>(r[3]));
				for (int x = 0; x < r[3]; ++x) row[static_cast<size_t>(x)] = static_cast<float>(p.at(r[1] + x, y));
				std::fwrite(row.data(), sizeof(float), row.size(), f);
			}
	};
	std::FILE* recvOut = std::fopen((outDir + "\\recv.cells.f32").c_str(), "wb");

	PipeDecoder decR, decM;
	if (!decR.Open(ffmpeg, encPath, av1, W, H) || !decM.Open(ffmpeg, masterPath, masterAv1, W, H)) { LOG("cannot open pipes"); return 3; }
	std::map<int, std::shared_ptr<FrameData>> ring;
	int nextDecode = 0;
	Raw10 rawR, rawM;
	auto ensure = [&](int upTo)
	{
		while (nextDecode <= upTo)
		{
			if (!decR.Next(rawR) || !decM.Next(rawM)) return false;
			if (nextDecode >= decodeFrom - kContractBackRefs)
			{
				auto fd = MakeFrame(nextDecode, rawR, W, H, cellPx);
				if (nextDecode >= winStart && nextDecode < winEnd) { fd->mY = rawM.y; fd->mU = rawM.u; fd->mV = rawM.v; fd->hasMaster = true; }
				ring[nextDecode] = fd;
			}
			++nextDecode;
		}
		return true;
	};
	std::map<std::pair<int, int>, std::shared_ptr<CellMotionField>> mcache;
	auto motionGet = [&](int t, int r) -> const CellMotionField*
	{
		if (r < 0) return nullptr;
		auto it = mcache.find(std::make_pair(t, r));
		return it == mcache.end() ? nullptr : it->second.get();
	};
	auto motion = [&](int t, int r) -> const CellMotionField*
	{
		if (r < 0 || !ring.count(r) || !ring.count(t)) return nullptr;
		auto key = std::make_pair(t, r);
		auto it = mcache.find(key);
		if (it != mcache.end()) return it->second.get();
		auto mf = std::make_shared<CellMotionField>(EstimateFbMotion(ring[t]->clean, ring[r]->clean, cellPx, 20));
		mcache[key] = mf;
		return mf.get();
	};

	// U14 composed vectors over the harness's adjacent pairs (the IPairSource the lanes are meant to provide)
	std::map<std::pair<int, int>, std::shared_ptr<CellMotionField>> adjCache;
	int composeFailLogged = 0;
	auto composer = std::make_unique<TdV2::EvalInputs::Composer>(
		[&](int from, int to) -> std::shared_ptr<const CellMotionField>
		{
			auto it = adjCache.find({ from, to });
			return it == adjCache.end() ? nullptr : it->second;
		}, W, H, cellPx);
	// true defocus / bokeh class from the master (engine focus law), once per stream, next to classes.u8
	std::string defocusPath;
	{
		const std::string fc = cfgKv.S("frames_csv");
		const size_t sl = fc.find_last_of("\\/");
		if (sl != std::string::npos) defocusPath = fc.substr(0, sl) + "\\defocus.u8";
	}
	std::FILE* defocusOut = nullptr;
	if (!defocusPath.empty())
	{
		std::ifstream probe(defocusPath, std::ios::binary);
		if (!probe.good()) defocusOut = std::fopen((defocusPath + ".tmp" + std::to_string(GetCurrentProcessId())).c_str(), "wb");
	}
	int defocusFrames = 0;
	bool needFocusMaps = false, needTrueDefocus = false;
	bool needBlindDefocus = false;
	for (const auto& ap : arms)
	{
		if (ap->focusMap != 0) needFocusMaps = true;
		if (ap->oo.lmDefocus || ap->explDef == 2) needTrueDefocus = true;
		if (ap->explDef == 1) needBlindDefocus = true;
	}
	double secShared = 0.0, secMotion = 0.0;
	std::map<int, Homography3x3> stepH; // t -> P7 step homography H_{t -> t-1} (invalid when the fitter has none)
	std::map<int, Homography3x3> fwdH;  // t -> forward step H_{t-1 -> t} (TD_HAS_CAMFWD)
	int camFitNext = 0;                 // the fitter sees the pairs strictly in frame order
	size_t camFits = 0, camValid = 0;
	bool cameraWanted = false;
	for (const auto& ap : arms) if (ap->intended && !ap->noCamH && ap->kind == ArmKind::Engine) cameraWanted = true;
#ifdef TD_HAS_OPT
	CameraModel::Fitter fitterInst;
	CameraModel::Fitter* cameraFitter = &fitterInst;
#endif
	auto chainFwdH = [&](int cur, int ref) -> Homography3x3 // H_{cur -> ref}, ref > cur: F_ref * ... * F_{cur+1}
	{
		Homography3x3 h;
		if (ref <= cur) return h;
		for (int s2 = cur + 1; s2 <= ref; ++s2)
		{
			auto it = fwdH.find(s2);
			if (it == fwdH.end() || !it->second.valid) return Homography3x3{};
			h = (s2 == cur + 1) ? it->second : Homography3x3::Compose(it->second, h);
			if (!h.valid) return Homography3x3{};
		}
		return h;
	};
	auto chainH = [&](int cur, int ref) -> Homography3x3 // H_{cur -> ref}, ref < cur, composed single-resample
	{
		Homography3x3 h;
		if (ref >= cur) return h;
		// H_{cur->ref} = H_{ref+1->ref} * ... * H_{cur->cur-1}: build from the reference side, Compose(H_{prev->key}, H_{cur->prev})
		for (int s2 = ref + 1; s2 <= cur; ++s2)
		{
			auto it = stepH.find(s2);
			if (it == stepH.end() || !it->second.valid) return Homography3x3{};
			h = (s2 == ref + 1) ? it->second : Homography3x3::Compose(h, it->second);
			if (!h.valid) return Homography3x3{};
		}
		return h;
	};
	// CPU-vs-GPU cross-check: when arm "X" and "X+gpu" both run, compare their luma outputs per frame
	std::map<std::string, TdV2Plane> lastOutByBase;
	std::map<std::string, std::pair<double, double>> xcheck; // base -> (max abs diff, sum of per-frame mean abs diff)
	std::map<std::string, int> xcheckN;
	size_t cdiagMismatch = 0, cdiagChecked = 0;
	double cdiagMaxRel = 0.0;
	for (int t = engineFrom; t < winEnd; ++t)
	{
		const auto ts = Clock::now();
		if (!ensure((std::min)(lastNeeded, t + kContractAheadCeiling))) { LOG("decode ended early at %d", nextDecode); break; }
		for (auto it = ring.begin(); it != ring.end();) { if (it->first < t - kContractBackRefs - 1) it = ring.erase(it); else ++it; }
		for (auto it = mcache.begin(); it != mcache.end();) { if (it->first.first < t) it = mcache.erase(it); else ++it; }
		for (auto it = adjCache.begin(); it != adjCache.end();) { if ((std::max)(it->first.first, it->first.second) < t - kContractBackRefs - 1) it = adjCache.erase(it); else ++it; }
		composer->Prune(t);
		for (auto it = stepH.begin(); it != stepH.end();) { if (it->first < t - kContractBackRefs - 1) it = stepH.erase(it); else ++it; }
		for (auto it = fwdH.begin(); it != fwdH.end();) { if (it->first < t - kContractBackRefs - 1) it = fwdH.erase(it); else ++it; }
		if (cuts.CutAt(static_cast<uint64_t>(t))) composer->Invalidate(); // an epoch cause: no chain across a cut
		const FrameData& cur = *ring[t];
		const bool inWin = (t >= winStart && t < winEnd);
		TdV2Plane mY, mCb, mCr;
		if (inWin) { mY = ToPlane(cur.mY, W, H); mCb = ToPlane(cur.mU, W / 2, H / 2); mCr = ToPlane(cur.mV, W / 2, H / 2); }
		if (inWin) { dumpRegions(gtMaster, mY); dumpRegions(gtRecv, cur.recvY); }
		secShared += Secs(ts);
		if (inWin)
		{
			std::vector<float> rec;
			ScoreCells(cur.recvY, cur.recvCb, cur.recvCr, cur, mY, mCb, mCr, rec, true);
			std::fwrite(rec.data(), sizeof(float), rec.size(), recvOut);
		}
		// reference sets per arm, then every needed motion field once, in parallel
		// rsCarryBest / rsBlendBest: the received frame's own quality vs its master (window frames only; -SSE, higher = better)
		std::map<int, double> psnrCache;
		auto recvPsnr = [&](int j) -> double
		{
			const auto itR = ring.find(j);
			if (itR == ring.end() || !itR->second->hasMaster) return -1e300;
			const auto itC = psnrCache.find(j);
			if (itC != psnrCache.end()) return itC->second;
			const FrameData& f = *itR->second;
			double s = 0.0;
			const size_t n = (std::min)(f.recvY.v.size(), f.mY.size());
			for (size_t i = 0; i < n; ++i) { const double d = f.recvY.v[i] - static_cast<double>(f.mY[i]); s += d * d; }
			return psnrCache[j] = -s;
		};
		struct ArmRefs { bool peak = false; int pr = -1, nx = -1, pr2 = -1, lc = -1; bool confirmed = false; std::vector<std::pair<int, bool>> ox; };
		std::vector<ArmRefs> armRefs(arms.size());
		std::set<std::pair<int, int>> needPairs;
		std::set<int> needChains; // anchor offsets t - lc to compose through U14
		for (size_t ai = 0; ai < arms.size(); ++ai)
		{
			const Arm& a = *arms[ai];
			ArmRefs r;
			if (a.intended)
			{
				const bool tr = a.trueRefs;
				r.peak = a.adjRefs ? false : isPeakI(t, tr, a.refsAll && !a.refsAllTargets);
				r.pr = a.adjRefs ? ((t - 1 >= decodeFrom && !cutBetween(t - 1, t)) ? t - 1 : -1) : prevI(t, tr, a.refsAll, kContractBackRefs);
				r.nx = a.adjRefs ? ((t + 1 <= lastNeeded && !cutBetween(t, t + 1)) ? t + 1 : -1) : nextI(t, tr, a.refsAll);
				// one-sided valley: the engine's optional second past peak (A1 partner when nextPeak is absent)
				if (!a.adjRefs && r.nx < 0 && r.pr >= 0)
				{
					const int p2 = prevI(r.pr, tr, a.refsAll, kContractBackRefs);
					if (p2 >= 0 && t - p2 <= kContractBackRefs) r.pr2 = p2;
				}
				r.confirmed = !a.adjRefs && isConfirmedI(t, tr, a.refsAll);
				if (a.kind == ArmKind::Engine && a.cfg.enableAnchoredCarry)
					r.lc = lastConfirmedI(t, tr, a.refsAll, a.cfg.maxAnchorAgeFrames);
				if (a.allFrames) r.peak = false; // +allF: peak frames are TD targets too (prev / next exclude the frame itself)
				if (a.refSet != 0)
				{
					// ceiling-robustness reference sets (oracle only): ox = (frame, composed field?)
					const int S = a.refSet;
					const bool anyFrame = (S == 9 || S == 10 || S == 17 || S == 18);
					if (anyFrame) r.peak = false;
					auto nextR = [&](int from, int reach) -> int
					{
						for (int j = from + 1; j <= (std::min)(lastNeeded, t + reach); ++j)
						{
							if (cuts.CutAt(static_cast<uint64_t>(j))) return -1;
							if (isPeakI(j, tr, a.refsAll)) return j;
						}
						return -1;
					};
					auto prevR = [&](int from) -> int
					{
						for (int j = from - 1; j >= (std::max)(decodeFrom, t - kContractBackRefs); --j)
						{
							if (cuts.CutAt(static_cast<uint64_t>(j + 1))) return -1;
							if (isPeakI(j, tr, a.refsAll)) return j;
						}
						return -1;
					};
					auto add = [&](int f, bool comp) { if (f >= 0 && f != t) for (const auto& e : r.ox) if (e.first == f && e.second == comp) return; if (f >= 0 && f != t) r.ox.push_back({ f, comp }); };
					const int p1 = prevR(t), p2 = p1 >= 0 ? prevR(p1) : -1;
					const int n6 = nextR(t, kContractAheadCeiling), n4 = nextR(t, 4);
					const int n6b = n6 >= 0 ? nextR(n6, kContractAheadCeiling) : -1, n4b = n4 >= 0 ? nextR(n4, 4) : -1;
					const int lcA = lastConfirmedI(t, tr, a.refsAll, a.cfg.maxAnchorAgeFrames);
					int best = -1;
					if (S == 13 || S == 16)
					{
						double bestPsnr = -1e30;
						for (int j = t - 1; j >= (std::max)(decodeFrom, t - kContractBackRefs); --j)
						{
							if (cuts.CutAt(static_cast<uint64_t>(j + 1))) break;
							const double q = recvPsnr(j);
							if (q > bestPsnr) { bestPsnr = q; best = j; }
						}
					}
					int fwdA = -1;
					for (int j = t + 1; S == 14 && j <= (std::min)(lastNeeded, t + 4); ++j)
					{
						if (cuts.CutAt(static_cast<uint64_t>(j))) break;
						if (isConfirmedI(j, tr, a.refsAll)) { fwdA = j; break; }
					}
					switch (S)
					{
					case 1: add(p1, false); break;
					case 2: add(n6, false); break;
					case 3: add(p1, false); add(p2, false); break;
					case 4: { int p = p1; for (int i = 0; i < 4 && p >= 0; ++i) { add(p, false); p = prevR(p); } } break;
					case 5: add(p1, false); add(n4, false); break;
					case 6: add(p1, false); add(p2, false); add(n6, false); add(n6b, false); break;
					case 7: add(p1, false); add(p2, false); add(n4, false); add(n4b, false); break;
					case 8: add(n4, false); add(n4b, false); break;
					case 9: for (int d : { -2, -1, 1, 2 }) { const int f = t + d; if (f >= decodeFrom && f <= lastNeeded && !cutBetween((std::min)(f, t), (std::max)(f, t))) add(f, false); } break;
					case 10: for (int d : { -1, 1 }) { const int f = t + d; if (f >= decodeFrom && f <= lastNeeded && !cutBetween((std::min)(f, t), (std::max)(f, t))) add(f, false); } break;
					case 11: add(lcA, true); break;
					case 12: add(lcA, false); break;
					case 13: add(best, true); break;
					case 14: add(fwdA, false); break;
					case 15: add(p1, false); add(n6, false); add(lcA, true); break;
					case 16: add(p1, false); add(n6, false); add(best, true); break;
					case 17: case 18:
					{
						// rsMix4 / rsMix3 (lead 6): adjacent any-type neighbours first, then the peaks, filled with t+2, t-2
						const size_t want = (S == 17) ? 4u : 3u;
						auto adj = [&](int d) -> int { const int f = t + d; return (f >= decodeFrom && f <= lastNeeded && !cutBetween((std::min)(f, t), (std::max)(f, t))) ? f : -1; };
						auto addW = [&](int f) { if (r.ox.size() < want) add(f, false); };
						addW(adj(-1)); addW(adj(1));
						if (S == 17) { addW(p1); addW(n4); }
						else addW(n4 >= 0 ? n4 : p1);
						addW(adj(2)); addW(adj(-2));
					}
					break;
					case 19:
						if (p1 >= 0 && n4 >= 0 && (n4 - t) < (t - p1)) { add(n4, false); add(p1, false); }
						else { add(p1, false); add(n4, false); }
						break;
					default: break;
					}
					if (r.ox.size() > static_cast<size_t>(kMaxBlendRefs)) r.ox.resize(kMaxBlendRefs);
				}
			}
			else
			{
				r.peak = a.adjRefs ? false : (a.trueRefs ? isTruePeak(t) : isBlindPeak.at(t));
				r.pr = a.adjRefs ? (t - 1 >= decodeFrom ? t - 1 : -1) : (a.trueRefs ? truePrev(t) : blindPrev(t));
				r.nx = a.adjRefs ? (t + 1 <= lastNeeded ? t + 1 : -1) : (a.trueRefs ? trueNext(t) : blindNext(t));
				r.confirmed = r.peak;
			}
			armRefs[ai] = r;
			if (!r.peak && r.pr >= 0) needPairs.insert({ t, r.pr });
			if (!r.peak && r.nx >= 0) needPairs.insert({ t, r.nx });
			if (!r.peak && r.pr2 >= 0) needPairs.insert({ t, r.pr2 });
			if (!a.intended && r.peak && r.pr >= 0 && a.kind == ArmKind::Engine && a.cfg.enableAnchoredCarry) needPairs.insert({ t, r.pr });
			if (!r.peak)
				for (const auto& e : r.ox)
				{
					if (e.second) needChains.insert(t - e.first);
					else needPairs.insert({ t, e.first });
				}
			if (a.intended && r.lc >= 0)
			{
				needChains.insert(t - r.lc);
				if (r.confirmed) needPairs.insert({ t, r.lc }); // the DIRECT field for kDrift
			}
		}
		{
			const auto tm = Clock::now();
			std::vector<std::pair<int, int>> todo;
			for (const auto& pq : needPairs) if (!mcache.count(pq) && ring.count(pq.second)) todo.push_back(pq);
			std::vector<std::shared_ptr<CellMotionField>> res(todo.size());
			parallelFor(static_cast<int>(todo.size()), [&](int i)
			{
				res[i] = std::make_shared<CellMotionField>(EstimateFbMotion(ring.at(todo[i].first)->clean, ring.at(todo[i].second)->clean, cellPx, 20));
			});
			for (size_t i = 0; i < todo.size(); ++i) mcache[todo[i]] = res[i];
			secMotion += Secs(tm);
		}
#ifdef TD_HAS_OPT
		// P7 for this frame: the shared camera fitter on the adjacent pair (t-1 -> t) of the harness vectors
		for (int s3 = (std::max)(camFitNext, t); cameraWanted && s3 <= (std::min)(lastNeeded, t + kContractAheadCeiling); ++s3)
		{
			camFitNext = s3 + 1;
			if (!ring.count(s3) || !ring.count(s3 - 1) || cuts.CutAt(static_cast<uint64_t>(s3))) continue;
			const int tF = s3; // the pair (tF-1 -> tF)
			for (const auto& pq : { std::make_pair(tF - 1, tF), std::make_pair(tF, tF - 1) })
				if (!adjCache.count(pq))
					adjCache[pq] = std::make_shared<CellMotionField>(EstimateFbMotion(ring.at(pq.first)->clean, ring.at(pq.second)->clean, cellPx, 20));
			const CellMotionField& fw = *adjCache.at({ tF - 1, tF });   // forward: frame tF-1 -> tF (on tF-1's grid)
			const CellMotionField& bw = *adjCache.at({ tF, tF - 1 });   // backward: frame tF -> tF-1
			const size_t n = static_cast<size_t>(cw) * ch;
			std::vector<float> fx(n), fy(n), ft(n), bx(n), by(n), bt(n);
			for (size_t i = 0; i < n; ++i)
			{
				fx[i] = static_cast<float>(fw.vx[i]); fy[i] = static_cast<float>(fw.vy[i]); ft[i] = fw.valid[i] ? 1.0f : 0.0f;
				bx[i] = static_cast<float>(bw.vx[i]); by[i] = static_cast<float>(bw.vy[i]); bt[i] = bw.valid[i] ? 1.0f : 0.0f;
			}
			CameraModel::PairInput pin;
			pin.gridW = cw; pin.gridH = ch; pin.blockSize = cellPx;
			pin.picture.left = 0; pin.picture.top = 0; pin.picture.right = W; pin.picture.bottom = H;
			pin.fwdX = fx.data(); pin.fwdY = fy.data(); pin.fwdTrust = ft.data();
			pin.bwdX = bx.data(); pin.bwdY = by.data(); pin.bwdTrust = bt.data();
			pin.seq = static_cast<uint64_t>(tF); pin.pairFrom = static_cast<uint64_t>(tF - 1); pin.pairTo = static_cast<uint64_t>(tF);
			pin.pairSeconds = 1.0 / fps;
			const CameraModel::CameraMotion cm = cameraFitter->Fit(pin);
			stepH[tF] = TdV2::StepHomographyFromCamera(cm, ActiveRect::Full(W, H));
#ifdef TD_HAS_CAMFWD
			fwdH[tF] = TdV2::ForwardStepHomographyFromCamera(cm, ActiveRect::Full(W, H)); // H_{tF-1 -> tF}
#endif
			camValid += stepH[tF].valid ? 1u : 0u;
			++camFits;
		}
#endif
		std::map<int, CellMotionField> composedByOffset; // k -> U14 composed field t -> t - k
		if (!needChains.empty())
		{
			const auto tm = Clock::now();
			const int kMax = *needChains.rbegin();
			// adjacent pairs (s -> s-1) and their reverses for U14's landing check, computed once, in parallel
			std::vector<std::pair<int, int>> todo;
			for (int s2 = t; s2 > t - kMax; --s2)
			{
				if (!ring.count(s2) || !ring.count(s2 - 1)) continue;
				if (!adjCache.count({ s2, s2 - 1 })) todo.push_back({ s2, s2 - 1 });
				if (!adjCache.count({ s2 - 1, s2 })) todo.push_back({ s2 - 1, s2 });
			}
			std::vector<std::shared_ptr<CellMotionField>> res(todo.size());
			parallelFor(static_cast<int>(todo.size()), [&](int i)
			{
				res[i] = std::make_shared<CellMotionField>(EstimateFbMotion(ring.at(todo[i].first)->clean, ring.at(todo[i].second)->clean, cellPx, 20));
			});
			for (size_t i = 0; i < todo.size(); ++i) adjCache[todo[i]] = res[i];
			for (int k : needChains)
			{
				CellMotionField f;
				std::string why;
				if (composer->ComposedBack(t, k, f, &why)) composedByOffset[k] = std::move(f);
				else if (composeFailLogged++ < 5) LOG("U14 composed t=%d k=%d refused: %s", t, k, why.c_str());
			}
			secMotion += Secs(tm);
		}
		std::mutex xMu;
		lastOutByBase.clear(); // cross-check pairs only arms of the SAME frame
		SharedCache fcache;    // warps / band splits shared by this frame's oracle arms
		// the engine's static defocus flag (focus law + structure floor) as a 0 / 1 focus confidence per cell
		auto defocusFlags = [&](const ThreeBandPlanes& b) -> std::vector<uint8_t>
		{
			const std::vector<ThreeBandPlanes> none;
			const std::vector<FocusCellInfo> fi = EvaluateFocusGuardStandIn(b, none, ActiveRect::Full(W, H), cw, ch, cellPx, 10, 1.0 / 12.0, nullptr, nullptr);
			std::vector<uint8_t> dm(nCells, 0u);
			for (size_t ci = 0; ci < nCells && ci < fi.size(); ++ci) dm[ci] = fi[ci].isDefocused ? 1u : 0u;
			return dm;
		};
		std::vector<uint8_t> trueDefocus; // master label, window frames
		if (inWin && (defocusOut != nullptr || needTrueDefocus))
		{
			trueDefocus = defocusFlags(*fcache.Bands(t, 2, mY));
			if (defocusOut != nullptr) { std::fwrite(trueDefocus.data(), 1, trueDefocus.size(), defocusOut); ++defocusFrames; }
		}
		std::map<int, std::vector<double>> blindFocus; // frame -> per-cell focus confidence from its received clean bands
		std::vector<double> trueFocusCur;
		if (needFocusMaps)
		{
			auto confOf = [&](const std::vector<uint8_t>& dm) { std::vector<double> c(dm.size()); for (size_t i = 0; i < dm.size(); ++i) c[i] = dm[i] ? 0.0 : 1.0; return c; };
			for (int f = (std::max)(decodeFrom, t - kContractBackRefs); f <= (std::min)(lastNeeded, t + kContractAheadCeiling); ++f)
				if (ring.count(f)) blindFocus[f] = confOf(defocusFlags(*fcache.Bands(f, 0, ring.at(f)->clean)));
			if (!trueDefocus.empty()) trueFocusCur = confOf(trueDefocus);
		}
		std::vector<uint8_t> blindDefocusCur; // explDef 1: the engine focus law on frame t's received clean bands
		if (needBlindDefocus && ring.count(t)) blindDefocusCur = defocusFlags(*fcache.Bands(t, 0, ring.at(t)->clean));
		auto runArm = [&](size_t ai)
		{
			Arm& a = *arms[ai];
			const auto ta = Clock::now();
			const bool peak = armRefs[ai].peak;
			const int pr = armRefs[ai].pr;
			const int nx = armRefs[ai].nx;
			const CellMotionField* pm = (!peak && pr >= 0) ? motionGet(t, pr) : nullptr;
			const CellMotionField* nm = (!peak && nx >= 0) ? motionGet(t, nx) : nullptr;
			const CellMotionField* anchorMv = (!a.intended && peak && pr >= 0 && a.kind == ArmKind::Engine && a.cfg.enableAnchoredCarry) ? motionGet(t, pr) : nullptr;
			TdV2Plane outY = cur.recvY, outCb = cur.recvCb, outCr = cur.recvCr;
			if (a.kind == ArmKind::Engine && a.boxFmt != 0)
			{
				// chroma-only arm on box-upsampled delivery: luma untouched; chroma engine sees the delivered planes
				const DeliveredChromaFormat df = (a.boxFmt == 444) ? DeliveredChromaFormat::Yuv444 : DeliveredChromaFormat::Yuv422;
				auto boxed = [&](const TdV2Plane& p) { return BoxUpsample(p, W, H, a.boxFmt, a.ctr); };
				TdV2Plane bCb = boxed(cur.recvCb), bCr = boxed(cur.recvCr), oCb = bCb, oCr = bCr;
				TdV2Plane pCb, pCr, nCb, nCr;
				if (!peak && (pm != nullptr || nm != nullptr))
				{
					ChromaProcessInput c;
					c.seq = static_cast<uint64_t>(t); c.lumaW = W; c.lumaH = H;
					c.deliveredFormat = df; c.codedSubsampling = ChromaSubsampling::Yuv420;
					c.gridStatus = a.boxUnidentified ? ChromaGridStatus::Unidentified : ChromaGridStatus::Identified;
					c.siting = a.ctr ? SitingSpec::Center() : SitingSpec::Left();
					c.receivedY = cur.recvY; c.receivedCb = bCb; c.receivedCr = bCr;
					c.frameRole = a.trueRefs ? QualityPattern::FrameRole::NonReference : static_cast<QualityPattern::FrameRole>(blindRole.count(t) ? blindRole.at(t) : 0);
					if (pm != nullptr) { pCb = boxed(ring.at(pr)->recvCb); pCr = boxed(ring.at(pr)->recvCr); c.prevPeak.cleanCb = &pCb; c.prevPeak.cleanCr = &pCr; c.prevPeak.lumaMotion = pm; c.prevPeak.frameSpan = t - pr; }
					if (nm != nullptr) { nCb = boxed(ring.at(nx)->recvCb); nCr = boxed(ring.at(nx)->recvCr); c.nextPeak.cleanCb = &nCb; c.nextPeak.cleanCr = &nCr; c.nextPeak.lumaMotion = nm; c.nextPeak.frameSpan = nx - t; }
					if (a.gpu)
					{
						auto* car = arenaFor(2000 + a.boxFmt + (a.boxUnidentified ? 1 : 0),
						                     Gpu::TdV2ChromaGpuEngine::ArenaRequestsForConfig(G->gpu, W, H, ChromaSubsampling::Yuv420, df, a.cfg, c.gridStatus));
						const Gpu::ChromaGpuProcessResult cr = a.gceng->ProcessChromaPlanes(G->gpu, G->dispatch, c, car);
						if (cr.succeeded) { oCb = cr.outputCb; oCr = cr.outputCr; }
						else if (a.gpuFailures++ < 5) LOG("GPU box chroma arm %s frame %d failed: %s", a.name.c_str(), t, cr.lastError.c_str());
					}
					else
					{
						const ChromaProcessResult cr = a.ceng->ProcessFrame(c);
						oCb = cr.outputCb; oCr = cr.outputCr;
					}
				}
				if (inWin && a.c2x2) DumpC2x2(outDir + "\\c2x2\\" + a.name, t, 1, cur.recvY, oCb, oCr);
				if (inWin)
				{
					// record: [sseY(received), meanErrY(received), sseC_out(delivered), sseC_recv(delivered)]
					const TdV2Plane tCb = boxed(mCb), tCr = boxed(mCr);
					std::vector<double> so, sr;
					ChromaCellSse(oCb, oCr, tCb, tCr, W, H, so);
					ChromaCellSse(bCb, bCr, tCb, tCr, W, H, sr);
					std::vector<float> rec;
					ScoreCells(cur.recvY, cur.recvCb, cur.recvCr, cur, mY, mCb, mCr, rec, false);
					for (size_t ci = 0; ci < nCells; ++ci) { rec[ci * 4 + 2] = static_cast<float>(so[ci]); rec[ci * 4 + 3] = static_cast<float>(sr[ci]); }
					std::fwrite(rec.data(), sizeof(float), rec.size(), a.out);
					if (!peak) ++a.processed;
				}
				a.secs += Secs(ta);
				return;
			}
			if (a.kind == ArmKind::Engine)
			{
				FrameProcessInput in;
				in.seq = static_cast<uint64_t>(t);
				in.receivedY = cur.recvY;
				in.hasCleanSplit = true;
				in.cleanY = cur.clean;
				in.retainedGrainVar = cur.retGrain;
				in.frameRole = a.trueRefs ? (peak ? QualityPattern::FrameRole::Peak : QualityPattern::FrameRole::NonReference)
				                          : static_cast<QualityPattern::FrameRole>(blindRole.count(t) ? blindRole.at(t) : 0);
				in.isConfirmedPeak = armRefs[ai].confirmed;
				in.exportCellDiagnostics = a.cdiag && inWin && !peak;
				if (a.intended)
				{
					// intended inputs: U7 cut flag, references as selected (never across a cut), prevPeak2 on one-sided valleys,
					// the anchor's composed field (U14) and, at a confirmed peak, the separate direct field (real kDrift)
					in.isCutOrSpanInvalid = cuts.CutAt(static_cast<uint64_t>(t));
					if (pm != nullptr) { in.prevPeak.cleanPlane = &ring.at(pr)->clean; in.prevPeak.motion = pm; in.prevPeak.frameSpan = t - pr; }
					if (!a.noCamH)
					{
						auto sh = stepH.find(t);
						if (sh != stepH.end()) in.stepCameraHomography = sh->second;
						if (pm != nullptr) { const Homography3x3 hp = chainH(t, pr); if (hp.valid) { in.prevPeak.cameraHomography = hp; in.prevPeak.hasCameraHomography = true; } }
					}
					const int pr2 = armRefs[ai].pr2;
					const CellMotionField* pm2 = (!peak && pr2 >= 0) ? motionGet(t, pr2) : nullptr;
					if (pm2 != nullptr)
					{
						in.prevPeak2.cleanPlane = &ring.at(pr2)->clean; in.prevPeak2.motion = pm2; in.prevPeak2.frameSpan = t - pr2;
						if (!a.noCamH) { const Homography3x3 h2 = chainH(t, pr2); if (h2.valid) { in.prevPeak2.cameraHomography = h2; in.prevPeak2.hasCameraHomography = true; } }
					}
					const int lc = armRefs[ai].lc;
					if (lc >= 0 && composedByOffset.count(t - lc))
					{
						in.hasAnchorComposedMotion = true; in.anchorComposedMotion = composedByOffset.at(t - lc); in.anchorFrameSpan = t - lc;
						const CellMotionField* direct = armRefs[ai].confirmed ? motionGet(t, lc) : nullptr;
						if (direct != nullptr) { in.hasDirectPeakToPeakMotion = true; in.directPeakToPeakMotion = *direct; }
					}
				}
				else if (pm != nullptr)
				{
					in.prevPeak.cleanPlane = &ring.at(pr)->clean; in.prevPeak.motion = pm; in.prevPeak.frameSpan = t - pr;
					if (a.cfg.enableAnchoredCarry) { in.hasAnchorComposedMotion = true; in.anchorComposedMotion = *pm; in.anchorFrameSpan = t - pr; }
				}
				else if (anchorMv != nullptr)
				{
					in.hasAnchorComposedMotion = true; in.anchorComposedMotion = *anchorMv; in.anchorFrameSpan = t - pr;
					in.hasDirectPeakToPeakMotion = true; in.directPeakToPeakMotion = *anchorMv;
				}
				if (nm != nullptr) { in.nextPeak.cleanPlane = &ring.at(nx)->clean; in.nextPeak.motion = nm; in.nextPeak.frameSpan = nx - t; }
				if (a.intended && !a.noCamH && nm != nullptr)
				{
					const Homography3x3 hn = chainFwdH(t, nx);
					if (hn.valid) { in.nextPeak.cameraHomography = hn; in.nextPeak.hasCameraHomography = true; }
				}
				if (a.intended && a.focusMap != 0)
				{
					const std::vector<double>* curF = (a.focusMap == 2 && !trueFocusCur.empty()) ? &trueFocusCur
						: (blindFocus.count(t) ? &blindFocus.at(t) : nullptr);
					in.p11FocusConfidence = curF;
					if (in.prevPeak.cleanPlane != nullptr && blindFocus.count(pr)) in.prevPeak.focusConfidence = &blindFocus.at(pr);
					if (in.nextPeak.cleanPlane != nullptr && blindFocus.count(nx)) in.nextPeak.focusConfidence = &blindFocus.at(nx);
					if (in.prevPeak2.cleanPlane != nullptr && armRefs[ai].pr2 >= 0 && blindFocus.count(armRefs[ai].pr2))
						in.prevPeak2.focusConfidence = &blindFocus.at(armRefs[ai].pr2);
				}
				if (a.intended && a.explDef != 0)
				{
					const std::vector<uint8_t>* d = (a.explDef == 2) ? &trueDefocus : &blindDefocusCur;
					in.explicitDefocusedCells = d->empty() ? nullptr : d;
				}
				FrameProcessResult r;
				if (a.gpu)
				{
					in.exportCellDiagnostics = false; // GPU per-cell c export = opt-track item 2 (not built yet)
					auto* ar = arenaFor(static_cast<int>(a.cfg.preset) * 16 + (ShouldUseNorm16Bands(a.cfg) ? 1 : 0),
					                    Gpu::TdV2GpuEngine::ArenaRequestsForConfig(G->gpu, W, H, a.cfg));
					const Gpu::GpuProcessResult gr = a.geng->ProcessFrame(G->gpu, G->dispatch, in, ar);
					if (!gr.succeeded) { if (a.gpuFailures++ < 5) LOG("GPU arm %s frame %d failed: %s", a.name.c_str(), t, gr.lastError.c_str()); }
					else r.outputY = gr.outputY;
					r.lumaActiveRefCount = 0;
				}
				else
				{
					r = a.eng->ProcessFrame(in);
					a.nAnchorUsed += r.anchoredCarryUsed ? 1u : 0u;
					a.nDriftBarredCells += r.driftBarredCells;
					a.nHeldOutRejectCells += r.anchoredCarryHeldOutRejectCells;
					a.nDriftReduced += r.driftReducedSearchUsed ? 1u : 0u;
				}
				a.nPrevPeak2 += in.prevPeak2.cleanPlane != nullptr ? 1u : 0u;
				a.nDirectField += in.hasDirectPeakToPeakMotion ? 1u : 0u;
				a.nComposedField += in.hasAnchorComposedMotion ? 1u : 0u;
				a.nCutFrames += in.isCutOrSpanInvalid ? 1u : 0u;
				if (!peak && !r.outputY.Empty()) outY = r.outputY;
				if (!peak && (a.ceng || a.gceng))
				{
					ChromaProcessInput c;
					c.seq = static_cast<uint64_t>(t); c.lumaW = W; c.lumaH = H;
					c.deliveredFormat = DeliveredChromaFormat::Yuv420; c.codedSubsampling = ChromaSubsampling::Yuv420;
					c.gridStatus = ChromaGridStatus::Identified;
					if (a.ctr) c.siting = SitingSpec::Center();
					c.receivedY = cur.recvY; c.receivedCb = cur.recvCb; c.receivedCr = cur.recvCr; c.frameRole = in.frameRole;
					if (pm != nullptr) { c.prevPeak.cleanCb = &ring.at(pr)->recvCb; c.prevPeak.cleanCr = &ring.at(pr)->recvCr; c.prevPeak.lumaMotion = pm; c.prevPeak.frameSpan = t - pr; }
					if (nm != nullptr) { c.nextPeak.cleanCb = &ring.at(nx)->recvCb; c.nextPeak.cleanCr = &ring.at(nx)->recvCr; c.nextPeak.lumaMotion = nm; c.nextPeak.frameSpan = nx - t; }
					std::array<std::array<std::vector<double>, kMaxBlendRefs>, 3> lw;
					if (a.cfg.chromaReuseLumaWeights && r.lumaActiveRefCount > 0)
					{
						for (int b = 0; b < 3; ++b) for (int k = 0; k < kMaxBlendRefs; ++k) lw[b][k] = r.lumaCellWeights[b][k];
						c.lumaCellWeights = &lw; c.lumaRefRoles = r.lumaRefRoles;
						c.lumaActiveRefCount = r.lumaActiveRefCount;
					}
					if (a.gpu)
					{
						auto* car = arenaFor(1000 + static_cast<int>(a.cfg.preset),
						                     Gpu::TdV2ChromaGpuEngine::ArenaRequestsForConfig(G->gpu, W, H, ChromaSubsampling::Yuv420,
						                                                                    DeliveredChromaFormat::Yuv420, a.cfg, ChromaGridStatus::Identified));
						const Gpu::ChromaGpuProcessResult cr = a.gceng->ProcessChromaPlanes(G->gpu, G->dispatch, c, car);
						if (cr.succeeded) { outCb = cr.outputCb; outCr = cr.outputCr; }
						else if (a.gpuFailures++ < 5) LOG("GPU chroma arm %s frame %d failed: %s", a.name.c_str(), t, cr.lastError.c_str());
					}
					else
					{
						const ChromaProcessResult cr = a.ceng->ProcessFrame(c);
						outCb = cr.outputCb; outCr = cr.outputCr;
					}
				}
				if (in.exportCellDiagnostics && a.cdg != nullptr && pm != nullptr && nm != nullptr && r.lumaActiveRefCount >= 2)
				{
					// per-cell blind c vs own-cell oracle c on the same refs; slots mapped by RefRole
					std::array<std::array<std::vector<double>, kMaxBlendRefs>, 3> cOr, ckk;
					std::vector<RefIn> rin = { RefIn{ ring.at(pr).get(), pm }, RefIn{ ring.at(nx).get(), nm } };
					OwnCellOracleC(a.cfg, cur, mY, rin, cOr, ckk, fcache);
					int slot[2] = { -1, -1 };
					for (int k = 0; k < r.lumaActiveRefCount && k < kMaxBlendRefs; ++k)
					{
						if (r.lumaRefRoles[k] == RefRole::PrevPeak && slot[0] < 0) slot[0] = k;
						else if (r.lumaRefRoles[k] == RefRole::NextPeak && slot[1] < 0) slot[1] = k;
					}
					if (slot[0] >= 0 && slot[1] >= 0 && !r.diagCellC[0][0].empty())
					{
						const int32_t hdr[4] = { t, static_cast<int32_t>(nCells), 3, 2 };
						std::fwrite(hdr, sizeof(int32_t), 4, a.cdg);
						std::vector<float> buf(nCells * 4);
						for (int b = 0; b < 3; ++b)
							for (int k = 0; k < 2; ++k)
							{
								for (size_t ci = 0; ci < nCells; ++ci)
								{
									const double eb = r.diagCellC[b][slot[k]][ci], eo = r.diagOwnCkk[b][slot[k]][ci];
									buf[ci * 4 + 0] = static_cast<float>(eb);
									buf[ci * 4 + 1] = static_cast<float>(cOr[b][k][ci]);
									buf[ci * 4 + 2] = static_cast<float>(eo);
									buf[ci * 4 + 3] = static_cast<float>(ckk[b][k][ci]);
									// self-check only where the engine's reference is active in this cell (inactive => engine C_kk = 0)
									if (std::isfinite(eo) && eo > 0.0 && std::isfinite(ckk[b][k][ci]))
									{
										++cdiagChecked;
										const double rel = std::fabs(eo - ckk[b][k][ci]) / (std::max)(1e-9, std::fabs(eo));
										cdiagMaxRel = (std::max)(cdiagMaxRel, rel);
										if (rel > 1e-6) ++cdiagMismatch;
									}
								}
								std::fwrite(buf.data(), sizeof(float), buf.size(), a.cdg);
							}
					}
				}
			}
			else if (!peak && (a.refSet != 0 || pm != nullptr || nm != nullptr))
			{
				std::vector<RefIn> rin;
				if (a.refSet != 0)
				{
					// ceiling robustness: the arm's reference SET (direct harness fields, or the U14 composed field to the anchor)
					std::string row = std::to_string(t);
					for (const auto& e : armRefs[ai].ox)
					{
						const CellMotionField* mf = nullptr;
						if (e.second) { const auto itc = composedByOffset.find(t - e.first); if (itc != composedByOffset.end()) mf = &itc->second; else ++a.nOxComposedMissing; }
						else mf = motionGet(t, e.first);
						if (mf == nullptr || !ring.count(e.first)) continue;
						rin.push_back(RefIn{ ring.at(e.first).get(), mf, e.second ? 1 : 0 });
						row += "," + std::to_string(e.first) + (e.second ? ":c" : ":d");
					}
					if (inWin)
					{
						++a.nOxFrames; a.nOxRefs += rin.size();
						if (a.oxLog != nullptr) std::fprintf(a.oxLog, "%s\n", row.c_str());
					}
				}
				else
				{
					if (pm != nullptr) rin.push_back(RefIn{ ring.at(pr).get(), pm });
					if (nm != nullptr) rin.push_back(RefIn{ ring.at(nx).get(), nm });
				}
				if (inWin && !rin.empty())
				{
					OracleOpts oo = a.oo;
					oo.defocusMask = trueDefocus.empty() ? nullptr : &trueDefocus;
					if (a.kind == ArmKind::OracleConvex) outY = RunOracleConvex(a.cfg, oo, cur, mY, rin, fcache);
					if (a.kind == ArmKind::OracleConvex && a.chromaOracle) RunOracleChroma(a.cfg, cur, mCb, mCr, rin, outCb, outCr, fcache);
					else if (a.kind == ArmKind::OracleLs) outY = RunLsOracleCv(a.cfg, cur, mY, rin, fcache);
				}
			}
			if (a.kind == ArmKind::Engine && !peak)
			{
				std::string base = a.name;
				const size_t gp = base.find("+gpu");
				if (gp != std::string::npos) base.erase(gp, 4);
				std::lock_guard<std::mutex> lk(xMu);
				auto it = lastOutByBase.find(base);
				if (it == lastOutByBase.end()) lastOutByBase[base] = outY;
				else
				{
					double mx = 0.0, sm = 0.0;
					for (size_t i = 0; i < outY.v.size(); ++i) { const double d = std::fabs(outY.v[i] - it->second.v[i]); mx = (std::max)(mx, d); sm += d; }
					auto& x = xcheck[base];
					x.first = (std::max)(x.first, mx);
					x.second += sm / static_cast<double>(outY.v.size());
					++xcheckN[base];
					lastOutByBase.erase(it);
				}
			}
			if (inWin)
			{
				std::vector<float> rec;
				ScoreCells(outY, outCb, outCr, cur, mY, mCb, mCr, rec, false);
				std::fwrite(rec.data(), sizeof(float), rec.size(), a.out);
				if (!peak) ++a.processed;
				if (a.c2x2) DumpC2x2(outDir + "\\c2x2\\" + a.name, t, 0, outY, outCb, outCr);
				if (a.gt) dumpRegions(a.gtf, outY);
			}
			a.secs += Secs(ta);
		};
		std::vector<size_t> gpuArms, cpuArms;
		for (size_t ai = 0; ai < arms.size(); ++ai) (arms[ai]->gpu ? gpuArms : cpuArms).push_back(ai);
		std::thread gpuThread([&]() { for (size_t ai : gpuArms) runArm(ai); }); // GPU arms: one context, strictly sequential
		parallelFor(static_cast<int>(cpuArms.size()), [&](int i) { runArm(cpuArms[i]); });
		gpuThread.join();
		if (((t - engineFrom) % 10) == 0 || t == winEnd - 1)
		{
			std::string line;
			for (auto& ap : arms) { char b[96]; std::snprintf(b, sizeof(b), " %s=%.0fs", ap->name.c_str(), ap->secs); line += b; }
			LOG("frame %d/%d shared %.0fs motion %.0fs |%s", t, winEnd - 1, secShared, secMotion, line.c_str());
		}
	}
	for (auto& ap : arms) { if (ap->out) std::fclose(ap->out); if (ap->cdg) std::fclose(ap->cdg); if (ap->gtf) std::fclose(ap->gtf); if (ap->oxLog) std::fclose(ap->oxLog); if (ap->oo.fdump) std::fclose(ap->oo.fdump); }
	if (gtMaster) std::fclose(gtMaster);
	if (gtRecv) std::fclose(gtRecv);
	if (defocusOut != nullptr)
	{
		std::fclose(defocusOut);
		const std::string tmp = defocusPath + ".tmp" + std::to_string(GetCurrentProcessId());
		if (defocusFrames == winLen) MoveFileExA(tmp.c_str(), defocusPath.c_str(), MOVEFILE_REPLACE_EXISTING);
		else DeleteFileA(tmp.c_str());
		LOG("defocus class (master, engine focus law): %d window frames -> %s", defocusFrames, defocusPath.c_str());
	}
	std::fclose(recvOut);
	decR.Close(); decM.Close();
	{
		std::FILE* rj = std::fopen((outDir + "\\run.txt").c_str(), "w");
		std::fprintf(rj, "cells_w=%d\ncells_h=%d\nwindow_start=%d\nwindow_len=%d\nfields_arm=sseY,meanErrY,sseC,lapE\nfields_recv=sseY,meanErrY,sseC,lapE,lapE_master\n", cw, ch, winStart, winLen);
		std::fprintf(rj, "cdiag_checked=%zu\ncdiag_mismatch=%zu\ncdiag_max_rel=%.3e\n", cdiagChecked, cdiagMismatch, cdiagMaxRel);
		for (auto& ap : arms) std::fprintf(rj, "arm=%s secs=%.1f processed=%zu gpu_failures=%zu box=%d%s\n", ap->name.c_str(), ap->secs, ap->processed, ap->gpuFailures, ap->boxFmt, ap->boxUnidentified ? "u" : "");
		for (auto& ap : arms)
			if (ap->refSet != 0)
				std::fprintf(rj, "oxstats %s window_frames_with_refs=%zu mean_K=%.2f composed_missing=%zu all_frames=%d\n", ap->name.c_str(), ap->nOxFrames,
				             ap->nOxFrames ? static_cast<double>(ap->nOxRefs) / ap->nOxFrames : 0.0, ap->nOxComposedMissing, ap->allFrames ? 1 : 0);
		// the configuration next to every number (owner rule 11-28): full engine Config per arm, oracle parts, refs, path
		for (auto& ap : arms)
		{
			const char* kind = ap->kind == ArmKind::Engine ? "engine" : (ap->kind == ArmKind::OracleConvex ? "oracle_convex" : (ap->kind == ArmKind::OracleLs ? "oracle_ls" : "other"));
			std::fprintf(rj, "carry=%s anchor_used_frames=%zu composed_field_frames=%zu direct_field_frames=%zu drift_barred_cells=%zu held_out_reject_cells=%zu drift_reduced_frames=%zu prevpeak2_frames=%zu cut_frames=%zu\n",
			             ap->name.c_str(), ap->nAnchorUsed, ap->nComposedField, ap->nDirectField, ap->nDriftBarredCells, ap->nHeldOutRejectCells,
			             ap->nDriftReduced, ap->nPrevPeak2, ap->nCutFrames);
			std::fprintf(rj, "arminputs=%s %s\n", ap->name.c_str(), ap->intended
			             ? (ap->refsAll ? (ap->refsAllTargets ? "intended(U7 cuts, no forced peaks, prevPeak2, U14 anchor + direct kDrift) refsAllT-variant(refs Peak+Reference, Reference frames stay targets, confirmed Peak)" : "intended(U7 cuts, no forced peaks, prevPeak2, U14 anchor + direct kDrift) refsAll-variant(refs Peak+Reference, confirmed Peak)")
			                            : "intended(U7 cuts, no forced peaks, prevPeak2, U14 anchor + direct kDrift)")
			             : "legacy(pre-11-28: forced peak every 8, anchor field == prev-peak field, kDrift 0, no U7, no prevPeak2)");
			std::fprintf(rj, "armcfg=%s kind=%s path=%s refs=%s chroma=%d box=%d oracle=[engineLike=%d gate=%d focus=%d pool=%d huber=%d bound=%d split=%d kappa=%.2f xf=%.2f xb=%.2f bands=%d hg=%.2f kb=%d,%d,%d ring=%d loco=%d grF=%.3f grR=%.3f grOr=%d grBand=%d calC=%s fdump=%d] cfg=[%s]\n",
			             ap->name.c_str(), kind, ap->gpu ? "gpu_production_engine(ProcessFrame,cpu_staging)" : "cpu", ap->trueRefs ? "true_peaks" : (ap->adjRefs ? "adjacent" : "blind_peaks"),
			             ap->chroma ? 1 : 0, ap->boxFmt, ap->oo.engineLike ? 1 : 0, ap->oo.gate ? 1 : 0, ap->oo.focus ? 1 : 0, ap->oo.pool ? 1 : 0, ap->oo.huber ? 1 : 0, ap->oo.bound ? 1 : 0,
			             ap->oo.useSplit ? 1 : 0, ap->oo.kappa, ap->oo.sigmaFine, ap->oo.sigmaBase, ap->oo.bandMask, ap->oo.hGrainK,
			             ap->oo.bandK[0], ap->oo.bandK[1], ap->oo.bandK[2], ap->oo.ringR, ap->oo.loco ? 1 : 0,
			             ap->oo.grFbPx, ap->oo.grResK, ap->oo.grOr ? 1 : 0, ap->oo.grBandMask,
			             ap->oo.calModel >= 0 ? g_gaCal[ap->oo.calModel].path.c_str() : "-", ap->gaDump ? 1 : 0, ConfigDump(ap->cfg).c_str());
		}
		for (auto& x : xcheck) std::fprintf(rj, "xcheck=%s frames=%d max_abs=%.6g mean_abs=%.6g\n", x.first.c_str(), xcheckN[x.first], x.second.first, x.second.second / (std::max)(1, xcheckN[x.first]));
		std::fprintf(rj, "camera=fits %zu valid %zu (shared CameraModel::Fitter on the harness pairs; P7 step + reference homographies: %s)%s\n",
		             camFits, camValid,
#ifdef TD_HAS_CAMFWD
		             "prev and next side",
#else
		             "prev side only (next side: vectors; build without TD_HAS_CAMFWD)",
#endif
#ifdef TD_HAS_OPT
		             ""
#else
		             " [harness built without TD_HAS_OPT: no camera input]"
#endif
		);
		if (G) std::fprintf(rj, "gpu_adapter=%s%s\n", G->adapter.c_str(), G->software ? " (software)" : "");
		std::fclose(rj);
	}
	LOG("done. cdiag own-cell C_kk check: %zu values, %zu mismatches (max rel %.2e)", cdiagChecked, cdiagMismatch, cdiagMaxRel);
	if (logf) std::fclose(logf);
	return 0;
}
