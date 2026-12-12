// SPDX-FileCopyrightText: 2025-2026 TimeStored Ltd
// SPDX-License-Identifier: BUSL-1.1
/* q_tls — see q_tls.h.  Observables: kb/ssl.md, internal.md:350, dotz.md:215. */
#include "qlang/q_count.h"
#include "qlang/net/q_tls.h"
#include "qlang/base/q_err.h"
#include "qlang/io/q_dl.h"   /* q_dl_sym; q_dl_unavailable — a static build cannot dlopen OpenSSL */
#include "qlang/io/q_openssl.h" /* the libssl / libcrypto handles */
#include "core/timer.h"      /* ray_time_now_ms — send/handshake deadlines */
#include "table/sym.h"
#include "qlang/q_env.h"     /* q_env_bind_native — the .pq.c.tlsinfo native */
#include "lang/env.h"        /* ray_fn_unary */
#include "lang/eval.h"       /* RAY_FN_NONE */
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <errno.h>
#include <limits.h>

#ifdef RAY_OS_WINDOWS
  #define WIN32_LEAN_AND_MEAN
  #include <windows.h>
  #include <wincrypt.h>
#endif

#define TLS_VERIFY_NONE          0x00
#define TLS_VERIFY_PEER          0x01
#define TLS_VERIFY_NEED_CERT     0x02
#define TLS_FILETYPE_PEM         1
#define TLS_RECORD_HANDSHAKE     0x16   /* first byte of every ClientHello (RFC 8446) */
#define TLS_CTRL_SET_HOSTNAME    55
#define TLS_CTRL_SET_MIN_PROTO   123
#define TLS_CTRL_SET_MAX_PROTO   124
#define TLS_NAMETYPE_HOST        0
#define TLS_CTRL_MODE            33    /* SSL_set_mode is SSL_ctrl(ssl, SSL_CTRL_MODE, mode, NULL) */
#define TLS_MODE_PARTIAL_WRITE   0x3   /* ENABLE_PARTIAL_WRITE | ACCEPT_MOVING_WRITE_BUFFER */
#define TLS_ERROR_WANT_READ      2
#define TLS_ERROR_WANT_WRITE     3
#define TLS_ERROR_ZERO_RETURN    6
#define TLS_X509_V_OK            0
#define TLS_VERSION_STRING       0

typedef struct {
    void* ssl;
    int         (*OPENSSL_init_ssl)(uint64_t, const void*);
    int         (*SSL_library_init)(void);
    const void* (*TLS_client_method)(void);
    const void* (*SSLv23_client_method)(void);
    const void* (*TLS_server_method)(void);
    const void* (*SSLv23_server_method)(void);
    void*       (*SSL_CTX_new)(const void*);
    void        (*SSL_CTX_free)(void*);
    void        (*SSL_CTX_set_verify)(void*, int, void*);
    int         (*SSL_CTX_load_verify_locations)(void*, const char*, const char*);
    int         (*SSL_CTX_set_default_verify_paths)(void*);
    int         (*SSL_CTX_set_cipher_list)(void*, const char*);
    int         (*SSL_CTX_set_ciphersuites)(void*, const char*);
    long        (*SSL_CTX_ctrl)(void*, int, long, void*);
    void*       (*SSL_new)(void*);
    void        (*SSL_free)(void*);
    int         (*SSL_CTX_use_certificate_chain_file)(void*, const char*);
    int         (*SSL_CTX_use_PrivateKey_file)(void*, const char*, int);
    int         (*SSL_CTX_check_private_key)(const void*);
    int         (*SSL_set_fd)(void*, int);
    int         (*SSL_connect)(void*);
    int         (*SSL_accept)(void*);
    int         (*SSL_read)(void*, void*, int);
    int         (*SSL_write)(void*, const void*, int);
    int         (*SSL_pending)(const void*);
    int         (*SSL_get_error)(const void*, int);
    int         (*SSL_shutdown)(void*);
    long        (*SSL_get_verify_result)(const void*);
    long        (*SSL_ctrl)(void*, int, long, void*);
    int         (*SSL_set1_host)(void*, const char*);
    void*       (*SSL_get0_param)(void*);
    int         (*X509_VERIFY_PARAM_set1_host)(void*, const char*, size_t);
    int         (*X509_VERIFY_PARAM_set1_ip_asc)(void*, const char*);
    const char* (*SSL_get_version)(const void*);
    const void* (*SSL_get_current_cipher)(const void*);
    const char* (*SSL_CIPHER_get_name)(const void*);
    const char* (*OpenSSL_version)(int);
    const char* (*SSLeay_version)(int);
    const char* (*X509_get_default_cert_dir)(void);
    const char* (*X509_get_default_cert_file)(void);
    /* peer-certificate readback for `.z.e`'s CERT (ref/dotz.md:215) */
    void*       (*SSL_get1_peer_certificate)(const void*);
    void*       (*SSL_get_peer_certificate)(const void*);
    void        (*X509_free)(void*);
    void*       (*X509_get_subject_name)(const void*);
    void*       (*X509_get_issuer_name)(const void*);
    char*       (*X509_NAME_oneline)(const void*, char*, int);
    void*       (*X509_get_serialNumber)(void*);
    const void* (*X509_get0_notBefore)(const void*);
    const void* (*X509_get0_notAfter)(const void*);
    int         (*ASN1_TIME_print)(void*, const void*);
    int         (*i2a_ASN1_INTEGER)(void*, const void*);
    void*       (*BIO_new)(const void*);
    const void* (*BIO_s_mem)(void);
    int         (*BIO_read)(void*, void*, int);
    int         (*BIO_free)(void*);
    void*       (*SSL_CTX_get_cert_store)(const void*);
    void*       (*d2i_X509)(void**, const unsigned char**, long);
    int         (*X509_STORE_add_cert)(void*, void*);
    const char* (*X509_verify_cert_error_string)(long);
    unsigned long (*ERR_get_error)(void);
    void        (*ERR_clear_error)(void);
    void        (*ERR_error_string_n)(unsigned long, char*, size_t);
} tls_api_t;

