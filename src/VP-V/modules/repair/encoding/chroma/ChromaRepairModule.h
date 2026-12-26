// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// ChromaRepairModule.h (Slot 70: repair.encoding / chroma)
// Governing Release Contract (2026-12-26):
//   - STEADY is the one colour enlargement (slot 120) and VP-V DEFAULT ("steady").
//   - BasicChroma (Lanczos 3) is the visible fallback and selectable ("lanczos3").
//   - libplacebo stays selectable ("off"). ChromaCfl is preserved on the side, non-default.
//   - Player-upsample undo (CR-3a..3e) is LOG-ONLY by default until Claude approves figures;
//     act only when exactly one (filter, siting) matches delivered colour within rounding;
//     keep 8-bit logged separately.
//   - Siting policy: stated siting wins; else Left (SDR) / TopLeft (BT.2020 PQ).
//     Luma inference may ONLY warn, NEVER switch.
//   - CR-2 stays an empty, bit-exact pass-through (NullPassThroughLaw = "passthrough-empty").
//   - ZERO LAW-0 / LAW-1b / LAW-2 code.

#include <VP-V/modules/input/source_analysis/identity/SourceGeometryProduct.h>
#include "PlayerUpsampleUndo.h"

#include <cmath>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace Vpv
{
	namespace Chroma
	{
		enum class ChromaRepairMode : uint8_t
		{
			Off = 0,
			Baseline = 1
		};

		enum class ChromaUpscaleMode : uint8_t
		{
			Off = 0,       // libplacebo's configured chroma_upscaler
			Steady = 1,    // Slot 120 VP-V default: STEADY
			Lanczos3 = 2   // Slot 120 visible fallback / selectable: BasicChroma Lanczos 3
		};

		struct ChromaRepairSettings
		{
			ChromaRepairMode repairMode = ChromaRepairMode::Off;
			ChromaUpscaleMode upscaleMode = ChromaUpscaleMode::Steady;
			bool originalPathway = false;
		};

		ChromaRepairSettings ParseChromaRepairSettings(
			const std::string& chromaRepairValue,
			const std::string& chromaUpscaleVpValue,
			bool originalPathway);

		// Exact ITU-R BT.601 / BT.709 / BT.2020 code scaling between 8/10/12-bit and limited/full range.
		inline double ScaleCodeForBitDepthAndRange(
			double code,
			uint8_t srcBits,
			uint8_t dstBits,
			bool srcFullRange,
			bool dstFullRange)
		{
			if (srcBits == dstBits && srcFullRange == dstFullRange)
				return code;
			if (srcBits < 8 || dstBits < 8 || srcBits > 16 || dstBits > 16)
				return code;

			const double srcLimitedScale = std::ldexp(1.0, static_cast<int>(srcBits) - 8);
			const double dstLimitedScale = std::ldexp(1.0, static_cast<int>(dstBits) - 8);
			const double srcFullMax = static_cast<double>((1u << srcBits) - 1u);
			const double dstFullMax = static_cast<double>((1u << dstBits) - 1u);

			const double srcMin = srcFullRange ? 0.0 : (16.0 * srcLimitedScale);
			const double srcMax = srcFullRange ? srcFullMax : (240.0 * srcLimitedScale);
			const double dstMin = dstFullRange ? 0.0 : (16.0 * dstLimitedScale);
			const double dstMax = dstFullRange ? dstFullMax : (240.0 * dstLimitedScale);

			const double srcSpan = srcMax - srcMin;
			if (srcSpan <= 0.0)
				return code;
			const double norm = (code - srcMin) / srcSpan;
			return dstMin + norm * (dstMax - dstMin);
		}

		struct ChromaRepairStatus
		{
			SourceGeometry::ChromaGridState gridState = SourceGeometry::ChromaGridState::Native;
			SourceGeometry::ChromaSubsampling deliveredSubsampling = SourceGeometry::ChromaSubsampling::Yuv420;
			SourceGeometry::PlayerChromaFilter undoFilter = SourceGeometry::PlayerChromaFilter::Unknown;
			SourceGeometry::ChromaSitingKind statedSiting = SourceGeometry::ChromaSitingKind::Unknown;
			SourceGeometry::ChromaSitingKind estimatedSitingWarn = SourceGeometry::ChromaSitingKind::Unknown; // warn only!
			SourceGeometry::ChromaSitingKind effectiveSiting = SourceGeometry::ChromaSitingKind::Left;
			bool lumaSitingMismatchWarn = false;
			bool isEightBit = false;
			bool logOnly = true;
			bool uniqueUndoMatch = false;
			UndoStatus undoStatus = UndoStatus::FallbackDisabled;
			const char* lawName = "passthrough-empty";
			const char* enlargerName = "steady";
			bool singleEnlargementActive = false;
			double shiftXOut = 0.0;
			double shiftYOut = 0.0;
			double costMs = 0.0;
			bool fallbackEngaged = false;
			std::string fallbackReason;
		};

		// Empty CR-2 extension slot for Claude's future motion-adapted chroma repair (TD).
		class IChromaRepairLaw
		{
		public:
			virtual ~IChromaRepairLaw() {}
			virtual const char* Name() const = 0;
			virtual void Apply(
				const PlaneBufferF32& inCb,
				const PlaneBufferF32& inCr,
				const PlaneBufferF32& luma,
				const float* codingDamageGauge,
				float amount,
				PlaneBufferF32& outCb,
				PlaneBufferF32& outCr,
				std::vector<float>& outDeltaMap) const = 0;
		};

		// Sole law wired in Stage 1: bit-exact pass-through, exact 0.0f delta map.
		class NullPassThroughLaw final : public IChromaRepairLaw
		{
		public:
			const char* Name() const override;
			void Apply(
				const PlaneBufferF32& inCb,
				const PlaneBufferF32& inCr,
				const PlaneBufferF32& luma,
				const float* codingDamageGauge,
				float amount,
				PlaneBufferF32& outCb,
				PlaneBufferF32& outCr,
				std::vector<float>& outDeltaMap) const override;
		};

		struct ChromaRepairOutput
		{
			PlaneBufferF32 cb;
			PlaneBufferF32 cr;
			std::vector<float> deltaMap;
			std::vector<uint8_t> revertedMask;
			UndoDiagnostics undoDiag;
			UndoUniquenessReport uniqueness;
			ChromaRepairStatus status;
			std::string undoLogLine;
			bool bypassLibplaceboChromaShift = false;
		};

		class ChromaRepairModule
		{
		public:
			ChromaRepairModule();
			explicit ChromaRepairModule(std::shared_ptr<const IChromaRepairLaw> law);

			// Optional host-path spy hook for verifying the player call site is live.
			using InvocationSpy = std::function<void(const ChromaRepairStatus&)>;
			void SetInvocationSpy(InvocationSpy spy) { spy_ = spy; }

			// Single canonical entry point (slot 70):
			//   format/pathway gate -> siting resolve (stated/default only, luma warn-only)
			//   -> uniqueness check + log-only undo -> NullPassThroughLaw ("passthrough-empty")
			//   -> single-enlargement handoff (STEADY / Lanczos 3 -> shiftXOut=0, shiftYOut=0).
			ChromaRepairOutput ProcessFrame(
				const PlaneBufferF32& inCb,
				const PlaneBufferF32& inCr,
				const PlaneBufferF32& luma,
				const float* codingDamageGauge,
				float lawAmount,
				const UndoParams& undoParams,
				const ChromaRepairSettings& settings) const;

			const IChromaRepairLaw& Law() const { return *law_; }

		private:
			std::shared_ptr<const IChromaRepairLaw> law_;
			InvocationSpy spy_;
		};

		std::string FormatUndoLogLine(const UndoUniquenessReport& rep, const ChromaRepairStatus& st);
		std::string FormatCtrlIStatus(const ChromaRepairStatus& st);
	} // namespace Chroma
} // namespace Vpv
