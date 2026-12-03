// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Isolated VP-V extension interface for the Live Activity Corner Toast ("vpv.activity_toast.v1")
// and its no-cache host-side call wrappers. Kept separate from VpvInterfaces.h / VpvHostCalls.h
// so Bill's LibplaceboVideoRenderer.h and VideoProcessorDlg.cpp TUs add 0 lines.

#include <IRenderer.h>
#include <VP-V/abi/VpvInterfaces.h>
#include <VP-V/abi/VpvRendererAccess.h>
#include <VP-V/core/ActivityToastModel.h>

#include <cstdint>

namespace Vpv
{
	class IVpvActivityToast
	{
	public:
		static constexpr const char* Iid() { return "vpv.activity_toast.v1"; }
		virtual bool SetOverlay(const uint32_t* bgraPixels, int width, int height, int strideBytes, int corner) = 0;
		virtual bool GetSnapshot(VpvActivityToast::LiveActivitySnapshot& snapshot) const = 0;

	protected:
		~IVpvActivityToast() = default;
	};
}

namespace VpvCalls
{
	inline bool SetActivityToastOverlay(IVideoRenderer* renderer, const uint32_t* bgraPixels,
		int width, int height, int strideBytes, int corner)
	{
		Vpv::IVpvActivityToast* i = Vpv::Query<Vpv::IVpvActivityToast>(renderer);
		return i && i->SetOverlay(bgraPixels, width, height, strideBytes, corner);
	}

	inline bool GetActivityToastSnapshot(IVideoRenderer* renderer, VpvActivityToast::LiveActivitySnapshot& snapshot)
	{
		snapshot = VpvActivityToast::LiveActivitySnapshot();
		Vpv::IVpvActivityToast* i = Vpv::Query<Vpv::IVpvActivityToast>(renderer);
		return i && i->GetSnapshot(snapshot);
	}
}
