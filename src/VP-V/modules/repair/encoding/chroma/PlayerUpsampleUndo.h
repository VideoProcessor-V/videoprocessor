// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// PlayerUpsampleUndo.h (CR-3c / CR-3d / CR-3e)
// Pure C++14 CPU reference for undoing confirmed player chroma upsampling
// (4:2:0 -> 4:2:2 / 4:4:4) with optional combined single-resample SourceRebase
// folding (1080p-in-4K: ONE resample, never two), exact sample-pick / separable
// banded Cholesky least-squares inverse, per-cell round-trip truth check,
// active-picture clamping via core/ChromaSiting.h (black bars excluded),
// BTB/WTW pass-through (zero range clamping), and explicit fallback diagnostics.
//
// Governing Release Contract (2026-12-26):
//   - LOG-ONLY by default until Claude approves figures.
//   - Act only when EXACTLY ONE (filter, siting) reproduces delivered colour within
//     rounding bound and all other tested candidates do not.
//   - 8-bit colour is always flagged and logged separately (soft-colour undo loss
//     up to ~5.9 dB in one film).
//   - Siting policy: stated siting wins; else Left (SDR) / TopLeft (BT.2020 PQ).
//     Luma inference may ONLY warn, NEVER switch.
//   - CR-2 stays an empty bit-exact pass-through. ZERO LAW-0 / LAW-1b / LAW-2 code.

#include <VP-V/core/ChromaSiting.h>
#include <VP-V/modules/input/source_analysis/identity/SourceGeometryProduct.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

namespace Vpv
{
	namespace Chroma
	{
		enum class UndoStatus : uint8_t
		{
			Ok = 0,
			PassThroughNative = 1,
			FallbackUnknownFilter = 2,
			FallbackToneCurve = 3,
			FallbackRgbClipped = 4,
			FallbackDolbyVisionTunnel = 5,
			FallbackInvalidInput = 6,
			FallbackDisabled = 7,
			FallbackNotUniqueMatch = 8,
			LogOnlyObserved = 9
		};

		struct ActiveRect
		{
			int left = 0;
			int top = 0;
			int right = 0;
			int bottom = 0;
		};

		struct PlaneBufferF32
		{
			int width = 0;
			int height = 0;
			int stride = 0;
			std::vector<float> data;

			bool IsValid() const
			{
				return width > 0 && height > 0 && stride >= width &&
				       static_cast<size_t>(stride) * static_cast<size_t>(height) <= data.size();
			}

			float At(int x, int y) const
			{
				return data[static_cast<size_t>(y) * static_cast<size_t>(stride) + static_cast<size_t>(x)];
			}

			float& At(int x, int y)
			{
				return data[static_cast<size_t>(y) * static_cast<size_t>(stride) + static_cast<size_t>(x)];
			}
		};

		struct UndoParams
		{
			SourceGeometry::ChromaChainRecord chain;
			ActiveRect activeLumaRect;
			int lumaWidth = 0;
			int lumaHeight = 0;
			int rebaseTargetChromaW = 0;  // 0 = undo to coded grid on delivered raster; >0 = combined 1080p-in-4K single resample
			int rebaseTargetChromaH = 0;
			bool hasPostEnlargeToneCurve = false;
			bool hasRgbClipping = false;
			bool enabled = false;
			// 2026-12-26 RELEASE: log-only by default; do NOT substitute undone planes into render path until approved.
			bool logOnly = true;
			// 0.0 = auto-derive via DerivedRoundingBoundCodes(chain.deliveredBitDepth, regLambda).
			double roundingCodes = 0.0;
			// Purely numerical Tikhonov singularity guard for U^T U + regLambda * I in normalized unit-gain filter space.
			double regLambda = 1e-6;
		};

		struct UndoCandidateEval
		{
			SourceGeometry::PlayerChromaFilter filter = SourceGeometry::PlayerChromaFilter::Unknown;
			SourceGeometry::ChromaSitingKind siting = SourceGeometry::ChromaSitingKind::Unknown;
			double maxRoundTripErrorCodes = 0.0;
			uint64_t revertedCells = 0;
			uint64_t totalActiveCells = 0;
			bool withinRounding = false;
		};

		struct UndoUniquenessReport
		{
			bool uniqueMatch = false;
			bool isEightBit = false;
			int matchCount = 0;
			double roundingBoundCodes = 0.0;
			SourceGeometry::PlayerChromaFilter bestFilter = SourceGeometry::PlayerChromaFilter::Unknown;
			SourceGeometry::ChromaSitingKind bestSiting = SourceGeometry::ChromaSitingKind::Unknown;
			double bestMaxErrorCodes = 0.0;
			double secondBestMaxErrorCodes = 0.0;
			std::vector<UndoCandidateEval> candidates;
		};

		struct UndoDiagnostics
		{
			UndoStatus status = UndoStatus::FallbackDisabled;
			SourceGeometry::PlayerChromaFilter filterUsed = SourceGeometry::PlayerChromaFilter::Unknown;
			SourceGeometry::ChromaSitingKind sitingUsed = SourceGeometry::ChromaSitingKind::Left;
			bool lumaSitingMismatchWarn = false; // warn only — never switched!
			bool isEightBit = false;             // always tracked separately per 2026-12-26 RELEASE
			bool logOnly = true;
			bool uniqueCandidateMatch = false;
			bool usedSamplePick = false;
			bool usedLeastSquares = false;
			bool usedCombinedRebase = false;
			int resampleCount = 0;  // 0 = pass-through, 1 = single undo or combined undo+rebase (NEVER 2)
			uint64_t totalActiveCells = 0;
			uint64_t verifiedCells = 0;
			uint64_t revertedCells = 0;
			double maxRoundTripErrorCodes = 0.0;
			std::string reason;
		};

