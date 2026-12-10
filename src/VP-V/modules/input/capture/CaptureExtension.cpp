// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <pch.h>
#include "CaptureExtension.h"
#include "CaptureHost.h"
#include "SourcePlanes.h"
#if defined(_WIN64)
#include <VP-V/modules/input/capture/EarlyUpload.h>
#include "SourceUnpackGpu.h"
#endif

#include <DebugLog.h>

#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

namespace Vpv
{
	namespace Capture
	{
		namespace
		{
			Hub::HostSlots<HostEntry>& Slots()
			{
				static Hub::HostSlots<HostEntry> slots;
				return slots;
			}

			// H-01 (audit 2026-11-27): overflow hosts when the fixed 16-slot HostSlots table is full (CaptureUnbound).
			// Capture routes (Convert/AfterPublish/SourceRing/SettingsApplied) remain OFF and CaptureUnbound stays
			// visibly engaged, while GpuReleased (rebaseWarmup.Stop() before pl_cache_destroy) and Entrance
			// (PlanMotionProducer) still run unconditionally so no background thread can UAF pl_cache.
			struct OverflowTable
			{
				std::mutex mutex;
				std::unordered_map<const void*, std::shared_ptr<ICaptureHost>> hosts;
			};

			OverflowTable& Overflow()
			{
				static OverflowTable table;
				return table;
			}

			std::shared_ptr<ICaptureHost> FindOverflow(const void* host)
			{
				if (!host)
					return {};
				auto& table = Overflow();
				std::lock_guard<std::mutex> lock(table.mutex);
				const auto it = table.hosts.find(host);
				return it == table.hosts.end() ? std::shared_ptr<ICaptureHost>() : it->second;
			}
		}

		HostBinding::HostBinding(const void* host, std::unique_ptr<ICaptureHost> view)
			: host_(host)
		{
			if (!host || !view)
				return;
			ICaptureHost* const sink = view.get();   // alive until the entry below is destroyed
			std::shared_ptr<HostEntry> entry = std::make_shared<HostEntry>();
			entry->host = host;
			entry->view = std::move(view);
			registered_ = Slots().Put(host, entry);
			if (registered_)
			{
				// P10 D5, carrier (a): the walk finds this renderer's ring through the core interface (core/SourceRingFeed.h).
				VpSkeleton::SourceRingFeeds::Register(host, std::shared_ptr<VpSkeleton::ISourceRingFeed>(entry, &entry->sourceRing));
				return;
			}
			// Visible, never silent: without the binding the capture routes are not served for this renderer (the host's
			// own formatter and upload run instead): its "Fallbacks engaged" entry, plus the log line.
			sink->SyncFallback(FallbackCatalog::CaptureUnbound(true));
			DebugLog::Log("Capture extension: renderer %p not registered (slot table full or key in use); the capture "
					"routes (capture_path gpu, native_rgb_ingest, dv_tunnel_gpu_unpack, early upload) are off for it", host);
			if (!Slots().Find(host))
			{
				auto& table = Overflow();
				std::lock_guard<std::mutex> lock(table.mutex);
				if (table.hosts.find(host) == table.hosts.end())
				{
					table.hosts.emplace(host, std::shared_ptr<ICaptureHost>(std::move(entry->view)));
					overflowRegistered_ = true;
				}
			}
		}

		HostBinding::~HostBinding()
		{
			if (registered_)
			{
				// Teardown law: a walk may still hold the feed's shared_ptr (the last owner of the entry) under the queue lock, so the
				// ring is emptied HERE, on the teardown thread, first: only a Wanted() ring holds hand-offs (Feed is ignored once
				// unwanted), so nothing is left to destroy under that lock when the entry finally dies.
				if (const std::shared_ptr<HostEntry> entry = Slots().Find(host_))
				{
					entry->sourceRing.SetWanted(false);
					entry->sourceRing.ReleaseGraveyard();
				}
				VpSkeleton::SourceRingFeeds::Unregister(host_);
				Slots().Remove(host_, true);
			}   // the entry (and its adapter) dies when the last reader lets go
			else if (overflowRegistered_)
			{
				auto& table = Overflow();
				std::lock_guard<std::mutex> lock(table.mutex);
				table.hosts.erase(host_);
			}
		}

