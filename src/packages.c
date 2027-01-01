// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#include <strings.h>
/* The installer uses its trusted bootstrap TCC with a private RAM filesystem.
 * No compiler input is written to disk or looked up on a mounted target. */
#include "packages.h"
#include "download.h"
#include "os_api.h"
#include "edos.h"
#include "user.h"
#include "ntp.h"
#include "clock.h"
#include "ip_stack.h"
#include "offline_hash.h"
#include <zlib.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

extern void *HeapTryAlloc(size_t);
extern void FsSerialPrintf(const char *, ...);
extern const OsClockApi NativeClock;

typedef struct { const char *repo, *revision, *digest, *paths; } Archive;
typedef struct { const char *path; int curses, freestanding; char *defines[5]; Archive parts[2]; unsigned binary; const char *outputs[PACKAGE_LIMIT]; } Package;
static const Package packages[] = {
#include "packages.inc"
};

static const Package *findPackage(const char *path) {
    for (unsigned i = 0; i < sizeof(packages)/sizeof(*packages); i++)
        if (!strcmp(path, packages[i].path)) return packages + i;
    return NULL;
}

int PackageKnown(const char *path) { return findPackage(path) != NULL; }

// The compiled catalog controls every destination, including companion files.
unsigned PackageOutputs(const char *path, const char *const **paths) {
    const Package *p = findPackage(path);
    if (!p) return 0;
    *paths = p->binary ? p->outputs : &p->path;
    return p->binary ? p->binary : 1;
}

int PackageBinaryFile(const char *path) {
    for (unsigned i = 0; i < sizeof(packages)/sizeof(*packages); ++i)
        for (unsigned j = 0; j < packages[i].binary; ++j)
            if (!strcmp(path, packages[i].outputs[j])) return 1;
    return 0;
}

enum { MAX_FILES = 320, GZIP_LIMIT = 4<<20, TAR_LIMIT = 8<<20, OUTPUT_LIMIT = 2<<20 };
typedef struct {
    char name[100];
    uint8_t *bytes;
    uint32_t size;
} Input;
typedef struct { Input *file; unsigned pos; } Handle;
typedef struct {
    uint8_t *gzip, *tar;
    unsigned tarLimit;
    size_t used;
    Input files[MAX_FILES], compiler, provider, header, library, output;
    unsigned count;
    Handle fd[OS_FD_LIMIT];
    char *args[MAX_FILES + 14];
} Workspace;
static Workspace *work;

static int media(Input *file, const char *path) {
    if (file->bytes) return 1;
    FILE *fp = fopen(path, "rb");
    if (!fp) return 0;
    long len = fseek(fp, 0, SEEK_END) ? -1 : ftell(fp);
    int ok = len > 0 && len <= GZIP_LIMIT && !fseek(fp, 0, SEEK_SET);
    if (ok) {
        file->bytes = malloc(len);
        ok = file->bytes && fread(file->bytes, 1, len, fp) == (size_t)len;
        file->size = len;
    }
    fclose(fp);
    return ok;
}

void PackageCleanup(void) {
    if (!work) return;
    free(work->compiler.bytes);
    free(work->provider.bytes);
    free(work->header.bytes);
    free(work->library.bytes);
    free(work->gzip);
    free(work->tar);
    free(work);
    work = NULL;
}

