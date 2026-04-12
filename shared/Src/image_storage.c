/**
 * @file  image_storage.c
 * @brief Persistent display image storage -- dual-copy flash implementation.
 */

#include "image_storage.h"

#include "helpers.h"
#include "memory_map.h"

#include <string.h>

/* ── Record layout (1032 bytes, fits in one 2 KB page) ───────────────────── */

typedef struct __attribute__((packed))
{
  uint32_t magic;
  uint8_t  fb[IMAGE_FB_SIZE]; /* 1024 bytes */
  uint32_t checksum;          /* ~(byte-sum of magic + fb) */
} image_record_t;

/* ── Internal helpers ────────────────────────────────────────────────────── */

static uint32_t compute_checksum(const image_record_t *r)
{
  uint32_t       sum = 0U;
  const uint8_t *p   = (const uint8_t *) r;
  /* Sum everything before the checksum field */
  for (size_t i = 0U; i < offsetof(image_record_t, checksum); i++)
  {
    sum += p[i];
  }
  return ~sum;
}

static bool is_valid(const image_record_t *r)
{
  return (r->magic == IMAGE_STORAGE_MAGIC) &&
         (r->checksum == compute_checksum(r));
}

static HAL_StatusTypeDef write_page(uint32_t dest, const image_record_t *r)
{
  FLASH_EraseInitTypeDef erase    = {0};
  uint32_t               page_err = 0U;

  HAL_FLASH_Unlock();
  __HAL_FLASH_CLEAR_FLAG(FLASH_FLAG_OPTVERR);

  erase.TypeErase = FLASH_TYPEERASE_PAGES;
  erase.Banks     = FlashGetBank(dest);
  erase.Page      = FlashGetPage(dest);
  erase.NbPages   = 1U;

  HAL_StatusTypeDef st = HAL_FLASHEx_Erase(&erase, &page_err);
  if (st != HAL_OK)
  {
    HAL_FLASH_Lock();
    return st;
  }

  /* Program the record as 8-byte doublewords */
  const uint8_t *src  = (const uint8_t *) r;
  uint32_t       addr = dest;
  uint32_t       rem  = (uint32_t) sizeof(image_record_t);

  while (rem > 0U)
  {
    uint8_t  block[8U];
    uint32_t chunk = (rem >= 8U) ? 8U : rem;
    memset(block, 0xFFU, sizeof(block));
    memcpy(block, src, chunk);
    uint64_t dword;
    memcpy(&dword, block, 8U);
    st = HAL_FLASH_Program(FLASH_TYPEPROGRAM_DOUBLEWORD, addr, dword);
    if (st != HAL_OK)
    {
      break;
    }
    src += chunk;
    addr += 8U;
    rem -= chunk;
  }

  HAL_FLASH_Lock();
  return st;
}

static HAL_StatusTypeDef erase_page(uint32_t addr)
{
  FLASH_EraseInitTypeDef erase    = {0};
  uint32_t               page_err = 0U;

  HAL_FLASH_Unlock();
  __HAL_FLASH_CLEAR_FLAG(FLASH_FLAG_OPTVERR);

  erase.TypeErase = FLASH_TYPEERASE_PAGES;
  erase.Banks     = FlashGetBank(addr);
  erase.Page      = FlashGetPage(addr);
  erase.NbPages   = 1U;

  HAL_StatusTypeDef st = HAL_FLASHEx_Erase(&erase, &page_err);
  HAL_FLASH_Lock();
  return st;
}

/* ── Public API ──────────────────────────────────────────────────────────── */

HAL_StatusTypeDef ImageStorage_Save(const uint8_t *fb)
{
  image_record_t r;
  r.magic = IMAGE_STORAGE_MAGIC;
  memcpy(r.fb, fb, IMAGE_FB_SIZE);
  r.checksum = compute_checksum(&r);

  HAL_StatusTypeDef st = write_page(IMAGE_PAGE1_ADDR, &r);
  if (st != HAL_OK)
  {
    return st;
  }
  return write_page(IMAGE_PAGE2_ADDR, &r);
}

bool ImageStorage_Load(uint8_t *fb_out)
{
  const image_record_t *r1 = (const image_record_t *) IMAGE_PAGE1_ADDR;
  if (is_valid(r1))
  {
    memcpy(fb_out, r1->fb, IMAGE_FB_SIZE);
    return true;
  }
  const image_record_t *r2 = (const image_record_t *) IMAGE_PAGE2_ADDR;
  if (is_valid(r2))
  {
    memcpy(fb_out, r2->fb, IMAGE_FB_SIZE);
    return true;
  }
  return false;
}

bool ImageStorage_Exists(void)
{
  const image_record_t *r1 = (const image_record_t *) IMAGE_PAGE1_ADDR;
  if (is_valid(r1))
  {
    return true;
  }
  const image_record_t *r2 = (const image_record_t *) IMAGE_PAGE2_ADDR;
  return is_valid(r2);
}

HAL_StatusTypeDef ImageStorage_Erase(void)
{
  HAL_StatusTypeDef st = erase_page(IMAGE_PAGE1_ADDR);
  if (st != HAL_OK)
  {
    return st;
  }
  return erase_page(IMAGE_PAGE2_ADDR);
}
