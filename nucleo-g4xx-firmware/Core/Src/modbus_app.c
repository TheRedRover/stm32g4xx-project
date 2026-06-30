/**
 * @file  modbus_app.c
 * @brief Modbus RTU application slave -- firmware side.
 *
 * ── What this module does
 * ─────────────────────────────────────────────────────
 *
 *  Exposes device state over USART1 (RS-485, 19200 8E1) as Modbus holding
 *  registers.  The register map covers:
 *    • Read-only device info: firmware version, uptime, boot count.
 *    • Read/write peripherals: LED on/off (PA5).
 *    • Persistent configuration: Modbus slave address (stored in flash).
 *    • One-shot triggers: OTA trigger and software reset.
 *    • Raw OLED display mode: PC pushes 1024-byte SSD1306 framebuffer in
 *      chunks.
 *
 * ── Non-blocking design
 * ───────────────────────────────────────────────────────
 *
 *  ModbusApp_Poll() is called from the main loop and must return quickly when
 *  no Modbus activity is present.  The implementation:
 *    1. Tries to receive the first byte with a 2 ms timeout.
 *       Returns immediately (~2 ms) when the bus is idle.
 *    2. If a byte arrived, accumulates the rest of the frame using the same
 *       2 ms inter-byte timeout (= 3.5-char gap at 19200 8E1).
 *    3. Processes the frame and transmits the response.
 *    4. Flushes any pending flash storage write AFTER the response.
 *
 *  Typical overhead per main-loop iteration with idle bus: ~2 ms.
 *
 * ── Storage write deferral ───────────────────────────────────────────────────
 *
 *  Writing APP_REG_MODBUS_ADDR or APP_REG_OTA_TRIGGER modifies the in-RAM
 *  storage struct and sets storage_write_pending.  The actual flash erase +
 *  program happens after HAL_UART_Transmit returns, so the Modbus response is
 *  not delayed by the several-millisecond flash operation.
 *
 * ── Display raw mode ─────────────────────────────────────────────────────────
 *
 *  Writing APP_REG_DISP_CTRL = 1 puts the OLED in raw mode.  The PC then sends
 *  the 1024-byte SSD1306 framebuffer in 240-byte chunks via APP_REG_DISP_DATA.
 *  Writing the first data register (0x0010) triggers the framebuffer update.
 *  The main loop's auto-refresh is suppressed in raw mode so the PC has full
 *  control of the display.
 *
 * See modbus_app.h for the full register map.
 */

#include "modbus_app.h"

#include "fw_header.h"
#include "image_storage.h"
#include "modbus_rtu.h"
#include "ssd1306.h"
#include "storage.h"

#include "main.h"

#include <string.h>

/* ── USART1 handle (defined in main.c, initialised by MX_USART1_UART_Init) ─ */
extern UART_HandleTypeDef huart1;

/* ── Module state ────────────────────────────────────────────────────────── */

/* Named register array for addresses 0x0000–0x000E (APP_REG_COUNT = 15).
 * Indexed directly by register address. */
static uint16_t s_regs[APP_REG_COUNT];
/* Note: s_regs[APP_REG_IMG_CTRL] is refreshed on every read from
 * ImageStorage_Exists() so it always reflects flash state. */

/* Non-const so that slave_addr can be updated at runtime without a reset */
static modbus_slave_t s_slave;

/* In-RAM copy of persistent storage (slave address, boot count, OTA trigger) */
static storage_t s_storage;

/* Set to 1 inside a write callback when flash needs to be updated.
 * Flushed after HAL_UART_Transmit in ModbusApp_Poll() to avoid delaying the
 * Modbus response with the ~ms-range flash erase+program operation. */
static uint8_t s_storage_write_pending;
/* Set to 1 when a reset should be issued after the Modbus response/storage
 * flush. */
static uint8_t s_reset_pending;

/* ── Modbus callbacks ────────────────────────────────────────────────────── */

/**
 * FC03 read callback.
 *
 * Covers two address ranges:
 *   0x0000–0x000E  s_regs[] indexed directly (IMG_CTRL refreshed live)
 *   0x0010–0x020F  live SSD1306 framebuffer (512 regs = 1024 bytes)
 *
 * Reading DISP_DATA always returns the current display content, which lets the
 * PC retrieve what is currently shown (e.g. after a Load command).
 *
 * Addresses outside these ranges return MODBUS_EX_ILLEGAL_ADDRESS.
 */
