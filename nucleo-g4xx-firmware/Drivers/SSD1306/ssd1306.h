/**
 * @file  ssd1306.h
 * @brief Minimal SSD1306 128x64 OLED driver over I2C.
 *
 * Uses a 1024-byte framebuffer.  All drawing is done in RAM; call
 * SSD1306_Refresh() to push the buffer to the display in one transfer.
 *
 * Typical I2C address: 0x3C (SA0 pin LOW) or 0x3D (SA0 pin HIGH).
 * Configure SSD1306_I2C_ADDR below if your module uses the alternate address.
 */

#ifndef SSD1306_H
#define SSD1306_H

#include "stm32g4xx_hal.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ── Configuration ───────────────────────────────────────────────────────── */

/** 7-bit I2C address of the display (SA0=GND -> 0x3C, SA0=VCC -> 0x3D). */
#define SSD1306_I2C_ADDR 0x3CU

/** Display dimensions. */
#define SSD1306_WIDTH 128U
#define SSD1306_HEIGHT 64U

/* ── Public API ──────────────────────────────────────────────────────────── */

/**
 * Initialise the SSD1306 and clear the display.
 * @param hi2c  Pointer to the HAL I2C handle (e.g. &hi2c2).
 */
void SSD1306_Init(I2C_HandleTypeDef *hi2c);

/** Fill the framebuffer with zeros (black). Does NOT refresh the display. */
void SSD1306_Clear(void);

/**
 * Position the text cursor.
 * @param col  Pixel column (0-127).
 * @param row  Page row (0-7); each page is 8 pixels tall.
 */
void SSD1306_SetCursor(uint8_t col, uint8_t row);

/** Write a single ASCII character at the current cursor position. */
void SSD1306_WriteChar(char c);

/** Write a NUL-terminated string at the current cursor position. */
void SSD1306_WriteString(const char *str);

/**
 * Write a NUL-terminated string at 2× scale (10×16 px per character).
 * Each character occupies two consecutive pages, so cursor row must be
 * 0, 2, 4, or 6.  Fits ~10 characters per row.
 */
void SSD1306_WriteStringLarge(const char *str);

/** Push the framebuffer to the display via I2C. */
void SSD1306_Refresh(void);

/**
 * Overwrite a region of the framebuffer directly (used by raw PC mode).
 * @param offset  Byte offset into the 1024-byte framebuffer (0-1023).
 * @param data    Source bytes in SSD1306 page format.
 * @param len     Number of bytes to copy.
 * After writing all chunks, call SSD1306_Refresh() to push to the display.
 */
void SSD1306_WriteFramebuffer(uint16_t       offset,
                              const uint8_t *data,
                              uint16_t       len);

/**
 * Return a read-only pointer to the internal 1024-byte framebuffer.
 * Valid until the next call to SSD1306_Clear() or SSD1306_WriteFramebuffer().
 */
const uint8_t *SSD1306_GetFramebuffer(void);

#ifdef __cplusplus
}
#endif

#endif /* SSD1306_H */