/* Read only regular files named by the lock. Never extract tar paths to disk. */
static int unpack(const Archive *a, size_t length) {
    uint8_t *tar = work->tar + work->used;
    z_stream z = {0};
    z.next_in = work->gzip;
    z.avail_in = length;
    z.next_out = tar;
    z.avail_out = work->tarLimit - work->used;
    if (inflateInit2(&z, 31) != Z_OK) return 0;
    int rc = inflate(&z, Z_FINISH);
    inflateEnd(&z);
    if (rc != Z_STREAM_END) return 0;
    work->used += z.total_out;
    uint8_t *end = tar + z.total_out;
    struct sha256 hash;
    sha256_init(&hash);
    for (const char *name = a->paths; *name;) {
        const char *space = strchr(name, ' ');
        if (!space || work->count >= MAX_FILES) goto bad_digest;
        size_t n = space - name;
        Input *file = &work->files[work->count++];
        file->bytes = NULL;
        for (uint8_t *p = tar; end - p >= 512 && *p;) {
            if (p[135] || !memchr(p, 0, 100)) goto bad_digest;
            unsigned long size = strtoul((char *)p + 124, NULL, 8);
            if (size > (size_t)(end - p - 512)) goto bad_digest;
            size_t padded = (size + 511) & ~(size_t)511;
            if (padded > (size_t)(end - p - 512)) goto bad_digest;
            char *rel = strchr((char *)p, '/');
            if (rel && (p[156] == '0' || !p[156]) && strlen(++rel) == n && !memcmp(name, rel, n)) {
                const char *base = strrchr(rel, '/');
                strcpy(file->name, base ? base + 1 : rel);
                file->bytes = p + 512;
                file->size = size;
                sha256_update(&hash, (uint8_t *)rel, n+1);
                sha256_update(&hash, (uint8_t *)&file->size, 4);
                sha256_update(&hash, file->bytes, file->size);
                break;
            }
            p += 512 + padded;
        }
        if (!file->bytes) goto bad_digest;
        name = space + 1;
    }
    uint8_t digest[32];
    sha256_sum(&hash,digest);
    const char *hex = "0123456789abcdef";
    for (int i = 0; i < 32; i++)
        if (a->digest[2*i] != hex[digest[i] >> 4] || a->digest[2*i+1] != hex[digest[i] & 15])
            return 0;
    return 1;
bad_digest:
    return 0;
}

static int fail(int code) { errno = code; return -1; }
static int lastError(void) { return errno; }
static Input *lookup(const char *name) {
    while (!strncmp(name, "./", 2)) name += 2;
    if (!strcmp(name, "out.exe")) return &work->output;
    if (!strcmp(name, "curses.h") && work->header.bytes) return &work->header;
    if (!strcmp(name, "ncurses.a") && work->library.bytes) return &work->library;
    for (unsigned i = 0; i < work->count; i++)
        if (!strcmp(name, work->files[i].name)) return &work->files[i];
    return NULL;
}

static int ramOpen(const char *name, int flags, ...) {
    Input *file = lookup(name);
    if (!file) return fail(ENOENT);
    if ((flags & O_ACCMODE) != O_RDONLY && file != &work->output) return fail(EROFS);
    for (int i = 3; i < OS_FD_LIMIT; i++) {
        if (work->fd[i].file) continue;
        work->fd[i] = (Handle){file, 0};
        return i;
    }
    return fail(EMFILE);
}
static Handle *handle(int fd) {
    return fd >= 3 && fd < OS_FD_LIMIT && work->fd[fd].file ? &work->fd[fd] : NULL;
}
static int ramClose(int fd) {
    Handle *h = handle(fd);
    if (!h) return fail(EBADF);
    h->file = NULL;
    return 0;
}
static _READ_WRITE_RETURN_TYPE ramRead(int fd, void *buf, size_t n) {
    Handle *h = handle(fd);
    if (!h) return fail(EBADF);
    if (n > h->file->size - h->pos) n = h->file->size - h->pos;
    memcpy(buf, h->file->bytes + h->pos, n);
    h->pos += n;
    return n;
}
static _READ_WRITE_RETURN_TYPE ramWrite(int fd, const void *buf, size_t n) {
    Handle *h = handle(fd);
    if (!h || h->file != &work->output) return fail(EBADF);
    if (n > OUTPUT_LIMIT - h->pos) return fail(ENOSPC);
    memcpy(h->file->bytes + h->pos, buf, n);
    h->pos += n;
    if (h->pos > h->file->size) h->file->size = h->pos;
    return n;
}
static off_t ramSeek(int fd, off_t delta, int how) {
    Handle *h = handle(fd);
    if (!h) return fail(EBADF);
    int64_t pos = how == SEEK_SET ? 0 : how == SEEK_CUR ? h->pos : h->file->size;
    if (delta < -pos || delta > h->file->size - pos) return fail(EINVAL);
    return h->pos = pos + delta;
}
static int info(Input *f, struct stat *st) {
    if (!f) return fail(ENOENT);
    *st = (struct stat){.st_mode = S_IFREG | 0644, .st_size = f->size};
    return 0;
}
static int ramStat(const char *name, struct stat *st) { return info(lookup(name), st); }
static int ramFstat(int fd, struct stat *st) {
    Handle *h = handle(fd);
    return h ? info(h->file, st) : fail(EBADF);
}
static int syncFile(int fd) { return handle(fd) ? 0 : fail(EBADF); }
static int noDir(const char *path, mode_t mode) { return fail(EROFS); }
static int noKey(KbdEvent *event) { return 0; }
static char noChar(void) { return 0; }
static void logText(const char *s) { FsSerialPrintf("%s", s); }
static const OsFileApi ram = {ramOpen,ramRead,ramWrite,ramSeek,ramClose,ramFstat,ramStat,syncFile,noDir};
static OsApi compilerApi = {
    .Magic = OS_API_MAGIC, .Malloc = malloc, .Free = free, .Files = &ram,
    .LastError = lastError, .Clock = &NativeClock, .PollKey = noKey,
    .GetChar = noChar, .Print = logText
};

