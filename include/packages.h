// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#pragma once
#include <stdint.h>
enum { PACKAGE_LIMIT = 12 };
unsigned PackageOutputs(const char *path, const char *const **paths);
int PackageBinaryFile(const char *path);
int PackageKnown(const char *path);
typedef struct {
    char path[256];
    uint8_t *bytes;
    uint32_t size;
} PackageFile;
int PackageBuild(const char *path, PackageFile *out, void (*progress)(const char *));
void PackageCleanup(void);
void PackageProvider(int openssl);
