/**
 * @file egress_zcs_recorder.c
 * @brief 云存储录制器实现：GOP 队列 -> libmpeg PS -> zcs_writer -> 预分配槽位。
 */
#include "zcs/egress/recorder/egress_zcs_recorder.h"

#include "zcs/egress/recorder/zcs_sink.h"
#include "zcs/egress/recorder/zcs_record_task.h"
#include "zcs/storage/zcs_db.h"
#include "zms/sdk/ps.h"
#include "storage/zcs_clock.h"
#include "storage/zcs_config.h"
#include "storage/zcs_pool.h"
#include "storage/zcs_writer.h"
#include "host/zcs_storage_hook.h"
#include "zms/core/event.h"
#include "zms/core/gop/queue.h"
#include "zms/media/codec/h264/h264_es.h"
#include "zms/media/codec/h264/h264_over_rtmp.h"
#include "zms/media/codec/h265/h265_es.h"
#include "zms/media/codec/param_sets.h"
#include "zms/media/clock.h"
#include "zb/os/sync.h"
#include "zn/platform.h"
#include "zn/poller/poller.h"
#include "zn/util/log.h"
#include "zn/util/timer.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ZCS_REC_TICK_MS 20u
/* 每 tick 最多消费帧数：既跟得上码率，又不长时间占用 poller。 */
#define ZCS_REC_TICK_FRAMES 64u
#define ZCS_PTS_MASK ((INT64_C(1) << 33) - 1)

typedef struct zcs_recorder {
    zms_media_source *src;
    zms_gop_reader *reader;
    zn_timer *timer;
    zn_poller *poller;
    zb_mutex *mu;
    int closing;

    zcs_writer *writer;
    zcs_sink *sink; /* MP4/FMP4 文件容器；PS 为 NULL */
    int format;
    zcs_clock *clock;       /* 视频时钟：槽位索引/封口上报的唯一时间来源 */
    zcs_clock *clock_audio; /* 音频独立时钟，避免与视频 dts 交织互相污染 */
    zms_zm_ps_muxer *ps_mux;
    int video_stream;
    int audio_stream;

    zms_codec_param_sets params;
    uint8_t *au;
    size_t au_cap;
    char stream[ZCS_SLOT_STREAM_MAX];
    uint32_t last_slot_id; /* 已上报封口的槽位号，用于检测切槽并回调 on_record_object */
    uint64_t last_tick_ms; /* 上一个 tick 的单调时间，用于检测 poller 被阻塞 */
    uint64_t last_video_ms; /* 上一次喂到视频帧的单调时间，用于检测源侧断帧 */
    int video_wait_logged;  /* 本轮断帧是否已告警，避免刷屏 */
    uint32_t dbg_last_dts_ms; /* 诊断：上一视频帧 dts，检测入帧 dts 跳变（拉流丢帧） */
    int dbg_have_dts;
    int64_t dbg_prev_utc_ms; /* 诊断：上一次归一化 utc，测算落后墙钟多少 */
    int dbg_anomaly;         /* 诊断：当前是否处于异常帧连续段，用于边沿触发、避免刷屏 */
    int64_t dbg_last_log_ms; /* 诊断：上次异常/恢复日志的墙钟，兼作限流 */
} zcs_recorder;

static struct {
    zcs_settings cfg;
    zcs_pool *pool;
    zb_mutex *mu; /* 保护 pool 懒创建 */
    int enabled;
    uint64_t last_gc_ms; /* 上次保留期回收时刻 */
} g_zs;

/* ── 参数集 ─────────────────────────────────────────────────────────────── */

static void rec_params_store(zcs_recorder *r, const uint8_t *vps, size_t vps_len, const uint8_t *sps,
                             size_t sps_len, const uint8_t *pps, size_t pps_len)
{
    zms_codec_param_sets_clear(&r->params);
    if (vps && vps_len) {
        r->params.vps = (uint8_t *)malloc(vps_len);
        if (r->params.vps) {
            memcpy(r->params.vps, vps, vps_len);
            r->params.vps_len = vps_len;
        }
    }
    if (sps && sps_len) {
        r->params.sps = (uint8_t *)malloc(sps_len);
        if (r->params.sps) {
            memcpy(r->params.sps, sps, sps_len);
            r->params.sps_len = sps_len;
        }
    }
    if (pps && pps_len) {
        r->params.pps = (uint8_t *)malloc(pps_len);
        if (r->params.pps) {
            memcpy(r->params.pps, pps, pps_len);
            r->params.pps_len = pps_len;
        }
    }
}