static const char providerPath[]="C:/bin/OPENSSL.EXE";
int SetupTlsFilter(const char *host) {
    return RunTlsFilter(host,providerPath,work->provider.bytes,work->provider.size);
}

static int compile(const Package *package, uint8_t **bytes, uint32_t *size) {
    char **args = work->args;
    int argc = 0;
    args[argc++] = "TCC.EXE";
    if (package->freestanding) args[argc++] = "-nostdlib";
    args[argc++] = "-I.";
    args[argc++] = "--stack";
    args[argc++] = "1048576";
    for (unsigned i = 0; package->defines[i]; ++i)
        args[argc++] = package->defines[i];
    for (unsigned i = 0; i < work->count; i++) {
        char *name = work->files[i].name;
        const char *ext = strrchr(name, '.');
        if (ext && !strcmp(ext, ".c")) args[argc++] = name;
    }
    if (package->curses) args[argc++] = "ncurses.a";
    args[argc++] = "-o";
    args[argc++] = "out.exe";
    args[argc] = NULL;
    memset(work->fd, 0, sizeof(work->fd));
    work->output.size = 0;
    work->output.bytes = malloc(OUTPUT_LIMIT);
    if (!work->output.bytes) return 0;
    int rc = ExecEdosProgram(work->compiler.bytes, work->compiler.size, args, &compilerApi, NULL);
    EdosExecHeader *h = (EdosExecHeader *)work->output.bytes;
    if (rc || work->output.size < sizeof(*h) || h->magic != EDOS_MAGIC ||
        h->version != EDOS_VERSION || h->reloc_offset > work->output.size ||
        h->reloc_offset + (uint64_t)h->reloc_count * 8 != work->output.size) {
        free(work->output.bytes);
        return 0;
    }
    *bytes = work->output.bytes;
    *size = work->output.size;
    return 1;
}

// unpack() checked the ordered names, lengths and contents against SHA-256.
// Validate the entire package before handing any files to the disk writer.
static int binaryFiles(const Package *package, PackageFile *out) {
    if (work->count != package->binary || work->count > PACKAGE_LIMIT) return 0;
    for (unsigned i = 0; i < work->count; ++i) {
        Input *f = &work->files[i];
        // Non-executable members have fixed catalog destinations and have
        // already passed the same ordered SHA-256 lock as the executables.
        const char *dest = package->outputs[i];
        if (!strncmp(dest, "/usr/lib/rustlib/", 17) || !strncmp(dest, "/usr/share/", 11)) {
            if (!f->size) return 0;
            continue;
        }
        if (!strcmp(dest, "/usr/lib64/libedoscrt.a")) {
            if (f->size < 8 || memcmp(f->bytes, "!<arch>\n", 8)) return 0;
            continue;
        }
        EdosExecHeader *h = (EdosExecHeader *)f->bytes;
        if (f->size < sizeof(*h) || h->magic != EDOS_MAGIC || h->version != EDOS_VERSION ||
            h->mem_size > EDOS_MAX_IMAGE || h->file_size > h->mem_size ||
            h->entry_offset >= h->file_size || h->reloc_offset != sizeof(*h)+h->file_size ||
            h->reloc_offset + (uint64_t)h->reloc_count*8 != f->size) return 0;
    }
    // Transfer the unpack buffer only for a large first member (CC1).
    // Keeping it for the small startup library would pin 12 MiB until reboot.
    int transfer = work->files[0].size > work->tarLimit / 2;
    for (unsigned i = 0; i < work->count; ++i) {
        Input *f = &work->files[i];
        strcpy(out[i].path, package->outputs[i]);
        out[i].size = f->size;
        if (!i && transfer) continue;
        out[i].bytes = HeapTryAlloc(f->size);
        if (!out[i].bytes) {
            for (unsigned j = transfer; j < i; ++j) free(out[j].bytes);
            return 0;
        }
        memcpy(out[i].bytes, f->bytes, f->size);
    }
    if (transfer) {
        memmove(work->tar, work->files[0].bytes, out[0].size);
        out[0].bytes = work->tar;
        work->tar = NULL;
    }
    return work->count;
}

