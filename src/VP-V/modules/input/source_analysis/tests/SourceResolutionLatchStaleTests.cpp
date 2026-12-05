// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// P-INPUT red (spec D:\codex\vp-handover\p3-audit\pinput-spec.md, sections 2-6): the source-resolution latch never switches
// mid-shot on stale state. CPU only (no GPU, no footage): scripted readings through InjectResultForTest, the real look-ahead
// worker through LookAheadFrame with shared U7 / P4 readers, the real analysis worker through SubmitJobForTest.
//   SR-1 (R1a-e): a pending down move that is not re-confirmed on consecutive decisions is dropped; recovery re-arms fresh.
//   SR-2 (R2a-c): a look-ahead job queued while the worker is busy, or across a reset, is analysed; a superseded verdict never lands.
//   SR-3 (R3a-c): the look-ahead verdict is used only inside its window (frame-bound: waited for under deterministic wait);
//                 a miss is counted (Snapshot::aheadMissed), shown (Describe) and makes the run non-reproducible.
//   SR-4 (R4a-d): live-mode era leaks (stale jobs, the reset frame's re-arm, the per-axis state); frame-bound non-regression.
//   SR-10/11/12: the discontinuity cause is copied; frozen source time and too-small pictures are visible statuses.
// Every time is a multiple of kFrameSeconds or a monitor getter (EngageMaxWait, kDisengageWaitSeconds, intervalSeconds);
// sizes are the conventional pairs of SourceResolutionConventionTests or derived from TileFor.
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/modules/input/source_analysis/SourceResolutionMonitor.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace SourceResolutionLatchStaleTestsNs
{
	using SourceResolutionMonitor::Monitor;
	using SourceResolutionMonitor::Snapshot;

	// The one per-frame interval of this file: every time below is a multiple of it or a monitor getter.
	constexpr double kFrameSeconds = 1.0 / 24.0;
	// The delivered raster and the two listed re-base readings of SourceResolutionConventionTests
	// (identity/tests/SourceIdChainGateTests.cpp): uniform 960x540 on 1080p, and 720x480 at 16:9 per axis.
	constexpr int kW = 1920, kH = 1080;
	constexpr double kUniform = 960.0 / 1920.0;
	constexpr double kAxisX = 720.0 / 1920.0, kAxisY = 480.0 / 1080.0;
	// R1e: an engaged size above the pending one (1440x810: an even line count on 1080p).
	constexpr double kHigher = 810.0 / 1080.0;
	// The host's minimum confidence, a confident reading and a doubtful one (below the minimum).
	constexpr double kMinConfidence = 0.5, kConfident = 0.9, kDoubtful = 0.2;
	// The look-ahead frame of SourceResolutionHookTests (4 x 2 tiles of kTile with the latch fixes off).
	constexpr int kAheadW = 1024, kAheadH = 512;
	constexpr double kBlack = 64.0 / 1023.0;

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
	// The budget for a worker to finish one job (many frames: generous, still bounded).
	const double kWorkerBudget = 48.0 * kFrameSeconds;

	Snapshot Reading(double ratio, double confidence, unsigned long long moments)
	{
		Snapshot s;
		s.reading = true;
		s.nativeWidth = kW;
		s.nativeHeight = kH;
		s.declaredRatio = s.liveRatio = s.frameRatio = ratio;
		s.confidence = confidence;
		s.moments = s.cuts = moments;
		return s;
	}

	// The uniform reading native, the per-axis trackers reading the listed 720x480 pair.
	Snapshot AxisReading(double axisConfidence, unsigned long long moments)
	{
		Snapshot s = Reading(1.0, 0.0, moments);
		s.axisRatioX = kAxisX;
		s.axisRatioY = kAxisY;
		s.axisConfidence = axisConfidence;
		return s;
	}

	// One scripted decision per render frame: the reading, then (frame-bound, D = 0) the front of Frame(), then AutoFactor(s).
	struct Drive
	{
		Monitor& m;
		const bool bound;
		uint64_t seq = 0;
		unsigned long long frames = 0;
		std::string why;

		Drive(Monitor& monitor, bool frameBound) : m(monitor), bound(frameBound)
		{
			if (bound) m.SetFrameBound(true, 0);
		}
		double Now() const { return Seconds(seq); }
		void Feed(Snapshot s)
		{
			++seq;
			s.frames = ++frames;
			m.InjectResultForTest(s, seq);
			if (bound) m.FrameFrontForTest(seq, Now());
		}
		double Uniform(const Snapshot& s)
		{
			Feed(s);
			return m.AutoFactor(kH, kMinConfidence, why, Now(), seq);
		}
		void Axes(const Snapshot& s, double& fx, double& fy)
		{
			Feed(s);
			fx = fy = 1.0;
			m.AutoFactors(kW, kH, kMinConfidence, why, fx, fy, Now(), seq);
		}
		std::wstring At(const wchar_t* label) const
		{
			return std::wstring(label) + L" (frame " + std::to_wstring(seq) + L", why: " + W(why) + L")";
		}
	};

	// ---- the real look-ahead worker ----------------------------------------------------------------------------------------
	using CutSet = std::shared_ptr<std::set<uint64_t>>;

	// The shared U7 / P4 readers: a cut exactly on the listed sequences, never blank (the event finder is deterministic).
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

	// The frames of SourceResolutionHookTests: an upscale (noise at half resolution, bilinear x2) or native noise.
	enum class Kind { Upscaled, Native };
	std::shared_ptr<const std::vector<int>> AheadFrame(Kind kind, unsigned seed, double level)
	{
		std::mt19937 rng(seed);
		std::normal_distribution<double> noise(0.0, 0.08);
		std::vector<double> f(static_cast<size_t>(kAheadW) * kAheadH, 0.0);
		if (kind == Kind::Native)
			for (double& v : f) v = level + noise(rng);
		else
		{
			const int lw = kAheadW / 2, lh = kAheadH / 2;
			std::vector<double> low(static_cast<size_t>(lw) * lh);
			for (double& v : low) v = level + noise(rng);
			for (int y = 0; y < kAheadH; ++y)
				for (int x = 0; x < kAheadW; ++x)
				{
					const double u = (x + 0.5) * 0.5 - 0.5, w = (y + 0.5) * 0.5 - 0.5;
					const int x0 = (std::max)(0, (std::min)(lw - 2, static_cast<int>(std::floor(u))));
					const int y0 = (std::max)(0, (std::min)(lh - 2, static_cast<int>(std::floor(w))));
					const double fx = (std::min)(1.0, (std::max)(0.0, u - x0)), fy = (std::min)(1.0, (std::max)(0.0, w - y0));
					auto at = [&](int xx, int yy) { return low[static_cast<size_t>(yy) * lw + xx]; };
					const double top = (1 - fx) * at(x0, y0) + fx * at(x0 + 1, y0);
					const double bottom = (1 - fx) * at(x0, y0 + 1) + fx * at(x0 + 1, y0 + 1);
					f[static_cast<size_t>(y) * kAheadW + x] = (1 - fy) * top + fy * bottom;
				}
		}
		auto codes = std::make_shared<std::vector<int>>(f.size());
		for (size_t i = 0; i < f.size(); ++i)
			(*codes)[i] = static_cast<int>(std::lround((std::min)(1.0, (std::max)(0.0, f[i])) * 1023.0));
		return codes;
	}

	void LookAhead(Monitor& m, uint64_t sequence, const std::shared_ptr<const std::vector<int>>& frame)
	{
		const Monitor::LumaSampler luma = [frame](int x, int y) { return (*frame)[static_cast<size_t>(y) * kAheadW + x]; };
		m.LookAheadFrame(sequence, kAheadW, kAheadH, luma, 0, 0, kAheadW, kAheadH);
	}

	// New seam (spec section 3): the ahead worker, after TAKING a job, blocks until released. Released on scope exit.
	struct AheadHold
	{
		Monitor& m;
		bool held = true;
		explicit AheadHold(Monitor& monitor) : m(monitor) { m.SetAheadWorkerHoldForTest(true); }
		void Release()
		{
			if (!held) return;
			held = false;
			m.SetAheadWorkerHoldForTest(false);
		}
		~AheadHold() { Release(); }
		AheadHold(const AheadHold&) = delete;
		AheadHold& operator=(const AheadHold&) = delete;
	};

	struct JoinOnExit
	{
		std::thread& t;
		~JoinOnExit() { if (t.joinable()) t.join(); }
	};

	// Live, latch fixes off (the look-ahead tests of SourceResolutionHookTests): a change pending so the look-ahead hunts.
	double ArmAhead(Monitor& m, uint64_t render, std::string& why)
	{
		m.InjectResultForTest(Reading(kUniform, kConfident, 1), render);
		return m.AutoFactor(kAheadH, kMinConfidence, why, Seconds(render), render);
	}

	// The worker's own verdict on one frame alone (no hold, nothing superseded): the reference ratio of that frame.
	Monitor::AheadState VerdictAlone(const std::shared_ptr<const std::vector<int>>& frame)
	{
		auto cuts = std::make_shared<std::set<uint64_t>>();
		Monitor m;
		m.SetLatchFixes(false);
		SetReaders(m, cuts);
		std::string why;
		ArmAhead(m, 1, why);
		const uint64_t event = 1 + Monitor::kLatencyFrames;
		cuts->insert(event);
		LookAhead(m, event, frame);
		Assert::IsTrue(PollFor([&] { return m.Ahead().ready; }, kWorkerBudget), L"fixture: the worker analysed the frame alone");
		return m.Ahead();
	}

	// R2a / R2b / R2c: event 1 taken by the (held) worker; then either the change stops pending (R2a) or a reset (R2b); re-armed;
	// event 2 found; released. The final look-ahead state, and whether event 1's verdict was ever shown as ready.
	struct BusyRun
	{
		Monitor::AheadState final;
		uint64_t e1 = 0, e2 = 0;
		bool event1Ready = false;
	};
	BusyRun BusyWorkerRun(bool resetMidAnalysis,
		const std::shared_ptr<const std::vector<int>>& first, const std::shared_ptr<const std::vector<int>>& second)
	{
		auto cuts = std::make_shared<std::set<uint64_t>>();
		Monitor m;
		m.SetLatchFixes(false);
		SetReaders(m, cuts);
		BusyRun out;
		const uint64_t ahead = Monitor::kLatencyFrames;   // how far the look-ahead runs ahead of the render sequence
		uint64_t render = 1;
		out.e1 = render + ahead;
		out.e2 = out.e1 + ahead;
		cuts->insert(out.e1);
		cuts->insert(out.e2);
		std::string why;
		Assert::AreEqual(1.0, ArmAhead(m, render, why), 0.0, L"fixture: armed, not engaged");
		AheadHold hold(m);
		LookAhead(m, out.e1, first);
		++render;
		if (resetMidAnalysis)
		{
			m.Discontinuity("sr2 reset mid-analysis");
			Assert::IsTrue(PollFor([&] { return m.Read().lastDiscontinuity == "sr2 reset mid-analysis"; }, kWorkerBudget),
				L"fixture: the analysis worker's reset ran");
			m.AutoFactor(kAheadH, kMinConfidence, why, Seconds(render), render);   // the reset frame
		}
		else
		{
			m.InjectResultForTest(Reading(1.0, 0.0, 1), render);   // native: no change pending any more
			m.AutoFactor(kAheadH, kMinConfidence, why, Seconds(render), render);
		}
		++render;
		Assert::AreEqual(1.0, ArmAhead(m, render, why), 0.0, L"fixture: re-armed");
		LookAhead(m, out.e2, second);
		hold.Release();
		PollFor([&] {
			const Monitor::AheadState a = m.Ahead();
			if (a.ready && a.targetSequence == out.e1) out.event1Ready = true;
			return a.ready && a.targetSequence == out.e2;
		}, kWorkerBudget);
		out.final = m.Ahead();
		return out;
	}

	// R3: a lower reading armed, one look-ahead cut event, and the worker's timing around the event frame.
	enum class Timing
	{
		ReadyBeforeEvent,          // the test waits for the verdict before rendering on (the worker is early)
		Free,                      // no hold, no wait: the worker's own speed
		HeldReleasedInsideBound,   // held; released from another thread at a quarter of the wait bound
		HeldPastEvent              // held through the event frame's decision; released after it
	};
	struct EventRun
	{
		uint64_t event = 0, engagedAt = 0;
		std::string trace, why, describe;
		bool reproducible = false;
		unsigned long long missed = 0;
	};
	EventRun RunEvent(Timing timing, bool frameBound)
	{
		auto cuts = std::make_shared<std::set<uint64_t>>();
		const auto frame = AheadFrame(Kind::Upscaled, 3000, 0.45);
		Monitor m;
		m.SetLatchFixes(false);
		SetReaders(m, cuts);
		const uint64_t lead = Monitor::kLatencyFrames;   // D, and how far the look-ahead runs ahead
		// The wait bound: a held-past run uses half a frame (it must run out); otherwise many frames (it must not).
		const double boundSeconds = timing == Timing::HeldPastEvent ? 0.5 * kFrameSeconds : 24.0 * kFrameSeconds;
		if (frameBound)
		{
			m.SetFrameBound(true, static_cast<uint32_t>(lead));
			m.SetDeterministicWait(true, static_cast<uint32_t>(std::lround(boundSeconds * 1e6)));
		}
		const uint64_t visibleFrom = frameBound ? lead + 1 : 1;   // the first decision that sees a reading (it arms)
		EventRun out;
		out.event = visibleFrom + 2 * lead + 2;
		cuts->insert(out.event);
		const uint64_t last = out.event + 2 * lead;
		std::unique_ptr<AheadHold> hold;
		std::thread releaser;
		JoinOnExit join{ releaser };
		for (uint64_t r = 1; r <= last; ++r)
		{
			const double t = Seconds(r);
			Snapshot s = Reading(kUniform, kConfident, 1);
			s.frames = r;
			m.InjectResultForTest(s, r);   // frame-bound: held, visible D frames later; live: at once
			if (frameBound) m.FrameFrontForTest(r, t);
			const uint64_t ahead = r + lead;
			if (ahead == out.event && (timing == Timing::HeldReleasedInsideBound || timing == Timing::HeldPastEvent))
				hold.reset(new AheadHold(m));
			LookAhead(m, ahead, frame);
			if (ahead == out.event && timing == Timing::ReadyBeforeEvent)
				Assert::IsTrue(PollFor([&] { return m.Ahead().ready; }, kWorkerBudget), L"fixture: the verdict came early");
			if (r == out.event && timing == Timing::HeldReleasedInsideBound)
			{
				Monitor* const mp = &m;
				releaser = std::thread([mp, boundSeconds] {
					std::this_thread::sleep_for(std::chrono::duration<double>(0.25 * boundSeconds));
					mp->SetAheadWorkerHoldForTest(false);
				});
			}
			std::string why;
			const double f = m.AutoFactor(kAheadH, kMinConfidence, why, t, r);
			if (r == out.event && timing == Timing::HeldPastEvent)
			{
				hold->Release();
				PollFor([&] { return m.Ahead().ready; }, 12.0 * kFrameSeconds);   // let a late verdict land (bounded)
			}
			char line[48];
			snprintf(line, sizeof(line), "%llu:%.4f;", static_cast<unsigned long long>(r), f);
			out.trace += line;
			if (f < 1.0 && out.engagedAt == 0)
			{
				out.engagedAt = r;
				out.why = why;
			}
		}
		if (releaser.joinable()) releaser.join();
		const Snapshot s = m.Read();
		out.reproducible = m.Reproducible();
		out.missed = s.aheadMissed;
		out.describe = SourceResolutionMonitor::Describe(s, m.AutoRatio(), true);
		return out;
	}

	std::vector<float> NoiseTiles(unsigned seed)
	{
		std::mt19937 rng(seed);
		std::normal_distribution<double> n(0.5, 0.12);
		std::vector<float> tiles(static_cast<size_t>(8) * Monitor::kTile * Monitor::kTile);
		for (float& v : tiles) v = static_cast<float>(std::round((std::min)(1.0, (std::max)(0.0, n(rng))) * 1023.0) / 1023.0);
		return tiles;
	}

	// A picture of a given size for FrameBegin (CPU only: NoteSource reads the texture's parameters, no GPU call).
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

	// ---- SR-1 scenarios (each run live and frame-bound) -------------------------------------------------------------------

	// R1a: armed at moments M, a cut DURING a confidence dip (moments M+1), recovery with no new cut.
	void CutDuringDip(bool bound)
	{
		Monitor m;
		Drive d(m, bound);
		const unsigned long long M = 3;
		const int dip = 3;
		Assert::IsTrue((dip + 8) * kFrameSeconds < m.EngageMaxWait(), L"fixture: the scenario is shorter than the engage wait");
		for (int i = 0; i < 2; ++i) d.Uniform(Reading(1.0, 0.0, M));
		Assert::AreEqual(1.0, d.Uniform(Reading(kUniform, kConfident, M)), 0.0, d.At(L"armed, not engaged").c_str());
		for (int i = 0; i < dip; ++i)
			Assert::AreEqual(1.0, d.Uniform(Reading(kUniform, kDoubtful, M + 1)), 0.0, d.At(L"the dip").c_str());
		Assert::AreEqual(1.0, d.Uniform(Reading(kUniform, kConfident, M + 1)), 0.0,
			d.At(L"recovery: re-armed, no switch on a frame without a cut").c_str());
		for (int i = 0; i < 4; ++i)
			Assert::AreEqual(1.0, d.Uniform(Reading(kUniform, kConfident, M + 1)), 0.0, d.At(L"no cut since the recovery").c_str());
		// Negative control: a real cut after the recovery engages on its own frame.
		Assert::AreEqual(kUniform, d.Uniform(Reading(kUniform, kConfident, M + 2)), 1e-12, d.At(L"engaged on the next cut").c_str());
		Assert::IsTrue(Has(d.why, "engaged at a cut"), d.At(L"through the cut").c_str());
	}

	// R1b: a dip longer than EngageMaxWait(), no cut at all: the recovery frame stays, the crossfade waits a full wait again.
	void LongDipNoCut(bool bound)
	{
		Monitor m;
		Drive d(m, bound);
		const unsigned long long M = 3;
		const double wait = m.EngageMaxWait();
		const int dip = static_cast<int>(std::ceil(wait / kFrameSeconds)) + 2;
		d.Uniform(Reading(1.0, 0.0, M));
		Assert::AreEqual(1.0, d.Uniform(Reading(kUniform, kConfident, M)), 0.0, d.At(L"armed").c_str());
		for (int i = 0; i < dip; ++i) d.Uniform(Reading(kUniform, kDoubtful, M));
		Assert::IsTrue(static_cast<double>(dip) * kFrameSeconds > wait, L"fixture: the dip outlasts the engage wait");
		Assert::AreEqual(1.0, d.Uniform(Reading(kUniform, kConfident, M)), 0.0,
			d.At(L"recovery after a long dip: no crossfade at once").c_str());
		const uint64_t recovered = d.seq;
		uint64_t engaged = 0;
		for (int i = 0; i < dip + 4 && engaged == 0; ++i)
			if (d.Uniform(Reading(kUniform, kConfident, M)) < 1.0) engaged = d.seq;
		Assert::IsTrue(engaged != 0, L"negative control: the crossfade still comes");
		const double after = Seconds(engaged) - Seconds(recovered);
		Assert::IsTrue(after >= wait - 1e-9, d.At(L"not before a full wait from the recovery frame").c_str());
		Assert::IsTrue(after < wait + kFrameSeconds + 1e-9, d.At(L"at the first frame a full wait after the recovery").c_str());
		Assert::IsTrue(Has(d.why, "crossfade"), d.At(L"by the crossfade").c_str());
		// Negative control: the same recovery, then a real cut: engaged on that frame.
		Monitor c;
		Drive e(c, bound);
		e.Uniform(Reading(1.0, 0.0, M));
		e.Uniform(Reading(kUniform, kConfident, M));
		for (int i = 0; i < dip; ++i) e.Uniform(Reading(kUniform, kDoubtful, M));
		Assert::AreEqual(1.0, e.Uniform(Reading(kUniform, kConfident, M)), 0.0, e.At(L"control recovery").c_str());
		Assert::AreEqual(1.0, e.Uniform(Reading(kUniform, kConfident, M)), 0.0, e.At(L"control: no cut yet").c_str());
		Assert::AreEqual(kUniform, e.Uniform(Reading(kUniform, kConfident, M + 1)), 1e-12, e.At(L"control: the cut").c_str());
	}

	// R1c: a ready, agreeing look-ahead event at or before the render sequence left over from the dip.
	void StaleAheadEvent(bool bound)
	{
		Monitor m;
		Drive d(m, bound);
		const unsigned long long M = 3;
		d.Uniform(Reading(1.0, 0.0, M));
		Assert::AreEqual(1.0, d.Uniform(Reading(kUniform, kConfident, M)), 0.0, d.At(L"armed").c_str());
		for (int i = 0; i < 2; ++i) d.Uniform(Reading(kUniform, kDoubtful, M));
		Monitor::AheadState a;
		a.eventSequence = d.seq;   // <= every later render sequence
		a.targetSequence = d.seq + 1;
		a.ready = true;
		a.informative = true;
		a.ratio = kUniform;   // agrees with the pending change
		m.SetAheadForTest(a, d.seq);
		for (int i = 0; i < 2; ++i) d.Uniform(Reading(kUniform, kDoubtful, M));
		Assert::AreEqual(1.0, d.Uniform(Reading(kUniform, kConfident, M)), 0.0, d.At(L"recovery: the stale event is not used").c_str());
		Assert::IsFalse(Has(d.why, "look-ahead verified"), d.At(L"no look-ahead engage").c_str());
		for (int i = 0; i < 3; ++i)
			Assert::AreEqual(1.0, d.Uniform(Reading(kUniform, kConfident, M)), 0.0, d.At(L"no cut since the recovery").c_str());
		Assert::AreEqual(kUniform, d.Uniform(Reading(kUniform, kConfident, M + 1)), 1e-12, d.At(L"negative control: the cut").c_str());
	}

	// R1d: R1a through AutoFactors on the per-axis path (the listed 720x480 pair).
	void PerAxisCutDuringDip(bool bound)
	{
		Monitor m;
		Drive d(m, bound);
		const unsigned long long M = 3;
		double fx = 1.0, fy = 1.0;
		d.Axes(Reading(1.0, 0.0, M), fx, fy);
		d.Axes(AxisReading(kConfident, M), fx, fy);
		Assert::IsTrue(fx == 1.0 && fy == 1.0, d.At(L"per axis: armed, not engaged").c_str());
		for (int i = 0; i < 3; ++i) d.Axes(AxisReading(kDoubtful, M + 1), fx, fy);
		d.Axes(AxisReading(kConfident, M + 1), fx, fy);
		Assert::AreEqual(1.0, fx, 0.0, d.At(L"per axis recovery: width stays").c_str());
		Assert::AreEqual(1.0, fy, 0.0, d.At(L"per axis recovery: height stays").c_str());
		for (int i = 0; i < 4; ++i)
		{
			d.Axes(AxisReading(kConfident, M + 1), fx, fy);
			Assert::IsTrue(fx == 1.0 && fy == 1.0, d.At(L"per axis: no cut since the recovery").c_str());
		}
		d.Axes(AxisReading(kConfident, M + 2), fx, fy);
		Assert::AreEqual(kAxisX, fx, 1e-12, d.At(L"negative control: per axis engaged on the next cut (width)").c_str());
		Assert::AreEqual(kAxisY, fy, 1e-12, d.At(L"negative control: per axis engaged on the next cut (height)").c_str());
	}

	// R1e: engaged higher, a lower change pending almost a full wait, a confidence-only rise (the up-wait), back down.
	void UpWaitReturn(bool bound)
	{
		Monitor m;
		Drive d(m, bound);
		const unsigned long long M = 3;
		const double wait = m.EngageMaxWait();
		d.Uniform(Reading(1.0, 0.0, M));
		d.Uniform(Reading(kHigher, kConfident, M));
		Assert::AreEqual(kHigher, d.Uniform(Reading(kHigher, kConfident, M + 1)), 1e-12, d.At(L"fixture: engaged higher at a cut").c_str());
		Assert::AreEqual(kHigher, d.Uniform(Reading(kUniform, kConfident, M + 1)), 1e-12, d.At(L"the lower change armed").c_str());
		// Pending until just under a full wait; the rise ends about a full wait after arming; back down just past it.
		const int pendingFrames = static_cast<int>(std::floor(wait / kFrameSeconds)) - 2;
		for (int i = 1; i < pendingFrames; ++i)
			Assert::AreEqual(kHigher, d.Uniform(Reading(kUniform, kConfident, M + 1)), 1e-12, d.At(L"pending, no cut").c_str());
		const int rise = 3;
		Assert::IsTrue(rise * kFrameSeconds < Monitor::kDisengageWaitSeconds, L"fixture: the rise is inside the disengage wait");
		for (int i = 0; i < rise; ++i)
			Assert::AreEqual(kHigher, d.Uniform(Reading(kUniform, kDoubtful, M + 1)), 1e-12, d.At(L"confidence-only rise").c_str());
		Assert::AreEqual(kHigher, d.Uniform(Reading(kUniform, kConfident, M + 1)), 1e-12,
			d.At(L"back down: re-armed, no switch (the old wait does not carry over)").c_str());
		for (int i = 0; i < 4; ++i)
			Assert::AreEqual(kHigher, d.Uniform(Reading(kUniform, kConfident, M + 1)), 1e-12, d.At(L"no cut yet").c_str());
		Assert::AreEqual(kUniform, d.Uniform(Reading(kUniform, kConfident, M + 2)), 1e-12, d.At(L"negative control: the cut").c_str());
		Assert::IsTrue(Has(d.why, "engaged at a cut"), d.At(L"through the cut").c_str());
	}
}

