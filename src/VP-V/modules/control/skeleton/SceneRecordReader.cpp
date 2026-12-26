// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Out-of-line implementations of VpSkeleton::SceneRecordReader (see SceneRecordReader.h).

#include <VP-V/modules/control/skeleton/SceneRecordReader.h>

#include <VP-V/core/AnalysisLane.h>
#include <VP-V/modules/input/source_analysis/lane/shared/SourceStats.h>
#include <VP-V/modules/input/source_analysis/regions/RegionEvidence.h>
#include <VP-V/modules/motion/estimation/global_model/CameraAccessor.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraRecordPool.h>

#include <array>
#include <cmath>
#include <cstring>
#include <map>
#include <mutex>
#include <vector>

namespace VpSkeleton
{
	namespace SceneRecordReader
	{
		namespace
		{
			// Fixed-size per-owner capture-counter -> renderer sourceSequence ring (zero per-frame heap alloc).
			constexpr size_t kCaptureSeqRingSize = 64;
			struct CaptureSeqEntry
			{
				uint64_t captureCounter = 0;
				int64_t timestampTicks = 0;
				uint64_t sourceSeq = 0;
				uint64_t storeGeneration = 0;
				bool valid = false;
			};
			struct CaptureSeqOwnerRing
			{
				std::array<CaptureSeqEntry, kCaptureSeqRingSize> entries{};
				size_t next = 0;
			};
			struct CaptureSeqTable
			{
				std::mutex mutex;
				std::map<const void*, CaptureSeqOwnerRing> owners;
			};
			CaptureSeqTable& CaptureSeqs()
			{
				static CaptureSeqTable table;
				return table;
			}

			// Non-mutating check: is P4(s) already published in the lane slot (ring, or live on the render thread,
			// matching AnalysisLane::ReadOf's allowPublished = AheadOfSeal(s) rule) or in the memo?
			// When true, SkeletonMemo::Acquire serves s via G2(a)/G2(b) without calling Fail().
			bool HasPublishedP4(Vpv::Skeleton::IExternalDemand* demand, const void* owner,
				const VpSkeleton::SkeletonMemo& memo, uint64_t s, bool onRenderThread)
			{
				const VpSkeleton::LaneLease lease = demand->LeaseFor(owner, VpSkeleton::kP4SourceStats);
				if (lease.Valid() && lease.bytes != nullptr && lease.bytes->Bytes() >= sizeof(VpUnit::SourceStats::Record))
				{
					if (const VpSkeleton::SlotSet* set = lease.table->Find(VpSkeleton::kP4SourceStats))
					{
						if (onRenderThread)
						{
							if (lease.indicator == nullptr || !lease.indicator->HandedOver())
							{
								const VpSkeleton::ReadInfo ri = set->Read(s, memo.AheadOfSeal(s));
								if (ri.kind != VpSkeleton::ReadInfo::None && ri.index >= 0)
								{
									if (lease.indicator == nullptr)
										return true;
									const VpSkeleton::Node* node = lease.table->NodeOf(VpSkeleton::kP4SourceStats);
									if (ri.header != nullptr)
									{
										const VpIndicator::CounterMask mask = node != nullptr ? node->reads : ri.header->reads;
										const VpIndicator::Stamp cur = lease.indicator->StampOf(s);
										if (!lease.indicator->HandedOver()
											&& VpIndicator::SameFor(ri.header->honoured, cur, mask))
											return true;
									}
								}
							}
						}
						else
						{
							const VpSkeleton::PublishedRead pr = VpSkeleton::ReadPublishedBytes(
								lease, VpSkeleton::kP4SourceStats, s, lease.bytes->Bytes(), [](const uint8_t*, size_t) {});
							if (pr == VpSkeleton::PublishedRead::Copied)
								return true;
						}
					}
				}
				// POD1-M7: non-mutating check without per-frame heap allocation.
				return memo.HasReadyCpu(VpSkeleton::kP4SourceStats, s);
			}

			// POD1-M7: delegate directly to SkeletonMemo::CheckAheadAdmitted (exact single source of truth; zero window drift).
			bool AheadAdmittedNonMutating(const VpSkeleton::SkeletonMemo& memo, uint64_t seq, const char*& reason)
			{
				if (!memo.AheadOfSeal(seq))
					return true;
				VpSkeleton::AcquireCause cause = VpSkeleton::AcquireCause::None;
				if (!memo.CheckAheadAdmitted(VpSkeleton::kP4SourceStats, seq, cause))
				{
					reason = VpSkeleton::Token(cause);
					return false;
				}
				return true;
			}

