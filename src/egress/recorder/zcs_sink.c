/**
 * @file zcs_sink.c
 * @brief MP4 / fMP4 录制 sink：文件分段、HLS 分片、对象登记与启动对账。
 */
#include "zcs/egress/recorder/zcs_sink.h"

#include "zcs/storage/zcs_db.h"
#include "host/zcs_storage_hook.h"
#include "zms/media/clock.h"
#include "zms/media/codec/aac/aac_config.h"
#include "zms/media/codec/aac/aac_over_rtmp.h"
#include "zms/media/container/flv/flv_tag_probe.h"
#include "zms/media/codec/h264/h264_config.h"
#include "zms/media/codec/h264/h264_es.h"
#include "zms/media/codec/h264/h264_over_rtmp.h"
#include "zms/media/codec/h265/h265_config.h"
#include "zms/media/codec/h265/h265_es.h"
#include "zms/media/container/hls/hls_fmp4.h"
#include "zn/util/log.h"
#include "mov-format.h"
#include "mov-writer.h"
#include "mov-buffer.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(_WIN32)
#include <direct.h>
#include <io.h>
#include <sys/stat.h>
#include <windows.h>
#define ZCS_MKDIR(p) _mkdir(p)
#define ZCS_RMDIR(p) _rmdir(p)
#define ZCS_FSEEK(fp, off) _fseeki64((fp), (off), SEEK_SET)
#define ZCS_FTELL(fp) _ftelli64(fp)
#else
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#define ZCS_MKDIR(p) mkdir((p), 0775)
#define ZCS_RMDIR(p) rmdir(p)
#define ZCS_FSEEK(fp, off) fseeko((fp), (off), SEEK_SET)
#define ZCS_FTELL(fp) ftello(fp)
#endif

#define ZCS_SINK_PATH_MAX 768
#define ZCS_SINK_MAX_SEGS 2048

struct zcs_sink {
    int format;
    zcs_settings cfg;
    char channel[ZCS_DB_CHANNEL_MAX];
    char base[ZCS_SINK_PATH_MAX];
    int max_second;

    /* 视频/音频轨（懒创建） */
    int have_video;
    int have_audio;
    zms_codec_id vcodec;
    zms_avc_config avc;
    zms_hevc_config hevc;
    zms_aac_config aac;
    int have_aac;
    int video_track;
    int audio_track;
    int armed;
    uint8_t *mux;
    size_t mux_cap;
    zms_mux_av_timeline timeline;

    /* 当前对象 */
    uint64_t start_ms;
    uint64_t end_ms;
    uint64_t bytes;
    uint32_t start_dts;
    uint32_t last_dts;

    /* MP4 */
    mov_writer_t *mov;
    FILE *fp;
    char path[ZCS_SINK_PATH_MAX];
    char part[ZCS_SINK_PATH_MAX];

    /* fMP4 */
    zms_hls_fmp4 *fmp4;
    char dir[ZCS_SINK_PATH_MAX];
    char playlist[ZCS_SINK_PATH_MAX];
    int seg_no;
    double seg_durs[ZCS_SINK_MAX_SEGS];
};

/* ── 路径/IO 小工具 ─────────────────────────────────────────────────────── */

static void path_norm(char *p)
{
    for (; p && *p; ++p) {
        if (*p == '\\') {
            *p = '/';
        }
    }
}

static int mkdir_p(const char *path)
{
    char tmp[ZCS_SINK_PATH_MAX];
    size_t i;

    if (!path || !path[0] || strlen(path) >= sizeof(tmp)) {
        return -1;
    }
    snprintf(tmp, sizeof(tmp), "%s", path);
    path_norm(tmp);
    for (i = 1; tmp[i]; ++i) {
        if (tmp[i] == '/') {
            tmp[i] = '\0';
            (void)ZCS_MKDIR(tmp);
            tmp[i] = '/';
        }
    }
    (void)ZCS_MKDIR(tmp);
    return 0;
}

static void sanitize_name(const char *in, char *out, size_t cap)
{
    size_t n = 0;

    for (; in && *in && n + 1 < cap; ++in) {
        char c = *in;
        out[n++] = ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                    (c >= '0' && c <= '9') || c == '-' || c == '_')
                       ? c
                       : '_';
    }
    out[n] = '\0';
    if (n == 0) {
        snprintf(out, cap, "stream");
    }
}

static void wall_parts(uint64_t ms, char *date, size_t dcap, char *stamp, size_t scap)
{
    time_t t = (time_t)(ms / 1000u);
    struct tm tm_now;

#if defined(_WIN32)
    localtime_s(&tm_now, &t);
#else
    localtime_r(&t, &tm_now);
#endif
    strftime(date, dcap, "%Y-%m-%d", &tm_now);
    strftime(stamp, scap, "%Y%m%d%H%M%S", &tm_now);
}

