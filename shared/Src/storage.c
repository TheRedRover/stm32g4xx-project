/**
 * @file  storage.c
 * @brief Persistent storage - dual-copy flash implementation.
 *
 * Uses STORAGE_PAGE1_ADDR (primary) and STORAGE_PAGE2_ADDR (mirror).
 * Write order: primary first, mirror second - power-safe for reads.
 */

#include "storage.h"

#include "helpers.h"
#include "memory_map.h"

#include <stddef.h>
#include <string.h>

/** Compute integrity tag: bitwise NOT of the sum of all bytes before checksum.
 */
static uint32_t compute_checksum(const storage_t *s)
{
  uint32_t       sum = 0U;
  const uint8_t *p   = (const uint8_t *) s;
  for (size_t i = 0U; i < offsetof(storage_t, checksum); i++)
  {
    sum += p[i];
  }
  return ~sum;
}

static bool is_valid(const storage_t *s)
{
  return (s->magic == STORAGE_MAGIC) && (s->checksum == compute_checksum(s)) &&
         (s->modbus_addr >= STORAGE_MODBUS_ADDR_MIN) &&
         (s->modbus_addr <= STORAGE_MODBUS_ADDR_MAX);
}

/**
 * Erase and program one storage copy at @p dest_addr.
 * storage_t is exactly 16 bytes = 2 doublewords - no tail padding needed.
 */
static HAL_StatusTypeDef write_copy(uint32_t dest_addr, const storage_t *s)
{
  FLASH_EraseInitTypeDef erase    = {0};
  uint32_t               page_err = 0U;
  uint32_t               fp       = FlashGetPage(dest_addr);
  uint32_t lp = FlashGetPage(dest_addr + STORAGE_PAGE_SIZE - 1U);

  HAL_FLASH_Unlock();
  __HAL_FLASH_CLEAR_FLAG(FLASH_FLAG_ALL_ERRORS);

  erase.TypeErase = FLASH_TYPEERASE_PAGES;
  erase.Banks     = FlashGetBank(dest_addr);
  erase.Page      = fp;
  erase.NbPages   = lp - fp + 1U;

  HAL_StatusTypeDef st = HAL_FLASHEx_Erase(&erase, &page_err);
  if (st != HAL_OK)
  {
    HAL_FLASH_Lock();
    return st;
  }

  /* Program the record as doublewords (storage_t = 16 bytes = 2 × 8 B) */
  const uint8_t *src  = (const uint8_t *) s;
  uint32_t       addr = dest_addr;
  uint32_t       rem  = (uint32_t) sizeof(storage_t);

  while (rem >= 8U)
  {
    uint64_t dword;
    memcpy(&dword, src, 8U);
    st = HAL_FLASH_Program(FLASH_TYPEPROGRAM_DOUBLEWORD, addr, dword);
    if (st != HAL_OK)
    {
      HAL_FLASH_Lock();
      return st;
    }
    src += 8U;
    addr += 8U;
    rem -= 8U;
  }

  /* Tail: pad remaining bytes to a doubleword with 0xFF */
  if (rem > 0U)
  {
    uint8_t  tail[8U];
    uint64_t dword;
    memset(tail, 0xFFU, sizeof(tail));
    memcpy(tail, src, rem);
    memcpy(&dword, tail, 8U);
    st = HAL_FLASH_Program(FLASH_TYPEPROGRAM_DOUBLEWORD, addr, dword);
  }

  HAL_FLASH_Lock();
  return st;
}

/* ── Public API ──────────────────────────────────────────────────────────── */

void Storage_SetDefaults(storage_t *s)
{
  memset(s, 0U, sizeof(*s));
  s->magic       = STORAGE_MAGIC;
  s->modbus_addr = STORAGE_MODBUS_ADDR_DEFAULT;
  s->checksum    = compute_checksum(s);
}

