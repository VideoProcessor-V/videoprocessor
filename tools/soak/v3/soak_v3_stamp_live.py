#!/usr/bin/env python3
"""
Soak V3 Stage 1b — Live Stamped Sequence Writer, VPVOCAP1 Output Reader,
Bit-Exact Dual SoakV3Stamp Decoder, and Real-Timestamp Sequence Checker.

100% stdlib-only Python 3. Constants and bit layout match:
  - src/VP-V/tests/soak_v3/SoakV3Stamp.h / SoakV3Stamp.cpp
  - src/VP-V/modules/input/capture/virtual/VirtualCaptureConfig.h (VPVSEQ01)
  - src/VP-V/host/SoakOutputCapture.h (VPVOCAP1)
"""

from __future__ import annotations

import array
import dataclasses
import math
import os
import struct
import sys
from typing import Dict, List, Optional, Sequence, Tuple

# ---------------------------------------------------------------------------
# Constants (exact match to SoakV3Stamp.h)
# ---------------------------------------------------------------------------

K_NORM_LO = 0.20
K_NORM_HI = 0.55
K_MIN_CONTRAST = 0.25
K_BIT_BAND_MARGIN_FRAC = 0.08
K_BIT_OUTER_TOL_FRAC = 0.15

K_TOTAL_COLS_U = 18
K_TOTAL_ROWS_U = 7
K_DATA_COLS = 16
K_DATA_ROWS = 6
K_ANCHOR_U = 2
K_INNER_LO = 0.25
K_INNER_HI = 0.75

K_OCCLUSION_BOX_NUM = 1
K_OCCLUSION_BOX_DEN = 4
K_OCCLUSION_DATA_NUM = 1
K_OCCLUSION_DATA_DEN = 10

VPVSEQ_MAGIC = b"VPVSEQ01"
VPVSEQ_HEADER_STRUCT = struct.Struct("<8sIIIIQQQIIIIII")  # 72 bytes
VPVSEQ_FRAME_STRUCT = struct.Struct("<QQQIIIIIIIIII")     # 64 bytes

VPVOCAP_MAGIC = b"VPVOCAP1"
VPVOCAP_FILE_HEADER_STRUCT = struct.Struct("<8sIIQ")       # 24 bytes
VPVOCAP_FRAME_HEADER_STRUCT = struct.Struct("<qQQIIIffffIIIII")  # 72 bytes

assert VPVSEQ_HEADER_STRUCT.size == 72
assert VPVSEQ_FRAME_STRUCT.size == 64
assert VPVOCAP_FILE_HEADER_STRUCT.size == 24
assert VPVOCAP_FRAME_HEADER_STRUCT.size == 72


@dataclasses.dataclass(frozen=True)
class Rect:
    x: int
    y: int
    w: int
    h: int

    def empty(self) -> bool:
        return self.w <= 0 or self.h <= 0

    def area(self) -> int:
        return max(0, self.w) * max(0, self.h)

    def intersect(self, o: "Rect") -> "Rect":
        if self.empty() or o.empty():
            return Rect(0, 0, 0, 0)
        x0 = max(self.x, o.x)
        y0 = max(self.y, o.y)
        x1 = min(self.x + self.w, o.x + o.w)
        y1 = min(self.y + self.h, o.y + o.h)
        if x1 <= x0 or y1 <= y0:
            return Rect(0, 0, 0, 0)
        return Rect(x0, y0, x1 - x0, y1 - y0)


@dataclasses.dataclass(frozen=True)
class StampLayout:
    u_px: int
    copy_a: Rect
    copy_b: Rect


@dataclasses.dataclass(frozen=True)
class StampPayload:
    frame_index: int
    cadence_phase: int = 0
    source_pts_tick24: int = 0
    scene_segment_id: int = 0
    bar_geometry_tag: int = 0
    reserved4: int = 0


@dataclasses.dataclass
class CopyDecodeResult:
    valid: bool = False
    mixed: bool = False
    deadband_cells: int = 0
    out_of_band_cells: int = 0
    max_bit_dev_frac: float = 0.0
    payload: Optional[StampPayload] = None
    measured_low: float = 0.0
    measured_hi: float = 0.0
    contrast: float = 0.0


@dataclasses.dataclass
class DecodeOutcome:
    status: str  # OkBothCopies, OkCopyA_B_Occluded, OkCopyB_A_Occluded, FaultDisagreement, FaultUnoccludedDrop, FaultBothUnreadable, Mixed
    copy_a: CopyDecodeResult
    copy_b: CopyDecodeResult
    resolved: Optional[StampPayload] = None

    def is_clean_valid(self) -> bool:
        return self.status in ("OkBothCopies", "OkCopyA_B_Occluded", "OkCopyB_A_Occluded")


@dataclasses.dataclass
class CapturedOutputFrame:
    present_qpc: int
    frame_generation: int
    source_sequence: int
    pathway: int
    width: int
    height: int
    crop_x0: float
    crop_y0: float
    crop_x1: float
    crop_y1: float
    src_width: int
    src_height: int
    luma_bits: int
    luma: array.array  # unsigned short ('H')


# ---------------------------------------------------------------------------
# Bit-Exact Stamp Math
# ---------------------------------------------------------------------------

def crc16_ccitt_false(data: bytes) -> int:
    crc = 0xFFFF
    for byte in data:
        crc ^= (byte << 8)
        for _ in range(8):
            if crc & 0x8000:
                crc = ((crc << 1) ^ 0x1021) & 0xFFFF
            else:
                crc = (crc << 1) & 0xFFFF
    return crc


def pack_payload(p: StampPayload) -> bytes:
    body = bytes([
        (p.frame_index >> 24) & 0xFF,
        (p.frame_index >> 16) & 0xFF,
        (p.frame_index >> 8) & 0xFF,
        p.frame_index & 0xFF,
        p.cadence_phase & 0xFF,
        (p.source_pts_tick24 >> 16) & 0xFF,
        (p.source_pts_tick24 >> 8) & 0xFF,
        p.source_pts_tick24 & 0xFF,
        p.scene_segment_id & 0xFF,
        ((p.bar_geometry_tag & 0x0F) << 4) | (p.reserved4 & 0x0F),
    ])
    crc = crc16_ccitt_false(body)
    return body + bytes([(crc >> 8) & 0xFF, crc & 0xFF])


def unpack_and_verify(raw12: bytes) -> Optional[StampPayload]:
    if len(raw12) != 12:
        return None
    got_crc = (raw12[10] << 8) | raw12[11]
    if got_crc != crc16_ccitt_false(raw12[:10]):
        return None
    frame_index = (raw12[0] << 24) | (raw12[1] << 16) | (raw12[2] << 8) | raw12[3]
    cadence_phase = raw12[4]
    pts24 = (raw12[5] << 16) | (raw12[6] << 8) | raw12[7]
    seg_id = raw12[8]
    bar_tag = (raw12[9] >> 4) & 0x0F
    res4 = raw12[9] & 0x0F
    return StampPayload(
        frame_index=frame_index,
        cadence_phase=cadence_phase,
        source_pts_tick24=pts24,
        scene_segment_id=seg_id,
        bar_geometry_tag=bar_tag,
        reserved4=res4,
    )


