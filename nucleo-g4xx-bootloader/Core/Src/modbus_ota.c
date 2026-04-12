/**
 * @file  modbus_ota.c
 * @brief Modbus RTU OTA update service - bootloader side.
 *
 * Presents a Modbus RTU slave on USART1 (RS-485, 19200 8E1) that accepts a
 * signed firmware image and programs it into the inactive flash bank.
 *
 * The entry point is ModbusOTA_Run(first_byte_timeout_ms).  It loops:
 *   1. Wait for the first byte of a Modbus frame (caller-supplied timeout:
 *      500 ms during the boot window, indefinite in fallback mode).
 *   2. Accumulate the rest of the frame (2 ms inter-byte timeout = one
 *      inter-frame gap at 19200 8E1).
 *   3. Hand the raw bytes to Modbus_ProcessFrame(), which validates the CRC
 *      and dispatches to ota_read_regs / ota_write_regs.
 *   4. Transmit any response immediately, before any flash operation.
 *   5. Flush deferred operations in order: slot erase, chunk write,
 *      storage write, system reset.  Doing this after transmit ensures the
 *      master always gets a timely response; it then polls OTA_STATUS to
 *      observe the BUSY -> READY transition.
 *   6. Break if the abort flag is set, or (before OTA has begun) if the
 *      first-byte timeout expires.
 *
 * OTA state machine:
 *
 *   IDLE       -> (CTRL=BEGIN + valid size) -> BUSY   (erase deferred)
 *   BUSY       -> (erase ok)                -> READY
 *              -> (erase fail)              -> ERROR
 *   READY      -> (write to OTA_DATA[0])    -> BUSY   (chunk write deferred)
 *   BUSY       -> (write ok, bytes < total) -> READY
 *              -> (write ok, bytes >= total)-> DONE
 *              -> (write fail)              -> ERROR
 *   READY/DONE -> (CTRL=COMMIT)             -> validate -> DONE + reset_pending
 *                                                       -> ERROR on fail
 *   ANY        -> (CTRL=ABORT)              -> IDLE + break
 *
 * Chunk write trigger:
 *
 *   Flash is written when the master writes the first data register
 *   (OTA_DATA[0] = address 0x0010), signalled by the data_base_written flag
 *   inside ota_write_regs.  The master must write OTA_CHUNK_OFF and
 *   OTA_CHUNK_LEN before writing OTA_DATA (in a separate FC16 transaction, or
 *   earlier in the same transaction before reaching address 0x0010).
 *
 * Flash alignment:
 *
 *   STM32G4 flash requires 8-byte (doubleword) aligned writes.  OTA_CHUNK_LEN
 *   must therefore be a multiple of 8.  The final chunk of an image whose size
 *   is not a multiple of 8 must be padded to the next multiple of 8 by the
 *   sender (the OTA script does this automatically).
 *
 * See modbus_ota.h for the full register map and protocol description.
 */

#include "modbus_ota.h"

#include "bootloader.h"
#include "debug_print.h"
#include "helpers.h"
#include "memory_map.h"
#include "modbus_rtu.h"
#include "storage.h"

#include <string.h>

/* ── External handles (defined in main.c) ────────────────────────────────── */
extern UART_HandleTypeDef huart1;

/* ── Internal OTA context ────────────────────────────────────────────────── */

/**
 * All mutable state for one OTA session lives here.
 * Cleared to zero at the start of every ModbusOTA_Run() call.
 */