		std::shared_ptr<HostEntry> Find(const void* host)
		{
			return Slots().Find(host);
		}

		size_t BoundHosts()
		{
			return Slots().States();
		}

		void CaptureExtension::OnLifecycle(RE::LifecycleFacts& f)
		{
			if (f.kind != RE::Lifecycle::SettingsApplied && f.kind != RE::Lifecycle::GpuReleased &&
				f.kind != RE::Lifecycle::Shutdown)
				return;
			const std::shared_ptr<HostEntry> entry = Find(f.host);
			if (entry)
				entry->sourceRing.ReleaseGraveyard();
			if (f.kind == RE::Lifecycle::Shutdown)
				return;
			if (entry && entry->view)
			{
				if (f.kind == RE::Lifecycle::SettingsApplied)
					entry->view->ApplySettings();
				else
					entry->view->ReleaseGpu();
				return;
			}
			if (f.kind == RE::Lifecycle::GpuReleased)
			{
				if (const std::shared_ptr<ICaptureHost> overflow = FindOverflow(f.host))
					overflow->ReleaseGpu();
			}
		}

		bool CaptureExtension::OnConvertedFrame(RE::FrameContext& c, RE::ConvertContext& cc)
		{
			const std::shared_ptr<HostEntry> entry = Find(c.host);
			return entry && entry->view && entry->view->Convert(cc);
		}

		std::shared_ptr<void> SourceRing::PeekAttached(uint64_t seq, uint64_t epoch, Entry& outEntry,
			EarlyUploadHandoff::State* observedState, bool* found) const
		{
			Entry snap;
			const bool ok = Find(seq, epoch, snap);
			if (found)
				*found = ok;
			if (!ok)
			{
				outEntry = Entry();
				return std::shared_ptr<void>();
			}
			const std::shared_ptr<EarlyUploadHandoff> handoff =
				std::static_pointer_cast<EarlyUploadHandoff>(snap.earlyHandoff);
			outEntry = snap;
			outEntry.earlyHandoff.reset();
			if (!handoff)
				return std::shared_ptr<void>();
			return handoff->PeekAttached(observedState);
		}

		int SourcePlanes::SourceBitsOf(const VpSkeleton::AcquireResult& r)
		{
			const SourcePlaneSet* f = FactsOf(r);
			if (!f)
				return 0;
			if (f->sourceBits > 0)
				return f->sourceBits;
			return f->repr.bits.color_depth > 0 ? f->repr.bits.color_depth : f->repr.bits.sample_depth;
		}

