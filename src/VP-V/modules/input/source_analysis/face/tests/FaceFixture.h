// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Procedural fixtures and minimal programmatic ONNX model builders for the face.mask tests (no footage, no committed pixels,
// no committed binary blobs):
//   1. Drawn face fixtures made of filled axis-aligned ellipses (hair, face, cheeks, brows, eye whites, pupils, nose, mouth)
//      in BT.601 gray levels, box-blurred, written as 10-bit studio-range luma codes exactly as SourceFrameTap delivers them
//      (raw codes, msbShift 6).
//   2. Tiny self-contained ONNX ModelProto wire-format builders written to a temporary file and removed on scope exit,
//      exercising FaceDetector + Producer + onnxruntime.dll + DirectML-WARP deterministically in every default CPU/WARP sweep
//      without requiring the external YuNet weights file (VP_FACE_MODEL, which runs in the dedicated Corpus lane).

#include <VP-V/core/LaneInterfaces.h>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

namespace FaceFixture
{
	struct Plane {
		int width = 0, height = 0;
		std::shared_ptr<std::vector<uint16_t>> codes;   // 10-bit studio codes
		VpSkeleton::SourceFrameView View(uint64_t seq) const
		{
			VpSkeleton::SourceFrameView v;
			v.seq = seq;
			v.keepAlive = codes;
			v.luma = codes ? codes->data() : nullptr;
			v.width = uint32_t(width);
			v.height = uint32_t(height);
			v.strideSamples = uint32_t(width);
			v.msbShift = 6;
			v.sourceBits = 10;
			return v;
		}
	};

	struct FaceSpot { double cx, cy, s; };

	class Canvas
	{
	public:
		Canvas(int w, int h, double background) : w_(w), h_(h), g_(size_t(w) * size_t(h), background) {}
		void Ellipse(double cx, double cy, double a, double b, double v)
		{
			const int y0 = (std::max)(0, int(std::floor(cy - b))), y1 = (std::min)(h_ - 1, int(std::ceil(cy + b)));
			const int x0 = (std::max)(0, int(std::floor(cx - a))), x1 = (std::min)(w_ - 1, int(std::ceil(cx + a)));
			for (int y = y0; y <= y1; ++y)
				for (int x = x0; x <= x1; ++x)
				{
					const double dx = (x - cx) / a, dy = (y - cy) / b;
					if (dx * dx + dy * dy <= 1.0)
						g_[size_t(y) * size_t(w_) + size_t(x)] = v;
				}
		}
		void Face(const FaceSpot& f)
		{
			const double cx = f.cx, cy = f.cy, s = f.s;
			Ellipse(cx, cy - 0.55 * s, 0.85 * s, 0.75 * s, 51.9);   // hair
			Ellipse(cx, cy, 0.70 * s, 0.95 * s, 161.5);             // face
			Ellipse(cx, cy + 0.05 * s, 0.50 * s, 0.70 * s, 176.5);  // cheeks
			for (int side = -1; side <= 1; side += 2)
			{
				const double ex = cx + side * 0.3 * s, ey = cy - 0.15 * s;
				Ellipse(ex, ey - 0.17 * s, 0.17 * s, 0.04 * s, 61.8);   // brow
				Ellipse(ex, ey, 0.13 * s, 0.07 * s, 240.0);             // eye white
				Ellipse(ex, ey, 0.06 * s, 0.06 * s, 31.1);              // pupil
			}
			Ellipse(cx, cy + 0.12 * s, 0.07 * s, 0.15 * s, 137.1);   // nose
			Ellipse(cx, cy + 0.50 * s, 0.25 * s, 0.08 * s, 106.9);   // mouth
		}
		void Gradient(double from, double to)
		{
			for (int y = 0; y < h_; ++y)
				for (int x = 0; x < w_; ++x)
					g_[size_t(y) * size_t(w_) + size_t(x)] = from + (to - from) * (double(x) / w_ * 0.7 + double(y) / h_ * 0.3);
		}
		void Noise(double amplitude, uint32_t seed)
		{
			uint32_t s = seed;
			for (double& v : g_)
			{
				s = s * 1664525u + 1013904223u;
				v += amplitude * (double(s >> 8) / double(1u << 24) - 0.5);
			}
		}
		void BoxBlur(int r)   // separable box, edge-replicate (OpenCV blur, BORDER_REPLICATE)
		{
			std::vector<double> t(g_.size());
			const double n = 2.0 * r + 1.0;
			for (int y = 0; y < h_; ++y)
				for (int x = 0; x < w_; ++x)
				{
					double sum = 0;
					for (int k = -r; k <= r; ++k)
						sum += g_[size_t(y) * size_t(w_) + size_t((std::min)(w_ - 1, (std::max)(0, x + k)))];
					t[size_t(y) * size_t(w_) + size_t(x)] = sum / n;
				}
			for (int y = 0; y < h_; ++y)
				for (int x = 0; x < w_; ++x)
				{
					double sum = 0;
					for (int k = -r; k <= r; ++k)
						sum += t[size_t((std::min)(h_ - 1, (std::max)(0, y + k))) * size_t(w_) + size_t(x)];
					g_[size_t(y) * size_t(w_) + size_t(x)] = sum / n;
				}
		}
		Plane ToLuma10() const
		{
			Plane p;
			p.width = w_;
			p.height = h_;
			p.codes = std::make_shared<std::vector<uint16_t>>(g_.size());
			for (size_t i = 0; i < g_.size(); ++i)
			{
				const double gray = (std::min)(255.0, (std::max)(0.0, g_[i]));
				(*p.codes)[i] = uint16_t(std::lround(64.0 + gray * 876.0 / 255.0));
			}
			return p;
		}
	private:
		int w_, h_;
		std::vector<double> g_;
	};

