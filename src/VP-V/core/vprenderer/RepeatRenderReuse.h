// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Captured-repeat render reuse: the hook contract (WP-24, DRAFT; revised 2026-10-25 after audit M6).
//
// UPSTREAMABLE: standard library + libplacebo's public headers only. A captured repeat (a film
// frame shown again in a 24-in-30 / 30-in-60 signal: the queue's cadenceRepeat) re-runs the whole
// libplacebo render. When nothing that feeds the picture changed since the source frame's first
// present, the picture at the end of PRE_OUTPUT is the same, so only the OUTPUT stage needs to run.
//
// THREE call points in the render loop, one object (an IRepeatReuse; nullptr or NeverReuse = today):
//   1. PrepareFirstPresent(key, hooks)  - after hook assembly, before the draw: decides this refresh
//      (a repeat: reuse or not) and, on a first present that will repeat, may append a capture hook.
//   2. TryDrawRepeat(key, renderer, destination, params) - the FIRST statement of the draw callback
//      (the Draw passed to NlsHookRecovery::RenderOwned): true = drawn from the cache, return.
//   3. NoteRendered(key, rendered) - after the draw: the reference for the frame's repeats.
// Everything else in the loop runs on every refresh as before (presentation, overlays, telemetry,
// Present). KeyFrom() builds the generic part of the key from the frame the loop already has.