		bool FillSourcePlane(const void* host, uint64_t seq, uint64_t epoch, const VpSkeleton::VariantKey& variant,
			VpSkeleton::OwnerGpuContext* gpuCtx, const void* factsTag, const void* stageFactsTag,
			VpSkeleton::OwnerFillOutput& out)
		{
			if (variant.stage != 0)
			{
				if (variant.plane > 1)
				{
					out.declineReason = "p13: stage picture has one plane";
					return false;
				}
				const std::shared_ptr<const StagePicture> pic =
					SourcePlanes::FindStage(host, seq, variant.stage, variant.width, variant.height, variant.param1);
				if (!pic)
				{
					out.declineReason = "p13: stage not offered this frame";
					return false;
				}
				out.scope = VpSkeleton::OwnerFillOutput::Scope::Frame;
				out.gpu.resource = const_cast<void*>(static_cast<const void*>(pic->tex));
				out.gpu.textureSet = stageFactsTag;
				out.gpu.index = 0;
				out.gpu.width = uint32_t(pic->tex->params.w);
				out.gpu.height = uint32_t(pic->tex->params.h);
				out.gpu.bytes = 0;
				out.gpu.keepAlive = std::const_pointer_cast<void>(std::static_pointer_cast<const void>(pic));
				return true;
			}
			if (variant.width != 0 || variant.height != 0 || variant.param1 != 0)
			{
				out.declineReason = "p13: size / ordinal only with a stage";
				return false;
			}
			const int plane = variant.plane == 0 ? 0 : int(variant.plane) - 1;
			// This render frame's offer, else the plane set kept for the post-present slot of the frame just rendered (CFA-3A).
			std::shared_ptr<const SourcePlaneSet> set = SourcePlanes::Find(host, seq);
			if (!set)
				set = SourcePlanes::FindSlotKept(host, seq, SourcePlanes::CurrentGeneration(host));
			if (set)
			{
				if (plane == 0 && set->rgb)
				{
					out.declineReason = "p13: RGB source has no luma plane";
					return false;
				}
				if (plane < 0 || plane >= set->planes)
				{
					out.declineReason = "p13: plane absent";
					return false;
				}
				const pl_tex tex = set->tex[size_t(plane)];
				if (tex == nullptr)
				{
					out.declineReason = "p13: no texture";
					return false;
				}
				out.scope = VpSkeleton::OwnerFillOutput::Scope::Frame;
				out.gpu.resource = const_cast<void*>(static_cast<const void*>(tex));
				out.gpu.textureSet = factsTag;
				out.gpu.index = plane;
				out.gpu.width = uint32_t(tex->params.w);
				out.gpu.height = uint32_t(tex->params.h);
				out.gpu.bytes = 0;
				out.gpu.keepAlive = std::const_pointer_cast<void>(std::static_pointer_cast<const void>(set));
				return true;
			}
			if (plane >= 1)
			{
				// The P3 matcher (P2 / P2m estimation) reads luma only; chroma is read by the synthesis warp, which runs at render on its
				// own textures. No chroma reader of a queued frame, so no chroma ahead is built (CFA-3A).
				out.declineReason = "p13: chroma ahead not built";
				return false;
			}
			if (plane != 0)
			{
				out.declineReason = "p13: plane absent";
				return false;
			}
			const std::shared_ptr<HostEntry> hostEntry = Find(host);
			std::shared_ptr<VpSkeleton::ISourceRingFeed> feedHold;
			SourceRing* ring = hostEntry ? &hostEntry->sourceRing : nullptr;
			if (!ring)
			{
				feedHold = VpSkeleton::SourceRingFeeds::Find(host);
				ring = dynamic_cast<SourceRing*>(feedHold.get());
			}
			if (!ring)
			{
				out.declineReason = "p13: seq not offered this frame";
				return false;
			}
			SourceRing::Entry entry;
			EarlyUploadHandoff::State observed = EarlyUploadHandoff::State::Pending;
			bool found = false;
			std::shared_ptr<void> slotHandle = ring->PeekAttached(seq, epoch, entry, &observed, &found);
			if (!found)
			{
				out.declineReason = "p13: seq not offered this frame";
				return false;
			}
			if (!slotHandle)
			{
				out.declineReason = (observed == EarlyUploadHandoff::State::Pending || observed == EarlyUploadHandoff::State::Uploading)
					? "p13: early upload not attached yet"
					: "p13: early upload slot unavailable";
				return false;
			}
#if defined(_WIN64)
			SourceUnpack::Request unpackReq;
			unpackReq.width = entry.width;
			unpackReq.height = entry.height;
			unpackReq.rowBytes = entry.rawRowBytes;
			unpackReq.fullRange = entry.fullRange;
			const VideoFrameEncoding enc = static_cast<VideoFrameEncoding>(entry.rawEncoding);
			if (entry.dvTunnel)
			{
				unpackReq.packing = SourceUnpack::Packing::DvTunnel;
				unpackReq.container = enc;
				unpackReq.rgbBitAlignment = entry.dvHighAligned ? 1 : 2;
				unpackReq.chromaSubsampleY = 1;
			}
			else
			{
				switch (enc)
				{
				case VideoFrameEncoding::P010:
					unpackReq.packing = SourceUnpack::Packing::Planar16;
					unpackReq.chromaSubsampleY = 2;
					break;
				case VideoFrameEncoding::P210:
					unpackReq.packing = SourceUnpack::Packing::Planar16;
					unpackReq.chromaSubsampleY = 1;
					break;
				case VideoFrameEncoding::V210:
					unpackReq.packing = SourceUnpack::Packing::V210;
					unpackReq.chromaSubsampleY = 1;
					break;
				case VideoFrameEncoding::UYVY:
				case VideoFrameEncoding::HDYC:
					unpackReq.packing = SourceUnpack::Packing::Uyvy8;
					unpackReq.chromaSubsampleY = 1;
					break;
				default:
					slotHandle.reset();   // SA10: release raw slot reference immediately
					out.declineReason = "p13: unsupported queued raw encoding";
					return false;
				}
			}
			const SourceUnpack::Cause validCause = SourceUnpack::Validate(unpackReq);
			if (validCause != SourceUnpack::Cause::None)
			{
				slotHandle.reset();   // SA10
				out.declineReason = std::string("p13: ") + SourceUnpack::CauseName(validCause);
				return false;
			}
			if (!gpuCtx || gpuCtx->Gpu() == nullptr || gpuCtx->Dispatch() == nullptr)
			{
				slotHandle.reset();   // SA10
				out.declineReason = "p13: no GPU context or VRAM grant for queued unpack";
				return false;
			}
			EarlyUpload::Slot* const rawSlot = static_cast<EarlyUpload::Slot*>(slotHandle.get());
			if (!rawSlot || !rawSlot->owner)
			{
				slotHandle.reset();   // SA10
				out.declineReason = "p13: invalid early upload slot";
				return false;
			}
			const pl_tex uploadedTex = rawSlot->owner->Acquire(*rawSlot);
			if (!uploadedTex)
			{
				slotHandle.reset();   // SA10
				out.declineReason = "p13: early upload slot acquire failed";
				return false;
			}
			struct RawSlotReleaseGuard
			{
				EarlyUpload::Slot* slot;
				std::shared_ptr<void>& handle;
				~RawSlotReleaseGuard()
				{
					if (slot && slot->owner)
						slot->owner->Used(*slot);
					handle.reset();
				}
			};
			VpSkeleton::GpuMemoHandle ownedTex;
			std::string allocWhy;
			VpSkeleton::TexShape shape;
			shape.w = static_cast<uint32_t>(unpackReq.width);
			shape.h = static_cast<uint32_t>(unpackReq.height);
			shape.fmt = VpSkeleton::TexFormat::R16;
			bool unpacked = false;
			SourceUnpack::Cause unpackCause = SourceUnpack::Cause::None;
			std::string unpackErr;
			{
				RawSlotReleaseGuard releaseRaw{ rawSlot, slotHandle };
				if (!gpuCtx->Allocate(shape, ownedTex, allocWhy))
				{
					// CFA-3A: a refusal against the fill's grant (the memo's ledger grant) is named as such; a device refusal keeps its reason.
					out.declineReason = gpuCtx->OverGrant() ? "p13: no VRAM grant for queued unpack"
						: allocWhy.empty() ? "p13: VRAM budget exceeded" : ("p13: " + allocWhy);
					return false;
				}
				unpacked = SourceUnpack::UnpackToTarget(
					static_cast<pl_gpu>(gpuCtx->Gpu()),
					static_cast<pl_dispatch>(gpuCtx->Dispatch()),
					unpackReq,
					nullptr,
					uploadedTex,
					static_cast<pl_tex>(ownedTex.resource),
					&unpackCause,
					&unpackErr);
			}
			// SA10: rawSlot->owner->Used(*rawSlot) has already been signaled and slotHandle is now null;
			// out.gpu.keepAlive holds ONLY the memo-owned R16 texture + facts (0 raw EarlyUpload slots retained).
			if (!unpacked)
			{
				out.declineReason = std::string("p13: unpack failed (") + SourceUnpack::CauseName(unpackCause) +
					(unpackErr.empty() ? ")" : (": " + unpackErr + ")"));
				return false;
			}
			struct OwnedPlaneHold
			{
				SourcePlaneSet facts;
				std::shared_ptr<void> texKeepAlive;
			};
			const int sourceBits = SourceUnpack::SourceBits(unpackReq.packing);
			// M-01: for DvTunnel, DV_FULL_BODY maps full-range 12-bit intensity through FullLumaToLimited12 << 4 into
			// studio-limited R16 codes, so the unpacked texture is limited-range even when unpackReq.fullRange is true.
			const bool outputFullRange = unpackReq.packing == SourceUnpack::Packing::DvTunnel ? false : unpackReq.fullRange;
			std::shared_ptr<OwnedPlaneHold> hold = std::make_shared<OwnedPlaneHold>();
			hold->texKeepAlive = std::move(ownedTex.keepAlive);
			hold->facts.seq = seq;
			hold->facts.generation = static_cast<int64_t>(epoch);
			hold->facts.planes = 1;
			hold->facts.tex[0] = static_cast<pl_tex>(ownedTex.resource);
			hold->facts.components[0] = 1;
			hold->facts.sourceBits = sourceBits;
			hold->facts.repr.sys = entry.bt2020 ? PL_COLOR_SYSTEM_BT_2020_NC : PL_COLOR_SYSTEM_BT_709;
			hold->facts.repr.levels = outputFullRange ? PL_COLOR_LEVELS_FULL : PL_COLOR_LEVELS_LIMITED;
			hold->facts.repr.bits.color_depth = sourceBits;
			hold->facts.repr.bits.sample_depth = 16;
			hold->facts.repr.bits.bit_shift = 16 - sourceBits;
			hold->facts.rgb = false;
			hold->facts.fullRange = outputFullRange;
			hold->facts.origin = "source ring (gpu unpack)";

			out.scope = VpSkeleton::OwnerFillOutput::Scope::Window;
			out.gpu = ownedTex;
			out.gpu.textureSet = factsTag;
			out.gpu.index = 0;
			out.gpu.keepAlive = std::shared_ptr<void>(hold, static_cast<void*>(&hold->facts));
			return true;
#else
			slotHandle.reset();
			out.declineReason = "p13: queued GPU unpack requires x64";
			return false;
#endif
		}

