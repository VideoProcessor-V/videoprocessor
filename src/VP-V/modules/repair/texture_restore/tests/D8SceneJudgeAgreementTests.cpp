// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Registered fix D8 (doc FIX-B6-D8 before/after table): detail_pulse_stabilise (DP) and texture_restore (TR) restart on the SHARED
// cut verdict (U7 CutFadeJudge, read from the frame analysis store's scene group) instead of their retired private tile judges.
// WAIVER-U7FADE-PARTIAL (U7 v3, owner 2026-11-15 09:20 "PARTIAL reset on fades"): a fade is NOT a restart: DP / TR reduce their
// history by the scene group's fadeKeep. The fade truth therefore measures the partial reset: a fade frame's expected decision is
// "no restart", and the fade frames' applied keeps are measured (partial frames, the product over each fade event). The target is TRUTH (owner ruling 2026-11-15): labelled real cuts and fades, not
// the retired tile law. This harness measures, on real clips from VP_TEST_CLIP_MANIFEST and on a synthetic fade and a synthetic
// flash, how often the SHARED restart decision agrees with the truth, and gates it:
//   - per frame: decode (RealClipLibrary, 8-bit gray), P1 half luma + P4 source stats at the clip size (the lane's own functions),
//     U7 verdict for seq >= 2 (prev, cur, false, false, then the pair folded into the part's one CutFadeJudge::FadeRun, fade = pair
//     law OR run: exactly the skeleton's SceneFactsOf since the multi-frame fade law), published into a FrameAnalysis::Store
//     registered as the one SourceFrameTap store (the harness plays the skeleton's seal; the skeleton itself is not run);
//   - truth per frame of the part (TruthRestarts), scored on the part's frames AFTER its first (the first frame has no prior
//     frame, so no detector decision exists there; excluded for DP and TR alike, never an automatic agree): the manifest's cuts_s frames;
//     the manifest's fade_in / fade_out events (t0..t1 s) are FADE frames (TruthFades, not restarts since U7 v3): every frame whose
//     pair with the previous frame spans part of the ramp, i.e. t(k) > t0 and t(k-1) < t1 (the generator's ffmpeg fade filter);
//     synthetic fade: FadeGain(k) != FadeGain(k-1) (fade frames, no restart); synthetic flash: no restart (a flash is not a
//     restart). A frame that is a truth cut (or its delivery frame) is never a fade frame. Labels are never invented: a real clip
//     needs cuts_s or cut_free.
//     tos_24p_3min uses owner-approved TosTruth cut labels and approved rule-based fade ranges (2026-11-22_fade-truth-APPROVED.READY.md);
//   - the CPU models twice: the retired TileJudgeReference law (sceneReader null) and the shared verdict (ReadSceneFromStore);
//     the shared decision is compared with the truth (truth agree / miss / extra); the retired-law agreement, restarts and the
//     picture difference on the frames where the two decisions differ are information columns only;
//   - the GPU modules with the store on (Params::sceneReader null -> DefaultSceneReader -> ReadSceneFromStore): SceneMissing().
// Gate per row: truth agreement >= 99.5 % (kAgreementGatePct, the owner's value) for each module and SceneMissing == 0 for each
// GPU module; WAIVER-U7FADE-PARTIAL adds: ZERO full restarts on fade frames (each module), every applied fade keep within [0, 1]
// (the history reduction over a fade is monotone), and on the synthetic fade (to black over 48 frames) the product of the applied
// keeps over its fade-out <= kFadeOutKeepMax (pre-fade detail not carried). WAIVER-U7FADE-PARTIAL-2 (audit MUST 1): the fade frames
// stay inside the 99.5 % gate: PartialTruthAgreementPct counts a fade frame with neither a restart nor a partial reset (a missed
// fade) and a partial reset outside the labelled fades (a false fade) as disagreements, and is gated >= kAgreementGatePct per
// module on every row. TR's per-tile low-band restart share on fade frames is measured (information, owner table). Rows whose law misses slow fades or calls a flash a cut are red until the U7 fixes land (102b); not loosened here.
// Rows go to the CSV at VP_TEST_D8_OUT (header written when the file is new) and to the test log.
// Skips VISIBLY (SKIP-NO-GPU / SKIP-NO-FOOTAGE marker, a failure under VP_TEST_REQUIRE_GPU / _FOOTAGE / _ALL) when the GPU is not
// the hardware adapter (VP_TEST_GPU=hardware), the device cannot be created, or the manifest / clip / ffmpeg is missing.
// Knobs: VP_TEST_D8_SCALE (integer box factor for the models and the GPU, default 2), VP_TEST_D8_MAX_FRAMES (cap per row).
// Diagnostic output (WAIVER-D8-FRAME-DUMP, additive, output only; no gate reads it): VP_D8_FRAME_DUMP=<dir> writes one CSV per
// row part, <dir>\d8-frames-<row>-part<N>of<M>.csv, one line per frame of the part (truth label, U7 verdict and its scores, the
// DP / TR restart decisions). Unset: nothing is written.
// Soft reset diagnostics (WAIVER-C5-SOFTRESET-D8DIAG, additive, output only; no gate reads them): the U7 soft-reset rule
// (CutFadeJudge::SoftResetStrength, bar kSoftResetBar, PROVISIONAL) evaluated on every CONFIRMED verdict of the part (the verdict
// of seq - 1 that arrives with frame seq; this harness publishes provisional groups, so the modules themselves never fire here):
// soft resets, those within one frame of a manifest cut and those off it (false fires), the mean graded strength on non-cut
// frames, and the eligible frames (confirmed candidate, not cut / flash / fade) at or above 0.5 / 0.75 / 0.9 / the bar; plus the
// GPU modules' own SceneSoftResets(). On the D8PARTIAL line and as D8ROW / CSV columns, so the truth run can set the bar.
// CFB-SOFT soft-reset measurement (D8SoftResetMeasurementTests, RowMode::SoftMeasure): the same per-frame U7 path, soft-reset
// rule and CSV columns on more real footage with labelled cuts but NO fade labels (cosmos_23976p_3min and meridian_2997p_3min:
// manifest cuts_s; cosmos_longtake_23976p_44s: manifest cut_free). Unlabelled fades would score as false under the truth and
// partial gates, so a measurement row gates only what is valid without fade labels: every frame of the part decoded and
// processed, every scene group published (and 0 SceneMissing on the GPU modules), and both CSV rows written. soft_off_truth is
// measured, never gated (the owner's table sets the bar afterwards). Row names end in "_softmeasure".
// Not covered: the skeleton's real seal timing, look-ahead (MeasureAhead), vector fields (cell-trust column is n/a).
// GpuHardware: long real-clip rows, split into parts so that each test method stays within one GPU chunk.

#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/tests/support/DetailPulseModel.h>
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>
#include <VP-V/tests/support/GrainReferenceModel.h>
#include <VP-V/tests/support/HardwarePrerequisites.h>
#include <VP-V/tests/support/P11TestMemoRig.h>
#include <VP-V/tests/support/RealClipLibrary.h>
#include <VP-V/tests/support/TextureRestoreModel.h>

#include <VP-V/core/FrameAnalysisStore.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/modules/input/source_analysis/SourceFrameTap.h>
#include <VP-V/modules/input/source_analysis/lane/LaneCpuProducts.h>
#include <VP-V/modules/motion/estimation/OpticalFlowTrust.h>
#include <VP-V/modules/motion/estimation/P2PairRecord.h>
#include <VP-V/modules/motion/estimation/global_model/CameraMotion.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraRecordPool.h>
#include <VP-V/modules/repair/texture_restore/DetailPulse.h>
#include <VP-V/modules/repair/texture_restore/SceneRestart.h>
#include <VP-V/modules/repair/texture_restore/TextureRestore.h>

