// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// CFA-5 (owner decision OD:1176, register MO-13): the per-frame cost of the low-latency SINGLE-FRAME vector form - the pair
// (previous, current) made at once for the frame just handed over, the "current + last" form with no look-ahead - on the hardware
// GPU at steady clocks. A MEASUREMENT for the lead, not a gate: no bar on any cost. The bench fails only on a setup error (no
// matcher device on the NVIDIA adapter, an engine that opens on the first cell and not on a later one, a form that cannot run,
// no NVML to show the clocks); it skips only when the machine has no NVIDIA optical-flow engine.
//
// Forms (one row per content x resolution x form; every form runs on every frame, on the same pair):
//   nvof_exec      the NVIDIA optical-flow engine on (previous, current) with the producer's engine settings, readback EXCLUDED: the
//                  engine device drained (event query) first, then the execute (both directions + both costs) to its completion.
//   nvof_exec_rb   the same execute plus the readback the producer does after it (MotionAheadProducer.cpp SubmitPairAsync /
//                  MapAndForwardStagingSet): CopyResource of both flows and both costs into STAGING copies, their completion, then
//                  Map + the row copies into the CPU field.
//   nvof_frame     nvof_exec_rb plus the frame's own engine-luma work in front of it: the producer's 8-bit engine luma (HalfLuma8 on
//                  the frame's P010 analysis source, then the shared quarter step when the engine size asks for it, as
//                  Producer::LumaAtTarget) and its upload (UpdateSubresource, drained). Live, the half luma normally comes from the
//                  skeleton's P1 (made anyway for other users), so this is the UPPER bound of what the form adds per frame.
//   p2m_est        the matcher's render-time estimate for the same pair with no pair ahead (P2m: Dejudder::MotionWarp::Estimate),
//                  settings from the profile defaults exactly as RunDejudderEstimate builds them (VectorEngineEstimate.inl:
//                  MatcherSettingsFromProfile, sourceHz = the content rate, generalRates), readback EXCLUDED: the libplacebo GPU
//                  drained (pl_gpu_finish) before and after. The planes carry the frame numbers, so - as live - a pair whose A is
//                  the last pair's B reuses B's half luma and pyramid.
//   p2m_est_rb     the same estimate on a second matcher whose field is host readable (the only difference), plus the download
//                  of that field to the CPU (pl_tex_download, synchronous).
// The producer's engine settings: preset slow (VectorEngine.cpp, PlanProducer), costs on, one vector per 4 x 4 engine pixels
// (NvOpticalFlow::Engine::Grid), the engine size VectorEngine::SizeFor(matcher lowRes, w, h) (what the producer is told through
// SetTargetSize: the half size, or half again for tall sources with dejudder_low_res on), temporal hints on for consecutive pairs
// (HintsApply with the everyday "Other" setting, default ON while the camera fit does not consume the stream; the first pair of a
// cell has no pair to continue and runs without, as the producer's first pair does).
//
// Content per resolution (1920x1080 and 3840x2160, 8-bit luma made into P010 codes as the other motion benches do: v << 8):
//   synthetic   DejudderTexture (VpLutGpuTestSupport.h: aperiodic detail at 4, 16 and 64 px) panned, see LlbSyntheticPan.
//   clip        the manifest clip VP_LLBENCH_CLIP (default meridian_5994p_3min: native 59.94p, every frame unique motion, in
//               the clip library of RealClip::Manifest) decoded by the library's ffmpeg decoder (RealClipLibrary.h) and scaled to the cell size so the picture
//               fills the raster (every block in the picture: the worst case). When the manifest, the clip or ffmpeg is missing
//               the clip rows are written with status not_run and the reason (logged "LLBENCH NOT-RUN"); the synthetic rows still run.
//
// Steady clocks: per cell, an untimed warm-up of at least kWarmupWorkMs of measured work (the per-frame work, nvof_frame + p2m_est +
// p2m_est_rb summed) before the timed frames; the GPU clocks, P-state, temperature and throttle reasons through the repo's NVML
// loader (SoakCommon::NvmlTelemetryMonitor, tests/support/NvmlTelemetry.h) right before and right after the timed frames. A cell whose
// clocks dropped (LlbClocksHeld) runs once more from a fresh warm-up; if they drop again its rows are written with status
// rejected_clocks and must not be used (reported, not a failure: the machine was not steady, the bench did nothing wrong).
//
// Output: per cell and form, the median / p95 / max / mean ms over the timed frames (kTimedFrames = 600, the spec minimum, or more
// with VP_LLBENCH_FRAMES), in the test log ("LLBENCH ..." lines) and, when VP_LLBENCH_OUT is set, a CSV (see LlbCsvHeader).
// Environment: VP_TEST_BENCH=1 (the repo's bench opt-in), VP_TEST_GPU=hardware with VP_TEST_ADAPTER=NVIDIA (the matcher's libplacebo
// device on the NVIDIA adapter), VP_LLBENCH_OUT (CSV path, optional), VP_LLBENCH_CLIP (manifest id), VP_LLBENCH_FRAMES (>= 600).
// No film frame is written anywhere: the CSV holds numbers only.
#include "pch.h"
#include <VP-V/tests/VpLutGpuTestSupport.h>
#include <VP-V/modules/control/config/VpvRendererFields.h>
#include <VP-V/modules/input/source_analysis/lane/LaneCpuProducts.h>
#include <VP-V/modules/input/source_analysis/lane/P1EngineHalf.h>
#include <VP-V/modules/motion/estimation/MatcherSettings.h>
#include <VP-V/modules/motion/estimation/MotionAheadProducer.h>
#include <VP-V/modules/motion/estimation/NvOpticalFlow.h>
#include <VP-V/modules/motion/estimation/VectorEngine.h>
#include <VP-V/tests/support/HardwarePrerequisites.h>
#include <VP-V/tests/support/NvmlTelemetry.h>
#include <VP-V/tests/support/RealClipLibrary.h>

