/**
 * @file zcs_hls_route.c
 * @brief fMP4 录像的 HLS 文件服务：/zcs_server/hls/<object>/<file>。
 *
 * 只服务 DB 中 format=fmp4 的对象目录内的 index.m3u8 / init.mp4 / NNNNN.m4s，
 * 文件名白名单校验，避免目录穿越。清单内分片是相对 URI，客户端按当前 URL
 * 解析后会再次回到本路由。
 */
#include "zcs/storage/zcs_db.h"
#include "zms/protocol/http/route.h"
#include "zms/protocol/http/session_api.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define ZCS_HLS_PREFIX "/zcs_server/hls/"
#define ZCS_HLS_FILE_MAX (16u * 1024u * 1024u)

static int hls_route_match(const zms_http_request *req)
{
    return req && strncmp(req->path, ZCS_HLS_PREFIX, sizeof(ZCS_HLS_PREFIX) - 1) == 0;
}

static int valid_file_name(const char *name)
{
    size_t n;
    size_t i;

    if (!name || !name[0]) {
        return 0;
    }
    if (strcmp(name, "index.m3u8") == 0 || strcmp(name, "init.mp4") == 0) {
        return 1;
    }
    n = strlen(name);
    if (n < 5 || strcmp(name + n - 4, ".m4s") != 0) {
        return 0;
    }
    for (i = 0; i + 4 < n; ++i) {
        if (name[i] < '0' || name[i] > '9') {
            return 0;
        }
    }
    return 1;
}

static const char *content_type(const char *name)
{
    size_t n = strlen(name);

    if (n >= 5 && strcmp(name + n - 5, ".m3u8") == 0) {
        return "application/vnd.apple.mpegurl";
    }
    return "video/mp4";
}

static void hls_route_handle(zms_http_session *hs, const zms_http_request *req)
{
    const char *rest;
    const char *slash;
    char idbuf[32];
    char path[1200];
    zcs_db_object obj;
    struct stat st;
    FILE *fp;
    uint8_t *buf;
    size_t idlen;
    size_t n;

    rest = req->path + (sizeof(ZCS_HLS_PREFIX) - 1);
    slash = strchr(rest, '/');
    if (!slash || slash == rest) {
        zms_http_response_send_error(hs, 404, "Not Found");
        return;
    }
    idlen = (size_t)(slash - rest);
    if (idlen >= sizeof(idbuf)) {
        zms_http_response_send_error(hs, 404, "Not Found");
        return;
    }
    memcpy(idbuf, rest, idlen);
    idbuf[idlen] = '\0';
    if (!valid_file_name(slash + 1) || strchr(slash + 1, '/') != NULL) {
        zms_http_response_send_error(hs, 404, "Not Found");
        return;
    }
    if (zcs_db_object_find_by_id(strtoll(idbuf, NULL, 10), &obj) != 1 ||
        obj.format != ZCS_FMT_FMP4 || obj.state != ZCS_OBJ_SEALED) {
        zms_http_response_send_error(hs, 404, "Not Found");
        return;
    }
    n = (size_t)snprintf(path, sizeof(path), "%s/%s", obj.locator, slash + 1);
    if (n == 0 || n >= sizeof(path) || stat(path, &st) != 0 || st.st_size <= 0 ||
        (uint64_t)st.st_size > ZCS_HLS_FILE_MAX) {
        zms_http_response_send_error(hs, 404, "Not Found");
        return;
    }
    buf = (uint8_t *)malloc((size_t)st.st_size);
    if (!buf) {
        zms_http_response_send_error(hs, 500, "Internal Server Error");
        return;
    }
    fp = fopen(path, "rb");
    if (!fp || fread(buf, 1, (size_t)st.st_size, fp) != (size_t)st.st_size) {
        if (fp) {
            fclose(fp);
        }
        free(buf);
        zms_http_response_send_error(hs, 404, "Not Found");
        return;
    }
    fclose(fp);
    zms_http_response_send_bytes(hs, 200, content_type(slash + 1), buf, (size_t)st.st_size);
    free(buf);
}

static const zms_http_route_ops k_zcs_hls_route = {
    .name = "zcs_server_hls",
    .match = hls_route_match,
    .handle = hls_route_handle,
};

void zcs_hls_route_install(void)
{
    zms_http_route_register(&k_zcs_hls_route);
}
