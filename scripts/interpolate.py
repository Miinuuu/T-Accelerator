#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Run 4K frame interpolation on an AMD Alveo U200 running T-Accelerator.

Drives a persistent ``sw/t_accel_fi`` session over stdin/stdout with a
pre-compiled ``t_accelerator.fi_kit.v1`` package. Only generic image
pre-/post-processing (resize, luma, packing, warp, blend) runs on the host.

Usage:
    python3 scripts/interpolate.py \\
        --xclbin t_accel_hw.xclbin --kit t_accel_fi_4k_kit \\
        --i0 before.png --i1 after.png -o interpolated.png
"""

from __future__ import annotations

import argparse
import json
import subprocess
import sys
import tempfile
import time
from pathlib import Path

import numpy as np
from PIL import Image

F32 = np.float32
SURFACE = 64
HEAD_LANES = 16
MAX_DY_HALF = 30.0
LUMA = (77.0, 150.0, 29.0)
SHUFFLE = 4
BF16 = np.dtype("<u2")


def bf16_to_f32(words: np.ndarray) -> np.ndarray:
    """Convert raw little-endian bfloat16 words (uint16) to float32."""
    return (words.astype(np.uint32) << 16).view(np.float32)


def resize_taps(n_in: int, n_out: int):
    """Bilinear taps matching align_corners=False without antialias."""
    scale = F32(n_in) / F32(n_out)
    src = scale * (np.arange(n_out, dtype=F32) + F32(0.5)) - F32(0.5)
    src = np.maximum(src, F32(0.0))
    i0 = src.astype(np.int64)
    l1 = src - i0.astype(F32)
    l0 = F32(1.0) - l1
    i1 = np.minimum(i0 + 1, n_in - 1)
    return i0, i1, l0, l1


def resize(x: np.ndarray, out_h: int, out_w: int) -> np.ndarray:
    """Bilinear resize (C, H, W) float32 -> (C, out_h, out_w)."""
    y0, y1, ly0, ly1 = resize_taps(x.shape[1], out_h)
    x0, x1, lx0, lx1 = resize_taps(x.shape[2], out_w)
    top = lx0 * x[:, y0][:, :, x0] + lx1 * x[:, y0][:, :, x1]
    bottom = lx0 * x[:, y1][:, :, x0] + lx1 * x[:, y1][:, :, x1]
    return (ly0[:, None] * top + ly1[:, None] * bottom).astype(F32)


def _warp_taps(n: int, base: np.ndarray, flow: np.ndarray):
    pos = np.clip(base.astype(F32) + flow, F32(0.0), F32(n - 1))
    i0 = np.floor(pos).astype(np.int64)
    l1 = pos - i0.astype(F32)
    l0 = F32(1.0) - l1
    i1 = np.minimum(i0 + 1, n - 1)
    return i0, i1, l0, l1


def warp(img: np.ndarray, fx: np.ndarray, fy: np.ndarray) -> np.ndarray:
    """Border-clamped backward bilinear warp of (H, W) or (H, W, C)."""
    h, w = fx.shape
    ys, xs = np.meshgrid(np.arange(h), np.arange(w), indexing="ij")
    x0, x1, lx0, lx1 = _warp_taps(w, xs, fx)
    y0, y1, ly0, ly1 = _warp_taps(h, ys, fy)
    v = img.astype(F32)
    if v.ndim == 3:
        lx0, lx1, ly0, ly1 = (a[..., None] for a in (lx0, lx1, ly0, ly1))
    top = lx0 * v[y0, x0] + lx1 * v[y0, x1]
    bottom = lx0 * v[y1, x0] + lx1 * v[y1, x1]
    return (ly0 * top + ly1 * bottom).astype(F32)


def luma(rgb: np.ndarray) -> np.ndarray:
    """BT.601 luma from (3, H, W) float32 in [0, 1] -> (H, W)."""
    r, g, b = (F32(c) for c in LUMA)
    return ((r * rgb[0] + g * rgb[1]) + b * rgb[2]) * F32(1.0 / 256.0)


def pixel_shuffle(x: np.ndarray, r: int = SHUFFLE) -> np.ndarray:
    c, h, w = x.shape
    out = x.reshape(c // (r * r), r, r, h, w).transpose(0, 3, 1, 4, 2)
    return out.reshape(c // (r * r), h * r, w * r)


def quantize(x: np.ndarray, scale: float, unsigned: bool = False) -> np.ndarray:
    lo, hi = (0, 255) if unsigned else (-128, 127)
    q = np.clip(x.astype(F32) / F32(scale), F32(lo), F32(hi))
    return np.rint(q).astype(np.int16)


def im2col(q: np.ndarray, pad_code: int, stride: int = 1) -> np.ndarray:
    c, h, w = q.shape
    padded = np.full((c, h + 2, w + 2), pad_code, dtype=q.dtype)
    padded[:, 1:-1, 1:-1] = q
    oh, ow = (h - 1) // stride + 1, (w - 1) // stride + 1
    out = np.empty((c, 3, 3, oh, ow), dtype=q.dtype)
    for r in range(3):
        for s in range(3):
            out[:, r, s] = padded[
                :,
                r : r + stride * (oh - 1) + 1 : stride,
                s : s + stride * (ow - 1) + 1 : stride,
            ]
    return out.reshape(c * 9, oh, ow)


def pack(stored: np.ndarray) -> np.ndarray:
    c, h, w = stored.shape
    surfaces = -(-c // SURFACE)
    out = np.zeros((surfaces * SURFACE, h, w), dtype=np.int8)
    out[:c] = stored
    return np.ascontiguousarray(
        out.reshape(surfaces, SURFACE, h, w).transpose(0, 2, 3, 1)
    ).reshape(-1)


def pack_h3tap(q: np.ndarray, pad_code: int = 0) -> np.ndarray:
    c, h, w = q.shape
    if 3 * c > SURFACE:
        raise ValueError(f"pack_h3tap requires 3 * C <= {SURFACE}, got C={c}")
    line = int(w) | 1
    padded_x = np.full((c, h, w + 2), pad_code, dtype=np.int8)
    padded_x[:, :, 1:-1] = q.astype(np.int8)
    out = np.zeros((h + 2, line, SURFACE), dtype=np.int8)
    if pad_code:
        out[:, :w, : 3 * c] = np.int8(pad_code)
    for s in range(3):
        out[1 : h + 1, :w, s : 3 * c : 3] = padded_x[:, :, s : s + w].transpose(1, 2, 0)
    return np.ascontiguousarray(out).reshape(-1)


def head_channels(raw: np.ndarray, h: int, w: int) -> np.ndarray:
    return np.ascontiguousarray(bf16_to_f32(raw)[:, :5].T).reshape(5, h, w)


def fused_channels(tokens: np.ndarray) -> np.ndarray:
    f, h, w, d = tokens.shape
    return np.ascontiguousarray(bf16_to_f32(tokens).transpose(0, 3, 1, 2)).reshape(
        f * d, h, w
    )


def upscale_flow(flow: np.ndarray, mask: np.ndarray, out_h: int, out_w: int):
    h, w = flow.shape[1:]
    sx, sy = F32(out_w / w), F32(out_h / h)
    up = resize(flow, out_h, out_w)
    up *= np.array([sx, sy, sx, sy], dtype=F32)[:, None, None]
    return up, resize(mask, out_h, out_w)


def h0(frame: np.ndarray, height: int, width: int, scale_img: float):
    rgb = frame.transpose(2, 0, 1).astype(F32) * F32(1.0 / 255.0)
    lr = np.clip(resize(rgb, height, width), F32(0.0), F32(1.0))
    q = quantize(lr, scale_img, unsigned=True)
    stored = (im2col(q, 0, stride=2) - 128).astype(np.int8)
    return luma(lr), pack(stored)


def h1(fused16: np.ndarray, luma_pair: np.ndarray, scale_coarse: float, layout: str):
    x_q = pixel_shuffle(fused_channels(fused16))
    y_q = resize(luma_pair, *x_q.shape[1:])
    q = quantize(np.concatenate((x_q, y_q)), scale_coarse).astype(np.int8)
    if layout == "h3tap":
        return pack_h3tap(q, 0)
    if layout == "im2col":
        return pack(im2col(q, 0).astype(np.int8))
    raise ValueError(f"unsupported conv0_layout: {layout!r}")


def h2(
    fused8: np.ndarray,
    coarse_raw: np.ndarray,
    luma_pair: np.ndarray,
    scale_refine: float,
    layout: str,
    max_dy: float = MAX_DY_HALF,
):
    x_h = pixel_shuffle(fused_channels(fused8))
    hh, wh = x_h.shape[1:]
    raw = head_channels(coarse_raw, hh // 2, wh // 2)
    flow0, mask0 = upscale_flow(raw[:4], raw[4:5], hh, wh)
    y_h = resize(luma_pair, hh, wh)
    lim = F32(max_dy)
    wy0 = warp(y_h[0], flow0[0], np.clip(flow0[1], -lim, lim))
    wy1 = warp(y_h[1], flow0[2], np.clip(flow0[3], -lim, lim))
    stack = np.concatenate((x_h, y_h, wy0[None], wy1[None], mask0, flow0))
    q = quantize(stack, scale_refine).astype(np.int8)
    if layout == "h3tap":
        return pack_h3tap(q, 0), flow0, mask0
    if layout == "im2col":
        return pack(im2col(q, 0).astype(np.int8)), flow0, mask0
    raise ValueError(f"unsupported conv0_layout: {layout!r}")


def h3(
    frame0: np.ndarray,
    frame1: np.ndarray,
    refine_raw: np.ndarray,
    flow0: np.ndarray,
    mask0: np.ndarray,
) -> np.ndarray:
    hh, wh = flow0.shape[1:]
    raw = head_channels(refine_raw, hh, wh)
    flow = flow0 + raw[:4]
    mask = mask0 + raw[4:5]
    out_h, out_w = frame0.shape[:2]
    up, m = upscale_flow(flow, mask, out_h, out_w)
    w0 = warp(frame0, up[0], up[1])
    w1 = warp(frame1, up[2], up[3])
    a = (F32(1.0) / (F32(1.0) + np.exp(-m[0])))[..., None]
    pred = np.clip(w0 * a + w1 * (F32(1.0) - a), F32(0.0), F32(255.0))
    return np.floor(pred + F32(0.5)).astype(np.uint8)


def psnr(a: np.ndarray, b: np.ndarray) -> float:
    mse = float(((a.astype(np.float32) - b.astype(np.float32)) ** 2).mean())
    if mse == 0.0:
        return float("inf")
    return 10.0 * float(np.log10((255.0 * 255.0) / mse))


class RunnerSession:
    """Thin line-protocol client for ``sw/t_accel_fi``."""

    def __init__(self, cmd: list[str]):
        self.proc = subprocess.Popen(
            cmd,
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            text=True,
            bufsize=1,
        )
        assert self.proc.stdin is not None and self.proc.stdout is not None
        ready = self.proc.stdout.readline().strip()
        if ready != "READY":
            rc = self.proc.poll()
            raise RuntimeError(f"runner did not emit READY (got {ready!r}, rc={rc})")

    def _send(self, line: str) -> str:
        assert self.proc.stdin is not None and self.proc.stdout is not None
        self.proc.stdin.write(line + "\n")
        self.proc.stdin.flush()
        reply = self.proc.stdout.readline().strip()
        if not reply.startswith("OK"):
            raise RuntimeError(f"runner error on {line!r}: {reply!r}")
        return reply

    def write_tensor(self, name: str, path: Path) -> None:
        self._send(f"WRITE {name} {path}")

    def run(self) -> float:
        reply = self._send("RUN")
        parts = reply.split()
        return float(parts[1]) if len(parts) > 1 else 0.0

    def read_tensor(self, name: str, path: Path) -> None:
        self._send(f"READ {name} {path}")

    def close(self) -> None:
        if self.proc.poll() is None:
            try:
                self._send("QUIT")
            finally:
                self.proc.wait(timeout=10)


def main() -> int:
    parser = argparse.ArgumentParser(description="Interpolate two images on Alveo U200.")
    parser.add_argument("--xclbin", type=Path, required=True)
    parser.add_argument("--kit", type=Path, required=True)
    parser.add_argument("--i0", type=Path, required=True, help="First input image (before)")
    parser.add_argument("--i1", type=Path, required=True, help="Second input image (after)")
    parser.add_argument("-o", "--output", type=Path, required=True, help="Output PNG path")
    parser.add_argument(
        "--runner",
        type=Path,
        default=Path(__file__).resolve().parents[1] / "sw" / "t_accel_fi",
    )
    parser.add_argument("--device-bdf", default="")
    parser.add_argument("--kernel", default="")
    parser.add_argument("--instance", default="")
    parser.add_argument("--gt", type=Path, default=None, help="Optional ground-truth image for PSNR")
    args = parser.parse_args()

    meta = json.loads((args.kit / "fi_kit.json").read_text())
    if meta.get("schema") != "t_accelerator.fi_kit.v1":
        raise SystemExit(f"Unsupported kit schema: {meta.get('schema')!r}")
    H, W = (int(v) for v in meta["internal"])
    dim_8 = int(meta["dim_8"])
    dim_16 = int(meta["dim_16"])
    scales = meta["scales"]
    layout = str(meta["conv0_layout"])

    frame0 = np.asarray(Image.open(args.i0).convert("RGB"), dtype=np.uint8)
    frame1 = np.asarray(Image.open(args.i1).convert("RGB"), dtype=np.uint8)
    if frame0.shape != frame1.shape:
        raise SystemExit(f"Input shape mismatch: {frame0.shape} vs {frame1.shape}")

    cmd = [
        str(args.runner),
        "--xclbin", str(args.xclbin),
        "--kit", str(args.kit),
    ]
    if args.device_bdf:
        cmd += ["--device-bdf", args.device_bdf]
    if args.kernel:
        cmd += ["--kernel", args.kernel]
    if args.instance:
        cmd += ["--instance", args.instance]

    t_wall0 = time.perf_counter()
    with tempfile.TemporaryDirectory(prefix="t_accel_fi_") as tmp:
        td = Path(tmp)
        enc0_path = td / "enc0.bin"
        c_in_path = td / "coarse_in.bin"
        r_in_path = td / "refine_in.bin"
        f8_path = td / "fused_8.bin"
        f16_path = td / "fused_16.bin"
        c_out_path = td / "coarse_head.bin"
        r_out_path = td / "refine_head.bin"

        y0, enc0_0 = h0(frame0, H, W, float(scales["image"]))
        y1, enc0_1 = h0(frame1, H, W, float(scales["image"]))
        luma_pair = np.stack((y0, y1))

        runner = RunnerSession(cmd)
        try:
            # Slot 0: encode frame 0 and roll its features into the previous-frame slot.
            enc0_0.tofile(enc0_path)
            runner.write_tensor("enc0", enc0_path)
            slot0_ms = runner.run()

            # Slot 1: encode frame 1 against rolled frame 0 features.
            enc0_1.tofile(enc0_path)
            runner.write_tensor("enc0", enc0_path)
            slot1_ms = runner.run()
            runner.read_tensor("fused_8", f8_path)
            runner.read_tensor("fused_16", f16_path)

            fused_8 = np.fromfile(f8_path, dtype=BF16).reshape(2, H // 8, W // 8, dim_8)
            fused_16 = np.fromfile(f16_path, dtype=BF16).reshape(2, H // 16, W // 16, dim_16)

            # Slot 2: coarse decoder.
            coarse_in = h1(fused_16, luma_pair, float(scales["coarse"]), layout)
            coarse_in.tofile(c_in_path)
            runner.write_tensor("coarse.conv0", c_in_path)
            slot2_ms = runner.run()
            runner.read_tensor("coarse.head", c_out_path)
            coarse_raw = np.fromfile(c_out_path, dtype=BF16).reshape(-1, HEAD_LANES)

            # Slot 3: refine decoder.
            refine_in, flow0, mask0 = h2(
                fused_8, coarse_raw, luma_pair, float(scales["refine"]), layout
            )
            refine_in.tofile(r_in_path)
            runner.write_tensor("refine.conv0", r_in_path)
            slot3_ms = runner.run()
            runner.read_tensor("refine.head", r_out_path)
            refine_raw = np.fromfile(r_out_path, dtype=BF16).reshape(-1, HEAD_LANES)
        finally:
            runner.close()

    mid = h3(frame0, frame1, refine_raw, flow0, mask0)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    Image.fromarray(mid).save(args.output, format="PNG")
    wall_s = time.perf_counter() - t_wall0

    msg = (
        f"Interpolated {frame0.shape[1]}x{frame0.shape[0]} -> {args.output} "
        f"(device slots ms: {slot0_ms:.2f}, {slot1_ms:.2f}, {slot2_ms:.2f}, {slot3_ms:.2f}; "
        f"steady={slot1_ms:.2f} ms, total={wall_s:.2f} s)"
    )
    if args.gt is not None:
        gt = np.asarray(Image.open(args.gt).convert("RGB"), dtype=np.uint8)
        blend = np.clip(0.5 * frame0.astype(F32) + 0.5 * frame1.astype(F32), 0, 255).astype(np.uint8)
        p_out = psnr(mid, gt)
        p_bld = psnr(blend, gt)
        msg += f" | PSNR={p_out:.2f} dB (50/50 blend {p_bld:.2f} dB, {p_out - p_bld:+.2f} dB)"
    print(msg)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
