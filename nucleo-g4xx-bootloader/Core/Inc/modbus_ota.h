/**
 * @file  modbus_ota.h
 * @brief Modbus RTU OTA update service for the bootloader.
 *
 * Implements a Modbus RTU slave on USART1 (RS-485, 19200 8E1) that accepts
 * firmware images and programs them into the inactive flash bank.
 *
 * Register map (all holding registers, FC03 read / FC16 write):
 *
 *  Addr       | Name             |R/W | Description
 *  ----------------------------------------------------------------------------
 *  0x000      | OTA_CTRL         | W  | Control word (see OTA_CTRL_* defines)
 *  0x001      | OTA_STATUS       | R  | Status (see OTA_STATUS_* defines)
 *  0x002      | OTA_FW_SIZE_HI   | W  | Total image size (header + body),
 *             |                  |    | upper 16 bits
 *  0x003      | OTA_FW_SIZE_LO   | W  | Total image size, lower 16 bits
 *  0x004      | OTA_CHUNK_OFF_HI | W  | Byte offset from slot base,
 *             |                  |    | upper 16 bits
 *  0x005      | OTA_CHUNK_OFF_LO | W  | Byte offset from slot base,
 *             |                  |    | lower 16 bits
 *  0x006      | OTA_CHUNK_LEN    | W  | Chunk byte count (1-240, must be a
 *             |                  |    | multiple of 8)
 *  0x007      | OTA_ERROR        | R  | Error code (see OTA_ERR_* defines)
 *  0x008      | OTA_SLAVE_ADDR   | RW | Modbus slave address (1-247); same
 *             |                  |    | address as APP_REG_MODBUS_ADDR in
 *             |                  |    | firmware; writes persist
 *  0x009      | OTA_BOOT_CNT_HI  | R  | Total boot count, upper 16 bits
 *  0x00A      | OTA_BOOT_CNT_LO  | R  | Total boot count, lower 16 bits
 *  0x00B      | OTA_PROGRESS_HI  | R  | Bytes programmed so far, upper 16 bits
 *  0x00C      | OTA_PROGRESS_LO  | R  | Bytes programmed so far, lower 16 bits
 *  0x00D-0x00F| reserved         | -  | Reserved
 *  0x010-0x087| OTA_DATA[0..119] | W  | 120 registers = 240 bytes of chunk data
 *  ----------------------------------------------------------------------------
 *
 * Chunk transfer sequence (repeat for each chunk):
 *
 *  1. FC16 write OTA_CHUNK_OFF_HI, OTA_CHUNK_OFF_LO, OTA_CHUNK_LEN at 0x004
 *     (sets the byte offset and length for this chunk).
 *  2. FC16 write OTA_DATA[0 .. ceil(chunk_len/2)-1] at 0x010
 *     (triggers the actual flash write for this chunk).
 *  3. FC03 read OTA_STATUS (0x001) and wait for STATUS_BUSY to become
 * STATUS_READY.
 *
 * After all chunks:
 *  4. FC16 write OTA_CTRL = OTA_CTRL_COMMIT at 0x000
 *     (validates signature and CRC, then resets the MCU).
 *
 * Full OTA session:
 *
 *  1. FC16 write OTA_FW_SIZE_HI, OTA_FW_SIZE_LO, OTA_CTRL=OTA_CTRL_BEGIN at
 * 0x000 (erases the inactive slot and sets STATUS_READY). The size registers
 * can also be written first, then CTRL in a separate transaction.
 *  2. Transfer all chunks as described above.
 *  3. Commit as described above.
 *
 * Boot window:
 *
 *  ModbusOTA_Run(MODBUS_OTA_BOOT_TIMEOUT_MS) is called before the normal boot
 *  sequence. If no OTA_CTRL_BEGIN arrives within the timeout the function
 * returns and the bootloader proceeds to select and jump to firmware.
 *
 *  ModbusOTA_Run(HAL_MAX_DELAY) is called from Fallback_Loop() to wait
 *  indefinitely for a firmware image when no valid firmware exists.
 */

#ifndef MODBUS_OTA_H
#define MODBUS_OTA_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ── Configuration ───────────────────────────────────────────────────────── */

/** Modbus slave address used by the bootloader OTA service. */
#define MODBUS_BL_SLAVE_ADDR 0x01U

/** Milliseconds to wait for an OTA_CTRL_BEGIN during the boot window.
 *  500 ms is enough for a scripted updater.  If the firmware is running and
 *  you want to trigger OTA without a race, write APP_REG_OTA_TRIGGER = 0xBEEF
 *  first -- the bootloader will then wait indefinitely regardless of this
 * value. */
#define MODBUS_OTA_BOOT_TIMEOUT_MS 500U

/** Maximum chunk payload in bytes (must be a multiple of 8, ≤ 240). */
#define OTA_MAX_CHUNK_BYTES 240U
/** Number of data holding registers (OTA_MAX_CHUNK_BYTES / 2). */
#define OTA_DATA_REG_COUNT 120U

/* ── Register addresses ──────────────────────────────────────────────────── */
/* OTA_REG_SLAVE_ADDR is at 0x0008 -- the same address as APP_REG_MODBUS_ADDR
 * in the firmware register map -- so both services share one well-known address
 * for the slave address regardless of which is active on the bus.            */
