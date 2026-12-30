// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// L-CORE deliverable 5 (lead8/iface-L-CORE.md s6; refs/118 D5 Phase A, first slice; lead 8 ruling 2026-11-14 05:2x): the P13
// SOURCE-PLANE PROVIDER. P13 is declared "VIEWS of the unpacked planes of the queued frames (owned by queue/upload): 0 extra
// bytes" (core/Products.h P13; ProductCatalog unit "input/capture (queue + early upload)"). This slice serves the planes that
// are ON THE RENDER DEVICE in the current render frame, through Acquire(kP13SourceRing, seq, Gpu, VariantKey{plane}):
//   (a) the frame being rendered: its pl_frame planes as the host hands them to the EXISTING Entrance phase (FrameContext::image);
//   (b) any other frame whose planes a VP-V render-device uploader offers in this render frame (SourcePlanes::Offer; e.g. the
//       matcher's B upload in VP-V code; no Bill line).
// The queued-AHEAD ring (packed early-upload slots, refs/118 Phase A/B) is served the same way through the same key (Case (ii) of the
// owner fill: unpack of an attached early upload into a memo-owned R16 texture).
//
// Contract: Case (i) is a VIEW (no copy, no texture made, 0 bytes, no ledger grant), render thread. An offer is valid for the render
// frame it was made in AND, since CFA-3A (P13-AHEAD-VIEWS, owner 2026-12-05 OD:1176), for the post-present SLOT of that frame: AfterRender
// keeps the offered plane sets (the same textures, no copy) as SLOT-SCOPED sets (KeepForSlot / SlotScopedCount); they are dropped by
// EndSlot(host) (SkeletonModule::OnAfterPresent calls it once the spare slot has fired) or at the next Begin (any seq: a re-render gets its
// planes again through Entrance), whichever comes first, and with the host. FindSlotKept matches seq AND the generation of the render. The memo
// entry of such a view is Scope::Frame (released at the next
// seal, which is the next Begin, after the slot). A fill that needs the plane later DERIVES its own product in the frame it runs.
// Variant axes of a source frame: plane only (0 or 1 = the first plane: luma of a YUV source; 2 = the second plane; 3 = the third) with
// stage 0 (stage pictures: below). Declines say why (Acquire's LastCause / Fallbacks entry): "p13: seq not offered this frame",
// "p13: plane absent", "p13: RGB source has no luma plane", "p13: no texture", "p13: chroma ahead not built" (the P3 matcher estimates on
// luma only: no chroma reader, so none is built), "p13: early upload not attached yet", "p13: early upload slot unavailable",
// "p13: no GPU context or VRAM grant for queued unpack" (no GPU context), "p13: no VRAM grant for queued unpack" (the context refused the
// R16 texture against its grant), "p13: VRAM budget exceeded" / "p13: <device reason>" (the device refused it).
// Original pathway: the skeleton gives no memo there, so nothing reaches the fill; the Entrance observer records nothing then
// (the hub fact). Cost when nobody asks: one table write per Entrance (four pointers) and at most four pointer copies per AfterRender,
// nothing allocated per frame after the first.
//
// CB slice 18 S1 (lead14/design-EDGEMAP-DOMAIN-AXIS.md rev 2 s2a; coreplan-CB-18-edgemap.md S1): STAGE PICTURES. A VP-V stage that
// holds a picture of a later pipeline stage on the render device (X5: the PRE_KERNEL input of scaling.output, inside its existing
// hook: seam S3, no hook line) offers it with OfferStage(host, seq, StagePicture); it is served through the same Acquire with
// VariantKey{stage, width, height, param1}: stage = VariantKey::StageAfter(PipelineSlots id) (non-zero), size = the picture's own
// texture size (it tells a ratio-2 half-size picture from the full one), param1 = the picture ordinal within the render frame
// (0 = the first; a re-render of the same seq in the same render frame, e.g. the de-judder extras, offers 1, 2, ...: 102b
// EDGEMAP-EXTRAS-KEY, so a re-render never receives an earlier picture's product). The same contract: a VIEW (0 bytes), render
// thread, frame-scoped, dropped at the next Begin. Declines: "p13: stage not offered this frame", "p13: stage picture has one
// plane", "p13: size / ordinal only with a stage". The facts (texture, colour space, luma system / primaries) come with the view
// (FactsOfStage).