#include <dxgi1_2.h>
#include <libplacebo/d3d11.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

namespace
{
	using LlbClock = std::chrono::steady_clock;

	// The spec's minimum timed frames per cell (CFA-5: "frames >= 600 per cell").
	constexpr int kTimedFrames = 600;
	// The spec's warm-up: at least 2 s of the measured per-frame work before the first timed frame.
	constexpr double kWarmupWorkMs = 2000.0;
	// The pan turns every kPanLeg frames (a triangle path; see LlbSyntheticPan).
	constexpr int kPanLeg = 64;
	// The synthetic content's rate: the library's mid pan clip (timing\motion\pan_480pxs_5994p) whose motion it mirrors.
	constexpr double kSyntheticRateHz = 60000.0 / 1001.0;

	enum LlbForm { kNvofExec, kNvofExecRb, kNvofFrame, kP2mEst, kP2mEstRb, kFormCount };
	const char* const kFormNames[kFormCount] = { "nvof_exec", "nvof_exec_rb", "nvof_frame", "p2m_est", "p2m_est_rb" };

	std::string LlbEnv(const char* name)
	{
		char* v = nullptr;
		size_t n = 0;
		std::string out;
		if (_dupenv_s(&v, &n, name) == 0 && v)
			out = v;
		std::free(v);
		return out;
	}

	double LlbMs(LlbClock::time_point from, LlbClock::time_point to)
	{
		return std::chrono::duration<double, std::milli>(to - from).count();
	}

	struct LlbSummary
	{
		size_t count = 0;
		double median = 0.0, p95 = 0.0, max = 0.0, mean = 0.0;
	};

	// Nearest-rank statistics: the percentile q is the sample at rank ceil(q * n) (1-based) of the sorted times, an observed frame
	// time, never an interpolated one: the p95 and max a frame budget is compared with are times a frame really took.
	LlbSummary LlbSummarize(std::vector<double> ms)
	{
		LlbSummary s;
		s.count = ms.size();
		if (ms.empty())
			return s;
		std::sort(ms.begin(), ms.end());
		auto rank = [&ms](double q) {
			const size_t r = static_cast<size_t>(std::ceil(q * static_cast<double>(ms.size())));
			return ms[(std::max)(r, static_cast<size_t>(1)) - 1];
		};
		s.median = rank(0.50);
		s.p95 = rank(0.95);
		s.max = ms.back();
		double sum = 0.0;
		for (double v : ms)
			sum += v;
		s.mean = sum / static_cast<double>(ms.size());
		return s;
	}

	// The cell's clocks held through its timed frames. Derivation (the same constants as NvmlTelemetryMonitor::IsSteadyP0 in
	// tests/support/NvmlTelemetry.h): GPU Boost moves the graphics clock in 15 MHz bins, so a DROP of more than 3 bins (45 MHz) is a
	// real clock change, not a bin flicker; a higher P-state number after than before is a slower performance state; the thermal /
	// power-brake slowdown bits (SwThermal 0x20, HwThermal 0x40, HwPowerBrake 0x80) mean the GPU was held back during the block.
	// P0 itself is not required (IsSteadyP0's verdict is logged beside it): a light load may hold a lower state just as steadily.
	// A clock RISE is not a drop (it is logged, the figures stay usable); an unknown P-state (-1) skips only the P-state test.
	bool LlbClocksHeld(const SoakCommon::GpuTelemetrySnapshot& before, const SoakCommon::GpuTelemetrySnapshot& after, std::string& why)
	{
		static constexpr double kThreeBoostBinsMhz = 3.0 * 15.0;
		static constexpr unsigned long long kThermalOrPowerBrakeMask = 0x20ULL | 0x40ULL | 0x80ULL;
		why.clear();
		if (!before.available || !after.available)
		{
			why = "NVML unavailable: " + (before.available ? after.reasonDetail : before.reasonDetail);
			return false;
		}
		const double drop = static_cast<double>(before.graphicsMhz) - static_cast<double>(after.graphicsMhz);
		if (drop > kThreeBoostBinsMhz)
		{
			why = "graphics clock dropped " + std::to_string(before.graphicsMhz) + " -> " + std::to_string(after.graphicsMhz) + " MHz (> 45 MHz)";
			return false;
		}
		if (before.pstate >= 0 && after.pstate >= 0 && after.pstate > before.pstate)
		{
			why = "P-state dropped P" + std::to_string(before.pstate) + " -> P" + std::to_string(after.pstate);
			return false;
		}
		if (((before.throttleReasons | after.throttleReasons) & kThermalOrPowerBrakeMask) != 0)
		{
			std::ostringstream os;
			os << "thermal / power-brake throttle (before 0x" << std::hex << before.throttleReasons << ", after 0x" << after.throttleReasons << ")";
			why = os.str();
			return false;
		}
		return true;
	}

