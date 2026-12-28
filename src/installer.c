// SPDX-License-Identifier: GPL-2.0-only
// Built into the kernel. The userland API never exposes raw disk writes.
#include "installer.h"
#include "packages.h"
#include "disk_controller.h"
#include "gpt.h"
#include <zlib.h>
#include "fs.h"
#include "efs.h"
#include "os_api.h"
#include "keyboard.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <curses.h>

int InstallerActive;
extern OsFramebuffer ConsoleFramebuffer(void);
extern void ConsoleResetAnsi(void);
uint32_t fb_width(void) { return ConsoleFramebuffer().width; }
uint32_t fb_height(void) { return ConsoleFramebuffer().height; }

enum { MIB = 2048, ESP_SIZE = 16 * MIB, MIN_SIZE = 24 * MIB, CHUNK = 128 };
#pragma pack(push, 1)
typedef struct {
    UINT8 active, begin[3], type, end[3];
    UINT32 start, count;
} Part;
#pragma pack(pop)
#pragma pack(push, 1)
typedef struct {
    UINT8 code[440], signature[6];
    Part p[4];
    UINT16 magic;
} Mbr;
#pragma pack(pop)
_Static_assert(sizeof(Mbr) == 512, "MBR layout");

typedef struct {
    unsigned disk;
    UINT32 capacity;
    char model[41], serial[21];
    Mbr original, plan;
    int esp, efs, gpt, existing, slots;
    UINT32 first;
    GptHeader header;
    GptEntry entries[GPT_COUNT];
    Part parts[GPT_COUNT], before[GPT_COUNT];
    UINT32 end; // exclusive end of space available for partitions
} Target;

static void heading(const char *title) {
    erase();
    attron(COLOR_PAIR(1) | A_BOLD);
    mvprintw(1, 3, "EFI64-DOS    /    %s", title);
    attroff(COLOR_PAIR(1) | A_BOLD);
    mvhline(2, 3, '-', COLS - 6);
}

static int key(void) {
    refresh();
    int k = getch();
    return k >= 'A' && k <= 'Z' ? k + 32 : k;
}

static void notice(const char *text) {
    mvprintw(20, 3, "%s", text);
    mvprintw(22, 3, "Press any key to continue.");
    key();
}

static int prompt(const char *label, char *buf, unsigned limit) {
    unsigned n = 0;
    for (;;) {
        buf[n] = 0;
        move(20, 3);
        clrtoeol();
        printw("%s%s_", label, buf);
        int c = key();
        if (c == '\n' || c == '\r' || c == KEY_ENTER)
            return n != 0;
        if (c == KEY_BACKSPACE || c == 8 || c == 127) {
            if (n)
                --n;
        } else if (c == 27 || c == 'q')
            return 0;
        else if (c >= 32 && c <= 126 && n < limit)
            buf[n++] = (char)c;
    }
}

static int selectDisk(Target *t) {
    unsigned selected = 0;
    for (;;) {
        heading("Choose a physical disk");
        mvprintw(4, 3, "J/K or arrows move    Enter selects    Q exits");
        unsigned first = selected / 12 * 12;
        for (unsigned d = first; d < DiskCount() && d < first + 12; ++d) {
            UINT32 sectors;
            char model[41], serial[21];
            if (d == selected)
                attron(A_REVERSE);
            move(6 + d - first, 3);
            printw("Disk %u   ", d);
            if ((int)d == FsSystemDisk())
                printw("Running system - protected");
            else if (!DiskIdentify(d, &sectors, model, serial))
                printw("Unsupported disk geometry");
            else
                printw("%8u MiB    %-28.28s  %.20s", sectors / MIB, model, serial);
            if (d == selected)
                attroff(A_REVERSE);
        }
        if (!DiskCount())
            mvprintw(6, 3, "No writable disks detected.");
        int c = key();
        if (c == 'q')
            return 0;
        if ((c == 'j' || c == KEY_DOWN) && selected + 1 < DiskCount())
            ++selected;
        if ((c == 'k' || c == KEY_UP) && selected)
            --selected;
        if ((c == '\n' || c == KEY_ENTER) && selected < DiskCount() &&
            (int)selected != FsSystemDisk()) {
            t->disk = selected;
            if (DiskIdentify(selected, &t->capacity, t->model, t->serial))
                return 1;
            notice("Requires 512-byte sectors within the controller's LBA range.");
        }
    }
}

