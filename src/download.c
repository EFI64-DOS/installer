// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
/* TLS transport shared by Setup and the userland request API. */
#include "download.h"
#include "dev.h"
#include "fs.h"
#include "heap.h"
#include "clock.h"
#include "ntp.h"
#include <errno.h>
#include "user.h"
#include "ip_stack.h"
#include "lwip/tcp.h"
#include "lwip/sys.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define HOST "codeload.github.com"

typedef struct {
    struct tcp_pcb *pcb;
    struct pbuf *incoming;
    unsigned offset;
    int connected, closed;
    u32_t start, activity, timeout;
} Stream;

static void lost(void *arg, err_t err) {
    (void)err;
    ((Stream *)arg)->pcb = NULL;
}

static err_t connected(void *arg, struct tcp_pcb *pcb, err_t err) {
    (void)pcb;
    ((Stream *)arg)->connected = err == ERR_OK;
    return err;
}

static err_t incoming(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err) {
    (void)pcb;
    (void)err;
    Stream *s = arg;
    if (!p) s->closed = 1;
    else if (s->incoming) pbuf_cat(s->incoming, p);
    else s->incoming = p;
    return ERR_OK;
}

static int pump(Stream *s) {
    IpPoll();
    return s->pcb && sys_now() - s->activity < 15000 && sys_now() - s->start < s->timeout;
}

static int receiveBytes(void *arg, unsigned char *data, size_t length) {
    Stream *s = arg;
    while (!s->incoming) {
        if (s->closed) return 0;
        if (!pump(s)) return -1;
    }
    size_t n = s->incoming->tot_len - s->offset;
    if (n > length) n = length;
    if (pbuf_copy_partial(s->incoming, data, n, s->offset) != n) return -1;
    s->offset += n;
    if (s->offset == s->incoming->tot_len) {
        pbuf_free(s->incoming);
        s->incoming = NULL;
        s->offset = 0;
    }
    if (s->pcb) tcp_recved(s->pcb, n);
    s->activity = sys_now();
    return (int)n;
}

static int sendBytes(void *arg, const unsigned char *data, size_t length) {
    Stream *s = arg;
    while (pump(s)) {
        size_t n = tcp_sndbuf(s->pcb);
        if (!n) continue;
        if (n > length) n = length;
        err_t rc = tcp_write(s->pcb, data, n, TCP_WRITE_FLAG_COPY);
        if (rc == ERR_MEM) continue;
        if (rc != ERR_OK || tcp_output(s->pcb) != ERR_OK) return -1;
        s->activity = sys_now();
        return (int)n;
    }
    return -1;
}

static int body(uint8_t *buf, size_t len, size_t *size) {
    char *text = (char *)buf, *head = strstr(text, "\r\n\r\n");
    if (!head || strncmp(text, "HTTP/1.1 200 ", 13)) return 0;
    *head = 0;
    int chunked = 0;
    size_t expected = 0;
    for (char *line = text; line;) {
        char *next = strstr(line, "\r\n");
        if (next) { *next = 0; next += 2; }
        if (!strcasecmp(line, "Transfer-Encoding: chunked")) chunked = 1;
        if (!strncasecmp(line, "Content-Length:", 15)) expected = strtoul(line + 15, NULL, 10);
        line = next;
    }
    uint8_t *p = (uint8_t *)head + 4, *end = buf + len;
    *size = 0;
    if (!chunked) {
        if (!expected || expected != (size_t)(end - p)) return 0;
        memmove(buf, p, expected);
        *size = expected;
        return 1;
    }
    while (p < end) {
        char *tail;
        unsigned long n = strtoul((char *)p, &tail, 16);
        if (tail == (char *)p || end - (uint8_t *)tail < 2 || memcmp(tail,"\r\n",2)) return 0;
        p = (uint8_t *)tail + 2;
        if (end - p < 2 || n > (size_t)(end - p - 2) || memcmp(p + n, "\r\n", 2)) return 0;
        if (!n) return *size != 0;
        memmove(buf + *size, p, n);
        *size += n;
        p += n + 2;
    }
    return 0;
}


// Only one exchange runs at a time. Its synchronous child has access to
// these three bounded streams, never to arbitrary sockets or mounted files.
enum { TCP_STREAM=40, RANDOM_STREAM, CA_STREAM };
typedef struct {
    Stream tcp;
    uint8_t *roots;
    size_t rootsSize, rootsPos;
    char request[2048];
    void *payload;
    int overflow;
    size_t pending, used, capacity;
    uint8_t *response;
    int (*consume)(const uint8_t *,size_t);
} Exchange;
static Exchange *active;

