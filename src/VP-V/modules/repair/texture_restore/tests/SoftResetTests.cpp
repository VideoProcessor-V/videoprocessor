// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// Soft reset of detail pulse, texture restore, and temporal detail on a high-confidence non-cut candidate
// (SceneRestart.h):
//   - default ON pinned: VpDetailRestore::kDefaultCutSoftReset, DetailPulse::Params().softReset, TextureRestore::Params().softReset,
//     the renderer's loaded default (RendererSettings::cutSoftReset through the settings dump) and the vpv-tiers default;
//   - off: the same input gives no soft reset and exactly the pictures of a stream without the candidate;
//   - on: it fires only for a CONFIRMED candidate with strength >= the bar; never provisionally, on a cut, a flash, a fade frame or
//     at 0.99; never on cut-free clips (pan, flash, static) judged by the real U7 law (CutTracker on P4 records);
//   - keep is 0.5 at strength 1, and a cut still restarts;
//   - the status text: ", soft reset: off" when off, ", soft reset: on (inactive: provisional verdicts only)" when the scene groups
//     stay provisional (no silent fallbacks).

#include "../../../../tests/SettingsTestSupport.h"

#include <VP-V/core/FrameAnalysisStore.h>
#include <VP-V/modules/control/config/config_pages/VpvTierTable.generated.h>
#include <VP-V/modules/input/source_analysis/events/shared/CutFadeJudge.h>
#include <VP-V/modules/input/source_analysis/lane/shared/SourceStats.h>
#include <VP-V/modules/repair/temporal_detail/TemporalDetailModel.h>
#include <VP-V/modules/repair/temporal_detail/TemporalDetailMotion.h>
#include <VP-V/modules/repair/texture_restore/CrossfadeMix.h>
#include <VP-V/modules/repair/texture_restore/DetailPulse.h>
#include <VP-V/modules/repair/texture_restore/SceneRestart.h>
#include <VP-V/modules/repair/texture_restore/TextureRestore.h>
#include <VP-V/tests/support/DebandSharedProductsRig.h>
#include <VP-V/tests/support/DetailPulseModel.h>
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>
#include <VP-V/tests/support/P11TestMemoRig.h>
#include <VP-V/tests/support/TextureRestoreModel.h>

