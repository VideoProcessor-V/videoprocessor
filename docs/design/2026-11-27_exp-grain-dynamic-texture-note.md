# Grain Separation L#6 (`GS 209`): Pair-Level Dynamic-Texture Veto on `mirrorGate`

Date: 2026-11-27
Status: Pair-level veto landed (`mirrorGate` remains **default OFF**)
Authority: `verdict-V7.md` row `MISS-grain-3` (ACCEPT AMEND — `NLF_t` half rejected; pair-level veto only); `batch4-packages.md` (`R8`).

---

## 1. Why the `NLF_t` Half Is Rejected

In `GrainLevel::Estimator::RunTemporal` (`src/VP-V/modules/repair/grain_split/GrainLevel.h:515-528`), the per-block temporal noise floor is bounded from above by the single-frame unit-4 estimate:

$$N_b = \min\left(N_{\text{unit4}},\, c_t \cdot \mathrm{NLF}_t(L_b)\right)$$

Because of the $\min(\cdot)$ form, incoherent energy from dynamic textures (water ripples, falling rain, wind-blown foliage) inflating $\mathrm{NLF}_t$ **cannot** raise $N_b$ above $N_{\text{unit4}}$. No modification to the $\mathrm{NLF}_t$ accumulation path is needed or permitted.

## 2. Pair-Level Dynamic-Texture Veto (Zero Duplicate Detector)

When `Params::mirrorGate` is enabled (still **default `false`**; exercised in T2 experiments), incoherent high-energy regions ($\rho < \text{mirrorRho}$ and $I_r \ge \text{mirrorMinEnergy} \cdot N_b$) have their structure weight $f'$ attenuated by $(1 - h)$, routing incoherent energy to the grain layer $G$.

On dynamic-texture scenes (water, rain, foliage), true scene detail is temporally incoherent and would be misrouted into $G$ by `mirrorGate`. Per Rule 1 ("one computation per shared unit") and `verdict-V7.md:16`:

- **Reuse the camera model's existing pair-level `DynamicTexture` verdict** (`DynamicTexture.h`), passed in through `GrainLevel::Context::dynamicTexture` (default `false`). **Do NOT build a second detector.**
- Gate the mirror step with `const bool mirrorActive = p_.mirrorGate && !ctx.dynamicTexture;`.
- Surface the veto explicitly via `GrainLevel::Result::mirrorVetoedByDynamicTexture = p_.mirrorGate && ctx.dynamicTexture;` (Rule 4: no silent vetoes). When vetoed, `r.mirrorRegions == 0` and $f'$ is completely unattenuated.
- Any future per-block dynamic-texture flag stays in the `GEM-EXP` experimental lane.

## 3. CE Co-Review & T2 Detail-Loss Gate Checklist (Required Before `mirrorGate` Can Turn ON)

`Params::mirrorGate` MUST remain `false` by default until every gate below is signed off:

1. **CE Co-Review:** Confirm `Context::dynamicTexture` wiring from the camera model's pair-level `DynamicTexture` verdict across all temporal grain-level callers with zero duplicate texture detection.
2. **T2 Detail-Loss Corpus Expansion:** Add real encoded **water**, **rain**, and **foliage** clips to the T2 detail-loss evaluation gate alongside the existing `FrozenLeak` and two-seed isolation gates (PSNR/VMAF never tune $\kappa$ or $\mathrm{NLF}$).
3. **Zero Detail Leak Verification:** Prove `FrozenLeak` on dynamic-texture clips with `mirrorGate = true` + `dynamicTexture` veto matches `mirrorGate = false` (zero structure routed into $G$), while pure-noise incoherent negative controls still fire `mirrorRegions > 0` when `dynamicTexture == false`.
4. **Owner Sign-Off:** Explicit Owner approval before changing `Params::mirrorGate` default from `false`.