static tls_api_t A;
static int       g_loaded = 0;    /* 0 untried, 1 ready, -1 unavailable */

/* Via a void* slot: casting dlsym's result to a function pointer is not ISO C. */
#define SYM(h, f)  (*(void**)(&A.f) = q_dl_sym((h), #f))

static int tls_load(void) {
    if (g_loaded) return g_loaded;
    g_loaded = -1;
    memset(&A, 0, sizeof A);
    A.ssl = q_openssl_ssl();
    if (!A.ssl) return g_loaded;
    void* cr = q_openssl_crypto();

    SYM(A.ssl, OPENSSL_init_ssl);     SYM(A.ssl, SSL_library_init);
    SYM(A.ssl, TLS_client_method);    SYM(A.ssl, SSLv23_client_method);
    SYM(A.ssl, TLS_server_method);    SYM(A.ssl, SSLv23_server_method);
    SYM(A.ssl, SSL_CTX_use_certificate_chain_file);
    SYM(A.ssl, SSL_CTX_use_PrivateKey_file);
    SYM(A.ssl, SSL_CTX_check_private_key);
    SYM(A.ssl, SSL_accept);
    SYM(A.ssl, SSL_get1_peer_certificate);
    SYM(A.ssl, SSL_get_peer_certificate);
    SYM(cr,    X509_free);            SYM(cr,    X509_get_subject_name);
    SYM(cr,    X509_get_issuer_name); SYM(cr,    X509_NAME_oneline);
    SYM(cr,    X509_get_serialNumber);
    SYM(cr,    X509_get0_notBefore);  SYM(cr,    X509_get0_notAfter);
    SYM(cr,    ASN1_TIME_print);      SYM(cr,    i2a_ASN1_INTEGER);
    SYM(cr,    BIO_new);              SYM(cr,    BIO_s_mem);
    SYM(cr,    BIO_read);             SYM(cr,    BIO_free);
    SYM(A.ssl, SSL_CTX_new);          SYM(A.ssl, SSL_CTX_free);
    SYM(A.ssl, SSL_CTX_set_verify);   SYM(A.ssl, SSL_CTX_load_verify_locations);
    SYM(A.ssl, SSL_CTX_set_default_verify_paths);
    SYM(A.ssl, SSL_CTX_set_cipher_list);
    SYM(A.ssl, SSL_CTX_set_ciphersuites); SYM(A.ssl, SSL_CTX_ctrl);
    SYM(A.ssl, SSL_new);              SYM(A.ssl, SSL_free);
    SYM(A.ssl, SSL_set_fd);           SYM(A.ssl, SSL_connect);
    SYM(A.ssl, SSL_read);             SYM(A.ssl, SSL_write);
    SYM(A.ssl, SSL_pending);          SYM(A.ssl, SSL_get_error);
    SYM(A.ssl, SSL_shutdown);         SYM(A.ssl, SSL_get_verify_result);
    SYM(A.ssl, SSL_ctrl);             SYM(A.ssl, SSL_set1_host);
    SYM(A.ssl, SSL_get0_param);       SYM(cr, X509_VERIFY_PARAM_set1_host);
    SYM(cr,    X509_VERIFY_PARAM_set1_ip_asc);
    SYM(A.ssl, SSL_get_version);      SYM(A.ssl, SSL_get_current_cipher);
    SYM(A.ssl, SSL_CIPHER_get_name);  SYM(cr,    OpenSSL_version);
    SYM(cr,    SSLeay_version);
    SYM(cr,    X509_get_default_cert_dir);
    SYM(cr,    X509_get_default_cert_file);
    SYM(A.ssl, SSL_CTX_get_cert_store);
    SYM(cr,    d2i_X509);             SYM(cr,    X509_STORE_add_cert);
    SYM(cr,    X509_verify_cert_error_string);
    SYM(cr,    ERR_get_error);        SYM(cr,    ERR_clear_error);
    SYM(cr,    ERR_error_string_n);

    if (!A.SSL_CTX_new || !A.SSL_CTX_free || !A.SSL_new || !A.SSL_free ||
        !A.SSL_set_fd || !A.SSL_connect || !A.SSL_read || !A.SSL_write ||
        !A.SSL_get_error || !A.SSL_CTX_load_verify_locations ||
        !A.SSL_CTX_set_verify || !A.SSL_get_verify_result ||
        (!A.TLS_client_method && !A.SSLv23_client_method))
        return g_loaded;

    if (A.OPENSSL_init_ssl)      A.OPENSSL_init_ssl(0, NULL);
    else if (A.SSL_library_init) A.SSL_library_init();
    g_loaded = 1;
    return g_loaded;
}

/* Read once at startup (kdbx ssl.md:215); KX_ wins (kb/ssl.md:75).  -26! shows the first CFG_INFO_N (kdbx/ref/internal.md:316-326). */
enum { CFG_CERT_FILE, CFG_CA_CERT_FILE, CFG_CA_CERT_PATH, CFG_KEY_FILE,
       CFG_CIPHER_LIST, CFG_VERIFY_CLIENT, CFG_VERIFY_SERVER, CFG_INFO_N,
       CFG_CIPHERSUITES = CFG_INFO_N, CFG_MIN_PROTOCOL, CFG_MAX_PROTOCOL, CFG_N };

