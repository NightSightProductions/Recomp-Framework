// winhttp.dll on NSURLSession. Sessions, connections and requests are host structs (HINTERNET = pointer).
//
// Synchronous mode: the HTTP exchange runs in WinHttpReceiveResponse.
// Asynchronous mode (WinHttpOpen with WINHTTP_FLAG_ASYNC): calls return at once and a worker thread, with
// its own guest CPU, performs the work and calls the status callback with the usual notifications
// (SENDREQUEST_COMPLETE, WRITE_COMPLETE, HEADERS_AVAILABLE, DATA_AVAILABLE, READ_COMPLETE, REQUEST_ERROR,
// HANDLE_CLOSING), in order, one at a time.
// Bodies are buffered in memory (the game's requests and responses are small).
#import <Foundation/Foundation.h>
#include <pthread.h>
#include <dirent.h>
#include <sys/resource.h>
#include "rt.h"
#include "game.h"

#define FLAG_ASYNC 0x10000000u
#define FLAG_SECURE 0x00800000u
enum {
    ST_HANDLE_CLOSING = 0x00000800,
    ST_HEADERS_AVAILABLE = 0x00020000,
    ST_DATA_AVAILABLE = 0x00040000,
    ST_READ_COMPLETE = 0x00080000,
    ST_WRITE_COMPLETE = 0x00100000,
    ST_REQUEST_ERROR = 0x00200000,
    ST_SENDREQUEST_COMPLETE = 0x00400000,
};
enum {
    API_RECEIVE_RESPONSE = 1,
    API_QUERY_DATA_AVAILABLE = 2,
    API_READ_DATA = 3,
    API_WRITE_DATA = 4,
    API_SEND_REQUEST = 5
};
#define ERROR_INVALID_HANDLE 6
#define ERROR_INSUFFICIENT_BUFFER 122
#define ERROR_WINHTTP_INCORRECT_HANDLE_STATE 12019
#define ERROR_WINHTTP_TIMEOUT 12002
#define ERROR_WINHTTP_NAME_NOT_RESOLVED 12007
#define ERROR_WINHTTP_HEADER_NOT_FOUND 12150
#define ERROR_WINHTTP_CANNOT_CONNECT 12029
#define ERROR_WINHTTP_CONNECTION_ERROR 12030
#define ERROR_WINHTTP_SECURE_FAILURE 12175

// WinHttpQueryHeaders info levels
#define WINHTTP_QUERY_CONTENT_TYPE 1
#define WINHTTP_QUERY_CONTENT_LENGTH 5
#define WINHTTP_QUERY_VERSION 18
#define WINHTTP_QUERY_STATUS_CODE 19
#define WINHTTP_QUERY_STATUS_TEXT 20
#define WINHTTP_QUERY_RAW_HEADERS 21
#define WINHTTP_QUERY_RAW_HEADERS_CRLF 22
#define WINHTTP_QUERY_CONTENT_ENCODING 29
#define WINHTTP_QUERY_LOCATION 33
#define WINHTTP_QUERY_CUSTOM 65535
#define WINHTTP_QUERY_LEVEL_MASK 0xFFFF
#define WINHTTP_QUERY_FLAG_NUMBER 0x20000000u
#define WINHTTP_OPTION_CONTEXT_VALUE 45
#define DEFAULT_TIMEOUT_MS 30000
#define TRACE_BODY_LIMIT 4000   // how much of a body the RT_HTTP_TRACE log shows

// a tag in each handle, so a handle of the wrong kind is refused
enum { HANDLE_SESSION = 0x5345, HANDLE_CONNECT = 0x434F, HANDLE_REQUEST = 0x5251 };
typedef struct HttpHandle {
    int kind;
    int async;
    // the status callback and its notification mask
    uint64_t callback;
    uint32_t notify_mask;
    uint64_t context;
    struct HttpHandle *parent;
    int timeout_ms;
    // connect
    char *host;
    uint16_t port;
    // request
    char *verb;
    char *path;
    int secure;
    NSMutableDictionary<NSString *, NSString *> *headers;
    NSMutableData *body;
    int status;
    NSDictionary *response_headers;
    NSData *response;
    size_t read_pos;
    char *status_text;
    int worker_slot;   // async: 1 + the worker this handle's jobs run on (keeps its callbacks in order)
} HttpHandle;

