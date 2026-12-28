// SPDX-License-Identifier: GPL-2.0-only
/* A bounded HTTP/1.1 client for immutable GitHub source archives only. */
#include "download.h"
#include "trust.h"
#include "ip_stack.h"
extern void FsSerialPrintf(const char *, ...);
#include "lwip/tcp.h"
#include "lwip/sys.h"
#include <openssl/ssl.h>
#include <openssl/err.h>
#include <openssl/rand.h>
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

static int netRead(BIO *bio, char *buf, int len) {
    return len>0 ? receiveBytes(BIO_get_data(bio),(unsigned char *)buf,len) : 0;
}
static int netWrite(BIO *bio, const char *buf, int len) {
    return len>0 ? sendBytes(BIO_get_data(bio),(const unsigned char *)buf,len) : 0;
}
static long netCtrl(BIO *bio,int op,long num,void *arg) {
    return op==BIO_CTRL_FLUSH;
}
static int trust(SSL_CTX *ctx,const unsigned char *der,long len) {
    X509 *cert=d2i_X509(NULL,&der,len);
    if (!cert) return 0;
    int ok=X509_STORE_add_cert(SSL_CTX_get_cert_store(ctx),cert);
    X509_free(cert);
    return ok;
}

int GithubArchive(const char *repo, const char *revision, uint8_t *data, size_t limit, size_t *length) {
    uint32_t ip;
    if (IpResolve(HOST, &ip)) return 0;
    ip_addr_t addr = {lwip_htonl(ip)};
    Stream s = { .start = sys_now(), .activity = sys_now() };
    int ok=0,rc=0;
    SSL_CTX *ctx=NULL;
    SSL *ssl=NULL;
    BIO_METHOD *method=NULL;
    if (!OPENSSL_init_ssl(OPENSSL_INIT_NO_ATEXIT|OPENSSL_INIT_NO_LOAD_CONFIG,NULL)) return 0;
    ERR_clear_error();
    if (!RAND_status()) {
        FsSerialPrintf("HTTPS entropy initialization failed\n");
        goto done;
    }
    ctx=SSL_CTX_new(TLS_client_method());
    if (!ctx || !SSL_CTX_set_min_proto_version(ctx,TLS1_2_VERSION) ||
        !trust(ctx,isrg_x1,sizeof isrg_x1) || !trust(ctx,isrg_x2,sizeof isrg_x2)) goto done;
    SSL_CTX_set_verify(ctx,SSL_VERIFY_PEER,NULL);
    ssl=SSL_new(ctx);
    if (!ssl || !SSL_set_tlsext_host_name(ssl,HOST) || !SSL_set1_dnsname(ssl,HOST)) goto done;
    method=BIO_meth_new(BIO_TYPE_SOURCE_SINK|BIO_get_new_index(),"EDOS lwIP");
    if (!method || !BIO_meth_set_read(method,netRead) ||
        !BIO_meth_set_write(method,netWrite) || !BIO_meth_set_ctrl(method,netCtrl)) goto done;
    BIO *io=BIO_new(method);
    if (!io) goto done;
    BIO_set_data(io,&s);
    BIO_set_init(io,1);
    SSL_set_bio(ssl,io,io);
    s.pcb = tcp_new();
    if (!s.pcb) goto done;
    tcp_arg(s.pcb, &s);
    tcp_err(s.pcb, lost);
    tcp_recv(s.pcb, incoming);
    if (tcp_connect(s.pcb,&addr,443,connected)!=ERR_OK) goto done;
    while (!s.connected) if (!pump(&s)) goto done;
    rc=SSL_connect(ssl);
    if (rc!=1 || SSL_get_verify_result(ssl)!=X509_V_OK) goto done;
    char request[384];
    int n = snprintf(request, sizeof(request),
        "GET /%s/tar.gz/%s HTTP/1.1\r\nHost: " HOST "\r\nUser-Agent: EFI64-DOS\r\nConnection: close\r\n\r\n", repo, revision);
    if (n <= 0 || n >= (int)sizeof(request) ||
        SSL_write(ssl, request, n) != n) goto done;
    size_t used = 0;
    while (used < limit - 1) {
        rc = SSL_read(ssl, data + used, limit - used - 1);
        if (rc<=0) {
            if (SSL_get_error(ssl,rc)==SSL_ERROR_ZERO_RETURN) break;
            goto done;
        }
        used += rc;
    }
    data[used] = 0;
    ok = body(data, used, length);
done:
    FsSerialPrintf("OpenSSL HTTPS %s status %d rc %x verify %x\n", repo, ok,
                   (unsigned)ERR_peek_last_error(),ssl?(unsigned)SSL_get_verify_result(ssl):0);
    if (s.pcb) {
        tcp_arg(s.pcb, NULL);
        tcp_err(s.pcb, NULL);
        tcp_recv(s.pcb, NULL);
        tcp_abort(s.pcb);
    }
    if (s.incoming) pbuf_free(s.incoming);
    SSL_free(ssl);
    BIO_meth_free(method);
    SSL_CTX_free(ctx);
    return ok;
}