		struct UndoResult
		{
			PlaneBufferF32 cb;
			PlaneBufferF32 cr;
			std::vector<uint8_t> revertedMask;  // 1 byte per delivered-grid cell: 1 if reverted to delivered colour
			UndoDiagnostics diag;
		};

		// Derivation (Rule 1 — mid-tread integer quantization + unit-gain round-trip):
		//   8-bit:  1.0 + 0.000255 = 1.000255 codes
		//   10-bit: 1.0 + 0.001023 = 1.001023 codes
		//   12-bit: 1.0 + 0.004095 = 1.004095 codes
		inline double DerivedRoundingBoundCodes(uint8_t bitDepth, double regLambda = 1e-6)
		{
			const uint8_t b = (bitDepth >= 8 && bitDepth <= 16) ? bitDepth : 10;
			const double fullSpan = static_cast<double>((1u << b) - 1u);
			const double quantHalfLsb = 0.5;
			const double roundHalfLsb = 0.5;
			const double solverBias = (regLambda > 0.0 && std::isfinite(regLambda)) ? (regLambda * fullSpan) : 0.0;
			return quantHalfLsb + roundHalfLsb + solverBias;
		}

		inline bool VerifyRoundTripCell(double deliveredCode, double reconstructedCode, double roundingCodes)
		{
			return std::isfinite(reconstructedCode) &&
			       std::fabs(reconstructedCode - deliveredCode) <= roundingCodes;
		}

		namespace detail
		{
			constexpr double kPi = 3.14159265358979323846;

			inline double Sinc(double x)
			{
				if (std::fabs(x) < 1e-12)
					return 1.0;
				const double px = kPi * x;
				return std::sin(px) / px;
			}

			// Mitchell-Netravali parametric cubic kernel (B, C).
			// Catmull-Rom: B = 0, C = 1/2.  Mitchell: B = 1/3, C = 1/3.
			inline double MitchellNetravali(double d, double B, double C)
			{
				const double x = std::fabs(d);
				if (x >= 2.0)
					return 0.0;
				const double x2 = x * x;
				const double x3 = x2 * x;
				if (x < 1.0)
				{
					return ((12.0 - 9.0 * B - 6.0 * C) * x3 +
					        (-18.0 + 12.0 * B + 6.0 * C) * x2 +
					        (6.0 - 2.0 * B)) / 6.0;
				}
				return ((-B - 6.0 * C) * x3 +
				        (6.0 * B + 30.0 * C) * x2 +
				        (-12.0 * B - 48.0 * C) * x +
				        (8.0 * B + 24.0 * C)) / 6.0;
			}

			inline double EvalFilterKernel(SourceGeometry::PlayerChromaFilter filter, double dist)
			{
				const double ad = std::fabs(dist);
				switch (filter)
				{
				case SourceGeometry::PlayerChromaFilter::NearestRepeat:
					return (ad <= 0.5) ? 1.0 : 0.0;
				case SourceGeometry::PlayerChromaFilter::Bilinear:
					return (ad < 1.0) ? (1.0 - ad) : 0.0;
				case SourceGeometry::PlayerChromaFilter::CubicCatmullRom:
					return MitchellNetravali(ad, 0.0, 0.5);
				case SourceGeometry::PlayerChromaFilter::CubicMitchell:
					return MitchellNetravali(ad, 1.0 / 3.0, 1.0 / 3.0);
				case SourceGeometry::PlayerChromaFilter::Lanczos:
					return (ad < 3.0) ? (Sinc(dist) * Sinc(dist / 3.0)) : 0.0;
				case SourceGeometry::PlayerChromaFilter::Unknown:
				default:
					return 0.0;
				}
			}

			inline int FilterRadius(SourceGeometry::PlayerChromaFilter filter)
			{
				switch (filter)
				{
				case SourceGeometry::PlayerChromaFilter::NearestRepeat:
				case SourceGeometry::PlayerChromaFilter::Bilinear:
					return 1;
				case SourceGeometry::PlayerChromaFilter::CubicCatmullRom:
				case SourceGeometry::PlayerChromaFilter::CubicMitchell:
					return 2;
				case SourceGeometry::PlayerChromaFilter::Lanczos:
					return 3;
				case SourceGeometry::PlayerChromaFilter::Unknown:
				default:
					return 0;
				}
			}

			// Canonical luma-pixel siting offsets matching core/ChromaSiting.h and ENLARGE-01 s6:
			//   Left:    (-0.5,  0.0)
			//   Center:  ( 0.0,  0.0)
			//   TopLeft: (-0.5, -0.5)
			// Unknown resolves via ResolveChromaSiting(Unknown, isBt2020Pq).
			inline void CanonicalShiftLumaPx(
				SourceGeometry::ChromaSitingKind siting,
				double& outShiftX,
				double& outShiftY,
				bool isBt2020Pq = false)
			{
				const SourceGeometry::ChromaSitingKind resolved =
					SourceGeometry::ResolveChromaSiting(siting, isBt2020Pq);
				switch (resolved)
				{
				case SourceGeometry::ChromaSitingKind::Left:
					outShiftX = -0.5;
					outShiftY = 0.0;
					break;
				case SourceGeometry::ChromaSitingKind::Center:
					outShiftX = 0.0;
					outShiftY = 0.0;
					break;
				case SourceGeometry::ChromaSitingKind::TopLeft:
					outShiftX = -0.5;
					outShiftY = -0.5;
					break;
				case SourceGeometry::ChromaSitingKind::Unknown:
				default:
					outShiftX = -0.5;
					outShiftY = 0.0;
					break;
				}
			}

			struct AxisRowWeights
			{
				int startIdx = 0;
				int count = 0;
				double w[8] = { 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0 };
			};

