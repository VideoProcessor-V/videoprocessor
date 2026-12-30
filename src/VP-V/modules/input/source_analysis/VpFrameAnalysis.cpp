// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include <pch.h>
#include "VpFrameAnalysis.h"
#include "SourceFrameTap.h"
#include <VP-V/modules/input/capture/VpvTwoPlaneEncoding.h>
#include <VP-V/modules/input/signal/DvTunnelTapLaw.h>
#include <VP-V/modules/input/source_analysis/AnalysisAxis10.h>
#include <VP-V/modules/input/source_analysis/lane/LaneCpuProducts.h>
#include <VP-V/modules/input/source_analysis/lane/P1EngineHalf.h>
#include <VP-V/modules/input/source_analysis/lane/shared/SourceStats.h>
#include <VP-V/core/RobustStats.h>
#include <VP-V/core/ComputeOnce.h>
#include <DebugLog.h>

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <map>
#include <new>
#include <set>
#if defined(_M_X64) || defined(__SSE2__)
#include <immintrin.h>
#endif

namespace VpFrameAnalysis
{
	namespace
	{
		uint16_t Percentile(const std::array<uint32_t, FrameAnalysis::kHistogramBins>& histogram, uint64_t samples,
			double q)
		{
			// The smallest code whose cumulative count reaches q of the samples (at least one): the shared law of
			// U6 (VpUnit::SourceStats::FirstBinReaching).
			const double target = (std::max)(1.0, q * static_cast<double>(samples));
			const int code = VpUnit::SourceStats::FirstBinReaching<double>(histogram.data(), FrameAnalysis::kHistogramBins, target);
			if (code >= 0)
				return static_cast<uint16_t>(code);
			return static_cast<uint16_t>(FrameAnalysis::kHistogramBins - 1);
		}

		constexpr uint32_t kQ6PerCode = 1u << Vpv::AnalysisDomain::kAxisFractionBits;    // 64
		constexpr uint32_t kQ6Values = FrameAnalysis::kHistogramBins * kQ6PerCode;       // 65536: every 16-bit value

		// A whole-code map (0..1023 -> 0..1023) carried onto the Q6 axis: value c x 64 + f maps to
		// map(c) x 64 + (map(c + 1) - map(c)) x f, i.e. linear between the whole codes and exact at each of them
		// (f = 0 gives map(c) x 64, the ten-bit result). Integer, no narrowing: the fraction f is carried.
		template <class Map>
		void BuildQ6Map(std::vector<uint16_t>& out, Map map)
		{
			out.assign(kQ6Values, 0);
			const int top = static_cast<int>(FrameAnalysis::kHistogramBins) - 1;
			for (int code = 0; code <= top; ++code)
			{
				const int lo = static_cast<int>(map(code));
				const int hi = static_cast<int>(map(code < top ? code + 1 : code));
				for (int f = 0; f < static_cast<int>(kQ6PerCode); ++f)
				{
					const int v = lo * static_cast<int>(kQ6PerCode) + (hi - lo) * f;
					out[static_cast<size_t>(code) * kQ6PerCode + static_cast<size_t>(f)] =
						static_cast<uint16_t>((std::max)(0, (std::min)(static_cast<int>(kQ6Values) - 1, v)));
				}
			}
		}
	}

	// 15c C6: the range question (CodesFullRange), the studio map, the need for a plane and the plane's decode are the
	// decode owner's (AnalysisLumaDomain.h, Vpv::AnalysisDomain); this producer only pools the planes and reads them.

	namespace
	{
		// Recycled planes (audit M1): a plane nobody else holds any more is reused, so a frame's
		// decode neither allocates nor zero-fills 2 bytes per pixel. Bounded; emptied when the store
		// is switched off (ReleasePlanePool).
		constexpr size_t kPlanePoolSize = 12;
		std::mutex& PoolMutex() { static std::mutex mutex; return mutex; }
		std::vector<std::shared_ptr<AnalysisLumaPlane>>& Pool()
		{
			static std::vector<std::shared_ptr<AnalysisLumaPlane>> pool;
			return pool;
		}

		std::shared_ptr<AnalysisLumaPlane> AcquirePlane()
		{
			std::lock_guard<std::mutex> lock(PoolMutex());
			for (const auto& plane : Pool())
				if (plane.use_count() == 1)
				{
					// Only the pool holds it: every reader has let go (their reads happen before
					// their release of the last reference).
					std::atomic_thread_fence(std::memory_order_acquire);
					plane->Recycle();
					return plane;
				}
			auto plane = std::make_shared<AnalysisLumaPlane>();
			if (Pool().size() < kPlanePoolSize)
				Pool().push_back(plane);
			return plane;
		}

		// W21 FIN (rule 1): the frame's one 12-bit decode, kept for the frame's other reader (the source-resolution look-ahead walk
		// reads a queued frame some frames after its arrival). Keyed by sequence AND the frame's bytes and layout, so a recycled buffer
		// or a restarted sequence is never mistaken for the frame. Half the plane pool at most, so it cannot pin every pooled plane; a
		// reader that misses reads its own samples (counted).
		constexpr size_t kSharedViewDepth = kPlanePoolSize / 2;
		struct SharedView12
		{
			uint64_t seq = 0;
			const uint8_t* data = nullptr;
			size_t rowBytes = 0;
			int width = 0, height = 0, alignment = 0;
			VideoFrameEncoding encoding{};
			bool mapsToLimited = false;
			VpSkeleton::SourceFrameView view;
		};
		std::mutex& SharedViewMutex() { static std::mutex mutex; return mutex; }
		std::condition_variable& SharedViewCv() { static std::condition_variable cv; return cv; }
		std::set<std::pair<const void*, uint64_t>>& SharedViewInFlight()
		{
			static std::set<std::pair<const void*, uint64_t>> inFlight;
			return inFlight;
		}
		// One bounded set PER HOST (the renderer key of Host::Owner; nullptr = the unowned set tests and ownerless callers use), so two
		// hosts with interleaved sequences never clear or read each other's views. Guarded by SharedViewMutex.
		std::map<const void*, std::vector<SharedView12>>& SharedViewsByHost()
		{
			static std::map<const void*, std::vector<SharedView12>> views;
			return views;
		}
		bool SameFrame(const SharedView12& e, uint64_t seq, const VpvAnalysisLumaSource& s)
		{
			return e.seq == seq && e.data == s.data && e.rowBytes == s.rowBytes && e.width == s.width && e.height == s.height &&
				e.alignment == s.rgbBitAlignment && e.encoding == s.encoding && e.mapsToLimited == s.MapsToLimitedDomain();
		}
	}