static uint64_t parse_stamp_ms(const char *date, const char *stamp)
{
    struct tm tm_now;
    int y, mo, d, h, mi, s;

    memset(&tm_now, 0, sizeof(tm_now));
    if (!date || !stamp || sscanf(date, "%d-%d-%d", &y, &mo, &d) != 3 ||
        sscanf(stamp, "%4d%2d%2d%2d%2d%2d", &y, &mo, &d, &h, &mi, &s) != 6) {
        return 0;
    }
    tm_now.tm_year = y - 1900;
    tm_now.tm_mon = mo - 1;
    tm_now.tm_mday = d;
    tm_now.tm_hour = h;
    tm_now.tm_min = mi;
    tm_now.tm_sec = s;
    tm_now.tm_isdst = -1;
    return (uint64_t)mktime(&tm_now) * 1000ull;
}

static int ends_with(const char *s, const char *suffix)
{
    size_t n = s ? strlen(s) : 0;
    size_t m = suffix ? strlen(suffix) : 0;

    return n >= m && strcmp(s + n - m, suffix) == 0;
}

static uint64_t file_size(const char *path)
{
    struct stat st;

    return path && stat(path, &st) == 0 && st.st_size > 0 ? (uint64_t)st.st_size : 0;
}

/* ── 编码配置 ───────────────────────────────────────────────────────────── */

static int ensure_mux(zcs_sink *s, size_t need)
{
    uint8_t *p;

    if (s->mux_cap >= need) {
        return 0;
    }
    need = need < 65536u ? 65536u : need;
    p = (uint8_t *)realloc(s->mux, need);
    if (!p) {
        return -1;
    }
    s->mux = p;
    s->mux_cap = need;
    return 0;
}

static int sink_add_video(zcs_sink *s, const zms_media_source *src)
{
    const uint8_t *cfg = NULL;
    size_t clen = 0;
    const uint8_t *extra = NULL;
    size_t extra_len = 0;
    zms_codec_id codec;
    int w;
    int h;

    if (s->have_video) {
        return 0;
    }
    if (!src || !src->gop_queue) {
        return -1;
    }
    cfg = zms_gop_queue_video_config(src->gop_queue, &clen);
    if (!cfg || clen < 2) {
        return -1;
    }
    codec = zms_flv_video_config_codec(cfg, clen);
    if (codec == ZMS_CODEC_INVALID) {
        codec = src->video.codec;
    }
    w = src->video.width > 0 ? (int)src->video.width : 1920;
    h = src->video.height > 0 ? (int)src->video.height : 1080;
    if (codec == ZMS_CODEC_H264) {
        if (!zms_rtmp_avc_extradata(cfg, clen, &extra, &extra_len) || !extra || extra_len == 0) {
            return -1;
        }
        (void)zms_avc_config_load_record(&s->avc, extra, extra_len);
        if (s->format == ZCS_FMT_MP4) {
            s->video_track = mov_writer_add_video(s->mov, MOV_OBJECT_H264, w, h, extra, extra_len);
        } else {
            s->video_track =
                zms_hls_fmp4_add_video(s->fmp4, ZMS_CODEC_H264, w, h, extra, extra_len);
        }
    } else if (codec == ZMS_CODEC_H265) {
        if (!zms_h265_video_config_hvcc(cfg, clen, &extra, &extra_len) || !extra ||
            extra_len == 0) {
            return -1;
        }
        (void)zms_hevc_config_load_record(&s->hevc, extra, extra_len);
        if (s->format == ZCS_FMT_MP4) {
            s->video_track = mov_writer_add_video(s->mov, MOV_OBJECT_H265, w, h, extra, extra_len);
        } else {
            s->video_track =
                zms_hls_fmp4_add_video(s->fmp4, ZMS_CODEC_H265, w, h, extra, extra_len);
        }
    } else {
        zn_warn("[sink] unsupported video codec=%d", (int)codec);
        return -1;
    }
    if (s->video_track < 0) {
        return -1;
    }
    s->vcodec = codec;
    s->have_video = 1;
    return 0;
}