			inline std::vector<AxisRowWeights> BuildAxisWeights(
				int srcLen,
				int dstLen,
				double srcFactor,
				double dstFactor,
				double srcShiftLumaPx,
				double dstShiftLumaPx,
				int srcLo,
				int dstLo,
				SourceGeometry::PlayerChromaFilter filter)
			{
				std::vector<AxisRowWeights> rows(static_cast<size_t>(dstLen));
				if (srcLen <= 0 || dstLen <= 0)
					return rows;

				const bool isIdentity = (srcLen == dstLen) &&
				                        (std::fabs(srcFactor - dstFactor) < 1e-9) &&
				                        (std::fabs(srcShiftLumaPx - dstShiftLumaPx) < 1e-9);
				if (isIdentity)
				{
					for (int k = 0; k < dstLen; ++k)
					{
						rows[static_cast<size_t>(k)].startIdx = k;
						rows[static_cast<size_t>(k)].count = 1;
						rows[static_cast<size_t>(k)].w[0] = 1.0;
					}
					return rows;
				}

				const int radius = FilterRadius(filter);
				for (int k = 0; k < dstLen; ++k)
				{
					const double lumaPos = (static_cast<double>(dstLo + k) + 0.5) * dstFactor + dstShiftLumaPx - 0.5;
					const double u = (lumaPos + 0.5 - srcShiftLumaPx) / srcFactor - 0.5 - static_cast<double>(srcLo);

					AxisRowWeights& row = rows[static_cast<size_t>(k)];
					if (filter == SourceGeometry::PlayerChromaFilter::NearestRepeat)
					{
						int idx = static_cast<int>(std::floor(u + 0.5));
						idx = (std::max)(0, (std::min)(idx, srcLen - 1));
						row.startIdx = idx;
						row.count = 1;
						row.w[0] = 1.0;
						continue;
					}

					const int center = static_cast<int>(std::floor(u));
					const int tapLo = center - radius + 1;
					const int tapHi = (std::min)(tapLo + 7, center + radius);

					double tmpW[8] = {};
					int tmpIdx[8] = {};
					double sum = 0.0;
					int n = 0;
					for (int t = tapLo; t <= tapHi; ++t)
					{
						const int clamped = (std::max)(0, (std::min)(t, srcLen - 1));
						const double w = EvalFilterKernel(filter, u - static_cast<double>(t));
						tmpIdx[n] = clamped;
						tmpW[n] = w;
						sum += w;
						++n;
					}

					int minIdx = srcLen - 1;
					int maxIdx = 0;
					for (int i = 0; i < n; ++i)
					{
						minIdx = (std::min)(minIdx, tmpIdx[i]);
						maxIdx = (std::max)(maxIdx, tmpIdx[i]);
					}
					maxIdx = (std::min)(maxIdx, minIdx + 7);
					row.startIdx = minIdx;
					row.count = maxIdx - minIdx + 1;
					const double invSum = (std::fabs(sum) > 1e-12) ? (1.0 / sum) : 1.0;
					for (int i = 0; i < n; ++i)
					{
						const int off = tmpIdx[i] - minIdx;
						if (off >= 0 && off < 8)
							row.w[off] += tmpW[i] * invSum;
					}
				}
				return rows;
			}

			// Symmetric banded Cholesky solver for (U^T U + lambda * I) x = U^T y.
			class BandedCholesky1D
			{
			public:
				bool Factorize(const std::vector<AxisRowWeights>& U, int srcLen, double lambda)
				{
					n_ = srcLen;
					bw_ = 0;
					if (n_ <= 0)
						return false;
					for (size_t r = 0; r < U.size(); ++r)
						if (U[r].count > 1)
							bw_ = (std::max)(bw_, U[r].count - 1);
					const int stride = bw_ + 1;
					L_.assign(static_cast<size_t>(n_) * static_cast<size_t>(stride), 0.0);
					for (int i = 0; i < n_; ++i)
						L_[static_cast<size_t>(i) * stride] = lambda;

					for (size_t r = 0; r < U.size(); ++r)
					{
						const AxisRowWeights& row = U[r];
						for (int a = 0; a < row.count; ++a)
						{
							const int ia = row.startIdx + a;
							const double wa = row.w[a];
							if (ia < 0 || ia >= n_ || wa == 0.0) continue;
							for (int b = 0; b <= a; ++b)
							{
								const int ib = row.startIdx + b;
								const double wb = row.w[b];
								if (ib < 0 || ib >= n_ || wb == 0.0) continue;
								const int d = ia - ib;
								if (d <= bw_)
									L_[static_cast<size_t>(ia) * stride + d] += wa * wb;
							}
						}
					}

					for (int i = 0; i < n_; ++i)
					{
						double diag = L_[static_cast<size_t>(i) * stride];
						for (int k = (std::max)(0, i - bw_); k < i; ++k)
						{
							const double lik = L_[static_cast<size_t>(i) * stride + (i - k)];
							diag -= lik * lik;
						}
						if (diag <= 1e-15)
							return false;
						const double lii = std::sqrt(diag);
						L_[static_cast<size_t>(i) * stride] = lii;
						const double invLii = 1.0 / lii;
						const int jMax = (std::min)(n_ - 1, i + bw_);
						for (int j = i + 1; j <= jMax; ++j)
						{
							double val = L_[static_cast<size_t>(j) * stride + (j - i)];
							for (int k = (std::max)(0, j - bw_); k < i; ++k)
								val -= L_[static_cast<size_t>(j) * stride + (j - k)] * L_[static_cast<size_t>(i) * stride + (i - k)];
							L_[static_cast<size_t>(j) * stride + (j - i)] = val * invLii;
						}
					}
					return true;
				}

