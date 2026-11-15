# CutFadeJudge (shared unit U7, `VpUnit::CutFadeJudge`)

The one cut / fade / flash decision (doc 62, section 1.2 U7): `CutFadeJudge.h`, `kUnitVersion = 2`. Bill's SceneDetector stays the Original pathway and is untouched.

- `ClassifyEvents` (moved unchanged from the lane): two P4 records -> cut / "cut possible" / fade / flash; `StrengthOf` maps it to the Indicator strengths (FULL = cut, MINOR = cut possible).
- `FadeRun` + `FoldFadeRun` (unit version 2, the multi-frame fade law): the pair law needs a mean step of spread / 64 per pair, so a slow fade (a 2 s fade at 24p moves about 1/100 of the spread per pair) was found on only its last frames. The caller keeps one `FadeRun` per stream and folds every pair in order; the frame's fade = the pair law's fade OR the run's. A run = consecutive pairs whose p99 moves one way (p99 holding stays in the run; a cut, a flash, a reversal or a mean jump >= spread / 4 ends it; a repeated record leaves it as it is). A pair in a run of >= 2 pairs (`kFadeRunMinPairs`) is a fade when its mean and p99 moved the run's way and the run from its first record to this one is a gain about a plausible black: the black implied by mean and p99 lies in FadeFit's window (`kFadeMinBlack` .. `kFadeMaxBlack`, 8-bit-like codes, x `kP4CodesPerEightBit`) and |1 - gain| > `kFadeRunMinGain` = 0.02. A run continues only from the record it ends at (`FadeRunEndsAt`), so a skipped frame or a restarted numbering starts a new run. Mean and p99 (not p01): p01 jitters by several bins on dark pictures (the sub-black tail). Cut, "cut possible" and flash are unchanged. Producer: the skeleton's scene product (`SkeletonModule::SceneFactsOf`, a ring of the run per frame, rebuilt from the lane's older P4 records when an entry is missing).
- `GridHistCut` + `MeanAbsDifference`: the HDR veto detector's rule; its thresholds (`kGridDifference`, `kHistogramDistance`, `kHistogramDistanceAlone`) are the single source and `HdrVetoCutDetector` aliases them.
- `FadeFit`: CPU twin of the matcher's M4 fade law with its switch in `FadeParams::enabled`. The law's numbers are named constants (`kFadeMinStepCodes`, `kFadeMaxStepCodes`, `kFadeMinBlack`, `kFadeMaxBlack`, `kFadeScaleEps`, `kFadeGain*`, ...); the matcher takes its per-frame step window from `FadeParams` (scaled to the measured source rate, never a literal rate).
- GLSL (moved byte-for-byte from the consumers; the consumers splice or dispatch the unit's text): `FadeKernelHeader` / `FadeKernelBody` (the matcher's M4 fade test, `DejudderWarp.cpp`), `TrustCutRegionalLine` / `TrustCutPlainLine` (the matcher's frame-trust cut; the histogram sweep it reads is `SourceStats::CoarseHistBody`, U6), `MeanStepCutLine` (AdaptiveDownscale's scalar-pass cut). CPU twins: `FadeFit`, `TrustCut`, `MeanStepCut`.
- Law of the two added cuts: matcher trust cut = share of trusted blocks below the minimum share AND (coarse histogram distance above the cut threshold OR share below `kTrustCutShareAlone` = 0.05); without the regional hold the share alone. AdaptiveDownscale cut = no state yet, or the frame's mean luma (8-bit codes) moved more than `kMeanStepCutCodes` = 20.
- Identity (unit version 1, W1-SU): no unit version bump then (additive, byte-identical). The assembled matcher and AdaptiveDownscale kernels were proven textually identical to the base kernels; the fragment hashes are pinned in `SharedUnitsW1Tests` (`ResidualKernelTextIsTheTextTheConsumersCarried`) and the existing GPU tests (`DejudderHookTests`, `EstimatorHookTests`, the AdaptiveDownscale GPU tests) are the behavioural identity gate.
- Not migrated: SRM `FrameCutJudge`, LED look-ahead and the SA3 reader switch come later. The matcher's fade APPLICATION (B x gain + offset in its half-luma pass, reading `fade_state`) is a consumer of the fade state this unit writes, not a second judgement.

Unit: input/source_analysis (events/shared)

## Settings
| Key | Section | Type | Range / values | Default | Config placement | Original (Bill) | Fallbacks / status | Tiers |
|---|---|---|---|---|---|---|---|---|
| (none) | | | | | | | | |

## Environment and diagnostics
| Name | Purpose | Default | Scope (test/debug/runtime) |
|---|---|---|---|
| (none) | | | |

## Products
P4 event (cut / fade / flash are derived from the P4 records; the skeleton's scene product stores the cut / fade verdict once per frame in the frame-analysis store). Unit version 2; consumers: lane classifier, HDR veto detector, the skeleton scene product (read by detail_pulse_stabilise, texture_restore and the camera extension through the store); matcher, LED, SRM later. Absent or stale: the consumer's own reduced path.

## Design goal, philosophy and decisions
- One cut / fade / flash judgement for every consumer (00-UNIVERSAL rules 1 and 20; doc 62 s1.2 U7). Consumers adapt to it as a registered fix with an owner before/after table (lead8\FIX-B6-D8.md), never a private variant.
- Multi-frame fade law, unit version 2 (2026-11-15; source: refs\102b row U7-MULTIFRAME-FADE-LAW and lead16\attrib-d8-t1b.md, D8_SyntheticFade on e06026518: the pair law fired on 12 of 56 slow-fade frames; owner D8 target agreement >= 99.5 %, SceneMissing 0, owner-decisions 671/673 as cited in lead15\opus-audit-L-B6.md). Evidence is the accumulated gain of a monotone run, so no frame rate, fade length or window length enters (00-UNIVERSAL rule 6); the black window and the two-pair minimum are FadeFit's (M4) own. Hard cuts are unchanged. Owner ruling 2026-11-15 (relayed by lead 16, lead16 review-u7fade.md): the D8 target is agreement with the TRUTH (real cuts and fades), not with the retired private judges. Derivation and per-clip expectation: lead16 handover folder, file u7fade-report.md.

## Status and fallbacks
No downgrade of its own. The Original (Bill) SceneDetector remains available as the original authority.

## Tests
`VideoProcessor-Test.dll`, classes `CutFadeJudgeFadeRunTests` (the multi-frame fade law on real P4 records of synthetic fades, a static picture, a pan, repeats and a cut; CPU only) and `SharedUnitsW1Tests` (CPU only; frozen-copy identity proofs, kernel-text hashes and law cases; GPU identity: `DejudderHookTests`, `EstimatorHookTests`, the AdaptiveDownscale GPU tests, run by the train owner on a mains-powered GPU): `vstest.console.exe x64\Release\VideoProcessor-Test.dll /TestCaseFilter:FullyQualifiedName~SharedUnitsW1Tests /Logger:trx`. Checker: `python -I tools/check_shared_units.py --strict`.
