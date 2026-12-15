// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <VP-V/modules/repair/grain_split/ResidualCameraAlign.h>
#include <VP-V/modules/repair/grain_split/GrainCameraRefine.h>
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>
#include <libplacebo/d3d11.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/shaders/custom.h>

#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <random>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace
	{
		// Deterministic high-frequency residual texture so alignment errors show up clearly.
		float PatternAt(double x, double y)
		{
			return static_cast<float>(0.5 * std::sin(0.37 * x + 0.19 * y) + 0.5 * std::cos(0.29 * y - 0.13 * x));
		}

		CameraModel::CameraMotion MakeZoomRecord(int w, int h, int blockSize, double zoomScale, double tx, double ty, double conf)
		{
			CameraModel::CameraMotion m;
			m.seq = 10;
			m.valid = true;
			m.reason = CameraModel::Reason::Ok;
			m.confidence = conf;
			m.picture = { 0, 0, w, h };
			m.params.type = CameraModel::ModelType::Similarity;
			m.params.h[0] = zoomScale; m.params.h[1] = 0.0;       m.params.h[2] = tx;
			m.params.h[3] = 0.0;       m.params.h[4] = zoomScale; m.params.h[5] = ty;
			m.params.h[6] = 0.0;       m.params.h[7] = 0.0;       m.params.h[8] = 1.0;
			auto bd = std::make_shared<CameraModel::BlockData>();
			bd->gridW = w / blockSize;
			bd->gridH = h / blockSize;
			bd->blockSize = static_cast<double>(blockSize);
			bd->label.assign(static_cast<size_t>(bd->gridW) * static_cast<size_t>(bd->gridH),
				static_cast<uint8_t>(CameraModel::Label::Camera));
			m.blocks = bd;
			return m;
		}
	}

	TEST_CLASS(ResidualCameraAlignTests)
	{
	public:
		TEST_METHOD(OffSwitchIsByteIdenticalAndEmitsNoGlsl)
		{
			Assert::AreEqual(std::string(), ResidualCameraAlign::GlslText(false), L"off emits no GLSL text or define");
			const std::string onGlsl = ResidualCameraAlign::GlslText(true);
			Assert::IsTrue(onGlsl.find("VPU_RESIDUAL_CAMERA_ALIGN_VERSION") != std::string::npos);
			Assert::IsTrue(onGlsl.find("rca_prev_pixel") != std::string::npos);

			const int w = 64, h = 64, bs = 16;
			ResidualCameraAlign::Plane prev, cur, outOff, outAbsent;
			prev.Resize(w, h); cur.Resize(w, h);
			for (int y = 0; y < h; ++y)
				for (int x = 0; x < w; ++x)
				{
					prev.data[size_t(y) * w + x] = PatternAt(x + 0.5, y + 0.5);
					cur.data[size_t(y) * w + x] = PatternAt(x + 0.5 - 2.0, y + 0.5);
				}
			ResidualCameraAlign::BlockField bf;
			bf.gridW = w / bs; bf.gridH = h / bs; bf.blockSize = bs;
			bf.vx.assign(size_t(bf.gridW) * bf.gridH, 2.0f);
			bf.vy.assign(size_t(bf.gridW) * bf.gridH, 0.0f);
			bf.trusted.assign(size_t(bf.gridW) * bf.gridH, 1);

			CameraModel::CameraMotion rec = MakeZoomRecord(w, h, bs, 1.08, 3.0, -1.0, 0.95);
			CameraModel::Policy pol = CameraModel::PolicyFor(CameraModel::Consumer::ResidualStabilise);
			Assert::IsFalse(pol.enabled, L"ResidualStabilise preset defaults to OFF");
			CameraModel::BlendState st;
			st.Update(pol, &rec);

			ResidualCameraAlign::Settings s;
			s.alpha = 0.25f;
			const auto rOff = ResidualCameraAlign::AlignResidualFrame(pol, st, &rec, true, prev, cur, bf, s, outOff);
			const auto rNone = ResidualCameraAlign::AlignResidualFrame(pol, st, nullptr, false, prev, cur, bf, s, outAbsent);
			Assert::IsFalse(rOff.cameraWanted);
			Assert::IsFalse(rOff.cameraLate);
			Assert::AreEqual(int(ResidualCameraAlign::Variant::Uncompensated), int(rOff.variant));
			Assert::AreEqual(uint64_t(0), rOff.cameraPixels);
			Assert::AreEqual(0, std::memcmp(outOff.data.data(), outAbsent.data.data(), outOff.data.size() * sizeof(float)),
				L"off with record is byte-identical to absent P8");
		}

		TEST_METHOD(AbsentOrLateP8IsByteIdenticalAndFlagsCameraLate)
		{
			const int w = 64, h = 64, bs = 16;
			ResidualCameraAlign::Plane prev, cur, outRef, outLate;
			prev.Resize(w, h); cur.Resize(w, h);
			for (int y = 0; y < h; ++y)
				for (int x = 0; x < w; ++x)
				{
					prev.data[size_t(y) * w + x] = PatternAt(x + 0.5, y + 0.5);
					cur.data[size_t(y) * w + x] = PatternAt(x + 0.5, y + 0.5);
				}
			ResidualCameraAlign::BlockField bf;
			bf.gridW = w / bs; bf.gridH = h / bs; bf.blockSize = bs;
			bf.vx.assign(size_t(bf.gridW) * bf.gridH, 1.0f);
			bf.vy.assign(size_t(bf.gridW) * bf.gridH, -0.5f);
			bf.trusted.assign(size_t(bf.gridW) * bf.gridH, 1);

			CameraModel::Policy offPol = CameraModel::PolicyFor(CameraModel::Consumer::ResidualStabilise);
			CameraModel::Policy onPol = offPol;
			onPol.enabled = true;
			CameraModel::BlendState stOff, stOn;
			CameraModel::CameraMotion rec = MakeZoomRecord(w, h, bs, 1.05, 0.0, 0.0, 0.95);
			for (int i = 0; i < 6; ++i)
				stOn.Update(onPol, &rec);

			ResidualCameraAlign::Settings s;
			s.alpha = 0.2f;
			ResidualCameraAlign::AlignResidualFrame(offPol, stOff, nullptr, false, prev, cur, bf, s, outRef);
			const auto rLate = ResidualCameraAlign::AlignResidualFrame(onPol, stOn, &rec, false, prev, cur, bf, s, outLate);
			Assert::IsTrue(rLate.cameraWanted);
			Assert::IsTrue(rLate.cameraLate, L"late/absent P8 is visibly flagged");
			Assert::AreEqual(int(ResidualCameraAlign::Variant::Uncompensated), int(rLate.variant));
			Assert::AreEqual(0, std::memcmp(outRef.data.data(), outLate.data.data(), outRef.data.size() * sizeof(float)),
				L"absent P8 produces byte-identical output to uncompensated alignment");
		}

		TEST_METHOD(ZoomAlignmentTracksEveryPixelExactlyAndOutperformsBlockTranslation)
		{
			// Synthetic 1.15x zoom centred on a 128x128 frame: cur(p) = prev(H^{-1}(p)).
			// Block-constant translation (measured block-centre vector) has radial error across each 16x16 block;
			// ResidualCameraAlign aligns every pixel with exact H^{-1}(p), so alpha=0 reproduces cur accurately.
			const int w = 128, h = 128, bs = 16;
			const double zoom = 1.15;
			CameraModel::CameraMotion rec = MakeZoomRecord(w, h, bs, zoom, 0.0, 0.0, 0.96);
			const auto inv = ResidualCameraAlign::InvertModel(rec.params);
			Assert::IsTrue(inv.valid);

			ResidualCameraAlign::Plane prev, cur, outBlock, outCam;
			prev.Resize(w, h); cur.Resize(w, h);
			for (int y = 0; y < h; ++y)
				for (int x = 0; x < w; ++x)
				{
					const double fx = x + 0.5, fy = y + 0.5;
					prev.data[size_t(y) * w + x] = PatternAt(fx, fy);
					double px = 0.0, py = 0.0;
					Assert::IsTrue(ResidualCameraAlign::PrevPixelExact(inv, rec.picture, fx, fy, px, py));
					cur.data[size_t(y) * w + x] = PatternAt(px, py);
				}

			// Block-constant field: exact forward vector at each block centre, constant across the 16x16 block.
			ResidualCameraAlign::BlockField bf;
			bf.gridW = w / bs; bf.gridH = h / bs; bf.blockSize = bs;
			bf.vx.resize(size_t(bf.gridW) * bf.gridH);
			bf.vy.resize(size_t(bf.gridW) * bf.gridH);
			bf.trusted.assign(size_t(bf.gridW) * bf.gridH, 1);
			for (int by = 0; by < bf.gridH; ++by)
				for (int bx = 0; bx < bf.gridW; ++bx)
				{
					double cx = 0.0, cy = 0.0, dx = 0.0, dy = 0.0;
					CameraModel::BlockCentre(bx, by, bs, rec.picture, &cx, &cy);
					CameraModel::Displacement(rec.params, cx, cy, &dx, &dy);
					bf.vx[size_t(by) * bf.gridW + bx] = static_cast<float>(dx);
					bf.vy[size_t(by) * bf.gridW + bx] = static_cast<float>(dy);
				}

			CameraModel::Policy offPol = CameraModel::PolicyFor(CameraModel::Consumer::ResidualStabilise);
			CameraModel::Policy onPol = offPol;
			onPol.enabled = true;
			CameraModel::BlendState stOff, stOn;
			for (int i = 0; i < 6; ++i)
				stOn.Update(onPol, &rec);
			Assert::AreEqual(1.0, stOn.Weight(), 1e-9);

			ResidualCameraAlign::Settings s;
			s.alpha = 0.0f;               // pure warped previous residual vs true current residual
			s.grainGuardNearest = false;  // bilinear to isolate geometric alignment error
			ResidualCameraAlign::AlignResidualFrame(offPol, stOff, &rec, true, prev, cur, bf, s, outBlock);
			const auto rCam = ResidualCameraAlign::AlignResidualFrame(onPol, stOn, &rec, true, prev, cur, bf, s, outCam);
			Assert::AreEqual(int(ResidualCameraAlign::Variant::Camera), int(rCam.variant));
			Assert::AreEqual(uint64_t(w) * uint64_t(h), rCam.cameraPixels);

			// Measure interior RMS error (excluding outer border clamped taps).
			double errBlock = 0.0, errCam = 0.0;
			int count = 0;
			for (int y = 16; y < h - 16; ++y)
				for (int x = 16; x < w - 16; ++x)
				{
					const size_t i = size_t(y) * w + x;
					const double db = outBlock.data[i] - cur.data[i];
					const double dc = outCam.data[i] - cur.data[i];
					errBlock += db * db;
					errCam += dc * dc;
					++count;
				}
			const double rmsBlock = std::sqrt(errBlock / count);
			const double rmsCam = std::sqrt(errCam / count);
			Assert::IsTrue(rmsCam < 0.015, L"exact inverse zoom alignment tracks every pixel cleanly");
			Assert::IsTrue(rmsCam < rmsBlock * 0.25, L"exact zoom alignment substantially outperforms block-constant translation");
		}

		TEST_METHOD(ObjectAndOverlayBlocksKeepMeasuredResidualAlignment)
		{
			const int w = 64, h = 64, bs = 16;
			CameraModel::CameraMotion rec = MakeZoomRecord(w, h, bs, 1.10, 4.0, 0.0, 0.96);
			auto bd = std::make_shared<CameraModel::BlockData>(*rec.blocks);
			bd->label[0] = static_cast<uint8_t>(CameraModel::Label::Object);
			bd->label[1] = static_cast<uint8_t>(CameraModel::Label::Overlay);
			rec.blocks = bd;

			ResidualCameraAlign::Plane prev, cur, outRef, outCam;
			prev.Resize(w, h); cur.Resize(w, h);
			for (int y = 0; y < h; ++y)
				for (int x = 0; x < w; ++x)
				{
					prev.data[size_t(y) * w + x] = PatternAt(x + 0.5, y + 0.5);
					cur.data[size_t(y) * w + x] = 0.0f;
				}
			ResidualCameraAlign::BlockField bf;
			bf.gridW = w / bs; bf.gridH = h / bs; bf.blockSize = bs;
			bf.vx.assign(size_t(bf.gridW) * bf.gridH, 0.0f);
			bf.vy.assign(size_t(bf.gridW) * bf.gridH, 0.0f);
			bf.trusted.assign(size_t(bf.gridW) * bf.gridH, 1);

			CameraModel::Policy offPol = CameraModel::PolicyFor(CameraModel::Consumer::ResidualStabilise);
			CameraModel::Policy onPol = offPol;
			onPol.enabled = true;
			CameraModel::BlendState stOff, stOn;
			for (int i = 0; i < 6; ++i)
				stOn.Update(onPol, &rec);

			ResidualCameraAlign::Settings s;
			s.alpha = 0.0f;
			ResidualCameraAlign::AlignResidualFrame(offPol, stOff, &rec, true, prev, cur, bf, s, outRef);
			const auto r = ResidualCameraAlign::AlignResidualFrame(onPol, stOn, &rec, true, prev, cur, bf, s, outCam);
			Assert::AreEqual(uint64_t(2 * bs * bs), r.measuredPixels, L"Object and Overlay blocks keep measured path");
			for (int y = 0; y < bs; ++y)
				for (int x = 0; x < 2 * bs; ++x)
					Assert::AreEqual(outRef.data[size_t(y) * w + x], outCam.data[size_t(y) * w + x],
						L"Object and Overlay pixels are byte-identical to measured alignment");
		}

		TEST_METHOD(DegenerateOrSingularModelFallsBackVisiblyToUncompensated)
		{
			CameraModel::CameraMotion singular = MakeZoomRecord(64, 64, 16, 0.0, 0.0, 0.0, 0.96);
			Assert::IsFalse(ResidualCameraAlign::InvertModel(singular.params).valid, L"singular matrix rejected");

			ResidualCameraAlign::Plane prev, cur, out;
			prev.Resize(64, 64, 0.25f); cur.Resize(64, 64, 0.75f);
			ResidualCameraAlign::BlockField bf;
			bf.gridW = 4; bf.gridH = 4; bf.blockSize = 16.0;
			bf.vx.assign(16, 0.0f); bf.vy.assign(16, 0.0f); bf.trusted.assign(16, 1);
			CameraModel::Policy pol = CameraModel::PolicyFor(CameraModel::Consumer::ResidualStabilise);
			pol.enabled = true;
			CameraModel::BlendState st;
			for (int i = 0; i < 6; ++i) st.Update(pol, &singular);
			ResidualCameraAlign::Settings s;
			const auto r = ResidualCameraAlign::AlignResidualFrame(pol, st, &singular, true, prev, cur, bf, s, out);
			Assert::IsTrue(r.cameraLate, L"singular model triggers visible fallback");
			Assert::AreEqual(int(ResidualCameraAlign::Variant::Uncompensated), int(r.variant));
		}

		// S5-M1 part 2: Default grainGuardNearest = true preserves fine film grain variance under fractional half-pel
		// camera warps (dx = 0.5, dy = 0.5), whereas grainGuardNearest = false (same-input negative control) suffers
		// severe bilinear variance attenuation (~0.25x on 2D half-pel i.i.d. noise!).
		TEST_METHOD(DefaultGrainGuardNearestPreservesGrainVarianceOnHalfPelWarp)
		{
			const int w = 96, h = 96, bs = 16;
			CameraModel::CameraMotion rec = MakeZoomRecord(w, h, bs, 1.0, 0.5, 0.5, 0.98);

			ResidualCameraAlign::Plane prev, cur, outNearest, outBilinear;
			prev.Resize(w, h);
			cur.Resize(w, h, 0.0f);
			std::mt19937 rng(20261126u);
			std::normal_distribution<float> dist(0.0f, 3.0f);
			for (size_t i = 0; i < prev.data.size(); ++i)
				prev.data[i] = dist(rng);

			ResidualCameraAlign::BlockField bf;
			bf.gridW = w / bs; bf.gridH = h / bs; bf.blockSize = bs;
			bf.vx.assign(size_t(bf.gridW) * bf.gridH, 0.5f);
			bf.vy.assign(size_t(bf.gridW) * bf.gridH, 0.5f);
			bf.trusted.assign(size_t(bf.gridW) * bf.gridH, 1);

			CameraModel::Policy pol = CameraModel::PolicyFor(CameraModel::Consumer::ResidualStabilise);
			pol.enabled = true;
			CameraModel::BlendState st;
			for (int i = 0; i < 6; ++i)
				st.Update(pol, &rec);
			Assert::AreEqual(1.0, st.Weight(), 1e-9);

			// Default Settings{} has grainGuardNearest == true:
			ResidualCameraAlign::Settings sDefault;
			Assert::IsTrue(sDefault.grainGuardNearest, L"Settings::grainGuardNearest must default to true");
			sDefault.alpha = 0.0f;   // isolate pure warped previous residual energy
			ResidualCameraAlign::Settings sBilinear = sDefault;
			sBilinear.grainGuardNearest = false;

			const auto rNear = ResidualCameraAlign::AlignResidualFrame(pol, st, &rec, true, prev, cur, bf, sDefault, outNearest);
			const auto rBilin = ResidualCameraAlign::AlignResidualFrame(pol, st, &rec, true, prev, cur, bf, sBilinear, outBilinear);
			Assert::AreEqual(int(ResidualCameraAlign::Variant::Camera), int(rNear.variant));
			Assert::AreEqual(int(ResidualCameraAlign::Variant::Camera), int(rBilin.variant));

			auto interiorVariance = [&](const ResidualCameraAlign::Plane& p) -> double
			{
				double sum = 0.0, sum2 = 0.0;
				int n = 0;
				for (int y = 8; y < h - 8; ++y)
					for (int x = 8; x < w - 8; ++x)
					{
						const double v = p.At(x, y);
						sum += v;
						sum2 += v * v;
						++n;
					}
				const double mean = sum / n;
				return sum2 / n - mean * mean;
			};

			const double varIn = interiorVariance(prev);
			const double varNear = interiorVariance(outNearest);
			const double varBilin = interiorVariance(outBilinear);
			const double ratioNear = varNear / varIn;
			const double ratioBilin = varBilin / varIn;

			Assert::IsTrue(ratioNear >= 0.98 && ratioNear <= 1.02,
				(L"S5-M1: default grainGuardNearest=true must preserve grain variance on half-pel warp, got ratio=" +
					std::to_wstring(ratioNear)).c_str());
			Assert::IsTrue(ratioBilin < 0.65,
				(L"S5-M1 negative control: grainGuardNearest=false bilinear half-pel warp must attenuate grain variance < 0.65, got ratio=" +
					std::to_wstring(ratioBilin)).c_str());
		}

		// S5-M1 part 1: Compile and execute ResidualCameraAlign::GlslText(true) via pl_shader_custom on D3D11 WARP
		// against ResidualCameraAlign::PrevPixelExact on a non-symmetric translation + zoom + shear homography
		// (verifying both GLSL compilation and InvHomography::h[9] -> pl_var_mat3("rca_inv_h") convention parity).
		BEGIN_TEST_METHOD_ATTRIBUTE(GlslTextCompilesOnWarpAndMatchesPrevPixelExactOnNonSymmetricHomography)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GlslTextCompilesOnWarpAndMatchesPrevPixelExactOnNonSymmetricHomography)
		{
			struct ScopedPlLog
			{
				pl_log h = nullptr;
				explicit ScopedPlLog(pl_log p) : h(p) {}
				~ScopedPlLog() { if (h) pl_log_destroy(&h); }
				ScopedPlLog(const ScopedPlLog&) = delete;
				ScopedPlLog& operator=(const ScopedPlLog&) = delete;
			};
			struct ScopedPlD3d11
			{
				pl_d3d11 h = nullptr;
				explicit ScopedPlD3d11(pl_d3d11 p) : h(p) {}
				~ScopedPlD3d11() { if (h) pl_d3d11_destroy(&h); }
				ScopedPlD3d11(const ScopedPlD3d11&) = delete;
				ScopedPlD3d11& operator=(const ScopedPlD3d11&) = delete;
			};
			struct ScopedPlDispatch
			{
				pl_dispatch h = nullptr;
				explicit ScopedPlDispatch(pl_dispatch p) : h(p) {}
				~ScopedPlDispatch() { if (h) pl_dispatch_destroy(&h); }
				ScopedPlDispatch(const ScopedPlDispatch&) = delete;
				ScopedPlDispatch& operator=(const ScopedPlDispatch&) = delete;
			};
			struct ScopedPlTex
			{
				pl_gpu gpu = nullptr;
				pl_tex tex = nullptr;
				ScopedPlTex(pl_gpu g, pl_tex t) : gpu(g), tex(t) {}
				~ScopedPlTex() { if (gpu && tex) pl_tex_destroy(gpu, &tex); }
				ScopedPlTex(const ScopedPlTex&) = delete;
				ScopedPlTex& operator=(const ScopedPlTex&) = delete;
			};

			pl_log_params lp{};
			lp.log_level = PL_LOG_NONE;
			ScopedPlLog log(pl_log_create(PL_API_VER, &lp));
			Assert::IsNotNull(log.h);
			const pl_d3d11_params d3dParams = ExtendedRangeGpuProbe::TestDeviceParams();
			ScopedPlD3d11 d3d(pl_d3d11_create(log.h, &d3dParams));
			Assert::IsNotNull(d3d.h, L"Could not create D3D11 WARP device");
			pl_gpu gpu = d3d.h->gpu;
			ScopedPlDispatch dispatch(pl_dispatch_create(log.h, gpu));
			Assert::IsNotNull(dispatch.h);

			const int w = 64, h = 48;
			CameraModel::CameraMotion rec;
			rec.seq = 21;
			rec.valid = true;
			rec.reason = CameraModel::Reason::Ok;
			rec.confidence = 0.98;
			rec.picture = { 0, 0, w, h };
			rec.params.type = CameraModel::ModelType::Affine;
			// Non-symmetric affine/homography: zoom 1.12, shear +0.08/-0.05, translation (+3.5, -2.25) px!
			rec.params.h[0] = 1.12;  rec.params.h[1] = 0.08;  rec.params.h[2] = 3.50;
			rec.params.h[3] = -0.05; rec.params.h[4] = 1.07;  rec.params.h[5] = -2.25;
			rec.params.h[6] = 0.001; rec.params.h[7] = -0.0005; rec.params.h[8] = 1.0;

			const ResidualCameraAlign::InvHomography inv = ResidualCameraAlign::InvertModel(rec.params);
			Assert::IsTrue(inv.valid, L"non-symmetric homography must invert cleanly");

			float invMat3[9]{};
			for (int i = 0; i < 9; ++i)
				invMat3[i] = static_cast<float>(inv.h[i]);
			const float picCentre[2] = { static_cast<float>(rec.picture.CentreX()), static_cast<float>(rec.picture.CentreY()) };
			const float camWeight = 0.75f;

			const pl_fmt fmt32 = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			Assert::IsNotNull(fmt32);
			pl_tex_params tp{};
			tp.w = w; tp.h = h; tp.format = fmt32; tp.renderable = true; tp.host_readable = true;
			ScopedPlTex target(gpu, pl_tex_create(gpu, &tp));
			Assert::IsNotNull(target.tex);

			const std::string header = ResidualCameraAlign::GlslText(true);
			const pl_shader_var vars[3] = {
				{ pl_var_vec2("u_pic_centre"), picCentre, true },
				{ pl_var_float("u_cam_weight"), &camWeight, true },
				{ pl_var_mat3("u_inv_h"), invMat3, true },
			};
			pl_custom_shader cs{};
			cs.description = "ResidualCameraAlign::GlslText(true) WARP parity";
			cs.header = header.c_str();
			cs.variables = vars;
			cs.num_variables = 3;
			cs.input = PL_SHADER_SIG_NONE;
			cs.output = PL_SHADER_SIG_COLOR;
			cs.body = R"GLSL(
				vec2 p = gl_FragCoord.xy;
				vec2 meas = p - vec2(1.0, -0.5);
				bool is_cam = !(p.x < 16.0 && p.y < 16.0);
				bool used_cam = false;
				vec2 out_prev = rca_prev_pixel(p, u_pic_centre, meas, is_cam, u_cam_weight, u_inv_h, used_cam);
				color = vec4(out_prev.x, out_prev.y, used_cam ? 1.0 : 0.0, 1.0);
			)GLSL";

			pl_shader sh = pl_dispatch_begin(dispatch.h);
			const bool compiled = pl_shader_custom(sh, &cs);
			pl_dispatch_params dpOut{};
			dpOut.shader = &sh;
			dpOut.target = target.tex;
			const bool dispatched = compiled && pl_dispatch_finish(dispatch.h, &dpOut);
			pl_gpu_finish(gpu);

			Assert::IsTrue(compiled && dispatched, L"ResidualCameraAlign::GlslText(true) failed to compile or dispatch on WARP");

			std::vector<float> rgba(static_cast<size_t>(w) * h * 4u, 0.0f);
			pl_tex_transfer_params dl{};
			dl.tex = target.tex;
			dl.ptr = rgba.data();
			Assert::IsTrue(pl_tex_download(gpu, &dl));

			// 1. Non-camera block negative control (top-left 16x16 where is_cam == false): returns measured_prev untouched:
			{
				const int x = 4, y = 4;
				const size_t idx = (static_cast<size_t>(y) * w + x) * 4u;
				Assert::AreEqual(0.0f, rgba[idx + 2], 1e-6f, L"is_camera_block=false must set used_camera=false");
				Assert::AreEqual(static_cast<float>(x + 0.5 - 1.0), rgba[idx + 0], 1e-4f);
				Assert::AreEqual(static_cast<float>(y + 0.5 + 0.5), rgba[idx + 1], 1e-4f);
			}

			// 2. Camera blocks: GPU rca_prev_pixel MUST match CPU PrevPixelExact + mix(measured, camPrev, camWeight) within 1e-3 px!
			double maxCoordErr = 0.0;
			for (int y = 0; y < h; ++y)
			{
				for (int x = 0; x < w; ++x)
				{
					if (x < 16 && y < 16) continue;
					const double fx = x + 0.5, fy = y + 0.5;
					const double measX = fx - 1.0, measY = fy + 0.5;
					double camX = measX, camY = measY;
					Assert::IsTrue(ResidualCameraAlign::PrevPixelExact(inv, rec.picture, fx, fy, camX, camY));
					const double expX = (1.0 - camWeight) * measX + camWeight * camX;
					const double expY = (1.0 - camWeight) * measY + camWeight * camY;
					const size_t idx = (static_cast<size_t>(y) * w + x) * 4u;
					Assert::AreEqual(1.0f, rgba[idx + 2], 1e-5f, L"camera block must set used_camera=true");
					maxCoordErr = (std::max)(maxCoordErr, std::fabs(static_cast<double>(rgba[idx + 0]) - expX));
					maxCoordErr = (std::max)(maxCoordErr, std::fabs(static_cast<double>(rgba[idx + 1]) - expY));
				}
			}
			Assert::IsTrue(maxCoordErr < 1e-3,
				(L"S5-M1: GlslText(true) rca_prev_pixel diverged from CPU PrevPixelExact on non-symmetric homography (row-vs-column-major mat3 bug!): maxCoordErr=" +
					std::to_wstring(maxCoordErr)).c_str());
		}

		// GLV-10 regression test (CPU):
		//   1) Non-finite (NaN / +-Inf) and huge (1e30f) motion vectors, non-finite pixel coordinates in PrevPixelExact,
		//      and non-finite prev/cur residual samples never trigger float->int UB or leak NaN/Inf into out.data.
		//   2) Letterbox active picture bounds [pic.x0, pic.x1) x [pic.y0, pic.y1) clamp prev-frame sampling in both
		//      nearest and bilinear modes so camera warps near letterbox borders never pull bar garbage into active pixels
		//      (with a same-input full-frame picture negative control proving bar leakage without picture clamping).
		TEST_METHOD(NonFiniteVectorsAndLetterboxPictureBoundsStayFiniteAndClamped)
		{
			const float nanF = std::numeric_limits<float>::quiet_NaN();
			const float infF = std::numeric_limits<float>::infinity();
			const double nanD = std::numeric_limits<double>::quiet_NaN();
			const double infD = std::numeric_limits<double>::infinity();

			// (1) PrevPixelExact rejects non-finite input coordinates cleanly.
			CameraModel::CameraMotion rec = MakeZoomRecord(64, 64, 16, 1.05, 1.5, -1.0, 0.98);
			const ResidualCameraAlign::InvHomography inv = ResidualCameraAlign::InvertModel(rec.params);
			Assert::IsTrue(inv.valid);
			double pxOut = -7.0, pyOut = -9.0;
			Assert::IsFalse(ResidualCameraAlign::PrevPixelExact(inv, rec.picture, nanD, 12.0, pxOut, pyOut));
			Assert::IsFalse(ResidualCameraAlign::PrevPixelExact(inv, rec.picture, 12.0, infD, pxOut, pyOut));
			const CameraModel::CameraMotion zoomOutRec = MakeZoomRecord(64, 64, 16, 0.5, 1.5, -1.0, 0.98);
			const ResidualCameraAlign::InvHomography invZoomOut = ResidualCameraAlign::InvertModel(zoomOutRec.params);
			Assert::IsTrue(invZoomOut.valid);
			Assert::IsFalse(ResidualCameraAlign::PrevPixelExact(invZoomOut, zoomOutRec.picture, 1.0e308, 1.0e308, pxOut, pyOut));

			// AlignResidualFrame sanitizes NaN / +-Inf / 1e30f vectors and NaN prev/cur samples on both nearest and bilinear.
			ResidualCameraAlign::Plane prev, cur, outNear, outBilin;
			prev.Resize(64, 64, 2.0f);
			cur.Resize(64, 64, 4.0f);
			prev.data[10] = nanF;
			prev.data[99] = infF;
			cur.data[20] = nanF;
			cur.data[140] = -infF;

			ResidualCameraAlign::BlockField bf;
			bf.gridW = 4;
			bf.gridH = 4;
			bf.blockSize = 16.0;
			bf.vx.assign(16, 0.0f);
			bf.vy.assign(16, 0.0f);
			bf.trusted.assign(16, 1);
			bf.vx[0] = nanF;
			bf.vy[1] = infF;
			bf.vx[2] = -infF;
			bf.vy[3] = 1.0e30f;
			bf.vx[4] = -1.0e30f;
			auto mutBlocks = std::make_shared<CameraModel::BlockData>(*rec.blocks);
			mutBlocks->label[0] = static_cast<uint8_t>(CameraModel::Label::Object);
			mutBlocks->label[1] = static_cast<uint8_t>(CameraModel::Label::Object);
			mutBlocks->label[2] = static_cast<uint8_t>(CameraModel::Label::Object);
			mutBlocks->label[3] = static_cast<uint8_t>(CameraModel::Label::Object);
			mutBlocks->label[4] = static_cast<uint8_t>(CameraModel::Label::Object);
			rec.blocks = mutBlocks;

			CameraModel::Policy pol = CameraModel::PolicyFor(CameraModel::Consumer::ResidualStabilise);
			pol.enabled = true;
			CameraModel::BlendState st;
			for (int i = 0; i < 6; ++i)
				st.Update(pol, &rec);

			ResidualCameraAlign::Settings sNear;
			sNear.grainGuardNearest = true;
			sNear.alpha = 0.25f;
			ResidualCameraAlign::Settings sBilin = sNear;
			sBilin.grainGuardNearest = false;

			const auto r1 = ResidualCameraAlign::AlignResidualFrame(pol, st, &rec, true, prev, cur, bf, sNear, outNear);
			const auto r2 = ResidualCameraAlign::AlignResidualFrame(pol, st, &rec, true, prev, cur, bf, sBilin, outBilin);
			Assert::IsFalse(r1.badShape);
			Assert::IsFalse(r2.badShape);
			for (size_t i = 0; i < outNear.data.size(); ++i)
			{
				Assert::IsTrue(CameraModel::IsFiniteBits(static_cast<double>(outNear.data[i])),
					L"GLV-10: nearest AlignResidualFrame output must be strictly finite");
				Assert::IsTrue(CameraModel::IsFiniteBits(static_cast<double>(outBilin.data[i])),
					L"GLV-10: bilinear AlignResidualFrame output must be strictly finite");
			}

			// (2) Letterbox active picture [0, 16, 64, 48) clamps prev sampling away from top/bottom bar sentinels.
			CameraModel::CameraMotion lbRec = MakeZoomRecord(64, 64, 16, 1.0, 0.0, 4.0, 0.98);
			lbRec.picture = { 0, 16, 64, 48 };
			CameraModel::CameraMotion unmaskedRec = lbRec;
			unmaskedRec.picture = { 0, 0, 64, 64 };

			ResidualCameraAlign::Plane lbPrev, lbCur, lbOutNear, lbOutBilin, lbOutUnmasked;
			lbPrev.Resize(64, 64, 10.0f);
			lbCur.Resize(64, 64, 10.0f);
			for (int y = 0; y < 64; ++y)
			{
				if (y < 16 || y >= 48)
				{
					for (int x = 0; x < 64; ++x)
						lbPrev.data[static_cast<size_t>(y) * 64u + static_cast<size_t>(x)] = 500.0f;
				}
			}

			ResidualCameraAlign::BlockField lbField;
			lbField.gridW = 4;
			lbField.gridH = 4;
			lbField.blockSize = 16.0;
			lbField.vx.assign(16, 0.0f);
			lbField.vy.assign(16, 4.0f);
			lbField.trusted.assign(16, 1);

			ResidualCameraAlign::Settings sPurePrev;
			sPurePrev.alpha = 0.0f;
			sPurePrev.grainGuardNearest = true;
			ResidualCameraAlign::Settings sPurePrevBilin = sPurePrev;
			sPurePrevBilin.grainGuardNearest = false;

			ResidualCameraAlign::AlignResidualFrame(pol, st, &lbRec, true, lbPrev, lbCur, lbField, sPurePrev, lbOutNear);
			ResidualCameraAlign::AlignResidualFrame(pol, st, &lbRec, true, lbPrev, lbCur, lbField, sPurePrevBilin, lbOutBilin);
			ResidualCameraAlign::AlignResidualFrame(pol, st, &unmaskedRec, true, lbPrev, lbCur, lbField, sPurePrev, lbOutUnmasked);

			for (int y = 16; y < 48; ++y)
			{
				for (int x = 0; x < 64; ++x)
				{
					Assert::AreEqual(10.0f, lbOutNear.At(x, y), 1e-5f,
						L"GLV-10: active letterbox picture must clamp nearest warp to active picture border");
					Assert::AreEqual(10.0f, lbOutBilin.At(x, y), 1e-5f,
						L"GLV-10: active letterbox picture must clamp bilinear warp to active picture border");
				}
			}
			// Negative control: unmasked picture {0, 0, 64, 64} pulls 500.0f top-bar sentinel into y = 16..19.
			Assert::AreEqual(500.0f, lbOutUnmasked.At(32, 16), 1e-5f,
				L"negative control: unmasked full-frame picture pulls top-bar sentinel into active row 16");
		}
	
		BEGIN_TEST_METHOD_ATTRIBUTE(GrainCameraRefineGlslCompilesOnWarpAndMatchesCpuAcrossTrustNanAndDisabled)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GrainCameraRefineGlslCompilesOnWarpAndMatchesCpuAcrossTrustNanAndDisabled)
		{
			struct ScopedPlLog
			{
				pl_log h = nullptr;
				explicit ScopedPlLog(pl_log p) : h(p) {}
				~ScopedPlLog() { if (h) pl_log_destroy(&h); }
				ScopedPlLog(const ScopedPlLog&) = delete;
				ScopedPlLog& operator=(const ScopedPlLog&) = delete;
			};
			struct ScopedPlD3d11
			{
				pl_d3d11 h = nullptr;
				explicit ScopedPlD3d11(pl_d3d11 p) : h(p) {}
				~ScopedPlD3d11() { if (h) pl_d3d11_destroy(&h); }
				ScopedPlD3d11(const ScopedPlD3d11&) = delete;
				ScopedPlD3d11& operator=(const ScopedPlD3d11&) = delete;
			};
			struct ScopedPlDispatch
			{
				pl_dispatch h = nullptr;
				explicit ScopedPlDispatch(pl_dispatch p) : h(p) {}
				~ScopedPlDispatch() { if (h) pl_dispatch_destroy(&h); }
				ScopedPlDispatch(const ScopedPlDispatch&) = delete;
				ScopedPlDispatch& operator=(const ScopedPlDispatch&) = delete;
			};
			struct ScopedPlTex
			{
				pl_gpu gpu = nullptr;
				pl_tex tex = nullptr;
				ScopedPlTex(pl_gpu g, pl_tex t) : gpu(g), tex(t) {}
				~ScopedPlTex() { if (gpu && tex) pl_tex_destroy(gpu, &tex); }
				ScopedPlTex(const ScopedPlTex&) = delete;
				ScopedPlTex& operator=(const ScopedPlTex&) = delete;
			};

			pl_log_params lp{};
			lp.log_level = PL_LOG_NONE;
			ScopedPlLog log(pl_log_create(PL_API_VER, &lp));
			Assert::IsNotNull(log.h);
			const pl_d3d11_params d3dParams = ExtendedRangeGpuProbe::TestDeviceParams();
			ScopedPlD3d11 d3d(pl_d3d11_create(log.h, &d3dParams));
			Assert::IsNotNull(d3d.h, L"Could not create D3D11 WARP device");
			pl_gpu gpu = d3d.h->gpu;
			ScopedPlDispatch dispatch(pl_dispatch_create(log.h, gpu));
			Assert::IsNotNull(dispatch.h);

			Assert::AreEqual(std::string(), GrainCameraRefine::GlslText(false), L"GlslText(false) emits empty string");

			constexpr int gw = 4, gh = 3, bs = 16;
			constexpr size_t nBlk = static_cast<size_t>(gw * gh);
			CameraModel::CameraMotion rec;
			rec.seq = 31;
			rec.valid = true;
			rec.reason = CameraModel::Reason::Ok;
			rec.confidence = 0.775; // partial smoothstep weight (~0.844) on first update capped by rateLimit=0.25 -> weight < 1.0 exercises Blend!
			rec.picture = { 0, 0, gw * bs, gh * bs };
			auto bd = std::make_shared<CameraModel::BlockData>();
			bd->gridW = gw;
			bd->gridH = gh;
			bd->blockSize = static_cast<double>(bs);
			bd->absThresholdPx = 0.75f;
			bd->relThreshold = 0.10f;
			bd->label.assign(nBlk, static_cast<uint8_t>(CameraModel::Label::Camera));
			bd->modelX.resize(nBlk, 0.0f);
			bd->modelY.resize(nBlk, 0.0f);
			bd->resX.assign(nBlk, 0.1f);
			bd->resY.assign(nBlk, 0.0f);

			std::vector<float> camTexels(nBlk * 4u, 0.0f);
			for (int by = 0; by < gh; ++by)
			{
				for (int bx = 0; bx < gw; ++bx)
				{
					const size_t idx = static_cast<size_t>(by * gw + bx);
					bd->modelX[idx] = 6.0f + 1.5f * static_cast<float>(bx);
					bd->modelY[idx] = -3.0f + 1.25f * static_cast<float>(by);
					if (by == 1 && (bx == 0 || bx == 1))
						bd->label[idx] = static_cast<uint8_t>(CameraModel::Label::Object);
					else if (by == 2 && bx == 3)
						bd->label[idx] = static_cast<uint8_t>(CameraModel::Label::Overlay);
					camTexels[idx * 4u + 0u] = bd->modelX[idx];
					camTexels[idx * 4u + 1u] = bd->modelY[idx];
					camTexels[idx * 4u + 2u] = 0.1f;
					camTexels[idx * 4u + 3u] = static_cast<float>(bd->label[idx]);
				}
			}
			rec.blocks = bd;

			const float nanF = std::numeric_limits<float>::quiet_NaN();
			const float infF = std::numeric_limits<float>::infinity();
			// Per-block `todays` vectors covering trusted, untrusted (0,0), NaN, +Inf/-Inf on both Camera and Object/Overlay blocks:
			std::vector<float> todaysRgba(nBlk * 4u, 0.0f);
			auto setTodays = [&](int bx, int by, float tx, float ty) {
				const size_t idx = static_cast<size_t>(by * gw + bx);
				todaysRgba[idx * 4u + 0u] = tx;
				todaysRgba[idx * 4u + 1u] = ty;
			};
			setTodays(0, 0, 4.0f, -2.0f);     // trusted Camera
			setTodays(1, 0, 0.0f, 0.0f);      // untrusted Camera
			setTodays(2, 0, nanF, -1.5f);     // NaN on Camera -> sanitized to (0, 0) before Blend!
			setTodays(3, 0, infF, -infF);     // +-Inf on Camera -> sanitized to (0, 0) before Blend!
			setTodays(0, 1, 3.25f, 1.75f);    // trusted Object -> uncompensated (c - todays)
			setTodays(1, 1, nanF, infF);      // NaN/+Inf on Object -> uncompensated, sanitized to c
			setTodays(2, 1, -2.5f, 0.5f);     // trusted Camera
			setTodays(3, 1, 0.0f, 0.0f);      // untrusted Camera
			setTodays(0, 2, 1.0f, -1.0f);     // trusted Camera
			setTodays(1, 2, -infF, 2.0f);     // -Inf on Camera
			setTodays(2, 2, 0.5f, nanF);      // NaN.y on Camera
			setTodays(3, 2, 2.25f, -0.75f);   // trusted Overlay -> uncompensated (c - todays)

			const pl_fmt fmtSampled = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32, PL_FMT_CAP_SAMPLEABLE);
			const pl_fmt fmtTarget = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			Assert::IsNotNull(fmtSampled);
			Assert::IsNotNull(fmtTarget);

			pl_tex_params tpCam{};
			tpCam.w = gw; tpCam.h = gh; tpCam.format = fmtSampled; tpCam.sampleable = true; tpCam.initial_data = camTexels.data();
			ScopedPlTex camTex(gpu, pl_tex_create(gpu, &tpCam));
			Assert::IsNotNull(camTex.tex);

			pl_tex_params tpTodays{};
			tpTodays.w = gw; tpTodays.h = gh; tpTodays.format = fmtSampled; tpTodays.sampleable = true; tpTodays.initial_data = todaysRgba.data();
			ScopedPlTex todaysTex(gpu, pl_tex_create(gpu, &tpTodays));
			Assert::IsNotNull(todaysTex.tex);

			pl_tex_params tpOut{};
			tpOut.w = gw; tpOut.h = gh; tpOut.format = fmtTarget; tpOut.renderable = true; tpOut.host_readable = true;
			ScopedPlTex target(gpu, pl_tex_create(gpu, &tpOut));
			Assert::IsNotNull(target.tex);

			const std::string header = std::string(CameraModel::CameraFieldVectorGlsl()) + "\n" + GrainCameraRefine::GlslText(true);

			// Test 3 modes: (0) Blend weight = 0.50 (2 updates at rateLimit=0.25), (1) Full Model weight = 1.0 (confidence=0.98, 6 updates), (2) camera_enabled = 0 (camera_usable = 0 negative control).
			for (int mode = 0; mode < 3; ++mode)
			{
				CameraModel::Policy pol = CameraModel::PolicyFor(CameraModel::Consumer::GrainMap);
				pol.enabled = (mode != 2);
				CameraModel::BlendState st;
				CameraModel::CameraMotion modeRec = rec;
				if (mode == 0)
				{
					modeRec.confidence = 0.98;
					st.Update(pol, &modeRec);
					st.Update(pol, &modeRec); // weight == 0.50 (Choice::Blend)
				}
				else if (mode == 1)
				{
					modeRec.confidence = 0.98;
					for (int u = 0; u < 6; ++u)
						st.Update(pol, &modeRec); // weight == 1.00 (Choice::Model)
				}
				const CameraModel::AccessorConstants ak = CameraModel::MakeAccessorConstants(pol, st, &modeRec);
				if (mode == 2)
					Assert::AreEqual(0, ak.enabled, L"disabled policy produces camera_enabled == 0");
				else
					Assert::AreEqual(1, ak.enabled, L"enabled policy produces camera_enabled == 1");

				const int camEnabled = ak.enabled;
				const float camWeight = ak.weight;
				const int camPrefer = ak.prefer;
				const float camAbsThr = ak.absThr;
				const float camRelThr = ak.relThr;
				const int camGrid[2] = { gw, gh };

				pl_shader_desc descs[2]{};
				descs[0].desc.name = "camera_model";
				descs[0].desc.type = PL_DESC_SAMPLED_TEX;
				descs[0].binding.object = camTex.tex;
				descs[1].desc.name = "u_todays_tex";
				descs[1].desc.type = PL_DESC_SAMPLED_TEX;
				descs[1].binding.object = todaysTex.tex;

				const pl_shader_var vars[6] = {
					{ pl_var_int("camera_enabled"), &camEnabled, true },
					{ pl_var_float("camera_weight"), &camWeight, true },
					{ pl_var_int("camera_prefer"), &camPrefer, true },
					{ pl_var_float("camera_abs_thr"), &camAbsThr, true },
					{ pl_var_float("camera_rel_thr"), &camRelThr, true },
					{ pl_var_ivec2("camera_grid"), camGrid, true },
				};

				pl_custom_shader cs{};
				cs.description = "GrainCameraRefine::GlslText(true) + CameraFieldVectorGlsl WARP test";
				cs.header = header.c_str();
				cs.descriptors = descs;
				cs.num_descriptors = 2;
				cs.variables = vars;
				cs.num_variables = 6;
				cs.input = PL_SHADER_SIG_NONE;
				cs.output = PL_SHADER_SIG_COLOR;
				cs.body = R"GLSL(
					ivec2 b = ivec2(gl_FragCoord.xy);
					vec2 c = (vec2(b) + vec2(0.5)) * 16.0;
					vec2 todays = texelFetch(u_todays_tex, b, 0).xy;
					bool comp = false;
					vec2 prevC = gcr_prev_centre(b, c, todays, comp);
					color = vec4(prevC.x, prevC.y, comp ? 1.0 : 0.0, 1.0);
				)GLSL";

				pl_shader sh = pl_dispatch_begin(dispatch.h);
				const bool compiled = pl_shader_custom(sh, &cs);
				pl_dispatch_params dpOut{};
				dpOut.shader = &sh;
				dpOut.target = target.tex;
				const bool dispatched = compiled && pl_dispatch_finish(dispatch.h, &dpOut);
				pl_gpu_finish(gpu);
				Assert::IsTrue(compiled && dispatched, L"CameraFieldVectorGlsl + GrainCameraRefine::GlslText(true) must compile and run on WARP");

				std::vector<float> rgba(nBlk * 4u, 0.0f);
				pl_tex_transfer_params dl{};
				dl.tex = target.tex;
				dl.ptr = rgba.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl));

				for (int by = 0; by < gh; ++by)
				{
					for (int bx = 0; bx < gw; ++bx)
					{
						const size_t idx = static_cast<size_t>(by * gw + bx);
						const float rawTx = todaysRgba[idx * 4u + 0u];
						const float rawTy = todaysRgba[idx * 4u + 1u];
						const bool bothFinite = CameraModel::IsFiniteBits(static_cast<double>(rawTx)) &&
							CameraModel::IsFiniteBits(static_cast<double>(rawTy));
						float tx = bothFinite ? rawTx : 0.0f;
						float ty = bothFinite ? rawTy : 0.0f;
						bool expComp = false;
						if (CameraModel::ModelUsable(pol, &modeRec))
						{
							float ox = tx, oy = ty;
							const CameraModel::Choice ch = CameraModel::FieldVector(pol, st, &modeRec, bx, by, false, tx, ty, ox, oy);
							if ((ch == CameraModel::Choice::Model || ch == CameraModel::Choice::Blend) &&
								CameraModel::IsFiniteBits(static_cast<double>(ox)) && CameraModel::IsFiniteBits(static_cast<double>(oy)))
							{
								expComp = true;
								tx = ox;
								ty = oy;
							}
						}
						const float cx = (static_cast<float>(bx) + 0.5f) * 16.0f;
						const float cy = (static_cast<float>(by) + 0.5f) * 16.0f;
						Assert::IsTrue(CameraModel::IsFiniteBits(static_cast<double>(rgba[idx * 4u + 0u])) &&
							CameraModel::IsFiniteBits(static_cast<double>(rgba[idx * 4u + 1u])),
							L"gcr_prev_centre output must remain strictly finite under NaN/Inf todays vectors");
						Assert::AreEqual(expComp ? 1.0f : 0.0f, rgba[idx * 4u + 2u], 1e-6f, L"gcr_prev_centre compensated flag mismatch");
						Assert::AreEqual(cx - tx, rgba[idx * 4u + 0u], 1e-4f, L"gcr_prev_centre.x CPU/GPU parity");
						Assert::AreEqual(cy - ty, rgba[idx * 4u + 1u], 1e-4f, L"gcr_prev_centre.y CPU/GPU parity");
					}
				}
			}
		}
	};
}
