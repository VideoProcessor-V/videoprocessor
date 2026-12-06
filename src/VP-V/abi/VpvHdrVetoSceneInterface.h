// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Isolated VP-V extension interface for HDR inference SDR-veto scene queries
// ("vpv.hdr_veto_scene.v1") and its no-cache host-side call wrappers.
// Routes U7 scene demand, capture->renderer sequence translation, and sealed U7
// scene cut peeks across the EXE <-> renderer DLL boundary so the static-library
// registries in VideoProcessor-Lib never split-brain between EXE and DLL.

#include <IRenderer.h>
#include <VP-V/abi/VpvRendererAccess.h>

#include <cstdint>

namespace Vpv
{
	class IVpvHdrVetoScene
	{
	public:
		static constexpr const char* Iid() { return "vpv.hdr_veto_scene.v1"; }
		// Raises or withdraws the renderer-side U7 scene demand ("HDR veto") on this renderer.
		virtual void SyncSceneDemand(bool running) = 0;
		// Translates a capture-driver (counter, timestamp) recorded at renderer Ingress into
		// this renderer's sourceSequence.
		virtual bool ResolveCaptureSequence(
			uint64_t captureCounter,
			int64_t timestampTicks,
			uint64_t& sourceSeqOut) const = 0;
		// Peeks the sealed U7 cut verdict for `sequence` in this renderer's FrameAnalysis::Store.
		virtual bool PeekSceneCut(uint64_t sequence, bool& cutOut) const = 0;
		// Returns the highest sequence currently sealed with kScene in this renderer's
		// FrameAnalysis::Store (0 when none), and optionally the store ring depth.
		virtual uint64_t LatestSealedSceneSequence(uint64_t* storeDepthOut) const = 0;

	protected:
		~IVpvHdrVetoScene() = default;
	};
}

namespace VpvCalls
{
	inline bool SyncHdrVetoSceneDemand(IVideoRenderer* renderer, bool running)
	{
		Vpv::IVpvHdrVetoScene* i = Vpv::Query<Vpv::IVpvHdrVetoScene>(renderer);
		if (!i)
			return false;
		i->SyncSceneDemand(running);
		return true;
	}

	inline bool HdrVetoResolveCaptureSequence(
		IVideoRenderer* renderer,
		uint64_t captureCounter,
		int64_t timestampTicks,
		uint64_t& sourceSeqOut)
	{
		sourceSeqOut = 0;
		Vpv::IVpvHdrVetoScene* i = Vpv::Query<Vpv::IVpvHdrVetoScene>(renderer);
		return i && i->ResolveCaptureSequence(captureCounter, timestampTicks, sourceSeqOut);
	}

	inline bool PeekHdrVetoSceneCut(
		IVideoRenderer* renderer,
		uint64_t sequence,
		bool& cutOut)
	{
		cutOut = false;
		Vpv::IVpvHdrVetoScene* i = Vpv::Query<Vpv::IVpvHdrVetoScene>(renderer);
		return i && i->PeekSceneCut(sequence, cutOut);
	}

	inline uint64_t LatestSealedHdrVetoSceneSequence(
		IVideoRenderer* renderer,
		uint64_t* storeDepthOut = nullptr)
	{
		if (storeDepthOut)
			*storeDepthOut = 0;
		Vpv::IVpvHdrVetoScene* i = Vpv::Query<Vpv::IVpvHdrVetoScene>(renderer);
		return i ? i->LatestSealedSceneSequence(storeDepthOut) : 0;
	}
}