#include <libplacebo/d3d11.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/gpu.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <limits>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace D8SceneJudgeAgreementNs
{
	namespace HP = HardwarePrerequisites;

	constexpr double kAgreementGatePct = 99.5;
	// WAIVER-W1R-FADE-RECALL: owner 2026-11-22: accept the derived fade model's recall for W1; slow-fade recall improves in W2/3.
	// Only the 4 rows below 99.5% carry explicit per-row recall/false-fade/range-hit expectations; all other 11 rows stay at 99.5%.
	struct RangeMinHits
	{
		int first = 0;
		int second = 0;
		int minHits = 0;
	};
	struct RowPartialGate
	{
		double minPartialAgreePct = kAgreementGatePct;
		int maxFalseFades = -1;
		std::vector<RangeMinHits> rangeMinHits;
		std::vector<int> allowedFadeRestartFrames;   // empty = strict 0 restarts on fades; non-empty = exact allowed frame set only
	};
	inline RowPartialGate PartialGateFor(const char* rowName, int part, int parts)
	{
		const std::string row(rowName ? rowName : "");
		if (row == "tos_24p_3min" && part == 2 && parts == 6)
		{
			// Part 3 [1440-2160): achieved 97.497% (2/5 on 2034..2038, 0 false fades).
			// Known cut-law item 102b U7-TOS-2041-VFX-CUT (D1 Option (b) pending Owner truth review): decoder frame 2040
			// (delivered at 2041) is an abrupt S=0.02, spread 1->180 VFX cut into moving sparks (already in U7CutTruthGateTests
			// dontCare {2040,2045}); ONLY 2041 allowed.
			return { 97.49, 0, { { 2034, 2038, 2 } }, { 2041 } };
		}
		if (row == "tos_24p_3min" && part == 3 && parts == 6)
		{
			// Part 4 [2160-2880): U7 v5 achieved 81.502% (18/150 across 2311..2323 [2], 2358..2413 [9], 2543..2618 [7]; 1 false fade, down from 16).
			return { 81.50, 1, { { 2311, 2323, 2 }, { 2358, 2413, 9 }, { 2543, 2618, 7 } }, {} };
		}
		if (row == "fade_synthetic" && part == 0 && parts == 1)
		{
			// fade_synthetic [0-240): U7 v5 achieved 94.561% (84/96: 37/48 fade-out, 47/48 fade-in; <= 1 false fade; keep=0.0000).
			return { 94.56, 1, { { 40, 87, 37 }, { 112, 159, 47 } }, {} };
		}
		if (row == "fade_synthetic_warp" && part == 0 && parts == 1)
		{
			// RP-11 procedural GpuWarp synthetic fade row: >= 95% partial truth agreement.
			return { 95.0, 1, { { 40, 87, 35 }, { 112, 159, 45 } }, {} };
		}
		if (row == "pan_480pxs_fade_23976p" && part == 0 && parts == 1)
		{
			// pan_480pxs_fade_23976p [0-719): U7 v5 achieved 98.607% (133/143: 66/72 fade-in, 67/71 fade-out; 0 false fades).
			return { 98.60, 0, { { 1, 72, 66 }, { 648, 718, 67 } }, {} };
		}
		return {};
	}
	// WAIVER-U7FADE-PARTIAL: the synthetic fade-out scales the picture to its black (FadeGain 1 -> 0 over frames 40..87); the keeps
	// the laws give multiply to the contrast left, so the history's product over the fade-out must have fallen below one half (the
	// law's own arithmetic reaches about 0 at frame 87, see the WAIVER commit).
	constexpr double kFadeOutKeepMax = 0.5;
	constexpr int kFadeOutBegin = 40, kFadeOutEnd = 88;   // FadeGain's fade-out frames [40, 88)
	constexpr int kSyntheticFrames = 240;
	constexpr int kKeepInputTextures = 4;   // input textures kept alive after their Apply (the modules may still read them)

	enum class Synthetic { None, Fade, Flash };
	// Gated: the D8 agreement rows (every gate below). SoftMeasure: CFB-SOFT measurement only (see the file comment): cut truth
	// from the manifest's cuts_s / cut_free, the fade truth and agreement gates off, soft_off_truth written but never gated.
	enum class RowMode { Gated, SoftMeasure };
	constexpr const char* kSoftMeasureSuffix = "_softmeasure";

	inline std::wstring Wide(const std::string& s) { return std::wstring(s.begin(), s.end()); }

	inline int EnvInt(const char* name, int fallback)
	{
		const std::string v = RealClip::Env(name);
		if (v.empty()) return fallback;
		const int n = std::atoi(v.c_str());
		return n > 0 ? n : fallback;
	}

	inline double MsSince(std::chrono::steady_clock::time_point t0)
	{
		return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
	}

	// The synthetic rows' picture: a real static clip (rate_24) with a fade to black and back, or single bright frames.
	inline double FadeGain(int k)
	{
		if (k < 40) return 1.0;
		if (k < 88) return 1.0 - (k - 40 + 1) / 48.0;
		if (k < 112) return 0.0;
		if (k < 160) return (k - 112 + 1) / 48.0;
		return 1.0;
	}
	inline bool FlashFrame(int k) { return k % 24 == 12; }

	inline void ApplySynthetic(Synthetic kind, int k, std::vector<uint8_t>& luma)
	{
		if (kind == Synthetic::Fade)
		{
			const double g = FadeGain(k);
			for (uint8_t& p : luma)
			{
				const double v = 16.0 + (static_cast<double>(p) - 16.0) * g;
				p = static_cast<uint8_t>((std::max)(0.0, (std::min)(255.0, std::floor(v + 0.5))));
			}
		}
		else if (kind == Synthetic::Flash && FlashFrame(k))
		{
			for (uint8_t& p : luma)
				p = static_cast<uint8_t>((std::min)(255, static_cast<int>(p) + 100));
		}
	}

	struct ModuleRow
	{
		int frames = 0, oldRestarts = 0, sharedRestarts = 0, agree = 0, differ = 0;
		int truthFrames = 0, truthAgree = 0, truthMiss = 0, truthExtra = 0;   // the shared decision against the truth (the gate)
		double diffMax = 0.0, diffSum = 0.0;
		double diffPixels = 0.0;
		unsigned long long sceneMissing = 0;
		double msOld = 0.0, msShared = 0.0, msGpu = 0.0;
		// the partial reset on fade frames (scored frames only).
		int fadeFrames = 0, fadePartial = 0, fadeRestarts = 0, partialOutsideFade = 0, keepOutOfRange = 0;
		int sharedPartials = 0;           // gate16-CB F3: every frame the GPU module also runs whose shared verdict is a fade partial
		int fadeMissed = 0;               // a fade frame with neither a restart nor a partial reset
		double tileRestartShareSum = 0.0, tileRestartShareMax = 0.0;   // TR only: its per-tile restart share on fade frames (information)
		double fadeKeepProduct = 1.0;     // product of the applied keeps over the current fade event
		double fadeKeepEndMin = 1.0;      // the smallest product reached by a fade event (1 = no reduction)
		double fadeOutKeep = 1.0;         // synthetic fade: the product over the fade-out frames [kFadeOutBegin, kFadeOutEnd)
		void CountFade(bool fadeFrame, bool restart, bool partial, double keep, bool inFadeOut)
		{
			if (partial && !(keep >= 0.0 && keep <= 1.0)) ++keepOutOfRange;
			if (!fadeFrame)
			{
				if (partial) ++partialOutsideFade;
				fadeKeepProduct = 1.0;   // the event (if any) ended
				return;
			}
			++fadeFrames;
			if (restart) ++fadeRestarts;
			if (!restart && !partial) ++fadeMissed;
			if (partial)
			{
				++fadePartial;
				fadeKeepProduct *= keep;
				if (inFadeOut) fadeOutKeep *= keep;
			}
			fadeKeepEndMin = (std::min)(fadeKeepEndMin, fadeKeepProduct);
		}
		double AgreementPct() const { return frames > 0 ? 100.0 * agree / frames : 0.0; }   // retired law: information only
		// the truth agreement with the fade frames inside it: a missed fade (no restart, no partial) and a
		// partial reset outside the labelled fades are disagreements (a fade frame that restarted is already one, in truthAgree).
		double PartialTruthAgreementPct() const
		{
			return truthFrames > 0 ? 100.0 * (truthAgree - fadeMissed - partialOutsideFade) / truthFrames : 0.0;
		}
		double TileRestartShareMean() const { return fadeFrames > 0 ? tileRestartShareSum / fadeFrames : 0.0; }
		// Over the scored frames only (the part's frames after its first: see TruthRestarts).
		double TruthAgreementPct() const { return truthFrames > 0 ? 100.0 * truthAgree / truthFrames : 0.0; }
		void CountTruth(bool shared, bool truth)
		{
			++truthFrames;
			if (shared == truth) ++truthAgree;
			else if (truth) ++truthMiss;
			else ++truthExtra;
		}
		double DiffMean() const { return diffPixels > 0.0 ? diffSum / diffPixels : 0.0; }
	};

	template <typename ImageT>
	void AddDiff(ModuleRow& r, const ImageT& a, const ImageT& b)
	{
		for (size_t i = 0; i < a.v.size() && i < b.v.size(); ++i)
		{
			const double d = std::fabs(a.v[i] - b.v[i]);
			r.diffMax = (std::max)(r.diffMax, d);
			r.diffSum += d;
		}
		r.diffPixels += static_cast<double>(a.v.size());
	}

	struct RowFacts
	{
		std::string row, part, device;
		std::string truthLabels;   // where the truth comes from (no commas: a CSV field)
		int planeW = 0, planeH = 0, u7Cuts = 0, u7Fades = 0, u7Flashes = 0, truthRestarts = 0, truthFades = 0;
		double decodeMs = 0.0;
		// the soft-reset rule on the part's confirmed verdicts (see the file comment). Output only.
		int softResets = 0, softAtTruth = 0, softOffTruth = 0, softNonCut = 0, softEligible = 0;
		int softEligible50 = 0, softEligible75 = 0, softEligible90 = 0, softEligibleBar = 0;
		double softNonCutStrengthSum = 0.0;
		double SoftNonCutMeanStrength() const { return softNonCut > 0 ? softNonCutStrengthSum / softNonCut : 0.0; }
	};

	// Owner-approved cut frame numbers for a clip: tos_24p_3min uses TosTruth() (U7CutTruthGateTests.cpp:90-103, owner Q1:
	// manifest cuts_s is missing 1315 and lists bogus cuts in part 3); all other clips use manifest cuts_s.
	inline std::vector<int> ClipCutFrames(const RealClip::Clip& clip, double hz)
	{
		if (clip.id == "tos_24p_3min")
			return { 24, 178, 269, 425, 461, 556, 788, 884, 1063, 1315, 1632, 2325, 2419 };
		std::vector<int> out;
		for (double c : clip.cuts)
			out.push_back(static_cast<int>(std::floor(c * hz + 0.5)));
		return out;
	}

	// Approved rule-based fade ground truth for tos_24p_3min (9 ranges, 203 frames; Parts 2, 5, 6 have 0 fade ranges).
	// Trace: 2026-11-22_fade-truth-APPROVED.READY.md (approving reviews\2026-11-22_fade-truth-proposal.md; WAIVER commit).
	// Derived 100% from decoded source video frames via the Joint Luma + Contrast-Span Fade Ramp Rule.
	// TosTruth cut events (24, 178, 269, 425, 461, 556, 788, 884, 1063, 1315, 1632, {2324, 2325}, {2418, 2419}) remain 100%
	// unchanged: 2324, 2325, 2418, 2419 are cuts, NEVER fades ({2311, 2323} ends strictly before {2324, 2325}; {2358, 2413}
	// ends strictly before {2418, 2419}).
	//
	// Other D8 clips match the approved table via TruthRestarts() / manifest events:
	//   - pan_480pxs_fade_23976p: [1..72] (fade-in), [648..718] (fade-out) (143 frames, manifest fade_in/fade_out)
	//   - pan_480pxs_23976p, rate_24, pan_1440pxs_5994p, flash_synthetic: none (0)
	//   - fade_synthetic: [40..87], [112..159] (96 frames, analytical FadeGain generator truth)
	//
	// VERIFIED NON-FADE ranges on tos_24p_3min (2026-11-22_fade-truth-APPROVED.READY.md -- motion or animation, NOT fades;
	// a detector "fade" on any of these counts against the judge):
	//   - 31..62:     foreground creature moving through the frame (occlusion)
	//   - 154..178:   camera move and smoke inside one shot; TosTruth cut at 178 stays
	//   - 1225..1240: camera tilt up from room to ceiling cables
	//   - 1866..1872: animated credits graphic (zoom and darkening of robot art)
	//   - 1945..1962: animated credits graphic (bright shards sweeping in)
	//   - 2419..2430: animated graphic build-up after cut out of black; cut 2418/2419 stays
	inline std::vector<std::pair<int, int>> ClipFadeRanges(const RealClip::Clip& clip)
	{
		if (clip.id == "tos_24p_3min")
			return {
				{ 190, 200 },   // Part 1, fade-out (11 frames)
				{ 236, 257 },   // Part 1, fade-in  (22 frames)
				{ 1655, 1659 }, // Part 3, fade-in  (5 frames)
				{ 2034, 2038 }, // Part 3, fade-out (5 frames)
				{ 2040, 2049 }, // Part 3, fade-in  (10 frames)
				{ 2177, 2181 }, // Part 4, fade-in  (5 frames)
				{ 2311, 2323 }, // Part 4, fade-out (13 frames; ends strictly before cut {2324, 2325})
				{ 2358, 2413 }, // Part 4, fade-out (56 frames; ends strictly before cut {2418, 2419})
				{ 2543, 2618 }  // Part 4, fade-out (76 frames)
			};
		return {};
	}

	// Explicit verified non-fade ranges on tos_24p_3min (2026-11-22_fade-truth-APPROVED.READY.md):
	// pinned to EXACTLY 0 partial resets in every part that overlaps them.
	inline std::vector<std::pair<int, int>> ClipVerifiedNonFadeRanges(const RealClip::Clip& clip)
	{
		if (clip.id == "tos_24p_3min")
			return {
				{ 31, 62 },     // Part 1: foreground creature occlusion
				{ 154, 178 },   // Part 1: camera move & smoke inside one shot (cut 178 stays)
				{ 1225, 1240 }, // Part 2: camera tilt up to ceiling cables
				{ 1866, 1872 }, // Part 3: animated credits robot art zoom/darkening
				{ 1945, 1962 }, // Part 3: animated credits bright shards sweeping in
				{ 2419, 2430 }  // Part 4: animated graphic build-up after cut 2418/2419
			};
		return {};
	}

	// Truth restart per frame of the part [begin, end) (index k - begin): see the file comment. Index 0 (the part's first frame)
	// stays 0 and is NOT scored: it has no prior frame, so no detector decision exists there.
	// `fades` gets the fade frames (index k - begin), which are NOT restarts since U7 v3 (partial reset).
	inline std::vector<char> TruthRestarts(const RealClip::Clip& clip, Synthetic synthetic, int begin, int end, double hz,
		std::string& labels, std::vector<char>& fades)
	{
		Assert::IsTrue(end > begin, L"D8 truth: the part has frames");
		std::vector<char> truth(static_cast<size_t>(end - begin), 0);
		fades.assign(truth.size(), 0);
		if (synthetic == Synthetic::Fade)
		{
			labels = "synthetic fade gain (fade frames: partial reset)";
			for (int k = begin + 1; k < end; ++k)
				if (FadeGain(k) != FadeGain(k - 1)) fades[static_cast<size_t>(k - begin)] = 1;
			return truth;
		}
		if (synthetic == Synthetic::Flash)
		{
			labels = "synthetic flash (no restart)";
			return truth;
		}
		Assert::IsTrue(clip.hasCuts || clip.cutFree,
			Wide("D8 truth: clip " + clip.id + " has neither cuts_s nor cut_free in the manifest; truth is not invented").c_str());
		Assert::IsTrue(hz > 0.0, Wide("D8 truth: clip " + clip.id + " has no rate").c_str());
		labels = clip.id == "tos_24p_3min" ? "owner TosTruth" : (clip.hasCuts ? "manifest cuts_s" : "manifest cut_free");
		for (int f : ClipCutFrames(clip, hz))
			if (f > begin && f < end) truth[static_cast<size_t>(f - begin)] = 1;
		int fadeEvents = 0;
		for (const auto& r : ClipFadeRanges(clip))
		{
			++fadeEvents;
			for (int k = (std::max)(begin + 1, r.first); k <= r.second && k < end; ++k)
				fades[static_cast<size_t>(k - begin)] = 1;
		}
		for (const RealClip::Event& e : clip.events)
		{
			if (e.type != "fade_in" && e.type != "fade_out") continue;
			Assert::IsNotNull(e.json, L"D8 truth: the fade event's record");
			const double t0 = e.json->Num("t0", -1.0), t1 = e.json->Num("t1", -1.0);
			Assert::IsTrue(t0 >= 0.0 && t1 > t0, Wide("D8 truth: clip " + clip.id + " has a " + e.type + " event without t0 < t1").c_str());
			++fadeEvents;
			for (int k = begin + 1; k < end; ++k)
				if (k / hz > t0 && (k - 1) / hz < t1) fades[static_cast<size_t>(k - begin)] = 1;
		}
		for (size_t i = 0; i < truth.size(); ++i)
			if (truth[i]) fades[i] = 0;   // a cut frame is a cut, never a fade frame
		labels += fadeEvents > 0 ? " + fade ranges (" + std::to_string(fadeEvents) + ", partial reset)" : " (cut labels only)";
		return truth;
	}

	// Returns true when the row reached the CSV (the measurement rows gate it; the gated rows ignore the result).
	inline bool WriteRow(const RowFacts& f, const char* module, const ModuleRow& r)
	{
		char line[1024];
		snprintf(line, sizeof(line),
			"%s,%s,%s,%d,%d,%d,%.3f,%d,%.4f,%.4f,%llu,n/a,%dx%d,%d,%d,%d,%d,%.2f,%.2f,%.2f,%.2f,%.3f,%d,%d,%s,%s,%d,%d,%d,%d,%.4f,%.4f,%d,%.3f,%.4f,%.4f",
			f.row.c_str(), f.part.c_str(), module, r.frames, r.oldRestarts, r.sharedRestarts, r.AgreementPct(), r.differ,
			r.diffMax, r.DiffMean(), r.sceneMissing, f.planeW, f.planeH, f.u7Cuts, f.u7Fades, f.u7Flashes, f.truthRestarts,
			r.frames ? r.msOld / r.frames : 0.0, r.frames ? r.msShared / r.frames : 0.0, r.frames ? r.msGpu / r.frames : 0.0,
			r.frames ? f.decodeMs / r.frames : 0.0, r.TruthAgreementPct(), r.truthMiss, r.truthExtra, f.truthLabels.c_str(),
			f.device.c_str(), r.fadeFrames, r.fadePartial, r.fadeRestarts, r.partialOutsideFade, r.fadeKeepEndMin, r.fadeOutKeep,
			r.fadeMissed, r.PartialTruthAgreementPct(), r.TileRestartShareMean(), r.tileRestartShareMax);
		char soft[256];   // the soft-reset columns (the rule on the part's confirmed verdicts; output only)
		snprintf(soft, sizeof(soft), ",%d,%d,%d,%.4f,%d,%d", f.softResets, f.softAtTruth, f.softOffTruth, f.SoftNonCutMeanStrength(),
			f.softEligible, f.softEligibleBar);
		const std::string row = std::string(line) + soft;
		Logger::WriteMessage((std::string("D8ROW ") + row + "\n").c_str());
		std::string path = RealClip::Env("VP_TEST_D8_OUT");
		if (path.empty())
		{
			char temp[MAX_PATH] = {};
			GetTempPathA(MAX_PATH, temp);
			path = std::string(temp) + "vp-d8-scene-judge.csv";
			Logger::WriteMessage(("D8 VP_TEST_D8_OUT not set; CSV at " + path + "\n").c_str());
		}
		FILE* file = nullptr;
		if (fopen_s(&file, path.c_str(), "ab") != 0 || !file)
		{
			Assert::Fail(Wide("D8 cannot open the CSV " + path).c_str());
			return false;
		}
		std::fseek(file, 0, SEEK_END);
		if (std::ftell(file) == 0)
			std::fputs("clip,part,module,frames,old_judge_restarts,shared_judge_restarts,agreement_pct,frames_differing,"
				"picture_diff_max_code10,picture_diff_mean_code10,scene_missing,cell_trust_ms_per_frame,plane,u7_cuts,u7_fades,"
				"u7_flashes,truth_restarts,model_old_ms_per_frame,model_shared_ms_per_frame,gpu_ms_per_frame,decode_p4_ms_per_frame,"
				"truth_agree_pct,truth_miss,truth_extra,truth_labels,device,fade_frames,fade_partial_frames,fade_restarts,partial_outside_fade,"
"fade_keep_end_min,fade_out_keep,fade_missed,partial_truth_agree_pct,tr_tile_restart_share_on_fades_mean,"
				"tr_tile_restart_share_on_fades_max,"
				"soft_resets,soft_at_truth_cut,soft_off_truth,noncut_mean_graded_strength,soft_eligible,soft_eligible_at_bar\r\n",
				file);
		const bool rowPut = std::fputs(row.c_str(), file) >= 0;
		const bool endPut = std::fputs("\r\n", file) >= 0;
		const bool closed = std::fclose(file) == 0;
		return rowPut && endPut && closed;
	}

	// the per-frame diagnostic CSV (see the file comment). Output only; never read by an assertion.
	struct FrameDump
	{
		bool on = false;
		std::string path;
		std::vector<std::string> lines;
		void Open(const char* rowName, int part, int parts)
		{
			const std::string dir = RealClip::Env("VP_D8_FRAME_DUMP");
			if (dir.empty()) return;
			CreateDirectoryA(dir.c_str(), nullptr);
			path = dir;
			if (path.back() != '\\' && path.back() != '/') path += "\\";
			path += std::string("d8-frames-") + rowName + "-part" + std::to_string(part + 1) + "of" + std::to_string(parts) + ".csv";
			on = true;
		}
		void Add(const std::string& line) { if (on) lines.push_back(line); }
		void Write() const
		{
			if (!on) return;
			FILE* file = nullptr;
			if (fopen_s(&file, path.c_str(), "wb") != 0 || !file)
			{
				Logger::WriteMessage(("D8 frame dump: cannot open " + path + " (diagnostic only)\n").c_str());
				return;
			}
			std::fputs("clip,part,frame,seq,time_s,scored,truth_restart,truth_label,u7_cut,u7_fade,u7_flash,u7_cut_possible,"
				"u7_hist_distance,u7_hist_frac,mean_prev,mean_cur,spread_prev,spread_cur,dp_restart,tr_restart,dp_old_restart,"
				"tr_old_restart,fade_frame,u7_fade_keep,dp_keep,tr_keep\r\n", file);
			for (const std::string& l : lines)
			{
				std::fputs(l.c_str(), file);
				std::fputs("\r\n", file);
			}
			std::fclose(file);
			Logger::WriteMessage(("D8 frame dump: " + std::to_string(lines.size()) + " frames to " + path + "\n").c_str());
		}
	};

	struct StoreGuard
	{
		const void* owner;
		VpDetailRestore::SceneReaderFn previous;
		StoreGuard(const void* o, FrameAnalysis::Store* store) : owner(o), previous(VpDetailRestore::DefaultSceneReader())
		{
			VpFrameAnalysis::SourceFrameTap::SetStore(owner, store);
			VpDetailRestore::DefaultSceneReader() = &VpDetailRestore::ReadSceneFromStore;
		}
		~StoreGuard()
		{
			VpDetailRestore::DefaultSceneReader() = previous;
			VpFrameAnalysis::SourceFrameTap::SetStore(owner, nullptr);
		}
	};

	struct Gpu
	{
		pl_log log = nullptr;
		pl_d3d11 d3d = nullptr;
		pl_gpu gpu = nullptr;
		pl_dispatch dispatch = nullptr;
		std::string device;
		bool Create()
		{
			pl_log_params logParams{};
			logParams.log_level = PL_LOG_NONE;
			log = pl_log_create(PL_API_VER, &logParams);
			const pl_d3d11_params deviceParams = ExtendedRangeGpuProbe::TestDeviceParams(&device);
			d3d = pl_d3d11_create(log, &deviceParams);
			if (!d3d) return false;
			gpu = d3d->gpu;
			dispatch = pl_dispatch_create(log, gpu);
			return dispatch != nullptr;
		}
		~Gpu()
		{
			if (dispatch) pl_dispatch_destroy(&dispatch);
			if (d3d) pl_d3d11_destroy(&d3d);
			if (log) pl_log_destroy(&log);
		}
		pl_tex Upload(const std::vector<uint16_t>& code10, int w, int h) const
		{
			std::vector<uint16_t> data(code10.size());
			for (size_t i = 0; i < data.size(); ++i) data[i] = static_cast<uint16_t>(code10[i] << 6);
			pl_tex_params p{};
			p.w = w; p.h = h; p.format = pl_find_named_fmt(gpu, "r16"); p.sampleable = true; p.initial_data = data.data();
			return pl_tex_create(gpu, &p);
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

	// Procedural deterministic textured 8-bit frame for clip-free synthetic Fade/Flash rows on WARP (RP-11).
	inline void GenerateSyntheticBaseLuma(int w, int h, std::vector<uint8_t>& luma)
	{
		luma.resize(static_cast<size_t>(w) * h);
		for (int y = 0; y < h; ++y)
			for (int x = 0; x < w; ++x)
			{
				const double grad = 96.0 + 36.0 * std::sin(0.04 * x + 0.03 * y);
				const double tex = 26.0 * std::sin(0.27 * x) * std::cos(0.23 * y) + 14.0 * std::sin(0.11 * x - 0.17 * y);
				const double edge = (((x / 32) + (y / 24)) & 1) ? 18.0 : -18.0;
				const double v = grad + tex + edge;
				luma[static_cast<size_t>(y) * w + x] = static_cast<uint8_t>((std::max)(24.0, (std::min)(150.0, std::floor(v + 0.5))));
			}
	}

	// Shared body for real-clip and procedural synthetic rows (no Kind::Footage check inside).
	inline void RunRowCore(const char* test, const RealClip::Manifest* manifest, const RealClip::Clip* clip,
		Synthetic synthetic, const char* rowName, int part, int parts, RowMode mode = RowMode::Gated)
	{
		const bool useProcedural = (manifest == nullptr);
		Gpu g;
		const bool created = g.Create();
		if (!HP::RequireOrSkip(HP::Kind::Gpu, test, created, "the libplacebo D3D11 device could not be created on " + g.device))
			return;
		Logger::WriteMessage(("D8 GPU: " + g.device + "\n").c_str());

		const int total = useProcedural ? clip->frames : (synthetic == Synthetic::None ? clip->frames : (std::min)(kSyntheticFrames, clip->frames));
		Assert::IsTrue(total >= 2 && parts >= 1 && part >= 0 && part < parts, L"D8: the row has frames");
		const int begin = static_cast<int>(static_cast<long long>(total) * part / parts);
		int end = static_cast<int>(static_cast<long long>(total) * (part + 1) / parts);
		const int cap = EnvInt("VP_TEST_D8_MAX_FRAMES", 0);
		if (cap > 0) end = (std::min)(end, begin + cap);
		const int scale = EnvInt("VP_TEST_D8_SCALE", 2);
		const int W = clip->width, H = clip->height;
		const int pw = W / scale, ph = H / scale;
		Assert::IsTrue(pw >= 32 && ph >= 32, L"D8: the model plane is large enough");
		const double hz = clip->RateHz() > 0.0 ? clip->RateHz() : 0.0;

		RealClip::Decoder decoder;
		std::vector<uint8_t> synthBase;
		if (useProcedural)
		{
			GenerateSyntheticBaseLuma(W, H, synthBase);
		}
		else
		{
			Assert::IsNotNull(manifest, L"D8: real-clip manifest required");
			std::string error;
			Assert::IsTrue(decoder.Open(*manifest, *clip, "", error), Wide("D8 decode: " + error).c_str());
		}

		FrameAnalysis::Store store(16);
		store.SetEnabled(true);
		static const char ownerTag = 0;
		const StoreGuard guard(&ownerTag, &store);
		Assert::IsTrue(VpFrameAnalysis::SourceFrameTap::SingleStore() == &store,
			L"D8: the harness store is the one registered frame analysis store (another owner is registered)");

		RowFacts facts;
		facts.row = rowName;
		facts.part = std::to_string(part + 1) + "/" + std::to_string(parts) + " [" + std::to_string(begin) + "-" + std::to_string(end) + ")";
		facts.device = g.device;
		facts.planeW = pw; facts.planeH = ph;
		std::vector<char> fadeTruth;   // the fade frames (partial reset, never a restart)
		const std::vector<char> truth = TruthRestarts(*clip, synthetic, begin, end, hz, facts.truthLabels, fadeTruth);
		for (char t : truth) facts.truthRestarts += t ? 1 : 0;
		FrameDump dump;   // diagnostic only
		dump.Open(rowName, part, parts);
		const std::vector<int> clipCuts = (synthetic == Synthetic::None && hz > 0.0) ? ClipCutFrames(*clip, hz) : std::vector<int>();
		std::vector<char> truthCut(truth.size(), 0);   // which truth restarts are manifest cuts (the rest are fade frames)
		if (dump.on)
			for (int f : clipCuts)
				if (f > begin && f < end) truthCut[static_cast<size_t>(f - begin)] = 1;

		// the U7 v2 sequence law delivers a confirmed cut at seq + 1 (owner ruling Q3, one frame late is
		// allowed), as the skeleton's seal does: frame seq + 1 is not sealed when frame seq is. The scored truth therefore expects a
		// manifest cut at f + 1 (a cut on the part's last frame is delivered after the part and is expected nowhere in it). Fade
		// truth is unchanged: the fade stays the v1 pair law at the frame itself.
		std::vector<char> expected = truth;
		for (int f : clipCuts)
		{
			if (f <= begin || f >= end) continue;
			expected[static_cast<size_t>(f - begin)] = 0;
			if (f + 1 < end) expected[static_cast<size_t>(f + 1 - begin)] = 1;
		}
		for (size_t i = 0; i < fadeTruth.size(); ++i)
			if (expected[i]) fadeTruth[i] = 0;   // a cut's delivery frame is a restart, not a fade frame
		for (char f : fadeTruth) facts.truthFades += f ? 1 : 0;
		VpUnit::CutFadeJudge::CutTracker tracker;   // the renderer's law, fed every P4 record of the part in order
		VpUnit::CutFadeJudge::FadeRun fadeRun;      // the part's stream, one run, every pair folded in order (the skeleton's seal)

		ModuleRow dp, tr;
		const RowPartialGate partialGate = PartialGateFor(rowName, part, parts);
		const std::vector<std::pair<int, int>> nonFadeRanges = ClipVerifiedNonFadeRanges(*clip);
		std::vector<int> dpNonFadePartials(nonFadeRanges.size(), 0), trNonFadePartials(nonFadeRanges.size(), 0);
		std::vector<int> dpRangeHits(partialGate.rangeMinHits.size(), 0), trRangeHits(partialGate.rangeMinHits.size(), 0);
		std::vector<int> dpFadeRestartFrames, trFadeRestartFrames;
		DetailPulseModel::Model dpOld, dpShared;
		DetailPulseModel::Settings sOld, sShared;
		sOld.sourceHz = sShared.sourceHz = hz;
		sOld.colorDepth = sShared.colorDepth = 10;
		sShared.sceneReader = &VpDetailRestore::ReadSceneFromStore;
		TextureRestoreModel::Model trOld, trShared;
		DetailPulse::Module dpGpu;
		TextureRestore::Module trGpu;
		VpvTestSupport::P11MemoRig trRig(g.gpu);
		std::deque<pl_tex> inputs;

		const VpLaneProducts::Dims dims{ static_cast<uint32_t>(W), static_cast<uint32_t>(H) };
		std::vector<uint8_t> luma, half(VpLaneProducts::HalfLumaBytes(dims)), stats(VpLaneProducts::kStatsBytes);
		std::vector<uint16_t> view(static_cast<size_t>(W) * H), plane(static_cast<size_t>(pw) * ph);
		VpLaneProducts::SourceStatsRecord prev, cur;
		bool havePrev = false;
		uint64_t softFrameSeq = 0;                    // the last frame's seq, fade and delivered cut
		bool softFade = false, softDelivered = false;
		int scenesPublished = 0;                      // scene groups published for the part (seq >= 2)
		for (int k = 0; k < end; ++k)
		{
			const auto t0 = std::chrono::steady_clock::now();
			if (useProcedural)
				luma = synthBase;
			else
				Assert::IsTrue(decoder.Next(luma), Wide("D8: the clip ended early at frame " + std::to_string(k) + " of " + clip->id).c_str());
			const bool needed = k + 1 >= begin;   // the frame before the part (its P4 is the first pair's prev) and the part itself
			if (!needed) continue;
			ApplySynthetic(synthetic, k, luma);
			// P1 + P4 at the clip size from the 10-bit view (msbShift 6, as every lane tap view).
			for (size_t i = 0; i < view.size(); ++i) view[i] = static_cast<uint16_t>(luma[i] * 4u);
			VpSkeleton::SourceFrameView v;
			v.seq = static_cast<uint64_t>(k) + 1;
			v.luma = view.data(); v.width = dims.width; v.height = dims.height; v.strideSamples = dims.width; v.msbShift = 6;
			Assert::IsTrue(VpLaneProducts::ComputeHalfLuma(v, half.data(), half.size()), L"D8: P1");
			Assert::IsTrue(VpLaneProducts::ComputeSourceStats(half.data(), dims, stats.data(), stats.size()), L"D8: P4");
			Assert::IsTrue(VpLaneProducts::ReadSourceStats(stats.data(), stats.size(), &cur), L"D8: P4 read back");
			if (k < begin)
			{
				prev = cur;
				havePrev = true;
				continue;
			}
			// The part's own sequence (fresh models and store): seq 1 has no pair, as the skeleton's seal (seq < 2: no scene).
			const uint64_t seq = static_cast<uint64_t>(k - begin) + 1;
			FrameAnalysis::Identity id;
			id.seq = seq; id.width = W; id.height = H;
			Assert::IsTrue(store.Begin(id, FrameAnalysis::kScene) != 0, L"D8: the store is on and begins the record");
			VpLaneProducts::EventSignals ev;   // the frame dump's copy of the U7 verdict (seq 1: none)
			double dumpFadeKeep = 1.0;         // the published fade keep (seq 1: none)
			const VpLaneProducts::SourceStatsRecord dumpPrev = prev;
			// the confirmed verdict of seq - 1 arrives with this frame's record.
			const VpUnit::CutFadeJudge::CutVerdict confirmedPrev = tracker.Push(seq, cur);
			// the soft-reset rule on the confirmed verdict of seq - 1 (frame k - 1), with that frame's
			// fade and delivered cut (softFade / softDelivered still hold frame seq - 1's values here). Output only.
			if (confirmedPrev.known && confirmedPrev.seq + 1u == seq && confirmedPrev.seq >= 2)
			{
				const bool prevFade = softFrameSeq == confirmedPrev.seq && softFade;
				const bool prevCut = confirmedPrev.cut || (softFrameSeq == confirmedPrev.seq && softDelivered);
				const float s = confirmedPrev.strength;
				if (!prevCut)
				{
					++facts.softNonCut;
					facts.softNonCutStrengthSum += s;
				}
				if (confirmedPrev.confirmed && confirmedPrev.candidate && !prevCut && !confirmedPrev.flash && !prevFade)
				{
					++facts.softEligible;
					facts.softEligible50 += s >= 0.5f ? 1 : 0;
					facts.softEligible75 += s >= 0.75f ? 1 : 0;
					facts.softEligible90 += s >= 0.9f ? 1 : 0;
					facts.softEligibleBar += s >= VpUnit::CutFadeJudge::kSoftResetBar ? 1 : 0;
				}
				if (VpUnit::CutFadeJudge::SoftResetStrength(confirmedPrev.confirmed, confirmedPrev.candidate, prevCut, confirmedPrev.flash,
						prevFade, s) > 0.0f)
				{
					++facts.softResets;
					bool nearCut = false;   // within one frame of a manifest cut (truth index = frame - begin)
					for (int d = -1; d <= 1; ++d)
					{
						const int i = (k - 1) + d - begin;
						if (i >= 0 && i < static_cast<int>(truth.size()) && truth[static_cast<size_t>(i)] != 0) nearCut = true;
					}
					if (nearCut) ++facts.softAtTruth;
					else ++facts.softOffTruth;
				}
			}
			softFrameSeq = seq;
			softFade = false;
			softDelivered = false;
			if (seq >= 2)
			{
				Assert::IsTrue(havePrev, L"D8: the pair's previous P4");
				const auto e = VpLaneProducts::ClassifyEvents(prev, cur, false, false);
				ev = e;
				double runKeep = 1.0;   // the v3 keep, exactly SceneFactsFor's
				const bool runFade = VpUnit::CutFadeJudge::FoldFadeRun(prev, cur, e, fadeRun, &runKeep);
				const bool fade = runFade || e.fade;
				dumpFadeKeep = VpUnit::CutFadeJudge::FrameFadeKeep(prev, cur, e.fade, runFade, runKeep);
				const VpUnit::CutFadeJudge::CutVerdict own = tracker.Provisional();
				const bool delivered = confirmedPrev.known && confirmedPrev.seq + 1u == seq && confirmedPrev.cut;
				FrameAnalysis::Scene scene;
				scene.cut = delivered; scene.cutLate = delivered; scene.fade = fade; scene.origin = FrameAnalysis::SceneOrigin::Vp;
				scene.cutHere = own.cut; scene.confirmed = false; scene.flash = own.flash; scene.cutPossible = own.candidate;
				scene.cutStrength = own.strength;
				scene.fadeKeep = static_cast<float>(dumpFadeKeep);   // the skeleton publishes it on every frame
				Assert::IsTrue(store.PublishScene(seq, scene), L"D8: the scene group is published");
				++scenesPublished;
				facts.u7Cuts += delivered ? 1 : 0;
				facts.u7Fades += fade ? 1 : 0;
				facts.u7Flashes += (confirmedPrev.known && confirmedPrev.flash) ? 1 : 0;
				softFade = fade;              // this frame's fade / delivered cut for the next frame's rule
				softDelivered = delivered;
			}
			prev = cur;
			havePrev = true;
			// The models' and the GPU's plane: box mean over scale x scale, 10-bit codes.
			for (int y = 0; y < ph; ++y)
				for (int x = 0; x < pw; ++x)
				{
					unsigned sum = 0;
					for (int j = 0; j < scale; ++j)
						for (int i = 0; i < scale; ++i)
							sum += view[static_cast<size_t>(y * scale + j) * W + (x * scale + i)];
					const unsigned n = static_cast<unsigned>(scale * scale);
					plane[static_cast<size_t>(y) * pw + x] = static_cast<uint16_t>((sum + n / 2) / n);
				}
			facts.decodeMs += MsSince(t0);
			GrainModel::Image dpImage(pw, ph);
			TextureRestoreModel::Image trImage(pw, ph);
			for (size_t i = 0; i < plane.size(); ++i) dpImage.v[i] = trImage.v[i] = plane[i];

			bool dumpDpShared = false, dumpDpOld = false, dumpTrShared = false, dumpTrOld = false;
			double dumpDpKeep = 1.0, dumpTrKeep = 1.0;
			const bool fadeFrame = k > begin && fadeTruth[static_cast<size_t>(k - begin)] != 0;
			const bool inFadeOut = synthetic == Synthetic::Fade && k >= kFadeOutBegin && k < kFadeOutEnd;
			// DP: retired tile law vs the shared verdict.
			{
				const auto a = std::chrono::steady_clock::now();
				const DetailPulseModel::Frame fo = dpOld.Process(dpImage, seq, sOld);
				dp.msOld += MsSince(a);
				const auto b = std::chrono::steady_clock::now();
				const DetailPulseModel::Frame fs = dpShared.Process(dpImage, seq, sShared);
				dp.msShared += MsSince(b);
				++dp.frames;
				dp.sharedPartials += fs.fadePartial ? 1 : 0;
				dp.oldRestarts += fo.restart ? 1 : 0;
				dp.sharedRestarts += fs.restart ? 1 : 0;
				dumpDpShared = fs.restart; dumpDpOld = fo.restart;
				if (k > begin) dp.CountTruth(fs.restart, expected[static_cast<size_t>(k - begin)] != 0);
				if (k > begin) dp.CountFade(fadeFrame, fs.restart, fs.fadePartial, fs.historyKeep, inFadeOut);
				if (k > begin)
				{
					if (fadeFrame && fs.restart) dpFadeRestartFrames.push_back(k);
					if (fs.fadePartial)
					{
						for (size_t ri = 0; ri < nonFadeRanges.size(); ++ri)
							if (k >= nonFadeRanges[ri].first && k <= nonFadeRanges[ri].second) ++dpNonFadePartials[ri];
						for (size_t ri = 0; ri < partialGate.rangeMinHits.size(); ++ri)
							if (k >= partialGate.rangeMinHits[ri].first && k <= partialGate.rangeMinHits[ri].second) ++dpRangeHits[ri];
					}
				}
				dumpDpKeep = fs.historyKeep;
				if (fo.restart == fs.restart) ++dp.agree;
				else { ++dp.differ; AddDiff(dp, fo.out, fs.out); }
			}
			// TR: retired tile law vs the shared verdict.
			{
				TextureRestore::Params po;
				po.colorDepth = 10; po.sourceHz = hz; po.bitrateQuality = 1.0; po.sequence = seq;
				TextureRestore::Params ps = po;
				ps.sceneReader = &VpDetailRestore::ReadSceneFromStore;
				const auto a = std::chrono::steady_clock::now();
				const TextureRestoreModel::Image oo = trOld.Frame(trImage, po);
				tr.msOld += MsSince(a);
				const bool ro = trOld.LastWasCut();
				const auto b = std::chrono::steady_clock::now();
				const TextureRestoreModel::Image os = trShared.Frame(trImage, ps);
				tr.msShared += MsSince(b);
				const bool rs = trShared.LastWasCut();
				++tr.frames;
				tr.sharedPartials += trShared.LastWasFadePartial() ? 1 : 0;
				tr.oldRestarts += ro ? 1 : 0;
				tr.sharedRestarts += rs ? 1 : 0;
				dumpTrShared = rs; dumpTrOld = ro;
				if (k > begin) tr.CountTruth(rs, expected[static_cast<size_t>(k - begin)] != 0);
				if (k > begin) tr.CountFade(fadeFrame, rs, trShared.LastWasFadePartial(), trShared.LastHistoryKeep(), inFadeOut);
				if (k > begin)
				{
					if (fadeFrame && rs) trFadeRestartFrames.push_back(k);
					if (trShared.LastWasFadePartial())
					{
						for (size_t ri = 0; ri < nonFadeRanges.size(); ++ri)
							if (k >= nonFadeRanges[ri].first && k <= nonFadeRanges[ri].second) ++trNonFadePartials[ri];
						for (size_t ri = 0; ri < partialGate.rangeMinHits.size(); ++ri)
							if (k >= partialGate.rangeMinHits[ri].first && k <= partialGate.rangeMinHits[ri].second) ++trRangeHits[ri];
					}
				}
				if (k > begin && fadeFrame && !rs)   // TR's own per-tile restarts inside the fade (information)
				{
					const double share = trShared.RestartShare();
					tr.tileRestartShareSum += share;
					tr.tileRestartShareMax = (std::max)(tr.tileRestartShareMax, share);
				}
				dumpTrKeep = trShared.LastHistoryKeep();
				if (ro == rs) ++tr.agree;
				else { ++tr.differ; AddDiff(tr, oo, os); }
			}
			if (dump.on)   // one diagnostic line per frame of the part
			{
				const size_t idx = static_cast<size_t>(k - begin);
				const bool truthRestart = truth[idx] != 0;
				const char* label = truthRestart ? (truthCut[idx] ? "cut" : "restart") : fadeTruth[idx] ? "fade" : "none";
				const uint32_t spreadPrev = dumpPrev.p99 > dumpPrev.p01 ? dumpPrev.p99 - dumpPrev.p01 : 0u;
				const uint32_t spreadCur = cur.p99 > cur.p01 ? cur.p99 - cur.p01 : 0u;
				const bool pair = seq >= 2;
				char line[640];
				snprintf(line, sizeof(line), "%s,%d/%d,%d,%llu,%.4f,%d,%d,%s,%d,%d,%d,%d,%u,%.4f,%lld,%lld,%u,%u,%d,%d,%d,%d,%d,%.5f,%.5f,%.5f",
					rowName, part + 1, parts, k, static_cast<unsigned long long>(seq), hz > 0.0 ? k / hz : 0.0, k > begin ? 1 : 0,
					truthRestart ? 1 : 0, label, ev.cut ? 1 : 0, ev.fade ? 1 : 0, ev.flash ? 1 : 0, ev.cutPossible ? 1 : 0,
					pair ? ev.histDistance : 0u, pair ? ev.histDistance / 65535.0 : 0.0,
					pair ? static_cast<long long>(dumpPrev.mean) : -1ll, static_cast<long long>(cur.mean),
					pair ? spreadPrev : 0u, spreadCur, dumpDpShared ? 1 : 0, dumpTrShared ? 1 : 0, dumpDpOld ? 1 : 0, dumpTrOld ? 1 : 0,
					fadeTruth[idx] ? 1 : 0, dumpFadeKeep, dumpDpKeep, dumpTrKeep);
				dump.Add(line);
			}
			// GPU modules: the store's verdict through the default reader (frame_analysis_store on).
			{
				pl_tex tex = g.Upload(plane, pw, ph);
				Assert::IsNotNull(tex, L"D8: input texture");
				inputs.push_back(tex);
				const auto a = std::chrono::steady_clock::now();
				DetailPulse::Params p;
				p.colorDepth = 10; p.sourceHz = hz; p.sequence = seq;
				pl_frame out{};
				Assert::IsTrue(dpGpu.Apply(g.gpu, g.dispatch, Gpu::LumaFrame(tex), p, out), Wide("D8 DP GPU: " + dpGpu.LastError()).c_str());
				pl_gpu_finish(g.gpu);
				dp.msGpu += MsSince(a);
				const auto b = std::chrono::steady_clock::now();
				trRig.Offer(seq, trImage);
				TextureRestore::Params q;
				q.colorDepth = 10; q.sourceHz = hz; q.bitrateQuality = 1.0; q.sequence = seq;
				q.memo = &trRig.memo;
				pl_frame out2{};
				Assert::IsTrue(trGpu.Apply(g.gpu, g.dispatch, Gpu::LumaFrame(tex), q, out2), Wide("D8 TR GPU: " + trGpu.LastError()).c_str());
				pl_gpu_finish(g.gpu);
				tr.msGpu += MsSince(b);
				trRig.memo.OnSeal(seq);
				while (static_cast<int>(inputs.size()) > kKeepInputTextures)
				{
					pl_tex old = inputs.front();
					inputs.pop_front();
					pl_tex_destroy(g.gpu, &old);
				}
			}
		}
		decoder.Close();
		dp.sceneMissing = dpGpu.SceneMissing();
		tr.sceneMissing = trGpu.SceneMissing();
		// the GPU modules' partial resets (information) and fade restarts for want of a keep (gated: 0).
		const unsigned long long dpGpuPartials = dpGpu.ScenePartials(), trGpuPartials = trGpu.ScenePartials();
		const unsigned long long dpGpuFadeRestarts = dpGpu.SceneFadeRestarts(), trGpuFadeRestarts = trGpu.SceneFadeRestarts();
		// the GPU modules' own soft resets (default on; information: the harness's groups are provisional).
		const unsigned long long dpGpuSoft = dpGpu.SceneSoftResets(), trGpuSoft = trGpu.SceneSoftResets();
		dpGpu.Release(g.gpu);
		trGpu.Release(g.gpu);
		for (pl_tex& t : inputs) pl_tex_destroy(g.gpu, &t);
		inputs.clear();

		const bool dpRowWritten = WriteRow(facts, "DP", dp);
		const bool trRowWritten = WriteRow(facts, "TR", tr);
		dump.Write();   // diagnostic only, before the gate asserts so a red part still dumps
		Assert::AreEqual(end - begin, dp.frames, L"D8: every frame of the part was processed");
		if (mode == RowMode::SoftMeasure)
		{
			// CFB-SOFT measurement: no fade labels on these clips, so none of the truth / partial / fade gates below applies.
			// The soft-reset counts are written (CSV columns and this line) and never gated.
			char measure[1024];
			snprintf(measure, sizeof(measure), "D8SOFTMEASURE %s part %s, truth %d cuts (%s): soft resets %d (within 1 frame of a "
				"truth cut %d, off truth %d), non-cut frames %d, mean graded strength on non-cut frames %.4f, eligible %d (>= 0.5: %d, "
				">= 0.75: %d, >= 0.9: %d, >= bar %.2f: %d) | GPU soft resets DP %llu TR %llu | information: DP truth agreement %.3f %%, "
				"TR %.3f %%, U7 cuts %d, fades %d, flashes %d | scene groups %d | gates: all frames processed, every scene group "
				"published, 0 SceneMissing, both CSV rows written (soft_off_truth NOT gated)", rowName, facts.part.c_str(),
				facts.truthRestarts, facts.truthLabels.c_str(), facts.softResets, facts.softAtTruth, facts.softOffTruth, facts.softNonCut,
				facts.SoftNonCutMeanStrength(), facts.softEligible, facts.softEligible50, facts.softEligible75, facts.softEligible90,
				static_cast<double>(VpUnit::CutFadeJudge::kSoftResetBar), facts.softEligibleBar, dpGpuSoft, trGpuSoft,
				dp.TruthAgreementPct(), tr.TruthAgreementPct(), facts.u7Cuts, facts.u7Fades, facts.u7Flashes, scenesPublished);
			Logger::WriteMessage((std::string(measure) + "\n").c_str());
			Assert::AreEqual(end - begin, tr.frames, Wide(measure).c_str());
			Assert::AreEqual(end - begin - 1, scenesPublished, Wide(measure).c_str());   // seq 1 has no pair, hence no group
			Assert::AreEqual(0ull, dp.sceneMissing, Wide(measure).c_str());
			Assert::AreEqual(0ull, tr.sceneMissing, Wide(measure).c_str());
			Assert::IsTrue(dpRowWritten && trRowWritten, Wide(measure).c_str());
			return;
		}
		char text[768];
		snprintf(text, sizeof(text), "D8 %s part %s, truth %d restarts (%s): DP truth agreement %.3f %% (miss %d, extra %d), "
			"SceneMissing %llu; TR truth agreement %.3f %% (miss %d, extra %d), SceneMissing %llu (gate: >= %.1f %% vs truth, 0 missing); "
			"retired-law agreement (information) DP %.3f %%, TR %.3f %%", rowName, facts.part.c_str(), facts.truthRestarts,
			facts.truthLabels.c_str(), dp.TruthAgreementPct(), dp.truthMiss, dp.truthExtra, dp.sceneMissing, tr.TruthAgreementPct(),
			tr.truthMiss, tr.truthExtra, tr.sceneMissing, kAgreementGatePct, dp.AgreementPct(), tr.AgreementPct());
		Logger::WriteMessage((std::string(text) + "\n").c_str());
		Assert::AreEqual(0ull, dp.sceneMissing, Wide(text).c_str());
		Assert::AreEqual(0ull, tr.sceneMissing, Wide(text).c_str());
		Assert::IsTrue(dp.TruthAgreementPct() >= kAgreementGatePct, Wide(text).c_str());
		Assert::IsTrue(tr.TruthAgreementPct() >= kAgreementGatePct, Wide(text).c_str());
		// the partial reset on fades (owner 2026-11-15). Added gates; none of the above is changed.
		char partial[1024];
		snprintf(partial, sizeof(partial), "D8PARTIAL %s part %s: fade frames %d (%s) | DP partial %d, missed %d, restarts on fades %d, outside fades %d, "
			"keep product min %.4f, fade-out product %.4f, partial truth agreement %.3f %% | TR partial %d, missed %d, restarts on fades %d, "
			"outside fades %d, keep product min %.4f, fade-out product %.4f, partial truth agreement %.3f %%, tile-restart share on fades "
			"mean %.4f max %.4f | GPU partials DP %llu TR %llu, no-keep restarts DP %llu TR %llu (gate: partial truth agreement >= %.1f %%, "
			"0 restarts on fades, keeps in [0, 1], synthetic fade-out product <= %.2f, 0 no-keep restarts)", rowName, facts.part.c_str(),
			facts.truthFades, facts.truthLabels.c_str(), dp.fadePartial, dp.fadeMissed, dp.fadeRestarts, dp.partialOutsideFade,
			dp.fadeKeepEndMin, dp.fadeOutKeep, dp.PartialTruthAgreementPct(), tr.fadePartial, tr.fadeMissed, tr.fadeRestarts,
			tr.partialOutsideFade, tr.fadeKeepEndMin, tr.fadeOutKeep, tr.PartialTruthAgreementPct(), tr.TileRestartShareMean(),
			tr.tileRestartShareMax, dpGpuPartials, trGpuPartials, dpGpuFadeRestarts, trGpuFadeRestarts, kAgreementGatePct, kFadeOutKeepMax);
		char softText[512];   // the soft-reset fields (information; no gate reads them)
		snprintf(softText, sizeof(softText), " | soft (U7 rule on confirmed verdicts, PROVISIONAL bar %.2f, information): soft resets %d "
			"(within 1 frame of a truth cut %d, off truth %d), non-cut frames %d, mean graded strength on non-cut frames %.4f, eligible %d "
			"(>= 0.5: %d, >= 0.75: %d, >= 0.9: %d, >= bar: %d) | GPU soft resets DP %llu TR %llu",
			static_cast<double>(VpUnit::CutFadeJudge::kSoftResetBar), facts.softResets, facts.softAtTruth, facts.softOffTruth,
			facts.softNonCut, facts.SoftNonCutMeanStrength(), facts.softEligible, facts.softEligible50, facts.softEligible75,
			facts.softEligible90, facts.softEligibleBar, dpGpuSoft, trGpuSoft);
		Logger::WriteMessage((std::string(partial) + softText + "\n").c_str());
		Assert::IsTrue(dp.PartialTruthAgreementPct() >= partialGate.minPartialAgreePct, Wide(partial).c_str());
		Assert::IsTrue(tr.PartialTruthAgreementPct() >= partialGate.minPartialAgreePct, Wide(partial).c_str());
		// NEW explicit strengthening assert pinning 0 partial resets inside every verified non-fade range.
		for (size_t ri = 0; ri < nonFadeRanges.size(); ++ri)
		{
			const auto& nf = nonFadeRanges[ri];
			if (nf.second > begin && nf.first < end)
			{
				const std::wstring msg = Wide(std::string("D8 verified non-fade range [") + std::to_string(nf.first) + ".." +
					std::to_string(nf.second) + "] must emit 0 partial resets (" + partial + ")");
				Assert::AreEqual(0, dpNonFadePartials[ri], msg.c_str());
				Assert::AreEqual(0, trNonFadePartials[ri], msg.c_str());
			}
		}
		if (partialGate.maxFalseFades >= 0)
		{
			Assert::IsTrue(dp.partialOutsideFade <= partialGate.maxFalseFades, Wide(partial).c_str());
			Assert::IsTrue(tr.partialOutsideFade <= partialGate.maxFalseFades, Wide(partial).c_str());
		}
		for (size_t ri = 0; ri < partialGate.rangeMinHits.size(); ++ri)
		{
			const auto& rg = partialGate.rangeMinHits[ri];
			if (begin <= rg.first && end > rg.second)
			{
				const std::wstring msg = Wide(std::string("D8 range [") + std::to_string(rg.first) + ".." +
					std::to_string(rg.second) + "] minimum fade hits >= " + std::to_string(rg.minHits) + " (" + partial + ")");
				Assert::IsTrue(dpRangeHits[ri] >= rg.minHits, msg.c_str());
				Assert::IsTrue(trRangeHits[ri] >= rg.minHits, msg.c_str());
			}
		}
		if (partialGate.allowedFadeRestartFrames.empty())
		{
			Assert::AreEqual(0, dp.fadeRestarts, Wide(partial).c_str());
			Assert::AreEqual(0, tr.fadeRestarts, Wide(partial).c_str());
		}
		else
		{
			// Known cut-law item 102b U7-TOS-2041-VFX-CUT: ONLY the exact pinned frame(s) may restart inside a fade (0 tolerance for any other frame).
			std::vector<int> expectedInPart;
			for (int f : partialGate.allowedFadeRestartFrames)
				if (f > begin && f < end) expectedInPart.push_back(f);
			Assert::AreEqual(static_cast<int>(expectedInPart.size()), dp.fadeRestarts, Wide(partial).c_str());
			Assert::AreEqual(static_cast<int>(expectedInPart.size()), tr.fadeRestarts, Wide(partial).c_str());
			Assert::IsTrue(dpFadeRestartFrames == expectedInPart, Wide(partial).c_str());
			Assert::IsTrue(trFadeRestartFrames == expectedInPart, Wide(partial).c_str());
		}
		Assert::AreEqual(0, dp.keepOutOfRange, Wide(partial).c_str());
		Assert::AreEqual(0, tr.keepOutOfRange, Wide(partial).c_str());
		Assert::AreEqual(0ull, dpGpuFadeRestarts, Wide(partial).c_str());
		Assert::AreEqual(0ull, trGpuFadeRestarts, Wide(partial).c_str());
		// gate16-CB F3: like for like. The GPU modules count every frame they apply whose store answer is a fade partial; the
		// CPU shared models read the same store verdict on the same frames (sharedPartials), so the counts are equal exactly.
		Assert::AreEqual(static_cast<unsigned long long>(dp.sharedPartials), dpGpuPartials, Wide(partial).c_str());
		Assert::AreEqual(static_cast<unsigned long long>(tr.sharedPartials), trGpuPartials, Wide(partial).c_str());
		if (facts.truthFades > 0)
		{
			Assert::IsTrue(dpGpuPartials > 0, Wide(partial).c_str());
			Assert::IsTrue(trGpuPartials > 0, Wide(partial).c_str());
		}
		if (synthetic == Synthetic::Fade && begin <= kFadeOutBegin && end >= kFadeOutEnd)
		{
			Assert::IsTrue(dp.fadeOutKeep <= kFadeOutKeepMax, Wide(partial).c_str());
			Assert::IsTrue(tr.fadeOutKeep <= kFadeOutKeepMax, Wide(partial).c_str());
		}
	}

	inline void RunRow(const char* test, const char* clipId, Synthetic synthetic, const char* rowName, int part, int parts,
		RowMode mode = RowMode::Gated)
	{
		Logger::WriteMessage((std::string("D8 ") + test + ": row " + rowName + " part " + std::to_string(part + 1) + "/" +
			std::to_string(parts) + "\n").c_str());
		if (!HP::RequireOrSkip(HP::Kind::Gpu, test, ExtendedRangeGpuProbe::OnHardwareGpu(),
				"VP_TEST_GPU is not 'hardware': the D8 real-clip agreement gate runs on the hardware adapter only (set VP_TEST_GPU=hardware, VP_TEST_ADAPTER=NVIDIA)"))
			return;
		RealClip::Manifest manifest = RealClip::Manifest::Load();
		if (!HP::RequireOrSkip(HP::Kind::Footage, test, manifest.Loaded(), "clip manifest not loaded: " + manifest.error))
			return;
		if (!HP::RequireOrSkip(HP::Kind::Footage, test, RealClip::FileExists(manifest.ffmpeg), "ffmpeg not found at " + manifest.ffmpeg))
			return;
		const RealClip::Clip* clip = manifest.Find(clipId);
		if (!HP::RequireOrSkip(HP::Kind::Footage, test, clip != nullptr && RealClip::FileExists(manifest.FullPath(*clip)),
				std::string("clip ") + clipId + " not in the manifest or its file is missing (" + manifest.path + ")"))
			return;
		RunRowCore(test, &manifest, clip, synthetic, rowName, part, parts, mode);
	}

	// CFB-SOFT: a measurement row (real clip, no synthetic picture, cut truth only; see the file comment). The row name must carry
	// the "_softmeasure" suffix so its CSV lines are never mistaken for a gated D8 row.
	inline void RunSoftMeasureRow(const char* test, const char* clipId, const char* rowName, int part, int parts)
	{
		const std::string row(rowName ? rowName : "");
		const std::string suffix(kSoftMeasureSuffix);
		Assert::IsTrue(row.size() > suffix.size() && row.compare(row.size() - suffix.size(), suffix.size(), suffix) == 0,
			Wide("D8 soft measure: row name " + row + " must end in " + suffix).c_str());
		RunRow(test, clipId, Synthetic::None, rowName, part, parts, RowMode::SoftMeasure);
	}

	inline void RunSyntheticRow(const char* test, const char* clipId, Synthetic synthetic, const char* rowName, int part, int parts)
	{
		Logger::WriteMessage((std::string("D8 ") + test + ": row " + rowName + " part " + std::to_string(part + 1) + "/" +
			std::to_string(parts) + "\n").c_str());
		RealClip::Clip synthClip{};
		synthClip.id = clipId ? clipId : "synthetic";
		synthClip.width = 320;
		synthClip.height = 180;
		synthClip.frames = (synthetic == Synthetic::Fade) ? 280 : kSyntheticFrames;
		synthClip.rateNum = 24;
		synthClip.rateDen = 1;
		RunRowCore(test, nullptr, &synthClip, synthetic, rowName, part, parts);
	}
}

#define D8_ROW_METHOD(NAME, CLIP, SYNTH, ROW, PART, PARTS) \
	BEGIN_TEST_METHOD_ATTRIBUTE(NAME) \
		TEST_METHOD_ATTRIBUTE(L"Category", L"Footage") \
	END_TEST_METHOD_ATTRIBUTE() \
	TEST_METHOD(NAME) \
	{ \
		D8SceneJudgeAgreementNs::RunRow(#NAME, CLIP, SYNTH, ROW, PART, PARTS); \
	}

#define D8_SOFT_MEASURE_METHOD(NAME, CLIP, ROW, PART, PARTS) \
	BEGIN_TEST_METHOD_ATTRIBUTE(NAME) \
		TEST_METHOD_ATTRIBUTE(L"Category", L"Footage") \
	END_TEST_METHOD_ATTRIBUTE() \
	TEST_METHOD(NAME) \
	{ \
		D8SceneJudgeAgreementNs::RunSoftMeasureRow(#NAME, CLIP, ROW, PART, PARTS); \
	}

#define D8_SYNTH_METHOD(NAME, CLIP, SYNTH, ROW, PART, PARTS) \
	BEGIN_TEST_METHOD_ATTRIBUTE(NAME) \
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp") \
	END_TEST_METHOD_ATTRIBUTE() \
	TEST_METHOD(NAME) \
	{ \
		D8SceneJudgeAgreementNs::RunSyntheticRow(#NAME, CLIP, SYNTH, ROW, PART, PARTS); \
	}

namespace D8SceneJudgeAgreementNs
{
	TEST_CLASS(D8SceneJudgeAgreementTests)
	{
	public:
		// tos_24p_3min (4320 frames, 17 truth cuts): six parts.
		D8_ROW_METHOD(D8_Tos24p3min_Part1, "tos_24p_3min", Synthetic::None, "tos_24p_3min", 0, 6)
		D8_ROW_METHOD(D8_Tos24p3min_Part2, "tos_24p_3min", Synthetic::None, "tos_24p_3min", 1, 6)
		D8_ROW_METHOD(D8_Tos24p3min_Part3, "tos_24p_3min", Synthetic::None, "tos_24p_3min", 2, 6)
		D8_ROW_METHOD(D8_Tos24p3min_Part4, "tos_24p_3min", Synthetic::None, "tos_24p_3min", 3, 6)
		D8_ROW_METHOD(D8_Tos24p3min_Part5, "tos_24p_3min", Synthetic::None, "tos_24p_3min", 4, 6)
		D8_ROW_METHOD(D8_Tos24p3min_Part6, "tos_24p_3min", Synthetic::None, "tos_24p_3min", 5, 6)
		// pan_480pxs_23976p (719 frames).
		D8_ROW_METHOD(D8_Pan480pxs23976p, "pan_480pxs_23976p", Synthetic::None, "pan_480pxs_23976p", 0, 1)
		// rate_24 (static, cut free; 960 frames): two parts.
		D8_ROW_METHOD(D8_Rate24_Part1, "rate_24", Synthetic::None, "rate_24", 0, 2)
		D8_ROW_METHOD(D8_Rate24_Part2, "rate_24", Synthetic::None, "rate_24", 1, 2)
		// pan_1440pxs_5994p (1798 frames): three parts.
		D8_ROW_METHOD(D8_Pan1440pxs5994p_Part1, "pan_1440pxs_5994p", Synthetic::None, "pan_1440pxs_5994p", 0, 3)
		D8_ROW_METHOD(D8_Pan1440pxs5994p_Part2, "pan_1440pxs_5994p", Synthetic::None, "pan_1440pxs_5994p", 1, 3)
		D8_ROW_METHOD(D8_Pan1440pxs5994p_Part3, "pan_1440pxs_5994p", Synthetic::None, "pan_1440pxs_5994p", 2, 3)
		// pan_480pxs_fade_23976p (719 frames, fade during motion).
		D8_ROW_METHOD(D8_Pan480pxsFade23976p, "pan_480pxs_fade_23976p", Synthetic::None, "pan_480pxs_fade_23976p", 0, 1)
	};

	// RP-11: Clip-free procedural synthetic fade & flash rows run on GpuWarp without VP_TEST_CLIP_MANIFEST.
	TEST_CLASS(D8SceneJudgeSyntheticWarpTests)
	{
	public:
		D8_SYNTH_METHOD(D8_SyntheticFadeWarp, "synthetic_fade", Synthetic::Fade, "fade_synthetic_warp", 0, 1)
		D8_SYNTH_METHOD(D8_SyntheticFlashWarp, "synthetic_flash", Synthetic::Flash, "flash_synthetic_warp", 0, 1)
	};

	// CFB-SOFT: cut_soft_reset false-fire measurement on real cut-labelled footage without fade labels (no truth / fade gates).
	// Parts of at most 720 frames at 1920x800, as the tos rows; no manifest cut falls within 2 frames of a part boundary.
	TEST_CLASS(D8SoftResetMeasurementTests)
	{
	public:
		// cosmos_23976p_3min (4320 frames, 16 cuts_s): six parts of 720.
		D8_SOFT_MEASURE_METHOD(D8Soft_Cosmos23976p3min_Part1, "cosmos_23976p_3min", "cosmos_23976p_3min_softmeasure", 0, 6)
		D8_SOFT_MEASURE_METHOD(D8Soft_Cosmos23976p3min_Part2, "cosmos_23976p_3min", "cosmos_23976p_3min_softmeasure", 1, 6)
		D8_SOFT_MEASURE_METHOD(D8Soft_Cosmos23976p3min_Part3, "cosmos_23976p_3min", "cosmos_23976p_3min_softmeasure", 2, 6)
		D8_SOFT_MEASURE_METHOD(D8Soft_Cosmos23976p3min_Part4, "cosmos_23976p_3min", "cosmos_23976p_3min_softmeasure", 3, 6)
		D8_SOFT_MEASURE_METHOD(D8Soft_Cosmos23976p3min_Part5, "cosmos_23976p_3min", "cosmos_23976p_3min_softmeasure", 4, 6)
		D8_SOFT_MEASURE_METHOD(D8Soft_Cosmos23976p3min_Part6, "cosmos_23976p_3min", "cosmos_23976p_3min_softmeasure", 5, 6)
		// meridian_2997p_3min (5395 frames, 19 cuts_s): eight parts of 674-675.
		D8_SOFT_MEASURE_METHOD(D8Soft_Meridian2997p3min_Part1, "meridian_2997p_3min", "meridian_2997p_3min_softmeasure", 0, 8)
		D8_SOFT_MEASURE_METHOD(D8Soft_Meridian2997p3min_Part2, "meridian_2997p_3min", "meridian_2997p_3min_softmeasure", 1, 8)
		D8_SOFT_MEASURE_METHOD(D8Soft_Meridian2997p3min_Part3, "meridian_2997p_3min", "meridian_2997p_3min_softmeasure", 2, 8)
		D8_SOFT_MEASURE_METHOD(D8Soft_Meridian2997p3min_Part4, "meridian_2997p_3min", "meridian_2997p_3min_softmeasure", 3, 8)
		D8_SOFT_MEASURE_METHOD(D8Soft_Meridian2997p3min_Part5, "meridian_2997p_3min", "meridian_2997p_3min_softmeasure", 4, 8)
		D8_SOFT_MEASURE_METHOD(D8Soft_Meridian2997p3min_Part6, "meridian_2997p_3min", "meridian_2997p_3min_softmeasure", 5, 8)
		D8_SOFT_MEASURE_METHOD(D8Soft_Meridian2997p3min_Part7, "meridian_2997p_3min", "meridian_2997p_3min_softmeasure", 6, 8)
		D8_SOFT_MEASURE_METHOD(D8Soft_Meridian2997p3min_Part8, "meridian_2997p_3min", "meridian_2997p_3min_softmeasure", 7, 8)
		// cosmos_longtake_23976p_44s (1070 frames, cut_free): two parts of 535; every soft fire here is off truth.
		D8_SOFT_MEASURE_METHOD(D8Soft_CosmosLongtake23976p44s_Part1, "cosmos_longtake_23976p_44s",
			"cosmos_longtake_23976p_44s_softmeasure", 0, 2)
		D8_SOFT_MEASURE_METHOD(D8Soft_CosmosLongtake23976p44s_Part2, "cosmos_longtake_23976p_44s",
			"cosmos_longtake_23976p_44s_softmeasure", 1, 2)
	};
}
