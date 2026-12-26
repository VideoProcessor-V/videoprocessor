/*
 * Copyright(C) 2026 VP-V contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */
// Slice 21 W21-2 (W8): the source-resolution look-ahead at a 12-bit code range (CodedLumaSampler, 4095). It reaches the same decisions
// as the 10-bit read of the same picture, its axis-level blank threshold keeps its meaning (a one-native-code texture is still blank),
// and the walk of a packed DV frame reads the frame's one shared 12-bit decode when the host kept it, else its own samples, counted
// once per visit. CPU only. New class in a new file (rule 28: SourceResolutionHookTests is not edited).
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <VP-V/core/ComputeOnce.h>
#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/FallbackStatus.h>
#include <VP-V/modules/input/signal/DvTunnelTapLaw.h>
#include <VP-V/modules/input/source_analysis/AnalysisAxis10.h>
#include <VP-V/modules/input/source_analysis/CodedLumaSampler.h>
#include <VP-V/modules/input/source_analysis/AnalysisLumaDomain.h>
#include <VP-V/modules/input/source_analysis/SourceAheadWalk.h>
#include <VP-V/modules/input/source_analysis/SourceFrameTap.h>
#include <VP-V/modules/input/source_analysis/SourceResolutionMonitor.h>
#include <VP-V/modules/input/source_analysis/VpFrameAnalysis.h>
#include <VP-V/modules/input/source_analysis/VpFrameAnalysisHost.h>