	void ReleasePlanePool(const void* host)
	{
		bool clearGlobalPool = (host == nullptr);
		{
			std::lock_guard<std::mutex> lock(SharedViewMutex());
			if (host)
			{
				SharedViewsByHost().erase(host);   // this host's kept 12-bit views hold pooled planes; another host's stay
				clearGlobalPool = SharedViewsByHost().empty();
			}
			else
				SharedViewsByHost().clear();
		}
		// S2 PROD-H1: only clear global Pool() when releasing all hosts or when no live host remains.
		if (clearGlobalPool)
		{
			std::lock_guard<std::mutex> lock(PoolMutex());
			Pool().clear();
		}
	}

	size_t PlanePoolSize()
	{
		std::lock_guard<std::mutex> lock(PoolMutex());
		return Pool().size();
	}

	void AttachSharedLuma(VpvAnalysisLumaSource& source)
	{
		if (!source.sharedLuma && Vpv::AnalysisDomain::NeedsLumaPlane(source))
			source.sharedLuma = AcquirePlane();
	}

	const uint16_t* LumaRowReader::RowQ6(int y, int x0, int count)
	{
		if (count <= 0 || x0 < 0 || y < 0 || y >= m_source.height || count > m_source.width - x0)
			return nullptr;
		if (const uint16_t* plane = m_source.LumaPlaneRow(y))
		{
			// The lanes are on the 16-bit lane scale = Q6. P010 / P210 are ten-bit containers: their low six bits are padding
			// (zero by the format; gate cb-chk r1 SHOULD 1), so they are masked off and never read as a fraction. Only the
			// decoded DV plane (12-bit codes, code12 << 4) and true 16-bit kP016 (bitShift 0, colorDepth 16) carry real fraction bits.
			const bool true16BitPlane = m_source.format == AnalysisLumaFormat::P010 &&
				m_source.encoding == Vpv::FileEncoding::kP016;
			const bool tenBitLanes = m_source.format != AnalysisLumaFormat::DecodedDolbyVision422 && !true16BitPlane;
			const uint16_t laneMask = tenBitLanes ? static_cast<uint16_t>(0xFFC0u) : static_cast<uint16_t>(0xFFFFu);
			// A limited plane that needs no decode (NeedsLumaPlane false) with real fraction bits is read in place.
			const bool needsDecode = Vpv::AnalysisDomain::NeedsLumaPlane(m_source);
			if (!needsDecode && !tenBitLanes)
				return plane + x0;
			m_buffer.resize(static_cast<size_t>(count));
			if (!needsDecode)
			{
				for (int i = 0; i < count; ++i)
					m_buffer[static_cast<size_t>(i)] = static_cast<uint16_t>(plane[x0 + i] & laneMask);
				return m_buffer.data();
			}
			// Full range: true 16-bit kP016 maps all 65536 Q6 values smoothly onto limited-domain Q6 [64*64..940*64];
			// 10/12-bit plane formats carry Sample()'s PlaneLuma remap onto the Q6 axis.
			if (m_planeQ6.empty())
			{
				if (true16BitPlane && m_source.MapsToLimitedDomain())
				{
					m_planeQ6.resize(kQ6Values);
					const int64_t blackQ6 = static_cast<int64_t>(FrameAnalysis::kStudioBlack) * static_cast<int64_t>(kQ6PerCode);
					const int64_t spanQ6 = static_cast<int64_t>(FrameAnalysis::kStudioWhite - FrameAnalysis::kStudioBlack) *
						static_cast<int64_t>(kQ6PerCode);
					const int64_t max16 = static_cast<int64_t>(kQ6Values - 1u);
					for (uint32_t c16 = 0; c16 < kQ6Values; ++c16)
					{
						const int64_t mapped = blackQ6 + Vpv::AnalysisDomain::RoundDivide(static_cast<int64_t>(c16) * spanQ6, max16);
						m_planeQ6[c16] = static_cast<uint16_t>((std::max)(int64_t(0), (std::min)(max16, mapped)));
					}
				}
				else
				{
					BuildQ6Map(m_planeQ6, [this](int code) { return m_source.PlaneLuma(static_cast<uint16_t>(code)); });
				}
			}
			for (int i = 0; i < count; ++i)
				m_buffer[static_cast<size_t>(i)] = m_planeQ6[plane[x0 + i] & laneMask];
			return m_buffer.data();
		}
		// The ten-bit sources (Sample().luma): the shared plane, the row decoder, else the per-pixel sampler. Carried as
		// code x 64, the exact Q6 of a whole axis code (AnalysisAxis10.h: Q6 = code << 6 for a 10-bit code).
		m_buffer.resize(static_cast<size_t>(count));
		const uint16_t* codes = m_source.SharedLumaRow(y);
		if (codes)
			codes += x0;
		else
		{
			if (!m_source.SampleLumaRow(x0, y, count, m_buffer.data()))
				for (int i = 0; i < count; ++i)
				{
					AnalysisLumaSample sample;
					if (!m_source.Sample(x0 + i, y, sample))
						return nullptr;
					m_buffer[static_cast<size_t>(i)] = sample.luma;
				}
			codes = m_buffer.data();
		}
		for (int i = 0; i < count; ++i)
			m_buffer[static_cast<size_t>(i)] = static_cast<uint16_t>((codes[i] & Vpv::AnalysisDomain::kAxisMax)
				<< Vpv::AnalysisDomain::kAxisFractionBits);
		return m_buffer.data();
	}

