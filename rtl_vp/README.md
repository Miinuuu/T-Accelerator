# Protected RTL Package

[`t_accel_core.vp`](t_accel_core.vp) packages the full accelerator RTL as a single encrypted IEEE 1735-2014 V2 (`Vivado 2024.2`, `AES128-CBC`) file with **simulation-only** rights. Comments are stripped and internal module names are obfuscated.

[`files.f`](files.f) lists the encrypted source relative to the repository root, [`manifest.json`](manifest.json) records package metadata, and [`lut/`](lut/) provides the FP16 SiLU and reciprocal-sqrt initialization tables (`.mem`).

Synthesis, probing, schematic visibility, modification, netlist export, configuration visibility, and bitstream generation are disabled. Run `make sim` from the repository root (requires Vivado **2024.2** and Python 3).
