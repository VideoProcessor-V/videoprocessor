#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <VP-V/core/Products.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/core/SourceRingFeed.h>
#include <VP-V/modules/input/capture/SourcePlanes.h>
#include <VP-V/modules/input/capture/SourceRing.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectGpu.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectHostConnection.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectResidualRef.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectTrajectory.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraRecordPool.h>
#include <VP-V/modules/repair/grain_split/P10gCpu.h>
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>

#include <d3d11.h>
#include <wrl/client.h>

#pragma comment(lib, "d3d11.lib")

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;
using Microsoft::WRL::ComPtr;

namespace VideoProcessorTest
{
	namespace
	{
		using namespace FastObjects;

		bool CreateWarpDevice(ComPtr<ID3D11Device>& dev, ComPtr<ID3D11DeviceContext>& ctx)
		{
			const D3D_FEATURE_LEVEL levels[2] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
			D3D_FEATURE_LEVEL got = D3D_FEATURE_LEVEL_11_0;
			std::string devName;
			const HRESULT hr = ExtendedRangeGpuProbe::CreateTestD3d11Device(
				0, levels, 2, &dev, &got, &ctx, &devName);
			return SUCCEEDED(hr) && dev && ctx;
		}

		void WaitForGpuIdle(ID3D11Device* dev, ID3D11DeviceContext* ctx)
		{
			D3D11_QUERY_DESC qd = {};
			qd.Query = D3D11_QUERY_EVENT;
			ComPtr<ID3D11Query> q;
			if (FAILED(dev->CreateQuery(&qd, &q)) || !q)
				return;
			ctx->End(q.Get());
			ctx->Flush();
			BOOL done = FALSE;
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
			for (;;)
			{
				const HRESULT hr = ctx->GetData(q.Get(), &done, sizeof(done), 0);
				if (hr == S_OK)
					break;
				Assert::IsTrue(hr == S_FALSE && std::chrono::steady_clock::now() < deadline,
					L"WaitForGpuIdle D3D11 event query failed or timed out");
				std::this_thread::yield();
			}
		}

		uint16_t NormToU16(double v)
		{
			const double c = (std::min)(1.0, (std::max)(0.0, v));
			return static_cast<uint16_t>(std::lround(c * 65535.0));
		}

		struct ChromaFrameRig
		{
			int p1W = 0;
			int p1H = 0;
			std::vector<uint16_t> p1U16;
			std::vector<uint8_t> p7Pod;
			std::vector<uint8_t> p10gBytes;
			Vpv::Skeleton::SceneFacts sf;
			ComPtr<ID3D11Texture2D> uvTex;
			ComPtr<ID3D11ShaderResourceView> uvSrv;
		};