static void rec_refresh_params(zcs_recorder *r, const zms_gop_slot *slot)
{
    const uint8_t *sps = NULL;
    const uint8_t *pps = NULL;
    const uint8_t *vps = NULL;
    size_t sps_len = 0;
    size_t pps_len = 0;
    size_t vps_len = 0;

    if (slot->codec == ZMS_CODEC_H264) {
        if (zms_h264_annexb_extract_sps_pps(slot->data, slot->len, &sps, &sps_len, &pps,
                                            &pps_len)) {
            rec_params_store(r, NULL, 0, sps, sps_len, pps, pps_len);
        }
    } else if (slot->codec == ZMS_CODEC_H265) {
        if (zms_h265_annexb_extract_vps_sps_pps(slot->data, slot->len, &vps, &vps_len, &sps,
                                                &sps_len, &pps, &pps_len)) {
            rec_params_store(r, vps, vps_len, sps, sps_len, pps, pps_len);
        }
    }
}

/*
 * 从 GOP 队列的视频配置（FLV 风格 avcC/hvcC，全量参数集）补参数集。
 * RTSP 拉流场景下 SPS/PPS 作为独立配置帧上报，关键帧 ES 里不带内联参数集，
 * 只靠 rec_refresh_params 会永远拿不到参数集、PS 里就缺 SPS/PPS 导致回放黑屏。
 * 这里在关键帧缺参数集时，从队列配置兜底提取。
 */
static void rec_refresh_params_from_gop(zcs_recorder *r)
{
    const uint8_t *cfg;
    size_t clen = 0;
    const uint8_t *sps = NULL;
    const uint8_t *pps = NULL;
    size_t sps_len = 0;
    size_t pps_len = 0;

    if (!r->src || !r->src->gop_queue) {
        return;
    }
    cfg = zms_gop_queue_video_config(r->src->gop_queue, &clen);
    if (!cfg || clen < 2) {
        return;
    }
    if (r->src->video.codec == ZMS_CODEC_H264) {
        if (zms_rtmp_avc_extract_sps_pps(cfg, clen, &sps, &sps_len, &pps, &pps_len)) {
            rec_params_store(r, NULL, 0, sps, sps_len, pps, pps_len);
        }
    }
    /* H265 由 rec_refresh_params 内联提取即可；此处只补 H264 拉流常见缺口。 */
}

static int rec_reserve_au(zcs_recorder *r, size_t need)
{
    uint8_t *p;

    if (r->au_cap >= need) {
        return 0;
    }
    p = (uint8_t *)realloc(r->au, need);
    if (!p) {
        return -1;
    }
    r->au = p;
    r->au_cap = need;
    return 0;
}

/**
 * 关键帧前补齐参数集：GB28181/PS 下游要能随时从 GOP 头解起。
 * 非关键帧直接返回原始 ES（不引入额外拷贝）。
 */
static const uint8_t *rec_prepare_video(zcs_recorder *r, const zms_gop_slot *slot, size_t *out_len)
{
    size_t need;

    *out_len = slot->len;
    if (!slot->keyframe || !slot->data || slot->len == 0) {
        return slot->data;
    }
    rec_refresh_params(r, slot);
    if (slot->codec == ZMS_CODEC_H264) {
        size_t n = 0;

        if (!r->params.sps || !r->params.pps) {
            /* 关键帧未内联参数集（RTSP 拉流常见）：从 GOP 队列配置兜底补一次。 */
            rec_refresh_params_from_gop(r);
        }
        if (!r->params.sps || !r->params.pps) {
            return slot->data;
        }
        need = slot->len + r->params.sps_len + r->params.pps_len + 64;
        if (rec_reserve_au(r, need) != 0) {
            return slot->data;
        }
        if (zms_h264_annexb_prepend_sps_pps(r->params.sps, r->params.sps_len, r->params.pps,
                                            r->params.pps_len, slot->data, slot->len, r->au,
                                            r->au_cap, &n) == ZN_OK &&
            n > 0) {
            *out_len = n;
            return r->au;
        }
        return slot->data;
    }
    if (slot->codec == ZMS_CODEC_H265) {
        size_t n = 0;
        int have = r->params.vps && r->params.vps_len && r->params.sps && r->params.sps_len &&
                   r->params.pps && r->params.pps_len;

        need = slot->len + r->params.vps_len + r->params.sps_len + r->params.pps_len + 64;
        if (rec_reserve_au(r, need) != 0) {
            return slot->data;
        }
        if (zms_h265_annexb_build_rtp_au(r->params.vps, r->params.vps_len, r->params.sps,
                                         r->params.sps_len, r->params.pps, r->params.pps_len,
                                         slot->data, slot->len, have, r->au, r->au_cap, &n) ==
                ZN_OK &&
            n > 0) {
            *out_len = n;
            return r->au;
        }
        return slot->data;
    }
    return slot->data;
}

