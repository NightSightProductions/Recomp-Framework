// WinINet (W functions) on NSURLSession: synchronous HTTP(S) requests. A request runs when HttpSendRequestW is
// called and its whole body is kept for InternetReadFile. Async mode (INTERNET_FLAG_ASYNC) is not implemented: the
// calls complete before they return. Added for BLR Classic.
#import <Foundation/Foundation.h>
#include "rt32.h"

#define ERROR_INVALID_HANDLE 6
#define ERROR_INTERNET_INVALID_URL 12005
#define ERROR_INTERNET_UNRECOGNIZED_SCHEME 12006
#define ERROR_INTERNET_INCORRECT_HANDLE_TYPE 12018
#define ERROR_INTERNET_CANNOT_CONNECT 12029
#define INTERNET_FLAG_SECURE 0x00800000u
#define INTERNET_SCHEME_HTTP 3
#define INTERNET_SCHEME_HTTPS 4

// URL_COMPONENTSW: each part is a (pointer, length) pair; the scheme number and the port sit between them
#define URL_SCHEME 4
#define URL_SCHEME_NUMBER 12
#define URL_HOST_NAME 16
#define URL_PORT 24
#define URL_USER_NAME 28
#define URL_PASSWORD 36
#define URL_PATH 44
#define URL_EXTRA_INFO 52

// One handle: a session (InternetOpen), a connection to a server (InternetConnect) or a request (HttpOpenRequest).
typedef struct {
    int used;
    int kind;
    char host[256];
    uint16_t port;
    char verb[16];
    char path[1024];
    int secure;
    uint8_t *body;   // the response, whole
    size_t len;
    size_t pos;   // how much of it InternetReadFile has handed out
    int status;
} Inet;
enum { K_SESSION = 1, K_CONNECT, K_REQUEST };
#define MAX_HANDLES 64
#define HANDLE_BASE 0x00CC0000u   // handles are this plus the slot, so a stray number isn't taken for one
static Inet inets[MAX_HANDLES];

static Inet *handle_object(uint32_t handle) {
    uint32_t index = handle - HANDLE_BASE;
    return index < MAX_HANDLES && inets[index].used ? &inets[index] : NULL;
}

// a new handle of `kind`; 0 when every slot is taken (slot 0 is never used, so no handle is HANDLE_BASE)
static uint32_t new_handle(int kind) {
    for (int i = 1; i < MAX_HANDLES; i++) {
        if (!inets[i].used) {
            memset(&inets[i], 0, sizeof inets[i]);
            inets[i].used = 1;
            inets[i].kind = kind;
            return HANDLE_BASE + (uint32_t)i;
        }
    }
    return 0;
}

// RT_TRACE_NET=1: log each connection and request
static int trace(void) {
    static int trace_on = -1;
    if (trace_on < 0)
        trace_on = getenv("RT_TRACE_NET") != NULL;
    return trace_on;
}

// a guest UTF-16 string (NULL: empty) as UTF-8
static void guest_utf8(uint32_t wide, char *out, size_t size) {
    if (wide)
        w_to_utf8((const uint16_t *)G2H(wide), out, size);
    else if (size)
        out[0] = 0;
}

SHIM(wininet_InternetOpenW, 5) {   // (agent, access type, proxy, bypass, flags)
    if (trace())
        rt_log("[inet] InternetOpenW flags 0x%x", ARG(4));
    return new_handle(K_SESSION);
}

SHIM(wininet_InternetConnectW, 8) {   // (session, server, port, user, password, service, flags, context)
    uint32_t handle = new_handle(K_CONNECT);
    Inet *connection = handle_object(handle);
    if (!connection)
        return 0;
    guest_utf8(ARG(1), connection->host, sizeof connection->host);
    connection->port = (uint16_t)ARG(2);
    if (trace())
        rt_log("[inet] InternetConnectW %s:%u", connection->host, connection->port);
    return handle;
}

