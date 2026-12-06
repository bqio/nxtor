#include "http.h"
#include "platform/interrupt.h"

#include <curl/curl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

struct HttpRequest {
    CURL *easy;
    CURLM *multi;
    struct curl_slist *headers;
    unsigned char data[CURL_MAX_WRITE_SIZE];
    size_t position, length;
    char range[96];
    long status;
    int added, paused, complete, cancel_on_interrupt;
    CURLcode result;
};

int http_parse_url(const unsigned char *url, size_t len, HttpUrl *parts)
{
    if (len == 0 || len >= HTTP_URL_LIMIT) {
        return 0;
    }
    char input[HTTP_URL_LIMIT];
    for (size_t i = 0; i < len; ++i) {
        if (url[i] <= 32 || url[i] >= 127 || url[i] == '#' || url[i] == '\\') {
            return 0;
        }
        input[i] = (char)url[i];
    }
    input[len] = '\0';
    CURLU *parsed = curl_url();
    char *scheme = NULL, *host = NULL, *port = NULL, *path = NULL, *query = NULL;
    int valid = parsed != NULL
                && curl_url_set(parsed, CURLUPART_URL, input, CURLU_DISALLOW_USER | CURLU_PATH_AS_IS) == CURLUE_OK
                && curl_url_get(parsed, CURLUPART_SCHEME, &scheme, 0) == CURLUE_OK
                && (strcmp(scheme, "http") == 0 || strcmp(scheme, "https") == 0)
                && curl_url_get(parsed, CURLUPART_HOST, &host, 0) == CURLUE_OK
                && curl_url_get(parsed, CURLUPART_PORT, &port, CURLU_DEFAULT_PORT) == CURLUE_OK
                && curl_url_get(parsed, CURLUPART_PATH, &path, 0) == CURLUE_OK;
    if (valid) {
        curl_url_get(parsed, CURLUPART_QUERY, &query, 0);
        int origin_len = snprintf(parts->origin, sizeof parts->origin, "%s://%s:%s", scheme, host, port);
        int path_len = snprintf(parts->path, sizeof parts->path, "%s", *path ? path : "/");
        int query_len = snprintf(parts->query, sizeof parts->query, "%s%s", query ? "?" : "", query ? query : "");
        valid = origin_len > 0 && (size_t)origin_len < sizeof parts->origin
                && path_len > 0 && (size_t)path_len < sizeof parts->path
                && query_len >= 0 && (size_t)query_len < sizeof parts->query;
    }
    curl_free(scheme);
    curl_free(host);
    curl_free(port);
    curl_free(path);
    curl_free(query);
    if (parsed != NULL) curl_url_cleanup(parsed);
    return valid;
}

static size_t receive_body(char *data, size_t size, size_t count, void *context)
{
    HttpRequest *request = context;
    size_t bytes = size * count;
    if (request->position < request->length) {
        request->paused = 1;
        return CURL_WRITEFUNC_PAUSE;
    }
    if (bytes > sizeof request->data) {
        return 0;
    }
    memcpy(request->data, data, bytes);
    request->position = 0;
    request->length = bytes;
    return bytes;
}

static size_t receive_header(char *data, size_t size, size_t count, void *context)
{
    HttpRequest *request = context;
    size_t bytes = size * count;
    const char name[] = "Content-Range:";
    if (bytes >= 5 && memcmp(data, "HTTP/", 5) == 0) {
        request->range[0] = '\0';
    } else if (bytes > sizeof name - 1 && strncasecmp(data, name, sizeof name - 1) == 0) {
        const char *value = data + sizeof name - 1;
        size_t len = bytes - (sizeof name - 1);
        while (len && (*value == ' ' || *value == '\t')) {
            ++value;
            --len;
        }
        while (len && (value[len - 1] == '\r' || value[len - 1] == '\n')) {
            --len;
        }
        if (len < sizeof request->range) {
            memcpy(request->range, value, len);
            request->range[len] = '\0';
        }
    }
    return bytes;
}

static int check_interrupt(void *context, curl_off_t a, curl_off_t b, curl_off_t c, curl_off_t d)
{
    (void)a; (void)b; (void)c; (void)d;
    HttpRequest *request = context;
    return request->cancel_on_interrupt && interrupted();
}

