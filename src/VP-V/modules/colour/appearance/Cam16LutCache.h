// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <VP-V/modules/colour/appearance/AppearanceStage.h>

#include <libplacebo/dispatch.h>
#include <libplacebo/gpu.h>
#include <libplacebo/renderer.h>

#include <array>
#include <cstddef>
#include <chrono>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>

// W4-6.6 (T2#3): GPU-cached 33^3 FP32 (rgba32f) certified tetrahedral 3D LUT for CAM16 appearance.
// All non-trivial logic lives in Cam16LutCache.cpp to keep Bill translation units at TU +0.
namespace Cam16LutCache
{
	constexpr int kLutSize = 33;

	using Key = AppearanceStage::LutCacheKey;

	// P6-CAM16: the Key holds only what the bake reads. apx_strength, apx_veil, apx_screen_nits and apx_knee (indices 20, 21,
	// 22, 28) are applied per pixel after the lookup, so KeyFromParameters stores 0 for them and KeyEqual ignores them.
	bool KeyEqual(const Key& a, const Key& b);
	Key KeyFromParameters(const AppearanceStage::ParameterList& params, uint64_t deviceEpoch = 0);

	enum class RebakeDecision { Rebake, Keep };

	// The error budget of a kept LUT: 1/4 of one output code at `outputBits` (10 -> 1/4096 of full scale). 0 when the depth
	// is unknown (outputBits outside 1..24), which means "cannot derive": every baked change re-bakes.
	double KeepBound(int outputBits);

	// RA2-L1 / RA2-L2: cached CPU-reference ap_eval_core outputs for one baked key across the
	// certified projection of the 177-point probe lattice of the 33^3 LUT domain:
	//   - 5^3 = 125 coarse lattice nodes (all 8 corners, face centres, and interior quarter grid),
	//   - 28 non-quarter neutral-axis nodes (all 33 diagonal nodes minus the 5 already in 5^3),
	//   - 24 odd-eighth primary and secondary edge nodes (e in {1,3,5,7}/8 along the 6 edges).
	// Uncertified knots (out-of-gamut bisection cliffs or tetrahedral-error cusps, where runtime
	// vp_cam16_appearance.glsl bypasses AP_LUT3D and evaluates live analytic uniforms) are projected
	// inward along the 33^3 lattice toward the neutral axis onto their nearest certified boundary knot.
	// Reused by DecideCached across slewed frames so EvalCore runs ONLY for `next` (staying bit-identical to Decide).
	struct BakedProbes
	{
		static constexpr size_t kCount = 5u * 5u * 5u + static_cast<size_t>(kLutSize - 5) + 4u * 6u;
		Key key;
		std::array<std::array<double, 3>, kCount> points{};
		std::array<std::array<double, 3>, kCount> values{};
		size_t activeCount = 0;
		bool valid = false;
		unsigned long long fills = 0;
		unsigned long long hits = 0;

		void Reset()
		{
			valid = false;
			activeCount = 0;
			key = Key();
		}
	};

	// Whether a new key may reuse the LUT baked for `baked`. Rebake: a baked parameter outside the slewed set changed
	// (settings, preset, device), a cut landed with any baked change, the depth is unknown, or the CPU-reference LUT of `next`
	// differs from that of `baked` by more than KeepBound(outputBits). Keep otherwise (including no baked change at all).
	// The derivation is documented at the definition.
	RebakeDecision Decide(const Key& baked, const Key& next, bool atCut, int outputBits);
	RebakeDecision DecideCached(const Key& baked, const Key& next, bool atCut, int outputBits, BakedProbes& cache);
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
		// only when a baked uniform bit-pattern or the device epoch changed (and Decide says so). Returns nullptr
		// (incrementing LutFallbackCount() and setting LastFallbackReason()) on any failure.
		// P6-CAM16: a changed key re-bakes only per Decide(m_key, key, atCut, outputBits); outputBits 0 (unknown) keeps the
		// bit-exact behaviour (any baked change re-bakes). The per-pixel uniforms are bound by the caller every frame.
		pl_tex Ensure(pl_gpu gpu, const AppearanceStage::ParameterList& params, bool atCut = false, int outputBits = 0);

		// Binds `lut` to `AP_LUT3D` on `hook` when PL_VP_MPV_USER_SHADER_SET_TEXTURE is available.
		// On unsupported libplacebo or bind failure, increments LutFallbackCount() visibly and returns false.
		bool BindToHook(const pl_hook* hook, pl_tex lut); static void UnbindHook(const pl_hook* hook);

		// Destroys cached GPU textures and dispatch on the remembered device and bumps DeviceEpoch().
		void Release();
		// SCO-S-3: forgets GPU handles without dereferencing a previously owned (possibly destroyed) pl_gpu.
		void ForgetGpuHandles();

		pl_tex Texture() const;
		uint64_t DeviceEpoch() const;
		unsigned long long Rebuilds() const;
		unsigned long long LutFallbackCount() const;
		std::string LastFallbackReason() const;
		void RecordFallback(const std::string& reason);
		size_t VramBytes() const;

		// P6-CAM16 visibility: bakes per second over a rolling window, and the seconds since the baked key was baked.
		double RebakesPerSecond() const;
		double BakedKeyAgeSeconds() const;
		unsigned long long Keeps() const;
		unsigned long long BakedProbeFills() const;
		unsigned long long BakedProbeHits() const;
		bool HasBakedProbes() const;
		// " [3D LUT: 0.4 rebakes/s, baked key 12 s old]" for the appearance status line; empty before the first bake.
		std::string StatusSuffix() const;

	private:
		using Clock = std::chrono::steady_clock;
		void ForgetGpuHandlesLocked();
		void RecordFallbackLocked(const std::string& reason);
		double RebakesPerSecondLocked() const;
		double BakedKeyAgeSecondsLocked() const;

		mutable std::mutex m_mutex;
		pl_gpu m_gpu = nullptr;
		pl_dispatch m_dispatch = nullptr;
		pl_tex m_bake = nullptr;
		pl_tex m_lut = nullptr;
		Key m_key;
		bool m_hasKey = false;
		BakedProbes m_bakedProbes;
		uint64_t m_deviceEpoch = 1;
		unsigned long long m_rebuilds = 0;
		unsigned long long m_lutFallbackCount = 0;
		std::string m_lastFallbackReason;
		unsigned long long m_keeps = 0;
		Clock::time_point m_bakedAt{};
		Clock::time_point m_created = Clock::now();
		std::deque<Clock::time_point> m_bakeTimes;   // bakes inside the rolling window
	};
}