				void SolveInPlace(double* x) const
				{
					const int stride = bw_ + 1;
					for (int i = 0; i < n_; ++i)
					{
						double sum = x[i];
						for (int k = (std::max)(0, i - bw_); k < i; ++k)
							sum -= L_[static_cast<size_t>(i) * stride + (i - k)] * x[k];
						x[i] = sum / L_[static_cast<size_t>(i) * stride];
					}
					for (int i = n_ - 1; i >= 0; --i)
					{
						double sum = x[i];
						const int jMax = (std::min)(n_ - 1, i + bw_);
						for (int j = i + 1; j <= jMax; ++j)
							sum -= L_[static_cast<size_t>(j) * stride + (j - i)] * x[j];
						x[i] = sum / L_[static_cast<size_t>(i) * stride];
					}
				}

			private:
				int n_ = 0;
				int bw_ = 0;
				std::vector<double> L_;
			};

			inline void ApplyForward1D(const std::vector<AxisRowWeights>& U, const double* x, double* y, int dstLen)
			{
				for (int k = 0; k < dstLen; ++k)
				{
					const AxisRowWeights& row = U[static_cast<size_t>(k)];
					double sum = 0.0;
					for (int t = 0; t < row.count; ++t)
						sum += row.w[t] * x[row.startIdx + t];
					y[k] = sum;
				}
			}

			inline void ApplyTranspose1D(const std::vector<AxisRowWeights>& U, const double* y, int dstLen, double* rhs, int srcLen)
			{
				std::fill(rhs, rhs + srcLen, 0.0);
				for (int k = 0; k < dstLen; ++k)
				{
					const double yk = y[k];
					const AxisRowWeights& row = U[static_cast<size_t>(k)];
					for (int t = 0; t < row.count; ++t)
					{
						const int idx = row.startIdx + t;
						if (idx >= 0 && idx < srcLen)
							rhs[idx] += row.w[t] * yk;
					}
				}
			}

			inline PlaneBufferF32 ClonePlane(const PlaneBufferF32& src)
			{
				PlaneBufferF32 dst;
				dst.width = src.width;
				dst.height = src.height;
				dst.stride = src.width;
				dst.data.assign(static_cast<size_t>(dst.stride) * static_cast<size_t>(dst.height), 0.0f);
				for (int y = 0; y < src.height; ++y)
					for (int x = 0; x < src.width; ++x)
						dst.At(x, y) = src.At(x, y);
				return dst;
			}

			inline void SolveAxisLeastSquares(
				const PlaneBufferF32& in,
				const std::vector<AxisRowWeights>& ux,
				const std::vector<AxisRowWeights>& uy,
				const BandedCholesky1D& cholX,
				const BandedCholesky1D& cholY,
				int cxLo, int cxW, int cyLo, int cyH,
				int dxLo, int dxW, int dyLo, int dyH,
				PlaneBufferF32& outCoded)
			{
				std::vector<double> rowIn(static_cast<size_t>(dxW));
				std::vector<double> rowRhs(static_cast<size_t>(cxW));
				std::vector<double> mid(static_cast<size_t>(cxW) * static_cast<size_t>(dyH), 0.0);

				for (int y = 0; y < dyH; ++y)
				{
					for (int x = 0; x < dxW; ++x)
						rowIn[static_cast<size_t>(x)] = static_cast<double>(in.At(dxLo + x, dyLo + y));
					ApplyTranspose1D(ux, rowIn.data(), dxW, rowRhs.data(), cxW);
					cholX.SolveInPlace(rowRhs.data());
					for (int x = 0; x < cxW; ++x)
						mid[static_cast<size_t>(y) * cxW + x] = rowRhs[static_cast<size_t>(x)];
				}

				std::vector<double> colIn(static_cast<size_t>(dyH));
				std::vector<double> colRhs(static_cast<size_t>(cyH));
				for (int x = 0; x < cxW; ++x)
				{
					for (int y = 0; y < dyH; ++y)
						colIn[static_cast<size_t>(y)] = mid[static_cast<size_t>(y) * cxW + x];
					ApplyTranspose1D(uy, colIn.data(), dyH, colRhs.data(), cyH);
					cholY.SolveInPlace(colRhs.data());
					for (int y = 0; y < cyH; ++y)
						outCoded.At(cxLo + x, cyLo + y) = static_cast<float>(colRhs[static_cast<size_t>(y)]);
				}
			}

			inline void ReconstructForward(
				const PlaneBufferF32& coded,
				const std::vector<AxisRowWeights>& ux,
				const std::vector<AxisRowWeights>& uy,
				int cxLo, int cxW, int cyLo, int cyH,
				int dxLo, int dxW, int dyLo, int dyH,
				PlaneBufferF32& outDelivered)
			{
				std::vector<double> rowSrc(static_cast<size_t>(cxW));
				std::vector<double> rowDst(static_cast<size_t>(dxW));
				std::vector<double> mid(static_cast<size_t>(dxW) * static_cast<size_t>(cyH), 0.0);

				for (int y = 0; y < cyH; ++y)
				{
					for (int x = 0; x < cxW; ++x)
						rowSrc[static_cast<size_t>(x)] = static_cast<double>(coded.At(cxLo + x, cyLo + y));
					ApplyForward1D(ux, rowSrc.data(), rowDst.data(), dxW);
					for (int x = 0; x < dxW; ++x)
						mid[static_cast<size_t>(y) * dxW + x] = rowDst[static_cast<size_t>(x)];
				}

				std::vector<double> colSrc(static_cast<size_t>(cyH));
				std::vector<double> colDst(static_cast<size_t>(dyH));
				for (int x = 0; x < dxW; ++x)
				{
					for (int y = 0; y < cyH; ++y)
						colSrc[static_cast<size_t>(y)] = mid[static_cast<size_t>(y) * dxW + x];
					ApplyForward1D(uy, colSrc.data(), colDst.data(), dyH);
					for (int y = 0; y < dyH; ++y)
						outDelivered.At(dxLo + x, dyLo + y) = static_cast<float>(colDst[static_cast<size_t>(y)]);
				}
			}
		} // namespace detail