			bool AheadAdmittedProduct(const VpSkeleton::SkeletonMemo& memo, VpSkeleton::ProductId pid, uint64_t seq)
			{
				if (!memo.AheadOfSeal(seq))
					return true;
				VpSkeleton::AcquireCause cause = VpSkeleton::AcquireCause::None;
				return memo.CheckAheadAdmitted(pid, seq, cause);
			}

			// W4-T3C-FIX (B-1) + W4-SEAL-FIX (M-1): Lib-safe CRD1/CRD2 (P7) & CSM1 (P9) POD pan-speed decoder
			// enforcing confidence >= CameraModel::Policy().floor (0.5) and sequence/pairTo parity.
			bool DecodeCameraPanPod(const uint8_t* bytes, size_t n, size_t totalBytes, uint64_t expectedSeq, float& panSpeedOut, int& frameWidthOut)
			{
				if (!bytes || n < sizeof(uint32_t) || totalBytes < n || expectedSeq == 0u)
					return false;
				constexpr uint32_t kSmoothedPodMagic = 0x43534D31u;   // "CSM1" (CameraSmoother.h)
				CameraLink::detail::Reader r(bytes, n);
				const uint32_t magic = r.Get<uint32_t>();
				if (!r.ok)
					return false;

				bool valid = false;
				bool seqMatch = false;
				uint8_t activeType = 0;
				uint8_t reasonByte = 0;
				double confidence = 0.0;
				double h[9] = { 1, 0, 0, 0, 1, 0, 0, 0, 1 };
				int32_t picL = 0, picT = 0, picR = 0, picB = 0;

				if (magic == kSmoothedPodMagic)
				{
					if (totalBytes < 211u)
						return false;
					const uint64_t recSeq = r.Get<uint64_t>();   // seq
					(void)r.Get<double>();     // pairSeconds
					valid = r.Get<uint8_t>() != 0;
					(void)r.Get<uint8_t>();    // smoothed
					(void)r.Get<uint8_t>();    // effectiveLead
					reasonByte = r.Get<uint8_t>();
					(void)r.Get<uint8_t>();    // verdictFlags
					activeType = r.Get<uint8_t>();
					for (int i = 0; i < 9; ++i)
						h[i] = r.Get<double>();
					confidence = r.Get<double>();
					picL = r.Get<int32_t>();
					picT = r.Get<int32_t>();
					picR = r.Get<int32_t>();
					picB = r.Get<int32_t>();
					if (!r.ok || activeType > CameraLink::kRecordPodLastModelType || reasonByte > CameraLink::kRecordPodLastReason)
						return false;
					seqMatch = (recSeq == expectedSeq);
				}
				else if (magic == CameraLink::kRecordPodMagic || magic == CameraLink::kRecordPodMagicV3
					|| magic == CameraLink::kRecordPodMagicV2 || magic == CameraLink::kRecordPodMagicV1)
				{
					const size_t minTotal = (magic == CameraLink::kRecordPodMagic) ? 645u
						: (magic == CameraLink::kRecordPodMagicV3) ? 611u
						: (magic == CameraLink::kRecordPodMagicV2) ? 603u
						: 366u;
					if (totalBytes < minTotal)
						return false;
					const uint64_t recSeq = r.Get<uint64_t>();
					(void)r.Get<uint64_t>();   // pairFrom
					const uint64_t recPairTo = r.Get<uint64_t>();
					(void)r.Get<double>();     // pairSeconds
					(void)r.Get<uint64_t>(); (void)r.Get<uint64_t>();
					valid = r.Get<uint8_t>() != 0;
					const uint8_t mtype = r.Get<uint8_t>();
					reasonByte = r.Get<uint8_t>();
					const uint8_t flags = r.Get<uint8_t>();
					double rawH[9] = {};
					for (int i = 0; i < 9; ++i)
						rawH[i] = r.Get<double>();
					const uint8_t smoothedType = r.Get<uint8_t>();
					double smoothedH[9] = {};
					for (int i = 0; i < 9; ++i)
						smoothedH[i] = r.Get<double>();
					for (int i = 0; i < 4; ++i)
						(void)r.Get<double>();   // rates
					confidence = r.Get<double>();
					for (int i = 0; i < 9; ++i)
						(void)r.Get<double>();   // signals
					(void)r.Get<uint8_t>();      // sigFlags
					(void)r.Get<double>(); (void)r.Get<double>();
					(void)r.Get<uint32_t>(); (void)r.Get<uint32_t>(); (void)r.Get<int64_t>();
					picL = r.Get<int32_t>();
					picT = r.Get<int32_t>();
					picR = r.Get<int32_t>();
					picB = r.Get<int32_t>();
					(void)r.Get<uint32_t>();     // objects.size
					if (!r.ok || mtype > CameraLink::kRecordPodLastModelType
						|| smoothedType > CameraLink::kRecordPodLastModelType
						|| reasonByte > CameraLink::kRecordPodLastReason)
						return false;
					seqMatch = (recPairTo == expectedSeq) || (recPairTo == 0u && recSeq == expectedSeq);
					const bool useSmoothed = (flags & 8u) != 0 && smoothedType != static_cast<uint8_t>(CameraModel::ModelType::None);
					activeType = useSmoothed ? smoothedType : mtype;
					const double* srcH = useSmoothed ? smoothedH : rawH;
					for (int i = 0; i < 9; ++i)
						h[i] = srcH[i];
				}
				else
				{
					return false;
				}

				const CameraModel::Reason reason = static_cast<CameraModel::Reason>(reasonByte);
				const double minConfidence = CameraModel::Policy().floor;
				if (!valid || !seqMatch || !CameraModel::ReasonUsable(reason)
					|| !std::isfinite(confidence) || confidence < minConfidence
					|| activeType == static_cast<uint8_t>(CameraModel::ModelType::None))
					return false;
				if (!std::isfinite(h[2]) || !std::isfinite(h[5]) || !std::isfinite(h[8]) || std::fabs(h[8]) <= 1e-6)
					return false;
				const double tx = h[2] / h[8];
				const double ty = h[5] / h[8];
				const double speed = std::hypot(tx, ty);
				if (!std::isfinite(speed) || speed < 0.0)
					return false;
				panSpeedOut = static_cast<float>(speed);
				frameWidthOut = (picR > picL && picB > picT) ? (picR - picL) : 0;
				return true;
			}

