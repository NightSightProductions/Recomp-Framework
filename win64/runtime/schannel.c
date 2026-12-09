// SSPI's Schannel (secur32.dll / security.dll) on the host's TLS (host/tls.h): TLS for games that run it over their
// own sockets. SSPI hands TLS records in and out as buffers (InitializeSecurityContext for the handshake,
// EncryptMessage and DecryptMessage after it), which is how a host TLS session works: each context feeds its session
// the bytes received and hands out what the session writes. Like Schannel, records are taken whole and one
// at a time: an incomplete record is SEC_E_INCOMPLETE_MESSAGE, and the bytes after the record that finished the
// handshake or was decrypted go back to the caller as SECBUFFER_EXTRA. The server certificate is validated against
// the system's roots (Schannel's default). Applications reach the functions through InitSecurityInterface's table,
// or import them by name.
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include "rt.h"
#include "host/tls.h"
#ifdef RT_OPENSSL
#include <openssl/ssl.h>
#include <openssl/err.h>
#include <arpa/inet.h>
#endif

static int trace_enabled = -1;   // RT_NET_TRACE=1: log each record
#define TRACE(...)                                                                                                     \
    do {                                                                                                               \
        if (trace_enabled < 0)                                                                                         \
            trace_enabled = getenv("RT_NET_TRACE") != NULL;                                                            \
        if (trace_enabled)                                                                                             \
            rt_log(__VA_ARGS__);                                                                                       \
    } while (0)

#define SEC_E_OK 0x00000000u
#define SEC_I_CONTINUE_NEEDED 0x00090312u
#define SEC_I_CONTEXT_EXPIRED 0x00090317u
#define SEC_E_INSUFFICIENT_MEMORY 0x80090300u
#define SEC_E_INVALID_HANDLE 0x80090301u
#define SEC_E_UNSUPPORTED_FUNCTION 0x80090302u
#define SEC_E_INTERNAL_ERROR 0x80090304u
#define SEC_E_SECPKG_NOT_FOUND 0x80090305u
#define SEC_E_INVALID_TOKEN 0x80090308u
#define SEC_E_INCOMPLETE_MESSAGE 0x80090318u
#define SEC_E_BUFFER_TOO_SMALL 0x80090321u
#define SEC_E_UNTRUSTED_ROOT 0x80090325u
#define SEC_E_NO_CREDENTIALS 0x8009030Eu
#define DTLS_HEADER 13   // DTLS record header
#define DTLS_TRAILER 96
#define SEC_E_DECRYPT_FAILURE 0x80090330u
#define SEC_E_CERT_UNKNOWN 0x80090327u
#define SEC_E_ILLEGAL_MESSAGE 0x80090326u

enum { SB_EMPTY = 0, SB_DATA = 1, SB_TOKEN = 2, SB_MISSING = 4, SB_EXTRA = 5, SB_TRAILER = 6, SB_HEADER = 7 };
#define ISC_REQ_ALLOCATE_MEMORY 0x100
#define CRED_MAGIC 0x5343484E43524544ull   // "SCHNCRED"
#define CTX_MAGIC 0x5343484E43545854ull   // "SCHNCTXT"
#define TLS_HEADER 5   // TLS record header
#define TLS_TRAILER 256   // the most a record adds after its header (IV, MAC or tag, padding)
#define MAX_RECORD_DATA 16384   // the most plaintext one TLS record carries
#define AES_BLOCK 16
// SecBufferDesc { ulVersion, cBuffers, pBuffers } and SecBuffer { cbBuffer, BufferType, pvBuffer }
#define DESC_COUNT 4
#define DESC_BUFFERS 8
#define SECBUFFER_SIZE 0
#define SECBUFFER_TYPE 4
#define SECBUFFER_DATA 8
#define SECBUFFER_LEN 16
// a CredHandle or CtxtHandle { dwLower, dwUpper }: the object, then a magic number that marks it ours
#define HANDLE_LOWER 0
#define HANDLE_UPPER 8

typedef struct {
    HostTls *tls;   // stream TLS (the host's); NULL in a DTLS context
    int handshake_done;
    int shutdown;   // ApplyControlToken asked for close_notify
    char host[256];
    int dtls;   // DTLS (OpenSSL) instead of stream TLS
    int server;
    void *ssl;   // SSL *
    uint8_t *out;   // DTLS: written by OpenSSL, not yet handed out
    size_t out_size;
    size_t out_capacity;
    uint8_t *last_flight;   // the last handshake flight, sent again when asked with no input
    size_t last_flight_size;
} SspiContext;

// length of the whole TLS record at bytes, 0 if incomplete, -1 if it is not a record (its content type is not one of
// change_cipher_spec 20 to heartbeat 24)
static long record_len(const uint8_t *bytes, size_t size) {
    if (size >= 1 && (bytes[0] < 20 || bytes[0] > 24))
        return -1;
    if (size < TLS_HEADER)
        return 0;
    size_t length = TLS_HEADER + ((size_t)bytes[3] << 8 | bytes[4]);
    return length <= size ? (long)length : 0;
}

static uint64_t secbuffer_at(uint64_t desc, uint32_t i) {
    return rd64(desc + DESC_BUFFERS) + (uint64_t)SECBUFFER_LEN * i;
}
static uint32_t secbuffer_count(uint64_t desc) {
    return desc ? rd32(desc + DESC_COUNT) : 0;
}
static uint64_t find_secbuffer(uint64_t desc, uint32_t type) {
    for (uint32_t i = 0; i < secbuffer_count(desc); i++)
        if (rd32(secbuffer_at(desc, i) + SECBUFFER_TYPE) == type)
            return secbuffer_at(desc, i);
    return 0;
}
static void set_secbuffer(uint64_t buffer, uint32_t type, uint64_t data, uint32_t size) {
    wr32(buffer + SECBUFFER_SIZE, size);
    wr32(buffer + SECBUFFER_TYPE, type);
    wr64(buffer + SECBUFFER_DATA, data);
}

static SspiContext *context_of(uint64_t handle) {
    return handle && rd64(handle + HANDLE_UPPER) == CTX_MAGIC ? (SspiContext *)PTR(rd64(handle + HANDLE_LOWER)) : NULL;
}
static void set_expiry(uint64_t address) {
    if (address)
        wr64(address, 0x7FFFFFFFFFFFFFFFull);
}

static uint32_t tls_error(SspiContext *context, const char *what, HostTlsResult result) {
    rt_log("[schannel] %s with %s failed: host error %d\n", what, context->host, host_tls_error_code(context->tls));
    switch (result) {
    case HOST_TLS_UNTRUSTED_ROOT:
        return SEC_E_UNTRUSTED_ROOT;
    case HOST_TLS_BAD_CERTIFICATE:
        return SEC_E_CERT_UNKNOWN;
    case HOST_TLS_PROTOCOL_ERROR:
        return SEC_E_ILLEGAL_MESSAGE;
    default:
        return SEC_E_INTERNAL_ERROR;
    }
}

