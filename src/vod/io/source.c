/**
 * @file source.c
 * @brief VOD 源配置、URL/格式判定与打开。
 */
#include "zcs/vod/io/source.h"
#include "zcs/vod/io/format.h"
#include "zcs/vod/io/reader.h"
#include "zcs/media/container/flv/flv_index.h"
#include "zcs/core/event.h"
#include "zn/util/log.h"
#include "zn/platform.h"
#include <stdio.h>
#include <string.h>

#ifdef _WIN32
#include <direct.h>
#include <io.h>
#define ZCS_VOD_ACCESS _access
#else
#include <dirent.h>
#include <unistd.h>
#define ZCS_VOD_ACCESS access
#endif

#define ZCS_VOD_DIR_PATH_MAX (ZCS_CFG_PATH_MAX + ZCS_APP_MAX + ZCS_STREAM_MAX + 4)
#define ZCS_VOD_M3U8_REL_MAX (ZCS_STREAM_MAX * 2 + 4)
/* 同一 (vhost,app,stream) 已有人在打开时，本次请求最多等这么久。
 * 打开失败是毫秒级，成功也就一次文件头解析；等不到就如实报失败，由客户端重试。 */
#define ZCS_VOD_OPEN_WAIT_MS 2000

static zcs_vod_config g_vod_cfg;
static zcs_vod_slot_path_fn g_slot_resolver;

void zcs_vod_set_slot_resolver(zcs_vod_slot_path_fn fn)
{
    g_slot_resolver = fn;
}

void zcs_vod_config_default(zcs_vod_config *cfg)
{
    if (!cfg) {
        return;
    }
    memset(cfg, 0, sizeof(*cfg));
    strncpy(cfg->record_app, "vod", sizeof(cfg->record_app) - 1);
    strncpy(cfg->playback_app, "playback", sizeof(cfg->playback_app) - 1);
    strncpy(cfg->record_root, "./www", sizeof(cfg->record_root) - 1);
    cfg->file_repeat = 0;
}

void zcs_vod_config_apply(zcs_config *cfg)
{
    if (!cfg) {
        return;
    }
    zcs_vod_config_default(&g_vod_cfg);
    if (cfg->record.app[0]) {
        strncpy(g_vod_cfg.record_app, cfg->record.app, sizeof(g_vod_cfg.record_app) - 1);
    }
    if (cfg->record.playback_app[0]) {
        strncpy(g_vod_cfg.playback_app, cfg->record.playback_app,
                sizeof(g_vod_cfg.playback_app) - 1);
    }
    /*
     * 点播扫盘根目录保持 ./www（兼容 ./www/vod/*.mp4）。
     * [record] root=./www/record 仅给直播录像器使用，勿覆盖 VOD root。
     */
    if (cfg->record.root[0]) {
        const char *r = cfg->record.root;
        if (!strstr(r, "/record") && !strstr(r, "\\record")) {
            strncpy(g_vod_cfg.record_root, r, sizeof(g_vod_cfg.record_root) - 1);
        }
    }
    g_vod_cfg.file_repeat = cfg->record.file_repeat;
}

const zcs_vod_config *zcs_vod_config_get(void)
{
    return &g_vod_cfg;
}

static int file_exists(const char *path)
{
#ifdef _WIN32
    return _access(path, 0) == 0;
#else
    return access(path, F_OK) == 0;
#endif
}

static void vod_strip_media_suffix(char *stream)
{
    char *dot;

    if (!stream) {
        return;
    }
    if (!zcs_vod_format_stream_has_supported_ext(stream)) {
        return;
    }
    dot = strrchr(stream, '.');
    if (dot && dot != stream) {
        *dot = '\0';
    }
}

