// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Built without the precompiled header (libplacebo + VP-V headers only).
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <VP-V/modules/input/source_analysis/lane/LaneGpuLightKernel.h>

#include <VP-V/modules/input/source_analysis/light_level/LightLevelBlocks.h>
#include <VP-V/modules/input/source_analysis/light_level/LightLevelBlocksGlsl.h>
#include <VP-V/modules/repair/grain_split/GpuPassUtil.h>
#include <VP-V/core/ComputeOnce.h>

#include <algorithm>
#include <memory>

namespace VpLaneProducts
{
	namespace
	{
		// P11's terms the shader reads: S0 (mean code), S3 (mean PQ), S4 (coverage, grain N).
		constexpr size_t kS0Term = 0, kS3Term = 3, kS4Term = 4;
		constexpr size_t kHistoryKept = 16;

		// LN-7: the frame-level fallback code (16-bit scale) over the picture rect only, so letterbox/pillarbox bars do not bias it.
		// P4's own mean covers the full frame; its (v2) 32 x 18 cell means are on the same code scale, so the picture mean is the
		// mean of the cells that lie wholly inside the picture rect (cell bounds as SourceStats: floor(g * extent / grid)).
		// No usable grid, an empty picture, a picture that is the whole frame, or no cell inside it: the full-frame mean (unchanged).
		uint32_t PictureMeanCode(const SourceStatsRecord& rec, int w, int h, const RegionEvidence::Rect& pic)
		{
			namespace SS = VpUnit::SourceStats;
			if (rec.gridFound == 0 || pic.Empty() || w <= 0 || h <= 0)
				return rec.mean;
			if (pic.left <= 0 && pic.top <= 0 && pic.right >= w && pic.bottom >= h)
				return rec.mean;
			uint64_t sum = 0, n = 0;
			for (uint32_t gy = 0; gy < SS::kGridRows; ++gy)
			{
				const uint64_t y0 = uint64_t(gy) * uint64_t(h) / SS::kGridRows, y1 = uint64_t(gy + 1u) * uint64_t(h) / SS::kGridRows;
				if (int64_t(y0) < int64_t(pic.top) || int64_t(y1) > int64_t(pic.bottom))
					continue;
				for (uint32_t gx = 0; gx < SS::kGridCols; ++gx)
				{
					const uint64_t x0 = uint64_t(gx) * uint64_t(w) / SS::kGridCols, x1 = uint64_t(gx + 1u) * uint64_t(w) / SS::kGridCols;
					if (int64_t(x0) < int64_t(pic.left) || int64_t(x1) > int64_t(pic.right))
						continue;
					sum += rec.cells[gy * SS::kGridCols + gx];
					++n;
				}
			}
			return n == 0 ? rec.mean : uint32_t((sum + n / 2u) / n);
		}
	}

	VpSkeleton::ProductTexLayout LightLevelKernel::Layout(VpSkeleton::Dims dims) const
	{
		const int B = RegionEvidence::BlockSizeFor(int(dims.height));
		const RegionEvidence::Grid g = RegionEvidence::MakeGrid(int(dims.width), int(dims.height), B);
		// Shift derived from BlockSizeFor(h) in {8, 16, 32, 64}: 3 for 8 px (<=720p), 4 for 16..64 px (>=768p).
		const uint8_t blockShift = B <= 8 ? uint8_t(3) : uint8_t(4);
		VpSkeleton::ProductTexLayout l;
		VpSkeleton::TexTerm term;
		term.shift = blockShift;
		term.fmt = VpSkeleton::TexFormat::RGBA32F;
		term.absW = uint32_t(g.gw);
		term.absH = uint32_t(g.gh);
		l.terms.push_back(term);
		return l;
	}

	std::string LightLevelKernel::HeaderGlsl() { return LightLevel::Blocks::LightLevelBlocksHeaderGlsl(); }
	std::string LightLevelKernel::BodyGlsl() { return LightLevel::Blocks::LightLevelBlocksPassGlsl(); }