// ---------------- credentials ----------------
typedef struct {
    uint32_t protocols;
    uint32_t flags;
    uint32_t use;
    uint64_t cert;   // the guest's CERT_CONTEXT, 0 without one
} Cred;
static Cred *credentials_of(uint64_t handle) {
    int ours = handle && rd64(handle + HANDLE_UPPER) == CRED_MAGIC && rd64(handle + HANDLE_LOWER) > 1;
    return ours ? (Cred *)PTR(rd64(handle + HANDLE_LOWER)) : NULL;
}
#define SP_PROT_DTLS1_0_SERVER 0x10000u
#define SP_PROT_DTLS1_0_CLIENT 0x20000u
#define SP_PROT_DTLS1_2_SERVER 0x40000u
#define SP_PROT_DTLS1_2_CLIENT 0x80000u
#define SP_PROT_DTLS1_0 (SP_PROT_DTLS1_0_SERVER | SP_PROT_DTLS1_0_CLIENT)
#define SP_PROT_DTLS1_2 (SP_PROT_DTLS1_2_SERVER | SP_PROT_DTLS1_2_CLIENT)
#define DTLS_PROTOCOLS (SP_PROT_DTLS1_0 | SP_PROT_DTLS1_2)
static int schannel_package(const char *name) {
    return name && (!strcasecmp(name, "Microsoft Unified Security Protocol Provider") ||
                    !strcasecmp(name, "Schannel") || !strcasecmp(name, "Default TLS SSP"));
}
// AcquireCredentialsHandle(principal, package, credUse, logonId,
// authData, getKeyFn, getKeyArg, phCredential, ptsExpiry)
#define SCHANNEL_CRED_VERSION 0
#define SCHANNEL_CRED_CERT_COUNT 4   // cCreds
#define SCHANNEL_CRED_CERTS 8   // paCred: an array of CERT_CONTEXT pointers
#define SCHANNEL_CRED_PROTOCOLS 56   // grbitEnabledProtocols
#define SCHANNEL_CRED_FLAGS 72
#define SCHANNEL_CRED_VERSION_4 4   // the version this layout belongs to
static void acquire(CPU *c, const char *package) {
    if (!schannel_package(package)) {
        rt_log("[schannel] AcquireCredentialsHandle(%s): not available\n", package ? package : "(null)");
        RET(SEC_E_SECPKG_NOT_FOUND);
        return;
    }
    uint64_t schannel_cred = AN(4);   // SCHANNEL_CRED
    Cred *credentials = calloc(1, sizeof *credentials);
    credentials->use = (uint32_t)A2;
    if (schannel_cred) {
        rt_log("[schannel] credentials: SCHANNEL_CRED version %u, protocols 0x%x, flags 0x%x, %u certificate(s), "
               "use %u\n",
               rd32(schannel_cred + SCHANNEL_CRED_VERSION), rd32(schannel_cred + SCHANNEL_CRED_PROTOCOLS),
               rd32(schannel_cred + SCHANNEL_CRED_FLAGS), rd32(schannel_cred + SCHANNEL_CRED_CERT_COUNT),
               credentials->use);
        if (rd32(schannel_cred + SCHANNEL_CRED_VERSION) == SCHANNEL_CRED_VERSION_4) {
            credentials->protocols = rd32(schannel_cred + SCHANNEL_CRED_PROTOCOLS);
            credentials->flags = rd32(schannel_cred + SCHANNEL_CRED_FLAGS);
            if (rd32(schannel_cred + SCHANNEL_CRED_CERT_COUNT) && rd64(schannel_cred + SCHANNEL_CRED_CERTS))
                credentials->cert = rd64(rd64(schannel_cred + SCHANNEL_CRED_CERTS));
        }
    }
    uint64_t handle_out = AN(7);
    if (handle_out) {
        wr64(handle_out + HANDLE_LOWER, G(credentials));
        wr64(handle_out + HANDLE_UPPER, CRED_MAGIC);
    } else {
        free(credentials);
    }
    set_expiry(AN(8));
    RET(SEC_E_OK);
}
static void AcquireCredentialsHandleA(CPU *c) {
    acquire(c, A1 ? PTR(A1) : NULL);
}
static void AcquireCredentialsHandleW(CPU *c) {
    char *package = A1 ? w16_to_utf8(PTR(A1)) : NULL;
    acquire(c, package);
    free(package);
}
static void FreeCredentialsHandle(CPU *c) {
    Cred *credentials = credentials_of(A0);
    if (!credentials) {
        RET(SEC_E_INVALID_HANDLE);
        return;
    }
    free(credentials);
    wr64(A0 + HANDLE_LOWER, 0);
    wr64(A0 + HANDLE_UPPER, 0);
    RET(SEC_E_OK);
}