	Reducer::Reducer(const FrameAnalysis::Rect& picture, const std::array<uint16_t, 1024>& studio, bool smoothFullToLimited16)
		: m_picture(picture)
	{
		bool identityStudio = true;
		for (size_t code = 0; code < studio.size(); ++code)
		{
			if (studio[code] != static_cast<uint16_t>(code))
			{
				identityStudio = false;
				break;
			}
		}
		if (identityStudio)
		{
			m_studioQ6.resize(kQ6Values);
			for (uint32_t q6 = 0; q6 < kQ6Values; ++q6)
				m_studioQ6[q6] = static_cast<uint16_t>(q6);
		}
		else if (smoothFullToLimited16)
		{
			m_studioQ6.resize(kQ6Values);
			const int64_t blackQ6 = static_cast<int64_t>(FrameAnalysis::kStudioBlack) * static_cast<int64_t>(kQ6PerCode);
			const int64_t spanQ6 = static_cast<int64_t>(FrameAnalysis::kStudioWhite - FrameAnalysis::kStudioBlack) *
				static_cast<int64_t>(kQ6PerCode);
			const int64_t max16 = static_cast<int64_t>(kQ6Values - 1u);
			for (uint32_t c16 = 0; c16 < kQ6Values; ++c16)
			{
				const int64_t mapped = blackQ6 + Vpv::AnalysisDomain::RoundDivide(static_cast<int64_t>(c16) * spanQ6, max16);
				m_studioQ6[c16] = static_cast<uint16_t>((std::max)(int64_t(0), (std::min)(max16, mapped)));
			}
		}
		else
		{
			BuildQ6Map(m_studioQ6, [&studio](int code) { return studio[static_cast<size_t>(code)]; });
		}
		m_q6Histogram.assign(kQ6Values, 0u);
	}

	void Reducer::AddRowQ6(int y, const uint16_t* q6)
	{
		if (!q6 || y < m_picture.top || y >= m_picture.bottom || m_picture.Empty())
			return;
		const int width = m_picture.Width();
		for (int i = 0; i < width; ++i)
		{
			const uint32_t v = m_studioQ6[q6[i]];
			++m_q6Histogram[v];
			m_sumQ6 += v;
			// S2 PROD-M1: track exact Q6 min/max for 12-bit DecodedDolbyVision422 so minQ6 <= meanQ6 <= maxQ6 always holds.
			if (v < m_minQ6) m_minQ6 = v;
			if (v > m_maxQ6) m_maxQ6 = v;
		}
		m_samples += static_cast<uint64_t>(width);
	}

	void Reducer::AddRowWide(int y, const uint16_t* codes, const VpSkeleton::SourceFrameView& lane)
	{
		if (!codes || y < m_picture.top || y >= m_picture.bottom || m_picture.Empty())
			return;
		m_wide = true;
		const int width = m_picture.Width();
		for (int i = 0; i < width; ++i)
		{
			const uint32_t q6 = lane.MsbAlign(codes[i]);   // the one MSB-align law: the lane value is the Q6 axis value
			++m_q6Histogram[q6];
			m_sumQ6 += q6;
			if (q6 < m_minQ6) m_minQ6 = q6;
			if (q6 > m_maxQ6) m_maxQ6 = q6;
		}
		m_samples += static_cast<uint64_t>(width);
	}

	Measured Reducer::Finish()
	{
		Measured out;
		FrameAnalysis::LumaStats& luma = out.luma;
		// The Store's histogram: one bin per whole studio code, the total of its 64 Q6 values.
		std::array<uint32_t, FrameAnalysis::kHistogramBins>& histogram = luma.histogram;
		for (size_t code = 0; code < histogram.size(); ++code)
		{
			uint32_t total = 0;
			const uint32_t* q = m_q6Histogram.data() + code * kQ6PerCode;
			for (uint32_t f = 0; f < kQ6PerCode; ++f)
				total += q[f];
			histogram[code] = total;
		}
		luma.samples = m_samples;
		if (m_samples > 0)
		{
			// Exact on the Q6 axis (/ 64 is exact, so a ten-bit-origin picture gives the code-domain mean bit for bit).
			luma.mean = static_cast<double>(m_sumQ6) / static_cast<double>(m_samples) / static_cast<double>(kQ6PerCode);
			luma.apl = (luma.mean - FrameAnalysis::kStudioBlack) /
				(FrameAnalysis::kStudioWhite - FrameAnalysis::kStudioBlack);
			int first = 0, last = FrameAnalysis::kHistogramBins - 1;
			while (first < last && !histogram[first]) ++first;
			while (last > first && !histogram[last]) --last;
			luma.minimum = static_cast<uint16_t>(first);
			luma.maximum = static_cast<uint16_t>(last);
			luma.p1 = Percentile(histogram, m_samples, 0.01);
			luma.p50 = Percentile(histogram, m_samples, 0.50);
			luma.p99 = Percentile(histogram, m_samples, 0.99);
			// Q6 companions (W21-2 + PREC-AXISFRAC): meanQ6 exact on Q6; wide tap keeps sub-code min / max and bin-centre percentiles.
			luma.meanQ6 = luma.mean * static_cast<double>(kQ6PerCode);
			if (m_wide)
			{
				luma.minQ6 = m_minQ6;
				luma.maxQ6 = m_maxQ6;
				luma.p1Q6 = Vpv::AnalysisDomain::BinCenterQ6(luma.p1);
				luma.p50Q6 = Vpv::AnalysisDomain::BinCenterQ6(luma.p50);
				luma.p99Q6 = Vpv::AnalysisDomain::BinCenterQ6(luma.p99);
			}
			else
			{
				luma.minQ6 = m_minQ6;
				luma.maxQ6 = m_maxQ6;
				// W23-DELTA D-L3: clamp 10-bit bin percentiles into [minQ6, maxQ6] so flat sub-code 12-bit DV inputs never report p*Q6 < minQ6.
				const auto clampQ6 = [&](uint16_t code) -> uint32_t {
					const uint32_t q = static_cast<uint32_t>(code) << Vpv::AnalysisDomain::kAxisFractionBits;
					return (std::max)(luma.minQ6, (std::min)(luma.maxQ6, q));
				};
				luma.p1Q6 = clampQ6(luma.p1);
				luma.p50Q6 = clampQ6(luma.p50);
				luma.p99Q6 = clampQ6(luma.p99);
			}
			// The shares compare the exact Q6 value with each threshold's 10-bit meaning (64.0, 940.0, 81.0, 1019.0).
			const uint32_t blackQ6 = static_cast<uint32_t>(FrameAnalysis::kStudioBlack) * kQ6PerCode;
			const uint32_t whiteQ6 = static_cast<uint32_t>(FrameAnalysis::kStudioWhite) * kQ6PerCode;
			const uint32_t nearBlackQ6 = static_cast<uint32_t>(FrameAnalysis::kNearBlackMax) * kQ6PerCode;
			const uint32_t clippedQ6 = static_cast<uint32_t>(FrameAnalysis::kClippedMin) * kQ6PerCode;
			uint64_t btb = 0, wtw = 0, nearBlack = 0, clipped = 0;
			for (uint32_t v = 0; v < kQ6Values; ++v)
			{
				const uint64_t count = m_q6Histogram[v];
				if (count == 0) continue;
				if (v < blackQ6) btb += count;
				if (v > whiteQ6) wtw += count;
				if (v <= nearBlackQ6) nearBlack += count;
				if (v >= clippedQ6) clipped += count;
			}
			const double total = static_cast<double>(m_samples);
			out.range.btb = btb / total;
			out.range.wtw = wtw / total;
			out.range.nearBlack = nearBlack / total;
			out.range.clipped = clipped / total;
		}
		return out;
	}

