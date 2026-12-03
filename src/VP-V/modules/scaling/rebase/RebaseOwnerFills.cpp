// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include <pch.h>
#include "RebaseOwnerFills.h"

#include <VP-V/core/ComputeOnce.h>
#include <VP-V/core/hub/ExtensionHub.h>
#include <VP-V/modules/control/skeleton/SkeletonFacts.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>

namespace VpRebase
{
	namespace OwnerFills
	{
		namespace
		{
			namespace RE = RendererExtension;

			constexpr uint32_t kFlagChangedH = 1u << 0;
			constexpr uint32_t kFlagChangedV = 1u << 1;
			constexpr uint32_t kFlagKernelChanged = 1u << 2;
			constexpr uint32_t kFlagPreview = 1u << 3;
			constexpr size_t kMaxHosts = 32;

			const void* P6ResultTag()
			{
				static const int tag = 0;
				return &tag;
			}

			struct DecisionEntry
			{
				Decision decision;
				double fadeUsH = 0.0;
				double fadeUsV = 0.0;
				double periodUs = 0.0;
				uint64_t stamp = 0;
			};

			struct RunnerEntry
			{
				EntranceAheadRunner runner;
				EntranceSourceCheck eligible;
				uint64_t stamp = 0;
			};

			struct AheadEntry
			{
				bool active = false;
				uint64_t stamp = 0;
			};

			struct State
			{
				std::mutex mutex;
				uint64_t nextStamp = 1;
				std::map<const void*, DecisionEntry> decisions;
				std::map<const void*, RunnerEntry> runners;
				std::map<const void*, AheadEntry> aheadActive;
			};

			// Leaked singleton: survives static destruction order cleanly (same contract as CodingEvidence::Hub).
			State& HubState()
			{
				static State* s = new State();
				return *s;
			}

			template <typename MapT>
			void TrimOldestLocked(MapT& m)
			{
				while (m.size() >= kMaxHosts)
				{
					auto oldest = m.begin();
					for (auto it = m.begin(); it != m.end(); ++it)
					{
						if (it->second.stamp < oldest->second.stamp)
							oldest = it;
					}
					m.erase(oldest);
				}
			}

			struct P6ViewHold
			{
				EntranceAheadRunResult result;
			};

			double AdvanceFadeWeight(double currentWeight, uint64_t deltaFrames, double fadeUs, double periodUs)
			{
				if (!(currentWeight < 1.0))
					return 1.0;
				if (!(fadeUs > 0.0) || !(periodUs > 0.0))
					return 1.0;
				const double nextW = currentWeight + (static_cast<double>(deltaFrames) * periodUs) / fadeUs;
				return nextW >= 1.0 ? 1.0 : (nextW < 0.0 ? 0.0 : nextW);
			}

			class RebaseOwnerModule final : public Vpv::Hub::ISkeletonModule
			{
			public:
				const char* Name() const override { return "scaling.rebase.owner_fills"; }

				void OnLifecycle(RE::LifecycleFacts& f) override
				{
					if (f.host && (f.kind == RE::Lifecycle::GpuReleased || f.kind == RE::Lifecycle::Shutdown))
						ClearHost(f.host);
				}

				bool OnFrame(RE::FrameContext& c) override
				{
					if (c.phase != RE::FramePhase::Begin && c.phase != RE::FramePhase::Entrance)
						return false;
					if (c.host && Vpv::Hub::ExtensionHub::Instance().OriginalPathway(c.host))
						return false;
					if (!registered_.load(std::memory_order_acquire))
					{
						if (EnsureRebaseOwnerFillsRegistered(nullptr))
							registered_.store(true, std::memory_order_release);
					}
					return false;
				}

			private:
				std::atomic<bool> registered_{ false };
			};
		}

		void SerialiseDecision(const Decision& d, bool isPreview, std::vector<uint8_t>& out)
		{
			DecisionRecord rec{};
			rec.magic = kDecisionMagic;
			rec.version = kDecisionRecordVersion;
			rec.seq = d.seq;
			rec.factorH = d.axis[kH].factor;
			rec.fromH = d.axis[kH].from;
			rec.weightH = d.axis[kH].weight;
			rec.factorV = d.axis[kV].factor;
			rec.fromV = d.axis[kV].from;
			rec.weightV = d.axis[kV].weight;
			rec.kernel = static_cast<int32_t>(d.kernel);
			rec.flags = (d.axis[kH].changed ? kFlagChangedH : 0u)
				| (d.axis[kV].changed ? kFlagChangedV : 0u)
				| (d.kernelChanged ? kFlagKernelChanged : 0u)
				| (isPreview ? kFlagPreview : 0u);
			out.resize(sizeof(DecisionRecord));
			std::memcpy(out.data(), &rec, sizeof(DecisionRecord));
		}