// EDT1 is a single catalog-locked archive member. Verify the complete
// stream in RAM before exposing any output to the installation paths.
static int treeFiles(const char *entry, PackageFile *out, unsigned capacity) {
    Input *input = work->files;
    int gcc = !strcmp(entry,"/bin/GCC.EXE");
    if (gcc) {
        // unpack() verified both fragments against the same ordered SHA-256.
        if (work->count!=2 || input[0].size!=(64u<<20) || !input[1].size ||
            input[1].size>=(64u<<20) || input[0].bytes+input[0].size>input[1].bytes)
            return 0;
        memmove(input[0].bytes+input[0].size,input[1].bytes,input[1].size);
        input[0].size+=input[1].size;
    } else if (work->count!=1) return 0;
    if (input->size < 8 || memcmp(input->bytes,"EDT1",4)) return 0;
    const uint8_t *p = input->bytes + 8, *end = input->bytes + input->size;
    uint32_t count;
    memcpy(&count, p-4, 4);
    if (!count || count > TREE_LIMIT || count > capacity) return 0;
    unsigned i = 0;
    for (; i < count; ++i) {
        const uint8_t *nul = memchr(p,0,end-p);
        if (!nul || nul-p > 253 || end-nul < 5) goto fail;
        const char *path = (const char *)p;
        if (gcc) {
            static const char *const tools[] = {
                "GCC.EXE","CC.EXE","G++.EXE","C++.EXE","CPP.EXE","CC1.EXE","CC1PLUS.EXE",
                "AS.EXE","LD.EXE","AR.EXE","RANLIB.EXE","NM.EXE","SIZE.EXE","STRINGS.EXE",
                "OBJCOPY.EXE","OBJDUMP.EXE","STRIP.EXE"
            };
            int allowed = !strncmp(path,"/usr/include/c++/",17) ||
                          !strncmp(path,"/usr/include/gcc/",17) ||
                          !strncmp(path,"/usr/share/licenses/gcc/",24) ||
                          !strcmp(path,"/usr/lib64/libgcc.a") ||
                          !strcmp(path,"/usr/lib64/libstdc++.a") ||
                          !strcmp(path,"/usr/lib64/libedoscrt.a");
            if (!strncmp(path,"/bin/",5))
                for (unsigned j=0;j<sizeof tools/sizeof *tools;j++)
                    if (!strcmp(path+5,tools[j])) allowed=1;
            if (!allowed) goto fail;
        } else if (strncmp(path,"/usr/bin/",9) && strncmp(path,"/usr/share/",11) &&
            strncmp(path,"/usr/lib/perl5/",15) && strcmp(path,"/usr/local/share/config.site")) goto fail;
        unsigned len = 0;
        for (const char *c = path+1;; c++) {
            if (!*c || *c == '/') {
                if (!len || len > 55 || c[-1]=='.' || c[-1]==' ') goto fail;
                if (!*c) break;
                len = 0;
            } else if (*c < 32 || *c > 126 || strchr("\\:*?\"|<>", *c)) goto fail;
            else ++len;
        }
        if ((i+1 == count) != (!strcmp(path,entry))) goto fail;
        for (unsigned j=0; j<i; ++j) if (!strcasecmp(path,out[j].path)) goto fail;
        uint32_t size;
        memcpy(&size,nul+1,4);
        p = nul+5;
        if (!size || size > (size_t)(end-p)) goto fail;
        if (gcc && !strncmp(path,"/bin/",5)) {
            EdosExecHeader h;
            if (size < sizeof h) goto fail;
            memcpy(&h,p,sizeof h);
            if (h.magic!=EDOS_MAGIC || h.version!=EDOS_VERSION || h.mem_size>EDOS_MAX_IMAGE ||
                h.file_size>h.mem_size || h.entry_offset>=h.file_size ||
                h.reloc_offset!=sizeof h+h.file_size || h.reloc_offset+(uint64_t)h.reloc_count*8!=size)
                goto fail;
        }
        if (gcc && !strncmp(path,"/usr/lib64/",11) &&
            (size<8 || memcmp(p,"!<arch>\n",8))) goto fail;
        strcpy(out[i].path,path);
        out[i].tree = 1;
        out[i].size = size;
        out[i].bytes = HeapTryAlloc(size);
        if (!out[i].bytes) goto fail;
        memcpy(out[i].bytes,p,size);
        p += size;
    }
    if (p == end) return count;
fail:
    while (i) free(out[--i].bytes);
    return 0;
}