SHIM(wininet_HttpOpenRequestW, 8) {   // (connection, verb, object, version, referrer, accept types, flags, context)
    Inet *connection = handle_object(ARG(0));
    if (!connection) {
        LAST_ERROR = ERROR_INVALID_HANDLE;
        return 0;
    }
    uint32_t handle = new_handle(K_REQUEST);
    Inet *request = handle_object(handle);
    if (!request)
        return 0;
    snprintf(request->host, sizeof request->host, "%s", connection->host);
    request->port = connection->port;
    guest_utf8(ARG(1), request->verb, sizeof request->verb);
    if (!request->verb[0])
        snprintf(request->verb, sizeof request->verb, "GET");
    guest_utf8(ARG(2), request->path, sizeof request->path);
    request->secure = (ARG(6) & INTERNET_FLAG_SECURE) != 0 || request->port == 443;
    return handle;
}

SHIM(wininet_HttpSendRequestW, 5) {   // (request, headers, headers length, optional data, optional length)
    Inet *request = handle_object(ARG(0));
    if (!request) {
        LAST_ERROR = ERROR_INVALID_HANDLE;
        return 0;
    }
    if (!(rt_game.features & RT_F_NETWORK)) {   // network off
        LAST_ERROR = ERROR_INTERNET_CANNOT_CONNECT;
        return 0;
    }
    char headers[2048] = "";
    guest_utf8(ARG(1), headers, sizeof headers);
    char url[1400];
    uint16_t default_port = request->secure ? 443 : 80;
    snprintf(url, sizeof url, "%s://%s:%u%s%s", request->secure ? "https" : "http", request->host,
             request->port ? request->port : default_port, request->path[0] == '/' ? "" : "/", request->path);
    NSMutableURLRequest *url_request =
        [NSMutableURLRequest requestWithURL:[NSURL URLWithString:[NSString stringWithUTF8String:url]]];
    if (!url_request) {
        LAST_ERROR = ERROR_INTERNET_INVALID_URL;
        return 0;
    }
    url_request.HTTPMethod = [NSString stringWithUTF8String:request->verb];
    url_request.timeoutInterval = 15;
    // "Name: value" lines separated by CR LF
    for (char *line = strtok(headers, "\r\n"); line; line = strtok(NULL, "\r\n")) {
        char *colon = strchr(line, ':');
        if (!colon)
            continue;
        *colon = 0;
        char *value = colon + 1;
        while (*value == ' ')
            value++;
        [url_request setValue:[NSString stringWithUTF8String:value]
            forHTTPHeaderField:[NSString stringWithUTF8String:line]];
    }
    if (ARG(3) && ARG(4))
        url_request.HTTPBody = [NSData dataWithBytes:G2H(ARG(3)) length:ARG(4)];
    // WinINet's synchronous mode: wait here for the whole response
    __block NSData *received = nil;
    __block NSInteger status = 0;
    __block NSError *error = nil;
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    [[NSURLSession.sharedSession dataTaskWithRequest:url_request
                                   completionHandler:^(NSData *data, NSURLResponse *response, NSError *task_error) {
                                     received = data;
                                     error = task_error;
                                     BOOL http = [response isKindOfClass:NSHTTPURLResponse.class];
                                     status = http ? ((NSHTTPURLResponse *)response).statusCode : 0;
                                     dispatch_semaphore_signal(done);
                                   }] resume];
    dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
    if (trace())
        rt_log("[inet] %s %s -> %ld, %lu bytes%s", request->verb, url, (long)status, (unsigned long)received.length,
               error ? " (error)" : "");
    if (error) {
        LAST_ERROR = ERROR_INTERNET_CANNOT_CONNECT;
        return 0;
    }
    free(request->body);
    request->len = received.length;
    request->pos = 0;
    request->status = (int)status;
    request->body = malloc(request->len ? request->len : 1);
    if (request->len)
        memcpy(request->body, received.bytes, request->len);
    return 1;
}

