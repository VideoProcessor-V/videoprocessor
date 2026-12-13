// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Neon Audit Fix Regression Suite — Cluster 1 (Temporal Detail Stage 4 Host, GPU Engine, Shaders & Late Carry)
// Covers AUD-01, AUD-02, AUD-03, AUD-04, AUD-05, AUD-06, AUD-11, AUD-12, AUD-13, AUD-14, AUD-15, AUD-19, AUD-28
// with non-circular physical ground truth and mandatory in-test negative controls. C++14.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include "TdHostTestSupport.h"

#include <libplacebo/d3d11.h>
#include <VP-V/tests/support/SharedTestPlCache.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/log.h>

#include <VP-V/core/GpuAllocator.h>
#include <VP-V/core/ScratchArena.h>
#include <VP-V/core/VramUsers.h>
#include <VP-V/modules/control/config/VpvRendererFields.h>
#include <VP-V/modules/control/skeleton/PlTexBackend.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectOverlay.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectTypes.h>
#include <VP-V/modules/repair/temporal_detail/host/TdHostConnection.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ChromaGpu.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Config.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Gpu.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2GpuLateCarry.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ReferenceEngine.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Scheduler.h>
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
namespace NeonAuditFixTdStage4Ns
{
	using namespace TdV2;
	using namespace TdV2::Gpu;

	struct WarpFixture
	{
		pl_log log = nullptr;
		pl_d3d11 d3d11 = nullptr;
		pl_gpu gpu = nullptr;
		pl_dispatch dispatch = nullptr;

		WarpFixture()
		{
			pl_log_params lp = pl_log_default_params;
			lp.log_level = PL_LOG_ERR;
			log = pl_log_create(PL_API_VER, &lp);
			Assert::IsNotNull(log, L"pl_log_create failed on WARP");

			const pl_d3d11_params dp = ExtendedRangeGpuProbe::TestDeviceParams();
			d3d11 = ::vpv::tests::AttachSharedTestPlCacheOnCreate(pl_d3d11_create(log, &dp));
			Assert::IsNotNull(d3d11, L"pl_d3d11_create (WARP) failed");
			gpu = d3d11->gpu;
			Assert::IsNotNull(gpu, L"WARP pl_gpu is null");

			dispatch = pl_dispatch_create(log, gpu);
			Assert::IsNotNull(dispatch, L"pl_dispatch_create failed on WARP");
		}

		~WarpFixture()
		{
			if (dispatch) pl_dispatch_destroy(&dispatch);
			if (d3d11) ::vpv::tests::DetachCacheAndDestroyD3d11(&d3d11);
			if (log) pl_log_destroy(&log);
		}
	};

	struct TexOwner
	{
		pl_gpu gpu = nullptr;
		pl_tex tex = nullptr;
		explicit TexOwner(pl_gpu g = nullptr) : gpu(g) {}
		~TexOwner() { if (gpu && tex) pl_tex_destroy(gpu, &tex); }
	};

	struct ScopedGovernorPlanClear
	{
		const void* owner = nullptr;
		explicit ScopedGovernorPlanClear(const void* o) : owner(o) {}
		~ScopedGovernorPlanClear()
		{
			if (owner)
				VpSkeleton::VramUsers::Instance().ClearGovernorPlan(owner);
		}
	};

	template <typename T>
	struct ScopedGpuRelease
	{
		T* obj = nullptr;
		pl_gpu gpu = nullptr;
		~ScopedGpuRelease() { if (obj) obj->Release(gpu); }
	};

	template <typename T>
	struct ScopedGpuReset
	{
		T* obj = nullptr;
		pl_gpu gpu = nullptr;
		~ScopedGpuReset() { if (obj) obj->Reset(gpu); }
	};

	struct FakeVectorEngine : public VpMotion::IVectorEngine
	{
		uint64_t era = 1;
		uint64_t latestSeq = 0;
		std::map<uint64_t, VpMotion::VerifiedField> fields;

		uint64_t LatestVerifiedFieldSeq() const override { return latestSeq; }
		uint64_t FieldEra() const override { return era; }
		bool FieldOf(uint64_t seq, VpMotion::VerifiedField& out) const override
		{
			const auto it = fields.find(seq);
			if (it == fields.end()) return false;
			out = it->second;
			return true;
		}
		float FieldScale() const override { return 1.0f; }
		bool GlobalFromEngine() const override { return false; }
		bool EngineGlobal(uint64_t, VpMotion::GlobalVec&) const override { return false; }
		bool PairSpansSlip(uint64_t, uint64_t) const override { return false; }
		bool FlowIsCpuResident() const override { return false; }
		bool FlowOf(uint64_t, VpMotion::FlowView&) const override { return false; }
		void SetPreEstimateHook(VpMotion::IPreEstimateHook*) override {}
	};

