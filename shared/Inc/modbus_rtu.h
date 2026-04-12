/**
 * @file    modbus_rtu.h
 * @brief   Minimal Modbus RTU slave engine (portable, no HAL dependency).
 *
 * Supports:
 *   - FC 0x03  Read Holding Registers
 *   - FC 0x10  Write Multiple Registers
 *
 * Usage:
 *   1. Fill a modbus_slave_t with the slave address and callbacks.
 *   2. Receive a raw RTU frame from the transport layer.
 *   3. Call Modbus_ProcessFrame(); if the return value is non-zero, transmit
 *      the response bytes back through the transport layer.
 */

#ifndef MODBUS_RTU_H
#define MODBUS_RTU_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ── Function codes ──────────────────────────────────────────────────────── */
#define MODBUS_FC_READ_HOLDING_REGS 0x03U
#define MODBUS_FC_WRITE_MULTIPLE_REGS 0x10U

/* ── Exception codes ─────────────────────────────────────────────────────── */
#define MODBUS_EX_NONE 0x00U
#define MODBUS_EX_ILLEGAL_FUNCTION 0x01U
#define MODBUS_EX_ILLEGAL_ADDRESS 0x02U
#define MODBUS_EX_ILLEGAL_VALUE 0x03U
#define MODBUS_EX_SLAVE_FAILURE 0x04U

/* ── Protocol limits ─────────────────────────────────────────────────────── */
/** Max registers per FC03 request (Modbus spec §6.3). */
#define MODBUS_MAX_READ_REGS 125U
/** Max registers per FC16 request (Modbus spec §6.12). */
#define MODBUS_MAX_WRITE_REGS 123U
/** Worst-case frame size: FC16 with 123 regs = 1+1+2+2+1+246+2 = 255 bytes. */
#define MODBUS_FRAME_MAX 260U

/* ── Slave descriptor ────────────────────────────────────────────────────── */
typedef struct
{
  uint8_t slave_addr;

  /**
   * Read holding registers [start_reg .. start_reg + count - 1] into out[].
   * @return MODBUS_EX_NONE on success, or a Modbus exception code.
   */
  uint8_t (*read_regs)(uint16_t start_reg, uint16_t count, uint16_t *out);

  /**
   * Write count holding registers starting at start_reg from regs[].
   * @return MODBUS_EX_NONE on success, or a Modbus exception code.
   */
  uint8_t (*write_regs)(uint16_t        start_reg,
                        uint16_t        count,
                        const uint16_t *regs);
} modbus_slave_t;

/* ── Public API ──────────────────────────────────────────────────────────── */

/**
 * Compute the Modbus CRC-16 (poly 0x8005, reflected, init 0xFFFF).
 *
 * @param buf  Input bytes.
 * @param len  Number of bytes.
 * @return     16-bit CRC value.
 */
uint16_t Modbus_CRC16(const uint8_t *buf, uint16_t len);

/**
 * Process one complete Modbus RTU request and write the response to tx_buf.
 *
 * Filters by slave address, verifies the CRC, dispatches to the appropriate
 * callback, and builds the response frame including its CRC.
 *
 * @param slave   Slave descriptor with address and register callbacks.
 * @param rx_buf  Received raw bytes (complete RTU frame).
 * @param rx_len  Number of received bytes.
 * @param tx_buf  Output buffer for the response (>= MODBUS_FRAME_MAX bytes).
 * @return Number of bytes written to tx_buf, or 0 if no response should be
 *         sent (address mismatch, CRC error, incomplete frame).
 */
uint16_t Modbus_ProcessFrame(const modbus_slave_t *slave,
                             const uint8_t        *rx_buf,
                             uint16_t              rx_len,
                             uint8_t              *tx_buf);

#ifdef __cplusplus
}
#endif

#endif /* MODBUS_RTU_H */