typedef struct
{
  /* ── Register mirrors (directly accessible via Modbus) ─────────────── */
  uint16_t ctrl;         /* OTA_CTRL  - last control word written by master  */
  uint16_t status;       /* OTA_STATUS - current state machine status        */
  uint16_t fw_size_hi;   /* OTA_FW_SIZE_HI - total image size, upper 16 bits */
  uint16_t fw_size_lo;   /* OTA_FW_SIZE_LO - total image size, lower 16 bits */
  uint16_t chunk_off_hi; /* OTA_CHUNK_OFF_HI - chunk byte offset, upper 16   */
  uint16_t chunk_off_lo; /* OTA_CHUNK_OFF_LO - chunk byte offset, lower 16   */
  uint16_t chunk_len;    /* OTA_CHUNK_LEN - chunk byte count                 */
  uint16_t error;        /* OTA_ERROR - last error code                      */
  uint16_t progress_hi;  /* OTA_PROGRESS_HI - bytes written so far, upper 16 */
  uint16_t progress_lo;  /* OTA_PROGRESS_LO - bytes written so far, lower 16 */
  uint16_t
      slave_addr_reg; /* OTA_SLAVE_ADDR - Modbus slave addr as a register */
  uint16_t
      data[OTA_DATA_REG_COUNT]; /* OTA_DATA[0..119] - incoming chunk data */

  /* ── Internal state (not mapped to registers) ───────────────────────── */
  uint32_t target_base;   /* flash address of inactive slot header      */
  uint32_t total_size;    /* expected total image size (hdr + body)     */
  uint32_t bytes_written; /* running byte tally across all chunks       */
  uint8_t  ota_active;    /* non-zero once OTA_CTRL_BEGIN was processed */
  uint8_t  abort_flag;    /* set by OTA_CTRL_ABORT to exit service loop */
  uint8_t  storage_write_pending; /* set when slave_addr was changed in a reg */
  uint8_t  begin_pending; /* set to trigger slot erase after response   */
  uint8_t  chunk_pending; /* set to trigger chunk flash write after response */
  uint8_t  reset_pending; /* set to trigger system reset after response */
  storage_t storage;      /* live copy of persistent flash storage       */
} ota_ctx_t;

static ota_ctx_t      s_ctx;
static modbus_slave_t s_slave; /* non-const: slave_addr can change at runtime */

/* ── Flash helpers ───────────────────────────────────────────────────────── */
/* FlashGetBank() and FlashGetPage() are provided by shared/Src/helpers.c.
 * FlashGetBank() is BFB2-aware: it returns the physical bank that corresponds
 * to the given CPU address, inverting the selection when the STM32G4 bank-swap
 * (SYSCFG_MEMRMP.FB_MODE) is active. */

/**
 * Erase @p size bytes starting at @p base_addr.
 *
 * The erase range is rounded up to whole flash pages.  The erase is performed
 * on all pages that overlap the [base_addr, base_addr+size) range, which means
 * the OTA slot is always fully erased regardless of partial-page boundaries.
 *
 * @return HAL_OK on success, HAL_ERROR on erase failure (page_err is logged).
 */
static HAL_StatusTypeDef ota_flash_erase(uint32_t base_addr, uint32_t size)
{
  FLASH_EraseInitTypeDef erase  = {0};
  uint32_t               pg_err = 0U;

  /* Calculate first and last page numbers to erase */
  uint32_t fp = FlashGetPage(base_addr);
  uint32_t lp = FlashGetPage(base_addr + size - 1U);

  HAL_FLASH_Unlock();
  __HAL_FLASH_CLEAR_FLAG(
      FLASH_FLAG_OPTVERR); /* clear stale option-byte error */

  erase.TypeErase = FLASH_TYPEERASE_PAGES;
  erase.Banks     = FlashGetBank(base_addr);
  erase.Page      = fp;
  erase.NbPages   = lp - fp + 1U;

  HAL_StatusTypeDef st = HAL_FLASHEx_Erase(&erase, &pg_err);
  HAL_FLASH_Lock();
  return st;
}

/**
 * Program @p len bytes from @p data into flash at @p dest_addr.
 *
 * STM32G4 flash can only be programmed in 8-byte (doubleword) units.  This
 * function:
 *   • Programs all complete 8-byte blocks directly.
 *   • Pads the final partial block (if any) to 8 bytes with 0xFF before
 *     programming, so erased flash bytes outside the intended data region
 *     remain in the erased (0xFF) state.
 *
 * The destination address must be 8-byte aligned (guaranteed by the protocol
 * because OTA_CHUNK_LEN must be a multiple of 8 and chunks are sent in order).
 *
 * @return HAL_OK on success, HAL_ERROR if any doubleword program fails.
 */
