/**
 * @file  modbus_app.h
 * @brief Modbus RTU application slave for the main firmware.
 *
 * Exposes device state and configuration over USART1 (RS-485, 19200 8E1).
 *
 * ── Register map ────────────────────────────────────────────────────────────
 *
 * All holding registers - FC03 (read) / FC16 (write where marked RW):
 *
 *  Addr  | Name           | R/W | Description
 * -------+----------------+-----+---------------------------------------------
 *  0x000 | DEV_STATUS     |  R  | 0x0000 = running normally
 *  0x001 | FW_VER_MAJ_MIN |  R  | (major << 8) | minor from firmware header
 *  0x002 | FW_VER_PATCH   |  R  | patch version from firmware header
 *  0x003 | UPTIME_HI      |  R  | uptime in seconds, upper 16 bits
 *  0x004 | UPTIME_LO      |  R  | uptime in seconds, lower 16 bits
 *  0x005 | LED_CTRL       | RW  | bit 0: 1 = LED on (PA5), 0 = off
 *  0x006 | TEMPERATURE    |  R  | temperature in 0.1 °C units, signed (e.g. 235 = 23.5 °C)
 *  0x007 | HUMIDITY       |  R  | relative humidity in 0.1 % units (e.g. 456 = 45.6 %)
 *  0x008 | MODBUS_ADDR    | RW  | current slave address (1-247); write persists
 *  0x009 | OTA_TRIGGER    |  W  | write 0xBEEF to set OTA trigger in storage;
 *                               | bootloader will enter OTA mode on next boot
 *  0x00A | DISP_CTRL      | RW  | 0=auto, 1=raw (PC pushes framebuffer)
 *  0x00B | DISP_OFF       |  W  | byte offset for next display chunk
 *  0x00C | DISP_LEN       |  W  | byte count for next display chunk
 *  0x00D | IMG_CTRL       | RW  | read: 1=saved image exists, 0=none
 *                               | write 0x5A5A: save current framebuffer to
 * flash | write 0xA5A5: load saved image from flash | write 0x0000: erase saved
 * image 0x00E | RESET_CTRL     |  W  | write 0xDEAD to request software reset
 *  0x00F | PRESSURE       |  R  | pressure in 0.1 hPa (e.g. 10132 = 1013.2 hPa)
 *  0x010 | DISP_DATA[0]   | RW  | 512 regs = 1024 bytes framebuffer
 * (read=current 0x20F | DISP_DATA[511] |     | display content; write triggers
 * display update)
 *
 * Slave address: read from storage (default 0x01)
 * Baud rate:     19200, 8E1, RS-485 (USART1 - PA9 TX / PA10 RX / PA12 DE)
 */

#ifndef MODBUS_APP_H
#define MODBUS_APP_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Magic value written to OTA_TRIGGER to request immediate OTA on next boot. */
#define APP_OTA_TRIGGER_WORD 0xBEEFU
/** Magic value written to RESET_CTRL to request software reset. */
#define APP_RESET_WORD 0xDEADU

/* ── Register addresses ──────────────────────────────────────────────────── */
#define APP_REG_DEV_STATUS 0x0000U
#define APP_REG_FW_VER_MAJ_MIN 0x0001U
#define APP_REG_FW_VER_PATCH 0x0002U
#define APP_REG_UPTIME_HI 0x0003U
#define APP_REG_UPTIME_LO 0x0004U
#define APP_REG_LED_CTRL 0x0005U
#define APP_REG_TEMPERATURE 0x0006U /**< R: temperature in 0.1 °C, signed (AHT20) */
#define APP_REG_HUMIDITY    0x0007U /**< R: humidity in 0.1 %, unsigned (AHT20)   */
#define APP_REG_MODBUS_ADDR 0x0008U
#define APP_REG_OTA_TRIGGER 0x0009U

