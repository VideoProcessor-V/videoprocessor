// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

// Pure-CPU ActivityToastGpu helpers (BGRA->RGBA swizzle, NLS-retry geometry recomputation,
// LifecycleRegistry, and ActivityToastLifecycleModule). Zero libplacebo dependencies so this
// compiles cleanly into VideoProcessor-VPRenderer, VideoProcessor-VPRendererBeta, and
// VideoProcessor-Test (both Win32 and x64).

#include "ActivityToastGpu.h"

#include <VP-V/core/ActivityToastModel.h>

#include <cmath>

namespace Vpv
{
	namespace Diagnostics
	{
		namespace ActivityToastGpu
		{
			uint32_t SwizzleBgraToRgba(uint32_t bgra)
			{
				return (bgra & 0xFF00FF00u) |
					((bgra & 0x00FF0000u) >> 16) |
					((bgra & 0x000000FFu) << 16);
			}

			void SwizzleBgraBufferToRgba(const uint32_t* src, size_t count, std::vector<uint32_t>& dst)
			{
				dst.resize(count);
				for (size_t i = 0; i < count; ++i)
					dst[i] = SwizzleBgraToRgba(src[i]);
			}

			RetryOutcome RecomputeRetryPlacement(RetryGeometry& geom, bool overlaysStripped,
				float dstCropL, float dstCropT, float dstCropR, float dstCropB)
			{
				RetryOutcome out;
				constexpr float kCropEpsilon = 0.25f;
				const bool cropChanged =
					std::fabs(dstCropL - geom.lastPicL) > kCropEpsilon ||
					std::fabs(dstCropT - geom.lastPicT) > kCropEpsilon ||
					std::fabs(dstCropR - geom.lastPicR) > kCropEpsilon ||
					std::fabs(dstCropB - geom.lastPicB) > kCropEpsilon;
				if (!overlaysStripped && !cropChanged)
					return out;

				VpvActivityToast::PlacementInput pin;
				pin.pictureRect = { dstCropL, dstCropT, dstCropR, dstCropB };
				pin.outputRect = { geom.outL, geom.outT, geom.outR, geom.outB };
				pin.screenRect = { geom.scrL, geom.scrT, geom.scrR, geom.scrB };
				pin.bitmapWidth = geom.texWidth;
				pin.bitmapHeight = geom.texHeight;
				pin.corner = geom.corner == static_cast<int>(VpvActivityToast::Corner::BottomRight)
					? VpvActivityToast::Corner::BottomRight : VpvActivityToast::Corner::BottomLeft;
				pin.anamorphicScale = geom.anamorphicScale;
				pin.scaleOsd = geom.scaleOsd;
				pin.screenHeight = geom.screenHeight;

				const VpvActivityToast::PlacementResult placed = VpvActivityToast::ComputePlacement(pin);
				geom.lastPicL = dstCropL;
				geom.lastPicT = dstCropT;
				geom.lastPicR = dstCropR;
				geom.lastPicB = dstCropB;
				if (!placed.valid)
				{
					out.stripToast = true;
					return out;
				}
				out.updated = true;
				out.dstL = placed.dstRect.left;
				out.dstT = placed.dstRect.top;
				out.dstR = placed.dstRect.right;
				out.dstB = placed.dstRect.bottom;
				return out;
			}

			LifecycleRegistry& LifecycleRegistry::Instance()
			{
				static LifecycleRegistry registry;
				return registry;
			}

			void LifecycleRegistry::Register(const void* host, std::function<void()> releaseFn,
				std::function<void()> forgetOnShutdownFn)
			{
				if (!host)
					return;
				std::lock_guard<std::mutex> lock(mutex_);
				if (releaseFn)
					hosts_[host] = Entry{ std::move(releaseFn), std::move(forgetOnShutdownFn) };
				else
					hosts_.erase(host);
			}

			void LifecycleRegistry::ReleaseHost(const void* host)
			{
				if (!host)
					return;
				std::function<void()> fn;
				{
					std::lock_guard<std::mutex> lock(mutex_);
					const auto it = hosts_.find(host);
					if (it != hosts_.end())
					{
						fn = std::move(it->second.releaseFn);
						hosts_.erase(it);
					}
				}
				if (fn)
					fn();
			}

			void LifecycleRegistry::ReleaseAll()
			{
				std::vector<std::function<void()>> fns;
				{
					std::lock_guard<std::mutex> lock(mutex_);
					fns.reserve(hosts_.size());
					for (auto& kv : hosts_)
					{
						if (kv.second.forgetOnShutdownFn)
							fns.push_back(std::move(kv.second.forgetOnShutdownFn));
						else if (kv.second.releaseFn)
							fns.push_back(std::move(kv.second.releaseFn));
					}
					hosts_.clear();
				}
				for (auto& fn : fns)
					fn();
			}

			size_t LifecycleRegistry::RegisteredHostCount() const
			{
				std::lock_guard<std::mutex> lock(mutex_);
				return hosts_.size();
			}

			const char* ActivityToastLifecycleModule::Name() const
			{
				return "activity_toast_gpu";
			}

			void ActivityToastLifecycleModule::OnLifecycle(RendererExtension::LifecycleFacts& f)
			{
				if (f.kind == RendererExtension::Lifecycle::GpuReleased)
				{
					LifecycleRegistry::Instance().ReleaseHost(f.host);
				}
				else if (f.kind == RendererExtension::Lifecycle::Shutdown)
				{
					if (f.host)
						LifecycleRegistry::Instance().ReleaseHost(f.host);
					else
						LifecycleRegistry::Instance().ReleaseAll();
				}
			}

			void RegisterActivityToastGpuModule()
			{
				static bool registered = false;
				if (registered)
					return;
				registered = true;
				Hub::ExtensionHub::Instance().AddModule(
					std::unique_ptr<Hub::ISkeletonModule>(new ActivityToastLifecycleModule()));
			}
		}
	}
}