static uint8_t app_read_regs(uint16_t start, uint16_t count, uint16_t *out)
{
  /* Refresh IMG_CTRL so the master always sees current flash state */
  s_regs[APP_REG_IMG_CTRL] = ImageStorage_Exists() ? 1U : 0U;

  for (uint16_t i = 0U; i < count; i++)
  {
    uint16_t addr = start + i;
    if (addr < APP_REG_COUNT)
    {
      /* Named registers 0x0000–0x000E */
      out[i] = s_regs[addr];
    }
    else if (addr >= APP_REG_DISP_DATA_BASE && addr <= APP_REG_DISP_DATA_END)
    {
      /* Live framebuffer 0x0010–0x020F: read from SSD1306 buffer.
       * Each register holds two consecutive framebuffer bytes big-endian. */
      uint16_t       byte_off = (addr - APP_REG_DISP_DATA_BASE) * 2U;
      const uint8_t *fb       = SSD1306_GetFramebuffer();
      out[i] = ((uint16_t) fb[byte_off] << 8U) | (uint16_t) fb[byte_off + 1U];
    }
    else
    {
      /* Reserved hole 0x000F or address > 0x020F */
      return MODBUS_EX_ILLEGAL_ADDRESS;
    }
  }
  return MODBUS_EX_NONE;
}

/**
 * FC16 write callback.
 *
 * Registers with side effects:
 *
 *  LED_CTRL (0x0005)
 *    Bit 0 drives PA5 GPIO immediately.
 *
 *  MODBUS_ADDR (0x0008)
 *    Validated; on success updates live slave_addr and schedules storage flush.
 *
 *  OTA_TRIGGER (0x0009)
 *    Write 0xBEEF to arm bootloader OTA on next reset.
 *
 *  DISP_CTRL (0x000A)
 *    0=auto, 1=raw.
 *
 *  DISP_OFF / DISP_LEN (0x000B, 0x000C)
 *    Set byte offset and count for next DISP_DATA chunk.
 *
 *  IMG_CTRL (0x000D)
 *    0x5A5A – save current SSD1306 framebuffer to flash (both image pages).
 *    0xA5A5 – load saved image from flash, push to display immediately.
 *    0x0000 – erase saved image pages.
 *    Flash operations are deferred (img_flash_pending flag) so the Modbus
 *    response is sent before the slow erase+program sequence begins.
 *
 *  RESET_CTRL (0x000E)
 *    Write 0xDEAD to request a deferred software reset.
 *
 *  DISP_DATA (0x0010–0x020F)
 *    Unpack big-endian register pairs into bytes and write into the SSD1306
 *    framebuffer via SSD1306_WriteFramebuffer(DISP_OFF, bytes, DISP_LEN).
 *    Triggers SSD1306_Refresh() on every chunk (partial updates visible).
 *    Only active when DISP_CTRL = raw; ignored in auto mode.
 */
static uint8_t s_img_flash_pending; /* 0=none, 1=save, 2=load, 3=erase */

