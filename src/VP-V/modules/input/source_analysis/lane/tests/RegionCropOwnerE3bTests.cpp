// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// P-REPAIR E3b red tests, P11 / P12 half (prepair-e3b-api.md + INTEGRATOR DECISIONS + INTEGRATOR AMENDMENT 2): the crop variants of
// kP11RegionBlockStats and kP12LightLevel, their readers on letterboxed frames and the lane-slot rule. kEdgeMap / GPU kBandMemo /
// the measured picture path are in grain_split/tests/CropVariantE3bTests.cpp.
// Names as committed (blue b4fec6a91 / e1138819a):
//   regions/P11CropFill.h: Vpv::Regions::P11VariantFor / P12VariantFor(w, h, rect), MakeP11CropOwnerFill(), kP11CropUnit,
//     P11CropProduct (rect = the stamp, block, gw, gh, terms[6], bands, note), P11CropOf, P11CropMatches, BandTexturesOf.
//   regions/P12CropFill.h: MakeP12CropOwnerFill(), kP12CropUnit, P12CropProduct (rect, block, gw, gh, light, smoothed, note),
//     P12CropOf, P12CropMatches, P12CropModule (its Fallbacks status shows "p12_crop_smoothing_reset: ..." per host).
//   Skeleton::IExternalDemand::LightLevelKernelOf(host) (SkeletonFacts.h): the P12 crop owner's law / LUT; here a real
//     LightLevelKernel prepared on the test device behind a hub stand-in for the skeleton (LightRig).
//   GrainSplit::Gpu::RectOfKey / ApplyRectToKey (GrainSplitGpu.h).
//   E3b-K11  builders: a full rect adds no crop axis; crop fields == rect; RectOfKey / ApplyRectToKey are each other's inverse.
//   E3b-P11  P11 owner: grid RECT-anchored (ceil(rectW / B) x ceil(rectH / B), off-lattice rect), re_s4 in_pic = 1 on every cell;
//            bands from the P10 crop blocks of the same rect (bands, BandTexturesOf, re_s4.w != -1, one P10 compute; control: no
//            P10 owner -> no bands, w = -1); P-REPAIR B2: an off-multiple origin carries bands on the SAME rect-anchored lattice
//            note as an aligned one; perturbed bars -> same bytes (control: a rect reaching into the bars); compute-once. P12 from
//            the same rect's P11 (no second P11), rect-anchored, bar-blind, compute-once.
//   R-B2-b   (prepair-b2-spec.md s4) translation identity at odd origins: the same picture at rect origin 13 and 15 (B = 8, P10
//            B = 16; an even shift) gives the same P10 crop blocks (all four channels), the same P11 crop re_s2 / re_s4.w and
//            the same note, 0 ULP; the same at 138 vs 128 on a 768-line plane (Bp = B). Red under the plane-anchored lattice.
//   R-B2-c   P11 nesting read: each P11 crop cell's re_s2.xyz / re_s4.w is the .zwyx swizzle of P10 crop block (blk * Bp) / B
//            of the same rect (a copy, 0 ULP); control: the neighbouring P10 block row does not match.
//   R-B2-g   M3: the readers' crop notes (DetailPulse::LastP11CropNote, VpDebander::LastCropProductNote) carry the rect, the
//            P11 block edge and the products' notes; empty on a decline / uncropped run. C4 engage rule: the entrance segment
//            engages "product.debander.crop" ONLY for a crop read without bands (LastCropBandsMissing; catalogue text + the
//            missing-bands note); not on an ordinary letterboxed frame with bands, not uncropped; on a decline the parent
//            "product.debander" is engaged and the .crop id is not. The pulse's no-bands control: LastP11CropBandsMissing.
//   E3b-R11  readers: the debander takes P10 + P11 (GrainGuardHits), the P12 crop variant (JndHits) and kEdgeMap; DetailPulse takes
//            the P11 crop variant WITH bands (P11EnergyHits, not a decline; control: no bands -> visible decline); one P11 compute.
//   E3b-T12  P12 crop one-pole: the same rect on the next frame continues (smoothed; bytes differ from a fresh owner's: the state
//            is observable); a rect change or a frame gap resets it (not smoothed, equal to a fresh owner's) and the reset is a
//            Fallbacks status line of that host (control: none on the host that continued).
//   E3b-L12  P12 crop state lifecycle (AMENDMENT 3), through the hub (production P12CropModule::OnLifecycle): after GpuReleased /
//            GpuCreated for H, H's next crop is not smoothed and equals a fresh owner's; host K is unaffected (continues); another
//            device on H's host (consecutive frame, same rect) does not continue and shows the reset line (control: same device).
//   E3b-S11  stamp = the memo key: a P11 / P12 crop key is never answered by the lane slot (control: the plain key is).
#include "pch.h"
#include <VP-V/tests/support/CropVariantE3bRig.h>
#include <VP-V/tests/support/LightLevelKernelRig.h>
#include <VP-V/core/hub/ExtensionHub.h>
#include <VP-V/host/RendererExtension.h>
#include <VP-V/modules/control/skeleton/SkeletonFacts.h>
#include <VP-V/modules/input/source_analysis/lane/LaneGpuLightKernel.h>
#include <VP-V/modules/input/source_analysis/lane/LaneGpuRegionKernel.h>
#include <VP-V/modules/input/source_analysis/regions/P11CropFill.h>
#include <VP-V/modules/input/source_analysis/regions/P12CropFill.h>
#include <VP-V/modules/input/source_analysis/regions/RegionEvidence.h>
#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/PipelineSlots.h>
#include <VP-V/segments/EntranceSegment.h>

namespace VideoProcessorTest
{
	namespace
	{
		constexpr int kOddBar = 13;   // a rect edge off the block lattice (13 is not a multiple of B = 8)
		constexpr int kLift = 16;     // the picture lift of the second frame (another light level for the P12 one-pole)
		constexpr uint64_t kSeqGap = 5105u;   // not the frame after kSeqB: a frame gap for the P12 one-pole
		const char* const kResetPrefix = "p12_crop_smoothing_reset: ";

		int BlockEdge() { return RegionEvidence::BlockSizeFor(kH); }
		int CellsOf(int extent) { return (extent + BlockEdge() - 1) / BlockEdge(); }

		G::ActiveRect OddRect()
		{
			G::ActiveRect r;
			r.x0 = 0;
			r.y0 = kOddBar;
			r.x1 = kW;
			r.y1 = kH - kOddBar;
			return r;
		}

		// A side with P13, the half plane, optionally the P10 variant owner (E3a), and the P11 / P12 crop owners.
		struct RegionSide
		{
			Side* side = nullptr;
			void Init(World& w, bool withP10 = true, int pw = kW, int ph = kH)
			{
				side = &w.AddSide();
				side->ServeHalfLuma();
				if (withP10)
					side->ServeP10(pw, ph);
				side->Register(VpSkeleton::kP11RegionBlockStats, R::kP11CropUnit, R::MakeP11CropOwnerFill());
				side->Register(VpSkeleton::kP12LightLevel, R::kP12CropUnit, R::MakeP12CropOwnerFill());
			}
		};

		// The P12 crop module's Fallbacks status lines of one host: whether one reports a one-pole reset.
		bool ShowsP12Reset(Side& s)
		{
			R::P12CropModule module;
			RendererExtension::Context ctx;
			ctx.host = &s.hostTag;
			std::vector<std::string> lines;
			module.OnStatus(ctx, RendererExtension::StatusKind::Fallbacks, lines, nullptr, nullptr);
			for (const std::string& l : lines)
				if (l.compare(0, std::strlen(kResetPrefix), kResetPrefix) == 0)
					return true;
			return false;
		}

		// One renderer lifecycle fact for `host`, through the hub's fan-out (the path the renderer's Notify takes).
		void NotifyLifecycle(const void* host, RendererExtension::Lifecycle kind, pl_gpu gpu)
		{
			RendererExtension::LifecycleFacts f;
			f.host = host;
			f.kind = kind;
			f.gpu = gpu;
			Vpv::Hub::ExtensionHub::Instance().OnLifecycle(f);
		}

		std::vector<float> FloatsOf(const std::vector<uint8_t>& bytes)
		{
			std::vector<float> v(bytes.size() / sizeof(float));
			std::memcpy(v.data(), bytes.data(), v.size() * sizeof(float));
			return v;
		}

		struct P11Bytes
		{
			int gw = 0, gh = 0;
			int block = 0;               // the P11 block edge Bp
			bool bands = false;
			bool bandTextures = false;   // BandTexturesOf: s2 / s4 handed out with hasBands
			std::string note;
			std::vector<uint8_t> s2;
			std::vector<float> s4;
			int Cells() const { return gw * gh; }
			int NoBandCells() const
			{
				int n = 0;
				for (size_t c = 3; c < s4.size(); c += 4)
					n += s4[c] == -1.0f ? 1 : 0;
				return n;
			}
		};

		P11Bytes ReadP11(World& w, Side& s, uint64_t seq, const G::ActiveRect& rect, int pw = kW, int ph = kH)
		{
			const VpSkeleton::AcquireResult r = s.Get(VpSkeleton::kP11RegionBlockStats, seq, R::P11VariantFor(pw, ph, rect));
			const R::P11CropProduct* p = R::P11CropOf(r);
			Assert::IsNotNull(p, ExtendedRangeGpuProbe::ToWide("P11 crop: " + s.memo->LastCause(VpSkeleton::kP11RegionBlockStats)).c_str());
			Assert::IsTrue(R::P11CropMatches(*p, rect), L"P11 crop: the product is for the asked rect");
			Assert::IsTrue(p->terms[2] != nullptr && p->terms[4] != nullptr, L"P11 crop: re_s2 and re_s4 served");
			Assert::IsTrue(p->terms[4]->params.w == p->gw && p->terms[4]->params.h == p->gh, L"P11 crop: the terms are the product's grid");
			P11Bytes b;
			b.gw = p->gw;
			b.gh = p->gh;
			b.block = p->block;
			b.bands = p->bands;
			const VpLaneProducts::P11BandTextures bt = R::BandTexturesOf(*p);
			b.bandTextures = bt.hasBands && bt.s2 != nullptr && bt.s4 != nullptr;
			b.note = p->note;
			b.s2 = RawBytes(w.gpu, p->terms[2]);
			b.s4 = FloatsOf(RawBytes(w.gpu, p->terms[4]));
			Assert::AreEqual(static_cast<size_t>(4 * b.Cells()), b.s4.size(), L"re_s4 is rgba32f");
			return b;
		}

		struct P12Bytes
		{
			int gw = 0, gh = 0;
			bool smoothed = false;
			std::string note;
			std::vector<uint8_t> bytes;
		};

		P12Bytes ReadP12(World& w, Side& s, uint64_t seq, const G::ActiveRect& rect)
		{
			const VpSkeleton::AcquireResult r = s.Get(VpSkeleton::kP12LightLevel, seq, R::P12VariantFor(kW, kH, rect));
			const R::P12CropProduct* p = R::P12CropOf(r);
			Assert::IsNotNull(p, ExtendedRangeGpuProbe::ToWide("P12 crop: " + s.memo->LastCause(VpSkeleton::kP12LightLevel)).c_str());
			Assert::IsTrue(R::P12CropMatches(*p, rect), L"P12 crop: the product is for the asked rect");
			P12Bytes b;
			b.gw = p->gw;
			b.gh = p->gh;
			b.smoothed = p->smoothed;
			b.note = p->note;
			b.bytes = RawBytes(w.gpu, p->light);
			return b;
		}

		// ---- P-REPAIR B2 (prepair-b2-spec.md s4) -------------------------------------------------------------------------------
		uint32_t MixB2(uint32_t v)
		{
			v ^= v >> 16;
			v *= 0x7feb352du;
			v ^= v >> 15;
			v *= 0x846ca68bu;
			v ^= v >> 16;
			return v;
		}