	namespace
	{
		bool StudioMapIsIdentity(const std::array<uint16_t, 1024>& studio)
		{
			for (size_t code = 0; code < studio.size(); ++code)
				if (studio[code] != static_cast<uint16_t>(code))
					return false;
			return true;
		}

		// The full -> limited law at 12 bits (DvTunnelTapLaw::FullLumaToLimited12, the GPU's range table), built once.
		const uint16_t* FullToLimited12()
		{
			struct Table
			{
				uint16_t codes[DvTunnelTapLaw::kLevels];
				Table() { DvTunnelTapLaw::BuildRangeTable(codes); }
			};
			static const Table table;
			return table.codes;
		}

		bool Is12BitViewOf(const VpSkeleton::SourceFrameView* view, const VpvAnalysisLumaSource& source)
		{
			return view && view->luma && view->msbShift == DvTunnelTapLaw::kLaneShift &&
				static_cast<int>(view->width) == source.width && static_cast<int>(view->height) == source.height;
		}

		// `decodeOwn` false (Process): no 12-bit view means the frame's one decode was refused (counted in SourceViewOf12), so no
		// second attempt is made and the 10-bit read is the visible fallback. True (direct callers): decode here when not given.
		bool ReduceWith(const VpvAnalysisLumaSource& source, const FrameAnalysis::Rect& pictureIn, Measured& out,
			const VpSkeleton::SourceFrameView* tap12, bool decodeOwn)
		{
			out = Measured{};
			if (!source.IsValid()) return false;
			FrameAnalysis::Rect picture = pictureIn;
			if (picture.Empty()) picture = { 0, 0, source.width, source.height };
			picture.left = (std::max)(0, picture.left);
			picture.top = (std::max)(0, picture.top);
			picture.right = (std::min)(source.width, picture.right);
			picture.bottom = (std::min)(source.height, picture.bottom);
			if (picture.Empty()) return false;
			const std::array<uint16_t, 1024> studio = StudioLumaMap(source);
			const bool smoothFull16 = source.format == AnalysisLumaFormat::P010 &&
				source.encoding == Vpv::FileEncoding::kP016 && (studio[0] == FrameAnalysis::kStudioBlack && studio[1023] == FrameAnalysis::kStudioWhite);
			Reducer reducer(picture, studio, smoothFull16);
			// W21-2: a valid packed DV tunnel source reads its 12-bit tap (the lane's TapRow12 law; IsValid() implies it, DvTunnelTapLaw.h),
			// so the percentiles / mean / min / max carry the sub-code part; the histogram stays on the 1024-code axis (HistBinFromQ6).
			if (source.format == Vpv::AnalysisLuma::kPackedDolbyVision422)
			{
				VpSkeleton::SourceFrameView own;
				const VpSkeleton::SourceFrameView* view = Is12BitViewOf(tap12, source) ? tap12 : nullptr;
				assert((!tap12 || view) && "Reduce: the shared 12-bit view is not this frame's");
				if (!view && decodeOwn && SourceViewOf12(source, own))
					view = &own;
				if (view)
				{
					// The studio map at 12 bits: the tap is already limited for a frame flagged full range (TapRow12 converts it), so the
					// map is the identity; a frame whose codes are full range by its range tag alone gets the same full -> limited law
					// the 10-bit read applies, at 12 bits.
					const uint16_t* map12 = StudioMapIsIdentity(studio) ? nullptr : FullToLimited12();
					std::vector<uint16_t> mapped(map12 ? static_cast<size_t>(picture.Width()) : 0u);
					for (int y = picture.top; y < picture.bottom; ++y)
					{
						const uint16_t* row = view->luma + static_cast<size_t>(y) * view->strideSamples + picture.left;
						if (map12)
						{
							for (size_t i = 0; i < mapped.size(); ++i)
								mapped[i] = map12[row[i] & (DvTunnelTapLaw::kLevels - 1)];
							row = mapped.data();
						}
						reducer.AddRowWide(y, row, *view);
					}
					out = reducer.Finish();
					return true;
				}
				// Only a refused 12-bit decode reaches here (counted in SourceViewOf12, Ctrl+I line): the 10-bit read below.
			}
			LumaRowReader reader(source);
			for (int y = picture.top; y < picture.bottom; ++y)
			{
				const uint16_t* row = reader.RowQ6(y, picture.left, picture.Width());
				if (!row) return false;
				reducer.AddRowQ6(y, row);
			}
			out = reducer.Finish();
			return true;
		}
	}

