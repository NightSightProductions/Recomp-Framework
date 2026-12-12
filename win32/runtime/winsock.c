// Winsock (wsock32 by ordinal, ws2_32 by name) on BSD sockets. A SOCKET is the host file descriptor.
// Translated: sockaddr (Windows has no sa_len byte; AF_INET6 is 23 there), fd_set (count + array of handles,
// done with poll), millisecond SO_RCVTIMEO/SO_SNDTIMEO, FIONBIO/FIONREAD, and errno -> WSAE* codes (in LAST_ERROR,
// which WSAGetLastError returns). Sockets get SO_NOSIGPIPE: a closed peer is an error, never a signal.
#include "rt32.h"
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <poll.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>

#define SOCKET_ERROR 0xFFFFFFFFu
// WSAE* error codes
#define WSAEINTR 10004
#define WSAEACCES 10013
#define WSAEFAULT 10014
#define WSAEINVAL 10022
#define WSAEMFILE 10024
#define WSAEWOULDBLOCK 10035
#define WSAEALREADY 10037
#define WSAENOTSOCK 10038
#define WSAEDESTADDRREQ 10039
#define WSAEMSGSIZE 10040
#define WSAEPROTOTYPE 10041
#define WSAENOPROTOOPT 10042
#define WSAEPROTONOSUPPORT 10043
#define WSAEOPNOTSUPP 10045
#define WSAEAFNOSUPPORT 10047
#define WSAEADDRINUSE 10048
#define WSAEADDRNOTAVAIL 10049
#define WSAENETDOWN 10050
#define WSAENETUNREACH 10051
#define WSAECONNABORTED 10053
#define WSAECONNRESET 10054
#define WSAENOBUFS 10055
#define WSAEISCONN 10056
#define WSAENOTCONN 10057
#define WSAETIMEDOUT 10060
#define WSAECONNREFUSED 10061
#define WSAEHOSTUNREACH 10065
#define WSAHOST_NOT_FOUND 11001
// Windows' address families and socket options
#define WIN_AF_UNSPEC 0
#define WIN_AF_INET 2
#define WIN_AF_INET6 23
#define WIN_SOL_SOCKET 0xFFFF
#define WIN_SO_DEBUG 0x3
#define WIN_SO_SNDTIMEO 0x1005
#define WIN_SO_RCVTIMEO 0x1006
#define WIN_SO_ERROR 0x1007
#define WIN_SO_EXCLUSIVEADDRUSE 0xFFFFFFFBu
#define WIN_FIONBIO 0x8004667Eu
#define WIN_FIONREAD 0x4004667Fu
#define FD_SET_MAX 64   // FD_SETSIZE

// RT_TRACE_NET=1: socket calls, resolver results and the data sent
static int trace = -1;
#define WS_TRACE(...)                                                                                                  \
    do {                                                                                                               \
        if (trace < 0)                                                                                                 \
            trace = getenv("RT_TRACE_NET") != NULL;                                                                    \
        if (trace)                                                                                                     \
            rt_log(__VA_ARGS__);                                                                                       \
    } while (0)

static uint32_t wsa_err(int e) {
    switch (e) {
    case EWOULDBLOCK:
        return WSAEWOULDBLOCK;
    case EINPROGRESS:   // a non-blocking connect reports "would block"
        return WSAEWOULDBLOCK;
    case EALREADY:
        return WSAEALREADY;
    case EBADF:
    case ENOTSOCK:
        return WSAENOTSOCK;
    case EDESTADDRREQ:
        return WSAEDESTADDRREQ;
    case EMSGSIZE:
        return WSAEMSGSIZE;
    case EPROTOTYPE:
        return WSAEPROTOTYPE;
    case ENOPROTOOPT:
        return WSAENOPROTOOPT;
    case EPROTONOSUPPORT:
        return WSAEPROTONOSUPPORT;
    case EOPNOTSUPP:
        return WSAEOPNOTSUPP;
    case EAFNOSUPPORT:
        return WSAEAFNOSUPPORT;
    case EADDRINUSE:
        return WSAEADDRINUSE;
    case EADDRNOTAVAIL:
        return WSAEADDRNOTAVAIL;
    case ENETDOWN:
        return WSAENETDOWN;
    case ENETUNREACH:
        return WSAENETUNREACH;
    case ECONNABORTED:
        return WSAECONNABORTED;
    case ECONNRESET:
        return WSAECONNRESET;
    case ENOBUFS:
        return WSAENOBUFS;
    case EISCONN:
        return WSAEISCONN;
    case ENOTCONN:
        return WSAENOTCONN;
    case ETIMEDOUT:
        return WSAETIMEDOUT;
    case ECONNREFUSED:
        return WSAECONNREFUSED;
    case EHOSTUNREACH:
        return WSAEHOSTUNREACH;
    case EINTR:
        return WSAEINTR;
    case EACCES:
        return WSAEACCES;
    case EFAULT:
        return WSAEFAULT;
    case EMFILE:
        return WSAEMFILE;
    default:
        return WSAEINVAL;
    }
}

