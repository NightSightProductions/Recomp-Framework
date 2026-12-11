// wsock32.dll (imported by ordinal) on BSD sockets, plus iphlpapi's adapter query.
// Ordinals 1-23 are alphabetical: ... 9 htons, 10 inet_addr, 11 inet_ntoa, 12 ioctlsocket, 13 listen ...
// SOCKET values are host fds. Windows sockaddr has a 16-bit family where macOS has sin_len + an 8-bit
// family; fd_set is a counted SOCKET array; timeval fields are 32-bit; SO_RCVTIMEO/SNDTIMEO are DWORD ms.
#include "rt.h"
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

#define INVALID_SOCKET 0xFFFFFFFFFFFFFFFFull
#define SOCKET_ERROR 0xFFFFFFFFu
#define W_AF_INET6 23

enum {
    WSAEINTR = 10004,
    WSAEACCES = 10013,
    WSAEINVAL = 10022,
    WSAEMFILE = 10024,
    WSAEWOULDBLOCK = 10035,
    WSAEALREADY = 10037,
    WSAENOTSOCK = 10038,
    WSAEMSGSIZE = 10040,
    WSAESOCKTNOSUPPORT = 10044,
    WSAEAFNOSUPPORT = 10047,
    WSAEADDRINUSE = 10048,
    WSAEADDRNOTAVAIL = 10049,
    WSAENETDOWN = 10050,
    WSAENETUNREACH = 10051,
    WSAECONNABORTED = 10053,
    WSAECONNRESET = 10054,
    WSAENOBUFS = 10055,
    WSAEISCONN = 10056,
    WSAENOTCONN = 10057,
    WSAETIMEDOUT = 10060,
    WSAECONNREFUSED = 10061,
    WSAEHOSTUNREACH = 10065,
    WSATYPE_NOT_FOUND = 10109,
    WSAHOST_NOT_FOUND = 11001,
    WSATRY_AGAIN = 11002,
    WSANO_RECOVERY = 11003,
    WSA_NOT_ENOUGH_MEMORY = 8,
};

static uint32_t wsa_err(int error) {
    switch (error) {
    case EWOULDBLOCK:   // EAGAIN
        return WSAEWOULDBLOCK;
    case EINPROGRESS:   // non-blocking connect: Windows reports WOULDBLOCK
        return WSAEWOULDBLOCK;
    case EALREADY:
        return WSAEALREADY;
    case ENOTSOCK:
    case EBADF:
        return WSAENOTSOCK;
    case EMSGSIZE:
        return WSAEMSGSIZE;
    case EINVAL:
        return WSAEINVAL;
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
    case EAFNOSUPPORT:
        return WSAEAFNOSUPPORT;
    case EACCES:
        return WSAEACCES;
    default:
        return WSAEINTR;   // as a generic failure
    }
}
static uint32_t fail(void) {
    set_last_error(wsa_err(errno));
    return SOCKET_ERROR;
}

// guest sockaddr -> host; returns the host length (0 if unsupported)
static socklen_t addr_in(uint64_t guest_addr, uint32_t len, struct sockaddr_storage *out) {
    memset(out, 0, sizeof *out);
    if (!guest_addr || len < 2)
        return 0;
    uint16_t family = rd16(guest_addr);
    if (family == AF_INET && len >= 16) {
        struct sockaddr_in *host = (struct sockaddr_in *)out;
        host->sin_len = sizeof *host;
        host->sin_family = AF_INET;
        memcpy(&host->sin_port, PTR(guest_addr + 2), 2);
        memcpy(&host->sin_addr, PTR(guest_addr + 4), 4);
        return sizeof *host;
    }
    if (family == W_AF_INET6 && len >= 28) {   // sin6_port +2, sin6_flowinfo +4, sin6_addr +8, sin6_scope_id +24
        struct sockaddr_in6 *host = (struct sockaddr_in6 *)out;
        host->sin6_len = sizeof *host;
        host->sin6_family = AF_INET6;
        memcpy(&host->sin6_port, PTR(guest_addr + 2), 2);
        memcpy(&host->sin6_flowinfo, PTR(guest_addr + 4), 4);
        memcpy(&host->sin6_addr, PTR(guest_addr + 8), 16);
        memcpy(&host->sin6_scope_id, PTR(guest_addr + 24), 4);
        return sizeof *host;
    }
    return 0;
}
// host sockaddr -> guest buffer with in/out length
static void addr_out(const struct sockaddr_storage *in, uint64_t guest_addr, uint64_t guest_len) {
    if (!guest_addr || !guest_len)
        return;
    uint32_t capacity = rd32(guest_len);
    uint8_t buf[28] = { 0 };
    uint32_t length = 0;
    if (in->ss_family == AF_INET) {
        const struct sockaddr_in *host = (const struct sockaddr_in *)in;
        buf[0] = AF_INET;
        memcpy(buf + 2, &host->sin_port, 2);
        memcpy(buf + 4, &host->sin_addr, 4);
        length = 16;
    } else if (in->ss_family == AF_INET6) {
        const struct sockaddr_in6 *host = (const struct sockaddr_in6 *)in;
        buf[0] = W_AF_INET6;
        memcpy(buf + 2, &host->sin6_port, 2);
        memcpy(buf + 4, &host->sin6_flowinfo, 4);
        memcpy(buf + 8, &host->sin6_addr, 16);
        memcpy(buf + 24, &host->sin6_scope_id, 4);
        length = 28;
    }
    memcpy(PTR(guest_addr), buf, length < capacity ? length : capacity);
    wr32(guest_len, length);
}
static void net_addr_str(const struct sockaddr_storage *addr, char *out, size_t size) {
    char ip[INET6_ADDRSTRLEN] = "?";
    int port = 0;
    if (addr->ss_family == AF_INET) {
        inet_ntop(AF_INET, &((const struct sockaddr_in *)addr)->sin_addr, ip, sizeof ip);
        port = ntohs(((const struct sockaddr_in *)addr)->sin_port);
    } else if (addr->ss_family == AF_INET6) {
        inet_ntop(AF_INET6, &((const struct sockaddr_in6 *)addr)->sin6_addr, ip, sizeof ip);
        port = ntohs(((const struct sockaddr_in6 *)addr)->sin6_port);
    }
    snprintf(out, size, "%s:%d", ip, port);
}
static int sfd(uint64_t socket_value) {
    return socket_value == INVALID_SOCKET ? -1 : (int)socket_value;
}
// RT_NET_TRACE=1: log socket setup and the first receive on each socket (with its blocking mode)
static int net_trace = -1;
#define NET_LOG(...)                                                                                                   \
    do {                                                                                                               \
        if (net_trace < 0)                                                                                             \
            net_trace = getenv("RT_NET_TRACE") != NULL;                                                                \
        if (net_trace)                                                                                                 \
            rt_log(__VA_ARGS__);                                                                                       \
    } while (0)