		inline void ApplyForwardCpu(
			const PlaneBufferF32& coded,
			int dstW,
			int dstH,
			SourceGeometry::PlayerChromaFilter filter,
			SourceGeometry::ChromaSitingKind siting,
			const ActiveRect& activeChromaRect,
                        PlaneBufferF32& outDelivered,
                        bool isBt2020Pq = false)
		{
			outDelivered.width = dstW;
			outDelivered.height = dstH;
			outDelivered.stride = dstW;
			outDelivered.data.assign(static_cast<size_t>(dstW) * static_cast<size_t>(dstH), 0.0f);
			if (!coded.IsValid() || dstW <= 0 || dstH <= 0)
				return;

			double shiftX = 0.0, shiftY = 0.0;
                        detail::CanonicalShiftLumaPx(siting, shiftX, shiftY, isBt2020Pq);
			const int cxLo = (std::max)(0, (std::min)(activeChromaRect.left, coded.width));
			const int cxHi = (activeChromaRect.right > cxLo) ? (std::min)(activeChromaRect.right, coded.width) : coded.width;
			const int cyLo = (std::max)(0, (std::min)(activeChromaRect.top, coded.height));
			const int cyHi = (activeChromaRect.bottom > cyLo) ? (std::min)(activeChromaRect.bottom, coded.height) : coded.height;

			const double fx = static_cast<double>(dstW) / static_cast<double>(coded.width);
			const double fy = static_cast<double>(dstH) / static_cast<double>(coded.height);
			const int dxLo = (std::max)(0, static_cast<int>(std::floor(cxLo * fx + 0.5)));
			const int dxHi = (std::min)(dstW, static_cast<int>(std::floor(cxHi * fx + 0.5)));
			const int dyLo = (std::max)(0, static_cast<int>(std::floor(cyLo * fy + 0.5)));
			const int dyHi = (std::min)(dstH, static_cast<int>(std::floor(cyHi * fy + 0.5)));

			const auto ux = detail::BuildAxisWeights(cxHi - cxLo, dxHi - dxLo, 2.0, 2.0 / fx, shiftX, 0.0, cxLo, dxLo, filter);
			const auto uy = detail::BuildAxisWeights(cyHi - cyLo, dyHi - dyLo, 2.0, 2.0 / fy, shiftY, 0.0, cyLo, dyLo, filter);
			detail::ReconstructForward(coded, ux, uy, cxLo, cxHi - cxLo, cyLo, cyHi - cyLo, dxLo, dxHi - dxLo, dyLo, dyHi - dyLo, outDelivered);
		}

