/**
 * @file zcs_writer.c
 * @brief 单通道写入器实现。
 */
#include "storage/zcs_writer.h"

#include "zn/util/log.h"

#include <stdlib.h>
#include <string.h>

#define ZCS_WRITER_FLUSH_BYTES_DEF (512u * 1024u)
#define ZCS_WRITER_FLUSH_MS_DEF 1000u
#define ZCS_WRITER_SLOT_MAX_MS_DEF (15u * 60u * 1000u)
#define ZCS_WRITER_SEAL_MARGIN_DEF (4u * 1024u * 1024u)
#define ZCS_WRITER_GAP_SEAL_MS_DEF 5000u

struct zcs_writer {
    zcs_pool *pool;
    uint32_t channel_id;
    char stream[ZCS_SLOT_STREAM_MAX];
    uint32_t flush_bytes;
    uint32_t flush_ms;
    uint32_t slot_max_ms;
    uint64_t seal_margin;
    uint32_t gap_seal_ms;

    uint8_t *buf;
    uint32_t buf_used;

    zcs_pool_lease lease;
    uint64_t slot_start_ms;
    uint64_t last_flush_ms;

    int pending_key;
    int64_t pending_pts;
    int64_t pending_utc;

    /* 当前槽位已写入的最后一帧的归一化 UTC。索引只记关键帧，切槽又在关键帧发生，
     * 若不单独记它，封口后 seg_end 会停在最后一个关键帧，最后一个 GOP 的尾巴
     * 落不进 [seg_start, seg_end]，相邻段之间就出现一个 ≈GOP 长度的空洞。 */
    uint64_t last_frame_utc_ms;

    int stalled; /* 当前槽位写满且不在关键帧边界：丢弃直到下一个关键帧 */
    uint32_t rotations;
    uint64_t total_bytes;
};

zcs_writer *zcs_writer_create(const zcs_writer_opts *opts)
{
    zcs_writer *w;
    uint32_t flush_bytes;

    if (!opts || !opts->pool || !opts->stream || !opts->stream[0]) {
        return NULL;
    }
    flush_bytes = opts->flush_bytes ? opts->flush_bytes : ZCS_WRITER_FLUSH_BYTES_DEF;
    w = (zcs_writer *)calloc(1, sizeof(*w));
    if (!w) {
        return NULL;
    }
    w->buf = (uint8_t *)malloc(flush_bytes);
    if (!w->buf) {
        free(w);
        return NULL;
    }
    w->pool = opts->pool;
    w->channel_id = opts->channel_id;
    strncpy(w->stream, opts->stream, sizeof(w->stream) - 1u);
    w->flush_bytes = flush_bytes;
    w->flush_ms = opts->flush_ms ? opts->flush_ms : ZCS_WRITER_FLUSH_MS_DEF;
    w->slot_max_ms = opts->slot_max_ms ? opts->slot_max_ms : ZCS_WRITER_SLOT_MAX_MS_DEF;
    w->seal_margin = opts->slot_seal_margin ? opts->slot_seal_margin : ZCS_WRITER_SEAL_MARGIN_DEF;
    w->gap_seal_ms = opts->gap_seal_ms ? opts->gap_seal_ms : ZCS_WRITER_GAP_SEAL_MS_DEF;
    return w;
}

void zcs_writer_destroy(zcs_writer *w)
{
    if (!w) {
        return;
    }
    zcs_writer_close(w);
    free(w->buf);
    free(w);
}

/* 把缓冲刷进当前槽位并同步池元数据。 */
static int zcs_writer_flush_buf(zcs_writer *w, uint64_t now_ms)
{
    if (!w->lease.slot) {
        w->buf_used = 0;
        return 0;
    }
    if (w->buf_used > 0) {
        if (zcs_slot_append(w->lease.slot, w->buf, w->buf_used) != 0) {
            w->buf_used = 0;
            return -1;
        }
        w->buf_used = 0;
    }
    (void)zcs_pool_sync(w->pool, &w->lease);
    w->last_flush_ms = now_ms;
    return 0;
}