static const char* const CFG_NAMES[CFG_N] = {
    "SSL_CERT_FILE", "SSL_CA_CERT_FILE", "SSL_CA_CERT_PATH", "SSL_KEY_FILE",
    "SSL_CIPHER_LIST", "SSL_VERIFY_CLIENT", "SSL_VERIFY_SERVER",
    "SSL_CIPHERSUITES", "SSL_MINPROTOCOL", "SSL_MAXPROTOCOL"
};
static const char* const CFG_DEFAULTS[CFG_N] = {
    /* kb/ssl.md:150,169.  VERIFY_SERVER defaults to HOSTIP, not kdb's YES, for
     * https only (a tcps:// handle takes kdb's YES); -26! reads back this one. */
    NULL, NULL, NULL, NULL, NULL, "NO", "HOSTIP", NULL, NULL, NULL
};

static char g_cfg_kx[CFG_N][64];
static const char* g_cfg_var[CFG_N];   /* the environment variable that set k, NULL at its default */
static char* g_cfg_val[CFG_N];

void q_tls_cfg_init(void) {
    for (int k = 0; k < CFG_N; k++) {
        free(g_cfg_val[k]);
        g_cfg_val[k] = NULL;
        g_cfg_var[k] = NULL;
        snprintf(g_cfg_kx[k], sizeof g_cfg_kx[k], "KX_%s", CFG_NAMES[k]);
        const char* names[2] = { g_cfg_kx[k], CFG_NAMES[k] };
        for (int i = 0; i < 2 && !g_cfg_var[k]; i++) {
            const char* v = getenv(names[i]);
            size_t n = v ? strlen(v) : 0;
            if (n && (g_cfg_val[k] = malloc(n + 1))) {
                memcpy(g_cfg_val[k], v, n + 1);
                g_cfg_var[k] = names[i];
            }
        }
    }
}

static const char* cfg_var(int k) { return g_cfg_var[k]; }

static const char* cfg_get(int k) { return g_cfg_var[k] ? g_cfg_val[k] : CFG_DEFAULTS[k]; }

static const char* tls_version_string(void) {
    if (tls_load() != 1) return NULL;
    if (A.OpenSSL_version) return A.OpenSSL_version(TLS_VERSION_STRING);
    if (A.SSLeay_version)  return A.SSLeay_version(TLS_VERSION_STRING);
    return NULL;
}

/* The protocol values ssl.md:316-324 lists, in version order: SSLv3 is 0x300, each later one adds 1. */
static const char* const TLS_PROTOCOLS[] = { "None", "SSLv3", "TLSv1", "TLSv1.1", "TLSv1.2", "TLSv1.3" };

/* The cipher and protocol settings (ssl.md:213-328) on either side's context: the name of the one rejected, else
 * NULL.  An unset one leaves OpenSSL's default; an unlisted protocol value is rejected. */
static const char* ctx_protocol(void* ctx) {
    const char* v = cfg_get(CFG_CIPHER_LIST);
    if (v && A.SSL_CTX_set_cipher_list && A.SSL_CTX_set_cipher_list(ctx, v) != 1) return CFG_NAMES[CFG_CIPHER_LIST];
    v = cfg_get(CFG_CIPHERSUITES);
    if (v && A.SSL_CTX_set_ciphersuites && A.SSL_CTX_set_ciphersuites(ctx, v) != 1) return CFG_NAMES[CFG_CIPHERSUITES];
    for (int k = CFG_MIN_PROTOCOL; k <= CFG_MAX_PROTOCOL; k++) {
        if (!(v = cfg_get(k))) continue;
        int i = 0, n = (int)(sizeof TLS_PROTOCOLS / sizeof *TLS_PROTOCOLS);
        while (i < n && strcmp(v, TLS_PROTOCOLS[i]) != 0) i++;
        if (i == n || !A.SSL_CTX_ctrl ||
            A.SSL_CTX_ctrl(ctx, k == CFG_MIN_PROTOCOL ? TLS_CTRL_SET_MIN_PROTO : TLS_CTRL_SET_MAX_PROTO,
                           i ? 0x2FF + i : 0, NULL) != 1)
            return CFG_NAMES[k];
    }
    return NULL;
}

typedef struct { void* ctx; void* ssl; ray_sock_t fd; bool client; } tls_sess_t;

static void note_failure(void* ssl, const char* stage);

/* The outbound queue's write: one SSL_write, partial by mode (set at attach).  A write that must read first (a
 * renegotiation) waits for READ readiness, never write readiness, or the drain would spin. */
static int64_t sess_send_some(void* p, const void* buf, size_t len) {
    tls_sess_t* s = (tls_sess_t*)p;
    int n = A.SSL_write(s->ssl, buf, len > 0x7fffffff ? 0x7fffffff : (int)len);
    if (n > 0) return n;
    int e = A.SSL_get_error(s->ssl, n);
    if (e == TLS_ERROR_WANT_READ) return RAY_SOCK_WANT_READ;
    errno = e == TLS_ERROR_WANT_WRITE ? EAGAIN : EIO;
    return -1;
}

/* An accepted server connection is NON-BLOCKING (it lives on the poll), so both
 * retries below are live; renegotiation is why a write can want a read.  Each
 * wait is bounded by what is LEFT of the caller's deadline, never by a fresh
 * budget per retry: a peer that stops reading must not be able to hold the poll
 * thread past the deadline its caller set. */
