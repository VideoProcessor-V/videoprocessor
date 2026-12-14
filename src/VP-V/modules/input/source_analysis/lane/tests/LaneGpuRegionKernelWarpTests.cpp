// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// 70b G3: the P11 region block statistics GPU kernel (RegionStatsKernel) on the libplacebo WARP device
// (TargetLutGpuFixture; WARP unless VP_TEST_GPU=hardware): equal to the CPU float mirror StatsBlock<float> on a ramp+noise
// luma with a letterbox rect, the lane form (SkeletonGpuDispatcher::Dispatch) equal to the live form (the same kernel on the
// live buffers) bit for bit, the missing-P10 path (re_have_split 0) equal to the mirror without bands and visible through
// Fallbacks(), and the pass GLSL pinned by a fingerprint.
#include "pch.h"
#include <VP-V/tests/VpLutGpuTestSupport.h>
#include <VP-V/core/ProductGraph.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/modules/control/skeleton/SkeletonModule.h>
#include <VP-V/modules/control/skeleton/gpu/SkeletonGpuDispatcher.h>
#include <VP-V/modules/input/capture/SourcePlanes.h>
#include <VP-V/modules/input/source_analysis/lane/LaneGpuGrainKernel.h>
#include <VP-V/modules/input/source_analysis/lane/LaneGpuProducts.h>
#include <VP-V/modules/input/source_analysis/lane/LaneGpuRegionKernel.h>
#include <VP-V/modules/input/source_analysis/regions/CodingEvidence.h>
#include <VP-V/modules/input/source_analysis/regions/CodingEvidenceSummaryReadback.h>
#include <VP-V/modules/input/source_analysis/regions/RegionEvidence.h>
#include <VP-V/modules/input/source_analysis/regions/RegionEvidenceGlsl.h>
#include "../../regions/tests/RegionEvidenceSynthetic.h"
#include <VP-V/modules/repair/grain_split/GrainSplit.h>

