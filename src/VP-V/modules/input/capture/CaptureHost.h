// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// M2 P10 (doc 59 section 5.2): the renderer's side of the capture extension.
//
// The capture routes, the early upload and the unpackers need the renderer's own state (its GPU,
// formatter, queue target, fallbacks, timers). The moved code lives on VpvHostAccess::ImplState
// (CaptureImpl.inl, included by LvrHostAccess.inl). This header gives the hub module a way to
// reach those members:
//
//   ICaptureHost       what the module calls (one method per hook it serves)
//   CaptureImplHost<I> the header-only adapter over ImplState (forwards by name, holds a ref)
//   HostBinding        ONE ImplState member, declared after the capture-path members (destroyed
//                      before them; `Vpv::HostState vpv;` follows it as the LAST member):
//                        Vpv::Capture::HostBinding captureBinding{
//                            this, Vpv::Capture::MakeCaptureHost(*this) };
//                      registers the adapter under `host` (the ImplState, the key every hook
//                      passes) for the member's lifetime, in a fixed lock-free slot table.
//
// Threading: Find() is lock-free (a key compare and one shared_ptr load) and may run on the
// capture, conversion, render, file or settings thread. The binding is built with the ImplState
// and removed before any other member is destroyed; the threads that raise these hooks
// (conversion worker, render thread) are joined before ImplState is destroyed, so a found
// adapter never outlives its ImplState while it is used. C++14.

#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/hub/HostSlots.h>
#include <VP-V/host/LvrHostTeardown.h>
#include <VP-V/modules/input/capture/SourceRing.h>
#include <VP-V/modules/input/capture/SourceUnpackGpu.h>
#include <VP-V/host/RendererExtension.h>

#include <memory>

namespace Vpv
{
	namespace Capture
	{
		namespace RE = RendererExtension;

		class ICaptureHost
		{
		public:
			virtual ~ICaptureHost() = default;
			// Lifecycle SettingsApplied (the settings thread that applies them; ImplState's
			// vpvSettings is the applied set): the live capture switches (item f).
			virtual void ApplySettings() = 0;
			// Lifecycle GpuReleased (Stage 2 of SCO-S-3, before Stage 3 host GPU teardown and device
			// destruction): releases capture-owned GPU unpackers, RGB luma, and the early-upload pool.
			virtual void ReleaseGpu() = 0;
			// R16 (conversion thread, no queue lock): the capture route of one frame; true =
			// handled (a payload or an error was produced), false = the host's own formatter.
			virtual bool Convert(RE::ConvertContext& cc) = 0;
			// R16 AfterPublish (conversion thread, after the notify): the early upload of a
			// published raw payload.
			virtual void AfterPublish(RE::PublishView& pv) = 0;
			// The renderer's "Fallbacks engaged" entry (no silent fallbacks): HostBinding raises
			// FallbackCatalog::CaptureUnbound when the renderer could not be registered.
			virtual void SyncFallback(const FallbackCatalog::Decision& decision) = 0;
			// Entrance phase (render thread, outside m_queueMutex): runs PlanMotionProducer.
			virtual void OnEntrance() {}
		};

		template<class Impl>
		class CaptureImplHost : public ICaptureHost
		{
		public:
			explicit CaptureImplHost(Impl& impl, bool hostOwnsPostWorkerGpu = false)
				: impl_(impl)
				, hostOwnsPostWorkerGpu_(hostOwnsPostWorkerGpu)
			{
			}

			void ApplySettings() override
			{
				impl_.CaptureApplySettings();
			}

			// Stage 2 (input.capture): release capture-owned GPU resources first.
			// In production (MakeCaptureOnlyHost -> hostOwnsPostWorkerGpu_ = true), Stage 3 of
			// LvrHostTeardown.cpp owns the 16 non-capture host GPU releases (ReleasePostWorkerHostGpu).
			// The single-arg MakeCaptureHost(impl) compatibility path keeps hostOwnsPostWorkerGpu_ = false
			// for Phase 1a unit tests that drive CaptureImplHost<FakeImpl>::ReleaseGpu() directly.
			void ReleaseGpu() override
			{
				impl_.CaptureReleaseGpu();
				if (!hostOwnsPostWorkerGpu_)
				{
					VpvHostTeardown::ReleasePostWorkerHostGpu(impl_);
				}
			}

			bool Convert(RE::ConvertContext& cc) override
			{
				return impl_.CaptureConvert(cc);
			}

			void AfterPublish(RE::PublishView& pv) override
			{
				impl_.CaptureAfterPublish(pv);
			}

			void SyncFallback(const FallbackCatalog::Decision& decision) override
			{
				impl_.SyncFallback(decision);
			}

			void OnEntrance() override
			{
				impl_.PlanMotionProducer();
			}

		private:
			Impl& impl_;
			bool hostOwnsPostWorkerGpu_ = false;
		};

		// Legacy single-arg factory (runs both capture release and ReleasePostWorkerHostGpu inside
		// ReleaseGpu() for Phase 1a CaptureExtensionTests FakeImpl parity).
		template<class Impl>
		std::unique_ptr<ICaptureHost> MakeCaptureHost(Impl& impl)
		{
			return std::unique_ptr<ICaptureHost>(new CaptureImplHost<Impl>(impl, false));
		}

		// Production Stage 2 capture-only factory: ReleaseGpu() frees ONLY capture-owned GPU state
		// (CaptureReleaseGpu()); Stage 3 in LvrHostTeardown.cpp frees the 16 host GPU subsystems.
		template<class Impl>
		std::unique_ptr<ICaptureHost> MakeCaptureOnlyHost(Impl& impl)
		{
			return std::unique_ptr<ICaptureHost>(new CaptureImplHost<Impl>(impl, true));
		}

		// One registered renderer: the key and its adapter.
		struct HostEntry
		{
			const void* host = nullptr;
			std::unique_ptr<ICaptureHost> view;
			// P10 D5 / G5 (refs/118, P-08, S-02): the P13 source ring of this renderer's queued
			// frames. Inert until a reader (the skeleton) declares itself with SetWanted; fed by
			// the queue walk through core/SourceRingFeed.h (registered with the host binding),
			// graveyard released at Entrance (CaptureExtension::OnFrame, outside m_queueMutex).
			SourceRing sourceRing;
		};

		class HostBinding
		{
		public:
			HostBinding(const void* host, std::unique_ptr<ICaptureHost> view);
			~HostBinding();
			HostBinding(const HostBinding&) = delete;
			HostBinding& operator=(const HostBinding&) = delete;
			bool Registered() const { return registered_; }

		private:
			const void* host_ = nullptr;
			bool registered_ = false;
			bool overflowRegistered_ = false;
		};

		// Registered adapter of `host` (null: none; hook leaves host's own code to run).
		std::shared_ptr<HostEntry> Find(const void* host);
		// Registered renderers (tests / diagnostics).
		size_t BoundHosts();
	}
}