bool Storage_Read(storage_t *out)
{
  /* Try primary copy */
  storage_t tmp;
  memcpy(&tmp, (const void *) STORAGE_PAGE1_ADDR, sizeof(tmp));
  if (is_valid(&tmp))
  {
    *out = tmp;
    return true;
  }

  /* Fall back to mirror copy */
  memcpy(&tmp, (const void *) STORAGE_PAGE2_ADDR, sizeof(tmp));
  if (is_valid(&tmp))
  {
    *out = tmp;
    return true;
  }

  /* Both invalid - use factory defaults */
  Storage_SetDefaults(out);
  return false;
}

HAL_StatusTypeDef Storage_Write(const storage_t *s)
{
  /* Build a working copy with a freshly computed checksum */
  storage_t tmp;
  memcpy(&tmp, s, sizeof(tmp));
  tmp.checksum = compute_checksum(&tmp);

  /* Write primary first, then mirror.
   * If power is lost after primary is written the mirror still holds the
   * previous valid record.  If power is lost between the two writes, next
   * boot will use the newly written primary. */
  HAL_StatusTypeDef st = write_copy(STORAGE_PAGE1_ADDR, &tmp);
  if (st != HAL_OK)
  {
    return st;
  }
  return write_copy(STORAGE_PAGE2_ADDR, &tmp);
}

/**
 * Force-erase both storage flash pages using the BFB2-aware helpers from
 * helpers.h (FlashGetBank / FlashGetPage).  Intended only as a recovery step;
 * normal writes go through write_copy which already handles the erase.
 */
static HAL_StatusTypeDef erase_storage_pages(void)
{
  FLASH_EraseInitTypeDef erase    = {0};
  uint32_t               page_err = 0U;
  HAL_StatusTypeDef      st;

  HAL_FLASH_Unlock();
  __HAL_FLASH_CLEAR_FLAG(FLASH_FLAG_OPTVERR | FLASH_FLAG_OPERR |
                         FLASH_FLAG_PROGERR | FLASH_FLAG_WRPERR |
                         FLASH_FLAG_PGAERR | FLASH_FLAG_SIZERR |
                         FLASH_FLAG_PGSERR);

  erase.TypeErase = FLASH_TYPEERASE_PAGES;
  erase.NbPages   = STORAGE_PAGE_SIZE / PAGE_SIZE;

  /* Primary copy */
  erase.Banks = FlashGetBank(STORAGE_PAGE1_ADDR);
  erase.Page  = FlashGetPage(STORAGE_PAGE1_ADDR);
  st          = HAL_FLASHEx_Erase(&erase, &page_err);

  /* Mirror copy – always attempt even if primary erase failed */
  erase.Banks = FlashGetBank(STORAGE_PAGE2_ADDR);
  erase.Page  = FlashGetPage(STORAGE_PAGE2_ADDR);
  if (HAL_FLASHEx_Erase(&erase, &page_err) != HAL_OK)
  {
    st = HAL_ERROR;
  }

  HAL_FLASH_Lock();
  return st;
}

bool Storage_Recover(storage_t *out)
{
  storage_t defaults;
  Storage_SetDefaults(&defaults);

  /* Always give the caller a valid in-RAM record regardless of flash state. */
  *out = defaults;

  /* Attempt 1 – write_copy already handles erase internally; the error-flag
   * clearing added to write_copy handles the common case of stale flags left
   * by a prior BL replication or OTA write. */
  if (Storage_Write(&defaults) == HAL_OK)
  {
    storage_t verify;
    if (Storage_Read(&verify))
    {
      *out = verify;
      return true;
    }
  }

  /* Attempt 2 – explicitly erase both pages using the BFB2-aware helpers
   * (FlashGetBank / FlashGetPage) so the pages are cleanly blank before the
   * second write, regardless of what write_copy's internal erase encountered. */
  erase_storage_pages();

  if (Storage_Write(&defaults) == HAL_OK)
  {
    storage_t verify;
    if (Storage_Read(&verify))
    {
      *out = verify;
      return true;
    }
  }

  /* Flash is unresponsive - caller should proceed with the in-RAM defaults. */
  return false;
}