/* 封口并归还当前槽位（不申请新槽位）。 */
static void zcs_writer_seal_current(zcs_writer *w, uint64_t now_ms)
{
    if (!w->lease.slot) {
        w->stalled = 0;
        return;
    }
    (void)zcs_writer_flush_buf(w, now_ms);
    /* 段尾推进到真实末帧：切槽点是关键帧，索引里的最后一条只是上一槽的
     * 最后一个关键帧，中间那截 GOP 尾部已写进数据区却不属于任何段。 */
    if (w->last_frame_utc_ms > 0) {
        (void)zcs_slot_set_segment_end(w->lease.slot, w->last_frame_utc_ms);
    }
    (void)zcs_pool_release(w->pool, &w->lease);
    w->slot_start_ms = 0;
    w->last_frame_utc_ms = 0; /* 新槽从头计 */
    w->stalled = 0;
}

/* 封口当前槽位并申请新槽位。 */
static int zcs_writer_rotate(zcs_writer *w, uint64_t now_ms)
{
    zcs_writer_seal_current(w, now_ms);
    if (zcs_pool_acquire(w->pool, w->channel_id, w->stream, now_ms, &w->lease) != 0) {
        return -1;
    }
    w->slot_start_ms = now_ms;
    w->last_flush_ms = now_ms;
    w->rotations++;
    return 0;
}

static int zcs_writer_need_rotate(const zcs_writer *w, uint64_t now_ms)
{
    uint64_t remaining;

    if (!w->lease.slot) {
        return 1;
    }
    if (w->slot_max_ms > 0 && now_ms > w->slot_start_ms + w->slot_max_ms) {
        return 1;
    }
    remaining = zcs_slot_remaining(w->lease.slot);
    if (remaining <= w->seal_margin + (uint64_t)w->buf_used) {
        return 1;
    }
    return 0;
}

void zcs_writer_begin_frame(zcs_writer *w, int keyframe, int64_t pts_90k, int64_t utc_ms,
                           uint64_t now_ms)
{
    if (!w) {
        return;
    }
    /* 断流恢复 / 时间大跳变：相邻帧 utc 跳变超过阈值 → 先把旧槽封口（只封不开），
     * 之后走“无槽位”分支，等下一个关键帧另开新槽。避免一个槽横跨很长的空洞、
     * 时间轴假长而实际数据稀疏（回放“只播 1 秒”）。 */
    if (w->lease.slot && w->last_frame_utc_ms > 0 && utc_ms > 0 &&
        (uint64_t)utc_ms > w->last_frame_utc_ms + (uint64_t)w->gap_seal_ms) {
        uint64_t jump = (uint64_t)utc_ms - w->last_frame_utc_ms;

        /* 诊断：定位“段被频繁切短”到底是真空洞还是归一化时钟重锚（对齐墙钟）。
         * utc 会被 zcs_clock 在断流/回跳/落后墙钟时强行前推到墙钟，跳变 ≈ 空洞时长，
         * 因此这里打印跳变大小、两侧 utc、以及本次是否落在关键帧，便于判断。 */
        zn_info("[zs] 断流封口 slot=%u jump=%llums last_utc=%llu now_utc=%lld key=%d", w->lease.id,
                (unsigned long long)jump, (unsigned long long)w->last_frame_utc_ms,
                (long long)utc_ms, keyframe);
        zcs_writer_seal_current(w, now_ms);
    }
    if (!w->lease.slot) {
        /* 还没开槽：只有关键帧能开，否则整帧丢弃 */
        if (!keyframe) {
            w->pending_key = 0;
            return;
        }
        (void)zcs_writer_rotate(w, now_ms);
    } else if (keyframe && zcs_writer_need_rotate(w, now_ms)) {
        (void)zcs_writer_rotate(w, now_ms);
    }
    if (!w->lease.slot) {
        w->pending_key = 0;
        return;
    }
    w->pending_key = keyframe ? 1 : 0;
    w->pending_pts = pts_90k;
    w->pending_utc = utc_ms;
    /* 本帧已落到当前槽位（切槽已在上面的 rotate 完成，不会误记到旧槽）。 */
    if (utc_ms > 0 && (uint64_t)utc_ms > w->last_frame_utc_ms) {
        w->last_frame_utc_ms = (uint64_t)utc_ms;
    }
}

