// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// P-TD "grain visibility measurement" (owner 12-05 rule; ptd-spec.md, shared by C7 and E4).
// Proves that an allowed, bounded grain deviation is invisible at viewing distance:
//   1. Display mapping: 10-bit limited-range luma codes of a neutral (D65) grey picture to absolute XYZ,
//      for SDR (BT.1886, 100 cd/m2 white, 0 black) and PQ HDR (SMPTE ST 2084, 1000 cd/m2 display peak).
//   2. Viewing distance (owner O1, 12-05): 1.5 picture heights for 2160 lines, 3 picture heights for 1080 lines.
//      Angular resolution ppd = lines / (2 * atan(1 / (2 * H)) in degrees) (ITU-R BT.2246 geometry).
//   3. Eye pooling: each linear-light plane is blurred by a Gaussian whose sigma is the eye's acuity limit at that
//      ppd: one 60 cycles-per-degree cycle spans ppd / 60 px, used as sigma (documented formula, no literal pick).
//   4. dE ITP (ITU-R BT.2124) per pixel between the pooled planes with the PRODUCTION helper
//      Calibration::DeltaEItp (calibration/HdrVerify.h; linked, never copied). Bar: the 99th percentile < 1 JND.
// Test support only: CPU maths on downloaded planes.

#include <VP-V/modules/output/calibration_lut/calibration/HdrVerify.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <string>
#include <vector>

namespace VpvTestSupport
{
	namespace GrainVisibility
	{
		constexpr double kPi = 3.14159265358979323846;
		// ITU-R BT.2124: dE ITP is scaled so that 1.0 is one just noticeable difference (precedent: DvFidelityTier1Tests).
		constexpr double kOneJndDeltaEItp = 1.0;
		// Owner O1 (12-05): the two design viewing distances, in picture heights.
		constexpr double kUhdLines = 2160.0;
		constexpr double kUhdHeights = 1.5;
		constexpr double kHdLines = 1080.0;
		constexpr double kHdHeights = 3.0;
		// The eye's resolution limit: 60 cycles per degree (1 arc-minute per half cycle).
		constexpr double kAcuityCyclesPerDegree = 60.0;

		enum class Transfer
		{
			SdrBt1886_100,
			PqHdr1000
		};

		inline const char* TransferName(Transfer t)
		{
			return t == Transfer::SdrBt1886_100 ? "SDR BT.1886 100 nits" : "PQ HDR 1000 nits";
		}

		// 10-bit limited range (64..940) luma code to absolute luminance (cd/m2) of a neutral grey.
		inline double CodeToNits(double code10, Transfer t)
		{
			const double e = (std::max)(0.0, (std::min)(1.0, (code10 - 64.0) / 876.0));
			if (t == Transfer::SdrBt1886_100)
				return 100.0 * std::pow(e, 2.4); // BT.1886 with Lw = 100, Lb = 0
			// SMPTE ST 2084 EOTF constants (exact rationals of the standard).
			const double m1 = 2610.0 / 16384.0;
			const double m2 = 2523.0 / 4096.0 * 128.0;
			const double c1 = 3424.0 / 4096.0;
			const double c2 = 2413.0 / 4096.0 * 32.0;
			const double c3 = 2392.0 / 4096.0 * 32.0;
			const double ep = std::pow(e, 1.0 / m2);
			const double num = (std::max)(ep - c1, 0.0);
			const double den = c2 - c3 * ep;
			const double nits = 10000.0 * std::pow(num / den, 1.0 / m1);
			return (std::min)(nits, 1000.0); // 1000 cd/m2 display peak
		}

		// Neutral D65 grey of luminance Y (cd/m2) in absolute XYZ.
		inline Calibration::Vec3 GreyXyz(double nits)
		{
			const double x = 0.3127;
			const double y = 0.3290;
			return Calibration::Vec3{ nits * x / y, nits, nits * (1.0 - x - y) / y };
		}

		// ppd = lines / (2 * atan(1 / (2 * H)) in degrees).
		inline double PixelsPerDegree(double lines, double heights)
		{
			const double fieldDeg = 2.0 * std::atan(1.0 / (2.0 * heights)) * 180.0 / kPi;
			return lines / fieldDeg;
		}

		// The pooling Gaussian's sigma in px: one 60-cpd cycle = ppd / 60 px.
		inline double AcuitySigmaPx(double ppd)
		{
			return ppd / kAcuityCyclesPerDegree;
		}

