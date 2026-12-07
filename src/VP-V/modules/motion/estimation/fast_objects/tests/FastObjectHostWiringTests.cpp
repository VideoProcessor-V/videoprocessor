// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Milestone 2: Live FastObjectHostConnection 3-frame ahead frontier delivery, M9 Dormant P7 scout &
// ActiveTileOnly reconnection, P7 NVOF large-ball support, P8 occlusion coasting, Stage B.5 ZNCC
// off-render-thread refinement, default-OFF / Original-pathway zero-footprint invariance, SCO-S-3
// Release() cleanup, and 10x quiet + 10x under-load worker timing determinism.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>

#include "CppUnitTest.h"

#include <VP-V/core/Products.h>
#include <VP-V/core/QueueWindow.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/modules/control/config/VpvRendererFields.h>
#include <VP-V/modules/control/skeleton/SkeletonFacts.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectGpu.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectHostConnection.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectResidualRef.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectTypes.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraRecordPool.h>
#include <VP-V/modules/repair/grain_split/P10gCpu.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace FastObjectHostWiringTestsNs
{
	using Microsoft::WRL::ComPtr;
	using namespace FastObjects;

	namespace
	{
		struct MockFrameData
		{
			std::vector<uint16_t> p1U16;
			std::vector<uint8_t> p7Pod;
			std::vector<uint8_t> p10gBytes;
			Vpv::Skeleton::SceneFacts sf;
			int p1W = 0;
			int p1H = 0;
		};

		class MockExternalDemand final : public Vpv::Skeleton::IExternalDemand
		{
		public:
			MockExternalDemand() : memo_(std::make_shared<VpSkeleton::SkeletonMemo>())
			{
				VpSkeleton::LaneSlotSource src;
				src.token = this;
				src.read = [this](VpSkeleton::ProductId id, uint64_t seq, VpSkeleton::AcquireForm form,
					VpSkeleton::LaneSlotSource::Read* out) -> VpSkeleton::LaneSlotSource::State
				{
					if (form != VpSkeleton::AcquireForm::Cpu || seq == 0u || seq > highestSealed_)
						return VpSkeleton::LaneSlotSource::State::Absent;
					auto it = frames_.find(seq);
					if (it == frames_.end())
						return VpSkeleton::LaneSlotSource::State::Absent;
					const MockFrameData& fd = it->second;
					if (id == VpSkeleton::kP1HalfLuma)
					{
						if (fd.p1U16.empty())
							return VpSkeleton::LaneSlotSource::State::Absent;
						out->cpu = reinterpret_cast<const uint8_t*>(fd.p1U16.data());
						out->cpuBytes = fd.p1U16.size() * sizeof(uint16_t);
						out->gpu.width = static_cast<uint32_t>(fd.p1W);
						out->gpu.height = static_cast<uint32_t>(fd.p1H);
						return VpSkeleton::LaneSlotSource::State::Present;
					}
					if (id == VpSkeleton::kP7CameraFit)
					{
						if (fd.p7Pod.empty())
							return VpSkeleton::LaneSlotSource::State::Absent;
						out->cpu = fd.p7Pod.data();
						out->cpuBytes = fd.p7Pod.size();
						return VpSkeleton::LaneSlotSource::State::Present;
					}
					if (id == VpSkeleton::kP10gGrainLevel)
					{
						if (fd.p10gBytes.empty())
							return VpSkeleton::LaneSlotSource::State::Absent;
						out->cpu = fd.p10gBytes.data();
						out->cpuBytes = fd.p10gBytes.size();
						return VpSkeleton::LaneSlotSource::State::Present;
					}
					return VpSkeleton::LaneSlotSource::State::Absent;
				};
				memo_->BindLane(std::move(src), {});
			}

			~MockExternalDemand()
			{
				memo_->UnbindLane(this);
			}

			void SetFrame(uint64_t seq, MockFrameData data) { frames_[seq] = std::move(data); }
			void SetHighestSealed(uint64_t seq) { highestSealed_ = seq; }

			void PublishWindow(uint64_t currentSeq, uint16_t aheadCompute)
			{
				VpSkeleton::QueueWindow w;
				w.current = currentSeq;
				w.ahead = aheadCompute;
				w.aheadCompute = aheadCompute;
				w.aheadBinding = aheadCompute > 0u ? VpSkeleton::AheadBinding::Consumer : VpSkeleton::AheadBinding::Queue;
				windowBoard_.Publish(w);
			}

			void SetExternalDemand(const void*, const void*, const std::vector<VpSkeleton::ConsumerDecl>& c,
				const std::vector<VpSkeleton::ProductId>&) override
			{
				++demandSetCalls;
				lastConsumers = c;
			}

			void ClearExternalDemand(const void*, const void*) override { ++demandClearCalls; }

			void SetRaisingExternalDemand(const void* h, const void* o, const std::vector<VpSkeleton::ConsumerDecl>& c,
				const std::vector<VpSkeleton::ProductId>& p, const std::string&) override
			{
				SetExternalDemand(h, o, c, p);
			}

			void SetRaisingExternalDemandWithAhead(const void* h, const void* o, const std::vector<VpSkeleton::ConsumerDecl>& c,
				const std::vector<VpSkeleton::ProductId>& p, const std::string& reason,
				uint16_t aheadNeed, const char* aheadConsumer = nullptr) override
			{
				++aheadDemandCalls;
				lastAheadNeed = aheadNeed;
				lastAheadConsumer = aheadConsumer ? aheadConsumer : reason;
				SetRaisingExternalDemand(h, o, c, p, reason);
			}

			const VpSkeleton::QueueWindowBoard* WindowBoardOf(const void*) const override
			{
				return returnNullBoard ? nullptr : &windowBoard_;
			}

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
				auto it = frames_.find(seq);
				if (it == frames_.end() || seq > highestSealed_)
					return false;
				out = it->second.sf;
				return out.valid;
			}

			bool returnNullBoard = false;
			int demandSetCalls = 0;
			int demandClearCalls = 0;
			int aheadDemandCalls = 0;
			uint16_t lastAheadNeed = 0;
			std::string lastAheadConsumer;
			std::vector<VpSkeleton::ConsumerDecl> lastConsumers;

		private:
			std::shared_ptr<VpSkeleton::SkeletonMemo> memo_;
			VpSkeleton::QueueWindowBoard windowBoard_;
			std::unordered_map<uint64_t, MockFrameData> frames_;
			uint64_t highestSealed_ = 0u;
		};

		uint16_t FloatToU16(float v)
		{
			const float c = std::fmin(1.0f, std::fmax(0.0f, v));
			return static_cast<uint16_t>(std::lround(c * 65535.0f));
		}

		void DrawTexturedBallU16(std::vector<uint16_t>& img, int pw, int ph, double cxSrc, double cySrc, double radSrc,
			float brightVal, float darkPanelVal)
		{
			for (int y = 0; y < ph; ++y)
			{
				const double sy = (static_cast<double>(y) + 0.5) * 2.0;
				for (int x = 0; x < pw; ++x)
				{
					const double sx = (static_cast<double>(x) + 0.5) * 2.0;
					const double dx = sx - cxSrc;
					const double dy = sy - cySrc;
					const double r = std::hypot(dx, dy);
					if (r <= radSrc + 1.0)
					{
						const float cov = static_cast<float>(std::fmin(1.0, std::fmax(0.0, (radSrc + 1.0 - r) * 0.5)));
						const float tex = ((dx >= 0.0) == (dy >= 0.0)) ? brightVal : darkPanelVal;
						const float base = static_cast<float>(img[static_cast<size_t>(y) * pw + x]) / 65535.0f;
						img[static_cast<size_t>(y) * pw + x] = FloatToU16(base * (1.0f - cov) + tex * cov);
					}
				}
			}
		}

		MockFrameData MakeSyntheticFrame(
			uint64_t seq,
			int srcW,
			int srcH,
			double dtSec,
			bool drawBall,
			double ballX,
			double ballY,
			double ballRadSrc,
			double ballVxPerFrame,
			double ballVyPerFrame,
			bool setP7BallVectors,
			bool setP8OccludeBall,
			double grainSigmaNorm = 0.008)
		{
			MockFrameData fd;
			fd.p1W = srcW / 2;
			fd.p1H = srcH / 2;
			const size_t nPix = static_cast<size_t>(fd.p1W) * static_cast<size_t>(fd.p1H);
			fd.p1U16.assign(nPix, FloatToU16(0.35f));

			for (int y = 0; y < fd.p1H; ++y)
			{
				for (int x = 0; x < fd.p1W; ++x)
				{
					const float stripe = ((x / 16) & 1) ? 0.36f : 0.33f;
					fd.p1U16[static_cast<size_t>(y) * fd.p1W + x] = FloatToU16(stripe);
				}
			}
			if (drawBall)
				DrawTexturedBallU16(fd.p1U16, fd.p1W, fd.p1H, ballX, ballY, ballRadSrc, 0.96f, 0.10f);

			fd.sf.valid = true;
			fd.sf.rectFound = true;
			fd.sf.rectX0 = 0;
			fd.sf.rectY0 = 0;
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
			blk->tinyMover.assign(nb, 0u);
			blk->excluded.assign(nb, 0u);
			blk->absThresholdPx = 0.75f;
			blk->relThreshold = 0.08f;

			if (setP7BallVectors)
			{
				const int bx0 = (std::max)(0, static_cast<int>(std::floor((ballX - ballRadSrc) / 16.0)));
				const int bx1 = (std::min)(gw - 1, static_cast<int>(std::floor((ballX + ballRadSrc) / 16.0)));
				const int by0 = (std::max)(0, static_cast<int>(std::floor((ballY - ballRadSrc) / 16.0)));
				const int by1 = (std::min)(gh - 1, static_cast<int>(std::floor((ballY + ballRadSrc) / 16.0)));
				for (int by = by0; by <= by1; ++by)
				{
					for (int bx = bx0; bx <= bx1; ++bx)
					{
						const size_t idx = static_cast<size_t>(by) * gw + bx;
						blk->resX[idx] = static_cast<float>(ballVxPerFrame);
						blk->resY[idx] = static_cast<float>(ballVyPerFrame);
					}
				}
			}

			if (setP8OccludeBall)
			{
				const int cbX = (std::min)((std::max)(static_cast<int>(std::floor(ballX / 16.0)), 2), gw - 3);
				const int cbY = (std::min)((std::max)(static_cast<int>(std::floor(ballY / 16.0)), 2), gh - 3);
				for (int by = cbY - 2; by <= cbY + 2; ++by)
				{
					for (int bx = cbX - 2; bx <= cbX + 2; ++bx)
						blk->label[static_cast<size_t>(by) * gw + bx] = static_cast<uint8_t>(CameraModel::Label::Object);
				}
			}

			CameraModel::CameraMotion cm;
			cm.seq = seq;
			cm.pairFrom = (seq > 0u) ? (seq - 1u) : 0u;
			cm.pairTo = seq;
			cm.pairSeconds = dtSec;
			cm.valid = true;
			cm.reason = CameraModel::Reason::Ok;
			cm.confidence = 0.98;
			cm.params = IdentityHomography();
			cm.params.type = CameraModel::ModelType::Translation;
			cm.absThresholdPx = 0.75;
			cm.picture = { 0, 0, srcW, srcH };
			cm.blocks = blk;

			const size_t podBytes = CameraLink::RecordPodBytesFor(gw, gh, CameraLink::kBlockArrayAll, 0u);
			fd.p7Pod.resize(podBytes);
			const size_t written = CameraLink::EncodeRecordPod(cm, fd.p7Pod.data(), fd.p7Pod.size());
			fd.p7Pod.resize(written);

			const double fullCode = 1023.0;
			const float nbCodesSq = static_cast<float>((grainSigmaNorm * fullCode) * (grainSigmaNorm * fullCode));
			std::vector<GrainSplit::LevelCpu::BlockLevel> levels(nb);
			for (size_t i = 0; i < nb; ++i)
			{
				levels[i].nb = nbCodesSq;
				levels[i].gate = 1.0f;
				levels[i].retained = 0.0f;
				levels[i].rho1 = 0.0f;
			}
			fd.p10gBytes = GrainSplit::LevelCpu::Pack(levels);
			return fd;
		}

		bool CreateWarpDevice(ComPtr<ID3D11Device>& dev, ComPtr<ID3D11DeviceContext>& ctx)
		{
			const D3D_FEATURE_LEVEL levels[2] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
			D3D_FEATURE_LEVEL got = D3D_FEATURE_LEVEL_11_0;
			const HRESULT hr = D3D11CreateDevice(
				nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0,
				levels, 2, D3D11_SDK_VERSION, &dev, &got, &ctx);
			return SUCCEEDED(hr) && dev && ctx;
		}

		void SimulateEndOfFramePresent(ID3D11Device* dev, ID3D11DeviceContext* ctx)
		{
			D3D11_QUERY_DESC qd = {};
			qd.Query = D3D11_QUERY_EVENT;
			ComPtr<ID3D11Query> q;
			if (FAILED(dev->CreateQuery(&qd, &q)) || !q)
				return;
			ctx->End(q.Get());
			ctx->Flush();
			BOOL done = FALSE;
			while (ctx->GetData(q.Get(), &done, sizeof(done), 0) == S_FALSE)
				std::this_thread::yield();
		}

		struct AheadRunStats
		{
			int validHits6to10 = 0;
			int znccRefinedHits = 0;
			int tileOnlyHits = 0;
			uint32_t maxQueueDrops = 0;
			uint64_t ringUploads = 0;
			uint32_t lockedIdBeforeOcc = 0;
			uint32_t coastedOnOcc = 0;
			uint32_t lockedIdAfterOcc = 0;
			int aheadDemandCalls = 0;
			uint16_t declaredAheadNeed = 0;
			int demandClearCalls = 0;
		};

		AheadRunStats RunTwelveFrameBallisticStream(
			ID3D11Device* dev,
			ID3D11DeviceContext* ctx,
			uint16_t aheadCompute,
			bool occludeFrame8)
		{
			AheadRunStats st;
			const int srcW = 640, srcH = 360;
			const double dt = 1.0 / 60.0;

			MockExternalDemand demand;
			for (uint64_t seq = 1; seq <= 12; ++seq)
			{
				const double t = static_cast<double>(seq - 1);
				const double cx = 120.0 + 12.0 * t;
				const double cy = 190.0 - 2.5 * t + 0.2 * t * t;
				const double vx = 12.0;
				const double vy = -2.5 + 0.4 * t;
				const bool draw = !(occludeFrame8 && seq == 8);
				const bool occ = (occludeFrame8 && seq == 8);
				demand.SetFrame(seq, MakeSyntheticFrame(seq, srcW, srcH, dt, draw, cx, cy, 4.5, vx, vy, true, occ));
			}

			VpvRenderer::Fields settings;
			settings.fastObjects = true;
			int hostKey = 0;
			FastObjectHostConnection conn;

			for (uint64_t seq = 1; seq <= 12; ++seq)
			{
				demand.SetHighestSealed((std::min<uint64_t>)(12u, seq + aheadCompute));
				demand.PublishWindow(seq, aheadCompute);

				FastObjectHostConnection::Frame f;
				f.settings = &settings;
				f.originalPathway = false;
				f.host = &hostKey;
				f.seq = seq;
				f.nextSeq = (aheadCompute > 0u && seq < 12u) ? (seq + 1u) : 0u;
				f.sourceWidth = srcW;
				f.sourceHeight = srcH;
				f.sourceBits = 10;
				f.timestampSec = static_cast<double>(seq) * dt;
				f.dtFromPrevSec = dt;
				f.resyncGeneration = 1u;
				f.pairVectorsValid = true;
				f.device = dev;
				f.context = ctx;
				f.demand = &demand;
				conn.OnFrame(f);

				FastObjectTrackSet ts;
				if (conn.TrackSetForFrame(seq, ts))
				{
					if (ts.diag.asyncQueueDrops > st.maxQueueDrops)
						st.maxQueueDrops = ts.diag.asyncQueueDrops;
					if (ts.diag.tileOnlyActiveUsed)
						++st.tileOnlyHits;
					if (seq == 8u && ts.diag.coastingTracks > 0u)
						st.coastedOnOcc += ts.diag.coastingTracks;
					if (seq >= 6u && seq <= 10u)
					{
						bool hasValid = false;
						for (uint32_t i = 0; i < ts.count; ++i)
						{
							if (ts.tracks[i].state == ValidityState::Valid)
							{
								hasValid = true;
								if ((ts.tracks[i].flags & TrackFlags::kCentroidVector) == 0u)
									++st.znccRefinedHits;
								if (seq == 6u) st.lockedIdBeforeOcc = ts.tracks[i].id;
								if (seq == 9u || seq == 10u) st.lockedIdAfterOcc = ts.tracks[i].id;
							}
						}
						if (hasValid)
							++st.validHits6to10;
					}
				}
				SimulateEndOfFramePresent(dev, ctx);
			}

			st.ringUploads = conn.LumaRingPlaneUploads();
			st.aheadDemandCalls = demand.aheadDemandCalls;
			st.declaredAheadNeed = demand.lastAheadNeed;

			conn.Release();
			Assert::AreEqual(static_cast<size_t>(0u), conn.AllocatedVramBytes(),
				L"Release() must free 100% of GPU + ring uploader VRAM");
			Assert::IsFalse(conn.Active(), L"Release() must deactivate host connection");
			Assert::IsTrue(conn.StatusShown().empty(), L"Release() must clear Ctrl+I status");
			st.demandClearCalls = demand.demandClearCalls;
			return st;
		}
	}

	TEST_CLASS(FastObjectHostWiringTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(LiveAheadFrontierDeliversExactValidTrackSetAtRenderFrame)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LiveAheadFrontierDeliversExactValidTrackSetAtRenderFrame)
		{
			ComPtr<ID3D11Device> dev;
			ComPtr<ID3D11DeviceContext> ctx;
			Assert::IsTrue(CreateWarpDevice(dev, ctx), L"D3D11 WARP device must initialize");

			// 1. Default-OFF & Original-pathway zero-footprint invariance.
			{
				MockExternalDemand offDemand;
				VpvRenderer::Fields offFields;
				offFields.fastObjects = false;
				int hostKey = 0;
				FastObjectHostConnection offConn;
				FastObjectHostConnection::Frame f;
				f.settings = &offFields;
				f.host = &hostKey;
				f.seq = 1;
				f.sourceWidth = 640;
				f.sourceHeight = 360;
				f.dtFromPrevSec = 1.0 / 60.0;
				f.device = dev.Get();
				f.context = ctx.Get();
				f.demand = &offDemand;
				offConn.OnFrame(f);
				Assert::IsFalse(offConn.Active());
				Assert::AreEqual(static_cast<size_t>(0u), offConn.AllocatedVramBytes());
				Assert::AreEqual(0ull, offConn.GpuSubmissions());
				Assert::AreEqual(0, offDemand.demandSetCalls);

				offFields.fastObjects = true;
				f.originalPathway = true;
				offConn.OnFrame(f);
				Assert::IsFalse(offConn.Active());
				Assert::AreEqual(static_cast<size_t>(0u), offConn.AllocatedVramBytes());
				Assert::AreEqual(0ull, offConn.GpuSubmissions());
				Assert::AreEqual(0, offDemand.demandSetCalls);
			}

			// 2. Main 12-frame ahead-frontier delivery (aheadCompute = 3): exact Valid hits + Stage B.5 ZNCC + M9 ActiveTileOnly.
			const AheadRunStats mainSt = RunTwelveFrameBallisticStream(dev.Get(), ctx.Get(), 3u, false);
			Assert::IsTrue(mainSt.aheadDemandCalls >= 1);
			Assert::AreEqual(FastObjectHostConnection::kFastObjAheadNeed, mainSt.declaredAheadNeed);
			Assert::IsTrue(mainSt.demandClearCalls >= 1);
			Assert::AreEqual(5, mainSt.validHits6to10,
				L"3-frame ahead frontier must deliver exact-frame Valid TrackSet on all seq in [6..10]");
			Assert::IsTrue(mainSt.znccRefinedHits >= 1,
				L"FastObjectAsyncWorker must run Stage B.5 ZNCC refinement on refcounted P1 uint16 planes");
			Assert::IsTrue(mainSt.tileOnlyHits >= 1,
				L"M9 ActiveTileOnly 64x64 dispatch must activate once ball track locks");
			Assert::AreEqual(0u, mainSt.maxQueueDrops);
			Assert::IsTrue(mainSt.ringUploads <= 12ull,
				L"3-slot R16_UNORM ring must upload each sequence at most once");

			// 3. Mandatory In-Test Negative Control: aheadCompute = 0 (submits only f.seq) -> 0 exact-frame Valid hits!
			const AheadRunStats negSt = RunTwelveFrameBallisticStream(dev.Get(), ctx.Get(), 0u, false);
			Assert::AreEqual(0, negSt.validHits6to10,
				L"Negative control (aheadCompute=0) must produce 0 exact-frame Valid hits on TrackSetForFrame(seq)");

			// 4. P8 occlusion coasting across large Label::Object player occluder on frame 8 preserves track ID.
			const AheadRunStats occSt = RunTwelveFrameBallisticStream(dev.Get(), ctx.Get(), 3u, true);
			Assert::IsTrue(occSt.lockedIdBeforeOcc != 0u);
			Assert::IsTrue(occSt.coastedOnOcc >= 1u, L"P8 Label::Object occlusion must trigger coasting on frame 8");
			Assert::AreEqual(occSt.lockedIdBeforeOcc, occSt.lockedIdAfterOcc,
				L"Track must relock cleanly after P8 occlusion with identical track ID");

			// 5. P7 NVOF large-ball support (> kMaxMinorAxisFrac) vs zero-P7 negative control.
			{
				const int srcW = 640, srcH = 360;
				const double dt = 1.0 / 60.0;
				auto runLarge = [&](bool withP7, uint32_t& outLargeAcc, int& outValid)
				{
					outLargeAcc = 0u;
					outValid = 0;
					MockExternalDemand demand;
					for (uint64_t seq = 1; seq <= 10; ++seq)
					{
						const double t = static_cast<double>(seq - 1);
						demand.SetFrame(seq, MakeSyntheticFrame(seq, srcW, srcH, dt, true, 140.0 + 12.0 * t, 180.0, 7.5, 12.0, 0.0, withP7, false));
					}
					VpvRenderer::Fields settings;
					settings.fastObjects = true;
					int hostKey = 0;
					FastObjectHostConnection conn;
					for (uint64_t seq = 1; seq <= 10; ++seq)
					{
						demand.SetHighestSealed((std::min<uint64_t>)(10u, seq + 3u));
						demand.PublishWindow(seq, 3u);
						FastObjectHostConnection::Frame f;
						f.settings = &settings; f.host = &hostKey; f.seq = seq;
						f.sourceWidth = srcW; f.sourceHeight = srcH; f.sourceBits = 10;
						f.timestampSec = static_cast<double>(seq) * dt; f.dtFromPrevSec = dt;
						f.resyncGeneration = 1u; f.pairVectorsValid = true;
						f.device = dev.Get(); f.context = ctx.Get(); f.demand = &demand;
						conn.OnFrame(f);
						FastObjectTrackSet ts;
						if (conn.TrackSetForFrame(seq, ts))
						{
							outLargeAcc += ts.diag.largeBallNvofAccepted;
							if (ts.diag.validTracks > 0u) ++outValid;
						}
						SimulateEndOfFramePresent(dev.Get(), ctx.Get());
					}
					conn.Release();
				};
				uint32_t withAcc = 0u, withoutAcc = 0u;
				int withValid = 0, withoutValid = 0;
				runLarge(true, withAcc, withValid);
				runLarge(false, withoutAcc, withoutValid);
				Assert::IsTrue(withAcc >= 1u && withValid >= 3,
					L"Forwarded P7 NVOF vectors must enable large near-ball acceptance in live host connection");
				Assert::AreEqual(0, withoutValid,
					L"Negative control: oversized ball without P7 NVOF vectors must be rejected");
			}

			// 6. Dormant P7 scout 0-GPU skip on quiet 24-frame 30 fps stream.
			{
				const int srcW = 640, srcH = 360;
				const double dt = 1.0 / 30.0;
				MockExternalDemand demand;
				for (uint64_t seq = 1; seq <= 24; ++seq)
					demand.SetFrame(seq, MakeSyntheticFrame(seq, srcW, srcH, dt, false, 0.0, 0.0, 0.0, 0.0, 0.0, false, false));

				VpvRenderer::Fields settings;
				settings.fastObjects = true;
				int hostKey = 0;
				FastObjectHostConnection conn;
				for (uint64_t seq = 1; seq <= 24; ++seq)
				{
					demand.SetHighestSealed((std::min<uint64_t>)(24u, seq + 3u));
					demand.PublishWindow(seq, 3u);
					FastObjectHostConnection::Frame f;
					f.settings = &settings; f.host = &hostKey; f.seq = seq;
					f.sourceWidth = srcW; f.sourceHeight = srcH; f.sourceBits = 10;
					f.timestampSec = static_cast<double>(seq) * dt; f.dtFromPrevSec = dt;
					f.resyncGeneration = 1u; f.pairVectorsValid = true;
					f.device = dev.Get(); f.context = ctx.Get(); f.demand = &demand;
					conn.OnFrame(f);
					SimulateEndOfFramePresent(dev.Get(), ctx.Get());
				}
				const uint64_t p7Skips = conn.DormantP7ScoutSkips();
				const uint64_t gpuSubs = conn.GpuSubmissions();
				conn.Release();
				Assert::IsTrue(p7Skips >= 5ull && gpuSubs < 18ull,
					L"Dormant P7 scout must skip GPU dispatches on quiet scenes");
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(WorkerTimingQuietAndUnderLoad)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(WorkerTimingQuietAndUnderLoad)
		{
			ComPtr<ID3D11Device> dev;
			ComPtr<ID3D11DeviceContext> ctx;
			Assert::IsTrue(CreateWarpDevice(dev, ctx), L"D3D11 WARP device must initialize");

			// 10x quiet runs
			for (int run = 0; run < 10; ++run)
			{
				const AheadRunStats st = RunTwelveFrameBallisticStream(dev.Get(), ctx.Get(), 3u, false);
				Assert::AreEqual(5, st.validHits6to10, L"Quiet run must hit exact-frame Valid on all seq 6..10");
				Assert::AreEqual(0u, st.maxQueueDrops, L"Quiet run must have 0 async queue drops");
			}

			// 10x under synthetic CPU background load (Rule 3; RAII joiner prevents std::terminate on assert failure)
			std::atomic<bool> stopLoad{ false };
			std::atomic<uint64_t> sink{ 0u };
			const unsigned hw = std::thread::hardware_concurrency();
			const unsigned numLoadThreads = (std::max)(2u, (std::min)(8u, hw / 2u));
			struct ScopedLoadThreads
			{
				std::atomic<bool>& stop;
				std::vector<std::thread> threads;
				~ScopedLoadThreads()
				{
					stop.store(true, std::memory_order_relaxed);
					for (std::thread& th : threads)
					{
						if (th.joinable())
							th.join();
					}
				}
			} loadGuard{ stopLoad, {} };
			loadGuard.threads.reserve(numLoadThreads);
			for (unsigned t = 0; t < numLoadThreads; ++t)
			{
				loadGuard.threads.emplace_back([&stopLoad, &sink, t]()
				{
					double acc = 1.0 + static_cast<double>(t);
					while (!stopLoad.load(std::memory_order_relaxed))
					{
						for (int k = 0; k < 2048; ++k)
							acc = std::sin(acc) * 1.0001 + std::cos(acc * 0.5);
					}
					sink.fetch_add(1u + static_cast<uint64_t>(std::fabs(acc) * 1000.0), std::memory_order_relaxed);
				});
			}

			for (int run = 0; run < 10; ++run)
			{
				const AheadRunStats st = RunTwelveFrameBallisticStream(dev.Get(), ctx.Get(), 3u, false);
				Assert::AreEqual(5, st.validHits6to10, L"Under-load run must hit exact-frame Valid on all seq 6..10");
				Assert::AreEqual(0u, st.maxQueueDrops, L"Under-load run must have 0 async queue drops");
			}

			stopLoad.store(true, std::memory_order_relaxed);
			for (std::thread& th : loadGuard.threads)
			{
				if (th.joinable())
					th.join();
			}
			Assert::IsTrue(sink.load() > 0u, L"Synthetic CPU background load threads must actually execute work");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(ConcurrentTrackSetVsReleaseAndSettingsOff)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ConcurrentTrackSetVsReleaseAndSettingsOff)
		{
			ComPtr<ID3D11Device> dev;
			ComPtr<ID3D11DeviceContext> ctx;
			Assert::IsTrue(CreateWarpDevice(dev, ctx), L"D3D11 WARP device must initialize");

			const int srcW = 640, srcH = 360;
			const double dt = 1.0 / 60.0;
			MockExternalDemand demand;
			for (uint64_t seq = 1; seq <= 8; ++seq)
			{
				const double t = static_cast<double>(seq - 1);
				demand.SetFrame(seq, MakeSyntheticFrame(seq, srcW, srcH, dt, true, 120.0 + 12.0 * t, 180.0, 4.5, 12.0, 0.0, true, false));
			}

			FastObjectHostConnection conn;
			std::atomic<bool> stopReaders{ false };
			std::atomic<uint64_t> totalReads{ 0u };
			struct ScopedReaderThreads
			{
				std::atomic<bool>& stop;
				std::vector<std::thread> threads;
				~ScopedReaderThreads()
				{
					stop.store(true, std::memory_order_relaxed);
					for (std::thread& th : threads)
					{
						if (th.joinable())
							th.join();
					}
				}
			} readerGuard{ stopReaders, {} };

			for (int r = 0; r < 2; ++r)
			{
				readerGuard.threads.emplace_back([&]()
				{
					FastObjectTrackSet ts;
					uint64_t iter = 0u;
					while (!stopReaders.load(std::memory_order_relaxed))
					{
						(void)conn.TrackSetForFrame(1u + (iter % 8u), ts);
						(void)conn.LatestTrackSet(ts);
						totalReads.fetch_add(1u, std::memory_order_relaxed);
						++iter;
					}
				});
			}

			VpvRenderer::Fields onSettings;
			onSettings.fastObjects = true;
			VpvRenderer::Fields offSettings;
			offSettings.fastObjects = false;
			int hostKey = 0;

			for (int cycle = 0; cycle < 6; ++cycle)
			{
				for (uint64_t seq = 1; seq <= 6; ++seq)
				{
					demand.SetHighestSealed((std::min<uint64_t>)(8u, seq + 3u));
					demand.PublishWindow(seq, 3u);
					FastObjectHostConnection::Frame f;
					f.settings = &onSettings; f.host = &hostKey; f.seq = seq;
					f.sourceWidth = srcW; f.sourceHeight = srcH; f.sourceBits = 10;
					f.timestampSec = static_cast<double>(seq) * dt; f.dtFromPrevSec = dt;
					f.resyncGeneration = static_cast<uint64_t>(cycle + 1); f.pairVectorsValid = true;
					f.device = dev.Get(); f.context = ctx.Get(); f.demand = &demand;
					conn.OnFrame(f);
					SimulateEndOfFramePresent(dev.Get(), ctx.Get());
				}
				if ((cycle & 1) == 0)
					conn.Release();
				else
					conn.OnSettingsApplied(&offSettings, false);
			}

			stopReaders.store(true, std::memory_order_relaxed);
			for (std::thread& th : readerGuard.threads)
			{
				if (th.joinable())
					th.join();
			}
			Assert::IsTrue(totalReads.load() > 0u, L"Concurrent reader threads must exercise TrackSetForFrame");
			Assert::AreEqual(size_t(0), conn.AllocatedVramBytes(), L"Teardown must release all VRAM");
			Assert::IsFalse(conn.Active(), L"Connection must be inactive after Release/OnSettingsApplied(off)");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(AheadFrontierSceneCutPreservesPreCutResolution)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(AheadFrontierSceneCutPreservesPreCutResolution)
		{
			ComPtr<ID3D11Device> dev;
			ComPtr<ID3D11DeviceContext> ctx;
			Assert::IsTrue(CreateWarpDevice(dev, ctx), L"D3D11 WARP device must initialize");

			const int srcW = 640, srcH = 360;
			const double dt = 1.0 / 60.0;
			MockExternalDemand demand;
			for (uint64_t seq = 1; seq <= 12; ++seq)
			{
				const double t = static_cast<double>(seq - 1);
				MockFrameData fd = MakeSyntheticFrame(seq, srcW, srcH, dt, true, 120.0 + 12.0 * t, 180.0, 4.5, 12.0, 0.0, true, false);
				if (seq == 10u)
					fd.sf.cut = true;
				demand.SetFrame(seq, std::move(fd));
			}

			VpvRenderer::Fields settings;
			settings.fastObjects = true;
			int hostKey = 0;
			FastObjectHostConnection conn;
			int preCutValid6to8 = 0;
			bool cutAbstainedAt10 = false;

			for (uint64_t seq = 1; seq <= 12; ++seq)
			{
				demand.SetHighestSealed((std::min<uint64_t>)(12u, seq + 3u));
				demand.PublishWindow(seq, 3u);
				FastObjectHostConnection::Frame f;
				f.settings = &settings; f.host = &hostKey; f.seq = seq;
				f.nextSeq = (seq < 12u) ? (seq + 1u) : 0u;
				f.sourceWidth = srcW; f.sourceHeight = srcH; f.sourceBits = 10;
				f.timestampSec = static_cast<double>(seq) * dt; f.dtFromPrevSec = dt;
				f.resyncGeneration = 1u; f.pairVectorsValid = true;
				f.device = dev.Get(); f.context = ctx.Get(); f.demand = &demand;
				conn.OnFrame(f);

				FastObjectTrackSet ts;
				if (conn.TrackSetForFrame(seq, ts))
				{
					if (seq >= 6u && seq <= 8u && ts.diag.validTracks > 0u)
						++preCutValid6to8;
					if (seq == 10u && (ts.abstainReason & AbstainReason::SceneDiscontinuity) != 0u && ts.count == 0u)
						cutAbstainedAt10 = true;
				}
				SimulateEndOfFramePresent(dev.Get(), ctx.Get());
			}
			conn.Release();
			Assert::AreEqual(3, preCutValid6to8, L"Ahead-frontier sceneDiscontinuity at seq+3 must not overtake pre-cut GPU frames");
			Assert::IsTrue(cutAbstainedAt10, L"Cut frame 10 must abstain cleanly with SceneDiscontinuity");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(ResyncSeekNoStaleReadbackCollision)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ResyncSeekNoStaleReadbackCollision)
		{
			ComPtr<ID3D11Device> dev;
			ComPtr<ID3D11DeviceContext> ctx;
			Assert::IsTrue(CreateWarpDevice(dev, ctx), L"D3D11 WARP device must initialize");

			const int srcW = 640, srcH = 360;
			const double dt = 1.0 / 60.0;
			MockExternalDemand demand;
			for (uint64_t seq = 1; seq <= 10; ++seq)
			{
				const double t = static_cast<double>(seq - 1);
				demand.SetFrame(seq, MakeSyntheticFrame(seq, srcW, srcH, dt, true, 120.0 + 12.0 * t, 110.0, 4.5, 12.0, 0.0, true, false));
			}

			VpvRenderer::Fields settings;
			settings.fastObjects = true;
			int hostKey = 0;
			FastObjectHostConnection conn;

			for (uint64_t seq = 1; seq <= 5; ++seq)
			{
				demand.SetHighestSealed((std::min<uint64_t>)(10u, seq + 3u));
				demand.PublishWindow(seq, 3u);
				FastObjectHostConnection::Frame f;
				f.settings = &settings; f.host = &hostKey; f.seq = seq;
				f.sourceWidth = srcW; f.sourceHeight = srcH; f.sourceBits = 10;
				f.timestampSec = static_cast<double>(seq) * dt; f.dtFromPrevSec = dt;
				f.resyncGeneration = 1u; f.pairVectorsValid = true;
				f.device = dev.Get(); f.context = ctx.Get(); f.demand = &demand;
				conn.OnFrame(f);
				if (seq < 5u)
					SimulateEndOfFramePresent(dev.Get(), ctx.Get());
			}

			for (uint64_t seq = 1; seq <= 10; ++seq)
			{
				const double t = static_cast<double>(seq - 1);
				demand.SetFrame(seq, MakeSyntheticFrame(seq, srcW, srcH, dt, true, 120.0 + 12.0 * t, 250.0, 4.5, 12.0, 0.0, true, false));
			}

			int epoch2Valid6to8 = 0;
			int staleUpperContaminations = 0;
			for (uint64_t seq = 1; seq <= 10; ++seq)
			{
				demand.SetHighestSealed((std::min<uint64_t>)(10u, seq + 3u));
				demand.PublishWindow(seq, 3u);
				FastObjectHostConnection::Frame f;
				f.settings = &settings; f.host = &hostKey; f.seq = seq;
				f.sourceWidth = srcW; f.sourceHeight = srcH; f.sourceBits = 10;
				f.timestampSec = static_cast<double>(seq) * dt; f.dtFromPrevSec = dt;
				f.resyncGeneration = 2u; f.pairVectorsValid = true;
				f.device = dev.Get(); f.context = ctx.Get(); f.demand = &demand;
				conn.OnFrame(f);

				FastObjectTrackSet ts;
				if (conn.TrackSetForFrame(seq, ts))
				{
					for (uint32_t i = 0; i < ts.count; ++i)
					{
						if (ts.tracks[i].cy < 180.0f)
							++staleUpperContaminations;
						if (seq >= 6u && seq <= 8u && ts.tracks[i].state == ValidityState::Valid &&
							std::fabs(ts.tracks[i].cy - 250.0f) < 20.0f)
						{
							++epoch2Valid6to8;
						}
					}
				}
				SimulateEndOfFramePresent(dev.Get(), ctx.Get());
			}
			conn.Release();
			Assert::AreEqual(0, staleUpperContaminations, L"Pre-resync GPU slots must never collide with post-resync overlapping seq numbers");
			Assert::AreEqual(3, epoch2Valid6to8, L"Post-resync epoch 2 must lock cleanly onto new trajectory on seq 6..8");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(NullWindowBoardFailsClosedToZeroAhead)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(NullWindowBoardFailsClosedToZeroAhead)
		{
			ComPtr<ID3D11Device> dev;
			ComPtr<ID3D11DeviceContext> ctx;
			Assert::IsTrue(CreateWarpDevice(dev, ctx), L"D3D11 WARP device must initialize");

			const int srcW = 640, srcH = 360;
			const double dt = 1.0 / 60.0;
			MockExternalDemand demand;
			demand.returnNullBoard = true;
			for (uint64_t seq = 1; seq <= 12; ++seq)
			{
				const double t = static_cast<double>(seq - 1);
				demand.SetFrame(seq, MakeSyntheticFrame(seq, srcW, srcH, dt, true, 120.0 + 12.0 * t, 180.0, 4.5, 12.0, 0.0, true, false));
			}
			demand.SetHighestSealed(12u);

			VpvRenderer::Fields settings;
			settings.fastObjects = true;
			int hostKey = 0;
			FastObjectHostConnection conn;
			int validHits6to10 = 0;
			for (uint64_t seq = 1; seq <= 12; ++seq)
			{
				FastObjectHostConnection::Frame f;
				f.settings = &settings; f.host = &hostKey; f.seq = seq;
				f.nextSeq = 0u;
				f.sourceWidth = srcW; f.sourceHeight = srcH; f.sourceBits = 10;
				f.timestampSec = static_cast<double>(seq) * dt; f.dtFromPrevSec = dt;
				f.resyncGeneration = 1u; f.pairVectorsValid = true;
				f.device = dev.Get(); f.context = ctx.Get(); f.demand = &demand;
				f.windowBoard = nullptr;
				conn.OnFrame(f);

				FastObjectTrackSet ts;
				if (conn.TrackSetForFrame(seq, ts) && seq >= 6u && seq <= 10u && ts.diag.validTracks > 0u)
					++validHits6to10;
				SimulateEndOfFramePresent(dev.Get(), ctx.Get());
			}
			conn.Release();
			Assert::AreEqual(0, validHits6to10, L"Null QueueWindowBoard must fail closed to effAhead == 0");
		}
	};
}