// ---------------- the handshake ----------------
// what the context has to send: the host session's output, or what OpenSSL wrote in a DTLS context
static const uint8_t *pending_output(SspiContext *context, size_t *size) {
    if (context->dtls) {
        *size = context->out_size;
        return context->out;
    }
    return host_tls_output(context->tls, size);
}
static void pending_output_clear(SspiContext *context) {
    if (context->dtls) {
        context->out_size = 0;
    } else {
        host_tls_output_clear(context->tls);
    }
}
static void give_output(SspiContext *context, uint64_t out_desc, uint32_t request_flags) {
    size_t out_len;
    const uint8_t *out = pending_output(context, &out_len);
    uint64_t buffer = find_secbuffer(out_desc, SB_TOKEN);
    if (!buffer)
        buffer = out_desc && secbuffer_count(out_desc) ? secbuffer_at(out_desc, 0) : 0;
    // like Schannel, the output buffers it didn't fill (an ALERT buffer with no alert in it, ...) come back empty:
    // callers send whatever has a size
    for (uint32_t i = 0; i < secbuffer_count(out_desc); i++) {
        uint64_t other = secbuffer_at(out_desc, i);
        if (other == buffer)
            continue;
        wr32(other + SECBUFFER_SIZE, 0);
        if (request_flags & ISC_REQ_ALLOCATE_MEMORY)
            wr64(other + SECBUFFER_DATA, 0);
    }
    if (!buffer) {
        pending_output_clear(context);
        return;
    }
    if (!out_len) {
        wr32(buffer + SECBUFFER_SIZE, 0);
        if (request_flags & ISC_REQ_ALLOCATE_MEMORY)
            wr64(buffer + SECBUFFER_DATA, 0);
        return;
    }
    if (request_flags & ISC_REQ_ALLOCATE_MEMORY) {
        void *token = malloc(out_len);
        memcpy(token, out, out_len);
        set_secbuffer(buffer, SB_TOKEN, G(token), (uint32_t)out_len);
    } else {
        uint32_t capacity = rd32(buffer + SECBUFFER_SIZE);
        if (capacity < out_len)
            rt_log("[schannel] output token of %zu bytes does not fit in %u\n", out_len, capacity);
        size_t copied = out_len < capacity ? out_len : capacity;
        memcpy(PTR(rd64(buffer + SECBUFFER_DATA)), out, copied);
        wr32(buffer + SECBUFFER_SIZE, (uint32_t)copied);
        wr32(buffer + SECBUFFER_TYPE, SB_TOKEN);
    }
    pending_output_clear(context);
}
// ---------------- DTLS (OpenSSL) ----------------
// Datagram Schannel (PlayFab Party's relay and peer links): tokens and records are whole datagrams. OpenSSL runs on
// memory BIOs; everything it writes for one call goes out as one token (several records in one datagram is legal
// DTLS). Peers authenticate with self-signed certificates the caller checks itself (it asks for the remote
// certificate and hashes it), so OpenSSL accepts any certificate.
#ifdef RT_OPENSSL
#define DTLS_DEFAULT_MTU 1200
#define UDP_IPV4_HEADERS 28   // what a datagram's IP and UDP headers take from the link's MTU
#define SECBUFFER_DTLS_MTU 24
#define SECBUFFER_TYPE_MASK 0xFFFF   // the bits above are flags
#define ASC_REQ_MUTUAL_AUTH 0x2
// crypt32.c
int rt_cert_native(uint64_t context, void **x509, void **key);
uint64_t rt_cert_from_x509(void *x509);
static int accept_any(int ok, X509_STORE_CTX *store) {
    (void)ok;
    (void)store;
    return 1;
}
static void log_openssl_errors(SspiContext *context, const char *what) {
    unsigned long error;
    char text[256];
    int any = 0;
    while ((error = ERR_get_error())) {
        ERR_error_string_n(error, text, sizeof text);
        rt_log("[schannel] %s %s: %s\n", context->host, what, text);
        any = 1;
    }
    if (!any)
        rt_log("[schannel] %s %s failed\n", context->host, what);
}
static SSL_CTX *dtls_ssl_ctx(void) {
    static SSL_CTX *ssl_ctx;
    static pthread_mutex_t ssl_ctx_mutex = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&ssl_ctx_mutex);
    if (!ssl_ctx) {
        ssl_ctx = SSL_CTX_new(DTLS_method());
        SSL_CTX_set_min_proto_version(ssl_ctx, DTLS1_VERSION);
        SSL_CTX_set_security_level(ssl_ctx, 0);   // DTLS 1.0 peers
        SSL_CTX_set_verify(ssl_ctx, SSL_VERIFY_PEER, accept_any);
        SSL_CTX_set_session_cache_mode(ssl_ctx, SSL_SESS_CACHE_OFF);
        SSL_CTX_set_options(ssl_ctx, SSL_OP_NO_TICKET);
    }
    pthread_mutex_unlock(&ssl_ctx_mutex);
    return ssl_ctx;
}
// moves what OpenSSL wrote to the end of context->out
static void drain(SspiContext *context) {
    BIO *write_bio = SSL_get_wbio(context->ssl);
    size_t pending = (size_t)BIO_ctrl_pending(write_bio);
    if (!pending)
        return;
    if (context->out_size + pending > context->out_capacity) {
        context->out_capacity = (context->out_size + pending) * 2 + 4096;
        context->out = realloc(context->out, context->out_capacity);
    }
    BIO_read(write_bio, context->out + context->out_size, (int)pending);
    context->out_size += pending;
}
static SspiContext *dtls_new(Cred *credentials, const char *target, int server, uint32_t request_flags) {
    SspiContext *context = calloc(1, sizeof *context);
    context->dtls = 1;
    context->server = server;
    snprintf(context->host, sizeof context->host, "%s", target && *target ? target : server ? "(dtls peer)" : "(dtls)");
    SSL *ssl = SSL_new(dtls_ssl_ctx());
    BIO *read_bio = BIO_new(BIO_s_mem());
    BIO *write_bio = BIO_new(BIO_s_mem());
    BIO_set_mem_eof_return(read_bio, -1);
    BIO_set_mem_eof_return(write_bio, -1);
    SSL_set_bio(ssl, read_bio, write_bio);
    SSL_set_options(ssl, SSL_OP_NO_QUERY_MTU);
    SSL_set_mtu(ssl, DTLS_DEFAULT_MTU);
    uint32_t protocols = credentials->protocols;
    if (protocols && !(protocols & SP_PROT_DTLS1_0))
        SSL_set_min_proto_version(ssl, DTLS1_2_VERSION);
    if (protocols && !(protocols & SP_PROT_DTLS1_2))
        SSL_set_max_proto_version(ssl, DTLS1_VERSION);
    void *x509 = NULL;
    void *key = NULL;
    if (credentials->cert && rt_cert_native(credentials->cert, &x509, &key) && x509 && key) {
        if (SSL_use_certificate(ssl, x509) != 1 || SSL_use_PrivateKey(ssl, key) != 1)
            log_openssl_errors(context, "certificate");
    } else if (credentials->cert) {
        rt_log("[schannel] %s: credential certificate is not one of ours\n", context->host);
    }
    if (server) {
        SSL_set_accept_state(ssl);
        SSL_set_verify(ssl, (request_flags & ASC_REQ_MUTUAL_AUTH) ? SSL_VERIFY_PEER : SSL_VERIFY_NONE, accept_any);
    } else {
        SSL_set_connect_state(ssl);
        // the host name for SNI, unless the target is an address
        char host[256] = "";
        const char *name = target ? target : "";
        size_t name_len = strcspn(name, ":/?#");
        if (name_len >= sizeof host)
            name_len = sizeof host - 1;
        memcpy(host, name, name_len);
        host[name_len] = 0;
        struct in6_addr ipv6;
        struct in_addr ipv4;
        if (*host && inet_pton(AF_INET, host, &ipv4) != 1 && inet_pton(AF_INET6, host, &ipv6) != 1)
            SSL_set_tlsext_host_name(ssl, host);
    }
    context->ssl = ssl;
    rt_log("[schannel] DTLS %s for %s (protocols 0x%x, certificate %s)\n", server ? "server" : "client", context->host,
           protocols, x509 ? "yes" : "no");
    return context;
}
// one handshake step: the datagram in (if any) -> the flight out (in context->out)
static uint32_t dtls_step(SspiContext *context, const uint8_t *in, size_t size) {
    SSL *ssl = context->ssl;
    if (size)
        BIO_write(SSL_get_rbio(ssl), in, (int)size);
    int result = SSL_do_handshake(ssl);
    drain(context);
    if (result != 1) {
        int error = SSL_get_error(ssl, result);
        if (error != SSL_ERROR_WANT_READ && error != SSL_ERROR_WANT_WRITE) {
            log_openssl_errors(context, "DTLS handshake");
            return SEC_E_ILLEGAL_MESSAGE;
        }
        if (!size && !context->out_size) {   // asked again with nothing new: the peer missed our flight
            if (DTLSv1_handle_timeout(ssl) > 0)
                drain(context);
            if (!context->out_size && context->last_flight_size) {
                context->out = realloc(context->out, context->last_flight_size);
                context->out_capacity = context->last_flight_size;
                memcpy(context->out, context->last_flight, context->last_flight_size);
                context->out_size = context->last_flight_size;
            }
            TRACE("[schannel] %s: DTLS flight resent (%zu bytes)\n", context->host, context->out_size);
        }
    } else if (!context->handshake_done) {
        context->handshake_done = 1;
        rt_log("[schannel] DTLS with %s established (%s, %s)\n", context->host, SSL_get_version(ssl),
               SSL_get_cipher_name(ssl));
    }
    if (context->out_size) {
        context->last_flight = realloc(context->last_flight, context->out_size);
        memcpy(context->last_flight, context->out, context->out_size);
        context->last_flight_size = context->out_size;
    }
    TRACE("[schannel] %s: DTLS step in %zu -> out %zu%s\n", context->host, size, context->out_size,
          context->handshake_done ? " (done)" : "");
    return context->handshake_done ? SEC_E_OK : SEC_I_CONTINUE_NEEDED;
}
static uint32_t dtls_token(SspiContext *context, uint64_t in_desc, uint64_t out_desc, uint32_t request_flags) {
    uint64_t token = 0;
    for (uint32_t i = 0; i < secbuffer_count(in_desc); i++) {
        uint64_t buffer = secbuffer_at(in_desc, i);
        uint32_t type = rd32(buffer + SECBUFFER_TYPE) & SECBUFFER_TYPE_MASK;
        if (type == SECBUFFER_DTLS_MTU && rd32(buffer + SECBUFFER_SIZE) >= 2 && rd64(buffer + SECBUFFER_DATA)) {
            unsigned mtu = rd16(rd64(buffer + SECBUFFER_DATA));
            if (mtu >= 256) {
                SSL_set_mtu(context->ssl, mtu > 100 ? mtu - UDP_IPV4_HEADERS : mtu);
                TRACE("[schannel] %s: DTLS MTU %u\n", context->host, mtu);
            }
        } else if (type == SB_TOKEN && !token) {
            token = buffer;
        } else if (type != SB_EMPTY) {
            TRACE("[schannel] %s: input buffer %u type %u (%u bytes)\n", context->host, i, type,
                  rd32(buffer + SECBUFFER_SIZE));
        }
    }
    const uint8_t *in = token && rd64(token + SECBUFFER_DATA) ? PTR(rd64(token + SECBUFFER_DATA)) : NULL;
    size_t size = in ? rd32(token + SECBUFFER_SIZE) : 0;
    uint32_t status = dtls_step(context, in, size);
    {
        uint64_t out_token = out_desc ? find_secbuffer(out_desc, SB_TOKEN) : 0;
        if (!out_token && out_desc && secbuffer_count(out_desc))
            out_token = secbuffer_at(out_desc, 0);
        TRACE("[schannel] %s: token call req 0x%x, in %zu, out buffer %u bytes%s -> 0x%x\n", context->host,
              request_flags, size, out_token ? rd32(out_token + SECBUFFER_SIZE) : 0,
              (request_flags & ISC_REQ_ALLOCATE_MEMORY) ? " (allocate)" : "", status);
    }
    give_output(context, out_desc, request_flags);
    return status;
}
// length of the whole DTLS record at bytes, 0 if it is incomplete or not a record
static size_t dtls_record_len(const uint8_t *bytes, size_t size) {
    if (size < DTLS_HEADER || bytes[0] < 20 || bytes[0] > 25)
        return 0;
    size_t length = DTLS_HEADER + ((size_t)bytes[11] << 8 | bytes[12]);
    return length <= size ? length : 0;
}
static uint32_t dtls_encrypt(SspiContext *context, uint64_t desc) {
    uint64_t header = find_secbuffer(desc, SB_HEADER);
    uint64_t data = find_secbuffer(desc, SB_DATA);
    uint64_t trailer = find_secbuffer(desc, SB_TRAILER);
    if (!data)
        return SEC_E_INVALID_TOKEN;
    context->out_size = 0;
    int written = SSL_write(context->ssl, PTR(rd64(data + SECBUFFER_DATA)), (int)rd32(data + SECBUFFER_SIZE));
    drain(context);
    if (written <= 0 && rd32(data + SECBUFFER_SIZE)) {
        log_openssl_errors(context, "DTLS encrypt");
        context->out_size = 0;
        return SEC_E_INTERNAL_ERROR;
    }
    // header and data take what they hold, the trailer the rest, as for a TLS record
    size_t written_out = 0;
    size_t total = context->out_size;
    uint64_t parts[3] = { header, data, trailer };
    for (int i = 0; i < 3; i++) {
        if (!parts[i])
            continue;
        int last = i == 2 || (i == 1 && !trailer);
        size_t left = total - written_out;
        size_t capacity = last ? left : rd32(parts[i] + SECBUFFER_SIZE);
        size_t copied = left < capacity ? left : capacity;
        memcpy(PTR(rd64(parts[i] + SECBUFFER_DATA)), context->out + written_out, copied);
        wr32(parts[i] + SECBUFFER_SIZE, (uint32_t)copied);
        written_out += copied;
    }
    context->out_size = 0;
    TRACE("[schannel] %s: DTLS encrypt %u -> %zu\n", context->host, rd32(data + SECBUFFER_SIZE), total);
    return written_out < total ? SEC_E_BUFFER_TOO_SMALL : SEC_E_OK;
}
static uint32_t dtls_decrypt(SspiContext *context, uint64_t desc) {
    uint64_t data = find_secbuffer(desc, SB_DATA);
    if (!data)
        return SEC_E_INVALID_TOKEN;
    uint8_t *in = PTR(rd64(data + SECBUFFER_DATA));
    size_t size = rd32(data + SECBUFFER_SIZE);
    size_t record = dtls_record_len(in, size);
    if (!record) {
        TRACE("[schannel] %s: DTLS decrypt: not a whole record (%zu bytes)\n", context->host, size);
        return SEC_E_INVALID_TOKEN;
    }
    BIO_write(SSL_get_rbio(context->ssl), in, (int)record);
    uint8_t *plain = malloc(record);
    size_t plain_len = 0;
    uint32_t status = SEC_E_OK;
    int got = SSL_read(context->ssl, plain, (int)record);
    if (got > 0) {
        plain_len = (size_t)got;
    } else {
        int error = SSL_get_error(context->ssl, got);
        if (error == SSL_ERROR_ZERO_RETURN) {
            status = SEC_I_CONTEXT_EXPIRED;
        } else if (error != SSL_ERROR_WANT_READ) {
            log_openssl_errors(context, "DTLS decrypt");
            free(plain);
            return SEC_E_DECRYPT_FAILURE;
        }
    }
    BIO_reset(SSL_get_rbio(context->ssl));   // a record OpenSSL dropped (replay, stale epoch) must not linger
    drain(context);
    if (context->out_size) {
        TRACE("[schannel] %s: DTLS reply of %zu bytes after decrypt dropped\n", context->host, context->out_size);
        context->out_size = 0;
    }
    TRACE("[schannel] %s: DTLS decrypt record of %zu bytes (type %u) -> %zu\n", context->host, record, in[0],
          plain_len);
    memcpy(in + DTLS_HEADER, plain, plain_len);
    free(plain);
    uint32_t buffer_count = secbuffer_count(desc);
    uint64_t guest_in = G(in);
    if (buffer_count > 0)
        set_secbuffer(secbuffer_at(desc, 0), SB_HEADER, guest_in, DTLS_HEADER);
    if (buffer_count > 1)
        set_secbuffer(secbuffer_at(desc, 1), SB_DATA, guest_in + DTLS_HEADER, (uint32_t)plain_len);
    if (buffer_count > 2)
        set_secbuffer(secbuffer_at(desc, 2), SB_TRAILER, guest_in + DTLS_HEADER + plain_len,
                      (uint32_t)(record - DTLS_HEADER - plain_len));
    if (buffer_count > 3) {
        if (record < size)
            set_secbuffer(secbuffer_at(desc, 3), SB_EXTRA, guest_in + record, (uint32_t)(size - record));
        else
            set_secbuffer(secbuffer_at(desc, 3), SB_EMPTY, 0, 0);
    }
    return status;
}