static int pump(HttpRequest *request)
{
    if (request->position == request->length && request->paused) {
        request->paused = 0;
        if (curl_easy_pause(request->easy, CURLPAUSE_CONT) != CURLE_OK) {
            return 0;
        }
    }
    while (!request->complete && request->position == request->length) {
        int running, pending;
        if (check_interrupt(request, 0, 0, 0, 0)
            || curl_multi_perform(request->multi, &running) != CURLM_OK) {
            return 0;
        }
        for (CURLMsg *msg; (msg = curl_multi_info_read(request->multi, &pending)) != NULL;) {
            if (msg->msg == CURLMSG_DONE) {
                request->result = msg->data.result;
                request->complete = 1;
            }
        }
        if (!request->complete && request->position == request->length
            && curl_multi_poll(request->multi, NULL, 0, 200, NULL) != CURLM_OK) {
            return 0;
        }
    }
    return request->position < request->length || request->result == CURLE_OK;
}

HttpRequest *http_get(const char *url, const char *range_header, long timeout_ms,
                      int cancel_on_interrupt)
{
    HttpRequest *request = calloc(1, sizeof *request);
    if (request == NULL) {
        return NULL;
    }
    request->easy = curl_easy_init();
    request->multi = curl_multi_init();
    if (request->easy == NULL || request->multi == NULL) {
        http_close(request);
        return NULL;
    }
    CURL *easy = request->easy;
    request->cancel_on_interrupt = cancel_on_interrupt;
    curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, receive_body);
    curl_easy_setopt(easy, CURLOPT_WRITEDATA, request);
    curl_easy_setopt(easy, CURLOPT_HEADERFUNCTION, receive_header);
    curl_easy_setopt(easy, CURLOPT_HEADERDATA, request);
    curl_easy_setopt(easy, CURLOPT_XFERINFOFUNCTION, check_interrupt);
    curl_easy_setopt(easy, CURLOPT_XFERINFODATA, request);
    curl_easy_setopt(easy, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(easy, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(easy, CURLOPT_USERAGENT, "bt-switch/0.1");
    curl_easy_setopt(easy, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(easy, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(easy, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(easy, CURLOPT_MAXREDIRS, 5L);
    curl_easy_setopt(easy, CURLOPT_PROTOCOLS, (long)(CURLPROTO_HTTPS | CURLPROTO_HTTP));
    curl_easy_setopt(easy, CURLOPT_REDIR_PROTOCOLS, (long)(CURLPROTO_HTTPS | CURLPROTO_HTTP));
    curl_easy_setopt(easy, CURLOPT_PATH_AS_IS, 1L);
    curl_easy_setopt(easy, CURLOPT_CONNECTTIMEOUT_MS, timeout_ms);
    curl_easy_setopt(easy, CURLOPT_LOW_SPEED_LIMIT, 1L);
    curl_easy_setopt(easy, CURLOPT_LOW_SPEED_TIME, (timeout_ms + 999) / 1000);
    if (curl_easy_setopt(easy, CURLOPT_URL, url) != CURLE_OK) {
        http_close(request);
        return NULL;
    }
    if (range_header != NULL) {
        request->headers = curl_slist_append(NULL, range_header);
        if (request->headers == NULL
            || curl_easy_setopt(easy, CURLOPT_HTTPHEADER, request->headers) != CURLE_OK) {
            http_close(request);
            return NULL;
        }
    }
    request->added = curl_multi_add_handle(request->multi, easy) == CURLM_OK;
    if (!request->added || !pump(request)
        || curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &request->status) != CURLE_OK) {
        http_close(request);
        return NULL;
    }
    return request;
}

long http_status(const HttpRequest *request) { return request->status; }
const char *http_content_range(const HttpRequest *request) { return request->range; }

ssize_t http_read(HttpRequest *request, void *out, size_t len)
{
    if (len == 0) {
        return 0;
    }
    if (!pump(request)) {
        return -1;
    }
    size_t remaining = request->length - request->position;
    size_t copied = remaining < len ? remaining : len;
    memcpy(out, request->data + request->position, copied);
    request->position += copied;
    return (ssize_t)copied;
}

void http_close(HttpRequest *request)
{
    if (request == NULL) {
        return;
    }
    if (request->added) {
        curl_multi_remove_handle(request->multi, request->easy);
    }
    if (request->easy != NULL) {
        curl_easy_cleanup(request->easy);
    }
    if (request->multi != NULL) {
        curl_multi_cleanup(request->multi);
    }
    curl_slist_free_all(request->headers);
    free(request);
}