static int loadGpt(Target *t) {
    static GptEntry backup[GPT_COUNT];
    static const UINT8 zero[16];
    GptHeader other;
    GptHeader *h = &t->header;
    if (t->original.magic != 0xaa55 || t->original.p[0].type != 0xee ||
        t->original.p[0].start != 1 || t->original.p[0].count != t->capacity-1)
        return 0;
    for (int i = 1; i < 4; ++i)
        if (t->original.p[i].type) return 0; // hybrid MBR
    if (!GptReadCopy(t->disk, t->capacity, 0, h, t->entries) ||
        !GptReadCopy(t->disk, t->capacity, 1, &other, backup) ||
        memcmp(backup, t->entries, sizeof backup) || !memcmp(h->DiskGuid, zero, 16) ||
        memcmp(h->DiskGuid, other.DiskGuid, 16) || h->FirstUsableLba != other.FirstUsableLba ||
        h->LastUsableLba != other.LastUsableLba) return 0;
    t->first = h->FirstUsableLba;
    t->end = h->LastUsableLba + 1;
    t->slots = GPT_COUNT;
    t->existing = t->gpt = 1;
    for (int i = 0; i < GPT_COUNT; ++i) {
        const GptEntry *e = &t->entries[i];
        if (!memcmp(e->TypeGuid, zero, 16)) continue;
        if (!memcmp(e->UniqueGuid, zero, 16) || e->FirstLba < t->first ||
            e->LastLba >= t->end || e->FirstLba > e->LastLba) return 0;
        for (int j = 0; j < i; ++j) {
            const GptEntry *b = &t->entries[j];
            if (!t->parts[j].type) continue;
            if (!memcmp(b->UniqueGuid, e->UniqueGuid, 16) ||
                (e->FirstLba <= b->LastLba && b->FirstLba <= e->LastLba)) return 0;
        }
        t->parts[i].type = !memcmp(e->TypeGuid,GptEspType,16) ? 0xef :
                           !memcmp(e->TypeGuid,GptEfsType,16) ? 0xea : 1;
        t->parts[i].start = e->FirstLba;
        t->parts[i].count = e->LastLba-e->FirstLba+1;
    }
    return 1;
}

static int loadTable(Target *t, int uefi) {
    UINT8 sector[512];
    memset(t->parts, 0, sizeof t->parts);
    t->existing = 0;
    if (t->capacity < MIB + MIN_SIZE || !DiskReadSectors(t->disk, 0, 1, &t->original) ||
        !DiskReadSectors(t->disk, 1, 1, sector)) return 0;
    if (!memcmp(sector, "EFI PART", 8)) return loadGpt(t);
    if (!DiskReadSectors(t->disk, t->capacity-1, 1, sector) || !memcmp(sector, "EFI PART", 8))
        return 0;
    t->plan = t->original;
    static const Mbr empty;
    int blank = !memcmp(&t->original, &empty, sizeof empty) ||
                (t->original.magic == 0xaa55 &&
                 !memcmp(t->original.p, empty.p, sizeof empty.p) &&
                 !memcmp(t->original.code, empty.code, sizeof empty.code));
    t->gpt = blank && uefi;
    t->slots = t->gpt ? GPT_COUNT : 4;
    t->first = t->gpt ? 2+GPT_TABLE_SECTORS : 49;
    t->end = t->capacity - (t->gpt ? GPT_TAIL : 0);
    if (t->end < MIB + MIN_SIZE) return 0;
    if (blank) return 1;
    if (t->original.magic != 0xaa55) return 0;
    memcpy(t->parts,t->original.p,sizeof t->original.p);
    for (int i = 0; i < 4; ++i) {
        Part a = t->parts[i];
        if (!a.type)
            continue;
        if (a.type == 0xee || a.type == 5 || a.type == 0x0f || a.type == 0x85 || a.start < 49 ||
            a.start >= t->capacity || !a.count || a.count > t->capacity - a.start)
            return 0;
        for (int j = 0; j < i; ++j) {
            Part b = t->parts[j];
            if (b.type && a.start < b.start + b.count && b.start < a.start + a.count)
                return 0;
        }
    }
    return 1;
}

static Part part(UINT8 type, UINT32 start, UINT32 count) {
    return (Part){type == 0xef ? 0x80 : 0, {254, 255, 255}, type, {254, 255, 255}, start, count};
}

