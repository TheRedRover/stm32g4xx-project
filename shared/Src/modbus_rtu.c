/**
 * @file  modbus_rtu.c
 * @brief Minimal Modbus RTU slave engine -- FC03 (Read Holding Registers)
 *        and FC16 (Write Multiple Registers).
 *
 * ── Design notes ─────────────────────────────────────────────────────────────
 *
 *  This file is intentionally HAL-independent and transport-agnostic.
 *  It operates entirely on raw byte buffers and delegates register access to
 *  two application-provided callbacks (read_regs / write_regs).  The caller
 *  is responsible for:
 *    • Receiving the raw frame bytes (blocking or DMA-based, any UART/RS-485).
 *    • Detecting the end-of-frame (3.5-character silence gap).
 *    • Transmitting the response bytes produced by Modbus_ProcessFrame().
 *
 *  The module is safe to use from a single thread/context; it contains no
 *  global state -- all state lives in the caller-supplied modbus_slave_t and
 *  in local stack variables.
 */

#include "modbus_rtu.h"

/* ── CRC-16 ──────────────────────────────────────────────────────────────────
 *
 *  Modbus RTU uses CRC-16/ARC (also known as CRC-16/IBM):
 *    Polynomial : 0x8005 (reflected -> 0xA001 used in the algorithm below)
 *    Initial    : 0xFFFF
 *    Input refl : yes (bits processed LSB-first)
 *    Output refl: yes
 *    Final XOR  : 0x0000
 *
 *  The "reflected" property means we feed bits into the CRC LSB-first.
 *  Equivalently, we XOR each data byte into the LOW 8 bits of the CRC, then
 *  shift RIGHT (instead of left), and XOR with the reflected polynomial
 *  0xA001 when the shifted-out bit is 1.
 *
 *  In the frame the CRC is sent LITTLE-ENDIAN: low byte first, high byte
 *  second.  This is the only place in Modbus RTU where little-endian order
 *  is used -- everything else (addresses, register values) is big-endian.
 */

uint16_t Modbus_CRC16(const uint8_t *buf, uint16_t len)
{
  uint16_t crc = 0xFFFFU; /* initialise to all-ones as per the standard */

  for (uint16_t i = 0U; i < len; i++)
  {
    /* XOR the next data byte into the low 8 bits of the accumulator.
     * The high byte of crc is not touched here -- it participates through
     * the shift-and-XOR loop below. */
    crc ^= (uint16_t) buf[i];

    /* Process all 8 bits, LSB first (reflected algorithm). */
    for (int b = 0; b < 8; b++)
    {
      if (crc & 1U)
      {
        /* The bit that is about to be shifted out is 1:
         * shift right (discard the bit) then XOR with the reflected
         * polynomial 0xA001 = mirror of 0x8005. */
        crc = (crc >> 1U) ^ 0xA001U;
      }
      else
      {
        /* Bit is 0: just shift right, no XOR. */
        crc >>= 1U;
      }
    }
  }

  return crc; /* result is already in reflected output order */
}

/* ── Frame processor ─────────────────────────────────────────────────────────
 *
 *  A complete Modbus RTU request frame looks like:
 *
 *    [slave_addr:1][fc:1][data:N][crc_lo:1][crc_hi:1]
 *
 *  Minimum total length = 6 bytes (addr + FC + 2 data bytes + 2 CRC bytes).
 *
 *  This function:
 *    1. Rejects frames that are too short, addressed to a different slave, or
 *       carry a bad CRC -- all silently (no response), per Modbus spec.
 *    2. Dispatches FC03 or FC16 to the appropriate handler.
 *    3. Builds the normal response (or an exception response on error).
 *    4. Appends the CRC of the outgoing response.
 *    5. Returns the total response length (0 = send nothing).
 */

