// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// td_grain_split_bridge.cpp: Thin read-only CLI bridge into unmodified C:\dev\vp-train2-build (commit 985feb71c)
// GrainLevel.h (CPU law v5, L1 NLF_t + L2 coherence gate + Option B multi-frame 8-back/4-ahead NeighbourWiener)
// and GrainSplit.h (single-frame unit-4 Wiener, strictly for negative-control physics comparisons).
//
// Two modes:
//   1. --split-multiframe <dir>  : reads <dir>/gs_req.bin (TDG2), composes adjacent flows via unchanged
//      VpComposed::Product (CPU 8x8 BlockField stand-in, VpComposed::kBlockStep = 8), runs unchanged
//      GrainLevel::Estimator + GrainLevel::NeighbourWiener (luma-only, with cut/fade/epoch isolation and
//      optional per-pair trust grid), and writes <dir>/gs_out.bin + <dir>/gs_status.txt.
//   2. --split-singleframe <dir> : reads <dir>/gs_req.bin (TDG2), runs unchanged GrainSplit::Compute per frame
//      (strictly for Red-Team negative-control comparisons), and writes <dir>/gs_out.bin + <dir>/gs_status.txt.
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <VP-V/modules/repair/grain_split/GrainLevel.h>
#include <VP-V/modules/repair/grain_split/GrainSplit.h>
#include <VP-V/core/vprenderer/GrainPreserve.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <string>
#include <utility>
#include <vector>

namespace
{
	constexpr const char* kProductCommit = "985feb71c";
	constexpr int32_t kMaxFrames = 4096;
	constexpr int32_t kMaxDim = 16384;
	constexpr uint64_t kMaxPixels = 67108864ULL; // 64M pixels OOM cap (M13)

	GrainLevel::Reset ResetFromByte(uint8_t v)
	{
		switch (v)
		{
		case 0u: return GrainLevel::Reset::None;
		case 1u: return GrainLevel::Reset::Cut;
		case 2u: return GrainLevel::Reset::FadeStart;
		case 3u: return GrainLevel::Reset::MotionEpoch;
		case 4u: return GrainLevel::Reset::SettingsChange;
		default: return GrainLevel::Reset::None;
		}
	}

	template <class T>
	bool ReadPod(std::FILE* f, T& v)
	{
		return std::fread(&v, sizeof(T), 1, f) == 1;
	}

	const char* ModeString(GrainLevel::Mode m, int usedNeighbours, int minNeighbours)
	{
		switch (m)
		{
		case GrainLevel::Mode::Temporal:
			return "Temporal";
		case GrainLevel::Mode::TemporalLagged:
			return "TemporalLagged";
		case GrainLevel::Mode::SingleFrame:
			return (usedNeighbours >= minNeighbours) ? "TemporalAhead" : "SingleFrame";
		}
		return "SingleFrame";
	}

	class MotionPairSource final : public VpComposed::IPairSource
	{
	public:
		int srcW = 0;
		int srcH = 0;
		int flowW = 0;
		int flowH = 0;
		int nFrames = 0;
		std::vector<int32_t> frameEpoch;
		std::vector<uint8_t> present;
		std::vector<uint8_t> hasTrust;
		std::vector<std::vector<float>> fwdX;
		std::vector<std::vector<float>> fwdY;
		std::vector<std::vector<float>> bwdX;
		std::vector<std::vector<float>> bwdY;
		std::vector<std::vector<float>> trust;