			bool UnpackP11Payload(const uint8_t* bytes, size_t n, int frameW, int frameH,
				std::vector<float>& outMeanY, std::vector<float>& outMaxY, std::vector<float>& outCoverage,
				int& gridW, int& gridH, int& blockSize)
			{
				if (!bytes || n == 0 || frameW <= 0 || frameH <= 0)
					return false;
				const size_t kStrideBytes = static_cast<size_t>(RegionEvidence::kPrecursorChannels) * sizeof(float);
				if ((n % kStrideBytes) != 0)
					return false;
				const size_t nBlocks = n / kStrideBytes;
				const int preferredB = RegionEvidence::BlockSizeFor(frameH);
				const int candidates[5] = { preferredB, 16, 8, 32, 64 };
				RegionEvidence::Grid matched{};
				bool foundGrid = false;
				for (int c = 0; c < 5; ++c)
				{
					const RegionEvidence::Grid g = RegionEvidence::MakeGrid(frameW, frameH, candidates[c]);
					if (g.gw > 0 && g.gh > 0 && g.Count() == nBlocks)
					{
						matched = g;
						foundGrid = true;
						break;
					}
				}
				if (!foundGrid)
					return false;
				outMeanY.resize(nBlocks);
				outMaxY.resize(nBlocks);
				outCoverage.resize(nBlocks);
				for (size_t i = 0; i < nBlocks; ++i)
				{
					const uint8_t* base = bytes + i * kStrideBytes;
					float meanY = 0.0f, maxY = 0.0f, cov = 1.0f;
					std::memcpy(&meanY, base + static_cast<size_t>(RegionEvidence::kMeanY) * sizeof(float), sizeof(float));
					std::memcpy(&maxY, base + static_cast<size_t>(RegionEvidence::kMaxY) * sizeof(float), sizeof(float));
					std::memcpy(&cov, base + static_cast<size_t>(RegionEvidence::kCoverage) * sizeof(float), sizeof(float));
					if (!std::isfinite(meanY))
						return false;
					outMeanY[i] = meanY;
					outMaxY[i] = std::isfinite(maxY) ? maxY : meanY;
					outCoverage[i] = std::isfinite(cov) ? cov : 1.0f;
				}
				gridW = matched.gw;
				gridH = matched.gh;
				blockSize = matched.B;
				return true;
			}
		}