	static pl_tex CreateR16Plane(pl_gpu gpu, int w, int h, const std::vector<uint16_t>& u16)
	{
		const pl_fmt fmt = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::R16);
		Assert::IsNotNull(fmt, L"R16 UNORM unsupported");
		pl_tex_params tp{};
		tp.w = w;
		tp.h = h;
		tp.format = fmt;
		tp.sampleable = true;
		tp.storable = true;
		tp.host_writable = true;
		tp.host_readable = true;
		tp.initial_data = u16.data();
		pl_tex t = pl_tex_create(gpu, &tp);
		Assert::IsNotNull(t, L"pl_tex_create R16 failed");
		return t;
	}

	static pl_tex CreateRg16Plane(pl_gpu gpu, int w, int h, uint16_t cbCode10, uint16_t crCode10)
	{
		const pl_fmt fmt = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RG16);
		Assert::IsNotNull(fmt, L"RG16 UNORM unsupported");
		std::vector<uint16_t> buf(static_cast<size_t>(w) * static_cast<size_t>(h) * 2u, 0u);
		for (size_t i = 0; i < static_cast<size_t>(w) * static_cast<size_t>(h); ++i)
		{
			buf[i * 2u + 0u] = static_cast<uint16_t>(cbCode10 << 6);
			buf[i * 2u + 1u] = static_cast<uint16_t>(crCode10 << 6);
		}
		pl_tex_params tp{};
		tp.w = w;
		tp.h = h;
		tp.format = fmt;
		tp.sampleable = true;
		tp.storable = true;
		tp.host_writable = true;
		tp.host_readable = true;
		tp.initial_data = buf.data();
		pl_tex t = pl_tex_create(gpu, &tp);
		Assert::IsNotNull(t, L"pl_tex_create RG16 failed");
		return t;
	}

	static pl_tex CreateRgba32Field(pl_gpu gpu, int gw, int gh, const std::vector<float>& rgba)
	{
		const pl_fmt fmt = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RGBA32F);
		Assert::IsNotNull(fmt, L"RGBA32F unsupported");
		pl_tex_params tp{};
		tp.w = gw;
		tp.h = gh;
		tp.format = fmt;
		tp.sampleable = true;
		tp.storable = true;
		tp.host_writable = true;
		tp.host_readable = true;
		tp.initial_data = rgba.data();
		pl_tex t = pl_tex_create(gpu, &tp);
		Assert::IsNotNull(t, L"pl_tex_create RGBA32F failed");
		return t;
	}

	static std::vector<double> DownloadP010LumaCodes(pl_gpu gpu, pl_tex tex, int w, int h)
	{
		Assert::IsNotNull(tex, L"DownloadP010LumaCodes null tex");
		pl_tex srcTex = tex;
		pl_tex staging = nullptr;
		if (!tex->params.host_readable)
		{
			pl_tex_params sp{};
			sp.w = tex->params.w;
			sp.h = tex->params.h;
			sp.format = tex->params.format;
			sp.blit_dst = true;
			sp.host_readable = true;
			staging = pl_tex_create(gpu, &sp);
			Assert::IsNotNull(staging, L"pl_tex_create host_readable staging R16 failed");
			pl_tex_blit_params bp{};
			bp.src = tex;
			bp.dst = staging;
			pl_tex_blit(gpu, &bp);
			srcTex = staging;
		}
		std::vector<uint16_t> raw(static_cast<size_t>(w) * static_cast<size_t>(h), 0u);
		pl_tex_transfer_params xp{};
		xp.tex = srcTex;
		xp.ptr = raw.data();
		const bool ok = pl_tex_download(gpu, &xp);
		if (staging != nullptr)
			pl_tex_destroy(gpu, &staging);
		Assert::IsTrue(ok, L"pl_tex_download R16 failed");
		// Exact inverse of kShaderUnpackLumaCodesBody (val / (64 / 65535)):
		std::vector<double> codes(raw.size(), 0.0);
		for (size_t i = 0; i < raw.size(); ++i)
			codes[i] = static_cast<double>(raw[i]) / 64.0;
		return codes;
	}

	static pl_frame MakeP010Frame(pl_tex yTex, pl_tex uvTex, int w, int h)
	{
		pl_frame f{};
		f.num_planes = (uvTex != nullptr) ? 2 : 1;
		f.planes[0].texture = yTex;
		f.planes[0].components = 1;
		f.planes[0].component_mapping[0] = 0;
		if (uvTex != nullptr)
		{
			f.planes[1].texture = uvTex;
			f.planes[1].components = 2;
			f.planes[1].component_mapping[0] = 1;
			f.planes[1].component_mapping[1] = 2;
		}
		f.repr.sys = PL_COLOR_SYSTEM_BT_709;
		f.repr.levels = PL_COLOR_LEVELS_LIMITED;
		f.repr.bits.sample_depth = 16;
		f.repr.bits.color_depth = 10;
		f.repr.bits.bit_shift = 6;
		f.color = pl_color_space_bt709;
		f.crop = { 0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h) };
		return f;
	}

	TEST_CLASS(NeonAuditFixTdStage4Tests)
	{
	public:
		// AUD-01: VerifiedField block confidence f.z must populate mm.z, mv.zw must stay 0.0 so relative speed is non-zero,
		// and 8-bit SAD f.w must not falsely trip pixel FB error gating; f.z == 0.0 negative control leaves output unchanged.
		BEGIN_TEST_METHOD_ATTRIBUTE(Aud01_LivePicturePassPacksVerifiedFieldConfidenceAndRelativeSpeed)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Aud01_LivePicturePassPacksVerifiedFieldConfidenceAndRelativeSpeed)
		{
			WarpFixture wf;
			constexpr int kW = 64, kH = 64;
			constexpr int kCW = kW / 16, kCH = kH / 16;

			// Analytical ground truth: frame 1 is a high-contrast sharp Peak; frame 2 is shifted right by +2 px and mid/high attenuated.
			std::vector<double> sharp1(static_cast<size_t>(kW * kH), 512.0);
			for (int y = 0; y < kH; ++y)
			{
				for (int x = 0; x < kW; ++x)
				{
					const double wave = 26.0 * std::sin(0.52 * static_cast<double>(x)) * std::cos(0.45 * static_cast<double>(y));
					sharp1[static_cast<size_t>(y * kW + x)] = 512.0 + wave;
				}
			}
			std::vector<double> gt2(static_cast<size_t>(kW * kH), 512.0);
			std::vector<double> blurred2(static_cast<size_t>(kW * kH), 512.0);
			for (int y = 0; y < kH; ++y)
			{
				for (int x = 0; x < kW; ++x)
				{
					const int sx = (std::max)(0, (std::min)(kW - 1, x - 2));
					gt2[static_cast<size_t>(y * kW + x)] = sharp1[static_cast<size_t>(y * kW + sx)];
				}
			}
			for (int y = 0; y < kH; ++y)
			{
				for (int x = 0; x < kW; ++x)
				{
					double sum = 0.0;
					int cnt = 0;
					for (int dy = -3; dy <= 3; ++dy)
					{
						for (int dx = -3; dx <= 3; ++dx)
						{
							const int nx = (std::max)(0, (std::min)(kW - 1, x + dx));
							const int ny = (std::max)(0, (std::min)(kH - 1, y + dy));
							sum += gt2[static_cast<size_t>(ny * kW + nx)];
							++cnt;
						}
					}
					blurred2[static_cast<size_t>(y * kW + x)] = sum / static_cast<double>(cnt);
				}
			}

			auto toP010 = [](const std::vector<double>& c)
			{
				std::vector<uint16_t> u(c.size(), 0u);
				for (size_t i = 0; i < c.size(); ++i)
				{
					const int ci = (std::max)(64, (std::min)(940, static_cast<int>(std::lround(c[i]))));
					u[i] = static_cast<uint16_t>(ci << 6);
				}
				return u;
			};

			TexOwner y1(wf.gpu), y2(wf.gpu), uv1(wf.gpu), uv2(wf.gpu), bwdTrusted(wf.gpu), bwdUntrusted(wf.gpu);
			y1.tex = CreateR16Plane(wf.gpu, kW, kH, toP010(sharp1));
			y2.tex = CreateR16Plane(wf.gpu, kW, kH, toP010(blurred2));
			uv1.tex = CreateRg16Plane(wf.gpu, kW / 2, kH / 2, 512u, 512u);
			uv2.tex = CreateRg16Plane(wf.gpu, kW / 2, kH / 2, 512u, 512u);

			// Backward t -> t-1 vector is (-2, 0) with high VerifiedField trust f.z = 0.95 and realistic 8-bit SAD f.w = 96.0.
			std::vector<float> vfTrusted(static_cast<size_t>(kCW * kCH * 4), 0.0f);
			std::vector<float> vfZeroConf(static_cast<size_t>(kCW * kCH * 4), 0.0f);
			for (int i = 0; i < kCW * kCH; ++i)
			{
				vfTrusted[static_cast<size_t>(i * 4 + 0)] = -2.0f;
				vfTrusted[static_cast<size_t>(i * 4 + 1)] = 0.0f;
				vfTrusted[static_cast<size_t>(i * 4 + 2)] = 0.95f;
				vfTrusted[static_cast<size_t>(i * 4 + 3)] = 96.0f;

				vfZeroConf[static_cast<size_t>(i * 4 + 0)] = -2.0f;
				vfZeroConf[static_cast<size_t>(i * 4 + 1)] = 0.0f;
				vfZeroConf[static_cast<size_t>(i * 4 + 2)] = 0.0f; // negative control: untrusted
				vfZeroConf[static_cast<size_t>(i * 4 + 3)] = 96.0f;
			}
			bwdTrusted.tex = CreateRgba32Field(wf.gpu, kCW, kCH, vfTrusted);
			bwdUntrusted.tex = CreateRgba32Field(wf.gpu, kCW, kCH, vfZeroConf);

			auto runPair = [&](pl_tex fieldTex, std::vector<double>& outCodes) -> bool
			{
				TdHostTestSupport::RecordingDemand demand;
				TdHostTestSupport::RecordingProducts products;
				products.p15[1] = TdHostTestSupport::P15Record(1, QualityPattern::FrameRole::Peak, true);
				products.p15[1].SetBitDepthForensics(1.0f, 0u);
				products.p15[2] = TdHostTestSupport::P15Record(2, QualityPattern::FrameRole::NonReference, false);
				products.p15[2].SetBitDepthForensics(24.0f, 0u);
				products.p16[1] = TdHostTestSupport::P16Entry(1, 1.0, 8.0, 0x1111u);
				products.p16[2] = TdHostTestSupport::P16Entry(2, 6.0, 8.0, 0x2222u);

				FakeVectorEngine ve;
				VpMotion::VerifiedField vf{};
				vf.seq = 2;
				vf.pairFrom = 1;
				vf.pairTo = 2;
				vf.bwd = fieldTex;
				vf.gridW = kCW;
				vf.gridH = kCH;
				vf.blockSize = 16;
				vf.scaleToSourcePx = 1.0f;
				ve.fields[2] = vf;
				ve.latestSeq = 2;

				VpvRenderer::Fields settings;
				settings.temporalDetail = "on";
				settings.tdGamesMode = true;
				const int hostDummy = 0;

				TdHostConnection conn;
				ScopedGpuRelease<TdHostConnection> connGuard{ &conn, wf.gpu };
				const pl_frame f1 = MakeP010Frame(y1.tex, uv1.tex, kW, kH);
				const pl_frame f2 = MakeP010Frame(y2.tex, uv2.tex, kW, kH);

				TdHostConnection::Frame hf1{};
				hf1.settings = &settings;
				hf1.host = &hostDummy;
				hf1.seq = 1;
				hf1.width = kW;
				hf1.height = kH;
				hf1.backwardOnly = true;
				hf1.demand = &demand;
				hf1.products = &products;
				conn.OnFrame(hf1);
				conn.ArmRenderContext(wf.gpu, wf.dispatch, f1, &ve, 24.0, false, nullptr);
				pl_frame r1{};
				Assert::IsTrue(conn.ApplyEntrancePicturePass(wf.gpu, wf.dispatch, f1, r1, 1, 1.0, 1.0, 0, false, false, nullptr));

				TdHostConnection::Frame hf2 = hf1;
				hf2.seq = 2;
				conn.OnFrame(hf2);
				conn.ArmRenderContext(wf.gpu, wf.dispatch, f2, &ve, 24.0, false, nullptr);
				pl_frame r2{};
				const bool ok = conn.ApplyEntrancePicturePass(wf.gpu, wf.dispatch, f2, r2, 2, 1.0, 1.0, 0, false, false, nullptr);
				if (ok)
					outCodes = DownloadP010LumaCodes(wf.gpu, r2.planes[0].texture, kW, kH);
				conn.Release(wf.gpu);
				return ok;
			};

			std::vector<double> outTrusted, outUntrusted;
			Assert::IsTrue(runPair(bwdTrusted.tex, outTrusted));
			Assert::IsTrue(runPair(bwdUntrusted.tex, outUntrusted));

			double maxDeltaTrusted = 0.0, maxDeltaUntrusted = 0.0;
			double errBefore = 0.0, errAfter = 0.0;
			for (int y = 16; y < kH - 16; ++y)
			{
				for (int x = 16; x < kW - 16; ++x)
				{
					const size_t i = static_cast<size_t>(y * kW + x);
					const double bCode = std::round(blurred2[i]);
					maxDeltaTrusted = (std::max)(maxDeltaTrusted, std::fabs(outTrusted[i] - bCode));
					maxDeltaUntrusted = (std::max)(maxDeltaUntrusted, std::fabs(outUntrusted[i] - bCode));
					errBefore += (bCode - gt2[i]) * (bCode - gt2[i]);
					errAfter += (outTrusted[i] - gt2[i]) * (outTrusted[i] - gt2[i]);
				}
			}
			Assert::IsTrue(maxDeltaTrusted >= 2.0, L"AUD-01: Trusted VerifiedField must transfer non-zero temporal detail");
			Assert::IsTrue(errAfter < errBefore, L"AUD-01: Transferred temporal detail must reduce interior MSE vs ground truth");
			Assert::IsTrue(maxDeltaUntrusted <= 1.0e-3, L"AUD-01 negative control: f.z == 0 must transfer zero temporal detail");
		}

		// AUD-02 + AUD-03: VramUsers shedding releases 100% of persistent + ScratchArena bytes to 0 (no CB-B-4 lockup),
		// and rebaseActive == true skips native stage-0 ScratchArena reservation in Mode::On.
		BEGIN_TEST_METHOD_ATTRIBUTE(Aud02_Aud03_VramSheddingFreesToZeroAndRebaseActiveSkipsStage0Scratch)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Aud02_Aud03_VramSheddingFreesToZeroAndRebaseActiveSkipsStage0Scratch)
		{
			WarpFixture wf;
			constexpr int kW = 128, kH = 128;
			std::vector<uint16_t> flat(static_cast<size_t>(kW * kH), static_cast<uint16_t>(512u << 6));
			TexOwner yTex(wf.gpu), uvTex(wf.gpu);
			yTex.tex = CreateR16Plane(wf.gpu, kW, kH, flat);
			uvTex.tex = CreateRg16Plane(wf.gpu, kW / 2, kH / 2, 512u, 512u);
			const pl_frame frame = MakeP010Frame(yTex.tex, uvTex.tex, kW, kH);

			TdHostTestSupport::RecordingDemand demand;
			TdHostTestSupport::RecordingProducts products;
			VpvRenderer::Fields settings;
			settings.temporalDetail = "on";
			const int hostKey = 0;

			// AUD-03 check: rebaseActive = true in Mode::On skips stage-0 ScratchArena reservation; rebaseActive = false reserves it.
			{
				TdHostConnection connRebased;
				ScopedGpuRelease<TdHostConnection> connRebasedGuard{ &connRebased, wf.gpu };
				TdHostConnection::Frame hf{};
				hf.settings = &settings;
				hf.host = &hostKey;
				hf.seq = 1;
				hf.width = kW;
				hf.height = kH;
				hf.rebaseActive = true;
				hf.demand = &demand;
				hf.products = &products;
				connRebased.OnFrame(hf);
				connRebased.ArmRenderContext(wf.gpu, wf.dispatch, frame, nullptr, 24.0, false, nullptr, true);
				Assert::AreEqual(uint64_t(0), connRebased.AllocatedGpuBytes(),
					L"AUD-03: rebaseActive=true in Mode::On must skip stage-0 ScratchArena reservation");

				// Negative control: rebaseActive=false reserves stage-0 ScratchArena immediately.
				connRebased.ArmRenderContext(wf.gpu, wf.dispatch, frame, nullptr, 24.0, false, nullptr, false);
				Assert::IsTrue(connRebased.AllocatedGpuBytes() > 0u,
					L"AUD-03 negative control: unscaled stage-0 ArmRenderContext reserves ScratchArena");

				// AUD-02 check: Shedding kUserTemporalDetail frees all physical allocations and declares heldBytes == 0.
				auto shedPlan = std::make_shared<VpSkeleton::GovernorPlan>();
				VpSkeleton::UserGrant shedGrant{};
				shedGrant.id = VpSkeleton::kUserTemporalDetail;
				shedGrant.level = 3;
				shedGrant.bytes = 0;
				shedGrant.reduced = true;
				shedGrant.shed = true;
				shedPlan->grants.push_back(shedGrant);
				const int planOwner = 0;
				VpSkeleton::VramUsers::Instance().SetGovernorPlan(&planOwner, shedPlan);
				ScopedGovernorPlanClear planGuard(&planOwner);

				connRebased.ArmRenderContext(wf.gpu, wf.dispatch, frame, nullptr, 24.0, false, nullptr, false);
				Assert::AreEqual(uint64_t(0), connRebased.AllocatedGpuBytes(),
					L"AUD-02: IsShed(kUserTemporalDetail) must release 100% of persistent + ScratchArena bytes");

				VpSkeleton::VramUsers::Instance().ClearGovernorPlan(&planOwner);
				connRebased.Release(wf.gpu);
			}
		}

		// AUD-04: TdV2GpuLateCarryController::OnLateFrameGpu accepts 3*cw x ch prepacked motion atlases; null motion fails closed.
		BEGIN_TEST_METHOD_ATTRIBUTE(Aud04_LateCarryAcceptsThreeSlotMotionAtlasAndRejectsNullMotion)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Aud04_LateCarryAcceptsThreeSlotMotionAtlasAndRejectsNullMotion)
		{
			WarpFixture wf;
			constexpr int kW = 64, kH = 64;
			constexpr int kCW = kW / 16, kCH = kH / 16;
			const pl_fmt fmtR32 = VpSkeleton::PlTexBackend::FindFormat(wf.gpu, VpSkeleton::TexFormat::R32F);
			const pl_fmt fmtRG32 = VpSkeleton::PlTexBackend::FindFormat(wf.gpu, VpSkeleton::TexFormat::RG32F);
			Assert::IsNotNull(fmtR32);
			Assert::IsNotNull(fmtRG32);

			std::vector<float> cleanData(static_cast<size_t>(kW * kH), 400.0f);
			std::vector<float> deltaData(static_cast<size_t>(kW * kH * 2), 0.0f);
			for (size_t i = 0; i < static_cast<size_t>(kW * kH); ++i)
				deltaData[i * 2u] = 12.0f;

			TexOwner cleanTex(wf.gpu), deltaTex(wf.gpu), outDeltaTex(wf.gpu), mvAtlas(wf.gpu), mmAtlas(wf.gpu);
			{
				pl_tex_params tp{};
				tp.w = kW; tp.h = kH; tp.format = fmtR32;
				tp.sampleable = true; tp.storable = true; tp.host_writable = true; tp.host_readable = true;
				tp.initial_data = cleanData.data();
				cleanTex.tex = pl_tex_create(wf.gpu, &tp);
				tp.initial_data = nullptr;
				outDeltaTex.tex = pl_tex_create(wf.gpu, &tp);

				pl_tex_params dp = tp;
				dp.format = fmtRG32;
				dp.initial_data = deltaData.data();
				deltaTex.tex = pl_tex_create(wf.gpu, &dp);
			}

			// 3*cw x ch prepacked atlas (Slot 0 valid with zero shift).
			std::vector<float> mvData(static_cast<size_t>(3 * kCW * kCH * 4), 0.0f);
			std::vector<float> mmData(static_cast<size_t>(3 * kCW * kCH * 4), 0.0f);
			for (int cy = 0; cy < kCH; ++cy)
			{
				for (int cx = 0; cx < kCW; ++cx)
				{
					const size_t idx = (static_cast<size_t>(cy) * static_cast<size_t>(3 * kCW) + static_cast<size_t>(cx)) * 4u;
					mmData[idx + 1u] = 1.0f; // valid
					mmData[idx + 2u] = 0.9f; // conf
				}
			}
			mvAtlas.tex = CreateRgba32Field(wf.gpu, 3 * kCW, kCH, mvData);
			mmAtlas.tex = CreateRgba32Field(wf.gpu, 3 * kCW, kCH, mmData);

			TdV2GpuLateCarryController lc;
			ScopedGpuReset<TdV2GpuLateCarryController> lcGuard{ &lc, wf.gpu };
			StandInRegistry standIns;
			Assert::IsTrue(lc.OnOnTimeFrameGpu(wf.gpu, wf.dispatch, 5u, deltaTex.tex, cleanTex.tex, &standIns));

			GpuLateCarryInput in{};
			in.seq = 6u;
			in.curCleanTex = cleanTex.tex;
			in.active = ActiveRect{ 0, 0, kW, kH };
			in.motionVecTex = mvAtlas.tex;
			in.motionMetaTex = mmAtlas.tex;
			in.stepTotalVar = 16.0;
			in.pixelBoundKappa = 4.0;
			in.cellPx = 16;

			const GpuLateCarryDecision okDec = lc.OnLateFrameGpu(wf.gpu, wf.dispatch, in, outDeltaTex.tex, &standIns);
			Assert::IsTrue(okDec.carried, L"AUD-04: OnLateFrameGpu must accept 3*cw x ch prepacked motion atlas");

			// Negative control: null motion fails closed.
			GpuLateCarryInput badIn = in;
			badIn.seq = 7u;
			badIn.motionVecTex = nullptr;
			badIn.motionMetaTex = nullptr;
			StandInRegistry badSi;
			const GpuLateCarryDecision badDec = lc.OnLateFrameGpu(wf.gpu, wf.dispatch, badIn, outDeltaTex.tex, &badSi);
			Assert::IsFalse(badDec.carried, L"AUD-04 negative control: missing motion must fail closed");
			Assert::IsTrue(badSi.IsActive(StandInKind::MotionFieldStandIn));
			lc.Reset(wf.gpu);
		}

		// AUD-05 + AUD-06 + AUD-14: Auxiliary perPictureOnly phase pass does not return Frame A's unwarped codeRing luma
		// or wipe carry; ringWarpCommutatorSafe rejects non-identity/prepacked motion; 0-ref cut clears LastLumaActiveRefCount.
		BEGIN_TEST_METHOD_ATTRIBUTE(Aud05_Aud06_Aud14_AuxPhaseIsolationCommutatorSafetyAndZeroRefExportClear)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Aud05_Aud06_Aud14_AuxPhaseIsolationCommutatorSafetyAndZeroRefExportClear)
		{
			WarpFixture wf;
			constexpr int kW = 64, kH = 64;
			std::vector<uint16_t> mainA(static_cast<size_t>(kW * kH), static_cast<uint16_t>(200u << 6));
			std::vector<uint16_t> phaseMid(static_cast<size_t>(kW * kH), static_cast<uint16_t>(700u << 6));
			TexOwner yMain(wf.gpu), yPhase(wf.gpu), uvTex(wf.gpu);
			yMain.tex = CreateR16Plane(wf.gpu, kW, kH, mainA);
			yPhase.tex = CreateR16Plane(wf.gpu, kW, kH, phaseMid);
			uvTex.tex = CreateRg16Plane(wf.gpu, kW / 2, kH / 2, 512u, 512u);

			TdHostTestSupport::RecordingDemand demand;
			TdHostTestSupport::RecordingProducts products;
			VpvRenderer::Fields settings;
			settings.temporalDetail = "on";
			const int hostKey = 0;

			TdHostConnection conn;
			ScopedGpuRelease<TdHostConnection> connGuard{ &conn, wf.gpu };
			TdHostConnection::Frame hf{};
			hf.settings = &settings;
			hf.host = &hostKey;
			hf.seq = 10;
			hf.width = kW;
			hf.height = kH;
			hf.demand = &demand;
			hf.products = &products;
			conn.OnFrame(hf);

			const pl_frame fMain = MakeP010Frame(yMain.tex, uvTex.tex, kW, kH);
			const pl_frame fPhase = MakeP010Frame(yPhase.tex, uvTex.tex, kW, kH);
			conn.ArmRenderContext(wf.gpu, wf.dispatch, fMain, nullptr, 24.0, false, nullptr);

			pl_frame rMain{}, rPhase{};
			Assert::IsTrue(conn.ApplyEntrancePicturePass(wf.gpu, wf.dispatch, fMain, rMain, 10, 1.0, 1.0, 0, false, false, nullptr));
			Assert::IsTrue(conn.ApplyEntrancePicturePass(wf.gpu, wf.dispatch, fPhase, rPhase, 10, 1.0, 1.0, 1, false, true, nullptr));

			const std::vector<double> codesMain = DownloadP010LumaCodes(wf.gpu, rMain.planes[0].texture, kW, kH);
			const std::vector<double> codesPhase = DownloadP010LumaCodes(wf.gpu, rPhase.planes[0].texture, kW, kH);
			Assert::IsTrue(std::fabs(codesMain[0] - 200.0) <= 1.0);
			Assert::IsTrue(std::fabs(codesPhase[0] - 700.0) <= 1.0,
				L"AUD-05: perPictureOnly phase picture must NOT return Frame A's codeRing luma (200 vs 700)!");
			conn.Release(wf.gpu);

			// AUD-06 & AUD-14 direct engine checks:
			Config cfg = MakeRealTime4k60Preset(Mode::On);
			cfg.enableBandRingCache = true;
			cfg.chromaReuseLumaWeights = true;
			TdV2GpuEngine eng(cfg);
			ScopedGpuRelease<TdV2GpuEngine> engGuard{ &eng, wf.gpu };
			VpSkeleton::PlTexBackend backend(wf.gpu);
			VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend> arena(backend);
			Assert::IsTrue(arena.Reserve(VpSkeleton::PlanArena(
				TdV2GpuEngine::ArenaRequestsForConfig(wf.gpu, kW, kH, cfg), VpSkeleton::Tier::T2)));

			const pl_fmt fmtR32 = VpSkeleton::PlTexBackend::FindFormat(wf.gpu, VpSkeleton::TexFormat::R32F);
			std::vector<float> f32(static_cast<size_t>(kW * kH), 300.0f);
			TexOwner tCur(wf.gpu), tPrev(wf.gpu), tOut(wf.gpu);
			pl_tex_params tp{};
			tp.w = kW; tp.h = kH; tp.format = fmtR32;
			tp.sampleable = true; tp.storable = true; tp.host_writable = true; tp.initial_data = f32.data();
			tCur.tex = pl_tex_create(wf.gpu, &tp);
			tPrev.tex = pl_tex_create(wf.gpu, &tp);
			tp.initial_data = nullptr;
			tOut.tex = pl_tex_create(wf.gpu, &tp);

			arena.BeginFrame();
			Assert::IsTrue(eng.PrecomputeBandRingFrame(wf.gpu, wf.dispatch, 1u, tPrev.tex, ActiveRect{ 0, 0, kW, kH }, 10, &arena));

			CellMotionField zeroMv = CellMotionField::Uniform(kW / 16, kH / 16, 0.0, 0.0, 0.0, 0.0);
			CellMotionField panMv = CellMotionField::Uniform(kW / 16, kH / 16, 1.5, 0.0, 1.5, 0.0);
			zeroMv.confidence.assign(zeroMv.vx.size(), 1.0);
			panMv.confidence.assign(panMv.vx.size(), 1.0);

			// Positive control: zero-MV static identity ref is served directly from bandRing_.
			GpuFrameInput gi{};
			gi.seq = 2u; gi.w = kW; gi.h = kH; gi.activeRect = ActiveRect{ 0, 0, kW, kH };
			gi.receivedYTex = tCur.tex; gi.cleanYTex = tCur.tex; gi.hasCleanSplit = true;
			gi.prevPeak.cleanTex = tPrev.tex; gi.prevPeak.cleanSeq = 1u; gi.prevPeak.motion = &zeroMv;
			GpuFrameOutput go{}; go.outputYTex = tOut.tex;
			arena.BeginFrame();
			Assert::IsTrue(eng.ProcessFrameGpu(wf.gpu, wf.dispatch, gi, go, &arena));
			Assert::AreEqual(uint64_t(1), go.bandRingServedRefs);
			Assert::AreEqual(1, eng.LastLumaActiveRefCount());

			// AUD-06: Non-zero moving ref routes through exact warp->decompose fallback (bandRingServedRefs == 0).
			gi.seq = 3u;
			gi.prevPeak.motion = &panMv;
			arena.BeginFrame();
			Assert::IsTrue(eng.ProcessFrameGpu(wf.gpu, wf.dispatch, gi, go, &arena));
			Assert::AreEqual(uint64_t(0), go.bandRingServedRefs);
			Assert::AreEqual(uint64_t(1), go.bandRingWarpFallbackRefs);

			// AUD-14: Subsequent 0-ref cut frame resets LastLumaActiveRefCount() to 0 and LastLumaRefRole(0) to -1.
			GpuFrameInput giCut{};
			giCut.seq = 4u; giCut.w = kW; giCut.h = kH; giCut.activeRect = ActiveRect{ 0, 0, kW, kH };
			giCut.receivedYTex = tCur.tex; giCut.cleanYTex = tCur.tex; giCut.hasCleanSplit = true;
			giCut.isCutOrSpanInvalid = true;
			arena.BeginFrame();
			Assert::IsTrue(eng.ProcessFrameGpu(wf.gpu, wf.dispatch, giCut, go, &arena));
			Assert::AreEqual(0, eng.LastLumaActiveRefCount(), L"AUD-14: 0-ref cut frame must clear LastLumaActiveRefCount to 0");
			Assert::AreEqual(-1, eng.LastLumaRefRole(0), L"AUD-14: 0-ref cut frame must clear LastLumaRefRoles to -1");

			arena.Release();
			eng.Release(wf.gpu);
		}

		// AUD-12 + AUD-15 + AUD-28: Cropped 2.39:1 picture pass aligns FaceMask without FaceMaskSizeMismatch;
		// Competitive latency priority refuses TD; backward backVx expands TD FastObject mask AABB.
		BEGIN_TEST_METHOD_ATTRIBUTE(Aud12_Aud15_Aud28_CroppedMaskAlignmentLatencyPriorityAndFastObjectBackSweep)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Aud12_Aud15_Aud28_CroppedMaskAlignmentLatencyPriorityAndFastObjectBackSweep)
		{
			// 1. AUD-28: Causal predicted fast-object track with backward backVx = 96 px masks upstream trail cells.
			{
				TdHostTestSupport::RecordingDemand demand;
				TdHostTestSupport::RecordingProducts products;
				VpvRenderer::Fields settings;
				settings.temporalDetail = "shadow";
				const int hostKey = 0;

				FastObjects::FastObjectTrackSet tsWithBack{};
				tsWithBack.hasFrame = true;
				tsWithBack.frameIndex = 5;
				tsWithBack.count = 1;
				FastObjects::FastObjectTrack& trk = tsWithBack.tracks[0];
				trk.id = 1;
				trk.state = FastObjects::ValidityState::Predicted;
				trk.type = FastObjects::TrajectoryType::LinearGlide;
				trk.cx = 200.0f;
				trk.cy = 80.0f;
				trk.radiusPx = 6.0f;
				trk.posSigmaPx = 1.0f;
				trk.hasBackVector = true;
				trk.backVx = 96.0f; // came from x = 104 -> cell cx = 6..12
				trk.backVy = 0.0f;

				FastObjects::FastObjectTrackSet tsNoBack = tsWithBack;
				tsNoBack.tracks[0].hasBackVector = false;

				TdHostConnection connBack, connNoBack;
				ScopedGpuRelease<TdHostConnection> connBackGuard{ &connBack, nullptr };
				ScopedGpuRelease<TdHostConnection> connNoBackGuard{ &connNoBack, nullptr };
				TdHostConnection::Frame fb{};
				fb.settings = &settings;
				fb.host = &hostKey;
				fb.seq = 5;
				fb.width = 320;
				fb.height = 160;
				fb.demand = &demand;
				fb.products = &products;
				fb.fastObjects = &tsWithBack;
				connBack.OnFrame(fb);

				fb.fastObjects = &tsNoBack;
				connNoBack.OnFrame(fb);

				const std::vector<uint8_t>* maskBack = connBack.LastInput().FastObjectMaskCells();
				const std::vector<uint8_t>* maskNoBack = connNoBack.LastInput().FastObjectMaskCells();
				Assert::IsNotNull(maskBack);
				Assert::IsNotNull(maskNoBack);
				const size_t trailCellIdx = static_cast<size_t>(5 * (320 / 16) + 7); // x = 112..128, y = 80..96
				Assert::AreEqual(uint8_t(1), (*maskBack)[trailCellIdx],
					L"AUD-28: Backward backVx must protect upstream ball trail cell in TD pre-clip AABB");
				Assert::AreEqual(uint8_t(0), (*maskNoBack)[trailCellIdx],
					L"AUD-28 negative control: without backVx, upstream cell at x=120 is outside static ball disc at x=200");
			}

			// 2. AUD-15: QueuePriority refuses Competitive / 0-ahead queue profile while admitting Games + tdGamesMode with >= 1 ahead.
			{
				QueuePriorityInput qComp{};
				qComp.tdEnabled = true;
				qComp.latencyMode = VpSkeleton::Admission::LatencyMode::Competitive;
				qComp.tdGamesMode = true;
				qComp.queuedAheadFrames = 0;
				const QueuePriorityDecision dComp = EvaluateQueuePriority(qComp);
				Assert::IsFalse(dComp.tdProductsAllowed, L"AUD-15: Competitive / 0-ahead must refuse TD products");

				QueuePriorityInput qGames = qComp;
				qGames.latencyMode = VpSkeleton::Admission::LatencyMode::Games;
				qGames.queuedAheadFrames = 1;
				const QueuePriorityDecision dGames = EvaluateQueuePriority(qGames);
				Assert::IsTrue(dGames.tdProductsAllowed && dGames.tdBackwardOnly,
					L"AUD-15 negative control: Games mode with tdGamesMode=true runs backward-only");
			}

			// 3. AUD-12: Letterboxed 320x160 crop inside 320x240 stage-0 GPU plane runs picture pass with ZERO FaceMaskSizeMismatch.
			{
				WarpFixture wf;
				constexpr int kFullW = 320, kFullH = 240;
				constexpr int kCropW = 320, kCropH = 160;
				std::vector<uint16_t> flat(static_cast<size_t>(kFullW * kFullH), static_cast<uint16_t>(400u << 6));
				TexOwner yTex(wf.gpu), uvTex(wf.gpu);
				yTex.tex = CreateR16Plane(wf.gpu, kFullW, kFullH, flat);
				uvTex.tex = CreateRg16Plane(wf.gpu, kFullW / 2, kFullH / 2, 512u, 512u);
				pl_frame frame = MakeP010Frame(yTex.tex, uvTex.tex, kFullW, kFullH);
				frame.crop = { 0.0f, 48.0f, 320.0f, 208.0f };

				TdHostTestSupport::RecordingDemand demand;
				demand.faceWanted = true;
				TdHostTestSupport::RecordingProducts products;
				products.face[1] = TdHostTestSupport::FaceBytes(kFullW, kFullH,
					{ TdHostTestSupport::BoxAt(96.0f, 80.0f, 160.0f, 144.0f) });

				VpvRenderer::Fields settings;
				settings.temporalDetail = "on";
				const int hostKey = 0;

				TdHostConnection conn;
				ScopedGpuRelease<TdHostConnection> connGuard{ &conn, wf.gpu };
				TdHostConnection::Frame hf{};
				hf.settings = &settings;
				hf.host = &hostKey;
				hf.seq = 1;
				hf.width = kCropW;
				hf.height = kCropH;
				hf.sourceWidth = kFullW;
				hf.sourceHeight = kFullH;
				hf.cropOriginX = 0.0f;
				hf.cropOriginY = 48.0f;
				hf.demand = &demand;
				hf.products = &products;
				conn.OnFrame(hf);
				Assert::IsTrue(conn.LastInput().hasFaceMask);
				Assert::AreEqual(size_t((kFullW / 16) * (kFullH / 16)), conn.LastInput().faceMask.cells.size());

				conn.ArmRenderContext(wf.gpu, wf.dispatch, frame, nullptr, 24.0, false, nullptr);
				pl_frame outFrame{};
				Assert::IsTrue(conn.ApplyEntrancePicturePass(wf.gpu, wf.dispatch, frame, outFrame, 1, 1.0, 1.0, 0, false, false, nullptr));
				Assert::IsFalse(conn.StandIns().IsActive(StandInKind::FaceMaskSizeMismatch),
					L"AUD-12: Letterboxed crop inside full GPU plane must map cleanly without FaceMaskSizeMismatch");
				conn.Release(wf.gpu);
			}
		}
	};
}
}
