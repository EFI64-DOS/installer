// SPDX-License-Identifier: GPL-2.0-only
/* A bounded HTTP/1.1 client for immutable GitHub source archives only. */
#include "download.h"
#include "trust.h"
#include "ip_stack.h"
extern void FsSerialPrintf(const char *, ...);
#include "lwip/tcp.h"
#include "lwip/sys.h"
#include "mbedtls/ssl.h"
#include "mbedtls/ctr_drbg.h"
#include "mbedtls/platform_time.h"
#include <cpuid.h>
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

mbedtls_ms_time_t mbedtls_ms_time(void) { return sys_now(); }

static int entropy(void *ctx, unsigned char *out, size_t length) {
    (void)ctx;
    unsigned a,b,c,d;
    if (!__get_cpuid(1, &a, &b, &c, &d) || !(c & (1u << 30))) return -1;
    while (length) {
        uint64_t word;
        unsigned char ok;
        for (int i = 0; i < 10; i++) {
            __asm__ volatile("rdrand %0; setc %1" : "=r"(word), "=qm"(ok) :: "cc");
            if (ok) break;
        }
        if (!ok) return -1;
        size_t n = length < sizeof(word) ? length : sizeof(word);
        memcpy(out, &word, n);
        out += n;
        length -= n;
    }
    return 0;
}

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
        if (!pump(s)) return MBEDTLS_ERR_SSL_TIMEOUT;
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
    return MBEDTLS_ERR_SSL_TIMEOUT;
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

int GithubArchive(const char *repo, const char *revision, uint8_t *data, size_t limit, size_t *length) {
    uint32_t ip;
    if (IpResolve(HOST, &ip)) return 0;
    ip_addr_t addr = {lwip_htonl(ip)};
    Stream s = { .start = sys_now(), .activity = sys_now() };
    mbedtls_x509_crt roots;
    mbedtls_ssl_config cfg;
    mbedtls_ssl_context ssl;
    mbedtls_ctr_drbg_context rng;
    mbedtls_x509_crt_init(&roots);
    mbedtls_ssl_init(&ssl);
    mbedtls_ssl_config_init(&cfg);
    mbedtls_ctr_drbg_init(&rng);
    int ok = 0, rc = 0;
#define CHECK(call) do { rc = (call); if (rc) { FsSerialPrintf("HTTPS line %d error %x\n", __LINE__, -rc); goto done; } } while (0)
    CHECK(mbedtls_ctr_drbg_seed(&rng, entropy, NULL, NULL, 0));
    CHECK(mbedtls_x509_crt_parse_der(&roots, isrg_x1, sizeof(isrg_x1)));
    CHECK(mbedtls_x509_crt_parse_der(&roots, isrg_x2, sizeof(isrg_x2)));
    CHECK(mbedtls_ssl_config_defaults(&cfg, MBEDTLS_SSL_IS_CLIENT,
                                      MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT));
    mbedtls_ssl_conf_authmode(&cfg, MBEDTLS_SSL_VERIFY_REQUIRED);
    mbedtls_ssl_conf_ca_chain(&cfg, &roots, NULL);
    mbedtls_ssl_conf_rng(&cfg, mbedtls_ctr_drbg_random, &rng);
    CHECK(mbedtls_ssl_setup(&ssl, &cfg));
    CHECK(mbedtls_ssl_set_hostname(&ssl, HOST));
    s.pcb = tcp_new();
    if (!s.pcb) goto done;
    tcp_arg(s.pcb, &s);
    tcp_err(s.pcb, lost);
    tcp_recv(s.pcb, incoming);
    CHECK(tcp_connect(s.pcb, &addr, 443, connected));
    while (!s.connected) if (!pump(&s)) goto done;
    mbedtls_ssl_set_bio(&ssl, &s, sendBytes, receiveBytes, NULL);
    CHECK(mbedtls_ssl_handshake(&ssl));
    if (mbedtls_ssl_get_verify_result(&ssl)) goto done;
    char request[384];
    int n = snprintf(request, sizeof(request),
        "GET /%s/tar.gz/%s HTTP/1.1\r\nHost: " HOST "\r\nUser-Agent: EFI64-DOS\r\nConnection: close\r\n\r\n", repo, revision);
    if (n <= 0 || n >= (int)sizeof(request) ||
        mbedtls_ssl_write(&ssl, (unsigned char *)request, n) != n) goto done;
    size_t used = 0;
    while (used < limit - 1) {
        rc = mbedtls_ssl_read(&ssl, data + used, limit - used - 1);
        if (!rc || rc == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) break;
        if (rc < 0) goto done;
        used += rc;
    }
    data[used] = 0;
    ok = body(data, used, length);
done:
    FsSerialPrintf("HTTPS %s status %d rc %x verify %x\n", repo, ok, ok ? 0 : -rc,
                   ssl.MBEDTLS_PRIVATE(conf) ? mbedtls_ssl_get_verify_result(&ssl) : 0);
    if (s.pcb) {
        tcp_arg(s.pcb, NULL);
        tcp_err(s.pcb, NULL);
        tcp_recv(s.pcb, NULL);
        tcp_abort(s.pcb);
    }
    if (s.incoming) pbuf_free(s.incoming);
    mbedtls_ssl_free(&ssl);
    mbedtls_ssl_config_free(&cfg);
    mbedtls_x509_crt_free(&roots);
    mbedtls_ctr_drbg_free(&rng);
    return ok;
}
