// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// LS-IN-SRM red (spec D:\codex\vp-handover\p3-audit\ls-in-srm-spec.md, contract items 1-5). CPU only (no GPU, no footage):
//   SR-5  the look-ahead tile job uses SourceResolution::PlaceTiles (the frame path's placement law) and the source's black level.
//   SR-6  Monitor::PostDiscontinuity (any thread, queued) is applied at the next frame boundary on the render thread, in frame order.
//   SR-7  FrameCutJudge::Frame's assumed period is a visible "rate assumed" site; FrameQuiet::LeadFrames is a time, not a frame count.
//   SR-8  kernel fits run only with rebase_kernel_match on or while source identity needs the kernel (Monitor::KernelFits).
//   SR-9  the Original pathway stops the env-only source-identity estimator (Monitor::SourceIdEstimatorRunning).
// Every bar below is derived in a comment next to it (rule 14). The old behaviour that fails each test is named in its header.
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/core/lib/GeneralRateAssumed.h>
#include <VP-V/modules/input/source_analysis/FrameQuiet.h>
#include <VP-V/modules/input/source_analysis/FrameQuietLead.h>
#include <VP-V/modules/input/source_analysis/SourceResolutionDetector.h>
#include <VP-V/modules/input/source_analysis/SourceResolutionMonitor.h>
#include <VP-V/modules/input/source_analysis/identity/SourceGeometryProduct.h>
#include <VP-V/modules/scaling/rebase/KernelInverse.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <memory>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace SourceResolutionResidualTestsNs
{
	using SourceResolutionMonitor::Monitor;
	using SourceResolutionMonitor::Snapshot;

	// The one per-frame interval of this file (24p film): every time below is a multiple of it or a monitor getter.
	constexpr double kFrameSeconds = 1.0 / 24.0;
	// The re-base pair of SourceResolutionConventionTests: uniform 960x540 on a 1920x1080 raster.
	constexpr int kW = 1920, kH = 1080;
	constexpr double kUniform = 960.0 / 1920.0;
	// The host's default minimum confidence (VpvRendererFields.h sourceResolutionAutoMinConfidence = 0.8) and a confident reading.
	constexpr double kMinConfidence = 0.8, kConfident = 0.95;
	// Limited-range black at 10 bits (16 << 2) / 1023, as SubmitTiles computes it for PL_COLOR_LEVELS_LIMITED.
	constexpr double kLimitedBlack = 64.0 / 1023.0;
	// The AutoFactor agreement tolerance of a look-ahead verdict (|ratio - wanted| <= 0.02, SourceResolutionMonitor.cpp).
	constexpr double kAgreeRatio = 0.02;

	double Seconds(uint64_t sequence) { return static_cast<double>(sequence) * kFrameSeconds; }
	bool Has(const std::string& text, const char* part) { return text.find(part) != std::string::npos; }
	std::wstring W(const std::string& s) { return std::wstring(s.begin(), s.end()); }

	// A bounded wait (never unbounded): true as soon as `pred` holds, false when `budgetSeconds` ran out.
	template <class Pred> bool PollFor(Pred pred, double budgetSeconds)
	{
		const auto end = std::chrono::steady_clock::now() + std::chrono::duration<double>(budgetSeconds);
		while (!pred())
		{
			if (std::chrono::steady_clock::now() >= end) return pred();
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		return true;
	}
	// The budget for a worker to finish one job: 48 frame periods (two seconds at 24p), generous and still bounded.
	const double kWorkerBudget = 48.0 * kFrameSeconds;

	Snapshot Reading(double ratio, double confidence, unsigned long long moments, int width = kW, int height = kH)
	{
		Snapshot s;
		s.reading = true;
		s.nativeWidth = width;
		s.nativeHeight = height;
		s.declaredRatio = s.liveRatio = s.frameRatio = ratio;
		s.confidence = confidence;
		s.moments = s.cuts = moments;
		return s;
	}

	// The shared U7 / P4 readers: a cut exactly on the listed sequences, never blank (the event finder is deterministic and the
	// fallback sampling of the look-ahead's cheap check is not run, so every sampler read below is the job's tile copy).
	using CutSet = std::shared_ptr<std::set<uint64_t>>;
	void SetReaders(Monitor& m, const CutSet& cuts)
	{
		m.SetSharedSceneReader([cuts](uint64_t seq, Monitor::SharedSceneInput& out, const char**) {
			out.cut = cuts->count(seq) != 0;
			out.fade = false;
			return true;
		});
		m.SetSharedP4Reader([](uint64_t, Monitor::SharedP4Input& out, const char**) {
			out.blank = out.black = out.flat = false;
			out.mean = 0.5;
			return true;
		});
	}

	// Live mode: a confident lower reading, so auto wants a change and waits for a cut (the look-ahead then hunts for one).
	std::string Arm(Monitor& m, uint64_t render, int width, int height)
	{
		m.InjectResultForTest(Reading(kUniform, kConfident, 1, width, height), render);
		std::string why;
		m.AutoFactor(height, kMinConfidence, why, Seconds(render), render);
		return why;
	}

	// ---- SR-5 frames -----------------------------------------------------------------------------------------------------
	// An upscale (white noise at half resolution, bilinear x2) around `level` with sigma `sigma` (normalised), as
	// SourceResolutionHookTests' look-ahead frames; values are clamped to [0, 1] (full range: code 0 is black).
	std::vector<double> UpscaledNoise(int width, int height, unsigned seed, double level, double sigma)
	{
		std::mt19937 rng(seed);
		std::normal_distribution<double> noise(0.0, sigma);
		const int lw = width / 2, lh = height / 2;
		std::vector<double> low(static_cast<size_t>(lw) * lh);
		for (double& v : low) v = level + noise(rng);
		std::vector<double> f(static_cast<size_t>(width) * height);
		for (int y = 0; y < height; ++y)
			for (int x = 0; x < width; ++x)
			{
				const double u = (x + 0.5) * 0.5 - 0.5, w = (y + 0.5) * 0.5 - 0.5;
				const int x0 = (std::max)(0, (std::min)(lw - 2, static_cast<int>(std::floor(u))));
				const int y0 = (std::max)(0, (std::min)(lh - 2, static_cast<int>(std::floor(w))));
				const double fx = (std::min)(1.0, (std::max)(0.0, u - x0)), fy = (std::min)(1.0, (std::max)(0.0, w - y0));
				auto at = [&](int xx, int yy) { return low[static_cast<size_t>(yy) * lw + xx]; };
				const double top = (1 - fx) * at(x0, y0) + fx * at(x0 + 1, y0);
				const double bottom = (1 - fx) * at(x0, y0 + 1) + fx * at(x0 + 1, y0 + 1);
				f[static_cast<size_t>(y) * width + x] = (std::min)(1.0, (std::max)(0.0, (1 - fy) * top + fy * bottom));
			}
		return f;
	}

	int Code10(double v) { return static_cast<int>(std::lround((std::min)(1.0, (std::max)(0.0, v)) * 1023.0)); }

	// The frame path exactly as SubmitTiles feeds the worker: tiles of TileFor(h) at SourceResolution::PlaceTiles' origins,
	// normalised codes, the tile centres and base count, and the black level of the source's range (`blackLevel`).
	void AnalyseAsFramePath(Monitor& m, const std::vector<double>& f, int width, int height, double blackLevel, double t, uint64_t seq)
	{
		const int T = m.TileFor(height);
		int base = 0;
		const std::vector<SourceResolution::TilePlace> places = SourceResolution::PlaceTiles(0.0, 0.0, width, height, T, m.DenseGrid(), &base);
		Assert::IsFalse(places.empty(), L"fixture: the picture holds tiles");
		std::vector<float> tiles(places.size() * static_cast<size_t>(T) * T);
		std::vector<float> tileX, tileY;
		for (size_t i = 0; i < places.size(); ++i)
		{
			for (int y = 0; y < T; ++y)
				for (int x = 0; x < T; ++x)
				{
					const size_t src = static_cast<size_t>(places[i].y0 + y) * width + places[i].x0 + x;
					tiles[(i * T + y) * T + x] = static_cast<float>(Code10(f[src]) / 1023.0);
				}
			tileX.push_back(places[i].centreX);
			tileY.push_back(places[i].centreY);
		}
		m.AnalyseTilesForTest(tiles, static_cast<int>(places.size()), t, width, height, tileX, tileY, base, T, blackLevel, seq);
	}

	// One look-ahead job for picture (left, top, right, bottom) of a frame `fw` x `fh`: the tile copy's sampler reads, in order.
	struct AheadCopy
	{
		std::vector<std::pair<int, int>> reads;
		std::string armWhy;
		Monitor::AheadState state;
	};
	AheadCopy CopyOneAheadJob(int fw, int fh, int left, int top, int right, int bottom, const std::vector<double>* picture)
	{
		auto cuts = std::make_shared<std::set<uint64_t>>();
		Monitor m;
		SetReaders(m, cuts);
		AheadCopy out;
		const uint64_t render = 1;
		out.armWhy = Arm(m, render, fw, fh);
		const uint64_t event = render + Monitor::kLatencyFrames;   // how far the host's look-ahead runs ahead of the render sequence
		cuts->insert(event);
		std::vector<std::pair<int, int>>& reads = out.reads;
		const Monitor::LumaSampler luma = [&reads, picture, fw](int x, int y) {
			reads.emplace_back(x, y);
			return picture ? Code10((*picture)[static_cast<size_t>(y) * fw + x]) : 512;
		};
		m.LookAheadFrame(event, fw, fh, luma, left, top, right, bottom);
		Assert::IsTrue(PollFor([&] { return m.Ahead().ready; }, kWorkerBudget), L"fixture: the look-ahead worker analysed the job");
		out.state = m.Ahead();
		return out;
	}

	// ---- SR-6 drive: the host's frame order on the render thread ------------------------------------------------------------
	// A fake luma texture so FrameBegin (CPU only) sees a readable source: the renderer's frame boundary without a GPU.
	struct FakePicture
	{
		pl_tex_t tex{};
		pl_frame frame{};
		FakePicture(int w, int h)
		{
			tex.params.w = w;
			tex.params.h = h;
			tex.params.sampleable = true;
			frame.num_planes = 1;
			frame.planes[0].texture = &tex;
			frame.planes[0].components = 1;
			frame.repr.sys = PL_COLOR_SYSTEM_BT_709;
			frame.repr.levels = PL_COLOR_LEVELS_LIMITED;
			frame.repr.bits.sample_depth = 16;
			frame.repr.bits.color_depth = 10;
			frame.repr.bits.bit_shift = 6;
			frame.crop = { 0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h) };
		}
		FakePicture(const FakePicture&) = delete;
		FakePicture& operator=(const FakePicture&) = delete;
	};

	// Where the capture thread's discontinuity lands relative to frame k on the render thread.
	enum class Landing
	{
		PostBeforeDecision,     // PostDiscontinuity from another thread, between FrameBegin(k) and AutoFactor(k)
		PostAfterDecision,      // PostDiscontinuity from another thread, after AutoFactor(k), before FrameSubmit(k) (delayed)
		RenderThreadReference,  // Discontinuity on the render thread before frame k + 1 (the contract's reference)
		DirectBeforeDecision    // negative control: the old any-thread Discontinuity, between FrameBegin(k) and AutoFactor(k)
	};

	struct DiscontinuityRun
	{
		uint64_t engagedFirst = 0;   // the first engage (before the discontinuity)
		uint64_t k = 0;              // the frame during which the capture thread acts
		uint64_t resetFrame = 0;     // the first frame after engagedFirst whose decision is native at once
		uint64_t engageAfter = 0;    // the engage frame of the new era
		std::string trace;
	};

	const char* const kCause = "sr6 capture resync";

	// The renderer's per-frame order: FrameBegin -> (reading published) -> AutoFactor -> FrameSubmit (no GPU: counted skip).
	DiscontinuityRun RunDiscontinuity(Landing landing, unsigned delayMs)
	{
		Monitor m;
		FakePicture picture(kW, kH);
		DiscontinuityRun out;
		uint64_t seq = 0;
		unsigned long long frames = 0;
		std::string why;
		auto begin = [&]() {
			++seq;
			m.FrameBegin(picture.frame, seq, Seconds(seq));
		};
		auto decide = [&](double ratio, double confidence, unsigned long long moments) {
			Snapshot s = Reading(ratio, confidence, moments);
			s.frames = ++frames;
			m.InjectResultForTest(s, seq);
			const double f = m.AutoFactor(kH, kMinConfidence, why, Seconds(seq), seq);
			out.trace += std::to_string(seq) + ":" + std::to_string(f) + (why.empty() ? std::string() : " (" + why + ")") + "\n";
			return f;
		};
		auto submit = [&]() { m.FrameSubmit(nullptr, nullptr, picture.frame, seq); };
		// The R4b pattern (SourceResolutionLatchStaleTests): a native frame sets the cut baseline, the lower reading arms at
		// moments M, the next moment (a cut) engages.
		const unsigned long long M = 3;
		begin();
		decide(1.0, 0.0, M);
		submit();
		for (int i = 0; i < 3; ++i)
		{
			begin();
			Assert::AreEqual(1.0, decide(kUniform, kConfident, M), 0.0, W("fixture: armed, not engaged\n" + out.trace).c_str());
			submit();
		}
		begin();
		Assert::AreEqual(kUniform, decide(kUniform, kConfident, M + 1), 1e-12, W("fixture: engaged at the cut\n" + out.trace).c_str());
		out.engagedFirst = seq;
		submit();
		// Frame k: engaged, then the capture thread acts. The worker is held so its reset runs at a point the test chooses.
		m.SetWorkerPausedForTest(true);
		begin();
		out.k = seq;
		std::atomic<bool> decided{ false };
		std::thread capture;
		struct ScopedCaptureJoin
		{
			std::atomic<bool>& decidedFlag;
			std::thread& th;
			~ScopedCaptureJoin()
			{
				decidedFlag.store(true, std::memory_order_release);
				if (th.joinable()) th.join();
			}
		} captureGuard{ decided, capture };
		if (landing == Landing::PostBeforeDecision)
		{
			capture = std::thread([&m, delayMs] {
				std::this_thread::sleep_for(std::chrono::milliseconds(delayMs));
				m.PostDiscontinuity(kCause);
			});
			capture.join();
		}
		else if (landing == Landing::DirectBeforeDecision)
		{
			capture = std::thread([&m, delayMs] {
				std::this_thread::sleep_for(std::chrono::milliseconds(delayMs));
				m.Discontinuity(kCause);
			});
			capture.join();
		}
		else if (landing == Landing::PostAfterDecision)
		{
			capture = std::thread([&m, &decided, delayMs] {
				while (!decided.load(std::memory_order_acquire)) std::this_thread::yield();
				std::this_thread::sleep_for(std::chrono::milliseconds(delayMs));
				m.PostDiscontinuity(kCause);
			});
		}
		const double atK = decide(kUniform, kConfident, M + 1);
		if (atK == 1.0 && Has(why, "native at once")) out.resetFrame = seq;
		decided.store(true, std::memory_order_release);
		if (capture.joinable()) capture.join();
		submit();
		if (landing == Landing::RenderThreadReference) m.Discontinuity(kCause);
		// Frame k + 1 and on: the reset frame is the first native-at-once decision.
		for (int i = 0; i < 2 && out.resetFrame == 0; ++i)
		{
			begin();
			const double f = decide(kUniform, kConfident, M + 1);
			if (f == 1.0 && Has(why, "native at once")) out.resetFrame = seq;
			submit();
		}
		// The worker's reset (the new evidence era) runs now in every landing, then the R4b new-era engage: armed fresh at M + 1,
		// engaged at the next moment M + 2.
		m.SetWorkerPausedForTest(false);
		Assert::IsTrue(PollFor([&] { return m.Read().lastDiscontinuity == kCause; }, kWorkerBudget), W("fixture: the worker's reset ran\n" + out.trace).c_str());
		for (int i = 0; i < 3; ++i)
		{
			begin();
			decide(kUniform, kConfident, M + 1);
			submit();
		}
		begin();
		if (std::fabs(decide(kUniform, kConfident, M + 2) - kUniform) <= 1e-12) out.engageAfter = seq;
		submit();
		return out;
	}

	// ---- SR-8 frames: the kernel fixture of SourceResolutionMonitorIdentifiesThePlayerKernel --------------------------------
	std::vector<float> KernelTiles(const KernelInverse::Candidate& c, unsigned seed, float level)
	{
		const int T = Monitor::kTile, M = T / 2;
		std::vector<float> tiles(static_cast<size_t>(8) * T * T);
		std::mt19937 rng(seed);
		std::normal_distribution<float> noise(0.0f, 0.06f);
		std::vector<float> master(static_cast<size_t>(M) * M), rows(static_cast<size_t>(M) * T), col(static_cast<size_t>(M)), out(static_cast<size_t>(T));
		for (int t = 0; t < 8; ++t)
		{
			float* tile = &tiles[static_cast<size_t>(t) * T * T];
			for (float& v : master) v = level + noise(rng);
			for (int y = 0; y < M; ++y) KernelInverse::UpscaleLine(c, &master[static_cast<size_t>(y) * M], M, &rows[static_cast<size_t>(y) * T]);
			for (int x = 0; x < T; ++x)
			{
				for (int y = 0; y < M; ++y) col[static_cast<size_t>(y)] = rows[static_cast<size_t>(y) * T + x];
				KernelInverse::UpscaleLine(c, col.data(), M, out.data());
				for (int y = 0; y < T; ++y) tile[static_cast<size_t>(y) * T + x] = (std::min)(1.0f, (std::max)(0.0f, out[static_cast<size_t>(y)]));
			}
			for (int i = 0; i < T * T; ++i) tile[i] = std::round(tile[i] * 1023.0f) / 1023.0f;
		}
		return tiles;
	}

	struct VerdictRow
	{
		double declared = 1.0, confidence = 0.0, frameRatio = 1.0;
		unsigned long long cuts = 0;
		bool blank = false;
		bool operator==(const VerdictRow& o) const
		{
			return declared == o.declared && confidence == o.confidence && frameRatio == o.frameRatio && cuts == o.cuts && blank == o.blank;
		}
	};

	struct KernelRun
	{
		uint64_t fits = 0;
		std::vector<VerdictRow> rows;
	};

	// 14 shots x 6 frames of a lanczos3 2x upscale (the existing kernel test's fixture: it reads 2:1 and identifies the kernel).
	KernelRun RunKernel(bool kernelMatch, Monitor::SourceIdMode idMode)
	{
		const int k = KernelInverse::Find("lanczos3");
		Assert::IsTrue(k >= 0, L"fixture: lanczos3 is a kernel candidate");
		const KernelInverse::Candidate& c = KernelInverse::Candidates()[static_cast<size_t>(k)];
		Monitor m;
		m.SetLatchFixes(false);   // as the kernel fixture (its noise frames have no shape: one long shot with the fixes)
		m.SetKernelMatch(kernelMatch);
		m.SetSourceIdMode(idMode);
		KernelRun out;
		double t = 0.0;
		for (int shot = 0; shot < 14; ++shot)
			for (int f = 0; f < 6; ++f, t += 0.5)
			{
				m.AnalyseTilesForTest(KernelTiles(c, 1000 + shot * 31 + f, shot % 2 ? 0.55f : 0.35f), 8, t, 3840, 2160);
				const Snapshot s = m.Read();
				VerdictRow r;
				r.declared = s.declaredRatio;
				r.confidence = s.confidence;
				r.frameRatio = s.frameRatio;
				r.cuts = s.cuts;
				r.blank = s.frameBlank;
				out.rows.push_back(r);
			}
		out.fits = m.KernelFits();
		return out;
	}

	// ---- SR-9: the env switch, restored on scope exit ------------------------------------------------------------------------
	struct ScopedEnv
	{
		const char* name;
		bool had = false;
		std::string old;
		ScopedEnv(const char* n, const char* value) : name(n)
		{
			char buffer[256] = {};
			const DWORD got = GetEnvironmentVariableA(name, buffer, sizeof(buffer));
			had = got > 0 && got < sizeof(buffer);
			if (had) old = buffer;
			SetEnvironmentVariableA(name, value);
		}
		~ScopedEnv() { SetEnvironmentVariableA(name, had ? old.c_str() : nullptr); }
		ScopedEnv(const ScopedEnv&) = delete;
		ScopedEnv& operator=(const ScopedEnv&) = delete;
	};

	bool AssumedSite(const char* site, double* hz = nullptr)
	{
		for (const GeneralRate::AssumedRate& r : GeneralRate::AssumedRatesSnapshot())
			if (r.site == site)
			{
				if (hz) *hz = r.hz;
				return true;
			}
		return false;
	}

	std::set<std::string> AssumedSites()
	{
		std::set<std::string> sites;
		for (const GeneralRate::AssumedRate& r : GeneralRate::AssumedRatesSnapshot()) sites.insert(r.site);
		return sites;
	}
}