static uint32_t fail(void) {
    LAST_ERROR = wsa_err(errno);
    return SOCKET_ERROR;
}

// sockaddr: guest (Windows) <-> host
static socklen_t sa_in(uint32_t g, int glen, struct sockaddr_storage *h) {
    memset(h, 0, sizeof *h);
    if (!g)
        return 0;
    uint16_t family = rd16(g);
    if (family == WIN_AF_INET && glen >= 16) {
        struct sockaddr_in *s = (struct sockaddr_in *)h;
        s->sin_len = sizeof *s;
        s->sin_family = AF_INET;
        memcpy(&s->sin_port, G2H(g + 2), 2);
        memcpy(&s->sin_addr, G2H(g + 4), 4);
        return sizeof *s;
    }
    if (family == WIN_AF_INET6 && glen >= 28) {
        struct sockaddr_in6 *s = (struct sockaddr_in6 *)h;
        s->sin6_len = sizeof *s;
        s->sin6_family = AF_INET6;
        memcpy(&s->sin6_port, G2H(g + 2), 2);
        memcpy(&s->sin6_flowinfo, G2H(g + 4), 4);
        memcpy(&s->sin6_addr, G2H(g + 8), 16);
        memcpy(&s->sin6_scope_id, G2H(g + 24), 4);
        return sizeof *s;
    }
    return 0;
}

static void sa_out(const struct sockaddr_storage *h, uint32_t g, uint32_t glenp) {
    if (!g || !glenp)
        return;
    int capacity = (int)rd32(glenp);
    if (h->ss_family == AF_INET && capacity >= 16) {
        const struct sockaddr_in *s = (const struct sockaddr_in *)h;
        memset(G2H(g), 0, 16);
        wr16(g, WIN_AF_INET);
        memcpy(G2H(g + 2), &s->sin_port, 2);
        memcpy(G2H(g + 4), &s->sin_addr, 4);
        wr32(glenp, 16);
    } else if (h->ss_family == AF_INET6 && capacity >= 28) {
        const struct sockaddr_in6 *s = (const struct sockaddr_in6 *)h;
        memset(G2H(g), 0, 28);
        wr16(g, WIN_AF_INET6);
        memcpy(G2H(g + 2), &s->sin6_port, 2);
        memcpy(G2H(g + 4), &s->sin6_flowinfo, 4);
        memcpy(G2H(g + 8), &s->sin6_addr, 16);
        memcpy(G2H(g + 24), &s->sin6_scope_id, 4);
        wr32(glenp, 28);
    }
}

// a Windows address family as the host's; -1 for one there is no host equivalent of
static int host_af(uint32_t af) {
    return af == WIN_AF_INET    ? AF_INET
           : af == WIN_AF_INET6 ? AF_INET6
           : af == WIN_AF_UNSPEC ? AF_UNSPEC
                                 : -1;
}

// ---- sockets ----
// RT_F_NETWORK clear: no real network. Sockets fail to open (WSAENETDOWN) and names don't resolve (WSAHOST_NOT_FOUND)
static int net_on(void) {
    return (rt_game.features & RT_F_NETWORK) != 0;
}

static uint32_t ws_socket(uint32_t af, uint32_t type, uint32_t proto) {
    if (!net_on()) {
        LAST_ERROR = WSAENETDOWN;
        WS_TRACE("[net] socket: network off (RT_F_NETWORK)");
        return SOCKET_ERROR;   // INVALID_SOCKET
    }
    int family = host_af(af);
    if (family < 0) {
        LAST_ERROR = WSAEAFNOSUPPORT;
        return SOCKET_ERROR;
    }
    int fd = socket(family, (int)type, (int)proto);
    if (fd < 0)
        return fail();
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
    WS_TRACE("[net] socket(%u, %u, %u) -> %d", af, type, proto, fd);
    return (uint32_t)fd;
}

