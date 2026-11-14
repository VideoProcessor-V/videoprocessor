# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""V1 per-arm proof the blend really ran + V5 arm-6 settle/hold proposal (scratch; reads logs, no product code).
U5 never saw the CNN + faithful blend status line in any log, while the "not applied on the last frame
(prescale ratio not 1 or 2)" line appeared in every arm, so a sweep arm without proof is suspect."""
import numpy as np

APPLIED = ("Adaptive upscale: CNN + faithful blend",
           "Adaptive upscale: faithful branch from the source picture",
           "Adaptive upscale: faithful branch from the doubler's output at source resolution")
NOT_APPLIED = "Adaptive upscale: not applied on the last frame"


def blend_proof(log_text):
    return dict(applied=sum(log_text.count(s) for s in APPLIED), not_applied=log_text.count(NOT_APPLIED))


def require_blend(log_text, expect_blend):
    """expect_blend True: >= 1 applied line and no not-applied line, else the arm is INVALID.
    False: zero applied lines (a control arm that blended is also invalid)."""
    p = blend_proof(log_text)
    ok = (p["applied"] > 0 and p["not_applied"] == 0) if expect_blend else p["applied"] == 0
    return dict(ok=ok, **p)


def output_differs(out, sharp_only, min_frac=0.01, min_abs=0.5):
    """Numeric proof independent of logs: a blended output differs from the sharp-only render by > min_abs codes
    on at least min_frac of pixels (unless w == 1 everywhere, where equality is the proof of w)."""
    d = np.abs(np.asarray(out, np.float64) - np.asarray(sharp_only, np.float64))
    frac = float((d > min_abs).mean())
    return dict(frac=frac, ok=bool(frac >= min_frac))


def settle_proposal(settle, hold, held_for_queue, frames, estimates_after_settle, settled_after_s):
    """V5. U5 arm 6: settle 3.0 passed only at 3.8 s with 23 estimates, 106 of 131 frames held for the queue, so
    every job ended rc 7. A wall-clock settle fails when the queue holds frames. Proposal: size settle from the
    estimate rate (target 60 estimates), double the hold when the hold rate predicts failure, and have a preflight
    refuse to start the arm above a 25% hold rate (visible, not a silent retry)."""
    hold_rate = held_for_queue / max(frames, 1)
    need = 60
    return dict(hold_rate=hold_rate, refuse=hold_rate > 0.25,
                settle_s=max(settle, settled_after_s * need / max(estimates_after_settle, 1)),
                hold=hold if hold_rate <= 0.25 else hold * 2.0,
                note="proposal; verify in the GPU window (M2b), not before")
