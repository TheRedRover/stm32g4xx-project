# STM32 G4xx Bootloader + Firmware Project

This repository contains a dual-image STM32G474 project with a secure bootloader
and a Modbus RTU application firmware:

- **`nucleo-g4xx-bootloader/`**: Secure bootloader with Modbus RTU OTA support
- **`nucleo-g4xx-firmware/`**: Main application firmware with Modbus RTU slave
- **`shared/`**: Common headers/sources used by both projects (memory map,
  firmware header, Modbus RTU engine)
- **`scripts/build_image.py`**: Packaging script that creates a ready-to-flash
  image with signed metadata header

## Security

The bootloader performs integrity and authenticity checks before booting
firmware: CRC32 verification, SHA-256 hashing, and ECDSA P-256 signature
verification (micro-ecc/uECC). A built-in public key is embedded into the
bootloader binary at build time and used to verify the firmware signature.

The image format is driven by:

- `shared/Inc/memory_map.h` (flash layout and slot addresses)
- `shared/Inc/fw_header.h` (128-byte firmware header definition)

## Flash layout

From `shared/Inc/memory_map.h`:

```
BANK 1 (0x08000000 – 0x0803FFFF, 256 KB)
  0x08000000  Bootloader          32 KB
  0x08008000  Firmware header      128 B  (fw_header_t)
  0x08008080  Firmware payload    ~216 KB
  0x0803E000  Storage              8 KB   (primary copy)

BANK 2 (0x08040000 – 0x0807FFFF, 256 KB)  - mirror layout
  0x08040000  Bootloader twin     32 KB
  0x08048000  Firmware header      128 B
  0x08048080  Firmware payload    ~216 KB
  0x0807E000  Storage              8 KB   (mirror copy)
```

Storage (slave address, boot count, OTA trigger) is written to both copies on
every update; the bootloader reads the primary copy and falls back to the mirror
if invalid. The OTA erase range ends exactly at the storage page boundary --
storage is never erased by an OTA update.

## Modbus RTU interface

Both the bootloader and the firmware expose a Modbus RTU slave on **USART1**:

| Parameter    | Value            |
|--------------|------------------|
| Baud rate    | 19200            |
| Data bits    | 8                |
| Parity       | Even             |
| Stop bits    | 1                |
| Bus standard | RS-485 (half-duplex, DE on PA12) |
| Pins         | PA9 TX / PA10 RX / PA12 DE       |
| Slave address| 0x01 (default, stored in flash, writable via reg 0x0008/0x000A) |

### Firmware register map (application, slave 0x01)

FC03 read / FC16 write where marked RW or W:

| Address | Name           | R/W | Description                                            |
|---------|----------------|-----|--------------------------------------------------------|
| 0x0000  | DEV_STATUS     |  R  | 0x0000 = running normally                              |
| 0x0001  | FW_VER_MAJ_MIN |  R  | `(major << 8) \| minor` from firmware header          |
| 0x0002  | FW_VER_PATCH   |  R  | Patch version from firmware header                     |
| 0x0003  | UPTIME_HI      |  R  | Uptime in seconds, upper 16 bits                       |
| 0x0004  | UPTIME_LO      |  R  | Uptime in seconds, lower 16 bits                       |
| 0x0005  | LED_CTRL       | RW  | Bit 0: 1 = LED on (PA5), 0 = off                      |
| 0x0006  | TEMPERATURE    | RW  | Temperature in 0.1 °C units, signed (e.g. 235 = 23.5 °C) |
| 0x0007  | HUMIDITY       | RW  | Relative humidity in 0.1 % units (e.g. 456 = 45.6 %) |
| 0x0008  | MODBUS_ADDR    | RW  | Slave address (1–247); write persists to flash storage |
| 0x0009  | OTA_TRIGGER    |  W  | Write 0xBEEF -> bootloader enters OTA on next boot      |
| 0x000E  | RESET_CTRL     |  W  | Write 0xDEAD -> firmware performs a software reset      |