int TlsOpen(const char *path,int flags,...) {
    if (!strcmp(path,"/ipc/tcp")) return TCP_STREAM;
    if (!strcmp(path,"/ipc/random")) return RANDOM_STREAM;
    if (!strcmp(path,"/ipc/ca")) return CA_STREAM;
    return -1;
}
_READ_WRITE_RETURN_TYPE TlsRead(int fd,void *buf,size_t n) {
    if (!active || !n) return 0;
    if (fd==CA_STREAM) {
        size_t left=active->rootsSize-active->rootsPos;
        if (n>left) n=left;
        memcpy(buf,active->roots+active->rootsPos,n);
        active->rootsPos+=n;
        return n;
    }
    if (fd==TCP_STREAM) return receiveBytes(&active->tcp,buf,n);
    if (fd==RANDOM_STREAM && n<=4096) return DevRandom(buf,n);
    return -1;
}
_READ_WRITE_RETURN_TYPE TlsWrite(int fd,const void *buf,size_t n) {
    if (!active || !n) return 0;
    if (fd==TCP_STREAM) return sendBytes(&active->tcp,buf,n);
    return -1;
}

static int responseBytes(const void *buf,size_t n) {
    if (!active || active->overflow) return 0;
    if (n>active->capacity-active->used ||
        (active->consume && !active->consume(buf,n))) {
        active->overflow=1;
        return 0;
    }
    if (!active->consume) memcpy(active->response+active->used,buf,n);
    active->used+=n;
    return 1;
}

int TlsSocketPair(UserFd *files) {
    if (!active || !active->pending) return -1;
    int fd=FdUnixPair(files,active->payload ? active->payload : active->request,active->pending,responseBytes);
    if (fd>=0) active->pending=0;
    return fd;
}

static int busy;
int TlsBusy(void) { return busy; }

static int transfer(Exchange *x,const char *host,uint16_t port,
                    const char *path,const uint8_t *image,size_t size) {
    uint32_t ip;
    if (IpResolve(host,&ip)) return -EHOSTUNREACH;
    ip_addr_t addr={lwip_htonl(ip)};
    Stream *s=&x->tcp;
    s->timeout=x->consume || x->capacity > (32u<<20) ? 600000 : 120000;
    s->start=s->activity=sys_now();
    s->pcb=tcp_new();
    if (!s->pcb) return -ENOMEM;
    int result=-ECONNREFUSED;
    tcp_arg(s->pcb,s);
    tcp_err(s->pcb,lost);
    tcp_recv(s->pcb,incoming);
    if (tcp_connect(s->pcb,&addr,port,connected)!=ERR_OK) goto done;
    while (!s->connected) if (!pump(s)) goto done;
    // Give the isolated filter a fixed, read-only snapshot of the system trust store.
    FsDirEntry bundle;
    result=-EACCES;
    if (!FsFindPath((const CHAR8 *)"C:/etc/ssl/certs/ca-certificates.crt",&bundle) ||
        bundle.IsDirectory || bundle.uid || (bundle.permissions&0022) ||
        !bundle.FileSize || bundle.FileSize>512*1024) goto done;
    x->rootsSize=bundle.FileSize;
    x->rootsPos=0;
    x->roots=HeapTryAlloc(x->rootsSize);
    if (!x->roots) { result=-ENOMEM; goto done; }
    if (FsReadFile(&bundle,x->roots,x->rootsSize)!=x->rootsSize) {
        free(x->roots);
        goto done;
    }
    active=x;
    int rc;
#ifdef EDOS_DIRECT_BOOT
    rc=RunTlsFilter(host,path,image,size);
#else
    rc=image ? RunTlsFilter(host,path,image,size) : SetupTlsFilter(host);
#endif
    active=NULL;
    free(x->roots);
    FsSerialPrintf("TLS service exit %d bytes %u\n",rc,(unsigned)x->used);
    result=x->overflow ? -EMSGSIZE : rc==9 ? -EACCES : (rc || x->pending) ? -EIO : (int)x->used;
done:
    if (s->pcb) {
        tcp_arg(s->pcb,NULL);
        tcp_err(s->pcb,NULL);
        tcp_recv(s->pcb,NULL);
        tcp_abort(s->pcb);
    }
    if (s->incoming) pbuf_free(s->incoming);
    return result;
}