def make_stamp_layout(frame_w: int, frame_h: int) -> Optional[StampLayout]:
    if frame_w < 640 or frame_h < 120:
        return None
    u_px = max(4, (frame_h + 135) // 270)
    academy_w = float(frame_h) * (4.0 / 3.0)
    pad_x = int(math.ceil(0.5 * (float(frame_w) - academy_w))) if float(frame_w) > academy_w else 0
    scope_h = float(frame_w) / 2.39
    pad_y = int(math.ceil(0.5 * (float(frame_h) - scope_h))) if float(frame_h) > scope_h else 0
    if 2 * pad_x >= frame_w or 2 * pad_y >= frame_h:
        return None
    active = Rect(pad_x, pad_y, frame_w - 2 * pad_x, frame_h - 2 * pad_y)
    bw = K_TOTAL_COLS_U * u_px
    bh = K_TOTAL_ROWS_U * u_px
    inset = K_ANCHOR_U * u_px
    if active.w < (2 * inset + bw) or active.h < (2 * inset + bh):
        return None
    copy_a = Rect(active.x + inset, active.y + inset, bw, bh)
    copy_b = Rect(active.x + active.w - inset - bw, active.y + active.h - inset - bh, bw, bh)
    if not copy_a.intersect(copy_b).empty():
        return None
    return StampLayout(u_px=u_px, copy_a=copy_a, copy_b=copy_b)


def compute_moderate_levels_8bit_full() -> Tuple[int, int]:
    low = int(round(K_NORM_LO * 255.0))   # 51
    high = int(round(K_NORM_HI * 255.0))  # 140
    return low, high


# ---------------------------------------------------------------------------
# Fast Stamped BGRA8 Frame + VPVSEQ01 Writer
# ---------------------------------------------------------------------------

def _paint_single_copy_bgra8(
    buf: bytearray,
    frame_w: int,
    copy_rect: Rect,
    u_px: int,
    low_code: int,
    high_code: int,
    payload: StampPayload,
) -> None:
    low_px = bytes([low_code, low_code, low_code, 255])
    high_px = bytes([high_code, high_code, high_code, 255])
    quiet_row = low_px * copy_rect.w
    stride = frame_w * 4

    # Fill entire 18u x 7u stamp box with quiet low_code first.
    for dy in range(copy_rect.h):
        off = (copy_rect.y + dy) * stride + copy_rect.x * 4
        buf[off : off + copy_rect.w * 4] = quiet_row

    cell_hi_row = high_px * u_px

    def fill_cell(col: int, row: int) -> None:
        x0 = copy_rect.x + (col + 1) * u_px
        y0 = copy_rect.y + row * u_px
        for dy in range(u_px):
            off = (y0 + dy) * stride + x0 * 4
            buf[off : off + u_px * 4] = cell_hi_row

    # Row 0: alternating sync 1, 0, 1, 0, ...
    for col in range(0, K_DATA_COLS, 2):
        fill_cell(col, 0)

    # Rows 1..6: 96 data bits MSB first
    packed = pack_payload(payload)
    for row in range(K_DATA_ROWS):
        for col in range(K_DATA_COLS):
            bit_idx = row * K_DATA_COLS + col
            bit = (packed[bit_idx // 8] >> (7 - (bit_idx % 8))) & 1
            if bit:
                fill_cell(col, row + 1)


def _render_bgra8_stamped_frame(
    width: int,
    height: int,
    frame_index: int,
    layout: StampLayout,
    low_code: int,
    high_code: int,
    segment_id: int = 0,
) -> bytearray:
    # Build one moving horizontal bar row and replicate across height (fast stdlib path).
    row_bytes = bytearray(width * 4)
    shift = (frame_index * 8) % max(1, width)
    for x in range(width):
        bar = (((x + shift) * 8) // max(1, width)) & 7
        v = 40 + bar * 24
        off = x * 4
        row_bytes[off] = v
        row_bytes[off + 1] = v if (bar & 1) else 180
        row_bytes[off + 2] = 200 if (bar & 2) else 40
        row_bytes[off + 3] = 255
    buf = bytearray(bytes(row_bytes) * height)

    payload = StampPayload(
        frame_index=frame_index,
        cadence_phase=0,
        source_pts_tick24=(frame_index * 1000) & 0xFFFFFF,
        scene_segment_id=segment_id & 0xFF,
        bar_geometry_tag=0,
        reserved4=0,
    )
    _paint_single_copy_bgra8(buf, width, layout.copy_a, layout.u_px, low_code, high_code, payload)
    _paint_single_copy_bgra8(buf, width, layout.copy_b, layout.u_px, low_code, high_code, payload)
    return buf


def _blend_bgra8(a: bytes, b: bytes, alpha: float) -> bytes:
    """Exact full-frame linear pixel blend: round((1 - alpha) * a + alpha * b) for mixed negative control."""
    w_a = 1.0 - alpha
    w_b = alpha
    la = [w_a * x for x in range(256)]
    lb = [w_b * x for x in range(256)]
    out = bytearray(len(a))
    for i in range(0, len(a), 4):
        out[i] = min(255, int(la[a[i]] + lb[b[i]] + 0.5))
        out[i + 1] = min(255, int(la[a[i + 1]] + lb[b[i + 1]] + 0.5))
        out[i + 2] = min(255, int(la[a[i + 2]] + lb[b[i + 2]] + 0.5))
        out[i + 3] = 255
    return bytes(out)


def write_stamped_vpvseq(
    seq_path: str,
    width: int = 640,
    height: int = 360,
    fps_num: int = 30,
    fps_den: int = 1,
    frame_count: int = 45,
    fault_mode: str = "clean",
    fault_frame_index: int = 18,
    fault_every_n: int = 0,
    freeze_repeat_count: int = 3,
    mix_alpha: float = 0.30,
    loop_hint: bool = False,
) -> Dict[str, object]:
    """Generate a VPVSEQ01 BGRA8 stamped sequence file on disk.

    fault_mode:
      - "clean"  : frames 0..frame_count-1 cleanly stamped in monotone order
      - "frozen" : replaces frames [idx+1 .. idx+freeze_repeat_count] with exact copies of frame[idx]
      - "mixed"  : replaces frame[idx] with exact full-frame linear blend of frame[idx] and frame[idx+1]
    When fault_every_n > 0, injects the fault periodically every fault_every_n frames so startup
    warmup before live capture attaches can never skip past the injected fault.
    """
    layout = make_stamp_layout(width, height)
    if layout is None:
        raise ValueError(f"MakeStampLayout failed for {width}x{height} (need >= 640x120)")
    low_code, high_code = compute_moderate_levels_8bit_full()

    frames: List[bytes] = []
    for i in range(frame_count):
        frames.append(bytes(_render_bgra8_stamped_frame(width, height, i, layout, low_code, high_code)))

    injected_indices: List[int] = []
    if fault_mode == "frozen":
        if fault_every_n > 0:
            starts = list(range(fault_every_n, max(0, frame_count - freeze_repeat_count), fault_every_n))
        else:
            starts = [max(0, min(frame_count - 1, fault_frame_index))]
        for src_idx in starts:
            injected_indices.append(src_idx)
            for k in range(1, freeze_repeat_count + 1):
                if src_idx + k < frame_count:
                    frames[src_idx + k] = frames[src_idx]
    elif fault_mode == "mixed":
        if fault_every_n > 0:
            starts = list(range(fault_every_n, max(0, frame_count - 1), fault_every_n))
        else:
            starts = [max(0, min(frame_count - 2, fault_frame_index))]
        for idx in starts:
            injected_indices.append(idx)
            # Blend two frames whose stamp bit patterns differ (guaranteed since frame_index differs).
            frames[idx] = _blend_bgra8(frames[idx], frames[idx + 1], mix_alpha)
    elif fault_mode != "clean":
        raise ValueError(f"Unsupported fault_mode={fault_mode!r}")

    stride = width * 4
    frame_bytes = stride * height
    frame_table_offset = VPVSEQ_HEADER_STRUCT.size
    payload_offset = frame_table_offset + frame_count * VPVSEQ_FRAME_STRUCT.size

    hdr = VPVSEQ_HEADER_STRUCT.pack(
        VPVSEQ_MAGIC,
        1,                       # version
        VPVSEQ_HEADER_STRUCT.size,
        VPVSEQ_FRAME_STRUCT.size,
        1 if loop_hint else 0,   # flags
        frame_count,
        frame_table_offset,
        payload_offset,
        width,
        height,
        stride,
        0,                       # VirtualPixelFormat::BGRA8
        fps_num,
        fps_den,
    )

    os.makedirs(os.path.dirname(os.path.abspath(seq_path)) or ".", exist_ok=True)
    with open(seq_path, "wb") as f:
        f.write(hdr)
        cur_off = payload_offset
        for i in range(frame_count):
            rec = VPVSEQ_FRAME_STRUCT.pack(
                cur_off,
                frame_bytes,
                i,               # sourceFrameId
                width,
                height,
                stride,
                0,               # BGRA8
                fps_num,
                fps_den,
                0,               # segmentId
                0,               # flags
                1,               # EOTF::SDR
                4,               # ColorSpace::REC_709
            )
            f.write(rec)
            cur_off += frame_bytes
        for buf in frames:
            f.write(buf)

    return {
        "seq_path": os.path.abspath(seq_path),
        "width": width,
        "height": height,
        "fps_num": fps_num,
        "fps_den": fps_den,
        "frame_count": frame_count,
        "fault_mode": fault_mode,
        "injected_indices": injected_indices,
        "injected_fault_frames": list(injected_indices),
        "low_code": low_code,
        "high_code": high_code,
    }


# ---------------------------------------------------------------------------
# VPVOCAP1 Output Capture Reader
# ---------------------------------------------------------------------------

def read_vpvocap1(path: str) -> Tuple[int, List[CapturedOutputFrame]]:
    """Read a VPVOCAP1 rendered-output capture file produced by SoakOutputCapture.h."""
    if not os.path.isfile(path):
        raise FileNotFoundError(f"Output capture file not found: {path}")
    with open(path, "rb") as f:
        data = f.read()
    if len(data) < VPVOCAP_FILE_HEADER_STRUCT.size:
        raise ValueError(f"VPVOCAP1 file truncated ({len(data)} bytes)")

    magic, version, header_size, qpc_freq = VPVOCAP_FILE_HEADER_STRUCT.unpack_from(data, 0)
    if magic != VPVOCAP_MAGIC or version != 1 or header_size != VPVOCAP_FILE_HEADER_STRUCT.size:
        raise ValueError(f"Invalid VPVOCAP1 header: magic={magic!r} version={version} size={header_size}")

    frames: List[CapturedOutputFrame] = []
    pos = header_size
    total = len(data)
    while pos + VPVOCAP_FRAME_HEADER_STRUCT.size <= total:
        (
            present_qpc,
            frame_gen,
            source_seq,
            pathway,
            width,
            height,
            crop_x0,
            crop_y0,
            crop_x1,
            crop_y1,
            src_w,
            src_h,
            luma_bits,
            luma_bytes,
            _reserved,
        ) = VPVOCAP_FRAME_HEADER_STRUCT.unpack_from(data, pos)
        pos += VPVOCAP_FRAME_HEADER_STRUCT.size
        if width <= 0 or height <= 0:
            raise ValueError(
                f"Invalid VPVOCAP1 frame dimensions: width={width} height={height} at frame {len(frames)}"
            )
        expected_luma_bytes = int(width) * int(height) * 2
        if int(luma_bytes) != expected_luma_bytes:
            raise ValueError(
                f"Invalid VPVOCAP1 luma_bytes={luma_bytes} (expected {expected_luma_bytes} "
                f"for {width}x{height} uint16) at frame {len(frames)}"
            )
        if int(luma_bits) not in (8, 10, 12, 16):
            raise ValueError(
                f"Invalid VPVOCAP1 luma_bits={luma_bits} (expected one of 8, 10, 12, 16) at frame {len(frames)}"
            )
        if pos + luma_bytes > total:
            raise ValueError(
                f"Truncated VPVOCAP1 frame payload at frame {len(frames)}: "
                f"need {luma_bytes} bytes at offset {pos}, only {total - pos} remaining"
            )
        luma = array.array("H")
        luma.frombytes(data[pos : pos + luma_bytes])
        if sys.byteorder != "little":
            luma.byteswap()
        pos += luma_bytes
        frames.append(
            CapturedOutputFrame(
                present_qpc=int(present_qpc),
                frame_generation=int(frame_gen),
                source_sequence=int(source_seq),
                pathway=int(pathway),
                width=int(width),
                height=int(height),
                crop_x0=float(crop_x0),
                crop_y0=float(crop_y0),
                crop_x1=float(crop_x1),
                crop_y1=float(crop_y1),
                src_width=int(src_w),
                src_height=int(src_h),
                luma_bits=int(luma_bits),
                luma=luma,
            )
        )
    if pos != total:
        raise ValueError(
            f"Truncated VPVOCAP1 trailing frame header at frame {len(frames)}: "
            f"{total - pos} trailing byte(s) (< {VPVOCAP_FRAME_HEADER_STRUCT.size})"
        )
    return int(qpc_freq), frames


# ---------------------------------------------------------------------------
# Bit-Exact Dual Stamp Decoder (with target.crop mapping)
# ---------------------------------------------------------------------------

def _is_substantially_occluded(copy_rect: Rect, u_px: int, manifest: Sequence[Rect]) -> bool:
    """Exact parity with C++ SoakV3Stamp.cpp::IsSubstantiallyOccluded (R4 sync_sub restored):
    true iff unique union overlap >= 25% of full stamp box OR >= 10% of alternating sync row
    OR >= 10% of payload cells."""
    stamp_area = copy_rect.area()
    if stamp_area <= 0 or not manifest:
        return False
    sync_rect = Rect(
        copy_rect.x + u_px,
        copy_rect.y,
        K_DATA_COLS * u_px,
        u_px,
    )
    sync_area = sync_rect.area()
    payload_rect = Rect(
        copy_rect.x + u_px,
        copy_rect.y + u_px,
        K_DATA_COLS * u_px,
        K_DATA_ROWS * u_px,
    )
    payload_area = payload_rect.area()
    covered = bytearray(stamp_area)
    for m in manifest:
        bi = copy_rect.intersect(m)
        if bi.empty():
            continue
        rx0 = bi.x - copy_rect.x
        ry0 = bi.y - copy_rect.y
        for dy in range(bi.h):
            start = (ry0 + dy) * copy_rect.w + rx0
            covered[start : start + bi.w] = b"\x01" * bi.w
    unique_box = 0
    unique_sync = 0
    unique_data = 0
    for dy in range(copy_rect.h):
        py = copy_rect.y + dy
        in_sy = sync_rect.y <= py < (sync_rect.y + sync_rect.h)
        in_py = payload_rect.y <= py < (payload_rect.y + payload_rect.h)
        row_off = dy * copy_rect.w
        for dx in range(copy_rect.w):
            if not covered[row_off + dx]:
                continue
            unique_box += 1
            px = copy_rect.x + dx
            if in_sy and sync_rect.x <= px < (sync_rect.x + sync_rect.w):
                unique_sync += 1
            elif in_py and payload_rect.x <= px < (payload_rect.x + payload_rect.w):
                unique_data += 1
    box_sub = (unique_box * K_OCCLUSION_BOX_DEN) >= (stamp_area * K_OCCLUSION_BOX_NUM)
    sync_sub = (sync_area > 0) and (
        (unique_sync * K_OCCLUSION_DATA_DEN) >= (sync_area * K_OCCLUSION_DATA_NUM)
    )
    data_sub = (payload_area > 0) and (
        (unique_data * K_OCCLUSION_DATA_DEN) >= (payload_area * K_OCCLUSION_DATA_NUM)
    )
    return box_sub or sync_sub or data_sub


def _sample_cell(
    luma: array.array,
    frame_w: int,
    frame_h: int,
    copy_rect: Rect,
    u_px: int,
    col: int,
    row: int,
    scale_x: float,
    scale_y: float,
    off_x: float,
    off_y: float,
) -> Optional[float]:
    cell_x0 = float(copy_rect.x + (col + 1) * u_px)
    cell_y0 = float(copy_rect.y + row * u_px)
    lo = K_INNER_LO * float(u_px)
    hi = K_INNER_HI * float(u_px)
    step = max(0.5, 0.25 * float(u_px))

    total = 0.0
    count = 0
    dy = lo
    while dy <= hi + 1e-9:
        dx = lo
        while dx <= hi + 1e-9:
            fx = (cell_x0 + dx) * scale_x + off_x
            fy = (cell_y0 + dy) * scale_y + off_y
            ix = int(math.floor(fx))
            iy = int(math.floor(fy))
            if ix < 0 or iy < 0 or ix >= frame_w or iy >= frame_h:
                return None
            total += float(luma[iy * frame_w + ix])
            count += 1
            dx += step
        dy += step
    return (total / count) if count > 0 else None


def _read_copy(
    luma: array.array,
    frame_w: int,
    frame_h: int,
    copy_rect: Rect,
    u_px: int,
    scale_x: float,
    scale_y: float,
    off_x: float,
    off_y: float,
    min_contrast_abs: float,
) -> CopyDecodeResult:
    res = CopyDecodeResult()
    sum_hi = 0.0
    sum_lo = 0.0
    c_hi = 0
    c_lo = 0
    for col in range(K_DATA_COLS):
        v = _sample_cell(luma, frame_w, frame_h, copy_rect, u_px, col, 0, scale_x, scale_y, off_x, off_y)
        if v is None:
            return res
        if (col & 1) == 0:
            sum_hi += v
            c_hi += 1
        else:
            sum_lo += v
            c_lo += 1
    if c_hi == 0 or c_lo == 0:
        return res
    res.measured_hi = sum_hi / c_hi
    res.measured_low = sum_lo / c_lo
    res.contrast = res.measured_hi - res.measured_low
    if res.contrast < min_contrast_abs:
        return res

    margin = K_BIT_BAND_MARGIN_FRAC * res.contrast
    outer_tol = K_BIT_OUTER_TOL_FRAC * res.contrast
    lo_min = res.measured_low - outer_tol
    lo_max = res.measured_low + margin
    hi_min = res.measured_hi - margin
    hi_max = res.measured_hi + outer_tol

    raw_bytes = bytearray(12)
    for row in range(K_DATA_ROWS):
        for col in range(K_DATA_COLS):
            v = _sample_cell(
                luma, frame_w, frame_h, copy_rect, u_px, col, row + 1, scale_x, scale_y, off_x, off_y
            )
            if v is None:
                return res
            if lo_min <= v <= lo_max:
                bit = 0
                dev = abs(v - res.measured_low) / res.contrast
            elif hi_min <= v <= hi_max:
                bit = 1
                dev = abs(v - res.measured_hi) / res.contrast
            elif lo_max < v < hi_min:
                res.deadband_cells += 1
                res.mixed = True
                dev = min(abs(v - res.measured_low), abs(v - res.measured_hi)) / res.contrast
                bit = 1 if v >= 0.5 * (res.measured_low + res.measured_hi) else 0
            else:
                res.out_of_band_cells += 1
                dev = min(abs(v - res.measured_low), abs(v - res.measured_hi)) / res.contrast
                bit = 1 if v >= 0.5 * (res.measured_low + res.measured_hi) else 0
            if dev > res.max_bit_dev_frac:
                res.max_bit_dev_frac = dev
            bit_idx = row * K_DATA_COLS + col
            raw_bytes[bit_idx // 8] = ((raw_bytes[bit_idx // 8] << 1) | bit) & 0xFF

    if res.deadband_cells > 0 or res.out_of_band_cells > 0:
        res.valid = False
        return res
    payload = unpack_and_verify(bytes(raw_bytes))
    res.valid = payload is not None
    res.payload = payload
    return res


def decode_dual_stamp_from_output(
    frame: CapturedOutputFrame,
    src_width_override: int = 0,
    src_height_override: int = 0,
    manifest_src_boxes: Optional[Sequence[Rect]] = None,
) -> DecodeOutcome:
    src_w = src_width_override if src_width_override > 0 else frame.src_width
    src_h = src_height_override if src_height_override > 0 else frame.src_height
    if src_w <= 0 or src_h <= 0:
        src_w, src_h = frame.width, frame.height

    layout = make_stamp_layout(src_w, src_h)
    if layout is None:
        return DecodeOutcome("FaultBothUnreadable", CopyDecodeResult(), CopyDecodeResult(), None)

    crop_w = frame.crop_x1 - frame.crop_x0
    crop_h = frame.crop_y1 - frame.crop_y0
    if crop_w > 1.0 and crop_h > 1.0:
        scale_x = crop_w / float(src_w)
        scale_y = crop_h / float(src_h)
        off_x = frame.crop_x0
        off_y = frame.crop_y0
    else:
        scale_x = float(frame.width) / float(src_w)
        scale_y = float(frame.height) / float(src_h)
        off_x = 0.0
        off_y = 0.0

    # Derive min contrast from bit depth (exact match to SoakV3Stamp.h: 0.25 * 2^depth).
    # Allow a 0.85x transfer factor for sRGB/G22 display transfer AND PQ-encoded scRGB FP16
    # (SoakOutputCapture.h encodes FP16 scRGB via ST 2084 PQ OETF: 80 nits=0.489, 151 nits=0.542,
    # keeping HDR PQ stamps and mix_alpha=0.30 blends separated instead of saturating to 1023).
    min_contrast = K_MIN_CONTRAST * float(1 << frame.luma_bits) * 0.85
    manifest = list(manifest_src_boxes) if manifest_src_boxes else []

    ca = _read_copy(
        frame.luma, frame.width, frame.height, layout.copy_a, layout.u_px,
        scale_x, scale_y, off_x, off_y, min_contrast,
    )
    cb = _read_copy(
        frame.luma, frame.width, frame.height, layout.copy_b, layout.u_px,
        scale_x, scale_y, off_x, off_y, min_contrast,
    )

    if ca.valid and cb.valid:
        if ca.payload == cb.payload:
            return DecodeOutcome("OkBothCopies", ca, cb, ca.payload)
        return DecodeOutcome("FaultDisagreement", ca, cb, None)
    if ca.valid and not cb.valid:
        if _is_substantially_occluded(layout.copy_b, layout.u_px, manifest):
            return DecodeOutcome("OkCopyA_B_Occluded", ca, cb, ca.payload)
        if cb.mixed:
            return DecodeOutcome("Mixed", ca, cb, None)
        return DecodeOutcome("FaultUnoccludedDrop", ca, cb, None)
    if not ca.valid and cb.valid:
        if _is_substantially_occluded(layout.copy_a, layout.u_px, manifest):
            return DecodeOutcome("OkCopyB_A_Occluded", ca, cb, cb.payload)
        if ca.mixed:
            return DecodeOutcome("Mixed", ca, cb, None)
        return DecodeOutcome("FaultUnoccludedDrop", ca, cb, None)
    if ca.mixed or cb.mixed:
        return DecodeOutcome("Mixed", ca, cb, None)
    return DecodeOutcome("FaultBothUnreadable", ca, cb, None)


# ---------------------------------------------------------------------------
# Real-Timestamp Live Sequence Checker (M6 / M7 / N4)
# ---------------------------------------------------------------------------

def check_captured_output_sequence(
    qpc_freq: int,
    frames: Sequence[CapturedOutputFrame],
    expected_fps: float,
    src_width: int = 0,
    src_height: int = 0,
    min_decoded: int = 12,
    max_late_sec: Optional[float] = None,
    manifest_src_boxes: Optional[Sequence[Rect]] = None,
    manifest_src_boxes_per_frame: Optional[Sequence[Sequence[Rect]]] = None,
) -> Dict[str, object]:
    """Decode every captured output frame and verify monotonicity, zero freeze,
    zero drop, zero mix, zero decode fault, and real QPC present cadence."""
    period_sec = 1.0 / max(1.0, float(expected_fps))
    # M30: Derived jitter/cadence tolerance = 2.0 source frame periods (e.g. 66.7 ms at 30 fps).
    # Covers +/-1 DWM compositor vsync phase quantization plus ~1 period of OS scheduler jitter
    # while cleanly rejecting injected stalls (e.g. 200 ms = 6 periods) and permanent drift.
    late_limit = float(max_late_sec) if (max_late_sec is not None and max_late_sec > 0.0) else (2.0 * period_sec)
    safe_freq = float(max(1, qpc_freq))

    faults: List[Dict[str, object]] = []
    counts = {
        "clean_decoded": 0,
        "frozen": 0,
        "unexpected_repeat": 0,
        "dropped": 0,
        "swapped": 0,
        "late": 0,
        "mixed": 0,
        "decode_failure": 0,
    }
    decoded_ids: List[int] = []
    statuses: List[str] = []
    present_times_sec: List[float] = []

    if not frames:
        faults.append({"kind": "EmptyCapture", "slot": 0, "detail": "0 frames captured in VPVOCAP1"})
        return {
            "passed": False,
            "captured_count": 0,
            "counts": counts,
            "faults": faults,
            "faults_all": faults,
            "faults_truncated": False,
            "fault_kinds": ["EmptyCapture"],
            "decoded_ids": [],
            "max_gap_ms": 0.0,
            "max_lateness_ms": 0.0,
        }

    if manifest_src_boxes_per_frame is not None and len(manifest_src_boxes_per_frame) != len(frames):
        raise ValueError(
            f"manifest_src_boxes_per_frame length ({len(manifest_src_boxes_per_frame)}) "
            f"must match frames length ({len(frames)})"
        )
    outcomes: List[DecodeOutcome] = [
        decode_dual_stamp_from_output(
            fr,
            src_width_override=src_width,
            src_height_override=src_height,
            manifest_src_boxes=(
                manifest_src_boxes_per_frame[idx]
                if (manifest_src_boxes_per_frame is not None and idx < len(manifest_src_boxes_per_frame))
                else manifest_src_boxes
            ),
        )
        for idx, fr in enumerate(frames)
    ]

    # Allow at most 2 leading unrevealed/black frames before the first valid decoded frame;
    # once valid playback begins, EVERY single captured frame is checked strictly.
    first_valid_idx: Optional[int] = None
    for idx, dec in enumerate(outcomes):
        if dec.is_clean_valid():
            first_valid_idx = idx
            break
    if first_valid_idx is None:
        counts["decode_failure"] = len(outcomes)
        faults.append({
            "kind": "DecodeFailure",
            "slot": 0,
            "detail": f"0/{len(outcomes)} captured frames decoded a valid SoakV3Stamp (statuses={[o.status for o in outcomes[:8]]})",
        })
        return {
            "passed": False,
            "captured_count": len(frames),
            "counts": counts,
            "faults": faults,
            "fault_kinds": ["DecodeFailure"],
            "decoded_ids": [],
            "max_gap_ms": 0.0,
            "max_lateness_ms": 0.0,
        }
    if first_valid_idx > 2:
        counts["decode_failure"] += first_valid_idx
        faults.append({
            "kind": "DecodeFailure",
            "slot": 0,
            "detail": f"{first_valid_idx} leading unreadable frames before first valid stamp",
        })

    first_id = outcomes[first_valid_idx].resolved.frame_index  # type: ignore[union-attr]
    # BH2 #1a: Anchor base_qpc against the nominal cadence when first_valid_idx itself lands
    # on a late frame. Use ONLY the initial contiguous clean ID run (id[k] == id[k-1] + 1) so
    # later dropped frames (which shift implied anchors negative) can never pull base_qpc early.
    # For clean or permanently-drifting streams anchors[0] <= q10, so base_qpc stays
    # frames[first_valid_idx].present_qpc (zero drift-detection weakening).
    base_qpc = frames[first_valid_idx].present_qpc
    period_qpc = period_sec * safe_freq
    first_run_anchors: List[float] = []
    prev_run_id: Optional[int] = None
    for idx in range(first_valid_idx, len(frames)):
        dec = outcomes[idx]
        if dec.is_clean_valid() and dec.resolved is not None:
            fid_c = dec.resolved.frame_index
            if prev_run_id is not None and fid_c != prev_run_id + 1:
                break
            first_run_anchors.append(float(frames[idx].present_qpc) - float(fid_c - first_id) * period_qpc)
            prev_run_id = fid_c
    if len(first_run_anchors) >= 4:
        sorted_anchors = sorted(first_run_anchors)
        q10_anchor = sorted_anchors[len(sorted_anchors) // 10]
        if first_run_anchors[0] > q10_anchor + 0.5 * period_qpc:
            base_qpc = int(round(q10_anchor))

    # R5 / BH2 #2: Pre-compute exact inferred frame_id for unreadable/Mixed slots that are cleanly
    # bracketed by valid decoded frames (next_id - prev_id == run_len + 1), AND infer trailing
    # unbracketed slots after last_good_slot as last_good_id + (idx - last_good_slot).
    inferred_ids: Dict[int, int] = {}
    trailing_inferred_slots: set = set()
    last_good_slot: Optional[int] = None
    last_good_id: Optional[int] = None
    for idx in range(first_valid_idx, len(frames)):
        dec = outcomes[idx]
        if dec.is_clean_valid() and dec.resolved is not None:
            cur_id = dec.resolved.frame_index
            if last_good_slot is not None and last_good_id is not None:
                gap_slots = idx - last_good_slot - 1
                if gap_slots > 0 and (cur_id - last_good_id) == (gap_slots + 1):
                    for j in range(1, gap_slots + 1):
                        inferred_ids[last_good_slot + j] = last_good_id + j
            last_good_slot = idx
            last_good_id = cur_id
    if last_good_slot is not None and last_good_id is not None:
        for idx in range(last_good_slot + 1, len(frames)):
            inferred_ids[idx] = last_good_id + (idx - last_good_slot)
            trailing_inferred_slots.add(idx)

    # Resolve occlusion flags for diagnostics (R4).
    layout_diag = make_stamp_layout(
        src_width if src_width > 0 else frames[first_valid_idx].src_width or frames[first_valid_idx].width,
        src_height if src_height > 0 else frames[first_valid_idx].src_height or frames[first_valid_idx].height,
    )
    manifest_diag = list(manifest_src_boxes) if manifest_src_boxes else []
    copy_a_occluded = bool(
        layout_diag is not None and _is_substantially_occluded(layout_diag.copy_a, layout_diag.u_px, manifest_diag)
    )
    copy_b_occluded = bool(
        layout_diag is not None and _is_substantially_occluded(layout_diag.copy_b, layout_diag.u_px, manifest_diag)
    )

    prev_id: Optional[int] = None
    prev_time_sec: Optional[float] = None
    unreadable_since_prev_valid = 0  # R6: never count unreadable/Mixed slots as dropped frames
    consec_repeats = 0
    frozen_reported = False
    max_gap_ms = 0.0
    max_lateness_ms = 0.0

    for idx in range(first_valid_idx, len(frames)):
        fr = frames[idx]
        dec = outcomes[idx]
        t_sec = float(fr.present_qpc - base_qpc) / safe_freq
        present_times_sec.append(t_sec)
        statuses.append(dec.status)

        # 1. Real QPC presentation timing & inter-frame gap check.
        if prev_time_sec is not None:
            dt = t_sec - prev_time_sec
            if dt < -1e-9:
                counts["late"] += 1
                faults.append({
                    "kind": "LateFrame",
                    "late_kind": "non_monotonic",
                    "slot": idx,
                    "frame_id": inferred_ids.get(idx, dec.resolved.frame_index if dec.resolved else None),
                    "detail": f"non-monotonic present QPC: dt={dt * 1000.0:.3f} ms",
                })
            else:
                gap_ms = dt * 1000.0
                if gap_ms > max_gap_ms:
                    max_gap_ms = gap_ms
                if dt > (period_sec + late_limit):
                    counts["late"] += 1
                    faults.append({
                        "kind": "LateFrame",
                        "late_kind": "gap",
                        "slot": idx,
                        "frame_id": inferred_ids.get(idx, dec.resolved.frame_index if dec.resolved else None),
                        "detail": f"present gap {gap_ms:.2f} ms exceeded limit {(period_sec + late_limit) * 1000.0:.2f} ms",
                    })

        # 2. Decode status check (R6: unreadable/Mixed advance unreadable_since_prev_valid).
        if dec.status == "Mixed":
            counts["mixed"] += 1
            unreadable_since_prev_valid += 1
            is_trailing_inferred = idx in trailing_inferred_slots
            faults.append({
                "kind": "MixedFrame",
                "slot": idx,
                "inferred_frame_id": inferred_ids.get(idx),
                "trailing_inferred": is_trailing_inferred,
                "unbracketed_trailing": is_trailing_inferred,
                "copy_a_deadband": dec.copy_a.deadband_cells,
                "copy_b_deadband": dec.copy_b.deadband_cells,
                "copy_a_occluded": copy_a_occluded,
                "copy_b_occluded": copy_b_occluded,
                "detail": (
                    f"deadband cells: copyA={dec.copy_a.deadband_cells}, "
                    f"copyB={dec.copy_b.deadband_cells}"
                    + (f" (inferred_frame_id={inferred_ids[idx]})" if idx in inferred_ids else "")
                ),
            })
            prev_time_sec = t_sec
            continue

        if not dec.is_clean_valid() or dec.resolved is None:
            counts["decode_failure"] += 1
            unreadable_since_prev_valid += 1
            is_trailing_inferred = idx in trailing_inferred_slots
            faults.append({
                "kind": "DecodeFailure",
                "slot": idx,
                "inferred_frame_id": inferred_ids.get(idx),
                "trailing_inferred": is_trailing_inferred,
                "unbracketed_trailing": is_trailing_inferred,
                "copy_a_occluded": copy_a_occluded,
                "copy_b_occluded": copy_b_occluded,
                "detail": f"status={dec.status}",
            })
            prev_time_sec = t_sec
            continue

        counts["clean_decoded"] += 1
        got_id = dec.resolved.frame_index
        decoded_ids.append(got_id)

        # Cumulative schedule lateness check against real present QPC.
        # Guard repeated frames (got_id == prev_id): a stuck/repeated frame arriving on-cadence
        # is a freeze/repeat fault, NOT a delivery stall (non_monotonic/gap timing above still runs).
        if prev_id is None or got_id != prev_id:
            expected_rel_t = float(got_id - first_id) * period_sec
            lateness_sec = t_sec - expected_rel_t
            if lateness_sec * 1000.0 > max_lateness_ms:
                max_lateness_ms = lateness_sec * 1000.0
            if lateness_sec > late_limit:
                counts["late"] += 1
                faults.append({
                    "kind": "LateFrame",
                    "late_kind": "cumulative",
                    "slot": idx,
                    "frame_id": got_id,
                    "lateness_ms": round(lateness_sec * 1000.0, 3),
                    "detail": f"cumulative lateness {lateness_sec * 1000.0:.2f} ms > {late_limit * 1000.0:.2f} ms",
                })

        # 3. Order / freeze / drop checks (subtract unreadable_since_prev_valid slots ONLY for
        #    forward drop gaps; NEVER mask UnexpectedRepeat/Frozen across unreadable slots).
        if prev_id is not None:
            if got_id == prev_id:
                consec_repeats += 1
                counts["unexpected_repeat"] += 1
                faults.append({
                    "kind": "UnexpectedRepeat",
                    "slot": idx,
                    "frame_id": got_id,
                    "detail": (
                        f"repeated frame_id={got_id} (run={consec_repeats}"
                        + (f", across {unreadable_since_prev_valid} unreadable slot(s)" if unreadable_since_prev_valid else "")
                        + ")"
                    ),
                })
                if consec_repeats >= 2 and not frozen_reported:
                    frozen_reported = True
                    counts["frozen"] += 1
                    faults.append({
                        "kind": "Frozen",
                        "slot": idx,
                        "frame_id": got_id,
                        "detail": f"frame_id={got_id} frozen across {consec_repeats + 1} observed frames",
                    })
            else:
                consec_repeats = 0
                frozen_reported = False
                if got_id < prev_id:
                    counts["swapped"] += 1
                    faults.append({
                        "kind": "SwappedOrder",
                        "slot": idx,
                        "frame_id": got_id,
                        "detail": f"backwards frame_id {prev_id} -> {got_id}",
                    })
                else:
                    expected_step = 1 + unreadable_since_prev_valid
                    if got_id > prev_id + expected_step:
                        missing = got_id - prev_id - expected_step
                        counts["dropped"] += missing
                        fault_entry: Dict[str, object] = {
                            "kind": "DroppedFrame",
                            "slot": idx,
                            "frame_id": got_id,
                            "prev_frame_id": prev_id,
                            "missing_count": missing,
                            "unreadable_slots": unreadable_since_prev_valid,
                            "detail": (
                                f"missing {missing} frame(s) between {prev_id} and {got_id}"
                                + (f" (excluding {unreadable_since_prev_valid} unreadable slot(s))" if unreadable_since_prev_valid else "")
                            ),
                        }
                        if unreadable_since_prev_valid == 0:
                            fault_entry["missing_frame_ids"] = list(range(prev_id + 1, got_id))
                        else:
                            fault_entry["missing_range"] = [prev_id + 1, got_id - 1]
                        faults.append(fault_entry)
            unreadable_since_prev_valid = 0

        prev_id = got_id
        prev_time_sec = t_sec

    if counts["clean_decoded"] < min_decoded:
        faults.append({
            "kind": "InsufficientFrames",
            "slot": len(frames),
            "detail": f"only {counts['clean_decoded']} clean decoded frames (required >= {min_decoded})",
        })

    fault_kinds = sorted({str(f["kind"]) for f in faults})
    return {
        "passed": len(faults) == 0,
        "captured_count": len(frames),
        "first_valid_slot": first_valid_idx,
        "leading_unreadable_slots": first_valid_idx,
        "copy_a_occluded": copy_a_occluded,
        "copy_b_occluded": copy_b_occluded,
        "counts": counts,
        "faults": faults[:30],
        "faults_all": list(faults),
        "faults_truncated": False,
        "fault_kinds": fault_kinds,
        "decoded_ids": decoded_ids,
        "decoded_ids_head": decoded_ids[:20],
        "decoded_ids_tail": decoded_ids[-10:],
        "max_gap_ms": round(max_gap_ms, 3),
        "max_lateness_ms": round(max_lateness_ms, 3),
    }


def _self_test() -> int:
    """Quick standalone verification of encoder, VPVOCAP1 reader, decoder, and all 4 fault kinds."""
    import tempfile

    with tempfile.TemporaryDirectory() as td:
        seq_clean = os.path.join(td, "clean.vpvseq")
        write_stamped_vpvseq(seq_clean, 640, 360, 30, 1, 20, fault_mode="clean")

        # Synthesize a VPVOCAP1 from the written .vpvseq frames scaled to 1040x585 (10-bit).
        def build_cap_from_seq(
            seq_p: str,
            out_p: str,
            drop_idx: int = -1,
            late_idx: int = -1,
            swap_pair: Optional[Tuple[int, int]] = None,
            blank_idx: int = -1,
        ) -> None:
            with open(seq_p, "rb") as f:
                raw = f.read()
            hdr = VPVSEQ_HEADER_STRUCT.unpack_from(raw, 0)
            fc = hdr[5]
            ft_off = hdr[6]
            order = list(range(fc))
            if swap_pair is not None:
                a, b = swap_pair
                order[a], order[b] = order[b], order[a]
            qpc_freq = 10_000_000
            step = qpc_freq // 30
            with open(out_p, "wb") as out:
                out.write(VPVOCAP_FILE_HEADER_STRUCT.pack(VPVOCAP_MAGIC, 1, 24, qpc_freq))
                qpc = 1_000_000_000
                for slot_i, i in enumerate(order):
                    rec = VPVSEQ_FRAME_STRUCT.unpack_from(raw, ft_off + i * 64)
                    if slot_i == drop_idx:
                        qpc += step
                        continue
                    if slot_i == late_idx:
                        qpc += int(0.180 * qpc_freq)  # 180 ms late jump
                    p_off, p_bytes, _, w, h = rec[0], rec[1], rec[2], rec[3], rec[4]
                    luma = array.array("H", (0,)) * (w * h)
                    if slot_i != blank_idx:
                        bgra = raw[p_off : p_off + p_bytes]
                        for idx_px in range(w * h):
                            b = bgra[idx_px * 4]
                            g = bgra[idx_px * 4 + 1]
                            r = bgra[idx_px * 4 + 2]
                            y8 = int(round(0.2126 * r + 0.7152 * g + 0.0722 * b))
                            luma[idx_px] = (y8 << 2) | (y8 >> 6)
                    fh = VPVOCAP_FRAME_HEADER_STRUCT.pack(
                        qpc, 1, slot_i + 1, 0, w, h, 0.0, 0.0, float(w), float(h), w, h, 10, w * h * 2, 0
                    )
                    out.write(fh)
                    out.write(luma.tobytes())
                    qpc += step

        cap_clean = os.path.join(td, "clean.vpvocap")
        build_cap_from_seq(seq_clean, cap_clean)
        qf, frs = read_vpvocap1(cap_clean)
        rep = check_captured_output_sequence(qf, frs, 30.0, 640, 360, min_decoded=15)
        assert rep["passed"], f"clean failed: {rep}"

        # 1. Frozen
        seq_f = os.path.join(td, "frozen.vpvseq")
        write_stamped_vpvseq(seq_f, 640, 360, 30, 1, 20, fault_mode="frozen", fault_frame_index=8, freeze_repeat_count=3)
        cap_f = os.path.join(td, "frozen.vpvocap")
        build_cap_from_seq(seq_f, cap_f)
        rep_f = check_captured_output_sequence(*read_vpvocap1(cap_f), 30.0, 640, 360, min_decoded=10)
        assert not rep_f["passed"] and "Frozen" in rep_f["fault_kinds"], f"frozen not caught: {rep_f}"

        # 2. Dropped
        cap_d = os.path.join(td, "dropped.vpvocap")
        build_cap_from_seq(seq_clean, cap_d, drop_idx=10)
        rep_d = check_captured_output_sequence(*read_vpvocap1(cap_d), 30.0, 640, 360, min_decoded=10)
        assert not rep_d["passed"] and "DroppedFrame" in rep_d["fault_kinds"], f"drop not caught: {rep_d}"

        # 3. Mixed
        seq_m = os.path.join(td, "mixed.vpvseq")
        write_stamped_vpvseq(seq_m, 640, 360, 30, 1, 20, fault_mode="mixed", fault_frame_index=10, mix_alpha=0.30)
        cap_m = os.path.join(td, "mixed.vpvocap")
        build_cap_from_seq(seq_m, cap_m)
        rep_m = check_captured_output_sequence(*read_vpvocap1(cap_m), 30.0, 640, 360, min_decoded=10)
        assert not rep_m["passed"] and "MixedFrame" in rep_m["fault_kinds"], f"mix not caught: {rep_m}"

        # 4. Late
        cap_l = os.path.join(td, "late.vpvocap")
        build_cap_from_seq(seq_clean, cap_l, late_idx=10)
        rep_l = check_captured_output_sequence(*read_vpvocap1(cap_l), 30.0, 640, 360, min_decoded=10)
        assert not rep_l["passed"] and "LateFrame" in rep_l["fault_kinds"], f"late not caught: {rep_l}"

        # 5. SwappedOrder
        cap_s = os.path.join(td, "swapped.vpvocap")
        build_cap_from_seq(seq_clean, cap_s, swap_pair=(10, 11))
        rep_s = check_captured_output_sequence(*read_vpvocap1(cap_s), 30.0, 640, 360, min_decoded=10)
        assert not rep_s["passed"] and "SwappedOrder" in rep_s["fault_kinds"], f"swap not caught: {rep_s}"

        # 6. Blank / black frame (DecodeFailure) — R6: must NOT also be counted as DroppedFrame!
        cap_b = os.path.join(td, "blank.vpvocap")
        build_cap_from_seq(seq_clean, cap_b, blank_idx=10)
        rep_b = check_captured_output_sequence(*read_vpvocap1(cap_b), 30.0, 640, 360, min_decoded=10)
        assert not rep_b["passed"] and "DecodeFailure" in rep_b["fault_kinds"], f"blank not caught: {rep_b}"
        assert rep_b["counts"]["dropped"] == 0, f"R6 regression: unreadable blank counted as dropped: {rep_b}"

        # 7. R6: Two consecutive Mixed slots between clean frames 80..83 (simulated via 10,11 in seq)
        seq_m2 = os.path.join(td, "mixed2.vpvseq")
        write_stamped_vpvseq(seq_m2, 640, 360, 30, 1, 20, fault_mode="clean")
        cap_m2 = os.path.join(td, "mixed2.vpvocap")
        build_cap_from_seq(seq_m2, cap_m2)
        qf2, frs2 = read_vpvocap1(cap_m2)
        # Blank out frames 10 and 11 (unreadable slots between clean 9 and clean 12).
        for slot in (10, 11):
            frs2[slot] = dataclasses.replace(frs2[slot], luma=array.array("H", (0,)) * (frs2[slot].width * frs2[slot].height))
        rep_m2 = check_captured_output_sequence(qf2, frs2, 30.0, 640, 360, min_decoded=10)
        assert rep_m2["counts"]["decode_failure"] == 2, f"expected 2 decode failures: {rep_m2}"
        assert rep_m2["counts"]["dropped"] == 0, f"R6 regression: 2 unreadable slots counted as dropped: {rep_m2}"

        # 8. R4: Sync-row-only occlusion of Copy A (Copy B valid -> OkCopyB_A_Occluded; unoccluded -> FaultUnoccludedDrop)
        layout = make_stamp_layout(640, 360)
        assert layout is not None
        qf_c, frs_c = read_vpvocap1(cap_clean)
        test_fr = frs_c[5]
        luma_mod = array.array("H", test_fr.luma)
        # Corrupt ONLY the sync row (row 0) of Copy A across its full width.
        for y in range(layout.copy_a.y, layout.copy_a.y + layout.u_px):
            for x in range(layout.copy_a.x, layout.copy_a.x + layout.copy_a.w):
                luma_mod[y * test_fr.width + x] = 0
        damaged_fr = dataclasses.replace(test_fr, luma=luma_mod)
        # Negative control: NO manifest box -> MUST fail as FaultUnoccludedDrop.
        dec_unocc = decode_dual_stamp_from_output(damaged_fr, 640, 360, manifest_src_boxes=[])
        assert dec_unocc.status == "FaultUnoccludedDrop", f"R4 neg control failed: {dec_unocc.status}"
        # 8. M7 / R4 exact C++ occlusion parity: sync row >= 10% IS excused (OkCopyB_A_Occluded),
        #    while sync row < 10% (e.g. 1 of 16 data cols = 6.25%) MUST NOT be excused.
        tiny_sync_panel = Rect(layout.copy_a.x + layout.u_px, layout.copy_a.y, layout.u_px, layout.u_px)
        dec_tiny_sync = decode_dual_stamp_from_output(damaged_fr, 640, 360, manifest_src_boxes=[tiny_sync_panel])
        assert dec_tiny_sync.status == "FaultUnoccludedDrop", f"sync < 10% must NOT be excused: {dec_tiny_sync.status}"
        sync_panel = Rect(layout.copy_a.x, layout.copy_a.y, layout.copy_a.w, max(1, layout.u_px - 1))
        dec_sync_only = decode_dual_stamp_from_output(damaged_fr, 640, 360, manifest_src_boxes=[sync_panel])
        assert dec_sync_only.status == "OkCopyB_A_Occluded", f"sync >= 10% occlusion failed: {dec_sync_only.status}"
        payload_panel = Rect(layout.copy_a.x + layout.u_px, layout.copy_a.y + layout.u_px, K_DATA_COLS * layout.u_px, layout.u_px)
        dec_occ = decode_dual_stamp_from_output(damaged_fr, 640, 360, manifest_src_boxes=[payload_panel])
        assert dec_occ.status == "OkCopyB_A_Occluded", f"payload >= 10% occlusion failed: {dec_occ.status}"

        # 9. R5: Exact frame numbers recorded for frozen, dropped, mixed, late
        assert any(f.get("frame_id") == 8 for f in rep_f["faults_all"] if f["kind"] == "Frozen"), f"R5 frozen frame_id missing: {rep_f}"
        assert any(10 in (f.get("missing_frame_ids") or []) for f in rep_d["faults_all"] if f["kind"] == "DroppedFrame"), f"R5 drop frame_id missing: {rep_d}"
        assert any(f.get("inferred_frame_id") == 10 for f in rep_m["faults_all"] if f["kind"] == "MixedFrame"), f"R5 mixed inferred_frame_id missing: {rep_m}"
        assert any(f.get("frame_id") == 10 for f in rep_l["faults_all"] if f["kind"] == "LateFrame"), f"R5 late frame_id missing: {rep_l}"

        # 10. R6 combined case: 1 unreadable slot + 1 real dropped frame between clean 9 and clean 12 -> MUST report dropped == 1.
        cap_combo = os.path.join(td, "combo.vpvocap")
        build_cap_from_seq(seq_clean, cap_combo, drop_idx=11)
        qfc, frsc = read_vpvocap1(cap_combo)
        frsc[10] = dataclasses.replace(frsc[10], luma=array.array("H", (0,)) * (frsc[10].width * frsc[10].height))
        rep_combo = check_captured_output_sequence(qfc, frsc, 30.0, 640, 360, min_decoded=10)
        assert rep_combo["counts"]["decode_failure"] == 1, f"expected 1 decode failure: {rep_combo}"
        assert rep_combo["counts"]["dropped"] == 1, f"R6 combo regression (expected exactly 1 drop): {rep_combo}"
        assert any(f.get("unreadable_slots") == 1 and f.get("missing_count") == 1 for f in rep_combo["faults_all"] if f["kind"] == "DroppedFrame"), rep_combo

    print("soak_v3_stamp_live.py self-test PASSED (clean + frozen/dropped/mixed/late/swapped/blank + R4/R5/R6/combo verified)")
    return 0


if __name__ == "__main__":
    raise SystemExit(_self_test())