static uint8_t app_write_regs(uint16_t        start,
                              uint16_t        count,
                              const uint16_t *regs)
{
  /* Flag set when DISP_DATA[0] (0x0010) is written in this transaction */
  uint8_t disp_data_written = 0U;

  /* Accumulate incoming display data into a temporary byte buffer so we can
   * call SSD1306_WriteFramebuffer once with the complete chunk. */
  static uint8_t s_chunk_buf[APP_DISP_CHUNK_REGS * 2U];

  for (uint16_t i = 0U; i < count; i++)
  {
    uint16_t addr = start + i;

    if (addr == APP_REG_LED_CTRL)
    {
      s_regs[APP_REG_LED_CTRL] = regs[i];
      HAL_GPIO_WritePin(GPIOA,
                        GPIO_PIN_5,
                        (regs[i] & 0x0001U) ? GPIO_PIN_SET : GPIO_PIN_RESET);
    }
    else if (addr == APP_REG_MODBUS_ADDR)
    {
      uint8_t new_addr = (uint8_t) (regs[i] & 0xFFU);
      if (new_addr >= STORAGE_MODBUS_ADDR_MIN &&
          new_addr <= STORAGE_MODBUS_ADDR_MAX)
      {
        s_regs[APP_REG_MODBUS_ADDR] = (uint16_t) new_addr;
        s_slave.slave_addr          = new_addr;
        s_storage.modbus_addr       = new_addr;
        s_storage_write_pending     = 1U;
      }
      else
      {
        s_regs[APP_REG_MODBUS_ADDR] = (uint16_t) s_slave.slave_addr;
      }
    }
    else if (addr == APP_REG_OTA_TRIGGER)
    {
      if (regs[i] == APP_OTA_TRIGGER_WORD)
      {
        s_storage.ota_trigger   = STORAGE_OTA_TRIGGER_MAGIC;
        s_storage_write_pending = 1U;
      }
    }
    else if (addr == APP_REG_DISP_CTRL)
    {
      s_regs[APP_REG_DISP_CTRL] = regs[i] & 0x0001U;
    }
    else if (addr == APP_REG_DISP_OFF)
    {
      s_regs[APP_REG_DISP_OFF] = regs[i];
    }
    else if (addr == APP_REG_DISP_LEN)
    {
      s_regs[APP_REG_DISP_LEN] = regs[i];
    }
    else if (addr == APP_REG_IMG_CTRL)
    {
      /* Defer the flash operation until after the response is sent */
      if (regs[i] == APP_IMG_CTRL_SAVE)
      {
        s_img_flash_pending = 1U;
      }
      else if (regs[i] == APP_IMG_CTRL_LOAD)
      {
        s_img_flash_pending = 2U;
      }
      else if (regs[i] == APP_IMG_CTRL_ERASE)
      {
        s_img_flash_pending = 3U;
      }
    }
    else if (addr == APP_REG_RESET_CTRL)
    {
      if (regs[i] == APP_RESET_WORD)
      {
        s_reset_pending = 1U;
      }
    }
    else if (addr >= APP_REG_DISP_DATA_BASE && addr <= APP_REG_DISP_DATA_END)
    {
      /* Unpack into the temporary byte buffer as data arrives.
       * byte_off is relative to the start of the chunk (not the framebuffer).
       */
      uint16_t chunk_reg = addr - APP_REG_DISP_DATA_BASE;
      /* Only buffer up to APP_DISP_CHUNK_REGS registers to bound the array */
      if (chunk_reg < APP_DISP_CHUNK_REGS)
      {
        s_chunk_buf[chunk_reg * 2U]      = (uint8_t) (regs[i] >> 8U);
        s_chunk_buf[chunk_reg * 2U + 1U] = (uint8_t) (regs[i]);
      }
      if (addr == APP_REG_DISP_DATA_BASE)
      {
        disp_data_written = 1U;
      }
    }
    /* All other addresses (read-only registers) are silently ignored */
  }

  /* ── Display framebuffer update ─────────────────────────────────────── */
  if (disp_data_written && s_regs[APP_REG_DISP_CTRL] == APP_DISP_MODE_RAW)
  {
    uint16_t off = s_regs[APP_REG_DISP_OFF];
    uint16_t len = s_regs[APP_REG_DISP_LEN];
    if (len > 0U && len <= sizeof(s_chunk_buf))
    {
      SSD1306_WriteFramebuffer(off, s_chunk_buf, len);
      SSD1306_Refresh();
    }
  }

  return MODBUS_EX_NONE;
}

/* ── Public API ──────────────────────────────────────────────────────────── */

/**
 * Initialise the Modbus application slave.
 *
 * Must be called once after all peripherals are initialised (USART1, I2C2).
 * Reads persistent storage to restore the slave address and boot count,
 * and populates firmware version from the header embedded in flash.
 */