		class GroupAMockDemand final : public Vpv::Skeleton::IExternalDemand
		{
		public:
			explicit GroupAMockDemand(bool registerChromaP13)
				: memo_(std::make_shared<VpSkeleton::SkeletonMemo>())
			{
				memo_->SetRenderThread(std::this_thread::get_id());
				VpSkeleton::LaneSlotSource src;
				src.token = this;
				src.read = [this](VpSkeleton::ProductId id, uint64_t seq, VpSkeleton::AcquireForm form,
					VpSkeleton::LaneSlotSource::Read* out) -> VpSkeleton::LaneSlotSource::State
				{
					if (form != VpSkeleton::AcquireForm::Cpu || seq == 0u || seq > highestSealed_)
						return VpSkeleton::LaneSlotSource::State::Absent;
					const auto it = frames_.find(seq);
					if (it == frames_.end())
						return VpSkeleton::LaneSlotSource::State::Absent;
					const ChromaFrameRig& fd = it->second;
					if (id == VpSkeleton::kP1HalfLuma && !fd.p1U16.empty())
					{
						out->cpu = reinterpret_cast<const uint8_t*>(fd.p1U16.data());
						out->cpuBytes = fd.p1U16.size() * sizeof(uint16_t);
						out->gpu.width = static_cast<uint32_t>(fd.p1W);
						out->gpu.height = static_cast<uint32_t>(fd.p1H);
						return VpSkeleton::LaneSlotSource::State::Present;
					}
					if (id == VpSkeleton::kP7CameraFit && !fd.p7Pod.empty())
					{
						out->cpu = fd.p7Pod.data();
						out->cpuBytes = fd.p7Pod.size();
						return VpSkeleton::LaneSlotSource::State::Present;
					}
					if (id == VpSkeleton::kP10gGrainLevel && !fd.p10gBytes.empty())
					{
						out->cpu = fd.p10gBytes.data();
						out->cpuBytes = fd.p10gBytes.size();
						return VpSkeleton::LaneSlotSource::State::Present;
					}
					return VpSkeleton::LaneSlotSource::State::Absent;
				};
				memo_->BindLane(std::move(src), {});

				if (registerChromaP13)
				{
					VpSkeleton::OwnerFill fill;
					fill.variantAxes = Vpv::Capture::SourcePlanes::kAxes;
					fill.renderThreadOnly = true;
					fill.view = true;
					fill.fill = [this](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&,
						VpSkeleton::OwnerFillOutput& out) -> bool
					{
						if (req.variant.plane != 2u)
						{
							out.declineReason = "p13 test: only plane 2 wired";
							return false;
						}
						const auto it = frames_.find(req.seq);
						if (it == frames_.end() || !it->second.uvSrv)
						{
							out.declineReason = "p13 test: plane absent";
							return false;
						}
						out.scope = VpSkeleton::OwnerFillOutput::Scope::Window;
						out.gpu.view = it->second.uvSrv.Get();
						out.gpu.width = static_cast<uint32_t>(it->second.p1W);
						out.gpu.height = static_cast<uint32_t>(it->second.p1H);
						return true;
					};
					memo_->RegisterOwnerFill(VpSkeleton::kP13SourceRing, VpSkeleton::AcquireForm::Gpu,
						Vpv::Capture::SourcePlanes::kUnit, std::move(fill));
				}
			}

			~GroupAMockDemand() { memo_->UnbindLane(this); }

			void SetFrame(uint64_t seq, ChromaFrameRig f) { frames_[seq] = std::move(f); }
			void SetWindowAndSeal(uint64_t curSeq, uint16_t ahead, uint64_t maxSeq)
			{
				highestSealed_ = (std::min)(maxSeq, curSeq + ahead);
				VpSkeleton::QueueWindow w;
				w.current = curSeq;
				w.back = 3u;
				w.ahead = ahead;
				w.aheadCompute = ahead;
				w.aheadBinding = ahead > 0u ? VpSkeleton::AheadBinding::Consumer : VpSkeleton::AheadBinding::Queue;
				board_.Publish(w);
				memo_->SetWindow(w);
			}

			void SetExternalDemand(const void*, const void*, const std::vector<VpSkeleton::ConsumerDecl>& c,
				const std::vector<VpSkeleton::ProductId>&) override
			{
				lastConsumers = c;
			}
			void ClearExternalDemand(const void*, const void*) override { ++clearCalls; }
			void SetRaisingExternalDemand(const void* h, const void* o, const std::vector<VpSkeleton::ConsumerDecl>& c,
				const std::vector<VpSkeleton::ProductId>& p, const std::string&) override
			{
				SetExternalDemand(h, o, c, p);
			}
			void SetRaisingExternalDemandWithAhead(const void* h, const void* o, const std::vector<VpSkeleton::ConsumerDecl>& c,
				const std::vector<VpSkeleton::ProductId>& p, const std::string& r, uint16_t, const char*) override
			{
				SetRaisingExternalDemand(h, o, c, p, r);
			}
			const VpSkeleton::QueueWindowBoard* WindowBoardOf(const void*) const override { return &board_; }

			Vpv::Skeleton::FrameMemo MemoFor(const void* host, uint64_t seq) override
			{
				Vpv::Skeleton::FrameMemo fm;
				if (seq == 0u || seq > highestSealed_ || frames_.find(seq) == frames_.end())
					return fm;
				fm.memo = memo_;
				fm.host = host;
				fm.seq = seq;
				if (seq + 1u <= highestSealed_ && frames_.find(seq + 1u) != frames_.end())
				{
					fm.haveNext = true;
					fm.nextSeq = seq + 1u;
				}
				return fm;
			}

