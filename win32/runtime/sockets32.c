// ws2_32 by ordinal for 32-bit guests: the Winsock entry points old games import by ordinal. SOCKET values are
// host fds; Windows sockaddr has a 16-bit family where macOS has sin_len + an 8-bit family, so addresses are
// converted. The 64-bit runtime's runtime/sockets.c is the reference; this file is the 32-bit ABI version.
#include "rt32.h"
#include <string.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#define INVALID_SOCKET 0xFFFFFFFFu
#define SOCKET_ERROR   0xFFFFFFFFu
#define W_AF_INET 2
#define W_AF_INET6 23

static uint32_t wsa_errno(void) {
    switch (errno) {
    case EWOULDBLOCK: return 10035;   // WSAEWOULDBLOCK
    case EINPROGRESS: return 10035;   // non-blocking connect
    case EALREADY: return 10037;
    case ENOTSOCK: case EBADF: return 10038;
    case EMSGSIZE: return 10040;
    case EINVAL: return 10022;
    case EADDRINUSE: return 10048;
    case EADDRNOTAVAIL: return 10049;
    case ENETDOWN: return 10050;
    case ENETUNREACH: return 10051;
    case ECONNABORTED: return 10053;
    case ECONNRESET: return 10054;
    case ENOBUFS: return 10055;
    case EISCONN: return 10056;
    case ENOTCONN: return 10057;
    case ETIMEDOUT: return 10060;
    case ECONNREFUSED: return 10061;
    case EHOSTUNREACH: return 10065;
    case EAFNOSUPPORT: return 10047;
    case EACCES: return 10013;
    default: return 10004;            // WSAEINTR as a generic failure
    }
}
static int sfd(uint32_t s) { return s == INVALID_SOCKET ? -1 : (int)s; }
static int waf(int af) { return af == W_AF_INET6 ? AF_INET6 : af == W_AF_INET ? AF_INET : af; }
static socklen_t addr_in(uint32_t p, uint32_t len, struct sockaddr_storage *out) {
    memset(out, 0, sizeof *out);
    if (!p || len < 2) return 0;
    uint16_t fam = rd16(p);
    if (fam == W_AF_INET && len >= 16) {
        struct sockaddr_in *a = (struct sockaddr_in *)out;
        a->sin_len = sizeof *a; a->sin_family = AF_INET;
        memcpy(&a->sin_port, G2H(p + 2), 2); memcpy(&a->sin_addr, G2H(p + 4), 4);
        return sizeof *a;
    }
    if (fam == W_AF_INET6 && len >= 28) {
        struct sockaddr_in6 *a = (struct sockaddr_in6 *)out;
        a->sin6_len = sizeof *a; a->sin6_family = AF_INET6;
        memcpy(&a->sin6_port, G2H(p + 2), 2); memcpy(&a->sin6_flowinfo, G2H(p + 4), 4);
        memcpy(&a->sin6_addr, G2H(p + 8), 16); memcpy(&a->sin6_scope_id, G2H(p + 24), 4);
        return sizeof *a;
    }
    return 0;
}
static void addr_out(const struct sockaddr_storage *in, uint32_t p, uint32_t plen) {
    if (!p || !plen) return;
    uint32_t cap = rd32(plen);
    uint8_t buf[28] = { 0 }; uint32_t n = 0;
    if (in->ss_family == AF_INET) {
        const struct sockaddr_in *a = (const struct sockaddr_in *)in;
        buf[0] = W_AF_INET; memcpy(buf + 2, &a->sin_port, 2); memcpy(buf + 4, &a->sin_addr, 4); n = 16;
    } else if (in->ss_family == AF_INET6) {
        const struct sockaddr_in6 *a = (const struct sockaddr_in6 *)in;
        buf[0] = W_AF_INET6; memcpy(buf + 2, &a->sin6_port, 2); memcpy(buf + 4, &a->sin6_flowinfo, 4);
        memcpy(buf + 8, &a->sin6_addr, 16); memcpy(buf + 24, &a->sin6_scope_id, 4); n = 28;
    }
    memcpy(G2H(p), buf, n < cap ? n : cap);
    wr32(plen, n);
}

