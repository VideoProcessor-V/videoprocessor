// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// The camera extension: the H1 adapter of the camera link core (link/README.md "Wiring"). camera_link = report creates, per
// renderer, a CameraLinkCore over that renderer's FrameAnalysis::Store (found through SourceFrameTap::StoreFor), hands it the
// GPU, registers its Indicator reader through a FrameSeal provider and calls its frame phases. Off (the default) and the
// Original pathway: no state, no line.
//
// CAMERA LIVE (default off; nothing below exists unless the keys ask for it):
//   * camera_link = report AND camera_model = on: the fit is wanted (p7Wanted). The extension finds the renderer's vector engine
//     through Query("vpv.vector_engine.v1") -> IVectorEngineDirectory::EngineFor(host). At the first verified field it builds the lag
//     bridge (CameraLane.h: the lagged seal of P7 / P8 until SK-W2), attaches the core and the label fill to it through LEASES
//     (AttachLane) and feeds the fit from the engine's seed fields. NO skeleton demand is declared until SK-W2 (the skeleton would
//     seal P7 / P8 absent every frame and run its engine feed for nobody); LiveCameraDemand is the list SK-W2 declares. An absent engine is refused VISIBLY (Fallbacks "camera_engine"), never silently.
//   * ... AND any camera_meas_* switch on (K3's keys, [vpv.camera]): a CameraGuidanceAdapter is attached to the engine, which
//     registers the ONE pre-estimate hook (P5a's call site; nothing in the renderer changes). All switches off: no adapter, no hook.
//   * Threading: everything runs on the render thread (OnLifecycle, OnFrame). The adapter's detach order: hook cleared first,
//     fit-done observer next (it waits for a call in flight), then the core's worker is joined and the table dropped; the engine
//     pointer is never kept past GpuReleased / Shutdown / a settings change that turns the feature off.
// Status: the Ctrl+I line, Config status, Fallbacks and Ctrl+Alt+D all come from CameraStatus.h plus the guidance lines.
//
// K3 (diagnostics): the [vpv.camera] keys (CameraSettings.h) are read here too. Any key set shows its state through
// CameraStatus.h (Ctrl+I line, Config status, Fallbacks, Ctrl+Alt+D) even when camera_link is off: a switch that cannot act is
// shown, never silent. VP_CAMERA_DUMP=<dir> starts the dump writer (CameraDump.h) on the core, only then a thread exists.

#include "CameraSettings.h"

#include <VP-V/core/hub/ExtensionHub.h>
#include <VP-V/core/hub/HostSlots.h>
#include <VP-V/core/LaneLease.h>
#include <VP-V/modules/control/skeleton/SkeletonSettings.h>
#include <VP-V/modules/motion/estimation/VectorEngineInterface.h>

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace CameraLink { class CameraLinkCore; class CameraDump; class CameraGuidanceAdapter; class CameraLane; }
namespace Vpv { namespace Skeleton { struct IExternalDemand; } }   // SkeletonFacts.h

namespace Vpv
{
	namespace Camera
	{
		namespace RE = RendererExtension;

		struct CameraHostRecord;
		struct CameraHostState;

		// M6 / M-02 (camera audit 2026-11-28): the ONE rule that binds the camera label fill's P8 storage.
		// When the skeleton declares P8 (CameraExtension.cpp kSkeletonDeclaresP8: false today, G-A4) and a skeleton demand entry exists,
		// P8 is published outside and the fill holds the skeleton lane's P8 lease (a fresh LeaseFor per use); otherwise the lane bridge's
		// table. Both use sites (the declaration's outside list and the fill) take it from here, so the two cannot disagree. Pure.
		struct P8StorageBinding
		{
			VpSkeleton::LaneLeaseSource source;
			bool publishedOutside = false;
		};
		P8StorageBinding BindP8Storage(bool skeletonDeclaresP8, Skeleton::IExternalDemand* demand, const void* host,
			VpSkeleton::LaneLeaseSource bridge);

		class CameraExtension : public Hub::ISkeletonModule
		{
		public:
			static constexpr const char* kName = "camera";
			static constexpr const char* kLineKey = "camera";
			static constexpr const char* kQueryId = "vpv.camera.extension.v1";
			static constexpr const char* kReportLine =
				"camera: report mode; fit idle (no vector engine yet, P5a pending); guided matching (K4) off";
			// The standing status while the lag bridge carries the fit (camera-live step 2, until SK-W2): the Ctrl+I line "camera: <text>" and
			// the Fallbacks entry "camera_lag_bridge: <text>". Never log-only.
			static constexpr const char* kLagBridgeId = "camera_lag_bridge";
			static std::string LagBridgeText();

			// Where the renderer's vector engines are looked up; empty = the hub's Query("vpv.vector_engine.v1") (tests pass a fake).
			using EngineDirectoryProvider = std::function<VpMotion::IVectorEngineDirectory*()>;

			explicit CameraExtension(Skeleton::ConfigLoader loader = Skeleton::ConfigLoader(),
				EngineDirectoryProvider engines = EngineDirectoryProvider());
			~CameraExtension() override;

