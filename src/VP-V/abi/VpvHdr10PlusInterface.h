// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Isolated VP-V extension interface for per-frame SMPTE ST 2094-40 (HDR10+)
// dynamic metadata ingress ("vpv.hdr10plus_sidedata.v1") and its host-side
// call wrappers. Allows VP-V-owned capture / DirectShow filter ingress
// (e.g. VPRendererFilter) to deliver parsed Hdr10PlusMetadata or raw ITU-T T.35
// SEI payloads to the live renderer without mutating Bill's IVideoRenderer or
// existing IVpvTimedFileFrames v1 ABI.

#include <IRenderer.h>
#include <VP-V/abi/VpvRendererAccess.h>
#include <VP-V/core/lib/Hdr10PlusMetadata.h>

#include <cstddef>
#include <cstdint>

namespace Vpv
{
	class IVpvHdr10PlusSideData
	{
	public:
		static constexpr const char* Iid() { return "vpv.hdr10plus_sidedata.v1"; }

		// Attaches parsed SMPTE ST 2094-40 dynamic metadata to the next frame
		// enqueued by the caller on this renderer. Passing invalid/absent metadata
		// clears any pending metadata cleanly.
		virtual void NoteNextFrameHdr10Plus(const Hdr10PlusMetadata& meta) = 0;

		// Parses a raw ITU-T T.35 ST 2094-40 payload (e.g. HDMI VSIF / SEI) and
		// attaches it to the next enqueued frame. Returns true if valid metadata
		// was parsed.
		virtual bool NoteNextFrameHdr10PlusT35(const uint8_t* data, size_t size) = 0;

		// Clears any pending per-frame HDR10+ side data (format change / flush).
		virtual void ClearPendingHdr10Plus() = 0;

	protected:
		~IVpvHdr10PlusSideData() = default;
	};
}

namespace VpvCalls
{
	inline bool NoteNextFrameHdr10Plus(IVideoRenderer* renderer, const Hdr10PlusMetadata& meta)
	{
		Vpv::IVpvHdr10PlusSideData* i = Vpv::Query<Vpv::IVpvHdr10PlusSideData>(renderer);
		if (!i)
			return false;
		i->NoteNextFrameHdr10Plus(meta);
		return true;
	}

	inline bool NoteNextFrameHdr10PlusT35(IVideoRenderer* renderer, const uint8_t* data, size_t size)
	{
		Vpv::IVpvHdr10PlusSideData* i = Vpv::Query<Vpv::IVpvHdr10PlusSideData>(renderer);
		return i && i->NoteNextFrameHdr10PlusT35(data, size);
	}

	inline bool ClearPendingHdr10Plus(IVideoRenderer* renderer)
	{
		Vpv::IVpvHdr10PlusSideData* i = Vpv::Query<Vpv::IVpvHdr10PlusSideData>(renderer);
		if (!i)
			return false;
		i->ClearPendingHdr10Plus();
		return true;
	}
}
