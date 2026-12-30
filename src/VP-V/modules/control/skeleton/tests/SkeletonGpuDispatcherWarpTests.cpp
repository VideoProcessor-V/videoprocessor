// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// 70b G1: the skeleton's render-thread GPU dispatcher on the libplacebo WARP device (TargetLutGpuFixture; WARP unless
// VP_TEST_GPU=hardware): the tap plane carries all 1024 10-bit codes exactly, the extend pass equals the CPU
// RegionEvidence::ExtendPicture, the product textures equal the declaration, releases are deferred and counted, and the
// lane form (tap bands, extend, kernel steps) equals the live form texel for texel.
#include "pch.h"
#include <VP-V/tests/VpLutGpuTestSupport.h>
#include <VP-V/core/ComputeOnce.h>
#include <VP-V/core/ProductGraph.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/core/VramUsers.h>
#include <VP-V/modules/input/capture/CapturePayload.h>
#include <VP-V/modules/input/capture/EarlyUpload.h>
#include <VP-V/modules/input/capture/EarlyUploadHandoff.h>
#include <VP-V/modules/input/capture/VpvTwoPlaneEncoding.h>
#include <VP-V/modules/control/skeleton/gpu/GpuProductCost.h>
#include <VP-V/modules/control/skeleton/gpu/OwnerGpuDevice.h>
#include <VP-V/modules/control/skeleton/gpu/SkeletonGpuDispatcher.h>
#include <VP-V/core/AnalysisLaneInternal.h>
#include <VP-V/modules/control/skeleton/SkeletonModule.h>
#include <VP-V/modules/input/capture/SourcePlanes.h>
#include <VP-V/modules/input/capture/SourceRing.h>
#include <VP-V/modules/input/signal/ResyncExtension.h>
#include <VP-V/modules/input/source_analysis/SourceFrameTap.h>
#include <VP-V/modules/input/source_analysis/lane/LaneGpuGrainKernel.h>
#include <VP-V/modules/input/source_analysis/lane/LaneGpuLightKernel.h>
#include <VP-V/modules/input/source_analysis/lane/LaneGpuProducts.h>
#include <VP-V/modules/input/source_analysis/lane/LaneGpuRegionKernel.h>
#include <VP-V/modules/repair/grain_split/GrainLevelGpu.h>
#include <VP-V/modules/repair/grain_split/GrainSplitVariantOwner.h>