static void table(Target *t, int selected) {
    mvprintw(4, 3, "Disk %u    %u MiB    %.28s    %.20s", t->disk, t->capacity / MIB, t->model,
             t->serial);
    mvprintw(5, 3, "%s", t->gpt ? "GPT  /  UEFI boot" : "MBR  /  BIOS and UEFI boot");
    mvprintw(6, 3, "Slot     Type          Start LBA       Sectors        MiB");
    int first = (selected < 0 ? t->esp : selected) / 4 * 4;
    for (int i = first; i < first+4; ++i) {
        Part a = t->parts[i];
        if (i == selected)
            attron(A_REVERSE);
        mvprintw(7 + i-first, 3, " %-8d", i + 1);
        if (!a.type)
            printw("Unused");
        else {
            const char *name = a.type == 0xef ? "ESP" : a.type == 0xea ? "EFS" :
                               a.type == 0xda ? "Area" : "";
            char label[12] = {0};
            if (t->gpt && a.type == 1) {
                for (int n=0; n<11 && t->entries[i].Name[n]; ++n) {
                    UINT16 ch = t->entries[i].Name[n];
                    label[n] = ch >= 32 && ch < 127 ? ch : '?';
                }
                name = label[0] ? label : "Other";
            }
            if (t->gpt)
                printw("%-11s", name);
            else
                printw("%02X %-8s", a.type, name);
            printw(" %11u   %11u   %8u", a.start, a.count, a.count / MIB);
        }
        if (i == selected)
            attroff(A_REVERSE);
    }
}

// Find the largest MiB-aligned gap. A temporary region is only ever
// committed after splitting it into the boot and system partitions.
static Part gap(Target *t) {
    Part best = {0};
    for (int i = -1; i < t->slots; ++i) {
        UINT64 start = ((UINT64)t->first + MIB-1) / MIB * MIB;
        if (i >= 0) {
            Part a = t->parts[i];
            if (!a.type)
                continue;
            start = ((UINT64)a.start + a.count + MIB - 1) / MIB * MIB;
        }
        UINT32 end = t->end;
        for (int j = 0; j < t->slots; ++j) {
            Part a = t->parts[j];
            if (!a.type)
                continue;
            if (a.start <= start && start < a.start + a.count)
                end = 0;
            if (a.start >= start && a.start < end)
                end = a.start;
        }
        if (end > start && end - start > best.count)
            best = part(0xda, start, end - start);
    }
    return best;
}

// Reinstall in place only for an unambiguous EFI64-DOS pair. A generic
// ESP may belong to another OS and must never be selected implicitly.
static int pairedEsp(Target *t, int selected) {
    Part e = t->parts[selected];
    if (e.type != 0xea || e.count < 8 * MIB || e.count % 8 ||
        (!t->existing && memcmp(t->original.code + 432, "EFI64BL1", 8)))
        return -1;
    int found = -1;
    for (int i = 0; i < t->slots; ++i) {
        Part a = t->parts[i];
        if (i == selected)
            continue;
        if (!t->gpt && a.type == 0xea) return -1;
        if (a.type != 0xef || (t->gpt && a.start + a.count != e.start))
            continue;
        UINT8 sector[512];
        if (found >= 0 || a.count != ESP_SIZE || a.start + a.count != e.start ||
            !DiskReadSectors(t->disk, a.start, 1, sector) || memcmp(sector + 432, "EFI64VB1", 8) ||
            memcmp(sector + 446, "EFS1", 4))
            return -1;
        found = i;
    }
    return found;
}