/* ffplay 点播类型前缀：flv:sample、mp3:sample、mp4:sample.m4v */
static void vod_strip_rtmp_type_prefix(char *stream)
{
    static const char *types[] = {"mp4", "flv", "mp3", "m4v", "m4a", NULL};
    char *colon;
    const char **t;
    size_t prefix_len;

    if (!stream || !stream[0]) {
        return;
    }
    colon = strchr(stream, ':');
    if (!colon || colon == stream) {
        return;
    }
    prefix_len = (size_t)(colon - stream);
    for (t = types; *t; t++) {
        if (prefix_len == strlen(*t) && strncmp(stream, *t, prefix_len) == 0) {
            memmove(stream, colon + 1, strlen(colon + 1) + 1);
            return;
        }
    }
}

int zcs_vod_stream_is_vod_flv_wrap_suffix(const char *stream)
{
    return zcs_vod_format_stream_is_flv_wrap_suffix(stream);
}

int zcs_vod_stream_is_native_flv_file(const char *stream)
{
    return stream && !zcs_vod_stream_is_vod_flv_wrap_suffix(stream) &&
           zcs_vod_format_stream_is_native_file(stream);
}

static void vod_strip_vod_flv_wrap_suffix(char *stream)
{
    size_t n;

    if (!stream || !zcs_vod_stream_is_vod_flv_wrap_suffix(stream)) {
        return;
    }
    n = strlen(stream);
    stream[n - 4] = '\0';
}

static int vod_has_media_ext(const char *stream)
{
    return zcs_vod_format_stream_has_supported_ext(stream);
}

int zcs_vod_stream_has_disk_container_ext(const char *stream)
{
    return vod_has_media_ext(stream) && !zcs_vod_format_stream_is_native_file(stream);
}

/*
 * 把用户给的 stream 名规整成磁盘上的规范流名：
 *   1. 去掉 ffplay 风格的 "mp4:"/"flv:" 类型前缀；
 *   2. 若是 ".flv" 包装后缀（表示“把这个文件当 FLV 推流”），剥掉后缀即得磁盘名；
 *   3. 已带受支持的媒体扩展名则原样返回；
 *   4. 都没有就补默认扩展名（与后续按扩展名探测保持一致）。
 */
void zcs_vod_canonical_stream(const char *stream_in, char *stream_out, size_t out_cap)
{
    size_t n;

    if (!stream_out || out_cap == 0) {
        return;
    }
    stream_out[0] = '\0';
    if (!stream_in || !stream_in[0]) {
        return;
    }
    strncpy(stream_out, stream_in, out_cap - 1);
    stream_out[out_cap - 1] = '\0';
    vod_strip_rtmp_type_prefix(stream_out);
    if (zcs_vod_stream_is_vod_flv_wrap_suffix(stream_out)) {
        vod_strip_vod_flv_wrap_suffix(stream_out);
        return;
    }
    if (vod_has_media_ext(stream_out)) {
        return;
    }
    {
        const char *def_ext = zcs_vod_format_default_extension();
        n = strlen(stream_out);
        if (!def_ext || n + strlen(def_ext) >= out_cap) {
            return;
        }
        strcat(stream_out, def_ext);
    }
}

/*
 * 相对路径安全校验（防目录穿越）。拒绝绝对路径与任何含 ".." 的输入——
 * 因为 app/stream 来自客户端请求，若不加约束，构造 "../../etc/passwd" 就能
 * 读出根目录 root 之外的任意文件。这是 VOD 路径解析的唯一安全闸门。
 */
int zcs_vod_rel_path_safe(const char *rel)
{
    if (!rel || !rel[0]) {
        return 0;
    }
    if (rel[0] == '/' || rel[0] == '\\') {
        return 0;
    }
    if (strstr(rel, "..") != NULL) {
        return 0;
    }
    return 1;
}

int zcs_vod_resolve_rel_path(const char *app, const char *rel, char *out, size_t out_cap)
{
    const zcs_vod_config *cfg = zcs_vod_config_get();
    size_t n;

    if (!app || !rel || !out || out_cap == 0 || !zcs_vod_rel_path_safe(rel)) {
        return 0;
    }
    n = (size_t)snprintf(out, out_cap, "%s/%s/%s", cfg->record_root, app, rel);
    return n > 0 && n < out_cap;
}

