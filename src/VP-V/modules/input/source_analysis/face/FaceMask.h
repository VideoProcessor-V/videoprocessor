// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// input.source_analysis/face: the CONTRACT of the shared skeleton product face.mask (kFaceMask, fixed id 37) and its pure CPU
// stages (brief C, owner 2026-11-28 19:45 / ~20:50). Header-only, C++14, no Windows, no GPU, no ONNX Runtime: the detector itself
// (FaceDetector.h) hands the raw YuNet output tensors to DecodeYuNet below, so every step after the network is one CPU law that the
// tests pin (the CPU-EP reference and the DirectML run share it).
//
// The product, per source frame (lag 0, computed once on the decoded source, before the repairs; one producer, many readers):
//   header (kHeaderBytes)       magic, version, cell size, flags, grid sizes, face count
//   boxes  (kMaxFaces x 20 B)   the kept detections in SOURCE pixels {x0, y0, x1, y1, score} (float32), unused entries zero
//   cells  (ceil(w/16) x ceil(h/16) x u8)   per 16-px cell confidence: 0 = no face ... 255 = face (score x cell coverage, max over faces)
//   soft   (ceil(w/4)  x ceil(h/4)  x u8)   the quarter-resolution soft mask for feathering (ellipse in the box, linear feather)
// Products.h AppendFaceMaskProduct declares exactly this size rule (fixedBytes = kFixedBytes; terms shift 4 x 1 B, shift 2 x 1 B).
//
// Absence is never silent: a frame with no product says why (Absence below; FaceMaskFill.h turns it into the Fallbacks line
// "Faces: not detected (<reason>)", the `skeleton status` / Ctrl+Alt+D / Config status line, and the reader's own "without face protection" note).
// A frame where the detector RAN and found nothing is NOT an absence: it is a valid product with zero cells (flag kDetectorRan).

