/**
 * @file zs_settings.c
 * @brief zstorage 本地 INI 解析。只认业务需要的 section/键，未知键忽略。
 */
#include "zcs/config/zs_settings.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void trim(char *s)
{
    char *p;
    size_t n;

    if (!s)
        return;
    p = s;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
        ++p;
    if (p != s)
        memmove(s, p, strlen(p) + 1);
    n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n')) {
        s[--n] = '\0';
    }
}

static int parse_bool(const char *v)
{
    if (!v || !v[0])
        return 0;
    if (v[0] == '0' || v[0] == 'f' || v[0] == 'F' || v[0] == 'n' || v[0] == 'N')
        return 0;
    return 1;
}

static int parse_format(const char *v)
{
    if (!v)
        return 1;
    if (strcmp(v, "mp4") == 0 || strcmp(v, "2") == 0)
        return 2;
    if (strcmp(v, "fmp4") == 0 || strcmp(v, "3") == 0)
        return 3;
    return 1; /* ps 默认 */
}

static int key_is(const char *key, const char *a, const char *b)
{
    return strcmp(key, a) == 0 || (b && strcmp(key, b) == 0);
}

static void set_str(char *dst, size_t cap, const char *v)
{
    if (!dst || cap == 0)
        return;
    snprintf(dst, cap, "%s", v ? v : "");
}

static void apply_kv(zs_settings *s, const char *section, const char *key, const char *val)
{
    if (strcmp(section, "storage") == 0) {
        if (key_is(key, "enable", "storageEnable"))
            s->enable = parse_bool(val);
        else if (key_is(key, "dir", "storageDir"))
            set_str(s->dir, sizeof(s->dir), val);
        else if (key_is(key, "capacity_gb", "capacityGb"))
            s->capacity_gb = (uint64_t)strtoull(val, NULL, 10);
        else if (key_is(key, "retention_days", "retentionDays"))
            s->retention_days = atoi(val);
        else if (key_is(key, "slot_size_mb", "slotSizeMb"))
            s->slot_size_mb = atoi(val);
        else if (key_is(key, "index_kb", "indexKb"))
            s->index_kb = atoi(val);
        else if (key_is(key, "free_watermark_pct", "freeWatermarkPct"))
            s->free_watermark_pct = atoi(val);
        else if (key_is(key, "flush_kb", "flushKb"))
            s->flush_kb = atoi(val);
        else if (key_is(key, "flush_ms", "flushMs"))
            s->flush_ms = atoi(val);
        else if (key_is(key, "slot_max_second", "slotMaxSecond"))
            s->slot_max_second = atoi(val);
        else if (key_is(key, "seal_margin_mb", "sealMarginMb"))
            s->seal_margin_mb = atoi(val);
        else if (key_is(key, "gap_seal_ms", "gapSealMs"))
            s->gap_seal_ms = atoi(val);
        else if (key_is(key, "pull_host", "pullHost"))
            set_str(s->pull_host, sizeof(s->pull_host), val);
        else if (key_is(key, "pull_port", "pullPort"))
            s->pull_port = atoi(val);
        else if (key_is(key, "default_format", "defaultFormat"))
            s->default_format = parse_format(val);
    } else if (strcmp(section, "db") == 0) {
        if (key_is(key, "path", "db_path"))
            set_str(s->db_path, sizeof(s->db_path), val);
        else if (key_is(key, "auto_resume", "autoResume"))
            s->auto_resume = parse_bool(val);
    } else if (strcmp(section, "hook") == 0) {
        if (strcmp(key, "enable") == 0)
            s->hook_enable = parse_bool(val);
        else if (key_is(key, "keepalive_interval_sec", "keepaliveIntervalSec"))
            s->keepalive_interval_sec = atoi(val);
        else if (key_is(key, "media_server_id", "mediaServerId"))
            set_str(s->media_server_id, sizeof(s->media_server_id), val);
        else if (strcmp(key, "on_storage_started") == 0)
            set_str(s->on_storage_started, sizeof(s->on_storage_started), val);
        else if (strcmp(key, "on_storage_keepalive") == 0)
            set_str(s->on_storage_keepalive, sizeof(s->on_storage_keepalive), val);
        else if (strcmp(key, "on_record_object") == 0 ||
                 strcmp(key, "on_record_ps") == 0) /* 兼容旧键，统一新名字 */
            set_str(s->on_record_object, sizeof(s->on_record_object), val);
    } else if (strcmp(section, "general") == 0) {
        if (key_is(key, "extern_ip", "externIP"))
            set_str(s->extern_ip, sizeof(s->extern_ip), val);
        /* media_server_id 与 libzms 一致：习惯放 [general]，也兼容 [hook]。 */
        else if (key_is(key, "media_server_id", "mediaServerId"))
            set_str(s->media_server_id, sizeof(s->media_server_id), val);
    } else if (strcmp(section, "http") == 0) {
        if (strcmp(key, "port") == 0)
            s->http_port = (unsigned)strtoul(val, NULL, 10);
        else if (strcmp(key, "secret") == 0) /* 兼容旧位置 */
            set_str(s->api_secret, sizeof(s->api_secret), val);
    } else if (strcmp(section, "api") == 0) {
        /* 与 libzms 一致：WebAPI 密钥真正的段是 [api] secret。 */
        if (strcmp(key, "secret") == 0)
            set_str(s->api_secret, sizeof(s->api_secret), val);
    } else if (strcmp(section, "rtsp") == 0) {
        if (strcmp(key, "port") == 0)
            s->rtsp_port = (unsigned)strtoul(val, NULL, 10);
    }
}

void zs_settings_default(zs_settings *s)
{
    if (!s)
        return;
    memset(s, 0, sizeof(*s));
    s->enable = 0;
    set_str(s->dir, sizeof(s->dir), "./www/zstorage");
    s->capacity_gb = 2048;
    s->retention_days = 7;
    s->slot_size_mb = 256;
    s->index_kb = 1024;
    s->free_watermark_pct = 5;
    s->flush_kb = 512;
    s->flush_ms = 1000;
    s->slot_max_second = 900;
    s->seal_margin_mb = 4;
    s->gap_seal_ms = 5000;
    set_str(s->pull_host, sizeof(s->pull_host), "127.0.0.1");
    s->pull_port = 554;
    s->default_format = 1;
    s->auto_resume = 1;
    s->keepalive_interval_sec = 30;
    /* 存储节点标识：留空会导致平台无法 upsert（IngestStorageNode 拒空 id）。 */
    set_str(s->media_server_id, sizeof(s->media_server_id), "zstorage");
    set_str(s->extern_ip, sizeof(s->extern_ip), "127.0.0.1");
}

int zs_settings_load_ini(zs_settings *s, const char *path)
{
    FILE *fp;
    char line[1024];
    char section[64] = "";

    if (!s)
        return -1;
    zs_settings_default(s);
    if (!path || !path[0])
        return -1;
    fp = fopen(path, "rb");
    if (!fp)
        return -1;
    while (fgets(line, sizeof(line), fp)) {
        char *eq;
        char *p = line;

        trim(p);
        if (!p[0] || p[0] == ';' || p[0] == '#')
            continue;
        if (p[0] == '[') {
            char *end = strchr(p, ']');
            if (!end)
                continue;
            *end = '\0';
            set_str(section, sizeof(section), p + 1);
            trim(section);
            continue;
        }
        eq = strchr(p, '=');
        if (!eq)
            continue;
        *eq = '\0';
        trim(p);
        trim(eq + 1);
        apply_kv(s, section, p, eq + 1);
    }
    fclose(fp);
    return 0;
}