/* ── PS 写回调 -> 槽位写入器 ─────────────────────────────────────────────── */

static int rec_ps_write(void *user, int stream_id, const uint8_t *ps, size_t len)
{
    zcs_recorder *r = (zcs_recorder *)user;

    (void)stream_id;
    if (!r || !r->writer || !ps || len == 0) {
        return -1;
    }
    if (zcs_writer_push(r->writer, ps, len, zn_monotonic_ms()) != 0) {
        return -1;
    }
    return (int)len;
}

/* ── 喂帧 ───────────────────────────────────────────────────────────────── */

/* PS 复用器按实际到达的码流创建：推流刚开始时源还没有视频信息。 */
static int rec_ensure_muxer(zcs_recorder *r, zms_codec_id codec)
{
    if (r->ps_mux) {
        return 0;
    }
    r->ps_mux = zms_zm_ps_muxer_create(&(zms_zm_ps_muxer_opts){rec_ps_write, r});
    if (!r->ps_mux) {
        return -1;
    }
    r->video_stream = zms_zm_ps_muxer_add_video(r->ps_mux, codec);
    if (r->video_stream <= 0) {
        zms_zm_ps_muxer_destroy(r->ps_mux);
        r->ps_mux = NULL;
        return -1;
    }
    if (r->src && r->src->has_audio) {
        r->audio_stream = zms_zm_ps_muxer_add_audio(r->ps_mux, r->src->audio.codec);
    }
    return 0;
}