static HAL_StatusTypeDef ota_flash_write(uint32_t       dest_addr,
                                         const uint8_t *data,
                                         uint16_t       len)
{
  if (len == 0U)
  {
    return HAL_OK;
  }

  HAL_FLASH_Unlock();
  __HAL_FLASH_CLEAR_FLAG(FLASH_FLAG_OPTVERR);

  HAL_StatusTypeDef st = HAL_OK;
  uint16_t          i  = 0U;

  /* Program full 8-byte doublewords */
  while ((i + 8U) <= len)
  {
    uint64_t dword;
    memcpy(&dword, data + i, 8U); /* safe unaligned copy into uint64 */
    st = HAL_FLASH_Program(FLASH_TYPEPROGRAM_DOUBLEWORD, dest_addr + i, dword);
    if (st != HAL_OK)
    {
      goto done;
    }
    i += 8U;
  }

  /* Program the final partial block, padded with 0xFF to fill 8 bytes */
  if (i < (uint16_t) len)
  {
    uint8_t  tail[8U];
    uint64_t dword;
    memset(tail, 0xFFU, sizeof(tail)); /* start with all-ones (erased) */
    memcpy(tail, data + i, (uint16_t) len - i); /* overwrite with real data */
    memcpy(&dword, tail, 8U);
    st = HAL_FLASH_Program(FLASH_TYPEPROGRAM_DOUBLEWORD, dest_addr + i, dword);
  }

done:
  HAL_FLASH_Lock();
  return st;
}

/* ── Modbus register callbacks ───────────────────────────────────────────── */

/**
 * FC03 read callback - maps register addresses to ota_ctx_t fields.
 *
 * Registers outside the OTA map (reserved holes 0x000D–0x000F) return 0.
 * Addresses beyond OTA_REG_DATA_END also return 0 rather than raising an
 * exception, because the engine already bounds-checks count against
 * MODBUS_MAX_READ_REGS before calling us.
 */
static uint8_t ota_read_regs(uint16_t start, uint16_t count, uint16_t *out)
{
  for (uint16_t i = 0U; i < count; i++)
  {
    uint16_t addr = start + i;
    switch (addr)
    {
    case OTA_REG_CTRL:
      out[i] = s_ctx.ctrl;
      break;
    case OTA_REG_STATUS:
      out[i] = s_ctx.status;
      break;
    case OTA_REG_FW_SIZE_HI:
      out[i] = s_ctx.fw_size_hi;
      break;
    case OTA_REG_FW_SIZE_LO:
      out[i] = s_ctx.fw_size_lo;
      break;
    case OTA_REG_CHUNK_OFF_HI:
      out[i] = s_ctx.chunk_off_hi;
      break;
    case OTA_REG_CHUNK_OFF_LO:
      out[i] = s_ctx.chunk_off_lo;
      break;
    case OTA_REG_CHUNK_LEN:
      out[i] = s_ctx.chunk_len;
      break;
    case OTA_REG_ERROR:
      out[i] = s_ctx.error;
      break;
    case OTA_REG_PROGRESS_HI:
      out[i] = s_ctx.progress_hi;
      break;
    case OTA_REG_PROGRESS_LO:
      out[i] = s_ctx.progress_lo;
      break;
    case OTA_REG_SLAVE_ADDR:
      out[i] = s_ctx.slave_addr_reg;
      break;
    case OTA_REG_BOOT_CNT_HI:
    case OTA_REG_BOOT_CNT_LO:
      out[i] = 0U; /* boot count no longer tracked */
      break;
    default:
      /* Data registers 0x0010–0x0087 */
      if (addr >= OTA_REG_DATA_BASE && addr <= OTA_REG_DATA_END)
      {
        out[i] = s_ctx.data[addr - OTA_REG_DATA_BASE];
      }
      else
      {
        out[i] = 0U; /* reserved / unknown - return 0, not an exception */
      }
      break;
    }
  }
  return MODBUS_EX_NONE;
}

