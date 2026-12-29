// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#include "config.h"
#include "disk_controller.h"
#include "heap.h"
#include "linux_setup.h"
#include "resize2fs.h"

extern void FsSerialPrintf(const char *, ...);

// Keep write ordering and flush barriers, including the resizer's temporary
// EXT2_ERROR_FS marker. Reads see the latest version of each staged sector.
typedef struct Change {
    struct Change *next, *older;
    unsigned lba, grow;
    unsigned char data[512];
} Change;
static Change *first, *last, *indexBySector[4096];
static unsigned changes, disk, base, limit;
static int failed, growing;
static struct struct_io_manager manager;

void LinuxDiscard(void) {
    while (first) {
        Change *c = first;
        first = c->next;
        free(c);
    }
    memset(indexBySector, 0, sizeof indexBySector);
    last = NULL;
    changes = failed = 0;
}

int LinuxCommit(unsigned target, int grow) {
    if (failed || (first && target != disk))
        return 0;
    unsigned char check[512];
    for (Change *c = first; c; c = c->next) {
        if (c->grow != grow)
            continue;
        if (!c->lba) {
            if (!DiskFlush(disk))
                return 0;
        } else if (!DiskWriteSectors(disk, c->lba, 1, c->data) ||
                   !DiskReadSectors(disk, c->lba, 1, check) || memcmp(check, c->data, 512))
            return 0;
    }
    return !first || DiskFlush(disk);
}

static int stage(unsigned lba, const void *data) {
    Change *c = changes < 65536 ? HeapTryAlloc(sizeof *c) : NULL;
    if (!c)
        return failed = 1;
    ++changes;
    c->next = NULL;
    c->lba = lba;
    c->grow = growing;
    if (last)
        last->next = c;
    else
        first = c;
    last = c;
    if (lba) {
        memcpy(c->data, data, 512);
        c->older = indexBySector[lba % 4096];
        indexBySector[lba % 4096] = c;
    }
    return 0;
}

static errcode_t transfer(io_channel ch, unsigned long long block, int n, void *buf, int write) {
    uint64_t bytes = n < 0 ? -(int64_t)n : (uint64_t)n * ch->block_size;
    unsigned step = ch->block_size / 512;
    if (failed || !step || block >= limit / step || bytes % 512 || bytes / 512 > limit - block * step ||
        (write && !ch->flags)) {
        failed = 1;
        return EIO;
    }
    unsigned lba = base + block * step;
    for (unsigned char *p = buf; bytes; p += 512, bytes -= 512, ++lba) {
        if (write) {
            if (stage(lba, p))
                return ENOMEM;
        } else {
            Change *c = indexBySector[lba % 4096];
            while (c && c->lba != lba)
                c = c->older;
            if (c)
                memcpy(p, c->data, 512);
            else if (!DiskReadSectors(disk, lba, 1, p)) {
                failed = 1;
                return EIO;
            }
        }
    }
    return 0;
}

static errcode_t openDisk(const char *name, int flags, io_channel *out) {
    io_channel c = HeapTryAlloc(sizeof *c);
    if (!c)
        return ENOMEM;
    *c = (struct struct_io_channel){.magic = EXT2_ET_MAGIC_IO_CHANNEL,
                                    .manager = &manager,
                                    .name = (char *)name,
                                    .block_size = 1024,
                                    .refcount = 1,
                                    .flags = flags & IO_FLAG_RW};
    *out = c;
    return 0;
}
static errcode_t closeDisk(io_channel c) {
    if (!--c->refcount)
        free(c);
    return 0;
}
static errcode_t flush(io_channel c) { return c->flags && stage(0, NULL) ? ENOMEM : 0; }
static errcode_t setSize(io_channel c, int size) {
    if (size < 512 || size % 512)
        return EINVAL;
    c->block_size = size;
    return 0;
}
static errcode_t read64(io_channel c, unsigned long long b, int n, void *p) {
    return transfer(c, b, n, p, 0);
}
static errcode_t write64(io_channel c, unsigned long long b, int n, const void *p) {
    return transfer(c, b, n, (void *)p, 1);
}
static errcode_t read32(io_channel c, unsigned long b, int n, void *p) { return read64(c, b, n, p); }
static errcode_t write32(io_channel c, unsigned long b, int n, const void *p) {
    return write64(c, b, n, p);
}
static struct struct_io_manager manager = {.magic = EXT2_ET_MAGIC_IO_MANAGER,
                                           .name = "Setup",
                                           .open = openDisk,
                                           .close = closeDisk,
                                           .set_blksize = setSize,
                                           .read_blk = read32,
                                           .write_blk = write32,
                                           .flush = flush,
                                           .read_blk64 = read64,
                                           .write_blk64 = write64};