		// A pw x ph plane whose content is a function of (x, y - y0) only: the picture rows [y0, y0 + picH) and the bars around
		// them, so two placements at origins y0 and y0' are the same image translated (the bars absorb the shift). Picture law
		// (s4): hashed grain whose amplitude (2, 6 or 18 codes) changes every 16 rect-relative px, so neighbouring P10 blocks
		// differ in N by >= 2x and any block misindex shows; a slow ramp and a fine texture. Bars: a strong 4 px checker
		// (codes 8 / 1000, hashed jitter), so a bar read leaking into the picture shows.
		std::vector<int> PlacedCodes(int pw, int ph, int y0, int picH, uint32_t seed)
		{
			// Monotonic 12-column grain amplitude staircase (~2.4x variance step per column) paired with a smooth
			// linear luma ramp (2 columns per 128-code NLF bin across bins 1..6 -> >= 14 blocks/bin >= levelMinBlocks=8)
			// so neither the 5x5 block NMIN nor the per-bin NLF cap flattens adjacent blocks, with zero clipping in [4, 1019].
			static const double kAmp[12] = { 1.6, 2.5, 3.9, 6.0, 9.3, 14.4, 22.3, 34.6, 53.6, 83.0, 115.0, 115.0 };
			std::vector<int> c(static_cast<size_t>(pw) * ph);
			for (int y = 0; y < ph; ++y)
				for (int x = 0; x < pw; ++x)
				{
					const int r = y - y0;
					const uint32_t h = MixB2(static_cast<uint32_t>(x) * 73856093u ^ static_cast<uint32_t>(r + 4096) * 19349663u ^ seed);
					double v;
					if (r >= 0 && r < picH)
					{
						const int col = (std::min)(x / 16, 11);
						const double amp = kAmp[col];
						const double noise = ((h & 0xFFFFu) / 65535.0 * 2.0 - 1.0) * amp;
						v = 136.0 + 4.0 * static_cast<double>(x) + 2.0 * std::sin(static_cast<double>(r) * 0.13) + noise;
					}
					else
						v = (((x / 4) + ((r + 4096) / 4)) & 1) ? 1000.0 + static_cast<int>(h % 7u) - 3 : 8.0 + static_cast<int>(h % 7u);
					c[static_cast<size_t>(y) * pw + x] = (std::max)(4, (std::min)(1019, static_cast<int>(std::lround(v))));
				}
			return c;
		}

		G::ActiveRect RowsRect(int pw, int y0, int picH)
		{
			G::ActiveRect r;
			r.x0 = 0;
			r.y0 = y0;
			r.x1 = pw;
			r.y1 = y0 + picH;
			return r;
		}

		// The P10 crop Frame of `rect` as the P11 crop owner asks it (GrainSplit::Gpu::VariantFor at ScaleForHeight, 10 bits): its
		// block grid and the rgba32f block texels (the blocks texture may be reserved larger than bw x bh: row stride = its width).
		struct P10Blocks
		{
			int bw = 0, bh = 0, B = 0, stride = 0;
			std::vector<float> v;
			const float* At(int i, int j) const { return &v[(static_cast<size_t>(j) * stride + i) * 4u]; }
		};

		P10Blocks ReadP10(World& w, Side& s, uint64_t seq, const G::ActiveRect& rect, int pw, int ph)
		{
			const VK key = G::VariantFor(pw, ph, GrainSplit::LevelGpu::ScaleForHeight(ph), 10, rect);
			const VpSkeleton::AcquireResult r = s.Get(VpSkeleton::kP10GrainSplit, seq, key);
			const G::Frame* f = G::FrameOf(r);
			Assert::IsNotNull(f, ExtendedRangeGpuProbe::ToWide("P10 crop: " + s.memo->LastCause(VpSkeleton::kP10GrainSplit)).c_str());
			Assert::IsTrue(SameRect(f->active, rect), L"P10 crop: the Frame is stamped with the asked rect");
			Assert::IsTrue(f->blocks != nullptr && f->blocks->params.format != nullptr && f->blocks->params.format->texel_size == 16
				&& f->blocks->params.format->num_components == 4, L"P10 crop: rgba32f blocks");
			Assert::IsTrue(f->blocks->params.w >= f->bw && f->blocks->params.h >= f->bh, L"P10 crop: the blocks texture holds the grid");
			P10Blocks b;
			b.bw = f->bw;
			b.bh = f->bh;
			b.B = f->B;
			b.stride = f->blocks->params.w;
			const std::vector<uint8_t> bytes = RawBytes(w.gpu, f->blocks);
			b.v.resize(bytes.size() / sizeof(float));
			std::memcpy(b.v.data(), bytes.data(), b.v.size() * sizeof(float));
			return b;
		}

		bool SameBits(float a, float b) { return std::memcmp(&a, &b, sizeof(float)) == 0; }

		// One placement of the B2 picture on its own side (fresh owners: P13, half, P10, P11 / P12 crop) and its products.
		struct B2Placement
		{
			RegionSide side;
			G::ActiveRect rect;
			P10Blocks p10;
			P11Bytes p11;
		};

		void Place(World& w, B2Placement& pl, int pw, int ph, int y0, int picH, uint64_t seq)
		{
			pl.rect = RowsRect(pw, y0, picH);
			pl.side.Init(w, true, pw, ph);
			pl.side.side->Offer(w.FrameOf(seq, PlacedCodes(pw, ph, y0, picH, 0xB2u), pw, ph, pl.rect));
			pl.p11 = ReadP11(w, *pl.side.side, seq, pl.rect, pw, ph);
			pl.p10 = ReadP10(w, *pl.side.side, seq, pl.rect, pw, ph);
		}

		// Records every fallback call the entrance segment makes (DebandExtraProductsTests' RecordingEntranceHost).
		class RecordingEntranceHost final : public EntranceSegment::Host
		{
		public:
			pl_gpu gpu = nullptr;
			pl_dispatch dispatch = nullptr;
			struct Call
			{
				std::string id, text;
				bool engaged = false;
			};
			std::vector<Call> calls;
			RecordingEntranceHost(pl_gpu g, pl_dispatch d) : gpu(g), dispatch(d) {}
			pl_gpu Gpu() const override { return gpu; }
			pl_dispatch Dispatch() override { return dispatch; }
			void EngageFallback(const std::string& id, const std::string& text) override { calls.push_back({ id, text, true }); }
			void ReleaseFallback(const std::string& id) override { calls.push_back({ id, std::string(), false }); }
			bool FieldAhead(uint64_t, uint64_t, std::string& why) override
			{
				why = "not estimated (test)";
				return false;
			}
			Field FieldOf(uint64_t) const override { return Field(); }
			NextUpload Next() const override { return NextUpload(); }
			const Call* Last(const std::string& id) const
			{
				for (size_t i = calls.size(); i > 0; --i)
					if (calls[i - 1].id == id)
						return &calls[i - 1];
				return nullptr;
			}
			bool Engaged(const std::string& id) const
			{
				const Call* c = Last(id);
				return c != nullptr && c->engaged;
			}
		};

		// The entrance segment with only repair.deband on, its debander reading `memo` for `seq` (DebandExtraProductsTests' binding).
		struct DebandSegment
		{
			PipelineSlots::Registry slots;
			bool entranceOnce = true;
			double factor = 1.0, factorX = 1.0, fromFactor = 1.0, fromFactorX = 1.0, debandThreshold = DebandRun::Threshold();
			VpDebander::Params debandParams;
			DetailPulse::Params pulseParams;
			TextureRestore::Params restoreParams;
			bool pulseRuns = false, restoreRuns = false;
			std::string pulseInactive, restoreInactive;
			uint64_t pulseAhead = 0;
			VpDebander::Module debander;
			EntranceSegment::Bindings Bind(VpSkeleton::SkeletonMemo* memo, uint64_t seq)
			{
				slots.SetComponent(PipelineSlots::Id::RepairDeband, true);
				slots.SetEnabled(PipelineSlots::Id::RepairDeband, true);
				debandParams.thresholdCodes = DebandRun::Threshold();
				debandParams.colorDepth = 10;
				debandParams.radiusScale = 1.0;
				debandParams.grainGuard = true;
				debandParams.grainSplit = true;
				debandParams.sequence = seq;
				debandParams.memo = memo;
				EntranceSegment::Bindings b{};
				b.debander = &debander;
				b.slots = &slots;
				b.entranceOnceSetting = &entranceOnce;
				b.rebaseFactor = &factor;
				b.rebaseFactorX = &factorX;
				b.rebaseFromFactor = &fromFactor;
				b.rebaseFromFactorX = &fromFactorX;
				b.debandThreshold = &debandThreshold;
				b.vpDebandParams = &debandParams;
				b.detailPulseParams = &pulseParams;
				b.textureRestoreParams = &restoreParams;
				b.detailPulseRuns = &pulseRuns;
				b.textureRestoreRuns = &restoreRuns;
				b.detailPulseInactive = &pulseInactive;
				b.textureRestoreInactive = &restoreInactive;
				b.detailPulseAheadSequence = &pulseAhead;
				return b;
			}
		};

		struct EntranceCropSnapshot
		{
			std::string cropNote;
			bool cropBandsMissing = false;
		};

		// One main-path entrance run of `frame` (frame `seq`, next `seq + 1`) on a fresh segment; captures crop latches before Release().
		EntranceCropSnapshot RunEntrance(World& w, RecordingEntranceHost& host, DebandSegment& ds, Side& s, const pl_frame& frame, uint64_t seq)
		{
			EntranceSegment::Segment segment(host, ds.Bind(s.memo.get(), seq));
			const EntranceSegment::OwnedEntrance* a = segment.ProcessedA(frame, seq, seq + 1, nullptr);
			Assert::IsNotNull(a, L"the entrance processed the main frame");
			EntranceCropSnapshot snap;
			snap.cropNote = ds.debander.LastCropProductNote();
			snap.cropBandsMissing = ds.debander.LastCropBandsMissing();
			segment.ReleaseDevice(w.gpu);
			ds.debander.Release(w.gpu);
			return snap;
		}

		std::string CropPrefix(const G::ActiveRect& r, int block)
		{
			return "P11 crop rect (" + std::to_string(r.x0) + "," + std::to_string(r.y0) + ")-(" + std::to_string(r.x1) + ","
				+ std::to_string(r.y1) + ") block " + std::to_string(block) + ": ";
		}

		// P-REPAIR M3 (C4) note grammar: "<prefix>grain-split bands from the P10 crop blocks of this rect (rect-anchored lattice,
		// P10 edge <N>); default display facts ..." with bands, "<prefix>no grain-split bands for the crop grid (<why>); default
		// display facts ..." without.
		const char* const kBandsLead = "grain-split bands from the P10 crop blocks of this rect (rect-anchored lattice, P10 edge ";
		const char* const kNoBandsLead = "no grain-split bands for the crop grid (";
		const char* const kNoteTail = "); default display facts for terms 3 zw / 4 z";

		bool EndsWith(const std::string& s, const std::string& tail)
		{
			return s.size() >= tail.size() && s.compare(s.size() - tail.size(), tail.size(), tail) == 0;
		}

		// `note` = prefix + lead + <something nonempty> + ...tail (the parenthesised part is not empty).
		bool NoteHasForm(const std::string& note, const std::string& prefix, const std::string& lead)
		{
			const std::string head = prefix + lead;
			return note.compare(0, head.size(), head) == 0 && EndsWith(note, kNoteTail)
				&& note.size() > head.size() + std::strlen(kNoteTail);
		}

		struct ScopedP12StatesCleanup
		{
			std::vector<const void*> hosts;
			void Add(const void* h) { if (h) hosts.push_back(h); }
			~ScopedP12StatesCleanup()
			{
				std::vector<R::P12CropDetail::HostState> extracted;
				{
					std::lock_guard<std::mutex> g(R::P12CropDetail::StateMutex());
					auto& states = R::P12CropDetail::States();
					for (const void* h : hosts)
					{
						auto it = states.find(h);
						if (it != states.end())
						{
							extracted.push_back(std::move(it->second));
							states.erase(it);
						}
					}
				}
			}
		};

		template <class T>
		struct ScopedKernelPtrRestore
		{
			T** slot = nullptr;
			T* saved = nullptr;
			ScopedKernelPtrRestore(T*& s, T* next) : slot(&s), saved(s) { s = next; }
			~ScopedKernelPtrRestore() { if (slot) *slot = saved; }
			ScopedKernelPtrRestore(const ScopedKernelPtrRestore&) = delete;
			ScopedKernelPtrRestore& operator=(const ScopedKernelPtrRestore&) = delete;
		};

