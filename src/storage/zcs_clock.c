/**
 * @file zcs_clock.c
 * @brief 时间戳归一化实现。
 */
#include "storage/zcs_clock.h"

#include <stdlib.h>
#include <string.h>

#define ZCS_CLOCK_TS_HZ INT64_C(90)
#define ZCS_PTS_WRAP (INT64_C(1) << 33)
#define ZCS_PTS_HALF (INT64_C(1) << 32)
#define ZCS_PTS_MASK (ZCS_PTS_WRAP - 1)
#define ZCS_DEFAULT_FRAME_MS 40u
/* 平滑追钟参数：媒体时钟比墙钟略慢时，每帧最多额外推进 MAX_EXTRA，把 utc 逐步
 * 拉回墙钟附近，避免旧逻辑“落后攒够就一跳”造成的秒级 PES 空洞。 */
#define ZCS_CLOCK_LAG_TOL_MS 200  /* 允许媒体落后墙钟的常驻容差 */
#define ZCS_CLOCK_MAX_EXTRA_MS 20 /* 单帧最多额外推进，防止追赶时出现大跳变 */

struct zcs_clock {
    uint32_t gap_ms;
    uint32_t resync_ms;
    int64_t last_raw;
    int64_t out_pts;
    int64_t utc_ms;
    uint32_t disc_count;
    int anchored;
};

static const zcs_clock_cfg zcs_clock_defaults = {2000u, 3000u};

/** 按 33 位回绕展开差值：结果在 [-2^32, 2^32)。 */
static int64_t zcs_wrap_delta(int64_t raw, int64_t last)
{
    int64_t d = (raw - last) % ZCS_PTS_WRAP;

    if (d < 0) {
        d += ZCS_PTS_WRAP;
    }
    if (d >= ZCS_PTS_HALF) {
        d -= ZCS_PTS_WRAP;
    }
    return d;
}

zcs_clock *zcs_clock_create(const zcs_clock_cfg *cfg)
{
    zcs_clock *c = (zcs_clock *)calloc(1, sizeof(*c));

    if (!c) {
        return NULL;
    }
    c->gap_ms = (cfg && cfg->gap_ms) ? cfg->gap_ms : zcs_clock_defaults.gap_ms;
    c->resync_ms = (cfg && cfg->resync_ms) ? cfg->resync_ms : zcs_clock_defaults.resync_ms;
    return c;
}

void zcs_clock_destroy(zcs_clock *c)
{
    free(c);
}

void zcs_clock_reset(zcs_clock *c)
{
    if (!c) {
        return;
    }
    c->anchored = 0;
    c->last_raw = 0;
    c->out_pts = 0;
    c->utc_ms = 0;
}

/* 单调前进到 wall，且至少前进 step。用于“真实长断流”，让录像体现断口。 */
static void zcs_clock_advance_to_wall(zcs_clock *c, int64_t wall_ms, int64_t step)
{
    c->out_pts += step;
    if (wall_ms * ZCS_CLOCK_TS_HZ > c->out_pts) {
        c->out_pts = wall_ms * ZCS_CLOCK_TS_HZ;
    }
    c->utc_ms = c->out_pts / ZCS_CLOCK_TS_HZ;
}

/* 仅按帧长前进一步，保持时间轴连续；绝不向墙钟跳跃。
 * PTS 倒退/抖动/ART 吞帧、以及“处理时刻的墙钟落后媒体”都不应在这里制造
 * 数秒 PES 跳变——那会变成录像里的空洞（回放卡数秒）。 */
static void zcs_clock_advance_step(zcs_clock *c, int64_t step)
{
    c->out_pts += step;
    if (c->out_pts < 0) {
        c->out_pts = 0;
    }
    c->utc_ms = c->out_pts / ZCS_CLOCK_TS_HZ;
}