#endif

// AcceptSecurityContext(cred, ctx, input, req, dataRep, newCtx, output, attrs, expiry): the DTLS server side
static void AcceptSecurityContext(CPU *c) {
    uint64_t context_handle = A1;
    uint64_t in_desc = A2;
    uint64_t new_context_handle = AN(5);
    uint64_t out_desc = AN(6);
    uint32_t request_flags = (uint32_t)A3;
    if (AN(7))
        wr32(AN(7), request_flags);
    set_expiry(AN(8));
#ifdef RT_OPENSSL
    SspiContext *context = context_of(context_handle);
    if (!context) {
        Cred *credentials = credentials_of(A0);
        if (!credentials) {
            RET(SEC_E_INVALID_HANDLE);
            return;
        }
        context = dtls_new(credentials, NULL, 1, request_flags);
    }
    if (new_context_handle) {
        wr64(new_context_handle + HANDLE_LOWER, G(context));
        wr64(new_context_handle + HANDLE_UPPER, CTX_MAGIC);
    }
    RET(dtls_token(context, in_desc, out_desc, request_flags));
#else
    (void)context_handle;
    (void)in_desc;
    (void)new_context_handle;
    (void)out_desc;
    rt_log("[schannel] AcceptSecurityContext: built without OpenSSL\n");
    RET(SEC_E_UNSUPPORTED_FUNCTION);
#endif
}

