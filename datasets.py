"""datasets.py: External manifest-driven dataset loaders implementing contracts.FrameSource.

Strictly outside stations/*.py: all clip paths, place metadata, crop boxes, and made-figure
generators live here and read from manifests/test_sets.json.
Real in-between pictures (`truth()`) are exposed strictly to metrics.py / run.py for judging
and are NEVER passed to or readable by any station!
"""
from __future__ import annotations

import glob
import importlib.util
import json
import os
import sys
from collections import OrderedDict
from typing import Any, Dict, List, Optional, Tuple
import cv2
import numpy as np
import torch
import torch.nn.functional as Fn

import ops

MANIFEST_PATH = os.path.join(os.path.dirname(os.path.abspath(__file__)), "manifests", "test_sets.json")

# Strict pairing contract between soft\repair\fld\<tag> and its half-res thing-label prefix.
# Never cross-wire T2_v5 (rep.py / N, N2) onto fld\M (rep_M.py / T_v5): different integer thing IDs
# break plug.px (TL == T) matching and collapse repaired foreground coverage!
REPAIR_TAG_THING_PREFIX: Dict[str, str] = {
    "M": "T_v5",
    "I": "T_v5",
    "Ia": "T_v5",
    "N": "T2_v5",
    "N2": "T2_v5",
}


def load_manifest(path: str = MANIFEST_PATH) -> Dict[str, Any]:
    with open(path, "r", encoding="utf-8") as fh:
        return json.load(fh)