		// Separable Gaussian (radius ceil(4 sigma), clamped edges), on a row-major w x h plane.
		inline std::vector<double> GaussianPool(const std::vector<double>& p, int w, int h, double sigma)
		{
			const int r = (std::max)(1, static_cast<int>(std::ceil(4.0 * sigma)));
			std::vector<double> k(static_cast<size_t>(2 * r + 1));
			double sum = 0.0;
			for (int i = -r; i <= r; ++i)
			{
				k[static_cast<size_t>(i + r)] = std::exp(-0.5 * i * i / (sigma * sigma));
				sum += k[static_cast<size_t>(i + r)];
			}
			for (double& v : k)
				v /= sum;
			std::vector<double> t(p.size(), 0.0);
			std::vector<double> o(p.size(), 0.0);
			for (int y = 0; y < h; ++y)
			{
				for (int x = 0; x < w; ++x)
				{
					double acc = 0.0;
					for (int i = -r; i <= r; ++i)
					{
						const int xx = (std::max)(0, (std::min)(w - 1, x + i));
						acc += k[static_cast<size_t>(i + r)] * p[static_cast<size_t>(y) * w + xx];
					}
					t[static_cast<size_t>(y) * w + x] = acc;
				}
			}
			for (int y = 0; y < h; ++y)
			{
				for (int x = 0; x < w; ++x)
				{
					double acc = 0.0;
					for (int i = -r; i <= r; ++i)
					{
						const int yy = (std::max)(0, (std::min)(h - 1, y + i));
						acc += k[static_cast<size_t>(i + r)] * t[static_cast<size_t>(yy) * w + x];
					}
					o[static_cast<size_t>(y) * w + x] = acc;
				}
			}
			return o;
		}

		struct VisibilityResult
		{
			double ppd = 0.0;
			double sigmaPx = 0.0;
			double p99 = 0.0;
			double maxDe = 0.0;
			size_t samples = 0;
		};

		// The 99th-percentile pooled dE ITP between two 10-bit code planes (w x h, row-major), over the pixels at least
		// one pooling radius from the plane edge (no clamp-edge bias in the percentile).
		inline VisibilityResult PooledDeltaE(const std::vector<double>& codesA, const std::vector<double>& codesB,
		                                     int w, int h, Transfer t, double lines, double heights)
		{
			VisibilityResult res;
			res.ppd = PixelsPerDegree(lines, heights);
			res.sigmaPx = AcuitySigmaPx(res.ppd);
			std::vector<double> la(codesA.size()), lb(codesB.size());
			for (size_t i = 0; i < la.size(); ++i)
				la[i] = CodeToNits(codesA[i], t);
			for (size_t i = 0; i < lb.size(); ++i)
				lb[i] = CodeToNits(codesB[i], t);
			const std::vector<double> pa = GaussianPool(la, w, h, res.sigmaPx);
			const std::vector<double> pb = GaussianPool(lb, w, h, res.sigmaPx);
			const int margin = (std::max)(1, static_cast<int>(std::ceil(4.0 * res.sigmaPx)));
			std::vector<double> de;
			for (int y = margin; y < h - margin; ++y)
			{
				for (int x = margin; x < w - margin; ++x)
				{
					const size_t i = static_cast<size_t>(y) * w + x;
					const double d = Calibration::DeltaEItp(GreyXyz(pa[i]), GreyXyz(pb[i]));
					de.push_back(d);
					res.maxDe = (std::max)(res.maxDe, d);
				}
			}
			res.samples = de.size();
			if (de.empty())
				return res;
			const size_t k = static_cast<size_t>(std::floor(0.99 * static_cast<double>(de.size() - 1)));
			std::nth_element(de.begin(), de.begin() + static_cast<std::ptrdiff_t>(k), de.end());
			res.p99 = de[k];
			return res;
		}

		// One (frame, distance) measurement under BOTH transfers.
		struct DualTransferResult
		{
			VisibilityResult sdr;
			VisibilityResult pq;
		};

		inline DualTransferResult PooledDeltaEBoth(const std::vector<double>& codesA, const std::vector<double>& codesB,
		                                           int w, int h, double lines, double heights)
		{
			DualTransferResult r;
			r.sdr = PooledDeltaE(codesA, codesB, w, h, Transfer::SdrBt1886_100, lines, heights);
			r.pq = PooledDeltaE(codesA, codesB, w, h, Transfer::PqHdr1000, lines, heights);
			return r;
		}