/* ── OTA FSM handler functions ───────────────────────────────────────────── */

/**
 * Handle OTA_CTRL_BEGIN: validate the declared image size and schedule
 * the slot erase to happen after the Modbus response is sent.
 *
 * Sets status=BUSY and begin_pending=1.  The service loop will call
 * ota_flush_begin() after transmitting the response, which performs the
 * actual erase and transitions status to READY or ERROR.
 */
static uint8_t ota_handle_begin(void)
{
  s_ctx.target_base = FW_2_HDR_ADDR;

  /* Reconstruct the 32-bit image size from the two 16-bit registers */
  s_ctx.total_size =
      ((uint32_t) s_ctx.fw_size_hi << 16U) | (uint32_t) s_ctx.fw_size_lo;

  if (s_ctx.total_size == 0U || s_ctx.total_size > SLOT_TOTAL_SIZE)
  {
    DBG_PRINT("OTA: invalid image size %" PRIu32 "\r\n", s_ctx.total_size);
    s_ctx.error  = OTA_ERR_SIZE;
    s_ctx.status = OTA_STATUS_ERROR;
    return MODBUS_EX_NONE;
  }

  DBG_PRINT("OTA: BEGIN queued - target=0x%08" PRIX32 " size=%" PRIu32 "\r\n",
            s_ctx.target_base,
            s_ctx.total_size);

  /* Reset progress counters; status=BUSY until the deferred erase completes */
  s_ctx.status        = OTA_STATUS_BUSY;
  s_ctx.error         = OTA_ERR_NONE;
  s_ctx.bytes_written = 0U;
  s_ctx.progress_hi   = 0U;
  s_ctx.progress_lo   = 0U;
  s_ctx.ota_active    = 1U;
  s_ctx.abort_flag    = 0U;
  s_ctx.begin_pending = 1U; /* deferred: erase after response */
  return MODBUS_EX_NONE;
}

/**
 * Handle OTA_CTRL_COMMIT: validate the written image and schedule a system
 * reset to happen after the Modbus response is sent.
 *
 * Runs Boot_ValidateSlot() synchronously (fast, no flash erase).  On success
 * sets status=DONE and reset_pending=1.  On failure sets status=ERROR.
 */
static uint8_t ota_handle_commit(void)
{
  /* Only allow commit from READY or DONE states */
  if (s_ctx.status != OTA_STATUS_READY && s_ctx.status != OTA_STATUS_DONE)
  {
    s_ctx.error  = OTA_ERR_NOT_READY;
    s_ctx.status = OTA_STATUS_ERROR;
    return MODBUS_EX_NONE;
  }

  DBG_PRINT("OTA: COMMIT - validating 0x%08" PRIX32 "\r\n", s_ctx.target_base);

  /* Boot_ValidateSlot() checks: header magic -> image size ->
   * CRC32 -> SHA-256 -> ECDSA P-256 signature. */
  const fw_header_t *hdr = (const fw_header_t *) s_ctx.target_base;
  if (Boot_ValidateSlot(hdr) != STAT_OK)
  {
    DBG_PRINT("OTA: validation failed\r\n");
    s_ctx.error  = OTA_ERR_VALIDATION;
    s_ctx.status = OTA_STATUS_ERROR;
    return MODBUS_EX_NONE;
  }

  /* Validation passed -- response is sent first, then the service loop resets
   */
  s_ctx.status        = OTA_STATUS_DONE;
  s_ctx.reset_pending = 1U;
  DBG_PRINT("OTA: COMMIT ok - reset pending after response\r\n");
  return MODBUS_EX_NONE;
}

