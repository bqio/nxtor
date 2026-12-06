#pragma once

#include <stddef.h>
#include <sys/types.h>

enum { HTTP_URL_LIMIT = 4096 };

typedef struct {
    char origin[HTTP_URL_LIMIT];
    char path[HTTP_URL_LIMIT];
    char query[HTTP_URL_LIMIT]; /* Includes '?' when nonempty. */
} HttpUrl;

typedef struct HttpRequest HttpRequest;
int http_parse_url(const unsigned char *url, size_t len, HttpUrl *parts);
HttpRequest *http_get(const char *url, const char *range_header, long timeout_ms,
                      int cancel_on_interrupt);
long http_status(const HttpRequest *request);
const char *http_content_range(const HttpRequest *request);
ssize_t http_read(HttpRequest *request, void *out, size_t len);
void http_close(HttpRequest *request);
