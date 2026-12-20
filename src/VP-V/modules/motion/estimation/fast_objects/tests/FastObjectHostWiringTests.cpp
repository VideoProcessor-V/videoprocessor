// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Wave B + Milestone 2: Pure CPU host-wiring & consumer-contract tests AND live
// FastObjectHostConnection 3-frame ahead frontier delivery, M9 Dormant P7 scout &
// ActiveTileOnly reconnection, P7 NVOF large-ball support, P8 occlusion coasting, Stage B.5 ZNCC
// off-render-thread refinement, default-OFF / Original-pathway zero-footprint invariance, SCO-S-3
// Release() cleanup, and 10x quiet + 10x under-load worker timing determinism.
#include "pch.h"
#include <d3d11.h>
#include <wrl/client.h>

#include "CppUnitTest.h"

#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/Products.h>
#include <VP-V/core/QueueWindow.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/core/SourceRingFeed.h>
#include <VP-V/modules/control/skeleton/SkeletonModule.h>
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>
#include <VP-V/modules/input/capture/SourceRing.h>
#include <VP-V/core/VramUsers.h>
#include <VP-V/modules/control/config/VpvRendererFields.h>
#include <VP-V/modules/control/skeleton/SkeletonFacts.h>
#include <VP-V/modules/input/source_analysis/identity/quality_pattern/QualityPatternRecord.h>
#include <VP-V/modules/motion/consumers/FrameInterpolator.h>
#include <VP-V/modules/motion/consumers/MotionHostHelpers.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectFallbacks.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectGpu.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectHostConnection.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectOverlay.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectResidualRef.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectSettings.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectTypes.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraRecordPool.h>
#include <VP-V/modules/repair/grain_split/P10gCpu.h>
#include <VP-V/modules/repair/temporal_detail/host/TdHostConnection.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2StandIns.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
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

	// Distinct non-null host keys (only compared by address).
	const int kHostTagA = 1;
	const int kHostTagB = 2;
	const void* HostKeyA() { return &kHostTagA; }
	const void* HostKeyB() { return &kHostTagB; }

	struct RecordingDemand : public Vpv::Skeleton::IExternalDemand
	{
		struct Declaration
		{
			const void* host = nullptr;
			const void* owner = nullptr;
			std::vector<VpSkeleton::ConsumerDecl> consumers;
			std::string reason;
		};

		uint64_t erasures = 0;
		unsigned long long setPlain = 0;
		unsigned long long setRaising = 0;
		unsigned long long clears = 0;
		unsigned long long memoFor = 0;
		unsigned long long sceneFactsQueries = 0;
		unsigned long long erasureQueries = 0;
		std::vector<Declaration> declarations;
		std::map<const void*, bool> registered;

		unsigned long long TotalCalls() const
		{
			return setPlain + setRaising + clears + memoFor + sceneFactsQueries + erasureQueries;
		}

		void SetExternalDemand(const void* host, const void* owner,
			const std::vector<VpSkeleton::ConsumerDecl>& consumers,
			const std::vector<VpSkeleton::ProductId>&) override
		{
			++setPlain;
			declarations.push_back(Declaration{ host, owner, consumers, std::string() });
			registered[host] = true;
		}

		void ClearExternalDemand(const void* host, const void*) override
		{
			++clears;
			registered[host] = false;
		}

		void SetRaisingExternalDemand(const void* host, const void* owner,
			const std::vector<VpSkeleton::ConsumerDecl>& consumers,
			const std::vector<VpSkeleton::ProductId>&,
			const std::string& reason) override
		{
			++setRaising;
			declarations.push_back(Declaration{ host, owner, consumers, reason });
			registered[host] = true;
		}

		Vpv::Skeleton::FrameMemo MemoFor(const void*, uint64_t) override
		{
			++memoFor;
			return Vpv::Skeleton::FrameMemo();
		}

		bool SceneFactsOf(const void*, uint64_t, Vpv::Skeleton::SceneFacts& out) const override
		{
			++const_cast<RecordingDemand*>(this)->sceneFactsQueries;
			out = Vpv::Skeleton::SceneFacts();
			out.why = "synthetic empty";
			return false;
		}

		uint64_t ExternalErasures(const void*) const override
		{
			++const_cast<RecordingDemand*>(this)->erasureQueries;
			return erasures;
		}

		bool LastDeclares(VpSkeleton::ProductId p) const
		{
			if (declarations.empty())
				return false;
			for (const VpSkeleton::ConsumerDecl& d : declarations.back().consumers)
				for (size_t k = 0; k < d.count; ++k)
					if (d.consumes[k].product == p)
						return true;
			return false;
		}
	};

	struct EmptyTdProducts : public TdV2::ITdSharedProducts
	{
		bool ReadP15(uint64_t, QualityPattern::Record&, bool&) override { return false; }
		bool ReadP16(uint64_t, VpUnit::CodingEvidence::SummaryEntry&) override { return false; }
		bool ReadFocus(uint64_t, std::vector<uint8_t>&) override { return false; }
		bool ReadFace(uint64_t, std::vector<uint8_t>&) override { return false; }
	};

	struct FallbackRecorder
	{
		unsigned long long totalCalls = 0;
		std::map<std::string, FallbackCatalog::Decision> latest;

		FastObjectHostConnection::FallbackSync Sink()
		{
			return [this](const FallbackCatalog::Decision& d)
			{
				++totalCalls;
				latest[d.id] = d;
			};
		}

		bool IsEngaged(const char* id) const
		{
			const auto it = latest.find(id);
			return it != latest.end() && it->second.engaged;
		}

		bool AnyEngaged() const
		{
			for (const auto& kv : latest)
				if (kv.second.engaged)
					return true;
			return false;
		}
	};

	uint64_t FastObjectsDeclaredVramBytes()
	{
		const VpSkeleton::VramUsers::Snapshot snap = VpSkeleton::VramUsers::Instance().Take();
		for (const auto& kv : snap.heldById)
			if (kv.first == VpSkeleton::kUserFastObjects)
				return kv.second;
		return 0u;
	}

	FastObjectTrack MakeValidLinearTrack(uint32_t id, float cx, float cy, float vx, float vy,
		float radiusPx, float confidence)
	{
		FastObjectTrack trk;
		trk.id = id;
		trk.type = TrajectoryType::LinearGlide;
		trk.state = ValidityState::Valid;
		trk.cx = cx;
		trk.cy = cy;
		trk.vx = vx;
		trk.vy = vy;
		trk.pairSeconds = 1.0f / 60.0f;
		trk.radiusPx = radiusPx;
		trk.confidence = confidence;
		trk.positionMeasured = true;
		trk.posSigmaPx = 1.0f;
		trk.disocclusionCapsule.x0 = cx;
		trk.disocclusionCapsule.y0 = cy;
		trk.disocclusionCapsule.x1 = cx + vx;
		trk.disocclusionCapsule.y1 = cy + vy;
		trk.disocclusionCapsule.radiusPx = radiusPx + 2.0f;
		return trk;
	}

	FastObjectHostConnection::Frame MakeHostFrame(const VpvRenderer::Fields* settings, bool original,
		const void* host, uint64_t seq, Vpv::Skeleton::IExternalDemand* demand,
		FastObjectHostConnection::FallbackSync sink)
	{
		FastObjectHostConnection::Frame f;
		f.settings = settings;
		f.originalPathway = original;
		f.host = host;
		f.seq = seq;
		f.sourceWidth = 1920;
		f.sourceHeight = 1080;
		f.sourceBits = 10;
		f.timestampSec = static_cast<double>(seq) / 60.0;
		f.dtFromPrevSec = 1.0 / 60.0;
		f.demand = demand;
		f.syncFallback = std::move(sink);
		return f;
	}

	size_t CountNonZeroCells(const TdV2::CellMask& mask)
	{
		size_t n = 0;
		for (uint8_t v : mask.cells)
			if (v != 0u)
				++n;
		return n;
	}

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
			std::string devName;
			const HRESULT hr = ExtendedRangeGpuProbe::CreateTestD3d11Device(
				0, levels, 2, &dev, &got, &ctx, &devName);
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
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
			for (;;)
			{
				const HRESULT hr = ctx->GetData(q.Get(), &done, sizeof(done), 0);
				if (hr == S_OK)
					break;
				Assert::IsTrue(hr == S_FALSE && std::chrono::steady_clock::now() < deadline,
					L"SimulateEndOfFramePresent D3D11 event query failed or timed out");
				std::this_thread::yield();
			}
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
		TEST_METHOD(SettingsDefaultOffAndOriginalPathwayContract)
		{
			VpvRenderer::Fields def;
			Assert::IsFalse(def.fastObjects, L"fast_objects must default to OFF");
			Assert::IsFalse(def.pipelineOriginalPathway);

			const Config cfgDef = ConfigFromSettings(def);
			Assert::IsFalse(cfgDef.enabled, L"ConfigFromSettings must keep fast objects disabled by default");
			Assert::IsFalse(cfgDef.originalPathway);
			Assert::AreEqual(kDefaultStormCeiling, cfgDef.stormCeiling);

			VpvRenderer::Fields onVpv = def;
			onVpv.fastObjects = true;
			onVpv.fastObjectStormCeiling = 6;
			const Config cfgOn = ConfigFromSettings(onVpv);
			Assert::IsTrue(cfgOn.enabled, L"VP-V pathway with fast_objects: on must enable tracker config");
			Assert::IsFalse(cfgOn.originalPathway);
			Assert::AreEqual(6u, cfgOn.stormCeiling);

			// Original pathway MUST force fast objects OFF even when fast_objects == on.
			VpvRenderer::Fields onOrig = onVpv;
			onOrig.pipelineOriginalPathway = true;
			const Config cfgOrig = ConfigFromSettings(onOrig);
			Assert::IsFalse(cfgOrig.enabled, L"Original pathway must force fast objects OFF");
			Assert::IsTrue(cfgOrig.originalPathway);

			// Storm ceiling bounds: [1, kMaxBlobs].
			VpvRenderer::Fields lowClamp = onVpv;
			lowClamp.fastObjectStormCeiling = 0;
			Assert::AreEqual(1u, ConfigFromSettings(lowClamp).stormCeiling);
			lowClamp.fastObjectStormCeiling = -12;
			Assert::AreEqual(1u, ConfigFromSettings(lowClamp).stormCeiling);

			VpvRenderer::Fields highClamp = onVpv;
			highClamp.fastObjectStormCeiling = static_cast<int>(kMaxBlobs) + 99;
			Assert::AreEqual(kMaxBlobs, ConfigFromSettings(highClamp).stormCeiling);
		}

		TEST_METHOD(OffAndOriginalPathwayZeroFootprintWithActiveNegativeControl)
		{
			FastObjectHostConnection hostConn;
			RecordingDemand demand;
			FallbackRecorder fb;
			FastObjectTrackSet ts;

			// 1) Default settings (fast_objects: off) on VP-V.
			VpvRenderer::Fields offFields;
			hostConn.OnFrame(MakeHostFrame(&offFields, false, HostKeyA(), 1u, &demand, fb.Sink()));
			Assert::IsFalse(hostConn.Active(), L"OFF must stay inactive");
			Assert::AreEqual(size_t(0), hostConn.AllocatedVramBytes(), L"OFF must allocate 0 B VRAM");
			Assert::AreEqual(uint64_t(0), FastObjectsDeclaredVramBytes(), L"OFF must declare 0 B in VramUsers");
			Assert::AreEqual(0ull, demand.TotalCalls(), L"OFF must make 0 Skeleton demand calls");
			Assert::AreEqual(0ull, fb.totalCalls, L"OFF must emit 0 fallback callbacks");
			Assert::IsTrue(hostConn.StatusShown().empty(), L"OFF must publish empty Ctrl+I status");
			Assert::IsFalse(hostConn.LatestTrackSet(ts));
			Assert::IsFalse(hostConn.TrackSetForFrame(1u, ts));

			// 2) Null settings pointer must exit immediately with zero footprint.
			hostConn.OnFrame(MakeHostFrame(nullptr, false, HostKeyA(), 2u, &demand, fb.Sink()));
			Assert::IsFalse(hostConn.Active());
			Assert::AreEqual(0ull, demand.TotalCalls());
			Assert::AreEqual(0ull, fb.totalCalls);

			// 3) Original pathway with fast_objects: on must ALSO exit immediately with zero footprint.
			VpvRenderer::Fields onFields;
			onFields.fastObjects = true;
			hostConn.OnFrame(MakeHostFrame(&onFields, true, HostKeyA(), 3u, &demand, fb.Sink()));
			Assert::IsFalse(hostConn.Active(), L"Original pathway must stay inactive even with fast_objects: on");
			Assert::AreEqual(size_t(0), hostConn.AllocatedVramBytes());
			Assert::AreEqual(uint64_t(0), FastObjectsDeclaredVramBytes());
			Assert::AreEqual(0ull, demand.TotalCalls(), L"Original pathway must make 0 Skeleton demand calls");
			Assert::AreEqual(0ull, fb.totalCalls, L"Original pathway must emit 0 fallback callbacks");
			Assert::IsTrue(hostConn.StatusShown().empty(), L"Original pathway must publish empty status");

			// 4) Negative control on the EXACT same host/demand: enable on VP-V -> every observable moves!
			hostConn.OnFrame(MakeHostFrame(&onFields, false, HostKeyA(), 4u, &demand, fb.Sink()));
			Assert::IsTrue(hostConn.Active(), L"Negative control: VP-V + fast_objects: on must activate");
			Assert::AreEqual(1ull, demand.setRaising, L"Negative control: must declare raising Skeleton demand");
			Assert::IsTrue(demand.registered[HostKeyA()]);
			Assert::AreEqual(size_t(1), demand.declarations.back().consumers.size());
			Assert::AreEqual(static_cast<unsigned int>(FastObjectHostConnection::kConsumerId),
				static_cast<unsigned int>(demand.declarations.back().consumers[0].id));
			Assert::IsTrue(demand.LastDeclares(VpSkeleton::kP1HalfLuma));
			Assert::IsTrue(demand.LastDeclares(VpSkeleton::kP4SourceStats));
			Assert::IsTrue(demand.LastDeclares(VpSkeleton::kP7CameraFit));
			Assert::IsTrue(demand.LastDeclares(VpSkeleton::kP8CameraLabels));
			Assert::IsTrue(demand.LastDeclares(VpSkeleton::kP9CameraSmoothed));
			Assert::IsTrue(demand.LastDeclares(VpSkeleton::kP10gGrainLevel));
			Assert::IsFalse(hostConn.StatusShown().empty(), L"Negative control: active host must publish status");
			Assert::IsTrue(fb.totalCalls > 0ull, L"Negative control: active host must sync fallbacks");
			Assert::IsTrue(fb.IsEngaged(kFallbackGpuId), L"Rule 4: null D3D11 device must surface visible fallback");

			hostConn.Release(fb.Sink());
			Assert::IsFalse(hostConn.Active());
			Assert::AreEqual(size_t(0), hostConn.AllocatedVramBytes());
			Assert::AreEqual(uint64_t(0), FastObjectsDeclaredVramBytes());
			Assert::IsFalse(demand.registered[HostKeyA()]);
			Assert::IsTrue(hostConn.StatusShown().empty());
			Assert::IsFalse(fb.AnyEngaged(), L"Release must release every previously engaged fallback");
		}

		TEST_METHOD(LiveOnSettingsAppliedAndFullTeardownTransitions)
		{
			FastObjectHostConnection hostConn;
			RecordingDemand demand;
			FallbackRecorder fb;

			VpvRenderer::Fields onFields;
			onFields.fastObjects = true;
			VpvRenderer::Fields offFields;
			offFields.fastObjects = false;

			// Calling OnSettingsApplied while already inactive must be a silent no-op.
			hostConn.OnSettingsApplied(&offFields, false, fb.Sink());
			hostConn.OnSettingsApplied(&onFields, true, fb.Sink());
			Assert::AreEqual(0ull, demand.TotalCalls());
			Assert::AreEqual(0ull, fb.totalCalls);

			// Transition 1: Active -> OnSettingsApplied(on -> off).
			hostConn.OnFrame(MakeHostFrame(&onFields, false, HostKeyA(), 10u, &demand, fb.Sink()));
			Assert::IsTrue(hostConn.Active());
			Assert::AreEqual(1ull, demand.setRaising);
			Assert::IsTrue(fb.IsEngaged(kFallbackGpuId));

			// Still-on VP-V OnSettingsApplied must keep active state intact.
			hostConn.OnSettingsApplied(&onFields, false, fb.Sink());
			Assert::IsTrue(hostConn.Active());
			Assert::AreEqual(0ull, demand.clears);

			// Switch on -> off via OnSettingsApplied (idle/paused seam).
			hostConn.OnSettingsApplied(&offFields, false, fb.Sink());
			Assert::IsFalse(hostConn.Active(), L"OnSettingsApplied(off) must tear down immediately");
			Assert::AreEqual(size_t(0), hostConn.AllocatedVramBytes());
			Assert::AreEqual(uint64_t(0), FastObjectsDeclaredVramBytes());
			Assert::AreEqual(1ull, demand.clears);
			Assert::IsFalse(demand.registered[HostKeyA()]);
			Assert::IsTrue(hostConn.StatusShown().empty());
			Assert::IsFalse(fb.AnyEngaged(), L"OnSettingsApplied(off) must release all fallbacks");

			// Transition 2: Active -> OnSettingsApplied(VP-V -> Original).
			hostConn.OnFrame(MakeHostFrame(&onFields, false, HostKeyA(), 11u, &demand, fb.Sink()));
			Assert::IsTrue(hostConn.Active());
			Assert::AreEqual(2ull, demand.setRaising);
			hostConn.OnSettingsApplied(&onFields, true, fb.Sink());
			Assert::IsFalse(hostConn.Active(), L"OnSettingsApplied(Original) must tear down immediately");
			Assert::AreEqual(2ull, demand.clears);
			Assert::IsFalse(demand.registered[HostKeyA()]);
			Assert::IsTrue(hostConn.StatusShown().empty());
			Assert::IsFalse(fb.AnyEngaged());

			// Transition 3: Active -> live OnFrame(on -> off).
			hostConn.OnFrame(MakeHostFrame(&onFields, false, HostKeyA(), 12u, &demand, fb.Sink()));
			Assert::IsTrue(hostConn.Active());
			hostConn.OnFrame(MakeHostFrame(&offFields, false, HostKeyA(), 13u, &demand, fb.Sink()));
			Assert::IsFalse(hostConn.Active(), L"Live OnFrame(off) must tear down");
			Assert::AreEqual(3ull, demand.clears);
			Assert::IsTrue(hostConn.StatusShown().empty());
			Assert::IsFalse(fb.AnyEngaged());

			// Transition 4: Active -> live OnFrame(VP-V -> Original).
			hostConn.OnFrame(MakeHostFrame(&onFields, false, HostKeyA(), 14u, &demand, fb.Sink()));
			Assert::IsTrue(hostConn.Active());
			hostConn.OnFrame(MakeHostFrame(&onFields, true, HostKeyA(), 15u, &demand, fb.Sink()));
			Assert::IsFalse(hostConn.Active(), L"Live OnFrame(Original) must tear down");
			Assert::AreEqual(4ull, demand.clears);
			Assert::IsTrue(hostConn.StatusShown().empty());
			Assert::IsFalse(fb.AnyEngaged());

			// Transition 5: External erasure re-declaration + Release() idempotence.
			hostConn.OnFrame(MakeHostFrame(&onFields, false, HostKeyA(), 16u, &demand, fb.Sink()));
			const unsigned long long raisesBeforeErase = demand.setRaising;
			demand.erasures += 1u;
			hostConn.OnFrame(MakeHostFrame(&onFields, false, HostKeyA(), 17u, &demand, fb.Sink()));
			Assert::AreEqual(raisesBeforeErase + 1ull, demand.setRaising,
				L"Skeleton external erasure bump must trigger re-declaration on next frame");

			const unsigned long long clearsBeforeRelease = demand.clears;
			hostConn.Release(fb.Sink());
			Assert::IsFalse(hostConn.Active());
			Assert::AreEqual(clearsBeforeRelease + 1ull, demand.clears);
			Assert::IsFalse(fb.AnyEngaged());
			// Second Release() must be idempotent (zero extra clears).
			hostConn.Release(fb.Sink());
			Assert::AreEqual(clearsBeforeRelease + 1ull, demand.clears);

			// Transition 6: Missing Skeleton host must surface Rule 4 fallback visibly and tear down cleanly.
			hostConn.OnFrame(MakeHostFrame(&onFields, false, nullptr, 18u, nullptr, fb.Sink()));
			Assert::IsTrue(hostConn.Active());
			Assert::IsTrue(hostConn.StatusShown().find("skeleton unavailable") != std::string::npos,
				L"Rule 4: missing skeleton must be visible in Ctrl+I status");
			Assert::IsTrue(fb.IsEngaged(kFallbackAsyncId),
				L"Rule 4: missing skeleton must engage kFallbackAsyncId visibly");
			hostConn.Release(fb.Sink());
			Assert::IsFalse(hostConn.Active());
			Assert::IsFalse(fb.AnyEngaged());
		}

		TEST_METHOD(PopulateInterpolatorEnforcesIsMeasuredValidOnlyWithNegativeControls)
		{
			// Negative controls: Predicted, Uncertain, Coasting, Invalid, Clutter, and Valid+kCausalMode MUST NEVER be injected!
			{
				FastObjectTrackSet nonValid;
				nonValid.hasFrame = true;
				nonValid.frameIndex = 42u;
				nonValid.count = 6u;

				nonValid.tracks[0] = MakeValidLinearTrack(1u, 100.0f, 100.0f, 20.0f, 0.0f, 6.0f, 0.95f);
				nonValid.tracks[0].state = ValidityState::Predicted;

				nonValid.tracks[1] = MakeValidLinearTrack(2u, 200.0f, 100.0f, 20.0f, 0.0f, 6.0f, 0.95f);
				nonValid.tracks[1].state = ValidityState::Uncertain;

				nonValid.tracks[2] = MakeValidLinearTrack(3u, 300.0f, 100.0f, 20.0f, 0.0f, 6.0f, 0.95f);
				nonValid.tracks[2].state = ValidityState::Coasting;

				nonValid.tracks[3] = MakeValidLinearTrack(4u, 400.0f, 100.0f, 20.0f, 0.0f, 6.0f, 0.95f);
				nonValid.tracks[3].state = ValidityState::Invalid;

				nonValid.tracks[4] = MakeValidLinearTrack(5u, 500.0f, 100.0f, 20.0f, 0.0f, 6.0f, 0.95f);
				nonValid.tracks[4].type = TrajectoryType::Clutter;
				nonValid.tracks[4].state = ValidityState::Invalid;

				nonValid.tracks[5] = MakeValidLinearTrack(6u, 600.0f, 100.0f, 20.0f, 0.0f, 6.0f, 0.95f);
				nonValid.tracks[5].state = ValidityState::Valid;
				nonValid.tracks[5].flags |= TrackFlags::kCausalMode;

				Interpolator::Motion motion;
				motion.fastObjectCount = 3; // verify stale count is always cleared
				Vpv::MotionHost::PopulateInterpolatorFastObjects(&nonValid, 0.5f, motion, 42u);
				Assert::AreEqual(0, motion.fastObjectCount,
					L"Predicted, Uncertain, Coasting, Invalid, Clutter, and causal tracks must NEVER enter Interpolator::Motion");

				// Same-input positive control: clearing kCausalMode on track[5] makes it measured-valid -> injected!
				nonValid.tracks[5].flags &= ~TrackFlags::kCausalMode;
				Vpv::MotionHost::PopulateInterpolatorFastObjects(&nonValid, 0.5f, motion, 42u);
				Assert::AreEqual(1, motion.fastObjectCount,
					L"Positive control: promoting track[5] to non-causal Valid must inject exactly 1 region");
				Assert::AreEqual(610.0f, motion.fastObjects[0].posX, 1e-4f);
				Assert::AreEqual(100.0f, motion.fastObjects[0].posY, 1e-4f);
				Assert::AreEqual(-10.0f, motion.fastObjects[0].toPrevX, 1e-4f);
				Assert::AreEqual(10.0f, motion.fastObjects[0].toNextX, 1e-4f);
				Assert::AreEqual(600.0f, motion.fastObjects[0].p0X, 1e-4f);
				Assert::AreEqual(620.0f, motion.fastObjects[0].p1X, 1e-4f);
				Assert::AreEqual(8.0f, motion.fastObjects[0].capRadiusPx, 1e-4f);
			}

			// Ballistic & Impulse exact trajectory evaluation parity with EvaluateTrackPosition.
			{
				FastObjectTrackSet curved;
				curved.hasFrame = true;
				curved.frameIndex = 77u;
				curved.count = 2u;

				// Ballistic track with gravity ay = 1080 px/s^2 over dt = 1/30 s.
				FastObjectTrack bal = MakeValidLinearTrack(10u, 300.0f, 400.0f, 30.0f, -12.0f, 5.0f, 0.90f);
				bal.type = TrajectoryType::Ballistic;
				bal.pairSeconds = 1.0f / 30.0f;
				bal.ay = 1080.0f;
				curved.tracks[0] = bal;

				// Impulse track bouncing at tau = 0.4, vertex (520, 220).
				FastObjectTrack imp = MakeValidLinearTrack(11u, 500.0f, 200.0f, 40.0f, -10.0f, 4.0f, 0.85f);
				imp.type = TrajectoryType::Impulse;
				imp.hasImpulse = true;
				imp.impulseTau = 0.4f;
				imp.impulseX = 520.0f;
				imp.impulseY = 220.0f;
				curved.tracks[1] = imp;

				const float phase = 0.25f;
				Interpolator::Motion motion;
				Vpv::MotionHost::PopulateInterpolatorFastObjects(&curved, phase, motion, 77u);
				Assert::AreEqual(2, motion.fastObjectCount);

				float expX = 0.0f, expY = 0.0f;
				EvaluateTrackPosition(bal, phase, expX, expY);
				Assert::AreEqual(expX, motion.fastObjects[0].posX, 1e-4f);
				Assert::AreEqual(expY, motion.fastObjects[0].posY, 1e-4f);
				Assert::AreEqual(bal.cx - expX, motion.fastObjects[0].toPrevX, 1e-4f);
				Assert::AreEqual(bal.cy - expY, motion.fastObjects[0].toPrevY, 1e-4f);
				Assert::AreEqual((bal.cx + bal.vx) - expX, motion.fastObjects[0].toNextX, 1e-4f);
				Assert::AreEqual((bal.cy + bal.vy) - expY, motion.fastObjects[0].toNextY, 1e-4f);

				EvaluateTrackPosition(imp, phase, expX, expY);
				Assert::AreEqual(expX, motion.fastObjects[1].posX, 1e-4f);
				Assert::AreEqual(expY, motion.fastObjects[1].posY, 1e-4f);
			}

			// NaN / Inf / negative radius guards.
			{
				const float kNan = std::numeric_limits<float>::quiet_NaN();
				const float kInf = std::numeric_limits<float>::infinity();
				FastObjectTrackSet bad;
				bad.hasFrame = true;
				bad.frameIndex = 88u;
				bad.count = 6u;
				for (uint32_t i = 0; i < bad.count; ++i)
					bad.tracks[i] = MakeValidLinearTrack(100u + i, 100.0f, 100.0f, 10.0f, 0.0f, 5.0f, 0.9f);
				bad.tracks[0].cx = kNan;
				bad.tracks[1].cy = kInf;
				bad.tracks[2].vx = kNan;
				bad.tracks[3].radiusPx = -2.0f;
				bad.tracks[4].confidence = kNan;
				bad.tracks[5].radiusPx = kInf;

				Interpolator::Motion motion;
				Vpv::MotionHost::PopulateInterpolatorFastObjects(&bad, 0.5f, motion, 88u);
				Assert::AreEqual(0, motion.fastObjectCount, L"Non-finite or negative-radius tracks must be rejected");
			}

			// Top-kMaxFastObjects selection by confidence when > 4 valid tracks exist.
			{
				FastObjectTrackSet many;
				many.hasFrame = true;
				many.frameIndex = 99u;
				many.count = 6u;
				const float confs[6] = { 0.40f, 0.92f, 0.55f, 0.88f, 0.97f, 0.76f };
				for (uint32_t i = 0; i < 6u; ++i)
					many.tracks[i] = MakeValidLinearTrack(200u + i, 100.0f * static_cast<float>(i + 1u), 200.0f, 12.0f, 0.0f, 5.0f, confs[i]);

				Interpolator::Motion motion;
				Vpv::MotionHost::PopulateInterpolatorFastObjects(&many, 0.0f, motion, 99u);
				Assert::AreEqual(Interpolator::Motion::kMaxFastObjects, motion.fastObjectCount);
				// Expected winners: indices 1 (x=200, c=0.92), 3 (x=400, c=0.88), 4 (x=500, c=0.97), 5 (x=600, c=0.76).
				// Rejected: index 0 (x=100, c=0.40) and index 2 (x=300, c=0.55).
				for (int k = 0; k < motion.fastObjectCount; ++k)
				{
					Assert::IsTrue(motion.fastObjects[k].p0X != 100.0f && motion.fastObjects[k].p0X != 300.0f,
						L"Lowest-confidence tracks must be displaced when exceeding kMaxFastObjects");
				}
			}
		}

		TEST_METHOD(ExactFrameIndexMatchGuardNeverBorrowsStaleFrame)
		{
			FastObjectTrackSet set;
			set.hasFrame = true;
			set.frameIndex = 100u;
			set.count = 1u;
			set.tracks[0] = MakeValidLinearTrack(1u, 640.0f, 360.0f, 24.0f, -6.0f, 6.0f, 0.95f);

			// 1) PopulateInterpolatorFastObjects must NEVER borrow stale frame N-1 or future N+1.
			Interpolator::Motion motion;
			Vpv::MotionHost::PopulateInterpolatorFastObjects(&set, 0.5f, motion, /*expectedFrameIndex=*/101u);
			Assert::AreEqual(0, motion.fastObjectCount, L"Interpolator must never borrow stale frame N-1");

			Vpv::MotionHost::PopulateInterpolatorFastObjects(&set, 0.5f, motion, /*expectedFrameIndex=*/99u);
			Assert::AreEqual(0, motion.fastObjectCount, L"Interpolator must never borrow mismatched frame N+1");

			set.hasFrame = false;
			Vpv::MotionHost::PopulateInterpolatorFastObjects(&set, 0.5f, motion, /*expectedFrameIndex=*/100u);
			Assert::AreEqual(0, motion.fastObjectCount, L"hasFrame == false must yield 0 regions");
			set.hasFrame = true;

			// Positive control: exact match succeeds.
			Vpv::MotionHost::PopulateInterpolatorFastObjects(&set, 0.5f, motion, /*expectedFrameIndex=*/100u);
			Assert::AreEqual(1, motion.fastObjectCount, L"Positive control: exact frameIndex match must populate");

			// 2) FastObjectHostConnection::TrackSetForFrame rejects frame 0 and mismatched frames.
			FastObjectHostConnection hostConn;
			RecordingDemand demand;
			FallbackRecorder fb;
			VpvRenderer::Fields onFields;
			onFields.fastObjects = true;
			hostConn.OnFrame(MakeHostFrame(&onFields, false, HostKeyB(), 50u, &demand, fb.Sink()));
			FastObjectTrackSet out;
			Assert::IsFalse(hostConn.TrackSetForFrame(0u, out));
			Assert::IsFalse(hostConn.TrackSetForFrame(49u, out), L"Must never borrow stale N-1 snapshot");
			hostConn.Release(fb.Sink());

			// 3) TdHostConnection must NEVER rasterize stale frame N-1 tracks onto frame N.
			TdV2::TdHostConnection td;
			RecordingDemand tdDemand;
			EmptyTdProducts tdProducts;
			VpvRenderer::Fields tdFields;
			tdFields.temporalDetail = "on";

			TdV2::TdHostConnection::Frame tdFrame;
			tdFrame.settings = &tdFields;
			tdFrame.originalPathway = false;
			tdFrame.host = HostKeyB();
			tdFrame.seq = 101u;
			tdFrame.width = 1920;
			tdFrame.height = 1080;
			tdFrame.timeUs = 101 * 16667;
			tdFrame.demand = &tdDemand;
			tdFrame.products = &tdProducts;
			tdFrame.fastObjects = &set; // frameIndex == 100 != seq 101!

			td.OnFrame(tdFrame);
			Assert::IsFalse(td.LastInput().hasFastObjectMask,
				L"TD must never rasterize stale N-1 fast-object tracks onto frame N");
			Assert::IsNull(td.LastInput().FastObjectMaskCells());

			// Same-input positive control: exact match frameIndex == 101 rasterizes protection mask!
			set.frameIndex = 101u;
			td.OnFrame(tdFrame);
			Assert::IsTrue(td.LastInput().hasFastObjectMask,
				L"Positive control: exact frameIndex match must rasterize TD protection mask");
			Assert::IsNotNull(td.LastInput().FastObjectMaskCells());
			Assert::IsTrue(CountNonZeroCells(td.LastInput().fastObjectMask) > 0u);
			td.Release();
		}

		TEST_METHOD(TdHostConnectionProtectableMaskRasterizationAndClutterNegativeControl)
		{
			TdV2::TdHostConnection td;
			RecordingDemand demand;
			EmptyTdProducts products;
			VpvRenderer::Fields fields;
			fields.temporalDetail = "on";

			auto runWithTrack = [&](uint64_t seq, const FastObjectTrack& trk)
			{
				FastObjectTrackSet set;
				set.hasFrame = true;
				set.frameIndex = seq;
				set.count = 1u;
				set.tracks[0] = trk;

				TdV2::TdHostConnection::Frame f;
				f.settings = &fields;
				f.originalPathway = false;
				f.host = HostKeyA();
				f.seq = seq;
				f.width = 1920;
				f.height = 1080;
				f.timeUs = static_cast<int64_t>(seq) * 16667;
				f.demand = &demand;
				f.products = &products;
				f.fastObjects = &set;
				td.OnFrame(f);
			};

			// Positive controls: EVERY protectable state (Valid, Predicted, Uncertain, Coasting) must protect ball cells!
			const ValidityState protectableStates[4] = {
				ValidityState::Valid,
				ValidityState::Predicted,
				ValidityState::Uncertain,
				ValidityState::Coasting
			};
			const int cellEdge = static_cast<int>(QualityPattern::kBlockGridCellEdge);
			const float ballX = 640.0f;
			const float ballY = 360.0f;
			const int expectedCellX = static_cast<int>(ballX) / cellEdge;
			const int expectedCellY = static_cast<int>(ballY) / cellEdge;

			for (int i = 0; i < 4; ++i)
			{
				FastObjectTrack trk = MakeValidLinearTrack(static_cast<uint32_t>(i + 1), ballX, ballY, 32.0f, 0.0f, 6.0f, 0.7f);
				trk.state = protectableStates[i];
				if (protectableStates[i] != ValidityState::Valid)
					trk.disocclusionCapsule = Capsule{}; // non-Valid tracks carry no swept capsule (zero-vector contract)
				Assert::IsTrue(IsProtectableTrack(trk));

				runWithTrack(static_cast<uint64_t>(200 + i), trk);
				Assert::IsTrue(td.LastInput().hasFastObjectMask,
					L"Valid/Predicted/Uncertain/Coasting tracks must produce TD protection mask");
				const TdV2::CellMask& mask = td.LastInput().fastObjectMask;
				Assert::IsTrue(mask.Valid());
				const size_t ballIdx = static_cast<size_t>(expectedCellY) * static_cast<size_t>(mask.cellsW) + static_cast<size_t>(expectedCellX);
				Assert::AreEqual(1, static_cast<int>(mask.cells[ballIdx]), L"Ball center cell must be protected");
				Assert::AreEqual(0, static_cast<int>(mask.cells[0]), L"Far top-left background cell must stay unprotected");
				Assert::IsTrue(td.StandIns().IsActive(TdV2::StandInKind::FastObjectMaskActive),
					L"FastObjectMaskActive stand-in must be visibly engaged");
				Assert::IsTrue(td.StatusShown().find("fast objects:") != std::string::npos,
					L"TD Ctrl+I status must report protected fast-object cell count");
			}

			// Uncertainty dilation: larger posSigmaPx must protect strictly more cells around the ball.
			FastObjectTrack tight = MakeValidLinearTrack(10u, ballX, ballY, 0.0f, 0.0f, 4.0f, 0.6f);
			tight.state = ValidityState::Coasting;
			tight.disocclusionCapsule = Capsule{};
			tight.posSigmaPx = 0.0f;
			runWithTrack(210u, tight);
			const size_t tightCells = CountNonZeroCells(td.LastInput().fastObjectMask);

			FastObjectTrack wide = tight;
			wide.posSigmaPx = 24.0f; // 3*24 = 72 px extra dilation
			runWithTrack(211u, wide);
			const size_t wideCells = CountNonZeroCells(td.LastInput().fastObjectMask);
			Assert::IsTrue(wideCells > tightCells,
				L"Larger position uncertainty posSigmaPx must expand TD protection footprint");

			// Negative controls: Clutter (even if state == Valid!) and Invalid MUST NEVER be protected!
			FastObjectTrack clutter = MakeValidLinearTrack(20u, ballX, ballY, 20.0f, 0.0f, 6.0f, 0.9f);
			clutter.type = TrajectoryType::Clutter;
			clutter.state = ValidityState::Valid;
			Assert::IsFalse(IsProtectableTrack(clutter));
			runWithTrack(220u, clutter);
			Assert::IsFalse(td.LastInput().hasFastObjectMask, L"Clutter must NEVER generate TD protection mask");
			Assert::IsFalse(td.StandIns().IsActive(TdV2::StandInKind::FastObjectMaskActive));
			Assert::IsTrue(td.StatusShown().find("fast objects:") == std::string::npos);

			FastObjectTrack invalid = MakeValidLinearTrack(21u, ballX, ballY, 20.0f, 0.0f, 6.0f, 0.9f);
			invalid.state = ValidityState::Invalid;
			Assert::IsFalse(IsProtectableTrack(invalid));
			runWithTrack(221u, invalid);
			Assert::IsFalse(td.LastInput().hasFastObjectMask, L"Invalid tracks must NEVER generate TD protection mask");

			td.Release();
		}

		TEST_METHOD(TdHostConnectionCropOriginOffsetAndNonFiniteGeometryGuards)
		{
			RecordingDemand demand;
			EmptyTdProducts products;
			TdV2::TdHostConnection td;
			VpvRenderer::Fields fields;
			fields.temporalDetail = "on";

			const int cellEdge = static_cast<int>(QualityPattern::kBlockGridCellEdge);

			auto runCropped = [&](uint64_t seq, const FastObjectTrackSet& set,
				int deliveredW, int deliveredH, int sourceW, int sourceH, float cropOriginX, float cropOriginY)
			{
				TdV2::TdHostConnection::Frame f;
				f.settings = &fields;
				f.originalPathway = false;
				f.host = HostKeyA();
				f.seq = seq;
				f.width = deliveredW;
				f.height = deliveredH;
				f.sourceWidth = sourceW;
				f.sourceHeight = sourceH;
				f.cropOriginX = cropOriginX;
				f.cropOriginY = cropOriginY;
				f.timeUs = static_cast<int64_t>(seq) * 16667;
				f.demand = &demand;
				f.products = &products;
				f.fastObjects = &set;
				td.OnFrame(f);
			};

			// 1a) Crop-local delivered grid (sourceWidth/Height == 0): full-source ball at (640, 400) with crop origin (320, 160)
			//     must land at crop-relative (320, 240), NOT at un-offset (640, 400)!
			{
				FastObjectTrackSet set;
				set.hasFrame = true;
				set.frameIndex = 300u;
				set.count = 1u;
				set.tracks[0] = MakeValidLinearTrack(1u, 640.0f, 400.0f, 0.0f, 0.0f, 6.0f, 0.95f);
				set.tracks[0].posSigmaPx = 0.5f;

				runCropped(300u, set, 1280, 720, 0, 0, 320.0f, 160.0f);
				Assert::IsTrue(td.LastInput().hasFastObjectMask);
				const TdV2::CellMask& mask = td.LastInput().fastObjectMask;
				const int relCx = static_cast<int>(640.0f - 320.0f) / cellEdge;
				const int relCy = static_cast<int>(400.0f - 160.0f) / cellEdge;
				const int rawCx = static_cast<int>(640.0f) / cellEdge;
				const int rawCy = static_cast<int>(400.0f) / cellEdge;
				Assert::AreEqual(1, static_cast<int>(mask.cells[static_cast<size_t>(relCy) * mask.cellsW + relCx]),
					L"Crop-relative ball cell must be protected");
				Assert::AreEqual(0, static_cast<int>(mask.cells[static_cast<size_t>(rawCy) * mask.cellsW + rawCx]),
					L"Un-offset full-frame cell must NOT be protected when cropOrigin is non-zero");

				// 1b) Full-plane grid (SEAM-04, sourceWidth/Height = 1920x1080): full-source ball at (640, 400) stays at full-plane
				//     (640, 400) without premature crop subtraction (sliced at target remap time).
				runCropped(300u, set, 1280, 720, 1920, 1080, 320.0f, 160.0f);
				Assert::IsTrue(td.LastInput().hasFastObjectMask);
				const TdV2::CellMask& fullMask = td.LastInput().fastObjectMask;
				Assert::AreEqual(1, static_cast<int>(fullMask.cells[static_cast<size_t>(rawCy) * fullMask.cellsW + rawCx]),
					L"SEAM-04: full-plane grid keeps full-source ball at full-plane (640,400) without double offset");
				Assert::AreEqual(0, static_cast<int>(fullMask.cells[static_cast<size_t>(relCy) * fullMask.cellsW + relCx]),
					L"SEAM-04: full-plane grid must NOT subtract cropOrigin into (320,240)");

				// Negative control: ball sitting inside the cropped-out top-left bar (48, 48) -> 0 cells in delivered crop.
				FastObjectTrackSet outside;
				outside.hasFrame = true;
				outside.frameIndex = 301u;
				outside.count = 1u;
				outside.tracks[0] = MakeValidLinearTrack(2u, 48.0f, 48.0f, 0.0f, 0.0f, 5.0f, 0.9f);
				outside.tracks[0].posSigmaPx = 0.5f;
				runCropped(301u, outside, 1280, 720, 0, 0, 320.0f, 160.0f);
				Assert::IsFalse(td.LastInput().hasFastObjectMask,
					L"Ball entirely outside active crop must mark 0 cells inside delivered crop");
			}

			// 2) NaN / Inf geometry guards: non-finite core track fields must be cleanly skipped with zero crash.
			{
				const float kNan = std::numeric_limits<float>::quiet_NaN();
				const float kInf = std::numeric_limits<float>::infinity();
				FastObjectTrackSet nanSet;
				nanSet.hasFrame = true;
				nanSet.frameIndex = 310u;
				nanSet.count = 5u;
				for (uint32_t i = 0; i < nanSet.count; ++i)
					nanSet.tracks[i] = MakeValidLinearTrack(50u + i, 500.0f, 300.0f, 0.0f, 0.0f, 6.0f, 0.9f);
				nanSet.tracks[0].cx = kNan;
				nanSet.tracks[1].cy = kInf;
				nanSet.tracks[2].radiusPx = kNan;
				nanSet.tracks[3].posSigmaPx = kInf;
				nanSet.tracks[4].hasImpulse = true;
				nanSet.tracks[4].impulseX = kNan;
				nanSet.tracks[4].impulseY = 250.0f;

				runCropped(310u, nanSet, 1920, 1080, 1920, 1080, 0.0f, 0.0f);
				Assert::IsFalse(td.LastInput().hasFastObjectMask,
					L"All tracks with non-finite core/impulse geometry must be safely skipped");
			}

			// 3) Track with valid disc + NaN capsule ignores bad capsule safely and still protects valid ball disc;
			//    NaN cropOrigin falls back cleanly to 0.0f.
			{
				const float kNan = std::numeric_limits<float>::quiet_NaN();
				FastObjectTrackSet partial;
				partial.hasFrame = true;
				partial.frameIndex = 311u;
				partial.count = 1u;
				partial.tracks[0] = MakeValidLinearTrack(60u, 320.0f, 240.0f, 0.0f, 0.0f, 6.0f, 0.9f);
				partial.tracks[0].disocclusionCapsule.x1 = kNan;

				runCropped(311u, partial, 1920, 1080, 0, 0, kNan, kNan);
				Assert::IsTrue(td.LastInput().hasFastObjectMask,
					L"Valid ball disc must still be protected when capsule or cropOrigin is NaN");
				const TdV2::CellMask& mask = td.LastInput().fastObjectMask;
				const int cx = 320 / cellEdge;
				const int cy = 240 / cellEdge;
				Assert::AreEqual(1, static_cast<int>(mask.cells[static_cast<size_t>(cy) * mask.cellsW + cx]));
			}

			td.Release();
		}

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

		BEGIN_TEST_METHOD_ATTRIBUTE(Step5BHostSweptMaskVramAccountingAbandonDeviceAndOriginalZeroCost)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Step5BHostSweptMaskVramAccountingAbandonDeviceAndOriginalZeroCost)
		{
			ComPtr<ID3D11Device> dev1, dev2;
			ComPtr<ID3D11DeviceContext> ctx1, ctx2;
			Assert::IsTrue(CreateWarpDevice(dev1, ctx1), L"Primary WARP device must initialize");
			Assert::IsTrue(CreateWarpDevice(dev2, ctx2), L"Secondary WARP device for T3-10 AbandonDevice check must initialize");

			// 1) OriginalPathway and fastObjects=false negative controls: 0 bytes, 0 demand calls, null swept mask SRV.
			{
				RecordingDemand rec;
				VpvRenderer::Fields origSettings;
				origSettings.fastObjects = true;
				origSettings.pipelineOriginalPathway = true;

				FastObjectHostConnection origConn;
				FastObjectHostConnection::Frame fOrig = MakeHostFrame(&origSettings, true, HostKeyA(), 1u, &rec, {});
				fOrig.device = dev1.Get();
				fOrig.context = ctx1.Get();
				origConn.OnFrame(fOrig);

				ID3D11ShaderResourceView* origSrv = nullptr;
				ID3D11Texture2D* origTex = nullptr;
				Assert::IsFalse(origConn.BuildTdSweptMaskForFrame(ctx1.Get(), 1u, 1920, 1080, 0.0f, 0.0f, origSrv, &origTex),
					L"OriginalPathway must refuse swept-mask build without initializing GPU");
				Assert::IsNull(origSrv, L"OriginalPathway must emit null swept mask SRV with 0 GPU dispatches");
				Assert::IsNull(origTex);
				Assert::AreEqual(0ull, rec.TotalCalls(), L"OriginalPathway must make 0 external demand calls");
				Assert::AreEqual(0ull, FastObjectsDeclaredVramBytes(), L"OriginalPathway must hold 0 B in VramUsers");
			}

			// 2) Active D3D11 WARP run -> BuildTdSweptMaskForFrame emits shared R8_UNORM SRV, accounts VRAM,
			//    refuses frame-mismatched queries, and survives T3-10 device switch via AbandonDevice.
			const int srcW = 640, srcH = 360;
			const double dt = 1.0 / 60.0;
			MockExternalDemand demand;
			for (uint64_t seq = 1; seq <= 14; ++seq)
			{
				const double t = static_cast<double>(seq - 1);
				demand.SetFrame(seq, MakeSyntheticFrame(seq, srcW, srcH, dt, true, 120.0 + 14.0 * t, 180.0, 4.5, 14.0, 0.0, true, false));
			}
			demand.SetHighestSealed(14u);

			VpvRenderer::Fields settings;
			settings.fastObjects = true;
			int hostKey = 0;
			FastObjectHostConnection conn;
			uint64_t lockedSeq = 0u;
			ID3D11ShaderResourceView* builtSrv = nullptr;
			ID3D11Texture2D* builtTex = nullptr;

			for (uint64_t seq = 1; seq <= 11; ++seq)
			{
				demand.PublishWindow(seq, 3u);
				FastObjectHostConnection::Frame f;
				f.settings = &settings; f.host = &hostKey; f.seq = seq; f.nextSeq = seq + 1u;
				f.sourceWidth = srcW; f.sourceHeight = srcH; f.sourceBits = 10;
				f.timestampSec = static_cast<double>(seq) * dt; f.dtFromPrevSec = dt;
				f.resyncGeneration = 1u; f.pairVectorsValid = true;
				f.device = dev1.Get(); f.context = ctx1.Get(); f.demand = &demand;
				f.windowBoard = demand.WindowBoardOf(&hostKey);
				conn.OnFrame(f);

				FastObjectTrackSet ts;
				if (conn.TrackSetForFrame(seq, ts) && ts.diag.validTracks > 0u)
				{
					lockedSeq = seq;
					const uint64_t vramBeforeMask = FastObjectsDeclaredVramBytes();
					Assert::IsTrue(vramBeforeMask >= 16832ull,
						L"Pre-mask VramUsers baseline must account for FastObjectGpu sparse buffers");
					Assert::IsTrue(conn.BuildTdSweptMaskForFrame(ctx1.Get(), seq, srcW, srcH, 0.0f, 0.0f, builtSrv, &builtTex));
					Assert::IsNotNull(builtSrv, L"Active locked frame must emit shared R8_UNORM swept-corridor mask SRV");
					Assert::IsNotNull(builtTex);
					Assert::IsTrue(conn.TdSweptMaskSrvForFrame(seq) == builtSrv);
					Assert::IsNull(conn.TdSweptMaskSrvForFrame(seq + 99u), L"Frame-mismatch query must never leak another frame's mask SRV");
					const uint64_t expectedMaskBytes = static_cast<uint64_t>((srcW / 16) * ((srcH + 15) / 16)) + 3104ull;
					Assert::AreEqual(vramBeforeMask + expectedMaskBytes, FastObjectsDeclaredVramBytes(),
						L"VramUsers must account for FastObjectGpu + exact swept corridor mask + SweptMaskCB bytes");
					break;
				}
				SimulateEndOfFramePresent(dev1.Get(), ctx1.Get());
			}
			Assert::IsTrue(lockedSeq > 0u, L"Live WARP host connection must lock synthetic ball and build GPU swept mask");

			// T3-10 device recreation: switching ID3D11Device* abandons old device COM pointers safely and re-inits on dev2.
			{
				const uint64_t nextFrame = lockedSeq + 1u;
				demand.PublishWindow(nextFrame, 2u);
				FastObjectHostConnection::Frame f2;
				f2.settings = &settings; f2.host = &hostKey; f2.seq = nextFrame; f2.nextSeq = nextFrame + 1u;
				f2.sourceWidth = srcW; f2.sourceHeight = srcH; f2.sourceBits = 10;
				f2.timestampSec = static_cast<double>(nextFrame) * dt; f2.dtFromPrevSec = dt;
				f2.resyncGeneration = 2u; f2.pairVectorsValid = true;
				f2.device = dev2.Get(); f2.context = ctx2.Get(); f2.demand = &demand;
				f2.windowBoard = demand.WindowBoardOf(&hostKey);
				conn.OnFrame(f2);
			}

			conn.Release();
			Assert::AreEqual(0ull, FastObjectsDeclaredVramBytes(), L"Release() must return VramUsers kUserFastObjects bytes to 0");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Step5BPopulateInterpolatorShutterCapsulesTwoLegImpulseAndCropOffset)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Step5BPopulateInterpolatorShutterCapsulesTwoLegImpulseAndCropOffset)
		{
			Assert::AreEqual(4, Interpolator::Motion::kMaxFastObjects, L"Interpolator::Motion::kMaxFastObjects preserves top-4 contract");

			FastObjectTrackSet ts;
			ts.hasFrame = true;
			ts.frameIndex = 300u;
			ts.count = 2u;

			// Track 0: Court-bounce Impulse with shutter blur streak.
			FastObjectTrack& imp = ts.tracks[0];
			imp = MakeValidLinearTrack(1u, 400.0f, 520.0f, 120.0f, -40.0f, 8.0f, 0.95f);
			imp.type = TrajectoryType::Impulse;
			imp.hasImpulse = true;
			imp.impulseTau = 0.5f;
			imp.impulseX = 460.0f;
			imp.impulseY = 600.0f;
			imp.streakLenPx = 24.0f;
			imp.streakAngleRad = 0.30f;
			imp.flags = TrackFlags::kBlurStretched | TrackFlags::kImpulsePair;

			// Track 1: Curved Ballistic lob with shutter blur streak (instantaneous tangent rotates across phaseT).
			FastObjectTrack& lob = ts.tracks[1];
			lob = MakeValidLinearTrack(2u, 800.0f, 400.0f, 100.0f, 20.0f, 7.0f, 0.95f);
			lob.type = TrajectoryType::Ballistic;
			lob.pairSeconds = 1.0f;
			lob.ax = 0.0f;
			lob.ay = 160.0f;
			lob.streakLenPx = 20.0f;
			lob.streakAngleRad = -0.60f;
			lob.flags = TrackFlags::kBlurStretched;

			Interpolator::Motion mEarly, mLate;
			Vpv::MotionHost::PopulateInterpolatorFastObjects(&ts, 0.15f, mEarly, 300u, 40.0f, 140.0f);
			Vpv::MotionHost::PopulateInterpolatorFastObjects(&ts, 0.85f, mLate, 300u, 40.0f, 140.0f);
			Assert::AreEqual(2, mEarly.fastObjectCount);
			Assert::AreEqual(2, mLate.fastObjectCount);

			// Impulse vertex & crop-origin subtraction check:
			const Interpolator::Motion::FastObjectRegion& rImp = mEarly.fastObjects[0];
			Assert::IsTrue(rImp.hasImpulse, L"2-leg Impulse track must export hasImpulse=true");
			Assert::AreEqual(420.0f, rImp.impulseX, 1e-4f, L"impulseX must subtract cropOriginX (460 - 40)");
			Assert::AreEqual(460.0f, rImp.impulseY, 1e-4f, L"impulseY must subtract cropOriginY (600 - 140)");
			Assert::AreEqual(360.0f, rImp.p0X, 1e-4f);
			Assert::AreEqual(380.0f, rImp.p0Y, 1e-4f);
			Assert::IsTrue(std::hypot(rImp.halfAxisAlphaX, rImp.halfAxisAlphaY) > 10.0f,
				L"Blur-stretched track must export non-zero oriented phase-t shutter half-chord");

			// Ballistic tangent rotation check: ascending early in arc vs descending late in arc!
			Assert::IsTrue(mEarly.fastObjects[1].halfAxisAlphaY < 0.0f && mLate.fastObjects[1].halfAxisAlphaY > 0.0f,
				L"Ballistic phase-alpha shutter half-chord must rotate from ascending (vy<0) to descending (vy>0) across arc apex");

			// Negative control: unstretched ball (kBlurStretched absent) exports exact (0, 0) disc half-chords.
			ts.tracks[0].flags = 0u;
			ts.tracks[0].streakLenPx = 0.0f;
			Interpolator::Motion mDisc;
			Vpv::MotionHost::PopulateInterpolatorFastObjects(&ts, 0.5f, mDisc, 300u, 0.0f, 0.0f);
			Assert::AreEqual(0.0f, mDisc.fastObjects[0].halfAxisAlphaX, 1e-6f);
			Assert::AreEqual(0.0f, mDisc.fastObjects[0].halfAxisAlphaY, 1e-6f);
		}
	};

	TEST_CLASS(FastObjectP10gScaleAndCropSeam22Tests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(P10gStageAVarianceNormalizationAppliesQuarterHalfLumaFactorAndActiveCropGrid)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(P10gStageAVarianceNormalizationAppliesQuarterHalfLumaFactorAndActiveCropGrid)
		{
			// Ground truth: P10g reports full-res variance N_b = 64.0 codes^2 at 10-bit (fullCode = 1023).
			// Stage A operates on kP1HalfLuma (2x2 box average of 4 full-res pixels -> 0.25x independent noise variance).
			const double nbCodesSq = 64.0;
			const double expectedStageAVar10 = 0.25 * nbCodesSq / (1023.0 * 1023.0);
			const double actualStageAVar10 = NormalizeP10gVarianceForStageA(nbCodesSq, 10, 2.0);
			Assert::AreEqual(expectedStageAVar10, actualStageAVar10, 1e-15);

			// Negative control: unscaled full-res normalization inflates Stage A variance by 4x, and when
			// FastObjectTracker multiplies Stage A grainVarMap by 4 to recover full-res variance, inflates full-res to 256 codes^2.
			const double naiveFullResVar10 = nbCodesSq / (1023.0 * 1023.0);
			Assert::AreEqual(4.0, naiveFullResVar10 / actualStageAVar10, 1e-12);
			Assert::AreEqual(naiveFullResVar10, 4.0 * actualStageAVar10, 1e-15,
				L"4x tracker full-res recovery on Stage A grainVarMap recovers exact 64 / 1023^2 full-res variance");

			// 8-bit and 12-bit scaling follow 0.25 / fullCode^2.
			Assert::AreEqual(0.25 * 16.0 / (255.0 * 255.0), NormalizeP10gVarianceForStageA(16.0, 8, 2.0), 1e-15);
			Assert::AreEqual(0.25 * 256.0 / (4095.0 * 4095.0), NormalizeP10gVarianceForStageA(256.0, 12, 2.0), 1e-15);

			// Cropped 1080p letterbox active rect {0, 140, 1920, 940} -> B = 16, origin = (0, 140), grid = 120 x 50 (not full 120 x 68).
			int gw = 0, gh = 0, blockPx = 0, ox = 0, oy = 0;
			DeriveP10gCpuGridForPicture(1920, 1080, CameraModel::Rect{ 0, 140, 1920, 940 }, gw, gh, blockPx, ox, oy);
			Assert::AreEqual(16, blockPx);
			Assert::AreEqual(0, ox);
			Assert::AreEqual(140, oy);
			Assert::AreEqual(120, gw);
			Assert::AreEqual(50, gh);
			Assert::IsTrue(gh != (1080 + 15) / 16, L"negative control: cropped letterbox grid height differs from full-frame height");

			// > 2160p active crop (activeW = 3904 > 3840 or activeH = 2200 > 2160) -> B = 32 matching GrainLevelCpu.
			int gwLarge = 0, ghLarge = 0, blockLarge = 0, oxLarge = 0, oyLarge = 0;
			DeriveP10gCpuGridForPicture(4096, 2304, CameraModel::Rect{ 96, 52, 4000, 2252 },
				gwLarge, ghLarge, blockLarge, oxLarge, oyLarge);
			Assert::AreEqual(32, blockLarge);
			Assert::AreEqual(96, oxLarge);
			Assert::AreEqual(52, oyLarge);
			Assert::AreEqual((3904 + 31) / 32, gwLarge);
			Assert::AreEqual((2200 + 31) / 32, ghLarge);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(CroppedP10gOriginAndQuarterScaleAlignCpuResidualAndLiveWarpHostConnection)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CroppedP10gOriginAndQuarterScaleAlignCpuResidualAndLiveWarpHostConnection)
		{
			// Part 1: Direct DetectFastObjectBlobs 3-frame triplet discrimination with cropped active rect {0, 64, 640, 296}
			// and two negative controls (missing grainOriginSrcY and 4x variance inflation).
			const int srcW = 640, srcH = 360;
			const int p1W = srcW / 2, p1H = srcH / 2;
			const CameraModel::Rect activePic{ 0, 64, 640, 296 };
			int cropGw = 0, cropGh = 0, cropBlock = 0, cropOx = 0, cropOy = 0;
			DeriveP10gCpuGridForPicture(srcW, srcH, activePic, cropGw, cropGh, cropBlock, cropOx, cropOy);
			Assert::AreEqual(40, cropGw);
			Assert::AreEqual(15, cropGh);
			Assert::AreEqual(64, cropOy);

			std::vector<float> prevHalf(static_cast<size_t>(p1W) * p1H, 0.35f);
			std::vector<float> curHalf(static_cast<size_t>(p1W) * p1H, 0.35f);
			std::vector<float> nextHalf(static_cast<size_t>(p1W) * p1H, 0.35f);
			// Subtle mover across 3 frames at full-res y = 112 (cropped gy = (112 - 64)/16 = 3, unshifted gy = 112/16 = 7).
			StampSoftDiskFloat(prevHalf, p1W, p1H, 216.0, 112.0, 3.5, 0.085f);
			StampSoftDiskFloat(curHalf, p1W, p1H, 240.0, 112.0, 3.5, 0.085f);
			StampSoftDiskFloat(nextHalf, p1W, p1H, 264.0, 112.0, 3.5, 0.085f);

			// Spatially banded cropped P10g map: rows gy = 0..4 are clean (N_b = 16 codes^2), rows gy = 6..14 have heavy grain (N_b = 14400 codes^2).
			std::vector<float> bandedStageAVar(static_cast<size_t>(cropGw) * cropGh, 0.0f);
			std::vector<float> inflated4xVar(static_cast<size_t>(cropGw) * cropGh, 0.0f);
			for (int gy = 0; gy < cropGh; ++gy)
			{
				const double nb = (gy <= 4) ? 16.0 : 14400.0;
				const float vFixed = static_cast<float>(NormalizeP10gVarianceForStageA(nb, 10, 2.0));
				const float vInflated = static_cast<float>(NormalizeP10gVarianceForStageA(625.0, 10, 2.0) * 4.0);
				for (int gx = 0; gx < cropGw; ++gx)
				{
					bandedStageAVar[static_cast<size_t>(gy) * cropGw + gx] = vFixed;
					inflated4xVar[static_cast<size_t>(gy) * cropGw + gx] = vInflated;
				}
			}

			Config cfg;
			cfg.enabled = true;
			ResidualWorkspace ws;
			ResidualOutput outFixed;
			const ResidualInput inFixed = MakeResidualInput(prevHalf, curHalf, nextHalf, p1W, p1H, activePic,
				bandedStageAVar, cropGw, cropGh, cropOx, cropOy);
			Assert::IsTrue(DetectFastObjectBlobs(cfg, inFixed, ws, outFixed));
			Assert::IsTrue(outFixed.blobCount > 0u,
				L"cropped grainOriginSrcY = 64 maps sy = 112 to clean row gy = 3 and detects the subtle mover");

			// Negative control 1: omitting grainOriginSrcY (0 instead of 64) maps sy = 112 to noisy row gy = 7 and suppresses detection.
			ResidualInput inNoOrigin = inFixed;
			inNoOrigin.grainOriginSrcX = 0.0;
			inNoOrigin.grainOriginSrcY = 0.0;
			ResidualOutput outNoOrigin;
			Assert::IsTrue(DetectFastObjectBlobs(cfg, inNoOrigin, ws, outNoOrigin));
			Assert::AreEqual(0u, outNoOrigin.blobCount,
				L"negative control: without grainOriginSrcY subtraction, sy = 112 indexes noisy row gy = 7 and suppresses detection");

			// Negative control 2: 4x inflated grain variance (unscaled full-res codes^2) suppresses a moderate-SNR mover that 0.25x detects.
			std::vector<float> quarterScaleVar(static_cast<size_t>(cropGw) * cropGh,
				static_cast<float>(NormalizeP10gVarianceForStageA(625.0, 10, 2.0)));
			const ResidualInput inQuarter = MakeResidualInput(prevHalf, curHalf, nextHalf, p1W, p1H, activePic,
				quarterScaleVar, cropGw, cropGh, cropOx, cropOy);
			const ResidualInput inInflated = MakeResidualInput(prevHalf, curHalf, nextHalf, p1W, p1H, activePic,
				inflated4xVar, cropGw, cropGh, cropOx, cropOy);
			ResidualOutput outQuarter, outInflated;
			Assert::IsTrue(DetectFastObjectBlobs(cfg, inQuarter, ws, outQuarter));
			Assert::IsTrue(DetectFastObjectBlobs(cfg, inInflated, ws, outInflated));
			Assert::IsTrue(outQuarter.blobCount > 0u && outInflated.blobCount == 0u,
				L"negative control: 4x variance inflation suppresses mover that 0.25x half-luma variance detects");

			// Part 2: Live D3D11 WARP FastObjectHostConnection end-to-end with cropped SceneFacts & cropped kP10gGrainLevel byte count.
			ComPtr<ID3D11Device> dev;
			ComPtr<ID3D11DeviceContext> ctx;
			Assert::IsTrue(CreateWarpDevice(dev, ctx), L"D3D11 WARP device must initialize");

			const double dt = 1.0 / 60.0;
			MockExternalDemand demand;
			for (uint64_t seq = 1; seq <= 12; ++seq)
			{
				const double t = static_cast<double>(seq - 1);
				MockFrameData fd = MakeSyntheticFrame(seq, srcW, srcH, dt, true,
					120.0 + 12.0 * t, 180.0, 3.5, 12.0, 0.0, true, false);
				// Active 2.39:1 letterbox crop in half-luma coordinates: [0, 32) x [320, 148) -> full-res {0, 64, 640, 296}.
				fd.sf.valid = true;
				fd.sf.rectFound = true;
				fd.sf.rectX0 = 0u;
				fd.sf.rectY0 = 32u;
				fd.sf.rectX1 = static_cast<uint32_t>(p1W);
				fd.sf.rectY1 = 148u;
				// Repack P10g CPU payload to the EXACT cropped 40 x 15 active grid (600 blocks, NOT full-frame 40 x 23 = 920 blocks).
				std::vector<GrainSplit::LevelCpu::BlockLevel> croppedLevels(static_cast<size_t>(cropGw) * cropGh);
				for (size_t i = 0; i < croppedLevels.size(); ++i)
				{
					croppedLevels[i].nb = 64.0f;
					croppedLevels[i].gate = 1.0f;
					croppedLevels[i].retained = 0.0f;
					croppedLevels[i].rho1 = 0.0f;
				}
				fd.p10gBytes = GrainSplit::LevelCpu::Pack(croppedLevels);
				demand.SetFrame(seq, std::move(fd));
			}

			VpvRenderer::Fields settings;
			settings.fastObjects = true;
			FallbackRecorder fb;
			int hostKey = 0;
			FastObjectHostConnection conn;
			int validTracksLocked = 0;
			for (uint64_t seq = 1; seq <= 10; ++seq)
			{
				demand.SetHighestSealed((std::min<uint64_t>)(12u, seq + 3u));
				demand.PublishWindow(seq, 3u);
				FastObjectHostConnection::Frame f;
				f.settings = &settings;
				f.host = &hostKey;
				f.seq = seq;
				f.sourceWidth = srcW;
				f.sourceHeight = srcH;
				f.sourceBits = 10;
				f.timestampSec = static_cast<double>(seq) * dt;
				f.dtFromPrevSec = dt;
				f.resyncGeneration = 1u;
				f.pairVectorsValid = true;
				f.device = dev.Get();
				f.context = ctx.Get();
				f.demand = &demand;
				f.syncFallback = fb.Sink();
				conn.OnFrame(f);

				FastObjectTrackSet ts;
				if (conn.TrackSetForFrame(seq, ts) && seq >= 6u && ts.diag.validTracks > 0u)
					++validTracksLocked;
				SimulateEndOfFramePresent(dev.Get(), ctx.Get());
			}
			conn.Release();
			Assert::IsFalse(fb.IsEngaged(kFallbackNoiseId),
				L"cropped kP10gGrainLevel CPU grid (40 x 15) must pass byte-count validation without engaging kFallbackNoiseId");
			Assert::IsTrue(validTracksLocked >= 3,
				L"live WARP FastObjectHostConnection must lock Valid fast-object track under cropped P10g grain map");
		}

		// P1-04: When SkeletonModule owns IExternalDemand, FastObjectHostConnection must never call
		// ISourceRingFeed::SetChromaAheadWanted directly, preserving co-existing TD/P6/P10c chroma-ahead
		// consumers across steady-state frames, chroma-residual toggles, and WithdrawDemand/Release.
		BEGIN_TEST_METHOD_ATTRIBUTE(P104_SkeletonOwnedChromaAheadPreservesCoexistingConsumers)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(P104_SkeletonOwnedChromaAheadPreservesCoexistingConsumers)
		{
			static int p104HostTag = 0;
			const void* host = &p104HostTag;
			std::shared_ptr<Vpv::Capture::SourceRing> ring = std::make_shared<Vpv::Capture::SourceRing>();
			ring->SetWanted(true);
			VpSkeleton::SourceRingFeeds::Register(host, ring);
			Vpv::Skeleton::SkeletonModule skel;
			FallbackRecorder fb;
			FastObjectHostConnection conn;
			int tdOwner = 0;
			struct P104ScopeGuard
			{
				const void* h;
				Vpv::Skeleton::SkeletonModule& s;
				FastObjectHostConnection& c;
				FallbackRecorder& f;
				const void* td;
				~P104ScopeGuard()
				{
					c.Release(f.Sink());
					s.ClearExternalDemand(h, td);
					VpSkeleton::SourceRingFeeds::Unregister(h);
					Vpv::Hub::ExtensionHub::Instance().ForgetHost(h);
				}
			} guard{ host, skel, conn, fb, &tdOwner };

			VpvRenderer::Fields foOn;
			foOn.fastObjects = true;

			Assert::IsFalse(ring->ChromaAheadWanted(), L"precondition: chroma ahead starts false");
			conn.OnFrame(MakeHostFrame(&foOn, false, host, 1u, &skel, fb.Sink()));
			Assert::IsTrue(ring->ChromaAheadWanted(),
				L"P1-04: SkeletonModule::SyncChromaAheadDemand enables chroma ahead when Fast Objects declares kP13SourceRing");

			// Steady-state Frame 2+: if SkeletonModule steps chroma ahead down (simulated via feed), EnsureDemand's
			// steady-state early return must NOT clobber SetChromaAheadWanted(true) behind SkeletonModule's back.
			ring->SetChromaAheadWanted(false);
			conn.OnFrame(MakeHostFrame(&foOn, false, host, 2u, &skel, fb.Sink()));
			Assert::IsFalse(ring->ChromaAheadWanted(),
				L"P1-04: steady-state EnsureDemand must not directly overwrite SkeletonModule's chroma-ahead decision");

			// Add a co-existing Temporal Detail external ahead consumer on the same SkeletonModule + host.
			VpSkeleton::ConsumerDecl tdDecl;
			tdDecl.id = 0x5444u; // TdHostConnection::kConsumerId ("TD")
			tdDecl.name = "temporal detail";
			tdDecl.aheadDepth = 3;
			VpSkeleton::AddConsume(tdDecl, VpSkeleton::kP6EntranceAhead, 2);
			std::vector<VpSkeleton::ConsumerDecl> tdConsumers(1, tdDecl);
			skel.SetRaisingExternalDemandWithAhead(
				host, &tdOwner, tdConsumers, std::vector<VpSkeleton::ProductId>(),
				std::string("temporal detail"), 3u, "temporal detail");
			Assert::IsTrue(ring->ChromaAheadWanted(), L"co-existing temporal detail consumer activates chroma ahead");

			// Turning fastObjects OFF via OnSettingsApplied while TD is active must keep ChromaAheadWanted == true!
			VpvRenderer::Fields foOff;
			foOff.fastObjects = false;
			conn.OnSettingsApplied(&foOff, false, fb.Sink());
			Assert::IsTrue(ring->ChromaAheadWanted(),
				L"P1-04: disabling Fast Objects must preserve co-existing TD chroma ahead");

			// Re-enable Fast Objects, then withdraw/release Fast Objects completely while TD remains active.
			conn.OnFrame(MakeHostFrame(&foOn, false, host, 4u, &skel, fb.Sink()));
			Assert::IsTrue(ring->ChromaAheadWanted());
			conn.Release(fb.Sink());
			Assert::IsTrue(ring->ChromaAheadWanted(),
				L"P1-04: FastObjectHostConnection::Release/WithdrawDemand must not slam SetChromaAheadWanted(false) over active TD");

			// Negative/completion control: once TD also withdraws its external demand, SkeletonModule clears ChromaAheadWanted.
			skel.ClearExternalDemand(host, &tdOwner);
			Assert::IsFalse(ring->ChromaAheadWanted(),
				L"P1-04 negative control: once last chroma-ahead consumer clears, SkeletonModule lowers ChromaAheadWanted to false");
		}

	private:
		static void StampSoftDiskFloat(std::vector<float>& img, int w, int h,
			double cxSrc, double cySrc, double radSrc, float delta)
		{
			for (int y = 0; y < h; ++y)
			{
				const double sy = (static_cast<double>(y) + 0.5) * 2.0;
				for (int x = 0; x < w; ++x)
				{
					const double sx = (static_cast<double>(x) + 0.5) * 2.0;
					const double r = std::hypot(sx - cxSrc, sy - cySrc);
					if (r <= radSrc + 1.0)
					{
						const float cov = static_cast<float>((std::min)(1.0, (std::max)(0.0, (radSrc + 1.0 - r) * 0.5)));
						img[static_cast<size_t>(y) * w + x] += delta * cov;
					}
				}
			}
		}

		static ResidualInput MakeResidualInput(const std::vector<float>& prevHalf, const std::vector<float>& curHalf,
			const std::vector<float>& nextHalf, int p1W, int p1H, const CameraModel::Rect& activePic,
			const std::vector<float>& grainVar, int grainW, int grainH, int originX, int originY)
		{
			ResidualInput in;
			in.lumaPrev = prevHalf.data();
			in.lumaCur = curHalf.data();
			in.lumaNext = nextHalf.data();
			in.width = p1W;
			in.height = p1H;
			in.sourceScale = 2.0f;
			in.camPrevToCur = IdentityHomography();
			in.camPrevToCur.type = CameraModel::ModelType::Translation;
			in.camCurToNext = IdentityHomography();
			in.camCurToNext.type = CameraModel::ModelType::Translation;
			in.camPrevUsable = true;
			in.camNextUsable = true;
			in.picture = activePic;
			in.grainVarMap = grainVar.data();
			in.grainGridW = grainW;
			in.grainGridH = grainH;
			in.grainBlockSrcPx = 16.0;
			in.grainOriginSrcX = static_cast<double>(originX);
			in.grainOriginSrcY = static_cast<double>(originY);
			return in;
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Batch3HostConnectionLookAheadHarvestPublishesNextResolvedTrackSet)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Batch3HostConnectionLookAheadHarvestPublishesNextResolvedTrackSet)
		{
			ComPtr<ID3D11Device> dev;
			ComPtr<ID3D11DeviceContext> ctx;
			Assert::IsTrue(CreateWarpDevice(dev, ctx), L"D3D11 WARP device must initialize for host look-ahead harvest test");

			const int srcW = 640, srcH = 360;
			const double dt = 1.0 / 60.0;
			MockExternalDemand demand;
			for (uint64_t seq = 1; seq <= 12; ++seq)
			{
				const double t = static_cast<double>(seq - 1);
				const double cx = 110.0 + 12.0 * t;
				const double cy = 180.0 - 2.0 * t + 0.15 * t * t;
				demand.SetFrame(seq, MakeSyntheticFrame(seq, srcW, srcH, dt, true, cx, cy, 4.5, 12.0, -2.0 + 0.3 * t, true, false));
			}

			VpvRenderer::Fields settings;
			settings.fastObjects = true;
			int hostKey = 0;
			FastObjectHostConnection conn;

			// Advance seq = 1..6 with 3-frame look-ahead window sealed so OnFrame(6) submits ahead Stage A up to seq = 8
			// (whose Stage B resolve target is seq + 1 = 7), BEFORE OnFrame(7) is ever called!
			for (uint64_t seq = 1; seq <= 6; ++seq)
			{
				demand.SetHighestSealed(12u);
				demand.PublishWindow(seq, 3u);

				FastObjectHostConnection::Frame f;
				f.settings = &settings;
				f.originalPathway = false;
				f.host = &hostKey;
				f.seq = seq;
				f.nextSeq = seq + 1u;
				f.sourceWidth = srcW;
				f.sourceHeight = srcH;
				f.sourceBits = 10;
				f.timestampSec = static_cast<double>(seq) * dt;
				f.dtFromPrevSec = dt;
				f.resyncGeneration = 1u;
				f.pairVectorsValid = true;
				f.device = dev.Get();
				f.context = ctx.Get();
				f.demand = &demand;
				conn.OnFrame(f);
				SimulateEndOfFramePresent(dev.Get(), ctx.Get());

				if (seq == 6u)
				{
					// Drain completed ahead GPU readbacks (submitting Stage B job for s=8 -> resolveTarget=7),
					// flush the async Stage B worker, and trigger repeat-present harvest at targetSeq=6 (still before OnFrame(7)!).
					conn.DrainReadyForFrame(&settings, dev.Get(), seq, dt);
					conn.FlushWorker();
					conn.OnFrame(f);
				}
			}

			// Verify look-ahead harvest at PublishSnapshotAndStatus(targetSeq = 6) published seq + 1 = 7 into resolvedHistory_
			// BEFORE OnFrame(7) is ever invoked!
			FastObjectTrackSet tsCur, tsNext;
			Assert::IsTrue(conn.TrackSetForFrame(6u, tsCur),
				L"Current frame seq=6 must be resolved in resolvedHistory_");
			Assert::AreEqual<uint64_t>(6u, tsCur.frameIndex);
			Assert::IsTrue(conn.TrackSetForFrame(7u, tsNext),
				L"FO-15/GAP-07: TrackSetForFrame(seq + 1) must succeed before OnFrame(seq + 1) via look-ahead resolvedHistory_ harvest");
			Assert::AreEqual<uint64_t>(7u, tsNext.frameIndex);
			Assert::IsTrue(tsNext.diag.validTracks >= 1u,
				L"Look-ahead harvested TrackSet for seq + 1 must carry the confirmed Valid ballistic track");

			// Negative control: unsubmitted future frame must return false.
			FastObjectTrackSet missingTs;
			Assert::IsFalse(conn.TrackSetForFrame(999u, missingTs),
				L"Negative control: TrackSetForFrame must return false for an unsubmitted future frame");
		}

	};
}
