// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <VP-V/modules/colour/appearance/AppearanceStage.h>

#include <libplacebo/dispatch.h>
#include <libplacebo/gpu.h>
#include <libplacebo/renderer.h>

#include <cstddef>
#include <cstdint>
#include <string>

// W4-6.6 (T2#3): GPU-cached 33^3 FP32 (rgba32f) certified tetrahedral 3D LUT for CAM16 appearance.
// All non-trivial logic lives in Cam16LutCache.cpp to keep Bill translation units at TU +0.
namespace Cam16LutCache
{
	constexpr int kLutSize = 33;

	using Key = AppearanceStage::LutCacheKey;

	bool KeyEqual(const Key& a, const Key& b);
	Key KeyFromParameters(const AppearanceStage::ParameterList& params, uint64_t deviceEpoch = 0);
	bool SetTextureSupported();
	// Exact fallback reason shown when libplacebo lacks pl_mpv_user_shader_set_texture (shared by BindToHook and the host).
	extern const char* const kSetTextureUnavailableReason;

	class Cache
	{
	public:
		Cache();
		~Cache();
		Cache(const Cache&) = delete;
		Cache& operator=(const Cache&) = delete;

		// Ensures the 33^3 rgba32f 3D LUT matches `params` on `gpu`, baking in 2 compute passes
		// only when any of the 48 uniform bit-patterns or device epoch changed. Returns nullptr
		// (incrementing LutFallbackCount() and setting LastFallbackReason()) on any failure.
		pl_tex Ensure(pl_gpu gpu, const AppearanceStage::ParameterList& params);

		// Binds `lut` to `AP_LUT3D` on `hook` when PL_VP_MPV_USER_SHADER_SET_TEXTURE is available.
		// On unsupported libplacebo or bind failure, increments LutFallbackCount() visibly and returns false.
		bool BindToHook(const pl_hook* hook, pl_tex lut); static void UnbindHook(const pl_hook* hook);

		// Destroys cached GPU textures and dispatch on the remembered device and bumps DeviceEpoch().
		void Release();

		pl_tex Texture() const;
		uint64_t DeviceEpoch() const;
		unsigned long long Rebuilds() const;
		unsigned long long LutFallbackCount() const;
		const std::string& LastFallbackReason() const;
		void RecordFallback(const std::string& reason);
		size_t VramBytes() const;

	private:
		pl_gpu m_gpu = nullptr;
		pl_dispatch m_dispatch = nullptr;
		pl_tex m_bake = nullptr;
		pl_tex m_lut = nullptr;
		Key m_key;
		bool m_hasKey = false;
		uint64_t m_deviceEpoch = 1;
		unsigned long long m_rebuilds = 0;
		unsigned long long m_lutFallbackCount = 0;
		std::string m_lastFallbackReason;
	};
}