#include <libplacebo/cache.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/shaders/custom.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <limits>
#include <map>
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

		pl_tex ReadableR16(pl_gpu gpu, int w, int h)
		{
			pl_tex_params tp{};
			tp.w = w;
			tp.h = h;
			tp.format = PlTexBackend::FindFormat(gpu, TexFormat::R16);
			tp.sampleable = true;
			tp.storable = true;
			tp.host_writable = true;
			tp.host_readable = true;
			Assert::IsNotNull(tp.format, L"no r16 format");
			pl_tex t = pl_tex_create(gpu, &tp);
			Assert::IsNotNull(t, L"cannot create the r16 texture");
			return t;
		}

		struct ScopedPlTex
		{
			pl_gpu gpu = nullptr;
			pl_tex tex = nullptr;
			ScopedPlTex() = default;
			ScopedPlTex(pl_gpu g, pl_tex t) : gpu(g), tex(t) {}
			ScopedPlTex(const ScopedPlTex&) = delete;
			ScopedPlTex& operator=(const ScopedPlTex&) = delete;
			ScopedPlTex(ScopedPlTex&& o) noexcept : gpu(o.gpu), tex(o.tex) { o.gpu = nullptr; o.tex = nullptr; }
			ScopedPlTex& operator=(ScopedPlTex&& o) noexcept
			{
				if (this != &o)
				{
					Reset();
					gpu = o.gpu; tex = o.tex;
					o.gpu = nullptr; o.tex = nullptr;
				}
				return *this;
			}
			void Reset()
			{
				if (gpu && tex) pl_tex_destroy(gpu, &tex);
				tex = nullptr;
			}
			~ScopedPlTex() { Reset(); }
		};

		struct ScopedPlDispatch
		{
			pl_dispatch dispatch = nullptr;
			explicit ScopedPlDispatch(pl_dispatch d = nullptr) : dispatch(d) {}
			ScopedPlDispatch(const ScopedPlDispatch&) = delete;
			ScopedPlDispatch& operator=(const ScopedPlDispatch&) = delete;
			~ScopedPlDispatch() { if (dispatch) pl_dispatch_destroy(&dispatch); }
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

		// One compute pass: out(p) = header body over `src` (sampled) into `dst` (storage).
		bool Pass(pl_dispatch dispatch, const char* body, pl_tex src, pl_tex dst, int w, int h)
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
			c.description = "skeleton dispatcher test";
			c.body = body;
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
			p.dispatch_size[0] = (w + 7) / 8;
			p.dispatch_size[1] = (h + 7) / 8;
			p.dispatch_size[2] = 1;
			return pl_dispatch_compute(dispatch, &p);
		}

		// A P10 stand-in with the real Full layout (split rgba32f per pixel + blocks rgba32f per 16 px cell) and the
		// splitter's seven steps (unit 5): step 0 copies the extended plane's codes into the split texture, the others record nothing.
		class CopyKernel : public VpLaneProducts::IProductKernel
		{
		public:
			ProductId Product() const override { return kP10GrainSplit; }
			ProductTexLayout Layout(Dims) const override
			{
				ProductTexLayout l;
				TexTerm a;
				a.shift = 0;
				a.fmt = TexFormat::RGBA32F;
				TexTerm b;
				b.shift = 4;
				b.fmt = TexFormat::RGBA32F;
				l.terms.push_back(a);
				l.terms.push_back(b);
				return l;
			}
			uint32_t Steps(Dims) const override { return kP10SplitterStepsLocal; }
			bool NeedsTap() const override { return true; }
			bool Step(VpLaneProducts::KernelContext& c, uint32_t step) override
			{
				++steps;
				if (step != 0)
					return true;
				if (!c.extended || c.outCount < 1)
					return false;
				return Pass(c.dispatch,
					"ivec2 p = ivec2(gl_GlobalInvocationID.xy);\n"
					"if (p.x >= textureSize(t_src, 0).x || p.y >= textureSize(t_src, 0).y) return;\n"
					"float v = floor(texelFetch(t_src, p, 0).x * 65535.0 + 0.5) / 64.0;\n"
					"imageStore(t_dst, p, vec4(v, 0.0, 0.0, 1.0));\n",
					c.extended, c.out[0], int(c.dims.width), int(c.dims.height));
			}
			void Release(pl_gpu) override {}
			static constexpr uint32_t kP10SplitterStepsLocal = VpLaneProducts::kP10SplitterSteps;
			int steps = 0;
		};

		std::vector<uint16_t> Codes(int w, int h, uint32_t seed)
		{
			std::vector<uint16_t> v(size_t(w) * h);
			for (size_t i = 0; i < v.size(); ++i)
			{
				seed = seed * 1664525u + 1013904223u;
				v[i] = uint16_t(64 + (seed >> 8) % 877u);   // studio codes 64..940
			}
			return v;
		}

		SourceFrameView ViewOf(const std::vector<uint16_t>& codes, int w, int h, uint64_t seq)
		{
			SourceFrameView v;
			v.seq = seq;
			v.luma = codes.data();
			v.width = uint32_t(w);
			v.height = uint32_t(h);
			v.strideSamples = uint32_t(w);
			v.msbShift = 6;
			return v;
		}

		struct Setup
		{
			Registry reg;
			Graph graph;
			TierPlan plan;
			Dims dims;
			explicit Setup(Dims d, bool compact = false) : reg(VpLaneProducts::TapFormProducts(SkeletonProducts(compact))), dims(d)
			{
				ConsumerDecl c;
				c.id = 1;
				AddConsume(c, kP10GrainSplit);
				GraphSettings gs;
				gs.dims = d;
				gs.queueDepth = 4;
				gs.laneLead = 1;
				graph = BuildGraph(reg, std::vector<ConsumerDecl>{ c }, gs);
				TierEntry e;
				e.id = kP10GrainSplit;
				e.backend = Backend::GpuCompute;
				e.grant = Grant::Lane;
				plan.entries.push_back(e);
			}
			const Node& P10() const
			{
				for (const Node& n : graph.nodes)
					if (n.id == kP10GrainSplit)
						return n;
				Assert::Fail(L"P10 not in the graph");
				return graph.nodes[0];
			}
		};
	}

	TEST_CLASS(SkeletonGpuDispatcherWarpTests)
	{
	public:
		// All 1024 10-bit codes survive the tap upload (code << 6 in R16 unorm) and the reader's law
		// floor(texel * 65535 + 0.5) / 64 gives each code back exactly.
		BEGIN_TEST_METHOD_ATTRIBUTE(TapCarriesEvery10BitCodeExactly)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(TapCarriesEvery10BitCodeExactly)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			const int w = 256, h = 4;
			std::vector<uint16_t> codes(size_t(w) * h);
			for (size_t i = 0; i < codes.size(); ++i)
				codes[i] = uint16_t(i);   // 0..1023
			ScopedPlTex tap(gpu, ReadableR16(gpu, w, h));
			std::vector<uint16_t> scratch;
			Assert::IsTrue(VpLaneProducts::UploadTapRows(gpu, tap.tex, ViewOf(codes, w, h, 1), 0, 2, scratch), L"band 0");
			Assert::IsTrue(VpLaneProducts::UploadTapRows(gpu, tap.tex, ViewOf(codes, w, h, 1), 2, 4, scratch), L"band 1");
			const std::vector<uint16_t> raw = Download<uint16_t>(gpu, tap.tex, 1);
			for (size_t i = 0; i < raw.size(); ++i)
				Assert::IsTrue(raw[i] == uint16_t(codes[i] << 6), L"tap = code << 6");

			ScopedPlTex out;
			{
				pl_tex_params tp{};
				tp.w = w;
				tp.h = h;
				tp.format = PlTexBackend::FindFormat(gpu, TexFormat::RGBA32F);
				tp.storable = true;
				tp.sampleable = true;
				tp.host_readable = true;
				out = ScopedPlTex(gpu, pl_tex_create(gpu, &tp));
			}
			Assert::IsNotNull(out.tex, L"cannot create RGBA32F output texture");
			ScopedPlDispatch dispatch(pl_dispatch_create(gpu->log, gpu));
			Assert::IsNotNull(dispatch.dispatch, L"cannot create pl_dispatch");
			Assert::IsTrue(Pass(dispatch.dispatch,
				"ivec2 p = ivec2(gl_GlobalInvocationID.xy);\n"
				"if (p.x >= 256 || p.y >= 4) return;\n"
				"imageStore(t_dst, p, vec4(floor(texelFetch(t_src, p, 0).x * 65535.0 + 0.5) / 64.0, 0.0, 0.0, 1.0));\n",
				tap.tex, out.tex, w, h), L"reader pass");
			const std::vector<float> back = Download<float>(gpu, out.tex, 4);
			for (size_t i = 0; i < codes.size(); ++i)
				Assert::IsTrue(back[i * 4] == float(codes[i]), L"the code comes back exactly");
		}

		// The extend pass equals RegionEvidence::ExtendPicture (mirror about the picture edge) texel for texel.
		BEGIN_TEST_METHOD_ATTRIBUTE(ExtendMatchesTheCpuReference)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ExtendMatchesTheCpuReference)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			const int w = 96, h = 64;
			const std::vector<uint16_t> codes = Codes(w, h, 4242u);
			ScopedPlTex tap(gpu, ReadableR16(gpu, w, h));
			ScopedPlTex ext(gpu, ReadableR16(gpu, w, h));
			std::vector<uint16_t> scratch;
			Assert::IsTrue(VpLaneProducts::UploadTapRows(gpu, tap.tex, ViewOf(codes, w, h, 1), 0, uint32_t(h), scratch), L"upload");
			ScopedPlDispatch dispatch(pl_dispatch_create(gpu->log, gpu));
			Assert::IsNotNull(dispatch.dispatch, L"cannot create pl_dispatch");
			const RegionEvidence::Rect rects[3] = { { 8, 6, 80, 50 }, { 0, 0, w, h }, { 0, 20, w, 30 } };
			for (const RegionEvidence::Rect& r : rects)
			{
				Assert::IsTrue(VpLaneProducts::ExtendTap(dispatch.dispatch, tap.tex, ext.tex, r), L"extend pass");
				const std::vector<uint16_t> got = Download<uint16_t>(gpu, ext.tex, 1);
				GrainSplit::Plane y(w, h);
				for (int yy = 0; yy < h; ++yy)
					for (int x = 0; x < w; ++x)
						y.at(x, yy) = double(codes[size_t(yy) * w + x]);
				const GrainSplit::Plane ref = RegionEvidence::ExtendPicture(y, r);
				for (int yy = 0; yy < h; ++yy)
					for (int x = 0; x < w; ++x)
						Assert::IsTrue(double(got[size_t(yy) * w + x] >> 6) == ref.at(x, yy) && (got[size_t(yy) * w + x] & 63) == 0,
							L"extended = CPU ExtendPicture");
			}
		}

		// The product textures are exactly the declaration (ring + live); a size change defers the old set's release to
		// FlushReleases; Release frees everything; every release is counted.
		BEGIN_TEST_METHOD_ATTRIBUTE(AllocationEqualsDeclarationAndReleasesAreDeferred)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(AllocationEqualsDeclarationAndReleasesAreDeferred)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			SkeletonGpuDispatcher disp(fixture.Gpu(), true);
			Assert::IsTrue(disp.Valid(), L"own dispatch on the renderer's gpu");
			disp.AddKernel(std::unique_ptr<VpLaneProducts::IProductKernel>(new CopyKernel()));
			Setup s(Dims{ 128, 64 });
			{ const bool cfgOk = disp.Configure(s.graph, s.reg, s.plan, s.dims); std::string why = disp.LastError(); for (const FallbackCatalog::Decision& fd : disp.Fallbacks()) if (fd.engaged) why += " | " + fd.id + ": " + fd.reason; Assert::IsTrue(cfgOk, (L"configure: " + std::wstring(why.begin(), why.end())).c_str()); }
			const Node& n = s.P10();
			const uint64_t declared = uint64_t(n.ring + n.livePool) * BytesOf(s.reg.Get(kP10GrainSplit).size, s.dims);
			Assert::IsTrue(disp.AllocatedBytes() == declared && declared > 0, L"allocated = declared (ring + live)");
			Assert::IsTrue(disp.TexturesOf(kP10GrainSplit)->RingBuffers() == n.ring, L"ring buffers");
			Assert::IsTrue(disp.Stats().allocations == 1, L"one allocation");
			Assert::IsTrue(disp.Configure(s.graph, s.reg, s.plan, s.dims) && disp.Stats().allocations == 1, L"unchanged: no work");

			Setup s2(Dims{ 64, 32 });
			Assert::IsTrue(disp.Configure(s2.graph, s2.reg, s2.plan, s2.dims), L"size change");
			Assert::IsTrue(disp.PendingReleases() == 1 && disp.Stats().releasesDone == 0, L"old set waits for a GPU-legal phase");
			disp.FlushReleases();
			Assert::IsTrue(disp.PendingReleases() == 0 && disp.Stats().releasesDone == 1, L"released at the flush");
			disp.Release();
			Assert::IsTrue(disp.Stats().releasesDone == 2 && disp.AllocatedBytes() == 0, L"everything released");
		}

		// Lane (tap bands, extend, seven kernel steps, one Dispatch each) == live (DispatchLive), texel for texel.
		BEGIN_TEST_METHOD_ATTRIBUTE(LaneEqualsLive)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LaneEqualsLive)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			SkeletonGpuDispatcher disp(gpu, true);
			CopyKernel* kernel = new CopyKernel();
			disp.AddKernel(std::unique_ptr<VpLaneProducts::IProductKernel>(kernel));
			const Dims d{ 1024, 2100 };   // two tap bands (4 MB each)
			Setup s(d);
			{ const bool cfgOk = disp.Configure(s.graph, s.reg, s.plan, d); std::string why = disp.LastError(); for (const FallbackCatalog::Decision& fd : disp.Fallbacks()) if (fd.engaged) why += " | " + fd.id + ": " + fd.reason; Assert::IsTrue(cfgOk, (L"configure: " + std::wstring(why.begin(), why.end())).c_str()); }
			const std::vector<uint16_t> codes = Codes(int(d.width), int(d.height), 99u);
			const SourceFrameView view = ViewOf(codes, int(d.width), int(d.height), 7);
			const Node& n = s.P10();

			LaneJobContext job;
			job.node = &n;
			job.seq = 7;
			job.ringSlot = 0;
			job.source = &view;
			const uint32_t steps = VpLaneProducts::StepsFor(kP10GrainSplit, d);
			Assert::IsTrue(steps == VpLaneProducts::TapBands(d) + 1u + 7u && VpLaneProducts::TapBands(d) == 2u, L"2 bands + extend + 7 (WAIVER-P10V5-01: unit 5 REDUCE)");
			for (uint32_t i = 0; i < steps; ++i)
				Assert::IsTrue(disp.Dispatch(job, i, steps), L"lane chunk");
			Assert::IsTrue(kernel->steps == 7 && disp.Stats().tapBands == 2 && disp.Stats().extends == 1, L"lane passes");
			Assert::IsTrue(disp.CostOf(kP10GrainSplit).frames == 1, L"the cost counter records one completed lane frame (last chunk only)");
			// S0 / FIX-S0-COST: the dispatcher's planning cost is the per-frame pass SUM (CostOf mean), never the last single pass.
			Assert::IsTrue(disp.MeasuredMs(kP10GrainSplit) == disp.CostOf(kP10GrainSplit).MeanFrameMs(), L"MeasuredMs is the per-frame mean of all passes");
			Assert::IsTrue(disp.MeasuredMs(kP10GrainSplit) + 1e-9 >= disp.LastPassMs(kP10GrainSplit), L"the frame sum is never below one pass");
			Assert::IsFalse(disp.Dispatch(job, 0, steps + 1), L"a plan that does not match the passes is refused");

			// The live form of another frame (8) with the same content: its own tap upload (all bands) and extend.
			Assert::IsFalse(disp.DispatchLive(n, 8, 0, Header(), 0u), L"no source view: refused visibly");
			Assert::IsTrue(disp.Stats().failures >= 2 && !disp.LastError().empty(), L"failures counted with a reason");
			disp.SetLiveSourceForTesting([&codes, d](uint64_t seq, SourceFrameView* out) {
				*out = ViewOf(codes, int(d.width), int(d.height), seq);
				return true;
			});
			Assert::IsTrue(disp.DispatchLive(n, 8, 0, Header(), 0u), L"live fill");
			Assert::IsTrue(kernel->steps == 14 && disp.Stats().tapBands == 4 && disp.Stats().extends == 2, L"same passes, live");
			Assert::IsTrue(disp.CostOf(kP10GrainSplit).frames == 2, L"the cost counter records the live frame too");
			Assert::IsTrue(disp.CostOf(kP11RegionBlockStats).frames == 0, L"a product without a kernel has an empty cost");

			const VpLaneProducts::GpuProductTextures* tex = disp.TexturesOf(kP10GrainSplit);
			const std::vector<float> lane = Download<float>(gpu, tex->Ring(0, 0), 4);
			const std::vector<float> live = Download<float>(gpu, tex->Live(0, 0), 4);
			Assert::IsTrue(lane.size() == live.size() && std::memcmp(lane.data(), live.data(), lane.size() * sizeof(float)) == 0,
				L"lane == live, bit for bit");
			for (size_t i = 0; i < codes.size(); ++i)
				Assert::IsTrue(lane[i * 4] == float(codes[i]), L"lane output = the codes (full picture: extend is identity)");
		}

		// K#12 (SK-VRAM PERF-6, GEM-179): when oldJobsJoined == true, Configure destroys old product textures BEFORE
		// allocating replacements so peak VRAM stays <= max(old, new) with zero graveyard; negative control
		// (oldJobsJoined == false) queues the old set in the graveyard and peaks at old + new.
		BEGIN_TEST_METHOD_ATTRIBUTE(ConfigureWithOldJobsJoinedReclaimsBeforeAllocatingKeepingPeakAtMax)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ConfigureWithOldJobsJoinedReclaimsBeforeAllocatingKeepingPeakAtMax)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			SkeletonGpuDispatcher disp(fixture.Gpu(), true);
			Assert::IsTrue(disp.Valid(), L"own dispatch on the renderer's gpu");
			disp.AddKernel(std::unique_ptr<VpLaneProducts::IProductKernel>(new CopyKernel()));

			Setup s1(Dims{ 64, 48 });
			{
				const bool cfgOk = disp.Configure(s1.graph, s1.reg, s1.plan, s1.dims, 0u, false);
				std::string why = disp.LastError();
				for (const FallbackCatalog::Decision& fd : disp.Fallbacks())
					if (fd.engaged)
						why += " | " + fd.id + ": " + fd.reason;
				Assert::IsTrue(cfgOk, (L"initial configure 64x48: " + std::wstring(why.begin(), why.end())).c_str());
			}
			const uint64_t oldBytes = disp.AllocatedBytes();
			Assert::IsTrue(oldBytes > 0u, L"initial 64x48 allocation is non-zero");
			Assert::AreEqual(uint64_t(0), disp.GraveyardBytes(), L"no graveyard after initial configure");
			Assert::IsTrue(disp.HoldsVideoMemory(), L"HoldsVideoMemory true while product textures allocated");

			// Joined reconfigure to larger 96x64: old textures destroyed BEFORE allocating new -> peak <= max(old, new).
			disp.ResetPeakBytesForTesting();
			Setup s2(Dims{ 96, 64 });
			Assert::IsTrue(disp.Configure(s2.graph, s2.reg, s2.plan, s2.dims, 0u, true),
				L"K#12: reconfigure 64x48 -> 96x64 with oldJobsJoined=true succeeds");
			const uint64_t newBytes = disp.AllocatedBytes();
			Assert::IsTrue(newBytes > oldBytes, L"96x64 allocation is strictly larger than 64x48");
			Assert::AreEqual(size_t(0), disp.PendingReleases(),
				L"K#12: oldJobsJoined=true leaves zero pending graveyard releases");
			Assert::AreEqual(uint64_t(0), disp.GraveyardBytes(),
				L"K#12: oldJobsJoined=true holds zero graveyard bytes");
			Assert::IsTrue(disp.Stats().releasesDone >= 1u,
				L"K#12: old texture set destroyed immediately before allocating replacements");
			Assert::IsTrue(disp.PeakAllocatedBytes() <= (std::max)(oldBytes, newBytes),
				L"K#12: joined reconfigure peak VRAM stays <= max(oldBytes, newBytes)");
			Assert::IsTrue(disp.PeakAllocatedBytes() < oldBytes + newBytes,
				L"K#12: joined reconfigure never spikes to oldBytes + newBytes");
			Assert::AreEqual(newBytes, disp.AllocatedBytes(),
				L"K#12: live allocation equals newBytes");

			// In-test negative control (oldJobsJoined = false): reconfigure back to 64x48 keeps old set in graveyard
			// and peaks at newBytes + oldBytes.
			disp.ResetPeakBytesForTesting();
			Assert::IsTrue(disp.Configure(s1.graph, s1.reg, s1.plan, s1.dims, 0u, false),
				L"K#12 negative control: reconfigure 96x64 -> 64x48 with oldJobsJoined=false succeeds");
			Assert::IsTrue(disp.PendingReleases() >= 1u,
				L"K#12 negative control: unjoined path queues old texture set in graveyard");
			Assert::AreEqual(newBytes, disp.GraveyardBytes(),
				L"K#12 negative control: graveyard holds full previous texture set bytes");
			Assert::AreEqual(newBytes + oldBytes, disp.PeakAllocatedBytes(),
				L"K#12 negative control: unjoined path peaks at newBytes + oldBytes");
			Assert::AreEqual(oldBytes, disp.AllocatedBytes(),
				L"live allocation equals oldBytes after shrinking back to 64x48");
			Assert::IsTrue(disp.HoldsVideoMemory(), L"HoldsVideoMemory true with live + graveyard textures");

			disp.FlushReleases();
			Assert::AreEqual(size_t(0), disp.PendingReleases(), L"FlushReleases drains graveyard");
			Assert::AreEqual(uint64_t(0), disp.GraveyardBytes(), L"FlushReleases zeroes GraveyardBytes");
			disp.Release();
			Assert::AreEqual(uint64_t(0), disp.AllocatedBytes(), L"Release frees all live textures");
			Assert::IsFalse(disp.HoldsVideoMemory(), L"HoldsVideoMemory false after Release");
		}

		// W23-C2-S1-H1 (bff541a87) + MEDIUM-4 (24d188643):
		// (1) EnsureTap re-runs ExtendTap when P4 active-picture ancestry rect changes on an already-extended tap
		//     (e.g. full-frame {0,0,w,h} -> letterbox {0,12,w,52}), reflecting active row 12 into letterbox rows 0..11
		//     instead of keeping stale black bars.
		// (2) Failed ExtendTap clears t.extendedDone BEFORE ExtendTap and updates t.picture ONLY AFTER ExtendTap succeeds,
		//     so a retry with the same cropped P4 rect re-extends cleanly instead of skipping ExtendTap with stale bars.
		// (3) Changing SourceFrameView::luma or msbShift for the same seq re-uploads tap bands and re-runs ExtendTap,
		//     and DispatchLive clears t->pinned on kP10GrainSplit finish/fail so tap slots are never leaked/starved.
		BEGIN_TEST_METHOD_ATTRIBUTE(EnsureTapReExtendsOnP4CropSourceChangeAndFailedExtendRetry)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(EnsureTapReExtendsOnP4CropSourceChangeAndFailedExtendRetry)
		{
			class P11CopyExtendedKernel : public VpLaneProducts::IProductKernel
			{
			public:
				ProductId Product() const override { return kP11RegionBlockStats; }
				ProductTexLayout Layout(Dims) const override
				{
					ProductTexLayout l;
					TexTerm a;
					a.shift = 4;
					a.fmt = TexFormat::RGBA32F;
					for (int i = 0; i < 6; ++i)
						l.terms.push_back(a);
					return l;
				}
				uint32_t Steps(Dims) const override { return 1u; }
				bool NeedsTap() const override { return true; }
				bool Step(VpLaneProducts::KernelContext& c, uint32_t) override
				{
					if (!c.extended || c.outCount < 1)
						return false;
					return Pass(c.dispatch,
						"ivec2 p = ivec2(gl_GlobalInvocationID.xy);\n"
						"if (p.x >= 1 || p.y >= 1) return;\n"
						"float v = floor(texelFetch(t_src, ivec2(0, 0), 0).x * 65535.0 + 0.5) / 64.0;\n"
						"imageStore(t_dst, p, vec4(v, 0.0, 0.0, 1.0));\n",
						c.extended, c.out[0], 1, 1);
				}
				void Release(pl_gpu) override {}
			};

			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			SkeletonGpuDispatcher disp(gpu, true);
			disp.AddKernel(std::unique_ptr<VpLaneProducts::IProductKernel>(new CopyKernel()));
			disp.AddKernel(std::unique_ptr<VpLaneProducts::IProductKernel>(new P11CopyExtendedKernel()));

			const Dims d{ 64, 64 };
			Registry reg = VpLaneProducts::TapFormProducts(SkeletonProducts());
			ConsumerDecl cDecl;
			cDecl.id = 1;
			AddConsume(cDecl, kP10GrainSplit);
			AddConsume(cDecl, kP11RegionBlockStats);
			GraphSettings gs;
			gs.dims = d;
			gs.queueDepth = 4;
			gs.laneLead = 1;
			const Graph graph = BuildGraph(reg, std::vector<ConsumerDecl>{ cDecl }, gs);
			TierPlan plan;
			for (ProductId pid : { kP10GrainSplit, kP11RegionBlockStats })
			{
				TierEntry e;
				e.id = pid;
				e.backend = Backend::GpuCompute;
				e.grant = Grant::Lane;
				plan.entries.push_back(e);
			}
			Assert::IsTrue(disp.Configure(graph, reg, plan, d), L"configure P10 + P11");

			const Node* p10Node = nullptr;
			const Node* p11Node = nullptr;
			for (const Node& nd : graph.nodes)
			{
				if (nd.id == kP10GrainSplit) p10Node = &nd;
				if (nd.id == kP11RegionBlockStats) p11Node = &nd;
			}
			Assert::IsTrue(p10Node != nullptr && p11Node != nullptr, L"P10 and P11 nodes present");

			// Synthesize letterboxed frame (rows 0..11 and 52..63 = black bar code 64; active rows 12..51 = code 800).
			std::vector<uint16_t> codesA(size_t(d.width) * d.height, 64u);
			for (uint32_t y = 12; y < 52; ++y)
				for (uint32_t x = 0; x < d.width; ++x)
					codesA[size_t(y) * d.width + x] = 800u;
			SourceFrameView viewA = ViewOf(codesA, int(d.width), int(d.height), 20u);

			// 1. Run P10 for seq 20 WITHOUT P4 (full-frame rect {0,0,64,64}): row 0 stays bar code 64.
			LaneJobContext p10Job;
			p10Job.node = p10Node;
			p10Job.seq = 20u;
			p10Job.ringSlot = 0;
			p10Job.source = &viewA;
			const uint32_t p10Steps = VpLaneProducts::StepsFor(kP10GrainSplit, d);
			for (uint32_t i = 0; i < p10Steps; ++i)
				Assert::IsTrue(disp.Dispatch(p10Job, i, p10Steps), L"initial full-frame P10 dispatch");
			Assert::AreEqual(uint64_t(1), disp.Stats().extends, L"1 full-frame ExtendTap run");
			const auto fullOut = Download<float>(gpu, disp.TexturesOf(kP10GrainSplit)->Ring(0, 0), 4);
			Assert::AreEqual(64.0f, fullOut[0], 0.0f, L"negative control (uncropped P4): row 0 holds black bar code 64");

			// Prepare P11 job for the SAME seq 20 WITH P4 active-picture rect {0, 12, 64, 52} (half-plane rectY0=6, rectY1=26).
			size_t p4InputIdx = 0;
			bool foundP4 = false;
			for (size_t k = 0; k < p11Node->inputs.size(); ++k)
			{
				if (p11Node->inputs[k].product == kP4SourceStats)
				{
					p4InputIdx = k;
					foundP4 = true;
					break;
				}
			}
			Assert::IsTrue(foundP4, L"P11 consumes kP4SourceStats");

			std::vector<uint8_t> p4CropBytes(VpLaneProducts::kStatsBytes, 0u);
			{
				VpUnit::SourceStats::Record rec{};
				rec.version = VpUnit::SourceStats::kRecordVersion;
				rec.halfWidth = d.width / 2u;
				rec.halfHeight = d.height / 2u;
				rec.rectFound = 1u;
				rec.rectX0 = 0u;
				rec.rectY0 = 6u;  // full top = 12
				rec.rectX1 = d.width / 2u;
				rec.rectY1 = 26u; // full bottom = 52
				std::memcpy(p4CropBytes.data(), &rec, sizeof(rec));
			}
			SlotSet dummyP4Set(kP4SourceStats, 4u, 1u);
			LaneInputs p11Inputs;
			p11Inputs.count = p11Node->inputs.size();
			p11Inputs.sets[p4InputIdx] = &dummyP4Set;
			p11Inputs.seqs[p4InputIdx] = 20u;
			p11Inputs.liveIndex[p4InputIdx] = 0;

			LaneJobContext p11CropJob;
			p11CropJob.node = p11Node;
			p11CropJob.seq = 20u;
			p11CropJob.ringSlot = 0;
			p11CropJob.source = &viewA;
			p11CropJob.inputs = &p11Inputs;
			p11CropJob.inputData[p4InputIdx] = p4CropBytes.data();

			// 2. Force ExtendTap to fail once (temporarily mismatch extended->params.w so ExtendTap returns false at entry
			//    without touching GPU state), then restore and retry with the exact same cropped P4 rect (24d188643 MEDIUM-4)!
			pl_tex extTex = disp.TapOf(20u, true);
			Assert::IsNotNull(extTex, L"extended tap exists for seq 20");
			const int savedW = extTex->params.w;
			const_cast<pl_tex_t*>(extTex)->params.w = 0;
			const bool failedAttempt = disp.Dispatch(p11CropJob, 0, 1);
			const_cast<pl_tex_t*>(extTex)->params.w = savedW;
			Assert::IsFalse(failedAttempt, L"forced ExtendTap failure declines Dispatch");
			Assert::AreEqual(uint64_t(1), disp.Stats().extends, L"failed ExtendTap does not increment extends");

			// Retry with restored width and SAME cropped P4 rect: must re-run ExtendTap and mirror active row 12 (800) into row 0!
			Assert::IsTrue(disp.Dispatch(p11CropJob, 0, 1), L"24d188643 MEDIUM-4: retry after failed ExtendTap succeeds");
			Assert::AreEqual(uint64_t(2), disp.Stats().extends,
				L"S1-H1 + MEDIUM-4: P4 crop replacement + failed-extend retry re-ran ExtendTap");
			const auto cropOut = Download<float>(gpu, disp.TexturesOf(kP11RegionBlockStats)->Ring(0, 0), 4);
			Assert::AreEqual(800.0f, cropOut[0], 0.0f,
				L"S1-H1: ExtendTap reflected active-picture code 800 over letterbox bar row 0 (was 64 before re-extend)");

			// 3. Changing SourceFrameView::luma on the same seq 20 re-uploads tap bands and re-extends!
			std::vector<uint16_t> codesB(size_t(d.width) * d.height, 512u);
			SourceFrameView viewB = ViewOf(codesB, int(d.width), int(d.height), 20u);
			p11CropJob.source = &viewB;
			const uint64_t bandsBefore = disp.Stats().tapBands;
			Assert::IsTrue(disp.Dispatch(p11CropJob, 0, 1), L"S1-H1: source pointer replacement on seq 20 succeeds");
			Assert::IsTrue(disp.Stats().tapBands > bandsBefore && disp.Stats().extends == 3u,
				L"S1-H1: changing view.luma re-uploaded tap bands and re-ran ExtendTap");
			const auto replacedOut = Download<float>(gpu, disp.TexturesOf(kP11RegionBlockStats)->Ring(0, 0), 4);
			Assert::AreEqual(512.0f, replacedOut[0], 0.0f, L"S1-H1: updated luma codes 512 propagated through re-uploaded tap");

			// 4. DispatchLive on kP10GrainSplit clears t->pinned so >kMaxTaps (16) live frames never starve the tap ring!
			disp.SetLiveSourceForTesting([&codesB, d](uint64_t seq, SourceFrameView* out) {
				*out = ViewOf(codesB, int(d.width), int(d.height), seq);
				return true;
			});
			for (uint64_t seq = 100u; seq < 120u; ++seq)
				Assert::IsTrue(disp.DispatchLive(*p10Node, seq, 0, Header(), 0u),
					L"S1-H1: DispatchLive clears t->pinned on kP10GrainSplit so 20 consecutive frames never exhaust tap slots");
		}

		// W4-3e (G1): P13 GPU source builds the R16 tap in 1 GPU pass (p13TapHits >= 1, cpuTapFallbacks == 0, tapBands == 0),
		// unifies Lane P10 (both Full and Compact storage) with Memo VariantFor(w,h,1.0,10) so kP10GrainSplit + kP10gGrainLevel
		// reuse AcquireSource::LaneSlot with VariantOwner::Computes() == 0, falls through to VariantOwner::Fill when lane P10
		// is absent, and visibly falls back to CPU UploadTapRows (cpuTapFallbacks == 1) on the P13-absent negative control.
		BEGIN_TEST_METHOD_ATTRIBUTE(G1SingleGpuP10FromP13UnifiesLaneAndMemoVariantWithCpuFallbackControl)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(G1SingleGpuP10FromP13UnifiesLaneAndMemoVariantWithCpuFallbackControl)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			const int w = 128, h = 768;   // >= 764 lines so RegionEvidence::BlockSizeFor(h) == 16 (scale == 1.0)
			const Dims d{ uint32_t(w), uint32_t(h) };
			const std::vector<uint16_t> codes = Codes(w, h, 202604u);

			// Upload P010 MSB-aligned (code << 6) R16 unorm luma plane for P13.
			std::vector<uint16_t> p010Plane(codes.size());
			for (size_t i = 0; i < codes.size(); ++i)
				p010Plane[i] = uint16_t(codes[i] * 64u);
			pl_tex p13Tex = nullptr;
			{
				pl_tex_params tp{};
				tp.w = w;
				tp.h = h;
				tp.format = PlTexBackend::FindFormat(gpu, TexFormat::R16);
				tp.sampleable = true;
				tp.initial_data = p010Plane.data();
				p13Tex = tp.format ? pl_tex_create(gpu, &tp) : nullptr;
			}
			Assert::IsNotNull(p13Tex, L"P13 R16 luma texture created");
			struct P13TexGuard
			{
				pl_gpu gpu;
				pl_tex tex;
				~P13TexGuard() { if (gpu && tex) pl_tex_destroy(gpu, &tex); }
			} p13Guard{ gpu, p13Tex };

			for (const GrainSplit::Storage storage : { GrainSplit::Storage::Full, GrainSplit::Storage::Compact })
			{
				// TD-06: disp must outlive scope so scope.memo releases pinned GpuProductTextures before ~disp.
				SkeletonGpuDispatcher disp(gpu, true);
				struct HostScope
				{
					Vpv::Skeleton::OwnerGpuDevice ownerDev;
					GrainSplit::Gpu::VariantOwner variantOwner;
					std::shared_ptr<GrainSplit::LevelGpu::Counters> p10gCounters;
					SkeletonMemo memo;
					explicit HostScope(pl_gpu g) : ownerDev(g), p10gCounters(std::make_shared<GrainSplit::LevelGpu::Counters>()) {}
					~HostScope()
					{
						memo.ReleaseGpuSpots();
						ownerDev.Release();
						Vpv::Capture::SourcePlanes::Forget(this);
					}
				} scope(gpu);
				struct ScopedLaneUnbind
				{
					HostScope* s;
					SkeletonGpuDispatcher* d;
					pl_gpu g;
					~ScopedLaneUnbind()
					{
						s->memo.UnbindLane(d);
						s->memo.ReleaseGpuSpots();
						d->FlushReleases();
						d->Release();
						pl_gpu_finish(g);
					}
				} laneUnbind{ &scope, &disp, gpu };

				scope.memo.SetHost(&scope);
				scope.memo.SetRenderThread(std::this_thread::get_id());
				scope.memo.SetGpuDispatcherPresent(true);
				scope.memo.SetGpuBudget(true, uint64_t(1) << 30);
				scope.memo.SetGpuDevice(&scope.ownerDev);
				Assert::IsTrue(scope.memo.RegisterOwnerFill(kP13SourceRing, AcquireForm::Gpu, Vpv::Capture::SourcePlanes::kUnit,
					Vpv::Capture::SourcePlanes::MakeOwnerFill()) == SkeletonMemo::Registration::Registered);
				Assert::IsTrue(scope.variantOwner.Register(scope.memo, w, h) == SkeletonMemo::Registration::Registered);
				Assert::IsTrue(scope.memo.RegisterOwnerFill(kP10gGrainLevel, AcquireForm::Gpu, GrainSplit::LevelGpu::kOwnerUnit,
					GrainSplit::LevelGpu::MakeOwnerFill(GrainSplit::LevelGpu::ReserveBytes(d), scope.p10gCounters)) ==
					SkeletonMemo::Registration::Registered);
				VpLaneProducts::GrainSplitKernel* grainKernel = new VpLaneProducts::GrainSplitKernel(storage);
				disp.AddKernel(std::unique_ptr<VpLaneProducts::IProductKernel>(grainKernel));
				Setup s(d, storage == GrainSplit::Storage::Compact);
				Assert::IsTrue(disp.Configure(s.graph, s.reg, s.plan, d), L"configure GrainSplitKernel on dispatcher");
				const Node& p10Node = s.P10();

				// Wire P13 GPU lookup (mirrors SkeletonModule.cpp SetP13Lookup).
				SkeletonMemo* memoPtr = &scope.memo;
				disp.SetP13Lookup([memoPtr](uint64_t seq, SkeletonGpuDispatcher::P13TapSource* out) -> bool {
					if (!memoPtr || !out)
						return false;
					const AcquireResult src = memoPtr->Acquire(kP13SourceRing, seq, AcquireForm::Gpu);
					const Vpv::Capture::SourcePlaneSet* facts = Vpv::Capture::SourcePlanes::FactsOf(src);
					if (!src.Ok() || !facts || !src.gpu.resource || facts->rgb || facts->fullRange)
						return false;
					const pl_tex luma = static_cast<pl_tex>(src.gpu.resource);
					if (!luma || !luma->params.format || luma->params.format->type != PL_FMT_UNORM ||
						luma->params.format->num_components != 1 || luma->params.format->component_depth[0] != 16)
						return false;
					const int colorDepth = facts->repr.bits.color_depth > 0 ? facts->repr.bits.color_depth : 10;
					const int bitShift = facts->repr.bits.bit_shift;
					if (colorDepth < 8 || colorDepth > 12 || bitShift < 0 || bitShift + colorDepth > 16)
						return false;
					out->tex = luma;
					out->msbShift = uint32_t(16 - colorDepth - bitShift);
					out->dvRaw = false;
					out->sourceBits = uint32_t(colorDepth);
					return true;
				});

				// Bind lane slot source with G1 Frame wrapper + matchesVariant predicate.
				uint64_t publishedLaneSeq = 0u;
				int publishedRingSlot = 0;
				SkeletonGpuDispatcher* dispPtr = &disp;
				LaneSlotSource laneSrc;
				laneSrc.token = &disp;
				laneSrc.matchesVariant = [dispPtr, d](ProductId id, VariantKey v) -> bool {
					if (id != kP10GrainSplit)
						return false;
					const VpLaneProducts::GrainSplitKernel* gk =
						dynamic_cast<const VpLaneProducts::GrainSplitKernel*>(dispPtr->KernelOf(id));
					if (!gk)
						return false;
					const int B = RegionEvidence::BlockSizeFor(int(d.height));
					return v == GrainSplit::Gpu::VariantFor(int(d.width), int(d.height), double(B) / 16.0, gk->SourceBits());
				};
				laneSrc.read = [dispPtr, d, &publishedLaneSeq, &publishedRingSlot](ProductId id, uint64_t seq, AcquireForm form, LaneSlotSource::Read* out) -> LaneSlotSource::State {
					if (id != kP10GrainSplit)
						return LaneSlotSource::State::NotLaneProduct;
					if (form != AcquireForm::Gpu || seq == 0u || seq != publishedLaneSeq)
						return LaneSlotSource::State::Absent;
					const std::shared_ptr<const VpLaneProducts::GpuProductTextures> set = dispPtr->SharedTexturesOf(id);
					const VpLaneProducts::GrainSplitKernel* gk =
						dynamic_cast<const VpLaneProducts::GrainSplitKernel*>(dispPtr->KernelOf(id));
					if (!set || !gk)
						return LaneSlotSource::State::NoHandle;
					struct Hold
					{
						std::shared_ptr<const VpLaneProducts::GpuProductTextures> set;
						GrainSplit::Gpu::Frame frame;
					};
					std::shared_ptr<Hold> hold = std::make_shared<Hold>();
					hold->set = set;
					if (!gk->BuildFrame(*set, true, publishedRingSlot, seq, d, &hold->frame))
						return LaneSlotSource::State::NoHandle;
					out->gpu.resource = &hold->frame;
					out->gpu.textureSet = set.get();
					out->gpu.index = publishedRingSlot;
					out->gpu.ringSlot = true;
					out->gpu.seq = seq;
					out->gpu.width = uint32_t(hold->frame.w);
					out->gpu.height = uint32_t(hold->frame.h);
					out->gpu.keepAlive = hold;
					out->pin = set;
					return LaneSlotSource::State::Present;
				};
				scope.memo.BindLane(laneSrc, {});

				auto offerP13 = [&](uint64_t seq) {
					Vpv::Capture::SourcePlaneSet set{};
					set.seq = seq;
					set.planes = 1;
					set.tex[0] = p13Tex;
					set.components[0] = 1;
					set.repr.sys = PL_COLOR_SYSTEM_BT_709;
					set.repr.levels = PL_COLOR_LEVELS_LIMITED;
					set.repr.bits.sample_depth = 16;
					set.repr.bits.color_depth = 10;
					set.repr.bits.bit_shift = 6;
					set.origin = "G1 dispatcher test";
					Assert::IsTrue(Vpv::Capture::SourcePlanes::Offer(&scope, set));
				};

				// 1. P13 GPU offered for seq = 41: P10 lane job builds R16 tap directly on GPU (job.source == nullptr!).
				offerP13(41u);
				LaneJobContext job41{};
				job41.node = &p10Node;
				job41.seq = 41u;
				job41.ringSlot = 0;
				job41.source = nullptr;
				const uint32_t steps = VpLaneProducts::StepsFor(kP10GrainSplit, d);
				for (uint32_t i = 0; i < steps; ++i)
					Assert::IsTrue(disp.Dispatch(job41, i, steps), L"G1 P13-backed P10 lane chunk");
				publishedLaneSeq = 41u;
				publishedRingSlot = 0;

				Assert::AreEqual(uint64_t(1), disp.Stats().p13TapHits, L"G1: P13 tap built once on GPU");
				Assert::AreEqual(uint64_t(0), disp.Stats().cpuTapFallbacks, L"G1: zero CPU UploadTapRows fallbacks");
				Assert::AreEqual(uint64_t(0), disp.Stats().tapBands, L"G1: zero CPU tap band uploads");
				Assert::AreEqual(uint64_t(1), disp.Stats().extends, L"G1: 1 ExtendTap pass");

				// Acquire VariantFor(w, h, 1.0, 10) AND kP10gGrainLevel on seq 41: both reuse LaneSlot with 0 VariantOwner computes!
				const VariantKey varKey = GrainSplit::Gpu::VariantFor(w, h, 1.0, 10);
				{
					const AcquireResult varRes = scope.memo.Acquire(kP10GrainSplit, 41u, AcquireForm::Gpu, varKey);
					Assert::IsTrue(varRes.Ok(), L"G1: VariantFor Acquire succeeds");
					Assert::IsTrue(varRes.source == AcquireSource::LaneSlot, L"G1: VariantFor hits AcquireSource::LaneSlot");
					const GrainSplit::Gpu::Frame* gsFrame = GrainSplit::Gpu::FrameOf(varRes);
					Assert::IsNotNull(gsFrame, L"G1: FrameOf(varRes) returns wrapped lane Frame");
					Assert::IsTrue(gsFrame->storage == grainKernel->Granted(), L"G1: wrapped Frame carries granted storage layout");
					Assert::IsTrue(GrainSplit::Gpu::CheckFit(gsFrame, w, h, 16, 1.0, 64.0 / 65535.0, 0, 41u) ==
						GrainSplit::Gpu::FitResult::Fits, L"G1: wrapped lane Frame passes CheckFit");

					const AcquireResult p10gRes = scope.memo.Acquire(kP10gGrainLevel, 41u, AcquireForm::Gpu);
					Assert::IsTrue(p10gRes.Ok(), L"G1: kP10gGrainLevel succeeds consuming lane P10 Frame");
					Assert::AreEqual(uint64_t(1), scope.p10gCounters->fills.load(), L"G1: kP10gGrainLevel computed once");
					Assert::AreEqual(uint64_t(0), scope.variantOwner.Computes(),
						L"G1: VariantOwner::Computes() == 0 (single GPU P10 compute for seq 41!)");
					Assert::IsTrue(scope.memo.CountersOf(kP10GrainSplit).reusedLane >= 2u,
						L"G1: both direct VariantFor and kP10gGrainLevel reused the lane slot");
				}

				// 2. Lane-absent fallback on seq = 42 (P13 offered, lane did NOT publish seq 42): falls through to VariantOwner::Fill.
				offerP13(42u);
				{
					const AcquireResult memoFallbackRes = scope.memo.Acquire(kP10GrainSplit, 42u, AcquireForm::Gpu, varKey);
					Assert::IsTrue(memoFallbackRes.Ok(), L"G1: VariantFor falls through to VariantOwner when lane slot absent");
					Assert::IsTrue(memoFallbackRes.source == AcquireSource::Memo, L"G1: served from Memo owner fill");
					Assert::AreEqual(uint64_t(1), scope.variantOwner.Computes(), L"G1: VariantOwner computed once for lane-absent seq 42");
				}

				// 3. Same-input P13-absent negative control on seq = 43: P13 NOT offered -> falls back visibly to CPU UploadTapRows
				//    (cpuTapFallbacks == 1, tapBands > 0) and produces bit-identical P10 blocks output to P13 GPU path!
				const SourceFrameView cpuView = ViewOf(codes, w, h, 43u);
				LaneJobContext job43{};
				job43.node = &p10Node;
				job43.seq = 43u;
				job43.ringSlot = 1;
				job43.source = &cpuView;
				for (uint32_t i = 0; i < steps; ++i)
					Assert::IsTrue(disp.Dispatch(job43, i, steps), L"G1 negative control: CPU fallback P10 chunk");
				Assert::AreEqual(uint64_t(1), disp.Stats().p13TapHits, L"negative control: p13TapHits unchanged when P13 absent");
				Assert::AreEqual(uint64_t(1), disp.Stats().cpuTapFallbacks, L"negative control: cpuTapFallbacks == 1 when P13 absent");
				Assert::IsTrue(disp.Stats().tapBands > 0u, L"negative control: CPU UploadTapRows uploaded tap bands");

				const size_t blocksTexIdx = grainKernel->Granted() == GrainSplit::Storage::Compact ? 2u : 1u;
				const std::vector<float> blocksP13 = Download<float>(gpu, disp.TexturesOf(kP10GrainSplit)->Ring(0, blocksTexIdx), 4);
				const std::vector<float> blocksCpu = Download<float>(gpu, disp.TexturesOf(kP10GrainSplit)->Ring(1, blocksTexIdx), 4);
				Assert::IsTrue(blocksP13.size() == blocksCpu.size() &&
					std::memcmp(blocksP13.data(), blocksCpu.data(), blocksP13.size() * sizeof(float)) == 0,
					L"G1: P13 GPU tap path and CPU UploadTapRows fallback produce bit-identical P10 blocks");

				scope.memo.UnbindLane(&disp);
				disp.Release();
			}
		}

		// Phase13 Red-Team: SkeletonGpuDispatcher::Configure preserves carried GPU ring texels across both same-ring
		// in-place reuse and changed-ring 1:1 blit (keeping pinned SharedTexturesOf handles valid until released),
		// while rejecting stale carry on dimension-change discontinuities AND refusing silent uninitialized-VRAM
		// publication when a texture is not blittable (Rule 4).
		BEGIN_TEST_METHOD_ATTRIBUTE(CarryGpuAcrossSameAndChangedRingPreservesTexelsAndRejectsControls)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CarryGpuAcrossSameAndChangedRingPreservesTexelsAndRejectsControls)
		{
			class P11RegionBlockStatsStubKernel : public VpLaneProducts::IProductKernel
			{
			public:
				ProductId Product() const override { return kP11RegionBlockStats; }
				ProductTexLayout Layout(Dims) const override
				{
					ProductTexLayout l;
					TexTerm a;
					a.shift = 4;
					a.fmt = TexFormat::RGBA32F;
					for (int i = 0; i < 6; ++i)
						l.terms.push_back(a);
					return l;
				}
				uint32_t Steps(Dims) const override { return 1u; }
				bool NeedsTap() const override { return false; }
				bool Step(VpLaneProducts::KernelContext&, uint32_t) override { return true; }
				void Release(pl_gpu) override {}
			};

			class P12LightLevelStubKernel : public VpLaneProducts::IProductKernel
			{
			public:
				ProductId Product() const override { return kP12LightLevel; }
				ProductTexLayout Layout(Dims d) const override
				{
					ProductTexLayout l;
					TexTerm blocks;
					blocks.shift = 4;
					blocks.fmt = TexFormat::RGBA32F;
					blocks.absW = (d.width + 15u) >> 4;
					blocks.absH = (d.height + 15u) >> 4;
					l.terms.push_back(blocks);
					return l;
				}
				uint32_t Steps(Dims) const override { return 1u; }
				bool NeedsTap() const override { return false; }
				bool Step(VpLaneProducts::KernelContext&, uint32_t) override { return true; }
				void Release(pl_gpu) override {}
			};

			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			SkeletonGpuDispatcher disp(gpu, true);
			disp.AddKernel(std::unique_ptr<VpLaneProducts::IProductKernel>(new CopyKernel()));
			disp.AddKernel(std::unique_ptr<VpLaneProducts::IProductKernel>(new P11RegionBlockStatsStubKernel()));
			disp.AddKernel(std::unique_ptr<VpLaneProducts::IProductKernel>(new P12LightLevelStubKernel()));

			const Dims d{ 64, 64 };
			const Registry reg = VpLaneProducts::TapFormProducts(SkeletonProducts());
			auto makeGraph = [&](uint8_t laneLead, Dims dims, bool withP11, bool withP12 = false) {
				ConsumerDecl c;
				c.id = 1;
				AddConsume(c, kP10GrainSplit);
				if (withP11)
					AddConsume(c, kP11RegionBlockStats);
				if (withP12)
					AddConsume(c, kP12LightLevel);
				GraphSettings gs;
				gs.dims = dims;
				gs.queueDepth = 8;
				gs.laneLead = laneLead;
				return BuildGraph(reg, std::vector<ConsumerDecl>{ c }, gs);
			};
			TierPlan plan;
			for (ProductId pid : { kP10GrainSplit, kP11RegionBlockStats, kP12LightLevel })
			{
				TierEntry e;
				e.id = pid;
				e.backend = Backend::GpuCompute;
				e.grant = Grant::Lane;
				plan.entries.push_back(e);
			}

			const Graph gLead1 = makeGraph(1, d, true, false);
			Assert::IsTrue(disp.Configure(gLead1, reg, plan, d, 0, true), L"initial Configure");
			const size_t ring1 = disp.TexturesOf(kP10GrainSplit)->RingBuffers();
			Assert::IsTrue(ring1 >= 3u, L"initial P10 ring allocated");

			const Node* p10 = gLead1.Find(kP10GrainSplit);
			Assert::IsNotNull(p10);
			const uint32_t steps = VpLaneProducts::StepsFor(kP10GrainSplit, d);

			std::vector<uint16_t> codes5(size_t(d.width) * d.height, 777u);
			std::vector<uint16_t> codes6(size_t(d.width) * d.height, 333u);
			SourceFrameView v5 = ViewOf(codes5, int(d.width), int(d.height), 5u);
			SourceFrameView v6 = ViewOf(codes6, int(d.width), int(d.height), 6u);

			LaneJobContext j5{}; j5.node = p10; j5.seq = 5u; j5.ringSlot = uint16_t(5u % ring1); j5.source = &v5;
			LaneJobContext j6{}; j6.node = p10; j6.seq = 6u; j6.ringSlot = uint16_t(6u % ring1); j6.source = &v6;
			for (uint32_t i = 0; i < steps; ++i) Assert::IsTrue(disp.Dispatch(j5, i, steps));
			for (uint32_t i = 0; i < steps; ++i) Assert::IsTrue(disp.Dispatch(j6, i, steps));

			// 1. Same-ring + same-livePool rebuild for P10 (add P12 consumer, which reads P11 only, so m_graphKey moves
			//    while P10's ring and livePool stay identical): canReuseInPlace preserves P10's exact pl_tex handle!
			const pl_tex p10Slot5Before = disp.TexturesOf(kP10GrainSplit)->Ring(5u % ring1, 0);
			const Graph gSameRingWithP12 = makeGraph(1, d, true, true);
			const std::vector<std::pair<ProductId, uint64_t>> carried56 = { { kP10GrainSplit, 5u }, { kP10GrainSplit, 6u } };
			Assert::IsTrue(disp.Configure(gSameRingWithP12, reg, plan, d, 0, true, &carried56), L"same-ring Configure");
			Assert::IsTrue(disp.TexturesOf(kP10GrainSplit)->Ring(5u % ring1, 0) == p10Slot5Before, L"same-ring reused pl_tex in place");

			// Pin SharedTexturesOf BEFORE ring-growth rebuild to verify zero UAF while external Acquire reader holds keepAlive!
			std::shared_ptr<const VpLaneProducts::GpuProductTextures> pinnedOld = disp.SharedTexturesOf(kP10GrainSplit);
			Assert::IsTrue(pinnedOld != nullptr);

			// 2. Changed-ring rebuild (laneLead 1 -> 4, changing seq % ring mapping): 1:1 blit preserves texels for seq 5 & 6!
			const Graph gLead4 = makeGraph(4, d, true);
			Assert::IsTrue(disp.Configure(gLead4, reg, plan, d, 0, true, &carried56), L"ring-growth Configure with blit carry");
			const size_t ring4 = disp.TexturesOf(kP10GrainSplit)->RingBuffers();
			Assert::IsTrue(ring4 > ring1, L"ring grew on laneLead 1 -> 4");

			// Pinned old handle remains valid (queued in graveyard, not destroyed while use_count > 1).
			Assert::IsTrue(disp.GraveyardBytes() > 0u, L"pinned old texture set stays alive in graveyard");
			const auto pinnedRead = Download<float>(gpu, pinnedOld->Ring(5u % ring1, 0), 4);
			Assert::AreEqual(777.0f, pinnedRead[0], 0.0f, L"pinned keepAlive old texture remains readable without UAF");
			pinnedOld.reset();
			disp.FlushReleases();
			Assert::AreEqual(uint64_t(0), disp.GraveyardBytes(), L"FlushReleases reclaims graveyard once unpinned");

			const auto carried5 = Download<float>(gpu, disp.TexturesOf(kP10GrainSplit)->Ring(5u % ring4, 0), 4);
			const auto carried6 = Download<float>(gpu, disp.TexturesOf(kP10GrainSplit)->Ring(6u % ring4, 0), 4);
			Assert::AreEqual(777.0f, carried5[0], 0.0f, L"seq 5 texels blitted to 5 % newRing");
			Assert::AreEqual(333.0f, carried6[0], 0.0f, L"seq 6 texels blitted to 6 % newRing");

			// 3. Negative control (i): dimension-change rebuild MUST NOT carry/blit old-resolution textures even if carriedSlots is non-null!
			const Dims dResize{ 80, 64 };
			const Graph gResize = makeGraph(4, dResize, true);
			Assert::IsTrue(disp.Configure(gResize, reg, plan, dResize, 0, true, &carried56), L"resize Configure");
			const pl_tex resizedTex = disp.TexturesOf(kP10GrainSplit)->Ring(5u % disp.TexturesOf(kP10GrainSplit)->RingBuffers(), 0);
			Assert::IsNotNull(resizedTex);
			Assert::AreEqual(80, resizedTex->params.w, L"negative control: resize allocated 80x64 texture");
			const auto afterResize = Download<float>(gpu, resizedTex, 4);
			Assert::AreNotEqual(777.0f, afterResize[0], 0.0f, L"negative control: resize must NOT carry 64x64 texels");
			disp.Release();
		}

		// Phase13 Adversarial Red-Team (Rule 4 — Finding [H1]): when a carried ring texture lacks blit capability
		// (PL_FMT_CAP_BLITTABLE == 0 -> blit_src == false), Configure MUST NOT silently succeed with 0 Fallbacks()
		// while leaving a carried slot holding uninitialized 0.0f VRAM!
		// SW-SKEL item 9 (SK-12, audit-skeleton-soak row 12): the failure path is asserted explicitly. The dispatcher has no
		// non-blit copy, so the earlier "copied via fallback" branch could not happen and the test only checked that SOME failure
		// was recorded. Now: Configure returns false, the uncarried list names (P10, seq 9), and Fallbacks() is non-empty.
		// Negative control: the same carry with the texture left blittable succeeds, carries nothing back as uncarried, and slot 9
		// holds the dispatched texels (so the failure above is caused by the missing blit capability, not by the sequence).
		// Test hardening only: no production change; it passes on the base, whose Configure already takes the failure path.
		BEGIN_TEST_METHOD_ATTRIBUTE(NonBlittableCarriedSlotDoesNotSilentlyLeavePublishedSlotUninitialized)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(NonBlittableCarriedSlotDoesNotSilentlyLeavePublishedSlotUninitialized)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			const Dims d{ 64, 64 };
			const Registry reg = VpLaneProducts::TapFormProducts(SkeletonProducts());
			auto makeGraph = [&](uint8_t laneLead) {
				ConsumerDecl c;
				c.id = 1;
				AddConsume(c, kP10GrainSplit);
				GraphSettings gs;
				gs.dims = d;
				gs.queueDepth = 8;
				gs.laneLead = laneLead;
				return BuildGraph(reg, std::vector<ConsumerDecl>{ c }, gs);
			};
			TierPlan plan;
			TierEntry e;
			e.id = kP10GrainSplit;
			e.backend = Backend::GpuCompute;
			e.grant = Grant::Lane;
			plan.entries.push_back(e);
			const Graph gBackTo64Lead1 = makeGraph(1);
			const Graph gBackTo64Lead4 = makeGraph(4);
			const std::vector<std::pair<ProductId, uint64_t>> carried9 = { { kP10GrainSplit, 9u } };

			struct CarryResult
			{
				bool configured = false;
				std::vector<std::pair<ProductId, uint64_t>> uncarried;
				size_t fallbacks = 0;
				std::vector<FallbackCatalog::Decision> fallbackEntries;
				float slot9 = 0.0f;
			};
			// One dispatcher per run: P10 seq 9 dispatched at lead 1, then the lead-4 graph carries seq 9 (ring growth: a blit).
			auto runCarry = [&](bool makeNonBlittable) {
				CarryResult out;
				SkeletonGpuDispatcher disp(gpu, true);
				disp.AddKernel(std::unique_ptr<VpLaneProducts::IProductKernel>(new CopyKernel()));
				Assert::IsTrue(disp.Configure(gBackTo64Lead1, reg, plan, d, 0, true), L"configure 64x64 lead 1");
				const size_t ringBase = disp.TexturesOf(kP10GrainSplit)->RingBuffers();
				const Node* p10Base = gBackTo64Lead1.Find(kP10GrainSplit);
				const uint32_t steps = VpLaneProducts::StepsFor(kP10GrainSplit, d);
				std::vector<uint16_t> codes9(size_t(d.width) * d.height, 812u);
				SourceFrameView v9 = ViewOf(codes9, int(d.width), int(d.height), 9u);
				LaneJobContext j9{};
				j9.node = p10Base;
				j9.seq = 9u;
				j9.ringSlot = uint16_t(9u % ringBase);
				j9.source = &v9;
				for (uint32_t i = 0; i < steps; ++i)
					Assert::IsTrue(disp.Dispatch(j9, i, steps));
				if (makeNonBlittable)
				{
					pl_tex nonBlittableSrc = disp.TexturesOf(kP10GrainSplit)->Ring(9u % ringBase, 0);
					Assert::IsNotNull(nonBlittableSrc);
					const_cast<pl_tex_t*>(nonBlittableSrc)->params.blit_src = false;   // destroyed by the Configure below (old ring)
				}
				out.configured = disp.Configure(gBackTo64Lead4, reg, plan, d, 0, true, &carried9, &out.uncarried);
				out.fallbackEntries = disp.Fallbacks();
				out.fallbacks = out.fallbackEntries.size();
				if (out.configured && disp.TexturesOf(kP10GrainSplit))
				{
					const size_t ringNew = disp.TexturesOf(kP10GrainSplit)->RingBuffers();
					out.slot9 = Download<float>(gpu, disp.TexturesOf(kP10GrainSplit)->Ring(9u % ringNew, 0), 4)[0];
				}
				disp.Release();
				return out;
			};

			const CarryResult control = runCarry(false);
			Assert::IsTrue(control.configured, L"negative control: a blittable carried slot configures");
			Assert::IsTrue(control.uncarried.empty(), L"negative control: nothing uncarried");
			// AUDIT-3-8-R2-A §3 granted waiver: print every fallback entry; control must have no skeleton_gpu entry
			// while allowing a 'skeleton tap ring' entry.
			for (const FallbackCatalog::Decision& fb : control.fallbackEntries)
			{
				Logger::WriteMessage(("NonBlittable control fallback: id=" + fb.id + " engaged=" +
					(fb.engaged ? "1" : "0") + " reason=" + fb.reason + "\n").c_str());
				const bool isSkeletonGpu = fb.id.find("skeleton_gpu") != std::string::npos;
				const bool isTapRing = (fb.id == "skeleton tap ring");
				Assert::IsFalse(isSkeletonGpu,
					(L"negative control: no skeleton_gpu fallback allowed: " +
						std::wstring(fb.id.begin(), fb.id.end())).c_str());
				Assert::IsTrue(!fb.engaged || isTapRing,
					(L"negative control: only 'skeleton tap ring' fallback allowed: " +
						std::wstring(fb.id.begin(), fb.id.end()) + L" " +
						std::wstring(fb.reason.begin(), fb.reason.end())).c_str());
			}
			Assert::AreEqual(812.0f, control.slot9, 0.0f, L"negative control: slot 9 carried by the blit");

			const CarryResult nonBlit = runCarry(true);
			for (const FallbackCatalog::Decision& fb : nonBlit.fallbackEntries)
			{
				Logger::WriteMessage(("NonBlittable test fallback: id=" + fb.id + " engaged=" +
					(fb.engaged ? "1" : "0") + " reason=" + fb.reason + "\n").c_str());
			}
			Assert::IsFalse(nonBlit.configured, L"Rule 4 [H1]: a non-blittable carried slot fails the Configure");
			const std::pair<ProductId, uint64_t> p10Seq9(kP10GrainSplit, 9u);
			const bool namesSeq9 = std::find(nonBlit.uncarried.begin(), nonBlit.uncarried.end(), p10Seq9) != nonBlit.uncarried.end();
			Assert::IsTrue(namesSeq9, L"Rule 4 [H1]: the uncarried list names P10 seq 9");
			Assert::IsTrue(nonBlit.fallbacks > 0u, L"Rule 4 [H1]: the refusal is a visible Fallbacks entry");
		}

		// PROD-5 independent adversarial Red-Team GPU test (Rule 8):
		// One-shot Frame-1 shader warm-up in SkeletonGpuDispatcher::Configure compiles active kernels (ExtendTap,
		// P10 GrainSplit Compact, P11 RegionStats, P12 LightLevel) into pl_cache on Frame 1 WITHOUT a Frame-1 source tap,
		// publishes zero dummy product slots / registries / ComputeOnce entries, retains zero scratch VRAM, does not
		// re-run on unchanged Frame 2 Configure, and yields ZERO new pl_cache objects during real Frame 2/3 DispatchLive
		// (P12 in BOTH ll_mode = 1 fallback AND ll_mode = 0 full mode + ExtendTap + P10 + P11).
		// Negative control (same GPU + fresh cold pl_cache + fresh pl_dispatch, without Configure warm-up): proves
		// ExtendTap, P11, and P12 each genuinely increase pl_cache_objects(cache) by > 0 on a cold cache.
		// Release/reconfigure check: Release() leaves zero GPU leaks and re-configuring on new dims re-runs warm-up.
		BEGIN_TEST_METHOD_ATTRIBUTE(FrameOneShaderWarmUpCompilesIntoCacheAndEliminatesFrameTwoCompiles)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(FrameOneShaderWarmUpCompilesIntoCacheAndEliminatesFrameTwoCompiles)
		{
			struct OwnedPlCache
			{
				pl_cache cache = nullptr;
				OwnedPlCache()
				{
					pl_cache_params params{};
					cache = pl_cache_create(&params);
				}
				~OwnedPlCache() { pl_cache_destroy(&cache); }
				OwnedPlCache(const OwnedPlCache&) = delete;
				OwnedPlCache& operator=(const OwnedPlCache&) = delete;
			};

			struct AttachPlCache
			{
				pl_gpu gpu = nullptr;
				AttachPlCache(pl_gpu g, pl_cache c) : gpu(g) { pl_gpu_set_cache(gpu, c); }
				~AttachPlCache() { if (gpu) pl_gpu_set_cache(gpu, nullptr); }
				AttachPlCache(const AttachPlCache&) = delete;
				AttachPlCache& operator=(const AttachPlCache&) = delete;
			};

			struct ComputeOnceScope
			{
				bool prevEnabled = false;
				ComputeOnceScope()
				{
					prevEnabled = ComputeOnce::Enabled();
					ComputeOnce::Global().Reset();
					ComputeOnce::SetEnabled(true);
				}
				~ComputeOnceScope()
				{
					ComputeOnce::Global().Reset();
					ComputeOnce::SetEnabled(prevEnabled);
				}
				ComputeOnceScope(const ComputeOnceScope&) = delete;
				ComputeOnceScope& operator=(const ComputeOnceScope&) = delete;
			};

			struct GpuRegistryClearGuard
			{
				const void* host = nullptr;
				explicit GpuRegistryClearGuard(const void* h) : host(h)
				{
					VpUnit::CodingEvidence::GpuRegistry::Instance().ClearHost(host);
				}
				~GpuRegistryClearGuard()
				{
					VpUnit::CodingEvidence::GpuRegistry::Instance().ClearHost(host);
				}
			};

			struct ColdStaticStore : VpLaneProducts::IStaticTextures
			{
				pl_gpu gpu = nullptr;
				std::map<std::pair<const void*, int>, pl_tex> textures;
				std::string err;

				explicit ColdStaticStore(pl_gpu g) : gpu(g) {}
				~ColdStaticStore() { Clear(); }

				pl_tex Rgba32f(const void* owner, int slot, int w, int h, const float* rgba, bool replace) override
				{
					err.clear();
					const auto key = std::make_pair(owner, slot);
					auto it = textures.find(key);
					if (it != textures.end() && it->second && !replace)
						return it->second;
					if (it != textures.end() && it->second)
					{
						pl_tex_destroy(gpu, &it->second);
						textures.erase(it);
					}
					pl_tex_params tp{};
					tp.w = w;
					tp.h = h;
					tp.format = PlTexBackend::FindFormat(gpu, TexFormat::RGBA32F);
					tp.sampleable = true;
					tp.initial_data = rgba;
					pl_tex t = tp.format ? pl_tex_create(gpu, &tp) : nullptr;
					if (!t)
					{
						err = "failed to create RGBA32F static texture";
						return nullptr;
					}
					textures[key] = t;
					return t;
				}

				void Forget(const void* owner) override
				{
					for (auto it = textures.begin(); it != textures.end();)
					{
						if (it->first.first == owner)
						{
							if (it->second)
								pl_tex_destroy(gpu, &it->second);
							it = textures.erase(it);
						}
						else
							++it;
					}
				}

				std::string LastError() const override { return err; }

				void Clear()
				{
					for (auto& kv : textures)
						if (kv.second)
							pl_tex_destroy(gpu, &kv.second);
					textures.clear();
				}
			};

			struct TexListGuard
			{
				pl_gpu gpu = nullptr;
				std::vector<pl_tex> items;
				explicit TexListGuard(pl_gpu g) : gpu(g) {}
				~TexListGuard()
				{
					for (pl_tex& t : items)
						if (t)
							pl_tex_destroy(gpu, &t);
				}
				pl_tex AddFormat(TexFormat fmt, int w, int h)
				{
					pl_tex_params tp{};
					tp.w = w;
					tp.h = h;
					tp.format = PlTexBackend::FindFormat(gpu, fmt);
					tp.sampleable = true;
					tp.storable = true;
					Assert::IsNotNull(tp.format, L"texture format unavailable");
					pl_tex t = pl_tex_create(gpu, &tp);
					Assert::IsNotNull(t, L"failed to create texture");
					items.push_back(t);
					return t;
				}
				pl_tex AddRgba32f(int w, int h)
				{
					return AddFormat(TexFormat::RGBA32F, w, h);
				}
				pl_tex AddR16(int w, int h)
				{
					pl_tex_params tp{};
					tp.w = w;
					tp.h = h;
					tp.format = PlTexBackend::FindFormat(gpu, TexFormat::R16);
					tp.sampleable = true;
					tp.storable = true;
					tp.host_writable = true;
					Assert::IsNotNull(tp.format, L"R16 format unavailable");
					pl_tex t = pl_tex_create(gpu, &tp);
					Assert::IsNotNull(t, L"failed to create R16 texture");
					items.push_back(t);
					return t;
				}
			};

			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			Assert::IsNotNull(gpu, L"fixture GPU must be non-null");

			const Dims dims{ 320u, 768u };
			const Dims dims2{ 192u, 768u };
			const Registry reg = VpLaneProducts::TapFormProducts(SkeletonProducts(true));
			ConsumerDecl consumer;
			consumer.id = 1;
			consumer.name = "prod5 warmup red test";
			AddConsume(consumer, kP12LightLevel);

			CardProfile card;
			card.vramBudgetBytes = 8ull << 30;
			card.vramUsageBytes = 1ull << 30;
			card.systemRamFreeBytes = 8ull << 30;
			card.measured = true;

			LaneSettings laneSettings;
			laneSettings.mode = LaneSettings::Mode::On;

			int fakeHost = 0;
			GpuRegistryClearGuard p16Guard(&fakeHost);

			// ---- Protected leg: Frame-1 one-shot warm-up without a Frame-1 source tap -> zero Frame-2/3 compiles ----
			{
				OwnedPlCache warmCache;
				AttachPlCache attachWarm(gpu, warmCache.cache);
				Assert::AreEqual(0, pl_cache_objects(warmCache.cache), L"fresh pl_cache starts empty");

				// TD-06: disp must outlive lane so lane.m_gpuDispatcher never dangles on throw.
				SkeletonGpuDispatcher disp(gpu, true);
				Assert::IsTrue(disp.Valid(), L"dispatcher created on test GPU");
				auto* p10Kernel = new VpLaneProducts::GrainSplitKernel(GrainSplit::Storage::Compact);
				auto* p11Kernel = new VpLaneProducts::RegionStatsKernel();
				auto* p12Kernel = new VpLaneProducts::LightLevelKernel();
				p11Kernel->BindHost(&fakeHost);
				p12Kernel->SetFrameRate(50.0);
				disp.AddKernel(std::unique_ptr<VpLaneProducts::IProductKernel>(p10Kernel));
				disp.AddKernel(std::unique_ptr<VpLaneProducts::IProductKernel>(p11Kernel));
				disp.AddKernel(std::unique_ptr<VpLaneProducts::IProductKernel>(p12Kernel));

				VpIndicator::Indicator ind(1u, 16u);
				uint64_t fakeClockUs = 100000u;
				AnalysisLane lane(&ind, [&fakeClockUs]() { fakeClockUs += 100u; return fakeClockUs; });
				lane.RegisterCpuLiveCompute(kP1HalfLuma,
					[](const Node&, const SourceFrameView* v, const std::array<const uint8_t*, kMaxInputs>&,
						uint8_t* dst, size_t n) {
						return v != nullptr && VpLaneProducts::ComputeHalfLuma(*v, dst, n);
					});
				lane.RegisterCpuLiveCompute(kP4SourceStats,
					[dims](const Node&, const SourceFrameView*, const std::array<const uint8_t*, kMaxInputs>& in,
						uint8_t* dst, size_t n) {
						return in[0] != nullptr && VpLaneProducts::ComputeSourceStats(in[0], dims, dst, n);
					});

				lane.SetGpuDispatcher(&disp);
				lane.SetGpuLiveDeferred(true);
				disp.SetLane(&lane);
				struct UnwireGuard
				{
					AnalysisLane* l;
					SkeletonGpuDispatcher* d;
					pl_gpu g;
					~UnwireGuard()
					{
						l->SetGpuDispatcher(nullptr);
						d->SetLane(nullptr);
						d->Release();
						pl_gpu_finish(g);
					}
				} unwireGuard{ &lane, &disp, gpu };

				GraphSettings gs;
				gs.dims = dims;
				gs.queueDepth = 4;
				gs.laneLead = 1;
				TierInput tier;
				lane.Configure(laneSettings, reg, std::vector<ConsumerDecl>{ consumer }, gs, card, tier, 1u, false);
				const std::shared_ptr<LaneState> st = lane.State();
				Assert::IsTrue(st != nullptr && st->graph.valid, L"lane graph built at 320x768");
				Assert::IsTrue(st->graph.Has(kP10GrainSplit) && st->graph.Has(kP11RegionBlockStats) && st->graph.Has(kP12LightLevel),
					L"graph contains P10, P11, and P12");

				// Precondition: Frame 1 has NO source tap delivered (SourceOf(1) == false).
				SourceFrameView probe{};
				Assert::IsFalse(lane.SourceOf(1u, &probe), L"precondition: Frame 1 source tap is absent");

				ComputeOnceScope computeOnceScope;
				const int cacheBeforeF1 = pl_cache_objects(warmCache.cache);
				Assert::AreEqual(0, cacheBeforeF1, L"precondition: pl_cache empty before Frame-1 Configure");

				// (a) Frame-1 Configure runs one-shot warm-up cleanly with zero errors.
				{
					const bool cfgOk = disp.Configure(st->graph, reg, st->plan, dims);
					std::string why = disp.LastError() + " | " + disp.WarmUpError();
					Assert::IsTrue(cfgOk, (L"Frame-1 Configure must succeed: " + std::wstring(why.begin(), why.end())).c_str());
				}
				pl_gpu_finish(gpu);
				Assert::AreEqual(uint64_t(1), disp.Stats().warmupRuns, L"Frame-1 Configure runs warm-up exactly once");
				Assert::AreEqual(uint64_t(0), disp.Stats().warmupFailures, L"zero warm-up failures on Frame 1");
				Assert::IsTrue(disp.WarmUpError().empty(), L"WarmUpError empty on clean Frame-1 warm-up");
				Assert::IsTrue(disp.LastError().empty(), L"LastError empty on clean Frame-1 warm-up");

				// (b) pl_cache_objects(cache) genuinely increased on Frame 1 (> 0).
				const int cacheAfterF1 = pl_cache_objects(warmCache.cache);
				const uint64_t sigAfterF1 = pl_cache_signature(warmCache.cache);
				Assert::IsTrue(cacheAfterF1 > cacheBeforeF1,
					L"Frame-1 warm-up must compile active shaders into pl_cache (objects > 0)");

				// (c) Zero dummy product slots published, zero history/registry/counter corruption, zero retained scratch VRAM.
				Assert::IsTrue(lane.ReadOf(kP10GrainSplit, 1u).state == AnalysisLane::ProductRead::None,
					L"no dummy P10 slot published on Frame 1 warm-up");
				Assert::IsTrue(lane.ReadOf(kP11RegionBlockStats, 1u).state == AnalysisLane::ProductRead::None,
					L"no dummy P11 slot published on Frame 1 warm-up");
				Assert::IsTrue(lane.ReadOf(kP12LightLevel, 1u).state == AnalysisLane::ProductRead::None,
					L"no dummy P12 slot published on Frame 1 warm-up");
				Assert::AreEqual(uint64_t(0), disp.Stats().extends, L"warm-up must not bump extends counter");
				Assert::AreEqual(uint64_t(0), disp.Stats().liveFills, L"warm-up must not bump liveFills counter");
				Assert::AreEqual(uint64_t(0), disp.Stats().laneChunks, L"warm-up must not bump laneChunks counter");
				Assert::AreEqual(uint64_t(0), disp.Stats().tapBands, L"warm-up must not bump tapBands counter");
				Assert::AreEqual(uint64_t(0), disp.Stats().failures, L"warm-up must leave failures == 0");
				Assert::IsNull(disp.TapOf(1u, false), L"warm-up must not populate tap ring");
				Assert::IsNull(disp.TapOf(1u, true), L"warm-up must not populate extended tap ring");
				Assert::IsTrue(ComputeOnce::Global().Rows().empty() && ComputeOnce::Global().Gaps().empty(),
					L"warm-up must not pollute ComputeOnce counters");
				Assert::AreEqual(uint64_t(0), p10Kernel->LastFrame(false).seq, L"warm-up must not stamp P10 lane frame");
				Assert::AreEqual(uint64_t(0), p10Kernel->LastFrame(true).seq, L"warm-up must not stamp P10 live frame");
				{
					VpUnit::CodingEvidence::GpuBlockOutput p16Out{};
					Assert::IsFalse(p11Kernel->LastP16Output(&p16Out), L"warm-up must not publish P16 kernel state");
					Assert::IsFalse(VpUnit::CodingEvidence::GpuRegistry::Instance().Find(&fakeHost, 1u, 0u, &p16Out),
						L"warm-up must not publish into CodingEvidence::GpuRegistry");
				}
				Assert::IsTrue(disp.HoldsVideoMemory(), L"dispatcher holds declared product textures after Configure");
				Assert::AreEqual(uint64_t(0), disp.GraveyardBytes(), L"zero graveyard bytes after Frame-1 Configure");
				Assert::AreEqual(uint64_t(0), disp.ActualPrivateBytes(dims),
					L"zero private working / tap / scratch VRAM retained after Frame-1 warm-up");
				uint64_t expectedDeclaredBytes = 0;
				for (ProductId id : { kP10GrainSplit, kP11RegionBlockStats, kP12LightLevel })
				{
					const Node* n = st->graph.Find(id);
					Assert::IsNotNull(n);
					const VpLaneProducts::IProductKernel* k = disp.KernelOf(id);
					Assert::IsNotNull(k);
					const bool laned = st->plan.Laned(id) && n->backend != Backend::RenderOnly;
					const uint64_t buffers = (laned ? uint64_t(n->ring) : 0u) + uint64_t(n->livePool);
					expectedDeclaredBytes += buffers * k->Layout(dims).BytesPerBuffer(dims);
				}
				Assert::AreEqual(expectedDeclaredBytes, disp.AllocatedBytes(),
					L"AllocatedBytes must match declared product textures with zero retained scratch VRAM");

				// (d) Frame-2 Configure with identical (gpu, dims, plan) does NOT re-run warm-up and adds 0 pl_cache objects.
				Assert::IsTrue(disp.Configure(st->graph, reg, st->plan, dims), L"unchanged Frame-2 Configure succeeds");
				pl_gpu_finish(gpu);
				Assert::AreEqual(uint64_t(1), disp.Stats().warmupRuns, L"unchanged Frame-2 Configure must not re-run warm-up");
				Assert::AreEqual(uint64_t(0), disp.Stats().warmupFailures);
				Assert::AreEqual(cacheAfterF1, pl_cache_objects(warmCache.cache),
					L"unchanged Frame-2 Configure must add 0 objects to pl_cache");
				Assert::AreEqual(sigAfterF1, pl_cache_signature(warmCache.cache),
					L"unchanged Frame-2 Configure must leave pl_cache signature unchanged");

				// (e1) Frame-2 DispatchLive: P12 in ll_mode = 1 (frame-level fallback, P11 missing) adds ZERO objects to pl_cache.
				const Node* n12 = st->graph.Find(kP12LightLevel);
				Assert::IsNotNull(n12);
				Assert::IsTrue(disp.DispatchLive(*n12, 2u, 0, Header(), 0xFFFFFFFFu),
					L"Frame-2 P12 DispatchLive (ll_mode = 1 fallback) succeeds");
				pl_gpu_finish(gpu);
				Assert::IsFalse(p12Kernel->LastFull(),
					L"precondition: Frame-2 P12 fallback path genuinely executed ll_mode = 1");
				Assert::AreEqual(cacheAfterF1, pl_cache_objects(warmCache.cache),
					L"Frame-2 P12 ll_mode=1 DispatchLive must add 0 objects to pl_cache");
				Assert::AreEqual(sigAfterF1, pl_cache_signature(warmCache.cache),
					L"Frame-2 P12 ll_mode=1 DispatchLive must leave pl_cache signature unchanged");

				// (e2) Frame-2 real source tap -> ExtendTap + P10 + P11 + P12 in ll_mode = 0 (full per-block mode): ZERO new pl_cache objects!
				const std::vector<uint16_t> codes2 = Codes(int(dims.width), int(dims.height), 2026u);
				const SourceFrameView view2 = ViewOf(codes2, int(dims.width), int(dims.height), 2u);
				lane.OnSourceFrame(view2);
				lane.OnRenderStart(2u, 0u);
				const AnalysisLane::DeferredReport rep2 = lane.RunDeferredLive(2u);
				pl_gpu_finish(gpu);
				Assert::AreEqual(uint64_t(3), rep2.run, L"Frame-2 RunDeferredLive ran P10, P11, and P12");
				Assert::AreEqual(uint64_t(0), rep2.failed, L"Frame-2 RunDeferredLive had 0 failures");
				Assert::AreEqual(uint64_t(0), rep2.stale, L"Frame-2 RunDeferredLive had 0 stale entries");
				Assert::AreEqual(uint64_t(1), disp.Stats().extends, L"Frame-2 ran ExtendTap once");
				Assert::AreEqual(uint64_t(4), disp.Stats().liveFills, L"Frame-2 ran fallback P12 + P10/P11/P12 live fills");
				Assert::IsTrue(p11Kernel->BandsUsed(), L"Frame-2 P11 ran with real P10 bands");
				Assert::IsTrue(p12Kernel->LastFull(),
					L"precondition: Frame-2 P12 genuinely executed ll_mode = 0 full per-block mode");
				Assert::AreEqual(cacheAfterF1, pl_cache_objects(warmCache.cache),
					L"Frame-2 ExtendTap + P10 + P11 + P12(ll_mode=0) must add 0 objects to pl_cache");
				Assert::AreEqual(sigAfterF1, pl_cache_signature(warmCache.cache),
					L"Frame-2 ExtendTap + P10 + P11 + P12(ll_mode=0) must leave pl_cache signature unchanged");

				// (e3) Frame-3 steady-state P12 (ll_mode = 0, ll_reset = 0 temporal one-pole): ZERO new pl_cache objects!
				const std::vector<uint16_t> codes3 = Codes(int(dims.width), int(dims.height), 3037u);
				const SourceFrameView view3 = ViewOf(codes3, int(dims.width), int(dims.height), 3u);
				lane.OnSourceFrame(view3);
				lane.OnRenderStart(3u, 0u);
				const AnalysisLane::DeferredReport rep3 = lane.RunDeferredLive(3u);
				pl_gpu_finish(gpu);
				Assert::AreEqual(uint64_t(3), rep3.run, L"Frame-3 RunDeferredLive ran P10, P11, and P12");
				Assert::AreEqual(uint64_t(0), rep3.failed);
				Assert::IsTrue(p12Kernel->LastFull() && p12Kernel->LastUsedPrev(),
					L"Frame-3 P12 genuinely executed ll_mode = 0 with ll_reset = 0 (previous frame used)");
				Assert::AreEqual(cacheAfterF1, pl_cache_objects(warmCache.cache),
					L"Frame-3 steady-state DispatchLive must add 0 objects to pl_cache");
				Assert::AreEqual(sigAfterF1, pl_cache_signature(warmCache.cache),
					L"Frame-3 steady-state DispatchLive must leave pl_cache signature unchanged");

				// ---- Release / Reconfigure check on new dims ----
				disp.Release();
				Assert::IsFalse(disp.HoldsVideoMemory(), L"Release() leaves zero GPU memory held");
				Assert::AreEqual(uint64_t(0), disp.AllocatedBytes(), L"Release() leaves AllocatedBytes == 0");
				Assert::AreEqual(uint64_t(0), disp.GraveyardBytes(), L"Release() leaves GraveyardBytes == 0");
				Assert::AreEqual(uint64_t(0), disp.ActualPrivateBytes(dims), L"Release() leaves ActualPrivateBytes == 0");
				Assert::AreEqual(size_t(0), disp.PendingReleases(), L"Release() leaves PendingReleases == 0");
				Assert::IsTrue(disp.WarmUpError().empty(), L"Release() clears WarmUpError");

				// Reconfigure on new dimensions (192x768) with a fresh pl_cache: warm-up runs cleanly again (warmupRuns == 2).
				{
					OwnedPlCache reconfigCache;
					AttachPlCache attachReconfig(gpu, reconfigCache.cache);
					Assert::AreEqual(0, pl_cache_objects(reconfigCache.cache));
					GraphSettings gs2 = gs;
					gs2.dims = dims2;
					lane.Configure(laneSettings, reg, std::vector<ConsumerDecl>{ consumer }, gs2, card, tier, 10u, false);
					const std::shared_ptr<LaneState> st2 = lane.State();
					Assert::IsTrue(st2 != nullptr && st2->graph.valid, L"lane graph rebuilt at 192x768");
					Assert::IsTrue(disp.Configure(st2->graph, reg, st2->plan, dims2),
						L"re-Configure after Release() at new dims succeeds");
					pl_gpu_finish(gpu);
					Assert::AreEqual(uint64_t(2), disp.Stats().warmupRuns,
						L"re-Configure after Release() re-runs warm-up (warmupRuns increments to 2)");
					Assert::AreEqual(uint64_t(0), disp.Stats().warmupFailures,
						L"re-Configure warm-up succeeds with 0 failures");
					Assert::IsTrue(disp.WarmUpError().empty());
					Assert::IsTrue(pl_cache_objects(reconfigCache.cache) > 0,
						L"re-Configure on new dims compiles shaders into fresh pl_cache");

					disp.SetLane(nullptr);
					lane.SetGpuDispatcher(nullptr);
					disp.Release();
					Assert::IsFalse(disp.HoldsVideoMemory(), L"final Release() leaves zero GPU memory held");
					Assert::AreEqual(uint64_t(0), disp.AllocatedBytes());
					Assert::AreEqual(uint64_t(0), disp.GraveyardBytes());
					Assert::AreEqual(uint64_t(0), disp.ActualPrivateBytes(dims2));
				}
			}

			// ---- Negative control (EXACT SAME GPU + fresh cold pl_cache + fresh pl_dispatch, WITHOUT Configure warm-up) ----
			// Proves that invoking ExtendTap, P10 GrainSplitKernel (Compact), P11 RegionStatsKernel, and P12 LightLevelKernel
			// directly on a cold pl_cache each increase pl_cache_objects(cache) by > 0 (1:1 non-vacuous coverage).
			{
				OwnedPlCache coldCache;
				AttachPlCache attachCold(gpu, coldCache.cache);
				Assert::AreEqual(0, pl_cache_objects(coldCache.cache), L"cold negative-control pl_cache starts at 0");

				pl_dispatch coldDisp = pl_dispatch_create(gpu->log, gpu);
				Assert::IsNotNull(coldDisp, L"cold pl_dispatch created");
				struct DispatchGuard
				{
					pl_dispatch* d = nullptr;
					~DispatchGuard() { if (d && *d) pl_dispatch_destroy(d); }
				} dispGuard{ &coldDisp };

				ColdStaticStore coldStore(gpu);
				VpLaneProducts::GrainSplitKernel coldP10(GrainSplit::Storage::Compact);
				VpLaneProducts::RegionStatsKernel coldP11;
				VpLaneProducts::LightLevelKernel coldP12;
				coldP11.SetStaticTextures(&coldStore);
				coldP11.SetOptionalOutputDemand(false);
				coldP12.SetStaticTextures(&coldStore);
				coldP12.SetFrameRate(50.0);
				struct ColdKernelGuard
				{
					pl_gpu g = nullptr;
					VpLaneProducts::GrainSplitKernel* p10 = nullptr;
					VpLaneProducts::RegionStatsKernel* p11 = nullptr;
					VpLaneProducts::LightLevelKernel* p12 = nullptr;
					~ColdKernelGuard()
					{
						if (p12) p12->Release(g);
						if (p11) p11->Release(g);
						if (p10) p10->Release(g);
					}
				} kernelGuard{ gpu, &coldP10, &coldP11, &coldP12 };

				Assert::IsTrue(coldP10.Prepare(gpu, coldDisp, dims), L"cold P10 Prepare succeeds");
				Assert::IsTrue(coldP11.Prepare(gpu, coldDisp, dims), L"cold P11 Prepare succeeds");
				Assert::IsTrue(coldP12.Prepare(gpu, coldDisp, dims), L"cold P12 Prepare succeeds");
				Assert::AreEqual(0, pl_cache_objects(coldCache.cache),
					L"negative control precondition: Prepare alone compiles 0 shaders");

				const int B = RegionEvidence::BlockSizeFor(int(dims.height));
				const RegionEvidence::Grid grid = RegionEvidence::MakeGrid(int(dims.width), int(dims.height), B);
				TexListGuard texGuard(gpu);
				pl_tex coldTap = texGuard.AddR16(int(dims.width), int(dims.height));
				pl_tex coldExt = texGuard.AddR16(int(dims.width), int(dims.height));
				std::vector<uint16_t> coldCodes = Codes(int(dims.width), int(dims.height), 9091u);
				std::vector<uint16_t> scratch;
				Assert::IsTrue(VpLaneProducts::UploadTapRows(gpu, coldTap,
					ViewOf(coldCodes, int(dims.width), int(dims.height), 1u), 0u, dims.height, scratch));

				RegionEvidence::Rect fullPic{ 0, 0, int(dims.width), int(dims.height) };
				Assert::IsTrue(VpLaneProducts::ExtendTap(coldDisp, coldTap, coldExt, fullPic, nullptr),
					L"negative control: cold ExtendTap succeeds");
				pl_gpu_finish(gpu);
				const int afterColdExtend = pl_cache_objects(coldCache.cache);
				Assert::IsTrue(afterColdExtend > 0,
					L"negative control: cold ExtendTap without warm-up must add > 0 objects to pl_cache");

				const ProductTexLayout p10Layout = coldP10.Layout(dims);
				VpLaneProducts::KernelContext c10;
				c10.gpu = gpu;
				c10.dispatch = coldDisp;
				c10.id = kP10GrainSplit;
				c10.seq = 1u;
				c10.dims = dims;
				c10.live = true;
				c10.tap = coldTap;
				c10.extended = coldExt;
				c10.picture = fullPic;
				c10.outCount = p10Layout.terms.size();
				for (size_t i = 0; i < p10Layout.terms.size(); ++i)
				{
					const TexTerm& term = p10Layout.terms[i];
					const uint32_t tw = term.absW ? term.absW : ((dims.width + (1u << term.shift) - 1u) >> term.shift);
					const uint32_t th = term.absH ? term.absH : ((dims.height + (1u << term.shift) - 1u) >> term.shift);
					c10.out[i] = texGuard.AddFormat(term.fmt, int(tw), int(th));
				}
				const uint32_t p10Steps = coldP10.Steps(dims);
				for (uint32_t s = 0; s < p10Steps; ++s)
					Assert::IsTrue(coldP10.Step(c10, s), L"negative control: cold P10 Step succeeds");
				pl_gpu_finish(gpu);
				const int afterColdP10 = pl_cache_objects(coldCache.cache);
				Assert::IsTrue(afterColdP10 > afterColdExtend,
					L"negative control: cold P10 without warm-up must add > 0 objects to pl_cache");

				VpLaneProducts::KernelContext c11;
				c11.gpu = gpu;
				c11.dispatch = coldDisp;
				c11.id = kP11RegionBlockStats;
				c11.seq = 1u;
				c11.dims = dims;
				c11.live = true;
				c11.tap = coldTap;
				c11.extended = coldExt;
				c11.picture = fullPic;
				c11.outCount = 6u;
				for (size_t i = 0; i < 6u; ++i)
					c11.out[i] = texGuard.AddRgba32f(grid.gw, grid.gh);
				Assert::IsTrue(coldP11.Step(c11, 0u), L"negative control: cold P11 Step succeeds");
				pl_gpu_finish(gpu);
				const int afterColdP11 = pl_cache_objects(coldCache.cache);
				Assert::IsTrue(afterColdP11 > afterColdP10,
					L"negative control: cold P11 without warm-up must add > 0 objects to pl_cache");

				VpLaneProducts::KernelContext c12;
				c12.gpu = gpu;
				c12.dispatch = coldDisp;
				c12.id = kP12LightLevel;
				c12.seq = 1u;
				c12.dims = dims;
				c12.live = true;
				c12.picture = fullPic;
				c12.outCount = 1u;
				c12.out[0] = texGuard.AddRgba32f(grid.gw, grid.gh);
				Assert::IsTrue(coldP12.Step(c12, 0u), L"negative control: cold P12 Step succeeds");
				pl_gpu_finish(gpu);
				const int afterColdP12 = pl_cache_objects(coldCache.cache);
				Assert::IsTrue(afterColdP12 > afterColdP11,
					L"negative control: cold P12 without warm-up must add > 0 objects to pl_cache");
			}
		}

		// PROD-5 adversarial Red-Team edge case: flipping P11 fused P16 demand (false -> true) on the SAME dims
		// changes ComputeWarmUpKey and re-runs one-shot warm-up for the fused 8-UAV P11+P16 shader so Frame-2
		// fused DispatchLive adds 0 new objects to pl_cache (vs > 0 on a cold cache without warm-up).
		BEGIN_TEST_METHOD_ATTRIBUTE(FusedP11P16WarmUpReRunsWhenCodingEvidenceDemandEnables)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(FusedP11P16WarmUpReRunsWhenCodingEvidenceDemandEnables)
		{
			struct OwnedPlCache
			{
				pl_cache cache = nullptr;
				OwnedPlCache()
				{
					pl_cache_params params{};
					cache = pl_cache_create(&params);
				}
				~OwnedPlCache() { pl_cache_destroy(&cache); }
			};

			struct AttachPlCache
			{
				pl_gpu gpu = nullptr;
				AttachPlCache(pl_gpu g, pl_cache c) : gpu(g) { pl_gpu_set_cache(gpu, c); }
				~AttachPlCache() { if (gpu) pl_gpu_set_cache(gpu, nullptr); }
			};

			struct GpuRegistryClearGuard
			{
				const void* host = nullptr;
				explicit GpuRegistryClearGuard(const void* h) : host(h)
				{
					VpUnit::CodingEvidence::GpuRegistry::Instance().ClearHost(host);
				}
				~GpuRegistryClearGuard()
				{
					VpUnit::CodingEvidence::GpuRegistry::Instance().ClearHost(host);
				}
			};

			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			const Dims dims{ 320u, 768u };
			const Registry reg = VpLaneProducts::TapFormProducts(SkeletonProducts(true));

			auto makeGraph = [&](bool withCodingEvidenceConsumer) {
				ConsumerDecl c;
				c.id = 1;
				AddConsume(c, kP11RegionBlockStats);
				if (withCodingEvidenceConsumer)
					AddConsume(c, kTdMaps);
				GraphSettings gs;
				gs.dims = dims;
				gs.queueDepth = 4;
				gs.laneLead = 1;
				return BuildGraph(reg, std::vector<ConsumerDecl>{ c }, gs);
			};

			auto makePlan = [&](bool withCodingEvidence) {
				TierPlan p;
				TierEntry e11;
				e11.id = kP11RegionBlockStats;
				e11.backend = Backend::GpuCompute;
				e11.grant = Grant::InRender;
				p.entries.push_back(e11);
				if (withCodingEvidence)
				{
					TierEntry e16;
					e16.id = kCodingEvidence;
					e16.backend = Backend::GpuCompute;
					e16.grant = Grant::InRender;
					p.entries.push_back(e16);
				}
				return p;
			};

			int fakeHost = 0;
			GpuRegistryClearGuard p16Guard(&fakeHost);

			// Protected leg: pure P11 warm-up -> enable kCodingEvidence demand on same dims -> warm-up re-runs for fused P11+P16
			// -> Frame-2 fused DispatchLive adds 0 new objects to pl_cache.
			{
				OwnedPlCache cache;
				AttachPlCache attach(gpu, cache.cache);

				SkeletonGpuDispatcher disp(gpu, true);
				auto* p11Kernel = new VpLaneProducts::RegionStatsKernel();
				p11Kernel->BindHost(&fakeHost);
				disp.AddKernel(std::unique_ptr<VpLaneProducts::IProductKernel>(p11Kernel));

				const Graph gPure = makeGraph(false);
				const TierPlan pPure = makePlan(false);
				Assert::IsTrue(gPure.valid, L"precondition: pure P11 graph is valid");
				Assert::IsFalse(SkeletonGpuDispatcher::GpuCodingEvidenceDemand(gPure, pPure),
					L"precondition: pure P11 graph has no coding evidence demand");
				Assert::IsTrue(disp.Configure(gPure, reg, pPure, dims), L"pure P11 Configure succeeds");
				pl_gpu_finish(gpu);
				Assert::AreEqual(uint64_t(1), disp.Stats().warmupRuns);
				Assert::AreEqual(uint64_t(0), disp.Stats().warmupFailures);
				const int objsAfterPure = pl_cache_objects(cache.cache);
				Assert::IsTrue(objsAfterPure > 0, L"pure P11 warm-up populated pl_cache");

				const Graph gFused = makeGraph(true);
				const TierPlan pFused = makePlan(true);
				Assert::IsTrue(gFused.valid, L"precondition: fused P11+P16 graph is valid");
				Assert::IsTrue(SkeletonGpuDispatcher::GpuCodingEvidenceDemand(gFused, pFused),
					L"precondition: kTdMaps consumer enables fused P11+P16 coding evidence demand");
				Assert::IsFalse(SkeletonGpuDispatcher::GpuQualityPatternSummaryDemand(gFused, pFused),
					L"precondition: kTdMaps graph does not request CPU summary readback");
				Assert::IsTrue(disp.Configure(gFused, reg, pFused, dims), L"fused P11+P16 Configure succeeds");
				pl_gpu_finish(gpu);
				Assert::AreEqual(uint64_t(2), disp.Stats().warmupRuns,
					L"enabling fused P11+P16 demand on same dims must re-run warm-up");
				Assert::AreEqual(uint64_t(0), disp.Stats().warmupFailures);
				Assert::IsTrue(disp.WarmUpError().empty());
				const int objsAfterFusedWarm = pl_cache_objects(cache.cache);
				const uint64_t sigAfterFusedWarm = pl_cache_signature(cache.cache);
				Assert::IsTrue(objsAfterFusedWarm > objsAfterPure,
					L"fused P11+P16 warm-up must compile the 8-UAV fused shader into pl_cache");

				// Zero dummy P16 output published by warm-up.
				VpUnit::CodingEvidence::GpuBlockOutput p16Out{};
				Assert::IsFalse(p11Kernel->LastP16Output(&p16Out), L"fused warm-up must not publish LastP16Output");
				Assert::AreEqual(uint64_t(0), disp.ActualPrivateBytes(dims),
					L"fused warm-up must not retain P16 pool or scratch VRAM");

				// Frame-2 real fused P11+P16 DispatchLive adds ZERO objects to pl_cache.
				const std::vector<uint16_t> codes2 = Codes(int(dims.width), int(dims.height), 5151u);
				disp.SetLiveSourceForTesting([&codes2, dims](uint64_t seq, SourceFrameView* out) {
					*out = ViewOf(codes2, int(dims.width), int(dims.height), seq);
					return true;
				});
				const Node* n11 = gFused.Find(kP11RegionBlockStats);
				Assert::IsNotNull(n11);
				Assert::IsTrue(disp.DispatchLive(*n11, 2u, 0, Header(), 0u), L"Frame-2 fused P11+P16 DispatchLive succeeds");
				pl_gpu_finish(gpu);
				Assert::IsTrue(p11Kernel->LastP16Output(&p16Out) && p16Out.seq == 2u,
					L"precondition: Frame-2 fused P11+P16 genuinely produced P16 output");
				Assert::AreEqual(objsAfterFusedWarm, pl_cache_objects(cache.cache),
					L"Frame-2 fused P11+P16 DispatchLive must add 0 objects to pl_cache");
				Assert::AreEqual(sigAfterFusedWarm, pl_cache_signature(cache.cache),
					L"Frame-2 fused P11+P16 DispatchLive must leave pl_cache signature unchanged");

				disp.Release();
				Assert::IsFalse(disp.HoldsVideoMemory());
				Assert::AreEqual(uint64_t(0), disp.AllocatedBytes());
				Assert::AreEqual(uint64_t(0), disp.ActualPrivateBytes(dims));
			}

			// Negative control: running fused P11+P16 on a fresh cold pl_cache + fresh pl_dispatch (no Configure warm-up)
			// increases pl_cache_objects(cache) by > 0.
			{
				OwnedPlCache coldCache;
				AttachPlCache attachCold(gpu, coldCache.cache);
				pl_dispatch coldDisp = pl_dispatch_create(gpu->log, gpu);
				Assert::IsNotNull(coldDisp);
				struct DispatchGuard
				{
					pl_dispatch* d = nullptr;
					~DispatchGuard() { if (d && *d) pl_dispatch_destroy(d); }
				} dispGuard{ &coldDisp };

				struct ColdDummyStore : VpLaneProducts::IStaticTextures
				{
					pl_gpu g = nullptr;
					pl_tex dummy = nullptr;
					explicit ColdDummyStore(pl_gpu gpuIn) : g(gpuIn) {}
					~ColdDummyStore() { if (dummy) pl_tex_destroy(g, &dummy); }
					pl_tex Rgba32f(const void*, int, int w, int h, const float* rgba, bool) override
					{
						if (dummy) return dummy;
						pl_tex_params tp{};
						tp.w = w; tp.h = h;
						tp.format = PlTexBackend::FindFormat(g, TexFormat::RGBA32F);
						tp.sampleable = true;
						tp.initial_data = rgba;
						dummy = tp.format ? pl_tex_create(g, &tp) : nullptr;
						return dummy;
					}
					void Forget(const void*) override { if (dummy) pl_tex_destroy(g, &dummy); }
					std::string LastError() const override { return std::string(); }
				} coldStore(gpu);

				VpLaneProducts::RegionStatsKernel coldP11;
				coldP11.SetStaticTextures(&coldStore);
				coldP11.SetOptionalOutputDemand(true);
				struct ColdP11Guard
				{
					pl_gpu g = nullptr;
					VpLaneProducts::RegionStatsKernel* k = nullptr;
					~ColdP11Guard() { if (k) k->Release(g); }
				} p11Guard{ gpu, &coldP11 };
				Assert::IsTrue(coldP11.Prepare(gpu, coldDisp, dims));
				Assert::AreEqual(0, pl_cache_objects(coldCache.cache));

				const int B = RegionEvidence::BlockSizeFor(int(dims.height));
				const RegionEvidence::Grid grid = RegionEvidence::MakeGrid(int(dims.width), int(dims.height), B);
				struct ColdTexGuard
				{
					pl_gpu g = nullptr;
					pl_tex ext = nullptr;
					pl_tex outs[6] = {};
					~ColdTexGuard()
					{
						for (pl_tex& t : outs)
							if (t) pl_tex_destroy(g, &t);
						if (ext) pl_tex_destroy(g, &ext);
					}
				} coldTex{ gpu };
				pl_tex_params r16p{};
				r16p.w = int(dims.width); r16p.h = int(dims.height);
				r16p.format = PlTexBackend::FindFormat(gpu, TexFormat::R16);
				r16p.sampleable = true; r16p.storable = true;
				coldTex.ext = pl_tex_create(gpu, &r16p);
				Assert::IsNotNull(coldTex.ext);
				for (int i = 0; i < 6; ++i)
				{
					pl_tex_params fp{};
					fp.w = grid.gw; fp.h = grid.gh;
					fp.format = PlTexBackend::FindFormat(gpu, TexFormat::RGBA32F);
					fp.sampleable = true; fp.storable = true;
					coldTex.outs[i] = pl_tex_create(gpu, &fp);
					Assert::IsNotNull(coldTex.outs[i]);
				}
				VpLaneProducts::KernelContext c11;
				c11.gpu = gpu;
				c11.dispatch = coldDisp;
				c11.id = kP11RegionBlockStats;
				c11.seq = 1u;
				c11.dims = dims;
				c11.live = true;
				c11.tap = coldTex.ext;
				c11.extended = coldTex.ext;
				c11.picture = RegionEvidence::Rect{ 0, 0, int(dims.width), int(dims.height) };
				c11.outCount = 6u;
				for (size_t i = 0; i < 6u; ++i)
					c11.out[i] = coldTex.outs[i];
				const bool coldOk = coldP11.Step(c11, 0u);
				pl_gpu_finish(gpu);
				const int coldObjs = pl_cache_objects(coldCache.cache);
				Assert::IsTrue(coldOk, L"negative control: cold fused P11+P16 Step succeeds");
				Assert::IsTrue(coldObjs > 0,
					L"negative control: cold fused P11+P16 without warm-up must add > 0 objects to pl_cache");
			}
		}

		// TEST-06 / P1-08: End-to-end WARP test through real SkeletonModule + SourcePlanesModule + SourceRing
		// (analysis_lane=on, skeleton_gpu_gap=after_render, lane_tap_source=auto) with ZERO manual SetGpuBudget or SetWindow overrides.
		BEGIN_TEST_METHOD_ATTRIBUTE(EndToEndSkeletonModuleAndSourcePlanesBootstrapQueuedP13WithoutManualOverrides)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(EndToEndSkeletonModuleAndSourcePlanesBootstrapQueuedP13WithoutManualOverrides)
		{
			namespace RE = ::RendererExtension;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"D3D11 WARP fixture must initialize");
			pl_gpu gpu = fixture.Gpu();
			Assert::IsNotNull(gpu, L"WARP pl_gpu must be valid");

			constexpr int kW = 128, kH = 64;
			std::vector<uint16_t> luma(size_t(kW) * kH, uint16_t(512u << 6));

			// TD-27: Real WARP R16 planes (seq 1..4) and real EarlyUpload slots for queued P13.
			std::vector<ScopedPlTex> renderPlanes;
			renderPlanes.reserve(4);
			for (int i = 0; i < 4; ++i)
			{
				ScopedPlTex tex(gpu, ReadableR16(gpu, kW, kH));
				pl_tex_transfer_params up{};
				up.tex = tex.tex;
				up.ptr = luma.data();
				Assert::IsTrue(pl_tex_upload(gpu, &up), L"TD-27: upload R16 plane");
				renderPlanes.push_back(std::move(tex));
			}
			EarlyUpload early;
			Assert::IsTrue(early.Open(fixture.Device(), gpu, 4), L"TD-27: EarlyUpload::Open must succeed");

			char dir[MAX_PATH] = {};
			GetTempPathA(MAX_PATH, dir);
			const std::string cfgPath = std::string(dir) + "vp-skeleton-warp-test06-" + std::to_string(GetCurrentProcessId()) + ".cfg";
			auto writeCfg = [&](const char* tapSource) {
				std::ofstream out(cfgPath, std::ios::binary | std::ios::trunc);
				out << "[vpv.skeleton]\nanalysis_lane=on\nskeleton_gpu_gap=after_render\nlane_tap_source=" << tapSource << "\n";
			};
			writeCfg("auto");
			struct TempFileGuard { std::string path; ~TempFileGuard() { std::remove(path.c_str()); } } cfgGuard{ cfgPath };

			struct WarpHost
			{
				VpResync::Shadow resync;
				VpResync::Drive resyncDrive;
				Vpv::Resync::HostBinding binding{ this, resync, resyncDrive };
			} hostObj;
			const void* host = &hostObj;
			const int consumerOwner = 0;

			uint64_t tickUs = 100000u;
			Vpv::Skeleton::SkeletonModule sk(
				[cfgPath](ConfigFile& c) { return c.Load(cfgPath, ConfigFile::ReadPolicy::Fresh); },
				[&tickUs]() { tickUs += 1000u; return tickUs; });
			sk.SetWorkerThreadsForTesting(false);
			Vpv::Resync::ResyncExtension resync;
			Vpv::Capture::SourcePlanesModule planes;

			CardProfile card;
			card.vramBudgetBytes = 4ull << 30;
			card.vramUsageBytes = 0u;
			sk.SetCardForTesting(card);

			Vpv::Skeleton::SkeletonModule::QueueShape q;
			q.renderAhead = 2;
			q.laneLead = 2;
			q.lookAheadWalk = 2;
			q.wired = uint8_t(Vpv::Skeleton::SkeletonModule::QueueShape::kRenderAhead
				| Vpv::Skeleton::SkeletonModule::QueueShape::kLaneLead
				| Vpv::Skeleton::SkeletonModule::QueueShape::kLookAhead);
			sk.SetQueueForTesting(host, q);

			auto ring = std::make_shared<Vpv::Capture::SourceRing>();
			ring->SetWanted(true);
			Assert::IsTrue(VpSkeleton::SourceRingFeeds::Register(host, ring));

			struct CleanupGuard
			{
				Vpv::Skeleton::SkeletonModule* sk;
				Vpv::Resync::ResyncExtension* resync;
				Vpv::Capture::SourcePlanesModule* planes;
				EarlyUpload* early;
				std::shared_ptr<Vpv::Capture::SourceRing> ring;
				const void* host;
				const void* owner;
				~CleanupGuard()
				{
					sk->ClearExternalDemand(host, owner);
					RE::LifecycleFacts rel;
					rel.host = host;
					rel.kind = RE::Lifecycle::GpuReleased;
					planes->OnLifecycle(rel);
					sk->OnLifecycle(rel);
					resync->OnLifecycle(rel);
					VpFrameAnalysis::SourceFrameTap::UnregisterAll(host);
					VpSkeleton::SourceRingFeeds::Unregister(host);
					if (ring)
					{
						ring->SetWanted(false);
						ring->ReleaseGraveyard();
					}
					Vpv::Capture::SourcePlanes::Forget(host);
					if (early) early->Close();
					VpSkeleton::VramUsers::Instance().ResetForTesting();
				}
			} cleanup{ &sk, &resync, &planes, &early, ring, host, &consumerOwner };

			// TD-27: Register kP10GrainSplit external consumer so SkeletonModule configures GPU P10 + P13 lookup.
			{
				VpSkeleton::ConsumerDecl decl;
				decl.id = 9001u;
				decl.name = "td27_p10_consumer";
				VpSkeleton::AddConsume(decl, kP10GrainSplit);
				sk.SetExternalDemand(host, &consumerOwner, { decl }, {});
			}

			{
				RE::LifecycleFacts ra;
				ra.host = host;
				ra.kind = RE::Lifecycle::SettingsApplied;
				ra.subject = "on";
				resync.OnLifecycle(ra);
			}
			{
				RE::LifecycleFacts lc;
				lc.host = host;
				lc.kind = RE::Lifecycle::GpuCreated;
				lc.gpu = gpu;
				lc.device = fixture.Device();
				sk.OnLifecycle(lc);
			}
			Assert::IsTrue(planes.EnsureRegistered(&sk), L"TEST-06: SourcePlanesModule must register P13 fill");
			Assert::IsTrue(sk.Active(host), L"TEST-06: SkeletonModule must be active");

			// Pre-build queued EarlyUpload P010 entries for seq = 1..4.
			const size_t p010RowBytes = size_t(kW) * sizeof(uint16_t);
			std::vector<std::shared_ptr<EarlyUploadHandoff>> handoffs(4);
			for (int i = 0; i < 4; ++i)
			{
				EarlyUpload::SlotHandle slot = early.Upload(luma.data(), p010RowBytes, kH);
				Assert::IsTrue(slot != nullptr, L"TD-27: EarlyUpload::Upload must succeed");
				auto h = std::make_shared<EarlyUploadHandoff>();
				Assert::IsTrue(h->BeginUpload());
				h->Finish(std::static_pointer_cast<void>(slot));
				handoffs[size_t(i)] = std::move(h);
			}

			auto feedRing = [&](int64_t fromSeq) {
				std::vector<VpSkeleton::AheadFrame> ahead;
				for (int64_t s = fromSeq; s <= 4; ++s)
				{
					auto payload = std::make_shared<Vpv::Capture::PayloadExtension>();
					payload->earlyHandoff = handoffs[size_t(s - 1)];
					payload->rawEncoding = VideoFrameEncoding::P010;
					payload->rawRowBytes = uint32_t(p010RowBytes);
					payload->earlyHeight = kH;
					payload->earlyUploadRows = kH;
					payload->dvTunnelRaw = false;
					payload->rawFullRange = false;
					VpSkeleton::AheadFrame af;
					af.seq = uint64_t(s);
					af.width = kW;
					af.height = kH;
					af.extension = std::static_pointer_cast<void>(payload);
					ahead.push_back(std::move(af));
				}
				if (!ahead.empty())
					ring->Update(ahead.data(), ahead.size());
			};

			auto driveFrame = [&](int64_t seq) {
				RE::IngressContext ic;
				ic.host = host; ic.seq = seq; ic.queueGeneration = 1; ic.stateKey = 0x2000; ic.formatKey = 9;
				ic.frameCounter = seq; ic.timestamp = seq * 1000; ic.ticksPerSecond = 24000; ic.measuredRateHz = 24.0;
				resync.OnIngress(ic);

				SourceFrameView v;
				v.seq = uint64_t(seq);
				v.luma = luma.data();
				v.width = kW;
				v.height = kH;
				v.strideSamples = kW;
				v.msbShift = 6;
				VpFrameAnalysis::SourceFrameTap::Deliver(host, v);

				RE::FrameContext beg;
				beg.host = host; beg.phase = RE::FramePhase::Begin; beg.seq = seq; beg.width = kW; beg.height = kH;
				resync.OnFrame(beg);
				sk.OnFrame(beg);
				planes.OnFrame(beg);

				// Feed queued SourceRing entries once Begin has published the derived QueueWindow.
				feedRing(seq);

				pl_frame img{};
				img.num_planes = 1;
				img.planes[0].texture = renderPlanes[size_t((seq - 1) % 4)].tex;
				img.planes[0].components = 1;
				img.planes[0].component_mapping[0] = 0;
				img.repr.sys = PL_COLOR_SYSTEM_BT_709;
				img.repr.levels = PL_COLOR_LEVELS_LIMITED;
				img.repr.bits.sample_depth = 16;
				img.repr.bits.color_depth = 10;
				img.repr.bits.bit_shift = 6;

				RE::FrameContext ent;
				ent.host = host; ent.phase = RE::FramePhase::Entrance; ent.seq = seq; ent.width = kW; ent.height = kH;
				ent.image = &img;
				planes.OnFrame(ent);
				sk.OnFrame(ent);

				RE::FrameContext aft;
				aft.host = host; aft.phase = RE::FramePhase::AfterRender; aft.seq = seq; aft.width = kW; aft.height = kH;
				sk.OnFrame(aft);
				planes.OnFrame(aft);
			};

			driveFrame(1);
			driveFrame(2);

			const std::shared_ptr<SkeletonMemo> memo = sk.MemoFor(host, 2).memo;
			Assert::IsNotNull(memo.get(), L"TEST-06: host memo must exist");
			Assert::IsTrue(memo->GpuGranted(),
				L"TEST-06 / P1-08: real SkeletonModule ledger must grant GPU memo budget without manual SetGpuBudget");
			Assert::IsTrue(memo->GpuBudget() >= uint64_t(kW) * uint64_t(kH) * 2u,
				L"TEST-06 / P1-08: real SkeletonModule ledger budget must cover P13 R16 reserve");
			Assert::IsTrue(memo->Window().aheadCompute >= 2u,
				L"TEST-06 / P1-08: after_render GPU gap tap must derive aheadCompute >= 2 without manual SetWindow");
			Assert::IsTrue(memo->WouldAdmitAhead(kP13SourceRing, 4u),
				L"TEST-06 / P1-08: queued ahead P13 seq=4 must be admitted without NotPlannedAhead");

			// TD-27: Real queued-ahead P13 GPU acquire succeeds with non-null GPU resource.
			{
				const AcquireResult p13Ahead = memo->Acquire(kP13SourceRing, 3u, AcquireForm::Gpu);
				const std::string cause = memo->LastCause(kP13SourceRing);
				Assert::IsTrue(p13Ahead.Ok(),
					(L"TD-27: queued P13 GPU acquire for seq=3 must succeed: " + std::wstring(cause.begin(), cause.end())).c_str());
				Assert::IsNotNull(p13Ahead.gpu.resource, L"TD-27: queued P13 GPU acquire must return non-null GPU resource");
			}

			const SkeletonGpuDispatcher* disp = sk.GpuDispatcherFor(host);
			Assert::IsNotNull(disp, L"TD-27: SkeletonModule must own a live SkeletonGpuDispatcher");
			Assert::IsTrue(disp->Stats().p13TapHits > 0u,
				L"TD-27: GPU P13 tap must actually execute (p13TapHits > 0)");
			Assert::AreEqual(uint64_t(0), disp->Stats().cpuTapFallbacks,
				L"TD-27: GPU P13 tap path must have zero CPU tap fallbacks");

			std::vector<std::string> fallbacks;
			RE::Context sc;
			sc.host = host;
			sk.OnStatus(sc, RE::StatusKind::Fallbacks, fallbacks, nullptr, nullptr);
			for (const std::string& line : fallbacks)
				Assert::IsTrue(line.find("not planned this far ahead") == std::string::npos,
					L"TEST-06 / P1-08: after_render GPU gap must not emit NotPlannedAhead fallback");

			std::string statusReply;
			Assert::IsTrue(sk.OnCommand(sc, "skeleton", "status", statusReply), L"TD-27: skeleton status command must succeed");
			Assert::IsTrue(statusReply.find("Skeleton tap source: gpu ") != std::string::npos
				&& statusReply.find(", cpu 0") != std::string::npos,
				L"TD-27: status must report Skeleton tap source: gpu >0, cpu 0");

			// TD-27 negative control 1: seq beyond derived window is refused.
			Assert::IsFalse(memo->WouldAdmitAhead(kP13SourceRing, 10u),
				L"TD-27 negative control: seq=10 beyond derived window must not be admitted");

			// TD-27 negative control 2: lane_tap_source=cpu suppresses GPU P13 tap (SkeletonModule.cpp:389).
			writeCfg("cpu");
			{
				RE::LifecycleFacts sa;
				sa.host = host;
				sa.kind = RE::Lifecycle::SettingsApplied;
				sk.OnLifecycle(sa);
			}
			driveFrame(3);
			std::string cpuStatusReply;
			Assert::IsTrue(sk.OnCommand(sc, "skeleton", "status", cpuStatusReply),
				L"TD-27 negative control: skeleton status command must succeed after lane_tap_source=cpu");
			Assert::IsTrue(cpuStatusReply.find("(lane_tap_source cpu)") != std::string::npos,
				L"TD-27 negative control: lane_tap_source=cpu must suppress GPU P13 tap");
		}

		// GAP-14 (Part 1): Configure !allAllocated clears m_graphKey = 0 so retrying with identical
		// Layout(), graph, settingsGen, and dims (identical computed graph key!) succeeds cleanly instead of short-circuiting.
		BEGIN_TEST_METHOD_ATTRIBUTE(Gap14ConfigureAllocationFailureRetriesCleanlyOnIdenticalGraph)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Gap14ConfigureAllocationFailureRetriesCleanlyOnIdenticalGraph)
		{
			class FlakyAllocKernel final : public VpLaneProducts::IProductKernel
			{
			public:
				ProductId Product() const override { return kP10GrainSplit; }
				ProductTexLayout Layout(Dims) const override
				{
					// Identical 2-term Full P10 layout across all Configure attempts:
					// term 0 is 8x4 (shift=4), term 1 is 128x64 (shift=0) at Dims{128, 64}.
					ProductTexLayout l;
					TexTerm blocks;
					blocks.shift = 4;
					blocks.fmt = TexFormat::RGBA32F;
					TexTerm split;
					split.shift = 0;
					split.fmt = TexFormat::RGBA32F;
					l.terms.push_back(blocks);
					l.terms.push_back(split);
					return l;
				}
				uint32_t Steps(Dims) const override { return VpLaneProducts::kP10SplitterSteps; }
				bool NeedsTap() const override { return true; }
				bool Step(VpLaneProducts::KernelContext&, uint32_t) override { return true; }
				void Release(pl_gpu) override {}
			};

			struct ScopedMaxTex2dDim
			{
				pl_gpu gpu = nullptr;
				uint32_t saved = 0;
				ScopedMaxTex2dDim(pl_gpu g, uint32_t tempMax)
					: gpu(g), saved(g->limits.max_tex_2d_dim)
				{
					const_cast<pl_gpu_t*>(gpu)->limits.max_tex_2d_dim = tempMax;
				}
				~ScopedMaxTex2dDim()
				{
					if (gpu)
						const_cast<pl_gpu_t*>(gpu)->limits.max_tex_2d_dim = saved;
				}
			};

			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			SkeletonGpuDispatcher disp(fixture.Gpu(), true);
			struct DispGuard { SkeletonGpuDispatcher& d; ~DispGuard() { d.Release(); } } dispGuard{ disp };
			Assert::IsTrue(disp.Valid());

			disp.AddKernel(std::unique_ptr<VpLaneProducts::IProductKernel>(new FlakyAllocKernel()));

			Setup s(Dims{ 128, 64 });
			const uint32_t settingsGen = 42u;

			// Attempt 1: lower max_tex_2d_dim to 32 so term 0 (8x4) allocates and term 1 (128x64) fails pl_tex_create,
			// keeping Layout() and Configure()'s computed graph key 100% identical across Attempt 1 and Attempt 2.
			{
				ScopedMaxTex2dDim capLimit(fixture.Gpu(), 32u);
				Assert::IsFalse(disp.Configure(s.graph, s.reg, s.plan, s.dims, settingsGen),
					L"GAP-14: partial texture allocation failure must fail Configure");
			}
			Assert::IsFalse(disp.LastError().empty(), L"GAP-14: failed Configure must populate LastError");
			Assert::IsNull(disp.TexturesOf(kP10GrainSplit), L"GAP-14: failed Configure must leave TexturesOf null");
			Assert::AreEqual<uint64_t>(0u, disp.Stats().allocations);

			// Attempt 2: identical Layout(), graph, settingsGen, and dims (identical computed key!) succeeds once limit is restored.
			Assert::IsTrue(disp.Configure(s.graph, s.reg, s.plan, s.dims, settingsGen),
				L"GAP-14: retry with identical graph key must rebuild and succeed cleanly");
			Assert::IsTrue(disp.LastError().empty(), L"GAP-14: successful retry must clear LastError");
			Assert::IsNotNull(disp.TexturesOf(kP10GrainSplit), L"GAP-14: successful retry must allocate product textures");
			Assert::AreEqual<uint64_t>(1u, disp.Stats().allocations);

			// Attempt 3: subsequent Configure with identical key and allAllocated == true short-circuits without reallocating.
			Assert::IsTrue(disp.Configure(s.graph, s.reg, s.plan, s.dims, settingsGen));
			Assert::AreEqual<uint64_t>(1u, disp.Stats().allocations,
				L"GAP-14: healthy repeat Configure with identical key must short-circuit");
		}

		// GAP-14 (Part 2): Dynamic-crop packed extendVariant ComputeOnce tracking (distinct rects -> 0 dups;
		// identical packed extendVariant on same seq -> dupFrames > 0 negative control).
		BEGIN_TEST_METHOD_ATTRIBUTE(Gap14DynamicCropPackedExtendVariantComputeOnceTracking)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Gap14DynamicCropPackedExtendVariantComputeOnceTracking)
		{
			struct ComputeOnceScope
			{
				bool prevEnabled = false;
				ComputeOnceScope()
				{
					prevEnabled = ComputeOnce::Enabled();
					ComputeOnce::Global().Reset();
					ComputeOnce::SetEnabled(true);
				}
				~ComputeOnceScope()
				{
					ComputeOnce::Global().Reset();
					ComputeOnce::SetEnabled(prevEnabled);
				}
			};

			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			ComputeOnceScope coScope;
			SkeletonGpuDispatcher disp(fixture.Gpu(), true);
			struct DispGuard { SkeletonGpuDispatcher& d; ~DispGuard() { d.Release(); } } dispGuard{ disp };
			Assert::IsTrue(disp.Valid());

			disp.AddKernel(std::unique_ptr<VpLaneProducts::IProductKernel>(new CopyKernel()));
			const Dims d{ 128, 64 };
			Setup s(d);
			Assert::IsTrue(disp.Configure(s.graph, s.reg, s.plan, d), L"GAP-14: Configure must succeed");

			const std::vector<uint16_t> codes = Codes(int(d.width), int(d.height), 123u);
			const SourceFrameView view = ViewOf(codes, int(d.width), int(d.height), 7);
			const uint32_t steps = VpLaneProducts::StepsFor(kP10GrainSplit, d);

			auto countExtendDups = []() -> uint64_t {
				uint64_t dups = 0;
				for (const ComputeOnce::UnitRow& row : ComputeOnce::Global().Rows())
					if (row.unit == "lane_tap_extend")
						dups += row.dupFrames;
				return dups;
			};

			// Dispatch P10 on seq = 7 with crop rect A = {0, 8, 128, 56} via SourcePlanes::Offer (ResolveActivePictureRect).
			const int cropHost = 0;
			disp.BindHost(&cropHost);
			struct CropHostGuard
			{
				const void* h;
				~CropHostGuard() { Vpv::Capture::SourcePlanes::Forget(h); }
			} cropHostGuard{ &cropHost };
			ScopedPlTex cropPlaneTex(fixture.Gpu(), ReadableR16(fixture.Gpu(), int(d.width), int(d.height)));

			Vpv::Capture::SourcePlaneSet sp;
			sp.seq = 7;
			sp.planes = 1;
			sp.tex[0] = cropPlaneTex.tex;
			sp.crop = { 0.0f, 8.0f, 128.0f, 56.0f };
			sp.hasCropRecord = true;
			Assert::IsTrue(Vpv::Capture::SourcePlanes::Offer(&cropHost, sp), L"GAP-14: Offer crop rect A");

			const Node& p10Node = s.P10();
			LaneJobContext jobA;
			jobA.node = &p10Node;
			jobA.seq = 7;
			jobA.ringSlot = 0;
			jobA.source = &view;
			for (uint32_t i = 0; i < steps; ++i)
				Assert::IsTrue(disp.Dispatch(jobA, i, steps), L"GAP-14: crop rect A chunk");

			// Re-dispatch seq = 7 with updated crop rect B = {0, 12, 128, 52}.
			sp.crop = { 0.0f, 12.0f, 128.0f, 52.0f };
			Assert::IsTrue(Vpv::Capture::SourcePlanes::Offer(&cropHost, sp), L"GAP-14: Offer crop rect B");
			LaneJobContext jobB = jobA;
			for (uint32_t i = 0; i < steps; ++i)
				Assert::IsTrue(disp.Dispatch(jobB, i, steps), L"GAP-14: crop rect B chunk");

			Assert::AreEqual(uint64_t(2), disp.Stats().extends,
				L"GAP-14: changing crop rect A -> B on seq=7 must execute 2 extend passes");
			Assert::AreEqual(uint64_t(0), countExtendDups(),
				L"GAP-14: distinct crop rects A and B must produce 0 ComputeOnce duplicate frames");

			// Negative control: recording the identical packed extendVariant for rect B twice on seq=7 triggers dupFrames > 0.
			const uint64_t extendVariantB =
				(uint64_t(uint16_t(0)) << 48)
				| (uint64_t(uint16_t(12)) << 32)
				| (uint64_t(uint16_t(128)) << 16)
				| uint64_t(uint16_t(52));
			VPV_COMPUTE_ONCE_AT("lane_tap_extend", 7, extendVariantB);
			Assert::IsTrue(countExtendDups() > 0,
				L"GAP-14 negative control: duplicate packed extendVariant on seq=7 must trigger ComputeOnce dupFrames > 0");
		}

		// PROD-BUG-SKELETON-LIVE-TOGGLE-UAF (Rule-3 Red->Green, concurrency):
		// Off-render-thread Lifecycle::SettingsApplied (analysis_lane: on -> off -> on) must NEVER tear down
		// or mutate pl_gpu / SkeletonGpuDispatcher off the render thread; it must stage and drain cleanly on
		// the render thread's next Begin/Entrance while same-thread render calls apply synchronously.
		BEGIN_TEST_METHOD_ATTRIBUTE(OffRenderThreadSettingsAppliedDefersSkeletonGpuTeardownToRenderThread)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(OffRenderThreadSettingsAppliedDefersSkeletonGpuTeardownToRenderThread)
		{
			namespace RE = ::RendererExtension;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"D3D11 WARP fixture must initialize");
			pl_gpu gpu = fixture.Gpu();
			Assert::IsNotNull(gpu, L"WARP pl_gpu must be valid");

			constexpr int kW = 128, kH = 64;
			std::vector<uint16_t> luma(size_t(kW) * kH, uint16_t(512u << 6));
			ScopedPlTex renderPlane(gpu, ReadableR16(gpu, kW, kH));
			{
				pl_tex_transfer_params up{};
				up.tex = renderPlane.tex;
				up.ptr = luma.data();
				Assert::IsTrue(pl_tex_upload(gpu, &up), L"upload WARP R16 plane");
			}

			struct WarpHost
			{
				VpResync::Shadow resync;
				VpResync::Drive resyncDrive;
				Vpv::Resync::HostBinding binding{ this, resync, resyncDrive };
			} hostObj;
			const void* host = &hostObj;

			uint64_t tickUs = 100000u;
			Vpv::Skeleton::SkeletonModule sk(
				[](ConfigFile&) { return false; },
				[&tickUs]() { tickUs += 16667u; return tickUs; });
			sk.SetWorkerThreadsForTesting(false);
			Vpv::Resync::ResyncExtension resync;

			CardProfile card;
			card.vramBudgetBytes = 4ull << 30;
			card.vramUsageBytes = 0u;
			sk.SetCardForTesting(card);

			struct CleanupGuard
			{
				Vpv::Skeleton::SkeletonModule* sk;
				Vpv::Resync::ResyncExtension* resync;
				const void* host;
				~CleanupGuard()
				{
					RE::LifecycleFacts rel;
					rel.host = host;
					rel.kind = RE::Lifecycle::GpuReleased;
					sk->OnLifecycle(rel);
					resync->OnLifecycle(rel);
					VpFrameAnalysis::SourceFrameTap::UnregisterAll(host);
					VpSkeleton::VramUsers::Instance().ResetForTesting();
				}
			} cleanup{ &sk, &resync, host };

			struct OwnedSections
			{
				std::map<std::string, std::string> skel;
				RE::AppliedVpvSections sec;
				explicit OwnedSections(const char* laneMode)
				{
					skel["analysis_lane"] = laneMode;
					skel["skeleton_gpu_gap"] = "after_render";
					sec.skeleton = &skel;
				}
			};

			{
				RE::LifecycleFacts ra;
				ra.host = host;
				ra.kind = RE::Lifecycle::SettingsApplied;
				ra.subject = "on";
				resync.OnLifecycle(ra);
			}
			{
				RE::LifecycleFacts lc;
				lc.host = host;
				lc.kind = RE::Lifecycle::GpuCreated;
				lc.gpu = gpu;
				lc.device = fixture.Device();
				sk.OnLifecycle(lc);
			}
			{
				const OwnedSections onSec("on");
				RE::LifecycleFacts sa;
				sa.host = host;
				sa.kind = RE::Lifecycle::SettingsApplied;
				sa.appliedSections = &onSec.sec;
				sk.OnLifecycle(sa);
			}

			auto driveFrame = [&](int64_t seq) {
				RE::IngressContext ic;
				ic.host = host; ic.seq = seq; ic.queueGeneration = 1; ic.stateKey = 0x3000; ic.formatKey = 9;
				ic.frameCounter = seq; ic.timestamp = seq * 1000; ic.ticksPerSecond = 24000; ic.measuredRateHz = 24.0;
				resync.OnIngress(ic);

				SourceFrameView v;
				v.seq = uint64_t(seq);
				v.luma = luma.data();
				v.width = kW;
				v.height = kH;
				v.strideSamples = kW;
				v.msbShift = 6;
				VpFrameAnalysis::SourceFrameTap::Deliver(host, v);

				RE::FrameContext beg;
				beg.host = host; beg.phase = RE::FramePhase::Begin; beg.seq = seq; beg.width = kW; beg.height = kH;
				resync.OnFrame(beg);
				sk.OnFrame(beg);

				pl_frame img{};
				img.num_planes = 1;
				img.planes[0].texture = renderPlane.tex;
				img.planes[0].components = 1;
				img.planes[0].component_mapping[0] = 0;

				RE::FrameContext ent;
				ent.host = host; ent.phase = RE::FramePhase::Entrance; ent.seq = seq; ent.width = kW; ent.height = kH;
				ent.image = &img;
				sk.OnFrame(ent);

				RE::FrameContext aft;
				aft.host = host; aft.phase = RE::FramePhase::AfterRender; aft.seq = seq; aft.width = kW; aft.height = kH;
				sk.OnFrame(aft);
			};

			int64_t seq = 1;
			for (; seq <= 4; ++seq)
				driveFrame(seq);
			Assert::IsTrue(sk.Active(host), L"SkeletonModule must be active on render thread");
			Assert::IsNotNull(sk.GpuDispatcherFor(host), L"SkeletonGpuDispatcher must be alive before off-thread toggle");

			// 1. Off-render-thread SettingsApplied(off) must defer (NOT destroy dispatcher off-thread).
			{
				std::thread offThread([&]() {
					const OwnedSections offSec("off");
					RE::LifecycleFacts sa;
					sa.host = host;
					sa.kind = RE::Lifecycle::SettingsApplied;
					sa.appliedSections = &offSec.sec;
					sk.OnLifecycle(sa);
				});
				offThread.join();
			}
			Assert::IsTrue(sk.Active(host),
				L"off-render-thread SettingsApplied(off) must defer and not tear down lane off the render thread");
			Assert::IsNotNull(sk.GpuDispatcherFor(host),
				L"off-render-thread SettingsApplied(off) must not destroy pl_gpu SkeletonGpuDispatcher off the render thread");

			// Next render-thread frame drains the pending reconcile and releases dispatcher on the render thread.
			driveFrame(seq++);
			Assert::IsFalse(sk.Active(host), L"render-thread Begin/Entrance must drain deferred SettingsApplied(off)");
			Assert::IsNull(sk.GpuDispatcherFor(host), L"deferred SettingsApplied(off) must release GPU dispatcher on render thread");

			// 2. Concurrent stress: background thread hammers SettingsApplied(on/off) while render thread drives frames.
			std::atomic<bool> stopToggle{ false };
			std::thread toggler([&]() {
				int step = 0;
				while (!stopToggle.load(std::memory_order_acquire))
				{
					const OwnedSections sec((step++ & 1) == 0 ? "on" : "off");
					RE::LifecycleFacts sa;
					sa.host = host;
					sa.kind = RE::Lifecycle::SettingsApplied;
					sa.appliedSections = &sec.sec;
					sk.OnLifecycle(sa);
					std::this_thread::yield();
				}
			});
			for (int i = 0; i < 40; ++i)
				driveFrame(seq++);
			stopToggle.store(true, std::memory_order_release);
			toggler.join();

			// 3. Negative control: same-thread (render-thread) SettingsApplied applies IMMEDIATELY (synchronously).
			{
				const OwnedSections onSec("on");
				RE::LifecycleFacts sa;
				sa.host = host;
				sa.kind = RE::Lifecycle::SettingsApplied;
				sa.appliedSections = &onSec.sec;
				sk.OnLifecycle(sa);
				Assert::IsTrue(sk.Active(host), L"negative control: render-thread SettingsApplied(on) applies synchronously");
				Assert::IsNotNull(sk.GpuDispatcherFor(host), L"negative control: render-thread SettingsApplied(on) creates dispatcher synchronously");

				const OwnedSections offSec("off");
				sa.appliedSections = &offSec.sec;
				sk.OnLifecycle(sa);
				Assert::IsFalse(sk.Active(host), L"negative control: render-thread SettingsApplied(off) applies synchronously");
				Assert::IsNull(sk.GpuDispatcherFor(host), L"negative control: render-thread SettingsApplied(off) releases dispatcher synchronously");
			}
		}

		// Deliverable 3 (Rule-3 Red->Green + Rule-4 Negative Control):
		// Owner-fill GPU products declared Backend::GpuCompute without a SkeletonGpuDispatcher kernel
		// (e.g. kFocusMap, kCodingEvidence demanded by TD v2) must NOT be queued into LivePending or
		// dispatched to SkeletonGpuDispatcher (zero "no kernel for the product" failures, zero
		// skeleton_gpu_failed fallback), while direct DispatchLive on an unsupported product still
		// visibly fails with "no kernel for the product" (Rule 4).
		BEGIN_TEST_METHOD_ATTRIBUTE(OwnerFillGpuProductWithoutDispatcherKernelDoesNotFailSkeletonGpuDispatcher)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(OwnerFillGpuProductWithoutDispatcherKernelDoesNotFailSkeletonGpuDispatcher)
		{
			namespace RE = ::RendererExtension;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"D3D11 WARP fixture must initialize");
			pl_gpu gpu = fixture.Gpu();
			Assert::IsNotNull(gpu, L"WARP pl_gpu must be valid");

			constexpr int kW = 128, kH = 64;
			std::vector<uint16_t> luma(size_t(kW) * kH, uint16_t(512u << 6));
			ScopedPlTex renderPlane(gpu, ReadableR16(gpu, kW, kH));
			{
				pl_tex_transfer_params up{};
				up.tex = renderPlane.tex;
				up.ptr = luma.data();
				Assert::IsTrue(pl_tex_upload(gpu, &up), L"upload WARP R16 plane");
			}

			struct WarpHost
			{
				VpResync::Shadow resync;
				VpResync::Drive resyncDrive;
				Vpv::Resync::HostBinding binding{ this, resync, resyncDrive };
			} hostObj;
			const void* host = &hostObj;
			const int tdOwner = 0;

			uint64_t tickUs = 100000u;
			Vpv::Skeleton::SkeletonModule sk(
				[](ConfigFile&) { return false; },
				[&tickUs]() { tickUs += 16667u; return tickUs; });
			sk.SetWorkerThreadsForTesting(false);
			Vpv::Resync::ResyncExtension resync;

			CardProfile card;
			card.vramBudgetBytes = 4ull << 30;
			card.vramUsageBytes = 0u;
			sk.SetCardForTesting(card);

			struct CleanupGuard
			{
				Vpv::Skeleton::SkeletonModule* sk;
				Vpv::Resync::ResyncExtension* resync;
				const void* host;
				const void* owner;
				~CleanupGuard()
				{
					sk->ClearExternalDemand(host, owner);
					RE::LifecycleFacts rel;
					rel.host = host;
					rel.kind = RE::Lifecycle::GpuReleased;
					sk->OnLifecycle(rel);
					resync->OnLifecycle(rel);
					VpFrameAnalysis::SourceFrameTap::UnregisterAll(host);
					VpSkeleton::VramUsers::Instance().ResetForTesting();
				}
			} cleanup{ &sk, &resync, host, &tdOwner };

			// Demand kFocusMap + kCodingEvidence + kP10GrainSplit (mirrors TdHostConnection::EnsureDemand).
			{
				VpSkeleton::ConsumerDecl decl;
				decl.id = 9101u;
				decl.name = "td_owner_fill_gpu_consumer";
				VpSkeleton::AddConsume(decl, kFocusMap);
				VpSkeleton::AddConsume(decl, kCodingEvidence);
				VpSkeleton::AddConsume(decl, kP10GrainSplit);
				sk.SetExternalDemand(host, &tdOwner, { decl }, {});
			}

			{
				RE::LifecycleFacts ra;
				ra.host = host;
				ra.kind = RE::Lifecycle::SettingsApplied;
				ra.subject = "on";
				resync.OnLifecycle(ra);
			}
			{
				RE::LifecycleFacts lc;
				lc.host = host;
				lc.kind = RE::Lifecycle::GpuCreated;
				lc.gpu = gpu;
				lc.device = fixture.Device();
				sk.OnLifecycle(lc);
			}
			{
				std::map<std::string, std::string> onSkel;
				onSkel["analysis_lane"] = "on";
				onSkel["skeleton_gpu_gap"] = "after_render";
				RE::AppliedVpvSections onSec;
				onSec.skeleton = &onSkel;
				RE::LifecycleFacts sa;
				sa.host = host;
				sa.kind = RE::Lifecycle::SettingsApplied;
				sa.appliedSections = &onSec;
				sk.OnLifecycle(sa);
			}

			for (int64_t seq = 1; seq <= 6; ++seq)
			{
				RE::IngressContext ic;
				ic.host = host; ic.seq = seq; ic.queueGeneration = 1; ic.stateKey = 0x4000; ic.formatKey = 9;
				ic.frameCounter = seq; ic.timestamp = seq * 1000; ic.ticksPerSecond = 24000; ic.measuredRateHz = 24.0;
				resync.OnIngress(ic);

				SourceFrameView v;
				v.seq = uint64_t(seq);
				v.luma = luma.data();
				v.width = kW;
				v.height = kH;
				v.strideSamples = kW;
				v.msbShift = 6;
				VpFrameAnalysis::SourceFrameTap::Deliver(host, v);

				RE::FrameContext beg;
				beg.host = host; beg.phase = RE::FramePhase::Begin; beg.seq = seq; beg.width = kW; beg.height = kH;
				resync.OnFrame(beg);
				sk.OnFrame(beg);

				pl_frame img{};
				img.num_planes = 1;
				img.planes[0].texture = renderPlane.tex;
				img.planes[0].components = 1;
				img.planes[0].component_mapping[0] = 0;

				RE::FrameContext ent;
				ent.host = host; ent.phase = RE::FramePhase::Entrance; ent.seq = seq; ent.width = kW; ent.height = kH;
				ent.image = &img;
				sk.OnFrame(ent);

				RE::FrameContext aft;
				aft.host = host; aft.phase = RE::FramePhase::AfterRender; aft.seq = seq; aft.width = kW; aft.height = kH;
				sk.OnFrame(aft);
			}

			const SkeletonGpuDispatcher* disp = sk.GpuDispatcherFor(host);
			Assert::IsNotNull(disp, L"SkeletonGpuDispatcher must be live");
			Assert::AreEqual(uint64_t(0), disp->Stats().failures,
				L"owner-fill GPU products without a dispatcher kernel must produce 0 SkeletonGpuDispatcher failures");
			Assert::AreEqual(std::string(), disp->LastError(),
				L"SkeletonGpuDispatcher LastError must remain empty");

			std::vector<std::string> fallbacks;
			RE::Context sc;
			sc.host = host;
			sk.OnStatus(sc, RE::StatusKind::Fallbacks, fallbacks, nullptr, nullptr);
			for (const std::string& line : fallbacks)
			{
				Assert::IsTrue(line.find("no kernel for the product") == std::string::npos,
					L"fallbacks must not contain 'no kernel for the product'");
				Assert::IsTrue(line.find("skeleton_gpu_failed") == std::string::npos,
					L"fallbacks must not engage skeleton_gpu_failed for owner-fill GPU products");
			}

			// Rule-4 Negative Control: calling DispatchLive directly on an unsupported product MUST still visibly fail.
			{
				SkeletonGpuDispatcher probeDisp(gpu, true);
				struct ProbeGuard { SkeletonGpuDispatcher& d; ~ProbeGuard() { d.Release(); } } pg{ probeDisp };
				Node unsupportedNode;
				unsupportedNode.id = kFocusMap;
				unsupportedNode.backend = Backend::GpuCompute;
				VpSkeleton::Header hdr{};
				Assert::IsFalse(probeDisp.DispatchLive(unsupportedNode, 1u, 0, hdr, 0u),
					L"Rule-4 negative control: direct DispatchLive on unsupported product must return false");
				Assert::AreEqual(uint64_t(1), probeDisp.Stats().failures,
					L"Rule-4 negative control: direct DispatchLive failure must increment failure counter");
				Assert::AreEqual(std::string("no kernel for the product"), probeDisp.LastError(),
					L"Rule-4 negative control: direct DispatchLive failure must record exact error text");
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(OffRenderThreadSettingsAppliedDefersOffToOnAndDrainsOriginalPathwayTeardown)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(OffRenderThreadSettingsAppliedDefersOffToOnAndDrainsOriginalPathwayTeardown)
		{
			namespace RE = ::RendererExtension;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"D3D11 WARP fixture must initialize");
			pl_gpu gpu = fixture.Gpu();
			Assert::IsNotNull(gpu, L"WARP pl_gpu must be valid");

			constexpr int kW = 128, kH = 64;
			std::vector<uint16_t> luma(size_t(kW) * kH, uint16_t(512u << 6));
			ScopedPlTex renderPlane(gpu, ReadableR16(gpu, kW, kH));
			{
				pl_tex_transfer_params up{};
				up.tex = renderPlane.tex;
				up.ptr = luma.data();
				Assert::IsTrue(pl_tex_upload(gpu, &up), L"upload WARP R16 plane");
			}

			struct WarpHost
			{
				VpResync::Shadow resync;
				VpResync::Drive resyncDrive;
				Vpv::Resync::HostBinding binding{ this, resync, resyncDrive };
			} hostObj;
			const void* host = &hostObj;

			uint64_t tickUs = 100000u;
			Vpv::Skeleton::SkeletonModule sk(
				[](ConfigFile&) { return false; },
				[&tickUs]() { tickUs += 16667u; return tickUs; });
			Vpv::Resync::ResyncExtension resync;

			CardProfile card;
			card.vramBudgetBytes = 4ull << 30;
			card.vramUsageBytes = 0u;
			sk.SetCardForTesting(card);

			struct CleanupGuard
			{
				Vpv::Skeleton::SkeletonModule* sk;
				Vpv::Resync::ResyncExtension* resync;
				const void* host;
				~CleanupGuard()
				{
					Vpv::Hub::ExtensionHub::Instance().DrainOriginalPathwayRenderThread(host);
					Vpv::Hub::ExtensionHub::Instance().ForgetHost(host);
					RE::LifecycleFacts rel;
					rel.host = host;
					rel.kind = RE::Lifecycle::GpuReleased;
					sk->OnLifecycle(rel);
					resync->OnLifecycle(rel);
					VpFrameAnalysis::SourceFrameTap::UnregisterAll(host);
					VpSkeleton::VramUsers::Instance().ResetForTesting();
				}
			} cleanup{ &sk, &resync, host };

			auto driveFrame = [&](int64_t seq) {
				RE::IngressContext ic;
				ic.host = host; ic.seq = seq; ic.queueGeneration = 1; ic.stateKey = 0x5000; ic.formatKey = 11;
				ic.frameCounter = seq; ic.timestamp = seq * 1000; ic.ticksPerSecond = 24000; ic.measuredRateHz = 24.0;
				resync.OnIngress(ic);

				SourceFrameView v;
				v.seq = uint64_t(seq);
				v.luma = luma.data();
				v.width = kW;
				v.height = kH;
				v.strideSamples = kW;
				v.msbShift = 6;
				VpFrameAnalysis::SourceFrameTap::Deliver(host, v);

				RE::FrameContext beg;
				beg.host = host; beg.phase = RE::FramePhase::Begin; beg.seq = seq; beg.width = kW; beg.height = kH;
				resync.OnFrame(beg);
				sk.OnFrame(beg);

				pl_frame img{};
				img.num_planes = 1;
				img.planes[0].texture = renderPlane.tex;
				img.planes[0].components = 1;
				img.planes[0].component_mapping[0] = 0;

				RE::FrameContext ent;
				ent.host = host; ent.phase = RE::FramePhase::Entrance; ent.seq = seq; ent.width = kW; ent.height = kH;
				ent.image = &img;
				sk.OnFrame(ent);

				RE::FrameContext aft;
				aft.host = host; aft.phase = RE::FramePhase::AfterRender; aft.seq = seq; aft.width = kW; aft.height = kH;
				sk.OnFrame(aft);
			};

			// Initialize on render thread with analysis_lane=off and zero external demand -> inactive, no WARP dispatcher.
			{
				RE::LifecycleFacts ra;
				ra.host = host;
				ra.kind = RE::Lifecycle::SettingsApplied;
				ra.subject = "on";
				resync.OnLifecycle(ra);

				RE::LifecycleFacts lc;
				lc.host = host;
				lc.kind = RE::Lifecycle::GpuCreated;
				lc.gpu = gpu;
				lc.device = fixture.Device();
				sk.OnLifecycle(lc);

				std::map<std::string, std::string> offSkel;
				offSkel["analysis_lane"] = "off";
				RE::AppliedVpvSections offSec;
				offSec.skeleton = &offSkel;
				RE::LifecycleFacts sa;
				sa.host = host;
				sa.kind = RE::Lifecycle::SettingsApplied;
				sa.appliedSections = &offSec;
				sk.OnLifecycle(sa);
			}
			driveFrame(1);
			Assert::IsFalse(sk.Active(host), L"initial analysis_lane=off must stay inactive");
			Assert::IsNull(sk.GpuDispatcherFor(host), L"initial analysis_lane=off must allocate no WARP dispatcher");

			// 1. LOW-1: Deterministic off-render-thread SettingsApplied (analysis_lane: off -> on).
			// Must NOT synchronously allocate SkeletonGpuDispatcher/pl_tex on the off-render thread!
			std::thread offThreadEnable([&]() {
				std::map<std::string, std::string> onSkel;
				onSkel["analysis_lane"] = "on";
				onSkel["skeleton_gpu_gap"] = "after_render";
				RE::AppliedVpvSections onSec;
				onSec.skeleton = &onSkel;
				RE::LifecycleFacts sa;
				sa.host = host;
				sa.kind = RE::Lifecycle::SettingsApplied;
				sa.appliedSections = &onSec;
				sk.OnLifecycle(sa);
			});
			offThreadEnable.join();

			Assert::IsFalse(sk.Active(host),
				L"off-render-thread off -> on must defer bundle activation until render-thread OnFrame");
			Assert::IsNull(sk.GpuDispatcherFor(host),
				L"off-render-thread off -> on must not create SkeletonGpuDispatcher off the render thread");

			// Render thread drains pending reconcile on driveFrame(2) and builds live WARP dispatcher + workers.
			driveFrame(2);
			Assert::IsTrue(sk.Active(host), L"render-thread OnFrame must drain deferred off -> on activation");
			Assert::IsNotNull(sk.GpuDispatcherFor(host), L"render-thread OnFrame must build WARP SkeletonGpuDispatcher");
			Assert::IsTrue(sk.WorkersRunning(host), L"active SkeletonModule must have LaneWorkerThreads running");

			// 2. Pass-A HIGH-1: Live VP-V -> Original switch (SettingsApplied code = 1) from an off-render thread.
			// Must immediately stop CPU worker threads & tap registration off-thread (zero pl_gpu calls) and defer
			// WARP SkeletonGpuDispatcher destruction to render-thread OnOriginalPathwayRenderDrain!
			std::thread offThreadOriginal([&]() {
				RE::LifecycleFacts toOrig;
				toOrig.host = host;
				toOrig.kind = RE::Lifecycle::SettingsApplied;
				toOrig.code = 1;
				sk.OnLifecycle(toOrig);
			});
			offThreadOriginal.join();

			Assert::IsFalse(sk.WorkersRunning(host),
				L"off-render-thread Original switch must immediately stop and join LaneWorkerThreads");
			Assert::IsFalse(sk.TapRegistered(host),
				L"off-render-thread Original switch must immediately unregister SourceFrameTap");
			Assert::IsTrue(Vpv::Hub::ExtensionHub::Instance().HasPendingOriginalDrain(host),
				L"off-render-thread Original switch must mark pending render-thread Original drain");
			Assert::IsNotNull(sk.GpuDispatcherFor(host),
				L"off-render-thread Original switch must not destroy WARP SkeletonGpuDispatcher off the render thread");

			// Render-thread Original drain releases the WARP dispatcher and bundle cleanly.
			sk.OnOriginalPathwayRenderDrain(host);
			Assert::IsFalse(sk.Active(host), L"OnOriginalPathwayRenderDrain must tear down active bundle");
			Assert::IsNull(sk.GpuDispatcherFor(host), L"OnOriginalPathwayRenderDrain must release WARP dispatcher");

			// 3. Pass-A HIGH-2: SupportsProduct is static IsDispatcherProduct (P10/P11/P12 true even before AddKernel,
			// owner-fill FocusMap/EdgeMap false), while missing P10 AddKernel routes to DispatchLive and fails visibly!
			{
				SkeletonGpuDispatcher bareDisp(gpu, true);
				struct BareGuard { SkeletonGpuDispatcher& d; ~BareGuard() { d.Release(); } } bg{ bareDisp };
				Assert::IsTrue(bareDisp.SupportsProduct(kP10GrainSplit), L"P10 is a static dispatcher product");
				Assert::IsTrue(bareDisp.SupportsProduct(kP11RegionBlockStats), L"P11 is a static dispatcher product");
				Assert::IsTrue(bareDisp.SupportsProduct(kP12LightLevel), L"P12 is a static dispatcher product");
				Assert::IsFalse(bareDisp.SupportsProduct(kFocusMap), L"FocusMap is owner-filled, not a dispatcher product");
				Assert::IsFalse(bareDisp.SupportsProduct(kEdgeMap), L"EdgeMap is owner-filled, not a dispatcher product");

				Node unregP10;
				unregP10.id = kP10GrainSplit;
				unregP10.backend = Backend::GpuCompute;
				VpSkeleton::Header hdr{};
				Assert::IsFalse(bareDisp.DispatchLive(unregP10, 1u, 0, hdr, 0u),
					L"missing P10 AddKernel registration must fail visibly in DispatchLive (Rule 4)");
				Assert::AreEqual(uint64_t(1), bareDisp.Stats().failures);
				Assert::AreEqual(std::string("no kernel for the product"), bareDisp.LastError());
			}
		}

		// Deferred GPU takeover (kP10GrainSplit U1 zero-duplicate fix): finishing remaining chunks of an in-flight
		// chunked GPU lane job and blitting Ring(ringSlot) -> Live(liveIndex) produces bit-identical Live output
		// while running the 7 kernel steps ONCE total (vs DispatchLive negative control running all 7 steps a 2nd time).
		BEGIN_TEST_METHOD_ATTRIBUTE(DeferredGpuTakeOverBlitsRingToLiveWithoutReRunningStep0)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DeferredGpuTakeOverBlitsRingToLiveWithoutReRunningStep0)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();

			SkeletonGpuDispatcher disp(gpu, true);
			struct DispGuard { SkeletonGpuDispatcher& d; ~DispGuard() { d.Release(); } } dg{ disp };
			CopyKernel* kernel = new CopyKernel();
			disp.AddKernel(std::unique_ptr<VpLaneProducts::IProductKernel>(kernel));
			Assert::IsTrue(disp.SupportsBlitRingToLive(), L"SkeletonGpuDispatcher must support BlitRingToLive");

			const Dims d{ 64, 48 };
			Setup s(d);
			Assert::IsTrue(disp.Configure(s.graph, s.reg, s.plan, d), L"configure P10");
			const std::vector<uint16_t> codes = Codes(int(d.width), int(d.height), 777u);
			const SourceFrameView view = ViewOf(codes, int(d.width), int(d.height), 42u);
			const Node& n = s.P10();
			disp.SetLiveSourceForTesting([&codes, d](uint64_t seq, SourceFrameView* out) {
				*out = ViewOf(codes, int(d.width), int(d.height), seq);
				return true;
			});

			const uint32_t steps = VpLaneProducts::StepsFor(kP10GrainSplit, d);
			const uint32_t tapAndExtend = VpLaneProducts::TapBands(d) + 1u;
			Assert::AreEqual(tapAndExtend + 7u, steps);

			// 1. Run lane chunks through kernel step 0 (partial in-flight job), then finish remaining chunks + BlitRingToLive.
			LaneJobContext job;
			job.node = &n;
			job.seq = 42u;
			job.ringSlot = 0;
			job.source = &view;
			for (uint32_t i = 0; i <= tapAndExtend; ++i)
				Assert::IsTrue(disp.Dispatch(job, i, steps), L"in-flight lane chunk up to kernel step 0");
			Assert::AreEqual(1, kernel->steps, L"precondition: step 0 executed once on lane");

			for (uint32_t i = tapAndExtend + 1u; i < steps; ++i)
				Assert::IsTrue(disp.Dispatch(job, i, steps), L"deferred takeover remaining lane chunks");
			Assert::AreEqual(7, kernel->steps, L"deferred takeover ran all 7 kernel steps exactly ONCE (zero step-0 replay)");
			Assert::IsTrue(disp.BlitRingToLive(kP10GrainSplit, 0, 0), L"BlitRingToLive must succeed");

			const VpLaneProducts::GpuProductTextures* tex = disp.TexturesOf(kP10GrainSplit);
			Assert::IsNotNull(tex);
			const std::vector<float> ringOut = Download<float>(gpu, tex->Ring(0, 0), 4);
			const std::vector<float> liveTakeoverOut = Download<float>(gpu, tex->Live(0, 0), 4);
			Assert::IsTrue(ringOut.size() == liveTakeoverOut.size() &&
				std::memcmp(ringOut.data(), liveTakeoverOut.data(), ringOut.size() * sizeof(float)) == 0,
				L"BlitRingToLive must copy Ring -> Live bit-for-bit identically");

			// 2. Same-input negative control: naive DispatchLive on the same frame re-runs all 7 steps (14 total = duplicate U1).
			Assert::IsTrue(disp.DispatchLive(n, 42u, 0, Header(), 0u), L"negative control: naive DispatchLive succeeds");
			Assert::AreEqual(14, kernel->steps, L"negative control: naive DispatchLive duplicates all 7 kernel steps");

			// 3. Cancellation unpin safety: partial job cancelled via OnJobCancelled leaves dispatcher healthy.
			LaneJobContext cancelJob = job;
			cancelJob.seq = 43u;
			const SourceFrameView view43 = ViewOf(codes, int(d.width), int(d.height), 43u);
			cancelJob.source = &view43;
			Assert::IsTrue(disp.Dispatch(cancelJob, 0u, steps));
			disp.OnJobCancelled(kP10GrainSplit, 43u);
			Assert::IsTrue(disp.DispatchLive(n, 44u, 0, Header(), 0u), L"dispatcher remains healthy after OnJobCancelled");
		}
	};

	TEST_CLASS(SkeletonDispatcherCostTests)
	{
	public:
		// Pure CPU: the cost record adds every pass of a frame (P10 = five passes), keeps the worst pass and the worst frame,
		// and the status text is empty until a frame has been timed.
		TEST_METHOD(ProductCostAddsEveryPassOfAFrame)
		{
			Vpv::Skeleton::GpuProductCost cost;
			Assert::IsTrue(Vpv::Skeleton::FormatCostLine("P10 grain split", cost).empty(), L"no line before the first timed frame");
			for (int f = 0; f < 4; ++f)
			{
				cost.NoteFrameDone();
				// five passes of 1.0, 0.5, 0.5, 0.5 and 0.5 ms (one of them 2.0 ms in frame 2)
				cost.NoteResult(f == 2 ? 2000000u : 1000000u);
				for (int p = 0; p < 4; ++p)
					cost.NoteResult(500000u);
				cost.NotePoll();
			}
			Assert::IsTrue(cost.frames == 4 && cost.timedFrames == 4 && cost.results == 20, L"counts written");
			Assert::IsTrue(cost.totalNs == 3u * 3000000u + 4000000u, L"sums every pass, not the last one");
			Assert::IsTrue(cost.maxPassNs == 2000000u, L"worst single pass");
			Assert::IsTrue(std::fabs(cost.MeanFrameMs() - 13.0 / 4.0) < 1.0e-9, L"mean ms per frame over all passes");
			Assert::IsTrue(std::fabs(cost.MaxPassMs() - 2.0) < 1.0e-9, L"worst pass ms");
			const std::string line = Vpv::Skeleton::FormatCostLine("P10 grain split", cost);
			Assert::IsTrue(line.find("P10 grain split") != std::string::npos && line.find("3.25 ms/frame") != std::string::npos, L"status text");
		}

		// Team 5 #2: ComputeRequiredTapSlots matches formula, flags exceedsMax > kMaxTapRing, guards SIZE_MAX overflow,
		// and returns kTapRing when gapAhead == false.
		BEGIN_TEST_METHOD_ATTRIBUTE(ComputeRequiredTapSlots_Grid_MatchesFormulaAndFlagsExceedsMax)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ComputeRequiredTapSlots_Grid_MatchesFormulaAndFlagsExceedsMax)
		{
			using SD = Vpv::Skeleton::SkeletonGpuDispatcher;
			constexpr size_t kTap = SD::kTapRing;         // 3
			constexpr size_t kMax = SD::kMaxTapRing;      // 7
			constexpr size_t kMargin = SD::kLiveTapMargin; // 1

			// Grid over (R, L), q, history matching ProductGraph.cpp:389 lower bound.
			for (size_t R : { size_t(0), size_t(1) })
			{
				for (size_t L : { size_t(0), size_t(1), size_t(2) })
				{
					for (size_t q : { size_t(0), size_t(1) })
					{
						for (size_t hist : { size_t(0), size_t(1), size_t(2) })
						{
							const size_t maxGpuRing = hist + kMargin + R + L + q;
							const size_t expectRaw = (std::max<size_t>)(kTap, kMargin + maxGpuRing);
							const bool expectExceeds = expectRaw > kMax;
							const SD::TapSlotRequirement req = SD::ComputeRequiredTapSlots(true, maxGpuRing);
							Assert::AreEqual(expectRaw, req.raw);
							Assert::AreEqual(expectExceeds ? kMax : expectRaw, req.slots);
							Assert::AreEqual(expectExceeds, req.exceedsMax);
						}
					}
				}
			}

			// Derived contract: normal 5-frame cinema playback (L=4, R=0..1 -> maxGpuRing 7..8) and full
			// VpSkeleton::kAheadCeiling (L=6, R=2 -> maxGpuRing 11) MUST NOT clamp the tap ring.
			{
				const auto cinemaR0 = SD::ComputeRequiredTapSlots(true, 7u);
				Assert::IsTrue(cinemaR0.raw == 8u && cinemaR0.slots == 8u && !cinemaR0.exceedsMax,
					L"5-frame cinema playback (L=4, R=0, maxGpuRing=7 -> 8 taps) must not clamp");
				const auto cinemaR1 = SD::ComputeRequiredTapSlots(true, 8u);
				Assert::IsTrue(cinemaR1.raw == 9u && cinemaR1.slots == 9u && !cinemaR1.exceedsMax,
					L"5-frame cinema playback (L=4, R=1, maxGpuRing=8 -> 9 taps) must not clamp");
				const auto ceilingR2 = SD::ComputeRequiredTapSlots(true, kMax - 1u);
				Assert::IsTrue(ceilingR2.raw == kMax && ceilingR2.slots == kMax && !ceilingR2.exceedsMax,
					L"kAheadCeiling boundary (maxGpuRing == kMaxTapRing - 1) must fit without clamping");
				// Negative control: maxGpuRing >= kMaxTapRing MUST clamp visibly (exceedsMax == true).
				const auto overMax = SD::ComputeRequiredTapSlots(true, kMax);
				Assert::IsTrue(overMax.raw == kMax + 1u && overMax.slots == kMax && overMax.exceedsMax,
					L"negative control: maxGpuRing == kMaxTapRing must flag exceedsMax and clamp to kMaxTapRing");
			}

			// Overflow guard.
			{
				const auto rMax = SD::ComputeRequiredTapSlots(true, (std::numeric_limits<size_t>::max)());
				Assert::IsTrue(rMax.exceedsMax && rMax.slots == kMax);
			}

			// Negative control: gapAhead == false ignores large maxGpuRing and stays at kTapRing.
			{
				const auto rNoGap = SD::ComputeRequiredTapSlots(false, 10u);
				Assert::IsTrue(rNoGap.raw == kTap && rNoGap.slots == kTap && !rNoGap.exceedsMax);
			}
		}
	};

	TEST_CLASS(SkeletonDispatcherWaveRegressionWarpTests)
	{
	public:
		// Team 1 (primary runtime Red-Green proof): with queue depth >= 2 ahead of renderSeq_,
		// P12(1) runs ahead into SlotState::Published (awaiting seal). P12(2) MUST wait at the real
		// SkeletonModule begin-gate law (ReadOf + IsPublishedAwaitingSeal) instead of resetting unsmoothed,
		// and once OnRenderStart(1) seals P12(1) to Ring, P12(2) dispatches with LastUsedPrev() == true.
		BEGIN_TEST_METHOD_ATTRIBUTE(AheadP12WaitsForUnsealedPredecessorAndSmoothesOnceSealed)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(AheadP12WaitsForUnsealedPredecessorAndSmoothesOnceSealed)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create libplacebo WARP device");
			pl_gpu gpu = fixture.Gpu();

			const Dims dims{ 320, 768 };
			const Registry reg = VpLaneProducts::TapFormProducts(SkeletonProducts(true));
			ConsumerDecl consumer;
			consumer.id = 1;
			AddConsume(consumer, kP12LightLevel);
			GraphSettings gs;
			gs.dims = dims;
			gs.queueDepth = 6;
			gs.laneLead = 2;
			CardProfile card;
			card.vramBudgetBytes = 4ull << 30;
			card.vramUsageBytes = 0;
			card.systemRamFreeBytes = 8ull << 30;
			card.measured = true;
			TierInput tier;
			tier.framePeriodMs = 20.0;
			LaneSettings laneSettings;
			laneSettings.mode = LaneSettings::Mode::On;

			SkeletonGpuDispatcher disp(gpu, true);
			Assert::IsTrue(disp.Valid());
			auto* p10Kernel = new VpLaneProducts::GrainSplitKernel(GrainSplit::Storage::Compact);
			auto* p11Kernel = new VpLaneProducts::RegionStatsKernel();
			auto* p12Kernel = new VpLaneProducts::LightLevelKernel();
			p12Kernel->SetFrameRate(50.0);
			disp.AddKernel(std::unique_ptr<VpLaneProducts::IProductKernel>(p10Kernel));
			disp.AddKernel(std::unique_ptr<VpLaneProducts::IProductKernel>(p11Kernel));
			disp.AddKernel(std::unique_ptr<VpLaneProducts::IProductKernel>(p12Kernel));

			VpIndicator::Indicator ind(1u, 64u);
			std::atomic<uint64_t> clockUs{ 100000u };
			AnalysisLane lane(&ind, [&clockUs]() { return clockUs.fetch_add(100u) + 100u; });
			VpLaneProducts::HalfLumaProducer p1([&clockUs]() { return clockUs.fetch_add(10u) + 10u; });
			VpLaneProducts::SourceStatsProducer p4(dims, [&clockUs]() { return clockUs.fetch_add(10u) + 10u; });
			lane.RegisterProducer(&p1);
			lane.RegisterProducer(&p4);
			lane.RegisterCpuLiveCompute(kP1HalfLuma,
				[](const Node&, const SourceFrameView* v, const std::array<const uint8_t*, kMaxInputs>&, uint8_t* dst, size_t n) {
					return v != nullptr && VpLaneProducts::ComputeHalfLuma(*v, dst, n);
				});
			lane.RegisterCpuLiveCompute(kP4SourceStats,
				[dims](const Node&, const SourceFrameView*, const std::array<const uint8_t*, kMaxInputs>& in, uint8_t* dst, size_t n) {
					return in[0] != nullptr && VpLaneProducts::ComputeSourceStats(in[0], dims, dst, n);
				});

			std::atomic<uint64_t> pendingAsNone{ 0 };
			auto makeJob = [&](ProductId pid) {
				auto job = std::make_unique<VpLaneProducts::GpuComputeLaneJob>(
					VpLaneProducts::GpuComputeLaneJob::FixedStepsTag(), pid, &disp,
					[]() { return 0.05; }, VpLaneProducts::StepsFor(pid, dims));
				return job;
			};
			auto job10 = makeJob(kP10GrainSplit);
			auto job11 = makeJob(kP11RegionBlockStats);
			auto job12 = makeJob(kP12LightLevel);
			std::atomic<bool> entranceDriven{ true };
			VpLaneProducts::WireLightLevelGates(*job12, &lane,
				[&disp]() { return disp.Available(kP12LightLevel); },
				&pendingAsNone, &entranceDriven);
			lane.RegisterProducer(job10.get());
			lane.RegisterProducer(job11.get());
			lane.RegisterProducer(job12.get());
			lane.SetGpuDispatcher(&disp);
			lane.SetGpuLiveDeferred(true);
			disp.SetLane(&lane);
			const std::vector<ConsumerDecl> consumers{ consumer };
			struct UnwireGuard {
				AnalysisLane* l; SkeletonGpuDispatcher* d; pl_gpu g;
				const Registry* reg; const std::vector<ConsumerDecl>* c; const GraphSettings* gs; const CardProfile* card; const TierInput* tier;
				~UnwireGuard() {
					l->Configure(LaneSettings{}, *reg, *c, *gs, *card, *tier, 0, false);
					l->SetGpuDispatcher(nullptr);
					d->SetLane(nullptr);
					d->Release();
					pl_gpu_finish(g);
				}
			} guard{ &lane, &disp, gpu, &reg, &consumers, &gs, &card, &tier };

			lane.Configure(laneSettings, reg, consumers, gs, card, tier, 0u, false);
			const std::shared_ptr<LaneState> st = lane.State();
			Assert::IsNotNull(st.get());
			Assert::IsTrue(disp.Configure(st->graph, reg, st->plan, dims), L"disp.Configure");

			const std::vector<uint16_t> codes = Codes(int(dims.width), int(dims.height), 123u);
			auto viewAt = [&](uint64_t seq) { return ViewOf(codes, int(dims.width), int(dims.height), seq); };
			auto pump = [&]() {
				for (int i = 0; i < 20000; ++i)
					if (!lane.StepWorker(Backend::Ofa, 1000) && !lane.StepWorker(Backend::Cpu, 1000))
						return;
				Assert::Fail(L"pump did not settle");
			};

			// 1. Seal frame 0 and run deferred live fills so P12(0) is readable.
			lane.OnSourceFrame(viewAt(0));
			lane.OnSourceFrame(viewAt(1));
			lane.OnSourceFrame(viewAt(2));
			pump();
			lane.OnRenderStart(0, 4000);
			lane.RunDeferredLive(0);

			// 2. First gap runs P12(1) ahead (zero live-fill regression at renderSeq_ + 1).
			const uint64_t chunksBeforeGap1 = disp.Stats().laneChunks;
			lane.OnPostSubmitGap(clockUs.load() + 500000u);
			Assert::IsTrue(disp.Stats().laneChunks > chunksBeforeGap1, L"gap 1 must advance ahead lane work");
			const int idx12 = st->IndexOf(kP12LightLevel);
			Assert::IsTrue(idx12 >= 0);
			Assert::IsTrue(st->table->At(size_t(idx12)).StateOf(1) == SlotState::Published,
				L"guard: P12(1) must be Published awaiting seal");
			Assert::IsTrue(lane.ReadOf(kP12LightLevel, 1).state == AnalysisLane::ProductRead::None,
				L"guard: ReadOf(P12, 1) returns None while unsealed");
			Assert::IsTrue(lane.IsPublishedAwaitingSeal(kP12LightLevel, 1),
				L"guard: IsPublishedAwaitingSeal(P12, 1) is true");

			// 3. Second gap with P12(1) still unsealed MUST hold P12(2) at the begin gate (zero smoothing reset).
			const uint64_t chunksAfterP12_1 = disp.Stats().laneChunks;
			lane.OnPostSubmitGap(clockUs.load() + 500000u);
			Assert::AreEqual(chunksAfterP12_1, disp.Stats().laneChunks,
				L"P12(2) must not dispatch while P12(1) is Published awaiting seal");
			Assert::IsTrue(st->table->At(size_t(idx12)).StateOf(2) == SlotState::Empty);
			Assert::AreEqual(uint64_t(0), pendingAsNone.load(),
				L"awaiting-seal wait must not increment skeleton_gpu_light_pending");

			// 4. Seal frame 1 -> P12(1) becomes Ring -> P12(2) runs and smooths with LastUsedPrev() == true.
			lane.OnRenderStart(1, 4000);
			Assert::IsTrue(lane.ReadOf(kP12LightLevel, 1).state == AnalysisLane::ProductRead::Ring);
			lane.OnPostSubmitGap(clockUs.load() + 500000u);
			Assert::IsTrue(disp.Stats().laneChunks > chunksAfterP12_1,
				L"P12(2) must dispatch once P12(1) is sealed");
			Assert::IsTrue(st->table->At(size_t(idx12)).StateOf(2) == SlotState::Published,
				L"P12(2) published after P12(1) seal");
			Assert::IsTrue(p12Kernel->LastUsedPrev(),
				L"P12(2) must smooth against sealed P12(1)");
			bool foundSmoothing = false;
			for (const FallbackCatalog::Decision& d : p12Kernel->Fallbacks())
				if (d.id == "light_level_smoothing")
				{
					foundSmoothing = true;
					Assert::IsFalse(d.engaged, L"light_level_smoothing must stay released");
				}
			Assert::IsTrue(foundSmoothing, L"light_level_smoothing decision must be present");
		}

		// Wave 2 Deep Sweep C-#3: BlitRingToLive must validate ALL terms before blitting ANY term.
		// With valid term 0 and non-blittable term 1, 0 pl_tex_blit and 0 OnSlotBlitted calls must occur,
		// and Live(0, 0) must keep its sentinel value untouched.
		BEGIN_TEST_METHOD_ATTRIBUTE(BlitRingToLive_TwoTermInvalidSecondTerm_ZeroBlitsAndAtomic)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(BlitRingToLive_TwoTermInvalidSecondTerm_ZeroBlitsAndAtomic)
		{
			struct TrackingTwoTermKernel : public VpLaneProducts::IProductKernel
			{
				int blitted = 0;
				ProductId Product() const override { return kP10GrainSplit; }
				ProductTexLayout Layout(Dims) const override
				{
					ProductTexLayout l;
					TexTerm a; a.shift = 0; a.fmt = TexFormat::RGBA32F;
					TexTerm b; b.shift = 4; b.fmt = TexFormat::RGBA32F;
					l.terms.push_back(a);
					l.terms.push_back(b);
					return l;
				}
				uint32_t Steps(Dims) const override { return 1; }
				bool NeedsTap() const override { return false; }
				bool Step(VpLaneProducts::KernelContext&, uint32_t) override { return true; }
				void OnSlotBlitted(size_t, const void*, const void*) override { ++blitted; }
				void Release(pl_gpu) override {}
			};

			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create libplacebo WARP device");
			pl_gpu gpu = fixture.Gpu();
			SkeletonGpuDispatcher disp(gpu, true);
			auto* kernel = new TrackingTwoTermKernel();
			disp.AddKernel(std::unique_ptr<VpLaneProducts::IProductKernel>(kernel));
			const Dims d{ 32, 32 };
			Setup s(d);
			Assert::IsTrue(disp.Configure(s.graph, s.reg, s.plan, d));

			const VpLaneProducts::GpuProductTextures* tex = disp.TexturesOf(kP10GrainSplit);
			Assert::IsNotNull(tex);
			Assert::AreEqual(size_t(2), tex->TermCount());

			// Seed Ring(0, 0) with 7.0f and Live(0, 0) with sentinel 1.0f via blit staging
			// (product textures from GpuTexBackend are created with host_writable = false).
			auto uploadFill = [&](pl_tex t, float val) {
				std::vector<float> buf(size_t(t->params.w) * size_t(t->params.h) * 4u, val);
				pl_tex_params stp{};
				stp.w = t->params.w;
				stp.h = t->params.h;
				stp.format = t->params.format;
				stp.blit_src = true;
				stp.initial_data = buf.data();
				ScopedPlTex staging(gpu, pl_tex_create(gpu, &stp));
				Assert::IsNotNull(staging.tex, L"staging texture creation failed");
				Assert::IsTrue(t->params.blit_dst, L"target product texture must support blit_dst");
				pl_tex_blit_params bp{};
				bp.src = staging.tex;
				bp.dst = t;
				bp.src_rc = { 0, 0, 0, stp.w, stp.h, 1 };
				bp.dst_rc = { 0, 0, 0, t->params.w, t->params.h, 1 };
				bp.sample_mode = PL_TEX_SAMPLE_NEAREST;
				pl_tex_blit(gpu, &bp);
			};
			uploadFill(tex->Ring(0, 0), 7.0f);
			uploadFill(tex->Live(0, 0), 1.0f);

			// Corrupt term 1's blit_src flag so term 0 is valid and term 1 fails validation.
			const pl_tex term1Src = tex->Ring(0, 1);
			const bool savedBlitSrc = term1Src->params.blit_src;
			const_cast<pl_tex_params&>(term1Src->params).blit_src = false;
			struct RestoreFlag { pl_tex t; bool v; ~RestoreFlag() { const_cast<pl_tex_params&>(t->params).blit_src = v; } } restore{ term1Src, savedBlitSrc };

			Assert::IsFalse(disp.BlitRingToLive(kP10GrainSplit, 0, 0),
				L"BlitRingToLive must fail when term 1 is non-blittable");
			Assert::AreEqual(0, kernel->blitted,
				L"C-#3: term 0 must NOT trigger OnSlotBlitted when term 1 fails validation");
			const std::vector<float> liveAfter = Download<float>(gpu, tex->Live(0, 0), 4);
			Assert::AreEqual(1.0f, liveAfter[0], 0.0f,
				L"C-#3: Live(0, 0) must remain untouched (1.0f) when term 1 fails validation");

			// Negative control: restoring term 1's blit_src lets both terms blit atomically.
			const_cast<pl_tex_params&>(term1Src->params).blit_src = savedBlitSrc;
			Assert::IsTrue(disp.BlitRingToLive(kP10GrainSplit, 0, 0));
			Assert::AreEqual(2, kernel->blitted, L"negative control: valid 2-term blit notifies both terms");
			const std::vector<float> liveValid = Download<float>(gpu, tex->Live(0, 0), 4);
			Assert::AreEqual(7.0f, liveValid[0], 0.0f);
		}
	};
}