static uint32_t ws_bind(uint32_t s, uint32_t a, uint32_t l) {
    struct sockaddr_storage h;
    socklen_t n = sa_in(a, (int)l, &h);
    if (!n) {
        LAST_ERROR = WSAEAFNOSUPPORT;
        return SOCKET_ERROR;
    }
    return bind((int)s, (struct sockaddr *)&h, n) ? fail() : 0;
}

static uint32_t ws_connect(uint32_t s, uint32_t a, uint32_t l) {
    struct sockaddr_storage h;
    socklen_t n = sa_in(a, (int)l, &h);
    if (!n) {
        LAST_ERROR = WSAEAFNOSUPPORT;
        return SOCKET_ERROR;
    }
    if (h.ss_family == AF_INET) {
        char ip[32];
        inet_ntop(AF_INET, &((struct sockaddr_in *)&h)->sin_addr, ip, sizeof ip);
        WS_TRACE("[net] connect(%u, %s:%u)", s, ip, ntohs(((struct sockaddr_in *)&h)->sin_port));
    }
    uint32_t r = connect((int)s, (struct sockaddr *)&h, n) ? fail() : 0;
    WS_TRACE("[net] connect(%u) -> %d (error %u)", s, (int)r, r ? LAST_ERROR : 0);
    return r;
}

static uint32_t ws_accept(uint32_t s, uint32_t a, uint32_t lp) {
    struct sockaddr_storage h;
    socklen_t n = sizeof h;
    int fd = accept((int)s, (struct sockaddr *)&h, &n);
    if (fd < 0)
        return fail();
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
    sa_out(&h, a, lp);
    return (uint32_t)fd;
}

// getpeername (peer) or getsockname
static uint32_t ws_name(uint32_t s, uint32_t a, uint32_t lp, int peer) {
    struct sockaddr_storage h;
    socklen_t n = sizeof h;
    if ((peer ? getpeername : getsockname)((int)s, (struct sockaddr *)&h, &n))
        return fail();
    sa_out(&h, a, lp);
    return 0;
}

// a byte count, or SOCKET_ERROR with the error set
static uint32_t ws_ret(ssize_t r) {
    return r < 0 ? fail() : (uint32_t)r;
}

static int host_flags(uint32_t f) {
    return (int)(f & 3);   // MSG_OOB 1, MSG_PEEK 2: the same values
}

static uint32_t ws_recvfrom(uint32_t s, uint32_t buf, uint32_t len, uint32_t fl, uint32_t a, uint32_t lp) {
    struct sockaddr_storage h;
    socklen_t n = sizeof h;
    ssize_t r = recvfrom((int)s, len ? G2H(buf) : NULL, len, host_flags(fl), (struct sockaddr *)&h, &n);
    if (r >= 0 && a)
        sa_out(&h, a, lp);
    return ws_ret(r);
}

static uint32_t ws_sendto(uint32_t s, uint32_t buf, uint32_t len, uint32_t fl, uint32_t a, uint32_t l) {
    struct sockaddr_storage h;
    socklen_t n = a ? sa_in(a, (int)l, &h) : 0;
    return ws_ret(sendto((int)s, len ? G2H(buf) : NULL, len, host_flags(fl), n ? (struct sockaddr *)&h : NULL, n));
}

// options: SOL_SOCKET (0xFFFF) and its SO_* values match the BSD ones; timeouts are milliseconds on Windows
static uint32_t ws_setsockopt(uint32_t s, uint32_t level, uint32_t opt, uint32_t val, uint32_t len) {
    WS_TRACE("[net] setsockopt(%u, 0x%x, 0x%x, %u bytes)", s, level, opt, len);
    if (level == WIN_SOL_SOCKET && (opt == WIN_SO_SNDTIMEO || opt == WIN_SO_RCVTIMEO)) {
        uint32_t ms = len >= 4 ? rd32(val) : 0;
        struct timeval tv = {ms / 1000, (ms % 1000) * 1000};
        int host_opt = opt == WIN_SO_SNDTIMEO ? SO_SNDTIMEO : SO_RCVTIMEO;
        return setsockopt((int)s, SOL_SOCKET, host_opt, &tv, sizeof tv) ? fail() : 0;
    }
    if (level == WIN_SOL_SOCKET && (opt == WIN_SO_EXCLUSIVEADDRUSE || opt == WIN_SO_DEBUG))
        return 0;   // accepted
    if (level == 0 /* IPPROTO_IP */)
        return 0;   // winsock-1 IP_* numbering differs: accepted
    int host_level = level == WIN_SOL_SOCKET ? SOL_SOCKET : (int)level;
    return setsockopt((int)s, host_level, (int)opt, len ? G2H(val) : NULL, len) ? fail() : 0;
}