		bool SceneOf(uint64_t seq, SceneVerdict& out)
		{
			out = SceneVerdict{};
			FrameAnalysis::Store* store = VpFrameAnalysis::SourceFrameTap::SingleStore();
			if (!store)
				return false;
			FrameAnalysis::Scene scene;
			if (!store->PeekScene(seq, scene))
				return false;
			out.cut = scene.cut;
			out.fade = scene.fade;
			out.fadeKeep = scene.fadeKeep;
			out.fadeBoundaryCompleted = scene.fadeBoundaryCompleted;
			return true;
		}

		bool AcquireSceneForOwner(const void* owner, uint64_t seq, SceneVerdict& out, const char** why)
		{
			out = SceneVerdict{};
			const char* reason = "";
			bool found = false;
			if (!owner)
				reason = "no store owner";
			else if (Vpv::Skeleton::IExternalDemand* demand = Vpv::Skeleton::Demand())
			{
				// MUST-9: try non-mutating store peek first (safe on any thread, never touches SkeletonMemo).
				if (FrameAnalysis::Store* store = VpFrameAnalysis::SourceFrameTap::StoreFor(owner))
				{
					FrameAnalysis::Scene scene;
					if (store->PeekScene(seq, scene))
					{
						out.cut = scene.cut;
						out.fade = scene.fade;
						out.fadeKeep = scene.fadeKeep;
						out.fadeBoundaryCompleted = scene.fadeBoundaryCompleted;
						if (why != nullptr)
							*why = "";
						return true;
					}
				}
				// MUST-9: before entering SceneOf's live FillScene -> memo->Acquire(P4) path, guard off-thread,
				// released-frame, and unplanned-ahead requests so SkeletonMemo::Fail() is never polluted.
				// Check pre-published lane/memo P4 first for each frame in SceneFactsFor's [first .. seq] span
				// so Competitive-mode (back == 0) released frames and pre-published ahead slots still hit G2(a)/G2(b).
				const Vpv::Skeleton::FrameMemo fm = demand->MemoFor(owner, seq);
				bool blocked = false;
				if (fm.Valid() && !fm.memo->OnRenderThread())
				{
					reason = "scene not published (off render thread)";
					blocked = true;
				}
				else if (fm.Valid() && seq >= 2)
				{
					uint64_t first = seq - 1;
					if (fm.memo->AheadOfSeal(seq) && seq >= 3)
					{
						while (first > 1 && seq - first < kScenePrimeFrames && fm.memo->AheadOfSeal(first - 1))
							--first;
					}
					for (uint64_t s = first; s <= seq; ++s)
					{
						if (HasPublishedP4(demand, owner, *fm.memo, s, true))
							continue;
						if (fm.memo->Released(s))
						{
							reason = VpSkeleton::Token(VpSkeleton::AcquireCause::FrameReleased);
							blocked = true;
							break;
						}
						if (!AheadAdmittedNonMutating(*fm.memo, s, reason))
						{
							blocked = true;
							break;
						}
					}
				}
				if (!blocked)
				{
					const Vpv::Skeleton::SceneAnswer a = demand->SceneOf(owner, seq);
					if (a.known)
					{
						out.cut = a.cut;
						out.fade = a.fade;
						out.fadeKeep = a.fadeKeep;
						out.fadeBoundaryCompleted = a.fadeBoundaryCompleted;
						found = true;
					}
					else
						reason = (a.why != nullptr && a.why[0] != 0) ? a.why : "scene unknown";
				}
			}
			else
				reason = "no skeleton module";
			if (why != nullptr)
				*why = reason;
			return found;
		}

		bool AcquireScene(uint64_t seq, SceneVerdict& out, const char** why)
		{
			out = SceneVerdict{};
			const std::vector<const void*> owners = VpFrameAnalysis::SourceFrameTap::StoreOwners();
			if (owners.size() != 1)
			{
				if (why != nullptr)
					*why = owners.empty() ? "no store owner" : "renderer ambiguous";
				return false;
			}
			return AcquireSceneForOwner(owners[0], seq, out, why);
		}