// wide (length chars, or -1 = NUL-terminated) -> malloc'd UTF-8
static char *wide_to_utf8(uint64_t wide, int64_t length) {
    if (!wide)
        return strdup("");
    if (length < 0)
        return w16_to_utf8(PTR(wide));
    uint16_t *terminated = malloc(((size_t)length + 1) * 2);
    memcpy(terminated, PTR(wide), (size_t)length * 2);
    terminated[length] = 0;
    char *utf8 = w16_to_utf8(terminated);
    free(terminated);
    return utf8;
}
static void add_headers(HttpHandle *request, const char *text) {   // "Name: value\r\n..." lines
    char *copy = strdup(text);
    char *save = NULL;
    for (char *line = strtok_r(copy, "\r\n", &save); line; line = strtok_r(NULL, "\r\n", &save)) {
        char *colon = strchr(line, ':');
        if (!colon)
            continue;
        *colon = 0;
        char *value = colon + 1;
        while (*value == ' ')
            value++;
        request->headers[[NSString stringWithUTF8String:line]] = [NSString stringWithUTF8String:value];
    }
    free(copy);
}

// ---------------- the async workers ----------------
enum { JOB_CLOSE = 99 };   // a job's api: API_* or JOB_CLOSE
typedef struct Job {
    HttpHandle *handle;
    int api;
    uint32_t length;
    uint64_t buffer;
    uint64_t out;
    struct Job *next;
} Job;
// A pool of workers, each with its own guest CPU for status callbacks. Every request handle is pinned to one worker
// (round-robin), so its notifications stay in order while different requests run in parallel: the game probes several
// regional servers at once with a short timeout, and a slow one must not hold up the rest.
#define WORKER_COUNT 16
typedef struct {
    Job *queue;
    Job *tail;
    pthread_mutex_t mutex;
    pthread_cond_t wakeup;
    CPU *cpu;
    int started;
} Worker;
static Worker workers[WORKER_COUNT];
static pthread_mutex_t workers_mutex = PTHREAD_MUTEX_INITIALIZER;
static int next_worker;

