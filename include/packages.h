// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#pragma once
#include <stdint.h>
int PackageKnown(const char *path);
int PackageBuild(const char *path, uint8_t **bytes, uint32_t *size, void (*progress)(const char *));
void PackageCleanup(void);
void PackageProvider(int openssl);
