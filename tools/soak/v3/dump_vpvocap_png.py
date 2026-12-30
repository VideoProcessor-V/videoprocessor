#!/usr/bin/env python3
"""
Standalone stdlib-only helper to export frames from any VPVOCAP1 capture file
as standard 8-bit RGB or RGBA PNG images (using only stdlib zlib + struct).

Supports:
  - Explicit frame indices (--frames 0,5,10)
  - Automatic first / middle / last selection (--auto)
  - Report-driven selection of flagged/failed slots (--from-report <report.json>)
  - Optional nearest-neighbor zoom crop (--crop x,y,w,h --zoom N) for inspecting
    dithering, banding, and tearing
  - Built-in self-test (--self-test)
"""

from __future__ import annotations

import argparse
import array
import json
import os
import struct
import sys
import tempfile
import zlib
from typing import List, Optional, Sequence, Set, Tuple

_THIS_DIR = os.path.dirname(os.path.abspath(__file__))
if _THIS_DIR not in sys.path:
    sys.path.insert(0, _THIS_DIR)

import soak_v3_stamp_live as _stamp_live
import test_exe_lifecycle as _lifecycle


def _png_chunk(chunk_type: bytes, data: bytes) -> bytes:
    body = chunk_type + data
    crc = zlib.crc32(body) & 0xFFFFFFFF
    return struct.pack(">I", len(data)) + body + struct.pack(">I", crc)


def encode_png(width: int, height: int, pixels: bytes, rgba: bool = False) -> bytes:
    """Encode packed 8-bit RGB (3 B/px) or RGBA (4 B/px) pixels into a valid PNG byte stream."""
    if width <= 0 or height <= 0:
        raise ValueError(f"Invalid PNG dimensions: {width}x{height}")
    channels = 4 if rgba else 3
    stride = width * channels
    expected = stride * height
    if len(pixels) != expected:
        raise ValueError(f"Expected {expected} pixel bytes, got {len(pixels)}")

    raw_rows = bytearray((stride + 1) * height)
    dst = 0
    src = 0
    for _ in range(height):
        raw_rows[dst] = 0  # filter type 0 (None)
        dst += 1
        raw_rows[dst : dst + stride] = pixels[src : src + stride]
        dst += stride
        src += stride

    color_type = 6 if rgba else 2  # 6=RGBA, 2=RGB
    ihdr = struct.pack(">IIBBBBB", width, height, 8, color_type, 0, 0, 0)
    idat = zlib.compress(bytes(raw_rows), level=6)
    return (
        b"\x89PNG\r\n\x1a\n"
        + _png_chunk(b"IHDR", ihdr)
        + _png_chunk(b"IDAT", idat)
        + _png_chunk(b"IEND", b"")
    )


def luma_frame_to_rgb_bytes(
    frame: _stamp_live.CapturedOutputFrame,
    crop: Optional[Tuple[int, int, int, int]] = None,
    zoom: int = 1,
    rgba: bool = False,
) -> Tuple[int, int, bytes]:
    """Convert a VPVOCAP1 luma frame (8-bit or 10-bit) into packed 8-bit RGB/RGBA with optional crop & zoom."""
    if frame.width <= 0 or frame.height <= 0:
        raise ValueError(f"Invalid frame dimensions: {frame.width}x{frame.height}")
    if zoom < 1:
        raise ValueError(f"zoom must be >= 1, got {zoom}")
    if crop is not None:
        cx, cy, cw, ch = crop
        if cw <= 0 or ch <= 0:
            raise ValueError(f"Invalid crop dimensions: {crop}")
        if cx < 0 or cy < 0 or (cx + cw) > frame.width or (cy + ch) > frame.height:
            raise ValueError(
                f"Crop {crop} is out of bounds for frame {frame.width}x{frame.height}"
            )
        x0, y0, x1, y1 = cx, cy, cx + cw, cy + ch
    else:
        x0, y0, x1, y1 = 0, 0, frame.width, frame.height

    src_w = x1 - x0
    src_h = y1 - y0
    out_w = src_w * zoom
    out_h = src_h * zoom
    channels = 4 if rgba else 3
    shift = max(0, int(frame.luma_bits) - 8)
    luma = frame.luma
    fw = frame.width

    row_buf = bytearray(out_w * channels)
    out = bytearray(out_w * out_h * channels)
    dst_pos = 0
    for sy in range(y0, y1):
        base = sy * fw
        rx = 0
        for sx in range(x0, x1):
            raw_val = int(luma[base + sx])
            v = raw_val >> shift if shift > 0 else raw_val
            if v < 0:
                v = 0
            elif v > 255:
                v = 255
            px = bytes((v, v, v, 255)) if rgba else bytes((v, v, v))
            for _ in range(zoom):
                row_buf[rx : rx + channels] = px
                rx += channels
        for _ in range(zoom):
            out[dst_pos : dst_pos + len(row_buf)] = row_buf
            dst_pos += len(row_buf)
    return out_w, out_h, bytes(out)