uint16_t Modbus_ProcessFrame(const modbus_slave_t *slave,
                             const uint8_t        *rx_buf,
                             uint16_t              rx_len,
                             uint8_t              *tx_buf)
{
  /* ── 1. Minimum length check ────────────────────────────────────────── */
  /* addr(1) + fc(1) + data_min(2) + crc(2) = 6 bytes minimum */
  if (rx_len < 6U)
  {
    return 0U; /* frame too short -- ignore */
  }

  /* ── 2. Slave address filter ────────────────────────────────────────── */
  /* Every frame begins with the target slave address.  Discard silently if
   * this frame is not addressed to us (Modbus spec: slaves must not reply
   * to frames with a different address). */
  if (rx_buf[0] != slave->slave_addr)
  {
    return 0U;
  }

  /* ── 3. CRC verification ─────────────────────────────────────────────── */
  /* The CRC covers everything from the first byte up to (but not including)
   * the two CRC bytes at the end.
   * Frame wire order: [... data ...][crc_lo][crc_hi]
   * Reassemble as little-endian uint16: lo | (hi << 8). */
  uint16_t crc_recv =
      (uint16_t) rx_buf[rx_len - 2U] | ((uint16_t) rx_buf[rx_len - 1U] << 8U);
  if (Modbus_CRC16(rx_buf, rx_len - 2U) != crc_recv)
  {
    return 0U; /* CRC mismatch -- discard without responding */
  }

  /* ── Begin building the response ───────────────────────────────────── */
  /* All response frames begin by echoing the slave address and function
   * code.  Both may be overwritten later if an exception is raised. */
  uint8_t fc = rx_buf[1];
  uint8_t exception =
      MODBUS_EX_NONE;     /* assume success until proven otherwise */
  uint16_t resp_len = 0U; /* body bytes before CRC */

  tx_buf[0] = rx_buf[0]; /* echo slave address */
  tx_buf[1] = fc;        /* echo function code (may become fc|0x80 on error) */

  /* ── 4a. FC03: Read Holding Registers ──────────────────────────────── */
  if (fc == MODBUS_FC_READ_HOLDING_REGS)
  {
    /* Request data field layout:
     *   rx_buf[2..3]  starting register address (big-endian uint16)
     *   rx_buf[4..5]  quantity of registers     (big-endian uint16)  */
    uint16_t start = ((uint16_t) rx_buf[2] << 8U) | rx_buf[3];
    uint16_t count = ((uint16_t) rx_buf[4] << 8U) | rx_buf[5];

    /* Quantity must be 1–125 per Modbus spec §6.1. */
    if (count == 0U || count > MODBUS_MAX_READ_REGS)
    {
      exception = MODBUS_EX_ILLEGAL_VALUE;
    }
    else
    {
      /* Allocate a temporary register buffer on the stack and ask the
       * application to fill it.  The callback returns MODBUS_EX_NONE
       * on success or an exception code that will be forwarded. */
      uint16_t regs[MODBUS_MAX_READ_REGS];
      exception = slave->read_regs(start, count, regs);

      if (exception == MODBUS_EX_NONE)
      {
        /* Normal FC03 response:
         *   tx_buf[2]       = byte count (count × 2, because 2 bytes per reg)
         *   tx_buf[3+2i]    = register[i] high byte (big-endian)
         *   tx_buf[3+2i+1]  = register[i] low  byte
         *   total body bytes (before CRC) = 1 + count*2               */
        tx_buf[2] = (uint8_t) (count * 2U); /* byte count field */
        for (uint16_t i = 0U; i < count; i++)
        {
          tx_buf[3U + i * 2U] = (uint8_t) (regs[i] >> 8U); /* high */
          tx_buf[4U + i * 2U] = (uint8_t) (regs[i]);       /* low  */
        }
        resp_len = 3U + count * 2U;
      }
    }

    /* ── 4b. FC16: Write Multiple Registers ────────────────────────────── */
  }
  else if (fc == MODBUS_FC_WRITE_MULTIPLE_REGS)
  {
    /* Request data field layout:
     *   rx_buf[2..3]  starting register address  (big-endian uint16)
     *   rx_buf[4..5]  quantity of registers      (big-endian uint16)
     *   rx_buf[6]     byte count (= quantity × 2)
     *   rx_buf[7..]   register values, MSByte first (big-endian)   */
    uint16_t start    = ((uint16_t) rx_buf[2] << 8U) | rx_buf[3];
    uint16_t count    = ((uint16_t) rx_buf[4] << 8U) | rx_buf[5];
    uint8_t  byte_cnt = rx_buf[6];

    /* Validate: quantity 1–123, and byte_count must equal quantity×2.
     * The byte_count cross-check catches masters that send inconsistent
     * PDU lengths and guards against buffer overruns. */
    if (count == 0U || count > MODBUS_MAX_WRITE_REGS ||
        byte_cnt != (uint8_t) (count * 2U))
    {
      exception = MODBUS_EX_ILLEGAL_VALUE;
    }
    else if (rx_len < (uint16_t) (7U + byte_cnt + 2U))
    {
      /* Frame is shorter than the declared data payload + CRC.
       * Return 0 so the caller can accumulate more bytes.
       * In practice this should not happen because the caller waits for
       * the full inter-frame silence gap before calling us. */
      return 0U;
    }
    else
    {
      /* Unpack the raw bytes into 16-bit register values (big-endian).
       * Register i is at bytes (7 + i*2) and (8 + i*2). */
      uint16_t regs[MODBUS_MAX_WRITE_REGS];
      for (uint16_t i = 0U; i < count; i++)
      {
        regs[i] = ((uint16_t) rx_buf[7U + i * 2U] << 8U) |
                  (uint16_t) rx_buf[8U + i * 2U];
      }

      /* Deliver values to the application callback. */
      exception = slave->write_regs(start, count, regs);

      if (exception == MODBUS_EX_NONE)
      {
        /* Normal FC16 response: echo starting address and quantity.
         * This is always 6 bytes of body (before CRC):
         *   tx_buf[2..3]  start address (big-endian) -- copied from request
         *   tx_buf[4..5]  quantity      (big-endian) -- copied from request  */
        tx_buf[2] = rx_buf[2];
        tx_buf[3] = rx_buf[3];
        tx_buf[4] = rx_buf[4];
        tx_buf[5] = rx_buf[5];
        resp_len  = 6U;
      }
    }
  }
  else
  {
    /* ── 4c. Unsupported function code ──────────────────────────────── */
    exception = MODBUS_EX_ILLEGAL_FUNCTION;
  }

  /* ── 5. Exception response ──────────────────────────────────────────── */
  /* If any step set a non-zero exception code, overwrite the response with
   * the standard Modbus exception frame:
   *   tx_buf[1] = fc | 0x80   (bit 7 set signals an exception to the master)
   *   tx_buf[2] = exception code
   * Total body = 3 bytes (addr + fc|0x80 + code), before CRC. */
  if (exception != MODBUS_EX_NONE)
  {
    tx_buf[1] = fc | 0x80U; /* set MSbit of function code */
    tx_buf[2] = exception;
    resp_len  = 3U;
  }

  /* ── 6. Append CRC ──────────────────────────────────────────────────── */
  /* Compute the CRC over the entire response body, then append it
   * little-endian (low byte first) as required by the RTU standard. */
  uint16_t crc          = Modbus_CRC16(tx_buf, resp_len);
  tx_buf[resp_len]      = (uint8_t) (crc);       /* CRC low byte  */
  tx_buf[resp_len + 1U] = (uint8_t) (crc >> 8U); /* CRC high byte */
  resp_len += 2U;

  /* Return the total number of bytes the caller should transmit. */
  return resp_len;
}
