#ifndef __HELPERS_H
#define __HELPERS_H

#ifdef __cplusplus
extern "C" {
#endif

#include "memory_map.h"
#include "stm32g4xx_hal.h"
#include <stdint.h>
#include <string.h>

/**
 * @brief Copies data from one Flash area to another, handling non-8-byte
 * aligned lengths.
 * @param src_addr  Source address in Flash.
 * @param dest_addr Destination address in Flash (MUST be page-aligned).
 * @param len   Number of bytes to copy.
 * @retval HAL_StatusTypeDef HAL status
 */
HAL_StatusTypeDef FlashCopyAreaBank2Bank(uint32_t src_addr,
                                         uint32_t dest_addr,
                                         uint32_t len);

/**
 * @brief  Return the physical FLASH_BANK_1 / FLASH_BANK_2 for a CPU address.
 *
 * Accounts for the BFB2 bank swap (SYSCFG_MEMRMP.FB_MODE): when BFB2=1 the
 * logical address space is swapped, but the flash hardware always operates on
 * physical bank numbers.
 */
uint32_t FlashGetBank(uint32_t addr);

/**
 * @brief  Return the zero-based page number within the bank for a CPU address.
 */
uint32_t FlashGetPage(uint32_t addr);

uint8_t GetActiveBank();

#ifdef __cplusplus
}
#endif

#endif /* __HELPERS_H */