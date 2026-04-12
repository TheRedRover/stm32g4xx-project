#include "workflow.h"

#include "bootloader.h"
#include "constants.h"
#include "debug_print.h"
#include "first_boot.h"
#include "fw_header.h"
#include "helpers.h"
#include "memory_map.h"
#include "modbus_ota.h"
#include "stm32g4xx_hal.h"
#include "storage.h"

/* ── Internal helpers ────────────────────────────────────────────────────── */

/**
 * @brief  Clear the OTA trigger flag in persistent storage.
 *
 * No-op (returns 1) if the trigger is already clear.  Writes the updated
 * record to flash and verifies the write before returning.
 *
 * @param[in,out] storage  Live storage record; updated in place on success.
 * @retval 1  Trigger cleared (or was already clear).
 * @retval 0  Flash write or verify failed.
 */
static uint8_t ConsumeOtaTrigger(storage_t *storage)
{
  if (storage->ota_trigger != STORAGE_OTA_TRIGGER_MAGIC)
  {
    return 1U;
  }

  storage->ota_trigger = 0U;
  if (Storage_Write(storage) != HAL_OK)
  {
    return 0U;
  }

  storage_t verify;
  Storage_Read(&verify);
  if (verify.ota_trigger != 0U)
  {
    return 0U;
  }

  *storage = verify;
  return 1U;
}

/* ── Public functions ────────────────────────────────────────────────────── */

void Fallback_Loop(void (*blink_cb)(void))
{
  DBG_PRINT("Entering fallback loop. No valid firmware to boot.\r\n");
  while (1)
  {
    /* No valid firmware found - wait indefinitely for an OTA image over
     * Modbus.  On successful commit the MCU resets and the bootloader will
     * pick up the new firmware.  On abort, blink the LED briefly and retry. */
    ModbusOTA_Run(HAL_MAX_DELAY);

    if (blink_cb != NULL)
    {
      blink_cb();
    }
  }
}

BOOT_STATUS Bootloader_Run(void)
{
  if (FB_RunFirstBootProcess() != STAT_OK)
  {
    return BOOT_FATAL_FIRST_BOOT;
  }

  /* Load persistent storage (slave address, boot count, OTA trigger flag).
   * If both flash copies are invalid the call returns defaults; persist them
   * immediately so subsequent writes (e.g. Modbus address change) have a
   * clean baseline and we don't silently lose the record again next boot. */
  storage_t storage;
  if (!Storage_Read(&storage))
  {
    DBG_PRINT("Storage invalid - persisting factory defaults.\r\n");
    if (!Storage_Recover(&storage))
    {
      DBG_PRINT("Storage recovery failed - continuing with in-RAM defaults.\r\n");
    }
  }

  /* If the application requested an immediate OTA, consume the trigger now
   * so future resets do not keep re-entering the no-timeout OTA path. */
  uint8_t ota_immediate = (storage.ota_trigger == STORAGE_OTA_TRIGGER_MAGIC);

  if (ota_immediate)
  {
    DBG_PRINT("OTA trigger set - entering OTA mode immediately.\r\n");
    if (!ConsumeOtaTrigger(&storage))
    {
      /* Flash write/verify failed.  Attempt to restore storage to a clean
       * state so the trigger does not persist across further resets.
       * Even if recovery fails the in-RAM record has ota_trigger = 0, so
       * we fall through to a timed OTA window rather than blocking forever
       * or entering a fatal halt. */
      DBG_PRINT("OTA trigger clear failed - attempting storage recovery.\r\n");
      if (!Storage_Recover(&storage))
      {
        DBG_PRINT(
            "Storage recovery failed - continuing with in-RAM defaults.\r\n");
      }
      else
      {
        DBG_PRINT("Storage recovered successfully.\r\n");
      }
      /* Downgrade to a timed window so the device can still boot if no OTA
       * host is present, and so we don't block indefinitely on bad storage. */
      ota_immediate = 0;
    }
  }

  ModbusOTA_Run(ota_immediate ? HAL_MAX_DELAY : MODBUS_OTA_BOOT_TIMEOUT_MS);
  /* Returns only on timeout or ABORT -- fall through to normal boot. */

  fw_header_t *fw1_header = (fw_header_t *) FW_1_HDR_ADDR;
  fw_header_t *fw2_header = (fw_header_t *) FW_2_HDR_ADDR;

  VALID_BANK valid_bank = Boot_ChooseBankToBoot(fw1_header, fw2_header);
  if (valid_bank == NONE)
  {
    DBG_PRINT("No valid firmware found in either slot.\r\n");
    return BOOT_NO_VALID_FIRMWARE;
  }

  uint8_t bank_switch_required = (valid_bank == SLOT_2);

  if (bank_switch_required)
  {
    if (Boot_ValidateBLTwin() != STAT_OK)
    {
      bank_switch_required = 0;
      /* Cannot perform update without a valid bootloader twin.
       * TODO: implement notification mechanism to inform the user about the
       * invalid bootloader twin. */
      DBG_PRINT("Bootloader twin is invalid. Cannot perform update.\r\n");
      return BOOT_FATAL_BANK_SWITCH;
    }
  }

  if (bank_switch_required)
  {
#ifdef DEBUG
    DBG_PRINT("Current active bank: [%08X]\r\n", GetActiveBank());
    DBG_PRINT("Bank switch required. Processing...\r\n");
#endif
    if (Boot_ToggleBank() != HAL_OK)
    {
      return BOOT_FATAL_BANK_SWITCH;
    }
    DBG_PRINT("The valid firmware in [%08X] is ready to run.\r\n", FW_1_ADDR);
  }

  /* We should run app only from the first bank, so we can be sure the second
   * bank is not accidentally executed without a proper bank switch. */
  if (valid_bank == SLOT_1)
  {
    DBG_PRINT("Booting from [%08X] bank...\r\n", GetActiveBank());
    Boot_JumpToApplication(FW_1_ADDR);
  }
  /* This should never happen: bank switch succeeded but valid_bank != SLOT_1.
   * Enter the fallback loop to avoid jumping into an unknown state. */
  return BOOT_ERROR_UNDEFINED;
}