// InitializeSecurityContext(cred, ctx, target, req, reserved1,
// dataRep, input, reserved2, newCtx, output, attrs, expiry)
static void initialize_security_context(CPU *c, const char *target) {
    uint64_t context_handle = A1;
    uint64_t in_desc = AN(6);
    uint64_t new_context_handle = AN(8);
    uint64_t out_desc = AN(9);
    uint32_t request_flags = (uint32_t)A3;
    SspiContext *context = context_of(context_handle);
#ifdef RT_OPENSSL
    Cred *credentials = context ? NULL : credentials_of(A0);
    if ((context && context->dtls) || (credentials && (credentials->protocols & DTLS_PROTOCOLS))) {
        if (!context)
            context = dtls_new(credentials, target, 0, request_flags);
        if (new_context_handle) {
            wr64(new_context_handle + HANDLE_LOWER, G(context));
            wr64(new_context_handle + HANDLE_UPPER, CTX_MAGIC);
        }
        if (AN(10))
            wr32(AN(10), request_flags);
        set_expiry(AN(11));
        if (context->shutdown) {
            SSL_shutdown(context->ssl);
            drain(context);
            context->shutdown = 0;
            give_output(context, out_desc, request_flags);
            RET(SEC_E_OK);
            return;
        }
        RET(dtls_token(context, in_desc, out_desc, request_flags));
        return;
    }
#endif
    if (!context) {
        if (!A0 || rd64(A0 + HANDLE_UPPER) != CRED_MAGIC) {
            RET(SEC_E_INVALID_HANDLE);
            return;
        }
        // the host name for SNI and the certificate check: callers may pass a URL ("wss://host:443/path")
        char host[256] = "";
        const char *name = target ? target : "";
        const char *scheme_end = strstr(name, "://");
        if (scheme_end)
            name = scheme_end + 3;
        size_t name_len = strcspn(name, ":/?#");
        if (name_len >= sizeof host)
            name_len = sizeof host - 1;
        memcpy(host, name, name_len);
        host[name_len] = 0;
        HostTls *tls = host_tls_client_new(host);
        if (!tls) {
            rt_log("[schannel] no TLS session for %s\n", host);
            RET(SEC_E_INTERNAL_ERROR);
            return;
        }
        context = calloc(1, sizeof *context);
        context->tls = tls;
        snprintf(context->host, sizeof context->host, "%s", target ? target : "");
        if (new_context_handle) {
            wr64(new_context_handle + HANDLE_LOWER, G(context));
            wr64(new_context_handle + HANDLE_UPPER, CTX_MAGIC);
        }
        HostTlsResult result = host_tls_handshake(context->tls);   // the ClientHello
        if (result != HOST_TLS_WANT_INPUT && result != HOST_TLS_OK) {
            RET(tls_error(context, "handshake", result));
            return;
        }
        give_output(context, out_desc, request_flags);
        if (AN(10))
            wr32(AN(10), request_flags & ~0u);
        set_expiry(AN(11));
        RET(SEC_I_CONTINUE_NEEDED);
        return;
    }
    if (new_context_handle && new_context_handle != context_handle) {
        wr64(new_context_handle + HANDLE_LOWER, G(context));
        wr64(new_context_handle + HANDLE_UPPER, CTX_MAGIC);
    }
    if (AN(10))
        wr32(AN(10), request_flags);
    set_expiry(AN(11));
    if (context->shutdown) {   // after ApplyControlToken(SCHANNEL_SHUTDOWN): the close_notify alert
        host_tls_close(context->tls);
        context->shutdown = 0;
        give_output(context, out_desc, request_flags);
        RET(SEC_E_OK);
        return;
    }
    uint64_t token = in_desc && secbuffer_count(in_desc) ? secbuffer_at(in_desc, 0) : 0;
    const uint8_t *in = token ? PTR(rd64(token + SECBUFFER_DATA)) : NULL;
    size_t size = token ? rd32(token + SECBUFFER_SIZE) : 0;
    size_t offset = 0;
    while (!context->handshake_done) {
        long record = record_len(in + offset, size - offset);
        if (record < 0) {
            rt_log("[schannel] handshake with %s: not a TLS record\n", context->host);
            RET(SEC_E_INVALID_TOKEN);
            return;
        }
        if (!record)
            break;
        host_tls_feed(context->tls, in + offset, (size_t)record);
        offset += (size_t)record;
        HostTlsResult result = host_tls_handshake(context->tls);
        if (result == HOST_TLS_OK) {
            context->handshake_done = 1;
            rt_log("[schannel] TLS with %s established (TLS version %d, cipher 0x%04x)\n", context->host,
                   host_tls_version(context->tls), (unsigned)host_tls_cipher(context->tls));
        } else if (result != HOST_TLS_WANT_INPUT) {
            give_output(context, out_desc, request_flags);
            RET(tls_error(context, "handshake", result));
            return;
        }
    }
    if (!offset && !context->handshake_done) {   // not even one whole record yet
        if (in_desc && secbuffer_count(in_desc) > 1)
            set_secbuffer(secbuffer_at(in_desc, 1), SB_MISSING, 0, 0);
        give_output(context, out_desc, request_flags);
        RET(SEC_E_INCOMPLETE_MESSAGE);
        return;
    }
    if (in_desc && secbuffer_count(in_desc) > 1) {
        uint64_t extra = secbuffer_at(in_desc, 1);
        if (offset < size)
            set_secbuffer(extra, SB_EXTRA, 0, (uint32_t)(size - offset));
        else
            set_secbuffer(extra, SB_EMPTY, 0, 0);
    }
    give_output(context, out_desc, request_flags);
    RET(context->handshake_done ? SEC_E_OK : SEC_I_CONTINUE_NEEDED);
}
static void InitializeSecurityContextA(CPU *c) {
    initialize_security_context(c, A2 ? PTR(A2) : NULL);
}
static void InitializeSecurityContextW(CPU *c) {
    char *target = A2 ? w16_to_utf8(PTR(A2)) : NULL;
    initialize_security_context(c, target);
    free(target);
}

