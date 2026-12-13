// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// LineSnapshot (SID-C2b): a compact copy of exactly the lines the chain estimator reads from one plane, and nothing else.
//
// The SourceFrameTap sink copies the LineSampler lines into a snapshot (2 bytes per sample, about 0.4 MB at 3840x2160
// for 32 rows + 32 columns; Q6 fixed-point on the 10-bit analysis axis when fracBits == kSnapshotFracBits, or legacy
// integer 10-bit codes when fracBits == 0) and releases the plane; the estimator's worker converts it to the units' `LineSet`
// (doubles on the 10-bit axis) and runs on that. The live path and a replay of a dumped snapshot are the same code on the same
// integers, so a dumped ring reproduces the live record bytes exactly (doc 78 section 9b: "the chain estimator is a pure
// function of its sampled lines"). `scalerRect` of the units' LineSet is the active rectangle (the bars were not part of the
// scaled raster).
//
// Header-only, standard library only, C++14, no clock.
#include "LineSampler.h"

#include <VP-V/core/RobustStats.h>
#include <VP-V/modules/input/source_analysis/identity/shared/BitDepthForensics.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <vector>

namespace SourceIdentity
{
	namespace Chain
	{
		// EvalFlags: what the call site knew about the evaluated frame (consumed events, doc 78 section 5 contract).
		constexpr uint32_t kEvCut = 1u << 0;
		constexpr uint32_t kEvBlank = 1u << 1;
		constexpr uint32_t kEvFade = 1u << 2;
		constexpr uint32_t kEvDiscontinuity = 1u << 3;
		constexpr uint32_t kEvAreaChanged = 1u << 4;
		constexpr uint32_t kEvClearWindow = 1u << 5;   // a ClearWindow event was consumed: the evidence window was cleared before this evaluation
		constexpr uint32_t kEvMenuHold = 1u << 6;      // SID r2 R7 (safety rules on): a menu / overlay episode began; the upscaled latch is not carried into it
		constexpr uint32_t kEvAbrStep = 1u << 7;       // SID r2 R5 (safety rules on, switch): an ABR rendition step event

		// Slice 21 L4: Q6 fixed-point fraction bits on the 10-bit analysis axis (16-bit uint16_t storage minus 10-bit axis = 6,
		// matching AnalysisAxis10.h::kAxisFractionBits; 1 LSB = 1/64 of a 10-bit code). Fits 8-bit (code8 << 8 <= 65280),
		// 10-bit (code10 << 6 <= 65472), and 12-bit DV (code12 << 4 <= 65520) losslessly in uint16_t.
		constexpr uint8_t kSnapshotFracBits = 6u;

		struct LineSnapshot
		{
			uint64_t seq = 0;
			int64_t timeUs = 0;               // source time (the frame clock's domain)
			uint64_t streamKey = 0;           // the Indicator's FULL / era key
			uint32_t flags = 0;               // kEv* consumed with this evaluation
			int32_t cuts = 0;                 // cuts consumed with this evaluation (each is a shot; kEvCut set means >= 1)
			int64_t eventTimeUs = -1;         // source time of the newest consumed cut / blank / fade (-1: unknown)
			int32_t rasterW = 0;              // delivered frame size (SID r2 L3: the geometry set derives its ratios from it); 0 = unknown,
			int32_t rasterH = 0;              // the estimator then uses the active extent (SubmitLines callers that do not set it)
			LineRect active;                  // the active rectangle of the frame
			LineRect inner;                   // active shrunk by the sampler margin (the lines' extent)
			int rowCount = 0;
			int colCount = 0;
			uint8_t fracBits = 0;             // fractional bits of rows/cols on the 10-bit axis (0 = legacy integer 10-bit, kSnapshotFracBits = Q6)
			std::vector<int32_t> rowY;        // frame y of every row line
			std::vector<int32_t> colX;        // frame x of every column line
			std::vector<uint16_t> rows;       // rowCount x inner.w, 10-bit codes << fracBits
			std::vector<uint16_t> cols;       // colCount x inner.h, 10-bit codes << fracBits

			size_t Bytes() const
			{
				return sizeof(LineSnapshot) + rowY.size() * sizeof(int32_t) + colX.size() * sizeof(int32_t) +
					rows.size() * sizeof(uint16_t) + cols.size() * sizeof(uint16_t);
			}
		};