// #115 WSAStartup(version, WSADATA*) / #116 WSACleanup / #111 WSAGetLastError / #112 WSASetLastError
// WSADATA (x64): wVersion, wHighVersion, iMaxSockets, iMaxUdpDg, lpVendorInfo, szDescription[257], szSystemStatus[129]
#define WSADATA_SIZE 408
#define WSADATA_VERSION 0
#define WSADATA_HIGH_VERSION 2
#define WSADATA_MAX_SOCKETS 4
#define WSADATA_MAX_UDP 6
#define WSADATA_DESCRIPTION 16
#define WSADATA_STATUS 273
#define WINSOCK_2_2 0x0202
void I_wsock32_dll__115(CPU *c) {
    uint64_t wsadata = A1;
    if (wsadata) {
        memset(PTR(wsadata), 0, WSADATA_SIZE);
        wr16(wsadata + WSADATA_VERSION, WINSOCK_2_2);
        wr16(wsadata + WSADATA_HIGH_VERSION, WINSOCK_2_2);
        wr16(wsadata + WSADATA_MAX_SOCKETS, 32767);
        wr16(wsadata + WSADATA_MAX_UDP, 65467);
        strcpy(PTR(wsadata + WSADATA_DESCRIPTION), "WinSock 2.0");
        strcpy(PTR(wsadata + WSADATA_STATUS), "Running");
    }
    RET(0);
}
void I_wsock32_dll__116(CPU *c) {
    RET(0);
}
void I_wsock32_dll__111(CPU *c) {
    RET(get_last_error());
}
void I_wsock32_dll__112(CPU *c) {
    set_last_error((uint32_t)A0);
}
// #23 socket(af, type, protocol)
void I_wsock32_dll__23(CPU *c) {
    int af = (int)A0 == W_AF_INET6 ? AF_INET6 : (int)A0;
    int fd = socket(af, (int)A1, (int)A2);
    if (fd < 0) {
        set_last_error(wsa_err(errno));
        RET(INVALID_SOCKET);
        return;
    }
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
    NET_LOG("[net] socket(af %d, type %d, proto %d) -> %d\n", (int)A0, (int)A1, (int)A2, fd);
    RET((uint64_t)fd);
}
static void ws_forget(int fd);
static void ws_connecting(int fd);
static void ws_write_blocked(int fd);
static void ws_rearm(int fd, uint32_t bits);
void rt_ovl_cancel(int fd);
void I_wsock32_dll__3(CPU *c) {   // closesocket
    NET_LOG("[net] closesocket(%d)\n", sfd(A0));
    ws_forget(sfd(A0));
    rt_ovl_cancel(sfd(A0));
    RET(close(sfd(A0)) ? fail() : 0);
}
// #2 bind(s, addr, len) / #4 connect(s, addr, len)
static void addr_call(CPU *c, int is_connect) {
    struct sockaddr_storage addr;
    socklen_t len = addr_in(A1, (uint32_t)A2, &addr);
    if (!len) {
        set_last_error(WSAEAFNOSUPPORT);
        RET(SOCKET_ERROR);
        return;
    }
    if (is_connect)
        ws_connecting(sfd(A0));
    int result =
        is_connect ? connect(sfd(A0), (struct sockaddr *)&addr, len) : bind(sfd(A0), (struct sockaddr *)&addr, len);
    {
        char text[64];
        net_addr_str(&addr, text, sizeof text);
        NET_LOG("[net] %s(%d, %s) -> %d (errno %d)\n", is_connect ? "connect" : "bind", sfd(A0), text, result,
                result ? errno : 0);
    }
    RET(result ? fail() : 0);
}
void I_wsock32_dll__2(CPU *c) {
    addr_call(c, 0);
}
void I_wsock32_dll__4(CPU *c) {
    addr_call(c, 1);
}
// #6 getsockname(s, addr, *len) / #5 getpeername
static void name_call(CPU *c, int peer) {
    struct sockaddr_storage addr;
    socklen_t len = sizeof addr;
    int result = peer ? getpeername(sfd(A0), (struct sockaddr *)&addr, &len)
                      : getsockname(sfd(A0), (struct sockaddr *)&addr, &len);
    if (result) {
        RET(fail());
        return;
    }
    addr_out(&addr, A1, A2);
    RET(0);
}
void I_wsock32_dll__6(CPU *c) {
    name_call(c, 0);
}
void I_wsock32_dll__5(CPU *c) {
    name_call(c, 1);
}
// #12 ioctlsocket(s, cmd, *arg): FIONBIO, FIONREAD (Windows' values, which macOS's macros don't share)
#define W_FIONBIO 0x8004667Eu
#define W_FIONREAD 0x4004667Fu
void I_wsock32_dll__12(CPU *c) {
    int fd = sfd(A0);
    uint32_t cmd = (uint32_t)A1;
    NET_LOG("[net] ioctlsocket(%d, 0x%x, %u)\n", fd, cmd, A2 ? rd32(A2) : 0);
    if (cmd == W_FIONBIO) {
        int flags = fcntl(fd, F_GETFL);
        if (flags < 0 || fcntl(fd, F_SETFL, rd32(A2) ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK))) {
            RET(fail());
            return;
        }
        RET(0);
        return;
    }
    if (cmd == W_FIONREAD) {
        int available = 0;
        if (ioctl(fd, FIONREAD, &available)) {
            RET(fail());
            return;
        }
        wr32(A2, (uint32_t)available);
        RET(0);
        return;
    }
    set_last_error(WSAEINVAL);
    RET(SOCKET_ERROR);
}
// #21 setsockopt(s, level, name, value, len) / #7 getsockopt(s, level, name, value, *len)
// Windows' option numbers
#define W_SOL_SOCKET 0xFFFF
#define W_SO_REUSEADDR 0x0004
#define W_SO_KEEPALIVE 0x0008
#define W_SO_BROADCAST 0x0020
#define W_SO_LINGER 0x0080
#define W_SO_SNDBUF 0x1001
#define W_SO_RCVBUF 0x1002
#define W_SO_SNDTIMEO 0x1005
#define W_SO_RCVTIMEO 0x1006
#define W_SO_ERROR 0x1007
#define W_SO_TYPE 0x1008
#define W_SO_EXCLUSIVEADDRUSE ((int)0xFFFFFFFBu)   // ~SO_REUSEADDR
#define W_TCP_NODELAY 1
#define W_IP_TTL 4
// how an option's value is passed: not at all (unknown: ignored), as is, or as a DWORD of milliseconds
enum { OPT_IGNORED, OPT_PLAIN, OPT_MILLISECONDS };
static int map_opt(int level, int name, int *host_level, int *host_name) {
    *host_level = level == W_SOL_SOCKET ? SOL_SOCKET : level;
    *host_name = name;
    if (level == W_SOL_SOCKET) {
        switch (name) {
        case W_SO_REUSEADDR:
            *host_name = SO_REUSEADDR;
            return OPT_PLAIN;
        case W_SO_BROADCAST:
            *host_name = SO_BROADCAST;
            return OPT_PLAIN;
        case W_SO_KEEPALIVE:
            *host_name = SO_KEEPALIVE;
            return OPT_PLAIN;
        case W_SO_LINGER:
            *host_name = SO_LINGER;
            return OPT_PLAIN;
        case W_SO_SNDBUF:
            *host_name = SO_SNDBUF;
            return OPT_PLAIN;
        case W_SO_RCVBUF:
            *host_name = SO_RCVBUF;
            return OPT_PLAIN;
        case W_SO_SNDTIMEO:
            *host_name = SO_SNDTIMEO;
            return OPT_MILLISECONDS;
        case W_SO_RCVTIMEO:
            *host_name = SO_RCVTIMEO;
            return OPT_MILLISECONDS;
        case W_SO_ERROR:
            *host_name = SO_ERROR;
            return OPT_PLAIN;
        case W_SO_TYPE:
            *host_name = SO_TYPE;
            return OPT_PLAIN;
        case W_SO_EXCLUSIVEADDRUSE:   // no equivalent; accepted
            return OPT_IGNORED;
        default:
            return OPT_IGNORED;
        }
    }
    if (level == IPPROTO_TCP && name == W_TCP_NODELAY) {
        *host_name = TCP_NODELAY;
        return OPT_PLAIN;
    }
    if (level == IPPROTO_IP && name == W_IP_TTL) {
        *host_name = IP_TTL;
        return OPT_PLAIN;
    }
    return OPT_IGNORED;
}
void I_wsock32_dll__21(CPU *c) {
    int host_level;
    int host_name;
    int kind = map_opt((int)A1, (int)A2, &host_level, &host_name);
    if (kind == OPT_IGNORED) {   // unknown options are accepted and ignored
        RET(0);
        return;
    }
    int result;
    if (kind == OPT_MILLISECONDS) {
        uint32_t ms = rd32(A3);
        struct timeval tv = { ms / 1000, (int)(ms % 1000) * 1000 };
        result = setsockopt(sfd(A0), host_level, host_name, &tv, sizeof tv);
    } else if (host_name == SO_LINGER) {
        struct linger linger_value = { rd16(A3), rd16(A3 + 2) };
        result = setsockopt(sfd(A0), host_level, host_name, &linger_value, sizeof linger_value);
    } else {
        int value = (uint32_t)AN(4) >= 4 ? (int)rd32(A3) : rd8(A3);
        result = setsockopt(sfd(A0), host_level, host_name, &value, sizeof value);
    }
    RET(result ? fail() : 0);
}
void I_wsock32_dll__7(CPU *c) {
    int host_level;
    int host_name;
    int kind = map_opt((int)A1, (int)A2, &host_level, &host_name);
    uint64_t out = A3;
    uint64_t len_out = AN(4);
    if (kind == OPT_IGNORED) {
        if (rd32(len_out) >= 4) {
            wr32(out, 0);
            wr32(len_out, 4);
        }
        RET(0);
        return;
    }
    if (kind == OPT_MILLISECONDS) {
        struct timeval tv;
        socklen_t size = sizeof tv;
        if (getsockopt(sfd(A0), host_level, host_name, &tv, &size)) {
            RET(fail());
            return;
        }
        wr32(out, (uint32_t)(tv.tv_sec * 1000 + tv.tv_usec / 1000));
        wr32(len_out, 4);
        RET(0);
        return;
    }
    int value = 0;
    socklen_t size = sizeof value;
    if (getsockopt(sfd(A0), host_level, host_name, &value, &size)) {
        RET(fail());
        return;
    }
    if (host_name == SO_ERROR)
        value = value ? (int)wsa_err(value) : 0;
    wr32(out, (uint32_t)value);
    wr32(len_out, 4);
    RET(0);
}
// #16 recv(s, buf, len, flags) / #19 send(s, buf, len, flags): MSG_OOB 1, MSG_PEEK 2 match
void I_wsock32_dll__16(CPU *c) {
    ws_rearm(sfd(A0), 1 | 32);
    ssize_t received = recv(sfd(A0), PTR(A1), (size_t)(int32_t)A2, (int)A3 & 3);
    RET(received < 0 ? fail() : (uint32_t)received);
}
void I_wsock32_dll__19(CPU *c) {
    ssize_t sent = send(sfd(A0), PTR(A1), (size_t)(int32_t)A2, (int)A3 & 1);
    if (sent < 0 && errno == EWOULDBLOCK)
        ws_write_blocked(sfd(A0));
    RET(sent < 0 ? fail() : (uint32_t)sent);
}
// #17 recvfrom(s, buf, len, flags, from, *fromlen)
void I_wsock32_dll__17(CPU *c) {
    struct sockaddr_storage from_addr;
    socklen_t from_len = sizeof from_addr;
    {
        static uint8_t seen[1024];
        int fd = sfd(A0);
        if (fd >= 0 && fd < 1024 && !seen[fd]) {
            seen[fd] = 1;
            NET_LOG("[net] first recvfrom(%d, flags %d): %s\n", fd, (int)A3,
                    (fcntl(fd, F_GETFL) & O_NONBLOCK) ? "non-blocking" : "BLOCKING");
        }
    }
    ws_rearm(sfd(A0), 1 | 32);   // FD_READ, FD_CLOSE: re-enabled by a receive
    ssize_t received =
        recvfrom(sfd(A0), PTR(A1), (size_t)(int32_t)A2, (int)A3 & 3, (struct sockaddr *)&from_addr, &from_len);
    if (received >= 0 || errno != EWOULDBLOCK) {
        static int logged;
        if (logged < 200) {
            logged++;
            char text[64] = "?";
            net_addr_str(&from_addr, text, sizeof text);
            NET_LOG("[net] recvfrom(%d) -> %zd from %s%s\n", sfd(A0), received, text,
                    received < 0 ? strerror(errno) : "");
        }
    }
    if (received < 0) {
        RET(fail());
        return;
    }
    addr_out(&from_addr, AN(4), AN(5));
    RET((uint32_t)received);
}
// #20 sendto(s, buf, len, flags, to, tolen)
void I_wsock32_dll__20(CPU *c) {
    struct sockaddr_storage to_addr;
    socklen_t to_len = addr_in(AN(4), (uint32_t)AN(5), &to_addr);
    ssize_t sent = to_len
                       ? sendto(sfd(A0), PTR(A1), (size_t)(int32_t)A2, (int)A3 & 1, (struct sockaddr *)&to_addr, to_len)
                       : send(sfd(A0), PTR(A1), (size_t)(int32_t)A2, (int)A3 & 1);
    if (sent < 0 && errno == EWOULDBLOCK)
        ws_write_blocked(sfd(A0));
    {
        static int logged;
        if (logged < 200) {
            logged++;
            char text[64] = "?";
            if (to_len)
                net_addr_str(&to_addr, text, sizeof text);
            NET_LOG("[net] sendto(%d, %d bytes, %s) -> %zd%s%s\n", sfd(A0), (int)A2, text, sent, sent < 0 ? " " : "",
                    sent < 0 ? strerror(errno) : "");
        }
    }
    RET(sent < 0 ? fail() : (uint32_t)sent);
}
// #18 select(nfds, read, write, except, timeval*): fd_set = { u_int fd_count; SOCKET fd_array[64] } (x64: array at +8)
#define W_FD_SETSIZE 64
#define FD_ARRAY 8
#define TIMEVAL_USEC 4
static int set_in(uint64_t guest_set, fd_set *host_set, int *maxfd) {
    FD_ZERO(host_set);
    if (!guest_set)
        return 0;
    uint32_t count = rd32(guest_set);
    if (count > W_FD_SETSIZE)
        count = W_FD_SETSIZE;
    for (uint32_t i = 0; i < count; i++) {
        int fd = (int)rd64(guest_set + FD_ARRAY + 8ull * i);
        if (fd >= 0 && fd < FD_SETSIZE) {
            FD_SET(fd, host_set);
            if (fd > *maxfd)
                *maxfd = fd;
        }
    }
    return 1;
}
static void set_out(uint64_t guest_set, fd_set *host_set) {
    if (!guest_set)
        return;
    uint32_t count = rd32(guest_set);
    uint32_t kept = 0;
    if (count > W_FD_SETSIZE)
        count = W_FD_SETSIZE;
    for (uint32_t i = 0; i < count; i++) {
        uint64_t fd = rd64(guest_set + FD_ARRAY + 8ull * i);
        if ((int)fd >= 0 && (int)fd < FD_SETSIZE && FD_ISSET((int)fd, host_set))
            wr64(guest_set + FD_ARRAY + 8ull * kept++, fd);
    }
    wr32(guest_set, kept);
}
void I_wsock32_dll__18(CPU *c) {
    fd_set read_set, write_set, except_set;
    int maxfd = -1;
    {
        static int n;
        if (n < 5) {
            n++;
            NET_LOG("[net] select(read %u, write %u, except %u, timeout %s)\n", A1 ? rd32(A1) : 0, A2 ? rd32(A2) : 0,
                    A3 ? rd32(A3) : 0, AN(4) ? "set" : "none");
        }
    }
    set_in(A1, &read_set, &maxfd);
    set_in(A2, &write_set, &maxfd);
    set_in(A3, &except_set, &maxfd);
    struct timeval tv;
    struct timeval *timeout = NULL;
    if (AN(4)) {
        tv.tv_sec = (int32_t)rd32(AN(4));
        tv.tv_usec = (int32_t)rd32(AN(4) + TIMEVAL_USEC);
        timeout = &tv;
    }
    int n = select(maxfd + 1, A1 ? &read_set : NULL, A2 ? &write_set : NULL, A3 ? &except_set : NULL, timeout);
    if (n < 0) {
        RET(fail());
        return;
    }
    set_out(A1, &read_set);
    set_out(A2, &write_set);
    set_out(A3, &except_set);
    RET((uint32_t)n);
}
// #1 accept(s, addr, *len) / #13 listen(s, backlog) / #22 shutdown(s, how): SD_RECEIVE 0, SD_SEND 1, SD_BOTH 2 match
void I_wsock32_dll__1(CPU *c) {
    struct sockaddr_storage peer;
    socklen_t peer_len = sizeof peer;
    ws_rearm(sfd(A0), 8);   // FD_ACCEPT
    int fd = accept(sfd(A0), (struct sockaddr *)&peer, &peer_len);
    if (fd < 0) {
        set_last_error(wsa_err(errno));
        RET(INVALID_SOCKET);
        return;
    }
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
    addr_out(&peer, A1, A2);
    RET((uint64_t)fd);
}
void I_wsock32_dll__13(CPU *c) {
    RET(listen(sfd(A0), (int)A1) ? fail() : 0);
}
void I_wsock32_dll__22(CPU *c) {
    RET(shutdown(sfd(A0), (int)A1) ? fail() : 0);
}
// #8 htonl, #9 htons, #14 ntohl, #15 ntohs
void I_wsock32_dll__8(CPU *c) {
    RET(__builtin_bswap32((uint32_t)A0));
}
void I_wsock32_dll__9(CPU *c) {
    RET(__builtin_bswap16((uint16_t)A0));
}
void I_wsock32_dll__14(CPU *c) {
    RET(__builtin_bswap32((uint32_t)A0));
}
void I_wsock32_dll__15(CPU *c) {
    RET(__builtin_bswap16((uint16_t)A0));
}
// #11 inet_ntoa(in_addr by value) -> per-thread static string
void I_wsock32_dll__11(CPU *c) {
    static __thread char buf[16];
    uint32_t addr = (uint32_t)A0;
    snprintf(buf, sizeof buf, "%u.%u.%u.%u", addr & 0xFF, (addr >> 8) & 0xFF, (addr >> 16) & 0xFF, addr >> 24);
    RET(G(buf));
}
// #10 inet_addr("a.b.c.d")
void I_wsock32_dll__10(CPU *c) {
    struct in_addr addr;
    RET(inet_aton(PTR(A0), &addr) ? addr.s_addr : INADDR_NONE);
}
// #52 gethostbyname(name): IPv4 only.
// hostent (x64): h_name +0, h_aliases +8, h_addrtype +16, h_length +18, h_addr_list +24
#define HOSTENT_NAME 0
#define HOSTENT_ALIASES 8
#define HOSTENT_ADDRTYPE 16
#define HOSTENT_LENGTH 18
#define HOSTENT_ADDR_LIST 24
void I_wsock32_dll__52(CPU *c) {
    static __thread uint8_t hostent[32];
    static __thread char name[256];
    static __thread uint32_t addrs[8];
    static __thread uint64_t list[9], aliases[1];
    struct addrinfo hints = { 0 };
    struct addrinfo *res = NULL;
    hints.ai_family = AF_INET;
    if (!A0 || getaddrinfo(PTR(A0), NULL, &hints, &res)) {
        set_last_error(WSAHOST_NOT_FOUND);
        RET(0);
        return;
    }
    int count = 0;
    for (struct addrinfo *info = res; info && count < 8; info = info->ai_next)
        addrs[count++] = ((struct sockaddr_in *)info->ai_addr)->sin_addr.s_addr;
    freeaddrinfo(res);
    strlcpy(name, PTR(A0), sizeof name);
    for (int i = 0; i < count; i++)
        list[i] = G(&addrs[i]);
    list[count] = 0;
    aliases[0] = 0;
    uint64_t hostent_addr = G(hostent);
    wr64(hostent_addr + HOSTENT_NAME, G(name));
    wr64(hostent_addr + HOSTENT_ALIASES, G(aliases));
    wr16(hostent_addr + HOSTENT_ADDRTYPE, AF_INET);
    wr16(hostent_addr + HOSTENT_LENGTH, 4);
    wr64(hostent_addr + HOSTENT_ADDR_LIST, G(list));
    RET(hostent_addr);
}
// #57 gethostname(buf, len)
void I_wsock32_dll__57(CPU *c) {
    if (gethostname(PTR(A0), (size_t)(int32_t)A1)) {
        RET(fail());
        return;
    }
    RET(0);
}