		bool AcquireSourceStatsForOwner(const void* owner, uint64_t seq, VpUnit::SourceStats::Record& out, const char** why)
		{
			out = VpUnit::SourceStats::Record{};
			const char* reason = "";
			bool found = false;
			if (!owner)
				reason = "no store owner";
			else if (Vpv::Skeleton::IExternalDemand* demand = Vpv::Skeleton::Demand())
			{
				// MUST-9 / POD1-M7: non-mutating lane-published lease read into stack buffer (zero per-frame heap alloc).
				constexpr size_t kStackRecBytes = VpUnit::SourceStats::kRecordBytes >= sizeof(VpUnit::SourceStats::Record)
					? VpUnit::SourceStats::kRecordBytes : sizeof(VpUnit::SourceStats::Record);
				const VpSkeleton::LaneLease lease = demand->LeaseFor(owner, VpSkeleton::kP4SourceStats);
				if (lease.Valid() && lease.bytes != nullptr && lease.bytes->Bytes() >= sizeof(VpUnit::SourceStats::Record))
				{
					std::array<uint8_t, kStackRecBytes> stackBuf{};
					std::vector<uint8_t> overflowBuf;
					const uint8_t* copiedPtr = nullptr;
					size_t copiedN = 0;
					const VpSkeleton::PublishedRead pr = VpSkeleton::ReadPublishedBytes(
						lease, VpSkeleton::kP4SourceStats, seq, lease.bytes->Bytes(),
						[&stackBuf, &overflowBuf, &copiedPtr, &copiedN](const uint8_t* src, size_t n) {
							if (n <= stackBuf.size())
							{
								std::memcpy(stackBuf.data(), src, n);
								copiedPtr = stackBuf.data();
								copiedN = n;
							}
							else
							{
								overflowBuf.assign(src, src + n);
								copiedPtr = overflowBuf.data();
								copiedN = overflowBuf.size();
							}
						});
					if (pr == VpSkeleton::PublishedRead::Copied)
					{
						if (VpUnit::SourceStats::ReadRecord(copiedPtr, copiedN, &out))
						{
							if (why != nullptr)
								*why = "";
							return true;
						}
						if (why != nullptr)
							*why = "p4 record version mismatch";
						return false;
					}
				}

				const Vpv::Skeleton::FrameMemo fm = demand->MemoFor(owner, seq);
				if (!fm.Valid())
					reason = "no frame memo";
				else
				{
					// MUST-9 / POD1-M7: non-mutating memo CopyPublished into stack buffer (zero per-frame heap alloc).
					std::array<uint8_t, kStackRecBytes> recBuf{};
					size_t copiedBytes = 0;
					if (fm.memo->CopyPublished(VpSkeleton::kP4SourceStats, seq, recBuf.data(), VpUnit::SourceStats::kRecordBytes))
						copiedBytes = VpUnit::SourceStats::kRecordBytes;
					else if (sizeof(VpUnit::SourceStats::Record) != VpUnit::SourceStats::kRecordBytes &&
						fm.memo->CopyPublished(VpSkeleton::kP4SourceStats, seq, recBuf.data(), sizeof(VpUnit::SourceStats::Record)))
						copiedBytes = sizeof(VpUnit::SourceStats::Record);

					if (copiedBytes > 0)
					{
						if (VpUnit::SourceStats::ReadRecord(recBuf.data(), copiedBytes, &out))
							found = true;
						else
							reason = "p4 record version mismatch";
					}
					else if (!fm.memo->OnRenderThread())
						reason = !fm.memo->HasOwnerFill(VpSkeleton::kP4SourceStats, VpSkeleton::AcquireForm::Cpu)
							? "no analysis lane" : "p4 not published (off render thread)";
					else
					{
						// Check pre-published render-thread lane slots (including ReadInfo::Live skipped by ReadPublishedBytes)
						// before enforcing owner-fill / Released / AheadAdmitted guards, matching G2(a) precedence.
						const bool prePublished = HasPublishedP4(demand, owner, *fm.memo, seq, true);
						if (!prePublished && !fm.memo->HasOwnerFill(VpSkeleton::kP4SourceStats, VpSkeleton::AcquireForm::Cpu))
							reason = "no analysis lane";
						else if (!prePublished && fm.memo->Released(seq))
							reason = VpSkeleton::Token(VpSkeleton::AcquireCause::FrameReleased);
						else if (!prePublished && !AheadAdmittedNonMutating(*fm.memo, seq, reason))
						{
							// reason populated by AheadAdmittedNonMutating (NotQueued / NotPlannedAhead / PresentsStalled)
						}
						else
						{
							const VpSkeleton::AcquireResult ar = fm.memo->Acquire(VpSkeleton::kP4SourceStats, seq, VpSkeleton::AcquireForm::Cpu);
							if (!ar.Ok())
								reason = VpSkeleton::Token(ar.cause);
							else if (VpUnit::SourceStats::ReadRecord(ar.cpu, ar.cpuBytes, &out))
								found = true;
							else
								reason = "p4 record version mismatch";
						}
					}
				}
			}
			else
				reason = "no skeleton module";
			if (why != nullptr)
				*why = reason;
			return found;
		}