		// Copies the lines of `plan` out of a plane (samples of `Pix`, row stride in samples). `scale` converts a sample to
		// snapshot units (10-bit codes << fracBits; e.g. scale = 1, fracBits = 0 for legacy 10-bit, or scale = 2^msbShift,
		// fracBits = kSnapshotFracBits for Q6). False when the plan is invalid or the plane is null.
		template <class Pix>
		inline bool CaptureLines(const LinePlan& plan, const Pix* plane, std::ptrdiff_t stride, double scale, LineSnapshot& out,
			uint8_t fracBits = 0)
		{
			if (!plan.valid || plane == nullptr || plan.inner.w < 1 || plan.inner.h < 1)
				return false;
			auto code = [scale](Pix v) -> uint16_t {
				const double c = std::floor(static_cast<double>(v) * scale + 0.5);
				return static_cast<uint16_t>(c < 0.0 ? 0.0 : (c > 65535.0 ? 65535.0 : c));
			};
			out.active = plan.active;
			out.inner = plan.inner;
			out.rowCount = plan.rowCount;
			out.colCount = plan.colCount;
			out.fracBits = fracBits;
			out.rowY.assign(plan.rowY, plan.rowY + plan.rowCount);
			out.colX.assign(plan.colX, plan.colX + plan.colCount);
			out.rows.assign(static_cast<size_t>(plan.rowCount) * static_cast<size_t>(plan.inner.w), 0);
			out.cols.assign(static_cast<size_t>(plan.colCount) * static_cast<size_t>(plan.inner.h), 0);
			for (int j = 0; j < plan.rowCount; ++j)
			{
				const Pix* src = plane + static_cast<std::ptrdiff_t>(plan.rowY[j]) * stride + plan.inner.x;
				uint16_t* dst = &out.rows[static_cast<size_t>(j) * static_cast<size_t>(plan.inner.w)];
				for (int i = 0; i < plan.inner.w; ++i)
					dst[i] = code(src[i]);
			}
			for (int j = 0; j < plan.colCount; ++j)
			{
				const Pix* src = plane + static_cast<std::ptrdiff_t>(plan.inner.y) * stride + plan.colX[j];
				uint16_t* dst = &out.cols[static_cast<size_t>(j) * static_cast<size_t>(plan.inner.h)];
				for (int i = 0; i < plan.inner.h; ++i)
					dst[i] = code(src[static_cast<std::ptrdiff_t>(i) * stride]);
			}
			return true;
		}

		// The units' LineSet of one axis of a snapshot (the same geometry LineSampler::Fill gives with the active rectangle as the
		// scaler rectangle), converted to doubles on the 10-bit axis. False when the axis has no lines.
		inline bool ToLineSet(const LineSnapshot& s, int axis, LineSet& out)
		{
			const double invScale = s.fracBits > 0 ? std::ldexp(1.0, -static_cast<int>(s.fracBits)) : 1.0;
			if (axis == 0)
			{
				if (s.rowCount <= 0 || s.inner.w < 1 || s.rows.size() != static_cast<size_t>(s.rowCount) * static_cast<size_t>(s.inner.w))
					return false;
				out.axis = 0;
				out.axisLen = s.active.w;
				out.origin = s.inner.x - s.active.x;
				out.Resize(s.rowCount, s.inner.w);
				for (size_t i = 0; i < s.rows.size(); ++i)
					out.data[i] = static_cast<double>(s.rows[i]) * invScale;
				for (int j = 0; j < s.rowCount; ++j)
					out.cross[static_cast<size_t>(j)] = s.rowY[static_cast<size_t>(j)] - s.active.y;
				return true;
			}
			if (s.colCount <= 0 || s.inner.h < 1 || s.cols.size() != static_cast<size_t>(s.colCount) * static_cast<size_t>(s.inner.h))
				return false;
			out.axis = 1;
			out.axisLen = s.active.h;
			out.origin = s.inner.y - s.active.y;
			out.Resize(s.colCount, s.inner.h);
			for (size_t i = 0; i < s.cols.size(); ++i)
				out.data[i] = static_cast<double>(s.cols[i]) * invScale;
			for (int j = 0; j < s.colCount; ++j)
				out.cross[static_cast<size_t>(j)] = s.colX[static_cast<size_t>(j)] - s.active.x;
			return true;
		}