static void DeleteSecurityContext(CPU *c) {
    SspiContext *context = context_of(A0);
    if (!context) {
        RET(SEC_E_INVALID_HANDLE);
        return;
    }
    TRACE("[schannel] %s: context deleted\n", context->host);
    if (context->tls)
        host_tls_free(context->tls);
#ifdef RT_OPENSSL
    if (context->ssl)
        SSL_free(context->ssl);
#endif
    free(context->out);
    free(context->last_flight);
    free(context);
    wr64(A0 + HANDLE_LOWER, 0);
    wr64(A0 + HANDLE_UPPER, 0);
    RET(SEC_E_OK);
}
// ApplyControlToken(ctx, desc): SCHANNEL_SHUTDOWN makes the next InitializeSecurityContext send close_notify
#define SCHANNEL_SHUTDOWN 1
static void ApplyControlToken(CPU *c) {
    SspiContext *context = context_of(A0);
    if (!context) {
        RET(SEC_E_INVALID_HANDLE);
        return;
    }
    uint64_t token = find_secbuffer(A1, SB_TOKEN);
    if (token && rd32(token + SECBUFFER_SIZE) >= 4 && rd32(rd64(token + SECBUFFER_DATA)) == SCHANNEL_SHUTDOWN) {
        context->shutdown = 1;
        TRACE("[schannel] %s: shutdown requested\n", context->host);
    }
    RET(SEC_E_OK);
}

// ---------------- records ----------------
// EncryptMessage(ctx, qop, desc { HEADER, DATA, TRAILER, ... }, seq): the record fills header, data and trailer in turn
static void EncryptMessage(CPU *c) {
    SspiContext *context = context_of(A0);
    if (!context || !context->handshake_done) {
        RET(SEC_E_INVALID_HANDLE);
        return;
    }
#ifdef RT_OPENSSL
    if (context->dtls) {
        RET(dtls_encrypt(context, A2));
        return;
    }
#endif
    uint64_t header = find_secbuffer(A2, SB_HEADER);
    uint64_t data = find_secbuffer(A2, SB_DATA);
    uint64_t trailer = find_secbuffer(A2, SB_TRAILER);
    if (!data) {
        RET(SEC_E_INVALID_TOKEN);
        return;
    }
    size_t processed = 0;
    HostTlsResult result =
        host_tls_write(context->tls, PTR(rd64(data + SECBUFFER_DATA)), rd32(data + SECBUFFER_SIZE), &processed);
    if (result != HOST_TLS_OK) {
        host_tls_output_clear(context->tls);
        RET(tls_error(context, "encrypt", result));
        return;
    }
    // header and data take what they hold, the trailer the rest: laid out back to back when the caller's buffers are
    size_t written_out = 0;
    size_t total;
    const uint8_t *out = host_tls_output(context->tls, &total);
    uint64_t parts[3] = { header, data, trailer };
    for (int i = 0; i < 3; i++) {
        if (!parts[i])
            continue;
        int last = i == 2 || (i == 1 && !trailer);
        size_t left = total - written_out;
        size_t capacity = last ? left : rd32(parts[i] + SECBUFFER_SIZE);
        size_t copied = left < capacity ? left : capacity;
        memcpy(PTR(rd64(parts[i] + SECBUFFER_DATA)), out + written_out, copied);
        wr32(parts[i] + SECBUFFER_SIZE, (uint32_t)copied);
        written_out += copied;
    }
    TRACE("[schannel] %s: encrypt %u bytes -> %zu\n", context->host,
          rd32(data + SECBUFFER_SIZE) ? (uint32_t)processed : 0, total);
    if (written_out < total) {
        rt_log("[schannel] encrypt: %zu record bytes did not fit\n", total - written_out);
        host_tls_output_clear(context->tls);
        RET(SEC_E_BUFFER_TOO_SMALL);
        return;
    }
    host_tls_output_clear(context->tls);
    RET(SEC_E_OK);
}
// DecryptMessage(ctx, desc { DATA, EMPTY, EMPTY, EMPTY }, seq, qop): one record, decrypted in place, becomes
// HEADER, DATA (plaintext), TRAILER, and EXTRA for the bytes after it
static void DecryptMessage(CPU *c) {
    SspiContext *context = context_of(A0);
    if (!context || !context->handshake_done) {
        RET(SEC_E_INVALID_HANDLE);
        return;
    }
#ifdef RT_OPENSSL
    if (context->dtls) {
        RET(dtls_decrypt(context, A1));
        return;
    }
#endif
    uint64_t desc = A1;
    uint64_t data = find_secbuffer(desc, SB_DATA);
    if (!data) {
        RET(SEC_E_INVALID_TOKEN);
        return;
    }
    uint8_t *in = PTR(rd64(data + SECBUFFER_DATA));
    size_t size = rd32(data + SECBUFFER_SIZE);
    long record = record_len(in, size);
    if (record < 0) {
        RET(SEC_E_INVALID_TOKEN);
        return;
    }
    if (!record) {
        uint64_t empty = find_secbuffer(desc, SB_EMPTY);
        if (empty)
            set_secbuffer(
                empty, SB_MISSING, 0,
                (uint32_t)(size < TLS_HEADER ? TLS_HEADER - size : TLS_HEADER + ((size_t)in[3] << 8 | in[4]) - size));
        RET(SEC_E_INCOMPLETE_MESSAGE);
        return;
    }
    host_tls_feed(context->tls, in, (size_t)record);
    uint8_t *plain = malloc((size_t)record);
    size_t plain_len = 0;
    HostTlsResult result;
    for (;;) {
        size_t got = 0;
        result = host_tls_read(context->tls, plain + plain_len, (size_t)record - plain_len, &got);
        plain_len += got;
        if (result != HOST_TLS_OK || plain_len == (size_t)record)
            break;
    }
    uint32_t status = SEC_E_OK;
    if (result == HOST_TLS_CLOSED) {
        status = SEC_I_CONTEXT_EXPIRED;
    } else if (result != HOST_TLS_OK && result != HOST_TLS_WANT_INPUT) {
        free(plain);
        RET(tls_error(context, "decrypt", result));
        return;
    }
    size_t reply_len;
    host_tls_output(context->tls, &reply_len);
    if (reply_len) {
        rt_log("[schannel] %s: post-handshake reply of %zu bytes dropped\n", context->host, reply_len);
        host_tls_output_clear(context->tls);
    }
    TRACE("[schannel] %s: decrypt record of %ld bytes (type %u) -> %zu bytes, result %d, %zu left over\n",
          context->host, record, in[0], plain_len, (int)result, size - (size_t)record);
    if (plain_len && trace_enabled > 0) {
        char text[4097];
        size_t shown = plain_len < 4096 ? plain_len : 4096;
        for (size_t i = 0; i < shown; i++)
            text[i] = plain[i] >= 32 && plain[i] < 127 ? (char)plain[i] : '.';
        text[shown] = 0;
        rt_log("[schannel]   \"%s\"\n", text);
    }
    memcpy(in + TLS_HEADER, plain, plain_len);
    free(plain);
    uint32_t buffer_count = secbuffer_count(desc);
    uint64_t guest_in = G(in);
    if (buffer_count > 0)
        set_secbuffer(secbuffer_at(desc, 0), SB_HEADER, guest_in, TLS_HEADER);
    if (buffer_count > 1)
        set_secbuffer(secbuffer_at(desc, 1), SB_DATA, guest_in + TLS_HEADER, (uint32_t)plain_len);
    if (buffer_count > 2)
        set_secbuffer(secbuffer_at(desc, 2), SB_TRAILER, guest_in + TLS_HEADER + plain_len,
                      (uint32_t)((size_t)record - TLS_HEADER - plain_len));
    if (buffer_count > 3) {
        if ((size_t)record < size)
            set_secbuffer(secbuffer_at(desc, 3), SB_EXTRA, guest_in + (uint64_t)record,
                          (uint32_t)(size - (size_t)record));
        else
            set_secbuffer(secbuffer_at(desc, 3), SB_EMPTY, 0, 0);
    }
    RET(status);
}