def parse_crop(spec: str) -> Tuple[int, int, int, int]:
    parts = [p.strip() for p in spec.split(",")]
    if len(parts) != 4:
        raise ValueError(f"Expected --crop x,y,w,h, got {spec!r}")
    x, y, w, h = (int(p) for p in parts)
    if w <= 0 or h <= 0:
        raise ValueError(f"Crop width and height must be > 0, got {spec!r}")
    return x, y, w, h


def parse_frame_indices(spec: str) -> List[int]:
    out: List[int] = []
    for part in spec.split(","):
        tok = part.strip()
        if not tok:
            continue
        if "-" in tok:
            lo_s, hi_s = tok.split("-", 1)
            lo, hi = int(lo_s.strip()), int(hi_s.strip())
            if hi < lo:
                raise ValueError(f"Invalid frame range {tok!r}")
            out.extend(range(lo, hi + 1))
        else:
            out.append(int(tok))
    return out


def collect_flagged_slots_from_report(report_path: str, leg_name: str = "") -> List[int]:
    """Extract flagged/failed slot indices from a Stage 1b lifecycle report JSON."""
    with open(report_path, "r", encoding="utf-8") as f:
        report = json.load(f)
    slots: Set[int] = set()
    for sc in report.get("scenarios", []):
        legs = sc.get("details", {}).get("legs", [])
        for leg in legs:
            if leg_name and leg.get("leg") != leg_name:
                continue
            sc_check = leg.get("stamp_check", {})
            for fl in sc_check.get("faults_all", sc_check.get("faults", [])):
                s = fl.get("slot")
                if isinstance(s, int) and s >= 0:
                    slots.add(s)
    return sorted(slots)