int zcs_vod_m3u8_rel_to_mp4_stream(const char *m3u8_rel, char *stream_out, size_t out_cap)
{
    size_t n;

    if (!m3u8_rel || !stream_out || out_cap == 0 || !zcs_vod_rel_path_safe(m3u8_rel)) {
        return 0;
    }
    n = strlen(m3u8_rel);
    if (n < 6) {
        return 0;
    }
    if (strcmp(m3u8_rel + n - 5, ".m3u8") != 0) {
        return 0;
    }
    if (n - 5 >= out_cap) {
        return 0;
    }
    memcpy(stream_out, m3u8_rel, n - 5);
    stream_out[n - 5] = '\0';
    if (strlen(stream_out) + 4 >= out_cap) {
        return 0;
    }
    strcat(stream_out, ".mp4");
    return stream_out[0] != '\0';
}

int zcs_vod_mp4_stream_to_m3u8_rel(const char *mp4_stream, char *m3u8_rel, size_t rel_cap)
{
    size_t n;

    if (!mp4_stream || !m3u8_rel || rel_cap == 0) {
        return 0;
    }
    n = strlen(mp4_stream);
    if (n < 5 || strcmp(mp4_stream + n - 4, ".mp4") != 0) {
        return 0;
    }
    if (n - 4 + 5 >= rel_cap) {
        return 0;
    }
    memcpy(m3u8_rel, mp4_stream, n - 4);
    m3u8_rel[n - 4] = '\0';
    strcat(m3u8_rel, ".m3u8");
    return m3u8_rel[0] != '\0';
}

/*
 * 由一个 .ts 分片反推它所属的 m3u8 对应的 mp4 流名。
 *
 * 依据是 HLS 目录布局约定：m3u8 与它的 .ts 分片放在同一目录。因此取 ts_rel
 * 的目录部分，在该目录里找唯一的 .m3u8，再用它反推出 mp4 流名。
 * 两处“只认第一个”的细节：
 *   - 同一目录下若出现多个 m3u8，说明约定被破坏（可能是多个流塞一起），
 *     直接放弃返回 0，宁可不播放也不猜错；
 *   - 跳过以 '.' 开头的条目，避免把隐藏文件/元数据当成 playlist。
 */