	bool Reduce(const VpvAnalysisLumaSource& source, const FrameAnalysis::Rect& picture, Measured& out,
		const VpSkeleton::SourceFrameView* tap12)
	{
		return ReduceWith(source, picture, out, tap12, true);
	}

	bool SourceViewOf(const VpvAnalysisLumaSource& source, VpSkeleton::SourceFrameView& view)
	{
		std::shared_ptr<AnalysisLumaPlane> plane = source.sharedLuma;
		if (!plane)
		{
			VpvAnalysisLumaSource own = source;
			own.sharedLuma = AcquirePlane();   // pooled like every plane; the view's keepAlive blocks its recycling
			DecodeSharedLuma(own);
			plane = own.sharedLuma;
		}
		const size_t samples = static_cast<size_t>((std::max)(0, source.width)) * static_cast<size_t>((std::max)(0, source.height));
		if (!plane || !plane->Ready() || samples == 0 || plane->codes.size() != samples)
			return false;
		view = VpSkeleton::SourceFrameView();
		view.luma = plane->codes.data();
		view.width = static_cast<uint32_t>(source.width);
		view.height = static_cast<uint32_t>(source.height);
		view.strideSamples = view.width;
		view.msbShift = 6;   // 10-bit sampler codes in the low bits of 16
		// G8 / H-01: carry canonical source bit depth on CPU tap views so downstream kernels never assume 10-bit.
		if (source.format == Vpv::AnalysisLuma::kPackedDolbyVision422 ||
			source.format == AnalysisLumaFormat::DecodedDolbyVision422)
			view.sourceBits = 12;
		else
		{
			switch (source.encoding)
			{
			case VideoFrameEncoding::UYVY:
			case VideoFrameEncoding::HDYC:
			case VideoFrameEncoding::ARGB_8BIT:
			case VideoFrameEncoding::BGRA_8BIT:
			case Vpv::FileEncoding::kNv12:
				view.sourceBits = 8;
				break;
			case VideoFrameEncoding::V210:
			case VideoFrameEncoding::R210:
			case VideoFrameEncoding::R10b:
			case VideoFrameEncoding::R10l:
			case VideoFrameEncoding::P210:
			case VideoFrameEncoding::P010:
				view.sourceBits = 10;
				break;
			case VideoFrameEncoding::R12B:
			case VideoFrameEncoding::R12L:
			case Vpv::FileEncoding::kP016:
				view.sourceBits = 12;
				break;
			default:
				view.sourceBits = 0;
				break;
			}
		}
		view.keepAlive = std::shared_ptr<const void>(plane);
		return true;
	}

	namespace
	{
		std::atomic<uint64_t>& DvRefusalCounter() { static std::atomic<uint64_t> n{ 0 }; return n; }
	}

	uint64_t DvTapRefusals() { return DvRefusalCounter().load(std::memory_order_relaxed); }
	void ResetDvTapRefusals() { DvRefusalCounter().store(0, std::memory_order_relaxed); }

	void NoteDvTapRefusal() { DvRefusalCounter().fetch_add(1, std::memory_order_relaxed); }   // visible: Ctrl+I skeleton_lane line, never log-only

	bool SourceViewOf12(const VpvAnalysisLumaSource& source, VpSkeleton::SourceFrameView& view)
	{
		if (source.format != Vpv::AnalysisLuma::kPackedDolbyVision422 || !source.IsValid())
			return false;   // not a packed DV tunnel frame, or not a readable one: nothing to tap (not a refusal)
		// INVARIANT (DvTunnelTapLaw.h): IsValid() implies the 12-bit law's Supports() for a packed DV frame, so a valid frame is never
		// refused by the law. Should a merge of Bill's IsValid() ever widen it, a debug build stops here and a release build refuses the
		// frame through the one visible refusal (counted, Ctrl+I) instead of mis-decoding it.
		const bool lawCovers = DvTunnelTapLaw::Supports(source.encoding, source.rgbBitAlignment, source.width);
		assert(lawCovers && "VpvAnalysisLumaSource::IsValid() must imply DvTunnelTapLaw::Supports() for packed DV");
		if (!lawCovers)
		{
			NoteDvTapRefusal();
			return false;
		}
		// Row-wise tap (the container checks hoisted out of the per-pixel law) into a pooled plane: no allocation per frame. A full pool
		// gives an unpooled plane (AcquirePlane), so the one reachable refusal is a plane that cannot be allocated at all.
		const size_t samples = static_cast<size_t>(source.width) * static_cast<size_t>(source.height);
		std::shared_ptr<AnalysisLumaPlane> plane;
		try
		{
			plane = AcquirePlane();
			plane->codes.resize(samples);
		}
		catch (const std::bad_alloc&)
		{
			NoteDvTapRefusal();   // no memory for the 12-bit plane: the caller's 10-bit view is the visible fallback
			return false;
		}
		catch (const std::length_error&)
		{
			NoteDvTapRefusal();   // oversized 12-bit plane request: visible refusal, 10-bit fallback
			return false;
		}
#ifdef _AFX
		catch (CMemoryException* e)
		{
			if (e) e->Delete();
			NoteDvTapRefusal();   // MFC AfxNewHandler throws CMemoryException* instead of std::bad_alloc
			return false;
		}
#endif
		plane->width = source.width;
		plane->height = source.height;
		for (int y = 0; y < source.height; ++y)
			DvTunnelTapLaw::SourceTapRow12(source, y, plane->codes.data() + static_cast<size_t>(y) * static_cast<size_t>(source.width));
		VPV_COMPUTE_ONCE("analysis.tap12", DvTunnelTapLaw::kBits);   // THE 12-bit decode, counted here whoever calls (rule 1)
		view = VpSkeleton::SourceFrameView();
		view.luma = plane->codes.data();
		view.width = static_cast<uint32_t>(source.width);
		view.height = static_cast<uint32_t>(source.height);
		view.strideSamples = view.width;
		view.msbShift = static_cast<uint8_t>(DvTunnelTapLaw::kLaneShift);   // MsbAlign(code12) is the Q6 axis value
		view.sourceBits = static_cast<uint8_t>(DvTunnelTapLaw::kBits);       // G8 / H-01: canonical 12-bit DV tunnel source depth
		view.keepAlive = std::shared_ptr<const void>(plane);
		return true;
	}