static int partition(Target *t) {
    int s = 0, created = -1;
    for (;;) {
        heading("Plan partitions    /    No changes written");
        table(t, s);
        mvprintw(12, 3, "J/K select slot    D delete slot    C create in largest gap");
        mvprintw(13, 3, "%s", t->existing ? "I install inside selected region    N/P next/previous page"
                                        : "I install inside selected region    W use entire disk");
        mvprintw(14, 3, "Q discard and return to disks");
        int paired = pairedEsp(t, s);
        if (paired >= 0) {
            mvprintw(16, 3, "I reinstalls into EFS slot %d and reformats its ESP in slot %d.",
                     s + 1, paired + 1);
        } else {
            mvprintw(16, 3, "Installation splits the region into a 16 MiB ESP and EFS.");
            mvprintw(17, 3, "Requires 24 MiB and one additional unused slot.");
        }
        int c = key();
        if (c == 'q')
            return 0;
        if (c == 'j' || c == KEY_DOWN)
            s = (s + 1) % t->slots;
        if (c == 'k' || c == KEY_UP)
            s = (s + t->slots - 1) % t->slots;
        if (c == 'n') s = (s + 4) % t->slots;
        if (c == 'p') s = (s + t->slots - 4) % t->slots;
        if (c == 'd') {
            memset(t->parts + s, 0, sizeof(Part));
            if (created == s)
                created = -1;
        }
        if (c == 'c') {
            Part area = gap(t);
            if (created >= 0 || t->parts[s].type || area.count < MIN_SIZE) {
                notice("Select a free slot and leave a gap of at least 24 MiB.");
                continue;
            }
            char label[64], text[12];
            snprintf(label, sizeof label, "Size in MiB (24 to %u): ", area.count / MIB);
            if (!prompt(label, text, 10))
                continue;
            char *end;
            unsigned long n = strtoul(text, &end, 10);
            if (*end || n < 24 || n > area.count / MIB) {
                notice("Invalid size.");
                continue;
            }
            area.count = n * MIB;
            t->parts[s] = area;
            created = s;
        }
        if (c == 'w' && t->existing) continue;
        if (c != 'w' && c != 'i')
            continue;
        if (c == 'i' && paired >= 0 && created < 0) {
            for (int i = 0; i < t->slots; ++i)
                t->parts[i].active = i == paired ? 0x80 : 0;
            t->esp = paired;
            t->efs = s;
            return 1;
        }
        if (c == 'w') {
            memset(t->parts, 0, sizeof t->parts);
            s = 0;
            t->parts[0] = part(0xda, MIB, t->end - MIB);
            created = 0;
        }
        Part area = t->parts[s];
        if (t->existing && area.type == 0xef) {
            notice("Delete the ESP slot explicitly before reusing its space.");
            continue;
        }
        if (!area.type || area.count < MIN_SIZE || (created >= 0 && created != s)) {
            notice("Select the new area or an existing region of at least 24 MiB.");
            continue;
        }
        int other = -1, conflict = 0;
        for (int i = 0; i < t->slots; ++i) {
            if (i == s)
                continue;
            Part a = t->parts[i];
            if (!a.type && other < 0)
                other = i;
            if (!t->gpt && (a.type == 0xef || a.type == 0xea))
                conflict = 1;
        }
        if (conflict || other < 0) {
            notice(t->gpt ? "A free GPT slot is required." : "Requires a free slot and no other ESP or EFS on the target.");
            continue;
        }
        for (int i = 0; i < t->slots; ++i)
            t->parts[i].active = 0;
        t->esp = s;
        t->efs = other;
        t->parts[s] = part(0xef, area.start, ESP_SIZE);
        t->parts[other] = part(0xea, area.start + ESP_SIZE, (area.count - ESP_SIZE) & ~7u);
        return 1;
    }
}

static int confirm(Target *t) {
    int next = 0;
    do {
        heading("Review final partition table");
        table(t, -1);
        attron(COLOR_PAIR(2) | A_BOLD);
        mvprintw(12, 3, "%s", t->existing ? "WARNING: Update both GPT copies. Unlisted partitions stay intact."
            : t->gpt ? "WARNING: Write protective MBR, primary GPT and backup GPT."
                     : "WARNING: Replace MBR, active flags and boot sectors 1-48.");
        mvprintw(13, 3, "Format ESP #%d (LBA %u) and EFS #%d (LBA %u).",
                 t->esp+1, t->parts[t->esp].start, t->efs+1, t->parts[t->efs].start);
        attroff(COLOR_PAIR(2) | A_BOLD);
        int row = 14;
        for (; next < t->slots; ++next) {
            Part old = t->before[next];
            if (!old.type || (next != t->esp && next != t->efs && t->parts[next].type)) continue;
            if (row == 19) break;
            mvprintw(row++, 3, "Remove old slot %d  LBA %u  sectors %u", next+1, old.start, old.count);
        }
        if (next < t->slots) {
            mvprintw(20, 3, "Enter reviews more removals. Any other key cancels.");
            int c = key();
            if (c != '\n' && c != KEY_ENTER) return 0;
        }
    } while (next < t->slots);
    char label[80], expected[24], typed[24];
    snprintf(expected, sizeof expected, "install %u", t->disk);
    snprintf(label, sizeof label, "Type '%s' and Enter to write, Q cancels: ", expected);
    return prompt(label, typed, 23) && !strcmp(expected, typed);
}

