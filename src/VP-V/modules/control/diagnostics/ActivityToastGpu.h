// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Live Activity Corner Toast — GPU overlay / lifecycle declarations.
// Pure-CPU helpers compile in ActivityToastGpuCore.cpp (VPRenderer, VPRendererBeta, Test);
// libplacebo upload/overlay & snapshot helpers compile in ActivityToastGpu.cpp (VPRenderer, VPRendererBeta).

#include <VP-V/core/hub/ExtensionHub.h>
#include <VP-V/modules/control/diagnostics/ActivityToastGpuHooks.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <vector>

namespace Vpv
{
	namespace Diagnostics
	{
		namespace ActivityToastGpu
		{
			static constexpr int kMaxBaseOverlays = 4;
			static constexpr int kMaxMergedOverlays = 5;

			uint32_t SwizzleBgraToRgba(uint32_t bgra);
			void SwizzleBgraBufferToRgba(const uint32_t* src, size_t count, std::vector<uint32_t>& dst);

			template <class OverlayT>
			inline bool AttachFifthOverlay(const OverlayT* baseOverlays, int baseCount,
				const OverlayT& toastOverlay, OverlayT (&merged)[kMaxMergedOverlays],
				const OverlayT*& outPtr, int& outCount, bool originalPathway)
			{
				if (originalPathway) { outPtr = baseOverlays; outCount = baseCount; return false; }
				int n = (!baseOverlays || baseCount < 0) ? 0 : (baseCount > kMaxBaseOverlays ? kMaxBaseOverlays : baseCount);
				for (int i = 0; i < n; ++i) merged[i] = baseOverlays[i];
				merged[n] = toastOverlay;
				outPtr = merged;
				outCount = n + 1;
				return true;
			}

			// Pure-CPU retry recomputation decision shared by ActivityToastGpu.cpp::ReattachOnRetry and CPU tests.
			struct RetryGeometry
			{
				float lastPicL = 0.0f, lastPicT = 0.0f, lastPicR = 0.0f, lastPicB = 0.0f;
				float outL = 0.0f, outT = 0.0f, outR = 0.0f, outB = 0.0f;
				float scrL = 0.0f, scrT = 0.0f, scrR = 0.0f, scrB = 0.0f;
				float screenHeight = 0.0f;
				double anamorphicScale = 1.0;
				bool scaleOsd = false;
				int texWidth = 0, texHeight = 0, corner = 0;
			};

			struct RetryOutcome
			{
				bool updated = false;
				bool stripToast = false;
				float dstL = 0.0f, dstT = 0.0f, dstR = 0.0f, dstB = 0.0f;
			};

			RetryOutcome RecomputeRetryPlacement(RetryGeometry& geom, bool overlaysStripped,
				float dstCropL, float dstCropT, float dstCropR, float dstCropB);

			class LifecycleRegistry
			{
			public:
				static LifecycleRegistry& Instance();
				void Register(const void* host, std::function<void()> releaseFn,
					std::function<void()> forgetOnShutdownFn = nullptr);
				void ReleaseHost(const void* host);
				void ReleaseAll();
				size_t RegisteredHostCount() const;

			private:
				struct Entry
				{
					std::function<void()> releaseFn;
					std::function<void()> forgetOnShutdownFn;
				};
				mutable std::mutex mutex_;
				std::map<const void*, Entry> hosts_;
			};

			class ActivityToastLifecycleModule : public Hub::ISkeletonModule
			{
			public:
				const char* Name() const override;
				void OnLifecycle(RendererExtension::LifecycleFacts& f) override;
			};

			void RegisterActivityToastGpuModule();
		}
	}
}
