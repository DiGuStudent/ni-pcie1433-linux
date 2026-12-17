# ni-pcie1433-linux

[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)

[English](README_EN.md) | [简体中文](README.md)

Native Linux userspace driver and C/Python SDK for the **NI PCIe-1433** Camera Link frame grabber, built on Linux `vfio-pci`, Type1 IOMMU, VFIO MSI interrupts, and multi-block chained circular Scatter-Gather DMA. **No out-of-tree kernel module compilation required.**

> **License**: MIT License — see [LICENSE](LICENSE).  
> **Firmware Notice**: This repository does **not** include any proprietary firmware or third-party driver binaries. Users must supply their own legally obtained `Class07.dat` Virtex-5 FPGA bitstream (from an official NI Vision Acquisition Software installation) via the `--dat` CLI option or the `PCIE1433_BITSTREAM` environment variable. National Instruments, NI, and Camera Link are trademarks of their respective owners.

---

## Key Features

- **Full Camera Link Mode Coverage**:
  - **Base**: 1/2/3-tap, 8/10/12/14/16-bit mono and RGB32
  - **Medium**: 4-tap, 8/10/12-bit
  - **Full**: 4/8-tap, 8-bit
  - **80-bit (Deca)**: **10-tap 8-bit** and **8-tap 10-bit** (hardware-unpacked little-endian `uint16_t` output)
- **Area-Scan & Zero-Gap Continuous Line-Scan**:
  - Area-scan automatically drains the 16-byte FPGA frame trailer (8B status + 8B 64-bit hardware frame counter), preventing frame drift over long continuous streams.
  - Continuous line-scan automatically enables `fast_rearm` and `ROI_Y_LEN = 0` (0-byte trailer), slicing continuous line streams seamlessly into fixed-height frames with zero dropped lines across frame boundaries.
- **High-Throughput Ring-Buffer DMA**: Chained circular SGL descriptors with VFIO MSI (automatic fallback to INTx/polling), verified up to **626.7 MiB/s** sustained throughput.
- **Camera Link Serial (CLSerial 16550A UART)**: Bidirectional binary and ASCII communication at `9600 / 19200 / 38400 / 57600 / 115200 / 230400 / 460800 / 921600 bps` (8N1).
- **Hardware Diagnostics & Control**: Hardware ROI cropping, built-in FPGA test image generator (`2D Ramp` and 5 additional patterns for camera-less end-to-end verification), PoCL power control, pixel clock lock detection, and Virtex-5 SYSMON on-die temperature readout.
- **Ready-to-Use Tooling**: Includes shared C library (`libpcie1433.so`), command-line tool (`pcie1433_cli`), and Python/NumPy SDK (`pcie1433.py`).

---

## Requirements

- Linux x86_64 (verified on Linux 6.x / 7.0 kernels)
- IOMMU enabled in BIOS/kernel (`intel_iommu=on` or `amd_iommu=on`) with `vfio-pci`
- GCC / Make (C11); Python 3 + NumPy (optional, for `pcie1433.py`)
- Hardware: NI PCIe-1433 (`1093:c4c4`, subsystem `1093:74b6`) and user-supplied `Class07.dat`

---

## Quick Start

### 1. Build
```bash
git clone https://github.com/DiGuStudent/ni-pcie1433-linux.git
cd ni-pcie1433-linux
make
```
Build outputs:
- `./pcie1433_cli` — CLI utility for probing, UART, single-frame snap, and ring streaming
- `./libpcie1433.so` — shared C library (usable from C/C++ and `pcie1433.py`)

Optional system-wide installation to `/usr/local`:
```bash
sudo make install
```

### 2. Provide FPGA Bitstream (`Class07.dat`)
`pcie1433_cli` and `pcie1433.py` search for `Class07.dat` in the following order:
1. Explicit `--dat /path/to/Class07.dat` argument (or `PCIe1433(dat_path=...)` in Python)
2. Environment variable: `export PCIE1433_BITSTREAM=/path/to/Class07.dat`
3. `./Class07.dat` or `./firmware/Class07.dat`
4. `/usr/local/share/pcie1433/Class07.dat` or `/usr/share/pcie1433/Class07.dat`

### 3. Bind to `vfio-pci` (once per boot or hotplug)
```bash
sudo ./scripts/bind_vfio.sh
```
> The script locates `1093:c4c4 (subsys 1093:74b6)`, clears `reset_method` to prevent hotplug/Thunderbolt `pciehp` Link Down/Up events on close, binds `vfio-pci`, and grants read/write access to `/dev/vfio/<group>`.

### 4. Raise `RLIMIT_MEMLOCK` for Large DMA Ring Buffers
Non-root Linux shells typically default to `ulimit -l = 8192 KiB` (8 MiB). When total DMA ring memory (`frame_bytes × num_buffers`) exceeds 8 MiB, `VFIO_IOMMU_MAP_DMA` fails with `ENOMEM`. To lift the limit permanently for your user:

```bash
# 1. PAM login sessions
echo "$USER soft memlock unlimited" | sudo tee /etc/security/limits.d/99-pcie1433.conf
echo "$USER hard memlock unlimited" | sudo tee -a /etc/security/limits.d/99-pcie1433.conf

# 2. systemd user sessions (Ubuntu/GNOME desktop terminals)
sudo mkdir -p /etc/systemd/user.conf.d
printf "[Manager]\nDefaultLimitMEMLOCK=infinity\n" | sudo tee /etc/systemd/user.conf.d/99-memlock.conf
```
Log out and log back in (or run `su - $USER` in the current terminal), then confirm `ulimit -l` prints `unlimited`.

---

## Usage

### 1. Command-Line Utility (`pcie1433_cli`)

#### Probe, Pixel Clock, and PoCL
```bash
export PCIE1433_BITSTREAM=/path/to/Class07.dat

# Probe card, load FPGA, print temperature, PoCL status, pixel clock lock, and memlock limit
./pcie1433_cli probe

# Check whether the Camera Link pixel clock is locked (YES / NO)
./pcie1433_cli clock

# Query or toggle Power over Camera Link (PoCL)
./pcie1433_cli pocl status
./pcie1433_cli pocl on
./pcie1433_cli pocl off
```

#### Camera Link Serial UART (`16550A`)
Supported baud rates: `9600, 19200, 38400, 57600, 115200, 230400, 460800, 921600` (8N1):
```bash
# Send an ASCII command and read the response
./pcie1433_cli uart 115200 "VER\r\n" --read-ms 500

# Send a binary hex command and print received bytes
./pcie1433_cli uart 115200 --hex "01020304" --read-ms 500

# Passive listen for periodic camera-initiated telemetry packets
./pcie1433_cli uart 115200 --listen --read-ms 1500
```

#### Camera-Less Self-Test (Built-In 2D Ramp + Pixel-Exact Verification)
```bash
# Base 2-tap 8-bit single snap + pixel verification
./pcie1433_cli grab --mode base --width 640 --height 480 --bpp 8 --taps 2 --test 6 --verify-ramp --out base.pgm

# Full 8-tap 8-bit 200-frame continuous ring stream + last-frame verification
./pcie1433_cli stream --mode full --width 1024 --height 512 --bpp 8 --taps 8 --test 6 --frames 200 --buffers 4 --verify-ramp

# 80-bit Deca 10-tap 8-bit 200-frame continuous ring stream + last-frame verification
./pcie1433_cli stream --mode 80bit --width 1280 --height 512 --bpp 8 --taps 10 --test 6 --frames 200 --buffers 4 --verify-ramp

# 80-bit Deca 8-tap 10-bit 200-frame continuous ring stream (unpacked 16-bit LE pixels)
./pcie1433_cli stream --mode 80bit --width 1024 --height 512 --bpp 10 --taps 8 --test 6 --frames 200 --buffers 4

# Hardware ROI cropping test
./pcie1433_cli grab --mode base --width 640 --height 480 --roi 128,64,256,128 --bpp 8 --taps 2 --test 6 --verify-ramp --out roi.pgm
```

#### Real Camera Link Camera Acquisition (omit `--test` or set `--test 0`)
```bash
# 80-bit Deca 10-tap 8-bit area-scan camera
./pcie1433_cli stream --mode 80bit --width 2048 --height 1088 --bpp 8 --taps 10 --linescan 0 --dval 1 --frames 100 --buffers 4 --out cam.pgm

# 80-bit Deca 10-tap 8-bit line-scan camera (ignore DVAL, zero-gap continuous streaming)
./pcie1433_cli stream --mode 80bit --width 4096 --height 1024 --bpp 8 --taps 10 --linescan 1 --dval 0 --frames 100 --buffers 4 --out linecam.raw
```

### 2. Python / NumPy SDK (`pcie1433.py`)
```python
from pcie1433 import PCIe1433, CL_TEST_NONE

with PCIe1433(dat_path="/path/to/Class07.dat") as cam:
    print(f"FPGA Temp: {cam.temperature_c:.2f} C, Pixel Clock Locked: {cam.detect_pixel_clock()}")

    # Camera Link UART exchange (115200 bps, 8N1)
    rx = cam.uart_exchange(115200, bytes.fromhex("01020304"), timeout_ms=500)
    print("UART RX:", rx.hex(" "))

    # Configure 80-bit Deca 10-tap 8-bit acquisition
    cfg = cam.make_config(
        mode="80bit",
        width=1280,
        height=512,
        bpp=8,
        taps=10,
        linescan=False,
        dval_mode=1,
        test_image=CL_TEST_NONE,
    )

    # Single-frame grab -> NumPy ndarray
    frame = cam.grab(cfg)
    print("Snap:", frame.shape, frame.dtype)

    # Continuous ring-buffer streaming
    for seq, img in cam.stream(cfg, num_buffers=4):
        print(f"frame #{seq}: shape={img.shape} min={img.min()} max={img.max()}")
        if seq >= 50:
            break
```