static void deploy(Target *t);

void RunInstaller(int uefi) {
    if (FsSystemDisk() == -2) {
        printf("No verified EFS installation source.\n");
        return;
    }
    InstallerActive = 1;
    SCREEN *screen = newterm(NULL, NULL, NULL);
    if (!screen) {
        InstallerActive = 0;
        return;
    }
    cbreak();
    noecho();
    keypad(stdscr, TRUE);
    curs_set(0);
    if (has_colors()) {
        start_color();
        init_pair(1, COLOR_CYAN, COLOR_BLACK);
        init_pair(2, COLOR_RED, COLOR_BLACK);
    }
    static Target t;
    while (selectDisk(&t)) {
        if (!loadTable(&t, uefi)) {
            notice("Unreadable, too small, unsupported or inconsistent table.");
            continue;
        }
        memcpy(t.before,t.parts,sizeof t.parts);
        if (partition(&t))
            deploy(&t);
    }
    endwin();
    delscreen(screen);
    InstallerActive = 0;
    ConsoleResetAnsi();
    clearerr(stdin);
}

typedef struct {
    char path[256];
    UINT8 *bytes;
    UINT32 size;
} File;

typedef struct {
    UINT8 *esp;
    File files[32];
    unsigned count;
} Source;

static void progress(const char *text) {
    move(8, 3);
    clrtoeol();
    addstr(text);
    refresh();
    FsSerialPrintf("Installer: %s\n", text);
}

// Snapshot all inputs before formatting. Only the manifest's system files
// are installed, never private files added to C: after boot.
static int addFile(Source *src, const char *path) {
    if (src->count == 32 || path[0] != '/' || strlen(path) > 253 || strchr(path, '\\') ||
        strchr(path, ':') || strstr(path, "//") || strstr(path, "/./") || strstr(path, "/../"))
        return 0;
    FsDirEntry entry;
    char source[256] = "C:";
    strcpy(source + 2, path);
    if (!FsFindPath((const CHAR8 *)source, &entry) || entry.Drive != 2 || entry.IsDirectory ||
        entry.FileSize > 32 * 1024 * 1024 || (!src->count && entry.FileSize > 4096))
        return 0;
    File *file = &src->files[src->count++];
    strcpy(file->path, path);
    file->size = entry.FileSize;
    file->bytes = malloc(file->size + 1);
    if (!file->bytes)
        return 0;
    file->bytes[file->size] = 0;
    return FsReadFile(&entry, file->bytes, file->size) == file->size;
}

typedef struct {
    char *path;
    int required, selected, remote;
} Item;

static int validPath(const char *path) {
    if (path[0] != '/' || strlen(path) > 253 || !strcmp(path, "/INSTALL.LST"))
        return 0;
    unsigned n = 0;
    for (const char *p = path + 1;; ++p) {
        if (!*p || *p == '/') {
            if (!n || n > 55 || p[-1] == '.' || p[-1] == ' ')
                return 0;
            if (!*p)
                return 1;
            n = 0;
        } else if (*p < 32 || *p > 126 || strchr("\\:*?\"|<>", *p))
            return 0;
        else
            ++n;
    }
}

