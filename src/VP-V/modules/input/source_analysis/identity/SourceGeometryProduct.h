// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// P14g `source_geometry` (doc 78 D13/D14, section 6): the HELD-STATE record the chain estimator worker publishes on each
// evaluation. It is the single source of truth for the geometry of the delivered picture: per axis the MEASURED geometry
// (the current best, provisional, moves at every boundary) and the APPLIED geometry (the LATCHED, sticky values), plus the
// kernel, sharpening and double-scaling fields, the active area, the coded-raster class and reserved fields for the effective
// bandwidth and the chroma chain (SID-C3 / SID-F).
//
// Interface header for the parallel package SID-C2b (the ChainEstimator worker, the SourceFrameTap sink, the evidence log):
// they fill a Record and Publish it; the consumers read the latest sealed record through SourceGeometryView.h.
//
// Held state, single writer, no live fill (like P14, SourceIdProduct.h): a consumer reads the latest SEALED record with
// evalSeq <= N (lag 1); a record older than its maxAgeUs (derived from the evaluation interval, never fixed) is stale and
// every consumer falls back to the delivered geometry, visibly (SourceGeometryView.h).
//
// Fixed little-endian byte layout, unit version 1, at most kRecordBytes (512) bytes; another unit version is refused.
// Header-only, standard library only, C++14, no clock: time is source time passed in. Axis convention as the Indicator
// port and the chain units: 0 = horizontal, 1 = vertical.
//
// The catalog id is NOT assigned here: the skeleton finisher reserves `source_geometry` in core/ProductCatalog.h
// (doc 78 section 11); until then the code uses the token constants below only (TODO in the README Products section).
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>

namespace SourceIdentity
{
	namespace Geometry
	{
		// Bump on ANY change of the record layout or of the law behind a field; the catalog row holds the expected number.
		constexpr uint32_t kUnitVersion = 1;
		constexpr size_t kRecordBytes = 512;

		// Token constants for the not-yet-reserved catalog row (no catalog id yet; see the README Products section).
		constexpr const char* kProductToken = "source_geometry";
		constexpr const char* kFallbackId = "product.source_geometry";

		// The per-field latch state (doc 78 section 4/5). The latch (identity/chain/ChainLatch.h) produces it per axis.
		enum class LatchState : uint8_t
		{
			Unknown = 0,       // nothing measured (start, discontinuity, active-area change)
			Provisional = 1,   // a best hypothesis exists (any LLR > 0); published, no action
			Candidate = 2,     // LLR >= c1 over the dwell; waits for nothing but is not yet the decision
			Latched = 3,       // the identity decision (sticky)
			Hold = 4,          // mixed picture / overlay: no transitions, the latched value stands
			Abstain = 5,       // no power (dark, flat, soft): the latched value stands
			Unstable = 6,      // two sizes alternate within ~60 s: the higher n is applied
			Count = 7
		};

		inline const char* StateText(LatchState s)
		{
			switch (s)
			{
			case LatchState::Unknown: return "unknown";
			case LatchState::Provisional: return "provisional";
			case LatchState::Candidate: return "candidate";
			case LatchState::Latched: return "latched";
			case LatchState::Hold: return "hold";
			case LatchState::Abstain: return "abstain";
			case LatchState::Unstable: return "unstable";
			default: return "?";
			}
		}

		// Kernel family codes = Chain::Family (KernelBank.h): bilinear, bicubic, lanczos, spline; 255 = none / unknown.
		constexpr uint8_t kKernelFamilyUnknown = 255;

		enum class CodedRaster : uint8_t { Unknown = 0, PlayerUpscaled = 1, NativeCoded = 2, Count = 3 };

		struct SharpenGeom
		{
			bool present = false;
			float amount = 0.0f, radius = 0.0f, conf = 0.0f;
		};

		struct DoubleGeom
		{
			bool present = false;
			int32_t n1 = 0;                 // the first-stage size (0 = unknown)
			float conf = 0.0f;
		};

