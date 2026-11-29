// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// A5 (W6 fix round): the debander's before/after record on real footage (repair HIGH-1, OD 11-15 11:11) and the
// evaluation of the provisional tier-Low deband_vp=auto default (OD 11-29 (2)). TEST-ONLY bench support.
//
// The bench runs the REAL W6 debander (VpDebander::Module, no copy) on decoded real frames prepared by
// tools/eval/a5_deband_eval.py, in the renderer's v210 entrance format (r16 Y + rg16 CbCr 4:2:2, 10-bit << 6,
// BT.709 limited; GpuCaptureUnpack.cpp:38-41, CaptureExtension.cpp:417-418), with these arms:
//   W1  the fc757b1bc law (A5Fc757Oracle.h, test-only oracle)              memo absent
//   L0  W6 debander, memo absent: its own low band + own tensor, no JND    (the accepted "before", lead 11-29)
//   L1  W6 debander, memo serving P11 + P12 but NOT P10: own low band, shared tensor / JND (isolates the P10 base)
//   L2  W6 debander, memo serving P13 + P10/P10c (the real owner fill) + P11 + P12: production
//   LP  libplacebo's deband as the host builds it for deband auto or deband_strength default:
//       pl_deband_default_params with grain 0 (LibplaceboRenderParameters.cpp:265-292, :380-388), per plane
//   LPL2 LP applied to L2's output (shipped cfg on SDR: VP's debander, then libplacebo's; DebandYieldsToVp false)
// at the Low threshold (deband_vp auto: Strength of the monitor reading, EntrancePlanner.inl:253-268) and the Mid
// threshold (deband_vp on: max(auto, 1.5 8-bit steps), EntrancePlanner.inl:269-270).
// P11 / P12 come from their CPU twins (RegionEvidence::ComputeFrame, LightLevel::Blocks::Compute with the default
// SDR LUT), packed as the lane's textures; the debander reads them through the memo exactly as it reads the lane's.
// The auto threshold comes from the real SourceResolutionMonitor fed on the CPU (SourceIdStreamingEvalTests pattern).
// Never committed: pixels (inputs and outputs live in the job's scratch folder).
#pragma once
#include <VP-V/modules/repair/deband/VpDebander.h>
#include <VP-V/modules/repair/deband/tests/A5Fc757Oracle.h>
#include <VP-V/modules/control/skeleton/gpu/OwnerGpuDevice.h>
#include <VP-V/modules/input/capture/SourcePlanes.h>
#include <VP-V/modules/input/source_analysis/SourceResolutionDetector.h>
#include <VP-V/modules/input/source_analysis/SourceResolutionMonitor.h>
#include <VP-V/modules/input/source_analysis/light_level/LightLevelBlocks.h>
#include <VP-V/modules/input/source_analysis/light_level/LightLevelLut.h>
#include <VP-V/modules/input/source_analysis/regions/RegionEvidence.h>
#include <VP-V/modules/repair/grain_split/GrainSplitVariantOwner.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/shaders/custom.h>
#include <libplacebo/shaders/sampling.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace A5Bench
{
	// ---- the job file (written by tools/eval/a5_deband_eval.py prep): one "key value" per line -------------------------
	struct Job
	{
		std::string clip, dir;          // dir: inputs and outputs
		int width = 0, height = 0;      // luma raster; chroma = width / 2 x height (4:2:2)
		int frames = 0;                 // window frames in clean.yuv
		int timedFrom = 0;              // first frame whose Apply is timed (after the warm-up)
		std::vector<int> written;       // window frames with probe inputs (A, B) and written outputs
		int prerollFrames = 0;          // luma-only frames in preroll.y (the monitor's earlier evidence)
		double fps = 24.0;
		double prerollStep = 0.5;       // seconds between preroll frames
		bool pq = false;                // transfer pq (HDR10 source): P11 / P12 in the PQ domain, HDR passthrough LUT
		bool ok = false;
		std::string error;
	};

	inline Job ReadJob(const std::string& path)
	{
		Job j;
		std::ifstream in(path);
		if (!in.good()) { j.error = "no job file " + path; return j; }
		std::string line;
		while (std::getline(in, line))
		{
			if (line.empty() || line[0] == '#') continue;
			std::istringstream ss(line);
			std::string k;
			ss >> k;
			if (k == "clip") ss >> j.clip;
			else if (k == "dir") { std::getline(ss >> std::ws, j.dir); }
			else if (k == "width") ss >> j.width;
			else if (k == "height") ss >> j.height;
			else if (k == "frames") ss >> j.frames;
			else if (k == "timed_from") ss >> j.timedFrom;
			else if (k == "preroll_frames") ss >> j.prerollFrames;
			else if (k == "fps") ss >> j.fps;
			else if (k == "preroll_step") ss >> j.prerollStep;
			else if (k == "transfer") { std::string t; ss >> t; j.pq = t == "pq"; }
			else if (k == "written") { int f; while (ss >> f) j.written.push_back(f); }
		}
		j.ok = j.width > 0 && j.height > 0 && j.frames > 0 && !j.dir.empty() && !j.written.empty();
		if (!j.ok) j.error = "incomplete job " + path;
		return j;
	}

	// One 4:2:2 10-bit frame as yuv422p10le codes.
	struct Frame
	{
		int w = 0, h = 0;
		std::vector<uint16_t> y, cb, cr;
	};

	inline bool ReadFrame(std::ifstream& in, int w, int h, Frame& f)
	{
		f.w = w; f.h = h;
		f.y.resize(static_cast<size_t>(w) * h);
		f.cb.resize(static_cast<size_t>(w / 2) * h);
		f.cr.resize(static_cast<size_t>(w / 2) * h);
		in.read(reinterpret_cast<char*>(f.y.data()), static_cast<std::streamsize>(f.y.size() * 2));
		in.read(reinterpret_cast<char*>(f.cb.data()), static_cast<std::streamsize>(f.cb.size() * 2));
		in.read(reinterpret_cast<char*>(f.cr.data()), static_cast<std::streamsize>(f.cr.size() * 2));
		return static_cast<bool>(in);
	}

	// ---- GPU helpers ---------------------------------------------------------------------------------------------
	struct Tex
	{
		pl_gpu gpu = nullptr;
		pl_tex tex = nullptr;
		Tex() = default;
		Tex(pl_gpu g, pl_tex t) : gpu(g), tex(t) {}
		~Tex() { if (gpu && tex) pl_tex_destroy(gpu, &tex); }
		Tex(const Tex&) = delete;
		Tex& operator=(const Tex&) = delete;
		Tex(Tex&& o) noexcept : gpu(o.gpu), tex(o.tex) { o.tex = nullptr; }
		Tex& operator=(Tex&& o) noexcept { if (this != &o) { if (gpu && tex) pl_tex_destroy(gpu, &tex); gpu = o.gpu; tex = o.tex; o.tex = nullptr; } return *this; }
	};

	// The entrance planes of one frame: r16 Y and rg16 CbCr, codes << 6 (the v210 GPU unpack's container).
	struct Planes
	{
		Tex y, uv;
		pl_frame frame{};
	};

	inline pl_color_repr EntranceRepr()
	{
		pl_color_repr r{};
		r.sys = PL_COLOR_SYSTEM_BT_709;
		r.levels = PL_COLOR_LEVELS_LIMITED;
		r.bits.sample_depth = 16;
		r.bits.color_depth = 10;
		r.bits.bit_shift = 6;
		return r;
	}

	inline bool Upload(pl_gpu gpu, const Frame& f, Planes& p, std::string& error)
	{
		std::vector<uint16_t> y(f.y.size()), uv(f.cb.size() * 2);
		for (size_t i = 0; i < f.y.size(); ++i) y[i] = static_cast<uint16_t>((f.y[i] & 1023u) << 6);
		for (size_t i = 0; i < f.cb.size(); ++i)
		{
			uv[2 * i] = static_cast<uint16_t>((f.cb[i] & 1023u) << 6);
			uv[2 * i + 1] = static_cast<uint16_t>((f.cr[i] & 1023u) << 6);
		}
		pl_tex_params yp{};
		yp.w = f.w; yp.h = f.h; yp.format = pl_find_named_fmt(gpu, "r16"); yp.sampleable = true; yp.blit_src = true; yp.initial_data = y.data();
		pl_tex_params up{};
		up.w = f.w / 2; up.h = f.h; up.format = pl_find_named_fmt(gpu, "rg16"); up.sampleable = true; up.blit_src = true; up.initial_data = uv.data();
		if (!yp.format || !up.format) { error = "r16 / rg16 not available"; return false; }
		p.y = Tex(gpu, pl_tex_create(gpu, &yp));
		p.uv = Tex(gpu, pl_tex_create(gpu, &up));
		if (!p.y.tex || !p.uv.tex) { error = "entrance plane upload failed"; return false; }
		pl_frame& fr = p.frame;
		fr = pl_frame{};
		fr.num_planes = 2;
		fr.planes[0].texture = p.y.tex; fr.planes[0].components = 1; fr.planes[0].component_mapping[0] = PL_CHANNEL_Y;
		fr.planes[1].texture = p.uv.tex; fr.planes[1].components = 2;
		fr.planes[1].component_mapping[0] = PL_CHANNEL_CB; fr.planes[1].component_mapping[1] = PL_CHANNEL_CR;
		fr.repr = EntranceRepr();
		fr.color = pl_color_space_bt709;
		return true;
	}

	// Any sampleable texture -> host floats (normalised), through a compute copy into rgba32f and a blit (the
	// debander's own textures are not created blittable).
	inline bool Download(pl_gpu gpu, pl_dispatch dispatch, pl_tex src, std::vector<float>& out, int& comps)
	{
		const int w = src->params.w, h = src->params.h;
		comps = src->params.format->num_components;
		pl_fmt f32 = pl_find_named_fmt(gpu, "rgba32f");
		if (!f32) return false;
		pl_tex_params sp{};
		sp.w = w; sp.h = h; sp.format = f32; sp.storable = true; sp.sampleable = true; sp.blit_src = true;
		Tex stage(gpu, pl_tex_create(gpu, &sp));
		pl_tex_params rp{};
		rp.w = w; rp.h = h; rp.format = f32; rp.host_readable = true; rp.blit_dst = true;
		Tex readable(gpu, pl_tex_create(gpu, &rp));
		if (!stage.tex || !readable.tex) return false;
		pl_shader_desc d[2]{};
		d[0].desc.name = "a5_src"; d[0].desc.type = PL_DESC_SAMPLED_TEX; d[0].binding.object = src;
		d[0].binding.address_mode = PL_TEX_ADDRESS_CLAMP; d[0].binding.sample_mode = PL_TEX_SAMPLE_NEAREST;
		d[1].desc.name = "a5_dst"; d[1].desc.type = PL_DESC_STORAGE_IMG; d[1].desc.access = PL_DESC_ACCESS_WRITEONLY; d[1].binding.object = stage.tex;
		pl_custom_shader c{};
		c.description = "A5 bench: copy for readback";
		c.body = "ivec2 q = ivec2(gl_GlobalInvocationID.xy);\nif (q.x < imageSize(a5_dst).x && q.y < imageSize(a5_dst).y)\n    imageStore(a5_dst, q, texelFetch(a5_src, q, 0));\n";
		c.input = PL_SHADER_SIG_NONE; c.output = PL_SHADER_SIG_NONE;
		c.descriptors = d; c.num_descriptors = 2;
		c.compute = true; c.compute_group_size[0] = 16; c.compute_group_size[1] = 16;
		pl_shader sh = pl_dispatch_begin(dispatch);
		if (!pl_shader_custom(sh, &c)) { pl_dispatch_abort(dispatch, &sh); return false; }
		pl_dispatch_compute_params cp{};
		cp.shader = &sh; cp.dispatch_size[0] = (w + 15) / 16; cp.dispatch_size[1] = (h + 15) / 16; cp.dispatch_size[2] = 1;
		if (!pl_dispatch_compute(dispatch, &cp)) return false;
		pl_tex_blit_params bp{};
		bp.src = stage.tex; bp.dst = readable.tex;
		pl_tex_blit(gpu, &bp);
		pl_gpu_finish(gpu);
		std::vector<float> rgba(static_cast<size_t>(w) * h * 4);
		pl_tex_transfer_params tp{};
		tp.tex = readable.tex; tp.ptr = rgba.data();
		if (!pl_tex_download(gpu, &tp)) return false;
		out.assign(static_cast<size_t>(w) * h * comps, 0.0f);
		for (size_t i = 0; i < static_cast<size_t>(w) * h; ++i)
			for (int c2 = 0; c2 < comps; ++c2) out[i * comps + c2] = rgba[i * 4 + c2];
		return true;
	}

	// Output plane -> file: 16-bit unorm planes as their exact u16 container values (code = u16 / 64), float planes as
	// float32 codes. Returns the format tag written ("u16" / "f32").
	inline std::string WritePlane(std::ofstream& o, pl_tex tex, const std::vector<float>& v)
	{
		const bool unorm16 = tex->params.format->type == PL_FMT_UNORM && tex->params.format->component_depth[0] == 16;
		if (unorm16)
		{
			std::vector<uint16_t> u(v.size());
			for (size_t i = 0; i < v.size(); ++i)
				u[i] = static_cast<uint16_t>((std::min)(65535.0, (std::max)(0.0, std::floor(static_cast<double>(v[i]) * 65535.0 + 0.5))));
			o.write(reinterpret_cast<const char*>(u.data()), static_cast<std::streamsize>(u.size() * 2));
			return "u16";
		}
		std::vector<float> c(v.size());
		for (size_t i = 0; i < v.size(); ++i) c[i] = static_cast<float>(v[i] * 1023.0);   // float planes: 1 code = 1/1023 (CodeUnit)
		o.write(reinterpret_cast<const char*>(c.data()), static_cast<std::streamsize>(c.size() * 4));
		return "f32";
	}

	// libplacebo's deband on one plane into a new texture of the same format (renderable), as pl_render samples a plane:
	// pl_shader_deband on the plane texture, grain 0 (deband_grain off).
	inline bool LibplaceboDeband(pl_gpu gpu, pl_dispatch dispatch, pl_tex in, int comps, Tex& out)
	{
		pl_tex_params tp{};
		tp.w = in->params.w; tp.h = in->params.h; tp.format = in->params.format;
		tp.renderable = true; tp.sampleable = true; tp.blit_src = true;
		out = Tex(gpu, pl_tex_create(gpu, &tp));
		if (!out.tex) return false;
		pl_deband_params params = pl_deband_default_params;
		params.grain = 0.0f;
		pl_sample_src src{};
		src.tex = in;
		src.components = comps;
		src.new_w = in->params.w;
		src.new_h = in->params.h;
		pl_shader sh = pl_dispatch_begin(dispatch);
		pl_shader_deband(sh, &src, &params);
		pl_dispatch_params dp{};
		dp.shader = &sh;
		dp.target = out.tex;
		return pl_dispatch_finish(dispatch, &dp);
	}

	// ---- the memo rig: P13 + (optionally) P10/P10c owner fill + P11/P12 views ------------------------------------
	struct Rig
	{
		Vpv::Skeleton::OwnerGpuDevice ownerDev;
		VpSkeleton::SkeletonMemo memo;
		GrainSplit::Gpu::VariantOwner grainOwner;
		explicit Rig(pl_gpu g) : ownerDev(g)
		{
			memo.SetHost(this);
			memo.SetRenderThread(std::this_thread::get_id());
			memo.SetGpuDispatcherPresent(true);
			memo.SetGpuBudget(true, uint64_t(1) << 30);
			memo.SetGpuDevice(&ownerDev);
		}
		~Rig()
		{
			memo.ReleaseGpuSpots();
			Vpv::Capture::SourcePlanes::Forget(this);
			ownerDev.Release();
		}
		Rig(const Rig&) = delete;
		Rig& operator=(const Rig&) = delete;
	};

	inline VpSkeleton::OwnerFill ViewFill(pl_tex tex, uint64_t seq)
	{
		VpSkeleton::OwnerFill f;
		f.view = true;
		f.frameScoped = true;
		const int w = tex->params.w, h = tex->params.h;
		f.fill = [tex, w, h, seq](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) {
			if (req.seq != seq) return false;
			out.gpu.resource = const_cast<void*>(static_cast<const void*>(tex));
			out.gpu.width = static_cast<uint32_t>(w);
			out.gpu.height = static_cast<uint32_t>(h);
			out.gpu.bytes = 0;
			return true;
		};
		return f;
	}

	// Sets up the rig for one frame. withP10: the real P10/P10c owner fill over the offered P13 planes.
	inline bool SetupRig(Rig& rig, const Planes& planes, uint64_t seq, bool withP10, pl_tex p11, pl_tex p12, std::string& error)
	{
		using Reg = VpSkeleton::SkeletonMemo::Registration;
		const int w = planes.y.tex->params.w, h = planes.y.tex->params.h;
		if (rig.memo.RegisterOwnerFill(VpSkeleton::kP13SourceRing, VpSkeleton::AcquireForm::Gpu,
			Vpv::Capture::SourcePlanes::kUnit, Vpv::Capture::SourcePlanes::MakeOwnerFill()) != Reg::Registered)
		{ error = "P13 registration refused"; return false; }
		if (withP10)
		{
			if (rig.grainOwner.Register(rig.memo, w, h) != Reg::Registered) { error = "P10 registration refused"; return false; }
			if (rig.grainOwner.RegisterChroma(rig.memo, w / 2, h) != Reg::Registered) { error = "P10c registration refused"; return false; }
		}
		if (p11 && rig.memo.RegisterOwnerFill(VpSkeleton::kP11RegionBlockStats, VpSkeleton::AcquireForm::Gpu,
			VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP11RegionBlockStats), ViewFill(p11, seq)) != Reg::Registered)
		{ error = "P11 registration refused"; return false; }
		if (p12 && rig.memo.RegisterOwnerFill(VpSkeleton::kP12LightLevel, VpSkeleton::AcquireForm::Gpu,
			VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP12LightLevel), ViewFill(p12, seq)) != Reg::Registered)
		{ error = "P12 registration refused"; return false; }
		Vpv::Capture::SourcePlaneSet set;
		set.seq = seq;
		set.planes = 2;
		set.tex[0] = planes.y.tex; set.components[0] = 1;
		set.tex[1] = planes.uv.tex; set.components[1] = 2;
		set.rgb = false;
		set.repr = planes.frame.repr;
		set.origin = "A5 deband bench";
		if (!Vpv::Capture::SourcePlanes::Offer(&rig, set)) { error = "P13 offer refused"; return false; }
		return true;
	}

	// ---- P11 / P12 from their CPU twins (whole raster = the picture: the harness default, no crop) -----------------
	struct LightProducts
	{
		Tex p11, p12;
		std::vector<double> p12State;   // the one-pole's previous frame (J_surround)
		std::string status;
	};

	inline bool MakeLightProducts(pl_gpu gpu, const Frame& f, const LightLevel::Lut& lut, bool first, LightProducts& lp, std::string& error, bool pq = false)
	{
		namespace RE = RegionEvidence;
		namespace LB = LightLevel::Blocks;
		GrainSplit::Plane luma(f.w, f.h);
		for (size_t i = 0; i < f.y.size(); ++i) luma.v[i] = static_cast<double>(f.y[i] & 1023u);
		RE::Externals ex;
		ex.picture.left = 0; ex.picture.top = 0; ex.picture.right = f.w; ex.picture.bottom = f.h;
		ex.transfer = static_cast<int>(pq ? RE::Transfer::Pq : RE::Transfer::SdrGamma);
		RE::FrameParams fp;
		fp.lut = &lut;
		const RE::Precursors pre = RE::ComputeFrame(luma, ex, fp);
		if (!pre.Valid()) { error = "P11 CPU twin produced no precursors"; return false; }
		const size_t n = pre.grid.Count();
		std::vector<float> s1(n * 4);
		for (size_t i = 0; i < n; ++i)
			for (int c = 0; c < 4; ++c)
				s1[i * 4 + c] = static_cast<float>(pre.data[i * RE::kPrecursorChannels + RE::kJxx + c]);
		LB::In in;
		in.stats = &pre;
		LB::Params pp = LB::ParamsFor(f.w, f.h, ex.picture);
		const bool reset = first || lp.p12State.size() != n * LB::kChannels;
		const LB::Out lo = LB::Compute(in, pp, &lut, reset ? nullptr : lp.p12State.data(), reset, reset ? LB::Reset::First : LB::Reset::None);
		if (!lo.Valid()) { error = "P12 CPU twin produced no blocks"; return false; }
		lp.p12State = lo.data;
		lp.status = RE::StatusOf(pre) + (lo.status.empty() ? std::string() : " | " + lo.status);
		std::vector<float> s12(lo.data.size());
		for (size_t i = 0; i < lo.data.size(); ++i) s12[i] = static_cast<float>(lo.data[i]);
		pl_fmt f32 = pl_find_named_fmt(gpu, "rgba32f");
		pl_tex_params a{};
		a.w = pre.grid.gw; a.h = pre.grid.gh; a.format = f32; a.sampleable = true; a.initial_data = s1.data();
		pl_tex_params b{};
		b.w = lo.grid.gw; b.h = lo.grid.gh; b.format = f32; b.sampleable = true; b.initial_data = s12.data();
		lp.p11 = Tex(gpu, pl_tex_create(gpu, &a));
		lp.p12 = Tex(gpu, pl_tex_create(gpu, &b));
		if (!lp.p11.tex || !lp.p12.tex) { error = "P11/P12 texture upload failed"; return false; }
		return true;
	}

	// ---- the auto threshold: the real monitor, fed as SourceIdStreamingEvalTests feeds it ------------------------------
	struct Reading
	{
		bool reading = false;
		double effectiveBits = 0.0, quality = 1.0, low = 0.0, mid = 0.0;
	};

	inline void FeedMonitor(SourceResolutionMonitor::Monitor& m, const std::vector<uint16_t>& y, int w, int h, double t, uint64_t seq)
	{
		const int tile = m.TileFor(h);
		int base = 0;
		const std::vector<SourceResolution::TilePlace> places = SourceResolution::PlaceTiles(0, 0, w, h, tile, m.DenseGrid(), &base);
		std::vector<float> values(places.size() * static_cast<size_t>(tile) * tile);
		std::vector<float> tx, ty;
		for (size_t p = 0; p < places.size(); ++p)
		{
			const SourceResolution::TilePlace& pl = places[p];
			for (int yy = 0; yy < tile; ++yy)
			{
				const int sy = (std::min)(h - 1, pl.y0 + yy);
				float* dst = &values[(p * tile + yy) * tile];
				for (int x = 0; x < tile; ++x)
					dst[x] = static_cast<float>(y[static_cast<size_t>(sy) * w + (std::min)(w - 1, pl.x0 + x)] & 1023u) / 1023.0f;
			}
			tx.push_back(pl.centreX);
			ty.push_back(pl.centreY);
		}
		m.AnalyseTilesForTest(values, static_cast<int>(places.size()), t, w, h, tx, ty, base, tile, 64.0 / 1023.0, seq);
	}

	// EntrancePlanner.inl:262-270 (low_bitrate_handling auto, source_coding_fixes on: the shipped defaults,
	// VpvRendererFields.h:162, :326), through VpDebander::Strength (the shared law; only the 6 lines of glue are here).
	inline Reading ReadThreshold(const SourceResolutionMonitor::Monitor& m, int depth)
	{
		Reading r;
		const SourceResolutionMonitor::Snapshot snap = m.Read();
		r.reading = snap.reading;
		r.quality = snap.reading ? m.SharedQuality(snap, SourceIdentity::QualityConsumer::Deband) : 1.0;
		r.effectiveBits = snap.reading ? snap.effectiveBits : 0.0;
		r.low = VpDebander::Strength(r.effectiveBits, depth, r.quality, true, true);
		r.mid = (std::max)(r.low, 1.5 * std::pow(2.0, (std::max)(0, depth - 8)));
		return r;
	}
}