### Bootloader OTA register map (slave 0x01)

FC03 read / FC16 write where marked W or RW:

| Address       | Name            | R/W | Description                                    |
|---------------|-----------------|-----|------------------------------------------------|
| 0x0000        | OTA_CTRL        |  W  | 0xA55A = begin, 0x5AA5 = commit, 0 = abort    |
| 0x0001        | OTA_STATUS      |  R  | 0=idle 1=ready 2=busy 3=done 4=error           |
| 0x0002        | OTA_FW_SIZE_HI  |  W  | Total image size (header+fw), upper 16 bits    |
| 0x0003        | OTA_FW_SIZE_LO  |  W  | Total image size, lower 16 bits                |
| 0x0004        | OTA_CHUNK_OFF_HI|  W  | Chunk byte offset from slot base, upper 16     |
| 0x0005        | OTA_CHUNK_OFF_LO|  W  | Chunk byte offset from slot base, lower 16     |
| 0x0006        | OTA_CHUNK_LEN   |  W  | Chunk byte count (1–240, must be multiple of 8)|
| 0x0007        | OTA_ERROR       |  R  | Error code (0=none 1=size 2=offset 3=len 4=flash 5=validation) |
| 0x0008        | OTA_SLAVE_ADDR  | RW  | Slave address (1–247); write persists to flash; **same address as APP_REG_MODBUS_ADDR** |
| 0x0009        | OTA_BOOT_CNT_HI |  R  | Total boot count, upper 16 bits                |
| 0x000A        | OTA_BOOT_CNT_LO |  R  | Total boot count, lower 16 bits                |
| 0x000B        | OTA_PROGRESS_HI |  R  | Bytes written so far, upper 16 bits            |
| 0x000C        | OTA_PROGRESS_LO |  R  | Bytes written so far, lower 16 bits            |
| 0x0010–0x0087 | OTA_DATA[0..119]|  W  | 120 registers = 240 bytes of chunk data        |

#### OTA session protocol

1. Write `OTA_FW_SIZE_HI` and `OTA_FW_SIZE_LO` at 0x0002 to set the total image size.
2. Write `OTA_CTRL = 0xA55A` at 0x0000 to begin. The bootloader erases the
   inactive slot and sets `OTA_STATUS` to READY (0x0001).
3. For each chunk of up to 240 bytes:
   - Write `OTA_CHUNK_OFF_HI`, `OTA_CHUNK_OFF_LO`, `OTA_CHUNK_LEN` at 0x0004 (FC16).
   - Write `OTA_DATA[0 .. ceil(chunk_len/2)-1]` at 0x0010 (FC16). This triggers
     the flash write for that chunk.
   - Read `OTA_STATUS` at 0x0001 and wait until it returns READY (0x0001).
4. Write `OTA_CTRL = 0x5AA5` at 0x0000 to commit. The bootloader validates the
   CRC-32 and ECDSA P-256 signature, then resets the MCU. On the next boot the
   new firmware is selected automatically.

The `_OTA.bin` file produced by the firmware build (header + signed payload) is
the image to transfer; split it into 240-byte chunks and send each chunk in
order starting at offset 0.

#### Boot window and OTA trigger

On every power-up the bootloader opens a **3-second Modbus OTA window** before
jumping to firmware. Send `OTA_CTRL = 0xA55A` within this window to trigger an
OTA session instead of booting.

The firmware can also request an immediate OTA session on the next boot by
writing `0xBEEF` to register `0x0009` (OTA_TRIGGER). The bootloader detects this
flag in flash storage, clears it, and then waits **indefinitely** for a Modbus
OTA session -- skipping the 3-second timeout entirely.

For host-side tools, the firmware also exposes `RESET_CTRL` at register
`0x000E`. Writing `0xDEAD` triggers a deferred `NVIC_SystemReset()` after the
Modbus response is sent and any pending storage write is flushed. This lets the
Python uploader automate the full sequence: set OTA flag -> reset -> upload
firmware.