#include <VideoFrameEncoding.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace LookAheadAt4095TestsNs
{
	namespace Tap = VpFrameAnalysis::SourceFrameTap;
	using Monitor = SourceResolutionMonitor::Monitor;
	using VpSkeleton::SourceFrameView;

	// 4096 r210 words (alignment 2, big endian): pixel `code` (row-major, 64 wide) carries intensity code. Limited range: the tap is the code.
	struct Ramp
	{
		std::vector<uint8_t> bytes;
		VpvAnalysisLumaSource source;
		Ramp()
		{
			const int width = 64, height = 64;
			bytes.assign(static_cast<size_t>(width) * height * 4, 0);
			for (uint32_t code = 0; code < 4096u; ++code)
			{
				const uint32_t word = ((code >> 4) << 10) | (code & 15u);
				for (unsigned k = 0; k < 4; ++k) bytes[code * 4 + k] = static_cast<uint8_t>(word >> (24 - 8 * k));
			}
			source.format = Vpv::AnalysisLuma::kPackedDolbyVision422;
			source.encoding = VideoFrameEncoding::R210;
			source.width = width;
			source.height = height;
			source.rgbBitAlignment = 2;
			source.fullRangeYuv = false;
			source.data = bytes.data();
			source.dataBytes = bytes.size();
			source.rowBytes = static_cast<size_t>(width) * 4;
		}
	};

	// ---- the walk, run against a fake host (the LookAheadWalkTests pattern) -------------------------------------------------------
	struct FakeMode { double RefreshRateHz() const { return 24.0; } };
	struct FakeState { std::shared_ptr<FakeMode> displayMode; bool dolbyVisionTunnel = true; };
	struct FakeFrame
	{
		long long GetTimingTimestamp() const { return 0; }
		void SourceBufferAddRef() {}
	};
	struct FakeIdentity { int sourceFormatGeneration = 0; };
	struct FakeQueued
	{
		FakeFrame frame;
		std::shared_ptr<FakeState> state;
		std::shared_ptr<const int> converted;
		std::shared_ptr<int> analysis;
		FakeIdentity activePictureIdentity;
		unsigned long long sourceSequence = 0;
	};
	struct Prepared { VpvAnalysisLumaSource source; };

	// What the fake monitor saw: each LookAheadFrame call's sequence, the declared code range and five samples read through the sampler.
	struct Seen
	{
		std::vector<uint64_t> sequences;
		std::vector<uint32_t> codeMaximums;
		std::vector<int> samples;   // five per call: pixel (0,0), (1,0), (0,1), (63,0), (63,63)
		int plainCalls = 0;
	};

	struct FakeMonitor
	{
		Seen* seen = nullptr;
		unsigned long long LookAheadEra() const { return 0; }
		template <class F> void LookAheadFrame(unsigned long long sequence, int, int, F&& f, int, int, int, int)
		{
			Visit(sequence, f, std::is_same<typename std::decay<F>::type, SourceResolutionMonitor::CodedLumaSampler>());
		}
		template <class F> void Visit(unsigned long long, F&, std::false_type) { ++seen->plainCalls; }
		template <class F> void Visit(unsigned long long sequence, F& f, std::true_type)
		{
			seen->sequences.push_back(sequence);
			seen->codeMaximums.push_back(f.codeMaximum);
			const int at[5][2] = { { 0, 0 }, { 1, 0 }, { 0, 1 }, { 63, 0 }, { 63, 63 } };
			for (const auto& p : at) seen->samples.push_back(f(p[0], p[1]));
		}
	};

	VpvAnalysisLumaSource* gPrepared = nullptr;

	struct FakeImpl
	{
		FallbackStatus::Registry fallbacks;
		void SyncFallback(const FallbackCatalog::Decision& d) { FallbackCatalog::Sync(fallbacks, d); }
		FallbackCatalog::LookAheadFailures sourceAheadFailures = FallbackCatalog::SourceResolutionWorker();
		struct { struct { FakeMonitor sourceMonitor; } sourceAnalysis; } vpv;
		template <class... A> static Prepared PrepareFrameAnalysis(A&&...)
		{
			Prepared p;
			p.source = *gPrepared;
			return p;
		}
	};

	// One walk visit of the frame `sequence` of `source`.
	void Walk(FakeImpl& impl, VpvAnalysisLumaSource& source, uint64_t sequence)
	{
		struct PreparedScope
		{
			explicit PreparedScope(VpvAnalysisLumaSource* s) { gPrepared = s; }
			~PreparedScope() { gPrepared = nullptr; }
			PreparedScope(const PreparedScope&) = delete;
			PreparedScope& operator=(const PreparedScope&) = delete;
		} preparedScope(&source);
		std::vector<FakeQueued> frames(1);
		frames[0].state = std::make_shared<FakeState>();
		frames[0].state->displayMode = std::make_shared<FakeMode>();
		frames[0].sourceSequence = sequence;
		SourceResolution::SourceAheadView<FakeImpl, FakeQueued> view{ impl, frames };
		SourceResolution::RunAheadWalk(view);
	}

	struct ComputeOnceGuard
	{
		bool prevEnabled = false;
		ComputeOnce::ThreadFrame prevFrame;
		ComputeOnceGuard()
			: prevEnabled(ComputeOnce::Enabled())
			, prevFrame(ComputeOnce::Current())
		{
			ComputeOnce::SetEnabled(true);
			ComputeOnce::Global().Reset();
			ComputeOnce::Current() = ComputeOnce::ThreadFrame();
		}
		~ComputeOnceGuard()
		{
			ComputeOnce::Global().Reset();
			ComputeOnce::Current() = prevFrame;
			ComputeOnce::SetEnabled(prevEnabled);
		}
		ComputeOnceGuard(const ComputeOnceGuard&) = delete;
		ComputeOnceGuard& operator=(const ComputeOnceGuard&) = delete;
	};

	namespace
	{
		struct TapScope
		{
			const void* owner = nullptr;
			bool active = false;
			template <class Fn>
			TapScope(const void* ow, Fn&& fn) : owner(ow), active(true) { Tap::Register(owner, std::forward<Fn>(fn)); }
			void Release() { if (active) { Tap::Unregister(owner); active = false; } }
			~TapScope() { Release(); }
			TapScope(const TapScope&) = delete;
			TapScope& operator=(const TapScope&) = delete;
		};
	}

	int PrivateAheadRows(uint32_t& frames, uint64_t& calls)
	{
		int rows = 0;
		frames = 0;
		calls = 0;
		for (const ComputeOnce::UnitRow& r : ComputeOnce::Global().Rows())
			if (r.unit == "analysis.tap12" && r.variant == "private:source-look-ahead samples")
			{
				++rows;
				frames = static_cast<uint32_t>(r.frames);
				calls = r.calls;
			}
		return rows;
	}

	// ---- the look-ahead fixture (SourceResolutionHookTests shape), through two monitors in lockstep ----------------------------------
	const int FW = 1024, FH = 512;

	std::vector<double> Upscaled(unsigned seed, double level)
	{
		std::mt19937 rng(seed);
		std::normal_distribution<double> noise(0.0, 0.08);
		std::vector<double> f(static_cast<size_t>(FW) * FH);
		const int lw = FW / 2, lh = FH / 2;
		std::vector<double> low(static_cast<size_t>(lw) * lh);
		for (double& v : low) v = level + noise(rng);
		for (int y = 0; y < FH; ++y)
			for (int x = 0; x < FW; ++x)
			{
				const double u = (x + 0.5) * 0.5 - 0.5, w = (y + 0.5) * 0.5 - 0.5;
				const int x0 = (std::max)(0, (std::min)(lw - 2, static_cast<int>(std::floor(u))));
				const int y0 = (std::max)(0, (std::min)(lh - 2, static_cast<int>(std::floor(w))));
				const double fx = (std::min)(1.0, (std::max)(0.0, u - x0)), fy = (std::min)(1.0, (std::max)(0.0, w - y0));
				auto at = [&](int xx, int yy) { return low[static_cast<size_t>(yy) * lw + xx]; };
				f[static_cast<size_t>(y) * FW + x] = (1 - fy) * ((1 - fx) * at(x0, y0) + fx * at(x0 + 1, y0)) + fy * ((1 - fx) * at(x0, y0 + 1) + fx * at(x0 + 1, y0 + 1));
			}
		return f;
	}

	std::vector<double> Native(unsigned seed, double level)
	{
		std::mt19937 rng(seed);
		std::normal_distribution<double> noise(0.0, 0.08);
		std::vector<double> f(static_cast<size_t>(FW) * FH);
		for (double& v : f) v = level + noise(rng);
		return f;
	}

	int Code10(double v) { return static_cast<int>(std::lround((std::min)(1.0, (std::max)(0.0, v)) * 1023.0)); }

	// The monitor's own analysis of a displayed frame (8 tiles, 10-bit codes), fed identically to both monitors.
	void Analyse(Monitor& m, const std::vector<double>& f, double t)
	{
		const int T = Monitor::kTile;
		std::vector<float> tiles(static_cast<size_t>(8) * T * T);
		for (int i = 0; i < 8; ++i)
		{
			const int x0 = (i % 4) * (FW - T) / 3, y0 = (i / 4) * (FH - T);
			for (int y = 0; y < T; ++y)
				for (int x = 0; x < T; ++x)
					tiles[(static_cast<size_t>(i) * T + y) * T + x] = static_cast<float>(Code10(f[static_cast<size_t>(y0 + y) * FW + x0 + x]) / 1023.0);
		}
		m.AnalyseTilesForTest(tiles, 8, t, FW, FH);
	}

	bool WaitReady(Monitor& m)
	{
		for (int tries = 0; tries < 400 && !m.Ahead().ready; ++tries) std::this_thread::sleep_for(std::chrono::milliseconds(5));
		return m.Ahead().ready;
	}

	// SR-4: after a live-mode Discontinuity(cause), wait for the worker thread's reset to publish the new evidenceEpoch
	// before injecting Era-2 results (matching SourceResolutionLatchStaleTests.cpp:660).
	void WaitDiscontinuity(Monitor& m, const char* cause)
	{
		for (int tries = 0; tries < 400 && m.Read().lastDiscontinuity != cause; ++tries)
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		Assert::AreEqual(std::string(cause), m.Read().lastDiscontinuity, L"fixture: worker reset ran for discontinuity");
	}

	// Upscaled shots until auto waits for the next cut, one monitor (`b` may be null: the lockstep partner). Returns the time reached.
	double UntilWaiting(Monitor& a, Monitor* b, uint64_t& seq)
	{
		double t = 0.0;
		std::string whyA, whyB;
		for (int shot = 0; shot < 12; ++shot)
			for (int i = 0; i < 8; ++i)
			{
				const std::vector<double> f = Upscaled(50 + shot * 13 + i, shot % 2 ? 0.55 : 0.35);
				Analyse(a, f, t);
				const double fa = a.AutoFactor(FH, 0.8, whyA, t, ++seq);
				if (b)
				{
					Analyse(*b, f, t);
					const double fb = b->AutoFactor(FH, 0.8, whyB, t, seq);
					Assert::AreEqual(fa, fb, 1e-12, L"the same factor while the shots run");
					Assert::AreEqual(whyA, whyB);
				}
				t += 0.5;
				if (whyA == "waiting for the next cut or black") return t;
			}
		return -1.0;
	}

	// A frame ahead to the 10-bit monitor (plain sampler, codes 0..1023) and to the 12-bit one (CodedLumaSampler{4 * code, 4095}).
	void AheadBoth(Monitor& plain, Monitor& wide, uint64_t seq, const std::vector<double>& f)
	{
		const Monitor::LumaSampler read10 = [&f](int x, int y) { return Code10(f[static_cast<size_t>(y) * FW + x]); };
		plain.LookAheadFrame(seq, FW, FH, read10, 0, 0, FW, FH);
		SourceResolutionMonitor::CodedLumaSampler read12;
		read12.read = [&f](int x, int y) { return 4 * Code10(f[static_cast<size_t>(y) * FW + x]); };
		read12.codeMaximum = 4095;
		wide.LookAheadFrame(seq, FW, FH, read12, 0, 0, FW, FH);
	}

	// A flat near-black picture with a two-level texture of `amplitude` native codes (a hash of the position, so the sparse sample grid
	// of any step sees both levels).
	int Textured(int x, int y, int blackCode, int amplitude)
	{
		const uint32_t h = (static_cast<uint32_t>(x) * 73856093u) ^ (static_cast<uint32_t>(y) * 19349663u);
		return blackCode + (((h >> 5) & 1u) ? amplitude : 0);
	}

	// ---- Soak-detector fixes, section C (soak-detectors-spec.md C-T1 .. C-T6) -------------------------
	// After an era change (Discontinuity or SetFrameBound) the render side clears the look-ahead's event, so a cut that is already
	// queued is known again only if the queue is re-walked. The host order (LibplaceboVideoRenderer): Discontinuity / SetFrameBound
	// -> Frame -> AutoFactor(s) -> the ahead walk. FrameFrontForTest is Frame()'s frame-bound front part (nothing off frame-bound);
	// AutoFactor consumes the era's reset (autoReset) as the host's first call after the bump does.
	std::wstring Wide(const std::string& s) { return std::wstring(s.begin(), s.end()); }

	// A confident 2:1 reading published for `publishSeq` (held for it under frame-bound), then the host's Frame + AutoFactor at
	// `renderSeq`: auto wants the lower factor and waits for a cut, which arms the look-ahead. Returns AutoFactor's reason.
	std::string ArmWaitForCut(Monitor& m, uint64_t publishSeq, uint64_t renderSeq, double t, unsigned long long frames)
	{
		SourceResolutionMonitor::Snapshot s{};
		s.reading = true;
		s.nativeWidth = FW;
		s.nativeHeight = FH;
		s.declaredRatio = 0.5;
		s.confidence = 0.95;
		s.frames = frames;
		s.moments = 1;
		s.momentSpan = 0.10;
		m.InjectResultForTest(s, publishSeq);
		m.FrameFrontForTest(renderSeq, t);
		std::string why;
		m.AutoFactor(FH, 0.8, why, t, renderSeq);
		return why;
	}

	// One queued frame shown to the look-ahead (the 10-bit plain sampler).
	void Present(Monitor& m, uint64_t seq, const std::vector<double>& f)
	{
		const Monitor::LumaSampler read = [&f](int x, int y) { return Code10(f[static_cast<size_t>(y) * FW + x]); };
		m.LookAheadFrame(seq, FW, FH, read, 0, 0, FW, FH);
	}

	// Frames the look-ahead actually looked at (each passes the shared-U7 read once, shared or fallback): the judges' feed count.
	unsigned long long Visits(const Monitor& m)
	{
		const SourceResolutionMonitor::Snapshot s = m.Read();
		return s.u7SceneShared + s.u7SceneFallback;
	}

	// C-T1 / C-T2: era 1 finds the queued cut; the era changes; the host consumes the reset and re-arms; the SAME queue is
	// presented again and its cut must be found again.
	void CutSurvivesEraChange(bool viaFrameBound)
	{
		Monitor m;
		m.SetLatchFixes(false);
		const uint64_t render1 = 10, q1 = 16, q2 = 17;
		const std::vector<double> preCut = Upscaled(999, 0.35), atCut = Upscaled(1000, 0.75);
		const std::string why1 = ArmWaitForCut(m, render1, render1, 1.0, 10);
		Assert::IsTrue(why1.find("waiting") != std::string::npos, Wide("era 1: auto waits for a cut: " + why1).c_str());
		Present(m, q1, preCut);
		Present(m, q2, atCut);
		Assert::AreEqual<unsigned long long>(q2, m.Ahead().eventSequence, L"era 1 finds the queued cut");
		const uint32_t lead = 2;
		if (viaFrameBound)
			m.SetFrameBound(true, lead);
		else
		{
			m.Discontinuity("soak-detector resync");
			WaitDiscontinuity(m, "soak-detector resync");
		}
		const uint64_t render2 = render1 + 1;
		const uint64_t publish2 = viaFrameBound ? render2 - lead : render2;
		const std::string why2 = ArmWaitForCut(m, publish2, render2, 1.0 + 1.0 / 24.0, 20);
		Assert::IsTrue(why2.find("waiting") != std::string::npos, Wide("era 2: auto waits for a cut again: " + why2).c_str());
		Assert::AreEqual<unsigned long long>(0ull, m.Ahead().eventSequence, L"the host's reset cleared the era-1 event");
		const unsigned long long visitsBefore = Visits(m);
		Present(m, q1, preCut);
		Present(m, q2, atCut);
		Assert::AreEqual<unsigned long long>(q2, m.Ahead().eventSequence,
			L"the cut already queued is found again in the new era (no silent fall back to the reactive latch)");
		Assert::AreEqual<unsigned long long>(visitsBefore + 2, Visits(m), L"both queued frames were looked at again");
	}

	// C-T4 / C-T5: the HOST walk (SourceAheadWalk.h RunAheadWalk, the real MakeLookAheadSampler) over a real Monitor, on a packed
	// DV frame whose shared 12-bit decode is not held, so every look is the private tap12 read the compute-once report counts.
	struct RealImpl
	{
		FallbackStatus::Registry fallbacks;
		void SyncFallback(const FallbackCatalog::Decision& d) { FallbackCatalog::Sync(fallbacks, d); }
		FallbackCatalog::LookAheadFailures sourceAheadFailures = FallbackCatalog::SourceResolutionWorker();
		struct { struct { Monitor sourceMonitor; } sourceAnalysis; } vpv;
		template <class... A> static Prepared PrepareFrameAnalysis(A&&...)
		{
			Prepared p;
			p.source = *gPrepared;
			return p;
		}
	};

	// 1024 x 512 packed DV (r210 words): large enough for the look-ahead's real tile sampling loop.
	struct PackedDv
	{
		std::vector<uint8_t> bytes;
		VpvAnalysisLumaSource source{};
		// `base` + the (px * 17) texture under `mask`: the default is the full-range ramp; a level and a small mask give a textured
		// picture of a chosen mean (C-T7's pre-cut and cut frames).
		explicit PackedDv(uint32_t base = 0, uint32_t mask = 4095u)
		{
			bytes.assign(static_cast<size_t>(FW) * FH * 4, 0);
			for (size_t px = 0; px < static_cast<size_t>(FW) * FH; ++px)
			{
				const uint32_t code = static_cast<uint32_t>((base + ((px * 17u) & mask)) & 4095u);
				const uint32_t word = ((code >> 4) << 10) | (code & 15u);
				for (unsigned k = 0; k < 4; ++k) bytes[px * 4 + k] = static_cast<uint8_t>(word >> (24 - 8 * k));
			}
			source.format = Vpv::AnalysisLuma::kPackedDolbyVision422;
			source.encoding = VideoFrameEncoding::R210;
			source.width = FW;
			source.height = FH;
			source.rgbBitAlignment = 2;
			source.fullRangeYuv = false;
			source.data = bytes.data();
			source.dataBytes = bytes.size();
			source.rowBytes = static_cast<size_t>(FW) * 4;
		}
	};

	// One loop of the host walk: the selected queue `sequences`, oldest first.
	void WalkQueue(RealImpl& impl, VpvAnalysisLumaSource& source, const std::vector<uint64_t>& sequences)
	{
		struct PreparedScope
		{
			explicit PreparedScope(VpvAnalysisLumaSource* s) { gPrepared = s; }
			~PreparedScope() { gPrepared = nullptr; }
			PreparedScope(const PreparedScope&) = delete;
			PreparedScope& operator=(const PreparedScope&) = delete;
		} preparedScope(&source);
		std::vector<FakeQueued> frames(sequences.size());
		for (size_t i = 0; i < sequences.size(); ++i)
		{
			frames[i].state = std::make_shared<FakeState>();
			frames[i].state->displayMode = std::make_shared<FakeMode>();
			frames[i].sourceSequence = sequences[i];
		}
		SourceResolution::SourceAheadView<RealImpl, FakeQueued> view{ impl, frames };
		SourceResolution::RunAheadWalk(view);
	}

	// The private tap12 row of the look-ahead: its count, calls and duplicate frames.
	int TapRow(uint64_t& calls, uint64_t& dupFrames)
	{
		int rows = 0;
		calls = dupFrames = 0;
		for (const ComputeOnce::UnitRow& r : ComputeOnce::Global().Rows())
			if (r.unit == "analysis.tap12" && r.variant == "private:source-look-ahead samples")
			{
				++rows;
				calls = r.calls;
				dupFrames = r.dupFrames;
			}
		return rows;
	}

	// C-T7: the host walk over a queue whose frames differ (a cut inside the queue). RealImpl's monitor and walk; the prepared
	// source of each queued frame is picked by its index (carried in FakeQueued::analysis).
	std::vector<VpvAnalysisLumaSource*> gQueueSources;

	struct CutQueueImpl : RealImpl
	{
		template <class Fr, class St, class Cv, class An, class... R>
		static Prepared PrepareFrameAnalysis(const Fr&, const St&, const Cv&, const An& analysis, R&&...)
		{
			Prepared p;
			p.source = *gQueueSources.at(static_cast<size_t>(*analysis));
			return p;
		}
	};

	// One loop of the host walk over `queue` (sequence, its packed-DV source), oldest first.
	void WalkCutQueue(CutQueueImpl& impl, const std::vector<std::pair<uint64_t, VpvAnalysisLumaSource*>>& queue)
	{
		struct QueueScope
		{
			~QueueScope() { gQueueSources.clear(); }
		} queueScope;
		std::vector<FakeQueued> frames(queue.size());
		for (size_t i = 0; i < queue.size(); ++i)
		{
			gQueueSources.push_back(queue[i].second);
			frames[i].state = std::make_shared<FakeState>();
			frames[i].state->displayMode = std::make_shared<FakeMode>();
			frames[i].analysis = std::make_shared<int>(static_cast<int>(i));
			frames[i].sourceSequence = queue[i].first;
		}
		SourceResolution::SourceAheadView<CutQueueImpl, FakeQueued> view{ impl, frames };
		SourceResolution::RunAheadWalk(view);
	}

	// C-T7 body. The real host order: the look-ahead walk (LibplaceboVideoRenderer.cpp:26614) runs BEFORE the render's
	// AutoFactors (OnEntrance, :19919), so after an era change the queue is re-presented while the era's reset (autoReset) is still
	// pending. That walk must be skipped: the AutoFactor that follows clears what it found and re-opens the queue, so reading it
	// before would read 100 and 101 twice in the same era (blue 005b17eff: a duplicate tap12 read).
	void WalkBeforeAutoFactor(bool viaFrameBound)
	{
		ComputeOnceGuard guard;
		PackedDv preCut(800u, 255u), atCut(3000u, 255u);   // textured (not blank); mean jump ~0.54 of the range > Stage 8's cutLevel
		CutQueueImpl impl;
		Monitor& m = impl.vpv.sourceAnalysis.sourceMonitor;
		m.SetLatchFixes(false);
		const uint64_t render1 = 98, cutSeq = 101;
		const std::vector<std::pair<uint64_t, VpvAnalysisLumaSource*>> queue2 = { { 100u, &preCut.source }, { cutSeq, &atCut.source } };
		std::vector<std::pair<uint64_t, VpvAnalysisLumaSource*>> queue3 = queue2;
		queue3.push_back({ 102u, &atCut.source });
		const std::string why1 = ArmWaitForCut(m, render1, render1, 1.0, 10);
		Assert::IsTrue(why1.find("waiting") != std::string::npos, Wide("era 1: auto waits for a cut: " + why1).c_str());
		// 1. Era 1 walks the queue: the cut at 101 is found on the packed-DV private path.
		WalkCutQueue(impl, queue2);
		Assert::AreEqual<unsigned long long>(cutSeq, m.Ahead().eventSequence, L"era 1 finds the queued cut (the walk ran)");
		Assert::AreEqual<unsigned long long>(2ull, Visits(m), L"era 1 looked at 100 and 101");
		uint64_t calls = 0, dupFrames = 0;
		Assert::AreEqual(1, TapRow(calls, dupFrames), L"one private tap12 row: no shared 12-bit view is held");
		Assert::AreEqual<uint64_t>(2u, calls, L"era 1: one private read per frame");
		// 2. The era changes.
		const uint32_t lead = 2;
		if (viaFrameBound)
			m.SetFrameBound(true, lead);
		else
		{
			m.Discontinuity("soak-detector resync");
			WaitDiscontinuity(m, "soak-detector resync");
		}
		// 3. The host walk re-presents the queue BEFORE the render's AutoFactor: the reset is pending, nothing is read.
		WalkCutQueue(impl, queue2);
		Assert::AreEqual<unsigned long long>(2ull, Visits(m), L"the walk before AutoFactor is skipped while the era's reset is pending");
		Assert::AreEqual(1, TapRow(calls, dupFrames));
		Assert::AreEqual<uint64_t>(2u, calls, L"no private read before the reset is consumed");
		// 4. The render's AutoFactor consumes the reset (and re-arms: auto waits for a cut again).
		if (!viaFrameBound)
			WaitDiscontinuity(m, "soak-detector resync");
		const uint64_t render2 = render1 + 1;
		const uint64_t publish2 = viaFrameBound ? render2 - lead : render2;
		const std::string why2 = ArmWaitForCut(m, publish2, render2, 1.0 + 1.0 / 24.0, 20);
		Assert::IsTrue(why2.find("waiting") != std::string::npos, Wide("era 2: auto waits for a cut again: " + why2).c_str());
		Assert::AreEqual<unsigned long long>(0ull, m.Ahead().eventSequence, L"the host's reset cleared the era-1 event");
		// 5. The next walk reads 100, 101, 102 once each in the new era and finds the queued cut again.
		WalkCutQueue(impl, queue3);
		Assert::AreEqual<unsigned long long>(cutSeq, m.Ahead().eventSequence, L"the queued cut is found again after the reset");
		Assert::AreEqual<unsigned long long>(5ull, Visits(m), L"the judges were fed 100, 101, 102 in the new era");
		// Counted over the whole test (the guard resets the report at its start): era 1 reads 100, 101 = 2; the walk before
		// AutoFactor reads nothing = 0; the walk after reads 100, 101, 102 = 3. 2 + 0 + 3 = 5 (blue 005b17eff: 2 + 2 + 3 = 7).
		Assert::AreEqual(1, TapRow(calls, dupFrames), L"one private tap12 row (no variant split per era)");
		Assert::AreEqual<uint64_t>(5u, calls, L"each frame read once per era: 2 in era 1, 3 after the reset");
		Assert::AreEqual<uint64_t>(0u, dupFrames, L"no frame is read twice in the same era");
		// Negative control, same monitor and era: re-presenting 100 and 101 (no era change) reads nothing more.
		WalkCutQueue(impl, queue2);
		Assert::AreEqual(1, TapRow(calls, dupFrames));
		Assert::AreEqual<uint64_t>(5u, calls, L"control: within the era the re-presented queue is not read again");
		Assert::AreEqual<uint64_t>(0u, dupFrames, L"control: no duplicate");
		Assert::AreEqual<unsigned long long>(5ull, Visits(m), L"control: the judges were not fed again");
		Assert::AreEqual<unsigned long long>(cutSeq, m.Ahead().eventSequence, L"control: the found cut stands");
	}

	// ---- C-T8 (carry-over J2): the walk's skip while an era's reset is pending is bounded by its consumer ------------------------
	// The invariant under guard (the integrator's proof): LookAheadFrameCoded returns early while autoReset is pending; the render's
	// AutoFactors -> AutoFactor consumes it (frame-bound: Frame's BeginBoundFrame -> ReleaseHeldFor, carried to AutoFactor); the
	// host fills the ahead queue and walks it only while source_resolution is auto (sourceAutoActive), and the render that stores
	// that flag calls AutoFactors with no return in between. So the skip lasts until the next auto render and never longer.
	// The rig: C-T7's real Monitor, the real host walk (RunAheadWalk, MakeLookAheadSampler) and its textured packed-DV queue,
	// the queued cut C at 101. Per render the host order is walk -> AutoFactors (the worst case: the reset is raised before the
	// loop's walk); a render of the rig is ArmWaitForCut (Frame's frame-bound front + AutoFactor, a fresh 2:1 reading published).
	struct ResetBoundRig
	{
		static constexpr uint64_t kFirstRender = 98, kCut = 101;
		static constexpr uint32_t kLead = 2;   // C-T7b's frame-bound lead D
		PackedDv preCut{ 800u, 255u }, atCut{ 3000u, 255u };   // C-T7's pre-cut and cut frames
		CutQueueImpl impl;
		Monitor& m;
		const bool bound;
		std::vector<std::pair<uint64_t, VpvAnalysisLumaSource*>> queue;
		explicit ResetBoundRig(bool frameBound)
			: m(impl.vpv.sourceAnalysis.sourceMonitor), bound(frameBound)
		{
			m.SetLatchFixes(false);
			if (bound)
				m.SetFrameBound(true, kLead);
			queue = { { 100u, &preCut.source }, { kCut, &atCut.source }, { 102u, &atCut.source } };
		}
		ResetBoundRig(const ResetBoundRig&) = delete;
		ResetBoundRig& operator=(const ResetBoundRig&) = delete;

		// The `index`-th render (1-based): sequence kFirstRender + index - 1 at the fake display's 24 Hz, published for the frame the
		// monitor may see (render - D under frame-bound). The reading's frame count grows with the renders (10 per render, as C-T7).
		void AutoRender(uint64_t index, const wchar_t* what)
		{
			const uint64_t render = kFirstRender + index - 1;
			const double t = 1.0 + static_cast<double>(index - 1) / FakeMode().RefreshRateHz();
			const std::string why = ArmWaitForCut(m, bound ? render - kLead : render, render, t, 10ull * index);
			Assert::IsTrue(why.find("waiting") != std::string::npos, (std::wstring(what) + L": auto waits for a cut: " + Wide(why)).c_str());
		}

		// One loop's host walk over the selected queue (oldest first).
		void Walk() { WalkCutQueue(impl, queue); }
		unsigned long long Event() const { return m.Ahead().eventSequence; }
		unsigned long long Frames() const { return static_cast<unsigned long long>(queue.size()); }
	};

	// C-T8a body: the reset raised after era 1 found C suspends exactly one walk; the render's consumer ends it and the walk of
	// the following loop finds C again.
	void SkipBoundedToOneRender(bool frameBound)
	{
		ComputeOnceGuard guard;
		ResetBoundRig rig(frameBound);
		const unsigned long long n = rig.Frames();
		rig.AutoRender(1, L"era 1");
		rig.Walk();
		Assert::AreEqual<unsigned long long>(ResetBoundRig::kCut, rig.Event(), L"era 1 finds the queued cut");
		Assert::AreEqual<unsigned long long>(n, Visits(rig.m), L"era 1 looked at every queued frame once");
		rig.m.Discontinuity("C-T8 resync");
		// Render 2: its loop's walk comes before its AutoFactors: the reset is pending, the walk is skipped.
		rig.Walk();
		Assert::AreEqual<unsigned long long>(n, Visits(rig.m), L"the walk before the consumer looked at nothing");
		Assert::AreEqual<unsigned long long>(0ull, rig.Event(), L"the walk before the consumer found nothing");
		if (!frameBound)
			WaitDiscontinuity(rig.m, "C-T8 resync");
		rig.AutoRender(2, L"render 2 (the consumer)");
		Assert::AreEqual<unsigned long long>(0ull, rig.Event(), L"the consumer cleared the era-1 event");
		// Render 3: the first walk after the consumer runs and finds C: the skip lasted one render.
		rig.Walk();
		Assert::AreEqual<unsigned long long>(ResetBoundRig::kCut, rig.Event(), L"the first walk after the consumer finds the queued cut");
		Assert::AreEqual<unsigned long long>(2 * n, Visits(rig.m), L"the first walk after the consumer looked at every queued frame");
	}

	// ---- X3 (preflight fix): the Discontinuity race on the look-ahead's era -----------------------------------------------------
	// Discontinuity() runs on any thread: it clears the ahead event, bumps the epoch (SR-4: before the cause is published), then
	// stores autoReset. A walk in the window between the bump and the store sees the new epoch with autoReset still false.
	// Intended (after the fix): only the consumer (AutoFactor, directly or through Frame's BeginBoundFrame -> pendingBoundReset)
	// begins an ahead era, so a walk while autoReset is pending OR while the epoch moved but the reset is not yet consumed visits
	// nothing. The seam DiscontinuityWithWindowForTest runs exactly Discontinuity(cause) and calls the window just before the
	// autoReset store (after the epoch bump, discontinuityEpoch, the cause and discontinuityPending).
	// What the OLD reader (7f7640ac0: autoReset read first, then `aheadSeenEpoch != curEpoch` -> BeginAheadEra) does in the window:
	// autoReset is false (the previous consumer exchanged it), the epoch moved, so the walk BEGINS THE ERA ITSELF and reads the whole
	// queue: n private tap12 reads noted in the new era E, Visits + n, LookAheadEra() == E, and it re-finds C (eventSequence C,
	// which the Discontinuity had just cleared). Then autoReset is stored; the render's AutoFactor BeginAheadEra()s AGAIN with the
	// same epoch E (clears the event and aheadLastSequence), so the next walk re-reads the queue a second time in ONE era: every
	// frame's cell gets its second call in era E -> dupFrames n (one duplicate per queued frame), calls 3n instead of 2n.
	// The counts of the walk's world at one moment.
	struct EraCounts
	{
		unsigned long long visits = 0, event = 0;
		uint64_t calls = 0, dupFrames = 0, era = 0;
		int rows = 0;
	};

	EraCounts CountsOf(const ResetBoundRig& rig)
	{
		EraCounts c;
		c.visits = Visits(rig.m);
		c.event = rig.Event();
		c.rows = TapRow(c.calls, c.dupFrames);
		c.era = rig.m.LookAheadEra();
		return c;
	}

	// What one era change did, relative to the counts before it: inside the window (or, for the control, right after the plain
	// Discontinuity: the same pre-consumer walk C-T8a guards), after the consumer's render, and after the next walk.
	struct EraPassDelta
	{
		int windowWalks = 0;
		unsigned long long windowVisits = 0, windowEvent = 0, afterEvent = 0, rewalkVisits = 0, rewalkEvent = 0;
		uint64_t windowCalls = 0, windowEra = 0, afterEra = 0, rewalkCalls = 0, rewalkDupFrames = 0;
	};

	// One era change by Discontinuity (`throughSeam`: the walk runs inside the race window; else after the plain call), then the
	// render `renderIndex` (the consumer), then one walk. Each bar is derived from the counts before the pass: nothing in the window,
	// the era moved by exactly one Discontinuity (+1) at the consumer, and the next walk reads each queued frame once and finds C.
	EraPassDelta ReWalkAfterDiscontinuity(ResetBoundRig& rig, uint64_t renderIndex, bool throughSeam)
	{
		const unsigned long long n = rig.Frames();
		const EraCounts before = CountsOf(rig);
		Assert::AreEqual(1, before.rows, L"one private tap12 row before the pass (era 1 read the queue privately)");
		EraPassDelta d;
		EraCounts window;
		const std::function<void()> walkNow = [&] {
			++d.windowWalks;
			rig.Walk();
			window = CountsOf(rig);
		};
		const char* const cause = throughSeam ? "X3 resync, walk in the window" : "X3 resync, control";
		if (throughSeam)
			rig.m.DiscontinuityWithWindowForTest(cause, walkNow);
		else
		{
			rig.m.Discontinuity(cause);
			walkNow();
		}
		d.windowVisits = window.visits - before.visits;
		d.windowCalls = window.calls - before.calls;
		d.windowEra = window.era - before.era;
		d.windowEvent = window.event;
		Assert::AreEqual(1, d.windowWalks, L"the window ran once (the seam calls it exactly once)");
		Assert::AreEqual<unsigned long long>(0ull, d.windowVisits, L"the walk before the consumer looked at no frame");
		Assert::AreEqual<uint64_t>(0u, d.windowCalls, L"the walk before the consumer made no private tap12 read");
		Assert::AreEqual<uint64_t>(0u, d.windowEra, L"the walk before the consumer did not begin an ahead era");
		Assert::AreEqual<unsigned long long>(0ull, d.windowEvent,
			L"the Discontinuity cleared the era-1 event before the bump, and the walk before the consumer found nothing");
		if (!rig.bound)
			WaitDiscontinuity(rig.m, cause);
		rig.AutoRender(renderIndex, L"the consumer");
		const EraCounts after = CountsOf(rig);
		d.afterEra = after.era - before.era;
		d.afterEvent = after.event;
		Assert::AreEqual<uint64_t>(1u, d.afterEra, L"the consumer began the era of the one Discontinuity (epoch + 1)");
		Assert::AreEqual<unsigned long long>(0ull, d.afterEvent, L"the consumer cleared the event");
		rig.Walk();
		const EraCounts rewalk = CountsOf(rig);
		d.rewalkVisits = rewalk.visits - before.visits;
		d.rewalkCalls = rewalk.calls - before.calls;
		d.rewalkDupFrames = rewalk.dupFrames - before.dupFrames;
		d.rewalkEvent = rewalk.event;
		Assert::AreEqual(1, rewalk.rows, L"one private tap12 row (no variant split per era)");
		Assert::AreEqual<unsigned long long>(ResetBoundRig::kCut, d.rewalkEvent, L"the walk after the consumer finds the queued cut");
		Assert::AreEqual<unsigned long long>(n, d.rewalkVisits, L"the pass looked at each queued frame exactly once");
		Assert::AreEqual<uint64_t>(n, d.rewalkCalls, L"the pass made exactly one re-walk: one private read per queued frame");
		Assert::AreEqual<uint64_t>(0u, d.rewalkDupFrames, L"no frame read twice in one era (old reader: one duplicate per frame)");
		return d;
	}

	// X3 body: era 1, the seam pass (a), then the plain-Discontinuity control pass (b) on the SAME monitor; the two passes must
	// count the same (the seam adds no behaviour; the walk in the window behaves as the pre-consumer walk after the store).
	void WalkInTheDiscontinuityWindow(bool frameBound)
	{
		ComputeOnceGuard guard;
		ResetBoundRig rig(frameBound);
		const unsigned long long n = rig.Frames();
		rig.AutoRender(1, L"era 1");
		rig.Walk();
		const EraCounts era1 = CountsOf(rig);
		Assert::AreEqual<unsigned long long>(ResetBoundRig::kCut, era1.event, L"era 1 finds the queued cut");
		Assert::AreEqual<unsigned long long>(n, era1.visits, L"era 1 looked at every queued frame once");
		Assert::AreEqual(1, era1.rows, L"one private tap12 row: no shared 12-bit view is held");
		Assert::AreEqual<uint64_t>(n, era1.calls, L"era 1: one private read per queued frame");
		Assert::AreEqual<uint64_t>(0u, era1.dupFrames);
		// (a) The walk inside the race window.
		const EraPassDelta seam = ReWalkAfterDiscontinuity(rig, 2, true);
		const EraCounts afterSeam = CountsOf(rig);
		Assert::AreEqual<uint64_t>(n + n, afterSeam.calls, L"(a) calls == era-1 walk + exactly one re-walk (old reader: 3n)");
		Assert::AreEqual<uint64_t>(0u, afterSeam.dupFrames, L"(a) no duplicate (old reader: n, one per queued frame)");
		// (b) Control, the same monitor: a plain Discontinuity, then the same sequence.
		const EraPassDelta plain = ReWalkAfterDiscontinuity(rig, 3, false);
		Assert::AreEqual(plain.windowWalks, seam.windowWalks, L"control: the same number of pre-consumer walks");
		Assert::AreEqual<unsigned long long>(plain.windowVisits, seam.windowVisits, L"control: the same visits before the consumer");
		Assert::AreEqual<uint64_t>(plain.windowCalls, seam.windowCalls, L"control: the same private reads before the consumer");
		Assert::AreEqual<uint64_t>(plain.windowEra, seam.windowEra, L"control: the same era before the consumer");
		Assert::AreEqual<unsigned long long>(plain.windowEvent, seam.windowEvent, L"control: the same event before the consumer");
		Assert::AreEqual<uint64_t>(plain.afterEra, seam.afterEra, L"control: the consumer moves the era the same");
		Assert::AreEqual<unsigned long long>(plain.afterEvent, seam.afterEvent, L"control: the consumer clears the event the same");
		Assert::AreEqual<unsigned long long>(plain.rewalkVisits, seam.rewalkVisits, L"control: the same re-walk visits");
		Assert::AreEqual<uint64_t>(plain.rewalkCalls, seam.rewalkCalls, L"control: the same re-walk reads");
		Assert::AreEqual<uint64_t>(plain.rewalkDupFrames, seam.rewalkDupFrames, L"control: the same duplicates (none)");
		Assert::AreEqual<unsigned long long>(plain.rewalkEvent, seam.rewalkEvent, L"control: the same cut found");
		Assert::AreEqual<uint64_t>(3 * n, CountsOf(rig).calls, L"control: three eras, each read the queue once");
	}

	// C-T8d (structural, see the test): the text of a repository file, the root taken from this file's own path.
	std::string RepositoryText(const std::string& relative)
	{
		std::string root = __FILE__;
		std::replace(root.begin(), root.end(), '/', '\\');
		const size_t at = root.rfind("\\src\\VP-V\\modules\\");
		if (at == std::string::npos)
			return std::string();
		root.resize(at);
		std::ifstream in(root + relative, std::ios::binary);
		return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
	}

	// The brace block that follows `from` (its first '{', matched): [open, close]. False when there is none.
	bool BlockAfter(const std::string& text, size_t from, size_t& open, size_t& close)
	{
		open = from == std::string::npos ? std::string::npos : text.find('{', from);
		if (open == std::string::npos)
			return false;
		int depth = 0;
		for (size_t i = open; i < text.size(); ++i)
		{
			if (text[i] == '{')
				++depth;
			else if (text[i] == '}' && --depth == 0)
			{
				close = i;
				return true;
			}
		}
		return false;
	}

	TEST_CLASS(LookAheadAt4095Tests)
	{
	public:
		// W8: the look-ahead fed a picture at 12 bits (code = 4 x the 10-bit code, CodedLumaSampler 4095) decides what it decides on the
		// 10-bit read: engaged at an agreeing cut, cancelled at a disagreeing one. The two monitors run in lockstep over the same
		// frames. The 12-bit normalisation (4c / 4095) is not bit-equal to c / 1023, so the discrete decisions must be equal and the
		// scalar ratio close; the 10-bit monitor shows the fixture's known outcomes, so the comparison is not between two idle monitors.
		TEST_METHOD(LookAheadAt4095MatchesTenBitDecisions)
		{
			for (int scenario = 1; scenario <= 2; ++scenario)
			{
				Monitor plain, wide;
				plain.SetLatchFixes(false);
				wide.SetLatchFixes(false);
				uint64_t seq = 0;
				const double t = UntilWaiting(plain, &wide, seq);
				Assert::IsTrue(t > 0.0, L"auto reached waiting");
				if (scenario == 1)
				{
					AheadBoth(plain, wide, seq + 1, Upscaled(999, 0.35));
					AheadBoth(plain, wide, seq + 2, Upscaled(1000, 0.75));
				}
				else
				{
					AheadBoth(plain, wide, seq + 1, Upscaled(1999, 0.35));
					AheadBoth(plain, wide, seq + 2, Native(2000, 0.75));
				}
				Assert::IsTrue(WaitReady(plain), L"the 10-bit monitor analysed the frame ahead");
				Assert::IsTrue(WaitReady(wide), L"the 12-bit monitor analysed the frame ahead");
				const Monitor::AheadState a = plain.Ahead(), b = wide.Ahead();
				Assert::AreEqual<unsigned long long>(a.eventSequence, b.eventSequence, L"the same event frame");
				Assert::AreEqual<unsigned long long>(a.targetSequence, b.targetSequence, L"the same analysed frame");
				Assert::AreEqual(a.ready, b.ready);
				Assert::AreEqual(a.informative, b.informative, L"the same spectra decision");
				Assert::IsTrue(std::fabs(a.ratio - b.ratio) < 0.02, L"the same measured ratio to within the normalisation difference");
				std::string whyPlain, whyWide;
				Assert::AreEqual(1.0, plain.AutoFactor(FH, 0.8, whyPlain, t, seq + 1), 1e-9, L"not before the cut frame");
				Assert::AreEqual(1.0, wide.AutoFactor(FH, 0.8, whyWide, t, seq + 1), 1e-9);
				const double fPlain = plain.AutoFactor(FH, 0.8, whyPlain, t + 0.04, seq + 2);
				const double fWide = wide.AutoFactor(FH, 0.8, whyWide, t + 0.04, seq + 2);
				Assert::AreEqual(fPlain, fWide, 1e-12, L"the same decision at the cut frame");
				Assert::AreEqual(whyPlain, whyWide, L"the same reason");
				const Monitor::AheadState a2 = plain.Ahead(), b2 = wide.Ahead();
				Assert::AreEqual<unsigned long long>(a2.verified, b2.verified);
				Assert::AreEqual<unsigned long long>(a2.cancelled, b2.cancelled);
				if (scenario == 1)
				{
					Assert::AreEqual(0.5, fPlain, 1e-9, L"engaged on the cut frame");
					Assert::AreEqual<unsigned long long>(1ull, a2.verified);
				}
				else
				{
					Assert::AreEqual(1.0, fPlain, 1e-9, L"stays native");
					Assert::AreEqual<unsigned long long>(1ull, a2.cancelled);
				}
			}
		}

		// W8: the blank threshold is an axis-level fraction (3 / kAxisMax), whatever the sampler's code range. A flat near-black frame
		// whose texture is ONE native code (a quarter of an axis code at 12 bits, one axis code at 10) is blank at both depths, so the
		// look-ahead flags it as an event; a texture of 16 axis codes is not blank at either (the control: the threshold still bites).
		TEST_METHOD(OneNativeCodeTextureDoesNotChangeBlank)
		{
			struct Case { bool wide; int amplitude; bool blank; const wchar_t* name; };
			const Case cases[] = {
				{ true, 1, true, L"12-bit, one native code" },
				{ false, 1, true, L"10-bit, one native code" },
				{ true, 16, true, L"12-bit, four axis codes (spread about 2 axis codes) is still blank" },
				{ true, 64, false, L"12-bit, sixteen axis codes" },
				{ false, 16, false, L"10-bit, sixteen axis codes" },
			};
			for (const Case& c : cases)
			{
				Monitor m;
				m.SetLatchFixes(false);
				uint64_t seq = 0;
				Assert::IsTrue(UntilWaiting(m, nullptr, seq) > 0.0, c.name);
				const int black = c.wide ? 256 : 64;
				const int amplitude = c.amplitude;
				if (c.wide)
				{
					SourceResolutionMonitor::CodedLumaSampler s;
					s.read = [black, amplitude](int x, int y) { return Textured(x, y, black, amplitude); };
					s.codeMaximum = 4095;
					m.LookAheadFrame(seq + 1, FW, FH, s, 0, 0, FW, FH);
				}
				else
				{
					const Monitor::LumaSampler s = [black, amplitude](int x, int y) { return Textured(x, y, black, amplitude); };
					m.LookAheadFrame(seq + 1, FW, FH, s, 0, 0, FW, FH);
				}
				Assert::AreEqual<unsigned long long>(c.blank ? seq + 1 : 0ull, m.Ahead().eventSequence, c.name);
			}
		}

		// W8 (share): after a Host Process at S, the walk's lookup finds the frame's kept 12-bit decode and its luma is the view the
		// tap delivered; the walk reads that decode (the ramp's known pixel codes) and notes no private row of its own.
		TEST_METHOD(WalkReadsTheSharedDecodeAfterProcess)
		{
			struct PlanePoolScope
			{
				~PlanePoolScope() { VpFrameAnalysis::ReleasePlanePool(); }
			} poolScope;
			struct HostConfigScope
			{
				VpFrameAnalysis::Host& host;
				explicit HostConfigScope(VpFrameAnalysis::Host& h) : host(h) {}
				~HostConfigScope() { host.Configure(false); }
			};

			ComputeOnceGuard guard;
			const uint64_t S = 3000000000ull;
			Ramp ramp;
			SourceFrameView delivered;
			bool got = false;
			std::vector<uint16_t> deliveredLuma;
			FakeImpl impl;
			VpFrameAnalysis::Host host;
			HostConfigScope hostScope(host);
			TapScope tapScope(&impl, [&](const SourceFrameView& v) {
				got = true;
				delivered = v;
				for (uint32_t y = 0; y < v.height; ++y)
					for (uint32_t x = 0; x < v.width; ++x)
						deliveredLuma.push_back(v.luma[static_cast<size_t>(y) * v.strideSamples + x]);
			});
			host.Owner(&impl).Configure(true, false, false);
			host.Worker().Stop();
			VpvAnalysisLumaSource source = ramp.source;
			VpFrameAnalysis::Host::AttachIfEnabled(source);
			host.OnArrival(S, source, FrameAnalysis::Rect{}, 0, false);
			host.Worker().Drain();
			tapScope.Release();
			Assert::IsTrue(got, L"the tap delivered the frame");
			Assert::AreEqual<int>(4, delivered.msbShift);

			SourceFrameView shared;
			Assert::IsFalse(VpFrameAnalysis::FindSharedViewOf12(S, source, shared, nullptr),
				L"negative control: host-owned shared decode is isolated from unowned (nullptr) lookup");
			const bool found = VpFrameAnalysis::FindSharedViewOf12(S, source, shared, &impl);
			bool sameLuma = found && shared.width == delivered.width && shared.height == delivered.height;
			for (uint32_t y = 0; sameLuma && y < shared.height; ++y)
				for (uint32_t x = 0; sameLuma && x < shared.width; ++x)
					sameLuma = shared.luma[static_cast<size_t>(y) * shared.strideSamples + x] == deliveredLuma[static_cast<size_t>(y) * shared.width + x];
			Assert::IsFalse(VpFrameAnalysis::FindSharedViewOf12(S + 1, source, delivered, &impl), L"another frame is not the kept one");

			Seen seen;
			impl.vpv.sourceAnalysis.sourceMonitor.seen = &seen;
			Walk(impl, source, S);
			uint32_t frames = 0;
			uint64_t calls = 0;
			const int privateRows = PrivateAheadRows(frames, calls);

			Assert::IsTrue(found, L"FindSharedViewOf12 finds the frame Process kept");
			Assert::IsTrue(sameLuma, L"the kept decode is the delivered view");
			Assert::AreEqual<size_t>(1, seen.sequences.size(), L"the walk looked at the frame once");
			Assert::AreEqual<uint64_t>(S, seen.sequences[0]);
			Assert::AreEqual<uint32_t>(4095u, seen.codeMaximums[0], L"a DV frame is read at the 12-bit range");
			const int expected[5] = { 0, 1, 64, 63, 4095 };   // pixel (x, y) carries code y * 64 + x
			for (int i = 0; i < 5; ++i)
				Assert::AreEqual(expected[i], seen.samples[static_cast<size_t>(i)], L"the walk reads the 12-bit code");
			Assert::AreEqual(0, privateRows, L"no private decode of its own while the shared one is held");
		}

		// W8 (no share): without a Process the walk reads its own samples through the same law, and notes ONE private row for the frame,
		// once per visit (not per sample): visiting the frame twice is two calls of one frame.
		TEST_METHOD(WalkWithoutProcessNotesOneOwnSampleRowPerVisit)
		{
			ComputeOnceGuard guard;
			const uint64_t S = 3100000000ull;
			Ramp ramp;
			VpvAnalysisLumaSource source = ramp.source;
			SourceFrameView none;
			Assert::IsFalse(VpFrameAnalysis::FindSharedViewOf12(S, source, none), L"nothing kept for this frame");
			FakeImpl impl;
			Seen seen;
			impl.vpv.sourceAnalysis.sourceMonitor.seen = &seen;
			Walk(impl, source, S);
			Walk(impl, source, S);
			uint32_t frames = 0;
			uint64_t calls = 0;
			const int rows = PrivateAheadRows(frames, calls);
			Assert::AreEqual(1, rows, L"one private row");
			Assert::AreEqual<uint32_t>(1u, frames, L"for one frame");
			Assert::AreEqual<uint64_t>(2u, calls, L"counted once per visit, not once per sample (five samples a visit)");
			Assert::AreEqual<size_t>(2, seen.sequences.size());
			const int expected[5] = { 0, 1, 64, 63, 4095 };
			for (size_t visit = 0; visit < 2; ++visit)
			{
				Assert::AreEqual<uint32_t>(4095u, seen.codeMaximums[visit]);
				for (int i = 0; i < 5; ++i)
					Assert::AreEqual(expected[i], seen.samples[visit * 5 + static_cast<size_t>(i)], L"its own samples carry the same 12-bit codes");
			}
			Assert::AreEqual(0, seen.plainCalls);
		}

		// C-T6: 274fecd4a's MidStreamEpochBumpDoesNotReWalkAlreadyVisitedPackedDvSequence asserted the defect (100 and 101 not
		// re-sampled after the era bump) with two separate monitors as its control; it is replaced by C-T5 below, which asserts
		// the re-walk, counts it, and keeps the duplicate bar with a control on the SAME monitor and era.

		// C-T1 (RED on c9a7edae8: aheadWalkedRecent drops the re-walk, eventSequence stays 0 after the Discontinuity).
		TEST_METHOD(SoakDetC1QueuedCutSurvivesADiscontinuity)
		{
			CutSurvivesEraChange(false);
		}

		// C-T2 (RED on c9a7edae8): the same with SetFrameBound(true, lead), which also clears the render-side event.
		TEST_METHOD(SoakDetC2QueuedCutSurvivesAFrameBoundChange)
		{
			CutSurvivesEraChange(true);
		}

		// C-T3 (RED on c9a7edae8: a backward restart of fewer than 64 frames is dropped by the ring): era 1 walks 37..100, then a
		// Discontinuity and a sequence restart at 40 with new content cut at 45.
		TEST_METHOD(SoakDetC3BackwardRestartUnder64FramesFindsTheNewCut)
		{
			Monitor m;
			m.SetLatchFixes(false);
			const std::vector<double> era1 = Upscaled(701, 0.40);
			for (uint64_t s = 37; s <= 100; ++s)
				Present(m, s, era1);
			Assert::AreEqual<unsigned long long>(64ull, Visits(m), L"era 1 looked at 37..100");
			m.Discontinuity("soak-detector restart");
			WaitDiscontinuity(m, "soak-detector restart");
			const std::string why = ArmWaitForCut(m, 39, 39, 2.0, 10);
			Assert::IsTrue(why.find("waiting") != std::string::npos, Wide("auto waits for a cut after the restart: " + why).c_str());
			const std::vector<double> preCut = Upscaled(999, 0.35), atCut = Upscaled(1000, 0.75);
			for (uint64_t s = 40; s < 45; ++s)
				Present(m, s, preCut);
			Present(m, 45, atCut);
			Assert::AreEqual<unsigned long long>(45ull, m.Ahead().eventSequence, L"the restarted stream's cut at 45 is found");
			Assert::AreEqual<unsigned long long>(70ull, Visits(m), L"the restarted frames 40..45 were looked at");
		}

		// C-T4 control (green before and after): within one era the host walk re-presents the queue every loop; the SAME monitor
		// looks at each frame once (the aheadLastSequence guard), one private tap12 read per frame, no duplicate.
		TEST_METHOD(SoakDetC4WithinAnEraTheQueueIsLookedAtOnce)
		{
			ComputeOnceGuard guard;
			PackedDv dv;
			RealImpl impl;
			const Monitor& m = impl.vpv.sourceAnalysis.sourceMonitor;
			WalkQueue(impl, dv.source, { 100u, 101u });
			WalkQueue(impl, dv.source, { 100u, 101u });
			uint32_t frames = 0;
			uint64_t calls = 0, dupFrames = 0;
			Assert::AreEqual(1, PrivateAheadRows(frames, calls), L"one private tap12 row");
			Assert::AreEqual<uint32_t>(2u, frames);
			Assert::AreEqual(1, TapRow(calls, dupFrames));
			Assert::AreEqual<uint64_t>(2u, calls, L"each frame read once in the era");
			Assert::AreEqual<uint64_t>(0u, dupFrames);
			Assert::AreEqual<unsigned long long>(2ull, Visits(m), L"the judges were fed once per frame");
		}

		// C-T5 (RED on c9a7edae8: the ring skips 100 and 101 after the Discontinuity, calls == 3). After the era reset the host
		// walk re-reads 100 and 101 (a recompute after invalidation: no duplicate) and reads 102; the re-walk is counted on the SRM
		// status line. Control on the SAME monitor and era: re-reading 102 (aheadLastSequence set back through the test seam) is a
		// real duplicate.
		TEST_METHOD(SoakDetC5ReWalkAfterAResetIsCountedAndIsNotADuplicate)
		{
			ComputeOnceGuard guard;
			PackedDv dv;
			RealImpl impl;
			Monitor& m = impl.vpv.sourceAnalysis.sourceMonitor;
			WalkQueue(impl, dv.source, { 100u, 101u });
			m.Discontinuity("soak-detector resync");
			std::string why;
			m.AutoFactor(FH, 0.8, why, 1.0, 99);   // the host's first call after the bump consumes the era's reset
			WalkQueue(impl, dv.source, { 100u, 101u, 102u });
			uint64_t calls = 0, dupFrames = 0;
			Assert::AreEqual(1, TapRow(calls, dupFrames), L"one private tap12 row (no variant split per era)");
			Assert::AreEqual<uint64_t>(5u, calls, L"100 and 101 re-read in the new era, 102 read once");
			Assert::AreEqual<uint64_t>(0u, dupFrames, L"a re-read after the era reset is not a duplicate");
			Assert::AreEqual<unsigned long long>(5ull, Visits(m), L"the judges were fed the re-walked frames");
			const std::string status = SourceResolutionMonitor::Describe(m.Read(), 1.0, false);
			const size_t at = status.find("look-ahead re-walk after reset: 2 frames");
			Assert::IsTrue(at != std::string::npos, Wide("the re-walk is visible on the status line: " + status).c_str());
			Assert::IsTrue(status.find("soak-detector resync", at) != std::string::npos, Wide("with its last cause: " + status).c_str());
			m.SetAheadForTest(m.Ahead(), 101u);
			WalkQueue(impl, dv.source, { 102u });
			Assert::AreEqual(1, TapRow(calls, dupFrames));
			Assert::AreEqual<uint64_t>(6u, calls, L"control: the second read of 102 happened");
			Assert::AreEqual<uint64_t>(1u, dupFrames, L"control: a second read of 102 in the same era is a duplicate");
		}

		// C-T7 (RED on blue 005b17eff: the walk before AutoFactor reads 100 and 101, AutoFactor re-opens the queue and they are read
		// again in the same era: calls 7, dupFrames 2). Host order: Discontinuity -> walk -> AutoFactor -> walk.
		TEST_METHOD(SoakDetC7WalkBeforeAutoFactorAfterADiscontinuity)
		{
			WalkBeforeAutoFactor(false);
		}

		// C-T7b (RED on blue 005b17eff): the same with SetFrameBound(true, lead) as the era change.
		TEST_METHOD(SoakDetC7bWalkBeforeAutoFactorAfterAFrameBoundChange)
		{
			WalkBeforeAutoFactor(true);
		}

		// C-T8a (guard; carry-over J2): auto, Discontinuity after era 1 found the queued cut C: the next render's walk is skipped,
		// its AutoFactor consumes the reset, and the walk of the following render finds C (the skip is bounded to one render).
		// Catches: the walk skip never cleared (AutoFactor not consuming autoReset, or the skip keyed to anything the consumer
		// does not end): the third walk finds nothing; and no skip at all (the walk before the consumer reads the queue).
		TEST_METHOD(SoakDetC8aWalkSkipAfterADiscontinuityEndsAtTheNextAutoRender)
		{
			SkipBoundedToOneRender(false);
		}

		// C-T8a, frame-bound (SetFrameBound(true, D) from the start, the Discontinuity mid-stream): the consumer is the render's
		// Frame front (BeginBoundFrame -> ReleaseHeldFor, carried to AutoFactor). Catches: a frame-bound render that leaves
		// autoReset set (a consumer short-circuited under frame-bound): the walk after the render stays skipped.
		TEST_METHOD(SoakDetC8aFrameBoundWalkSkipAfterADiscontinuityEndsAtTheNextAutoRender)
		{
			SkipBoundedToOneRender(true);
		}

		// C-T8b (guard): auto -> non-auto -> auto. In non-auto the host neither walks nor calls AutoFactors (sourceAutoActive is
		// false: no queue, and EntrancePlanner calls AutoFactors only for "auto"); a Discontinuity inside that stretch stays
		// pending across the non-auto renders. Back in auto, the first render's AutoFactors consumes it and the first walk after it
		// finds C. Catches: a reset raised while non-auto never consumed on the return to auto (AutoFactor not consuming autoReset,
		// the walk skipped forever), and an era change lost while nobody walks (the return to auto walks the era-1 high-water mark:
		// 100..102 not looked at again, C not found).
		TEST_METHOD(SoakDetC8bResetRaisedWhileNonAutoIsConsumedByTheFirstAutoRender)
		{
			ComputeOnceGuard guard;
			ResetBoundRig rig(false);
			const unsigned long long n = rig.Frames();
			rig.m.SetSelection("auto");
			rig.AutoRender(1, L"era 1");
			rig.Walk();
			Assert::AreEqual<unsigned long long>(ResetBoundRig::kCut, rig.Event(), L"era 1 finds the queued cut");
			// Non-auto renders 2 .. 1 + kNonAuto: the host calls SetSelection per render and nothing else on the monitor. Two renders
			// are the least that put one non-consuming render after the Discontinuity (raised in the first of them).
			const uint64_t kNonAuto = 2;
			for (uint64_t k = 0; k < kNonAuto; ++k)
			{
				rig.m.SetSelection("native");
				if (k == 0)
					rig.m.Discontinuity("C-T8 resync while native");
			}
			Assert::AreEqual<unsigned long long>(0ull, rig.Event(), L"the Discontinuity cleared the era-1 event");
			Assert::AreEqual<unsigned long long>(n, Visits(rig.m), L"non-auto: nothing was walked");
			// Back to auto: render 2 + kNonAuto. Its AutoFactors consumes the reset (and re-arms), then the loop's walk finds C.
			rig.m.SetSelection("auto");
			WaitDiscontinuity(rig.m, "C-T8 resync while native");
			rig.AutoRender(2 + kNonAuto, L"first auto render");
			Assert::AreEqual<unsigned long long>(0ull, rig.Event(), L"the consumer cleared the era-1 event");
			rig.Walk();
			Assert::AreEqual<unsigned long long>(ResetBoundRig::kCut, rig.Event(), L"the first walk after the first auto AutoFactor finds C");
			Assert::AreEqual<unsigned long long>(2 * n, Visits(rig.m), L"the queue was looked at again in the new era");
		}

		// C-T8c (negative control, the SAME monitor): after a Discontinuity with no consumer, repeated walks look at nothing and
		// find nothing although the wait is still armed from era 1 (a walk that ran would find C); then the consumer arrives and the
		// next walk finds C. Two walks are the least that tell a skip held until the consumer from one that ends by itself.
		// Catches: no skip (the walks read the queue and find C), a one-shot skip or a walk that consumes autoReset itself (the
		// second walk finds C), and a skip not tied to the consumer (the walk after it still finds nothing).
		TEST_METHOD(SoakDetC8cWithoutAConsumerTheWalkStaysSkipped)
		{
			ComputeOnceGuard guard;
			ResetBoundRig rig(false);
			const unsigned long long n = rig.Frames();
			rig.AutoRender(1, L"era 1");
			rig.Walk();
			Assert::AreEqual<unsigned long long>(ResetBoundRig::kCut, rig.Event(), L"era 1 finds the queued cut");
			rig.m.Discontinuity("C-T8 resync, no consumer");
			const int kWalks = 2;
			for (int k = 0; k < kWalks; ++k)
			{
				rig.Walk();
				Assert::AreEqual<unsigned long long>(0ull, rig.Event(), L"no consumer: the walk found nothing");
				Assert::AreEqual<unsigned long long>(n, Visits(rig.m), L"no consumer: the walk looked at nothing");
			}
			WaitDiscontinuity(rig.m, "C-T8 resync, no consumer");
			rig.AutoRender(2, L"the consumer");
			rig.Walk();
			Assert::AreEqual<unsigned long long>(ResetBoundRig::kCut, rig.Event(), L"control: after the consumer the same queue's cut is found");
			Assert::AreEqual<unsigned long long>(2 * n, Visits(rig.m), L"control: after the consumer the queue is looked at");
		}

		// C-T8d (structural guard; a behavioural CPU test is not possible: CollectPreviewAhead and RunPreviewAheadWalks take the
		// real LibplaceboVideoRenderer and its VpvHostStore state, which no CPU test constructs). The host side of the proof: the
		// ahead queue is filled only inside CollectPreviewAhead's sourceAutoActive block; the walk runs only on a non-empty queue
		// that the same block releases each loop; the render stores sourceAutoActive from source_resolution == "auto" and, with no
		// return in between, calls AutoFactors inside the "auto" branch. Catches: the host walking in non-auto (the gate removed
		// or a fill outside it), a walked queue kept across loops, AutoFactors outside the auto branch or a return before it.
		BEGIN_TEST_METHOD_ATTRIBUTE(SoakDetC8dNonAutoSelectionFeedsTheWalkNothing)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SoakDetC8dNonAutoSelectionFeedsTheWalkNothing)
		{
			const size_t npos = std::string::npos;
			const std::string host = RepositoryText("\\src\\VP-V\\host\\LvrHostIngressAndQueue.cpp");
			Assert::IsFalse(host.empty(), L"LvrHostIngressAndQueue.cpp read");
			// AUDIT-3-8-A §5 granted: CollectPreviewAhead & CollectPreviewAheadForArrival are thin wrappers holding
			// only the Original gate and the call to CollectPreviewAheadImpl; check the same contract on Impl.
			for (const char* wrapperSig : { "void VpvHostAccess::CollectPreviewAhead(", "void VpvHostAccess::CollectPreviewAheadForArrival(" })
			{
				const size_t wPos = host.find(wrapperSig);
				size_t wO = 0, wC = 0;
				Assert::IsTrue(wPos != npos && BlockAfter(host, wPos, wO, wC), L"CollectPreviewAhead wrapper exists");
				const std::string wBody = host.substr(wO, wC - wO + 1);
				Assert::IsTrue(wBody.find("OriginalPathwayOf(r)") != npos && wBody.find("CollectPreviewAheadImpl(r,") != npos,
					L"wrapper holds only the Original gate and CollectPreviewAheadImpl call");
				Assert::IsTrue(wBody.find("m_sourceAheadFrames") == npos,
					L"wrapper must not touch m_sourceAheadFrames directly");
			}
			const size_t collect = host.find("void VpvHostAccess::CollectPreviewAheadImpl(");
			const size_t collectEnd = collect == npos ? npos : host.find("\nvoid VpvHostAccess::", collect + 1);
			const size_t gate = collect == npos ? npos : host.find("if (autoActive)", collect);
			size_t open = 0, close = 0;
			Assert::IsTrue(host.find("const bool autoActive = s->sourceAutoActive.load(", collect) < gate &&
				gate < collectEnd && BlockAfter(host, gate, open, close),
				L"CollectPreviewAheadImpl gates on sourceAutoActive");
			int fills = 0;
			for (const char* fill : { "m_sourceAheadFrames.push_back(", "m_sourceAheadFrames.emplace_back(", "m_sourceAheadFrames.insert(",
				"m_sourceAheadFrames.assign(", "m_sourceAheadFrames.swap(" })
			{
				for (size_t at = host.find(fill); at != npos; at = host.find(fill, at + 1))
				{
					++fills;
					Assert::IsTrue(at > open && at < close, Wide(std::string("the ahead queue is filled only under sourceAutoActive: ") + fill).c_str());
				}
			}
			Assert::IsTrue(fills >= 1, L"the ahead queue's fill exists (else this guard checks nothing)");
			Assert::IsTrue(host.substr(open, close - open).find("SourceResolution::ShouldCollectSourceAhead(") != npos,
				L"CollectPreviewAhead delegates look-ahead gating to SourceResolution::ShouldCollectSourceAhead");
			// Control on the block extraction: the motion queue, collected in the same function, lies outside the source gate.
			const size_t motion = host.find("MotionAhead::CollectQueueAhead(", collect);
			Assert::IsTrue(motion < collectEnd && (motion < open || motion > close), L"control: the gated block is not the whole function");
			const size_t walks = host.find("void VpvHostAccess::RunPreviewAheadWalks(");
			const size_t nonEmpty = walks == npos ? npos : host.find("if (!rs->m_sourceAheadFrames.empty())", walks);
			size_t wOpen = 0, wClose = 0;
			Assert::IsTrue(BlockAfter(host, nonEmpty, wOpen, wClose), L"RunPreviewAheadWalks walks only a non-empty queue");
			int walkCalls = 0;
			for (size_t at = host.find("SourceResolution::RunAheadWalk("); at != npos; at = host.find("SourceResolution::RunAheadWalk(", at + 1))
			{
				++walkCalls;
				Assert::IsTrue(at > wOpen && at < wClose, L"the source walk runs only inside the non-empty-queue block");
			}
			Assert::IsTrue(walkCalls >= 1, L"the source walk call exists");
			const size_t release = host.find("m_sourceAheadFrames.clear();", wOpen);
			Assert::IsTrue(release < wClose, L"the walked queue is released each loop (a later non-auto loop walks nothing)");
			const std::string planner = RepositoryText("\\src\\VP-V\\segments\\EntrancePlanner.inl");
			Assert::IsFalse(planner.empty(), L"EntrancePlanner.inl read");
			const size_t store = planner.find("sourceAutoActive.store(autoMode");
			const size_t autoModeDef = planner.find("const bool autoMode = SourceResolution::IsAutoMode(vpvSettings.sourceResolution);");
			const size_t autoIf = store == npos ? npos : planner.find("if (autoMode)", store);
			size_t aOpen = 0, aClose = 0;
			Assert::IsTrue(autoModeDef != npos && autoModeDef < store && BlockAfter(planner, autoIf, aOpen, aClose),
				L"the render derives autoMode via IsAutoMode, stores sourceAutoActive, then branches on autoMode");
			Assert::IsTrue(planner.substr(store, autoIf - store).find("return") == npos, L"no return between the flag and the auto branch");
			const size_t factors = planner.find("sourceMonitor.AutoFactors(", aOpen);
			Assert::IsTrue(factors < aClose, L"the auto render calls AutoFactors (the consumer) inside the auto branch");

			// Behavioral test of SourceResolution::IsAutoMode and SourceResolution::ShouldCollectSourceAhead
			// (shared helpers called directly by EntrancePlanner.inl and LvrHostIngressAndQueue.cpp).
			Assert::IsTrue(SourceResolution::IsAutoMode("auto"), L"exact lowercase 'auto' enables source auto mode");
			Assert::IsFalse(SourceResolution::IsAutoMode("native"), L"'native' disables source auto mode");
			Assert::IsFalse(SourceResolution::IsAutoMode("off"), L"'off' disables source auto mode");
			Assert::IsFalse(SourceResolution::IsAutoMode(""), L"empty string disables source auto mode");
			Assert::IsFalse(SourceResolution::IsAutoMode("AUTO"), L"case-sensitive check rejects 'AUTO'");

			for (size_t count = 0; count <= 5; ++count)
			{
				Assert::IsFalse(SourceResolution::ShouldCollectSourceAhead(false, false, true, count),
					L"non-auto mode must never collect look-ahead frames");
				Assert::IsFalse(SourceResolution::ShouldCollectSourceAhead(true, true, true, count),
					L"cadence repeat frames must never be collected");
				Assert::IsFalse(SourceResolution::ShouldCollectSourceAhead(true, false, false, count),
					L"frames without state must never be collected");
			}
			for (size_t count = 0; count < 4; ++count)
			{
				Assert::IsTrue(SourceResolution::ShouldCollectSourceAhead(true, false, true, count),
					L"auto + non-repeat + state + count < 4 must collect");
			}
			Assert::IsFalse(SourceResolution::ShouldCollectSourceAhead(true, false, true, 4),
				L"count == cap (4) must stop collecting");
			Assert::IsFalse(SourceResolution::ShouldCollectSourceAhead(true, false, true, 5),
				L"count > cap must not collect");
		}

		// X3 (preflight fix; compile-RED at 7f7640ac0: DiscontinuityWithWindowForTest does not exist; on the old reader the walk in
		// the window reads the queue, LookAheadEra() moves, eventSequence becomes C, and the re-walk duplicates: dupFrames n, calls 3n).
		// (a) Era 1 walks the queue and finds C; a Discontinuity whose race window (epoch bumped, autoReset not yet stored) contains
		// a walk of the same queue: that walk visits nothing; one render (AutoFactor consumes); the next walk finds C with exactly
		// one re-walk and no duplicate. (b) Control on the same monitor: a plain Discontinuity and the same sequence count the same.
		// Catches: a walk that begins the ahead era itself (the old reader), a reader that checks autoReset only, a seam with
		// behaviour of its own (b differs from a), and a fix that skips the walk forever (the re-walk finds nothing).
		TEST_METHOD(X3WalkInTheDiscontinuityWindowVisitsNothing)
		{
			WalkInTheDiscontinuityWindow(false);
		}

		// X3, frame-bound (SetFrameBound(true, D) from the start): the consumer is Frame's BeginBoundFrame (ReleaseHeldFor consumes
		// autoReset into pendingBoundReset) carried to AutoFactor, which begins the era. Catches the same mutations under frame-bound,
		// plus a frame-bound consumer that never begins the era (the reader now waits for it: the re-walk would find nothing).
		TEST_METHOD(X3FrameBoundWalkInTheDiscontinuityWindowVisitsNothing)
		{
			WalkInTheDiscontinuityWindow(true);
		}

		// Phase13 Red-Team (2 — Adversarial Stream Restart): after walking seq=1..100 in Era 1, a true stream/timeline
		// restart (Discontinuity + sequence restarting at 1, 2, 3...) MUST NOT silently starve/drop LookAheadFrame(1..100)
		// AND MUST NOT leave stale aheadLastSequence=100 falsely asserting aheadLive=true in EngageTrigger!
		TEST_METHOD(SequenceRestartAfterDiscontinuityDoesNotStarveLookAheadOrSuppressReactiveCuts)
		{
			// Part A: Look-ahead cut detection after Discontinuity + sequence restart from 100 -> 1..N (< 100).
			{
				Monitor m;
				m.SetLatchFixes(false);
				const std::vector<double> era1Frame = Upscaled(701, 0.40);
				const Monitor::LumaSampler readEra1 = [&era1Frame](int x, int y) {
					return Code10(era1Frame[static_cast<size_t>(y) * FW + x]);
				};
				for (uint64_t s = 1; s <= 100; ++s)
					m.LookAheadFrame(s, FW, FH, readEra1, 0, 0, FW, FH);

				// True stream restart: Discontinuity + new stream sequence numbers starting back at 1!
				m.Discontinuity("stream restart to seq 1");
				WaitDiscontinuity(m, "stream restart to seq 1");
				uint64_t seq = 0;
				const double t = UntilWaiting(m, nullptr, seq);
				Assert::IsTrue(t > 0.0 && seq + 2 < 100u, L"Era 2 reached waiting well below Era 1's seq=100");

				const std::vector<double> preCut = Upscaled(999, 0.35);
				const std::vector<double> atCut = Upscaled(1000, 0.75);
				m.LookAheadFrame(seq + 1, FW, FH, [&preCut](int x, int y) { return Code10(preCut[static_cast<size_t>(y) * FW + x]); }, 0, 0, FW, FH);
				m.LookAheadFrame(seq + 2, FW, FH, [&atCut](int x, int y) { return Code10(atCut[static_cast<size_t>(y) * FW + x]); }, 0, 0, FW, FH);

				Assert::AreEqual<unsigned long long>(seq + 2, m.Ahead().eventSequence,
					L"Red-Team [BLOCKER B1]: restarted stream seq < 100 after Discontinuity must NOT be silently dropped by stale aheadLastSequence=100!");
			}

			// Part B: Stale Era-1 aheadLastSequence=100 must NOT suppress reactive cut engagement in Era 2 when look-ahead is idle!
			{
				Monitor m, staleAheadControl;
				m.SetLatchFixes(true);
				staleAheadControl.SetLatchFixes(true);
				const std::vector<double> era1Frame = Upscaled(801, 0.40);
				for (uint64_t s = 1; s <= 100; ++s)
					m.LookAheadFrame(s, FW, FH, [&era1Frame](int x, int y) { return Code10(era1Frame[static_cast<size_t>(y) * FW + x]); }, 0, 0, FW, FH);

				m.Discontinuity("stream restart without look-ahead");
				WaitDiscontinuity(m, "stream restart without look-ahead");
				// Negative control on the exact same Era-2 inputs: simulate un-cleared aheadLastSequence=100.
				staleAheadControl.SetAheadForTest(Monitor::AheadState{}, 100u);

				SourceResolutionMonitor::Snapshot sWait{};
				sWait.reading = true;
				sWait.nativeWidth = FW;
				sWait.nativeHeight = FH;
				sWait.declaredRatio = 0.5;
				sWait.confidence = 0.95;
				sWait.frames = 10;
				sWait.moments = 1;
				sWait.momentSpan = 0.10;
				m.InjectResultForTest(sWait, 10u);
				staleAheadControl.InjectResultForTest(sWait, 10u);

				std::string whyWait, whyCtrlWait;
				Assert::AreEqual(1.0, m.AutoFactor(FH, 0.8, whyWait, 1.0, 10u), 1e-9, L"arms pending wait at seq=10");
				Assert::AreEqual(1.0, staleAheadControl.AutoFactor(FH, 0.8, whyCtrlWait, 1.0, 10u), 1e-9);
				Assert::IsTrue(whyWait.find("waiting for a cut") != std::string::npos, L"entered waiting state");

				SourceResolutionMonitor::Snapshot sCut = sWait;
				sCut.frames = 11;
				sCut.moments = 2;
				sCut.momentSpan = 0.10;   // <= 1.5 * intervalSeconds so reactive cut moment is usable
				m.InjectResultForTest(sCut, 11u);
				staleAheadControl.InjectResultForTest(sCut, 11u);

				std::string why, whyStale;
				const double fFixed = m.AutoFactor(FH, 0.8, why, 1.1, 11u);
				const double fStaleCtrl = staleAheadControl.AutoFactor(FH, 0.8, whyStale, 1.1, 11u);
				Assert::AreEqual(1.0, fStaleCtrl, 1e-9,
					L"negative control: stale aheadLastSequence=100 > renderSequence(11) suppresses reactive cut engage on the exact same inputs");
				Assert::AreEqual(0.5, fFixed, 1e-9,
					L"Red-Team [BLOCKER B1]: Discontinuity cleared aheadLastSequence so Era 2 engages reactively at the cut!");
				Assert::AreEqual(std::string("engaged at a cut"), why);
			}
		}

		// AUD02-G17: AnalysisDomain::NormalizedBlackLevel & full-range CodedLumaSampler::blackLevel = 0.0 in MakeLookAheadSampler.
		BEGIN_TEST_METHOD_ATTRIBUTE(NormalizedBlackLevelAndFullRangeLookAheadSamplerPreserveDarkShadowCut)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(NormalizedBlackLevelAndFullRangeLookAheadSamplerPreserveDarkShadowCut)
		{
			// Part A: NormalizedBlackLevel on full-range vs 10-bit and 12-bit studio sources.
			{
				VpvAnalysisLumaSource fullSrc{};
				fullSrc.format = AnalysisLumaFormat::NativeRgb;
				fullSrc.encoding = VideoFrameEncoding::R210;
				fullSrc.colorspace = ColorSpace::REC_709;
				fullSrc.range = AnalysisLumaRange::Full;
				fullSrc.limitedDomain = false;

				VpvAnalysisLumaSource studioSrc = fullSrc;
				studioSrc.range = AnalysisLumaRange::Limited;

				VpvAnalysisLumaSource remappedSrc = fullSrc;
				remappedSrc.limitedDomain = true;

				Assert::IsTrue(fullSrc.CodesFullRange(), L"full-range R210 source reports CodesFullRange() == true");
				Assert::IsFalse(studioSrc.CodesFullRange(), L"studio R210 source reports CodesFullRange() == false");
				Assert::AreEqual(0.0, Vpv::AnalysisDomain::NormalizedBlackLevel(fullSrc, 1023u), 1e-12,
					L"full-range 10-bit source black level is 0.0");
				Assert::AreEqual(0.0, Vpv::AnalysisDomain::NormalizedBlackLevel(fullSrc, 4095u), 1e-12,
					L"full-range 12-bit source black level is 0.0");
				Assert::AreEqual(64.0 / 1023.0, Vpv::AnalysisDomain::NormalizedBlackLevel(studioSrc, 1023u), 1e-12,
					L"10-bit studio source black level is 64/1023");
				Assert::AreEqual(256.0 / 4095.0, Vpv::AnalysisDomain::NormalizedBlackLevel(studioSrc, 4095u), 1e-12,
					L"12-bit studio source black level is 256/4095");
				Assert::AreEqual(64.0 / 1023.0, Vpv::AnalysisDomain::NormalizedBlackLevel(remappedSrc, 1023u), 1e-12,
					L"limitedDomain remap forces studio black level 64/1023");
			}

			// Part B: Full-range dark-shadow scene cut (codes 18..52 < 64) via MakeLookAheadSampler vs blackLevel = -1.0 control.
			{
				auto makeDarkR210 = [](int width, int height, bool secondShot, uint32_t seedBias, std::vector<uint8_t>& storage) {
					const size_t rowBytes = static_cast<size_t>(width) * 4u;
					storage.assign(rowBytes * static_cast<size_t>(height), 0u);
					const int lw = width / 2;
					const int lh = height / 2;
					std::vector<double> low(static_cast<size_t>(lw) * static_cast<size_t>(lh), 0.0);
					for (int ly = 0; ly < lh; ++ly)
					{
						for (int lx = 0; lx < lw; ++lx)
						{
							uint32_t h = (static_cast<uint32_t>(lx) * 73856093u)
								^ (static_cast<uint32_t>(ly) * 19349663u)
								^ (seedBias * 83492791u);
							h ^= h >> 16;
							h *= 0x85ebca6bu;
							h ^= h >> 13;
							const double u = static_cast<double>(h & 0xFFFFu) / 65535.0;
							const double tex = (h & 0x10000u) ? (0.85 + 0.15 * u) : (0.15 * u);
							const double base = secondShot ? ((ly >= lh / 2) ? 34.0 : 18.0) : ((lx < lw / 2) ? 34.0 : 18.0);
							low[static_cast<size_t>(ly) * static_cast<size_t>(lw) + static_cast<size_t>(lx)] = base + 18.0 * tex;
						}
					}
					for (int y = 0; y < height; ++y)
					{
						for (int x = 0; x < width; ++x)
						{
							const double u = (static_cast<double>(x) + 0.5) * 0.5 - 0.5;
							const double v = (static_cast<double>(y) + 0.5) * 0.5 - 0.5;
							const int x0 = (std::max)(0, (std::min)(lw - 2, static_cast<int>(std::floor(u))));
							const int y0 = (std::max)(0, (std::min)(lh - 2, static_cast<int>(std::floor(v))));
							const double fx = (std::min)(1.0, (std::max)(0.0, u - static_cast<double>(x0)));
							const double fy = (std::min)(1.0, (std::max)(0.0, v - static_cast<double>(y0)));
							auto at = [&](int xx, int yy) {
								return low[static_cast<size_t>(yy) * static_cast<size_t>(lw) + static_cast<size_t>(xx)];
							};
							const double interp = (1.0 - fy) * ((1.0 - fx) * at(x0, y0) + fx * at(x0 + 1, y0))
								+ fy * ((1.0 - fx) * at(x0, y0 + 1) + fx * at(x0 + 1, y0 + 1));
							const int clamped = (std::max)(18, (std::min)(52, static_cast<int>(std::lround(interp))));
							const uint32_t c = static_cast<uint32_t>(clamped) & 0x3FFu;
							const uint32_t w = (c << 20) | (c << 10) | c;
							uint8_t* p = storage.data() + static_cast<size_t>(y) * rowBytes + static_cast<size_t>(x) * 4u;
							p[0] = static_cast<uint8_t>((w >> 24) & 0xFFu);
							p[1] = static_cast<uint8_t>((w >> 16) & 0xFFu);
							p[2] = static_cast<uint8_t>((w >> 8) & 0xFFu);
							p[3] = static_cast<uint8_t>(w & 0xFFu);
						}
					}
					VpvAnalysisLumaSource src{};
					src.data = storage.data();
					src.dataBytes = storage.size();
					src.width = width;
					src.height = height;
					src.rowBytes = rowBytes;
					src.format = AnalysisLumaFormat::NativeRgb;
					src.encoding = VideoFrameEncoding::R210;
					src.colorspace = ColorSpace::REC_709;
					src.range = AnalysisLumaRange::Full;
					src.limitedDomain = false;
					return src;
				};

				std::vector<uint8_t> shotABytes, shotBBytes;
				const VpvAnalysisLumaSource shotA = makeDarkR210(FW, FH, false, 1u, shotABytes);
				const VpvAnalysisLumaSource shotB = makeDarkR210(FW, FH, true, 2u, shotBBytes);
				Assert::IsTrue(shotA.IsValid() && shotB.IsValid(), L"full-range dark-shadow R210 fixtures must be valid");

				Monitor mFull;
				Monitor mNeg;
				const std::string whyFull = ArmWaitForCut(mFull, 0u, 0u, 0.5, 10ull);
				const std::string whyNeg = ArmWaitForCut(mNeg, 0u, 0u, 0.5, 10ull);
				Assert::IsTrue(whyFull.find("waiting") != std::string::npos, Wide("mFull armed waiting for cut: " + whyFull).c_str());
				Assert::IsTrue(whyNeg.find("waiting") != std::string::npos, Wide("mNeg armed waiting for cut: " + whyNeg).c_str());

				for (uint64_t seq = 1u; seq <= 5u; ++seq)
				{
					const VpvAnalysisLumaSource& src = (seq < 5u) ? shotA : shotB;
					VpFrameAnalysis::LookAheadTap12State stFull;
					const SourceResolutionMonitor::CodedLumaSampler tapFull =
						VpFrameAnalysis::MakeLookAheadSampler(seq, src, nullptr, stFull);
					Assert::AreEqual(0.0, tapFull.blackLevel, 1e-12,
						L"MakeLookAheadSampler sets blackLevel = 0.0 for full-range source");
					mFull.LookAheadFrame(seq, FW, FH, tapFull, 0, 0, FW, FH);

					VpFrameAnalysis::LookAheadTap12State stNeg;
					SourceResolutionMonitor::CodedLumaSampler tapNeg =
						VpFrameAnalysis::MakeLookAheadSampler(seq, src, nullptr, stNeg);
					tapNeg.blackLevel = -1.0; // negative control: falls back to 64/1023 limited black
					mNeg.LookAheadFrame(seq, FW, FH, tapNeg, 0, 0, FW, FH);
				}

				Assert::IsTrue(WaitReady(mFull), L"AheadWorker finished evaluating full-range dark-shadow cut at seq=5");
				if (mNeg.Ahead().eventSequence != 0ull)
					Assert::IsTrue(WaitReady(mNeg), L"drain negative-control AheadWorker if any event was queued");

				const Monitor::AheadState fullAhead = mFull.Ahead();
				Assert::IsTrue(fullAhead.ready, L"full-range dark-shadow look-ahead verdict ready");
				Assert::AreEqual<unsigned long long>(5ull, fullAhead.eventSequence,
					L"full-range dark-shadow cut at seq=5 detected with blackLevel=0.0");
				Assert::IsTrue(fullAhead.informative,
					L"full-range dark-shadow cut at seq=5 is informative (not blank)");
				Assert::AreEqual(0.5, fullAhead.ratio, 0.02,
					L"AheadWorker recovers 2:1 upscale ratio on full-range dark-shadow shotB");

				const Monitor::AheadState negAhead = mNeg.Ahead();
				Assert::AreEqual<unsigned long long>(0ull, negAhead.eventSequence,
					L"negative control: blackLevel=-1.0 (64/1023) treats codes 18..52 as sub-black and suppresses cut");
				Assert::IsFalse(negAhead.eventSequence == 5ull && negAhead.informative,
					L"negative control: blackLevel=-1.0 (64/1023) never fires an informative cut at seq=5");
			}
		}
	};
}