int zcs_writer_push(zcs_writer *w, const void *ps, size_t len, uint64_t now_ms)
{
    uint64_t off;

    if (!w || (!ps && len)) {
        return -1;
    }
    if (len == 0) {
        return 0;
    }
    if (!w->lease.slot || w->stalled) {
        w->pending_key = 0;
        return 0; /* 等待关键帧或等待下一个槽位，本包丢弃 */
    }

    /* 大包（超过整个缓冲）直接写，避免额外一次拷贝 */
    if (len > w->flush_bytes) {
        if (zcs_writer_flush_buf(w, now_ms) != 0) {
            return -1;
        }
        if (w->pending_key) {
            off = zcs_slot_write_offset(w->lease.slot) + w->buf_used;
            (void)zcs_slot_add_keyframe(w->lease.slot, (uint64_t)w->pending_utc, w->pending_pts, off,
                                       0);
            w->pending_key = 0;
        }
        if (zcs_slot_append(w->lease.slot, ps, len) != 0) {
            w->stalled = 1;
            return -1;
        }
        w->total_bytes += len;
        return 0;
    }

    if ((size_t)w->buf_used + len > (size_t)w->flush_bytes) {
        if (zcs_writer_flush_buf(w, now_ms) != 0) {
            return -1;
        }
    }
    if (w->pending_key) {
        off = zcs_slot_write_offset(w->lease.slot) + w->buf_used;
        (void)zcs_slot_add_keyframe(w->lease.slot, (uint64_t)w->pending_utc, w->pending_pts, off, 0);
        w->pending_key = 0;
    }
    memcpy(w->buf + w->buf_used, ps, len);
    w->buf_used += (uint32_t)len;
    w->total_bytes += len;
    if (w->buf_used >= w->flush_bytes) {
        if (zcs_writer_flush_buf(w, now_ms) != 0) {
            return -1;
        }
    }
    return 0;
}

int zcs_writer_tick(zcs_writer *w, uint64_t now_ms)
{
    if (!w || !w->lease.slot) {
        return 0;
    }
    if (w->buf_used == 0) {
        return 0;
    }
    if (now_ms < w->last_flush_ms + w->flush_ms) {
        return 0;
    }
    return zcs_writer_flush_buf(w, now_ms);
}

int zcs_writer_flush(zcs_writer *w, uint64_t now_ms)
{
    if (!w) {
        return -1;
    }
    return zcs_writer_flush_buf(w, now_ms);
}

void zcs_writer_close(zcs_writer *w)
{
    if (!w) {
        return;
    }
    if (w->lease.slot) {
        (void)zcs_writer_flush_buf(w, w->last_flush_ms);
        if (w->last_frame_utc_ms > 0) {
            (void)zcs_slot_set_segment_end(w->lease.slot, w->last_frame_utc_ms);
        }
        (void)zcs_pool_release(w->pool, &w->lease);
        w->slot_start_ms = 0;
    }
    w->buf_used = 0;
    w->pending_key = 0;
}

uint32_t zcs_writer_slot_id(const zcs_writer *w)
{
    return (w && w->lease.slot) ? w->lease.id : 0u;
}

uint32_t zcs_writer_rotations(const zcs_writer *w)
{
    return w ? w->rotations : 0u;
}

uint64_t zcs_writer_bytes(const zcs_writer *w)
{
    return w ? w->total_bytes : 0;
}

int zcs_writer_active(const zcs_writer *w)
{
    return (w && w->lease.slot) ? 1 : 0;
}