If no valid firmware exists the bootloader enters `Fallback_Loop`, which waits
**indefinitely** for an OTA image over Modbus.

## Hardware connections

### RS-485 / Modbus transceiver

Connect a half-duplex RS-485 transceiver (e.g. MAX485, SP3485) to the following
Nucleo pins:

| Nucleo pin | Signal  | Transceiver pin |
|------------|---------|-----------------|
| PA9        | TX      | DI              |
| PA10       | RX      | RO              |
| PA12       | DE / RE | DE + RE (tied)  |
| GND        | GND     | GND             |
| 3V3        | VCC     | VCC             |

A and B lines of the transceiver connect to the RS-485 bus.

### SSD1306 OLED display (128×64, I2C)

| Nucleo pin | I2C2 signal | OLED pin |
|------------|-------------|----------|
| PC4        | SCL         | SCK/SCL  |
| PA8        | SDA         | SDA      |
| 3V3        | —           | VCC      |
| GND        | —           | GND      |

The display address defaults to `0x3C` (SA0 low). Both lines need 4.7 kΩ
pull-up resistors to 3.3 V if not already present on the display module.

### On-board LED

| Nucleo pin | Function                              |
|------------|---------------------------------------|
| PA5        | User LED (Modbus register `LED_CTRL`) |

## Prerequisites

Install tools required by both build and packaging:

- `cmake` (with preset support)
- `ninja`
- Arm GNU toolchain in PATH (`arm-none-eabi-gcc`, `arm-none-eabi-objcopy`, …)
- `python3`
- `srec_cat` (from the SRecord package)
- `git` (optional but recommended for embedded hash metadata)
- `pip install ecdsa` (used by `scripts/build_image.py` to produce ECDSA P-256
  signatures)
- `openssl` (recommended for generating ECDSA P-256 key pairs)

## Build binaries

From repository root:

### 1) Build bootloader (Release)

```bash
cd nucleo-g4xx-bootloader
cmake --preset Release
cmake --build --preset Release
```

Artifacts are generated in `nucleo-g4xx-bootloader/build/Release/` with names
like:

- `nucleo-g4xx-bootloader_<git>_<timestamp>.bin`
- `nucleo-g4xx-bootloader_<git>_<timestamp>.hex`

### 2) Build firmware (Release)

```bash
cd ../nucleo-g4xx-firmware
cmake --preset Release
cmake --build --preset Release
```

Artifacts are generated in `nucleo-g4xx-firmware/build/Release/` with names
like:

- `nucleo-g4xx-firmware_<git>_<timestamp>.bin`
- `nucleo-g4xx-firmware_<git>_<timestamp>.hex`
- `nucleo-g4xx-firmware_<git>_<timestamp>_OTA.bin` ← use this for OTA updates

> The `_OTA.bin` file is a signed image (128-byte header + firmware payload)
> ready to be transferred via the Modbus OTA protocol described above.

## Generate a combined image (manual script usage)

Use the script directly when you want full control or a single bootloader +
firmware binary for initial programming.

From repository root:

```bash
python3 scripts/build_image.py \
  --fw nucleo-g4xx-firmware/build/Release/nucleo-g4xx-firmware_*.bin \
  --bl nucleo-g4xx-bootloader/build/Release/nucleo-g4xx-bootloader_*.bin \
  --key secrets/keys/private_key.pem \
  --mem-map shared/Inc/memory_map.h \
  --struct-hdr shared/Inc/fw_header.h \
  --version 1.0.0 \
  --git-auto \
  --out firmware/first_release.bin
```

What this command does:

1. Reads memory layout macros from `memory_map.h`
2. Reads `FW_MAGIC_NUMBER` from `fw_header.h`
3. Builds a 128-byte firmware header with:
   - magic, firmware size, packed version (`Major.Minor.Patch`)
   - firmware CRC32, timestamp, git hash
   - ECDSA P-256 signature (raw r|s, 64 bytes) at offset 0
