// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// The grain split as ONE dependency unit (GrainSplit::kUnitVersion, GrainSplitGpu.h, GrainNodeGpu.h) on the libplacebo
// test device (WARP unless VP_TEST_GPU=hardware): version and source-frame stamps and the stale check, the Compact refusal
// rules (more than 12 bits of codes, float planes), the pinned Full shader bodies, and the single compute path shared by
// the lane producer and the render's live fill.
#include "pch.h"
#include "CppUnitTest.h"
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>

#include <VP-V/modules/repair/grain_split/GpuPassUtil.h>
#include <VP-V/modules/repair/grain_split/GrainNodeGpu.h>
#include <VP-V/modules/repair/grain_split/GrainSplit.h>
#include <VP-V/modules/repair/grain_split/GrainSplitGpu.h>
#include <VP-V/modules/repair/grain_split/GrainSplitVariantOwner.h>
#include <VP-V/modules/input/capture/SourcePlanes.h>
#include <VP-V/core/ComputeOnce.h>
#include <VP-V/core/GpuAttribution.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/modules/control/skeleton/gpu/OwnerGpuDevice.h>

#include <libplacebo/d3d11.h>
#include <libplacebo/dispatch.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <random>
#include <string>
#include <thread>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace GrainUnitGpuTestsNs
{
	using GrainSplit::Storage;

	struct GpuDevice
	{
		pl_log log = nullptr;
		pl_d3d11 d3d11 = nullptr;
		pl_dispatch dispatch = nullptr;
		~GpuDevice()
		{
			if (dispatch) pl_dispatch_destroy(&dispatch);
			if (d3d11) pl_d3d11_destroy(&d3d11);
			if (log) pl_log_destroy(&log);
		}
		bool Create(bool forceWarp = false)
		{
			pl_log_params lp{};
			lp.log_level = PL_LOG_ERR;
			log = pl_log_create(PL_API_VER, &lp);
			std::string name;
			pl_d3d11_params params{};
			if (forceWarp)
			{
				params.force_software = true;
				params.allow_software = true;
				name = "WARP (software, explicit)";
			}
			else
			{
				params = ExtendedRangeGpuProbe::TestDeviceParams(&name);
			}
			Logger::WriteMessage(("grain unit GPU tests on: " + name).c_str());
			d3d11 = pl_d3d11_create(log, &params);
			if (!d3d11) return false;
			dispatch = pl_dispatch_create(log, d3d11->gpu);
			return dispatch != nullptr;
		}
		pl_gpu Gpu() const { return d3d11->gpu; }
	};

	std::wstring Wide(const std::string& s) { return std::wstring(s.begin(), s.end()); }

	// Grain on a gradient, in codes (10-bit scale), as unsigned 16-bit plane values code * scale16.
	std::vector<double> MakeCodes(int w, int h, uint32_t seed)
	{
		std::vector<double> v(static_cast<size_t>(w) * h);
		std::mt19937 g(seed);
		std::normal_distribution<double> noise(0.0, 2.0);
		for (int y = 0; y < h; ++y)
			for (int x = 0; x < w; ++x)
				v[static_cast<size_t>(y) * w + x] = (std::min)(1000.0, (std::max)(30.0, 200.0 + 2.0 * x + 1.5 * y + noise(g)));
		return v;
	}

	// codes (10-bit scale) -> an r16 plane whose value is code * codesToPlane / 65535.
	pl_tex UploadR16(pl_gpu gpu, const std::vector<double>& codes, int w, int h, double codesToPlane)
	{
		std::vector<uint16_t> data(codes.size());
		for (size_t i = 0; i < data.size(); ++i)
			data[i] = static_cast<uint16_t>((std::min)(65535L, (std::max)(0L, std::lround(codes[i] * codesToPlane))));
		pl_tex_params p{};
		p.w = w; p.h = h; p.format = pl_find_named_fmt(gpu, "r16"); p.sampleable = true; p.initial_data = data.data();
		return pl_tex_create(gpu, &p);
	}

	pl_tex UploadR32F(pl_gpu gpu, const std::vector<float>& values, int w, int h)
	{
		pl_tex_params p{};
		p.w = w; p.h = h; p.format = pl_find_named_fmt(gpu, "r32f"); p.sampleable = true; p.initial_data = values.data();
		return pl_tex_create(gpu, &p);
	}

	struct TexGuard
	{
		pl_gpu gpu = nullptr;
		pl_tex tex = nullptr;
		TexGuard(pl_gpu g, pl_tex t) : gpu(g), tex(t) {}
		~TexGuard() { if (gpu && tex) pl_tex_destroy(gpu, &tex); }
		TexGuard(const TexGuard&) = delete;
		TexGuard& operator=(const TexGuard&) = delete;
	};

	struct SplitterGuard
	{
		pl_gpu gpu = nullptr;
		GrainSplit::Gpu::Splitter* s = nullptr;
		SplitterGuard(pl_gpu g, GrainSplit::Gpu::Splitter* sp) : gpu(g), s(sp) {}
		~SplitterGuard() { if (gpu && s) s->Release(gpu); }
		SplitterGuard(const SplitterGuard&) = delete;
		SplitterGuard& operator=(const SplitterGuard&) = delete;
	};

	struct BackendTexVecGuard
	{
		VpSkeleton::PlTexBackend& backend;
		std::vector<pl_tex>& vec;
		BackendTexVecGuard(VpSkeleton::PlTexBackend& b, std::vector<pl_tex>& v) : backend(b), vec(v) {}
		~BackendTexVecGuard()
		{
			for (pl_tex& t : vec)
				if (t) backend.Destroy(t);
		}
		BackendTexVecGuard(const BackendTexVecGuard&) = delete;
		BackendTexVecGuard& operator=(const BackendTexVecGuard&) = delete;
	};

	struct OwnerDeviceGuard
	{
		Vpv::Skeleton::OwnerGpuDevice& device;
		explicit OwnerDeviceGuard(Vpv::Skeleton::OwnerGpuDevice& d) : device(d) {}
		~OwnerDeviceGuard() { device.Release(); }
		OwnerDeviceGuard(const OwnerDeviceGuard&) = delete;
		OwnerDeviceGuard& operator=(const OwnerDeviceGuard&) = delete;
	};

	// Any sampleable texture as four floats per texel (a compute pass copies it into a host-readable rgba32f texture).
	std::vector<float> DownloadRGBA(pl_gpu gpu, pl_dispatch dispatch, pl_tex tex)
	{
		if (!tex) return {};
		pl_tex_params rp{};
		rp.w = tex->params.w; rp.h = tex->params.h; rp.format = VpvGpu::FloatFormat(gpu, 4); rp.host_readable = true; rp.storable = true;
		TexGuard readable(gpu, pl_tex_create(gpu, &rp));
		if (!readable.tex) return {};
		const pl_shader_desc d[2] = { VpvGpu::Sampled("src", tex), VpvGpu::Storage("dst", readable.tex) };
		Assert::IsTrue(VpvGpu::Pass(dispatch, "test copy", std::string(), R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
if (p.x < textureSize(src, 0).x && p.y < textureSize(src, 0).y) imageStore(dst, p, texelFetch(src, p, 0));
)GLSL", d, 2, nullptr, 0, (rp.w + 15) / 16, (rp.h + 15) / 16, 0), L"DownloadRGBA copy pass");
		std::vector<float> v(static_cast<size_t>(rp.w) * rp.h * 4);
		pl_tex_transfer_params tr{}; tr.tex = readable.tex; tr.ptr = v.data();
		const bool ok = pl_tex_download(gpu, &tr);
		if (!ok) v.clear();
		return v;
	}

	bool SameBits(const std::vector<float>& x, const std::vector<float>& y)
	{
		return !x.empty() && x.size() == y.size() && std::memcmp(x.data(), y.data(), x.size() * sizeof(float)) == 0;
	}

	constexpr int kW = 256, kH = 144, kB = 16;
	constexpr double kCu10in16 = 64.0 / 65535.0;   // 10-bit codes in a 16-bit plane

	// the skeleton side of the grain split's memo variant (as TemporalDetailGpuTests' MemoRig): the real P13
	// source-plane owner, the skeleton's owner GPU device and repair.grain_split's variant owner on a memo with a GPU dispatcher
	// and a roomy ledger grant. Begin offers the frame's luma, End seals the frame and frees what it released.
	struct VariantRig
	{
		Vpv::Skeleton::OwnerGpuDevice device;
		GrainSplit::Gpu::VariantOwner owner;
		VpSkeleton::SkeletonMemo memo;
		VariantRig(pl_gpu gpu, int w, int h) : device(gpu)
		{
			memo.SetHost(this);
			memo.SetRenderThread(std::this_thread::get_id());   // CORE-7: the constructing thread renders (undeclared = none)
			memo.SetGpuDispatcherPresent(true);
			memo.SetGpuBudget(true, uint64_t(1) << 32);
			memo.SetGpuDevice(&device);
			Assert::IsTrue(memo.RegisterOwnerFill(VpSkeleton::kP13SourceRing, VpSkeleton::AcquireForm::Gpu, Vpv::Capture::SourcePlanes::kUnit,
				Vpv::Capture::SourcePlanes::MakeOwnerFill()) == VpSkeleton::SkeletonMemo::Registration::Registered, L"the P13 source-plane owner registers its fill");
			Assert::IsTrue(owner.Register(memo, w, h) == VpSkeleton::SkeletonMemo::Registration::Registered, L"the grain split owner registers its fill");
		}
		~VariantRig()
		{
			memo.ReleaseGpuSpots();
			device.Release();
			Vpv::Capture::SourcePlanes::Forget(this);
		}
		VariantRig(const VariantRig&) = delete;
		VariantRig& operator=(const VariantRig&) = delete;
		void Begin(uint64_t seq, pl_tex tex)
		{
			Vpv::Capture::SourcePlaneSet set;
			set.seq = seq;
			set.planes = 1;
			set.tex[0] = tex;
			set.components[0] = 1;
			set.repr.sys = PL_COLOR_SYSTEM_BT_709;
			set.repr.levels = PL_COLOR_LEVELS_LIMITED;
			set.repr.bits.sample_depth = 16;
			set.repr.bits.color_depth = 10;
			set.repr.bits.bit_shift = 6;
			set.origin = "grain unit GPU test rig";
			Assert::IsTrue(Vpv::Capture::SourcePlanes::Offer(this, set), L"the frame's luma is offered to P13");
		}
		void End(uint64_t seq)
		{
			memo.OnSeal(seq);
			Vpv::Capture::SourcePlanes::BeginFrame(this);
			device.FlushReleases();
		}
	};

	// Compute-once detector 3 on for one test (the ComputeOnceTests EnabledScope): both registries reset around it, the flag off after.
	struct ComputeOnceOn
	{
		ComputeOnceOn()
		{
			ComputeOnce::SetEnabled(true);
			ComputeOnce::Global().Reset();
			GpuAttribution::Global().Reset();
			ComputeOnce::Current() = ComputeOnce::ThreadFrame();
		}
		~ComputeOnceOn()
		{
			ComputeOnce::Global().Reset();
			GpuAttribution::Global().Reset();
			ComputeOnce::Current() = ComputeOnce::ThreadFrame();
			ComputeOnce::SetEnabled(false);
		}
	};

	// `passes` one-texel-grid compute passes ("VP-V owner gpu probe": no attribution rule matches it) into the storable texture `dst`
	// through `dispatch`, the GPU finished after each so the pass timer's callback has been delivered.
	bool RunProbePasses(pl_gpu gpu, pl_dispatch dispatch, pl_tex dst, int passes)
	{
		for (int i = 0; i < passes; ++i)
		{
			const pl_shader_desc d[1] = { VpvGpu::Storage("dst", dst) };
			if (!VpvGpu::Pass(dispatch, "VP-V owner gpu probe", std::string(),
				"imageStore(dst, ivec2(gl_GlobalInvocationID.xy), vec4(1.0));\n", d, 1, nullptr, 0,
				(dst->params.w + 15) / 16, (dst->params.h + 15) / 16, 0))
				return false;
			pl_gpu_finish(gpu);
		}
		return true;
	}

	const GpuAttribution::OwnerRow* OwnerRowOf(const std::vector<GpuAttribution::OwnerRow>& rows, const char* owner)
	{
		for (const GpuAttribution::OwnerRow& r : rows)
			if (r.owner == owner)
				return &r;
		return nullptr;
	}
}

namespace GrainUnitGpuTestsNs
{
	TEST_CLASS(GrainUnitGpuTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(GrainUnitStampsVersionAndSourceFrame)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GrainUnitStampsVersionAndSourceFrame)
		{
			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = dev.Gpu();
			TexGuard planeGuard(gpu, UploadR16(gpu, MakeCodes(kW, kH, 5u), kW, kH, 64.0));
			pl_tex plane = planeGuard.tex;
			Assert::IsNotNull(plane, L"upload plane");
			GrainSplit::Gpu::Splitter splitter;
			SplitterGuard splitterGuard(gpu, &splitter);
			GrainSplit::Gpu::Options o;
			o.seq = 7;
			Assert::IsTrue(splitter.Compute(gpu, dev.dispatch, plane, 0, kCu10in16, 1.0, kB, GrainSplit::Params(), o), Wide(splitter.LastError()).c_str());
			const GrainSplit::Gpu::Frame f = splitter.Out();
			Assert::AreEqual(uint64_t(7), f.seq, L"the frame carries its source frame");
			Assert::AreEqual(GrainSplit::kUnitVersion, f.version, L"the frame carries the unit version");
			using GrainSplit::Gpu::CheckFit;
			using GrainSplit::Gpu::FitResult;
			Assert::IsTrue(CheckFit(&f, kW, kH, kB, 1.0, kCu10in16, 0, 7) == FitResult::Fits, L"fits the right frame");
			Assert::IsTrue(CheckFit(&f, kW, kH, kB, 1.0, kCu10in16, 0) == FitResult::Fits, L"kAnySeq: not checked");
			Assert::IsTrue(CheckFit(&f, kW, kH, kB, 1.0, kCu10in16, 0, 8) == FitResult::Stale, L"another frame is stale");
			GrainSplit::Gpu::Frame old = f;
			old.version = GrainSplit::kUnitVersion + 1;
			Assert::IsTrue(CheckFit(&old, kW, kH, kB, 1.0, kCu10in16, 0, 7) == FitResult::Stale, L"another unit version is stale");
			old.version = 0;
			Assert::IsTrue(CheckFit(&old, kW, kH, kB, 1.0, kCu10in16, 0) == FitResult::Stale, L"a frame not made by the unit is stale");
			Assert::IsTrue(CheckFit(&f, kW + 1, kH, kB, 1.0, kCu10in16, 0, 7) == FitResult::WrongSize, L"another geometry is a wrong size");
			Assert::IsTrue(CheckFit(&f, kW, kH, kB, 1.0, kCu10in16, 1, 7) == FitResult::WrongSize, L"another component is a wrong size");
			Assert::IsTrue(CheckFit(nullptr, kW, kH, kB, 1.0, kCu10in16, 0) == FitResult::Missing, L"no frame is missing");
			Assert::IsTrue(!GrainSplit::Gpu::Fits(&f, kW, kH, kB, 1.0, kCu10in16, 0, 8), L"Fits agrees");
			// A failing Compute resets Out(): the previous frame never looks valid.
			GrainSplit::Gpu::Options bad;
			Assert::IsFalse(splitter.Compute(gpu, dev.dispatch, nullptr, 0, kCu10in16, 1.0, kB, GrainSplit::Params(), bad), L"invalid input fails");
			Assert::IsTrue(splitter.Out().split == nullptr && splitter.Out().version == 0, L"Out() was reset by the failed Compute");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(GrainUnitCompactIsRefusedAbove12Bits)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GrainUnitCompactIsRefusedAbove12Bits)
		{
			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = dev.Gpu();
			const std::vector<double> codes = MakeCodes(kW, kH, 11u);
			// 12-bit codes in a 16-bit plane (code unit 16/65535: 1/cu = 4095.9): Compact is allowed.
			{
				TexGuard planeGuard(gpu, UploadR16(gpu, codes, kW, kH, 16.0));
				pl_tex plane = planeGuard.tex;
				Assert::IsNotNull(plane, L"upload 12-bit plane");
				GrainSplit::Gpu::Splitter s;
				SplitterGuard sGuard(gpu, &s);
				GrainSplit::Gpu::Options o;
				o.storage = Storage::Compact;
				Assert::IsTrue(s.Compute(gpu, dev.dispatch, plane, 0, 16.0 / 65535.0, 1.0, kB, GrainSplit::Params(), o), Wide(s.LastError()).c_str());
				Assert::IsTrue(s.Out().storage == Storage::Compact, L"12-bit: Compact is used");
				Assert::IsTrue(s.StorageNote().empty() && !s.StorageDecision().engaged, L"12-bit: nothing to show");
			}
			// 16-bit codes (1/cu = 65535): Compact is refused, Full is used, visibly.
			{
				TexGuard planeGuard(gpu, UploadR16(gpu, codes, kW, kH, 64.0));
				pl_tex plane = planeGuard.tex;
				Assert::IsNotNull(plane, L"upload 16-bit plane");
				GrainSplit::Gpu::Splitter compactAsked, fullAsked;
				SplitterGuard compactGuard(gpu, &compactAsked), fullGuard(gpu, &fullAsked);
				GrainSplit::Gpu::Options o;
				o.storage = Storage::Compact;
				Assert::IsTrue(compactAsked.Compute(gpu, dev.dispatch, plane, 0, 1.0 / 65535.0, 1.0, kB, GrainSplit::Params(), o), Wide(compactAsked.LastError()).c_str());
				Assert::IsTrue(compactAsked.Out().storage == Storage::Full, L"16-bit: Full is used");
				Assert::IsTrue(!compactAsked.StorageNote().empty(), L"16-bit: the reason is kept");
				const FallbackCatalog::Decision d = compactAsked.StorageDecision();
				Assert::IsTrue(d.engaged && d.id == "grain split storage" && d.reason.find("12 bits") != std::string::npos, L"16-bit: visible FallbackCatalog entry");
				GrainSplit::Gpu::Options f;
				Assert::IsTrue(fullAsked.Compute(gpu, dev.dispatch, plane, 0, 1.0 / 65535.0, 1.0, kB, GrainSplit::Params(), f), L"full computes");
				Assert::IsTrue(SameBits(DownloadRGBA(gpu, dev.dispatch, compactAsked.Out().split), DownloadRGBA(gpu, dev.dispatch, fullAsked.Out().split)),
					L"the fallback is exactly the Full result");
				// Recovery: a later 12-bit frame on the same splitter is Compact again and the entry releases.
				TexGuard plane12Guard(gpu, UploadR16(gpu, codes, kW, kH, 16.0));
				pl_tex plane12 = plane12Guard.tex;
				Assert::IsNotNull(plane12, L"upload recovery 12-bit plane");
				Assert::IsTrue(compactAsked.Compute(gpu, dev.dispatch, plane12, 0, 16.0 / 65535.0, 1.0, kB, GrainSplit::Params(), o), L"12-bit again");
				Assert::IsTrue(compactAsked.Out().storage == Storage::Compact && !compactAsked.StorageDecision().engaged, L"recovered");
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(GrainUnitCompactNeverClampsAFloatPlane)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GrainUnitCompactNeverClampsAFloatPlane)
		{
			// A float plane can carry blacker-than-black (< 0) and whiter-than-white (> 1): Compact's unorm base would clamp
			// them, so a float plane always takes Full and the base keeps its out-of-range values.
			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = dev.Gpu();
			std::vector<float> v(static_cast<size_t>(kW) * kH);
			for (int y = 0; y < kH; ++y)
				for (int x = 0; x < kW; ++x)
					v[static_cast<size_t>(y) * kW + x] = x < kW / 2 ? -0.1f : 1.2f;
			TexGuard planeGuard(gpu, UploadR32F(gpu, v, kW, kH));
			pl_tex plane = planeGuard.tex;
			Assert::IsNotNull(plane, L"float plane");
			Assert::IsTrue(GrainSplit::Gpu::ChooseStorage(Storage::Compact, plane->params.format, 1.0 / 1023.0).downgraded, L"ChooseStorage refuses float");
			GrainSplit::Gpu::Splitter s;
			SplitterGuard sGuard(gpu, &s);
			GrainSplit::Gpu::Options o;
			o.storage = Storage::Compact;
			const double cu = 1.0 / 1023.0;
			Assert::IsTrue(s.Compute(gpu, dev.dispatch, plane, 0, cu, 1.0, kB, GrainSplit::Params(), o), Wide(s.LastError()).c_str());
			Assert::IsTrue(s.Out().storage == Storage::Full, L"float plane: Full");
			Assert::IsTrue(s.StorageDecision().engaged && s.StorageNote().find("integer") != std::string::npos, L"visible, with the reason");
			const std::vector<float> split = DownloadRGBA(gpu, dev.dispatch, s.Out().split);
			// base (channel w) in codes at an interior pixel of each flat half: value / codeUnit.
			const size_t left = (static_cast<size_t>(kH / 2) * kW + kW / 4) * 4 + 3, right = (static_cast<size_t>(kH / 2) * kW + 3 * kW / 4) * 4 + 3;
			char line[160];
			std::snprintf(line, sizeof line, "float plane base: left %.3f codes (want %.3f), right %.3f (want %.3f)", split[left], -0.1 / cu, split[right], 1.2 / cu);
			Logger::WriteMessage(line);
			Assert::IsTrue(std::fabs(split[left] * cu - (-0.1)) < 1e-3, L"blacker-than-black survives in the base");
			Assert::IsTrue(std::fabs(split[right] * cu - 1.2) < 1e-3, L"whiter-than-white survives in the base");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(GrainUnitLaneAndLiveFillShareOneCompute)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GrainUnitLaneAndLiveFillShareOneCompute)
		{
			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = dev.Gpu();
			TexGuard planeGuard(gpu, UploadR16(gpu, MakeCodes(kW, kH, 21u), kW, kH, 64.0));
			pl_tex plane = planeGuard.tex;
			Assert::IsNotNull(plane, L"upload plane");
			// Reference: the plain Splitter result of the same plane.
			GrainSplit::Gpu::Splitter ref;
			SplitterGuard refGuard(gpu, &ref);
			Assert::IsTrue(ref.Compute(gpu, dev.dispatch, plane, 0, kCu10in16, 1.0, kB), Wide(ref.LastError()).c_str());
			const std::vector<float> refSplit = DownloadRGBA(gpu, dev.dispatch, ref.Out().split);
			const std::vector<float> refBlocks = DownloadRGBA(gpu, dev.dispatch, ref.Out().blocks);

			const VpSkeleton::Registry reg = VpSkeleton::SkeletonProducts();
			VpSkeleton::ConsumerDecl consumer;
			consumer.id = 1;
			VpSkeleton::AddConsume(consumer, VpSkeleton::kP10GrainSplit);
			VpSkeleton::GraphSettings gs;
			gs.dims.width = kW;
			gs.dims.height = kH;
			gs.renderAhead = 2;
			gs.laneLead = 1;
			const VpSkeleton::Graph graph = VpSkeleton::BuildGraph(reg, { consumer }, gs);
			Assert::IsTrue(graph.valid, L"graph");
			const VpSkeleton::Node* node = graph.Find(VpSkeleton::kP10GrainSplit);
			Assert::IsNotNull(node, L"P10 node");
			VpSkeleton::CardProfile card;
			card.vramBudgetBytes = 8ull << 30;
			card.systemRamFreeBytes = 16ull << 30;
			const VpSkeleton::TierPlan plan = VpSkeleton::PlanTiers(reg, graph, card, VpSkeleton::TierInput());

			VpSkeleton::PlTexBackend backend(gpu);
			VpSkeleton::ProductTextures<VpSkeleton::PlTexBackend> tex(backend);   // destroyed before the device
			GrainSplit::GrainDesc desc;
			desc.w = kW; desc.h = kH; desc.B = kB; desc.scale = 1.0; desc.codeUnit = kCu10in16; desc.component = 0;
			Assert::IsTrue(tex.Allocate(*node, reg.Get(VpSkeleton::kP10GrainSplit), GrainSplit::Gpu::GrainLayout(Storage::Full, desc), gs.dims, plan),
				L"the slot textures match the declaration and allocate");
			GrainSplit::GrainNode gnode(VpSkeleton::kP10GrainSplit, node->ring, node->livePool, desc);
			gnode.SetLaneGranted(true);
			GrainSplit::Gpu::Splitter splitter;   // the ONE implementation both paths call
			SplitterGuard splitterGuard(gpu, &splitter);
			GrainSplit::Gpu::SplitterFill fill(splitter, gpu, dev.dispatch);
			GrainSplit::Gpu::SplitterFill::Source src;
			src.plane = plane; src.component = 0; src.codeUnit = kCu10in16; src.scale = 1.0; src.B = kB; src.storage = Storage::Full;
			fill.SetSource(src);
			fill.SetTargets([&](const GrainSplit::GrainTarget& t) { return GrainSplit::Gpu::TargetsFor(tex, t, Storage::Full); }, Storage::Full);

			const uint64_t ringN = node->ring;
			const uint64_t laneSeq = 3 * ringN + 1, liveSeq = 3 * ringN + 2;
			gnode.Slots().Discard(laneSeq - ringN);
			gnode.Slots().Discard(liveSeq - ringN);

			// Frame A: the lane precomputes before the seal; every consumer reads the ring slot.
			Assert::IsTrue(gnode.LanePrecompute(laneSeq, fill) == GrainSplit::LaneOutcome::Published, L"lane publishes");
			gnode.Seal(laneSeq);
			const GrainSplit::GrainRead a = gnode.Acquire(laneSeq, desc, "temporal_detail", fill);
			const GrainSplit::GrainRead a2 = gnode.Acquire(laneSeq, desc, "chroma_cfl", fill);
			Assert::IsTrue(a.status == GrainSplit::GrainStatus::Ring && a2.status == GrainSplit::GrainStatus::Ring && a.index == a2.index, L"ring, shared");
			Assert::AreEqual(1u, fill.Fills(), L"the lane computed once, no consumer computed");
			const GrainSplit::Gpu::Frame fa = GrainSplit::Gpu::FrameOf(tex, GrainSplit::GrainTarget{ false, a.index }, Storage::Full, desc, laneSeq);
			Assert::IsTrue(GrainSplit::Gpu::CheckFit(&fa, kW, kH, kB, 1.0, kCu10in16, 0, laneSeq) == GrainSplit::Gpu::FitResult::Fits, L"the lane frame fits its frame");
			Assert::IsTrue(GrainSplit::Gpu::CheckFit(&fa, kW, kH, kB, 1.0, kCu10in16, 0, liveSeq) == GrainSplit::Gpu::FitResult::Stale, L"and is stale for another frame");
			Assert::IsTrue(SameBits(refSplit, DownloadRGBA(gpu, dev.dispatch, fa.split)) && SameBits(refBlocks, DownloadRGBA(gpu, dev.dispatch, fa.blocks)),
				L"the lane result equals the plain Splitter result");

			// Frame B: nothing published; the first consumer fills the live buffer once, the second reuses it.
			gnode.Seal(liveSeq);
			const GrainSplit::GrainRead b = gnode.Acquire(liveSeq, desc, "temporal_detail", fill);
			const GrainSplit::GrainRead b2 = gnode.Acquire(liveSeq, desc, "chroma_cfl", fill);
			Assert::IsTrue(b.status == GrainSplit::GrainStatus::Live && b.filledHere && b2.status == GrainSplit::GrainStatus::Live && !b2.filledHere && b.index == b2.index,
				L"live fill by the first consumer, reused by the second");
			Assert::AreEqual(2u, fill.Fills(), L"exactly one more compute: the live fill");
			const GrainSplit::Gpu::Frame fb = GrainSplit::Gpu::FrameOf(tex, GrainSplit::GrainTarget{ true, b.index }, Storage::Full, desc, liveSeq);
			Assert::IsTrue(SameBits(refSplit, DownloadRGBA(gpu, dev.dispatch, fb.split)) && SameBits(refBlocks, DownloadRGBA(gpu, dev.dispatch, fb.blocks)),
				L"the live-fill result equals the lane result: one implementation");
		}

		// Audit 2 A: one code path, one instance per thread. A lane instance (own Splitter + own pl_dispatch, on its own
		// thread, writing a ring buffer) and a render instance (own Splitter + dispatch, this thread, writing a live
		// buffer) produce bit-identical slots.
		BEGIN_TEST_METHOD_ATTRIBUTE(GrainUnitLaneAndRenderInstancesAreBitIdentical)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GrainUnitLaneAndRenderInstancesAreBitIdentical)
		{
			GpuDevice dev;
			Assert::IsTrue(dev.Create(true), L"Could not create the libplacebo WARP test device");
			pl_gpu gpu = dev.Gpu();
			TexGuard planeGuard(gpu, UploadR16(gpu, MakeCodes(kW, kH, 23u), kW, kH, 64.0));
			pl_tex plane = planeGuard.tex;
			Assert::IsNotNull(plane, L"upload plane");
			GrainSplit::GrainDesc desc;
			desc.w = kW; desc.h = kH; desc.B = kB; desc.scale = 1.0; desc.codeUnit = kCu10in16; desc.component = 0;
			for (Storage storage : { Storage::Full, Storage::Compact })
			{
				const VpSkeleton::ProductTexLayout layout = GrainSplit::Gpu::GrainLayout(storage, desc);
				VpSkeleton::PlTexBackend backend(gpu);
				VpSkeleton::Dims dims; dims.width = kW; dims.height = kH;
				std::vector<pl_tex> laneT, liveT;
				BackendTexVecGuard laneTGuard(backend, laneT), liveTGuard(backend, liveT);
				for (size_t i = 0; i < layout.terms.size(); ++i)
				{
					laneT.push_back(backend.Create(layout.ShapeOf(i, dims)));
					liveT.push_back(backend.Create(layout.ShapeOf(i, dims)));
					Assert::IsTrue(laneT.back() && liveT.back(), L"slot textures");
				}
				auto targetsOf = [&](const std::vector<pl_tex>& v) {
					GrainSplit::Gpu::Targets t;
					t.split = v[0];
					if (storage == Storage::Compact) { t.splitB = v[1]; t.blocks = v[2]; }
					else t.blocks = v[1];
					return t;
				};
				GrainSplit::Gpu::SplitterFill::Source src;
				src.plane = plane; src.component = 0; src.codeUnit = kCu10in16; src.scale = 1.0; src.B = kB; src.storage = storage;

				// The lane instance: created and used on its own thread with its own dispatch.
				bool laneOk = false;
				std::string laneErr;
				std::thread lane([&]() {
					pl_dispatch laneDispatch = pl_dispatch_create(dev.log, gpu);
					GrainSplit::Gpu::Splitter laneSplitter;
					{
						GrainSplit::Gpu::SplitterFill laneFill(laneSplitter, gpu, laneDispatch);
						laneFill.SetSource(src);
						laneFill.SetTargets([&](const GrainSplit::GrainTarget&) { return targetsOf(laneT); }, storage);
						laneOk = laneDispatch && laneFill.Fill(7, GrainSplit::GrainTarget{ false, 0 });
						laneErr = laneFill.LastRefusal() + laneSplitter.LastError();
					}
					laneSplitter.Release(gpu);
					if (laneDispatch) pl_dispatch_destroy(&laneDispatch);
				});
				lane.join();
				Assert::IsTrue(laneOk, Wide("lane fill: " + laneErr).c_str());

				// The render instance on this thread.
				GrainSplit::Gpu::Splitter renderSplitter;
				SplitterGuard renderGuard(gpu, &renderSplitter);
				GrainSplit::Gpu::SplitterFill renderFill(renderSplitter, gpu, dev.dispatch);
				renderFill.SetSource(src);
				renderFill.SetTargets([&](const GrainSplit::GrainTarget&) { return targetsOf(liveT); }, storage);
				Assert::IsTrue(renderFill.Fill(7, GrainSplit::GrainTarget{ true, 0 }), Wide("render fill: " + renderFill.LastRefusal() + renderSplitter.LastError()).c_str());

				for (size_t i = 0; i < layout.terms.size(); ++i)
					Assert::IsTrue(SameBits(DownloadRGBA(gpu, dev.dispatch, laneT[i]), DownloadRGBA(gpu, dev.dispatch, liveT[i])),
						storage == Storage::Full ? L"Full: the lane and render instances write identical bits" : L"Compact: the lane and render instances write identical bits");
			}
		}

		// Audit 2 A: a SplitterFill is bound to the thread of its first Fill; another thread's Fill is refused visibly and
		// does no GPU work; an arena bound to another thread is refused too. The owning thread keeps working.
		BEGIN_TEST_METHOD_ATTRIBUTE(GrainUnitFillRefusesAnotherThreadAndAnotherThreadsArena)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GrainUnitFillRefusesAnotherThreadAndAnotherThreadsArena)
		{
			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = dev.Gpu();
			TexGuard planeGuard(gpu, UploadR16(gpu, MakeCodes(kW, kH, 29u), kW, kH, 64.0));
			pl_tex plane = planeGuard.tex;
			Assert::IsNotNull(plane, L"upload plane");
			GrainSplit::Gpu::Splitter splitter;
			SplitterGuard splitterGuard(gpu, &splitter);
			GrainSplit::Gpu::SplitterFill fill(splitter, gpu, dev.dispatch);
			GrainSplit::Gpu::SplitterFill::Source src;
			src.plane = plane; src.component = 0; src.codeUnit = kCu10in16; src.scale = 1.0; src.B = kB;
			fill.SetSource(src);
			Assert::IsTrue(fill.Fill(1, GrainSplit::GrainTarget{ true, 0 }), Wide(splitter.LastError()).c_str());
			Assert::IsFalse(fill.FillDecision().engaged, L"accepted fill: nothing shown");
			bool other = true;
			std::thread t([&]() { other = fill.Fill(2, GrainSplit::GrainTarget{ true, 0 }); });
			t.join();
			Assert::IsFalse(other, L"another thread's Fill is refused");
			Assert::AreEqual(1u, fill.Fills(), L"no compute for the refused Fill");
			Assert::AreEqual(1u, fill.Refusals(), L"counted");
			Assert::IsTrue(fill.FillDecision().engaged && fill.LastRefusal().find("another thread") != std::string::npos, L"visible, with the reason");
			Assert::IsTrue(fill.Fill(3, GrainSplit::GrainTarget{ true, 0 }), L"the owning thread recovers at once");
			Assert::IsTrue(fill.FillDecision().engaged, L"the cross-thread notice stays for the rest of the frame");
			fill.BeginFrame();
			Assert::IsFalse(fill.FillDecision().engaged, L"and is released on the next frame");

			// An arena bound to another thread (reserved there) is refused on this thread's instance.
			VpSkeleton::PlTexBackend backend(gpu);
			VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend> arena(backend);
			std::thread r([&]() { arena.Reserve(VpSkeleton::ArenaPlan()); });
			r.join();
			src.arena = &arena;
			fill.SetSource(src);
			Assert::IsFalse(fill.Fill(4, GrainSplit::GrainTarget{ true, 0 }), L"another thread's arena is refused");
			Assert::IsTrue(fill.LastRefusal().find("arena") != std::string::npos, L"with the reason");
			Assert::AreEqual(2u, fill.Fills(), L"still no compute for a refused Fill");

			// Finisher MUST 3: Bind() on the owning thread before any Fill; a Fill from any other thread is then refused
			// before GPU work (no first-use race decides the owner).
			GrainSplit::Gpu::Splitter laneSplitter;
			SplitterGuard laneGuard(gpu, &laneSplitter);
			GrainSplit::Gpu::SplitterFill laneFill(laneSplitter, gpu, dev.dispatch);
			bool bound = false;
			std::thread owner([&]() { bound = laneFill.Bind(); });
			owner.join();
			Assert::IsTrue(bound, L"the owning thread binds");
			Assert::IsFalse(laneFill.Bind(), L"another thread cannot take it");
			src.arena = nullptr;
			laneFill.SetSource(src);
			Assert::IsFalse(laneFill.Fill(5, GrainSplit::GrainTarget{ true, 0 }), L"a non-owner Fill is refused");
			Assert::AreEqual(0u, laneFill.Fills(), L"no compute");
			Assert::AreEqual(1u, laneFill.CrossThreadRefusals(), L"counted");
			Assert::IsTrue(laneFill.FillDecision().engaged, L"visible");
		}

		// Audit 2 B: the block grid follows the node's real block edge. At 8K the edge doubles (B = 32): the layout's grid
		// is ceil(w / 32) x ceil(h / 32), it passes the declaration check (the declaration is the upper bound at 16 px), and a
		// grid larger than declared (B = 8) is refused. A fill at B = 32 into node textures succeeds.
		BEGIN_TEST_METHOD_ATTRIBUTE(GrainUnitBlockGridFollowsTheBlockEdge)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GrainUnitBlockGridFollowsTheBlockEdge)
		{
			const VpSkeleton::Registry reg = VpSkeleton::SkeletonProducts();
			const VpSkeleton::ProductDecl& decl = reg.Get(VpSkeleton::kP10GrainSplit);
			VpSkeleton::Dims d8k; d8k.width = 7680; d8k.height = 4320;
			GrainSplit::GrainDesc desc;
			desc.w = 7680; desc.h = 4320; desc.B = 32; desc.scale = 2.0; desc.codeUnit = kCu10in16; desc.component = 0;
			const VpSkeleton::ProductTexLayout full32 = GrainSplit::Gpu::GrainLayout(Storage::Full, desc);
			const VpSkeleton::TexShape g = full32.ShapeOf(1, d8k);
			Assert::AreEqual(240u, g.w, L"7680 / 32");
			Assert::AreEqual(135u, g.h, L"4320 / 32");
			Assert::IsTrue(full32.MatchesDecl(decl, d8k), L"B = 32 is within the declared grid");
			desc.B = 16;
			Assert::IsTrue(GrainSplit::Gpu::GrainLayout(Storage::Full, desc).MatchesDecl(decl, d8k), L"B = 16 equals the declared grid");
			desc.B = 8;
			Assert::IsFalse(GrainSplit::Gpu::GrainLayout(Storage::Full, desc).MatchesDecl(decl, d8k), L"a grid larger than declared is refused");
			VpSkeleton::ProductTexLayout wrongFmt = full32;
			wrongFmt.terms[1].fmt = VpSkeleton::TexFormat::RG32F;
			Assert::IsFalse(wrongFmt.MatchesDecl(decl, d8k), L"an absolute term at other bytes per cell is refused");

			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = dev.Gpu();
			TexGuard planeGuard(gpu, UploadR16(gpu, MakeCodes(kW, kH, 31u), kW, kH, 64.0));
			pl_tex plane = planeGuard.tex;
			Assert::IsNotNull(plane, L"upload plane");
			GrainSplit::GrainDesc desc32;
			desc32.w = kW; desc32.h = kH; desc32.B = 32; desc32.scale = 1.0; desc32.codeUnit = kCu10in16; desc32.component = 0;
			VpSkeleton::Dims dims; dims.width = kW; dims.height = kH;
			for (Storage storage : { Storage::Full, Storage::Compact })
			{
				const VpSkeleton::ProductTexLayout layout = GrainSplit::Gpu::GrainLayout(storage, desc32);
				VpSkeleton::PlTexBackend backend(gpu);
				std::vector<pl_tex> tx;
				BackendTexVecGuard txGuard(backend, tx);
				for (size_t i = 0; i < layout.terms.size(); ++i)
					tx.push_back(backend.Create(layout.ShapeOf(i, dims)));
				GrainSplit::Gpu::Splitter splitter;
				SplitterGuard spGuard(gpu, &splitter);
				GrainSplit::Gpu::SplitterFill fill(splitter, gpu, dev.dispatch);
				GrainSplit::Gpu::SplitterFill::Source src;
				src.plane = plane; src.component = 0; src.codeUnit = kCu10in16; src.scale = 1.0; src.B = 32; src.storage = storage;
				fill.SetSource(src);
				fill.SetTargets([&](const GrainSplit::GrainTarget&) {
					GrainSplit::Gpu::Targets t;
					t.split = tx[0];
					if (storage == Storage::Compact) { t.splitB = tx[1]; t.blocks = tx[2]; }
					else t.blocks = tx[1];
					return t;
				}, storage);
				Assert::IsTrue(fill.Fill(5, GrainSplit::GrainTarget{ true, 0 }), Wide("B = 32 fill: " + splitter.LastError()).c_str());
				Assert::AreEqual((kW + 31) / 32, splitter.Out().bw, L"block columns at B = 32");
			}
		}

		// Audit 2 C: Compact requested on a plane that refuses it (a float plane) is laid out as Full (ChooseNodeLayout),
		// so the fill succeeds as Full with the visible storage fallback; targets laid out for a storage the plane no longer
		// grants are refused visibly (the host lays the node out again) instead of failing inside Compute forever.
		BEGIN_TEST_METHOD_ATTRIBUTE(GrainUnitDowngradedCompactIsLaidOutAsFull)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GrainUnitDowngradedCompactIsLaidOutAsFull)
		{
			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = dev.Gpu();
			std::vector<float> v(static_cast<size_t>(kW) * kH);
			for (size_t i = 0; i < v.size(); ++i) v[i] = 0.25f + 0.001f * static_cast<float>(i % 97);
			TexGuard planeGuard(gpu, UploadR32F(gpu, v, kW, kH));
			pl_tex plane = planeGuard.tex;
			Assert::IsNotNull(plane, L"float plane");
			const double cu = 1.0 / 1023.0;
			GrainSplit::GrainDesc desc;
			desc.w = kW; desc.h = kH; desc.B = kB; desc.scale = 1.0; desc.codeUnit = cu; desc.component = 0;
			const GrainSplit::Gpu::NodeLayout nl = GrainSplit::Gpu::ChooseNodeLayout(Storage::Compact, plane->params.format, cu, desc);
			Assert::IsTrue(nl.choice.downgraded && nl.choice.storage == Storage::Full, L"Compact refused for a float plane");
			Assert::IsTrue(GrainSplit::Gpu::StorageFallback(nl.choice).engaged, L"visible");
			Assert::IsTrue(nl.StorageDecision().engaged && nl.StorageDecision().id == "grain split storage", L"the node layout carries the visible decision");
			Assert::AreEqual(size_t(2), nl.layout.terms.size(), L"the node is laid out as Full");
			{
				// Finisher MUST 2: the declaration follows the GRANTED storage, so the downgraded node still allocates.
				VpSkeleton::Dims dd; dd.width = kW; dd.height = kH;
				Assert::IsTrue(nl.layout.MatchesDecl(nl.decl, dd), L"the Full layout matches the granted (Full) declaration");
				Assert::IsFalse(nl.layout.MatchesDecl(GrainSplit::GrainDecl(Storage::Compact), dd), L"the requested (Compact) declaration would refuse it");
			}

			VpSkeleton::PlTexBackend backend(gpu);
			VpSkeleton::Dims dims; dims.width = kW; dims.height = kH;
			std::vector<pl_tex> tx;
			BackendTexVecGuard txGuard(backend, tx);
			for (size_t i = 0; i < nl.layout.terms.size(); ++i)
				tx.push_back(backend.Create(nl.layout.ShapeOf(i, dims)));
			GrainSplit::Gpu::Splitter splitter;
			SplitterGuard spGuard(gpu, &splitter);
			GrainSplit::Gpu::SplitterFill fill(splitter, gpu, dev.dispatch);
			GrainSplit::Gpu::SplitterFill::Source src;
			src.plane = plane; src.component = 0; src.codeUnit = cu; src.scale = 1.0; src.B = kB; src.storage = Storage::Compact;
			fill.SetSource(src);
			auto fullTargets = [&](const GrainSplit::GrainTarget&) { GrainSplit::Gpu::Targets t; t.split = tx[0]; t.blocks = tx[1]; return t; };
			fill.SetTargets(fullTargets, nl.choice.storage);
			Assert::IsTrue(fill.Fill(1, GrainSplit::GrainTarget{ true, 0 }), Wide("downgraded fill: " + fill.LastRefusal() + splitter.LastError()).c_str());
			Assert::IsTrue(splitter.Out().storage == Storage::Full, L"computed as Full into the Full layout");

			// Targets laid out for Compact while the plane grants only Full: refused before Compute, visibly.
			fill.SetTargets(fullTargets, Storage::Compact);
			Assert::IsFalse(fill.Fill(2, GrainSplit::GrainTarget{ true, 0 }), L"a stale layout is refused");
			Assert::IsTrue(fill.FillDecision().engaged && fill.LastRefusal().find("laid out again") != std::string::npos, L"visible, with the reason");
			Assert::AreEqual(1u, fill.Fills(), L"no compute for the refused Fill");
			fill.SetTargets(fullTargets, nl.choice.storage);
			Assert::IsTrue(fill.Fill(3, GrainSplit::GrainTarget{ true, 0 }), L"recovers once laid out again");
		}

		// C5 MUST-2 / R19-27: the context entry Splitter::Compute(OwnerGpuContext&, ...) (the variant owner's path: no device handle,
		// every texture ctx.Allocate'd, the context's dispatch and shared-memory limit) writes the SAME bytes as the plain
		// Compute(gpu, dispatch, ..., Options{seq}) on the same plane: split and blocks bit-identical, the same Frame stamps. Two
		// variants: the default law at B 16 and an eighth scale (1.5) at its block edge 24. It makes exactly the ContextShapesOf
		// textures (the reserve = what is made); one byte under that reserve, or a closed context, refuses visibly and keeps nothing.
		BEGIN_TEST_METHOD_ATTRIBUTE(GrainUnitContextEntryEqualsCompute)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GrainUnitContextEntryEqualsCompute)
		{
			GpuDevice dev;
			Assert::IsTrue(dev.Create(true), L"Could not create the libplacebo WARP test device");
			pl_gpu gpu = dev.Gpu();
			TexGuard planeGuard(gpu, UploadR16(gpu, MakeCodes(kW, kH, 23u), kW, kH, 64.0));
			pl_tex plane = planeGuard.tex;
			Assert::IsNotNull(plane, L"plane");
			Vpv::Skeleton::OwnerGpuDevice device(gpu);
			OwnerDeviceGuard deviceGuard(device);
			const GrainSplit::Params law = GrainSplit::DefaultParams();
			struct Variant { double scale; int B; };
			const Variant variants[2] = { { 1.0, 16 }, { 1.5, 24 } };
			for (const Variant& va : variants)
			{
				const std::wstring tag = L"scale " + std::to_wstring(va.scale) + L", B " + std::to_wstring(va.B) + L": ";
				GrainSplit::Gpu::Splitter reference;
				SplitterGuard refGuard(gpu, &reference);
				GrainSplit::Gpu::Options o;
				o.seq = 41;
				Assert::IsTrue(reference.Compute(gpu, dev.dispatch, plane, 0, kCu10in16, va.scale, va.B, law, o), (tag + Wide(reference.LastError())).c_str());
				const GrainSplit::Gpu::Frame rf = reference.Out();
				const std::vector<float> refSplit = DownloadRGBA(gpu, dev.dispatch, rf.split);
				const std::vector<float> refBlocks = DownloadRGBA(gpu, dev.dispatch, rf.blocks);
				Assert::IsTrue(!refSplit.empty() && !refBlocks.empty(), (tag + L"reference downloaded").c_str());

				const GrainSplit::Gpu::ContextShapes shapes = GrainSplit::Gpu::ContextShapesOf(kW, kH, va.B, law);
				Assert::IsTrue(shapes.Valid() && shapes.Bytes() > 0, (tag + L"the size law gives the shapes").c_str());
				{
					VpSkeleton::OwnerGpuContext ctx(&device, shapes.Bytes());
					GrainSplit::Gpu::Splitter splitter;
					GrainSplit::Gpu::ContextHold hold;
					Assert::IsTrue(splitter.Compute(ctx, plane, 0, kCu10in16, va.scale, va.B, law, 41, hold), (tag + Wide(splitter.LastError())).c_str());
					// after a successful Compute the hold keeps only the two outputs; the five scratch
					// textures are let go after the last pass (the device retires and frees them), so the expected keep-alive count
					// is 2, not 7. The bytes kept are the outputs' bytes; the context still accounted and made all seven (below).
					Assert::AreEqual(size_t(2), hold.keep.size(), (tag + L"two textures kept: split and blocks (the scratch is let go)").c_str());
					Assert::AreEqual(VpSkeleton::ShapeBytes(shapes.split) + VpSkeleton::ShapeBytes(shapes.blocks), hold.bytes,
						(tag + L"the bytes kept are the two outputs'").c_str());
					Assert::AreEqual(shapes.Bytes(), ctx.Used(), (tag + L"all accounted against the context's grant").c_str());
					Assert::AreEqual(uint64_t(7), ctx.Made(), (tag + L"made through the context").c_str());
					const GrainSplit::Gpu::Frame f = splitter.Out();
					Assert::IsTrue(f.w == rf.w && f.h == rf.h && f.bw == rf.bw && f.bh == rf.bh && f.B == rf.B && f.scale == rf.scale &&
						f.codeUnit == rf.codeUnit && f.component == rf.component && f.storage == Storage::Full && f.seq == 41u &&
						f.version == GrainSplit::kUnitVersion && f.splitB == nullptr, (tag + L"the same Frame stamps").c_str());
					Assert::IsTrue(SameBits(DownloadRGBA(gpu, dev.dispatch, f.split), refSplit), (tag + L"split bit-identical to Compute").c_str());
					Assert::IsTrue(SameBits(DownloadRGBA(gpu, dev.dispatch, f.blocks), refBlocks), (tag + L"blocks bit-identical to Compute").c_str());
					ctx.Close();
					GrainSplit::Gpu::Splitter late;
					GrainSplit::Gpu::ContextHold none;
					Assert::IsFalse(late.Compute(ctx, plane, 0, kCu10in16, va.scale, va.B, law, 42, none), (tag + L"a closed context refuses").c_str());
					Assert::IsTrue(none.keep.empty() && late.LastError().find("no GPU context") != std::string::npos, (tag + Wide(late.LastError())).c_str());
				}
				{
					VpSkeleton::OwnerGpuContext under(&device, shapes.Bytes() - 1u);
					GrainSplit::Gpu::Splitter splitter;
					GrainSplit::Gpu::ContextHold hold;
					Assert::IsFalse(splitter.Compute(under, plane, 0, kCu10in16, va.scale, va.B, law, 43, hold), (tag + L"one byte under the reserve refuses").c_str());
					Assert::IsTrue(hold.keep.empty() && hold.bytes == 0u, (tag + L"nothing kept on a refusal").c_str());
					Assert::IsTrue(under.Refused() == 1u && splitter.LastError().find("refused") != std::string::npos, (tag + Wide(splitter.LastError())).c_str());
					Assert::IsTrue(splitter.Out().split == nullptr, (tag + L"no frame on a refusal").c_str());
				}
				reference.Release(gpu);
				device.FlushReleases();
			}
			const Vpv::Skeleton::OwnerGpuDevice::Stats st = device.GetStats();
			Assert::AreEqual(uint64_t(0), st.live, L"every context texture was handed back");
		}

		// GF-P1 S6 (MUST-6 measurement): a 4K luma at B 16 through the memo variant. The context is granted every texture the fill
		// makes (ContextShapesOf: the peak), but the memo's spot keeps only the two outputs once the fill returns, so the memo's
		// GPU bytes after the fill and the seal are split + blocks, not the seven-texture total. Logs the before and after in MB.
		BEGIN_TEST_METHOD_ATTRIBUTE(GrainVariantSpotHoldsOnlyTheOutputs4K)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GrainVariantSpotHoldsOnlyTheOutputs4K)
		{
			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = dev.Gpu();
			const int w = 3840, h = 2160;
			TexGuard planeGuard(gpu, UploadR16(gpu, MakeCodes(w, h, 29u), w, h, 64.0));
			pl_tex plane = planeGuard.tex;
			Assert::IsNotNull(plane, L"the 4K plane");
			const GrainSplit::Gpu::ContextShapes shapes = GrainSplit::Gpu::ContextShapesOf(w, h, kB, GrainSplit::DefaultParams());
			Assert::IsTrue(shapes.Valid() && shapes.Bytes() > 0, L"the size law gives the shapes");
			const uint64_t outputs = VpSkeleton::ShapeBytes(shapes.split) + VpSkeleton::ShapeBytes(shapes.blocks);
			{
				VariantRig rig(gpu, w, h);
				rig.Begin(7, plane);
				{
					const VpSkeleton::AcquireResult res = rig.memo.Acquire(VpSkeleton::kP10GrainSplit, 7, VpSkeleton::AcquireForm::Gpu,
						GrainSplit::Gpu::VariantFor(w, h, 1.0, 10));
					Assert::IsTrue(res.Ok(), Wide(rig.owner.LastError()).c_str());
					Assert::IsTrue(res.status == VpSkeleton::AcquireStatus::FilledAtRead, L"the variant was filled at read");
					Assert::IsNotNull(GrainSplit::Gpu::FrameOf(res), L"a published frame");
					Assert::AreEqual(outputs, rig.memo.GpuBytes(), L"after the fill: the spot is the two outputs");
				}
				const uint64_t live = rig.memo.GpuBytes();
				Assert::AreEqual(outputs, live, L"while frame 7 is live: the memo holds split + blocks only");
				Assert::AreEqual(uint64_t(133228800), live, L"3840x2160 at B 16: 133,228,800 B (127.06 MiB)");
				Assert::IsTrue(live < shapes.Bytes(), L"smaller than the seven-texture total");
				rig.End(7);
				const uint64_t after = rig.memo.GpuBytes();
				char line[240];
				std::snprintf(line, sizeof line, "4K grain variant spot: before (all seven textures) %.2f MB, live (split + blocks) %.2f MB, after OnSeal %.2f MB",
					static_cast<double>(shapes.Bytes()) / 1048576.0, static_cast<double>(live) / 1048576.0, static_cast<double>(after) / 1048576.0);
				Logger::WriteMessage(line);
				Assert::AreEqual(uint64_t(0), after, L"after rig.End(7) (OnSeal): frame-scoped split + blocks spot is released");
			}
		}

		// GF-P1 MUST-6: the variant fill's law is depth-scaled to the variant's code unit (GrainSplit.h DepthScale): the 8-bit and
		// the 12-bit variants equal the CPU GrainSplit::Compute with Params.sourceBits = 8 / 12 on the same codes, within the
		// unit's tolerance (bands 0.002 codes, Wiener share 1e-3, grain level 1e-4 relative: GrainSplitGpuMatchesModel).
		// R1 fix 4 (the control): on a quiet plane (grain energy near the depth-scaled energy floor) the 10-bit law
		// (DefaultParams: the behaviour before MUST-6) DIFFERS from the 8-bit and 12-bit model beyond the same tolerance, so
		// a revert of MUST-6 (the fill ignoring the code unit) fails this test on the model comparison.
		struct LawWorst
		{
			double s = 0.0, f = 0.0, base = 0.0, n = 0.0;
			bool Within() const { return s < 2e-3 && base < 2e-3 && f < 1e-3 && n < 1e-4; }
		};

		static LawWorst CompareToModel(const std::vector<float>& s, const std::vector<float>& b, const GrainSplit::Split& m, const GrainSplit::Plane& y)
		{
			LawWorst w;
			for (size_t i = 0; i < y.v.size(); ++i)
			{
				w.s = (std::max)(w.s, (std::max)(std::fabs(s[i * 4] - m.s1.v[i]), std::fabs(s[i * 4 + 1] - m.s2.v[i])));
				w.f = (std::max)(w.f, std::fabs(s[i * 4 + 2] - m.f.v[i]));
				w.base = (std::max)(w.base, std::fabs(s[i * 4 + 3] - m.base.v[i]));
			}
			for (size_t i = 0; i < m.N.size(); ++i)
				w.n = (std::max)(w.n, std::fabs(b[i * 4] - m.N[i]) / (std::fabs(m.N[i]) + 1e-3));
			return w;
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(GrainVariantLawFollowsTheCodeUnit)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GrainVariantLawFollowsTheCodeUnit)
		{
			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = dev.Gpu();
			// Plane 1: the usual grain on a gradient. Plane 2 (the control): a quiet plane at a low pedestal (10 codes, avoiding
			// float32 cancellation on 300.0f) with sigma = 0.015 codes so 2*N ~ 5e-4 lies between floorE(8-bit) and floorE(10-bit) = 1e-3,
			// making both 8-bit and 12-bit genuinely diverge from the 10-bit law.
			std::vector<double> quiet(static_cast<size_t>(kW) * kH);
			{
				std::mt19937 g(5u);
				std::normal_distribution<double> noise(0.0, 0.015);
				for (int yy = 0; yy < kH; ++yy)
					for (int xx = 0; xx < kW; ++xx)
						quiet[static_cast<size_t>(yy) * kW + xx] = 10.0 + 0.01 * xx + noise(g);
			}
			const std::vector<double> planes[2] = { MakeCodes(kW, kH, 31u), quiet };
			TexGuard tex0Guard(gpu, UploadR16(gpu, planes[0], kW, kH, 64.0));
			TexGuard tex1Guard(gpu, UploadR16(gpu, planes[1], kW, kH, 64.0));
			pl_tex tex[2] = { tex0Guard.tex, tex1Guard.tex };
			Assert::IsNotNull(tex[0], L"plane");
			Assert::IsNotNull(tex[1], L"quiet plane");
			const int depths[2] = { 8, 12 };
			{
				VariantRig rig(gpu, kW, kH);
				for (int pi = 0; pi < 2; ++pi)
				{
					// The CPU plane is the codes the texture holds (the 16-bit value is round(code * 64); one code = 64 values).
					GrainSplit::Plane y(kW, kH);
					for (size_t i = 0; i < planes[pi].size(); ++i)
						y.v[i] = static_cast<double>((std::min)(65535L, (std::max)(0L, std::lround(planes[pi][i] * 64.0)))) / 64.0;
					const uint64_t seq = static_cast<uint64_t>(3 + pi);
					rig.Begin(seq, tex[pi]);
					for (int bits : depths)
					{
						const std::wstring tag = std::wstring(pi == 0 ? L"grain plane, " : L"quiet plane, ") + std::to_wstring(bits) + L"-bit variant: ";
						GrainSplit::Params law = GrainSplit::DefaultParams();
						law.sourceBits = bits;
						const GrainSplit::Split m = GrainSplit::Compute(y, 1.0, kB, law);
						const GrainSplit::Split m10 = GrainSplit::Compute(y, 1.0, kB, GrainSplit::DefaultParams());
						const VpSkeleton::AcquireResult res = rig.memo.Acquire(VpSkeleton::kP10GrainSplit, seq, VpSkeleton::AcquireForm::Gpu,
							GrainSplit::Gpu::VariantFor(kW, kH, 1.0, bits));
						Assert::IsTrue(res.Ok(), (tag + Wide(rig.owner.LastError())).c_str());
						const GrainSplit::Gpu::Frame* f = GrainSplit::Gpu::FrameOf(res);
						Assert::IsNotNull(f, (tag + L"a published frame").c_str());
						const std::vector<float> s = DownloadRGBA(gpu, dev.dispatch, f->split);
						const std::vector<float> b = DownloadRGBA(gpu, dev.dispatch, f->blocks);
						Assert::IsTrue(!s.empty() && !b.empty() && s.size() >= y.v.size() * 4u, (tag + L"downloaded").c_str());
						Assert::IsTrue(b.size() >= m.N.size() * 4u, (tag + L"one grain level per block").c_str());
						const LawWorst own = CompareToModel(s, b, m, y);
						const LawWorst ten = CompareToModel(s, b, m10, y);
						char line[260];
						std::snprintf(line, sizeof line, "%s %d-bit variant: vs its own model |s| %.2e |f| %.2e |base| %.2e N rel %.2e; vs the 10-bit model |s| %.2e |f| %.2e |base| %.2e N rel %.2e",
							pi == 0 ? "grain plane," : "quiet plane,", bits, own.s, own.f, own.base, own.n, ten.s, ten.f, ten.base, ten.n);
						Logger::WriteMessage(line);
						Assert::IsTrue(own.Within(), (tag + L"within tolerance of the depth-scaled model (sourceBits = the code unit)").c_str());
						if (pi == 1)
							Assert::IsFalse(ten.Within(), (tag + L"control: the 10-bit law is NOT within tolerance of this variant, so a revert of the depth scaling goes red").c_str());
					}
					rig.End(seq);
				}
			}
		}

		// GF-P5 S11: the owner GPU device's dispatch is watched by compute-once detector 3: with the detector ON when
		// OwnerDispatch() creates it, a pass run through a variant owner's context (ctx.Dispatch()) arrives as an "owner_gpu" row and
		// is not unattributed; a dispatch created while the detector is OFF installs no callback (the off cost is one flag load), so
		// the same pass leaves no "owner_gpu" row. Asserts on what the callback delivered.
		BEGIN_TEST_METHOD_ATTRIBUTE(OwnerGpuDeviceDispatchIsWatched)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(OwnerGpuDeviceDispatchIsWatched)
		{
			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = dev.Gpu();
			VpSkeleton::TexShape shape;
			shape.w = 16;
			shape.h = 16;
			shape.fmt = VpSkeleton::TexFormat::RGBA32F;
			const uint64_t bytes = VpSkeleton::ShapeBytes(shape);
			{
				// (a) ON when the dispatch is created.
				ComputeOnceOn on;
				Vpv::Skeleton::OwnerGpuDevice device(gpu);
				{
					VpSkeleton::OwnerGpuContext ctx(&device, bytes);
					VpSkeleton::GpuMemoHandle made;
					std::string why;
					Assert::IsTrue(ctx.Allocate(shape, made, why), Wide(why).c_str());
					Assert::IsNotNull(made.resource, L"an owner texture");
					pl_dispatch dispatch = static_cast<pl_dispatch>(ctx.Dispatch());
					Assert::IsNotNull(dispatch, L"the context's dispatch");
					Assert::IsTrue(RunProbePasses(gpu, dispatch, static_cast<pl_tex>(made.resource), 3), L"the probe passes ran");
					const std::vector<GpuAttribution::OwnerRow> owners = GpuAttribution::Global().Owners();
					const GpuAttribution::OwnerRow* row = OwnerRowOf(owners, "owner_gpu");
					Assert::IsNotNull(row, L"a pass through the owner device is charged to owner_gpu");
					Assert::IsTrue(row->passes >= 1u, L"at least one pass delivered to the detector");
					Assert::AreEqual(uint64_t(0), GpuAttribution::Global().UnattributedPasses(), L"and none is unattributed");
					made.keepAlive.reset();
					ctx.Close();
				}
				device.FlushReleases();
				device.Release();
			}
			{
				// (b) OFF when the dispatch is created: nothing is installed, so nothing arrives, though the detector is ON afterwards.
				Vpv::Skeleton::OwnerGpuDevice device(gpu);
				ComputeOnce::SetEnabled(false);
				Assert::IsNotNull(device.OwnerDispatch(), L"the dispatch is made with the detector off");
				ComputeOnceOn on;   // ON from here, registries reset
				VpSkeleton::OwnerGpuContext ctx(&device, bytes);
				VpSkeleton::GpuMemoHandle made;
				std::string why;
				Assert::IsTrue(ctx.Allocate(shape, made, why), Wide(why).c_str());
				Assert::IsTrue(RunProbePasses(gpu, static_cast<pl_dispatch>(ctx.Dispatch()), static_cast<pl_tex>(made.resource), 3),
					L"the probe passes ran");
				Assert::IsNull(OwnerRowOf(GpuAttribution::Global().Owners(), "owner_gpu"), L"a dispatch made while the detector was off is not watched");
				made.keepAlive.reset();
				ctx.Close();
				device.FlushReleases();
				device.Release();
			}
		}

		// GS-155 (L#3): CPU-vs-GPU parity for boundary-bin zero-energy exclusion (q <= 1/12 code^2) with BTB/WTW preserved.
		// Synthetic 10-bit plane (256x384, B=16 -> 16x24 blocks) with four bands:
		//   by =  0.. 4: crushed zero-energy black (luma = 0.0, flat, quiet == 0 <= 1/12) -> bin 0
		//   by =  5..11: grainy BTB (luma = 32.0 < 64, sigma = 2.0, quiet ~ 4.0 > 1/12)   -> bin 0
		//   by = 12..18: grainy WTW (luma = 980.0 > 940, sigma = 2.0, quiet ~ 4.0 > 1/12) -> top bin (levelBins - 1)
		//   by = 19..23: clipped zero-energy white (luma = 1023.0, flat, quiet <= 1/12)   -> top bin (levelBins - 1)
		// Same-input negative control (Rule 3): pre-fix naive percentile over ALL bin-0 / top-bin blocks collapses both
		// boundary levels to ~2^-6 (< 0.05) and crushes interior BTB/WTW block N; protected CPU and GPU both exclude only
		// zero-energy boundary blocks, recover bin 0 and top-bin levels (> 1.0), preserve interior BTB/WTW N (> 1.0), and match.
		BEGIN_TEST_METHOD_ATTRIBUTE(Gs155ZeroEnergyBoundaryExclusionMatchesCpuAndPreservesBtbWtw)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Gs155ZeroEnergyBoundaryExclusionMatchesCpuAndPreservesBtbWtw)
		{
			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = dev.Gpu();

			const int w = 256, h = 384, B = 16;
			const int bw = w / B, bh = h / B;   // 16 x 24 blocks
			const GrainSplit::Params params = GrainSplit::DefaultParams();
			const int topBin = params.levelBins - 1;

			// Build exact 1/64-code-quantized 10-bit plane so CPU and GPU receive bit-identical code values.
			std::vector<double> rawCodes(static_cast<size_t>(w) * h, 0.0);
			GrainSplit::Plane y(w, h, 0.0);
			std::mt19937 rng(155u);
			std::normal_distribution<double> grain(0.0, 2.0);
			for (int py = 0; py < h; ++py)
			{
				const int by = py / B;
				for (int px = 0; px < w; ++px)
				{
					double v = 0.0;
					if (by <= 4)
						v = 0.0;   // crushed zero-energy black
					else if (by <= 11)
						v = (std::min)(63.0, (std::max)(1.0, 32.0 + grain(rng)));     // grainy BTB (< 64)
					else if (by <= 18)
						v = (std::min)(1022.0, (std::max)(941.0, 980.0 + grain(rng))); // grainy WTW (> 940)
					else
						v = 1023.0;   // clipped zero-energy white
					const long q16 = (std::min)(65535L, (std::max)(0L, std::lround(v * 64.0)));
					const double exactCode = static_cast<double>(q16) / 64.0;
					const size_t idx = static_cast<size_t>(py) * w + px;
					rawCodes[idx] = exactCode;
					y.v[idx] = exactCode;
				}
			}

			// Independent CPU reference: full Compute plus per-block quiet / blockLuma to inspect CPU NLF table and run
			// the same-input pre-fix naive negative control.
			const GrainSplit::Split cpuSplit = GrainSplit::Compute(y, 1.0, B, params);
			const size_t nb = static_cast<size_t>(bw) * bh;
			std::vector<double> cpuQuiet(nb, 0.0), cpuBlockLuma(nb, 0.0);
			{
				const GrainSplit::Plane g1 = GrainSplit::Gauss(y, params.sigmaFine);
				const GrainSplit::Plane yh = GrainSplit::V3Half(y);
				const GrainSplit::Plane gbh = GrainSplit::V3HalfBlur(yh, params.sigmaBase);
				GrainSplit::Plane d(w, h);
				for (int py = 0; py < h; ++py)
					for (int px = 0; px < w; ++px)
					{
						const double gb = GrainSplit::V3LowAt(gbh, px, py);
						const double d1 = y.at(px, py) - g1.at(px, py);
						const double d2 = g1.at(px, py) - gb;
						d.at(px, py) = d1 + d2;
					}
				for (int by = 0; by < bh; ++by)
					for (int bx = 0; bx < bw; ++bx)
					{
						std::vector<double> e;
						for (int sj = 0; sj < params.subBlocks; ++sj)
							for (int si = 0; si < params.subBlocks; ++si)
							{
								const int x0 = bx * B + si * B / params.subBlocks, x1 = (std::min)(w, bx * B + (si + 1) * B / params.subBlocks);
								const int y0 = by * B + sj * B / params.subBlocks, y1 = (std::min)(h, by * B + (sj + 1) * B / params.subBlocks);
								if (x1 <= x0 || y1 <= y0) continue;
								double sum = 0.0;
								for (int yy = y0; yy < y1; ++yy)
									for (int xx = x0; xx < x1; ++xx) sum += d.at(xx, yy) * d.at(xx, yy);
								e.push_back(sum / static_cast<double>((x1 - x0) * (y1 - y0)));
							}
						std::sort(e.begin(), e.end());
						const size_t nq = (std::min)(e.size(), static_cast<size_t>((std::max)(1, params.quietSubBlocks)));
						double m = 0.0;
						for (size_t i = 0; i < nq; ++i) m += e[i];
						const size_t bi = static_cast<size_t>(by) * bw + bx;
						cpuQuiet[bi] = nq ? params.grainCal * m / static_cast<double>(nq) : 0.0;
						cpuBlockLuma[bi] = GrainSplit::V3LowAt(gbh, (std::min)(bx * B + B / 2, w - 1), (std::min)(by * B + B / 2, h - 1));
					}
			}

			// Same-input negative control (Rule 3): pre-fix naive 10th percentile WITHOUT GS-155 boundary zero-energy exclusion.
			std::vector<double> naiveLevel(static_cast<size_t>(params.levelBins), 0.0);
			std::vector<bool> naiveValid(static_cast<size_t>(params.levelBins), false);
			{
				const double cs = GrainSplit::DepthScale(params.sourceBits), es = cs * cs;
				std::vector<std::vector<int>> keys(static_cast<size_t>(params.levelBins));
				for (size_t i = 0; i < cpuQuiet.size(); ++i)
				{
					const int bin = GrainSplit::LevelBin(cpuBlockLuma[i] / cs, params);
					keys[static_cast<size_t>(bin)].push_back(GrainSplit::LevelKey(cpuQuiet[i] / es));
				}
				for (int j = 0; j < params.levelBins; ++j)
				{
					std::vector<int>& k = keys[static_cast<size_t>(j)];
					const int n = static_cast<int>(k.size());
					naiveValid[static_cast<size_t>(j)] = n >= params.levelMinBlocks && n > 0;
					if (!naiveValid[static_cast<size_t>(j)]) continue;
					std::sort(k.begin(), k.end());
					const int r = (params.levelPercentile * n + 99) / 100;
					naiveLevel[static_cast<size_t>(j)] = GrainSplit::LevelOfKey(k[static_cast<size_t>((std::max)(1, r) - 1)]);
				}
			}
			Assert::IsTrue(naiveValid[0] && naiveLevel[0] < 0.05,
				L"negative control: pre-fix naive bin-0 percentile collapses toward zero under crushed black blocks");
			Assert::IsTrue(naiveValid[static_cast<size_t>(topBin)] && naiveLevel[static_cast<size_t>(topBin)] < 0.05,
				L"negative control: pre-fix naive top-bin percentile collapses toward zero under clipped white blocks");

			// Protected CPU NLF table on the exact same plane.
			std::vector<double> cpuLevel(static_cast<size_t>(params.levelBins), 0.0);
			std::unique_ptr<bool[]> cpuValid(new bool[static_cast<size_t>(params.levelBins)]);
			GrainSplit::GrainLevelTable(cpuQuiet, cpuBlockLuma, params, cpuLevel.data(), cpuValid.get());
			Assert::IsTrue(cpuValid[0] && cpuLevel[0] > 1.0,
				L"CPU GS-155: bin 0 recovers grainy BTB level (> 1.0) despite crushed flat black blocks");
			Assert::IsTrue(cpuValid[topBin] && cpuLevel[static_cast<size_t>(topBin)] > 1.0,
				L"CPU GS-155: top bin recovers grainy WTW level (> 1.0) despite clipped flat white blocks");

			// GPU execution with caller-supplied scratch textures (including `level`) so we inspect the GPU NLF table directly.
			struct GpuGuard
			{
				pl_gpu gpu = nullptr;
				pl_tex plane = nullptr;
				GrainSplit::Gpu::Splitter splitter;
				GrainSplit::Gpu::Scratch scratch;
				explicit GpuGuard(pl_gpu devGpu) : gpu(devGpu) {}
				~GpuGuard()
				{
					splitter.Release(gpu);
					for (pl_tex* t : { &scratch.tmp, &scratch.low, &scratch.part, &scratch.quiet, &scratch.level, &plane })
						if (gpu && *t) { pl_tex_destroy(gpu, t); *t = nullptr; }
				}
			};
			GpuGuard g(gpu);

			g.plane = UploadR16(gpu, rawCodes, w, h, 64.0);
			Assert::IsNotNull(g.plane, L"upload synthetic GS-155 10-bit plane");
			const GrainSplit::Gpu::ContextShapes shapes = GrainSplit::Gpu::ContextShapesOf(w, h, B, params);
			Assert::IsTrue(shapes.Valid(), L"valid scratch shapes");
			VpSkeleton::PlTexBackend backend(gpu);
			g.scratch.tmp = backend.Create(shapes.tmp);
			g.scratch.low = backend.Create(shapes.low);
			g.scratch.part = backend.Create(shapes.part);
			g.scratch.quiet = backend.Create(shapes.quiet);
			g.scratch.level = backend.Create(shapes.level);
			Assert::IsTrue(g.scratch.All(), L"allocated GPU scratch textures including level table");

			GrainSplit::Gpu::Options opts;
			opts.storage = Storage::Full;
			opts.scratch = g.scratch;
			Assert::IsTrue(g.splitter.Compute(gpu, dev.dispatch, g.plane, 0, kCu10in16, 1.0, B, params, opts),
				Wide(g.splitter.LastError()).c_str());

			const std::vector<float> gpuLevel = DownloadRGBA(gpu, dev.dispatch, g.scratch.level);
			const std::vector<float> gpuBlocks = DownloadRGBA(gpu, dev.dispatch, g.splitter.Out().blocks);
			const std::vector<float> gpuSplit = DownloadRGBA(gpu, dev.dispatch, g.splitter.Out().split);
			Assert::AreEqual(static_cast<size_t>(params.levelBins) * 4u, gpuLevel.size(), L"downloaded GPU level table");
			Assert::AreEqual(nb * 4u, gpuBlocks.size(), L"downloaded GPU blocks");
			Assert::AreEqual(static_cast<size_t>(w) * h * 4u, gpuSplit.size(), L"downloaded GPU split");

			char msg[320];
			std::snprintf(msg, sizeof msg,
				"GS-155 bin0: naive %.4f | CPU %.4f (valid %d) | GPU %.4f (valid %.0f) || topBin(%d): naive %.4f | CPU %.4f (valid %d) | GPU %.4f (valid %.0f)",
				naiveLevel[0], cpuLevel[0], cpuValid[0] ? 1 : 0, gpuLevel[0], gpuLevel[1],
				topBin, naiveLevel[static_cast<size_t>(topBin)], cpuLevel[static_cast<size_t>(topBin)], cpuValid[topBin] ? 1 : 0,
				gpuLevel[static_cast<size_t>(topBin) * 4u], gpuLevel[static_cast<size_t>(topBin) * 4u + 1u]);
			Logger::WriteMessage(msg);

			// Verify GPU boundary-bin NLF recovery and full-table parity with CPU.
			const auto relErr = [](double got, double ref) { return std::fabs(got - ref) / (std::max)(std::fabs(ref), 1e-2); };
			Assert::IsTrue(gpuLevel[1] > 0.5f && gpuLevel[0] > 1.0f,
				L"GPU GS-155: bin 0 is valid and recovers grainy BTB level (> 1.0, not collapsed by crushed black)");
			Assert::IsTrue(gpuLevel[static_cast<size_t>(topBin) * 4u + 1u] > 0.5f && gpuLevel[static_cast<size_t>(topBin) * 4u] > 1.0f,
				L"GPU GS-155: top bin is valid and recovers grainy WTW level (> 1.0, not collapsed by clipped white)");
			for (int j = 0; j < params.levelBins; ++j)
			{
				const bool gpuVal = gpuLevel[static_cast<size_t>(j) * 4u + 1u] > 0.5f;
				Assert::AreEqual(cpuValid[j], gpuVal, (L"bin " + std::to_wstring(j) + L": GPU and CPU valid flags agree").c_str());
				if (cpuValid[j])
					Assert::IsTrue(relErr(gpuLevel[static_cast<size_t>(j) * 4u], cpuLevel[static_cast<size_t>(j)]) <= 1e-3,
						(L"bin " + std::to_wstring(j) + L": GPU and CPU NLF level agree within 1e-3 rel").c_str());
			}

			// Verify interior grainy BTB (by = 8, >= 3 blocks from flat black and WTW) and interior grainy WTW (by = 15)
			// retain non-collapsed block grain level N (> 1.0) on both CPU and GPU.
			for (int bx = 0; bx < bw; ++bx)
			{
				const size_t iBtb = static_cast<size_t>(8) * bw + bx;
				const size_t iWtw = static_cast<size_t>(15) * bw + bx;
				Assert::IsTrue(cpuSplit.N[iBtb] > 1.0 && gpuBlocks[iBtb * 4u] > 1.0f,
					L"interior grainy BTB block retains grain level N > 1.0 on both CPU and GPU");
				Assert::IsTrue(cpuSplit.N[iWtw] > 1.0 && gpuBlocks[iWtw * 4u] > 1.0f,
					L"interior grainy WTW block retains grain level N > 1.0 on both CPU and GPU");
			}

			// Full-plane CPU-vs-GPU parity across all blocks and pixels (GrainSplitV3GpuTests contract tolerances).
			double worstN = 0.0, worstS = 0.0, worstSrel = 0.0, worstBase = 0.0, worstF = 0.0;
			for (size_t i = 0; i < nb; ++i)
				worstN = (std::max)(worstN, relErr(gpuBlocks[i * 4u], cpuSplit.N[i]));
			for (size_t i = 0; i < y.v.size(); ++i)
			{
				const double r1 = cpuSplit.s1.v[i], r2 = cpuSplit.s2.v[i];
				const double e1 = std::fabs(gpuSplit[i * 4u] - r1), e2 = std::fabs(gpuSplit[i * 4u + 1u] - r2);
				if (std::fabs(r1) <= 64.0) worstS = (std::max)(worstS, e1); else worstSrel = (std::max)(worstSrel, e1 / std::fabs(r1));
				if (std::fabs(r2) <= 64.0) worstS = (std::max)(worstS, e2); else worstSrel = (std::max)(worstSrel, e2 / std::fabs(r2));
				worstF = (std::max)(worstF, std::fabs(gpuSplit[i * 4u + 2u] - cpuSplit.f.v[i]));
				worstBase = (std::max)(worstBase, std::fabs(gpuSplit[i * 4u + 3u] - cpuSplit.base.v[i]));
			}
			std::snprintf(msg, sizeof msg,
				"GS-155 CPU-vs-GPU parity: worst N rel %.2e, |s1,s2| %.5f (rel %.2e), |base| %.5f, |f| %.6f",
				worstN, worstS, worstSrel, worstBase, worstF);
			Logger::WriteMessage(msg);
			Assert::IsTrue(worstN <= 1e-3, L"GS-155: block N CPU-vs-GPU relative error <= 1e-3");
			Assert::IsTrue(worstS <= 0.05, L"GS-155: |s1|,|s2| CPU-vs-GPU error <= 0.05 code for |s| <= 64");
			Assert::IsTrue(worstSrel <= 1.0 / 1024.0, L"GS-155: |s1|,|s2| CPU-vs-GPU relative error <= 2^-10 for |s| > 64");
			Assert::IsTrue(worstBase <= 0.05, L"GS-155: |base| CPU-vs-GPU error <= 0.05 code");
			Assert::IsTrue(worstF <= 1.0 / 255.0, L"GS-155: |f| CPU-vs-GPU error <= 1/255");
		}

		// POD2-M9 regression test (WARP): midtone NaN/+Inf blocks in LEVEL_BODY must be skipped across ALL bins
		// (not just boundary bins 0 and levelBins-1), keeping the midtone noise-level floor accurate instead of
		// collapsing into histogram key 0 (0.015625).
		BEGIN_TEST_METHOD_ATTRIBUTE(LevelBodyMidtoneNanDoesNotCollapseMidtoneNlf)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LevelBodyMidtoneNanDoesNotCollapseMidtoneNlf)
		{
			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create libplacebo WARP test device");
			pl_gpu gpu = dev.Gpu();

			const int w = 256, h = 256, B = 16;
			const GrainSplit::Params params;   // levelBins = 8, levelPct = 25
			const int midBin = params.levelBins / 2;   // luma ~ 512 / 1024 -> bin 4 (midtone, not boundary!)

			// Build midtone 10-bit plane (codeUnit = 1023.0, codeScale = 1.0) with uniform Gaussian grain sigma = 2.0 codes.
			std::mt19937 rng(20261125u);
			std::normal_distribution<float> dist(0.0f, 2.0f / 1023.0f);
			std::vector<float> cleanPx(static_cast<size_t>(w) * h);
			for (float& v : cleanPx)
				v = 0.56f + dist(rng);   // 0.56 * 1023 ~= 573 -> safely inside midtone bin 4 ([512, 640))

			std::vector<float> nanPx = cleanPx;
			const float qnan = std::numeric_limits<float>::quiet_NaN();
			// Corrupt top 6 of 16 block rows (37.5% > 25th percentile!) with NaN pixels in midtone blocks.
			for (int y = 0; y < 6 * B; ++y)
				for (int x = 0; x < w; ++x)
					if ((x & 15) == 8 && (y & 15) == 8)
						nanPx[static_cast<size_t>(y) * w + x] = qnan;

			pl_fmt r32f = pl_find_fmt(gpu, PL_FMT_FLOAT, 1, 32, 32, PL_FMT_CAP_SAMPLEABLE);
			Assert::IsNotNull(r32f, L"r32f format required");

			auto runLevel = [&](const std::vector<float>& px) -> std::vector<float>
			{
				struct Guard
				{
					pl_gpu g = nullptr;
					pl_tex plane = nullptr;
					GrainSplit::Gpu::Splitter splitter;
					GrainSplit::Gpu::Scratch scratch;
					explicit Guard(pl_gpu d) : g(d) {}
					~Guard()
					{
						splitter.Release(g);
						for (pl_tex* t : { &scratch.tmp, &scratch.low, &scratch.part, &scratch.quiet, &scratch.level, &plane })
							if (g && *t) { pl_tex_destroy(g, t); *t = nullptr; }
					}
				} gd(gpu);

				pl_tex_params tp{};
				tp.w = w; tp.h = h; tp.format = r32f; tp.sampleable = true; tp.initial_data = px.data();
				gd.plane = pl_tex_create(gpu, &tp);
				Assert::IsNotNull(gd.plane);
				const GrainSplit::Gpu::ContextShapes shapes = GrainSplit::Gpu::ContextShapesOf(w, h, B, params);
				Assert::IsTrue(shapes.Valid());
				VpSkeleton::PlTexBackend backend(gpu);
				gd.scratch.tmp = backend.Create(shapes.tmp);
				gd.scratch.low = backend.Create(shapes.low);
				gd.scratch.part = backend.Create(shapes.part);
				gd.scratch.quiet = backend.Create(shapes.quiet);
				gd.scratch.level = backend.Create(shapes.level);
				Assert::IsTrue(gd.scratch.All());

				GrainSplit::Gpu::Options opts;
				opts.storage = Storage::Full;
				opts.scratch = gd.scratch;
				Assert::IsTrue(gd.splitter.Compute(gpu, dev.dispatch, gd.plane, 0, 1.0 / 1023.0, 1.0, B, params, opts),
					Wide(gd.splitter.LastError()).c_str());
				return DownloadRGBA(gpu, dev.dispatch, gd.scratch.level);
			};

			const std::vector<float> cleanLvl = runLevel(cleanPx);
			const std::vector<float> nanLvl = runLevel(nanPx);

			const float cleanMidN = cleanLvl[static_cast<size_t>(midBin) * 4u];
			const float cleanMidValid = cleanLvl[static_cast<size_t>(midBin) * 4u + 1u];
			const float nanMidN = nanLvl[static_cast<size_t>(midBin) * 4u];
			const float nanMidValid = nanLvl[static_cast<size_t>(midBin) * 4u + 1u];

			Assert::IsTrue(cleanMidValid > 0.5f && std::isfinite(cleanMidN) && cleanMidN > 1.0f,
				L"baseline clean midtone NLF must be valid and > 1.0");
			Assert::IsTrue(nanMidValid > 0.5f && std::isfinite(nanMidN) && nanMidN > 1.0f,
				L"POD2-M9: midtone NaN blocks must be skipped so midtone NLF remains valid and > 1.0");
			Assert::IsTrue(std::fabs(nanMidN - cleanMidN) / cleanMidN < 0.35f,
				(L"POD2-M9: midtone NLF with 37.5% NaN blocks must stay close to clean NLF (clean=" +
					std::to_wstring(cleanMidN) + L", nan=" + std::to_wstring(nanMidN) + L")").c_str());

			// Negative control: without the midtone NaN guard, 96/256 NaN blocks mapped via max(NaN, 0.015625)
			// fill histogram bin 0 past the 25th percentile (96 >= 64), collapsing NLF to 0.015625 (>50x collapse).
			const int totalBlocks = (w / B) * (h / B);
			const int nanBlocks = 6 * (w / B);
			const int rank25 = (params.levelPercentile * totalBlocks + 99) / 100;
			Assert::IsTrue(nanBlocks >= rank25, L"negative control: 37.5% NaN blocks exceed 25th-percentile rank");
			const float unguardedCollapse = 0.015625f;
			Assert::IsTrue(cleanMidN / unguardedCollapse > 50.0f && nanMidN / unguardedCollapse > 50.0f,
				L"negative control: unguarded NaN->0.015625 collapse would understate midtone NLF by >50x");
		}

		// W4-4 L#7: GrainSplitVariantOwner::FillChroma (kP10cGrainSplitChroma) retains strictly 2 keep-alives (split + blocks)
		// and exact output bytes (ShapeBytes(split) + ShapeBytes(blocks)), freeing all 5 scratch textures after the fill across
		// both semi-planar (2-plane RG16 UV) and planar (3-plane R16 Cb + Cr) P13 source frames.
		BEGIN_TEST_METHOD_ATTRIBUTE(GrainChromaVariantSpotHoldsOnlyTheOutputs)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GrainChromaVariantSpotHoldsOnlyTheOutputs)
		{
			GpuDevice dev;
			Assert::IsTrue(dev.Create(true), L"Could not create libplacebo WARP test device");
			pl_gpu gpu = dev.Gpu();

			const int w = 256, h = 144, cw = 128, ch = 72;
			const std::vector<double> yCodes = MakeCodes(w, h, 301u);
			const std::vector<double> cbCodes = MakeCodes(cw, ch, 302u);
			const std::vector<double> crCodes = MakeCodes(cw, ch, 303u);

			pl_tex lumaTex = UploadR16(gpu, yCodes, w, h, 64.0);
			pl_tex cbTex = UploadR16(gpu, cbCodes, cw, ch, 64.0);
			pl_tex crTex = UploadR16(gpu, crCodes, cw, ch, 64.0);
			std::vector<uint16_t> uvRaw(cbCodes.size() * 2u);
			for (size_t i = 0; i < cbCodes.size(); ++i)
			{
				uvRaw[i * 2u] = static_cast<uint16_t>((std::min)(65535L, (std::max)(0L, std::lround(cbCodes[i] * 64.0))));
				uvRaw[i * 2u + 1u] = static_cast<uint16_t>((std::min)(65535L, (std::max)(0L, std::lround(crCodes[i] * 64.0))));
			}
			pl_tex_params uvp{};
			uvp.w = cw; uvp.h = ch; uvp.format = pl_find_named_fmt(gpu, "rg16"); uvp.sampleable = true; uvp.initial_data = uvRaw.data();
			pl_tex uvTex = pl_tex_create(gpu, &uvp);

			struct RawCleanup
			{
				pl_gpu g;
				pl_tex* y; pl_tex* cb; pl_tex* cr; pl_tex* uv;
				~RawCleanup()
				{
					for (pl_tex* t : { uv, cr, cb, y })
						if (g && t && *t) pl_tex_destroy(g, t);
				}
			} rawGuard{ gpu, &lumaTex, &cbTex, &crTex, &uvTex };
			Assert::IsTrue(lumaTex && cbTex && crTex && uvTex, L"L#7 test source textures uploaded");

			const GrainSplit::Gpu::ContextShapes shapes = GrainSplit::Gpu::ContextShapesOf(cw, ch, kB, GrainSplit::DefaultParams());
			Assert::IsTrue(shapes.Valid() && shapes.Bytes() > 0u, L"L#7 chroma context shapes must be valid");
			const uint64_t wantOutputsBytes = VpSkeleton::ShapeBytes(shapes.split) + VpSkeleton::ShapeBytes(shapes.blocks);
			// Negative control baseline: 7-texture peak (split + blocks + 5 scratch textures) strictly exceeds 2-output retention.
			Assert::IsTrue(wantOutputsBytes > 0u && wantOutputsBytes < shapes.Bytes(),
				L"L#7 negative control: 2-output bytes must be strictly smaller than 7-texture ContextShapesOf peak");

			Vpv::Skeleton::OwnerGpuDevice device(gpu);
			GrainSplit::Gpu::VariantOwner owner;
			VpSkeleton::SkeletonMemo memo;
			struct MemoCleanup
			{
				VpSkeleton::SkeletonMemo* m;
				Vpv::Skeleton::OwnerGpuDevice* d;
				const void* host;
				~MemoCleanup()
				{
					if (m) m->ReleaseGpuSpots();
					if (d) d->Release();
					if (host) Vpv::Capture::SourcePlanes::Forget(host);
				}
			} memoGuard{ &memo, &device, &memo };

			memo.SetHost(&memo);
			memo.SetRenderThread(std::this_thread::get_id());
			memo.SetGpuDispatcherPresent(true);
			memo.SetGpuBudget(true, uint64_t(1) << 32);
			memo.SetGpuDevice(&device);
			Assert::IsTrue(memo.RegisterOwnerFill(VpSkeleton::kP13SourceRing, VpSkeleton::AcquireForm::Gpu,
				Vpv::Capture::SourcePlanes::kUnit, Vpv::Capture::SourcePlanes::MakeOwnerFill())
				== VpSkeleton::SkeletonMemo::Registration::Registered, L"P13 registered");
			Assert::IsTrue(owner.RegisterChroma(memo, cw, ch) == VpSkeleton::SkeletonMemo::Registration::Registered,
				L"kP10cGrainSplitChroma owner registered");

			auto makeBaseSet = [&](uint64_t seq) {
				Vpv::Capture::SourcePlaneSet set;
				set.seq = seq;
				set.tex[0] = lumaTex;
				set.components[0] = 1;
				set.repr.sys = PL_COLOR_SYSTEM_BT_709;
				set.repr.levels = PL_COLOR_LEVELS_LIMITED;
				set.repr.bits.sample_depth = 16;
				set.repr.bits.color_depth = 10;
				set.repr.bits.bit_shift = 6;
				set.origin = "L#7 chroma variant test";
				return set;
			};

			// 1. Single chroma variant spot (seq 51, semi-planar 2-plane Y + UV, plane 1 = Cb):
			//    strictly 2 live keep-alives (split + blocks) and exact output bytes after scratch retirement.
			{
				Vpv::Capture::SourcePlaneSet set = makeBaseSet(51u);
				set.planes = 2;
				set.tex[1] = uvTex;
				set.components[1] = 2;
				Assert::IsTrue(Vpv::Capture::SourcePlanes::Offer(&memo, set), L"offer semi-planar seq 51");

				const VpSkeleton::VariantKey vkCb = GrainSplit::Gpu::ChromaVariantFor(1, cw, ch, 1.0, 10);
				Assert::AreEqual(shapes.Bytes(), GrainSplit::Gpu::VariantOwner::ChromaReserveFor(vkCb),
					L"ChromaReserveFor grants the 7-texture peak during fill");
				{
					const VpSkeleton::AcquireResult r1 = memo.Acquire(VpSkeleton::kP10cGrainSplitChroma, 51u, VpSkeleton::AcquireForm::Gpu, vkCb);
					Assert::IsTrue(r1.Ok() && r1.status == VpSkeleton::AcquireStatus::FilledAtRead, Wide(owner.LastChromaError()).c_str());
					const GrainSplit::Gpu::Frame* f1 = GrainSplit::Gpu::FrameOf(r1);
					Assert::IsTrue(f1 != nullptr && f1->split != nullptr && f1->blocks != nullptr && f1->splitB == nullptr && f1->component == 0,
						L"FillChroma plane 1 (semi-planar UV.r) publishes valid split + blocks on component 0");
					Assert::AreEqual(wantOutputsBytes, r1.gpu.bytes, L"AcquireResult.gpu.bytes equals exact split + blocks bytes");

					// Second reader on the same (seq, variant) reuses the memo spot without recomputing.
					const VpSkeleton::AcquireResult r2 = memo.Acquire(VpSkeleton::kP10cGrainSplitChroma, 51u, VpSkeleton::AcquireForm::Gpu, vkCb);
					Assert::IsTrue(r2.Ok() && r2.status == VpSkeleton::AcquireStatus::Reused && r2.gpu.resource == r1.gpu.resource,
						L"second consumer reuses the cached kP10cGrainSplitChroma variant");
					Assert::AreEqual(uint64_t(1), owner.ChromaComputes(), L"compute-once: FillChroma ran strictly once");
				}
				device.FlushReleases();
				const Vpv::Skeleton::OwnerGpuDevice::Stats heldStats = device.GetStats();
				Assert::AreEqual(uint64_t(2), heldStats.live,
					L"L#7: one kP10cGrainSplitChroma memo spot retains strictly 2 live GPU textures (split + blocks; 5 scratch textures freed)");
				Assert::AreEqual(wantOutputsBytes, memo.GpuBytes(),
					L"L#7: memo.GpuBytes() equals exact split + blocks bytes");

				// Negative controls: invalid chroma plane indices (0 = luma, 3 = out of range) visibly decline and allocate 0 live textures.
				const VpSkeleton::VariantKey vkBad0 = GrainSplit::Gpu::ChromaVariantFor(0, cw, ch, 1.0, 10);
				const VpSkeleton::VariantKey vkBad3 = GrainSplit::Gpu::ChromaVariantFor(3, cw, ch, 1.0, 10);
				Assert::AreEqual(uint64_t(0), GrainSplit::Gpu::VariantOwner::ChromaReserveFor(vkBad0));
				Assert::AreEqual(uint64_t(0), GrainSplit::Gpu::VariantOwner::ChromaReserveFor(vkBad3));
				Assert::IsFalse(memo.Acquire(VpSkeleton::kP10cGrainSplitChroma, 51u, VpSkeleton::AcquireForm::Gpu, vkBad0).Ok(),
					L"negative control: plane 0 must visibly decline on kP10cGrainSplitChroma");
				Assert::IsFalse(memo.Acquire(VpSkeleton::kP10cGrainSplitChroma, 51u, VpSkeleton::AcquireForm::Gpu, vkBad3).Ok(),
					L"negative control: plane 3 must visibly decline on kP10cGrainSplitChroma");
				Assert::AreEqual(uint64_t(2), device.GetStats().live, L"declined chroma variants add zero live textures");

				// Acquire plane 2 (semi-planar UV.g, component 1) and verify bit-exact parity against planar 3-plane Cr below.
				std::vector<float> semiCrSplit;
				{
					const VpSkeleton::AcquireResult rCr = memo.Acquire(VpSkeleton::kP10cGrainSplitChroma, 51u, VpSkeleton::AcquireForm::Gpu,
						GrainSplit::Gpu::ChromaVariantFor(2, cw, ch, 1.0, 10));
					Assert::IsTrue(rCr.Ok(), Wide(owner.LastChromaError()).c_str());
					const GrainSplit::Gpu::Frame* fCr = GrainSplit::Gpu::FrameOf(rCr);
					Assert::IsTrue(fCr != nullptr && fCr->component == 1, L"semi-planar plane 2 reads component 1");
					semiCrSplit = DownloadRGBA(gpu, dev.dispatch, fCr->split);
				}
				device.FlushReleases();
				Assert::AreEqual(uint64_t(4), device.GetStats().live,
					L"two chroma variant spots (Cb + Cr) retain strictly 4 live textures (2 per plane)");
				Assert::AreEqual(uint64_t(2) * wantOutputsBytes, memo.GpuBytes(),
					L"two chroma variant spots report exact 2 * (split + blocks) bytes");

				memo.OnSeal(51u);
				memo.ReleaseGpuSpots();
				Vpv::Capture::SourcePlanes::BeginFrame(&memo);
				device.FlushReleases();
				Assert::AreEqual(uint64_t(0), device.GetStats().live, L"releasing spots frees all kept chroma textures");

				// 2. Planar 3-plane (seq 52, Y + Cb + Cr): plane 2 reads tex[2] component 0 and matches semi-planar UV.g bit-for-bit.
				Vpv::Capture::SourcePlaneSet setPlanar = makeBaseSet(52u);
				setPlanar.planes = 3;
				setPlanar.tex[1] = cbTex; setPlanar.components[1] = 1;
				setPlanar.tex[2] = crTex; setPlanar.components[2] = 1;
				Assert::IsTrue(Vpv::Capture::SourcePlanes::Offer(&memo, setPlanar), L"offer planar seq 52");
				{
					const VpSkeleton::AcquireResult rPlanarCr = memo.Acquire(VpSkeleton::kP10cGrainSplitChroma, 52u, VpSkeleton::AcquireForm::Gpu,
						GrainSplit::Gpu::ChromaVariantFor(2, cw, ch, 1.0, 10));
					Assert::IsTrue(rPlanarCr.Ok(), Wide(owner.LastChromaError()).c_str());
					const GrainSplit::Gpu::Frame* fPlanarCr = GrainSplit::Gpu::FrameOf(rPlanarCr);
					Assert::IsTrue(fPlanarCr != nullptr && fPlanarCr->component == 0 && rPlanarCr.gpu.bytes == wantOutputsBytes,
						L"planar plane 2 reads tex[2] component 0 with exact output bytes");
					Assert::IsTrue(SameBits(DownloadRGBA(gpu, dev.dispatch, fPlanarCr->split), semiCrSplit),
						L"planar Cr and semi-planar UV.g chroma variant splits are bit-identical");
				}
				device.FlushReleases();
				Assert::AreEqual(uint64_t(2), device.GetStats().live, L"planar Cr spot retains strictly 2 live textures");
			}
		}
	
		BEGIN_TEST_METHOD_ATTRIBUTE(WarmUpLaneShadersCompilesChunkedAndWhole32PathsAndRejectsMissingTargets)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(WarmUpLaneShadersCompilesChunkedAndWhole32PathsAndRejectsMissingTargets)
		{
			using namespace GrainUnitGpuTestsNs;
			struct ScopedWarmUpRig
			{
				pl_gpu gpu = nullptr;
				pl_tex src = nullptr, tmp = nullptr, low = nullptr, part = nullptr, quiet = nullptr;
				pl_tex level = nullptr, blocks = nullptr, outFull = nullptr, outA = nullptr, outB = nullptr;
				explicit ScopedWarmUpRig(pl_gpu g) : gpu(g) {}
				~ScopedWarmUpRig()
				{
					if (!gpu) return;
					pl_tex* all[10] = { &src, &tmp, &low, &part, &quiet, &level, &blocks, &outFull, &outA, &outB };
					for (pl_tex* t : all)
						if (*t) pl_tex_destroy(gpu, t);
				}
				ScopedWarmUpRig(const ScopedWarmUpRig&) = delete;
				ScopedWarmUpRig& operator=(const ScopedWarmUpRig&) = delete;
			};

			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = dev.Gpu();

			ScopedWarmUpRig rig(gpu);
			constexpr int w = 32, h = 32;
			const std::vector<double> codes = MakeCodes(w, h, 301u);
			rig.src = UploadR16(gpu, codes, w, h, 64.0);
			Assert::IsNotNull(rig.src, L"alloc warm-up R16 src");

			const pl_fmt f2 = VpvGpu::FloatFormat(gpu, 2);
			const pl_fmt f4 = VpvGpu::FloatFormat(gpu, 4);
			const pl_fmt rg16f = pl_find_named_fmt(gpu, "rg16f");
			const pl_fmt rg16 = pl_find_named_fmt(gpu, "rg16");
			Assert::IsTrue(f2 && f4 && rg16f && rg16, L"warm-up formats available");
			Assert::IsTrue(VpvGpu::Ensure(gpu, rig.tmp, w, h, f2), L"alloc tmp");
			Assert::IsTrue(VpvGpu::Ensure(gpu, rig.low, w, h, f2), L"alloc low");
			Assert::IsTrue(VpvGpu::Ensure(gpu, rig.part, w, h, f4), L"alloc part");
			Assert::IsTrue(VpvGpu::Ensure(gpu, rig.quiet, w, h, f4), L"alloc quiet");
			Assert::IsTrue(VpvGpu::Ensure(gpu, rig.level, w, h, f4), L"alloc level");
			Assert::IsTrue(VpvGpu::Ensure(gpu, rig.blocks, w, h, f4), L"alloc blocks");
			Assert::IsTrue(VpvGpu::Ensure(gpu, rig.outFull, w, h, f4), L"alloc outFull");
			Assert::IsTrue(VpvGpu::Ensure(gpu, rig.outA, w, h, rg16f), L"alloc outA");
			Assert::IsTrue(VpvGpu::Ensure(gpu, rig.outB, w, h, rg16), L"alloc outB");

			auto makeBaseTex = [&]() -> GrainSplit::Gpu::WarmUpTextures {
				GrainSplit::Gpu::WarmUpTextures wt;
				wt.src = rig.src;
				wt.tmp = rig.tmp;
				wt.low = rig.low;
				wt.part = rig.part;
				wt.quiet = rig.quiet;
				wt.level = rig.level;
				wt.blocks = rig.blocks;
				return wt;
			};

			const GrainSplit::Params law10 = GrainSplit::DefaultParams();
			GrainSplit::Params law16 = law10;
			law16.sourceBits = 16;
			constexpr double cu16 = 1.0 / 65535.0;

			// Positive matrix: (B=16, scale=1.0) chunked STATS and (B=32, scale=2.0) Whole32 STATS across Full, Compact, and 16-bit downgraded Compact.
			const int bs[2] = { 16, 32 };
			const double scales[2] = { 1.0, 2.0 };
			for (int i = 0; i < 2; ++i)
			{
				std::string err;
				GrainSplit::Gpu::WarmUpTextures wtFull = makeBaseTex();
				wtFull.outFull = rig.outFull;
				Assert::IsTrue(GrainSplit::Gpu::WarmUpLaneShaders(gpu, dev.dispatch, w, h, 0, kCu10in16,
					scales[i], bs[i], law10, Storage::Full, wtFull, err), Wide(err).c_str());
				Assert::IsTrue(err.empty(), L"Full warm-up clears error");

				GrainSplit::Gpu::WarmUpTextures wtComp = makeBaseTex();
				wtComp.outA = rig.outA;
				wtComp.outB = rig.outB;
				Assert::IsTrue(GrainSplit::Gpu::WarmUpLaneShaders(gpu, dev.dispatch, w, h, 0, kCu10in16,
					scales[i], bs[i], law10, Storage::Compact, wtComp, err), Wide(err).c_str());
				Assert::IsTrue(err.empty(), L"Compact warm-up clears error");

				// 16-bit 1/65535 requested as Compact downgrades via ChooseStorage to Full and requires outFull (even with outA/outB null).
				GrainSplit::Gpu::WarmUpTextures wtDown16 = makeBaseTex();
				wtDown16.outFull = rig.outFull;
				Assert::IsTrue(GrainSplit::Gpu::WarmUpLaneShaders(gpu, dev.dispatch, w, h, 0, cu16,
					scales[i], bs[i], law16, Storage::Compact, wtDown16, err), Wide(err).c_str());
				Assert::IsTrue(err.empty(), L"16-bit downgraded Compact warm-up succeeds with outFull");
			}

			// Negative control 1: missing outB on Storage::Compact returns false with non-empty error.
			{
				std::string err;
				GrainSplit::Gpu::WarmUpTextures wtMissingB = makeBaseTex();
				wtMissingB.outA = rig.outA;
				wtMissingB.outB = nullptr;
				Assert::IsFalse(GrainSplit::Gpu::WarmUpLaneShaders(gpu, dev.dispatch, w, h, 0, kCu10in16,
					1.0, 16, law10, Storage::Compact, wtMissingB, err),
					L"negative control: Compact warm-up with outB == nullptr must fail");
				Assert::IsTrue(err.find("missing output") != std::string::npos, Wide(err).c_str());
			}

			// Negative control 2: missing outFull on 16-bit 1/65535 downgraded Compact (even when outA & outB are supplied) returns false.
			{
				std::string err;
				GrainSplit::Gpu::WarmUpTextures wtMissingFull16 = makeBaseTex();
				wtMissingFull16.outA = rig.outA;
				wtMissingFull16.outB = rig.outB;
				wtMissingFull16.outFull = nullptr;
				Assert::IsFalse(GrainSplit::Gpu::WarmUpLaneShaders(gpu, dev.dispatch, w, h, 0, cu16,
					1.0, 16, law16, Storage::Compact, wtMissingFull16, err),
					L"negative control: 16-bit downgraded Compact warm-up without outFull must fail");
				Assert::IsTrue(err.find("missing output") != std::string::npos, Wide(err).c_str());
			}

			// Negative control 3: non-finite scale = +Inf returns false with non-empty error.
			{
				std::string err;
				GrainSplit::Gpu::WarmUpTextures wtInf = makeBaseTex();
				wtInf.outFull = rig.outFull;
				Assert::IsFalse(GrainSplit::Gpu::WarmUpLaneShaders(gpu, dev.dispatch, w, h, 0, kCu10in16,
					std::numeric_limits<double>::infinity(), 16, law10, Storage::Full, wtInf, err),
					L"negative control: scale = +Inf must fail WarmUpLaneShaders validation");
				Assert::IsFalse(err.empty(), L"non-finite scale failure populates error");
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(ViewGlslEnergiesTiltAndCrAccessorsCompileAndMatchAcrossLayoutsOnWarp)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ViewGlslEnergiesTiltAndCrAccessorsCompileAndMatchAcrossLayoutsOnWarp)
		{
			using namespace GrainUnitGpuTestsNs;
			struct LocalTexGuard
			{
				pl_gpu gpu = nullptr;
				pl_tex tex = nullptr;
				LocalTexGuard(pl_gpu g, pl_tex t) : gpu(g), tex(t) {}
				~LocalTexGuard() { if (gpu && tex) pl_tex_destroy(gpu, &tex); }
				LocalTexGuard(const LocalTexGuard&) = delete;
				LocalTexGuard& operator=(const LocalTexGuard&) = delete;
			};
			struct LocalSplitterGuard
			{
				pl_gpu gpu = nullptr;
				GrainSplit::Gpu::Splitter splitter;
				explicit LocalSplitterGuard(pl_gpu g) : gpu(g) {}
				~LocalSplitterGuard() { if (gpu) splitter.Release(gpu); }
				LocalSplitterGuard(const LocalSplitterGuard&) = delete;
				LocalSplitterGuard& operator=(const LocalSplitterGuard&) = delete;
			};

			GpuDevice dev;
			Assert::IsTrue(dev.Create(true), L"Could not create the libplacebo WARP test device");
			pl_gpu gpu = dev.Gpu();

			constexpr int w = 256, h = 144, B = 16;
			std::vector<double> cbCodes(static_cast<size_t>(w * h)), crCodes(static_cast<size_t>(w * h));
			std::mt19937 rngCb(53u), rngCr(97u);
			std::normal_distribution<double> noise(0.0, 2.0);
			for (int y = 0; y < h; ++y)
			{
				for (int x = 0; x < w; ++x)
				{
					const size_t idx = static_cast<size_t>(y * w + x);
					double v = (x < w / 2)
						? (260.0 + 0.5 * x + 0.3 * y)
						: (380.0 + 18.0 * std::sin(0.9 * x) * std::cos(0.8 * y));
					cbCodes[idx] = (std::min)(1000.0, (std::max)(30.0, v + noise(rngCb)));
					crCodes[idx] = (std::min)(1000.0, (std::max)(30.0, 1020.0 - v + noise(rngCr)));
				}
			}

			LocalTexGuard cbTex(gpu, UploadR16(gpu, cbCodes, w, h, 64.0));
			LocalTexGuard crTex(gpu, UploadR16(gpu, crCodes, w, h, 64.0));
			Assert::IsNotNull(cbTex.tex, L"upload Cb plane");
			Assert::IsNotNull(crTex.tex, L"upload Cr plane");

			std::vector<float> crFetch[2], crBlocks[2];
			for (int mode = 0; mode < 2; ++mode)
			{
				const Storage st = (mode == 0) ? Storage::Full : Storage::Compact;
				LocalSplitterGuard spCb(gpu), spCr(gpu);
				GrainSplit::Gpu::Options o;
				o.storage = st;
				Assert::IsTrue(spCb.splitter.Compute(gpu, dev.dispatch, cbTex.tex, 0, kCu10in16, 1.0, B, GrainSplit::Params(), o),
					Wide(spCb.splitter.LastError()).c_str());
				Assert::IsTrue(spCr.splitter.Compute(gpu, dev.dispatch, crTex.tex, 0, kCu10in16, 1.0, B, GrainSplit::Params(), o),
					Wide(spCr.splitter.LastError()).c_str());

				const GrainSplit::Gpu::Frame& fCb = spCb.splitter.Out();
				const GrainSplit::Gpu::Frame& fCr = spCr.splitter.Out();

				std::vector<pl_shader_desc> desc;
				GrainSplit::Gpu::BindView(fCb, desc);
				GrainSplit::Gpu::BindViewCr(fCr, desc);
				Assert::AreEqual(static_cast<size_t>(mode == 0 ? 4 : 6), desc.size(), L"BindView + BindViewCr descriptor count");
				const char* const wantFull[4] = { "split", "gblocks", "split_cr", "gblocks_cr" };
				const char* const wantComp[6] = { "gs_a", "gs_b", "gblocks", "gs_a_cr", "gs_b_cr", "gblocks_cr" };
				for (size_t i = 0; i < desc.size(); ++i)
				{
					const char* expectedName = (mode == 0) ? wantFull[i] : wantComp[i];
					Assert::IsTrue(std::strcmp(desc[i].desc.name, expectedName) == 0,
						Wide(std::string("unexpected descriptor name: ") + desc[i].desc.name).c_str());
					Assert::IsTrue(desc[i].desc.type == PL_DESC_SAMPLED_TEX, L"sampled view texture");
				}

				const pl_fmt f4 = VpvGpu::FloatFormat(gpu, 4);
				pl_tex rawCbFetch = nullptr, rawCrFetch = nullptr, rawCbMod = nullptr, rawCrBlk = nullptr;
				Assert::IsTrue(VpvGpu::Ensure(gpu, rawCbFetch, fCb.w, fCb.h, f4), L"alloc out_cb_fetch");
				LocalTexGuard outCbFetch(gpu, rawCbFetch);
				Assert::IsTrue(VpvGpu::Ensure(gpu, rawCrFetch, fCr.w, fCr.h, f4), L"alloc out_cr_fetch");
				LocalTexGuard outCrFetch(gpu, rawCrFetch);
				Assert::IsTrue(VpvGpu::Ensure(gpu, rawCbMod, fCb.bw, fCb.bh, f4), L"alloc out_cb_mod");
				LocalTexGuard outCbMod(gpu, rawCbMod);
				Assert::IsTrue(VpvGpu::Ensure(gpu, rawCrBlk, fCr.bw, fCr.bh, f4), L"alloc out_cr_blk");
				LocalTexGuard outCrBlk(gpu, rawCrBlk);

				desc.push_back(VpvGpu::Storage("out_cb_fetch", outCbFetch.tex));
				desc.push_back(VpvGpu::Storage("out_cr_fetch", outCrFetch.tex));
				desc.push_back(VpvGpu::Storage("out_cb_mod", outCbMod.tex));
				desc.push_back(VpvGpu::Storage("out_cr_blk", outCrBlk.tex));

				const std::string hdr = GrainSplit::Gpu::ViewGlsl(st, kCu10in16) +
					GrainSplit::Gpu::ViewGlslCr(st, kCu10in16) +
					VpvGpu::DefineInt("TW", fCb.w) + VpvGpu::DefineInt("TH", fCb.h) +
					VpvGpu::DefineInt("TBW", fCb.bw) + VpvGpu::DefineInt("TBH", fCb.bh);
				const bool ran = VpvGpu::Pass(dev.dispatch, "grain split energies/tilt + Cr accessor test", hdr, R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
if (p.x < TW && p.y < TH)
{
    imageStore(out_cb_fetch, p, gs_fetch(p));
    imageStore(out_cr_fetch, p, gs_fetch_cr(p));
}
if (p.x < TBW && p.y < TBH)
{
    imageStore(out_cb_mod, p, vec4(gs_energies(p), gs_tilt(p), float(GS_HAS_ENERGIES)));
    imageStore(out_cr_blk, p, vec4(gs_blocks(p), gs_blocks_cr(p)));
}
)GLSL", desc.data(), static_cast<int>(desc.size()), nullptr, 0, (fCb.w + 15) / 16, (fCb.h + 15) / 16, 0);
				Assert::IsTrue(ran, L"ViewGlsl + ViewGlslCr shader must compile and dispatch on WARP");

				const std::vector<float> cbFetch = DownloadRGBA(gpu, dev.dispatch, outCbFetch.tex);
				crFetch[mode] = DownloadRGBA(gpu, dev.dispatch, outCrFetch.tex);
				const std::vector<float> cbMod = DownloadRGBA(gpu, dev.dispatch, outCbMod.tex);
				crBlocks[mode] = DownloadRGBA(gpu, dev.dispatch, outCrBlk.tex);
				const std::vector<float> rawCbBlocks = DownloadRGBA(gpu, dev.dispatch, fCb.blocks);
				const std::vector<float> rawCrBlocks = DownloadRGBA(gpu, dev.dispatch, fCr.blocks);

				const size_t nBlocks = static_cast<size_t>(fCb.bw) * static_cast<size_t>(fCb.bh);
				double maxCbCrBaseDiff = 0.0;
				for (size_t i = 0; i < cbFetch.size() / 4u; ++i)
					maxCbCrBaseDiff = (std::max)(maxCbCrBaseDiff,
						std::fabs(static_cast<double>(crFetch[mode][i * 4u + 3u]) - static_cast<double>(cbFetch[i * 4u + 3u])));
				Assert::IsTrue(maxCbCrBaseDiff > 100.0,
					L"negative control: gs_fetch_cr must read Cr split and differ strongly from Cb gs_fetch");

				for (size_t b = 0; b < nBlocks; ++b)
				{
					Assert::AreEqual(rawCrBlocks[b * 4u + 0u], crBlocks[mode][b * 4u + 2u], 0.0f, L"gs_blocks_cr.x == Cr N");
					Assert::AreEqual(rawCrBlocks[b * 4u + 1u], crBlocks[mode][b * 4u + 3u], 0.0f, L"gs_blocks_cr.y == Cr e3");
				}

				if (mode == 0)
				{
					const std::vector<float> rawCrSplit = DownloadRGBA(gpu, dev.dispatch, fCr.split);
					Assert::IsTrue(SameBits(rawCrSplit, crFetch[0]), L"Full gs_fetch_cr equals stored Cr split texels bit-for-bit");
					for (size_t b = 0; b < nBlocks; ++b)
					{
						Assert::AreEqual(-1.0f, cbMod[b * 4u + 0u], 0.0f, L"Full gs_energies.x == -1");
						Assert::AreEqual(-1.0f, cbMod[b * 4u + 1u], 0.0f, L"Full gs_energies.y == -1");
						Assert::AreEqual(0.0f, cbMod[b * 4u + 2u], 0.0f, L"Full gs_tilt == 0");
						Assert::AreEqual(0.0f, cbMod[b * 4u + 3u], 0.0f, L"Full GS_HAS_ENERGIES == 0");
					}
				}
				else
				{
					float minTilt = 1e9f, maxTilt = -1e9f;
					for (size_t b = 0; b < nBlocks; ++b)
					{
						const float e1 = rawCbBlocks[b * 4u + 2u];
						const float e2 = rawCbBlocks[b * 4u + 3u];
						const float expectedTilt = std::log2((e1 + 1e-3f) / (e2 + 1e-3f));
						Assert::AreEqual(e1, cbMod[b * 4u + 0u], 0.0f, L"Compact gs_energies.x == blocks.z (e1)");
						Assert::AreEqual(e2, cbMod[b * 4u + 1u], 0.0f, L"Compact gs_energies.y == blocks.w (e2)");
						Assert::AreEqual(expectedTilt, cbMod[b * 4u + 2u], 1e-5f, L"Compact gs_tilt matches log2((e1+1e-3)/(e2+1e-3))");
						Assert::AreEqual(1.0f, cbMod[b * 4u + 3u], 0.0f, L"Compact GS_HAS_ENERGIES == 1");
						minTilt = (std::min)(minTilt, cbMod[b * 4u + 2u]);
						maxTilt = (std::max)(maxTilt, cbMod[b * 4u + 2u]);
					}
					Assert::IsTrue(maxTilt - minTilt > 0.25f, L"Compact gs_tilt spans non-trivial spectral tilt");
				}
			}

			double worstCrS = 0.0, worstCrSrel = 0.0, worstCrF = 0.0, worstCrBase = 0.0;
			for (size_t i = 0; i < crFetch[0].size() / 4u; ++i)
			{
				for (int c = 0; c < 2; ++c)
				{
					const double a = crFetch[0][i * 4u + c], b = crFetch[1][i * 4u + c], d = std::fabs(b - a);
					if (std::fabs(a) <= 64.0) worstCrS = (std::max)(worstCrS, d);
					else worstCrSrel = (std::max)(worstCrSrel, d / std::fabs(a));
				}
				worstCrF = (std::max)(worstCrF, std::fabs(static_cast<double>(crFetch[1][i * 4u + 2u]) - crFetch[0][i * 4u + 2u]));
				worstCrBase = (std::max)(worstCrBase, std::fabs(static_cast<double>(crFetch[1][i * 4u + 3u]) - crFetch[0][i * 4u + 3u]));
			}
			Assert::IsTrue(worstCrS <= 0.05 && worstCrSrel <= 1.0 / 1024.0 && worstCrBase <= 0.05 && worstCrF <= 1.0 / 255.0,
				L"ViewGlslCr Compact vs Full within fp16 / unorm bounds");
		}
	};
}