// QueryContextAttributes(ctx, attribute, buffer)
#define SECPKG_ATTR_SIZES 0
#define SECPKG_ATTR_STREAM_SIZES 4
#define SECPKG_ATTR_REMOTE_CERT_CONTEXT 0x53
#define SECPKG_ATTR_CONNECTION_INFO 0x5a
#define SP_PROT_TLS1_0_CLIENT 0x80
#define SP_PROT_TLS1_1_CLIENT 0x200
#define SP_PROT_TLS1_2_CLIENT 0x800
#define CALG_AES_128 0x660e
#define CALG_SHA_256 0x800c
#define CALG_ECDH_EPHEM 0xae06
static void QueryContextAttributes(CPU *c) {
    SspiContext *context = context_of(A0);
    if (!context) {
        RET(SEC_E_INVALID_HANDLE);
        return;
    }
    uint32_t attribute = (uint32_t)A1;
    uint64_t buffer = A2;
#ifdef RT_OPENSSL
    if (context->dtls) {
        SSL *ssl = context->ssl;
        switch (attribute) {
        case SECPKG_ATTR_SIZES:
            wr32(buffer, MAX_RECORD_DATA);
            wr32(buffer + 4, 0);
            wr32(buffer + 8, AES_BLOCK);
            wr32(buffer + 12, DTLS_TRAILER);
            break;
        case SECPKG_ATTR_STREAM_SIZES:
            wr32(buffer, DTLS_HEADER);
            wr32(buffer + 4, DTLS_TRAILER);
            wr32(buffer + 8, MAX_RECORD_DATA);
            wr32(buffer + 12, 4);
            wr32(buffer + 16, AES_BLOCK);
            break;
        case SECPKG_ATTR_CONNECTION_INFO: {
            int is_dtls_1_2 = SSL_version(ssl) == DTLS1_2_VERSION;
            if (context->server)
                wr32(buffer, is_dtls_1_2 ? SP_PROT_DTLS1_2_SERVER : SP_PROT_DTLS1_0_SERVER);
            else
                wr32(buffer, is_dtls_1_2 ? SP_PROT_DTLS1_2_CLIENT : SP_PROT_DTLS1_0_CLIENT);
            wr32(buffer + 4, CALG_AES_128);
            wr32(buffer + 8, 128);
            wr32(buffer + 12, CALG_SHA_256);
            wr32(buffer + 16, 256);
            wr32(buffer + 20, CALG_ECDH_EPHEM);
            wr32(buffer + 24, 256);
            break;
        }
        case SECPKG_ATTR_REMOTE_CERT_CONTEXT: {
            X509 *peer_cert = SSL_get1_peer_certificate(ssl);
            uint64_t cert_context = peer_cert ? rt_cert_from_x509(peer_cert) : 0;
            if (peer_cert)
                X509_free(peer_cert);
            TRACE("[schannel] %s: remote certificate %s\n", context->host, cert_context ? "given" : "absent");
            if (!cert_context) {
                RET(SEC_E_NO_CREDENTIALS);
                return;
            }
            wr64(buffer, cert_context);
            break;
        }
        default:
            rt_log("[schannel] DTLS QueryContextAttributes(0x%x) not supported\n", attribute);
            RET(SEC_E_UNSUPPORTED_FUNCTION);
            return;
        }
        RET(SEC_E_OK);
        return;
    }
#endif
    switch (attribute) {
    case SECPKG_ATTR_SIZES:   // { cbMaxToken, cbMaxSignature, cbBlockSize, cbSecurityTrailer }
        wr32(buffer, MAX_RECORD_DATA + TLS_HEADER + TLS_TRAILER);
        wr32(buffer + 4, 0);
        wr32(buffer + 8, AES_BLOCK);
        wr32(buffer + 12, TLS_TRAILER);
        break;
    case SECPKG_ATTR_STREAM_SIZES:   // { cbHeader, cbTrailer, cbMaximumMessage, cBuffers, cbBlockSize }
        wr32(buffer, TLS_HEADER);
        wr32(buffer + 4, TLS_TRAILER);
        wr32(buffer + 8, MAX_RECORD_DATA);
        wr32(buffer + 12, 4);
        wr32(buffer + 16, AES_BLOCK);
        break;
    case SECPKG_ATTR_CONNECTION_INFO: {   // { protocol, cipher, strength, hash, strength, exchange, strength }
        int version = host_tls_version(context->tls);
        wr32(buffer, version == 12   ? SP_PROT_TLS1_2_CLIENT
                     : version == 11 ? SP_PROT_TLS1_1_CLIENT
                                     : SP_PROT_TLS1_0_CLIENT);
        wr32(buffer + 4, CALG_AES_128);
        wr32(buffer + 8, 128);
        wr32(buffer + 12, CALG_SHA_256);
        wr32(buffer + 16, 256);
        wr32(buffer + 20, CALG_ECDH_EPHEM);
        wr32(buffer + 24, 256);
        break;
    }
    default:
        rt_log("[schannel] QueryContextAttributes(0x%x) not supported\n", attribute);
        RET(SEC_E_UNSUPPORTED_FUNCTION);
        return;
    }
    RET(SEC_E_OK);
}
static void FreeContextBuffer(CPU *c) {
    free(PTR(A0));
    RET(SEC_E_OK);
}
static void CompleteAuthToken(CPU *c) {
    RET(SEC_E_UNSUPPORTED_FUNCTION);
}
static void Unsupported(CPU *c) {
    rt_log("[schannel] unsupported SSPI function called (fn 0x%llx)\n", (unsigned long long)c->fn);
    RET(SEC_E_UNSUPPORTED_FUNCTION);
}