		// 2026-12-26 RELEASE uniqueness detector: test all supported (filter, siting) pairs and
		// report uniqueMatch=true ONLY when EXACTLY ONE candidate reproduces delivered colour
		// within rounding bound and all others fail. Always keeps 8-bit flagged separately.
		inline UndoUniquenessReport EvaluateUndoCandidatesCpu(
			const PlaneBufferF32& deliveredCb,
			const PlaneBufferF32& deliveredCr,
			const UndoParams& params)
		{
			UndoUniquenessReport rep;
			rep.isEightBit = (params.chain.deliveredBitDepth == 8);
			rep.roundingBoundCodes = (params.roundingCodes > 0.0)
				? params.roundingCodes
				: DerivedRoundingBoundCodes(params.chain.deliveredBitDepth, params.regLambda);
			rep.bestMaxErrorCodes = (std::numeric_limits<double>::infinity)();
			rep.secondBestMaxErrorCodes = (std::numeric_limits<double>::infinity)();

			if (!deliveredCb.IsValid() || !deliveredCr.IsValid() ||
			    deliveredCb.width != deliveredCr.width || deliveredCb.height != deliveredCr.height)
				return rep;

			const int dW = deliveredCb.width;
			const int dH = deliveredCb.height;
			const int lW = (params.lumaWidth > 0) ? params.lumaWidth : dW;
			const int lH = (params.lumaHeight > 0) ? params.lumaHeight : dH;
			const bool combinedRebase = (params.rebaseTargetChromaW > 0 && params.rebaseTargetChromaH > 0);
			const int cW = combinedRebase ? params.rebaseTargetChromaW : ((lW + 1) / 2);
			const int cH = combinedRebase ? params.rebaseTargetChromaH : ((lH + 1) / 2);

			const double aL = (params.activeLumaRect.right > params.activeLumaRect.left) ? static_cast<double>(params.activeLumaRect.left) : 0.0;
			const double aR = (params.activeLumaRect.right > params.activeLumaRect.left) ? static_cast<double>(params.activeLumaRect.right) : static_cast<double>(lW);
			const double aT = (params.activeLumaRect.bottom > params.activeLumaRect.top) ? static_cast<double>(params.activeLumaRect.top) : 0.0;
			const double aB = (params.activeLumaRect.bottom > params.activeLumaRect.top) ? static_cast<double>(params.activeLumaRect.bottom) : static_cast<double>(lH);

			static const SourceGeometry::PlayerChromaFilter kFilters[] = {
				SourceGeometry::PlayerChromaFilter::NearestRepeat,
				SourceGeometry::PlayerChromaFilter::Bilinear,
				SourceGeometry::PlayerChromaFilter::CubicCatmullRom,
				SourceGeometry::PlayerChromaFilter::CubicMitchell,
				SourceGeometry::PlayerChromaFilter::Lanczos
			};
			static const SourceGeometry::ChromaSitingKind kSitings[] = {
				SourceGeometry::ChromaSitingKind::Left,
				SourceGeometry::ChromaSitingKind::Center,
				SourceGeometry::ChromaSitingKind::TopLeft
			};

			const double srcFactorX = static_cast<double>(lW) / static_cast<double>(cW);
			const double srcFactorY = static_cast<double>(lH) / static_cast<double>(cH);
			const double dstFactorX = static_cast<double>(lW) / static_cast<double>(dW);
			const double dstFactorY = static_cast<double>(lH) / static_cast<double>(dH);

			for (size_t fi = 0; fi < sizeof(kFilters) / sizeof(kFilters[0]); ++fi)
			{
				for (size_t si = 0; si < sizeof(kSitings) / sizeof(kSitings[0]); ++si)
				{
					const SourceGeometry::PlayerChromaFilter f = kFilters[fi];
					const SourceGeometry::ChromaSitingKind s = kSitings[si];
					double shiftX = 0.0, shiftY = 0.0;
					detail::CanonicalShiftLumaPx(s, shiftX, shiftY, params.chain.isBt2020Pq);

					int dxLo = 0, dxHi = dW, dyLo = 0, dyHi = dH;
					ChromaSiting::SubsampledActiveSpan(aL, aR, lW, dW, shiftX, dxLo, dxHi);
					ChromaSiting::SubsampledActiveSpan(aT, aB, lH, dH, shiftY, dyLo, dyHi);
					int cxLo = 0, cxHi = cW, cyLo = 0, cyHi = cH;
					ChromaSiting::SubsampledActiveSpan(aL, aR, lW, cW, shiftX, cxLo, cxHi);
					ChromaSiting::SubsampledActiveSpan(aT, aB, lH, cH, shiftY, cyLo, cyHi);

					const int dxW = (std::max)(1, dxHi - dxLo);
					const int dyH = (std::max)(1, dyHi - dyLo);
					const int cxW = (std::max)(1, cxHi - cxLo);
					const int cyH = (std::max)(1, cyHi - cyLo);

					const auto ux = detail::BuildAxisWeights(cxW, dxW, srcFactorX, dstFactorX, shiftX, 0.0, cxLo, dxLo, f);
					const auto uy = detail::BuildAxisWeights(cyH, dyH, srcFactorY, dstFactorY, shiftY, 0.0, cyLo, dyLo, f);
					detail::BandedCholesky1D cholX, cholY;
					if (!cholX.Factorize(ux, cxW, params.regLambda) || !cholY.Factorize(uy, cyH, params.regLambda))
						continue;

					PlaneBufferF32 codedCb, codedCr;
					codedCb.width = cW; codedCb.height = cH; codedCb.stride = cW; codedCb.data.assign(static_cast<size_t>(cW) * cH, 0.0f);
					codedCr.width = cW; codedCr.height = cH; codedCr.stride = cW; codedCr.data.assign(static_cast<size_t>(cW) * cH, 0.0f);
					detail::SolveAxisLeastSquares(deliveredCb, ux, uy, cholX, cholY, cxLo, cxW, cyLo, cyH, dxLo, dxW, dyLo, dyH, codedCb);
					detail::SolveAxisLeastSquares(deliveredCr, ux, uy, cholX, cholY, cxLo, cxW, cyLo, cyH, dxLo, dxW, dyLo, dyH, codedCr);

					PlaneBufferF32 reconCb = detail::ClonePlane(deliveredCb);
					PlaneBufferF32 reconCr = detail::ClonePlane(deliveredCr);
					detail::ReconstructForward(codedCb, ux, uy, cxLo, cxW, cyLo, cyH, dxLo, dxW, dyLo, dyH, reconCb);
					detail::ReconstructForward(codedCr, ux, uy, cxLo, cxW, cyLo, cyH, dxLo, dxW, dyLo, dyH, reconCr);

					UndoCandidateEval ev;
					ev.filter = f;
					ev.siting = s;
					for (int y = dyLo; y < dyHi; ++y)
					{
						for (int x = dxLo; x < dxHi; ++x)
						{
							const double errCb = std::fabs(static_cast<double>(reconCb.At(x, y)) - static_cast<double>(deliveredCb.At(x, y)));
							const double errCr = std::fabs(static_cast<double>(reconCr.At(x, y)) - static_cast<double>(deliveredCr.At(x, y)));
							const double err = (std::max)(errCb, errCr);
							if (err > ev.maxRoundTripErrorCodes) ev.maxRoundTripErrorCodes = err;
							++ev.totalActiveCells;
							if (!VerifyRoundTripCell(deliveredCb.At(x, y), reconCb.At(x, y), rep.roundingBoundCodes) ||
							    !VerifyRoundTripCell(deliveredCr.At(x, y), reconCr.At(x, y), rep.roundingBoundCodes))
								++ev.revertedCells;
						}
					}
					ev.withinRounding = (ev.totalActiveCells > 0 && ev.revertedCells == 0);
					if (ev.withinRounding)
						++rep.matchCount;
					if (ev.maxRoundTripErrorCodes < rep.bestMaxErrorCodes)
					{
						rep.secondBestMaxErrorCodes = rep.bestMaxErrorCodes;
						rep.bestMaxErrorCodes = ev.maxRoundTripErrorCodes;
						rep.bestFilter = f;
						rep.bestSiting = s;
					}
					else if (ev.maxRoundTripErrorCodes < rep.secondBestMaxErrorCodes)
					{
						rep.secondBestMaxErrorCodes = ev.maxRoundTripErrorCodes;
					}
					rep.candidates.push_back(ev);
				}
			}

			rep.uniqueMatch = (rep.matchCount == 1);
			return rep;
		}