static int64_t sess_send(void* p, const void* buf, size_t len) {
    tls_sess_t* s = (tls_sess_t*)p;
    const uint8_t* q = (const uint8_t*)buf;
    size_t rem = len;
    int     bound    = ray_sock_io_timeout(s->fd);
    int64_t deadline = bound > 0 ? ray_time_now_ms() + bound : 0;
    while (rem > 0) {
        int64_t n = sess_send_some(p, q, rem);
        if (n > 0) { q += n; rem -= (size_t)n; continue; }
        if (n != RAY_SOCK_WANT_READ && errno != EAGAIN) return -1;
        int wait = -1;
        if (deadline) {
            int64_t left = deadline - ray_time_now_ms();
            if (left <= 0) return -1;
            wait = left > INT_MAX ? INT_MAX : (int)left;
        }
        int rr = (n == RAY_SOCK_WANT_READ) ? ray_sock_wait_readable(s->fd, wait)
                                           : ray_sock_wait_writable(s->fd, wait);
        if (rr <= 0) return -1;
    }
    return (int64_t)len;
}

static int64_t sess_recv(void* p, void* buf, size_t len) {
    tls_sess_t* s = (tls_sess_t*)p;
    int cap = len > 0x7fffffff ? 0x7fffffff : (int)len;
    int n = A.SSL_read(s->ssl, buf, cap);
    if (n > 0) return n;
    int e = A.SSL_get_error(s->ssl, n);
    /* ONLY close-notify ends the stream: a bare FIN is an injectable truncation
     * a close-framed reader would take for a whole response. */
    if (e == TLS_ERROR_ZERO_RETURN) return 0;
    /* An exhausted SSL buffer is the poll pump's EAGAIN, not a dead peer —
     * without this the first drained record would tear the connection down.
     * errno is set on BOTH arms so a caller can tell retry from fatal. */
    int retry = e == TLS_ERROR_WANT_READ || e == TLS_ERROR_WANT_WRITE;
    if (!retry && s->client) note_failure(s->ssl, "session failed");
    errno = retry ? EAGAIN : EIO;
    return -1;
}

static size_t sess_pending(void* p) {
    tls_sess_t* s = (tls_sess_t*)p;
    if (!A.SSL_pending) return 0;
    int n = A.SSL_pending(s->ssl);
    return n > 0 ? (size_t)n : 0;
}

static void sess_close(void* p) {
    tls_sess_t* s = (tls_sess_t*)p;
    if (!s) return;
    if (s->ssl) { if (A.SSL_shutdown) A.SSL_shutdown(s->ssl); A.SSL_free(s->ssl); }
    if (s->ctx) A.SSL_CTX_free(s->ctx);
    free(s);
}

#ifdef RAY_OS_WINDOWS
/* OpenSSL's default paths name nothing on a stock Windows box: its roots live in CryptoAPI. */
/* A root the store restricts away from server authentication must not come back
 * unrestricted as bare DER.  An empty usage list means all uses only when the
 * lookup says CRYPT_E_NOT_FOUND; otherwise it means none. */
static int root_serves_tls(PCCERT_CONTEXT c) {
    DWORD n = 0;
    SetLastError(0);
    if (!CertGetEnhancedKeyUsage(c, 0, NULL, &n)) return GetLastError() == (DWORD)CRYPT_E_NOT_FOUND;
    PCERT_ENHKEY_USAGE u = (PCERT_ENHKEY_USAGE)malloc(n);
    int ok = 0;
    SetLastError(0);
    if (u && CertGetEnhancedKeyUsage(c, 0, u, &n)) {
        ok = u->cUsageIdentifier == 0 && GetLastError() == (DWORD)CRYPT_E_NOT_FOUND;
        for (DWORD i = 0; i < u->cUsageIdentifier && !ok; i++)
            ok = strcmp(u->rgpszUsageIdentifier[i], szOID_PKIX_KP_SERVER_AUTH) == 0;
    }
    free(u);
    return ok;
}

static int trust_os_store(void* ctx) {
    void* store = A.SSL_CTX_get_cert_store && A.d2i_X509 && A.X509_STORE_add_cert && A.X509_free
                ? A.SSL_CTX_get_cert_store(ctx) : NULL;
    HCERTSTORE os = store ? CertOpenSystemStoreA(0, "ROOT") : NULL;
    if (!os) return -1;
    int added = 0;
    for (PCCERT_CONTEXT c = NULL; (c = CertEnumCertificatesInStore(os, c)) != NULL; ) {
        if (!root_serves_tls(c)) continue;
        const unsigned char* der = c->pbCertEncoded;
        void* x = A.d2i_X509(NULL, &der, (long)c->cbCertEncoded);
        if (!x) continue;
        added += A.X509_STORE_add_cert(store, x) == 1;
        A.X509_free(x);
    }
    CertCloseStore(os, 0);
    return added ? 0 : -1;
}
#endif

/* An explicit CA is honoured exactly as kdb does, failures included; the system
 * store is only a fallback on an UNSET variable. */
static int ctx_trust(void* ctx) {
    const char* ca_file = cfg_get(CFG_CA_CERT_FILE);
    const char* ca_path = cfg_get(CFG_CA_CERT_PATH);
    if (ca_file || ca_path)
        return A.SSL_CTX_load_verify_locations(ctx, ca_file, ca_path) == 1 ? 0 : -1;
#ifdef RAY_OS_WINDOWS
    return trust_os_store(ctx);
#else
    /* Read from cert_dir() directly: SSL_CTX_set_default_verify_paths resolves via
     * $SSL_CERT_FILE, kdb's name for the process's OWN cert (kb/ssl.md:89), which
     * would become the CA store.  The two defaults load separately: one call fails
     * if either path is absent. */
    const char* dir  = A.X509_get_default_cert_dir  ? A.X509_get_default_cert_dir()  : NULL;
    const char* file = A.X509_get_default_cert_file ? A.X509_get_default_cert_file() : NULL;
    int ok = 0;
    if (dir  && A.SSL_CTX_load_verify_locations(ctx, NULL, dir)  == 1) ok = 1;
    if (file && A.SSL_CTX_load_verify_locations(ctx, file, NULL) == 1) ok = 1;
    return ok ? 0 : -1;
#endif
}