// iphlpapi GetAdaptersInfo(IP_ADAPTER_INFO*, *size): the active IPv4 interfaces (not loopback), with their MAC
// address. Win64 IP_ADAPTER_INFO is 704 bytes: Next +0, ComboIndex +8, AdapterName[260] +12, Description[132]
// +272, AddressLength +404, Address[8] +408, Index +416, Type +420, DhcpEnabled +424, CurrentIpAddress +432,
// IpAddressList +440 (IP_ADDR_STRING: Next +0, IpAddress[16] +8, IpMask[16] +24, Context +40), GatewayList +488.
#include <ifaddrs.h>
#include <net/if.h>
#include <net/if_dl.h>
#include <arpa/inet.h>
#define ADAPTER_SIZE 704
#define ADAPTER_COMBO_INDEX 8
#define ADAPTER_NAME 12
#define ADAPTER_NAME_LEN 260
#define ADAPTER_DESCRIPTION 272
#define ADAPTER_DESCRIPTION_LEN 132
#define ADAPTER_ADDRESS_LENGTH 404
#define ADAPTER_ADDRESS 408
#define ADAPTER_INDEX 416
#define ADAPTER_TYPE 420
#define ADAPTER_DHCP_ENABLED 424
#define ADAPTER_CURRENT_IP 432
#define ADAPTER_IP_LIST 440
#define ADAPTER_GATEWAY_LIST 488
#define IP_STRING_ADDRESS 8
#define IP_STRING_MASK 24
#define IP_STRING_LEN 16
#define MIB_IF_TYPE_ETHERNET 6
#define ERROR_BUFFER_OVERFLOW 111
#define ERROR_NO_DATA 232
void I_iphlpapi_dll_GetAdaptersInfo(CPU *c) {
    struct ifaddrs *ifs = NULL;
    if (getifaddrs(&ifs)) {
        RET(ERROR_NO_DATA);
        return;
    }
    struct {
        char name[IFNAMSIZ];
        struct in_addr ip;
        struct in_addr mask;
        uint8_t mac[6];
        int has_mac;
        unsigned index;
    } adapters[16];
    int count = 0;
    for (struct ifaddrs *ifa = ifs; ifa && count < 16; ifa = ifa->ifa_next) {
        if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET || (ifa->ifa_flags & IFF_LOOPBACK) ||
            !(ifa->ifa_flags & IFF_UP))
            continue;
        snprintf(adapters[count].name, sizeof adapters[count].name, "%s", ifa->ifa_name);
        adapters[count].ip = ((struct sockaddr_in *)ifa->ifa_addr)->sin_addr;
        adapters[count].mask =
            ifa->ifa_netmask ? ((struct sockaddr_in *)ifa->ifa_netmask)->sin_addr : (struct in_addr){ 0 };
        adapters[count].has_mac = 0;
        adapters[count].index = if_nametoindex(ifa->ifa_name);
        for (struct ifaddrs *link = ifs; link; link = link->ifa_next)
            if (link->ifa_addr && link->ifa_addr->sa_family == AF_LINK && !strcmp(link->ifa_name, ifa->ifa_name)) {
                struct sockaddr_dl *dl = (struct sockaddr_dl *)link->ifa_addr;
                if (dl->sdl_alen == 6) {
                    memcpy(adapters[count].mac, LLADDR(dl), 6);
                    adapters[count].has_mac = 1;
                }
            }
        count++;
    }
    freeifaddrs(ifs);
    if (!count) {
        RET(ERROR_NO_DATA);
        return;
    }
    uint32_t need = (uint32_t)count * ADAPTER_SIZE;
    uint32_t have = A1 ? rd32(A1) : 0;
    if (A1)
        wr32(A1, need);
    if (!A0 || have < need) {
        RET(ERROR_BUFFER_OVERFLOW);
        return;
    }
    memset(PTR(A0), 0, need);
    for (int k = 0; k < count; k++) {
        uint64_t adapter = A0 + (uint64_t)k * ADAPTER_SIZE;
        wr64(adapter, k + 1 < count ? adapter + ADAPTER_SIZE : 0);
        wr32(adapter + ADAPTER_COMBO_INDEX, adapters[k].index);
        snprintf(PTR(adapter + ADAPTER_NAME), ADAPTER_NAME_LEN, "{%08X-0000-0000-0000-%012X}", adapters[k].index,
                 adapters[k].index);
        snprintf(PTR(adapter + ADAPTER_DESCRIPTION), ADAPTER_DESCRIPTION_LEN, "%s", adapters[k].name);
        wr32(adapter + ADAPTER_ADDRESS_LENGTH, adapters[k].has_mac ? 6 : 0);
        memcpy(PTR(adapter + ADAPTER_ADDRESS), adapters[k].mac, 6);
        wr32(adapter + ADAPTER_INDEX, adapters[k].index);
        wr32(adapter + ADAPTER_TYPE, MIB_IF_TYPE_ETHERNET);
        wr32(adapter + ADAPTER_DHCP_ENABLED, 1);
        wr64(adapter + ADAPTER_CURRENT_IP, adapter + ADAPTER_IP_LIST);
        inet_ntop(AF_INET, &adapters[k].ip, PTR(adapter + ADAPTER_IP_LIST + IP_STRING_ADDRESS), IP_STRING_LEN);
        inet_ntop(AF_INET, &adapters[k].mask, PTR(adapter + ADAPTER_IP_LIST + IP_STRING_MASK), IP_STRING_LEN);
        snprintf(PTR(adapter + ADAPTER_GATEWAY_LIST + IP_STRING_ADDRESS), IP_STRING_LEN, "0.0.0.0");
    }
    RET(0);
}

