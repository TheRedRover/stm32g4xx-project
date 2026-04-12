/**
 * @file  image_storage.h
 * @brief Persistent SSD1306 framebuffer storage in internal flash.
 *
 * Saves and restores the 1024-byte display framebuffer to a dedicated flash
 * page inside the already-allocated storage area:
 *
 *   IMAGE_PAGE1_ADDR (Bank 1, second page of the 8 KB storage region)
 *   IMAGE_PAGE2_ADDR (Bank 2, mirror copy)
 *
 * The record layout:
 *   uint32_t magic      -- IMAGE_STORAGE_MAGIC when valid
 *   uint8_t  fb[1024]   -- SSD1306 page-format framebuffer
 *   uint32_t checksum   -- ~(byte-sum of magic + fb)
 *
 * Total: 1032 bytes, fits in one 2 KB flash page.
 */

#ifndef IMAGE_STORAGE_H
#define IMAGE_STORAGE_H

#include <stdbool.h>
#include <stdint.h>

#include "stm32g4xx_hal.h"

#ifdef __cplusplus
extern "C" {
#endif

#define IMAGE_STORAGE_MAGIC 0x494D4731U /* "IMG1" */
#define IMAGE_FB_SIZE 1024U             /* SSD1306 128x64 / 8 pages */

/**
 * Save @p fb (1024 bytes) to both flash image pages.
 * @return HAL_OK on success.
 */
HAL_StatusTypeDef ImageStorage_Save(const uint8_t *fb);

/**
 * Load the saved image into @p fb_out (caller must provide 1024 bytes).
 * @return true if a valid image was found and copied; false if none saved.
 */
bool ImageStorage_Load(uint8_t *fb_out);

/**
 * Check whether a valid saved image exists without loading it.
 * @return true if IMAGE_PAGE1_ADDR or IMAGE_PAGE2_ADDR holds a valid record.
 */
bool ImageStorage_Exists(void);

/**
 * Erase both image pages (marks image as absent).
 * @return HAL_OK on success.
 */
HAL_StatusTypeDef ImageStorage_Erase(void);

#ifdef __cplusplus
}
#endif

#endif /* IMAGE_STORAGE_H */