	uint64_t LightLevelKernel::PassFingerprint()
	{
		uint64_t h = 0xCBF29CE484222325ull;
		const std::string s = HeaderGlsl() + "\n" + BodyGlsl();
		for (const char ch : s)
		{
			h ^= uint8_t(ch);
			h *= 0x100000001B3ull;
		}
		return h;
	}

	void LightLevelKernel::SetSettings(const LightLevel::Settings& settings, const LightLevel::Context& context)
	{
		m_settings = settings;
		m_context = context;
		m_defaultFacts = false;
		++m_generation;
	}

	bool LightLevelKernel::EnsureDummy(pl_gpu gpu)
	{
		if (m_store == nullptr || gpu == nullptr)
		{
			m_error = "no texture store for the light level stand-ins";
			return false;
		}
		const float zero[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
		for (size_t i = 0; i < kDummies; ++i)
		{
			if (m_dummy[i])
				continue;
			m_dummy[i] = m_store->Rgba32f(this, int(i), 1, 1, zero, false);
			if (!m_dummy[i])
			{
				m_error = "no rgba32f stand-in texture: " + m_store->LastError();
				return false;
			}
		}
		return true;
	}

	bool LightLevelKernel::EnsureLut(pl_gpu gpu)
	{
		if (m_lutTex && m_builtGeneration == m_generation)
			return true;
		if (m_store == nullptr || gpu == nullptr)
		{
			m_error = "no texture store for the light level LUT";
			return false;
		}
		std::unique_ptr<LightLevel::Lut> lut(new LightLevel::Lut(LightLevel::Build(m_settings, m_context)));
		m_texels = LightLevel::PackTexels(*lut);
		m_fingerprint = lut->fingerprint;
		m_lutTex = m_store->Rgba32f(this, int(kDummies), LightLevel::kLutSize, 1, m_texels.data(), true);   // replaces the old LUT
		if (!m_lutTex)
		{
			m_error = "the light level LUT could not be uploaded: " + m_store->LastError();
			return false;
		}
		m_builtGeneration = m_generation;
		m_history.clear();   // a new context: the one-pole starts again (the CPU twin's Context reset)
		return true;
	}

	bool LightLevelKernel::Prepare(pl_gpu gpu, pl_dispatch, VpSkeleton::Dims dims)
	{
		m_header = HeaderGlsl();
		m_body = BodyGlsl();
		if (!EnsureDummy(gpu))
			return false;   // m_error says why
		// W23-SK-M2: rebuild the LUT only when settings/context generation changed or no LUT is uploaded yet;
		// preserve one-pole frame history across same-dims graph re-plans (only clear on size or LUT change).
		if (!EnsureLut(gpu))
			return false;   // m_error says why
		if (m_preparedDims.width != dims.width || m_preparedDims.height != dims.height)
		{
			m_history.clear();
			m_preparedDims = dims;
		}
		m_error.clear();
		return true;
	}

	bool LightLevelKernel::WarmUp(pl_gpu gpu, pl_dispatch dispatch, VpSkeleton::Dims,
		const WarmUpScratch& scratch, std::string& error)
	{
		error.clear();
		if (!gpu || !dispatch || !scratch.rgba32f[0])
		{
			error = "P12 warm-up: missing GPU, dispatch, or scratch output texture";
			return false;
		}
		if (m_header.empty())
		{
			m_header = HeaderGlsl();
			m_body = BodyGlsl();
		}
		if (!EnsureDummy(gpu) || !EnsureLut(gpu))
		{
			error = "P12 warm-up: " + m_error;
			return false;
		}
		// ll_mode and ll_reset are dynamic uniform ints (not compile-time #defines), so one dispatch warms
		// the single "VideoProcessor P12 light level blocks" shader for both ll_mode=0 and ll_mode=1.
		const PassIn in = { dispatch, nullptr, WarmUpScratch::kGridEdge, WarmUpScratch::kGridEdge,
			m_dummy[0], m_dummy[1], m_dummy[2], m_dummy[3], scratch.rgba32f[0],
			0.0f, 0.0f, 0.0f, 1.0f, 1.0f, 0, 1, 0 };
		if (!RunPass(in))
		{
			error = "P12 warm-up: the block pass failed to build or dispatch";
			return false;
		}
		return true;
	}

	bool LightLevelKernel::Fail(KernelContext& c, const std::string& why)
	{
		m_error = why;
		c.error = why;
		return false;
	}

	bool LightLevelKernel::FullRecorded(uint64_t epoch, uint64_t seq) const
	{
		for (const auto& e : m_history)
			if (e.epoch == epoch && e.seq == seq)
				return e.full;
		return false;
	}

	void LightLevelKernel::Record(uint64_t epoch, uint64_t seq, bool full)
	{
		for (auto& e : m_history)
			if (e.epoch == epoch && e.seq == seq)
			{
				e.full = full;
				return;
			}
		m_history.push_back(HistoryEntry{ epoch, seq, full });
		if (m_history.size() > kHistoryKept)
			m_history.erase(m_history.begin());
	}

	bool LightLevelKernel::Step(KernelContext& c, uint32_t step)
	{
		namespace LB = LightLevel::Blocks;
		if (step != 0)
			return Fail(c, "P12 has one pass");
		VPV_COMPUTE_ONCE_AT("U9", c.seq, ::ComputeOnce::Variant(c.dims.width, c.dims.height));
		if (m_header.empty())
		{
			m_header = HeaderGlsl();
			m_body = BodyGlsl();
		}
		const int w = int(c.dims.width), h = int(c.dims.height);
		if (w <= 0 || h <= 0)
			return Fail(c, "P12: empty frame");
		if (c.outCount < 1 || !c.out[0])
			return Fail(c, "P12: the slot has no texture");
		const int B = RegionEvidence::BlockSizeFor(h);
		const RegionEvidence::Grid g = RegionEvidence::MakeGrid(w, h, B);
		if (c.out[0]->params.w != g.gw || c.out[0]->params.h != g.gh)
			return Fail(c, "P12: the output grid does not match the block grid");
		if (!EnsureDummy(c.gpu) || !EnsureLut(c.gpu))
			return Fail(c, "P12: no stand-in or LUT texture");

		// P11's grids: the full mode needs all three on this grid.
		pl_tex s0 = nullptr, s3 = nullptr, s4 = nullptr;
		std::string why;
		const GpuInput* p11 = c.Input(VpSkeleton::kP11RegionBlockStats);
		if (p11 == nullptr || p11->missing)
			why = "the region statistics (P11) have no content for this frame";
		else
		{
			s0 = p11->Term(kS0Term);
			s3 = p11->Term(kS3Term);
			s4 = p11->Term(kS4Term);
			if (!s0 || !s3 || !s4)
				why = "the region statistics (P11) have no textures";
			else if (s0->params.w != g.gw || s0->params.h != g.gh || s3->params.w != g.gw || s3->params.h != g.gh ||
				s4->params.w != g.gw || s4->params.h != g.gh)
				why = "the region statistics (P11) are on another block grid";
		}
		const bool full = why.empty();

		// P4's mean picture code (16-bit scale -> the LUT's 10-bit code): the frame level.
		double aplCode = -1.0;
		const GpuInput* p4 = c.Input(VpSkeleton::kP4SourceStats);
		SourceStatsRecord rec;
		if (p4 != nullptr && !p4->missing && ReadSourceStats(p4->cpu, p4->cpuBytes, &rec) && rec.pixelCount > 0)
			aplCode = double(PictureMeanCode(rec, w, h, c.picture)) / 64.0;   // LN-7: picture rect, bars excluded
		float frameJ = 0.0f, frameV = 0.0f;
		if (aplCode >= 0.0)
		{
			const LightLevel::PackedEntry<float> e = LightLevel::FetchPacked<float>(m_texels.data(), float(aplCode));
			frameJ = e.J;
			frameV = (std::min)(e.V, float(LB::kVCap));
		}

		LB::Params p = LB::ParamsFor(w, h, c.picture, B);
		p.frameRateHz = m_frameRateHz;
		const LB::Kernel kern = LB::KernelFor(p);
		const float alpha = float(LB::TemporalAlpha(p));

		// The one-pole state: the product's own frame seq - 1, only when it was made in the full mode and is another texture.
		// F184: reset cleanly on a confirmed scene cut (m_cutFn -> ll_reset = 1) without raising light_level_smoothing.
		pl_tex prev = c.OwnPrev(0);
		const bool cutOrStart = m_cutFn && m_cutFn(c.epoch, c.seq);
		const bool usePrev = full && !cutOrStart && c.seq > 0 && prev != nullptr && prev != c.out[0] && prev->params.w == g.gw &&
			prev->params.h == g.gh && FullRecorded(c.epoch, c.seq - 1);
		m_resetUnexpected = full && !usePrev && !cutOrStart && !m_history.empty();
		m_lastFull = full;
		m_lastUsedPrev = usePrev;
		m_lastFrameJ = frameJ;
		m_lastFrameV = frameV;
		if (!full)
			m_frameWhy = why + (aplCode >= 0.0 ? "; one level for the whole frame from the source APL, confidence " +
				std::to_string(p.frameLevelConf) : std::string("; no source APL either: code only (zeros, confidence 0)"));
		else
			m_frameWhy.clear();

		PassIn in = { c.dispatch, c.timer, g.gw, g.gh, full ? s0 : m_dummy[0], full ? s3 : m_dummy[1], full ? s4 : m_dummy[2],
			usePrev ? prev : m_dummy[3], c.out[0], frameJ, full ? 0.0f : frameV, float(p.frameLevelConf), alpha, float(kern.sigmaBlocks),
			kern.radius, usePrev ? 0 : 1, full ? 0 : 1 };
		if (!RunPass(in))
			return Fail(c, "P12: the block pass failed to build or dispatch");
		Record(c.epoch, c.seq, full);
		return true;
	}

	bool LightLevelKernel::RunPass(const PassIn& in)
	{
		const int grid[2] = { in.gw, in.gh };
		const float gate = m_gate;
		const pl_shader_var vars[10] = { { pl_var_ivec2("ll_grid"), grid, true }, { pl_var_float("ll_sigma"), &in.sigma, true },
			{ pl_var_int("ll_radius"), &in.radius, true }, { pl_var_float("ll_frame_j"), &in.frameJ, true },
			{ pl_var_float("ll_gate"), &gate, true }, { pl_var_int("ll_reset"), &in.reset, true },
			{ pl_var_float("ll_alpha"), &in.alpha, true }, { pl_var_int("ll_mode"), &in.mode, true },
			{ pl_var_float("ll_frame_v"), &in.frameVOut, true }, { pl_var_float("ll_frame_conf"), &in.frameConf, true } };
		const pl_shader_desc desc[6] = { VpvGpu::Sampled("re_s0", in.s0), VpvGpu::Sampled("re_s3", in.s3),
			VpvGpu::Sampled("re_s4", in.s4), VpvGpu::Sampled("ll_prev", in.prev),
			VpvGpu::Sampled("light_level_lut", m_lutTex), VpvGpu::Storage("ll_out", in.out) };
		return VpvGpu::Pass(in.dispatch, "VideoProcessor P12 light level blocks", m_header, m_body.c_str(), desc, 6, vars, 10,
			(in.gw + 7) / 8, (in.gh + 7) / 8, 0, 8, 8, in.timer);
	}

	bool LightLevelKernel::RunCrop(const void* gpuHandle, const CropRun& run, std::string& why)
	{
		namespace LB = LightLevel::Blocks;
		const pl_gpu gpu = static_cast<pl_gpu>(gpuHandle);
		if (run.dispatch == nullptr || gpu == nullptr || run.out == nullptr || run.s0 == nullptr || run.s3 == nullptr || run.s4 == nullptr
			|| run.rectW <= 0 || run.rectH <= 0 || run.B <= 0 || run.gw <= 0 || run.gh <= 0)
		{
			why = "P12 crop: incomplete inputs";
			return false;
		}
		if (m_header.empty())
		{
			m_header = HeaderGlsl();
			m_body = BodyGlsl();
		}
		if (!EnsureDummy(gpu) || !EnsureLut(gpu))
		{
			why = "P12 crop: no stand-in or LUT texture (" + m_error + ")";
			return false;
		}
		LB::Params p = LB::ParamsFor(run.rectW, run.rectH, RegionEvidence::Rect(), run.B);   // the rect IS the picture
		p.frameRateHz = m_frameRateHz;
		const LB::Kernel kern = LB::KernelFor(p);
		PassIn in = { run.dispatch, run.timer, run.gw, run.gh, run.s0, run.s3, run.s4, run.prev != nullptr ? run.prev : m_dummy[3], run.out,
			0.0f, 0.0f, float(p.frameLevelConf), float(LB::TemporalAlpha(p)), float(kern.sigmaBlocks), kern.radius,
			run.prev != nullptr ? 0 : 1, 0 };
		if (!RunPass(in))
		{
			why = "P12 crop: the block pass failed to build or dispatch";
			return false;
		}
		return true;
	}

	void LightLevelKernel::Release(pl_gpu gpu)
	{
		(void)gpu;
		if (m_store != nullptr)
			m_store->Forget(this);   // the store destroys the stand-ins and the LUT
		for (size_t i = 0; i < kDummies; ++i)
			m_dummy[i] = nullptr;
		m_lutTex = nullptr;
		m_builtGeneration = 0;
		m_history.clear();
		m_lastFull = true;
		m_lastUsedPrev = false;
		m_resetUnexpected = false;
		m_lastFrameJ = 0.0f;
		m_lastFrameV = 0.0f;
		m_frameWhy.clear();
	}

	void LightLevelKernel::Abandon()
	{
		for (size_t i = 0; i < kDummies; ++i)
			m_dummy[i] = nullptr;
		m_lutTex = nullptr;
		m_builtGeneration = 0;
		m_history.clear();
		m_lastFull = true;
		m_lastUsedPrev = false;
		m_resetUnexpected = false;
		m_lastFrameJ = 0.0f;
		m_lastFrameV = 0.0f;
		m_frameWhy.clear();
		m_store = nullptr;
	}

	std::vector<FallbackCatalog::Decision> LightLevelKernel::Fallbacks() const
	{
		std::vector<FallbackCatalog::Decision> out;
		if (!m_lastFull)
			out.push_back(FallbackCatalog::Engaged("light_level_frame", "P12 frame-level: " + m_frameWhy));
		else
			out.push_back(FallbackCatalog::Released("light_level_frame"));
		if (m_defaultFacts)
			out.push_back(FallbackCatalog::Engaged("light_level_display",
				"display facts: defaults (SDR context, default light level settings) until the light level unit supplies them"));
		else
			out.push_back(FallbackCatalog::Released("light_level_display"));
		if (m_resetUnexpected)
			out.push_back(FallbackCatalog::Engaged("light_level_smoothing",
				"P12 smoothing reset: the previous frame's light level was not available; the surround restarts unsmoothed"));
		else
			out.push_back(FallbackCatalog::Released("light_level_smoothing"));
		return out;
	}
}