static int sink_add_audio(zcs_sink *s, const zms_media_source *src)
{
    const uint8_t *acfg = NULL;
    size_t alen = 0;
    const uint8_t *asc = NULL;
    size_t asc_len = 0;
    int sr;
    int ch;

    if (s->have_audio || !src || !src->has_audio || !src->gop_queue) {
        return s->have_audio ? 0 : -1;
    }
    acfg = zms_gop_queue_audio_config(src->gop_queue, &alen);
    if (!acfg || alen == 0 || !zms_rtmp_aac_extradata(acfg, alen, &asc, &asc_len) || !asc ||
        asc_len == 0) {
        return -1;
    }
    zms_aac_config_set_defaults(&s->aac, 48000, 2);
    if (!zms_aac_config_load_asc(&s->aac, asc, asc_len)) {
        return -1;
    }
    sr = zms_aac_config_sample_rate(&s->aac);
    ch = zms_aac_config_channels(&s->aac);
    if (sr <= 0) {
        sr = 48000;
    }
    if (ch <= 0) {
        ch = 2;
    }
    if (s->format == ZCS_FMT_MP4) {
        s->audio_track = mov_writer_add_audio(s->mov, MOV_OBJECT_AAC, ch, 16, sr, asc, asc_len);
    } else {
        s->audio_track =
            zms_hls_fmp4_add_audio(s->fmp4, ZMS_CODEC_AAC, ch, 16, sr, asc, asc_len);
    }
    if (s->audio_track < 0) {
        return -1;
    }
    s->have_audio = 1;
    s->have_aac = 1;
    return 0;
}

/* ── 对象登记 ───────────────────────────────────────────────────────────── */

static void emit_object(zcs_sink *s, const char *locator, uint64_t start, uint64_t end,
                        uint64_t bytes)
{
    zcs_db_object obj;

    if (!locator || !locator[0]) {
        return;
    }
    memset(&obj, 0, sizeof(obj));
    snprintf(obj.channel_key, sizeof(obj.channel_key), "%s", s->channel);
    obj.format = s->format;
    snprintf(obj.locator, sizeof(obj.locator), "%s", locator);
    obj.slot_id = 0;
    obj.start_ms = start;
    obj.end_ms = end;
    obj.bytes = bytes;
    obj.state = ZCS_OBJ_SEALED;
    (void)zcs_db_object_upsert(&obj);
    zcs_storage_hook_on_record_object(s->channel, s->format, locator, (int64_t)start, (int64_t)end,
                                     (int64_t)bytes, 2);
}

/* ── MP4 ────────────────────────────────────────────────────────────────── */

static int mov_file_write(void *fp, const void *data, uint64_t bytes)
{
    return bytes == fwrite(data, 1, (size_t)bytes, (FILE *)fp) ? 0 : -1;
}

static int mov_file_read(void *fp, void *data, uint64_t bytes)
{
    return bytes == fread(data, 1, (size_t)bytes, (FILE *)fp) ? 0 : -1;
}

static int mov_file_seek(void *fp, int64_t offset)
{
    return ZCS_FSEEK((FILE *)fp, offset) == 0 ? 0 : -1;
}

static int64_t mov_file_tell(void *fp)
{
    return (int64_t)ZCS_FTELL((FILE *)fp);
}

static const struct mov_buffer_t *sink_mov_buffer(void)
{
    static const struct mov_buffer_t io = {mov_file_read, mov_file_write, mov_file_seek,
                                           mov_file_tell};
    return &io;
}

static int mp4_open(zcs_sink *s, uint64_t now_ms)
{
    char date[32];
    char stamp[32];
    char name[64];
    char folder[ZCS_SINK_PATH_MAX];
    int seq;
    int n;

    wall_parts(now_ms, date, sizeof(date), stamp, sizeof(stamp));
    n = snprintf(folder, sizeof(folder), "%s/%s/%s", s->base, s->channel, date);
    if (n <= 0 || (size_t)n >= sizeof(folder)) {
        return -1;
    }
    (void)mkdir_p(folder);
    for (seq = 0; seq < 100; ++seq) {
        if (seq == 0) {
            snprintf(name, sizeof(name), "%s.mp4", stamp);
        } else {
            snprintf(name, sizeof(name), "%s_%d.mp4", stamp, seq);
        }
        n = snprintf(s->path, sizeof(s->path), "%s/%s", folder, name);
        if (n <= 0 || (size_t)n >= sizeof(s->path)) {
            return -1;
        }
        if (file_size(s->path) == 0) {
            break;
        }
    }
    snprintf(s->part, sizeof(s->part), "%s.part", s->path);
    s->fp = fopen(s->part, "wb+");
    if (!s->fp) {
        zn_warn("[sink] mp4 open failed %s", s->part);
        s->path[0] = '\0';
        s->part[0] = '\0';
        return -1;
    }
    s->mov = mov_writer_create(sink_mov_buffer(), s->fp, MOV_FLAG_FASTSTART);
    if (!s->mov) {
        fclose(s->fp);
        s->fp = NULL;
        remove(s->part);
        s->path[0] = '\0';
        s->part[0] = '\0';
        return -1;
    }
    s->video_track = -1;
    s->audio_track = -1;
    s->have_video = 0;
    s->have_audio = 0;
    s->armed = 0;
    s->bytes = 0;
    s->start_ms = now_ms;
    s->end_ms = now_ms;
    zms_mux_av_timeline_reset(&s->timeline);
    zn_info("[sink] mp4 start %s", s->path);
    return 0;
}