static uint32_t ws_getsockopt(uint32_t s, uint32_t level, uint32_t opt, uint32_t val, uint32_t lenp) {
    WS_TRACE("[net] getsockopt(%u, 0x%x, 0x%x)", s, level, opt);
    int host_level = level == WIN_SOL_SOCKET ? SOL_SOCKET : (int)level;
    if (level == WIN_SOL_SOCKET && opt == WIN_SO_ERROR) {   // reported as the WSAE* code
        int e = 0;
        socklen_t n = sizeof e;
        if (getsockopt((int)s, SOL_SOCKET, SO_ERROR, &e, &n))
            return fail();
        wr32(val, e ? wsa_err(e) : 0);
        if (lenp)
            wr32(lenp, 4);
        return 0;
    }
    if (level == WIN_SOL_SOCKET && (opt == WIN_SO_SNDTIMEO || opt == WIN_SO_RCVTIMEO)) {
        struct timeval tv;
        socklen_t n = sizeof tv;
        if (getsockopt((int)s, SOL_SOCKET, opt == WIN_SO_SNDTIMEO ? SO_SNDTIMEO : SO_RCVTIMEO, &tv, &n))
            return fail();
        wr32(val, (uint32_t)(tv.tv_sec * 1000 + tv.tv_usec / 1000));
        if (lenp)
            wr32(lenp, 4);
        return 0;
    }
    socklen_t n = lenp ? (socklen_t)rd32(lenp) : 0;
    if (getsockopt((int)s, host_level, (int)opt, n ? G2H(val) : NULL, &n))
        return fail();
    if (lenp)
        wr32(lenp, n);
    return 0;
}

static uint32_t ws_ioctl(uint32_t s, uint32_t cmd, uint32_t argp) {
    WS_TRACE("[net] ioctlsocket(%u, 0x%x)", s, cmd);
    if (cmd == WIN_FIONBIO) {
        int fl = fcntl((int)s, F_GETFL);
        if (fl < 0)
            return fail();
        fl = argp && rd32(argp) ? (fl | O_NONBLOCK) : (fl & ~O_NONBLOCK);
        return fcntl((int)s, F_SETFL, fl) ? fail() : 0;
    }
    if (cmd == WIN_FIONREAD) {
        int n = 0;
        if (ioctl((int)s, FIONREAD, &n))
            return fail();
        if (argp)
            wr32(argp, (uint32_t)n);
        return 0;
    }
    LAST_ERROR = WSAEOPNOTSUPP;
    return SOCKET_ERROR;
}

// the handles in a guest fd_set: its count, capped at FD_SETSIZE
static uint32_t set_count(uint32_t set) {
    uint32_t count = rd32(set);
    if (count > FD_SET_MAX)
        count = FD_SET_MAX;
    return count;
}