// iphlpapi GetAdaptersAddresses(family, flags, reserved, IP_ADAPTER_ADDRESSES *, *size): the interfaces that are up,
// with their IPv4 and IPv6 addresses. Win64 IP_ADAPTER_ADDRESSES_LH (448 bytes): Length +0, IfIndex +4, Next +8,
// AdapterName +16, FirstUnicastAddress +24, Anycast +32, Multicast +40, DnsServer +48, DnsSuffix +56,
// Description +64, FriendlyName +72, PhysicalAddress[8] +80, PhysicalAddressLength +88, Flags +92, Mtu +96,
// IfType +100, OperStatus +104, Ipv6IfIndex +108, ZoneIndices[16] +112, FirstPrefix +176, TransmitLinkSpeed +184,
// ReceiveLinkSpeed +192, FirstWinsServer +200, FirstGateway +208, Ipv4Metric +216, Ipv6Metric +220, Luid +224, ...,
// ConnectionType +268. IP_ADAPTER_UNICAST_ADDRESS_LH (64 bytes): Length +0, Flags +4, Next +8, Address
// { lpSockaddr +16, iSockaddrLength +24 }, PrefixOrigin +32, SuffixOrigin +36, DadState +40, ValidLifetime +44,
// PreferredLifetime +48, LeaseLifetime +52, OnLinkPrefixLength +56.
#define AA_SIZE 448
#define AA_LENGTH 0
#define AA_IF_INDEX 4
#define AA_NEXT 8
#define AA_ADAPTER_NAME 16
#define AA_FIRST_UNICAST 24
#define AA_DNS_SUFFIX 56
#define AA_DESCRIPTION 64
#define AA_FRIENDLY_NAME 72
#define AA_PHYSICAL_ADDRESS 80
#define AA_PHYSICAL_ADDRESS_LENGTH 88
#define AA_FLAGS 92
#define AA_MTU 96
#define AA_IF_TYPE 100
#define AA_OPER_STATUS 104
#define AA_IPV6_IF_INDEX 108
#define AA_FIRST_PREFIX 176
#define AA_TRANSMIT_LINK_SPEED 184
#define AA_RECEIVE_LINK_SPEED 192
#define AA_IPV4_METRIC 216
#define AA_IPV6_METRIC 220
#define AA_LUID 224
#define AA_CONNECTION_TYPE 268
#define UA_SIZE 64
#define UA_LENGTH 0
#define UA_FLAGS 4
#define UA_NEXT 8
#define UA_SOCKADDR 16
#define UA_SOCKADDR_LENGTH 24
#define UA_PREFIX_ORIGIN 32
#define UA_SUFFIX_ORIGIN 36
#define UA_DAD_STATE 40
#define UA_VALID_LIFETIME 44
#define UA_PREFERRED_LIFETIME 48
#define UA_LEASE_LIFETIME 52
#define UA_ON_LINK_PREFIX_LENGTH 56
#define PREFIX_SIZE 40
#define PREFIX_NEXT 8
#define PREFIX_SOCKADDR 16
#define PREFIX_SOCKADDR_LENGTH 24
#define PREFIX_LENGTH 32
#define IF_TYPE_ETHERNET_CSMACD 6
#define IF_TYPE_SOFTWARE_LOOPBACK 24
static uint8_t prefix_len(const struct sockaddr *mask) {
    if (!mask)
        return 0;
    const uint8_t *bytes;
    size_t byte_count;
    if (mask->sa_family == AF_INET) {
        bytes = (const uint8_t *)&((const struct sockaddr_in *)mask)->sin_addr;
        byte_count = 4;
    } else if (mask->sa_family == AF_INET6) {
        bytes = (const uint8_t *)&((const struct sockaddr_in6 *)mask)->sin6_addr;
        byte_count = 16;
    } else
        return 0;
    uint8_t length = 0;
    for (size_t i = 0; i < byte_count; i++)
        length += (uint8_t)__builtin_popcount(bytes[i]);
    return length;
}
void I_iphlpapi_dll_GetAdaptersAddresses(CPU *c) {
    uint32_t family = (uint32_t)A0;
    uint64_t buf = A3;
    uint64_t size_out = AN(4);
    struct ifaddrs *ifs = NULL;
    if (getifaddrs(&ifs)) {
        RET(ERROR_NO_DATA);
        return;
    }
    // interfaces (by name, in order) that are up and have an address of the family asked for
    char names[32][IFNAMSIZ];
    int name_count = 0;
    int address_count[32] = { 0 };
    for (struct ifaddrs *ifa = ifs; ifa; ifa = ifa->ifa_next) {
        if (!ifa->ifa_addr || !(ifa->ifa_flags & IFF_UP))
            continue;
        int addr_family = ifa->ifa_addr->sa_family;
        if (!((addr_family == AF_INET && (family == 0 || family == AF_INET)) ||
              (addr_family == AF_INET6 && (family == 0 || family == W_AF_INET6))))
            continue;
        int k = 0;
        while (k < name_count && strcmp(names[k], ifa->ifa_name))
            k++;
        if (k == name_count) {
            if (name_count == 32)
                continue;
            snprintf(names[name_count++], IFNAMSIZ, "%s", ifa->ifa_name);
        }
        address_count[k]++;
    }
    size_t need = 0;
    for (int k = 0; k < name_count; k++)
        need += AA_SIZE + 64 + 3 * 2 * 64 + (size_t)address_count[k] * 2 * (UA_SIZE + 32);
    if (!name_count) {
        freeifaddrs(ifs);
        RET(ERROR_NO_DATA);
        return;
    }
    uint32_t have = size_out ? rd32(size_out) : 0;
    if (size_out)
        wr32(size_out, (uint32_t)need);
    if (!buf || have < need) {
        freeifaddrs(ifs);
        RET(ERROR_BUFFER_OVERFLOW);
        return;
    }
    memset(PTR(buf), 0, need);
    uint64_t cursor = buf;
    uint64_t prev_adapter = 0;
    for (int k = 0; k < name_count; k++) {
        uint64_t adapter = cursor;
        cursor += AA_SIZE;
        if (prev_adapter)
            wr64(prev_adapter + AA_NEXT, adapter);
        prev_adapter = adapter;
        unsigned if_index = if_nametoindex(names[k]);
        int is_loopback = 0;
        int mtu = 1500;
        uint8_t mac[6];
        int has_mac = 0;
        for (struct ifaddrs *ifa = ifs; ifa; ifa = ifa->ifa_next) {
            if (strcmp(ifa->ifa_name, names[k]))
                continue;
            if (ifa->ifa_flags & IFF_LOOPBACK)
                is_loopback = 1;
            if (ifa->ifa_addr && ifa->ifa_addr->sa_family == AF_LINK) {
                struct sockaddr_dl *dl = (struct sockaddr_dl *)ifa->ifa_addr;
                if (dl->sdl_alen == 6) {
                    memcpy(mac, LLADDR(dl), 6);
                    has_mac = 1;
                }
                if (ifa->ifa_data)
                    mtu = (int)((struct if_data *)ifa->ifa_data)->ifi_mtu;
            }
        }
        wr32(adapter + AA_LENGTH, AA_SIZE);
        wr32(adapter + AA_IF_INDEX, if_index);
        // strings: AdapterName (a GUID, as Windows names adapters), DnsSuffix, Description, FriendlyName
        uint64_t name = cursor;
        cursor += 64;
        snprintf(PTR(name), 64, "{%08X-0000-0000-0000-%012X}", if_index, if_index);
        wr64(adapter + AA_ADAPTER_NAME, name);
        uint64_t wide_strings[3];
        const char *texts[3] = { "", names[k], names[k] };
        for (int t = 0; t < 3; t++) {
            wide_strings[t] = cursor;
            cursor += 2 * 64;
            for (int q = 0; texts[t][q] && q < 63; q++)
                wr16(wide_strings[t] + 2 * (uint64_t)q, (uint8_t)texts[t][q]);
        }
        wr64(adapter + AA_DNS_SUFFIX, wide_strings[0]);
        wr64(adapter + AA_DESCRIPTION, wide_strings[1]);
        wr64(adapter + AA_FRIENDLY_NAME, wide_strings[2]);
        if (has_mac && !is_loopback) {
            memcpy(PTR(adapter + AA_PHYSICAL_ADDRESS), mac, 6);
            wr32(adapter + AA_PHYSICAL_ADDRESS_LENGTH, 6);
        }
        // IP_ADAPTER_DHCP_ENABLED-ish defaults: IPV4_ENABLED 0x80, IPV6_ENABLED 0x100
        wr32(adapter + AA_FLAGS, 0x20 | 0x100 | 0x80);
        wr32(adapter + AA_MTU, (uint32_t)mtu);
        wr32(adapter + AA_IF_TYPE, is_loopback ? IF_TYPE_SOFTWARE_LOOPBACK : IF_TYPE_ETHERNET_CSMACD);
        wr32(adapter + AA_OPER_STATUS, 1);   // IfOperStatusUp
        wr32(adapter + AA_IPV6_IF_INDEX, if_index);
        wr64(adapter + AA_TRANSMIT_LINK_SPEED, 1000000000ull);
        wr64(adapter + AA_RECEIVE_LINK_SPEED, 1000000000ull);
        wr32(adapter + AA_IPV4_METRIC, is_loopback ? 75 : 25);
        wr32(adapter + AA_IPV6_METRIC, is_loopback ? 75 : 25);
        // NET_LUID: IfType in the top 16 bits
        wr64(adapter + AA_LUID,
             ((uint64_t)(is_loopback ? IF_TYPE_SOFTWARE_LOOPBACK : IF_TYPE_ETHERNET_CSMACD) << 48) | if_index);
        wr32(adapter + AA_CONNECTION_TYPE, 1);   // NET_IF_CONNECTION_DEDICATED
        uint64_t prev_unicast = 0;
        uint64_t prev_prefix = 0;
        for (struct ifaddrs *ifa = ifs; ifa; ifa = ifa->ifa_next) {
            if (strcmp(ifa->ifa_name, names[k]) || !ifa->ifa_addr)
                continue;
            int addr_family = ifa->ifa_addr->sa_family;
            if (!((addr_family == AF_INET && (family == 0 || family == AF_INET)) ||
                  (addr_family == AF_INET6 && (family == 0 || family == W_AF_INET6))))
                continue;
            uint64_t unicast = cursor;
            cursor += UA_SIZE;
            uint64_t unicast_sockaddr = cursor;
            cursor += 32;
            struct sockaddr_storage host_addr;
            memset(&host_addr, 0, sizeof host_addr);
            memcpy(&host_addr, ifa->ifa_addr,
                   addr_family == AF_INET ? sizeof(struct sockaddr_in) : sizeof(struct sockaddr_in6));
            uint32_t sockaddr_len = 32;
            addr_out(&host_addr, unicast_sockaddr, G(&sockaddr_len));
            wr32(unicast + UA_LENGTH, UA_SIZE);
            wr32(unicast + UA_FLAGS, 0);
            wr64(unicast + UA_SOCKADDR, unicast_sockaddr);
            wr32(unicast + UA_SOCKADDR_LENGTH, sockaddr_len);
            wr32(unicast + UA_PREFIX_ORIGIN, 4);
            wr32(unicast + UA_SUFFIX_ORIGIN, 4);
            wr32(unicast + UA_DAD_STATE, 4);   // PrefixOrigin/SuffixOrigin Dhcp-like, IpDadStatePreferred
            wr32(unicast + UA_VALID_LIFETIME, 0xFFFFFFFFu);
            wr32(unicast + UA_PREFERRED_LIFETIME, 0xFFFFFFFFu);
            wr32(unicast + UA_LEASE_LIFETIME, 0xFFFFFFFFu);
            wr8(unicast + UA_ON_LINK_PREFIX_LENGTH, prefix_len(ifa->ifa_netmask));
            if (prev_unicast)
                wr64(prev_unicast + UA_NEXT, unicast);
            else
                wr64(adapter + AA_FIRST_UNICAST, unicast);
            prev_unicast = unicast;
            // its on-link prefix (IP_ADAPTER_PREFIX: Length +0, Flags +4, Next +8, Address +16/+24, PrefixLength +32)
            uint8_t prefix_length = prefix_len(ifa->ifa_netmask);
            uint64_t prefix = cursor;
            cursor += UA_SIZE;
            uint64_t prefix_sockaddr = cursor;
            cursor += 32;
            struct sockaddr_storage prefix_addr = host_addr;
            uint8_t *addr_bytes = addr_family == AF_INET ? (uint8_t *)&((struct sockaddr_in *)&prefix_addr)->sin_addr
                                                         : (uint8_t *)&((struct sockaddr_in6 *)&prefix_addr)->sin6_addr;
            int addr_byte_count = addr_family == AF_INET ? 4 : 16;
            for (int b = 0; b < addr_byte_count; b++) {
                int keep = prefix_length - 8 * b;
                addr_bytes[b] &= keep >= 8 ? 0xFF : keep <= 0 ? 0 : (uint8_t)(0xFF << (8 - keep));
            }
            if (addr_family == AF_INET6)
                ((struct sockaddr_in6 *)&prefix_addr)->sin6_scope_id = 0;
            uint32_t prefix_sockaddr_len = 32;
            addr_out(&prefix_addr, prefix_sockaddr, G(&prefix_sockaddr_len));
            wr32(prefix, PREFIX_SIZE);
            wr64(prefix + PREFIX_SOCKADDR, prefix_sockaddr);
            wr32(prefix + PREFIX_SOCKADDR_LENGTH, prefix_sockaddr_len);
            wr32(prefix + PREFIX_LENGTH, prefix_length);
            if (prev_prefix)
                wr64(prev_prefix + PREFIX_NEXT, prefix);
            else
                wr64(adapter + AA_FIRST_PREFIX, prefix);
            prev_prefix = prefix;
        }
        NET_LOG("[net] adapter %s (index %u, type %u)\n", names[k], if_index, rd32(adapter + AA_IF_TYPE));
    }
    freeifaddrs(ifs);
    RET(0);
}

