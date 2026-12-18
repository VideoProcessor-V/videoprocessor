// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include <pch.h>
#include "RebaseOwnerFills.h"
#include <VP-V/modules/input/capture/SourcePlanes.h>
#include <VP-V/core/ComputeOnce.h>
#include <VP-V/core/PipelineSlots.h>
#include <VP-V/core/hub/ExtensionHub.h>
#include <VP-V/modules/control/skeleton/SkeletonFacts.h>
#include <VP-V/modules/input/capture/SourcePlanes.h>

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

			// D1 / F-10: the re-based planes per host (A, B, crossfade-from, and spares without evicting active slots).
			constexpr size_t kMaxRebasedOffers = 6;
			// One published set with the stamp that says whether its slot textures still hold it: the slot the planes came from, that slot's
			// run number at publication (every re-base Apply into the slot, which overwrites or recreates its textures, bumps it), and each
			// plane's texture identity and size.
			struct StampedSet
			{
				std::shared_ptr<const Vpv::Capture::SourcePlaneSet> set;
				int slot = 0;
				uint64_t run = 0;
				uint64_t generation = 0;
				const void* tex[4] = { nullptr, nullptr, nullptr, nullptr };
				int w[4] = { 0, 0, 0, 0 };
				int h[4] = { 0, 0, 0, 0 };
			};
			constexpr int kRebaseSlots = 3;   // SourceRebase::Module::kSlots
			constexpr int kRebaseSlotCrossfade = 2;   // SourceRebase::Module::kSlotCrossfade
			struct RebasedEntry
			{
				std::vector<StampedSet> sets;
				uint64_t slotRun[kRebaseSlots] = { 0, 0, 0 };
				uint64_t stamp = 0;
			};

			// R9-F5-D2-L1: verify every stamped invariant (slot, run, entrance generation, and each plane's
			// texture identity and dimensions). Checks slotRun BEFORE dereferencing any pl_tex so a reused
			// or released slot never touches a destroyed handle.
			bool StampedSetCurrentLocked(const RebasedEntry& entry, const StampedSet& s)
			{
				if (!s.set || s.slot < 0 || s.slot >= kRebaseSlots)
					return false;
				if (s.run != entry.slotRun[s.slot])
					return false;
				if (s.generation != static_cast<uint64_t>(s.set->generation))
					return false;
				if (s.set->planes <= 0 || s.set->planes > 4)
					return false;
				for (int i = 0; i < s.set->planes; ++i)
				{
					const pl_tex t = s.set->tex[size_t(i)];
					if (t != s.tex[i])
						return false;
					if (t != nullptr && (t->params.w != s.w[i] || t->params.h != s.h[i]))
						return false;
				}
				return true;
			}

			const void* RebasedFactsTag()
			{
				static const int tag = 3;   // distinct values prevent /OPT:ICF COMDAT merging (as SourcePlanes' tags)
				return &tag;
			}

			struct State
			{
				std::mutex mutex;
				uint64_t nextStamp = 1;
				std::map<const void*, DecisionEntry> decisions;
				std::map<const void*, RunnerEntry> runners;
				std::map<const void*, AheadEntry> aheadActive;
				std::map<const void*, RebasedEntry> rebased;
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

			void PruneStaleRebasedPlanes(const void* host)
			{
				if (host == nullptr)
					return;
				State& st = HubState();
				std::lock_guard<std::mutex> lk(st.mutex);
				const auto it = st.rebased.find(host);
				if (it == st.rebased.end())
					return;
				auto& sets = it->second.sets;
				sets.erase(std::remove_if(sets.begin(), sets.end(),
					[&](const StampedSet& s) { return !StampedSetCurrentLocked(it->second, s); }),
					sets.end());
			}

			class RebaseOwnerModule final : public Vpv::Hub::ISkeletonModule
			{
			public:
				const char* Name() const override { return "scaling.rebase.owner_fills"; }

				void OnLifecycle(RE::LifecycleFacts& f) override
				{
					if (f.host && (f.kind == RE::Lifecycle::GpuReleased || f.kind == RE::Lifecycle::Shutdown ||
						(f.kind == RE::Lifecycle::SettingsApplied && f.code != 0)))
						ClearHost(f.host);
				}

				bool OnFrame(RE::FrameContext& c) override
				{
					if (c.phase != RE::FramePhase::Begin && c.phase != RE::FramePhase::Entrance)
						return false;
					if (c.phase == RE::FramePhase::Begin && c.host)
						PruneStaleRebasedPlanes(c.host);   // F-10: preserve current slot sets across cadence repeats; prune stale ones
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
			rec.latentQuantStepCodes = (std::isfinite(d.latentQuantStepCodes) && d.latentQuantStepCodes > 0.0f)
				? d.latentQuantStepCodes : 1.0f;
			rec.bitDepthOrigin = d.bitDepthOrigin;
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
			out.latentQuantStepCodes = (std::isfinite(rec.latentQuantStepCodes) && rec.latentQuantStepCodes > 0.0f)
				? rec.latentQuantStepCodes : 1.0f;
			out.bitDepthOrigin = rec.bitDepthOrigin;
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
			st.rebased.erase(host);
		}

		uint8_t RebasedStage()
		{
			return VpSkeleton::VariantKey::StageAfter(static_cast<uint8_t>(PipelineSlots::Id::ScalingRebase));
		}

		VpSkeleton::VariantKey RebasedPlaneKey(int plane1Based, uint32_t width, uint32_t height)
		{
			VpSkeleton::VariantKey k;
			k.stage = RebasedStage();
			k.plane = static_cast<uint8_t>(plane1Based >= 1 && plane1Based <= 4 ? plane1Based : 255);
			if (width != 0u && height != 0u)
			{
				k.width = width;
				k.height = height;
			}
			return k;
		}

		void NoteRebaseApply(const void* host, int slot)
		{
			if (host == nullptr || slot < 0 || slot >= kRebaseSlots)
				return;
			State& st = HubState();
			std::lock_guard<std::mutex> lk(st.mutex);
			if (st.rebased.find(host) == st.rebased.end())
				TrimOldestLocked(st.rebased);
			RebasedEntry& e = st.rebased[host];
			++e.slotRun[slot];
			e.stamp = st.nextStamp++;
		}

		void NoteRebaseRelease(const void* host)
		{
			if (host == nullptr)
				return;
			State& st = HubState();
			std::lock_guard<std::mutex> lk(st.mutex);
			const auto it = st.rebased.find(host);
			if (it == st.rebased.end())
				return;
			for (int slot = 0; slot < kRebaseSlots; ++slot)
				++it->second.slotRun[slot];
			it->second.sets.clear();
		}

		void NoteTexturesReleased(const void* const* textures, size_t count)
		{
			if (textures == nullptr || count == 0)
				return;
			State& st = HubState();
			std::lock_guard<std::mutex> lk(st.mutex);
			for (auto& kv : st.rebased)
			{
				RebasedEntry& entry = kv.second;
				for (StampedSet& s : entry.sets)
				{
					bool matched = false;
					for (int p = 0; p < 4 && !matched; ++p)
					{
						if (s.tex[p] == nullptr)
							continue;
						for (size_t j = 0; j < count; ++j)
						{
							if (textures[j] != nullptr && s.tex[p] == textures[j])
							{
								matched = true;
								break;
							}
						}
					}
					if (matched)
					{
						// Tombstone in place rather than erasing: bump slotRun and clear stored texture handles
						// so StampedSetCurrentLocked rejects before any pl_tex dereference (UAF-safe and ABA-safe),
						// while MakeP38OwnerFill preserves the exact "slot was re-used by a later entrance run"
						// diagnostic. Bounded by kMaxRebasedOffers (4) and cleared each frame at Begin.
						if (s.slot >= 0 && s.slot < kRebaseSlots)
							++entry.slotRun[s.slot];
						for (int p = 0; p < 4; ++p)
						{
							s.tex[p] = nullptr;
							s.w[p] = 0;
							s.h[p] = 0;
						}
					}
				}
			}
		}

		void PublishRebasedPlanes(const void* host, uint64_t seq, const pl_frame& rebased, int slot, uint64_t generation)
		{
			if (host == nullptr || seq == 0 || rebased.num_planes <= 0 || rebased.planes[0].texture == nullptr)
				return;
			const std::shared_ptr<Vpv::Capture::SourcePlaneSet> set = std::make_shared<Vpv::Capture::SourcePlaneSet>();
			set->seq = seq;
			set->generation = static_cast<int64_t>(generation);   // the entrance generation the planes were made in
			set->planes = rebased.num_planes < 4 ? rebased.num_planes : 4;
			for (int i = 0; i < set->planes; ++i)
			{
				set->tex[size_t(i)] = rebased.planes[i].texture;
				set->components[size_t(i)] = rebased.planes[i].components;
				for (int c = 0; c < 4; ++c)
					set->componentMapping[size_t(i)][size_t(c)] = rebased.planes[i].component_mapping[c];
			}
			set->repr = rebased.repr;
			set->color = rebased.color;
			set->crop = rebased.crop;
			set->sourceBits = rebased.repr.bits.color_depth > 0 ? rebased.repr.bits.color_depth : rebased.repr.bits.sample_depth;
			set->rgb = rebased.repr.sys == PL_COLOR_SYSTEM_RGB;
			set->fullRange = rebased.repr.levels == PL_COLOR_LEVELS_FULL;
			set->origin = "re-base stage";
			State& st = HubState();
			std::lock_guard<std::mutex> lk(st.mutex);
			if (st.rebased.find(host) == st.rebased.end())
				TrimOldestLocked(st.rebased);
			RebasedEntry& e = st.rebased[host];
			e.stamp = st.nextStamp++;
			StampedSet stamped;
			stamped.set = set;
			stamped.slot = slot >= 0 && slot < kRebaseSlots ? slot : 0;
			stamped.run = e.slotRun[stamped.slot];
			stamped.generation = generation;
			for (int i = 0; i < set->planes; ++i)
			{
				stamped.tex[i] = set->tex[size_t(i)];
				stamped.w[i] = set->tex[size_t(i)] != nullptr ? set->tex[size_t(i)]->params.w : 0;
				stamped.h[i] = set->tex[size_t(i)] != nullptr ? set->tex[size_t(i)]->params.h : 0;
			}
			for (StampedSet& s : e.sets)
				if (s.set && s.set->seq == seq && s.slot == stamped.slot)
				{
					s = stamped;   // F-10: replace only same frame AND same slot (keep Path::Main and Path::CrossfadeFrom distinct)
					return;
				}
			if (e.sets.size() >= kMaxRebasedOffers)
				e.sets.erase(e.sets.begin());
			e.sets.push_back(stamped);
		}

		bool HasPublishedRebasedPlane(uint64_t seq, int planeIndex, const void* tex, int texW, int texH, const void* host)
		{
			if (seq == 0u || planeIndex < 0 || planeIndex >= 4 || tex == nullptr)
				return false;
			State& st = HubState();
			std::lock_guard<std::mutex> lk(st.mutex);
			auto entryMatches = [&](const RebasedEntry& entry) -> bool {
				for (const StampedSet& s : entry.sets)
				{
					if (s.set && s.set->seq == seq && planeIndex < s.set->planes
						&& StampedSetCurrentLocked(entry, s)
						&& (s.tex[planeIndex] == tex
							|| (texW > 0 && texH > 0 && s.w[planeIndex] == texW && s.h[planeIndex] == texH)))
						return true;
				}
				return false;
			};
			if (host != nullptr)
			{
				const auto it = st.rebased.find(host);
				return it != st.rebased.end() && entryMatches(it->second);
			}
			for (const auto& kv : st.rebased)
			{
				if (entryMatches(kv.second))
					return true;
			}
			return false;
		}

		bool RebasedStampCurrent(const void* host, const Vpv::Capture::SourcePlaneSet* set)
		{
			if (host == nullptr || set == nullptr)
				return false;
			State& st = HubState();
			std::lock_guard<std::mutex> lk(st.mutex);
			const auto it = st.rebased.find(host);
			if (it == st.rebased.end())
				return false;
			for (const StampedSet& s : it->second.sets)
				if (s.set.get() == set)
					return StampedSetCurrentLocked(it->second, s);
			return false;
		}

		void ClearRebasedPlanes(const void* host)
		{
			if (host == nullptr)
				return;
			State& st = HubState();
			std::lock_guard<std::mutex> lk(st.mutex);
			const auto it = st.rebased.find(host);
			if (it != st.rebased.end())
				it->second.sets.clear();   // the slot run numbers stay: they only ever grow
		}

		const Vpv::Capture::SourcePlaneSet* RebasedFactsOf(const VpSkeleton::AcquireResult& r)
		{
			if (!r.Ok() || r.gpu.textureSet != RebasedFactsTag() || !r.gpu.keepAlive)
				return nullptr;
			const auto* set = static_cast<const Vpv::Capture::SourcePlaneSet*>(r.gpu.keepAlive.get());
			State& st = HubState();
			std::lock_guard<std::mutex> lk(st.mutex);
			for (const auto& kv : st.rebased)
				for (const StampedSet& s : kv.second.sets)
					if (s.set.get() == set)
						return StampedSetCurrentLocked(kv.second, s) ? set : nullptr;
			return nullptr;   // F-05: fail closed when entry/host was erased or released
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
				runReq.lumaTex = rLuma.gpu.resource; runReq.lumaFacts = Vpv::Capture::SourcePlanes::FactsOf(rLuma);
				runReq.chromaTex = rChroma.gpu.resource; runReq.chromaFacts = Vpv::Capture::SourcePlanes::FactsOf(rChroma);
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

		VpSkeleton::OwnerFill MakeP38OwnerFill()
		{
			VpSkeleton::OwnerFill f;
			f.variantAxes = VpSkeleton::VariantKey::kAxisStage | VpSkeleton::VariantKey::kAxisPlane | VpSkeleton::VariantKey::kAxisSize;
			f.renderThreadOnly = true;
			f.frameScoped = true;
			f.view = true;   // 0 bytes: the textures are the re-base stage's own (no ledger grant, no compute)
			f.jobClass = VpSkeleton::JobClass::Core;
			f.fill = [](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) -> bool
			{
				const VpSkeleton::VariantKey& v = req.variant;
				if (req.host == nullptr)
				{
					out.declineReason = "rebased planes: no host";
					return false;
				}
				if (v.stage != RebasedStage())
				{
					out.declineReason = "rebased planes: only the stage after scaling.rebase is served";
					return false;
				}
				const int index = v.plane == 0 ? 0 : int(v.plane) - 1;
				std::shared_ptr<const Vpv::Capture::SourcePlaneSet> set;
				bool foundSeq = false;
				bool anyCurrentForSeq = false;
				bool slotReused = false;
				{
					State& st = HubState();
					std::lock_guard<std::mutex> lk(st.mutex);
					const auto it = st.rebased.find(req.host);
					if (it != st.rebased.end())
					{
						int matchedSlot = -1;
						for (const StampedSet& s : it->second.sets)
						{
							if (!s.set || s.set->seq != req.seq)
								continue;
							foundSeq = true;
							if (!StampedSetCurrentLocked(it->second, s))
							{
								slotReused = true;
								continue;
							}
							anyCurrentForSeq = true;
							const pl_tex planeTex = (index >= 0 && index < s.set->planes) ? s.set->tex[size_t(index)] : nullptr;
							const bool sizeMatches =
								(v.width == 0u || (planeTex != nullptr && static_cast<uint32_t>(planeTex->params.w) == v.width))
								&& (v.height == 0u || (planeTex != nullptr && static_cast<uint32_t>(planeTex->params.h) == v.height));
							if (!sizeMatches)
								continue;
							// F-10: when no size filter is requested, prefer a non-crossfade slot over kSlotCrossfade.
							if (!set || (v.width == 0u && v.height == 0u && matchedSlot == kRebaseSlotCrossfade && s.slot != kRebaseSlotCrossfade))
							{
								set = s.set;
								matchedSlot = s.slot;
							}
						}
					}
				}
				if (!set && foundSeq && !anyCurrentForSeq && slotReused)   // the textures were overwritten or recreated after publication: never read them
				{
					out.declineReason = "rebased planes: the slot was re-used by a later entrance run";
					return false;
				}
				if (!set)
				{
					out.declineReason = "rebased planes: the re-base stage published no planes for sequence " + std::to_string(req.seq)
						+ " this render frame (the picture is not re-based, or the stage has not run yet)";
					return false;
				}
				if (index < 0 || index >= set->planes || set->tex[size_t(index)] == nullptr)
				{
					out.declineReason = "rebased planes: plane " + std::to_string(int(v.plane)) + " is absent from the re-based frame";
					return false;
				}
				const pl_tex tex = set->tex[size_t(index)];
				if ((v.width != 0u || v.height != 0u)
					&& (static_cast<uint32_t>(tex->params.w) != v.width || static_cast<uint32_t>(tex->params.h) != v.height))
				{
					out.declineReason = "rebased planes: plane " + std::to_string(int(v.plane)) + " is " + std::to_string(tex->params.w) + "x"
						+ std::to_string(tex->params.h) + ", not the requested " + std::to_string(v.width) + "x" + std::to_string(v.height);
					return false;
				}
				out.scope = VpSkeleton::OwnerFillOutput::Scope::Frame;
				out.gpu.resource = const_cast<void*>(static_cast<const void*>(tex));
				out.gpu.textureSet = RebasedFactsTag();
				out.gpu.index = index;
				out.gpu.width = static_cast<uint32_t>(tex->params.w);
				out.gpu.height = static_cast<uint32_t>(tex->params.h);
				out.gpu.bytes = 0;
				out.gpu.keepAlive = std::const_pointer_cast<void>(std::static_pointer_cast<const void>(set));
				return true;
			};
			return f;
		}

		bool EnsureRebasedPlanesRegistered(Vpv::Skeleton::IExternalDemand* demand)
		{
			if (demand == nullptr)
				demand = static_cast<Vpv::Skeleton::IExternalDemand*>(
					Vpv::Hub::ExtensionHub::Instance().Query(Vpv::Skeleton::kExternalDemandQueryId));
			if (demand == nullptr)
				return false;
			const VpSkeleton::SkeletonMemo::Registration r =
				demand->RegisterOwnerFill(VpSkeleton::kRebasedPlanes, VpSkeleton::AcquireForm::Gpu, kUnit, MakeP38OwnerFill());
			return r == VpSkeleton::SkeletonMemo::Registration::Registered
				|| r == VpSkeleton::SkeletonMemo::Registration::AlreadyRegistered;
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
			const bool ok38 = EnsureRebasedPlanesRegistered(demand);
			return ok0 && ok6 && ok38;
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