// select: Windows fd_set = { u_int count; SOCKET fd[64] }, timeval = { long sec, usec } (32-bit). One pollfd per socket
// with the events of every set it is in: macOS poll() mishandles a descriptor listed twice (curl passes its socket in
// both the read and the except set) and reports neither entry ready.
static uint32_t ws_select(uint32_t rs, uint32_t wsets, uint32_t es, uint32_t tvp) {
    struct pollfd pf[3 * FD_SET_MAX];
    int n = 0;
    uint32_t sets[3] = {rs, wsets, es};
    const short ev[3] = {POLLIN, POLLOUT, POLLPRI};
    for (int k = 0; k < 3; k++) {
        if (!sets[k])
            continue;
        uint32_t count = set_count(sets[k]);
        for (uint32_t i = 0; i < count; i++) {
            int fd = (int)rd32(sets[k] + 4 + 4 * i);
            int j = 0;
            while (j < n && pf[j].fd != fd)
                j++;
            if (j == n) {
                if (n == 3 * FD_SET_MAX)
                    continue;
                pf[n].fd = fd;
                pf[n].events = 0;
                pf[n].revents = 0;
                n++;
            }
            pf[j].events |= ev[k];
        }
    }
    int ms = -1;
    if (tvp)
        ms = (int)(rd32(tvp) * 1000 + rd32(tvp + 4) / 1000);
    int r = poll(pf, (nfds_t)n, ms);
    if (r < 0)
        return fail();
    // rewrite each set with only its ready handles
    int total = 0;
    for (int k = 0; k < 3; k++) {
        if (!sets[k])
            continue;
        uint32_t count = set_count(sets[k]);
        uint32_t fds[FD_SET_MAX];
        uint32_t out = 0;
        for (uint32_t i = 0; i < count; i++)
            fds[i] = rd32(sets[k] + 4 + 4 * i);
        for (uint32_t i = 0; i < count; i++) {
            int j = 0;
            while (j < n && pf[j].fd != (int)fds[i])
                j++;
            if (j == n)
                continue;
            short re = pf[j].revents;
            int ready;
            if (k == 0)
                ready = (re & (POLLIN | POLLHUP | POLLERR)) != 0;
            else if (k == 1)
                ready = (re & (POLLOUT | POLLERR | POLLHUP)) != 0;
            else
                ready = (re & POLLPRI) != 0;
            if (ready)
                wr32(sets[k] + 4 + 4 * out++, fds[i]);
        }
        wr32(sets[k], out);
        total += (int)out;
    }
    static int logged;
    if (logged < 12 && r) {
        logged++;
        WS_TRACE("[net] select(%d sockets, %d ms) -> %d set entries ready", n, ms, total);
    }
    return (uint32_t)total;
}

static uint32_t ws_fdisset(uint32_t s, uint32_t set) {
    uint32_t count = set_count(set);
    for (uint32_t i = 0; i < count; i++) {
        if (rd32(set + 4 + 4 * i) == s)
            return 1;
    }
    return 0;
}

// gethostbyname: one per-thread hostent block, as on Windows (valid until the thread's next call)
static __thread uint32_t hostent_blk;
#define HOSTENT_BLOCK_SIZE 1024
#define HOSTENT_MAX_ADDRESSES 8

static uint32_t ws_gethostbyname(const char *name) {
    if (!net_on()) {
        LAST_ERROR = WSAHOST_NOT_FOUND;
        return 0;
    }
    struct addrinfo hints = {0};
    struct addrinfo *res = NULL;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (!name || getaddrinfo(name, NULL, &hints, &res) || !res) {
        LAST_ERROR = WSAHOST_NOT_FOUND;
        WS_TRACE("[net] gethostbyname(%s) -> not found", name ? name : "?");
        return 0;
    }
    if (!hostent_blk)
        hostent_blk = gcalloc(1, HOSTENT_BLOCK_SIZE);
    uint32_t b = hostent_blk;
    memset(G2H(b), 0, HOSTENT_BLOCK_SIZE);
    // layout: hostent (16) | aliases[1] (4) | addr_list[9] (36) | addrs 8 x 4 | name
    uint32_t aliases = b + 16;
    uint32_t list = b + 20;
    uint32_t addrs = b + 56;
    uint32_t name_copy = b + 88;
    snprintf(G2H(name_copy), 900, "%s", name);
    int k = 0;
    for (struct addrinfo *a = res; a && k < HOSTENT_MAX_ADDRESSES; a = a->ai_next) {
        if (a->ai_family != AF_INET)
            continue;
        memcpy(G2H(addrs + 4 * k), &((struct sockaddr_in *)a->ai_addr)->sin_addr, 4);
        wr32(list + 4 * k, addrs + 4 * k);
        k++;
    }
    freeaddrinfo(res);
    wr32(b, name_copy);   // h_name
    wr32(b + 4, aliases);   // h_aliases
    wr16(b + 8, WIN_AF_INET);   // h_addrtype
    wr16(b + 10, 4);   // h_length
    wr32(b + 12, list);   // h_addr_list
    WS_TRACE("[net] gethostbyname(%s) -> %d address(es)", name, k);
    return k ? b : 0;
}

// the data send() sent (its argument 1), printable bytes as they are and the others as \xNN (RT_TRACE_NET)
static void trace_sent(CPU *c, ssize_t size) {
    static int trace_data = -1;
    if (trace_data < 0)
        trace_data = getenv("RT_TRACE_NET") != NULL;
    if (!trace_data)
        return;
    char text[1200];
    int k = 0;
    const uint8_t *data = G2H(ARG(1));
    for (ssize_t i = 0; i < size && k < 1100; i++) {
        k += snprintf(text + k, sizeof text - (size_t)k, data[i] >= 32 && data[i] < 127 ? "%c" : "\\x%02x", data[i]);
    }
    rt_log("[net]   data: %s", text);
}