int zcs_vod_infer_stream_from_ts(const char *app, const char *ts_rel, char *stream_out,
                                 size_t out_cap)
{
    const zcs_vod_config *cfg = zcs_vod_config_get();
    char dir_rel[ZCS_STREAM_MAX];
    char dir_path[ZCS_VOD_DIR_PATH_MAX];
    char m3u8_name[ZCS_STREAM_MAX];
    char m3u8_rel[ZCS_VOD_M3U8_REL_MAX];
    char *slash;
    int found = 0;

    if (!app || !ts_rel || !stream_out || out_cap == 0 || !zcs_vod_rel_path_safe(ts_rel)) {
        return 0;
    }

    strncpy(dir_rel, ts_rel, sizeof(dir_rel) - 1);
    dir_rel[sizeof(dir_rel) - 1] = '\0';
    slash = strrchr(dir_rel, '/');
    if (slash) {
        *slash = '\0';
    } else {
        dir_rel[0] = '\0'; /* root-level segment: m3u8 sits directly under {root}/{app} */
    }

    if (dir_rel[0]) {
        size_t n = (size_t)snprintf(dir_path, sizeof(dir_path), "%s/%s/%s", cfg->record_root, app,
                                    dir_rel);
        if (n == 0 || n >= sizeof(dir_path)) {
            return 0;
        }
    } else {
        size_t n = (size_t)snprintf(dir_path, sizeof(dir_path), "%s/%s", cfg->record_root, app);
        if (n == 0 || n >= sizeof(dir_path)) {
            return 0;
        }
    }

#if defined(_WIN32)
    {
        char pattern[ZCS_CFG_PATH_MAX + 8];
        struct _finddata_t fd;
        intptr_t h;

        snprintf(pattern, sizeof(pattern), "%s/*.m3u8", dir_path);
        h = _findfirst(pattern, &fd);
        if (h == -1) {
            return 0;
        }
        do {
            if (fd.name[0] == '.') {
                continue;
            }
            if (found) {
                break;
            }
            strncpy(m3u8_name, fd.name, sizeof(m3u8_name) - 1);
            m3u8_name[sizeof(m3u8_name) - 1] = '\0';
            found = 1;
        } while (_findnext(h, &fd) == 0);
        _findclose(h);
    }
#else
    {
        DIR *d;
        struct dirent *ent;

        d = opendir(dir_path);
        if (!d) {
            return 0;
        }
        while ((ent = readdir(d)) != NULL) {
            size_t nlen;
            if (ent->d_name[0] == '.') {
                continue;
            }
            nlen = strlen(ent->d_name);
            if (nlen < 6 || strcmp(ent->d_name + nlen - 5, ".m3u8") != 0) {
                continue;
            }
            if (found) {
                found = 0;
                break;
            }
            strncpy(m3u8_name, ent->d_name, sizeof(m3u8_name) - 1);
            m3u8_name[sizeof(m3u8_name) - 1] = '\0';
            found = 1;
        }
        closedir(d);
    }
#endif
    if (!found || !m3u8_name[0]) {
        return 0;
    }
    if (dir_rel[0]) {
        size_t n = (size_t)snprintf(m3u8_rel, sizeof(m3u8_rel), "%s/%s", dir_rel, m3u8_name);
        if (n == 0 || n >= sizeof(m3u8_rel)) {
            return 0;
        }
    } else {
        size_t n = (size_t)snprintf(m3u8_rel, sizeof(m3u8_rel), "%s", m3u8_name);
        if (n == 0 || n >= sizeof(m3u8_rel)) {
            return 0;
        }
    }
    return zcs_vod_m3u8_rel_to_mp4_stream(m3u8_rel, stream_out, out_cap);
}

void zcs_vod_stream_basename(const char *stream_in, char *base_out, size_t out_cap)
{
    char tmp[ZCS_STREAM_MAX];

    if (!base_out || out_cap == 0) {
        return;
    }
    base_out[0] = '\0';
    if (!stream_in) {
        return;
    }
    strncpy(tmp, stream_in, sizeof(tmp) - 1);
    tmp[sizeof(tmp) - 1] = '\0';
    vod_strip_media_suffix(tmp);
    strncpy(base_out, tmp, out_cap - 1);
    base_out[out_cap - 1] = '\0';
}

typedef struct zcs_vod_resolve_ctx {
    const char *app;
    const char *canon;
    char *out;
    size_t out_cap;
    int found;
} zcs_vod_resolve_ctx;

static int vod_resolve_candidate(const char *app, const char *rel, char *out, size_t out_cap)
{
    char path[ZCS_CFG_PATH_MAX];

    if (!rel || !rel[0] || !zcs_vod_resolve_rel_path(app, rel, path, sizeof(path))) {
        return 0;
    }
    if (!file_exists(path)) {
        return 0;
    }
    snprintf(out, out_cap, "%s", path);
    return 1;
}

static int vod_resolve_registered_ext_cb(const zcs_vod_format_desc *fmt, const char *ext,
                                         void *user)
{
    zcs_vod_resolve_ctx *ctx = (zcs_vod_resolve_ctx *)user;
    char base[ZCS_STREAM_MAX];

    (void)fmt;
    if (!ctx || !ext || !ext[0] || vod_has_media_ext(ctx->canon)) {
        return 0;
    }
    strncpy(base, ctx->canon, sizeof(base) - 1);
    base[sizeof(base) - 1] = '\0';
    if (strlen(base) + strlen(ext) >= sizeof(base)) {
        return 0;
    }
    strcat(base, ext);
    if (vod_resolve_candidate(ctx->app, base, ctx->out, ctx->out_cap)) {
        ctx->found = 1;
        return 1;
    }
    return 0;
}