// ---------------- ws2_32.dll ----------------
// The by-ordinal exports are wsock32's (1-23 match except 10-12: ioctlsocket, inet_addr, inet_ntoa).
#define WS2_SAME(n)                                                                                                    \
    void I_ws2_32_dll__##n(CPU *c) {                                                                                   \
        I_wsock32_dll__##n(c);                                                                                         \
    }
// clang-format off
WS2_SAME(1)
WS2_SAME(2)
WS2_SAME(3)
WS2_SAME(4)
WS2_SAME(5)
WS2_SAME(6)
WS2_SAME(7)
WS2_SAME(8)
WS2_SAME(9)
WS2_SAME(13)
WS2_SAME(14)
WS2_SAME(15)
WS2_SAME(16)
WS2_SAME(17)
WS2_SAME(18)
WS2_SAME(19)
WS2_SAME(20)
WS2_SAME(21)
WS2_SAME(22)
WS2_SAME(23)
WS2_SAME(52)
WS2_SAME(57)
WS2_SAME(111)
WS2_SAME(112)
WS2_SAME(115)
WS2_SAME(116)
// clang-format on
void I_ws2_32_dll__10(CPU *c) {
    I_wsock32_dll__12(c);
}
void I_ws2_32_dll__11(CPU *c) {
    I_wsock32_dll__10(c);
}
void I_ws2_32_dll__12(CPU *c) {
    I_wsock32_dll__11(c);
}
// #151 __WSAFDIsSet(s, fd_set*)
void I_ws2_32_dll__151(CPU *c) {
    uint32_t count = rd32(A1);
    if (count > W_FD_SETSIZE)
        count = W_FD_SETSIZE;
    for (uint32_t i = 0; i < count; i++)
        if (rd64(A1 + FD_ARRAY + 8ull * i) == A0) {
            RET(1);
            return;
        }
    RET(0);
}
#define WS2_NAMED(name, n)                                                                                             \
    void I_ws2_32_dll_##name(CPU *c) {                                                                                 \
        I_ws2_32_dll__##n(c);                                                                                          \
    }
// clang-format off
WS2_NAMED(accept, 1)
WS2_NAMED(bind, 2)
WS2_NAMED(closesocket, 3)
WS2_NAMED(connect, 4)
WS2_NAMED(getpeername, 5)
WS2_NAMED(getsockname, 6)
WS2_NAMED(getsockopt, 7)
WS2_NAMED(htonl, 8)
WS2_NAMED(htons, 9)
WS2_NAMED(ioctlsocket, 10)
WS2_NAMED(inet_addr, 11)
WS2_NAMED(inet_ntoa, 12)
WS2_NAMED(listen, 13)
WS2_NAMED(ntohl, 14)
WS2_NAMED(ntohs, 15)
WS2_NAMED(recv, 16)
WS2_NAMED(recvfrom, 17)
WS2_NAMED(select, 18)
WS2_NAMED(send, 19)
WS2_NAMED(sendto, 20)
WS2_NAMED(setsockopt, 21)
WS2_NAMED(shutdown, 22)
WS2_NAMED(socket, 23)
WS2_NAMED(gethostbyname, 52)
WS2_NAMED(gethostname, 57)
WS2_NAMED(WSAGetLastError, 111)
WS2_NAMED(WSASetLastError, 112)
WS2_NAMED(WSAStartup, 115)
WS2_NAMED(WSACleanup, 116)
WS2_NAMED(__WSAFDIsSet, 151)
// clang-format on

// WSASocketW(af, type, protocol, protocolInfo, group, flags): overlapped I/O is not used by the callers seen
void I_ws2_32_dll_WSASocketW(CPU *c) {
    I_wsock32_dll__23(c);
}
void I_ws2_32_dll_WSASocketA(CPU *c) {
    I_wsock32_dll__23(c);
}

// getaddrinfo / GetAddrInfoW. Win64 ADDRINFO: ai_flags +0, ai_family +4, ai_socktype +8, ai_protocol +12,
// ai_addrlen (size_t) +16, ai_canonname +24, ai_addr +32, ai_next +40. Flags 1-4 and AI_ADDRCONFIG (0x400) match.
#define ADDRINFO_FLAGS 0
#define ADDRINFO_FAMILY 4
#define ADDRINFO_SOCKTYPE 8
#define ADDRINFO_PROTOCOL 12
#define ADDRINFO_ADDRLEN 16
#define ADDRINFO_CANONNAME 24
#define ADDRINFO_ADDR 32
#define ADDRINFO_NEXT 40
#define ADDRINFO_SIZE 48
#define ADDRINFO_SOCKADDR_SIZE 32
static uint32_t eai_err(int error) {
    switch (error) {
    case EAI_AGAIN:
        return WSATRY_AGAIN;
    case EAI_NONAME:
        return WSAHOST_NOT_FOUND;
    case EAI_FAIL:
        return WSANO_RECOVERY;
    case EAI_FAMILY:
        return WSAEAFNOSUPPORT;
    case EAI_MEMORY:
        return WSA_NOT_ENOUGH_MEMORY;
    case EAI_SERVICE:
        return WSATYPE_NOT_FOUND;
    case EAI_SOCKTYPE:
        return WSAESOCKTNOSUPPORT;
    default:
        return WSAHOST_NOT_FOUND;
    }
}
static int addrinfo_call(CPU *c, const char *node, const char *service, int wide) {
    struct addrinfo hints = { 0 };
    struct addrinfo *res = NULL;
    if (A2) {
        uint32_t family = rd32(A2 + ADDRINFO_FAMILY);
        hints.ai_flags = (int)(rd32(A2 + ADDRINFO_FLAGS) & 0x407);
        hints.ai_family = family == W_AF_INET6 ? AF_INET6 : (int)family;
        hints.ai_socktype = (int)rd32(A2 + ADDRINFO_SOCKTYPE);
        hints.ai_protocol = (int)rd32(A2 + ADDRINFO_PROTOCOL);
    }
    int error = getaddrinfo(node, service, A2 ? &hints : NULL, &res);
    NET_LOG("[net] getaddrinfo(%s, %s) -> %d\n", node ? node : "(null)", service ? service : "(null)", error);
    if (error) {
        wr64(A3, 0);
        set_last_error(eai_err(error));
        return (int)eai_err(error);
    }
    uint64_t head = 0;
    uint64_t *link = &head;
    for (struct addrinfo *info = res; info; info = info->ai_next) {
        if (info->ai_family != AF_INET && info->ai_family != AF_INET6)
            continue;
        uint8_t *memory = calloc(1, ADDRINFO_SIZE + ADDRINFO_SOCKADDR_SIZE);
        uint64_t entry = G(memory);
        wr32(entry + ADDRINFO_FLAGS, (uint32_t)info->ai_flags);
        wr32(entry + ADDRINFO_FAMILY, info->ai_family == AF_INET6 ? W_AF_INET6 : AF_INET);
        wr32(entry + ADDRINFO_SOCKTYPE, (uint32_t)info->ai_socktype);
        wr32(entry + ADDRINFO_PROTOCOL, (uint32_t)info->ai_protocol);
        struct sockaddr_storage host_addr;
        memset(&host_addr, 0, sizeof host_addr);
        memcpy(&host_addr, info->ai_addr, info->ai_addrlen);
        uint32_t len = ADDRINFO_SOCKADDR_SIZE;
        addr_out(&host_addr, entry + ADDRINFO_SIZE, G(&len));
        wr64(entry + ADDRINFO_ADDRLEN, len);
        wr64(entry + ADDRINFO_ADDR, entry + ADDRINFO_SIZE);
        if (info->ai_canonname) {
            if (wide)
                wr64(entry + ADDRINFO_CANONNAME, G(utf8_to_w16(info->ai_canonname)));
            else
                wr64(entry + ADDRINFO_CANONNAME, G(strdup(info->ai_canonname)));
        }
        *link = entry;
        link = (uint64_t *)PTR(entry + ADDRINFO_NEXT);
    }
    freeaddrinfo(res);
    wr64(A3, head);
    return 0;
}
void I_ws2_32_dll_getaddrinfo(CPU *c) {
    RET((uint32_t)addrinfo_call(c, A0 ? PTR(A0) : NULL, A1 ? PTR(A1) : NULL, 0));
}
void I_ws2_32_dll_GetAddrInfoW(CPU *c) {
    char *node = A0 ? w16_to_utf8(PTR(A0)) : NULL;
    char *service = A1 ? w16_to_utf8(PTR(A1)) : NULL;
    RET((uint32_t)addrinfo_call(c, node, service, 1));
    free(node);
    free(service);
}
void I_ws2_32_dll_freeaddrinfo(CPU *c) {
    for (uint64_t entry = A0; entry;) {
        uint64_t next = rd64(entry + ADDRINFO_NEXT);
        free(PTR(rd64(entry + ADDRINFO_CANONNAME)));
        free(PTR(entry));
        entry = next;
    }
}
void I_ws2_32_dll_FreeAddrInfoW(CPU *c) {
    I_ws2_32_dll_freeaddrinfo(c);
}
// inet_ntop(family, addr, buf, size) / inet_pton(family, string, addr)
void I_ws2_32_dll_inet_ntop(CPU *c) {
    int family = (int)A0 == W_AF_INET6 ? AF_INET6 : (int)A0;
    const char *result = inet_ntop(family, PTR(A1), PTR(A2), (socklen_t)A3);
    if (!result) {
        set_last_error(WSAEAFNOSUPPORT);
        RET(0);
        return;
    }
    RET(A2);
}
void I_ws2_32_dll_inet_pton(CPU *c) {
    int family = (int)A0 == W_AF_INET6 ? AF_INET6 : (int)A0;
    int result = inet_pton(family, PTR(A1), PTR(A2));
    if (result < 0)
        set_last_error(WSAEAFNOSUPPORT);
    RET((uint32_t)result);
}

