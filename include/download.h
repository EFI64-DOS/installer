// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#pragma once
#include <stddef.h>
#include <stdint.h>
int GithubArchive(const char *repo, const char *revision, uint8_t *data, size_t limit, size_t *length);
#include <sys/types.h>
#include "user_fd.h"
int TlsSocketPair(UserFd *);
int TlsOpen(const char *,int,...);
_READ_WRITE_RETURN_TYPE TlsRead(int,void *,size_t);
_READ_WRITE_RETURN_TYPE TlsWrite(int,const void *,size_t);
int TlsBusy(void);
int TlsClient(const char *,uint16_t,const void *,size_t,void *,size_t);
int RunTlsFilter(const char *host,const char *path,const uint8_t *image,size_t size);
int SetupTlsFilter(const char *host);
int ReleaseGet(const char *,const char *,uint8_t *,size_t,int (*)(const uint8_t *,size_t),int);
