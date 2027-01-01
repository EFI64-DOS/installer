// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
// Built into the kernel. The userland API never exposes raw disk writes.
#include "installer.h"
#include "linux_setup.h"
#include "online.h"
#include "offline_hash.h"
#include "clock.h"
#include "dev.h"
#include "setup_version.h"
#include <strings.h>
#include "packages.h"
#include "disk_controller.h"
#include "gpt.h"
#include <zlib.h>
#include "fs.h"
#include "heap.h"
#include "efs.h"
#include "os_api.h"
#include "keyboard.h"
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <curses.h>
#define BLCFG_PARSER_ONLY
#include "blcfg.h"

#define VERSION_PATH "/etc/efi64dos-release"
extern const char *SetupLegacyVersion(Efs *fs);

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
    int ext[GPT_COUNT], cfg, biosGrub, replace, linuxEsp;
    UINT32 fatId;
    Mbr savedGrub;
    char grubPath[128], backupPath[128];
    char linuxMenu[512];
    int esp, efs, gpt, existing, slots;
    UINT32 first;
    GptHeader header;
    GptEntry entries[GPT_COUNT];
    Part parts[GPT_COUNT], before[GPT_COUNT];
    UINT32 end; // exclusive end of space available for partitions
} Target;

// Text-mode setup uses only the ANSI backend's fixed VGA palette. Keep all
// dialog coordinates relative so the same layout fits 80x25 and larger modes.
#include "setup_gui.h"
static int graphical, express;
enum { BOX = 76, INNER = BOX - 4 };
static int left, top, inputRow;

static void paint(int color) {
    attrset(COLOR_PAIR(color) | ((color == DESKTOP || color == FOCUS || color == ACCENT) ? A_BOLD : 0));
}

static void strip(int y, int x, int width, int color) {
    paint(color);
    mvhline(y, x, ' ', width);
}

static void footer(const char *keys) {
    if (graphical) { GuiSetupFooter(keys); return; }
    strip(LINES - 1, 0, COLS, PANEL);
    mvaddnstr(LINES - 1, 2, keys, COLS - 4);
}

static void dialogLine(int row, int color, const char *fmt, ...) {
    char text[INNER + 1];
    va_list args;
    va_start(args, fmt);
    vsnprintf(text, sizeof text, fmt, args);
    va_end(args);
    if (graphical) { GuiSetupRow(row,color,text); return; }
    strip(top + row, left + 2, INNER, color);
    mvaddnstr(top + row, left + 2, text, INNER);
}

static void page(int step, const char *title, int height, const char *keys) {
    inputRow = height - 2;
    if (graphical) { GuiSetupPage(step,title,height,keys); return; }
    erase();
    left = (COLS - BOX) / 2;
    top = (LINES - height) / 2;
    paint(DESKTOP);
    mvaddstr(0, 2, "EFI64-DOS Setup");
    if (step) mvprintw(0, COLS - 14, "Step %d of 5", step);
    mvhline(1, 2, '=', COLS - 4);

    if (step && LINES >= 33) {
        int y = (LINES - 19) / 2 - 4;
        static const char *steps[] = {"Disk", "Partitions", "Files", "Review", "Install"};
        for (int i = 0; i < 5; ++i) {
            int x = left + 15*i;
            paint(i+1 == step ? ACCENT : DESKTOP);
            mvprintw(y, x + (15 - (int)strlen(steps[i]))/2, "%s", steps[i]);
            if (i+1 == step) mvhline(y+1, x+2, '-', 11);
        }
    }
    for (int r = 0; r <= height; ++r) strip(top+r, left+2, BOX, SHADOW);
    for (int r = -1; r < height; ++r) strip(top+r, left, BOX, PANEL);
    strip(top, left+1, BOX-2, FOCUS);
    mvaddstr(top, left + (BOX - (int)strlen(title))/2, title);
    footer(keys);
}

static int key(void) {
    if (!graphical) refresh();
    int k = graphical ? GuiSetupKey() : getch();
    return k >= 'A' && k <= 'Z' ? k + 32 : k;
}

static void notice(const char *text) {
    if (graphical) { GuiSetupRow(18,WARNING,text); GuiSetupFooter("Press any key to continue"); key(); return; }
    strip(LINES-3, 1, COLS-2, WARNING);
    mvaddnstr(LINES-3, 2, text, COLS-4);
    footer("Press any key to continue");
    key();
}