static void notify(CPU *c, HttpHandle *handle, uint32_t status, uint64_t info, uint32_t length) {
    HttpHandle *owner = handle;
    while (owner && !owner->callback)
        owner = owner->parent;   // the callback set on this handle or inherited
    if (!owner || !(owner->notify_mask & status))
        return;
    uint64_t args[5] = { G(handle), handle->context, status, info, length };
    guest_call(c, owner->callback, 5, args);
}
static uint32_t winhttp_error(NSError *error) {
    if (!error)
        return 0;
    switch (error.code) {
    case NSURLErrorTimedOut:
        return ERROR_WINHTTP_TIMEOUT;
    case NSURLErrorCannotFindHost:
    case NSURLErrorDNSLookupFailed:
        return ERROR_WINHTTP_NAME_NOT_RESOLVED;
    case NSURLErrorCannotConnectToHost:
    case NSURLErrorNotConnectedToInternet:
        return ERROR_WINHTTP_CANNOT_CONNECT;
    case NSURLErrorSecureConnectionFailed:
    case NSURLErrorServerCertificateUntrusted:
    case NSURLErrorServerCertificateHasBadDate:
        return ERROR_WINHTTP_SECURE_FAILURE;
    default:
        return ERROR_WINHTTP_CONNECTION_ERROR;
    }
}
// perform the HTTP exchange (blocking); returns 0 or a WinHTTP error code
static uint32_t perform_exchange(HttpHandle *request) {
    HttpHandle *connection = request->parent;
    HttpHandle *session = connection ? connection->parent : NULL;
    uint16_t port = connection->port ? connection->port : (request->secure ? 443 : 80);
    int default_port = port == (request->secure ? 443 : 80);
    NSString *url = [NSString stringWithFormat:@"%s://%s%@%s", request->secure ? "https" : "http", connection->host,
                                               default_port ? @"" : [NSString stringWithFormat:@":%u", port],
                                               request->path[0] == '/' ? request->path : "/"];
    if (request->path[0] && request->path[0] != '/')
        url = [url stringByAppendingString:[NSString stringWithUTF8String:request->path]];
    NSMutableURLRequest *url_request = [NSMutableURLRequest requestWithURL:[NSURL URLWithString:url]];
    if (!url_request.URL) {
        rt_log("[winhttp] bad URL %s\n", url.UTF8String);
        return ERROR_WINHTTP_NAME_NOT_RESOLVED;
    }
    url_request.HTTPMethod = [NSString stringWithUTF8String:request->verb];
    for (NSString *name in request->headers)
        [url_request setValue:request->headers[name] forHTTPHeaderField:name];
    if (request->body.length)
        url_request.HTTPBody = request->body;
    int timeout_ms = request->timeout_ms              ? request->timeout_ms
                     : session && session->timeout_ms ? session->timeout_ms
                                                      : DEFAULT_TIMEOUT_MS;
    url_request.timeoutInterval = timeout_ms / 1000.0;
    __block NSHTTPURLResponse *response = nil;
    __block NSData *data = nil;
    __block NSError *error = nil;
    uint64_t started_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    NSURLSessionConfiguration *configuration = [NSURLSessionConfiguration ephemeralSessionConfiguration];
    NSURLSession *url_session = [NSURLSession sessionWithConfiguration:configuration];
    [[url_session dataTaskWithRequest:url_request
                    completionHandler:^(NSData *received, NSURLResponse *received_response, NSError *received_error) {
                        data = received;
                        response = (NSHTTPURLResponse *)received_response;
                        error = received_error;
                        dispatch_semaphore_signal(done);
                    }] resume];
    dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
    [url_session finishTasksAndInvalidate];
    static int logged;
    double elapsed_ms = (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - started_ns) / 1e6;
    if (logged++ < 400)
        rt_log("[winhttp] %s %s -> %ld (%.0f ms, %lu bytes)%s%s\n", request->verb, url.UTF8String,
               (long)(response ? response.statusCode : 0), elapsed_ms, (unsigned long)data.length,
               error ? " error: " : "", error ? error.localizedDescription.UTF8String : "");
    if (error) {
        // what kind of failure, and whether the process is out of file descriptors (a lookup then fails at once)
        static int failures;
        int open_fds = 0;
        if (failures++ < 40 || failures % 200 == 0) {
            DIR *fd_dir = opendir("/dev/fd");
            if (fd_dir) {
                while (readdir(fd_dir))
                    open_fds++;
                closedir(fd_dir);
            }
            struct rlimit fd_limit = { 0 };
            getrlimit(RLIMIT_NOFILE, &fd_limit);
            rt_log("[winhttp]   failure #%d: %s code %ld; %d file descriptors open (limit %llu)\n", failures,
                   error.domain.UTF8String, (long)error.code, open_fds, (unsigned long long)fd_limit.rlim_cur);
        }
    }
    if (getenv("RT_HTTP_TRACE")) {   // full exchange, for debugging online services
        rt_log("[winhttp] >>> %s %s\n", request->verb, url.UTF8String);
        for (NSString *name in url_request.allHTTPHeaderFields)
            rt_log("[winhttp] >>> %s: %s\n", name.UTF8String, [url_request.allHTTPHeaderFields[name] UTF8String]);
        if (request->body.length)
            rt_log("[winhttp] >>> body (%lu): %.*s\n", (unsigned long)request->body.length,
                   (int)(request->body.length > TRACE_BODY_LIMIT ? TRACE_BODY_LIMIT : request->body.length),
                   (const char *)request->body.bytes);
        if (response)
            for (NSString *name in response.allHeaderFields)
                rt_log("[winhttp] <<< %s: %s\n", [name description].UTF8String,
                       [[response.allHeaderFields[name] description] UTF8String]);
        if (data.length)
            rt_log("[winhttp] <<< body (%lu): %.*s\n", (unsigned long)data.length,
                   (int)(data.length > TRACE_BODY_LIMIT ? TRACE_BODY_LIMIT : data.length), (const char *)data.bytes);
    }
    if (error || !response)
        return winhttp_error(error) ? winhttp_error(error) : ERROR_WINHTTP_CONNECTION_ERROR;
    request->status = (int)response.statusCode;
    request->response_headers = response.allHeaderFields;
    request->response = data ? data : [NSData data];
    request->read_pos = 0;
    free(request->status_text);
    request->status_text = strdup([NSHTTPURLResponse localizedStringForStatusCode:response.statusCode].UTF8String);
    return 0;
}
static uint32_t bytes_available(HttpHandle *request) {
    return request->response ? (uint32_t)(request->response.length - request->read_pos) : 0;
}
static uint32_t read_into(HttpHandle *request, uint64_t buffer, uint32_t size) {
    uint32_t count = bytes_available(request);
    if (count > size)
        count = size;
    if (count)
        memcpy(PTR(buffer), (const uint8_t *)request->response.bytes + request->read_pos, count);
    request->read_pos += count;
    return count;
}
static void async_error(CPU *c, HttpHandle *handle, int api, uint32_t error) {
    uint64_t result[2] = { (uint64_t)api, error };   // WINHTTP_ASYNC_RESULT { DWORD_PTR dwResult; DWORD dwError }
    notify(c, handle, ST_REQUEST_ERROR, G(result), sizeof result);
}
static void *worker_main(void *argument) {
    Worker *worker = argument;
    CPU *worker_cpu = worker->cpu;
    rt_thread_signals();
    rt_set_cur(worker_cpu);
    pthread_setname_np("WinHTTP");
    for (;;) {
        pthread_mutex_lock(&worker->mutex);
        while (!worker->queue)
            pthread_cond_wait(&worker->wakeup, &worker->mutex);
        Job *job = worker->queue;
        worker->queue = job->next;
        if (!worker->queue)
            worker->tail = NULL;
        pthread_mutex_unlock(&worker->mutex);
        HttpHandle *handle = job->handle;
        uint32_t count;
        @autoreleasepool {
            switch (job->api) {
            case API_SEND_REQUEST:
                notify(worker_cpu, handle, ST_SENDREQUEST_COMPLETE, 0, 0);
                break;
            case API_WRITE_DATA:
                count = job->length;
                notify(worker_cpu, handle, ST_WRITE_COMPLETE, G(&count), 4);
                break;
            case API_RECEIVE_RESPONSE: {
                uint32_t error = perform_exchange(handle);
                if (error)
                    async_error(worker_cpu, handle, API_RECEIVE_RESPONSE, error);
                else
                    notify(worker_cpu, handle, ST_HEADERS_AVAILABLE, 0, 0);
                break;
            }
            case API_QUERY_DATA_AVAILABLE:
                count = bytes_available(handle);
                if (job->out)
                    wr32(job->out, count);
                notify(worker_cpu, handle, ST_DATA_AVAILABLE, G(&count), 4);
                break;
            case API_READ_DATA:
                count = read_into(handle, job->buffer, job->length);
                if (job->out)
                    wr32(job->out, count);
                notify(worker_cpu, handle, ST_READ_COMPLETE, job->buffer, count);
                break;
            case JOB_CLOSE: {
                uint64_t handle_value = G(handle);
                notify(worker_cpu, handle, ST_HANDLE_CLOSING, G(&handle_value), 8);
                free(handle->host);
                free(handle->verb);
                free(handle->path);
                free(handle->status_text);
                handle->status_text = NULL;
                handle->path = NULL;
                handle->verb = NULL;
                handle->host = NULL;
                handle->headers = nil;
                handle->body = nil;
                handle->response = nil;
                handle->response_headers = nil;
                // the struct itself stays: requests still walk ->parent to find the status callback after
                // their connection/session is closed (Windows keeps parents alive until children close)
                break;
            }
            }
        }
        free(job);
    }
    return NULL;
}
static void enqueue(HttpHandle *handle, int api, uint32_t length, uint64_t buffer, uint64_t out) {
    pthread_mutex_lock(&workers_mutex);
    if (!handle->worker_slot)
        handle->worker_slot = 1 + next_worker++ % WORKER_COUNT;
    Worker *worker = &workers[handle->worker_slot - 1];
    if (!worker->started) {
        pthread_mutex_init(&worker->mutex, NULL);
        pthread_cond_init(&worker->wakeup, NULL);
        worker->cpu = cpu_new(1u << 20);
        worker->started = 1;
        pthread_t thread;
        pthread_create(&thread, NULL, worker_main, worker);
        pthread_detach(thread);
    }
    pthread_mutex_unlock(&workers_mutex);
    Job *job = calloc(1, sizeof *job);
    *job = (Job){ handle, api, length, buffer, out, NULL };
    pthread_mutex_lock(&worker->mutex);
    if (worker->tail)
        worker->tail->next = job;
    else
        worker->queue = job;
    worker->tail = job;
    pthread_cond_signal(&worker->wakeup);
    pthread_mutex_unlock(&worker->mutex);
}
static HttpHandle *handle_of(uint64_t pointer, int kind) {
    HttpHandle *handle = PTR(pointer);
    return handle && handle->kind == kind ? handle : NULL;
}

