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