static void rec_feed(zcs_recorder *r, const zms_gop_slot *slot)
{
    zcs_clock_out co;
    uint32_t dts;
    uint32_t pts;
    int64_t dts90;
    int64_t pts90;
    int key;

    if (!slot->data || slot->len == 0) {
        return;
    }
    if (slot->config_frame) {
        /* 参数集单独一帧：只在关键帧处补齐，不单独落盘 */
        if (slot->track == ZMS_TRACK_VIDEO) {
            rec_refresh_params(r, slot);
        }
        return;
    }

    dts = slot->dts_ms;
    pts = slot->pts_ms ? slot->pts_ms : dts;
    /*
     * 视频与音频的 dts_ms 是两条各自从 0 起算、彼此独立的时基。共用一个归一化
     * 时钟时，交织输入的相邻两次差值会变成"跨轨差"，被判成断流并强行推进，
     * 录像时间轴（索引 utc、片段时长、上报时间）会成倍膨胀。
     * 因此按轨各持一个时钟。两个时钟都在首帧锚定到墙钟（绝对 utc_ms），
     * 天然共处同一时基，无需任何跨轨偏移。
     */
    if (slot->track == ZMS_TRACK_AUDIO) {
        zcs_clock_input(r->clock_audio, (int64_t)dts * 90, (int64_t)zms_wall_ms(), 0, &co);
    } else {
        zcs_clock_input(r->clock, (int64_t)dts * 90, (int64_t)zms_wall_ms(), 0, &co);
    }
    if (!co.valid) {
        return;
    }
    /* 存储索引存 64 位归一化时间；写进 PES 的必须是 33 位（PS 规范） */
    dts90 = co.pts_90k;
    pts90 = dts90 + (int64_t)(pts - dts) * 90;
    if (pts90 < dts90) {
        pts90 = dts90;
    }

    if (slot->track == ZMS_TRACK_VIDEO) {
        size_t au_len = 0;
        const uint8_t *au;

        au = rec_prepare_video(r, slot, &au_len);
        if (!au || au_len == 0) {
            return;
        }
        key = slot->keyframe;
        r->last_video_ms = zn_monotonic_ms();
        r->video_wait_logged = 0;
        /* 诊断：入帧视频 dts 跳变 / 时间戳冻结 / 归一化时钟漂移。
         * 边沿触发 + 1s 限流：异常连续段只记“开始/恢复”各一次，避免源端 dts
         * 冻结（每帧 dts 不变、disc=1）时逐帧刷屏。 */
        {
            int64_t w = (int64_t)zms_wall_ms();
            int64_t lag = r->dbg_have_dts ? (w - r->dbg_prev_utc_ms) : 0;
            int32_t dd = r->dbg_have_dts ? (int32_t)((uint32_t)dts - r->dbg_last_dts_ms) : 0;
            int anomaly = r->dbg_have_dts &&
                          (dd > 1000 || dd < -100 || co.discontinuity || lag > 3000);

            if (anomaly != r->dbg_anomaly) {
                if (r->dbg_last_log_ms == 0 || w - r->dbg_last_log_ms >= 1000) {
                    if (anomaly) {
                        zn_warn("[zs] rec 视频时间戳异常开始 dts=%u jump=%dms lag=%lldms disc=%d "
                                "（后续同类帧静默，恢复时再记一条）",
                                (unsigned)dts, (int)dd, (long long)lag, co.discontinuity);
                    } else {
                        zn_info("[zs] rec 视频时间戳恢复正常 dts=%u lag=%lldms", (unsigned)dts,
                                (long long)lag);
                    }
                    r->dbg_last_log_ms = w;
                }
                r->dbg_anomaly = anomaly;
            }
            r->dbg_last_dts_ms = (uint32_t)dts;
            r->dbg_have_dts = 1;
            r->dbg_prev_utc_ms = co.utc_ms;
        }
        if (r->sink) {
            (void)zcs_sink_write_video(r->sink, r->src, au, au_len, key, pts, dts);
            return;
        }
        if (rec_ensure_muxer(r, slot->codec) != 0) {
            return;
        }
        zcs_writer_begin_frame(r->writer, key, co.pts_90k, co.utc_ms, zn_monotonic_ms());
        (void)zms_zm_ps_muxer_input_video(r->ps_mux, r->video_stream, au, au_len, key,
                                          pts90 & ZCS_PTS_MASK, dts90 & ZCS_PTS_MASK);
    } else if (slot->track == ZMS_TRACK_AUDIO) {
        if (r->sink) {
            (void)zcs_sink_write_audio(r->sink, r->src, slot->data, slot->len, pts, dts);
            return;
        }
        if (!r->ps_mux || r->audio_stream <= 0) {
            return; /* 视频还没到，PS 复用器未建立；丢弃早期音频 */
        }
        (void)zms_zm_ps_muxer_input_audio(r->ps_mux, r->audio_stream, slot->data, slot->len,
                                          pts90 & ZCS_PTS_MASK);
    }
}

/* 保留期回收：每分钟最多一次（跨通道共用，放在录制 tick 里顺带做）。 */
static void zcs_gc_tick(void)
{
    uint64_t now = zn_monotonic_ms();

    if (g_zs.last_gc_ms != 0 && now < g_zs.last_gc_ms + 60000u) {
        return;
    }
    g_zs.last_gc_ms = now;
    if (g_zs.pool) {
        uint32_t n = zcs_pool_expire(g_zs.pool, zms_wall_ms());

        if (n > 0) {
            zn_info("[zs] 已回收过期槽位 %u 个", n);
            zcs_record_task_db_sync();
        }
        zcs_sink_gc(&g_zs.cfg);
    }
}

/* 槽位封口上报：查池内该槽位的段信息 + 文件有效字节，回调 on_record_object。
 * 切槽与停止（收尾）时调用，平台据此登记 zws_cloud_record。槽位号已不存在则跳过。 */