		bool CaptureExtension::OnFrame(RE::FrameContext& c)
		{
			// S-02 (audit 2026-11-27): Entrance runs on the render thread as a fan-out phase OUTSIDE m_queueMutex
			// (unlike Begin which runs under m_queueMutex), guaranteeing EarlyUpload pool slot returns never run under the queue lock.
			if (c.phase == RE::FramePhase::AfterRender)
			{
				if (const std::shared_ptr<HostEntry> entry = Find(c.host))
					entry->sourceRing.ReleaseGraveyard();
				return false;
			}
			if (c.phase != RE::FramePhase::Entrance)
				return false;
			const std::shared_ptr<HostEntry> entry = Find(c.host);
			if (entry)
			{
				entry->sourceRing.ReleaseGraveyard();
				if (entry->view)
					entry->view->OnEntrance();
			}
			else if (const std::shared_ptr<ICaptureHost> overflow = FindOverflow(c.host))
			{
				overflow->OnEntrance();
			}
			return false;
		}

		void CaptureExtension::OnAfterPublish(RE::FrameContext& c, RE::PublishView& pv)
		{
			const std::shared_ptr<HostEntry> entry = Find(c.host);
			if (entry && entry->view)
				entry->view->AfterPublish(pv);
		}

		void RegisterCaptureExtension()
		{
			static bool registered = false;
			if (registered)
				return;
			registered = true;
			Hub::ExtensionHub::Instance().AddModule(std::unique_ptr<Hub::ISkeletonModule>(new CaptureExtension()));
		}
	}
}