/* Why the last client handshake or session failed, "" after a handshake that succeeded: the q error stays 'conn. */
static char g_last_error[256];

static void note_failure(void* ssl, const char* stage) {
    long vr = ssl ? A.SSL_get_verify_result(ssl) : TLS_X509_V_OK;
    unsigned long e = A.ERR_get_error ? A.ERR_get_error() : 0;
    char detail[200] = "";
    if (vr != TLS_X509_V_OK && A.X509_verify_cert_error_string)
        snprintf(detail, sizeof detail, "certificate verify failed: %s", A.X509_verify_cert_error_string(vr));
    else if (e && A.ERR_error_string_n)
        A.ERR_error_string_n(e, detail, sizeof detail);
    snprintf(g_last_error, sizeof g_last_error, "%s%s%s", stage, *detail ? ": " : "", detail);
}

static int sess_attach(ray_sock_t fd, void* ctx, void* ssl, bool client) {
    tls_sess_t* s = (tls_sess_t*)calloc(1, sizeof *s);
    if (!s) return -1;
    s->ctx = ctx; s->ssl = ssl; s->fd = fd; s->client = client;
    if (A.SSL_ctrl) A.SSL_ctrl(ssl, TLS_CTRL_MODE, TLS_MODE_PARTIAL_WRITE, NULL);
    ray_sock_io_t io = { s, sess_send, sess_recv, sess_close, sess_pending, 0, sess_send_some };
    if (ray_sock_io_attach(fd, &io) != 0) { free(s); return -1; }
    return 0;
}

static int host_is_ipv4(const char* h) {
    int dots = 0;
    for (const char* p = h; *p; p++) {
        if (*p == '.') { dots++; continue; }
        if (*p < '0' || *p > '9') return 0;
    }
    return dots == 3;
}

/* SSL_set1_host is 1.1.0+, the param setters 1.0.2+; an IP literal must match an
 * iPAddress SAN, not a DNS name.  -1 when the stack can bind no peer name. */
static int set_peer_name(void* ssl, const char* host) {
    void* p = A.SSL_get0_param ? A.SSL_get0_param(ssl) : NULL;
    if (host_is_ipv4(host))
        return (p && A.X509_VERIFY_PARAM_set1_ip_asc &&
                A.X509_VERIFY_PARAM_set1_ip_asc(p, host) == 1) ? 0 : -1;
    if (A.SSL_set1_host) return A.SSL_set1_host(ssl, host) == 1 ? 0 : -1;
    if (p && A.X509_VERIFY_PARAM_set1_host)
        return A.X509_VERIFY_PARAM_set1_host(p, host, strlen(host)) == 1 ? 0 : -1;
    return -1;
}

const char* q_tls_last_error(void) { return g_last_error; }

/* q_dl_unavailable's class, in words for the commonest static-build failure */
#define TLS_STATIC_UNAVAILABLE \
    "static-dlopen: https (and any TLS) needs OpenSSL, which this static build cannot load - " \
    "plain http:// still works; for https use a -glibc download: https://peachq.org/docs/basics/errors#static-dlopen"

int q_tls_client_start(ray_sock_t fd, const char* host, bool kdb, const char** err) {
    if (tls_load() != 1) {
        snprintf(g_last_error, sizeof g_last_error, "no usable OpenSSL library");
        if (err) *err = q_dl_unavailable() ? TLS_STATIC_UNAVAILABLE : "nyi";
        return -1;
    }
    if (err) *err = "conn";
    if (A.ERR_clear_error) A.ERR_clear_error();

    const void* meth = A.TLS_client_method ? A.TLS_client_method()
                                           : A.SSLv23_client_method();
    void* ctx = meth ? A.SSL_CTX_new(meth) : NULL;
    if (!ctx) { note_failure(NULL, "cannot create an SSL context"); return -1; }

    /* kb/ssl.md:161-169: NO verifies nothing, YES is chain-only, HOSTIP adds
     * host/IP checking.  An unrecognised value takes the strictest reading. */
    const char* vs       = kdb && !cfg_var(CFG_VERIFY_SERVER) ? "YES" : cfg_get(CFG_VERIFY_SERVER);
    int         verify   = strcmp(vs, "NO") != 0;
    int         bindname = verify && strcmp(vs, "YES") != 0;
    const char* bad      = ctx_protocol(ctx);

    if (bad) {
        char stage[48];
        snprintf(stage, sizeof stage, "%s rejected", bad);
        note_failure(NULL, stage);
        goto fail_ctx;
    }
    if (verify) {
        if (ctx_trust(ctx) != 0) { note_failure(NULL, "no trusted CA certificates could be loaded"); goto fail_ctx; }
        A.SSL_CTX_set_verify(ctx, TLS_VERIFY_PEER, NULL);
    } else {
        A.SSL_CTX_set_verify(ctx, TLS_VERIFY_NONE, NULL);
    }
    /* Only the pair: a lone SSL_CERT_FILE is often another tool's CA bundle, and
     * the server-crt.pem default (kb/ssl.md:89) is the server's identity. */
    const char* cert = cfg_get(CFG_CERT_FILE);
    const char* key  = cfg_get(CFG_KEY_FILE);
    if (cert && key && (!A.SSL_CTX_use_certificate_chain_file || !A.SSL_CTX_use_PrivateKey_file ||
                        A.SSL_CTX_use_certificate_chain_file(ctx, cert) != 1 ||
                        A.SSL_CTX_use_PrivateKey_file(ctx, key, TLS_FILETYPE_PEM) != 1)) {
        note_failure(NULL, "SSL_CERT_FILE/SSL_KEY_FILE could not be loaded");
        goto fail_ctx;
    }

    void* ssl = A.SSL_new(ctx);
    if (!ssl) { note_failure(NULL, "cannot create an SSL session"); goto fail_ctx; }
    if (host && *host) {
        if (A.SSL_ctrl && !host_is_ipv4(host))   /* SNI is names only (RFC 6066) */
            A.SSL_ctrl(ssl, TLS_CTRL_SET_HOSTNAME, TLS_NAMETYPE_HOST, (void*)(uintptr_t)host);
        /* Refuse rather than continue when the stack can bind no peer name. */
        if (bindname && set_peer_name(ssl, host) != 0) { note_failure(NULL, "cannot bind the peer name"); goto fail_ssl; }
    }
    /* non-blocking, so a silent server is waited for in interruptible slices, within the caller's timeout if any;
     * a want-write waits unbounded, as the blocking connect did */
    int rc = A.SSL_set_fd(ssl, (int)fd) == 1 ? 0 : -1;
    ray_sock_set_nonblocking(fd);
    while (rc == 0 && (rc = A.SSL_connect(ssl)) != 1) {
        int e = A.SSL_get_error(ssl, rc);
        rc = e == TLS_ERROR_WANT_READ ? ray_sock_wait_recv(fd) : e == TLS_ERROR_WANT_WRITE ? ray_sock_wait_writable(fd, -1) : -1;
        rc = rc > 0 ? 0 : -1;
    }
    ray_sock_set_blocking(fd);
    if (rc != 1 || (verify && A.SSL_get_verify_result(ssl) != TLS_X509_V_OK)) { note_failure(ssl, "handshake failed"); goto fail_ssl; }
    if (sess_attach(fd, ctx, ssl, true) != 0) { note_failure(NULL, "cannot attach the session"); goto fail_ssl; }
    g_last_error[0] = 0;
    return 0;

fail_ssl:
    A.SSL_free(ssl);
fail_ctx:
    A.SSL_CTX_free(ctx);
    return -1;
}