// ---- wsock32, by ordinal ----
SHIM(wsock32_ord1, 3) {   // accept
    return ws_accept(ARG(0), ARG(1), ARG(2));
}

SHIM(wsock32_ord2, 3) {   // bind
    return ws_bind(ARG(0), ARG(1), ARG(2));
}

SHIM(wsock32_ord3, 1) {   // closesocket
    WS_TRACE("[net] closesocket(%u)", ARG(0));
    return close((int)ARG(0)) ? fail() : 0;
}

SHIM(wsock32_ord4, 3) {   // connect
    return ws_connect(ARG(0), ARG(1), ARG(2));
}

SHIM(wsock32_ord5, 3) {   // getpeername
    return ws_name(ARG(0), ARG(1), ARG(2), 1);
}

SHIM(wsock32_ord6, 3) {   // getsockname
    return ws_name(ARG(0), ARG(1), ARG(2), 0);
}

SHIM(wsock32_ord7, 5) {   // getsockopt
    return ws_getsockopt(ARG(0), ARG(1), ARG(2), ARG(3), ARG(4));
}

SHIM(wsock32_ord8, 1) {   // htonl
    return htonl(ARG(0));
}

SHIM(wsock32_ord9, 1) {   // htons
    return htons((uint16_t)ARG(0));
}

SHIM(wsock32_ord10, 1) {   // inet_addr
    return STR(0) ? (uint32_t)inet_addr(STR(0)) : 0xFFFFFFFFu;
}

SHIM(wsock32_ord12, 3) {   // ioctlsocket
    return ws_ioctl(ARG(0), ARG(1), ARG(2));
}

SHIM(wsock32_ord13, 2) {   // listen
    return listen((int)ARG(0), (int)ARG(1)) ? fail() : 0;
}

SHIM(wsock32_ord14, 1) {   // ntohl
    return ntohl(ARG(0));
}

SHIM(wsock32_ord15, 1) {   // ntohs
    return ntohs((uint16_t)ARG(0));
}

SHIM(wsock32_ord16, 4) {   // recv
    ssize_t r = recv((int)ARG(0), ARG(2) ? G2H(ARG(1)) : NULL, ARG(2), host_flags(ARG(3)));
    if (r != 0 || errno != EAGAIN)
        WS_TRACE("[net] recv(%u, %u) -> %d%s", ARG(0), ARG(2), (int)r,
                 r < 0 && errno == EAGAIN ? " (would block)" : "");
    return ws_ret(r);
}

SHIM(wsock32_ord17, 6) {   // recvfrom
    return ws_recvfrom(ARG(0), ARG(1), ARG(2), ARG(3), ARG(4), ARG(5));
}

SHIM(wsock32_ord18, 5) {   // select
    return ws_select(ARG(1), ARG(2), ARG(3), ARG(4));
}

SHIM(wsock32_ord19, 4) {   // send
    ssize_t r = send((int)ARG(0), ARG(2) ? G2H(ARG(1)) : NULL, ARG(2), host_flags(ARG(3)));
    WS_TRACE("[net] send(%u, %u) -> %d", ARG(0), ARG(2), (int)r);
    if (r > 0)
        trace_sent(c, r);
    return ws_ret(r);
}

SHIM(wsock32_ord20, 6) {   // sendto
    return ws_sendto(ARG(0), ARG(1), ARG(2), ARG(3), ARG(4), ARG(5));
}

SHIM(wsock32_ord21, 5) {   // setsockopt
    return ws_setsockopt(ARG(0), ARG(1), ARG(2), ARG(3), ARG(4));
}

SHIM(wsock32_ord23, 3) {   // socket
    return ws_socket(ARG(0), ARG(1), ARG(2));
}

SHIM(wsock32_ord52, 1) {   // gethostbyname
    return ws_gethostbyname(STR(0));
}

SHIM(wsock32_ord57, 2) {   // gethostname
    char h[256];
    if (gethostname(h, sizeof h))
        snprintf(h, sizeof h, "mac");
    if (strlen(h) + 1 > ARG(1)) {
        LAST_ERROR = WSAEFAULT;
        return SOCKET_ERROR;
    }
    memcpy(G2H(ARG(0)), h, strlen(h) + 1);
    return 0;
}

SHIM(wsock32_ord101, 4) {   // WSAAsyncSelect(s, hwnd, msg, events): no window messages; the socket stays as it is
    return 0;
}

