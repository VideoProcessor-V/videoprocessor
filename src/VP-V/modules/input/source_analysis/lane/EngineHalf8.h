// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// 15b A6 (coreplan-C10-15b-PC-grain.md, lead18 2026-11-15): the P1 owner's ENGINE-CODES variant of the half luma - the 8-bit
// half view the optical-flow engine takes, in the producer's own codes. Moved UNCHANGED from MotionAheadProducer.cpp HalfLuma8
// (base ab32bc33b lines 22-178): the same decode per capture format, the same 2x2 box (VpUnit::HalfLuma U3, engine-view finish),
// the same row split. Bytes are identical to the old producer copy for every format (plan section d: A6 IDENTICAL).
//
// Why a variant and not P1 itself: for RGB structure luma ((R + 2G + B) / 4: R12B, R12L, r210, R10b, R10l, 8-bit BGRA / ARGB)
// and raw full-range 4:2:x words the producer's codes are not the shared decode's codes (VpFrameAnalysis.h
// P1EngineViewDiffersFromProducer, lead8/FIX-B4-RGB.md): the engine view of P1 would differ there, so the owner keeps these
// codes as its own variant (FIX-B4-RGB codes kept). For every other format the variant equals Engine8Half(P1).
//
// EngineHalf8Fill is the owner's fill of that variant as a VpSkeleton::IP1Source: the reader the producer holds when no
// skeleton P1 reader is wired (a standalone producer, a test), and the variant leg of P1EngineSource.h. It never reads a lane
// slot and keeps no state other than its counters (any thread; one object may serve several producer threads).
//
// Header-only, C++14.
#pragma once

#include <AnalysisLumaSource.h>
#include <VP-V/core/LaneInterfaces.h>
#include <VP-V/modules/input/source_analysis/lane/shared/HalfLuma.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <thread>
#include <vector>