		bool DeserialiseDecision(const uint8_t* data, size_t size, Decision& out, bool* isPreview)
		{
			if (!data || size != sizeof(DecisionRecord))
				return false;
			DecisionRecord rec{};
			std::memcpy(&rec, data, sizeof(DecisionRecord));
			if (rec.magic != kDecisionMagic || rec.version != kDecisionRecordVersion)
				return false;
			out = Decision();
			out.seq = rec.seq;
			out.axis[kH].factor = rec.factorH;
			out.axis[kH].from = rec.fromH;
			out.axis[kH].weight = rec.weightH;
			out.axis[kH].changed = (rec.flags & kFlagChangedH) != 0u;
			out.axis[kV].factor = rec.factorV;
			out.axis[kV].from = rec.fromV;
			out.axis[kV].weight = rec.weightV;
			out.axis[kV].changed = (rec.flags & kFlagChangedV) != 0u;
			out.kernel = static_cast<int>(rec.kernel);
			out.kernelChanged = (rec.flags & kFlagKernelChanged) != 0u;
			if (isPreview)
				*isPreview = (rec.flags & kFlagPreview) != 0u;
			return true;
		}

		bool DecisionOf(const VpSkeleton::AcquireResult& r, Decision& out, bool* isPreview)
		{
			if (!r.Ok() || !r.cpu || r.cpuBytes != sizeof(DecisionRecord))
				return false;
			return DeserialiseDecision(r.cpu, r.cpuBytes, out, isPreview);
		}

		Decision PreviewDecision(const Decision& current, uint64_t targetSeq, double fadeUsH, double fadeUsV, double periodUs)
		{
			Decision p = current;
			p.seq = targetSeq;
			p.axis[kH].changed = false;
			p.axis[kV].changed = false;
			p.kernelChanged = false;
			if (targetSeq <= current.seq)
				return p;
			const uint64_t delta = targetSeq - current.seq;
			const double fadeUs[kAxes] = { fadeUsH, fadeUsV };
			for (int a = 0; a < kAxes; ++a)
			{
				p.axis[a].weight = AdvanceFadeWeight(current.axis[a].weight, delta, fadeUs[a], periodUs);
				if (!(p.axis[a].weight < 1.0))
					p.axis[a].from = p.axis[a].factor;
			}
			return p;
		}

		void PublishDecision(const void* host, const Decision& d, double fadeUsH, double fadeUsV, double periodUs)
		{
			if (!host)
				return;
			State& st = HubState();
			std::lock_guard<std::mutex> lk(st.mutex);
			if (st.decisions.find(host) == st.decisions.end())
				TrimOldestLocked(st.decisions);
			DecisionEntry& e = st.decisions[host];
			e.decision = d;
			e.fadeUsH = fadeUsH;
			e.fadeUsV = fadeUsV;
			e.periodUs = periodUs;
			e.stamp = st.nextStamp++;
		}

		bool HasDecision(const void* host)
		{
			if (!host)
				return false;
			State& st = HubState();
			std::lock_guard<std::mutex> lk(st.mutex);
			return st.decisions.find(host) != st.decisions.end();
		}

		void ClearDecision(const void* host)
		{
			if (!host)
				return;
			State& st = HubState();
			std::lock_guard<std::mutex> lk(st.mutex);
			st.decisions.erase(host);
		}

		void SetEntranceRunner(const void* host, EntranceAheadRunner runner, EntranceSourceCheck eligible)
		{
			if (!host)
				return;
			State& st = HubState();
			std::lock_guard<std::mutex> lk(st.mutex);
			if (!runner)
			{
				st.runners.erase(host);
				return;
			}
			if (st.runners.find(host) == st.runners.end())
				TrimOldestLocked(st.runners);
			RunnerEntry& e = st.runners[host];
			e.runner = std::move(runner);
			e.eligible = std::move(eligible);
			e.stamp = st.nextStamp++;
		}

		void ClearEntranceRunner(const void* host)
		{
			if (!host)
				return;
			State& st = HubState();
			std::lock_guard<std::mutex> lk(st.mutex);
			st.runners.erase(host);
		}

		void SetEntranceAheadActive(const void* host, bool active)
		{
			if (!host)
				return;
			State& st = HubState();
			std::lock_guard<std::mutex> lk(st.mutex);
			if (!active)
			{
				st.aheadActive.erase(host);
				return;
			}
			if (st.aheadActive.find(host) == st.aheadActive.end())
				TrimOldestLocked(st.aheadActive);
			AheadEntry& e = st.aheadActive[host];
			e.active = true;
			e.stamp = st.nextStamp++;
		}

		bool IsEntranceAheadActive(const void* host)
		{
			if (!host)
				return false;
			State& st = HubState();
			std::lock_guard<std::mutex> lk(st.mutex);
			const auto it = st.aheadActive.find(host);
			return it != st.aheadActive.end() && it->second.active;
		}