SHIM(wsock32_ord111, 0) {   // WSAGetLastError
    return LAST_ERROR;
}

SHIM(wsock32_ord112, 1) {   // WSASetLastError
    LAST_ERROR = ARG(0);
    return 0;
}

SHIM(wsock32_ord115, 2) {   // WSAStartup(version, WSADATA *): Winsock 2.2
    if (ARG(1)) {
        memset(G2H(ARG(1)), 0, 400);
        wr16(ARG(1), 0x0202);
        wr16(ARG(1) + 2, 0x0202);
    }
    return 0;
}

SHIM(wsock32_ord116, 0) {   // WSACleanup
    return 0;
}

SHIM(wsock32_ord151, 2) {   // __WSAFDIsSet
    return ws_fdisset(ARG(0), ARG(1));
}

// ---- ws2_32, by name ----
SHIM(ws2_32_WSAIoctl, 9) {   // (s, code, in, inlen, out, outlen, *returned, overlapped, completion)
    WS_TRACE("[net] WSAIoctl(%u, 0x%x): not supported", ARG(0), ARG(1));
    if (ARG(6))
        wr32(ARG(6), 0);
    LAST_ERROR = WSAEOPNOTSUPP;
    return SOCKET_ERROR;
}

SHIM(ws2_32_getnameinfo, 7) {   // (sa, salen, host, hostlen, serv, servlen, flags): NI_* values match
    if (!net_on())
        return WSAHOST_NOT_FOUND;
    struct sockaddr_storage h;
    socklen_t n = sa_in(ARG(0), (int)ARG(1), &h);
    if (!n)
        return WSAEAFNOSUPPORT;
    char host[1025] = "";
    char serv[32] = "";
    int r = getnameinfo((struct sockaddr *)&h, n, ARG(2) ? host : NULL, ARG(2) ? sizeof host : 0, ARG(4) ? serv : NULL,
                        ARG(4) ? sizeof serv : 0, (int)ARG(6));
    if (r)
        return WSAHOST_NOT_FOUND;
    if (ARG(2)) {
        if (strlen(host) + 1 > ARG(3))
            return WSAEFAULT;
        memcpy(G2H(ARG(2)), host, strlen(host) + 1);
    }
    if (ARG(4)) {
        if (strlen(serv) + 1 > ARG(5))
            return WSAEFAULT;
        memcpy(G2H(ARG(4)), serv, strlen(serv) + 1);
    }
    return 0;
}

// ---- ws2_32 by ordinal (OpenSSL): the same numbering as wsock32 for 1-23, 51-57, 111-116 ----
SHIM(wsock32_ord22, 2) {   // shutdown: SD_RECEIVE/SEND/BOTH = SHUT_*
    return shutdown((int)ARG(0), (int)ARG(1)) ? fail() : 0;
}

SHIM(wsock32_ord51, 3) {   // gethostbyaddr: not resolved
    LAST_ERROR = WSAHOST_NOT_FOUND;
    return 0;
}

SHIM(wsock32_ord55, 2) {   // getservbyname
    LAST_ERROR = WSAHOST_NOT_FOUND;
    return 0;
}

#define WS2(n)                                                                                                         \
    void I_wsock32_ord##n(CPU *);                                                                                      \
    void I_ws2_32_ord##n(CPU *c) {                                                                                     \
        I_wsock32_ord##n(c);                                                                                           \
    }
WS2(1)
WS2(2)
WS2(3)
WS2(4)
WS2(5)
WS2(6)
WS2(7)
WS2(8)
WS2(9)
WS2(13)
WS2(14)
WS2(15)
WS2(16)
WS2(17)
WS2(18)
WS2(19)
WS2(20)
WS2(21)
WS2(22)
WS2(23)
WS2(51)
WS2(52)
WS2(55)
WS2(57)
WS2(111)
WS2(112)
WS2(151)

// 10-12 differ: ws2_32 has ioctlsocket, inet_addr, inet_ntoa where wsock32 has inet_addr, inet_ntoa, ioctlsocket
SHIM(wsock32_ord11, 1) {   // inet_ntoa(struct in_addr): a buffer of its own (per thread on Windows; one here)
    static uint32_t buf;
    if (!buf)
        buf = gcalloc(1, 16);
    uint32_t a = ARG(0);
    char t[16];
    snprintf(t, sizeof t, "%u.%u.%u.%u", a & 255, a >> 8 & 255, a >> 16 & 255, a >> 24);
    memcpy(G2H(buf), t, strlen(t) + 1);
    return buf;
}

