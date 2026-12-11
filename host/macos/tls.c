// host/tls.h on macOS: SecureTransport, with I/O callbacks that read the bytes fed in and collect the output.
#pragma clang diagnostic ignored "-Wdeprecated-declarations"   // SecureTransport is deprecated, but still works
#include <Security/SecureTransport.h>
#include <stdlib.h>
#include <string.h>
#include "host/tls.h"

struct HostTls {
    SSLContextRef ssl;
    uint8_t *input;    // fed, not yet read by SecureTransport
    size_t input_size;
    size_t input_read;   // how much of it SecureTransport has read
    uint8_t *output;   // written by SecureTransport, not yet cleared
    size_t output_size;
    size_t output_capacity;
    OSStatus last_error;
};

static OSStatus read_input(SSLConnectionRef connection, void *data, size_t *size) {
    HostTls *tls = (HostTls *)connection;
    size_t available = tls->input_size - tls->input_read;
    size_t copied = *size < available ? *size : available;
    memcpy(data, tls->input + tls->input_read, copied);
    tls->input_read += copied;
    if (tls->input_read == tls->input_size) {
        tls->input_read = 0;
        tls->input_size = 0;
    }
    OSStatus status = copied < *size ? errSSLWouldBlock : noErr;
    *size = copied;
    return status;
}

static OSStatus collect_output(SSLConnectionRef connection, const void *data, size_t *size) {
    HostTls *tls = (HostTls *)connection;
    if (tls->output_size + *size > tls->output_capacity) {
        tls->output_capacity = (tls->output_size + *size) * 2 + 4096;
        tls->output = realloc(tls->output, tls->output_capacity);
    }
    memcpy(tls->output + tls->output_size, data, *size);
    tls->output_size += *size;
    return noErr;
}

static HostTlsResult result_of(HostTls *tls, OSStatus status) {
    if (status == noErr)
        return HOST_TLS_OK;
    tls->last_error = status;
    switch (status) {
    case errSSLWouldBlock:
        return HOST_TLS_WANT_INPUT;
    case errSSLClosedGraceful:
    case errSSLClosedNoNotify:
        return HOST_TLS_CLOSED;
    case errSSLXCertChainInvalid:
    case errSSLUnknownRootCert:
    case errSSLNoRootCert:
        return HOST_TLS_UNTRUSTED_ROOT;
    case errSSLBadCert:
    case errSSLCertExpired:
    case errSSLCertNotYetValid:
    case errSSLHostNameMismatch:
        return HOST_TLS_BAD_CERTIFICATE;
    case errSSLProtocol:
    case errSSLPeerUnexpectedMsg:
        return HOST_TLS_PROTOCOL_ERROR;
    default:
        return HOST_TLS_FAILED;
    }
}

HostTls *host_tls_client_new(const char *server_name) {
    SSLContextRef ssl = SSLCreateContext(NULL, kSSLClientSide, kSSLStreamType);
    if (!ssl)
        return NULL;
    HostTls *tls = calloc(1, sizeof *tls);
    tls->ssl = ssl;
    SSLSetIOFuncs(ssl, read_input, collect_output);
    SSLSetConnection(ssl, tls);
    if (server_name && *server_name)
        SSLSetPeerDomainName(ssl, server_name, strlen(server_name));
    SSLSetProtocolVersionMin(ssl, kTLSProtocol12);
    return tls;
}

void host_tls_free(HostTls *tls) {
    CFRelease(tls->ssl);
    free(tls->input);
    free(tls->output);
    free(tls);
}

void host_tls_feed(HostTls *tls, const uint8_t *bytes, size_t size) {
    if (tls->input_read) {   // drop what was read
        memmove(tls->input, tls->input + tls->input_read, tls->input_size - tls->input_read);
        tls->input_size -= tls->input_read;
        tls->input_read = 0;
    }
    tls->input = realloc(tls->input, tls->input_size + size);
    memcpy(tls->input + tls->input_size, bytes, size);
    tls->input_size += size;
}

HostTlsResult host_tls_handshake(HostTls *tls) {
    return result_of(tls, SSLHandshake(tls->ssl));
}

HostTlsResult host_tls_write(HostTls *tls, const void *data, size_t size, size_t *written) {
    *written = 0;
    return result_of(tls, SSLWrite(tls->ssl, data, size, written));
}

HostTlsResult host_tls_read(HostTls *tls, void *data, size_t size, size_t *got) {
    *got = 0;
    return result_of(tls, SSLRead(tls->ssl, data, size, got));
}

void host_tls_close(HostTls *tls) {
    SSLClose(tls->ssl);
}

const uint8_t *host_tls_output(HostTls *tls, size_t *size) {
    *size = tls->output_size;
    return tls->output;
}

void host_tls_output_clear(HostTls *tls) {
    tls->output_size = 0;
}

int host_tls_error_code(HostTls *tls) {
    return (int)tls->last_error;
}

int host_tls_version(HostTls *tls) {
    SSLProtocol version = kSSLProtocolUnknown;
    SSLGetNegotiatedProtocolVersion(tls->ssl, &version);
    switch (version) {
    case kTLSProtocol1:
        return 10;
    case kTLSProtocol11:
        return 11;
    case kTLSProtocol12:
        return 12;
    case kTLSProtocol13:
        return 13;
    default:
        return 0;
    }
}

uint32_t host_tls_cipher(HostTls *tls) {
    SSLCipherSuite cipher = 0;
    SSLGetNegotiatedCipher(tls->ssl, &cipher);
    return cipher;
}
