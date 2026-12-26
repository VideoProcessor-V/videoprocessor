// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// 70b G2: the P10 grain-split kernel (GrainSplitKernel) on the libplacebo WARP device (TargetLutGpuFixture; WARP unless
// VP_TEST_GPU=hardware): the seven kernel steps equal Splitter::Compute byte for byte (Full and Compact), the lane form
// through the SkeletonGpuDispatcher equals the live form, the produced Frame passes / fails CheckFit as it must, and the
// Full pass text is pinned by its FNV-1a fingerprint.
#include "pch.h"
#include <VP-V/tests/VpLutGpuTestSupport.h>
#include <VP-V/core/ProductGraph.h>
#include <VP-V/modules/control/skeleton/gpu/SkeletonGpuDispatcher.h>
#include <VP-V/modules/input/source_analysis/lane/LaneGpuGrainKernel.h>
#include <VP-V/modules/repair/grain_split/GrainSplitVariantOwner.h>

#include <libplacebo/dispatch.h>

#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

namespace VideoProcessorTest
{
	namespace
	{
		using namespace VpSkeleton;
		using Vpv::Skeleton::SkeletonGpuDispatcher;
		using GrainSplit::Storage;

		pl_tex MakeTex(pl_gpu gpu, TexFormat f, int w, int h, bool hostWritable)
		{
			pl_tex_params tp{};
			tp.w = w;
			tp.h = h;
			tp.format = PlTexBackend::FindFormat(gpu, f);
			tp.sampleable = true;
			tp.storable = true;
			tp.host_writable = hostWritable;
			tp.host_readable = true;
			Assert::IsNotNull(tp.format, L"no texture format");
			pl_tex t = pl_tex_create(gpu, &tp);
			Assert::IsNotNull(t, L"cannot create the texture");
			return t;
		}

		std::vector<uint8_t> Bytes(pl_gpu gpu, pl_tex tex)
		{
			std::vector<uint8_t> v(size_t(tex->params.w) * tex->params.h * tex->params.format->texel_size);
			pl_tex_transfer_params d{};
			d.tex = tex;
			d.ptr = v.data();
			Assert::IsTrue(pl_tex_download(gpu, &d), L"download failed");
			return v;
		}