#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/core/SourceRingFeed.h>
#include <VP-V/core/hub/ExtensionHub.h>
#include <VP-V/core/hub/HostSlots.h>
#include <VP-V/modules/control/skeleton/SkeletonFacts.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace Vpv
{
	namespace Capture
	{
		namespace RE = RendererExtension;

		// One frame's planes on the render device. `tex[i]` are the host's / uploader's textures (not owned) in Case (i),
		// or the memo-owned R16 unorm16 unpacked plane in Case (ii). `sourceBits` carries canonical source bit depth (G8).
		struct SourcePlaneSet
		{
			uint64_t seq = 0;
			int64_t generation = 0;
			int planes = 0;
			std::array<pl_tex, 4> tex{ { nullptr, nullptr, nullptr, nullptr } };
			std::array<int, 4> components{ { 0, 0, 0, 0 } };
			std::array<float, 4> shiftX{ { 0.0f, 0.0f, 0.0f, 0.0f } };   // luma-pixel chroma siting shift_x (-0.5 = left)
			std::array<float, 4> shiftY{ { 0.0f, 0.0f, 0.0f, 0.0f } };   // luma-pixel chroma siting shift_y (-0.5 = top)
			std::array<bool, 4> flipped{ { false, false, false, false } };
			std::array<std::array<int, 4>, 4> componentMapping{ {
				{ { 0, -1, -1, -1 } },
				{ { 1, 2, -1, -1 } },
				{ { -1, -1, -1, -1 } },
				{ { -1, -1, -1, -1 } }
			} };
			pl_color_repr repr{};
			pl_color_space color{};
			pl_rect2df crop{ 0.0f, 0.0f, 0.0f, 0.0f };   // active picture rect in luma-plane pixels (empty = full plane)
			bool hasCropRecord = false;                   // TG X-03: true only when crop belongs specifically to this queued frame seq
			int sourceBits = 0;       // G8: canonical source bit depth (repr.bits / SourceUnpack::SourceBits; never output link bits)
			bool rgb = false;         // repr.sys == RGB: no luma plane
			bool fullRange = false;   // repr.levels == FULL
			const char* origin = "";  // "render frame" (Entrance image) or the offering unit
		};

		// Out-of-line P13 owner-fill body (implemented in CaptureExtension.cpp so SourcePlanes.h never pulls D3D11 /
		// EarlyUpload / SourceUnpackGpu headers and keeps Bill TU <= baseline).
		bool FillSourcePlane(const void* host, uint64_t seq, uint64_t epoch, const VpSkeleton::VariantKey& variant,
			VpSkeleton::OwnerGpuContext* gpuCtx, const void* factsTag, const void* stageFactsTag,
			VpSkeleton::OwnerFillOutput& out);

		// Out-of-line SyncReserve diagnostics (implemented in CaptureExtension.cpp so SourcePlanes.h stays Win32-free
		// without pulling <DebugLog.h> / <Windows.h>).
		void LogSyncReserveDeferred(uint64_t target, uint64_t configured);
		void LogSyncReserveRefused(uint64_t target, uint64_t configured, VpSkeleton::SkeletonMemo::Registration reg);

		// One stage picture on the render device (S1). `tex` is the offering stage's texture (not owned): one RGB(A) picture, so a
		// single plane. The colour facts are the ones the offering stage measures in (X5: the hooked colour space and the source's
		// luma system / primaries); a fill derives its measure domain from them.
		struct StagePicture
		{
			uint64_t seq = 0;
			uint8_t stage = 0;        // VariantKey::StageAfter(PipelineSlots id); 0 is not a stage picture
			uint16_t ordinal = 0;     // the picture ordinal in this render frame (VariantKey::param1)
			pl_tex tex = nullptr;
			pl_color_space color{};
			pl_color_system system = PL_COLOR_SYSTEM_UNKNOWN;
			pl_color_primaries primaries = PL_COLOR_PRIM_UNKNOWN;
			const char* origin = "";  // the offering unit
		};

		class SourcePlanes
		{
		public:
			static constexpr const char* kUnit = "input/capture (queue + early upload)";   // the catalog's P13 owner (ProductCatalog.h)
			static constexpr size_t kMaxOffers = 4;   // frames one render frame may offer (A, B and two spare)
			static constexpr size_t kMaxStageOffers = 8;   // stage pictures one render frame may offer (main + re-renders)
			// Generation sentinel for matcher-uploaded P13 offers (must equal VpMotion::VectorEngine::kMatcherOfferGeneration).
			static constexpr int64_t kMatcherOfferGeneration = -1;
			// The variant axes of P13: the plane of a source frame, or a stage picture (stage, size, ordinal).
			static constexpr uint32_t kAxes = VpSkeleton::VariantKey::kAxisPlane | VpSkeleton::VariantKey::kAxisStage
				| VpSkeleton::VariantKey::kAxisSize | VpSkeleton::VariantKey::kAxisParam1;

			// The Acquire key of a stage picture (S1): stage, the picture's texture size, the ordinal.
			static VpSkeleton::VariantKey StageKey(uint8_t stage, uint32_t width, uint32_t height, uint16_t ordinal)
			{
				VpSkeleton::VariantKey k;
				k.stage = stage;
				k.width = width;
				k.height = height;
				k.param1 = ordinal;
				return k;
			}

			// Render thread (S1). The picture of stage `pic.stage` of frame `pic.seq` is on the render device for this render frame.
			// A second offer of one (seq, stage, size, ordinal) replaces the first. False = no host / texture / stage, or the table is
			// full (counted).
			// INVARIANT (CB-18 SHOULD-3): a stage key names ONE picture. Every offerer of a stage gives each distinct picture of a
			// frame its own ordinal (per seq: scaling/output EdgeMapStageOrdinal.h for X5), never reusing (seq, ordinal) for a
			// different picture. Why: a product keyed on the stage key (kEdgeMap's stage variant) is memoised per key for the
			// frame, so a later picture offered under a used key would be measured from the FIRST picture's memoised result, and a
			// re-render that reuses the key overwrites the texture the earlier result was computed from. The replace above is for
			// re-offering the SAME picture (a retry), not a new one. Not asserted: replacing is a legal re-offer here and only the
			// offerer knows whether the picture is the same.
			static bool OfferStage(const void* host, const StagePicture& pic)
			{
				if (!host || pic.tex == nullptr || pic.stage == 0)
					return false;
				const std::shared_ptr<HostOffers> h = HostOf(host);
				if (!h)
					return false;
				std::lock_guard<std::mutex> lock(h->m);
				for (std::shared_ptr<const StagePicture>& e : h->stages)
					if (e && SameStageKey(*e, pic.seq, pic.stage, uint32_t(pic.tex->params.w), uint32_t(pic.tex->params.h), pic.ordinal))
					{
						e = std::make_shared<const StagePicture>(pic);
						++h->stageOffered;
						return true;
					}
				if (h->stages.size() >= kMaxStageOffers)
				{
					++h->stageRefused;
					return false;
				}
				h->stages.push_back(std::make_shared<const StagePicture>(pic));
				++h->stageOffered;
				return true;
			}
			// The offered stage picture of (host, seq, stage, size, ordinal) in this render frame, or null.
			static std::shared_ptr<const StagePicture> FindStage(const void* host, uint64_t seq, uint8_t stage, uint32_t width,
				uint32_t height, uint16_t ordinal)
			{
				const std::shared_ptr<HostOffers> h = Table().Find(host);
				if (!h)
					return nullptr;
				std::lock_guard<std::mutex> lock(h->m);
				for (const std::shared_ptr<const StagePicture>& e : h->stages)
					if (e && SameStageKey(*e, seq, stage, width, height, ordinal))
						return e;
				return nullptr;
			}
			// The facts of a P13 stage-picture Acquire result (null for anything else).
			static const StagePicture* FactsOfStage(const VpSkeleton::AcquireResult& r)
			{
				return r.Ok() && r.gpu.textureSet == StageFactsTag() ? static_cast<const StagePicture*>(r.gpu.keepAlive.get()) : nullptr;
			}

			// Render thread. The planes of frame `set.seq` are on the render device for this render frame. A second offer of one
			// (seq, generation) replaces the first. False = the host table is full or the set has no texture.
			static bool Offer(const void* host, const SourcePlaneSet& set)
			{
				if (!host || set.planes <= 0 || set.tex[0] == nullptr)
					return false;
				SourcePlaneSet normalized = set;
				if (normalized.sourceBits <= 0)
					normalized.sourceBits = normalized.repr.bits.color_depth > 0
						? normalized.repr.bits.color_depth
						: normalized.repr.bits.sample_depth;
				const std::shared_ptr<HostOffers> h = HostOf(host);
				if (!h)
					return false;
				std::lock_guard<std::mutex> lock(h->m);
				for (std::shared_ptr<const SourcePlaneSet>& e : h->offers)
					if (e && e->seq == normalized.seq && e->generation == normalized.generation)
					{
						e = std::make_shared<const SourcePlaneSet>(normalized);
						++h->offered;
						return true;
					}
				if (h->offers.size() >= kMaxOffers)
				{
					++h->refused;
					return false;
				}
				h->offers.push_back(std::make_shared<const SourcePlaneSet>(normalized));
				++h->offered;
				return true;
			}
			// The Entrance image of the frame being rendered (render thread; the SourcePlanesModule calls it).
			static bool OfferFrame(const void* host, uint64_t seq, int64_t generation, const pl_frame& image)
			{
				SourcePlaneSet s;
				s.seq = seq;
				s.generation = generation;
				s.planes = image.num_planes < 4 ? image.num_planes : 4;
				for (int i = 0; i < s.planes; ++i)
				{
					s.tex[size_t(i)] = image.planes[i].texture;
					s.components[size_t(i)] = image.planes[i].components;
					s.shiftX[size_t(i)] = image.planes[i].shift_x;
					s.shiftY[size_t(i)] = image.planes[i].shift_y;
					s.flipped[size_t(i)] = image.planes[i].flipped;
					for (int c = 0; c < 4; ++c)
						s.componentMapping[size_t(i)][size_t(c)] = image.planes[i].component_mapping[c];
				}
				s.repr = image.repr;
				s.color = image.color;
				s.crop = image.crop;
				s.hasCropRecord = true;
				s.sourceBits = image.repr.bits.color_depth > 0 ? image.repr.bits.color_depth : image.repr.bits.sample_depth;
				s.rgb = image.repr.sys == PL_COLOR_SYSTEM_RGB;
				s.fullRange = image.repr.levels == PL_COLOR_LEVELS_FULL;
				s.origin = "render frame";
				if (const std::shared_ptr<HostOffers> h = HostOf(host))
				{
					std::lock_guard<std::mutex> lock(h->m);
					if (h->lastGeneration != 0 && h->lastGeneration != generation)
					{
						// Evict generation-less matcher offers (kMatcherOfferGeneration == -1) whenever
						// the active source generation advances so stale frames cannot be reused across resets.
						h->slotSets.erase(
							std::remove_if(h->slotSets.begin(), h->slotSets.end(),
								[](const std::shared_ptr<const SourcePlaneSet>& e) { return !e || e->generation < 0; }),
							h->slotSets.end());
					}
					h->lastGeneration = generation;
					if (!s.rgb && s.tex[0] != nullptr)
					{
						h->lastLumaLayoutValid = true;
						h->lastLumaW = s.tex[0]->params.w;
						h->lastLumaH = s.tex[0]->params.h;
						h->lastLumaSourceBits = s.sourceBits;
						h->lastLumaBits = s.repr.bits;
						if (s.repr.sys != PL_COLOR_SYSTEM_DOLBYVISION)
							h->lastLumaSys = s.repr.sys;
						else if (h->lastLumaSys == PL_COLOR_SYSTEM_UNKNOWN || h->lastLumaSys == PL_COLOR_SYSTEM_DOLBYVISION)
							h->lastLumaSys = PL_COLOR_SYSTEM_BT_2020_NC;
						h->lastLumaColor = s.color;
						h->lastLumaCrop = s.crop;
					}
				}
				return Offer(host, s);
			}
			// Records the active source-luma bit-depth/system layout known before the first Entrance (e.g. DejudderPolicyRunnerHost).
			static void NoteHostLayout(const void* host, int width, int height, int colorDepth, int bitShift, bool bt2020, bool bt601 = false)
			{
				if (!host || width <= 0 || height <= 0 || colorDepth <= 0)
					return;
				const std::shared_ptr<HostOffers> h = HostOf(host);
				if (!h)
					return;
				const int effShift = bitShift >= 0 ? bitShift : 0;
				const pl_color_system effSys = bt2020
					? PL_COLOR_SYSTEM_BT_2020_NC
					: (bt601 ? PL_COLOR_SYSTEM_BT_601 : PL_COLOR_SYSTEM_BT_709);
				std::lock_guard<std::mutex> lock(h->m);
				if (h->lastLumaLayoutValid && h->lastLumaW == width && h->lastLumaH == height &&
					h->lastLumaSourceBits == colorDepth && h->lastLumaBits.bit_shift == effShift && h->lastLumaSys == effSys)
					return;
				h->lastLumaLayoutValid = true;
				h->lastLumaW = width;
				h->lastLumaH = height;
				h->lastLumaSourceBits = colorDepth;
				h->lastLumaBits = {};
				h->lastLumaBits.color_depth = colorDepth;
				h->lastLumaBits.bit_shift = effShift;
				h->lastLumaBits.sample_depth = (std::max)(colorDepth > 8 ? 16 : 8, colorDepth + effShift);
				h->lastLumaSys = effSys;
				h->lastLumaColor = {};
				h->lastLumaCrop = { 0.0f, 0.0f, 0.0f, 0.0f };
			}
			// Populates canonical repr.bits, sourceBits, repr.sys, componentMapping, and active crop on a matcher-uploaded plane set
			// so ahead GPU AnalysisLane fills (BuildTapFromP13Luma / VpvGpu::CodeUnit) never see zeroed repr.bits = {0, 0, 0}.
			static void PopulateMatcherDefaults(const void* host, SourcePlaneSet& s)
			{
				const int texW = s.tex[0] ? s.tex[0]->params.w : 0;
				const int texH = s.tex[0] ? s.tex[0]->params.h : 0;
				int texSampleDepth = 16;
				bool texIsFloat = false;
				if (s.tex[0] && s.tex[0]->params.format)
				{
					texIsFloat = s.tex[0]->params.format->type == PL_FMT_FLOAT;
					if (s.tex[0]->params.format->component_depth[0] > 0)
						texSampleDepth = s.tex[0]->params.format->component_depth[0];
				}
				bool matchedHost = false;
				if (host)
				{
					if (const std::shared_ptr<HostOffers> h = Table().Find(host))
					{
						std::lock_guard<std::mutex> lock(h->m);
						if (h->lastLumaLayoutValid && h->lastLumaW == texW && h->lastLumaH == texH && h->lastLumaSourceBits > 0)
						{
							s.sourceBits = h->lastLumaSourceBits;
							s.repr.bits = h->lastLumaBits;
							const pl_color_system hostSys = (h->lastLumaSys == PL_COLOR_SYSTEM_DOLBYVISION)
								? PL_COLOR_SYSTEM_BT_2020_NC
								: h->lastLumaSys;
							s.repr.sys = hostSys != PL_COLOR_SYSTEM_UNKNOWN ? hostSys : PL_COLOR_SYSTEM_BT_709;
							s.color = h->lastLumaColor;
							s.crop = h->lastLumaCrop;
							matchedHost = true;
						}
					}
				}
				if (!matchedHost)
				{
					const int inferredBits = texSampleDepth <= 8 ? 8 : 10;
					s.sourceBits = inferredBits;
					s.repr.sys = PL_COLOR_SYSTEM_BT_709;
				}
				if (texIsFloat)
				{
					s.repr.bits.color_depth = s.sourceBits > 0 ? s.sourceBits : 10;
					s.repr.bits.sample_depth = s.repr.bits.color_depth;
					s.repr.bits.bit_shift = 0;
				}
				else
				{
					const pl_bit_encoding matchedBits = s.repr.bits;
					const int sampleDepth = texSampleDepth >= 16 ? 16 : (texSampleDepth > 0 ? texSampleDepth : 16);
					const int colorDepth = (s.sourceBits > 0 && s.sourceBits <= sampleDepth) ? s.sourceBits : (sampleDepth <= 8 ? 8 : 10);
					s.sourceBits = colorDepth;
					s.repr.bits.sample_depth = sampleDepth;
					s.repr.bits.color_depth = colorDepth;
					s.repr.bits.bit_shift = (matchedHost && matchedBits.color_depth == colorDepth &&
						matchedBits.bit_shift >= 0 && colorDepth + matchedBits.bit_shift <= sampleDepth)
						? matchedBits.bit_shift
						: (sampleDepth - colorDepth);
				}
				s.componentMapping[0] = { { 0, -1, -1, -1 } };
				s.componentMapping[1] = s.tex[1] != nullptr
					? std::array<int, 4>{ { 1, 2, -1, -1 } }
					: std::array<int, 4>{ { -1, -1, -1, -1 } };
				s.componentMapping[2] = { { -1, -1, -1, -1 } };
				s.componentMapping[3] = { { -1, -1, -1, -1 } };
			}
			// The host's next render frame begins: every offer of the previous one (frames and stage pictures) is dropped (render thread).
			// The slot-scoped sets are dropped with them (the previous frame's slot is over, whatever the seq of the frame that begins).
			static void BeginFrame(const void* host)
			{
				if (const std::shared_ptr<HostOffers> h = Table().Find(host))
				{
					std::lock_guard<std::mutex> lock(h->m);
					h->offers.clear();
					h->stages.clear();
					DropSlotLocked(*h);
				}
			}
			// AfterRender (render thread): the plane sets offered in this render are kept for the post-present slot of the frame (the same
			// textures, no copy). A set of one (seq, generation) replaces the earlier one; at most kMaxOffers are kept (the oldest is
			// replaced). Returns the number of sets now kept.
			static size_t KeepForSlot(const void* host)
			{
				const std::shared_ptr<HostOffers> h = Table().Find(host);
				if (!h)
					return 0;
				std::lock_guard<std::mutex> lock(h->m);
				for (const std::shared_ptr<const SourcePlaneSet>& o : h->offers)
				{
					if (!o)
						continue;
					bool replaced = false;
					for (std::shared_ptr<const SourcePlaneSet>& k : h->slotSets)
						if (k && k->seq == o->seq && k->generation == o->generation)
						{
							k = o;
							replaced = true;
						}
					if (replaced)
						continue;
					if (h->slotSets.size() >= kMaxOffers)
						h->slotSets.erase(h->slotSets.begin());
					h->slotSets.push_back(o);
					++h->slotKept;
				}
				return h->slotSets.size();
			}
			// Copies a single (seq, generation) offer from h->offers into h->slotSets (used by post-AfterRender
			// EstimateAhead offers so @lane:11 reuses the matcher plane instead of duplicating Case (ii) unpack).
			static bool KeepOfferedForSlot(const void* host, uint64_t seq, int64_t generation)
			{
				const std::shared_ptr<HostOffers> h = Table().Find(host);
				if (!h)
					return false;
				std::lock_guard<std::mutex> lock(h->m);
				// Reject stale non-matcher generations so KeepOfferedForSlot never pins an old render generation.
				if (generation != kMatcherOfferGeneration &&
					(generation < 0 || (h->lastGeneration != 0 && generation != h->lastGeneration)))
					return false;
				for (const std::shared_ptr<const SourcePlaneSet>& o : h->offers)
				{
					if (!o || o->seq != seq || o->generation != generation)
						continue;
					for (std::shared_ptr<const SourcePlaneSet>& k : h->slotSets)
					{
						if (k && k->seq == o->seq && k->generation == o->generation)
						{
							k = o;
							return true;
						}
					}
					if (h->slotSets.size() >= kMaxOffers)
						h->slotSets.erase(h->slotSets.begin());
					h->slotSets.push_back(o);
					++h->slotKept;
					return true;
				}
				return false;
			}
			// The slot of the last rendered frame is over: its slot-scoped sets are dropped (render thread; idempotent).
			static void EndSlot(const void* host)
			{
				const std::shared_ptr<HostOffers> h = Table().Find(host);
				if (!h)
					return;
				std::lock_guard<std::mutex> lock(h->m);
				DropSlotLocked(*h);
			}
			// The number of plane sets kept for the post-present slot of this host (0 = none).
			static size_t SlotScopedCount(const void* host)
			{
				const std::shared_ptr<HostOffers> h = Table().Find(host);
				if (!h)
					return 0;
				std::lock_guard<std::mutex> lock(h->m);
				return h->slotSets.size();
			}
			// The generation of the latest frame offered by Entrance (the render whose slot may follow); 0 = none.
			static int64_t CurrentGeneration(const void* host)
			{
				const std::shared_ptr<HostOffers> h = Table().Find(host);
				if (!h)
					return 0;
				std::lock_guard<std::mutex> lock(h->m);
				return h->lastGeneration;
			}
			// The slot-scoped set of (host, seq, generation), or null on any mismatch. Only the owner fill reads it (after the offers).
			static std::shared_ptr<const SourcePlaneSet> FindSlotKept(const void* host, uint64_t seq, int64_t generation)
			{
				const std::shared_ptr<HostOffers> h = Table().Find(host);
				if (!h)
					return nullptr;
				std::lock_guard<std::mutex> lock(h->m);
				std::shared_ptr<const SourcePlaneSet> best;
				for (const std::shared_ptr<const SourcePlaneSet>& e : h->slotSets)
					if (e && e->seq == seq && e->generation == generation && (!best || e->generation >= best->generation))
						best = e;
				return best;
			}
			static void Forget(const void* host) { Table().Remove(host, true); }

			// The offered set of (host, seq) in this render frame (the newest generation), or null.
			static std::shared_ptr<const SourcePlaneSet> Find(const void* host, uint64_t seq)
			{
				const std::shared_ptr<HostOffers> h = Table().Find(host);
				if (!h)
					return nullptr;
				std::lock_guard<std::mutex> lock(h->m);
				std::shared_ptr<const SourcePlaneSet> best;
				for (const std::shared_ptr<const SourcePlaneSet>& e : h->offers)
					if (e && e->seq == seq && (!best || e->generation >= best->generation))
						best = e;
				return best;
			}
			// The facts of a P13 Acquire result (null for anything else).
			static const SourcePlaneSet* FactsOf(const VpSkeleton::AcquireResult& r)
			{
				return r.Ok() && r.gpu.textureSet == FactsTag() ? static_cast<const SourcePlaneSet*>(r.gpu.keepAlive.get()) : nullptr;
			}
			// G8: canonical source bit depth carried by a P13 Acquire result (0 when unavailable or unspecified).
			static int SourceBitsOf(const VpSkeleton::AcquireResult& r);

			// THE P13 owner fill (GPU form, hybrid view-or-owned, render thread):
			//   Case (i):  offered render-frame planes or stage picture -> Scope::Frame, 0 bytes (MEMO-T9 intact).
			//   Case (ii): queued frame in SourceRing (PeekAttached + SourceUnpackGpu) -> Scope::Window, memo-owned R16 (SA10).
			static VpSkeleton::OwnerFill MakeOwnerFill(uint64_t reserveBytes = 0)
			{
				VpSkeleton::OwnerFill f;
				f.variantAxes = kAxes;
				f.reserveBytes = reserveBytes;
				f.view = false;
				f.hybridViewOrOwned = true;
				f.frameScoped = true;
				f.renderThreadOnly = true;
				f.jobClass = VpSkeleton::JobClass::Unpack;
				f.fill = [](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo& memo, VpSkeleton::OwnerFillOutput& out) {
					return FillSourcePlane(req.host, req.seq, memo.Epoch(), req.variant, req.gpu, FactsTag(), StageFactsTag(), out);
				};
				return f;
			}

			struct Counters
			{
				uint64_t offered = 0, refused = 0;
				size_t current = 0;
				uint64_t slotKept = 0;   // plane sets ever kept for a post-present slot (CFA-3A)
				uint64_t stageOffered = 0, stageRefused = 0;
				size_t stageCurrent = 0;
			};
			static Counters CountersOf(const void* host)
			{
				Counters c;
				if (const std::shared_ptr<HostOffers> h = Table().Find(host))
				{
					std::lock_guard<std::mutex> lock(h->m);
					c.offered = h->offered;
					c.refused = h->refused;
					c.current = h->offers.size();
					c.slotKept = h->slotKept;
					c.stageOffered = h->stageOffered;
					c.stageRefused = h->stageRefused;
					c.stageCurrent = h->stages.size();
				}
				return c;
			}

		private:
			struct HostOffers
			{
				explicit HostOffers(const void* hst) : host(hst)
				{
					offers.reserve(kMaxOffers);
					slotSets.reserve(kMaxOffers);
					stages.reserve(kMaxStageOffers);
				}
				const void* host;
				std::mutex m;
				std::vector<std::shared_ptr<const SourcePlaneSet>> offers;
				std::vector<std::shared_ptr<const SourcePlaneSet>> slotSets;   // CFA-3A: kept from AfterRender to the end of the slot
				std::vector<std::shared_ptr<const StagePicture>> stages;
				uint64_t offered = 0, refused = 0;
				uint64_t stageOffered = 0, stageRefused = 0;
				uint64_t slotKept = 0;
				int64_t lastGeneration = 0;   // generation of the latest Entrance offer (CFA-3A slot match)
				bool lastLumaLayoutValid = false;
				int lastLumaW = 0, lastLumaH = 0, lastLumaSourceBits = 0;
				pl_bit_encoding lastLumaBits{};
				pl_color_system lastLumaSys = PL_COLOR_SYSTEM_UNKNOWN;
				pl_color_space lastLumaColor{};
				pl_rect2df lastLumaCrop{ 0.0f, 0.0f, 0.0f, 0.0f };
			};
			static Hub::HostSlots<HostOffers>& Table()
			{
				static Hub::HostSlots<HostOffers> table;
				return table;
			}
			// The host's offer table, made on its first offer (null: the host table is full).
			static std::shared_ptr<HostOffers> HostOf(const void* host)
			{
				std::shared_ptr<HostOffers> h = Table().Find(host);
				if (!h)
				{
					h = std::make_shared<HostOffers>(host);
					if (!Table().Put(host, h))
						h = Table().Find(host);
				}
				return h;
			}
			// Drops every slot-scoped set. Caller holds h.m.
			static void DropSlotLocked(HostOffers& h) { h.slotSets.clear(); }
			static bool SameStageKey(const StagePicture& e, uint64_t seq, uint8_t stage, uint32_t width, uint32_t height, uint16_t ordinal)
			{
				return e.seq == seq && e.stage == stage && e.ordinal == ordinal && e.tex != nullptr
					&& uint32_t(e.tex->params.w) == width && uint32_t(e.tex->params.h) == height;
			}
			static const void* FactsTag()
			{
				static const int tag = 1;   // S2 PROD-L9: distinct values prevent /OPT:ICF COMDAT merging
				return &tag;
			}
			static const void* StageFactsTag()
			{
				static const int tag = 2;
				return &tag;
			}
		};

		// The hub observer of the P13 provider: Begin drops the previous render frame's offers, Entrance offers the frame being
		// rendered, AfterRender keeps the offers for the frame's post-present slot; the owner fill is registered with the skeleton
		// (IExternalDemand) the first time a frame phase arrives.
		// Observation only (always false). GpuReleased / Shutdown forget the host.
		class SourcePlanesModule : public Hub::ISkeletonModule
		{
		public:
			const char* Name() const override { return "input.capture.source_planes"; }
			void OnLifecycle(RE::LifecycleFacts& f) override
			{
				if (f.host && (f.kind == RE::Lifecycle::GpuReleased || f.kind == RE::Lifecycle::Shutdown
					|| (f.kind == RE::Lifecycle::SettingsApplied && f.code != 0)))
				{
					SourcePlanes::Forget(f.host);
					SyncReserve(f.host, 0);
				}
			}
			bool OnFrame(RE::FrameContext& c) override
			{
				if (c.phase == RE::FramePhase::AfterRender)
				{
					SourcePlanes::KeepForSlot(c.host);   // CFA-3A: the frame's post-present slot reads these (same textures)
					return false;
				}
				if (c.phase != RE::FramePhase::Begin && c.phase != RE::FramePhase::Entrance)
					return false;
				EnsureRegistered();
				const bool original = Hub::ExtensionHub::Instance().OriginalPathway(c.host);
				if (c.phase == RE::FramePhase::Begin)
					SourcePlanes::BeginFrame(c.host);
				else if (c.image != nullptr && c.seq >= 0 && !original)
					SourcePlanes::OfferFrame(c.host, uint64_t(c.seq), c.generation, *c.image);
				if (original)
				{
					SyncReserve(c.host, 0);
				}
				else if (const std::shared_ptr<VpSkeleton::ISourceRingFeed> ring = VpSkeleton::SourceRingFeeds::Find(c.host))
				{
					if (ring->Wanted())
					{
						int w = c.width;
						int h = c.height;
						if ((w <= 0 || h <= 0) && c.image != nullptr && c.image->num_planes > 0 && c.image->planes[0].texture != nullptr)
						{
							w = c.image->planes[0].texture->params.w;
							h = c.image->planes[0].texture->params.h;
						}
						if (w > 0 && h > 0)
						{
							const uint64_t wantReserve = uint64_t(w) * uint64_t(h) * (ring->ChromaAheadWanted() ? 4u : 2u);
							SyncReserve(c.host, wantReserve);
						}
					}
				}
				return false;
			}
			bool Registered() const { return registered_.load(std::memory_order_acquire); }
			uint64_t MissingDemandCount() const { return missingDemandCount_.load(std::memory_order_relaxed); }
			uint64_t RefusedReserveCount() const { return refusedReserveCount_.load(std::memory_order_relaxed); }
			// Registers the P13 fill through the skeleton found by the hub (tests pass their own demand).
			bool EnsureRegistered(Skeleton::IExternalDemand* demand = nullptr)
			{
				if (demand != nullptr)
					demand_.store(demand, std::memory_order_release);
				if (registered_.load(std::memory_order_acquire))
					return true;
				if (demand == nullptr)
				{
					Skeleton::IExternalDemand* const cached = demand_.load(std::memory_order_acquire);
					demand = cached != nullptr ? cached
						: static_cast<Skeleton::IExternalDemand*>(Hub::ExtensionHub::Instance().Query(Skeleton::kExternalDemandQueryId));
				}
				if (demand == nullptr)
					return false;
				const VpSkeleton::SkeletonMemo::Registration r =
					demand->RegisterOwnerFill(VpSkeleton::kP13SourceRing, VpSkeleton::AcquireForm::Gpu, SourcePlanes::kUnit, SourcePlanes::MakeOwnerFill());
				const bool ok = r == VpSkeleton::SkeletonMemo::Registration::Registered
					|| r == VpSkeleton::SkeletonMemo::Registration::AlreadyRegistered;
				registered_.store(ok, std::memory_order_release);
				if (!ok)
				{
					refusedReserveCount_.fetch_add(1, std::memory_order_relaxed);
					uint64_t configured = 0;
					{
						std::lock_guard<std::mutex> lock(reserveMutex_);
						configured = configuredReserve_;
					}
					LogSyncReserveRefused(0, configured, r);
				}
				return ok;
			}
		private:
			void SyncReserve(const void* host, uint64_t wantReserve, Skeleton::IExternalDemand* demand = nullptr)
			{
				{
					std::lock_guard<std::mutex> lock(reserveMutex_);
					bool found = false;
					for (auto& kv : hostReserves_)
					{
						if (kv.first == host)
						{
							kv.second = wantReserve;
							found = true;
							break;
						}
					}
					if (!found && host != nullptr && wantReserve > 0)
						hostReserves_.push_back(std::make_pair(host, wantReserve));
					for (size_t i = hostReserves_.size(); i-- > 0;)
						if (hostReserves_[i].second == 0)
							hostReserves_.erase(hostReserves_.begin() + static_cast<std::ptrdiff_t>(i));
				}
				for (;;)
				{
					uint64_t target = 0;
					{
						std::unique_lock<std::mutex> lock(reserveMutex_);
						if (!registered_.load(std::memory_order_acquire))
							return;
						if (syncInFlight_)
						{
							syncCv_.wait(lock, [this]() { return !syncInFlight_; });
							continue;
						}
						for (const auto& kv : hostReserves_)
							if (kv.second > target)
								target = kv.second;
						if (target == configuredReserve_)
						{
							demandMissingLogged_ = false;
							lastMissingTarget_ = 0;
							reserveRefusedLogged_ = false;
							lastRefusedTarget_ = 0;
							lastRefusedReg_ = VpSkeleton::SkeletonMemo::Registration::Registered;
							return;
						}
						syncInFlight_ = true;
					}
					bool replaced = false;
					bool moreWork = false;
					bool demandMissing = false;
					bool shouldLogMissing = false;
					bool reserveRefused = false;
					bool shouldLogRefused = false;
					VpSkeleton::SkeletonMemo::Registration refusedReg = VpSkeleton::SkeletonMemo::Registration::Registered;
					uint64_t staleReserve = 0;
					{
						struct SyncInFlightGuard
						{
							SourcePlanesModule& self;
							uint64_t target;
							bool& replaced;
							bool& moreWork;
							bool& demandMissing;
							bool& shouldLogMissing;
							bool& reserveRefused;
							bool& shouldLogRefused;
							VpSkeleton::SkeletonMemo::Registration& refusedReg;
							uint64_t& staleReserve;
							~SyncInFlightGuard()
							{
								std::lock_guard<std::mutex> lock(self.reserveMutex_);
								if (replaced)
								{
									self.configuredReserve_ = target;
									self.demandMissingLogged_ = false;
									self.lastMissingTarget_ = 0;
									self.reserveRefusedLogged_ = false;
									self.lastRefusedTarget_ = 0;
									self.lastRefusedReg_ = VpSkeleton::SkeletonMemo::Registration::Registered;
								}
								else if (demandMissing)
								{
									self.reserveRefusedLogged_ = false;
									self.lastRefusedTarget_ = 0;
									self.lastRefusedReg_ = VpSkeleton::SkeletonMemo::Registration::Registered;
									if (!self.demandMissingLogged_ || self.lastMissingTarget_ != target)
									{
										self.demandMissingLogged_ = true;
										self.lastMissingTarget_ = target;
										staleReserve = self.configuredReserve_;
										shouldLogMissing = true;
									}
								}
								else if (reserveRefused)
								{
									self.demandMissingLogged_ = false;
									self.lastMissingTarget_ = 0;
									if (!self.reserveRefusedLogged_ || self.lastRefusedTarget_ != target || self.lastRefusedReg_ != refusedReg)
									{
										self.reserveRefusedLogged_ = true;
										self.lastRefusedTarget_ = target;
										self.lastRefusedReg_ = refusedReg;
										staleReserve = self.configuredReserve_;
										shouldLogRefused = true;
									}
								}
								self.syncInFlight_ = false;
								uint64_t latestTarget = 0;
								for (const auto& kv : self.hostReserves_)
									if (kv.second > latestTarget)
										latestTarget = kv.second;
								moreWork = replaced && (latestTarget != self.configuredReserve_);
								self.syncCv_.notify_all();
							}
						} guard{ *this, target, replaced, moreWork, demandMissing, shouldLogMissing, reserveRefused, shouldLogRefused, refusedReg, staleReserve };
						if (demand == nullptr)
						{
							Skeleton::IExternalDemand* const cached = demand_.load(std::memory_order_acquire);
							demand = cached != nullptr ? cached
								: static_cast<Skeleton::IExternalDemand*>(Hub::ExtensionHub::Instance().Query(Skeleton::kExternalDemandQueryId));
						}
						if (demand != nullptr)
						{
							const VpSkeleton::SkeletonMemo::Registration reg =
								demand->ReplaceOwnerFill(VpSkeleton::kP13SourceRing, VpSkeleton::AcquireForm::Gpu, SourcePlanes::kUnit, SourcePlanes::MakeOwnerFill(target));
							replaced = (reg == VpSkeleton::SkeletonMemo::Registration::Replaced
								|| reg == VpSkeleton::SkeletonMemo::Registration::Registered);
							if (!replaced)
							{
								reserveRefused = true;
								refusedReg = reg;
								refusedReserveCount_.fetch_add(1, std::memory_order_relaxed);
							}
						}
						else
						{
							demandMissing = true;
							missingDemandCount_.fetch_add(1, std::memory_order_relaxed);
						}
					}
					if (demandMissing && shouldLogMissing)
						LogSyncReserveDeferred(target, staleReserve);
					else if (reserveRefused && shouldLogRefused)
						LogSyncReserveRefused(target, staleReserve, refusedReg);
					if (!moreWork)
						return;
				}
			}
			std::atomic<bool> registered_{ false };
			std::atomic<Skeleton::IExternalDemand*> demand_{ nullptr };
			std::mutex reserveMutex_;
			std::condition_variable syncCv_;
			bool syncInFlight_ = false;
			std::vector<std::pair<const void*, uint64_t>> hostReserves_;
			uint64_t configuredReserve_ = 0;
			std::atomic<uint64_t> missingDemandCount_{ 0 };
			std::atomic<uint64_t> refusedReserveCount_{ 0 };
			bool demandMissingLogged_ = false;
			uint64_t lastMissingTarget_ = 0;
			bool reserveRefusedLogged_ = false;
			uint64_t lastRefusedTarget_ = 0;
			VpSkeleton::SkeletonMemo::Registration lastRefusedReg_ = VpSkeleton::SkeletonMemo::Registration::Registered;
		};

		// Start-up only (HubBootstrap), after the skeleton module; idempotent.
		inline void RegisterSourcePlanesModule()
		{
			static bool registered = false;
			if (registered)
				return;
			registered = true;
			Hub::ExtensionHub::Instance().AddModule(std::unique_ptr<Hub::ISkeletonModule>(new SourcePlanesModule()));
		}
	}
}
