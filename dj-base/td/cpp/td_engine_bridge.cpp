// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// td_engine_bridge.cpp: Thin read-only CLI bridge into unmodified D:\codex\vp-td-engine (1d1b4463).
//
// Three modes:
//   1. --solve-batch : reads weight-solve queries on stdin, invokes TdV2::SolveCappedWeights,
//      TdV2::SolveCappedWeightsFp32, TdV2::DecideCellBand, and TdV2::DecideHBand verbatim from
//      TdV2UnifiedDecision.h, and emits IEEE-754 %.17g exact results on stdout.
//   2. --run-unified <dir> : reads <dir>/engine_req.bin (TDU4), optionally runs
//      QualityPattern::FrameRoleDetector(2) + chronological warm-up frames to drive
//      CarriedFrameTracker, runs TdV2::UnifiedEngine::Process with FillReferenceProducts
//      and unmodified BestCarriedNeighbours (8 back, 6 ahead) unchanged, and writes
//      <dir>/engine_out.bin + <dir>/engine_status.txt (including exact chosen donors).
//   3. --run-unified-seq <dir> : reads <dir>/engine_seq_req.bin (TDS1), constructs ONE
//      persistent TdV2::UnifiedEngine(cfg), and processes all sequential frames in-order so
//      Memory::ramps, Memory::hcells, and CarriedFrameTracker stay genuinely warm across frames,
//      writing <dir>/engine_seq_out.bin + <dir>/engine_seq_status.txt.
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <VP-V/modules/input/source_analysis/identity/quality_pattern/FrameRoleDetector.h>
#include <VP-V/modules/input/source_analysis/identity/quality_pattern/QualityPatternRecord.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2UnifiedDecision.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2UnifiedEngine.h>
#include <VP-V/modules/repair/temporal_detail/v2/products/TdV2ReferenceProducts.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace
{
	using namespace TdV2;

	double ParseDoubleToken(const std::string& tok)
	{
		if (tok == "nan" || tok == "NaN" || tok == "-nan")
			return std::numeric_limits<double>::quiet_NaN();
		if (tok == "inf" || tok == "+inf" || tok == "Inf")
			return std::numeric_limits<double>::infinity();
		if (tok == "-inf" || tok == "-Inf")
			return -std::numeric_limits<double>::infinity();
		return std::strtod(tok.c_str(), nullptr);
	}

	const char* ReasonName(UnifiedDecisionResult::Reason r)
	{
		typedef UnifiedDecisionResult::Reason R;
		switch (r)
		{
		case R::Ok: return "Ok";
		case R::NoDonors: return "NoDonors";
		case R::BadArguments: return "BadArguments";
		case R::BadConfig: return "BadConfig";
		case R::NonFiniteC: return "NonFiniteC";
		case R::NonFiniteEvidence: return "NonFiniteEvidence";
		case R::NoUsableDonor: return "NoUsableDonor";
		case R::ZeroDifference: return "ZeroDifference";
		case R::ZeroSumCap: return "ZeroSumCap";
		case R::SolveSingular: return "SolveSingular";
		case R::ZeroWeights: return "ZeroWeights";
		case R::DonorDropped: return "DonorDropped";
		}
		return "Unknown";
	}

	AmountRule RuleFromIndex(int idx)
	{
		switch (idx)
		{
		case 0: return AmountRule::Fixed;
		case 1: return AmountRule::MatchOnly;
		case 2: return AmountRule::DifferenceOnly;
		case 3: return AmountRule::MatchTimesDifference;
		case 4: return AmountRule::ExpectedError;
		default: return AmountRule::MatchTimesDifference;
		}
	}

	int RunSolveBatch()
	{
		std::string line;
		while (std::getline(std::cin, line))
		{
			if (line.empty())
				continue;
			std::istringstream ss(line);
			std::string cmd;
			ss >> cmd;
			if (cmd == "END")
				break;

			if (cmd == "SOLVE64" || cmd == "SOLVE32")
			{
				int n = 0;
				std::string tok;
				if (!(ss >> n >> tok) || n < 1 || n > kUnifiedMaxDonors || n > kMaxBlendRefs)
				{
					std::fprintf(stderr, "td_engine_bridge: invalid %s donor count n=%d (expected 1..%d)\n",
						cmd.c_str(), n, (std::min)(kUnifiedMaxDonors, kMaxBlendRefs));
					return 2;
				}
				const double sumCap = ParseDoubleToken(tok);
				double C[kMaxBlendRefs][kMaxBlendRefs] = {};
				for (int i = 0; i < n; ++i)
				{
					for (int j = 0; j < n; ++j)
					{
						if (!(ss >> tok))
						{
							std::fprintf(stderr, "td_engine_bridge: truncated %s C matrix at (%d,%d)\n",
								cmd.c_str(), i, j);
							return 2;
						}
						C[i][j] = ParseDoubleToken(tok);
					}
				}
				std::array<double, kUnifiedMaxDonors> g{};
				for (int i = 0; i < n; ++i)
				{
					if (!(ss >> tok))
					{
						std::fprintf(stderr, "td_engine_bridge: truncated %s g vector at %d\n",
							cmd.c_str(), i);
						return 2;
					}
					g[static_cast<size_t>(i)] = ParseDoubleToken(tok);
				}
				const CappedSolveResult r = (cmd == "SOLVE32")
					? SolveCappedWeightsFp32(C, g, n, sumCap)
					: SolveCappedWeights(C, g, n, sumCap);
				std::printf("%d %.17g %.17g %.17g\n",
					r.solved ? 1 : 0, r.weights[0], r.weights[1], r.weights[2]);
				std::fflush(stdout);
				continue;
			}

			if (cmd == "DECIDE" || cmd == "DECIDEH")
			{
				int ruleIdx = 3, sourceBits = 10, fp32 = 0, band = 0, n = 0;
				std::string tStr, tExp, tCk, tCf, tCz, tQb;
				if (!(ss >> ruleIdx >> tStr >> sourceBits >> fp32 >> tExp >> tCk >> tCf >> tCz >> tQb >> band >> n) ||
					ruleIdx < 0 || ruleIdx > 4 || n < 0 || n > kUnifiedMaxDonors || n > kMaxBlendRefs)
				{
					std::fprintf(stderr, "td_engine_bridge: invalid %s header/bounds (ruleIdx=%d, n=%d)\n",
						cmd.c_str(), ruleIdx, n);
					return 2;
				}

				UnifiedDecisionConfig cfg;
				cfg.rule = RuleFromIndex(ruleIdx);
				cfg.strength = ParseDoubleToken(tStr);
				cfg.sourceBits = sourceBits;
				cfg.fp32Solve = fp32 != 0;
				cfg.expectedSumCap = ParseDoubleToken(tExp);
				cfg.consistencyK = ParseDoubleToken(tCk);
				cfg.consistencyFull = ParseDoubleToken(tCf);
				cfg.consistencyZero = ParseDoubleToken(tCz);
				cfg.qualityBalance = ParseDoubleToken(tQb);

				double C[kMaxBlendRefs][kMaxBlendRefs] = {};
				std::string tok;
				for (int i = 0; i < 3; ++i)
				{
					for (int j = 0; j < 3; ++j)
					{
						if (!(ss >> tok))
						{
							std::fprintf(stderr, "td_engine_bridge: truncated %s C[%d][%d]\n", cmd.c_str(), i, j);
							return 2;
						}
						C[i][j] = ParseDoubleToken(tok);
					}
				}
				std::array<DonorEvidence, kUnifiedMaxDonors> ev{};
				for (int k = 0; k < 3; ++k)
				{
					int vetoInt = 0;
					std::string uS, fbS, grS, capS, tiS, ceS, deS, cdS;
					if (!(ss >> uS >> fbS >> vetoInt >> grS >> capS >> tiS >> ceS >> deS >> cdS))
					{
						std::fprintf(stderr, "td_engine_bridge: truncated %s donor evidence[%d]\n", cmd.c_str(), k);
						return 2;
					}
					ev[static_cast<size_t>(k)].uncertaintyPx = ParseDoubleToken(uS);
					ev[static_cast<size_t>(k)].fbErrorPx = ParseDoubleToken(fbS);
					ev[static_cast<size_t>(k)].veto = vetoInt != 0;
					ev[static_cast<size_t>(k)].knownGrainVar = ParseDoubleToken(grS);
					ev[static_cast<size_t>(k)].amountCap = ParseDoubleToken(capS);
					ev[static_cast<size_t>(k)].matchTighten = ParseDoubleToken(tiS);
					ev[static_cast<size_t>(k)].curError = ParseDoubleToken(ceS);
					ev[static_cast<size_t>(k)].donorError = ParseDoubleToken(deS);
					ev[static_cast<size_t>(k)].consistencyD = ParseDoubleToken(cdS);
				}

				UnifiedDecisionResult r;
				if (cmd == "DECIDE")
				{
					r = DecideCellBand(C, ev, n, band, cfg, nullptr);
					std::printf("%s %d %.17g %.17g %.17g %.17g %.17g %.17g %.17g %.17g %.17g %.17g %.17g %.17g %.17g %u %u %u\n",
						ReasonName(r.reason), r.closed ? 1 : 0, r.weightSum,
						r.weights[0], r.weights[1], r.weights[2],
						r.t[0], r.t[1], r.t[2],
						r.a[0], r.a[1], r.a[2],
						r.g[0], r.g[1], r.g[2],
						r.donorFlags[0], r.donorFlags[1], r.donorFlags[2]);
				}
				else
				{
					std::string s0, s1, s2, bS;
					if (!(ss >> s0 >> s1 >> s2 >> bS))
					{
						std::fprintf(stderr, "td_engine_bridge: truncated %s single/blend tokens\n", cmd.c_str());
						return 2;
					}
					const std::array<double, kUnifiedMaxDonors> single = { {
						ParseDoubleToken(s0), ParseDoubleToken(s1), ParseDoubleToken(s2)
					} };
					const double blend = ParseDoubleToken(bS);
					r = DecideHBand(C, ev, n, single, blend, cfg, nullptr);
					std::printf("%s %d %.17g %.17g %.17g %.17g %u %u %u %d %d\n",
						ReasonName(r.reason), r.closed ? 1 : 0, r.weightSum,
						r.weights[0], r.weights[1], r.weights[2],
						r.donorFlags[0], r.donorFlags[1], r.donorFlags[2],
						r.badShare ? 1 : 0, r.shareScaled ? 1 : 0);
				}
				std::fflush(stdout);
				continue;
			}
			std::fprintf(stderr, "td_engine_bridge: unknown command '%s'\n", cmd.c_str());
			return 2;
		}
		return 0;
	}

	class MapPathProvider final : public IPathProvider
	{
	public:
		std::map<uint64_t, DonorPaths> byDonor;

		bool PathsTo(uint64_t /*curSeq*/, uint64_t donorSeq, DonorPaths& out) override
		{
			const auto it = byDonor.find(donorSeq);
			if (it == byDonor.end())
				return false;
			out = it->second;
			return true;
		}
	};

	DonorPlan PlanFromIndex(int idx)
	{
		switch (idx)
		{
		case 0: return DonorPlan::NeighboursOnly;
		case 1: return DonorPlan::BestOnly;
		case 2: return DonorPlan::BestThenNeighbours;
		case 3: return DonorPlan::CarriedOnly;
		case 4: return DonorPlan::BestCarriedNeighbours;
		default: return DonorPlan::BestCarriedNeighbours;
		}
	}

	template <class T>
	bool ReadPod(std::FILE* f, T& v)
	{
		return std::fread(&v, sizeof(T), 1, f) == 1;
	}

	struct QualityWire
	{
		uint8_t mode = 0; // 0 = Unknown, 1 = explicit FrameQualityView, 2 = FrameRoleDetector Record
		FrameQualityView view{};
	};

	struct WarmupFrame
	{
		uint64_t seq = 0;
		bool isCut = false;
		QualityWire quality;
	};

	bool ReadQualityBlock(std::FILE* f, uint64_t expectedSeq, QualityWire& out)
	{
		out = QualityWire{};
		out.view.seq = expectedSeq;
		out.view.state = BestFrameState::Unknown;
		if (!ReadPod(f, out.mode))
			return false;
		if (out.mode == 0u || out.mode == 2u)
			return true;
		if (out.mode != 1u)
			return false;
		uint8_t stateRaw = 0;
		double score = 0.0;
		uint8_t scoreValid = 0, provisional = 0, exactCopy = 0, copyKnown = 0;
		uint64_t copyOfSeq = 0;
		if (!ReadPod(f, stateRaw) || !ReadPod(f, score) || !ReadPod(f, scoreValid) ||
			!ReadPod(f, provisional) || !ReadPod(f, exactCopy) || !ReadPod(f, copyKnown) ||
			scoreValid > 1u || provisional > 1u || exactCopy > 1u || copyKnown > 1u ||
			!ReadPod(f, copyOfSeq))
		{
			return false;
		}
		if (stateRaw > 3u)
			return false;
		out.view.seq = expectedSeq;
		out.view.state = static_cast<BestFrameState>(stateRaw);
		out.view.score = score;
		out.view.scoreValid = scoreValid != 0u;
		out.view.provisional = provisional != 0u;
		out.view.exactCopy = exactCopy != 0u;
		out.view.copyKnown = copyKnown != 0u;
		out.view.copyOfSeq = copyOfSeq;
		return true;
	}

	void ApplyQuality(
		EnginePicture& pic,
		const QualityWire& qw,
		uint64_t seq,
		const std::map<uint64_t, QualityPattern::Record>& recordMap)
	{
		pic.quality = FrameQualityView{};
		pic.quality.seq = seq;
		pic.quality.state = BestFrameState::Unknown;
		pic.record = nullptr;
		if (qw.mode == 2u)
		{
			const auto it = recordMap.find(seq);
			if (it != recordMap.end())
				pic.record = &it->second;
		}
		else if (qw.mode == 1u)
		{
			pic.quality = qw.view;
			pic.quality.seq = seq;
		}
	}

	int RunUnified(const std::string& dir)
	{
		const std::string reqPath = dir + "/engine_req.bin";
		std::FILE* f = std::fopen(reqPath.c_str(), "rb");
		if (!f)
		{
			std::fprintf(stderr, "td_engine_bridge: cannot open %s\n", reqPath.c_str());
			return 2;
		}
		char magic[4] = {};
		if (std::fread(magic, 1, 4, f) != 4 || std::memcmp(magic, "TDU4", 4) != 0)
		{
			std::fclose(f);
			std::fprintf(stderr, "td_engine_bridge: bad magic (expected TDU4)\n");
			return 2;
		}
		int32_t w = 0, h = 0, sourceBits = 10, numDonors = 0, formInt = 1, ruleIdx = 3, fp32Solver = 1, hModeInt = 1;
		int32_t hasCurGrainVar = 0, hasCurGrainBand = 0;
		int32_t maxBack = 8, maxAhead = 6, planInt = 4;
		uint8_t enableRamps = 0, isCutAtCur = 0, hasNextCut = 0;
		uint64_t curSeq = 0, nextCutSeq = 0;
		int32_t numEvidenceFrames = 0, numWarmupFrames = 0;
		double strength = 0.6;
		static constexpr int32_t kMaxDim = 16384;
		static constexpr uint64_t kMaxPixels = 67108864ULL;
		static constexpr int32_t kMaxFrames = 4096;
		const bool ok = ReadPod(f, w) && ReadPod(f, h) && ReadPod(f, sourceBits) && ReadPod(f, curSeq) &&
			ReadPod(f, numDonors) && ReadPod(f, formInt) && ReadPod(f, ruleIdx) && ReadPod(f, strength) &&
			ReadPod(f, fp32Solver) && ReadPod(f, hModeInt) && ReadPod(f, hasCurGrainVar) && ReadPod(f, hasCurGrainBand) &&
			ReadPod(f, maxBack) && ReadPod(f, maxAhead) && ReadPod(f, planInt) &&
			ReadPod(f, enableRamps) && ReadPod(f, isCutAtCur) && ReadPod(f, hasNextCut) && ReadPod(f, nextCutSeq) &&
			ReadPod(f, numEvidenceFrames) && ReadPod(f, numWarmupFrames);
		if (!ok || w <= 0 || h <= 0 || w > kMaxDim || h > kMaxDim ||
			static_cast<uint64_t>(w) * static_cast<uint64_t>(h) > kMaxPixels ||
			sourceBits < 8 || sourceBits > 16 || numDonors < 0 || numDonors > kMaxFrames ||
			formInt < 0 || formInt > 1 || ruleIdx < 0 || ruleIdx > 4 || hModeInt < 0 || hModeInt > 2 ||
			(fp32Solver != 0 && fp32Solver != 1) ||
			(hasCurGrainVar != 0 && hasCurGrainVar != 1) ||
			(hasCurGrainBand != 0 && hasCurGrainBand != 1) ||
			!std::isfinite(strength) ||
			maxBack < 0 || maxAhead < 0 || maxBack > kMaxFrames || maxAhead > kMaxFrames ||
			planInt < 0 || planInt > 4 ||
			enableRamps > 1u || isCutAtCur > 1u || hasNextCut > 1u ||
			numEvidenceFrames < 0 || numEvidenceFrames > kMaxFrames ||
			numWarmupFrames < 0 || numWarmupFrames > kMaxFrames)
		{
			std::fclose(f);
			std::fprintf(stderr, "td_engine_bridge: bad TDU4 header or enum out of range\n");
			return 2;
		}

		// Optional chronological FrameRoleEvidence sequence processed via QualityPattern::FrameRoleDetector(2).
		std::map<uint64_t, QualityPattern::Record> recordMap;
		if (numEvidenceFrames > 0)
		{
			QualityPattern::FrameRoleDetector detector(QualityPattern::FrameRoleDetector::kMaxLeadFrames);
			for (int e = 0; e < numEvidenceFrames; ++e)
			{
				uint64_t eSeq = 0;
				double qScore = 0.0, stepMean = 0.0, stepP90 = 0.0, stepMax = 0.0;
				double copyPrev1 = 0.0, copyPrev2 = 0.0;
				uint8_t eCut = 0, eFade = 0;
				if (!ReadPod(f, eSeq) || !ReadPod(f, qScore) || !ReadPod(f, stepMean) ||
					!ReadPod(f, stepP90) || !ReadPod(f, stepMax) || !ReadPod(f, copyPrev1) ||
					!ReadPod(f, copyPrev2) || !ReadPod(f, eCut) || !ReadPod(f, eFade) ||
					eCut > 1u || eFade > 1u)
				{
					std::fclose(f);
					std::fprintf(stderr, "td_engine_bridge: truncated evidence frame %d\n", e);
					return 2;
				}
				QualityPattern::FrameRoleEvidence ev{};
				ev.seq = eSeq;
				ev.qualityScore = qScore;
				ev.stepMean = stepMean;
				ev.stepP90 = stepP90;
				ev.stepMax = stepMax;
				ev.exactCopyFracPrev1 = copyPrev1;
				ev.exactCopyFracPrev2 = copyPrev2;
				ev.isCut = eCut != 0u;
				ev.isFade = eFade != 0u;
				ev.sourceBits = sourceBits;
				const QualityPattern::FrameRoleDecision dec = detector.PushAndClassify(ev);
				for (const auto& fd : dec.flushedBeforeCut)
				{
					if (fd.produced)
						recordMap[fd.record.seq] = fd.record;
				}
				if (dec.produced)
					recordMap[dec.record.seq] = dec.record;
			}
			const std::vector<QualityPattern::FrameRoleDecision> tail = detector.FlushEndOfStream();
			for (const auto& fd : tail)
			{
				if (fd.produced)
					recordMap[fd.record.seq] = fd.record;
			}
		}

		// Optional sequential warm-up frames (< curSeq) to drive CarriedFrameTracker inside UnifiedEngine::Process.
		std::vector<WarmupFrame> warmups;
		warmups.reserve(static_cast<size_t>(numWarmupFrames));
		for (int wi = 0; wi < numWarmupFrames; ++wi)
		{
			WarmupFrame wf;
			uint8_t wCut = 0;
			if (!ReadPod(f, wf.seq) || !ReadPod(f, wCut) || wCut > 1u || !ReadQualityBlock(f, wf.seq, wf.quality))
			{
				std::fclose(f);
				std::fprintf(stderr, "td_engine_bridge: truncated warmup frame %d\n", wi);
				return 2;
			}
			if (wf.seq >= curSeq || (wi > 0 && wf.seq <= warmups[static_cast<size_t>(wi - 1)].seq))
			{
				std::fclose(f);
				std::fprintf(stderr, "td_engine_bridge: warmup seq out of order\n");
				return 2;
			}
			wf.isCut = wCut != 0u;
			warmups.push_back(wf);
		}

		QualityWire curQualityWire;
		if (!ReadQualityBlock(f, curSeq, curQualityWire))
		{
			std::fclose(f);
			std::fprintf(stderr, "td_engine_bridge: truncated current quality block\n");
			return 2;
		}

		const size_t pixels = static_cast<size_t>(w) * static_cast<size_t>(h);
		const size_t cellsW = (static_cast<size_t>(w) + 15u) / 16u;
		const size_t cellsH = (static_cast<size_t>(h) + 15u) / 16u;
		const size_t totalCells = cellsW * cellsH;
		TdV2Plane curPlane(w, h, 0.0);
		if (std::fread(curPlane.v.data(), sizeof(double), pixels, f) != pixels)
		{
			std::fclose(f);
			std::fprintf(stderr, "td_engine_bridge: truncated current luma\n");
			return 2;
		}

		std::vector<double> curGrainVar;
		if (hasCurGrainVar != 0)
		{
			curGrainVar.resize(totalCells, 0.0);
			if (std::fread(curGrainVar.data(), sizeof(double), totalCells, f) != totalCells)
			{
				std::fclose(f);
				std::fprintf(stderr, "td_engine_bridge: truncated current grainVar\n");
				return 2;
			}
		}

		std::vector<std::array<double, kEngineBandCount>> curGrainBand;
		if (hasCurGrainBand != 0)
		{
			curGrainBand.resize(totalCells);
			std::vector<double> flat(totalCells * static_cast<size_t>(kEngineBandCount), 0.0);
			if (std::fread(flat.data(), sizeof(double), flat.size(), f) != flat.size())
			{
				std::fclose(f);
				std::fprintf(stderr, "td_engine_bridge: truncated current grainVarBand\n");
				return 2;
			}
			for (size_t c = 0; c < totalCells; ++c)
			{
				curGrainBand[c][0] = flat[c * 3 + 0];
				curGrainBand[c][1] = flat[c * 3 + 1];
				curGrainBand[c][2] = flat[c * 3 + 2];
			}
		}

		std::vector<TdV2Plane> donorPlanes(static_cast<size_t>(numDonors));
		std::vector<uint64_t> donorSeqs(static_cast<size_t>(numDonors), 0);
		std::vector<QualityWire> donorQualities(static_cast<size_t>(numDonors));
		std::vector<std::vector<double>> donorGrainVars(static_cast<size_t>(numDonors));
		std::vector<std::vector<std::array<double, kEngineBandCount>>> donorGrainBands(static_cast<size_t>(numDonors));
		MapPathProvider pathProvider;

		for (int d = 0; d < numDonors; ++d)
		{
			const size_t di = static_cast<size_t>(d);
			uint64_t dSeq = 0;
			int32_t cw = 0, ch = 0, hasDGvl = 0, hasDGvb = 0;
			if (!ReadPod(f, dSeq) || !ReadPod(f, cw) || !ReadPod(f, ch) || !ReadPod(f, hasDGvl) || !ReadPod(f, hasDGvb) ||
				(hasDGvl != 0 && hasDGvl != 1) || (hasDGvb != 0 && hasDGvb != 1))
			{
				std::fclose(f);
				std::fprintf(stderr, "td_engine_bridge: truncated donor header\n");
				return 2;
			}
			if (cw != static_cast<int32_t>(cellsW) || ch != static_cast<int32_t>(cellsH))
			{
				std::fclose(f);
				std::fprintf(stderr, "td_engine_bridge: donor cell grid mismatch (%dx%d != %zux%zu)\n",
					cw, ch, cellsW, cellsH);
				return 2;
			}
			if (!ReadQualityBlock(f, dSeq, donorQualities[di]))
			{
				std::fclose(f);
				std::fprintf(stderr, "td_engine_bridge: truncated donor quality block\n");
				return 2;
			}
			donorSeqs[di] = dSeq;
			donorPlanes[di] = TdV2Plane(w, h, 0.0);
			if (std::fread(donorPlanes[di].v.data(), sizeof(double), pixels, f) != pixels)
			{
				std::fclose(f);
				std::fprintf(stderr, "td_engine_bridge: truncated donor luma\n");
				return 2;
			}
			const size_t nCells = static_cast<size_t>(cw) * static_cast<size_t>(ch);
			if (hasDGvl != 0)
			{
				donorGrainVars[di].resize(nCells, 0.0);
				if (std::fread(donorGrainVars[di].data(), sizeof(double), nCells, f) != nCells)
				{
					std::fclose(f);
					std::fprintf(stderr, "td_engine_bridge: truncated donor grainVar\n");
					return 2;
				}
			}
			if (hasDGvb != 0)
			{
				donorGrainBands[di].resize(nCells);
				std::vector<double> dflat(nCells * static_cast<size_t>(kEngineBandCount), 0.0);
				if (std::fread(dflat.data(), sizeof(double), dflat.size(), f) != dflat.size())
				{
					std::fclose(f);
					std::fprintf(stderr, "td_engine_bridge: truncated donor grainVarBand\n");
					return 2;
				}
				for (size_t c = 0; c < nCells; ++c)
				{
					donorGrainBands[di][c][0] = dflat[c * 3 + 0];
					donorGrainBands[di][c][1] = dflat[c * 3 + 1];
					donorGrainBands[di][c][2] = dflat[c * 3 + 2];
				}
			}
			DonorPaths dp;
			dp.cellsW = cw;
			dp.cellsH = ch;
			dp.cells.resize(nCells);
			for (size_t c = 0; c < nCells; ++c)
			{
				double vx = 0.0, vy = 0.0, unc = -1.0, fb = -1.0;
				uint8_t cov = 0;
				if (!ReadPod(f, vx) || !ReadPod(f, vy) || !ReadPod(f, unc) || !ReadPod(f, fb) || !ReadPod(f, cov) || cov > 1u)
				{
					std::fclose(f);
					std::fprintf(stderr, "td_engine_bridge: truncated path cell\n");
					return 2;
				}
				dp.cells[c].vx = vx;
				dp.cells[c].vy = vy;
				dp.cells[c].uncertaintyPx = unc;
				dp.cells[c].fbErrorPx = fb;
				dp.cells[c].covered = cov != 0u;
				dp.cells[c].source = PathSource::Adjacent;
			}
			pathProvider.byDonor[dSeq] = std::move(dp);
		}
		std::fclose(f);

		EngineConfig cfg;
		cfg.strength = strength;
		cfg.rule = RuleFromIndex(ruleIdx);
		cfg.fp32Solver = fp32Solver != 0;
		cfg.hMode = (hModeInt == 0) ? HMode::None : ((hModeInt == 1) ? HMode::OneSource : HMode::Blended);
		cfg.donors.plan = PlanFromIndex(planInt);
		cfg.donors.maxDonors = kMaxDonors;
		cfg.donors.maxBack = maxBack;
		cfg.donors.maxAhead = maxAhead;
		cfg.enableDonorRamps = enableRamps != 0u;

		const PictureForm curForm = (formInt == 1) ? PictureForm::GrainSplit : PictureForm::Raw;
		UnifiedEngine engine(cfg);

		// Drive unmodified CarriedFrameTracker via chronological warm-up frames (< curSeq) using a neutral
		// mid-gray warmup plane (never leaking curPlane luma into past frames; preserves exact TDU4 wire layout).
		const double midGray = 0.5 * static_cast<double>((1 << sourceBits) - 1);
		TdV2Plane warmupPlane(w, h, midGray);
		for (const WarmupFrame& wf : warmups)
		{
			EngineInput inW;
			inW.sourceBits = sourceBits;
			inW.fullPictureWidth = w;
			inW.activeRect = ActiveRect::Full(w, h);
			inW.current.seq = wf.seq;
			inW.current.luma = &warmupPlane;
			inW.current.form = curForm;
			ApplyQuality(inW.current, wf.quality, wf.seq, recordMap);
			inW.events.cut = wf.isCut;
			FillReferenceProducts(inW);
			(void)engine.Process(inW);
		}

		EngineInput in;
		in.sourceBits = sourceBits;
		in.fullPictureWidth = w;
		in.activeRect = ActiveRect::Full(w, h);
		in.paths = &pathProvider;
		in.current.seq = curSeq;
		in.current.luma = &curPlane;
		in.current.form = curForm;
		ApplyQuality(in.current, curQualityWire, curSeq, recordMap);
		in.events.cut = isCutAtCur != 0u;
		in.events.hasNextCut = hasNextCut != 0u;
		in.events.nextCutSeq = nextCutSeq;
		if (!curGrainVar.empty())
			in.current.grainVar = &curGrainVar;
		if (!curGrainBand.empty())
			in.current.grainVarBand = &curGrainBand;
		in.pictures.resize(static_cast<size_t>(numDonors));
		for (int d = 0; d < numDonors; ++d)
		{
			const size_t di = static_cast<size_t>(d);
			in.pictures[di].seq = donorSeqs[di];
			in.pictures[di].luma = &donorPlanes[di];
			in.pictures[di].form = curForm;
			ApplyQuality(in.pictures[di], donorQualities[di], donorSeqs[di], recordMap);
			if (!donorGrainVars[di].empty())
				in.pictures[di].grainVar = &donorGrainVars[di];
			if (!donorGrainBands[di].empty())
				in.pictures[di].grainVarBand = &donorGrainBands[di];
		}
		FillReferenceProducts(in);

		const EngineOutput out = engine.Process(in);
		if (out.counters.nonFinitePixels > 0)
		{
			std::fprintf(stderr, "td_engine_bridge: nonFinitePixels=%llu in RunUnified output (fail-closed)\n",
				static_cast<unsigned long long>(out.counters.nonFinitePixels));
			return 2;
		}

		const std::string outPath = dir + "/engine_out.bin";
		std::FILE* of = std::fopen(outPath.c_str(), "wb");
		if (!of)
		{
			std::fprintf(stderr, "td_engine_bridge: cannot open %s\n", outPath.c_str());
			return 2;
		}
		if (out.y.v.size() != pixels)
		{
			std::fclose(of);
			std::fprintf(stderr, "td_engine_bridge: output size mismatch (%zu != %zu)\n", out.y.v.size(), pixels);
			return 2;
		}
		if (std::fwrite(out.y.v.data(), sizeof(double), pixels, of) != pixels)
		{
			std::fclose(of);
			std::fprintf(stderr, "td_engine_bridge: output write failed\n");
			return 2;
		}
		std::fclose(of);

		int hCellsWithSeq = 0;
		for (const EngineCellMap& cell : out.cells)
		{
			if (cell.active && cell.hasHSeq)
				++hCellsWithSeq;
		}

		std::ofstream st(dir + "/engine_status.txt");
		st << out.status << "\n";
		st << "processed=" << (out.processed ? 1 : 0)
		   << " donors=" << out.donorCount
		   << " clamped=" << out.counters.clampedPixels
		   << " nonfinite=" << out.counters.nonFinitePixels
		   << " plan=" << DonorPlanToken(cfg.donors.plan)
		   << " max_back=" << cfg.donors.maxBack
		   << " max_ahead=" << cfg.donors.maxAhead
		   << " warmup=" << numWarmupFrames
		   << " detector_records=" << recordMap.size()
		   << " h_cells_with_seq=" << hCellsWithSeq
		   << " effective_fade_frames=" << out.effectiveFadeFrames
		   << " enable_donor_ramps=" << (cfg.enableDonorRamps ? 1 : 0) << "\n";
		for (int k = 0; k < out.donorCount && k < kMaxDonors; ++k)
		{
			const EngineDonorInfo& d = out.donors[static_cast<size_t>(k)];
			char rampBuf[64];
			std::snprintf(rampBuf, sizeof(rampBuf), "%.6f", d.ramp);
			st << "donor " << k
			   << " seq=" << static_cast<unsigned long long>(d.seq)
			   << " kind=" << DonorKindToken(d.kind)
			   << " span=" << d.span
			   << " ramp=" << rampBuf
			   << " leaving=" << (d.leaving ? 1 : 0) << "\n";
		}
		return 0;
	}

	int RunUnifiedSeq(const std::string& dir)
	{
		const std::string reqPath = dir + "/engine_seq_req.bin";
		std::FILE* f = std::fopen(reqPath.c_str(), "rb");
		if (!f)
		{
			std::fprintf(stderr, "td_engine_bridge: cannot open %s\n", reqPath.c_str());
			return 2;
		}
		char magic[4] = {};
		if (std::fread(magic, 1, 4, f) != 4 || std::memcmp(magic, "TDS1", 4) != 0)
		{
			std::fclose(f);
			std::fprintf(stderr, "td_engine_bridge: bad magic (expected TDS1)\n");
			return 2;
		}

		int32_t w = 0, h = 0, sourceBits = 10, formInt = 1, ruleIdx = 3;
		double strength = 0.6;
		int32_t fp32Solver = 1, hModeInt = 1, maxBack = 8, maxAhead = 6, planInt = 4;
		uint8_t enableRamps = 1u;
		int32_t numEvidenceFrames = 0, numSeqFrames = 0;
		static constexpr int32_t kMaxDim = 16384;
		static constexpr uint64_t kMaxPixels = 67108864ULL;
		static constexpr int32_t kMaxFrames = 4096;
		const bool ok = ReadPod(f, w) && ReadPod(f, h) && ReadPod(f, sourceBits) &&
			ReadPod(f, formInt) && ReadPod(f, ruleIdx) && ReadPod(f, strength) &&
			ReadPod(f, fp32Solver) && ReadPod(f, hModeInt) && ReadPod(f, maxBack) &&
			ReadPod(f, maxAhead) && ReadPod(f, planInt) && ReadPod(f, enableRamps) &&
			ReadPod(f, numEvidenceFrames) && ReadPod(f, numSeqFrames);
		if (!ok || w <= 0 || h <= 0 || w > kMaxDim || h > kMaxDim ||
			static_cast<uint64_t>(w) * static_cast<uint64_t>(h) > kMaxPixels ||
			sourceBits < 8 || sourceBits > 16 ||
			formInt < 0 || formInt > 1 || ruleIdx < 0 || ruleIdx > 4 ||
			(fp32Solver != 0 && fp32Solver != 1) ||
			!std::isfinite(strength) ||
			hModeInt < 0 || hModeInt > 2 || maxBack < 0 || maxAhead < 0 ||
			maxBack > kMaxFrames || maxAhead > kMaxFrames ||
			planInt < 0 || planInt > 4 || enableRamps > 1u ||
			numEvidenceFrames < 0 || numEvidenceFrames > kMaxFrames ||
			numSeqFrames <= 0 || numSeqFrames > kMaxFrames)
		{
			std::fclose(f);
			std::fprintf(stderr, "td_engine_bridge: bad TDS1 header\n");
			return 2;
		}

		std::map<uint64_t, QualityPattern::Record> recordMap;
		if (numEvidenceFrames > 0)
		{
			QualityPattern::FrameRoleDetector detector(QualityPattern::FrameRoleDetector::kMaxLeadFrames);
			for (int e = 0; e < numEvidenceFrames; ++e)
			{
				uint64_t eSeq = 0;
				double qScore = 0.0, stepMean = 0.0, stepP90 = 0.0, stepMax = 0.0;
				double copyPrev1 = 0.0, copyPrev2 = 0.0;
				uint8_t eCut = 0, eFade = 0;
				if (!ReadPod(f, eSeq) || !ReadPod(f, qScore) || !ReadPod(f, stepMean) ||
					!ReadPod(f, stepP90) || !ReadPod(f, stepMax) || !ReadPod(f, copyPrev1) ||
					!ReadPod(f, copyPrev2) || !ReadPod(f, eCut) || !ReadPod(f, eFade) ||
					eCut > 1u || eFade > 1u)
				{
					std::fclose(f);
					std::fprintf(stderr, "td_engine_bridge: truncated TDS1 evidence frame %d\n", e);
					return 2;
				}
				QualityPattern::FrameRoleEvidence ev{};
				ev.seq = eSeq;
				ev.qualityScore = qScore;
				ev.stepMean = stepMean;
				ev.stepP90 = stepP90;
				ev.stepMax = stepMax;
				ev.exactCopyFracPrev1 = copyPrev1;
				ev.exactCopyFracPrev2 = copyPrev2;
				ev.isCut = eCut != 0u;
				ev.isFade = eFade != 0u;
				ev.sourceBits = sourceBits;
				const QualityPattern::FrameRoleDecision dec = detector.PushAndClassify(ev);
				for (const auto& fd : dec.flushedBeforeCut)
				{
					if (fd.produced)
						recordMap[fd.record.seq] = fd.record;
				}
				if (dec.produced)
					recordMap[dec.record.seq] = dec.record;
			}
			const std::vector<QualityPattern::FrameRoleDecision> tail = detector.FlushEndOfStream();
			for (const auto& fd : tail)
			{
				if (fd.produced)
					recordMap[fd.record.seq] = fd.record;
			}
		}

		EngineConfig cfg;
		cfg.strength = strength;
		cfg.rule = RuleFromIndex(ruleIdx);
		cfg.fp32Solver = fp32Solver != 0;
		cfg.hMode = (hModeInt == 0) ? HMode::None : ((hModeInt == 1) ? HMode::OneSource : HMode::Blended);
		cfg.donors.plan = PlanFromIndex(planInt);
		cfg.donors.maxDonors = kMaxDonors;
		cfg.donors.maxBack = maxBack;
		cfg.donors.maxAhead = maxAhead;
		cfg.enableDonorRamps = enableRamps != 0u;

		const PictureForm curForm = (formInt == 1) ? PictureForm::GrainSplit : PictureForm::Raw;
		const size_t pixels = static_cast<size_t>(w) * static_cast<size_t>(h);
		const size_t cellsW = (static_cast<size_t>(w) + 15u) / 16u;
		const size_t cellsH = (static_cast<size_t>(h) + 15u) / 16u;
		const size_t totalCells = cellsW * cellsH;

		const std::string outPath = dir + "/engine_seq_out.bin";
		std::FILE* of = std::fopen(outPath.c_str(), "wb");
		if (!of)
		{
			std::fclose(f);
			std::fprintf(stderr, "td_engine_bridge: cannot open %s\n", outPath.c_str());
			return 2;
		}
		std::ofstream st(dir + "/engine_seq_status.txt");
		if (!st)
		{
			std::fclose(of);
			std::fclose(f);
			std::fprintf(stderr, "td_engine_bridge: cannot open engine_seq_status.txt\n");
			return 2;
		}

		// ONE persistent UnifiedEngine across all sequential frames so Memory::ramps,
		// Memory::hcells, and CarriedFrameTracker stay genuinely warm.
		UnifiedEngine engine(cfg);

		for (int s = 0; s < numSeqFrames; ++s)
		{
			uint64_t curSeq = 0, nextCutSeq = 0;
			uint8_t isCutAtCur = 0u, hasNextCut = 0u;
			int32_t hasCurGrainVar = 0, hasCurGrainBand = 0, numDonors = 0;
			if (!ReadPod(f, curSeq) || !ReadPod(f, isCutAtCur) || !ReadPod(f, hasNextCut) ||
				!ReadPod(f, nextCutSeq) || !ReadPod(f, hasCurGrainVar) || !ReadPod(f, hasCurGrainBand) ||
				!ReadPod(f, numDonors) || numDonors < 0 || numDonors > kMaxFrames ||
				(hasCurGrainVar != 0 && hasCurGrainVar != 1) ||
				(hasCurGrainBand != 0 && hasCurGrainBand != 1) ||
				isCutAtCur > 1u || hasNextCut > 1u)
			{
				std::fclose(of);
				std::fclose(f);
				std::fprintf(stderr, "td_engine_bridge: truncated TDS1 frame header %d\n", s);
				return 2;
			}

			QualityWire curQualityWire;
			if (!ReadQualityBlock(f, curSeq, curQualityWire))
			{
				std::fclose(of);
				std::fclose(f);
				std::fprintf(stderr, "td_engine_bridge: truncated TDS1 current quality block %d\n", s);
				return 2;
			}

			TdV2Plane curPlane(w, h, 0.0);
			if (std::fread(curPlane.v.data(), sizeof(double), pixels, f) != pixels)
			{
				std::fclose(of);
				std::fclose(f);
				std::fprintf(stderr, "td_engine_bridge: truncated TDS1 current luma %d\n", s);
				return 2;
			}

			std::vector<double> curGrainVar;
			if (hasCurGrainVar != 0)
			{
				curGrainVar.resize(totalCells, 0.0);
				if (std::fread(curGrainVar.data(), sizeof(double), totalCells, f) != totalCells)
				{
					std::fclose(of);
					std::fclose(f);
					std::fprintf(stderr, "td_engine_bridge: truncated TDS1 current grainVar %d\n", s);
					return 2;
				}
			}

			std::vector<std::array<double, kEngineBandCount>> curGrainBand;
			if (hasCurGrainBand != 0)
			{
				curGrainBand.resize(totalCells);
				std::vector<double> flat(totalCells * static_cast<size_t>(kEngineBandCount), 0.0);
				if (std::fread(flat.data(), sizeof(double), flat.size(), f) != flat.size())
				{
					std::fclose(of);
					std::fclose(f);
					std::fprintf(stderr, "td_engine_bridge: truncated TDS1 current grainVarBand %d\n", s);
					return 2;
				}
				for (size_t c = 0; c < totalCells; ++c)
				{
					curGrainBand[c][0] = flat[c * 3 + 0];
					curGrainBand[c][1] = flat[c * 3 + 1];
					curGrainBand[c][2] = flat[c * 3 + 2];
				}
			}

			std::vector<TdV2Plane> donorPlanes(static_cast<size_t>(numDonors));
			std::vector<uint64_t> donorSeqs(static_cast<size_t>(numDonors), 0);
			std::vector<QualityWire> donorQualities(static_cast<size_t>(numDonors));
			std::vector<std::vector<double>> donorGrainVars(static_cast<size_t>(numDonors));
			std::vector<std::vector<std::array<double, kEngineBandCount>>> donorGrainBands(static_cast<size_t>(numDonors));
			MapPathProvider pathProvider;

			for (int d = 0; d < numDonors; ++d)
			{
				const size_t di = static_cast<size_t>(d);
				uint64_t dSeq = 0;
				int32_t cw = 0, ch = 0, hasDGvl = 0, hasDGvb = 0;
				if (!ReadPod(f, dSeq) || !ReadPod(f, cw) || !ReadPod(f, ch) || !ReadPod(f, hasDGvl) || !ReadPod(f, hasDGvb) ||
					(hasDGvl != 0 && hasDGvl != 1) || (hasDGvb != 0 && hasDGvb != 1))
				{
					std::fclose(of);
					std::fclose(f);
					std::fprintf(stderr, "td_engine_bridge: truncated TDS1 donor header (frame %d, donor %d)\n", s, d);
					return 2;
				}
				if (cw != static_cast<int32_t>(cellsW) || ch != static_cast<int32_t>(cellsH))
				{
					std::fclose(of);
					std::fclose(f);
					std::fprintf(stderr, "td_engine_bridge: TDS1 donor cell grid mismatch (frame %d, donor %d: %dx%d != %zux%zu)\n",
						s, d, cw, ch, cellsW, cellsH);
					return 2;
				}
				if (!ReadQualityBlock(f, dSeq, donorQualities[di]))
				{
					std::fclose(of);
					std::fclose(f);
					std::fprintf(stderr, "td_engine_bridge: truncated TDS1 donor quality (frame %d, donor %d)\n", s, d);
					return 2;
				}
				donorSeqs[di] = dSeq;
				donorPlanes[di] = TdV2Plane(w, h, 0.0);
				if (std::fread(donorPlanes[di].v.data(), sizeof(double), pixels, f) != pixels)
				{
					std::fclose(of);
					std::fclose(f);
					std::fprintf(stderr, "td_engine_bridge: truncated TDS1 donor luma (frame %d, donor %d)\n", s, d);
					return 2;
				}
				const size_t nCells = static_cast<size_t>(cw) * static_cast<size_t>(ch);
				if (hasDGvl != 0)
				{
					donorGrainVars[di].resize(nCells, 0.0);
					if (std::fread(donorGrainVars[di].data(), sizeof(double), nCells, f) != nCells)
					{
						std::fclose(of);
						std::fclose(f);
						std::fprintf(stderr, "td_engine_bridge: truncated TDS1 donor grainVar (frame %d, donor %d)\n", s, d);
						return 2;
					}
				}
				if (hasDGvb != 0)
				{
					donorGrainBands[di].resize(nCells);
					std::vector<double> dflat(nCells * static_cast<size_t>(kEngineBandCount), 0.0);
					if (std::fread(dflat.data(), sizeof(double), dflat.size(), f) != dflat.size())
					{
						std::fclose(of);
						std::fclose(f);
						std::fprintf(stderr, "td_engine_bridge: truncated TDS1 donor grainVarBand (frame %d, donor %d)\n", s, d);
						return 2;
					}
					for (size_t c = 0; c < nCells; ++c)
					{
						donorGrainBands[di][c][0] = dflat[c * 3 + 0];
						donorGrainBands[di][c][1] = dflat[c * 3 + 1];
						donorGrainBands[di][c][2] = dflat[c * 3 + 2];
					}
				}
				DonorPaths dp;
				dp.cellsW = cw;
				dp.cellsH = ch;
				dp.cells.resize(nCells);
				for (size_t c = 0; c < nCells; ++c)
				{
					double vx = 0.0, vy = 0.0, unc = -1.0, fb = -1.0;
					uint8_t cov = 0u;
					if (!ReadPod(f, vx) || !ReadPod(f, vy) || !ReadPod(f, unc) || !ReadPod(f, fb) || !ReadPod(f, cov) || cov > 1u)
					{
						std::fclose(of);
						std::fclose(f);
						std::fprintf(stderr, "td_engine_bridge: truncated TDS1 path cell (frame %d, donor %d)\n", s, d);
						return 2;
					}
					dp.cells[c].vx = vx;
					dp.cells[c].vy = vy;
					dp.cells[c].uncertaintyPx = unc;
					dp.cells[c].fbErrorPx = fb;
					dp.cells[c].covered = cov != 0u;
					dp.cells[c].source = PathSource::Adjacent;
				}
				pathProvider.byDonor[dSeq] = std::move(dp);
			}

			EngineInput in;
			in.sourceBits = sourceBits;
			in.fullPictureWidth = w;
			in.activeRect = ActiveRect::Full(w, h);
			in.paths = &pathProvider;
			in.current.seq = curSeq;
			in.current.luma = &curPlane;
			in.current.form = curForm;
			ApplyQuality(in.current, curQualityWire, curSeq, recordMap);
			in.events.cut = isCutAtCur != 0u;
			in.events.hasNextCut = hasNextCut != 0u;
			in.events.nextCutSeq = nextCutSeq;
			if (!curGrainVar.empty())
				in.current.grainVar = &curGrainVar;
			if (!curGrainBand.empty())
				in.current.grainVarBand = &curGrainBand;
			in.pictures.resize(static_cast<size_t>(numDonors));
			for (int d = 0; d < numDonors; ++d)
			{
				const size_t di = static_cast<size_t>(d);
				in.pictures[di].seq = donorSeqs[di];
				in.pictures[di].luma = &donorPlanes[di];
				in.pictures[di].form = curForm;
				ApplyQuality(in.pictures[di], donorQualities[di], donorSeqs[di], recordMap);
				if (!donorGrainVars[di].empty())
					in.pictures[di].grainVar = &donorGrainVars[di];
				if (!donorGrainBands[di].empty())
					in.pictures[di].grainVarBand = &donorGrainBands[di];
			}
			FillReferenceProducts(in);

			const EngineOutput out = engine.Process(in);
			if (out.counters.nonFinitePixels > 0)
			{
				std::fclose(of);
				std::fclose(f);
				std::fprintf(stderr, "td_engine_bridge: nonFinitePixels=%llu at TDS1 frame %d (fail-closed)\n",
					static_cast<unsigned long long>(out.counters.nonFinitePixels), s);
				return 2;
			}

			if (out.y.v.size() != pixels)
			{
				std::fclose(of);
				std::fclose(f);
				std::fprintf(stderr, "td_engine_bridge: TDS1 output size mismatch at frame %d (%zu != %zu)\n",
					s, out.y.v.size(), pixels);
				return 2;
			}
			if (std::fwrite(out.y.v.data(), sizeof(double), pixels, of) != pixels)
			{
				std::fclose(of);
				std::fclose(f);
				std::fprintf(stderr, "td_engine_bridge: write failed at TDS1 frame %d\n", s);
				return 2;
			}

			int hCellsWithSeq = 0;
			for (const EngineCellMap& cell : out.cells)
			{
				if (cell.active && cell.hasHSeq)
					++hCellsWithSeq;
			}

			st << "FRAME " << s
			   << " seq=" << static_cast<unsigned long long>(curSeq)
			   << " processed=" << (out.processed ? 1 : 0)
			   << " donors=" << out.donorCount
			   << " clamped=" << out.counters.clampedPixels
			   << " nonfinite=" << out.counters.nonFinitePixels
			   << " h_cells_with_seq=" << hCellsWithSeq
			   << " effective_fade_frames=" << out.effectiveFadeFrames
			   << " enable_donor_ramps=" << (cfg.enableDonorRamps ? 1 : 0)
			   << " plan=" << DonorPlanToken(cfg.donors.plan)
			   << " max_back=" << cfg.donors.maxBack
			   << " max_ahead=" << cfg.donors.maxAhead
			   << " detector_records=" << recordMap.size() << "\n";
			st << "status " << out.status << "\n";
			for (int k = 0; k < out.donorCount && k < kMaxDonors; ++k)
			{
				const EngineDonorInfo& d = out.donors[static_cast<size_t>(k)];
				char rampBuf[64];
				std::snprintf(rampBuf, sizeof(rampBuf), "%.6f", d.ramp);
				st << "donor " << k
				   << " seq=" << static_cast<unsigned long long>(d.seq)
				   << " kind=" << DonorKindToken(d.kind)
				   << " span=" << d.span
				   << " ramp=" << rampBuf
				   << " leaving=" << (d.leaving ? 1 : 0) << "\n";
			}
		}

		std::fclose(of);
		std::fclose(f);
		return 0;
	}
}

int main(int argc, char** argv)
{
	if (argc >= 2 && std::strcmp(argv[1], "--solve-batch") == 0)
		return RunSolveBatch();
	if (argc >= 3 && std::strcmp(argv[1], "--run-unified") == 0)
		return RunUnified(argv[2]);
	if (argc >= 3 && std::strcmp(argv[1], "--run-unified-seq") == 0)
		return RunUnifiedSeq(argv[2]);
	std::fprintf(stderr, "usage: td_engine_bridge --solve-batch | --run-unified <dir> | --run-unified-seq <dir>\n");
	return 2;
}