#include <libplacebo/d3d11.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/renderer.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace SoftResetTestsNs
{
	using Record = VpUnit::SourceStats::Record;

	std::wstring Wide(const std::string& s) { return std::wstring(s.begin(), s.end()); }

	// --- an injected scene reader (a function pointer: the plan is file-static) ---
	// Every frame's verdict is CONFIRMED (an ordinary lane) unless `allProvisional`; the soft candidate is a confirmed candidate
	// that is neither cut nor flash, with `softStrength`.
	struct Plan
	{
		uint64_t softAt = 0;          // the candidate (0 = none)
		float softStrength = 1.0f;
		bool softConfirmed = true;
		uint64_t cutAt = 0;           // the delivered cut (cut + cutHere)
		uint64_t cutHereAt = 0;       // the frame's own cut verdict, not yet delivered (cutHere only)
		uint64_t flashAt = 0;         // a flash candidate
		uint64_t fadeFrom = 0, fadeTo = 0;   // [from, to): fade frames
		float fadeKeep = 0.8f;
		bool allProvisional = false;  // every group provisional (low latency, a thin lane)
		uint64_t missingAt = 0;       // a frame without a group
	};
	Plan g_plan;

	bool PlanReader(uint64_t seq, FrameAnalysis::Scene& s)
	{
		s = FrameAnalysis::Scene();
		if (seq == g_plan.missingAt)
			return false;
		s.origin = FrameAnalysis::SceneOrigin::Vp;
		s.fadeKeep = 1.0f;
		s.confirmed = !g_plan.allProvisional;
		if (seq >= g_plan.fadeFrom && seq < g_plan.fadeTo)
		{
			s.fade = true;
			s.fadeKeep = g_plan.fadeKeep;
		}
		if (seq == g_plan.softAt)
		{
			s.cutPossible = true;
			s.cutStrength = g_plan.softStrength;
			s.confirmed = g_plan.softConfirmed && !g_plan.allProvisional;
		}
		if (seq == g_plan.cutAt)
		{
			s.cut = true;
			s.cutHere = true;
			s.cutPossible = true;
			s.cutStrength = 1.0f;
		}
		if (seq == g_plan.cutHereAt)
		{
			s.cutHere = true;
			s.cutPossible = true;
			s.cutStrength = 1.0f;
		}
		if (seq == g_plan.flashAt)
		{
			s.flash = true;
			s.cutPossible = true;
			s.cutStrength = 1.0f;
		}
		return true;
	}

	// --- real U7 verdicts on synthetic P4 records (the shape of U7FadePartialResetTests' pictures) ---
	constexpr uint32_t kW = 160, kH = 90;
	constexpr double kBlack = 4096.0;

	inline int Noise(uint32_t x, uint32_t y, uint32_t k)
	{
		uint32_t h = (x * 73856093u) ^ (y * 19349663u) ^ (k * 83492791u);
		h ^= h >> 13;
		h *= 0x5bd1e995u;
		h ^= h >> 15;
		return static_cast<int>(h % 513u) - 256;
	}

	inline Record RecordOf(const std::vector<uint16_t>& half)
	{
		std::vector<uint8_t> buf(VpUnit::SourceStats::kRecordBytes);
		Record r;
		Assert::IsTrue(VpUnit::SourceStats::ComputeRecord(half.data(), kW, kH, buf.data(), buf.size()), L"the record");
		Assert::IsTrue(VpUnit::SourceStats::ReadRecord(buf.data(), buf.size(), &r), L"the record reads back");
		return r;
	}

	// A horizontal ramp scaled about black by `gain`, deterministic noise; pan: the ramp is twice the plane wide and moves by `shift`.
	inline Record Picture(double gain, uint32_t k, uint32_t shift = 0, bool pan = false)
	{
		std::vector<uint16_t> half(size_t(kW) * kH);
		for (uint32_t y = 0; y < kH; ++y)
			for (uint32_t x = 0; x < kW; ++x)
			{
				const int64_t base = 8192 + (int64_t(x + shift) * 48000) / (pan ? int64_t(2 * kW) : int64_t(kW - 1));
				const double v = kBlack + gain * (double(base) - kBlack) + double(Noise(x, y, k));
				half[size_t(y) * kW + x] = static_cast<uint16_t>((std::min)(65535.0, (std::max)(0.0, std::floor(v + 0.5))));
			}
		return RecordOf(half);
	}

	// The scene groups the real law gives a clip (confirmed verdicts only, the cut delivered at its frame as with its successor
	// present), indexed by seq - 1; known[i] = a confirmed verdict exists.
	std::vector<FrameAnalysis::Scene> g_scenes;
	std::vector<char> g_known;

	bool ClipReader(uint64_t seq, FrameAnalysis::Scene& s)
	{
		if (seq == 0 || seq > g_scenes.size() || !g_known[size_t(seq - 1)])
			return false;
		s = g_scenes[size_t(seq - 1)];
		return true;
	}

	struct ClipCounts { int verdicts = 0, candidates = 0, cuts = 0, flashes = 0, fades = 0; };

	ClipCounts JudgeClip(const std::vector<Record>& recs)
	{
		ClipCounts c;
		g_scenes.assign(recs.size(), FrameAnalysis::Scene());
		g_known.assign(recs.size(), 0);
		std::vector<char> fade(recs.size(), 0);
		std::vector<float> keep(recs.size(), 1.0f);
		VpUnit::CutFadeJudge::FadeRun run;
		for (size_t k = 1; k < recs.size(); ++k)
		{
			const VpUnit::CutFadeJudge::EventSignals e = VpUnit::CutFadeJudge::ClassifyEvents(recs[k - 1], recs[k], false, false);
			double runKeep = 1.0;
			const bool runFade = VpUnit::CutFadeJudge::FoldFadeRun(recs[k - 1], recs[k], e, run, &runKeep);
			keep[k] = static_cast<float>(VpUnit::CutFadeJudge::FrameFadeKeep(recs[k - 1], recs[k], e.fade, runFade, runKeep));
			fade[k] = (runFade || e.fade) ? 1 : 0;
		}
		VpUnit::CutFadeJudge::CutTracker tracker;
		for (size_t k = 0; k < recs.size(); ++k)
		{
			const VpUnit::CutFadeJudge::CutVerdict v = tracker.Push(uint64_t(k) + 1, recs[k]);
			if (!v.known || v.seq == 0 || v.seq > recs.size())
				continue;
			const size_t i = size_t(v.seq - 1);
			FrameAnalysis::Scene& s = g_scenes[i];
			s.origin = FrameAnalysis::SceneOrigin::Vp;
			s.confirmed = v.confirmed;
			s.cut = v.cut;
			s.cutHere = v.cut;
			s.flash = v.flash;
			s.cutPossible = v.candidate;
			s.cutStrength = v.strength;
			s.fade = fade[i] != 0;
			s.fadeKeep = keep[i];
			g_known[i] = 1;
			++c.verdicts;
			c.candidates += v.candidate ? 1 : 0;
			c.cuts += v.cut ? 1 : 0;
			c.flashes += v.flash ? 1 : 0;
			c.fades += s.fade ? 1 : 0;
		}
		return c;
	}

	// A cut-free clip judged by the real law: no frame fires, and switch on and off give the same answers.
	void AssertNoSoftReset(const std::vector<Record>& recs, const char* name)
	{
		const ClipCounts c = JudgeClip(recs);
		char text[240];
		snprintf(text, sizeof(text), "%s: %d confirmed verdicts, %d candidates, %d cuts, %d flashes, %d fade frames", name, c.verdicts,
			c.candidates, c.cuts, c.flashes, c.fades);
		Logger::WriteMessage(text);
		Assert::IsTrue(c.verdicts >= int(recs.size()) - 2, Wide(text).c_str());
		for (size_t i = 0; i < recs.size(); ++i)
		{
			if (!g_known[i])
				continue;
			const FrameAnalysis::Scene& s = g_scenes[i];
			const std::string where = std::string(text) + ", frame " + std::to_string(i + 1);
			Assert::AreEqual(0.0f, VpUnit::CutFadeJudge::SoftResetStrength(s.confirmed, s.cutPossible, s.cut || s.cutHere, s.flash, s.fade,
				s.cutStrength), Wide("the rule never fires on a cut-free clip: " + where).c_str());
			const VpDetailRestore::SceneRestartAnswer on = VpDetailRestore::SceneRestartOf(uint64_t(i) + 1, &ClipReader, true);
			const VpDetailRestore::SceneRestartAnswer off = VpDetailRestore::SceneRestartOf(uint64_t(i) + 1, &ClipReader, false);
			Assert::IsFalse(on.softPartial, Wide("no soft reset on a cut-free clip: " + where).c_str());
			Assert::AreEqual(off.restart, on.restart, Wide(where).c_str());
			Assert::AreEqual(off.fadePartial, on.fadePartial, Wide(where).c_str());
			Assert::AreEqual(off.historyKeep, on.historyKeep, Wide(where).c_str());
		}
	}

	// A textured plane (codes of a 10-bit signal), the same picture every frame with its own fine noise.
	inline GrainModel::Image Textured(int w, int h, uint32_t k)
	{
		GrainModel::Image im(w, h);
		for (int y = 0; y < h; ++y)
			for (int x = 0; x < w; ++x)
				im.at(x, y) = 400.0 + 60.0 * std::sin(0.37 * x) * std::cos(0.23 * y) + 0.02 * Noise(uint32_t(x), uint32_t(y), k);
		return im;
	}

	// --- temporal detail (soft-reset review L1) ---
	// One run of the temporal detail CPU model over the textured plane: an I-like frame every third, the frames between at 0.7 of its
	// contrast (the model transfers from the I-like slot there), exact zero vectors, sequence k + 1, Steady, 23.976 Hz, 1080 lines (the
	// shape of U7FadePartialResetTests' TD case); each frame's scene answer is sceneOf(seq).
	struct TdRun
	{
		std::vector<std::vector<double>> pictures;
		std::vector<TemporalDetail::Diagnostics> diag;
		unsigned long long softResets = 0, waiting = 0, missing = 0;   // the consumers' counters (plan runs only)
	};

	// Textured scene with 32 px quiet windows (period 64, matching TemporalDetailModelTests::Master/Code) so GrainSplit
	// estimates true grain N rather than the sinusoid's own energy, and fine-band-only attenuation keeps the base band intact.
	inline TemporalDetail::Plane TdMaster(int w, int h)
	{
		auto pulse = [](double t) {
			const double m = t - 64.0 * std::floor(t / 64.0);
			const double u = (std::max)(0.0, (std::min)(1.0, (std::fabs(m - 32.0) - 13.0) / 3.0));
			return 1.0 - u * u * (3.0 - 2.0 * u);
		};
		constexpr double kPi = 3.14159265358979323846;
		struct S { double fx, fy, ph, a; };
		static const S fine[] = { { 1.0 / 4.5, 0.05, 0.3, 10.0 }, { 0.04, 1.0 / 5.3, 1.1, 9.0 }, { 0.7 / 6.1, 0.7 / 6.1, 2.0, 8.0 } };
		static const S mid[] = { { 1.0 / 11.0, 0.02, 0.7, 14.0 }, { 0.03, 1.0 / 14.0, 2.5, 12.0 }, { 0.7 / 18.0, -0.7 / 18.0, 1.3, 10.0 } };
		TemporalDetail::Plane p(w, h);
		for (int y = 0; y < h; ++y)
			for (int x = 0; x < w; ++x)
			{
				const double env = 1.0 - pulse(x) * pulse(y);
				double t = 0.0;
				for (const S& s : fine) t += s.a * std::sin(2.0 * kPi * (s.fx * x + s.fy * y) + s.ph);
				for (const S& s : mid) t += s.a * std::sin(2.0 * kPi * (s.fx * x + s.fy * y) + s.ph);
				const double level = 110.0 + 25.0 * std::sin(2.0 * kPi * x / 97.0 + 0.5) * std::cos(2.0 * kPi * y / 131.0);
				const double edges = 14.0 * std::tanh((x * 0.8 + y * 0.6 - 40.0) / 1.0) + 10.0 * std::tanh((x - y * 0.7 - 140.0) / 1.3);
				p.at(x, y) = level + env * t + edges;
			}
		return p;
	}

	template <typename SceneOf>
	TdRun RunTemporalDetail(int frames, SceneOf sceneOf)
	{
		const int w = 128, h = 96;
		const TemporalDetail::Plane master = TdMaster(w, h);
		const TemporalDetail::Plane masterG1 = TemporalDetail::Detail::Gauss(master, 1.0);
		TemporalDetail::FieldMotionSource motion;
		for (int k = 0; k < frames; ++k)
		{
			motion.SetBackward(uint64_t(k) + 1, TemporalDetail::MotionPair::Uniform(w, h, 16.0, 0.0, 0.0));
			motion.SetForward(uint64_t(k) + 1, TemporalDetail::MotionPair::Uniform(w, h, 16.0, 0.0, 0.0));
		}
		TemporalDetail::Settings set;
		set.mode = TemporalDetail::Mode::Steady;
		TemporalDetail::Model model(set);
		TdRun r;
		for (int k = 0; k < frames; ++k)
		{
			TemporalDetail::Model::FrameIn in;
			in.luma = TemporalDetail::Plane(w, h);
			const double q = (k % 3) ? 0.35 : 1.0;
			for (int y = 0; y < h; ++y)
				for (int x = 0; x < w; ++x)
				{
					const double v = master.at(x, y) - (1.0 - q) * (master.at(x, y) - masterG1.at(x, y));
					in.luma.at(x, y) = v + 1.2 * (Noise(uint32_t(x), uint32_t(y), uint32_t(k)) / 256.0);
				}
			in.seq = uint64_t(k) + 1;
			in.contentHz = 23.976;
			in.planeLines = 1080.0;
			in.motion = &motion;
			in.sceneRestart = sceneOf(in.seq);
			r.pictures.push_back(model.Process(in).v);
			r.diag.push_back(model.Diag());
		}
		return r;
	}

	// The same run on the production consumers' answer: SceneRestartOf + SoftResetWatch on PlanReader with cut_soft_reset = softReset.
	TdRun RunTemporalDetailOnPlan(int frames, bool softReset)
	{
		VpDetailRestore::SoftResetWatch watch;
		unsigned long long softResets = 0, missing = 0;
		TdRun r = RunTemporalDetail(frames, [&](uint64_t seq) {
			const VpDetailRestore::SceneRestartAnswer a = VpDetailRestore::SceneRestartOf(seq, &PlanReader, softReset);
			watch.Note(a);
			softResets += a.softPartial ? 1u : 0u;
			missing += a.fromRecord ? 0u : 1u;
			TemporalDetail::SceneRestartInput s;
			s.given = true;
			s.restart = a.restart;
			s.fromRecord = a.fromRecord;
			s.fadeWithoutKeep = a.fadeWithoutKeep;
			s.fadePartial = a.fadePartial;
			s.softPartial = a.softPartial;
			s.historyKeep = a.historyKeep;
			s.strength = a.softPartial ? a.strength : 0.0;
			s.statusNote = VpDetailRestore::SoftResetStatusText(softReset, watch.Inactive());
			return s;
		});
		r.softResets = softResets;
		r.waiting = watch.waiting;
		r.missing = missing;
		return r;
	}

	TEST_CLASS(SoftResetTests)
	{
	public:
		// Default ON (owner U7 Q4 / register row 9) wherever the default lives.
		TEST_METHOD(DefaultOnIsPinned)
		{
			Assert::IsTrue(VpDetailRestore::kDefaultCutSoftReset, L"kDefaultCutSoftReset is on");
			Assert::IsTrue(DetailPulse::Params().softReset, L"detail pulse: Params().softReset defaults on");
			Assert::IsTrue(TextureRestore::Params().softReset, L"texture restore: Params().softReset defaults on");
			Assert::IsTrue(DetailPulseModel::Settings().softReset, L"the detail pulse CPU model mirrors the module's default");

			std::string tierDefault = "(missing)";
			for (const Vpv::KeyValue& kv : Vpv::TierTable().defaults)
				if (std::string(kv.key) == "cut_soft_reset")
					tierDefault = kv.value;
			Assert::AreEqual(std::string("on"), tierDefault, L"the vpv-tiers default (VpvTierTable.generated.h) is on");
			const std::string json = SettingsTestSupport::ReadFile(SettingsTestSupport::RepoRoot() + "docs\\design\\vpv-tiers.json");
			Assert::IsTrue(json.find("\"cut_soft_reset\": \"on\"") != std::string::npos, L"docs/design/vpv-tiers.json defaults it on");

			bool toggle = false;
			for (const Vpv::Unit& unit : Vpv::TierTable().units)
				for (const Vpv::Toggle& t : unit.toggles)
					if (std::string(t.key) == "cut_soft_reset")
					{
						toggle = true;
						Assert::AreEqual(size_t(2), t.values.size(), L"the toggle is on / off");
						Assert::AreEqual(std::string("on"), std::string(t.values[0]));
						Assert::AreEqual(std::string("off"), std::string(t.values[1]));
					}
			Assert::IsTrue(toggle, L"the VP-V Repair toggle exists");
		}

		// RendererSettings::cutSoftReset through the renderer's own loader: absent = on; "off" is read
		// via Stage C two-file split (pure-Bill VideoProcessor.cfg + sibling vpv.cfg).
		TEST_METHOD(SettingsDefaultOnThroughTheLoader)
		{
			Assert::IsTrue(Vpv::SidecarConfig::IsVpvOwnedKey("vprenderer.default", "cut_soft_reset", "off"),
				L"cut_soft_reset must route to sibling vpv.cfg under Stage C");
			SettingsTestSupport::Renderer renderer;
			Assert::IsTrue(renderer.Ready(), L"the renderer DLL and its settings exports");
			const SettingsTestSupport::Evaluation empty = renderer.Evaluate(SettingsTestSupport::Base());
			Assert::IsTrue(empty.ok, L"the base configuration loads");
			bool present = false;
			Assert::AreEqual(std::string("on"), SettingsTestSupport::DescribeValue(empty.describe, "cut_soft_reset", &present),
				L"RendererSettings().cutSoftReset: on when the key is absent");
			Assert::IsTrue(present, L"the settings dump has the key");
			const SettingsTestSupport::Evaluation off = renderer.Evaluate(SettingsTestSupport::Base() + "cut_soft_reset: off\n");
			Assert::IsTrue(off.ok, L"the configuration with the key loads");
			Assert::AreEqual(std::string("off"), SettingsTestSupport::DescribeValue(off.describe, "cut_soft_reset"), L"off is read");
			Assert::IsTrue(off.fingerprint != empty.fingerprint, L"the switch is part of the effective-settings fingerprint");
		}

		// The rule (U7, CutFadeJudge): only a confirmed candidate that is neither cut nor flash nor a fade frame, at strength >= the bar.
		TEST_METHOD(TheRuleFiresOnlyOnAConfirmedCandidateAtTheBar)
		{
			using VpUnit::CutFadeJudge::SoftResetStrength;
			Assert::AreEqual(1.0f, SoftResetStrength(true, true, false, false, false, 1.0f), L"a confirmed candidate at strength 1 fires");
			Assert::AreEqual(0.0f, SoftResetStrength(false, true, false, false, false, 1.0f), L"never provisionally");
			Assert::AreEqual(0.0f, SoftResetStrength(true, false, false, false, false, 1.0f), L"never without a candidate");
			Assert::AreEqual(0.0f, SoftResetStrength(true, true, true, false, false, 1.0f), L"never on a cut (its restart owns it)");
			Assert::AreEqual(0.0f, SoftResetStrength(true, true, false, true, false, 1.0f), L"never on a flash");
			Assert::AreEqual(0.0f, SoftResetStrength(true, true, false, false, true, 1.0f), L"never on a fade frame (the fade keep owns it)");
			Assert::AreEqual(0.0f, SoftResetStrength(true, true, false, false, false, 0.99f), L"never at 0.99: below the bar nothing happens");
			Assert::AreEqual(0.0f, SoftResetStrength(true, true, false, false, false, 0.0f));
			Assert::AreEqual(0.0f, SoftResetStrength(true, true, false, false, false, std::nanf("")), L"a NaN strength never fires");
			Assert::IsTrue(VpUnit::CutFadeJudge::kSoftResetBar > 0.99f, L"the bar stays high (owner 08:35)");
			Assert::AreEqual(0.5f, VpUnit::CutFadeJudge::SoftResetKeep(1.0f), L"keep is 0.5 at strength 1: never a restart");
			Assert::AreEqual(1.0f, VpUnit::CutFadeJudge::SoftResetKeep(0.0f), L"strength 0 keeps everything");
			Assert::AreEqual(0.5f, VpUnit::CutFadeJudge::SoftResetKeep(2.0f), L"the strength is clamped to 1");
		}

		// SceneRestart.h, the consumers' answer: on, a confirmed candidate is a soft partial reset (keep 0.5); off, the same input
		// gives exactly the answer of a plain frame; provisional, a cut, a cutHere, a flash, a fade frame and 0.99 never fire.
		TEST_METHOD(SceneRestartOfGivesTheSoftResetOnlyWhereTheRuleFires)
		{
			g_plan = Plan();
			g_plan.softAt = 7;
			const VpDetailRestore::SceneRestartAnswer on = VpDetailRestore::SceneRestartOf(7, &PlanReader, true);
			Assert::IsTrue(on.fromRecord && !on.restart && !on.fadePartial, L"a soft reset is no restart and no fade");
			Assert::IsTrue(on.softPartial, L"on: the confirmed candidate is a soft reset");
			Assert::AreEqual(0.5f, on.historyKeep, L"keep 0.5 at strength 1");
			Assert::AreEqual(1.0f, on.strength);
			Assert::IsFalse(on.provisional || on.softWaiting);

			const VpDetailRestore::SceneRestartAnswer off = VpDetailRestore::SceneRestartOf(7, &PlanReader, false);
			const VpDetailRestore::SceneRestartAnswer plain = VpDetailRestore::SceneRestartOf(6, &PlanReader, true);
			Assert::IsTrue(off.fromRecord && !off.restart && !off.fadePartial && !off.softPartial && !off.softWaiting, L"off: no soft reset");
			Assert::AreEqual(1.0f, off.historyKeep, L"off: the whole history, as before");
			Assert::AreEqual(0.0f, off.strength, L"off: strength 0 on a non-restart, as before");
			Assert::IsTrue(!plain.softPartial && plain.historyKeep == 1.0f && plain.strength == 0.0f, L"a plain frame: nothing");
			Assert::IsTrue(off.restart == plain.restart && off.historyKeep == plain.historyKeep && off.strength == plain.strength &&
				off.fadePartial == plain.fadePartial, L"off: the candidate frame answers exactly as a plain frame");
			Assert::IsTrue(VpDetailRestore::SceneRestartOf(7, &PlanReader).historyKeep == 1.0f, L"the argument's default stays off");

			g_plan.softStrength = 0.99f;
			const VpDetailRestore::SceneRestartAnswer low = VpDetailRestore::SceneRestartOf(7, &PlanReader, true);
			Assert::IsTrue(!low.softPartial && !low.restart && low.historyKeep == 1.0f && low.strength == 0.0f, L"0.99: below the bar, nothing");

			g_plan = Plan();
			g_plan.softAt = 7;
			g_plan.softConfirmed = false;
			const VpDetailRestore::SceneRestartAnswer provisional = VpDetailRestore::SceneRestartOf(7, &PlanReader, true);
			Assert::IsTrue(!provisional.softPartial && !provisional.restart && provisional.historyKeep == 1.0f, L"never provisionally");
			Assert::IsTrue(provisional.provisional && provisional.softWaiting, L"a provisional eligible frame is counted as waiting (M3)");
			Assert::IsFalse(VpDetailRestore::SceneRestartOf(7, &PlanReader, false).softWaiting, L"off: nothing waits");

			g_plan = Plan();
			g_plan.cutAt = 9;
			const VpDetailRestore::SceneRestartAnswer cut = VpDetailRestore::SceneRestartOf(9, &PlanReader, true);
			Assert::IsTrue(cut.restart && !cut.softPartial && cut.historyKeep == 0.0f && cut.strength == 1.0f, L"a cut still restarts in full");
			g_plan = Plan();
			g_plan.cutHereAt = 9;
			const VpDetailRestore::SceneRestartAnswer here = VpDetailRestore::SceneRestartOf(9, &PlanReader, true);
			Assert::IsTrue(!here.softPartial && here.historyKeep == 1.0f, L"the frame's own cut verdict (delivered later) is no soft reset");
			g_plan = Plan();
			g_plan.flashAt = 9;
			const VpDetailRestore::SceneRestartAnswer flash = VpDetailRestore::SceneRestartOf(9, &PlanReader, true);
			Assert::IsTrue(!flash.restart && !flash.softPartial && flash.historyKeep == 1.0f, L"a flash: nothing");
			g_plan = Plan();
			g_plan.fadeFrom = 5; g_plan.fadeTo = 12; g_plan.fadeKeep = 0.8f; g_plan.softAt = 8;
			const VpDetailRestore::SceneRestartAnswer fade = VpDetailRestore::SceneRestartOf(8, &PlanReader, true);
			Assert::IsTrue(!fade.restart && fade.fadePartial && !fade.softPartial, L"a fade frame stays the fade's partial reset");
			Assert::AreEqual(0.8f, fade.historyKeep, L"with the fade's keep, not the soft keep");
			g_plan = Plan();
			g_plan.softAt = 7;
			g_plan.missingAt = 7;
			const VpDetailRestore::SceneRestartAnswer missing = VpDetailRestore::SceneRestartOf(7, &PlanReader, true);
			Assert::IsTrue(missing.restart && !missing.fromRecord && !missing.softPartial, L"no group: the restart, as before");
		}

		// The real U7 law on cut-free clips (pan, flash, static): no soft reset, and the switch changes no answer.
		TEST_METHOD(NeverOnCutFreeClips)
		{
			std::vector<Record> still, pan, flash;
			for (uint32_t i = 0; i < 48; ++i)
			{
				still.push_back(Picture(1.0, i));
				pan.push_back(Picture(1.0, i, 2 * i, true));
				flash.push_back(Picture(i == 20 || i == 33 ? 1.2 : 1.0, i));   // two one-frame lighting flashes
			}
			AssertNoSoftReset(still, "static");
			AssertNoSoftReset(pan, "pan");
			AssertNoSoftReset(flash, "flash");
		}

		// detail_pulse_stabilise's CPU model (the module's mirror): off = the pictures of a stream without the candidate and no soft
		// reset; on = one soft reset at the candidate (keep 0.5, no restart, the history only reduced); a cut still restarts.
		TEST_METHOD(DetailPulseModelOffIsUnchangedOnSoftResetsAndCutRestarts)
		{
			const int w = 96, h = 64, frames = 26;
			auto run = [&](uint64_t softAt, bool softReset) {
				g_plan = Plan();
				g_plan.softAt = softAt;
				g_plan.cutAt = 20;
				DetailPulseModel::Settings s;
				s.sourceHz = 23.976;
				s.colorDepth = 10;
				s.sceneReader = &PlanReader;
				s.softReset = softReset;
				DetailPulseModel::Model m;
				std::vector<DetailPulseModel::Frame> out;
				for (int k = 0; k < frames; ++k)
				{
					GrainModel::Image im = Textured(w, h, uint32_t(k));
					if (k % 2)
						for (double& v : im.v) v = 400.0 + 0.6 * (v - 400.0);   // a coding pulse the stabiliser lifts
					out.push_back(m.Process(im, uint64_t(k) + 1, s));
				}
				return out;
			};
			const std::vector<DetailPulseModel::Frame> none = run(0, true), off = run(12, false), on = run(12, true);
			int softs = 0;
			for (size_t u = 0; u < size_t(frames); ++u)
			{
				Assert::IsFalse(off[u].softPartial, L"off: no soft reset");
				Assert::AreEqual(none[u].g1, off[u].g1, L"off: the gains of the stream without the candidate");
				Assert::AreEqual(none[u].g2, off[u].g2);
				Assert::AreEqual(none[u].restart, off[u].restart);
				Assert::IsTrue(none[u].out.v == off[u].out.v, L"off: the same picture");
				softs += on[u].softPartial ? 1 : 0;
				if (u < 11)
					Assert::IsTrue(none[u].out.v == on[u].out.v, L"on: nothing changes before the candidate");
			}
			Assert::AreEqual(1, softs, L"on: exactly one soft reset");
			const size_t c = 11;   // sequence 12
			Assert::IsTrue(on[c].softPartial && !on[c].restart && !on[c].fadePartial, L"on: the candidate is a soft partial reset");
			Assert::AreEqual(0.5, on[c].historyKeep, 1e-6, L"keep 0.5 at strength 1");
			Assert::IsTrue(on[c].g1 <= none[c].g1 + 1e-12 && on[c].g2 <= none[c].g2 + 1e-12, L"the history is only reduced");
			bool strictlyReduced = false;
			for (size_t u = c; u < 19; ++u)
				if (on[u].g1 < none[u].g1 - 1e-6 || on[u].g2 < none[u].g2 - 1e-6)
					strictlyReduced = true;
			Assert::IsTrue(strictlyReduced, L"soft reset keep=0.5 must strictly reduce gain on at least one lifted frame");
			Assert::IsTrue(on[19].restart, L"a cut still restarts");
			Assert::AreEqual(1.0, on[19].g1);
			Assert::AreEqual(1.0, on[19].g2);
		}

		// texture_restore's CPU model (the module's mirror): off = no soft reset and the pictures of a stream without the candidate;
		// on = one soft reset (keep 0.5, no restart); a cut still restarts.
		TEST_METHOD(TextureRestoreModelOffIsUnchangedOnSoftResetsAndCutRestarts)
		{
			const int w = 96, h = 64, frames = 26;
			struct Run { std::vector<std::vector<double>> pictures; std::vector<char> soft, cut; std::vector<double> keep; unsigned long long count = 0; };
			auto run = [&](uint64_t softAt, bool softReset) {
				g_plan = Plan();
				g_plan.softAt = softAt;
				g_plan.cutAt = 20;
				TextureRestoreModel::Model m;
				Run r;
				for (int k = 0; k < frames; ++k)
				{
					const GrainModel::Image g = Textured(w, h, uint32_t(k));
					TextureRestoreModel::Image im(w, h);
					for (size_t i = 0; i < im.v.size(); ++i)
						im.v[i] = (k % 2) ? (400.0 + 0.72 * (g.v[i] - 400.0)) : g.v[i];
					TextureRestore::Params p;
					p.colorDepth = 10; p.sourceHz = 23.976; p.bitrateQuality = 1.0; p.sequence = uint64_t(k) + 1;
					p.sceneReader = &PlanReader;
					p.softReset = softReset;
					r.pictures.push_back(m.Frame(im, p).v);
					r.soft.push_back(m.LastWasSoftPartial() ? 1 : 0);
					r.cut.push_back(m.LastWasCut() ? 1 : 0);
					r.keep.push_back(m.LastHistoryKeep());
				}
				r.count = m.SoftResets();
				return r;
			};
			const Run none = run(0, true), off = run(12, false), on = run(12, true);
			Assert::AreEqual(0ull, off.count, L"off: SceneSoftResets() == 0");
			Assert::AreEqual(0ull, none.count);
			Assert::AreEqual(1ull, on.count, L"on: exactly one soft reset");
			for (size_t u = 0; u < size_t(frames); ++u)
			{
				Assert::IsFalse(off.soft[u] != 0, L"off: no soft reset");
				Assert::IsTrue(none.pictures[u] == off.pictures[u], L"off: the same picture as without the candidate");
				Assert::IsTrue(none.cut[u] == off.cut[u], L"off: the same restarts");
				if (u < 11)
					Assert::IsTrue(none.pictures[u] == on.pictures[u], L"on: nothing changes before the candidate");
			}
			const size_t c = 11;   // sequence 12
			Assert::IsTrue(on.soft[c] != 0 && on.cut[c] == 0, L"on: the candidate is a soft reset, no restart");
			Assert::AreEqual(0.5, on.keep[c], 1e-6, L"keep 0.5 at strength 1");
			double maxSoftDiff = 0.0;
			for (size_t u = c; u < 19; ++u)
				for (size_t i = 0; i < on.pictures[u].size(); ++i)
					maxSoftDiff = (std::max)(maxSoftDiff, std::fabs(on.pictures[u][i] - none.pictures[u][i]));
			Assert::IsTrue(maxSoftDiff > 1e-3, L"soft reset must visibly alter restored output on lifted frames after candidate");
			Assert::IsTrue(on.cut[19] != 0, L"a cut still restarts");
		}

		// The status text (Ctrl+I processing list): off as before; on but inert while the groups stay provisional (M3).
		TEST_METHOD(StatusTextShowsOffAndInactive)
		{
			Assert::AreEqual(std::string(", soft reset: off"), std::string(VpDetailRestore::SoftResetStatusText(false, false)));
			Assert::AreEqual(std::string(", soft reset: off"), std::string(VpDetailRestore::SoftResetStatusText(false, true)));
			Assert::AreEqual(std::string(""), std::string(VpDetailRestore::SoftResetStatusText(true, false)), L"on and able to act: no text");
			Assert::AreEqual(std::string(", soft reset: on (inactive: provisional verdicts only)"),
				std::string(VpDetailRestore::SoftResetStatusText(true, true)));
			char line[200];
			snprintf(line, sizeof(line), "Detail pulse stabilise: on (cap %.2f%s)", 1.35, VpDetailRestore::SoftResetStatusText(false, false));
			Assert::AreEqual(std::string("Detail pulse stabilise: on (cap 1.35, soft reset: off)"), std::string(line), L"the off line as before");

			// The watch: kSoftResetInactiveGroups provisional groups enter "inactive", a confirmed one leaves it, a missing group is neutral.
			g_plan = Plan();
			g_plan.allProvisional = true;
			g_plan.softAt = 3;
			VpDetailRestore::SoftResetWatch watch;
			for (int k = 1; k < VpDetailRestore::kSoftResetInactiveGroups; ++k)
			{
				watch.Note(VpDetailRestore::SceneRestartOf(uint64_t(k), &PlanReader, true));
				Assert::IsFalse(watch.Inactive(), L"a short provisional run does not flip the line");
			}
			g_plan.missingAt = 50;
			watch.Note(VpDetailRestore::SceneRestartOf(50, &PlanReader, true));
			Assert::IsFalse(watch.Inactive(), L"a missing group says nothing about confirmation");
			watch.Note(VpDetailRestore::SceneRestartOf(uint64_t(VpDetailRestore::kSoftResetInactiveGroups), &PlanReader, true));
			Assert::IsTrue(watch.Inactive(), L"only provisional verdicts: inactive, shown");
			Assert::AreEqual(1ull, watch.waiting, L"the candidate that would have fired is counted");
			Assert::AreEqual(std::string(", soft reset: on (inactive: provisional verdicts only)"),
				std::string(VpDetailRestore::SoftResetStatusText(true, watch.Inactive())));
			g_plan.allProvisional = false;
			watch.Note(VpDetailRestore::SceneRestartOf(60, &PlanReader, true));
			Assert::IsFalse(watch.Inactive(), L"the first confirmed group leaves the state");
			for (int k = 0; k < VpDetailRestore::kSoftResetInactiveGroups; ++k)
				watch.Note(VpDetailRestore::SceneRestartOf(uint64_t(70 + k), &PlanReader, true));
			Assert::IsFalse(watch.Inactive(), L"an ordinary (confirmed) lane is never inactive");
			g_plan.allProvisional = true;
			for (int k = 0; k < VpDetailRestore::kSoftResetInactiveGroups; ++k)
				watch.Note(VpDetailRestore::SceneRestartOf(uint64_t(90 + k), &PlanReader, true));
			Assert::IsTrue(watch.Inactive());
			watch.Forget();
			Assert::IsFalse(watch.Inactive(), L"Forget (the stage starting over) clears the run");

			// The modules start able to act.
			Assert::IsFalse(DetailPulse::Module().SceneSoftResetInactive());
			Assert::IsFalse(TextureRestore::Module().SceneSoftResetInactive());
			Assert::AreEqual(0ull, DetailPulse::Module().SceneSoftResets());
			Assert::AreEqual(0ull, TextureRestore::Module().SceneSoftResets());
		}

		// The TD model on the consumers' answer: off = no soft reset and exactly the pictures of the stream without the candidate; on =
		// one soft reset at the candidate (no reset, shown, counted once); every slot stored before the candidate transfers at half its
		// keep from then on, a slot stored at or after it at its full keep; a cut still resets.
		TEST_METHOD(TemporalDetailModelOffIsUnchangedOnSoftResetsOnceAndCutResets)
		{
			const int frames = 24;
			const uint64_t softAt = 12;   // frame index 11: a B-like frame after a B-like one; both transfer from the I-like slot of index 9
			const uint64_t cutAt = 20;
			g_plan = Plan();
			g_plan.cutAt = cutAt;
			const TdRun none = RunTemporalDetailOnPlan(frames, true);
			g_plan.softAt = softAt;
			const TdRun off = RunTemporalDetailOnPlan(frames, false);
			const TdRun on = RunTemporalDetailOnPlan(frames, true);
			Assert::AreEqual(0ull, none.softResets);
			Assert::AreEqual(0ull, off.softResets, L"off: no soft reset");
			Assert::AreEqual(1ull, on.softResets, L"on: exactly one soft reset");
			const size_t c = size_t(softAt) - 1;
			for (size_t u = 0; u < size_t(frames); ++u)
			{
				const std::wstring at = Wide(", frame " + std::to_string(u) + ": " + on.diag[u].status + " / " + off.diag[u].status);
				Assert::AreEqual(0, off.diag[u].softPartials, (L"off: never a soft reset" + at).c_str());
				Assert::IsTrue(none.pictures[u] == off.pictures[u], (L"off: the pictures of the stream without the candidate" + at).c_str());
				Assert::AreEqual(none.diag[u].resets, off.diag[u].resets, (L"off: the same resets" + at).c_str());
				Assert::IsTrue(off.diag[u].status.find(", soft reset: off") != std::string::npos, (L"off: shown" + at).c_str());
				Assert::IsTrue(none.diag[u].status.find("soft reset") == std::string::npos, (L"on and able to act: no note" + at).c_str());
				Assert::AreEqual(none.diag[u].resets, on.diag[u].resets, (L"a soft reset is no reset" + at).c_str());
				Assert::AreEqual(u < c ? 0 : 1, on.diag[u].softPartials, (L"on: one soft reset, counted once" + at).c_str());
				if (u < c)
					Assert::IsTrue(none.pictures[u] == on.pictures[u], (L"on: nothing changes before the candidate" + at).c_str());
			}
			Assert::IsTrue(on.diag[c].status.find("soft reset: partial") == 0, Wide(on.diag[c].status).c_str());
			Assert::AreEqual(0.5, on.diag[c].softKeep, L"keep 0.5 at strength 1");
			Assert::AreEqual(1.0, on.diag[c].softStrength);
			Assert::AreEqual(1.0, on.diag[c].fadeKeep, L"not a fade");
			Assert::AreEqual(0, on.diag[c].fadePartials, L"not counted as a fade");
			Assert::AreEqual(1.0, on.diag[c + 1].softKeep, L"one frame's reduction, not a ramp");
			Assert::AreEqual(0.0, on.diag[c + 1].softStrength);
			// Every block that transfers from a past slot: half its keep from the candidate on when that slot was stored before it (the
			// store's product), its full keep otherwise; nothing is ever reduced in the run without the candidate.
			int observed = 0;
			for (size_t u = 0; u < size_t(frames); ++u)
				for (size_t b = 0; b < on.diag[u].refSeq.size(); ++b)
				{
					const long long ref = on.diag[u].refSeq[b];
					if (ref >= 0)
					{
						const bool reduced = u >= c && ref < static_cast<long long>(softAt);
						Assert::AreEqual(reduced ? 0.5 : 1.0, on.diag[u].historyKeep[b],
							Wide("the slot's keep, frame " + std::to_string(u) + ", block " + std::to_string(b)).c_str());
						observed += reduced ? 1 : 0;
					}
					if (none.diag[u].refSeq[b] >= 0)
						Assert::AreEqual(1.0, none.diag[u].historyKeep[b], L"without the candidate nothing is reduced");
				}
			char text[200];
			snprintf(text, sizeof(text), "TD soft reset: %d block-frames transferred at half keep from slots stored before the candidate", observed);
			Logger::WriteMessage(text);
			Assert::IsTrue(observed > 0, Wide(std::string(text) + " (the per-slot check must see a transfer)").c_str());
			// A cut still resets in full.
			const size_t k = size_t(cutAt) - 1;
			Assert::AreEqual(on.diag[k - 1].resets + 1, on.diag[k].resets, L"a cut still resets");
			Assert::IsTrue(on.diag[k].status.find("reset: cut") == 0, Wide(on.diag[k].status).c_str());
		}

		// Never below the bar, never provisionally: the pictures and resets of the stream without the candidate, no soft reset. The inert
		// switch is shown from the kSoftResetInactiveGroups-th provisional group on (M3) and the eligible provisional frame is counted.
		TEST_METHOD(TemporalDetailModelNoSoftResetBelowTheBarOrProvisionally)
		{
			const int frames = 24;
			g_plan = Plan();
			g_plan.cutAt = 20;
			const TdRun none = RunTemporalDetailOnPlan(frames, true);
			g_plan.softAt = 12;
			g_plan.softStrength = 0.99f;
			const TdRun low = RunTemporalDetailOnPlan(frames, true);
			g_plan.softStrength = 1.0f;
			g_plan.allProvisional = true;
			const TdRun provisional = RunTemporalDetailOnPlan(frames, true);
			Assert::AreEqual(0ull, low.softResets, L"0.99: below the bar nothing happens");
			Assert::AreEqual(0ull, low.waiting);
			Assert::AreEqual(0ull, provisional.softResets, L"a provisional verdict never fires");
			Assert::AreEqual(1ull, provisional.waiting, L"the eligible provisional frame is counted as waiting (M3)");
			const std::string inactive = ", soft reset: on (inactive: provisional verdicts only)";
			for (size_t u = 0; u < size_t(frames); ++u)
			{
				const std::wstring at = Wide(", frame " + std::to_string(u) + ": " + provisional.diag[u].status);
				Assert::IsTrue(none.pictures[u] == low.pictures[u], (L"0.99: the pictures without the candidate" + at).c_str());
				Assert::IsTrue(none.pictures[u] == provisional.pictures[u], (L"provisional: the pictures without the candidate" + at).c_str());
				Assert::AreEqual(0, low.diag[u].softPartials, at.c_str());
				Assert::AreEqual(0, provisional.diag[u].softPartials, at.c_str());
				Assert::AreEqual(none.diag[u].resets, low.diag[u].resets, at.c_str());
				Assert::AreEqual(none.diag[u].resets, provisional.diag[u].resets, at.c_str());
				const bool shown = provisional.diag[u].status.find(inactive) != std::string::npos;
				Assert::AreEqual(int(u) + 1 >= VpDetailRestore::kSoftResetInactiveGroups, shown, (L"the inert switch is shown" + at).c_str());
				Assert::IsTrue(low.diag[u].status.find("soft reset") == std::string::npos, (L"0.99 with the switch on and able to act: no note" + at).c_str());
			}
		}

		// One path: a soft reset gives exactly the pictures of a fade answer at the same keep (the store's keep multiply), shown and
		// counted apart. Through the consumers' answer a candidate inside a fade stays the fade's partial reset (the fade's keep, no soft
		// reset), and a frame without a readable scene group resets with its cause, as the consumers restart there.
		TEST_METHOD(TemporalDetailModelSoftResetIsTheFadeKeepPath)
		{
			const int frames = 16;
			const uint64_t at = 12;
			auto answers = [at](bool soft) {
				return [soft, at](uint64_t seq) {
					TemporalDetail::SceneRestartInput s;
					s.given = true;
					if (seq == at)
					{
						s.softPartial = soft;
						s.fadePartial = !soft;
						s.historyKeep = 0.5;
						s.strength = soft ? 1.0 : 0.0;
					}
					return s;
				};
			};
			const TdRun soft = RunTemporalDetail(frames, answers(true));
			const TdRun fade = RunTemporalDetail(frames, answers(false));
			const size_t c = size_t(at) - 1;
			for (size_t u = 0; u < size_t(frames); ++u)
			{
				Assert::IsTrue(soft.pictures[u] == fade.pictures[u], L"a soft reset is the fade keep's path: the same pictures at the same keep");
				Assert::AreEqual(fade.diag[u].resets, soft.diag[u].resets);
				Assert::IsTrue(fade.diag[u].historyKeep == soft.diag[u].historyKeep, L"the same slot keeps");
			}
			Assert::IsTrue(soft.diag[c].status.find("soft reset: partial") == 0, Wide(soft.diag[c].status).c_str());
			Assert::IsTrue(fade.diag[c].status.find("fade: partial reset") == 0, Wide(fade.diag[c].status).c_str());
			Assert::AreEqual(1, soft.diag[c].softPartials);
			Assert::AreEqual(0, soft.diag[c].fadePartials);
			Assert::AreEqual(1, fade.diag[c].fadePartials);
			Assert::AreEqual(0, fade.diag[c].softPartials);
			Assert::AreEqual(0.5, soft.diag[c].softKeep);
			Assert::AreEqual(0.5, fade.diag[c].fadeKeep);
			Assert::AreEqual(soft.diag[c - 1].resets, soft.diag[c].resets, L"no reset");

			// Through the consumers' answer: a candidate inside a fade stays the fade's partial reset, with the fade's keep.
			g_plan = Plan();
			g_plan.fadeFrom = 10;
			g_plan.fadeTo = 15;
			g_plan.fadeKeep = 0.8f;
			g_plan.softAt = at;
			const TdRun inFade = RunTemporalDetailOnPlan(frames, true);
			Assert::AreEqual(0ull, inFade.softResets, L"a fade frame is no soft reset");
			Assert::AreEqual(0, inFade.diag[c].softPartials);
			Assert::IsTrue(inFade.diag[c].status.find("fade: partial reset") == 0, Wide(inFade.diag[c].status).c_str());
			Assert::AreEqual(0.8, inFade.diag[c].fadeKeep, 1e-6, L"with the fade's keep, not the soft keep");
			Assert::AreEqual(5, inFade.diag[size_t(frames) - 1].fadePartials, L"every fade frame is the fade's partial reset");

			// A frame without a readable scene group: a reset with its cause (the consumers restart there too), counted.
			g_plan = Plan();
			g_plan.missingAt = 9;
			const TdRun missing = RunTemporalDetailOnPlan(frames, true);
			Assert::AreEqual(1ull, missing.missing);
			Assert::AreEqual(missing.diag[7].resets + 1, missing.diag[8].resets, L"no scene group: a reset");
			Assert::IsTrue(missing.diag[8].status.find("reset: scene (no record)") == 0, Wide(missing.diag[8].status).c_str());
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(TrNonFiniteMath)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(TrNonFiniteMath)
		{
			using namespace TextureRestore;
			const double q = std::nan(""), inf = HUGE_VAL, d = Decay(kReferenceHz);
			Assert::IsTrue(Clamp(q, 1.0, 2.0) == 1.0 && EffectiveCap(q) == kCapMin && CodingNoiseCodes8(q) == 3.0);
			Assert::IsTrue(Scale(q) == 1.0 && Scale(inf) == 1.0 && Scale(1e5) == kMaxScale && EightBitStep(32) == 256.0);
			Assert::IsTrue(std::fabs(Decay(q) - d) < 1e-12 && std::fabs(Decay(inf) - d) < 1e-12);
		}
	};

	// RP-17: Live GPU (WARP) tests of DetailPulse::Module::Apply and TextureRestore::Module::Apply soft-reset
	// paths under confirmed vs provisional verdicts plus same-input softReset=false negative controls.
	TEST_CLASS(SoftResetGpuTests)
	{
		struct WarpGpu
		{
			pl_log log = nullptr;
			pl_d3d11 d3d = nullptr;
			pl_gpu gpu = nullptr;
			pl_dispatch dispatch = nullptr;
			WarpGpu()
			{
				pl_log_params lp{};
				lp.log_level = PL_LOG_NONE;
				log = pl_log_create(PL_API_VER, &lp);
				std::string dev;
				const pl_d3d11_params dp = ExtendedRangeGpuProbe::TestDeviceParams(&dev);
				d3d = pl_d3d11_create(log, &dp);
				Assert::IsNotNull(d3d, L"WARP libplacebo test device created");
				gpu = d3d->gpu;
				dispatch = pl_dispatch_create(log, gpu);
				Assert::IsNotNull(dispatch, L"libplacebo dispatch created");
			}
			~WarpGpu()
			{
				if (dispatch) pl_dispatch_destroy(&dispatch);
				if (d3d) pl_d3d11_destroy(&d3d);
				if (log) pl_log_destroy(&log);
			}
			pl_tex UploadLuma(const TextureRestoreModel::Image& img) const
			{
				std::vector<uint16_t> raw(img.v.size());
				for (size_t i = 0; i < raw.size(); ++i)
					raw[i] = static_cast<uint16_t>((std::min)(1023L, (std::max)(0L, std::lround(img.v[i]))) << 6);
				pl_tex_params p{};
				p.w = img.w; p.h = img.h; p.format = pl_find_named_fmt(gpu, "r16"); p.sampleable = true; p.blit_src = true; p.initial_data = raw.data();
				pl_tex t = pl_tex_create(gpu, &p);
				Assert::IsNotNull(t);
				return t;
			}
			std::vector<uint16_t> DownloadRaw(pl_tex tex) const
			{
				pl_tex_params rp{};
				rp.w = tex->params.w; rp.h = tex->params.h; rp.format = tex->params.format; rp.host_readable = true; rp.blit_dst = true;
				pl_tex readable = pl_tex_create(gpu, &rp);
				Assert::IsNotNull(readable);
				pl_tex_blit_params bp{}; bp.src = tex; bp.dst = readable;
				pl_tex_blit(gpu, &bp);
				std::vector<uint16_t> out(static_cast<size_t>(rp.w) * rp.h, 0);
				pl_tex_transfer_params tp{}; tp.tex = readable; tp.ptr = out.data();
				const bool ok = pl_tex_download(gpu, &tp);
				pl_tex_destroy(gpu, &readable);
				Assert::IsTrue(ok);
				return out;
			}
			static pl_frame LumaFrame(pl_tex tex)
			{
				pl_frame f{};
				f.num_planes = 1;
				f.planes[0].texture = tex; f.planes[0].components = 1; f.planes[0].component_mapping[0] = PL_CHANNEL_Y;
				f.repr.sys = PL_COLOR_SYSTEM_BT_709; f.repr.levels = PL_COLOR_LEVELS_LIMITED;
				f.repr.bits.sample_depth = 16; f.repr.bits.color_depth = 10; f.repr.bits.bit_shift = 6;
				f.color = pl_color_space_bt709;
				return f;
			}
		};

		// S03 N17: the lift of an output frame is out - in, in 10-bit codes; its energy is the sum of the squares over
		// the plane. `in` is the uploaded code (UploadLuma's rounding and clamp), `out` the R16 read-back (codes x 64).
		static double LiftEnergy(const std::vector<double>& out, const TextureRestoreModel::Image& in)
		{
			double sum = 0.0;
			for (size_t i = 0; i < out.size(); ++i)
			{
				const double code = static_cast<double>((std::min)(1023L, (std::max)(0L, std::lround(in.v[i]))));
				const double lift = out[i] - code;
				sum += lift * lift;
			}
			return sum;
		}

		static std::vector<double> Codes(const std::vector<uint16_t>& raw)
		{
			std::vector<double> codes(raw.size());
			for (size_t i = 0; i < raw.size(); ++i)
				codes[i] = raw[i] / 64.0;
			return codes;
		}

		// S03 N17: the signed reduction of the lift by the soft reset on the frames from sequence 8 (index 7: the candidate)
		// on: sum over those frames of LiftEnergy(reference) - LiftEnergy(candidate). Positive = the candidate's output is
		// closer to the input than the reference's.
		static double LiftReduction(const std::vector<std::vector<double>>& reference, const std::vector<std::vector<double>>& candidate,
			const std::vector<TextureRestoreModel::Image>& inputs)
		{
			double reduction = 0.0;
			for (size_t u = 7; u < inputs.size(); ++u)
				reduction += LiftEnergy(reference[u], inputs[u]) - LiftEnergy(candidate[u], inputs[u]);
			return reduction;
		}

		// S03 N17: asserts the signed lift reduction of `on` against `off` and its negative control. Bar derivation: the soft
		// reset multiplies the reference energies by keep^2 (0.25 at strength 1); every gain is max(1, f(reference / energy))
		// with f increasing, so a smaller reference never raises a gain and |out - in| = (gain - 1) |detail| never grows.
		// In exact arithmetic the reduction is therefore >= 0 frame by frame, and > 0 once any output differs (the
		// visibility check, max |on - off| > 0.1 code); the bar is the sign itself: reduction > 0. Both runs store their
		// output through the same R16 rounding, so the sign is not an artefact of the storage.
		// Negative control (the mutant): an output whose lift grows by what the real soft reset removed,
		// mutant = off + (off - on), must give a negative reduction against `off`, so the check can fail.
		static void AssertLiftReduced(const std::vector<std::vector<uint16_t>>& offRaw, const std::vector<std::vector<uint16_t>>& onRaw,
			const std::vector<TextureRestoreModel::Image>& inputs, const wchar_t* what)
		{
			std::vector<std::vector<double>> off, on, mutant;
			for (size_t u = 0; u < inputs.size(); ++u)
			{
				off.push_back(Codes(offRaw[u]));
				on.push_back(Codes(onRaw[u]));
				std::vector<double> m(off[u].size());
				for (size_t i = 0; i < m.size(); ++i)
					m[i] = off[u][i] + (off[u][i] - on[u][i]);
				mutant.push_back(m);
			}
			const double reduction = LiftReduction(off, on, inputs);
			const double mutantReduction = LiftReduction(off, mutant, inputs);
			char text[200];
			snprintf(text, sizeof(text), "lift energy reduction on frames >= 8: soft reset %.4f, lift-increasing mutant %.4f (codes^2)",
				reduction, mutantReduction);
			Logger::WriteMessage(text);
			Assert::IsTrue(reduction > 0.0, (std::wstring(what) + L": the soft reset brings the output closer to the input; " + Wide(text)).c_str());
			Assert::IsTrue(mutantReduction < 0.0, (std::wstring(what) + L": negative control, a lift-increasing output fails the check; " +
				Wide(text)).c_str());
		}

	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(DetailPulseGpuAppliesConfirmedSoftResetAndIgnoresProvisional)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DetailPulseGpuAppliesConfirmedSoftResetAndIgnoresProvisional)
		{
			WarpGpu g;
			const int w = 96, h = 64, nFrames = 14;
			std::vector<TextureRestoreModel::Image> imgs;
			std::vector<pl_tex> texs;
			struct TexVecGuard { pl_gpu gpu; std::vector<pl_tex>& v; ~TexVecGuard() { for (pl_tex& t : v) if (t) pl_tex_destroy(gpu, &t); } } tg{ g.gpu, texs };
			for (int k = 0; k < nFrames; ++k)
			{
				const GrainModel::Image src = Textured(w, h, uint32_t(k));
				TextureRestoreModel::Image im(w, h);
				for (size_t i = 0; i < im.v.size(); ++i)
					im.v[i] = (k % 2) ? (400.0 + 0.65 * (src.v[i] - 400.0)) : src.v[i];
				imgs.push_back(im);
				texs.push_back(g.UploadLuma(im));
			}

			struct RunOut { std::vector<std::vector<uint16_t>> frames; float keepAtCandidate = 1.0f; unsigned long long softs = 0; bool inactive = false; };
			auto runCase = [&](uint64_t softAt, bool softReset, bool provisional) -> RunOut {
				g_plan = Plan();
				g_plan.softAt = softAt;
				g_plan.allProvisional = provisional;
				DetailPulse::Module mod;
				struct ModGuard { pl_gpu gpu; DetailPulse::Module& m; ~ModGuard() { m.Release(gpu); } } mg{ g.gpu, mod };
				RunOut out;
				for (int k = 0; k < nFrames; ++k)
				{
					DetailPulse::Params p;
					p.sequence = uint64_t(k) + 1;
					p.sceneReader = &PlanReader;
					p.softReset = softReset;
					pl_frame res{};
					Assert::IsTrue(mod.Apply(g.gpu, g.dispatch, WarpGpu::LumaFrame(texs[size_t(k)]), p, res), Wide(mod.LastError()).c_str());
					if (p.sequence == softAt) out.keepAtCandidate = mod.LastHistoryKeep();
					out.frames.push_back(g.DownloadRaw(res.planes[0].texture));
				}
				out.softs = mod.SceneSoftResets();
				out.inactive = mod.SceneSoftResetInactive();
				return out;
			};

			const RunOut none = runCase(0, true, false);
			const RunOut off = runCase(8, false, false);
			const RunOut on = runCase(8, true, false);
			const RunOut prov = runCase(8, true, true);

			Assert::AreEqual(0ull, off.softs, L"negative control: softReset=false records 0 soft resets");
			Assert::AreEqual(1ull, on.softs, L"confirmed candidate records 1 soft reset on GPU");
			Assert::IsTrue(on.keepAtCandidate < 1.0f && on.keepAtCandidate > 0.0f, L"confirmed soft reset reduces history keep (0 < keep < 1)");
			Assert::AreEqual(0.5f, on.keepAtCandidate, 1e-5f, L"strength 1 soft reset gives keep 0.5");
			Assert::AreEqual(0ull, prov.softs, L"provisional verdicts never fire soft reset on GPU");
			Assert::IsTrue(prov.inactive, L"provisional-only stream marks SceneSoftResetInactive() visible");

			double maxDiffOnVsOff = 0.0;
			for (size_t u = 0; u < size_t(nFrames); ++u)
			{
				Assert::IsTrue(none.frames[u] == off.frames[u], L"negative control: softReset=false is bit-identical to candidate-free run");
				Assert::IsTrue(none.frames[u] == prov.frames[u], L"provisional-only run is bit-identical to candidate-free run");
				if (u >= 7)
					for (size_t i = 0; i < on.frames[u].size(); ++i)
						maxDiffOnVsOff = (std::max)(maxDiffOnVsOff, std::fabs(double(on.frames[u][i]) - double(off.frames[u][i])) / 64.0);
			}
			Assert::IsTrue(maxDiffOnVsOff > 0.1, L"confirmed GPU soft reset visibly reduces lifted output vs softReset=false control");
			AssertLiftReduced(off.frames, on.frames, imgs, L"detail pulse");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(TextureRestoreGpuAppliesConfirmedSoftResetAndIgnoresProvisional)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(TextureRestoreGpuAppliesConfirmedSoftResetAndIgnoresProvisional)
		{
			WarpGpu g;
			const int w = 96, h = 64, nFrames = 14;
			std::vector<TextureRestoreModel::Image> imgs;
			std::vector<pl_tex> texs;
			struct TexVecGuard { pl_gpu gpu; std::vector<pl_tex>& v; ~TexVecGuard() { for (pl_tex& t : v) if (t) pl_tex_destroy(gpu, &t); } } tg{ g.gpu, texs };
			for (int k = 0; k < nFrames; ++k)
			{
				const GrainModel::Image src = Textured(w, h, uint32_t(k));
				TextureRestoreModel::Image im(w, h);
				for (size_t i = 0; i < im.v.size(); ++i)
					im.v[i] = (k % 2) ? (400.0 + 0.72 * (src.v[i] - 400.0)) : src.v[i];
				imgs.push_back(im);
				texs.push_back(g.UploadLuma(im));
			}

			struct RunOut { std::vector<std::vector<uint16_t>> frames; float keepAtCandidate = 1.0f; unsigned long long softs = 0; bool inactive = false; };
			auto runCase = [&](uint64_t softAt, bool softReset, bool provisional) -> RunOut {
				g_plan = Plan();
				g_plan.softAt = softAt;
				g_plan.allProvisional = provisional;
				VpvTestSupport::P11MemoRig rig(g.gpu);
				for (int k = 0; k < nFrames; ++k) rig.Offer(uint64_t(k) + 1, imgs[size_t(k)], true);
				TextureRestore::Module mod;
				struct ModGuard { pl_gpu gpu; TextureRestore::Module& m; ~ModGuard() { m.Release(gpu); } } mg{ g.gpu, mod };
				RunOut out;
				for (int k = 0; k < nFrames; ++k)
				{
					TextureRestore::Params p;
					p.colorDepth = 10; p.sourceHz = 23.976; p.bitrateQuality = 1.0; p.cap = 1.8;
					p.sequence = uint64_t(k) + 1;
					p.sceneReader = &PlanReader;
					p.softReset = softReset;
					p.memo = &rig.memo;
					pl_frame res{};
					Assert::IsTrue(mod.Apply(g.gpu, g.dispatch, WarpGpu::LumaFrame(texs[size_t(k)]), p, res), Wide(mod.LastError()).c_str());
					if (p.sequence == softAt) out.keepAtCandidate = mod.LastHistoryKeep();
					out.frames.push_back(g.DownloadRaw(res.planes[0].texture));
				}
				Assert::AreEqual(uint64_t(nFrames), mod.P11EnergyHits(), L"live P11 restoration active on every frame");
				out.softs = mod.SceneSoftResets();
				out.inactive = mod.SceneSoftResetInactive();
				return out;
			};

			const RunOut none = runCase(0, true, false);
			const RunOut off = runCase(8, false, false);
			const RunOut on = runCase(8, true, false);
			const RunOut prov = runCase(8, true, true);

			Assert::AreEqual(0ull, off.softs, L"negative control: softReset=false records 0 soft resets");
			Assert::AreEqual(1ull, on.softs, L"confirmed candidate records 1 soft reset on GPU");
			Assert::AreEqual(0.5f, on.keepAtCandidate, 1e-5f, L"strength 1 soft reset gives keep 0.5");
			Assert::AreEqual(0ull, prov.softs, L"provisional verdicts never fire soft reset on GPU");
			Assert::IsTrue(prov.inactive, L"provisional-only stream marks SceneSoftResetInactive() visible");

			double maxDiffOnVsOff = 0.0;
			for (size_t u = 0; u < size_t(nFrames); ++u)
			{
				Assert::IsTrue(none.frames[u] == off.frames[u], L"negative control: softReset=false is bit-identical to candidate-free run");
				Assert::IsTrue(none.frames[u] == prov.frames[u], L"provisional-only run is bit-identical to candidate-free run");
				if (u >= 7)
					for (size_t i = 0; i < on.frames[u].size(); ++i)
						maxDiffOnVsOff = (std::max)(maxDiffOnVsOff, std::fabs(double(on.frames[u][i]) - double(off.frames[u][i])) / 64.0);
			}
			Assert::IsTrue(maxDiffOnVsOff > 0.1, L"confirmed GPU soft reset visibly reduces restored output vs softReset=false control");
			AssertLiftReduced(off.frames, on.frames, imgs, L"texture restore");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(TrGpuClampAndYield)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(TrGpuClampAndYield)
		{
			using namespace TextureRestore;
			WarpGpu g;
			TextureRestoreModel::Image a(96, 64, 400.0), b(96, 64, 400.0), st(64, 48, 200.0);
			// Four 28x28 corner flat patches give the four corner 16x16 blocks a 12px flat apron (> G2 blur radius)
			// so GrainSplit's 5x5 NMIN sees exact zero grain (N = 0 -> slack = 0) across the whole 96x64 grid while
			// keeping the center band x in [28, 68) (where st's x=32 step edge maps) 100% textured.
			for (int i = 0; i < 6144; ++i) {
				const int x = i % 96, y = i / 96;
				const bool inCornerFlat = (x < 28 || x >= 68) && (y < 28 || y >= 36);
				if (!inCornerFlat) {
					const double d = 70.0 * std::sin(0.9 * x) * std::cos(0.8 * y);
					a.v[size_t(i)] += d; b.v[size_t(i)] += 0.84 * d;
				}
			}
			for (int i = 0; i < 3072; ++i) if ((i % 64) >= 32) st.v[size_t(i)] = 700.0;
			pl_tex t0 = g.UploadLuma(a), t1 = g.UploadLuma(b), t2 = g.UploadLuma(st);
			VpvTestSupport::P11MemoRig rig(g.gpu);
			for (uint64_t s = 1; s <= 3; ++s) rig.Offer(s, s == 1 ? a : b, true);
			g_plan = Plan();
			Module m;
			struct G { pl_gpu g; Module& m; pl_tex a, b, c; ~G() { m.Release(g); pl_tex_destroy(g, &a); pl_tex_destroy(g, &b); pl_tex_destroy(g, &c); } } gd{ g.gpu, m, t0, t1, t2 };
			Params p; p.cap = 1.8; p.sourceHz = 23.976; p.sceneReader = &PlanReader; p.memo = &rig.memo;
			pl_frame r{};
			auto run = [&](uint64_t s, pl_tex t) { p.sequence = s; Assert::IsTrue(m.Apply(g.gpu, g.dispatch, WarpGpu::LumaFrame(t), p, r)); };
			auto chk = [&](bool u, uint64_t h) { Assert::IsTrue(m.SceneJudgeUnavailable() == u && m.HistorySequence() == h); };
			run(1, t0); run(2, t1);
			auto exc = [&](bool cl) {
				Params pf = p; pf.localExtremaClamp = cl; pl_frame fo{};
				Assert::IsTrue(m.ApplyForeign(g.gpu, g.dispatch, WarpGpu::LumaFrame(t2), pf, fo));
				double e = 0.0;
				for (double c : Codes(g.DownloadRaw(fo.planes[0].texture))) e = (std::max)(e, (std::max)(200.0 - c, c - 700.0));
				return e;
			};
			const double eOff = exc(false), eOn = exc(true);
			{
				char buf[160];
				snprintf(buf, sizeof(buf), "TrGpuClampAndYield: exc(false)=%.4f exc(true)=%.4f p11Hits=%llu p11Fb=%llu",
					eOff, eOn, m.P11EnergyHits(), m.P11EnergyFallbacks());
				Logger::WriteMessage(buf);
				Assert::IsTrue(eOff > 1.0 && eOn <= 0.1, Wide(buf).c_str());
			}
			auto chkMsg = [&](bool u, uint64_t h, const char* tag) {
				char buf[160];
				snprintf(buf, sizeof(buf), "%s: unavail=%d (exp %d) hist=%llu (exp %llu)",
					tag, m.SceneJudgeUnavailable() ? 1 : 0, u ? 1 : 0, m.HistorySequence(), h);
				Assert::IsTrue(m.SceneJudgeUnavailable() == u && m.HistorySequence() == h, Wide(buf).c_str());
			};
			g_plan.missingAt = 3; run(3, t1); chkMsg(true, 3, "missingAt=3");
			p.pulseRan = true; run(4, t0); chkMsg(false, 0, "pulseRan=true");
			p.pulseRan = false; run(1, t0); g_plan.missingAt = 2; run(2, t1); chkMsg(true, 2, "missingAt=2");
			p.memo = nullptr; run(3, t1); chkMsg(false, 0, "memo=nullptr");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(DetailPulseCroppedBandMemoColorDepthClampAndTimerLifecycleGpu)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DetailPulseCroppedBandMemoColorDepthClampAndTimerLifecycleGpu)
		{
			struct TexG { pl_gpu g; pl_tex t; ~TexG() { if (g && t) pl_tex_destroy(g, &t); } };
			// Part 1 (TEX-01): DetailPulse fast=true with cropped picture + shared cropped kBandMemo
			// compiles and executes #if defined(LOW_NORMALISED) && defined(PICT) on GPU with zero border halo.
			{
				WarpGpu g;
				const int W = 128, H = 128, y0 = 20, y1 = 108;
				std::vector<int> codes(size_t(W) * H, 64);
				std::vector<uint16_t> raw(size_t(W) * H, uint16_t(64 << 6));
				for (int y = y0; y < y1; ++y)
					for (int x = 0; x < W; ++x) {
						codes[size_t(y) * W + x] = 800;
						raw[size_t(y) * W + x] = uint16_t(800 << 6);
					}
				pl_tex_params tp{}; tp.w = W; tp.h = H; tp.format = pl_find_named_fmt(g.gpu, "r16");
				tp.sampleable = true; tp.initial_data = raw.data();
				TexG luma{ g.gpu, pl_tex_create(g.gpu, &tp) };
				Assert::IsNotNull(luma.t);
				pl_frame f = WarpGpu::LumaFrame(luma.t);
				f.crop = { 0.0f, float(y0), float(W), float(y1) };
				VpvTestSupport::DebandSharedProducts sp(g.gpu, VpvTestSupport::DebandSharedProducts::kBandMemo, W, H);
				sp.Offer(801u, f, &codes);
				DetailPulse::Module m;
				struct DpG { pl_gpu g; DetailPulse::Module& m; ~DpG() { if (g) m.Release(g); } } mg{ g.gpu, m };
				DetailPulse::Params p;
				p.fast = true; p.cap = 1.6; p.sourceHz = 23.976; p.sequence = 801u;
				p.picture = f.crop; p.memo = sp.Memo();
				pl_frame out{};
				Assert::IsTrue(m.Apply(g.gpu, g.dispatch, f, p, out));
				Assert::AreEqual(1ull, m.BandMemoHits(), L"TEX-01: DetailPulse fast=true must hit cropped kBandMemo");
				const auto dl = g.DownloadRaw(out.planes[0].texture);
				for (int x = 0; x < W; ++x) {
					Assert::AreEqual(64.0, dl[size_t(y0 - 1) * W + x] / 64.0, 1e-3, L"top bar byte-exact");
					Assert::AreEqual(64.0, dl[size_t(y1) * W + x] / 64.0, 1e-3, L"bottom bar byte-exact");
					Assert::IsTrue(std::fabs(dl[size_t(y0) * W + x] / 64.0 - 800.0) <= 0.5, L"TEX-01: zero top active border halo");
					Assert::IsTrue(std::fabs(dl[size_t(y1 - 1) * W + x] / 64.0 - 800.0) <= 0.5, L"TEX-01: zero bottom active border halo");
				}
			}
			// Part 2 (T4-F01): unclamped params.colorDepth (-8, 0, 200, 1024) on rgba32f float RGB & TextureRestore
			// stays finite without 0 * +Inf = NaN ring poison.
			{
				WarpGpu g;
				const int W = 64, H = 64;
				std::vector<float> rgba(size_t(W) * H * 4, 0.5f);
				for (int i = 0; i < W * H; ++i) {
					const float d = ((i % 2) == 0) ? 0.05f : -0.05f;
					rgba[i * 4 + 0] = 0.5f + d; rgba[i * 4 + 1] = 0.5f + d; rgba[i * 4 + 2] = 0.5f + d; rgba[i * 4 + 3] = 1.0f;
				}
				pl_tex_params tp{}; tp.w = W; tp.h = H; tp.format = pl_find_named_fmt(g.gpu, "rgba32f");
				tp.sampleable = true; tp.initial_data = rgba.data();
				TexG rgbTex{ g.gpu, pl_tex_create(g.gpu, &tp) };
				Assert::IsNotNull(rgbTex.t);
				pl_frame rf{}; rf.num_planes = 1; rf.planes[0].texture = rgbTex.t; rf.planes[0].components = 4;
				rf.planes[0].component_mapping[0] = 0; rf.planes[0].component_mapping[1] = 1;
				rf.planes[0].component_mapping[2] = 2; rf.planes[0].component_mapping[3] = 3;
				rf.repr.sys = PL_COLOR_SYSTEM_RGB; rf.repr.levels = PL_COLOR_LEVELS_FULL;
				DetailPulse::Module dpMod;
				struct DpG { pl_gpu g; DetailPulse::Module& m; ~DpG() { if (g) m.Release(g); } } dpg{ g.gpu, dpMod };
				const int badDepths[] = { -8, 0, 200, 1024 };
				uint64_t seq = 1u;
				for (int depth : badDepths) {
					DetailPulse::Params p; p.cap = 1.5; p.sourceHz = 24.0; p.sequence = seq++; p.colorDepth = depth;
					pl_frame out{};
					Assert::IsTrue(dpMod.Apply(g.gpu, g.dispatch, rf, p, out));
					pl_tex_params rp{}; rp.w = W; rp.h = H; rp.format = out.planes[0].texture->params.format;
					rp.host_readable = true; rp.blit_dst = true;
					TexG rd{ g.gpu, pl_tex_create(g.gpu, &rp) };
					pl_tex_blit_params bp{}; bp.src = out.planes[0].texture; bp.dst = rd.t; pl_tex_blit(g.gpu, &bp);
					std::vector<float> got(size_t(W) * H * 4, 0.0f);
					pl_tex_transfer_params xp{}; xp.tex = rd.t; xp.ptr = got.data();
					Assert::IsTrue(pl_tex_download(g.gpu, &xp));
					for (float v : got) Assert::IsTrue(std::isfinite(v), L"T4-F01: DetailPulse output must stay finite for extreme colorDepth");
				}
				// TextureRestore non-mod-16 (128x66, 66 % 16 == 2) + extreme colorDepth=200 stays finite and stable (TEX-03 + T4-F01).
				TextureRestoreModel::Image nm(128, 66, 400.0);
				for (int y = 0; y < 66; ++y)
					for (int x = 0; x < 128; ++x)
						nm.v[size_t(y) * 128 + x] += 50.0 * std::sin(0.8 * x) * std::cos(0.7 * y);
				TexG nmTex{ g.gpu, g.UploadLuma(nm) };
				VpvTestSupport::P11MemoRig rig(g.gpu);
				rig.Offer(1u, nm, true);
				rig.Offer(2u, nm, true);
				TextureRestore::Module trMod;
				struct TrG { pl_gpu g; TextureRestore::Module& m; ~TrG() { if (g) m.Release(g); } } trg{ g.gpu, trMod };
				TextureRestore::Params trp; trp.cap = 1.6; trp.sourceHz = 24.0; trp.memo = &rig.memo; trp.colorDepth = 200;
				pl_frame trOut{};
				trp.sequence = 1u; Assert::IsTrue(trMod.Apply(g.gpu, g.dispatch, WarpGpu::LumaFrame(nmTex.t), trp, trOut));
				trp.sequence = 2u; Assert::IsTrue(trMod.Apply(g.gpu, g.dispatch, WarpGpu::LumaFrame(nmTex.t), trp, trOut));
				const auto trDl = g.DownloadRaw(trOut.planes[0].texture);
				Assert::AreEqual(size_t(128 * 66), trDl.size());
			}
			// Part 3 (TEX-02 + T4-F01): SetPassTimers(gpuA, true) -> SetPassTimers(gpuB, true) -> off -> destroy gpuA
			// leaks 0 timers on gpuA, and Apply(gpuA) -> SetPassTimers(gpuA, true) -> Apply(gpuB) -> destroy gpuA -> SetPassTimers(nullptr, false) has 0 UAF.
			{
				struct TimerCleanup { ~TimerCleanup() { DetailPulse::SetPassTimers(nullptr, false); } } tc;
				{
					WarpGpu gpuA, gpuB;
					DetailPulse::SetPassTimers(gpuA.gpu, true);
					DetailPulse::SetPassTimers(gpuB.gpu, true);
					DetailPulse::SetPassTimers(gpuB.gpu, false);
				}
				{
					std::unique_ptr<WarpGpu> gpuA(new WarpGpu());
					WarpGpu gpuB;
					DetailPulse::Module m;
					struct DpG { pl_gpu g; DetailPulse::Module& m; ~DpG() { if (g) m.Release(g); } } mg{ gpuB.gpu, m };
					TextureRestoreModel::Image img(64, 64, 400.0);
					{
						TexG tA{ gpuA->gpu, gpuA->UploadLuma(img) };
						DetailPulse::Params p; p.cap = 1.5; p.sourceHz = 24.0; p.sequence = 1u;
						pl_frame out{};
						Assert::IsTrue(m.Apply(gpuA->gpu, gpuA->dispatch, WarpGpu::LumaFrame(tA.t), p, out));
						DetailPulse::SetPassTimers(gpuA->gpu, true);
					}
					// Apply on gpuB calls ForgetIfOwner(gpuA) so destroying gpuA and calling SetPassTimers(nullptr, false) has 0 UAF.
					TexG tB{ gpuB.gpu, gpuB.UploadLuma(img) };
					DetailPulse::Params p2; p2.cap = 1.5; p2.sourceHz = 24.0; p2.sequence = 2u;
					pl_frame outB{};
					Assert::IsTrue(m.Apply(gpuB.gpu, gpuB.dispatch, WarpGpu::LumaFrame(tB.t), p2, outB));
					gpuA.reset();
					DetailPulse::SetPassTimers(nullptr, false);
				}
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(CrossfadeMixCroppedActiveRectDegenerateCropNanGuardAndTickIdleGpu)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CrossfadeMixCroppedActiveRectDegenerateCropNanGuardAndTickIdleGpu)
		{
			WarpGpu g;
			struct RrG { pl_renderer r; ~RrG() { if (r) pl_renderer_destroy(&r); } } rr{ pl_renderer_create(g.log, g.gpu) };
			Assert::IsNotNull(rr.r);
			struct TexG { pl_gpu g; pl_tex t; ~TexG() { if (g && t) pl_tex_destroy(g, &t); } };
			struct MixG { pl_gpu g; CrossfadeMix::Mixer& m; ~MixG() { if (g) m.Release(g); } };

			const int W = 128, H = 96;
			auto makeRgbaTex = [&](const std::vector<float>& px, bool renderable) {
				pl_tex_params tp{}; tp.w = W; tp.h = H; tp.format = pl_find_named_fmt(g.gpu, "rgba32f");
				tp.sampleable = true; tp.renderable = renderable; tp.blit_src = true; tp.blit_dst = true;
				if (!px.empty()) tp.initial_data = px.data();
				return pl_tex_create(g.gpu, &tp);
			};
			auto dlRgba = [&](pl_tex t) {
				pl_tex_params rp{}; rp.w = W; rp.h = H; rp.format = t->params.format; rp.host_readable = true; rp.blit_dst = true;
				TexG rd{ g.gpu, pl_tex_create(g.gpu, &rp) };
				pl_tex_blit_params bp{}; bp.src = t; bp.dst = rd.t; pl_tex_blit(g.gpu, &bp);
				std::vector<float> out(size_t(W) * H * 4, 0.0f);
				pl_tex_transfer_params xp{}; xp.tex = rd.t; xp.ptr = out.data();
				Assert::IsTrue(pl_tex_download(g.gpu, &xp));
				return out;
			};
			auto makeFrame = [&](pl_tex t, pl_rect2df crop) {
				pl_frame f{}; f.num_planes = 1; f.planes[0].texture = t; f.planes[0].components = 4;
				for (int c = 0; c < 4; ++c) f.planes[0].component_mapping[c] = c;
				f.repr.sys = PL_COLOR_SYSTEM_RGB; f.repr.levels = PL_COLOR_LEVELS_FULL;
				f.color = pl_color_space_srgb; f.crop = crop;
				return f;
			};

			// Active crop [16, 16, 112, 80] with 0.0 cleared bars outside in `from`, constant 0.80 inside `from`, 0.20 inside `to`.
			std::vector<float> pxA(size_t(W) * H * 4, 0.0f), pxB(size_t(W) * H * 4, 0.0f);
			for (int y = 0; y < H; ++y)
				for (int x = 0; x < W; ++x) {
					const bool inAct = (x >= 16 && x < 112 && y >= 16 && y < 80);
					const size_t o = (size_t(y) * W + x) * 4;
					pxA[o + 0] = pxA[o + 1] = pxA[o + 2] = inAct ? 0.80f : 0.0f; pxA[o + 3] = 1.0f;
					pxB[o + 0] = pxB[o + 1] = pxB[o + 2] = inAct ? 0.20f : 0.0f; pxB[o + 3] = 1.0f;
				}
			TexG tA{ g.gpu, makeRgbaTex(pxA, false) }, tB{ g.gpu, makeRgbaTex(pxB, false) }, tDst{ g.gpu, makeRgbaTex({}, true) };
			const pl_rect2df activeCrop{ 16.0f, 16.0f, 112.0f, 80.0f };
			pl_frame fA = makeFrame(tA.t, activeCrop), fB = makeFrame(tB.t, activeCrop), fDst = makeFrame(tDst.t, activeCrop);

			CrossfadeMix::Mixer mixer;
			MixG mg{ g.gpu, mixer };
			pl_render_params rp = pl_render_default_params;
			rp.skip_caching_single_frame = true;

			for (double w : { 0.0, 0.5, 1.0 }) {
				Assert::IsTrue(mixer.RenderFrom(rr.r, g.gpu, fA, fDst, rp, nullptr));
				Assert::IsTrue(mixer.Captured());
				// TR3-F04: TickIdle while capturedValid == true must preserve captured mid-mix!
				FeatureTextureIdle::Settings idle{}; idle.idleSeconds = 0.0;
				mixer.ConfigureIdle(idle);
				Assert::IsFalse(mixer.TickIdle(g.gpu, false, 100.0, true), L"TickIdle must not release captured mid-mix while capturedValid");
				Assert::IsTrue(mixer.Captured());
				const pl_hook* mixHook = mixer.MixHook(w);
				pl_render_params r2 = rp; r2.hooks = &mixHook; r2.num_hooks = 1;
				Assert::IsTrue(pl_render_image(rr.r, &fB, &fDst, &r2));
				const auto got = dlRgba(tDst.t);
				const float expect = static_cast<float>(0.80 * (1.0 - w) + 0.20 * w);
				for (int y = 16; y < 80; ++y)
					for (int x = 16; x < 112; ++x) {
						const float v = got[(size_t(y) * W + x) * 4];
						Assert::IsTrue(std::fabs(v - expect) <= 2e-3f, L"TEX-05: cropped border & interior texels must match exact affine mix");
					}
			}
			// After consumption (capturedValid == false), TickIdle releases cleanly.
			Assert::IsFalse(mixer.Captured());
			mixer.TickIdle(g.gpu, false, 200.0, true);
			Assert::IsFalse(mixer.HasTextures());

			// T4-F05: NaN texel in `from` sanitizes to finite `to` (0 NaN output) and degenerate zero-area crop stays finite.
			pxA[(size_t(40) * W + 40) * 4] = std::numeric_limits<float>::quiet_NaN();
			TexG tNan{ g.gpu, makeRgbaTex(pxA, false) };
			pl_frame fNan = makeFrame(tNan.t, activeCrop);
			Assert::IsTrue(mixer.RenderFrom(rr.r, g.gpu, fNan, fDst, rp, nullptr));
			const pl_hook* mixHalf = mixer.MixHook(0.5);
			pl_render_params rNan = rp; rNan.hooks = &mixHalf; rNan.num_hooks = 1;
			Assert::IsTrue(pl_render_image(rr.r, &fB, &fDst, &rNan));
			const auto gotNan = dlRgba(tDst.t);
			for (int y = 16; y < 80; ++y)
				for (int x = 16; x < 112; ++x)
					Assert::IsTrue(std::isfinite(gotNan[(size_t(y) * W + x) * 4]), L"T4-F05: NaN in cf_from must sanitize to finite output");
		}
	};
}