// MPV is the same SHA-256 locked ustar package consumed by epkg.  The GitHub
// source archive contains only this package file; no binary lives on the ISO.
static int mpvFiles(const Package *package, PackageFile *out, unsigned capacity) {
    if (work->count != 1 || capacity < package->binary) return 0;
    const char *receiptPath="/var/lib/epkg/installed/mpv.list";
    unsigned receiptIndex=0;
    while (receiptIndex<package->binary && strcmp(package->outputs[receiptIndex],receiptPath))
        receiptIndex++;
    if (receiptIndex==package->binary || package->binary>=32) return 0;
    const uint8_t *p = work->files[0].bytes;
    const uint8_t *end = p + work->files[0].size;
    unsigned seen = 0;
    while (end - p >= 1024 && p[0]) {
        if (memcmp(p + 257, "ustar", 5) || (p[156] != '0' && p[156] != 0) || p[345]) goto fail;
        char name[101];
        memcpy(name,p,100); name[100]=0;
        size_t nameLen=strnlen(name,100);
        if (!nameLen || nameLen==100) goto fail;
        unsigned index=0;
        for (; index<package->binary; ++index)
            if (strlen(package->outputs[index]+1)==nameLen &&
                !memcmp(package->outputs[index]+1,name,nameLen)) break;
        if (index==package->binary || index==receiptIndex || (seen & (1u<<index))) goto fail;
        uint64_t size=0;
        for (unsigned j=124;j<136 && p[j] && p[j]!=' ';++j) {
            if (p[j]<'0' || p[j]>'7' || size>(UINT32_MAX>>3)) goto fail;
            size=(size<<3)+(p[j]-'0');
        }
        uint64_t padded=(size+511)&~511ull;
        if (!size || padded>(uint64_t)(end-p-512)) goto fail;
        const uint8_t *bytes=p+512;
        if (!strcmp(package->outputs[index],"/usr/bin/MPV.EXE")) {
            if (size<64 || memcmp(bytes,"\x7f" "ELF",4) || bytes[4]!=2 || bytes[5]!=1 ||
                bytes[18]!=62 || bytes[19]!=0) goto fail;
        }
        PackageFile *file=&out[index];
        strcpy(file->path,package->outputs[index]);
        file->size=size;
        file->tree=1;
        file->bytes=HeapTryAlloc(size);
        if (!file->bytes) goto fail;
        memcpy(file->bytes,bytes,size);
        seen|=1u<<index;
        p+=512+padded;
    }
    if (end-p<1024 || p[0] ||
        seen != (((1u<<package->binary)-1) & ~(1u<<receiptIndex))) goto fail;
    // Seed epkg's ownership record so an MPV installed by Setup can later be
    // upgraded or removed with epkg without redownloading it first.
    char receipt[2048];
    size_t used=0;
    int n=snprintf(receipt,sizeof receipt,"0.42.0\n");
    if (n<0 || (size_t)n>=sizeof receipt) goto fail;
    used=n;
    static const char digits[]="0123456789abcdef";
    for (unsigned i=0;i<package->binary;i++) {
        if (i==receiptIndex) continue;
        struct sha256 hash;
        uint8_t digest[32];
        char hex[65];
        sha256_init(&hash);
        sha256_update(&hash,out[i].bytes,out[i].size);
        sha256_sum(&hash,digest);
        for (unsigned j=0;j<32;j++) {
            hex[j*2]=digits[digest[j]>>4];
            hex[j*2+1]=digits[digest[j]&15];
        }
        hex[64]=0;
        n=snprintf(receipt+used,sizeof receipt-used,"%s %s\n",out[i].path,hex);
        if (n<0 || (size_t)n>=sizeof receipt-used) goto fail;
        used+=n;
    }
    PackageFile *record=&out[receiptIndex];
    strcpy(record->path,receiptPath);
    record->size=used;
    record->tree=1;
    record->bytes=HeapTryAlloc(used);
    if (!record->bytes) goto fail;
    memcpy(record->bytes,receipt,used);
    return package->binary;
fail:
    for (unsigned i=0;i<package->binary;i++) { free(out[i].bytes); out[i].bytes=NULL; }
    return 0;
}