/**
 * Handle OTA_CTRL_ABORT: return the state machine to IDLE and signal the
 * service loop to exit after this response is sent.
 */
static void ota_handle_abort(void)
{
  DBG_PRINT("OTA: ABORT\r\n");
  s_ctx.status     = OTA_STATUS_IDLE;
  s_ctx.error      = OTA_ERR_NONE;
  s_ctx.ota_active = 0U;
  s_ctx.abort_flag = 1U; /* service loop will break after this response */
}

/**
 * Validate an incoming chunk and schedule the flash write to happen after the
 * Modbus response is sent.
 *
 * Checks that the chunk length and offset are valid, then sets status=BUSY and
 * chunk_pending=1.  The service loop will call ota_flush_chunk() after
 * transmitting the response to perform the actual flash programming.
 */
static uint8_t ota_prepare_chunk(void)
{
  /* Guard: do not write after a previous error */
  if (s_ctx.status == OTA_STATUS_ERROR)
  {
    return MODBUS_EX_NONE;
  }

  /* Guard: slot must have been erased first */
  if (s_ctx.status != OTA_STATUS_READY)
  {
    s_ctx.error  = OTA_ERR_NOT_READY;
    s_ctx.status = OTA_STATUS_ERROR;
    return MODBUS_EX_NONE;
  }

  uint16_t clen = s_ctx.chunk_len;

  /* Validate chunk length: non-zero, within buffer, multiple of 8 */
  if (clen == 0U || clen > OTA_MAX_CHUNK_BYTES || (clen & 0x7U) != 0U)
  {
    s_ctx.error  = OTA_ERR_CHUNK_LEN;
    s_ctx.status = OTA_STATUS_ERROR;
    return MODBUS_EX_NONE;
  }

  /* Reconstruct the 32-bit byte offset and bounds-check it */
  uint32_t off =
      ((uint32_t) s_ctx.chunk_off_hi << 16U) | (uint32_t) s_ctx.chunk_off_lo;
  if (off + clen > SLOT_TOTAL_SIZE)
  {
    s_ctx.error  = OTA_ERR_OFFSET;
    s_ctx.status = OTA_STATUS_ERROR;
    return MODBUS_EX_NONE;
  }

  /* Mark busy; deferred flash write runs in the service loop after transmit */
  s_ctx.status        = OTA_STATUS_BUSY;
  s_ctx.chunk_pending = 1U;
  return MODBUS_EX_NONE;
}

/* ── Deferred flash operation flush functions ───────────────────────────────
 */

/**
 * Execute the deferred slot erase (scheduled by ota_handle_begin).
 * Called from the service loop after the Modbus response has been transmitted,
 * so the master always receives a timely BUSY response and can poll for READY.
 */
static void ota_flush_begin(void)
{
  s_ctx.begin_pending = 0U;

  DBG_PRINT("OTA: erasing slot 0x%08" PRIX32 " (%" PRIu32 " bytes)\r\n",
            s_ctx.target_base,
            (uint32_t) SLOT_TOTAL_SIZE);

  /* Erase SLOT_TOTAL_SIZE bytes starting at the inactive slot header.
   * This lands exactly at the storage page boundary, so persistent
   * storage is never touched. */
  if (ota_flash_erase(s_ctx.target_base, SLOT_TOTAL_SIZE) != HAL_OK)
  {
    DBG_PRINT("OTA: erase failed\r\n");
    s_ctx.error  = OTA_ERR_FLASH;
    s_ctx.status = OTA_STATUS_ERROR;
  }
  else
  {
    s_ctx.status = OTA_STATUS_READY;
    DBG_PRINT("OTA: slot erased, ready for chunks\r\n");
  }
}

/**
 * Execute the deferred chunk flash write (scheduled by ota_prepare_chunk).
 * Called from the service loop after the Modbus response has been transmitted.
 * Unpacks the Modbus register data, programs flash, and updates progress.
 */
