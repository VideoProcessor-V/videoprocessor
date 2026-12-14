// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Step-B Source ID GPU forensic histogram, smooth-step lattice, SPRT U7 gating, P14/P14g/P15/P0 propagation,
// DescaleVerifier latent comb (Disguise D6), and KernelInverse 16x floor tests:
//   - SourceIdStepBCpuWiringTests [TestCategory("Cpu")]:
//       * SourceResolutionMonitor + SummaryRegistry + QualityPatternProducer + RebaseOwnerFills:
//         U7 fade/cut freezes BitDepthSprtAccumulator (eta = 0), steady frames latch EightBitMsbRep (q_eff ~ 4.0118)
//         across P14, QualityView, SourceIdStatusLine, P15 QualityPatternRecord, and P0 DecisionRecord;
//         negative controls prove 20-color 10-bit CG palette and heavy 10-bit film grain (sigma = 8) never trigger 8-bit,
//         and N_eff < 16 reports visible container fallback;
//       * DescaleVerifier + ChainEstimator + PowerProbe + KernelInverse:
//         upscaled 8-bit-in-4K/HD-10-bit (Disguise D6, where post-upscale surface DetectStepCodes == 1 and surface comb is
//         destroyed) is caught by DescaleVerifier latent comb (Takahashi alpha_j <= 4.8634), updates PowerProbe roundStepCodes = 4
//         and P14g (quantStepCodes >= 3.9), while genuine 10-bit upscaled stays NativeContainer (quantStepCodes == 1.0), and
//         KernelInverse::FloorCodesFromStep(4.0, 10) yields the exact 16x quantization variance term.
//   - SourceIdStepBGpuWarpTests [TestCategory("GpuWarp")]:
//       * RegionStatsKernel + CodingEvidence::SummaryReadback on libplacebo D3D11 WARP:
//         active-rect cropped (re_rect_lo..re_rect_hi) and overlay-masked (re_s5.x <= 0.5) 1024-bin histogram (4 KB) +
//         smooth-step d_1 in [1..8] & 4x4 MSB-LSB lattice (96 B) match independent scalar CPU oracle bit-for-bit across all
//         1048 words; letterbox bars and bright OSD/subtitle overlay blocks contribute 0 counts; SetSummaryDemand(false)
//         allocates 0 forensic bytes.
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/tests/VpLutGpuTestSupport.h>
#include <VP-V/core/ProductGraph.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/core/VpvGpuPassPl.h>
#include <VP-V/modules/input/source_analysis/SourceResolutionMonitor.h>
#include <VP-V/modules/input/source_analysis/identity/SourceGeometryProduct.h>
#include <VP-V/modules/input/source_analysis/identity/SourceIdProduct.h>
#include <VP-V/modules/input/source_analysis/identity/SourceQualityView.h>
#include <VP-V/modules/input/source_analysis/identity/chain/ChainEstimator.h>
#include <VP-V/modules/input/source_analysis/identity/chain/ChainLines.h>
#include <VP-V/modules/input/source_analysis/identity/chain/DescaleVerifier.h>
#include <VP-V/modules/input/source_analysis/identity/chain/KernelBank.h>
#include <VP-V/modules/input/source_analysis/identity/quality_pattern/QualityPatternProducer.h>
#include <VP-V/modules/input/source_analysis/identity/quality_pattern/QualityPatternRecord.h>
#include <VP-V/modules/input/source_analysis/identity/shared/BitDepthForensics.h>
#include <VP-V/modules/input/source_analysis/lane/LaneGpuProducts.h>
#include <VP-V/modules/input/source_analysis/lane/LaneGpuRegionKernel.h>
#include <VP-V/modules/input/source_analysis/regions/CodingEvidence.h>
#include <VP-V/modules/input/source_analysis/regions/CodingEvidenceSummaryReadback.h>
#include <VP-V/modules/input/source_analysis/regions/RegionEvidence.h>
#include <VP-V/modules/scaling/rebase/KernelInverse.h>
#include <VP-V/modules/scaling/rebase/RebaseDecision.h>
#include <VP-V/modules/scaling/rebase/RebaseOwnerFills.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
	namespace SourceIdStepBDetail
	{
		namespace C = SourceIdentity::Chain;
		namespace G = SourceIdentity::Geometry;
		namespace F = SourceIdentity::Forensics;

		struct DetRng
		{
			uint32_t state;
			explicit DetRng(uint32_t seed) : state(seed) {}
			double Uniform()
			{
				state = state * 1664525u + 1013904223u;
				return static_cast<double>(state >> 8) / 16777216.0;
			}
			int Int(int lo, int hiInclusive)
			{
				return lo + static_cast<int>(Uniform() * static_cast<double>(hiInclusive - lo + 1)) % (hiInclusive - lo + 1);
			}
			double Normal()
			{
				const double u1 = (std::max)(1e-12, Uniform());
				return std::sqrt(-2.0 * std::log(u1)) * std::cos(2.0 * F::kPi * Uniform());
			}
		};

		inline void FillSummaryFromPlane(const std::vector<uint16_t>& plane, int w, int h,
			VpUnit::CodingEvidence::GpuFrameSummary& sum)
		{
			sum = VpUnit::CodingEvidence::GpuFrameSummary{};
			sum.frameHash32 = 0x12345678u;
			sum.hasForensics = true;
			for (int y = 0; y < h; ++y)
			{
				const size_t row = static_cast<size_t>(y) * static_cast<size_t>(w);
				for (int x = 0; x < w; ++x)
				{
					const int c = static_cast<int>(plane[row + x]);
					if (c >= 0 && c < 1024)
					{
						++sum.hist10[c];
						if (c != 0 && c != 16 && c != 64 && c != 940 && c != 1023)
							++sum.msbLsbTable[(c >> 8) & 3][c & 3];
					}
					if (x > 0 && x + 1 < w && y > 0 && y + 1 < h)
					{
						const int cl = static_cast<int>(plane[row + x - 1]);
						const int cr = static_cast<int>(plane[row + x + 1]);
						const int cu = static_cast<int>(plane[row - w + x]);
						const int cd = static_cast<int>(plane[row + w + x]);
						const int cru = static_cast<int>(plane[row - w + x + 1]);
						const int crd = static_cast<int>(plane[row + w + x + 1]);
						const int adx = std::abs(cr - c);
						const int d2x = std::abs(cr - 2 * c + cl);
						const int d2y = std::abs(cd - 2 * c + cu);
						const int ady0 = std::abs(cd - cu);
						const int ady1 = std::abs(crd - cru);
						if (adx >= 1 && adx <= 8 && (std::max)(d2x, d2y) <= adx && ady0 <= 4 && ady1 <= 4)
							++sum.smoothD1Counts[adx - 1];
					}
				}
			}
		}

		// Independent 2D separable forward upscaler on the center-aligned grid p = (j + 0.5) * (n / N) - 0.5.
		inline std::vector<uint16_t> Upscale2dTo10Bit(const std::vector<double>& srcLatent10, int nW, int nH,
			int outW, int outH, int kernelIdx)
		{
			const C::KernelInfo& ki = C::Kernel(kernelIdx);
			const int r = ki.radius;
			const int taps = 2 * r;

			std::vector<double> horiz(static_cast<size_t>(nH) * static_cast<size_t>(outW), 0.0);
			for (int j = 0; j < outW; ++j)
			{
				const double p = (static_cast<double>(j) + 0.5) * (static_cast<double>(nW) / static_cast<double>(outW)) - 0.5;
				const double fl = std::floor(p);
				double w[8] = {};
				C::TapWeights(kernelIdx, p - fl, w);
				const int c0 = static_cast<int>(fl) - r + 1;
				for (int y = 0; y < nH; ++y)
				{
					double acc = 0.0;
					for (int s = 0; s < taps; ++s)
					{
						const int sx = (std::max)(0, (std::min)(nW - 1, c0 + s));
						acc += w[s] * srcLatent10[static_cast<size_t>(y) * nW + sx];
					}
					horiz[static_cast<size_t>(y) * outW + j] = acc;
				}
			}

			std::vector<uint16_t> out(static_cast<size_t>(outH) * static_cast<size_t>(outW), 64u);
			for (int y = 0; y < outH; ++y)
			{
				const double p = (static_cast<double>(y) + 0.5) * (static_cast<double>(nH) / static_cast<double>(outH)) - 0.5;
				const double fl = std::floor(p);
				double w[8] = {};
				C::TapWeights(kernelIdx, p - fl, w);
				const int c0 = static_cast<int>(fl) - r + 1;
				for (int x = 0; x < outW; ++x)
				{
					double acc = 0.0;
					for (int s = 0; s < taps; ++s)
					{
						const int sy = (std::max)(0, (std::min)(nH - 1, c0 + s));
						acc += w[s] * horiz[static_cast<size_t>(sy) * outW + x];
					}
					const double clamped = (std::max)(0.0, (std::min)(1023.0, std::floor(acc + 0.5)));
					out[static_cast<size_t>(y) * outW + x] = static_cast<uint16_t>(clamped);
				}
			}
			return out;
		}

		struct ScopedSummaryHostCleanup
		{
			const void* host;
			explicit ScopedSummaryHostCleanup(const void* h) : host(h) {}
			~ScopedSummaryHostCleanup()
			{
				VpUnit::CodingEvidence::SummaryRegistry::Instance().SetForensicWanted(host, false);
				VpUnit::CodingEvidence::SummaryRegistry::Instance().SetActive(host, false);
				VpUnit::CodingEvidence::SummaryRegistry::Instance().ClearHost(host);
				VpUnit::CodingEvidence::GpuRegistry::Instance().ClearHost(host);
			}
		};

		struct ScopedMonitorUnbind
		{
			SourceResolutionMonitor::Monitor* mon;
			const void* host;
			ScopedMonitorUnbind(SourceResolutionMonitor::Monitor* m, const void* h) : mon(m), host(h) {}
			~ScopedMonitorUnbind()
			{
				if (mon)
				{
					mon->SyncSceneDemand(host, false);
					mon->SetSharedSceneReader(nullptr);
					mon->SetSharedP4Reader(nullptr);
				}
			}
		};

		class TestStaticTextures : public VpLaneProducts::IStaticTextures
		{
		public:
			explicit TestStaticTextures(pl_gpu g) : gpu_(g) {}
			~TestStaticTextures() override
			{
				for (size_t i = 0; i < entries_.size(); ++i)
					if (entries_[i].tex && gpu_)
						pl_tex_destroy(gpu_, &entries_[i].tex);
			}
			pl_tex Rgba32f(const void* owner, int slot, int w, int h, const float* rgba, bool replace) override
			{
				for (size_t i = 0; i < entries_.size(); ++i)
				{
					if (entries_[i].owner == owner && entries_[i].slot == slot)
					{
						if (!replace && entries_[i].tex)
							return entries_[i].tex;
						pl_tex_destroy(gpu_, &entries_[i].tex);
						entries_.erase(entries_.begin() + static_cast<std::ptrdiff_t>(i));
						break;
					}
				}
				pl_fmt fmt = pl_find_fmt(gpu_, PL_FMT_FLOAT, 4, 32, 32, PL_FMT_CAP_SAMPLEABLE);
				if (!fmt)
				{
					err_ = "missing rgba32f format";
					return nullptr;
				}
				pl_tex_params tp{};
				tp.w = w;
				tp.h = h;
				tp.format = fmt;
				tp.sampleable = true;
				tp.initial_data = rgba;
				pl_tex tex = pl_tex_create(gpu_, &tp);
				if (!tex)
				{
					err_ = "pl_tex_create failed";
					return nullptr;
				}
				Entry e;
				e.owner = owner;
				e.slot = slot;
				e.tex = tex;
				entries_.push_back(e);
				return tex;
			}
			void Forget(const void* owner) override
			{
				for (size_t i = 0; i < entries_.size();)
				{
					if (entries_[i].owner == owner)
					{
						if (entries_[i].tex && gpu_)
							pl_tex_destroy(gpu_, &entries_[i].tex);
						entries_.erase(entries_.begin() + static_cast<std::ptrdiff_t>(i));
					}
					else
						++i;
				}
			}
			std::string LastError() const override { return err_; }

		private:
			struct Entry
			{
				const void* owner = nullptr;
				int slot = 0;
				pl_tex tex = nullptr;
			};
			pl_gpu gpu_ = nullptr;
			std::vector<Entry> entries_;
			std::string err_;
		};
	}

	TEST_CLASS(SourceIdStepBCpuWiringTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(MonitorSprtFreezesOnU7FadeRejectsCgAndGrainAndPropagatesAcrossP14P15P0)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(MonitorSprtFreezesOnU7FadeRejectsCgAndGrainAndPropagatesAcrossP14P15P0)
		{
			using namespace SourceIdStepBDetail;
			int hostTag = 0;
			const void* host = &hostTag;
			ScopedSummaryHostCleanup cleanup(host);

			const int W = 320, H = 180;
			std::vector<uint16_t> msb8Plane(static_cast<size_t>(W) * static_cast<size_t>(H));
			std::vector<uint16_t> grain10Plane(static_cast<size_t>(W) * static_cast<size_t>(H));
			DetRng rng(4242u);
			for (int y = 0; y < H; ++y)
			{
				const double ny = static_cast<double>(y) / static_cast<double>(H);
				for (int x = 0; x < W; ++x)
				{
					const double nx = static_cast<double>(x) / static_cast<double>(W);
					const double v = (std::max)(0.0, (std::min)(1.0,
						0.06 + 0.86 * (0.65 * nx + 0.35 * ny) + 0.04 * std::sin(2.0 * F::kPi * 3.0 * nx)));
					const uint32_t x8 = static_cast<uint32_t>(std::lround(v * 255.0));
					msb8Plane[static_cast<size_t>(y) * W + x] = static_cast<uint16_t>((x8 << 2) | (x8 >> 6));
					const int g10 = (std::max)(64, (std::min)(940,
						static_cast<int>(std::lround(64.0 + v * 876.0 + 8.0 * rng.Normal()))));
					grain10Plane[static_cast<size_t>(y) * W + x] = static_cast<uint16_t>(g10);
				}
			}

			VpUnit::CodingEvidence::GpuFrameSummary msbSum, grainSum, cgSum, lowDivSum;
			FillSummaryFromPlane(msb8Plane, W, H, msbSum);
			FillSummaryFromPlane(grain10Plane, W, H, grainSum);

			cgSum.frameHash32 = 0x22223333u;
			cgSum.hasForensics = true;
			for (int k = 0; k < 20; ++k)
				cgSum.hist10[80 + k * 41] = static_cast<uint32_t>(40000 / (k + 1));

			lowDivSum.frameHash32 = 0x44445555u;
			lowDivSum.hasForensics = true;
			lowDivSum.hist10[128] = 50000u;
			lowDivSum.hist10[512] = 50000u;

			const int T = 128, kTiles = 4;
			std::vector<float> dummyTiles(static_cast<size_t>(T) * T * kTiles, 0.35f);
			for (int t = 0; t < kTiles; ++t)
			{
				for (int y = 0; y < T; ++y)
				{
					for (int x = 0; x < T; ++x)
					{
						const double nx = static_cast<double>(x) / static_cast<double>(T);
						const double ny = static_cast<double>(y) / static_cast<double>(T);
						const double wave = 0.45 + 0.18 * std::sin(2.0 * F::kPi * (3.0 * nx + 2.0 * ny + 0.25 * t)) +
							0.12 * std::cos(2.0 * F::kPi * (7.0 * nx - 5.0 * ny)) +
							0.08 * std::sin(2.0 * F::kPi * (17.0 * nx + 13.0 * ny)) +
							0.06 * rng.Normal();
						dummyTiles[(static_cast<size_t>(t) * T + y) * T + x] =
							static_cast<float>((std::max)(0.08, (std::min)(0.92, wave)));
					}
				}
			}
			const std::vector<float> none;

			// 1. U7 fade freezes SPRT (eta = 0), then clearing fade latches EightBitMsbRep across P14, QualityView & Ctrl+I status.
			// LIFO: atomic inFade outlives Monitor mon, and ScopedMonitorUnbind clears demand & readers before ~Monitor().
			std::atomic<bool> inFade{ true };
			SourceResolutionMonitor::Monitor mon;
			ScopedMonitorUnbind unbindMon(&mon, host);
			mon.SetSharedSceneReader([&](uint64_t, SourceResolutionMonitor::Monitor::SharedSceneInput& out, const char** why) {
				out.fade = inFade.load(std::memory_order_relaxed);
				out.cut = false;
				if (why) *why = "";
				return true;
			});
			mon.SetSharedP4Reader([](uint64_t, SourceResolutionMonitor::Monitor::SharedP4Input& out, const char** why) {
				out.blank = false;
				if (why) *why = "";
				return true;
			});
			mon.SetSourceIdMode(SourceResolutionMonitor::Monitor::SourceIdMode::On);
			mon.SyncSceneDemand(host, true);
			Assert::IsTrue(VpUnit::CodingEvidence::SummaryRegistry::Instance().ForensicWanted(host));

			for (uint64_t seq = 1; seq <= 3; ++seq)
			{
				VpUnit::CodingEvidence::SummaryEntry e{};
				e.seq = seq;
				e.epoch = 1;
				e.sourceBits = 10;
				e.summary = msbSum;
				VpUnit::CodingEvidence::SummaryRegistry::Instance().Publish(host, e);
				mon.AnalyseTilesForTest(dummyTiles, kTiles, 0.5 * static_cast<double>(seq), 1920, 1080,
					none, none, kTiles, T, 64.0 / 1023.0, seq);
			}
			SourceIdentity::Record recFade;
			Assert::IsTrue(mon.SourceIdRecord(recFade));
			Assert::AreEqual(uint8_t(F::BitDepthOrigin::Unknown), recFade.bitDepthOrigin,
				L"U7 fade must freeze BitDepthSprtAccumulator logOdds at 0 so it never latches during a fade");
			Assert::AreEqual(1.0f, recFade.quantStepCodes, 1e-4f);

			// End U7 fade: steady frames accumulate LLR and latch EightBitMsbRep (q_eff = 1023/255 ~ 4.0118).
			inFade.store(false, std::memory_order_relaxed);
			for (uint64_t seq = 4; seq <= 7; ++seq)
			{
				VpUnit::CodingEvidence::SummaryEntry e{};
				e.seq = seq;
				e.epoch = 1;
				e.sourceBits = 10;
				e.summary = msbSum;
				VpUnit::CodingEvidence::SummaryRegistry::Instance().Publish(host, e);
				mon.AnalyseTilesForTest(dummyTiles, kTiles, 0.5 * static_cast<double>(seq), 1920, 1080,
					none, none, kTiles, T, 64.0 / 1023.0, seq);
			}
			SourceIdentity::Record recLatched;
			Assert::IsTrue(mon.SourceIdRecord(recLatched));
			Assert::AreEqual(uint8_t(F::BitDepthOrigin::EightBitMsbRep), recLatched.bitDepthOrigin);
			Assert::AreEqual(static_cast<float>(1023.0 / 255.0), recLatched.quantStepCodes, 0.02f);

			const SourceIdentity::QualityView qv = mon.QualityView(4.0);
			Assert::AreEqual(uint8_t(F::BitDepthOrigin::EightBitMsbRep), qv.bitDepthOrigin);
			Assert::AreEqual(1023.0 / 255.0, qv.quantStepCodes, 0.02);

			const std::string statusLine = mon.SourceIdStatusLine(4.0);
			Assert::IsTrue(statusLine.find("8-bit MSB-replicated") != std::string::npos);

			// P0 VpRebase::Decision round-trip wire serialization preserves latentQuantStepCodes and bitDepthOrigin.
			VpRebase::Decision d{};
			d.seq = 7;
			d.axis[VpRebase::kH].factor = 0.5;
			d.axis[VpRebase::kV].factor = 0.5;
			d.latentQuantStepCodes = recLatched.quantStepCodes;
			d.bitDepthOrigin = recLatched.bitDepthOrigin;
			std::vector<uint8_t> p0Bytes;
			VpRebase::OwnerFills::SerialiseDecision(d, false, p0Bytes);
			Assert::AreEqual(size_t(256), p0Bytes.size());
			VpRebase::Decision dOut{};
			Assert::IsTrue(VpRebase::OwnerFills::DeserialiseDecision(p0Bytes.data(), p0Bytes.size(), dOut));
			Assert::AreEqual(d.latentQuantStepCodes, dOut.latentQuantStepCodes, 1e-6f);
			Assert::AreEqual(d.bitDepthOrigin, dOut.bitDepthOrigin);

			// P15 QualityPatternProducer stamps SetBitDepthForensics into the 64-byte QualityPattern::Record.
			VpUnit::CodingEvidence::SummaryRegistry::Instance().SetActive(host, true);
			QualityPattern::QualityPatternProducer p15c(host, VpSkeleton::kQualityPatternCausal);
			VpSkeleton::Node p15Node{};
			p15Node.id = VpSkeleton::kQualityPatternCausal;
			QualityPattern::Record p15Rec{};
			for (uint64_t seq = 4; seq <= 6; ++seq)
			{
				VpSkeleton::LaneJobContext job{};
				job.node = &p15Node;
				job.seq = seq;
				job.chainReduced = (seq == 4);
				job.out = reinterpret_cast<uint8_t*>(&p15Rec);
				job.outBytes = sizeof(p15Rec);
				Assert::IsTrue(p15c.Begin(job));
				Assert::IsTrue(p15c.RunChunk(job, 10000u) == VpSkeleton::ChunkResult::Done);
			}
			Assert::AreEqual(uint8_t(F::BitDepthOrigin::EightBitMsbRep), p15Rec.BitDepthOriginCode());
			Assert::IsTrue(p15Rec.QuantStepCodes() > 3.9f);

			mon.SyncSceneDemand(host, false);

			// 2. Negative controls: 20-color 10-bit CG palette, 10-bit film grain (sigma = 8), and N_eff < 16 fallback.
			int hostNegTag = 0;
			const void* hostNeg = &hostNegTag;
			ScopedSummaryHostCleanup cleanupNeg(hostNeg);

			SourceResolutionMonitor::Monitor monNeg;
			ScopedMonitorUnbind unbindNeg(&monNeg, hostNeg);
			monNeg.SetSharedSceneReader([](uint64_t, SourceResolutionMonitor::Monitor::SharedSceneInput& out, const char** why) {
				out.fade = false;
				out.cut = false;
				if (why) *why = "";
				return true;
			});
			monNeg.SetSharedP4Reader([](uint64_t, SourceResolutionMonitor::Monitor::SharedP4Input& out, const char** why) {
				out.blank = false;
				if (why) *why = "";
				return true;
			});
			monNeg.SetSourceIdMode(SourceResolutionMonitor::Monitor::SourceIdMode::On);
			monNeg.SyncSceneDemand(hostNeg, true);

			for (uint64_t seq = 1; seq <= 6; ++seq)
			{
				VpUnit::CodingEvidence::SummaryEntry e{};
				e.seq = seq;
				e.epoch = 1;
				e.sourceBits = 10;
				e.summary = (seq <= 2) ? cgSum : grainSum;
				VpUnit::CodingEvidence::SummaryRegistry::Instance().Publish(hostNeg, e);
				monNeg.AnalyseTilesForTest(dummyTiles, kTiles, 0.5 * static_cast<double>(seq), 1920, 1080,
					none, none, kTiles, T, 64.0 / 1023.0, seq);
			}
			SourceIdentity::Record recNeg;
			Assert::IsTrue(monNeg.SourceIdRecord(recNeg));
			Assert::AreEqual(uint8_t(F::BitDepthOrigin::NativeContainer), recNeg.bitDepthOrigin,
				L"20-color CG palette and heavy 10-bit film grain must never false-trigger 8-bit");
			Assert::AreEqual(1.0f, recNeg.quantStepCodes, 1e-4f);
			monNeg.SyncSceneDemand(hostNeg, false);

			// Low-diversity N_eff < 16 on an acquiring (unlatched) monitor reports visible fallback in Ctrl+I status line.
			int hostLowTag = 0;
			const void* hostLow = &hostLowTag;
			ScopedSummaryHostCleanup cleanupLow(hostLow);
			SourceResolutionMonitor::Monitor monLow;
			ScopedMonitorUnbind unbindLow(&monLow, hostLow);
			monLow.SetSharedSceneReader([](uint64_t, SourceResolutionMonitor::Monitor::SharedSceneInput& out, const char** why) {
				out.fade = false;
				out.cut = false;
				if (why) *why = "";
				return true;
			});
			monLow.SetSharedP4Reader([](uint64_t, SourceResolutionMonitor::Monitor::SharedP4Input& out, const char** why) {
				out.blank = false;
				if (why) *why = "";
				return true;
			});
			monLow.SetSourceIdMode(SourceResolutionMonitor::Monitor::SourceIdMode::On);
			monLow.SyncSceneDemand(hostLow, true);
			VpUnit::CodingEvidence::SummaryEntry eLow{};
			eLow.seq = 1;
			eLow.epoch = 1;
			eLow.sourceBits = 10;
			eLow.summary = lowDivSum;
			VpUnit::CodingEvidence::SummaryRegistry::Instance().Publish(hostLow, eLow);
			monLow.AnalyseTilesForTest(dummyTiles, kTiles, 0.5, 1920, 1080, none, none, kTiles, T, 64.0 / 1023.0, 1);
			const std::string lowStatus = monLow.SourceIdStatusLine(0.6);
			Assert::IsTrue(lowStatus.find("N_eff < 16") != std::string::npos);
			monLow.SyncSceneDemand(hostLow, false);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(DescaleVerifierCatchesUpscaled8BitDisguiseD6AndKernelInverseApplies16xVarianceFloor)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DescaleVerifierCatchesUpscaled8BitDisguiseD6AndKernelInverseApplies16xVarianceFloor)
		{
			using namespace SourceIdStepBDetail;

			// 1. KernelInverse 16x quantization variance fix & NaN/clamp safety.
			// Formula: FloorCodesFromStep(q10, sBits) = 1.2 * stepSignal / sqrt(12) + 0.05.
			const double f10 = KernelInverse::FloorCodesFromStep(1.0, 10);
			const double f8in10 = KernelInverse::FloorCodesFromStep(4.0, 10);
			const double qStd10 = f10 - 0.05;
			const double qStd8in10 = f8in10 - 0.05;
			// Quantization variance scales strictly by q^2 = 4^2 = 16x for 8-bit in 10-bit vs native 10-bit.
			Assert::AreEqual(16.0, (qStd8in10 * qStd8in10) / (qStd10 * qStd10), 1e-5);
			Assert::AreEqual(f10, KernelInverse::FloorCodesFromStep(0.0, 10), 1e-6);
			Assert::AreEqual(f10, KernelInverse::FloorCodes(10.0, 10), 1e-6);
			Assert::AreEqual(f8in10, KernelInverse::FloorCodes(8.0, 10), 1e-6);

			// 2. Disguise D6: 320x360 -> 640x360 horizontal Catmull-Rom upscale of an 8-bit limited-range source vs genuine 10-bit source.
			const int nW = 320, nH = 360, outW = 640, outH = 360;
			int catromIdx = 0;
			for (int k = 0; k < C::kKernelCount; ++k)
			{
				const C::KernelInfo& ki = C::Kernel(k);
				if (ki.type == 1 && std::fabs(ki.a) < 1e-6 && std::fabs(ki.b - 0.5) < 1e-6)
				{
					catromIdx = k;
					break;
				}
			}

			DetRng rng(20261210u);
			std::vector<double> lat8(static_cast<size_t>(nW) * nH), lat10(static_cast<size_t>(nW) * nH);
			for (int y = 0; y < nH; ++y)
			{
				const double ny = static_cast<double>(y) / static_cast<double>(nH);
				for (int x = 0; x < nW; ++x)
				{
					const double nx = static_cast<double>(x) / static_cast<double>(nW);
					double v = 0.08 + 0.82 * (0.6 * nx + 0.4 * ny) +
						0.07 * std::sin(2.0 * F::kPi * 5.0 * nx) * std::cos(2.0 * F::kPi * 4.0 * ny) +
						0.04 * rng.Normal();
					v = (std::max)(0.0, (std::min)(1.0, v));
					// 8-bit limited range shifted << 2 (rungs 4*k) vs true 10-bit limited range (rungs 1*k).
					lat8[static_cast<size_t>(y) * nW + x] = static_cast<double>((16 + static_cast<int>(std::lround(v * 219.0))) << 2);
					lat10[static_cast<size_t>(y) * nW + x] = static_cast<double>(64 + static_cast<int>(std::lround(v * 876.0)));
				}
			}

			const std::vector<uint16_t> up8 = Upscale2dTo10Bit(lat8, nW, nH, outW, outH, catromIdx);
			const std::vector<uint16_t> up10 = Upscale2dTo10Bit(lat10, nW, nH, outW, outH, catromIdx);

			// Confirm Disguise D6 on the upscaled 8-bit surface: interpolation fills intermediate 10-bit codes, so
			// surface DetectStepCodes == 1 and surface EvaluateSnapshotComb.detected == false!
			C::LineRect active{};
			active.x = 0;
			active.y = 0;
			active.w = outW;
			active.h = outH;
			const C::LinePlan plan = C::LineSampler::Plan(active, 1);
			Assert::IsTrue(plan.valid);

			C::LineSnapshot snap8, snap10;
			Assert::IsTrue(C::CaptureLines<uint16_t>(plan, up8.data(), outW, 1.0, snap8));
			Assert::IsTrue(C::CaptureLines<uint16_t>(plan, up10.data(), outW, 1.0, snap10));
			Assert::AreEqual(1, C::DetectStepCodes(snap8), L"post-upscale surface codes cover all 4 phases (Disguise D6)");
			Assert::IsFalse(C::EvaluateSnapshotComb(snap8).detected, L"surface 8-bit comb is destroyed by Catmull-Rom upscaling");

			// Direct DescaleVerifier check on horizontal LineSet at candidate n = 320:
			C::LineSet ls8, ls10;
			Assert::IsTrue(C::ToLineSet(snap8, 0, ls8));
			Assert::IsTrue(C::ToLineSet(snap10, 0, ls10));

			const int candList[1] = { nW };
			C::VerifyOptions vopt{};
			vopt.exactOnly = true;

			C::DescaleVerifier verifier;
			C::VerifyResult vr8;
			Assert::IsTrue(verifier.Evaluate(ls8, candList, 1, vopt, vr8));
			Assert::AreEqual(size_t(1), vr8.candidates.size());
			Assert::IsTrue(vr8.candidates[0].stat < -0.03, L"true latent size n=320 dips cleanly");
			Assert::IsTrue(vr8.candidates[0].latentComb.detected,
				L"DescaleVerifier recovers the hidden 8-bit latent comb under Takahashi alpha_j <= 4.8634");
			Assert::IsTrue(vr8.candidates[0].latentComb.origin != F::BitDepthOrigin::NativeContainer,
				L"DescaleVerifier reports non-native 8-bit latent origin");
			Assert::IsTrue(vr8.candidates[0].latentComb.quantStepCodes >= 3.9);

			// Negative control: genuine 10-bit upscaled plane dips at n=320 with ZERO false 8-bit latent comb!
			C::VerifyResult vr10;
			Assert::IsTrue(verifier.Evaluate(ls10, candList, 1, vopt, vr10));
			Assert::AreEqual(size_t(1), vr10.candidates.size());
			Assert::IsTrue(vr10.candidates[0].stat < -0.03);
			Assert::IsFalse(vr10.candidates[0].latentComb.detected,
				L"genuine 10-bit upscaled source must never false-trigger latent 8-bit comb");
			Assert::AreEqual(1.0, vr10.candidates[0].latentComb.quantStepCodes, 1e-6);

			// End-to-end ChainEstimator check: P14g stamps latent 8-bit origin & quantStepCodes >= 3.9.
			C::EstimatorSettings cfg;
			double nowMs = 0.0;
			C::ChainEstimator est8(cfg, [&]() { return nowMs; });
			est8.SetSynchronous(true);
			est8.SetMode(C::EstimatorMode::Shadow);

			VpSkeleton::SourceFrameView v8{};
			v8.seq = 1;
			v8.luma = up8.data();
			v8.width = static_cast<uint32_t>(outW);
			v8.height = static_cast<uint32_t>(outH);
			v8.strideSamples = static_cast<uint32_t>(outW);
			v8.msbShift = 6;   // up8/up10 hold LSB-aligned 10-bit codes [0..1023]; << 6 aligns to Q6 16-bit MSB
			est8.NoteFrame(1, 1.0, 0, 0, 0, 0);
			est8.Deliver(v8);

			G::Record g8{};
			Assert::IsTrue(est8.Held().ReadLatest(0, g8));
			Assert::IsTrue(g8.bitDepthOrigin != uint8_t(F::BitDepthOrigin::NativeContainer),
				L"ChainEstimator stamps Disguise D6 8-bit origin into P14g");
			Assert::IsTrue(g8.quantStepCodes >= 3.9f);
			Assert::IsTrue(g8.effectiveBits <= 8.1f);

			// End-to-end negative control on ChainEstimator with genuine 10-bit upscaled source:
			C::ChainEstimator est10(cfg, [&]() { return nowMs; });
			est10.SetSynchronous(true);
			est10.SetMode(C::EstimatorMode::Shadow);

			VpSkeleton::SourceFrameView v10 = v8;
			v10.luma = up10.data();
			est10.NoteFrame(1, 1.0, 0, 0, 0, 0);
			est10.Deliver(v10);

			G::Record g10{};
			Assert::IsTrue(est10.Held().ReadLatest(0, g10));
			Assert::AreEqual(uint8_t(F::BitDepthOrigin::NativeContainer), g10.bitDepthOrigin);
			Assert::AreEqual(1.0f, g10.quantStepCodes, 1e-4f);
		}
	};

	TEST_CLASS(SourceIdStepBGpuWarpTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(RegionStatsKernelFusedForensicHistogramAndSmoothLatticeMatchCpuAndExcludeBarsAndOverlays)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(RegionStatsKernelFusedForensicHistogramAndSmoothLatticeMatchCpuAndExcludeBarsAndOverlays)
		{
			std::string plLog;
			TargetLutGpuFixture fixture;
			struct ScopedLogDetach
			{
				TargetLutGpuFixture* f;
				~ScopedLogDetach() { if (f) f->CaptureLog(nullptr); }
			} logDetachGuard{ &fixture };
			Assert::IsTrue(fixture.Create(), L"Could not create libplacebo WARP test device");
			fixture.CaptureLog(&plLog);
			pl_gpu gpu = fixture.Gpu();
			pl_dispatch dispatch = pl_dispatch_create(fixture.Log(), gpu);
			struct ScopedDispatch
			{
				pl_dispatch* d;
				~ScopedDispatch() { if (d && *d) pl_dispatch_destroy(d); }
			} dispatchGuard{ &dispatch };
			Assert::IsNotNull(dispatch);

			int hostTag = 0;
			const void* host = &hostTag;
			SourceIdStepBDetail::ScopedSummaryHostCleanup cleanup(host);
			SourceIdStepBDetail::TestStaticTextures staticStore(gpu);

			const int W = 320, H = 768;   // B = BlockSizeFor(768) = 16
			const int B = RegionEvidence::BlockSizeFor(H);
			const RegionEvidence::Grid grid = RegionEvidence::MakeGrid(W, H, B);
			RegionEvidence::Rect pic{};
			pic.left = 0;
			pic.top = 96;
			pic.right = W;
			pic.bottom = 672;

			// Build MSB-aligned R16 luma (10-bit code << 6):
			//   - Letterbox bars outside [96, 672): code 502 (not an 8-bit MSB-replicated rung; must be 100% excluded by active-rect crop)
			//   - Active area: smooth 8-bit MSB-replicated ramp (x8 << 2) | (x8 >> 6)
			std::vector<uint16_t> lumaMsb(static_cast<size_t>(W) * static_cast<size_t>(H), static_cast<uint16_t>(502u << 6));
			for (int y = pic.top; y < pic.bottom; ++y)
			{
				for (int x = pic.left; x < pic.right; ++x)
				{
					const uint32_t x8 = static_cast<uint32_t>(16 + ((x * 200) / W + (y * 19) / H) % 219);
					const uint16_t code10 = static_cast<uint16_t>((x8 << 2) | (x8 >> 6));
					lumaMsb[static_cast<size_t>(y) * W + x] = static_cast<uint16_t>(code10 << 6);
				}
			}

			pl_fmt r16 = pl_find_fmt(gpu, PL_FMT_UNORM, 1, 16, 16,
				static_cast<pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE));
			pl_fmt rgba32f = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE));
			Assert::IsNotNull(r16);
			Assert::IsNotNull(rgba32f);

			auto makeTex = [&](int tw, int th, pl_fmt fmt, bool storable, const void* initPtr) -> pl_tex {
				pl_tex_params tp{};
				tp.w = tw;
				tp.h = th;
				tp.format = fmt;
				tp.sampleable = true;
				tp.storable = storable;
				tp.host_readable = true;
				tp.initial_data = initPtr;
				return pl_tex_create(gpu, &tp);
			};

			struct ScopedTex
			{
				pl_gpu g;
				pl_tex* t;
				~ScopedTex() { if (g && t && *t) pl_tex_destroy(g, t); }
			};
			pl_tex tapLuma = makeTex(W, H, r16, true, lumaMsb.data());
			ScopedTex tapLumaGuard{ gpu, &tapLuma };
			pl_tex extLuma = makeTex(W, H, r16, true, nullptr);
			ScopedTex extLumaGuard{ gpu, &extLuma };
			Assert::IsNotNull(tapLuma);
			Assert::IsNotNull(extLuma);
			Assert::IsTrue(VpLaneProducts::ExtendTap(dispatch, tapLuma, extLuma, pic));

			pl_tex outTex[6] = {};
			struct ScopedTexArray
			{
				pl_gpu g;
				pl_tex* arr;
				int count;
				~ScopedTexArray()
				{
					if (!g || !arr) return;
					for (int i = 0; i < count; ++i)
						if (arr[i]) pl_tex_destroy(g, &arr[i]);
				}
			} outTexGuard{ gpu, outTex, 6 };
			for (int i = 0; i < 6; ++i)
			{
				outTex[i] = makeTex(grid.gw, grid.gh, rgba32f, true, nullptr);
				Assert::IsNotNull(outTex[i]);
			}

			VpSkeleton::Dims dims{};
			dims.width = static_cast<uint32_t>(W);
			dims.height = static_cast<uint32_t>(H);

			VpLaneProducts::RegionStatsKernel kernel;
			struct ScopedKernelRelease
			{
				VpLaneProducts::RegionStatsKernel* k;
				pl_gpu g;
				~ScopedKernelRelease() { if (k && g) k->Release(g); }
			} kernelGuard{ &kernel, gpu };
			kernel.SetStaticTextures(&staticStore);
			kernel.BindHost(host);
			Assert::IsTrue(kernel.Prepare(gpu, dispatch, dims));

			auto makeCtx = [&](uint64_t seq) {
				VpLaneProducts::KernelContext ctx{};
				ctx.gpu = gpu;
				ctx.dispatch = dispatch;
				ctx.id = VpSkeleton::kP11RegionBlockStats;
				ctx.dims = dims;
				ctx.seq = seq;
				ctx.epoch = 1;
				ctx.sourceBits = 10;
				ctx.tap = tapLuma;
				ctx.extended = extLuma;
				ctx.picture = pic;
				for (size_t i = 0; i < 6u; ++i)
					ctx.out[i] = outTex[i];
				ctx.outCount = 6;
				return ctx;
			};

			// 1. Negative control: SetSummaryDemand(false) keeps SummaryWanted() == false, forensicTex == nullptr, 0 readback bytes.
			kernel.SetOptionalOutputDemand(true);
			kernel.SetSummaryDemand(false);
			Assert::IsFalse(kernel.SummaryWanted());
			Assert::IsNull(kernel.Summary());

			{
				VpLaneProducts::KernelContext ctx1 = makeCtx(1);
				Assert::IsTrue(kernel.Step(ctx1, 0), ExtendedRangeGpuProbe::ToWide(ctx1.error).c_str());
				VpUnit::CodingEvidence::GpuBlockOutput pub1{};
				Assert::IsTrue(VpUnit::CodingEvidence::GpuRegistry::Instance().Find(host, 1, 1, &pub1));
				Assert::IsNull(pub1.forensicTex, L"SetSummaryDemand(false) must allocate and publish 0 forensic textures");
			}

			// 2. Positive run: SetSummaryDemand(true) builds forensicTex (262x1 Rgba32F = 4192 B) and reads back non-blockingly.
			kernel.SetSummaryDemand(true);
			Assert::IsTrue(kernel.SummaryWanted());

			{
				VpLaneProducts::KernelContext ctx2 = makeCtx(2);
				Assert::IsTrue(kernel.Step(ctx2, 0), ExtendedRangeGpuProbe::ToWide(ctx2.error).c_str());
			}
			pl_gpu_finish(gpu);
			// Poll completed frame-2 staging copy via frame-3 Step.
			{
				VpLaneProducts::KernelContext ctx3 = makeCtx(3);
				Assert::IsTrue(kernel.Step(ctx3, 0), ExtendedRangeGpuProbe::ToWide(ctx3.error).c_str());
			}

			VpUnit::CodingEvidence::GpuBlockOutput pub2{};
			Assert::IsTrue(VpUnit::CodingEvidence::GpuRegistry::Instance().Find(host, 2, 1, &pub2));
			Assert::IsNotNull(pub2.forensicTex);
			Assert::IsNotNull(kernel.Summary());
			Assert::IsTrue(kernel.Summary()->AllocatedBytes() > 0u);

			VpUnit::CodingEvidence::SummaryEntry sumEntry{};
			Assert::IsTrue(VpUnit::CodingEvidence::SummaryRegistry::Instance().Find(host, 2, 1, &sumEntry));
			Assert::IsFalse(sumEntry.missing);
			Assert::IsTrue(sumEntry.summary.hasForensics);

			// Download caller-owned outTex[5] (re_s5) so our independent scalar CPU oracle checks the exact GPU overlay mask.
			std::vector<float> s5Data(static_cast<size_t>(grid.gw) * grid.gh * 4u, 0.0f);
			pl_tex_transfer_params dlS5{};
			dlS5.tex = outTex[5];
			dlS5.ptr = s5Data.data();
			Assert::IsTrue(pl_tex_download(gpu, &dlS5));

			// Independent scalar CPU oracle across the cropped, overlay-masked frame:
			uint32_t expHist[1024] = {};
			uint32_t expD1[8] = {};
			uint32_t expMsbLsb[4][4] = {};
			auto codeAt = [&](int px, int py) -> int {
				const int cx = (std::max)(pic.left, (std::min)(pic.right - 1, px));
				const int cy = (std::max)(pic.top, (std::min)(pic.bottom - 1, py));
				const int v = static_cast<int>((lumaMsb[static_cast<size_t>(cy) * W + cx] + 32u) >> 6);
				return (std::max)(0, (std::min)(1023, v));
			};
			for (int y = pic.top; y < pic.bottom; ++y)
			{
				const int by = (std::min)(y / B, grid.gh - 1);
				for (int x = pic.left; x < pic.right; ++x)
				{
					const int bx = (std::min)(x / B, grid.gw - 1);
					if (s5Data[(static_cast<size_t>(by) * grid.gw + bx) * 4u] > 0.5f)
						continue;
					const int cc = codeAt(x, y);
					++expHist[cc];
					if (cc != 0 && cc != 16 && cc != 64 && cc != 940 && cc != 1023)
						++expMsbLsb[(cc >> 8) & 3][cc & 3];

					if (x > pic.left && x + 1 < pic.right && y > pic.top && y + 1 < pic.bottom)
					{
						const int bxNext = (std::min)((x + 1) / B, grid.gw - 1);
						if (s5Data[(static_cast<size_t>(by) * grid.gw + bxNext) * 4u] <= 0.5f)
						{
							const int cl = codeAt(x - 1, y);
							const int cr = codeAt(x + 1, y);
							const int cu = codeAt(x, y - 1);
							const int cd = codeAt(x, y + 1);
							const int cru = codeAt(x + 1, y - 1);
							const int crd = codeAt(x + 1, y + 1);
							const int adx = std::abs(cr - cc);
							const int d2x = std::abs(cr - 2 * cc + cl);
							const int d2y = std::abs(cd - 2 * cc + cu);
							const int ady0 = std::abs(cd - cu);
							const int ady1 = std::abs(crd - cru);
							if (adx >= 1 && adx <= 8 && (std::max)(d2x, d2y) <= adx && ady0 <= 4 && ady1 <= 4)
								++expD1[adx - 1];
						}
					}
				}
			}

			// Also cross-verify CodingEvidence::ComputeGpuForensicReference + UnpackGpuForensics!
			std::vector<float> cpuRefPacked;
			VpUnit::CodingEvidence::ComputeGpuForensicReference(lumaMsb.data(), W, W, H, B,
				pic.left, pic.top, pic.right, pic.bottom, s5Data.data(), grid.gw, grid.gh, cpuRefPacked);
			VpUnit::CodingEvidence::GpuFrameSummary cpuRefSum{};
			Assert::IsTrue(VpUnit::CodingEvidence::UnpackGpuForensics(
				cpuRefPacked.data(), cpuRefPacked.size(), static_cast<uint64_t>(W) * H, cpuRefSum));

			// Bit-for-bit equality across all 1024 histogram bins, 8 smooth-step bins, and 16 MSB-LSB contingency cells!
			for (size_t b = 0; b < 1024u; ++b)
			{
				Assert::AreEqual(expHist[b], sumEntry.summary.hist10[b]);
				Assert::AreEqual(expHist[b], cpuRefSum.hist10[b]);
			}
			for (size_t d = 0; d < 8u; ++d)
			{
				Assert::AreEqual(expD1[d], sumEntry.summary.smoothD1Counts[d]);
				Assert::AreEqual(expD1[d], cpuRefSum.smoothD1Counts[d]);
			}
			for (size_t q = 0; q < 4u; ++q)
				for (size_t r = 0; r < 4u; ++r)
				{
					Assert::AreEqual(expMsbLsb[q][r], sumEntry.summary.msbLsbTable[q][r]);
					Assert::AreEqual(expMsbLsb[q][r], cpuRefSum.msbLsbTable[q][r]);
				}

			// Letterbox bars (code 502) contributed ZERO counts!
			Assert::AreEqual(uint32_t(0), sumEntry.summary.hist10[502], L"letterbox bars outside re_rect_lo..re_rect_hi must contribute 0");

			// AUD02-T19: verify overlay-mask exclusion on the REAL GPU forensic shaders
			// (ForensicAccumHeaderGlsl + ForensicAccumBodyGlsl + ForensicReduceBodyGlsl) via VpvGpu::Pass,
			// testing both masked re_s5.x = 1.0f (including a block-edge pixel at x = 64 for x + 1 neighbor masking)
			// and a same-input GPU negative control with re_s5.x = 0.0f.
			{
				std::vector<uint16_t> lumaWithOsd = lumaMsb;
				// Block (bx=4, by=12) covers x in [64, 79], y in [192, 207].
				lumaWithOsd[static_cast<size_t>(200) * W + 64] = static_cast<uint16_t>(503u << 6);
				lumaWithOsd[static_cast<size_t>(200) * W + 70] = static_cast<uint16_t>(503u << 6);
				lumaWithOsd[static_cast<size_t>(200) * W + 72] = static_cast<uint16_t>(504u << 6);

				pl_tex osdTapTex = makeTex(W, H, r16, true, lumaWithOsd.data());
				ScopedTex osdTapGuard{ gpu, &osdTapTex };
				pl_tex osdExtTex = makeTex(W, H, r16, true, nullptr);
				ScopedTex osdExtGuard{ gpu, &osdExtTex };
				pl_tex partialTex = makeTex(VpUnit::CodingEvidence::kForensicTexWidth,
					VpUnit::CodingEvidence::kForensicPartialGroups, rgba32f, true, nullptr);
				ScopedTex partialGuard{ gpu, &partialTex };
				pl_tex outForensicTex = makeTex(VpUnit::CodingEvidence::kForensicTexWidth, 1, rgba32f, true, nullptr);
				ScopedTex outForensicGuard{ gpu, &outForensicTex };
				Assert::IsNotNull(osdTapTex);
				Assert::IsNotNull(osdExtTex);
				Assert::IsNotNull(partialTex);
				Assert::IsNotNull(outForensicTex);
				Assert::IsTrue(VpLaneProducts::ExtendTap(dispatch, osdTapTex, osdExtTex, pic));

				const std::string fHdr = VpLaneProducts::RegionStatsKernel::ForensicAccumHeaderGlsl();
				const std::string fBody = VpLaneProducts::RegionStatsKernel::ForensicAccumBodyGlsl();
				const std::string rBody = VpLaneProducts::RegionStatsKernel::ForensicReduceBodyGlsl();
				const int lo[2] = { pic.left, pic.top };
				const int hi[2] = { pic.right, pic.bottom };
				const int block = B;
				const int gridSize[2] = { grid.gw, grid.gh };
				const int outSize[2] = { VpUnit::CodingEvidence::kForensicTexWidth,
					VpUnit::CodingEvidence::kForensicPartialGroups };
				constexpr size_t kForensicShmem = sizeof(uint32_t) * VpUnit::CodingEvidence::kForensicTotalWords;

				auto runGpuForensic = [&](const std::vector<float>& s5Grid, VpUnit::CodingEvidence::GpuFrameSummary& outSum) {
					pl_tex s5MaskTex = makeTex(grid.gw, grid.gh, rgba32f, false, s5Grid.data());
					ScopedTex s5MaskGuard{ gpu, &s5MaskTex };
					Assert::IsNotNull(s5MaskTex);

					const pl_shader_var fVars[5] = { { pl_var_ivec2("re_rect_lo"), lo, true },
						{ pl_var_ivec2("re_rect_hi"), hi, true }, { pl_var_int("re_block"), &block, true },
						{ pl_var_ivec2("re_grid"), gridSize, true }, { pl_var_ivec2("re_out_size"), outSize, true } };
					const pl_shader_desc fDesc[3] = { VpvGpu::Sampled("re_src", osdExtTex),
						VpvGpu::Sampled("re_s5_srv", s5MaskTex),
						VpvGpu::Storage("re_forensic_part", partialTex) };
					Assert::IsTrue(VpvGpu::Pass(dispatch,
						"VideoProcessor P16 forensic workgroup-LDS histogram and smooth-step lattice (overlay test)",
						fHdr, fBody.c_str(), fDesc, 3, fVars, 5, 8, 8, kForensicShmem, 16, 16, nullptr));

					const pl_shader_var rVars[1] = { { pl_var_ivec2("re_reduce_cfg"), outSize, true } };
					const pl_shader_desc rDesc[2] = { VpvGpu::Sampled("re_forensic_part_srv", partialTex),
						VpvGpu::Storage("re_forensic_out", outForensicTex) };
					Assert::IsTrue(VpvGpu::Pass(dispatch,
						"VideoProcessor P16 forensic workgroup reduction (overlay test)",
						std::string(), rBody.c_str(), rDesc, 2, rVars, 1, 2, 1, 0, 256, 1, nullptr));

					pl_gpu_finish(gpu);
					std::vector<float> gpuPacked(static_cast<size_t>(VpUnit::CodingEvidence::kForensicTexWidth) * 4u, 0.0f);
					pl_tex_transfer_params dlForensic{};
					dlForensic.tex = outForensicTex;
					dlForensic.ptr = gpuPacked.data();
					Assert::IsTrue(pl_tex_download(gpu, &dlForensic));
					Assert::IsTrue(VpUnit::CodingEvidence::UnpackGpuForensics(
						gpuPacked.data(), gpuPacked.size(), static_cast<uint64_t>(W) * H, outSum));
				};

				auto assertMatchesCpuRef = [&](const std::vector<float>& s5Grid, const VpUnit::CodingEvidence::GpuFrameSummary& gpuSum) {
					std::vector<float> refPacked;
					VpUnit::CodingEvidence::ComputeGpuForensicReference(lumaWithOsd.data(), W, W, H, B,
						pic.left, pic.top, pic.right, pic.bottom, s5Grid.data(), grid.gw, grid.gh, refPacked);
					VpUnit::CodingEvidence::GpuFrameSummary refSum{};
					Assert::IsTrue(VpUnit::CodingEvidence::UnpackGpuForensics(
						refPacked.data(), refPacked.size(), static_cast<uint64_t>(W) * H, refSum));
					for (size_t b = 0; b < 1024u; ++b)
						Assert::AreEqual(refSum.hist10[b], gpuSum.hist10[b]);
					for (size_t d = 0; d < 8u; ++d)
						Assert::AreEqual(refSum.smoothD1Counts[d], gpuSum.smoothD1Counts[d]);
					for (size_t q = 0; q < 4u; ++q)
						for (size_t r = 0; r < 4u; ++r)
							Assert::AreEqual(refSum.msbLsbTable[q][r], gpuSum.msbLsbTable[q][r]);
				};

				// Positive GPU overlay-mask check: re_s5.x = 1.0f at block (4, 12) excludes all OSD codes.
				std::vector<float> s5Overlay = s5Data;
				s5Overlay[(static_cast<size_t>(12) * grid.gw + 4u) * 4u + 0u] = 1.0f;
				VpUnit::CodingEvidence::GpuFrameSummary gpuOverlaySum{};
				runGpuForensic(s5Overlay, gpuOverlaySum);
				assertMatchesCpuRef(s5Overlay, gpuOverlaySum);
				Assert::AreEqual(uint32_t(0), gpuOverlaySum.hist10[503],
					L"GPU forensic shader must exclude overlay-masked OSD code 503 when re_s5.x > 0.5");
				Assert::AreEqual(uint32_t(0), gpuOverlaySum.hist10[504],
					L"GPU forensic shader must exclude overlay-masked OSD code 504 when re_s5.x > 0.5");

				// Same-input GPU negative control: re_s5.x = 0.0f at block (4, 12) counts the exact OSD pixels.
				std::vector<float> s5Unmasked = s5Data;
				s5Unmasked[(static_cast<size_t>(12) * grid.gw + 4u) * 4u + 0u] = 0.0f;
				VpUnit::CodingEvidence::GpuFrameSummary gpuUnmaskedSum{};
				runGpuForensic(s5Unmasked, gpuUnmaskedSum);
				assertMatchesCpuRef(s5Unmasked, gpuUnmaskedSum);
				Assert::IsTrue(gpuUnmaskedSum.hist10[503] >= 2u,
					L"GPU negative control (re_s5.x = 0.0f) must count unmasked OSD code 503 pixels");
				Assert::IsTrue(gpuUnmaskedSum.hist10[504] >= 1u,
					L"GPU negative control (re_s5.x = 0.0f) must count unmasked OSD code 504 pixel");
			}

			// And BitDepthForensics cleanly detects EightBitMsbRep from the GPU readback summary despite the bars and OSD!
			const SourceIdentity::Forensics::CombBankResult cv = SourceIdentity::Forensics::EvaluateCombBank(sumEntry.summary.hist10);
			Assert::IsTrue(cv.detected);
			Assert::AreEqual(int(SourceIdentity::Forensics::BitDepthOrigin::EightBitMsbRep), int(cv.origin));

			SourceIdentity::Forensics::SmoothLatticeInput lat{};
			for (size_t d = 0; d < 8u; ++d)
				lat.d1Counts[d] = sumEntry.summary.smoothD1Counts[d];
			for (size_t q = 0; q < 4u; ++q)
				for (size_t r = 0; r < 4u; ++r)
					lat.msbLsbTable[q][r] = sumEntry.summary.msbLsbTable[q][r];
			const SourceIdentity::Forensics::SmoothLatticeResult sv =
				SourceIdentity::Forensics::EvaluateSmoothStepLattice(lat, cv.effectiveRungs);
			Assert::IsTrue(sv.msbRepDetected);

			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLog(plLog,
				"RegionStatsKernelFusedForensicHistogramAndSmoothLatticeMatchCpuAndExcludeBarsAndOverlays");
		}
	};
}