		bool Adjacent(uint64_t from, uint64_t to, VpComposed::PairField& out, std::string* why) const override
		{
			out = VpComposed::PairField{};
			if (flowW <= 0 || flowH <= 0 || srcW <= 0 || srcH <= 0)
			{
				if (why)
					*why = "no flow grid";
				return false;
			}
			if (from >= static_cast<uint64_t>(nFrames) || to >= static_cast<uint64_t>(nFrames))
			{
				if (why)
					*why = "frame out of sequence";
				return false;
			}
			if (!frameEpoch.empty() &&
				(from >= frameEpoch.size() || to >= frameEpoch.size() ||
				 frameEpoch[static_cast<size_t>(from)] != frameEpoch[static_cast<size_t>(to)]))
			{
				if (why)
					*why = "cross-epoch pair";
				return false;
			}
			const bool isFwd = (to == from + 1u);
			const bool isBwd = (from == to + 1u);
			if (!isFwd && !isBwd)
			{
				if (why)
					*why = "non-adjacent pair";
				return false;
			}
			const size_t k = static_cast<size_t>(isFwd ? from : to);
			if (k >= present.size() || present[k] == 0u)
			{
				if (why)
					*why = "pair absent";
				return false;
			}
			const size_t n = static_cast<size_t>(flowW) * static_cast<size_t>(flowH);
			out.valid = true;
			out.gridW = flowW;
			out.gridH = flowH;
			out.cellPx = static_cast<double>(srcW) / static_cast<double>(flowW);
			out.cellPxY = static_cast<double>(srcH) / static_cast<double>(flowH);
			out.vx = isFwd ? fwdX[k] : bwdX[k];
			out.vy = isFwd ? fwdY[k] : bwdY[k];
			out.trust.assign(n, 0.0f);
			const bool usePairTrust = (k < hasTrust.size() && hasTrust[k] != 0u && k < trust.size() && trust[k].size() == n);
			for (size_t i = 0; i < n; ++i)
			{
				if (std::isfinite(out.vx[i]) && std::isfinite(out.vy[i]))
				{
					if (usePairTrust)
					{
						const float tv = trust[k][i];
						out.trust[i] = std::isfinite(tv) ? (std::max)(0.0f, (std::min)(1.0f, tv)) : 0.0f;
						if (!(out.trust[i] > 0.0f))
						{
							out.vx[i] = 0.0f;
							out.vy[i] = 0.0f;
						}
					}
					else
					{
						out.trust[i] = 1.0f;
					}
				}
				else
				{
					out.vx[i] = 0.0f;
					out.vy[i] = 0.0f;
				}
			}
			return true;
		}
	};

	GrainLevel::BlockField PlaneToBlockField(const VpComposed::PlanePtr& plane, int w, int h, int blockPx)
	{
		GrainLevel::BlockField bf;
		bf.Init(w, h, blockPx, 0.0, 0.0, false);
		if (!plane || w <= 0 || h <= 0)
			return bf;
		const double maxPx = static_cast<double>(w - 1);
		const double maxPy = static_cast<double>(h - 1);
		for (int by = 0; by < bf.bh; ++by)
		{
			const double cy = (std::min)((std::max)((by + 0.5) * static_cast<double>(blockPx) - 0.5, 0.0), maxPy);
			for (int bx = 0; bx < bf.bw; ++bx)
			{
				const double cx = (std::min)((std::max)((bx + 0.5) * static_cast<double>(blockPx) - 0.5, 0.0), maxPx);
				const VpComposed::Sampled s = VpComposed::Product::Value(plane, cx, cy);
				const size_t idx = static_cast<size_t>(by) * static_cast<size_t>(bf.bw) + static_cast<size_t>(bx);
				if (s.trust > 0.0f && std::isfinite(s.dx) && std::isfinite(s.dy))
				{
					bf.vx[idx] = static_cast<double>(s.dx);
					bf.vy[idx] = static_cast<double>(s.dy);
					bf.trusted[idx] = 1u;
				}
			}
		}
		return bf;
	}

