# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""TD v2 Step 0 stream registry (tuning vs held-out). Paths are read-only inputs under D:\\testclips.

TUNING = content that Passes 3-5 were tuned on (sol150, noct120, Meridian 20988-21412 = mer_dark / r3_merdark).
HELDOUT = content never used for tuning by anyone (estimator choices must be confirmed here).
prio 1 = first results table; prio 2 = second wave.
"""
import json
import os

OR2 = r"D:\testclips\td-oracle2"
R3 = r"D:\testclips\round3"
S0 = r"D:\testclips\td-step0"


def _or2(mid, enc, csv=True):
    return dict(master=OR2 + rf"\masters\{mid}.mkv", encoded=OR2 + rf"\enc\{mid}__{enc}.mp4",
                csv=(OR2 + rf"\enc\{mid}__{enc}.csv") if csv else "")


def _s0(mid, enc, existing_master=None):
    ext = "mkv" if enc.startswith("svt") else "mp4"
    m = existing_master or (S0 + rf"\masters\{mid}.mkv")
    return dict(master=m, encoded=S0 + rf"\enc\{mid}__{enc}.{ext}",
                csv=(S0 + rf"\enc\{mid}__{enc}.csv") if enc.startswith("x265") else "")


S4 = r"D:\testclips\td-step0-4k"
# 4K PRIMARY set (owner 11-28): per master the starved tier (x265_low, svtav1_low) and the Apple-TV-like tier (x265_atv).
_M4 = {
    # id: (set, content, dynamic range)
    "crowd_run": ("heldout", "running crowd, heavy motion", "SDR"),
    "park_joy": ("heldout", "people past trees and water, pan", "SDR"),
    "jockey": ("heldout", "horse race, fast tracking pan", "SDR"),
    "yacht": ("heldout", "yacht, water, sky", "SDR"),
    "sol_hdr": ("tuning", "anime action (Sol Levante)", "HDR10"),
    "noct_hdr": ("tuning", "film grain, music (Nocturne)", "HDR10"),
    "mer_smoke4k": ("heldout", "smoke, face, dark interior", "SDR"),
    "mer_dark4k": ("tuning", "dark scene (Meridian 20988)", "SDR"),
    "spk_sparks4k": ("heldout", "grinding sparks, dark", "SDR"),
}
_T4 = {"x265_low": ("starved", "HEVC 10b ABR (Netflix-like low)"), "svtav1_low": ("starved", "AV1 10b VBR (Netflix-like low)"),
       "x265_atv": ("atv", "HEVC 10b CRF19 capped (Apple-TV-like ~25 Mb/s @24p)")}
STREAMS_4K = {}
for _mid, (_set, _content, _dr) in _M4.items():
    for _enc, (_tier, _codec) in _T4.items():
        _ext = "mkv" if _enc.startswith("svt") else "mp4"
        STREAMS_4K["4k_%s_%s" % (_mid, _enc)] = dict(
            set=_set, prio=1 if _enc != "svtav1_low" or _mid in ("crowd_run", "mer_dark4k", "noct_hdr") else 2,
            tier=_tier, codec=_codec + ", " + _dr, content=_content, master=S4 + rf"\masters\{_mid}.mkv",
            encoded=S4 + rf"\enc\{_mid}__{_enc}.{_ext}", csv=(S4 + rf"\enc\{_mid}__{_enc}.csv") if _enc.startswith("x265") else "")

STREAMS = {
    # ---- tuning content ----
    "sol150_x265_low": dict(set="tuning", prio=1, codec="HEVC 10b ABR 1.4M 24p", content="anime action", **_or2("sol150", "x265_low")),
    "sol150_x264_low": dict(set="tuning", prio=2, codec="H.264 8b ABR 2M 24p", content="anime action", **_or2("sol150", "x264_low", False)),
    "noct120_x265_low": dict(set="tuning", prio=1, codec="HEVC 10b ABR 2.5M 60p", content="film grain, music", **_or2("noct120", "x265_low")),
    "mer_dark_x265_low": dict(set="tuning", prio=1, codec="HEVC 10b ABR 2.5M 60p", content="dark scene", **_or2("mer_dark", "x265_low")),
    "mer_dark_svtav1_low": dict(set="tuning", prio=1, codec="AV1 10b VBR 2.5M 60p", content="dark scene",
                                **_s0("mer_dark", "svtav1_low", OR2 + r"\masters\mer_dark.mkv")),
    "mer_dark_x265_high": dict(set="tuning", prio=2, codec="HEVC 10b CRF19 cap 14.4M 60p (Apple-TV-like)", content="dark scene",
                               **_s0("mer_dark", "x265_high", OR2 + r"\masters\mer_dark.mkv")),
    "r3_merdark_svtav1_crf_low": dict(set="tuning", prio=2, codec="AV1 8b capped CRF38 4K60", content="dark scene (4K)",
                                      master=R3 + r"\masters\r3_merdark.mkv", encoded=R3 + r"\enc\r3_merdark__svtav1_crf_low.mkv", csv=""),
    # ---- held-out content ----
    "mer_smoke_x265_low": dict(set="heldout", prio=1, codec="HEVC 10b ABR 2.5M 60p", content="smoke, face, dark interior", **_s0("mer_smoke", "x265_low")),
    "mer_smoke_svtav1_low": dict(set="heldout", prio=2, codec="AV1 10b VBR 2.5M 60p", content="smoke, face, dark interior", **_s0("mer_smoke", "svtav1_low")),
    "mer_storm_x265_low": dict(set="heldout", prio=1, codec="HEVC 10b ABR 2.5M 60p", content="storm sky, waves, spray", **_s0("mer_storm", "x265_low")),
    "mer_storm_x265_high": dict(set="heldout", prio=1, codec="HEVC 10b CRF19 cap 14.4M 60p (Apple-TV-like)", content="storm sky, waves, spray", **_s0("mer_storm", "x265_high")),
    "spk_sparks_x265_low": dict(set="heldout", prio=1, codec="HEVC 10b ABR 2.5M 60p", content="grinding sparks, dark", **_s0("spk_sparks", "x265_low")),
    "spk_sparks_svtav1_low": dict(set="heldout", prio=2, codec="AV1 10b VBR 2.5M 60p", content="grinding sparks, dark", **_s0("spk_sparks", "svtav1_low")),
    "spk_sparks_x265_high": dict(set="heldout", prio=2, codec="HEVC 10b CRF19 cap 14.4M 60p (Apple-TV-like)", content="grinding sparks, dark", **_s0("spk_sparks", "x265_high")),
    "elf_tango_x265_low": dict(set="heldout", prio=1, codec="HEVC 10b ABR 2.5M 60p", content="dancing crowd, faces, motion", **_s0("elf_tango", "x265_low")),
    "noct300_svtav1_low": dict(set="heldout", prio=1, codec="AV1 10b VBR 2.5M 60p", content="film grain, music",
                               **_s0("noct300", "svtav1_low", OR2 + r"\masters\noct300.mkv")),
    "noct300_x265_low": dict(set="heldout", prio=2, codec="HEVC 10b ABR 2.5M 60p", content="film grain, music", **_or2("noct300", "x265_low")),
    "elf_food_x265_low": dict(set="heldout", prio=2, codec="HEVC 10b ABR 2.5M 60p", content="market, people", **_or2("elf_food", "x265_low")),
    "sol40_x265_low": dict(set="heldout", prio=2, codec="HEVC 10b ABR 1.4M 24p", content="anime whip pan", **_or2("sol40", "x265_low")),
    "spk_still_x264_low": dict(set="heldout", prio=2, codec="H.264 8b ABR 3.6M 60p", content="static dark", **_or2("spk_still", "x264_low", False)),
}

STREAMS.update(STREAMS_4K)
# The fixed-bitrate 4K encodes above (make_data_4k.py, stopped 11-28 16:45, inventory DUP-1) are kept as the
# UNIFORM-BITRATE CONTROL (like make_streaming_encodes.py --uniform); only finished ones (.ok) are ever prepped.
for _v in STREAMS_4K.values():
    _v["tier"] = _v["tier"] + "_cbr_control"

# 4K set from the streaming-realistic generator (tools/eval/make_streaming_encodes.py, per-shot VBR ladders):
# the suite JSON IS the registry (a case is listed only once its encode is complete).
SUITE_4K = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "suites", "td_step0_4k.json")
_SUITE_SET = {"s0_" + k: v[0] for k, v in _M4.items()}
_SUITE_CONTENT = {"s0_" + k: (v[1], v[2]) for k, v in _M4.items()}


def suite_streams(path=SUITE_4K):
    """{sid: stream dict} for the cases of the generator suite (sid = 'g4k_' + case id)."""
    if not os.path.exists(path):
        return {}
    with open(path, "r", encoding="utf8") as f:
        suite = json.load(f)
    out = {}
    for c in suite.get("cases", []):
        st = c["streaming"]
        clip = c["clip"]
        content, dr = _SUITE_CONTENT.get(clip, (c.get("content_type", ""), ""))
        out["g4k_" + c["id"]] = dict(
            set=_SUITE_SET.get(clip, "heldout"), prio=1, tier="atv" if st["ladder"] == "uhd_atv" else "starved",
            codec="%s %s %s per-shot VBR target %d kb/s (measured %.0f), %s" % (
                st["preset"], st["ladder"], st["rung"], st["target_kbps"], st["measured_kbps"], dr),
            content=content, master=c["master"]["path"], encoded=c["coded"]["path"], csv="", ready=True,
            shots=st["shots"], target_kbps=st["target_kbps"])
    return out


STREAMS.update(suite_streams())