// ---- WSAEventSelect: network events on a socket signal an event object ----
// A poll thread watches the registered sockets. FD_READ and FD_CLOSE are level conditions, re-armed once the app
// has collected them (WSAEnumNetworkEvents); FD_CONNECT fires once when a connect completes, FD_WRITE then and
// again after a send that would have blocked, as on Windows.
#include <poll.h>
#include <pthread.h>
#include "handles.h"
enum { FD_READ_ = 1, FD_WRITE_ = 2, FD_OOB_ = 4, FD_ACCEPT_ = 8, FD_CONNECT_ = 16, FD_CLOSE_ = 32 };
typedef struct {
    int fd;
    uint64_t event;
    uint32_t mask;
    uint32_t pending;
    uint32_t armed;
    int connecting;
    int closed;
    int dgram;
    uint32_t err[10];
} WsSel;
static WsSel ws_sel[256];
static int ws_sel_count;
static pthread_mutex_t ws_mutex = PTHREAD_MUTEX_INITIALIZER;
static int ws_wake[2] = { -1, -1 };
static WsSel *ws_find(int fd) {
    for (int i = 0; i < ws_sel_count; i++)
        if (ws_sel[i].fd == fd)
            return &ws_sel[i];
    return NULL;
}
static void ws_poke(void) {
    if (ws_wake[1] >= 0) {
        char byte = 0;
        (void)!write(ws_wake[1], &byte, 1);
    }
}
static void ws_set_event(uint64_t handle) {
    h_lock();
    HObj *object = h_get(handle);
    if (object) {
        object->state = 1;
        h_wake(object);
    }
    h_unlock();
}
static void ws_report(WsSel *sel, uint32_t bits) {   // ws_mutex held
    bits &= sel->mask & sel->armed;
    if (!bits)
        return;
    sel->pending |= bits;
    sel->armed &= ~bits;   // reported once, until the call that re-enables it (recv for FD_READ, ...)
    ws_set_event(sel->event);
}
static void *ws_poller(void *arg) {
    (void)arg;
    for (;;) {
        struct pollfd poll_fds[257];
        int sel_index[257];
        int poll_count = 0;
        pthread_mutex_lock(&ws_mutex);
        poll_fds[poll_count].fd = ws_wake[0];
        poll_fds[poll_count].events = POLLIN;
        sel_index[poll_count++] = -1;
        for (int i = 0; i < ws_sel_count; i++) {
            WsSel *sel = &ws_sel[i];
            short events = 0;
            uint32_t want = sel->mask & sel->armed;
            if (sel->closed)
                continue;
            if (sel->connecting) {
                if (want & (FD_CONNECT_ | FD_WRITE_ | FD_CLOSE_))
                    events |= POLLOUT;
            } else {
                if (want & (FD_READ_ | FD_CLOSE_ | FD_ACCEPT_))
                    events |= POLLIN;
                if (want & FD_WRITE_)
                    events |= POLLOUT;
            }
            if (events) {
                poll_fds[poll_count].fd = sel->fd;
                poll_fds[poll_count].events = events;
                sel_index[poll_count++] = i;
            }
        }
        pthread_mutex_unlock(&ws_mutex);
        if (poll(poll_fds, (nfds_t)poll_count, -1) < 0)
            continue;
        if (poll_fds[0].revents) {
            char drain[64];
            while (read(ws_wake[0], drain, sizeof drain) == sizeof drain) {
            }
        }
        pthread_mutex_lock(&ws_mutex);
        for (int k = 1; k < poll_count; k++) {
            if (!poll_fds[k].revents || sel_index[k] >= ws_sel_count || ws_sel[sel_index[k]].fd != poll_fds[k].fd)
                continue;
            WsSel *sel = &ws_sel[sel_index[k]];
            if (sel->connecting) {
                int error = 0;
                socklen_t error_len = sizeof error;
                getsockopt(sel->fd, SOL_SOCKET, SO_ERROR, &error, &error_len);
                sel->connecting = 0;
                sel->err[4] = error ? wsa_err(error) : 0;
                ws_report(sel, error ? FD_CONNECT_ : (FD_CONNECT_ | FD_WRITE_));
                if (!error)
                    sel->armed &= ~FD_WRITE_;   // reported once; again after a blocked send
                continue;
            }
            if (sel->dgram && poll_fds[k].revents & (POLLIN | POLLERR)) {
                // a datagram socket never closes: a datagram, or an error (an ICMP report from an earlier send)
                // that the next recvfrom returns, is FD_READ
                ws_report(sel, FD_READ_);
            } else if (!sel->dgram && poll_fds[k].revents & (POLLIN | POLLHUP | POLLERR)) {
                char byte;
                ssize_t peeked = recv(sel->fd, &byte, 1, MSG_PEEK | MSG_DONTWAIT);
                if (sel->mask & FD_ACCEPT_ && peeked < 0 && errno == ENOTCONN)
                    ws_report(sel, FD_ACCEPT_);
                else if (peeked > 0)
                    ws_report(sel, FD_READ_);
                else if (peeked == 0 || (peeked < 0 && errno != EWOULDBLOCK)) {
                    sel->err[5] = peeked == 0 ? 0 : wsa_err(errno);
                    sel->closed = 1;
                    ws_report(sel, FD_CLOSE_);
                    NET_LOG("[net] socket %d closed (%s)\n", sel->fd, peeked == 0 ? "by the peer" : strerror(errno));
                }
            }
            if (poll_fds[k].revents & POLLOUT)
                ws_report(sel, FD_WRITE_);
        }
        pthread_mutex_unlock(&ws_mutex);
    }
    return NULL;
}
static void ws_init(void) {
    if (pipe(ws_wake))
        return;
    fcntl(ws_wake[0], F_SETFL, O_NONBLOCK);
    fcntl(ws_wake[1], F_SETFL, O_NONBLOCK);
    pthread_t thread;
    pthread_create(&thread, NULL, ws_poller, NULL);
    pthread_detach(thread);
}
static void ws_start(void) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, ws_init);
}
static void ws_forget(int fd) {
    pthread_mutex_lock(&ws_mutex);
    WsSel *sel = ws_find(fd);
    if (sel)
        *sel = ws_sel[--ws_sel_count];
    pthread_mutex_unlock(&ws_mutex);
    ws_poke();
}
static void ws_connecting(int fd) {
    pthread_mutex_lock(&ws_mutex);
    WsSel *sel = ws_find(fd);
    if (sel) {
        sel->connecting = 1;
        sel->closed = 0;
        sel->armed |= FD_CONNECT_ | FD_WRITE_ | FD_CLOSE_;
    }
    pthread_mutex_unlock(&ws_mutex);
    if (sel)
        ws_poke();
}
static void ws_rearm(int fd, uint32_t bits) {
    pthread_mutex_lock(&ws_mutex);
    WsSel *sel = ws_find(fd);
    if (sel)
        sel->armed |= bits;
    pthread_mutex_unlock(&ws_mutex);
    if (sel)
        ws_poke();
}
static void ws_write_blocked(int fd) {
    pthread_mutex_lock(&ws_mutex);
    WsSel *sel = ws_find(fd);
    if (sel)
        sel->armed |= FD_WRITE_;
    pthread_mutex_unlock(&ws_mutex);
    if (sel)
        ws_poke();
}
// WSAEventSelect(s, event, mask): the socket becomes non-blocking
void I_ws2_32_dll_WSAEventSelect(CPU *c) {
    int fd = sfd(A0);
    uint32_t mask = (uint32_t)A2;
    ws_start();
    pthread_mutex_lock(&ws_mutex);
    WsSel *sel = ws_find(fd);
    if (!mask || !A1) {
        if (sel)
            *sel = ws_sel[--ws_sel_count];
        pthread_mutex_unlock(&ws_mutex);
        ws_poke();
        RET(0);
        return;
    }
    if (!sel) {
        if (ws_sel_count == 256) {
            pthread_mutex_unlock(&ws_mutex);
            set_last_error(WSAEMFILE);
            RET(SOCKET_ERROR);
            return;
        }
        sel = &ws_sel[ws_sel_count++];
        memset(sel, 0, sizeof *sel);
        sel->fd = fd;
        int type = 0;
        socklen_t type_len = sizeof type;
        getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &type_len);
        sel->dgram = type == SOCK_DGRAM;
        // an already connected socket is writable now
        struct sockaddr_storage peer;
        socklen_t peer_len = sizeof peer;
        sel->armed = FD_READ_ | FD_CLOSE_ | FD_ACCEPT_ | FD_OOB_ |
                     (sel->dgram || getpeername(fd, (struct sockaddr *)&peer, &peer_len) == 0 ? FD_WRITE_ : 0);
    } else {
        // selecting again re-enables the level conditions, and an event not collected yet signals the (possibly
        // reset) event object again
        if (!sel->closed)
            sel->armed |= FD_READ_ | FD_CLOSE_ | FD_ACCEPT_ | FD_OOB_;
        if (sel->pending & mask)
            ws_set_event(A1);
    }
    sel->event = A1;
    sel->mask = mask;
    pthread_mutex_unlock(&ws_mutex);
    int file_flags = fcntl(fd, F_GETFL);
    if (file_flags >= 0)
        fcntl(fd, F_SETFL, file_flags | O_NONBLOCK);
    NET_LOG("[net] WSAEventSelect(%d, mask 0x%x)\n", fd, mask);
    ws_poke();
    RET(0);
}
// WSAEnumNetworkEvents(s, event, WSANETWORKEVENTS { long lNetworkEvents; int iErrorCode[10]; })
void I_ws2_32_dll_WSAEnumNetworkEvents(CPU *c) {
    int fd = sfd(A0);
    pthread_mutex_lock(&ws_mutex);
    WsSel *sel = ws_find(fd);
    uint32_t events = 0;
    if (sel) {
        events = sel->pending;
        sel->pending = 0;
        if (A2) {
            wr32(A2, events);
            for (int i = 0; i < 10; i++)
                wr32(A2 + 4 + 4 * i, (events >> i) & 1 ? sel->err[i] : 0);
        }
    } else if (A2)
        memset(PTR(A2), 0, 44);
    pthread_mutex_unlock(&ws_mutex);
    if (A1) {
        h_lock();
        HObj *object = h_get(A1);
        if (object)
            object->state = 0;
        h_unlock();
    }
    ws_poke();
    RET(0);
}
// WSA event objects are manual-reset kernel events
void I_kernel32_dll_CreateEventW(CPU *c);
void I_kernel32_dll_SetEvent(CPU *c);
void I_kernel32_dll_ResetEvent(CPU *c);
void I_kernel32_dll_CloseHandle(CPU *c);
void I_ws2_32_dll_WSACreateEvent(CPU *c) {
    c->rcx = 0;
    c->rdx = 1;
    c->r8 = 0;
    c->r9 = 0;
    I_kernel32_dll_CreateEventW(c);
}
void I_ws2_32_dll_WSASetEvent(CPU *c) {
    I_kernel32_dll_SetEvent(c);
}
void I_ws2_32_dll_WSAResetEvent(CPU *c) {
    I_kernel32_dll_ResetEvent(c);
}
void I_ws2_32_dll_WSACloseEvent(CPU *c) {
    I_kernel32_dll_CloseHandle(c);
}
// WSAWaitForMultipleEvents(n, events, waitAll, timeout, alertable): WSA_WAIT_EVENT_0 / WSA_WAIT_TIMEOUT as WAIT_*
void I_ws2_32_dll_WSAWaitForMultipleEvents(CPU *c) {
    uint32_t count = (uint32_t)A0;
    uint64_t handles[64];
    for (uint32_t i = 0; i < count && i < 64; i++)
        handles[i] = rd64(A1 + 8 * i);
    RET(h_wait((int)(count < 64 ? count : 64), handles, (int)A2, (uint32_t)A3));
}