namespace VpFrameAnalysis
{
	namespace EngineHalf8Detail
	{
		inline uint32_t BigEndian32(const uint8_t* p) { return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]); }
		inline uint32_t LittleEndian32(const uint8_t* p) { uint32_t v; std::memcpy(&v, p, 4); return v; }
		// Motion only needs the structure: luma as (R + 2G + B) / 4 in 10-bit codes.
		inline uint16_t LumaOf(unsigned r, unsigned g, unsigned b) { return static_cast<uint16_t>((r + 2 * g + b + 2) >> 2); }
	}

	// The half-size 8-bit luma of a frame ((w + 1) / 2 x (h + 1) / 2, 2 x 2 averaged; 10-bit codes / 4): P010 / P210 planes read
	// directly, the capture formats decoded per row, other formats through the source's sampler. False when the source is not valid.
	inline bool EngineHalf8(const AnalysisLumaSource& source, std::vector<uint8_t>& out, int& halfW, int& halfH)
	{
		using namespace EngineHalf8Detail;   // the moved helpers (BigEndian32, LittleEndian32, the structure-luma formula)
		if (!source.IsValid()) return false;
		const int w = source.width, h = source.height;
		halfW = (w + 1) / 2;
		halfH = (h + 1) / 2;
		out.resize(static_cast<size_t>(halfW) * halfH);
		// A row of 10-bit luma codes, decoded directly for the capture formats (P010 /
		// P210 planes, v210, UYVY / HDYC, R12B, R12L, r210 / R10b / R10l, 8-bit RGB);
		// the sampler only for anything else.
		const AnalysisLumaFormat format = source.format;
		const VideoFrameEncoding encoding = source.encoding;
		const bool planar16 = format == AnalysisLumaFormat::P010 || format == AnalysisLumaFormat::P210;
		const bool yuv422 = format == AnalysisLumaFormat::NativeYuv422;
		const bool rgb = format == AnalysisLumaFormat::NativeRgb;
		// WP-23: the frame's shared luma decode (Sample().luma) replaces this decode where the
		// codes are the same - native 4:2:2 at limited range, and the sampler's own formats
		// (packed / decoded DV, SDR tunnel). RGB keeps its (R + 2G + B) / 4 structure luma and
		// full-range 4:2:2 its raw codes (the shared plane holds mapped codes): vectors unchanged.
		const bool rgbOwnDecode = rgb && (encoding == VideoFrameEncoding::R12B || encoding == VideoFrameEncoding::R12L ||
			encoding == VideoFrameEncoding::R210 || encoding == VideoFrameEncoding::R10b || encoding == VideoFrameEncoding::R10l ||
			encoding == VideoFrameEncoding::BGRA_8BIT || encoding == VideoFrameEncoding::ARGB_8BIT);
		const bool sharedSameCodes = !planar16 && !rgbOwnDecode && !(yuv422 && source.fullRangeYuv);
		auto decodeRow = [&](int y, uint16_t* codes) {
			if (sharedSameCodes)
				if (const uint16_t* shared = source.SharedLumaRow(y))
				{
					std::memcpy(codes, shared, static_cast<size_t>(w) * sizeof(uint16_t));
					return;
				}
			const uint8_t* row = source.data + static_cast<size_t>(y) * source.rowBytes;
			if (planar16)
			{
				const uint16_t* words = reinterpret_cast<const uint16_t*>(row);
				for (int x = 0; x < w; ++x) codes[x] = static_cast<uint16_t>(words[x] >> 6);
				return;
			}
			if (yuv422 && encoding == VideoFrameEncoding::V210)
			{
				// Six pixels per 16 bytes: Y0 = w0>>10, Y1 = w1, Y2 = w1>>20, Y3 = w2>>10, Y4 = w3, Y5 = w3>>20.
				for (int x = 0; x < w; x += 6)
				{
					uint32_t word[4];
					std::memcpy(word, row + static_cast<size_t>(x / 6) * 16, 16);
					const uint16_t y6[6] = {
						static_cast<uint16_t>((word[0] >> 10) & 0x3ff), static_cast<uint16_t>(word[1] & 0x3ff),
						static_cast<uint16_t>((word[1] >> 20) & 0x3ff), static_cast<uint16_t>((word[2] >> 10) & 0x3ff),
						static_cast<uint16_t>(word[3] & 0x3ff), static_cast<uint16_t>((word[3] >> 20) & 0x3ff) };
					for (int k = 0; k < 6 && x + k < w; ++k) codes[x + k] = y6[k];
				}
				return;
			}
			if (yuv422)   // UYVY / HDYC, 8-bit
			{
				for (int x = 0; x < w; ++x) codes[x] = static_cast<uint16_t>(row[static_cast<size_t>(x / 2) * 4 + ((x & 1) ? 3 : 1)] << 2);
				return;
			}
			if (rgb && encoding == VideoFrameEncoding::R12B)
			{
				// Eight pixels per 36 bytes (nine big-endian-ordered words), 12-bit RGB.
				for (int x = 0; x < w; x += 8)
				{
					const uint8_t* bk = row + static_cast<size_t>(x / 8) * 36;
					auto B = [bk](int word, int index) -> unsigned { return bk[word * 4 + index]; };
					auto L = [&B](int word, int index) -> unsigned { return B(word, index) & 0x0f; };
					auto Hh = [&B](int word, int index) -> unsigned { return B(word, index) >> 4; };
					const unsigned rgb8[8][3] = {
						{ B(0, 3) | (L(0, 2) << 8), Hh(0, 2) | (B(0, 1) << 4), B(0, 0) | (L(1, 3) << 8) },
						{ Hh(1, 3) | (B(1, 2) << 4), B(1, 1) | (L(1, 0) << 8), Hh(1, 0) | (B(2, 3) << 4) },
						{ B(2, 2) | (L(2, 1) << 8), Hh(2, 1) | (B(2, 0) << 4), B(3, 3) | (L(3, 2) << 8) },
						{ Hh(3, 2) | (B(3, 1) << 4), B(3, 0) | (L(4, 3) << 8), Hh(4, 3) | (B(4, 2) << 4) },
						{ B(4, 1) | (L(4, 0) << 8), Hh(4, 0) | (B(5, 3) << 4), B(5, 2) | (L(5, 1) << 8) },
						{ Hh(5, 1) | (B(5, 0) << 4), B(6, 3) | (L(6, 2) << 8), Hh(6, 2) | (B(6, 1) << 4) },
						{ B(6, 0) | (L(7, 3) << 8), Hh(7, 3) | (B(7, 2) << 4), B(7, 1) | (L(7, 0) << 8) },
						{ Hh(7, 0) | (B(8, 3) << 4), B(8, 2) | (L(8, 1) << 8), Hh(8, 1) | (B(8, 0) << 4) } };
					for (int k = 0; k < 8 && x + k < w; ++k)
						codes[x + k] = static_cast<uint16_t>(LumaOf(rgb8[k][0], rgb8[k][1], rgb8[k][2]) >> 2);   // 12 -> 10 bits
				}
				return;
			}
			if (rgb && encoding == VideoFrameEncoding::R12L)
			{
				for (int x = 0; x < w; x += 2)
				{
					const uint8_t* pr = row + static_cast<size_t>(x / 2) * 9;
					const unsigned r0 = pr[0] | ((pr[1] & 0x0f) << 8), g0 = (pr[1] >> 4) | (pr[2] << 4), b0 = pr[3] | ((pr[4] & 0x0f) << 8);
					const unsigned r1 = (pr[4] >> 4) | (pr[5] << 4), g1 = pr[6] | ((pr[7] & 0x0f) << 8), b1 = (pr[7] >> 4) | (pr[8] << 4);
					codes[x] = static_cast<uint16_t>(LumaOf(r0, g0, b0) >> 2);
					if (x + 1 < w) codes[x + 1] = static_cast<uint16_t>(LumaOf(r1, g1, b1) >> 2);
				}
				return;
			}
			if (rgb && (encoding == VideoFrameEncoding::R210 || encoding == VideoFrameEncoding::R10b || encoding == VideoFrameEncoding::R10l))
			{
				const int shift = encoding == VideoFrameEncoding::R210 ? 0 : 2;
				for (int x = 0; x < w; ++x)
				{
					const uint8_t* px = row + static_cast<size_t>(x) * 4;
					const uint32_t word = encoding == VideoFrameEncoding::R10l ? LittleEndian32(px) : BigEndian32(px);
					codes[x] = LumaOf((word >> (20 + shift)) & 0x3ff, (word >> (10 + shift)) & 0x3ff, (word >> shift) & 0x3ff);
				}
				return;
			}
			if (rgb && (encoding == VideoFrameEncoding::BGRA_8BIT || encoding == VideoFrameEncoding::ARGB_8BIT))
			{
				const bool bgra = encoding == VideoFrameEncoding::BGRA_8BIT;
				for (int x = 0; x < w; ++x)
				{
					const uint8_t* px = row + static_cast<size_t>(x) * 4;
					const unsigned r = bgra ? px[2] : px[1], g = bgra ? px[1] : px[2], b = bgra ? px[0] : px[3];
					codes[x] = static_cast<uint16_t>(LumaOf(r, g, b) << 2);
				}
				return;
			}
			AnalysisLumaSample sample;   // anything else: the sampler
			for (int x = 0; x < w; ++x)
				codes[x] = source.Sample(x, y, sample) ? sample.luma : 0;
		};
		// Rows in parallel (4K RGB at 60 frames: several ms per frame on one core).
		auto rows = [&](int fromY, int toY) {
			std::vector<uint16_t> r0(static_cast<size_t>(w)), r1(static_cast<size_t>(w));
			for (int y = fromY; y < toY; ++y)
			{
				decodeRow(VpUnit::HalfLuma::Tap0(y, h), r0.data());
				decodeRow(VpUnit::HalfLuma::Tap1(y, h), r1.data());
				uint8_t* dst = &out[static_cast<size_t>(y) * halfW];
				for (int x = 0; x < halfW; ++x)
				{
					// The 2x2 box of the shared half-luma unit (VpUnit::HalfLuma, U3) with its engine-view finish.
					const int x0 = VpUnit::HalfLuma::Tap0(x, w), x1 = VpUnit::HalfLuma::Tap1(x, w);
					dst[x] = VpUnit::HalfLuma::FinishEngine8(VpUnit::HalfLuma::Box4(r0[x0], r0[x1], r1[x0], r1[x1]));   // the mean code / 4
				}
			}
		};
		const unsigned cores = (std::max)(1u, std::thread::hardware_concurrency());
		const int threads = halfH >= 256 ? static_cast<int>((std::min)(4u, (std::max)(1u, cores / 2))) : 1;
		if (threads <= 1)
			rows(0, halfH);
		else
		{
			std::vector<std::thread> pool;
			const int chunk = (halfH + threads - 1) / threads;
			for (int t = 1; t < threads; ++t)
				pool.emplace_back(rows, (std::min)(halfH, t * chunk), (std::min)(halfH, (t + 1) * chunk));
			rows(0, (std::min)(halfH, chunk));
			for (std::thread& th : pool) th.join();
		}
		return true;
	}

	// The owner's fill of the engine-codes variant as an IP1Source (see the file comment). how = LiveFill: made for the frame at
	// read time by the owner's law, not published ahead by the lane. False (how = None, counted Unreadable) only when the source
	// is not a readable frame.
	class EngineHalf8Fill : public VpSkeleton::IP1Source
	{
	public:
		EngineHalf8Fill() = default;
		EngineHalf8Fill(const EngineHalf8Fill&) = delete;
		EngineHalf8Fill& operator=(const EngineHalf8Fill&) = delete;

		// PRECISION-OK 119#5: the motion engine's design 8-bit input view (the NVOF input; P1 itself stays 16-bit)
		bool ReadEngine8(uint64_t, const AnalysisLumaSource& source, std::vector<uint8_t>& out, int& hw, int& hh,
			VpSkeleton::P1ReadKind& how) override
		{
			how = VpSkeleton::P1ReadKind::None;
			if (!EngineHalf8(source, out, hw, hh))
			{
				m_unreadable.fetch_add(1, std::memory_order_relaxed);
				return false;
			}
			how = VpSkeleton::P1ReadKind::LiveFill;
			m_filled.fetch_add(1, std::memory_order_relaxed);
			return true;
		}

		uint64_t Filled() const { return m_filled.load(std::memory_order_relaxed); }
		uint64_t Unreadable() const { return m_unreadable.load(std::memory_order_relaxed); }

	private:
		std::atomic<uint64_t> m_filled{ 0 }, m_unreadable{ 0 };
	};
}
