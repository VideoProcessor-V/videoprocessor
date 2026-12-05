// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

// Built without the test project's precompiled header: keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// SW-REPAIR TR-10 PROBE (lows-repair-colour-plan.md s4; p3-audit\sw-repair-spec.md, HELD TR-10). Detail pulse's
// look-ahead (EntranceSegment::Segment::DetailLookAhead -> DetailPulse::Module::MeasureAhead) debands the NEXT source
// frame in the debander's look-ahead slot; when that frame becomes current, Segment::Deband debands it again in slot 0.
// The HELD change caches the look-ahead output keyed by (sequence, every deband parameter and product pointer) and reuses
// it when the frame becomes current with an equal key. It may land only if:
//   (1) the two debands of the same source frame are bit-identical at the base (no hold, memo or history differs), and
//       the reused output keeps the segment's pictures bit-identical to the base call order;
//   (2) the deband dispatch count drops from two debands per source frame to one;
//   (3) any key difference (here: a threshold change between the look-ahead and the current frame) means no reuse.
// The pinned contract used: `unsigned long long VpDebander::Module::Dispatches() const` (deband shader dispatches; a
// NON-held commit, so the probe compiles before HELD). Everything else is the existing API.
//
// The rig drives the REAL segment (EntranceSegment::Segment::Run, main path, the picture drawn as itself) with real
// modules on a libplacebo device (WARP unless VP_TEST_GPU=hardware), detail pulse on, texture restore's slot on with
// texture restore itself off, VP deband on, re-base and the 4K route off, no vectors (a field would hold the slot-0
// weights and the key holds the field pointer: no reuse is possible then). A reference pipeline of separate modules
// makes the BASE calls in the base order: deband (slot 0), look-ahead (MeasureAhead with the debander), pulse Apply.
//
// Expected in the train's red phase (blue's non-held commits, no HELD):
//   LookAheadDebandIsBitIdenticalToTheCurrentDebandAndTheSegmentMatchesTheBaseOrder: PASS (the identity half).
//   DebandRunsOncePerSourceFrameAndAParameterChangeInvalidatesTheReuse: FAIL (two debands per source frame).
// After HELD both must pass; if the identity half fails at the red phase, HELD is dropped with the run evidence.

#include <VP-V/core/FrameAnalysisStore.h>
#include <VP-V/core/PipelineSlots.h>
#include <VP-V/core/SlotRegistry.h>
#include <VP-V/modules/repair/deband/VpDebander.h>
#include <VP-V/modules/repair/texture_restore/DetailPulse.h>
#include <VP-V/modules/repair/texture_restore/SceneRestart.h>
#include <VP-V/modules/repair/texture_restore/TextureRestore.h>
#include <VP-V/segments/EntranceSegment.h>
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>