// ---- overlapped datagram I/O (WSARecvFrom / WSASendTo with an OVERLAPPED and an event; first used by PlayFab
// Party, PartyWin.dll) ----
// OVERLAPPED: Internal +0 (status: STATUS_PENDING 0x103 while pending, 0 done, else 0xC0000000 | WSA error),
// InternalHigh +8 (bytes), Offset +16 (the flags WSAGetOverlappedResult returns), hEvent +24.
// A receive that has nothing to read is parked with ovl_poller, which completes it when the socket becomes readable.
// Sends complete at once. closesocket cancels the socket's parked receives (WSA_OPERATION_ABORTED).
// Completion routines aren't supported (none of the games use them).
#define STATUS_PENDING_ 0x103u
#define WSA_IO_PENDING_ 997u
#define WSA_IO_INCOMPLETE_ 996u
#define WSA_OPERATION_ABORTED_ 995u
#define OVERLAPPED_INTERNAL 0
#define OVERLAPPED_INTERNAL_HIGH 8
#define OVERLAPPED_OFFSET 16
#define OVERLAPPED_EVENT 24
#define OVERLAPPED_ERROR_STATUS 0xC0000000ull   // Internal of an operation that failed: this | the WSA error
#define OVERLAPPED_EVENT_NO_PORT 1ull   // the low bit of hEvent only suppresses completion-port posting
// WSABUF { ULONG len; CHAR *buf }
#define WSABUF_SIZE 16
#define WSABUF_LEN 0
#define WSABUF_BUF 8
#define WSABUF_MAX 16   // the most buffers one call gathers or scatters
#define W_MSG_PARTIAL 0x0100
#define OVL_MAX_PARKED 512
typedef struct {
    int fd;
    uint64_t bufs;
    uint64_t from;
    uint64_t fromlen;
    uint64_t flags;
    uint64_t ovl;
    uint32_t buffer_count;
} OvlRecv;
static OvlRecv ovl_parked[OVL_MAX_PARKED];
static int ovl_parked_count;
static pthread_mutex_t ovl_mutex = PTHREAD_MUTEX_INITIALIZER;
static int ovl_wake[2] = { -1, -1 };
static void ovl_done(uint64_t ovl, uint32_t err, uint64_t bytes, uint32_t flags) {
    wr64(ovl + OVERLAPPED_INTERNAL_HIGH, bytes);
    wr32(ovl + OVERLAPPED_OFFSET, flags);
    uint64_t status = err ? OVERLAPPED_ERROR_STATUS | err : 0;
    __atomic_store_n((uint64_t *)PTR(ovl + OVERLAPPED_INTERNAL), status, __ATOMIC_RELEASE);
    uint64_t event = rd64(ovl + OVERLAPPED_EVENT) & ~OVERLAPPED_EVENT_NO_PORT;
    if (event)
        ws_set_event(event);
}
// the guest's WSABUF array as host iovecs; returns how many
static uint32_t wsabufs_to_iov(uint64_t bufs, uint32_t buffer_count, struct iovec *iov) {
    uint32_t count = buffer_count < WSABUF_MAX ? buffer_count : WSABUF_MAX;
    for (uint32_t i = 0; i < count; i++) {
        iov[i].iov_len = rd32(bufs + WSABUF_SIZE * i + WSABUF_LEN);
        iov[i].iov_base = PTR(rd64(bufs + WSABUF_SIZE * i + WSABUF_BUF));
    }
    return count;
}
// one non-blocking receive into the WSABUF array: 1 done (err/bytes set), 0 would block
static int ovl_try_recv(int fd, uint64_t bufs, uint32_t buffer_count, uint64_t from, uint64_t fromlen, uint32_t *err,
                        uint64_t *bytes, uint32_t *out_flags) {
    struct iovec iov[WSABUF_MAX];
    uint32_t iov_count = wsabufs_to_iov(bufs, buffer_count, iov);
    struct sockaddr_storage from_addr;
    struct msghdr message = {
        .msg_name = &from_addr, .msg_namelen = sizeof from_addr, .msg_iov = iov, .msg_iovlen = (int)iov_count
    };
    ssize_t received = recvmsg(fd, &message, MSG_DONTWAIT);
    if (received < 0 && (errno == EWOULDBLOCK || errno == EAGAIN))
        return 0;
    *out_flags = 0;
    if (received < 0) {
        *err = wsa_err(errno);
        *bytes = 0;
        return 1;
    }
    if (from && message.msg_namelen)
        addr_out(&from_addr, from, fromlen);
    *bytes = (uint64_t)received;
    *err = (message.msg_flags & MSG_TRUNC) ? WSAEMSGSIZE : 0;   // the datagram was larger than the buffers
    if (message.msg_flags & MSG_TRUNC)
        *out_flags = W_MSG_PARTIAL;
    return 1;
}
static void *ovl_poller(void *arg) {
    (void)arg;
    for (;;) {
        struct pollfd poll_fds[OVL_MAX_PARKED + 1];
        int poll_count = 0;
        pthread_mutex_lock(&ovl_mutex);
        poll_fds[poll_count].fd = ovl_wake[0];
        poll_fds[poll_count++].events = POLLIN;
        for (int i = 0; i < ovl_parked_count; i++) {
            poll_fds[poll_count].fd = ovl_parked[i].fd;
            poll_fds[poll_count++].events = POLLIN;
        }
        pthread_mutex_unlock(&ovl_mutex);
        if (poll(poll_fds, (nfds_t)poll_count, -1) < 0)
            continue;
        if (poll_fds[0].revents) {
            char drain[64];
            while (read(ovl_wake[0], drain, sizeof drain) == sizeof drain) {
            }
        }
        pthread_mutex_lock(&ovl_mutex);
        for (int k = 1; k < poll_count; k++) {
            if (!(poll_fds[k].revents & (POLLIN | POLLERR | POLLHUP)))
                continue;
            // the first receive parked on this socket takes the datagram (Windows completes them in order)
            for (int i = 0; i < ovl_parked_count; i++) {
                if (ovl_parked[i].fd != poll_fds[k].fd)
                    continue;
                OvlRecv *parked = &ovl_parked[i];
                uint32_t err;
                uint32_t out_flags;
                uint64_t bytes;
                if (ovl_try_recv(parked->fd, parked->bufs, parked->buffer_count, parked->from, parked->fromlen, &err,
                                 &bytes, &out_flags)) {
                    if (parked->flags)
                        wr32(parked->flags, out_flags);
                    uint64_t ovl = parked->ovl;
                    memmove(parked, parked + 1, (size_t)(ovl_parked_count - i - 1) * sizeof *parked);
                    ovl_parked_count--;
                    ovl_done(ovl, err, bytes, out_flags);
                }
                break;
            }
        }
        pthread_mutex_unlock(&ovl_mutex);
    }
    return NULL;
}
static void ovl_init(void) {
    if (pipe(ovl_wake))
        return;
    fcntl(ovl_wake[0], F_SETFL, O_NONBLOCK);
    fcntl(ovl_wake[1], F_SETFL, O_NONBLOCK);
    pthread_t thread;
    pthread_create(&thread, NULL, ovl_poller, NULL);
    pthread_detach(thread);
}
static void ovl_poke(void) {
    if (ovl_wake[1] >= 0) {
        char byte = 0;
        (void)!write(ovl_wake[1], &byte, 1);
    }
}
// closesocket: the socket's parked receives end with WSA_OPERATION_ABORTED
void rt_ovl_cancel(int fd) {
    pthread_mutex_lock(&ovl_mutex);
    for (int i = 0; i < ovl_parked_count;) {
        if (ovl_parked[i].fd != fd) {
            i++;
            continue;
        }
        uint64_t ovl = ovl_parked[i].ovl;
        memmove(&ovl_parked[i], &ovl_parked[i + 1], (size_t)(ovl_parked_count - i - 1) * sizeof ovl_parked[0]);
        ovl_parked_count--;
        ovl_done(ovl, WSA_OPERATION_ABORTED_, 0, 0);
    }
    pthread_mutex_unlock(&ovl_mutex);
    ovl_poke();
}
// WSARecvFrom(s, WSABUF *bufs, count, *bytes, *flags, from, *fromlen, OVERLAPPED *, completion routine)
void I_ws2_32_dll_WSARecvFrom(CPU *c) {
    int fd = sfd(A0);
    uint64_t bufs = A1;
    uint32_t buffer_count = (uint32_t)A2;
    uint64_t bytes_out = A3;
    uint64_t flags_out = AN(4);
    uint64_t from = AN(5);
    uint64_t fromlen = AN(6);
    uint64_t ovl = AN(7);
    uint64_t routine = AN(8);
    if (routine) {
        static int said;
        if (!said++)
            rt_log("[net] WSARecvFrom: completion routines not supported\n");
    }
    if (!ovl) {   // a plain (blocking or non-blocking) receive
        struct iovec iov[WSABUF_MAX];
        uint32_t iov_count = wsabufs_to_iov(bufs, buffer_count, iov);
        struct sockaddr_storage from_addr;
        struct msghdr message = {
            .msg_name = &from_addr, .msg_namelen = sizeof from_addr, .msg_iov = iov, .msg_iovlen = (int)iov_count
        };
        ssize_t received = recvmsg(fd, &message, 0);
        if (received < 0) {
            RET(fail());
            return;
        }
        if (from && message.msg_namelen)
            addr_out(&from_addr, from, fromlen);
        if (bytes_out)
            wr32(bytes_out, (uint32_t)received);
        if (flags_out)
            wr32(flags_out, 0);
        RET(0);
        return;
    }
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, ovl_init);
    uint32_t err;
    uint32_t out_flags;
    uint64_t bytes;
    pthread_mutex_lock(&ovl_mutex);
    int parked_before = 0;
    for (int i = 0; i < ovl_parked_count; i++) {
        if (ovl_parked[i].fd == fd) {
            parked_before = 1;
            break;
        }
    }
    if (!parked_before && ovl_try_recv(fd, bufs, buffer_count, from, fromlen, &err, &bytes, &out_flags)) {
        pthread_mutex_unlock(&ovl_mutex);
        if (flags_out)
            wr32(flags_out, out_flags);
        ovl_done(ovl, err, bytes, out_flags);
        if (err) {
            set_last_error(err);
            RET(SOCKET_ERROR);
            return;
        }
        if (bytes_out)
            wr32(bytes_out, (uint32_t)bytes);
        RET(0);
        return;
    }
    if (ovl_parked_count == OVL_MAX_PARKED) {
        pthread_mutex_unlock(&ovl_mutex);
        set_last_error(WSAENOBUFS);
        RET(SOCKET_ERROR);
        return;
    }
    __atomic_store_n((uint64_t *)PTR(ovl + OVERLAPPED_INTERNAL), (uint64_t)STATUS_PENDING_, __ATOMIC_RELEASE);
    wr64(ovl + OVERLAPPED_INTERNAL_HIGH, 0);
    ovl_parked[ovl_parked_count++] = (OvlRecv){ fd, bufs, from, fromlen, flags_out, ovl, buffer_count };
    pthread_mutex_unlock(&ovl_mutex);
    ovl_poke();
    set_last_error(WSA_IO_PENDING_);
    RET(SOCKET_ERROR);
}
// WSASendTo(s, WSABUF *bufs, count, *bytes, flags, to, tolen, OVERLAPPED *, completion routine): completes at once
void I_ws2_32_dll_WSASendTo(CPU *c) {
    int fd = sfd(A0);
    uint64_t bufs = A1;
    uint32_t buffer_count = (uint32_t)A2;
    uint64_t bytes_out = A3;
    uint64_t to = AN(5);
    uint32_t tolen = (uint32_t)AN(6);
    uint64_t ovl = AN(7);
    struct iovec iov[WSABUF_MAX];
    uint32_t iov_count = wsabufs_to_iov(bufs, buffer_count, iov);
    struct sockaddr_storage to_addr;
    socklen_t to_addr_len = to ? addr_in(to, tolen, &to_addr) : 0;
    struct msghdr message = { .msg_name = to_addr_len ? &to_addr : NULL,
                              .msg_namelen = to_addr_len,
                              .msg_iov = iov,
                              .msg_iovlen = (int)iov_count };
    ssize_t sent = sendmsg(fd, &message, 0);
    if (sent < 0 && (errno == EWOULDBLOCK || errno == EAGAIN)) {
        // a full send buffer: wait for room, as a blocking send would
        struct pollfd poll_entry = { fd, POLLOUT, 0 };
        poll(&poll_entry, 1, 1000);
        sent = sendmsg(fd, &message, 0);
    }
    uint32_t err = sent < 0 ? wsa_err(errno) : 0;
    if (sent < 0) {
        static int said;
        if (said++ < 8) {
            char text[64];
            net_addr_str(&to_addr, text, sizeof text);
            NET_LOG("[net] WSASendTo(%d, %s): %s\n", fd, text, strerror(errno));
        }
    }
    if (ovl)
        ovl_done(ovl, err, sent < 0 ? 0 : (uint64_t)sent, 0);
    if (err) {
        set_last_error(err);
        RET(SOCKET_ERROR);
        return;
    }
    if (bytes_out)
        wr32(bytes_out, (uint32_t)sent);
    RET(0);
}
// WSAGetOverlappedResult(s, OVERLAPPED *, *bytes, wait, *flags)
void I_ws2_32_dll_WSAGetOverlappedResult(CPU *c) {
    uint64_t ovl = A1;
    uint64_t bytes_out = A2;
    int wait = (int)(uint32_t)A3;
    uint64_t flags_out = AN(4);
    uint64_t status = __atomic_load_n((uint64_t *)PTR(ovl + OVERLAPPED_INTERNAL), __ATOMIC_ACQUIRE);
    if (status == STATUS_PENDING_) {
        if (!wait) {
            set_last_error(WSA_IO_INCOMPLETE_);
            RET(0);
            return;
        }
        uint64_t event = rd64(ovl + OVERLAPPED_EVENT) & ~OVERLAPPED_EVENT_NO_PORT;
        while ((status = __atomic_load_n((uint64_t *)PTR(ovl + OVERLAPPED_INTERNAL), __ATOMIC_ACQUIRE)) ==
               STATUS_PENDING_) {
            if (event)
                h_wait(1, &event, 0, 50);
            else
                usleep(1000);
        }
    }
    if (bytes_out)
        wr32(bytes_out, (uint32_t)rd64(ovl + OVERLAPPED_INTERNAL_HIGH));
    if (flags_out)
        wr32(flags_out, rd32(ovl + OVERLAPPED_OFFSET));
    if (status) {
        set_last_error((uint32_t)(status & 0xFFFF));
        RET(0);
        return;
    }
    RET(1);
}