// Parse a private snapshot. Legacy plain paths are mandatory. The kernel
// must always be first and the on-target list contains only installed files.
static int chooseFiles(Source *src) {
    if (!FsFlushWrites() || !addFile(src, "/INSTALL.LST"))
        return 0;
    File *list = &src->files[0];
    char *line = (char *)list->bytes;
    if (memchr(line, 0, list->size))
        return 0;
    Item items[31];
    unsigned count = 0;
    while (*line) {
        char *path = line;
        line += strcspn(path, "\r\n");
        while (*line == '\r' || *line == '\n')
            *line++ = 0;
        if (!*path || *path == '#')
            continue;
        if (count == 31)
            return 0;
        char mode = '!';
        if (strchr("!+-@", path[0]) && path[1] == ' ') {
            mode = path[0];
            path += 2;
        }
        if ((!count && mode != '!') || !validPath(path))
            return 0;
        for (unsigned i = 0; i < count; i++)
            if (!strcmp(items[i].path, path))
                return 0;
        if (mode == '@' && !PackageKnown(path)) return 0;
        items[count++] = (Item){path, mode == '!', mode == '!' || mode == '+', mode == '@'};
    }
    if (!count)
        return 0;

    unsigned cursor = 0;
    for (;;) {
        heading("Choose files to install");
        mvprintw(4, 3, "J/K move    Space toggle    Enter prepare selected files    Q cancel");
        mvprintw(5, 3, "[*] required   [X] selected   [ ] omitted");
        unsigned first = cursor / 12 * 12;
        for (unsigned i = first; i < count && i < first + 12; i++) {
            if (cursor == i) attron(A_REVERSE);
            mvprintw(7 + i - first, 3, "[%c] %.50s%s",
                     items[i].required ? '*' : items[i].selected ? 'X' : ' ', items[i].path,
                     items[i].remote ? "  (GitHub + compile)" : "");
            if (cursor == i) attroff(A_REVERSE);
        }
        mvprintw(20, 3, "File %u of %u", cursor + 1, count);
        if (items[cursor].remote)
            mvprintw(21, 3, "Online builds need DHCP, DNS, NTP and RDRAND (QEMU -cpu max).");
        int c = key();
        if (c == 'q') return -1;
        if (c == '\n' || c == '\r' || c == KEY_ENTER) break;
        if ((c == 'j' || c == KEY_DOWN) && cursor + 1 < count) cursor++;
        if ((c == 'k' || c == KEY_UP) && cursor) cursor--;
        if (c == ' ' && !items[cursor].required)
            items[cursor].selected = !items[cursor].selected;
    }
    heading("Prepare files before disk review");
    char selected[4097];
    size_t used = 0;
    for (unsigned i = 0; i < count; i++) {
        if (!items[i].selected) continue;
        if (items[i].remote) {
            File *file = &src->files[src->count];
            if (!PackageBuild(items[i].path, &file->bytes, &file->size, progress))
                return -2;
            strcpy(file->path, items[i].path);
            src->count++;
        } else if (!addFile(src, items[i].path)) return 0;
        int n = snprintf(selected + used, sizeof(selected) - used, "%s%s\n",
                         items[i].required ? "" : "+ ", items[i].path);
        if (n < 0 || (size_t)n >= sizeof(selected) - used) return 0;
        used += n;
    }
    UINT8 *snapshot = malloc(used + 1);
    if (!snapshot) return 0;
    memcpy(snapshot, selected, used + 1);
    free(list->bytes);
    list->bytes = snapshot;
    list->size = used;
    return 1;
}

static int prepare(Target *t, Source *src) {
    if (src->count < 2 || src->files[1].size < 112 || memcmp(src->files[1].bytes, "MZ", 2))
        return 0;
    UINT64 blocks = t->parts[t->efs].count / 8;
    UINT64 needed = 1 + (blocks + 32767) / 32768 + 256 + 32;
    for (unsigned i = 0; i < src->count; ++i)
        needed += (src->files[i].size + 4095) / 4096;
    if (needed > blocks)
        return 0;

    progress("Reading firmware loader and boot menu...");
    src->esp = malloc(ESP_SIZE * 512);
    if (!src->esp)
        return 0;
    for (unsigned i = 0; i < ESP_SIZE; i += CHUNK)
        if (!FsReadEsp(i, CHUNK, src->esp + i * 512))
            return 0;
    UINT8 *vbr = src->esp;
    if (memcmp(vbr + 432, "EFI64VB1", 8) ||
        memcmp(vbr + 510,
               "\x55\xaa"
               "E64S",
               6) ||
        memcmp(vbr + 446, "EFS1", 4) || vbr[19] != 0 || vbr[20] != 128)
        return 0;
    if (!t->gpt) {
        // The VBR and MBR share their first stage, with bytes 3..89 reserved
        // for the FAT BPB. Preserve the target disk signature and other slots.
        memcpy(t->plan.code, vbr, 432);
        memset(t->plan.code + 3, 0, 87);
        memcpy(t->plan.code + 432, "EFI64BL1", 8);
        t->plan.magic = 0xaa55;
        memcpy(t->plan.p,t->parts,sizeof t->plan.p);
    }
    UINT32 hidden = t->parts[t->esp].start;
    memcpy(vbr + 28, &hidden, 4);
    memcpy(vbr + 454, &blocks, 4);

    // Reject a changed target immediately before the first write.
    static Target current;
    current.disk = t->disk;
    current.capacity = t->capacity;
    UINT32 capacity;
    char model[41], serial[21];
    return (int)t->disk != FsSystemDisk() && DiskIdentify(t->disk, &capacity, model, serial) &&
           capacity == t->capacity && !strcmp(t->serial, serial) && !strcmp(t->model, model) &&
           loadTable(&current, t->gpt) && current.gpt == t->gpt &&
           !memcmp(&current.original, &t->original, sizeof current.original) &&
           current.existing == t->existing && (!t->existing ||
           (!memcmp(&current.header,&t->header,sizeof t->header) &&
            !memcmp(current.entries,t->entries,sizeof t->entries)));
}