		void ClearHost(const void* host)
		{
			if (!host)
				return;
			State& st = HubState();
			std::lock_guard<std::mutex> lk(st.mutex);
			st.decisions.erase(host);
			st.runners.erase(host);
			st.aheadActive.erase(host);
		}

		const void* OwnedEntranceOf(const VpSkeleton::AcquireResult& r)
		{
			if (!r.Ok() || r.gpu.textureSet != P6ResultTag() || !r.gpu.keepAlive)
				return nullptr;
			const P6ViewHold* hold = static_cast<const P6ViewHold*>(r.gpu.keepAlive.get());
			if (!hold)
				return nullptr;
			if (hold->result.liveRingGen
				&& hold->result.liveRingGen->load(std::memory_order_acquire) != hold->result.ringGen)
				return nullptr;
			return hold->result.ownedEntrance;
		}

		bool EntranceResultOf(const VpSkeleton::AcquireResult& r, EntranceAheadRunResult& out)
		{
			if (!r.Ok() || r.gpu.textureSet != P6ResultTag() || !r.gpu.keepAlive)
				return false;
			const P6ViewHold* hold = static_cast<const P6ViewHold*>(r.gpu.keepAlive.get());
			if (!hold)
				return false;
			if (hold->result.liveRingGen
				&& hold->result.liveRingGen->load(std::memory_order_acquire) != hold->result.ringGen)
				return false;
			out = hold->result;
			return true;
		}

		VpSkeleton::OwnerFill MakeP0OwnerFill()
		{
			VpSkeleton::OwnerFill f;
			f.renderThreadOnly = false;
			f.frameScoped = false;
			f.view = false;
			f.historyFrames = 1;
			f.jobClass = VpSkeleton::JobClass::Core;
			f.aheadDepth = 1;
			f.aheadBy = "entrance B-ahead";
			f.aheadActive = &IsEntranceAheadActive;
			f.fill = [](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) -> bool
			{
				if (!req.host)
				{
					out.declineReason = "p0: no host";
					return false;
				}
				DecisionEntry entry;
				bool found = false;
				{
					State& st = HubState();
					std::lock_guard<std::mutex> lk(st.mutex);
					const auto it = st.decisions.find(req.host);
					if (it != st.decisions.end())
					{
						entry = it->second;
						found = true;
					}
				}
				if (!found)
				{
					out.declineReason = "p0: rebase decision not published for host";
					return false;
				}
				if (entry.decision.seq != 0 && req.seq < entry.decision.seq)
				{
					out.declineReason = "p0: rebase decision sequence behind current frame";
					return false;
				}
				const bool isPreview = req.seq > entry.decision.seq;
				const Decision d = isPreview
					? PreviewDecision(entry.decision, req.seq, entry.fadeUsH, entry.fadeUsV, entry.periodUs)
					: entry.decision;
				VPV_COMPUTE_ONCE_AT("P0", req.seq, 0);
				SerialiseDecision(d, isPreview, out.bytes);
				return true;
			};
			return f;
		}