	// One 8-bit luma frame per call, at the cell's size.
	class LlbSource
	{
	public:
		virtual ~LlbSource() = default;
		virtual bool Next(std::vector<uint8_t>& luma) = 0;
	};

	// The synthetic pan: DejudderTexture panned 8 px per frame across and 2 down at 1080 lines, scaled with the height (the same
	// picture-relative motion at 2160 lines). 8 px x 59.94 frames/s = 480 px/s, the library's mid pan (pan_480pxs_5994p). The path
	// is a triangle wave turning every kPanLeg frames, so the base picture is finite and the motion never stops.
	class LlbSyntheticPan : public LlbSource
	{
	public:
		LlbSyntheticPan(int width, int height) : w(width), h(height)
		{
			sx = (std::max)(1, static_cast<int>(std::lround(8.0 * height / 1080.0)));
			sy = (std::max)(1, static_cast<int>(std::lround(2.0 * height / 1080.0)));
			bw = w + sx * kPanLeg;
			bh = h + sy * kPanLeg;
			base.resize(static_cast<size_t>(bw) * static_cast<size_t>(bh));
			for (int y = 0; y < bh; ++y)
				for (int x = 0; x < bw; ++x)
					base[static_cast<size_t>(y) * bw + x] = static_cast<uint8_t>(DejudderTexture(x, y) >> 8);
		}
		bool Next(std::vector<uint8_t>& luma) override
		{
			const int leg = frame % (2 * kPanLeg);
			const int step = leg < kPanLeg ? leg : 2 * kPanLeg - leg;
			++frame;
			const int ox = step * sx, oy = step * sy;
			luma.resize(static_cast<size_t>(w) * static_cast<size_t>(h));
			for (int y = 0; y < h; ++y)
				std::memcpy(&luma[static_cast<size_t>(y) * w], &base[static_cast<size_t>(y + oy) * bw + ox], static_cast<size_t>(w));
			return true;
		}

	private:
		int w = 0, h = 0, sx = 1, sy = 1, bw = 0, bh = 0, frame = 0;
		std::vector<uint8_t> base;
	};

	// The real clip through the library's decoder, scaled to the cell size (bicubic; the picture fills the raster).
	class LlbClipSource : public LlbSource
	{
	public:
		bool Open(const RealClip::Manifest& manifest, const RealClip::Clip& clip, int width, int height, std::string& why)
		{
			bytes = static_cast<size_t>(width) * static_cast<size_t>(height);
			const std::string filter = "scale=" + std::to_string(width) + ":" + std::to_string(height) + ":flags=bicubic";
			return decoder.OpenRaw(manifest, clip, filter, "gray", why);
		}
		bool Next(std::vector<uint8_t>& luma) override { return decoder.NextRaw(luma, bytes); }

	private:
		RealClip::Decoder decoder;
		size_t bytes = 0;
	};