int zcs_vod_is_record_app(const char *app)
{
    const zcs_vod_config *cfg = zcs_vod_config_get();
    return app && cfg && cfg->record_app[0] && strcmp(app, cfg->record_app) == 0;
}

int zcs_vod_is_playback_app(const char *app)
{
    const zcs_vod_config *cfg = zcs_vod_config_get();
    return app && cfg && cfg->playback_app[0] && strcmp(app, cfg->playback_app) == 0;
}

/*
 * 把 (app, stream) 解析为磁盘文件路径。多级回退的顺序体现了“精确优先”：
 *   1. .flv 包装后缀：剥掉后缀找真实文件，命中即返回（不再尝试加扩展名）；
 *   2. 原生 .flv 文件：直接命中；
 *   3. 原样作为相对路径命中（客户端已带正确扩展名，零探测开销）；
 *   4. 无扩展名时遍历所有已注册格式扩展名逐个探测（mp4/mkv/m4v…）；
 *   5. 最后按规范流名（补默认扩展名）再试一次。
 * 越靠前越精确，避免两个不同扩展名文件误指同一个流。
 */
int zcs_vod_resolve_file_path(const char *app, const char *stream, char *out, size_t out_cap)
{
    char canon[ZCS_STREAM_MAX];
    zcs_vod_resolve_ctx ctx;

    if (!app || !stream || !out || out_cap == 0) {
        return 0;
    }

    strncpy(canon, stream, sizeof(canon) - 1);
    canon[sizeof(canon) - 1] = '\0';
    vod_strip_rtmp_type_prefix(canon);

    if (zcs_vod_stream_is_vod_flv_wrap_suffix(canon)) {
        char disk[ZCS_STREAM_MAX];

        strncpy(disk, canon, sizeof(disk) - 1);
        disk[sizeof(disk) - 1] = '\0';
        vod_strip_vod_flv_wrap_suffix(disk);
        if (vod_resolve_candidate(app, disk, out, out_cap)) {
            return 1;
        }
        return 0;
    }

    if (zcs_vod_stream_is_native_flv_file(canon)) {
        return vod_resolve_candidate(app, canon, out, out_cap);
    }

    if (vod_resolve_candidate(app, canon, out, out_cap)) {
        return 1;
    }

    memset(&ctx, 0, sizeof(ctx));
    ctx.app = app;
    ctx.canon = canon;
    ctx.out = out;
    ctx.out_cap = out_cap;
    zcs_vod_format_foreach_extension(vod_resolve_registered_ext_cb, &ctx);
    if (ctx.found) {
        return 1;
    }

    zcs_vod_canonical_stream(stream, canon, sizeof(canon));
    return vod_resolve_candidate(app, canon, out, out_cap);
}