/* `-E` TLS server mode (cmdline.md, syscmds.md `\E`). */
static int g_server_mode = 0;

int  q_tls_server_mode(void) { return g_server_mode; }
void q_tls_server_mode_set(int mode) { g_server_mode = (mode >= 0 && mode <= 2) ? mode : 0; }

static int verify_always_ok(int preverify, void* store_ctx) {
    (void)preverify; (void)store_ctx; return 1;
}

/* kb/ssl.md:150-159.  REQUESTONLY needs the always-ok callback — without it
 * OpenSSL aborts on an invalid client cert, which is IFPRESENT's contract, not
 * REQUESTONLY's.  An unrecognised value takes the strictest reading (YES). */
static int ctx_verify_client(void* ctx) {
    const char* v = cfg_get(CFG_VERIFY_CLIENT);
    if (strcmp(v, "NO") == 0) { A.SSL_CTX_set_verify(ctx, TLS_VERIFY_NONE, NULL); return 0; }
    if (ctx_trust(ctx) != 0) return -1;
    if (strcmp(v, "REQUESTONLY") == 0)
        A.SSL_CTX_set_verify(ctx, TLS_VERIFY_PEER, (void*)(uintptr_t)verify_always_ok);
    else if (strcmp(v, "IFPRESENT") == 0)
        A.SSL_CTX_set_verify(ctx, TLS_VERIFY_PEER, NULL);
    else
        A.SSL_CTX_set_verify(ctx, TLS_VERIFY_PEER | TLS_VERIFY_NEED_CERT, NULL);
    return 0;
}

/* A negotiation spans many poll events, so its ctx/ssl outlive each call.  The
 * state hangs off the CALLER's per-connection record rather than a table here:
 * a fixed table would cap concurrent negotiations, and hitting that cap is
 * exactly what a slow-loris fleet would aim for.  Ownership moves to the
 * overlay session on success. */
typedef struct { void* ctx; void* ssl; } tls_hs_t;

static void hs_free(void** state) {
    tls_hs_t* h = (tls_hs_t*)*state;
    if (!h) return;
    if (h->ssl) A.SSL_free(h->ssl);
    if (h->ctx) A.SSL_CTX_free(h->ctx);
    free(h);
    *state = NULL;
}

/* Build the server context and bind it to fd. */
static int hs_begin(ray_sock_t fd, void** state) {
    if (tls_load() != 1) return -1;
    const void* meth = A.TLS_server_method ? A.TLS_server_method()
                     : A.SSLv23_server_method ? A.SSLv23_server_method() : NULL;
    if (!meth || !A.SSL_accept || !A.SSL_CTX_use_certificate_chain_file ||
        !A.SSL_CTX_use_PrivateKey_file) return -1;

    /* No cert or key configured = no server identity: refuse rather than fall
     * back to plaintext, which is the whole point of `-E 2`. */
    const char* cert = cfg_get(CFG_CERT_FILE);
    const char* key  = cfg_get(CFG_KEY_FILE);
    if (!cert || !key) return -1;

    tls_hs_t* h = (tls_hs_t*)calloc(1, sizeof *h);
    if (!h) return -1;

    void* ctx = A.SSL_CTX_new(meth);
    if (!ctx) { free(h); return -1; }
    if (ctx_protocol(ctx)) goto fail_ctx;
    if (A.SSL_CTX_use_certificate_chain_file(ctx, cert) != 1) goto fail_ctx;
    if (A.SSL_CTX_use_PrivateKey_file(ctx, key, TLS_FILETYPE_PEM) != 1) goto fail_ctx;
    if (A.SSL_CTX_check_private_key && A.SSL_CTX_check_private_key(ctx) != 1) goto fail_ctx;
    if (ctx_verify_client(ctx) != 0) goto fail_ctx;

    h->ctx = ctx;
    h->ssl = A.SSL_new(ctx);
    if (!h->ssl || A.SSL_set_fd(h->ssl, (int)fd) != 1) { *state = h; hs_free(state); return -1; }
    *state = h;
    return 0;

fail_ctx:
    A.SSL_CTX_free(ctx);
    free(h);
    return -1;
}

