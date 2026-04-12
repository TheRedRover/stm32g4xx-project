#!/usr/bin/env python3
"""
STM32 G4xx Board GUI
====================
Connects to the board over RS-485 / Modbus RTU and provides:
  • Live register dashboard (firmware version, uptime, boot count, slave addr)
  • LED toggle button
  • OTA trigger + direct firmware upload via bootloader OTA service
  • 128×64 OLED canvas -- draw with the mouse, rendered on the real display
  • "Auto" mode -- board controls display content (shows register data)

Requirements:
    pip install pymodbus pyserial

Usage:
    python3 scripts/board_gui.py          # prompts for port
    python3 scripts/board_gui.py COM3
    python3 scripts/board_gui.py /dev/ttyUSB0 --slave 2
"""

import argparse
import math
import sys
import threading
import time
import tkinter as tk
from tkinter import filedialog, messagebox, ttk


try:
    from pymodbus.client import ModbusSerialClient
except ImportError:
    sys.exit("pymodbus not found.  Run: pip install pymodbus pyserial")

# ── Firmware app register map (slave running application) ─────────────────────

REG_DEV_STATUS      = 0x0000
REG_FW_VER_MAJ_MIN  = 0x0001
REG_FW_VER_PATCH    = 0x0002
REG_UPTIME_HI       = 0x0003
REG_UPTIME_LO       = 0x0004
REG_LED_CTRL        = 0x0005
REG_BOOT_CNT_HI     = 0x0006
REG_BOOT_CNT_LO     = 0x0007
REG_MODBUS_ADDR     = 0x0008
REG_OTA_TRIGGER     = 0x0009
REG_DISP_CTRL       = 0x000A
REG_DISP_OFF        = 0x000B
REG_DISP_LEN        = 0x000C
REG_IMG_CTRL        = 0x000D
REG_RESET_CTRL      = 0x000E
REG_DISP_DATA_BASE  = 0x0010
REG_DISP_DATA_END   = 0x020F   # 512 regs = 1024 bytes

OTA_TRIGGER_WORD    = 0xBEEF
RESET_WORD          = 0xDEAD
DISP_MODE_AUTO      = 0x0000
DISP_MODE_RAW       = 0x0001

IMG_CTRL_SAVE       = 0x5A5A   # save current framebuffer to flash
IMG_CTRL_LOAD       = 0xA5A5   # load saved image from flash
IMG_CTRL_ERASE      = 0x0000   # erase saved image

# ── Bootloader OTA register map (slave running in bootloader OTA mode) ────────

BL_REG_CTRL         = 0x0000
BL_REG_STATUS       = 0x0001
BL_REG_FW_SIZE_HI   = 0x0002
BL_REG_FW_SIZE_LO   = 0x0003
BL_REG_CHUNK_OFF_HI = 0x0004
BL_REG_CHUNK_OFF_LO = 0x0005
BL_REG_CHUNK_LEN    = 0x0006
BL_REG_ERROR        = 0x0007
BL_REG_SLAVE_ADDR   = 0x0008   # same address as REG_MODBUS_ADDR in app mode
BL_REG_DATA_BASE    = 0x0010

# Number of registers between BL_REG_STATUS and BL_REG_ERROR (inclusive)
_BL_STATUS_TO_ERROR_COUNT = BL_REG_ERROR - BL_REG_STATUS + 1  # = 7

BL_CTRL_BEGIN       = 0xA55A
BL_CTRL_COMMIT      = 0x5AA5
BL_CTRL_ABORT       = 0x0000

BL_STATUS_IDLE      = 0x0000
BL_STATUS_READY     = 0x0001
BL_STATUS_BUSY      = 0x0002
BL_STATUS_DONE      = 0x0003
BL_STATUS_ERROR     = 0x0004

BL_ERROR_NAMES = {
    0: "none",
    1: "invalid size",
    2: "bad offset",
    3: "bad chunk length",
    4: "flash error",
    5: "validation failed",
    6: "bootloader twin invalid",
    7: "not ready (send BEGIN first)",
}

OTA_CHUNK_BYTES     = 240   # max bytes per chunk (120 regs × 2), must be mult of 8

# ── Display geometry ──────────────────────────────────────────────────────────

OLED_W       = 128
OLED_H       = 64
OLED_PAGES   = OLED_H // 8
OLED_BUFSIZE = OLED_W * OLED_PAGES   # 1024 bytes
DISP_CHUNK   = 240                   # bytes per framebuffer Modbus write

SCALE        = 5                     # canvas pixels per OLED pixel

# ── Modbus compatibility helpers ──────────────────────────────────────────────

def _mb_read(client, address: int, count: int, device_id: int):
    """FC03 read_holding_registers, compatible with pymodbus 2.x and 3.x."""
    try:
        # pymodbus 3.5+: count and device_id are keyword-only
        return client.read_holding_registers(address, count=count, device_id=device_id)
    except TypeError:
        try:
            return client.read_holding_registers(address, count, unit=device_id)
        except TypeError:
            return client.read_holding_registers(address, count, slave=device_id)


def _mb_write(client, address: int, values: list, device_id: int):
    """FC16 write_multiple_registers, compatible with pymodbus 2.x and 3.x."""
    try:
        return client.write_registers(address, values, device_id=device_id)
    except TypeError:
        try:
            return client.write_registers(address, values, unit=device_id)
        except TypeError:
            return client.write_registers(address, values, slave=device_id)


def _resp_ok(r) -> bool:
    """Return True if the response is a successful Modbus response."""
    if r is None:
        return False
    if hasattr(r, "isError"):
        return not r.isError()
    return not hasattr(r, "exception_code")


def _regs_from_bytes(data: bytes) -> list:
    """Pack bytes big-endian into 16-bit register values."""
    if len(data) % 2:
        data = data + b"\xff"
    return [(data[i] << 8) | data[i + 1] for i in range(0, len(data), 2)]


# ── Display framebuffer helpers ───────────────────────────────────────────────