static void mp4_close(zcs_sink *s)
{
    if (!s->mov && !s->fp) {
        return;
    }
    if (s->mov) {
        mov_writer_destroy(s->mov);
        s->mov = NULL;
    }
    if (s->fp) {
        fclose(s->fp);
        s->fp = NULL;
    }
    if (s->part[0] && s->path[0]) {
        remove(s->path);
        if (rename(s->part, s->path) != 0) {
            zn_warn("[sink] mp4 rename failed %s -> %s", s->part, s->path);
        }
        s->part[0] = '\0';
    }
    s->bytes = file_size(s->path);
    if (s->bytes > 0 && s->end_ms > s->start_ms) {
        emit_object(s, s->path, s->start_ms, s->end_ms, s->bytes);
    }
    s->path[0] = '\0';
    s->have_video = 0;
    s->have_audio = 0;
    s->armed = 0;
}

/* ── fMP4 ───────────────────────────────────────────────────────────────── */

static int fmp4_write_playlist(zcs_sink *s, int final)
{
    FILE *fp;
    int i;
    double maxdur = 0;

    if (!s->playlist[0]) {
        return -1;
    }
    for (i = 0; i < s->seg_no; ++i) {
        if (s->seg_durs[i] > maxdur) {
            maxdur = s->seg_durs[i];
        }
    }
    if (maxdur <= 0) {
        maxdur = 2;
    }
    fp = fopen(s->playlist, "wb");
    if (!fp) {
        return -1;
    }
    fprintf(fp, "#EXTM3U\n#EXT-X-VERSION:7\n#EXT-X-TARGETDURATION:%d\n",
            (int)(maxdur + 0.999));
    fprintf(fp, "#EXT-X-MEDIA-SEQUENCE:0\n#EXT-X-PLAYLIST-TYPE:VOD\n");
    fprintf(fp, "#EXT-X-MAP:URI=\"init.mp4\"\n");
    for (i = 0; i < s->seg_no; ++i) {
        fprintf(fp, "#EXTINF:%.3f,\n%05d.m4s\n", s->seg_durs[i], i);
    }
    if (final) {
        fprintf(fp, "#EXT-X-ENDLIST\n");
    }
    fclose(fp);
    return 0;
}

static int fmp4_on_segment(void *param, const void *data, size_t bytes, int64_t pts_ms,
                           int64_t dts_ms, int64_t duration_ms)
{
    zcs_sink *s = (zcs_sink *)param;
    char file[ZCS_SINK_PATH_MAX];
    FILE *fp;
    int n;
    double dur;

    (void)pts_ms;
    (void)dts_ms;
    if (!s || !data || bytes == 0 || s->seg_no >= ZCS_SINK_MAX_SEGS) {
        return 0;
    }
    n = snprintf(file, sizeof(file), "%s/%05d.m4s", s->dir, s->seg_no);
    if (n <= 0 || (size_t)n >= sizeof(file)) {
        return 0;
    }
    fp = fopen(file, "wb");
    if (!fp) {
        return -1;
    }
    if (fwrite(data, 1, bytes, fp) != bytes) {
        fclose(fp);
        return -1;
    }
    fclose(fp);
    dur = duration_ms > 0 ? (double)duration_ms / 1000.0 : 2.0;
    s->seg_durs[s->seg_no] = dur;
    s->seg_no++;
    s->bytes += bytes;
    s->end_ms = zms_wall_ms();
    (void)fmp4_write_playlist(s, 0);
    return 0;
}

static int fmp4_open(zcs_sink *s, uint64_t now_ms)
{
    char date[32];
    char stamp[32];
    char folder[ZCS_SINK_PATH_MAX];
    int n;

    wall_parts(now_ms, date, sizeof(date), stamp, sizeof(stamp));
    for (n = 0; n < 100; ++n) {
        if (n == 0) {
            snprintf(folder, sizeof(folder), "%s/%s/%s/%s", s->base, s->channel, date, stamp);
        } else {
            snprintf(folder, sizeof(folder), "%s/%s/%s/%s_%d", s->base, s->channel, date, stamp,
                     n);
        }
        if (file_size(folder) == 0) {
            break;
        }
    }
    (void)mkdir_p(folder);
    snprintf(s->dir, sizeof(s->dir), "%s", folder);
    snprintf(s->playlist, sizeof(s->playlist), "%s/index.m3u8", folder);
    /* 目录已存在时直接复用可能串旧分片；清掉同名 playlist 保证幂等。 */
    remove(s->playlist);

    s->fmp4 = zms_hls_fmp4_create(2000, fmp4_on_segment, s);
    if (!s->fmp4) {
        return -1;
    }
    s->video_track = -1;
    s->audio_track = -1;
    s->have_video = 0;
    s->have_audio = 0;
    s->armed = 0;
    s->seg_no = 0;
    s->bytes = 0;
    s->start_ms = now_ms;
    s->end_ms = now_ms;
    zms_mux_av_timeline_reset(&s->timeline);

    /* 轨尚未建立，init 在首帧建轨后再落盘（见 fmp4_ensure_init）。 */
    zn_info("[sink] fmp4 start %s", s->dir);
    return 0;
}