zcs_media_source *zcs_vod_source_open_vhost(const char *vhost, const char *app,
                                           const char *stream, const char *file_path,
                                           zn_poller *poller)
{
    zcs_vod_reader_opts opts;
    zcs_vod_reader *reader;
    zcs_media_source *src;
    char resolved[ZCS_CFG_PATH_MAX];
    char norm_stream[ZCS_STREAM_MAX];
    const char *path = file_path;

    if (!app || !stream || !poller) {
        return NULL;
    }

    zcs_vod_canonical_stream(stream, norm_stream, sizeof(norm_stream));
    if (!norm_stream[0]) {
        return NULL;
    }

    if (!path || !path[0]) {
        if (!zcs_vod_resolve_file_path(app, norm_stream, resolved, sizeof(resolved))) {
            zn_warn("vod: file not found app=%s stream=%s root=%s", app, norm_stream,
                     g_vod_cfg.record_root);
            return NULL;
        }
        path = resolved;
    }

    /*
     * 幂等 + 串行化打开。
     *
     * register_vod_ex 会按 (vhost,app,stream) 复用同名节点，而 HTTP playback/start、
     * RTSP DESCRIBE、RTMP play 可能同时到达，于是两路各自 open 同一个文件：
     *   - 已经开好：直接复用，绝不再建第二个 reader（第二个 reader 会覆盖
     *     publisher_ctx，前者变成没人关的孤儿，源销毁后它的定时器仍在回泵 → 踩
     *     已释放内存）；
     *   - 正在打开：让出，等对方有结果再判断。否则两路都失败时各自注销同一个
     *     节点 → double free（进程 0xc0000005 的直接原因）。
     * “查找 + 判断 + 置打开标志”必须原子完成，所以走 vod_begin_open：如果先
     * register、再自己加锁判断，中间对方可能已经把节点注销释放，拿到的是野指针。
     */
    {
        int opened_ms = 0;
        int open_state = -1;

        for (;;) {
            src = zcs_media_source_vod_begin_open(ZCS_SCHEMA_RTMP, vhost, app, norm_stream,
                                                  &open_state);
            if (open_state == ZCS_VOD_OPEN_HAS_READER) {
                return src;
            }
            if (open_state == ZCS_VOD_OPEN_OK) {
                break;
            }
            if (open_state != ZCS_VOD_OPEN_BUSY) {
                return NULL;
            }
            if (opened_ms >= ZCS_VOD_OPEN_WAIT_MS) {
                zn_warn("vod: open busy %s/%s, give up after %d ms", app, norm_stream, opened_ms);
                return NULL;
            }
            zn_sleep_ms(2);
            opened_ms += 2;
        }
    }

    memset(&opts, 0, sizeof(opts));
    opts.file_path = path;
    opts.app = app;
    opts.stream = norm_stream;
    opts.speed = 1.0;
    opts.loop = g_vod_cfg.file_repeat;
    opts.fifo = src->vod_buffer;
    opts.source = src;

    reader = zcs_vod_reader_open(&opts);
    if (!reader) {
        /* 本线程持有打开权，是该节点唯一的持有者：清标志 + 注销一步完成，
         * 保证只会 free 一次，且期间没有别的线程能拿到这个节点。 */
        zcs_media_source_unregister_vod_opened(src);
        return NULL;
    }

    /*
     * 先完成绑定/同步预填，再把 reader 交给其它线程。
     *
     * bind_poller 内部会同步预填（mp4_prefill，耗时可达数十毫秒）。若在此之前
     * 就 publish_ctx=reader 且 vod_opening=0，其它线程（典型：media poller 上的
     * none_reader）此刻 reader_count/lane_ref 仍为 0，会把“还在预填”的 reader
     * 当成无人使用的孤儿 stop/close 掉，预填线程随即踩已释放的 demux（实测崩在
     * libmpeg mpeg4_h264_annexb_nalu）。在此阶段 vod_opening 仍为 1：unregister
     * 会推迟，publisher_ctx 为 NULL：stop 也拿不到这个 reader。
     */
    zcs_vod_reader_bind_poller(reader, poller);

    /* 打开文件期间可能有别的线程抢先开好，这里再确认一次，输的一方只关自己的
     * reader，绝不覆盖共享的 publisher_ctx。 */
    zcs_media_source_registry_lock();
    src->vod_opening = 0;
    if (src->publisher_ctx) {
        zcs_media_source_registry_unlock();
        zcs_vod_reader_close(reader);
        return src;
    }
    src->publisher_ctx = reader;
    src->publisher_kick = NULL;
    zcs_media_source_registry_unlock();
    zcs_media_event_publish(src, ZCS_ORIGIN_MP4_VOD);
    zn_info("vod: started %s -> vhost=%s %s/%s", path, src->vhost, app, norm_stream);
    return src;
}

