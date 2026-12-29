// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#include "online.h"
#include "download.h"
extern void *HeapTryAlloc(size_t);
#include <mbedtls/sha256.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#define REPO "/EFI64-DOS/system/releases/"
#define ASSET "EFI64DOS-Installer.iso"
#define CDN "release-assets.githubusercontent.com"
static const char hex[]="0123456789abcdef";

// Read only direct members of an API object. Skip nested objects, arrays
// and quoted strings (including escaped quotes in release notes).
static char *member(char *p,const char *key) {
    int depth=0;
    size_t len=strlen(key);
    for (; *p; ++p) {
        if (*p=='{' || *p=='[') ++depth;
        if ((*p=='}' || *p==']') && --depth<=0) break;
        if (*p!='"') continue;
        char *start=++p;
        while (*p && *p!='"') {
            if (*p=='\\' && p[1]) ++p;
            ++p;
        }
        if (!*p) break;
        if (depth!=1 || (size_t)(p-start)!=len || memcmp(start,key,len)) continue;
        char *v=p+1;
        v+=strspn(v," \r\n\t");
        if (*v==':') return v+1+strspn(v+1," \r\n\t");
    }
    return NULL;
}

int LatestRelease(SetupRelease *r) {
    static uint8_t json[65536];
    if (!ReleaseGet("api.github.com","/repos" REPO "latest",json,sizeof json,NULL,1)) return 0;
    char *tag=member((char *)json,"tag_name"), *assets=member((char *)json,"assets");
    if (!tag || strncmp(tag,"\"installer-",11) || !assets || *assets!='[') return 0;
    size_t n=strspn(tag+11,hex);
    if (n<7 || n>sizeof r->tag-11 || tag[11+n]!='"') return 0;
    memcpy(r->tag,tag+1,n+10);
    r->tag[n+10]=0;
    // The system release contract is a single installer ISO.
    char *obj=assets+1+strspn(assets+1," \r\n\t");
    if (*obj!='{') return 0;
    char *name=member(obj,"name"), *size=member(obj,"size"), *digest=member(obj,"digest");
    if (!name || strncmp(name,"\"" ASSET "\"",sizeof ASSET+1) || !size ||
        !digest || strncmp(digest,"\"sha256:",8) || strspn(digest+8,hex)!=64 || digest[72]!='"') return 0;
    unsigned long bytes=strtoul(size,NULL,10);
    if (bytes<1024*1024 || bytes>160*1024*1024) return 0;
    r->size=bytes;
    memcpy(r->digest,digest+8,64);
    r->digest[64]=0;
    return 1;
}

// Setup is serialized. Hash the entire response body but retain only the
// prefix containing the embedded EFI boot volume, in small heap allocations.
enum { PAGE_BYTES=65536, PAGES=544, HEADER=16384 };
static struct {
    uint8_t *pages[PAGES];
    unsigned headers, received, expected, offset;
    char head[HEADER];
    mbedtls_sha256_context sha;
    void (*progress)(unsigned,unsigned);
} iso;

static int receive(const uint8_t *p,size_t n) {
    while (!iso.received && iso.headers<HEADER && n) {
        iso.head[iso.headers++]=*p++;
        --n;
        if (iso.headers<4 || memcmp(iso.head+iso.headers-4,"\r\n\r\n",4)) continue;
        if (strncmp(iso.head,"HTTP/1.1 200 ",13)) return 0;
        iso.headers=HEADER;
    }
    if (n>iso.expected-iso.received || mbedtls_sha256_update(&iso.sha,p,n)) return 0;
    unsigned pos=iso.received, before=pos;
    iso.received+=n;
    while (n && pos<PAGES*PAGE_BYTES) {
        unsigned i=pos/PAGE_BYTES, off=pos%PAGE_BYTES;
        if (!off && !(iso.pages[i]=HeapTryAlloc(PAGE_BYTES))) return 0;
        unsigned take=n<PAGE_BYTES-off ? n : PAGE_BYTES-off;
        memcpy(iso.pages[i]+off,p,take);
        pos+=take;
        p+=take;
        n-=take;
    }
    if ((iso.received>>20)!=(before>>20) || iso.received==iso.expected) iso.progress(iso.received,iso.expected);
    return 1;
}