	bool ShareViewOf12(uint64_t seq, const VpvAnalysisLumaSource& source, VpSkeleton::SourceFrameView& view, const void* host)
	{
		if (source.format != Vpv::AnalysisLuma::kPackedDolbyVision422 || !source.IsValid())
			return false;
		if (seq == 0)
			return SourceViewOf12(source, view);   // no frame identity to key it by: not kept

		const std::pair<const void*, uint64_t> flightKey(host, seq);
		{
			std::unique_lock<std::mutex> lock(SharedViewMutex());
			auto& inFlight = SharedViewInFlight();
			for (;;)
			{
				const auto set = SharedViewsByHost().find(host);
				if (set != SharedViewsByHost().end())
				{
					for (const SharedView12& kept : set->second)
						if (SameFrame(kept, seq, source))
						{
							view = kept.view;
							return true;
						}
				}
				if (inFlight.find(flightKey) == inFlight.end())
				{
					inFlight.insert(flightKey);
					break;
				}
				// Serialize concurrent ShareViewOf12 calls for the same (host, seq) so analysis.tap12 is
				// computed and counted once under ComputeOnce and the second caller reuses the published view.
				SharedViewCv().wait(lock);
			}
		}

		struct InFlightCleanup
		{
			std::pair<const void*, uint64_t> key;
			bool active;
			explicit InFlightCleanup(std::pair<const void*, uint64_t> k) : key(k), active(true) {}
			~InFlightCleanup()
			{
				if (!active)
					return;
				{
					std::lock_guard<std::mutex> lock(SharedViewMutex());
					SharedViewInFlight().erase(key);
				}
				SharedViewCv().notify_all();
			}
		} cleanup(flightKey);

		if (!SourceViewOf12(source, view))
			return false;

		SharedView12 kept;
		kept.seq = seq;
		kept.data = source.data;
		kept.rowBytes = source.rowBytes;
		kept.width = source.width;
		kept.height = source.height;
		kept.alignment = source.rgbBitAlignment;
		kept.encoding = source.encoding;
		kept.mapsToLimited = source.MapsToLimitedDomain();
		kept.view = view;
		{
			std::lock_guard<std::mutex> lock(SharedViewMutex());
			std::vector<SharedView12>& views = SharedViewsByHost()[host];
			bool matchedExisting = false;
			for (const SharedView12& existing : views)
				if (SameFrame(existing, seq, source))
				{
					view = existing.view;
					matchedExisting = true;
					break;
				}
			if (!matchedExisting)
			{
				if (!views.empty() && seq <= views.back().seq)
					views.clear();   // the sequence did not advance (a new session or a repeated frame): start again
				if (views.size() >= kSharedViewDepth)
					views.erase(views.begin());
				views.push_back(std::move(kept));
			}
			SharedViewInFlight().erase(flightKey);
			cleanup.active = false;
		}
		SharedViewCv().notify_all();
		return true;
	}

	bool FindSharedViewOf12(uint64_t seq, const VpvAnalysisLumaSource& source, VpSkeleton::SourceFrameView& view, const void* host)
	{
		if (seq == 0 || source.format != Vpv::AnalysisLuma::kPackedDolbyVision422)
			return false;
		std::lock_guard<std::mutex> lock(SharedViewMutex());
		const auto set = SharedViewsByHost().find(host);
		if (set == SharedViewsByHost().end())
			return false;
		for (const SharedView12& kept : set->second)
			if (SameFrame(kept, seq, source))
			{
				view = kept.view;
				return true;
			}
		return false;
	}

	bool TapViewOf(const VpvAnalysisLumaSource& source, VpSkeleton::SourceFrameView& view, bool* refused)
	{
		if (refused) *refused = false;
		if (source.format == Vpv::AnalysisLuma::kPackedDolbyVision422 && source.IsValid())
		{
			if (SourceViewOf12(source, view))
				return true;
			if (refused) *refused = true;   // refused and counted in SourceViewOf12: never mix 10-bit shift-6 bytes into a DV12 caller
			return false;
		}
		return SourceViewOf(source, view);
	}

	bool P1EngineViewDiffersFromProducer(const VpvAnalysisLumaSource&)
	{
		// Retired (MAP-RGB-LUMA-PROXY, OD 11-15 11:11 (3)): the producer's HalfLuma8 has no private luma law any more, so no
		// format's engine view differs from the producer's. Kept (always false) only until the tests that pin the old
		// exception are rewritten by the opus lane; then this declaration goes.
		return false;
	}

	bool LiveEngine8(const VpvAnalysisLumaSource& source, std::vector<uint8_t>& out, int& hw, int& hh)
	{
		DecodeSharedLuma(source);   // the frame's one shared decode when nobody has done it (no-op when published / claimed / none)
		return VpLaneProducts::ComputeEngine8Half(source, out, hw, hh);
	}

	bool P1Reader::ReadEngine8(uint64_t seq, const VpvAnalysisLumaSource& source, std::vector<uint8_t>& out, int& hw, int& hh,
		VpSkeleton::P1ReadKind& how)
	{
		how = VpSkeleton::P1ReadKind::None;
		if (m_published && source.width > 0 && source.height > 0)
		{
			const uint32_t w = VpLaneProducts::HalfDim(static_cast<uint32_t>(source.width));
			const uint32_t h = VpLaneProducts::HalfDim(static_cast<uint32_t>(source.height));
			// The copy goes to a scratch plane: a miss leaves `out` untouched (P6 E: no live fill, the caller skips).
			std::vector<uint8_t> copied(static_cast<size_t>(w) * h);
			const VpSkeleton::PublishedRead r = m_published(seq, static_cast<uint32_t>(source.width), static_cast<uint32_t>(source.height),
				copied.data());
			if (r == VpSkeleton::PublishedRead::Copied)
			{
				out.swap(copied);
				hw = static_cast<int>(w);
				hh = static_cast<int>(h);
				how = VpSkeleton::P1ReadKind::LanePublished;
				m_lanePublished.fetch_add(1, std::memory_order_relaxed);
				return true;
			}
			if (r == VpSkeleton::PublishedRead::Recycled)
				m_seqlockRetries.fetch_add(1, std::memory_order_relaxed);
			// P6 E (one computation per shared unit): the lane is bound and still makes this frame's P1, so a miss is Unread,
			// never a live fill (a second U3 for the frame). Only an unbound reader (no lane) live-fills below.
			how = VpSkeleton::P1ReadKind::Unread;
			m_unread.fetch_add(1, std::memory_order_relaxed);
			return false;
		}
		DecodeSharedLuma(source);
		if (VpLaneProducts::ComputeEngine8HalfForFrame(seq, source, out, hw, hh))
		{
			how = VpSkeleton::P1ReadKind::LiveFill;
			m_filledByMotion.fetch_add(1, std::memory_order_relaxed);
			return true;
		}
		m_unread.fetch_add(1, std::memory_order_relaxed);
		return false;
	}