static void rec_report_sealed(uint32_t slot_id)
{
    zcs_pool *pool = zcs_recorder_pool();
    zcs_pool_info info;
    zcs_slot *s;
    uint64_t bytes = 0;

    if (slot_id == 0 || !pool || !g_zs.cfg.enable) {
        return;
    }
    if (zcs_pool_get_info_by_id(pool, slot_id, &info) != 0 || info.seg_end_ms == 0) {
        return;
    }
    s = zcs_pool_open_slot(pool, slot_id);
    if (s) {
        uint64_t off = zcs_slot_write_offset(s);
        uint64_t start = zcs_slot_data_start(s);

        bytes = off > start ? off - start : 0;
        zcs_slot_close(s);
    }
    {
        char locator[32];
        zcs_db_object obj;

        snprintf(locator, sizeof(locator), "slot:%u", slot_id);
        memset(&obj, 0, sizeof(obj));
        snprintf(obj.channel_key, sizeof(obj.channel_key), "%s", info.stream);
        obj.format = ZCS_FMT_PS;
        snprintf(obj.locator, sizeof(obj.locator), "%s", locator);
        obj.slot_id = (int64_t)slot_id;
        obj.start_ms = info.seg_start_ms;
        obj.end_ms = info.seg_end_ms;
        obj.bytes = bytes;
        obj.state = ZCS_OBJ_SEALED;
        (void)zcs_db_object_upsert(&obj);
        zcs_storage_hook_on_record_object(info.stream, 1, locator, (int64_t)info.seg_start_ms,
                                         (int64_t)info.seg_end_ms, (int64_t)bytes, 2);
    }
}

static void rec_pump(zcs_recorder *r)
{
    zms_gop_slot slot;
    unsigned n;
    uint32_t cur_slot;

    if (!r->reader || (!r->writer && !r->sink)) {
        return;
    }
    for (n = 0; n < ZCS_REC_TICK_FRAMES && zms_gop_reader_read_muxed(r->reader, &slot, 0) > 0; ++n) {
        rec_feed(r, &slot);
    }
    /* 诊断：pump 每 tick 都在跑但已经很长时间没有视频帧送进来 —— 源侧（拉流上游）
     * 断帧，不是本进程卡顿。和 tick 阻塞日志配合即可区分"源断 vs zcs 自身卡"。 */
    if (r->last_video_ms != 0 && !r->video_wait_logged) {
        uint64_t now = zn_monotonic_ms();

        if (now > r->last_video_ms && now - r->last_video_ms > 2000u) {
            zn_warn("[zs] 源侧断帧 %llums（上游无视频帧到达）",
                    (unsigned long long)(now - r->last_video_ms));
            r->video_wait_logged = 1;
        }
    }
    if (r->writer) {
        (void)zcs_writer_tick(r->writer, zn_monotonic_ms());
        /* 切槽检测：当前槽位号变了，说明上一个槽位已封口 -> 回调 on_record_object 登记。 */
        cur_slot = zcs_writer_slot_id(r->writer);
        if (r->last_slot_id != 0 && cur_slot != r->last_slot_id) {
            rec_report_sealed(r->last_slot_id);
        }
        r->last_slot_id = cur_slot;
    }
    zcs_gc_tick();
}

static void rec_tick_cb(void *user)
{
    zcs_recorder *r = (zcs_recorder *)user;

    if (!r || !r->mu) {
        return;
    }
    zb_mutex_lock(r->mu);
    if (!r->closing) {
        /* 诊断：录制 tick 本应每 ZCS_REC_TICK_MS(20ms) 跑一次。若被明显拖长，说明
         * 录制所处的 poller(main_poller) 被阻塞（回放读盘/源 teardown 等同 poller 任务），
         * 这会饿死拉流 ingest，让归一化时钟落后墙钟后被强制重锚 → 触发断流封口。 */
        {
            uint64_t now = zn_monotonic_ms();

            if (r->last_tick_ms != 0 && now > r->last_tick_ms &&
                now - r->last_tick_ms > 300u) {
                zn_warn("[zs] 录制 tick 被阻塞 %llums（poller 忙）",
                        (unsigned long long)(now - r->last_tick_ms));
            }
            r->last_tick_ms = now;
        }
        rec_pump(r);
    }
    zb_mutex_unlock(r->mu);
}

/* ── 槽位池 ─────────────────────────────────────────────────────────────── */