static void fmp4_close(zcs_sink *s)
{
    if (s->fmp4) {
        zms_hls_fmp4_destroy(s->fmp4);
        s->fmp4 = NULL;
    }
    if (s->dir[0] && s->playlist[0] && s->seg_no > 0) {
        (void)fmp4_write_playlist(s, 1);
        {
            uint64_t bytes = 0;
            int i;

            for (i = 0; i < s->seg_no; ++i) {
                char f[ZCS_SINK_PATH_MAX];

                if (snprintf(f, sizeof(f), "%s/%05d.m4s", s->dir, i) > 0) {
                    bytes += file_size(f);
                }
            }
            bytes += file_size(s->dir);
            emit_object(s, s->dir, s->start_ms, s->end_ms, bytes);
        }
    }
    s->dir[0] = '\0';
    s->playlist[0] = '\0';
    s->seg_no = 0;
    s->have_video = 0;
    s->have_audio = 0;
    s->armed = 0;
}

static int fmp4_ensure_init(zcs_sink *s)
{
    uint8_t *buf;
    int n;
    char file[ZCS_SINK_PATH_MAX];
    FILE *fp;

    if (!s->fmp4 || !s->have_video) {
        return -1;
    }
    buf = (uint8_t *)malloc(1024u * 1024u);
    if (!buf) {
        return -1;
    }
    n = zms_hls_fmp4_init_segment(s->fmp4, buf, 1024u * 1024u);
    if (n <= 0) {
        free(buf);
        return -1;
    }
    snprintf(file, sizeof(file), "%s/init.mp4", s->dir);
    fp = fopen(file, "wb");
    if (!fp) {
        free(buf);
        return -1;
    }
    (void)fwrite(buf, 1, (size_t)n, fp);
    fclose(fp);
    free(buf);
    return 0;
}

/* ── 公共写帧 ───────────────────────────────────────────────────────────── */

static int aac_is_adts(const uint8_t *p, size_t n)
{
    return p && n >= 7 && p[0] == 0xff && (p[1] & 0xf0) == 0xf0;
}

static size_t aac_hdr_len(const uint8_t *p, size_t n)
{
    return aac_is_adts(p, n) ? ((p[1] & 0x01) ? 7u : 9u) : 0u;
}

zcs_sink *zcs_sink_create(int format, const zcs_settings *cfg, const char *channel)
{
    zcs_sink *s;

    if (!cfg || (format != ZCS_FMT_MP4 && format != ZCS_FMT_FMP4)) {
        return NULL;
    }
    s = (zcs_sink *)calloc(1, sizeof(*s));
    if (!s) {
        return NULL;
    }
    s->format = format;
    s->cfg = *cfg;
    sanitize_name(channel && channel[0] ? channel : "stream", s->channel, sizeof(s->channel));
    snprintf(s->base, sizeof(s->base), "%s/%s", cfg->dir, format == ZCS_FMT_MP4 ? "mp4" : "fmp4");
    (void)mkdir_p(s->base);
    s->max_second = cfg->slot_max_second > 0 ? cfg->slot_max_second : 900;
    s->video_track = -1;
    s->audio_track = -1;
    zms_mux_av_timeline_reset(&s->timeline);
    return s;
}

void zcs_sink_destroy(zcs_sink *s)
{
    if (!s) {
        return;
    }
    zcs_sink_close(s);
    free(s->mux);
    free(s);
}

static int sink_rotate_if_needed(zcs_sink *s, int keyframe, uint32_t dts_ms)
{
    int64_t dur;

    if (!s->armed || !keyframe || dts_ms < s->start_dts) {
        return 0;
    }
    dur = (int64_t)dts_ms - (int64_t)s->start_dts;
    if (dur < (int64_t)s->max_second * 1000) {
        return 0;
    }
    zcs_sink_close(s);
    return 1;
}

