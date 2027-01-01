# T-Accelerator

Hardware accelerator for neural inference on an AMD Alveo U200 (300 MHz).

> Demo package with a standalone XRT runner, bit-exact verification kit, and simulation-only encrypted RTL in [`rtl_vp/`](rtl_vp/) (plaintext RTL source is not included).

## Demos

Measured Alveo U200 (300 MHz) replays at real time:

| Demo | Baseline | T-Accelerator | Result |
|---|---:|---:|---:|
| Qwen3-4B (GSM8K prompt) | 13.8 tok/s | 50.1 tok/s | **3.6×** |
| Shared-DRAM contention (7.5 GB/s) | 30.3 → 71.7 ms/round | 30.3 ms/round | Constant latency |
| 4K frame interpolation (`2160×3840`, Xiph-4K) | 50/50 blend (25.1 dB) | 34.7 dB (38.6 ms/frame) | **25.9 fps (+9.6 dB)** |

*The 4K frame interpolation demo (`BoxingPractice`, pure-device single-frame replay) runs on the same 300 MHz Alveo U200 architecture with zero host decoder offload; the zoomed motion region improves from 18.7 dB (50/50 blend) to 33.6 dB (+14.9 dB).*

![Target only vs. T-Accelerator on a GSM8K prompt](fig/demo_speedup.gif)

![Shared-DRAM contention with and without reservation](fig/demo_contention.gif)

![4K frame interpolation before and after on Alveo U200](fig/demo_fi_4k.png)

## Architecture

The host writes static command bundles into dual command rings. An on-chip dual-stream command sequencer fetches both rings and preloads double-buffered engine descriptor banks concurrently, eliminating per-launch host MMIO overhead.

- **Matrix & vector compute pipeline:** Tensor DMA → 1 MiB unified scratchpad → tensor stream feeder → parallel-tree matrix engine (2,048 INT8 MACs/cycle, INT8 / 4-bit weights) → INT32 accumulator & FP32/bfloat16 scaling unit → dual bfloat16 vector / nonlinear units.
- **Shared memory & data-movement engines:** Memory copy DMA and tensor transpose unit share a 20 MiB on-chip URAM SRAM and DDR4 memory bank through a unified memory interconnect.
- **Target:** AMD Alveo U200, 300 MHz (`151K` LUT · `180K` FF · `452` BRAM · `640` URAM · `1,145` DSP, accelerator only).

![Alveo U200 routed floorplan](fig/u200_floorplan.png)

## Quickstart

### RTL simulation (XSim)

Requires Linux with Vivado **2024.2** and Python 3. [`rtl_vp/t_accel_core.vp`](rtl_vp/t_accel_core.vp) is a single encrypted IEEE 1735-2014 V2 file with simulation-only rights (synthesis, probing, schematic visibility, modification, netlist export, and bitstream generation disabled).

```sh
source /path/to/Xilinx/Vivado/2024.2/settings64.sh
make sim        # bit-exact selftest (2,560 checked bytes)
make sim-smoke  # reset and AXI-Lite CSR smoke test
```

### XRT runner (Alveo U200)

Requires Linux, `g++` (C++17), AMD XRT, and shell `xilinx_u200_gen3x16_xdma_2_202110_1` with 256 MB host memory enabled (once per boot). Download the pre-built `t_accel_hw.xclbin` from [GitHub Releases (`v1.1.0`)](https://github.com/Miinuuu/T-Accelerator/releases/tag/v1.1.0):

```sh
curl -fLO https://github.com/Miinuuu/T-Accelerator/releases/download/v1.1.0/t_accel_hw.xclbin
curl -fLO https://github.com/Miinuuu/T-Accelerator/releases/download/v1.1.0/t_accel_hw.xclbin.sha256
sha256sum -c t_accel_hw.xclbin.sha256

source /opt/xilinx/xrt/setup.sh
make host
sudo bash -c 'source /opt/xilinx/xrt/setup.sh && xrt-smi configure --host-mem -d <BDF> -s 256M ENABLE'
./sw/t_accel_runner --xclbin t_accel_hw.xclbin --kit kits/selftest
```

### 4K Frame Interpolation (`i0.png`, `i1.png` → `mid.png`)

Download the pre-compiled 4K frame interpolation kit (`t_accel_fi_4k_kit.tar.gz`) from [GitHub Releases (`v1.1.0`)](https://github.com/Miinuuu/T-Accelerator/releases/tag/v1.1.0). The kit contains pre-compiled command rings and quantized weights only (no model architecture source code); `scripts/interpolate.py` requires Python 3 with `numpy` and `Pillow`.

```sh
curl -fLO https://github.com/Miinuuu/T-Accelerator/releases/download/v1.1.0/t_accel_fi_4k_kit.tar.gz
curl -fLO https://github.com/Miinuuu/T-Accelerator/releases/download/v1.1.0/t_accel_fi_4k_kit.tar.gz.sha256
sha256sum -c t_accel_fi_4k_kit.tar.gz.sha256
tar -xzf t_accel_fi_4k_kit.tar.gz

python3 scripts/interpolate.py \
  --xclbin t_accel_hw.xclbin \
  --kit t_accel_fi_4k_kit \
  --i0 before.png --i1 after.png -o mid.png
```

## Layout

| Path | Contents |
|---|---|
| `rtl_vp/` | Simulation-only encrypted RTL (`.vp`), file list, and manifest |
| `sim/` | XSim runner, AXI memory model, and testbenches |
| `scripts/` | Public package checker (`check_public.py`) and 4K frame interpolation driver (`interpolate.py`) |
| `sw/` | Standalone C++17 + XRT runners (`t_accel_runner`, `t_accel_fi`) |
| `kits/selftest/` | Compact bit-exact verification kit |
| `fig/` | Demo GIFs, 4K frame interpolation comparison, and Alveo U200 routed floorplan |
