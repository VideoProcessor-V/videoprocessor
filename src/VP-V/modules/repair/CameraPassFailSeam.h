// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// CE lane A (audit S5, T20(a) / T21 / T23(a)): a TEST-ONLY failure seam for the camera-variant GPU passes. A test arms one site with
// FailNext(site, n); the next n camera-variant passes of that site then report failure exactly as a refused or failed dispatch does
// (the caller's own failure branch runs: Late, NotePassFailed, the base-text fallback), and the pass itself is skipped.
// Unarmed (production, every ordinary run) a site costs one relaxed atomic load that reads 0: behaviour is unchanged. Only the camera
// variant of a pass consults it, so a camera-off pass can never be failed by it. Camera-type-free. C++14.

#include <atomic>

namespace VpRepair
{
	namespace CameraPassFailSeam
	{
		enum class Site : int
		{
			GrainMap = 0,        // AdaptiveDownscale: the grain map pass, camera variant (T20(a))
			TextureStats,        // TextureRestore: the tile statistics pass, camera variant (T21)
			TextureRef,          // TextureRestore: the references and gains pass, camera variant (T21)
			VectorField,         // RenderedWarp: the sigma-delta vector field pass, camera variant; the base text then runs (T23(a))
			Debander,            // VpDebander: the deband pass, camera variant (T21 family)
			Count
		};

		inline std::atomic<int>& Armed(Site s)
		{
			static std::atomic<int> armed[static_cast<int>(Site::Count)];
			return armed[static_cast<int>(s)];
		}

		// Test: fail the next `count` camera-variant passes of `site` (0 disarms).
		inline void FailNext(Site s, int count = 1) { Armed(s).store(count, std::memory_order_relaxed); }

		// Pass site: true = report this camera-variant pass as failed (consumes one armed failure).
		inline bool Take(Site s)
		{
			std::atomic<int>& a = Armed(s);
			int n = a.load(std::memory_order_relaxed);
			while (n > 0)
				if (a.compare_exchange_weak(n, n - 1, std::memory_order_relaxed))
					return true;
			return false;
		}
	}
}
