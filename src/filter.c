// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
// The isolated TLS child uses only the exchange streams, even on images
// with no installer or in-memory package compiler.
#include "download.h"
#include "os_api.h"
#include "edos.h"
#include "user.h"
#include <errno.h>
#include <stdlib.h>
#include <sys/stat.h>

extern void FsSerialPrintf(const char *, ...);
extern const OsClockApi NativeClock;
static int fail(int code) { errno=code; return -1; }
static int lastError(void) { return errno; }
static int syncFile(int fd) { return fail(EBADF); }
static int noDir(const char *path,mode_t mode) { return fail(EROFS); }
static int noKey(KbdEvent *event) { return 0; }
static char noChar(void) { return 0; }
static void logText(const char *s) { FsSerialPrintf("%s",s); }
static int streamClose(int fd) { return 0; }
static off_t streamSeek(int fd,off_t delta,int how) { return fail(ESPIPE); }
static int streamStat(int fd,struct stat *out) { return fail(EBADF); }
static int streamPath(const char *name,struct stat *out) { return fail(ENOENT); }
static const OsFileApi streams = {
    TlsOpen,TlsRead,TlsWrite,streamSeek,streamClose,streamStat,streamPath,syncFile,noDir
};
int RunTlsFilter(const char *host,const char *path,const uint8_t *image,size_t size) {
    OsApi api={
        .Magic=OS_API_MAGIC, .Malloc=malloc, .Free=free, .Files=&streams,
        .LastError=lastError, .Clock=&NativeClock, .PollKey=noKey,
        .GetChar=noChar, .Print=logText
    };
    char *args[]={(char *)path,(char *)host,NULL};
    FsSerialPrintf("TLS service %s\n",path);
    return ExecEdosProgram(image,size,args,&api,path);
}
