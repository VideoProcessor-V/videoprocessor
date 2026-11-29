// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Procedural fixtures for the face.mask tests (no footage, no committed pixels): a drawn face made of filled axis-aligned ellipses
// (hair, face, cheeks, brows, eye whites, pupils, nose, mouth) in BT.601 gray levels, box-blurred, written as 10-bit studio-range
// luma codes exactly as the SourceFrameTap delivers them (raw codes, msbShift 6). The same drawing, run through OpenCV 5.0's
// FaceDetectorYN with this unit's preprocessing, gave scores 0.909 / 0.895 for the two faces below (log 2026-11-29 10:3x).

#include <VP-V/core/LaneInterfaces.h>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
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
			v.luma = codes->data();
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
			const int y0 = std::max(0, int(std::floor(cy - b))), y1 = std::min(h_ - 1, int(std::ceil(cy + b)));
			const int x0 = std::max(0, int(std::floor(cx - a))), x1 = std::min(w_ - 1, int(std::ceil(cx + a)));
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
						sum += g_[size_t(y) * size_t(w_) + size_t(std::min(w_ - 1, std::max(0, x + k)))];
					t[size_t(y) * size_t(w_) + size_t(x)] = sum / n;
				}
			for (int y = 0; y < h_; ++y)
				for (int x = 0; x < w_; ++x)
				{
					double sum = 0;
					for (int k = -r; k <= r; ++k)
						sum += t[size_t(std::min(h_ - 1, std::max(0, y + k))) * size_t(w_) + size_t(x)];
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
				const double gray = std::min(255.0, std::max(0.0, g_[i]));
				(*p.codes)[i] = uint16_t(std::lround(64.0 + gray * 876.0 / 255.0));
			}
			return p;
		}
	private:
		int w_, h_;
		std::vector<double> g_;
	};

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

	// Repository paths from this file (tests run from the build output; the model and the runtime live in the source tree).
	inline std::wstring RepoRoot()
	{
		std::string f = __FILE__;   // <src dir>\VP-V\modules\input\source_analysis\face\tests\FaceFixture.h (the src dir may be spelled "src\X\..")
		std::replace(f.begin(), f.end(), '/', '\\');
		const size_t at = f.rfind("VP-V\\modules\\input\\source_analysis\\face\\");
		const std::string root = at == std::string::npos ? std::string() : f.substr(0, at) + "..";
		return std::wstring(root.begin(), root.end());
	}
	inline std::wstring RuntimeDir() { return RepoRoot() + L"\\3rdparty\\onnxruntime_directml\\x64"; }
	// The model: VP_FACE_MODEL (absolute path; the model is kept outside the source tree until its place in models\ is approved),
	// else models\face_detection_yunet_2026may.onnx of this tree. A missing model FAILS the tests that need it (never a skip).
	inline std::wstring ModelPath()
	{
		wchar_t buf[1024] = {};
		const DWORD n = GetEnvironmentVariableW(L"VP_FACE_MODEL", buf, DWORD(sizeof(buf) / sizeof(buf[0])));
		if (n > 0 && n < sizeof(buf) / sizeof(buf[0]))
			return std::wstring(buf, n);
		return RepoRoot() + L"\\models\\face_detection_yunet_2026may.onnx";
	}
}
