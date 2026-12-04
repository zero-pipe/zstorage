/**
 * @file zcs_settings.c
 * @brief zcs_server 本地 INI 解析。只认业务需要的 section/键，未知键忽略。
 */
#include "zcs/config/zcs_settings.h"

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

static void apply_kv(zcs_settings *s, const char *section, const char *key, const char *val)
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
        else if (key_is(key, "server_id", "storage_server_id"))
            set_str(s->storage_server_id, sizeof(s->storage_server_id), val);
    } else if (strcmp(section, "db") == 0) {
        if (key_is(key, "path", "db_path"))
            set_str(s->db_path, sizeof(s->db_path), val);
        else if (key_is(key, "auto_resume", "autoResume"))
            s->auto_resume = parse_bool(val);
    } else if (strcmp(section, "zms") == 0) {
        if (key_is(key, "dir", "zms_dir"))
            set_str(s->zms_dir, sizeof(s->zms_dir), val);
        else if (strcmp(key, "file") == 0 || strcmp(key, "name") == 0 ||
                 strcmp(key, "zms_file") == 0)
            set_str(s->zms_file, sizeof(s->zms_file), val);
    } else if (strcmp(section, "callback") == 0 || strcmp(section, "hook") == 0) {
        /* [callback] 为现用名；[hook] 保留兼容，避免旧配置失效。 */
        if (strcmp(key, "enable") == 0)
            s->hook_enable = parse_bool(val);
        else if (key_is(key, "keepalive_interval_sec", "keepaliveIntervalSec"))
            s->keepalive_interval_sec = atoi(val);
        else if (strcmp(key, "base_url") == 0 || strcmp(key, "baseUrl") == 0 ||
                 strcmp(key, "callback_base") == 0)
            set_str(s->callback_base, sizeof(s->callback_base), val);
        else if (strcmp(key, "on_storage_started") == 0)
            set_str(s->on_storage_started, sizeof(s->on_storage_started), val);
        else if (strcmp(key, "on_storage_keepalive") == 0)
            set_str(s->on_storage_keepalive, sizeof(s->on_storage_keepalive), val);
        else if (strcmp(key, "on_record_object") == 0 ||
                 strcmp(key, "on_record_ps") == 0) /* 兼容旧键，统一新名字 */
            set_str(s->on_record_object, sizeof(s->on_record_object), val);
    }
}

/*
 * 把事件的相对路径拼到 base_url 上：
 *   - in 为空 → 输出空（该事件不通知）；
 *   - in 已含 "://"（绝对 URL）或 base 为空 → 原样保留（向后兼容旧写法）；
 *   - 否则 base（去尾 '/') + '/' + in（去首 '/'）拼成一个完整 URL。
 * 这样改 IP/端口只改 [callback] base_url 一处，事件路径保持稳定。
 */
static void join_url(const char *base, const char *in, char *out, size_t cap)
{
    size_t bl;
    const char *rel;

    if (!out || cap == 0)
        return;
    if (!in || !in[0] || !base || !base[0] || strstr(in, "://")) {
        set_str(out, cap, in);
        return;
    }
    bl = strlen(base);
    while (bl > 0 && base[bl - 1] == '/')
        --bl;
    rel = in;
    while (*rel == '/')
        ++rel;
    snprintf(out, cap, "%.*s/%s", (int)bl, base, rel);
}

static void resolve_callback_urls(zcs_settings *s)
{
    char tmp[ZCS_SETTINGS_PATH_MAX];

    join_url(s->callback_base, s->on_storage_started, tmp, sizeof(tmp));
    set_str(s->on_storage_started, sizeof(s->on_storage_started), tmp);
    join_url(s->callback_base, s->on_storage_keepalive, tmp, sizeof(tmp));
    set_str(s->on_storage_keepalive, sizeof(s->on_storage_keepalive), tmp);
    join_url(s->callback_base, s->on_record_object, tmp, sizeof(tmp));
    set_str(s->on_record_object, sizeof(s->on_record_object), tmp);
}

void zcs_settings_default(zcs_settings *s)
{
    if (!s)
        return;
    memset(s, 0, sizeof(*s));
    s->enable = 0;
    set_str(s->dir, sizeof(s->dir), "./www/zcs_server");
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
    set_str(s->storage_server_id, sizeof(s->storage_server_id), "zcs_server");
    /* zms 配置文件默认：与 config.ini 同目录的 zms_config.ini。 */
    s->zms_dir[0] = '\0';
    set_str(s->zms_file, sizeof(s->zms_file), "zms_config.ini");
    /* extern_ip / 端口 / api_secret 由 zms 配置填充，此处留空。 */
}

int zcs_settings_load_ini(zcs_settings *s, const char *path)
{
    FILE *fp;
    char line[1024];
    char section[64] = "";

    if (!s)
        return -1;
    zcs_settings_default(s);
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
    resolve_callback_urls(s);
    return 0;
}

int zcs_settings_resolve_zms_path(const zcs_settings *s, const char *config_path, char *out,
                                 size_t cap)
{
    char dir[ZCS_SETTINGS_PATH_MAX];
    const char *file;
    size_t dl;

    if (!s || !out || cap == 0)
        return -1;
    file = s->zms_file[0] ? s->zms_file : "zms_config.ini";
    /* 绝对路径直接使用（Unix /... 或 Windows C:\... / C:/...）。 */
    if (file[0] == '/' || file[0] == '\\' || (file[0] && file[1] == ':')) {
        snprintf(out, cap, "%s", file);
        return out[0] ? 0 : -1;
    }
    if (s->zms_dir[0]) {
        snprintf(dir, sizeof(dir), "%s", s->zms_dir);
    } else if (config_path && config_path[0]) {
        /* 默认取 config.ini 所在目录。 */
        const char *fwd = strrchr(config_path, '/');
        const char *bwd = strrchr(config_path, '\\');
        const char *sep = (fwd > bwd) ? fwd : bwd;

        if (sep) {
            size_t n = (size_t)(sep - config_path);

            if (n >= sizeof(dir))
                n = sizeof(dir) - 1;
            memcpy(dir, config_path, n);
            dir[n] = '\0';
        } else {
            dir[0] = '.';
            dir[1] = '\0';
        }
    } else {
        dir[0] = '.';
        dir[1] = '\0';
    }
    dl = strlen(dir);
    if (dl > 0 && (dir[dl - 1] == '/' || dir[dl - 1] == '\\'))
        snprintf(out, cap, "%s%s", dir, file);
    else
        snprintf(out, cap, "%s/%s", dir, file);
    return out[0] ? 0 : -1;
}

void zcs_settings_apply_zms(zcs_settings *s, const zms_config *zms)
{
    if (!s || !zms)
        return;
    set_str(s->extern_ip, sizeof(s->extern_ip), zms->general.extern_ip);
    s->http_port = zms->http.port;
    s->rtsp_port = zms->rtsp.port;
    set_str(s->api_secret, sizeof(s->api_secret), zms->http.api_secret);
}
