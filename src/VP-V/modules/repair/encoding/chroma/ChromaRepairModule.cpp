// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "ChromaRepairModule.h"

#include <cctype>
#include <chrono>
#include <cstring>
#include <iomanip>
#include <sstream>

namespace Vpv
{
	namespace Chroma
	{
		namespace
		{
			std::string ToLowerTrimmed(const std::string& input)
			{
				size_t begin = 0, end = input.size();
				while (begin < end && std::isspace(static_cast<unsigned char>(input[begin])) != 0) ++begin;
				while (end > begin && std::isspace(static_cast<unsigned char>(input[end - 1])) != 0) --end;
				std::string out;
				out.reserve(end - begin);
				for (size_t i = begin; i < end; ++i)
					out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(input[i]))));
				return out;
			}

			void CopyPlaneBitExact(const PlaneBufferF32& src, PlaneBufferF32& dst)
			{
				dst.width = src.width;
				dst.height = src.height;
				dst.stride = src.stride;
				dst.data.resize(src.data.size());
				if (!src.data.empty())
					std::memcpy(&dst.data[0], &src.data[0], src.data.size() * sizeof(float));
			}

			const char* GridStateName(SourceGeometry::ChromaGridState s)
			{
				switch (s)
				{
				case SourceGeometry::ChromaGridState::Native: return "native";
				case SourceGeometry::ChromaGridState::PlayerEnlarged: return "player-enlarged";
				case SourceGeometry::ChromaGridState::Unknown:
				default: return "unknown";
				}
			}

			const char* FilterName(SourceGeometry::PlayerChromaFilter f)
			{
				switch (f)
				{
				case SourceGeometry::PlayerChromaFilter::NearestRepeat: return "nearest";
				case SourceGeometry::PlayerChromaFilter::Bilinear: return "bilinear";
				case SourceGeometry::PlayerChromaFilter::CubicCatmullRom: return "catmull-rom";
				case SourceGeometry::PlayerChromaFilter::CubicMitchell: return "mitchell";
				case SourceGeometry::PlayerChromaFilter::Lanczos: return "lanczos";
				case SourceGeometry::PlayerChromaFilter::Unknown:
				default: return "unknown";
				}
			}

			const char* SitingName(SourceGeometry::ChromaSitingKind s)
			{
				switch (s)
				{
				case SourceGeometry::ChromaSitingKind::Left: return "left";
				case SourceGeometry::ChromaSitingKind::Center: return "center";
				case SourceGeometry::ChromaSitingKind::TopLeft: return "top-left";
				case SourceGeometry::ChromaSitingKind::Unknown:
				default: return "unknown";
				}
			}

			const char* EnlargerName(ChromaUpscaleMode m)
			{
				switch (m)
				{
				case ChromaUpscaleMode::Steady: return "steady";
				case ChromaUpscaleMode::Lanczos3: return "lanczos3";
				case ChromaUpscaleMode::Off:
				default: return "libplacebo";
				}
			}

			bool IsSubsampled(SourceGeometry::ChromaSubsampling s)
			{
				return s == SourceGeometry::ChromaSubsampling::Yuv420 ||
				       s == SourceGeometry::ChromaSubsampling::Yuv422;
			}

			double ElapsedMs(const std::chrono::steady_clock::time_point& a,
			                 const std::chrono::steady_clock::time_point& b)
			{
				return std::chrono::duration<double, std::milli>(b - a).count();
			}
		} // namespace

		ChromaRepairSettings ParseChromaRepairSettings(
			const std::string& chromaRepairValue,
			const std::string& chromaUpscaleVpValue,
			bool originalPathway)
		{
			ChromaRepairSettings s;
			s.originalPathway = originalPathway;
			s.repairMode = (ToLowerTrimmed(chromaRepairValue) == "baseline")
				? ChromaRepairMode::Baseline
				: ChromaRepairMode::Off;
			const std::string up = ToLowerTrimmed(chromaUpscaleVpValue);
			if (up == "off")
				s.upscaleMode = ChromaUpscaleMode::Off;
			else if (up == "lanczos3")
				s.upscaleMode = ChromaUpscaleMode::Lanczos3;
			else
				s.upscaleMode = ChromaUpscaleMode::Steady; // 2026-12-26 RELEASE: VP-V default ON
			return s;
		}

		const char* NullPassThroughLaw::Name() const
		{
			return "passthrough-empty";
		}

		void NullPassThroughLaw::Apply(
			const PlaneBufferF32& inCb,
			const PlaneBufferF32& inCr,
			const PlaneBufferF32& /*luma*/,
			const float* /*codingDamageGauge*/,
			float /*amount*/,
			PlaneBufferF32& outCb,
			PlaneBufferF32& outCr,
			std::vector<float>& outDeltaMap) const
		{
			CopyPlaneBitExact(inCb, outCb);
			CopyPlaneBitExact(inCr, outCr);
			outDeltaMap.assign(inCb.data.size(), 0.0f);
		}

		ChromaRepairModule::ChromaRepairModule()
			: law_(std::make_shared<NullPassThroughLaw>())
		{
		}

		ChromaRepairModule::ChromaRepairModule(std::shared_ptr<const IChromaRepairLaw> law)
			: law_(law ? law : std::make_shared<NullPassThroughLaw>())
		{
		}

		ChromaRepairOutput ChromaRepairModule::ProcessFrame(
			const PlaneBufferF32& inCb,
			const PlaneBufferF32& inCr,
			const PlaneBufferF32& luma,
			const float* codingDamageGauge,
			float lawAmount,
			const UndoParams& undoParams,
			const ChromaRepairSettings& settings) const
		{
			const auto t0 = std::chrono::steady_clock::now();
			ChromaRepairOutput out;
			const SourceGeometry::ChromaSitingKind effectiveSiting =
				SourceGeometry::ResolveChromaSiting(undoParams.chain.statedSiting, undoParams.chain.isBt2020Pq);

			out.status.gridState = undoParams.chain.gridState;
			out.status.deliveredSubsampling = undoParams.chain.deliveredSubsampling;
			out.status.undoFilter = undoParams.chain.estimatedPlayerFilter;
			out.status.statedSiting = undoParams.chain.statedSiting;
			out.status.estimatedSitingWarn = undoParams.chain.estimatedSiting;
			out.status.effectiveSiting = effectiveSiting;
			out.status.lumaSitingMismatchWarn =
				(undoParams.chain.estimatedSiting != SourceGeometry::ChromaSitingKind::Unknown &&
				 undoParams.chain.estimatedSiting != effectiveSiting);
			out.status.isEightBit = (undoParams.chain.deliveredBitDepth == 8);
			out.status.logOnly = undoParams.logOnly || undoParams.chain.logOnly;
			out.status.lawName = law_->Name();
			out.status.enlargerName = settings.originalPathway ? "bill-original" : EnlargerName(settings.upscaleMode);

                        auto finishPassThrough = [&](const std::string& reason, UndoStatus uStatus, bool isFallback) -> ChromaRepairOutput {
				CopyPlaneBitExact(inCb, out.cb);
				CopyPlaneBitExact(inCr, out.cr);
				out.deltaMap.assign(inCb.data.size(), 0.0f);
				out.status.undoStatus = uStatus;
                                out.status.fallbackEngaged = isFallback;
				out.status.fallbackReason = reason;
				out.status.costMs = ElapsedMs(t0, std::chrono::steady_clock::now());
				if (spy_) spy_(out.status);
				return out;
			};

			if (settings.originalPathway)
                                return finishPassThrough("original-pathway-active", UndoStatus::FallbackDisabled, false);
			if (settings.repairMode == ChromaRepairMode::Off && settings.upscaleMode == ChromaUpscaleMode::Off)
                                return finishPassThrough("disabled-by-config", UndoStatus::FallbackDisabled, false);
			if (undoParams.chain.deliveredSubsampling == SourceGeometry::ChromaSubsampling::Rgb)
                                return finishPassThrough("rgb-input-noop", UndoStatus::FallbackDisabled, false);
			if (undoParams.chain.isDolbyVisionTunnel)
                                return finishPassThrough("dovi-pt-tunnel-bypass", UndoStatus::FallbackDolbyVisionTunnel, true);

			const uint8_t bits = undoParams.chain.deliveredBitDepth;
			if (bits != 8 && bits != 10 && bits != 12)
                                return finishPassThrough("unsupported-bit-depth", UndoStatus::FallbackInvalidInput, true);

			PlaneBufferF32 stageCb, stageCr;
			if (settings.repairMode == ChromaRepairMode::Baseline)
			{
				const bool needsUndoCheck = (undoParams.chain.gridState == SourceGeometry::ChromaGridState::PlayerEnlarged);
				if (needsUndoCheck)
				{
					out.uniqueness = EvaluateUndoCandidatesCpu(inCb, inCr, undoParams);
					out.status.uniqueUndoMatch = out.uniqueness.uniqueMatch;
					out.undoLogLine = FormatUndoLogLine(out.uniqueness, out.status);
				}

				// 2026-12-26 RELEASE: act ONLY when one filter+siting reproduces delivered colour within
				// rounding and the others do not, AND matched siting agrees with stated/default siting
				// (never apply a filter matched under one siting using a different siting).
				const bool uniqueMatchesAuthoritativeSiting =
					out.uniqueness.uniqueMatch && (out.uniqueness.bestSiting == effectiveSiting);
				if (needsUndoCheck && !uniqueMatchesAuthoritativeSiting)
				{
					out.undoDiag.status = UndoStatus::FallbackNotUniqueMatch;
					out.undoDiag.isEightBit = out.status.isEightBit;
					out.undoDiag.logOnly = out.status.logOnly;
					out.undoDiag.sitingUsed = effectiveSiting;
					out.undoDiag.reason = out.uniqueness.uniqueMatch
						? "unique candidate siting disagrees with stated/default siting (luma warn-only)"
						: "non-unique filter+siting match within rounding bound";
					out.status.undoStatus = UndoStatus::FallbackNotUniqueMatch;
					out.status.fallbackEngaged = true;
					out.status.fallbackReason = out.undoDiag.reason;
					CopyPlaneBitExact(inCb, stageCb);
					CopyPlaneBitExact(inCr, stageCr);
				}
				else
				{
					UndoParams effectiveParams = undoParams;
					effectiveParams.logOnly = out.status.logOnly;
					if (needsUndoCheck && uniqueMatchesAuthoritativeSiting)
					{
						effectiveParams.chain.estimatedPlayerFilter = out.uniqueness.bestFilter;
					}
					UndoResult ur = ApplyUndoCpu(inCb, inCr, effectiveParams);
					ur.diag.uniqueCandidateMatch = out.uniqueness.uniqueMatch;
					out.undoDiag = ur.diag;
					out.revertedMask = ur.revertedMask;
					out.status.undoStatus = ur.diag.status;
					out.status.undoFilter = ur.diag.filterUsed;
					out.status.effectiveSiting = ur.diag.sitingUsed;

					if (ur.diag.status == UndoStatus::Ok ||
					    ur.diag.status == UndoStatus::PassThroughNative ||
					    ur.diag.status == UndoStatus::LogOnlyObserved)
					{
						stageCb = ur.cb;
						stageCr = ur.cr;
					}
					else
					{
						out.status.fallbackEngaged = true;
						out.status.fallbackReason = ur.diag.reason;
						CopyPlaneBitExact(inCb, stageCb);
						CopyPlaneBitExact(inCr, stageCr);
					}
				}
			}
			else
			{
				out.status.undoStatus = UndoStatus::FallbackDisabled;
				CopyPlaneBitExact(inCb, stageCb);
				CopyPlaneBitExact(inCr, stageCr);
			}

			// CR-2 slot: NullPassThroughLaw ("passthrough-empty") — bit-exact, zero delta.
			law_->Apply(stageCb, stageCr, luma, codingDamageGauge, lawAmount, out.cb, out.cr, out.deltaMap);

			// Single-enlargement handoff when STEADY or Lanczos 3 is active on subsampled YCbCr.
			if ((settings.upscaleMode == ChromaUpscaleMode::Steady ||
			     settings.upscaleMode == ChromaUpscaleMode::Lanczos3) &&
			    IsSubsampled(undoParams.chain.deliveredSubsampling))
			{
				out.status.singleEnlargementActive = true;
				out.status.shiftXOut = 0.0;
				out.status.shiftYOut = 0.0;
				out.bypassLibplaceboChromaShift = true;
			}
			else
			{
				double sx = 0.0, sy = 0.0;
				detail::CanonicalShiftLumaPx(out.status.effectiveSiting, sx, sy, undoParams.chain.isBt2020Pq);
				out.status.shiftXOut = sx;
				out.status.shiftYOut = sy;
				out.bypassLibplaceboChromaShift = false;
			}

			out.status.costMs = ElapsedMs(t0, std::chrono::steady_clock::now());
			if (spy_) spy_(out.status);
			return out;
		}

		std::string FormatUndoLogLine(const UndoUniquenessReport& rep, const ChromaRepairStatus& st)
		{
			std::ostringstream os;
			os << "ChromaUndoLog: bucket=" << (rep.isEightBit ? "8bit-SEPARATE(soft-colour-risk)" : "10_12bit")
			   << " logOnly=" << (st.logOnly ? "yes" : "no")
			   << " unique=" << (rep.uniqueMatch ? "yes" : "no")
			   << " matches=" << rep.matchCount
			   << " best=" << FilterName(rep.bestFilter) << "/" << SitingName(rep.bestSiting)
			   << " bestErr=" << std::fixed << std::setprecision(4) << rep.bestMaxErrorCodes
			   << " secondErr=" << rep.secondBestMaxErrorCodes
			   << " bound=" << rep.roundingBoundCodes
			   << " sitingStated=" << SitingName(st.statedSiting)
			   << " sitingEff=" << SitingName(st.effectiveSiting);
			if (st.lumaSitingMismatchWarn)
				os << " WARN_lumaSiting=" << SitingName(st.estimatedSitingWarn) << "(ignored)";
			return os.str();
		}

		std::string FormatCtrlIStatus(const ChromaRepairStatus& st)
		{
			std::ostringstream os;
			os << "Chroma: enlarger=" << (st.enlargerName ? st.enlargerName : "?")
			   << " grid=" << GridStateName(st.gridState)
			   << " logOnly=" << (st.logOnly ? "yes" : "no")
			   << " law=" << (st.lawName ? st.lawName : "?")
			   << " undo=" << FilterName(st.undoFilter)
			   << " bits=" << (st.isEightBit ? "8(sep)" : "10+")
			   << " siting=" << SitingName(st.statedSiting)
			   << "->" << SitingName(st.effectiveSiting);
			if (st.lumaSitingMismatchWarn)
				os << "(lumaWarn=" << SitingName(st.estimatedSitingWarn) << ")";
			os << " singleEnlarge=" << (st.singleEnlargementActive ? "yes" : "no")
			   << " cost=" << std::fixed << std::setprecision(2) << st.costMs << "ms";
			if (st.fallbackEngaged && !st.fallbackReason.empty())
				os << " fallback=" << st.fallbackReason;
			return os.str();
		}
	} // namespace Chroma
} // namespace Vpv