		std::vector<uint16_t> Codes(int w, int h, uint32_t seed)
		{
			std::vector<uint16_t> v(size_t(w) * h);
			for (size_t i = 0; i < v.size(); ++i)
			{
				seed = seed * 1664525u + 1013904223u;
				const int x = int(i % size_t(w));
				v[i] = uint16_t(200 + (x * 600) / w + int((seed >> 8) % 41u) - 20);   // a ramp with grain-like noise, inside 64..940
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
			Registry reg = VpLaneProducts::TapFormProducts(SkeletonProducts());
			Graph graph;
			TierPlan plan;
			Dims dims;
			explicit Setup(Dims d) : dims(d)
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

		// Output textures in the kernel's layout term order, host readable.
		std::vector<pl_tex> MakeOutputs(pl_gpu gpu, const ProductTexLayout& layout, Dims dims)
		{
			std::vector<pl_tex> v;
			for (const TexTerm& t : layout.terms)
			{
				const uint32_t w = t.absW ? t.absW : (dims.width + (1u << t.shift) - 1u) >> t.shift;
				const uint32_t h = t.absH ? t.absH : (dims.height + (1u << t.shift) - 1u) >> t.shift;
				v.push_back(MakeTex(gpu, t.fmt, int(w), int(h), false));
			}
			return v;
		}

		struct ScopedPlDispatch
		{
			pl_dispatch dispatch = nullptr;
			explicit ScopedPlDispatch(pl_dispatch d) : dispatch(d) {}
			~ScopedPlDispatch() { if (dispatch) pl_dispatch_destroy(&dispatch); }
			ScopedPlDispatch(const ScopedPlDispatch&) = delete;
			ScopedPlDispatch& operator=(const ScopedPlDispatch&) = delete;
		};

		struct ScopedPlTex
		{
			pl_gpu gpu = nullptr;
			pl_tex tex = nullptr;
			ScopedPlTex(pl_gpu g, pl_tex t) : gpu(g), tex(t) {}
			~ScopedPlTex() { if (gpu && tex) pl_tex_destroy(gpu, &tex); }
			ScopedPlTex(const ScopedPlTex&) = delete;
			ScopedPlTex& operator=(const ScopedPlTex&) = delete;
		};

		struct ScopedPlTexVec
		{
			pl_gpu gpu = nullptr;
			std::vector<pl_tex> texs;
			ScopedPlTexVec(pl_gpu g, std::vector<pl_tex> v) : gpu(g), texs(std::move(v)) {}
			~ScopedPlTexVec() { if (gpu) for (pl_tex& t : texs) if (t) pl_tex_destroy(gpu, &t); }
			ScopedPlTexVec(const ScopedPlTexVec&) = delete;
			ScopedPlTexVec& operator=(const ScopedPlTexVec&) = delete;
		};

		template <typename T>
		struct ScopedGpuRelease
		{
			T& obj;
			pl_gpu gpu = nullptr;
			ScopedGpuRelease(T& o, pl_gpu g) : obj(o), gpu(g) {}
			~ScopedGpuRelease() { if (gpu) obj.Release(gpu); }
			ScopedGpuRelease(const ScopedGpuRelease&) = delete;
			ScopedGpuRelease& operator=(const ScopedGpuRelease&) = delete;
		};
	}

	TEST_CLASS(LaneGpuGrainKernelWarpTests)
	{
	public:
		// The kernel's seven steps record Splitter::Compute's dispatches: every output term is byte-identical, in the Full
		// layout and in the Compact one.
		BEGIN_TEST_METHOD_ATTRIBUTE(KernelStepLoopEqualsSplitterCompute)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(KernelStepLoopEqualsSplitterCompute)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			ScopedPlDispatch dispatchGuard(pl_dispatch_create(gpu->log, gpu));
			pl_dispatch dispatch = dispatchGuard.dispatch;
			const int w = 96, h = 64;
			const Dims dims{ uint32_t(w), uint32_t(h) };
			const std::vector<uint16_t> codes = Codes(w, h, 31u);
			ScopedPlTex planeGuard(gpu, MakeTex(gpu, TexFormat::R16, w, h, true));
			pl_tex plane = planeGuard.tex;
			std::vector<uint16_t> scratch;
			Assert::IsTrue(VpLaneProducts::UploadTapRows(gpu, plane, ViewOf(codes, w, h, 1), 0, uint32_t(h), scratch), L"upload");

			for (Storage storage : { Storage::Full, Storage::Compact })
			{
				VpLaneProducts::GrainSplitKernel kernel(storage);
				ScopedGpuRelease<VpLaneProducts::GrainSplitKernel> kernelRelease(kernel, gpu);
				Assert::IsTrue(kernel.Steps(dims) == 7 && kernel.NeedsTap() && kernel.Product() == kP10GrainSplit, L"kernel shape");
				Assert::IsTrue(kernel.Granted() == storage, L"R16 unorm at codeUnit 64/65535 grants either storage");
				const ProductTexLayout layout = kernel.Layout(dims);
				ScopedPlTexVec viaKernelGuard(gpu, MakeOutputs(gpu, layout, dims));
				std::vector<pl_tex>& viaKernel = viaKernelGuard.texs;
				ScopedPlTexVec viaComputeGuard(gpu, MakeOutputs(gpu, layout, dims));
				std::vector<pl_tex>& viaCompute = viaComputeGuard.texs;

				VpLaneProducts::KernelContext c;
				c.gpu = gpu;
				c.dispatch = dispatch;
				c.id = kP10GrainSplit;
				c.seq = 5;
				c.dims = dims;
				c.extended = plane;
				c.tap = plane;
				for (size_t i = 0; i < viaKernel.size(); ++i)
					c.out[i] = viaKernel[i];
				c.outCount = viaKernel.size();
				for (uint32_t s = 0; s < kernel.Steps(dims); ++s)
					Assert::IsTrue(kernel.Step(c, s), L"kernel step");

				const double scale = GrainSplit::Gpu::LumaSplitScaleForHeight(h);
				const int B = GrainSplit::Gpu::BlockFor(scale);
				GrainSplit::Gpu::Options opt;
				opt.storage = storage;
				opt.seq = 5;
				opt.targets.split = viaCompute[0];
				if (storage == Storage::Compact)
				{
					opt.targets.splitB = viaCompute[1];
					opt.targets.blocks = viaCompute[2];
				}
				else
					opt.targets.blocks = viaCompute[1];
				GrainSplit::Gpu::Splitter splitter;
				ScopedGpuRelease<GrainSplit::Gpu::Splitter> splitterRelease(splitter, gpu);
				Assert::IsTrue(splitter.Compute(gpu, dispatch, plane, 0, VpLaneProducts::GrainSplitKernel::CodeUnit(), scale, B,
					GrainSplit::Params(), opt), L"Splitter::Compute");

				for (size_t t = 0; t < viaKernel.size(); ++t)
				{
					const std::vector<uint8_t> a = Bytes(gpu, viaKernel[t]);
					const std::vector<uint8_t> b = Bytes(gpu, viaCompute[t]);
					Assert::IsTrue(a.size() == b.size() && std::memcmp(a.data(), b.data(), a.size()) == 0,
						L"step loop == Compute, byte for byte, every term");
				}
				const GrainSplit::Gpu::Frame& kf = kernel.LastFrame(false);
				const GrainSplit::Gpu::Frame& cf = splitter.Out();
				Assert::IsTrue(kf.w == cf.w && kf.h == cf.h && kf.B == cf.B && kf.bw == cf.bw && kf.bh == cf.bh && kf.scale == cf.scale &&
					kf.codeUnit == cf.codeUnit && kf.storage == cf.storage && kf.seq == cf.seq && kf.version == cf.version, L"same Frame stamps");
			}
		}

		// The lane form (tap bands, extend, seven kernel steps, one Dispatch each) equals the live form (DispatchLive), every
		// term byte for byte; the Frame the kernel produced fits its plane and is refused when it does not.
		BEGIN_TEST_METHOD_ATTRIBUTE(LaneFormEqualsLiveFormAndFrameFits)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LaneFormEqualsLiveFormAndFrameFits)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			SkeletonGpuDispatcher disp(gpu, true);
			VpLaneProducts::GrainSplitKernel* kernel = new VpLaneProducts::GrainSplitKernel();
			disp.AddKernel(std::unique_ptr<VpLaneProducts::IProductKernel>(kernel));
			const Dims d{ 320, 768 };
			Setup s(d);
			{ const bool cfgOk = disp.Configure(s.graph, s.reg, s.plan, d); std::string why = disp.LastError(); for (const FallbackCatalog::Decision& fd : disp.Fallbacks()) if (fd.engaged) why += " | " + fd.id + ": " + fd.reason; Assert::IsTrue(cfgOk, (L"configure: " + std::wstring(why.begin(), why.end())).c_str()); }
			const std::vector<uint16_t> codes = Codes(int(d.width), int(d.height), 77u);
			const SourceFrameView view = ViewOf(codes, int(d.width), int(d.height), 7);
			const Node& n = s.P10();