	struct RequestData
	{
		int32_t w = 0;
		int32_t h = 0;
		int32_t nFrames = 0;
		int32_t sourceBits = 10;
		double sourceHz = 24.0;
		int32_t maxBack = 8;
		int32_t maxAhead = 4;
		int32_t flowW = 0;
		int32_t flowH = 0;
		int32_t numFlowPairs = 0;
		std::vector<uint8_t> frameReset;
		std::vector<uint8_t> frameFading;
		std::vector<int32_t> frameEpoch;
		std::vector<std::vector<float>> rawFrames;
		std::vector<GrainSplit::Plane> planes;
		MotionPairSource pairSource;
	};

	bool LoadRequest(const std::string& reqPath, RequestData& req)
	{
		std::FILE* f = std::fopen(reqPath.c_str(), "rb");
		if (!f)
		{
			std::fprintf(stderr, "td_grain_split_bridge: cannot open %s\n", reqPath.c_str());
			return false;
		}
		char magic[4] = {};
		if (std::fread(magic, 1, 4, f) != 4 || std::memcmp(magic, "TDG2", 4) != 0)
		{
			std::fclose(f);
			std::fprintf(stderr, "td_grain_split_bridge: bad magic (expected TDG2)\n");
			return false;
		}
		const bool ok = ReadPod(f, req.w) && ReadPod(f, req.h) && ReadPod(f, req.nFrames) &&
			ReadPod(f, req.sourceBits) && ReadPod(f, req.sourceHz) &&
			ReadPod(f, req.maxBack) && ReadPod(f, req.maxAhead) &&
			ReadPod(f, req.flowW) && ReadPod(f, req.flowH) && ReadPod(f, req.numFlowPairs);
		if (!ok || req.w <= 0 || req.h <= 0 || req.w > kMaxDim || req.h > kMaxDim ||
			static_cast<uint64_t>(req.w) * static_cast<uint64_t>(req.h) > kMaxPixels ||
			req.nFrames <= 0 || req.nFrames > kMaxFrames ||
			req.sourceBits < 8 || req.sourceBits > 16 || !std::isfinite(req.sourceHz) || !(req.sourceHz > 0.0) ||
			req.maxBack < 0 || req.maxAhead < 0 ||
			req.flowW < 0 || req.flowH < 0 || req.flowW > kMaxDim || req.flowH > kMaxDim ||
			static_cast<uint64_t>(req.flowW) * static_cast<uint64_t>(req.flowH) > kMaxPixels ||
			req.numFlowPairs < 0 || req.numFlowPairs > (req.nFrames - 1))
		{
			std::fclose(f);
			std::fprintf(stderr, "td_grain_split_bridge: invalid header or bounds exceeded\n");
			return false;
		}
		if (req.numFlowPairs > 0 && (req.flowW <= 0 || req.flowH <= 0))
		{
			std::fclose(f);
			std::fprintf(stderr, "td_grain_split_bridge: non-zero numFlowPairs with empty flow grid\n");
			return false;
		}

		// Per-frame metadata (TDG2): reset (uint8: 0..4), fading (uint8: 0..1), epoch (int32).
		req.frameReset.assign(static_cast<size_t>(req.nFrames), 0u);
		req.frameFading.assign(static_cast<size_t>(req.nFrames), 0u);
		req.frameEpoch.assign(static_cast<size_t>(req.nFrames), 0);
		for (int t = 0; t < req.nFrames; ++t)
		{
			const size_t ti = static_cast<size_t>(t);
			uint8_t rByte = 0u;
			uint8_t fByte = 0u;
			int32_t ep = 0;
			if (!ReadPod(f, rByte) || !ReadPod(f, fByte) || !ReadPod(f, ep))
			{
				std::fclose(f);
				std::fprintf(stderr, "td_grain_split_bridge: truncated frame metadata %d\n", t);
				return false;
			}
			if (rByte > 4u || fByte > 1u)
			{
				std::fclose(f);
				std::fprintf(stderr, "td_grain_split_bridge: invalid frame metadata enum at %d (reset=%u, fading=%u)\n",
					t, static_cast<unsigned>(rByte), static_cast<unsigned>(fByte));
				return false;
			}
			req.frameReset[ti] = rByte;
			req.frameFading[ti] = fByte;
			req.frameEpoch[ti] = ep;
		}

		const size_t pixels = static_cast<size_t>(req.w) * static_cast<size_t>(req.h);
		req.rawFrames.resize(static_cast<size_t>(req.nFrames));
		req.planes.resize(static_cast<size_t>(req.nFrames));
		for (int t = 0; t < req.nFrames; ++t)
		{
			const size_t ti = static_cast<size_t>(t);
			req.rawFrames[ti].resize(pixels, 0.0f);
			if (std::fread(req.rawFrames[ti].data(), sizeof(float), pixels, f) != pixels)
			{
				std::fclose(f);
				std::fprintf(stderr, "td_grain_split_bridge: truncated luma plane %d\n", t);
				return false;
			}
			req.planes[ti] = GrainSplit::Plane(req.w, req.h, 0.0);
			for (size_t i = 0; i < pixels; ++i)
				req.planes[ti].v[i] = static_cast<double>(req.rawFrames[ti][i]);
		}

		req.pairSource.srcW = req.w;
		req.pairSource.srcH = req.h;
		req.pairSource.flowW = req.flowW;
		req.pairSource.flowH = req.flowH;
		req.pairSource.nFrames = req.nFrames;
		req.pairSource.frameEpoch = req.frameEpoch;
		req.pairSource.present.assign(static_cast<size_t>(req.numFlowPairs), 0u);
		req.pairSource.hasTrust.assign(static_cast<size_t>(req.numFlowPairs), 0u);
		req.pairSource.fwdX.resize(static_cast<size_t>(req.numFlowPairs));
		req.pairSource.fwdY.resize(static_cast<size_t>(req.numFlowPairs));
		req.pairSource.bwdX.resize(static_cast<size_t>(req.numFlowPairs));
		req.pairSource.bwdY.resize(static_cast<size_t>(req.numFlowPairs));
		req.pairSource.trust.resize(static_cast<size_t>(req.numFlowPairs));

		const bool flowHalfOk = (req.flowW == req.w / 2 || req.flowW == (req.w + 1) / 2) &&
			(req.flowH == req.h / 2 || req.flowH == (req.h + 1) / 2);
		if (req.numFlowPairs > 0 && !flowHalfOk)
		{
			std::fclose(f);
			std::fprintf(stderr, "td_grain_split_bridge: flow grid (%d x %d) is not half-res of source (%d x %d)\n",
				req.flowW, req.flowH, req.w, req.h);
			return false;
		}
		const size_t flowElems = static_cast<size_t>(req.flowW) * static_cast<size_t>(req.flowH);
		for (int k = 0; k < req.numFlowPairs; ++k)
		{
			const size_t ki = static_cast<size_t>(k);
			uint8_t pres = 0u;
			if (!ReadPod(f, pres) || pres > 1u)
			{
				std::fclose(f);
				std::fprintf(stderr, "td_grain_split_bridge: truncated/invalid flow pair flag %d\n", k);
				return false;
			}
			req.pairSource.present[ki] = pres;
			if (pres == 0u)
				continue;

			req.pairSource.fwdX[ki].resize(flowElems, 0.0f);
			req.pairSource.fwdY[ki].resize(flowElems, 0.0f);
			req.pairSource.bwdX[ki].resize(flowElems, 0.0f);
			req.pairSource.bwdY[ki].resize(flowElems, 0.0f);
			if (std::fread(req.pairSource.fwdX[ki].data(), sizeof(float), flowElems, f) != flowElems ||
				std::fread(req.pairSource.fwdY[ki].data(), sizeof(float), flowElems, f) != flowElems ||
				std::fread(req.pairSource.bwdX[ki].data(), sizeof(float), flowElems, f) != flowElems ||
				std::fread(req.pairSource.bwdY[ki].data(), sizeof(float), flowElems, f) != flowElems)
			{
				std::fclose(f);
				std::fprintf(stderr, "td_grain_split_bridge: truncated flow pair payload %d\n", k);
				return false;
			}
			// Input motion pairs arrive in half-res pixel units; VpComposed::PairField expects full-res source pixels.
			for (size_t i = 0; i < flowElems; ++i)
			{
				req.pairSource.fwdX[ki][i] *= 2.0f;
				req.pairSource.fwdY[ki][i] *= 2.0f;
				req.pairSource.bwdX[ki][i] *= 2.0f;
				req.pairSource.bwdY[ki][i] *= 2.0f;
			}

			uint8_t ht = 0u;
			if (!ReadPod(f, ht) || ht > 1u)
			{
				std::fclose(f);
				std::fprintf(stderr, "td_grain_split_bridge: truncated/invalid trust flag at pair %d\n", k);
				return false;
			}
			req.pairSource.hasTrust[ki] = ht;
			if (ht != 0u)
			{
				req.pairSource.trust[ki].resize(flowElems, 0.0f);
				if (std::fread(req.pairSource.trust[ki].data(), sizeof(float), flowElems, f) != flowElems)
				{
					std::fclose(f);
					std::fprintf(stderr, "td_grain_split_bridge: truncated trust payload at pair %d\n", k);
					return false;
				}
			}
		}

		std::fclose(f);
		return true;
	}