void zcs_clock_input(zcs_clock *c, int64_t raw_pts_90k, int64_t wall_ms, uint32_t frame_dur_ms,
                    zcs_clock_out *out)
{
    int64_t raw;
    int64_t delta;
    int64_t step;

    if (out) {
        memset(out, 0, sizeof(*out));
    }
    if (!c) {
        return;
    }
    if (frame_dur_ms == 0) {
        frame_dur_ms = ZCS_DEFAULT_FRAME_MS;
    }
    raw = raw_pts_90k & ZCS_PTS_MASK;

    if (!c->anchored) {
        c->out_pts = wall_ms * ZCS_CLOCK_TS_HZ;
        c->utc_ms = wall_ms;
        c->last_raw = raw;
        c->anchored = 1;
        c->disc_count++;
        if (out) {
            out->discontinuity = 1;
        }
        goto emit;
    }

    delta = zcs_wrap_delta(raw, c->last_raw);
    step = (int64_t)frame_dur_ms * ZCS_CLOCK_TS_HZ;

    if (delta == 0) {
        /* 时间戳冻结（源端编码器 dts 不前进、反复送重复帧）：真实时间仍在流逝，
         * 对齐墙钟推进——既不挖洞（utc 已贴墙，每帧只前进一个帧间隔），也不让 utc
         * 在冻结期间无限落后（否则解冻时会被当成“大断流”一把跳到墙钟，挖出大洞）。*/
        zcs_clock_advance_to_wall(c, wall_ms, step);
        c->last_raw = raw;
        c->disc_count++;
        if (out) {
            out->discontinuity = 1;
        }
        goto emit;
    }
    if (delta < 0) {
        if (delta < -(int64_t)c->gap_ms * ZCS_CLOCK_TS_HZ) {
            /* 大倒退 = 相机重启/归零：真实时间流逝，对齐墙钟体现断口。 */
            zcs_clock_advance_to_wall(c, wall_ms, step);
        } else {
            /* 小倒退 / 短时抖动：按帧长前进一步，保持时间轴连续，不向墙钟跳跃
             * （跳跃会在录像里挖出秒级空洞）。 */
            zcs_clock_advance_step(c, step);
        }
        c->last_raw = raw;
        c->disc_count++;
        if (out) {
            out->discontinuity = 1;
        }
        goto emit;
    }
    if (delta > (int64_t)c->gap_ms * ZCS_CLOCK_TS_HZ) {
        /* 真实长断流（源端停流/重连）：对齐墙钟，让录像体现断口，
         * 并由写入层“断流封口”按段切分。 */
        zcs_clock_advance_to_wall(c, wall_ms, step);
        c->last_raw = raw;
        c->disc_count++;
        if (out) {
            out->discontinuity = 1;
        }
        goto emit;
    }

    /*
     * 媒体时间超前墙钟：按墙钟上限限速，而不是整帧冻结。
     * 源端 PTS 抖动/重发/短时回退被当成正常增量时，时间轴只会越推越快；
     * 旧实现只纠"媒体落后"，一旦跑快偏差就永久保留（录像时长、索引时间成倍膨胀）。
     * 这里把本帧增量裁到"墙钟 + resync_ms"以内：偏差不再累积，out_pts 仍然单调，
     * 后续帧会跟着墙钟继续前进，不会卡死。
     */
    if (wall_ms > 0) {
        int64_t cap = (wall_ms + (int64_t)c->resync_ms) * ZCS_CLOCK_TS_HZ;

        if (c->out_pts + delta > cap) {
            int64_t allowed = cap - c->out_pts;

            delta = allowed > 0 ? allowed : 0;
        }
    }

    c->out_pts += delta;
    c->utc_ms = c->out_pts / ZCS_CLOCK_TS_HZ;
    c->last_raw = raw;

    /*
     * 平滑追钟：相机/编码时钟长期比墙钟慢 ~1.7%，若只按媒体增量前进，utc 会以
     * 约 1s/分钟 的速率无限落后墙钟，索引/检索时间越走越偏；旧实现是等落后攒到
     * resync_ms 就“一把跳到墙钟”，这正是每 ~3 分钟出现一个 ~3s PES 空洞
     * （回放卡顿）的根因。
     * 这里改为逐帧小幅追赶：落后超过容差时，每帧只补“超出容差的那部分”，并限制
     * 单帧最多补 MAX_EXTRA。稳态下每帧仅多走约 1ms（恰好抵消漂移、PES 步长均匀），
     * 突然出现较大落后时按 MAX_EXTRA 匀速追回，全程不产生秒级跳变。
     */
    if (wall_ms > 0) {
        int64_t tol = (wall_ms - (int64_t)ZCS_CLOCK_LAG_TOL_MS) * ZCS_CLOCK_TS_HZ;
        int64_t max_extra = (int64_t)ZCS_CLOCK_MAX_EXTRA_MS * ZCS_CLOCK_TS_HZ;

        if (c->out_pts < tol) {
            int64_t extra = tol - c->out_pts;

            if (extra > max_extra) {
                extra = max_extra;
            }
            c->out_pts += extra;
            c->utc_ms = c->out_pts / ZCS_CLOCK_TS_HZ;
        }
    }

emit:
    if (out) {
        out->pts_90k = c->out_pts;
        out->utc_ms = c->utc_ms;
        out->valid = 1;
    }
}

uint32_t zcs_clock_discontinuity_count(const zcs_clock *c)
{
    return c ? c->disc_count : 0u;
}