/* Display control (raw framebuffer mode) */
#define APP_REG_DISP_CTRL 0x000AU /**< RW: 0=auto, 1=raw (PC draws)         */
#define APP_REG_DISP_OFF 0x000BU  /**< W:  byte offset for next chunk        */
#define APP_REG_DISP_LEN 0x000CU  /**< W:  byte count for next chunk         */

/* Image persistence control */
#define APP_REG_IMG_CTRL 0x000DU /**< RW: save/load/erase image in flash    */
#define APP_REG_RESET_CTRL                                                     \
  0x000EU /**< W:  write magic word to reset MCU      */
#define APP_REG_PRESSURE    0x000FU /**< R: pressure in 0.1 hPa, unsigned (BMP280) */

/* Full 1024-byte framebuffer window (readable and writable) */
#define APP_REG_DISP_DATA_BASE 0x0010U /**< RW: 512 regs = 1024 bytes */
#define APP_REG_DISP_DATA_END 0x020FU
#define APP_DISP_DATA_COUNT 512U /**< Full framebuffer in registers     */
#define APP_DISP_CHUNK_REGS 120U /**< Max regs per FC16 write (240 B)   */

/** Display control values (APP_REG_DISP_CTRL). */
#define APP_DISP_MODE_AUTO 0x0000U /**< Board controls display content */
#define APP_DISP_MODE_RAW 0x0001U  /**< PC pushes raw framebuffer via Modbus */

/** Image control command words (APP_REG_IMG_CTRL). */
#define APP_IMG_CTRL_SAVE 0x5A5AU  /**< Save current framebuffer to flash    */
#define APP_IMG_CTRL_LOAD 0xA5A5U  /**< Load saved image from flash          */
#define APP_IMG_CTRL_ERASE 0x0000U /**< Erase saved image */

/** Total number of named holding registers (0x0000–0x000F). */
#define APP_REG_COUNT 16U

/* ── Snapshot struct (for display / diagnostic use) ─────────────────────── */

typedef struct
{
  uint8_t  fw_major;
  uint8_t  fw_minor;
  uint16_t fw_patch;
  uint32_t uptime_s;
  uint8_t  led_on;
  uint8_t  modbus_addr;
  int16_t  temperature_d10; /**< temperature in 0.1 °C, signed (AHT20) */
  uint16_t humidity_d10;    /**< humidity in 0.1 %, unsigned (AHT20)   */
  uint16_t pressure_d10;    /**< pressure in 0.1 hPa, unsigned (BMP280) */
} app_data_t;

/* ── Public API ──────────────────────────────────────────────────────────── */

/**
 * Initialize the Modbus application slave.
 *
 * Reads persistent storage (slave address) and populates firmware version
 * registers from the active firmware header.
 * USART1 must already be initialized by MX_USART1_UART_Init() before calling.
 */
void ModbusApp_Init(void);

/**
 * Poll for and handle one Modbus RTU frame (non-blocking, max ~2 ms wait).
 *
 * Updates uptime registers on every call.  Any pending storage write (e.g.
 * from a slave-address or OTA-trigger update) is flushed after the response.
 * Call from the main loop.
 */
void ModbusApp_Poll(void);

/**
 * Fill @p out with a snapshot of the current register values.
 * Safe to call from the main loop between ModbusApp_Poll() calls.
 */
void ModbusApp_GetData(app_data_t *out);

/**
 * Returns non-zero when the display is in raw (PC-controlled) mode.
 * The main loop should skip the automatic register-data display refresh
 * while this returns true.
 */
uint8_t ModbusApp_IsRawDisplayMode(void);

/**
 * Update sensor readings in the Modbus register bank.
 * Call from the main loop after each successful sensor read.
 * @param temp_d10      temperature in 0.1 °C, signed  (AHT20)
 * @param hum_d10       humidity in 0.1 %, unsigned     (AHT20)
 * @param pressure_d10  pressure in 0.1 hPa, unsigned   (BMP280)
 */
void ModbusApp_SetSensorData(int16_t temp_d10, uint16_t hum_d10, uint16_t pressure_d10);

#ifdef __cplusplus
}
#endif

#endif /* MODBUS_APP_H */