		// Train review R3 s9 (2026-12-05): the SDR 1.5x control sits at the 1 JND margin, so the SDR leg may not
		// discriminate. A pass then rests on the PQ leg, which is allowed ONLY with all three asserts:
		//   1. PQ discriminates: the 1.5x control's p99 >= 1 JND under PQ at BOTH distances (every frame).
		//   2. Dominance: per frame and distance, SDR p99 <= PQ p99 for the output and for every control
		//      (PQ 1000 nits is the more sensitive mapping, so the PQ leg stands for SDR).
		//   3. SDR's own bound: SDR p99 of the output (and of the owner +10 % bound image, where built) < 1 JND.
		// The SDR 1.5x control is informational only (logged, never required to reach 1 JND).
		// Each *Failure() returns an empty string when its assert holds, else the failure text (fail closed:
		// a distance with no measurement fails assert 1).
		class SdrPqVisibilityGate
		{
		public:
			// Distance index: 0 = 4K @ 1.5 H, 1 = HD @ 3 H. bound may be null where the test builds no +10 % image.
			void Add(int distance, const std::string& where, const DualTransferResult& out, const DualTransferResult& loud,
			         const DualTransferResult* bound)
			{
				const size_t d = static_cast<size_t>(distance);
				++count_[d];
				minPqLoud_[d] = (std::min)(minPqLoud_[d], loud.pq.p99);
				minSdrLoud_[d] = (std::min)(minSdrLoud_[d], loud.sdr.p99);
				CheckDominance(where + " output", out);
				CheckDominance(where + " 1.5x grain control", loud);
				CheckSdrBound(where + " output", out.sdr.p99);
				if (bound != nullptr)
				{
					CheckDominance(where + " +10% bound control", *bound);
					CheckSdrBound(where + " +10% bound control", bound->sdr.p99);
				}
			}

			// Assert 1.
			std::string DiscriminationFailure(const std::string& test) const
			{
				for (size_t d = 0; d < 2; ++d)
				{
					if (count_[d] > 0 && minPqLoud_[d] >= kOneJndDeltaEItp)
						continue;
					char t[256];
					snprintf(t, sizeof(t), " visibility measurement is NON-DISCRIMINATING, no pass claimed: PQ 1.5x grain control "
						"min p99 %.4f < 1 JND at %s (%d frames)", minPqLoud_[d], DistanceName(d), count_[d]);
					return test + t;
				}
				return std::string();
			}

			// Assert 2.
			std::string DominanceFailure(const std::string& test) const
			{
				return dominanceText_.empty() ? std::string() : test + ": SDR dE above PQ dE (PQ leg cannot stand for SDR): " + dominanceText_;
			}

			// Assert 3.
			std::string SdrBoundFailure(const std::string& test) const
			{
				return sdrText_.empty() ? std::string() : test + ": SDR leg visible (p99 >= 1 JND): " + sdrText_;
			}

			// Informational SDR control line (always produced, for the log).
			std::string SdrControlInfo(const std::string& test) const
			{
				char t[256];
				const bool disc = minSdrLoud_[0] >= kOneJndDeltaEItp && minSdrLoud_[1] >= kOneJndDeltaEItp;
				snprintf(t, sizeof(t), ": SDR 1.5x grain control min p99 4K@1.5H %.4f, HD@3H %.4f%s", minSdrLoud_[0], minSdrLoud_[1],
					disc ? " (SDR leg discriminating)" : " - SDR leg non-discriminating (informational)");
				return test + t;
			}

		private:
			static const char* DistanceName(size_t d)
			{
				return d == 0 ? "4K@1.5H" : "HD@3H";
			}

			void CheckDominance(const std::string& what, const DualTransferResult& r)
			{
				if (r.sdr.p99 <= r.pq.p99 || !dominanceText_.empty())
					return;
				char t[160];
				snprintf(t, sizeof(t), ": SDR p99 %.4f > PQ p99 %.4f", r.sdr.p99, r.pq.p99);
				dominanceText_ = what + t;
			}

			void CheckSdrBound(const std::string& what, double sdrP99)
			{
				if (sdrP99 < kOneJndDeltaEItp || !sdrText_.empty())
					return;
				char t[96];
				snprintf(t, sizeof(t), ": SDR p99 %.4f", sdrP99);
				sdrText_ = what + t;
			}

			int count_[2] = { 0, 0 };
			double minPqLoud_[2] = { std::numeric_limits<double>::infinity(), std::numeric_limits<double>::infinity() };
			double minSdrLoud_[2] = { std::numeric_limits<double>::infinity(), std::numeric_limits<double>::infinity() };
			std::string dominanceText_;
			std::string sdrText_;
		};
	}
}