static int writeVerified(Target *t, UINT32 start, UINT32 count, const void *buf) {
    static UINT8 check[CHUNK * 512];
    if ((int)t->disk == FsSystemDisk() || !count || count > CHUNK || start >= t->capacity ||
        count > t->capacity - start)
        return 0;
    return DiskWriteSectors(t->disk, start, count, buf) &&
           DiskReadSectors(t->disk, start, count, check) && !memcmp(buf, check, count * 512);
}

static int targetRead(void *ctx, uint64_t b, void *data) {
    Target *t = ctx;
    Part p = t->parts[t->efs];
    return b >= p.count / 8 || !DiskReadSectors(t->disk, p.start + b * 8, 8, data);
}

static int targetWrite(void *ctx, uint64_t b, const void *data) {
    Target *t = ctx;
    Part p = t->parts[t->efs];
    return b >= p.count / 8 || !writeVerified(t, p.start + b * 8, 8, data);
}

static int populate(Efs *fs, Source *src) {
    for (unsigned i = 0; i < src->count; ++i) {
        File *file = &src->files[i];
        for (char *p = file->path + 1; *p; ++p) {
            if (*p != '/')
                continue;
            *p = 0;
            int rc = efs_create(fs, file->path, EFS_DIR);
            *p = '/';
            if (rc && rc != EFS_EXISTS)
                return 0;
        }
        if (efs_create(fs, file->path, EFS_FILE) ||
            efs_write(fs, file->path, 0, file->bytes, file->size))
            return 0;
    }
    return 1;
}

// Partition identifiers need uniqueness even on hardware without RDRAND.
// Mix the timestamp and disk identity into a SplitMix64 sequence.
static void guid(UINT8 bytes[16], UINT64 *seed) {
    for (unsigned i = 0; i < 16; i += 8) {
        UINT64 x = (*seed += 0x9e3779b97f4a7c15ULL);
        x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
        x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
        x ^= x >> 31;
        memcpy(bytes + i, &x, 8);
    }
    bytes[7] = (bytes[7] & 15) | 0x40;
    bytes[8] = (bytes[8] & 63) | 0x80;
}

static int commitGpt(Target *t) {
    static GptEntry entries[GPT_COUNT];
    if (t->existing) memcpy(entries,t->entries,sizeof entries);
    else memset(entries,0,sizeof entries);
    UINT32 lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    UINT64 seed = ((UINT64)hi << 32 | lo) ^ t->disk ^ crc32(0, (const Bytef *)t->serial, strlen(t->serial));
    GptHeader h = {
        .Signature = GPT_MAGIC, .Revision = 0x10000, .HeaderSize = sizeof(GptHeader),
        .FirstUsableLba = 2 + GPT_TABLE_SECTORS, .LastUsableLba = t->end - 1,
        .NumPartitionEntries = GPT_COUNT, .SizeOfPartitionEntry = sizeof(GptEntry)
    };
    if (t->existing) h = t->header;
    else guid(h.DiskGuid, &seed);
    for (int i = 0; i < t->slots; ++i) {
        Part p = t->parts[i];
        if (i != t->esp && i != t->efs) {
            if (t->before[i].type && !p.type) memset(&entries[i],0,sizeof entries[i]);
            continue;
        }
        if ((p.type != 0xef && p.type != 0xea) || p.start < t->first ||
            p.start >= t->end || !p.count || p.count > t->end - p.start) return 0;
        GptEntry *e = &entries[i];
        if (t->existing && t->before[i].type == p.type && t->before[i].start == p.start &&
            t->before[i].count == p.count) continue;
        memset(e,0,sizeof *e);
        memcpy(e->TypeGuid, p.type == 0xef ? GptEspType : GptEfsType, 16);
        guid(e->UniqueGuid, &seed);
        e->FirstLba = p.start;
        e->LastLba = p.start + p.count - 1;
        const char *name = p.type == 0xef ? "EFI System Partition" : "EFI64-DOS EFS";
        for (unsigned j = 0; name[j]; ++j) e->Name[j] = name[j];
    }
    h.PartitionEntriesCrc32 = crc32(0, (const Bytef *)entries, sizeof entries);
    // Flush each copy before the next. No BIOS stage 2 in the GPT sectors.
    for (int backup = 1; backup >= 0; --backup) {
        h.CurrentLba = backup ? t->capacity - 1 : 1;
        h.BackupLba = backup ? 1 : t->capacity - 1;
        h.PartitionEntriesLba = backup ? t->capacity-GPT_TAIL : 2;
        h.HeaderCrc32 = 0;
        h.HeaderCrc32 = crc32(0, (const Bytef *)&h, sizeof h);
        UINT8 sector[512] = {0};
        memcpy(sector, &h, sizeof h);
        if (!writeVerified(t, h.PartitionEntriesLba, GPT_TABLE_SECTORS, entries) ||
            !writeVerified(t, h.CurrentLba, 1, sector) || !DiskFlush(t->disk)) return 0;
    }
    if (t->existing) return 1;
    Mbr protective = {.magic = 0xaa55};
    protective.p[0] = (Part){0, {0,2,0}, 0xee, {255,255,255}, 1, t->capacity - 1};
    return writeVerified(t, 0, 1, &protective) && DiskFlush(t->disk);
}