			LaneJobContext job;
			job.node = &n;
			job.seq = 7;
			job.ringSlot = 0;
			job.source = &view;
			const uint32_t steps = VpLaneProducts::StepsFor(kP10GrainSplit, d);
			Assert::IsTrue(steps == VpLaneProducts::TapBands(d) + 1u + 7u, L"bands + extend + 7 (unit 5 REDUCE)");
			for (uint32_t i = 0; i < steps; ++i)
				Assert::IsTrue(disp.Dispatch(job, i, steps), L"lane chunk");
			disp.SetLiveSourceForTesting([&codes, d](uint64_t seq, SourceFrameView* out) {
				*out = ViewOf(codes, int(d.width), int(d.height), seq);
				return true;
			});
			Assert::IsTrue(disp.DispatchLive(n, 8, 0, Header(), 0u), L"live fill");

			const VpLaneProducts::GpuProductTextures* tex = disp.TexturesOf(kP10GrainSplit);
			const ProductTexLayout layout = kernel->Layout(d);
			for (size_t t = 0; t < layout.terms.size(); ++t)
			{
				const std::vector<uint8_t> lane = Bytes(gpu, tex->Ring(0, t));
				const std::vector<uint8_t> live = Bytes(gpu, tex->Live(0, t));
				Assert::IsTrue(!lane.empty() && lane.size() == live.size() && std::memcmp(lane.data(), live.data(), lane.size()) == 0,
					L"lane == live, bit for bit, every term");
			}