int zcs_sink_write_video(zcs_sink *s, const zms_media_source *src, const uint8_t *annexb,
                        size_t len, int keyframe, int64_t pts_ms, int64_t dts_ms)
{
    int vcl = 0;
    int update = 0;
    int n;
    int64_t rel_pts;
    int64_t rel_dts;
    int flags = keyframe ? MOV_AV_FLAG_KEYFREAME : 0;

    (void)pts_ms;
    if (!s || !annexb || len < 4) {
        return -1;
    }
    if (s->format == ZCS_FMT_MP4) {
        if (!s->mov && mp4_open(s, zms_wall_ms()) != 0) {
            return -1;
        }
    } else if (!s->fmp4 && fmp4_open(s, zms_wall_ms()) != 0) {
        return -1;
    }
    if (!s->have_video && sink_add_video(s, src) != 0) {
        return -1;
    }
    if (s->format == ZCS_FMT_FMP4 && !s->armed && !keyframe) {
        return -1;
    }
    if (sink_rotate_if_needed(s, keyframe, (uint32_t)dts_ms)) {
        if (s->format == ZCS_FMT_MP4) {
            if (mp4_open(s, zms_wall_ms()) != 0) {
                return -1;
            }
        } else if (fmp4_open(s, zms_wall_ms()) != 0) {
            return -1;
        }
        if (!s->have_video && sink_add_video(s, src) != 0) {
            return -1;
        }
    }
    if (!s->armed) {
        if (!keyframe) {
            return -1;
        }
        s->armed = 1;
        s->start_dts = (uint32_t)dts_ms;
        s->start_ms = zms_wall_ms();
        s->end_ms = s->start_ms;
        zms_mux_av_timeline_lock_origin(&s->timeline, (uint32_t)dts_ms);
        /* 音频配置通常随首帧已就绪：首帧就把音轨建好，避免 fMP4 init 落盘后再加轨。 */
        (void)sink_add_audio(s, src);
        if (s->format == ZCS_FMT_FMP4) {
            (void)fmp4_ensure_init(s);
        }
    }
    if (ensure_mux(s, len + 65536u) != 0) {
        return -1;
    }
    if (s->vcodec == ZMS_CODEC_H265) {
        n = zms_hevc_config_annexb_to_mp4(&s->hevc, annexb, len, s->mux, s->mux_cap, &vcl,
                                          &update);
    } else {
        n = zms_avc_config_annexb_to_mp4(&s->avc, annexb, len, s->mux, s->mux_cap, &vcl,
                                         &update);
    }
    if (n <= 0) {
        return -1;
    }
    rel_dts = (int64_t)zms_mux_av_timeline_pts(&s->timeline, ZMS_TRACK_VIDEO, (uint32_t)dts_ms);
    rel_pts = rel_dts;
    if (s->format == ZCS_FMT_MP4) {
        if (mov_writer_write(s->mov, s->video_track, s->mux, (size_t)n, rel_pts, rel_dts, flags) !=
            0) {
            return -1;
        }
    } else if (zms_hls_fmp4_write_frame(s->fmp4, s->video_track, s->mux, (size_t)n, rel_pts,
                                        rel_dts,
                                        keyframe ? ZMS_HLS_FMP4_FLAG_KEYFRAME : 0) != 0) {
        return -1;
    }
    s->last_dts = (uint32_t)dts_ms;
    s->end_ms = zms_wall_ms();
    return 0;
}

int zcs_sink_write_audio(zcs_sink *s, const zms_media_source *src, const uint8_t *es, size_t len,
                        int64_t pts_ms, int64_t dts_ms)
{
    const uint8_t *raw = es;
    size_t raw_len = len;
    size_t hdr;
    int64_t rel_dts;

    (void)pts_ms;
    if (!s || !es || len == 0 || !s->armed) {
        return -1;
    }
    if (!s->have_audio) {
        if (sink_add_audio(s, src) != 0) {
            return -1;
        }
        if (s->format == ZCS_FMT_FMP4) {
            (void)fmp4_ensure_init(s);
        }
    }
    if (s->audio_track < 0) {
        return -1;
    }
    hdr = aac_hdr_len(es, len);
    if (hdr) {
        if (len <= hdr) {
            return -1;
        }
        raw = es + hdr;
        raw_len = len - hdr;
    }
    rel_dts = (int64_t)zms_mux_av_timeline_pts(&s->timeline, ZMS_TRACK_AUDIO, (uint32_t)dts_ms);
    if (s->format == ZCS_FMT_MP4) {
        if (mov_writer_write(s->mov, s->audio_track, raw, raw_len, rel_dts, rel_dts, 0) != 0) {
            return -1;
        }
    } else if (zms_hls_fmp4_write_frame(s->fmp4, s->audio_track, raw, raw_len, rel_dts, rel_dts,
                                        0) != 0) {
        return -1;
    }
    return 0;
}