SHIM(wininet_InternetReadFile, 4) {   // (request, buffer, bytes wanted, bytes read*)
    Inet *request = handle_object(ARG(0));
    if (!request) {
        LAST_ERROR = ERROR_INVALID_HANDLE;
        return 0;
    }
    size_t count = request->len - request->pos;
    if (count > ARG(2))
        count = ARG(2);
    if (count)
        memcpy(G2H(ARG(1)), request->body + request->pos, count);
    request->pos += count;
    if (ARG(3))
        wr32(ARG(3), (uint32_t)count);
    return 1;
}

SHIM(wininet_InternetCloseHandle, 1) {
    Inet *object = handle_object(ARG(0));
    if (object) {
        free(object->body);
        object->used = 0;
    }
    return 1;
}

SHIM(wininet_InternetSetOptionW, 4) {
    return 1;
}

SHIM(wininet_InternetQueryOptionW, 4) {
    LAST_ERROR = ERROR_INTERNET_INCORRECT_HANDLE_TYPE;
    return 0;
}

SHIM(wininet_InternetSetStatusCallbackW, 2) {
    return 0;
}

// InternetCrackUrlW(url, length, flags, URL_COMPONENTSW *): a part whose pointer is NULL and length nonzero gets a
// pointer into the URL and its length; a buffer gets a copy
static void url_part(uint32_t components, int field, uint32_t url, const uint16_t *start, size_t length) {
    uint32_t pointer = rd32(components + (uint32_t)field);
    uint32_t capacity = rd32(components + (uint32_t)field + 4);
    if (!pointer) {
        if (capacity) {
            uint32_t guest_start = start ? url + (uint32_t)((const uint8_t *)start - (const uint8_t *)G2H(url)) : 0;
            wr32(components + (uint32_t)field, guest_start);
            wr32(components + (uint32_t)field + 4, (uint32_t)length);
        }
        return;
    }
    size_t copied = length < capacity ? length : (capacity ? capacity - 1 : 0);
    if (start)
        memcpy(G2H(pointer), start, 2 * copied);
    wr16(pointer + 2 * (uint32_t)copied, 0);
    wr32(components + (uint32_t)field + 4, (uint32_t)copied);
}

SHIM(wininet_InternetCrackUrlW, 4) {
    uint32_t url = ARG(0);
    uint32_t components = ARG(3);
    const uint16_t *text = (const uint16_t *)G2H(url);
    size_t length = ARG(1) ? ARG(1) : w_len(text);
    size_t scheme_length = 0;
    while (scheme_length + 2 < length &&
           !(text[scheme_length] == ':' && text[scheme_length + 1] == '/' && text[scheme_length + 2] == '/'))
        scheme_length++;
    if (scheme_length + 2 >= length) {
        LAST_ERROR = ERROR_INTERNET_UNRECOGNIZED_SCHEME;
        return 0;
    }
    int secure = scheme_length == 5 && (text[4] == 's' || text[4] == 'S');
    url_part(components, URL_SCHEME, url, text, scheme_length);
    wr32(components + URL_SCHEME_NUMBER, secure ? INTERNET_SCHEME_HTTPS : INTERNET_SCHEME_HTTP);
    size_t host_start = scheme_length + 3;
    size_t host_end = host_start;
    while (host_end < length && text[host_end] != '/' && text[host_end] != ':' && text[host_end] != '?')
        host_end++;
    url_part(components, URL_HOST_NAME, url, text + host_start, host_end - host_start);
    uint16_t port = secure ? 443 : 80;
    size_t path_start = host_end;
    if (host_end < length && text[host_end] == ':') {
        port = 0;
        path_start = host_end + 1;
        while (path_start < length && text[path_start] >= '0' && text[path_start] <= '9')
            port = (uint16_t)(port * 10 + (text[path_start++] - '0'));
    }
    wr16(components + URL_PORT, port);
    url_part(components, URL_USER_NAME, url, NULL, 0);
    url_part(components, URL_PASSWORD, url, NULL, 0);
    size_t query_start = path_start;
    while (query_start < length && text[query_start] != '?' && text[query_start] != '#')
        query_start++;
    url_part(components, URL_PATH, url, text + path_start, query_start - path_start);
    url_part(components, URL_EXTRA_INFO, url, text + query_start, length - query_start);
    return 1;
}