		bool AcquireSourceStats(uint64_t seq, VpUnit::SourceStats::Record& out, const char** why)
		{
			out = VpUnit::SourceStats::Record{};
			const std::vector<const void*> owners = VpFrameAnalysis::SourceFrameTap::StoreOwners();
			if (owners.size() != 1)
			{
				if (why != nullptr)
					*why = owners.empty() ? "no store owner" : "renderer ambiguous";
				return false;
			}
			return AcquireSourceStatsForOwner(owners[0], seq, out, why);
		}

		bool AcquireCameraPan(uint64_t seq, float& panSpeedPxPerFrame, int& frameWidth)
		{
			panSpeedPxPerFrame = 0.0f;
			frameWidth = 0;
			if (seq == 0u)
				return false;
			const std::vector<const void*> owners = VpFrameAnalysis::SourceFrameTap::StoreOwners();
			if (owners.size() != 1)
				return false;
			Vpv::Skeleton::IExternalDemand* demand = Vpv::Skeleton::Demand();
			if (!demand)
				return false;
			const void* owner = owners[0];

			auto tryProduct = [&](VpSkeleton::ProductId pid) -> bool
			{
				// 1. Non-mutating lane lease read (safe on any thread: look-ahead walk or render thread).
				const VpSkeleton::LaneLease lease = demand->LeaseFor(owner, pid);
				if (lease.Valid() && lease.bytes != nullptr && lease.bytes->Bytes() >= sizeof(uint32_t))
				{
					std::array<uint8_t, CameraLink::kRecordPodMaxBytes> stackBuf{};
					const uint8_t* ptr = nullptr;
					size_t bytesN = 0;
					size_t totalBytes = 0;
					// The pan decoder reads the record's fixed prefix only. A P7 slot is now fixed part + block section (hundreds of KB at 4K), so
					// copy at most the fixed size: never the whole slot (the prefix of a CRD1 / CRD2 / CRD3 / CRD4 record is at identical offsets).
					const VpSkeleton::PublishedRead pr = VpSkeleton::ReadPublishedBytes(
						lease, pid, seq, lease.bytes->Bytes(),
						[&stackBuf, &ptr, &bytesN, &totalBytes](const uint8_t* src, size_t n) {
							totalBytes = n;
							bytesN = n <= stackBuf.size() ? n : stackBuf.size();
							std::memcpy(stackBuf.data(), src, bytesN);
							ptr = stackBuf.data();
						});
					if (pr == VpSkeleton::PublishedRead::Copied
						&& DecodeCameraPanPod(ptr, bytesN, totalBytes, seq, panSpeedPxPerFrame, frameWidth))
						return true;
				}

				const Vpv::Skeleton::FrameMemo fm = demand->MemoFor(owner, seq);
				if (!fm.Valid())
					return false;

				// 2. Non-mutating memo prefix read (handles variable-length CRD4 records with appended block sections).
				std::array<uint8_t, CameraLink::kRecordPodMaxBytes> recBuf{};
				size_t totalBytes = 0;
				const size_t copied = fm.memo->CopyPublishedPrefix(
					pid, seq, recBuf.data(), recBuf.size(), VpSkeleton::VariantKey(), &totalBytes);
				if (copied >= sizeof(uint32_t)
					&& DecodeCameraPanPod(recBuf.data(), copied, totalBytes, seq, panSpeedPxPerFrame, frameWidth))
					return true;

				// 3. Render-thread get-or-compute Acquire (guarded so SkeletonMemo::Fail() is never polluted).
				if (!fm.memo->OnRenderThread())
					return false;
				const bool hasFill = fm.memo->HasOwnerFill(pid, VpSkeleton::AcquireForm::Cpu);
				const bool ready = fm.memo->HasReadyCpu(pid, seq);
				if (!ready && (!hasFill || fm.memo->Released(seq) || !AheadAdmittedProduct(*fm.memo, pid, seq)))
					return false;
				const VpSkeleton::AcquireResult ar = hasFill
					? fm.memo->Acquire(pid, seq, VpSkeleton::AcquireForm::Cpu)
					: fm.memo->TryReadPublishedCpu(pid, seq);
				return ar.Ok() && ar.cpu != nullptr && ar.cpuBytes > 0
					&& DecodeCameraPanPod(ar.cpu, ar.cpuBytes, ar.cpuBytes, seq, panSpeedPxPerFrame, frameWidth);
			};

			return tryProduct(VpSkeleton::kP9CameraSmoothed)
				|| tryProduct(VpSkeleton::kP7CameraFit);
		}