static int readBlock(void *ctx,uint64_t b,void *data) {
    (void)ctx;
    if (b>=PAGES*16) return -1;
    unsigned pos=iso.offset+b*4096;
    for (unsigned left=4096; left;) {
        unsigned off=pos%PAGE_BYTES, n=PAGE_BYTES-off;
        if (n>left) n=left;
        if (pos>=PAGES*PAGE_BYTES || pos+n>iso.received) return -1;
        memcpy((uint8_t *)data+4096-left,iso.pages[pos/PAGE_BYTES]+off,n);
        left-=n;
        pos+=n;
    }
    return 0;
}

static unsigned le32(const uint8_t *p) {
    uint32_t v;
    memcpy(&v,p,4);
    return v;
}

void CloseRelease(Efs *media) {
    if (media) efs_unmount(media);
    for (unsigned i=0;i<PAGES;i++) free(iso.pages[i]);
    memset(&iso,0,sizeof iso);
}

Efs *DownloadRelease(const SetupRelease *r,void (*progress)(unsigned,unsigned)) {
    static uint8_t reply[HEADER];
    char path[160];
    snprintf(path,sizeof path,REPO "download/%s/" ASSET,r->tag);
    if (!ReleaseGet("github.com",path,reply,sizeof reply,NULL,0) ||
        strncmp((char *)reply,"HTTP/1.1 302 ",13)) return NULL;
    char *line=(char *)reply;
    while ((line=strstr(line,"\r\n"))) {
        line+=2;
        if (!strncmp(line,"\r\n",2)) return NULL;
        if (!strncasecmp(line,"Location: https://" CDN "/",sizeof("Location: https://" CDN "/")-1)) break;
    }
    if (!line) return NULL;
    line+=sizeof("Location: https://" CDN)-1;
    char *end=strstr(line,"\r\n");
    if (!end) return NULL;
    *end=0;
    for (char *p=line;*p;p++) if (*p<=32 || *p>126) return NULL;

    iso.expected=r->size;
    iso.progress=progress;
    uint8_t hash[32];
    mbedtls_sha256_init(&iso.sha);
    int ok=!mbedtls_sha256_starts(&iso.sha,0) &&
        ReleaseGet(CDN,line,NULL,r->size+HEADER+1,receive,0) && iso.received==r->size &&
        !mbedtls_sha256_finish(&iso.sha,hash);
    mbedtls_sha256_free(&iso.sha);
    if (!ok) goto fail;
    for (unsigned i=0;i<32;i++)
        if (hex[hash[i]>>4]!=r->digest[2*i] || hex[hash[i]&15]!=r->digest[2*i+1]) goto fail;

    // make_boot_iso.py places the UEFI El Torito entry at catalog +96.
    uint8_t *entry=iso.pages[0]+19*2048+96;
    unsigned lba=le32(entry+8);
    if (entry[0]!=0x88 || lba>=512 || lba*2048+512>iso.received) goto fail;
    uint8_t *boot=iso.pages[lba/32]+(lba%32)*2048;
    if (memcmp(boot+432,"EFI64VB1",8) || memcmp(boot+446,"EFS1",4)) goto fail;
    unsigned sectors=le32(boot+450), blocks=le32(boot+454);
    if (sectors>65535 || !blocks || blocks>8192 || sectors+blocks*8>(entry[6]+256u*entry[7])) goto fail;
    iso.offset=lba*2048+sectors*512;
    if (iso.offset+blocks*4096>iso.received || iso.offset+blocks*4096>PAGES*PAGE_BYTES) goto fail;
    EfsDevice dev={NULL,blocks,readBlock,NULL,NULL};
    Efs *fs=NULL;
    if (efs_mount(&fs,&dev)) goto fail;
    efs_dos_lookup(fs);
    return fs;
fail:
    CloseRelease(NULL);
    return NULL;
}