void zcs_sink_close(zcs_sink *s)
{
    if (!s) {
        return;
    }
    if (s->format == ZCS_FMT_MP4) {
        mp4_close(s);
    } else {
        fmp4_close(s);
    }
}

/* ── 启动对账 ───────────────────────────────────────────────────────────── */

typedef int (*zcs_dir_cb)(const char *path, const char *name, int is_dir, void *user);

static int dir_foreach(const char *path, zcs_dir_cb cb, void *user)
{
#if defined(_WIN32)
    char pattern[ZCS_SINK_PATH_MAX];
    intptr_t h;
    struct _finddata_t ent;

    snprintf(pattern, sizeof(pattern), "%s/*", path);
    h = _findfirst(pattern, &ent);
    if (h == -1) {
        return 0;
    }
    do {
        if (strcmp(ent.name, ".") == 0 || strcmp(ent.name, "..") == 0) {
            continue;
        }
        if (cb(path, ent.name, (ent.attrib & _A_SUBDIR) ? 1 : 0, user) != 0) {
            _findclose(h);
            return -1;
        }
    } while (_findnext(h, &ent) == 0);
    _findclose(h);
#else
    DIR *d = opendir(path);
    struct dirent *ent;

    if (!d) {
        return 0;
    }
    while ((ent = readdir(d)) != NULL) {
        struct stat st;
        char full[ZCS_SINK_PATH_MAX];
        int is_dir = 0;

        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
            continue;
        }
        snprintf(full, sizeof(full), "%s/%s", path, ent->d_name);
        if (stat(full, &st) == 0 && S_ISDIR(st.st_mode)) {
            is_dir = 1;
        }
        if (cb(path, ent->d_name, is_dir, user) != 0) {
            closedir(d);
            return -1;
        }
    }
    closedir(d);
#endif
    return 0;
}

typedef struct reconcile_ctx {
    int format;
    int depth;
} reconcile_ctx;

/* path 形如 .../<channel>/<date>，取 channel 段。 */
static void channel_from_path(const char *path, char *out, size_t cap)
{
    const char *end;
    const char *start;

    out[0] = '\0';
    if (!path || !path[0] || cap == 0) {
        return;
    }
    end = strrchr(path, '/'); /* 指向 date 前的 '/'，作为 channel 的右边界（不含） */
    if (!end || end == path) {
        return;
    }
    start = end;
    while (start > path && start[-1] != '/') {
        --start;
    }
    snprintf(out, cap, "%.*s", (int)(end - start), start);
}

static int reconcile_mp4_file(const char *path, const char *name, reconcile_ctx *ctx, zcs_db_object *obj)
{
    char date[32];
    const char *slash;

    if (!ends_with(name, ".mp4") || strstr(name, ".mp4.part")) {
        return 0;
    }
    slash = strrchr(path, '/');
    if (!slash) {
        return 0;
    }
    snprintf(date, sizeof(date), "%s", slash + 1);
    memset(obj, 0, sizeof(*obj));
    snprintf(obj->locator, sizeof(obj->locator), "%s/%s", path, name);
    obj->format = ZCS_FMT_MP4;
    obj->state = ZCS_OBJ_SEALED;
    obj->start_ms = parse_stamp_ms(date, name);
    channel_from_path(path, obj->channel_key, sizeof(obj->channel_key));
    {
        struct stat st;

        if (stat(obj->locator, &st) == 0) {
            obj->end_ms = (uint64_t)st.st_mtime * 1000ull;
            obj->bytes = (uint64_t)st.st_size;
        }
    }
    (void)ctx;
    return obj->bytes > 0 ? 1 : 0;
}

