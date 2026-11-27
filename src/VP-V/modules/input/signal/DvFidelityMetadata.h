// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// VP-V Dolby Vision fidelity metadata extension (Tier 1: T1.1-T1.5).
// Pure C++14, zero libplacebo dependency; all non-trivial bodies live in DvFidelity.cpp.
#include <video_frame_formatter/IVideoFrameFormatter.h>

#include <cstddef>
#include <cstdint>
#include <memory>

namespace DvFidelity
{
	struct RawPrimaries
	{
		double rx = 0.0, ry = 0.0;
		double gx = 0.0, gy = 0.0;
		double bx = 0.0, by = 0.0;
		double wx = 0.0, wy = 0.0;
	};

	enum class GamutClass : uint8_t
	{
		Unknown = 0,
		Bt709 = 1,
		DciP3 = 2,
		Bt2020 = 3,
	};

	struct EffectiveL1
	{
		bool valid = false;
		uint16_t minPq = 0;
		uint16_t maxPq = 0;
		uint16_t avgPq = 0;
	};

	struct FrameExtension
	{
		bool sceneRefreshFlag = false;
		bool hasL9CustomPrimaries = false;
		RawPrimaries l9CustomPrimaries;
		static constexpr uint8_t kMaxL8Trims = 16;
		uint8_t l8TrimCount = 0;
		bool l8TrimOverflow = false;
		DolbyVisionTunnelFrameMetadata::Trim l8Trims[kMaxL8Trims];
		bool hasL3 = false;
		int16_t l3MinPqOffset = 0;
		int16_t l3MaxPqOffset = 0;
		int16_t l3AvgPqOffset = 0;
	};

	bool ValidPrimaries(const RawPrimaries& p);
	bool PredefinedSourcePrimaries(uint8_t index, RawPrimaries& out);
	bool ParseL9CustomPrimaries(const uint8_t* payload, size_t length, RawPrimaries& out);
	bool ParseL3Offsets(const uint8_t* payload, size_t length, int16_t& minOff, int16_t& maxOff, int16_t& avgOff);
	EffectiveL1 ComputeEffectiveL1(const DolbyVisionTunnelFrameMetadata& dm, const FrameExtension* ext);
	int PredefinedTargetMaxPq(uint8_t index);
	GamutClass PredefinedTargetPrimaries(uint8_t index);
	GamutClass GamutFromL10PrimaryIndex(uint8_t primaryIndex);
	int GamutMatchRank(GamutClass candidate, GamutClass display);
	bool ParseTrimPayload(const uint8_t* payload, size_t length, uint8_t level, DolbyVisionTunnelFrameMetadata::Trim& trim);
	void StripDynamicToStatic(FrameExtension& ext);
	double ComputeBoundedSceneMinPq(const DolbyVisionTunnelFrameMetadata& dm, const FrameExtension* ext);
	bool ScaleContrastRecovery(int msWeight, double configured, bool& outNeeded, double& outValue);
	int InterpolateMsWeight(int loMs, int hiMs, double weight, bool single);
	int FadeMsWeight(int loMs, double weight);
	bool ParseL9Block(const uint8_t* payload, size_t length, DolbyVisionTunnelFrameMetadata& md, FrameExtension* ext);
	bool ParseL3Block(const uint8_t* payload, size_t length, FrameExtension& ext);
	bool ResolveL9(const DolbyVisionTunnelFrameMetadata& md, const FrameExtension* ext, RawPrimaries& out);
	const FrameExtension* ExtensionFromPayloadSlot(const std::shared_ptr<void>& slot);
}