void ModbusApp_Init(void)
{
  memset(s_regs, 0U, sizeof(s_regs));
  s_storage_write_pending = 0U;
  s_img_flash_pending     = 0U;
  s_reset_pending         = 0U;

  /* Load persistent storage (slave address, boot count, OTA trigger) */
  Storage_Read(&s_storage);

  /* Populate firmware version from the fw_header_t embedded in flash.
   * The bootloader validates this header before jumping here, so it is
   * guaranteed to be present and valid when this code runs.
   * Version packing: bits[31:24]=major, [23:16]=minor, [15:0]=patch. */
  const fw_header_t *hdr = Header_GetCurrentFwHeader();
  if (hdr != NULL)
  {
    uint32_t ver = hdr->version;
    /* FW_VER_MAJ_MIN: (major << 8) | minor -- both fit in one register */
    s_regs[APP_REG_FW_VER_MAJ_MIN] = ((uint16_t) ((ver >> 24U) & 0xFFU) << 8U) |
                                     (uint16_t) ((ver >> 16U) & 0xFFU);
    /* FW_VER_PATCH: lower 16 bits hold major.minor.patch patch number */
    s_regs[APP_REG_FW_VER_PATCH] = (uint16_t) (ver & 0xFFFFU);
  }

  /* Temperature and humidity default to 0 until written by the Modbus master */
  s_regs[APP_REG_TEMPERATURE] = 0U;
  s_regs[APP_REG_HUMIDITY]    = 0U;

  /* Modbus slave address from storage (default 0x01 if storage is blank) */
  s_regs[APP_REG_MODBUS_ADDR] = (uint16_t) s_storage.modbus_addr;

  /* Display starts in auto mode (firmware controls the OLED content) */
  s_regs[APP_REG_DISP_CTRL] = APP_DISP_MODE_AUTO;

  /* Reflect current image-exists state into the IMG_CTRL register */
  s_regs[APP_REG_IMG_CTRL] = ImageStorage_Exists() ? 1U : 0U;

  /* Wire up the Modbus slave descriptor with the stored address */
  s_slave.slave_addr = s_storage.modbus_addr;
  s_slave.read_regs  = app_read_regs;
  s_slave.write_regs = app_write_regs;

  /* USART1 is already initialised by MX_USART1_UART_Init() in main.c */
}

/**
 * Return non-zero when the display is in raw (PC-controlled) mode.
 * Used by main.c to suppress the auto display refresh while the PC is drawing.
 */
uint8_t ModbusApp_IsRawDisplayMode(void)
{
  return (s_regs[APP_REG_DISP_CTRL] == APP_DISP_MODE_RAW) ? 1U : 0U;
}

/**
 * Fill @p out with a consistent snapshot of current register values.
 * Called by main.c to feed data to the SSD1306 display refresh.
 */
void ModbusApp_GetData(app_data_t *out)
{
  out->fw_major = (uint8_t) (s_regs[APP_REG_FW_VER_MAJ_MIN] >> 8U);
  out->fw_minor = (uint8_t) (s_regs[APP_REG_FW_VER_MAJ_MIN]);
  out->fw_patch = s_regs[APP_REG_FW_VER_PATCH];
  /* Uptime and boot_count are split across HI/LO register pairs */
  out->uptime_s    = ((uint32_t) s_regs[APP_REG_UPTIME_HI] << 16U) |
                     (uint32_t) s_regs[APP_REG_UPTIME_LO];
  out->led_on          = (uint8_t) (s_regs[APP_REG_LED_CTRL] & 1U);
  out->modbus_addr     = (uint8_t) s_regs[APP_REG_MODBUS_ADDR];
  out->temperature_d10 = (int16_t) s_regs[APP_REG_TEMPERATURE];
  out->humidity_d10    = s_regs[APP_REG_HUMIDITY];
  out->pressure_d10    = s_regs[APP_REG_PRESSURE];
}

void ModbusApp_SetSensorData(int16_t temp_d10, uint16_t hum_d10, uint16_t pressure_d10)
{
  s_regs[APP_REG_TEMPERATURE] = (uint16_t) temp_d10;
  s_regs[APP_REG_HUMIDITY]    = hum_d10;
  s_regs[APP_REG_PRESSURE]    = pressure_d10;
}

/**
 * Non-blocking Modbus poll -- call from the main loop every iteration.
 *
 * Sequence:
 *   1. Update uptime registers from the HAL tick counter.
 *   2. Attempt to receive a Modbus frame (returns within ~2 ms if bus is idle).
 *   3. Process any received frame and transmit the response.
 *   4. Flush a pending storage write (after transmit to avoid delaying it).
 */
