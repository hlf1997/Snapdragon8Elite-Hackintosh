/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Runtime unpinned ESP loader for EFI/UniXNU/firmware/PianoPower/mipps-keys.bin.
 * Used when PianoPower is built without a compile-time private key pin (public releases,
 * PIANO_POWER_MIPPS_FILE == 0): reads the user's locally extracted key file read-only from
 * the device's own ESP FAT32 volume, bounds-checks its size, validates its PMIPKEY1 magic
 * and built-in SHA-256 trailer via piano_mipps_keys_parse(), and wipes the temporary buffer. */
#ifndef PIANO_CHARGE_MIPPS_ESP_H
#define PIANO_CHARGE_MIPPS_ESP_H
#include <stddef.h>
#include <stdint.h>
#include "ChargeMipps.h"
#include "FatVolume.h"

#ifdef __cplusplus
extern "C" {
#endif

#define PIANO_MIPPS_ESP_PATH "EFI/UniXNU/firmware/" PIANO_MIPPS_KEY_FILE

static inline void piano_mipps_wipe_bytes(void *ptr, size_t bytes)
{
    volatile uint8_t *p = (volatile uint8_t *)ptr;
    for (size_t i = 0; i < bytes; ++i) p[i] = 0;
}

/* Loads and validates PIANO_MIPPS_ESP_PATH from an already-mounted read-only FatVolume.
 * Returns PIANO_MIPPS_OK on success (out->count >= 1), PIANO_MIPPS_E_NOKEY if the file
 * is absent on the ESP, PIANO_MIPPS_E_FORMAT if the file is a directory, oversized,
 * malformed, or fails its SHA-256 check, or PIANO_MIPPS_E_IO on a FAT read error. */
static inline int piano_mipps_load_from_fat(FatVolume *volume, PianoMippsKeys *out, int *fat_err)
{
    if (fat_err) *fat_err = FatOk;
    if (!volume || !out) return PIANO_MIPPS_E_FORMAT;
    piano_mipps_keys_wipe(out);

    FatFile file;
    const int open_rc = fat_open(volume, PIANO_MIPPS_ESP_PATH, &file);
    if (fat_err) *fat_err = open_rc;
    if (open_rc == FatNotFound || open_rc == FatNotDirectory) return PIANO_MIPPS_E_NOKEY;
    if (open_rc != FatOk) return PIANO_MIPPS_E_IO;
    if (file.directory || file.size == 0 || file.size > PIANO_MIPPS_KEY_FILE_MAX_BYTES)
        return PIANO_MIPPS_E_FORMAT;

    uint8_t buf[PIANO_MIPPS_KEY_FILE_MAX_BYTES];
    const int read_rc = fat_read(volume, &file, 0, buf, file.size);
    if (fat_err) *fat_err = read_rc;
    int parsed = PIANO_MIPPS_E_IO;
    if (read_rc == FatOk) {
        parsed = piano_mipps_keys_parse(buf, file.size, out);
    }
    piano_mipps_wipe_bytes(buf, sizeof buf);
    return parsed;
}

#ifdef __cplusplus
}
#endif
#endif