	namespace
	{
		// Hands the decoded luma plane to the skeleton's sink (SourceFrameTap.h): SourceViewOf's view (a format read in place
		// is decoded into a pooled plane here, only because a sink asked; the view's keepAlive blocks its recycling). A valid packed DV
		// tunnel source delivers the 12-bit tap: `view12`, the frame's single 12-bit decode made by Process, delivered as is (the same
		// law as TapViewOf). Without it (any other source, or a DV decode refused and counted in SourceViewOf12) the 10-bit view.
		void DeliverToTap(const Job& job, const VpSkeleton::SourceFrameView* view12)
		{
			VpSkeleton::SourceFrameView view;
			if (view12)
				view = *view12;
			else if (!SourceViewOf(job.source, view))
			{
				SourceFrameTap::NoteSkipped(job.owner);
				return;
			}
			view.seq = job.identity.seq;
			SourceFrameTap::Deliver(job.owner, view);
		}
		// A12: derive the 10-bit shared luma plane directly from the already-decoded 12-bit DV tunnel view
		// for limited-range frames (code10 = code12 >> 2, bit-identical to SampleUnchecked without a second container unpack).
		bool PublishSharedLumaFrom12(const VpvAnalysisLumaSource& source, const VpSkeleton::SourceFrameView& view12)
		{
			AnalysisLumaPlane* plane = source.sharedLuma.get();
			if (!plane || !source.IsValid() || plane->Ready())
				return false;
			if (!view12.luma || view12.width != static_cast<uint32_t>(source.width) ||
				view12.height != static_cast<uint32_t>(source.height) || view12.msbShift != DvTunnelTapLaw::kLaneShift)
				return false;
			if (!plane->TryClaim())
				return false;
			const int width = source.width, height = source.height;
			plane->Bind(source);
			plane->codes.resize(static_cast<size_t>(width) * static_cast<size_t>(height));
			for (int y = 0; y < height; ++y)
			{
				const uint16_t* srcRow = view12.luma + static_cast<size_t>(y) * view12.strideSamples;
				uint16_t* dstRow = plane->codes.data() + static_cast<size_t>(y) * static_cast<size_t>(width);
				int x = 0;
#if defined(_M_X64) || defined(__SSE2__)
				for (; x + 8 <= width; x += 8)
				{
					const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(srcRow + x));
					_mm_storeu_si128(reinterpret_cast<__m128i*>(dstRow + x), _mm_srli_epi16(v, 2));
				}
#endif
				for (; x < width; ++x)
					dstRow[x] = static_cast<uint16_t>(srcRow[x] >> 2);
			}
			plane->Publish();
			return true;
		}
	}

	void Process(FrameAnalysis::Store& store, const Job& job)
	{
		// Every compute-once note below and inside (SourceViewOf12's "analysis.tap12") is on this job's frame.
		::ComputeOnce::FrameScope frame(static_cast<int64_t>(job.identity.seq), "frame-analysis", 0);
		const bool dvSource = job.source.format == Vpv::AnalysisLuma::kPackedDolbyVision422;
		const bool wantTap = job.owner && SourceFrameTap::Wants(job.owner);
		VpSkeleton::SourceFrameView view12;
		bool have12 = false;
		// A12: ONE 12-bit decode per frame FIRST for packed DV tunnel (rule 1), shared by the tap, the measure,
		// the look-ahead walk (ShareViewOf12), and (for limited range) the retained 10-bit shared plane below.
		if (dvSource && job.source.IsValid() && (wantTap || job.measure))
			have12 = ShareViewOf12(job.identity.seq, job.source, view12, job.host);
		// The retained 10-bit decode (the shared plane Bill's readers use), its own counted unit; counted only when it really ran.
		// For limited-range packed DV tunnel, derive directly from view12 (>> 2, zero second unpack); full-range uses the A12 SIMD row decoder.
		if (job.decodePlane)
		{
			const bool decoded10 = (have12 && Vpv::AnalysisDomain::Dv12DerivesShared10(job.source))
				? PublishSharedLumaFrom12(job.source, view12)
				: DecodeSharedLuma(job.source);
			if (decoded10 && dvSource)
				VPV_COMPUTE_ONCE_AT("analysis.luma10", job.identity.seq, Vpv::AnalysisDomain::kAxisBits);
		}
		if (wantTap)
			DeliverToTap(job, have12 ? &view12 : nullptr);
		if (!job.measure)
			return;
		Measured measured;
		if (ReduceWith(job.source, job.identity.picture, measured, have12 ? &view12 : nullptr, false))
			store.PublishMeasured(job.identity.seq, FrameAnalysis::kMeasuredGroups, measured.luma, measured.range);
	}

	void Producer::Start()
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		if (m_thread.joinable()) return;
		m_stop = false;
		m_running.store(true, std::memory_order_release);
		m_thread = std::thread([this] { Run(); });
	}

	void Producer::Stop()
	{
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			m_stop = true;
		}
		m_wake.notify_all();
		if (m_thread.joinable()) m_thread.join();
		m_running.store(false, std::memory_order_release);
		std::lock_guard<std::mutex> lock(m_mutex);
		m_jobs.clear();   // queued frames release their buffers; their records stay late (visible)
	}

	void Producer::Submit(Job job)
	{
		if (job.recordAlreadyBegun)
		{
			if (!m_store.Enabled())
				return;
			job.epoch = m_store.Epoch();
		}
		else
		{
			const uint32_t groups = job.measure ? FrameAnalysis::kMeasuredGroups : 0u;
			job.epoch = m_store.Begin(job.identity, groups);
		}
		if (job.epoch == 0)
			return;   // store off
		const size_t capacity = m_store.Depth();
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			if (m_jobs.size() >= capacity)
			{
				m_jobs.pop_front();
				m_dropped.fetch_add(1, std::memory_order_relaxed);
				m_cleanSinceDrop = 0;
			}
			else
				++m_cleanSinceDrop;
			m_jobs.push_back(std::move(job));
		}
		m_wake.notify_one();
	}

	void Producer::Drain()
	{
		for (;;)
		{
			Job job;
			{
				std::lock_guard<std::mutex> lock(m_mutex);
				if (m_jobs.empty()) return;
				job = std::move(m_jobs.front());
				m_jobs.pop_front();
			}
			if (DropIfStale(job))
				continue;
			Process(m_store, job);
			m_processed.fetch_add(1, std::memory_order_relaxed);
		}
	}

	bool Producer::DropIfStale(const Job& job)
	{
		if (job.epoch == m_store.Epoch())
			return false;
		m_staleDropped.fetch_add(1, std::memory_order_relaxed);
		return true;
	}

	bool Producer::Behind(std::string& reason) const
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		const uint64_t dropped = m_dropped.load(std::memory_order_relaxed);
		// Behind until a ring's worth of frames went through without a drop.
		if (dropped == 0 || m_cleanSinceDrop >= m_store.Depth())
			return false;
		reason = "producer behind: " + std::to_string(dropped) + " frame(s) not analysed, stages measure themselves";
		return true;
	}

	void Producer::Run()
	{
		for (;;)
		{
			Job job;
			{
				std::unique_lock<std::mutex> lock(m_mutex);
				m_wake.wait(lock, [this] { return m_stop || !m_jobs.empty(); });
				if (m_stop) return;
				job = std::move(m_jobs.front());
				m_jobs.pop_front();
			}
			if (DropIfStale(job))
				continue;
			const auto started = std::chrono::steady_clock::now();
			bool ok = true;
			try
			{
				Process(m_store, job);
			}
			catch (const std::exception& e)
			{
				ok = false;
				const uint64_t dropped = m_dropped.fetch_add(1, std::memory_order_relaxed) + 1;
				{
					std::lock_guard<std::mutex> lock(m_mutex);
					m_cleanSinceDrop = 0;
				}
				if (dropped <= 3u || (dropped & (dropped - 1u)) == 0u)
					try { DebugLog::Log("VpFrameAnalysis producer caught exception (#%llu): %s",
						static_cast<unsigned long long>(dropped), e.what() ? e.what() : ""); } catch (...) {}
			}
			catch (...)
			{
				ok = false;
				const uint64_t dropped = m_dropped.fetch_add(1, std::memory_order_relaxed) + 1;
				{
					std::lock_guard<std::mutex> lock(m_mutex);
					m_cleanSinceDrop = 0;
				}
				if (dropped <= 3u || (dropped & (dropped - 1u)) == 0u)
					try { DebugLog::Log("VpFrameAnalysis producer caught unknown exception (#%llu)",
						static_cast<unsigned long long>(dropped)); } catch (...) {}
			}
			if (ok)
			{
				m_lastMs.store(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count(),
					std::memory_order_relaxed);
				m_processed.fetch_add(1, std::memory_order_relaxed);
			}
		}
	}

	SourceResolutionMonitor::CodedLumaSampler MakeLookAheadSampler(uint64_t sequence, const VpvAnalysisLumaSource& luma,
		const void* host, LookAheadTap12State& state)
	{
		state.source = luma;
		SourceResolutionMonitor::CodedLumaSampler tap;
		if (state.source.format == Vpv::AnalysisLuma::kPackedDolbyVision422)
		{
			// Rule 1: the frame's ONE 12-bit decode (VpFrameAnalysis::Process at arrival, kept by ShareViewOf12) is read when it is
			// still held. Otherwise the walk reads its own sparse samples through the same law (SourceTap12): that read is counted
			// as a private site of the tap12 unit (ComputeOnce report), never uncounted. Resolved on the first sample only, so a
			// frame the monitor skips (already looked at) is neither looked up nor counted.
			tap.codeMaximum = static_cast<uint32_t>(DvTunnelTapLaw::kLevels - 1);
			tap.blackLevel = Vpv::AnalysisDomain::NormalizedBlackLevel(state.source, tap.codeMaximum);
			tap.read = [&state, sequence, host](int x, int y) {
				if (state.how == 0)
				{
					state.how = FindSharedViewOf12(sequence, state.source, state.shared, host) ? 1 : 2;
					if (state.how == 2)
						VPV_COMPUTE_ONCE_PRIVATE_AT_ERA("analysis.tap12", sequence, "source-look-ahead samples",
							state.lookAheadEra ? state.lookAheadEra() : 0);
				}
				if (state.how == 1)
					return x >= 0 && y >= 0 && x < static_cast<int>(state.shared.width) && y < static_cast<int>(state.shared.height) ?
						static_cast<int>(state.shared.luma[static_cast<size_t>(y) * state.shared.strideSamples + static_cast<size_t>(x)]) : 0;
				uint16_t code12 = 0;
				return DvTunnelTapLaw::SourceTap12(state.source, x, y, code12) ? static_cast<int>(code12) : 0;
			};
			return tap;
		}
		tap.blackLevel = Vpv::AnalysisDomain::NormalizedBlackLevel(state.source, tap.codeMaximum);
		tap.read = [&state](int x, int y) {
			uint16_t code = 0;   // WP-23: the shared decode when ready
			return state.source.SampleLuma(x, y, code) ? static_cast<int>(code) : 0;
		};
		return tap;
	}
}