static void ota_flush_chunk(void)
{
  s_ctx.chunk_pending = 0U;

  uint16_t clen = s_ctx.chunk_len;
  uint32_t off =
      ((uint32_t) s_ctx.chunk_off_hi << 16U) | (uint32_t) s_ctx.chunk_off_lo;

  /* Unpack Modbus registers (big-endian pairs) back into raw bytes.
   * Each register holds two bytes: high byte first, low byte second. */
  uint8_t  chunk_bytes[OTA_MAX_CHUNK_BYTES];
  uint16_t regs_needed = (clen + 1U) / 2U;
  for (uint16_t r = 0U; r < regs_needed; r++)
  {
    chunk_bytes[r * 2U]      = (uint8_t) (s_ctx.data[r] >> 8U);
    chunk_bytes[r * 2U + 1U] = (uint8_t) (s_ctx.data[r]);
  }

  /* Program the chunk into the inactive slot at the given offset */
  uint32_t dest = s_ctx.target_base + off;
  if (ota_flash_write(dest, chunk_bytes, clen) != HAL_OK)
  {
    DBG_PRINT("OTA: flash write failed at 0x%08" PRIX32 "\r\n", dest);
    s_ctx.error  = OTA_ERR_FLASH;
    s_ctx.status = OTA_STATUS_ERROR;
    return;
  }

  /* Update progress counters */
  s_ctx.bytes_written += clen;
  s_ctx.progress_hi = (uint16_t) (s_ctx.bytes_written >> 16U);
  s_ctx.progress_lo = (uint16_t) (s_ctx.bytes_written);
  s_ctx.chunk_len   = 0U; /* clear so a stale length cannot re-trigger */

  /* Transition to DONE once all declared bytes have been programmed;
   * otherwise stay READY to accept the next chunk */
  s_ctx.status = (s_ctx.bytes_written >= s_ctx.total_size) ? OTA_STATUS_DONE
                                                           : OTA_STATUS_READY;

  DBG_PRINT("OTA: chunk OK off=0x%08" PRIX32 " len=%u written=%" PRIu32 "\r\n",
            off,
            clen,
            s_ctx.bytes_written);
}

/* ── FC16 write callback ─────────────────────────────────────────────────── */

/**
 * FC16 write callback - processes control words, metadata, and data chunks.
 *
 * All register writes are applied to the in-RAM ota_ctx_t first (Pass 1).
 * Heavy work (flash erase, flash write, system reset) is deferred via pending
 * flags set in the handler functions.  The service loop flushes these flags
 * after HAL_UART_Transmit returns, so the Modbus response is always sent
 * before any blocking flash operation.
 */