4. Uses `srec_cat` to stitch bootloader + header + firmware
5. Produces output as `.bin` or `.hex` depending on `--out`

## Script options

`build_image.py` supports:

- `--fw` (required): firmware binary
- `--bl` (optional): bootloader binary
- `--mem-map` (required): path to memory map header
- `--struct-hdr` (required): path to firmware header definition
- `--out` (required): output file (`.bin` or `.hex`)
- `--version`: semantic version in `X.Y` or `X.Y.Z` (default `1.0.0`)
- `--git-hash`: explicit 8-char hash (default `00000000`)
- `--git-auto`: fetch hash from current git repository
- `--key` (required): ECDSA P-256 private key file (PEM or DER)

## Security / Signing workflow

Generate an ECDSA P-256 keypair if you don't have one:

```bash
openssl ecparam -name prime256v1 -genkey -noout -out secrets/keys/private_key.pem
openssl ec -in secrets/keys/private_key.pem -pubout -out secrets/keys/public_key.pem
```

- The `nucleo-g4xx-bootloader` CMake flow extracts the raw 64-byte uncompressed
  public key from `secrets/keys/private_key.pem` at build time and generates
  `generated/public_key.c` which defines `g_public_key[64]`.
- When building firmware, the same private key signs the `_OTA.bin` image.
- The bootloader verifies the signature at runtime before booting **and** before
  committing an OTA update.

## Bootloader flow

1. **First-boot check** (`FB_RunFirstBootProcess`): verifies that the bootloader
   copy in Bank 2 matches Bank 1. If missing or corrupt and not write-protected,
   it is replicated automatically.

2. **Load persistent storage** (`Storage_Read`): reads the slave address and OTA
   trigger flag from flash.

3. **OTA window** (`ModbusOTA_Run`): if the OTA trigger flag was set, it is
   cleared and the bootloader waits indefinitely for a Modbus OTA session. Otherwise
   a 500 ms window is opened. If `OTA_CTRL_BEGIN` arrives within the window the
   session proceeds; if the window expires, boot continues.

4. **Choose firmware** (`Boot_ChooseBankToBoot`): compares the version numbers and
   validates the cryptographic signatures of both slots.
   - If Slot 2 is newer and valid: `Boot_ToggleBank()` flips the `BFB2` option
     byte and resets the MCU. After reset, Slot 2 is now Slot 1 and booted
     directly.
   - If Slot 1 is valid: `Boot_JumpToApplication(FW_1_ADDR)` hands control to the
     firmware.
   - If neither slot is valid: `Fallback_Loop()` waits indefinitely for a new
     firmware image over Modbus.

5. **The bootloader never returns** from `Boot_JumpToApplication` or
   `Fallback_Loop` under normal circumstances.

## Notes

- The bootloader validates firmware in order: header magic and size, then CRC-32,
  then SHA-256, then ECDSA P-256 signature. All checks must pass before the MCU
  jumps to firmware or accepts an OTA commit.
- The Modbus RTU engine (`shared/Src/modbus_rtu.c`) is HAL-independent and shared
  by both sub-projects; each project provides its own UART transport layer.
- The bootloader and firmware share the same slave address because they never run
  simultaneously. The address is read from flash storage on each boot and defaults
  to 0x01. It can be changed at runtime by writing to register 0x0008 in either
  mode (both services use the same register address); the new value is persisted to
  flash immediately.
- Boot count and the last booted firmware version are updated in storage by the
  bootloader just before jumping to the application. The firmware exposes these via
  registers 0x0006/0x0007 (BOOT_CNT_HI/LO).
- The OLED display (SSD1306 128x64 on I2C2) shows firmware version, uptime, LED
  state, boot count, and slave address, refreshing every 500 ms.