#include <libplacebo/dispatch.h>
#include <libplacebo/shaders/custom.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace VideoProcessorTest
{
	namespace
	{
		using namespace VpSkeleton;
		using Vpv::Skeleton::SkeletonGpuDispatcher;
		using VpLaneProducts::RegionStatsKernel;

		constexpr int kW = 320, kH = 768;   // B = BlockSizeFor(768) = 16: inside the declaration's 16 px upper bound

		struct ScopedPlTex
		{
			pl_gpu gpu = nullptr;
			pl_tex tex = nullptr;
			ScopedPlTex() = default;
			ScopedPlTex(pl_gpu g, pl_tex t) : gpu(g), tex(t) {}
			~ScopedPlTex() { Reset(); }
			ScopedPlTex(const ScopedPlTex&) = delete;
			ScopedPlTex& operator=(const ScopedPlTex&) = delete;
			void Reset()
			{
				if (gpu && tex)
					pl_tex_destroy(gpu, &tex);
				tex = nullptr;
			}
		};

		struct ScopedRegionHost
		{
			const void* host = nullptr;
			explicit ScopedRegionHost(const void* h) : host(h) {}
			~ScopedRegionHost()
			{
				if (!host) return;
				Vpv::Capture::SourcePlanes::Forget(host);
				VpUnit::CodingEvidence::GpuRegistry::Instance().ClearHost(host);
				VpUnit::CodingEvidence::SummaryRegistry::Instance().ClearHost(host);
			}
			ScopedRegionHost(const ScopedRegionHost&) = delete;
			ScopedRegionHost& operator=(const ScopedRegionHost&) = delete;
		};

		template <class T>
		std::vector<T> Download(pl_gpu gpu, pl_tex tex, int comps)
		{
			std::vector<T> v(size_t(tex->params.w) * tex->params.h * comps);
			pl_tex_transfer_params d{};
			d.tex = tex;
			d.ptr = v.data();
			Assert::IsTrue(pl_tex_download(gpu, &d), L"download failed");
			return v;
		}

		bool CopyPass(pl_dispatch dispatch, pl_tex src, pl_tex dst)
		{
			pl_shader_desc desc[2]{};
			desc[0].desc.name = "t_src";
			desc[0].desc.type = PL_DESC_SAMPLED_TEX;
			desc[0].binding.object = src;
			desc[0].binding.sample_mode = PL_TEX_SAMPLE_NEAREST;
			desc[1].desc.name = "t_dst";
			desc[1].desc.type = PL_DESC_STORAGE_IMG;
			desc[1].desc.access = PL_DESC_ACCESS_WRITEONLY;
			desc[1].binding.object = dst;
			pl_custom_shader c{};
			c.description = "P11 kernel test copy";
			c.body = "ivec2 p = ivec2(gl_GlobalInvocationID.xy);\n"
			         "if (p.x >= textureSize(t_src, 0).x || p.y >= textureSize(t_src, 0).y) return;\n"
			         "imageStore(t_dst, p, texelFetch(t_src, p, 0));\n";
			c.input = PL_SHADER_SIG_NONE;
			c.output = PL_SHADER_SIG_NONE;
			c.descriptors = desc;
			c.num_descriptors = 2;
			c.compute = true;
			c.compute_group_size[0] = 8;
			c.compute_group_size[1] = 8;
			pl_shader sh = pl_dispatch_begin(dispatch);
			if (!pl_shader_custom(sh, &c))
			{
				pl_dispatch_abort(dispatch, &sh);
				return false;
			}
			pl_dispatch_compute_params p{};
			p.shader = &sh;
			p.dispatch_size[0] = (src->params.w + 7) / 8;
			p.dispatch_size[1] = (src->params.h + 7) / 8;
			p.dispatch_size[2] = 1;
			return pl_dispatch_compute(dispatch, &p);
		}

		// A P10 stand-in with the real Compact layout (the declaration of SkeletonProducts(true)): the test fills its block
		// texture itself; the kernel only owns the allocation.
		class P10Stand : public VpLaneProducts::IProductKernel
		{
		public:
			ProductId Product() const override { return kP10GrainSplit; }
			ProductTexLayout Layout(Dims d) const override
			{
				const RegionEvidence::Grid g = RegionEvidence::MakeGrid(int(d.width), int(d.height), RegionEvidence::BlockSizeFor(int(d.height)));
				ProductTexLayout l;
				TexTerm a;
				a.fmt = TexFormat::RG16F;
				TexTerm b;
				b.fmt = TexFormat::RG16;
				TexTerm c;
				c.shift = 4;
				c.fmt = TexFormat::RGBA32F;
				c.absW = uint32_t(g.gw);
				c.absH = uint32_t(g.gh);
				l.terms.push_back(a);
				l.terms.push_back(b);
				l.terms.push_back(c);
				return l;
			}
			uint32_t Steps(Dims) const override { return VpLaneProducts::kP10SplitterSteps; }
			bool NeedsTap() const override { return false; }
			bool Step(VpLaneProducts::KernelContext&, uint32_t) override { return true; }
			void Release(pl_gpu) override {}
		};

		struct FrameData
		{
			std::vector<uint16_t> codes;
			std::vector<float> luma;
			std::vector<float> compactBlocks;   // (N, e3, e1, e2) per block, as P10 Compact stores them
			std::vector<float> bands;           // (e1, e2, e3, N) per block, as the stats pass reads them
			RegionEvidence::Rect pic;
			RegionEvidence::Grid grid;
		};

		FrameData MakeFrame()
		{
			FrameData f;
			const int B = RegionEvidence::BlockSizeFor(kH);
			f.grid = RegionEvidence::MakeGrid(kW, kH, B);
			f.pic.left = 0;
			f.pic.top = 96;
			f.pic.right = kW;
			f.pic.bottom = 672;   // letterbox; even edges: P4's half-plane rect maps back exactly
			f.codes.assign(size_t(kW) * kH, 64);
			uint32_t seed = 12345u;
			for (int y = f.pic.top; y < f.pic.bottom; ++y)
				for (int x = f.pic.left; x < f.pic.right; ++x)
				{
					seed = seed * 1664525u + 1013904223u;
					int v = 120 + (x * 2) % 600 + (y / 4) % 90 + int((seed >> 24) % 9u);
					if (x >= 200 && y >= 300 && y < 360)
						v = 800;                                 // a bright step
					f.codes[size_t(y) * kW + x] = uint16_t((std::min)(v, 940));
				}
			f.luma.resize(f.codes.size());
			for (size_t i = 0; i < f.codes.size(); ++i)
				f.luma[i] = float(f.codes[i]);
			const size_t n = f.grid.Count();
			f.compactBlocks.assign(n * 4, 0.0f);
			f.bands.assign(n * 4, 0.0f);
			for (size_t i = 0; i < n; ++i)
			{
				const float N = 1.0f + float(i % 7u) * 0.5f, e3 = 2.0f + float(i % 5u), e1 = 100.0f + float(i % 13u) * 3.0f,
				            e2 = 50.0f + float(i % 11u) * 2.0f;
				f.compactBlocks[i * 4 + 0] = N;
				f.compactBlocks[i * 4 + 1] = e3;
				f.compactBlocks[i * 4 + 2] = e1;
				f.compactBlocks[i * 4 + 3] = e2;
				f.bands[i * 4 + 0] = e1;
				f.bands[i * 4 + 1] = e2;
				f.bands[i * 4 + 2] = e3;
				f.bands[i * 4 + 3] = N;
			}
			return f;
		}

		SourceFrameView ViewOf(const FrameData& f, uint64_t seq)
		{
			SourceFrameView v;
			v.seq = seq;
			v.luma = f.codes.data();
			v.width = uint32_t(kW);
			v.height = uint32_t(kH);
			v.strideSamples = uint32_t(kW);
			v.msbShift = 6;
			return v;
		}

		namespace P16Gate
		{
			// The ONE place these tests declare a (kCodingEvidence, Gpu) consumer: a graph consumer that reads P16, with P16 planned as a
			// GPU lane product (Products.h declares P16 Backend::GpuCompute). No such reader: the graph has no P16 node. If the fix reads
			// the demand through another existing query, only this function changes.
			inline void DeclareGpuCodingConsumer(ConsumerDecl& c, TierPlan& plan, bool declared)
			{
				if (!declared)
					return;
				AddConsume(c, kCodingEvidence);
				TierEntry e;
				e.id = kCodingEvidence;
				e.backend = Backend::GpuCompute;
				e.grant = Grant::Lane;
				plan.entries.push_back(e);
			}
		}

		// Everything a P11 run needs: the dispatcher with the P10 stand-in and the real P11 kernel, the P11 / P10 nodes, the
		// P10 band texture, a P4 record carrying the letterbox rect.
		struct Rig
		{
			TargetLutGpuFixture fixture;
			std::unique_ptr<SkeletonGpuDispatcher> disp;
			RegionStatsKernel* kernel = nullptr;
			Registry reg = VpLaneProducts::TapFormProducts(SkeletonProducts(true));
			Graph graph;
			TierPlan plan;
			Dims dims{ uint32_t(kW), uint32_t(kH) };
			FrameData frame = MakeFrame();
			std::vector<uint8_t> p4 = std::vector<uint8_t>(VpLaneProducts::kStatsBytes, 0);
			pl_tex bandSrc = nullptr;

			~Rig()
			{
				if (bandSrc && fixture.Gpu())
					pl_tex_destroy(fixture.Gpu(), &bandSrc);
			}

			// gpuCodingConsumer: a (kCodingEvidence, Gpu) consumer is declared (CE-1: the fused pass makes P16 only then).
			void Init(bool gpuCodingConsumer = false)
			{
				Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
				disp.reset(new SkeletonGpuDispatcher(fixture.Gpu(), true));
				kernel = new RegionStatsKernel();
				disp->AddKernel(std::unique_ptr<VpLaneProducts::IProductKernel>(new P10Stand()));
				disp->AddKernel(std::unique_ptr<VpLaneProducts::IProductKernel>(kernel));
				ConsumerDecl c;
				c.id = 1;
				AddConsume(c, kP11RegionBlockStats);
				P16Gate::DeclareGpuCodingConsumer(c, plan, gpuCodingConsumer);
				GraphSettings gs;
				gs.dims = dims;
				gs.queueDepth = 4;
				gs.laneLead = 1;
				graph = BuildGraph(reg, std::vector<ConsumerDecl>{ c }, gs);
				for (ProductId id : { kP10GrainSplit, kP11RegionBlockStats })
				{
					TierEntry e;
					e.id = id;
					e.backend = Backend::GpuCompute;
					e.grant = Grant::Lane;
					plan.entries.push_back(e);
				}
				{ const bool cfgOk = disp->Configure(graph, reg, plan, dims); std::string why = disp->LastError(); for (const FallbackCatalog::Decision& fd : disp->Fallbacks()) if (fd.engaged) why += " | " + fd.id + ": " + fd.reason; Assert::IsTrue(cfgOk, (L"configure: " + std::wstring(why.begin(), why.end())).c_str()); }
				VpLaneProducts::SourceStatsRecord rec;
				rec.rectFound = 1;
				rec.rectX0 = uint32_t(frame.pic.left / 2);
				rec.rectY0 = uint32_t(frame.pic.top / 2);
				rec.rectX1 = uint32_t(frame.pic.right / 2);
				rec.rectY1 = uint32_t(frame.pic.bottom / 2);
				VpLaneProducts::WriteStatsRecord(rec, p4.data(), p4.size());
				pl_tex_params tp{};
				tp.w = frame.grid.gw;
				tp.h = frame.grid.gh;
				tp.format = PlTexBackend::FindFormat(fixture.Gpu(), TexFormat::RGBA32F);
				tp.sampleable = true;
				tp.initial_data = frame.compactBlocks.data();
				bandSrc = pl_tex_create(fixture.Gpu(), &tp);
				Assert::IsNotNull(bandSrc, L"band source texture");
				// P10's blocks (term 2) in ring slot 0 and live buffer 0.
				const VpLaneProducts::GpuProductTextures* t10 = disp->TexturesOf(kP10GrainSplit);
				Assert::IsNotNull(t10, L"P10 stand-in textures");
				Assert::IsTrue(CopyPass(disp->Dispatcher(), bandSrc, t10->Ring(0, 2)), L"fill the ring blocks");
				Assert::IsTrue(CopyPass(disp->Dispatcher(), bandSrc, t10->Live(0, 2)), L"fill the live blocks");
			}

			// A frame number whose P10 ring slot is 0 (the slot the test fills).
			uint64_t Seq() const { return uint64_t(NodeOf(kP10GrainSplit).ring) * 2u; }

			const Node& NodeOf(ProductId id) const
			{
				for (const Node& n : graph.nodes)
					if (n.id == id)
						return n;
				Assert::Fail(L"node not in the graph");
				return graph.nodes[0];
			}

			// The lane form: one Dispatch of the P11 job. `withP10`: P10's input is pinned (else missing).
			void RunLane(uint64_t seq, bool withP10)
			{
				const Node& n11 = NodeOf(kP11RegionBlockStats);
				SlotSet set10(kP10GrainSplit, uint16_t(NodeOf(kP10GrainSplit).ring), uint16_t(NodeOf(kP10GrainSplit).livePool));
				SlotSet set4(kP4SourceStats, 2, 1);
				LaneInputs pins;
				pins.count = n11.inputCount;
				for (size_t k = 0; k < n11.inputCount; ++k)
				{
					pins.liveIndex[k] = -1;
					pins.seqs[k] = seq;
					pins.sets[k] = nullptr;
					if (n11.inputs[k].product == kP10GrainSplit && withP10)
						pins.sets[k] = &set10;
					else if (n11.inputs[k].product == kP4SourceStats)
						pins.sets[k] = &set4;
				}
				const SourceFrameView view = ViewOf(frame, seq);
				LaneJobContext job;
				job.node = &n11;
				job.seq = seq;
				job.ringSlot = 0;
				job.inputs = &pins;
				for (size_t k = 0; k < n11.inputCount; ++k)
					if (n11.inputs[k].product == kP4SourceStats)
						job.inputData[k] = p4.data();
				job.source = &view;
				Assert::IsTrue(disp->Dispatch(job, 0, 1), L"the P11 lane chunk");
			}

			// The live form: the same kernel on the live buffers (the dispatcher's own DispatchLive needs a lane to find its
			// inputs; here they are named directly), the tap planes of the lane run.
			void RunLive(uint64_t seq, bool withP10)
			{
				VpLaneProducts::KernelContext c;
				c.gpu = fixture.Gpu();
				c.dispatch = disp->Dispatcher();
				c.id = kP11RegionBlockStats;
				c.seq = seq;
				c.dims = dims;
				c.live = true;
				c.tap = disp->TapOf(seq, false);
				c.extended = disp->TapOf(seq, true);
				c.picture = VpLaneProducts::PictureFromStats(p4.data(), p4.size(), kW, kH);
				const VpLaneProducts::GpuProductTextures* t11 = disp->TexturesOf(kP11RegionBlockStats);
				for (size_t t = 0; t < 6; ++t)
					c.out[t] = t11->Live(0, t);
				c.outCount = 6;
				c.inCount = 1;
				c.in[0].id = kP10GrainSplit;
				c.in[0].tex = disp->TexturesOf(kP10GrainSplit);
				c.in[0].live = 0;
				c.in[0].missing = !withP10;
				Assert::IsTrue(c.extended != nullptr, L"the lane run left the extended plane");
				Assert::IsTrue(kernel->Step(c, 0), L"the P11 live step");
			}

			std::vector<float> Out(bool live, size_t term) const
			{
				const VpLaneProducts::GpuProductTextures* t = disp->TexturesOf(kP11RegionBlockStats);
				return Download<float>(fixture.Gpu(), live ? t->Live(0, term) : t->Ring(0, term), 4);
			}
		};

		// Compare the six downloaded grids with the float mirror (the tolerances of RegionEvidenceWarpTests).
		void CompareToMirror(const std::vector<float> got[6], const FrameData& f, bool haveSplit, const char* label)
		{
			using RegionEvidence::Rect; using RegionEvidence::Externals; using RegionEvidence::StatsConstants; using RegionEvidence::VisibilityParams;
			using RegionEvidence::PictureOrFrame; using RegionEvidence::MakeStatsConstants; using RegionEvidence::StatsGridMirror;
			using RegionEvidence::kStatsChannels; using RegionEvidence::kMeanNits; using RegionEvidence::kMeanPq; using RegionEvidence::kVisibilityStat;
			using RegionEvidence::kOffLap; using RegionEvidence::kOffShare;
			const Rect pic = PictureOrFrame(f.pic, kW, kH);
			const Externals ex;
			const StatsConstants k = MakeStatsConstants(kW, kH, f.grid.B, pic, ex, haveSplit, VisibilityParams());
			std::vector<float> mirror;
			StatsGridMirror(k, f.luma.data(), haveSplit ? f.bands.data() : nullptr, mirror);
			int bad = 0, offFlips = 0, auxBad = 0;
			double worst = 0.0;
			for (size_t i = 0; i < f.grid.Count(); ++i)
			{
				for (int c = 0; c < kStatsChannels; ++c)
				{
					const double gv = got[c / 4][i * 4 + (c % 4)], ref = mirror[i * kStatsChannels + c];
					const bool trans = c == kMeanNits || c == kMeanPq || c == kVisibilityStat;
					const double err = std::fabs(gv - ref) / (std::max)(std::fabs(ref), 1.0);
					worst = (std::max)(worst, err);
					if (err > (trans ? 2e-3 : 1e-4))
					{
						// Only a block with a pixel inside the derived float32 threshold-uncertainty margin may flip.
						if (RegionSynth::IsDerivedOffEdgeBoundaryFlip(f.luma.data(), kW, kH, f.grid.B, pic, f.grid.gw, i, c, gv, ref))
							++offFlips;
						else
							++bad;
					}
				}
				for (int c = 0; c < 4; ++c)
					if (got[5][i * 4 + c] != 0.0f)
						++auxBad;
			}
			char msg[220];
			snprintf(msg, sizeof(msg), "P11_KERNEL %s blocks=%zu bad=%d off_flips=%d aux_bad=%d worst=%.2e\n", label, f.grid.Count(), bad,
				offFlips, auxBad, worst);
			Logger::WriteMessage(msg);
			Assert::IsTrue(bad == 0, (std::wstring(L"the kernel differs from the float mirror: ") + std::wstring(label, label + strlen(label))).c_str());
			Assert::IsTrue(auxBad == 0, L"the aux texel must be zeros");
		}
	}

	TEST_CLASS(LaneGpuRegionKernelWarpTests)
	{
	public:
		// (a) The lane kernel equals StatsBlock<float> on a ramp+noise luma with a letterbox picture rect, with bands.
		BEGIN_TEST_METHOD_ATTRIBUTE(KernelMatchesTheFloatMirror)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(KernelMatchesTheFloatMirror)
		{
			Rig r;
			r.Init();
			r.RunLane(r.Seq(), true);
			std::vector<float> got[6];
			for (size_t t = 0; t < 6; ++t)
				got[t] = r.Out(false, t);
			CompareToMirror(got, r.frame, true, "bands");
			Assert::IsTrue(r.kernel->BandsUsed(), L"the bands were bound");
			const auto fb = r.kernel->Fallbacks();
			bool bandsEngaged = true, displayEngaged = false;
			for (const auto& d : fb)
			{
				if (d.id == "region_stats_bands") bandsEngaged = d.engaged;
				if (d.id == "region_stats_display") displayEngaged = d.engaged;
			}
			Assert::IsFalse(bandsEngaged, L"no bands fallback while P10 is present");
			Assert::IsTrue(displayEngaged, L"display facts: defaults is shown until the light level unit supplies them");
			r.kernel->SetDisplayFacts(0, 100.0, RegionEvidence::VisibilityParams());
			for (const auto& d : r.kernel->Fallbacks())
				if (d.id == "region_stats_display")
					Assert::IsFalse(d.engaged, L"released once the facts are supplied");
		}

		// (b) The lane form (SkeletonGpuDispatcher::Dispatch) equals the live form (the same kernel, live buffers), bit for bit.
		BEGIN_TEST_METHOD_ATTRIBUTE(LaneEqualsLive)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LaneEqualsLive)
		{
			Rig r;
			r.Init();
			r.RunLane(r.Seq(), true);
			r.RunLive(r.Seq(), true);
			for (size_t t = 0; t < 6; ++t)
			{
				const std::vector<float> lane = r.Out(false, t), live = r.Out(true, t);
				Assert::IsTrue(lane.size() == live.size() && std::memcmp(lane.data(), live.data(), lane.size() * sizeof(float)) == 0,
					L"lane == live, bit for bit");
			}
		}

		// (c) No P10: re_have_split = 0, the documented reduced result (the mirror without bands: kNoGrain, N = -1), and the
		// visible "P11 without bands" fallback; lane and live agree there too.
		BEGIN_TEST_METHOD_ATTRIBUTE(MissingBandsGiveTheReducedResultAndAFallback)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(MissingBandsGiveTheReducedResultAndAFallback)
		{
			Rig r;
			r.Init();
			r.RunLane(r.Seq(), false);
			std::vector<float> got[6];
			for (size_t t = 0; t < 6; ++t)
				got[t] = r.Out(false, t);
			CompareToMirror(got, r.frame, false, "no_bands");
			Assert::IsFalse(r.kernel->BandsUsed(), L"no bands bound");
			bool engaged = false;
			for (const auto& d : r.kernel->Fallbacks())
				if (d.id == "region_stats_bands")
				{
					engaged = d.engaged;
					Assert::IsTrue(d.reason.find("P11 without bands") != std::string::npos, L"the reason names the fallback");
				}
			Assert::IsTrue(engaged, L"P11 without bands is visible");
			r.RunLive(r.Seq(), false);
			for (size_t t = 0; t < 6; ++t)
			{
				const std::vector<float> lane = r.Out(false, t), live = r.Out(true, t);
				Assert::IsTrue(std::memcmp(lane.data(), live.data(), lane.size() * sizeof(float)) == 0, L"lane == live without bands");
			}
		}

		// W23-B3 M2#9 (15c C3): RegionStatsKernel populates re_s2.xyz = (e1, e2, e3) and re_s4.w = N matching independent
		// CPU GrainSplit::Compute in BOTH P10 Compact (3-term, term 2) and P10 Full (2-term, term 1) storage modes;
		// ExtractP11BandTextures extracts valid s2/s4 from GpuProductTextures and standalone handles; missing P10 negative
		// control sets !BandsUsed(), non-empty BandsWhy(), re_s2.xyz == 0, and re_s4.w == -1.
		BEGIN_TEST_METHOD_ATTRIBUTE(P11BandEnergyMatchesCpuInCompactAndFullModes)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(P11BandEnergyMatchesCpuInCompactAndFullModes)
		{
			const int B = RegionEvidence::BlockSizeFor(kH);
			const RegionEvidence::Grid grid = RegionEvidence::MakeGrid(kW, kH, B);
			const Dims dims{ uint32_t(kW), uint32_t(kH) };

			// Synthetic structured + grain 10-bit frame (full-frame picture rect so extended tap == frame).
			std::vector<uint16_t> codes(size_t(kW) * kH, 64u);
			GrainSplit::Plane cpuPlane(kW, kH);
			uint32_t seed = 0x51C3A7D9u;
			for (int y = 0; y < kH; ++y)
				for (int x = 0; x < kW; ++x)
				{
					seed = seed * 1664525u + 1013904223u;
					const int grain = int((seed >> 24) % 33u) - 16;
					const double struc = 420.0 + 110.0 * std::sin(6.283185307 * x / 53.0) * std::cos(6.283185307 * y / 71.0)
						+ 38.0 * std::sin(6.283185307 * (x + y) / 9.5) + ((x >= 140 && x < 240 && y >= 260 && y < 440) ? 140.0 : 0.0);
					const int code = (std::min)(940, (std::max)(64, int(std::lround(struc)) + grain));
					codes[size_t(y) * kW + x] = uint16_t(code);
					cpuPlane.at(x, y) = double(code);
				}

			const GrainSplit::Split cpuSplit = GrainSplit::Compute(cpuPlane, double(B) / 16.0, B, GrainSplit::Params());
			Assert::AreEqual(grid.Count(), cpuSplit.e1.size(), L"CPU split e1 block count");
			Assert::AreEqual(grid.Count(), cpuSplit.N.size(), L"CPU split N block count");
			double maxCpuE1 = 0.0, maxCpuE2 = 0.0, maxCpuE3 = 0.0, maxCpuN = 0.0;
			for (size_t i = 0; i < grid.Count(); ++i)
			{
				maxCpuE1 = (std::max)(maxCpuE1, cpuSplit.e1[i]);
				maxCpuE2 = (std::max)(maxCpuE2, cpuSplit.e2[i]);
				maxCpuE3 = (std::max)(maxCpuE3, cpuSplit.e3[i]);
				maxCpuN = (std::max)(maxCpuN, cpuSplit.N[i]);
			}
			Assert::IsTrue(maxCpuE1 > 10.0 && maxCpuE2 > 10.0 && maxCpuE3 > 10.0 && maxCpuN > 10.0,
				L"non-vacuous synthetic frame has strong band energies and grain level");

			std::vector<uint8_t> p4(VpLaneProducts::kStatsBytes, 0);
			{
				VpLaneProducts::SourceStatsRecord rec;
				rec.rectFound = 1;
				rec.rectX0 = 0;
				rec.rectY0 = 0;
				rec.rectX1 = uint32_t(kW / 2);
				rec.rectY1 = uint32_t(kH / 2);
				VpLaneProducts::WriteStatsRecord(rec, p4.data(), p4.size());
			}

			std::vector<float> compactS2, compactS4;
			const GrainSplit::Storage modes[2] = { GrainSplit::Storage::Compact, GrainSplit::Storage::Full };
			for (GrainSplit::Storage storage : modes)
			{
				const bool compact = (storage == GrainSplit::Storage::Compact);
				TargetLutGpuFixture fixture;
				Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
				SkeletonGpuDispatcher disp(fixture.Gpu(), true);
				auto* grainKernel = new VpLaneProducts::GrainSplitKernel(storage);
				auto* regionKernel = new RegionStatsKernel();
				disp.AddKernel(std::unique_ptr<VpLaneProducts::IProductKernel>(grainKernel));
				disp.AddKernel(std::unique_ptr<VpLaneProducts::IProductKernel>(regionKernel));

				const Registry reg = VpLaneProducts::TapFormProducts(SkeletonProducts(compact));
				ConsumerDecl c;
				c.id = 1;
				AddConsume(c, kP11RegionBlockStats);
				GraphSettings gs;
				gs.dims = dims;
				gs.queueDepth = 4;
				gs.laneLead = 1;
				const Graph graph = BuildGraph(reg, std::vector<ConsumerDecl>{ c }, gs);
				TierPlan plan;
				for (ProductId id : { kP10GrainSplit, kP11RegionBlockStats })
				{
					TierEntry e;
					e.id = id;
					e.backend = Backend::GpuCompute;
					e.grant = Grant::Lane;
					plan.entries.push_back(e);
				}
				Assert::IsTrue(disp.Configure(graph, reg, plan, dims), L"dispatcher configure succeeded");
				Assert::IsTrue(grainKernel->Granted() == storage, L"requested P10 storage mode granted");

				const VpLaneProducts::GpuProductTextures* t10 = disp.TexturesOf(kP10GrainSplit);
				const VpLaneProducts::GpuProductTextures* t11 = disp.TexturesOf(kP11RegionBlockStats);
				Assert::IsNotNull(t10, L"P10 textures allocated");
				Assert::IsNotNull(t11, L"P11 textures allocated");
				Assert::AreEqual(compact ? size_t(3) : size_t(2), grainKernel->Layout(dims).terms.size(), L"P10 Compact has 3 terms, Full has 2 terms");
				Assert::IsTrue(compact ? (t10->Ring(0, 2) != nullptr) : (t10->Ring(0, 2) == nullptr && t10->Ring(0, 1) != nullptr),
					L"P10 Compact exposes term 2 blocks while Full exposes term 1 blocks only");

				const Node* n10 = nullptr;
				const Node* n11 = nullptr;
				for (const Node& n : graph.nodes)
				{
					if (n.id == kP10GrainSplit) n10 = &n;
					if (n.id == kP11RegionBlockStats) n11 = &n;
				}
				Assert::IsNotNull(n10);
				Assert::IsNotNull(n11);

				const uint64_t seq = uint64_t(n10->ring) * 2u;
				SourceFrameView view;
				view.seq = seq;
				view.luma = codes.data();
				view.width = uint32_t(kW);
				view.height = uint32_t(kH);
				view.strideSamples = uint32_t(kW);
				view.msbShift = 6;

				// 1. Run P10 GrainSplitKernel in this storage mode into ring slot 0.
				LaneJobContext job10;
				job10.node = n10;
				job10.seq = seq;
				job10.ringSlot = 0;
				job10.source = &view;
				const uint32_t steps10 = VpLaneProducts::StepsFor(kP10GrainSplit, dims);
				for (uint32_t s = 0; s < steps10; ++s)
					Assert::IsTrue(disp.Dispatch(job10, s, steps10), L"P10 grain split dispatch step");

				// 2. Run P11 RegionStatsKernel consuming P10 from ring slot 0.
				auto runP11 = [&](bool withP10) {
					SlotSet set10(kP10GrainSplit, uint16_t(n10->ring), uint16_t(n10->livePool));
					SlotSet set4(kP4SourceStats, 2, 1);
					LaneInputs pins;
					pins.count = n11->inputCount;
					for (size_t k = 0; k < n11->inputCount; ++k)
					{
						pins.liveIndex[k] = -1;
						pins.seqs[k] = seq;
						pins.sets[k] = nullptr;
						if (n11->inputs[k].product == kP10GrainSplit && withP10)
							pins.sets[k] = &set10;
						else if (n11->inputs[k].product == kP4SourceStats)
							pins.sets[k] = &set4;
					}
					LaneJobContext job11;
					job11.node = n11;
					job11.seq = seq;
					job11.ringSlot = 0;
					job11.inputs = &pins;
					for (size_t k = 0; k < n11->inputCount; ++k)
						if (n11->inputs[k].product == kP4SourceStats)
							job11.inputData[k] = p4.data();
					job11.source = &view;
					Assert::IsTrue(disp.Dispatch(job11, 0, 1), L"P11 region stats dispatch");
				};

				runP11(true);
				Assert::IsTrue(regionKernel->BandsUsed(), L"P11 bound P10 bands in this storage mode");
				Assert::IsTrue(regionKernel->BandsWhy().empty(), L"no bands fallback reason when P10 bound");

				const std::vector<float> s2 = Download<float>(fixture.Gpu(), t11->Ring(0, VpLaneProducts::kP11BandEnergyTerm), 4);
				const std::vector<float> s4 = Download<float>(fixture.Gpu(), t11->Ring(0, VpLaneProducts::kP11CoverageTerm), 4);
				Assert::AreEqual(grid.Count() * 4u, s2.size());
				Assert::AreEqual(grid.Count() * 4u, s4.size());

				// Derived storage-precision bounds:
				// - e1, e2, e3 (re_s2.xyz) are pure float32 (rg32f/rgba32f intermediates and blocks) across 16x16 = 256
				//   squared samples + separable Gaussian + bilinear V3LowAt: relative error bound <= 5e-4 (mean <= 1e-4).
				// - N (re_s4.w) passes through GrainSplitGpu's LEVEL 3-mantissa-bit log-float histogram (>> 20 | 1<<19),
				//   whose half-bin quantization width is 1/32 = 3.125% (tightened here to < 2.5e-2 max, < 5e-3 mean).
				double worstBandRel = 0.0, sumBandRel = 0.0;
				double worstNRel = 0.0, sumNRel = 0.0;
				for (size_t i = 0; i < grid.Count(); ++i)
				{
					const double refs[4] = { cpuSplit.e1[i], cpuSplit.e2[i], cpuSplit.e3[i], cpuSplit.N[i] };
					const double gots[4] = { s2[i * 4 + 0], s2[i * 4 + 1], s2[i * 4 + 2], s4[i * 4 + 3] };
					for (int ch = 0; ch < 3; ++ch)
					{
						const double rel = std::fabs(gots[ch] - refs[ch]) / (std::max)(std::fabs(refs[ch]), 1.0);
						worstBandRel = (std::max)(worstBandRel, rel);
						sumBandRel += rel;
					}
					const double relN = std::fabs(gots[3] - refs[3]) / (std::max)(std::fabs(refs[3]), 1.0);
					worstNRel = (std::max)(worstNRel, relN);
					sumNRel += relN;
				}
				const double meanBandRel = sumBandRel / double(grid.Count() * 3u);
				const double meanNRel = sumNRel / double(grid.Count());
				char msg[220];
				snprintf(msg, sizeof(msg), "P11_BAND_PARITY mode=%s worstBandRel=%.4e meanBandRel=%.4e worstNRel=%.4e meanNRel=%.4e\n",
					compact ? "compact" : "full", worstBandRel, meanBandRel, worstNRel, meanNRel);
				Logger::WriteMessage(msg);
				Assert::IsTrue(worstBandRel < 5e-4 && meanBandRel < 1e-4,
					L"P11 re_s2.(e1,e2,e3) match CPU GrainSplit::Compute within derived float32 precision");
				Assert::IsTrue(worstNRel < 2.5e-2 && meanNRel < 5e-3,
					L"P11 re_s4.N matches CPU GrainSplit::Compute within LEVEL log-histogram quantization");

				if (compact)
				{
					compactS2 = s2;
					compactS4 = s4;
				}
				else
				{
					double maxModeDiff = 0.0;
					for (size_t i = 0; i < grid.Count(); ++i)
					{
						for (int ch = 0; ch < 3; ++ch)
							maxModeDiff = (std::max)(maxModeDiff, double(std::fabs(s2[i * 4 + ch] - compactS2[i * 4 + ch])));
						maxModeDiff = (std::max)(maxModeDiff, double(std::fabs(s4[i * 4 + 3] - compactS4[i * 4 + 3])));
					}
					// Both Compact and Full store P10 blocks in rgba32f, so P11 band energies agree to float32 precision.
					Assert::IsTrue(maxModeDiff < 1e-5, L"Compact and Full P10 produce identical P11 band energies");
				}

				// 3. ExtractP11BandTextures works from both GpuProductTextures and standalone handles (and fails closed when !Ok).
				{
					AcquireResult laneRes;
					laneRes.status = AcquireStatus::Reused;
					laneRes.gpu.resource = const_cast<void*>(static_cast<const void*>(t11->Ring(0, 0)));
					laneRes.gpu.textureSet = t11;
					laneRes.gpu.index = 0;
					laneRes.gpu.ringSlot = true;
					const VpLaneProducts::P11BandTextures laneBt = VpLaneProducts::ExtractP11BandTextures(laneRes);
					Assert::IsTrue(laneBt.s2 == t11->Ring(0, VpLaneProducts::kP11BandEnergyTerm), L"ExtractP11BandTextures lane s2");
					Assert::IsTrue(laneBt.s4 == t11->Ring(0, VpLaneProducts::kP11CoverageTerm), L"ExtractP11BandTextures lane s4");

					AcquireResult standRes;
					standRes.status = AcquireStatus::FilledAtRead;
					standRes.gpu.resource = const_cast<void*>(static_cast<const void*>(t11->Ring(0, VpLaneProducts::kP11BandEnergyTerm)));
					standRes.gpu.view = const_cast<void*>(static_cast<const void*>(t11->Ring(0, VpLaneProducts::kP11CoverageTerm)));
					const VpLaneProducts::P11BandTextures standBt = VpLaneProducts::ExtractP11BandTextures(standRes);
					Assert::IsTrue(standBt.s2 == t11->Ring(0, VpLaneProducts::kP11BandEnergyTerm), L"ExtractP11BandTextures standalone s2");
					Assert::IsTrue(standBt.s4 == t11->Ring(0, VpLaneProducts::kP11CoverageTerm), L"ExtractP11BandTextures standalone s4");

					AcquireResult badRes;
					badRes.status = AcquireStatus::Unavailable;
					badRes.cause = AcquireCause::NoOwnerFill;
					const VpLaneProducts::P11BandTextures badBt = VpLaneProducts::ExtractP11BandTextures(badRes);
					Assert::IsNull(badBt.s2, L"ExtractP11BandTextures unavailable -> null s2");
					Assert::IsNull(badBt.s4, L"ExtractP11BandTextures unavailable -> null s4");
				}

				// 4. Same-input negative control: missing P10 sets !BandsUsed(), non-empty BandsWhy(), re_s2.xyz == 0, re_s4.w == -1.
				runP11(false);
				Assert::IsFalse(regionKernel->BandsUsed(), L"missing P10 sets !BandsUsed()");
				Assert::IsFalse(regionKernel->BandsWhy().empty(), L"missing P10 records visible BandsWhy()");
				const std::vector<float> noS2 = Download<float>(fixture.Gpu(), t11->Ring(0, VpLaneProducts::kP11BandEnergyTerm), 4);
				const std::vector<float> noS4 = Download<float>(fixture.Gpu(), t11->Ring(0, VpLaneProducts::kP11CoverageTerm), 4);
				double maxDeltaFromWithP10 = 0.0;
				for (size_t i = 0; i < grid.Count(); ++i)
				{
					Assert::AreEqual(0.0f, noS2[i * 4 + 0], 0.0f, L"missing P10 writes re_s2.x == 0");
					Assert::AreEqual(0.0f, noS2[i * 4 + 1], 0.0f, L"missing P10 writes re_s2.y == 0");
					Assert::AreEqual(0.0f, noS2[i * 4 + 2], 0.0f, L"missing P10 writes re_s2.z == 0");
					Assert::AreEqual(-1.0f, noS4[i * 4 + 3], 0.0f, L"missing P10 writes re_s4.w == -1");
					maxDeltaFromWithP10 = (std::max)(maxDeltaFromWithP10, double(std::fabs(s2[i * 4 + 0] - noS2[i * 4 + 0])));
				}
				Assert::IsTrue(maxDeltaFromWithP10 > 10.0, L"negative control: missing P10 diverges materially from with-P10 re_s2");
			}
		}

		// W5-4b (G4 / P-09):
		//   1. Fused P11+P16 pass stays strictly within D3D11 cs_5_0's 8-UAV hardware ceiling (6 P11 + 2 P16 = 8 imageStore UAVs).
		//   2. Pure P11 Layout (6 terms), HeaderGlsl, BodyGlsl, PassFingerprint, and re_s0..re_s5 outputs remain 100% invariant.
		//   3. Single-pass cross-publish guarantees gpuPassCount == 1 regardless of P11-first or P16-first Acquire order
		//      (negative control: when P11 declines, kCodingEvidence declines visibly naming the cause).
		BEGIN_TEST_METHOD_ATTRIBUTE(FusedPassRespectsEightUavCeilingAndCrossPublishesSinglePass)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(FusedPassRespectsEightUavCeilingAndCrossPublishesSinglePass)
		{
			auto countImageStores = [](const std::string& glsl) -> size_t {
				size_t count = 0;
				for (size_t pos = glsl.find("imageStore("); pos != std::string::npos; pos = glsl.find("imageStore(", pos + 11))
					++count;
				return count;
			};
			Assert::AreEqual(size_t(6), countImageStores(RegionStatsKernel::BodyGlsl()), L"pure P11 body writes 6 UAVs (u0..u5)");
			const size_t fusedUavs = countImageStores(RegionStatsKernel::FusedBodyGlsl());
			Assert::AreEqual(size_t(8), fusedUavs, L"fused P11+P16 body writes 6 + 2 = 8 UAVs");
			Assert::IsTrue(fusedUavs <= 8u, L"P-09: total bound UAVs strictly <= 8 D3D11 FL 11.0 cs_5_0 ceiling");
			Assert::AreEqual(uint64_t(0x75043EEA311B17A7ull), RegionStatsKernel::PassFingerprint(), L"pure P11 fingerprint preserved");
			Assert::AreNotEqual(RegionStatsKernel::PassFingerprint(), RegionStatsKernel::FusedPassFingerprint(),
				L"fused P11+P16 fingerprint is distinct from pure P11");

			Rig r;
			r.Init(true);   // CE-1: P16 is made only for a declared GPU consumer
			Assert::AreEqual(size_t(6), r.kernel->Layout(r.dims).terms.size(), L"P11 ProductTexLayout keeps 6 terms");

			int host = 0;
			ScopedRegionHost hostGuard(&host);
			r.kernel->BindHost(&host);
			VpUnit::CodingEvidence::GpuRegistry::Instance().ClearHost(&host);

			// Build extended R16 luma texture directly for deterministic live fused dispatches.
			std::vector<uint16_t> msbCodes(r.frame.codes.size(), 0u);
			for (size_t i = 0; i < r.frame.codes.size(); ++i)
				msbCodes[i] = static_cast<uint16_t>(r.frame.codes[i] << 6);
			pl_tex_params extParams{};
			extParams.w = kW;
			extParams.h = kH;
			extParams.format = PlTexBackend::FindFormat(r.fixture.Gpu(), TexFormat::R16);
			extParams.sampleable = true;
			extParams.initial_data = msbCodes.data();
			ScopedPlTex extTexGuard(r.fixture.Gpu(), pl_tex_create(r.fixture.Gpu(), &extParams));
			pl_tex extTex = extTexGuard.tex;
			Assert::IsNotNull(extTex, L"extended R16 source texture");

			uint32_t gpuPassCount = 0;
			const uint64_t failSeq = 999u;

			SkeletonMemo memo;
			memo.SetHost(&host);
			memo.SetRenderThread(std::this_thread::get_id());

			OwnerFill p11ViewFill;
			p11ViewFill.view = true;
			p11ViewFill.frameScoped = false;
			p11ViewFill.historyFrames = 2;
			p11ViewFill.renderThreadOnly = true;
			p11ViewFill.fill = [&](const OwnerFillRequest& req, SkeletonMemo&, OwnerFillOutput& out) -> bool {
				if (req.seq == failSeq)
				{
					out.declineReason = "synthetic P11 decline";
					return false;
				}
				VpLaneProducts::KernelContext kc;
				kc.gpu = r.fixture.Gpu();
				kc.dispatch = r.disp->Dispatcher();
				kc.id = kP11RegionBlockStats;
				kc.seq = req.seq;
				kc.dims = r.dims;
				kc.live = true;
				kc.extended = extTex;
				kc.picture = RegionEvidence::Rect{ 0, 0, kW, kH };
				const VpLaneProducts::GpuProductTextures* t11 = r.disp->TexturesOf(kP11RegionBlockStats);
				for (size_t t = 0; t < 6; ++t)
					kc.out[t] = t11->Live(0, t);
				kc.outCount = 6;
				kc.inCount = 1;
				kc.in[0].id = kP10GrainSplit;
				kc.in[0].tex = r.disp->TexturesOf(kP10GrainSplit);
				kc.in[0].live = 0;
				kc.in[0].missing = false;
				if (!r.kernel->Step(kc, 0))
				{
					out.declineReason = r.kernel->LastError();
					return false;
				}
				++gpuPassCount;
				out.scope = OwnerFillOutput::Scope::Window;
				out.gpu.resource = const_cast<void*>(static_cast<const void*>(t11->Live(0, 0)));
				out.gpu.textureSet = t11;
				out.gpu.index = 0;
				out.gpu.ringSlot = false;
				out.gpu.seq = req.seq;
				out.gpu.width = uint32_t(r.frame.grid.gw);
				out.gpu.height = uint32_t(r.frame.grid.gh);
				out.gpu.bytes = 0;
				return true;
			};

			Assert::IsTrue(memo.RegisterOwnerFill(kP11RegionBlockStats, AcquireForm::Gpu, "input/source_analysis/regions", p11ViewFill)
				== SkeletonMemo::Registration::Registered);
			Assert::IsTrue(memo.RegisterOwnerFill(kCodingEvidence, AcquireForm::Gpu, VpUnit::CodingEvidence::kUnitPath,
				VpUnit::CodingEvidence::MakeGpuOwnerFill()) == SkeletonMemo::Registration::Registered);

			// Order A: P11 acquired FIRST, then P16 -> strictly 1 GPU compute pass!
			const uint64_t seqA = 101u;
			const AcquireResult p11A = memo.Acquire(kP11RegionBlockStats, seqA, AcquireForm::Gpu);
			Assert::IsTrue(p11A.Ok());
			Assert::AreEqual(uint32_t(1), gpuPassCount, L"Order A: P11 ran 1 fused pass");
			const AcquireResult p16A = memo.Acquire(kCodingEvidence, seqA, AcquireForm::Gpu);
			Assert::IsTrue(p16A.Ok());
			Assert::AreEqual(uint32_t(1), gpuPassCount, L"Order A: P16 reused fused publication with 0 extra passes");
			const VpUnit::CodingEvidence::GpuBlockOutput* outA = VpUnit::CodingEvidence::GpuOutputOf(p16A);
			Assert::IsTrue(outA != nullptr && outA->blockTex != nullptr && outA->periodTex != nullptr && outA->seq == seqA);

			// Verify P11 outputs (re_s0..re_s5) on the fused pass still match StatsGridMirror!
			{
				FrameData fullRectFrame = r.frame;
				fullRectFrame.pic = RegionEvidence::Rect{ 0, 0, kW, kH };
				std::vector<float> got[6];
				for (size_t t = 0; t < 6; ++t)
					got[t] = r.Out(true, t);
				CompareToMirror(got, fullRectFrame, true, "fused_p11_invariance");
			}

			// Order B: P16 acquired FIRST, then P11 -> strictly 1 GPU compute pass for seqB!
			const uint64_t seqB = 102u;
			const AcquireResult p16B = memo.Acquire(kCodingEvidence, seqB, AcquireForm::Gpu);
			Assert::IsTrue(p16B.Ok());
			Assert::AreEqual(uint32_t(2), gpuPassCount, L"Order B: P16-first triggered exactly 1 fused pass for seqB");
			const AcquireResult p11B = memo.Acquire(kP11RegionBlockStats, seqB, AcquireForm::Gpu);
			Assert::IsTrue(p11B.Ok() && p11B.status == AcquireStatus::Reused, L"Order B: subsequent P11 acquire hits memo");
			Assert::AreEqual(uint32_t(2), gpuPassCount, L"Order B: total passes across seqA + seqB == 2 (1 per frame)");
			const VpUnit::CodingEvidence::GpuBlockOutput* outB = VpUnit::CodingEvidence::GpuOutputOf(p16B);
			Assert::IsTrue(outB != nullptr && outB->blockTex != nullptr && outB->periodTex != nullptr && outB->seq == seqB);

			// Same-input negative control: when P11 declines, kCodingEvidence declines visibly naming the cause.
			const AcquireResult p16Fail = memo.Acquire(kCodingEvidence, failSeq, AcquireForm::Gpu);
			Assert::IsTrue(p16Fail.cause == AcquireCause::OwnerDeclined
				&& memo.LastCause(kCodingEvidence).find("p16: fused P11 pass unavailable") != std::string::npos,
				L"negative control: P16 declines visibly when P11 unavailable");
			Assert::IsNull(VpUnit::CodingEvidence::GpuOutputOf(p16Fail));

			extTexGuard.Reset();
			VpUnit::CodingEvidence::GpuRegistry::Instance().ClearHost(&host);
		}

		// W5-4b (G4 / G8): Fused GPU P16 u6/u7 outputs match ComputeGpuBlockReference bit-for-bit, detect planted block periods
		// {8, 12, 16, 24, 48} while rejecting a smooth ramp negative control on the same geometry/range, match CPU
		// CodingEvidence::MeasureTile (blockiness, bandEdges, flatBlocks) across 8/10/12-bit G8 sourceBits, and distinguish
		// exact frame copies from 1-LSB perturbations via GpuFrameSummary::ExactCopyOf.
		BEGIN_TEST_METHOD_ATTRIBUTE(FusedP16MatchesCpuCodingEvidenceAcrossPeriodsBitDepthsAndCopyFlag)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(FusedP16MatchesCpuCodingEvidenceAcrossPeriodsBitDepthsAndCopyFlag)
		{
			constexpr int w = 384, h = 768;   // 384 is divisible by {8, 12, 16, 24, 48}; BlockSizeFor(768) == 16
			const Dims dims{ uint32_t(w), uint32_t(h) };
			const int B = RegionEvidence::BlockSizeFor(h);
			const RegionEvidence::Grid grid = RegionEvidence::MakeGrid(w, h, B);

			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			SkeletonGpuDispatcher disp(fixture.Gpu(), true);
			auto* kernel = new RegionStatsKernel();
			disp.AddKernel(std::unique_ptr<VpLaneProducts::IProductKernel>(new P10Stand()));
			disp.AddKernel(std::unique_ptr<VpLaneProducts::IProductKernel>(kernel));

			const Registry reg = VpLaneProducts::TapFormProducts(SkeletonProducts(true));
			ConsumerDecl c;
			c.id = 1;
			AddConsume(c, kP11RegionBlockStats);
			TierPlan p16Plan;   // CE-1: P16 is made only for a declared GPU consumer
			P16Gate::DeclareGpuCodingConsumer(c, p16Plan, true);
			GraphSettings gs;
			gs.dims = dims;
			gs.queueDepth = 4;
			gs.laneLead = 1;
			const Graph graph = BuildGraph(reg, std::vector<ConsumerDecl>{ c }, gs);
			TierPlan plan;
			for (ProductId id : { kP10GrainSplit, kP11RegionBlockStats })
			{
				TierEntry e;
				e.id = id;
				e.backend = Backend::GpuCompute;
				e.grant = Grant::Lane;
				plan.entries.push_back(e);
			}
			plan.entries.insert(plan.entries.end(), p16Plan.entries.begin(), p16Plan.entries.end());
			Assert::IsTrue(disp.Configure(graph, reg, plan, dims));
			const VpLaneProducts::GpuProductTextures* t11 = disp.TexturesOf(kP11RegionBlockStats);
			Assert::IsNotNull(t11);

			int host = 0;
			pl_tex_t fakeOfferTex{};
			fakeOfferTex.params.w = w;
			fakeOfferTex.params.h = h;
			ScopedRegionHost hostGuard(&host);
			kernel->BindHost(&host);

			auto runFusedGpu = [&](uint64_t seq, const std::vector<uint16_t>& msbLuma, const RegionEvidence::Rect& pic,
				int sourceBits, std::vector<float>& outBlk, std::vector<float>& outPer) -> VpUnit::CodingEvidence::GpuFrameSummary
			{
				Vpv::Capture::SourcePlanes::BeginFrame(&host);
				Vpv::Capture::SourcePlaneSet offer;
				offer.seq = seq;
				offer.generation = 1;
				offer.planes = 1;
				offer.tex[0] = &fakeOfferTex;
				offer.components[0] = 1;
				offer.sourceBits = sourceBits;
				Assert::IsTrue(Vpv::Capture::SourcePlanes::Offer(&host, offer));

				pl_tex_params tp{};
				tp.w = w;
				tp.h = h;
				tp.format = PlTexBackend::FindFormat(fixture.Gpu(), TexFormat::R16);
				tp.sampleable = true;
				tp.initial_data = msbLuma.data();
				ScopedPlTex extGuard(fixture.Gpu(), pl_tex_create(fixture.Gpu(), &tp));
				pl_tex ext = extGuard.tex;
				Assert::IsNotNull(ext);

				VpLaneProducts::KernelContext kc;
				kc.gpu = fixture.Gpu();
				kc.dispatch = disp.Dispatcher();
				kc.id = kP11RegionBlockStats;
				kc.seq = seq;
				kc.dims = dims;
				kc.live = true;
				kc.extended = ext;
				kc.picture = pic;
				for (size_t t = 0; t < 6; ++t)
					kc.out[t] = t11->Live(0, t);
				kc.outCount = 6;
				kc.inCount = 0;
				Assert::IsTrue(kernel->Step(kc, 0), L"fused P11+P16 Step succeeded");

				VpUnit::CodingEvidence::GpuBlockOutput p16{};
				Assert::IsTrue(kernel->LastP16Output(&p16));
				Assert::AreEqual(sourceBits, p16.sourceBits, L"G8 sourceBits propagated from SourcePlanes::Offer into P16");
				outBlk = Download<float>(fixture.Gpu(), static_cast<pl_tex>(p16.blockTex), 4);
				outPer = Download<float>(fixture.Gpu(), static_cast<pl_tex>(p16.periodTex), 4);
				extGuard.Reset();

				std::vector<float> refBlk, refPer;
				VpUnit::CodingEvidence::ComputeGpuBlockReference(msbLuma.data(), w, w, h, B,
					pic.left, pic.top, pic.right, pic.bottom, sourceBits, refBlk, refPer);
				Assert::AreEqual(refBlk.size(), outBlk.size());
				Assert::AreEqual(refPer.size(), outPer.size());
				for (size_t i = 0; i < refBlk.size(); ++i)
				{
					Assert::AreEqual(refBlk[i], outBlk[i], 1e-3f, L"u6 re_p16_block matches CPU reference");
					Assert::AreEqual(refPer[i], outPer[i], 1e-3f, L"u7 re_p16_period matches CPU reference");
				}
				return VpUnit::CodingEvidence::ReduceGpuBlocks(outBlk.data(), outPer.data(),
					grid.gw, grid.gh, w, h, B, pic.left, pic.top, pic.right, pic.bottom, sourceBits);
			};

			const RegionEvidence::Rect fullPic{ 0, 0, w, h };
			uint64_t seq = 200u;

			// 1. Same-input negative control: smooth continuous 10-bit ramp (zero block steps) -> dominantPeriod == 0, blockiness < 1.15.
			std::vector<uint16_t> smoothMsb(size_t(w) * h, 0u);
			for (int y = 0; y < h; ++y)
				for (int x = 0; x < w; ++x)
				{
					const int code10 = 64 + ((x * 500) / (w - 1)) + ((y * 350) / (h - 1));
					smoothMsb[size_t(y) * w + x] = static_cast<uint16_t>(code10 << 6);
				}
			std::vector<float> blk, per;
			const VpUnit::CodingEvidence::GpuFrameSummary smoothSum = runFusedGpu(++seq, smoothMsb, fullPic, 10, blk, per);
			Assert::AreEqual(0.0, smoothSum.dominantPeriod, 0.0, L"negative control: smooth ramp reports no dominant block period");
			Assert::IsTrue(smoothSum.blockiness < 1.15, L"negative control: smooth ramp has near-unity blockiness");

			// 2. Multi-period {8, 12, 16, 24, 48} px block-grid sweep on the exact same geometry & dynamic range.
			for (int period : { 8, 12, 16, 24, 48 })
			{
				std::vector<uint16_t> gridMsb(size_t(w) * h, 0u);
				for (int y = 0; y < h; ++y)
					for (int x = 0; x < w; ++x)
					{
						const int bx = x / period;
						const int by = y / period;
						const int checker = ((bx + by) & 1) ? 48 : -48;
						const int base = 300 + ((bx * 17 + by * 11) % 360);
						const int code10 = (std::min)(940, (std::max)(64, base + checker));
						gridMsb[size_t(y) * w + x] = static_cast<uint16_t>(code10 << 6);
					}
				const VpUnit::CodingEvidence::GpuFrameSummary sumP = runFusedGpu(++seq, gridMsb, fullPic, 10, blk, per);
				Assert::AreEqual(double(period), sumP.dominantPeriod, 0.0, L"fused P16 identifies exact planted block period");
				Assert::IsTrue(sumP.blockiness8 > 3.0 || sumP.blockiness12 > 3.0 || sumP.blockiness16 > 3.0
					|| sumP.blockiness24 > 3.0 || sumP.blockiness48 > 3.0, L"planted block grid produces strong period contrast");

				// P1-20: non-multiple-of-period active crop (loX=6, loY=10) preserves exact full-frame boundary phase and count.
				const RegionEvidence::Rect oddPic{ 6, 10, w - 6, h - 10 };
				const VpUnit::CodingEvidence::GpuFrameSummary sumOdd = runFusedGpu(++seq, gridMsb, oddPic, 10, blk, per);
				Assert::AreEqual(double(period), sumOdd.dominantPeriod, 0.0, L"cropped fused P16 preserves exact planted block period");
				Assert::IsTrue(sumOdd.blockiness8 > 3.0 || sumOdd.blockiness12 > 3.0 || sumOdd.blockiness16 > 3.0
					|| sumOdd.blockiness24 > 3.0 || sumOdd.blockiness48 > 3.0, L"cropped planted block grid produces strong period contrast");

				// Single-boundary straddle crop (exactly 1 vertical + 1 horizontal boundary at x=period, y=period): sensitive to phase offset.
				const RegionEvidence::Rect straddlePic{ 2, 2, 2 + period, 2 + period };
				const VpUnit::CodingEvidence::GpuFrameSummary sumStraddle = runFusedGpu(++seq, gridMsb, straddlePic, 10, blk, per);
				Assert::AreEqual(double(period), sumStraddle.dominantPeriod, 0.0, L"straddle crop preserves exact planted block period");
				const double straddleB = (period == 8) ? sumStraddle.blockiness8
					: (period == 12) ? sumStraddle.blockiness12
					: (period == 16) ? sumStraddle.blockiness16
					: (period == 24) ? sumStraddle.blockiness24 : sumStraddle.blockiness48;
				Assert::IsTrue(straddleB > 3.0, L"straddle crop produces strong contrast at the planted period");

				// Negative control: zero-boundary interior crop {1, 1, 5, 5} contains no period boundary -> dominantPeriod == 0.
				const RegionEvidence::Rect missPic{ 1, 1, 5, 5 };
				const VpUnit::CodingEvidence::GpuFrameSummary sumMiss = runFusedGpu(++seq, gridMsb, missPic, 10, blk, per);
				Assert::AreEqual(0.0, sumMiss.dominantPeriod, 0.0, L"negative control: zero-boundary interior crop reports dominantPeriod == 0");
			}

			// 3. Exact Copy-Flag check: identical frame pair hashes match; single-pixel 1-LSB perturbation breaks ExactCopyOf.
			const VpUnit::CodingEvidence::GpuFrameSummary copyA = runFusedGpu(++seq, smoothMsb, fullPic, 10, blk, per);
			const VpUnit::CodingEvidence::GpuFrameSummary copyB = runFusedGpu(++seq, smoothMsb, fullPic, 10, blk, per);
			Assert::IsTrue(VpUnit::CodingEvidence::GpuFrameSummary::ExactCopyOf(copyA.frameHash32, copyB.frameHash32),
				L"identical frames satisfy ExactCopyOf");
			std::vector<uint16_t> perturbedMsb = smoothMsb;
			perturbedMsb[size_t(h / 2) * w + (w / 2)] = static_cast<uint16_t>(perturbedMsb[size_t(h / 2) * w + (w / 2)] + (1u << 6));
			const VpUnit::CodingEvidence::GpuFrameSummary copyPerturbed = runFusedGpu(++seq, perturbedMsb, fullPic, 10, blk, per);
			Assert::IsFalse(VpUnit::CodingEvidence::GpuFrameSummary::ExactCopyOf(copyA.frameHash32, copyPerturbed.frameHash32),
				L"negative control: 1-LSB pixel change invalidates ExactCopyOf");

			// 4. Algebraic parity vs CPU CodingEvidence::MeasureTile (blockiness, bandEdges, flatBlocks) across 8, 10, and 12-bit!
			const int tileN = 256;
			const RegionEvidence::Rect tilePic{ 0, 0, tileN, tileN };
			for (int bits : { 8, 10, 12 })
			{
				const VpUnit::CodingEvidence::BitDepthLaw law = VpUnit::CodingEvidence::BitDepthConfig(bits);
				const int shiftToR16 = 16 - bits;
				const int bandStep = (law.minBandStep + law.maxBandStep) / 2;   // inside [minBandStep..maxBandStep] at every bit depth

				std::vector<uint16_t> msb(size_t(w) * h, 0u);
				std::vector<float> normTile(size_t(tileN) * tileN, 0.0f);
				for (int y = 0; y < tileN; ++y)
					for (int x = 0; x < tileN; ++x)
					{
						int code = 0;
						if (y < 64)
						{
							// Top quarter: planted 8x8 two-level band-edge blocks (left 4 cols = lo, right 4 cols = lo + bandStep).
							const int base = (law.codeMax / 4) + (((x / 8) + (y / 8)) % 5) * bandStep;
							code = base + ((x % 8) >= 4 ? bandStep : 0);
						}
						else if (y < 128)
						{
							// Second quarter: pure flat 8x8 blocks (step = 0 -> flatBlocks only, not bandEdges).
							code = (law.codeMax / 3);
						}
						else
						{
							// Bottom half: planted 16x16 coded blocks with interior gradient so MeasureTile::blockiness > 1.5.
							const int bx16 = x / 16, by16 = y / 16;
							const int jump = ((bx16 + by16) & 1) ? (12 * law.axisScale) : 0;
							code = (law.codeMax / 5) + jump + ((x % 16) + (y % 16)) * law.axisScale / 4;
						}
						code = (std::min)(law.codeMax, (std::max)(0, code));
						msb[size_t(y) * w + x] = static_cast<uint16_t>(code << shiftToR16);
						normTile[size_t(y) * tileN + x] = float(code) / float(law.codeMax);
					}

				const VpUnit::CodingEvidence::TileMeasure cpuTile =
					VpUnit::CodingEvidence::MeasureTile(normTile.data(), tileN, tileN, law.codeMax);
				const VpUnit::CodingEvidence::GpuFrameSummary gpuTile =
					runFusedGpu(++seq, msb, tilePic, bits, blk, per);

				Assert::IsTrue(cpuTile.bandEdges > 0 && cpuTile.flatBlocks > cpuTile.bandEdges && cpuTile.blockiness > 1.5,
					L"non-vacuous planted tile exercises bandEdges, flatBlocks, and blockiness");
				Assert::AreEqual(cpuTile.bandEdges, gpuTile.bandEdges, L"GPU bandEdges == MeasureTile::bandEdges across 8/10/12-bit");
				Assert::AreEqual(cpuTile.flatBlocks, gpuTile.flatBlocks, L"GPU flatBlocks == MeasureTile::flatBlocks across 8/10/12-bit");
				Assert::AreEqual(cpuTile.blockiness, gpuTile.blockiness, 1e-4,
					L"GPU blockiness == MeasureTile::blockiness across 8/10/12-bit");
			}

			Vpv::Capture::SourcePlanes::Forget(&host);
			VpUnit::CodingEvidence::GpuRegistry::Instance().ClearHost(&host);
		}

		// W5-SEAL-FIX (H-01): SkeletonGpuDispatcher propagates canonical G8 sourceBits (8/12) from P13 GPU tap into
		// RegionStatsKernel::Step -> CodingEvidence::GpuRegistry without SourcePlanes::OfferFrame or SetSourceBits(),
		// and visibly counts/engages region_stats_source_bits fallback when canonical sourceBits is absent.
		BEGIN_TEST_METHOD_ATTRIBUTE(DispatcherPropagatesSourceBitsToFusedP16AndFlagsUnknownVisibly)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DispatcherPropagatesSourceBitsToFusedP16AndFlagsUnknownVisibly)
		{
			Rig r;
			r.Init(true);   // CE-1: P16 is made only for a declared GPU consumer

			int host = 0;
			ScopedRegionHost hostGuard(&host);
			r.kernel->BindHost(&host);
			Vpv::Capture::SourcePlanes::Forget(&host);
			VpUnit::CodingEvidence::GpuRegistry::Instance().ClearHost(&host);

			uint64_t activeEpoch = 5u;
			r.disp->SetEpochSource([&]() { return activeEpoch; });

			// Create an R16 unorm P13 source texture matching kW x kH.
			std::vector<uint16_t> p13Pixels(size_t(kW) * kH, uint16_t(400u << 6));
			pl_tex_params p13Params{};
			p13Params.w = kW;
			p13Params.h = kH;
			p13Params.format = PlTexBackend::FindFormat(r.fixture.Gpu(), TexFormat::R16);
			p13Params.sampleable = true;
			p13Params.initial_data = p13Pixels.data();
			ScopedPlTex p13TexGuard(r.fixture.Gpu(), pl_tex_create(r.fixture.Gpu(), &p13Params));
			pl_tex p13Tex = p13TexGuard.tex;
			Assert::IsNotNull(p13Tex, L"P13 R16 test texture");

			// Ahead-style P13 lookup with NO SourcePlanes::OfferFrame and default m_sourceBits == 10.
			r.disp->SetP13Lookup([p13Tex](uint64_t seq, SkeletonGpuDispatcher::P13TapSource* out) -> bool {
				if (!out || (seq != 1u && seq != 2u))
					return false;
				out->tex = p13Tex;
				out->dvRaw = false;
				if (seq == 1u)
				{
					out->sourceBits = 8u;
					out->msbShift = 8u;
				}
				else
				{
					out->sourceBits = 12u;
					out->msbShift = 4u;
				}
				return true;
			});

			const Node* node11 = r.graph.Find(kP11RegionBlockStats);
			Assert::IsNotNull(node11);
			VpSkeleton::Header hdr{};
			const uint32_t missingAll = 0xFFFFFFFFu;

			// 1. 8-bit P13 tap propagates sourceBits == 8 and epoch == 5 with zero fallback.
			Assert::IsTrue(r.disp->DispatchLive(*node11, 1u, 0, hdr, missingAll), L"DispatchLive 8-bit P13 tap");
			VpUnit::CodingEvidence::GpuBlockOutput out8;
			Assert::IsTrue(VpUnit::CodingEvidence::GpuRegistry::Instance().Find(&host, 1u, 5u, &out8),
				L"8-bit fused P16 published under epoch 5");
			Assert::AreEqual(8, out8.sourceBits, L"H-01: canonical 8-bit sourceBits propagated through dispatcher");
			Assert::AreEqual(uint64_t(5), out8.epoch);
			Assert::AreEqual(uint64_t(0), r.kernel->SourceBitsFallbacks());
			Assert::IsFalse(r.kernel->SourceBitsDefaulted());

			// 2. 12-bit P13 tap propagates sourceBits == 12 and epoch == 5 with zero fallback.
			Assert::IsTrue(r.disp->DispatchLive(*node11, 2u, 0, hdr, missingAll), L"DispatchLive 12-bit P13 tap");
			VpUnit::CodingEvidence::GpuBlockOutput out12;
			Assert::IsTrue(VpUnit::CodingEvidence::GpuRegistry::Instance().Find(&host, 2u, 5u, &out12),
				L"12-bit fused P16 published under epoch 5");
			Assert::AreEqual(12, out12.sourceBits, L"H-01: canonical 12-bit sourceBits propagated through dispatcher");
			Assert::AreEqual(uint64_t(0), r.kernel->SourceBitsFallbacks());
			Assert::IsFalse(r.kernel->SourceBitsDefaulted());

			// 3. Negative control: CPU tap with unspecified sourceBits (0) & no SourcePlanes offer must visibly
			//    engage region_stats_source_bits fallback and increment SourceBitsFallbacks() (Rule 4: never silent).
			r.disp->SetP13Lookup({});
			r.disp->SetLiveSourceForTesting([&](uint64_t seq, SourceFrameView* v) -> bool {
				if (seq != 3u || !v)
					return false;
				*v = SourceFrameView();
				v->seq = seq;
				v->luma = r.frame.codes.data();
				v->width = uint32_t(kW);
				v->height = uint32_t(kH);
				v->strideSamples = uint32_t(kW);
				v->msbShift = 6;
				v->sourceBits = 0;   // deliberately unknown
				return true;
			});
			Assert::IsTrue(r.disp->DispatchLive(*node11, 3u, 0, hdr, missingAll), L"DispatchLive unknown-sourceBits negative control");
			Assert::AreEqual(uint64_t(1), r.kernel->SourceBitsFallbacks(), L"Rule 4: missing canonical sourceBits counted");
			Assert::IsTrue(r.kernel->SourceBitsDefaulted(), L"Rule 4: SourceBitsDefaulted latched true");
			bool sbFallbackEngaged = false;
			for (const FallbackCatalog::Decision& d : r.kernel->Fallbacks())
				if (d.id == "region_stats_source_bits")
					sbFallbackEngaged = d.engaged;
			Assert::IsTrue(sbFallbackEngaged, L"Rule 4: region_stats_source_bits fallback visibly engaged");

			out8 = VpUnit::CodingEvidence::GpuBlockOutput();
			out12 = VpUnit::CodingEvidence::GpuBlockOutput();
			p13TexGuard.Reset();
			VpUnit::CodingEvidence::GpuRegistry::Instance().ClearHost(&host);
		}

		// W5-SEAL-FIX (H-02): seq % 9 jump evicts stale GpuRegistry seq; unpinned wrap reuses TexPair (0 churn) while
		// externally pinned keepAlive moves TexPair to graveyard and allocates fresh textures without overwriting in-place;
		// cross-epoch Find rejects stale entries and SkeletonModule::OnQueue(Discontinuity) clears the host registry.
		BEGIN_TEST_METHOD_ATTRIBUTE(P16RingSlotJumpEvictsOldSeqProtectsPinnedKeepAliveAndInvalidatesOnEpochAndQueue)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(P16RingSlotJumpEvictsOldSeqProtectsPinnedKeepAliveAndInvalidatesOnEpochAndQueue)
		{
			Rig r;
			r.Init(true);   // CE-1: P16 is made only for a declared GPU consumer

			int host = 0;
			ScopedRegionHost hostGuard(&host);
			r.kernel->BindHost(&host);
			VpUnit::CodingEvidence::GpuRegistry::Instance().ClearHost(&host);

			std::vector<uint16_t> lumaA(size_t(kW) * kH, uint16_t(250u << 6));
			std::vector<uint16_t> lumaB(size_t(kW) * kH, uint16_t(700u << 6));
			auto makeTex = [&](const std::vector<uint16_t>& data) -> pl_tex {
				pl_tex_params tp{};
				tp.w = kW;
				tp.h = kH;
				tp.format = PlTexBackend::FindFormat(r.fixture.Gpu(), TexFormat::R16);
				tp.sampleable = true;
				tp.initial_data = data.data();
				pl_tex tex = pl_tex_create(r.fixture.Gpu(), &tp);
				Assert::IsNotNull(tex);
				return tex;
			};
			ScopedPlTex texAGuard(r.fixture.Gpu(), makeTex(lumaA));
			ScopedPlTex texBGuard(r.fixture.Gpu(), makeTex(lumaB));
			pl_tex texA = texAGuard.tex;
			pl_tex texB = texBGuard.tex;

			auto runStep = [&](uint64_t seq, uint64_t epoch, pl_tex srcTex) {
				VpLaneProducts::KernelContext kc;
				kc.gpu = r.fixture.Gpu();
				kc.dispatch = r.disp->Dispatcher();
				kc.id = kP11RegionBlockStats;
				kc.seq = seq;
				kc.epoch = epoch;
				kc.sourceBits = 10;
				kc.dims = r.dims;
				kc.live = true;
				kc.extended = srcTex;
				kc.picture = RegionEvidence::Rect{ 0, 0, kW, kH };
				const VpLaneProducts::GpuProductTextures* t11 = r.disp->TexturesOf(kP11RegionBlockStats);
				for (size_t t = 0; t < 6; ++t)
					kc.out[t] = t11->Live(0, t);
				kc.outCount = 6;
				kc.inCount = 0;
				Assert::IsTrue(r.kernel->Step(kc, 0), L"fused P11+P16 Step");
			};

			// (a) seq % 9 jump (1 -> 10 with < 9 publishes) must evict seq 1 from GpuRegistry.
			runStep(1u, 7u, texA);
			VpUnit::CodingEvidence::GpuBlockOutput out1;
			Assert::IsTrue(VpUnit::CodingEvidence::GpuRegistry::Instance().Find(&host, 1u, 7u, &out1));
			out1 = VpUnit::CodingEvidence::GpuBlockOutput();   // release external pin before jump

			runStep(10u, 7u, texA);
			VpUnit::CodingEvidence::GpuBlockOutput stale1, out10;
			Assert::IsFalse(VpUnit::CodingEvidence::GpuRegistry::Instance().Find(&host, 1u, 7u, &stale1),
				L"H-02: seq 10 landing on slots[1] must evict seq 1 from GpuRegistry");
			Assert::IsTrue(VpUnit::CodingEvidence::GpuRegistry::Instance().Find(&host, 10u, 7u, &out10));
			void* const block10 = out10.blockTex;
			void* const period10 = out10.periodTex;

			// (b) Unpinned negative control: releasing out10 allows seq 19 (19 % 9 == 1) to reuse the same TexPair (0 churn).
			out10 = VpUnit::CodingEvidence::GpuBlockOutput();
			runStep(19u, 7u, texA);
			VpUnit::CodingEvidence::GpuBlockOutput out19;
			Assert::IsTrue(VpUnit::CodingEvidence::GpuRegistry::Instance().Find(&host, 19u, 7u, &out19));
			Assert::IsTrue(out19.blockTex == block10 && out19.periodTex == period10,
				L"unpinned slot reuses TexPair with zero allocation churn");
			const std::vector<float> snap19 = Download<float>(r.fixture.Gpu(), static_cast<pl_tex>(out19.blockTex), 4);

			// (c) Pinned keepAlive guard: holding out19.keepAlive across seq 28 (28 % 9 == 1) MUST allocate fresh TexPair
			//     and preserve out19's GPU texture contents intact (no in-place overwrite!).
			runStep(28u, 7u, texB);
			VpUnit::CodingEvidence::GpuBlockOutput out28;
			Assert::IsTrue(VpUnit::CodingEvidence::GpuRegistry::Instance().Find(&host, 28u, 7u, &out28));
			Assert::IsTrue(out28.blockTex != out19.blockTex && out28.periodTex != out19.periodTex,
				L"H-02: externally pinned keepAlive forces fresh TexPair allocation instead of in-place overwrite");
			const std::vector<float> snap19After = Download<float>(r.fixture.Gpu(), static_cast<pl_tex>(out19.blockTex), 4);
			Assert::IsTrue(snap19 == snap19After, L"H-02: pinned out19 GPU texture bytes remain bit-identical");

			// (d) Cross-epoch rejection + SkeletonModule::OnQueue(Discontinuity) invalidation.
			VpUnit::CodingEvidence::GpuBlockOutput probe;
			Assert::IsTrue(VpUnit::CodingEvidence::GpuRegistry::Instance().Find(&host, 28u, 7u, &probe));
			Assert::IsFalse(VpUnit::CodingEvidence::GpuRegistry::Instance().Find(&host, 28u, 8u, &probe),
				L"H-02: GpuRegistry::Find rejects stale entry when epoch advances");

			Vpv::Skeleton::SkeletonModule sk;
			RendererExtension::QueueFacts qf{};
			qf.host = &host;
			qf.kind = RendererExtension::QueueEvent::Discontinuity;
			sk.OnQueue(qf);
			Assert::IsFalse(VpUnit::CodingEvidence::GpuRegistry::Instance().Find(&host, 28u, 7u, &probe),
				L"H-02: SkeletonModule::OnQueue(Discontinuity) clears GpuRegistry for the host");

			probe = VpUnit::CodingEvidence::GpuBlockOutput();
			out19 = VpUnit::CodingEvidence::GpuBlockOutput();
			out28 = VpUnit::CodingEvidence::GpuBlockOutput();
			r.kernel->Release(r.fixture.Gpu());
			texBGuard.Reset();
			texAGuard.Reset();
			VpUnit::CodingEvidence::GpuRegistry::Instance().ClearHost(&host);
		}
	};

	// ---- P-INPUT H (CE-1) and I (CE-2): the fused P16 pass runs only for a GPU consumer, on the frame's block grid ----------------
	namespace
	{
	namespace P16Gate
	{
		// The dispatcher with the P10 stand-in and the real P11 kernel on a w x h frame; live Steps on an R16 tap plane.
		struct GateRig
		{
			TargetLutGpuFixture fixture;
			std::unique_ptr<SkeletonGpuDispatcher> disp;
			RegionStatsKernel* kernel = nullptr;
			Registry reg = VpLaneProducts::TapFormProducts(SkeletonProducts(true));
			Graph graph;
			TierPlan plan;
			Dims dims{ 0, 0 };
			int host = 0;

			~GateRig() { VpUnit::CodingEvidence::GpuRegistry::Instance().ClearHost(&host); }

			void Init(int w, int h, bool gpuCodingConsumer)
			{
				dims = Dims{ uint32_t(w), uint32_t(h) };
				Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
				disp.reset(new SkeletonGpuDispatcher(fixture.Gpu(), true));
				kernel = new RegionStatsKernel();
				disp->AddKernel(std::unique_ptr<VpLaneProducts::IProductKernel>(new P10Stand()));
				disp->AddKernel(std::unique_ptr<VpLaneProducts::IProductKernel>(kernel));
				ConsumerDecl c;
				c.id = 1;
				AddConsume(c, kP11RegionBlockStats);
				for (ProductId id : { kP10GrainSplit, kP11RegionBlockStats })
				{
					TierEntry e;
					e.id = id;
					e.backend = Backend::GpuCompute;
					e.grant = Grant::Lane;
					plan.entries.push_back(e);
				}
				DeclareGpuCodingConsumer(c, plan, gpuCodingConsumer);
				GraphSettings gs;
				gs.dims = dims;
				gs.queueDepth = 4;
				gs.laneLead = 1;
				graph = BuildGraph(reg, std::vector<ConsumerDecl>{ c }, gs);
				const std::string error = graph.error ? graph.error : "";
				Assert::IsTrue(graph.valid, (L"graph: " + std::wstring(error.begin(), error.end())).c_str());
				Assert::IsTrue(disp->Configure(graph, reg, plan, dims), L"configure");
				kernel->BindHost(&host);
				VpUnit::CodingEvidence::GpuRegistry::Instance().ClearHost(&host);
			}

			// One live Step on 10-bit codes (the tap plane holds code << 6), picture rect `pic`, canonical 10-bit source.
			bool Step(uint64_t seq, const std::vector<uint16_t>& codes10, const RegionEvidence::Rect& pic)
			{
				std::vector<uint16_t> msb(codes10.size());
				for (size_t i = 0; i < codes10.size(); ++i)
					msb[i] = static_cast<uint16_t>(codes10[i] << 6);
				pl_tex_params tp{};
				tp.w = int(dims.width);
				tp.h = int(dims.height);
				tp.format = PlTexBackend::FindFormat(fixture.Gpu(), TexFormat::R16);
				tp.sampleable = true;
				tp.initial_data = msb.data();
				ScopedPlTex extGuard(fixture.Gpu(), pl_tex_create(fixture.Gpu(), &tp));
				pl_tex ext = extGuard.tex;
				Assert::IsNotNull(ext, L"the R16 tap plane");
				const VpLaneProducts::GpuProductTextures* t11 = disp->TexturesOf(kP11RegionBlockStats);
				Assert::IsNotNull(t11, L"P11 textures");
				VpLaneProducts::KernelContext kc;
				kc.gpu = fixture.Gpu();
				kc.dispatch = disp->Dispatcher();
				kc.id = kP11RegionBlockStats;
				kc.seq = seq;
				kc.epoch = 0;
				kc.sourceBits = 10;
				kc.dims = dims;
				kc.live = true;
				kc.extended = ext;
				kc.picture = pic;
				for (size_t t = 0; t < 6; ++t)
					kc.out[t] = t11->Live(0, t);
				kc.outCount = 6;
				kc.inCount = 0;   // no P10 bands: the reduced P11 (mirror without bands)
				const bool ok = kernel->Step(kc, 0);
				pl_gpu_finish(fixture.Gpu());
				extGuard.Reset();
				return ok;
			}

			std::vector<float> P11(size_t term) const
			{
				return Download<float>(fixture.Gpu(), disp->TexturesOf(kP11RegionBlockStats)->Live(0, term), 4);
			}
		};

		inline bool SameBits(const std::vector<float>& a, const std::vector<float>& b)
		{
			return a.size() == b.size() && (a.empty() || std::memcmp(a.data(), b.data(), a.size() * sizeof(float)) == 0);
		}
	}
	}

	TEST_CLASS(LaneGpuRegionP16GateWarpTests)
	{
	public:
		// CE-1 (red at c9a7edae8: the fused pass always allocates and publishes P16): no (kCodingEvidence, Gpu) consumer -> no P16 slot,
		// nothing published, and the P11 outputs are the float mirror's.
		BEGIN_TEST_METHOD_ATTRIBUTE(WithoutAGpuCodingConsumerNoP16IsAllocatedOrPublished)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(WithoutAGpuCodingConsumerNoP16IsAllocatedOrPublished)
		{
			P16Gate::GateRig r;
			r.Init(kW, kH, false);
			FrameData f = MakeFrame();
			f.pic = RegionEvidence::Rect{ 0, 0, kW, kH };
			const uint64_t seq = 41u;
			Assert::IsTrue(r.Step(seq, f.codes, f.pic), L"the P11 step runs");
			VpUnit::CodingEvidence::GpuBlockOutput p16{};
			Assert::IsFalse(r.kernel->LastP16Output(&p16), L"no GPU consumer: no P16 output");
			Assert::AreEqual<uint64_t>(0u, r.kernel->ActualPrivateBytes(r.dims), L"no P16 slot allocated");
			VpUnit::CodingEvidence::GpuBlockOutput found{};
			Assert::IsFalse(VpUnit::CodingEvidence::GpuRegistry::Instance().Find(&r.host, seq, 0u, &found), L"nothing published");
			std::vector<float> got[6];
			for (size_t t = 0; t < 6; ++t)
				got[t] = r.P11(t);
			CompareToMirror(got, f, false, "ce1_p11_without_p16");
		}

		// CE-1 positive control (green before and after): with a declared GPU consumer the fused pass publishes P16, and the P11 outputs
		// are bit-identical to the run without one.
		BEGIN_TEST_METHOD_ATTRIBUTE(WithAGpuCodingConsumerP16IsPublishedAndP11IsBitIdentical)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(WithAGpuCodingConsumerP16IsPublishedAndP11IsBitIdentical)
		{
			FrameData f = MakeFrame();
			f.pic = RegionEvidence::Rect{ 0, 0, kW, kH };
			const uint64_t seq = 43u;
			std::vector<float> idle[6], fused[6];
			{
				P16Gate::GateRig a;
				a.Init(kW, kH, false);
				Assert::IsTrue(a.Step(seq, f.codes, f.pic));
				for (size_t t = 0; t < 6; ++t)
					idle[t] = a.P11(t);
			}
			{
				P16Gate::GateRig b;
				b.Init(kW, kH, true);
				Assert::IsTrue(b.Step(seq, f.codes, f.pic));
				VpUnit::CodingEvidence::GpuBlockOutput p16{};
				Assert::IsTrue(b.kernel->LastP16Output(&p16), L"a GPU consumer: P16 is made");
				Assert::IsTrue(b.kernel->ActualPrivateBytes(b.dims) > 0u, L"its slot is allocated");
				VpUnit::CodingEvidence::GpuBlockOutput found{};
				Assert::IsTrue(VpUnit::CodingEvidence::GpuRegistry::Instance().Find(&b.host, seq, 0u, &found), L"and published");
				for (size_t t = 0; t < 6; ++t)
					fused[t] = b.P11(t);
			}
			for (size_t t = 0; t < 6; ++t)
				Assert::IsTrue(P16Gate::SameBits(idle[t], fused[t]), (L"P11 term " + std::to_wstring(t) + L" bit-identical").c_str());
		}

		// CE-2 (red at c9a7edae8: the P16 period phase is anchored at the picture rect): codec blocks sit on the coded frame's grid. A
		// picture rect whose origin is off the 8-px grid (a test letterbox) over a frame-aligned 8x8 blocking: the P16 b8 sum is the
		// sum of the steps at the FRAME's 8-px boundaries inside the rect; the CPU law (MeasureTile on a frame-aligned tile) reads the
		// blocking there too, and a tile anchored at the rect origin (the old law) does not.
		BEGIN_TEST_METHOD_ATTRIBUTE(P16BlockPhaseIsTheFrameGridNotThePictureRect)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(P16BlockPhaseIsTheFrameGridNotThePictureRect)
		{
			constexpr int w = 384, h = 768;   // the frame of FusedP16MatchesCpuCodingEvidenceAcrossPeriodsBitDepthsAndCopyFlag
			// The test letterbox: a 'scope picture (2.39:1, the cinema convention) letterboxed in the frame, pillarboxed to 4:3 inside it.
			const double scope = 2.39;
			const int top = ((h - int(std::lround(w / scope))) / 2) & ~1;
			const int picH = h - 2 * top;
			const int left = ((w - (int(std::lround(picH * 4.0 / 3.0)) & ~1)) / 2) & ~1;
			const RegionEvidence::Rect pic{ left, top, w - left, h - top };
			Assert::IsTrue(top % 8 != 0 && left % 8 != 0, L"fixture: the rect origin is off the frame's 8-px grid");
			// Frame-aligned 8x8 blocking: a checker of flat blocks (the swing of the existing period sweep's +-48 checker).
			const int base = 300, swing = 96;
			std::vector<uint16_t> codes(size_t(w) * h);
			for (int y = 0; y < h; ++y)
				for (int x = 0; x < w; ++x)
					codes[size_t(y) * w + x] = uint16_t(base + swing * (((x >> 3) + (y >> 3)) & 1));
			auto code = [&](int x, int y) { return double(codes[size_t(y) * w + x]); };
			// The steps inside the rect, by definition: all, at the frame's 8-px boundaries, at the rect-anchored ones.
			double all = 0.0, frame8 = 0.0, rect8 = 0.0;
			for (int y = pic.top; y < pic.bottom; ++y)
				for (int x = pic.left; x + 1 < pic.right; ++x)
				{
					const double d = std::fabs(code(x + 1, y) - code(x, y));
					all += d;
					if (x % 8 == 7) frame8 += d;
					if ((x - pic.left) % 8 == 7) rect8 += d;
				}
			for (int y = pic.top; y + 1 < pic.bottom; ++y)
				for (int x = pic.left; x < pic.right; ++x)
				{
					const double d = std::fabs(code(x, y + 1) - code(x, y));
					all += d;
					if (y % 8 == 7) frame8 += d;
					if ((y - pic.top) % 8 == 7) rect8 += d;
				}
			Assert::IsTrue(frame8 > 0.0 && frame8 == all && rect8 == 0.0, L"fixture: every step is on the frame grid, none on the rect's");

			P16Gate::GateRig r;
			r.Init(w, h, true);
			Assert::IsTrue(r.Step(51u, codes, pic), L"the fused step runs");
			VpUnit::CodingEvidence::GpuBlockOutput p16{};
			Assert::IsTrue(r.kernel->LastP16Output(&p16), L"P16 made (a GPU consumer is declared)");
			const std::vector<float> blk = Download<float>(r.fixture.Gpu(), static_cast<pl_tex>(p16.blockTex), 4);
			const std::vector<float> per = Download<float>(r.fixture.Gpu(), static_cast<pl_tex>(p16.periodTex), 4);
			double gpuAll = 0.0, gpuB8 = 0.0;
			for (size_t i = 0; i + 3 < blk.size(); i += 4)
				gpuAll += blk[i];
			for (size_t i = 0; i + 3 < per.size(); i += 4)
				gpuB8 += per[i];
			char line[200];
			snprintf(line, sizeof(line), "CE2 rect (%d,%d)-(%d,%d): all %.0f frame8 %.0f rect8 %.0f | gpu all %.0f b8 %.0f\n",
				pic.left, pic.top, pic.right, pic.bottom, all, frame8, rect8, gpuAll, gpuB8);
			Logger::WriteMessage(line);
			Assert::AreEqual(all, gpuAll, 0.5, L"negative control: the pass sums exactly the rect's steps");
			Assert::AreEqual(frame8, gpuB8, 0.5, L"the b8 sum is taken at the frame's 8-px boundaries");

			// The CPU law on the same frame: MeasureTile assumes its tile sits on the frame grid.
			const int n = 128;
			std::vector<float> norm(codes.size());
			for (size_t i = 0; i < codes.size(); ++i)
				norm[i] = float(codes[i]) / 1023.0f;
			const int fx = (pic.left + 15) & ~15, fy = (pic.top + 15) & ~15;
			Assert::IsTrue(fx + n <= pic.right && fy + n <= pic.bottom && pic.left + n <= pic.right && pic.top + n <= pic.bottom,
				L"fixture: both tiles inside the picture");
			const VpUnit::CodingEvidence::TileMeasure onFrame =
				VpUnit::CodingEvidence::MeasureTile(&norm[size_t(fy) * w + fx], w, n, 1023);
			const VpUnit::CodingEvidence::TileMeasure onRect =
				VpUnit::CodingEvidence::MeasureTile(&norm[size_t(pic.top) * w + pic.left], w, n, 1023);
			Assert::IsTrue(onFrame.blockiness > 1.5, L"the CPU law reads the planted blocking on the frame grid");
			Assert::IsTrue(onRect.blockiness < onFrame.blockiness, L"a rect-anchored tile misses it (the old GPU law)");
		}
	};

	// FP3 T3 (fp3-spec.md scope 2): the per-frame CPU summary of the fused P16 grids is read back without waiting and reduced ONCE with
	// the existing ReduceGpuBlocks into CodingEvidence::SummaryRegistry. RED on 6bd6f7e0e (no SetSummaryDemand / SummaryRegistry: the
	// lane has no CPU P16 summary; compile-excluded in the red phase). GPU harness (WARP unless VP_TEST_GPU=hardware).
	TEST_CLASS(LaneGpuP16SummaryWarpTests)
	{
	public:
		// The registry summary of each frame == ReduceGpuBlocks of that frame's own u6 / u7 grids, field for field (exact: the same
		// function on the same floats). Frames differ (distinct hashes) so a summary filed under the wrong seq fails. The drain bound is
		// derived: a frame not published within SummaryReadback::WaitFrames() later frames is marked missing by design, never waited for.
		BEGIN_TEST_METHOD_ATTRIBUTE(P16SummaryInTheRegistryIsReduceGpuBlocksOfTheSameGrids)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(P16SummaryInTheRegistryIsReduceGpuBlocksOfTheSameGrids)
		{
			using VpUnit::CodingEvidence::GpuFrameSummary;
			using VpUnit::CodingEvidence::SummaryEntry;
			using VpUnit::CodingEvidence::SummaryRegistry;
			P16Gate::GateRig r;
			r.Init(kW, kH, true);
			r.kernel->SetSummaryDemand(true);   // what the dispatcher sets when a P15 / P15c node is in the graph
			Assert::IsTrue(r.kernel->SummaryWanted());
			const FrameData f = MakeFrame();
			const RegionEvidence::Rect full{ 0, 0, kW, kH };
			auto codesOf = [&](int k)
			{
				std::vector<uint16_t> c = f.codes;
				for (uint16_t& v : c)
					v = uint16_t((std::min)(1023, int(v) + 5 * k));   // a distinct picture per frame (distinct hash)
				return c;
			};
			const int kFrames = 3;
			const uint64_t first = 61u;
			std::vector<GpuFrameSummary> expected;
			std::vector<uint64_t> epochs;
			for (int k = 0; k < kFrames; ++k)
			{
				Assert::IsTrue(r.Step(first + uint64_t(k), codesOf(k), full));
				VpUnit::CodingEvidence::GpuBlockOutput p16{};
				Assert::IsTrue(r.kernel->LastP16Output(&p16));
				const std::vector<float> blk = Download<float>(r.fixture.Gpu(), static_cast<pl_tex>(p16.blockTex), 4);
				const std::vector<float> per = Download<float>(r.fixture.Gpu(), static_cast<pl_tex>(p16.periodTex), 4);
				Assert::AreEqual(size_t(p16.gridW) * p16.gridH * 4u, blk.size(), L"fixture: the grid texture is gridW x gridH");
				expected.push_back(VpUnit::CodingEvidence::ReduceGpuBlocks(blk.data(), per.data(), int(p16.gridW), int(p16.gridH),
					int(p16.width), int(p16.height), p16.blockSize, p16.rectLeft, p16.rectTop, p16.rectRight, p16.rectBottom, p16.sourceBits));
				epochs.push_back(p16.epoch);
			}
			Assert::IsTrue(expected[0].frameHash32 != expected[1].frameHash32 && expected[1].frameHash32 != expected[2].frameHash32,
				L"fixture: the frames are distinct pictures");
			// Later frames drive the non-blocking poll; at most WaitFrames() of them (past that a frame is late by definition).
			SummaryRegistry& reg = SummaryRegistry::Instance();
			auto allIn = [&]()
			{
				for (int k = 0; k < kFrames; ++k)
					if (!reg.FindSeq(&r.host, first + uint64_t(k), nullptr))
						return false;
				return true;
			};
			const size_t drain = VpUnit::CodingEvidence::SummaryReadback::WaitFrames();
			for (size_t d = 0; d < drain && !allIn(); ++d)
				Assert::IsTrue(r.Step(first + uint64_t(kFrames) + d, codesOf(0), full));
			for (int k = 0; k < kFrames; ++k)
			{
				SummaryEntry e;
				Assert::IsTrue(reg.Find(&r.host, first + uint64_t(k), epochs[size_t(k)], &e), L"published under (host, seq, epoch)");
				Assert::IsFalse(e.missing, L"a summary, not a missing mark");
				const GpuFrameSummary& x = expected[size_t(k)];
				const GpuFrameSummary& g = e.summary;
				Assert::AreEqual(x.blockiness8, g.blockiness8);
				Assert::AreEqual(x.blockiness12, g.blockiness12);
				Assert::AreEqual(x.blockiness16, g.blockiness16);
				Assert::AreEqual(x.blockiness24, g.blockiness24);
				Assert::AreEqual(x.blockiness48, g.blockiness48);
				Assert::AreEqual(x.blockiness, g.blockiness);
				Assert::AreEqual(x.dominantPeriod, g.dominantPeriod);
				Assert::AreEqual(x.bandEdges, g.bandEdges);
				Assert::AreEqual(x.flatBlocks, g.flatBlocks);
				Assert::AreEqual(x.totalSubBlocks, g.totalSubBlocks);
				Assert::AreEqual(x.frameHash32, g.frameHash32, L"the frame's own grids (not a neighbour's)");
			}
			Assert::IsNotNull(r.kernel->Summary());
			Assert::IsTrue(r.kernel->Summary()->Counters().published >= uint64_t(kFrames));
			VpUnit::CodingEvidence::SummaryRegistry::Instance().ClearHost(&r.host);
		}

		// Negative control: P16 runs (a GPU coding consumer) but no P15 / P15c wants the summary (the dispatcher's default for every graph
		// without such a node): nothing is read back, allocated or published.
		BEGIN_TEST_METHOD_ATTRIBUTE(WithoutAFrameRoleNodeNoP16SummaryIsReadBack)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(WithoutAFrameRoleNodeNoP16SummaryIsReadBack)
		{
			P16Gate::GateRig r;
			r.Init(kW, kH, true);
			Assert::IsFalse(r.kernel->SummaryWanted(), L"the configured graph holds no P15 / P15c node");
			const FrameData f = MakeFrame();
			const RegionEvidence::Rect full{ 0, 0, kW, kH };
			const size_t frames = VpUnit::CodingEvidence::SummaryReadback::WaitFrames() + 1u;
			for (size_t k = 0; k < frames; ++k)
				Assert::IsTrue(r.Step(71u + k, f.codes, full));
			VpUnit::CodingEvidence::GpuBlockOutput p16{};
			Assert::IsTrue(r.kernel->LastP16Output(&p16), L"P16 itself is made");
			Assert::IsNull(r.kernel->Summary(), L"no readback object");
			Assert::AreEqual(size_t(0), VpUnit::CodingEvidence::SummaryRegistry::Instance().CountOf(&r.host), L"nothing published");
			Assert::IsFalse(VpUnit::CodingEvidence::SummaryRegistry::Instance().Active(&r.host));
		}
	};

	// LS-IN-LANE (lane epochs, U7 hygiene): the P11 bands-validity registry (LN-2) and the fused P16 integer sum (CE-3) on WARP.
	TEST_CLASS(LaneRegionLaneHygieneWarpTests)
	{
	public:
		// LN-2: a sampleable rgba32f pair on the P11 grid that no RegionStatsKernel::Step ever wrote (the texture of a rebuilt
		// device's new set, say) reports no bands; a slot the kernel wrote with P10 bound reports bands (positive control), the same
		// slot rewritten without P10 reports none.
		// Old behaviour that fails it: LookupSlotHasBands answers true for a texture it never recorded (LaneGpuRegionKernel.cpp
		// `it == SlotBandsRegistry().end() ? true : ...`), so a consumer reads an unwritten re_s2 as band energies.
		BEGIN_TEST_METHOD_ATTRIBUTE(OnlySlotsTheKernelRecordedReportBands)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(OnlySlotsTheKernelRecordedReportBands)
		{
			Rig r;
			r.Init();
			pl_tex_params tp{};
			tp.w = r.frame.grid.gw;
			tp.h = r.frame.grid.gh;
			tp.format = PlTexBackend::FindFormat(r.fixture.Gpu(), TexFormat::RGBA32F);
			tp.sampleable = true;
			ScopedPlTex freshS2Guard(r.fixture.Gpu(), pl_tex_create(r.fixture.Gpu(), &tp));
			ScopedPlTex freshS4Guard(r.fixture.Gpu(), pl_tex_create(r.fixture.Gpu(), &tp));
			pl_tex freshS2 = freshS2Guard.tex;
			pl_tex freshS4 = freshS4Guard.tex;
			const bool created = freshS2 != nullptr && freshS4 != nullptr;
			AcquireResult fresh;
			fresh.status = AcquireStatus::FilledAtRead;
			fresh.gpu.resource = const_cast<void*>(static_cast<const void*>(freshS2));
			fresh.gpu.view = const_cast<void*>(static_cast<const void*>(freshS4));
			const VpLaneProducts::P11BandTextures unrecorded = VpLaneProducts::ExtractP11BandTextures(fresh);
			const bool extracted = unrecorded.s2 == freshS2 && unrecorded.s4 == freshS4;
			const bool unrecordedHasBands = unrecorded.hasBands;
			freshS2Guard.Reset();
			freshS4Guard.Reset();
			Assert::IsTrue(created, L"two never-written rgba32f textures");
			Assert::IsTrue(extracted, L"the extraction accepts the handles (only the registry may refuse the bands)");
			Assert::IsFalse(unrecordedHasBands, L"a texture the kernel never recorded has no bands");

			const VpLaneProducts::GpuProductTextures* t11 = r.disp->TexturesOf(kP11RegionBlockStats);
			AcquireResult lane;
			lane.status = AcquireStatus::Reused;
			lane.gpu.resource = const_cast<void*>(static_cast<const void*>(t11->Ring(0, 0)));
			lane.gpu.textureSet = t11;
			lane.gpu.index = 0;
			lane.gpu.ringSlot = true;
			r.RunLane(r.Seq(), true);
			Assert::IsTrue(r.kernel->BandsUsed(), L"the lane run bound P10's bands");
			Assert::IsTrue(VpLaneProducts::ExtractP11BandTextures(lane).hasBands, L"positive control: a slot written with bands");
			r.RunLane(r.Seq(), false);
			Assert::IsFalse(r.kernel->BandsUsed(), L"the lane run without P10");
			Assert::IsFalse(VpLaneProducts::ExtractP11BandTextures(lane).hasBands, L"the same slot written without bands");
		}

		// CE-3: the fused pass's p16_sum_all (u6.x) for a 12-bit worst-case tile at B = 64 equals the exact integer sum computed here
		// (uint64, from the codes; nothing of the production law is used). The tile is a 0 / 4095 checkerboard: every horizontal and
		// vertical step inside the picture is 4095, the largest a pair can carry, so a block sums 8064..8192 steps of 4095 =
		// 33,022,080..33,546,240 > 2^24.
		// Old behaviour that fails it: the GLSL accumulates `float p16_sum_all += dh` (LaneGpuRegionKernel.cpp FusedBodyGlsl): above
		// 2^24 the float spacing is 2, each odd addend rounds, and the sum drifts by thousands (a float32 replay of the 8192
		// additions gives 33,550,332 for the exact 33,546,240).
		// Bar: exact equality, derived: every exact total is EVEN and below 2^25, a float32 value (checked), so an integer sum
		// stored once into the rgba32f texel is bit-exact.
		// Negative control (passes on the base too): the same tile at 8 bits (steps of 255, block sums <= 2,088,960 < 2^24).
		BEGIN_TEST_METHOD_ATTRIBUTE(FusedP16SumAllIsExactForTwelveBitSixtyFourPixelBlocks)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(FusedP16SumAllIsExactForTwelveBitSixtyFourPixelBlocks)
		{
			// BlockSizeFor(3072) = 64: floor(log2(3072 / 1080) + 0.5) = 2, 16 << 2. The narrow width keeps the WARP pass short.
			constexpr int w = 128, h = 3072;
			const int B = RegionEvidence::BlockSizeFor(h);
			Assert::AreEqual(64, B, L"precondition: 64 px blocks");
			const RegionEvidence::Grid grid = RegionEvidence::MakeGrid(w, h, B);
			const Dims dims{ uint32_t(w), uint32_t(h) };

			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			SkeletonGpuDispatcher disp(fixture.Gpu(), true);
			auto* kernel = new RegionStatsKernel();
			disp.AddKernel(std::unique_ptr<VpLaneProducts::IProductKernel>(new P10Stand()));
			disp.AddKernel(std::unique_ptr<VpLaneProducts::IProductKernel>(kernel));
			const Registry reg = VpLaneProducts::TapFormProducts(SkeletonProducts(true));
			ConsumerDecl c;
			c.id = 1;
			AddConsume(c, kP11RegionBlockStats);
			TierPlan p16Plan;
			P16Gate::DeclareGpuCodingConsumer(c, p16Plan, true);
			GraphSettings gs;
			gs.dims = dims;
			gs.queueDepth = 4;
			gs.laneLead = 1;
			const Graph graph = BuildGraph(reg, std::vector<ConsumerDecl>{ c }, gs);
			TierPlan plan;
			for (ProductId id : { kP10GrainSplit, kP11RegionBlockStats })
			{
				TierEntry e;
				e.id = id;
				e.backend = Backend::GpuCompute;
				e.grant = Grant::Lane;
				plan.entries.push_back(e);
			}
			plan.entries.insert(plan.entries.end(), p16Plan.entries.begin(), p16Plan.entries.end());
			Assert::IsTrue(disp.Configure(graph, reg, plan, dims), L"configure at 64 px blocks");
			const VpLaneProducts::GpuProductTextures* t11 = disp.TexturesOf(kP11RegionBlockStats);
			Assert::IsNotNull(t11);
			int host = 0;
			pl_tex_t fakeOfferTex{};
			fakeOfferTex.params.w = w;
			fakeOfferTex.params.h = h;
			ScopedRegionHost hostGuard(&host);
			kernel->BindHost(&host);
			const RegionEvidence::Rect fullPic{ 0, 0, w, h };

			uint64_t seq = 300u;
			for (int bits : { 8, 12 })
			{
				const int codeMax = (1 << bits) - 1;
				std::vector<int> codes(size_t(w) * h, 0);
				std::vector<uint16_t> msb(codes.size(), 0u);
				for (int y = 0; y < h; ++y)
					for (int x = 0; x < w; ++x)
					{
						codes[size_t(y) * w + x] = ((x + y) & 1) ? codeMax : 0;
						msb[size_t(y) * w + x] = static_cast<uint16_t>(codes[size_t(y) * w + x] << (16 - bits));
					}
				// The exact block sums: each pixel adds |right - here| and |below - here| when that neighbour is in the frame.
				std::vector<uint64_t> exact(grid.Count(), 0u);
				for (int y = 0; y < h; ++y)
					for (int x = 0; x < w; ++x)
					{
						const int here = codes[size_t(y) * w + x];
						uint64_t& s = exact[size_t(y / B) * grid.gw + size_t(x / B)];
						if (x + 1 < w)
							s += uint64_t(std::abs(codes[size_t(y) * w + x + 1] - here));
						if (y + 1 < h)
							s += uint64_t(std::abs(codes[size_t(y + 1) * w + x] - here));
					}

				++seq;
				Vpv::Capture::SourcePlanes::BeginFrame(&host);
				Vpv::Capture::SourcePlaneSet offer;
				offer.seq = seq;
				offer.generation = 1;
				offer.planes = 1;
				offer.tex[0] = &fakeOfferTex;
				offer.components[0] = 1;
				offer.sourceBits = bits;
				Assert::IsTrue(Vpv::Capture::SourcePlanes::Offer(&host, offer));
				pl_tex_params tp{};
				tp.w = w;
				tp.h = h;
				tp.format = PlTexBackend::FindFormat(fixture.Gpu(), TexFormat::R16);
				tp.sampleable = true;
				tp.initial_data = msb.data();
				ScopedPlTex extGuard(fixture.Gpu(), pl_tex_create(fixture.Gpu(), &tp));
				pl_tex ext = extGuard.tex;
				Assert::IsNotNull(ext);
				VpLaneProducts::KernelContext kc;
				kc.gpu = fixture.Gpu();
				kc.dispatch = disp.Dispatcher();
				kc.id = kP11RegionBlockStats;
				kc.seq = seq;
				kc.dims = dims;
				kc.live = true;
				kc.extended = ext;
				kc.picture = fullPic;
				for (size_t t = 0; t < 6; ++t)
					kc.out[t] = t11->Live(0, t);
				kc.outCount = 6;
				kc.inCount = 0;
				const bool stepped = kernel->Step(kc, 0);
				VpUnit::CodingEvidence::GpuBlockOutput p16{};
				const bool haveP16 = stepped && kernel->LastP16Output(&p16);
				std::vector<float> blk;
				if (haveP16)
					blk = Download<float>(fixture.Gpu(), static_cast<pl_tex>(p16.blockTex), 4);
				extGuard.Reset();
				Assert::IsTrue(stepped, L"fused P11+P16 Step");
				Assert::IsTrue(haveP16, L"the fused P16 output");
				Assert::AreEqual(bits, p16.sourceBits, L"the offered source bits reach P16");
				Assert::AreEqual(grid.Count() * 4u, blk.size(), L"one rgba texel per block");

				uint64_t largest = 0;
				int wrong = 0;
				for (size_t i = 0; i < grid.Count(); ++i)
				{
					largest = (std::max)(largest, exact[i]);
					Assert::IsTrue(uint64_t(double(float(exact[i]))) == exact[i], L"the exact total is a float32 value (bar derivation)");
					if (double(blk[i * 4 + 0]) != double(exact[i]))
					{
						if (wrong < 4)
						{
							char first[160];
							snprintf(first, sizeof(first), "P16_SUM_ALL %d-bit block %zu: got %.1f exact %llu\n", bits, i, double(blk[i * 4 + 0]),
								static_cast<unsigned long long>(exact[i]));
							Logger::WriteMessage(first);
						}
						++wrong;
					}
				}
				if (bits == 12)
					Assert::IsTrue(largest > (uint64_t(1) << 24), L"non-vacuous: the 12-bit tile crosses float's exact integer range");
				else
					Assert::IsTrue(largest < (uint64_t(1) << 24), L"control: the 8-bit tile stays inside float's exact integer range");
				Assert::AreEqual(0, wrong, bits == 12 ? L"12-bit sum_all is the exact integer sum" : L"control: 8-bit sum_all is exact");
			}
			Vpv::Capture::SourcePlanes::Forget(&host);
			VpUnit::CodingEvidence::GpuRegistry::Instance().ClearHost(&host);
		}

		// AUD02-G26: CodingEvidence::SummaryReadback SyncGeneration, missingInvalid (grid mismatch + NaN),
		// droppedCleared, missingNoStaging, and missingLate + orphaned-slot ring recovery.
		BEGIN_TEST_METHOD_ATTRIBUTE(SummaryReadbackHandlesInvalidNaNClearedNoStagingAndLateRecovery)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SummaryReadbackHandlesInvalidNaNClearedNoStagingAndLateRecovery)
		{
			namespace CE = VpUnit::CodingEvidence;
			std::string plLog;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"WARP libplacebo GPU fixture");
			fixture.CaptureLog(&plLog);
			pl_gpu gpu = fixture.Gpu();

			int host = 0;
			struct ScopedSummaryHost
			{
				const void* h = nullptr;
				~ScopedSummaryHost()
				{
					if (h)
						CE::SummaryRegistry::Instance().ClearHost(h);
				}
			} hostGuard{ &host };
			CE::SummaryRegistry::Instance().ClearHost(&host);

			struct ScopedDeferredFlush
			{
				~ScopedDeferredFlush()
				{
					if (LedDrive::DeferredCopies::ForThisThread().Armed() || LedDrive::DeferredCopies::ForThisThread().Pending() > 0u)
						LedDrive::DeferredCopies::ForThisThread().Flush();
				}
			};

			struct ScopedTex
			{
				pl_gpu g = nullptr;
				pl_tex t = nullptr;
				~ScopedTex() { if (g && t) pl_tex_destroy(g, &t); }
			};

			constexpr int kDim = 64, kBlk = 16, kGw = 4, kGh = 4;
			std::vector<uint16_t> msb10(size_t(kDim) * size_t(kDim), 0u);
			for (int y = 0; y < kDim; ++y)
				for (int x = 0; x < kDim; ++x)
				{
					const int c10 = (((x / 8) + (y / 8)) & 1) ? 700 : 260;
					msb10[size_t(y) * size_t(kDim) + size_t(x)] = static_cast<uint16_t>(c10 << 6);
				}
			std::vector<float> blkRef, perRef;
			CE::ComputeGpuBlockReference(msb10.data(), kDim, kDim, kDim, kBlk, 0, 0, kDim, kDim, 10, blkRef, perRef);
			std::vector<float> nanBlk = blkRef;
			nanBlk[0] = std::nanf("");

			pl_fmt rgba32f = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32, PL_FMT_CAP_SAMPLEABLE);
			Assert::IsNotNull(rgba32f, L"rgba32f format");
			auto makeRgba = [&](const std::vector<float>& data) -> pl_tex {
				pl_tex_params tp{};
				tp.w = kGw;
				tp.h = kGh;
				tp.format = rgba32f;
				tp.sampleable = true;
				tp.blit_src = true;
				tp.initial_data = data.data();
				pl_tex t = pl_tex_create(gpu, &tp);
				Assert::IsNotNull(t, L"rgba32f test texture created");
				return t;
			};

			ScopedTex validBlock{ gpu, makeRgba(blkRef) };
			ScopedTex validPeriod{ gpu, makeRgba(perRef) };
			ScopedTex nanBlock{ gpu, makeRgba(nanBlk) };

			CE::SummaryReadback rb;
			struct ScopedRb
			{
				CE::SummaryReadback* r = nullptr;
				const void* h = nullptr;
				~ScopedRb() { if (r) r->Release(h); }
			} rbGuard{ &rb, &host };
			ScopedDeferredFlush deferredGuard;

			Assert::IsTrue(rb.Prepare(gpu, kGw, kGh), L"SummaryReadback prepared");

			auto makeOut = [&](uint64_t seq, pl_tex blkTex, uint32_t gw) {
				CE::GpuBlockOutput o{};
				o.blockTex = const_cast<pl_tex_t*>(blkTex);
				o.periodTex = const_cast<pl_tex_t*>(validPeriod.t);
				o.seq = seq;
				o.epoch = 1u;
				o.width = kDim;
				o.height = kDim;
				o.gridW = gw;
				o.gridH = kGh;
				o.blockSize = kBlk;
				o.sourceBits = 10;
				o.rectRight = kDim;
				o.rectBottom = kDim;
				return o;
			};

			// (1) Mismatched gridW -> missingInvalid == 1 and registry marks missing.
			rb.Submit(&host, makeOut(1u, validBlock.t, kGw + 1));
			Assert::AreEqual(uint64_t(1), rb.Counters().missingInvalid, L"mismatched gridW increments missingInvalid");
			CE::SummaryEntry e{};
			Assert::IsTrue(CE::SummaryRegistry::Instance().Find(&host, 1u, 1u, &e) && e.missing,
				L"mismatched gridW publishes missing mark");

			auto pollUntil = [&](auto&& pred) {
				for (int ms = 0; ms < 2000; ++ms)
				{
					rb.Poll(&host);
					if (pred())
						return true;
					std::this_thread::sleep_for(std::chrono::milliseconds(1));
				}
				return pred();
			};

			// (2) NaN blockTex -> ReduceGpuBlocks fails closed (hash 0) -> missingInvalid == 2.
			rb.Submit(&host, makeOut(2u, nanBlock.t, kGw));
			pl_gpu_finish(gpu);
			Assert::IsTrue(pollUntil([&] { return CE::SummaryRegistry::Instance().Find(&host, 2u, 1u, &e); }),
				L"NaN blockTex readback completes within 2000 ms");
			Assert::AreEqual(uint64_t(2), rb.Counters().missingInvalid, L"NaN blockTex increments missingInvalid");
			Assert::IsTrue(CE::SummaryRegistry::Instance().Find(&host, 2u, 1u, &e) && e.missing,
				L"NaN blockTex publishes missing mark");

			// (3) Positive control (no clear) publishes summary; ClearHost while in flight drops it (SyncGeneration).
			rb.Submit(&host, makeOut(3u, validBlock.t, kGw));
			pl_gpu_finish(gpu);
			Assert::IsTrue(pollUntil([&] { return CE::SummaryRegistry::Instance().Find(&host, 3u, 1u, &e); }),
				L"control: valid frame readback completes within 2000 ms");
			Assert::AreEqual(uint64_t(1), rb.Counters().published, L"control: valid frame publishes summary");
			Assert::IsTrue(CE::SummaryRegistry::Instance().Find(&host, 3u, 1u, &e) && !e.missing && e.summary.frameHash32 != 0u,
				L"control: published summary is non-missing with non-zero hash");

			rb.Submit(&host, makeOut(4u, validBlock.t, kGw));
			CE::SummaryRegistry::Instance().ClearHost(&host);
			pl_gpu_finish(gpu);
			Assert::IsTrue(pollUntil([&] { return rb.Counters().droppedCleared >= 1u; }),
				L"ClearHost while in flight completes and increments droppedCleared within 2000 ms");
			Assert::IsTrue(rb.Counters().droppedCleared >= 1u, L"ClearHost while in flight increments droppedCleared");
			Assert::IsFalse(CE::SummaryRegistry::Instance().Find(&host, 4u, 1u, &e),
				L"cleared-era frame is never published into the new era");

			// (4) Exhaust staging with Slots() + 2 deferred unpolled submits -> missingNoStaging; jump seq -> missingLate;
			// then Flush + finish + Poll reclaims orphaned slots for new published frames.
			const size_t slots = CE::SummaryReadback::Slots();
			LedDrive::DeferredCopies::ForThisThread().Arm();
			for (size_t i = 0; i < slots + 2u; ++i)
				rb.Submit(&host, makeOut(10u + i, validBlock.t, kGw));
			Assert::IsTrue(rb.Counters().missingNoStaging >= 1u, L"overflowing staging ring increments missingNoStaging");

			const uint64_t jumpSeq = 10u + uint64_t(slots) * 2u + 2u;
			rb.Submit(&host, makeOut(jumpSeq, validBlock.t, kGw));
			rb.Poll(&host);
			Assert::IsTrue(rb.Counters().missingLate >= 1u, L"jumping seq past Slots() marks pending frames missingLate");

			LedDrive::DeferredCopies::ForThisThread().Flush();
			pl_gpu_finish(gpu);
			for (int i = 0; i < 100; ++i)
			{
				rb.Poll(&host);
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
			const uint64_t pubBefore = rb.Counters().published;
			rb.Submit(&host, makeOut(jumpSeq + 1u, validBlock.t, kGw));
			pl_gpu_finish(gpu);
			Assert::IsTrue(pollUntil([&] { return CE::SummaryRegistry::Instance().Find(&host, jumpSeq + 1u, 1u, &e); }),
				L"recovered readback completes within 2000 ms");
			Assert::AreEqual(pubBefore + 1u, rb.Counters().published,
				L"orphaned slots reclaimed via EvictReadyOlderThan so subsequent frame publishes");
			Assert::IsTrue(CE::SummaryRegistry::Instance().Find(&host, jumpSeq + 1u, 1u, &e) && !e.missing && e.summary.frameHash32 != 0u,
				L"recovered readback publishes valid summary");
			AssertCleanLibplaceboLog(plLog);
		}
	};

	// LN-2 on the CPU (no device): ExtractP11BandTextures on handles no kernel ever recorded.
	TEST_CLASS(LaneRegionBandsRegistryTests)
	{
	public:
		// (d) The pass GLSL is pinned (FNV-1a 64 over header, newline, body). Pure CPU; moved out of the GpuWarp class.
		TEST_METHOD(PassFingerprintIsPinned)
		{
			constexpr uint64_t kPinned = 0x75043EEA311B17A7ull;
			static_assert(kPinned != 0ull, "kPinned must be pinned");
			const uint64_t fp = RegionStatsKernel::PassFingerprint();
			char msg[120];
			snprintf(msg, sizeof(msg), "P11_KERNEL_FINGERPRINT 0x%016llXull\n", static_cast<unsigned long long>(fp));
			Logger::WriteMessage(msg);
			Assert::IsTrue(RegionStatsKernel::HeaderGlsl().find("floor(texelFetch(re_src, q, 0).x * 65535.0 + 0.5) / 64.0") != std::string::npos,
				L"the tap header decodes exact codes");
			Assert::IsTrue(RegionStatsKernel::BodyGlsl().find("re_bands, blk, 0).zwyx") != std::string::npos &&
				RegionStatsKernel::BodyGlsl().find("re_s5") != std::string::npos, L"the tap body swizzles the bands and writes aux");
			Assert::AreEqual(kPinned, fp, L"the P11 pass GLSL changed: re-pin deliberately");
		}

		// Old behaviour that fails it: LookupSlotHasBands defaults to true for an unrecorded handle.
		// Negative control: an s2 with fewer than 3 components is refused by the extraction itself (null, no bands) on every
		// version, so a false from the registry is told apart from a refused extraction (the first assertion shows extraction ran).
		TEST_METHOD(ForeignTextureHandlesReportNoBands)
		{
			pl_fmt_t rgba{};
			rgba.num_components = 4;
			pl_tex_t s2{};
			pl_tex_t s4{};
			for (pl_tex_t* t : { &s2, &s4 })
			{
				t->params.w = 4;
				t->params.h = 4;
				t->params.sampleable = true;
				t->params.format = &rgba;
			}
			AcquireResult res;
			res.status = AcquireStatus::FilledAtRead;
			res.gpu.resource = &s2;
			res.gpu.view = &s4;
			const VpLaneProducts::P11BandTextures bt = VpLaneProducts::ExtractP11BandTextures(res);
			Assert::IsTrue(bt.s2 == &s2 && bt.s4 == &s4, L"the extraction accepts the handles");
			Assert::IsFalse(bt.hasBands, L"an unrecorded handle has no bands");

			pl_fmt_t rg{};
			rg.num_components = 2;
			s2.params.format = &rg;
			const VpLaneProducts::P11BandTextures refused = VpLaneProducts::ExtractP11BandTextures(res);
			Assert::IsTrue(refused.s2 == nullptr && !refused.hasBands, L"control: a refused extraction has no s2 and no bands");
		}
	};
}