		// E3b-L12 (AMENDMENT 3): one lifecycle `kind` for host H between frame A and the next frame B (consecutive seqs, one rect, B
		// lifted: without the event the one-pole continues). Host K sees the same frames and no event (control); F is fresh.
		void CheckLifecycleDropsTheP12Pole(RendererExtension::Lifecycle kind, const std::wstring& what)
		{
			World w;
			Assert::IsTrue(w.Create(), L"WARP device");
			LightRig light(w, true);
			RegionSide h, k, f;
			ScopedP12StatesCleanup p12Cleanup;
			for (RegionSide* s : { &h, &k, &f })
			{
				s->Init(w, false);
				p12Cleanup.Add(&s->side->hostTag);
			}
			const FrameTex& a = w.Frame(kSeqA, Bars::Flat);
			const FrameTex& b = w.Frame(kSeqB, Bars::Flat, kLift);
			const G::ActiveRect r = LetterboxRect();
			h.side->Offer(a);
			k.side->Offer(a);
			ReadP12(w, *h.side, kSeqA, r);
			ReadP12(w, *k.side, kSeqA, r);
			NotifyLifecycle(&h.side->hostTag, kind, w.gpu);
			for (RegionSide* s : { &h, &k, &f })
				s->side->Offer(b);
			const P12Bytes hb = ReadP12(w, *h.side, kSeqB, r);
			const P12Bytes kb = ReadP12(w, *k.side, kSeqB, r);
			const P12Bytes fb = ReadP12(w, *f.side, kSeqB, r);
			Assert::IsFalse(hb.smoothed, (what + L": H's next crop is not smoothed (its state was dropped)").c_str());
			Assert::IsTrue(hb.bytes == fb.bytes, (what + L": H's next crop equals a fresh owner's byte for byte").c_str());
			Assert::IsTrue(kb.smoothed, (what + L": another host is unaffected (its pole continues)").c_str());
			Assert::IsFalse(kb.bytes == fb.bytes, (what + L" control: the continued pole is observable (K differs from a fresh owner)").c_str());
			// Tidy: no host's state outlives this device.
			for (RegionSide* s : { &h, &k, &f })
				NotifyLifecycle(&s->side->hostTag, RendererExtension::Lifecycle::Shutdown, w.gpu);
		}
	}