	inline Plane UniformPlane(int w, int h, uint16_t code10 = 502u)
	{
		Plane p;
		p.width = w;
		p.height = h;
		p.codes = std::make_shared<std::vector<uint16_t>>(size_t(w) * size_t(h), code10);
		return p;
	}

	// The two-face 1080p fixture and the no-face fixture (gradient + noise; same size).
	inline const FaceSpot* TwoFaces(size_t* n)
	{
		static const FaceSpot k[2] = { { 960.0, 540.0, 150.0 }, { 400.0, 300.0, 100.0 } };
		*n = 2;
		return k;
	}
	inline Plane FacePlane1080()
	{
		Canvas c(1920, 1080, 104.7);
		size_t n = 0;
		const FaceSpot* f = TwoFaces(&n);
		for (size_t i = 0; i < n; ++i)
			c.Face(f[i]);
		c.BoxBlur(3);
		return c.ToLuma10();
	}
	inline Plane NoFacePlane1080()
	{
		Canvas c(1920, 1080, 0.0);
		c.Gradient(40.0, 200.0);
		c.Noise(12.0, 12345u);
		c.BoxBlur(1);
		return c.ToLuma10();
	}

	// Repository paths from this file (tests run from the build output; the runtime lives in 3rdparty\onnxruntime_directml\x64).
	inline std::wstring RepoRoot()
	{
		std::string f = __FILE__;
		std::replace(f.begin(), f.end(), '/', '\\');
		const size_t at = f.rfind("VP-V\\modules\\input\\source_analysis\\face\\");
		const std::string root = at == std::string::npos ? std::string() : f.substr(0, at) + "..";
		return std::wstring(root.begin(), root.end());
	}
	inline std::wstring RuntimeDir() { return RepoRoot() + L"\\3rdparty\\onnxruntime_directml\\x64"; }

	inline std::string NarrowPath(const std::wstring& w)
	{
		std::string s;
		s.reserve(w.size());
		for (wchar_t c : w) s.push_back(c < 128 ? char(c) : '?');
		return s;
	}

	// VP_FACE_MODEL (absolute path) or models\face_detection_yunet_2026may.onnx in the repo tree.
	// Corpus-tagged tests guard on HasModelFile() via HardwarePrerequisites::RequireOrSkip(Kind::Corpus, ...).
	inline std::wstring ModelPath()
	{
		wchar_t buf[1024] = {};
		const DWORD n = GetEnvironmentVariableW(L"VP_FACE_MODEL", buf, DWORD(sizeof(buf) / sizeof(buf[0])));
		if (n > 0 && n < sizeof(buf) / sizeof(buf[0]))
			return std::wstring(buf, n);
		return RepoRoot() + L"\\models\\face_detection_yunet_2026may.onnx";
	}