void I_wsock32_ord10(CPU *);
void I_wsock32_ord12(CPU *);

void I_ws2_32_ord10(CPU *c) {
    I_wsock32_ord12(c);
}

void I_ws2_32_ord11(CPU *c) {
    I_wsock32_ord10(c);
}

void I_ws2_32_ord12(CPU *c) {
    I_wsock32_ord11(c);
}

// getaddrinfo / freeaddrinfo: the host's resolver, results as 32-bit ADDRINFOA lists (flags, family, socktype,
// protocol, addrlen, canonname, addr, next) with sockaddr_in copied after each entry.
#define ADDRINFO_FAMILY 4
#define ADDRINFO_SOCKTYPE 8
#define ADDRINFO_PROTOCOL 12
#define ADDRINFO_ADDRLEN 16
#define ADDRINFO_ADDR 24
#define ADDRINFO_NEXT 28
#define ADDRINFO_SIZE 32

// the guest's ADDRINFOA hints as the host's
static void read_hints(uint32_t guest_hints, struct addrinfo *h) {
    h->ai_flags = (int)(rd32(guest_hints) & 0x3);   // AI_PASSIVE, AI_CANONNAME
    uint32_t family = rd32(guest_hints + ADDRINFO_FAMILY);
    h->ai_family = family == WIN_AF_INET6 ? AF_INET6 : family == WIN_AF_INET ? AF_INET : AF_UNSPEC;
    h->ai_socktype = (int)rd32(guest_hints + ADDRINFO_SOCKTYPE);
    h->ai_protocol = (int)rd32(guest_hints + ADDRINFO_PROTOCOL);
}

// one IPv4 result as a guest ADDRINFOA with its sockaddr_in right after it
static uint32_t guest_addrinfo(const struct addrinfo *a) {
    uint32_t e = gcalloc(1, ADDRINFO_SIZE + 16);
    wr32(e + ADDRINFO_FAMILY, WIN_AF_INET);
    wr32(e + ADDRINFO_SOCKTYPE, (uint32_t)a->ai_socktype);
    wr32(e + ADDRINFO_PROTOCOL, (uint32_t)a->ai_protocol);
    wr32(e + ADDRINFO_ADDRLEN, 16);
    const struct sockaddr_in *sin = (const struct sockaddr_in *)a->ai_addr;
    wr16(e + ADDRINFO_SIZE, WIN_AF_INET);
    memcpy(G2H(e + ADDRINFO_SIZE + 2), &sin->sin_port, 2);
    memcpy(G2H(e + ADDRINFO_SIZE + 4), &sin->sin_addr, 4);
    wr32(e + ADDRINFO_ADDR, e + ADDRINFO_SIZE);
    return e;
}

SHIM(ws2_32_getaddrinfo, 4) {   // (node, service, hints, ADDRINFOA **result) -> 0 or a WSA error
    if (!net_on()) {
        if (ARG(3))
            wr32(ARG(3), 0);
        return WSAHOST_NOT_FOUND;
    }
    struct addrinfo h;
    struct addrinfo *res = NULL;
    memset(&h, 0, sizeof h);
    if (ARG(2))
        read_hints(ARG(2), &h);
    if (h.ai_family == AF_UNSPEC)
        h.ai_family = AF_INET;   // IPv4 only: the guest's sockaddrs are IPv4
    int r = getaddrinfo(ARG(0) ? STR(0) : NULL, ARG(1) ? STR(1) : NULL, &h, &res);
    if (r) {
        wr32(ARG(3), 0);
        return WSAHOST_NOT_FOUND;
    }
    uint32_t first = 0;
    uint32_t prev = 0;
    for (struct addrinfo *a = res; a; a = a->ai_next) {
        if (a->ai_family != AF_INET)
            continue;
        uint32_t e = guest_addrinfo(a);
        if (prev)
            wr32(prev + ADDRINFO_NEXT, e);
        else
            first = e;
        prev = e;
    }
    freeaddrinfo(res);
    wr32(ARG(3), first);
    return first ? 0 : WSAHOST_NOT_FOUND;
}

SHIM(ws2_32_freeaddrinfo, 1) {
    for (uint32_t e = ARG(0); e;) {
        uint32_t next = rd32(e + ADDRINFO_NEXT);
        gfree(e);
        e = next;
    }
    return 0;
}