		bool AcquireP11BlockMeans(uint64_t seq, int frameW, int frameH,
			std::vector<float>& outMeanY, std::vector<float>& outMaxY, std::vector<float>& outCoverage,
			int& gridW, int& gridH, int& blockSize)
		{
			gridW = 0;
			gridH = 0;
			blockSize = 16;
			if (seq == 0u || frameW <= 0 || frameH <= 0)
				return false;
			const std::vector<const void*> owners = VpFrameAnalysis::SourceFrameTap::StoreOwners();
			if (owners.size() != 1)
				return false;
			Vpv::Skeleton::IExternalDemand* demand = Vpv::Skeleton::Demand();
			if (!demand)
				return false;
			const void* owner = owners[0];

			// 1. Non-mutating lane lease read (safe on any thread).
			const VpSkeleton::LaneLease lease = demand->LeaseFor(owner, VpSkeleton::kP11RegionBlockStats);
			if (lease.Valid() && lease.bytes != nullptr && lease.bytes->Bytes() > 0)
			{
				std::vector<uint8_t> buf;
				const VpSkeleton::PublishedRead pr = VpSkeleton::ReadPublishedBytes(
					lease, VpSkeleton::kP11RegionBlockStats, seq, lease.bytes->Bytes(),
					[&buf](const uint8_t* src, size_t n) { buf.assign(src, src + n); });
				if (pr == VpSkeleton::PublishedRead::Copied
					&& UnpackP11Payload(buf.data(), buf.size(), frameW, frameH, outMeanY, outMaxY, outCoverage, gridW, gridH, blockSize))
					return true;
			}

			const Vpv::Skeleton::FrameMemo fm = demand->MemoFor(owner, seq);
			if (!fm.Valid())
				return false;

			// 2. W4-SEAL-FIX (H-2): query exact Ready CPU byte count BEFORE allocating (0 bytes when absent).
			size_t pubBytes = 0;
			if (fm.memo->HasReadyCpu(VpSkeleton::kP11RegionBlockStats, seq, VpSkeleton::VariantKey(), &pubBytes) && pubBytes > 0)
			{
				const size_t kStrideBytes = static_cast<size_t>(RegionEvidence::kPrecursorChannels) * sizeof(float);
				if ((pubBytes % kStrideBytes) == 0)
				{
					std::vector<uint8_t> buf(pubBytes);
					if (fm.memo->CopyPublished(VpSkeleton::kP11RegionBlockStats, seq, buf.data(), pubBytes)
						&& UnpackP11Payload(buf.data(), pubBytes, frameW, frameH, outMeanY, outMaxY, outCoverage, gridW, gridH, blockSize))
						return true;
				}
			}

			// 3. Render-thread get-or-compute Acquire (guarded so SkeletonMemo::Fail() is never polluted).
			if (!fm.memo->OnRenderThread())
				return false;
			const bool ready = fm.memo->HasReadyCpu(VpSkeleton::kP11RegionBlockStats, seq);
			if (!ready && (!fm.memo->HasOwnerFill(VpSkeleton::kP11RegionBlockStats, VpSkeleton::AcquireForm::Cpu)
				|| fm.memo->Released(seq) || !AheadAdmittedProduct(*fm.memo, VpSkeleton::kP11RegionBlockStats, seq)))
				return false;
			const VpSkeleton::AcquireResult ar = fm.memo->Acquire(VpSkeleton::kP11RegionBlockStats, seq, VpSkeleton::AcquireForm::Cpu);
			return ar.Ok() && ar.cpu != nullptr && ar.cpuBytes > 0
				&& UnpackP11Payload(ar.cpu, ar.cpuBytes, frameW, frameH, outMeanY, outMaxY, outCoverage, gridW, gridH, blockSize);
		}

