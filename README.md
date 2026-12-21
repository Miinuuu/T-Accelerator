# T-Accelerator

Hardware-accelerated speculative decoding on an AMD Alveo U200. The target model runs on the CPU and the drafter runs on the FPGA.

> Pre-built binaries, demo runner, and simulation-only encrypted RTL in [`rtl_vp/`](rtl_vp/) (plaintext RTL source is not included).

## Demos

All demos replay measured Alveo U200 runs (300 MHz) at real time.

| Demo | Baseline (CPU) | T-Accelerator (CPU + U200) | Speedup |
|---|---:|---:|---:|
| Qwen3-4B, coding chat (Turn 1 / 2) | 13.9 / 13.8 tok/s | 65.5 / 94.6 tok/s | **3.8× / 5.9×** |
| Qwen3-4B, 64 prompts | 13.9 tok/s | 33.5 tok/s | **2.4×** |
| Shared-DRAM contention | 30.3 → 71.7 ms/round | 30.3 ms/round | Constant latency |

![Live two-turn speculative chat demo: CPU baseline vs. T-Accelerator on Alveo U200](fig/demo_chat.gif)

![Target only vs. T-Accelerator on a GSM8K prompt](fig/demo_speedup.gif)

![Shared-DRAM contention with and without reservation](fig/demo_contention.gif)

## Architecture

![Architecture: host, on-chip command path, streaming datapath and memory](fig/arch.png)

The host writes fixed-workload bundles into dual command rings (`S0`/`S1`) in host memory. The on-chip sequencer fetches both rings and preloads engine descriptor banks (`D0`/`D1`) concurrently, removing per-launch MMIO overhead.

## Implementation

- **FPGA (Alveo U200, 300 MHz):** 375K LUT · 421K FF · 697 BRAM · 640 URAM · 1,418 DSP (kernel only; full breakdown in [`results/`](results)).
- **ASIC (7 nm ASAP7, 1 GHz):** 0.88 mm² logic area · 2.26 W logic power (post-route, excluding SRAM macros).

![Vivado elaborated design of the streaming datapath](fig/vivado_rtl_datapath.png)

![Vivado elaborated design of the memory interconnect and its clients](fig/vivado_rtl_memory.png)

![Physical implementation: (a) routed 7 nm ASAP7 die layout and (b) Alveo U200 card and FPGA layout](fig/impl_layout.png)

## Quickstart

Download release binaries from **GitHub Releases** into `release_assets/`:
- `t_accel_hw.xclbin` — Alveo U200 bitstream
- `dflash_b16_1round.tar.gz` — 1-round DFlash-b16 benchmark kit
- `t_accel_hw_emu.xclbin`, `emconfig.json` — pre-built `hw_emu` image (no board required)

### Build runner

Requires Linux, `g++` (C++17), and AMD XRT.

```sh
source /opt/xilinx/xrt/setup.sh
make -C sw
```

### Run on Alveo U200

Requires shell `xilinx_u200_gen3x16_xdma_2_202110_1` with 256 MB host memory enabled (once per boot):

```sh
sudo bash -c 'source /opt/xilinx/xrt/setup.sh && xrt-smi configure --host-mem -d <BDF> -s 256M ENABLE'
```

```sh
# Quick self-test
./sw/t_accel_runner --xclbin release_assets/t_accel_hw.xclbin --kit kits/attention_selftest

# Full 1-round DFlash-b16 draft benchmark (~28 ms/round, bit-exact)
tar -xzf release_assets/dflash_b16_1round.tar.gz -C kits/
./sw/t_accel_runner --xclbin release_assets/t_accel_hw.xclbin --kit kits/dflash_b16_1round --warmup 2 --iterations 10
```

### Run without a board (`hw_emu`)

Requires Linux with Vivado/Vitis **2024.2** and XRT (functionally exact; not cycle-accurate for DDR).

```sh
source /path/to/Xilinx/Vivado/2024.2/settings64.sh
source /opt/xilinx/xrt/setup.sh
env -u EMULATION_SOCKETID EMCONFIG_PATH="$PWD/release_assets" XCL_EMULATION_MODE=hw_emu \
  ./sw/t_accel_runner --xclbin release_assets/t_accel_hw_emu.xclbin --kit kits/attention_selftest --verbose
```

### RTL simulation (XSim)

Requires Linux with Vivado **2024.2** and Python 3. [`rtl_vp/t_accel_core.vp`](rtl_vp/t_accel_core.vp) packages the RTL as a single encrypted IEEE 1735-2014 V2 file with internal module names obfuscated and simulation-only rights (synthesis, probing, schematic visibility, modification, netlist export, and bitstream generation disabled).

```sh
source /path/to/Xilinx/Vivado/2024.2/settings64.sh
make sim        # full bit-exact attention_selftest (12 segments, 20 outputs)
make sim-smoke  # fast reset and AXI-Lite CSR smoke test
```

`make sim` verifies package integrity, runs the entire 1-stream `kits/attention_selftest` ring kit (preamble, command rings, `CALL`, and `m01_axi`/`mhost_axi` memory models) on the encrypted RTL in XSim, and checks all 20 poisoned output regions (2,128 bytes) byte-for-byte.

## Layout

| Path | Contents |
|---|---|
| `rtl_vp/` | Encrypted RTL (`.vp`), compile list, manifest, and XDA LUT `.mem` tables |
| `sim/` | XSim runner, AXI memory model, `attention_selftest` TB, and CSR smoke TB |
| `scripts/` | Public package and encryption-rights checker |
| `sw/` | Standalone C++17 + XRT runner |
| `kits/attention_selftest/` | Compact 1-stream verification kit |
| `results/` | FPGA and ASIC summary CSVs |
| `fig/` | Demo GIFs, diagrams, and layouts |