	int RunMultiFrame(const std::string& dir)
	{
		RequestData req;
		if (!LoadRequest(dir + "/gs_req.bin", req))
			return 2;

		GrainSplit::Params sp = GrainSplit::DefaultParams();
		sp.sourceBits = req.sourceBits;
		const double scale = GrainPreserve::GrainScale(static_cast<double>(req.h));
		const int B = (std::max)(1, static_cast<int>(std::floor(sp.blockPx * scale + 0.5)));

		const int effBack = (std::max)(0, (std::min)(req.maxBack, static_cast<int>(VpComposed::kBackCeiling)));
		const int effAhead = (std::max)(0, (std::min)(req.maxAhead, static_cast<int>(VpSkeleton::kAheadCeiling)));

		GrainLevel::Params gp;
		gp.split = sp;
		gp.backFrames = effBack;
		gp.aheadFrames = effAhead;

		const size_t nFrames = static_cast<size_t>(req.nFrames);
		const size_t pixels = static_cast<size_t>(req.w) * static_cast<size_t>(req.h);

		// Compute unit-4 splits and D = d1 + d2 bands for all frames in the sequence via unchanged GrainSplit.h.
		std::vector<GrainSplit::Split> u4(nFrames);
		std::vector<GrainSplit::Plane> bandD(nFrames);
		for (size_t t = 0; t < nFrames; ++t)
		{
			u4[t] = GrainSplit::Compute(req.planes[t], scale, B, sp);
			bandD[t] = GrainLevel::BandD(u4[t]);
		}

		// Compose adjacent motion fields across [maxBack back, maxAhead ahead] via unchanged VpComposed::Product.
		VpComposed::Product composed(&req.pairSource);
		composed.SetSourceSize(req.w, req.h);
		composed.SetMode(false);
		composed.Activate(VpComposed::Reader::P10gGrainLevel, true);
		VpComposed::Need stdNeed;
		stdNeed.back = static_cast<uint16_t>(effBack);
		stdNeed.ahead = static_cast<uint16_t>(effAhead);
		VpComposed::Need llNeed;
		llNeed.back = static_cast<uint16_t>(effBack);
		llNeed.ahead = 0u;
		composed.SetNeed(VpComposed::Reader::P10gGrainLevel, stdNeed, llNeed);
		composed.SetReaderStep(VpComposed::Reader::P10gGrainLevel, VpComposed::kBlockStep);
		composed.SetWindow(static_cast<unsigned>(effAhead), static_cast<unsigned>(effBack));

		GrainLevel::Estimator est(gp);
		const GrainLevel::Window win = GrainLevel::WindowFor(gp, false, false, effAhead);

		const std::string outPath = dir + "/gs_out.bin";
		std::FILE* of = std::fopen(outPath.c_str(), "wb");
		if (!of)
		{
			std::fprintf(stderr, "td_grain_split_bridge: cannot open %s\n", outPath.c_str());
			return 2;
		}
		std::ofstream st(dir + "/gs_status.txt");
		if (!st)
		{
			std::fclose(of);
			std::fprintf(stderr, "td_grain_split_bridge: cannot open gs_status.txt\n");
			return 2;
		}
		st << "law_version=" << GrainLevel::kLawVersion
		   << " unit_version=" << GrainSplit::kUnitVersion
		   << " commit=" << kProductCommit
		   << " vector_form=block8x8_cpu_standin"
		   << " block_step=" << VpComposed::kBlockStep << "\n";

		std::vector<float> cleanOut(pixels, 0.0f);
		std::vector<float> grainOut(pixels, 0.0f);
		int totalNonFinite = 0;

		for (int t = 0; t < req.nFrames; ++t)
		{
			const size_t ti = static_cast<size_t>(t);
			const GrainLevel::Reset resetKind = ResetFromByte(req.frameReset[ti]);
			const bool isFading = req.frameFading[ti] != 0u;
			const int curEpoch = static_cast<int>(req.frameEpoch[ti]);
			const bool epochChanged = (t > 0 && req.frameEpoch[ti] != req.frameEpoch[ti - 1u]);
			if (resetKind != GrainLevel::Reset::None || epochChanged)
				composed.Invalidate();

			const VpComposed::Reached reached = composed.Prepare(static_cast<uint64_t>(t));

			GrainLevel::BlockField prevField;
			bool hasPrevField = false;
			if (t > 0 && !epochChanged && resetKind == GrainLevel::Reset::None && !isFading && reached.back >= 1u)
			{
				VpComposed::PlanePtr prevPlane;
				if (composed.Acquire(static_cast<uint64_t>(t), VpComposed::Dir::Back, 1u, prevPlane) == VpComposed::Got::Ok && prevPlane)
				{
					// PlaneToBlockField uses VpComposed::kBlockStep = 8 (GrainLevel.h Neighbour::field CPU stand-in, not GPU per-pixel warp).
					prevField = PlaneToBlockField(prevPlane, req.w, req.h, VpComposed::kBlockStep);
					hasPrevField = prevField.Has();
				}
			}

			GrainLevel::Context ctx;
			ctx.sourceHz = req.sourceHz;
			ctx.reset = resetKind;
			ctx.fading = isFading;
			ctx.engineOn = true;
			ctx.pairTrusted = hasPrevField;
			ctx.lagged = false;
			ctx.field = hasPrevField ? &prevField : nullptr;

			const GrainLevel::Result t1 = est.Step(u4[ti], ctx);

			std::vector<GrainLevel::Neighbour> neighbours;
			neighbours.reserve(static_cast<size_t>(reached.back) + static_cast<size_t>(reached.ahead));
			int offeredBack = 0;
			int offeredAhead = 0;
			// Fade frames stay strictly unit-4 single-frame (GrainLevel.h:24); cut/epoch frames still isolate cross-epoch neighbours strictly.
			const bool allowNeighbours = !isFading && resetKind != GrainLevel::Reset::FadeStart;
			if (allowNeighbours)
			{
				for (uint16_t k = 1u; k <= reached.back; ++k)
				{
					const int refIdx = t - static_cast<int>(k);
					if (refIdx < 0 || req.frameEpoch[static_cast<size_t>(refIdx)] != req.frameEpoch[ti])
						break;
					VpComposed::PlanePtr plane;
					if (composed.Acquire(static_cast<uint64_t>(t), VpComposed::Dir::Back, k, plane) != VpComposed::Got::Ok || !plane)
						break;
					GrainLevel::Neighbour nb;
					nb.d = &bandD[static_cast<size_t>(refIdx)];
					nb.field = PlaneToBlockField(plane, req.w, req.h, VpComposed::kBlockStep);
					nb.epoch = static_cast<int>(req.frameEpoch[static_cast<size_t>(refIdx)]);
					nb.offset = -static_cast<int>(k);
					nb.fact = GrainLevel::RepeatFact::Unknown;
					neighbours.push_back(std::move(nb));
					++offeredBack;
				}
				for (uint16_t k = 1u; k <= reached.ahead; ++k)
				{
					const int refIdx = t + static_cast<int>(k);
					if (refIdx >= req.nFrames || req.frameEpoch[static_cast<size_t>(refIdx)] != req.frameEpoch[ti])
						break;
					VpComposed::PlanePtr plane;
					if (composed.Acquire(static_cast<uint64_t>(t), VpComposed::Dir::Ahead, k, plane) != VpComposed::Got::Ok || !plane)
						break;
					GrainLevel::Neighbour nb;
					nb.d = &bandD[static_cast<size_t>(refIdx)];
					nb.field = PlaneToBlockField(plane, req.w, req.h, VpComposed::kBlockStep);
					nb.epoch = static_cast<int>(req.frameEpoch[static_cast<size_t>(refIdx)]);
					nb.offset = static_cast<int>(k);
					nb.fact = GrainLevel::RepeatFact::Unknown;
					neighbours.push_back(std::move(nb));
					++offeredAhead;
				}
			}

			const GrainLevel::NeighbourResult nr = GrainLevel::NeighbourWiener(u4[ti], t1, neighbours, curEpoch, win, gp);

			int nonFiniteCount = 0;
			for (size_t i = 0; i < pixels; ++i)
			{
				const double cleanVal = u4[ti].base.v[i] + nr.cleanD.v[i];
				if (!std::isfinite(cleanVal))
				{
					// H6: NEVER silently substitute single-frame u4[ti].clean.v[i]; record visibly and fail closed!
					++nonFiniteCount;
					cleanOut[i] = std::numeric_limits<float>::quiet_NaN();
					grainOut[i] = std::numeric_limits<float>::quiet_NaN();
				}
				else
				{
					const float c32 = static_cast<float>(cleanVal);
					cleanOut[i] = c32;
					grainOut[i] = req.rawFrames[ti][i] - c32;
				}
			}
			totalNonFinite += nonFiniteCount;

			if (std::fwrite(cleanOut.data(), sizeof(float), pixels, of) != pixels ||
				std::fwrite(grainOut.data(), sizeof(float), pixels, of) != pixels)
			{
				std::fclose(of);
				std::fprintf(stderr, "td_grain_split_bridge: write failed at frame %d\n", t);
				return 2;
			}

			char keffBuf[64];
			std::snprintf(keffBuf, sizeof(keffBuf), "%.6f", nr.meanKeff);
			st << "frame " << t
			   << " mode=" << ModeString(t1.mode, nr.usedNeighbours, gp.minNeighbours)
			   << " neighbours_used=" << nr.usedNeighbours
			   << " mean_keff=" << keffBuf
			   << " back=" << offeredBack
			   << " ahead=" << offeredAhead
			   << " dropped_repeat=" << nr.droppedRepeat
			   << " fallback_pixels=" << nr.fallbackPixels
			   << " pixels=" << nr.pixels
			   << " psd_white=" << (nr.psdWhite ? 1 : 0)
			   << " nonfinite=" << nonFiniteCount << "\n";

			composed.Prune(static_cast<uint64_t>(t + 1), static_cast<uint64_t>(req.nFrames));
		}

		std::fclose(of);
		st.flush();
		if (totalNonFinite > 0)
		{
			std::fprintf(stderr, "td_grain_split_bridge: non-finite clean output detected (%d pixels)\n", totalNonFinite);
			return 3;
		}
		return 0;
	}