static ext2_filsys openFs(int rw) {
    ext2_filsys fs = NULL;
    if (ext2fs_open("Setup", EXT2_FLAG_64BITS | EXT2_FLAG_SKIP_MMP | rw, 0, 0, &manager, &fs))
        return NULL;
    fs->mmp_fd = -1; // The offline channel never owns a Unix descriptor.
    struct ext2_super_block *s = fs->super;
    for (dgrp_t g = 0; g < fs->group_desc_count; g++) {
        if (!ext2fs_group_desc_csum_verify(fs, g)) {
            ext2fs_free(fs);
            return NULL;
        }
    }
    if (fs->blocksize > 4096 || ext2fs_blocks_count(s) > limit / (fs->blocksize / 512) ||
        ext2fs_has_feature_mmp(s) || ext2fs_has_feature_bigalloc(s) ||
        ext2fs_has_feature_journal_dev(s) || s->s_journal_dev || ext2fs_check_desc(fs) ||
        (rw && (s->s_state != EXT2_VALID_FS || s->s_last_orphan ||
                ext2fs_has_feature_journal_needs_recovery(s) ||
                ext2fs_free_blocks_count(s) > ext2fs_blocks_count(s) ||
                s->s_free_inodes_count > s->s_inodes_count))) {
        ext2fs_free(fs);
        return NULL;
    }
    return fs;
}

static ext2_ino_t grubConfig(ext2_filsys fs) {
    const char *paths[] = {"/boot/grub/grub.cfg", "/grub/grub.cfg", "/boot/grub2/grub.cfg",
                           "/grub2/grub.cfg"};
    ext2_ino_t ino;
    for (unsigned i = 0; i < 4; i++)
        if (!ext2fs_namei(fs, 2, 2, paths[i], &ino))
            return ino;
    return 0;
}

int LinuxProbe(unsigned d, unsigned start, unsigned count, int *grub) {
    disk = d;
    base = start;
    limit = count;
    ext2_filsys fs = openFs(0);
    if (!fs)
        return 0;
    *grub = !!grubConfig(fs);
    int version = ext2fs_has_feature_extents(fs->super)   ? 4
                  : ext2fs_has_feature_journal(fs->super) ? 3
                                                          : 2;
    ext2fs_free(fs);
    return version;
}

static int appendEntry(ext2_filsys fs, const char *entry) {
    ext2_ino_t ino = grubConfig(fs);
    struct ext2_inode inode;
    ext2_file_t file;
    if (!ino || ext2fs_read_inode(fs, ino, &inode) || !LINUX_S_ISREG(inode.i_mode) ||
        inode.i_links_count != 1 || inode.i_flags & (EXT2_IMMUTABLE_FL | EXT2_APPEND_FL) ||
        EXT2_I_SIZE(&inode) > 1024 * 1024 || ext2fs_read_bitmaps(fs) ||
        ext2fs_file_open(fs, ino, EXT2_FILE_WRITE, &file))
        return 0;
    unsigned n = inode.i_size, done;
    char *buf = HeapTryAlloc(n + 1);
    int ok = buf && !ext2fs_file_read(file, buf, n, &done) && done == n;
    if (ok) {
        buf[n] = 0;
        if (strlen(buf) != n)
            ok = 0;
        else if (!strstr(buf, entry))
            ok = !ext2fs_file_write(file, entry, strlen(entry), &done) && done == strlen(entry);
    }
    free(buf);
    return !ext2fs_file_close(file) && ok;
}