### 3. C API Integration (`pcie1433.h` + `libpcie1433.so`)
Include `pcie1433.h` and link against `-lpcie1433` to call `pcie1433_open`, `pcie1433_load_fpga_dat`, `pcie1433_uart_*`, `pcie1433_grab_single_frame`, and `pcie1433_ring_start / wait_frame / buffer / stop` directly from C/C++.

---

## Hardware Verification Report (80-bit & Camera Link UART Verified)

All results below were measured on real **NI PCIe-1433** hardware (`1093:c4c4` / `1093:74b6`, Xilinx Virtex-5 `XC5VLX50`, Linux x86_64, `vfio-pci` + MSI interrupts):

### 1. On-Card Multi-Mode DMA & Pixel-Exact 2D Ramp Verification
| Mode | Geometry / Bit Depth / Taps | Single-Frame Verification | Continuous Ring (200 frames, 0 drops) | Sustained Bandwidth |
|---|---|---|---|---|
| **Base** | `640×480` 8-bit 2-tap | **0 / 307,200** mismatches | **359.2 FPS** (frame #200: 0 mismatches) | **105.2 MiB/s** |
| **Base + Hardware ROI** | `640×480` → `(128,64,256,128)` | **0 / 32,768** mismatches | — | — |
| **Base 10/12/16-bit & RGB32** | `640×480` 1/2/3-tap | `FPGA_ERR = 0x0` | — | — |
| **Medium** | `1024×512` 8/10/12-bit 4-tap | `FPGA_ERR = 0x0` | — | — |
| **Full** | `1024×512` 8-bit 8-tap | **0 / 524,288** mismatches | **627.2 FPS** (frame #200: 0 mismatches) | **313.6 MiB/s** |
| **80-bit Deca (10-tap 8-bit)** | `1280×512` 8-bit 10-tap | **0 / 655,360** mismatches | **627.0 FPS** (frame #200: 0 mismatches) | **391.9 MiB/s** |
| **80-bit Deca (8-tap 10-bit)** | `1024×512` 10-bit 8-tap (`x_zones=2, tpx=4`) | `uint16` `0..1023`, `FPGA_ERR = 0x0` | **626.7 FPS** (`200/200` frames) | **626.7 MiB/s** |

### 2. Real 80-bit Camera Link Camera Verification
- **Camera Under Test**: High-speed 80-bit Deca (10-tap 8-bit) line-scan Camera Link camera (`linescan=1, dval=0`).
- **Pixel Clock**: `pcie1433_detect_pixel_clock()` reliably reports **`LOCKED`**.
- **Acquisition & Integrity**:
  - Continuous acquisition completed `50/50` frames with zero timeouts and `FPGA_ERR = 0x0`.
  - Sustained hardware DMA throughput measured at **587.5 MiB/s** at **~20,000 lines/s**.
  - Verified embedded 16-bit monotonic line counters across every row and across frame boundaries: strict `+1` increment with **0 dropped lines and 0 alignment drift**.

### 3. Real Camera Link Serial (CLSerial UART) Verification
- **Parameters**: `115200 bps, 8N1` (16550A UART at 8-byte register stride, PCIe-1433 multiplier encoding `DLL = 0x10`).
- **Camera → Host (Passive RX)**: Continuously received periodic camera telemetry packets every second with 0 dropped bytes and 0 framing errors.
- **Host → Camera → Host (Command/Response)**: Multiple 8-byte binary control commands sent to the live camera were acknowledged with complete 8-byte response frames within **~5 ms** with 100% byte accuracy.

---

## Troubleshooting

1. **`open /dev/vfio/<group> failed`**: Run `sudo ./scripts/bind_vfio.sh` and verify IOMMU is enabled (`dmesg | grep -i iommu`).
2. **`VFIO_IOMMU_MAP_DMA: Cannot allocate memory (ENOMEM)`**: Your shell's `ulimit -l` (default 8 MiB) is smaller than the total DMA ring buffer size. Raise `RLIMIT_MEMLOCK` as shown in Quick Start Step 4 or reduce `--buffers`.
3. **Timeout with a line-scan camera**: Line-scan cameras typically omit `FVAL` toggles and/or `DVAL`. Pass `--linescan 1 --dval 0` and verify `./pcie1433_cli clock` reports `YES`.
4. **Device disconnects on exit in a Thunderbolt / PCIe hotplug enclosure**: `scripts/bind_vfio.sh` clears `/sys/bus/pci/devices/<BDF>/reset_method` to prevent kernel Secondary Bus Reset from triggering a `pciehp` Link Down/Up cycle.

---

## License

Released under the [MIT License](LICENSE).