static zcs_pool *zcs_pool_get(void)
{
    zcs_pool *p;

    if (!g_zs.mu) {
        return NULL;
    }
    zb_mutex_lock(g_zs.mu);
    if (!g_zs.pool && g_zs.cfg.dir[0]) {
        zcs_pool_opts o;

        zcs_pool_opts_from_config(&o, &g_zs.cfg);
        g_zs.pool = zcs_pool_open(&o);
        if (!g_zs.pool) {
            zn_error("[zs] 槽位池打开失败 dir=%s", g_zs.cfg.dir);
        } else {
            zn_info("[zs] 槽位池就绪 dir=%s capacity=%lluGB slots=%u retention=%ud",
                    g_zs.cfg.dir, (unsigned long long)g_zs.cfg.capacity_gb,
                    zcs_pool_max_slots(g_zs.pool), g_zs.cfg.retention_days);
        }
    }
    p = g_zs.pool;
    zb_mutex_unlock(g_zs.mu);
    return p;
}

/* ── 生命周期 ───────────────────────────────────────────────────────────── */

zn_err_t zcs_recorder_start_ex(zms_media_source *src, const char *channel_key, int format)
{
    zcs_recorder *r;
    zcs_pool *pool;
    zcs_writer_opts wo;
    zn_poller *pol;
    const char *key;

    if (!src || !src->gop_queue || !g_zs.enabled) {
        return ZN_ERR_INVALID;
    }
    if (src->recorder) {
        return ZN_OK;
    }
    if (format != ZCS_FMT_MP4 && format != ZCS_FMT_FMP4) {
        format = ZCS_FMT_PS;
    }
    pool = zcs_pool_get(); /* PS 需要槽位池；MP4/fMP4 也用它做保留期/统计 */
    if (!pool) {
        return ZN_ERR_STATE;
    }
    pol = zms_media_events_poller();
    if (!pol) {
        return ZN_ERR_STATE;
    }

    r = (zcs_recorder *)calloc(1, sizeof(*r));
    if (!r) {
        return ZN_ERR_NOMEM;
    }
    r->src = src;
    r->poller = pol;
    r->format = format;
    r->mu = zb_mutex_create(0);
    r->clock = zcs_clock_create(NULL);
    r->clock_audio = zcs_clock_create(NULL);
    zms_codec_param_sets_init(&r->params);
    /* 槽位头里存 channel_key（业务主键）作为回放检索键；缺省回落到 app/stream。 */
    key = (channel_key && channel_key[0]) ? channel_key : NULL;
    if (key) {
        snprintf(r->stream, sizeof(r->stream), "%s", key);
    } else {
        snprintf(r->stream, sizeof(r->stream), "%s/%s", src->app[0] ? src->app : "live",
                 src->stream);
    }

    if (!r->mu || !r->clock || !r->clock_audio) {
        goto fail;
    }

    if (r->format == ZCS_FMT_PS) {
        memset(&wo, 0, sizeof(wo));
        wo.pool = pool;
        wo.channel_id = 0;
        wo.stream = r->stream;
        zcs_writer_opts_from_config(&wo, &g_zs.cfg, pool, 0, r->stream);
        r->writer = zcs_writer_create(&wo);
        if (!r->writer) {
            goto fail;
        }
    } else {
        r->sink = zcs_sink_create(r->format, &g_zs.cfg, r->stream);
        if (!r->sink) {
            goto fail;
        }
    }

    r->reader = zms_gop_reader_attach(src->gop_queue);
    if (!r->reader) {
        goto fail;
    }
    zms_gop_reader_seek_live_key(r->reader);

    src->recorder = r;
    src->recorder_stop = zcs_recorder_stop;
    r->timer = zn_timer_start(pol, ZCS_REC_TICK_MS, 1, rec_tick_cb, r);
    if (!r->timer) {
        src->recorder = NULL;
        src->recorder_stop = NULL;
        goto fail;
    }
    zn_info("[zs] 云存储录制已启动 %s format=%d", r->stream, r->format);
    return ZN_OK;

fail:
    if (r->reader) {
        zms_gop_reader_detach(r->reader);
    }
    if (r->writer) {
        zcs_writer_destroy(r->writer);
    }
    if (r->sink) {
        zcs_sink_destroy(r->sink);
    }
    if (r->ps_mux) {
        zms_zm_ps_muxer_destroy(r->ps_mux);
    }
    if (r->clock) {
        zcs_clock_destroy(r->clock);
    }
    if (r->clock_audio) {
        zcs_clock_destroy(r->clock_audio);
    }
    zms_codec_param_sets_clear(&r->params);
    if (r->mu) {
        zb_mutex_destroy(r->mu);
    }
    free(r->au);
    free(r);
    return ZN_ERR_STATE;
}