		// One axis of one geometry (measured or applied).
		struct AxisGeom
		{
			LatchState state = LatchState::Unknown;
			int32_t n = 0;                  // original (latent) size along the axis; 0 = unknown
			int32_t N = 0;                  // delivered size along the axis (active area); 0 = unknown
			float ratio = 1.0f;             // n / N (1 = native, no upscale)
			float phase = 0.0f;             // sub-sample phase of the scaler, latent samples
			uint8_t kernelFamily = kKernelFamilyUnknown;
			int8_t kernelIndex = -1;        // KernelBank index, -1 = unknown ("n known, kernel unsure")
			float kernelParamA = 0.0f;      // B (cubic) or lobes (lanczos)
			float kernelParamB = 0.0f;      // C (cubic)
			float kernelConf = 0.0f;        // 0..1
			SharpenGeom sharpen;
			DoubleGeom dbl;
			float conf = 0.0f;              // 0..1 summary confidence of the field
			float llr = 0.0f;               // evidence, nats
			uint32_t reasonBits = 0;        // Chain::kReason* of the latest evaluation
		};

		struct ActiveArea
		{
			int32_t x = 0, y = 0, w = 0, h = 0;
			float conf = 0.0f;              // 0 = not measured
		};

		// Reserved for SID-F: the chroma chain of one chroma plane.
		struct ChromaChain
		{
			uint8_t originSampling = 0;     // 0 unknown (reserved)
			uint8_t playerUpsampled = 0;    // 0 unknown, 1 no, 2 yes
			int8_t kernel = -1;
			int8_t siting = -1;
			float conf = 0.0f;
		};

		enum RecordFlags : uint16_t
		{
			kFlagShadow = 1u << 0           // SHADOW mode: published and logged, the classical decision stands
		};

		// Logical form; Pack / Unpack are the codec.
		struct Record
		{
			uint32_t unitVersion = kUnitVersion;
			uint16_t flags = 0;
			uint64_t streamKey = 0;          // the Indicator's FULL/era counter (title)
			uint64_t evalSeq = 0;            // newest source sequence behind this evaluation (the ReadLatest key)
			int64_t evalTimeUs = 0;          // source time of the evaluation
			uint64_t publishSerial = 0;      // 1, 2, ... per Publish since the holder's reset
			int64_t maxAgeUs = 0;            // older than this = stale (derived: 2 x the longest evaluation interval)
			uint64_t geometryGen = 0;        // bumps whenever a MEASURED field changed
			uint64_t appliedGen = 0;         // bumps whenever an APPLIED (latched) field changed
			uint32_t discontinuities = 0;    // bumps at every reset (the consumers restart their generations)
			float costMs = 0.0f;             // wall time of this evaluation (the CPU-share governor, Ctrl+Alt+D)
			AxisGeom measured[2];            // the current best (provisional)
			AxisGeom applied[2];             // the LATCHED values (sticky)
			ActiveArea area;
			CodedRaster codedRaster = CodedRaster::Unknown;
			float effectiveBandwidth[2] = { 0.0f, 0.0f };   // cycles / px per axis (reserved, SID-C3)
			ChromaChain chroma[2];                          // Cb, Cr (reserved, SID-F)

			// Stale: older than maxAgeUs (a record from the future, beyond the same bound, is stale too: a time step back).
			bool IsStale(int64_t nowUs) const
			{
				return maxAgeUs > 0 && (nowUs - evalTimeUs > maxAgeUs || nowUs < evalTimeUs - maxAgeUs);
			}
			bool AppliedLatched(int axis) const { return applied[axis == 0 ? 0 : 1].state == LatchState::Latched; }
		};

		// ---- byte codec (little endian, fixed layout) -------------------------------------------------------------------
		namespace detail
		{
			// p == nullptr: a counting writer (no bytes written). A Put beyond `cap` is not written but still counted.
			struct Writer
			{
				uint8_t* p = nullptr;
				size_t cap = 0;
				size_t n = 0;
				template <class T> void Put(T v)
				{
					uint64_t u = 0;
					std::memcpy(&u, &v, sizeof(T));
					for (size_t i = 0; i < sizeof(T); ++i)
					{
						if (p != nullptr && n < cap)
							p[n] = static_cast<uint8_t>((u >> (8 * i)) & 0xFFu);
						++n;
					}
				}
			};
			struct Reader
			{
				const uint8_t* p;
				size_t n = 0;
				template <class T> T Get()
				{
					uint64_t u = 0;
					for (size_t i = 0; i < sizeof(T); ++i)
						u |= static_cast<uint64_t>(p[n++]) << (8 * i);
					T v;
					std::memcpy(&v, &u, sizeof(T));
					return v;
				}
			};