#define OTA_REG_CTRL                                                           \
  0x0000U /**< WO - control word; write OTA_CTRL_* values                      \
           */
#define OTA_REG_STATUS                                                         \
  0x0001U /**< RO - session status; see OTA_STATUS_* flags */
#define OTA_REG_FW_SIZE_HI                                                     \
  0x0002U /**< WO - total firmware image size, upper word */
#define OTA_REG_FW_SIZE_LO                                                     \
  0x0003U /**< WO - total firmware image size, lower word */
#define OTA_REG_CHUNK_OFF_HI                                                   \
  0x0004U /**< WO - byte offset of current chunk, upper word */
#define OTA_REG_CHUNK_OFF_LO                                                   \
  0x0005U /**< WO - byte offset of current chunk, lower word */
#define OTA_REG_CHUNK_LEN                                                      \
  0x0006U /**< WO - length of current chunk in bytes                           \
           */
#define OTA_REG_ERROR                                                          \
  0x0007U /**< RO - error code from last failed operation                      \
           */
#define OTA_REG_SLAVE_ADDR                                                     \
  0x0008U /**< RW - Modbus slave address; mirrors APP_REG_MODBUS_ADDR */
#define OTA_REG_BOOT_CNT_HI 0x0009U /**< RO - total boot count, upper word */
#define OTA_REG_BOOT_CNT_LO 0x000AU /**< RO - total boot count, lower word */
#define OTA_REG_PROGRESS_HI                                                    \
  0x000BU /**< RO - bytes programmed so far, upper word */
#define OTA_REG_PROGRESS_LO                                                    \
  0x000CU /**< RO - bytes programmed so far, lower word */
/* 0x000D-0x000F reserved */
#define OTA_REG_DATA_BASE                                                      \
  0x0010U /**< WO - first register of the chunk data window */
#define OTA_REG_DATA_END                                                       \
  (OTA_REG_DATA_BASE + OTA_DATA_REG_COUNT -                                    \
   1U) /**< WO - last register of the chunk data window */

/* ── Control words (written to OTA_REG_CTRL) ─────────────────────────────── */
#define OTA_CTRL_BEGIN                                                         \
  0xA55AU /**< Begin OTA: erases inactive slot, sets STATUS_READY */
#define OTA_CTRL_COMMIT                                                        \
  0x5AA5U /**< Commit: validate written image and reset if valid */
#define OTA_CTRL_ABORT                                                         \
  0x0000U /**< Abort: return to idle, ModbusOTA_Run() will return */

/* ── Status codes (read from OTA_REG_STATUS) ─────────────────────────────── */
#define OTA_STATUS_IDLE 0x0000U  /**< Waiting for OTA_CTRL_BEGIN          */
#define OTA_STATUS_READY 0x0001U /**< Slot erased, accepting chunks        */
#define OTA_STATUS_BUSY 0x0002U  /**< Flash write in progress              */
#define OTA_STATUS_DONE 0x0003U  /**< All chunks received, commit pending  */
#define OTA_STATUS_ERROR 0x0004U /**< Error - see OTA_REG_ERROR            */

/* ── Error codes (read from OTA_REG_ERROR) ───────────────────────────────── */
#define OTA_ERR_NONE 0x0000U       /**< No error                           */
#define OTA_ERR_SIZE 0x0001U       /**< Image size zero or exceeds slot     */
#define OTA_ERR_OFFSET 0x0002U     /**< Chunk offset out of range           */
#define OTA_ERR_CHUNK_LEN 0x0003U  /**< chunk_len not multiple of 8 or > 240*/
#define OTA_ERR_FLASH 0x0004U      /**< Flash erase or program failure      */
#define OTA_ERR_VALIDATION 0x0005U /**< Post-write CRC/sig validation failed*/
#define OTA_ERR_BL_TWIN 0x0006U    /**< Bootloader twin invalid (bank switch)*/
#define OTA_ERR_NOT_READY 0x0007U  /**< Chunk received before OTA_CTRL_BEGIN*/

/* ── Public API ──────────────────────────────────────────────────────────── */

/**
 * Run the Modbus OTA service.
 *
 * Receives Modbus RTU frames on USART1 and processes OTA register writes.
 *
 * @param first_byte_timeout_ms
 *   Timeout in milliseconds for the first byte of each frame.
 *   Pass MODBUS_OTA_BOOT_TIMEOUT_MS during the boot window so the function
 *   returns to the normal boot sequence when no OTA command arrives.
 *   Pass HAL_MAX_DELAY (0xFFFFFFFF) in Fallback_Loop to wait indefinitely.
 *
 * Returns when:
 *   - The first-byte timeout expires (no OTA activity) - normal boot can
 * proceed.
 *   - OTA_CTRL_ABORT is written - caller should retry or fall back.
 *   - (Does NOT return after OTA_CTRL_COMMIT - the MCU resets instead.)
 */
void ModbusOTA_Run(uint32_t first_byte_timeout_ms);

#ifdef __cplusplus
}
#endif

#endif /* MODBUS_OTA_H */
