# STM32G474RE Dual-Bank Bootloader — Technical Reference

## Table of Contents

1. [System Overview](#1-system-overview)
2. [Flash Memory Layout](#2-flash-memory-layout)
3. [Endianness](#3-endianness)
4. [Firmware Header (`fw_header_t`)](#4-firmware-header-fw_header_t)
5. [Security Model](#5-security-model)
6. [Persistent Storage](#6-persistent-storage)
7. [Boot Sequence](#7-boot-sequence)
8. [Bank Selection Algorithm](#8-bank-selection-algorithm)
9. [Bank Switching Mechanism](#9-bank-switching-mechanism)
10. [Application Jump](#10-application-jump)
11. [OTA Update Protocol](#11-ota-update-protocol)
12. [OTA State Machine](#12-ota-state-machine)
13. [First-Boot Process (BL Twin Replication)](#13-first-boot-process-bl-twin-replication)
14. [Failure Modes and Fallback Behaviour](#14-failure-modes-and-fallback-behaviour)
15. [Rollback Behaviour](#15-rollback-behaviour)
16. [Modbus Register Maps](#16-modbus-register-maps)
17. [Firmware Build and Signing (`build_image.py`)](#17-firmware-build-and-signing-build_imagepy)

---

## 1. System Overview

The system consists of two sub-projects that share the same 512 KB flash of an
STM32G474RE (Cortex-M4, little-endian):

| Sub-project | Purpose |
|---|---|
| `nucleo-g4xx-bootloader` | Performs OTA flash updates and selects the firmware to boot |
| `nucleo-g4xx-firmware` | Application firmware; exposes Modbus RTU registers and OLED display |

**Key design choices:**

- **Dual-bank OTA**: firmware images always occupy the *inactive* bank. Activation
  requires toggling the `BFB2` option byte, which causes the STM32 to swap which
  bank appears at address `0x08000000` on the next reset. The bootloader always
  executes from and reads/writes its own (currently active) bank.
- **Deferred flash operations**: the OTA Modbus service never blocks the UART
  transmit path. All flash erasing and programming happens *after* the Modbus
  response has been fully sent to the master, so the master never times out
  waiting for a reply during a slow flash operation.
- **Cryptographic validation chain**: every OTA image is validated through four
  steps — magic number, size bounds, CRC-32, and ECDSA P-256 signature — before
  any bank switch is allowed.

---

## 2. Flash Memory Layout

The STM32G474RE has 512 KB of flash split into two 256 KB banks. Each bank is
partitioned identically.

```
BANK 1  (always mapped at 0x08000000 when BFB2 = OFF)

  0x08000000  Bootloader          32 KB  (16 x 2 KB pages)
  0x08008000  FW Header           128 B
  0x08008080  Firmware body       ~216 KB
  0x0803E000  Persistent storage  8 KB   (4 x 2 KB pages)
  0x08040000  (Bank 2 start)

BANK 2  (always mapped at 0x08040000 in the physical address space)

  0x08040000  Bootloader twin     32 KB
  0x08048000  FW Header           128 B
  0x08048080  Firmware body       ~216 KB
  0x0807E000  Persistent storage  8 KB
```

**Size constants:**

| Constant | Value | Derivation |
|---|---|---|
| `BANK_SIZE` | 262 144 B (256 KB) | hardware |
| `PAGE_SIZE` | 2 048 B (2 KB) | hardware |
| `BL_SIZE` | 32 768 B (32 KB) | 16 x PAGE_SIZE |
| `STORAGE_PAGE_SIZE` | 8 192 B (8 KB) | 4 x PAGE_SIZE |
| `FW_HDR_SIZE` | 128 B | sizeof(fw_header_t) |
| `SLOT_TOTAL_SIZE` | 221 184 B (~216 KB) | BANK_SIZE - BL_SIZE - STORAGE_PAGE_SIZE |
| `FW_SIZE` (max body) | 221 056 B | SLOT_TOTAL_SIZE - FW_HDR_SIZE |

**OTA erase boundary:** `FW_1_HDR_ADDR + SLOT_TOTAL_SIZE = 0x08008000 + 0x36000 = 0x0803E000`,
which is exactly `STORAGE_PAGE1_ADDR`. This means the OTA erase covers everything
up to but not including the storage pages, so the slave address and OTA trigger
flag are never destroyed by a firmware update.

---

## 3. Endianness

### MCU (Cortex-M4)
The STM32G474RE is **little-endian**. All multi-byte values stored in flash
(header fields, storage fields, CRC results) are stored in little-endian byte order.

### Modbus RTU
Modbus RTU is a **big-endian** protocol at the register level: each 16-bit
holding register is transmitted MSB-first. When a 32-bit value is split across
two consecutive Modbus registers, the high word sits at the lower register address.

| Example | High register (lower addr) | Low register (higher addr) |
|---|---|---|
| `fw_size = 0x0001A000` | reg[N] = `0x0001` | reg[N+1] = `0xA000` |
| `chunk_offset = 0x000000F0` | reg[N] = `0x0000` | reg[N+1] = `0x00F0` |

### Firmware header in flash
`fw_header_t` is stored in flash in the byte order the Cortex-M4 writes it,
which is little-endian. For example, `magic_number = 0x47344657` is stored in
flash as bytes `57 46 34 47` (LSB first).

---

## 4. Firmware Header (`fw_header_t`)

The 128-byte header is placed immediately before the firmware body and is written
by `scripts/build_image.py` at packaging time.

```
Offset  Size  Field           Description
------  ----  --------------- -------------------------------------------------------
  0      64   signature       ECDSA P-256 raw signature: r followed by s (32 + 32
                              bytes), both in big-endian byte order as produced by
                              the micro-ecc / Python signing tool
 64       4   crc             CRC-32/ISO-HDLC of bytes 68 through the last byte of
                              the firmware body (magic_number to end of body)
 68       4   magic_number    0x47344657 ("G4FW" in little-endian flash)
 72       4   fw_size         Firmware body size in bytes (body only, not the header)
 76       4   version         (major << 24) | (minor << 16) | patch
 80       4   timestamp       Unix timestamp of build (seconds since 1970-01-01)
 84       8   git_hash        First 8 hex characters of the git commit hash
 92      36   reserved        Zero-filled; reserved for future use
------  ----  -------------------------------------------------------
        128   total
```

**Version encoding example:** `1.4.12` becomes `0x0104000C`

**Locating the header at runtime:**
`Header_GetCurrentFwHeader()` computes the header address as `SCB->VTOR - FW_HDR_SIZE`
(the vector table base minus 128 bytes). This works because the linker places the
vector table at `FW_x_ADDR = FW_x_HDR_ADDR + 128`.

---

## 5. Security Model

### 5.1 Validation Chain

Every firmware slot is validated by `Boot_ValidateSlot`, which runs four checks in
order and stops at the first failure. No further checks are run if an earlier one fails.

1. **`Boot_CheckMN`** — is `magic_number` equal to `0x47344657`?
2. **`Boot_CheckFwSize`** — is `fw_size` greater than zero and within the slot limit (up to ~216 KB)?
3. **`Boot_ValidateFwCRC`** — does the CRC-32 of the range `[magic_number .. end of body]` match the stored `crc` field?
4. **`Boot_ValidateSignature`** — does the ECDSA P-256 signature verify the SHA-256 hash of `[crc field .. end of body]`?

### 5.2 CRC-32

**Algorithm:** CRC-32/ISO-HDLC (also known as CRC-32b, the standard Ethernet and
ZIP checksum).

| Parameter | Value |
|---|---|
| Polynomial | 0x04C11DB7 |
| Initial value | 0xFFFFFFFF |
| Input reflection | per-byte reflected (byte-wise bit reversal) |
| Output reflection | enabled |
| Final XOR | 0xFFFFFFFF |

**Hardware:** Uses the STM32 CRC peripheral configured with the default polynomial,
default initial value, byte-input inversion, and output inversion. The peripheral
result is XORed with `0xFFFFFFFF` in software to complete the ISO-HDLC final XOR.

**Covered data range:**
The checksum starts at byte offset 68 of the header (the `magic_number` field) and
runs through all `fw_size` bytes of the firmware body. In total that is 60 bytes of
header tail plus the full firmware body. The first 68 bytes of the header (the
`signature` field and the `crc` field itself) are not included.

### 5.3 SHA-256

**Library:** tinycrypt (`tc_sha256_*` API), processed in 256-byte chunks.

**Covered data range:**
The hash starts at byte offset 64 of the header (the `crc` field) and runs through
all `fw_size` bytes of the firmware body. That means 64 bytes of header tail plus
the full firmware body are hashed. The `signature` field (the first 64 bytes of
the header) is excluded — it cannot be included in its own hash.

### 5.4 ECDSA P-256 Signature

**Curve:** secp256r1 (NIST P-256).

**Library:** micro-ecc (`uECC_verify` with `uECC_secp256r1()`).

**Format:** The 64-byte `signature` field contains the raw `r` value followed by
`s`, each 32 bytes in big-endian byte order, as required by micro-ecc on Cortex-M.

**Verification:**
```c
uECC_verify(g_public_key,       // 64-byte uncompressed public key (no 0x04 prefix)
            hash,               // 32-byte SHA-256 digest computed above
            32,
            header->signature,
            uECC_secp256r1())
```

The public key (`g_public_key`) is compiled into the bootloader binary from
`shared/Inc/public_key.h`. To rotate the key, regenerate the key pair with the
signing tool, update `public_key.h`, and rebuild the bootloader.

### 5.5 What the Security Model Protects Against

| Threat | Mitigation |
|---|---|
| Corrupted image (bit errors, partial write) | CRC-32 detects corruption |
| Tampered image (modified by attacker) | ECDSA signature fails without the private key |
| Downgrade attack | Version field checked during slot selection; older versions are not preferred |
| Bootloader replacement | BL twin validated by CRC-32 before any bank switch |
| First-boot BL twin missing | Automatically replicated from Bank 1 on first power-up |

### 5.6 Limitations

- **No runtime attestation.** Once the bootloader jumps to the application there is
  no ongoing check of the running firmware.
- **No secret storage.** The private key never resides on the device. The public
  key is compiled in and is not sensitive.
- **No rollback enforcement.** The bootloader does not block an older but validly
  signed image. Any image signed with the current private key will be accepted,
  regardless of version.
- **Write protection is optional.** The `LOCK_BL` compile-time macro controls WRP
  option-byte locking. Without it, an attacker who can trigger an OTA could
  overwrite the bootloader pages.

---

## 6. Persistent Storage

### 6.1 Purpose

The storage holds three pieces of configuration that must survive power cycling
and OTA updates:

| Field | Description |
|---|---|
| `modbus_addr` | Modbus RTU slave address (1–247, default 0x01) |
| `ota_trigger` | Set to `0x4F544100` ("OTA\0") by the application to request immediate OTA on the next boot |
| `magic` | Validity marker (`0xB07A5A5A`); must match for the record to be considered valid |

### 6.2 Storage Record Layout (16 bytes)

```
Offset  Size  Field        Value when valid
------  ----  ------------ -----------------------------------------
  0      4    magic        0xB07A5A5A  (STORAGE_MAGIC)
  4      4    ota_trigger  0x4F544100  (OTA requested) or 0x00000000
  8      1    modbus_addr  1 to 247
  9      3    _pad         0x000000
 12      4    checksum     bitwise NOT of the byte sum of bytes 0..11
------  ----  -----------------------------------------
        16    total
```

All multi-byte fields are stored little-endian (native MCU byte order).

### 6.3 Checksum Algorithm

```c
uint32_t compute_checksum(const storage_t *s) {
    uint8_t sum = 0;
    const uint8_t *b = (const uint8_t *)s;
    for (int i = 0; i < 12; i++) sum += b[i];   // bytes 0..11 only
    return (uint32_t)(~sum);                      // bitwise NOT, zero-extended
}
```

A record is considered valid when `magic == STORAGE_MAGIC`,
`checksum == compute_checksum(s)`, and `modbus_addr` is between 1 and 247.

### 6.4 Dual-Copy Scheme

Two 8 KB pages are reserved per bank for the storage:

| Copy | Bank 1 address | Bank 2 address |
|---|---|---|
| Primary | `0x0803E000` | `0x0807E000` |
| Mirror | `0x0803F000` | `0x0807F000` |

**Writing** (`Storage_Write`) always writes both copies in sequence:

1. Erase the primary page (8 KB).
2. Program the 16-byte record as two 64-bit doublewords at the primary address.
3. Erase the mirror page.
4. Program the same record at the mirror address.

If power is lost after step 2 but before step 4, the primary copy is valid and
the mirror may be erased or corrupt. On the next boot `Storage_Read` will
find the primary valid and use it.

**Reading** (`Storage_Read`) tries copies in order:

1. Read the primary copy. If valid, use it and return `true`.
2. Read the mirror copy. If valid, use it and return `true`.
3. If neither is valid, populate the output with factory defaults and return
   `false`. Nothing is written to flash in this path; defaults are persisted on
   the next explicit `Storage_Write`.

**Note:** Each `Storage_Write` erases an entire 8 KB flash page to write 16 bytes.
Flash pages have a rated endurance of around 10 000 erase cycles. Since storage
writes only happen on slave address changes or OTA trigger events, this is not a
concern in practice.

---

## 7. Boot Sequence

Every reset runs the same sequence from the top of `main`.

**Step 1 — Hardware init.** `HAL_Init`, `SystemClock_Config`, and peripheral
init (GPIO, DMA, CRC, USART1) run first.

**Step 2 — First-boot check.** `FB_RunFirstBootProcess` verifies that the
bootloader twin in Bank 2 is a byte-for-byte copy of the one in Bank 1. If the
twin is missing or corrupt and the pages are not write-protected, it is replicated
automatically. If the pages are write-protected but the twin is still invalid, the
bootloader enters a permanent error state. See section 13 for details.

**Step 3 — Load persistent storage.** `Storage_Read` loads the slave address and
OTA trigger flag from flash.

**Step 4 — OTA window.** Two paths are possible here:

- *OTA trigger was set:* `ConsumeOtaTrigger` clears the flag and writes storage,
  then `ModbusOTA_Run` is called with no timeout and waits indefinitely for OTA
  commands. It returns only if the master sends `OTA_CTRL_ABORT`.
- *No OTA trigger:* `ModbusOTA_Run` is called with a 500 ms timeout. If
  `OTA_CTRL_BEGIN` arrives within that window the session proceeds indefinitely.
  If the timeout expires the function returns and boot continues.

Either way, once the OTA window is closed (by timeout or ABORT), execution
continues to step 5.

**Step 5 — Choose firmware.** `Boot_ChooseBankToBoot` examines both slot headers
and returns `SLOT_1`, `SLOT_2`, or `NONE`. If `NONE` is returned there is no
bootable firmware and the bootloader enters `Fallback_Loop`, which waits
indefinitely for a new image over Modbus.

**Step 6 — Bank switch if needed.** If `SLOT_2` was selected, a bank switch is
required before jumping. `Boot_ValidateBLTwin` is called first to confirm the
Bank 2 bootloader is intact. If it is not, the bootloader enters the
`ERROR_BANK_SWITCH` error state. If it is valid, `Boot_ToggleBank` flips the
`BFB2` option byte and the MCU resets automatically. After reset, the physical
Bank 2 appears at address `0x08000000` and the boot sequence runs again from
step 1, this time selecting `SLOT_1`.

**Step 7 — Jump to application.** `Boot_JumpToApplication(FW_1_ADDR)` performs
the final pre-jump checks and hands control to the firmware. The bootloader never
returns from this call under normal circumstances.

---

## 8. Bank Selection Algorithm

`Boot_ChooseBankToBoot` uses a four-step cascade to decide which slot to boot.

**Step 1 — Quick layout check (no cryptography).**
The magic number and firmware size fields of both headers are checked to determine
whether each slot has a plausible layout:
```c
b1_layout = (magic_ok(fw1) && size_ok(fw1))
b2_layout = (magic_ok(fw2) && size_ok(fw2))
```

**Step 2 — Prefer Slot 2 if it is strictly newer.**
```c
slot2_is_newer = b1_layout && b2_layout && (fw2.version > fw1.version)
```
Version comparison is a direct `uint32_t` comparison where the packed value is
`(major << 24) | (minor << 16) | patch`. A larger number means a newer version,
with major version differences taking highest priority.

If Slot 2 is newer, the full validation chain (CRC-32 + ECDSA) runs on it. If
it passes, `SLOT_2` is returned and a bank switch will happen. If it fails, the
slot is left unchanged and the cascade continues.

**Step 3 — Try Slot 1.**
The full validation chain runs on Slot 1. If it passes, `SLOT_1` is returned and
the bootloader jumps directly without any bank switch.

**Step 4 — Last resort: try Slot 2 regardless of version.**
This step is only reached if Slot 1 failed validation and Slot 2 was not
considered newer in step 2. The full validation chain runs on Slot 2. If it
passes, `SLOT_2` is returned. If it also fails, `NONE` is returned and the
bootloader enters `Fallback_Loop`.

**Tie-breaking:** If both slots are valid and carry the same version, step 3
succeeds and Slot 1 is booted without any bank switch.

---

## 9. Bank Switching Mechanism

Bank switching is done by `Boot_ToggleBank`, which reads the current `BFB2` User
Option Byte, inverts it, writes it back, and launches the option byte programming:

```c
HAL_FLASH_Unlock();
HAL_FLASH_OB_Unlock();
HAL_FLASHEx_OBGetConfig(&OBInit);

OBInit.OptionType = OPTIONBYTE_USER;
OBInit.USERType   = OB_USER_BFB2;
OBInit.USERConfig = (current BFB2 == ENABLE) ? OB_BFB2_DISABLE : OB_BFB2_ENABLE;

HAL_FLASHEx_OBProgram(&OBInit);
HAL_FLASH_OB_Launch();   // triggers an automatic system reset
```

`HAL_FLASH_OB_Launch()` resets the MCU without returning. After reset, the STM32
memory controller remaps banks according to the new `BFB2` value:

| BFB2 | Bank mapped at 0x08000000 | Bank mapped at 0x08040000 |
|---|---|---|
| Disabled (0) | Physical Bank 1 | Physical Bank 2 |
| Enabled (1) | Physical Bank 2 | Physical Bank 1 |

From the software's perspective there is always exactly one "Bank 1" at
`0x08000000`. The bootloader always jumps to `FW_1_ADDR` (`0x08008080`), which
is always in the bank that the MCU sees as Bank 1.

**Prerequisite:** Before any bank switch, `Boot_ValidateBLTwin` must confirm that
the Bank 2 bootloader is a valid copy of the Bank 1 bootloader. After the switch,
that copy becomes the active bootloader. If it were corrupt or missing, the device
would be unbootable after the switch.

---

## 10. Application Jump

`Boot_JumpToApplication(uint32_t start_addr)` carries out the following steps:

1. **Sanity-check the vector table** at `start_addr`. The stack pointer field must
   have the prefix `0x20` (SRAM space) and the reset handler field must have the
   prefix `0x08` (flash space). If either check fails, the function returns without
   jumping and the caller enters `Fallback_Loop`.

2. **Disable all interrupts** with `__disable_irq()`.

3. **Deinit HAL and clocks:**
   ```c
   HAL_RCC_DeInit();
   HAL_DeInit();
   ```

4. **Stop SysTick** by zeroing its control, reload, and value registers.

5. **Clear all NVIC enable and pending bits** across all eight 32-bit ICER and
   ICPR registers, ensuring no bootloader interrupt can fire in the application.

6. **Set VTOR** to point at the application's vector table:
   ```c
   SCB->VTOR = start_addr;
   __DSB(); __ISB();
   ```

7. **Jump** using a naked assembly helper that loads the application's stack
   pointer and branches to its reset handler:
   ```c
   __asm__ volatile(
       "msr msp, r0  \n"   // set main stack pointer
       "dsb          \n"
       "isb          \n"
       "bx  r1       \n"   // branch to reset handler
   );
   ```

The application starts with a clean NVIC, its own vector table, and MSP pointing
to its own stack region. The bootloader's peripheral configuration (UART, CRC,
DMA) is irrelevant to the application — its own `HAL_Init` and `SystemClock_Config`
will set everything up from scratch.

---

## 11. OTA Update Protocol

### 11.1 Transport

| Parameter | Value |
|---|---|
| Interface | USART1, RS-485 half-duplex |
| Baud rate | 19 200 |
| Frame format | 9-bit word length, even parity, 1 stop bit (8E1 effective) |
| Protocol | Modbus RTU |
| Slave address | Loaded from persistent storage (default 0x01) |
| Supported function codes | FC03 (read holding registers), FC16 (write multiple registers) |
| CRC | Modbus CRC-16 (poly 0x8005 reflected) |

### 11.2 Entering OTA Mode

There are two ways to reach the OTA service:

**Boot window (scripted updater):** On every boot the bootloader opens a 500 ms
Modbus OTA window. If the master sends `OTA_CTRL_BEGIN` within that time, the
session continues with no further timeout. If no frame arrives, the window closes
and normal boot selection proceeds.

**Application-triggered (user-initiated):** The application writes the OTA trigger
value `0x4F544100` to storage. On the next reset the bootloader detects the
trigger, clears it immediately, and waits indefinitely for OTA commands — the
500 ms window is never opened.

### 11.3 Full OTA Session Sequence

**1. Begin.** The master writes the total image size (`OTA_FW_SIZE_HI` and
`OTA_FW_SIZE_LO` at registers 0x0002–0x0003) and the control word
`OTA_CTRL_BEGIN` (0xA55A at register 0x0000) in a single FC16 transaction. The
bootloader responds immediately with `STATUS = BUSY`, then erases the inactive
slot after the UART transmission completes. The master polls `OTA_STATUS` until
it reads `READY`.

**2. Chunk loop.** For each chunk of up to 240 bytes:

- The master writes the chunk offset (`OTA_CHUNK_OFF_HI` / `OTA_CHUNK_OFF_LO`)
  and byte count (`OTA_CHUNK_LEN`) in one FC16 transaction (registers 0x0004–0x0006).
- The master then writes the payload into the data registers
  `OTA_DATA[0..N-1]` (starting at 0x0010) in a second FC16 transaction.
  The bootloader responds immediately with `STATUS = BUSY`, then programs the
  chunk into flash after the UART transmission completes.
- The master polls `OTA_STATUS` until it reads `READY` before sending the next
  chunk.

**3. Commit.** After all chunks have been sent and confirmed, the master writes
`OTA_CTRL_COMMIT` (0x5AA5 at register 0x0000). The bootloader validates the
complete image (CRC-32 and ECDSA), responds immediately, and then resets the MCU
after a 10 ms drain delay. After reset the bootloader runs again, selects the new
firmware, and jumps to it.

### 11.4 Chunk Transfer Details

- Maximum chunk size is 240 bytes (`OTA_MAX_CHUNK_BYTES`).
- The chunk size must be a multiple of 8 bytes because the STM32G4 programs flash
  in 64-bit doublewords. `build_image.py` pads the image to the next 8-byte
  boundary before packaging.
- The chunk offset is a byte offset from the start of the firmware slot
  (`FW_x_HDR_ADDR`). The header occupies offsets 0–127 and the firmware body
  starts at offset 128.
- Chunks may be sent in any order and may overlap. The bootloader writes each
  chunk at exactly the specified offset without tracking coverage.
- The 240 payload bytes map to 120 Modbus holding registers. Each register carries
  2 bytes, MSB first, following Modbus convention. The bootloader unpacks them
  back to a byte array before writing to flash.

### 11.5 Abort

Writing `OTA_CTRL_ABORT` (0x0000) to `OTA_REG_CTRL` causes `ModbusOTA_Run` to
return to its caller. During the boot window this allows normal boot selection to
continue. In `Fallback_Loop` or after an application-triggered OTA, the fallback
loop simply retries `ModbusOTA_Run`.

---

## 12. OTA State Machine

The OTA service moves through the following states:

**IDLE** is the starting state. The service is waiting for `OTA_CTRL_BEGIN`. Any
chunk data or commit command received in this state will be rejected with
`OTA_ERR_NOT_READY`.

**BUSY (erase pending)** is entered immediately when `OTA_CTRL_BEGIN` is received
with valid size parameters. The response is sent to the master right away, and
then the inactive slot is erased. If the erase succeeds the state moves to READY.
If it fails the state moves to ERROR with `OTA_ERR_FLASH`.

**READY** means the slot is erased and the service is accepting chunk data. Each
time the master writes the data registers, the state moves to BUSY (write
pending), the response is sent, and then the chunk is programmed into flash. After
a successful write the state returns to READY. If the write fails the state moves
to ERROR. Sending `OTA_CTRL_BEGIN` again while READY resets the session and
re-erases the slot.

**BUSY (write pending)** is a transient state between receiving a chunk and
finishing the flash write. The master should poll STATUS until READY appears.

**DONE** is an optional state indicating that the total number of bytes written
has reached the declared image size. The service continues to accept COMMIT while
in this state.

**ERROR** is entered on any flash failure or validation failure. The error code
can be read from `OTA_REG_ERROR`. The master should send `OTA_CTRL_ABORT` to
reset the state machine before retrying.

`OTA_CTRL_ABORT` is accepted in any state and causes `ModbusOTA_Run` to return
to its caller.

**State codes:**

| State | Code | Meaning |
|---|---|---|
| `OTA_STATUS_IDLE` | 0x0000 | Waiting for `OTA_CTRL_BEGIN` |
| `OTA_STATUS_READY` | 0x0001 | Slot erased, ready to accept chunk data |
| `OTA_STATUS_BUSY` | 0x0002 | Flash operation in progress (erase or write) |
| `OTA_STATUS_DONE` | 0x0003 | All chunks received; commit pending |
| `OTA_STATUS_ERROR` | 0x0004 | Error occurred; see `OTA_REG_ERROR` |

**Error codes:**

| Error code | Value | Meaning |
|---|---|---|
| `OTA_ERR_NONE` | 0x0000 | No error |
| `OTA_ERR_SIZE` | 0x0001 | Image size is zero or exceeds the slot |
| `OTA_ERR_OFFSET` | 0x0002 | Chunk offset is outside the slot |
| `OTA_ERR_CHUNK_LEN` | 0x0003 | `chunk_len` is not a multiple of 8 or exceeds 240 |
| `OTA_ERR_FLASH` | 0x0004 | Flash erase or program failure (HAL error) |
| `OTA_ERR_VALIDATION` | 0x0005 | CRC-32 or ECDSA verification failed at commit |
| `OTA_ERR_BL_TWIN` | 0x0006 | Bootloader twin is invalid; bank switch cannot proceed |
| `OTA_ERR_NOT_READY` | 0x0007 | Chunk data received before `OTA_CTRL_BEGIN` |

---

## 13. First-Boot Process (BL Twin Replication)

`FB_RunFirstBootProcess` is called on every boot, before any OTA or firmware
selection logic runs.

**Normal case (after the first boot):** `Boot_ValidateBLTwin` computes and
compares the CRC-32 of `BL_SIZE` bytes from both bank start addresses. If they
match, the function returns immediately with `STAT_OK`.

**Twin missing or corrupt — pages not write-protected:** `FB_ReplicateBL` copies
the Bank 1 bootloader to Bank 2 by erasing Bank 2 pages 0–15 and programming
them doubleword by doubleword. `Boot_ValidateBLTwin` then verifies the copy. If
the `LOCK_BL` compile-time macro is defined, `FB_LockTwinsBLAndReset` sets Write
Protect (WRP) option bytes on Bank 2 pages 0–15 and launches a system reset; on
the next boot, `FB_CheckAnotherBLLocked` will confirm the pages are now protected.

**Twin invalid — pages are write-protected:** The bootloader cannot repair the
twin because the pages are hardware-locked. It returns `FB_TWIN_BL_LOCKED_INCORRECT`
and `main` calls `Error_Handler_Blinking(ERROR_FIRST_BOOT)`.

**First-boot scenario on a fresh device:** When only Bank 1 is programmed, Bank 2
pages 0–15 contain erased flash (all `0xFF`). The CRC comparison fails, triggering
`FB_ReplicateBL`. This one-time copy makes Bank 2 ready for any future bank
switch. Subsequent boots find matching CRCs and pass straight through.

**Write protection (`LOCK_BL`):** Once enabled, WRP prevents any software from
erasing the twin pages. This protects the bootloader copy against a compromised
application. Clearing WRP requires a full option-byte erase via JTAG/SWD, which
is not possible over Modbus.

---

## 14. Failure Modes and Fallback Behaviour

### 14.1 Error Codes (LED Blink Patterns)

The bootloader uses the green LED on PA5 to signal unrecoverable errors.
Interrupts are disabled on entry to any error handler, so the only way out is a
hardware reset.

| Code | Enum | Blink pattern | Trigger |
|---|---|---|---|
| 1 | `BOOTLOADER_FALLBACK` | 1 blink, pause, repeat | Informational — bootloader is alive in fallback loop |
| 2 | `ERROR_INIT_FAILURE` | 2 blinks, pause, repeat | HAL or BSP peripheral init failure |
| 3 | `ERROR_FIRST_BOOT` | Special long-pulse pattern | `FB_RunFirstBootProcess` could not repair the BL twin |
| 4 | `ERROR_STORAGE` | 4 blinks, pause, repeat | Storage write failed or OTA trigger could not be cleared |
| 5 | `ERROR_BANK_SWITCH` | 5 blinks, pause, repeat | BL twin invalid before bank switch, or `Boot_ToggleBank` HAL error |

**`ERROR_FIRST_BOOT` blink pattern (code 3):** Two long LED pulses, a short gap,
two more long pulses, then a long pause — this special rhythm distinguishes it
from the standard count-blink patterns used by other error codes.

**General pattern (all other codes):** The LED blinks `N` times (each blink is
about 200 ms on and 200 ms off), then stays off for about one second before
repeating. Count the blinks to identify the error code.

### 14.2 Fallback Loop

`Fallback_Loop` is entered when no bootable firmware exists in either slot, or
when `Boot_JumpToApplication` returns after failing the vector table sanity check.

Inside the loop, `ModbusOTA_Run` is called with no timeout. This allows a
recovery image to be sent over Modbus at any time. When the image is successfully
committed, the MCU resets and the new firmware is booted. If the master sends
`OTA_CTRL_ABORT`, the loop blinks the LED twice and calls `ModbusOTA_Run` again
immediately.

### 14.3 OTA Failure During Upload

If a flash erase or write fails (`OTA_ERR_FLASH`), the status register is set to
`OTA_STATUS_ERROR` and the OTA service keeps running — it does not reset or abort
on its own. The master should read `OTA_REG_ERROR` to confirm the cause, then
send `OTA_CTRL_ABORT` to reset the state machine, and optionally retry the entire
session from `OTA_CTRL_BEGIN`.

### 14.4 Commit Validation Failure

If the complete image fails CRC-32 or ECDSA verification at commit time
(`OTA_ERR_VALIDATION`), the status is set to `OTA_STATUS_ERROR` and the MCU does
not reset. The active firmware in Slot 1 is untouched. The master should abort
and retransmit the image.

### 14.5 Interrupted OTA (Power Loss)

If power is lost mid-upload, the inactive slot may be partially erased or
partially programmed. On the next boot, `Boot_ChooseBankToBoot` will try to
validate that slot and fail the magic number or CRC check. The slot is ignored
and the previously valid firmware in Slot 1 continues to be booted. A fresh OTA
session can be started immediately; `OTA_CTRL_BEGIN` erases the inactive slot and
begins again from a clean state.

---

## 15. Rollback Behaviour

**There is no automatic rollback.** The bootloader selects the firmware with the
highest version number that passes validation. Once the bootloader hands control
to the application, it has no way to know whether the application is behaving
correctly at runtime.

**Manual rollback:** To return to an older firmware version, the application (or
the host) must initiate an OTA session and upload the older, validly-signed image.
Because version comparison is a simple numeric comparison, an older image uploaded
to Slot 2 will only be preferred if it carries a higher version number than Slot
1, which it will not. So the safest rollback approach is to sign the recovery
image with a version number higher than the broken one, making it look like an
upgrade to the bootloader.

---

## 16. Modbus Register Maps

### 16.1 Bootloader OTA Service

Active during the boot window and during any OTA session. All registers are
holding registers, readable with FC03 and writable with FC16.

| Address | Name | R/W | Description |
|---|---|---|---|
| 0x0000 | `OTA_REG_CTRL` | W | Control word — see control values below |
| 0x0001 | `OTA_REG_STATUS` | R | Status code — see status codes in section 12 |
| 0x0002 | `OTA_REG_FW_SIZE_HI` | W | Total image size (header + body), upper 16 bits |
| 0x0003 | `OTA_REG_FW_SIZE_LO` | W | Total image size, lower 16 bits |
| 0x0004 | `OTA_REG_CHUNK_OFF_HI` | W | Byte offset from slot base, upper 16 bits |
| 0x0005 | `OTA_REG_CHUNK_OFF_LO` | W | Byte offset from slot base, lower 16 bits |
| 0x0006 | `OTA_REG_CHUNK_LEN` | W | Chunk byte count (1–240, must be a multiple of 8) |
| 0x0007 | `OTA_REG_ERROR` | R | Error code — see error codes in section 12 |
| 0x0008 | `OTA_REG_SLAVE_ADDR` | RW | Modbus slave address (1–247); writes persist to flash |
| 0x0009 | `OTA_REG_BOOT_CNT_HI` | R | Total boot count, upper 16 bits |
| 0x000A | `OTA_REG_BOOT_CNT_LO` | R | Total boot count, lower 16 bits |
| 0x000B | `OTA_REG_PROGRESS_HI` | R | Bytes programmed so far, upper 16 bits |
| 0x000C | `OTA_REG_PROGRESS_LO` | R | Bytes programmed so far, lower 16 bits |
| 0x000D–0x000F | — | — | Reserved |
| 0x0010–0x0087 | `OTA_REG_DATA[0..119]` | W | 120 registers carrying 240 bytes of chunk payload |

**Control values (written to register 0x0000):**

| Value | Name | Effect |
|---|---|---|
| 0xA55A | `OTA_CTRL_BEGIN` | Validates size, erases inactive slot (deferred), sets STATUS = BUSY |
| 0x5AA5 | `OTA_CTRL_COMMIT` | Validates the image (CRC-32 + ECDSA), resets the MCU on success (deferred) |
| 0x0000 | `OTA_CTRL_ABORT` | Resets state to IDLE; `ModbusOTA_Run` returns to its caller |

**Note on register 0x0008:** This register address is shared between the
bootloader OTA service and the application firmware. Writing to it in either mode
updates the slave address and persists it to flash. The master does not need to
know which mode is active to change the address.

### 16.2 Application Firmware

The application register map is defined in `nucleo-g4xx-firmware`. Key registers
relevant to bootloader interaction:

| Address | Name | R/W | Description |
|---|---|---|---|
| 0x0008 | `APP_REG_MODBUS_ADDR` | RW | Modbus slave address (same register as bootloader 0x0008) |
| 0x0009 | `APP_REG_OTA_TRIGGER` | W | Write 0xBEEF to set the OTA trigger flag and trigger a device reset |

Refer to `modbus_app.h` and `modbus_app.c` for the full application register map.

---

## 17. Firmware Build and Signing (`build_image.py`)

`scripts/build_image.py` packages a raw compiled firmware binary into a signed
image that is ready for OTA upload.

**Steps performed:**

1. Read the raw firmware `.bin` file produced by the compiler.
2. Pad the binary to the next 8-byte boundary (required for STM32G4 double-word
   flash programming).
3. Build the `fw_header_t` structure: set `magic_number`, `fw_size` (padded length),
   `version` (from `VERSION.txt`), `timestamp` (current Unix time), and `git_hash`
   (first 8 characters of `git rev-parse HEAD`).
4. Compute the CRC-32/ISO-HDLC checksum over the range `[magic_number .. end of
   the padded body]` (60 bytes of header tail plus the full body) and store the
   result in the `crc` field.
5. Compute the SHA-256 hash over the range `[crc field .. end of the padded body]`
   (64 bytes of header tail plus the full body).
6. Sign the SHA-256 digest with the ECDSA P-256 private key using the Python
   `ecdsa` library. The raw `r` followed by `s` output (64 bytes total) is written
   into the `signature` field.
7. Write the final image file: the 128-byte header followed by the padded body.

The output file is named `<firmware_name>_<version>.bin` and is ready to send via
the GUI or directly through the Modbus OTA protocol.