		void RecordCaptureSequence(const void* owner, uint64_t captureCounter, int64_t timestampTicks, uint64_t sourceSeq)
		{
			if (!owner || captureCounter == 0 || sourceSeq == 0)
				return;
			const uint64_t gen = VpFrameAnalysis::SourceFrameTap::Generation(owner);
			CaptureSeqTable& t = CaptureSeqs();
			std::lock_guard<std::mutex> lock(t.mutex);
			CaptureSeqOwnerRing& ring = t.owners[owner];
			CaptureSeqEntry& slot = ring.entries[ring.next];
			slot.captureCounter = captureCounter;
			slot.timestampTicks = timestampTicks;
			slot.sourceSeq = sourceSeq;
			slot.storeGeneration = gen;
			slot.valid = true;
			ring.next = (ring.next + 1) % kCaptureSeqRingSize;
		}

		void ClearCaptureSequences(const void* owner)
		{
			if (!owner)
				return;
			CaptureSeqTable& t = CaptureSeqs();
			std::lock_guard<std::mutex> lock(t.mutex);
			t.owners.erase(owner);
		}

		bool ResolveCaptureSequenceForOwner(const void* owner, uint64_t captureCounter, int64_t timestampTicks, uint64_t& sourceSeqOut)
		{
			sourceSeqOut = 0;
			if (!owner || captureCounter == 0)
				return false;
			const uint64_t gen = VpFrameAnalysis::SourceFrameTap::Generation(owner);
			CaptureSeqTable& t = CaptureSeqs();
			std::lock_guard<std::mutex> lock(t.mutex);
			const auto it = t.owners.find(owner);
			if (it == t.owners.end())
				return false;
			const CaptureSeqOwnerRing& ring = it->second;
			for (size_t i = 0; i < kCaptureSeqRingSize; ++i)
			{
				const size_t idx = (ring.next + kCaptureSeqRingSize - 1 - i) % kCaptureSeqRingSize;
				const CaptureSeqEntry& e = ring.entries[idx];
				if (!e.valid || e.captureCounter != captureCounter || e.storeGeneration != gen)
					continue;
				if (timestampTicks != 0 && e.timestampTicks != 0 && e.timestampTicks != timestampTicks)
					continue;
				sourceSeqOut = e.sourceSeq;
				return true;
			}
			return false;
		}

		bool ResolveCaptureSequence(uint64_t captureCounter, int64_t timestampTicks, uint64_t& sourceSeqOut)
		{
			sourceSeqOut = 0;
			if (captureCounter == 0)
				return false;
			const std::vector<const void*> owners = VpFrameAnalysis::SourceFrameTap::StoreOwners();
			if (owners.size() != 1)
				return false;
			return ResolveCaptureSequenceForOwner(owners[0], captureCounter, timestampTicks, sourceSeqOut);
		}

		bool AcquireValidatedActivePictureForOwner(const void* owner, uint64_t seq, int rasterW, int rasterH, ActivePictureRect& out)
		{
			out = ActivePictureRect{};
			if (!owner || seq == 0 || rasterW <= 0 || rasterH <= 0)
				return false;
			VpUnit::SourceStats::Record rec{};
			const char* why = nullptr;
			if (!AcquireSourceStatsForOwner(owner, seq, rec, &why))
				return false;
			const VpUnit::SourceStats::ValidatedActivePicture pic =
				VpUnit::SourceStats::ActivePictureFromStats(rec, rasterW, rasterH);
			out.readableNoBars = pic.readableNoBars;
			if (!pic.valid)
				return false;
			out.valid = true;
			out.left = pic.left;
			out.top = pic.top;
			out.right = pic.right;
			out.bottom = pic.bottom;
			return true;
		}
	}
}