			inline void PutAxis(Writer& w, const AxisGeom& a)
			{
				w.Put(static_cast<uint8_t>(a.state));
				w.Put(a.n); w.Put(a.N); w.Put(a.ratio); w.Put(a.phase);
				w.Put(a.kernelFamily); w.Put(a.kernelIndex); w.Put(a.kernelParamA); w.Put(a.kernelParamB); w.Put(a.kernelConf);
				w.Put(static_cast<uint8_t>(a.sharpen.present ? 1 : 0)); w.Put(a.sharpen.amount); w.Put(a.sharpen.radius); w.Put(a.sharpen.conf);
				w.Put(static_cast<uint8_t>(a.dbl.present ? 1 : 0)); w.Put(a.dbl.n1); w.Put(a.dbl.conf);
				w.Put(a.conf); w.Put(a.llr); w.Put(a.reasonBits);
			}
			// False on an out-of-range enumeration (a corrupt record is refused, never guessed).
			inline bool GetAxis(Reader& r, AxisGeom& a)
			{
				const uint8_t st = r.Get<uint8_t>();
				a.n = r.Get<int32_t>(); a.N = r.Get<int32_t>(); a.ratio = r.Get<float>(); a.phase = r.Get<float>();
				a.kernelFamily = r.Get<uint8_t>(); a.kernelIndex = r.Get<int8_t>(); a.kernelParamA = r.Get<float>();
				a.kernelParamB = r.Get<float>(); a.kernelConf = r.Get<float>();
				a.sharpen.present = r.Get<uint8_t>() != 0; a.sharpen.amount = r.Get<float>(); a.sharpen.radius = r.Get<float>();
				a.sharpen.conf = r.Get<float>();
				a.dbl.present = r.Get<uint8_t>() != 0; a.dbl.n1 = r.Get<int32_t>(); a.dbl.conf = r.Get<float>();
				a.conf = r.Get<float>(); a.llr = r.Get<float>(); a.reasonBits = r.Get<uint32_t>();
				if (st >= static_cast<uint8_t>(LatchState::Count))
					return false;
				a.state = static_cast<LatchState>(st);
				return true;
			}

			inline void PutAll(Writer& w, const Record& r)
			{
				w.Put(r.unitVersion); w.Put(r.flags);
				w.Put(r.streamKey); w.Put(r.evalSeq); w.Put(r.evalTimeUs); w.Put(r.publishSerial); w.Put(r.maxAgeUs);
				w.Put(r.geometryGen); w.Put(r.appliedGen); w.Put(r.discontinuities); w.Put(r.costMs);
				for (int i = 0; i < 2; ++i) PutAxis(w, r.measured[i]);
				for (int i = 0; i < 2; ++i) PutAxis(w, r.applied[i]);
				w.Put(r.area.x); w.Put(r.area.y); w.Put(r.area.w); w.Put(r.area.h); w.Put(r.area.conf);
				w.Put(static_cast<uint8_t>(r.codedRaster));
				for (int i = 0; i < 2; ++i) w.Put(r.effectiveBandwidth[i]);
				for (int i = 0; i < 2; ++i)
				{
					w.Put(r.chroma[i].originSampling); w.Put(r.chroma[i].playerUpsampled); w.Put(r.chroma[i].kernel);
					w.Put(r.chroma[i].siting); w.Put(r.chroma[i].conf);
				}
			}
		}

		struct Packed
		{
			uint8_t bytes[kRecordBytes];
		};

		// The byte count of the packed fields: 4 + 2 + 8 * 5 + 8 * 2 + 4 + 4 + 4 axis blocks of 65 + area 20 + class 1 + 8 + 2 * 8.
		constexpr size_t kAxisBytes = 1 + 4 * 4 + 1 + 1 + 4 * 3 + (1 + 4 * 3) + (1 + 4 + 4) + 4 + 4 + 4;   // = 65
		constexpr size_t kPackedFieldBytes = 4 + 2 + 8 * 5 + 8 * 2 + 4 + 4 + 4 * kAxisBytes + 5 * 4 + 1 + 2 * 4 + 2 * 8;

		inline Packed Pack(const Record& r)
		{
			Packed out;
			std::memset(out.bytes, 0, sizeof(out.bytes));
			detail::Writer w;
			w.p = out.bytes;
			w.cap = kRecordBytes;
			detail::PutAll(w, r);
			return out;
		}

		// The number of bytes Pack writes (a counting pass; the tests pin it to kPackedFieldBytes).
		inline size_t PackedBytesUsed()
		{
			detail::Writer w;
			detail::PutAll(w, Record());
			return w.n;
		}