SHIM(ws2_32_ord23, 3) {   // socket
    int fd = socket(waf((int)ARG(0)), (int)ARG(1), (int)ARG(2));
    if (fd < 0) { LAST_ERROR = wsa_errno(); return INVALID_SOCKET; }
    int one = 1; setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
    return (uint32_t)fd;
}
SHIM(ws2_32_ord1, 3) {   // accept
    struct sockaddr_storage ss; socklen_t sl = sizeof ss;
    int fd = accept(sfd(ARG(0)), (struct sockaddr *)&ss, &sl);
    if (fd < 0) { LAST_ERROR = wsa_errno(); return INVALID_SOCKET; }
    int one = 1; setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
    addr_out(&ss, ARG(1), ARG(2));
    return (uint32_t)fd;
}
SHIM(ws2_32_ord2, 3) {   // bind
    struct sockaddr_storage ss; socklen_t sl = addr_in(ARG(1), ARG(2), &ss);
    if (!sl) { LAST_ERROR = 10022; return SOCKET_ERROR; }
    return bind(sfd(ARG(0)), (struct sockaddr *)&ss, sl) ? (LAST_ERROR = wsa_errno(), SOCKET_ERROR) : 0;
}
SHIM(ws2_32_ord3, 1) { return close(sfd(ARG(0))) ? (LAST_ERROR = wsa_errno(), SOCKET_ERROR) : 0; }   // closesocket
SHIM(ws2_32_ord6, 3) {   // getsockname
    struct sockaddr_storage ss; socklen_t sl = sizeof ss;
    if (getsockname(sfd(ARG(0)), (struct sockaddr *)&ss, &sl)) { LAST_ERROR = wsa_errno(); return SOCKET_ERROR; }
    addr_out(&ss, ARG(1), ARG(2));
    return 0;
}
SHIM(ws2_32_ord9, 1) { return __builtin_bswap16((uint16_t)ARG(0)); }   // htons
SHIM(ws2_32_ord12, 1) {   // inet_ntoa
    static __thread char b[16]; uint32_t a = ARG(0);
    snprintf(b, sizeof b, "%u.%u.%u.%u", a & 0xFF, (a >> 8) & 0xFF, (a >> 16) & 0xFF, (a >> 24) & 0xFF);
    return (uint32_t)(uintptr_t)b;
}
SHIM(ws2_32_ord13, 2) { return listen(sfd(ARG(0)), (int)ARG(1)) ? (LAST_ERROR = wsa_errno(), SOCKET_ERROR) : 0; }
SHIM(ws2_32_ord16, 4) { ssize_t r = recv(sfd(ARG(0)), G2H(ARG(1)), ARG(2), (int)ARG(3)); return r < 0 ? (LAST_ERROR = wsa_errno(), SOCKET_ERROR) : (uint32_t)r; }
SHIM(ws2_32_ord19, 4) { ssize_t r = send(sfd(ARG(0)), G2H(ARG(1)), ARG(2), (int)ARG(3)); return r < 0 ? (LAST_ERROR = wsa_errno(), SOCKET_ERROR) : (uint32_t)r; }
SHIM(ws2_32_ord21, 5) {   // setsockopt: Windows SOL_SOCKET is 0xFFFF
    int level = (int)ARG(1) == 0xFFFF ? SOL_SOCKET : (int)ARG(1);
    return setsockopt(sfd(ARG(0)), level, (int)ARG(2), G2H(ARG(3)), ARG(4)) ? (LAST_ERROR = wsa_errno(), SOCKET_ERROR) : 0;
}
SHIM(ws2_32_ord22, 2) { return shutdown(sfd(ARG(0)), (int)ARG(1)) ? (LAST_ERROR = wsa_errno(), SOCKET_ERROR) : 0; }
SHIM(ws2_32_ord111, 0) { return LAST_ERROR; }   // WSAGetLastError
// gethostbyname(name): one IPv4 address in the 32-bit hostent layout (4-byte pointers)
SHIM(ws2_32_ord52, 1) {
    struct addrinfo hints = { 0 }, *res = NULL;
    hints.ai_family = AF_INET; hints.ai_socktype = SOCK_STREAM;
    if (!STR(0) || getaddrinfo(STR(0), NULL, &hints, &res) || !res) { LAST_ERROR = 11001; return 0; }
    struct sockaddr_in *a = (struct sockaddr_in *)res->ai_addr;
    static uint32_t hostent_p, name_p, addr_p, alias_p, list0_p;
    if (!hostent_p) {
        hostent_p = gcalloc(1, 16); name_p = gcalloc(1, 256);
        addr_p = gcalloc(1, 4); alias_p = gcalloc(1, 4); list0_p = gcalloc(1, 8);
        wr32(list0_p, addr_p); wr32(list0_p + 4, 0);
        wr32(hostent_p + 0, name_p);     // h_name
        wr32(hostent_p + 4, alias_p);    // h_aliases
        wr16(hostent_p + 8, W_AF_INET);  // h_addrtype
        wr16(hostent_p + 10, 4);         // h_length
        wr32(hostent_p + 12, list0_p);   // h_addr_list
    }
    snprintf(G2H(name_p), 256, "%s", STR(0));
    memcpy(G2H(addr_p), &a->sin_addr, 4);
    freeaddrinfo(res);
    return hostent_p;
}
SHIM(ws2_32_ord57, 2) {   // gethostname
    return gethostname(G2H(ARG(0)), ARG(1)) ? (LAST_ERROR = wsa_errno(), SOCKET_ERROR) : 0;
}
