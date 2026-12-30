// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// 70b G4: the P12 light level GPU kernel (LightLevelKernel) on the libplacebo WARP device (TargetLutGpuFixture; WARP unless
// VP_TEST_GPU=hardware): equal to the CPU float mirror LightLevel::Blocks::BlockOut<float> on a synthetic P11 input, a
// three frame chain whose lane form (frame 0 through SkeletonGpuDispatcher::Dispatch with pinned slots, the later frames
// through the same kernel with a lane-style context: the dispatcher finds a product's own previous frame only through a
// live AnalysisLane) equals the live form bit for bit, the missing-P11 frame level with its visible fallback, the pass GLSL
// pinned by a fingerprint, and (CPU only) the truth table of LightLevelBeginGate.
#include "pch.h"
#include <VP-V/tests/VpLutGpuTestSupport.h>
#include <VP-V/core/FrameAnalysisStore.h>
#include <VP-V/core/ProductGraph.h>
#include <VP-V/modules/control/skeleton/SkeletonModule.h>
#include <VP-V/modules/control/skeleton/gpu/SkeletonGpuDispatcher.h>
#include <VP-V/modules/input/source_analysis/SourceFrameTap.h>
#include <VP-V/modules/input/source_analysis/lane/LaneGpuLightKernel.h>
#include <VP-V/modules/input/source_analysis/lane/LaneGpuProducts.h>
#include <VP-V/modules/input/source_analysis/lane/LaneGpuRegionKernel.h>
#include <VP-V/modules/input/source_analysis/light_level/LightLevelBlocks.h>
#include <VP-V/modules/input/source_analysis/regions/RegionEvidence.h>
#include <VP-V/modules/input/source_analysis/regions/RegionEvidenceGlsl.h>
#include <VP-V/modules/repair/grain_split/GrainSplitVariantOwner.h>