zn_err_t zcs_recorder_start(zms_media_source *src, const char *channel_key)
{
    return zcs_recorder_start_ex(src, channel_key, ZCS_FMT_PS);
}

void zcs_recorder_stop(zms_media_source *src)
{
    zcs_recorder *r;
    zms_media_source *s;

    if (!src) {
        return;
    }
    r = (zcs_recorder *)src->recorder;
    if (!r) {
        return;
    }
    s = r->src;
    if (r->timer) {
        zn_timer_stop(r->timer);
        r->timer = NULL;
    }
    if (r->mu) {
        zb_mutex_lock(r->mu);
        r->closing = 1;
        if (r->reader) {
            zms_gop_reader_detach(r->reader);
            r->reader = NULL;
        }
        if (s && s->recorder == r) {
            s->recorder = NULL;
            s->recorder_stop = NULL;
        }
        zb_mutex_unlock(r->mu);
        zb_mutex_destroy(r->mu);
        r->mu = NULL;
    }
    /* 收尾：刷盘 + 封口。放在锁外，避免长时间占用录制线程。 */
    if (r->writer) {
        zcs_writer_close(r->writer);
        zcs_writer_destroy(r->writer);
        r->writer = NULL;
    }
    if (r->sink) {
        zcs_sink_destroy(r->sink); /* 内部 close 并登记对象 */
        r->sink = NULL;
    }
    /* 收尾封口后上报最后一个槽位（切槽回调只在运行期触发，末段要单独发）。 */
    rec_report_sealed(r->last_slot_id);
    if (r->ps_mux) {
        zms_zm_ps_muxer_destroy(r->ps_mux);
        r->ps_mux = NULL;
    }
    if (r->clock) {
        zcs_clock_destroy(r->clock);
        r->clock = NULL;
    }
    if (r->clock_audio) {
        zcs_clock_destroy(r->clock_audio);
        r->clock_audio = NULL;
    }
    zms_codec_param_sets_clear(&r->params);
    free(r->au);
    zn_info("[zs] 云存储录制已停止");
    free(r);
}

/* ── 配置与查询 ─────────────────────────────────────────────────────────── */

void zcs_recorder_configure(const zcs_settings *cfg)
{
    if (!cfg) {
        return;
    }
    g_zs.cfg = *cfg;
    zn_info("[zs] configure enable=%d dir=%s", cfg->enable, cfg->dir);
    if (!g_zs.mu) {
        g_zs.mu = zb_mutex_create(0);
    }
    g_zs.enabled = cfg->enable ? 1 : 0;
    if (g_zs.enabled) {
        zn_info("[zs] 云存储已启用 dir=%s capacity=%lluGB retention=%dd", cfg->dir,
                (unsigned long long)cfg->capacity_gb, cfg->retention_days);
        /* 启动即打开池：扫描目录、恢复上次未封口的槽位、按保留期回收，
         * 不必等到第一路录制才开始自愈。 */
        (void)zcs_pool_get();
    }
}

int zcs_recorder_enabled(void)
{
    return g_zs.enabled;
}

void zcs_recorder_stats(uint32_t *slots, uint32_t *free_slots, uint64_t *used_bytes,
                           uint64_t *capacity)
{
    zcs_pool *p = g_zs.pool;

    if (slots) {
        *slots = p ? zcs_pool_count(p) : 0;
    }
    if (free_slots) {
        *free_slots = p ? zcs_pool_free_count(p) : 0;
    }
    if (used_bytes) {
        *used_bytes = p ? zcs_pool_used_bytes(p) : 0;
    }
    if (capacity) {
        *capacity = p ? zcs_pool_capacity_bytes(p) : 0;
    }
}

zcs_pool *zcs_recorder_pool(void)
{
    return g_zs.pool;
}

const zcs_settings *zcs_recorder_config(void)
{
    return &g_zs.cfg;
}