		// The output quantisation step of the delivered picture in 10-bit codes, from its own samples: 4 when every sampled code is
		// a multiple of 4 on the 10-bit axis (an 8-bit picture carried in 10-bit or Q6 codes), else 1 (a 10-bit or deeper picture).
		// Looks at up to ~4096 samples.
		inline Forensics::CombBankResult EvaluateSnapshotComb(const LineSnapshot& s)
		{
			if (s.fracBits >= 2)
			{
				const int shift12 = static_cast<int>(s.fracBits) - 2;
				bool hasSub10BitFraction = false;
				for (uint16_t v : s.rows)
				{
					const uint32_t c12 = (shift12 > 0) ? ((static_cast<uint32_t>(v) + (1u << (shift12 - 1))) >> shift12) : v;
					if ((c12 & 3u) != 0u) { hasSub10BitFraction = true; break; }
				}
				if (!hasSub10BitFraction)
				{
					for (uint16_t v : s.cols)
					{
						const uint32_t c12 = (shift12 > 0) ? ((static_cast<uint32_t>(v) + (1u << (shift12 - 1))) >> shift12) : v;
						if ((c12 & 3u) != 0u) { hasSub10BitFraction = true; break; }
					}
				}
				if (hasSub10BitFraction)
				{
					uint32_t hist12[4096] = {};
					for (uint16_t v : s.rows) { const uint32_t c12 = (shift12 > 0) ? ((static_cast<uint32_t>(v) + (1u << (shift12 - 1))) >> shift12) : v; if (c12 < 4096u) ++hist12[c12]; }
					for (uint16_t v : s.cols) { const uint32_t c12 = (shift12 > 0) ? ((static_cast<uint32_t>(v) + (1u << (shift12 - 1))) >> shift12) : v; if (c12 < 4096u) ++hist12[c12]; }
					return Forensics::EvaluateCombBank(hist12, 4096, 4);
				}
				uint32_t hist10[1024] = {};
				const int shift10 = static_cast<int>(s.fracBits);
				for (uint16_t v : s.rows) { const uint32_t c10 = (static_cast<uint32_t>(v) + (1u << (shift10 - 1))) >> shift10; if (c10 < 1024u) ++hist10[c10]; }
				for (uint16_t v : s.cols) { const uint32_t c10 = (static_cast<uint32_t>(v) + (1u << (shift10 - 1))) >> shift10; if (c10 < 1024u) ++hist10[c10]; }
				return Forensics::EvaluateCombBank(hist10, 1024, 1);
			}
			uint32_t hist10[1024] = {};
			const int shift10 = static_cast<int>(s.fracBits);
			for (uint16_t v : s.rows) { const uint32_t c10 = (shift10 > 0) ? ((static_cast<uint32_t>(v) + (1u << (shift10 - 1))) >> shift10) : v; if (c10 < 1024u) ++hist10[c10]; }
			for (uint16_t v : s.cols) { const uint32_t c10 = (shift10 > 0) ? ((static_cast<uint32_t>(v) + (1u << (shift10 - 1))) >> shift10) : v; if (c10 < 1024u) ++hist10[c10]; }
			return Forensics::EvaluateCombBank(hist10, 1024, 1);
		}

		inline int DetectStepCodes(const LineSnapshot& s)
		{
			// On the 10-bit axis, multiples of 4 (= 2^2) stored with `fracBits` fractional bits are multiples of 2^(2 + fracBits),
			// i.e. the lowest (2 + fracBits) bits are zero: 0x03 for fracBits == 0 (legacy 10-bit), 0xFF for fracBits == 6 (Q6).
			const unsigned shift = 2u + static_cast<unsigned>(s.fracBits);
			const uint32_t mask = shift >= 16u ? 0xFFFFu : ((1u << shift) - 1u);
			auto allMultiple = [mask](const std::vector<uint16_t>& v) {
				const size_t stride = v.size() > 2048 ? v.size() / 2048 : 1;
				for (size_t i = 0; i < v.size(); i += stride)
					if ((static_cast<uint32_t>(v[i]) & mask) != 0u)
						return false;
				return true;
			};
			if (s.rows.empty() && s.cols.empty())
				return 1;
			return (allMultiple(s.rows) && allMultiple(s.cols)) ? 4 : 1;
		}