// ---------------- the function table ----------------
// SecurityFunctionTable: dwVersion, then 30 function pointers (the A and W tables differ only in string arguments)
typedef struct {
    int slot;
    gfn ansi;
    gfn wide;
    const char *name;
} Slot;
static const Slot slots[] = {
    { 3, AcquireCredentialsHandleA, AcquireCredentialsHandleW, "AcquireCredentialsHandle" },
    { 4, FreeCredentialsHandle, FreeCredentialsHandle, "FreeCredentialsHandle" },
    { 6, InitializeSecurityContextA, InitializeSecurityContextW, "InitializeSecurityContext" },
    { 7, AcceptSecurityContext, AcceptSecurityContext, "AcceptSecurityContext" },
    { 8, CompleteAuthToken, CompleteAuthToken, "CompleteAuthToken" },
    { 9, DeleteSecurityContext, DeleteSecurityContext, "DeleteSecurityContext" },
    { 10, ApplyControlToken, ApplyControlToken, "ApplyControlToken" },
    { 11, QueryContextAttributes, QueryContextAttributes, "QueryContextAttributes" },
    { 16, FreeContextBuffer, FreeContextBuffer, "FreeContextBuffer" },
    { 25, EncryptMessage, EncryptMessage, "EncryptMessage" },
    { 26, DecryptMessage, DecryptMessage, "DecryptMessage" },
};
#define SECURITY_SUPPORT_PROVIDER_INTERFACE_VERSION_4 4
static uint64_t table(int wide) {
    static uint64_t tables[2][32];
    static int built[2];
    if (!built[wide]) {
        tables[wide][0] = SECURITY_SUPPORT_PROVIDER_INTERFACE_VERSION_4;
        for (int i = 1; i < 31; i++)
            tables[wide][i] = rt_host_fn(Unsupported, "secur32!(unsupported)");
        for (size_t k = 0; k < sizeof slots / sizeof *slots; k++)
            tables[wide][slots[k].slot] = rt_host_fn(wide ? slots[k].wide : slots[k].ansi, slots[k].name);
        built[wide] = 1;
    }
    return G(tables[wide]);
}

#define EXPORTS(dll)                                                                                                   \
    void I_##dll##_dll_InitSecurityInterfaceA(CPU *c) {                                                                \
        RET(table(0));                                                                                                 \
    }                                                                                                                  \
    void I_##dll##_dll_InitSecurityInterfaceW(CPU *c) {                                                                \
        RET(table(1));                                                                                                 \
    }                                                                                                                  \
    void I_##dll##_dll_AcquireCredentialsHandleA(CPU *c) {                                                             \
        AcquireCredentialsHandleA(c);                                                                                  \
    }                                                                                                                  \
    void I_##dll##_dll_AcquireCredentialsHandleW(CPU *c) {                                                             \
        AcquireCredentialsHandleW(c);                                                                                  \
    }                                                                                                                  \
    void I_##dll##_dll_FreeCredentialsHandle(CPU *c) {                                                                 \
        FreeCredentialsHandle(c);                                                                                      \
    }                                                                                                                  \
    void I_##dll##_dll_InitializeSecurityContextA(CPU *c) {                                                            \
        InitializeSecurityContextA(c);                                                                                 \
    }                                                                                                                  \
    void I_##dll##_dll_InitializeSecurityContextW(CPU *c) {                                                            \
        InitializeSecurityContextW(c);                                                                                 \
    }                                                                                                                  \
    void I_##dll##_dll_AcceptSecurityContext(CPU *c) {                                                                 \
        AcceptSecurityContext(c);                                                                                      \
    }                                                                                                                  \
    void I_##dll##_dll_CompleteAuthToken(CPU *c) {                                                                     \
        CompleteAuthToken(c);                                                                                          \
    }                                                                                                                  \
    void I_##dll##_dll_DeleteSecurityContext(CPU *c) {                                                                 \
        DeleteSecurityContext(c);                                                                                      \
    }                                                                                                                  \
    void I_##dll##_dll_ApplyControlToken(CPU *c) {                                                                     \
        ApplyControlToken(c);                                                                                          \
    }                                                                                                                  \
    void I_##dll##_dll_QueryContextAttributesA(CPU *c) {                                                               \
        QueryContextAttributes(c);                                                                                     \
    }                                                                                                                  \
    void I_##dll##_dll_QueryContextAttributesW(CPU *c) {                                                               \
        QueryContextAttributes(c);                                                                                     \
    }                                                                                                                  \
    void I_##dll##_dll_FreeContextBuffer(CPU *c) {                                                                     \
        FreeContextBuffer(c);                                                                                          \
    }                                                                                                                  \
    void I_##dll##_dll_EncryptMessage(CPU *c) {                                                                        \
        EncryptMessage(c);                                                                                             \
    }                                                                                                                  \
    void I_##dll##_dll_DecryptMessage(CPU *c) {                                                                        \
        DecryptMessage(c);                                                                                             \
    }
EXPORTS(secur32)
EXPORTS(security)
EXPORTS(sspicli)