static uint8_t ota_write_regs(uint16_t        start,
                              uint16_t        count,
                              const uint16_t *regs)
{
  /* Flags set during the register-store loop; actions happen after */
  uint8_t ctrl_written      = 0U;
  uint8_t data_base_written = 0U;
  uint8_t addr_written      = 0U;

  /* ── Pass 1: store all written values into the context ──────────────── */
  for (uint16_t i = 0U; i < count; i++)
  {
    uint16_t addr = start + i;
    switch (addr)
    {
    case OTA_REG_CTRL:
      s_ctx.ctrl   = regs[i];
      ctrl_written = 1U;
      break;
    case OTA_REG_FW_SIZE_HI:
      s_ctx.fw_size_hi = regs[i];
      break;
    case OTA_REG_FW_SIZE_LO:
      s_ctx.fw_size_lo = regs[i];
      break;
    case OTA_REG_CHUNK_OFF_HI:
      s_ctx.chunk_off_hi = regs[i];
      break;
    case OTA_REG_CHUNK_OFF_LO:
      s_ctx.chunk_off_lo = regs[i];
      break;
    case OTA_REG_CHUNK_LEN:
      s_ctx.chunk_len = regs[i];
      break;
    case OTA_REG_SLAVE_ADDR:
      s_ctx.slave_addr_reg = regs[i];
      addr_written         = 1U;
      break;
    default:
      /* Data registers 0x0010–0x0087 */
      if (addr >= OTA_REG_DATA_BASE && addr <= OTA_REG_DATA_END)
      {
        s_ctx.data[addr - OTA_REG_DATA_BASE] = regs[i];
        /* Writing the FIRST data register triggers the chunk flash write.
         * The protocol requires chunk offset and length to be set BEFORE
         * the data write arrives at this address. */
        if (addr == OTA_REG_DATA_BASE)
        {
          data_base_written = 1U;
        }
      }
      break;
    }
  }

  /* ── Pass 2a: slave address update ─────────────────────────────────── */
  if (addr_written)
  {
    uint8_t new_addr = (uint8_t) (s_ctx.slave_addr_reg & 0xFFU);
    if (new_addr >= STORAGE_MODBUS_ADDR_MIN &&
        new_addr <= STORAGE_MODBUS_ADDR_MAX)
    {
      /* Update the active slave object immediately so subsequent frames
       * can use the new address without a reset. */
      s_slave.slave_addr          = new_addr;
      s_ctx.storage.modbus_addr   = new_addr;
      s_ctx.storage_write_pending = 1U; /* flush to flash after response */
      DBG_PRINT("OTA: slave addr updated to %u\r\n", (unsigned) new_addr);
    }
    else
    {
      /* Out-of-range value: restore the register to the current valid addr */
      s_ctx.slave_addr_reg = (uint16_t) s_slave.slave_addr;
    }
  }

  /* ── Pass 2b: OTA control word ──────────────────────────────────────── */
  if (ctrl_written)
  {
    switch (s_ctx.ctrl)
    {
    case OTA_CTRL_BEGIN:
      return ota_handle_begin();
    case OTA_CTRL_COMMIT:
      return ota_handle_commit();
    case OTA_CTRL_ABORT:
      ota_handle_abort();
      break;
    default:
      break;
    }
  }

  /* ── Pass 2c: chunk data (deferred flash write) ─────────────────────── */
  if (data_base_written && s_ctx.ota_active)
  {
    return ota_prepare_chunk();
  }

  return MODBUS_EX_NONE;
}

/* ── UART frame reception ────────────────────────────────────────────────── */

/**
 * Receive one complete Modbus RTU frame into @p buf.
 *
 * Frame detection relies on the 3.5-character inter-frame silence gap:
 *   • Block on the first byte using @p first_timeout_ms.
 *     - During the boot window:  500 ms  (returns if no OTA interest)
 *     - In fallback / OTA-trigger mode: HAL_MAX_DELAY (waits indefinitely)
 *     - Once OTA has begun: HAL_MAX_DELAY (mid-session pause cannot abort)
 *   • Each subsequent byte uses a 2 ms timeout.
 *     At 19200 8E1 (11 bits/char × 573 µs/char = 573 µs/char):
 *       3.5 chars × 573 µs ≈ 2.0 ms  ← exactly our inter-byte timeout
 *     When the bus goes silent for 2 ms between bytes, HAL_UART_Receive
 *     returns HAL_TIMEOUT, and we treat the accumulated bytes as a complete
 *     frame.
 *
 * @return Number of bytes accumulated (0 = first-byte timeout, no frame).
 */
static uint16_t receive_frame(uint8_t *buf,
                              uint16_t max_len,
                              uint32_t first_timeout_ms)
{
  uint16_t len = 0U;

  /* Wait for the start of a frame */
  if (HAL_UART_Receive(&huart1, buf, 1U, first_timeout_ms) != HAL_OK)
  {
    return 0U; /* timeout - no frame arrived */
  }
  len = 1U;

  /* Accumulate bytes until an inter-frame gap (2 ms silence) */
  while (len < max_len)
  {
    if (HAL_UART_Receive(&huart1, buf + len, 1U, 2U) != HAL_OK)
    {
      break; /* 2 ms gap detected - frame is complete */
    }
    len++;
  }
  return len;
}