		inline UndoResult ApplyUndoCpu(
			const PlaneBufferF32& deliveredCb,
			const PlaneBufferF32& deliveredCr,
			const UndoParams& params)
		{
			UndoResult res;
			res.diag.filterUsed = params.chain.estimatedPlayerFilter;
			res.diag.isEightBit = (params.chain.deliveredBitDepth == 8);
			res.diag.logOnly = params.logOnly || params.chain.logOnly;
			// 2026-12-26 RELEASE siting rule: stated siting wins; else Left (SDR) / TopLeft (BT.2020 PQ).
			// Luma inference (estimatedSiting) may ONLY warn, NEVER switch!
			res.diag.sitingUsed = SourceGeometry::ResolveChromaSiting(params.chain.statedSiting, params.chain.isBt2020Pq);
			res.diag.lumaSitingMismatchWarn =
				(params.chain.estimatedSiting != SourceGeometry::ChromaSitingKind::Unknown &&
				 params.chain.estimatedSiting != res.diag.sitingUsed);

			if (!deliveredCb.IsValid() || !deliveredCr.IsValid() ||
			    deliveredCb.width != deliveredCr.width || deliveredCb.height != deliveredCr.height)
			{
				res.diag.status = UndoStatus::FallbackInvalidInput;
				res.diag.reason = "invalid delivered Cb/Cr plane buffers";
				return res;
			}

			// Default safe copies (zero range clamping: BTB/WTW pass intact).
			res.cb = detail::ClonePlane(deliveredCb);
			res.cr = detail::ClonePlane(deliveredCr);
			res.revertedMask.assign(static_cast<size_t>(deliveredCb.width) * static_cast<size_t>(deliveredCb.height), 0u);

			if (!params.enabled)
			{
				res.diag.status = UndoStatus::FallbackDisabled;
				res.diag.reason = "player upsample undo disabled";
				return res;
			}
			if (params.chain.isDolbyVisionTunnel)
			{
				res.diag.status = UndoStatus::FallbackDolbyVisionTunnel;
				res.diag.reason = "Dolby Vision tunnel: work on delivered grid";
				return res;
			}
			if (params.hasPostEnlargeToneCurve)
			{
				res.diag.status = UndoStatus::FallbackToneCurve;
				res.diag.reason = "post-enlarge tone curve detected: work on delivered grid";
				return res;
			}
			if (params.hasRgbClipping)
			{
				res.diag.status = UndoStatus::FallbackRgbClipped;
				res.diag.reason = "RGB clipping detected: work on delivered grid";
				return res;
			}
			if (params.chain.gridState != SourceGeometry::ChromaGridState::PlayerEnlarged)
			{
				res.diag.status = UndoStatus::PassThroughNative;
				res.diag.reason = "native or unconfirmed chroma grid: pass-through";
				return res;
			}
			if (params.chain.estimatedPlayerFilter == SourceGeometry::PlayerChromaFilter::Unknown)
			{
				res.diag.status = UndoStatus::FallbackUnknownFilter;
				res.diag.reason = "unknown player chroma filter: work on delivered grid";
				return res;
			}

			const int dW = deliveredCb.width;
			const int dH = deliveredCb.height;
			const int lW = (params.lumaWidth > 0) ? params.lumaWidth : dW;
			const int lH = (params.lumaHeight > 0) ? params.lumaHeight : dH;

			const bool combinedRebase = (params.rebaseTargetChromaW > 0 && params.rebaseTargetChromaH > 0);
			const int cW = combinedRebase ? params.rebaseTargetChromaW : ((lW + 1) / 2);
			const int cH = combinedRebase ? params.rebaseTargetChromaH : ((lH + 1) / 2);

			double shiftX = 0.0, shiftY = 0.0;
			detail::CanonicalShiftLumaPx(res.diag.sitingUsed, shiftX, shiftY, params.chain.isBt2020Pq);

			const double aL = (params.activeLumaRect.right > params.activeLumaRect.left) ? static_cast<double>(params.activeLumaRect.left) : 0.0;
			const double aR = (params.activeLumaRect.right > params.activeLumaRect.left) ? static_cast<double>(params.activeLumaRect.right) : static_cast<double>(lW);
			const double aT = (params.activeLumaRect.bottom > params.activeLumaRect.top) ? static_cast<double>(params.activeLumaRect.top) : 0.0;
			const double aB = (params.activeLumaRect.bottom > params.activeLumaRect.top) ? static_cast<double>(params.activeLumaRect.bottom) : static_cast<double>(lH);

			int dxLo = 0, dxHi = dW, dyLo = 0, dyHi = dH;
			ChromaSiting::SubsampledActiveSpan(aL, aR, lW, dW, shiftX, dxLo, dxHi);
			ChromaSiting::SubsampledActiveSpan(aT, aB, lH, dH, shiftY, dyLo, dyHi);
			int cxLo = 0, cxHi = cW, cyLo = 0, cyHi = cH;
			ChromaSiting::SubsampledActiveSpan(aL, aR, lW, cW, shiftX, cxLo, cxHi);
			ChromaSiting::SubsampledActiveSpan(aT, aB, lH, cH, shiftY, cyLo, cyHi);

			const int dxW = (std::max)(1, dxHi - dxLo);
			const int dyH = (std::max)(1, dyHi - dyLo);
			const int cxW = (std::max)(1, cxHi - cxLo);
			const int cyH = (std::max)(1, cyHi - cyLo);

			const double srcFactorX = static_cast<double>(lW) / static_cast<double>(cW);
			const double srcFactorY = static_cast<double>(lH) / static_cast<double>(cH);
			const double dstFactorX = static_cast<double>(lW) / static_cast<double>(dW);
			const double dstFactorY = static_cast<double>(lH) / static_cast<double>(dH);

			const auto ux = detail::BuildAxisWeights(cxW, dxW, srcFactorX, dstFactorX, shiftX, 0.0, cxLo, dxLo, params.chain.estimatedPlayerFilter);
			const auto uy = detail::BuildAxisWeights(cyH, dyH, srcFactorY, dstFactorY, shiftY, 0.0, cyLo, dyLo, params.chain.estimatedPlayerFilter);

			const bool isSamplePick = (params.chain.estimatedPlayerFilter == SourceGeometry::PlayerChromaFilter::NearestRepeat);
			res.diag.usedSamplePick = isSamplePick;
			res.diag.usedLeastSquares = !isSamplePick;
			res.diag.usedCombinedRebase = combinedRebase;
			res.diag.resampleCount = res.diag.logOnly ? 0 : 1;

			detail::BandedCholesky1D cholX, cholY;
			if (!cholX.Factorize(ux, cxW, params.regLambda) || !cholY.Factorize(uy, cyH, params.regLambda))
			{
				res.diag.status = UndoStatus::FallbackInvalidInput;
				res.diag.reason = "banded Cholesky factorization failed";
				return res;
			}

			PlaneBufferF32 codedCb, codedCr;
			codedCb.width = cW; codedCb.height = cH; codedCb.stride = cW; codedCb.data.assign(static_cast<size_t>(cW) * cH, 0.0f);
			codedCr.width = cW; codedCr.height = cH; codedCr.stride = cW; codedCr.data.assign(static_cast<size_t>(cW) * cH, 0.0f);

			detail::SolveAxisLeastSquares(deliveredCb, ux, uy, cholX, cholY, cxLo, cxW, cyLo, cyH, dxLo, dxW, dyLo, dyH, codedCb);
			detail::SolveAxisLeastSquares(deliveredCr, ux, uy, cholX, cholY, cxLo, cxW, cyLo, cyH, dxLo, dxW, dyLo, dyH, codedCr);

			// CR-3d round-trip truth check: |U(D(c)) - c| <= roundingCodes.
			PlaneBufferF32 reconCb = detail::ClonePlane(deliveredCb);
			PlaneBufferF32 reconCr = detail::ClonePlane(deliveredCr);
			detail::ReconstructForward(codedCb, ux, uy, cxLo, cxW, cyLo, cyH, dxLo, dxW, dyLo, dyH, reconCb);
			detail::ReconstructForward(codedCr, ux, uy, cxLo, cxW, cyLo, cyH, dxLo, dxW, dyLo, dyH, reconCr);

			const double bound = (params.roundingCodes > 0.0)
				? params.roundingCodes
				: DerivedRoundingBoundCodes(params.chain.deliveredBitDepth, params.regLambda);

			uint64_t totalActive = 0, verified = 0, reverted = 0;
			double maxErr = 0.0;
			for (int y = dyLo; y < dyHi; ++y)
			{
				for (int x = dxLo; x < dxHi; ++x)
				{
					const double errCb = std::fabs(static_cast<double>(reconCb.At(x, y)) - static_cast<double>(deliveredCb.At(x, y)));
					const double errCr = std::fabs(static_cast<double>(reconCr.At(x, y)) - static_cast<double>(deliveredCr.At(x, y)));
					const double err = (std::max)(errCb, errCr);
					if (err > maxErr) maxErr = err;
					++totalActive;
					const size_t maskIdx = static_cast<size_t>(y) * static_cast<size_t>(dW) + static_cast<size_t>(x);
					if (VerifyRoundTripCell(deliveredCb.At(x, y), reconCb.At(x, y), bound) &&
					    VerifyRoundTripCell(deliveredCr.At(x, y), reconCr.At(x, y), bound))
					{
						res.revertedMask[maskIdx] = 0u;
						++verified;
					}
					else
					{
						res.revertedMask[maskIdx] = 1u;
						++reverted;
					}
				}
			}

			res.diag.totalActiveCells = totalActive;
			res.diag.verifiedCells = verified;
			res.diag.revertedCells = reverted;
			res.diag.maxRoundTripErrorCodes = maxErr;

			// 2026-12-26 RELEASE: in log-only mode, record figures and keep delivered planes untouched!
			if (res.diag.logOnly)
			{
				res.diag.status = UndoStatus::LogOnlyObserved;
				res.diag.reason = res.diag.isEightBit
					? "log-only (8-bit separate: soft-colour undo risk)"
					: "log-only (awaiting approval before activation)";
				return res;
			}

			// CR-3d: keep delivered colour on any cell failing the round-trip truth check.
			if (reverted > 0)
			{
				for (int y = dyLo; y < dyHi; ++y)
				{
                                        const double lumaY = (static_cast<double>(y) + 0.5) * dstFactorY - 0.5;
                                        const double uyPos = (lumaY + 0.5 - shiftY) / srcFactorY - 0.5 - static_cast<double>(cyLo);
                                        const int cy = (std::max)(cyLo, (std::min)(cyHi - 1, cyLo + static_cast<int>(std::floor(uyPos + 0.5))));
					for (int x = dxLo; x < dxHi; ++x)
					{
						const size_t maskIdx = static_cast<size_t>(y) * static_cast<size_t>(dW) + static_cast<size_t>(x);
						if (res.revertedMask[maskIdx] != 0u)
						{
                                                        const double lumaX = (static_cast<double>(x) + 0.5) * dstFactorX - 0.5;
                                                        const double uxPos = (lumaX + 0.5 - shiftX) / srcFactorX - 0.5 - static_cast<double>(cxLo);
                                                        const int cx = (std::max)(cxLo, (std::min)(cxHi - 1, cxLo + static_cast<int>(std::floor(uxPos + 0.5))));
							codedCb.At(cx, cy) = deliveredCb.At(x, y);
							codedCr.At(cx, cy) = deliveredCr.At(x, y);
						}
					}
				}
			}

			res.cb = codedCb;
			res.cr = codedCr;
			res.diag.status = UndoStatus::Ok;
			res.diag.reason = combinedRebase ? "ok (combined single-resample with SourceRebase)" : "ok";
			return res;
		}
	} // namespace Chroma
} // namespace Vpv
