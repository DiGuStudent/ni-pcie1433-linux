#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""
Python ctypes SDK for NI PCIe-1433 Camera Link Frame Grabber (Linux VFIO driver).

Supports Base, Medium, Full, and 80-bit (Deca: 10-tap 8-bit & 8-tap 10-bit) modes,
Area-Scan & Continuous Zero-Gap Line-Scan, hardware ROI, single-frame grab,
continuous circular ring streaming, PoCL, and Camera Link 16550A UART.
"""

import ctypes
import os
from pathlib import Path

_DIR = Path(__file__).resolve().parent
_DEFAULT_LIB = _DIR / "libpcie1433.so"

CL_MODE_BASE = 0
CL_MODE_MED = 1
CL_MODE_FULL = 2
CL_MODE_80BIT = 3

CL_TEST_NONE = 0
CL_TEST_HDOWN = 1
CL_TEST_HXOR_DOWN = 2
CL_TEST_VDOWN = 3
CL_TEST_VXOR_DOWN = 4
CL_TEST_INDEXED_HBAR = 5
CL_TEST_2D_RAMP = 6


def _resolve_bitstream(dat_path=None) -> str:
    if dat_path:
        return str(dat_path)
    env = os.environ.get("PCIE1433_BITSTREAM")
    if env and Path(env).is_file():
        return env
    for candidate in (
        _DIR / "Class07.dat",
        Path.cwd() / "Class07.dat",
        Path("/usr/local/share/pcie1433/Class07.dat"),
        Path("/usr/share/pcie1433/Class07.dat"),
    ):
        if candidate.is_file():
            return str(candidate)
    raise FileNotFoundError(
        "FPGA bitstream Class07.dat not found. Pass dat_path=... or set PCIE1433_BITSTREAM."
    )


class AcqConfig(ctypes.Structure):
    _fields_ = [
        ("cl_mode", ctypes.c_int),
        ("bit_mapping", ctypes.c_int),
        ("width", ctypes.c_uint32),
        ("height", ctypes.c_uint32),
        ("roi_left", ctypes.c_uint32),
        ("roi_top", ctypes.c_uint32),
        ("roi_width", ctypes.c_uint32),
        ("roi_height", ctypes.c_uint32),
        ("bit_depth", ctypes.c_uint32),
        ("bits_per_comp", ctypes.c_uint32),
        ("num_components", ctypes.c_uint32),
        ("num_phantom", ctypes.c_uint32),
        ("num_taps", ctypes.c_uint32),
        ("x_zones", ctypes.c_uint32),
        ("taps_per_x_zone", ctypes.c_uint32),
        ("y_zones", ctypes.c_uint32),
        ("taps_per_y_zone", ctypes.c_uint32),
        ("x_extractor", ctypes.c_uint32),
        ("y_extractor", ctypes.c_uint32),
        ("time_slots", ctypes.c_uint32),
        ("dval_mode", ctypes.c_uint32),
        ("fval_high_true", ctypes.c_bool),
        ("lval_high_true", ctypes.c_bool),
        ("dval_high_true", ctypes.c_bool),
        ("linescan", ctypes.c_bool),
        ("continuous", ctypes.c_bool),
        ("fast_rearm", ctypes.c_bool),
        ("test_image", ctypes.c_int),
        ("test_frame_blanking", ctypes.c_uint32),
        ("test_line_blanking", ctypes.c_uint32),
    ]


class _DmaBuf(ctypes.Structure):
    _fields_ = [
        ("vaddr", ctypes.c_void_p),
        ("iova", ctypes.c_uint64),
        ("size", ctypes.c_size_t),
    ]


class _DevStruct(ctypes.Structure):
    _fields_ = [
        ("bdf", ctypes.c_char * 32),
        ("iommu_group", ctypes.c_int),
        ("container_fd", ctypes.c_int),
        ("group_fd", ctypes.c_int),
        ("device_fd", ctypes.c_int),
        ("irq_event_fd", ctypes.c_int),
        ("irq_type", ctypes.c_int),
        ("bar0", ctypes.c_void_p),
        ("bar0_size", ctypes.c_size_t),
        ("bar0_offset", ctypes.c_uint64),
        ("cfg_offset", ctypes.c_uint64),
        ("chinch_rev", ctypes.c_uint32),
        ("chinch_cap", ctypes.c_uint32),
        ("dma_base", ctypes.c_uint32),
        ("num_dma_ch", ctypes.c_uint32),
        ("dma_stride", ctypes.c_uint32),
        ("max_sgl_block", ctypes.c_uint32),
        ("loader_off", ctypes.c_uint32),
    ]


class _RingStruct(ctypes.Structure):
    _fields_ = [
        ("dev", ctypes.POINTER(_DevStruct)),
        ("cfg", AcqConfig),
        ("num_buffers", ctypes.c_uint32),
        ("frame_bytes", ctypes.c_size_t),
        ("row_bytes", ctypes.c_size_t),
        ("buf_stride", ctypes.c_size_t),
        ("sgl_pool", _DmaBuf),
        ("img_pool", _DmaBuf),
        ("tail_pool", _DmaBuf),
        ("completed_frames", ctypes.c_uint64),
        ("delivered_frames", ctypes.c_uint64),
        ("running", ctypes.c_bool),
    ]


class PCIe1433:
    def __init__(self, bdf=None, dat_path=None, lib_path=None, force_reload=False):
        self._lib = ctypes.CDLL(str(lib_path or _DEFAULT_LIB))
        self._setup_prototypes()
        self._dev = _DevStruct()
        self._open = False
        rc = self._lib.pcie1433_open(
            ctypes.byref(self._dev), bdf.encode() if bdf else None
        )
        if rc < 0:
            raise RuntimeError("Failed to open NI PCIe-1433 via VFIO (run sudo ./scripts/bind_vfio.sh first)")
        self._open = True
        dat = _resolve_bitstream(dat_path)
        rc = self._lib.pcie1433_load_fpga_dat(
            ctypes.byref(self._dev), dat.encode(), bool(force_reload)
        )
        if rc < 0:
            self.close()
            raise RuntimeError(f"Failed to load FPGA bitstream {dat} (rc={rc})")

    def _setup_prototypes(self):
        L = self._lib
        L.pcie1433_open.argtypes = [ctypes.POINTER(_DevStruct), ctypes.c_char_p]
        L.pcie1433_open.restype = ctypes.c_int
        L.pcie1433_close.argtypes = [ctypes.POINTER(_DevStruct)]
        L.pcie1433_load_fpga_dat.argtypes = [ctypes.POINTER(_DevStruct), ctypes.c_char_p, ctypes.c_bool]
        L.pcie1433_load_fpga_dat.restype = ctypes.c_int
        L.pcie1433_read_temp_mc.argtypes = [ctypes.POINTER(_DevStruct), ctypes.POINTER(ctypes.c_int)]
        L.pcie1433_read_temp_mc.restype = ctypes.c_int
        L.pcie1433_set_pocl.argtypes = [ctypes.POINTER(_DevStruct), ctypes.c_bool]
        L.pcie1433_set_pocl.restype = ctypes.c_int
        L.pcie1433_detect_pixel_clock.argtypes = [ctypes.POINTER(_DevStruct), ctypes.c_int, ctypes.POINTER(ctypes.c_bool)]
        L.pcie1433_detect_pixel_clock.restype = ctypes.c_int
        L.pcie1433_uart_init.argtypes = [ctypes.POINTER(_DevStruct), ctypes.c_uint32]
        L.pcie1433_uart_init.restype = ctypes.c_int
        L.pcie1433_uart_write.argtypes = [ctypes.POINTER(_DevStruct), ctypes.c_char_p, ctypes.c_size_t, ctypes.c_int]
        L.pcie1433_uart_write.restype = ctypes.c_int
        L.pcie1433_uart_read.argtypes = [ctypes.POINTER(_DevStruct), ctypes.c_char_p, ctypes.c_size_t, ctypes.c_int]
        L.pcie1433_uart_read.restype = ctypes.c_int
        L.pcie1433_cfg_preset.argtypes = [
            ctypes.POINTER(AcqConfig), ctypes.c_int,
            ctypes.c_uint32, ctypes.c_uint32, ctypes.c_uint32, ctypes.c_uint32,
        ]
        L.pcie1433_calc_row_bytes.argtypes = [ctypes.POINTER(AcqConfig)]
        L.pcie1433_calc_row_bytes.restype = ctypes.c_size_t
        L.pcie1433_calc_frame_bytes.argtypes = [ctypes.POINTER(AcqConfig)]
        L.pcie1433_calc_frame_bytes.restype = ctypes.c_size_t
        L.pcie1433_grab_single_frame.argtypes = [
            ctypes.POINTER(_DevStruct), ctypes.POINTER(AcqConfig),
            ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int,
        ]
        L.pcie1433_grab_single_frame.restype = ctypes.c_int
        L.pcie1433_ring_start.argtypes = [
            ctypes.POINTER(_DevStruct), ctypes.POINTER(_RingStruct),
            ctypes.POINTER(AcqConfig), ctypes.c_uint32,
        ]
        L.pcie1433_ring_start.restype = ctypes.c_int
        L.pcie1433_ring_wait_frame.argtypes = [
            ctypes.POINTER(_RingStruct), ctypes.c_int,
            ctypes.POINTER(ctypes.c_uint32), ctypes.POINTER(ctypes.c_uint64),
        ]
        L.pcie1433_ring_wait_frame.restype = ctypes.c_int
        L.pcie1433_ring_buffer.argtypes = [ctypes.POINTER(_RingStruct), ctypes.c_uint32]
        L.pcie1433_ring_buffer.restype = ctypes.c_void_p
        L.pcie1433_ring_stop.argtypes = [ctypes.POINTER(_RingStruct)]

    def close(self):
        if self._open:
            self._lib.pcie1433_close(ctypes.byref(self._dev))
            self._open = False

    def __enter__(self):
        return self

    def __exit__(self, *args):
        self.close()

    @property
    def temperature_c(self) -> float:
        mc = ctypes.c_int(0)
        if self._lib.pcie1433_read_temp_mc(ctypes.byref(self._dev), ctypes.byref(mc)) < 0:
            raise RuntimeError("Failed to read SYSMON temperature")
        return mc.value / 1000.0

    def set_pocl(self, enable: bool):
        rc = self._lib.pcie1433_set_pocl(ctypes.byref(self._dev), bool(enable))
        if rc < 0:
            raise RuntimeError(f"set_pocl failed (rc={rc})")

    def detect_pixel_clock(self, timeout_ms: int = 500) -> bool:
        locked = ctypes.c_bool(False)
        rc = self._lib.pcie1433_detect_pixel_clock(
            ctypes.byref(self._dev), timeout_ms, ctypes.byref(locked)
        )
        if rc < 0:
            raise RuntimeError(f"detect_pixel_clock failed (rc={rc})")
        return bool(locked.value)

    def uart_init(self, baud: int = 115200):
        rc = self._lib.pcie1433_uart_init(ctypes.byref(self._dev), baud)
        if rc < 0:
            raise RuntimeError(f"uart_init({baud}) failed (rc={rc})")

    def uart_write(self, data: bytes, timeout_ms: int = 500) -> int:
        n = self._lib.pcie1433_uart_write(ctypes.byref(self._dev), data, len(data), timeout_ms)
        if n < 0:
            raise RuntimeError(f"uart_write failed (rc={n})")
        return n

    def uart_read(self, max_rx: int = 1024, timeout_ms: int = 500) -> bytes:
        rx = ctypes.create_string_buffer(max_rx)
        got = self._lib.pcie1433_uart_read(ctypes.byref(self._dev), rx, max_rx, timeout_ms)
        if got < 0:
            raise RuntimeError(f"uart_read failed (rc={got})")
        return rx.raw[:got]

    def uart_exchange(self, baud: int, tx: bytes, timeout_ms: int = 500, max_rx: int = 1024) -> bytes:
        self.uart_init(baud)
        if tx:
            self.uart_write(tx, timeout_ms)
        return self.uart_read(max_rx, timeout_ms)

    def make_config(
        self,
        mode: str,
        width: int,
        height: int,
        bpp: int = 8,
        taps: int = 0,
        linescan: bool = False,
        dval_mode: int = 1,
        test_image: int = CL_TEST_NONE,
        roi=None,
    ) -> AcqConfig:
        mode_map = {"base": CL_MODE_BASE, "med": CL_MODE_MED, "full": CL_MODE_FULL, "80bit": CL_MODE_80BIT}
        m = mode_map[mode.lower()] if isinstance(mode, str) else int(mode)
        if taps == 0:
            taps = {CL_MODE_BASE: 2, CL_MODE_MED: 4, CL_MODE_FULL: 8, CL_MODE_80BIT: (10 if bpp == 8 else 8)}[m]
        cfg = AcqConfig()
        self._lib.pcie1433_cfg_preset(ctypes.byref(cfg), m, width, height, bpp, taps)
        cfg.linescan = bool(linescan)
        cfg.dval_mode = int(dval_mode)
        cfg.test_image = int(test_image)
        if roi is not None:
            cfg.roi_left, cfg.roi_top, cfg.roi_width, cfg.roi_height = roi
        return cfg

    def _raw_to_image(self, raw_ptr, cfg: AcqConfig):
        w = cfg.roi_width or cfg.width
        h = cfg.roi_height or cfg.height
        row_bytes = self._lib.pcie1433_calc_row_bytes(ctypes.byref(cfg))
        frame_bytes = row_bytes * h
        try:
            import numpy as np
        except ImportError:
            return ctypes.string_at(raw_ptr, frame_bytes)

        if cfg.bit_depth <= 8:
            buf = (ctypes.c_uint8 * frame_bytes).from_address(raw_ptr)
            arr = np.frombuffer(buf, dtype=np.uint8).reshape((h, row_bytes))
            return np.ascontiguousarray(arr[:, :w])
        else:
            buf = (ctypes.c_uint8 * frame_bytes).from_address(raw_ptr)
            arr = np.frombuffer(buf, dtype=np.uint8).reshape((h, row_bytes))
            return np.ascontiguousarray(arr[:, : w * 2].view(np.uint16))

    def grab(self, cfg: AcqConfig, timeout_ms: int = 3000):
        frame_bytes = self._lib.pcie1433_calc_frame_bytes(ctypes.byref(cfg))
        raw = (ctypes.c_uint8 * frame_bytes)()
        rc = self._lib.pcie1433_grab_single_frame(
            ctypes.byref(self._dev), ctypes.byref(cfg), raw, frame_bytes, timeout_ms
        )
        if rc < 0:
            raise TimeoutError(f"PCIe-1433 grab failed (rc={rc})")
        return self._raw_to_image(ctypes.addressof(raw), cfg)

    def stream(self, cfg: AcqConfig, num_buffers: int = 4, timeout_ms: int = 3000):
        ring = _RingStruct()
        rc = self._lib.pcie1433_ring_start(
            ctypes.byref(self._dev), ctypes.byref(ring), ctypes.byref(cfg), num_buffers
        )
        if rc < 0:
            raise RuntimeError(f"ring_start failed (rc={rc})")
        try:
            bidx = ctypes.c_uint32(0)
            seq = ctypes.c_uint64(0)
            while True:
                rc = self._lib.pcie1433_ring_wait_frame(
                    ctypes.byref(ring), timeout_ms, ctypes.byref(bidx), ctypes.byref(seq)
                )
                if rc < 0:
                    raise TimeoutError(f"ring_wait_frame timed out (rc={rc})")
                ptr = self._lib.pcie1433_ring_buffer(ctypes.byref(ring), bidx.value)
                yield seq.value, self._raw_to_image(ptr, cfg)
        finally:
            self._lib.pcie1433_ring_stop(ctypes.byref(ring))


if __name__ == "__main__":
    with PCIe1433() as cam:
        print(f"NI PCIe-1433 opened! FPGA temp = {cam.temperature_c:.2f} C, clock locked = {cam.detect_pixel_clock()}")
        for mode, w, h, bpp, taps in [
            ("base", 640, 480, 8, 2),
            ("full", 1024, 512, 8, 8),
            ("80bit", 1280, 512, 8, 10),
            ("80bit", 1024, 512, 10, 8),
        ]:
            cfg = cam.make_config(mode, w, h, bpp=bpp, taps=taps, test_image=CL_TEST_2D_RAMP)
            img = cam.grab(cfg)
            shape = getattr(img, "shape", len(img))
            dtype = getattr(img, "dtype", "bytes")
            print(f"  grab {mode:5s} {w}x{h} {bpp}b {taps}tap -> shape={shape} dtype={dtype}")