/* ── Public API ──────────────────────────────────────────────────────────── */

/**
 * @brief  Run the Modbus OTA service (see modbus_ota.h for full API doc).
 *
 * Implementation notes:
 *   - Context is re-initialised from persistent storage on each call.
 *   - Flash erase (BEGIN), flash write (chunk DATA), storage write (slave
 * addr), and system reset (COMMIT) are all deferred to after HAL_UART_Transmit
 * so the Modbus response is always sent before any blocking operation begins.
 *   - Once OTA_CTRL_BEGIN is received the inter-frame timeout is raised to
 *     HAL_MAX_DELAY so a slow chunk sender cannot accidentally time out the
 *     session.
 */
void ModbusOTA_Run(uint32_t first_byte_timeout_ms)
{
  /* Initialise context - any previous session state is discarded */
  memset(&s_ctx, 0, sizeof(s_ctx));

  /* Load persistent storage to get the slave address and boot count */
  Storage_Read(&s_ctx.storage);

  /* Populate read-only register mirrors from storage */
  s_ctx.slave_addr_reg = (uint16_t) s_ctx.storage.modbus_addr;

  /* Configure the Modbus slave descriptor with the persisted slave address */
  s_slave.slave_addr = s_ctx.storage.modbus_addr;
  s_slave.read_regs  = ota_read_regs;
  s_slave.write_regs = ota_write_regs;

  uint8_t rx_buf[MODBUS_FRAME_MAX];
  uint8_t tx_buf[MODBUS_FRAME_MAX];

  for (;;)
  {
    /* Once OTA has started (BEGIN received), wait indefinitely for each
     * frame so a deliberate pause by the sender cannot abort the session.
     * Before BEGIN, use the caller-supplied timeout. */
    uint32_t fb_timeout =
        s_ctx.ota_active ? HAL_MAX_DELAY : first_byte_timeout_ms;

    uint16_t rx_len = receive_frame(rx_buf, sizeof(rx_buf), fb_timeout);

    if (rx_len == 0U)
    {
      /* First-byte timeout expired with no frame - OTA was never started.
       * Return so the bootloader can proceed with the normal boot. */
      break;
    }

    /* Let the engine validate CRC, dispatch to callbacks, and build the
     * response.  Returns 0 if the frame should be silently ignored. */
    uint16_t tx_len = Modbus_ProcessFrame(&s_slave, rx_buf, rx_len, tx_buf);
    if (tx_len > 0U)
    {
      /* The RS-485 DE pin is managed automatically by HAL_RS485Ex_Init,
       * so no explicit GPIO toggling is needed before/after transmit. */
      HAL_UART_Transmit(&huart1, tx_buf, tx_len, HAL_MAX_DELAY);
    }

    /* ── Deferred operations (all run AFTER the response is sent) ──────── */

    /* 1. Slot erase (triggered by CTRL=BEGIN) */
    if (s_ctx.begin_pending)
    {
      ota_flush_begin();
    }

    /* 2. Chunk flash write (triggered by write to OTA_DATA[0]) */
    if (s_ctx.chunk_pending)
    {
      ota_flush_chunk();
    }

    /* 3. Slave-address change persist to flash */
    if (s_ctx.storage_write_pending)
    {
      s_ctx.storage_write_pending = 0U;
      Storage_Write(&s_ctx.storage);
    }

    /* 4. System reset (triggered by CTRL=COMMIT after successful validation).
     *    Short delay ensures the UART TX shift register has fully drained. */
    if (s_ctx.reset_pending)
    {
      HAL_Delay(10U);
      NVIC_SystemReset();
      /* Does not return */
    }

    /* OTA_CTRL_ABORT was received - exit the service loop */
    if (s_ctx.abort_flag)
    {
      break;
    }
  }
}