int PackageBuild(const char *path, PackageFile *out, unsigned capacity, void (*progress)(const char *)) {
    const Package *package = findPackage(path);
    if (!package) return 0;
    if (!work) {
        progress("Acquiring DHCP lease and setting UTC for HTTPS...");
        uint64_t sample;
        if (!ClockHasTimeSample()) {
            if (!NtpQueryHost(0, "pool.ntp.org", &sample)) {
                ClockSetRealtime(sample);
            } else {
                uint64_t rtc=ClockReference();
                if (rtc<1609459200ull || rtc>=4102444800ull || IpDhcp(0))
                    return 0;
            }
        } else if (IpDhcp(0)) return 0;
        work = HeapTryAlloc(sizeof(*work));
        if (!work) return 0;
        memset(work,0,sizeof(*work));
        if (!media(&work->provider,providerPath) || !media(&work->compiler, "C:/bin/TCC.EXE")) return 0;
    }
    if (package->curses && (!media(&work->header,"C:/usr/include/curses.h") ||
                             !media(&work->library,"C:/usr/lib64/libncurses.a"))) return 0;
    work->count = work->used = 0;
    int gcc = !strcmp(path, "/bin/GCC.EXE");
    int rust = !strcmp(path, "/usr/bin/rustc.exe");
    int cargo = !strcmp(path, "/usr/bin/cargo.exe");
    int mpv = !strcmp(path, "/usr/bin/MPV.EXE");
    int tree = !strcmp(path,"/usr/bin/perl.exe") || !strcmp(path,"/usr/bin/autoreconf");
    if (capacity < (package->binary ? package->binary : 1)) return 0;
    unsigned limit = mpv ? 80u<<20 : tree ? 16u<<20 : rust ? 96u<<20 : gcc ? 48u<<20 : cargo ? 12u<<20 : package->binary ? 8u<<20 : GZIP_LIMIT;
    work->tarLimit = mpv ? 104u<<20 : tree ? 32u<<20 : rust ? 208u<<20 : cargo ? 24u<<20 : gcc ? 132u<<20 : package->binary ? 12u<<20 : TAR_LIMIT;
    free(work->tar);
    free(work->gzip);
    work->tar = NULL;
    work->gzip = HeapTryAlloc(limit);
    if (!work->gzip) return 0;
    char message[96];
    for (unsigned i = 0; i < 2 && package->parts[i].repo; i++) {
        const Archive *a = &package->parts[i];
        snprintf(message, sizeof(message), "Downloading %s from GitHub for %s...", a->repo, path);
        progress(message);
        size_t length;
        if (!GithubArchive(a->repo, a->revision, work->gzip, limit, &length)) return 0;
        if (!work->tar) work->tar = HeapTryAlloc(work->tarLimit);
        if (!work->tar) { progress("Insufficient memory for the unpacked package."); return 0; }
        progress("Checking files against the installer SHA-256 lock...");
        if (!unpack(a, length)) return 0;
    }
    if (package->binary) {
        free(work->gzip);
        work->gzip = NULL;
        int count = mpv ? mpvFiles(package,out,capacity) :
                    (tree || gcc) ? treeFiles(path, out, capacity) : binaryFiles(package, out);
        free(work->tar);
        work->tar = NULL;
        return count;
    }
    strcpy(out->path,path);
    snprintf(message, sizeof(message), "Compiling %s in RAM with TinyCC...", path);
    progress(message);
    return compile(package, &out->bytes, &out->size);
}