namespace VideoProcessorTest
{
	using namespace SourceResolutionLatchStaleTestsNs;

	TEST_CLASS(SourceResolutionLatchStaleTests)
	{
	public:
		// ---- SR-1 (HIGH): stale pending state ---------------------------------------------------------------------------------
		TEST_METHOD(R1aCutDuringDipDoesNotEngageOnRecoveryLive) { CutDuringDip(false); }
		TEST_METHOD(R1aCutDuringDipDoesNotEngageOnRecoveryFrameBound) { CutDuringDip(true); }
		TEST_METHOD(R1bLongDipRestartsTheEngageWaitLive) { LongDipNoCut(false); }
		TEST_METHOD(R1bLongDipRestartsTheEngageWaitFrameBound) { LongDipNoCut(true); }
		TEST_METHOD(R1cStaleAheadEventIsNotUsedOnRecoveryLive) { StaleAheadEvent(false); }
		TEST_METHOD(R1cStaleAheadEventIsNotUsedOnRecoveryFrameBound) { StaleAheadEvent(true); }
		TEST_METHOD(R1dPerAxisCutDuringDipDoesNotEngageOnRecoveryLive) { PerAxisCutDuringDip(false); }
		TEST_METHOD(R1dPerAxisCutDuringDipDoesNotEngageOnRecoveryFrameBound) { PerAxisCutDuringDip(true); }
		TEST_METHOD(R1eUpWaitReturnDoesNotEngageAtOnceLive) { UpWaitReturn(false); }
		TEST_METHOD(R1eUpWaitReturnDoesNotEngageAtOnceFrameBound) { UpWaitReturn(true); }

		// ---- SR-2 (MEDIUM): look-ahead job lost ---------------------------------------------------------------------------------
		TEST_METHOD(R2aJobQueuedWhileTheWorkerIsBusyIsAnalysed)
		{
			const BusyRun r = BusyWorkerRun(false, AheadFrame(Kind::Native, 2000, 0.75), AheadFrame(Kind::Upscaled, 1000, 0.75));
			Assert::IsTrue(r.final.ready, L"event 2's verdict arrives after the busy worker is released");
			Assert::AreEqual<unsigned long long>(r.e2, r.final.targetSequence, L"the verdict is event 2's");
			Assert::AreEqual<unsigned long long>(r.e2, r.final.eventSequence, L"event 2 is the event");
		}

		TEST_METHOD(R2bJobQueuedAfterAResetMidAnalysisIsAnalysed)
		{
			const BusyRun r = BusyWorkerRun(true, AheadFrame(Kind::Native, 2000, 0.75), AheadFrame(Kind::Upscaled, 1000, 0.75));
			Assert::IsFalse(r.event1Ready, L"the reset event's verdict never marks ready");
			Assert::IsTrue(r.final.ready, L"event 2's verdict arrives although the reset cleared a flag the worker owned");
			Assert::AreEqual<unsigned long long>(r.e2, r.final.targetSequence, L"the verdict is event 2's");
		}

		TEST_METHOD(R2cASupersededVerdictNeverLandsOnTheNewerEvent)
		{
			const auto native = AheadFrame(Kind::Native, 2000, 0.75);
			const auto upscaled = AheadFrame(Kind::Upscaled, 1000, 0.75);
			// Negative control / reference: the worker's own verdict on each frame alone; they differ.
			const Monitor::AheadState alone1 = VerdictAlone(native);
			const Monitor::AheadState alone2 = VerdictAlone(upscaled);
			Assert::IsTrue(std::fabs(alone1.ratio - alone2.ratio) > 0.02, L"fixture: the two frames read apart");
			const BusyRun r = BusyWorkerRun(false, native, upscaled);
			Assert::IsTrue(r.final.ready, L"a verdict for event 2");
			Assert::AreEqual(alone2.ratio, r.final.ratio, 1e-12, L"the ratio is event 2's frame, not the superseded job's");
			Assert::AreEqual(alone2.informative, r.final.informative, L"the informative flag is event 2's frame");
		}

		// ---- SR-3 (MEDIUM): the engage frame is reproducible -----------------------------------------------------------------
		TEST_METHOD(R3aFrameBoundEngageWithLookAheadIsReproducible)
		{
			const EventRun a = RunEvent(Timing::Free, true);
			const EventRun b = RunEvent(Timing::HeldReleasedInsideBound, true);
			Logger::WriteMessage(("free: " + a.trace + "\nheld: " + b.trace + "\n").c_str());
			Assert::AreEqual<unsigned long long>(a.event, a.engagedAt, W("engaged exactly on the event frame: " + a.why).c_str());
			Assert::IsTrue(Has(a.why, "look-ahead verified"), W(a.why).c_str());
			Assert::AreEqual<unsigned long long>(b.event, b.engagedAt, W("the held worker's run too: " + b.why).c_str());
			Assert::AreEqual(a.trace, b.trace, L"identical per-frame decisions whatever the worker's timing");
			Assert::IsTrue(a.reproducible && b.reproducible, L"both runs reproducible");
			Assert::AreEqual<unsigned long long>(0, a.missed + b.missed, L"no look-ahead verdict missed");
		}

		TEST_METHOD(R3bFrameBoundMissIsCountedShownAndNeverEngagesLate)
		{
			// Negative control: the same scenario with the verdict early engages on the event frame.
			const EventRun early = RunEvent(Timing::ReadyBeforeEvent, true);
			Assert::AreEqual<unsigned long long>(early.event, early.engagedAt, W("control: " + early.why).c_str());
			const EventRun r = RunEvent(Timing::HeldPastEvent, true);
			Logger::WriteMessage(("held past: " + r.trace + "\n" + r.describe + "\n").c_str());
			Assert::AreEqual<unsigned long long>(0, r.engagedAt, W("no engage on the event frame or later for it: " + r.why).c_str());
			Assert::AreEqual<unsigned long long>(1, r.missed, L"the miss is counted (Snapshot::aheadMissed)");
			Assert::IsFalse(r.reproducible, L"a missed verdict makes the run not reproducible");
			Assert::IsTrue(Has(r.describe, "look-ahead verdict missed"), W(r.describe).c_str());
		}

		TEST_METHOD(R3cLiveLateVerdictDoesNotEngageAndIsCounted)
		{
			const EventRun early = RunEvent(Timing::ReadyBeforeEvent, false);
			Assert::AreEqual<unsigned long long>(early.event, early.engagedAt, W("control: an early verdict engages: " + early.why).c_str());
			const EventRun r = RunEvent(Timing::HeldPastEvent, false);
			Logger::WriteMessage(("live held past: " + r.trace + "\n").c_str());
			Assert::AreEqual<unsigned long long>(0, r.engagedAt, W("a verdict ready after its event frame engages nothing: " + r.why).c_str());
			Assert::AreEqual<unsigned long long>(1, r.missed, L"counted (Snapshot::aheadMissed, live Read)");
		}

		// ---- SR-4 (MEDIUM): era leaks ----------------------------------------------------------------------------------------
		TEST_METHOD(R4aLiveStaleEpochJobIsDroppedNotAnalysed)
		{
			Monitor m;
			m.SetWorkerPausedForTest(true);
			m.SubmitJobForTest(NoiseTiles(11), 8, Seconds(1), kW, kH, 8, Monitor::kTile, kBlack, 1);   // copied before the discontinuity
			m.Discontinuity("sr4 stale job");
			const int newW = 2 * kW, newH = 2 * kH;   // the new era's copy: another size, so its reading is recognisable
			m.SubmitJobForTest(NoiseTiles(12), 8, Seconds(2), newW, newH, 8, Monitor::kTile, kBlack, 2);
			m.SetWorkerPausedForTest(false);
			Assert::IsTrue(PollFor([&] { return m.Read().nativeHeight == newH; }, kWorkerBudget),
				L"negative control: the new era's job was analysed (the FIFO ran past the stale one)");
			const Snapshot s = m.Read();
			Assert::AreEqual(std::string("sr4 stale job"), s.lastDiscontinuity, L"the reset ran");
			Assert::AreEqual<unsigned long long>(1, s.frames, L"the old era's job did not advance the new era's evidence");
			m.SetFrameBound(true, 0);   // Read() reports heldStale while frame-bound (SetFrameBound does not reset it)
			Assert::AreEqual<unsigned long long>(1, m.Read().heldStale, L"the dropped job is counted as stale");
		}

		TEST_METHOD(R4bLiveResetFrameDoesNotReArmFromThePreResetSnapshot)
		{
			Monitor m;
			Drive d(m, false);
			const unsigned long long M = 3;
			d.Uniform(Reading(1.0, 0.0, M));
			Assert::AreEqual(1.0, d.Uniform(Reading(kUniform, kConfident, M)), 0.0, d.At(L"armed").c_str());
			m.SetWorkerPausedForTest(true);
			m.Discontinuity("sr4 reset frame");
			Assert::AreEqual(1.0, d.Uniform(Reading(kUniform, kConfident, M)), 0.0, d.At(L"the reset frame").c_str());
			for (int i = 0; i < 4; ++i)
			{
				Assert::AreEqual(1.0, d.Uniform(Reading(kUniform, kConfident, M + 1)), 0.0,
					d.At(L"old-era snapshot with a moved cut count: native").c_str());
				Assert::IsFalse(Has(d.why, "engaged"), d.At(L"no engage from the old era").c_str());
			}
			m.SetWorkerPausedForTest(false);
			Assert::IsTrue(PollFor([&] { return m.Read().lastDiscontinuity == "sr4 reset frame"; }, kWorkerBudget),
				L"fixture: the worker's reset ran");
			Assert::AreEqual(1.0, d.Uniform(Reading(kUniform, kConfident, M + 1)), 0.0, d.At(L"new era: armed fresh").c_str());
			for (int i = 0; i < 3; ++i)
				Assert::AreEqual(1.0, d.Uniform(Reading(kUniform, kConfident, M + 1)), 0.0, d.At(L"new era: no cut yet").c_str());
			Assert::AreEqual(kUniform, d.Uniform(Reading(kUniform, kConfident, M + 2)), 1e-12, d.At(L"negative control: a later cut").c_str());
		}

		TEST_METHOD(R4cLivePerAxisStateResetsOnTheResetFrame)
		{
			Monitor m;
			Drive d(m, false);
			const unsigned long long M = 3;
			double fx = 1.0, fy = 1.0;
			d.Axes(Reading(1.0, 0.0, M), fx, fy);
			d.Axes(AxisReading(kConfident, M), fx, fy);
			d.Axes(AxisReading(kConfident, M + 1), fx, fy);
			Assert::AreEqual(kAxisX, fx, 1e-12, d.At(L"negative control: the per-axis pair engaged").c_str());
			Assert::AreEqual(kAxisY, fy, 1e-12, d.At(L"negative control: the per-axis pair engaged").c_str());
			m.SetWorkerPausedForTest(true);
			m.Discontinuity("sr4 per-axis");
			d.Axes(AxisReading(kConfident, M + 1), fx, fy);
			m.SetWorkerPausedForTest(false);
			Assert::AreEqual(1.0, fx, 0.0, d.At(L"native width on the reset frame").c_str());
			Assert::AreEqual(1.0, fy, 0.0, d.At(L"native height on the reset frame").c_str());
		}

		// R4d: the frame-bound path of R4b (green before and after: the visible snapshot is reset in ReleaseHeldFor).
		TEST_METHOD(R4dFrameBoundResetFrameNonRegression)
		{
			Monitor m;
			const uint64_t lead = Monitor::kLatencyFrames;
			m.SetFrameBound(true, static_cast<uint32_t>(lead));
			const unsigned long long M = 3;
			uint64_t r = 0;
			std::string why;
			auto step = [&](bool inject, unsigned long long moments) {
				++r;
				if (inject)
				{
					Snapshot s = Reading(kUniform, kConfident, moments);
					s.frames = r;
					m.InjectResultForTest(s, r);
				}
				m.FrameFrontForTest(r, Seconds(r));
				return m.AutoFactor(kH, kMinConfidence, why, Seconds(r), r);
			};
			bool armed = false;
			for (uint64_t i = 0; i <= lead; ++i)
			{
				Assert::AreEqual(1.0, step(true, M), 0.0, W("before the discontinuity: " + why).c_str());
				armed = armed || Has(why, "waiting");
			}
			Assert::IsTrue(armed, L"fixture: armed before the discontinuity");
			for (uint64_t k = 1; k <= lead; ++k)
			{
				Snapshot s = Reading(kUniform, kConfident, M + 1);   // the old era's analyses, held for the next frames
				s.frames = r + k;
				m.InjectResultForTest(s, r + k);
			}
			m.Discontinuity("sr4 bound");
			for (uint64_t k = 1; k <= lead; ++k)
			{
				Assert::AreEqual(1.0, step(false, 0), 0.0, W("old-era results are stale: " + why).c_str());
				Assert::IsFalse(Has(why, "engaged"), W(why).c_str());
			}
			armed = false;
			for (uint64_t k = 0; k < 3 * lead; ++k)
			{
				Assert::AreEqual(1.0, step(true, M + 1), 0.0, W("new era: " + why).c_str());
				armed = armed || Has(why, "waiting");
			}
			Assert::IsTrue(armed, L"new era: armed fresh");
			const uint64_t cut = r + 1;
			while (r + 1 < cut + lead)
				Assert::AreEqual(1.0, step(true, M + 2), 0.0, W("the cut is not visible yet: " + why).c_str());
			Assert::AreEqual(kUniform, step(true, M + 2), 1e-12, W("negative control: engaged when the cut becomes visible: " + why).c_str());
			Assert::IsTrue(m.Read().heldStale >= lead, L"the old era's held results were dropped as stale");
		}

		// ---- SR-10: the discontinuity cause is copied -----------------------------------------------------------------------
		TEST_METHOD(SR10LiveDiscontinuityCauseIsCopied)
		{
			char cause[32] = "sr10 original cause";
			{
				Monitor control;   // negative control: the buffer unchanged reads back as given
				control.SetWorkerPausedForTest(true);
				control.Discontinuity(cause);
				control.SetWorkerPausedForTest(false);
				Assert::IsTrue(PollFor([&] { return !control.Read().lastDiscontinuity.empty(); }, kWorkerBudget));
				Assert::AreEqual(std::string("sr10 original cause"), control.Read().lastDiscontinuity);
			}
			Monitor m;
			m.SetWorkerPausedForTest(true);
			m.Discontinuity(cause);
			strcpy_s(cause, "sr10 overwritten!!");   // the caller reuses its buffer before the worker ran
			m.SetWorkerPausedForTest(false);
			Assert::IsTrue(PollFor([&] { return !m.Read().lastDiscontinuity.empty(); }, kWorkerBudget), L"the worker's reset ran");
			Assert::AreEqual(std::string("sr10 original cause"), m.Read().lastDiscontinuity, L"the text at the call, not the buffer now");
		}

		TEST_METHOD(SR10FrameBoundDiscontinuityCauseIsCopied)
		{
			char cause[32] = "sr10 bound cause";
			Monitor m;
			m.SetFrameBound(true, 0);
			std::string why;
			m.FrameFrontForTest(1, Seconds(1));
			m.AutoFactor(kH, kMinConfidence, why, Seconds(1), 1);
			m.Discontinuity(cause);
			strcpy_s(cause, "sr10 overwritten!");
			m.FrameFrontForTest(2, Seconds(2));
			m.AutoFactor(kH, kMinConfidence, why, Seconds(2), 2);
			Assert::AreEqual(std::string("sr10 bound cause"), m.Read().lastDiscontinuity, L"the visible reset names the cause given");
		}

		// ---- SR-11: frozen source time is a visible status ---------------------------------------------------------------
		TEST_METHOD(SR11FrameBoundFrozenSourceTimeIsShownNotRead)
		{
			const FakePicture picture(kW, kH);
			// Enough frames for a running clock to pass several analysis intervals.
			Monitor probe;
			const uint64_t frames = 4 * static_cast<uint64_t>(std::ceil(probe.intervalSeconds / kFrameSeconds)) + 1;
			{
				Monitor control;   // negative control: the same frames on a running clock
				control.SetFrameBound(true, 0);
				for (uint64_t r = 1; r <= frames; ++r) control.FrameBegin(picture.frame, r, Seconds(r));
				const std::string text = SourceResolutionMonitor::Describe(control.Read(), 1.0, true);
				Assert::IsFalse(Has(text, "no rate"), W(text).c_str());
			}
			Monitor m;
			m.SetFrameBound(true, 0);
			for (uint64_t r = 1; r <= frames; ++r) m.FrameBegin(picture.frame, r, Seconds(1));   // rate 0: the time never moves
			const std::string text = SourceResolutionMonitor::Describe(m.Read(), 1.0, true);
			Assert::IsTrue(Has(text, "not read (no rate)"), W(text).c_str());
		}

		// ---- SR-12: a picture under the tile minimum is a visible status ------------------------------------------------------
		TEST_METHOD(SR12PictureUnderTheTileMinimumIsShownNotRead)
		{
			Monitor probe;
			const int smallH = probe.TileFor(kH) / 2;   // half the smallest tile: no row of tiles fits
			const int smallW = smallH * kW / kH;
			Assert::IsTrue(smallH < probe.TileFor(smallH), L"fixture: under one tile");
			{
				const FakePicture big(kW, kH);   // negative control: the conventional raster is read
				Monitor control;
				control.FrameBegin(big.frame, 1, Seconds(1));
				const std::string text = SourceResolutionMonitor::Describe(control.Read(), 1.0, true);
				Assert::IsFalse(Has(text, "not read"), W(text).c_str());
			}
			const FakePicture tinyPicture(smallW, smallH);
			Monitor m;
			m.FrameBegin(tinyPicture.frame, 1, Seconds(1));
			const std::string text = SourceResolutionMonitor::Describe(m.Read(), 1.0, true);
			Assert::IsTrue(Has(text, "not read (picture too small)"), W(text).c_str());
		}
	};
}