static int reconcile_cb(const char *path, const char *name, int is_dir, void *user)
{
    reconcile_ctx *ctx = (reconcile_ctx *)user;
    char full[ZCS_SINK_PATH_MAX];

    snprintf(full, sizeof(full), "%s/%s", path, name);
    if (is_dir) {
        if (ctx->depth < 4) {
            reconcile_ctx sub = {ctx->format, ctx->depth + 1};

            if (ctx->format == ZCS_FMT_FMP4 && ctx->depth == 2) {
                /* channel/date/session：有 index.m3u8 才登记为一个对象。 */
                char m3u8[ZCS_SINK_PATH_MAX];
                uint64_t bytes = 0;
                int i;

                snprintf(m3u8, sizeof(m3u8), "%s/index.m3u8", full);
                if (file_size(m3u8) > 0) {
                    zcs_db_object obj;
                    char date[32];
                    const char *slash = strrchr(path, '/');

                    memset(&obj, 0, sizeof(obj));
                    snprintf(obj.locator, sizeof(obj.locator), "%s", full);
                    obj.format = ZCS_FMT_FMP4;
                    obj.state = ZCS_OBJ_SEALED;
                    snprintf(date, sizeof(date), "%s", slash ? slash + 1 : "");
                    obj.start_ms = parse_stamp_ms(date, name);
                    channel_from_path(path, obj.channel_key, sizeof(obj.channel_key));
                    for (i = 0; i <= 4096; ++i) {
                        char f[ZCS_SINK_PATH_MAX];

                        snprintf(f, sizeof(f), "%s/%05d.m4s", full, i);
                        if (file_size(f) == 0) {
                            break;
                        }
                        bytes += file_size(f);
                    }
                    {
                        char init[ZCS_SINK_PATH_MAX];

                        snprintf(init, sizeof(init), "%s/init.mp4", full);
                        bytes += file_size(init) + file_size(m3u8);
                    }
                    obj.bytes = bytes;
                    {
                        struct stat st;

                        if (stat(full, &st) == 0) {
                            obj.end_ms = (uint64_t)st.st_mtime * 1000ull;
                        }
                    }
                    if (obj.bytes > 0 && obj.start_ms > 0) {
                        (void)zcs_db_object_upsert(&obj);
                    }
                }
                return 0;
            }
            return dir_foreach(full, reconcile_cb, &sub);
        }
        return 0;
    }
    if (ctx->format == ZCS_FMT_MP4 && ctx->depth == 2) {
        zcs_db_object obj;

        if (strstr(name, ".part")) {
            remove(full);
        } else if (reconcile_mp4_file(path, name, ctx, &obj) == 1) {
            (void)zcs_db_object_upsert(&obj);
        }
    }
    return 0;
}

void zcs_sink_reconcile(const zcs_settings *cfg)
{
    int formats[2] = {ZCS_FMT_MP4, ZCS_FMT_FMP4};
    int i;

    if (!cfg || !zcs_db_is_open()) {
        return;
    }
    for (i = 0; i < 2; ++i) {
        char base[ZCS_SINK_PATH_MAX];
        reconcile_ctx ctx;

        snprintf(base, sizeof(base), "%s/%s", cfg->dir, formats[i] == ZCS_FMT_MP4 ? "mp4" : "fmp4");
        ctx.format = formats[i];
        ctx.depth = 0;
        (void)dir_foreach(base, reconcile_cb, &ctx);
    }
}

static int sink_file_exists(const char *path)
{
    struct stat st;

    return path && stat(path, &st) == 0;
}

static int sink_remove_fmp4_dir(const char *dir)
{
    char f[ZCS_SINK_PATH_MAX];
    int i;

    for (i = 0; i < 8192; ++i) {
        snprintf(f, sizeof(f), "%s/%05d.m4s", dir, i);
        if (remove(f) != 0) {
            break;
        }
    }
    snprintf(f, sizeof(f), "%s/init.mp4", dir);
    remove(f);
    snprintf(f, sizeof(f), "%s/index.m3u8", dir);
    remove(f);
    (void)ZCS_RMDIR(dir);
    return sink_file_exists(dir) ? -1 : 0;
}

void zcs_sink_gc(const zcs_settings *cfg)
{
    zcs_db_object *rows;
    uint64_t now;
    uint64_t retention_ms;
    int cap = 512;
    int i;

    if (!cfg || !zcs_db_is_open() || cfg->retention_days <= 0) {
        return;
    }
    now = zms_wall_ms();
    retention_ms = (uint64_t)cfg->retention_days * 86400000ull;
    rows = (zcs_db_object *)calloc((size_t)cap, sizeof(*rows));
    if (!rows) {
        return;
    }
    for (;;) {
        int n = zcs_db_object_list_state(ZCS_OBJ_SEALED, rows, cap);
        int progressed = 0;

        for (i = 0; i < n; ++i) {
            zcs_db_object *o = &rows[i];
            int done = 0;

            if (o->format != ZCS_FMT_MP4 && o->format != ZCS_FMT_FMP4) {
                continue;
            }
            if (o->end_ms == 0 || o->end_ms + retention_ms > now) {
                continue;
            }
            (void)zcs_db_delete_enqueue(o->locator);
            if (o->format == ZCS_FMT_MP4) {
                if (!sink_file_exists(o->locator) || remove(o->locator) == 0) {
                    done = 1;
                }
            } else if (!sink_file_exists(o->locator) || sink_remove_fmp4_dir(o->locator) == 0) {
                done = 1;
            }
            if (done) {
                (void)zcs_db_object_set_state(o->locator, ZCS_OBJ_DELETED);
                (void)zcs_db_delete_done_by_object(o->id);
                progressed = 1;
                zn_info("[sink] 保留期回收 %s", o->locator);
            }
        }
        if (n <= 0 || !progressed) {
            break;
        }
    }
    free(rows);
}