int LinuxStage(unsigned d, unsigned start, unsigned count, unsigned target, const char *entry) {
    disk = d;
    base = start;
    limit = count;
    growing = target > count;
    ext2_filsys fs = openFs(EXT2_FLAG_RW);
    if (!fs)
        return 0;
    if (target != count) {
        blk64_t blocks = target / (fs->blocksize / 512);
        if ((blocks < ext2fs_blocks_count(fs->super) && ext2fs_has_feature_stable_inodes(fs->super)) ||
            fs->super->s_lastcheck < fs->super->s_mtime || ext2fs_read_bitmaps(fs) ||
            blocks < calculate_minimum_resize_size(fs, 0))
            goto fail;
        if (target > count)
            limit = target;
        adjust_new_size(fs, &blocks);
        if (!blocks || blocks > target / (fs->blocksize / 512))
            goto fail;
        if (!ext2fs_has_feature_meta_bg(fs->super)) {
            blk64_t groups = ext2fs_div64_ceil(blocks - fs->super->s_first_data_block,
                                               EXT2_BLOCKS_PER_GROUP(fs->super));
            if (ext2fs_div64_ceil(groups, EXT2_DESC_PER_BLOCK(fs->super)) +
                    fs->super->s_first_data_block >
                EXT2_BLOCKS_PER_GROUP(fs->super))
                goto fail;
        }
        if (blocks != ext2fs_blocks_count(fs->super)) {
            errcode_t err = resize_fs(fs, &blocks, 0, NULL);
            FsSerialPrintf("Setup: resize2fs LBA %u result %ld\n", start, err);
            if (err)
                goto fail;
        } else
            ext2fs_free(fs);
        limit = target;
        fs = openFs(EXT2_FLAG_RW);
        if (!fs)
            return 0;
    }
    if (entry && !appendEntry(fs, entry))
        goto fail;
    if (ext2fs_close_free(&fs) || failed)
        return 0;
    fs = openFs(0);
    if (!fs)
        return 0;
    int clean = fs->super->s_state == EXT2_VALID_FS && !ext2fs_read_bitmaps(fs);
    ext2fs_free(fs);
    return clean && !failed;
fail:
    ext2fs_free(fs);
    return 0;
}

// No Unix file descriptors, environment overrides or mounted ext volumes.
int ext2fs_get_dio_alignment(int fd) {
    (void)fd;
    return 0;
}
char *ext2fs_safe_getenv(const char *name) {
    (void)name;
    return NULL;
}
errcode_t ext2fs_check_mount_point(const char *name, int *flags, char *path, int len) {
    if (strcmp(name, "Setup"))
        return ENODEV;
    *flags = 0;
    if (path && len > 0)
        *path = 0;
    return 0;
}

typedef void (*Hook)(const char *, long, const char *, va_list);
static Hook hook;
Hook set_com_err_hook(Hook h) {
    Hook prev = hook;
    hook = h;
    return prev;
}
Hook reset_com_err_hook(void) { return set_com_err_hook(NULL); }
void com_err(const char *who, long code, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    if (hook)
        hook(who, code, fmt, ap);
    else
        FsSerialPrintf("Setup: %s ext error %ld\n", who ? who : "disk", code);
    va_end(ap);
}

void *ExtCalloc(size_t n, size_t bytes) {
    if (bytes && n > SIZE_MAX / bytes)
        return NULL;
    void *p = HeapTryAlloc(n * bytes);
    if (p)
        memset(p, 0, n * bytes);
    return p;
}