def _read_4k_planes(clip_info: Dict[str, Any], frame_idx: int, device: torch.device) -> Tuple[torch.Tensor, torch.Tensor]:
    W, H = 3840, 2160
    n = W * H
    with open(clip_info["path"], "rb") as h:
        if clip_info["y4m"]:
            expected_bytes = n * 3 // 2
            h.seek(clip_info["header"] + frame_idx * (expected_bytes + 6) + 6)
            raw = h.read(expected_bytes)
            if len(raw) != expected_bytes:
                raise EOFError(
                    f"Short read on Y4M frame {frame_idx} from {clip_info['path']}: got {len(raw)} of {expected_bytes} bytes"
                )
            q = np.frombuffer(raw, np.uint8).astype(np.float32) * (1023.0 / 255.0)
        else:
            expected_bytes = n * 3
            h.seek(frame_idx * expected_bytes)
            raw = h.read(expected_bytes)
            if len(raw) != expected_bytes:
                raise EOFError(
                    f"Short read on raw frame {frame_idx} from {clip_info['path']}: got {len(raw)} of {expected_bytes} bytes"
                )
            q = np.frombuffer(raw, np.uint16).astype(np.float32)
    return (
        torch.from_numpy(q[:n].reshape(H, W)).to(device),
        torch.from_numpy(q[n:].reshape(2, H // 2, W // 2)).to(device),
    )


def _load_hfr_clips(manifest: Dict[str, Any]) -> Dict[str, Dict[str, Any]]:
    ms_dir = manifest["paths"]["motion_score_dir"]
    if ms_dir not in sys.path:
        sys.path.insert(0, ms_dir)
    import motion_score as ms

    return {c["name"]: c for c in ms.clips(manifest["paths"]["hfr_dir"])}


class RaceCutoutSource:
    """FrameSource for the 6 HFR 4K race cut-outs (reads frozen_L12 maps/v5, own matcher, NEW camera, frozen_M)."""

    def __init__(
        self,
        spec: Dict[str, Any],
        manifest: Dict[str, Any],
        device: torch.device,
        repair_tag: str = "M",
    ):
        tag_str = str(repair_tag)
        if tag_str not in REPAIR_TAG_THING_PREFIX:
            raise ValueError(
                f"Unknown repair_tag {repair_tag!r}; expected one of {sorted(REPAIR_TAG_THING_PREFIX)}"
            )
        self.spec = spec
        self.manifest = manifest
        self.device = torch.device(device)
        self.repair_tag = tag_str
        self.thing_label_prefix = REPAIR_TAG_THING_PREFIX[tag_str]
        self.clip_name = str(spec["clip"])
        self.start_frame = int(spec["start_frame"])
        self.key = (self.clip_name, self.start_frame)
        self.lo = int(spec["lo"])
        self.hi = int(spec["hi"])
        self.spacing = int(spec["spacing"])
        self.crop = tuple(int(v) for v in spec["crop"])  # (x, y, cw, ch)
        base_id = f"race_{self.clip_name}_{self.start_frame}"
        self.source_id = base_id if self.repair_tag == "M" else f"{base_id}__rep_{self.repair_tag}"
        self.hdr = False
        self._clip = _load_hfr_clips(manifest)[self.clip_name]
        self._fr: "OrderedDict[int, Tuple[torch.Tensor, torch.Tensor, torch.Tensor]]" = OrderedDict()
        self._raw_cache: Dict[Tuple[int, bool], Tuple[torch.Tensor, torch.Tensor]] = {}
        self._trust_cache: Dict[int, Tuple[torch.Tensor, torch.Tensor]] = {}

    def frame(self, i: int) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor]:
        if i in self._fr:
            val = self._fr.pop(i)
            self._fr[i] = val
            return val
        while len(self._fr) >= 5:
            self._fr.popitem(last=False)
        Y, UV = _read_4k_planes(self._clip, self.start_frame + i * self.spacing, self.device)
        val = (Y, UV, ops.half_frame(Y, UV))
        self._fr[i] = val
        return val

    def truth(self, k: int, j: int) -> Tuple[torch.Tensor, torch.Tensor]:
        """Real in-between picture strictly for scoring/judging (NEVER called by any station!)."""
        return _read_4k_planes(self._clip, self.start_frame + k * self.spacing + j, self.device)

    def raw_motion(self, k: int, opt4_unsure_no_vote: bool = False) -> Optional[Tuple[torch.Tensor, torch.Tensor]]:
        if not (self.lo <= k < self.hi):
            return None
        ck = (k, bool(opt4_unsure_no_vote))
        if ck in self._raw_cache:
            return self._raw_cache[ck]

        # Precomputed raw matcher field matching frozen_L12 pair.py:Run(key, 'leanf') with SV='ours'
        if not opt4_unsure_no_vote:
            nv_p = os.path.join(
                self.manifest["paths"]["soft_n_dir"],
                "nv",
                f"f_ours_leanf_{self.clip_name}_{self.start_frame}_{k}.pt",
            )
            if os.path.isfile(nv_p):
                z = torch.load(nv_p, map_location=self.device, weights_only=False)
                out = (z[0].to(self.device).float(), z[1].to(self.device).float())
                self._raw_cache[ck] = out
                return out

        own_dir = self.manifest["paths"]["soft_own_dir"]
        if own_dir not in sys.path:
            sys.path.append(own_dir)
        import own as own_mod

        q = own_mod.own(self.key, k, True, dev="cpu")
        if q is None:
            return None
        f, g = q[0].to(self.device) / 2.0, q[1].to(self.device) / 2.0
        tf = q[2].to(self.device).repeat_interleave(2, 0).repeat_interleave(2, 1)
        tg = q[3].to(self.device).repeat_interleave(2, 0).repeat_interleave(2, 1)
        self._trust_cache[k] = (tf, tg)
        I_h, J_h = self.frame(k)[2], self.frame(k + 1)[2]
        if opt4_unsure_no_vote:
            import ext_modules

            opt4_mod = ext_modules.load_opt4(I_h.shape[-2], I_h.shape[-1], self.device)
            fd_shim = ext_modules._ensure_compat_shims(I_h.shape[-2], I_h.shape[-1], self.device)["field"]
            out = opt4_mod.lean_confirmed_only(I_h, J_h, f, g, tf, tg, fd_shim)
        else:
            out = (ops.field_lean(I_h, J_h, f, g), ops.field_lean(J_h, I_h, g, f))
        self._raw_cache[ck] = out
        return out

    def matcher_trust(self, k: int) -> Optional[Tuple[torch.Tensor, torch.Tensor]]:
        if not (self.lo <= k < self.hi):
            return None
        if k in self._trust_cache:
            return self._trust_cache[k]
        own_dir = self.manifest["paths"]["soft_own_dir"]
        if own_dir not in sys.path:
            sys.path.append(own_dir)
        import own as own_mod

        q = own_mod.own(self.key, k, True, dev="cpu")
        if q is None:
            return None
        tf = q[2].to(self.device).repeat_interleave(2, 0).repeat_interleave(2, 1)
        tg = q[3].to(self.device).repeat_interleave(2, 0).repeat_interleave(2, 1)
        self._trust_cache[k] = (tf, tg)
        return self._trust_cache[k]

    def camera_pair(
        self, k: int, hc: int, wc: int, device: torch.device
    ) -> Optional[Tuple[Optional[torch.Tensor], Optional[torch.Tensor]]]:
        if not (self.lo <= k < self.hi):
            return None
        cam_dir = self.manifest["paths"]["soft_camera_dir"]
        if cam_dir not in sys.path:
            sys.path.append(cam_dir)
        import camera as cam_mod

        y, x = torch.meshgrid(
            torch.arange(hc, device=device) * 8 + 4.0,
            torch.arange(wc, device=device) * 8 + 4.0,
            indexing="ij",
        )
        c_fwd = cam_mod.cam(self.key, k, back=False, dev=device)
        c_bwd = cam_mod.cam(self.key, k, back=True, dev=device)
        f_w = (c_fwd.at(x, y) / 2.0) if (c_fwd is not None and c_fwd.ok) else None
        g_w = (c_bwd.at(x, y) / 2.0) if (c_bwd is not None and c_bwd.ok) else None
        if f_w is None and g_w is None:
            return None
        return f_w, g_w

    def stored_owner_map(self, i: int, opt4_active: bool = False, opt4_scale: float = 1.0) -> Optional[Dict[str, Any]]:
        if opt4_active:
            return None
        p = os.path.join(
            self.manifest["paths"]["soft_owner_maps_dir"],
            "v5",
            f"{self.clip_name}_{self.start_frame}_{i}.pt",
        )
        if os.path.isfile(p):
            return torch.load(p, map_location="cpu", weights_only=False)
        return None

    def stored_repaired_motion(self, k: int) -> Optional[Dict[str, Any]]:
        p = os.path.join(
            self.manifest["paths"]["soft_repair_fld_dir"],
            self.repair_tag,
            f"{self.clip_name}_{self.start_frame}_{k}.pt",
        )
        if os.path.isfile(p):
            return torch.load(p, map_location="cpu", weights_only=False)
        return None

    def stored_thing_labels(self, i: int) -> Optional[torch.Tensor]:
        fld_dir = self.manifest["paths"]["soft_repair_fld_dir"]
        p = os.path.join(
            fld_dir,
            f"{self.thing_label_prefix}_{self.clip_name}_{self.start_frame}_{i}_3.0_0.04_3.0_0.03_24_1.5.pt",
        )
        if os.path.isfile(p):
            return torch.load(p, map_location="cpu", weights_only=False)
        return None

    def _own_files_for_pair(self, p_idx: int) -> List[str]:
        """Resolve exact `soft_own_{A|B}` forward `.f16` and backward `bwd_240x135_*` files read by `own.own()`."""
        own_dir = self.manifest["paths"].get("soft_own_dir", "")
        if not own_dir:
            return []
        own_py = os.path.join(own_dir, "own.py")
        if not os.path.isfile(own_py):
            return []
        own_mod = sys.modules.get("own")
        if own_mod is None or os.path.abspath(getattr(own_mod, "__file__", "")) != os.path.abspath(own_py):
            spec_o = importlib.util.spec_from_file_location("_dj_own_path_lookup", own_py)
            if spec_o is None or spec_o.loader is None:
                raise ImportError(f"Could not create module spec for {own_py}")
            own_mod = importlib.util.module_from_spec(spec_o)
            spec_o.loader.exec_module(own_mod)
        b_map = getattr(own_mod, "B", {})
        o_tmpl = getattr(own_mod, "O", None)
        if tuple(self.key) not in b_map or not o_tmpl:
            return []
        d_tag, b_off, sp_own = b_map[tuple(self.key)]
        n_own = self.key[1] - b_off + int(p_idx) * sp_own
        vec_dir = o_tmpl % d_tag
        f_matches = sorted(glob.glob(os.path.join(vec_dir, f"{self.clip_name}_{n_own}_film_4k_seed-live_240x135.f16")))
        g_matches = sorted(glob.glob(os.path.join(vec_dir, f"{self.clip_name}_{n_own}_bwd_240x135_*")))
        out_paths: List[str] = []
        if f_matches:
            out_paths.append(f_matches[0])
        if g_matches:
            out_paths.append(g_matches[0])
        return out_paths

    def input_files_for_stage(
        self,
        stage: int,
        frame_indices: Tuple[int, ...],
        pair_indices: Tuple[int, ...],
        switches: Dict[str, Any],
    ) -> Dict[str, Any]:
        """Return exact file paths and video frame descriptors read up to `stage` for cache hashing."""
        if stage <= 1:
            return {"source_id": self.source_id, "lo": self.lo, "hi": self.hi}
        files: List[str] = []
        opt4_active = bool(switches.get("opt4_unsure_no_vote", False))
        motion_source = str(switches.get("motion_source", "raw"))
        for p_idx in pair_indices:
            if not (self.lo <= p_idx < self.hi):
                continue
            # Always include soft_own_{A|B} forward .f16 & backward bwd_240x135_* files read by matcher_trust() & raw_motion()
            files.extend(self._own_files_for_pair(p_idx))
            cam_dir = os.path.join(self.manifest["paths"]["soft_camera_dir"], "out")
            cam_found = 0
            for tag_c in ("fwd", "inv"):
                cp = os.path.join(cam_dir, f"{self.clip_name}_{self.start_frame}_{p_idx}_{tag_c}.npz")
                if os.path.isfile(cp):
                    files.append(cp)
                    cam_found += 1
            if (not opt4_active) or (cam_found < 2):
                nv_p = os.path.join(
                    self.manifest["paths"]["soft_n_dir"],
                    "nv",
                    f"f_ours_leanf_{self.clip_name}_{self.start_frame}_{p_idx}.pt",
                )
                if os.path.isfile(nv_p):
                    files.append(nv_p)
            if motion_source == "repaired":
                mp = os.path.join(
                    self.manifest["paths"]["soft_repair_fld_dir"],
                    self.repair_tag,
                    f"{self.clip_name}_{self.start_frame}_{p_idx}.pt",
                )
                if os.path.isfile(mp):
                    files.append(mp)
        if motion_source == "repaired":
            fld_dir = self.manifest["paths"]["soft_repair_fld_dir"]
            for fi in frame_indices:
                tp = os.path.join(
                    fld_dir,
                    f"{self.thing_label_prefix}_{self.clip_name}_{self.start_frame}_{fi}_3.0_0.04_3.0_0.03_24_1.5.pt",
                )
                if os.path.isfile(tp):
                    files.append(tp)
        if stage >= 3 and not opt4_active:
            for fi in frame_indices:
                omp = os.path.join(
                    self.manifest["paths"]["soft_owner_maps_dir"],
                    "v5",
                    f"{self.clip_name}_{self.start_frame}_{fi}.pt",
                )
                if os.path.isfile(omp):
                    files.append(omp)
        n_px = 3840 * 2160
        frame_slices = []
        for fi in frame_indices:
            if self.lo <= fi <= self.hi:
                f_abs = self.start_frame + fi * self.spacing
                if self._clip["y4m"]:
                    off = int(self._clip["header"]) + f_abs * (n_px * 3 // 2 + 6) + 6
                    nbytes = n_px * 3 // 2
                else:
                    off = f_abs * n_px * 3
                    nbytes = n_px * 3
                frame_slices.append((f_abs, off, nbytes))
        return {
            "source_id": self.source_id,
            "files": sorted(set(files)),
            "video": {"path": self._clip["path"], "slices": frame_slices},
        }

    def clear_buffers(self) -> None:
        self._fr.clear()
        self._raw_cache.clear()
        self._trust_cache.clear()


class FilmPlaceSource:
    """FrameSource for the 14 real film places (O.. and B..) using own_film start vectors."""

    def __init__(self, spec: Dict[str, Any], manifest: Dict[str, Any], device: torch.device):
        self.spec = spec
        self.manifest = manifest
        self.device = torch.device(device)
        self.name = str(spec["name"])
        self.mode = int(spec["mode"])
        self.source_id = f"place_{self.name}_m{self.mode}"
        self._fr: "OrderedDict[int, Tuple[torch.Tensor, torch.Tensor, torch.Tensor]]" = OrderedDict()
        self._raw_cache: Dict[Tuple[int, bool], Tuple[torch.Tensor, torch.Tensor]] = {}
        self._trust_cache: Dict[int, Tuple[torch.Tensor, torch.Tensor]] = {}

        faces_dir = manifest["paths"]["owner_faces_dir"]
        with open(os.path.join(faces_dir, "list.txt"), encoding="utf-8") as fh:
            o_list = {
                l.split("\t")[0]: l.rstrip("\n").split("\t")
                for l in fh
                if l.startswith("O")
            }
        with open(manifest["paths"]["stock_places_json"], encoding="utf-8") as fh:
            b_places = json.load(fh)
        if self.name in o_list:
            self.w, self.h = map(int, o_list[self.name][3].split("x"))
            self.bits = 10
            self.file_path = os.path.join(faces_dir, f"{self.name}.yuv")
            self.hdr = "HDR" in o_list[self.name][1]
            if self.w > 3000:
                self.ix = [0, 1, 6, 11, 16, 17] if self.mode == 5 else [4, 6, 8, 10, 12, 14]
            else:
                self.ix = list(range(0, 11, self.mode))
        else:
            q = b_places[self.name]
            self.w, self.h, self.bits, self.file_path, self.hdr = q["w"], q["h"], q["bits"], q["file"], q["hdr"]
            self.ix = list(range(0, q["n"], self.mode))

        of_dir = manifest["paths"]["own_film_dir"]
        if of_dir not in sys.path:
            sys.path.append(of_dir)
        import own_film as of_mod

        self._of = of_mod
        raw_hi = len(self.ix) - 1
        ok = [z for z in range(raw_hi) if of_mod.own(self.name, self.mode, z) is not None]
        self.lo = min(ok) if ok else 0
        self.hi = (max(ok) + 1) if ok else raw_hi
        self.crop = None

    def _stored(self, stored_idx: int) -> Tuple[torch.Tensor, torch.Tensor]:
        n = self.w * self.h * 3 // 2
        dt = np.uint16 if self.bits > 8 else np.uint8
        raw = np.fromfile(self.file_path, dt, n, offset=stored_idx * n * (2 if self.bits > 8 else 1))
        if raw.size != n:
            raise EOFError(
                f"Short read on stored frame {stored_idx} from {self.file_path}: got {raw.size} of {n} samples"
            )
        q = raw.astype(np.float32) * (4.0 if self.bits == 8 else 1.0)
        Y = torch.from_numpy(q[: self.w * self.h].reshape(self.h, self.w)).to(self.device)[None]
        U = torch.from_numpy(q[self.w * self.h :].reshape(2, self.h // 2, self.w // 2)).to(self.device)
        if self.w <= 2048:
            Y, U = [
                Fn.interpolate(z[None], scale_factor=2, mode="bicubic", align_corners=False)[0] for z in (Y, U)
            ]

        def _fit(z: torch.Tensor, H_: int, W_: int, v: float) -> torch.Tensor:
            h, w = z.shape[-2:]
            if w > W_:
                z = z[..., (w - W_) // 2 : (w - W_) // 2 + W_]
                w = W_
            if h > H_:
                z = z[..., (h - H_) // 2 : (h - H_) // 2 + H_, :]
                h = H_
            l, t_ = (W_ - w) // 2, (H_ - h) // 2
            return Fn.pad(z, (l, W_ - w - l, t_, H_ - h - t_), value=v)

        return _fit(Y, 2160, 3840, 64.0)[0], _fit(U, 1080, 1920, 512.0)

    def frame(self, i: int) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor]:
        if i in self._fr:
            val = self._fr.pop(i)
            self._fr[i] = val
            return val
        while len(self._fr) >= 5:
            self._fr.popitem(last=False)
        Y, U = self._stored(self.ix[i])
        val = (Y, U, ops.half_frame(Y, U))
        self._fr[i] = val
        return val

    def truth(self, k: int, j: int) -> Optional[Tuple[torch.Tensor, torch.Tensor]]:
        """Real in-between picture if mode > 1 (strictly for scoring/judging!)."""
        if self.mode <= 1:
            return None
        return self._stored(self.ix[k] + int(j))

    def raw_motion(self, k: int, opt4_unsure_no_vote: bool = False) -> Optional[Tuple[torch.Tensor, torch.Tensor]]:
        if not (self.lo <= k < self.hi):
            return None
        ck = (k, bool(opt4_unsure_no_vote))
        if ck in self._raw_cache:
            return self._raw_cache[ck]
        q = self._of.own(self.name, self.mode, k, True, dev="cpu")
        if q is None:
            return None
        f, g = q[0].to(self.device) / 2.0, q[1].to(self.device) / 2.0
        tf = q[2].to(self.device).repeat_interleave(2, 0).repeat_interleave(2, 1)
        tg = q[3].to(self.device).repeat_interleave(2, 0).repeat_interleave(2, 1)
        self._trust_cache[k] = (tf, tg)
        I_h, J_h = self.frame(k)[2], self.frame(k + 1)[2]
        if opt4_unsure_no_vote:
            import ext_modules

            opt4_mod = ext_modules.load_opt4(I_h.shape[-2], I_h.shape[-1], self.device)
            fd_shim = ext_modules._ensure_compat_shims(I_h.shape[-2], I_h.shape[-1], self.device)["field"]
            a_, b_ = opt4_mod.lean_confirmed_only(I_h, J_h, f, g, tf, tg, fd_shim)
        else:
            a_, b_ = ops.field_lean(I_h, J_h, f, g), ops.field_lean(J_h, I_h, g, f)
            a_[2] = torch.where(tf < 0.5, 99.0, a_[2])
            b_[2] = torch.where(tg < 0.5, 99.0, b_[2])
        self._raw_cache[ck] = (a_, b_)
        return self._raw_cache[ck]

    def matcher_trust(self, k: int) -> Optional[Tuple[torch.Tensor, torch.Tensor]]:
        if not (self.lo <= k < self.hi):
            return None
        if k in self._trust_cache:
            return self._trust_cache[k]
        q = self._of.own(self.name, self.mode, k, True, dev="cpu")
        if q is None:
            return None
        tf = q[2].to(self.device).repeat_interleave(2, 0).repeat_interleave(2, 1)
        tg = q[3].to(self.device).repeat_interleave(2, 0).repeat_interleave(2, 1)
        self._trust_cache[k] = (tf, tg)
        return self._trust_cache[k]

    def camera_pair(self, k: int, hc: int, wc: int, device: torch.device):
        return None  # Uses stand-in wall.Pair fit matching frozen_L12 place.py

    def stored_owner_map(self, i: int, opt4_active: bool = False, opt4_scale: float = 1.0) -> Optional[Dict[str, Any]]:
        tag = "pl" if not opt4_active else (
            "pl_opt4" if abs(opt4_scale - 1.0) < 1e-6 else ("pl_opt4_s" + f"{opt4_scale:g}".replace(".", "p"))
        )
        for base_dir in (
            self.manifest["paths"]["local_maps_dir"],
            self.manifest["paths"]["soft_owner_maps_dir"],
        ):
            p = os.path.join(base_dir, tag, f"{self.name}_{self.mode}_{i}.pt")
            if os.path.isfile(p):
                return torch.load(p, map_location="cpu", weights_only=False)
        return None

    def stored_repaired_motion(self, k: int):
        return None

    def stored_thing_labels(self, i: int):
        return None

    def input_files_for_stage(
        self,
        stage: int,
        frame_indices: Tuple[int, ...],
        pair_indices: Tuple[int, ...],
        switches: Dict[str, Any],
    ) -> Dict[str, Any]:
        """Return exact file paths and video frame descriptors read up to `stage` for cache hashing."""
        if stage <= 1:
            return {"source_id": self.source_id, "lo": self.lo, "hi": self.hi}
        files: List[str] = []
        of_dir = self.manifest["paths"]["own_film_dir"]
        for p_idx in pair_indices:
            if not (self.lo <= p_idx < self.hi):
                continue
            fp = os.path.join(of_dir, "fields", f"{self.name}_{self.mode}_{p_idx}.npz")
            if os.path.isfile(fp):
                files.append(fp)
        if stage >= 3:
            opt4_active = bool(switches.get("opt4_unsure_no_vote", False))
            opt4_scale = float(switches.get("opt4_scale", 1.0))
            tag = "pl" if not opt4_active else (
                "pl_opt4" if abs(opt4_scale - 1.0) < 1e-6 else ("pl_opt4_s" + f"{opt4_scale:g}".replace(".", "p"))
            )
            for fi in frame_indices:
                for base_dir in (
                    self.manifest["paths"]["local_maps_dir"],
                    self.manifest["paths"]["soft_owner_maps_dir"],
                ):
                    omp = os.path.join(base_dir, tag, f"{self.name}_{self.mode}_{fi}.pt")
                    if os.path.isfile(omp):
                        files.append(omp)
                        break
        n_samp = self.w * self.h * 3 // 2
        b_per = 2 if self.bits > 8 else 1
        frame_slices = []
        for fi in frame_indices:
            if self.lo <= fi <= self.hi and 0 <= fi < len(self.ix):
                stored_i = int(self.ix[fi])
                frame_slices.append((stored_i, stored_i * n_samp * b_per, n_samp * b_per))
        return {
            "source_id": self.source_id,
            "files": sorted(set(files)),
            "video": {"path": self.file_path, "slices": frame_slices},
        }

    def clear_buffers(self) -> None:
        self._fr.clear()
        self._raw_cache.clear()
        self._trust_cache.clear()


class MadeFigureSource:
    """FrameSource for the 5 made figures (plain, same, bend, flap, fence) matching soft\\owner\\figs.py."""

    def __init__(self, kind: str, manifest: Dict[str, Any], device: torch.device):
        self.kind = str(kind)
        self.manifest = manifest
        self.device = torch.device(device)
        self.lo = 0
        self.hi = 3
        self.source_id = f"fig_{self.kind}"
        self.hdr = False
        self.crop = None

        clips = _load_hfr_clips(manifest)
        # Keep all synthetic 4K buffers strictly on CPU to avoid pinning ~1 GB VRAM on 4 GB GPUs;
        # move ONLY the active frame / raw pair to `self.device` on demand in frame()/raw_motion().
        cpu_dev = torch.device("cpu")
        bgY, bgU = _read_4k_planes(clips["Jockey"], 247, cpu_dev)
        fgY0, fgU0 = _read_4k_planes(clips["ReadySetGo"], 362, cpu_dev)
        fgY, fgU = fgY0.flip(0), fgU0.flip(1)
        H4, W4 = 2160, 3840
        ys, xs = torch.meshgrid(
            torch.arange(H4, device=cpu_dev) + 0.5,
            torch.arange(W4, device=cpu_dev) + 0.5,
            indexing="ij",
        )
        gen = torch.Generator(device=cpu_dev).manual_seed(3)
        grain = torch.randn(H4, W4, device=cpu_dev, generator=gen) * 4.0
        if self.kind in ("plain", "same"):
            v = bgY[900:1300, 300:900].mean() if self.kind == "same" else 640.0
            fgY = v + grain
            fgU = (
                torch.full_like(fgU, 512.0)
                if self.kind == "plain"
                else bgU[:, 450:650, 150:450].mean((1, 2), keepdim=True).expand_as(bgU).clone()
            )

        m = np.zeros((H4, W4), np.uint8)
        cv2.ellipse(m, (1200, 900), (260, 420), 0, 0, 360, 1, -1)
        cv2.circle(m, (1200, 400), 150, 1, -1)
        cv2.line(m, (1400, 760), (1800, 620), 1, 60)
        cv2.line(m, (1790, 620), (1790, 1000), 1, 40)
        cv2.line(m, (1790, 1000), (1400, 1010), 1, 34)
        M0 = torch.from_numpy(m).float()
        fl = np.zeros((H4, W4), np.uint8)
        cv2.rectangle(fl, (1080, 700), (1330, 1000), 1, -1)
        FL = torch.from_numpy(fl).float()
        bars = np.zeros((H4, W4), np.uint8)
        for x_b in range(700, 2300, 130):
            bars[250:1500, x_b : x_b + 26] = 1
        BA = torch.from_numpy(bars).float()

        self._Df, self._Db = (60, -10), (-20, 10)
        self._B = (
            torch.stack([3 * torch.sin(ys / 90), 2 * torch.cos(xs / 70)])
            if self.kind == "bend"
            else torch.zeros(2, H4, W4, device=cpu_dev)
        )
        self._xs, self._ys = xs, ys
        self._H4, self._W4 = H4, W4
        self._layers = [
            (torch.ones(H4, W4, device=cpu_dev), bgY, bgU, self._Db, 0),
            (M0, fgY, fgU, self._Df, 1),
        ]
        if self.kind == "flap":
            self._layers.append((FL, fgY.roll(300, 0), fgU.roll(150, 1), (self._Df[0] + 12, self._Df[1] + 4), 2))
        if self.kind == "fence":
            self._layers.append((BA, fgY.roll(500, 1), fgU.roll(250, 2), self._Db, 3))

        self._comp_fr = [self.comp(float(i - 1)) for i in range(4)]
        self._frames = [(z[0], z[1], ops.half_frame(z[0], z[1])) for z in self._comp_fr]
        self._raws = [(self._cell_field(i, 1.0), self._cell_field(i + 1, -1.0)) for i in range(3)]
        # Release label planes from _comp_fr now that cell fields are precomputed on CPU
        self._comp_fr = []

    def _samp(self, Z: torch.Tensor, x: torch.Tensor, y: torch.Tensor, mode: str = "bilinear") -> torch.Tensor:
        Z = Z if Z.dim() == 3 else Z[None]
        return Fn.grid_sample(
            Z[None],
            torch.stack([x * 2 / self._W4 - 1, y * 2 / self._H4 - 1], -1)[None],
            mode=mode,
            padding_mode="reflection",
            align_corners=False,
        )[0]

    def comp(self, t: float) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor]:
        O = None
        for m, Y, U, D, n in self._layers:
            ox = t * D[0] + (t * self._B[0] if n == 1 else 0)
            oy = t * D[1] + (t * self._B[1] if n == 1 else 0)
            x, y = self._xs - ox, self._ys - oy
            whole = n != 1 or self.kind != "bend"
            md = "nearest" if whole else "bicubic"
            a = (self._samp(m, x, y, "nearest" if whole else "bilinear")[0] > 0.5).float()
            y4 = self._samp(Y, x, y, md)[0]
            u = Fn.avg_pool2d(self._samp(U, x, y)[None], 2)[0]
            ah = Fn.avg_pool2d(a[None, None], 2)[0, 0]
            if O is None:
                O = (y4, u, torch.zeros_like(a))
            else:
                O = (torch.where(a > 0, y4, O[0]), u * ah + O[1] * (1 - ah), torch.where(a > 0, float(n), O[2]))
        assert O is not None
        return O

    def _cell_field(self, i: int, sg: float) -> torch.Tensor:
        e = torch.zeros(3, 270, 480)
        l = self._comp_fr[i][2]
        c = torch.stack([Fn.avg_pool2d((l == n).float()[None, None], 8)[0, 0] for n in range(4)]).argmax(0)
        for n, D in enumerate((self._Db, self._Df, (self._Df[0] + 12, self._Df[1] + 4), self._Db)):
            for a in (0, 1):
                b_ = Fn.avg_pool2d(self._B[a][None, None], 8)[0, 0] if n == 1 else 0.0
                e[a] = torch.where(c == n, sg * 0.5 * (D[a] + b_), e[a])
        return e

    def frame(self, i: int) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor]:
        Y, UV, Ih = self._frames[i]
        return Y.to(self.device), UV.to(self.device), Ih.to(self.device)

    def truth(self, k: int, s: float) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor]:
        return self.comp(float(s))

    def raw_motion(self, k: int, opt4_unsure_no_vote: bool = False):
        if 0 <= k < 3:
            F, G = self._raws[k]
            return F.to(self.device), G.to(self.device)
        return None

    def matcher_trust(self, k: int):
        return None

    def camera_pair(self, k: int, hc: int, wc: int, device: torch.device):
        return None

    def stored_owner_map(self, i: int, opt4_active: bool = False, opt4_scale: float = 1.0):
        return None

    def stored_repaired_motion(self, k: int):
        return None

    def stored_thing_labels(self, i: int):
        return None

    def clear_buffers(self) -> None:
        pass


class SyntheticSource:
    """Pure-CPU/GPU synthetic FrameSource for fast unit tests & parity proofs on small tensors."""

    def __init__(
        self,
        frames_yu: List[Tuple[torch.Tensor, torch.Tensor]],
        raw_pairs: Optional[Dict[int, Tuple[torch.Tensor, torch.Tensor]]] = None,
        trust_pairs: Optional[Dict[int, Tuple[torch.Tensor, torch.Tensor]]] = None,
        camera_pairs: Optional[Dict[int, Tuple[Optional[torch.Tensor], Optional[torch.Tensor]]]] = None,
        source_id: str = "synthetic",
        lo: int = 0,
    ):
        self.lo = int(lo)
        self.hi = int(lo + len(frames_yu) - 1)
        self.source_id = str(source_id)
        self.hdr = False
        self.crop = None
        self._frames: Dict[int, Tuple[torch.Tensor, torch.Tensor, torch.Tensor]] = {}
        for idx, (Y, UV) in enumerate(frames_yu, start=self.lo):
            self._frames[idx] = (Y, UV, ops.half_frame(Y, UV))
        self._raw = dict(raw_pairs or {})
        self._trust = dict(trust_pairs or {})
        self._cam = dict(camera_pairs or {})

    def frame(self, i: int) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor]:
        return self._frames[i]

    def raw_motion(self, k: int, opt4_unsure_no_vote: bool = False):
        if k not in self._raw:
            return None
        F, G = self._raw[k]
        if opt4_unsure_no_vote and k in self._trust:
            tf, tg = self._trust[k]
            F = F.clone()
            G = G.clone()
            F[2] = torch.where(tf < 0.5, torch.full_like(F[2], 99.0), F[2])
            G[2] = torch.where(tg < 0.5, torch.full_like(G[2], 99.0), G[2])
        return F, G

    def matcher_trust(self, k: int):
        return self._trust.get(k)

    def camera_pair(self, k: int, hc: int, wc: int, device: torch.device):
        return self._cam.get(k)

    def stored_owner_map(self, i: int, opt4_active: bool = False, opt4_scale: float = 1.0):
        return None

    def stored_repaired_motion(self, k: int):
        return None

    def stored_thing_labels(self, i: int):
        return None


def resolve_test_cases(mode: str, manifest: Optional[Dict[str, Any]] = None) -> List[Dict[str, Any]]:
    """Expand 'quick' (8 representative pictures) or 'full' (races + 14 places + 5 figures) into run specs."""
    m = manifest or load_manifest()
    full = m["full"]
    races_by_id = {r["id"]: r for r in full["races"]}
    places_by_id = {p["id"]: p for p in full["film_places"]}
    figs_by_id = {f["id"]: f for f in full["made_figures"]}

    cases: List[Dict[str, Any]] = []
    if mode == "quick":
        for item in m["quick"]["cases"]:
            grp = item["group"]
            cid = item["id"]
            if grp == "races":
                r = races_by_id[cid]
                k = int(item["pair_k"])
                j = int(item["j"])
                cases.append(
                    {
                        "group": "races",
                        "case_id": f"{cid}_k{k}_j{j}",
                        "spec": r,
                        "pair_k": k,
                        "j": j,
                        "s": j / float(r["spacing"]),
                        "film_hz": float(r["film_hz"]),
                        "note": item.get("note", ""),
                    }
                )
            elif grp == "film_places":
                p = places_by_id[cid]
                cases.append(
                    {
                        "group": "film_places",
                        "case_id": f"{cid}_m{p['mode']}_k{p['k']}_j{p['j']}",
                        "spec": p,
                        "pair_k": int(p["k"]),
                        "j": int(p["j"]),
                        "s": int(p["j"]) / float(p["step"]),
                        "film_hz": 24000.0 / 1001.0,
                        "note": item.get("note", ""),
                    }
                )
            elif grp == "made_figures":
                f = figs_by_id[cid]
                cases.append(
                    {
                        "group": "made_figures",
                        "case_id": f"fig_{cid}_s{f['s']}",
                        "spec": f,
                        "pair_k": 1,
                        "j": None,
                        "s": float(f["s"]),
                        "film_hz": 24000.0 / 1001.0,
                        "note": item.get("note", ""),
                    }
                )
        return cases

    if mode == "full":
        for r in full["races"]:
            for k in r["pairs"]:
                for j in r["shifts_j"]:
                    cases.append(
                        {
                            "group": "races",
                            "case_id": f"{r['id']}_k{k}_j{j}",
                            "spec": r,
                            "pair_k": int(k),
                            "j": int(j),
                            "s": int(j) / float(r["spacing"]),
                            "film_hz": float(r["film_hz"]),
                        }
                    )
        for p in full["film_places"]:
            cases.append(
                {
                    "group": "film_places",
                    "case_id": f"{p['id']}_m{p['mode']}_k{p['k']}_j{p['j']}",
                    "spec": p,
                    "pair_k": int(p["k"]),
                    "j": int(p["j"]),
                    "s": int(p["j"]) / float(p["step"]),
                    "film_hz": 24000.0 / 1001.0,
                }
            )
        for f in full["made_figures"]:
            cases.append(
                {
                    "group": "made_figures",
                    "case_id": f"fig_{f['id']}_s{f['s']}",
                    "spec": f,
                    "pair_k": 1,
                    "j": None,
                    "s": float(f["s"]),
                    "film_hz": 24000.0 / 1001.0,
                }
            )
        return cases

    raise ValueError(f"Unknown mode {mode!r}; expected 'quick' or 'full'")