#include <libplacebo/dispatch.h>
#include <libplacebo/shaders/custom.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace VideoProcessorTest
{
	namespace
	{
		using namespace VpSkeleton;
		using Vpv::Skeleton::SkeletonGpuDispatcher;
		using VpLaneProducts::LightLevelKernel;
		namespace RE = RegionEvidence;
		namespace LB = LightLevel::Blocks;

		constexpr int kW = 320, kH = 768;   // B = BlockSizeFor(768) = 16: inside the declaration's 16 px upper bound
		constexpr double kAplCode10 = 400.0;
		constexpr double kFps = 50.0;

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
			c.description = "P12 kernel test copy";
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

		// A P10 stand-in with the real Compact layout (the declaration of SkeletonProducts(true)); P12 never reads it, but it is
		// an input of P11 in the graph, so the dispatcher needs a kernel for it.
		class P10Stand : public VpLaneProducts::IProductKernel
		{
		public:
			ProductId Product() const override { return kP10GrainSplit; }
			ProductTexLayout Layout(Dims d) const override
			{
				const RE::Grid g = RE::MakeGrid(int(d.width), int(d.height), RE::BlockSizeFor(int(d.height)));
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

		// A P11 stand-in with the real layout (6 absolute rgba32f grids); the test fills S0, S3, S4 itself.
		class P11Stand : public VpLaneProducts::IProductKernel
		{
		public:
			ProductId Product() const override { return kP11RegionBlockStats; }
			ProductTexLayout Layout(Dims d) const override
			{
				const RE::Grid g = RE::MakeGrid(int(d.width), int(d.height), RE::BlockSizeFor(int(d.height)));
				ProductTexLayout l;
				for (int t = 0; t < 6; ++t)
				{
					TexTerm term;
					term.shift = 4;
					term.fmt = TexFormat::RGBA32F;
					term.absW = uint32_t(g.gw);
					term.absH = uint32_t(g.gh);
					l.terms.push_back(term);
				}
				return l;
			}
			uint32_t Steps(Dims) const override { return 1; }
			bool NeedsTap() const override { return false; }
			bool Step(VpLaneProducts::KernelContext&, uint32_t) override { return true; }
			void Release(pl_gpu) override {}
		};

		LightLevel::Settings Defaults()
		{
			return LightLevel::Read([](const std::string&, std::string&) { return false; });
		}

		LightLevel::Context Ctx(LightLevel::Context::Kind kind, double peak)
		{
			LightLevel::Context c;
			c.kind = kind;
			c.sourcePeakNits = peak;
			return c;
		}

		std::vector<float> TexelsFor(const LightLevel::Context& ctx)
		{
			return LightLevel::PackTexels(LightLevel::Build(Defaults(), ctx));
		}

		const LightLevel::Context::Kind kSdr = LightLevel::Context::Sdr;

		struct Rig
		{
			TargetLutGpuFixture fixture;
			std::unique_ptr<SkeletonGpuDispatcher> disp;
			LightLevelKernel* kernel = nullptr;
			Registry reg = VpLaneProducts::TapFormProducts(SkeletonProducts(true));
			Graph graph;
			TierPlan plan;
			Dims dims{ uint32_t(kW), uint32_t(kH) };
			RE::Grid grid;
			RE::Rect pic;
			std::vector<uint8_t> p4 = std::vector<uint8_t>(VpLaneProducts::kStatsBytes, 0);
			std::vector<float> stats[3];   // synthetic P11 stats of three frames (kStatsChannels per block)

			void Init()
			{
				Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
				disp.reset(new SkeletonGpuDispatcher(fixture.Gpu(), true));
				kernel = new LightLevelKernel();
				kernel->SetFrameRate(kFps);
				disp->AddKernel(std::unique_ptr<VpLaneProducts::IProductKernel>(new P10Stand()));
				disp->AddKernel(std::unique_ptr<VpLaneProducts::IProductKernel>(new P11Stand()));
				disp->AddKernel(std::unique_ptr<VpLaneProducts::IProductKernel>(kernel));
				ConsumerDecl c;
				c.id = 1;
				AddConsume(c, kP12LightLevel);
				GraphSettings gs;
				gs.dims = dims;
				gs.queueDepth = 4;
				gs.laneLead = 1;
				graph = BuildGraph(reg, std::vector<ConsumerDecl>{ c }, gs);
				for (ProductId id : { kP10GrainSplit, kP11RegionBlockStats, kP12LightLevel })
				{
					TierEntry e;
					e.id = id;
					e.backend = Backend::GpuCompute;
					e.grant = Grant::Lane;
					plan.entries.push_back(e);
				}
				{ const bool cfgOk = disp->Configure(graph, reg, plan, dims); std::string why = disp->LastError(); for (const FallbackCatalog::Decision& fd : disp->Fallbacks()) if (fd.engaged) why += " | " + fd.id + ": " + fd.reason; Assert::IsTrue(cfgOk, (L"configure: " + std::wstring(why.begin(), why.end())).c_str()); }
				grid = RE::MakeGrid(kW, kH, RE::BlockSizeFor(kH));
				pic.left = 0;
				pic.top = 96;
				pic.right = kW;
				pic.bottom = 672;   // letterbox; even edges: P4's half-plane rect maps back exactly
				VpLaneProducts::SourceStatsRecord rec;
				rec.rectFound = 1;
				rec.rectX0 = uint32_t(pic.left / 2);
				rec.rectY0 = uint32_t(pic.top / 2);
				rec.rectX1 = uint32_t(pic.right / 2);
				rec.rectY1 = uint32_t(pic.bottom / 2);
				rec.pixelCount = 1000;
				rec.mean = uint32_t(kAplCode10 * 64.0);   // 16-bit scale: the LUT code is mean / 64
				VpLaneProducts::WriteStatsRecord(rec, p4.data(), p4.size());
				const std::vector<float> sdr = TexelsFor(Ctx(kSdr, 0.0));
				for (int f = 0; f < 3; ++f)
					MakeStats(f, sdr, stats[f]);
				const Node& n12 = NodeOf(kP12LightLevel);
				Assert::IsTrue(n12.ring >= 2 && n12.livePool >= 2, L"P12 keeps two ring slots and two live buffers (history 1)");
			}

			// Synthetic P11 stats: coverage 1 inside the letterbox rows (a few partial 0.25 blocks), mean code drifting with the
			// frame, the LUT's J as the mean PQ, grain N >= 0 except on a few blocks.
			void MakeStats(int f, const std::vector<float>& texels, std::vector<float>& out) const
			{
				const size_t n = grid.Count();
				out.assign(n * RE::kStatsChannels, 0.0f);
				for (int by = 0; by < grid.gh; ++by)
					for (int bx = 0; bx < grid.gw; ++bx)
					{
						const size_t i = size_t(by) * grid.gw + bx;
						float* s = &out[i * RE::kStatsChannels];
						const int y0 = by * grid.B, y1 = y0 + grid.B;
						const bool inside = y0 >= pic.top && y1 <= pic.bottom;
						float cov = inside ? 1.0f : 0.0f;
						if (inside && i % 17u == 3u)
							cov = 0.25f;
						const float meanY = 150.0f + 6.0f * float(bx) + 3.0f * float(by) + 40.0f * float(f) + float((bx * 7 + by * 3) % 11);
						s[RE::kMeanY] = cov > 0.0f ? meanY : 0.0f;
						s[RE::kMeanPq] = cov > 0.0f ? LightLevel::FetchPacked<float>(texels.data(), meanY).J : 0.0f;
						s[RE::kCoverage] = cov;
						s[RE::kStatN] = (cov > 0.0f && i % 9u != 0u) ? 1.0f + float(i % 5u) * 0.5f : -1.0f;
					}
			}

			const Node& NodeOf(ProductId id) const
			{
				for (const Node& n : graph.nodes)
					if (n.id == id)
						return n;
				Assert::Fail(L"node not in the graph");
				return graph.nodes[0];
			}

			// A frame number whose P11 ring slot is 0 (the slot FillP11 writes), plus f.
			uint64_t Seq0() const { return uint64_t(NodeOf(kP11RegionBlockStats).ring) * 2u; }

			pl_tex Upload(const std::vector<float>& rgba)
			{
				pl_tex_params tp{};
				tp.w = grid.gw;
				tp.h = grid.gh;
				tp.format = PlTexBackend::FindFormat(fixture.Gpu(), TexFormat::RGBA32F);
				tp.sampleable = true;
				tp.initial_data = rgba.data();
				pl_tex t = pl_tex_create(fixture.Gpu(), &tp);
				Assert::IsNotNull(t, L"stats source texture");
				return t;
			}

			// P11's S0, S3, S4 of frame f into ring slot 0 and live buffer 0.
			void FillP11(int f)
			{
				const GpuProductTexturesPtr t11 = disp->TexturesOf(kP11RegionBlockStats);
				Assert::IsNotNull(t11, L"P11 stand-in textures");
				for (size_t t : { size_t(0), size_t(3), size_t(4) })
				{
					std::vector<float> rgba(grid.Count() * 4);
					for (size_t i = 0; i < grid.Count(); ++i)
						for (size_t c = 0; c < 4; ++c)
							rgba[i * 4 + c] = stats[f][i * RE::kStatsChannels + t * 4 + c];
					struct ScopedSrcTex
					{
						pl_gpu g;
						pl_tex t;
						~ScopedSrcTex() { if (g && t) pl_tex_destroy(g, &t); }
					} srcGuard{ fixture.Gpu(), Upload(rgba) };
					Assert::IsTrue(CopyPass(disp->Dispatcher(), srcGuard.t, t11->Ring(0, t)), L"fill the ring stats");
					Assert::IsTrue(CopyPass(disp->Dispatcher(), srcGuard.t, t11->Live(0, t)), L"fill the live stats");
				}
			}

			using GpuProductTexturesPtr = const VpLaneProducts::GpuProductTextures*;

			// The lane form of frame 0: one Dispatch of the P12 job into ring slot 0 (no AnalysisLane: no own previous frame).
			void RunLaneDispatch(uint64_t seq, bool withP11, bool withP4)
			{
				const Node& n12 = NodeOf(kP12LightLevel);
				const Node& n11 = NodeOf(kP11RegionBlockStats);
				SlotSet set11(kP11RegionBlockStats, uint16_t(n11.ring), uint16_t(n11.livePool));
				SlotSet set4(kP4SourceStats, 2, 1);
				LaneInputs pins;
				pins.count = n12.inputCount;
				for (size_t k = 0; k < n12.inputCount; ++k)
				{
					pins.liveIndex[k] = -1;
					pins.seqs[k] = seq;
					pins.sets[k] = nullptr;
					if (n12.inputs[k].product == kP11RegionBlockStats && withP11)
						pins.sets[k] = &set11;
					else if (n12.inputs[k].product == kP4SourceStats && withP4)
						pins.sets[k] = &set4;
				}
				LaneJobContext job;
				job.node = &n12;
				job.seq = seq;
				job.ringSlot = 0;
				job.inputs = &pins;
				for (size_t k = 0; k < n12.inputCount; ++k)
					if (n12.inputs[k].product == kP4SourceStats)
						job.inputData[k] = p4.data();
				Assert::IsTrue(disp->Dispatch(job, 0, 1), L"the P12 lane chunk");
			}

			VpLaneProducts::KernelContext MakeContext(uint64_t seq, bool live, bool withP11, bool withP4) const
			{
				VpLaneProducts::KernelContext c;
				c.gpu = fixture.Gpu();
				c.dispatch = disp->Dispatcher();
				c.id = kP12LightLevel;
				c.seq = seq;
				c.dims = dims;
				c.live = live;
				c.own = disp->TexturesOf(kP12LightLevel);
				c.picture = VpLaneProducts::PictureFromStats(withP4 ? p4.data() : nullptr, p4.size(), kW, kH);
				c.inCount = 2;
				c.in[0].id = kP11RegionBlockStats;
				c.in[0].tex = disp->TexturesOf(kP11RegionBlockStats);
				c.in[0].ringSlot = live ? -1 : 0;
				c.in[0].live = live ? 0 : -1;
				c.in[0].missing = !withP11;
				c.in[1].id = kP4SourceStats;
				c.in[1].cpu = p4.data();
				c.in[1].cpuBytes = p4.size();
				c.in[1].missing = !withP4;
				c.missing = (withP11 ? 0u : 1u) | (withP4 ? 0u : 2u);
				return c;
			}

			// The same kernel with a lane-style context (ring slots, the own previous frame at ring slot `prev`) or the live
			// form (live buffers, previous at live buffer `prev`); prev < 0 = none.
			// `epoch`: the memo/queue discontinuity epoch of the frame (KernelContext::epoch; LN-3 keys the one-pole on it).
			void RunKernel(uint64_t seq, bool live, int out, int prev, bool withP11 = true, bool withP4 = true, uint64_t epoch = 0)
			{
				VpLaneProducts::KernelContext c = MakeContext(seq, live, withP11, withP4);
				c.epoch = epoch;
				c.out[0] = live ? c.own->Live(size_t(out), 0) : c.own->Ring(size_t(out), 0);
				c.outCount = 1;
				if (live)
					c.ownPrevLive = prev;
				else
					c.ownPrevRingSlot = prev;
				Assert::IsTrue(kernel->Step(c, 0), L"the P12 step");
			}

			std::vector<float> Out(bool live, int slot) const
			{
				const VpLaneProducts::GpuProductTextures* t = disp->TexturesOf(kP12LightLevel);
				return Download<float>(fixture.Gpu(), live ? t->Live(size_t(slot), 0) : t->Ring(size_t(slot), 0), 4);
			}

			// The CPU float mirror of one frame. mode 1 = frame level (every block: frameJ, V, conf 0).
			std::vector<float> Mirror(const std::vector<float>& statsF, const std::vector<float>& texels, const std::vector<float>* prev,
				bool full, bool haveApl) const
			{
				LB::Params p = LB::ParamsFor(kW, kH, VpLaneProducts::PictureFromStats(p4.data(), p4.size(), kW, kH), grid.B);
				p.frameRateHz = kFps;
				const LB::Kernel kern = LB::KernelFor(p);
				const float alpha = float(LB::TemporalAlpha(p));
				float frameJ = 0.0f, frameV = 0.0f;
				if (haveApl)
				{
					const LightLevel::PackedEntry<float> e = LightLevel::FetchPacked<float>(texels.data(), float(kAplCode10));
					frameJ = e.J;
					frameV = (std::min)(e.V, float(LB::kVCap));
				}
				std::vector<float> m(grid.Count() * 4, 0.0f);
				for (int by = 0; by < grid.gh; ++by)
					for (int bx = 0; bx < grid.gw; ++bx)
					{
						float o[4];
						if (full)
							LB::BlockOut<float>(p, kern, grid.gw, grid.gh, statsF.data(), RE::kStatsChannels, texels.data(), frameJ, 1.0f,
								prev ? prev->data() : nullptr, prev == nullptr, alpha, bx, by, o);
						else
						{
							o[0] = o[1] = frameJ;
							o[2] = frameV;
							o[3] = float(p.frameLevelConf);
						}
						for (int c = 0; c < 4; ++c)
							m[(size_t(by) * grid.gw + bx) * 4 + c] = o[c];
					}
				return m;
			}
		};

		// Relative difference (the tolerance of LightLevelBlocksWarpTests); returns the number of values out of tolerance.
		int Compare(const std::vector<float>& got, const std::vector<float>& want, const char* label, double* worstOut = nullptr)
		{
			int bad = 0;
			double worst = 0.0;
			Assert::IsTrue(got.size() == want.size(), L"size");
			for (size_t i = 0; i < got.size(); ++i)
			{
				const double err = std::fabs(double(got[i]) - double(want[i])) / (std::max)(std::fabs(double(want[i])), 1.0);
				worst = (std::max)(worst, err);
				if (err > 2e-4)
				{
					if (bad < 4)
					{
						char first[160];
						snprintf(first, sizeof(first), "P12_KERNEL %s first bad value %zu (component %zu): got %.6g want %.6g\n", label, i, i % 4,
							double(got[i]), double(want[i]));
						Logger::WriteMessage(first);
					}
					++bad;
				}
			}
			char msg[200];
			snprintf(msg, sizeof(msg), "P12_KERNEL %s values=%zu bad=%d worst=%.2e\n", label, got.size(), bad, worst);
			Logger::WriteMessage(msg);
			if (worstOut)
				*worstOut = worst;
			return bad;
		}

		bool SameBits(const std::vector<float>& a, const std::vector<float>& b)
		{
			return a.size() == b.size() && std::memcmp(a.data(), b.data(), a.size() * sizeof(float)) == 0;
		}

		// By value (Fallbacks() returns a temporary); an empty id = not listed.
		FallbackCatalog::Decision Find(const std::vector<FallbackCatalog::Decision>& v, const char* id)
		{
			for (const auto& d : v)
				if (d.id == id)
					return d;
			return FallbackCatalog::Decision();
		}
	}

	TEST_CLASS(LaneGpuLightKernelWarpTests)
	{
	public:
		// (a) Golden: the lane kernel (frame 0, reset) equals BlockOut<float> on a synthetic P11 input, for the default
		// context and, after SetSettings, for an HDR-to-SDR LUT (the LUT is rebuilt and uploaded).
		BEGIN_TEST_METHOD_ATTRIBUTE(KernelMatchesTheCpuReference)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(KernelMatchesTheCpuReference)
		{
			Rig r;
			r.Init();
			const uint64_t seq = r.Seq0();
			for (int pass = 0; pass < 2; ++pass)
			{
				const LightLevel::Context ctx = pass == 0 ? Ctx(kSdr, 0.0) : Ctx(LightLevel::Context::HdrToSdr, 1000.0);
				if (pass == 1)
				{
					FallbackCatalog::Decision d = Find(r.kernel->Fallbacks(), "light_level_display");
					Assert::IsTrue(!d.id.empty() && d.engaged, L"display facts: defaults is shown until the settings are supplied");
					Assert::IsTrue(d.reason.find("display facts: defaults") != std::string::npos, L"the reason names the fallback");
					r.kernel->SetSettings(Defaults(), ctx);
					FallbackCatalog::Decision d2 = Find(r.kernel->Fallbacks(), "light_level_display");
					Assert::IsTrue(!d2.id.empty() && !d2.engaged, L"released once the facts are supplied");
				}
				const std::vector<float> texels = TexelsFor(ctx);
				r.FillP11(0);
				r.RunLaneDispatch(seq, true, true);
				Assert::IsTrue(r.kernel->LastFull() && !r.kernel->LastUsedPrev(), L"full mode, reset");
				Assert::IsTrue(r.kernel->LutFingerprint() == LightLevel::Build(Defaults(), ctx).fingerprint, L"the LUT is the CPU LUT");
				const std::vector<float> got = r.Out(false, 0);
				const std::vector<float> want = r.Mirror(r.stats[0], texels, nullptr, true, true);
				Assert::IsTrue(Compare(got, want, pass == 0 ? "golden_default" : "golden_hdr_to_sdr") == 0, L"the kernel differs from BlockOut<float>");
				int conf = 0, zero = 0;
				for (size_t i = 0; i < r.grid.Count(); ++i)
				{
					conf += got[i * 4 + 3] > 0.0f ? 1 : 0;
					zero += got[i * 4 + 3] == 0.0f ? 1 : 0;
				}
				Assert::IsTrue(conf > 0 && zero > 0, L"the scene reaches confident picture blocks and bar blocks");
			}
		}

		// (b) Three frames: the lane form equals the live form bit for bit; frame 0 resets, frames 1 and 2 smooth on the previous
		// frame (ring slot / live buffer of seq - 1) and equal the mirror chain.
		BEGIN_TEST_METHOD_ATTRIBUTE(ChainLaneEqualsLive)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ChainLaneEqualsLive)
		{
			Rig r;
			r.Init();
			const std::vector<float> texels = TexelsFor(Ctx(kSdr, 0.0));
			std::vector<float> prevMirror;
			for (int f = 0; f < 3; ++f)
			{
				const uint64_t seq = r.Seq0() + uint64_t(f);
				const int out = f % 2, prev = f == 0 ? -1 : (f + 1) % 2;
				r.FillP11(f);
				if (f == 0)
					r.RunLaneDispatch(seq, true, true);   // the dispatcher path, ring slot 0, no previous frame
				else
					r.RunKernel(seq, false, out, prev);
				const bool laneUsedPrev = r.kernel->LastUsedPrev();
				r.RunKernel(seq, true, out, prev);
				Assert::IsTrue(laneUsedPrev == (f > 0) && r.kernel->LastUsedPrev() == (f > 0), L"frame 0 resets, later frames use ll_prev");
				const std::vector<float> lane = r.Out(false, out), live = r.Out(true, out);
				Assert::IsTrue(SameBits(lane, live), L"lane == live, bit for bit");
				const std::vector<float> want = r.Mirror(r.stats[f], texels, f == 0 ? nullptr : &prevMirror, true, true);
				char label[32];
				snprintf(label, sizeof(label), "chain_frame_%d", f);
				Assert::IsTrue(Compare(lane, want, label) == 0, L"the chain differs from the CPU mirror");
				if (f == 1)
				{
					// The smoothing is active: the reset form of the same frame is another picture.
					const std::vector<float> unsmoothed = r.Mirror(r.stats[f], texels, nullptr, true, true);
					Assert::IsTrue(!SameBits(unsmoothed, want), L"frame 1 must differ from its unsmoothed form");
				}
				prevMirror = want;
			}
		}

		// (c) No P11: the documented frame-level form (every block (J, J, V, 0) of P4's APL; zeros without the APL) and the
		// visible "P12 frame-level" fallback; lane == live; the next full frame does not smooth on the reduced one.
		BEGIN_TEST_METHOD_ATTRIBUTE(MissingP11GivesTheFrameLevelAndAFallback)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(MissingP11GivesTheFrameLevelAndAFallback)
		{
			Rig r;
			r.Init();
			std::string plLog;
			r.fixture.CaptureLog(&plLog);
			const std::vector<float> texels = TexelsFor(Ctx(kSdr, 0.0));
			const uint64_t seq = r.Seq0();
			{
				const FallbackCatalog::Decision before = Find(r.kernel->Fallbacks(), "light_level_frame");
				Assert::IsTrue(!before.id.empty() && !before.engaged, L"released before any reduced frame");
			}

			r.RunLaneDispatch(seq, false, true);
			Assert::IsFalse(r.kernel->LastFull(), L"reduced");
			const std::vector<float> got = r.Out(false, 0);
			const std::vector<float> want = r.Mirror(r.stats[0], texels, nullptr, false, true);
			{
				const std::string reason = Find(r.kernel->Fallbacks(), "light_level_frame").reason;
				Logger::WriteMessage(("P12_KERNEL frame-level reason: " + reason + "\n").c_str());
				char fj[160];
				snprintf(fj, sizeof(fj), "P12_KERNEL host frame J %.6g V %.6g (mirror J %.6g)\n", double(r.kernel->LastFrameJ()),
					double(r.kernel->LastFrameV()), double(want[0]));
				Logger::WriteMessage(fj);
				Logger::WriteMessage(("P12_KERNEL libplacebo log: [" + plLog + "]\n").c_str());
				r.RunKernel(seq, true, 0, -1, false, true);   // diagnostic: the live form before the comparison
				const std::vector<float> liveDiag = r.Out(true, 0);
				snprintf(fj, sizeof(fj), "P12_KERNEL live[0..3] %.6g %.6g %.6g %.6g lane[0..3] %.6g %.6g %.6g %.6g\n", double(liveDiag[0]),
					double(liveDiag[1]), double(liveDiag[2]), double(liveDiag[3]), double(got[0]), double(got[1]), double(got[2]), double(got[3]));
				Logger::WriteMessage(fj);
			}
			Assert::IsTrue(Compare(got, want, "frame_level") == 0, L"the frame level differs from the mirror");
			FallbackCatalog::Decision d = Find(r.kernel->Fallbacks(), "light_level_frame");
			Assert::IsTrue(!d.id.empty() && d.engaged, L"P12 frame-level is visible");
			Assert::IsTrue(d.reason.find("P12 frame-level") != std::string::npos, L"the reason names the fallback");
			r.RunKernel(seq, true, 0, -1, false, true);
			Assert::IsTrue(SameBits(got, r.Out(true, 0)), L"lane == live (frame level)");

			// No APL either: code only, zeros, still visible.
			r.RunKernel(seq + 1, false, 1, -1, false, false);
			Assert::IsTrue(!r.kernel->LastFull(), L"reduced without the APL");
			const std::vector<float> zeros = r.Out(false, 1);
			Assert::IsTrue(Compare(zeros, r.Mirror(r.stats[0], texels, nullptr, false, false), "code_only") == 0, L"code only is zeros");
			d = Find(r.kernel->Fallbacks(), "light_level_frame");
			Assert::IsTrue(!d.id.empty() && d.engaged && d.reason.find("code only") != std::string::npos, L"code only is named");

			// A full frame after a reduced one starts unsmoothed (the CPU twin keeps no history across a reduced frame) and says so.
			r.FillP11(1);
			r.RunKernel(seq + 2, false, 0, 1);
			Assert::IsTrue(r.kernel->LastFull() && !r.kernel->LastUsedPrev(), L"no smoothing on a reduced previous frame");
			d = Find(r.kernel->Fallbacks(), "light_level_smoothing");
			Assert::IsTrue(!d.id.empty() && d.engaged && d.reason.find("P12 smoothing reset") != std::string::npos, L"the reset is visible");
			Assert::IsFalse(Find(r.kernel->Fallbacks(), "light_level_frame").engaged, L"frame-level released");
		}

		// LN-3: the one-pole history is keyed by (epoch, seq). A resync that keeps the seq numbering continuous (frame N - 1 in
		// epoch 3, frame N in epoch 4, the previous frame's texture still bound) must restart the one-pole: the first output of
		// the new epoch equals the no-history (reset) output of the same frame.
		// Old behaviour that fails it: Step uses ll_prev whenever FullRecorded(seq - 1) (LaneGpuLightKernel.cpp: m_history keyed by
		// seq only), so frame N is smoothed on the old epoch's frame and equals the smoothed mirror instead.
		// Bar: Compare's 2e-4 relative tolerance (the kernel-vs-BlockOut<float> tolerance of this file); the test first shows that
		// the smoothed and the reset mirrors differ beyond it, so the comparison can tell the two outputs apart.
		BEGIN_TEST_METHOD_ATTRIBUTE(EpochChangeWithContinuousSeqResetsTheOnePole)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(EpochChangeWithContinuousSeqResetsTheOnePole)
		{
			Rig r;
			r.Init();
			const std::vector<float> texels = TexelsFor(Ctx(kSdr, 0.0));
			const uint64_t seq = r.Seq0();
			constexpr uint64_t kEpochBefore = 3, kEpochAfter = 4;
			r.FillP11(0);
			r.RunKernel(seq, false, 0, -1, true, true, kEpochBefore);
			Assert::IsTrue(r.kernel->LastFull() && !r.kernel->LastUsedPrev(), L"frame N - 1: full, no previous frame");
			const std::vector<float> frame0 = r.Mirror(r.stats[0], texels, nullptr, true, true);
			Assert::IsTrue(Compare(r.Out(false, 0), frame0, "epoch_frame0") == 0, L"frame N - 1 equals the mirror");

			const std::vector<float> reset = r.Mirror(r.stats[1], texels, nullptr, true, true);
			const std::vector<float> smoothed = r.Mirror(r.stats[1], texels, &frame0, true, true);
			Assert::IsTrue(Compare(smoothed, reset, "epoch_discriminator") > 0, L"non-vacuous: smoothing changes frame N beyond the bar");

			r.FillP11(1);
			r.RunKernel(seq + 1, false, 1, 0, true, true, kEpochAfter);
			Assert::IsTrue(r.kernel->LastFull(), L"frame N: full mode");
			Assert::IsFalse(r.kernel->LastUsedPrev(), L"a new epoch does not smooth on the old epoch's frame");
			Assert::IsTrue(Compare(r.Out(false, 1), reset, "epoch_reset") == 0, L"the first output of the new epoch is the reset output");
		}

		// LN-3 negative control: the same two frames in ONE epoch keep the history (frame N smooths on frame N - 1).
		BEGIN_TEST_METHOD_ATTRIBUTE(SameEpochKeepsTheOnePoleHistory)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SameEpochKeepsTheOnePoleHistory)
		{
			Rig r;
			r.Init();
			const std::vector<float> texels = TexelsFor(Ctx(kSdr, 0.0));
			const uint64_t seq = r.Seq0();
			constexpr uint64_t kEpoch = 3;
			r.FillP11(0);
			r.RunKernel(seq, false, 0, -1, true, true, kEpoch);
			const std::vector<float> frame0 = r.Mirror(r.stats[0], texels, nullptr, true, true);
			r.FillP11(1);
			r.RunKernel(seq + 1, false, 1, 0, true, true, kEpoch);
			Assert::IsTrue(r.kernel->LastFull() && r.kernel->LastUsedPrev(), L"same epoch: frame N uses ll_prev");
			const std::vector<float> smoothed = r.Mirror(r.stats[1], texels, &frame0, true, true);
			Assert::IsTrue(Compare(r.Out(false, 1), smoothed, "epoch_kept") == 0, L"frame N is the smoothed output");
		}

		// LN-7: the frame-level fallback (no P11) reads the PICTURE-RECT mean of P4, bars excluded. Two P4 records are made by the
		// real P4 law (VpUnit::SourceStats::Accumulator) from half planes the test builds: a letterbox (bars at code 64 in half-plane
		// rows [0, 64) and [320, 384), a flat picture at code 500 between them: both bar edges fall on the record's cell-row
		// boundaries 3 * 384 / 18 and 15 * 384 / 18, so a cell-based picture mean is exact too) and the same picture without bars.
		// Reference: the exact mean code of the picture samples, computed here, through the CPU LUT of the kernel's (default) context.
		// Bar: 1 LSB of the 10-bit code, i.e. the larger LUT step |J(ref +- 1) - J(ref)| around the reference code.
		// Old behaviour that fails it: Step takes rec.mean (the full-plane mean, bars included: (256 * 500 + 128 * 64) / 384 = 354.7
		// codes here) as the frame code (LaneGpuLightKernel.cpp aplCode = rec.mean / 64), darkening a letterbox; the test first
		// shows that this code is outside the bar.
		// Negative control: the no-bars frame (picture = full frame) gives the reference on the base too.
		BEGIN_TEST_METHOD_ATTRIBUTE(FrameFallbackUsesThePictureRectMean)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(FrameFallbackUsesThePictureRectMean)
		{
			Rig r;
			r.Init();
			const std::vector<float> texels = TexelsFor(Ctx(kSdr, 0.0));
			const uint32_t hw = uint32_t(kW / 2), hh = uint32_t(kH / 2);
			const uint32_t barTop = 64, barBottom = 320;   // half-plane rows: the picture is [64, 320)
			const uint16_t pictureQ6 = uint16_t(500 * 64), barQ6 = uint16_t(64 * 64);
			auto recordOf = [&](bool letterbox, double* pictureCode) {
				std::vector<uint16_t> half(size_t(hw) * hh, pictureQ6);
				uint64_t sum = 0, n = 0;
				for (uint32_t y = 0; y < hh; ++y)
					for (uint32_t x = 0; x < hw; ++x)
					{
						const bool bar = letterbox && (y < barTop || y >= barBottom);
						if (bar)
							half[size_t(y) * hw + x] = barQ6;
						else
						{
							sum += half[size_t(y) * hw + x];
							++n;
						}
					}
				*pictureCode = double(sum) / double(n) / 64.0;
				VpUnit::SourceStats::Accumulator acc;
				acc.Reset(hw, hh);
				acc.AddRows(half.data(), 0, hh);
				VpLaneProducts::SourceStatsRecord rec;
				acc.Finish(&rec);
				return rec;
			};
			auto jAt = [&](double code) { return double(LightLevel::FetchPacked<float>(texels.data(), float(code)).J); };

			double refCode = 0.0;
			const VpLaneProducts::SourceStatsRecord boxed = recordOf(true, &refCode);
			Assert::IsTrue(boxed.rectFound == 1 && boxed.rectX0 == 0 && boxed.rectX1 == hw && boxed.rectY0 == barTop &&
				boxed.rectY1 == barBottom, L"precondition: P4's rect is the picture between the bars");
			const double refJ = jAt(refCode);
			const double lsb = (std::max)(std::fabs(jAt(refCode + 1.0) - refJ), std::fabs(refJ - jAt(refCode - 1.0)));
			const double fullFrameCode = double(boxed.mean) / 64.0;
			Assert::IsTrue(std::fabs(jAt(fullFrameCode) - refJ) > lsb, L"non-vacuous: the bars-included mean is outside the bar");

			const uint64_t seq = r.Seq0();
			VpLaneProducts::WriteStatsRecord(boxed, r.p4.data(), r.p4.size());
			r.RunKernel(seq, false, 0, -1, false, true);
			Assert::IsFalse(r.kernel->LastFull(), L"no P11: the frame-level fallback");
			const double boxedJ = double(r.Out(false, 0)[0]);
			char msg[200];
			snprintf(msg, sizeof(msg), "P12_FRAME_FALLBACK letterbox J %.6g ref J %.6g (code %.3f) lsb %.3g bars-included J %.6g\n", boxedJ, refJ,
				refCode, lsb, jAt(fullFrameCode));
			Logger::WriteMessage(msg);
			Assert::IsTrue(std::fabs(boxedJ - refJ) <= lsb, L"letterbox fallback == the picture mean within 1 LSB");

			double plainCode = 0.0;
			const VpLaneProducts::SourceStatsRecord plain = recordOf(false, &plainCode);
			Assert::AreEqual(refCode, plainCode, 0.0, L"the no-bars frame shows the same picture");
			VpLaneProducts::WriteStatsRecord(plain, r.p4.data(), r.p4.size());
			r.RunKernel(seq + 1, false, 1, -1, false, true);
			const double plainJ = double(r.Out(false, 1)[0]);
			Assert::IsTrue(std::fabs(plainJ - refJ) <= lsb, L"control: the full-frame picture is unchanged");
		}
	};

	// Pure-CPU begin-gate and fallback counter tests split out of LaneGpuLightKernelWarpTests (0 Cpu exemptions).
	TEST_CLASS(LaneLightBeginGateTests)
	{
	public:
		// (e) The pass GLSL is pinned (FNV-1a 64 over header, newline, body). Pure CPU; moved out of the GpuWarp class.
		TEST_METHOD(PassFingerprintIsPinned)
		{
			constexpr uint64_t kPinned = 0x4A15A7D450CAEE18ull;
			const uint64_t fp = LightLevelKernel::PassFingerprint();
			char msg[120];
			snprintf(msg, sizeof(msg), "P12_KERNEL_FINGERPRINT 0x%016llXull\n", static_cast<unsigned long long>(fp));
			Logger::WriteMessage(msg);
			Assert::IsTrue(LightLevelKernel::HeaderGlsl().find("light_level_lut_fetch") != std::string::npos, L"the header carries the LUT fetch");
			Assert::IsTrue(LightLevelKernel::BodyGlsl().find("ll_prev") != std::string::npos &&
				LightLevelKernel::BodyGlsl().find("ll_out") != std::string::npos, L"the body reads the previous frame and writes the block");
			Assert::AreNotEqual(0ull, fp, L"P12 pass fingerprint must be non-zero");
			Assert::AreEqual(kPinned, fp, L"the P12 pass GLSL changed: re-pin deliberately");
		}

		// (d) The begin gate truth table (CPU only).
		TEST_METHOD(BeginGateTruthTable)
		{
			using VpLaneProducts::LightLevelBeginGate;
			using VpLaneProducts::LightPrevState;
			uint64_t asked = 99;
			LightPrevState answer = LightPrevState::None;
			const auto stateOf = [&](uint64_t s) { asked = s; return answer; };
			std::string why;

			Assert::IsTrue(LightLevelBeginGate(0, stateOf, &why), L"the first frame is allowed");
			Assert::IsTrue(asked == 99, L"the first frame asks nothing");
			Assert::IsTrue(why.empty(), L"no reason when allowed");

			const struct { LightPrevState s; bool ok; } table[] = { { LightPrevState::Ring, true }, { LightPrevState::Live, true },
				{ LightPrevState::None, true }, { LightPrevState::Pending, false }, { LightPrevState::Failed, true } };
			for (const auto& t : table)
			{
				answer = t.s;
				why.clear();
				asked = 99;
				Assert::IsTrue(LightLevelBeginGate(7, stateOf, &why) == t.ok, L"gate answer");
				Assert::IsTrue(asked == 6, L"asks for P12(N-1)");
				Assert::IsTrue(t.ok ? why.empty() : why == "waits for P12(N-1)", L"the reason text");
			}
			answer = LightPrevState::Pending;
			Assert::IsFalse(LightLevelBeginGate(1, stateOf, nullptr), L"works without a reason out-parameter");
			Assert::IsTrue(VpLaneProducts::LightPrevReadable(LightPrevState::Ring) && !VpLaneProducts::LightPrevReadable(LightPrevState::Failed),
				L"readable states");
		}

		// (d2) The mapping the skeleton's gate uses (the real function, not a test lambda): Pending reads as None until G6, so the
		// gate never waits for a live fill nothing runs; Ring / Live stay readable, Failed stays Failed.
		TEST_METHOD(GateMappingReadsPendingAsNotMade)
		{
			using VpLaneProducts::LightLevelBeginGate;
			using VpLaneProducts::LightPrevState;
			using VpLaneProducts::LightPrevStateOf;
			using PR = VpSkeleton::AnalysisLane::ProductRead;
			Assert::IsTrue(LightPrevStateOf(PR::Ring) == LightPrevState::Ring, L"Ring");
			Assert::IsTrue(LightPrevStateOf(PR::Live) == LightPrevState::Live, L"Live");
			Assert::IsTrue(LightPrevStateOf(PR::Failed) == LightPrevState::Failed, L"Failed");
			Assert::IsTrue(LightPrevStateOf(PR::None) == LightPrevState::None, L"None");
			Assert::IsTrue(LightPrevStateOf(PR::Pending) == LightPrevState::None, L"Pending is None until G6");
			const PR::State all[] = { PR::None, PR::Ring, PR::Live, PR::Pending, PR::Failed };
			for (const PR::State st : all)
				Assert::IsTrue(LightLevelBeginGate(5, [st](uint64_t) { return LightPrevStateOf(st); }, nullptr), L"no read state holds P12(N) back before G6");
		}

		// (d3) A2: the Pending -> None mapping is counted, and the catalog entry built from the count carries the id
		// skeleton_gpu_light_pending from the first Pending read (none before).
		TEST_METHOD(PendingReadAsNoneIsCountedAndShown)
		{
			using VpLaneProducts::LightPrevState;
			using VpLaneProducts::LightPrevStateOf;
			using PR = VpSkeleton::AnalysisLane::ProductRead;
			std::atomic<uint64_t> n{ 0 };
			const PR::State others[] = { PR::None, PR::Ring, PR::Live, PR::Failed };
			for (const PR::State st : others)
				LightPrevStateOf(st, n);
			Assert::AreEqual<unsigned long long>(0, n.load(), L"only Pending is counted");
			Assert::IsFalse(FallbackCatalog::SkeletonGpuLightPending(n.load()).engaged, L"nothing pending: released");
			Assert::IsTrue(FallbackCatalog::SkeletonGpuLightPending(0).id == "skeleton_gpu_light_pending", L"released entry keeps the id");
			Assert::IsTrue(LightPrevStateOf(PR::Pending, n) == LightPrevState::None, L"Pending still maps to None before G6");
			Assert::IsTrue(LightPrevStateOf(PR::Pending, n) == LightPrevState::None);
			Assert::AreEqual<unsigned long long>(2, n.load(), L"two Pending reads counted");
			const FallbackCatalog::Decision d = FallbackCatalog::SkeletonGpuLightPending(n.load());
			Assert::IsTrue(d.engaged, L"engaged after a Pending read");
			Assert::IsTrue(d.id == "skeleton_gpu_light_pending", L"the id the status lists");
			Assert::IsTrue(d.reason.find("light level: pending (G6 not wired)") == 0, L"the text names G6");
			Assert::IsTrue(d.reason.find("2 time(s)") != std::string::npos, L"the count is shown");
		}

		// Team 1 Hunk 4: Release() and Abandon() must both clear all 6 diagnostic/last-step fields
		// (m_lastFull, m_lastUsedPrev, m_resetUnexpected, m_lastFrameJ, m_lastFrameV, m_frameWhy).
		// Re-dirties ALL 6 fields before Release() and again in a fresh sequence before Abandon().
		BEGIN_TEST_METHOD_ATTRIBUTE(ReleaseAndAbandonClearDiagnosticState)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ReleaseAndAbandonClearDiagnosticState)
		{
			auto dirtyAllSix = [](Rig& r, uint64_t baseSeq) {
				r.FillP11(0);
				// 1. Establish valid history and force LastUsedPrev() == true.
				r.RunKernel(baseSeq, false, 0, -1, true, true);
				r.FillP11(1);
				r.RunKernel(baseSeq + 1, false, 1, 0, true, true);
				Assert::IsTrue(r.kernel->LastUsedPrev(), L"precondition: LastUsedPrev must be dirty (true)");

				// 2. Full step with missing prev forces light_level_smoothing engaged (m_resetUnexpected == true).
				r.RunKernel(baseSeq + 2, false, 0, -1, true, true);
				const FallbackCatalog::Decision smoothDirty = Find(r.kernel->Fallbacks(), "light_level_smoothing");
				Assert::IsTrue(!smoothDirty.id.empty() && smoothDirty.engaged,
					L"precondition: light_level_smoothing must be engaged before reset");

				// 3. Frame-level step (missing P11, with P4 APL) forces m_lastFull == false, non-zero J/V, and m_frameWhy.
				r.RunKernel(baseSeq + 3, false, 1, -1, false, true);
				Assert::IsFalse(r.kernel->LastFull(), L"precondition: LastFull must be dirty (false)");
				Assert::IsTrue(r.kernel->LastFrameJ() > 0.0f && r.kernel->LastFrameV() > 0.0f,
					L"precondition: LastFrameJ and LastFrameV must be non-zero");
				const FallbackCatalog::Decision frameDirty = Find(r.kernel->Fallbacks(), "light_level_frame");
				Assert::IsTrue(!frameDirty.id.empty() && frameDirty.engaged && !frameDirty.reason.empty(),
					L"precondition: light_level_frame must be engaged with non-empty m_frameWhy");
			};

			auto assertAllSixCleared = [](const Rig& r, const wchar_t* tag) {
				Assert::IsTrue(r.kernel->LastFull(), tag);
				Assert::IsFalse(r.kernel->LastUsedPrev(), tag);
				Assert::AreEqual(0.0f, r.kernel->LastFrameJ(), 0.0f, tag);
				Assert::AreEqual(0.0f, r.kernel->LastFrameV(), 0.0f, tag);
				const FallbackCatalog::Decision smoothClean = Find(r.kernel->Fallbacks(), "light_level_smoothing");
				Assert::IsFalse(smoothClean.engaged, tag);
				const FallbackCatalog::Decision frameClean = Find(r.kernel->Fallbacks(), "light_level_frame");
				Assert::IsFalse(frameClean.engaged, tag);
			};

			// Check Release(): also test LastUsedPrev == true -> false directly.
			{
				Rig r;
				r.Init();
				r.FillP11(0);
				r.RunKernel(r.Seq0(), false, 0, -1, true, true);
				r.FillP11(1);
				r.RunKernel(r.Seq0() + 1, false, 1, 0, true, true);
				Assert::IsTrue(r.kernel->LastUsedPrev(), L"precondition: LastUsedPrev true before Release");
				r.kernel->Release(r.fixture.Gpu());
				Assert::IsFalse(r.kernel->LastUsedPrev(), L"Release must clear LastUsedPrev");

				dirtyAllSix(r, r.Seq0() + 10);
				r.kernel->Release(r.fixture.Gpu());
				assertAllSixCleared(r, L"Release must clear all 6 diagnostic fields");
			}

			// Check Abandon(): fresh Rig, re-dirty ALL 6 fields (never call Abandon immediately after Release).
			{
				Rig r;
				r.Init();
				r.FillP11(0);
				r.RunKernel(r.Seq0(), false, 0, -1, true, true);
				r.FillP11(1);
				r.RunKernel(r.Seq0() + 1, false, 1, 0, true, true);
				Assert::IsTrue(r.kernel->LastUsedPrev(), L"precondition: LastUsedPrev true before Abandon");
				r.kernel->Abandon();
				Assert::IsFalse(r.kernel->LastUsedPrev(), L"Abandon must clear LastUsedPrev");

				Rig r2;
				r2.Init();
				dirtyAllSix(r2, r2.Seq0());
				r2.kernel->Abandon();
				assertAllSixCleared(r2, L"Abandon must clear all 6 diagnostic fields");
			}
		}

		// Wave 2 Deep Sweep B3-2: LightLevelKernel::Abandon() must clear m_store so a subsequent Prepare()
		// fails cleanly ("no texture store") instead of dereferencing a dangling/old IStaticTextures store.
		BEGIN_TEST_METHOD_ATTRIBUTE(AbandonClearsStaticTextureStore)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(AbandonClearsStaticTextureStore)
		{
			Rig r;
			r.Init();
			Assert::IsTrue(r.kernel->Prepare(r.fixture.Gpu(), r.disp->Dispatcher(), r.dims),
				L"negative control: Prepare succeeds while m_store is bound");

			// Abandon must clear m_store (matching sibling RegionStatsKernel::Abandon()).
			r.kernel->Abandon();
			Assert::IsFalse(r.kernel->Prepare(r.fixture.Gpu(), r.disp->Dispatcher(), r.dims),
				L"B3-2: Prepare after Abandon must fail cleanly instead of reusing old m_store");
			Assert::IsTrue(r.kernel->LastError().find("no texture store") != std::string::npos,
				L"B3-2: failure must report missing texture store visibly");
		}

		// F184: Dark-to-bright scene cut WITH SetCutQuery resets the one-pole immediately (ll_reset = 1,
		// zero dark lag, light_level_smoothing NOT raised) vs in-test negative control WITHOUT SetCutQuery
		// on the exact same inputs (blends with dark prev frame and lags far below the bright frame).
		BEGIN_TEST_METHOD_ATTRIBUTE(F184_CutQueryResetsOnePoleImmediatelyOnDarkToBrightCut)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(F184_CutQueryResetsOnePoleImmediatelyOnDarkToBrightCut)
		{
			auto fillUniformStats = [](const Rig& r, float meanY, const std::vector<float>& texels, std::vector<float>& out) {
				const size_t n = r.grid.Count();
				out.assign(n * RE::kStatsChannels, 0.0f);
				const float jVal = LightLevel::FetchPacked<float>(texels.data(), meanY).J;
				for (int by = 0; by < r.grid.gh; ++by)
					for (int bx = 0; bx < r.grid.gw; ++bx)
					{
						const size_t i = size_t(by) * r.grid.gw + bx;
						float* s = &out[i * RE::kStatsChannels];
						const int y0 = by * r.grid.B, y1 = y0 + r.grid.B;
						const bool inside = y0 >= r.pic.top && y1 <= r.pic.bottom;
						s[RE::kMeanY] = inside ? meanY : 0.0f;
						s[RE::kMeanPq] = inside ? jVal : 0.0f;
						s[RE::kCoverage] = inside ? 1.0f : 0.0f;
						s[RE::kStatN] = inside ? 1.0f : -1.0f;
					}
			};
			auto meanInsideJ = [](const Rig& r, const std::vector<float>& out) -> double {
				double sum = 0.0;
				size_t count = 0;
				for (int by = 0; by < r.grid.gh; ++by)
				{
					const int y0 = by * r.grid.B, y1 = y0 + r.grid.B;
					if (y0 < r.pic.top || y1 > r.pic.bottom)
						continue;
					for (int bx = 0; bx < r.grid.gw; ++bx)
					{
						const size_t i = size_t(by) * r.grid.gw + bx;
						sum += double(out[i * 4 + 0]);
						++count;
					}
				}
				return count > 0 ? sum / double(count) : 0.0;
			};

			const std::vector<float> sdr = TexelsFor(Ctx(kSdr, 0.0));
			const float kDarkCode = 80.0f;
			const float kBrightCode = 820.0f;

			// 1. Positive path: SetCutQuery returns true on the dark -> bright cut frame (seq1).
			Rig rCut;
			rCut.Init();
			fillUniformStats(rCut, kDarkCode, sdr, rCut.stats[0]);
			fillUniformStats(rCut, kBrightCode, sdr, rCut.stats[1]);
			fillUniformStats(rCut, kBrightCode, sdr, rCut.stats[2]);
			const uint64_t seq0 = rCut.Seq0();
			const uint64_t seq1 = seq0 + 1u;
			const uint64_t seq2 = seq0 + 2u;
			rCut.kernel->SetCutQuery([seq1](uint64_t, uint64_t seq) { return seq == seq1; });

			rCut.FillP11(0);
			rCut.RunKernel(seq0, false, 0, -1, true, true);
			const std::vector<float> darkMirror = rCut.Mirror(rCut.stats[0], sdr, nullptr, true, true);
			rCut.FillP11(1);
			rCut.RunKernel(seq1, false, 1, 0, true, true);
			const std::vector<float> gotCut = rCut.Out(false, 1);
			const std::vector<float> brightResetMirror = rCut.Mirror(rCut.stats[1], sdr, nullptr, true, true);

			Assert::IsFalse(rCut.kernel->LastUsedPrev(),
				L"F184: SetCutQuery returning true on cut frame must reset one-pole (LastUsedPrev == false)");
			const FallbackCatalog::Decision smoothCut = Find(rCut.kernel->Fallbacks(), "light_level_smoothing");
			Assert::IsFalse(smoothCut.engaged,
				L"F184: expected cut reset must NOT raise light_level_smoothing fallback");
			Assert::AreEqual(0, Compare(gotCut, brightResetMirror, "F184 cut reset matches unsmoothed bright mirror"),
				L"F184: cut frame J_surround must jump directly to bright scene with zero dark lag");

			// Frame after cut (seq2): cut query is false, so one-pole smoothing resumes cleanly.
			rCut.FillP11(2);
			rCut.RunKernel(seq2, false, 0, 1, true, true);
			Assert::IsTrue(rCut.kernel->LastUsedPrev(),
				L"F184: post-cut frame with cutQuery == false must resume one-pole smoothing");

			// 2. Negative control: exact same dark -> bright frames WITHOUT SetCutQuery.
			Rig rNeg;
			rNeg.Init();
			fillUniformStats(rNeg, kDarkCode, sdr, rNeg.stats[0]);
			fillUniformStats(rNeg, kBrightCode, sdr, rNeg.stats[1]);
			rNeg.FillP11(0);
			rNeg.RunKernel(seq0, false, 0, -1, true, true);
			rNeg.FillP11(1);
			rNeg.RunKernel(seq1, false, 1, 0, true, true);
			const std::vector<float> gotNeg = rNeg.Out(false, 1);
			const std::vector<float> brightLagMirror = rNeg.Mirror(rNeg.stats[1], sdr, &darkMirror, true, true);

			Assert::IsTrue(rNeg.kernel->LastUsedPrev(),
				L"F184 negative control: without SetCutQuery, bright cut frame blends with dark prev frame");
			Assert::AreEqual(0, Compare(gotNeg, brightLagMirror, "F184 negative control matches lagged one-pole"),
				L"F184 negative control: output without cut query must match lagged one-pole mirror");
			const double darkJ = meanInsideJ(rCut, darkMirror);
			const double cutJ = meanInsideJ(rCut, gotCut);
			const double negJ = meanInsideJ(rNeg, gotNeg);
			Assert::IsTrue(cutJ - negJ > 0.5 * (cutJ - darkJ),
				L"F184: cut query must eliminate >50% of dark-to-bright one-pole lag on the cut frame");
		}

		// F184 real host-path test: SkeletonModule::UpdateDispatcher wires LightLevelKernel::SetCutQuery
		// to the shared U7 cut verdict (SceneOf / SceneRecordReader). Fails if wiring is removed.
		BEGIN_TEST_METHOD_ATTRIBUTE(F184_HostSkeletonModuleWiresLightLevelKernelCutQueryToSharedU7)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(F184_HostSkeletonModuleWiresLightLevelKernelCutQueryToSharedU7)
		{
			Rig r;
			r.Init();
			const std::vector<float> sdr = TexelsFor(Ctx(kSdr, 0.0));
			auto fillUniform = [&r, &sdr](float meanY, std::vector<float>& out) {
				out.assign(r.grid.Count() * RE::kStatsChannels, 0.0f);
				const float jVal = LightLevel::FetchPacked<float>(sdr.data(), meanY).J;
				for (int by = 0; by < r.grid.gh; ++by)
					for (int bx = 0; bx < r.grid.gw; ++bx)
					{
						const size_t i = size_t(by) * r.grid.gw + bx;
						float* s = &out[i * RE::kStatsChannels];
						const int y0 = by * r.grid.B, y1 = y0 + r.grid.B;
						const bool inside = y0 >= r.pic.top && y1 <= r.pic.bottom;
						s[RE::kMeanY] = inside ? meanY : 0.0f;
						s[RE::kMeanPq] = inside ? jVal : 0.0f;
						s[RE::kCoverage] = inside ? 1.0f : 0.0f;
						s[RE::kStatN] = inside ? 1.0f : -1.0f;
					}
			};
			fillUniform(80.0f, r.stats[0]);
			fillUniform(820.0f, r.stats[1]);
			const uint64_t seq0 = r.Seq0();
			const uint64_t seq1 = seq0 + 1u;

			int hostTag = 0;
			const void* const host = &hostTag;
			FrameAnalysis::Store store(16);
			store.SetEnabled(true);
			{
				FrameAnalysis::Identity id0{};
				id0.seq = seq0;
				id0.width = kW;
				id0.height = kH;
				store.Begin(id0, FrameAnalysis::kScene);
				FrameAnalysis::Scene sc0{};
				sc0.cut = false;
				sc0.confirmed = true;
				store.PublishScene(seq0, sc0);

				FrameAnalysis::Identity id1{};
				id1.seq = seq1;
				id1.width = kW;
				id1.height = kH;
				store.Begin(id1, FrameAnalysis::kScene);
				FrameAnalysis::Scene sc1{};
				sc1.cut = true;
				sc1.confirmed = true;
				sc1.cutHere = true;
				store.PublishScene(seq1, sc1);
			}
			VpFrameAnalysis::SourceFrameTap::SetStore(host, &store);

			Vpv::Skeleton::SkeletonModule sk([](ConfigFile&) { return false; });
			struct ScopedHostTeardown
			{
				const void* host;
				Vpv::Skeleton::SkeletonModule& sk;
				~ScopedHostTeardown()
				{
					RendererExtension::LifecycleFacts rel{};
					rel.host = host;
					rel.kind = RendererExtension::Lifecycle::GpuReleased;
					sk.OnLifecycle(rel);
					RendererExtension::LifecycleFacts shut{};
					shut.host = host;
					shut.kind = RendererExtension::Lifecycle::Shutdown;
					sk.OnLifecycle(shut);
					VpFrameAnalysis::SourceFrameTap::SetStore(host, nullptr);
				}
			} teardownGuard{ host, sk };

			const std::map<std::string, std::string> skeletonSection = { { "analysis_lane", "on" } };
			RendererExtension::AppliedVpvSections applied{};
			applied.skeleton = &skeletonSection;
			RendererExtension::LifecycleFacts settingsFacts{};
			settingsFacts.host = host;
			settingsFacts.kind = RendererExtension::Lifecycle::SettingsApplied;
			settingsFacts.appliedSections = &applied;
			sk.OnLifecycle(settingsFacts);

			RendererExtension::LifecycleFacts gpuFacts{};
			gpuFacts.host = host;
			gpuFacts.kind = RendererExtension::Lifecycle::GpuCreated;
			gpuFacts.gpu = r.fixture.Gpu();
			sk.OnLifecycle(gpuFacts);

			LightLevelKernel* hostKernel = sk.LightLevelKernelOf(host);
			Assert::IsNotNull(hostKernel, L"F184 host path: SkeletonModule must create LightLevelKernel on GpuCreated");
			hostKernel->SetFrameRate(kFps);
			Assert::IsTrue(hostKernel->Prepare(r.fixture.Gpu(), r.disp->Dispatcher(), r.dims),
				L"F184 host path: LightLevelKernel::Prepare must succeed");

			// Step dark seq0 then bright cut seq1 through SkeletonModule's live kernel.
			r.FillP11(0);
			{
				VpLaneProducts::KernelContext c0 = r.MakeContext(seq0, false, true, true);
				c0.out[0] = c0.own->Ring(0, 0);
				c0.outCount = 1;
				c0.ownPrevRingSlot = -1;
				Assert::IsTrue(hostKernel->Step(c0, 0), L"F184 host path: dark seq0 step must succeed");
			}
			r.FillP11(1);
			{
				VpLaneProducts::KernelContext c1 = r.MakeContext(seq1, false, true, true);
				c1.out[0] = c1.own->Ring(1, 0);
				c1.outCount = 1;
				c1.ownPrevRingSlot = 0;
				Assert::IsTrue(hostKernel->Step(c1, 0), L"F184 host path: bright cut seq1 step must succeed");
			}

			Assert::IsFalse(hostKernel->LastUsedPrev(),
				L"F184 host path: SkeletonModule-wired LightLevelKernel must reset one-pole on shared U7 cut");
			const FallbackCatalog::Decision smoothHost = Find(hostKernel->Fallbacks(), "light_level_smoothing");
			Assert::IsFalse(smoothHost.engaged,
				L"F184 host path: shared U7 cut reset must NOT raise light_level_smoothing fallback");
			const std::vector<float> gotHostCut = r.Out(false, 1);
			const std::vector<float> wantBright = r.Mirror(r.stats[1], sdr, nullptr, true, true);
			Assert::AreEqual(0, Compare(gotHostCut, wantBright, "F184 host-wired cut matches unsmoothed bright mirror"),
				L"F184 host path: output must jump directly to unsmoothed bright scene on U7 cut");

			// Same-rig non-cut resumption frame (seq2, sc.cut = false): one-pole smoothing must resume cleanly
			// on the bright cut frame (seq1) instead of resetting again.
			const uint64_t seq2 = seq0 + 2u;
			fillUniform(240.0f, r.stats[2]);
			{
				FrameAnalysis::Identity id2{};
				id2.seq = seq2;
				id2.width = kW;
				id2.height = kH;
				store.Begin(id2, FrameAnalysis::kScene);
				FrameAnalysis::Scene sc2{};
				sc2.cut = false;
				sc2.confirmed = true;
				sc2.cutHere = false;
				store.PublishScene(seq2, sc2);
			}
			const std::vector<float> wantResumeUnsmoothed = r.Mirror(r.stats[2], sdr, nullptr, true, true);
			const std::vector<float> wantResumeSmoothed = r.Mirror(r.stats[2], sdr, &wantBright, true, true);
			Assert::IsTrue(Compare(wantResumeUnsmoothed, wantResumeSmoothed, "F184 resume discriminator") > 0,
				L"F184 host path non-vacuous: unsmoothed seq2 must differ from smoothed seq2");

			r.FillP11(2);
			{
				VpLaneProducts::KernelContext c2 = r.MakeContext(seq2, false, true, true);
				c2.out[0] = c2.own->Ring(0, 0);
				c2.outCount = 1;
				c2.ownPrevRingSlot = 1;
				Assert::IsTrue(hostKernel->Step(c2, 0), L"F184 host path: non-cut resumption seq2 step must succeed");
			}
			Assert::IsTrue(hostKernel->LastUsedPrev(),
				L"F184 host path: same-rig non-cut frame (sc.cut = false) must resume one-pole smoothing");
			const std::vector<float> gotHostResume = r.Out(false, 0);
			Assert::AreEqual(0, Compare(gotHostResume, wantResumeSmoothed, "F184 host-wired resume matches smoothed mirror"),
				L"F184 host path: resumed frame must match one-pole smoothed mirror from bright cut frame");
		}

		// A2 / F17 (LaneGpuRegionKernel.cpp:839-862, 1019-1056): GPU-vs-CPU reference parity for the <=720p
		// nestedBands (re_band_block) shader variant where P10 uses a coarser integer-multiple block lattice
		// (p10B = 16) than P11 (B = 8), using odd grid dimensions (328x488 -> P11 41x61, P10 21x31) to exercise
		// both interior 2x2 nesting and right/bottom edge clamping, plus a naive blk-indexed negative control.
		BEGIN_TEST_METHOD_ATTRIBUTE(NestedBandsAt720pOrBelowMatchesCpuReference)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(NestedBandsAt720pOrBelowMatchesCpuReference)
		{
			constexpr int kNestedW = 328;
			constexpr int kNestedH = 488;
			const int p11B = RE::BlockSizeFor(kNestedH);
			const int p10B = GrainSplit::Gpu::BlockFor(GrainSplit::Gpu::LumaSplitScaleForHeight(kNestedH));
			Assert::AreEqual(8, p11B, L"<=720p P11 block size must be 8");
			Assert::AreEqual(16, p10B, L"<=720p P10 block size must be 16");
			Assert::IsTrue(p10B > p11B && (p10B % p11B) == 0, L"nestedBands precondition: p10B > B and p10B % B == 0");

			const RE::Grid p11Grid = RE::MakeGrid(kNestedW, kNestedH, p11B);
			const RE::Grid p10Grid = RE::MakeGrid(kNestedW, kNestedH, p10B);
			Assert::AreEqual(41, p11Grid.gw);
			Assert::AreEqual(61, p11Grid.gh);
			Assert::AreEqual(21, p10Grid.gw);
			Assert::AreEqual(31, p10Grid.gh);

			class P10NestedStand : public VpLaneProducts::IProductKernel
			{
			public:
				ProductId Product() const override { return kP10GrainSplit; }
				ProductTexLayout Layout(Dims d) const override
				{
					const int b10 = GrainSplit::Gpu::BlockFor(GrainSplit::Gpu::LumaSplitScaleForHeight(int(d.height)));
					const RE::Grid g = RE::MakeGrid(int(d.width), int(d.height), b10);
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

			// Build synthetic letterboxed 10-bit frame well above off-edge threshold inside [96, 392).
			RE::Rect pic;
			pic.left = 0;
			pic.top = 96;
			pic.right = kNestedW;
			pic.bottom = 392;
			std::vector<uint16_t> codes(size_t(kNestedW) * kNestedH, 64u);
			std::vector<float> luma(codes.size(), 64.0f);
			uint32_t seed = 0x517C1234u;
			for (int y = pic.top; y < pic.bottom; ++y)
				for (int x = pic.left; x < pic.right; ++x)
				{
					seed = seed * 1664525u + 1013904223u;
					const int v = 220 + (x * 3) % 450 + (y * 2) % 150 + int((seed >> 24) % 13u);
					const uint16_t c = uint16_t((std::min)(v, 880));
					codes[size_t(y) * kNestedW + x] = c;
					luma[size_t(y) * kNestedW + x] = float(c);
				}

			// Build real P4 record via SourceStats::Accumulator from the half plane.
			const uint32_t hw = uint32_t(kNestedW / 2), hh = uint32_t(kNestedH / 2);
			std::vector<uint16_t> half(size_t(hw) * hh, 0u);
			for (uint32_t hy = 0; hy < hh; ++hy)
				for (uint32_t hx = 0; hx < hw; ++hx)
				{
					const uint32_t s = uint32_t(codes[size_t(2u * hy) * kNestedW + 2u * hx])
						+ uint32_t(codes[size_t(2u * hy) * kNestedW + 2u * hx + 1u])
						+ uint32_t(codes[size_t(2u * hy + 1u) * kNestedW + 2u * hx])
						+ uint32_t(codes[size_t(2u * hy + 1u) * kNestedW + 2u * hx + 1u]);
					half[size_t(hy) * hw + hx] = uint16_t((s << 4) & 0xFFFFu);
				}
			VpUnit::SourceStats::Accumulator acc;
			acc.Reset(hw, hh);
			acc.AddRows(half.data(), 0, hh);
			VpLaneProducts::SourceStatsRecord p4Rec{};
			acc.Finish(&p4Rec);
			std::vector<uint8_t> p4Buf(VpLaneProducts::kStatsBytes, 0);
			VpLaneProducts::WriteStatsRecord(p4Rec, p4Buf.data(), p4Buf.size());
			const RE::Rect effectivePic = VpLaneProducts::PictureFromStats(p4Buf.data(), p4Buf.size(), kNestedW, kNestedH);

			// Distinct coarse P10 Compact bands (N, e3, e1, e2) so wrong block indexing fails unmistakably.
			std::vector<float> p10Compact(p10Grid.Count() * 4, 0.0f);
			for (int gy = 0; gy < p10Grid.gh; ++gy)
				for (int gx = 0; gx < p10Grid.gw; ++gx)
				{
					const size_t i = size_t(gy) * p10Grid.gw + gx;
					const float N = 0.5f + float(gx) * 0.25f + float(gy) * 0.125f;
					const float e3 = 3.0f + float(gx * 7 + gy * 11);
					const float e1 = 50.0f + float(gx * 17 + gy * 29);
					const float e2 = 25.0f + float(gx * 13 + gy * 19);
					p10Compact[i * 4 + 0] = N;
					p10Compact[i * 4 + 1] = e3;
					p10Compact[i * 4 + 2] = e1;
					p10Compact[i * 4 + 3] = e2;
				}

			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create libplacebo test device");
			SkeletonGpuDispatcher disp(fixture.Gpu(), true);
			auto* regKernel = new VpLaneProducts::RegionStatsKernel();
			regKernel->SetOptionalOutputDemand(false);   // pure P11 nested pass first
			disp.AddKernel(std::unique_ptr<VpLaneProducts::IProductKernel>(new P10NestedStand()));
			disp.AddKernel(std::unique_ptr<VpLaneProducts::IProductKernel>(regKernel));

			const Registry reg = VpLaneProducts::TapFormProducts(SkeletonProducts(true));
			const Dims dims{ uint32_t(kNestedW), uint32_t(kNestedH) };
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
			Assert::IsTrue(disp.Configure(graph, reg, plan, dims), L"nestedBands dispatcher configure");

			// Upload P10 coarse band texture into P10 term 2 ring slot 0 and live buffer 0.
			pl_tex_params tp{};
			tp.w = p10Grid.gw;
			tp.h = p10Grid.gh;
			tp.format = PlTexBackend::FindFormat(fixture.Gpu(), TexFormat::RGBA32F);
			tp.sampleable = true;
			tp.initial_data = p10Compact.data();
			struct ScopedTex { pl_gpu g; pl_tex t; ~ScopedTex() { if (g && t) pl_tex_destroy(g, &t); } } bandSrc{ fixture.Gpu(), pl_tex_create(fixture.Gpu(), &tp) };
			Assert::IsNotNull(bandSrc.t, L"nested P10 band source texture");
			const VpLaneProducts::GpuProductTextures* t10 = disp.TexturesOf(kP10GrainSplit);
			Assert::IsNotNull(t10);
			Assert::IsTrue(CopyPass(disp.Dispatcher(), bandSrc.t, t10->Ring(0, 2)));
			Assert::IsTrue(CopyPass(disp.Dispatcher(), bandSrc.t, t10->Live(0, 2)));

			auto nodeOf = [&graph](ProductId id) -> const Node& {
				for (const Node& n : graph.nodes)
					if (n.id == id) return n;
				Assert::Fail(L"node not found");
				return graph.nodes[0];
			};
			const Node& n10 = nodeOf(kP10GrainSplit);
			const Node& n11 = nodeOf(kP11RegionBlockStats);
			const uint64_t seq = uint64_t(n10.ring) * 2u;

			// Run lane form (pure P11 nestedBands pass).
			{
				SlotSet set10(kP10GrainSplit, uint16_t(n10.ring), uint16_t(n10.livePool));
				SlotSet set4(kP4SourceStats, 2, 1);
				LaneInputs pins;
				pins.count = n11.inputCount;
				for (size_t k = 0; k < n11.inputCount; ++k)
				{
					pins.liveIndex[k] = -1;
					pins.seqs[k] = seq;
					pins.sets[k] = nullptr;
					if (n11.inputs[k].product == kP10GrainSplit) pins.sets[k] = &set10;
					else if (n11.inputs[k].product == kP4SourceStats) pins.sets[k] = &set4;
				}
				SourceFrameView srcView;
				srcView.seq = seq;
				srcView.luma = codes.data();
				srcView.width = uint32_t(kNestedW);
				srcView.height = uint32_t(kNestedH);
				srcView.strideSamples = uint32_t(kNestedW);
				srcView.msbShift = 6;
				LaneJobContext job;
				job.node = &n11;
				job.seq = seq;
				job.ringSlot = 0;
				job.inputs = &pins;
				job.source = &srcView;
				for (size_t k = 0; k < n11.inputCount; ++k)
					if (n11.inputs[k].product == kP4SourceStats) job.inputData[k] = p4Buf.data();
				Assert::IsTrue(disp.Dispatch(job, 0, 1), L"nestedBands P11 lane dispatch");
			}
			Assert::IsTrue(regKernel->BandsUsed(), L"nestedBands must bind P10 bands");
			Assert::IsFalse(Find(regKernel->Fallbacks(), "region_stats_bands").engaged,
				L"nestedBands must not engage region_stats_bands fallback");

			const VpLaneProducts::GpuProductTextures* t11 = disp.TexturesOf(kP11RegionBlockStats);
			std::vector<float> gotPure[6];
			for (size_t t = 0; t < 6; ++t)
				gotPure[t] = Download<float>(fixture.Gpu(), t11->Ring(0, t), 4);

			// Run live form (fused P11+P16 nestedBands pass) and verify u0..u5 are bit-identical to pure P11.
			regKernel->SetOptionalOutputDemand(true);
			{
				VpLaneProducts::KernelContext kc;
				kc.gpu = fixture.Gpu();
				kc.dispatch = disp.Dispatcher();
				kc.id = kP11RegionBlockStats;
				kc.seq = seq;
				kc.dims = dims;
				kc.live = true;
				kc.tap = disp.TapOf(seq, false);
				kc.extended = disp.TapOf(seq, true);
				kc.picture = effectivePic;
				for (size_t t = 0; t < 6; ++t)
					kc.out[t] = t11->Live(0, t);
				kc.outCount = 6;
				kc.inCount = 1;
				kc.in[0].id = kP10GrainSplit;
				kc.in[0].tex = t10;
				kc.in[0].live = 0;
				kc.in[0].missing = false;
				Assert::IsTrue(kc.extended != nullptr);
				Assert::IsTrue(regKernel->Step(kc, 0), L"nestedBands fused P11+P16 live step");
			}
			for (size_t t = 0; t < 6; ++t)
			{
				const std::vector<float> gotFused = Download<float>(fixture.Gpu(), t11->Live(0, t), 4);
				Assert::IsTrue(SameBits(gotPure[t], gotFused), L"nestedBands: fused P11+P16 u0..u5 must match pure P11 bit-for-bit");
			}

			// Build nestedBands CPU reference (min((blk * p11B) / p10B, p10Grid - 1), swizzled Compact -> (e1, e2, e3, N))
			// and naive un-nested negative control (min(blk, p10Grid - 1)).
			std::vector<float> nestedBands(p11Grid.Count() * 4, 0.0f);
			std::vector<float> naiveBands(p11Grid.Count() * 4, 0.0f);
			auto writeSwizzled = [&](std::vector<float>& dst, int bx, int by, int gx, int gy) {
				const size_t si = size_t(gy) * p10Grid.gw + gx;
				const size_t di = size_t(by) * p11Grid.gw + bx;
				dst[di * 4 + 0] = p10Compact[si * 4 + 2];   // e1
				dst[di * 4 + 1] = p10Compact[si * 4 + 3];   // e2
				dst[di * 4 + 2] = p10Compact[si * 4 + 1];   // e3
				dst[di * 4 + 3] = p10Compact[si * 4 + 0];   // N
			};
			for (int by = 0; by < p11Grid.gh; ++by)
				for (int bx = 0; bx < p11Grid.gw; ++bx)
				{
					writeSwizzled(nestedBands, bx, by,
						(std::min)((bx * p11B) / p10B, p10Grid.gw - 1),
						(std::min)((by * p11B) / p10B, p10Grid.gh - 1));
					writeSwizzled(naiveBands, bx, by,
						(std::min)(bx, p10Grid.gw - 1),
						(std::min)(by, p10Grid.gh - 1));
				}

			const RE::Externals ex;
			const RE::StatsConstants sk = RE::MakeStatsConstants(kNestedW, kNestedH, p11B, effectivePic, ex, true, RE::VisibilityParams());
			std::vector<float> refNested, refNaive;
			RE::StatsGridMirror(sk, luma.data(), nestedBands.data(), refNested);
			RE::StatsGridMirror(sk, luma.data(), naiveBands.data(), refNaive);

			int bad = 0, naiveBad = 0, auxBad = 0;
			double worst = 0.0;
			for (size_t i = 0; i < p11Grid.Count(); ++i)
			{
				for (int ch = 0; ch < RE::kStatsChannels; ++ch)
				{
					const bool trans = ch == RE::kMeanNits || ch == RE::kMeanPq || ch == RE::kVisibilityStat;
					const double tol = trans ? 2e-3 : 1e-4;
					const double gv = gotPure[ch / 4][i * 4 + (ch % 4)];
					const double rv = refNested[i * RE::kStatsChannels + ch];
					const double nv = refNaive[i * RE::kStatsChannels + ch];
					const double err = std::fabs(gv - rv) / (std::max)(std::fabs(rv), 1.0);
					const double nErr = std::fabs(gv - nv) / (std::max)(std::fabs(nv), 1.0);
					worst = (std::max)(worst, err);
					if (err > tol) ++bad;
					if (nErr > tol) ++naiveBad;
				}
				for (int ch = 0; ch < 4; ++ch)
					if (gotPure[5][i * 4 + ch] != 0.0f) ++auxBad;
			}
			char msg[200];
			snprintf(msg, sizeof(msg), "P11_NESTED_BANDS blocks=%zu bad=%d naive_bad=%d aux_bad=%d worst=%.2e\n",
				p11Grid.Count(), bad, naiveBad, auxBad, worst);
			Logger::WriteMessage(msg);
			Assert::AreEqual(0, bad, L"nestedBands GPU output must match CPU StatsGridMirror with re_band_block indexing");
			Assert::AreEqual(0, auxBad, L"nestedBands aux texel must be zeros");
			Assert::IsTrue(naiveBad > 0, L"negative control: naive un-nested blk indexing must diverge from GPU output");
		}
	};
}