		// Detects an 8-bit quantization code ladder embedded in 10-bit code space [0..1023]
		// (e.g., 8-bit-in-10-bit HDMI-loop bit-replicated (c8 << 2) | (c8 >> 6) or matrix-scaled codes
		// where DetectStepCodes returns 1 because the lower 2 bits are non-zero, yet each 4-code 8-bit LSB
		// quartet concentrates on 1 dominant rung).
		// Rule 1 derivations (10-bit code space [0..1023] = 256 quartets of 2^(10 - 8) = 4 codes each):
		//   - kMinQuartetSamples = 8 (2 * 4 codes/quartet): at least 2 samples per 10-bit code slot so
		//     sampling sparsity cannot fake an empty code; under uniform 10-bit, E[occupied/4] = 1 - (3/4)^8 = 0.900.
		//   - kMinPopulatedQuartets = 16 (256 / 16): at least 1/16 of the 8-bit code range populated so
		//     constant or flat patches cannot trigger.
		//   - kMaxLadderOccupancy = 0.5 (2^(9 - 10) = 1/2 = sqrt(1/4 * 1)): bit-depth / geometric midpoint
		//     between 8-bit occupancy (1/4) and 10-bit occupancy (1).
		//   - kMinDominantRungShare = 0.75 (3/4): unweighted mean single-rung concentration across populated
		//     4-code quartets (matching meanOccupancy and preventing clamped black-bar skew on 9-bit streams);
		//     true 10-bit is ~0.25-0.35, 9-bit is ~0.50, and an 8-bit-in-10-bit bit-replicated/matrix-scaled
		//     ladder is ~0.95-1.00.
		inline bool DetectEightBitCodeLadder(const LineSnapshot& s)
		{
			if (s.rows.empty() && s.cols.empty())
				return false;

			const unsigned fracShift = static_cast<unsigned>(s.fracBits);
			uint32_t codeCounts[1024] = {};
			auto accumulate = [&codeCounts, fracShift](const std::vector<uint16_t>& v) {
				for (size_t i = 0; i < v.size(); ++i)
				{
					const uint16_t c = fracShift > 0u ? static_cast<uint16_t>(v[i] >> fracShift) : v[i];
					if (c < 1024u)
						++codeCounts[c];
				}
			};
			accumulate(s.rows);
			accumulate(s.cols);

			constexpr uint64_t kMinQuartetSamples = 8ull;
			constexpr int kMinPopulatedQuartets = 16;
			constexpr double kMaxLadderOccupancy = 0.5;
			constexpr double kMinDominantRungShare = 0.75;

			int populatedQuartets = 0;
			uint64_t occupiedSlots = 0;
			double dominantShareSum = 0.0;

			for (int q = 0; q < 256; ++q)
			{
				const uint32_t c0 = codeCounts[q * 4 + 0];
				const uint32_t c1 = codeCounts[q * 4 + 1];
				const uint32_t c2 = codeCounts[q * 4 + 2];
				const uint32_t c3 = codeCounts[q * 4 + 3];
				const uint64_t m = static_cast<uint64_t>(c0) + c1 + c2 + c3;
				if (m < kMinQuartetSamples)
					continue;

				++populatedQuartets;
				occupiedSlots += static_cast<uint64_t>(c0 > 0u) + static_cast<uint64_t>(c1 > 0u) +
					static_cast<uint64_t>(c2 > 0u) + static_cast<uint64_t>(c3 > 0u);
				uint32_t dom = c0;
				if (c1 > dom) dom = c1;
				if (c2 > dom) dom = c2;
				if (c3 > dom) dom = c3;
				dominantShareSum += static_cast<double>(dom) / static_cast<double>(m);
			}

			if (populatedQuartets < kMinPopulatedQuartets)
				return false;

			const double meanOccupancy = static_cast<double>(occupiedSlots) / (4.0 * static_cast<double>(populatedQuartets));
			const double dominantShare = dominantShareSum / static_cast<double>(populatedQuartets);
			return meanOccupancy <= kMaxLadderOccupancy && dominantShare >= kMinDominantRungShare;
		}

		// Minimum interior second-difference count for a stable MAD floor estimate: matches SamplerSettings::minRun (64),
		// where the asymptotic relative standard error of a Gaussian MAD (~1.167 / sqrt(N)) is ~15%.
		constexpr size_t kMinFloorDiffs = 64u;

