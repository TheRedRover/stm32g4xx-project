/**
 * @file  storage.h
 * @brief Persistent configuration storage in internal flash.
 *
 * The storage occupies STORAGE_PAGE1_ADDR (primary) and STORAGE_PAGE2_ADDR
 * (mirror backup).  Both copies are kept in sync on every write so that a
 * power loss during programming leaves at least one valid copy.
 *
 * On every boot the bootloader reads the primary copy.  If it is invalid it
 * falls back to the mirror.  If both are invalid, defaults are used and the
 * storage is re-initialised.
 *
 * Flash is written ONLY when the user changes a stored value (slave address or
 * OTA trigger).  There is no automatic write on every boot.
 *
 * ── Stored fields ────────────────────────────────────────────────────────────
 *
 *  magic        – STORAGE_MAGIC when the record is valid
 *  ota_trigger  – set to STORAGE_OTA_TRIGGER_MAGIC to force immediate OTA on
 *                 the next boot (cleared by the bootloader after reading it)
 *  modbus_addr  – Modbus RTU slave address (1-247); writable via Modbus from
 *                 both the bootloader OTA service and the application firmware
 *  checksum     – integrity tag (~sum of all preceding bytes)
 */

#ifndef STORAGE_H
#define STORAGE_H

#include <stdbool.h>
#include <stdint.h>

#include "stm32g4xx_hal.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ── Magic values ────────────────────────────────────────────────────────── */
/** Written to storage_t.magic when the record is valid. */
#define STORAGE_MAGIC 0xB07A5A5AU

/** Write this to storage_t.ota_trigger to request immediate OTA on next boot.
 *  The bootloader clears it (writes 0) and persists before entering OTA mode.
 */
#define STORAGE_OTA_TRIGGER_MAGIC 0x4F544100U /* "OTA\0" */

/* ── Modbus address constraints ──────────────────────────────────────────── */
#define STORAGE_MODBUS_ADDR_DEFAULT 0x01U
#define STORAGE_MODBUS_ADDR_MIN 0x01U
#define STORAGE_MODBUS_ADDR_MAX 0xF7U /* 247, per Modbus spec */

/* ── Storage record (16 bytes = 2 × 8-byte doublewords) ─────────────────── */
typedef struct __attribute__((packed))
{
  uint32_t magic;       /**< STORAGE_MAGIC when valid                      */
  uint32_t ota_trigger; /**< STORAGE_OTA_TRIGGER_MAGIC -> force OTA on boot */
  uint8_t  modbus_addr; /**< Modbus slave address (1–247)                  */
  uint8_t  _pad[3];     /**< Reserved - write 0                            */
  uint32_t checksum;    /**< ~(byte-sum of all preceding fields)           */
} storage_t;            /* Must remain 16 bytes (2 doublewords)            */

/* ── Public API ──────────────────────────────────────────────────────────── */

/**
 * Fill @p s with safe factory defaults (magic set, boot_count = 0,
 * modbus_addr = STORAGE_MODBUS_ADDR_DEFAULT, etc.).
 */
void Storage_SetDefaults(storage_t *s);

/**
 * Read and validate the persistent storage.
 *
 * Reads the primary copy (STORAGE_PAGE1_ADDR).  If invalid, falls back to the
 * mirror (STORAGE_PAGE2_ADDR).  If both are invalid, populates @p out with
 * defaults and returns false without modifying flash.
 *
 * @param out  Destination for the loaded record.
 * @return     true if at least one valid copy was found, false if defaults were
 * used.
 */
bool Storage_Read(storage_t *out);

/**
 * Write @p s to both flash copies (primary then mirror).
 *
 * Each copy is erased and re-programmed independently, so a power loss during
 * the primary write still leaves the mirror valid for the next boot.
 * A fresh checksum is computed and embedded before writing.
 *
 * @return HAL_OK on full success, HAL_ERROR if either copy fails.
 */
HAL_StatusTypeDef Storage_Write(const storage_t *s);

/**
 * Attempt to recover from corrupted or unwriteable storage.
 *
 * Strategy:
 *   1. Populate factory defaults into @p out (always, regardless of outcome).
 *   2. Try Storage_Write() once (includes flash erase + program).
 *   3. On failure, clear lingering flash error flags and retry once more.
 *   4. Verify the write by reading back and checking validity.
 *
 * @p out always receives factory defaults so the caller can continue safely
 * even if flash is permanently damaged.
 *
 * @param[out] out  Receives a valid record on success, factory defaults on
 * failure.
 * @return true  if at least one write+verify round succeeded.
 * @return false if flash remained unresponsive after both attempts; caller
 *               should continue with the in-RAM defaults in @p out.
 */
bool Storage_Recover(storage_t *out);

#ifdef __cplusplus
}
#endif

#endif /* STORAGE_H */
