#ifndef __WORKFLOW_H
#define __WORKFLOW_H

#include "stm32g4xx.h"
#ifdef __cplusplus
extern "C" {
#endif

#include "bootloader.h"
#include "first_boot.h"
#include "helpers.h"
#include "stm32g4xx_hal.h"

typedef enum
{
  BOOT_SUCCESS = 0, /**< No error; bootloader workflow completed successfully */
  BOOT_FATAL_INIT_FAILURE, /**< Fatal error during peripheral initialisation */
  BOOT_NO_VALID_FIRMWARE,  /**< No valid firmware found to boot*/
  BOOT_FATAL_FIRST_BOOT,   /**< Fatal error during first boot process */
  BOOT_FATAL_STORAGE,      /**< Fatal error related to storage */
  BOOT_FATAL_BANK_SWITCH,  /**< Fatal error during bank switch */
  BOOT_ERROR_UNDEFINED     /**< Undefined error */
} BOOT_STATUS;

/**
 * @brief  Top-level bootloader workflow.
 *
 * Runs the full boot sequence after peripheral initialisation:
 *   1. First-boot process (BL twin replication / lock).
 *   2. OTA window (immediate if trigger set, timed otherwise).
 *   3. Firmware slot selection and optional bank switch.
 *   4. Jump to application.
 *
 * Only returns if a fatal error occurs; callers should treat a return as an
 * unrecoverable fault and enter an error state.
 * @return FATAL_ERROR code indicating the error that caused the workflow to
 * fail.
 */
BOOT_STATUS Bootloader_Run(void);

/**
 * @brief  Fallback loop entered when no valid firmware is found.
 *
 * Waits indefinitely for an OTA image over Modbus. On a successful commit
 * the MCU resets; on abort @p blink_cb is called (if non-NULL) to signal
 * the abort visually, then the loop retries. Never returns.
 *
 * @param[in] blink_cb  Optional status-blink callback owned by the caller.
 *                      Pass NULL to skip blinking.
 */
void Fallback_Loop(void (*blink_cb)(void));

#ifdef __cplusplus
}
#endif
#endif /* __WORKFLOW_H */
