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
#include <VP-V/modules/input/source_analysis/regions/RegionEvidence.h>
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
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/core/VpvGpuPassPl.h>
#include <VP-V/modules/motion/estimation/global_model/CameraMotion.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraRecordPool.h>
#include <VP-V/modules/repair/grain_split/GrainSplitVariantOwner.h>
#include <thread>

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
		struct LogOwner
		{
			pl_log h = nullptr;
			~LogOwner() { if (h) pl_log_destroy(&h); }
		};
		struct D3d11Owner
		{
			pl_d3d11 h = nullptr;
			~D3d11Owner() { if (h) ::vpv::tests::DetachCacheAndDestroyD3d11(&h); }
		};
		struct DispatchOwner
		{
			pl_dispatch h = nullptr;
			~DispatchOwner() { if (h) pl_dispatch_destroy(&h); }
		};

		std::string capturedLog;
		LogOwner logOwner;
		D3d11Owner d3d11Owner;
		DispatchOwner dispatchOwner;
		pl_log log = nullptr;
		pl_d3d11 d3d11 = nullptr;
		pl_gpu gpu = nullptr;
		pl_dispatch dispatch = nullptr;

		static void LogCb(void* priv, enum pl_log_level level, const char* msg)
		{
			auto* out = static_cast<std::string*>(priv);
			if (out && msg && level <= PL_LOG_WARN)
			{
				if (std::strstr(msg, "Spent ") != nullptr && std::strstr(msg, "(slow!)") != nullptr)
					return;
				out->append(msg);
				out->push_back('\n');
			}
		}

		WarpFixture()
		{
			pl_log_params lp = pl_log_default_params;
			lp.log_level = PL_LOG_WARN;
			lp.log_cb = &LogCb;
			lp.log_priv = &capturedLog;
			logOwner.h = pl_log_create(PL_API_VER, &lp);
			log = logOwner.h;
			if (!log) return;

			const pl_d3d11_params dp = ExtendedRangeGpuProbe::TestDeviceParams();
			d3d11Owner.h = ::vpv::tests::AttachSharedTestPlCacheOnCreate(pl_d3d11_create(log, &dp));
			d3d11 = d3d11Owner.h;
			if (!d3d11) return;
			gpu = d3d11->gpu;
			if (!gpu) return;

			dispatchOwner.h = pl_dispatch_create(log, gpu);
			dispatch = dispatchOwner.h;
		}

		WarpFixture(const WarpFixture&) = delete;
		WarpFixture& operator=(const WarpFixture&) = delete;

		void AssertReady() const
		{
			Assert::IsNotNull(log, L"pl_log_create failed on WARP");
			Assert::IsNotNull(d3d11, L"pl_d3d11_create (WARP) failed");
			Assert::IsNotNull(gpu, L"WARP pl_gpu is null");
			Assert::IsNotNull(dispatch, L"pl_dispatch_create failed on WARP");
		}

		void AssertCleanLog(const wchar_t* tag = L"WarpFixture") const
		{
			if (!capturedLog.empty())
			{
				const std::wstring w(capturedLog.begin(), capturedLog.end());
				Assert::Fail((std::wstring(tag) + L": unexpected PL_LOG_WARN/ERR: " + w).c_str());
			}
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
		TexOwner staging(gpu);
		if (!tex->params.host_readable)
		{
			pl_tex_params sp{};
			sp.w = tex->params.w;
			sp.h = tex->params.h;
			sp.format = tex->params.format;
			sp.blit_dst = true;
			sp.host_readable = true;
			staging.tex = pl_tex_create(gpu, &sp);
			Assert::IsNotNull(staging.tex, L"pl_tex_create host_readable staging R16 failed");
			pl_tex_blit_params bp{};
			bp.src = tex;
			bp.dst = staging.tex;
			pl_tex_blit(gpu, &bp);
			srcTex = staging.tex;
		}
		std::vector<uint16_t> raw(static_cast<size_t>(w) * static_cast<size_t>(h), 0u);
		pl_tex_transfer_params xp{};
		xp.tex = srcTex;
		xp.ptr = raw.data();
		Assert::IsTrue(pl_tex_download(gpu, &xp), L"pl_tex_download R16 failed");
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
			wf.AssertReady();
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
				Assert::IsFalse(conn.StandIns().IsActive(StandInKind::GpuDispatchFailed),
					L"AUD-01: GPU dispatch must not fail");
				Assert::IsFalse(conn.StandIns().IsActive(StandInKind::GpuScratchShortage),
					L"AUD-01: GPU scratch shortage must not engage");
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
			wf.AssertCleanLog(L"Aud01");
		}

		// AUD-02 + AUD-03: VramUsers shedding releases 100% of persistent + ScratchArena bytes to 0 (no CB-B-4 lockup),
		// and rebaseActive == true skips native stage-0 ScratchArena reservation in Mode::On.
		BEGIN_TEST_METHOD_ATTRIBUTE(Aud02_Aud03_VramSheddingFreesToZeroAndRebaseActiveSkipsStage0Scratch)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Aud02_Aud03_VramSheddingFreesToZeroAndRebaseActiveSkipsStage0Scratch)
		{
			WarpFixture wf;
			wf.AssertReady();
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
			wf.AssertCleanLog(L"Aud02_Aud03");
		}

		// AUD-04: TdV2GpuLateCarryController::OnLateFrameGpu accepts 3*cw x ch prepacked motion atlases; null motion fails closed.
		BEGIN_TEST_METHOD_ATTRIBUTE(Aud04_LateCarryAcceptsThreeSlotMotionAtlasAndRejectsNullMotion)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Aud04_LateCarryAcceptsThreeSlotMotionAtlasAndRejectsNullMotion)
		{
			WarpFixture wf;
			wf.AssertReady();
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
				Assert::IsNotNull(cleanTex.tex, L"pl_tex_create cleanTex failed");
				tp.initial_data = nullptr;
				outDeltaTex.tex = pl_tex_create(wf.gpu, &tp);
				Assert::IsNotNull(outDeltaTex.tex, L"pl_tex_create outDeltaTex failed");

				pl_tex_params dp = tp;
				dp.format = fmtRG32;
				dp.initial_data = deltaData.data();
				deltaTex.tex = pl_tex_create(wf.gpu, &dp);
				Assert::IsNotNull(deltaTex.tex, L"pl_tex_create deltaTex failed");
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
			wf.AssertCleanLog(L"Aud04");
		}

		// AUD-05 + AUD-06 + AUD-14: Auxiliary perPictureOnly phase pass does not return Frame A's unwarped codeRing luma
		// or wipe carry; ringWarpCommutatorSafe rejects non-identity/prepacked motion; 0-ref cut clears LastLumaActiveRefCount.
		BEGIN_TEST_METHOD_ATTRIBUTE(Aud05_Aud06_Aud14_AuxPhaseIsolationCommutatorSafetyAndZeroRefExportClear)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Aud05_Aud06_Aud14_AuxPhaseIsolationCommutatorSafetyAndZeroRefExportClear)
		{
			WarpFixture wf;
			wf.AssertReady();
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
			Assert::IsNotNull(tCur.tex, L"pl_tex_create tCur failed");
			tPrev.tex = pl_tex_create(wf.gpu, &tp);
			Assert::IsNotNull(tPrev.tex, L"pl_tex_create tPrev failed");
			tp.initial_data = nullptr;
			tOut.tex = pl_tex_create(wf.gpu, &tp);
			Assert::IsNotNull(tOut.tex, L"pl_tex_create tOut failed");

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
			wf.AssertCleanLog(L"Aud05_Aud06_Aud14");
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
				wf.AssertReady();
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
				Assert::IsFalse(conn.StandIns().IsActive(StandInKind::GpuDispatchFailed),
					L"AUD-12: GPU dispatch must not fail");
				Assert::IsFalse(conn.StandIns().IsActive(StandInKind::GpuScratchShortage),
					L"AUD-12: GPU scratch shortage must not engage");
				conn.Release(wf.gpu);
				wf.AssertCleanLog(L"Aud12");
			}
		}

		// TEST-02 (P0): Aud04b reads Carry Slot 2 from 3-slot motion atlas with non-zero desiredDir and verifies outDeltaTex == +4.0f
		// vs Rule-3 Slot-0-only negative control (0.0f everywhere) and null motion fail-closed control.
		BEGIN_TEST_METHOD_ATTRIBUTE(Aud04b_LateCarryReadsCarrySlot2FromThreeSlotAtlasAndRejectsSlot0OnlyControl)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Aud04b_LateCarryReadsCarrySlot2FromThreeSlotAtlasAndRejectsSlot0OnlyControl)
		{
			struct LocalWarpCtx
			{
				std::string capturedLog;
				pl_log log = nullptr;
				pl_d3d11 d3d11 = nullptr;
				pl_gpu gpu = nullptr;
				pl_dispatch dispatch = nullptr;

				LocalWarpCtx() = default;
				LocalWarpCtx(const LocalWarpCtx&) = delete;
				LocalWarpCtx& operator=(const LocalWarpCtx&) = delete;

				void Init()
				{
					pl_log_params lp = pl_log_default_params;
					lp.log_level = PL_LOG_WARN;
					lp.log_priv = &capturedLog;
					lp.log_cb = [](void* priv, enum pl_log_level level, const char* msg)
					{
						if (level > PL_LOG_WARN || priv == nullptr || msg == nullptr)
							return;
						if (std::strstr(msg, "Spent ") != nullptr && std::strstr(msg, "(slow!)") != nullptr)
							return;
						auto* out = static_cast<std::string*>(priv);
						if (out->size() < 2048u)
						{
							out->append(msg);
							out->push_back('\n');
						}
					};
					log = pl_log_create(PL_API_VER, &lp);
					if (log == nullptr) return;
					const pl_d3d11_params dp = ExtendedRangeGpuProbe::TestDeviceParams();
					d3d11 = ::vpv::tests::AttachSharedTestPlCacheOnCreate(pl_d3d11_create(log, &dp));
					if (d3d11 == nullptr) return;
					gpu = d3d11->gpu;
					if (gpu == nullptr) return;
					dispatch = pl_dispatch_create(log, gpu);
				}

				void AssertReady() const
				{
					Assert::IsNotNull(log, L"pl_log_create failed on WARP");
					Assert::IsNotNull(d3d11, L"pl_d3d11_create failed on WARP");
					Assert::IsNotNull(gpu, L"WARP pl_gpu is null");
					Assert::IsNotNull(dispatch, L"pl_dispatch_create failed on WARP");
				}

				void AssertCleanLog() const
				{
					Assert::IsTrue(capturedLog.empty(), L"Unexpected PL_LOG_WARN/ERR during Aud04b");
				}

				~LocalWarpCtx()
				{
					if (dispatch) pl_dispatch_destroy(&dispatch);
					if (d3d11) ::vpv::tests::DetachCacheAndDestroyD3d11(&d3d11);
					if (log) pl_log_destroy(&log);
				}
			};

			LocalWarpCtx wf;
			wf.Init();
			wf.AssertReady();

			constexpr int kW = 64, kH = 64;
			constexpr int kCW = kW / 16, kCH = kH / 16;
			const pl_fmt fmtR32 = VpSkeleton::PlTexBackend::FindFormat(wf.gpu, VpSkeleton::TexFormat::R32F);
			const pl_fmt fmtRG32 = VpSkeleton::PlTexBackend::FindFormat(wf.gpu, VpSkeleton::TexFormat::RG32F);
			const pl_fmt fmtRGBA32 = VpSkeleton::PlTexBackend::FindFormat(wf.gpu, VpSkeleton::TexFormat::RGBA32F);
			Assert::IsNotNull(fmtR32);
			Assert::IsNotNull(fmtRG32);
			Assert::IsNotNull(fmtRGBA32);

			std::vector<float> clean5Data(static_cast<size_t>(kW * kH), 400.0f);
			std::vector<float> clean6Data(static_cast<size_t>(kW * kH), 392.0f);
			std::vector<float> deltaData(static_cast<size_t>(kW * kH * 2), 0.0f);
			for (size_t i = 0; i < static_cast<size_t>(kW * kH); ++i)
				deltaData[i * 2u] = 6.0f;

			TexOwner clean5Tex(wf.gpu), clean6Tex(wf.gpu), deltaTex(wf.gpu), outDeltaTex(wf.gpu);
			TexOwner mvAtlas(wf.gpu), mmSlot2Atlas(wf.gpu), mmSlot0Atlas(wf.gpu);
			{
				pl_tex_params tp{};
				tp.w = kW; tp.h = kH; tp.format = fmtR32;
				tp.sampleable = true; tp.storable = true; tp.host_writable = true; tp.host_readable = true;
				tp.initial_data = clean5Data.data();
				clean5Tex.tex = pl_tex_create(wf.gpu, &tp);
				Assert::IsNotNull(clean5Tex.tex);
				tp.initial_data = clean6Data.data();
				clean6Tex.tex = pl_tex_create(wf.gpu, &tp);
				Assert::IsNotNull(clean6Tex.tex);
				tp.initial_data = nullptr;
				outDeltaTex.tex = pl_tex_create(wf.gpu, &tp);
				Assert::IsNotNull(outDeltaTex.tex);

				pl_tex_params dp = tp;
				dp.format = fmtRG32;
				dp.initial_data = deltaData.data();
				deltaTex.tex = pl_tex_create(wf.gpu, &dp);
				Assert::IsNotNull(deltaTex.tex);
			}

			std::vector<float> mvData(static_cast<size_t>(3 * kCW * kCH * 4), 0.0f);
			std::vector<float> mmSlot2(static_cast<size_t>(3 * kCW * kCH * 4), 0.0f);
			std::vector<float> mmSlot0(static_cast<size_t>(3 * kCW * kCH * 4), 0.0f);
			for (int cy = 0; cy < kCH; ++cy)
			{
				for (int cx = 0; cx < kCW; ++cx)
				{
					const size_t idx2 = (static_cast<size_t>(cy) * static_cast<size_t>(3 * kCW) + static_cast<size_t>(cx + 2 * kCW)) * 4u;
					mmSlot2[idx2 + 1u] = 1.0f;
					mmSlot2[idx2 + 2u] = 0.9f;

					const size_t idx0 = (static_cast<size_t>(cy) * static_cast<size_t>(3 * kCW) + static_cast<size_t>(cx)) * 4u;
					mmSlot0[idx0 + 1u] = 1.0f;
					mmSlot0[idx0 + 2u] = 0.9f;
				}
			}
			{
				pl_tex_params mp{};
				mp.w = 3 * kCW; mp.h = kCH; mp.format = fmtRGBA32;
				mp.sampleable = true; mp.storable = true; mp.host_writable = true; mp.host_readable = true;
				mp.initial_data = mvData.data();
				mvAtlas.tex = pl_tex_create(wf.gpu, &mp);
				Assert::IsNotNull(mvAtlas.tex);
				mp.initial_data = mmSlot2.data();
				mmSlot2Atlas.tex = pl_tex_create(wf.gpu, &mp);
				Assert::IsNotNull(mmSlot2Atlas.tex);
				mp.initial_data = mmSlot0.data();
				mmSlot0Atlas.tex = pl_tex_create(wf.gpu, &mp);
				Assert::IsNotNull(mmSlot0Atlas.tex);
			}

			auto downloadR32 = [&](pl_tex tex) -> std::vector<float>
			{
				std::vector<float> buf(static_cast<size_t>(kW * kH), -999.0f);
				pl_tex_transfer_params xp{};
				xp.tex = tex;
				xp.ptr = buf.data();
				Assert::IsTrue(pl_tex_download(wf.gpu, &xp), L"pl_tex_download outDeltaTex failed");
				return buf;
			};

			// Positive run: Slot 2 populated, Slots 0 & 1 zeroed -> hop 1 decay = (2/3) * 6.0 = +4.0f.
			{
				TdV2GpuLateCarryController lc;
				ScopedGpuReset<TdV2GpuLateCarryController> lcGuard{ &lc, wf.gpu };
				StandInRegistry standIns;
				Assert::IsTrue(lc.OnOnTimeFrameGpu(wf.gpu, wf.dispatch, 5u, deltaTex.tex, clean5Tex.tex, &standIns));

				GpuLateCarryInput in{};
				in.seq = 6u;
				in.curCleanTex = clean6Tex.tex;
				in.active = ActiveRect{ 0, 0, kW, kH };
				in.motionVecTex = mvAtlas.tex;
				in.motionMetaTex = mmSlot2Atlas.tex;
				in.stepTotalVar = 16.0;
				in.pixelBoundKappa = 2.0;
				in.cellPx = 16;

				const GpuLateCarryDecision okDec = lc.OnLateFrameGpu(wf.gpu, wf.dispatch, in, outDeltaTex.tex, &standIns);
				Assert::IsTrue(okDec.carried, L"Aud04b: Slot-2 populated 3-slot motion atlas must carry");
				const std::vector<float> out2 = downloadR32(outDeltaTex.tex);
				constexpr float kTol = 2.0f / 256.0f;
				for (int y = 8; y < kH - 8; ++y)
				{
					for (int x = 8; x < kW - 8; ++x)
					{
						const float v = out2[static_cast<size_t>(y * kW + x)];
						Assert::IsTrue(std::fabs(v - 4.0f) <= kTol,
							L"Aud04b: Interior carried delta must equal +4.0f within +-2/256 R16 step");
					}
				}

				// Negative control (b): null motion fails closed and engages MotionFieldStandIn.
				GpuLateCarryInput badIn = in;
				badIn.seq = 7u;
				badIn.motionVecTex = nullptr;
				badIn.motionMetaTex = nullptr;
				StandInRegistry badSi;
				const GpuLateCarryDecision badDec = lc.OnLateFrameGpu(wf.gpu, wf.dispatch, badIn, outDeltaTex.tex, &badSi);
				Assert::IsFalse(badDec.carried, L"Aud04b negative control (b): null motion must fail closed");
				Assert::IsTrue(badSi.IsActive(StandInKind::MotionFieldStandIn));
			}

			// Rule-3 Same-Input Negative Control (a): Slot 0 populated, Slot 2 zeroed -> outDeltaTex == 0.0f everywhere.
			{
				TdV2GpuLateCarryController lcCtrl;
				ScopedGpuReset<TdV2GpuLateCarryController> lcCtrlGuard{ &lcCtrl, wf.gpu };
				StandInRegistry standInsCtrl;
				Assert::IsTrue(lcCtrl.OnOnTimeFrameGpu(wf.gpu, wf.dispatch, 5u, deltaTex.tex, clean5Tex.tex, &standInsCtrl));

				GpuLateCarryInput inCtrl{};
				inCtrl.seq = 6u;
				inCtrl.curCleanTex = clean6Tex.tex;
				inCtrl.active = ActiveRect{ 0, 0, kW, kH };
				inCtrl.motionVecTex = mvAtlas.tex;
				inCtrl.motionMetaTex = mmSlot0Atlas.tex;
				inCtrl.stepTotalVar = 16.0;
				inCtrl.pixelBoundKappa = 2.0;
				inCtrl.cellPx = 16;

				(void)lcCtrl.OnLateFrameGpu(wf.gpu, wf.dispatch, inCtrl, outDeltaTex.tex, &standInsCtrl);
				const std::vector<float> out0 = downloadR32(outDeltaTex.tex);
				for (size_t i = 0; i < out0.size(); ++i)
				{
					Assert::IsTrue(std::fabs(out0[i]) <= 1.0e-5f,
						L"Aud04b negative control (a): Slot-0-only atlas with zeroed Slot 2 must output 0.0f everywhere");
				}
			}

			wf.AssertCleanLog();
		}

		// TEST-22 / GAP-03 (P0): Host F2 native 16-bit Stage-4 bridge across P010, unshifted 10-in-16, 16-bit UNORM,
		// 8-bit R8/RG8 widening (PROD-01), YV12 planar vs I420 (PROD-02), <0/>Peak P10 affine excursions (PROD-03),
		// R32F BTB/WTW preservation, and 4-frame UV ring swap non-aliasing.
		BEGIN_TEST_METHOD_ATTRIBUTE(Phase2A_F2HostNative16BridgeFormats_Excursions_Yv12_AndUvRingSwap)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Phase2A_F2HostNative16BridgeFormats_Excursions_Yv12_AndUvRingSwap)
		{
			struct LocalWarpCtx
			{
				std::string capturedLog;
				pl_log log = nullptr;
				pl_d3d11 d3d11 = nullptr;
				pl_gpu gpu = nullptr;
				pl_dispatch dispatch = nullptr;

				LocalWarpCtx() = default;
				LocalWarpCtx(const LocalWarpCtx&) = delete;
				LocalWarpCtx& operator=(const LocalWarpCtx&) = delete;

				void Init()
				{
					pl_log_params lp = pl_log_default_params;
					lp.log_level = PL_LOG_WARN;
					lp.log_priv = &capturedLog;
					lp.log_cb = [](void* priv, enum pl_log_level level, const char* msg)
					{
						if (level > PL_LOG_WARN || priv == nullptr || msg == nullptr)
							return;
						if (std::strstr(msg, "Spent ") != nullptr && std::strstr(msg, "(slow!)") != nullptr)
							return;
						auto* out = static_cast<std::string*>(priv);
						if (out->size() < 2048u)
						{
							out->append(msg);
							out->push_back('\n');
						}
					};
					log = pl_log_create(PL_API_VER, &lp);
					if (log == nullptr) return;
					const pl_d3d11_params dp = ExtendedRangeGpuProbe::TestDeviceParams();
					d3d11 = ::vpv::tests::AttachSharedTestPlCacheOnCreate(pl_d3d11_create(log, &dp));
					if (d3d11 == nullptr) return;
					gpu = d3d11->gpu;
					if (gpu == nullptr) return;
					dispatch = pl_dispatch_create(log, gpu);
				}

				void AssertReady() const
				{
					Assert::IsNotNull(log);
					Assert::IsNotNull(d3d11);
					Assert::IsNotNull(gpu);
					Assert::IsNotNull(dispatch);
				}

				void AssertCleanLog() const
				{
					Assert::IsTrue(capturedLog.empty(), L"Unexpected PL_LOG_WARN/ERR during Phase2A F2 bridge test");
				}

				~LocalWarpCtx()
				{
					if (dispatch) pl_dispatch_destroy(&dispatch);
					if (d3d11) ::vpv::tests::DetachCacheAndDestroyD3d11(&d3d11);
					if (log) pl_log_destroy(&log);
				}
			};

			struct DispatchSpy
			{
				int repackLumaDispatches = 0;
				static void Callback(void* priv, const pl_dispatch_info* info)
				{
					auto* self = static_cast<DispatchSpy*>(priv);
					if (self == nullptr || info == nullptr || info->shader == nullptr || info->shader->description == nullptr)
						return;
					if (std::strstr(info->shader->description, "td_stage4_repack_luma_plane") != nullptr)
						++self->repackLumaDispatches;
				}
			};

			struct ScopedDispatchSpy
			{
				pl_dispatch dp = nullptr;
				ScopedDispatchSpy(pl_dispatch d, DispatchSpy* spy) : dp(d)
				{
					if (dp) pl_dispatch_callback(dp, spy, &DispatchSpy::Callback);
				}
				~ScopedDispatchSpy()
				{
					if (dp) pl_dispatch_callback(dp, nullptr, nullptr);
				}
			};

			struct MemoDemand final : public TdHostTestSupport::RecordingDemand
			{
				std::shared_ptr<VpSkeleton::SkeletonMemo> memo;
				Vpv::Skeleton::FrameMemo MemoFor(const void* h, uint64_t s) override
				{
					++memoFor;
					Vpv::Skeleton::FrameMemo fm;
					fm.host = h;
					fm.memo = memo;
					fm.seq = s;
					return fm;
				}
			};

			LocalWarpCtx wf;
			wf.Init();
			wf.AssertReady();
			DispatchSpy spy;
			ScopedDispatchSpy spyGuard(wf.dispatch, &spy);

			constexpr int kW = 64, kH = 64;
			constexpr int kCW = kW / 16, kCH = kH / 16;
			const pl_fmt fmtR8 = pl_find_fmt(wf.gpu, PL_FMT_UNORM, 1, 8, 8, PL_FMT_CAP_SAMPLEABLE);
			const pl_fmt fmtRG8 = pl_find_fmt(wf.gpu, PL_FMT_UNORM, 2, 8, 8, PL_FMT_CAP_SAMPLEABLE);
			const pl_fmt fmtR16 = VpSkeleton::PlTexBackend::FindFormat(wf.gpu, VpSkeleton::TexFormat::R16);
			const pl_fmt fmtRG16 = VpSkeleton::PlTexBackend::FindFormat(wf.gpu, VpSkeleton::TexFormat::RG16);
			const pl_fmt fmtR32 = VpSkeleton::PlTexBackend::FindFormat(wf.gpu, VpSkeleton::TexFormat::R32F);
			const pl_fmt fmtRG32 = VpSkeleton::PlTexBackend::FindFormat(wf.gpu, VpSkeleton::TexFormat::RG32F);
			const pl_fmt fmtRGBA32 = VpSkeleton::PlTexBackend::FindFormat(wf.gpu, VpSkeleton::TexFormat::RGBA32F);
			Assert::IsNotNull(fmtR8);
			Assert::IsNotNull(fmtRG8);
			Assert::IsNotNull(fmtR16);
			Assert::IsNotNull(fmtRG16);
			Assert::IsNotNull(fmtR32);
			Assert::IsNotNull(fmtRG32);
			Assert::IsNotNull(fmtRGBA32);

			// Shared zero-MV field with high trust.
			std::vector<float> zeroVf(static_cast<size_t>(kCW * kCH * 4), 0.0f);
			for (int i = 0; i < kCW * kCH; ++i)
			{
				zeroVf[static_cast<size_t>(i * 4 + 2)] = 0.95f;
				zeroVf[static_cast<size_t>(i * 4 + 3)] = 16.0f;
			}
			TexOwner vfTex(wf.gpu);
			vfTex.tex = CreateRgba32Field(wf.gpu, kCW, kCH, zeroVf);

			auto makeZeroVe = [&]()
			{
				FakeVectorEngine ve;
				for (uint64_t s = 2u; s <= 4u; ++s)
				{
					VpMotion::VerifiedField vf{};
					vf.seq = s;
					vf.pairFrom = s - 1u;
					vf.pairTo = s;
					vf.bwd = vfTex.tex;
					vf.gridW = kCW;
					vf.gridH = kCH;
					vf.blockSize = 16;
					vf.scaleToSourcePx = 1.0f;
					ve.fields[s] = vf;
				}
				ve.latestSeq = 4u;
				return ve;
			};

			auto downloadU16 = [&](pl_tex tex, int w, int h, int comps) -> std::vector<uint16_t>
			{
				Assert::IsNotNull(tex);
				pl_tex srcTex = tex;
				TexOwner staging(wf.gpu);
				if (!tex->params.host_readable)
				{
					pl_tex_params sp{};
					sp.w = tex->params.w; sp.h = tex->params.h; sp.format = tex->params.format;
					sp.blit_dst = true; sp.host_readable = true;
					staging.tex = pl_tex_create(wf.gpu, &sp);
					Assert::IsNotNull(staging.tex);
					pl_tex_blit_params bp{};
					bp.src = tex; bp.dst = staging.tex;
					pl_tex_blit(wf.gpu, &bp);
					srcTex = staging.tex;
				}
				std::vector<uint16_t> raw(static_cast<size_t>(w) * static_cast<size_t>(h) * static_cast<size_t>(comps), 0u);
				pl_tex_transfer_params xp{};
				xp.tex = srcTex;
				xp.ptr = raw.data();
				Assert::IsTrue(pl_tex_download(wf.gpu, &xp));
				return raw;
			};

			auto downloadF32 = [&](pl_tex tex, int w, int h) -> std::vector<float>
			{
				Assert::IsNotNull(tex);
				pl_tex srcTex = tex;
				TexOwner staging(wf.gpu);
				if (!tex->params.host_readable)
				{
					pl_tex_params sp{};
					sp.w = tex->params.w; sp.h = tex->params.h; sp.format = tex->params.format;
					sp.blit_dst = true; sp.host_readable = true;
					staging.tex = pl_tex_create(wf.gpu, &sp);
					Assert::IsNotNull(staging.tex);
					pl_tex_blit_params bp{};
					bp.src = tex; bp.dst = staging.tex;
					pl_tex_blit(wf.gpu, &bp);
					srcTex = staging.tex;
				}
				std::vector<float> raw(static_cast<size_t>(w) * static_cast<size_t>(h), 0.0f);
				pl_tex_transfer_params xp{};
				xp.tex = srcTex;
				xp.ptr = raw.data();
				Assert::IsTrue(pl_tex_download(wf.gpu, &xp));
				return raw;
			};

			// Analytical 4-frame (Peak, Valley, Valley, Peak) luma + asymmetric Cb/Cr (380 vs 660).
			std::vector<double> sharpY(static_cast<size_t>(kW * kH), 512.0);
			std::vector<double> blurY(static_cast<size_t>(kW * kH), 512.0);
			for (int y = 0; y < kH; ++y)
			{
				for (int x = 0; x < kW; ++x)
				{
					const double wv = 30.0 * std::sin(0.45 * static_cast<double>(x)) * std::cos(0.40 * static_cast<double>(y));
					sharpY[static_cast<size_t>(y * kW + x)] = 512.0 + wv;
					blurY[static_cast<size_t>(y * kW + x)] = 512.0 + 0.25 * wv;
				}
			}

			// Helper to run 4-frame sequence for 2-plane R16/RG16 formats (i) P010, (ii) unshifted 10-in-16, (iii) 16-bit UNORM.
			auto run4FrameUnorm16 = [&](int sampleDepth, int colorDepth, int bitShift, uint16_t cbRaw, uint16_t crRaw)
			{
				auto encodeY = [&](const std::vector<double>& y10)
				{
					std::vector<uint16_t> out(y10.size(), 0u);
					for (size_t i = 0; i < y10.size(); ++i)
					{
						if (colorDepth == 16 && bitShift == 0)
							out[i] = static_cast<uint16_t>(std::lround(y10[i] * (65535.0 / 1023.0)));
						else
							out[i] = static_cast<uint16_t>(static_cast<uint32_t>(std::lround(y10[i])) << bitShift);
					}
					return out;
				};
				std::vector<uint16_t> uvBuf(static_cast<size_t>((kW / 2) * (kH / 2) * 2), 0u);
				for (size_t i = 0; i < static_cast<size_t>((kW / 2) * (kH / 2)); ++i)
				{
					uvBuf[i * 2u + 0u] = cbRaw;
					uvBuf[i * 2u + 1u] = crRaw;
				}

				TexOwner yPeak(wf.gpu), yVal(wf.gpu), uvTex(wf.gpu);
				yPeak.tex = CreateR16Plane(wf.gpu, kW, kH, encodeY(sharpY));
				yVal.tex = CreateR16Plane(wf.gpu, kW, kH, encodeY(blurY));
				{
					pl_tex_params tp{};
					tp.w = kW / 2; tp.h = kH / 2; tp.format = fmtRG16;
					tp.sampleable = true; tp.storable = true; tp.host_writable = true; tp.host_readable = true;
					tp.initial_data = uvBuf.data();
					uvTex.tex = pl_tex_create(wf.gpu, &tp);
					Assert::IsNotNull(uvTex.tex);
				}

				FakeVectorEngine ve = makeZeroVe();
				TdHostTestSupport::RecordingDemand demand;
				TdHostTestSupport::RecordingProducts products;
				for (uint64_t s = 1u; s <= 4u; ++s)
				{
					const bool isPeak = (s == 1u || s == 4u);
					products.p15[s] = TdHostTestSupport::P15Record(s, isPeak ? QualityPattern::FrameRole::Peak : QualityPattern::FrameRole::NonReference, true);
					products.p15[s].SetBitDepthForensics(isPeak ? 1.0f : 20.0f, 0u);
					products.p16[s] = TdHostTestSupport::P16Entry(s, isPeak ? 1.0 : 5.0, 8.0, 0x3000u + static_cast<uint32_t>(s));
				}

				VpvRenderer::Fields settings;
				settings.temporalDetail = "on";
				settings.tdGamesMode = true;
				const int hostKey = 0;

				TdHostConnection conn;
				ScopedGpuRelease<TdHostConnection> connGuard{ &conn, wf.gpu };
				spy.repackLumaDispatches = 0;

				for (uint64_t s = 1u; s <= 4u; ++s)
				{
					const bool isPeak = (s == 1u || s == 4u);
					pl_frame f = MakeP010Frame(isPeak ? yPeak.tex : yVal.tex, uvTex.tex, kW, kH);
					f.repr.bits.sample_depth = sampleDepth;
					f.repr.bits.color_depth = colorDepth;
					f.repr.bits.bit_shift = bitShift;

					TdHostConnection::Frame hf{};
					hf.settings = &settings;
					hf.host = &hostKey;
					hf.seq = s;
					hf.width = kW;
					hf.height = kH;
					hf.backwardOnly = true;
					hf.demand = &demand;
					hf.products = &products;
					conn.OnFrame(hf);
					conn.ArmRenderContext(wf.gpu, wf.dispatch, f, &ve, 24.0, false, nullptr);
					pl_frame out{};
					Assert::IsTrue(conn.ApplyEntrancePicturePass(wf.gpu, wf.dispatch, f, out, s, 1.0, 1.0, 0, false, false, nullptr));

					const std::vector<uint16_t> outUv = downloadU16(out.planes[1].texture, kW / 2, kH / 2, 2);
					const size_t mid = static_cast<size_t>((kH / 4) * (kW / 2) + (kW / 4)) * 2u;
					Assert::IsTrue(outUv[mid + 0u] < outUv[mid + 1u],
						L"F2 bridge: asymmetric Cb < Cr must never swap across 4-frame ring");
				}
				Assert::AreEqual(0, spy.repackLumaDispatches,
					L"F2 native-16 bridge must issue 0 td_stage4_repack_luma_plane dispatches");
				conn.Release(wf.gpu);
			};

			// (i) P010 {16, 10, 6}
			run4FrameUnorm16(16, 10, 6, static_cast<uint16_t>(380u << 6), static_cast<uint16_t>(660u << 6));
			// (ii) Unshifted 10-in-16 {16, 10, 0}
			run4FrameUnorm16(16, 10, 0, 380u, 660u);
			// (iii) Full 16-bit UNORM {16, 16, 0}
			run4FrameUnorm16(16, 16, 0, static_cast<uint16_t>(380u * 64u), static_cast<uint16_t>(660u * 64u));

			// (iv) PROD-01 Red-Green: 8-bit R8/RG8 with repr.bits = {0, 0, 0} must anchor sample_depth=8 so CodeUnit == 1/255.
			{
				std::vector<uint8_t> y8Peak(static_cast<size_t>(kW * kH), 128u);
				std::vector<uint8_t> y8Val(static_cast<size_t>(kW * kH), 128u);
				for (size_t i = 0; i < y8Peak.size(); ++i)
				{
					y8Peak[i] = static_cast<uint8_t>((std::max)(16, (std::min)(235, static_cast<int>(std::lround(sharpY[i] / 4.0)))));
					y8Val[i] = static_cast<uint8_t>((std::max)(16, (std::min)(235, static_cast<int>(std::lround(blurY[i] / 4.0)))));
				}
				std::vector<uint8_t> uv8(static_cast<size_t>((kW / 2) * (kH / 2) * 2), 128u);
				for (size_t i = 0; i < static_cast<size_t>((kW / 2) * (kH / 2)); ++i)
				{
					uv8[i * 2u + 0u] = 95u;
					uv8[i * 2u + 1u] = 165u;
				}
				TexOwner tY8P(wf.gpu), tY8V(wf.gpu), tUv8(wf.gpu);
				{
					pl_tex_params tp{};
					tp.w = kW; tp.h = kH; tp.format = fmtR8;
					tp.sampleable = true; tp.host_writable = true; tp.initial_data = y8Peak.data();
					tY8P.tex = pl_tex_create(wf.gpu, &tp); Assert::IsNotNull(tY8P.tex);
					tp.initial_data = y8Val.data();
					tY8V.tex = pl_tex_create(wf.gpu, &tp); Assert::IsNotNull(tY8V.tex);
					tp.w = kW / 2; tp.h = kH / 2; tp.format = fmtRG8; tp.initial_data = uv8.data();
					tUv8.tex = pl_tex_create(wf.gpu, &tp); Assert::IsNotNull(tUv8.tex);
				}
				FakeVectorEngine ve = makeZeroVe();
				TdHostTestSupport::RecordingDemand demand;
				TdHostTestSupport::RecordingProducts products;
				products.p15[1] = TdHostTestSupport::P15Record(1, QualityPattern::FrameRole::Peak, true);
				products.p15[2] = TdHostTestSupport::P15Record(2, QualityPattern::FrameRole::NonReference, true);
				products.p16[1] = TdHostTestSupport::P16Entry(1, 1.0, 8.0, 0x4101u);
				products.p16[2] = TdHostTestSupport::P16Entry(2, 5.0, 8.0, 0x4102u);

				VpvRenderer::Fields settings;
				settings.temporalDetail = "on";
				settings.tdGamesMode = true;
				const int hostKey = 0;
				TdHostConnection conn;
				ScopedGpuRelease<TdHostConnection> connGuard{ &conn, wf.gpu };
				for (uint64_t s = 1u; s <= 2u; ++s)
				{
					pl_frame f{};
					f.num_planes = 2;
					f.planes[0].texture = (s == 1u) ? tY8P.tex : tY8V.tex;
					f.planes[0].components = 1; f.planes[0].component_mapping[0] = 0;
					f.planes[1].texture = tUv8.tex;
					f.planes[1].components = 2; f.planes[1].component_mapping[0] = 1; f.planes[1].component_mapping[1] = 2;
					f.repr.sys = PL_COLOR_SYSTEM_BT_709;
					f.repr.levels = PL_COLOR_LEVELS_LIMITED;
					f.repr.bits = { 0, 0, 0 };
					f.color = pl_color_space_bt709;
					f.crop = { 0.0f, 0.0f, static_cast<float>(kW), static_cast<float>(kH) };

					TdHostConnection::Frame hf{};
					hf.settings = &settings; hf.host = &hostKey; hf.seq = s;
					hf.width = kW; hf.height = kH; hf.backwardOnly = true;
					hf.demand = &demand; hf.products = &products;
					conn.OnFrame(hf);
					conn.ArmRenderContext(wf.gpu, wf.dispatch, f, &ve, 24.0, false, nullptr);
					pl_frame out{};
					Assert::IsTrue(conn.ApplyEntrancePicturePass(wf.gpu, wf.dispatch, f, out, s, 1.0, 1.0, 0, false, false, nullptr));
					const double cuOut = VpvGpu::CodeUnit(out.planes[0].texture, out.repr.bits, 8);
					Assert::IsTrue(std::fabs(cuOut - (1.0 / 255.0)) <= 1.0e-9,
						L"PROD-01: R8 widened output must preserve CodeUnit == 1/255 via AnchorOutputFrameBitEncoding");
				}
				conn.Release(wf.gpu);
			}

			// (v) PROD-02 Red-Green: 3-plane planar YV12 ({CR}, {CB}) vs I420 ({CB}, {CR}) with asymmetric Cb=380 != Cr=660.
			{
				std::vector<uint16_t> yP(static_cast<size_t>(kW * kH), 0u), yV(static_cast<size_t>(kW * kH), 0u);
				for (size_t i = 0; i < yP.size(); ++i)
				{
					yP[i] = static_cast<uint16_t>(static_cast<uint32_t>(std::lround(sharpY[i])) << 6);
					yV[i] = static_cast<uint16_t>(static_cast<uint32_t>(std::lround(blurY[i])) << 6);
				}
				std::vector<uint16_t> cbPlane(static_cast<size_t>((kW / 2) * (kH / 2)), static_cast<uint16_t>(380u << 6));
				std::vector<uint16_t> crPlane(static_cast<size_t>((kW / 2) * (kH / 2)), static_cast<uint16_t>(660u << 6));
				TexOwner tYP(wf.gpu), tYV(wf.gpu), tCb(wf.gpu), tCr(wf.gpu);
				tYP.tex = CreateR16Plane(wf.gpu, kW, kH, yP);
				tYV.tex = CreateR16Plane(wf.gpu, kW, kH, yV);
				tCb.tex = CreateR16Plane(wf.gpu, kW / 2, kH / 2, cbPlane);
				tCr.tex = CreateR16Plane(wf.gpu, kW / 2, kH / 2, crPlane);

				auto runPlanar = [&](bool isYv12, double& outCbMid, double& outCrMid)
				{
					FakeVectorEngine ve = makeZeroVe();
					TdHostTestSupport::RecordingDemand demand;
					TdHostTestSupport::RecordingProducts products;
					for (uint64_t s = 1u; s <= 4u; ++s)
					{
						const bool isPeak = (s == 1u || s == 4u);
						products.p15[s] = TdHostTestSupport::P15Record(s, isPeak ? QualityPattern::FrameRole::Peak : QualityPattern::FrameRole::NonReference, true);
						products.p16[s] = TdHostTestSupport::P16Entry(s, isPeak ? 1.0 : 5.0, 8.0, 0x5200u + static_cast<uint32_t>(s));
					}
					VpvRenderer::Fields settings;
					settings.temporalDetail = "on";
					settings.tdGamesMode = true;
					const int hostKey = 0;
					TdHostConnection conn;
					ScopedGpuRelease<TdHostConnection> connGuard{ &conn, wf.gpu };
					for (uint64_t s = 1u; s <= 4u; ++s)
					{
						const bool isPeak = (s == 1u || s == 4u);
						pl_frame f{};
						f.num_planes = 3;
						f.planes[0].texture = isPeak ? tYP.tex : tYV.tex;
						f.planes[0].components = 1; f.planes[0].component_mapping[0] = PL_CHANNEL_Y;
						f.planes[1].texture = isYv12 ? tCr.tex : tCb.tex;
						f.planes[1].components = 1; f.planes[1].component_mapping[0] = isYv12 ? PL_CHANNEL_CR : PL_CHANNEL_CB;
						f.planes[2].texture = isYv12 ? tCb.tex : tCr.tex;
						f.planes[2].components = 1; f.planes[2].component_mapping[0] = isYv12 ? PL_CHANNEL_CB : PL_CHANNEL_CR;
						f.repr.sys = PL_COLOR_SYSTEM_BT_709;
						f.repr.levels = PL_COLOR_LEVELS_LIMITED;
						f.repr.bits.sample_depth = 16; f.repr.bits.color_depth = 10; f.repr.bits.bit_shift = 6;
						f.color = pl_color_space_bt709;
						f.crop = { 0.0f, 0.0f, static_cast<float>(kW), static_cast<float>(kH) };

						TdHostConnection::Frame hf{};
						hf.settings = &settings; hf.host = &hostKey; hf.seq = s;
						hf.width = kW; hf.height = kH; hf.backwardOnly = true;
						hf.demand = &demand; hf.products = &products;
						conn.OnFrame(hf);
						conn.ArmRenderContext(wf.gpu, wf.dispatch, f, &ve, 24.0, false, nullptr);
						pl_frame out{};
						Assert::IsTrue(conn.ApplyEntrancePicturePass(wf.gpu, wf.dispatch, f, out, s, 1.0, 1.0, 0, false, false, nullptr));

						const std::vector<double> p1 = DownloadP010LumaCodes(wf.gpu, out.planes[1].texture, kW / 2, kH / 2);
						const std::vector<double> p2 = DownloadP010LumaCodes(wf.gpu, out.planes[2].texture, kW / 2, kH / 2);
						const size_t mid = static_cast<size_t>((kH / 4) * (kW / 2) + (kW / 4));
						outCbMid = isYv12 ? p2[mid] : p1[mid];
						outCrMid = isYv12 ? p1[mid] : p2[mid];
						Assert::IsTrue(std::fabs(outCbMid - 380.0) <= 3.0, L"PROD-02: Cb channel must stay near 380 without UV swap");
						Assert::IsTrue(std::fabs(outCrMid - 660.0) <= 3.0, L"PROD-02: Cr channel must stay near 660 without UV swap");
					}
					conn.Release(wf.gpu);
				};

				double cbI420 = 0.0, crI420 = 0.0, cbYv12 = 0.0, crYv12 = 0.0;
				runPlanar(false, cbI420, crI420);
				runPlanar(true, cbYv12, crYv12);
				Assert::IsTrue(std::fabs(cbYv12 - cbI420) <= 1.0, L"PROD-02: YV12 Cb must match I420 Cb");
				Assert::IsTrue(std::fabs(crYv12 - crI420) <= 1.0, L"PROD-02: YV12 Cr must match I420 Cr");
			}

			// Part 2 (PROD-03 Red-Green): Dark full-range P10 (Y=12, G=+40 -> clean=-28 < 0) and bright WTW (Y=1010, G=-35 -> clean=+1045 > 1023)
			// on P010 vs R32F, plus R32F BTB (-0.04f) / WTW (+1.06f) preservation.
			{
				std::vector<uint16_t> yP010(static_cast<size_t>(kW * kH), 0u);
				std::vector<float> yR32(static_cast<size_t>(kW * kH), 0.0f);
				std::vector<float> gsSplit(static_cast<size_t>(kW * kH * 4), 0.0f);
				for (int y = 0; y < kH; ++y)
				{
					for (int x = 0; x < kW; ++x)
					{
						const size_t i = static_cast<size_t>(y * kW + x);
						const bool leftDark = (x < kW / 2);
						const double yCode = leftDark ? 12.0 : 1010.0;
						const double cleanCode = leftDark ? -28.0 : 1045.0;
						yP010[i] = static_cast<uint16_t>(static_cast<uint32_t>(std::lround(yCode)) << 6);
						yR32[i] = static_cast<float>(yCode / 1023.0);
						gsSplit[i * 4u + 3u] = static_cast<float>(cleanCode); // base = cleanCode, s1 = s2 = 0
					}
				}
				const double splitScale = static_cast<double>(RegionEvidence::BlockSizeFor(kH)) / 16.0;
				const int expectedB = GrainSplit::Gpu::BlockFor(splitScale);
				const int gsBW = (kW + expectedB - 1) / expectedB;
				const int gsBH = (kH + expectedB - 1) / expectedB;
				std::vector<float> gsBlocks(static_cast<size_t>(gsBW * gsBH * 4), 0.0f);
				for (size_t i = 0; i < static_cast<size_t>(gsBW * gsBH); ++i)
					gsBlocks[i * 4u + 0u] = 25.0f; // N

				TexOwner tYP010(wf.gpu), tYR32(wf.gpu), tUv16(wf.gpu), tUv32(wf.gpu), tGsSplit(wf.gpu), tGsBlocks(wf.gpu);
				tYP010.tex = CreateR16Plane(wf.gpu, kW, kH, yP010);
				tUv16.tex = CreateRg16Plane(wf.gpu, kW / 2, kH / 2, 512u, 512u);
				tGsSplit.tex = CreateRgba32Field(wf.gpu, kW, kH, gsSplit);
				tGsBlocks.tex = CreateRgba32Field(wf.gpu, gsBW, gsBH, gsBlocks);
				{
					pl_tex_params tp{};
					tp.w = kW; tp.h = kH; tp.format = fmtR32;
					tp.sampleable = true; tp.storable = true; tp.host_writable = true; tp.host_readable = true;
					tp.initial_data = yR32.data();
					tYR32.tex = pl_tex_create(wf.gpu, &tp); Assert::IsNotNull(tYR32.tex);

					std::vector<float> uvF(static_cast<size_t>((kW / 2) * (kH / 2) * 2), 0.5f);
					tp.w = kW / 2; tp.h = kH / 2; tp.format = fmtRG32; tp.initial_data = uvF.data();
					tUv32.tex = pl_tex_create(wf.gpu, &tp); Assert::IsNotNull(tUv32.tex);
				}

				auto runExcursion = [&](bool useFloat, double& outDarkCode, double& outBrightCode)
				{
					FakeVectorEngine ve = makeZeroVe();
					const int hostKey = 42;
					MemoDemand demand;
					demand.memo = std::make_shared<VpSkeleton::SkeletonMemo>();
					demand.memo->SetHost(&hostKey);
					demand.memo->SetRenderThread(std::this_thread::get_id());

					const double cuExpected = useFloat ? (1.0 / 1023.0) : (64.0 / 65535.0);
					VpSkeleton::OwnerFill p10Fill;
					p10Fill.frameScoped = true;
					p10Fill.fill = [&](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out)
					{
						auto gf = std::make_shared<GrainSplit::Gpu::Frame>();
						gf->split = tGsSplit.tex;
						gf->blocks = tGsBlocks.tex;
						gf->w = kW; gf->h = kH; gf->bw = gsBW; gf->bh = gsBH; gf->B = expectedB;
						gf->scale = splitScale;
						gf->codeUnit = cuExpected;
						gf->component = 0;
						gf->storage = GrainSplit::Storage::Full;
						gf->seq = req.seq;
						gf->version = GrainSplit::kUnitVersion;
						out.gpu.resource = gf.get();
						out.gpu.keepAlive = gf;
						return true;
					};
					Assert::IsTrue(demand.memo->RegisterOwnerFill(
						VpSkeleton::kP10GrainSplit, VpSkeleton::AcquireForm::Gpu,
						VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP10GrainSplit), std::move(p10Fill))
						== VpSkeleton::SkeletonMemo::Registration::Registered);

					TdHostTestSupport::RecordingProducts products;
					products.p15[1] = TdHostTestSupport::P15Record(1, QualityPattern::FrameRole::Peak, true);
					products.p15[2] = TdHostTestSupport::P15Record(2, QualityPattern::FrameRole::NonReference, true);
					products.p16[1] = TdHostTestSupport::P16Entry(1, 1.0, 8.0, 0x6101u);
					products.p16[2] = TdHostTestSupport::P16Entry(2, 5.0, 8.0, 0x6102u);

					VpvRenderer::Fields settings;
					settings.temporalDetail = "on";
					settings.tdGamesMode = true;
					TdHostConnection conn;
					ScopedGpuRelease<TdHostConnection> connGuard{ &conn, wf.gpu };

					pl_frame f{};
					f.num_planes = 2;
					f.planes[0].texture = useFloat ? tYR32.tex : tYP010.tex;
					f.planes[0].components = 1; f.planes[0].component_mapping[0] = 0;
					f.planes[1].texture = useFloat ? tUv32.tex : tUv16.tex;
					f.planes[1].components = 2; f.planes[1].component_mapping[0] = 1; f.planes[1].component_mapping[1] = 2;
					f.repr.sys = PL_COLOR_SYSTEM_BT_709;
					f.repr.levels = PL_COLOR_LEVELS_PC;
					f.repr.bits.sample_depth = useFloat ? 0 : 16;
					f.repr.bits.color_depth = 10;
					f.repr.bits.bit_shift = useFloat ? 0 : 6;
					f.color = pl_color_space_bt709;
					f.crop = { 0.0f, 0.0f, static_cast<float>(kW), static_cast<float>(kH) };

					pl_frame out2{};
					for (uint64_t s = 1u; s <= 2u; ++s)
					{
						TdHostConnection::Frame hf{};
						hf.settings = &settings; hf.host = &hostKey; hf.seq = s;
						hf.width = kW; hf.height = kH; hf.backwardOnly = true;
						hf.demand = &demand; hf.products = &products;
						conn.OnFrame(hf);
						conn.ArmRenderContext(wf.gpu, wf.dispatch, f, &ve, 24.0, false, nullptr);
						Assert::IsTrue(conn.ApplyEntrancePicturePass(wf.gpu, wf.dispatch, f, out2, s, 1.0, 1.0, 0, false, false, nullptr));
					}
					const size_t darkIdx = static_cast<size_t>((kH / 2) * kW + (kW / 4));
					const size_t brightIdx = static_cast<size_t>((kH / 2) * kW + (3 * kW / 4));
					if (useFloat)
					{
						const std::vector<float> vals = downloadF32(out2.planes[0].texture, kW, kH);
						outDarkCode = static_cast<double>(vals[darkIdx]) * 1023.0;
						outBrightCode = static_cast<double>(vals[brightIdx]) * 1023.0;
					}
					else
					{
						const std::vector<double> vals = DownloadP010LumaCodes(wf.gpu, out2.planes[0].texture, kW, kH);
						outDarkCode = vals[darkIdx];
						outBrightCode = vals[brightIdx];
					}
					conn.Release(wf.gpu);
				};

				double darkP010 = 0.0, brightP010 = 0.0, darkF32 = 0.0, brightF32 = 0.0;
				runExcursion(false, darkP010, brightP010);
				runExcursion(true, darkF32, brightF32);
				Assert::IsTrue(std::fabs(darkP010 - darkF32) <= 1.0,
					L"PROD-03: P010 affine bridge must match R32F within <= 1.0 code on negative clean=-28 excursion (zero dark-lift bias)");
				Assert::IsTrue(std::fabs(brightP010 - brightF32) <= 1.0,
					L"PROD-03: P010 affine bridge must match R32F within <= 1.0 code on WTW clean=+1045 excursion");

				// R32F BTB (-0.04f) / WTW (+1.06f) preservation.
				std::vector<float> btbWtw(static_cast<size_t>(kW * kH), 0.0f);
				for (int y = 0; y < kH; ++y)
					for (int x = 0; x < kW; ++x)
						btbWtw[static_cast<size_t>(y * kW + x)] = (x < kW / 2) ? -0.04f : 1.06f;
				TexOwner tBtb(wf.gpu);
				{
					pl_tex_params tp{};
					tp.w = kW; tp.h = kH; tp.format = fmtR32;
					tp.sampleable = true; tp.storable = true; tp.host_writable = true; tp.host_readable = true;
					tp.initial_data = btbWtw.data();
					tBtb.tex = pl_tex_create(wf.gpu, &tp); Assert::IsNotNull(tBtb.tex);
				}
				FakeVectorEngine ve = makeZeroVe();
				TdHostTestSupport::RecordingDemand demand;
				TdHostTestSupport::RecordingProducts products;
				products.p15[1] = TdHostTestSupport::P15Record(1, QualityPattern::FrameRole::Peak, true);
				products.p15[2] = TdHostTestSupport::P15Record(2, QualityPattern::FrameRole::NonReference, true);
				products.p16[1] = TdHostTestSupport::P16Entry(1, 1.0, 8.0, 0x6201u);
				products.p16[2] = TdHostTestSupport::P16Entry(2, 5.0, 8.0, 0x6202u);
				VpvRenderer::Fields settings;
				settings.temporalDetail = "on";
				settings.tdGamesMode = true;
				const int hostKey = 43;
				TdHostConnection conn;
				ScopedGpuRelease<TdHostConnection> connGuard{ &conn, wf.gpu };
				pl_frame fb{};
				fb.num_planes = 2;
				fb.planes[0].texture = tBtb.tex; fb.planes[0].components = 1; fb.planes[0].component_mapping[0] = 0;
				fb.planes[1].texture = tUv32.tex; fb.planes[1].components = 2; fb.planes[1].component_mapping[0] = 1; fb.planes[1].component_mapping[1] = 2;
				fb.repr.sys = PL_COLOR_SYSTEM_BT_709; fb.repr.levels = PL_COLOR_LEVELS_PC;
				fb.repr.bits = { 0, 10, 0 };
				fb.color = pl_color_space_bt709;
				fb.crop = { 0.0f, 0.0f, static_cast<float>(kW), static_cast<float>(kH) };
				pl_frame outBtb{};
				for (uint64_t s = 1u; s <= 2u; ++s)
				{
					TdHostConnection::Frame hf{};
					hf.settings = &settings; hf.host = &hostKey; hf.seq = s;
					hf.width = kW; hf.height = kH; hf.backwardOnly = true;
					hf.demand = &demand; hf.products = &products;
					conn.OnFrame(hf);
					conn.ArmRenderContext(wf.gpu, wf.dispatch, fb, &ve, 24.0, false, nullptr);
					Assert::IsTrue(conn.ApplyEntrancePicturePass(wf.gpu, wf.dispatch, fb, outBtb, s, 1.0, 1.0, 0, false, false, nullptr));
				}
				const std::vector<float> outBtbVals = downloadF32(outBtb.planes[0].texture, kW, kH);
				Assert::IsTrue(outBtbVals[static_cast<size_t>((kH / 2) * kW + (kW / 4))] < -0.02f,
					L"R32F BTB (-0.04f) must be preserved without [0, 1] clamping");
				Assert::IsTrue(outBtbVals[static_cast<size_t>((kH / 2) * kW + (3 * kW / 4))] > 1.04f,
					L"R32F WTW (+1.06f) must be preserved without [0, 1] clamping");
				conn.Release(wf.gpu);
			}

			wf.AssertCleanLog();
		}

		// TEST-23 / GAP-04 (P0): Host lazy LateCarryH4 materialization on H4, Hop 1/2 decay & Hop 3 expiry,
		// cross-cut zero-ghosting negative control, and PROD-20 VRAM governor shedding of tdDeltaTex/outYCodeTex.
		BEGIN_TEST_METHOD_ATTRIBUTE(Phase2A_HostLazyLateCarryMaterializesOnH4ExpiresOnHop3AndShedsCleanly)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Phase2A_HostLazyLateCarryMaterializesOnH4ExpiresOnHop3AndShedsCleanly)
		{
			struct LocalWarpCtx
			{
				std::string capturedLog;
				pl_log log = nullptr;
				pl_d3d11 d3d11 = nullptr;
				pl_gpu gpu = nullptr;
				pl_dispatch dispatch = nullptr;

				LocalWarpCtx() = default;
				LocalWarpCtx(const LocalWarpCtx&) = delete;
				LocalWarpCtx& operator=(const LocalWarpCtx&) = delete;

				void Init()
				{
					pl_log_params lp = pl_log_default_params;
					lp.log_level = PL_LOG_WARN;
					lp.log_priv = &capturedLog;
					lp.log_cb = [](void* priv, enum pl_log_level level, const char* msg)
					{
						if (level > PL_LOG_WARN || priv == nullptr || msg == nullptr)
							return;
						if (std::strstr(msg, "Spent ") != nullptr && std::strstr(msg, "(slow!)") != nullptr)
							return;
						auto* out = static_cast<std::string*>(priv);
						if (out->size() < 2048u)
						{
							out->append(msg);
							out->push_back('\n');
						}
					};
					log = pl_log_create(PL_API_VER, &lp);
					if (log == nullptr) return;
					const pl_d3d11_params dp = ExtendedRangeGpuProbe::TestDeviceParams();
					d3d11 = ::vpv::tests::AttachSharedTestPlCacheOnCreate(pl_d3d11_create(log, &dp));
					if (d3d11 == nullptr) return;
					gpu = d3d11->gpu;
					if (gpu == nullptr) return;
					dispatch = pl_dispatch_create(log, gpu);
				}

				void AssertReady() const
				{
					Assert::IsNotNull(log); Assert::IsNotNull(d3d11); Assert::IsNotNull(gpu); Assert::IsNotNull(dispatch);
				}

				void AssertCleanLog() const
				{
					Assert::IsTrue(capturedLog.empty(), L"Unexpected PL_LOG_WARN/ERR during Host Lazy LateCarry test");
				}

				~LocalWarpCtx()
				{
					if (dispatch) pl_dispatch_destroy(&dispatch);
					if (d3d11) ::vpv::tests::DetachCacheAndDestroyD3d11(&d3d11);
					if (log) pl_log_destroy(&log);
				}
			};

			struct LcDispatchSpy
			{
				int materializeCount = 0;
				int applyLcCount = 0;
				void Reset() { materializeCount = 0; applyLcCount = 0; }
				static void Callback(void* priv, const pl_dispatch_info* info)
				{
					auto* self = static_cast<LcDispatchSpy*>(priv);
					if (self == nullptr || info == nullptr || info->shader == nullptr || info->shader->description == nullptr)
						return;
					if (std::strstr(info->shader->description, "td_stage4_materialize_lazy_lc_delta") != nullptr)
						++self->materializeCount;
					if (std::strstr(info->shader->description, "td_stage4_apply_late_carry") != nullptr)
						++self->applyLcCount;
				}
			};

			struct ScopedLcSpy
			{
				pl_dispatch dp = nullptr;
				ScopedLcSpy(pl_dispatch d, LcDispatchSpy* s) : dp(d)
				{
					if (dp) pl_dispatch_callback(dp, s, &LcDispatchSpy::Callback);
				}
				~ScopedLcSpy()
				{
					if (dp) pl_dispatch_callback(dp, nullptr, nullptr);
				}
			};

			struct CutDemand final : public TdHostTestSupport::RecordingDemand
			{
				uint64_t cutSeq = 0;
				std::shared_ptr<VpSkeleton::SkeletonMemo> memo;
				Vpv::Skeleton::FrameMemo MemoFor(const void* h, uint64_t s) override
				{
					++memoFor;
					Vpv::Skeleton::FrameMemo fm;
					fm.host = h;
					fm.memo = memo;
					fm.seq = s;
					return fm;
				}
				Vpv::Skeleton::SceneAnswer SceneOf(const void*, uint64_t seq) const override
				{
					Vpv::Skeleton::SceneAnswer sa{};
					if (cutSeq != 0u && seq == cutSeq)
					{
						sa.known = true;
						sa.cut = true;
					}
					return sa;
				}
			};

			LocalWarpCtx wf;
			wf.Init();
			wf.AssertReady();
			LcDispatchSpy spy;
			ScopedLcSpy spyGuard(wf.dispatch, &spy);

			constexpr int kW = 64, kH = 64;
			constexpr int kCW = kW / 16, kCH = kH / 16;

			// Strong textured Peak vs heavily blurred Valley so on-time repair delta exceeds +12 codes.
			std::vector<double> peakY(static_cast<size_t>(kW * kH), 512.0);
			std::vector<double> valY(static_cast<size_t>(kW * kH), 512.0);
			for (int y = 0; y < kH; ++y)
			{
				for (int x = 0; x < kW; ++x)
				{
					const double wave = 40.0 * std::sin(1.1 * static_cast<double>(x)) * std::cos(1.1 * static_cast<double>(y));
					peakY[static_cast<size_t>(y * kW + x)] = 512.0 + wave;
					valY[static_cast<size_t>(y * kW + x)] = 512.0 + 0.15 * wave;
				}
			}
			auto toP010 = [](const std::vector<double>& c)
			{
				std::vector<uint16_t> u(c.size(), 0u);
				for (size_t i = 0; i < c.size(); ++i)
					u[i] = static_cast<uint16_t>(static_cast<uint32_t>((std::max)(64, (std::min)(940, static_cast<int>(std::lround(c[i]))))) << 6);
				return u;
			};

			TexOwner yPeakTex(wf.gpu), yValTex(wf.gpu), uvTex(wf.gpu), vfTex(wf.gpu);
			yPeakTex.tex = CreateR16Plane(wf.gpu, kW, kH, toP010(peakY));
			yValTex.tex = CreateR16Plane(wf.gpu, kW, kH, toP010(valY));
			uvTex.tex = CreateRg16Plane(wf.gpu, kW / 2, kH / 2, 512u, 512u);

			std::vector<float> zeroVf(static_cast<size_t>(kCW * kCH * 4), 0.0f);
			for (int i = 0; i < kCW * kCH; ++i)
			{
				zeroVf[static_cast<size_t>(i * 4 + 2)] = 0.95f;
				zeroVf[static_cast<size_t>(i * 4 + 3)] = 8.0f;
			}
			vfTex.tex = CreateRgba32Field(wf.gpu, kCW, kCH, zeroVf);

			FakeVectorEngine ve;
			for (uint64_t s = 2u; s <= 14u; ++s)
			{
				VpMotion::VerifiedField vf{};
				vf.seq = s; vf.pairFrom = s - 1u; vf.pairTo = s;
				vf.bwd = vfTex.tex; vf.gridW = kCW; vf.gridH = kCH; vf.blockSize = 16; vf.scaleToSourcePx = 1.0f;
				ve.fields[s] = vf;
			}
			ve.latestSeq = 14u;

			const int hostKey = 101;
			const double p10Scale = static_cast<double>(RegionEvidence::BlockSizeFor(kH)) / 16.0;
			const int p10B = GrainSplit::Gpu::BlockFor(p10Scale);
			const int gsBW = (kW + p10B - 1) / p10B;
			const int gsBH = (kH + p10B - 1) / p10B;
			std::vector<float> gsPeakSplit(static_cast<size_t>(kW * kH * 4), 0.0f);
			std::vector<float> gsValSplit(static_cast<size_t>(kW * kH * 4), 0.0f);
			for (size_t i = 0; i < static_cast<size_t>(kW * kH); ++i)
			{
				gsPeakSplit[i * 4u + 3u] = static_cast<float>((std::max)(64, (std::min)(940, static_cast<int>(std::lround(peakY[i])))));
				gsValSplit[i * 4u + 3u] = static_cast<float>((std::max)(64, (std::min)(940, static_cast<int>(std::lround(valY[i])))));
			}
			std::vector<float> gsBlocks(static_cast<size_t>(gsBW * gsBH * 4), 0.0f);
			for (size_t i = 0; i < static_cast<size_t>(gsBW * gsBH); ++i)
				gsBlocks[i * 4u + 0u] = 25.0f;
			TexOwner tGsPeak(wf.gpu), tGsVal(wf.gpu), tGsBlocks(wf.gpu);
			tGsPeak.tex = CreateRgba32Field(wf.gpu, kW, kH, gsPeakSplit);
			tGsVal.tex = CreateRgba32Field(wf.gpu, kW, kH, gsValSplit);
			tGsBlocks.tex = CreateRgba32Field(wf.gpu, gsBW, gsBH, gsBlocks);

			CutDemand demand;
			demand.memo = std::make_shared<VpSkeleton::SkeletonMemo>();
			demand.memo->SetHost(&hostKey);
			demand.memo->SetRenderThread(std::this_thread::get_id());
			{
				VpSkeleton::OwnerFill p10Fill;
				p10Fill.frameScoped = true;
				p10Fill.view = true;
				p10Fill.variantAxes = GrainSplit::Gpu::VariantOwner::ServedAxes();
				p10Fill.fill = [&](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out)
				{
					auto gf = std::make_shared<GrainSplit::Gpu::Frame>();
					const bool isPeak = (req.seq == 1u || req.seq == 6u || req.seq == 8u || req.seq == 11u);
					gf->split = isPeak ? tGsPeak.tex : tGsVal.tex;
					gf->blocks = tGsBlocks.tex;
					gf->w = kW; gf->h = kH; gf->bw = gsBW; gf->bh = gsBH; gf->B = p10B;
					gf->scale = p10Scale;
					gf->codeUnit = 64.0 / 65535.0;
					gf->component = 0;
					gf->storage = GrainSplit::Storage::Full;
					gf->seq = req.seq;
					gf->version = GrainSplit::kUnitVersion;
					out.gpu.resource = gf.get();
					out.gpu.keepAlive = gf;
					return true;
				};
				Assert::IsTrue(demand.memo->RegisterOwnerFill(
					VpSkeleton::kP10GrainSplit, VpSkeleton::AcquireForm::Gpu,
					VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP10GrainSplit), std::move(p10Fill))
					== VpSkeleton::SkeletonMemo::Registration::Registered);
			}
			TdHostTestSupport::RecordingProducts products;
			auto seedMeta = [&](uint64_t s, bool isPeak)
			{
				products.p15[s] = TdHostTestSupport::P15Record(s, isPeak ? QualityPattern::FrameRole::Peak : QualityPattern::FrameRole::NonReference, true);
				products.p15[s].SetBitDepthForensics(isPeak ? 1.0f : 48.0f, 0u);
				products.p16[s] = TdHostTestSupport::P16Entry(s, isPeak ? 1.0 : 8.0, 8.0, 0x7000u + static_cast<uint32_t>(s));
			};
			for (uint64_t s = 1u; s <= 14u; ++s)
				seedMeta(s, (s == 1u || s == 6u || s == 8u || s == 11u));

			VpvRenderer::Fields settings;
			settings.temporalDetail = "on";
			settings.tdGamesMode = true;
			settings.tdLimitKappa = 3.0;
			TdHostConnection conn;
			ScopedGpuRelease<TdHostConnection> connGuard{ &conn, wf.gpu };

			const pl_frame fPeak = MakeP010Frame(yPeakTex.tex, uvTex.tex, kW, kH);
			const pl_frame fVal = MakeP010Frame(yValTex.tex, uvTex.tex, kW, kH);

			auto runStep = [&](uint64_t seq, const pl_frame& src, bool lateBudget, bool cut, pl_frame& out) -> bool
			{
				TdHostConnection::Frame hf{};
				hf.settings = &settings;
				hf.host = &hostKey;
				hf.seq = seq;
				hf.width = kW;
				hf.height = kH;
				hf.backwardOnly = true;
				hf.renderBudgetExceeded = lateBudget;
				hf.sceneCut = cut;
				hf.demand = &demand;
				hf.products = &products;
				conn.OnFrame(hf);
				conn.ArmRenderContext(wf.gpu, wf.dispatch, src, &ve, 24.0, false, nullptr);
				return conn.ApplyEntrancePicturePass(wf.gpu, wf.dispatch, src, out, seq, 1.0, 1.0, 0, false, false, nullptr);
			};

			// 1. On-time seq=1 (Peak) and seq=2 (NonReference): 0 lazy materializations on normal frames.
			spy.Reset();
			pl_frame r1{}, r2{};
			Assert::IsTrue(runStep(1u, fPeak, false, false, r1));
			Assert::IsFalse(conn.LastLateCarryApplied());
			Assert::IsTrue(runStep(2u, fVal, false, false, r2));
			Assert::IsFalse(conn.LastLateCarryApplied());
			Assert::AreEqual(0, spy.materializeCount, L"Normal on-time frames must issue 0 td_stage4_materialize_lazy_lc_delta dispatches");

			const std::vector<double> codes2 = DownloadP010LumaCodes(wf.gpu, r2.planes[0].texture, kW, kH);
			const std::vector<double> srcValCodes = DownloadP010LumaCodes(wf.gpu, yValTex.tex, kW, kH);
			size_t bestIdx = 0;
			double bestDelta2 = 0.0;
			for (int y = 12; y < kH - 12; ++y)
			{
				for (int x = 12; x < kW - 12; ++x)
				{
					const size_t i = static_cast<size_t>(y * kW + x);
					const double d = codes2[i] - srcValCodes[i];
					if (d > bestDelta2)
					{
						bestDelta2 = d;
						bestIdx = i;
					}
				}
			}
			Assert::IsTrue(bestDelta2 > 12.0, L"On-time seq=2 repair delta must exceed +12 codes before LateCarryH4 test");

			// 2. seq=3 (LateCarryH4 Hop 1): materializes lazy delta, carries ~2/3 delta.
			spy.Reset();
			pl_frame r3{};
			Assert::IsTrue(runStep(3u, fVal, true, false, r3));
			Assert::IsTrue(conn.LastLateCarryApplied(), L"Hop 1 must set LastLateCarryApplied() == true");
			Assert::IsTrue(conn.StandIns().IsActive(StandInKind::LateCarryActive), L"Hop 1 must engage LateCarryActive");
			Assert::IsTrue(spy.materializeCount >= 1, L"Hop 1 must fire td_stage4_materialize_lazy_lc_delta");
			Assert::IsTrue(spy.applyLcCount >= 1, L"Hop 1 must fire td_stage4_apply_late_carry");
			const std::vector<double> codes3 = DownloadP010LumaCodes(wf.gpu, r3.planes[0].texture, kW, kH);
			const double dHop1 = codes3[bestIdx] - srcValCodes[bestIdx];
			Assert::IsTrue(dHop1 > 0.45 * bestDelta2 && dHop1 < 0.85 * bestDelta2,
				L"Hop 1 carried delta must be ~2/3 of on-time delta");

			// seq=4 (Hop 2): carries ~1/3 delta (strictly smaller than Hop 1, still positive).
			pl_frame r4{};
			Assert::IsTrue(runStep(4u, fVal, true, false, r4));
			Assert::IsTrue(conn.LastLateCarryApplied(), L"Hop 2 must set LastLateCarryApplied() == true");
			const std::vector<double> codes4 = DownloadP010LumaCodes(wf.gpu, r4.planes[0].texture, kW, kH);
			const double dHop2 = codes4[bestIdx] - srcValCodes[bestIdx];
			Assert::IsTrue(dHop2 > 0.15 * bestDelta2 && dHop2 < dHop1,
				L"Hop 2 carried delta must decay to ~1/3 of on-time delta");

			// seq=5 (Hop 3): late carry expires (!LastLateCarryApplied()) into BackwardOnlyH3 + LocalPeaksOnly
			// with BOTH StandInKind::LateCarryExpired and StandInKind::TierSteppedDown visibly ON!
			pl_frame r5{};
			Assert::IsTrue(runStep(5u, fVal, true, false, r5), L"Hop 3 H3 reduced-strength pass must succeed");
			Assert::IsFalse(conn.LastLateCarryApplied(), L"Hop 3 must expire (!LastLateCarryApplied())");
			Assert::IsTrue(conn.StandIns().IsActive(StandInKind::LateCarryExpired), L"Hop 3 must engage LateCarryExpired");
			Assert::IsTrue(conn.StandIns().IsActive(StandInKind::TierSteppedDown), L"Hop 3 must engage TierSteppedDown");
			Assert::IsTrue(conn.EffectiveTier() == TdTier::LocalPeaksOnly,
				L"Audit C S5: Hop 3 past late carry must drop immediately to LocalPeaksOnly");

			// Sustained expired overload (seq=6 Peak -> seq=7 Valley, still renderBudgetExceeded=true):
			// verifies picture repair in BackwardOnlyH3 / LocalPeaksOnly is strictly > 0 and strictly < on-time!
			pl_frame r6Over{}, r7Over{};
			Assert::IsTrue(runStep(6u, fPeak, true, false, r6Over), L"Sustained overload Peak frame must run in H3");
			Assert::IsTrue(runStep(7u, fVal, true, false, r7Over), L"Sustained overload Valley frame must run in H3");
			Assert::IsFalse(conn.LastLateCarryApplied(), L"Sustained expired overload must not use LateCarry");
			Assert::IsTrue(conn.StandIns().IsActive(StandInKind::LateCarryExpired), L"LateCarryExpired remains visibly ON");
			Assert::IsTrue(conn.StandIns().IsActive(StandInKind::TierSteppedDown), L"TierSteppedDown remains visibly ON");
			Assert::IsTrue(conn.EffectiveTier() == TdTier::LocalPeaksOnly);
			const std::vector<double> codes7Over = DownloadP010LumaCodes(wf.gpu, r7Over.planes[0].texture, kW, kH);
			const double dExpired = codes7Over[bestIdx] - srcValCodes[bestIdx];
			Assert::IsTrue(dExpired > 0.0 && dExpired < bestDelta2,
				L"F25 / NeonAudit:2099: expired-overload H3 LocalPeaksOnly picture repair must be > 0 and < on-time");

			// 3a. Rule-3 Negative Control: re-seed on-time (seq=8 Peak, seq=9 Valley), then cut + renderBudgetExceeded on seq=10 -> bit-for-bit passthrough.
			pl_frame r8{}, r9CutSeed{}, r10Cut{};
			Assert::IsTrue(runStep(8u, fPeak, false, false, r8));
			Assert::IsTrue(runStep(9u, fVal, false, false, r9CutSeed));
			demand.cutSeq = 10u;
			const bool okCut = runStep(10u, fVal, true, true, r10Cut);
			demand.cutSeq = 0u;
			Assert::IsFalse(conn.LastLateCarryApplied(), L"Cut frame must never apply LateCarry");
			if (okCut && r10Cut.planes[0].texture != nullptr && r10Cut.planes[0].texture != yValTex.tex)
			{
				const std::vector<double> codes10 = DownloadP010LumaCodes(wf.gpu, r10Cut.planes[0].texture, kW, kH);
				for (size_t i = 0; i < codes10.size(); ++i)
					Assert::AreEqual(srcValCodes[i], codes10[i], L"Cut frame must match srcY bit-for-bit (0 cross-cut ghosting)");
			}

			// 3b. PROD-20 VRAM Shedding Check: re-seed & fire H4 so LateCarry + tdDeltaTex + outYCodeTex are live,
			// then tighten GovernorPlan to shed LateCarry only (levels[1]) and assert persistent VRAM drops <= grantedBytes.
			pl_frame r11{}, r12{}, r13{}, r14{};
			Assert::IsTrue(runStep(11u, fPeak, false, false, r11));
			Assert::IsTrue(runStep(12u, fVal, false, false, r12));
			Assert::IsTrue(runStep(13u, fVal, true, false, r13));
			Assert::IsTrue(conn.LastLateCarryApplied());

			const uint64_t allocWithLc = conn.AllocatedGpuBytes();
			uint64_t lumaChromaGrantBytes = 0u;
			uint64_t tdHeldWithLc = 0u;
			{
				const VpSkeleton::VramUsers::Snapshot snap = VpSkeleton::VramUsers::Instance().Take();
				for (const auto& u : snap.users)
				{
					if (u.id == VpSkeleton::kUserTemporalDetail && u.levels.size() >= 2u)
						lumaChromaGrantBytes = u.levels[1]; // Luma + Chroma without LateCarry
				}
				for (const auto& kv : snap.heldById)
				{
					if (kv.first == VpSkeleton::kUserTemporalDetail)
						tdHeldWithLc = kv.second;
				}
			}
			Assert::IsTrue(lumaChromaGrantBytes > 0u && tdHeldWithLc > 0u);

			auto shedLcPlan = std::make_shared<VpSkeleton::GovernorPlan>();
			VpSkeleton::UserGrant lcGrant{};
			lcGrant.id = VpSkeleton::kUserTemporalDetail;
			lcGrant.level = 1;
			lcGrant.bytes = lumaChromaGrantBytes;
			lcGrant.reduced = true;
			lcGrant.shed = false;
			shedLcPlan->grants.push_back(lcGrant);
			const int planOwner = 202;
			VpSkeleton::VramUsers::Instance().SetGovernorPlan(&planOwner, shedLcPlan);
			ScopedGovernorPlanClear planGuard(&planOwner);

			Assert::IsTrue(runStep(14u, fVal, false, false, r14));
			const uint64_t allocAfterShed = conn.AllocatedGpuBytes();
			uint64_t tdHeldAfterShed = 0u;
			{
				const VpSkeleton::VramUsers::Snapshot snap = VpSkeleton::VramUsers::Instance().Take();
				for (const auto& kv : snap.heldById)
				{
					if (kv.first == VpSkeleton::kUserTemporalDetail)
						tdHeldAfterShed = kv.second;
				}
			}
			Assert::IsTrue(allocAfterShed < allocWithLc,
				L"PROD-20: Shedding LateCarry must free tdDeltaTex, outYCodeTex, and lateCarry textures");
			Assert::IsTrue(tdHeldAfterShed <= lumaChromaGrantBytes,
				L"PROD-20: Persistent TD VRAM after LateCarry shedding must be <= grantedBytes");

			conn.Release(wf.gpu);
			wf.AssertCleanLog();
		}

		// TEST-15 (Host half, P1): Cropped FaceMask protects upper active band (faceDeltaRms <= 1.0) vs same-input
		// faceWanted = false control (faceDeltaRms > 4.0) and wrong-grid FaceBytes(160, 160) FaceMaskSizeMismatch control.
		BEGIN_TEST_METHOD_ATTRIBUTE(Aud12b_CroppedFaceMaskProtectsUpperBandVsUnmaskedAndMismatchedSizeControls)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Aud12b_CroppedFaceMaskProtectsUpperBandVsUnmaskedAndMismatchedSizeControls)
		{
			struct LocalWarpCtx
			{
				std::string capturedLog;
				pl_log log = nullptr;
				pl_d3d11 d3d11 = nullptr;
				pl_gpu gpu = nullptr;
				pl_dispatch dispatch = nullptr;

				LocalWarpCtx() = default;
				LocalWarpCtx(const LocalWarpCtx&) = delete;
				LocalWarpCtx& operator=(const LocalWarpCtx&) = delete;

				void Init()
				{
					pl_log_params lp = pl_log_default_params;
					lp.log_level = PL_LOG_WARN;
					lp.log_priv = &capturedLog;
					lp.log_cb = [](void* priv, enum pl_log_level level, const char* msg)
					{
						if (level > PL_LOG_WARN || priv == nullptr || msg == nullptr)
							return;
						if (std::strstr(msg, "Spent ") != nullptr && std::strstr(msg, "(slow!)") != nullptr)
							return;
						auto* out = static_cast<std::string*>(priv);
						if (out->size() < 2048u)
						{
							out->append(msg);
							out->push_back('\n');
						}
					};
					log = pl_log_create(PL_API_VER, &lp);
					if (log == nullptr) return;
					const pl_d3d11_params dp = ExtendedRangeGpuProbe::TestDeviceParams();
					d3d11 = ::vpv::tests::AttachSharedTestPlCacheOnCreate(pl_d3d11_create(log, &dp));
					if (d3d11 == nullptr) return;
					gpu = d3d11->gpu;
					if (gpu == nullptr) return;
					dispatch = pl_dispatch_create(log, gpu);
				}

				void AssertReady() const
				{
					Assert::IsNotNull(log); Assert::IsNotNull(d3d11); Assert::IsNotNull(gpu); Assert::IsNotNull(dispatch);
				}

				void AssertCleanLog() const
				{
					Assert::IsTrue(capturedLog.empty(), L"Unexpected PL_LOG_WARN/ERR during Aud12b");
				}

				~LocalWarpCtx()
				{
					if (dispatch) pl_dispatch_destroy(&dispatch);
					if (d3d11) ::vpv::tests::DetachCacheAndDestroyD3d11(&d3d11);
					if (log) pl_log_destroy(&log);
				}
			};

			LocalWarpCtx wf;
			wf.Init();
			wf.AssertReady();

			constexpr int kFullW = 320, kFullH = 240;
			constexpr int kCropW = 320, kCropH = 160;
			constexpr int kCW = kFullW / 16, kCH = kFullH / 16;

			std::vector<double> sharpY(static_cast<size_t>(kFullW * kFullH), 512.0);
			std::vector<double> blurY(static_cast<size_t>(kFullW * kFullH), 512.0);
			for (int y = 0; y < kFullH; ++y)
			{
				for (int x = 0; x < kFullW; ++x)
				{
					const double wave = 40.0 * std::sin(1.1 * static_cast<double>(x)) * std::cos(1.1 * static_cast<double>(y));
					sharpY[static_cast<size_t>(y * kFullW + x)] = 512.0 + wave;
					blurY[static_cast<size_t>(y * kFullW + x)] = 512.0 + 0.15 * wave;
				}
			}
			auto toP010 = [](const std::vector<double>& c)
			{
				std::vector<uint16_t> u(c.size(), 0u);
				for (size_t i = 0; i < c.size(); ++i)
					u[i] = static_cast<uint16_t>(static_cast<uint32_t>((std::max)(64, (std::min)(940, static_cast<int>(std::lround(c[i]))))) << 6);
				return u;
			};

			TexOwner yPeak(wf.gpu), yVal(wf.gpu), uvTex(wf.gpu), vfTex(wf.gpu);
			yPeak.tex = CreateR16Plane(wf.gpu, kFullW, kFullH, toP010(sharpY));
			yVal.tex = CreateR16Plane(wf.gpu, kFullW, kFullH, toP010(blurY));
			uvTex.tex = CreateRg16Plane(wf.gpu, kFullW / 2, kFullH / 2, 512u, 512u);

			std::vector<float> zeroVf(static_cast<size_t>(kCW * kCH * 4), 0.0f);
			for (int i = 0; i < kCW * kCH; ++i)
			{
				zeroVf[static_cast<size_t>(i * 4 + 2)] = 0.95f;
				zeroVf[static_cast<size_t>(i * 4 + 3)] = 8.0f;
			}
			vfTex.tex = CreateRgba32Field(wf.gpu, kCW, kCH, zeroVf);

			const std::vector<double> srcValCodes = DownloadP010LumaCodes(wf.gpu, yVal.tex, kFullW, kFullH);

			struct FaceMemoDemand final : public TdHostTestSupport::RecordingDemand
			{
				std::shared_ptr<VpSkeleton::SkeletonMemo> memo;
				Vpv::Skeleton::FrameMemo MemoFor(const void* h, uint64_t s) override
				{
					++memoFor;
					Vpv::Skeleton::FrameMemo fm;
					fm.host = h;
					fm.memo = memo;
					fm.seq = s;
					return fm;
				}
			};

			const double fP10Scale = static_cast<double>(RegionEvidence::BlockSizeFor(kFullH)) / 16.0;
			const int fP10B = GrainSplit::Gpu::BlockFor(fP10Scale);
			const int fGsBW = (kFullW + fP10B - 1) / fP10B;
			const int fGsBH = (kFullH + fP10B - 1) / fP10B;
			std::vector<float> fGsPeakSplit(static_cast<size_t>(kFullW * kFullH * 4), 0.0f);
			std::vector<float> fGsValSplit(static_cast<size_t>(kFullW * kFullH * 4), 0.0f);
			for (size_t i = 0; i < static_cast<size_t>(kFullW * kFullH); ++i)
			{
				fGsPeakSplit[i * 4u + 3u] = static_cast<float>((std::max)(64, (std::min)(940, static_cast<int>(std::lround(sharpY[i])))));
				fGsValSplit[i * 4u + 3u] = static_cast<float>((std::max)(64, (std::min)(940, static_cast<int>(std::lround(blurY[i])))));
			}
			std::vector<float> fGsBlocks(static_cast<size_t>(fGsBW * fGsBH * 4), 0.0f);
			for (size_t i = 0; i < static_cast<size_t>(fGsBW * fGsBH); ++i)
				fGsBlocks[i * 4u + 0u] = 25.0f;
			TexOwner tFaceGsPeak(wf.gpu), tFaceGsVal(wf.gpu), tFaceGsBlocks(wf.gpu);
			tFaceGsPeak.tex = CreateRgba32Field(wf.gpu, kFullW, kFullH, fGsPeakSplit);
			tFaceGsVal.tex = CreateRgba32Field(wf.gpu, kFullW, kFullH, fGsValSplit);
			tFaceGsBlocks.tex = CreateRgba32Field(wf.gpu, fGsBW, fGsBH, fGsBlocks);

			auto runCase = [&](bool faceWanted, int faceGridW, int faceGridH, double& outFaceRms, bool& outMismatch)
			{
				FakeVectorEngine ve;
				for (uint64_t s = 2u; s <= 3u; ++s)
				{
					VpMotion::VerifiedField vf{};
					vf.seq = s; vf.pairFrom = s - 1u; vf.pairTo = s;
					vf.bwd = vfTex.tex; vf.gridW = kCW; vf.gridH = kCH; vf.blockSize = 16; vf.scaleToSourcePx = 1.0f;
					ve.fields[s] = vf;
				}
				ve.latestSeq = 3u;

				const int hostKey = 301;
				FaceMemoDemand demand;
				demand.faceWanted = faceWanted;
				demand.memo = std::make_shared<VpSkeleton::SkeletonMemo>();
				demand.memo->SetHost(&hostKey);
				demand.memo->SetRenderThread(std::this_thread::get_id());
				{
					VpSkeleton::OwnerFill p10Fill;
					p10Fill.frameScoped = true;
					p10Fill.view = true;
					p10Fill.variantAxes = GrainSplit::Gpu::VariantOwner::ServedAxes();
					p10Fill.fill = [&](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out)
					{
						auto gf = std::make_shared<GrainSplit::Gpu::Frame>();
						gf->split = (req.seq == 1u) ? tFaceGsPeak.tex : tFaceGsVal.tex;
						gf->blocks = tFaceGsBlocks.tex;
						gf->w = kFullW; gf->h = kFullH; gf->bw = fGsBW; gf->bh = fGsBH; gf->B = fP10B;
						gf->scale = fP10Scale;
						gf->codeUnit = 64.0 / 65535.0;
						gf->component = 0;
						gf->active = { 0, 48, 320, 208 };
						gf->storage = GrainSplit::Storage::Full;
						gf->seq = req.seq;
						gf->version = GrainSplit::kUnitVersion;
						out.gpu.resource = gf.get();
						out.gpu.keepAlive = gf;
						return true;
					};
					Assert::IsTrue(demand.memo->RegisterOwnerFill(
						VpSkeleton::kP10GrainSplit, VpSkeleton::AcquireForm::Gpu,
						VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP10GrainSplit), std::move(p10Fill))
						== VpSkeleton::SkeletonMemo::Registration::Registered);
				}
				TdHostTestSupport::RecordingProducts products;
				for (uint64_t s = 1u; s <= 2u; ++s)
				{
					const bool isPeak = (s == 1u);
					products.p15[s] = TdHostTestSupport::P15Record(s, isPeak ? QualityPattern::FrameRole::Peak : QualityPattern::FrameRole::NonReference, true);
					products.p15[s].SetBitDepthForensics(isPeak ? 1.0f : 48.0f, 0u);
					products.p16[s] = TdHostTestSupport::P16Entry(s, isPeak ? 1.0 : 8.0, 8.0, 0x8100u + static_cast<uint32_t>(s));
					if (faceGridW > 0 && faceGridH > 0)
					{
						products.face[s] = TdHostTestSupport::FaceBytes(faceGridW, faceGridH,
							{ TdHostTestSupport::BoxAt(64.0f, 64.0f, 256.0f, 128.0f) });
					}
				}

				VpvRenderer::Fields settings;
				settings.temporalDetail = "on";
				settings.tdGamesMode = true;
				settings.tdLimitKappa = 3.0;
				TdHostConnection conn;
				ScopedGpuRelease<TdHostConnection> connGuard{ &conn, wf.gpu };

				pl_frame outLast{};
				for (uint64_t s = 1u; s <= 2u; ++s)
				{
					pl_frame f = MakeP010Frame((s == 1u) ? yPeak.tex : yVal.tex, uvTex.tex, kFullW, kFullH);
					f.crop = { 0.0f, 48.0f, 320.0f, 208.0f };

					TdHostConnection::Frame hf{};
					hf.settings = &settings; hf.host = &hostKey; hf.seq = s;
					hf.width = kCropW; hf.height = kCropH;
					hf.sourceWidth = kFullW; hf.sourceHeight = kFullH;
					hf.cropOriginX = 0.0f; hf.cropOriginY = 48.0f;
					hf.backwardOnly = true;
					hf.demand = &demand; hf.products = &products;
					conn.OnFrame(hf);
					conn.ArmRenderContext(wf.gpu, wf.dispatch, f, &ve, 24.0, false, nullptr);
					Assert::IsTrue(conn.ApplyEntrancePicturePass(wf.gpu, wf.dispatch, f, outLast, s, 1.0, 1.0, 0, false, false, nullptr));
				}
				outMismatch = conn.StandIns().IsActive(StandInKind::FaceMaskSizeMismatch);
				const std::vector<double> outCodes = DownloadP010LumaCodes(wf.gpu, outLast.planes[0].texture, kFullW, kFullH);
				double sqSum = 0.0;
				int cnt = 0;
				for (int y = 80; y < 112; ++y)
				{
					for (int x = 80; x < 240; ++x)
					{
						const size_t i = static_cast<size_t>(y * kFullW + x);
						const double d = outCodes[i] - srcValCodes[i];
						sqSum += d * d;
						++cnt;
					}
				}
				outFaceRms = std::sqrt(sqSum / static_cast<double>(cnt));
				conn.Release(wf.gpu);
			};

			double rmsMasked = 999.0, rmsUnmasked = 0.0, rmsMismatch = 0.0;
			bool mmMasked = true, mmUnmasked = true, mmMismatch = false;
			runCase(true, kFullW, kFullH, rmsMasked, mmMasked);
			runCase(false, kFullW, kFullH, rmsUnmasked, mmUnmasked);
			runCase(true, 160, 160, rmsMismatch, mmMismatch);

			Assert::IsFalse(mmMasked, L"Aud12b: Matching full-raster FaceMask must NOT set FaceMaskSizeMismatch");
			Assert::IsTrue(rmsMasked <= 1.0, L"Aud12b: Cropped FaceMask must protect upper face band (faceDeltaRms <= 1.0 code)");
			Assert::IsTrue(rmsUnmasked > 4.0, L"Aud12b negative control: faceWanted = false must allow > 4.0 code repair in same band");
			Assert::IsTrue(mmMismatch, L"Aud12b negative control: wrong-grid FaceBytes(160, 160) must engage FaceMaskSizeMismatch");

			wf.AssertCleanLog();
		}

		// TEST-28 / GAP-09 (P1): Wave B Host PreviewCarrySlotHomography multi-hop (anchorAge >= 2) cropped/odd-rebased
		// 1.02x zoom composition vs broken-chain, block-translational-only, and scene-cut / skipped-seq contiguity controls (PROD-18).
		BEGIN_TEST_METHOD_ATTRIBUTE(WaveB_HostPreviewCarrySlotHomographyComposesMultiHopCroppedZoomAndGuardsGaps)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(WaveB_HostPreviewCarrySlotHomographyComposesMultiHopCroppedZoomAndGuardsGaps)
		{
			struct LocalWarpCtx
			{
				std::string capturedLog;
				pl_log log = nullptr;
				pl_d3d11 d3d11 = nullptr;
				pl_gpu gpu = nullptr;
				pl_dispatch dispatch = nullptr;

				LocalWarpCtx() = default;
				LocalWarpCtx(const LocalWarpCtx&) = delete;
				LocalWarpCtx& operator=(const LocalWarpCtx&) = delete;

				void Init()
				{
					pl_log_params lp = pl_log_default_params;
					lp.log_level = PL_LOG_WARN;
					lp.log_priv = &capturedLog;
					lp.log_cb = [](void* priv, enum pl_log_level level, const char* msg)
					{
						if (level > PL_LOG_WARN || priv == nullptr || msg == nullptr)
							return;
						if (std::strstr(msg, "Spent ") != nullptr && std::strstr(msg, "(slow!)") != nullptr)
							return;
						auto* out = static_cast<std::string*>(priv);
						if (out->size() < 2048u)
						{
							out->append(msg);
							out->push_back('\n');
						}
					};
					log = pl_log_create(PL_API_VER, &lp);
					if (log == nullptr) return;
					const pl_d3d11_params dp = ExtendedRangeGpuProbe::TestDeviceParams();
					d3d11 = ::vpv::tests::AttachSharedTestPlCacheOnCreate(pl_d3d11_create(log, &dp));
					if (d3d11 == nullptr) return;
					gpu = d3d11->gpu;
					if (gpu == nullptr) return;
					dispatch = pl_dispatch_create(log, gpu);
				}

				void AssertReady() const
				{
					Assert::IsNotNull(log); Assert::IsNotNull(d3d11); Assert::IsNotNull(gpu); Assert::IsNotNull(dispatch);
				}

				void AssertCleanLog() const
				{
					Assert::IsTrue(capturedLog.empty(), L"Unexpected PL_LOG_WARN/ERR during WaveB PreviewCarrySlotHomography test");
				}

				~LocalWarpCtx()
				{
					if (dispatch) pl_dispatch_destroy(&dispatch);
					if (d3d11) ::vpv::tests::DetachCacheAndDestroyD3d11(&d3d11);
					if (log) pl_log_destroy(&log);
				}
			};

			struct CamMemoDemand final : public TdHostTestSupport::RecordingDemand
			{
				std::shared_ptr<VpSkeleton::SkeletonMemo> memo;
				uint64_t cutSeq = 0;
				Vpv::Skeleton::FrameMemo MemoFor(const void* h, uint64_t s) override
				{
					++memoFor;
					Vpv::Skeleton::FrameMemo fm;
					fm.host = h;
					fm.memo = memo;
					fm.seq = s;
					return fm;
				}
				Vpv::Skeleton::SceneAnswer SceneOf(const void*, uint64_t seq) const override
				{
					Vpv::Skeleton::SceneAnswer sa{};
					if (cutSeq != 0u && seq == cutSeq)
					{
						sa.known = true;
						sa.cut = true;
					}
					return sa;
				}
			};

			LocalWarpCtx wf;
			wf.Init();
			wf.AssertReady();

			// Cropped & odd-height rebased raster (192x108 source rebased by 0.75 -> 144x81 odd height, cropped [0, 10, 144, 71]).
			constexpr int kSrcW = 192, kSrcH = 108;
			constexpr int kW = 144, kH = 81;
			constexpr int kCropY0 = 10, kCropY1 = 71;
			constexpr double kZoom = 1.02;
			const double cx = 0.5 * static_cast<double>(kW) - 0.5;
			const double cy = 0.5 * static_cast<double>(kCropY0 + kCropY1) - 0.5;

			auto evalScene = [&](double sx, double sy) -> double
			{
				const double dx = sx - cx;
				const double dy = sy - cy;
				return 512.0 + 44.0 * std::sin(0.32 * dx) * std::cos(0.32 * dy);
			};

			auto makeZoomFrame = [&](int hop, bool blur)
			{
				const double invScale = std::pow(1.0 / kZoom, static_cast<double>(hop));
				std::vector<double> img(static_cast<size_t>(kW * kH), 512.0);
				for (int y = 0; y < kH; ++y)
				{
					for (int x = 0; x < kW; ++x)
					{
						const double ux = cx + (static_cast<double>(x) - cx) * invScale;
						const double uy = cy + (static_cast<double>(y) - cy) * invScale;
						if (blur)
						{
							double sum = 0.0;
							for (int ky = -2; ky <= 2; ++ky)
								for (int kx = -2; kx <= 2; ++kx)
									sum += evalScene(ux + static_cast<double>(kx), uy + static_cast<double>(ky));
							img[static_cast<size_t>(y * kW + x)] = sum / 25.0;
						}
						else
						{
							img[static_cast<size_t>(y * kW + x)] = evalScene(ux, uy);
						}
					}
				}
				return img;
			};

			const std::vector<double> y1Sharp = makeZoomFrame(0, false);
			const std::vector<double> y2Blur = makeZoomFrame(1, true);
			const std::vector<double> y3Blur = makeZoomFrame(2, true);
			const std::vector<double> y3Gt = makeZoomFrame(2, false);

			auto toP010 = [](const std::vector<double>& c)
			{
				std::vector<uint16_t> u(c.size(), 0u);
				for (size_t i = 0; i < c.size(); ++i)
					u[i] = static_cast<uint16_t>(static_cast<uint32_t>((std::max)(64, (std::min)(940, static_cast<int>(std::lround(c[i]))))) << 6);
				return u;
			};

			TexOwner tY1(wf.gpu), tY2(wf.gpu), tY3(wf.gpu), tUv(wf.gpu);
			tY1.tex = CreateR16Plane(wf.gpu, kW, kH, toP010(y1Sharp));
			tY2.tex = CreateR16Plane(wf.gpu, kW, kH, toP010(y2Blur));
			tY3.tex = CreateR16Plane(wf.gpu, kW, kH, toP010(y3Blur));
			tUv.tex = CreateRg16Plane(wf.gpu, kW / 2, (kH + 1) / 2, 512u, 512u);

			const double zP10Scale = static_cast<double>(RegionEvidence::BlockSizeFor(kH)) / 16.0;
			const int zP10B = GrainSplit::Gpu::BlockFor(zP10Scale);
			const int zGsBW = (kW + zP10B - 1) / zP10B;
			const int zGsBH = (kH + zP10B - 1) / zP10B;
			auto makeCleanSplit = [&](const std::vector<double>& c)
			{
				std::vector<float> s(static_cast<size_t>(kW * kH * 4), 0.0f);
				for (size_t i = 0; i < static_cast<size_t>(kW * kH); ++i)
					s[i * 4u + 3u] = static_cast<float>((std::max)(64, (std::min)(940, static_cast<int>(std::lround(c[i])))));
				return s;
			};
			std::vector<float> zGsBlocks(static_cast<size_t>(zGsBW * zGsBH * 4), 0.0f);
			for (size_t i = 0; i < static_cast<size_t>(zGsBW * zGsBH); ++i)
				zGsBlocks[i * 4u + 0u] = 25.0f;
			TexOwner tZGs1(wf.gpu), tZGs2(wf.gpu), tZGs3(wf.gpu), tZGsBlocks(wf.gpu);
			tZGs1.tex = CreateRgba32Field(wf.gpu, kW, kH, makeCleanSplit(y1Sharp));
			tZGs2.tex = CreateRgba32Field(wf.gpu, kW, kH, makeCleanSplit(y2Blur));
			tZGs3.tex = CreateRgba32Field(wf.gpu, kW, kH, makeCleanSplit(y3Blur));
			tZGsBlocks.tex = CreateRgba32Field(wf.gpu, zGsBW, zGsBH, zGsBlocks);

			auto computeCropPsnr = [&](const std::vector<double>& outCodes, const std::vector<double>& gt) -> double
			{
				double mse = 0.0;
				int cnt = 0;
				for (int y = kCropY0 + 8; y < kCropY1 - 8; ++y)
				{
					for (int x = 12; x < kW - 12; ++x)
					{
						const size_t i = static_cast<size_t>(y * kW + x);
						const double e = outCodes[i] - gt[i];
						mse += e * e;
						++cnt;
					}
				}
				mse /= static_cast<double>((std::max)(1, cnt));
				return (mse <= 1e-9) ? 99.0 : (10.0 * std::log10((1023.0 * 1023.0) / mse));
			};

			auto runZoomSeq = [&](bool publishCam2, bool publishCam3, bool zeroBlockMvOnly, double& outPsnr3, bool& outChainMissing3)
			{
				const int hostKey = 401;
				CamMemoDemand demand;
				demand.memo = std::make_shared<VpSkeleton::SkeletonMemo>();
				demand.memo->SetHost(&hostKey);
				demand.memo->SetRenderThread(std::this_thread::get_id());

				VpSkeleton::OwnerFill p7Fill;
				p7Fill.frameScoped = false;
				p7Fill.fill = [&](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out)
				{
					if (zeroBlockMvOnly)
						return false;
					if (req.seq == 2u && !publishCam2)
						return false;
					if (req.seq == 3u && !publishCam3)
						return false;
					if (req.seq < 2u || req.seq > 6u)
						return false;
					CameraModel::CameraMotion cm{};
					cm.seq = req.seq;
					cm.pairFrom = req.seq - 1u;
					cm.pairTo = req.seq;
					cm.valid = true;
					cm.confidence = 0.95;
					cm.reason = CameraModel::Reason::Ok;
					cm.params.type = CameraModel::ModelType::Similarity;
					cm.params.h[0] = kZoom; cm.params.h[1] = 0.0;   cm.params.h[2] = 0.0;
					cm.params.h[3] = 0.0;   cm.params.h[4] = kZoom; cm.params.h[5] = 0.0;
					cm.params.h[6] = 0.0;   cm.params.h[7] = 0.0;   cm.params.h[8] = 1.0;
					cm.picture.left = 0;
					cm.picture.top = static_cast<int>(std::lround(static_cast<double>(kCropY0) / 0.75));
					cm.picture.right = kSrcW;
					cm.picture.bottom = static_cast<int>(std::lround(static_cast<double>(kCropY1) / 0.75));
					out.bytes.resize(CameraLink::RecordPodBytesOf(cm));
					const size_t n = CameraLink::EncodeRecordPod(cm, out.bytes.data(), out.bytes.size());
					out.bytes.resize(n);
					return n > 0u;
				};
				Assert::IsTrue(demand.memo->RegisterOwnerFill(
					VpSkeleton::kP7CameraFit, VpSkeleton::AcquireForm::Cpu,
					VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP7CameraFit), std::move(p7Fill))
					== VpSkeleton::SkeletonMemo::Registration::Registered);

				VpSkeleton::OwnerFill p10ZoomFill;
				p10ZoomFill.frameScoped = true;
				p10ZoomFill.view = true;
				p10ZoomFill.variantAxes = GrainSplit::Gpu::VariantOwner::ServedAxes();
				p10ZoomFill.fill = [&](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out)
				{
					auto gf = std::make_shared<GrainSplit::Gpu::Frame>();
					gf->split = (req.seq == 1u) ? tZGs1.tex : ((req.seq == 2u) ? tZGs2.tex : tZGs3.tex);
					gf->blocks = tZGsBlocks.tex;
					gf->w = kW; gf->h = kH; gf->bw = zGsBW; gf->bh = zGsBH; gf->B = zP10B;
					gf->scale = zP10Scale;
					gf->codeUnit = 64.0 / 65535.0;
					gf->component = 0;
					gf->active = { 0, kCropY0, kW, kCropY1 };
					gf->storage = GrainSplit::Storage::Full;
					gf->seq = req.seq;
					gf->version = GrainSplit::kUnitVersion;
					out.gpu.resource = gf.get();
					out.gpu.keepAlive = gf;
					return true;
				};
				Assert::IsTrue(demand.memo->RegisterOwnerFill(
					VpSkeleton::kP10GrainSplit, VpSkeleton::AcquireForm::Gpu,
					VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP10GrainSplit), std::move(p10ZoomFill))
					== VpSkeleton::SkeletonMemo::Registration::Registered);

				TexOwner vfTex(wf.gpu);
				FakeVectorEngine ve;
				{
					const int srcCw = (kSrcW + 15) / 16;
					const int srcCh = (kSrcH + 15) / 16;
					const double srcPicTop = static_cast<double>(std::lround(static_cast<double>(kCropY0) / 0.75));
					const double srcPicBot = static_cast<double>(std::lround(static_cast<double>(kCropY1) / 0.75));
					const double srcCx = 0.5 * static_cast<double>(kSrcW) - 0.5;
					const double srcCy = 0.5 * (srcPicTop + srcPicBot) - 0.5;
					const double bwdScale = (1.0 / kZoom) - 1.0;
					std::vector<float> vfBuf(static_cast<size_t>(srcCw * srcCh * 4), 0.0f);
					for (int by = 0; by < srcCh; ++by)
					{
						for (int bx = 0; bx < srcCw; ++bx)
						{
							const size_t base = static_cast<size_t>((by * srcCw + bx) * 4);
							if (!zeroBlockMvOnly)
							{
								const double px = (static_cast<double>(bx) + 0.5) * 16.0 - 0.5;
								const double py = (static_cast<double>(by) + 0.5) * 16.0 - 0.5;
								vfBuf[base + 0u] = static_cast<float>((px - srcCx) * bwdScale);
								vfBuf[base + 1u] = static_cast<float>((py - srcCy) * bwdScale);
							}
							vfBuf[base + 2u] = 0.95f;
							vfBuf[base + 3u] = 8.0f;
						}
					}
					vfTex.tex = CreateRgba32Field(wf.gpu, srcCw, srcCh, vfBuf);
					for (uint64_t s = 2u; s <= 6u; ++s)
					{
						VpMotion::VerifiedField vf{};
						vf.seq = s; vf.pairFrom = s - 1u; vf.pairTo = s;
						vf.bwd = vfTex.tex; vf.gridW = srcCw; vf.gridH = srcCh; vf.blockSize = 16; vf.scaleToSourcePx = 1.0f;
						ve.fields[s] = vf;
					}
					ve.latestSeq = 6u;
				}

				TdHostTestSupport::RecordingProducts products;
				for (uint64_t s = 1u; s <= 6u; ++s)
				{
					const bool isPeak = (s == 1u);
					products.p15[s] = TdHostTestSupport::P15Record(s, isPeak ? QualityPattern::FrameRole::Peak : QualityPattern::FrameRole::NonReference, true);
					products.p15[s].SetBitDepthForensics(isPeak ? 1.0f : 26.0f, 0u);
					products.p16[s] = TdHostTestSupport::P16Entry(s, isPeak ? 1.0 : 8.0, 8.0, 0x9100u + static_cast<uint32_t>(s));
				}

				VpvRenderer::Fields settings;
				settings.temporalDetail = "on";
				settings.tdGamesMode = true;
				settings.tdAnchoredCarry = "on";
				TdHostConnection conn;
				ScopedGpuRelease<TdHostConnection> connGuard{ &conn, wf.gpu };

				const pl_tex ySeq[3] = { tY1.tex, tY2.tex, tY3.tex };
				pl_frame out3{};
				for (uint64_t s = 1u; s <= 3u; ++s)
				{
					pl_frame f = MakeP010Frame(ySeq[s - 1u], tUv.tex, kW, kH);
					f.crop = { 0.0f, static_cast<float>(kCropY0), static_cast<float>(kW), static_cast<float>(kCropY1) };
					TdHostConnection::Frame hf{};
					hf.settings = &settings; hf.host = &hostKey; hf.seq = s;
					hf.width = kW; hf.height = kCropY1 - kCropY0;
					hf.sourceWidth = kSrcW; hf.sourceHeight = kSrcH;
					hf.cropOriginX = 0.0f; hf.cropOriginY = static_cast<float>(kCropY0);
					hf.rebaseFactorX = 0.75; hf.rebaseFactorY = 0.75;
					hf.rebaseActive = true; hf.rebaseScaled = true;
					hf.backwardOnly = true;
					hf.demand = &demand; hf.products = &products;
					conn.OnFrame(hf);
					conn.ArmRenderContext(wf.gpu, wf.dispatch, f, &ve, 24.0, false, nullptr, true);
					Assert::IsTrue(conn.ApplyEntrancePicturePass(wf.gpu, wf.dispatch, f, out3, s, 0.75, 0.75, 0, false, false, nullptr));
				}
				outChainMissing3 = conn.StandIns().IsActive(StandInKind::AnchorHomographyChainAbsent);
				const std::vector<double> codes3 = DownloadP010LumaCodes(wf.gpu, out3.planes[0].texture, kW, kH);
				outPsnr3 = computeCropPsnr(codes3, y3Gt);

				// Negative control (c) on the composed stream: scene cut at seq=4 and skipped seq 4 -> 6 (PROD-18).
				if (publishCam2 && publishCam3 && !zeroBlockMvOnly)
				{
					demand.cutSeq = 4u;
					pl_frame f4 = MakeP010Frame(tY3.tex, tUv.tex, kW, kH);
					f4.crop = { 0.0f, static_cast<float>(kCropY0), static_cast<float>(kW), static_cast<float>(kCropY1) };
					TdHostConnection::Frame hf4{};
					hf4.settings = &settings; hf4.host = &hostKey; hf4.seq = 4u;
					hf4.width = kW; hf4.height = kCropY1 - kCropY0;
					hf4.sourceWidth = kSrcW; hf4.sourceHeight = kSrcH;
					hf4.cropOriginX = 0.0f; hf4.cropOriginY = static_cast<float>(kCropY0);
					hf4.rebaseFactorX = 0.75; hf4.rebaseFactorY = 0.75;
					hf4.rebaseActive = true; hf4.rebaseScaled = true;
					hf4.backwardOnly = true; hf4.sceneCut = true;
					hf4.demand = &demand; hf4.products = &products;
					conn.OnFrame(hf4);
					conn.ArmRenderContext(wf.gpu, wf.dispatch, f4, &ve, 24.0, false, nullptr, true);
					pl_frame out4{};
					Assert::IsTrue(conn.ApplyEntrancePicturePass(wf.gpu, wf.dispatch, f4, out4, 4u, 0.75, 0.75, 0, false, false, nullptr));
					Assert::IsFalse(conn.StandIns().IsActive(StandInKind::AnchorHomographyChainAbsent),
						L"PROD-18: cut = true must NOT falsely engage AnchorHomographyChainAbsent");

					// Skipped sequence gap: seq=4 -> seq=6 (missing seq=5).
					demand.cutSeq = 0u;
					TdHostConnection::Frame hf6 = hf4;
					hf6.seq = 6u; hf6.sceneCut = false;
					conn.OnFrame(hf6);
					conn.ArmRenderContext(wf.gpu, wf.dispatch, f4, &ve, 24.0, false, nullptr, true);
					pl_frame out6{};
					Assert::IsTrue(conn.ApplyEntrancePicturePass(wf.gpu, wf.dispatch, f4, out6, 6u, 0.75, 0.75, 0, false, false, nullptr));
					Assert::IsFalse(conn.StandIns().IsActive(StandInKind::AnchorHomographyChainAbsent),
						L"PROD-18: skipped sequence gap (4 -> 6) must guard contiguity cleanly without false chain-absent");
				}
				conn.Release(wf.gpu);
			};

			double psnrComposed = 0.0, psnrMissingCam2 = 0.0, psnrTransOnly = 0.0;
			bool missingComposed = true, missingCam2 = false, missingTrans = false;
			runZoomSeq(true, true, false, psnrComposed, missingComposed);
			runZoomSeq(false, true, false, psnrMissingCam2, missingCam2);
			runZoomSeq(false, false, true, psnrTransOnly, missingTrans);

			Assert::IsFalse(missingComposed, L"WaveB: Composed multi-hop zoom must NOT engage AnchorHomographyChainAbsent");
			Assert::IsTrue(missingCam2, L"WaveB negative control (a): Missing camera[2] link must engage AnchorHomographyChainAbsent");
			Assert::IsTrue(psnrComposed > psnrMissingCam2, L"WaveB: Composed multi-hop zoom PSNR must beat missing-camera[2] control");
			Assert::IsTrue(psnrComposed > psnrTransOnly, L"WaveB: Composed multi-hop zoom PSNR must beat block-translational-only control");

			wf.AssertCleanLog();
		}
	};
}
}
