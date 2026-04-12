#ifndef __MEMORY_MAP_H
#define __MEMORY_MAP_H

#ifdef __cplusplus
extern "C" {
#endif

#ifdef __LINKER_SCRIPT__
/* If included by the linker preprocessor, define plain numbers */
#define _U(x) x
#else
/* If included by C code, append the U suffix */
#define _U(x) x##U
#endif

#define FLASH_BASE_ADDR _U(0x08000000)
#define BANK_SIZE (256 * _U(1024)) /* 256 KB per bank, 512 KB total  */
#define PAGE_SIZE _U(2048)         /* 2 KB per flash page            */

/* ── Sizes ───────────────────────────────────────────────────────────────── */

#define BL_SIZE (16 * PAGE_SIZE)          /* 32 KB                  */
#define STORAGE_PAGE_SIZE (4 * PAGE_SIZE) /* 8 KB  (4 pages)        */
#define FW_HDR_SIZE _U(128)               /* 128 B firmware header  */

#define SLOT_TOTAL_SIZE (BANK_SIZE - BL_SIZE - STORAGE_PAGE_SIZE) /* 216 KB */
#define FW_SIZE (SLOT_TOTAL_SIZE - FW_HDR_SIZE)

/* ── Addresses ──────────────────────────────────────────────────────────────
 *
 *  BANK 1  0x08000000 ┬─ Bootloader (32 KB)
 *                     ├─ FW header  (128 B)      0x08008000
 *                     ├─ Firmware   (~216 KB)    0x08008080
 *                     └─ Storage    (8 KB)       0x0803E000
 *
 *  BANK 2  0x08040000 ┬─ Bootloader twin (32 KB)
 *                     ├─ FW header  (128 B)      0x08048000
 *                     ├─ Firmware   (~216 KB)    0x08048080
 *                     └─ Storage    (8 KB)       0x0807E000
 *
 *  The STORAGE_PAGE1_ADDR region is used as the primary persistent storage
 *  (slave address, boot count, OTA trigger).  STORAGE_PAGE2_ADDR mirrors it
 *  as a write-backup to survive power loss during a write.
 */

/* BANK 1 */
#define BANK1_START_ADDR (FLASH_BASE_ADDR)
#define BL_1_START_ADDR (BANK1_START_ADDR)
#define FW_1_HDR_ADDR (BL_1_START_ADDR + BL_SIZE)
#define FW_1_ADDR (FW_1_HDR_ADDR + FW_HDR_SIZE)
#define STORAGE_PAGE1_ADDR (FLASH_BASE_ADDR + BANK_SIZE - STORAGE_PAGE_SIZE)
/* Second page inside the 8 KB storage area – used for saved OLED image */
#define IMAGE_PAGE1_ADDR (STORAGE_PAGE1_ADDR + PAGE_SIZE)

/* BANK 2 */
#define BANK2_START_ADDR (FLASH_BASE_ADDR + BANK_SIZE)
#define BL_2_START_ADDR (BANK2_START_ADDR)
#define FW_2_HDR_ADDR (BL_2_START_ADDR + BL_SIZE)
#define FW_2_ADDR (FW_2_HDR_ADDR + FW_HDR_SIZE)
#define STORAGE_PAGE2_ADDR (BANK2_START_ADDR + BANK_SIZE - STORAGE_PAGE_SIZE)
/* Mirror of the image page in Bank 2 */
#define IMAGE_PAGE2_ADDR (STORAGE_PAGE2_ADDR + PAGE_SIZE)

#ifdef __cplusplus
}
#endif

#endif /* __MEMORY_MAP_H */