			const char* Name() const override { return kName; }
			void OnLifecycle(RE::LifecycleFacts&) override;
			void OnOriginalPathwayRenderDrain(const void* host) override;
			bool OnFrame(RE::FrameContext&) override;
			void OnStatus(const RE::Context&, RE::StatusKind, std::vector<std::string>&, const char*, const char*) override;
			bool OnCommand(const RE::Context&, const char*, const char*, std::string&) override;
			void* Query(const char* iid) override;

			// Diagnostics and tests.
			bool Active(const void* host) const;                    // report mode is on for this renderer
			CameraLink::CameraLinkCore* CoreOf(const void* host) const;   // null without one (render thread / tests)
			size_t HostStates() const;
			const void* StoreOf(const void* host) const;   // the FrameAnalysis::Store the host's core was built over (null: none)
			CameraSettings CameraSettingsOf(const void* host) const;   // the [vpv.camera] settings applied to the host (defaults when none)
			const CameraLink::CameraDump* DumpOf(const void* host) const;   // the VP_CAMERA_DUMP writer (null: none)
			// Camera live (render thread / single-threaded tests).
			bool FitWanted(const void* host) const;          // camera_link report + camera_model on
			bool LiveBuilt(const void* host) const;          // the product table exists and the core is attached to it
			const CameraLink::CameraLane* LaneOf(const void* host) const;
			CameraLink::CameraGuidanceAdapter* AdapterOf(const void* host) const;   // null: no measurement switch on, or not live yet
			std::string EngineProblemOf(const void* host) const;   // "" when the engine was found (or not asked for)
			// GUIDANCE UNLOCKED (CAM-GUIDANCE-LOCKED, camera ladder): the camera_meas_* switches take effect once camera_model is on. The d = 0
			// on-time rule is built (the camera of frame N guides only N's matcher and only when ready before it; a late camera never
			// guides) and the guidance governor is always applied (it trips back to the full search). The camera itself stays OFF by default
			// (camera_model = off until the whole ladder passes), and it follows the motion engine: with vector_demand off the camera has
			// no vectors to fit, which is shown ("camera: off, the motion engine is off (vector_demand)"), never silent. The lock survives
			// only as a test seam: SetGuidanceLockForTesting(true) BEFORE the first lifecycle call restores the old locked state, shown
			// with kGuidanceLockedText.
			static constexpr const char* kGuidanceLockedText = "camera guidance locked (test seam only; guidance is unlocked in production): the camera_meas_* switches are off";
			static constexpr const char* kEngineOffText = "camera: off, the motion engine is off (vector_demand); the camera follows it and has no vectors to fit";
			static constexpr const char* kGuidanceNeedsAheadText = "camera guidance (d=0) needs camera_ahead_fit: without it camera(N) is never on time";
			void SetGuidanceLockForTesting(bool locked) { guidanceLocked_ = locked; }
			bool GuidanceLocked() const { return guidanceLocked_; }

		private:
			// `sections` = the [vpv.skeleton] / [vpv.camera] maps the renderer applied (SettingsApplied): parsed without file access and
			// cached per host (CORE-3). `refreshFile` = SettingsApplied without sections (tests, standalone): one file read, cached.
			// Every other reconcile (GpuCreated, stale core) reuses the cache; the file is read only while none exists (the fallback).
			void Reconcile(const void* host, int originalFlag, pl_gpu gpu, const RE::AppliedVpvSections* sections = nullptr,
				bool refreshFile = false);
			std::shared_ptr<CameraHostRecord> RecordOf(const void* host, bool create) const;
			std::shared_ptr<CameraHostState> StateOf(const void* host) const;
			void RecordRenderThread(const void* host);
			std::thread::id RenderThreadOf(const void* host) const;
			void DrainPendingReconcile(const void* host);
			struct SettingsCache
			{
				Skeleton::Settings skeleton;   // before the pathway override
				CameraSettings camera;
				std::string problem;           // the fail-closed vpv.cfg error of the file read that made it (empty = none)
				int originalFlag = -1;         // the renderer's last word (-1 = none yet)
			};
			bool CachedSettings(const void* host, SettingsCache& out) const;
			void StoreSettings(const void* host, const SettingsCache& cache);
			void NoteOriginalFlag(const void* host, int originalFlag);
			void ClearCachedSettings(const void* host);
			void Teardown(const std::shared_ptr<CameraHostState>& st, bool releaseSlot);
			void Refresh(CameraHostState& st);
			// Camera live (render thread). ReleaseLive undoes EnsureLive in the detach order the header comment states.
			VpMotion::IVectorEngine* FindEngine(const void* host) const;
			bool EnsureLive(CameraHostState& st, const void* host, const std::shared_ptr<VpIndicator::Indicator>& indicator);
			void ReleaseLive(CameraHostState& st);
			void DriveFrame(CameraHostState& st, const void* host, int64_t seq);

			Skeleton::ConfigLoader loader_;
			EngineDirectoryProvider engines_;
			mutable Hub::HostSlots<CameraHostRecord> records_;
			mutable std::mutex recordCreateMutex_;
			mutable std::mutex cacheMutex_;
			std::map<const void*, SettingsCache> cache_;   // under cacheMutex_
			std::shared_ptr<void> linkDirectory_;
			bool guidanceLocked_ = false;   // unlocked (see above); true only through the test seam
		};

		// Adds CameraExtension to the hub. Start-up only; idempotent. After SkeletonModule.
		void RegisterCameraExtension();
	}
}
