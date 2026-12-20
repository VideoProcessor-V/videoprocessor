// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <VP-V/core/SkeletonAcquire.h>

#include <cstdint>
#include <functional>

namespace Vpv
{
	namespace Camera
	{
		// Builds the P8 camera-labels GPU OwnerFill without pulling device-texture headers in here
		// (OwnerFillsTakeNoPrivateDeviceTextures invariant). The caller supplies a lookup callback
		// that resolves the current frame's camera-label texture handle and dimensions as void*.
		inline VpSkeleton::OwnerFill MakeCameraLabelsGpuOwnerFill(
			std::function<bool(const void* host, uint64_t seq, void*& resourceOut, uint32_t& wOut, uint32_t& hOut)> lookup)
		{
			VpSkeleton::OwnerFill fill;
			fill.view = true;
			fill.frameScoped = true;
			fill.renderThreadOnly = true;
			fill.fill = [lookup = std::move(lookup)](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) -> bool {
				if (!req.host || !lookup)
				{
					out.declineReason = "camera labels unavailable";
					return false;
				}
				void* res = nullptr;
				uint32_t w = 0;
				uint32_t h = 0;
				if (!lookup(req.host, req.seq, res, w, h) || res == nullptr)
				{
					out.declineReason = "camera labels unavailable";
					return false;
				}
				out.gpu.resource = res;
				out.gpu.width = w;
				out.gpu.height = h;
				out.gpu.bytes = 0;
				return true;
			};
			return fill;
		}
	}
}
