/* Host-build stub of ff.h (FatFs, package 1.4 Part A): the file surface the
 * adapter uses, with the pinned constants. NO f_mkfs exists here at all —
 * the host mirror of the driver has no format entry point either. */
#ifndef VDOG_HOST_STUB_FF_H
#define VDOG_HOST_STUB_FF_H
#ifndef ESP_PLATFORM
#include <stdint.h>
#include <stddef.h>

typedef unsigned int UINT;
typedef uint8_t BYTE;
typedef uint32_t FSIZE_t; /* pinned build: FF_FS_EXFAT 0 -> DWORD (32-bit) */
typedef uint32_t DWORD;

/* Enum order/values mirror the pinned ff.h exactly (numeric FRESULT
 * scripts must mean the same thing on host and target). */
typedef enum {
    FR_OK = 0, FR_DISK_ERR, FR_INT_ERR, FR_NOT_READY, FR_NO_FILE, FR_NO_PATH,
    FR_INVALID_NAME, FR_DENIED, FR_EXIST, FR_INVALID_OBJECT,
    FR_WRITE_PROTECTED, FR_INVALID_DRIVE, FR_NOT_ENABLED, FR_NO_FILESYSTEM
} FRESULT;

#define FA_READ           0x01
#define FA_WRITE          0x02
#define FA_OPEN_EXISTING  0x00
#define FA_CREATE_NEW     0x04
#define FA_CREATE_ALWAYS  0x08
#define FA_OPEN_ALWAYS    0x10
#define FA_OPEN_APPEND    0x30

#define FS_FAT12 1
#define FS_FAT16 2
#define FS_FAT32 3
#define FS_EXFAT 4

typedef struct {
    int slot;      /* emulated file slot (host model)                       */
    UINT pos;      /* emulated read/write pointer                           */
} FIL;

typedef struct {
    int fs_type;   /* FS_FAT32 & friends                                    */
    uint32_t volbase; /* ff.c find_volume's chosen volume-start LBA: THE
                       * identity the adapter must confirm (review 1.4
                       * R2-4). The pinned ff.h exposes FATFS fully; so
                       * does this model.                                    */
} FATFS;

/* Stage 1.6 host mirror (this plan D2): the enumeration/stat surface the
 * adapter adds. Enum semantics mirror the pinned ff.c exactly — in
 * particular f_opendir answers FR_NO_PATH for BOTH a missing path AND a
 * regular file (ff.c:4791-4811), and f_readdir never yields "." / "..". */
#define AM_DIR  0x10
#define _MAX_LFN 255

typedef struct {
    int dir_slot;    /* emulated dir slot (-1 once closed)                  */
    unsigned idx;    /* next child index to yield                           */
    char path[160];  /* stripped dir path captured at open                  */
} FF_DIR;

typedef struct {
    FSIZE_t fsize;
    BYTE fattrib;     /* AM_DIR for directories, 0 for files                 */
    char fname[_MAX_LFN + 1];
} FILINFO;

FRESULT f_open(FIL *fp, const char *path, BYTE mode);
FRESULT f_read(FIL *fp, void *buff, UINT btr, UINT *br);
FRESULT f_write(FIL *fp, const void *buff, UINT btw, UINT *bw);
FRESULT f_lseek(FIL *fp, FSIZE_t ofs);
FSIZE_t f_size(const FIL *fp);
FSIZE_t f_tell(const FIL *fp);
FRESULT f_sync(FIL *fp);
FRESULT f_truncate(FIL *fp);
FRESULT f_close(FIL *fp);
FRESULT f_unlink(const char *path);
FRESULT f_mkdir(const char *path);   /* stage 1.5 (1.4 cases never call it) */
FRESULT f_rename(const char *path_old, const char *path_new);
FRESULT f_opendir(FF_DIR *dp, const char *path);   /* stage 1.6 (this plan D2) */
FRESULT f_readdir(FF_DIR *dp, FILINFO *fp);
FRESULT f_closedir(FF_DIR *dp);
FRESULT f_stat(const char *path, FILINFO *fp);
FRESULT f_mount(FATFS *fs, const char *path, BYTE opt); /* rollback: NULL force-unmount */
FRESULT f_getfree(const char *path, DWORD *nclst, FATFS **fat);
#endif
#endif
