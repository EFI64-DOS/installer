// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#include "efs.h"
#include <mbedtls/sha256.h>

// These installer releases predate the on-disk version marker.
// These are exact KERNEL.EXE fingerprints, used only for display.
const char *SetupLegacyVersion(Efs *fs) {
    static const struct {
        uint32_t size;
        const char *digest, *label;
    } kernels[] = {
        {1450496, "1246eb70fb129dce742b634785519d69af8002284489fbd5695259975a78b4c1", "installer-5964073"},
        {1448448, "0c6ed4d90e2ff87234a0d43fde49bb8320793ce53deab5f28ed0622562c196df", "installer-b2851d5"},
        {2044416, "9556ff94341f8bb498ec034ae206168aacc4418a74b5de97045af41316aaaf61", "installer-preview-c5699a7"}
    };
    static const char unknown[] = "legacy (unversioned)";
    EfsInode inode;
    if (efs_lstat(fs, "/KERNEL.EXE", &inode)) return unknown;
    unsigned i = 0;
    while (i < sizeof kernels / sizeof *kernels && kernels[i].size != inode.size_bytes) ++i;
    if (i == sizeof kernels / sizeof *kernels) return unknown;
    mbedtls_sha256_context hash;
    uint8_t block[8192], digest[32];
    mbedtls_sha256_init(&hash);
    int ok = !mbedtls_sha256_starts(&hash, 0);
    for (unsigned pos = 0; ok && pos < inode.size_bytes;) {
        size_t n;
        ok = !efs_read(fs, "/KERNEL.EXE", pos, block, sizeof block, &n) && n &&
             !mbedtls_sha256_update(&hash, block, n);
        if (ok) pos += n;
    }
    ok = ok && !mbedtls_sha256_finish(&hash, digest);
    mbedtls_sha256_free(&hash);
    if (!ok) return unknown;
    const char *hex = "0123456789abcdef";
    for (unsigned j = 0; j < sizeof digest; ++j)
        if (kernels[i].digest[j*2] != hex[digest[j] >> 4] ||
            kernels[i].digest[j*2+1] != hex[digest[j] & 15]) return unknown;
    return kernels[i].label;
}
