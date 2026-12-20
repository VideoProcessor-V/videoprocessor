// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

// Pure C++14 implementation of VP-V Dolby Vision fidelity helpers (Tier 1: T1.1-T1.5; Tier 2: T2.1-T2.4).
#include <VP-V/modules/input/signal/DvFidelityMetadata.h>
#include <VP-V/modules/input/signal/VpvDolbyVisionMetadata.h>
#include <VP-V/modules/input/capture/CapturePayload.h>
#include <VP-V/modules/colour/display_mapping/DvMath.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace DvFidelity
{
	namespace
	{
		constexpr uint16_t kPqCodeMax = 4095U;
		constexpr int kOffsetNeutral = 2048;             // 12-bit biased neutral code (2^11)
		constexpr uint16_t kTrimNeutralCode = 2048U;     // 12-bit neutral trim code
		constexpr uint16_t kChromaticityMax = 32767U;    // Q0.15 CIE xy max (2^15 - 1) in CMv4.0 L9/L10

		inline uint16_t ReadBe16(const uint8_t* p)
		{
			return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
		}

		inline int16_t ReadBeS16(const uint8_t* p)
		{
			return static_cast<int16_t>(ReadBe16(p));
		}

		// Reads a 12-bit unsigned value at bit offset `bitPos` (MSB-first) in `buf`.
		inline uint16_t ReadBits12(const uint8_t* buf, size_t bitPos)
		{
			const size_t byteIdx = bitPos / 8;
			const unsigned shift = static_cast<unsigned>(bitPos % 8);
			const uint32_t word = (static_cast<uint32_t>(buf[byteIdx]) << 16) |
				(static_cast<uint32_t>(buf[byteIdx + 1]) << 8) |
				(shift > 4 ? static_cast<uint32_t>(buf[byteIdx + 2]) : 0U);
			return static_cast<uint16_t>((word >> (12U - shift)) & 0xFFFU);
		}

		inline int Pq12FromNits(double nits)
		{
			return static_cast<int>(std::lround(DvMath::PqFromNits(nits) * static_cast<double>(kPqCodeMax)));
		}

		inline uint16_t ClampPq12(int v)
		{
			return v < 0 ? 0U : (v > static_cast<int>(kPqCodeMax) ? kPqCodeMax : static_cast<uint16_t>(v));
		}

		inline bool ValidXy(double x, double y)
		{
			return std::isfinite(x) && std::isfinite(y) && x > 0.0 && y > 0.0 && (x + y) <= 1.0;
		}
	}

	bool ValidPrimaries(const RawPrimaries& p)
	{
		if (!ValidXy(p.rx, p.ry) || !ValidXy(p.gx, p.gy) || !ValidXy(p.bx, p.by) ||
			!ValidXy(p.wx, p.wy) || !((p.wx + p.wy) < 1.0))
			return false;
		const double r[2] = { p.rx, p.ry }, g[2] = { p.gx, p.gy };
		const double b[2] = { p.bx, p.by }, w[2] = { p.wx, p.wy };
		double xyz[3][3];
		return DvMath::RgbToXyz(r, g, b, w, xyz);
	}

	// R2-FIX-DVFID H2: the CM v4.0 predefined colour-space primaries (L9 source_primary_index, L10 target_primary_index),
	// exactly the public reference quietvoid/dovi_tool dolby_vision/src/rpu/extension_metadata/primaries.rs
	// PREDEFINED_COLORSPACE_PRIMARIES (commit 614c816b6446dcd1dbaf433403d499a6026fbb5a, the pin of the local dovi_tool RPU test fixtures).
	// Order per row: red x/y, green x/y, blue x/y, white x/y. Indices 6-8 have imaginary primaries (a y <= 0 or an x of 0):
	// they are kept as published; ValidPrimaries / pl_primaries_valid reject them, so they never reach hdr.prim.
	bool PredefinedSourcePrimaries(uint8_t index, RawPrimaries& out)
	{
		static const double kTable[9][8] = {
			{ 0.68, 0.32, 0.265, 0.69, 0.15, 0.06, 0.3127, 0.329 },              // 0 DCI-P3 D65
			{ 0.64, 0.33, 0.30, 0.60, 0.15, 0.06, 0.3127, 0.329 },               // 1 BT.709
			{ 0.708, 0.292, 0.170, 0.797, 0.131, 0.046, 0.3127, 0.329 },         // 2 BT.2020
			{ 0.63, 0.34, 0.31, 0.595, 0.155, 0.07, 0.3127, 0.329 },             // 3 BT.601 NTSC / SMPTE-C
			{ 0.64, 0.33, 0.29, 0.60, 0.15, 0.06, 0.3127, 0.329 },               // 4 BT.601 PAL / BT.470 BG
			{ 0.68, 0.32, 0.265, 0.69, 0.15, 0.06, 0.314, 0.351 },               // 5 DCI-P3 (DCI white)
			{ 0.7347, 0.2653, 0.0, 1.0, 0.0001, -0.077, 0.32168, 0.33767 },      // 6 ACES
			{ 0.73, 0.28, 0.14, 0.855, 0.10, -0.05, 0.3127, 0.329 },             // 7 S-Gamut
			{ 0.766, 0.275, 0.225, 0.80, 0.089, -0.087, 0.3127, 0.329 },         // 8 S-Gamut3.Cine
		};
		if (index > 8)
			return false;
		const double* r = kTable[index];
		out = { r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7] };
		return true;
	}

	bool ParseL9CustomPrimaries(const uint8_t* payload, size_t length, RawPrimaries& out)
	{
		if (!payload || length != 17)
			return false;
		uint16_t raw[8];
		for (size_t i = 0; i < 8; ++i)
		{
			raw[i] = ReadBe16(payload + 1 + i * 2);
			if (raw[i] > kChromaticityMax)
				return false;
		}
		const double inv = 1.0 / static_cast<double>(kChromaticityMax);
		RawPrimaries p;
		p.rx = raw[0] * inv; p.ry = raw[1] * inv;
		p.gx = raw[2] * inv; p.gy = raw[3] * inv;
		p.bx = raw[4] * inv; p.by = raw[5] * inv;
		p.wx = raw[6] * inv; p.wy = raw[7] * inv;
		if (!ValidPrimaries(p))
			return false;
		out = p;
		return true;
	}

	bool ParseL3Offsets(const uint8_t* payload, size_t length, int16_t& minOff, int16_t& maxOff, int16_t& avgOff)
	{
		if (!payload)
			return false;
		uint16_t rawMin = 0, rawMax = 0, rawAvg = 0;
		if (length == 6)
		{
			rawMin = ReadBe16(payload);
			rawMax = ReadBe16(payload + 2);
			rawAvg = ReadBe16(payload + 4);
		}
		else if (length == 5)
		{
			// 36 bits MSB-first + 4 padding bits (RPU ext_block_length == 5).
			uint64_t bits = 0;
			for (size_t i = 0; i < 5; ++i)
				bits = (bits << 8) | payload[i];
			bits >>= 4;
			rawMin = static_cast<uint16_t>((bits >> 24) & 0xFFFU);
			rawMax = static_cast<uint16_t>((bits >> 12) & 0xFFFU);
			rawAvg = static_cast<uint16_t>(bits & 0xFFFU);
		}
		else
			return false;
		if (rawMin > kPqCodeMax || rawMax > kPqCodeMax || rawAvg > kPqCodeMax)
			return false;
		minOff = static_cast<int16_t>(static_cast<int>(rawMin) - kOffsetNeutral);
		maxOff = static_cast<int16_t>(static_cast<int>(rawMax) - kOffsetNeutral);
		avgOff = static_cast<int16_t>(static_cast<int>(rawAvg) - kOffsetNeutral);
		return true;
	}

	EffectiveL1 ComputeEffectiveL1(const VpvDolbyVisionMetadata& dm, const FrameExtension* ext)
	{
		EffectiveL1 out;
		if (!dm.valid || !dm.hasSceneMetadata ||
			dm.sceneMinPq > kPqCodeMax || dm.sceneMaxPq > kPqCodeMax || dm.sceneAvgPq > kPqCodeMax)
			return out;
		int mn = static_cast<int>(dm.sceneMinPq);
		int mx = static_cast<int>(dm.sceneMaxPq);
		int av = static_cast<int>(dm.sceneAvgPq);
		if (ext && ext->hasL3)
		{
			mn += ext->l3MinPqOffset;
			mx += ext->l3MaxPqOffset;
			av += ext->l3AvgPqOffset;
		}
		out.minPq = ClampPq12(mn);
		out.maxPq = ClampPq12(mx);
		out.avgPq = ClampPq12(av);
		if (out.minPq > out.maxPq)
			out.minPq = out.maxPq;
		if (out.avgPq > out.maxPq)
			out.avgPq = out.maxPq;
		if (out.avgPq < out.minPq)
			out.avgPq = out.minPq;
		out.valid = true;
		return out;
	}

	// R2-FIX-DVFID M4: the CM v4.0 predefined L8 target displays, from the public reference quietvoid/dovi_tool
	// dolby_vision/src/rpu/extension_metadata/blocks/level8.rs trim_target_nits (commit 614c816b6446dcd1dbaf433403d499a6026fbb5a):
	// 16|18|21 => 48, 42 => 108, 24|25 => 300, 27|28 => 600, 48|49 => 1000, 37|38 => 2000 nits; 1 is the 100-nit default
	// target (dovi_tool's Default trim). dovi_tool maps every other id to 100 nits; VP leaves them unresolved (counted and
	// shown), as before. Id 20 is NOT a preset: the public fixture unordered_l8_blocks.bin defines it through L10 (~400 nits).
	// Review L-5: dovi_tool disagrees with itself on 24 / 25: level8.rs trim_target_nits maps them to 300 nits, but level10.rs
	// PRESET_TARGET_DISPLAYS (1, 16, 18, 21, 27, 28, 37, 38, 42, 48, 49) omits them; VP follows level8.rs (the luminance source).
	// Used only with dv_l8_targets on (else index 1 alone, the base's table). 12-bit PQ codes from ST 2084.
	int PredefinedTargetMaxPq(uint8_t index)
	{
		switch (index)
		{
		case 1:  return Pq12FromNits(100.0);    // 2081
		case 16: case 18: case 21:
			return Pq12FromNits(48.0);          // 1787
		case 42: return Pq12FromNits(108.0);    // 2112
		case 24: case 25:
			return Pq12FromNits(300.0);
		case 27: case 28:
			return Pq12FromNits(600.0);         // 2851
		case 48: case 49:
			return Pq12FromNits(1000.0);        // 3079
		case 37: case 38:
			return Pq12FromNits(2000.0);        // 3388
		default:
			return -1;
		}
	}

	// R2-FIX-DVFID M4: the target gamut class per predefined id is VP's ASSUMPTION (no public source gives the primaries of
	// the presets; dovi_tool level8.rs carries nits only). Read only with dv_l8_gamut_match on, for the equal-peak tie-break.
	GamutClass PredefinedTargetPrimaries(uint8_t index)
	{
		switch (index)
		{
		case 1:  return GamutClass::Bt709;
		case 16: case 18: case 21: case 27: case 37: case 42: case 48:
			return GamutClass::DciP3;
		case 28: case 38: case 49:
			return GamutClass::Bt2020;
		default: return GamutClass::Unknown;
		}
	}

	// R2-FIX-DVFID H2: the class of an L10 target_primary_index (same table as L9). The class of 3 / 4 (SMPTE-C, PAL)
	// as BT.709-sized is VP's ASSUMPTION (their volumes are close to BT.709); 6-8 (ACES, S-Gamut) are Unknown.
	GamutClass GamutFromL10PrimaryIndex(uint8_t primaryIndex)
	{
		switch (primaryIndex)
		{
		case 0:
		case 5: return GamutClass::DciP3;
		case 1:
		case 3:
		case 4: return GamutClass::Bt709;
		case 2: return GamutClass::Bt2020;
		default: return GamutClass::Unknown;
		}
	}

	int GamutMatchRank(GamutClass candidate, GamutClass display)
	{
		if (display == GamutClass::Unknown || candidate == GamutClass::Unknown)
			return 0;
		if (candidate == display)
			return 3;
		// Nearest gamut volume fallback when no exact gamut match exists.
		if (display == GamutClass::Bt709)
			return candidate == GamutClass::DciP3 ? 2 : 1;
		if (display == GamutClass::DciP3)
			return candidate == GamutClass::Bt2020 ? 2 : 1;
		return candidate == GamutClass::DciP3 ? 2 : 1; // Bt2020 prefers P3 over BT.709
	}

	static bool ParseL8Container16(const uint8_t* payload, size_t length, VpvDolbyVisionMetadata::Trim& trim)
	{
		if (length < 13)
			return false;
		trim = VpvDolbyVisionMetadata::Trim();
		trim.level = 8;
		trim.targetDisplayIndex = payload[0];
		trim.slope = ReadBe16(payload + 1);
		trim.offset = ReadBe16(payload + 3);
		trim.power = ReadBe16(payload + 5);
		trim.chromaWeight = ReadBe16(payload + 7);
		trim.saturationGain = ReadBe16(payload + 9);
		trim.msWeight = ReadBeS16(payload + 11);
		size_t at = 13;
		if (length >= at + 4)
		{
			trim.hasMidContrastAndClip = true;
			trim.midContrast = ReadBe16(payload + at);
			trim.clipTrim = ReadBe16(payload + at + 2);
			at += 4;
		}
		else if (length >= at + 2)
		{
			// 15-byte container block: target_mid_contrast present without clip_trim (default clip_trim = 2048 neutral).
			trim.hasMidContrastAndClip = true;
			trim.midContrast = ReadBe16(payload + at);
			trim.clipTrim = kTrimNeutralCode;
			at += 2;
		}
		if (length >= at + 6)
		{
			trim.hasSaturationVector = true;
			std::memcpy(trim.saturationVector, payload + at, 6);
			at += 6;
		}
		if (length >= at + 6)
		{
			trim.hasHueVector = true;
			std::memcpy(trim.hueVector, payload + at, 6);
		}
		return true;
	}

	static bool ParseL8RpuPacked(const uint8_t* payload, size_t length, VpvDolbyVisionMetadata::Trim& trim)
	{
		if (length != 10 && length != 12 && length != 13 && length != 19 && length != 25)
			return false;
		trim = VpvDolbyVisionMetadata::Trim();
		trim.level = 8;
		trim.targetDisplayIndex = payload[0];
		// Bits 8..79: six 12-bit fields (slope, offset, power, chromaWeight, saturationGain, msWeight).
		trim.slope = ReadBits12(payload, 8);
		trim.offset = ReadBits12(payload, 20);
		trim.power = ReadBits12(payload, 32);
		trim.chromaWeight = ReadBits12(payload, 44);
		trim.saturationGain = ReadBits12(payload, 56);
		trim.msWeight = static_cast<int16_t>(ReadBits12(payload, 68));
		if (length == 12)
		{
			// 80 + 12 = 92 bits + 4 padding bits: mid_contrast only (clip_trim = 2048 neutral).
			trim.hasMidContrastAndClip = true;
			trim.midContrast = ReadBits12(payload, 80);
			trim.clipTrim = kTrimNeutralCode;
		}
		else if (length >= 13)
		{
			trim.hasMidContrastAndClip = true;
			trim.midContrast = ReadBits12(payload, 80);
			trim.clipTrim = ReadBits12(payload, 92);
			if (length >= 19)
			{
				trim.hasSaturationVector = true;
				std::memcpy(trim.saturationVector, payload + 13, 6);
			}
			if (length >= 25)
			{
				trim.hasHueVector = true;
				std::memcpy(trim.hueVector, payload + 19, 6);
			}
		}
		return true;
	}

	bool ParseTrimPayload(const uint8_t* payload, size_t length, uint8_t level,
		VpvDolbyVisionMetadata::Trim& trim)
	{
		if (!payload)
			return false;
		if (level == 2)
		{
			if (length >= 14)
			{
				trim = VpvDolbyVisionMetadata::Trim();
				trim.level = 2;
				trim.targetMaxPq = ReadBe16(payload);
				trim.slope = ReadBe16(payload + 2);
				trim.offset = ReadBe16(payload + 4);
				trim.power = ReadBe16(payload + 6);
				trim.chromaWeight = ReadBe16(payload + 8);
				trim.saturationGain = ReadBe16(payload + 10);
				trim.msWeight = ReadBeS16(payload + 12);
				return true;
			}
			if (length == 11)
			{
				// RPU bit-packed L2: six 12-bit unsigned fields (72b) + 13-bit signed ms_weight = 85b (+ 3 pad bits).
				trim = VpvDolbyVisionMetadata::Trim();
				trim.level = 2;
				trim.targetMaxPq = ReadBits12(payload, 0);
				trim.slope = ReadBits12(payload, 12);
				trim.offset = ReadBits12(payload, 24);
				trim.power = ReadBits12(payload, 36);
				trim.chromaWeight = ReadBits12(payload, 48);
				trim.saturationGain = ReadBits12(payload, 60);
				const uint16_t rawMs = static_cast<uint16_t>(((static_cast<uint16_t>(payload[9]) << 5) | (payload[10] >> 3)) & 0x1FFFU);
				trim.msWeight = static_cast<int16_t>(rawMs >= 4096U ? static_cast<int>(rawMs) - 8192 : static_cast<int>(rawMs));
				return true;
			}
			return false;
		}
		if (level != 8)
			return false;

		// Lengths uniquely identifying RPU bit-packed L8 (10, 12, 19, 25 bytes).
		if (length == 10 || length == 12 || length == 19 || length == 25)
			return ParseL8RpuPacked(payload, length, trim);

		// Ambiguous 13-byte length: 16-bit BE base container vs RPU bit-packed (base + mid_contrast + clip_trim).
		// In 16-bit BE container form, every 12-bit base trim code is in [0, 4095] and msWeight is -1 or [0, 4095].
		if (length == 13)
		{
			VpvDolbyVisionMetadata::Trim beTrim;
			ParseL8Container16(payload, length, beTrim);
			const bool beInRange = beTrim.slope <= kPqCodeMax && beTrim.offset <= kPqCodeMax &&
				beTrim.power <= kPqCodeMax && beTrim.chromaWeight <= kPqCodeMax &&
				beTrim.saturationGain <= kPqCodeMax &&
				(beTrim.msWeight == -1 || (beTrim.msWeight >= 0 && beTrim.msWeight <= static_cast<int16_t>(kPqCodeMax)));
			if (beInRange)
			{
				trim = beTrim;
				return true;
			}
			return ParseL8RpuPacked(payload, length, trim);
		}

		// 16-bit BE container lengths (15, 17, 23, 29, or longer container payloads).
		return ParseL8Container16(payload, length, trim);
	}

	void StripDynamicToStatic(FrameExtension& ext)
	{
		ext.sceneRefreshFlag = false;
		ext.hasL3 = false;
		ext.l3MinPqOffset = ext.l3MaxPqOffset = ext.l3AvgPqOffset = 0;
		ext.l8TrimCount = 0;
		ext.l8TrimOverflow = false;
		for (auto& t : ext.l8Trims)
			t = VpvDolbyVisionMetadata::Trim();
	}

	// T1.4: ITU-R BT.2035 reference SDR dark-room black floor (100 nits / 2000:1 contrast = 0.05 nits).
	double ComputeBoundedSceneMinPq(const VpvDolbyVisionMetadata& dm, const FrameExtension* ext)
	{
		constexpr double kSceneMinAdaptCeilingNits = 0.05;
		const double staticMin = dm.sourceMinPq <= kPqCodeMax ? static_cast<double>(dm.sourceMinPq) / static_cast<double>(kPqCodeMax) : 0.0;
		const EffectiveL1 eff = ComputeEffectiveL1(dm, ext);
		if (!eff.valid || eff.maxPq == 0)
			return staticMin;
		const double effMin = static_cast<double>(eff.minPq) / static_cast<double>(kPqCodeMax);
		const double effMax = static_cast<double>(eff.maxPq) / static_cast<double>(kPqCodeMax);
		const double ceilPq = staticMin > DvMath::PqFromNits(kSceneMinAdaptCeilingNits)
			? staticMin : DvMath::PqFromNits(kSceneMinAdaptCeilingNits);
		const double bounded = effMin < ceilPq ? effMin : ceilPq;
		return bounded < effMax ? bounded : (staticMin < effMin ? staticMin : effMin);
	}

	// T1.5 (dv_ms_weight): contrast_recovery scaling from a valid non-sentinel ms_weight (0..4095, 2048 = 1.0x).
	// R2-FIX-DVFID H5: the scale is capped at 1.0 - ms_weight may lower the P14 value it is given, never raise it (no
	// public source says Dolby's multi-scale weight is libplacebo's high-frequency recovery; the grain rule forbids
	// adding recovery the need product did not ask for). dovi_tool's Default trim writes 2048, so most titles get 1.0x.
	bool ScaleContrastRecovery(int msWeight, double configured, bool& outNeeded, double& outValue)
	{
		if (msWeight < 0 || msWeight > static_cast<int>(kPqCodeMax))
			return false;
		const double scale = (std::min)(1.0, static_cast<double>(msWeight) / static_cast<double>(kOffsetNeutral));
		outNeeded = msWeight > 0;
		outValue = (outNeeded && configured > 0.0) ? configured * scale : 0.0;
		return true;
	}

	int InterpolateMsWeight(int loMs, int hiMs, double weight, bool single)
	{
		if (single) return loMs;
		if (loMs >= 0 && hiMs >= 0) return static_cast<int>(std::lround(loMs + (hiMs - loMs) * weight));
		return loMs >= 0 ? loMs : hiMs;
	}

	int FadeMsWeight(int loMs, double weight)
	{
		return loMs >= 0 ? static_cast<int>(std::lround(loMs * (1.0 - weight))) : -1;
	}

	bool ParseL9Block(const uint8_t* payload, size_t length, VpvDolbyVisionMetadata& md, FrameExtension* ext)
	{
		if (md.hasL9 || !payload || (length != 1 && length != 17))
			return false;
		if (length == 17)
		{
			RawPrimaries custom;
			if (ParseL9CustomPrimaries(payload, length, custom))
			{
				if (ext)
				{
					ext->hasL9CustomPrimaries = true;
					ext->l9CustomPrimaries = custom;
				}
			}
			else if (payload[0] == 255)
				return false;
		}
		md.hasL9 = true;
		md.l9SourcePrimaryIndex = payload[0];
		return true;
	}

	bool ParseL3Block(const uint8_t* payload, size_t length, FrameExtension& ext)
	{
		if (ext.hasL3)
			return false;
		int16_t minOff = 0, maxOff = 0, avgOff = 0;
		if (!ParseL3Offsets(payload, length, minOff, maxOff, avgOff))
			return false;
		ext.hasL3 = true;
		ext.l3MinPqOffset = minOff;
		ext.l3MaxPqOffset = maxOff;
		ext.l3AvgPqOffset = avgOff;
		return true;
	}

	bool ResolveL9(const VpvDolbyVisionMetadata& md, const FrameExtension* ext, RawPrimaries& out)
	{
		if (!md.hasL9)
			return false;
		if (ext && ext->hasL9CustomPrimaries && ValidPrimaries(ext->l9CustomPrimaries))
		{
			out = ext->l9CustomPrimaries;
			return true;
		}
		return PredefinedSourcePrimaries(md.l9SourcePrimaryIndex, out);
	}

	const FrameExtension* ExtensionFromPayloadSlot(const std::shared_ptr<void>& slot)
	{
		const Vpv::Capture::PayloadExtension* e = Vpv::Capture::ExtensionOf(slot);
		return e && e->hasDvFidelity ? &e->dvFidelity : nullptr;
	}

	// ---- Tier 2 (T2.1, dv_trims_tone_chroma): analytic inverse of VP's Dolby-style rational curve for chroma_weight ----
	// R2-FIX-DVFID L3: the inverse is of VP's curve only. libplacebo's gamut mapping and tone mode sit between that curve
	// and the PRE_OUTPUT trims, so the I_source it recovers is an approximation, not an exact inverse of the chain.
	double InverseToneMapIntensity(const ToneCurveParams& c, double y)
	{
		// Non-finite NaN / -inf clamp to black 0.0 (matching forward curve contract); +inf and finite BTB/WTW stay intact.
		if (std::isnan(y) || (!std::isfinite(y) && y < 0.0))
			return 0.0;
		if (!std::isfinite(y))
			return y;
		if (!c.active)
			return y;
		if (y < c.tMin)
		{
			if (c.sMin > 0.0 && c.tMin > 0.0)
				return c.sMin * (y / c.tMin);
			return c.slopeMin > 1e-12 ? c.sMin + (y - c.tMin) / c.slopeMin : c.sMin;
		}
		if (y > c.tMax)
			return c.slopeMax > 1e-12 ? c.sMax + (y - c.tMax) / c.slopeMax : c.sMax;
		const double denom = c.c2 - c.c3 * y;
		return std::fabs(denom) > 1e-15 ? (y - c.c1) / denom : y;
	}

	double ChromaWeightRatio(double i1, double i2, const ToneCurveParams* curve)
	{
		const double iSrc = (curve && curve->active) ? InverseToneMapIntensity(*curve, i1) : i1;
		return iSrc > 1e-9 ? (i2 / iSrc) : 1.0;
	}

	// ---- Tier 2 (T2.2): Exact ITU-R BT.2100 (Ct, Cp) 6-primary hue angles & piece-wise uniform rotation ----
	namespace
	{
		constexpr double kPi = 3.14159265358979323846;

		inline double Wrap360(double deg)
		{
			double r = std::fmod(deg, 360.0);
			return r < 0.0 ? r + 360.0 : r;
		}

		const double* CachedIctcpAngles()
		{
			// Derived from ITU-R BT.2100 Table 7 (kRgb2020ToLms -> ST 2084 PQ -> kLmsToIctcp) for BT.2020 R/Y/G/C/B/M
			// primaries at a 100-nit reference white. R2-FIX-DVFID L1: these 100-nit angles are applied at every intensity
			// (ICtCp hue drifts slightly with intensity: an approximation), and that Dolby defines the L8 sectors in ICtCp
			// angles at all is VP's assumption (no public source). The shader's DV_ICTCP_PHI literal is pinned to this by
			// DvFidelitySwitchTests::ShaderIctcpAnglesArePinnedToTheCpuDerivation.
			static double angles[6] = {};
			static const bool init = []() {
				constexpr double kRef = 100.0;
				const double primaries[6][3] = {
					{ kRef, 0.0, 0.0 },   // R
					{ kRef, kRef, 0.0 },  // Y
					{ 0.0, kRef, 0.0 },   // G
					{ 0.0, kRef, kRef },  // C
					{ 0.0, 0.0, kRef },   // B
					{ kRef, 0.0, kRef },  // M
				};
				for (int k = 0; k < 6; ++k)
				{
					const double lin[3] = { primaries[k][0] / 10000.0, primaries[k][1] / 10000.0, primaries[k][2] / 10000.0 };
					double lms[3], pq[3], ic[3];
					DvMath::Mul(DvMath::kRgb2020ToLms, lin, lms);
					for (int c = 0; c < 3; ++c)
						pq[c] = DvMath::PqFromNits(lms[c] * 10000.0);
					DvMath::Mul(DvMath::kLmsToIctcp, pq, ic);
					angles[k] = Wrap360(std::atan2(ic[2], ic[1]) * 180.0 / kPi);
				}
				return true;
			}();
			(void)init;
			return angles;
		}
	}

	void IctcpPrimaryAnglesDeg(double outDeg[6])
	{
		const double* a = CachedIctcpAngles();
		for (int k = 0; k < 6; ++k)
			outDeg[k] = a[k];
	}

	double IctcpPrimaryCoordFromCtCp(double ct, double cp, bool& valid)
	{
		if (!std::isfinite(ct) || !std::isfinite(cp) || (ct == 0.0 && cp == 0.0))
		{
			valid = false;
			return 0.0;
		}
		valid = true;
		const double* a = CachedIctcpAngles();
		const double phi = Wrap360(std::atan2(cp, ct) * 180.0 / kPi);
		for (int k = 0; k < 6; ++k)
		{
			const int kn = (k + 1) % 6;
			const double span = Wrap360(a[kn] - a[k]);
			const double d = Wrap360(phi - a[k]);
			if (d <= span || k == 5)
			{
				const double f = span > 1e-9 ? (d < 0.0 ? 0.0 : (d > span ? 1.0 : d / span)) : 0.0;
				return static_cast<double>(k) + f;
			}
		}
		return 0.0;
	}

	double IctcpAngleFromPrimaryCoord(double u)
	{
		const double* a = CachedIctcpAngles();
		if (!std::isfinite(u))
			return a[0];
		double w = std::fmod(u, 6.0);
		if (w < 0.0)
			w += 6.0;
		if (!(w < 6.0))
			w = 0.0;
		const double fl = std::floor(w);
		const int k = static_cast<int>(fl) % 6;
		const int kn = (k + 1) % 6;
		const double f = w - fl;
		const double span = Wrap360(a[kn] - a[k]);
		return Wrap360(a[k] + f * span);
	}

	void IctcpHueEval(double ct, double cp, const double sat[6], const double hueDeg[6],
		bool evalSat, bool evalHue, double& outSat, double& outDeltaRad)
	{
		outSat = 1.0;
		outDeltaRad = 0.0;
		if (!evalSat && !evalHue)
			return;
		bool valid = false;
		const double u = IctcpPrimaryCoordFromCtCp(ct, cp, valid);
		if (!valid || !std::isfinite(u))
			return;
		double w = std::fmod(u, 6.0);
		if (w < 0.0)
			w += 6.0;
		if (!(w < 6.0))
			w = 0.0;
		const double fl = std::floor(w);
		const int i0 = static_cast<int>(fl) % 6;
		const int i1 = (i0 + 1) % 6;
		const double f = w - fl;
		if (evalSat)
			outSat = sat[i0] * (1.0 - f) + sat[i1] * f;
		if (evalHue)
		{
			const double turn = hueDeg[i0] * (1.0 - f) + hueDeg[i1] * f;
			outDeltaRad = turn * kPi / 180.0;
		}
	}

	bool ParseL254Block(const uint8_t* payload, size_t length, FrameExtension& ext)
	{
		if (ext.hasL254 || !payload || length != 2)
			return false;
		ext.hasL254 = true;
		ext.l254DmMode = payload[0];
		ext.l254DmVersionIndex = payload[1];
		return true;
	}

	bool PreferL2FromL254(const FrameExtension* ext)
	{
		return ext != nullptr && ext->hasL254 && ext->l254DmVersionIndex < 2;
	}

	// ---- Tier 2 (T2.3): L5 active-area cold-start bounds for LED APL & peak detection ----
	bool ResolveActivePictureBounds(bool trustedAvailable, int trustedLeft, int trustedTop,
		int trustedRight, int trustedBottom, const VpvDolbyVisionMetadata* dm,
		int sourceWidth, int sourceHeight, int& outLeft, int& outTop, int& outRight, int& outBottom)
	{
		outLeft = trustedLeft;
		outTop = trustedTop;
		outRight = trustedRight;
		outBottom = trustedBottom;
		if (!dm || !dm->valid || !dm->hasActiveArea || sourceWidth <= 0 || sourceHeight <= 0)
			return trustedAvailable;
		const int l5L = static_cast<int>(dm->activeAreaLeft);
		const int l5T = static_cast<int>(dm->activeAreaTop);
		const int l5R = sourceWidth - static_cast<int>(dm->activeAreaRight);
		const int l5B = sourceHeight - static_cast<int>(dm->activeAreaBottom);
		if (l5L < 0 || l5T < 0 || l5R > sourceWidth || l5B > sourceHeight || l5R <= l5L || l5B <= l5T)
			return trustedAvailable;
		// R2-FIX-DVFID M1: L5 only at cold start, until the optical trusted bounds settle. Once they are available they
		// alone decide (a wrong or stale L5 - common enough that dovi_tool ships an L5 editor - can no longer shrink the
		// LED APL or the peak region for the rest of the title).
		if (trustedAvailable)
			return true;
		outLeft = l5L;
		outTop = l5T;
		outRight = l5R;
		outBottom = l5B;
		return true;
	}

	// ---- Tier 2 (T2.4): CMv4.0 L11 intended whitepoint CCT & CIE 15:2004 daylight XYZ ----
	int L11WhitepointCct(uint8_t wpCode)
	{
		if (wpCode == 0 || wpCode > 15)
			return 0;
		return 6504 + static_cast<int>(wpCode) * 375;
	}

	bool L11WhitepointXyz(uint8_t wpCode, double outXyz[3])
	{
		const int cct = L11WhitepointCct(wpCode);
		if (cct <= 0 || !outXyz)
			return false;
		const double T = static_cast<double>(cct);
		const double invT = 1.0 / T;
		const double invT2 = invT * invT;
		const double invT3 = invT2 * invT;
		// CIE 15:2004 CIE D-series illuminant chromaticity (exact published daylight locus).
		const double xD = T <= 7000.0
			? (-4.6070e9 * invT3 + 2.9678e6 * invT2 + 0.09911e3 * invT + 0.244063)
			: (-2.0064e9 * invT3 + 1.9018e6 * invT2 + 0.24748e3 * invT + 0.237040);
		const double yD = -3.000 * xD * xD + 2.870 * xD - 0.275;
		if (!(yD > 0.0) || !(xD > 0.0) || xD + yD >= 1.0)
			return false;
		outXyz[0] = 100.0 * xD / yD;
		outXyz[1] = 100.0;
		outXyz[2] = 100.0 * (1.0 - xD - yD) / yD;
		return true;
	}

	// ---- R2-FIX-DVFID H1: the DV metadata fidelity switches (DvFidelitySwitches.h) -----------------------------------
	// Owner rule 115 COLOUR 23: each display-mapping behaviour behind its OWN switch, OFF until the owner judges it.
	// Every DV-FID behaviour that changes the picture, the LED or libplacebo's parameters reads one member. All default
	// off: with the defaults the DV-tunnel picture is the base's (e52e607db). The Original pathway and
	// dv_display_mapping=original force all of them off (the host passes Switches() there).
	//   dv_l1_authority        L1 scene max/avg replace libplacebo's peak detection
	//   dv_l1_cie_y            libplacebo's tone mapping reads the L1 (CIE_Y) metadata only
	//   dv_l3_scene_min        L3 offsets + bounded per-scene black for the Dolby-style curve
	//   dv_l9_primaries        L9 mastering primaries written into the picture's hdr.prim
	//   dv_scene_refresh_reset scene_refresh_flag resets peak detection / marks a CAM16 cut (rate-guarded)
	//   dv_l5_bounds           L5 active area seeds the LED APL / peak-detect crop until trusted bounds settle
	//   dv_ms_weight           L2/L8 ms_weight may LOWER the P14 contrast recovery (never raise)
	//   dv_l8_targets          CM v4.0 predefined L8 targets (dovi_tool level8.rs) + the sidecar's own L8 store
	//   dv_l8_gamut_match      equal-peak L8 trims chosen by (assumed) target gamut
	//   dv_l254_trim_level     L254 dm_version < 2 keeps L2 trims over L8
	//   dv_trims_ictcp_hue     L8 six-vector hue sectors in ICtCp angles (else the RGB hexagon)
	//   dv_trims_tone_chroma   chroma_weight through the inverse Dolby-style curve
	//   dv_l11_whitepoint      CAM16 reference white from the L11 whitepoint code
	//   dv_resync_relatch      a resync FULL resets the DV state, and the tunnel session at a new queue generation
	bool Switches::Any() const
	{
		return l1Authority || l1CieY || l3SceneMin || l9Primaries || sceneRefreshReset || l5Bounds || msWeight ||
			l8Targets || l8GamutMatch || l254Level || ictcpHue || toneChroma || l11Whitepoint || resyncRelatch;
	}

	const SwitchKey* SwitchKeys()
	{
		static const SwitchKey keys[14] = {
			{ "dv_l1_authority", &Switches::l1Authority, "DV L1 scene values replace peak detection" },
			{ "dv_l1_cie_y", &Switches::l1CieY, "DV tone mapping reads the L1 metadata only" },
			{ "dv_l3_scene_min", &Switches::l3SceneMin, "DV L3 offsets and per-scene black (Dolby-style curve)" },
			{ "dv_l9_primaries", &Switches::l9Primaries, "DV L9 mastering primaries" },
			{ "dv_scene_refresh_reset", &Switches::sceneRefreshReset, "DV scene refresh resets peak detection" },
			{ "dv_l5_bounds", &Switches::l5Bounds, "DV L5 active area for LED and peak measurement" },
			{ "dv_ms_weight", &Switches::msWeight, "DV ms_weight lowers contrast recovery" },
			{ "dv_l8_targets", &Switches::l8Targets, "DV L8 predefined targets (CM v4.0)" },
			{ "dv_l8_gamut_match", &Switches::l8GamutMatch, "DV L8 trims matched by display gamut" },
			{ "dv_l254_trim_level", &Switches::l254Level, "DV L254 version chooses L2 over L8" },
			{ "dv_trims_ictcp_hue", &Switches::ictcpHue, "DV trims: hue sectors in ICtCp" },
			{ "dv_trims_tone_chroma", &Switches::toneChroma, "DV trims: chroma weight through the tone curve" },
			{ "dv_l11_whitepoint", &Switches::l11Whitepoint, "Appearance: L11 whitepoint as reference white" },
			{ "dv_resync_relatch", &Switches::resyncRelatch, "DV state relatch on a resync" },
		};
		return keys;
	}

	size_t SwitchCount() { return 14; }

	Switches AllSwitchesOn()
	{
		Switches s;
		const SwitchKey* k = SwitchKeys();
		for (size_t i = 0; i < SwitchCount(); ++i)
			s.*(k[i].member) = true;
		return s;
	}
}