			const int w = int(d.width), h = int(d.height), B = RegionEvidence::BlockSizeFor(h);
			const double scale = double(B) / 16.0, cu = VpLaneProducts::GrainSplitKernel::CodeUnit();
			const GrainSplit::Gpu::Frame& lf = kernel->LastFrame(false);
			const GrainSplit::Gpu::Frame& vf = kernel->LastFrame(true);
			Assert::IsTrue(lf.seq == 7 && vf.seq == 8, L"each form stamps its own frame");
			Assert::IsTrue(lf.split == tex->Ring(0, 0) && vf.split == tex->Live(0, 0), L"the Frame points at the slot textures");
			using GrainSplit::Gpu::FitResult;
			using GrainSplit::Gpu::CheckFit;
			Assert::IsTrue(CheckFit(&lf, w, h, B, scale, cu, 0) == FitResult::Fits, L"lane Frame fits");
			Assert::IsTrue(CheckFit(&lf, w, h, B, scale, cu, 0, 7) == FitResult::Fits, L"lane Frame fits its frame");
			Assert::IsTrue(CheckFit(&vf, w, h, B, scale, cu, 0, 8) == FitResult::Fits, L"live Frame fits");
			Assert::IsTrue(CheckFit(&lf, w + 1, h, B, scale, cu, 0) == FitResult::WrongSize, L"another width: WrongSize");
			Assert::IsTrue(CheckFit(&lf, w, h, B, scale, cu, 1) == FitResult::WrongSize, L"another component: WrongSize");
			Assert::IsTrue(CheckFit(&lf, w, h, B, scale, 1.0 / 1023.0, 0) == FitResult::WrongSize, L"another code unit: WrongSize");
			Assert::IsTrue(CheckFit(&lf, w, h, B, scale, cu, 0, 99) == FitResult::Stale, L"another frame: Stale");
			const GrainSplit::Gpu::Frame none;
			Assert::IsTrue(CheckFit(&none, w, h, B, scale, cu, 0) == FitResult::Missing, L"no product: Missing");
			// P-GRAIN-FASTPATH: Fallbacks() also lists the "grain split unit6" decision (LaneFallbacksCarryUnit6Entry), so the
			// storage decision is counted by id instead of by the list size.
			size_t storageEntries = 0;
			for (const FallbackCatalog::Decision& fd : kernel->Fallbacks())
				storageEntries += fd.id == "grain split storage" ? 1u : 0u;
			Assert::IsTrue(storageEntries == 1, L"the storage decision is listed");
		}

