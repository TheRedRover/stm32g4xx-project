# Modbus RTU Implementation

This document describes the complete Modbus RTU implementation used across both
the bootloader and the firmware sub-projects. It covers physical-layer choices,
frame format, the shared engine, and the two higher-level services built on top
of it.

## Table of Contents

1. [Architecture overview](#1-architecture-overview)
2. [Physical layer](#2-physical-layer)
3. [RTU frame format](#3-rtu-frame-format)
4. [CRC-16 algorithm](#4-crc-16-algorithm)
5. [Timing model](#5-timing-model)
6. [Shared engine -- `modbus_rtu.c`](#6-shared-engine--modbus_rtuc) 7.
   [Bootloader OTA service -- `modbus_ota.c`](#7-bootloader-ota-service--modbus_otac)
   8.
   [Firmware app service -- `modbus_app.c`](#8-firmware-app-service--modbus_appc)
9. [Shared slave address and storage](#9-shared-slave-address-and-storage)
10. [OTA trigger mechanism](#10-ota-trigger-mechanism)
11. [Raw display mode](#11-raw-display-mode)
12. [Error handling summary](#12-error-handling-summary)



## 1. Architecture Overview

The stack has three layers.

**Transport layer** -- USART1 runs in RS-485 half-duplex mode on PA9 (TX), PA10
(RX), and PA12 (DE, hardware-controlled). The host PC connects over a
USB-to-RS485 adapter and communicates using pymodbus, mbpoll, or `board_gui.py`.

**Engine** -- `shared/Src/modbus_rtu.c` is a HAL-independent module that
operates on plain byte buffers. It implements CRC calculation, address
filtering, function code dispatch, and response framing. It has no knowledge of
UART, flash, or application state.

**Service layer** -- each sub-project provides its own set of register
callbacks:
- `modbus_ota.c` (bootloader): handles OTA registers -- flash erase, chunk
  write, boot control, and slave address persistence.
- `modbus_app.c` (firmware): handles application registers -- LED control,
  uptime, firmware version, OLED framebuffer, and OTA trigger.

Both services use the same engine and plug in through the same `modbus_slave_t`
descriptor.



## 2. Physical Layer

| Parameter | Value              | Notes                                           |
|-----------|--------------------|-------------------------------------------------|
| Standard  | RS-485 half-duplex | 2-wire + GND                                    |
| MCU UART  | USART1             | initialized with `HAL_RS485Ex_Init`             |
| TX pin    | PA9                | AF7                                             |
| RX pin    | PA10               | AF7                                             |
| DE pin    | PA12               | driven HIGH during TX automatically by hardware |
| Baud rate | 19 200             |                                                 |
| Data bits | 8                  |                                                 |
| Parity    | Even               | 9th bit is the even parity bit                  |
| Stop bits | 1                  |                                                 |
| Notation  | 8E1                |                                                 |

`HAL_RS485Ex_Init` configures the UART so that the DE (Driver Enable) pin is
asserted automatically during every TX byte. There is no GPIO toggling in
software.

At 19 200 baud with even parity each character occupies 11 bits: 1 start, 8
data, 1 parity, 1 stop. One character time is therefore 11 / 19 200, which is
roughly 573 µs.



## 3. RTU Frame Format

All communication uses **Modbus RTU** framing -- binary encoding with
silence-based frame delimiters rather than special start/stop characters.

### Request frame layout (master to slave)

```
Byte 0        Byte 1         Bytes 2..N-3   Byte N-2   Byte N-1
+------------+-------------+--------------+----------+----------+
| Slave addr | Function code|    Data      | CRC low  | CRC high |
+------------+-------------+--------------+----------+----------+
```

### FC 0x03 -- Read Holding Registers

```
Request  (8 bytes):  [addr] [03] [start_hi] [start_lo] [count_hi] [count_lo] [crc_lo] [crc_hi]
Response (5 + 2*N):  [addr] [03] [byte_count = 2*N] [reg0_hi] [reg0_lo] ... [crc_lo] [crc_hi]
```

`byte_count` equals `count * 2` because each register is 16 bits and each
register is transmitted MSB-first (big-endian).

### FC 0x10 -- Write Multiple Registers

```
Request  (9 + 2*N):  [addr] [10] [start_hi] [start_lo] [count_hi] [count_lo] [byte_count = 2*N]
                     [data0_hi] [data0_lo] ... [dataN_hi] [dataN_lo] [crc_lo] [crc_hi]
Response (8 bytes):  [addr] [10] [start_hi] [start_lo] [count_hi] [count_lo] [crc_lo] [crc_hi]
```

The response echoes the start address and register count back to the master.

### Exception response

When a callback returns a non-zero exception code, the engine sends a 5-byte
exception response instead of a normal reply:

```
[addr] [fc | 0x80] [exception_code] [crc_lo] [crc_hi]
```

Setting bit 7 of the function code tells the master that an error occurred.



## 4. CRC-16 Algorithm

Modbus RTU uses **CRC-16/ARC** (also known as CRC-16/IBM):

| Parameter     | Value                       |
|---------------|-----------------------------|
| Polynomial    | 0x8005                      |
| Reflected     | Yes (both input and output) |
| Initial value | 0xFFFF                      |
| Final XOR     | 0x0000                      |

Because input and output are both reflected, the implementation processes bits
LSB-first using the reflected polynomial `0xA001` (which is the bit-mirror of
`0x8005`):

```c
uint16_t crc = 0xFFFFU;
for (size_t i = 0; i < len; i++) {
    crc ^= (uint16_t)data[i];
    for (int b = 0; b < 8; b++) {
        if (crc & 1U)
            crc = (crc >> 1) ^ 0xA001U;
        else
            crc >>= 1;
    }
}
```

The CRC is appended to the frame **low byte first** -- this is the only place in
the Modbus protocol where little-endian byte order is used. Register addresses
and register values are all big-endian.

To verify a received frame, compute the CRC over all bytes except the final two,
then compare the result against those two trailing bytes.



## 5. Timing Model

### Inter-frame gap

Modbus RTU uses silence to delimit frames. A gap of at least 3.5 character times
without any received byte marks the end of one frame and the start of the next.

At 19 200 baud 8E1, one character time is about 573 µs, so 3.5 characters is
roughly 2.0 ms.

### How frame boundaries are detected

Reception uses `HAL_UART_Receive` in blocking mode with a 2 ms per-byte timeout:

1. Wait for the first byte with a caller-supplied timeout (for example 500 ms
   during the boot window, or no timeout at all in fallback mode).
2. Once the first byte arrives, read subsequent bytes one at a time with a 2 ms
   timeout each.
3. When `HAL_UART_Receive` times out -- meaning no byte arrived within 2 ms --
   the accumulated buffer is treated as one complete frame.

This approach trades a tiny amount of timing precision for simplicity. At 19 200
baud the 2 ms timeout coincides exactly with the Modbus inter-frame gap.

### Response turnaround

After the master finishes transmitting its request, it waits at least 3.5
character times before expecting a response. The implementation responds
synchronously inside the polling loop: by the time `HAL_UART_Receive` detects
the gap and returns, the master has already switched the bus to receive mode, so
the immediate `HAL_UART_Transmit` response lands within the expected window.



## 6. Shared Engine -- `modbus_rtu.c`

**Source:** `shared/Src/modbus_rtu.c`  
**Header:** `shared/Inc/modbus_rtu.h`

### Modbus_CRC16

Computes the Modbus CRC-16/ARC over a byte buffer. Called twice per frame: once
to verify the incoming request, and once to append the CRC to the outgoing
response.

### Modbus_ProcessFrame

The single entry point for all frame handling. It works through the following
steps in order:

1. **Length check.** The frame must be at least 6 bytes (address, function code,
   2 data bytes, 2 CRC bytes). Shorter frames are silently discarded and the
   function returns 0.
2. **Address filter.** If the slave address byte does not match `slave_addr`,
   the frame is silently discarded and the function returns 0.
3. **CRC verification.** The two trailing bytes are extracted as a little-endian
   CRC value. The CRC is computed over all preceding bytes and compared. A
   mismatch results in a silent discard.
4. **Function code dispatch.** FC 0x03 decodes the start address and count,
   calls `read_regs`, and packs the register values into the response. FC 0x10
   decodes start, count, and byte count, validates that
   `byte_count == count * 2`, extracts the register values, and calls
   `write_regs`. Any other function code produces an exception response with
   code 0x01 (Illegal Function).
5. **Exception check.** If the callback returned a non-zero value, the engine
   replaces the normal response with a 5-byte exception response.
6. **CRC append.** The CRC of the complete response is computed and appended
   little-endian.
7. **Return `tx_len`.** The caller transmits exactly this many bytes. A return
   value of 0 means nothing should be sent.

### Callback contract

```c
typedef struct {
    uint8_t slave_addr;
    uint8_t (*read_regs )(uint16_t start, uint16_t count, uint16_t *out);
    uint8_t (*write_regs)(uint16_t start, uint16_t count, const uint16_t *in);
} modbus_slave_t;
```

Both callbacks receive register indices, not byte offsets. Return
`MODBUS_EX_NONE` (0) for success, or any `MODBUS_EX_*` value to trigger an
exception response. The engine provides a stack-allocated `uint16_t regs[125]`
buffer for FC03 reads and `uint16_t regs[123]` for FC16 writes; callbacks must
not request more registers than these limits.



## 7. Bootloader OTA Service -- `modbus_ota.c`

**Source:** `nucleo-g4xx-bootloader/Core/Src/modbus_ota.c`  
**Header:** `nucleo-g4xx-bootloader/Core/Inc/modbus_ota.h`

### Register map

| Address       | Name             | R/W | Description                                                                                |
|---------------|------------------|-----|--------------------------------------------------------------------------------------------|
| 0x0000        | OTA_CTRL         | W   | Control word (see below)                                                                   |
| 0x0001        | OTA_STATUS       | R   | State machine status (see below)                                                           |
| 0x0002        | OTA_FW_SIZE_HI   | W   | Total image size, upper 16 bits                                                            |
| 0x0003        | OTA_FW_SIZE_LO   | W   | Total image size, lower 16 bits                                                            |
| 0x0004        | OTA_CHUNK_OFF_HI | W   | Chunk byte offset from slot base, upper 16 bits                                            |
| 0x0005        | OTA_CHUNK_OFF_LO | W   | Chunk byte offset from slot base, lower 16 bits                                            |
| 0x0006        | OTA_CHUNK_LEN    | W   | Chunk byte count (1–240, must be a multiple of 8)                                          |
| 0x0007        | OTA_ERROR        | R   | Last error code (see below)                                                                |
| 0x0008        | OTA_SLAVE_ADDR   | RW  | Modbus slave address (1–247), persists to storage; **same address as APP_REG_MODBUS_ADDR** |
| 0x0009        | OTA_BOOT_CNT_HI  | R   | Total boot count, upper 16 bits                                                            |
| 0x000A        | OTA_BOOT_CNT_LO  | R   | Total boot count, lower 16 bits                                                            |
| 0x000B        | OTA_PROGRESS_HI  | R   | Bytes programmed so far, upper 16 bits                                                     |
| 0x000C        | OTA_PROGRESS_LO  | R   | Bytes programmed so far, lower 16 bits                                                     |
| 0x0010–0x0087 | OTA_DATA[0..119] | W   | Chunk payload (120 registers = 240 bytes)                                                  |

### Control words (OTA_CTRL)

| Value  | Name            | Effect                                                                   |
|--------|-----------------|--------------------------------------------------------------------------|
| 0xA55A | OTA_CTRL_BEGIN  | Validate size, erase inactive slot (deferred), set STATUS = BUSY         |
| 0x5AA5 | OTA_CTRL_COMMIT | Validate image with `Boot_ValidateSlot`, reset MCU on success (deferred) |
| 0x0000 | OTA_CTRL_ABORT  | Return to IDLE; `ModbusOTA_Run` returns to its caller                    |

### Status codes (OTA_STATUS)

| Value | Name         | Meaning                                              |
|-------|--------------|------------------------------------------------------|
| 0     | STATUS_IDLE  | Waiting for OTA_CTRL_BEGIN                           |
| 1     | STATUS_READY | Slot erased or chunk programmed; accepting data      |
| 2     | STATUS_BUSY  | Flash erase or program in progress                   |
| 3     | STATUS_DONE  | All bytes received; bytes_written reached total_size |
| 4     | STATUS_ERROR | Error -- read OTA_ERROR for details                  |

### Error codes (OTA_ERROR)

| Value | Name           | Cause                                                    |
|-------|----------------|----------------------------------------------------------|
| 0     | ERR_NONE       | No error                                                 |
| 1     | ERR_SIZE       | Image size is 0 or exceeds slot capacity                 |
| 2     | ERR_OFFSET     | Chunk offset plus length would overflow the slot         |
| 3     | ERR_CHUNK_LEN  | chunk_len is 0, greater than 240, or not a multiple of 8 |
| 4     | ERR_FLASH      | HAL flash erase or program returned an error             |
| 5     | ERR_VALIDATION | `Boot_ValidateSlot` rejected the image                   |
| 6     | ERR_BL_TWIN    | Bootloader twin invalid; bank switch was aborted         |
| 7     | ERR_NOT_READY  | Data chunk or commit received before BEGIN               |

### OTA state machine

The OTA service starts in IDLE. Receiving `OTA_CTRL_BEGIN` with a valid size
moves it to BUSY while the inactive slot is erased. Once the erase finishes the
state becomes READY, and the service accepts chunk data.

Writing to the data registers (0x0010 onward) triggers a flash write for that
chunk. The state briefly becomes BUSY again while the write runs, then returns
to READY. If the total bytes written reaches the declared image size, the state
becomes DONE.

Sending `OTA_CTRL_COMMIT` from READY or DONE triggers `Boot_ValidateSlot` on the
written image. If validation passes, the MCU resets after the response is
transmitted. If validation fails, the state becomes ERROR with ERR_VALIDATION.

Any flash operation failure moves the state to ERROR with ERR_FLASH.
`OTA_CTRL_ABORT` is accepted in any state and causes `ModbusOTA_Run` to return.
`OTA_CTRL_BEGIN` is also accepted in the READY state to restart the session and
re-erase the slot.

### Chunk write trigger

A chunk write is triggered when the master writes the first data register
(`OTA_DATA[0]` at address 0x0010). The convention is two separate FC16
transactions:

```
Transaction 1:  FC16 registers 0x0004–0x0006  -- set offset and length
Transaction 2:  FC16 registers 0x0010–0x0087  -- data (triggers flash write)
```

Writing data and metadata in a single FC16 starting at register 0x0000 also
works as long as address 0x0010 is written last, which it will be since FC16
writes registers in ascending address order.

### Flash alignment

STM32G4 requires 8-byte (doubleword) aligned flash writes. `OTA_CHUNK_LEN` must
therefore be a multiple of 8. The `ota_flash_write` function always programs in
8-byte units; a final short chunk is padded with `0xFF` bytes to the next 8-byte
boundary before programming.

### Boot window and fallback timeouts

`ModbusOTA_Run` is called with different `first_byte_timeout_ms` values
depending on context:

| Context         | Timeout         | Behaviour                                |
|-----------------|-----------------|------------------------------------------|
| Normal boot     | 500 ms          | Returns after 500 ms if no BEGIN arrives |
| OTA trigger set | `HAL_MAX_DELAY` | Waits indefinitely                       |
| Fallback_Loop   | `HAL_MAX_DELAY` | Waits indefinitely; retries after ABORT  |

Once `OTA_CTRL_BEGIN` is received and the session is active, the per-frame
first-byte timeout is automatically raised to `HAL_MAX_DELAY` so a slow chunk
sender cannot accidentally time out the session.

### Storage flush after response

Writing `OTA_SLAVE_ADDR` stores the new address in RAM immediately but defers
the flash write. The flush happens in the service loop after `HAL_UART_Transmit`
returns, so the Modbus response is fully transmitted before the flash
erase-and-program sequence begins. This prevents a response timeout on the
master.



## 8. Firmware App Service -- `modbus_app.c`

**Source:** `nucleo-g4xx-firmware/Core/Src/modbus_app.c`  
**Header:** `nucleo-g4xx-firmware/Core/Inc/modbus_app.h`

### Register map

| Address       | Name              | R/W | Description                                              |
|---------------|-------------------|-----|----------------------------------------------------------|
| 0x0000        | DEV_STATUS        | R   | 0x0000 = running normally                                |
| 0x0001        | FW_VER_MAJ_MIN    | R   | `(major << 8) \| minor` from firmware header             |
| 0x0002        | FW_VER_PATCH      | R   | Patch version from firmware header                       |
| 0x0003        | UPTIME_HI         | R   | Uptime in seconds, upper 16 bits                         |
| 0x0004        | UPTIME_LO         | R   | Uptime in seconds, lower 16 bits                         |
| 0x0005        | LED_CTRL          | RW  | Bit 0: 1 = LED on (PA5), 0 = off                         |
| 0x0006        | BOOT_CNT_HI       | R   | Total boot count from storage, upper 16 bits             |
| 0x0007        | BOOT_CNT_LO       | R   | Total boot count from storage, lower 16 bits             |
| 0x0008        | MODBUS_ADDR       | RW  | Slave address (1–247); write persists to flash           |
| 0x0009        | OTA_TRIGGER       | W   | Write 0xBEEF to set the OTA trigger in storage           |
| 0x000A        | DISP_CTRL         | RW  | 0 = auto (firmware-driven), 1 = raw (PC framebuffer)     |
| 0x000B        | DISP_OFF          | W   | Byte offset for the next display chunk (0–1023)          |
| 0x000C        | DISP_LEN          | W   | Byte count for the next display chunk                    |
| 0x0010–0x0087 | DISP_DATA[0..119] | W   | Chunk payload; write triggers `SSD1306_WriteFramebuffer` |

### Non-blocking polling

`ModbusApp_Poll()` is designed to return quickly when no Modbus frame is
present:

1. Refresh uptime registers from `HAL_GetTick()`.
2. Call `HAL_UART_Receive` with a 2 ms timeout. If the bus is idle, this returns
   immediately and the function exits.
3. If a byte arrived, keep reading bytes with the same 2 ms timeout until the
   inter-frame gap is detected.
4. Call `Modbus_ProcessFrame` and transmit any response.
5. If a storage write is pending (slave address or OTA trigger was changed),
   flush it to flash now -- after the response, so the Modbus reply is never
   delayed by flash operations.

With an idle bus the typical call overhead is about 2 ms (one `HAL_UART_Receive`
timeout). This lets the main loop run at roughly 500 Hz, including display
refresh and other tasks, without any RTOS.

### Storage write deferral

Changes to `MODBUS_ADDR` and `OTA_TRIGGER` are applied to the in-RAM `s_storage`
struct right away, but the flash write is deferred until after the Modbus
response is sent. Flash erase-and-program on STM32G4 takes several milliseconds;
doing it inside the register callback would cause the master to time out before
receiving the response.

### Display raw mode (DISP_CTRL = 1)

When the PC writes `DISP_CTRL = 1`, the firmware stops refreshing the OLED with
its own register data and instead accepts raw framebuffer chunks through
`DISP_DATA`. The write protocol mirrors the OTA chunk protocol:

1. Write `DISP_OFF` and `DISP_LEN` to set the target offset and byte count.
2. Write `DISP_DATA[0..N]` starting at 0x0010. This triggers the update: the
   big-endian register pairs are unpacked back into bytes,
   `SSD1306_WriteFramebuffer(offset, bytes, len)` copies them into the local
   1024-byte buffer, and `SSD1306_Refresh` pushes the entire buffer to the
   display over I2C.

Writing `DISP_CTRL = 0` hands the display back to the firmware and the 500 ms
auto-refresh in `main` resumes.



## 9. Shared Slave Address and Storage

Both the bootloader OTA service and the firmware app service read the Modbus
slave address from the same persistent flash storage (`shared/Src/storage.c`).
This means the address survives power cycles, and changing it in one mode is
immediately visible in the other mode on the next boot.

The default address is **0x01**. Valid values are 1–247 (0xF7), per the Modbus
specification.

Register 0x0008 has the same address in both services precisely so the master
can write a new slave address without knowing which mode the device is currently
in.



## 10. OTA Trigger Mechanism

The firmware can request an immediate OTA session on the next reset without
relying on the 500 ms boot window:

1. The master writes 0xBEEF to register 0x0009 (`OTA_TRIGGER`) in the firmware.
2. `modbus_app.c` sets `storage.ota_trigger = 0x4F544100` ("OTA\0") and flushes
   to flash.
3. On the next reset the bootloader reads storage, finds the trigger value, and
   immediately clears it (writing 0 back to flash) before calling
   `ModbusOTA_Run(HAL_MAX_DELAY)`.
4. The OTA session proceeds with no timeout. The master has as much time as it
   needs to send the firmware image.



## 11. Raw Display Mode

Pixel encoding follows the SSD1306 **page format** (horizontal addressing mode).
The 128×64 pixel display is divided into 8 horizontal pages of 8 rows each,
giving a total framebuffer size of 128 × 8 = 1024 bytes.

```
Page 0: bytes   0–127   pixels at y = 0..7,  all x
Page 1: bytes 128–255   pixels at y = 8..15, all x
...
Page 7: bytes 896–1023  pixels at y = 56..63, all x
```

Within each byte, bit 0 (LSB) is the topmost row of the page and bit 7 (MSB) is
the bottommost row. To address pixel `(x, y)`:

```
byte index = (y / 8) * 128 + x
bit        = y % 8
```

The Python GUI (`scripts/board_gui.py`) maintains this 1024-byte buffer locally,
converts mouse events into pixel set/clear operations, and sends chunks to the
device through `DISP_DATA` registers when the user clicks "Send".



## 12. Error Handling Summary

| Condition                                     | Engine response                   | Service response                             |
|-----------------------------------------------|-----------------------------------|----------------------------------------------|
| Frame shorter than 6 bytes                    | No reply                          | --                                           |
| Slave address mismatch                        | No reply                          | --                                           |
| CRC mismatch                                  | No reply                          | --                                           |
| Unsupported function code                     | Exception 0x01 (Illegal Function) | --                                           |
| Register count is 0 or exceeds maximum        | Exception 0x03 (Illegal Value)    | --                                           |
| FC16 byte_count does not equal count × 2      | Exception 0x03 (Illegal Value)    | --                                           |
| Callback returns non-zero                     | Exception code from callback      | OTA: sets OTA_ERROR and STATUS_ERROR         |
| Flash erase or program failure                | --                                | OTA: ERR_FLASH, STATUS_ERROR                 |
| Signature or CRC validation failure at commit | --                                | OTA: ERR_VALIDATION, no reset                |
| OTA chunk received before BEGIN               | --                                | OTA: ERR_NOT_READY                           |
| Invalid slave address written                 | --                                | Register value silently restored to previous |