#include <libplacebo/d3d11.h>
#include <libplacebo/dispatch.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace EntranceDebandLookAheadProbeNs
{
	using PipelineSlots::Id;

	constexpr int kW = 256, kH = 192;          // luma; chroma is 4:2:0 (half size, two components)
	constexpr int kFrames = 8;                 // source frames run through the segment (one more picture is uploaded)
	constexpr int kChangeAt = 5;               // the source frame whose deband threshold differs from its look-ahead's
	constexpr double kThreshold = 6.0, kChangedThreshold = 5.0;   // codes (10-bit); 8-bit banding has 4-code steps

	std::wstring Wide(const std::string& s) { return std::wstring(s.begin(), s.end()); }

	bool NoCutReader(uint64_t, FrameAnalysis::Scene& scene)
	{
		scene = FrameAnalysis::Scene();
		return true;
	}

	struct Device
	{
		pl_log log = nullptr;
		pl_d3d11 d3d = nullptr;
		pl_gpu gpu = nullptr;
		pl_dispatch dispatch = nullptr;
		VpDetailRestore::SceneReaderFn prevSceneReader = nullptr;
		Device()
		{
			pl_log_params lp{};
			lp.log_level = PL_LOG_NONE;
			log = pl_log_create(PL_API_VER, &lp);
			std::string name;
			const pl_d3d11_params dp = ExtendedRangeGpuProbe::TestDeviceParams(&name);
			Logger::WriteMessage(("TR-10 probe on: " + name + "\n").c_str());
			d3d = pl_d3d11_create(log, &dp);
			Assert::IsNotNull(d3d, L"Could not create the libplacebo test device");
			gpu = d3d->gpu;
			dispatch = pl_dispatch_create(log, gpu);
			Assert::IsNotNull(dispatch, L"libplacebo dispatch created");
			prevSceneReader = VpDetailRestore::DefaultSceneReader();
			VpDetailRestore::DefaultSceneReader() = &NoCutReader;   // no skeleton store in the unit tests: no frame is a cut
		}
		~Device()
		{
			VpDetailRestore::DefaultSceneReader() = prevSceneReader;
			if (dispatch) pl_dispatch_destroy(&dispatch);
			if (d3d) pl_d3d11_destroy(&d3d);
			if (log) pl_log_destroy(&log);
		}
	};

	// One source picture: 10-bit codes in 16-bit planes (P010-like, bit_shift 6). Every picture differs (a ramp moving 3 px
	// a frame), so a picture reused for the wrong source frame is caught by the identity check.
	struct Picture
	{
		pl_tex luma = nullptr, chroma = nullptr;
		pl_frame frame{};
	};

	Picture MakePicture(pl_gpu gpu, int index)
	{
		std::vector<uint16_t> y(static_cast<size_t>(kW) * kH), c(static_cast<size_t>(kW / 2) * (kH / 2) * 2);
		for (int py = 0; py < kH; ++py)
			for (int px = 0; px < kW; ++px)
			{
				const double ramp = 300.0 + 120.0 * (px + 3 * index) / kW + 40.0 * py / kH;
				const double banded = 4.0 * std::floor(ramp / 4.0) + std::round(1.5 * std::sin(6.283185307 * (px + 2 * py + index) / 9.0));
				y[static_cast<size_t>(py) * kW + px] = static_cast<uint16_t>(static_cast<int>(banded) << 6);
			}
		for (int py = 0; py < kH / 2; ++py)
			for (int px = 0; px < kW / 2; ++px)
			{
				const size_t i = (static_cast<size_t>(py) * (kW / 2) + px) * 2;
				const double cb = 4.0 * std::floor((480.0 + 60.0 * (px + index) / (kW / 2)) / 4.0);
				const double cr = 4.0 * std::floor((540.0 - 50.0 * py / (kH / 2)) / 4.0);
				c[i] = static_cast<uint16_t>(static_cast<int>(cb) << 6);
				c[i + 1] = static_cast<uint16_t>(static_cast<int>(cr) << 6);
			}
		Picture p;
		pl_tex_params lp{};
		lp.w = kW;
		lp.h = kH;
		lp.format = pl_find_named_fmt(gpu, "r16");
		lp.sampleable = true;
		lp.blit_src = true;
		lp.initial_data = y.data();
		pl_tex_params cp = lp;
		cp.w = kW / 2;
		cp.h = kH / 2;
		cp.format = pl_find_named_fmt(gpu, "rg16");
		cp.initial_data = c.data();
		p.luma = pl_tex_create(gpu, &lp);
		p.chroma = pl_tex_create(gpu, &cp);
		Assert::IsTrue(p.luma != nullptr && p.chroma != nullptr, L"source planes created");
		pl_frame& f = p.frame;
		f.num_planes = 2;
		f.planes[0].texture = p.luma;
		f.planes[0].components = 1;
		f.planes[0].component_mapping[0] = PL_CHANNEL_Y;
		f.planes[1].texture = p.chroma;
		f.planes[1].components = 2;
		f.planes[1].component_mapping[0] = PL_CHANNEL_CB;
		f.planes[1].component_mapping[1] = PL_CHANNEL_CR;
		f.repr.sys = PL_COLOR_SYSTEM_BT_709;
		f.repr.levels = PL_COLOR_LEVELS_LIMITED;
		f.repr.bits.sample_depth = 16;
		f.repr.bits.color_depth = 10;
		f.repr.bits.bit_shift = 6;
		f.color = pl_color_space_bt709;
		return p;
	}

	// The bytes of a texture as stored (any format): the identity checks compare these exactly.
	std::vector<uint8_t> Bytes(pl_gpu gpu, pl_tex tex)
	{
		Assert::IsNotNull(tex, L"an output plane");
		pl_tex_params rp{};
		rp.w = tex->params.w;
		rp.h = tex->params.h;
		rp.format = tex->params.format;
		rp.host_readable = true;
		rp.blit_dst = true;
		pl_tex readable = pl_tex_create(gpu, &rp);
		Assert::IsNotNull(readable, L"a readable copy");
		pl_tex_blit_params bp{};
		bp.src = tex;
		bp.dst = readable;
		pl_tex_blit(gpu, &bp);
		std::vector<uint8_t> out(static_cast<size_t>(rp.w) * rp.h * rp.format->texel_size, 0);
		pl_tex_transfer_params tp{};
		tp.tex = readable;
		tp.ptr = out.data();
		const bool ok = pl_tex_download(gpu, &tp);
		pl_tex_destroy(gpu, &readable);
		Assert::IsTrue(ok, L"download");
		return out;
	}

	struct FrameBytes
	{
		std::vector<uint8_t> luma, chroma;
		bool operator==(const FrameBytes& o) const { return luma == o.luma && chroma == o.chroma; }
	};

	FrameBytes BytesOf(pl_gpu gpu, const pl_frame& f)
	{
		Assert::AreEqual(2, f.num_planes, L"two planes out");
		FrameBytes b;
		b.luma = Bytes(gpu, f.planes[0].texture);
		b.chroma = Bytes(gpu, f.planes[1].texture);
		return b;
	}

	// The host hand-backs: the next source frame's upload (the de-judder's B) is the next picture; no vectors.
	class ProbeHost final : public EntranceSegment::Host
	{
	public:
		pl_gpu gpu = nullptr;
		pl_dispatch dispatch = nullptr;
		NextUpload next;
		std::vector<std::string> engaged;
		pl_gpu Gpu() const override { return gpu; }
		pl_dispatch Dispatch() override { return dispatch; }
		void EngageFallback(const std::string& id, const std::string& text) override { engaged.push_back(id + ": " + text); }
		void ReleaseFallback(const std::string&) override {}
		bool FieldAhead(uint64_t, uint64_t, std::string& why) override
		{
			why = "TR-10 probe: no vectors";
			return false;
		}
		Field FieldOf(uint64_t) const override { return Field(); }
		NextUpload Next() const override { return next; }
	};

	// The host-owned modules and per-frame parameters the segment reads (as the renderer binds them).
	struct SegmentState
	{
		PipelineSlots::Registry slots;
		bool entranceOnce = false;     // no B3 ring: the picture drawn as itself runs the stages
		double rebaseFactor = 1.0, rebaseFactorX = 1.0, fromFactor = 1.0, fromFactorX = 1.0;
		double debandThreshold = kThreshold;
		VpDebander::Params deband;
		DetailPulse::Params pulse;
		TextureRestore::Params restore;
		bool pulseRuns = true, restoreRuns = false;
		std::string pulseInactive, restoreInactive;
		uint64_t pulseAhead = 0;
		VpDebander::Module debander;
		DetailPulse::Module detailPulse;
		TextureRestore::Module textureRestore;

		SegmentState()
		{
			slots.SetEnabled(Id::ScalingRebase, false);
			slots.SetEnabled(Id::ScalingRoute4k, false);
			slots.SetComponent(Id::RepairDeband, true);
			slots.SetEnabled(Id::RepairDeband, true);
			slots.SetComponent(Id::RepairTextureRestore, true);
			slots.SetEnabled(Id::RepairTextureRestore, true);
		}

		EntranceSegment::Bindings Bind()
		{
			EntranceSegment::Bindings b;   // sourceRebase: null (its slot is off)
			b.debander = &debander;
			b.detailPulse = &detailPulse;
			b.textureRestore = &textureRestore;
			b.slots = &slots;
			b.entranceOnceSetting = &entranceOnce;
			b.rebaseFactor = &rebaseFactor;
			b.rebaseFactorX = &rebaseFactorX;
			b.rebaseFromFactor = &fromFactor;
			b.rebaseFromFactorX = &fromFactorX;
			b.debandThreshold = &debandThreshold;
			b.vpDebandParams = &deband;
			b.detailPulseParams = &pulse;
			b.textureRestoreParams = &restore;
			b.detailPulseRuns = &pulseRuns;
			b.textureRestoreRuns = &restoreRuns;
			b.detailPulseInactive = &pulseInactive;
			b.textureRestoreInactive = &restoreInactive;
			b.detailPulseAheadSequence = &pulseAhead;
			return b;
		}

		void Release(pl_gpu gpu)
		{
			debander.Release(gpu);
			detailPulse.Release(gpu);
			textureRestore.Release(gpu);
		}
	};

	// The deband and pulse parameters of source frame `sequence` (the planner's, with no vectors).
	double ThresholdFor(uint64_t sequence) { return sequence >= static_cast<uint64_t>(kChangeAt) ? kChangedThreshold : kThreshold; }

	VpDebander::Params DebandFor(uint64_t sequence)
	{
		VpDebander::Params p;
		p.thresholdCodes = ThresholdFor(sequence);
		p.colorDepth = 10;
		p.radiusScale = kH / 1080.0;
		p.sequence = sequence;
		return p;
	}

	DetailPulse::Params PulseFor(uint64_t sequence)
	{
		DetailPulse::Params p;
		p.sequence = sequence;
		p.sceneReader = &NoCutReader;
		return p;
	}

	// Per source frame: the segment's output and debander dispatches, the reference's output and its dispatches for the
	// current deband (slot 0) and the look-ahead deband (inside MeasureAhead), and the isolated slot identity.
	struct FrameResult
	{
		FrameBytes segment, reference;
		unsigned long long segmentDispatches = 0, referenceCurrent = 0, referenceAhead = 0;
		bool slotIdentical = false;
	};

	std::vector<FrameResult> RunProbe(Device& dev)
	{
		std::vector<Picture> pictures;
		for (int k = 0; k <= kFrames; ++k)
			pictures.push_back(MakePicture(dev.gpu, k));   // picture k is source frame k + 1

		ProbeHost host;
		host.gpu = dev.gpu;
		host.dispatch = dev.dispatch;
		SegmentState state;
		std::vector<FrameResult> results;
		{
			EntranceSegment::Segment segment(host, state.Bind());
			VpDebander::Module refDebander, isolated;
			DetailPulse::Module refPulse;
			for (int k = 0; k < kFrames; ++k)
			{
				const uint64_t sequence = static_cast<uint64_t>(k) + 1;
				const Picture& current = pictures[static_cast<size_t>(k)];
				const Picture& next = pictures[static_cast<size_t>(k) + 1];
				FrameResult r;

				// The segment, as the renderer drives it for a picture drawn as itself.
				state.deband = DebandFor(sequence);
				state.debandThreshold = state.deband.thresholdCodes;
				state.pulse = PulseFor(sequence);
				host.next.sequence = sequence + 1;
				host.next.luma = next.luma;
				host.next.chroma = next.chroma;
				host.next.rgbLuma = false;
				EntranceSegment::Request request;
				request.sequence = sequence;
				request.source = &current.frame;
				request.image = &current.frame;
				request.nextSequence = sequence + 1;
				pl_frame frame = current.frame;
				const unsigned long long before = state.debander.Dispatches();
				Assert::IsTrue(segment.Run(request, frame), L"the segment ran");
				r.segmentDispatches = state.debander.Dispatches() - before;
				Assert::AreEqual(sequence + 1, state.pulseAhead, L"precondition: the segment's look-ahead ran for the next frame");
				r.segment = BytesOf(dev.gpu, frame);

				// The reference: the base calls in the base order (Segment::Deband, Segment::DetailLookAhead, pulse Apply).
				const VpDebander::Params deband = DebandFor(sequence);
				const DetailPulse::Params pulse = PulseFor(sequence);
				pl_frame debanded{};
				unsigned long long mark = refDebander.Dispatches();
				Assert::IsTrue(refDebander.Apply(dev.gpu, dev.dispatch, current.frame, deband, debanded, 0), Wide(refDebander.LastError()).c_str());
				r.referenceCurrent = refDebander.Dispatches() - mark;
				mark = refDebander.Dispatches();
				Assert::IsTrue(refPulse.MeasureAhead(dev.gpu, dev.dispatch, next.frame, sequence + 1, pulse, &refDebander, &deband),
					Wide(refPulse.LastError()).c_str());
				r.referenceAhead = refDebander.Dispatches() - mark;
				pl_frame pulsed{};
				Assert::IsTrue(refPulse.Apply(dev.gpu, dev.dispatch, debanded, pulse, pulsed, true), Wide(refPulse.LastError()).c_str());
				r.reference = BytesOf(dev.gpu, pulsed);

				// The isolated identity of the two debands of the next source frame (the look-ahead's parameters, then the
				// current frame's), on a debander of its own: the precondition of any reuse.
				const uint64_t nextSequence = sequence + 1;
				VpDebander::Params aheadParams = DebandFor(sequence);   // the look-ahead runs with the CURRENT frame's parameters
				aheadParams.field = nullptr;
				aheadParams.grainError = nullptr;
				aheadParams.sequence = nextSequence;
				const VpDebander::Params currentParams = DebandFor(nextSequence);
				pl_frame aheadOut{}, currentOut{};
				Assert::IsTrue(isolated.Apply(dev.gpu, dev.dispatch, next.frame, aheadParams, aheadOut, VpDebander::Module::kSlotLookAhead),
					Wide(isolated.LastError()).c_str());
				const FrameBytes aheadBytes = BytesOf(dev.gpu, aheadOut);
				Assert::IsTrue(isolated.Apply(dev.gpu, dev.dispatch, next.frame, currentParams, currentOut, 0), Wide(isolated.LastError()).c_str());
				const FrameBytes currentBytes = BytesOf(dev.gpu, currentOut);
				r.slotIdentical = aheadBytes == currentBytes;

				char text[200];
				snprintf(text, sizeof(text), "source frame %llu: segment %llu deband dispatches; reference current %llu + look-ahead %llu; "
					"look-ahead vs current deband of frame %llu %s",
					static_cast<unsigned long long>(sequence), r.segmentDispatches, r.referenceCurrent, r.referenceAhead,
					static_cast<unsigned long long>(nextSequence), r.slotIdentical ? "bit-identical" : "DIFFER");
				Logger::WriteMessage(text);
				Logger::WriteMessage("\n");
				results.push_back(r);
			}
			refDebander.Release(dev.gpu);
			isolated.Release(dev.gpu);
			refPulse.Release(dev.gpu);
		}
		for (const std::string& e : host.engaged)
			Logger::WriteMessage(("segment fallback engaged: " + e + "\n").c_str());
		state.Release(dev.gpu);
		for (Picture& p : pictures)
		{
			pl_tex_destroy(dev.gpu, &p.luma);
			pl_tex_destroy(dev.gpu, &p.chroma);
		}
		return results;
	}

	TEST_CLASS(EntranceDebandLookAheadProbeTests)
	{
	public:
		// The identity half (expected PASS at the red phase; must stay PASS after HELD).
		// Bar: bit identity (exact bytes), derived: the reuse is only allowed when it changes no picture.
		// - The look-ahead deband (slot kSlotLookAhead, no field, the frame's own sequence) and the current deband (slot 0,
		//   no field: no hold is read) of the same source frame with the same parameters are byte-identical, for every frame
		//   whose look-ahead and current thresholds agree. Negative control: at kChangeAt the look-ahead ran with the old
		//   threshold and the current deband with the new one; the probe requires those to DIFFER (the content is banded with
		//   4-code steps, so a 6- vs 5-code threshold changes the debanded picture), so "identical" is not vacuous.
		// - The segment's pictures (pulse after deband, chroma debanded) equal the base call order's, byte for byte, on
		//   every frame, including the frame after the parameter change.
		BEGIN_TEST_METHOD_ATTRIBUTE(LookAheadDebandIsBitIdenticalToTheCurrentDebandAndTheSegmentMatchesTheBaseOrder)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LookAheadDebandIsBitIdenticalToTheCurrentDebandAndTheSegmentMatchesTheBaseOrder)
		{
			Device dev;
			const std::vector<FrameResult> results = RunProbe(dev);
			Assert::AreEqual(static_cast<size_t>(kFrames), results.size());
			for (int k = 0; k < kFrames; ++k)
			{
				const FrameResult& r = results[static_cast<size_t>(k)];
				const uint64_t nextSequence = static_cast<uint64_t>(k) + 2;
				const bool sameParams = ThresholdFor(nextSequence - 1) == ThresholdFor(nextSequence);
				const std::wstring at = L"source frame " + std::to_wstring(k + 1) + L": ";
				if (sameParams)
					Assert::IsTrue(r.slotIdentical, (at + L"the look-ahead and current debands of the next frame are bit-identical").c_str());
				else
					Assert::IsFalse(r.slotIdentical, (at + L"negative control: a threshold change gives a different deband").c_str());
				Assert::IsTrue(r.segment == r.reference, (at + L"the segment's picture equals the base call order's, byte for byte").c_str());
			}
		}

		// The dispatch-count half (expected FAIL at the red phase: two debands per source frame; PASS after HELD).
		// Bars, derived from the reference's own counts (Dispatches() units are whatever one deband costs; nothing assumed):
		// - one deband of a frame costs referenceCurrent (> 0: otherwise Dispatches() does not count and the probe is void);
		// - source frame 1: no earlier look-ahead, so the segment runs both: current + look-ahead (no invented reuse);
		// - every later frame whose parameters equal its look-ahead's: the current deband is the reused look-ahead output,
		//   so the segment runs the look-ahead of the next frame only: segment == referenceAhead (one deband per frame);
		// - negative control, source frame kChangeAt (threshold changed after its look-ahead ran): no reuse,
		//   segment == referenceCurrent + referenceAhead.
		BEGIN_TEST_METHOD_ATTRIBUTE(DebandRunsOncePerSourceFrameAndAParameterChangeInvalidatesTheReuse)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DebandRunsOncePerSourceFrameAndAParameterChangeInvalidatesTheReuse)
		{
			Device dev;
			const std::vector<FrameResult> results = RunProbe(dev);
			Assert::AreEqual(static_cast<size_t>(kFrames), results.size());
			for (int k = 0; k < kFrames; ++k)
			{
				const FrameResult& r = results[static_cast<size_t>(k)];
				const uint64_t sequence = static_cast<uint64_t>(k) + 1;
				const std::wstring at = L"source frame " + std::to_wstring(sequence) + L": ";
				Assert::IsTrue(r.referenceCurrent > 0, (at + L"Dispatches() counts the deband dispatches").c_str());
				Assert::IsTrue(r.referenceAhead > 0, (at + L"the reference's look-ahead debanded the next frame").c_str());
				const bool lookAheadMatches = sequence > 1 && ThresholdFor(sequence - 1) == ThresholdFor(sequence);
				if (lookAheadMatches)
					Assert::AreEqual(r.referenceAhead, r.segmentDispatches,
						(at + L"one deband per source frame: the current deband reuses the look-ahead's output").c_str());
				else
					Assert::AreEqual(r.referenceCurrent + r.referenceAhead, r.segmentDispatches,
						(at + L"no reuse (no look-ahead yet, or its parameters differ): both debands run").c_str());
			}
		}
	};
}
