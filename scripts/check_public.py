#!/usr/bin/env python3
"""Check the protected RTL package and repository hygiene before sharing or running."""
import json
from pathlib import Path
import re
import subprocess

ROOT = Path(__file__).resolve().parents[1]
REQUIRED_CONTROLS = (
    'xilinx_configuration_visible = "false"',
    'xilinx_enable_modification = "false"',
    'xilinx_enable_probing = "false"',
    'xilinx_enable_netlist_export = "false"',
    'xilinx_enable_bitstream = "false"',
    'xilinx_schematic_visibility = "false"',
    'decryption = (xilinx_activity==simulation) ? "true" : "false"',
    'decryption = (activity==simulation) ? "true" : "false"',
)
FORBIDDEN_SUFFIXES = {
    ".v", ".vh", ".vhd", ".vhdl", ".lic", ".dcp", ".edf", ".edn",
    ".bit", ".xo", ".xclbin", ".rpt", ".log", ".jou", ".pb",
}
# Reject absolute local paths and internal product names outside encrypted base64 blocks.
PATH_LEAK_PAT = re.compile(rb"/(?:home|data[0-9]*|root|users)/", re.I)
NAME_LEAK_PAT = re.compile(b"".join((b"ti", b"accel")), re.I)


def check_text_leaks(rel: str, data: bytes) -> None:
    if rel == "scripts/check_public.py":
        return
    if PATH_LEAK_PAT.search(data):
        raise ValueError(f"Absolute local path found in {rel}")
    if NAME_LEAK_PAT.search(data):
        raise ValueError(f"Internal name found in {rel}")


def check() -> None:
    vp_root = ROOT / "rtl_vp"
    manifest = json.loads((vp_root / "manifest.json").read_text())
    listed = [line.strip() for line in (vp_root / "files.f").read_text().splitlines() if line.strip()]
    actual = {p.relative_to(ROOT).as_posix() for p in vp_root.rglob("*.vp")}

    expected_count = manifest.get("encrypted_file_count")
    if expected_count != 1 or manifest.get("header_count") != 5 or manifest.get("module_count") != 158:
        raise ValueError("Unexpected encrypted file counts in rtl_vp/manifest.json")
    if len(actual) != expected_count or len(listed) != expected_count or set(listed) != actual:
        raise ValueError("rtl_vp/files.f does not match the encrypted .vp file on disk")

    lut_listed = manifest.get("lut_files", [])
    lut_actual = {p.relative_to(ROOT).as_posix() for p in vp_root.rglob("*.mem")}
    if set(lut_listed) != lut_actual:
        raise ValueError("rtl_vp/lut/*.mem does not match manifest.json")

    for path in vp_root.rglob("*"):
        if not path.is_file():
            continue
        rel = path.relative_to(ROOT).as_posix()
        check_text_leaks(rel, rel.encode())
        if path.suffix.lower() in FORBIDDEN_SUFFIXES or path.suffix.lower() == ".sv":
            raise ValueError(f"Plaintext/generated artifact inside rtl_vp/: {rel}")
        if path.suffix.lower() == ".vp":
            text = path.read_text()
            if "begin_protected" not in text or "data_block" not in text or "end_protected" not in text:
                raise ValueError(f"File is not fully protected: {rel}")
            if re.search(r"^\s*(module|localparam|`define)\s", text, re.M):
                raise ValueError(f"Plaintext HDL found in {rel}")
            for control in REQUIRED_CONTROLS:
                if control not in text:
                    raise ValueError(f"Missing access restriction in {rel}: {control}")
            if text.split("end_protected")[-1].strip():
                raise ValueError(f"Unexpected trailing text after end_protected in {rel}")
            pragma_lines = "\n".join(l for l in text.splitlines() if l.startswith("`pragma protect"))
            check_text_leaks(rel, pragma_lines.encode())
        else:
            check_text_leaks(rel, path.read_bytes())

    for folder in ("scripts", "sim"):
        base = ROOT / folder
        if not base.exists():
            continue
        for path in base.rglob("*"):
            if not path.is_file():
                continue
            rel = path.relative_to(ROOT).as_posix()
            check_text_leaks(rel, rel.encode())
            if path.suffix.lower() in FORBIDDEN_SUFFIXES:
                raise ValueError(f"Private/generated artifact in {folder}/: {rel}")
            if path.suffix.lower() in (".py", ".sv", ".md", ".json", ".f", ""):
                check_text_leaks(rel, path.read_bytes())

    for top_file in ("README.md", "Makefile", "sw/t_accel_runner.cpp", "sw/t_accel_fi.cpp"):
        p = ROOT / top_file
        if p.is_file():
            check_text_leaks(top_file, p.read_bytes())

    tracked = subprocess.run(
        ["git", "-C", str(ROOT), "ls-files", "-z"],
        capture_output=True,
        check=True,
    ).stdout.decode().split("\0")
    for rel in filter(None, tracked):
        if rel.startswith("rtl/") or Path(rel).suffix.lower() in FORBIDDEN_SUFFIXES:
            raise ValueError(f"Tracked private/generated artifact: {rel}")
        if Path(rel).suffix.lower() == ".sv" and not rel.startswith("sim/tb/"):
            raise ValueError(f"Tracked SystemVerilog outside sim/tb/: {rel}")

    print(
        f"PASS: {expected_count} encrypted file (5 headers, {manifest['module_count']} modules, obfuscated); "
        f"strict simulation-only rights; no private artifacts"
    )


if __name__ == "__main__":
    try:
        check()
    except (OSError, ValueError, KeyError, subprocess.CalledProcessError) as error:
        raise SystemExit(f"FAIL: {error}")