void ModbusApp_Poll(void)
{
  /* ── Step 1: refresh uptime ─────────────────────────────────────────── */
  /* HAL_GetTick() returns milliseconds since reset; divide to get seconds.
   * Split into two 16-bit registers because Modbus has no 32-bit register
   * type -- the master reconstructs the 32-bit value as (HI << 16) | LO. */
  uint32_t uptime_s         = HAL_GetTick() / 1000U;
  s_regs[APP_REG_UPTIME_HI] = (uint16_t) (uptime_s >> 16U);
  s_regs[APP_REG_UPTIME_LO] = (uint16_t) (uptime_s);

  uint8_t rx_buf[MODBUS_FRAME_MAX];
  uint8_t tx_buf[MODBUS_FRAME_MAX];

  /* ── Step 2: receive frame ──────────────────────────────────────────── */
  /* Try to receive the first byte with a 2 ms timeout.  This makes the
   * function non-blocking on an idle bus: it returns after ~2 ms with no
   * work done, allowing the main loop to run other tasks at ~500 Hz. */
  uint16_t len = 0U;
  if (HAL_UART_Receive(&huart1, rx_buf, 1U, 2U) == HAL_OK)
  {
    len = 1U;
    /* First byte arrived -- accumulate the rest of the frame.
     * Each subsequent byte uses the same 2 ms timeout, which equals the
     * 3.5-character inter-frame gap at 19200 8E1.  HAL_TIMEOUT on any
     * byte means the frame is complete (end-of-frame silence detected). */
    while (len < (uint16_t) sizeof(rx_buf))
    {
      if (HAL_UART_Receive(&huart1, rx_buf + len, 1U, 2U) != HAL_OK)
      {
        break;
      }
      len++;
    }
  }

  /* ── Step 3: process and respond ───────────────────────────────────── */
  if (len > 0U)
  {
    /* Modbus_ProcessFrame() validates the CRC, filters by slave address,
     * dispatches to app_read_regs / app_write_regs, and builds the
     * response.  Returns 0 for frames we should ignore (wrong address,
     * bad CRC). */
    uint16_t tx_len = Modbus_ProcessFrame(&s_slave, rx_buf, len, tx_buf);
    if (tx_len > 0U)
    {
      /* DE (PA12) is managed by HAL_RS485Ex_Init -- no manual toggling */
      HAL_UART_Transmit(&huart1, tx_buf, tx_len, HAL_MAX_DELAY);
    }
  }

  /* ── Step 4: flush deferred storage write ───────────────────────────── */
  if (s_storage_write_pending)
  {
    s_storage_write_pending = 0U;
    Storage_Write(&s_storage);
  }

  /* ── Step 5: flush deferred image flash operation ───────────────────── */
  /* IMG_CTRL commands are deferred here so the Modbus response is sent
   * before the flash erase+program sequence (which can take ~10 ms). */
  if (s_img_flash_pending != 0U)
  {
    uint8_t cmd         = s_img_flash_pending;
    s_img_flash_pending = 0U;

    if (cmd == 1U) /* save */
    {
      ImageStorage_Save(SSD1306_GetFramebuffer());
      s_regs[APP_REG_IMG_CTRL] = 1U;
    }
    else if (cmd == 2U) /* load */
    {
      uint8_t fb[IMAGE_FB_SIZE];
      if (ImageStorage_Load(fb))
      {
        SSD1306_WriteFramebuffer(0U, fb, IMAGE_FB_SIZE);
        SSD1306_Refresh();
        /* Switch to raw mode so the auto-refresh does not overwrite the image
         */
        s_regs[APP_REG_DISP_CTRL] = APP_DISP_MODE_RAW;
      }
    }
    else if (cmd == 3U) /* erase */
    {
      ImageStorage_Erase();
      s_regs[APP_REG_IMG_CTRL] = 0U;
    }
  }

  /* ── Step 6: perform deferred reset ─────────────────────────────────── */
  if (s_reset_pending)
  {
    s_reset_pending = 0U;
    NVIC_SystemReset();
  }
}