static int install(Target *t, Source *src) {
    progress("Formatting EFS and copying system files...");
    EfsDevice dev = {t, t->parts[t->efs].count / 8, targetRead, targetWrite, NULL};
    EfsSuperblock sb;
    if (efs_format(&dev, 4096) || targetRead(t, 0, &sb))
        return 0;
    UINT32 id;
    __asm__ volatile("rdtsc" : "=a"(id) : : "edx");
    if (!id)
        id = 1;
    memcpy(sb.reserved, &id, 4);
    if (targetWrite(t, 0, &sb))
        return 0;
    Efs *fs = NULL;
    if (efs_mount(&fs, &dev))
        return 0;
    int ok = populate(fs, src);
    efs_unmount(fs);
    if (!ok || efs_mount(&fs, &dev))
        return 0;
    efs_unmount(fs);

    progress("Writing and verifying the FAT16 EFI system partition...");
    for (UINT32 i = 0; i < ESP_SIZE; i += CHUNK)
        if (!writeVerified(t, t->parts[t->esp].start + i, CHUNK, src->esp + i * 512))
            return 0;
    if (t->gpt) {
        progress("Writing and verifying backup and primary GPT...");
        return commitGpt(t);
    }
    progress("Writing BIOS loader and committing the partition table...");
    return writeVerified(t, 1, 48, src->esp + 512) && DiskFlush(t->disk) &&
           writeVerified(t, 0, 1, &t->plan) && DiskFlush(t->disk);
}

static void deploy(Target *t) {
    heading("Install EFI64-DOS");
    mvprintw(5, 3, "Disk %u    %.40s    %.20s", t->disk, t->model, t->serial);
    progress("Checking installation files and available space...");
    Source src = {0};
    int ready = chooseFiles(&src);
    PackageCleanup();
    if (ready > 0) FsSerialPrintf("Installer: Preparation complete\n");
    if (ready == -2) FsSerialPrintf("Installer: Network build failed\n");
    if (ready == -2)
        notice("Network build failed. No disk changes. Retry or deselect online packages.");
    if (ready > 0 && !confirm(t))
        ready = -1;
    if (ready > 0)
        heading("Install EFI64-DOS");
    if (ready <= 0 || !prepare(t, &src)) {
        free(src.esp);
        for (unsigned i = 0; i < src.count; ++i)
            free(src.files[i].bytes);
        if (ready >= 0)
            notice("Source, space or target check failed. No installation writes.");
        return;
    }
    int ok = install(t, &src);
    progress(ok ? "Installation complete. All writes verified."
                : "Installation failed. The target may be incomplete.");
    // The old mounted volumes and open handles are stale after repartitioning.
    // Never resume the shell with that state.
    mvprintw(11, 3, "Remove the installation medium before booting the target.");
    mvprintw(13, 3, "Press R to restart, or power off the machine.");
    while (key() != 'r') {
    }
    __asm__ volatile("cli; outb %0, $0x64" : : "a"((UINT8)0xfe));
    for (;;)
        __asm__ volatile("hlt");
}