def select_indices(
    total_frames: int,
    explicit: Sequence[int] = (),
    auto_fml: bool = False,
    flagged: Sequence[int] = (),
) -> List[int]:
    if total_frames <= 0:
        return []
    chosen: Set[int] = set()
    if auto_fml or (not explicit and not flagged):
        chosen.add(0)
        chosen.add(total_frames // 2)
        chosen.add(total_frames - 1)
    for i in explicit:
        if 0 <= i < total_frames:
            chosen.add(i)
    for i in flagged:
        if 0 <= i < total_frames:
            chosen.add(i)
    return sorted(chosen)


def find_out_of_range_indices(total_frames: int, explicit: Sequence[int]) -> List[int]:
    return sorted({i for i in explicit if i < 0 or i >= total_frames})


def export_vpvocap_frames(
    vpvocap_path: str,
    out_dir: str,
    indices: Sequence[int],
    crop: Optional[Tuple[int, int, int, int]] = None,
    zoom: int = 1,
    rgba: bool = False,
    prefix: str = "frame",
    frames: Optional[Sequence[_stamp_live.CapturedOutputFrame]] = None,
) -> List[str]:
    # M31: Reuse read_vpvocap1_sessions so multi-gen `.gen<N>` captures are exported seamlessly.
    if frames is None:
        _qpc_freq, frames, _sessions = _lifecycle.read_vpvocap1_sessions(vpvocap_path)
    out_of_range = find_out_of_range_indices(len(frames), indices)
    if out_of_range:
        raise IndexError(
            f"Requested frame index out of range for {len(frames)} frame(s): {out_of_range}"
        )
    os.makedirs(out_dir, exist_ok=True)
    written: List[str] = []
    suffix = f"_crop{crop[0]}_{crop[1]}_{crop[2]}x{crop[3]}_z{zoom}" if crop else (f"_z{zoom}" if zoom > 1 else "")
    for idx in indices:
        fr = frames[idx]
        w, h, pixels = luma_frame_to_rgb_bytes(fr, crop=crop, zoom=zoom, rgba=rgba)
        png_bytes = encode_png(w, h, pixels, rgba=rgba)
        out_path = os.path.join(out_dir, f"{prefix}_{idx:04d}_seq{fr.source_sequence}{suffix}.png")
        with open(out_path, "wb") as f:
            f.write(png_bytes)
        written.append(out_path)
    return written


def _verify_png_chunks(data: bytes) -> Tuple[int, int, int]:
    """Minimal PNG structural validator for self-test; returns (width, height, color_type)."""
    assert data[:8] == b"\x89PNG\r\n\x1a\n", "bad PNG signature"
    pos = 8
    chunks: List[bytes] = []
    w = h = ct = 0
    while pos < len(data):
        length = struct.unpack_from(">I", data, pos)[0]
        ctype = data[pos + 4 : pos + 8]
        payload = data[pos + 8 : pos + 8 + length]
        crc_got = struct.unpack_from(">I", data, pos + 8 + length)[0]
        crc_exp = zlib.crc32(ctype + payload) & 0xFFFFFFFF
        assert crc_got == crc_exp, f"CRC mismatch on chunk {ctype!r}"
        chunks.append(ctype)
        if ctype == b"IHDR":
            w, h, depth, ct, _comp, _filt, _inter = struct.unpack(">IIBBBBB", payload)
            assert depth == 8
        elif ctype == b"IDAT":
            raw = zlib.decompress(payload)
            ch = 4 if ct == 6 else 3
            assert len(raw) == (w * ch + 1) * h
        pos += 12 + length
    assert chunks[0] == b"IHDR" and b"IDAT" in chunks and chunks[-1] == b"IEND"
    return w, h, ct


def _self_test() -> int:
    with tempfile.TemporaryDirectory() as td:
        cap_path = os.path.join(td, "sample.vpvocap1")
        out_dir = os.path.join(td, "pngs")
        w, h = 16, 8
        with open(cap_path, "wb") as f:
            f.write(_stamp_live.VPVOCAP_FILE_HEADER_STRUCT.pack(_stamp_live.VPVOCAP_MAGIC, 1, 24, 10_000_000))
            for i in range(5):
                luma = array.array("H", ((x * 64 + i * 16) & 0x3FF for y in range(h) for x in range(w)))
                fh = _stamp_live.VPVOCAP_FRAME_HEADER_STRUCT.pack(
                    1_000_000 + i * 33333, 1, i + 1, 0, w, h, 0.0, 0.0, float(w), float(h), w, h, 10, w * h * 2, 0
                )
                f.write(fh)
                f.write(luma.tobytes())

        # Report-driven flagged slot extraction.
        report_path = os.path.join(td, "report.json")
        with open(report_path, "w", encoding="utf-8") as f:
            json.dump(
                {
                    "scenarios": [
                        {
                            "details": {
                                "legs": [
                                    {"leg": "clean_stamped_live", "stamp_check": {"faults_all": [{"slot": 3}]}}
                                ]
                            }
                        }
                    ]
                },
                f,
            )
        flagged = collect_flagged_slots_from_report(report_path, "clean_stamped_live")
        assert flagged == [3], f"unexpected flagged slots: {flagged}"

        chosen = select_indices(5, auto_fml=True, flagged=flagged)
        assert chosen == [0, 2, 3, 4], f"unexpected chosen indices: {chosen}"

        paths_rgb = export_vpvocap_frames(cap_path, out_dir, chosen, rgba=False)
        assert len(paths_rgb) == 4
        for p in paths_rgb:
            with open(p, "rb") as f:
                pw, ph, ct = _verify_png_chunks(f.read())
            assert (pw, ph, ct) == (16, 8, 2)

        # Crop + nearest-neighbor zoom (4x2 cropped, zoomed 3x -> 12x6 RGBA).
        paths_zoom = export_vpvocap_frames(
            cap_path, out_dir, [1], crop=(2, 1, 4, 2), zoom=3, rgba=True, prefix="zoom"
        )
        assert len(paths_zoom) == 1
        with open(paths_zoom[0], "rb") as f:
            zbytes = f.read()
        zw, zh, zct = _verify_png_chunks(zbytes)
        assert (zw, zh, zct) == (12, 6, 6)

        # Verify nearest-neighbor replication directly on pixel values.
        _qf, frs = _stamp_live.read_vpvocap1(cap_path)
        ow, oh, rgba_bytes = luma_frame_to_rgb_bytes(frs[1], crop=(2, 1, 4, 2), zoom=3, rgba=True)
        assert (ow, oh) == (12, 6)
        p0 = rgba_bytes[0:4]
        p1 = rgba_bytes[4:8]
        p2 = rgba_bytes[8:12]
        assert p0 == p1 == p2 and p0[3] == 255
        row1_p0 = rgba_bytes[(12 * 4) : (12 * 4) + 4]
        assert row1_p0 == p0

        # Full PNG zlib pixel round-trip verification (decompress IDAT and compare exact scanline bytes).
        zpos = 8
        z_raw = b""
        while zpos < len(zbytes):
            zlen = struct.unpack_from(">I", zbytes, zpos)[0]
            ztype = zbytes[zpos + 4 : zpos + 8]
            zpay = zbytes[zpos + 8 : zpos + 8 + zlen]
            if ztype == b"IDAT":
                z_raw = zlib.decompress(zpay)
                break
            zpos += 12 + zlen
        row_stride = 12 * 4
        for ry in range(6):
            filt = z_raw[ry * (row_stride + 1)]
            assert filt == 0
            got_row = z_raw[ry * (row_stride + 1) + 1 : (ry + 1) * (row_stride + 1)]
            exp_row = rgba_bytes[ry * row_stride : (ry + 1) * row_stride]
            assert got_row == exp_row, f"PNG pixel round-trip mismatch on row {ry}"

        # Negative controls: out-of-bounds crop, zero-dim frame, and invalid zoom MUST raise ValueError.
        for bad_crop in ((-1, 0, 4, 2), (0, -1, 4, 2), (14, 0, 4, 2), (0, 7, 4, 2), (0, 0, 0, 2)):
            try:
                luma_frame_to_rgb_bytes(frs[0], crop=bad_crop, zoom=1)
                raise AssertionError(f"Expected ValueError for bad crop {bad_crop}")
            except ValueError:
                pass
        try:
            luma_frame_to_rgb_bytes(frs[0], zoom=0)
            raise AssertionError("Expected ValueError for zoom=0")
        except ValueError:
            pass
        zero_fr = _stamp_live.CapturedOutputFrame(0, 1, 1, 0, 0, 8, 0.0, 0.0, 0.0, 0.0, 0, 8, 8, array.array("H"))
        try:
            luma_frame_to_rgb_bytes(zero_fr)
            raise AssertionError("Expected ValueError for zero-width frame")
        except ValueError:
            pass

    print("dump_vpvocap_png.py self-test PASSED (RGB/RGBA PNG CRCs + pixel round-trip + crop/zoom + neg controls verified)")
    return 0


def parse_args(argv: Optional[Sequence[str]] = None) -> argparse.Namespace:
    p = argparse.ArgumentParser(description="Export VPVOCAP1 frames to 8-bit RGB/RGBA PNGs.")
    p.add_argument("--input", default="", help="Path to .vpvocap1 capture file")
    p.add_argument("--out-dir", default="vpvocap_pngs", help="Directory for output PNG files")
    p.add_argument("--frames", default="", help="Comma-separated frame indices or ranges (e.g. 0,5,10-12)")
    p.add_argument("--auto", action="store_true", help="Include first, middle, and last frames")
    p.add_argument("--from-report", default="", help="Lifecycle report JSON to pull flagged/failed slot indices from")
    p.add_argument("--leg", default="", help="Optional leg name filter when using --from-report")
    p.add_argument("--crop", default="", help="Optional crop rectangle x,y,w,h")
    p.add_argument("--zoom", type=int, default=1, help="Nearest-neighbor integer zoom factor (default 1)")
    p.add_argument("--rgba", action="store_true", help="Write RGBA PNGs instead of RGB")
    p.add_argument("--prefix", default="frame", help="Output filename prefix")
    p.add_argument("--self-test", action="store_true", help="Run standalone self-test and exit")
    return p.parse_args(argv)


def main(argv: Optional[Sequence[str]] = None) -> int:
    args = parse_args(argv)
    if args.self_test:
        return _self_test()
    if not args.input:
        sys.stderr.write("ERROR: --input <file.vpvocap1> is required (or pass --self-test).\n")
        return 2
    crop = parse_crop(args.crop) if args.crop else None
    explicit = parse_frame_indices(args.frames) if args.frames else []
    flagged = collect_flagged_slots_from_report(args.from_report, args.leg) if args.from_report else []
    _qpc_freq, frames, sessions = _lifecycle.read_vpvocap1_sessions(args.input)
    out_of_range = find_out_of_range_indices(len(frames), explicit)
    if out_of_range:
        sys.stderr.write(
            f"ERROR: requested --frames index out of range for {len(frames)} captured frame(s): {out_of_range}\n"
        )
        return 2
    indices = select_indices(len(frames), explicit=explicit, auto_fml=args.auto, flagged=flagged)
    if not indices:
        sys.stderr.write(f"ERROR: no valid frames selected from {args.input} (total={len(frames)})\n")
        return 2
    written = export_vpvocap_frames(
        args.input,
        args.out_dir,
        indices,
        crop=crop,
        zoom=args.zoom,
        rgba=args.rgba,
        prefix=args.prefix,
        frames=frames,
    )
    print(
        f"Exported {len(written)} PNG(s) from {len(frames)} captured frame(s) "
        f"across {len(sessions)} session file(s) to {os.path.abspath(args.out_dir)}:"
    )
    for path in written:
        print(f"  {path}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
