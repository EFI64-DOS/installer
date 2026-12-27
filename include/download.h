// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <stddef.h>
#include <stdint.h>
int GithubArchive(const char *repo, const char *revision, uint8_t *data, size_t limit, size_t *length);