#include <libplacebo/renderer.h>

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace RepeatRenderReuse
{
	// FNV-1a over raw bytes; floats by their bits (exact: any change refuses).
	class Signature
	{
	public:
		Signature& Bytes(const void* data, size_t size)
		{
			const unsigned char* p = static_cast<const unsigned char*>(data);
			for (size_t i = 0; i < size; ++i)
			{
				m_value ^= p[i];
				m_value *= 1099511628211ull;
			}
			return *this;
		}
		template <class T> Signature& Add(const T& value) { return Bytes(&value, sizeof(T)); }
		Signature& Add(const std::string& text) {
			Add(text.size());
			return Bytes(text.data(), text.size());
		}
		Signature& Add(const pl_rect2df& r)
		{
			return Add(r.x0).Add(r.y0).Add(r.x1).Add(r.y1);
		}
		Signature& Add(const pl_bit_encoding& b)
		{
			return Add(b.sample_depth).Add(b.color_depth).Add(b.bit_shift);
		}
		Signature& Add(const pl_dovi_metadata& d)
		{
			Add(d.nonlinear.m).Add(d.linear.m).Add(d.nonlinear_offset);
			for (int c = 0; c < 3; ++c)
			{
				const auto& comp = d.comp[c];
				Add(comp.num_pivots).Add(comp.pivots).Add(comp.method).Add(comp.poly_coeffs)
					.Add(comp.mmr_order).Add(comp.mmr_constant).Add(comp.mmr_coeffs);
			}
			return *this;
		}
		Signature& Add(const pl_color_repr& r)
		{
			Add(r.sys).Add(r.levels).Add(r.alpha).Add(r.bits).Add(r.dovi != nullptr);
			if (r.dovi != nullptr)
				Add(*r.dovi);
			return *this;
		}
		Signature& Add(const pl_cie_xy& xy)
		{
			return Add(xy.x).Add(xy.y);
		}
		Signature& Add(const pl_raw_primaries& p)
		{
			return Add(p.red).Add(p.green).Add(p.blue).Add(p.white);
		}
		Signature& Add(const pl_hdr_bezier& bz)
		{
			Add(bz.target_luma).Add(bz.knee_x).Add(bz.knee_y).Add(bz.num_anchors);
			const uint8_t n = bz.num_anchors <= 15u ? bz.num_anchors : uint8_t(15u);
			for (uint8_t i = 0; i < n; ++i)
				Add(bz.anchors[i]);
			return *this;
		}
		Signature& Add(const pl_hdr_metadata& h)
		{
			return Add(h.prim).Add(h.min_luma).Add(h.max_luma).Add(h.max_cll).Add(h.max_fall)
				.Add(h.scene_max[0]).Add(h.scene_max[1]).Add(h.scene_max[2]).Add(h.scene_avg)
				.Add(h.ootf).Add(h.max_pq_y).Add(h.avg_pq_y);
		}
		Signature& Add(const pl_color_space& c)
		{
			return Add(c.primaries).Add(c.transfer).Add(c.hdr);
		}
		Signature& Add(const pl_overlay_part& p)
		{
			return Add(p.src).Add(p.dst).Add(p.color[0]).Add(p.color[1]).Add(p.color[2]).Add(p.color[3]);
		}
		uint64_t Value() const { return m_value; }
	private:
		uint64_t m_value = 14695981039346656037ull;
	};

	struct RepeatFrameKey
	{
		uint64_t sourceSequence = 0;      // the queued source frame (a repeat carries its frame's)
		bool cadenceRepeat = false;       // the queue marked this refresh a captured repeat
		bool nextIsRepeat = false;        // the queue already holds a repeat of this frame (arming)
		uint64_t frameGeneration = 0;     // stream generation (reset/resync moves it)
		uint64_t settingsGeneration = 0;  // render settings / profile / shader selection applied
		uint64_t geometry = 0;            // source crop, target crop, target size
		uint64_t colour = 0;              // source and target repr/colour (+HDR/DV metadata), LUT generation
		uint64_t overlays = 0;            // overlays baked into the picture (the IMAGE's overlays)
		uint64_t hookState = 0;           // every hook before OUTPUT and its parameter values
		bool hookStateOpaque = false;     // a hook before OUTPUT whose state cannot be known: never reuse
		uint64_t extension = 0;           // anything a fork adds (VP: re-base, LUT stage, subtitles, fallbacks)
		bool temporalRenderState = false; // per-RENDER temporal state: peak detection, deband grain, mixing, ...
		std::string opaqueDetail;         // what made hookStateOpaque (for the status line)
	};

	// The generic key from what the loop has at the draw. Target overlays are NOT hashed: they are
	// drawn again on every refresh (audit L3). lutGeneration: the host's LUT identity (a counter or
	// a file-version hash) instead of the pl_custom_lut pointer (ABA, audit H2).
	inline RepeatFrameKey KeyFrom(uint64_t sourceSequence, bool cadenceRepeat, bool nextIsRepeat, uint64_t frameGeneration,
		uint64_t settingsGeneration, const pl_frame& image, const pl_frame& target, const pl_render_params& params,
		uint64_t lutGeneration)
	{
		RepeatFrameKey k;
		k.sourceSequence = sourceSequence;
		k.cadenceRepeat = cadenceRepeat;
		k.nextIsRepeat = nextIsRepeat;
		k.frameGeneration = frameGeneration;
		k.settingsGeneration = settingsGeneration;
		const pl_tex fb = target.num_planes > 0 ? target.planes[0].texture : nullptr;
		Signature gSig;
		gSig.Add(image.crop).Add(target.crop).Add(fb ? fb->params.w : 0).Add(fb ? fb->params.h : 0)
			.Add(image.rotation).Add(image.num_planes);
		for (int i = 0; i < image.num_planes && i < PL_MAX_PLANES; ++i)
		{
			const pl_plane& pl = image.planes[i];
			gSig.Add(pl.flipped).Add(pl.shift_x).Add(pl.shift_y).Add(pl.components)
				.Add(pl.component_mapping[0]).Add(pl.component_mapping[1])
				.Add(pl.component_mapping[2]).Add(pl.component_mapping[3]);
		}
		k.geometry = gSig.Value();
		const pl_color_adjustment adj = params.color_adjustment ? *params.color_adjustment : pl_color_adjustment_neutral;
		Signature cSig;
		cSig.Add(image.repr).Add(image.color).Add(target.repr).Add(target.color)
			.Add(image.lut != nullptr).Add(image.lut_type).Add(image.lut ? image.lut->signature : uint64_t(0))
			.Add(target.lut != nullptr).Add(target.lut_type).Add(target.lut ? target.lut->signature : uint64_t(0))
			.Add(params.lut != nullptr).Add(params.lut_type).Add(params.lut ? params.lut->signature : uint64_t(0))
			.Add(lutGeneration)
			.Add(adj.brightness).Add(adj.contrast).Add(adj.saturation)
			.Add(adj.hue).Add(adj.gamma).Add(adj.temperature)
			.Add(params.disable_linear_scaling).Add(params.sigmoid_params != nullptr);
		if (params.sigmoid_params != nullptr)
			cSig.Add(params.sigmoid_params->center).Add(params.sigmoid_params->slope);
		cSig.Add(params.deband_params != nullptr);
		if (params.deband_params != nullptr)
			cSig.Add(params.deband_params->iterations).Add(params.deband_params->threshold)
				.Add(params.deband_params->radius).Add(params.deband_params->grain);
		cSig.Add(params.color_map_params != nullptr);
		if (const pl_color_map_params* cm = params.color_map_params)
		{
			cSig.Add(std::string(cm->tone_mapping_function && cm->tone_mapping_function->name ? cm->tone_mapping_function->name : ""))
				.Add(std::string(cm->gamut_mapping && cm->gamut_mapping->name ? cm->gamut_mapping->name : ""))
				.Add(cm->tone_mapping_param)
				.Add(cm->inverse_tone_mapping)
				.Add(cm->lut_size)
				.Add(cm->visualize_lut)
				.Add(cm->contrast_recovery)
				.Add(cm->contrast_smoothness)
				.Add(cm->metadata)
				.Add(cm->show_clipping);
#if defined(VP_LIBPLACEBO_BETA)
			cSig.Add(cm->mastering_clip)
				.Add(cm->film_strength)
				.Add(cm->dynamic_target)
				.Add(cm->vp_gamut_compression);
#endif
#if defined(PL_COLOR_MAP_PARAMS_VPV_IDENTITY_PQ_PASSTHROUGH)
			cSig.Add(cm->vpv_identity_pq_passthrough);
#endif
		}
		k.colour = cSig.Value();
		Signature o;
		o.Add(image.num_overlays);
		for (int i = 0; i < image.num_overlays; ++i)
		{
			const pl_overlay& ov = image.overlays[i];
			o.Add(static_cast<const void*>(ov.tex)).Add(ov.mode).Add(ov.repr).Add(ov.color).Add(ov.coords).Add(ov.num_parts);
			for (int p = 0; p < ov.num_parts; ++p)
				o.Add(ov.parts[p].src).Add(ov.parts[p].dst).Add(ov.parts[p].color);
		}
		k.overlays = o.Value();
		k.temporalRenderState = params.peak_detect_params != nullptr ||
			(params.deband_params != nullptr && params.deband_params->grain > 0.0f) ||   // audit L2: temporal grain
			params.frame_mixer != nullptr;
		return k;
	}

	enum class Refusal : int
	{
		None = 0,
		Disabled,
		NotRepeat,
		OtherSource,
		NoCache,
		StreamChanged,
		SettingsChanged,
		GeometryChanged,
		ColourChanged,
		OverlaysChanged,
		HookStateChanged,
		HookStateOpaque,   // a pre-OUTPUT hook whose state cannot be known (persistent: shown with its name)
		ExtensionChanged,
		TemporalState,
		DrawFailed,
	};
	constexpr int kRefusalCount = 15;

	inline const char* Describe(Refusal r)
	{
		static const char* const names[kRefusalCount] = { "reused", "off", "not a repeat", "other source frame",
			"no cached picture", "stream changed", "settings changed", "geometry changed", "colour changed",
			"overlays changed", "hook state changed", "hook state not known", "extension changed",
			"temporal state active", "reuse draw failed" };
		const int i = static_cast<int>(r);
		return i >= 0 && i < kRefusalCount ? names[i] : "unknown";
	}

	// Persistent reasons (arming then stops: no copy without a possible reuse, audit H1).
	inline bool Persistent(Refusal r) { return r == Refusal::HookStateOpaque || r == Refusal::TemporalState; }

	struct Decision
	{
		bool reuse = false;
		Refusal refusal = Refusal::Disabled;
	};

	struct RepeatReuseRules
	{
		static Decision Compare(const RepeatFrameKey& cached, bool cacheValid, const RepeatFrameKey& now)
		{
			Decision d;
			d.refusal = !now.cadenceRepeat ? Refusal::NotRepeat :
				now.sourceSequence == 0 || now.sourceSequence != cached.sourceSequence ? Refusal::OtherSource :
				now.hookStateOpaque || cached.hookStateOpaque ? Refusal::HookStateOpaque :
				now.temporalRenderState || cached.temporalRenderState ? Refusal::TemporalState :
				!cacheValid ? Refusal::NoCache :
				now.frameGeneration != cached.frameGeneration ? Refusal::StreamChanged :
				now.settingsGeneration != cached.settingsGeneration ? Refusal::SettingsChanged :
				now.geometry != cached.geometry ? Refusal::GeometryChanged :
				now.colour != cached.colour ? Refusal::ColourChanged :
				now.overlays != cached.overlays ? Refusal::OverlaysChanged :
				now.hookState != cached.hookState ? Refusal::HookStateChanged :
				now.extension != cached.extension ? Refusal::ExtensionChanged : Refusal::None;
			d.reuse = d.refusal == Refusal::None;
			return d;
		}
	};

	struct Stats
	{
		uint64_t repeats = 0, reused = 0, captures = 0;
		uint64_t refusals[kRefusalCount] = {};
		Refusal last = Refusal::None;
		std::string lastDetail;   // e.g. the opaque hook's name
		void Note(bool repeat, const Decision& d, const std::string& detail = std::string())
		{
			if (!repeat)
				return;
			++repeats;
			if (d.reuse)
				++reused;
			else
			{
				++refusals[static_cast<int>(d.refusal)];
				last = d.refusal;
				lastDetail = detail;
			}
		}
		std::string Line() const
		{
			std::string s = "Repeats reused: " + std::to_string(reused) + " of " + std::to_string(repeats);
			if (repeats > reused)
			{
				s += std::string(" (last refusal: ") + Describe(last);
				if (!lastDetail.empty())
					s += ": " + lastDetail;
				s += ")";
			}
			return s;
		}
	};

	class IRepeatReuse
	{
	public:
		virtual ~IRepeatReuse() = default;
		virtual void PrepareFirstPresent(const RepeatFrameKey& key, std::vector<const pl_hook*>& hooks) = 0;
		virtual bool TryDrawRepeat(const RepeatFrameKey& key, pl_renderer renderer, const pl_frame& destination,
			const pl_render_params& params) = 0;
		virtual void NoteRendered(const RepeatFrameKey& key, bool rendered) = 0;
		virtual const Stats& GetStats() const = 0;
	};

	// Upstream default: never reuses (today's behaviour), counts the repeats it saw.
	class NeverReuse final : public IRepeatReuse
	{
	public:
		void PrepareFirstPresent(const RepeatFrameKey& key, std::vector<const pl_hook*>&) override
		{
			m_stats.Note(key.cadenceRepeat, Decision{});
		}
		bool TryDrawRepeat(const RepeatFrameKey&, pl_renderer, const pl_frame&, const pl_render_params&) override { return false; }
		void NoteRendered(const RepeatFrameKey&, bool) override {}
		const Stats& GetStats() const override { return m_stats; }
	private:
		Stats m_stats;
	};
}