int q_tls_server_handshake(ray_sock_t fd, void** state) {
    if (!*state && hs_begin(fd, state) != 0) { hs_free(state); return -1; }
    tls_hs_t* h = (tls_hs_t*)*state;

    int rc = A.SSL_accept(h->ssl);
    if (rc == 1) {
        if (sess_attach(fd, h->ctx, h->ssl, false) != 0) { hs_free(state); return -1; }
        free(h); *state = NULL;                 /* the session owns ctx/ssl now */
        return 1;
    }
    int e = A.SSL_get_error(h->ssl, rc);
    if (e == TLS_ERROR_WANT_READ || e == TLS_ERROR_WANT_WRITE) return 0;
    hs_free(state);
    return -1;
}

void q_tls_server_handshake_abort(void** state) { hs_free(state); }

int q_tls_server_sniff(ray_sock_t fd) {
    uint8_t b = 0;
    int64_t n = ray_sock_peek(fd, &b, 1);
    if (n < 0) return -1;                       /* EAGAIN — nothing readable yet */
    if (n == 0) return 0;                       /* peer closed: no ClientHello, caller decides */
    return b == TLS_RECORD_HANDSHAKE;
}

static int64_t isym(const char* s) {
    return ray_sym_intern(s ? s : "", s ? strlen(s) : 0);
}

ray_t* q_tls_info(void) {
    ray_t* keys = ray_sym_vec_new(RAY_SYM_W64, CFG_INFO_N + 1);
    ray_t* vals = ray_sym_vec_new(RAY_SYM_W64, CFG_INFO_N + 1);
    if (!keys || RAY_IS_ERR(keys) || !vals || RAY_IS_ERR(vals)) goto oom;

    int64_t k = isym("SSLEAY_VERSION"), v = isym(tls_version_string());
    keys = ray_vec_append(keys, &k);
    vals = ray_vec_append(vals, &v);
    for (int i = 0; i < CFG_INFO_N; i++) {
        k = isym(CFG_NAMES[i]); v = isym(cfg_get(i));
        keys = ray_vec_append(keys, &k);
        vals = ray_vec_append(vals, &v);
        if (!keys || RAY_IS_ERR(keys) || !vals || RAY_IS_ERR(vals)) goto oom;
    }
    return ray_dict_new(keys, vals);
oom:
    if (keys && !RAY_IS_ERR(keys)) ray_release(keys);
    if (vals && !RAY_IS_ERR(vals)) ray_release(vals);
    return q_err(QE_LIMIT);
}

/* `.z.e` per-connection status (ref/dotz.md:215). */
static void* bio_mem(void) {
    if (!A.BIO_new || !A.BIO_s_mem || !A.BIO_read || !A.BIO_free) return NULL;
    return A.BIO_new(A.BIO_s_mem());
}

static ray_t* bio_take(void* bio) {
    char buf[512];
    int  n = A.BIO_read(bio, buf, (int)sizeof buf);
    A.BIO_free(bio);
    return n > 0 ? ray_charv(buf, (int64_t)n) : NULL;
}

static ray_t* asn1_time_str(const void* t) {
    void* b = t ? bio_mem() : NULL;
    if (!b) return NULL;
    if (!A.ASN1_TIME_print || A.ASN1_TIME_print(b, t) != 1) { A.BIO_free(b); return NULL; }
    return bio_take(b);
}

static ray_t* serial_str(void* cert) {
    if (!A.X509_get_serialNumber || !A.i2a_ASN1_INTEGER) return NULL;
    void* b = bio_mem();
    if (!b) return NULL;
    if (A.i2a_ASN1_INTEGER(b, A.X509_get_serialNumber(cert)) < 0) { A.BIO_free(b); return NULL; }
    return bio_take(b);
}

static ray_t* name_str(const void* name) {
    char buf[512];
    if (!name || !A.X509_NAME_oneline || !A.X509_NAME_oneline(name, buf, (int)sizeof buf))
        return NULL;
    return ray_charv(buf, (int64_t)strlen(buf));   /* `.z.e` is q-visible: charv, not RAY_STR */
}

/* Appends iff `v` is present, so an absent field simply does not appear —
 * exactly how the doc treats a peer that presented no certificate. */
static void dict_put(ray_t** keys, ray_t** vals, const char* k, ray_t* v) {
    if (!v || RAY_IS_ERR(v)) return;
    int64_t id = isym(k);
    *keys = ray_vec_append(*keys, &id);
    *vals = ray_list_append(*vals, v);
    ray_release(v);
}