#include <VP-V/core/LaneInterfaces.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace FaceMask
{
	constexpr uint32_t kMagic = 0x45434146u;   // 'FACE'
	constexpr uint16_t kVersion = 1;
	constexpr uint32_t kUnitVersion = 1;       // ProductCatalog.h kExpectedFaceMaskUnit (a law / layout change bumps both)
	constexpr int kCellShift = 4;              // 16-px cells (the TD v2 / P8 / P10g grid)
	constexpr int kCellPx = 1 << kCellShift;
	constexpr int kSoftShift = 2;              // quarter-resolution soft mask
	constexpr int kSoftPx = 1 << kSoftShift;
	constexpr int kMaxFaces = 32;
	constexpr size_t kHeaderBytes = 16;
	constexpr size_t kBoxBytes = 20;
	constexpr size_t kFixedBytes = kHeaderBytes + kMaxFaces * kBoxBytes;   // 656

	enum Flags : uint8_t {
		kDetectorRan = 1u << 0,   // the detector ran on this frame (zero faces is then a real "no face")
		kSoftMask = 1u << 1,      // the soft plane is filled (else zero)
		kTruncated = 1u << 2,     // more than kMaxFaces survived NMS; the lowest scores were dropped (cells keep only the kept ones)
	};

	// Why a frame has no face.mask. Tokens are the "<reason>" of "Faces: not detected (<reason>)".
	enum class Absence : uint8_t {
		None,              // the product is present
		Off,               // face_detect = off (the default): nothing is computed, no cost
		NoRuntime,         // onnxruntime.dll / its DirectML exports not found beside the module
		NoModel,           // the YuNet model file is missing or will not load
		NoDevice,          // no DirectML adapter could open the model
		InferenceFailed,   // the run threw (the message is kept for the status line)
		NotRun,            // the detector had not reached this frame (busy; latest-frame-wins mailbox)
		NoSource,          // no decoded luma reached the unit for this frame
		BadGeometry,       // the frame size is outside the supported range
		Evicted,           // a served frame left the result ring before it was read (the reader was more than kRingFrames behind)
		Count
	};

	inline const char* Token(Absence a)
	{
		switch (a) {
		case Absence::None: return "present";
		case Absence::Off: return "face_detect off";
		case Absence::NoRuntime: return "ONNX Runtime not found";
		case Absence::NoModel: return "face model not found";
		case Absence::NoDevice: return "no DirectML device";
		case Absence::InferenceFailed: return "detector failed";
		case Absence::NotRun: return "detector did not reach this frame";
		case Absence::NoSource: return "no source luma";
		case Absence::BadGeometry: return "unsupported frame size";
		case Absence::Evicted: return "frame left the result ring before it was read";
		default: return "?";
		}
	}

	// ---- geometry -----------------------------------------------------------------------------------------------------
	struct Grid {
		int width = 0, height = 0;   // source pixels
		int CellsW() const { return (width + kCellPx - 1) >> kCellShift; }
		int CellsH() const { return (height + kCellPx - 1) >> kCellShift; }
		int SoftW() const { return (width + kSoftPx - 1) >> kSoftShift; }
		int SoftH() const { return (height + kSoftPx - 1) >> kSoftShift; }
		size_t Cells() const { return size_t(CellsW()) * size_t(CellsH()); }
		size_t SoftCells() const { return size_t(SoftW()) * size_t(SoftH()); }
		size_t PayloadBytes() const { return kFixedBytes + Cells() + SoftCells(); }
		bool Valid() const { return width >= 32 && height >= 32 && width <= 16384 && height <= 16384; }
	};

	struct Box {
		float x0 = 0, y0 = 0, x1 = 0, y1 = 0;   // source pixels, [x0, x1) x [y0, y1)
		float score = 0;                         // 0..1
		float W() const { return x1 - x0; }
		float H() const { return y1 - y0; }
		float Area() const { return (std::max)(0.0f, W()) * (std::max)(0.0f, H()); }
	};

	// ---- network input (CPU reference of the resize; the same buffer feeds the CPU and the DirectML session) ---------------
	// The network input: the source luma, studio-range analysis codes (SourceFrameView::MsbAlign = 16-bit), mapped to
	// 0..255 gray and replicated into the three BGR planes (the subtitle-detector precedent; YuNet's scores on gray-replicated
	// luma were measured equal to colour within 0.02 on the procedural fixtures, log 10:0x). Area-averaged to the model width
	// (a multiple of 32, at most maxModelWidth), the height kept to the aspect and padded with black to a multiple of 32.
	struct ModelInput {
		int width = 0, height = 0;   // network input (multiples of 32)
		int usedHeight = 0;          // rows carrying the picture (the rest is padding)
		float scale = 0;             // model px per source px
		std::vector<float> planes;   // 3 x height x width, NCHW, B G R (all equal)
	};

	inline int RoundUp32(int v) { return (v + 31) & ~31; }

	inline bool PlanModelInput(int srcW, int srcH, int maxModelWidth, ModelInput& m)
	{
		if (srcW <= 0 || srcH <= 0 || maxModelWidth < 32)
			return false;
		int mw = (std::min)(maxModelWidth & ~31, RoundUp32(srcW));
		if (mw < 32) mw = 32;
		const float scale = float(mw) / float(srcW);
		int used = int(std::lround(double(srcH) * scale));
		if (used < 1) used = 1;
		m.width = mw;
		m.usedHeight = used;
		m.height = RoundUp32(used);
		m.scale = scale;
		return true;
	}

	// The source view's samples through THE MSB-align law (SourceFrameView::MsbAlign, doc 91 D5; no private shift). Studio range:
	// 10-bit code 64 -> 0, 940 -> 255.
	inline bool BuildModelInput(const VpSkeleton::SourceFrameView& v, int maxModelWidth, ModelInput& m)
	{
		const int srcW = int(v.width), srcH = int(v.height), stride = int(v.strideSamples);
		if (!v.Valid() || !PlanModelInput(srcW, srcH, maxModelWidth, m))
			return false;
		const uint16_t* luma = v.luma;
		const size_t plane = size_t(m.width) * size_t(m.height);
		m.planes.assign(plane * 3, 0.0f);
		const double sx = double(srcW) / double(m.width);
		const double sy = double(srcH) / double(m.usedHeight);
		std::vector<int> xs(size_t(m.width) + 1);
		for (int x = 0; x <= m.width; ++x)
			xs[size_t(x)] = (std::min)(srcW, (std::max)(0, int(std::floor(x * sx + 0.5))));
		for (int y = 0; y < m.usedHeight; ++y)
		{
			int y0 = (std::min)(srcH - 1, int(std::floor(y * sy + 0.5)));
			int y1 = (std::min)(srcH, (std::max)(y0 + 1, int(std::floor((y + 1) * sy + 0.5))));
			for (int x = 0; x < m.width; ++x)
			{
				int x0 = (std::min)(srcW - 1, xs[size_t(x)]);
				int x1 = (std::min)(srcW, (std::max)(x0 + 1, xs[size_t(x) + 1]));
				uint64_t sum = 0;
				for (int yy = y0; yy < y1; ++yy)
				{
					const uint16_t* row = luma + size_t(yy) * size_t(stride);
					for (int xx = x0; xx < x1; ++xx)
						sum += v.MsbAlign(row[xx]);
				}
				const double v16 = double(sum) / double((x1 - x0) * (y1 - y0));
				const double code10 = v16 / 64.0;
				const double gray = (std::min)(255.0, (std::max)(0.0, (code10 - 64.0) * 255.0 / (940.0 - 64.0)));
				const size_t at = size_t(y) * size_t(m.width) + size_t(x);
				const float g = float(gray);
				m.planes[at] = g;
				m.planes[plane + at] = g;
				m.planes[2 * plane + at] = g;
			}
		}
		return true;
	}

	// ---- YuNet output decode (the law of OpenCV's FaceDetectorYN, face_detect.cpp, for the 2023mar / 2026may heads) ---------
	// Per stride s in {8, 16, 32}: cols = W / s, rows = H / s; anchor (r, c) at index r * cols + c; score = sqrt(clamp(cls) *
	// clamp(obj)); centre ((c + b0) s, (r + b1) s), size (exp(b2) s, exp(b3) s). Then score threshold, greedy NMS by IoU, top K.
	struct HeadOutputs {
		const float* cls[3] = { nullptr, nullptr, nullptr };   // [N_s]   strides 8, 16, 32
		const float* obj[3] = { nullptr, nullptr, nullptr };   // [N_s]
		const float* bbox[3] = { nullptr, nullptr, nullptr };  // [N_s x 4]
		size_t count[3] = { 0, 0, 0 };                         // N_s as the network reported it
	};

	struct DecodeParams {
		// Elementary 1/2 probability midpoint (P(face) >= P(non-face)): unlike OpenCV FaceDetectorYN's hard binary 0.9f cutoff,
		// face.mask emits graded [0..255] soft confidence (score * cell coverage) so moderate detections receive proportional weight.
		float scoreThreshold = 0.5f;
		float nmsIou = 0.3f;
		int topK = 5000;               // candidates into NMS
	};

	inline float IoU(const Box& a, const Box& b)
	{
		const float ix = (std::max)(0.0f, (std::min)(a.x1, b.x1) - (std::max)(a.x0, b.x0));
		const float iy = (std::max)(0.0f, (std::min)(a.y1, b.y1) - (std::max)(a.y0, b.y0));
		const float inter = ix * iy;
		const float uni = a.Area() + b.Area() - inter;
		return uni > 0.0f ? inter / uni : 0.0f;
	}

	// Boxes come back in MODEL pixels; MapToSource converts them. False = a head's count does not match the input size.
	inline bool DecodeYuNet(const HeadOutputs& h, int modelW, int modelH, const DecodeParams& p, std::vector<Box>& out, bool* truncated = nullptr)
	{
		out.clear();
		if (truncated) *truncated = false;
		static const int kStrides[3] = { 8, 16, 32 };
		std::vector<Box> cand;
		for (int i = 0; i < 3; ++i)
		{
			const int s = kStrides[i];
			const int cols = modelW / s, rows = modelH / s;
			if (!h.cls[i] || !h.obj[i] || !h.bbox[i] || h.count[i] != size_t(cols) * size_t(rows))
				return false;
			for (int r = 0; r < rows; ++r)
				for (int c = 0; c < cols; ++c)
				{
					const size_t k = size_t(r) * size_t(cols) + size_t(c);
					const float cl = (std::min)(1.0f, (std::max)(0.0f, h.cls[i][k]));
					const float ob = (std::min)(1.0f, (std::max)(0.0f, h.obj[i][k]));
					const float score = std::sqrt(cl * ob);
					if (!(score >= p.scoreThreshold))
						continue;
					const float* b = h.bbox[i] + 4 * k;
					const float cx = (float(c) + b[0]) * float(s);
					const float cy = (float(r) + b[1]) * float(s);
					const float w = std::exp(b[2]) * float(s);
					const float hh = std::exp(b[3]) * float(s);
					if (!std::isfinite(cx) || !std::isfinite(cy) || !std::isfinite(w) || !std::isfinite(hh))
						continue;
					Box bx;
					bx.x0 = cx - w * 0.5f; bx.y0 = cy - hh * 0.5f; bx.x1 = cx + w * 0.5f; bx.y1 = cy + hh * 0.5f;
					bx.score = score;
					cand.push_back(bx);
				}
		}
		std::stable_sort(cand.begin(), cand.end(), [](const Box& a, const Box& b) { return a.score > b.score; });
		if (int(cand.size()) > p.topK)
			cand.resize(size_t(p.topK));
		std::vector<bool> dead(cand.size(), false);
		for (size_t i = 0; i < cand.size(); ++i)
		{
			if (dead[i]) continue;
			if (int(out.size()) == kMaxFaces) { if (truncated) *truncated = true; break; }
			out.push_back(cand[i]);
			for (size_t j = i + 1; j < cand.size(); ++j)
				if (!dead[j] && IoU(cand[i], cand[j]) > p.nmsIou)
					dead[j] = true;
		}
		return true;
	}

	// Model pixels -> source pixels, clipped to the frame (the padding rows map below the picture and are clipped away).
	inline void MapToSource(std::vector<Box>& boxes, const ModelInput& m, int srcW, int srcH)
	{
		const float inv = m.scale > 0 ? 1.0f / m.scale : 0.0f;
		std::vector<Box> kept;
		for (Box b : boxes)
		{
			b.x0 = (std::min)(float(srcW), (std::max)(0.0f, b.x0 * inv));
			b.x1 = (std::min)(float(srcW), (std::max)(0.0f, b.x1 * inv));
			b.y0 = (std::min)(float(srcH), (std::max)(0.0f, b.y0 * inv));
			b.y1 = (std::min)(float(srcH), (std::max)(0.0f, b.y1 * inv));
			if (b.W() > 0 && b.H() > 0)
				kept.push_back(b);
		}
		boxes.swap(kept);
	}

	// ---- rasterisation -------------------------------------------------------------------------------------------------
	inline uint8_t ToU8(float v) { return uint8_t(std::lround((std::min)(255.0f, (std::max)(0.0f, v * 255.0f)))); }

	// Cell confidence: max over faces of score x (area of cell inside the box / cell area), for the cell's area clipped to the frame.
	inline void RasterCells(const Grid& g, const std::vector<Box>& boxes, uint8_t* cells)
	{
		const int cw = g.CellsW(), ch = g.CellsH();
		std::memset(cells, 0, size_t(cw) * size_t(ch));
		for (const Box& b : boxes)
		{
			const int cx0 = (std::max)(0, int(std::floor(b.x0)) >> kCellShift), cx1 = (std::min)(cw - 1, int(std::ceil(b.x1) - 1) >> kCellShift);
			const int cy0 = (std::max)(0, int(std::floor(b.y0)) >> kCellShift), cy1 = (std::min)(ch - 1, int(std::ceil(b.y1) - 1) >> kCellShift);
			for (int cy = cy0; cy <= cy1; ++cy)
				for (int cx = cx0; cx <= cx1; ++cx)
				{
					const float px0 = float(cx * kCellPx), px1 = float((std::min)(g.width, (cx + 1) * kCellPx));
					const float py0 = float(cy * kCellPx), py1 = float((std::min)(g.height, (cy + 1) * kCellPx));
					const float ix = (std::max)(0.0f, (std::min)(px1, b.x1) - (std::max)(px0, b.x0));
					const float iy = (std::max)(0.0f, (std::min)(py1, b.y1) - (std::max)(py0, b.y0));
					const float cover = (ix * iy) / ((px1 - px0) * (py1 - py0));
					uint8_t& c = cells[size_t(cy) * size_t(cw) + size_t(cx)];
					c = (std::max)(c, ToU8(b.score * cover));
				}
		}
	}

	// Soft mask: per quarter-res texel centre, d = the normalised radius of the ellipse inscribed in the box; 1 inside (d <= 1),
	// falling linearly to 0 at d = 1 + feather; times the score; max over faces.
	constexpr float kSoftFeather = 0.25f;
	inline void RasterSoft(const Grid& g, const std::vector<Box>& boxes, uint8_t* soft)
	{
		const int sw = g.SoftW(), sh = g.SoftH();
		std::memset(soft, 0, size_t(sw) * size_t(sh));
		for (const Box& b : boxes)
		{
			const float ax = b.W() * 0.5f, ay = b.H() * 0.5f;
			if (ax <= 0 || ay <= 0) continue;
			const float cx = (b.x0 + b.x1) * 0.5f, cy = (b.y0 + b.y1) * 0.5f;
			const float reach = 1.0f + kSoftFeather;
			const int tx0 = (std::max)(0, int(std::floor((cx - ax * reach) / kSoftPx))), tx1 = (std::min)(sw - 1, int(std::ceil((cx + ax * reach) / kSoftPx)));
			const int ty0 = (std::max)(0, int(std::floor((cy - ay * reach) / kSoftPx))), ty1 = (std::min)(sh - 1, int(std::ceil((cy + ay * reach) / kSoftPx)));
			for (int ty = ty0; ty <= ty1; ++ty)
				for (int tx = tx0; tx <= tx1; ++tx)
				{
					const float px = (float(tx) + 0.5f) * kSoftPx, py = (float(ty) + 0.5f) * kSoftPx;
					const float dx = (px - cx) / ax, dy = (py - cy) / ay;
					const float d = std::sqrt(dx * dx + dy * dy);
					const float w = d <= 1.0f ? 1.0f : (std::max)(0.0f, 1.0f - (d - 1.0f) / kSoftFeather);
					uint8_t& s = soft[size_t(ty) * size_t(sw) + size_t(tx)];
					s = (std::max)(s, ToU8(b.score * w));
				}
		}
	}

	// ---- payload ---------------------------------------------------------------------------------------------------------
	inline void Put16(uint8_t* p, uint16_t v) { std::memcpy(p, &v, 2); }
	inline void Put32(uint8_t* p, uint32_t v) { std::memcpy(p, &v, 4); }
	inline uint16_t Get16(const uint8_t* p) { uint16_t v; std::memcpy(&v, p, 2); return v; }
	inline uint32_t Get32(const uint8_t* p) { uint32_t v; std::memcpy(&v, p, 4); return v; }

	// The product bytes of one frame. `boxes` in source pixels (at most kMaxFaces are written).
	inline void Pack(const Grid& g, const std::vector<Box>& boxes, uint8_t flags, std::vector<uint8_t>& out)
	{
		out.assign(g.PayloadBytes(), 0);
		uint8_t* p = out.data();
		const bool trunc = boxes.size() > size_t(kMaxFaces);
		const size_t n = trunc ? size_t(kMaxFaces) : boxes.size();   // VPV-FALLBACK product.face_mask (kTruncated flag; counted on the faces: status line)
		Put32(p + 0, kMagic);
		Put16(p + 4, kVersion);
		p[6] = uint8_t(kCellPx);
		p[7] = uint8_t(flags | kSoftMask | (trunc ? kTruncated : 0));
		Put16(p + 8, uint16_t(g.CellsW()));
		Put16(p + 10, uint16_t(g.CellsH()));
		Put16(p + 12, uint16_t(n));
		p[14] = uint8_t(kSoftPx);
		p[15] = 0;
		std::vector<Box> kept(boxes.begin(), boxes.begin() + std::ptrdiff_t(n));
		for (size_t i = 0; i < n; ++i)
		{
			const float f[5] = { kept[i].x0, kept[i].y0, kept[i].x1, kept[i].y1, kept[i].score };
			std::memcpy(p + kHeaderBytes + i * kBoxBytes, f, sizeof(f));
		}
		RasterCells(g, kept, p + kFixedBytes);
		RasterSoft(g, kept, p + kFixedBytes + g.Cells());
	}

	// A reader's view of the bytes (Acquire CPU form). Valid() checks magic, version and that the sizes match the reader's grid.
	struct View {
		const uint8_t* data = nullptr;
		size_t bytes = 0;
		Grid grid;
		bool Valid() const
		{
			return data && grid.Valid() && bytes == grid.PayloadBytes() && Get32(data) == kMagic && Get16(data + 4) == kVersion &&
			       data[6] == kCellPx && Get16(data + 8) == grid.CellsW() && Get16(data + 10) == grid.CellsH() && Get16(data + 12) <= kMaxFaces;
		}
		uint8_t Flags() const { return data[7]; }
		bool DetectorRan() const { return (Flags() & kDetectorRan) != 0; }
		int FaceCount() const { return Get16(data + 12); }
		Box FaceAt(int i) const
		{
			float f[5];
			std::memcpy(f, data + kHeaderBytes + size_t(i) * kBoxBytes, sizeof(f));
			Box b; b.x0 = f[0]; b.y0 = f[1]; b.x1 = f[2]; b.y1 = f[3]; b.score = f[4];
			return b;
		}
		const uint8_t* Cells() const { return data + kFixedBytes; }
		const uint8_t* Soft() const { return data + kFixedBytes + grid.Cells(); }
	};
}