	CComPtr<ID3D11Texture2D> LlbTexture(ID3D11Device* device, int w, int h, DXGI_FORMAT format, bool staging)
	{
		D3D11_TEXTURE2D_DESC desc{};
		desc.Width = static_cast<UINT>(w);
		desc.Height = static_cast<UINT>(h);
		desc.MipLevels = 1;
		desc.ArraySize = 1;
		desc.Format = format;
		desc.SampleDesc.Count = 1;
		desc.Usage = staging ? D3D11_USAGE_STAGING : D3D11_USAGE_DEFAULT;
		desc.BindFlags = staging ? 0 : (D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
		desc.CPUAccessFlags = staging ? D3D11_CPU_ACCESS_READ : 0;
		CComPtr<ID3D11Texture2D> tex;
		device->CreateTexture2D(&desc, nullptr, &tex);
		return tex;
	}

	// The engine device's queue to idle (the same wait as NvOpticalFlow::Engine::Run's timed path).
	void LlbDrain(ID3D11DeviceContext* context, ID3D11Query* query)
	{
		context->End(query);
		context->Flush();
		while (context->GetData(query, nullptr, 0, 0) == S_FALSE) {}
	}

	// The matcher's settings as the renderer builds them on the profile defaults (VectorEngineEstimate.inl, RunDejudderEstimate).
	Dejudder::Settings LlbMatcherSettings(double sourceHz, bool hostReadable)
	{
		const VpvRenderer::Fields profile{};
		Dejudder::Settings settings = MatcherSettingsFromProfile::MatcherSettings(profile, Dejudder::Settings());
		settings.sourceHz = sourceHz;
		settings.generalRates = profile.generalRateFixes;
		settings.hostReadable = hostReadable;
		return settings;
	}

	// One cell: one resolution, one content, every form on every frame.
	class LlbCell
	{
	public:
		LlbCell(ID3D11Device* deviceIn, ID3D11DeviceContext* contextIn, pl_gpu gpuIn, pl_log logIn, int widthIn, int heightIn, double hzIn)
			: device(deviceIn), context(contextIn), gpu(gpuIn), log(logIn), width(widthIn), height(heightIn), sourceHz(hzIn)
		{
		}

		// The engine, its textures and the two matchers. False with `why` when the engine does not open.
		bool Open(std::string& why)
		{
			const Dejudder::Settings live = LlbMatcherSettings(sourceHz, false);
			int halvings = 0;
			VpMotion::VectorEngine::SizeFor(live.lowRes, width, height, engineW, engineH, halvings);
			if (!engine.Open(device, context, engineW, engineH, NvOpticalFlow::Preset::Slow, true))
			{
				why = engine.LastError();
				return false;
			}
			gridW = (engineW + NvOpticalFlow::Engine::Grid - 1) / NvOpticalFlow::Engine::Grid;
			gridH = (engineH + NvOpticalFlow::Engine::Grid - 1) / NvOpticalFlow::Engine::Grid;
			for (int i = 0; i < 2; ++i)
			{
				input[i] = LlbTexture(device, engineW, engineH, NvOpticalFlow::Engine::InputFormat(), false);
				flow[i] = LlbTexture(device, gridW, gridH, NvOpticalFlow::Engine::FlowFormat(), false);
				cost[i] = LlbTexture(device, gridW, gridH, NvOpticalFlow::Engine::CostFormat(), false);
				flowRead[i] = LlbTexture(device, gridW, gridH, NvOpticalFlow::Engine::FlowFormat(), true);
				costRead[i] = LlbTexture(device, gridW, gridH, NvOpticalFlow::Engine::CostFormat(), true);
				Assert::IsTrue(input[i] && flow[i] && cost[i] && flowRead[i] && costRead[i], L"LLBENCH setup: engine textures");
			}
			D3D11_QUERY_DESC q{};
			q.Query = D3D11_QUERY_EVENT;
			Assert::IsTrue(SUCCEEDED(device->CreateQuery(&q, &done)), L"LLBENCH setup: event query");
			warpLive.reset(new Dejudder::MotionWarp(log, gpu, live));
			warpReadable.reset(new Dejudder::MotionWarp(log, gpu, LlbMatcherSettings(sourceHz, true)));
			p010 = std::make_shared<std::vector<uint16_t>>(static_cast<size_t>(width) * height * 3 / 2, static_cast<uint16_t>(512 << 6));
			pool.Start(2);   // the producer's own half-luma pool width (MotionAheadProducer.cpp Start: frontPool.Start(2))
			return true;
		}

		// One frame: every form on the pair (previous, this frame). `record` keeps the times; the work is returned (ms) either way.
		double Step(const std::vector<uint8_t>& luma, bool record)
		{
			++sequence;
			// The frame as the renderer holds it: its P010 analysis source and the matcher's planes (made untimed: they exist live).
			for (size_t i = 0; i < luma.size(); ++i)
				(*p010)[i] = static_cast<uint16_t>(luma[i] << 8);   // the 8-bit code v as the 10-bit code 4v in P010's high bits
			AnalysisLumaSource base;
			base.data = reinterpret_cast<const uint8_t*>(p010->data());
			base.dataBytes = p010->size() * 2;
			base.width = width;
			base.height = height;
			base.rowBytes = static_cast<size_t>(width) * 2;
			base.chromaRowBytes = static_cast<size_t>(width) * 2;
			base.format = AnalysisLumaFormat::P010;
			base.backingOwner = p010;
			const VpvAnalysisLumaSource source(base);
			frame.width = width;
			frame.height = height;
			frame.luma.resize(luma.size());
			for (size_t i = 0; i < luma.size(); ++i)
				frame.luma[i] = static_cast<uint16_t>(luma[i] << 8);
			frame.chroma.assign(static_cast<size_t>(width / 2) * height * 2, static_cast<uint16_t>(32768));
			std::unique_ptr<DejudderGpuPlanes> current(new DejudderGpuPlanes());
			UploadDejudderFrame(gpu, frame, *current);
			pl_gpu_finish(gpu);

			// nvof_frame starts here: the engine luma and its upload, drained.
			const int slot = static_cast<int>(sequence & 1);
			const auto tLuma = LlbClock::now();
			const std::vector<uint8_t>* engineLuma = EngineLuma(source);
			Assert::IsNotNull(engineLuma, L"LLBENCH setup: the producer's engine luma (HalfLuma8 / quarter step) did not make the engine size");
			context->UpdateSubresource(input[slot], 0, nullptr, engineLuma->data(), static_cast<UINT>(engineW), 0);
			LlbDrain(context, done);
			double work = 0.0;
			if (previous)
			{
				// nvof_exec / nvof_exec_rb: from the drained upload. The first pair continues no pair (HintsApply).
				const auto tExec = LlbClock::now();
				const bool continuous = sequence > 2;
				if (!engine.Run(input[1 - slot], input[slot], flow[0], flow[1], cost[0], cost[1], nullptr, continuous))
				{
					const std::string& error = engine.LastError();
					Assert::Fail((L"LLBENCH setup: the engine execute failed: " + std::wstring(error.begin(), error.end())).c_str());
				}
				LlbDrain(context, done);
				const auto tRun = LlbClock::now();
				ReadBack();
				const auto tRead = LlbClock::now();

				// p2m_est / p2m_est_rb: the same pair, the frame numbers on the planes (the live plane reuse).
				Dejudder::Planes a = previous->planes, b = current->planes;
				a.sequence = sequence - 1;
				b.sequence = sequence;
				pl_gpu_finish(gpu);
				const auto tEst = LlbClock::now();
				if (!warpLive->Estimate(a, b))
					++estimateFalse;
				pl_gpu_finish(gpu);
				const auto tEstDone = LlbClock::now();
				const auto tEstRb = LlbClock::now();
				if (!warpReadable->Estimate(a, b))
					++estimateFalse;
				// An estimate that returned false may leave no field yet: counted (fieldMissing), the download is then not made.
				pl_tex field = warpReadable->Field();
				if (field)
				{
					fieldBytes.resize(static_cast<size_t>(field->params.w) * field->params.h * field->params.format->texel_size);
					pl_tex_transfer_params download{};
					download.tex = field;
					download.ptr = fieldBytes.data();
					Assert::IsTrue(pl_tex_download(gpu, &download), L"LLBENCH setup: the matcher's field download failed");
				}
				else
				{
					++fieldMissing;
				}
				const auto tEstRbDone = LlbClock::now();

				const double times[kFormCount] = { LlbMs(tExec, tRun), LlbMs(tExec, tRead), LlbMs(tLuma, tRead), LlbMs(tEst, tEstDone),
					LlbMs(tEstRb, tEstRbDone) };
				if (record)
					for (int f = 0; f < kFormCount; ++f)
						ms[f].push_back(times[f]);
				work = times[kNvofFrame] + times[kP2mEst] + times[kP2mEstRb];
				lastNoPairAhead = warpLive->NoPairAhead();
			}
			previous = std::move(current);
			return work;
		}

		void ClearTimes()
		{
			for (int f = 0; f < kFormCount; ++f)
				ms[f].clear();
			estimateFalse = 0;
			fieldMissing = 0;
		}

		int engineW = 0, engineH = 0;
		std::vector<double> ms[kFormCount];
		unsigned long long estimateFalse = 0, fieldMissing = 0;
		bool lastNoPairAhead = false;

	private:
		// The producer's engine luma for this frame (Producer::LumaAtTarget): HalfLuma8, then the shared quarter law when the engine
		// size is half the half size. Null when neither is the engine size (the producer publishes nothing then).
		const std::vector<uint8_t>* EngineLuma(const VpvAnalysisLumaSource& source)
		{
			int halfW = 0, halfH = 0;
			if (!MotionAhead::HalfLuma8(source, half, halfW, halfH, &pool))
				return nullptr;
			if (halfW == engineW && halfH == engineH)
				return &half;
			if (engineW != (halfW + 1) / 2 || engineH != (halfH + 1) / 2)
				return nullptr;
			quarter.resize(static_cast<size_t>(engineW) * engineH);
			VpLaneProducts::Engine8Quarter(half.data(), static_cast<uint32_t>(halfW), static_cast<uint32_t>(halfH), quarter.data());
			return &quarter;
		}

		// The producer's readback (MapAndForwardStagingSet): both flows and costs to STAGING, completion, Map + row copies.
		void ReadBack()
		{
			for (int i = 0; i < 2; ++i)
			{
				context->CopyResource(flowRead[i], flow[i]);
				context->CopyResource(costRead[i], cost[i]);
			}
			LlbDrain(context, done);
			const size_t cells = static_cast<size_t>(gridW) * gridH;
			for (int i = 0; i < 2; ++i)
			{
				vectors[i].resize(cells * 2);
				costs[i].resize(cells);
				D3D11_MAPPED_SUBRESOURCE map{};
				Assert::IsTrue(SUCCEEDED(context->Map(flowRead[i], 0, D3D11_MAP_READ, 0, &map)), L"LLBENCH setup: staging flow map failed");
				for (int y = 0; y < gridH; ++y)
					std::memcpy(&vectors[i][static_cast<size_t>(y) * gridW * 2], static_cast<const uint8_t*>(map.pData) + static_cast<size_t>(y) * map.RowPitch,
						static_cast<size_t>(gridW) * 4);
				context->Unmap(flowRead[i], 0);
				Assert::IsTrue(SUCCEEDED(context->Map(costRead[i], 0, D3D11_MAP_READ, 0, &map)), L"LLBENCH setup: staging cost map failed");
				for (int y = 0; y < gridH; ++y)
					std::memcpy(&costs[i][static_cast<size_t>(y) * gridW], static_cast<const uint8_t*>(map.pData) + static_cast<size_t>(y) * map.RowPitch,
						static_cast<size_t>(gridW));
				context->Unmap(costRead[i], 0);
			}
		}

		ID3D11Device* device = nullptr;
		ID3D11DeviceContext* context = nullptr;
		pl_gpu gpu = nullptr;
		pl_log log = nullptr;
		int width = 0, height = 0, gridW = 0, gridH = 0;
		double sourceHz = 0.0;
		uint64_t sequence = 0;
		NvOpticalFlow::Engine engine;
		CComPtr<ID3D11Texture2D> input[2], flow[2], cost[2], flowRead[2], costRead[2];
		CComPtr<ID3D11Query> done;
		std::unique_ptr<Dejudder::MotionWarp> warpLive, warpReadable;
		std::unique_ptr<DejudderGpuPlanes> previous;
		DejudderFrame frame;
		std::shared_ptr<std::vector<uint16_t>> p010;
		VpLaneProducts::HalfLumaPool pool;
		std::vector<uint8_t> half, quarter, costs[2];
		std::vector<int16_t> vectors[2];
		std::vector<uint8_t> fieldBytes;
	};

	const char* LlbCsvHeader()
	{
		return "content,width,height,engine_w,engine_h,source_hz,form,frames,median_ms,p95_ms,max_ms,mean_ms,warmup_work_s,warmup_frames,attempts,"
			"status,gfx_mhz_before,gfx_mhz_after,mem_mhz_before,mem_mhz_after,pstate_before,pstate_after,temp_c_before,temp_c_after,"
			"throttle_before,throttle_after,estimate_false,field_missing\n";
	}
}

namespace VideoProcessorTest
{
	TEST_CLASS(LowLatencyVectorCostBenchTests)
	{
	public:
		// The bench's own arithmetic on the CPU (the negative controls of what the bench reports): the nearest-rank statistics and the
		// clock gate. A gate that accepted every run, or percentiles off by one rank, fail here.
		TEST_METHOD(LowLatencyBenchSummaryAndClockGate)
		{
			std::vector<double> v;
			for (int i = 100; i >= 1; --i)
				v.push_back(static_cast<double>(i));
			const LlbSummary s = LlbSummarize(v);
			Assert::AreEqual(static_cast<size_t>(100), s.count);
			Assert::AreEqual(50.0, s.median, 1e-12, L"median = rank ceil(0.5 * 100) = 50");
			Assert::AreEqual(95.0, s.p95, 1e-12, L"p95 = rank ceil(0.95 * 100) = 95");
			Assert::AreEqual(100.0, s.max, 1e-12);
			Assert::AreEqual(50.5, s.mean, 1e-12);
			const LlbSummary one = LlbSummarize(std::vector<double>{ 7.0 });
			Assert::IsTrue(one.median == 7.0 && one.p95 == 7.0 && one.max == 7.0, L"one sample is every statistic");
			Assert::AreEqual(static_cast<size_t>(0), LlbSummarize(std::vector<double>()).count, L"no samples, nothing summarised");

			SoakCommon::GpuTelemetrySnapshot before;
			before.available = true;
			before.graphicsMhz = 1500;
			before.memoryMhz = 6000;
			before.pstate = 2;
			SoakCommon::GpuTelemetrySnapshot after = before;
			std::string why;
			Assert::IsTrue(LlbClocksHeld(before, after, why), L"identical clocks hold");
			after.graphicsMhz = 1455;
			Assert::IsTrue(LlbClocksHeld(before, after, why), L"a 45 MHz drop (3 boost bins) is a flicker, not a drop");
			after.graphicsMhz = 1440;
			Assert::IsFalse(LlbClocksHeld(before, after, why), L"a 60 MHz drop (4 bins) rejects the cell");
			Assert::IsTrue(why.find("graphics clock dropped") != std::string::npos, L"the reason names the clock");
			after.graphicsMhz = 1600;
			Assert::IsTrue(LlbClocksHeld(before, after, why), L"a rise is not a drop");
			after = before;
			after.pstate = 3;
			Assert::IsFalse(LlbClocksHeld(before, after, why), L"a slower P-state rejects the cell");
			after = before;
			after.pstate = -1;
			Assert::IsTrue(LlbClocksHeld(before, after, why), L"an unknown P-state skips only the P-state test");
			after = before;
			after.throttleReasons = 0x40;
			Assert::IsFalse(LlbClocksHeld(before, after, why), L"hardware thermal slowdown rejects the cell");
			after.throttleReasons = 0x04;   // SwPowerCap: not a thermal / power-brake bit
			Assert::IsTrue(LlbClocksHeld(before, after, why), L"a power-cap note alone is not a brake");
			after = before;
			after.available = false;
			after.reasonDetail = "nvml.dll not found";
			Assert::IsFalse(LlbClocksHeld(before, after, why), L"no NVML: steady clocks cannot be shown");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(LowLatencySingleFrameVectorCostBench)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Bench")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LowLatencySingleFrameVectorCostBench)
		{
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Bench, "LowLatencySingleFrameVectorCostBench",
				HardwarePrerequisites::BenchOptedIn(), "set VP_TEST_BENCH=1"))
				return;
			const auto benchStart = LlbClock::now();
			CComPtr<IDXGIFactory1> factory;
			CComPtr<IDXGIAdapter1> nvidia;
			if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))))
				for (UINT i = 0; !nvidia; ++i)
				{
					CComPtr<IDXGIAdapter1> adapter;
					if (factory->EnumAdapters1(i, &adapter) == DXGI_ERROR_NOT_FOUND)
						break;
					DXGI_ADAPTER_DESC1 desc{};
					adapter->GetDesc1(&desc);
					if (desc.VendorId == 0x10DE)
						nvidia = adapter;
				}
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Gpu, "LowLatencySingleFrameVectorCostBench", nvidia != nullptr,
				"no NVIDIA adapter (no optical flow engine)"))
				return;
			CComPtr<ID3D11Device> device;
			CComPtr<ID3D11DeviceContext> context;
			Assert::IsTrue(SUCCEEDED(D3D11CreateDevice(nvidia, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr,
				&context)), L"LLBENCH setup: D3D11 device on the NVIDIA adapter");

			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"LLBENCH setup: the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			pl_d3d11 d3d = pl_d3d11_get(gpu);
			// The matcher and the engine on the SAME GPU, as live (the producer's device is on the render adapter): a WARP or integrated
			// fixture would time another device (set VP_TEST_GPU=hardware and VP_TEST_ADAPTER=NVIDIA).
			Assert::IsTrue(d3d && d3d->device && NvOpticalFlow::Sessions::AdapterKey(d3d->device) == NvOpticalFlow::Sessions::AdapterKey(device),
				L"LLBENCH setup: the libplacebo device is not on the NVIDIA adapter (VP_TEST_GPU=hardware, VP_TEST_ADAPTER=NVIDIA)");

			SoakCommon::NvmlTelemetryMonitor nvml;
			const SoakCommon::GpuTelemetrySnapshot probe = nvml.Query();
			Assert::IsTrue(probe.available, (L"LLBENCH setup: NVML cannot read the clocks, steady clocks cannot be shown: " +
				std::wstring(probe.reasonDetail.begin(), probe.reasonDetail.end())).c_str());

			const std::string outPath = LlbEnv("VP_LLBENCH_OUT");
			std::ofstream csv;
			if (!outPath.empty())
			{
				csv.open(outPath, std::ios::trunc);
				Assert::IsTrue(static_cast<bool>(csv), L"LLBENCH setup: cannot write VP_LLBENCH_OUT");
				csv << LlbCsvHeader();
			}
			const int framesEnv = std::atoi(LlbEnv("VP_LLBENCH_FRAMES").c_str());
			const int timedFrames = (std::max)(kTimedFrames, framesEnv);

			// The real clip (when present): the manifest's entry, its file and ffmpeg.
			const std::string clipId = LlbEnv("VP_LLBENCH_CLIP").empty() ? std::string("meridian_5994p_3min") : LlbEnv("VP_LLBENCH_CLIP");
			const RealClip::Manifest manifest = RealClip::Manifest::Load();
			const RealClip::Clip* clip = manifest.Loaded() ? manifest.Find(clipId) : nullptr;
			std::string clipMissing;
			if (!manifest.Loaded())
				clipMissing = "no clip manifest (" + manifest.error + ")";
			else if (!clip)
				clipMissing = "clip " + clipId + " is not in " + manifest.path;
			else if (!RealClip::FileExists(manifest.FullPath(*clip)))
				clipMissing = "clip file missing: " + manifest.FullPath(*clip);
			else if (!RealClip::FileExists(manifest.ffmpeg))
				clipMissing = "ffmpeg missing: " + manifest.ffmpeg;

			struct Size { int w, h; };
			const Size sizes[2] = { { 1920, 1080 }, { 3840, 2160 } };
			bool engineSeen = false;
			int cellsRun = 0;
			for (const Size& size : sizes)
			{
				for (int content = 0; content < 2; ++content)
				{
					const bool real = content == 1;
					const std::string contentName = real ? "clip:" + clipId : std::string("synthetic_pan");
					const double sourceHz = real && clip ? clip->RateHz() : kSyntheticRateHz;
					if (real && !clipMissing.empty())
					{
						Logger::WriteMessage(("LLBENCH NOT-RUN " + contentName + " " + std::to_string(size.w) + "x" + std::to_string(size.h) + ": " +
							clipMissing + "\n").c_str());
						if (csv.is_open())
							for (int f = 0; f < kFormCount; ++f)
								csv << contentName << ',' << size.w << ',' << size.h << ",0,0," << sourceHz << ',' << kFormNames[f]
									<< ",0,0,0,0,0,0,0,0,not_run,0,0,0,0,-1,-1,0,0,0,0,0,0\n";
						continue;
					}
					std::unique_ptr<LlbSource> source;
					std::unique_ptr<LlbCell> cell;
					SoakCommon::GpuTelemetrySnapshot before, after;
					std::string clockWhy;
					bool held = false;
					double warmupWorkMs = 0.0;
					int warmupFrames = 0, attempts = 0;
					for (attempts = 1; attempts <= 2; ++attempts)
					{
						// A fresh cell and a fresh source per attempt: the retry warms up from the start.
						cell.reset();
						cell.reset(new LlbCell(device, context, gpu, fixture.Log(), size.w, size.h, sourceHz));
						std::string why;
						const bool opened = cell->Open(why);
						if (!engineSeen)
						{
							// The first open decides whether this machine has the engine at all (the one skip the spec allows).
							if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Gpu, "LowLatencySingleFrameVectorCostBench", opened,
								"optical flow engine not available: " + why))
								return;
							engineSeen = true;
						}
						Assert::IsTrue(opened, (L"LLBENCH setup: the engine opened on an earlier cell and not on this one: " +
							std::wstring(why.begin(), why.end())).c_str());
						if (real)
						{
							std::unique_ptr<LlbClipSource> clipSource(new LlbClipSource());
							Assert::IsTrue(clipSource->Open(manifest, *clip, size.w, size.h, why),
								(L"LLBENCH setup: the clip decoder did not start: " + std::wstring(why.begin(), why.end())).c_str());
							source = std::move(clipSource);
						}
						else
						{
							source.reset(new LlbSyntheticPan(size.w, size.h));
						}
						std::vector<uint8_t> luma;
						warmupWorkMs = 0.0;
						warmupFrames = 0;
						while (warmupWorkMs < kWarmupWorkMs)
						{
							Assert::IsTrue(source->Next(luma), L"LLBENCH setup: the content ran out during the warm-up");
							warmupWorkMs += cell->Step(luma, false);
							++warmupFrames;
						}
						cell->ClearTimes();
						before = nvml.Query();
						while (static_cast<int>(cell->ms[kNvofExec].size()) < timedFrames)
						{
							Assert::IsTrue(source->Next(luma), L"LLBENCH setup: the content ran out during the timed frames (clip too short)");
							cell->Step(luma, true);
						}
						after = nvml.Query();
						held = LlbClocksHeld(before, after, clockWhy);
						std::string p0Why;
						const bool steadyP0 = SoakCommon::NvmlTelemetryMonitor::IsSteadyP0(before, after, p0Why);
						Logger::WriteMessage(("LLBENCH clocks " + contentName + " " + std::to_string(size.w) + "x" + std::to_string(size.h) + " attempt " +
							std::to_string(attempts) + ": before " + before.Format() + " | after " + after.Format() + " | held=" + (held ? "yes" : "no (" +
							clockWhy + ")") + " | steady_p0=" + (steadyP0 ? "yes" : "no (" + p0Why + ")") + "\n").c_str());
						if (held)
							break;
					}
					attempts = (std::min)(attempts, 2);
					++cellsRun;
					const char* status = held ? "ok" : "rejected_clocks";
					for (int f = 0; f < kFormCount; ++f)
					{
						const LlbSummary s = LlbSummarize(cell->ms[f]);
						char line[400];
						std::snprintf(line, sizeof(line),
							"LLBENCH %s %dx%d engine %dx%d %s: median %.3f ms, p95 %.3f ms, max %.3f ms, mean %.3f ms, frames %zu, status %s\n",
							contentName.c_str(), size.w, size.h, cell->engineW, cell->engineH, kFormNames[f], s.median, s.p95, s.max, s.mean, s.count, status);
						Logger::WriteMessage(line);
						if (csv.is_open())
						{
							csv << contentName << ',' << size.w << ',' << size.h << ',' << cell->engineW << ',' << cell->engineH << ',' << sourceHz << ','
								<< kFormNames[f] << ',' << s.count << ',' << s.median << ',' << s.p95 << ',' << s.max << ',' << s.mean << ','
								<< warmupWorkMs / 1000.0 << ',' << warmupFrames << ',' << attempts << ',' << status << ',' << before.graphicsMhz << ','
								<< after.graphicsMhz << ',' << before.memoryMhz << ',' << after.memoryMhz << ',' << before.pstate << ',' << after.pstate << ','
								<< before.temperatureC << ',' << after.temperatureC << ",0x" << std::hex << before.throttleReasons << ",0x"
								<< after.throttleReasons << std::dec << ',' << cell->estimateFalse << ',' << cell->fieldMissing << '\n';
						}
						Assert::IsTrue(s.count >= static_cast<size_t>(timedFrames), L"LLBENCH setup: a form has fewer timed frames than asked");
					}
					Logger::WriteMessage(("LLBENCH " + contentName + " " + std::to_string(size.w) + "x" + std::to_string(size.h) + ": warm-up " +
						std::to_string(warmupWorkMs / 1000.0) + " s of work over " + std::to_string(warmupFrames) + " frames, estimate false " +
						std::to_string(cell->estimateFalse) + ", field missing " + std::to_string(cell->fieldMissing) + ", no pair ahead (P2m) " +
							(cell->lastNoPairAhead ? "yes" : "no") + "\n").c_str());
				}
			}
			if (csv.is_open())
			{
				csv.flush();
				Assert::IsTrue(csv.good(), L"LLBENCH setup: the CSV write failed");
				csv.close();
			}
			Assert::IsTrue(cellsRun >= 2, L"LLBENCH setup: the synthetic cells (both sizes) must run");
			Logger::WriteMessage(("LLBENCH done: " + std::to_string(cellsRun) + " cells in " +
				std::to_string(LlbMs(benchStart, LlbClock::now()) / 1000.0) + " s" + (outPath.empty() ? std::string() : ", CSV " + outPath) + "\n").c_str());
		}
	};
}
