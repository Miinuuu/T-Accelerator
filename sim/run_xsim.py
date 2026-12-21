#!/usr/bin/env python3
"""Run encrypted T-Accelerator simulations with Vivado XSim.

Modes:
  attention (default): full end-to-end kits/attention_selftest ring kit,
                       verifying all 20 output tensors byte-for-byte.
  smoke:               fast reset, idle bus/interrupt, and AXI-Lite CSR check.
"""
import argparse
import json
from pathlib import Path
import re
import shutil
import struct
import subprocess

ROOT = Path(__file__).resolve().parents[1]
DDR_MEM_BYTES = 262144
DDR_BASE = 0x1000_0000
BEAT_BYTES = 64


def apply_relocs(words: list[int], reloc_path: Path, reloc_count: int, ddr_base: int) -> list[int]:
    if reloc_count == 0:
        return words
    raw = reloc_path.read_bytes()
    if len(raw) != reloc_count * 16:
        raise RuntimeError(f"Reloc file size mismatch: {reloc_path}")
    out = list(words)
    for i in range(reloc_count):
        word_idx, flags, offset = struct.unpack_from("<IIQ", raw, i * 16)
        if word_idx >= len(out):
            raise RuntimeError(f"Reloc word index out of range in {reloc_path}")
        shift = flags >> 1
        is_high = (flags & 1) != 0
        shifted = (ddr_base + offset) >> shift
        imm = (shifted >> 32) & 0xFFFFFFFF if is_high else shifted & 0xFFFFFFFF
        out[word_idx] = (out[word_idx] & 0xFFFFFFFF) | (imm << 32)
    return out