			bool SceneFactsOf(const void*, uint64_t seq, Vpv::Skeleton::SceneFacts& out) const override
			{
				const auto it = frames_.find(seq);
				if (it == frames_.end() || seq > highestSealed_)
					return false;
				out = it->second.sf;
				return out.valid;
			}

			bool Declares(VpSkeleton::ProductId p) const
			{
				for (const VpSkeleton::ConsumerDecl& d : lastConsumers)
					for (uint8_t i = 0; i < d.count; ++i)
						if (d.consumes[i].product == p)
							return true;
				return false;
			}

			std::vector<VpSkeleton::ConsumerDecl> lastConsumers;
			int clearCalls = 0;

		private:
			std::shared_ptr<VpSkeleton::SkeletonMemo> memo_;
			VpSkeleton::QueueWindowBoard board_;
			std::unordered_map<uint64_t, ChromaFrameRig> frames_;
			uint64_t highestSealed_ = 0u;
		};

		ChromaFrameRig MakeIsoluminantFrame(ID3D11Device* dev, uint64_t seq, int srcW, int srcH, double dtSec,
			bool drawIsoBall, double ballX, double ballY, double radSrc, bool drawLumaBall)
		{
			ChromaFrameRig fd;
			fd.p1W = srcW / 2;
			fd.p1H = srcH / 2;
			const size_t nPix = static_cast<size_t>(fd.p1W) * static_cast<size_t>(fd.p1H);
			fd.p1U16.assign(nPix, NormToU16(0.42));
			std::vector<uint16_t> uvPacked(nPix * 2u, 32768u);

			for (int y = 0; y < fd.p1H; ++y)
			{
				const double sy = (static_cast<double>(y) + 0.5) * 2.0;
				for (int x = 0; x < fd.p1W; ++x)
				{
					const double sx = (static_cast<double>(x) + 0.5) * 2.0;
					const double r = std::hypot(sx - ballX, sy - ballY);
					if (r <= radSrc)
					{
						if (drawLumaBall)
							fd.p1U16[static_cast<size_t>(y) * fd.p1W + x] = NormToU16(0.92);
						if (drawIsoBall)
						{
							uvPacked[2u * (static_cast<size_t>(y) * fd.p1W + x)] = NormToU16(0.5 + 0.28);
							uvPacked[2u * (static_cast<size_t>(y) * fd.p1W + x) + 1u] = NormToU16(0.5 - 0.24);
						}
					}
				}
			}

			D3D11_TEXTURE2D_DESC td = {};
			td.Width = static_cast<UINT>(fd.p1W);
			td.Height = static_cast<UINT>(fd.p1H);
			td.MipLevels = 1;
			td.ArraySize = 1;
			td.Format = DXGI_FORMAT_R16G16_UNORM;
			td.SampleDesc.Count = 1;
			td.Usage = D3D11_USAGE_DEFAULT;
			td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			D3D11_SUBRESOURCE_DATA init = {};
			init.pSysMem = uvPacked.data();
			init.SysMemPitch = static_cast<UINT>(fd.p1W * 2 * sizeof(uint16_t));
			Assert::IsTrue(SUCCEEDED(dev->CreateTexture2D(&td, &init, &fd.uvTex)));
			Assert::IsTrue(SUCCEEDED(dev->CreateShaderResourceView(fd.uvTex.Get(), nullptr, &fd.uvSrv)));

			fd.sf.valid = true;
			fd.sf.rectFound = true;
			fd.sf.rectX1 = static_cast<uint32_t>(fd.p1W);
			fd.sf.rectY1 = static_cast<uint32_t>(fd.p1H);

			const int gw = (srcW + 15) / 16;
			const int gh = (srcH + 15) / 16;
			const size_t nb = static_cast<size_t>(gw) * static_cast<size_t>(gh);
			auto blk = std::make_shared<CameraModel::BlockData>();
			blk->gridW = gw;
			blk->gridH = gh;
			blk->blockSize = 16.0;
			blk->label.assign(nb, static_cast<uint8_t>(CameraModel::Label::Camera));
			blk->resX.assign(nb, 0.0f);
			blk->resY.assign(nb, 0.0f);
			blk->modelX.assign(nb, 0.0f);
			blk->modelY.assign(nb, 0.0f);
			blk->objectId.assign(nb, 0u);
			blk->excluded.assign(nb, 0u);
			blk->absThresholdPx = 0.75f;
			blk->relThreshold = 0.15f;

			CameraModel::CameraMotion cm;
			cm.pairFrom = (seq > 1u) ? (seq - 1u) : 0u;
			cm.pairTo = seq;
			cm.valid = (seq > 1u);
			cm.confidence = 0.95;
			cm.reason = CameraModel::Reason::Ok;
			cm.params = IdentityHomography();
			cm.absThresholdPx = 0.75;
			cm.pairSeconds = dtSec;
			cm.picture = { 0, 0, srcW, srcH };
			cm.blocks = blk;

			fd.p7Pod.resize(CameraLink::RecordPodBytesFor(gw, gh, CameraLink::kBlockArrayAll, 0u));
			fd.p7Pod.resize(CameraLink::EncodeRecordPod(cm, fd.p7Pod.data(), fd.p7Pod.size()));

			const float nbCodesSq = static_cast<float>((0.006 * 1023.0) * (0.006 * 1023.0));
			std::vector<GrainSplit::LevelCpu::BlockLevel> levels(nb);
			for (size_t i = 0; i < nb; ++i)
			{
				levels[i].nb = nbCodesSq;
				levels[i].gate = 1.0f;
			}
			fd.p10gBytes = GrainSplit::LevelCpu::Pack(levels);
			return fd;
		}
	}