zcs_media_source *zcs_vod_source_open(const char *app, const char *stream, const char *file_path,
                                      zn_poller *poller)
{
    return zcs_vod_source_open_vhost(ZCS_DEFAULT_VHOST, app, stream, file_path, poller);
}

/* 停止并注销点播源。先广播 fini 事件（通知订阅者源要消失），再关闭 reader、
 * 解注册——顺序很重要：若先解注册，订阅者收到 fini 时已找不到源易出竞态。 */
void zcs_vod_source_stop(zcs_media_source *src)
{
    zcs_vod_reader *reader;

    if (!src || !zcs_media_source_is_vod(src)) {
        return;
    }
    /*
     * 还有读者/lane 在用：绝不在此释放。回放停止一律交给 none_reader 路径
     * （reader_count 归零、延迟回收、在 media poller 上执行）。这样拖动时旧会话
     * teardown 与新会话接上之间，源不会被提前 free（修复销毁期 UAF）。
     */
    if (zcs_media_source_reader_count(src) > 0 || src->vod_play_lane_ref > 0) {
        zn_info("vod: stop deferred app=%s stream=%s readers=%d lane_ref=%d", src->app, src->stream,
                 zcs_media_source_reader_count(src), src->vod_play_lane_ref);
        return;
    }
    reader = (zcs_vod_reader *)src->publisher_ctx;
    if (reader) {
        zcs_media_event_publish_fini(src, ZCS_ORIGIN_MP4_VOD);
        src->publisher_ctx = NULL;
        zcs_vod_reader_close(reader);
    }
    zcs_media_source_unregister_vod(src);
}

zcs_media_source *zcs_vod_source_find_or_open_ex(const char *schema, const char *vhost,
                                                  const char *app, const char *stream,
                                                  zn_poller *poller)
{
    zcs_media_source *s;
    const zcs_vod_config *cfg;
    char canon[ZCS_STREAM_MAX];

    if (!app || !stream || !stream[0]) {
        return NULL;
    }

    s = zcs_media_source_find_api_ex(schema, vhost, app, stream);
    if (s) {
        return s;
    }

    zcs_vod_canonical_stream(stream, canon, sizeof(canon));
    if (canon[0] && strcmp(canon, stream) != 0) {
        s = zcs_media_source_find_api_ex(schema, vhost, app, canon);
        if (s) {
            return s;
        }
    }

    cfg = zcs_vod_config_get();
    if (!poller) {
        poller = zcs_media_events_poller();
    }
    if (!poller) {
        return NULL;
    }
    /*
     * 回放 app（默认 playback）：stream 末尾数字即槽位号，经存储层解析器映射到
     * .zslot 绝对路径后直接打开。回放纯 RTSP——DESCRIBE 到此即可拉起源，不经过
     * HTTP playback/start，避免控制面线程与媒体面并发开关源。
     */
    if (zcs_vod_is_playback_app(app) && g_slot_resolver) {
        char slot_path[ZCS_CFG_PATH_MAX];

        if (g_slot_resolver(app, stream, slot_path, sizeof(slot_path)) == 0) {
            return zcs_vod_source_open_vhost(vhost, app, canon[0] ? canon : stream, slot_path,
                                             poller);
        }
        return NULL;
    }
    /* 只有“点播 app”（默认 vod）才按需从磁盘拉起；其他 app 视作纯直播/推流，
     * 找不到源就如实返回 NULL，绝不擅自读盘。 */
    if (strcmp(app, cfg->record_app) != 0) {
        return NULL;
    }
    return zcs_vod_source_open_vhost(vhost, app, canon[0] ? canon : stream, NULL, poller);
}

zcs_media_source *zcs_vod_source_find_or_open(const char *schema, const char *app,
                                              const char *stream, zn_poller *poller)
{
    return zcs_vod_source_find_or_open_ex(schema, ZCS_DEFAULT_VHOST, app, stream, poller);
}