def send_framebuffer(client, device_id: int, fb: bytearray) -> bool:
    """Push the 1024-byte SSD1306 framebuffer to the board in chunks."""
    for off in range(0, OLED_BUFSIZE, DISP_CHUNK):
        chunk = fb[off: off + DISP_CHUNK]
        clen  = len(chunk)
        regs  = _regs_from_bytes(bytes(chunk))

        r = _mb_write(client, REG_DISP_OFF, [off, clen], device_id)
        if not _resp_ok(r):
            return False
        r = _mb_write(client, REG_DISP_DATA_BASE, regs, device_id)
        if not _resp_ok(r):
            return False
    return True


def fb_set_pixel(fb: bytearray, x: int, y: int, on: bool) -> None:
    if 0 <= x < OLED_W and 0 <= y < OLED_H:
        idx = (y // 8) * OLED_W + x
        if on:
            fb[idx] |= 1 << (y % 8)
        else:
            fb[idx] &= ~(1 << (y % 8))


def fb_draw_line(fb: bytearray, x0, y0, x1, y1, on=True) -> None:
    dx, dy = abs(x1 - x0), abs(y1 - y0)
    sx = 1 if x0 < x1 else -1
    sy = 1 if y0 < y1 else -1
    err = dx - dy
    while True:
        fb_set_pixel(fb, x0, y0, on)
        if x0 == x1 and y0 == y1:
            break
        e2 = 2 * err
        if e2 > -dy:
            err -= dy
            x0  += sx
        if e2 < dx:
            err += dx
            y0  += sy


def fb_fill_circle(fb: bytearray, cx, cy, r, on=True) -> None:
    for dx in range(-r, r + 1):
        for dy in range(-r, r + 1):
            if dx * dx + dy * dy <= r * r:
                fb_set_pixel(fb, cx + dx, cy + dy, on)


# ── OTA upload logic ──────────────────────────────────────────────────────────

class OtaError(Exception):
    pass


def ota_upload(client, device_id: int, firmware: bytes,
               progress_cb=None, status_cb=None) -> None:
    """
    Upload firmware to the bootloader OTA service.

    The board must already be in bootloader OTA mode (reset after OTA trigger).
    Raises OtaError on any failure.

    progress_cb(done_bytes, total_bytes) -- called after each chunk
    status_cb(message)                  -- called with human-readable status
    """

    def log(msg):
        if status_cb:
            status_cb(msg)

    # Pad to 8-byte alignment (STM32G4 flash doubleword requirement)
    fw = bytearray(firmware)
    if len(fw) % 8:
        fw += b"\xff" * (8 - len(fw) % 8)
    total = len(fw)

    log(f"Firmware size: {total} bytes")

    # ── Step 1: send total size ───────────────────────────────────────────────
    size_hi = (total >> 16) & 0xFFFF
    size_lo = total & 0xFFFF
    r = _mb_write(client, BL_REG_FW_SIZE_HI, [size_hi, size_lo], device_id)
    if not _resp_ok(r):
        raise OtaError("Failed to write firmware size")

    # ── Step 2: send BEGIN ────────────────────────────────────────────────────
    log("Sending BEGIN (erasing inactive slot)...")
    r = _mb_write(client, BL_REG_CTRL, [BL_CTRL_BEGIN], device_id)
    if not _resp_ok(r):
        raise OtaError("Failed to send CTRL_BEGIN")

    # Wait for STATUS_READY (erase is deferred; board returns BUSY then READY)
    for _ in range(60):
        time.sleep(0.1)
        r = _mb_read(client, BL_REG_STATUS, count=_BL_STATUS_TO_ERROR_COUNT,
                     device_id=device_id)
        regs = getattr(r, "registers", None)
        if regs and len(regs) >= _BL_STATUS_TO_ERROR_COUNT:
            status = regs[0]
            error  = regs[BL_REG_ERROR - BL_REG_STATUS]
            if status == BL_STATUS_READY:
                break
            if status == BL_STATUS_ERROR:
                raise OtaError(f"Bootloader error after BEGIN: {BL_ERROR_NAMES.get(error, error)}")
    else:
        raise OtaError("Timeout waiting for READY after BEGIN")

    log("Slot erased, starting transfer...")

    # ── Step 3: send chunks ───────────────────────────────────────────────────
    offset = 0
    while offset < total:
        chunk = bytes(fw[offset: offset + OTA_CHUNK_BYTES])
        clen  = len(chunk)

        # Write offset (32-bit split) and length in one FC16 transaction
        off_hi = (offset >> 16) & 0xFFFF
        off_lo = offset & 0xFFFF
        r = _mb_write(client, BL_REG_CHUNK_OFF_HI, [off_hi, off_lo, clen], device_id)
        if not _resp_ok(r):
            raise OtaError(f"Failed to write chunk header at offset {offset}")

        # Write data registers -- writing BL_REG_DATA_BASE triggers flash write
        regs = _regs_from_bytes(chunk)
        r = _mb_write(client, BL_REG_DATA_BASE, regs, device_id)
        if not _resp_ok(r):
            raise OtaError(f"Failed to write chunk data at offset {offset}")

        # Wait for STATUS_READY (chunk write is deferred; board returns BUSY then READY)
        for _ in range(50):
            time.sleep(0.05)
            r = _mb_read(client, BL_REG_STATUS, count=_BL_STATUS_TO_ERROR_COUNT,
                         device_id=device_id)
            regs_r = getattr(r, "registers", None)
            if regs_r and len(regs_r) >= _BL_STATUS_TO_ERROR_COUNT:
                status = regs_r[0]
                error  = regs_r[BL_REG_ERROR - BL_REG_STATUS]
                if status in (BL_STATUS_READY, BL_STATUS_DONE):
                    break
                if status == BL_STATUS_ERROR:
                    raise OtaError(f"Flash error at offset {offset}: {BL_ERROR_NAMES.get(error, error)}")
        else:
            raise OtaError(f"Timeout waiting for READY after chunk at offset {offset}")

        offset += clen
        if progress_cb:
            progress_cb(offset, total)

    # ── Step 4: commit and observe validation result ─────────────────────────
    log("All chunks sent, sending COMMIT...")
    r = _mb_write(client, BL_REG_CTRL, [BL_CTRL_COMMIT], device_id)
    if not _resp_ok(r):
        raise OtaError("Failed to send CTRL_COMMIT")

    log("COMMIT sent -- waiting for validation result...")

    # If validation fails, the bootloader stays alive and reports ERROR.
    # If validation succeeds, it resets quickly and the Modbus session drops.
    for _ in range(20):
        time.sleep(0.05)
        try:
            r = _mb_read(client, BL_REG_STATUS, count=_BL_STATUS_TO_ERROR_COUNT,
                         device_id=device_id)
        except Exception:
            log("Validation passed -- board is resetting.")
            return

        regs = getattr(r, "registers", None)
        if not regs or len(regs) < _BL_STATUS_TO_ERROR_COUNT:
            continue

        status = regs[0]
        error  = regs[BL_REG_ERROR - BL_REG_STATUS]
        if status == BL_STATUS_ERROR:
            raise OtaError(
                f"Validation failed: {BL_ERROR_NAMES.get(error, error)}"
            )
        if status == BL_STATUS_DONE:
            continue

    log("No final status received; assuming board is resetting.")


def prepare_board_for_ota(client, device_id: int, status_cb=None) -> None:
    """
    Ask the running application to enter OTA mode on the next reboot, then
    trigger that reboot.
    """

    def log(msg):
        if status_cb:
            status_cb(msg)

    log("Setting OTA flag...")
    r = _mb_write(client, REG_OTA_TRIGGER, [OTA_TRIGGER_WORD], device_id)
    if not _resp_ok(r):
        raise OtaError("Failed to set OTA trigger flag")

    log("Requesting reset...")
    r = _mb_write(client, REG_RESET_CTRL, [RESET_WORD], device_id)
    if not _resp_ok(r):
        raise OtaError("Failed to request software reset")


def bootloader_responding(client, device_id: int) -> bool:
    """Return True when the bootloader OTA register block responds sensibly."""
    try:
        r = _mb_read(client, BL_REG_STATUS, count=1, device_id=device_id)
    except Exception:
        return False

    regs = getattr(r, "registers", None)
    if not regs or len(regs) < 1:
        return False

    status = regs[0]
    return status in (
        BL_STATUS_IDLE,
        BL_STATUS_READY,
        BL_STATUS_BUSY,
        BL_STATUS_DONE,
        BL_STATUS_ERROR,
    )


# ── Main application ──────────────────────────────────────────────────────────

class BoardGUI(tk.Tk):
    POLL_MS    = 500
    POST_UPGRADE_RECONNECT_DELAY_S = 4.5

    def __init__(self, port: str, slave: int):
        super().__init__()
        self.title("STM32 G4xx Board")
        self.resizable(False, False)

        self._port   = port
        self._slave  = slave
        self._client: ModbusSerialClient | None = None
        self._lock   = threading.Lock()
        self._poll_enabled = True
        self._closing      = False

        self._fb          = bytearray(OLED_BUFSIZE)
        self._raw_mode    = False
        self._bl_mode     = False   # True when connected to bootloader OTA service
        self._draw_tool   = tk.StringVar(value="pen")
        self._pen_size    = tk.IntVar(value=1)
        self._erase_mode  = tk.BooleanVar(value=False)
        self._fw_path     = tk.StringVar(value="")
        self._new_addr    = tk.StringVar(value="")

        self._last_draw_xy: tuple[int, int] | None = None

        self._build_ui()
        self._connect()
        self._schedule_poll()

    # ── UI ────────────────────────────────────────────────────────────────────

    def _build_ui(self) -> None:
        pad = {"padx": 6, "pady": 3}

        # ── Left panel ────────────────────────────────────────────────────────
        left = ttk.Frame(self, padding=8)
        left.grid(row=0, column=0, sticky="nsew")

        # Connection
        ttk.Label(left, text="Connection", font=("", 10, "bold")).grid(
            row=0, column=0, columnspan=2, sticky="w"
        )
        self._lbl_conn = ttk.Label(left, text="Disconnected", foreground="red")
        self._lbl_conn.grid(row=1, column=0, columnspan=2, sticky="w", **pad)

        ttk.Separator(left, orient="horizontal").grid(
            row=2, column=0, columnspan=2, sticky="ew", pady=4
        )

        # Registers
        ttk.Label(left, text="Registers", font=("", 10, "bold")).grid(
            row=3, column=0, columnspan=2, sticky="w"
        )

        def reg_row(row, label):
            ttk.Label(left, text=label).grid(row=row, column=0, sticky="w", **pad)
            v = tk.StringVar(value="--")
            ttk.Label(left, textvariable=v, width=18, anchor="w").grid(
                row=row, column=1, sticky="w", **pad
            )
            return v

        self._v_fw     = reg_row(4, "FW version")
        self._v_uptime = reg_row(5, "Uptime")
        self._v_boots  = reg_row(6, "Boot count")
        self._v_addr   = reg_row(7, "Slave addr")
        self._v_status = reg_row(8, "Status")

        ttk.Separator(left, orient="horizontal").grid(
            row=9, column=0, columnspan=2, sticky="ew", pady=4
        )

        # Slave address
        ttk.Label(left, text="Slave Address", font=("", 10, "bold")).grid(
            row=10, column=0, columnspan=2, sticky="w"
        )
        addr_fr = ttk.Frame(left)
        addr_fr.grid(row=11, column=0, columnspan=2, sticky="w", **pad)
        ttk.Label(addr_fr, text="New addr:").pack(side="left")
        ttk.Entry(addr_fr, textvariable=self._new_addr, width=6).pack(
            side="left", padx=(4, 0)
        )
        ttk.Button(addr_fr, text="Set", width=6,
                   command=self._set_slave_addr).pack(side="left", padx=(4, 0))
        self._v_addr_status = tk.StringVar(value="")
        ttk.Label(left, textvariable=self._v_addr_status, foreground="gray",
                  anchor="w").grid(row=12, column=0, columnspan=2,
                                   sticky="ew", padx=6)

        ttk.Separator(left, orient="horizontal").grid(
            row=13, column=0, columnspan=2, sticky="ew", pady=4
        )

        # LED
        ttk.Label(left, text="LED (PA5)", font=("", 10, "bold")).grid(
            row=14, column=0, columnspan=2, sticky="w"
        )
        self._led_state = tk.BooleanVar(value=False)
        self._btn_led   = ttk.Button(left, text="LED OFF ○", width=14,
                                     command=self._toggle_led)
        self._btn_led.grid(row=15, column=0, columnspan=2, **pad)

        ttk.Separator(left, orient="horizontal").grid(
            row=16, column=0, columnspan=2, sticky="ew", pady=4
        )

        # Bootloader
        ttk.Label(left, text="Bootloader", font=("", 10, "bold")).grid(
            row=17, column=0, columnspan=2, sticky="w"
        )
        ttk.Button(
            left, text="Set OTA flag only", width=22,
            command=self._trigger_ota
        ).grid(row=18, column=0, columnspan=2, **pad)
        self._btn_enter_bl = ttk.Button(
            left, text="Enter BL mode (flag+reset)", width=22,
            command=self._enter_bl_mode
        )
        self._btn_enter_bl.grid(row=19, column=0, columnspan=2, **pad)
        self._btn_proceed_boot = ttk.Button(
            left, text="Proceed boot (send ABORT)", width=22,
            command=self._proceed_boot
        )
        self._btn_proceed_boot.grid(row=20, column=0, columnspan=2, **pad)

        ttk.Separator(left, orient="horizontal").grid(
            row=21, column=0, columnspan=2, sticky="ew", pady=4
        )

        # Firmware upload
        ttk.Label(left, text="Firmware upload", font=("", 10, "bold")).grid(
            row=22, column=0, columnspan=2, sticky="w"
        )
        ttk.Label(left, text="File:").grid(row=23, column=0, sticky="w", **pad)
        ttk.Entry(left, textvariable=self._fw_path, width=20).grid(
            row=23, column=1, sticky="ew", **pad
        )
        ttk.Button(left, text="Browse…", command=self._browse_fw).grid(
            row=24, column=0, columnspan=2, sticky="w", **pad
        )
        self._btn_upload = ttk.Button(
            left, text="Upload to bootloader", width=22,
            command=self._start_upload
        )
        self._btn_upload.grid(row=25, column=0, columnspan=2, **pad)

        self._upload_progress = ttk.Progressbar(
            left, orient="horizontal", length=180, mode="determinate"
        )
        self._upload_progress.grid(row=26, column=0, columnspan=2, pady=(2, 0))

        self._v_upload = tk.StringVar(value="")
        ttk.Label(left, textvariable=self._v_upload, anchor="w",
                  wraplength=190).grid(row=27, column=0, columnspan=2,
                                       sticky="ew", **pad)

        # ── Right panel: display ──────────────────────────────────────────────
        right = ttk.Frame(self, padding=8)
        right.grid(row=0, column=1, sticky="nsew")

        ttk.Label(right, text="OLED Display (128×64)", font=("", 10, "bold")).grid(
            row=0, column=0, columnspan=3, sticky="w"
        )

        mode_fr = ttk.Frame(right)
        mode_fr.grid(row=1, column=0, columnspan=3, sticky="w", pady=2)
        self._btn_mode = ttk.Button(
            mode_fr, text="Switch to Raw (draw) mode",
            command=self._toggle_display_mode
        )
        self._btn_mode.pack(side="left")
        ttk.Button(mode_fr, text="Clear", command=self._clear_canvas).pack(
            side="left", padx=(6, 0)
        )
        ttk.Button(mode_fr, text="Send", command=self._send_fb_threaded).pack(
            side="left", padx=(4, 0)
        )

        # Image persistence controls (save/load/erase in board flash)
        img_fr = ttk.Frame(right)
        img_fr.grid(row=2, column=0, columnspan=3, sticky="w", pady=2)
        ttk.Label(img_fr, text="Flash image:").pack(side="left")
        ttk.Button(img_fr, text="Save to board",
                   command=self._img_save).pack(side="left", padx=(6, 0))
        ttk.Button(img_fr, text="Load from board",
                   command=self._img_load).pack(side="left", padx=(4, 0))
        ttk.Button(img_fr, text="Erase",
                   command=self._img_erase).pack(side="left", padx=(4, 0))
        self._lbl_img = ttk.Label(img_fr, text="", foreground="gray")
        self._lbl_img.pack(side="left", padx=(8, 0))

        tool_fr = ttk.Frame(right)
        tool_fr.grid(row=3, column=0, columnspan=3, sticky="w", pady=2)
        for text, val in [("Pen", "pen"), ("Line", "line"),
                          ("Circle", "circle"), ("Fill", "fill")]:
            ttk.Radiobutton(tool_fr, text=text, variable=self._draw_tool,
                            value=val).pack(side="left", padx=2)
        ttk.Checkbutton(tool_fr, text="Erase",
                        variable=self._erase_mode).pack(side="left", padx=(10, 0))
        ttk.Label(tool_fr, text="Size").pack(side="left", padx=(10, 0))
        ttk.Spinbox(tool_fr, from_=1, to=8, width=3,
                    textvariable=self._pen_size).pack(side="left", padx=2)

        cw = OLED_W * SCALE
        ch = OLED_H * SCALE
        self._canvas = tk.Canvas(
            right, width=cw, height=ch, bg="#111111",
            cursor="crosshair", highlightthickness=1,
            highlightbackground="#444444"
        )
        self._canvas.grid(row=4, column=0, columnspan=3, pady=4)
        self._pixels: list = []

        self._canvas.bind("<ButtonPress-1>",   self._on_press)
        self._canvas.bind("<B1-Motion>",       self._on_drag)
        self._canvas.bind("<ButtonRelease-1>", self._on_release)
        self._drag_start: tuple[int, int] | None = None

        self._disp_status = tk.StringVar(value="Ready")
        ttk.Label(right, textvariable=self._disp_status, anchor="w").grid(
            row=5, column=0, columnspan=3, sticky="ew"
        )

    # ── Coordinate helpers ────────────────────────────────────────────────────

    def _canvas_to_oled(self, cx: int, cy: int) -> tuple[int, int]:
        return (max(0, min(OLED_W - 1, cx // SCALE)),
                max(0, min(OLED_H - 1, cy // SCALE)))

    # ── Canvas rendering ──────────────────────────────────────────────────────

    def _refresh_canvas(self) -> None:
        self._canvas.delete("px")
        self._pixels.clear()
        ON  = "#41F8E8"
        OFF = "#111111"
        for y in range(OLED_H):
            page = y // 8
            bit  = y % 8
            for x in range(OLED_W):
                on = bool(self._fb[page * OLED_W + x] & (1 << bit))
                x1 = x * SCALE
                y1 = y * SCALE
                iid = self._canvas.create_rectangle(
                    x1, y1, x1 + SCALE - 1, y1 + SCALE - 1,
                    fill=ON if on else OFF, outline="", width=0, tags="px"
                )
                self._pixels.append(iid)

    # ── Drawing tools ─────────────────────────────────────────────────────────

    def _on_press(self, event) -> None:
        if not self._raw_mode:
            return
        x, y = self._canvas_to_oled(event.x, event.y)
        self._drag_start   = (x, y)
        self._last_draw_xy = (x, y)
        if self._draw_tool.get() == "pen":
            r  = self._pen_size.get()
            on = not self._erase_mode.get()
            fb_fill_circle(self._fb, x, y, r - 1, on)
            self._refresh_canvas()

    def _on_drag(self, event) -> None:
        if not self._raw_mode:
            return
        x, y = self._canvas_to_oled(event.x, event.y)
        tool = self._draw_tool.get()
        on   = not self._erase_mode.get()
        r    = self._pen_size.get()
        if tool == "pen":
            if self._last_draw_xy:
                lx, ly = self._last_draw_xy
                fb_draw_line(self._fb, lx, ly, x, y, on)
                if r > 1:
                    fb_fill_circle(self._fb, x, y, r - 1, on)
            self._last_draw_xy = (x, y)
            self._refresh_canvas()

    def _on_release(self, event) -> None:
        if not self._raw_mode:
            return
        x, y  = self._canvas_to_oled(event.x, event.y)
        tool  = self._draw_tool.get()
        on    = not self._erase_mode.get()
        r     = self._pen_size.get()
        start = self._drag_start

        if tool == "line" and start:
            fb_draw_line(self._fb, start[0], start[1], x, y, on)
            self._refresh_canvas()
        elif tool == "circle" and start:
            radius = int(math.hypot(abs(x - start[0]), abs(y - start[1])))
            if radius > 0:
                fb_fill_circle(self._fb, start[0], start[1], radius, on)
            self._refresh_canvas()
        elif tool == "fill":
            self._flood_fill(x, y, on)
            self._refresh_canvas()

        self._drag_start   = None
        self._last_draw_xy = None

    def _flood_fill(self, sx: int, sy: int, on: bool) -> None:
        def get(x, y):
            return bool(self._fb[(y // 8) * OLED_W + x] & (1 << (y % 8)))

        target = get(sx, sy)
        if target == on:
            return
        queue   = [(sx, sy)]
        visited = set()
        while queue:
            x, y = queue.pop()
            if (x, y) in visited:
                continue
            if not (0 <= x < OLED_W and 0 <= y < OLED_H):
                continue
            if get(x, y) != target:
                continue
            visited.add((x, y))
            fb_set_pixel(self._fb, x, y, on)
            queue += [(x + 1, y), (x - 1, y), (x, y + 1), (x, y - 1)]

    # ── Display mode ──────────────────────────────────────────────────────────

    def _toggle_display_mode(self) -> None:
        if not self._client:
            return

        # Perform the Modbus write in a background thread to avoid UI hangs
        new_raw = not self._raw_mode
        mode = DISP_MODE_RAW if new_raw else DISP_MODE_AUTO

        # Disable button while switching
        self._btn_mode.configure(state="disabled")
        self._disp_status.set("Switching display mode...")

        def worker():
            try:
                with self._lock:
                    r = _mb_write(self._client, REG_DISP_CTRL, [mode], self._slave)
                ok = _resp_ok(r)
            except Exception as exc:
                ok = False
                err = str(exc)

            def finish():
                # Re-enable button and update UI state based on result
                self._btn_mode.configure(state="normal")
                if ok:
                    self._raw_mode = new_raw
                    self._btn_mode.configure(
                        text="Switch to Auto mode" if self._raw_mode
                             else "Switch to Raw (draw) mode"
                    )
                    self._disp_status.set(
                        "Raw drawing mode ON" if self._raw_mode else "Auto mode ON"
                    )
                else:
                    self._disp_status.set(f"Switch failed{': ' + err if 'err' in locals() else ''}")

            self.after(0, finish)

        threading.Thread(target=worker, daemon=True).start()

    def _clear_canvas(self) -> None:
        self._fb = bytearray(OLED_BUFSIZE)
        self._refresh_canvas()

    def _send_fb_threaded(self) -> None:
        if not self._client or not self._raw_mode:
            self._disp_status.set("Switch to Raw mode first")
            return
        self._disp_status.set("Sending framebuffer…")
        threading.Thread(target=self._send_fb_worker, daemon=True).start()

    def _send_fb_worker(self) -> None:
        with self._lock:
            ok = send_framebuffer(self._client, self._slave, self._fb)
        msg = "Framebuffer sent." if ok else "Send failed -- check connection."
        self.after(0, lambda m=msg: self._disp_status.set(m))

    # ── Connection ────────────────────────────────────────────────────────────

    def _connect(self, *, show_error: bool = True) -> bool:
        try:
            c = ModbusSerialClient(
                port=self._port, baudrate=19200,
                parity="E", stopbits=1, bytesize=8, timeout=1.0,
            )
            if not c.connect():
                raise OSError(f"Cannot open {self._port}")
            self._client = c
            self._lbl_conn.configure(
                text=f"Connected -- {self._port}  slave=0x{self._slave:02X}",
                foreground="green"
            )
            return True
        except OSError as exc:
            self._client = None
            self._lbl_conn.configure(text=str(exc), foreground="red")
            if show_error:
                messagebox.showerror("Connection failed", str(exc))
            return False

    def _disconnect(self) -> None:
        client = self._client
        self._client = None
        if client:
            try:
                client.close()
            except Exception:
                pass

    def _set_polling_enabled(self, enabled: bool) -> None:
        self._poll_enabled = enabled

    # ── Polling ───────────────────────────────────────────────────────────────

    def _schedule_poll(self) -> None:
        self.after(self.POLL_MS, self._poll)

    def _poll(self) -> None:
        if self._poll_enabled and self._client:
            threading.Thread(target=self._poll_worker, daemon=True).start()
        if not self._closing:
            self._schedule_poll()

    def _poll_worker(self) -> None:
        try:
            if not self._poll_enabled or not self._client or self._bl_mode:
                return
            with self._lock:
                if not self._poll_enabled or not self._client or self._bl_mode:
                    return
                r = _mb_read(self._client, REG_DEV_STATUS, 9, self._slave)
            regs = getattr(r, "registers", None)
            if not regs or len(regs) < 9:
                self.after(0, lambda: self._v_status.set("Read error"))
                return

            fw_maj = (regs[REG_FW_VER_MAJ_MIN] >> 8) & 0xFF
            fw_min = regs[REG_FW_VER_MAJ_MIN] & 0xFF
            fw_pat = regs[REG_FW_VER_PATCH]
            uptime = (regs[REG_UPTIME_HI] << 16) | regs[REG_UPTIME_LO]
            boots  = (regs[REG_BOOT_CNT_HI] << 16) | regs[REG_BOOT_CNT_LO]
            addr   = regs[REG_MODBUS_ADDR]
            led    = bool(regs[REG_LED_CTRL] & 1)
            h, m, s = uptime // 3600, (uptime % 3600) // 60, uptime % 60

            def update(fw_maj=fw_maj, fw_min=fw_min, fw_pat=fw_pat,
                       h=h, m=m, s=s, uptime=uptime,
                       boots=boots, addr=addr, led=led):
                self._v_fw.set(f"v{fw_maj}.{fw_min}.{fw_pat}")
                self._v_uptime.set(f"{h:02d}:{m:02d}:{s:02d}  ({uptime} s)")
                self._v_boots.set(str(boots))
                self._v_addr.set(f"0x{addr:02X}  ({addr})")
                self._v_status.set("Running")
                self._led_state.set(led)
                self._btn_led.configure(
                    text="LED ON  ●" if led else "LED OFF ○"
                )

            self.after(0, update)
        except Exception as exc:
            msg = str(exc)
            self.after(0, lambda m=msg: self._v_status.set(f"Error: {m}"))

    # ── Controls ──────────────────────────────────────────────────────────────

    def _toggle_led(self) -> None:
        if not self._client:
            return
        new_val = 0 if self._led_state.get() else 1
        threading.Thread(
            target=lambda: self._write_reg(REG_LED_CTRL, new_val),
            daemon=True
        ).start()

    def _trigger_ota(self) -> None:
        if not self._client:
            return
        if not messagebox.askyesno(
            "Trigger OTA",
            "This writes the OTA trigger flag to flash storage.\n"
            "The bootloader will enter OTA mode on the next reset."
        ):
            return
        threading.Thread(
            target=lambda: self._write_reg(REG_OTA_TRIGGER, OTA_TRIGGER_WORD),
            daemon=True
        ).start()
        self._v_upload.set("OTA flag set.")

    def _write_reg(self, reg: int, value: int) -> None:
        try:
            with self._lock:
                _mb_write(self._client, reg, [value], self._slave)
        except Exception as exc:
            msg = str(exc)
            self.after(0, lambda m=msg: self._v_upload.set(f"Write error: {m}"))

    # ── Slave address update ──────────────────────────────────────────────────

    def _set_slave_addr(self) -> None:
        """Write a new Modbus slave address to the device (app or BL mode)."""
        if not self._client:
            self._v_addr_status.set("Not connected")
            return
        raw = self._new_addr.get().strip()
        try:
            new_addr = int(raw, 0)  # accept dec or 0x hex
        except ValueError:
            self._v_addr_status.set("Invalid (use 1–247 or 0x01–0xF7)")
            return
        if not (1 <= new_addr <= 247):
            self._v_addr_status.set("Out of range (1–247)")
            return

        self._v_addr_status.set("Setting…")

        def worker():
            try:
                with self._lock:
                    # REG_MODBUS_ADDR == BL_REG_SLAVE_ADDR == 0x0008 in both modes
                    r = _mb_write(self._client, REG_MODBUS_ADDR, [new_addr],
                                  self._slave)
                ok = _resp_ok(r)
            except Exception as exc:
                ok = False
                err = str(exc)

            def finish(ok=ok):
                if ok:
                    self._slave = new_addr
                    self._lbl_conn.configure(
                        text=f"Connected -- {self._port}  slave=0x{new_addr:02X}"
                             + (" (bootloader)" if self._bl_mode else ""),
                        foreground="green"
                    )
                    self._v_addr_status.set(f"Set to 0x{new_addr:02X}")
                else:
                    self._v_addr_status.set(
                        f"Failed{': ' + err if 'err' in dir() else ''}"
                    )

            self.after(0, finish)

        threading.Thread(target=worker, daemon=True).start()

    # ── Bootloader mode controls ──────────────────────────────────────────────

    def _enter_bl_mode(self) -> None:
        """Set OTA flag + reset the board, then wait for the bootloader."""
        if not self._client:
            self._v_upload.set("Not connected")
            return
        if not messagebox.askyesno(
            "Enter bootloader mode",
            "Set the OTA trigger flag and reset the board.\n"
            "The bootloader will enter OTA waiting mode.\n\n"
            "Continue?"
        ):
            return

        self._btn_enter_bl.configure(state="disabled")
        self._btn_proceed_boot.configure(state="disabled")
        self._v_upload.set("Entering bootloader mode…")
        threading.Thread(target=self._enter_bl_worker, daemon=True).start()

    def _enter_bl_worker(self) -> None:
        def on_status(msg):
            self.after(0, lambda m=msg: self._v_upload.set(m))

        try:
            self._set_polling_enabled(False)
            with self._lock:
                prepare_board_for_ota(self._client, self._slave,
                                      status_cb=on_status)
            on_status("Reset requested -- waiting for bootloader…")
            time.sleep(0.2)
            with self._lock:
                self._disconnect()

            deadline = time.time() + 20.0
            boot_client = None
            while time.time() < deadline:
                candidate = ModbusSerialClient(
                    port=self._port, baudrate=19200,
                    parity="E", stopbits=1, bytesize=8, timeout=2.0,
                )
                try:
                    if candidate.connect() and bootloader_responding(
                            candidate, self._slave):
                        boot_client = candidate
                        break
                except Exception:
                    pass
                try:
                    candidate.close()
                except Exception:
                    pass
                time.sleep(0.25)

            if boot_client is None:
                raise OtaError("Timed out waiting for bootloader")

            with self._lock:
                self._client = boot_client
            self._bl_mode = True

            def finish():
                self._lbl_conn.configure(
                    text=f"Connected -- {self._port}  slave=0x{self._slave:02X}"
                         " (bootloader)",
                    foreground="blue"
                )
                self._v_upload.set(
                    "Bootloader ready. Change settings, then 'Proceed boot'."
                )
                self._btn_enter_bl.configure(state="normal")
                self._btn_proceed_boot.configure(state="normal")

            self.after(0, finish)

        except OtaError as exc:
            msg = str(exc)
            self._bl_mode = False
            self._set_polling_enabled(True)
            if self._client is None:
                self.after(0, lambda: self._connect(show_error=False))

            def finish_err(m=msg):
                self._v_upload.set(f"Failed: {m}")
                self._btn_enter_bl.configure(state="normal")
                self._btn_proceed_boot.configure(state="normal")

            self.after(0, finish_err)

    def _proceed_boot(self) -> None:
        """Send ABORT to the bootloader so it exits OTA mode and boots normally."""
        if not self._client:
            self._v_upload.set("Not connected")
            return
        if not self._bl_mode:
            self._v_upload.set("Not in bootloader mode")
            return
        self._btn_proceed_boot.configure(state="disabled")
        self._btn_enter_bl.configure(state="disabled")
        self._v_upload.set("Sending ABORT -- bootloader will boot firmware…")
        threading.Thread(target=self._proceed_boot_worker, daemon=True).start()

    def _proceed_boot_worker(self) -> None:
        try:
            with self._lock:
                r = _mb_write(self._client, BL_REG_CTRL, [BL_CTRL_ABORT],
                              self._slave)
            # After ABORT the bootloader exits OTA mode and reboots to firmware.
            # Disconnect and reconnect using the (possibly new) slave address.
            time.sleep(0.2)
            with self._lock:
                self._disconnect()

            self._bl_mode = False
            time.sleep(self.POST_UPGRADE_RECONNECT_DELAY_S)
            self.after(0, lambda: self._connect(show_error=False))
            self._set_polling_enabled(True)

            def finish():
                self._v_upload.set("Boot triggered -- reconnecting to app…")
                self._btn_proceed_boot.configure(state="normal")
                self._btn_enter_bl.configure(state="normal")

            self.after(0, finish)

        except Exception as exc:
            msg = str(exc)
            self._bl_mode = False
            self._set_polling_enabled(True)

            def finish_err(m=msg):
                self._v_upload.set(f"Proceed boot failed: {m}")
                self._btn_proceed_boot.configure(state="normal")
                self._btn_enter_bl.configure(state="normal")

            self.after(0, finish_err)

    # ── Image save / load / erase ─────────────────────────────────────────────

    def _img_save(self) -> None:
        """Save the current local canvas framebuffer to board flash."""
        if not self._client:
            self._lbl_img.configure(text="Not connected", foreground="red")
            return
        if not self._raw_mode:
            self._lbl_img.configure(text="Switch to Raw mode first",
                                    foreground="orange")
            return
        self._lbl_img.configure(text="Saving…", foreground="gray")
        threading.Thread(target=self._img_save_worker, daemon=True).start()

    def _img_save_worker(self) -> None:
        # First send the current canvas to the board, then command save
        with self._lock:
            ok = send_framebuffer(self._client, self._slave, self._fb)
        if not ok:
            self.after(0, lambda: self._lbl_img.configure(
                text="Send failed", foreground="red"))
            return
        with self._lock:
            r = _mb_write(self._client, REG_IMG_CTRL, [IMG_CTRL_SAVE],
                          self._slave)
        ok = _resp_ok(r)
        self.after(0, lambda o=ok: self._lbl_img.configure(
            text="Saved to flash." if o else "Save failed",
            foreground="green" if o else "red"))

    def _img_load(self) -> None:
        """Load saved image from board flash and display it on the canvas."""
        if not self._client:
            self._lbl_img.configure(text="Not connected", foreground="red")
            return
        self._lbl_img.configure(text="Loading…", foreground="gray")
        threading.Thread(target=self._img_load_worker, daemon=True).start()

    def _img_load_worker(self) -> None:
        # Tell the board to load the saved image (it refreshes the display)
        with self._lock:
            r = _mb_write(self._client, REG_IMG_CTRL, [IMG_CTRL_LOAD],
                          self._slave)
        if not _resp_ok(r):
            self.after(0, lambda: self._lbl_img.configure(
                text="Load failed", foreground="red"))
            return

        # Read back the 1024-byte framebuffer in 240-byte chunks (120 regs)
        fb = bytearray(OLED_BUFSIZE)
        chunk_regs = 120
        for reg_off in range(0, OLED_BUFSIZE // 2, chunk_regs):
            actual = min(chunk_regs, OLED_BUFSIZE // 2 - reg_off)
            with self._lock:
                r = _mb_read(self._client, REG_DISP_DATA_BASE + reg_off,
                             actual, self._slave)
            regs = getattr(r, "registers", None)
            if not regs or len(regs) < actual:
                self.after(0, lambda: self._lbl_img.configure(
                    text="Read-back failed", foreground="red"))
                return
            byte_off = reg_off * 2
            for i, v in enumerate(regs):
                fb[byte_off + i * 2]     = (v >> 8) & 0xFF
                fb[byte_off + i * 2 + 1] = v & 0xFF

        # Switch to raw mode and show on canvas
        with self._lock:
            _mb_write(self._client, REG_DISP_CTRL, [DISP_MODE_RAW],
                      self._slave)

        def apply(fb=bytes(fb)):
            self._fb = bytearray(fb)
            self._raw_mode = True
            self._btn_mode.configure(text="Switch to Auto mode")
            self._refresh_canvas()
            self._lbl_img.configure(text="Loaded from flash.", foreground="green")

        self.after(0, apply)

    def _img_erase(self) -> None:
        """Erase the saved image from board flash."""
        if not self._client:
            self._lbl_img.configure(text="Not connected", foreground="red")
            return
        if not messagebox.askyesno("Erase image",
                                   "Erase the saved image from board flash?"):
            return
        self._lbl_img.configure(text="Erasing…", foreground="gray")
        threading.Thread(target=self._img_erase_worker, daemon=True).start()

    def _img_erase_worker(self) -> None:
        with self._lock:
            r = _mb_write(self._client, REG_IMG_CTRL, [IMG_CTRL_ERASE],
                          self._slave)
        ok = _resp_ok(r)
        self.after(0, lambda o=ok: self._lbl_img.configure(
            text="Erased." if o else "Erase failed",
            foreground="green" if o else "red"))

    # ── Firmware upload ───────────────────────────────────────────────────────

    def _browse_fw(self) -> None:
        path = filedialog.askopenfilename(
            title="Select firmware .bin",
            filetypes=[("Binary files", "*.bin"), ("All files", "*.*")]
        )
        if path:
            self._fw_path.set(path)

    def _start_upload(self) -> None:
        path = self._fw_path.get().strip()
        if not path:
            messagebox.showerror("No file", "Select a firmware .bin file first.")
            return
        if not self._client:
            messagebox.showerror("Not connected", "Connect to the board first.")
            return
        if not messagebox.askyesno(
            "Upload firmware",
            f"Upload:\n{path}\n\n"
            "The script will set the OTA flag, reset the board, wait for the\n"
            "bootloader OTA service, and then upload the firmware automatically.\n\n"
            "Continue?"
        ):
            return

        try:
            with open(path, "rb") as f:
                firmware = f.read()
        except OSError as exc:
            messagebox.showerror("File error", str(exc))
            return

        self._btn_upload.configure(state="disabled")
        self._upload_progress["value"] = 0
        self._v_upload.set("Starting upload…")
        threading.Thread(
            target=self._upload_worker,
            args=(firmware,),
            daemon=True
        ).start()

    def _upload_worker(self, firmware: bytes) -> None:
        def on_progress(done, total):
            pct = int(done * 100 / total)
            self.after(0, lambda p=pct, d=done, t=total:
                       (self._upload_progress.__setitem__("value", p),
                        self._v_upload.set(f"{d}/{t} bytes ({p}%)")))

        def on_status(msg):
            self.after(0, lambda m=msg: self._v_upload.set(m))

        upload_complete = False
        try:
            self._set_polling_enabled(False)
            with self._lock:
                prepare_board_for_ota(
                    self._client, self._slave,
                    status_cb=on_status,
                )
            on_status("Reset requested, dropping Modbus session...")
            time.sleep(0.2)

            with self._lock:
                self._disconnect()

            on_status("Waiting for bootloader to reconnect...")
            deadline = time.time() + 20.0
            boot_client = None
            while time.time() < deadline:
                # Use a longer timeout for the OTA client: flash erase/write
                # operations are now deferred (response is immediate), but a
                # generous timeout guards against any transient UART delays.
                candidate = ModbusSerialClient(
                    port=self._port, baudrate=19200,
                    parity="E", stopbits=1, bytesize=8, timeout=2.0,
                )
                try:
                    if candidate.connect() and bootloader_responding(candidate, self._slave):
                        boot_client = candidate
                        break
                except Exception:
                    pass
                try:
                    candidate.close()
                except Exception:
                    pass
                time.sleep(0.25)

            if boot_client is None:
                raise OtaError("Timed out reconnecting to bootloader after reset")

            with self._lock:
                self._client = boot_client
            self._bl_mode = True
            self.after(0, lambda: self._lbl_conn.configure(
                text=f"Connected -- {self._port}  slave=0x{self._slave:02X} (bootloader)",
                foreground="green"
            ))
            self.after(0, lambda: self._upload_progress.__setitem__("value", 5))
            with self._lock:
                ota_upload(
                    self._client, self._slave, firmware,
                    progress_cb=on_progress,
                    status_cb=on_status,
                )
            upload_complete = True
            self._bl_mode = False
            on_status("Upload complete -- board is rebooting.")
            with self._lock:
                self._disconnect()
            self.after(0, lambda: (
                self._upload_progress.__setitem__("value", 100),
                self._lbl_conn.configure(
                    text=f"Rebooting -- waiting for app on {self._port}",
                    foreground="orange"
                ),
                self._btn_upload.configure(state="normal"),
            ))
        except OtaError as exc:
            msg = str(exc)
            self._bl_mode = False
            self.after(0, lambda m=msg: (
                self._v_upload.set(f"Upload failed: {m}"),
                self._btn_upload.configure(state="normal"),
            ))
        finally:
            if upload_complete:
                time.sleep(self.POST_UPGRADE_RECONNECT_DELAY_S)
                self.after(0, lambda: self._connect(show_error=False))
                self._set_polling_enabled(True)
            else:
                self._bl_mode = False
                self._set_polling_enabled(True)
                if self._client is None:
                    self.after(0, lambda: self._connect(show_error=False))

    # ── Cleanup ───────────────────────────────────────────────────────────────

    def on_close(self) -> None:
        self._closing = True
        if self._client:
            try:
                with self._lock:
                    _mb_write(self._client, REG_DISP_CTRL,
                              [DISP_MODE_AUTO], self._slave)
            except Exception:
                pass
            self._disconnect()
        self.destroy()


# ── Entry point ───────────────────────────────────────────────────────────────

def main():
    ap = argparse.ArgumentParser(description="STM32 G4xx board GUI")
    ap.add_argument("port",    nargs="?",
                    help="Serial port (e.g. /dev/ttyUSB0 or COM3)")
    ap.add_argument("--slave", type=int, default=1,
                    help="Modbus slave address (default 1)")
    args = ap.parse_args()

    if not args.port:
        root = tk.Tk()
        root.withdraw()
        import tkinter.simpledialog as sd
        port = sd.askstring(
            "Connect", "Serial port (e.g. /dev/ttyUSB0 or COM3):",
            parent=root
        )
        root.destroy()
        if not port:
            sys.exit(0)
        args.port = port.strip()

    app = BoardGUI(args.port, args.slave)
    app.protocol("WM_DELETE_WINDOW", app.on_close)
    app.mainloop()


if __name__ == "__main__":
    main()