		VpSkeleton::OwnerFill MakeP6OwnerFill()
		{
			VpSkeleton::OwnerFill f;
			f.renderThreadOnly = true;
			f.frameScoped = true;
			// Backed in-place by EntranceSegment's entranceRing (0 extra VRAM allocations, 0 duplicate compute).
			f.view = true;
			f.jobClass = VpSkeleton::JobClass::Fill;
			f.aheadDepth = 1;
			f.aheadBy = "entrance B-ahead";
			f.aheadActive = &IsEntranceAheadActive;
			f.fill = [](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo& memo, VpSkeleton::OwnerFillOutput& out) -> bool
			{
				if (!req.host)
				{
					out.declineReason = "p6: no host";
					return false;
				}
				EntranceAheadRunner runner;
				EntranceSourceCheck eligible;
				{
					State& st = HubState();
					std::lock_guard<std::mutex> lk(st.mutex);
					const auto it = st.runners.find(req.host);
					if (it != st.runners.end())
					{
						runner = it->second.runner;
						eligible = it->second.eligible;
					}
				}
				if (!runner)
				{
					out.declineReason = "p6: entrance runner not registered";
					return false;
				}
				if (eligible && !eligible(req.seq, out.declineReason))
				{
					if (out.declineReason.empty())
						out.declineReason = "p6: source planes not eligible for entrance ahead";
					return false;
				}

				// P-10: acquire B's luma (plane 1) and chroma (plane 2) views through kP13SourceRing.
				const VpSkeleton::AcquireResult rLuma = memo.Acquire(VpSkeleton::kP13SourceRing, req.seq, VpSkeleton::AcquireForm::Gpu);
				if (!rLuma.Ok() || !rLuma.gpu.resource)
				{
					out.declineReason = "p6: B luma plane not offered";
					return false;
				}
				VpSkeleton::VariantKey chromaKey;
				chromaKey.plane = 2;
				const VpSkeleton::AcquireResult rChroma = memo.Acquire(VpSkeleton::kP13SourceRing, req.seq, VpSkeleton::AcquireForm::Gpu, chromaKey);
				if (!rChroma.Ok() || !rChroma.gpu.resource)
				{
					out.declineReason = "p6: B chroma plane not offered";
					return false;
				}

				// Acquire kP0RebaseDecision (CPU) for req.seq (exact current or non-mutating N+1 preview).
				const VpSkeleton::AcquireResult rP0 = memo.Acquire(VpSkeleton::kP0RebaseDecision, req.seq, VpSkeleton::AcquireForm::Cpu);
				EntranceAheadRunRequest runReq;
				if (!rP0.Ok() || !DecisionOf(rP0, runReq.decision))
				{
					out.declineReason = "p6: rebase decision unavailable";
					return false;
				}

				// H-01 / H-02: pass host, sequence, P13 textures, and P0 decision; defer optional kP3AnalysisField
				// acquisition to stateful entrance stages AFTER FieldAhead succeeds (prevents latching Entry::Declined
				// and false "Fallbacks engaged" entries on stateless rebase or before FieldAhead runs).
				runReq.host = req.host;
				runReq.seq = req.seq;
				runReq.aSequence = req.seq > 0 ? req.seq - 1 : 0;
				runReq.lumaTex = rLuma.gpu.resource;
				runReq.chromaTex = rChroma.gpu.resource;
				runReq.acquireP3 = [&memo](uint64_t targetSeq) -> void*
				{
					const VpSkeleton::AcquireResult rP3 = memo.Acquire(VpSkeleton::kP3AnalysisField, targetSeq, VpSkeleton::AcquireForm::Gpu);
					return (rP3.Ok() && rP3.gpu.resource) ? rP3.gpu.resource : nullptr;
				};

				VPV_COMPUTE_ONCE_AT("P6", req.seq, 0);
				EntranceAheadRunResult runRes;
				if (!runner(runReq, runRes) || !runRes.outLumaTex)
				{
					out.declineReason = runRes.declineReason.empty() ? "p6: entrance ahead runner declined" : runRes.declineReason;
					return false;
				}

				std::shared_ptr<P6ViewHold> hold = std::make_shared<P6ViewHold>();
				hold->result = std::move(runRes);
				out.scope = VpSkeleton::OwnerFillOutput::Scope::Frame;
				out.gpu.resource = hold->result.outLumaTex;
				out.gpu.view = hold->result.outChromaTex;
				out.gpu.textureSet = P6ResultTag();
				out.gpu.width = hold->result.width;
				out.gpu.height = hold->result.height;
				out.gpu.bytes = 0;   // P-10: 0 extra VRAM (in-place view over entranceRing)
				out.gpu.keepAlive = std::static_pointer_cast<void>(hold);
				return true;
			};
			return f;
		}

		bool EnsureRebaseOwnerFillsRegistered(Vpv::Skeleton::IExternalDemand* demand)
		{
			if (demand == nullptr)
				demand = static_cast<Vpv::Skeleton::IExternalDemand*>(
					Vpv::Hub::ExtensionHub::Instance().Query(Vpv::Skeleton::kExternalDemandQueryId));
			if (demand == nullptr)
				return false;
			const VpSkeleton::SkeletonMemo::Registration r0 =
				demand->RegisterOwnerFill(VpSkeleton::kP0RebaseDecision, VpSkeleton::AcquireForm::Cpu, kUnit, MakeP0OwnerFill());
			const VpSkeleton::SkeletonMemo::Registration r6 =
				demand->RegisterOwnerFill(VpSkeleton::kP6EntranceAhead, VpSkeleton::AcquireForm::Gpu, kUnit, MakeP6OwnerFill());
			const bool ok0 = r0 == VpSkeleton::SkeletonMemo::Registration::Registered
				|| r0 == VpSkeleton::SkeletonMemo::Registration::AlreadyRegistered;
			const bool ok6 = r6 == VpSkeleton::SkeletonMemo::Registration::Registered
				|| r6 == VpSkeleton::SkeletonMemo::Registration::AlreadyRegistered;
			return ok0 && ok6;
		}

		void RegisterRebaseOwnerModule()
		{
			static bool registered = false;
			if (registered)
				return;
			registered = true;
			Vpv::Hub::ExtensionHub::Instance().AddModule(std::unique_ptr<Vpv::Hub::ISkeletonModule>(new RebaseOwnerModule()));
		}
	}
}