	TEST_CLASS(RegionCropOwnerE3bTests)
	{
	public:
		TEST_METHOD(P11AndP12KeyBuildersDropAFullRectAndCarryTheCropRect)
		{
			// E3b-K11 (no device).
			const G::ActiveRect zeros{};
			const G::ActiveRect full{ 0, 0, kW, kH };
			const G::ActiveRect r = LetterboxRect();
			const G::ActiveRect inset{ 8, 20, 200, 100 };
			const VK p11Full = R::P11VariantFor(kW, kH, zeros);
			const VK p12Full = R::P12VariantFor(kW, kH, zeros);
			Assert::IsTrue(!p11Full.HasCrop() && NoCropFields(p11Full), L"P11: zeros add no crop axis");
			Assert::IsTrue(!p12Full.HasCrop() && NoCropFields(p12Full), L"P12: zeros add no crop axis");
			Assert::IsTrue(R::P11VariantFor(kW, kH, full) == p11Full, L"P11: (0, 0, w, h) is the plain key");
			Assert::IsTrue(R::P12VariantFor(kW, kH, full) == p12Full, L"P12: (0, 0, w, h) is the plain key");
			const VK p11Crop = R::P11VariantFor(kW, kH, r);
			const VK p12Crop = R::P12VariantFor(kW, kH, r);
			Assert::IsTrue(p11Crop.HasCrop() && CropIs(p11Crop, 0, kBar, kW, kH - 2 * kBar), L"P11: crop fields == rect");
			Assert::IsTrue(p12Crop.HasCrop() && CropIs(p12Crop, 0, kBar, kW, kH - 2 * kBar), L"P12: crop fields == rect");
			Assert::IsFalse(p11Crop == p11Full, L"P11 control: the crop key is another spot");
			Assert::IsFalse(p12Crop == p12Full, L"P12 control: the crop key is another spot");
			Assert::IsTrue(CropIs(R::P11VariantFor(kW, kH, inset), 8, 20, 192, 80), L"P11: a rect off the origin");
			Assert::IsTrue(CropIs(R::P12VariantFor(kW, kH, inset), 8, 20, 192, 80), L"P12: a rect off the origin");
			Assert::IsTrue(SameRect(G::RectOfKey(p11Crop, kW, kH), r) && SameRect(G::RectOfKey(p12Crop, kW, kH), r), L"RectOfKey inverts both");
			Assert::IsTrue(SameRect(G::RectOfKey(p11Full, kW, kH), zeros), L"RectOfKey: no crop -> zeros");
			VK applied;
			G::ApplyRectToKey(applied, inset, kW, kH);
			Assert::IsTrue(CropIs(applied, 8, 20, 192, 80) && SameRect(G::RectOfKey(applied, kW, kH), inset), L"ApplyRectToKey writes the rect exactly");
			VK appliedFull;
			G::ApplyRectToKey(appliedFull, full, kW, kH);
			Assert::IsTrue(!appliedFull.HasCrop() && NoCropFields(appliedFull), L"ApplyRectToKey: a full rect writes no crop");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(P11AndP12CropVariantsAreRectAnchoredCarryBandsReadNothingOutsideAndAreComputedOnce)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(P11AndP12CropVariantsAreRectAnchoredCarryBandsReadNothingOutsideAndAreComputedOnce)
		{
			// E3b-P11. Memos with fresh owners (no temporal state of one reaches another) see the same picture under the same seq:
			// flat bars on X and N (N: no P10 owner, the bands control), noisy bars on Y. Exactness claims on the block-aligned
			// letterbox rect (origin kBar, a multiple of B); the off-lattice rect pins the grid anchoring and the note only.
			World w;
			Assert::IsTrue(w.Create(), L"WARP device");
			LightRig light(w);
			RegionSide x, y, n;
			ScopedP12StatesCleanup p12Cleanup;
			x.Init(w);
			y.Init(w);
			n.Init(w, false);
			for (RegionSide* s : { &x, &y, &n })
				p12Cleanup.Add(&s->side->hostTag);
			x.side->Offer(w.Frame(kSeqA, Bars::Flat));
			y.side->Offer(w.Frame(kSeqA, Bars::Noisy));
			n.side->Offer(w.Frame(kSeqA, Bars::Flat));
			const int B = BlockEdge();
			const G::ActiveRect r = LetterboxRect();
			const G::ActiveRect odd = OddRect();
			Assert::IsTrue(r.y0 % B == 0 && odd.y0 % B != 0, L"precondition: one rect origin on the block lattice, one off it");
			const RegionEvidence::Grid frameGrid = RegionEvidence::MakeGrid(kW, kH, B);
			Assert::IsTrue(frameGrid.gh != CellsOf(odd.y1 - odd.y0), L"precondition: the frame grid and the rect grid differ");

			const P11Bytes a = ReadP11(w, *x.side, kSeqA, r);
			Assert::IsTrue(a.gw == CellsOf(kW) && a.gh == CellsOf(r.y1 - r.y0), L"P11 grid = the rect's cells");
			int notInPic = 0;
			for (size_t c = 0; c < a.s4.size(); c += 4)
				notInPic += a.s4[c] != 1.0f ? 1 : 0;
			Assert::AreEqual(0, notInPic, L"re_s4 in_pic = 1 on every cell (no cell outside the rect exists)");
			// E3b-2: the grain-split bands of the same rect are bound (the P10 crop blocks).
			Assert::IsTrue(a.bands, ExtendedRangeGpuProbe::ToWide("P11 crop carries grain-split bands: " + a.note).c_str());
			Assert::IsTrue(a.bandTextures, L"BandTexturesOf hands the readers the band terms");
			Assert::AreEqual(0, a.NoBandCells(), L"re_s4.w carries the band on every cell (no -1 'no bands' marker)");
			Assert::AreEqual(uint64_t(1), x.side->p10.Computes(), L"the bands are the P10 crop blocks of this rect (one P10 compute)");
			// Negative control: without a P10 owner the product says so and term 4 w carries the -1 marker.
			const P11Bytes nb = ReadP11(w, *n.side, kSeqA, r);
			Assert::IsFalse(nb.bands || nb.bandTextures, L"control: no P10 owner -> no bands");
			Assert::IsFalse(nb.note.empty(), L"control: the missing bands are visible on the product");
			Assert::AreEqual(nb.Cells(), nb.NoBandCells(), L"control: without bands every cell carries w = -1 (the marker is observable)");
			Assert::IsFalse(nb.s2 == a.s2, L"control: the bands change re_s2");
			Assert::IsFalse(nb.note == a.note, L"control: the note tells the two apart");

			// Off the block lattice: the grid is rect-anchored (ceil). P-REPAIR B2: the P10 crop lattice is anchored at the rect
			// origin too, so an off-multiple origin carries the same exact bands and the same note as an aligned one.
			const P11Bytes o = ReadP11(w, *x.side, kSeqA, odd);
			Assert::IsTrue(o.gw == CellsOf(kW) && o.gh == CellsOf(odd.y1 - odd.y0), L"P11 grid = ceil(rectW / B) x ceil(rectH / B)");
			Assert::IsTrue(o.bands && o.bandTextures, ExtendedRangeGpuProbe::ToWide("an off-multiple origin carries bands: " + o.note).c_str());
			Assert::AreEqual(0, o.NoBandCells(), L"an off-multiple origin: re_s4.w carries the band on every cell");
			Assert::AreEqual(a.note, o.note, L"an off-multiple origin has the same note as an aligned one (exact bands)");
			Assert::IsTrue(o.note.find("rect-anchored lattice") != std::string::npos,
				ExtendedRangeGpuProbe::ToWide("the note says the lattice: " + o.note).c_str());

			const uint64_t p11Fills = x.side->Fills(VpSkeleton::kP11RegionBlockStats);
			const uint64_t p10Computes = x.side->p10.Computes();
			const P11Bytes again = ReadP11(w, *x.side, kSeqA, r);
			Assert::AreEqual(p11Fills, x.side->Fills(VpSkeleton::kP11RegionBlockStats), L"P11 compute-once per (frame, rect)");
			Assert::AreEqual(p10Computes, x.side->p10.Computes(), L"P10 crop compute-once");
			Assert::IsTrue(again.s2 == a.s2, L"the same product");

			const P11Bytes b = ReadP11(w, *y.side, kSeqA, r);
			Assert::IsTrue(b.s2 == a.s2 && b.s4 == a.s4, L"P11: perturbed bars leave the crop product unchanged");
			// Negative control: a rect reaching 8 rows into the bars (still a crop, still aligned) sees the perturbation.
			const G::ActiveRect reach{ 0, kBar - 8, kW, kH - kBar + 8 };
			const P11Bytes ra = ReadP11(w, *x.side, kSeqA, reach);
			const P11Bytes rb = ReadP11(w, *y.side, kSeqA, reach);
			Assert::IsFalse(ra.s2 == rb.s2 && ra.s4 == rb.s4, L"control: a P11 whose rect includes bar rows sees the bars");
			Assert::AreEqual(p11Fills + 1, x.side->Fills(VpSkeleton::kP11RegionBlockStats), L"control: another rect is one more P11 fill");

			// P12 from the same rect's P11: no second P11, rect-anchored, bar-blind, compute-once.
			const uint64_t p11Before = x.side->Fills(VpSkeleton::kP11RegionBlockStats);
			const P12Bytes la = ReadP12(w, *x.side, kSeqA, r);
			Assert::AreEqual(p11Before, x.side->Fills(VpSkeleton::kP11RegionBlockStats), L"P12 reuses the crop P11 of its rect");
			Assert::IsTrue(la.gw == a.gw && la.gh == a.gh, L"P12 grid = the rect-anchored P11 grid");
			const uint64_t p12Fills = x.side->Fills(VpSkeleton::kP12LightLevel);
			ReadP12(w, *x.side, kSeqA, r);
			Assert::AreEqual(p12Fills, x.side->Fills(VpSkeleton::kP12LightLevel), L"P12 compute-once per (frame, rect)");
			const P12Bytes lb = ReadP12(w, *y.side, kSeqA, r);
			Assert::IsTrue(la.bytes == lb.bytes, L"P12: perturbed bars leave the crop product unchanged");
			const P12Bytes lra = ReadP12(w, *x.side, kSeqA, reach);
			const P12Bytes lrb = ReadP12(w, *y.side, kSeqA, reach);
			Assert::IsFalse(lra.bytes == lrb.bytes, L"control: a P12 whose rect includes bar rows sees the bars");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(DebanderAndDetailPulseTakeTheP11WithBandsAndP12CropVariantsOnALetterboxedFrame)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DebanderAndDetailPulseTakeTheP11WithBandsAndP12CropVariantsOnALetterboxedFrame)
		{
			// E3b-R11 (E3b-2: DetailPulse takes the P11 crop variant because it carries bands; the debander's JND takes P12 crop).
			World w;
			Assert::IsTrue(w.Create(), L"WARP device");
			LightRig light(w);
			RegionSide x;
			ScopedP12StatesCleanup p12Cleanup;
			x.Init(w);
			p12Cleanup.Add(&x.side->hostTag);
			x.side->ServeEdgeMap();
			x.side->ServeBandMemo();
			const FrameTex& a = w.Frame(kSeqA, Bars::Flat);
			x.side->Offer(a);
			DebandRun d(w.gpu);
			const std::vector<double> out = d.Apply(w, *x.side, Letterboxed(a.luma), kSeqA);
			Assert::AreEqual(1ull, d.mod.GrainGuardHits(), ExtendedRangeGpuProbe::ToWide("P10 + P11: " + d.mod.LastGrainGuardFallback()).c_str());
			Assert::AreEqual(1ull, d.mod.JndHits(), ExtendedRangeGpuProbe::ToWide("P12: " + d.mod.LastJndFallback()).c_str());
			Assert::AreEqual(1ull, d.mod.EdgeMapHits(), ExtendedRangeGpuProbe::ToWide("kEdgeMap: " + d.mod.LastEdgeMapFallback()).c_str());
			Assert::AreEqual(0, BarChanges(out, a.codes), L"debander: bars byte-exact");
			const uint64_t p11Fills = x.side->Fills(VpSkeleton::kP11RegionBlockStats);
			Assert::AreEqual(uint64_t(1), p11Fills, L"one P11 crop fill for the debander (its P12 reuses it)");
			Assert::AreEqual(uint64_t(1), x.side->Fills(VpSkeleton::kP12LightLevel), L"one P12 crop fill for the debander's JND");
			const P12Bytes jnd = ReadP12(w, *x.side, kSeqA, LetterboxRect());
			Assert::AreEqual(uint64_t(1), x.side->Fills(VpSkeleton::kP12LightLevel), L"the JND's P12 WAS the letterbox crop variant");
			Assert::IsTrue(jnd.gw == CellsOf(kW) && jnd.gh == CellsOf(kH - 2 * kBar), L"the JND's P12 is rect-anchored");

			PulseRun p(w.gpu);
			const std::vector<double> pulse = p.Apply(w, *x.side, a.luma, kSeqA, true);
			Assert::AreEqual(1ull, p.mod.P11EnergyHits(), ExtendedRangeGpuProbe::ToWide("pulse P11: " + p.mod.LastP11EnergyFallback()).c_str());
			Assert::AreEqual(p11Fills, x.side->Fills(VpSkeleton::kP11RegionBlockStats), L"compute-once: the pulse reuses the debander's P11");
			Assert::AreEqual(0, BarChanges(pulse, a.codes), L"pulse: bars as the source");
			const P11Bytes used = ReadP11(w, *x.side, kSeqA, LetterboxRect());
			Assert::AreEqual(p11Fills, x.side->Fills(VpSkeleton::kP11RegionBlockStats), L"the readers' P11 WAS the letterbox crop variant");
			Assert::IsTrue(used.bands && used.bandTextures, L"the P11 the pulse read carries bands");
			// R-B2-g (M3): the success notes carry the rect, the P11 block edge and the products' own notes.
			const std::string prefix = CropPrefix(LetterboxRect(), used.block);
			Assert::AreEqual(BlockEdge(), used.block, L"the P11 crop block edge is BlockSizeFor(h)");
			Assert::AreEqual(prefix + used.note, p.mod.LastP11CropNote(), L"DetailPulse::LastP11CropNote = rect, block, the P11 note");
			Assert::AreEqual(prefix + used.note + "; P12 crop: " + jnd.note, d.mod.LastCropProductNote(),
				L"VpDebander::LastCropProductNote = rect, block, the P11 note; the P12 note");
			Assert::IsTrue(p.mod.LastP11CropNote().find("rect-anchored lattice") != std::string::npos, L"the pulse note says the lattice");
			// C4: the success note grammar (the status-line suffix's note), and no missing-bands fallback on a crop with bands.
			Assert::IsTrue(NoteHasForm(p.mod.LastP11CropNote(), prefix, kBandsLead),
				ExtendedRangeGpuProbe::ToWide("C4 pulse note form: " + p.mod.LastP11CropNote()).c_str());
			Assert::IsTrue(d.mod.LastCropProductNote().compare(0, prefix.size() + std::strlen(kBandsLead), prefix + kBandsLead) == 0
				&& d.mod.LastCropProductNote().find(std::string(kNoteTail) + "; P12 crop: ") != std::string::npos,
				ExtendedRangeGpuProbe::ToWide("C4 debander note form: " + d.mod.LastCropProductNote()).c_str());
			Assert::IsFalse(p.mod.LastP11CropBandsMissing(), L"C4: a crop with bands is not the pulse's missing-bands case");
			Assert::IsFalse(d.mod.LastCropBandsMissing(), L"C4: a crop with bands is not the debander's missing-bands case");
			ReadP11(w, *x.side, kSeqA, OddRect());
			Assert::AreEqual(p11Fills + 1, x.side->Fills(VpSkeleton::kP11RegionBlockStats), L"control: another rect is a new P11 fill");

			// Negative control: the same P11 crop owner without bands (no P10 owner) -> the pulse declines it visibly.
			RegionSide nb;
			nb.Init(w, false);
			p12Cleanup.Add(&nb.side->hostTag);
			nb.side->Offer(a);
			PulseRun q(w.gpu);
			q.Apply(w, *nb.side, a.luma, kSeqA, true);
			Assert::AreEqual(0ull, q.mod.P11EnergyHits(), L"control: a P11 crop product without bands is not used by the pulse");
			Assert::IsFalse(q.mod.LastP11EnergyFallback().empty(), L"control: that decline is visible");
			// C4: the no-bands crop is the pulse's missing-bands case; its note is the missing-bands note of the same rect.
			Assert::IsTrue(q.mod.LastP11CropBandsMissing(), L"C4 control: a P11 crop without bands sets LastP11CropBandsMissing");
			Assert::IsTrue(NoteHasForm(q.mod.LastP11CropNote(), CropPrefix(LetterboxRect(), BlockEdge()), kNoBandsLead),
				ExtendedRangeGpuProbe::ToWide("C4 control: the missing-bands note: " + q.mod.LastP11CropNote()).c_str());
			Assert::IsTrue(q.mod.LastP11CropNote().find("rect-anchored lattice") == std::string::npos,
				L"C4 control: the missing-bands note is not the success note");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(P12CropOnePoleContinuesOnTheSameRectAndResetsVisiblyOnARectChangeOrAGap)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(P12CropOnePoleContinuesOnTheSameRectAndResetsVisiblyOnARectChangeOrAGap)
		{
			// E3b-T12. Frame A, then frame B (the next frame) with the picture lifted kLift codes (another light level; bars
			// unchanged), then frame G after a gap. Four fresh owners (one host each): X (A, B, G on one rect), Y (A, then B under
			// another rect), FA / FB (B only, under each rect: no history).
			World w;
			Assert::IsTrue(w.Create(), L"WARP device");
			LightRig light(w);
			RegionSide x, y, fa, fb;
			ScopedP12StatesCleanup p12Cleanup;
			for (RegionSide* s : { &x, &y, &fa, &fb })
			{
				s->Init(w);
				p12Cleanup.Add(&s->side->hostTag);
			}
			const FrameTex& a = w.Frame(kSeqA, Bars::Flat);
			const FrameTex& b = w.Frame(kSeqB, Bars::Flat, kLift);
			const FrameTex& g = w.Frame(kSeqGap, Bars::Flat);
			for (RegionSide* s : { &x, &y, &fa, &fb })
			{
				s->side->Offer(a);
				s->side->Offer(b);
			}
			x.side->Offer(g);
			const G::ActiveRect r1 = LetterboxRect();
			const G::ActiveRect r2 = OddRect();
			const P12Bytes startX = ReadP12(w, *x.side, kSeqA, r1);
			ReadP12(w, *y.side, kSeqA, r1);
			const P12Bytes same = ReadP12(w, *x.side, kSeqB, r1);
			const P12Bytes moved = ReadP12(w, *y.side, kSeqB, r2);
			const P12Bytes freshSame = ReadP12(w, *fa.side, kSeqB, r1);
			const P12Bytes freshMoved = ReadP12(w, *fb.side, kSeqB, r2);

			// The same rect on the next frame continues the one-pole; it is observable (B differs from a fresh owner's B).
			Assert::IsFalse(startX.smoothed, L"the first frame of a rect is a start (not smoothed)");
			Assert::IsTrue(same.smoothed, L"same rect, next frame: the one-pole continues");
			Assert::IsFalse(same.bytes == freshSame.bytes, L"control: the P12 crop state is observable (A carried into B on one rect)");
			Assert::IsFalse(ShowsP12Reset(*x.side), L"control: a host whose pole continued shows no reset line");
			// A rect change resets it: not smoothed, nothing of the old rect remains, and the reset is a status line.
			Assert::IsFalse(moved.smoothed, L"a rect change resets the P12 crop one-pole");
			Assert::IsTrue(moved.bytes == freshMoved.bytes, L"after the reset nothing of the old rect's state remains");
			Assert::IsTrue(ShowsP12Reset(*y.side), L"the rect-change reset is on the Fallbacks status lines");
			// A frame gap on the same rect resets it too (visible).
			const P12Bytes gap = ReadP12(w, *x.side, kSeqGap, r1);
			Assert::IsFalse(gap.smoothed, L"a frame gap resets the P12 crop one-pole");
			Assert::IsTrue(ShowsP12Reset(*x.side), L"the frame-gap reset is on the Fallbacks status lines");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(P12CropStateIsDroppedAtGpuReleasedForThatHostOnly)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(P12CropStateIsDroppedAtGpuReleasedForThatHostOnly)
		{
			// E3b-L12 (AMENDMENT 3): P12CropModule::OnLifecycle through the hub erases the host's one-pole state at GpuReleased.
			CheckLifecycleDropsTheP12Pole(RendererExtension::Lifecycle::GpuReleased, L"GpuReleased");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(P12CropStateIsDroppedAtGpuCreatedForThatHostOnly)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(P12CropStateIsDroppedAtGpuCreatedForThatHostOnly)
		{
			// E3b-L12: the same at GpuCreated (a renderer may never have sent GpuReleased).
			CheckLifecycleDropsTheP12Pole(RendererExtension::Lifecycle::GpuCreated, L"GpuCreated");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(P12CropOnePoleResetsVisiblyWhenTheHostsGpuChanges)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(P12CropOnePoleResetsVisiblyWhenTheHostsGpuChanges)
		{
			// E3b-L12 (AMENDMENT 3, defence in depth): host H renders frame A on device 1, then the NEXT frame B on device 2 (a
			// renderer recreated at the same address without a lifecycle event: a second memo on device 2 under H's host). The
			// pole must not continue across devices and the reset is shown. Control: host C stays on device 1 and continues.
			World w2;
			Assert::IsTrue(w2.Create(), L"second WARP device");
			PreparedKernel kernel2(w2);
			World w;
			Assert::IsTrue(w.Create(), L"WARP device");
			Assert::IsTrue(w.gpu != w2.gpu, L"precondition: two devices");
			LightRig light(w, true);
			RegionSide h, c, h2;
			ScopedP12StatesCleanup p12Cleanup;
			h.Init(w, false);
			c.Init(w, false);
			h2.Init(w2, false);
			p12Cleanup.Add(&h.side->hostTag);
			p12Cleanup.Add(&c.side->hostTag);
			p12Cleanup.Add(&h2.side->hostTag);
			h2.side->memo->SetHost(&h.side->hostTag);
			const FrameTex& a = w.Frame(kSeqA, Bars::Flat);
			const FrameTex& b1 = w.Frame(kSeqB, Bars::Flat, kLift);
			const FrameTex& b2 = w2.Frame(kSeqB, Bars::Flat, kLift);
			const G::ActiveRect r = LetterboxRect();
			h.side->Offer(a);
			c.side->Offer(a);
			c.side->Offer(b1);
			ReadP12(w, *h.side, kSeqA, r);
			ReadP12(w, *c.side, kSeqA, r);
			const P12Bytes cb = ReadP12(w, *c.side, kSeqB, r);
			Assert::IsTrue(cb.smoothed, L"control: the same device on the next frame continues the pole");
			Assert::IsFalse(ShowsP12Reset(*c.side), L"control: no reset line on the host that continued");

			h.side->Offer(b2);   // H's P13 for frame B: device 2's luma (the host's source planes are keyed by the host)
			P12Bytes hb;
			{
				ScopedKernelPtrRestore<std::remove_pointer<decltype(light.demand->kernel)>::type> kernelGuard(light.demand->kernel, &kernel2.kernel);
				hb = ReadP12(w2, *h2.side, kSeqB, r);
			}
			Assert::IsFalse(hb.smoothed, L"another device on the same host: the pole does not continue");
			Assert::IsTrue(ShowsP12Reset(*h.side), L"the device-change reset is on the Fallbacks status lines (p12_crop_smoothing_reset)");
			// Tidy: no host's state outlives its device.
			for (RegionSide* s : { &h, &c })
				NotifyLifecycle(&s->side->hostTag, RendererExtension::Lifecycle::Shutdown, w.gpu);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(P11AndP12CropKeysAreNeverAnsweredByTheLaneSlot)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(P11AndP12CropKeysAreNeverAnsweredByTheLaneSlot)
		{
			// E3b-S11 (INTEGRATOR AMENDMENT 2: the served memo key IS the stamp of a one-producer crop product). The lane slot is
			// bound and answers P11 / P12 with its plain product; a crop key never reaches it, the owner serves it. Negative control:
			// the same lane slot answers the plain key.
			LaneStub lane;
			lane.watched = { VpSkeleton::kP11RegionBlockStats, VpSkeleton::kP12LightLevel };
			World w;
			Assert::IsTrue(w.Create(), L"WARP device");
			LightRig light(w);
			RegionSide x;
			ScopedP12StatesCleanup p12Cleanup;
			x.Init(w);
			p12Cleanup.Add(&x.side->hostTag);
			x.side->ServeEdgeMap();
			x.side->ServeBandMemo();
			const FrameTex& a = w.Frame(kSeqA, Bars::Flat);
			const FrameTex& b = w.Frame(kSeqB, Bars::Flat);
			x.side->Offer(a);
			x.side->Offer(b);
			lane.sentinel = a.half;
			lane.Bind(*x.side->memo);
			const G::ActiveRect r = LetterboxRect();

			const VpSkeleton::AcquireResult c11 = x.side->Get(VpSkeleton::kP11RegionBlockStats, kSeqA, R::P11VariantFor(kW, kH, r));
			Assert::IsTrue(c11.Ok() && c11.source == VpSkeleton::AcquireSource::Memo, L"P11: a crop key is served by the owner");
			Assert::IsTrue(R::P11CropOf(c11) != nullptr && R::P11CropMatches(*R::P11CropOf(c11), r), L"P11: the owner's product for the rect");
			const VpSkeleton::AcquireResult c12 = x.side->Get(VpSkeleton::kP12LightLevel, kSeqA, R::P12VariantFor(kW, kH, r));
			Assert::IsTrue(c12.Ok() && c12.source == VpSkeleton::AcquireSource::Memo, L"P12: a crop key is served by the owner");
			Assert::IsTrue(R::P12CropOf(c12) != nullptr && R::P12CropMatches(*R::P12CropOf(c12), r), L"P12: the owner's product for the rect");
			Assert::AreEqual(0, lane.Total(), L"the lane slot was never asked for a P11 / P12 crop key");
			// Negative control: the plain (default) keys ARE answered by the lane slot.
			const VpSkeleton::ProductId plainIds[] = { VpSkeleton::kP11RegionBlockStats, VpSkeleton::kP12LightLevel };
			for (const VpSkeleton::ProductId id : plainIds)
			{
				const VpSkeleton::AcquireResult pr = x.side->Get(id, kSeqA, VK{});
				Assert::IsTrue(pr.Ok() && pr.source == VpSkeleton::AcquireSource::LaneSlot && TexOf(pr) == a.half,
					L"control: the bound lane slot answers the plain key");
				Assert::AreEqual(1, lane.Asks(id), L"control: the lane slot is live for this product");
			}

			// Through the readers on a letterboxed frame: hits, and no P11 / P12 ask reaches the lane slot.
			lane.answer = false;
			lane.asks.clear();
			DebandRun d(w.gpu);
			d.Apply(w, *x.side, Letterboxed(b.luma), kSeqB);
			PulseRun p(w.gpu);
			p.Apply(w, *x.side, b.luma, kSeqB, true);
			Assert::AreEqual(1ull, d.mod.JndHits(), ExtendedRangeGpuProbe::ToWide("P12: " + d.mod.LastJndFallback()).c_str());
			Assert::AreEqual(1ull, d.mod.GrainGuardHits(), ExtendedRangeGpuProbe::ToWide("P10 + P11: " + d.mod.LastGrainGuardFallback()).c_str());
			Assert::AreEqual(1ull, p.mod.P11EnergyHits(), ExtendedRangeGpuProbe::ToWide("pulse P11: " + p.mod.LastP11EnergyFallback()).c_str());
			Assert::AreEqual(0, lane.Total(), L"letterboxed readers: no P11 / P12 ask reached the lane slot");
			// Control: an uncropped frame asks the plain P11 / P12, which the lane slot is asked for first.
			const FrameTex& u = w.Frame(kSeqPad, Bars::Flat);
			x.side->Offer(u);
			DebandRun du(w.gpu);
			du.Apply(w, *x.side, LumaFrame(u.luma), kSeqPad);
			Assert::IsTrue(lane.Total() >= 1, L"control: the uncropped debander asks the lane slot (the count is live)");
			Assert::IsTrue(du.mod.LastCropProductNote().empty(), L"M3: an uncropped debander run has no crop note");
			Assert::IsFalse(du.mod.LastCropBandsMissing(), L"C4: an uncropped debander run is not the missing-bands case");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(B2P10AndP11CropProductsAreTranslationInvariantAtOddOrigins)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(B2P10AndP11CropProductsAreTranslationInvariantAtOddOrigins)
		{
			// R-B2-b (+ the R-B2-a P11 half at 138 vs 128 with Bp = B). Each placement has its own fresh owners.
			struct Case { int pw, ph, y0a, y0b, picH; };
			const Case cases[] = { { kW, kH, kOddBar, kOddBar + 2, kH - 2 * kOddBar }, { kW, 768, 138, 128, 480 } };
			World w;
			Assert::IsTrue(w.Create(), L"WARP device");
			LightRig light(w);
			for (const Case& c : cases)
			{
				const std::wstring tag = L" [" + std::to_wstring(c.ph) + L" lines, origins " + std::to_wstring(c.y0a) + L" / "
					+ std::to_wstring(c.y0b) + L"]";
				Assert::IsTrue((c.y0a - c.y0b) % 2 == 0, (L"precondition: an even shift" + tag).c_str());
				B2Placement a, b;
				ScopedP12StatesCleanup p12Cleanup;
				Place(w, a, c.pw, c.ph, c.y0a, c.picH, kSeqA);
				Place(w, b, c.pw, c.ph, c.y0b, c.picH, kSeqA);
				p12Cleanup.Add(&a.side.side->hostTag);
				p12Cleanup.Add(&b.side.side->hostTag);
				const int B = a.p10.B, Bp = RegionEvidence::BlockSizeFor(c.ph);
				Assert::IsTrue(c.y0a % B != 0, (L"precondition: origin a is off the P10 plane lattice" + tag).c_str());
				Assert::IsTrue(B % Bp == 0 && b.p10.B == B, (L"precondition: P10 B is a multiple of the P11 block edge" + tag).c_str());
				// The P10 crop grid is the rect's: ceil(rectW / B) x ceil(rectH / B), for both placements.
				for (const B2Placement* pl : { &a, &b })
					Assert::IsTrue(pl->p10.bw == (c.pw + B - 1) / B && pl->p10.bh == (c.picH + B - 1) / B,
						(L"P10 crop grid = ceil(rect / B)" + tag).c_str());
				int blockDiffs = 0, strong = 0, pairs = 0;
				for (int j = 0; j < a.p10.bh; ++j)
					for (int i = 0; i < a.p10.bw; ++i)
					{
						for (int k = 0; k < 4; ++k)
							blockDiffs += SameBits(a.p10.At(i, j)[k], b.p10.At(i, j)[k]) ? 0 : 1;
						// Control (the input discriminates a misindex): neighbouring blocks differ in N by >= 2x.
						const float n0 = a.p10.At(i, j)[0];
						if (i + 1 < a.p10.bw)
						{
							const float n1 = a.p10.At(i + 1, j)[0];
							++pairs;
							strong += (std::max)(n0, n1) >= 2.0f * (std::min)(n0, n1) ? 1 : 0;
						}
						if (j + 1 < a.p10.bh)
						{
							const float n1 = a.p10.At(i, j + 1)[0];
							++pairs;
							strong += (std::max)(n0, n1) >= 2.0f * (std::min)(n0, n1) ? 1 : 0;
						}
					}
				Assert::AreEqual(0, blockDiffs, (L"P10 crop blocks equal (all four channels, 0 ULP)" + tag).c_str());
				Assert::IsTrue(pairs > 0 && 4 * strong >= pairs, (L"control: neighbouring P10 blocks differ in N by >= 2x on >= 1/4 of the pairs" + tag).c_str());
				// P11 crop: same grid, same re_s2 bytes, same re_s4.w, bands on every cell, the same lattice note.
				Assert::IsTrue(a.p11.gw == b.p11.gw && a.p11.gh == b.p11.gh && a.p11.gh == (c.picH + Bp - 1) / Bp,
					(L"P11 crop grid = ceil(rect / Bp)" + tag).c_str());
				Assert::IsTrue(a.p11.s2 == b.p11.s2, (L"P11 crop re_s2 equal (0 ULP)" + tag).c_str());
				int s4wDiffs = 0;
				for (size_t k = 3; k < a.p11.s4.size(); k += 4)
					s4wDiffs += SameBits(a.p11.s4[k], b.p11.s4[k]) ? 0 : 1;
				Assert::AreEqual(0, s4wDiffs, (L"P11 crop re_s4.w equal (0 ULP)" + tag).c_str());
				for (const B2Placement* pl : { &a, &b })
				{
					Assert::IsTrue(pl->p11.bands && pl->p11.bandTextures, ExtendedRangeGpuProbe::ToWide("bands: " + pl->p11.note).c_str());
					Assert::AreEqual(0, pl->p11.NoBandCells(), (L"re_s4.w carries the band on every cell" + tag).c_str());
					Assert::IsTrue(pl->p11.note.find("rect-anchored lattice, P10 edge " + std::to_string(B) + ")") != std::string::npos,
						ExtendedRangeGpuProbe::ToWide("the note says the lattice and the P10 edge: " + pl->p11.note).c_str());
				}
				Assert::AreEqual(a.p11.note, b.p11.note, (L"the same note at both origins" + tag).c_str());
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(B2P11CropBandsAreTheNestedP10CropBlocksOfTheSameRect)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(B2P11CropBandsAreTheNestedP10CropBlocksOfTheSameRect)
		{
			// R-B2-c: re_s2.xyz / re_s4.w of P11 crop cell blk == P10 crop block (blk * Bp) / B, swizzled .zwyx: (e1, e2, e3, N) of
			// the texel (N, e3, e1, e2). The 768-line case has Bp == B (a direct read), the 128-line odd origin Bp = 8, B = 16.
			struct Case { int pw, ph, y0, picH; };
			const Case cases[] = { { kW, kH, kOddBar, kH - 2 * kOddBar }, { kW, 768, 138, 480 } };
			World w;
			Assert::IsTrue(w.Create(), L"WARP device");
			LightRig light(w);
			for (const Case& c : cases)
			{
				const std::wstring tag = L" [" + std::to_wstring(c.ph) + L" lines, origin " + std::to_wstring(c.y0) + L"]";
				B2Placement a;
				ScopedP12StatesCleanup p12Cleanup;
				Place(w, a, c.pw, c.ph, c.y0, c.picH, kSeqA);
				p12Cleanup.Add(&a.side.side->hostTag);
				const int B = a.p10.B, Bp = a.p11.block;
				Assert::AreEqual(RegionEvidence::BlockSizeFor(c.ph), Bp, (L"the P11 block edge" + tag).c_str());
				Assert::IsTrue(B % Bp == 0, (L"precondition: nested lattices" + tag).c_str());
				Assert::IsTrue(a.p11.bands, ExtendedRangeGpuProbe::ToWide("bands: " + a.p11.note).c_str());
				const std::vector<float> s2 = FloatsOf(a.p11.s2);
				Assert::AreEqual(a.p11.s4.size(), s2.size(), L"re_s2 is rgba32f on the P11 grid");
				int wrong = 0, shiftedWrong = 0, shiftedCells = 0;
				for (int by = 0; by < a.p11.gh; ++by)
					for (int bx = 0; bx < a.p11.gw; ++bx)
					{
						const size_t cell = (static_cast<size_t>(by) * a.p11.gw + bx) * 4u;
						const int i = (std::min)((bx * Bp) / B, a.p10.bw - 1), j = (std::min)((by * Bp) / B, a.p10.bh - 1);
						const float* q = a.p10.At(i, j);
						const bool same = SameBits(s2[cell + 0], q[2]) && SameBits(s2[cell + 1], q[3]) && SameBits(s2[cell + 2], q[1])
							&& SameBits(a.p11.s4[cell + 3], q[0]);
						wrong += same ? 0 : 1;
						// Negative control: the next P10 block row (a one-block misindex) does not match.
						if (j + 1 < a.p10.bh)
						{
							const float* n = a.p10.At(i, j + 1);
							++shiftedCells;
							shiftedWrong += SameBits(s2[cell + 0], n[2]) && SameBits(a.p11.s4[cell + 3], n[0]) ? 0 : 1;
						}
					}
				Assert::AreEqual(0, wrong, (L"each P11 crop cell is the .zwyx copy of P10 crop block (blk * Bp) / B (0 ULP)" + tag).c_str());
				Assert::IsTrue(shiftedCells > 0 && 2 * shiftedWrong > shiftedCells,
					(L"control: the neighbouring P10 block row does not match most cells (a misindex is visible)" + tag).c_str());
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(B2M3EntranceEngagesTheDebandersCropIdOnlyWhenBandsAreMissing)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(B2M3EntranceEngagesTheDebandersCropIdOnlyWhenBandsAreMissing)
		{
			// R-B2-g (M3, host level; C4 engage rule): "product.debander.crop" is a fallback ONLY for a crop product read without
			// grain-split bands. (a) An ordinary letterboxed frame with bands: success note, the .crop id is NOT engaged.
			// (b) The same frame with no P10 owner (P11 crop without bands): LastCropBandsMissing, the .crop id is engaged with
			// FallbackCatalog::ProductFallback's reason (catalogue text + the missing-bands note). (c) Uncropped: not engaged.
			// (d) A decline (no crop products at all): the parent "product.debander" is engaged and the .crop id is not.
			World w;
			Assert::IsTrue(w.Create(), L"WARP device");
			LightRig light(w);
			RegionSide x;
			ScopedP12StatesCleanup p12Cleanup;
			x.Init(w);
			p12Cleanup.Add(&x.side->hostTag);
			x.side->ServeEdgeMap();
			x.side->ServeBandMemo();
			const FrameTex& a = w.Frame(kSeqA, Bars::Flat);
			x.side->Offer(a);
			const std::string prefix = CropPrefix(LetterboxRect(), BlockEdge());
			{
				RecordingEntranceHost host(w.gpu, w.dispatch);
				DebandSegment ds;
				const EntranceCropSnapshot snap = RunEntrance(w, host, ds, *x.side, Letterboxed(a.luma), kSeqA);
				const std::string note = snap.cropNote;
				Assert::IsTrue(note.find("rect-anchored lattice") != std::string::npos, ExtendedRangeGpuProbe::ToWide("the crop note: " + note).c_str());
				Assert::IsTrue(note.compare(0, prefix.size() + std::strlen(kBandsLead), prefix + kBandsLead) == 0,
					ExtendedRangeGpuProbe::ToWide("C4 success note form: " + note).c_str());
				Assert::IsFalse(snap.cropBandsMissing, L"bands: not the missing-bands case");
				Assert::IsFalse(host.Engaged("product.debander.crop"), L"bands: an ordinary letterboxed frame does not engage product.debander.crop");
			}
			{
				RegionSide nb;
				nb.Init(w, false);   // P11 / P12 crop owners without the P10 owner: the P11 crop product has bands == false
				ScopedP12StatesCleanup nbCleanup;
				nbCleanup.Add(&nb.side->hostTag);
				nb.side->ServeEdgeMap();
				nb.side->ServeBandMemo();
				nb.side->Offer(a);
				RecordingEntranceHost host(w.gpu, w.dispatch);
				DebandSegment ds;
				const EntranceCropSnapshot snap = RunEntrance(w, host, ds, *nb.side, Letterboxed(a.luma), kSeqA);
				Assert::IsTrue(snap.cropBandsMissing, L"no bands: LastCropBandsMissing");
				const std::string note = snap.cropNote;
				Assert::IsTrue(note.compare(0, prefix.size() + std::strlen(kNoBandsLead), prefix + kNoBandsLead) == 0
					&& note.find(kNoteTail) != std::string::npos,
					ExtendedRangeGpuProbe::ToWide("C4 missing-bands note form: " + note).c_str());
				const RecordingEntranceHost::Call* crop = host.Last("product.debander.crop");
				Assert::IsTrue(crop != nullptr && crop->engaged, L"no bands: product.debander.crop is engaged");
				const FallbackCatalog::Decision expect = FallbackCatalog::ProductFallback("product.debander.crop", note);
				Assert::AreEqual(expect.reason, crop->text, L"the entry is the catalogue text + the debander's crop note");
				const std::string lead = "debander reads a crop product without grain-split bands for the active picture: " + prefix + kNoBandsLead;
				Assert::IsTrue(crop->text.compare(0, lead.size(), lead) == 0,
					ExtendedRangeGpuProbe::ToWide("the catalogue sentence + the missing-bands note lead: " + crop->text).c_str());
			}
			{
				const FrameTex& u = w.Frame(kSeqPad, Bars::Flat);
				x.side->Offer(u);
				RecordingEntranceHost host(w.gpu, w.dispatch);
				DebandSegment ds;
				const EntranceCropSnapshot snap = RunEntrance(w, host, ds, *x.side, LumaFrame(u.luma), kSeqPad);
				Assert::IsTrue(snap.cropNote.empty(), L"uncropped: no crop note");
				Assert::IsFalse(snap.cropBandsMissing, L"uncropped: not the missing-bands case");
				Assert::IsFalse(host.Engaged("product.debander.crop"), L"uncropped: product.debander.crop is not engaged");
			}
			{
				Side& bare = w.AddSide();   // P13 only: no P10, no P11 / P12 crop owner
				bare.Offer(a);
				RecordingEntranceHost host(w.gpu, w.dispatch);
				DebandSegment ds;
				const EntranceCropSnapshot snap = RunEntrance(w, host, ds, bare, Letterboxed(a.luma), kSeqA);
				Assert::IsTrue(host.Engaged("product.debander"), L"decline: the parent product.debander is engaged (private path)");
				Assert::IsFalse(host.Engaged("product.debander.crop"), L"decline: product.debander.crop is not engaged");
				Assert::IsTrue(snap.cropNote.empty(), L"decline: no crop note");
				Assert::IsFalse(snap.cropBandsMissing, L"decline: no crop product read, not the missing-bands case");
			}
		}

		// CF-1132 #1: P12CropModule::OnLifecycle drops pinned per-host one-pole state immediately on
		// SettingsApplied with Original pathway (f.code != 0), while keeping it alive on f.code == 0
		// (negative control) and leaving other hosts untouched.
		BEGIN_TEST_METHOD_ATTRIBUTE(P12CropOriginalSettingsAppliedDropsHeldStateImmediately)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(P12CropOriginalSettingsAppliedDropsHeldStateImmediately)
		{
			struct HostStateCleanup
			{
				const void* hostA = nullptr;
				const void* hostB = nullptr;
				~HostStateCleanup()
				{
					std::lock_guard<std::mutex> g(R::P12CropDetail::StateMutex());
					if (hostA != nullptr)
						R::P12CropDetail::States().erase(hostA);
					if (hostB != nullptr)
						R::P12CropDetail::States().erase(hostB);
				}
			};

			int hostTag = 0;
			int otherHostTag = 0;
			HostStateCleanup cleanup;
			cleanup.hostA = &hostTag;
			cleanup.hostB = &otherHostTag;

			std::weak_ptr<R::P12CropDetail::Held> weakHost;
			std::weak_ptr<R::P12CropDetail::Held> weakOther;
			{
				std::shared_ptr<R::P12CropDetail::Held> heldHost = std::make_shared<R::P12CropDetail::Held>();
				std::shared_ptr<R::P12CropDetail::Held> heldOther = std::make_shared<R::P12CropDetail::Held>();
				weakHost = heldHost;
				weakOther = heldOther;
				std::lock_guard<std::mutex> g(R::P12CropDetail::StateMutex());
				R::P12CropDetail::HostState& stHost = R::P12CropDetail::States()[&hostTag];
				stHost.have = true;
				stHost.seq = 42u;
				stHost.prev = heldHost;
				R::P12CropDetail::HostState& stOther = R::P12CropDetail::States()[&otherHostTag];
				stOther.have = true;
				stOther.seq = 42u;
				stOther.prev = heldOther;
			}
			Assert::IsFalse(weakHost.expired(), L"setup: host prev is pinned solely by States()");
			Assert::IsFalse(weakOther.expired(), L"setup: other host prev is pinned solely by States()");

			R::P12CropModule module;

			// Negative control: SettingsApplied with code == 0 (VP-V pathway) MUST keep prev alive.
			RendererExtension::LifecycleFacts keepFacts;
			keepFacts.host = &hostTag;
			keepFacts.kind = RendererExtension::Lifecycle::SettingsApplied;
			keepFacts.code = 0;
			module.OnLifecycle(keepFacts);
			Assert::IsFalse(weakHost.expired(),
				L"negative control: SettingsApplied with code == 0 keeps P12 crop prev alive");
			{
				std::lock_guard<std::mutex> g(R::P12CropDetail::StateMutex());
				Assert::AreEqual(size_t(1), R::P12CropDetail::States().count(&hostTag),
					L"negative control: host state remains registered on code == 0");
			}

			// Null-host SettingsApplied with code == 1 must not touch any live host.
			RendererExtension::LifecycleFacts nullFacts;
			nullFacts.host = nullptr;
			nullFacts.kind = RendererExtension::Lifecycle::SettingsApplied;
			nullFacts.code = 1;
			module.OnLifecycle(nullFacts);
			Assert::IsFalse(weakHost.expired(), L"null host never drops a valid host state");

			// Original pathway: SettingsApplied with code == 1 MUST drop prev immediately.
			RendererExtension::LifecycleFacts origFacts;
			origFacts.host = &hostTag;
			origFacts.kind = RendererExtension::Lifecycle::SettingsApplied;
			origFacts.code = 1;
			module.OnLifecycle(origFacts);
			Assert::IsTrue(weakHost.expired(),
				L"CF-1132 #1: Original-pathway SettingsApplied (code != 0) must release prev immediately");
			Assert::IsFalse(weakOther.expired(),
				L"Original-pathway SettingsApplied on one host must not drop another host's prev");
			{
				std::lock_guard<std::mutex> g(R::P12CropDetail::StateMutex());
				Assert::AreEqual(size_t(0), R::P12CropDetail::States().count(&hostTag),
					L"CF-1132 #1: host entry must be erased from States() on Original SettingsApplied");
				Assert::AreEqual(size_t(1), R::P12CropDetail::States().count(&otherHostTag),
					L"other host entry must remain intact");
			}
		}

		// Deep-Dive 03b REG-02: P11CropFill derives re_transfer from facts->color.transfer (1 = PQ, 2 = HLG, 0 = SDR)
		// without changing held->product.note's grammar, so HDR PQ / HLG cropped P11 and P12 preserve exact luminance
		// and PQ surround levels instead of crushing >= 100-nit HDR highlights under SDR gamma.
		BEGIN_TEST_METHOD_ATTRIBUTE(HdrPqCropP11AndP12PreservePqSurroundLevel)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(HdrPqCropP11AndP12PreservePqSurroundLevel)
		{
			World w;
			Assert::IsTrue(w.Create(), L"WARP device");
			LightRig light(w);

			const G::ActiveRect r = LetterboxRect();
			std::vector<int> codes(static_cast<size_t>(kW) * kH, 64);
			for (int y = r.y0; y < r.y1; ++y)
				for (int x = r.x0; x < r.x1; ++x)
					codes[static_cast<size_t>(y) * kW + x] = 765;   // studio PQ code 765 -> (765 - 64) / 876 = 0.800228 PQ (~1558 nits)
			const FrameTex& f = w.FrameOf(kSeqA, codes, kW, kH, r);

			auto offerWithTransfer = [&](RegionSide& rs, enum pl_color_transfer trc) {
				rs.Init(w);
				Vpv::Capture::SourcePlaneSet set;
				set.seq = f.seq;
				set.planes = 1;
				set.tex[0] = f.luma;
				set.components[0] = 1;
				set.repr = LumaFrame(f.luma).repr;
				set.repr.sys = PL_COLOR_SYSTEM_BT_2020_NC;
				set.color.primaries = PL_COLOR_PRIM_BT_2020;
				set.color.transfer = trc;
				set.crop = { float(r.x0), float(r.y0), float(r.x1), float(r.y1) };
				set.sourceBits = 10;
				set.origin = "reg-02 hdr transfer test";
				Assert::IsTrue(Vpv::Capture::SourcePlanes::Offer(&rs.side->hostTag, set));
				rs.side->halves.emplace_back(f.seq, f.half);
			};

			RegionSide pqSide, hlgSide, sdrSide;
			ScopedP12StatesCleanup p12Cleanup;
			offerWithTransfer(pqSide, PL_COLOR_TRC_PQ);
			offerWithTransfer(hlgSide, PL_COLOR_TRC_HLG);
			offerWithTransfer(sdrSide, PL_COLOR_TRC_BT_1886);
			for (RegionSide* s : { &pqSide, &hlgSide, &sdrSide })
				p12Cleanup.Add(&s->side->hostTag);

			const VpSkeleton::AcquireResult r11Pq = pqSide.side->Get(VpSkeleton::kP11RegionBlockStats, kSeqA, R::P11VariantFor(kW, kH, r));
			const R::P11CropProduct* p11Pq = R::P11CropOf(r11Pq);
			Assert::IsNotNull(p11Pq);
			// Note-string invariant: exact C4 grammar preserved on HDR PQ.
			Assert::IsTrue(NoteHasForm(CropPrefix(r, p11Pq->block) + p11Pq->note, CropPrefix(r, p11Pq->block), kBandsLead),
				ExtendedRangeGpuProbe::ToWide("HDR PQ preserves C4 note grammar: " + p11Pq->note).c_str());

			const std::vector<float> s3Pq = FloatsOf(RawBytes(w.gpu, p11Pq->terms[3]));
			const float expectedPq = (765.0f - 64.0f) / 876.0f;
			Assert::IsTrue(s3Pq[2] > 1500.0f && s3Pq[2] < 1620.0f, L"REG-02: PQ code 765 decodes to ~1558 nits in re_s3.z");
			Assert::AreEqual(expectedPq, s3Pq[3], 1.5e-3f, L"REG-02: PQ code 765 preserves exact ST.2084 PQ ~0.8002 in re_s3.w");

			const P12Bytes p12Pq = ReadP12(w, *pqSide.side, kSeqA, r);
			const std::vector<float> l12Pq = FloatsOf(p12Pq.bytes);
			Assert::AreEqual(expectedPq, l12Pq[0], 1.5e-3f, L"REG-02: P12 J_surround preserves 0.8002 PQ surround level");
			Assert::AreEqual(expectedPq, l12Pq[1], 1.5e-3f, L"REG-02: P12 J_local preserves 0.8002 PQ local level");

			// HLG transfer == 2 check:
			const VpSkeleton::AcquireResult r11Hlg = hlgSide.side->Get(VpSkeleton::kP11RegionBlockStats, kSeqA, R::P11VariantFor(kW, kH, r));
			const R::P11CropProduct* p11Hlg = R::P11CropOf(r11Hlg);
			Assert::IsNotNull(p11Hlg);
			const std::vector<float> s3Hlg = FloatsOf(RawBytes(w.gpu, p11Hlg->terms[3]));
			Assert::IsTrue(s3Hlg[2] > 250.0f && s3Hlg[2] < 310.0f, L"REG-02: HLG code 765 decodes to ~277 nits in re_s3.z");
			Assert::AreEqual(0.6134f, s3Hlg[3], 3.0e-3f, L"REG-02: HLG code 765 maps to ~0.6134 PQ in re_s3.w");

			// Same-input negative control: SDR transfer == 0 (pre-fix hardcoded behaviour) crushes code 765 to ~58.6 nits / ~0.455 PQ.
			const VpSkeleton::AcquireResult r11Sdr = sdrSide.side->Get(VpSkeleton::kP11RegionBlockStats, kSeqA, R::P11VariantFor(kW, kH, r));
			const R::P11CropProduct* p11Sdr = R::P11CropOf(r11Sdr);
			Assert::IsNotNull(p11Sdr);
			const std::vector<float> s3Sdr = FloatsOf(RawBytes(w.gpu, p11Sdr->terms[3]));
			const P12Bytes p12Sdr = ReadP12(w, *sdrSide.side, kSeqA, r);
			const std::vector<float> l12Sdr = FloatsOf(p12Sdr.bytes);
			Assert::IsTrue(s3Sdr[2] < 65.0f && l12Pq[0] - l12Sdr[0] > 0.30f,
				L"negative control: hardcoded SDR transfer=0 crushes HDR PQ surround by >0.30 PQ units");
		}

		// Deep-Dive 03b REG-03: Concurrent P12 variants within the SAME frame seq (full + crop on stage 0, and
		// stage 0 + RebasedStage) maintain independent one-pole histories without thrashing or raising false
		// p12_crop_smoothing_reset lines, while a genuine frame-to-frame rect change still resets visibly.
		BEGIN_TEST_METHOD_ATTRIBUTE(ConcurrentSameFrameP12VariantsSmoothIndependentlyWhileSequentialRectChangeResets)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ConcurrentSameFrameP12VariantsSmoothIndependentlyWhileSequentialRectChangeResets)
		{
			World w;
			Assert::IsTrue(w.Create(), L"WARP device");
			LightRig light(w, true);

			struct CleanupGuard
			{
				std::vector<const void*> hosts;
				~CleanupGuard()
				{
					for (size_t i = 0; i < hosts.size(); ++i)
						VpRebase::OwnerFills::ClearRebasedPlanes(hosts[i]);
					std::lock_guard<std::mutex> g(R::P12CropDetail::StateMutex());
					for (size_t i = 0; i < hosts.size(); ++i)
						R::P12CropDetail::States().erase(hosts[i]);
				}
			} guard;

			RegionSide multi, freshFull, freshCrop, freshRebased, seqChange;
			for (RegionSide* s : { &multi, &freshFull, &freshCrop, &freshRebased, &seqChange })
			{
				s->Init(w, false);
				s->side->Register(VpSkeleton::kRebasedPlanes, VpRebase::OwnerFills::kUnit, VpRebase::OwnerFills::MakeP38OwnerFill());
				guard.hosts.push_back(&s->side->hostTag);
			}

			const FrameTex& a = w.Frame(kSeqA, Bars::Flat);
			const FrameTex& b = w.Frame(kSeqB, Bars::Flat, kLift);
			const int rw = kW / 2, rh = kH / 2;
			const G::ActiveRect rFull{ 0, 0, kW, kH };
			const G::ActiveRect rCrop = LetterboxRect();
			const G::ActiveRect rReb{ 0, kBar / 2, rw, rh - kBar / 2 };
			const uint8_t rebStage = VpRebase::OwnerFills::RebasedStage();

			for (RegionSide* s : { &multi, &freshFull, &freshCrop, &freshRebased, &seqChange })
			{
				s->side->Offer(a);
				s->side->Offer(b);
			}

			auto publishRebased = [](Side& s, uint64_t seq, pl_tex halfTex) {
				pl_frame rf = LumaFrame(halfTex);
				VpRebase::OwnerFills::NoteRebaseApply(&s.hostTag, 0);
				VpRebase::OwnerFills::PublishRebasedPlanes(&s.hostTag, seq, rf, 0, seq);
			};

			// Frame A on `multi`: acquire 3 concurrent P12 variants in the SAME frame (stage-0 full, stage-0 crop, RebasedStage crop).
			publishRebased(*multi.side, kSeqA, a.half);
			const VpSkeleton::AcquireResult aFull = multi.side->Get(VpSkeleton::kP12LightLevel, kSeqA, R::P12VariantFor(kW, kH));
			const VpSkeleton::AcquireResult aCrop = multi.side->Get(VpSkeleton::kP12LightLevel, kSeqA, R::P12VariantFor(kW, kH, rCrop));
			const VpSkeleton::AcquireResult aReb = multi.side->Get(VpSkeleton::kP12LightLevel, kSeqA, R::P12VariantFor(rw, rh, rReb, rebStage));
			Assert::IsTrue(R::P12CropOf(aFull) != nullptr && !R::P12CropOf(aFull)->smoothed, L"frame A full starts unsmoothed");
			Assert::IsTrue(R::P12CropOf(aCrop) != nullptr && !R::P12CropOf(aCrop)->smoothed, L"frame A crop starts unsmoothed");
			Assert::IsTrue(R::P12CropOf(aReb) != nullptr && !R::P12CropOf(aReb)->smoothed, L"frame A rebased starts unsmoothed");
			Assert::IsFalse(ShowsP12Reset(*multi.side), L"REG-03: concurrent same-frame variants on frame A trigger zero false reset");

			// Frame B on `multi`: all 3 concurrent variants must continue their own independent one-pole (smoothed == true, 0 resets).
			publishRebased(*multi.side, kSeqB, b.half);
			const VpSkeleton::AcquireResult bFull = multi.side->Get(VpSkeleton::kP12LightLevel, kSeqB, R::P12VariantFor(kW, kH));
			const VpSkeleton::AcquireResult bCrop = multi.side->Get(VpSkeleton::kP12LightLevel, kSeqB, R::P12VariantFor(kW, kH, rCrop));
			const VpSkeleton::AcquireResult bReb = multi.side->Get(VpSkeleton::kP12LightLevel, kSeqB, R::P12VariantFor(rw, rh, rReb, rebStage));
			Assert::IsTrue(R::P12CropOf(bFull) != nullptr && R::P12CropOf(bFull)->smoothed && R::P12CropMatches(*R::P12CropOf(bFull), rFull),
				L"REG-03: stage-0 full variant smoothed on frame B");
			Assert::IsTrue(R::P12CropOf(bCrop) != nullptr && R::P12CropOf(bCrop)->smoothed && R::P12CropMatches(*R::P12CropOf(bCrop), rCrop),
				L"REG-03: stage-0 crop variant smoothed on frame B");
			Assert::IsTrue(R::P12CropOf(bReb) != nullptr && R::P12CropOf(bReb)->smoothed && R::P12CropMatches(*R::P12CropOf(bReb), rReb),
				L"REG-03: RebasedStage crop variant smoothed on frame B");
			Assert::IsFalse(ShowsP12Reset(*multi.side), L"REG-03: zero reset line when all concurrent variants continue on frame B");

			// Observable smoothing check against fresh unsmoothed frame-B owners for each of the 3 variants:
			publishRebased(*freshRebased.side, kSeqB, b.half);
			const VpSkeleton::AcquireResult fFull = freshFull.side->Get(VpSkeleton::kP12LightLevel, kSeqB, R::P12VariantFor(kW, kH));
			const VpSkeleton::AcquireResult fCrop = freshCrop.side->Get(VpSkeleton::kP12LightLevel, kSeqB, R::P12VariantFor(kW, kH, rCrop));
			const VpSkeleton::AcquireResult fReb = freshRebased.side->Get(VpSkeleton::kP12LightLevel, kSeqB, R::P12VariantFor(rw, rh, rReb, rebStage));
			Assert::IsFalse(RawBytes(w.gpu, R::P12CropOf(bFull)->light) == RawBytes(w.gpu, R::P12CropOf(fFull)->light),
				L"REG-03: smoothed full variant carries frame-A history");
			Assert::IsFalse(RawBytes(w.gpu, R::P12CropOf(bCrop)->light) == RawBytes(w.gpu, R::P12CropOf(fCrop)->light),
				L"REG-03: smoothed crop variant carries frame-A history");
			Assert::IsFalse(RawBytes(w.gpu, R::P12CropOf(bReb)->light) == RawBytes(w.gpu, R::P12CropOf(fReb)->light),
				L"REG-03: smoothed RebasedStage variant carries frame-A history");

			// Sequential negative control: changing rect across frames (rCrop on frame A -> OddRect on frame B) still resets visibly.
			ReadP12(w, *seqChange.side, kSeqA, rCrop);
			const P12Bytes moved = ReadP12(w, *seqChange.side, kSeqB, OddRect());
			Assert::IsFalse(moved.smoothed, L"negative control: sequential frame-to-frame rect change resets smoothing");
			Assert::IsTrue(ShowsP12Reset(*seqChange.side), L"negative control: sequential rect change reports p12_crop_smoothing_reset");
		}

		// Deep-Dive 03b REG-04: P11CropFill serves PL_FMT_FLOAT rebased luma planes (including NaN/Inf texel sanitization),
		// R8_UNORM 8-bit luma planes, full-depth 16-bit UNORM luma planes, and full-range YCbCr luma planes onto the Q6
		// 10-bit studio code tap axis while still declining non-sampleable or out-of-range bit-layout planes visibly.
		BEGIN_TEST_METHOD_ATTRIBUTE(P11CropServesFloatRebasedAndR8AndFullRangeYCbCrPlanes)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(P11CropServesFloatRebasedAndR8AndFullRangeYCbCrPlanes)
		{
			World w;
			Assert::IsTrue(w.Create(), L"WARP device");

			struct ScopedTex
			{
				pl_gpu gpu = nullptr;
				pl_tex tex = nullptr;
				ScopedTex(pl_gpu g, pl_tex t) : gpu(g), tex(t) {}
				~ScopedTex() { if (gpu && tex) pl_tex_destroy(gpu, &tex); }
			};

			const G::ActiveRect r = LetterboxRect();

			// (a) PL_FMT_FLOAT (R32F) limited-range 10-bit luma at code 500/1023, plus a NaN pixel outside/inside check:
			pl_fmt r32f = pl_find_fmt(w.gpu, PL_FMT_FLOAT, 1, 32, 32, PL_FMT_CAP_SAMPLEABLE);
			Assert::IsNotNull(r32f, L"r32f sampleable format");
			std::vector<float> f32Data(static_cast<size_t>(kW) * kH, 500.0f / 1023.0f);
			uint32_t nanBits = 0x7fc00000u;
			float qnan = 0.0f;
			std::memcpy(&qnan, &nanBits, sizeof(float));
			f32Data[0] = qnan;   // bar NaN
			pl_tex_params fp{};
			fp.w = kW;
			fp.h = kH;
			fp.format = r32f;
			fp.sampleable = true;
			fp.initial_data = f32Data.data();
			ScopedTex f32Tex(w.gpu, pl_tex_create(w.gpu, &fp));
			Assert::IsNotNull(f32Tex.tex);

			// (b) R8_UNORM 8-bit luma at code 128/255 (limited range -> 128 * 4 = 512 Q6; full range -> 64 + 876 * 128/255 = 503.72 Q6):
			pl_fmt r8Fmt = pl_find_fmt(w.gpu, PL_FMT_UNORM, 1, 8, 8, PL_FMT_CAP_SAMPLEABLE);
			Assert::IsNotNull(r8Fmt, L"r8 sampleable format");
			std::vector<uint8_t> r8Data(static_cast<size_t>(kW) * kH, 128u);
			pl_tex_params r8p{};
			r8p.w = kW;
			r8p.h = kH;
			r8p.format = r8Fmt;
			r8p.sampleable = true;
			r8p.initial_data = r8Data.data();
			ScopedTex r8Tex(w.gpu, pl_tex_create(w.gpu, &r8p));
			Assert::IsNotNull(r8Tex.tex);

			// (c) Full-depth 16-bit UNORM limited-range luma (color_depth=16, sample_depth=16, bit_shift=0) at code 32000 -> 32000/64 = 500 Q6:
			pl_fmt r16Fmt = pl_find_named_fmt(w.gpu, "r16");
			Assert::IsNotNull(r16Fmt);
			std::vector<uint16_t> r16FullDepth(static_cast<size_t>(kW) * kH, 32000u);
			pl_tex_params r16p{};
			r16p.w = kW;
			r16p.h = kH;
			r16p.format = r16Fmt;
			r16p.sampleable = true;
			r16p.initial_data = r16FullDepth.data();
			ScopedTex r16Tex(w.gpu, pl_tex_create(w.gpu, &r16p));
			Assert::IsNotNull(r16Tex.tex);

			auto runMeanQ6 = [&](pl_tex tex, const pl_bit_encoding& bits, bool fullRange, uint64_t seq) -> float {
				RegionSide rs;
				rs.Init(w, false);
				ScopedP12StatesCleanup rsCleanup;
				rsCleanup.Add(&rs.side->hostTag);
				Vpv::Capture::SourcePlaneSet set;
				set.seq = seq;
				set.planes = 1;
				set.tex[0] = tex;
				set.components[0] = 1;
				set.repr.sys = PL_COLOR_SYSTEM_BT_709;
				set.repr.levels = fullRange ? PL_COLOR_LEVELS_FULL : PL_COLOR_LEVELS_LIMITED;
				set.repr.bits = bits;
				set.color = pl_color_space_bt709;
				set.crop = { float(r.x0), float(r.y0), float(r.x1), float(r.y1) };
				set.fullRange = fullRange;
				set.origin = "reg-04 ycbcr tap test";
				Assert::IsTrue(Vpv::Capture::SourcePlanes::Offer(&rs.side->hostTag, set));
				const VpSkeleton::AcquireResult res = rs.side->Get(VpSkeleton::kP11RegionBlockStats, seq, R::P11VariantFor(kW, kH, r));
				const R::P11CropProduct* prod = R::P11CropOf(res);
				Assert::IsNotNull(prod, ExtendedRangeGpuProbe::ToWide("REG-04 P11 decline: "
					+ rs.side->memo->LastCause(VpSkeleton::kP11RegionBlockStats)).c_str());
				const std::vector<float> s0 = FloatsOf(RawBytes(w.gpu, prod->terms[0]));
				for (size_t i = 0; i < s0.size(); ++i)
					Assert::IsTrue(std::isfinite(s0[i]), L"REG-04: all re_s0 values finite");
				return s0[0];
			};

			pl_bit_encoding bitsFloatDefault{};   // color_depth == 0 -> defaults to 10-bit axis on PL_FMT_FLOAT
			Assert::AreEqual(500.0f, runMeanQ6(f32Tex.tex, bitsFloatDefault, false, 9101u), 1e-3f,
				L"REG-04: R32F limited-range 10-bit luma maps 500/1023 -> exact 500.0 Q6 code");

			// NaN inside the active rect on R32F sanitizes cleanly to 0.0f without poisoning the block mean with NaN:
			std::vector<float> f32NanInside = f32Data;
			f32NanInside[static_cast<size_t>(r.y0) * kW + static_cast<size_t>(r.x0)] = qnan;
			pl_tex_params fpNan = fp;
			fpNan.initial_data = f32NanInside.data();
			ScopedTex f32NanInitTex(w.gpu, pl_tex_create(w.gpu, &fpNan));
			const float meanWithOneZero = (63.0f * 500.0f) / 64.0f;
			Assert::AreEqual(meanWithOneZero, runMeanQ6(f32NanInitTex.tex, bitsFloatDefault, false, 9102u), 1e-2f,
				L"REG-04: NaN float texel inside active block sanitizes to 0.0 code instead of poisoning block stats");

			pl_bit_encoding bits8{};
			bits8.sample_depth = 8;
			bits8.color_depth = 8;
			Assert::AreEqual(512.0f, runMeanQ6(r8Tex.tex, bits8, false, 9103u), 1e-3f,
				L"REG-04: R8_UNORM limited-range 8-bit code 128 maps to exact 512.0 Q6 code");
			const float expectedFull8 = std::floor((64.0f + 876.0f * (128.0f / 255.0f)) * 64.0f + 0.5f) / 64.0f;
			Assert::AreEqual(expectedFull8, runMeanQ6(r8Tex.tex, bits8, true, 9104u), 2e-2f,
				L"REG-04: R8_UNORM full-range 8-bit code 128 maps to studio 64 + 876*(128/255) Q6 code");

			pl_bit_encoding bits16{};
			bits16.sample_depth = 16;
			bits16.color_depth = 16;
			bits16.bit_shift = 0;
			Assert::AreEqual(500.0f, runMeanQ6(r16Tex.tex, bits16, false, 9105u), 1e-3f,
				L"REG-04: 16-bit full-depth R16_UNORM limited-range code 32000 maps to exact 500.0 Q6 code");

			// Mandatory negative control: invalid bit layout on UNORM (bit_shift 6 + color_depth 12 = 18 > 16) declines visibly.
			RegionSide badSide;
			badSide.Init(w, false);
			ScopedP12StatesCleanup badCleanup;
			badCleanup.Add(&badSide.side->hostTag);
			Vpv::Capture::SourcePlaneSet badSet;
			badSet.seq = 9106u;
			badSet.planes = 1;
			badSet.tex[0] = r16Tex.tex;
			badSet.components[0] = 1;
			badSet.repr.sys = PL_COLOR_SYSTEM_BT_709;
			badSet.repr.levels = PL_COLOR_LEVELS_LIMITED;
			badSet.repr.bits.sample_depth = 16;
			badSet.repr.bits.color_depth = 12;
			badSet.repr.bits.bit_shift = 6;
			badSet.color = pl_color_space_bt709;
			badSet.origin = "reg-04 invalid bit layout control";
			Assert::IsTrue(Vpv::Capture::SourcePlanes::Offer(&badSide.side->hostTag, badSet));
			const VpSkeleton::AcquireResult badRes = badSide.side->Get(VpSkeleton::kP11RegionBlockStats, 9106u, R::P11VariantFor(kW, kH, r));
			Assert::IsFalse(badRes.Ok(), L"negative control: 12-bit shifted by 6 in R16_UNORM (>16 bits) must decline");
			Assert::IsTrue(badSide.side->memo->LastCause(VpSkeleton::kP11RegionBlockStats).find("bit layout") != std::string::npos,
				L"negative control: visible decline reason names invalid bit layout");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(DetailPulseOddCropDeclinesBandMemoAndP11ReadbackEpochFailure)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DetailPulseOddCropDeclinesBandMemoAndP11ReadbackEpochFailure)
		{
			World w; Assert::IsTrue(w.Create());
			Side& s = w.AddSide(); s.ServeHalfLuma(); s.ServeBandMemo();
			const G::ActiveRect oddR = OddRect();
			auto runOdd = [&](int bar, uint64_t seq) {
				std::vector<int> c(size_t(kW) * kH, bar);
				for (int y = oddR.y0; y < oddR.y1; ++y) for (int x = 0; x < kW; ++x) c[size_t(y) * kW + x] = 320 + (((x + y) & 1) ? 10 : -10);
				const FrameTex& ft = w.FrameOf(seq, c, kW, kH, oddR); s.Offer(ft);
				DetailPulse::Module m; struct G2 { pl_gpu g; DetailPulse::Module& m; ~G2() { m.Release(g); } } gd{ w.gpu, m };
				DetailPulse::Params p; p.fast = true; p.colorDepth = 10; p.sequence = seq; p.sceneReader = &NoCutReader; p.memo = s.memo.get();
				p.picture = { 0.0f, float(oddR.y0) / kH, 1.0f, float(oddR.y1) / kH };
				pl_frame out{}; Assert::IsTrue(m.Apply(w.gpu, w.dispatch, LumaFrame(ft.luma), p, out));
				Assert::IsTrue(m.BandMemoHits() == 0ull && m.LastBandMemoFallback().find("odd") != std::string::npos);
				return Codes(w.gpu, out.planes[0].texture);
			};
			const auto oD = runOdd(40, 9301u), oB = runOdd(980, 9302u);
			for (int y = 0; y < kH; ++y) for (int x = 0; x < kW; ++x)
				Assert::AreEqual((y >= oddR.y0 && y < oddR.y1) ? oB[size_t(y) * kW + x] : 40.0, oD[size_t(y) * kW + x], 0.0);
			struct FailDev final : VpSkeleton::IReadbackDevice {
				bool fail = false;
				bool CopyToStaging(VpSkeleton::ProductId, uint64_t, int) override { return true; }
				bool QueryDone(int) override { return false; }
				bool QueryFailed(int) const override { return fail; }
				void Discard(int) override { fail = false; }
				const void* MapNoWait(int, size_t*) override { return nullptr; }
				void Unmap(int) override {}
			} fd;
			R::P11CpuReadback rb; rb.AttachExternalDevice(&fd); rb.SetDemand(true); rb.SetEpoch(2u);
			Assert::IsTrue(rb.ScheduleExternal(19u)); fd.fail = true; rb.Poll();
			std::vector<unsigned char> pay; bool pend = false; std::string why;
			Assert::IsTrue(!rb.PollAndTake(19u, pay, pend, why) && !pend && why.find("failed") != std::string::npos);
			rb.SetEpoch(3u);
			Assert::IsTrue(!rb.PollAndTake(19u, pay, pend, why) && why.find("not scheduled") != std::string::npos);
			rb.SetDemand(false);
		}
	};
}