		// False when the bytes carry another unit version or an out-of-range enumeration (the reader falls back, visibly).
		inline bool Unpack(const Packed& in, Record& r)
		{
			detail::Reader rd{ in.bytes };
			Record t;
			t.unitVersion = rd.Get<uint32_t>();
			if (t.unitVersion != kUnitVersion)
				return false;
			t.flags = rd.Get<uint16_t>();
			t.streamKey = rd.Get<uint64_t>(); t.evalSeq = rd.Get<uint64_t>(); t.evalTimeUs = rd.Get<int64_t>();
			t.publishSerial = rd.Get<uint64_t>(); t.maxAgeUs = rd.Get<int64_t>();
			t.geometryGen = rd.Get<uint64_t>(); t.appliedGen = rd.Get<uint64_t>(); t.discontinuities = rd.Get<uint32_t>();
			t.costMs = rd.Get<float>();
			for (int i = 0; i < 2; ++i)
				if (!detail::GetAxis(rd, t.measured[i]))
					return false;
			for (int i = 0; i < 2; ++i)
				if (!detail::GetAxis(rd, t.applied[i]))
					return false;
			t.area.x = rd.Get<int32_t>(); t.area.y = rd.Get<int32_t>(); t.area.w = rd.Get<int32_t>(); t.area.h = rd.Get<int32_t>();
			t.area.conf = rd.Get<float>();
			const uint8_t cr = rd.Get<uint8_t>();
			if (cr >= static_cast<uint8_t>(CodedRaster::Count))
				return false;
			t.codedRaster = static_cast<CodedRaster>(cr);
			for (int i = 0; i < 2; ++i) t.effectiveBandwidth[i] = rd.Get<float>();
			for (int i = 0; i < 2; ++i)
			{
				t.chroma[i].originSampling = rd.Get<uint8_t>(); t.chroma[i].playerUpsampled = rd.Get<uint8_t>();
				t.chroma[i].kernel = rd.Get<int8_t>(); t.chroma[i].siting = rd.Get<int8_t>(); t.chroma[i].conf = rd.Get<float>();
			}
			r = t;
			return true;
		}

		static_assert(sizeof(Packed) == kRecordBytes, "P14g record bytes");
		// The packed fields must fit (a field added to the codec without checking the size would silently truncate).
		static_assert(kPackedFieldBytes <= kRecordBytes, "P14g record fields exceed the declared 512 bytes");

		// ---- the held-state holder --------------------------------------------------------------------------------------
		// SINGLE WRITER (the chain estimator worker: claim, write, stamp last = publishSerial, publish); any thread reads the
		// latest record with evalSeq <= N. A small ring keeps the last kRing records so a read for an earlier frame (look-ahead,
		// render-ahead) still finds the record that was current for it. Mutex-guarded: ~380 B, read once per frame.
		class HeldState
		{
		public:
			static constexpr size_t kRing = 8;

			void Reset()
			{
				std::lock_guard<std::mutex> g(m_);
				count_ = 0;
				head_ = 0;
				serial_ = 0;
			}

			// Worker thread. Stamps the serial last and returns it.
			uint64_t Publish(Record r)
			{
				std::lock_guard<std::mutex> g(m_);
				r.publishSerial = ++serial_;
				ring_[head_] = Pack(r);
				head_ = (head_ + 1) % kRing;
				if (count_ < kRing)
					++count_;
				return r.publishSerial;
			}

			// Any thread: the newest record whose evalSeq is <= `seq` (0 = the newest of all). False: nothing published yet, or
			// nothing that old (the caller falls back to the delivered geometry).
			bool ReadLatest(uint64_t seq, Record& out) const
			{
				std::lock_guard<std::mutex> g(m_);
				for (size_t i = 0; i < count_; ++i)
				{
					const size_t idx = (head_ + kRing - 1 - i) % kRing;
					Record r;
					if (!Unpack(ring_[idx], r))
						continue;
					if (seq == 0 || r.evalSeq <= seq)
					{
						out = r;
						return true;
					}
				}
				return false;
			}

			uint64_t Serial() const
			{
				std::lock_guard<std::mutex> g(m_);
				return serial_;
			}

		private:
			mutable std::mutex m_;
			Packed ring_[kRing];
			size_t count_ = 0, head_ = 0;
			uint64_t serial_ = 0;
		};
	}
}
