// HTTP(S) requests, made synchronously: the call returns when the whole response has arrived, or the request failed.
// For the runtimes' web APIs (win32's WinINet). Each OS's version is host/<os>/http.m.
//
// macOS only so far (host/macos/http.m, which a target adds to HOST_EXTRA); the SDL and iOS hosts don't have it yet.
#pragma once
#include <stddef.h>
#include <stdint.h>

typedef struct {
    const char *method;    // "GET", "POST"...
    const char *url;       // http:// or https://, UTF-8
    const char *headers;   // extra headers as "Name: value" lines separated by CR LF; NULL for none
    const void *body;      // what is sent after the headers; NULL for nothing
    size_t body_size;
    double timeout;   // seconds without data before the request fails
} HostHttpRequest;

typedef struct {
    int status;      // the HTTP status code
    uint8_t *body;   // the whole body, malloc'd (the caller frees it); never NULL after HOST_HTTP_OK
    size_t body_size;
} HostHttpResponse;

typedef enum {
    HOST_HTTP_OK,            // a response came, whatever its status
    HOST_HTTP_INVALID_URL,   // the URL couldn't be parsed
    HOST_HTTP_FAILED,        // no response: no connection, a timeout, a TLS failure...
} HostHttpResult;

// Sends the request and waits for the response. *response is filled only for HOST_HTTP_OK.
HostHttpResult host_http_request(const HostHttpRequest *request, HostHttpResponse *response);