		// P-GRAIN-FASTPATH proof 1 at the kernel: the lane kernel's own Step (GrainSplitKernel::Step, the steps the dispatcher
		// records) at 3840x2160 takes the Unit-5 32x32 STATS, in the lane form and in the live form, Full and Compact:
		// GrainSplitKernel::LastStatsPath(live) == Whole32. The 4K lane law (B = BlockSizeFor(2160) = 32, scale 2, 4 x 4
		// sub-blocks) is asserted first. Before the fix the `ap32 >= 46` gate refused it (r1 = 6, ap32 = 44): Chunked.
		// Negative control: 1920x1080 (B 16) reports Chunked in both forms.
		BEGIN_TEST_METHOD_ATTRIBUTE(LaneKernel4KTakesWhole32Stats)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LaneKernel4KTakesWhole32Stats)
		{
			using GrainSplit::Gpu::StatsPath;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			ScopedPlDispatch dispatchGuard(pl_dispatch_create(gpu->log, gpu));
			pl_dispatch dispatch = dispatchGuard.dispatch;
			Assert::IsNotNull(dispatch, L"dispatch");

			auto run = [&](int w, int h, Storage storage, StatsPath* lanePath, StatsPath* livePath) {
				const Dims dims{ uint32_t(w), uint32_t(h) };
				const std::vector<uint16_t> codes = Codes(w, h, 41u);
				ScopedPlTex planeGuard(gpu, MakeTex(gpu, TexFormat::R16, w, h, true));
				pl_tex plane = planeGuard.tex;
				std::vector<uint16_t> scratch;
				Assert::IsTrue(VpLaneProducts::UploadTapRows(gpu, plane, ViewOf(codes, w, h, 1), 0, uint32_t(h), scratch), L"upload");
				VpLaneProducts::GrainSplitKernel kernel(storage);
				ScopedGpuRelease<VpLaneProducts::GrainSplitKernel> kernelRelease(kernel, gpu);
				const ProductTexLayout layout = kernel.Layout(dims);
				ScopedPlTexVec outsGuard(gpu, MakeOutputs(gpu, layout, dims));
				std::vector<pl_tex>& outs = outsGuard.texs;
				VpLaneProducts::KernelContext c;
				c.gpu = gpu;
				c.dispatch = dispatch;
				c.id = kP10GrainSplit;
				c.dims = dims;
				c.extended = plane;
				c.tap = plane;
				for (size_t i = 0; i < outs.size(); ++i)
					c.out[i] = outs[i];
				c.outCount = outs.size();
				for (int form = 0; form < 2; ++form)
				{
					c.live = form == 1;
					c.seq = 11 + uint64_t(form);
					for (uint32_t s = 0; s < kernel.Steps(dims); ++s)
						Assert::IsTrue(kernel.Step(c, s), L"kernel step");
				}
				*lanePath = kernel.LastStatsPath(false);
				*livePath = kernel.LastStatsPath(true);
			};

			Assert::IsTrue(RegionEvidence::BlockSizeFor(2160) == 32 && GrainSplit::Params().subBlocks == 4,
				L"the 4K lane law: B 32 (scale 2), 4 x 4 sub-blocks");
			Assert::IsTrue(RegionEvidence::BlockSizeFor(1080) == 16, L"the 1080p lane law: B 16");
			for (Storage storage : { Storage::Full, Storage::Compact })
			{
				StatsPath lane = StatsPath::None, live = StatsPath::None;
				run(3840, 2160, storage, &lane, &live);
				Assert::IsTrue(lane == StatsPath::Whole32, L"4K lane form: the 32x32 STATS (Whole32)");
				Assert::IsTrue(live == StatsPath::Whole32, L"4K live form: the 32x32 STATS (Whole32)");
				run(1920, 1080, storage, &lane, &live);
				Assert::IsTrue(lane == StatsPath::Chunked && live == StatsPath::Chunked, L"negative control: 1080p (B 16) runs the chunked STATS");
			}
		}

		// P-GRAIN-FASTPATH (no silent fallback): GrainSplitKernel::Fallbacks() carries the "grain split unit6" decision (the lane
		// never requests Unit-6, so it is released), next to exactly one "grain split storage" decision, before any run and after
		// a WARP run. One merged entry or one per Splitter (lane, live) are both accepted: every one is released.
		BEGIN_TEST_METHOD_ATTRIBUTE(LaneFallbacksCarryUnit6Entry)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LaneFallbacksCarryUnit6Entry)
		{
			auto check = [](const VpLaneProducts::GrainSplitKernel& k, const wchar_t* when) {
				size_t storage = 0, unit6 = 0, unit6Engaged = 0;
				for (const FallbackCatalog::Decision& d : k.Fallbacks())
				{
					storage += d.id == "grain split storage" ? 1u : 0u;
					unit6 += d.id == "grain split unit6" ? 1u : 0u;
					unit6Engaged += d.id == "grain split unit6" && d.engaged ? 1u : 0u;
				}
				Assert::IsTrue(storage == 1, (std::wstring(when) + L": one storage decision").c_str());
				Assert::IsTrue(unit6 >= 1 && unit6 <= 2, (std::wstring(when) + L": the \"grain split unit6\" decision is listed").c_str());
				Assert::IsTrue(unit6Engaged == 0, (std::wstring(when) + L": released (the lane does not request Unit-6)").c_str());
			};
			VpLaneProducts::GrainSplitKernel fresh(Storage::Compact);
			check(fresh, L"before any run");

			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			ScopedPlDispatch dispatchGuard(pl_dispatch_create(gpu->log, gpu));
			pl_dispatch dispatch = dispatchGuard.dispatch;
			Assert::IsNotNull(dispatch, L"dispatch");
			const int w = 96, h = 64;
			const Dims dims{ uint32_t(w), uint32_t(h) };
			const std::vector<uint16_t> codes = Codes(w, h, 43u);
			ScopedPlTex planeGuard(gpu, MakeTex(gpu, TexFormat::R16, w, h, true));
			pl_tex plane = planeGuard.tex;
			std::vector<uint16_t> scratch;
			Assert::IsTrue(VpLaneProducts::UploadTapRows(gpu, plane, ViewOf(codes, w, h, 1), 0, uint32_t(h), scratch), L"upload");
			for (Storage storage : { Storage::Full, Storage::Compact })
			{
				VpLaneProducts::GrainSplitKernel kernel(storage);
				ScopedGpuRelease<VpLaneProducts::GrainSplitKernel> kernelRelease(kernel, gpu);
				ScopedPlTexVec outsGuard(gpu, MakeOutputs(gpu, kernel.Layout(dims), dims));
				std::vector<pl_tex>& outs = outsGuard.texs;
				VpLaneProducts::KernelContext c;
				c.gpu = gpu;
				c.dispatch = dispatch;
				c.id = kP10GrainSplit;
				c.seq = 3;
				c.dims = dims;
				c.extended = plane;
				c.tap = plane;
				for (size_t i = 0; i < outs.size(); ++i)
					c.out[i] = outs[i];
				c.outCount = outs.size();
				for (uint32_t s = 0; s < kernel.Steps(dims); ++s)
					Assert::IsTrue(kernel.Step(c, s), L"kernel step");
				check(kernel, L"after a WARP run");
			}
		}

		// P6-GRAIN-TESTS item 3 (FP M-12): PassTextFingerprintIsPinned (a duplicate FullShaderFingerprint() pin with no in-test
		// check) was removed; the one pin, with its history, is GrainSplitV3GpuTests::V3PinnedPassTextMatchesCpuLawWithinDerivedFp32Bound,
		// backed there by CPU-law parity at a derived FP32 bound. The kernel adds no GLSL of its own.
	};

	// 70b: the private working memory the governor does not see (CPU only; no device). v3 (refs/116): two half-size rg32f planes
	// plus the block grid, the same for both layouts; the lane form doubles it (a second Splitter), the live set is always counted.
	TEST_CLASS(LaneGrainPrivateBytesTests)
	{
	public:
		TEST_METHOD(WorkingSetsAreCountedPerSplitter)
		{
			const VpSkeleton::Dims d{ 3840, 2160 };
			const uint64_t px = uint64_t(d.width) * d.height;
			const uint64_t B = uint64_t(RegionEvidence::BlockSizeFor(int(d.height)));
			const uint64_t blocks = ((d.width + B - 1) / B) * ((d.height + B - 1) / B);
			VpLaneProducts::GrainSplitKernel full(GrainSplit::Storage::Full);
			VpLaneProducts::GrainSplitKernel compact(GrainSplit::Storage::Compact);
			// Working-set formula (v3 refs/116 + v5 unit 5 STATS chunked `part` texture):
			// 2 half-size rg32f planes (8 B/px) + private rgba32f `part` texture ((bw*sub*span)*(bh*sub*span)*16 B) + rgba32f block grid (16 B/block).
			// At 3840x2160: halfPx = 1920*1080 = 2,073,600 (33,177,600 B); B = 32 -> 120*68 = 8,160 blocks (130,560 B);
			// sub = 4, chunk CH = min(B, 16) = 16 -> span = 1 -> 480*272 = 130,560 texels (2,088,960 B).
			// one = 33,177,600 + 2,088,960 + 130,560 = 35,397,120 B (lane form 70,794,240 B).
			const uint64_t halfPx = ((uint64_t(d.width) + 1u) / 2u) * ((uint64_t(d.height) + 1u) / 2u);
			const uint64_t bw = (d.width + B - 1) / B, bh = (d.height + B - 1) / B;
			const uint64_t sub = 4u, span = 1u;
			const uint64_t one = 2u * halfPx * 8u + (bw * sub * span) * (bh * sub * span) * 16u + blocks * 16u;
			(void)px;
			Assert::IsTrue(B == 32u && GrainSplit::Params().subBlocks == int(sub), L"4K: B 32, sub 4 (span 1)");
			Assert::IsTrue(one == 35397120u, L"4K working set: 33,177,600 + 2,088,960 + 130,560 B");
			Assert::IsTrue(full.PrivateBytes(d, false) == one, L"Full live set: two half-size rg32f planes + part + block grid");
			Assert::IsTrue(full.PrivateBytes(d, true) == 2u * full.PrivateBytes(d, false), L"lane form = a second Splitter");
			if (compact.Granted() == GrainSplit::Storage::Compact)
				Assert::IsTrue(compact.PrivateBytes(d, false) == one, L"Compact live set: the same half-size planes + part + grid");
		}
	};
}
