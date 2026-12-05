# Motion constants register

Derived and reference constants in the motion module that are not rates or tuned values. Each entry names the site (by symbol,
line numbers drift), the value, its derivation, and what would invalidate it. Rule: a new derived factor gets an entry here when it
is added. Owner rule "never hard-code rates/resolutions": reference geometries below are scale references for proportional
normalisation, not the supported resolutions.

## MOB-12: CameraSmoother LOO fallback threshold, 1920x1080 reference

- Site: `CameraLink::DerivedLooBaseThresholdPx`, src/VP-V/modules/motion/estimation/global_model/link/CameraSmoother.cpp.
- Value: `3.0 * (0.25 * scale)` pixels, `scale = max(1, w / 1920, h / 1080)` of the camera picture rectangle.
- Derivation: the leave-one-out (LOO) innovation spike threshold used when neither BlockData nor CRD2 carries `absThresholdPx`
  equals `Config::absThresholdSigmas` (3.0) times `PairPrecision` (0.25 px at the 16 px block). The nominal matcher block size
  scales with the picture raster from 16 px at 1080p (32 px at 4K, 64 px at 8K), and PairPrecision scales as `blockSize / 16`.
  1920x1080 is therefore the raster at which the block is 16 px; it is a scale reference, not a supported-resolution list.
  The `max(1, ...)` floor keeps sub-1080p pictures at the 16 px block value (the block does not shrink below 16).
- Invalidated by: a change of the nominal block rule (block size no longer 16 at 1080p), or of `absThresholdSigmas`.
- Status: derived normalisation, kept (audit MOB-12, VERIFIED, LS-MO-CONS item 4).

## FC #9: GlobalModelFit step-bend check factors (2.0 x band, 0.5 x band, (13/48)H)

- Site: `GlobalModelFit.cpp`, the two-layer bend-demotion block (`stepBend`, "Triangle-inequality step-bend check").
- Factors, all derived from the per-sample residual band (`band = sum sqrt(Threshold2)` over a layer's samples; one band is
  the inlier half-width of one rigid model):
  - `2.0 * band` (`(sepA + sepB) > 2.0 * (bandA + bandB)`): triangle inequality. A single rigid model within one band of both
    layers' displacements implies the two layers' displacements differ by at most 2 bands per sample. Separation beyond 2 bands
    therefore means no unbent rigid model fits both; below it, one-motion parallax cannot be excluded.
  - `0.5 * band` (`depA > 0.5 * bandA && depB > 0.5 * bandB`): the outer half-band boundary. A bent ramp must depart from each
    layer's model by more than half a band on average to be distinguishable from the layer's own residual noise.
  - `(13/48) * H`: the mean departure of a bent Affine/Homography ramp across a step of height H from each layer's model
    (integral of the ramp deviation over the step, normalised). With H > 2 band (the triangle check above) this is
    `> (13/48) * 2 = 0.5417 band`, which exceeds the 0.5 band boundary; the two factors are consistent by construction.
    It appears only in the comment/derivation, not as a code literal.
- None is tuned on data. Tied to the cost test `(costW - costSplit) / costW > complexityPenaltyPerParam * ParamCount(splitTy)`.
- `thirdAmb` reuses the existing `ratio / 0.5` scale (consistent, no new factor).
- Invalidated by: a change of the residual band definition (`Threshold2`) or of the two-layer cost test.
- Status: documented (audit FC #9, LS-MO-CONS item 5).