		// Unit-agnostic measured floor in 10-bit axis code units from interior 1-D second differences (GEM-083, shadow):
		//   d2[i] = x[i - 1] - 2*x[i] + x[i + 1]   strictly within each row/col line (never across a line boundary).
		// For i.i.d. zero-mean perturbations of std dev sigma, Var(d2) = (1^2 + (-2)^2 + 1^2) * sigma^2 = 6 * sigma^2,
		// so sigma_hat = RobustStats::MadSigma(RobustStats::Mad(d2) * 2^(-fracBits)) / sqrt(6). Floored by the uniform quantisation
		// std dev stepCodes / sqrt(12). Returns quiet_NaN when fewer than kMinFloorDiffs (64) valid diffs exist.
		inline double MeasuredFloorCodes(const LineSnapshot& s, double stepCodes)
		{
			const bool rowsOk = s.rowCount > 0 && s.inner.w >= 3 &&
				s.rows.size() == static_cast<size_t>(s.rowCount) * static_cast<size_t>(s.inner.w);
			const bool colsOk = s.colCount > 0 && s.inner.h >= 3 &&
				s.cols.size() == static_cast<size_t>(s.colCount) * static_cast<size_t>(s.inner.h);
			const size_t nRowDiffs = rowsOk ? static_cast<size_t>(s.rowCount) * static_cast<size_t>(s.inner.w - 2) : 0u;
			const size_t nColDiffs = colsOk ? static_cast<size_t>(s.colCount) * static_cast<size_t>(s.inner.h - 2) : 0u;
			if (nRowDiffs + nColDiffs < kMinFloorDiffs)
				return std::numeric_limits<double>::quiet_NaN();
			std::vector<int32_t> diffs;
			diffs.reserve(nRowDiffs + nColDiffs);
			if (rowsOk)
			{
				const size_t w = static_cast<size_t>(s.inner.w);
				for (int j = 0; j < s.rowCount; ++j)
				{
					const uint16_t* row = &s.rows[static_cast<size_t>(j) * w];
					for (size_t i = 1; i + 1 < w; ++i)
						diffs.push_back(static_cast<int32_t>(row[i - 1]) - 2 * static_cast<int32_t>(row[i]) + static_cast<int32_t>(row[i + 1]));
				}
			}
			if (colsOk)
			{
				const size_t h = static_cast<size_t>(s.inner.h);
				for (int j = 0; j < s.colCount; ++j)
				{
					const uint16_t* col = &s.cols[static_cast<size_t>(j) * h];
					for (size_t i = 1; i + 1 < h; ++i)
						diffs.push_back(static_cast<int32_t>(col[i - 1]) - 2 * static_cast<int32_t>(col[i]) + static_cast<int32_t>(col[i + 1]));
				}
			}
			const double invScale = s.fracBits > 0 ? std::ldexp(1.0, -static_cast<int>(s.fracBits)) : 1.0;
			const double raw = RobustStats::MadSigma(RobustStats::Mad(diffs) * invScale) / std::sqrt(6.0);
			const double effStep = (std::isfinite(stepCodes) && stepCodes > 0.0) ? stepCodes : 1.0;
			const double qFloor = effStep / std::sqrt(12.0);
			return (std::max)(raw, qFloor);
		}

		// FNV-1a over the snapshot's content (tests; the dump's self-check).
		inline uint64_t SnapshotHash(const LineSnapshot& s)
		{
			uint64_t h = 1469598103934665603ull;
			auto mix = [&h](uint64_t v) {
				for (int i = 0; i < 8; ++i)
				{
					h ^= (v >> (8 * i)) & 0xFFu;
					h *= 1099511628211ull;
				}
			};
			mix(s.seq);
			mix(static_cast<uint64_t>(s.timeUs));
			mix(s.streamKey);
			mix(s.flags);
			mix(static_cast<uint64_t>(static_cast<int64_t>(s.cuts)));
			mix(static_cast<uint64_t>(s.eventTimeUs));
			mix(static_cast<uint64_t>(s.active.x)); mix(static_cast<uint64_t>(s.active.y));
			mix(static_cast<uint64_t>(s.active.w)); mix(static_cast<uint64_t>(s.active.h));
			mix(static_cast<uint64_t>(s.inner.x)); mix(static_cast<uint64_t>(s.inner.y));
			mix(static_cast<uint64_t>(s.inner.w)); mix(static_cast<uint64_t>(s.inner.h));
			mix(static_cast<uint64_t>(s.fracBits));
			for (int32_t v : s.rowY) mix(static_cast<uint64_t>(v));
			for (int32_t v : s.colX) mix(static_cast<uint64_t>(v));
			for (uint16_t v : s.rows) mix(v);
			for (uint16_t v : s.cols) mix(v);
			return h;
		}
	}
}
