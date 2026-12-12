// host/http.h on macOS: NSURLSession's shared session, waited on with a semaphore.
#import <Foundation/Foundation.h>
#include <stdlib.h>
#include <string.h>
#include "host/http.h"

// "Name: value" lines separated by CR LF, onto the request (a line without a colon is skipped)
static void add_headers(NSMutableURLRequest *url_request, const char *headers) {
    char *copy = strdup(headers);
    char *rest = copy;
    for (char *line = strsep(&rest, "\r\n"); line; line = strsep(&rest, "\r\n")) {
        char *colon = strchr(line, ':');
        if (!colon)
            continue;
        *colon = 0;
        char *value = colon + 1;
        while (*value == ' ')
            value++;
        NSString *name = [NSString stringWithUTF8String:line];
        NSString *text = [NSString stringWithUTF8String:value];
        if (name && text)
            [url_request setValue:text forHTTPHeaderField:name];
    }
    free(copy);
}

HostHttpResult host_http_request(const HostHttpRequest *request, HostHttpResponse *response) {
    NSString *url_text = [NSString stringWithUTF8String:request->url];
    NSURL *url = url_text ? [NSURL URLWithString:url_text] : nil;
    if (!url)
        return HOST_HTTP_INVALID_URL;
    NSMutableURLRequest *url_request = [NSMutableURLRequest requestWithURL:url];
    url_request.HTTPMethod = [NSString stringWithUTF8String:request->method];
    url_request.timeoutInterval = request->timeout;
    if (request->headers)
        add_headers(url_request, request->headers);
    if (request->body && request->body_size)
        url_request.HTTPBody = [NSData dataWithBytes:request->body length:request->body_size];

    __block NSData *received = nil;
    __block NSInteger status = 0;
    __block NSError *error = nil;
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    NSURLSessionDataTask *task = [NSURLSession.sharedSession
        dataTaskWithRequest:url_request
          completionHandler:^(NSData *data, NSURLResponse *url_response, NSError *task_error) {
            received = data;
            error = task_error;
            if ([url_response isKindOfClass:NSHTTPURLResponse.class])
                status = ((NSHTTPURLResponse *)url_response).statusCode;
            dispatch_semaphore_signal(done);
          }];
    [task resume];
    dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
    if (error)
        return HOST_HTTP_FAILED;

    response->status = (int)status;
    response->body_size = received.length;
    response->body = malloc(response->body_size ? response->body_size : 1);
    if (response->body_size)
        memcpy(response->body, received.bytes, response->body_size);
    return HOST_HTTP_OK;
}
