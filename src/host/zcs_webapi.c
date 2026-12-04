/**
 * @file zcs_webapi.c
 * @brief zcs_server 本地 WebAPI 查询解析与 JSON 响应助手。
 */
#include "host/zcs_webapi.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

/** query value 做 %XX / '+' 解码；非法转义按原字符保留。 */
static void copy_decoded(char *dst, size_t cap, const char *val, size_t vlen)
{
    size_t i, n = 0;

    if (cap == 0)
        return;
    for (i = 0; i < vlen && n + 1 < cap; ++i) {
        if (val[i] == '%' && i + 2 < vlen) {
            int hi = hex_nibble(val[i + 1]);
            int lo = hex_nibble(val[i + 2]);

            if (hi >= 0 && lo >= 0) {
                dst[n++] = (char)((hi << 4) | lo);
                i += 2;
                continue;
            }
        }
        dst[n++] = val[i] == '+' ? ' ' : val[i];
    }
    dst[n] = '\0';
}

void zcs_query_parse(const char *raw, zcs_query *q)
{
    const char *p;

    if (!q)
        return;
    memset(q, 0, sizeof(*q));
    if (!raw)
        return;
    for (p = raw; p && *p; p = strchr(p, '&') ? strchr(p, '&') + 1 : NULL) {
        const char *eq = strchr(p, '=');
        const char *key;
        const char *val;
        const char *amp;
        size_t klen, vlen;
        char *dst = NULL;
        size_t cap = 0;

        if (!eq)
            continue;
        key = p;
        klen = (size_t)(eq - p);
        val = eq + 1;
        amp = strchr(val, '&');
        vlen = amp ? (size_t)(amp - val) : strlen(val);
#define BIND(k, field)                                                                             \
    if (klen == sizeof(k) - 1 && memcmp(key, k, klen) == 0) {                                      \
        dst = q->field;                                                                            \
        cap = sizeof(q->field);                                                                    \
    }
        BIND("channel", channel)
        else BIND("url", url) else BIND("start", start) else BIND("end", end) else BIND("slot", slot)
        else BIND("slots", slots) else BIND("app", app) else BIND("stream", stream)
        else BIND("vhost", vhost) else BIND("format", format) else BIND("object", object) else BIND("objects", objects)
#undef BIND
        if (dst && cap > 0) {
            copy_decoded(dst, cap, val, vlen);
        }
    }
}

size_t zcs_respond_json(int code, const char *msg, const char *extra, char *body, size_t body_cap)
{
    if (extra && extra[0]) {
        return (size_t)snprintf(body, body_cap, "{\"code\":%d,\"msg\":\"%s\",%s}", code, msg, extra);
    }
    return (size_t)snprintf(body, body_cap, "{\"code\":%d,\"msg\":\"%s\"}", code, msg);
}

int zcs_json_append(char *body, size_t body_cap, size_t *off, const char *fmt, ...)
{
    va_list ap;
    int n;

    if (!body || !off || *off >= body_cap)
        return -1;
    va_start(ap, fmt);
    n = vsnprintf(body + *off, body_cap - *off, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= body_cap - *off) {
        return -1;
    }
    *off += (size_t)n;
    return 0;
}
