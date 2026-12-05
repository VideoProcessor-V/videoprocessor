// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// 70b G1: the skeleton's render-thread GPU dispatcher on the libplacebo WARP device (TargetLutGpuFixture; WARP unless
// VP_TEST_GPU=hardware): the tap plane carries all 1024 10-bit codes exactly, the extend pass equals the CPU
// RegionEvidence::ExtendPicture, the product textures equal the declaration, releases are deferred and counted, and the
// lane form (tap bands, extend, kernel steps) equals the live form texel for texel.
#include "pch.h"
#include <VP-V/tests/VpLutGpuTestSupport.h>
#include <VP-V/core/ProductGraph.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/modules/control/skeleton/gpu/GpuProductCost.h>
#include <VP-V/modules/control/skeleton/gpu/OwnerGpuDevice.h>
#include <VP-V/modules/control/skeleton/gpu/SkeletonGpuDispatcher.h>
#include <VP-V/modules/input/capture/SourcePlanes.h>
#include <VP-V/modules/input/source_analysis/lane/LaneGpuGrainKernel.h>
#include <VP-V/modules/input/source_analysis/lane/LaneGpuProducts.h>
#include <VP-V/modules/repair/grain_split/GrainLevelGpu.h>
#include <VP-V/modules/repair/grain_split/GrainSplitVariantOwner.h>

#include <libplacebo/dispatch.h>
#include <libplacebo/shaders/custom.h>

#include <algorithm>
#include <cmath>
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
			pl_tex tap = ReadableR16(gpu, w, h);
			std::vector<uint16_t> scratch;
			Assert::IsTrue(VpLaneProducts::UploadTapRows(gpu, tap, ViewOf(codes, w, h, 1), 0, 2, scratch), L"band 0");
			Assert::IsTrue(VpLaneProducts::UploadTapRows(gpu, tap, ViewOf(codes, w, h, 1), 2, 4, scratch), L"band 1");
			const std::vector<uint16_t> raw = Download<uint16_t>(gpu, tap, 1);
			for (size_t i = 0; i < raw.size(); ++i)
				Assert::IsTrue(raw[i] == uint16_t(codes[i] << 6), L"tap = code << 6");

			pl_tex out = nullptr;
			{
				pl_tex_params tp{};
				tp.w = w;
				tp.h = h;
				tp.format = PlTexBackend::FindFormat(gpu, TexFormat::RGBA32F);
				tp.storable = true;
				tp.sampleable = true;
				tp.host_readable = true;
				out = pl_tex_create(gpu, &tp);
			}
			pl_dispatch dispatch = pl_dispatch_create(gpu->log, gpu);
			Assert::IsTrue(Pass(dispatch,
				"ivec2 p = ivec2(gl_GlobalInvocationID.xy);\n"
				"if (p.x >= 256 || p.y >= 4) return;\n"
				"imageStore(t_dst, p, vec4(floor(texelFetch(t_src, p, 0).x * 65535.0 + 0.5) / 64.0, 0.0, 0.0, 1.0));\n",
				tap, out, w, h), L"reader pass");
			const std::vector<float> back = Download<float>(gpu, out, 4);
			for (size_t i = 0; i < codes.size(); ++i)
				Assert::IsTrue(back[i * 4] == float(codes[i]), L"the code comes back exactly");
			pl_dispatch_destroy(&dispatch);
			pl_tex_destroy(gpu, &out);
			pl_tex_destroy(gpu, &tap);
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
			pl_tex tap = ReadableR16(gpu, w, h);
			pl_tex ext = ReadableR16(gpu, w, h);
			std::vector<uint16_t> scratch;
			Assert::IsTrue(VpLaneProducts::UploadTapRows(gpu, tap, ViewOf(codes, w, h, 1), 0, uint32_t(h), scratch), L"upload");
			pl_dispatch dispatch = pl_dispatch_create(gpu->log, gpu);
			const RegionEvidence::Rect rects[3] = { { 8, 6, 80, 50 }, { 0, 0, w, h }, { 0, 20, w, 30 } };
			for (const RegionEvidence::Rect& r : rects)
			{
				Assert::IsTrue(VpLaneProducts::ExtendTap(dispatch, tap, ext, r), L"extend pass");
				const std::vector<uint16_t> got = Download<uint16_t>(gpu, ext, 1);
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
			pl_dispatch_destroy(&dispatch);
			pl_tex_destroy(gpu, &ext);
			pl_tex_destroy(gpu, &tap);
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

				SkeletonGpuDispatcher disp(gpu, true);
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
				out.fallbacks = disp.Fallbacks().size();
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
			Assert::AreEqual(size_t(0), control.fallbacks, L"negative control: no fallback");
			Assert::AreEqual(812.0f, control.slot9, 0.0f, L"negative control: slot 9 carried by the blit");

			const CarryResult nonBlit = runCarry(true);
			Assert::IsFalse(nonBlit.configured, L"Rule 4 [H1]: a non-blittable carried slot fails the Configure");
			const std::pair<ProductId, uint64_t> p10Seq9(kP10GrainSplit, 9u);
			const bool namesSeq9 = std::find(nonBlit.uncarried.begin(), nonBlit.uncarried.end(), p10Seq9) != nonBlit.uncarried.end();
			Assert::IsTrue(namesSeq9, L"Rule 4 [H1]: the uncarried list names P10 seq 9");
			Assert::IsTrue(nonBlit.fallbacks > 0u, L"Rule 4 [H1]: the refusal is a visible Fallbacks entry");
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
	};
}