// ---- GetAddrInfoExW: resolved on a helper thread when an OVERLAPPED is given (its event signals the end) ----
// ADDRINFOEXW: flags +0, family +4, socktype +8, protocol +12, addrlen +16, canonname +24, addr +32, blob +40,
// bloblen +48, provider +56, next +64 (72 bytes)
#define ADDRINFOEX_FLAGS 0
#define ADDRINFOEX_FAMILY 4
#define ADDRINFOEX_SOCKTYPE 8
#define ADDRINFOEX_PROTOCOL 12
#define ADDRINFOEX_ADDRLEN 16
#define ADDRINFOEX_ADDR 32
#define ADDRINFOEX_NEXT 64
#define ADDRINFOEX_SIZE 72
#define ADDRINFOEX_SOCKADDR_SIZE 28   // a sockaddr_in6, the largest
static uint64_t addrinfoex_list(const struct addrinfo *res) {
    uint64_t head = 0;
    uint64_t *link = &head;
    for (const struct addrinfo *info = res; info; info = info->ai_next) {
        if (info->ai_family != AF_INET && info->ai_family != AF_INET6)
            continue;
        uint8_t *entry = calloc(1, ADDRINFOEX_SIZE + ADDRINFOEX_SOCKADDR_SIZE);
        struct sockaddr_storage host_addr;
        memset(&host_addr, 0, sizeof host_addr);
        memcpy(&host_addr, info->ai_addr, info->ai_addrlen);
        uint32_t len = ADDRINFOEX_SOCKADDR_SIZE;
        uint64_t guest_sockaddr = G(entry + ADDRINFOEX_SIZE);
        addr_out(&host_addr, guest_sockaddr, G(&len));
        wr32(G(entry) + ADDRINFOEX_FLAGS, (uint32_t)info->ai_flags);
        wr32(G(entry) + ADDRINFOEX_FAMILY, info->ai_family == AF_INET6 ? W_AF_INET6 : AF_INET);
        wr32(G(entry) + ADDRINFOEX_SOCKTYPE, (uint32_t)info->ai_socktype);
        wr32(G(entry) + ADDRINFOEX_PROTOCOL, (uint32_t)info->ai_protocol);
        wr64(G(entry) + ADDRINFOEX_ADDRLEN, len);
        wr64(G(entry) + ADDRINFOEX_ADDR, guest_sockaddr);
        *link = G(entry);
        link = (uint64_t *)(entry + ADDRINFOEX_NEXT);
    }
    return head;
}
static uint32_t addrinfoex_resolve(const char *node, const char *serv, int family, int socktype, int protocol,
                                   int flags, uint64_t *out) {
    struct addrinfo hints = { .ai_family = family == W_AF_INET6 ? AF_INET6 : family,
                              .ai_socktype = socktype,
                              .ai_protocol = protocol,
                              .ai_flags = flags & (AI_PASSIVE | AI_CANONNAME | AI_NUMERICHOST) };
    struct addrinfo *res = NULL;
    int error = getaddrinfo(node, serv, &hints, &res);
    if (error) {
        *out = 0;
        return eai_err(error);
    }
    *out = addrinfoex_list(res);
    freeaddrinfo(res);
    return *out ? 0 : WSAHOST_NOT_FOUND;
}
typedef struct {
    char *node;
    char *serv;
    int family;
    int socktype;
    int protocol;
    int flags;
    uint64_t presult;
    uint64_t ovl;
} AiJob;
static void *addrinfoex_thread(void *arg) {
    AiJob *job = arg;
    uint64_t result;
    uint32_t err =
        addrinfoex_resolve(job->node, job->serv, job->family, job->socktype, job->protocol, job->flags, &result);
    wr64(job->presult, result);
    // GetAddrInfoExOverlappedResult reads the error from Internal
    __atomic_store_n((uint64_t *)PTR(job->ovl + OVERLAPPED_INTERNAL), (uint64_t)err, __ATOMIC_RELEASE);
    uint64_t event = rd64(job->ovl + OVERLAPPED_EVENT) & ~OVERLAPPED_EVENT_NO_PORT;
    if (event)
        ws_set_event(event);
    free(job->node);
    free(job->serv);
    free(job);
    return NULL;
}
// GetAddrInfoExW(name, service, namespace, nspid, hints, *result, timeout, OVERLAPPED *, routine, *cancel handle)
void I_ws2_32_dll_GetAddrInfoExW(CPU *c) {
    char *node = A0 ? w16_to_utf8(PTR(A0)) : NULL;
    char *serv = A1 ? w16_to_utf8(PTR(A1)) : NULL;
    uint64_t hints = AN(4);
    uint64_t presult = AN(5);
    uint64_t ovl = AN(7);
    uint64_t cancel = AN(9);
    int family = hints ? (int)rd32(hints + ADDRINFOEX_FAMILY) : 0;
    int socktype = hints ? (int)rd32(hints + ADDRINFOEX_SOCKTYPE) : 0;
    int protocol = hints ? (int)rd32(hints + ADDRINFOEX_PROTOCOL) : 0;
    int flags = hints ? (int)rd32(hints + ADDRINFOEX_FLAGS) : 0;
    if (cancel)
        wr64(cancel, 0);
    if (!ovl) {
        uint64_t result;
        uint32_t err = addrinfoex_resolve(node, serv, family, socktype, protocol, flags, &result);
        free(node);
        free(serv);
        wr64(presult, result);
        RET(err);
        return;
    }
    AiJob *job = calloc(1, sizeof *job);
    *job = (AiJob){ node, serv, family, socktype, protocol, flags, presult, ovl };
    __atomic_store_n((uint64_t *)PTR(ovl + OVERLAPPED_INTERNAL), (uint64_t)WSA_IO_PENDING_, __ATOMIC_RELEASE);
    pthread_t thread;
    pthread_create(&thread, NULL, addrinfoex_thread, job);
    pthread_detach(thread);
    RET(WSA_IO_PENDING_);
}
// GetAddrInfoExOverlappedResult(OVERLAPPED *): the error, WSA_IO_INCOMPLETE until it ends
void I_ws2_32_dll_GetAddrInfoExOverlappedResult(CPU *c) {
    uint64_t status = __atomic_load_n((uint64_t *)PTR(A0 + OVERLAPPED_INTERNAL), __ATOMIC_ACQUIRE);
    RET(status == WSA_IO_PENDING_ ? WSA_IO_INCOMPLETE_ : (uint32_t)status);
}
void I_ws2_32_dll_FreeAddrInfoExW(CPU *c) {
    for (uint64_t entry = A0; entry;) {
        uint64_t next = rd64(entry + ADDRINFOEX_NEXT);
        free(PTR(entry));
        entry = next;
    }
}

// GetBestInterface(dest IPv4 in network order, *index): the interface the route to dest leaves through, found by
// connecting a UDP socket (no packet is sent) and matching its local address
#define ERROR_INVALID_PARAMETER 87
#define ERROR_NOT_FOUND 1168
#define DISCARD_PORT 9   // any port does: connecting a UDP socket only picks the route
#define ANY_PUBLIC_IPV4 0x08080808   // 8.8.8.8, for the default route when no destination is given
void I_iphlpapi_dll_GetBestInterface(CPU *c) {
    uint32_t dest = (uint32_t)A0;
    uint64_t out = A1;
    if (!out) {
        RET(ERROR_INVALID_PARAMETER);
        return;
    }
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in dest_addr = { .sin_len = sizeof dest_addr,
                                     .sin_family = AF_INET,
                                     .sin_port = htons(DISCARD_PORT) };
    dest_addr.sin_addr.s_addr = dest ? dest : htonl(ANY_PUBLIC_IPV4);
    struct sockaddr_in local_addr;
    socklen_t local_len = sizeof local_addr;
    unsigned index = 0;
    if (fd >= 0 && !connect(fd, (struct sockaddr *)&dest_addr, sizeof dest_addr) &&
        !getsockname(fd, (struct sockaddr *)&local_addr, &local_len)) {
        struct ifaddrs *ifs = NULL;
        if (!getifaddrs(&ifs)) {
            for (struct ifaddrs *ifa = ifs; ifa; ifa = ifa->ifa_next) {
                if (ifa->ifa_addr && ifa->ifa_addr->sa_family == AF_INET &&
                    ((struct sockaddr_in *)ifa->ifa_addr)->sin_addr.s_addr == local_addr.sin_addr.s_addr) {
                    index = if_nametoindex(ifa->ifa_name);
                    break;
                }
            }
            freeifaddrs(ifs);
        }
    }
    if (fd >= 0)
        close(fd);
    if (!index) {
        RET(ERROR_NOT_FOUND);
        return;
    }
    wr32(out, index);
    RET(0);
}