namespace VideoProcessorTest
{
	using namespace SourceResolutionResidualTestsNs;

	TEST_CLASS(SourceResolutionResidualTests)
	{
	public:
		// SR-5 (tier: CPU). Old behaviour that fails it: LookAheadFrameCoded's own `tileOrigin` lambda places tile i at
		// (left + (w - T)(2c + 1) / 8) & ~15, PlaceTiles at floor((left + (2c + 1)w / 8 - T / 2) / 16) * 16 (and inside the
		// 16-px-aligned picture); at 1920 x 1080, T = 128, column 0: 224 against 176. Three pictures: 1080p (T 128), 2160p (T 256)
		// and an odd, offset crop 1437 x 803 at (1, 3) in 1440 x 810 (T 128; its origins are clamped to the aligned picture).
		// Negative control (fixture checks): every copy reads exactly count x T x T samples in T x T blocks.
		TEST_METHOD(SR5LookAheadTileOriginsEqualPlaceTiles)
		{
			struct Case { int fw, fh, left, top, right, bottom; };
			const Case cases[] = { { 1920, 1080, 0, 0, 1920, 1080 }, { 3840, 2160, 0, 0, 3840, 2160 }, { 1440, 810, 1, 3, 1438, 806 } };
			for (const Case& c : cases)
			{
				const AheadCopy copy = CopyOneAheadJob(c.fw, c.fh, c.left, c.top, c.right, c.bottom, nullptr);
				const std::wstring label = L"picture " + std::to_wstring(c.right - c.left) + L"x" + std::to_wstring(c.bottom - c.top);
				Assert::IsTrue(Has(copy.armWhy, "wait"), (label + L": fixture: auto waits for a cut: " + W(copy.armWhy)).c_str());
				Monitor probe;
				const int T = probe.TileFor(c.bottom - c.top);
				int base = 0;
				const std::vector<SourceResolution::TilePlace> places = SourceResolution::PlaceTiles(c.left, c.top, c.right - c.left,
					c.bottom - c.top, T, probe.DenseGrid(), &base);
				const size_t block = static_cast<size_t>(T) * T;
				Assert::IsTrue(!copy.reads.empty() && copy.reads.size() % block == 0, (label + L": fixture: whole T x T tiles were copied").c_str());
				const size_t count = copy.reads.size() / block;
				Assert::AreEqual(places.size(), count, (label + L": the look-ahead copies PlaceTiles' tile count").c_str());
				std::vector<std::pair<int, int>> got, want;
				for (size_t i = 0; i < count; ++i)
				{
					int x0 = copy.reads[i * block].first, y0 = copy.reads[i * block].second, x1 = x0, y1 = y0;
					for (size_t j = i * block; j < (i + 1) * block; ++j)
					{
						x0 = (std::min)(x0, copy.reads[j].first);
						y0 = (std::min)(y0, copy.reads[j].second);
						x1 = (std::max)(x1, copy.reads[j].first);
						y1 = (std::max)(y1, copy.reads[j].second);
					}
					Assert::IsTrue(x1 - x0 + 1 == T && y1 - y0 + 1 == T, (label + L": fixture: each block is one T x T tile").c_str());
					got.emplace_back(x0, y0);
				}
				for (const SourceResolution::TilePlace& p : places) want.emplace_back(p.x0, p.y0);
				std::sort(got.begin(), got.end());
				std::sort(want.begin(), want.end());
				std::string text;
				for (size_t i = 0; i < got.size(); ++i)
				{
					text += "(" + std::to_string(got[i].first) + "," + std::to_string(got[i].second) + ") vs PlaceTiles (";
					text += std::to_string(want[i].first) + "," + std::to_string(want[i].second) + ")\n";
				}
				Logger::WriteMessage(text.c_str());
				Assert::IsTrue(got == want, (label + L": the look-ahead tile origins are PlaceTiles' origins\n" + W(text)).c_str());
			}
		}

		// SR-5 (tier: CPU). A FULL-range near-black picture (codes ~4..45 of 1023, texture well above the 2-code flat floor) is
		// classified the same by the look-ahead job and by the frame path given the full-range black (0, as SubmitTiles computes
		// for PL_COLOR_LEVELS_FULL): informative alike, and the same ratio within the AutoFactor agreement tolerance (0.02).
		// Old behaviour: the AheadWorker uses limited black (64/1023) for every source and its own tile placement.
		// PIN (integrator ruling, round 2): this test is NOT expected to fail on the base. The black level is latent in the
		// classification: the look-ahead verdict exposes only ready / informative / ratio, and SourceResolution::ReadFrame derives
		// neither from Thresholds::blackLevel (it feeds black / contrast / flat-bar mean only). The observable SR-5 change is the tile
		// placement, covered by SR5LookAheadTileOriginsEqualPlaceTiles and the clip measurement
		// (SourceResolutionClipMeasureTests::FullRangeLookAheadEngageTimingOnClip). Negative control: a flat full-range frame at
		// code 80 is uninformative for both paths (blank on the frame path), while the textured one is not.
		TEST_METHOD(SR5FullRangeNearBlackClassifiedAsTheFramePath)
		{
			const int fw = kW, fh = kH;
			const std::vector<double> nearBlack = UpscaledNoise(fw, fh, 4242, 25.0 / 1023.0, 8.0 / 1023.0);
			const std::vector<double> flatGrey(static_cast<size_t>(fw) * fh, 80.0 / 1023.0);
			for (int which = 0; which < 2; ++which)
			{
				const std::vector<double>& f = which == 0 ? nearBlack : flatGrey;
				Monitor frame;
				AnalyseAsFramePath(frame, f, fw, fh, 0.0, Seconds(1), 1);
				const Snapshot s = frame.Read();
				const AheadCopy ahead = CopyOneAheadJob(fw, fh, 0, 0, fw, fh, &f);
				std::string line = which == 0 ? "near-black textured" : "flat grey (control)";
				line += ": frame path informative " + std::to_string(!s.frameBlank) + " ratio " + std::to_string(s.frameRatio);
				line += "; look-ahead informative " + std::to_string(ahead.state.informative) + " ratio " + std::to_string(ahead.state.ratio) + "\n";
				Logger::WriteMessage(line.c_str());
				Assert::AreEqual(!s.frameBlank, ahead.state.informative, W("the same informative verdict: " + line).c_str());
				if (which == 0)
				{
					Assert::IsTrue(ahead.state.informative, W("control: the textured near-black picture is informative: " + line).c_str());
					Assert::AreEqual(s.frameRatio, ahead.state.ratio, kAgreeRatio, W("the same ratio: " + line).c_str());
				}
				else
				{
					Assert::IsFalse(ahead.state.informative, W("control: a flat picture carries no evidence: " + line).c_str());
				}
			}
		}

		// SR-6 (tier: CPU, threads). Contract seam: Monitor::PostDiscontinuity (thread-safe, queued), applied at the next frame
		// boundary on the render thread. A capture-thread post landing before frame k's decision, and one landing (delayed) after
		// it, give the same reset frame and the same new-era engage frame as Discontinuity on the render thread before frame k + 1.
		// Old behaviour (no seam: the capture thread calls Discontinuity directly) is the negative control below: landing before
		// the decision it takes effect in frame k itself, so the frame depends on thread timing (k versus k + 1).
		TEST_METHOD(SR6PostedDiscontinuityAppliesAtTheNextFrameBoundaryInFrameOrder)
		{
			const DiscontinuityRun reference = RunDiscontinuity(Landing::RenderThreadReference, 0);
			Logger::WriteMessage(("reference:\n" + reference.trace).c_str());
			Assert::AreEqual<uint64_t>(reference.k + 1, reference.resetFrame, W("reference: native at once on frame k + 1\n" + reference.trace).c_str());
			Assert::IsTrue(reference.engageAfter != 0, W("reference: the new era engages again\n" + reference.trace).c_str());
			// Negative control: the old direct call from another thread inside frame k takes effect in frame k.
			const DiscontinuityRun direct = RunDiscontinuity(Landing::DirectBeforeDecision, 0);
			Assert::AreEqual<uint64_t>(direct.k, direct.resetFrame, W("control: a direct call lands in frame k\n" + direct.trace).c_str());
			// Two injected delays per landing (0 ms, and 3 frame periods = 125 ms at 24p).
			const unsigned delays[] = { 0u, static_cast<unsigned>(std::lround(3.0 * kFrameSeconds * 1000.0)) };
			for (const Landing landing : { Landing::PostBeforeDecision, Landing::PostAfterDecision })
				for (const unsigned delay : delays)
				{
					const DiscontinuityRun r = RunDiscontinuity(landing, delay);
					const std::string name = std::string(landing == Landing::PostBeforeDecision ? "before" : "after") + " the decision, delay "
						+ std::to_string(delay) + " ms";
					Logger::WriteMessage((name + ":\n" + r.trace).c_str());
					Assert::AreEqual<uint64_t>(reference.resetFrame, r.resetFrame, W(name + ": the reset frame of the render-thread call\n" + r.trace).c_str());
					Assert::AreEqual<uint64_t>(reference.engageAfter, r.engageAfter, W(name + ": the same engage frame\n" + r.trace).c_str());
				}
		}

		// SR-7 (tier: CPU). FrameCutJudge::Frame with no measured period assumes 1/24 s through GeneralRate::NoteFallback, site
		// "frame cut judge period" (24 Hz: today's value kept at the reference rate). A measured period removes the site.
		// Old behaviour: the `1.0 / 24.0` fallback is silent (never in AssumedRatesSnapshot). Negative control: measured first,
		// the site is absent.
		TEST_METHOD(SR7FrameCutJudgeUnmeasuredPeriodIsAVisibleAssumedRate)
		{
			const char* const site = "frame cut judge period";
			SourceResolution::FrameCutJudge judge;
			const SourceResolution::Tracker::Settings settings;
			const std::vector<double> pattern(32, 0.5);   // 8 tiles x 4 quadrants, mid grey: not dark, so the period line is reached
			const double noise = 2.0 / 1023.0;            // Thresholds::flatSpreadCodes at 10 bits
			judge.Frame(1, pattern, kLimitedBlack, noise, kFrameSeconds, settings);
			Assert::IsFalse(AssumedSite(site), L"control: a measured period assumes nothing");
			judge.Frame(2, pattern, kLimitedBlack, noise, 0.0, settings);
			double hz = 0.0;
			Assert::IsTrue(AssumedSite(site, &hz), L"an unmeasured period is shown under \"rate assumed\"");
			Assert::AreEqual(24.0, hz, 1e-9, L"the assumed rate is today's 1/24 s");
			judge.Frame(3, pattern, kLimitedBlack, noise, kFrameSeconds, settings);
			Assert::IsFalse(AssumedSite(site), L"measured again: the site is released");
		}

		// SR-7 (tier: CPU). Owner ruling R1 (FIXED TIME, ls-inmo-owner-rulings-spec.md); blue's constants in FrameQuietLead.h:
		// kDesignRateHz (24000/1001), kDesignLeadFrames (8), kLeadSeconds = kDesignLeadFrames / kDesignRateHz, and
		// LeadFrames(rateHz) = max(1, round(kLeadSeconds * rateHz)); unmeasured rate: kDesignLeadFrames and the assumed-rate site
		// "frame quiet lead"; never 0 frames. The held ring Monitor::kHeldCap = MaxLeadFrames() holds the lead at every rate.
		// Every value below is read from those constants (no literal rate or frame count in an assert).
		// Bars (derived): rounding to whole frames moves the lead by at most half a frame period, so at every rate the lead in ms is
		// within 500 / rate ms of 1000 * kLeadSeconds (inside the spec's "within one frame period").
		// Old behaviour that fails it: 8 frames at every rate (333.7 ms at 23.976 Hz but 133.3 ms at 60 Hz and 66.7 ms at 120 Hz),
		// a 16-entry held ring; no rate argument, no site. Negative control: a measured rate shows no "frame quiet lead" site;
		// measuring again after an unmeasured call releases it.
		TEST_METHOD(SR7LeadFramesCoverTheLeadTimeAcrossRates)
		{
			struct ScopedReleaseQuietLead
			{
				~ScopedReleaseQuietLead() { FrameQuiet::Deferred::ForThisThread().ReleaseLeadNotice(); }
			} leadGuard;
			const double design = FrameQuiet::kDesignRateHz;
			const unsigned designFrames = static_cast<unsigned>(FrameQuiet::kDesignLeadFrames);
			const double leadMs = 1000.0 * FrameQuiet::kLeadSeconds;
			const char* const site = "frame quiet lead";
			Assert::IsTrue(design > 0.0 && designFrames >= 1u, L"fixture: a design rate and a design lead");
			Assert::AreEqual(designFrames / design, FrameQuiet::kLeadSeconds, 1e-12, L"kLeadSeconds is the design lead at the design rate");
			Assert::AreEqual(designFrames, static_cast<unsigned>(FrameQuiet::LeadFrames(design)), L"the design lead at the design rate");
			Assert::IsTrue(static_cast<size_t>(FrameQuiet::MaxLeadFrames()) <= Monitor::kHeldCap, L"the held ring holds the longest lead");
			for (const double rate : { 24000.0 / 1001.0, 24.0, 25.0, 30000.0 / 1001.0, 50.0, 60000.0 / 1001.0, 60.0, 120.0 })
			{
				const uint32_t lead = FrameQuiet::LeadFrames(rate);
				const double ms = 1000.0 * lead / rate;
				const std::wstring at = L" at " + std::to_wstring(rate) + L" Hz";
				Logger::WriteMessage((std::to_string(rate) + " Hz: " + std::to_string(lead) + " frames, " + std::to_string(ms) + " ms\n").c_str());
				Assert::IsTrue(lead >= 1u, (L"never 0 frames" + at).c_str());
				Assert::AreEqual(leadMs, ms, 500.0 / rate + 1e-9, (L"the lead time is constant within half a frame" + at).c_str());
				Assert::IsTrue(lead <= FrameQuiet::MaxLeadFrames() && lead <= Monitor::kHeldCap, (L"the held ring holds the lead" + at).c_str());
			}
			Assert::IsTrue(FrameQuiet::LeadFrames(1.0) >= 1u, L"never 0 frames (the design lead at 1 Hz rounds to 0)");
			FrameQuiet::LeadFrames(design);
			Assert::IsFalse(AssumedSite(site), L"control: a measured rate assumes nothing");
			Assert::AreEqual(designFrames, static_cast<unsigned>(FrameQuiet::LeadFrames(0.0)), L"unmeasured: the design lead");
			Assert::IsTrue(AssumedSite(site), L"unmeasured: \"frame quiet lead\" is shown under \"rate assumed\"");
			FrameQuiet::LeadFrames(design);
			Assert::IsFalse(AssumedSite(site), L"measured again: the site is released");
		}

		// SR-8 (tier: CPU). Contract seam: Monitor::KernelFits(). With rebase_kernel_match off and source identity off, no kernel
		// fit runs over the 84 frames, and every per-frame verdict (declared ratio, confidence, frame ratio, cuts, blank) equals
		// the run with fits on. With source identity running (it reads Snapshot::kernel, Monitor.cpp classical.kernel) fits run.
		// Old behaviour: the fits run at every 2:1 reading whatever the switch (about 2 per analysed frame). Positive control:
		// switch on gives > 0 fits on the same frames.
		TEST_METHOD(SR8KernelFitsRunOnlyForTheSwitchOrSourceIdentity)
		{
			const KernelRun on = RunKernel(true, Monitor::SourceIdMode::Off);
			const KernelRun off = RunKernel(false, Monitor::SourceIdMode::Off);
			const KernelRun sid = RunKernel(false, Monitor::SourceIdMode::Shadow);
			Logger::WriteMessage(("fits: on " + std::to_string(on.fits) + ", off " + std::to_string(off.fits) + ", off + SID shadow "
				+ std::to_string(sid.fits) + "\n").c_str());
			Assert::IsTrue(on.fits > 0, L"control: the switch on fits tiles at the 2:1 reading");
			Assert::AreEqual<uint64_t>(0, off.fits, L"switch off, source identity off: no kernel fit");
			Assert::IsTrue(sid.fits > 0, L"source identity needs the kernel: fits run with the switch off");
			Assert::AreEqual(on.rows.size(), off.rows.size(), L"fixture: the same frames");
			for (size_t i = 0; i < on.rows.size(); ++i)
				Assert::IsTrue(on.rows[i] == off.rows[i], (L"the same verdict on frame " + std::to_wstring(i)).c_str());
		}

		// SR-9 (tier: CPU). Contract seam: Monitor::SourceIdEstimatorRunning(). With the env-only switch VP_SOURCE_ID_CONSENSUS=shadow
		// (it enables the chain estimator in the constructor), the Original pathway stops the estimator; leaving Original out
		// (negative control) it runs. Old behaviour: SetOriginalPathway only forced the mode off; the env-enabled estimator kept
		// running. Fixture control: without the env switch nothing runs.
		TEST_METHOD(SR9OriginalPathwayStopsTheEnvOnlySourceIdEstimator)
		{
			{
				ScopedEnv unset("VP_SOURCE_ID_CONSENSUS", nullptr);
				Monitor plain;
				Assert::IsFalse(plain.SourceIdEstimatorRunning(), L"fixture: no env switch, no estimator");
			}
			ScopedEnv env("VP_SOURCE_ID_CONSENSUS", "shadow");
			{
				Monitor vp;
				vp.SetOriginalPathway(false);
				Assert::IsTrue(vp.SourceIdEstimatorRunning(), L"control: the env switch runs the estimator outside Original");
			}
			Monitor original;
			original.SetOriginalPathway(true);
			Assert::IsFalse(original.SourceIdEstimatorRunning(), L"the Original pathway stops the env-only estimator");
		}

		// CF-1132 #4: FrameQuiet::Deferred::Begin(..., sourceRateHz = 0.0, frameBound = false) does NOT
		// engage "frame quiet lead" in GeneralRate::AssumedRatesSnapshot(); negative control: frameBound = true
		// DOES engage it, and switching back to frameBound = false or destroying the Deferred releases it.
		BEGIN_TEST_METHOD_ATTRIBUTE(FrameQuietWallClockModeNeverAssumesRateAndRevertsCleanly)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(FrameQuietWallClockModeNeverAssumesRateAndRevertsCleanly)
		{
			const char* const site = "frame quiet lead";
			// Ensure the thread-local lead notice starts clean before testing local Deferred instances.
			FrameQuiet::Deferred::ForThisThread().ReleaseLeadNotice();
			Assert::IsFalse(AssumedSite(site), L"clean start: frame quiet lead not assumed");

			Monitor mon;
			pl_frame emptyFrame{};

			// 1. Wall-clock mode (frameBound = false) with unmeasured rate (0.0) must NEVER assume a rate.
			{
				FrameQuiet::Deferred def;
				def.Begin(mon, nullptr, emptyFrame, 1u, 0.0, false, 1.0);
				Assert::IsFalse(AssumedSite(site),
					L"CF-1132 #4: Begin(..., sourceRateHz=0.0, frameBound=false) must not engage frame quiet lead");

				// Negative control: switching the same Deferred to frameBound = true with 0.0 Hz DOES engage it.
				def.Begin(mon, nullptr, emptyFrame, 2u, 0.0, true, 2.0);
				Assert::IsTrue(AssumedSite(site),
					L"negative control: Begin(..., sourceRateHz=0.0, frameBound=true) must engage frame quiet lead");

				// Switching back to frameBound = false releases the notice immediately.
				def.Begin(mon, nullptr, emptyFrame, 3u, 0.0, false, 3.0);
				Assert::IsFalse(AssumedSite(site),
					L"CF-1132 #4: switching back to frameBound=false must release frame quiet lead");

				// Engage again via frameBound = true, then verify destructor releases it on scope exit.
				def.Begin(mon, nullptr, emptyFrame, 4u, 0.0, true, 4.0);
				Assert::IsTrue(AssumedSite(site), L"re-engaged before destructor check");
			}
			Assert::IsFalse(AssumedSite(site),
				L"CF-1132 #4: destroying FrameQuiet::Deferred must release its engaged lead notice");
		}

		// CF-1132 #4: Per-instance FallbackNotice isolation for both FrameCutJudge and FrameQuiet::Deferred.
		// Instance A assumes a rate (<= 0); instance B receives a valid rate -> B must NOT cross-erase A's
		// notice; resetting/destroying A releases it cleanly.
		BEGIN_TEST_METHOD_ATTRIBUTE(FrameCutJudgeAndFrameQuietNoticesAreIsolatedPerInstance)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(FrameCutJudgeAndFrameQuietNoticesAreIsolatedPerInstance)
		{
			// Part A: Two FrameCutJudge instances.
			{
				const char* const cutSite = "frame cut judge period";
				const SourceResolution::Tracker::Settings settings;
				const std::vector<double> pattern(32, 0.5);
				const double noise = 2.0 / 1023.0;
				Assert::IsFalse(AssumedSite(cutSite), L"clean start: frame cut judge period not assumed");

				SourceResolution::FrameCutJudge judgeB;
				{
					SourceResolution::FrameCutJudge judgeA;
					judgeA.Frame(1u, pattern, kLimitedBlack, noise, 0.0, settings);
					Assert::IsTrue(AssumedSite(cutSite), L"setup: judgeA engages frame cut judge period");

					// Negative control against shared-static cross-erasure: judgeB with valid rate must NOT clear judgeA.
					judgeB.Frame(1u, pattern, kLimitedBlack, noise, kFrameSeconds, settings);
					Assert::IsTrue(AssumedSite(cutSite),
						L"CF-1132 #4: judgeB valid rate must NOT cross-erase judgeA's assumed-rate notice");

					// Resetting judgeA releases its notice.
					judgeA.Reset();
					Assert::IsFalse(AssumedSite(cutSite), L"judgeA.Reset() releases its notice");

					// Re-engage on judgeA, confirm judgeB still does not clear it, then destroy judgeA.
					judgeA.Frame(2u, pattern, kLimitedBlack, noise, 0.0, settings);
					judgeB.Frame(2u, pattern, kLimitedBlack, noise, kFrameSeconds, settings);
					Assert::IsTrue(AssumedSite(cutSite), L"re-engaged judgeA survives judgeB valid rate");
				}
				Assert::IsFalse(AssumedSite(cutSite), L"destroying judgeA releases its notice");
			}

			// Part B: Two FrameQuiet::Deferred instances.
			{
				const char* const leadSite = "frame quiet lead";
				FrameQuiet::Deferred::ForThisThread().ReleaseLeadNotice();
				Assert::IsFalse(AssumedSite(leadSite), L"clean start: frame quiet lead not assumed");

				Monitor monA;
				Monitor monB;
				pl_frame emptyFrame{};
				FrameQuiet::Deferred defB;
				{
					FrameQuiet::Deferred defA;
					defA.Begin(monA, nullptr, emptyFrame, 1u, 0.0, true, 1.0);
					Assert::IsTrue(AssumedSite(leadSite), L"setup: defA engages frame quiet lead");

					// Negative control against shared-static cross-erasure: defB valid rate must NOT clear defA.
					defB.Begin(monB, nullptr, emptyFrame, 1u, FrameQuiet::kDesignRateHz, true, 1.0);
					Assert::IsTrue(AssumedSite(leadSite),
						L"CF-1132 #4: defB valid rate must NOT cross-erase defA's assumed-rate notice");

					defA.ReleaseLeadNotice();
					Assert::IsFalse(AssumedSite(leadSite), L"defA.ReleaseLeadNotice() releases its notice");

					defA.Begin(monA, nullptr, emptyFrame, 2u, 0.0, true, 2.0);
					defB.Begin(monB, nullptr, emptyFrame, 2u, FrameQuiet::kDesignRateHz, true, 2.0);
					Assert::IsTrue(AssumedSite(leadSite), L"re-engaged defA survives defB valid rate");
				}
				Assert::IsFalse(AssumedSite(leadSite), L"destroying defA releases its notice");
			}
		}

		// AUD02-G07: FrameQuiet::Deferred::PreArm single-arm handoff & Begin() -> UpdateFrameLead era preservation.
		BEGIN_TEST_METHOD_ATTRIBUTE(FrameQuietPreArmSingleArmHandoffAndBeginRateLeadPreservesEraAndAutoRatio)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(FrameQuietPreArmSingleArmHandoffAndBeginRateLeadPreservesEraAndAutoRatio)
		{
			struct ScopedThreadQuietCleanup
			{
				~ScopedThreadQuietCleanup()
				{
					FrameQuiet::Deferred::ForThisThread().OriginalFrame(nullptr);
					LedDrive::DeferredCopies::ForThisThread().HoldPollFlush();
				}
			} cleanup;

			// Part A: PreArm -> Arm -> EndFrame vs missed-EndFrame negative control and OriginalFrame handoff.
			{
				FrameQuiet::Deferred def;
				def.PreArm(nullptr);
				def.Arm(nullptr);
				def.EndFrame();
				Assert::AreEqual<unsigned long long>(0ull, def.MissedEnds(),
					L"PreArm -> Arm -> EndFrame must record zero MissedEnds");

				// Negative control: PreArm -> Arm without EndFrame, followed by PreArm, increments MissedEnds.
				def.PreArm(nullptr);
				def.Arm(nullptr);
				def.PreArm(nullptr);
				Assert::AreEqual<unsigned long long>(1ull, def.MissedEnds(),
					L"negative control: omitted EndFrame before next PreArm increments MissedEnds to 1");

				// PreArm -> OriginalFrame -> Arm -> EndFrame keeps MissedEnds == 1.
				def.OriginalFrame(nullptr);
				def.Arm(nullptr);
				def.EndFrame();
				Assert::AreEqual<unsigned long long>(1ull, def.MissedEnds(),
					L"OriginalFrame cleanly ends pre-armed frame without incrementing MissedEnds");
			}

			// Part B: Begin() rate-lead change updates FrameLead (8 -> 20) while preserving LookAheadEra and AutoRatio.
			{
				Monitor m;
				Monitor ctrl;
				FrameQuiet::Deferred def;
				pl_frame emptyFrame{};

				def.Begin(m, nullptr, emptyFrame, 1u, 24.0, true, 1.0);
				Assert::IsTrue(m.FrameBound(), L"Begin(frameBound=true) enables frame-bound mode");
				Assert::AreEqual<uint32_t>(8u, m.FrameLead(), L"24 Hz frame lead is 8 frames");

				ctrl.SetFrameBound(true, 8u);
				ctrl.FrameBegin(emptyFrame, 1u, 0.0);
				Assert::AreEqual<uint32_t>(8u, ctrl.FrameLead());

				// Step 1 (SR-1 arm): inject moments=1 at seq=1 and release at renderSequence=9 (9 - 8 == 1).
				Snapshot sArm{};
				sArm.reading = true;
				sArm.nativeWidth = kW;
				sArm.nativeHeight = kH;
				sArm.declaredRatio = 0.5;
				sArm.confidence = kConfident;
				sArm.frames = 10;
				sArm.moments = 1;
				sArm.cuts = 1;
				sArm.momentSpan = 0.10;
				m.InjectResultForTest(sArm, 1u);
				ctrl.InjectResultForTest(sArm, 1u);

				std::string whyArmM, whyArmCtrl;
				Assert::AreEqual(1.0, m.AutoFactor(kH, kMinConfidence, whyArmM, 8.0 / 24.0, 9u), 1e-9,
					L"renderSequence=9 releases seq=1 and arms autoPending=0.5 on m");
				Assert::AreEqual(1.0, ctrl.AutoFactor(kH, kMinConfidence, whyArmCtrl, 8.0 / 24.0, 9u), 1e-9,
					L"renderSequence=9 releases seq=1 and arms autoPending=0.5 on ctrl");
				Assert::IsTrue(Has(whyArmM, "waiting"), W("m armed waiting for cut: " + whyArmM).c_str());
				Assert::IsTrue(Has(whyArmCtrl, "waiting"), W("ctrl armed waiting for cut: " + whyArmCtrl).c_str());

				// Step 2 (SR-1 cut engage): inject moments=2 at seq=2 and release at renderSequence=10 (10 - 8 == 2).
				Snapshot sCut = sArm;
				sCut.frames = 11;
				sCut.moments = 2;
				sCut.cuts = 2;
				sCut.momentSpan = 0.10;
				m.InjectResultForTest(sCut, 2u);
				ctrl.InjectResultForTest(sCut, 2u);

				std::string whyM, whyCtrl;
				const double fxM = m.AutoFactor(kH, kMinConfidence, whyM, 9.0 / 24.0, 10u);
				const double fxCtrl = ctrl.AutoFactor(kH, kMinConfidence, whyCtrl, 9.0 / 24.0, 10u);
				Assert::AreEqual(0.5, fxM, 1e-9, W("setup: m engages confident 0.5 at cut: " + whyM).c_str());
				Assert::AreEqual(0.5, fxCtrl, 1e-9, W("setup: ctrl engages confident 0.5 at cut: " + whyCtrl).c_str());
				Assert::AreEqual(0.5, m.AutoRatio(), 1e-9, L"setup: m.AutoRatio() is 0.5");
				Assert::AreEqual(0.5, ctrl.AutoRatio(), 1e-9, L"setup: ctrl.AutoRatio() is 0.5");

				const uint64_t eraBefore = m.LookAheadEra();
				const uint64_t ctrlEraBefore = ctrl.LookAheadEra();

				// Rate-lead change via Begin() calls UpdateFrameLead (8 -> 20) without bumping era or resetting AutoRatio.
				def.Begin(m, nullptr, emptyFrame, 11u, 60.0, true, 1.5);
				Assert::AreEqual<uint32_t>(20u, m.FrameLead(), L"60 Hz rate-lead change updates FrameLead 8 -> 20");
				Assert::AreEqual(eraBefore, m.LookAheadEra(), L"UpdateFrameLead preserves LookAheadEra");
				Assert::AreEqual(0.5, m.AutoRatio(), 1e-9, L"UpdateFrameLead preserves AutoRatio == 0.5");

				// Negative control: SetFrameBound(true, 20) bumps era and resets AutoRatio to 1.0 on next AutoFactor.
				ctrl.SetFrameBound(true, 20u);
				ctrl.FrameBegin(emptyFrame, 11u, 10.0 / 60.0);
				std::string whyCtrlAfter;
				const double ctrlAfter = ctrl.AutoFactor(kH, kMinConfidence, whyCtrlAfter, 10.0 / 60.0, 11u);
				Assert::AreEqual<uint32_t>(20u, ctrl.FrameLead());
				Assert::IsTrue(ctrl.LookAheadEra() > ctrlEraBefore,
					L"negative control: SetFrameBound bumps LookAheadEra");
				Assert::AreEqual(1.0, ctrlAfter, 1e-9, L"negative control: SetFrameBound resets AutoFactor to 1.0");
				Assert::AreEqual(1.0, ctrl.AutoRatio(), 1e-9, L"negative control: SetFrameBound resets AutoRatio to 1.0");
			}
		}

		// AUD02-G15: Monitor::ReadScalingForensics(..., -1.0) frame-bound source-clock freshness & nested ScopedRenderMonitor.
		BEGIN_TEST_METHOD_ATTRIBUTE(ReadScalingForensicsFrameBoundSourceClockFreshnessAndNestedScopedRenderMonitor)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ReadScalingForensicsFrameBoundSourceClockFreshnessAndNestedScopedRenderMonitor)
		{
			// Part A: Nested ScopedRenderMonitor restores CurrentRenderMonitor().
			{
				Monitor m1;
				Monitor m2;
				Assert::IsTrue(SourceResolutionMonitor::CurrentRenderMonitor() == nullptr, L"initial render monitor is null");
				{
					SourceResolutionMonitor::ScopedRenderMonitor outer(&m1);
					Assert::IsTrue(SourceResolutionMonitor::CurrentRenderMonitor() == &m1, L"outer scope binds m1");
					{
						SourceResolutionMonitor::ScopedRenderMonitor inner(&m2);
						Assert::IsTrue(SourceResolutionMonitor::CurrentRenderMonitor() == &m2, L"inner scope binds m2");
					}
					Assert::IsTrue(SourceResolutionMonitor::CurrentRenderMonitor() == &m1, L"exiting inner restores m1");
				}
				Assert::IsTrue(SourceResolutionMonitor::CurrentRenderMonitor() == nullptr, L"exiting outer restores null");
			}

			// Part B: Frame-bound source-clock freshness in ReadScalingForensics(..., -1.0) vs expired & Shadow negative controls.
			{
				SourceGeometry::HeldState geoHeld;
				Monitor m;
				struct DetachGeoGuard
				{
					Monitor& mon;
					~DetachGeoGuard() { mon.SetGeometrySource(nullptr); }
				} detachGuard{ m };

				m.SetSourceIdMode(Monitor::SourceIdMode::On);
				m.SetGeometrySource(&geoHeld);
				m.SetFrameBound(true, 8u);
				pl_frame emptyFrame{};
				m.FrameBegin(emptyFrame, 12u, 2.50);

				SourceGeometry::Record g{};
				g.evalSeq = 10u;
				g.evalTimeUs = 2500000;
				g.maxAgeUs = 2000000;
				g.applied[0].state = SourceGeometry::LatchState::Latched;
				g.applied[0].N = 1920;
				g.applied[0].n = 960;
				g.applied[0].ratio = 0.5f;
				g.applied[0].conf = 0.95f;
				g.applied[0].sharpen.present = true;
				g.applied[0].sharpen.amount = 0.5f;
				g.applied[0].sharpen.conf = 1.35f;
				g.applied[1].state = SourceGeometry::LatchState::Latched;
				g.applied[1].N = 800;
				g.applied[1].n = 400;
				g.applied[1].ratio = 0.5f;
				g.applied[1].conf = 0.95f;
				g.bitDepthOrigin = 2u;
				g.quantStepCodes = 4.0f;
				g.effectiveBits = 8.0f;
				geoHeld.Publish(g);

				// Feed informative 8-bit zero-padded broadband tiles ((c8 << 2) / 1023.0f across c8 in [16..235])
				// at seq=10..12 (t=0.50, 1.50, 2.50 s) so Monitor::Analyse's bitDepthSprt crosses BoundUpperA() (13.815411)
				// and publishes EightBitZeroPad (origin=2, quantStepCodes=4.0f) into sourceId.Held() at seq=12, t=2.50 s.
				const int tileCount = 4;
				const int T = Monitor::kTile;
				const std::vector<float> tx = { 0.25f, 0.75f, 0.25f, 0.75f };
				const std::vector<float> ty = { 0.25f, 0.25f, 0.75f, 0.75f };
				for (int fIdx = 0; fIdx < 3; ++fIdx)
				{
					const uint64_t seq = 10u + static_cast<uint64_t>(fIdx);
					const double sec = 0.50 + 1.00 * static_cast<double>(fIdx);
					std::vector<float> tiles(static_cast<size_t>(tileCount) * T * T, 0.0f);
					for (int t = 0; t < tileCount; ++t)
					{
						float* dst = tiles.data() + static_cast<size_t>(t) * T * T;
						for (int y = 0; y < T; ++y)
						{
							for (int x = 0; x < T; ++x)
							{
								uint32_t h = (static_cast<uint32_t>(x) * 73856093u)
									^ (static_cast<uint32_t>(y) * 19349663u)
									^ (static_cast<uint32_t>(t + 1) * 83492791u)
									^ (static_cast<uint32_t>(fIdx + 1) * 2654435761u);
								h ^= h >> 16;
								h *= 0x85ebca6bu;
								h ^= h >> 13;
								const int ramp8 = 20 + ((x * 210) / T);
								const int jitter8 = static_cast<int>(h % 21u) - 10;
								const int c8 = (std::max)(16, (std::min)(235, ramp8 + jitter8));
								dst[static_cast<size_t>(y) * T + x] = static_cast<float>(c8 << 2) / 1023.0f;
							}
						}
					}
					m.AnalyseTilesForTest(tiles, tileCount, sec, 1920, 800, tx, ty, tileCount, T, kLimitedBlack, seq);
				}

				// Default seconds = -1.0 uses frame-bound source clock (2.50 s) via ViewNow(-1.0).
				const Monitor::ScalingForensics f = m.ReadScalingForensics(12u, 1920, 1080, 1920, 800);
				Assert::IsTrue(f.haveCodedRatio, L"frame-bound ReadScalingForensics(-1.0) reads fresh 1920x800 geometry");
				Assert::AreEqual(0.5f, f.codedRatioX, 1e-6f);
				Assert::AreEqual(0.5f, f.codedRatioY, 1e-6f);
				Assert::AreEqual(1.0f, f.upstreamSharpenConf, 1e-6f, L"sharpen.conf 1.35 clamps to 1.0");
				Assert::IsTrue(f.haveQuantStep, L"frame-bound ReadScalingForensics(-1.0) reads latched 8-bit SPRT quantStep");
				Assert::AreEqual(4.0f, f.quantStepCodes10, 1e-6f);

				// Negative control 1: expired explicit clock (seconds = 20.0 > 2.50 + 12.00 s PipelineSettings::MaxAgeUs()).
				const Monitor::ScalingForensics expired = m.ReadScalingForensics(12u, 1920, 1080, 1920, 800, 20.0);
				Assert::IsFalse(expired.haveCodedRatio, L"negative control: expired clock rejects geometry");
				Assert::IsFalse(expired.haveQuantStep, L"negative control: expired clock rejects quantStep");

				// Negative control 2: SourceIdMode::Shadow disables consensus reads.
				m.SetSourceIdMode(Monitor::SourceIdMode::Shadow);
				const Monitor::ScalingForensics shadow = m.ReadScalingForensics(12u, 1920, 1080, 1920, 800);
				Assert::IsFalse(shadow.haveCodedRatio, L"negative control: Shadow mode withholds coded ratio");
				Assert::IsFalse(shadow.haveQuantStep, L"negative control: Shadow mode withholds quantStep");
			}
		}
	};
}