// Accept DNS names only. An IP literal needs a different certificate check.
static int validName(const char *s) {
    unsigned label=0,letters=0;
    for (;*s;s++) {
        if (*s=='.') {
            if (!label || s[-1]=='-') return 0;
            label=0;
            continue;
        }
        if ((*s>='a' && *s<='z') || (*s>='A' && *s<='Z')) letters++;
        else if (*s=='-' ? !label : (*s<'0' || *s>'9')) return 0;
        if (++label>63) return 0;
    }
    return letters && label && s[-1]!='-';
}

static int client(const char *host,uint16_t port,const void *request,size_t length,
                  void *response,size_t capacity,int (*consume)(const uint8_t *,size_t)) {
    if (!validName(host) || length>OS_TLS_MAX_REQUEST) return -EINVAL;
    if (busy) return -EBUSY;
    busy=1;
    Exchange x={.response=response,.capacity=capacity,.pending=length,.consume=consume};
    x.payload=HeapTryAlloc(length);
    if (!x.payload) { busy=0; return -ENOMEM; }
    memcpy(x.payload,request,length);
    FsDirEntry file;
    const char *path="C:/bin/OPENSSL.EXE";
    int rc=-ENOENT;
    if (!FsFindPath((const CHAR8 *)path,&file)) goto done;
    rc=-EACCES;
    if (file.IsDirectory || file.uid || (file.permissions&0022) ||
        file.FileSize<64 || file.FileSize>(4u<<20)) goto done;
    uint8_t *image=HeapTryAlloc(file.FileSize);
    if (!image) { rc=-ENOMEM; goto done; }
    rc=-EIO;
    if (FsReadFile(&file,image,file.FileSize)==file.FileSize) {
        uint64_t sample;
        rc=0;
        if (!ClockHasTimeSample()) {
            static int triedNtp;
            if (!triedNtp) {
                int adapter=IpActive();
                triedNtp=1;
                rc=NtpQueryHost(adapter<0 ? 0 : adapter,"pool.ntp.org",&sample);
                if (!rc) ClockSetRealtime(sample);
            }
            // A plausible motherboard RTC is enough to validate HTTPS
            // certificates when the NTP pool is temporarily unreachable.
            if (!ClockHasTimeSample()) {
                uint64_t rtc=ClockReference();
                rc=rtc>=1609459200ull && rtc<4102444800ull ? 0 : -ENODATA;
            }
        }
        if (!rc) rc=transfer(&x,host,port,path,image,file.FileSize);
    }
    free(image);
done:
    free(x.payload);
    busy=0;
    return rc;
}

int TlsClient(const char *host,uint16_t port,const void *request,size_t length,
              void *response,size_t capacity) {
    return client(host,port,request,length,response,capacity,NULL);
}

#ifndef EDOS_DIRECT_BOOT
int ReleaseGet(const char *host,const char *path,uint8_t *buf,size_t limit,
               int (*consume)(const uint8_t *,size_t),int json) {
    char request[2048];
    int n=snprintf(request,sizeof request,
        "GET %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: EFI64-DOS-Setup\r\n"
        "Accept-Encoding: identity\r\nConnection: close\r\n\r\n",path,host);
    if (n<=0 || n>=(int)sizeof request) return 0;
    int rc=client(host,443,request,n,buf,limit-1,consume);
    if (rc<=0) {
        FsSerialPrintf("Setup: HTTPS %s failed (%d)\n",host,rc);
        return 0;
    }
    if (consume) return 1;
    buf[rc]=0;
    size_t len;
    if (json) {
        if (!body(buf,rc,&len)) return 0;
        buf[len]=0;
    }
    return 1;
}

int GithubArchive(const char *repo, const char *revision, uint8_t *data, size_t limit, size_t *length) {
    if (busy || !limit) return 0;
    Exchange x={.response=data,.capacity=limit-1};
    int n=snprintf(x.request,sizeof x.request,
        "GET /%s/tar.gz/%s HTTP/1.1\r\nHost: " HOST "\r\nUser-Agent: EFI64-DOS\r\nConnection: close\r\n\r\n",repo,revision);
    if (n<=0 || n>=(int)sizeof x.request) return 0;
    x.pending=n;
    busy=1;
    int rc=transfer(&x,HOST,443,NULL,NULL,0);
    busy=0;
    data[x.used]=0;
    return rc>0 && body(data,x.used,length);
}

#endif