static ray_t* peer_cert_dict(void* ssl) {
    void* cert = A.SSL_get1_peer_certificate ? A.SSL_get1_peer_certificate(ssl)
               : A.SSL_get_peer_certificate  ? A.SSL_get_peer_certificate(ssl) : NULL;
    if (!cert) return NULL;
    ray_t* keys = ray_sym_vec_new(RAY_SYM_W64, 7);
    ray_t* vals = ray_list_new(7);
    if (!keys || RAY_IS_ERR(keys) || !vals || RAY_IS_ERR(vals)) {
        if (keys && !RAY_IS_ERR(keys)) ray_release(keys);
        if (vals && !RAY_IS_ERR(vals)) ray_release(vals);
        if (A.X509_free) A.X509_free(cert);
        return NULL;
    }
    long vr = A.SSL_get_verify_result(ssl);
    dict_put(&keys, &vals, "SUBJECT", name_str(A.X509_get_subject_name ? A.X509_get_subject_name(cert) : NULL));
    dict_put(&keys, &vals, "ISSUER",  name_str(A.X509_get_issuer_name  ? A.X509_get_issuer_name(cert)  : NULL));
    dict_put(&keys, &vals, "SERIALNUMBER", serial_str(cert));
    dict_put(&keys, &vals, "NOTVALIDBEFORE", asn1_time_str(A.X509_get0_notBefore ? A.X509_get0_notBefore(cert) : NULL));
    dict_put(&keys, &vals, "NOTVALIDAFTER",  asn1_time_str(A.X509_get0_notAfter  ? A.X509_get0_notAfter(cert)  : NULL));
    dict_put(&keys, &vals, "VERIFIED",    ray_bool(vr == TLS_X509_V_OK));
    dict_put(&keys, &vals, "VERIFYERROR", ray_i64((int64_t)vr));
    if (A.X509_free) A.X509_free(cert);
    return ray_dict_new(keys, vals);
}

ray_t* q_tls_conn_info(ray_sock_t fd) {
    ray_t* keys = ray_sym_vec_new(RAY_SYM_W64, 3);
    ray_t* vals = ray_list_new(3);
    if (!keys || RAY_IS_ERR(keys) || !vals || RAY_IS_ERR(vals)) {
        if (keys && !RAY_IS_ERR(keys)) ray_release(keys);
        if (vals && !RAY_IS_ERR(vals)) ray_release(vals);
        return q_err(QE_LIMIT);
    }
    /* Only q_tls.c attaches overlays, so the ctx is always a tls_sess_t.
     * No overlay = not TLS enabled = the empty dict the doc specifies. */
    tls_sess_t* s = (fd == RAY_INVALID_SOCK) ? NULL : (tls_sess_t*)ray_sock_io_ctx(fd);
    if (s) {
        const void* cip  = A.SSL_get_current_cipher ? A.SSL_get_current_cipher(s->ssl) : NULL;
        const char* name = (cip && A.SSL_CIPHER_get_name) ? A.SSL_CIPHER_get_name(cip) : NULL;
        const char* prot = A.SSL_get_version ? A.SSL_get_version(s->ssl) : NULL;
        if (name) dict_put(&keys, &vals, "CIPHER",   ray_sym(isym(name)));
        if (prot) dict_put(&keys, &vals, "PROTOCOL", ray_sym(isym(prot)));
        dict_put(&keys, &vals, "CERT", peer_cert_dict(s->ssl));
    }
    return ray_dict_new(keys, vals);
}

static ray_t* charv_of(const char* s) { return ray_charv(s ? s : "", s ? (int64_t)strlen(s) : 0); }

/* `.pq.c.tlsinfo[]` — what the NEXT client handshake will trust, and why the last one failed. */
static ray_t* tlsinfo_fn(ray_t* x) {
    (void)x;
    static const int OVERRIDES[] = { CFG_CA_CERT_FILE, CFG_CA_CERT_PATH, CFG_VERIFY_SERVER };
    ray_t* keys = ray_sym_vec_new(RAY_SYM_W64, 7);
    ray_t* vals = ray_list_new(7);
    ray_t* by   = ray_sym_vec_new(RAY_SYM_W64, 3);
    if (!keys || RAY_IS_ERR(keys) || !vals || RAY_IS_ERR(vals) || !by || RAY_IS_ERR(by)) {
        if (keys && !RAY_IS_ERR(keys)) ray_release(keys);
        if (vals && !RAY_IS_ERR(vals)) ray_release(vals);
        if (by && !RAY_IS_ERR(by)) ray_release(by);
        return q_err(QE_LIMIT);
    }
    for (size_t i = 0; i < sizeof OVERRIDES / sizeof *OVERRIDES; i++) {
        const char* var = cfg_var(OVERRIDES[i]);
        int64_t id = isym(var);
        if (var) by = ray_vec_append(by, &id);
    }
    const char* ca_file = cfg_get(CFG_CA_CERT_FILE);
    const char* ca_path = cfg_get(CFG_CA_CERT_PATH);
    const char* source  = ca_file || ca_path ? "env" : "default";
#ifdef RAY_OS_WINDOWS
    if (!ca_file && !ca_path) source = "os";
#else
    if (!ca_file && !ca_path && tls_load() == 1) {
        ca_file = A.X509_get_default_cert_file ? A.X509_get_default_cert_file() : NULL;
        ca_path = A.X509_get_default_cert_dir  ? A.X509_get_default_cert_dir()  : NULL;
    }
#endif
    dict_put(&keys, &vals, "verify",          ray_bool(strcmp(cfg_get(CFG_VERIFY_SERVER), "NO") != 0));
    dict_put(&keys, &vals, "ca_source",       ray_sym(isym(source)));
    dict_put(&keys, &vals, "ca_file",         charv_of(ca_file));
    dict_put(&keys, &vals, "ca_path",         charv_of(ca_path));
    dict_put(&keys, &vals, "openssl_version", charv_of(tls_version_string()));
    dict_put(&keys, &vals, "overridden_by",   by);
    dict_put(&keys, &vals, "last_error",      charv_of(g_last_error));
    return ray_dict_new(keys, vals);
}

void q_tls_pq_register(void) {
    ray_t* obj = ray_fn_unary(".pq.c.tlsinfo", RAY_FN_NONE, tlsinfo_fn);
    q_env_bind_native(".pq.c.tlsinfo", obj, 1);
    ray_release(obj);
}
