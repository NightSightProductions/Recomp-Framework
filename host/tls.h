// TLS client sessions that work on buffers: the caller moves the bytes between a session and its own socket (win64's
// Schannel does, for games that run TLS over their own sockets). Each OS's version is host/<os>/tls.c, which a target
// adds to its host pieces (HOST_EXTRA in host.mk).
//
// Bytes received from the server go in with host_tls_feed. What the session sends (its handshake messages, encrypted
// records, close_notify) collects in its output, which the caller takes with host_tls_output and then clears. The
// server's certificate is checked against the system's trusted roots and the server name; TLS 1.2 at least.
#pragma once
#include <stddef.h>
#include <stdint.h>

typedef struct HostTls HostTls;

typedef enum {
    HOST_TLS_OK,
    HOST_TLS_WANT_INPUT,         // waiting for more bytes from the server
    HOST_TLS_CLOSED,             // the server closed the session
    HOST_TLS_UNTRUSTED_ROOT,     // the certificate chain doesn't lead to a trusted root
    HOST_TLS_BAD_CERTIFICATE,    // expired, not yet valid, for another name, or malformed
    HOST_TLS_PROTOCOL_ERROR,     // the server broke the protocol
    HOST_TLS_FAILED,             // anything else
} HostTlsResult;

// A session with the server `server_name` (sent as SNI and checked against the certificate; NULL or "" checks only
// the chain). NULL when the host can't make one.
HostTls *host_tls_client_new(const char *server_name);
void host_tls_free(HostTls *tls);

// Hands the session bytes received from the server.
void host_tls_feed(HostTls *tls, const uint8_t *bytes, size_t size);
// Runs the handshake as far as the bytes fed so far allow: HOST_TLS_OK once it is complete.
HostTlsResult host_tls_handshake(HostTls *tls);
// Encrypts data into the output; *written is how much of it was taken.
HostTlsResult host_tls_write(HostTls *tls, const void *data, size_t size, size_t *written);
// Decrypts from the bytes fed into data; *got is how much it filled, also when the result isn't HOST_TLS_OK.
HostTlsResult host_tls_read(HostTls *tls, void *data, size_t size, size_t *got);
// Puts close_notify in the output.
void host_tls_close(HostTls *tls);

// What the session has to send, and forgetting it once sent.
const uint8_t *host_tls_output(HostTls *tls, size_t *size);
void host_tls_output_clear(HostTls *tls);

// The host's own code for the last result that wasn't HOST_TLS_OK, for logs.
int host_tls_error_code(HostTls *tls);
// The negotiated version: 12 for TLS 1.2, 13 for TLS 1.3...; 0 when not known.
int host_tls_version(HostTls *tls);
// The negotiated cipher suite's IANA number, for logs.
uint32_t host_tls_cipher(HostTls *tls);