	TEST_CLASS(GroupAFastObjectAuditFixTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(M3_01_HostDemandAndP13ChromaSrvDetectsIsoluminantBallOnWarp)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M3_01_HostDemandAndP13ChromaSrvDetectsIsoluminantBallOnWarp)
		{
			ComPtr<ID3D11Device> dev;
			ComPtr<ID3D11DeviceContext> ctx;
			Assert::IsTrue(CreateWarpDevice(dev, ctx));

			const int srcW = 320, srcH = 192;
			const double dt = 1.0 / 60.0;
			int hostKey = 0;
			auto ring = std::make_shared<Vpv::Capture::SourceRing>();
			ring->SetWanted(true);
			Assert::IsTrue(VpSkeleton::SourceRingFeeds::Register(&hostKey, ring));
			struct RingGuard { const void* h; ~RingGuard() { VpSkeleton::SourceRingFeeds::Unregister(h); } } guard{ &hostKey };
			Assert::IsFalse(ring->ChromaAheadWanted());

			auto runStream = [&](bool wireP13Chroma, uint64_t& outForcedLuma, int& outTrackedFrames, std::string& outStatus)
			{
				GroupAMockDemand demand(wireP13Chroma);
				for (uint64_t s = 1; s <= 9; ++s)
				{
					const double bx = 60.0 + 8.0 * static_cast<double>(s - 1);
					const double by = 96.0;
					demand.SetFrame(s, MakeIsoluminantFrame(dev.Get(), s, srcW, srcH, dt, true, bx, by, 2.6, false));
				}
				VpvRenderer::Fields settings;
				settings.fastObjects = true;
				FastObjectHostConnection conn;
				outTrackedFrames = 0;
				for (uint64_t s = 1; s <= 9; ++s)
				{
					demand.SetWindowAndSeal(s, 3u, 9u);
					FastObjectHostConnection::Frame f;
					f.settings = &settings;
					f.host = &hostKey;
					f.seq = s;
					f.nextSeq = (s < 9u) ? (s + 1u) : 0u;
					f.sourceWidth = srcW;
					f.sourceHeight = srcH;
					f.sourceBits = 10;
					f.timestampSec = static_cast<double>(s) * dt;
					f.dtFromPrevSec = dt;
					f.resyncGeneration = 1u;
					f.device = dev.Get();
					f.context = ctx.Get();
					f.demand = &demand;
					conn.OnFrame(f);
					WaitForGpuIdle(dev.Get(), ctx.Get());
					conn.DrainReadyForFrame(&settings, dev.Get());
					conn.FlushWorker();
					conn.DrainReadyForFrame(&settings, dev.Get());
					if (s == 1u)
					{
						Assert::IsTrue(demand.Declares(VpSkeleton::kP13SourceRing), L"EnsureDemand must declare kP13SourceRing");
						Assert::IsTrue(ring->ChromaAheadWanted(), L"EnsureDemand must enable SourceRing::ChromaAheadWanted");
					}
					FastObjectTrackSet ts;
					if (conn.TrackSetForFrame(s, ts) && ts.count > 0u)
						++outTrackedFrames;
				}
				outForcedLuma = conn.ChromaHostLumaOnlyForced();
				outStatus = conn.StatusShown();
				conn.Release();
				Assert::IsFalse(ring->ChromaAheadWanted(), L"Release must withdraw ChromaAheadWanted");
				Assert::AreEqual(size_t(0), conn.AllocatedVramBytes());
			};

			uint64_t forcedWithChroma = 99u, forcedNoChroma = 0u;
			int trackedWithChroma = 0, trackedNoChroma = 0;
			std::string statusWithChroma, statusNoChroma;
			runStream(true, forcedWithChroma, trackedWithChroma, statusWithChroma);
			ring->SetChromaAheadWanted(false);
			runStream(false, forcedNoChroma, trackedNoChroma, statusNoChroma);

			Assert::AreEqual(uint64_t(0), forcedWithChroma, L"P13 plane-2 SRVs must bind with forceLumaOnly=false");
			Assert::IsTrue(statusWithChroma.find("luma-only host residual") == std::string::npos);
			Assert::IsTrue(trackedWithChroma >= 3, L"Isoluminant ball must be tracked end-to-end when P13 plane-2 chroma is wired");
			Assert::IsTrue(forcedNoChroma > 0u, L"Negative control: missing P13 plane-2 must visibly force luma-only");
			Assert::IsTrue(statusNoChroma.find("luma-only host residual") != std::string::npos);
			Assert::AreEqual(0, trackedNoChroma, L"Negative control: pure isoluminant ball is invisible without chroma");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(M3_02_GpuDirectionalStreakCapsuleDebiasAndNearObjectContactParity)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M3_02_GpuDirectionalStreakCapsuleDebiasAndNearObjectContactParity)
		{
			ComPtr<ID3D11Device> dev;
			ComPtr<ID3D11DeviceContext> ctx;
			Assert::IsTrue(CreateWarpDevice(dev, ctx));

			Config cfg;
			Assert::IsTrue(cfg.enableDirectionalStreakFilter, L"enableDirectionalStreakFilter must default to true");
			cfg.enabled = true;

			const int hw = 192, hh = 360;
			const size_t n = static_cast<size_t>(hw * hh);
			const float grainSig = 0.01f;
			const float diffSig = static_cast<float>(kSqrt2 * grainSig);
			std::vector<float> prev(n, 0.35f), cur(n, 0.35f), next(n, 0.35f);

			for (int s = 0; s < 8; ++s)
				cur[static_cast<size_t>((16 + s) * hw + (16 + s))] += 2.6f * diffSig;
			for (int x = 40; x < 48; ++x)
			{
				cur[static_cast<size_t>(16 * hw + x)] += 2.8f * diffSig;
				cur[static_cast<size_t>(17 * hw + x)] -= 2.8f * diffSig;
			}
			for (int dy = -2; dy <= 2; ++dy)
			{
				const float profile = std::sqrt((std::max)(0.0f, 1.0f - (static_cast<float>(dy * dy) / 6.25f)));
				for (int dx = 0; dx < 12; ++dx)
				{
					const float snr = 5.4f * profile;
					if (snr >= 1.2f)
						cur[static_cast<size_t>((44 + dy) * hw + (56 + dx))] += snr * diffSig;
				}
			}

			const int gw = (hw * 2 + 15) / 16;
			const int gh = (hh * 2 + 15) / 16;
			std::vector<uint8_t> labels(static_cast<size_t>(gw * gh), static_cast<uint8_t>(CameraModel::Label::Camera));
			labels[static_cast<size_t>(5 * gw + 6)] = static_cast<uint8_t>(CameraModel::Label::Object);

			ResidualInput rin;
			rin.lumaPrev = prev.data(); rin.lumaCur = cur.data(); rin.lumaNext = next.data();
			rin.width = hw; rin.height = hh; rin.sourceScale = 2.0f;
			rin.camPrevToCur = IdentityHomography(); rin.camCurToNext = IdentityHomography();
			rin.camPrevUsable = true; rin.camNextUsable = true;
			rin.uniformGrainSigma = grainSig;
			rin.blockLabels = labels.data();
			rin.guardGridW = gw; rin.guardGridH = gh; rin.guardBlockSrcPx = 16.0;

			ResidualWorkspace cpuWs, gpuWs;
			ResidualOutput cpuOut, gpuOut;
			Assert::IsTrue(DetectFastObjectBlobs(cfg, rin, cpuWs, cpuOut));

			FastObjectGpu gpu;
			FastObjectGpuUploader uploader;
			Assert::IsTrue(gpu.Init(dev.Get()));
			Assert::IsTrue(uploader.Init(dev.Get()));
			GpuResidualInput gin;
			Assert::IsTrue(uploader.Upload(ctx.Get(), cfg, rin, gin));
			GpuReadbackResult rb;
			Assert::IsTrue(gpu.RunSync(ctx.Get(), cfg, gin, rb, 1u));
			rin.prebuiltGuardGrid = uploader.LastGuardGrid();
			Assert::IsTrue(ExtractBlobsFromGpuCells(cfg, rin, rb, gpuWs, gpuOut));

			Assert::AreEqual(2u, cpuOut.blobCount);
			wchar_t diagBuf[256];
			swprintf_s(diagBuf, L"GPU Stage A must match CPU blob count (rbCells=%u gpuDir=%u cpuDir=%u gpuBlobs=%u firstCx=%.1f)",
				rb.cellCount, gpuOut.dirStreakTriggeredCells, cpuOut.dirStreakTriggeredCells, gpuOut.blobCount,
				gpuOut.blobCount > 0u ? gpuOut.blobs[0].cx : -1.0f);
			Assert::AreEqual(cpuOut.blobCount, gpuOut.blobCount, diagBuf);
			Assert::IsTrue(gpuOut.dirStreakTriggeredCells >= 2u, L"GPU must trigger 10-chord directional streak cells");
			Assert::AreEqual(cpuOut.dirStreakTriggeredCells, gpuOut.dirStreakTriggeredCells);

			int cpuCap = (cpuOut.blobs[0].cx > 90.0f) ? 0 : 1;
			int gpuCap = (gpuOut.blobs[0].cx > 90.0f) ? 0 : 1;
			Assert::IsFalse(gpuOut.blobs[gpuCap].nearLargeObject, L"1-block thin racquet is not a large player mask");
			Assert::IsTrue(gpuOut.blobs[gpuCap].nearObjectContact, L"GPU must propagate kNearObjContact matching CPU ref");
			Assert::AreEqual(cpuOut.blobs[cpuCap].nearObjectContact, gpuOut.blobs[gpuCap].nearObjectContact);
			Assert::IsTrue(std::fabs(gpuOut.blobs[gpuCap].radiusPx - cpuOut.blobs[cpuCap].radiusPx) < 0.05f,
				L"CapsuleTruncationMoments radius debiasing must match CPU ref");
			Assert::IsTrue(std::fabs(gpuOut.blobs[gpuCap].flux - cpuOut.blobs[cpuCap].flux) < 0.02f * std::fabs(cpuOut.blobs[cpuCap].flux),
				L"CapsuleTruncationMoments flux restoration must match CPU ref");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(M3_05_06_WhipPanGalileanBounceRayIntersectionRecoversExactImpact)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M3_05_06_WhipPanGalileanBounceRayIntersectionRecoversExactImpact)
		{
			Config cfg;
			cfg.enabled = true;
			const double dt = 1.0 / 60.0;
			const CameraModel::Rect pic{ 0, 0, 1280, 720 };

			const double camVxSec = -30.0 / dt;
			const double sensorAng = std::atan2(-32.0, -30.0);
			const double ex = std::cos(sensorAng), ey = std::sin(sensorAng);

			WindowSample win[4] = {};
			const double preY[3] = { 180.0, 220.0, 260.0 };
			for (int i = 0; i < 3; ++i)
			{
				win[i].tauSec = static_cast<double>(i - 3) * dt;
				win[i].dtStepSec = dt;
				win[i].x = 500.0;
				win[i].y = preY[i];
				win[i].covXX = 0.25; win[i].covYY = 0.25;
				win[i].radiusPx = 4.0;
				win[i].streakLenPx = 25.0;
				win[i].streakDirX = std::cos(std::atan2(40.0, -30.0));
				win[i].streakDirY = std::sin(std::atan2(40.0, -30.0));
				win[i].intSnr = 14.0;
				win[i].camVxSec = camVxSec;
				win[i].hasCamFlow = true;
			}
			win[3].tauSec = 0.0;
			win[3].dtStepSec = dt;
			win[3].x = 500.0;
			win[3].y = 264.0; // preY(-0.5*dt) = 280.0, then 280 + (-32) * 0.5 = 264.0
			win[3].covXX = 0.25; win[3].covYY = 0.25;
			win[3].radiusPx = 4.0;
			win[3].streakLenPx = 22.0;
			win[3].streakDirX = ex;
			win[3].streakDirY = ey;
			win[3].intSnr = 14.0;
			win[3].camVxSec = camVxSec;
			win[3].hasCamFlow = true;

			const TrajectoryClassification cls = ClassifyTrajectoryWindow(cfg, win, 4, dt, pic);
			Assert::IsTrue(cls.type == TrajectoryType::Impulse && cls.hasImpulse, L"M3-05: Whip-pan bounce must classify as Impulse");
			Assert::IsTrue(std::fabs(cls.impulseTauSec - (-0.5 * dt)) < 1e-3 * dt, L"M3-05: Galilean ray solve must recover xi = 0.5 exactly");
			Assert::IsTrue(std::fabs(cls.vPlusY - (-32.0 / dt)) < 1.0, L"M3-05: Post-bounce world vertical speed must be -32 px/f");

			WindowSample noCam[4] = { win[0], win[1], win[2], win[3] };
			for (int i = 0; i < 4; ++i) noCam[i].hasCamFlow = false;
			const TrajectoryClassification clsBad = ClassifyTrajectoryWindow(cfg, noCam, 4, dt, pic);
			Assert::IsTrue(!clsBad.hasImpulse || std::fabs(clsBad.impulseTauSec - (-0.5 * dt)) > 0.25 * dt);

			TrajectoryTracker trk;
			const double worldY[6] = { 140.0, 180.0, 220.0, 260.0, 264.0, 232.0 };
			uint32_t lockedId = 0u;
			for (int f = 0; f < 6; ++f)
			{
				FrameObservation obs;
				obs.frameIndex = static_cast<uint64_t>(f + 1);
				obs.timestampSec = static_cast<double>(f + 1) * dt;
				obs.dtFromPrevSec = dt;
				obs.picture = pic;
				obs.camPrevToCur = IdentityHomography();
				obs.camPrevToCur.h[2] = -30.0; // Background shifts -30 px/frame on sensor
				obs.camPrevUsable = (f > 0);
				obs.camSigmaPx = 0.25;
				obs.valid = true;
				obs.blobCount = 1u;
				BlobCandidate& b = obs.blobs[0];
				b.cx = static_cast<float>(640.0 - 30.0 * f);
				b.cy = static_cast<float>(worldY[f]);
				b.radiusPx = 4.0f;
				b.areaHalfPx = 14.0f;
				b.flux = 7.0f;
				b.polarity = 1;
				b.peakSnr = 12.0f;
				b.intSnr = 14.0f;
				b.lumaIntSnr = 14.0f;
				b.meanBgLuma = 0.30f;
				const bool postLeg = (f >= 4);
				b.streakLenPx = postLeg ? 22.0f : 25.0f;
				b.streakAngleRad = static_cast<float>(postLeg ? sensorAng : std::atan2(40.0, -30.0));
				trk.PushFrame(cfg, obs);

				FastObjectTrackSet ts;
				trk.ResolveAt(cfg, obs.frameIndex, ts);
				if (f == 3)
				{
					Assert::AreEqual(1u, ts.count);
					lockedId = ts.tracks[0].id;
				}
				if (f == 4)
				{
					Assert::AreEqual(1u, ts.count, L"M3-06: Confirmed track must survive whip-pan bounce without breaking");
					Assert::AreEqual(lockedId, ts.tracks[0].id, L"M3-06: Track ID must remain unbroken across bounce");
				}
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(M3_08_DrainReadyForFrameGatingAndIdempotentPreOnFrameHarvest)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M3_08_DrainReadyForFrameGatingAndIdempotentPreOnFrameHarvest)
		{
			ComPtr<ID3D11Device> dev, foreignDev;
			ComPtr<ID3D11DeviceContext> ctx, foreignCtx;
			Assert::IsTrue(CreateWarpDevice(dev, ctx));
			Assert::IsTrue(CreateWarpDevice(foreignDev, foreignCtx));

			GroupAMockDemand demand(true);
			FastObjectHostConnection conn;
			VpvRenderer::Fields onCfg;
			onCfg.fastObjects = true;
			VpvRenderer::Fields offCfg;
			offCfg.fastObjects = false;
			VpvRenderer::Fields origCfg;
			origCfg.fastObjects = true;
			origCfg.pipelineOriginalPathway = true;

			conn.DrainReadyForFrame(nullptr, dev.Get());
			conn.DrainReadyForFrame(&offCfg, dev.Get());
			conn.DrainReadyForFrame(&origCfg, dev.Get());
			conn.DrainReadyForFrame(&onCfg, nullptr);
			conn.DrainReadyForFrame(&onCfg, dev.Get());
			Assert::IsFalse(conn.Active());
			Assert::AreEqual(size_t(0), conn.AllocatedVramBytes());
			Assert::AreEqual(uint64_t(0), conn.GpuSubmissions());

			const int srcW = 320, srcH = 192;
			const double dt = 1.0 / 60.0;
			int hostKey = 0;
			for (uint64_t s = 1; s <= 8; ++s)
				demand.SetFrame(s, MakeIsoluminantFrame(dev.Get(), s, srcW, srcH, dt, false, 50.0 + 8.0 * (s - 1), 96.0, 2.6, true));

			for (uint64_t s = 1; s <= 6; ++s)
			{
				demand.SetWindowAndSeal(s, 2u, 8u);
				FastObjectHostConnection::Frame f;
				f.settings = &onCfg;
				f.host = &hostKey;
				f.seq = s;
				f.nextSeq = s + 1u;
				f.sourceWidth = srcW;
				f.sourceHeight = srcH;
				f.sourceBits = 10;
				f.timestampSec = static_cast<double>(s) * dt;
				f.dtFromPrevSec = dt;
				f.resyncGeneration = 1u;
				f.device = dev.Get();
				f.context = ctx.Get();
				f.demand = &demand;
				conn.OnFrame(f);
				if (s < 6u)
				{
					WaitForGpuIdle(dev.Get(), ctx.Get());
					conn.FlushWorker();
				}
			}

			const uint64_t subsBeforeDrain = conn.GpuSubmissions();
			WaitForGpuIdle(dev.Get(), ctx.Get());
			conn.DrainReadyForFrame(&onCfg, foreignDev.Get());
			conn.DrainReadyForFrame(&origCfg, dev.Get());
			conn.DrainReadyForFrame(&offCfg, dev.Get());
			Assert::IsTrue(conn.Active(), L"DrainReadyForFrame with off/Original/foreign args must never tear down or mutate state");

			conn.DrainReadyForFrame(&onCfg, dev.Get());
			conn.FlushWorker();
			conn.DrainReadyForFrame(&onCfg, dev.Get());
			conn.DrainReadyForFrame(&onCfg, dev.Get()); // Idempotent repeat call
			Assert::AreEqual(subsBeforeDrain, conn.GpuSubmissions(), L"DrainReadyForFrame must never issue new GPU submissions");

			FastObjectTrackSet ts6;
			Assert::IsTrue(conn.TrackSetForFrame(6u, ts6), L"DrainReadyForFrame must publish resolved frame 6 before frame 7 OnFrame runs");
			Assert::IsTrue(ts6.count >= 1u);
			conn.Release();
		}
	};
}