def export_attention_kit(kit_dir: Path, out_dir: Path) -> tuple[int, int, list[int]]:
    kit = json.loads((kit_dir / "kit.json").read_text())
    if kit.get("schema") != "t_accelerator.ring_kit.v1" or kit.get("streams") != 1:
        raise RuntimeError(f"Unsupported kit for XSim selftest: {kit_dir}")
    ddr_bytes = int(kit["ddr_bytes"])
    if ddr_bytes > DDR_MEM_BYTES:
        raise RuntimeError(f"Kit DDR size {ddr_bytes} exceeds TB model {DDR_MEM_BYTES}")

    ddr_img = bytearray(DDR_MEM_BYTES)
    img_info = kit["ddr_image"]
    raw_ddr = (kit_dir / img_info["file"]).read_bytes()
    if len(raw_ddr) != int(img_info["bytes"]):
        raise RuntimeError("ddr_image size mismatch")
    ddr_img[:len(raw_ddr)] = raw_ddr

    # Poison every checked output region so stale bytes cannot false-pass.
    poison = int(kit.get("poison", 0xA5))
    expect_bytes: list[int] = []
    check_lines: list[str] = []
    for ck in kit["checks"]:
        off = int(ck["offset"])
        size = int(ck["bytes"])
        exp = (kit_dir / ck["file"]).read_bytes()
        if len(exp) != size:
            raise RuntimeError(f"Expect file size mismatch: {ck['name']}")
        if ck.get("poison", True):
            ddr_img[off:off + size] = bytes([poison]) * size
        check_lines.append(f"{off} {size} {ck['name']}")
        expect_bytes.extend(exp)

    # Write 512-bit little-endian beats as 128-char big-endian hex literals.
    num_beats = DDR_MEM_BYTES // BEAT_BYTES
    ddr_lines = [
        ddr_img[i * BEAT_BYTES:(i + 1) * BEAT_BYTES][::-1].hex()
        for i in range(num_beats)
    ]
    (out_dir / "ddr_init.hex").write_text("\n".join(ddr_lines) + "\n")

    preamble_lines: list[str] = []
    for entry in kit["preamble"]:
        kind = entry[0]
        if kind == "w":
            preamble_lines.append(f"0 {int(entry[1]):04x} 00000000 {int(entry[2]):08x}")
        elif kind == "p":
            preamble_lines.append(f"1 {int(entry[1]):04x} {int(entry[2]):08x} {int(entry[3]):08x}")
        else:
            raise RuntimeError(f"Unknown preamble op: {entry}")
    (out_dir / "preamble.txt").write_text("\n".join(preamble_lines) + "\n")

    seg_lens: list[int] = []
    seg_words: list[int] = []
    for seg in kit["segments"]:
        n0 = int(seg["s0_words"])
        raw_s0 = (kit_dir / seg["s0_file"]).read_bytes()
        if len(raw_s0) != n0 * 8:
            raise RuntimeError(f"Segment size mismatch: {seg['s0_file']}")
        words = list(struct.unpack(f"<{n0}Q", raw_s0))
        reloc_count = int(seg.get("s0_reloc_count", 0))
        if reloc_count > 0:
            words = apply_relocs(words, kit_dir / seg["s0_reloc_file"], reloc_count, DDR_BASE)
        seg_lens.append(n0)
        seg_words.extend(words)

    (out_dir / "seg_lens.txt").write_text(
        f"{len(seg_lens)}\n" + "\n".join(str(x) for x in seg_lens) + "\n"
    )
    (out_dir / "seg_words.hex").write_text(
        "\n".join(f"{w:016x}" for w in seg_words) + "\n"
    )
    (out_dir / "checks.txt").write_text("\n".join(check_lines) + "\n")
    (out_dir / "expect_bytes.hex").write_text(
        "\n".join(f"{b:02x}" for b in expect_bytes) + "\n"
    )
    return len(seg_lens), len(kit["checks"]), expect_bytes


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mode", choices=("attention", "smoke"), default="attention")
    parser.add_argument("--output", type=Path, default=None)
    args = parser.parse_args()

    out_default = ROOT / ("build/public_xsim" if args.mode == "attention" else "build/public_xsim_smoke")
    output = (args.output or out_default).resolve()

    vp_root = ROOT / "rtl_vp"
    sources = [ROOT / line.strip() for line in (vp_root / "files.f").read_text().splitlines() if line.strip()]
    for src in sources:
        txt = src.read_text()
        if "data_block" not in txt or re.search(r"^\s*module\s", txt, re.M):
            raise RuntimeError(f"Expected fully encrypted RTL: {src}")

    tools = {}
    for name in ("xvlog", "xelab", "xsim"):
        tools[name] = shutil.which(name)
        if not tools[name]:
            raise RuntimeError(f"Missing {name}; source Vivado 2024.2 settings64.sh first")

    if output.exists():
        shutil.rmtree(output)
    output.mkdir(parents=True)

    for lut in (vp_root / "lut").glob("*.mem"):
        shutil.copy2(lut, output / lut.name)

    filelist = output / "sources.f"
    filelist.write_text("\n".join(str(s) for s in sources) + "\n")

    if args.mode == "attention":
        kit_dir = ROOT / "kits/attention_selftest"
        num_segs, num_checks, expect_bytes = export_attention_kit(kit_dir, output)
        benches = [ROOT / "sim/tb/axi_mem_model.sv", ROOT / "sim/tb/t_accel_selftest_tb.sv"]
        top_module = "t_accel_selftest_tb"
        snapshot = "t_accel_selftest"
        pass_marker = "T_ACCEL_SELFTEST_SIM_PASS"
    else:
        num_segs, num_checks, expect_bytes = 0, 0, []
        benches = [ROOT / "sim/tb/t_accel_public_tb.sv"]
        top_module = "t_accel_public_tb"
        snapshot = "t_accel_public"
        pass_marker = "T_ACCEL_PUBLIC_SIM_PASS"

    commands = [
        [tools["xvlog"], "--sv", "-d", "SIMULATION", "-f", str(filelist)],
        [tools["xvlog"], "--sv", *map(str, benches)],
        [
            tools["xelab"], f"work.{top_module}",
            "-s", snapshot,
            "-debug", "off",
            "-L", "xpm",
            "-L", "unisims_ver",
        ],
        [tools["xsim"], snapshot, "-runall"],
    ]

    for idx, cmd in enumerate(commands):
        log = output / f"step_{idx}.log"
        print(f"Running {Path(cmd[0]).name} (log: {log})", flush=True)
        with log.open("w") as stream:
            res = subprocess.run(cmd, cwd=output, stdout=stream, stderr=subprocess.STDOUT)
        if res.returncode != 0:
            raise RuntimeError(f"Command failed (rc={res.returncode}); see {log}")

    sim_log = (output / "step_3.log").read_text()
    if pass_marker not in sim_log or re.search(r"(?im)^\s*(Fatal:|FATAL:|ERROR:)", sim_log):
        raise RuntimeError(f"Simulation did not pass cleanly; see {output / 'step_3.log'}")

    if args.mode == "attention":
        actual_hex = (output / "actual_bytes.hex").read_text().split()
        actual_bytes = [int(x, 16) for x in actual_hex]
        if actual_bytes != expect_bytes:
            raise RuntimeError("Output bytes differ from kits/attention_selftest/expect/")
        report = {
            "result": "PASS",
            "mode": "attention",
            "kit": "kits/attention_selftest",
            "simulator": "Vivado XSim",
            "encrypted_file_count": len(sources),
            "segments": num_segs,
            "checked_regions": num_checks,
            "checked_bytes": len(expect_bytes),
            "scope": "Full end-to-end 1-stream attention_selftest ring kit on encrypted RTL (bit-exact)",
        }
    else:
        report = {
            "result": "PASS",
            "mode": "smoke",
            "simulator": "Vivado XSim",
            "encrypted_file_count": len(sources),
            "scope": "Black-box reset, idle bus/interrupt, and AXI-Lite control/sequencer CSR smoke test",
        }

    (output / "validation.json").write_text(json.dumps(report, indent=2) + "\n")
    print(json.dumps(report, indent=2))


if __name__ == "__main__":
    main()
