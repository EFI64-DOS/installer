// SPDX-License-Identifier: GPL-2.0-only
/* A bounded HTTP/1.1 client for immutable GitHub source archives only. */
#include "download.h"
#include "dev.h"
#include "user.h"
#include "ip_stack.h"
extern void FsSerialPrintf(const char *, ...);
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
    u32_t start, activity;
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
    return s->pcb && sys_now() - s->activity < 15000 && sys_now() - s->start < 120000;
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


// Only one installer runs at a time. Its synchronous child has access to
// these three bounded streams, never to arbitrary sockets or mounted files.
enum { TCP_STREAM=40, RANDOM_STREAM, DATA_STREAM };
typedef struct {
    Stream tcp;
    char request[384];
    size_t pending, used, capacity;
    uint8_t *response;
} Exchange;
static Exchange *active;

int TlsOpen(const char *path,int flags,...) {
    if (!strcmp(path,"/ipc/tcp")) return TCP_STREAM;
    if (!strcmp(path,"/ipc/random")) return RANDOM_STREAM;
    if (!strcmp(path,"/ipc/data")) return DATA_STREAM;
    return -1;
}
_READ_WRITE_RETURN_TYPE TlsRead(int fd,void *buf,size_t n) {
    if (!active || !n) return 0;
    if (fd==TCP_STREAM) return receiveBytes(&active->tcp,buf,n);
    if (fd==RANDOM_STREAM && n<=4096) return DevRandom(buf,n);
    if (fd!=DATA_STREAM || n<active->pending) return -1;
    size_t len=active->pending;
    memcpy(buf,active->request,len);
    active->pending=0;
    return len;
}
_READ_WRITE_RETURN_TYPE TlsWrite(int fd,const void *buf,size_t n) {
    if (!active || !n) return 0;
    if (fd==TCP_STREAM) return sendBytes(&active->tcp,buf,n);
    if (fd!=DATA_STREAM || n>=active->capacity-active->used) return -1;
    memcpy(active->response+active->used,buf,n);
    active->used+=n;
    return n;
}

int GithubArchive(const char *repo, const char *revision, uint8_t *data, size_t limit, size_t *length) {
    uint32_t ip;
    if (active || !limit || IpResolve(HOST,&ip)) return 0;
    Exchange x={.response=data,.capacity=limit};
    int n=snprintf(x.request,sizeof x.request,
        "GET /%s/tar.gz/%s HTTP/1.1\r\nHost: " HOST "\r\nUser-Agent: EFI64-DOS\r\nConnection: close\r\n\r\n",repo,revision);
    if (n<=0 || n>=(int)sizeof x.request) return 0;
    x.pending=n;
    ip_addr_t addr={lwip_htonl(ip)};
    Stream *s=&x.tcp;
    s->start=s->activity=sys_now();
    s->pcb=tcp_new();
    if (!s->pcb) return 0;
    int ok=0;
    tcp_arg(s->pcb,s);
    tcp_err(s->pcb,lost);
    tcp_recv(s->pcb,incoming);
    if (tcp_connect(s->pcb,&addr,443,connected)!=ERR_OK) goto done;
    while (!s->connected) if (!pump(s)) goto done;
    active=&x;
    int rc=RunTlsFilter(HOST);
    active=NULL;
    data[x.used]=0;
    ok=!rc && body(data,x.used,length);
    FsSerialPrintf("HTTPS %s service exit %d bytes %u HTTP %d\n",repo,rc,(unsigned)x.used,ok);
done:
    if (s->pcb) {
        tcp_arg(s->pcb,NULL);
        tcp_err(s->pcb,NULL);
        tcp_recv(s->pcb,NULL);
        tcp_abort(s->pcb);
    }
    if (s->incoming) pbuf_free(s->incoming);
    return ok;
}