void zcs_vod_source_prepare_play(zcs_media_source *src)
{
    if (!src || !src->publisher_ctx) {
        return;
    }
    zcs_vod_reader_prepare_play((zcs_vod_reader *)src->publisher_ctx);
}

uint64_t zcs_vod_source_seek_ms(zcs_media_source *src, uint64_t ms)
{
    if (!src || !src->publisher_ctx) {
        return 0;
    }
    return zcs_vod_reader_seek_ms((zcs_vod_reader *)src->publisher_ctx, ms);
}

void zcs_vod_source_set_initial_seek_ms(zcs_media_source *src, uint64_t ms)
{
    if (src) {
        src->vod_initial_seek_ms = ms;
    }
}

/*
 * 带读者上下文的 seek。
 *
 * 优先让 FIFO 缓冲读者自己 seek：这是最轻的做法，只移动该读者在共享缓冲上的
 * 读指针，不影响其他读者。若读者无法自行定位（缓冲区尚未覆盖目标位置），再
 * 让 demux（真正的文件读取者）去 seek 并重新填充缓冲区。
 *
 * 为什么 demux seek 要打“共享 fifo”日志：多个读者共用同一条 demux 时，一次
 * seek 会改变所有人的数据位置，这是需要留意的副作用，不是 bug。
 * demux 重定位后把读者拉到起点并 seek 到最近关键帧，保证从可解码处起播。
 */
uint64_t zcs_vod_source_seek_for_reader(zcs_media_source *src, zcs_vod_buffer_reader *rd,
                                        uint64_t ms)
{
    uint64_t actual = ms;
    int readers;

    if (!src || !src->publisher_ctx) {
        return 0;
    }
    if (rd && zcs_vod_buffer_reader_seek_ms(rd, ms, &actual)) {
        zn_info("vod: fifo seek reader -> %llu ms", (unsigned long long)actual);
        return actual;
    }
    readers = zcs_media_source_reader_count(src);
    if (readers > 1) {
        zn_info("vod: demux seek %llu ms (%d readers share fifo)", (unsigned long long)ms,
                 readers);
    }
    actual = zcs_vod_reader_seek_ms((zcs_vod_reader *)src->publisher_ctx, ms);
    if (rd) {
        zcs_vod_buffer_reader_seek_beginning(rd);
        zcs_vod_buffer_reader_seek_video_key(rd);
    }
    return actual;
}

uint64_t zcs_vod_source_duration_ms(const zcs_media_source *src)
{
    if (!src || !src->publisher_ctx) {
        return 0;
    }
    return zcs_vod_reader_duration_ms((const zcs_vod_reader *)src->publisher_ctx);
}

int zcs_vod_source_file_path(const zcs_media_source *src, char *out, size_t out_cap)
{
    const char *path;

    if (!src || !out || out_cap == 0 || !src->publisher_ctx) {
        return 0;
    }
    path = zcs_vod_reader_file_path((const zcs_vod_reader *)src->publisher_ctx);
    if (!path || !path[0]) {
        return 0;
    }
    strncpy(out, path, out_cap - 1);
    out[out_cap - 1] = '\0';
    return 1;
}

/* 从 (app, stream) 解析出磁盘路径并只做原子读取 dmx 的探测时长（不真正起播）。
 * 找不到文件或探测失败返回 0——调用方（如 RTSP 时长上报）据此省略 duration。 */
uint64_t zcs_vod_probe_duration_ms(const char *app, const char *stream)
{
    char path[ZCS_CFG_PATH_MAX];

    if (!zcs_vod_resolve_file_path(app, stream, path, sizeof(path))) {
        return 0;
    }
    return zcs_vod_format_probe_duration_ms(path);
}

const zcs_vod_flv_index *zcs_vod_source_flv_index(const zcs_media_source *src)
{
    if (!src || !src->publisher_ctx) {
        return NULL;
    }
    return zcs_vod_reader_flv_index((zcs_vod_reader *)src->publisher_ctx);
}