	int RunSingleFrame(const std::string& dir)
	{
		RequestData req;
		if (!LoadRequest(dir + "/gs_req.bin", req))
			return 2;

		GrainSplit::Params sp = GrainSplit::DefaultParams();
		sp.sourceBits = req.sourceBits;
		const double scale = GrainPreserve::GrainScale(static_cast<double>(req.h));
		const int B = (std::max)(1, static_cast<int>(std::floor(sp.blockPx * scale + 0.5)));
		const size_t pixels = static_cast<size_t>(req.w) * static_cast<size_t>(req.h);

		const std::string outPath = dir + "/gs_out.bin";
		std::FILE* of = std::fopen(outPath.c_str(), "wb");
		if (!of)
		{
			std::fprintf(stderr, "td_grain_split_bridge: cannot open %s\n", outPath.c_str());
			return 2;
		}
		std::ofstream st(dir + "/gs_status.txt");
		if (!st)
		{
			std::fclose(of);
			std::fprintf(stderr, "td_grain_split_bridge: cannot open gs_status.txt\n");
			return 2;
		}
		st << "law_version=0 unit_version=" << GrainSplit::kUnitVersion
		   << " commit=" << kProductCommit << "\n";

		std::vector<float> cleanOut(pixels, 0.0f);
		std::vector<float> grainOut(pixels, 0.0f);
		int totalNonFinite = 0;

		for (int t = 0; t < req.nFrames; ++t)
		{
			const size_t ti = static_cast<size_t>(t);
			const GrainSplit::Split u4 = GrainSplit::Compute(req.planes[ti], scale, B, sp);
			int nonFiniteCount = 0;
			for (size_t i = 0; i < pixels; ++i)
			{
				const double cv = u4.clean.v[i];
				if (!std::isfinite(cv))
				{
					++nonFiniteCount;
					cleanOut[i] = std::numeric_limits<float>::quiet_NaN();
					grainOut[i] = std::numeric_limits<float>::quiet_NaN();
				}
				else
				{
					const float c32 = static_cast<float>(cv);
					cleanOut[i] = c32;
					grainOut[i] = req.rawFrames[ti][i] - c32;
				}
			}
			totalNonFinite += nonFiniteCount;
			if (std::fwrite(cleanOut.data(), sizeof(float), pixels, of) != pixels ||
				std::fwrite(grainOut.data(), sizeof(float), pixels, of) != pixels)
			{
				std::fclose(of);
				std::fprintf(stderr, "td_grain_split_bridge: write failed at frame %d\n", t);
				return 2;
			}
			st << "frame " << t
			   << " mode=SingleFrame"
			   << " neighbours_used=0"
			   << " mean_keff=0.000000"
			   << " back=0"
			   << " ahead=0"
			   << " dropped_repeat=0"
			   << " fallback_pixels=" << pixels
			   << " pixels=" << pixels
			   << " psd_white=0"
			   << " nonfinite=" << nonFiniteCount << "\n";
		}

		std::fclose(of);
		st.flush();
		if (totalNonFinite > 0)
		{
			std::fprintf(stderr, "td_grain_split_bridge: non-finite single-frame output detected (%d pixels)\n", totalNonFinite);
			return 3;
		}
		return 0;
	}
}

int main(int argc, char** argv)
{
	if (argc >= 3 && std::strcmp(argv[1], "--split-multiframe") == 0)
		return RunMultiFrame(argv[2]);
	if (argc >= 3 && std::strcmp(argv[1], "--split-singleframe") == 0)
		return RunSingleFrame(argv[2]);
	std::fprintf(stderr, "usage: td_grain_split_bridge --split-multiframe <dir> | --split-singleframe <dir>\n");
	return 2;
}