static int prompt(const char *label, char *buf, unsigned limit) {
    unsigned n = 0;
    for (;;) {
        buf[n] = 0;
        dialogLine(inputRow, FIELD, " %s%s_", label, buf);
        footer("ENTER = Accept     BACKSPACE = Erase     Q = Cancel");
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
        unsigned count = DiskCount();
        unsigned first = selected / 9 * 9;
        unsigned rows = count - first > 9 ? 9 : count - first;
        if (rows < 4) rows = 4;
        page(1, graphical ? (express ? "Express Setup - Target Disk" : "Custom Setup - Target Disk")
                          : "Welcome to EFI64-DOS Setup", 10 + rows,
             graphical ? "UP/DOWN or J/K = Move     ENTER = Select disk     Q = Back" :
             "UP/DOWN or J/K = Move     ENTER = Select disk     Q = Exit Setup");
        dialogLine(2, PANEL, "Setup will install EFI64-DOS on a hard disk in your computer.");
        dialogLine(3, PANEL, "Choose a disk below. You can review its partitions on the next screen.");
        dialogLine(5, TITLE, " Disk         Size       Model                         Serial number");
        if (!graphical) for (unsigned i = 0; i < rows; ++i) strip(top+6+i, left+2, INNER, FIELD);
        for (unsigned d = first; d < count && d < first + rows; ++d) {
            UINT32 sectors;
            char model[41], serial[21];
            int color = d == selected ? FOCUS : FIELD;
            int row = 6 + d - first;
            if ((int)d == FsSystemDisk())
                dialogLine(row, color, " %-5u    Running system (protected)", d);
            else if (!DiskIdentify(d, &sectors, model, serial))
                dialogLine(row, color, " %-5u    Unsupported disk geometry", d);
            else
                dialogLine(row, color, " %-5u %8u MiB    %-28.28s  %.20s", d, sectors / MIB, model, serial);
        }
        if (!count) dialogLine(6, WARNING, " No disks detected. Connect a USB, IDE, AHCI, VirtIO-SCSI or FireWire disk.");
        dialogLine(7+rows, TITLE, "Setup will ask for confirmation before writing to the disk.");
        int c = key();
        if (c>=GUI_ROW+6 && c<GUI_ROW+6+(int)rows && first+c-GUI_ROW-6<count)
            selected=first+c-GUI_ROW-6;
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
    int first = (selected < 0 ? t->esp : selected) / 4 * 4;
    dialogLine(2, PANEL, "Disk %u    %u MiB    %.28s    %.20s", t->disk, t->capacity / MIB, t->model, t->serial);
    dialogLine(3, TITLE, "%-45s  Slots %d-%d of %d",
         t->gpt ? "GPT  /  UEFI boot" : "MBR  /  BIOS and UEFI boot", first+1, first+4, t->slots);
    dialogLine(5, TITLE, " Slot     Type          Start LBA       Sectors        MiB");
    for (int i = first; i < first+4; ++i) {
        Part a = t->parts[i];
        int color = i == selected ? FOCUS : FIELD;
        if (!a.type)
            dialogLine(6+i-first, color, " %-8dUnused", i+1);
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
            if (t->ext[i] && a.type==t->before[i].type) {
                snprintf(label,sizeof label,"ext%d%s",t->ext[i],a.count==t->before[i].count ? "" : "*");
                name=label;
            }
            char type[16];
            if (t->gpt) snprintf(type, sizeof type, "%s", name);
            else snprintf(type, sizeof type, "%02X %-8s", a.type, name);
            dialogLine(6+i-first, color, " %-8d%-11s %11u   %11u   %8u", i+1, type, a.start, a.count, a.count/MIB);
        }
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
        (!t->existing && !t->biosGrub && memcmp(t->original.code + 432, "EFI64BL1", 8)))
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

// Only examine ESPs belonging to this exact disk and partition table.
static void findEfiGrub(Target *t) {
    static FsDirEntry dirs[64];
    t->linuxEsp=-1;
    if (!t->gpt) return;
    for (int i=0;i<t->slots;i++) {
        Part p=t->parts[i];
        if (p.type!=0xef) continue;
        int drive=FsFatPartition(t->disk,p.start,p.count);
        if (drive<0) continue;
        char path[128];
        snprintf(path,sizeof path,"%c:/EFI",'A'+drive);
        FsDirEntry root,loader;
        if (!FsFindPath((CHAR8 *)path,&root)) continue;
        unsigned count=FsListDir(&root,dirs,64);
        for (unsigned j=0;j<count;j++) {
            const char *dir=(char *)dirs[j].Name;
            if (!dirs[j].IsDirectory || !*dir || *dir=='.') continue;
            snprintf(path,sizeof path,"%c:/EFI/%s/GRUBX64.EFI",'A'+drive,dir);
            if (!FsFindPath((CHAR8 *)path,&loader) || loader.IsDirectory) continue;
            if (t->linuxEsp!=-1) { t->linuxEsp=-2; return; }
            t->linuxEsp=i;
            strcpy(t->grubPath,path);
            snprintf(t->backupPath,sizeof t->backupPath,"%c:/EFI/%s/E64GRUB.EFI",'A'+drive,dir);
        }
    }
}

static void scanLinux(Target *t) {
    memset(t->ext,0,sizeof t->ext);
    t->cfg=-1;
    t->biosGrub=t->replace=0;
    t->savedGrub=t->original;
    t->grubPath[0]=t->linuxMenu[0]=0;
    findEfiGrub(t);
    if (!t->gpt)
        for (unsigned i=0;i+4<=sizeof t->original.code;i++)
            if (!memcmp(t->original.code+i,"GRUB",4)) t->biosGrub=1;
    for (int i=0;i<t->slots;i++) {
        Part a=t->parts[i];
        if (!t->gpt && a.type==0xef && a.count==ESP_SIZE &&
            !memcmp(t->original.code+432,"EFI64BL1",8)) {
            Mbr copy;
            if (DiskReadSectors(t->disk,a.start+48,1,&copy) && copy.magic==0xaa55 &&
                !memcmp(copy.signature,t->original.signature,6)) {
                for (unsigned j=0;j+4<=sizeof copy.code;j++)
                    if (!memcmp(copy.code+j,"GRUB",4)) {
                        t->savedGrub=copy;
                        t->biosGrub=1;
                    }
            }
        }
        if (a.type!=(t->gpt ? 1 : 0x83) || a.count<8) continue;
        if (t->gpt && (t->entries[i].Attributes & (1ULL<<60))) continue;
        int grub=0;
        t->ext[i]=LinuxProbe(t->disk,a.start,a.count,&grub);
        if (grub) t->cfg=t->cfg==-1 ? i : -2;
        LinuxDiscard();
        if (t->ext[i]) FsSerialPrintf("Setup: slot %d ext%d GRUB %d\n",i+1,t->ext[i],grub);
    }
}

static int retained(Target *t, int i) {
    return t->parts[i].type && t->before[i].type==t->parts[i].type &&
           t->before[i].start==t->parts[i].start;
}

static void resizeLinux(Target *t, int s) {
    if (!t->ext[s] || !retained(t,s)) {
        notice("Select an existing plain Linux ext2, ext3 or ext4 partition.");
        return;
    }
    Part *p=t->parts+s;
    unsigned end=t->end;
    for (int j=0;j<t->slots;j++) {
        Part b=t->before[j], a=t->parts[j];
        if (a.type && a.start>p->start && a.start<end) end=a.start;
        if (b.type && b.start>p->start && b.start<end) end=b.start;
    }
    char label[68],buf[12],*tail;
    unsigned max=(end-p->start)/MIB;
    snprintf(label,sizeof label,"ext%d size in MiB (16-%u, e2fsck -f required): ",t->ext[s],max);
    if (!prompt(label,buf,10)) return;
    unsigned long n=strtoul(buf,&tail,10);
    if (*tail || n<16 || n>max) notice("Invalid size or not enough adjacent free space.");
    else p->count=n*MIB;
}

static int chooseGrub(Target *t) {
    if (!t->biosGrub && !*t->grubPath && t->cfg==-1) return 1;
    if (t->linuxEsp>=0) {
        char config[32];
        FsDirEntry f;
        snprintf(config,sizeof config,"%c:/E64BOOT.CFG",*t->grubPath);
        if (FsFindPath((CHAR8 *)config,&f) && FsFindPath((CHAR8 *)t->backupPath,&f)) {
            notice("Existing Linux handoff found. Use Update to preserve both loaders.");
            return 0;
        }
    }
    page(2,"GRUB detected",14,"Y = Replace     N = Keep GRUB     Q = Cancel");
    dialogLine(2,TITLE,"Overwrite GRUB on disk %u?",t->disk);
    dialogLine(4,PANEL,"Yes   Start EFI64-DOS first. Linux starts the saved GRUB loader.");
    dialogLine(6,PANEL,"No    Keep GRUB and append EFI64-DOS to Linux grub.cfg.");
    dialogLine(8,WARNING,"Back up Linux first. Regenerating grub.cfg may remove the entry.");
    int c=key();
    if (c!='y' && c!='n') return 0;
    t->replace=c=='y';
    if ((!t->gpt && !t->biosGrub) || t->linuxEsp==-2 || (t->linuxEsp>=0 && !retained(t,t->linuxEsp)) ||
        t->cfg==-2 || (t->cfg>=0 && !retained(t,t->cfg)) ||
        (!t->replace && t->cfg<0) || (t->replace && !(t->gpt ? *t->grubPath : t->biosGrub))) {
        notice("Cannot safely identify the Linux loader or config. Plan cancelled.");
        return 0;
    }
    if (t->replace && t->gpt) {
        FsDirEntry file;
        UINT32 unit,total,available;
        if (!FsFindPath((CHAR8 *)t->grubPath,&file) || file.FileSize<64 ||
            file.FileSize>16*1024*1024 || !FsGetSpace(t->grubPath[0]-'A',&unit,&total,&available) ||
            (UINT64)unit*512*available<file.FileSize+1024*1024) {
            notice("Cannot reserve enough space for the GRUB backup on the ESP.");
            return 0;
        }
        char path[32];
        snprintf(path,sizeof path,"%c:/E64BOOT.CFG",*t->grubPath);
        if (FsFindPath((CHAR8 *)path,&file) || FsFindPath((CHAR8 *)t->backupPath,&file)) {
            notice("GRUB backup or E64BOOT.CFG already exists. Plan cancelled.");
            return 0;
        }
    }
    return 1;
}

static int stageLinux(Target *t) {
    char entry[320];
    // FAT volume serial used by GRUB search, independent of disk ordering.
    unsigned id=crc32(0,(Bytef *)t->serial,strlen(t->serial));
    id=crc32(id,(Bytef *)&t->parts[t->esp].start,4);
    id=crc32(id,t->gpt ? t->header.DiskGuid : t->original.signature,t->gpt ? 16 : 6);
    t->fatId=id;
    snprintf(entry,sizeof entry,
        "\nmenuentry 'EFI64-DOS' {\n  insmod fat\n  insmod chain\n"
        "  search --no-floppy --fs-uuid --set=root %04X-%04X\n  chainloader %s\n}\n",
        id>>16,id&65535,t->gpt ? "/EFI/BOOT/BOOTX64.EFI" : "+1");
    LinuxDiscard();
    for (int i=0;i<t->slots;i++) {
        if (!t->ext[i] || !retained(t,i)) continue;
        Part p=t->parts[i], old=t->before[i];
        const char *add=i==t->cfg && !t->replace ? entry : NULL;
        if ((add || old.count!=p.count) && !LinuxStage(t->disk,p.start,old.count,p.count,add)) {
            LinuxDiscard();
            notice("Linux check failed. Run e2fsck -f offline and check free space.");
            return 0;
        }
    }
    return 1;
}

static int partition(Target *t) {
    int s = 0, created = -1;
    for (;;) {
        page(2, "Partition Setup", 19,
             "UP/DOWN or J/K = Move     I = Use selected region     Q = Discard plan");
        table(t, s);
        dialogLine(11, TITLE, "C = Create in largest gap   D = Delete   R = Resize ext2/3/4");
        dialogLine(12, TITLE, "%s", t->existing ? "N/P = Next or previous page" : "W = Use entire disk");
        dialogLine(17, TITLE, "Largest free region   %u MiB                 No changes written", gap(t).count / MIB);
        int paired = pairedEsp(t, s);
        if (paired >= 0) {
            dialogLine(14, WARNING, "I reinstalls into EFS slot %d and reformats its ESP in slot %d.",
                     s + 1, paired + 1);
        } else {
            dialogLine(14, PANEL, "Installation splits the region into a 16 MiB ESP and EFS.");
            dialogLine(15, PANEL, "Requires 24 MiB and one additional unused slot.");
        }
        int c = key();
        if (c == 'q')
            return 0;
        if (c>=GUI_ROW+6 && c<GUI_ROW+10)
            s=s/4*4+c-GUI_ROW-6;
        if (c == 'j' || c == KEY_DOWN)
            s = (s + 1) % t->slots;
        if (c == 'k' || c == KEY_UP)
            s = (s + t->slots - 1) % t->slots;
        if (c == 'n') s = (s + 4) % t->slots;
        if (c == 'p') s = (s + t->slots - 4) % t->slots;
        if (c == 'r') { resizeLinux(t,s); continue; }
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
        if (t->ext[s] && retained(t,s)) {
            notice("Use R to resize, then C on an unused slot. D deletes Linux.");
            continue;
        }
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

// Keep the complete plan visible until the user explicitly opens the dialogs.
static int confirmWrites(Target *t,const char *effect) {
    footer("ENTER = Review warnings     Q = Cancel");
    int c=key();
    if (c!='\n' && c!='\r' && c!=KEY_ENTER) return 0;
    char target[65];
    snprintf(target,sizeof target,"Disk %u   EFS #%d   %.26s   %.14s",
             t->disk,t->efs+1,t->model,t->serial);
    for (int final=0;final<2;final++) {
        if (graphical) {
            if (!GuiSetupConfirm(final,target,effect)) return 0;
            continue;
        }
        page(4,final ? "Final Warning (2 of 2)" : "Confirm Disk Changes (1 of 2)",
             13,"Y = Select Yes     ENTER = Accept selection     N or Q = Cancel");
        dialogLine(2,TITLE,"%s",target);
        dialogLine(4,WARNING,"%s",effect);
        dialogLine(6,PANEL,"%s",final ? "No warranty. Setup may erase data or break your system."
                                      : "Back up your files before continuing.");
        dialogLine(8,TITLE,"%s",final ? "Accept this risk and write to disk now?"
                                      : "Is this the correct target?");
        int yes=0;
        for (;;) {
            dialogLine(10,FIELD,"%s",yes ? "   [ Yes ]      No" : "     Yes      [ No ]");
            c=key();
            if (c=='n' || c=='q' || c==27) return 0;
            if (c=='y') yes=1;
            if (c=='\t') yes=!yes;
            if (c=='\n' || c=='\r' || c==KEY_ENTER) {
                if (!yes) return 0;
                break;
            }
        }
    }
    return 1;
}

static int confirm(Target *t) {
    int next = 0;
    do {
        page(4, "Confirm Installation", 19, "Q = Cancel");
        table(t, -1);
        dialogLine(11, WARNING, "%s", t->replace ? "Replace GRUB and add Linux to the EFI64-DOS menu." :
            t->cfg>=0 ? "Keep GRUB and append EFI64-DOS to grub.cfg." :
            t->existing ? "Update both GPT copies."
            : t->gpt ? "WARNING: Write protective MBR, primary GPT and backup GPT."
                     : "WARNING: Replace MBR, active flags and boot sectors 1-48.");
        dialogLine(12, WARNING, "Format ESP #%d (LBA %u) and EFS #%d (LBA %u).",
                 t->esp+1, t->parts[t->esp].start, t->efs+1, t->parts[t->efs].start);
        int row = 13;
        for (; next < t->slots; ++next) {
            Part old = t->before[next];
            if (t->ext[next] && retained(t,next) && old.count!=t->parts[next].count) {
                if (row==17) break;
                dialogLine(row++,WARNING,"Resize ext%d #%d from %u to %u MiB",t->ext[next],next+1,
                           old.count/MIB,t->parts[next].count/MIB);
                continue;
            }
            if (!old.type || (next != t->esp && next != t->efs && t->parts[next].type)) continue;
            if (row == 17) break;
            dialogLine(row++, PANEL, "Remove old slot %d  LBA %u  sectors %u", next+1, old.start, old.count);
        }
        if (next < t->slots) {
            footer("ENTER = Review more removals     Any other key = Cancel");
            int c = key();
            if (c != '\n' && c != KEY_ENTER) return 0;
        }
    } while (next < t->slots);
    char effect[65];
    snprintf(effect,sizeof effect,"Rewrite %s and erase all data on ESP #%d and EFS #%d.",
             t->gpt ? "GPT" : "MBR",t->esp+1,t->efs+1);
    return confirmWrites(t,effect);
}

static void deploy(Target *t);

static void installedSetup(void);
static int maintenance(Target *t);

static void runSetup(int uefi, int features) {
    if (FsSystemDisk() == -2) {
        printf("No verified EFS installation source.\n");
        return;
    }
    InstallerActive = 1;
    SCREEN *screen = newterm("edos", stdout, stdin);
    if (!screen) {
        InstallerActive = 0;
        return;
    }
    cbreak();
    noecho();
    keypad(stdscr, TRUE);
    curs_set(0);
    if (COLS < 80 || LINES < 25) {
        endwin();
        delscreen(screen);
        InstallerActive = 0;
        ConsoleResetAnsi();
        printf("Setup requires at least 80 columns and 25 rows.\n");
        return;
    }
    if (has_colors()) {
        start_color();
        init_pair(DESKTOP, COLOR_WHITE, COLOR_BLUE);
        init_pair(PANEL, COLOR_BLACK, COLOR_WHITE);
        init_pair(TITLE, COLOR_BLUE, COLOR_WHITE);
        init_pair(FOCUS, COLOR_WHITE, COLOR_BLUE);
        init_pair(WARNING, COLOR_WHITE, COLOR_RED);
        init_pair(SHADOW, COLOR_BLACK, COLOR_BLACK);
        init_pair(FIELD, COLOR_BLACK, COLORS >= 16 ? COLOR_WHITE + 8 : COLOR_WHITE);
        init_pair(ACCENT, COLOR_YELLOW, COLOR_BLUE);
        bkgdset(' ' | COLOR_PAIR(DESKTOP));
    }
    static Target t;
    if (graphical) graphical = GuiSetupBegin();
    if (!features) FsSerialPrintf("Installer: %s Setup\n", graphical ? "Graphical" : "Text");
    if (features) installedSetup();
    while (!features) {
        int mode=graphical ? GuiSetupMode() : 'c';
        if (!mode) break;
        express=mode=='e';
        if (!selectDisk(&t)) {
            if (graphical) continue;
            break;
        }
        if (!loadTable(&t, uefi)) {
            notice("Unreadable, too small, unsupported or inconsistent table.");
            continue;
        }
        memcpy(t.before,t.parts,sizeof t.parts);
        scanLinux(&t);
        if (!maintenance(&t) && partition(&t) && chooseGrub(&t) && stageLinux(&t))
            deploy(&t);
        LinuxDiscard();
    }
    bkgdset(' ');
    attrset(A_NORMAL);
    erase();
    refresh();
    endwin();
    delscreen(screen);
    InstallerActive = 0;
    ConsoleResetAnsi();
    clearerr(stdin);
}

void RunInstaller(int uefi, int gui) {
    graphical = gui;
    runSetup(uefi, 0);
    graphical = 0;
}

void RunSetup(void) {
    runSetup(0, 1);
}

typedef PackageFile File;
enum { MENU_LIMIT = 96 };

static const char *const userlandFiles[] = {
#include "userland.inc"
};
static const char *const initFiles[] = {
#include "init_files.inc"
};
enum { INIT_COUNT = sizeof initFiles / sizeof *initFiles };
enum { USERLAND_COUNT = sizeof userlandFiles / sizeof *userlandFiles };

typedef struct {
    char full[65], login[32], host[64], encoded[160];
} Identity;

static int collectIdentity(Identity *id) {
    enum { FULL, LOGIN, HOST, PASSWORD, REPEAT, FIELDS, FIRST_ROW=5 };
    char password[128]={0},repeat[128]={0};
    struct {
        const char *label;
        char *value;
        size_t capacity;
        const char *hint;
    } fields[FIELDS]={
        {"Full name",id->full,sizeof id->full,"Enter your full name without a colon."},
        {"Login name",id->login,sizeof id->login,"Start with a lowercase letter. Use lowercase letters, digits, - or _."},
        {"Hostname",id->host,sizeof id->host,"Use letters, digits and interior hyphens. Up to 63 characters."},
        {"Password",password,sizeof password,"Choose a password of at least 8 characters."},
        {"Repeat password",repeat,sizeof repeat,"Repeat the password and press Enter to review."}
    };
    int ok=0,active=FULL;
    const char *error=NULL;
    page(4,"Your account and computer",18,"TAB / SHIFT+TAB or click = Select   ENTER = Next / Review   ESC = Cancel");
    dialogLine(2,TITLE,"Your account can use sudo to administer this computer.");
    dialogLine(3,PANEL,"Sign in with the login name. Direct root login starts locked.");
    GuiSetupForm(graphical,left+2,graphical ? FIRST_ROW : top+FIRST_ROW,INNER,FIELDS);
    KbdSecret(1);
    for (;;) {
        for (int i=0;i<FIELDS;i++) {
            size_t n=strlen(fields[i].value);
            unsigned shown=n>46 ? 46 : n;
            char visible[47];
            if (i>=PASSWORD) memset(visible,'*',shown);
            else memcpy(visible,fields[i].value+n-shown,shown);
            visible[shown]=0;
            dialogLine(FIRST_ROW+2*i,i==active ? FOCUS : FIELD," %-16s %s%s",
                       fields[i].label,visible,i==active ? "_" : "");
        }
        dialogLine(15,error ? WARNING : TITLE,"%s",error ? error : fields[active].hint);
        if (!graphical) refresh();
        int c=GuiSetupKey();
        if (c==27 || c==3) goto done;
        error=NULL;
        if (c>=GUI_ROW && c<GUI_ROW+FIELDS) active=c-GUI_ROW;
        else if (c==GUI_BACKTAB) active=(active+FIELDS-1)%FIELDS;
        else if (c=='\t') active=(active+1)%FIELDS;
        else if (c=='\n' && active<REPEAT) active++;
        else if (c=='\n' || c==GUI_SUBMIT) {
            // Validate the entire form, including fields skipped with Tab or the mouse.
            size_t len=strlen(id->host);
            if (strchr(id->full,':') || !id->full[strspn(id->full," ")]) active=FULL;
            else if (*id->login<'a' || *id->login>'z' ||
                     id->login[strspn(id->login,"abcdefghijklmnopqrstuvwxyz0123456789_-")] ||
                     !strcmp(id->login,"root")) {
                active=LOGIN;
                error="Invalid or reserved login name.";
            } else if (!len || *id->host=='-' || id->host[len-1]=='-' ||
                       id->host[strspn(id->host,"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-")])
                active=HOST;
            else if (strlen(password)<8) active=PASSWORD;
            else if (strcmp(password,repeat)) {
                active=REPEAT;
                SecureClear(repeat,sizeof repeat);
                error="Passwords do not match. Repeat the password.";
            } else break;
            if (!error) error=fields[active].hint;
        } else {
            char *value=fields[active].value;
            size_t n=strlen(value);
            if (c==8 || c==127) {
                if (n) value[n-1]=0;
            } else if (c>=32 && c<=126) {
                if (n+1<fields[active].capacity) {
                    value[n]=c;
                    value[n+1]=0;
                } else error="Field is full. Use Backspace to erase.";
            }
        }
    }
    dialogLine(15,TITLE,"Preparing the account. Please wait...");
    if (!graphical) refresh();
    unsigned char salt[32];
    if (DevRandom(salt,16)!=16) {
        // A salt is public. On CPUs without RDRAND, mix per-install timing
        // and identity for uniqueness. Never use this fallback for keys.
        struct sha256 ctx;
        uint64_t timing[]={ClockReference(),ClockUptimeMs(),__builtin_readcyclecounter()};
        sha256_init(&ctx);
        sha256_update(&ctx,timing,sizeof timing);
        sha256_update(&ctx,id,sizeof *id);
        sha256_sum(&ctx,salt);
        SecureClear(&ctx,sizeof ctx);
    }
    AccountEncode(id->encoded,password,salt);
    ok=1;
done:
    KbdSecret(0);
    SecureClear(password,sizeof password);
    SecureClear(repeat,sizeof repeat);
    return ok;
}

static int configFile(Efs *fs,const char *path,unsigned mode,const char *fmt,...) {
    char text[512],readback[512];
    va_list args;
    va_start(args,fmt);
    int n=vsnprintf(text,sizeof text,fmt,args);
    va_end(args);
    size_t got=0;
    EfsInode inode;
    int ok=n>0 && n<sizeof text && !efs_create_as(fs,path,EFS_FILE,0,0,mode) &&
        !efs_write(fs,path,0,text,n) && !efs_lstat(fs,path,&inode) &&
        !inode.uid && !inode.gid && inode.permissions==mode &&
        !efs_read(fs,path,0,readback,n,&got) && got==n && !memcmp(text,readback,n);
    SecureClear(text,sizeof text);
    SecureClear(readback,sizeof readback);
    return ok;
}

static int provision(Efs *fs,const Identity *id) {
    const char *dirs[]={"/etc","/home"};
    for (unsigned i=0;i<2;i++) {
        int rc=efs_create_as(fs,dirs[i],EFS_DIR,0,0,0755);
        EfsInode st;
        if ((rc && rc!=EFS_EXISTS) || efs_lstat(fs,dirs[i],&st) || st.mode!=EFS_DIR ||
            efs_setattr(fs,dirs[i],0,0,0755)) return 0;
    }
    char home[48];
    snprintf(home,sizeof home,"/home/%s",id->login);
    return !efs_create_as(fs,"/home/root",EFS_DIR,0,0,0700) &&
        !efs_create_as(fs,home,EFS_DIR,1000,1000,0700) &&
        configFile(fs,"/etc/hostname",0644,"%s\n",id->host) &&
        configFile(fs,"/etc/group",0644,"root:x:0:\nadmin:x:1000:%s\n",id->login) &&
        configFile(fs,"/etc/gshadow",0600,"root:!::\nadmin:!::%s\n",id->login) &&
        configFile(fs,"/etc/sudoers",0440,"Defaults pwfeedback\nDefaults lecture = once\nroot ALL=(ALL:ALL) ALL\n%%admin ALL=(ALL:ALL) ALL\n") &&
        configFile(fs,"/etc/shadow",0600,"root:!:::::::\n%s:%s::0::7:::\n",id->login,id->encoded) &&
        configFile(fs,"/etc/passwd",0644,"root:x:0:0:root:/home/root:/bin/sh.exe\n"
            "%s:x:1000:1000:%s:%s:/bin/sh.exe\n",id->login,id->full,home);
}

typedef struct {
    Identity identity;
    Efs *media;
    const char *release;
    UINT8 *esp;
    unsigned espSectors;
    File *files;
    unsigned count;
} Source;

static void progress(const char *text) {
    dialogLine(5, TITLE, "%s", text);
    if (!graphical) refresh();
    FsSerialPrintf("Installer: %s\n", text);
}

// The bar measures the current operation, not estimated time remaining.
static void meter(const char *units, unsigned done, unsigned total) {
    enum { WIDTH = INNER - 8 };
    unsigned filled = WIDTH * done / total;
    dialogLine(7, PANEL, "%s    %u of %u", units, done, total);
    if (graphical) { GuiSetupProgress(done,total); return; }
    strip(top+8, left+2, WIDTH, FIELD);
    if (filled) strip(top+8, left+2, filled, FOCUS);
    paint(TITLE);
    mvprintw(top+8, left+INNER-4, "%3u%%", 100 * done / total);
    if (!graphical) refresh();
}

// Snapshot all inputs before formatting. Only the manifest's system files
// are installed, never private files added to C: after boot.
enum { FILE_CAPACITY = MENU_LIMIT + 7 + PACKAGE_TOTAL + USERLAND_COUNT + INIT_COUNT + 2 * TREE_LIMIT };

static int addFile(Source *src, const char *path) {
    if (src->count >= FILE_CAPACITY || path[0] != '/' || strlen(path) > 253 || strchr(path, '\\') ||
        strchr(path, ':') || strstr(path, "//") || strstr(path, "/./") || strstr(path, "/../"))
        return 0;
    if (src->media) {
        EfsInode inode;
        size_t n;
        if (efs_lstat(src->media,path,&inode) || inode.mode != EFS_FILE ||
            inode.size_bytes > (src->count ? 32u<<20 : 4096)) return 0;
        File *file = &src->files[src->count++];
        strcpy(file->path,path);
        file->size = inode.size_bytes;
        file->bytes = HeapTryAlloc(file->size+1);
        if (!file->bytes) return 0;
        file->bytes[file->size] = 0;
        return !efs_read(src->media,path,0,file->bytes,file->size,&n) && n==file->size;
    }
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
    int required, selected, remote, installed;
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

static int present(Efs *fs, const char *path) {
    EfsInode inode;
    return !efs_lstat(fs, path, &inode) && inode.mode == EFS_FILE;
}

// Legacy plain paths are mandatory. The kernel must always be first.
// Use the trusted media catalog, never file names supplied by the target.
static int chooseFiles(Source *src, int features, Efs *targetFs) {
    int update = targetFs && !features;
    src->files = HeapTryAlloc(FILE_CAPACITY * sizeof(File));
    if (!src->files) return 0;
    memset(src->files,0,FILE_CAPACITY * sizeof(File));
    if (!FsFlushWrites() || !addFile(src, "/INSTALL.LST"))
        return 0;
    File *list = &src->files[0];
    char *line = (char *)list->bytes;
    if (memchr(line, 0, list->size))
        return 0;
    Item items[MENU_LIMIT];
    unsigned count = 0;
    while (*line) {
        char *path = line;
        line += strcspn(path, "\r\n");
        while (*line == '\r' || *line == '\n')
            *line++ = 0;
        if (!*path || *path == '#')
            continue;
        if (count == MENU_LIMIT)
            return 0;
        char mode = '!';
        if (strchr("!+-@", path[0]) && path[1] == ' ') {
            mode = path[0];
            path += 2;
        }
        int bundle = !strcmp(path, "Userland") || !strcmp(path,"runit");
        if ((!count && mode != '!') || (bundle ? (!count || mode != '!') : !validPath(path)))
            return 0;
        for (unsigned i = 0; i < count; i++)
            if (!strcmp(items[i].path, path))
                return 0;
        if (mode == '@' && !PackageKnown(path)) return 0;
        int installed = 0;
        if (targetFs && !bundle && mode != '@') {
            installed = present(targetFs, path);
        } else if (mode == '@') {
            char target[256] = "C:";
            FsDirEntry entry;
            const char *const *paths;
            unsigned n = PackageOutputs(path, &paths);
            installed = n != 0;
            for (unsigned j = 0; j < n && installed; ++j) {
                strcpy(target + 2, paths[j]);
                installed = targetFs ? present(targetFs, paths[j]) :
                            FsFindPath((const CHAR8 *)target, &entry) && !entry.IsDirectory;
            }
        }
        int select = targetFs ? (mode == '!' || (installed && (!update || mode != '@'))) :
                               (mode == '!' || mode == '+' || installed);
        items[count++] = (Item){path, mode == '!', select,
                                mode == '@', installed};
    }
    if (!count)
        return 0;

    int java = -1, library = -1;
    for (unsigned i = 0; i < count; ++i) {
        if (!strcmp(items[i].path, "/bin/JAVA.EXE")) java = i;
        if (!strcmp(items[i].path, "/classpath.jar")) library = i;
    }
    if (java >= 0 && library < 0) return 0;
    if (java >= 0 && !features) {
        items[java].required = items[library].required =
            items[java].required || items[library].required;
        items[java].selected = items[library].selected =
            items[java].required || items[java].selected;
    }
    int hasInit = 0, hasUserland = 0, hasSetup = 0;
    for (unsigned i = 0; i < count; ++i) {
        if (!items[i].required) continue;
        if (!strcmp(items[i].path, "runit")) hasInit=1;
        if (!strcmp(items[i].path, "Userland")) hasUserland = 1;
        if (!strcmp(items[i].path, "/usr/bin/SETUP.EXE")) hasSetup = 1;
    }
    if (!hasUserland || !hasSetup || !hasInit) return 0;
    int hasProvider=0;
    for (unsigned i=0;i<count;i++) {
        if (strcmp(items[i].path,"/bin/OPENSSL.EXE")) continue;
        if (hasProvider) return 0;
        hasProvider=items[i].required=items[i].selected=1;
    }
    if (!features && !hasProvider) {
        if (count==MENU_LIMIT) return 0;
        items[count++]=(Item){"/bin/OPENSSL.EXE",1,1,0,0};
    }
    if (features) {
        unsigned n = 0;
        for (unsigned i = 0; i < count; ++i)
            if (items[i].remote || (targetFs && !items[i].required))
                items[n++] = items[i];
        count = n;
        if (!count) {
            notice("This installation has no downloads in INSTALL.LST.");
            return -1;
        }
    }
    if (features) {
        java = library = -1;
        for (unsigned i = 0; i < count; ++i) {
            if (!strcmp(items[i].path, "/bin/JAVA.EXE")) java = i;
            if (!strcmp(items[i].path, "/classpath.jar")) library = i;
        }
        if (library < 0) java = -1;
    }
    // Explorer exposes Preferences even on systems upgraded from a build
    // that predated PREFS.EXE. Select the desktop as a unit on that upgrade.
    int server=-1,desktop=-1,prefs=-1;
    for (unsigned i=0;i<count;i++) {
        if (!strcmp(items[i].path,"/bin/GUI.EXE")) server=i;
        if (!strcmp(items[i].path,"/bin/EXPLORER.EXE")) desktop=i;
        if (!strcmp(items[i].path,"/bin/PREFS.EXE")) prefs=i;
    }
    if (!features && (server<0)!=(desktop<0)) return 0;
    int group[]={server,desktop,prefs};
    if (server>=0 && desktop>=0 && !features) {
        int required=items[server].required || items[desktop].required ||
                     (prefs>=0 && items[prefs].required);
        for (unsigned i=0;i<sizeof group/sizeof *group;i++) {
            if (group[i]<0) continue;
            items[group[i]].required=required;
            items[group[i]].selected=required || items[server].selected;
        }
    }
    int gccIndex=-1;
    int git = -1, rust = -1, cargo = -1, perl = -1, tools = -1, make = -1;
    for (unsigned i=0; i<count; i++) {
        if (!strcmp(items[i].path,"/bin/GCC.EXE")) gccIndex=i;
        if (!strcmp(items[i].path,"/usr/bin/perl.exe")) perl=i;
        if (!strcmp(items[i].path,"/usr/bin/autoreconf")) tools=i;
        if (!strcmp(items[i].path,"/bin/make.exe")) make=i;
        if (!strcmp(items[i].path,"/usr/bin/git.exe")) git=i;
        if (!strcmp(items[i].path,"/usr/bin/rustc.exe")) rust=i;
        if (!strcmp(items[i].path,"/usr/bin/cargo.exe")) cargo=i;
    }
    if (tools>=0 && (perl<0 || make<0)) return 0;
    if (cargo>=0 && (git<0 || rust<0)) return 0;
    unsigned cursor = 0, first = 0;
    while (!update && (features || !graphical || !express)) {
        page(features ? 0 : 3, features ? "Add Features" : "Select Components", 19,
             "UP/DOWN = Move    SPACE = Toggle    ENTER = Continue    Q = Cancel");
        dialogLine(2, PANEL, features ? "Select features. GCC includes GNU binutils." :
                   "Choose the files Setup should install. Required files are marked *.");
        dialogLine(3, TITLE, "     Component                                      Source");
        if (cursor<first) first=cursor;
        if (cursor>=first+11) first=cursor-10;
        for (unsigned i = first; i < count && i < first + 11; i++)
            dialogLine(4+i-first, cursor == i ? FOCUS : FIELD, " [%c] %-46.46s %s",
                 items[i].required ? '*' : items[i].selected ? 'X' : ' ',
                 (int)i==perl ? "Perl interpreter and modules (23 MiB)" :
                 (int)i==tools ? "GNU Autotools (6 MiB, selects Perl and Make)" :
                 (int)i==make ? "GNU Make" :
                 (int)i==git ? "Git (HTTPS clone and fetch, 4 MiB)" :
                 (int)i==rust ? "Rust compiler, linker and sysroot (201 MiB)" :
                 (int)i==cargo ? "Cargo (19 MiB, selects Git and rustc)" :
                 !strcmp(items[i].path,"/usr/bin/MPV.EXE") ? "MPV video player (epkg package)" :
                 !strcmp(items[i].path,"/bin/GCC.EXE") ? "GCC/G++, libgcc, libstdc++ + binutils (110M)" :
                 !strcmp(items[i].path,"/bin/LD.EXE") ? "GNU binutils (10 MiB, as, ld and tools)" :
                 !strcmp(items[i].path, "Userland") ? "Bash, GNU and native utilities (required)" : !strcmp(items[i].path,"runit") ? "Init and login services (required)" : items[i].path,
                 items[i].installed ? "On disk" : PackageBinaryFile(items[i].path) ? "GitHub binary" : items[i].remote ? "GitHub + compile" : "Setup media");
        if (graphical) GuiSetupScroll(first,count);
        dialogLine(16, TITLE, "Component %u of %u", cursor + 1, count);
        if (items[cursor].remote)
            dialogLine(17, PANEL, "Online builds need DHCP, DNS, NTP and RDRAND (QEMU -cpu max).");
        int c = key();
        if (graphical && count>11 && c>=GUI_SCROLL) {
            unsigned start=c-GUI_SCROLL;
            if (start>count-11) start=count-11;
            cursor=start+(cursor-first);
            first=start;
            continue;
        }
        if (c>=GUI_ROW+4 && c<GUI_ROW+15 && first+c-GUI_ROW-4<count) {
            cursor=first+c-GUI_ROW-4;
            c=' ';
        }
        if (c == 'q') return -1;
        if (c == '\n' || c == '\r' || c == KEY_ENTER) break;
        if ((c == 'j' || c == KEY_DOWN) && cursor + 1 < count) cursor++;
        if ((c == 'k' || c == KEY_UP) && cursor) cursor--;
        if (c == ' ' && !items[cursor].required && !(features && items[cursor].installed)) {
            items[cursor].selected = !items[cursor].selected;
            if ((int)cursor==tools && items[tools].selected)
                items[perl].selected=items[make].selected=1;
            if (tools>=0 && ((int)cursor==perl || (int)cursor==make) &&
                !items[cursor].selected && !items[tools].installed) items[tools].selected=0;
            if (cargo>=0 && (int)cursor==cargo && items[cargo].selected) {
                items[git].selected=items[rust].selected=1;
            } else if (cargo>=0 && ((int)cursor==git || (int)cursor==rust) &&
                       !items[cursor].selected && !items[cargo].installed) {
                items[cargo].selected=0;
            }
            if ((int)cursor==server || (int)cursor==desktop || (int)cursor==prefs) {
                for (unsigned i=0;i<sizeof group/sizeof *group;i++) {
                    int j=group[i];
                    if (j>=0 && !items[j].required && !(features && items[j].installed))
                        items[j].selected=items[cursor].selected;
                }
            }
            if (java >= 0 && ((int)cursor == java || (int)cursor == library)) {
                int other = (int)cursor == java ? library : java;
                if (!features || !items[other].installed) items[other].selected = items[cursor].selected;
            }
        }
    }
    page(features ? 0 : 3, "Preparing Components", 10, "Please wait while Setup prepares the selected files.");
    dialogLine(2, PANEL, "Setup is preparing the selected files in memory.");
    char selected[4097];
    size_t used = 0;
    for (unsigned i = 0; i < count; i++) {
        if (features && (!items[i].selected || items[i].installed)) continue;
        if (!items[i].selected && !items[i].remote) continue;
        if (!strcmp(items[i].path, "Userland")) {
            for (unsigned j = 0; j < USERLAND_COUNT; j++)
                if (!addFile(src, userlandFiles[j])) return 0;
        } else if (!strcmp(items[i].path,"runit")) {
            for (unsigned j=0;j<INIT_COUNT;j++)
                if (!addFile(src,initFiles[j])) return 0;
        } else if (items[i].selected && items[i].remote && !items[i].installed) {
            // GCC already carries GNU as, ld and the other standalone tools.
            if (!strcmp(items[i].path,"/bin/LD.EXE") && gccIndex>=0 &&
                items[gccIndex].selected && !items[gccIndex].installed) continue;
            File *file = &src->files[src->count];
            const char *const *outputs;
            if (src->count + PackageOutputs(items[i].path, &outputs) > FILE_CAPACITY) return 0;
            int added = PackageBuild(items[i].path, file, FILE_CAPACITY-src->count, progress);
            if (!added) return -2;
            src->count += added;
        } else if (items[i].selected && !addFile(src, items[i].path)) return 0;
        if (features) continue;
        if (!strcmp(items[i].path,"/bin/TCC.EXE") &&
            (!addFile(src,"/usr/share/SDK-LICENSE.txt") ||
             !addFile(src,"/usr/include/zlib.h") ||
             !addFile(src,"/usr/include/zconf.h") ||
             !addFile(src,"/usr/lib/pkgconfig/zlib.pc"))) return 0;
        if (!strcmp(items[i].path,"/bin/OPENSSL.EXE") &&
            (!addFile(src,"/usr/lib64/libcrypto.dynll") || !addFile(src,"/usr/lib64/libssl.dynll"))) return 0;
        int n = snprintf(selected + used, sizeof(selected) - used, "%s%s\n",
                         (!strcmp(items[i].path, "Userland") || !strcmp(items[i].path,"runit")) ? "! " : items[i].remote ? "@ " : items[i].required ? "" : "+ ", items[i].path);
        if (n < 0 || (size_t)n >= sizeof(selected) - used) return 0;
        used += n;
    }
    if (features) return src->count > 1 ? 1 : -1;
    if (src->count < 2 || strcmp(src->files[1].path, "/KERNEL.EXE")) return 0;
    UINT8 *snapshot = malloc(used + 1);
    if (!snapshot) return 0;
    memcpy(snapshot, selected, used + 1);
    free(list->bytes);
    list->bytes = snapshot;
    list->size = used;
    if (src->count >= FILE_CAPACITY) return 0;
    File *version = &src->files[src->count++];
    strcpy(version->path, VERSION_PATH);
    const char *release = src->release ? src->release : SETUP_VERSION;
    version->size = strlen(release)+1;
    version->bytes = malloc(version->size);
    if (!version->bytes) return 0;
    memcpy(version->bytes, release, version->size);
    version->bytes[version->size-1] = '\n';
    return 1;
}

// Only exact, unmodified files from known published packages may be replaced.
// This includes the original C-only compiler and the previous Git package.
static const char *oldPackage(const char *path,uint64_t size) {
    if(size==36568416 && !strcmp(path,"/bin/CC1.EXE"))
        return "5e2bc2ec463223be5be2eaae76aabfe7038c9b389f8fa7c56c09e57775714b5e";
    if(size==61016 && !strcmp(path,"/bin/GCC.EXE"))
        return "e1b1d1cfeb404ea2f7280bdd1a5eeffb64e8eb506c861fa95731af13575de3a3";
    // Previously published compiler, binutils, and Git packages.
    static const struct { const char *path; uint64_t size; const char *sha; } previous[]={
        {"/bin/C++.EXE", 65304, "5a06184cd6b593b7dde39c7838544e69d98be7f555b6908ad9b9295818229104"},
        {"/bin/CC.EXE", 65304, "5a06184cd6b593b7dde39c7838544e69d98be7f555b6908ad9b9295818229104"},
        {"/bin/CC1.EXE", 36564320, "0bad3a27a61b336b46eb12da929c299233ddfb8b3f7bfa954c3a9cc0c4b48ddf"},
        {"/bin/CC1PLUS.EXE", 38379896, "c98ee7b0d6dc3fad4573fc7bcb7e855d9036d04b3672ef7df8ebba267db506c7"},
        {"/bin/CPP.EXE", 65304, "5a06184cd6b593b7dde39c7838544e69d98be7f555b6908ad9b9295818229104"},
        {"/bin/G++.EXE", 65304, "5a06184cd6b593b7dde39c7838544e69d98be7f555b6908ad9b9295818229104"},
        {"/bin/GCC.EXE", 65304, "5a06184cd6b593b7dde39c7838544e69d98be7f555b6908ad9b9295818229104"},
        {"/bin/AR.EXE", 789336, "b51db263e8a0e29d606d52c94661a970d1cf9a9a5e40e4c03697badc350c1ff2"},
        {"/bin/AS.EXE", 1416856, "be90cfd4441a38f2fbf8bcad60209a671ece70a5054d0c25e00202600d111a33"},
        {"/bin/LD.EXE", 1331200, "38b1cd724335424c8bde7227b15742fb019ec408642de61803dfdb01051bac2c"},
        {"/bin/NM.EXE", 837248, "e0858c79fa1e562a77bafa49676822592b55cd5b49b2a0a44291b94ac4d505ed"},
        {"/bin/OBJCOPY.EXE", 944904, "4412303d9211f619abb72bf231dd7a13c746e7e7b47d924f098d846fd5167f02"},
        {"/bin/OBJDUMP.EXE", 1995928, "7be6670f5412c813fc3c0a72e9cece17e405e782be83834794d8b030464782e2"},
        {"/bin/RANLIB.EXE", 760616, "89c7efdd1556b266b24f3a2fe430143efa930131b186fe546c23f77a04d25b7d"},
        {"/bin/SIZE.EXE", 760528, "8ca3c5aecaeb8bed1b286790852539a3f763b35559813b232d9781d6d627cf26"},
        {"/bin/STRINGS.EXE", 764688, "ff78c21293e392d0112d44da2b65ed5f9456e8641b6d59126cee1ae7bcc295e8"},
        {"/bin/STRIP.EXE", 781208, "b2f2ce4841ff08e6396a3b9f7dffaa25a6a6ebaf3ba4e885acc4216d4a61cf13"},
        {"/usr/lib64/libedoscrt.a", 19732, "d8e536832336df868827360163fa2d53664b15340923ab23b005d123e600e4e8"},
        {"/usr/share/GIT-LICENSE.txt", 53986, "b7e4d1689caea118696e0a4ec153925cad7a7e891e62f1f62cacca7b934178e6"},
        {"/usr/bin/git-remote-https.exe", 70872, "aa4cee9517b48a97ec72eee6a1126f6d649e74e3c9c516187818c1fef3599754"},
        {"/usr/bin/git.exe", 3369184, "2d69749cc09d60d7a83bd61bf8a963804cf32783ec18b6da08b58634e733c7d3"},
    };
    for (unsigned i=0;i<sizeof previous/sizeof *previous;i++)
        if (size==previous[i].size && !strcmp(path,previous[i].path)) return previous[i].sha;
    return NULL;
}
static int previousPackageMatches(Efs *fs,const char *path,size_t size,const UINT8 *bytes) {
    const char *expected=oldPackage(path,size),*hex="0123456789abcdef";
    if(!expected) return 0;
    struct sha256 hash;
    uint8_t block[8192],digest[32];
    sha256_init(&hash);
    if(bytes) sha256_update(&hash,bytes,size);
    else for(size_t pos=0;pos<size;) {
        size_t n;
        if(efs_read(fs,path,pos,block,sizeof block,&n) || !n) return 0;
        sha256_update(&hash,block,n);
        pos+=n;
    }
    sha256_sum(&hash,digest);
    for(unsigned i=0;i<32;i++)
        if(expected[2*i]!=hex[digest[i]>>4] || expected[2*i+1]!=hex[digest[i]&15]) return 0;
    return 1;
}

// Publish complete downloads by rename. Preserve unrelated or modified files.
static int addFeature(const File *file) {
    CHAR8 temp[32], target[256] = "C:";
    FsDirEntry entry;
    int binary = file->tree || PackageBinaryFile(file->path);
    if (!PackageKnown(file->path) && !binary) return 0;
    strcpy((char *)target + 2, file->path);
    // Rerunning Setup on an installed OS may be the first use of rustlib.
    for (CHAR8 *slash=target+3; *slash; ++slash) {
        if (*slash!='/') continue;
        *slash=0;
        int ok=FsFindPath(target,&entry) ? entry.IsDirectory && !entry.uid && !(entry.permissions&0022) :
               FsCreateMode(target,1,&entry,0755);
        *slash='/';
        if (!ok) return 0;
    }
    if (FsFindPath(target, &entry)) {
        // A previous interruption may have left a verified package member in place.
        if (!binary) return 0;
        if (entry.IsDirectory || entry.uid || (entry.permissions&0022)) return 0;
        if (entry.FileSize!=file->size && !oldPackage(file->path,entry.FileSize)) return 0;
        UINT8 *data=HeapTryAlloc(entry.FileSize);
        if (!data) return 0;
        int readOk=FsReadFile(&entry,data,entry.FileSize)==entry.FileSize;
        int same=readOk && entry.FileSize==file->size && !memcmp(data,file->bytes,file->size);
        int upgrade=readOk && !same && previousPackageMatches(NULL,file->path,entry.FileSize,data);
        free(data);
        if (!upgrade) return same;
    }
    for (unsigned i = 0; i < 100; ++i) {
        snprintf((char *)temp, sizeof temp, "C:/SETUP%u.TMP", i);
        if (FsFindPath(temp, &entry)) continue;
        if (!FsCreateMode(temp, 0, &entry, strcmp(file->path,"/usr/lib/ld-musl-x86_64.so.1") && (!strncmp(file->path,"/usr/include/",13) || !strncmp(file->path,"/usr/lib",8) || !strncmp(file->path,"/usr/share/",11)) ? 0644 : 0755)) return 0;
        if (!FsWriteFile(&entry, file->bytes, file->size) || !FsFlushWrites() ||
            !FsRenamePath(temp, target)) {
            FsDeletePath(temp);
            FsFlushWrites();
            return 0;
        }
        return FsFlushWrites();
    }
    return 0;
}

static void addFeatures(void) {
    Source src = {0};
    page(0, "Add Features", 10, "Checking INSTALL.LST...");
    int ready = chooseFiles(&src, 1, NULL);
    PackageCleanup();
    if (ready == -2) {
        FsSerialPrintf("Installer: Network build failed\n");
        notice("Online build failed. No files added.");
    } else if (!ready) {
        notice("Cannot read the installed package list.");
    } else if (ready > 0) {
        unsigned i = 1;
        for (; i < src.count; ++i) {
            if (!addFeature(&src.files[i])) break;
            FsSerialPrintf("Installer: Added %s\n", src.files[i].path);
        }
        page(0, "Add Features", 10, "Press any key to return to the shell.");
        dialogLine(2, TITLE, "Added %u of %u selected files to C:.", i-1, src.count-1);
        if (i < src.count)
            dialogLine(4, WARNING, "Failed writing %.50s. Check free space.", src.files[i].path);
        key();
    }
    for (unsigned i = 0; i < src.count; ++i) free(src.files[i].bytes);
    free(src.files);
}

// Remove whole menu items that run the disk installer. Padding with spaces
// preserves the FAT file size and chain, including for multi-cluster plists.
static int filterMenu(char *xml, unsigned size) {
    BootMenu menu = {0};
    if (!parseConfig(xml, size, &menu)) return 0;
    if (!menu.count) return 1;
    char *key = strstr(xml, "<key>Entries</key>");
    if (!key) return 0;
    const char *cursor = key;
    if (!tag(&cursor, "<key>Entries</key>") || !tag(&cursor, "<array>")) return 0;
    unsigned kept = 0;
    for (unsigned i = 0; i < menu.count; ++i) {
        const char *begin = cursor;
        MenuEntry item = {0};
        if (!readEntry(&cursor, &item)) return 0;
        unsigned j = 0;
        while (j < item.commands.count && strcasecmp(item.commands.line[j], "install") &&
               strcasecmp(item.commands.line[j], "install-gui")) ++j;
        if (j == item.commands.count) ++kept;
        else memset((char *)begin, ' ', cursor - begin);
    }
    if (!tag(&cursor, "</array>")) return 0;
    if (!kept) memset(key, ' ', cursor - key);
    memset(&menu, 0, sizeof menu);
    return parseConfig(xml, size, &menu) && menu.count == kept;
}

static unsigned wordAt(const UINT8 *p) {
    return p[0] | ((unsigned)p[1] << 8);
}

// Work on the private ESP snapshot only. The source medium remains bootable
// with its installation option. Accept the FAT16 layout produced by the builder.
static int installedMenu(UINT8 *esp, Target *t) {
    enum { FAT = 49, ROOT = FAT + 2*128, DATA = ROOT + 32, CLUSTER = 1024 };
    if (wordAt(esp+11) != 512 || esp[13] != 2 || wordAt(esp+14) != FAT ||
        esp[16] != 2 || wordAt(esp+17) != 512 || wordAt(esp+22) != 128) return 0;
    for (UINT8 *e = esp + ROOT*512; e < esp + DATA*512 && *e; e += 32) {
        if ((e[11] & 0x18) || memcmp(e, "BLCFG~1 PLI", 11)) continue;
        UINT32 size;
        memcpy(&size, e+28, sizeof size);
        if (!size || size > CONFIG_LIMIT) return 0;
        char xml[CONFIG_LIMIT+1];
        unsigned first = wordAt(e+26);
        for (int pass = 0; pass < 2; ++pass) {
            unsigned cluster = first;
            for (unsigned off = 0; off < size; off += CLUSTER) {
                if (cluster < 2 || cluster-2 >= (wordAt(esp+19)-DATA)/2) return 0;
                UINT8 *block = esp + DATA*512 + (cluster-2)*CLUSTER;
                unsigned n = size-off < CLUSTER ? size-off : CLUSTER;
                if (pass) memcpy(block, xml+off, n);
                else memcpy(xml+off, block, n);
                cluster = wordAt(esp + FAT*512 + cluster*2);
            }
            if (cluster < 0xfff8) return 0;
            xml[size] = 0;
            if (!pass && !filterMenu(xml, size)) return 0;
            if (!pass && t->replace) {
                char guid[64]={0};
                if (t->gpt) {
                    strcpy(guid,"<string>");
                    for (int k=0;k<16;k++)
                        snprintf(guid+8+2*k,3,"%02X",t->entries[t->linuxEsp].UniqueGuid[k]);
                    strcpy(guid+40,"</string>");
                }
                int len=snprintf(t->linuxMenu,sizeof t->linuxMenu,
                    "<plist><dict><key>KernelPath</key><string>/KERNEL.EXE</string>"
                    "<key>Entries</key><array><dict><key>Title</key><string>EFI64-DOS</string></dict>"
                    "<dict><key>Title</key><string>Linux</string><key>Commands</key>"
                    "<array><string>chain-grub</string><string>%s</string>%s</array></dict></array></dict></plist>",
                    t->gpt ? t->backupPath+2 : "bios",guid);
                if (len<1 || (unsigned)len>=sizeof t->linuxMenu || (unsigned)len>size) return 0;
                memset(xml,' ',size);
                memcpy(xml,t->linuxMenu,len);
            }
        }
        return 1;
    }
    return 0;
}

static int sameDisk(Target *t);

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
    // El Torito media use a smaller FAT16 volume to leave room for EFS.
    // Both profiles reserve the same FAT and root directory sectors.
    UINT8 first[512];
    if (!FsReadEsp(0, 1, first)) return 0;
    unsigned sourceSize = wordAt(first + 19);
    UINT32 efsOffset;
    memcpy(&efsOffset, first + 450, sizeof efsOffset);
    if ((sourceSize != ESP_SIZE && sourceSize != 6 * MIB && sourceSize != 9 * MIB / 2) ||
        efsOffset != sourceSize)
        return 0;
    // The ISO ESP is only 4.5 MiB. Snapshot the real sectors and emit
    // the empty tail in chunks instead of reserving 16 MiB contiguously.
    src->espSectors = sourceSize;
    src->esp = HeapTryAlloc(sourceSize * 512);
    UINT8 *vbr = src->esp;
    if (!vbr) return 0;
    for (unsigned i = 0; i < sourceSize; i += CHUNK) {
        if (!FsReadEsp(i, CHUNK, vbr + i * 512))
            return 0;
        if ((i + CHUNK) % MIB == 0) meter("MiB read", (i+CHUNK)/MIB, sourceSize/MIB);
    }
    if (memcmp(first, vbr, 512) || memcmp(vbr + 432, "EFI64VB1", 8) ||
        memcmp(vbr + 510,
               "\x55\xaa"
               "E64S",
               6) ||
        memcmp(vbr + 446, "EFS1", 4))
        return 0;
    if (!installedMenu(vbr,t)) return 0;
    if (t->cfg>=0 && !t->replace) memcpy(vbr+39,&t->fatId,4);
    UINT16 targetSize = ESP_SIZE;
    efsOffset = ESP_SIZE;
    memcpy(vbr + 19, &targetSize, sizeof targetSize);
    memcpy(vbr + 450, &efsOffset, sizeof efsOffset);
    if (!t->gpt) {
        // The VBR and MBR share their first stage, with bytes 3..89 reserved
        // for the FAT BPB. Preserve the target disk signature and other slots.
        memcpy(t->plan.code, vbr, 432);
        memset(t->plan.code + 3, 0, 87);
        memcpy(t->plan.code + 432, "EFI64BL1", 8);
        t->plan.magic = 0xaa55;
        memcpy(t->plan.p,t->parts,sizeof t->plan.p);
        if (t->replace) {
            // Stage two lives in the new ESP. GRUB core.img keeps its LBAs.
            UINT32 stage=t->parts[t->esp].start+1;
            int found=0;
            for (int i=0;i<=416;i++)
                if (!memcmp(t->plan.code+i,"\x10\0\x30\0\0\x7e\0\0\1\0\0\0\0\0\0\0",16)) {
                    memcpy(t->plan.code+i+8,&stage,4);
                    ++found;
                }
            if (found!=1) return 0;
            memcpy(vbr+48*512,&t->savedGrub,440);
            memcpy(vbr+48*512+440,(UINT8 *)&t->plan+440,72);
        } else if (t->cfg>=0) {
            memcpy(t->plan.code,t->savedGrub.code,440);
            for (int i=0;i<4;i++) t->plan.p[i].active=retained(t,i) ? t->before[i].active : 0;
        }
    }
    UINT32 hidden = t->parts[t->esp].start;
    memcpy(vbr + 28, &hidden, 4);
    memcpy(vbr + 454, &blocks, 4);

    return sameDisk(t);
}

// Reject a changed target immediately before the first write.
static int sameDisk(Target *t) {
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

static int flush_efs(void *ctx) { return !DiskFlush(((Target *)ctx)->disk); }

static int targetWrite(void *ctx, uint64_t b, const void *data) {
    Target *t = ctx;
    Part p = t->parts[t->efs];
    return b >= p.count / 8 || !writeVerified(t, p.start + b * 8, 8, data);
}

static int systemLayout(Efs *fs) {
    static const char *const dirs[] = {"/tmp","/usr","/usr/bin","/usr/include","/usr/lib","/usr/lib64","/usr/local","/usr/local/include",
        "/usr/local/lib","/usr/local/lib64","/bin"};
    static const char *const links[] = {"/lib", "/lib64", "/include"};
    static const char *const targets[] = {"usr/lib", "usr/lib64", "usr/include"};
    EfsInode inode;
    for (unsigned i = 0; i < sizeof dirs / sizeof *dirs; ++i) {
        int rc = efs_lstat(fs, dirs[i], &inode);
        if (rc == EFS_NOTFOUND) {
            if (efs_create(fs, dirs[i], EFS_DIR)) return 0;
        } else if (rc || inode.mode != EFS_DIR) return 0;
    }
    for (unsigned i = 0; i < sizeof links / sizeof *links; ++i) {
        int rc = efs_lstat(fs, links[i], &inode);
        if (rc == EFS_NOTFOUND) {
            if (efs_symlink(fs, targets[i], links[i])) return 0;
        } else if (rc) return 0;
    }
    return 1;
}

static int populate(Efs *fs, Source *src) {
    if (!systemLayout(fs)) return 0;
    for (unsigned i = 0; i < src->count; ++i) {
        File *file = &src->files[i];
        dialogLine(5, TITLE, "Copying %.60s", file->path);
        if (!graphical) refresh();
        for (char *p = file->path + 1; *p; ++p) {
            if (*p != '/')
                continue;
            *p = 0;
            int rc = efs_create(fs, file->path, EFS_DIR);
            *p = '/';
            if (rc && rc != EFS_EXISTS)
                return 0;
        }
        int loader = !strcmp(file->path,"/usr/lib/ld-musl-x86_64.so.1");
        if ((loader ? efs_create_as(fs,file->path,EFS_FILE,0,0,0755) :
                      efs_create(fs,file->path,EFS_FILE)) ||
            efs_write(fs, file->path, 0, file->bytes, file->size))
            return 0;
        meter("Files copied", i+1, src->count);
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
            if (t->ext[i] && retained(t,i)) entries[i].LastLba=(UINT64)p.start+p.count-1;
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

static int newEspFile(const char *path,const void *data,unsigned size) {
    FsDirEntry f;
    if (FsFindPath((CHAR8 *)path,&f) || !FsCreatePath((CHAR8 *)path,0,&f) ||
        !FsWriteFile(&f,data,size) || !FsFlushWrites()) return 0;
    UINT8 *check=HeapTryAlloc(size);
    int ok=check && FsReadFile(&f,check,size)==size && !memcmp(data,check,size);
    free(check);
    return ok;
}

// Use the validated builder FAT16 layout. The original firmware boot
// path stays valid, including on machines that boot through a vendor shim.
static int replaceEfi(Target *t,Source *src) {
    UINT8 *esp=src->esp;
    UINT8 *item=esp+337*512+1024+64;
    UINT32 size;
    memcpy(&size,item+28,4);
    if (memcmp(item,"BOOTX64 EFI",11) || !size || size>512*1024) return 0;
    UINT8 *image=HeapTryAlloc(size);
    if (!image) return 0;
    unsigned cl=wordAt(item+26);
    int ok=0;
    for (unsigned n=0;n<size;n+=1024) {
        if (cl<2 || cl-2>=(src->espSectors-337)/2) goto done;
        memcpy(image+n,esp+337*512+(cl-2)*1024,size-n<1024 ? size-n : 1024);
        cl=wordAt(esp+49*512+2*cl);
    }
    if (cl<0xfff8 || size<64 || memcmp(image,"MZ",2)) goto done;
    char path[32];
    snprintf(path,sizeof path,"%c:/E64BOOT.CFG",*t->grubPath);
    FsDirEntry f;
    if (!FsFindPath((CHAR8 *)t->grubPath,&f) || !f.FileSize || f.FileSize>16*1024*1024) goto done;
    unsigned bytes=f.FileSize;
    UINT8 *old=HeapTryAlloc(bytes);
    if (!old) goto done;
    if (FsReadFile(&f,old,bytes)==bytes && bytes>=64 && !memcmp(old,"MZ",2) &&
        newEspFile(t->backupPath,old,bytes) && newEspFile(path,t->linuxMenu,strlen(t->linuxMenu)) &&
        DiskFlush(t->disk)) {
        ok=FsWriteFile(&f,image,size) && FsFlushWrites() && DiskFlush(t->disk) &&
           FsReadFile(&f,esp,size)==size && !memcmp(image,esp,size);
        if (!ok) {
            FsWriteFile(&f,old,bytes);
            FsFlushWrites();
            DiskFlush(t->disk);
        }
    }
    free(old);
done:
    free(image);
    return ok;
}

static int install(Target *t, Source *src) {
    meter("Files copied", 0, src->count);
    progress("Formatting EFS and copying system files...");
    EfsDevice dev = {t, t->parts[t->efs].count / 8, targetRead, targetWrite, NULL, flush_efs};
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
    int ok = populate(fs, src) && provision(fs,&src->identity);
    efs_unmount(fs);
    if (!ok || efs_mount(&fs, &dev))
        return 0;
    efs_unmount(fs);

    meter("MiB verified", 0, ESP_SIZE/MIB);
    progress("Writing and verifying the FAT16 EFI system partition...");
    static UINT8 zero[CHUNK * 512];
    for (UINT32 i = 0; i < ESP_SIZE; i += CHUNK) {
        UINT8 *chunk = i < src->espSectors ? src->esp + i * 512 : zero;
        if (!writeVerified(t, t->parts[t->esp].start + i, CHUNK, chunk))
            return 0;
        if ((i + CHUNK) % MIB == 0) meter("MiB verified", (i+CHUNK)/MIB, ESP_SIZE/MIB);
    }
    if (t->gpt) {
        progress("Writing and verifying backup and primary GPT...");
        return commitGpt(t) && (!t->replace || replaceEfi(t,src));
    }
    progress("Writing BIOS loader and committing the partition table...");
    return (t->replace || t->cfg>=0 || writeVerified(t, 1, 48, src->esp + 512)) && DiskFlush(t->disk) &&
           writeVerified(t, 0, 1, &t->plan) && DiskFlush(t->disk);
}

static void finish(Target *t, int ok);

static void deploy(Target *t) {
    page(3, "Checking Setup Media", 10, "Please wait while Setup checks the installation files.");
    dialogLine(2, PANEL, "Disk %u    %.40s    %.20s", t->disk, t->model, t->serial);
    progress("Checking installation files and available space...");
    Source src = {0};
    int ready = chooseFiles(&src, 0, NULL);
    PackageCleanup();
    if (ready > 0 && !collectIdentity(&src.identity)) ready=-1;
    if (ready > 0) FsSerialPrintf("Installer: Preparation complete\n");
    if (ready == -2) FsSerialPrintf("Installer: Network build failed\n");
    if (ready == -2)
        notice("Network build failed. No disk changes. Retry or deselect online packages.");
    if (ready > 0 && !confirm(t))
        ready = -1;
    if (ready > 0) {
        page(5, "Installing EFI64-DOS", 12, "Please wait. Keep the computer turned on.");
        dialogLine(2, PANEL, "Disk %u    %.40s    %.20s", t->disk, t->model, t->serial);
        dialogLine(3, PANEL, "%s    EFI system partition #%d    EFS #%d", t->gpt ? "GPT" : "MBR",
                   t->esp + 1, t->efs + 1);
    }
    if (ready <= 0 || !prepare(t, &src)) {
        SecureClear(&src.identity,sizeof src.identity);
        free(src.esp);
        for (unsigned i = 0; i < src.count; ++i)
            free(src.files[i].bytes);
        free(src.files);
        if (ready >= 0)
            notice("Source, space or target check failed. No installation writes.");
        return;
    }
    progress("Applying Linux filesystem changes...");
    // Shrink before reusing space. Grow only after committing the larger
    // partition so an interrupted installation never truncates a grown FS.
    int ok = LinuxCommit(t->disk,0) && install(t,&src) && LinuxCommit(t->disk,1);
    SecureClear(&src.identity,sizeof src.identity);
    LinuxDiscard();
    for (unsigned i=0;i<src.count;i++) free(src.files[i].bytes);
    free(src.files);
    free(src.esp);
    finish(t, ok);
}

static void restartSetup(void) {
    while (key()!='r') {}
    __asm__ volatile("cli; outb %0, $0x64" : : "a"((UINT8)0xfe));
    for (;;) __asm__ volatile("hlt");
}

static void finish(Target *t, int ok) {
    page(5, ok ? "Setup Complete" : "Setup Failed", 12, "R = Restart computer");
    progress(ok ? "Installation complete. All writes verified."
                : "Installation failed. The target may be incomplete.");
    dialogLine(2, ok ? TITLE : WARNING, "Disk %u    %.40s    %.20s", t->disk, t->model, t->serial);
    dialogLine(7, PANEL, "%s", ok ? "Remove the installation medium before booting the target."
                             : "Restart from the installation medium to try again.");
    dialogLine(9, PANEL, "Press R to restart, or power off the machine.");
    restartSetup();
}

// Maintenance uses the selected partition directly. C: is still the boot
// medium and supplies all trusted file names, executable bytes and recipes.
static Efs *openTarget(Target *t, int writable) {
    Part p = t->parts[t->efs];
    EfsDevice dev = {t, p.count / 8, targetRead, writable ? targetWrite : NULL, NULL, flush_efs};
    Efs *fs = NULL;
    if (efs_mount(&fs, &dev)) return NULL;
    efs_dos_lookup(fs);
    return fs;
}

static int identify(Efs *fs, char *version) {
    EfsInode inode;
    char buf[48];
    size_t n;
    if (!present(fs, "/KERNEL.EXE") || !present(fs, "/INSTALL.LST") ||
        !present(fs, "/bin/sh.exe") ||
        efs_read(fs, "/KERNEL.EXE", 0, buf, 2, &n) || n != 2 || memcmp(buf, "MZ", 2) ||
        efs_read(fs, "/INSTALL.LST", 0, buf, 12, &n) || n != 12 ||
        memcmp(buf, "/KERNEL.EXE", 11) || (buf[11] != '\r' && buf[11] != '\n')) return 0;
    if (!version) return 1;
    int rc = efs_lstat(fs, VERSION_PATH, &inode);
    if (rc == EFS_NOTFOUND) {
        strcpy(version, SetupLegacyVersion(fs));
        return 1;
    }
    if (rc || inode.mode != EFS_FILE || !inode.size_bytes || inode.size_bytes >= sizeof buf ||
        efs_read(fs, VERSION_PATH, 0, buf, sizeof buf, &n) || n != inode.size_bytes) return 0;
    if (buf[n-1] == '\n') --n;
    if (!n) return 0;
    for (size_t i = 0; i < n; ++i)
        if (buf[i] < 33 || buf[i] > 126) return 0;
    memcpy(version, buf, n);
    version[n] = 0;
    return 1;
}

// Refuse to traverse a link into an unrelated directory on the target.
static int ensureParents(Efs *fs, char *path) {
    for (char *p = path + 1; *p; ++p) {
        if (*p != '/') continue;
        *p = 0;
        EfsInode inode;
        int rc = efs_lstat(fs, path, &inode);
        int ok = rc == EFS_NOTFOUND ? !efs_create(fs, path, EFS_DIR) :
                 !rc && inode.mode == EFS_DIR && !inode.uid && !(inode.flags & EFS_IMMUTABLE);
        *p = '/';
        if (!ok) return 0;
    }
    return 1;
}

static int matches(Efs *fs, File *file, EfsInode *inode) {
    static unsigned char data[EFS_BLOCK_SIZE];
    if (inode->size_bytes != file->size) return 0;
    for (unsigned off = 0; off < file->size;) {
        size_t n, len = file->size - off;
        if (len > sizeof data) len = sizeof data;
        if (efs_read(fs, file->path, off, data, len, &n) || n != len) return -1;
        if (memcmp(data, file->bytes + off, len)) return 0;
        off += len;
    }
    return 1;
}

// Early Setup versions installed each applet as a copy of /bin/sh.exe.
// Retain the original bytes until all replacements have been published.
static void saveLegacyShell(Efs *fs, File *shell) {
    static const char prefix[]="/KERNEL.EXE\n! BusyBox\n";
    char buf[sizeof prefix-1];
    EfsInode node;
    size_t n;
    if (efs_read(fs,"/INSTALL.LST",0,buf,sizeof buf,&n) || n!=sizeof buf ||
        memcmp(buf,prefix,n) || efs_lstat(fs,"/bin/sh.exe",&node) ||
        node.mode!=EFS_FILE || node.uid || node.size_bytes<64 || node.size_bytes>1024*1024) return;
    shell->bytes=malloc(node.size_bytes);
    if (!shell->bytes) return;
    if (!efs_read(fs,"/bin/sh.exe",0,shell->bytes,node.size_bytes,&n) &&
        n==node.size_bytes && !memcmp(shell->bytes,"EDOS",4)) shell->size=n;
}

static void retireAliases(Efs *fs,File *shell) {
    const char *aliases[]={"/bin/busybox.exe","/bin/hush.exe"};
    EfsInode node;
    if (!shell->size || !present(fs,"/bin/bash.exe")) return;
    for (unsigned i=0;i<sizeof aliases/sizeof *aliases;i++) {
        strcpy(shell->path,aliases[i]);
        if (!efs_lstat(fs,shell->path,&node) && node.mode==EFS_FILE &&
            !node.uid && !(node.flags&EFS_IMMUTABLE) && matches(fs,shell,&node)==1) {
            int err=efs_remove(fs,shell->path);
            FsSerialPrintf("Installer: %s %s\n",err ? "Could not retire" : "Retired",shell->path);
        }
    }
}

static int applyFiles(unsigned disk, Efs *fs, Source *src, int adding) {
    // Reserve replacements before publishing any of them. Temporary names
    // must be unused. Never clean up a file left by a different operation.
    char (*staged)[24];
    int ok = 0;
    File legacy={0};
    if (!adding && !systemLayout(fs)) return 0;
    staged = HeapTryAlloc(src->count * sizeof(*staged));
    if (!staged) return 0;
    memset(staged,0,src->count * sizeof(*staged));
    for (unsigned i = adding ? 1 : 0; i < src->count; ++i) {
        File *f = &src->files[i];
        EfsInode old;
        dialogLine(5, TITLE, "Checking %.59s", f->path);
        if (!graphical) refresh();
        if (i && !validPath(f->path)) goto done;
        if (!ensureParents(fs, f->path)) goto done;
        int rc = efs_lstat(fs, f->path, &old);
        if (!rc) {
            if (old.mode != EFS_FILE) goto done;
            if (!adding && (!strcmp(f->path,"/etc/login.defs") || !strncmp(f->path, "/etc/runit/", 11) ||
                !strncmp(f->path, "/etc/systemd/", 13) ||
                !strncmp(f->path, "/etc/service/", 13) || !strcmp(f->path, "/DEMO.C"))) continue;
            if (old.uid || (old.flags & EFS_IMMUTABLE)) goto done;
            int equal = matches(fs, f, &old);
            if (equal < 0) goto done;
            if (equal) continue;
            if (adding && ((old.permissions&0022) ||
                !previousPackageMatches(fs,f->path,old.size_bytes,NULL))) goto done;
        } else if (rc != EFS_NOTFOUND) goto done;
        char temp[24];
        snprintf(temp, sizeof temp, "/SETUP-%u.NEW", i);
        if (efs_create(fs, temp, EFS_FILE)) goto done;
        strcpy(staged[i], temp);
        if (efs_write(fs, temp, 0, f->bytes, f->size)) goto done;
        if (!strcmp(f->path,"/usr/lib/ld-musl-x86_64.so.1")) {
            if (efs_setattr(fs,temp,0,0,0755)) goto done;
        } else if (!rc && (old.flags & EFS_PERMISSIONS) &&
            efs_setattr(fs, temp, old.uid, old.gid, old.permissions)) goto done;
    }
    if (!DiskFlush(disk)) goto done;
    if (!adding) saveLegacyShell(fs,&legacy);
    // The manifest, kernel and version label are the final three changes.
    for (unsigned step = 0; step < src->count; ++step) {
        unsigned i = step;
        if (!adding && step < src->count - 1)
            i = step < src->count - 3 ? step + 2 : step - (src->count - 3);
        if (!staged[i][0]) continue;
        if (efs_rename(fs, staged[i], src->files[i].path)) goto done;
        staged[i][0] = 0;
        FsSerialPrintf("Installer: %s %s\n", adding ? "Added" : "Updated", src->files[i].path);
    }
    if (!adding) retireAliases(fs,&legacy);
    ok = 1;
done:
    free(legacy.bytes);
    for (unsigned i = 0; i < src->count; ++i)
        if (staged[i][0]) efs_remove(fs, staged[i]);
    free(staged);
    return DiskFlush(disk) && ok;
}

static void maintainFiles(Target *t, Efs *fs, const char *version, int adding) {
    Source src = {0};
    page(0, adding ? "Add Components" : "Update EFI64-DOS", 12, "Checking installation media...");
    int ready = chooseFiles(&src, adding, fs);
    PackageCleanup();
    if (ready <= 0) {
        if (!ready || ready == -2) notice("Cannot prepare components. No files were written.");
        goto done;
    }
    page(0, adding ? "Confirm Additional Components" : "Confirm Update", 14, "Q = Cancel");
    dialogLine(2, TITLE, "Disk %u   EFS slot %d   %.40s", t->disk, t->efs+1, t->model);
    dialogLine(4, PANEL, "Installed   %.47s", version);
    dialogLine(5, PANEL, "Media       %s", SETUP_VERSION);
    dialogLine(7, PANEL, "%s", adding ? "Only missing files will be added." :
               "Replace system files and keep accounts, home and service settings.");
    dialogLine(8, PANEL, "Partitions and boot files on the ESP will be preserved.");
    dialogLine(10, WARNING, "Back up important files first. Do not interrupt disk writes.");
    if (!confirmWrites(t,adding ? "Add the selected files to this installation."
                                : "Replace system files on this installation.")) goto done;
    page(0, "Maintaining EFI64-DOS", 11, "Please wait while Setup checks the target.");
    if (!sameDisk(t) || pairedEsp(t, t->efs) != t->esp) {
        notice("Target disk changed. No files were written.");
        goto done;
    }
    Efs *target = openTarget(t, 1);
    char current[48];
    if (!target || !identify(target, current) || strcmp(current, version)) {
        if (target) efs_unmount(target);
        notice("Installation changed. No files were written.");
        goto done;
    }
    int ok = applyFiles(t->disk, target, &src, adding);
    efs_unmount(target);
    if (ok) {
        target = openTarget(t, 0);
        ok = target && identify(target, current) &&
             !strcmp(current, adding ? version : SETUP_VERSION);
        if (target) efs_unmount(target);
    }
    FsSerialPrintf("Installer: %s %s\n", adding ? "Components" : "Update", ok ? "complete" : "failed");
    finish(t, ok);
done:
    for (unsigned i = 0; i < src.count; ++i) free(src.files[i].bytes);
    free(src.files);
}

// Only offer maintenance for a validated, adjacent EFI64-DOS ESP/EFS pair.
// A disk with multiple installations can be browsed without editing its GPT.
static int maintenance(Target *t) {
    int slots[GPT_COUNT], count = 0;
    if (!FsFlushWrites()) {
        notice("Cannot flush disk writes. Setup cannot inspect this disk.");
        return 1;
    }
    page(0, "Checking for EFI64-DOS", 9, "Reading disk without making changes...");
    if (!graphical) refresh();
    for (int i = 0; i < t->slots; ++i) {
        if (pairedEsp(t, i) < 0) continue;
        t->efs = i;
        Efs *fs = openTarget(t, 0);
        if (fs && identify(fs, NULL)) slots[count++] = i;
        if (fs) efs_unmount(fs);
    }
    if (!count) return 0;
    int index = 0;
    for (;;) {
        t->efs = slots[index];
        t->esp = pairedEsp(t, t->efs);
        if (t->esp < 0) return 1;
        Efs *fs = openTarget(t, 0);
        char version[48];
        if (!fs || !identify(fs, version)) {
            if (fs) efs_unmount(fs);
            notice("Cannot verify the installation or its version marker.");
            return 1;
        }
        FsSerialPrintf("Installer: Detected EFI64-DOS %s on disk %u slot %d\n", version, t->disk, t->efs+1);
        page(0, "Existing EFI64-DOS Installation", 18,
             "U = Update    A = Add    R = Reinstall    P = Partitions    Q = Back");
        dialogLine(2, TITLE, "Disk %u    EFS slot %d    %.38s", t->disk, t->efs+1, t->model);
        dialogLine(4, PANEL, "Installed   %s", version);
        dialogLine(5, PANEL, "Media       %s", SETUP_VERSION);
        dialogLine(7, FIELD, " U   Update system files using this media");
        dialogLine(8, PANEL, "     Keep user data, service settings and downloaded tools.");
        dialogLine(10, FIELD, " A   Install additional components from media or GitHub");
        dialogLine(12, FIELD, " R   Full reinstall");
        dialogLine(13, WARNING, "     Erases EFS slot %d and ESP slot %d, including all user files.",
                   t->efs+1, t->esp+1);
        if (count > 1) dialogLine(15, TITLE, "N = Next installation (%d of %d)", index+1, count);
        int c = key();
        if (c == 'u' || c == 'a') maintainFiles(t, fs, version, c == 'a');
        efs_unmount(fs);
        if (c == 'p') return 0;
        if (c == 'q') return 1;
        if (c == 'n') index = (index + 1) % count;
        if (c == 'r') {
            if (!t->gpt)
                for (int j = 0; j < t->slots; ++j)
                    t->parts[j].active = j == t->esp ? 0x80 : 0;
            if (chooseGrub(t) && stageLinux(t)) deploy(t);
            return 1;
        }
    }
}

static void downloadMeter(unsigned bytes, unsigned total) {
    meter("KiB received",bytes>>10,(total+1023)>>10);
}

static void onlineUpdate(void) {
    Efs *target = FsSystemEfs();
    char current[48], check[48];
    if (!target || !FsFlushWrites() || !identify(target,current)) {
        notice("Cannot identify the running installation.");
        return;
    }
    SetupRelease release;
    page(0,"Software Update",15,"Please wait...");
    progress("Checking EFI64-DOS/system on GitHub...");
    if (!LatestRelease(&release)) {
        notice("Cannot verify GitHub release details. Check networking and retry.");
        return;
    }
    dialogLine(3,PANEL,"Installed      %s",current);
    dialogLine(5,PANEL,"Latest stable  %s",release.tag);
    FsSerialPrintf("Installer: GitHub latest %s (%u bytes)\n",release.tag,release.size);
    if (!SetupReleaseNewer(current,release.tag)) {
        notice(!strcmp(current,release.tag) ? "You already have the latest release."
                                            : "There is no newer stable release available.");
        return;
    }
    dialogLine(7,PANEL,"Download %u MiB into memory and verify SHA-256.",(release.size+1048575)>>20);
    dialogLine(9,WARNING,"Switching builds can downgrade a development or preview system.");
    footer("D = Download and review     Any other key = Back");
    if (key()!='d') return;
    page(0,"Downloading EFI64-DOS",12,"No files will be replaced until you confirm.");
    progress("Downloading installer ISO from GitHub...");
    Efs *media = DownloadRelease(&release,downloadMeter);
    if (!media) {
        notice("Download or verification failed. The installation is unchanged.");
        return;
    }
    static Source src;
    memset(&src,0,sizeof src);
    src.media=media;
    src.release=release.tag;
    int ready=identify(media,NULL) && chooseFiles(&src,0,target)==1;
    CloseRelease(media);
    src.media=NULL;
    if (!ready) {
        notice("Incompatible installer image or insufficient memory.");
        goto done;
    }
    FsSerialPrintf("Installer: Verified %s\n",release.tag);
    page(0,"Confirm Online Update",15,"Q = Cancel");
    dialogLine(2,PANEL,"Installed   %s",current);
    dialogLine(3,PANEL,"Verified    %s",release.tag);
    dialogLine(5,PANEL,"Replace system files on C: and keep home, accounts and services.");
    dialogLine(6,PANEL,"The partition table and bootloader will stay unchanged.");
    dialogLine(8,WARNING,"Close other programs and back up your files before proceeding.");
    dialogLine(10,TITLE,"A restart is required. Do not interrupt the update.");
    char typed[16];
    if (!prompt("Type 'update' and press ENTER: ",typed,15) || strcmp(typed,"update")) goto done;
    page(0,"Updating EFI64-DOS",12,"Please keep the computer turned on.");
    if (target!=FsSystemEfs() || !FsFlushWrites() || !identify(target,check) || strcmp(current,check)) {
        notice("The installation changed. Update cancelled.");
        goto done;
    }
    int ok=applyFiles(FsSystemDisk(),target,&src,0) && FsFlushWrites() &&
           identify(target,check) && !strcmp(check,release.tag);
    FsSerialPrintf("Installer: Online update %s\n",ok?"complete":"failed");
    if (!ok) {
        notice("Update failed. Check free space. Use recovery media if interrupted.");
        goto done;
    }
    page(0,"Update Complete",11,"R = Restart computer");
    dialogLine(4,PANEL,"EFI64-DOS %s is installed.",release.tag);
    dialogLine(6,TITLE,"Press R to restart.");
    restartSetup();
done:
    for (unsigned i=0;i<src.count;i++) free(src.files[i].bytes);
    free(src.files);
}

static void installedSetup(void) {
    for (;;) {
        page(0,"EFI64-DOS Maintenance",13,"U = Check for updates     A = Add features     Q = Exit");
        dialogLine(2,PANEL,"Running build   %s",SETUP_VERSION);
        dialogLine(5,FOCUS," U   Check GitHub for the latest stable release");
        dialogLine(7,FIELD," A   Add optional features");
        dialogLine(9,PANEL," Q   Return to the shell");
        int c=key();
        if (c=='a') { addFeatures(); return; }
        if (c=='u' || c=='\r' || c=='\n' || c==KEY_ENTER) onlineUpdate();
        if (c=='q' || c==27) return;
    }
}