	inline bool HasModelFile(std::string& missingReason)
	{
		const std::wstring p = ModelPath();
		if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES)
		{
			missingReason.clear();
			return true;
		}
		missingReason = "YuNet face model absent (set VP_FACE_MODEL or place " + NarrowPath(p) + ")";
		return false;
	}

	// ---- Minimal programmatic ONNX ModelProto builder (for pure-CPU & WARP regression tests without VP_FACE_MODEL) --------
	namespace OnnxWire
	{
		inline void AppendVarint(std::vector<uint8_t>& out, uint64_t v)
		{
			while (v >= 0x80u)
			{
				out.push_back(uint8_t((v & 0x7Fu) | 0x80u));
				v >>= 7;
			}
			out.push_back(uint8_t(v));
		}

		inline std::vector<uint8_t> FieldVarint(uint32_t fieldNum, uint64_t v)
		{
			std::vector<uint8_t> out;
			AppendVarint(out, (uint64_t(fieldNum) << 3) | 0u);
			AppendVarint(out, v);
			return out;
		}

		inline std::vector<uint8_t> FieldBytes(uint32_t fieldNum, const uint8_t* data, size_t len)
		{
			std::vector<uint8_t> out;
			AppendVarint(out, (uint64_t(fieldNum) << 3) | 2u);
			AppendVarint(out, len);
			out.insert(out.end(), data, data + len);
			return out;
		}

		inline std::vector<uint8_t> FieldBytes(uint32_t fieldNum, const std::vector<uint8_t>& b)
		{
			return FieldBytes(fieldNum, b.data(), b.size());
		}

		inline std::vector<uint8_t> FieldStr(uint32_t fieldNum, const std::string& s)
		{
			return FieldBytes(fieldNum, reinterpret_cast<const uint8_t*>(s.data()), s.size());
		}

		inline void Append(std::vector<uint8_t>& dst, const std::vector<uint8_t>& src)
		{
			dst.insert(dst.end(), src.begin(), src.end());
		}

		inline std::vector<uint8_t> ValueInfo(const std::string& name, int elemType, const std::vector<int64_t>& dims,
			const std::vector<std::string>& dimParams = std::vector<std::string>())
		{
			std::vector<uint8_t> shape;
			for (size_t i = 0; i < dims.size(); ++i)
			{
				std::vector<uint8_t> dim;
				if (i < dimParams.size() && !dimParams[i].empty())
					dim = FieldStr(2, dimParams[i]);
				else
					dim = FieldVarint(1, uint64_t(dims[i]));
				Append(shape, FieldBytes(1, dim));
			}
			std::vector<uint8_t> tensorType;
			Append(tensorType, FieldVarint(1, uint64_t(elemType)));
			Append(tensorType, FieldBytes(2, shape));
			const std::vector<uint8_t> typeProto = FieldBytes(1, tensorType);
			std::vector<uint8_t> vi;
			Append(vi, FieldStr(1, name));
			Append(vi, FieldBytes(2, typeProto));
			return vi;
		}

		inline std::vector<uint8_t> AttrInt(const std::string& name, int64_t val)
		{
			// AttributeProto: name = 1, i = 3, type = 20 (INT = 2)
			std::vector<uint8_t> a;
			Append(a, FieldStr(1, name));
			Append(a, FieldVarint(3, uint64_t(val)));
			Append(a, FieldVarint(20, 2u));
			return a;
		}

		inline std::vector<uint8_t> AttrInts(const std::string& name, const std::vector<int64_t>& vals)
		{
			// AttributeProto: name = 1, ints = 8 (repeated, unpacked), type = 20 (INTS = 7)
			std::vector<uint8_t> a;
			Append(a, FieldStr(1, name));
			for (int64_t v : vals)
				Append(a, FieldVarint(8, uint64_t(v)));
			Append(a, FieldVarint(20, 7u));
			return a;
		}

		inline std::vector<uint8_t> TensorFloats(const std::string& name, const std::vector<int64_t>& dims, const std::vector<float>& vals)
		{
			// TensorProto: dims = 1, data_type = 2 (FLOAT = 1), name = 8, raw_data = 9
			std::vector<uint8_t> t;
			for (int64_t d : dims)
				Append(t, FieldVarint(1, uint64_t(d)));
			Append(t, FieldVarint(2, 1u));
			Append(t, FieldStr(8, name));
			Append(t, FieldBytes(9, reinterpret_cast<const uint8_t*>(vals.data()), vals.size() * sizeof(float)));
			return t;
		}

		inline std::vector<uint8_t> TensorZeros(const std::string& name, int elemType, const std::vector<int64_t>& dims)
		{
			std::vector<uint8_t> t;
			size_t prod = 1;
			for (int64_t d : dims)
			{
				Append(t, FieldVarint(1, uint64_t(d)));
				prod *= size_t(d);
			}
			Append(t, FieldVarint(2, uint64_t(elemType)));
			Append(t, FieldStr(8, name));
			const std::vector<uint8_t> raw(4u * prod, 0u);
			Append(t, FieldBytes(9, raw));
			return t;
		}

		inline std::vector<uint8_t> Node(const std::string& opType, const std::vector<std::string>& inputs,
			const std::vector<std::string>& outputs, const std::string& name,
			const std::vector<std::vector<uint8_t>>& attrs = std::vector<std::vector<uint8_t>>())
		{
			std::vector<uint8_t> n;
			for (const std::string& x : inputs) Append(n, FieldStr(1, x));
			for (const std::string& x : outputs) Append(n, FieldStr(2, x));
			Append(n, FieldStr(3, name));
			Append(n, FieldStr(4, opType));
			for (const std::vector<uint8_t>& a : attrs) Append(n, FieldBytes(5, a));
			return n;
		}
	}

	enum class StubKind
	{
		ValidTwoFaces,       // valid float32 YuNet 9-head graph with 2 synthetic high-confidence face anchors
		ValidOverMaxFaces,   // valid float32 YuNet 9-head graph with 35 (> kMaxFaces = 32) non-overlapping anchors
		NonFloatInt32Heads,  // INT32 output tensors (elemType = 6): exercises FaceDetector.cpp element-type guard
		MismatchedHeadSize,  // float32 output tensors with wrong anchor count [1]: exercises DecodeYuNet head-size guard
		InputDependentHeads  // every head = Sigmoid(Conv(input)) (DependentLaw below): real input-dependent arithmetic for parity
	};

	// The law of StubKind::InputDependentHeads. Head `head` (0 cls, 1 obj, 2 bbox) at stride s, output channel m (cls / obj: m = 0;
	// bbox: m = 0..3): a Conv over the s x s patch (stride s) of the three input planes with every weight gain / (3 s^2) and bias
	// `bias`, then Sigmoid. The pre-activation is therefore gain * (patch mean of the 0..255 gray input) + bias; the gains keep it
	// inside about [-4, +4] over 0..255, so the Sigmoid is not saturated and two different inputs give different heads.
	// Output layout (what RunRaw flattens): Conv NCHW [1, M, rows, cols] -> index m * rows * cols + r * cols + c.
	struct DependentHeadLaw { float gain; float bias; };
	inline int DependentHeadChannels(int head) { return head == 2 ? 4 : 1; }
	inline DependentHeadLaw DependentLaw(int head, int channel)
	{
		static const DependentHeadLaw kCls = { 8.0f / 255.0f, -4.0f };
		static const DependentHeadLaw kObj = { -6.0f / 255.0f, 3.0f };
		static const DependentHeadLaw kBox[4] = {
			{ 4.0f / 255.0f, -2.0f }, { -4.0f / 255.0f, 2.0f }, { 2.0f / 255.0f, -1.0f }, { -2.0f / 255.0f, 1.0f }
		};
		return head == 0 ? kCls : head == 1 ? kObj : kBox[channel & 3];
	}
	// The float32 weight the graph stores for every tap of (head, channel) at `stride` (the tests' reference uses this exact value).
	inline float DependentWeight(int head, int channel, int stride)
	{
		return DependentLaw(head, channel).gain / float(3 * stride * stride);
	}

	struct TempStubModel
	{
		std::wstring path;

		TempStubModel(int modelW, int modelH, StubKind kind)
		{
			static std::atomic<uint32_t> seq{ 0 };
			wchar_t dir[MAX_PATH] = {};
			GetTempPathW(MAX_PATH, dir);
			path = std::wstring(dir) + L"vp-face-stub-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
				std::to_wstring(++seq) + L".onnx";

			const int elemType = (kind == StubKind::NonFloatInt32Heads) ? 6 : 1;   // 6 = INT32, 1 = FLOAT
			static const char* const kNames[9] = {
				"cls_8", "cls_16", "cls_32", "obj_8", "obj_16", "obj_32", "bbox_8", "bbox_16", "bbox_32"
			};
			static const int kStrides[3] = { 8, 16, 32 };

			std::vector<std::vector<uint8_t>> inits;
			std::vector<std::vector<uint8_t>> nodes;
			std::vector<std::vector<uint8_t>> outs;

			if (kind == StubKind::InputDependentHeads)
			{
				AppendInputDependentHeads(kNames, kStrides, inits, nodes, outs);
				WriteModel(path, inits, nodes, outs);
				return;
			}

			// Keep "input" live under ORT_ENABLE_ALL via ReduceMean(input, keepdims=0) * 0.0 -> scalar zero.
			inits.push_back(OnnxWire::TensorFloats("z_mul", { 1 }, { 0.0f }));
			nodes.push_back(OnnxWire::Node("ReduceMean", { "input" }, { "rm" }, "n_rm", { OnnxWire::AttrInt("keepdims", 0) }));
			nodes.push_back(OnnxWire::Node("Mul", { "rm", "z_mul" }, { "zf" }, "n_zm"));
			std::string zSrc = "zf";
			if (elemType != 1)
			{
				nodes.push_back(OnnxWire::Node("Cast", { "zf" }, { "zc" }, "n_cast", { OnnxWire::AttrInt("to", elemType) }));
				zSrc = "zc";
			}

			for (int idx = 0; idx < 9; ++idx)
			{
				const int sIdx = idx % 3;
				const int cols = modelW / kStrides[sIdx], rows = modelH / kStrides[sIdx];
				const int64_t nAnch = (kind == StubKind::MismatchedHeadSize) ? 1 : int64_t(cols) * int64_t(rows);
				std::vector<int64_t> shape;
				if (idx < 6 && kind != StubKind::MismatchedHeadSize)
					shape = { nAnch };
				else if (kind == StubKind::MismatchedHeadSize)
					shape = { 1 };
				else
					shape = { nAnch, 4 };

				const std::string iname = "init_" + std::to_string(idx);
				if (elemType == 1)
				{
					size_t prod = 1;
					for (int64_t d : shape) prod *= size_t(d);
					std::vector<float> vals(prod, 0.0f);
					if (kind == StubKind::ValidTwoFaces && cols >= 4 && rows >= 3)
					{
						// Plant 1 face at stride 16 (r=1, c=1) and 1 face at stride 32 (r=0, c=cols-1).
						const size_t k16 = size_t(1) * size_t(modelW / 16) + 1u;
						if (idx == 1 && k16 < vals.size()) vals[k16] = 0.81f;     // cls_16 -> sqrt(0.81*1.0) = 0.90
						if (idx == 4 && k16 < vals.size()) vals[k16] = 1.0f;      // obj_16
						if (idx == 7 && 4u * k16 + 3u < vals.size())
						{
							vals[4u * k16 + 0u] = 0.5f; vals[4u * k16 + 1u] = 0.5f;
							vals[4u * k16 + 2u] = 0.4f; vals[4u * k16 + 3u] = 0.5f;
						}
						const int cols32 = modelW / 32;
						if (cols32 >= 2)
						{
							const size_t k32 = size_t(cols32 - 1);
							if (idx == 2 && k32 < vals.size()) vals[k32] = 0.64f; // cls_32 -> sqrt(0.64*1.0) = 0.80
							if (idx == 5 && k32 < vals.size()) vals[k32] = 1.0f;  // obj_32
							if (idx == 8 && 4u * k32 + 3u < vals.size())
							{
								vals[4u * k32 + 0u] = 0.25f; vals[4u * k32 + 1u] = 0.5f;
								vals[4u * k32 + 2u] = 0.2f; vals[4u * k32 + 3u] = 0.2f;
							}
						}
					}
					else if (kind == StubKind::ValidOverMaxFaces && sIdx == 0 && nAnch >= 36)
					{
						// Plant 35 (> kMaxFaces = 32) non-overlapping stride-8 boxes (4x4 px inside each 8x8 cell).
						for (size_t k = 0; k < 35u; ++k)
						{
							const float sc = 0.95f - 0.005f * float(k);
							if (idx == 0) vals[k] = sc * sc;
							if (idx == 3) vals[k] = 1.0f;
							if (idx == 6)
							{
								vals[4u * k + 0u] = 0.5f; vals[4u * k + 1u] = 0.5f;
								vals[4u * k + 2u] = -0.7f; vals[4u * k + 3u] = -0.7f;
							}
						}
					}
					inits.push_back(OnnxWire::TensorFloats(iname, shape, vals));
				}
				else
				{
					inits.push_back(OnnxWire::TensorZeros(iname, elemType, shape));
				}
				nodes.push_back(OnnxWire::Node("Add", { iname, zSrc }, { kNames[idx] }, "n_" + std::to_string(idx)));
				outs.push_back(OnnxWire::ValueInfo(kNames[idx], elemType, shape));
			}

			WriteModel(path, inits, nodes, outs);
		}

		~TempStubModel()
		{
			if (!path.empty())
				DeleteFileW(path.c_str());
		}

		TempStubModel(const TempStubModel&) = delete;
		TempStubModel& operator=(const TempStubModel&) = delete;

	private:
		// StubKind::InputDependentHeads: head = Sigmoid(Conv(input, W, B)) with kernel = stride = s (DependentLaw).
		static void AppendInputDependentHeads(const char* const* names, const int* strides, std::vector<std::vector<uint8_t>>& inits,
			std::vector<std::vector<uint8_t>>& nodes, std::vector<std::vector<uint8_t>>& outs)
		{
			for (int idx = 0; idx < 9; ++idx)
			{
				const int head = idx / 3, s = strides[idx % 3], m = DependentHeadChannels(head);
				std::vector<float> w(size_t(m) * 3u * size_t(s) * size_t(s));
				std::vector<float> b(static_cast<size_t>(m), 0.0f);
				for (int ch = 0; ch < m; ++ch)
				{
					std::fill(w.begin() + ptrdiff_t(ch) * 3 * s * s, w.begin() + ptrdiff_t(ch + 1) * 3 * s * s, DependentWeight(head, ch, s));
					b[size_t(ch)] = DependentLaw(head, ch).bias;
				}
				const std::string id = std::to_string(idx);
				inits.push_back(OnnxWire::TensorFloats("w_" + id, { m, 3, s, s }, w));
				inits.push_back(OnnxWire::TensorFloats("b_" + id, { m }, b));
				const std::vector<std::vector<uint8_t>> convAttrs = { OnnxWire::AttrInts("kernel_shape", { s, s }),
					OnnxWire::AttrInts("strides", { s, s }) };
				nodes.push_back(OnnxWire::Node("Conv", { "input", "w_" + id, "b_" + id }, { "conv_" + id }, "n_conv_" + id, convAttrs));
				nodes.push_back(OnnxWire::Node("Sigmoid", { "conv_" + id }, { names[idx] }, "n_sig_" + id));
				const std::string rows = "rows_" + std::to_string(s), cols = "cols_" + std::to_string(s);
				outs.push_back(OnnxWire::ValueInfo(names[idx], 1, { 1, m, 0, 0 }, { "", "", rows, cols }));
			}
		}

		static void WriteModel(const std::wstring& path, const std::vector<std::vector<uint8_t>>& inits,
			const std::vector<std::vector<uint8_t>>& nodes, const std::vector<std::vector<uint8_t>>& outs)
		{
			std::vector<uint8_t> graph;
			for (const auto& nd : nodes) OnnxWire::Append(graph, OnnxWire::FieldBytes(1, nd));
			OnnxWire::Append(graph, OnnxWire::FieldStr(2, "yunet_test_stub"));
			for (const auto& ini : inits) OnnxWire::Append(graph, OnnxWire::FieldBytes(5, ini));
			OnnxWire::Append(graph, OnnxWire::FieldBytes(11, OnnxWire::ValueInfo("input", 1, { 0, 3, 0, 0 }, { "N", "", "H", "W" })));
			for (const auto& o : outs) OnnxWire::Append(graph, OnnxWire::FieldBytes(12, o));

			std::vector<uint8_t> opset;
			OnnxWire::Append(opset, OnnxWire::FieldStr(1, ""));
			OnnxWire::Append(opset, OnnxWire::FieldVarint(2, 13u));

			std::vector<uint8_t> model;
			OnnxWire::Append(model, OnnxWire::FieldVarint(1, 7u));
			OnnxWire::Append(model, OnnxWire::FieldBytes(7, graph));
			OnnxWire::Append(model, OnnxWire::FieldBytes(8, opset));

			std::ofstream out(path, std::ios::binary | std::ios::trunc);
			out.write(reinterpret_cast<const char*>(model.data()), std::streamsize(model.size()));
		}
	};
}