// ---------------- API ----------------
// As if WinHTTP were unavailable: RT_NO_HTTP=1, or rt_game.offline_no_http with the Steam layer offline
void I_winhttp_dll_WinHttpCheckPlatform(CPU *c) {
    int unavailable = getenv("RT_NO_HTTP") || (rt_game.offline_no_http && rt_steam_offline());
    if (unavailable)
        rt_log("[winhttp] WinHttpCheckPlatform -> unavailable (%s)\n",
               getenv("RT_NO_HTTP") ? "RT_NO_HTTP" : "Steam offline");
    RET(!unavailable);
}
// WinHttpOpen(agent, accessType, proxy, bypass, flags)
void I_winhttp_dll_WinHttpOpen(CPU *c) {
    HttpHandle *session = calloc(1, sizeof *session);
    session->kind = HANDLE_SESSION;
    session->async = ((uint32_t)AN(4) & FLAG_ASYNC) != 0;
    char *agent = wide_to_utf8(A0, -1);
    rt_log("[winhttp] session \"%s\"%s\n", agent, session->async ? " (async)" : "");
    free(agent);
    RET(G(session));
}
// WinHttpConnect(session, server, port, reserved)
void I_winhttp_dll_WinHttpConnect(CPU *c) {
    HttpHandle *session = handle_of(A0, HANDLE_SESSION);
    if (!session) {
        set_last_error(ERROR_INVALID_HANDLE);
        RET(0);
        return;
    }
    HttpHandle *connection = calloc(1, sizeof *connection);
    connection->kind = HANDLE_CONNECT;
    connection->parent = session;
    connection->async = session->async;
    connection->host = wide_to_utf8(A1, -1);
    connection->port = (uint16_t)A2;
    RET(G(connection));
}
// WinHttpOpenRequest(connect, verb, object, version, referrer, acceptTypes, flags)
void I_winhttp_dll_WinHttpOpenRequest(CPU *c) {
    HttpHandle *connection = handle_of(A0, HANDLE_CONNECT);
    if (!connection) {
        set_last_error(ERROR_INVALID_HANDLE);
        RET(0);
        return;
    }
    HttpHandle *request = calloc(1, sizeof *request);
    request->kind = HANDLE_REQUEST;
    request->parent = connection;
    request->async = connection->async;
    request->verb = A1 ? wide_to_utf8(A1, -1) : strdup("GET");
    request->path = A2 ? wide_to_utf8(A2, -1) : strdup("/");
    request->secure = ((uint32_t)AN(6) & FLAG_SECURE) != 0;
    request->headers = [NSMutableDictionary new];
    request->body = [NSMutableData new];
    RET(G(request));
}
// WinHttpAddRequestHeaders(request, headers, length, modifiers)
void I_winhttp_dll_WinHttpAddRequestHeaders(CPU *c) {
    HttpHandle *request = handle_of(A0, HANDLE_REQUEST);
    if (!request) {
        set_last_error(ERROR_INVALID_HANDLE);
        RET(0);
        return;
    }
    char *headers = wide_to_utf8(A1, (int32_t)A2 == -1 ? -1 : (int64_t)(uint32_t)A2);
    add_headers(request, headers);
    free(headers);
    RET(1);
}
// WinHttpSendRequest(request, headers, headersLength, optional, optionalLength, totalLength, context)
void I_winhttp_dll_WinHttpSendRequest(CPU *c) {
    HttpHandle *request = handle_of(A0, HANDLE_REQUEST);
    if (!request) {
        set_last_error(ERROR_INVALID_HANDLE);
        RET(0);
        return;
    }
    if (A1) {
        char *headers = wide_to_utf8(A1, (int32_t)A2 == -1 ? -1 : (int64_t)(uint32_t)A2);
        add_headers(request, headers);
        free(headers);
    }
    if (A3 && (uint32_t)AN(4))
        [request->body appendBytes:PTR(A3) length:(uint32_t)AN(4)];   // optional data is the 4th arg (r9)
    request->context = AN(6);
    if (request->async)
        enqueue(request, API_SEND_REQUEST, 0, 0, 0);
    RET(1);
}
// WinHttpWriteData(request, buffer, length, *written)
void I_winhttp_dll_WinHttpWriteData(CPU *c) {
    HttpHandle *request = handle_of(A0, HANDLE_REQUEST);
    if (!request) {
        set_last_error(ERROR_INVALID_HANDLE);
        RET(0);
        return;
    }
    [request->body appendBytes:PTR(A1) length:(uint32_t)A2];
    if (A3)
        wr32(A3, (uint32_t)A2);
    if (request->async)
        enqueue(request, API_WRITE_DATA, (uint32_t)A2, 0, 0);
    RET(1);
}
// WinHttpReceiveResponse(request, reserved)
void I_winhttp_dll_WinHttpReceiveResponse(CPU *c) {
    HttpHandle *request = handle_of(A0, HANDLE_REQUEST);
    if (!request) {
        set_last_error(ERROR_INVALID_HANDLE);
        RET(0);
        return;
    }
    if (request->async) {
        enqueue(request, API_RECEIVE_RESPONSE, 0, 0, 0);
        RET(1);
        return;
    }
    uint32_t error;
    @autoreleasepool {
        error = perform_exchange(request);
    }
    if (error) {
        set_last_error(error);
        RET(0);
        return;
    }
    RET(1);
}
// WinHttpQueryDataAvailable(request, *bytes)
void I_winhttp_dll_WinHttpQueryDataAvailable(CPU *c) {
    HttpHandle *request = handle_of(A0, HANDLE_REQUEST);
    if (!request) {
        set_last_error(ERROR_INVALID_HANDLE);
        RET(0);
        return;
    }
    if (request->async) {
        enqueue(request, API_QUERY_DATA_AVAILABLE, 0, 0, A1);
        RET(1);
        return;
    }
    if (A1)
        wr32(A1, bytes_available(request));
    RET(1);
}
// WinHttpReadData(request, buffer, toRead, *read)
void I_winhttp_dll_WinHttpReadData(CPU *c) {
    HttpHandle *request = handle_of(A0, HANDLE_REQUEST);
    if (!request) {
        set_last_error(ERROR_INVALID_HANDLE);
        RET(0);
        return;
    }
    if (request->async) {
        enqueue(request, API_READ_DATA, (uint32_t)A2, A1, A3);
        RET(1);
        return;
    }
    uint32_t count = read_into(request, A1, (uint32_t)A2);
    if (A3)
        wr32(A3, count);
    RET(1);
}
// WinHttpQueryHeaders(request, infoLevel, name, buffer, *bufferLength (bytes), *index)
static NSString *header(HttpHandle *request, NSString *name) {
    for (NSString *key in request->response_headers)
        if ([key caseInsensitiveCompare:name] == NSOrderedSame)
            return [NSString stringWithFormat:@"%@", request->response_headers[key]];
    return nil;
}
void I_winhttp_dll_WinHttpQueryHeaders(CPU *c) {
    HttpHandle *request = handle_of(A0, HANDLE_REQUEST);
    if (!request || !request->response) {
        set_last_error(request ? ERROR_WINHTTP_INCORRECT_HANDLE_STATE : ERROR_INVALID_HANDLE);
        RET(0);
        return;
    }
    uint32_t level = (uint32_t)A1 & WINHTTP_QUERY_LEVEL_MASK;
    uint32_t number = ((uint32_t)A1 & WINHTTP_QUERY_FLAG_NUMBER) != 0;
    uint64_t buffer = A3;
    uint64_t length_pointer = AN(4);
    NSString *value = nil;
    switch (level) {
    case WINHTTP_QUERY_STATUS_CODE:
        value = [NSString stringWithFormat:@"%d", request->status];
        break;
    case WINHTTP_QUERY_STATUS_TEXT:
        value = [NSString stringWithUTF8String:request->status_text ? request->status_text : ""];
        break;
    case WINHTTP_QUERY_VERSION:
        value = @"HTTP/1.1";
        break;
    case WINHTTP_QUERY_RAW_HEADERS:
    case WINHTTP_QUERY_RAW_HEADERS_CRLF: {
        NSMutableString *raw = [NSMutableString
            stringWithFormat:@"HTTP/1.1 %d %s\r\n", request->status, request->status_text ? request->status_text : ""];
        for (NSString *key in request->response_headers)
            [raw appendFormat:@"%@: %@\r\n", key, request->response_headers[key]];
        [raw appendString:@"\r\n"];
        if (level == WINHTTP_QUERY_RAW_HEADERS)
            [raw replaceOccurrencesOfString:@"\r\n" withString:@"\n" options:0 range:NSMakeRange(0, raw.length)];
        value = raw;
        break;
    }
    case WINHTTP_QUERY_CONTENT_LENGTH:
        value = header(request, @"Content-Length");
        if (!value)
            value = [NSString stringWithFormat:@"%lu", (unsigned long)request->response.length];
        break;
    case WINHTTP_QUERY_CONTENT_TYPE:
        value = header(request, @"Content-Type");
        break;
    case WINHTTP_QUERY_LOCATION:
        value = header(request, @"Location");
        break;
    case WINHTTP_QUERY_CONTENT_ENCODING:
        value = header(request, @"Content-Encoding");
        break;
    case WINHTTP_QUERY_CUSTOM: {
        char *name = wide_to_utf8(A2, -1);
        value = header(request, [NSString stringWithUTF8String:name]);
        free(name);
        break;
    }
    default:
        rt_log("[winhttp] WinHttpQueryHeaders level %u not supported\n", level);
        break;
    }
    if (!value) {
        set_last_error(ERROR_WINHTTP_HEADER_NOT_FOUND);
        RET(0);
        return;
    }
    if (level == WINHTTP_QUERY_RAW_HEADERS)
        value = [value stringByReplacingOccurrencesOfString:@"\n" withString:@"\0"];
    if (number) {
        if (rd32(length_pointer) < 4 || !buffer) {
            wr32(length_pointer, 4);
            set_last_error(ERROR_INSUFFICIENT_BUFFER);
            RET(0);
            return;
        }
        wr32(buffer, (uint32_t)value.longLongValue);
        wr32(length_pointer, 4);
        RET(1);
        return;
    }
    uint16_t *wide = utf8_to_w16(value.UTF8String);
    size_t chars = w16len(wide);
    uint32_t needed = (uint32_t)(chars + 1) * 2;
    if (!buffer || rd32(length_pointer) < needed) {
        wr32(length_pointer, needed);
        free(wide);
        set_last_error(ERROR_INSUFFICIENT_BUFFER);
        RET(0);
        return;
    }
    memcpy(PTR(buffer), wide, needed);
    wr32(length_pointer, needed - 2);   // bytes, without the terminator
    free(wide);
    RET(1);
}
// WinHttpSetStatusCallback(handle, callback, notificationFlags, reserved) -> previous callback
void I_winhttp_dll_WinHttpSetStatusCallback(CPU *c) {
    HttpHandle *handle = PTR(A0);
    if (!handle) {
        RET((uint64_t)-1);
        return;
    }
    uint64_t previous_callback = handle->callback;
    handle->callback = A1;
    handle->notify_mask = (uint32_t)A2;
    RET(previous_callback);
}
// WinHttpSetTimeouts(handle, resolve, connect, send, receive)
void I_winhttp_dll_WinHttpSetTimeouts(CPU *c) {
    HttpHandle *handle = PTR(A0);
    if (handle) {
        int receive_ms = (int)AN(4);
        handle->timeout_ms = receive_ms > 0 ? receive_ms : 0;
    }
    RET(1);
}
// WinHttpSetOption(handle, option, buffer, length): WINHTTP_OPTION_CONTEXT_VALUE is honoured; others accepted
void I_winhttp_dll_WinHttpSetOption(CPU *c) {
    HttpHandle *handle = PTR(A0);
    if (handle && (uint32_t)A1 == WINHTTP_OPTION_CONTEXT_VALUE && A2)
        handle->context = rd64(A2);
    RET(1);
}
void I_winhttp_dll_WinHttpCloseHandle(CPU *c) {
    HttpHandle *handle = PTR(A0);
    if (!handle) {
        RET(0);
        return;
    }
    if (handle->async && handle->kind == HANDLE_REQUEST) {
        enqueue(handle, JOB_CLOSE, 0, 0, 0);   // after any pending work, with HANDLE_CLOSING
    } else {   // sessions/connections: release the contents but keep the struct (queued requests walk ->parent)
        free(handle->verb);
        free(handle->path);
        free(handle->status_text);
        handle->status_text = NULL;
        handle->path = NULL;
        handle->verb = NULL;
        handle->headers = nil;
        handle->body = nil;
        handle->response = nil;
        handle->response_headers = nil;
    }
    RET(1);
}
