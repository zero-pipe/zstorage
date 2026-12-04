/**
 * @file test_zcs_server_pool.c
 * @brief zcs_server 二期：槽位池（容量/回收/钉住/范围检索）与单通道写入器。
 */
#include "storage/zcs_config.h"
#include "storage/zcs_pool.h"
#include "storage/zcs_writer.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <direct.h>
#include <process.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "check failed: %s (%s:%d)\n", #cond, __FILE__, __LINE__);              \
            return 1;                                                                              \
        }                                                                                          \
    } while (0)

#define TEST_ROOT "./test_zcs_server_pool"
#define SLOT_BYTES (512ULL * 1024ULL)
#define INDEX_BYTES (8u * 1024u)

/* 每次运行用独立子目录，避免上次遗留的槽位影响断言。 */
static char g_root[128];

static const char *run_dir(const char *name)
{
    static char buf[256];

    snprintf(buf, sizeof(buf), "%s/%s", g_root, name);
    return buf;
}

static size_t make_ps_pack(uint8_t *b, size_t payload_len, unsigned char fill)
{
    size_t off = 14;
    size_t len = payload_len + 3;

    b[0] = 0x00;
    b[1] = 0x00;
    b[2] = 0x01;
    b[3] = 0xBA;
    memset(b + 4, 0x44, 9);
    b[13] = 0xF8;
    b[off + 0] = 0x00;
    b[off + 1] = 0x00;
    b[off + 2] = 0x01;
    b[off + 3] = 0xE0;
    b[off + 4] = (uint8_t)(len >> 8);
    b[off + 5] = (uint8_t)(len & 0xFF);
    b[off + 6] = 0x80;
    b[off + 7] = 0x00;
    b[off + 8] = 0x00;
    memset(b + off + 9, fill, payload_len);
    return off + 6 + len;
}

static zcs_pool_opts pool_opts(const char *dir, uint64_t capacity, uint32_t retention_days)
{
    zcs_pool_opts o;

    memset(&o, 0, sizeof(o));
    o.dir = dir;
    o.capacity_bytes = capacity;
    o.retention_days = retention_days;
    o.slot_bytes = SLOT_BYTES;
    o.index_bytes = INDEX_BYTES;
    o.free_watermark_pct = 5;
    return o;
}

/* 申请一个槽位，写一帧并封口归还。 */
static int write_one_slot(zcs_pool *p, uint32_t channel, uint64_t utc_ms, uint32_t *out_id)
{
    zcs_pool_lease lease;
    uint8_t pack[2048];
    size_t n;

    if (zcs_pool_acquire(p, channel, "cam", utc_ms, &lease) != 0) {
        return -1;
    }
    n = make_ps_pack(pack, 600, 'X');
    if (zcs_slot_append(lease.slot, pack, n) != 0 ||
        zcs_slot_add_keyframe(lease.slot, utc_ms, (int64_t)utc_ms * 90, zcs_slot_write_offset(lease.slot),
                             0) != 0) {
        (void)zcs_pool_release(p, &lease);
        return -1;
    }
    if (out_id) {
        *out_id = lease.id;
    }
    return zcs_pool_release(p, &lease);
}

static int test_pool_defaults(void)
{
    zcs_pool_opts o;

    zcs_pool_opts_default(&o);
    CHECK(o.capacity_bytes == 2ULL * 1024ULL * 1024ULL * 1024ULL * 1024ULL);
    CHECK(o.retention_days == 7);
    CHECK(o.slot_bytes == 256ULL * 1024ULL * 1024ULL);
    CHECK(o.index_bytes == ZCS_SLOT_DEFAULT_INDEX_BYTES);
    CHECK(o.free_watermark_pct == 5);
    return 0;
}

static int test_pool_evict_and_pin(void)
{
    zcs_pool *p;
    zcs_pool_opts o = pool_opts(run_dir("evict"), SLOT_BYTES * 2ULL, 7);
    zcs_pool_lease l;
    uint32_t id1 = 0;
    uint32_t id2 = 0;
    uint32_t id3 = 0;

    p = zcs_pool_open(&o);
    CHECK(p != NULL);
    CHECK(zcs_pool_max_slots(p) == 2);

    CHECK(write_one_slot(p, 100, 1700000000000ULL, &id1) == 0);
    CHECK(write_one_slot(p, 100, 1700000010000ULL, &id2) == 0);
    CHECK(zcs_pool_count(p) == 2);
    CHECK(zcs_pool_free_count(p) == 0);

    /* 池满：申请应回收最旧的已封口槽位 */
    CHECK(write_one_slot(p, 100, 1700000020000ULL, &id3) == 0);
    CHECK(id3 == id1 || id3 == id2);
    CHECK(zcs_pool_count(p) == 2);

    /* 两路都钉住后应申请失败 */
    {
        uint32_t i;
        uint32_t n = zcs_pool_count(p);

        for (i = 0; i < n; ++i) {
            zcs_pool_info info;

            CHECK(zcs_pool_get_info(p, i, &info) == 0);
            (void)zcs_pool_pin(p, info.id);
        }
        CHECK(zcs_pool_acquire(p, 100, "cam", 1700000030000ULL, &l) != 0);

        for (i = 0; i < n; ++i) {
            zcs_pool_info info;

            CHECK(zcs_pool_get_info(p, i, &info) == 0);
            (void)zcs_pool_unpin(p, info.id);
        }
    }
    CHECK(zcs_pool_acquire(p, 100, "cam", 1700000030000ULL, &l) == 0);
    CHECK(zcs_pool_release(p, &l) == 0);
    zcs_pool_close(p);
    return 0;
}

static int test_pool_expire(void)
{
    zcs_pool *p;
    zcs_pool_opts o = pool_opts(run_dir("expire"), SLOT_BYTES * 4ULL, 1); /* 保留 1 天 */
    uint64_t day = 86400000ULL;
    uint64_t now = 1700000000000ULL;

    p = zcs_pool_open(&o);
    CHECK(p != NULL);
    CHECK(write_one_slot(p, 1, now - 2 * day, NULL) == 0); /* 已过期 */
    CHECK(write_one_slot(p, 1, now - day / 2, NULL) == 0); /* 未过期 */
    CHECK(zcs_pool_expire(p, now) == 1);
    CHECK(zcs_pool_free_count(p) == 1);
    CHECK(zcs_pool_expire(p, now) == 0);
    zcs_pool_close(p);
    return 0;
}

static int test_pool_reopen(void)
{
    zcs_pool *p;
    zcs_pool_opts o = pool_opts(run_dir("reopen"), SLOT_BYTES * 4ULL, 7);
    uint32_t ids[4];
    uint32_t n;
    uint64_t now = 1700000000000ULL;

    p = zcs_pool_open(&o);
    CHECK(p != NULL);
    CHECK(write_one_slot(p, 1, now, NULL) == 0);
    CHECK(write_one_slot(p, 1, now + 10000, NULL) == 0);
    zcs_pool_close(p);

    p = zcs_pool_open(&o);
    CHECK(p != NULL);
    CHECK(zcs_pool_count(p) == 2);
    n = zcs_pool_find_range(p, now, now + 20000, ids, 4);
    CHECK(n == 2);
    {
        zcs_pool_info a;
        zcs_pool_info b;

        CHECK(zcs_pool_get_info_by_id(p, ids[0], &a) == 0);
        CHECK(zcs_pool_get_info_by_id(p, ids[1], &b) == 0);
        CHECK(a.seg_start_ms <= b.seg_start_ms);
        CHECK(a.state == ZCS_SLOT_SEALED);
    }
    zcs_pool_close(p);
    return 0;
}

static int test_writer_rotate(void)
{
    zcs_pool *p;
    zcs_pool_opts po = pool_opts(run_dir("writer"), SLOT_BYTES * 8ULL, 7);
    zcs_writer_opts wo;
    zcs_writer *w;
    uint8_t pack[2048];
    size_t pl;
    uint64_t now = 1700000000000ULL;
    int i;
    int j;
    uint32_t ids[16];
    uint32_t n;

    p = zcs_pool_open(&po);
    CHECK(p != NULL);
    memset(&wo, 0, sizeof(wo));
    wo.pool = p;
    wo.channel_id = 42;
    wo.stream = "live/1001_0001";
    wo.flush_bytes = 4096;
    wo.flush_ms = 1000;
    wo.slot_max_ms = 1000;
    wo.slot_seal_margin = 64 * 1024;
    w = zcs_writer_create(&wo);
    CHECK(w != NULL);

    pl = make_ps_pack(pack, 900, 'Y');
    for (i = 0; i < 18; ++i) {
        int key = (i % 3) == 0;

        now += 500; /* 每帧 500ms -> slot_max_ms=1000 时约每 3 帧换槽 */
        zcs_writer_begin_frame(w, key, (int64_t)i * 90000, (int64_t)now, now);
        for (j = 0; j < 3; ++j) {
            CHECK(zcs_writer_push(w, pack, pl, now) == 0);
        }
        CHECK(zcs_writer_tick(w, now) == 0);
    }
    CHECK(zcs_writer_rotations(w) >= 2);
    CHECK(zcs_writer_bytes(w) == (uint64_t)18 * 3 * pl);
    zcs_writer_close(w);
    zcs_writer_destroy(w);

    n = zcs_pool_find_range(p, 1700000000000ULL, now + 1000, ids, 16);
    CHECK(n >= 2);
    for (i = 0; i < (int)n; ++i) {
        zcs_slot *s = zcs_pool_open_slot(p, ids[i]);
        zcs_keyframe_entry e;
        uint8_t head[4];
        uint32_t k;

        CHECK(s != NULL);
        CHECK(zcs_slot_keyframe_count(s) > 0);
        /* 每个槽位第一个关键帧必须落在 PS 包头上 */
        CHECK(zcs_slot_get_keyframe(s, 0, &e) == 0);
        CHECK(e.file_offset == zcs_slot_data_start(s));
        CHECK(zcs_slot_pread(s, head, 4, e.file_offset) == 0);
        CHECK(head[0] == 0 && head[1] == 0 && head[2] == 1 && head[3] == 0xBA);
        /* 索引时间必须单调 */
        for (k = 1; k < zcs_slot_keyframe_count(s); ++k) {
            zcs_keyframe_entry prev;

            CHECK(zcs_slot_get_keyframe(s, k - 1, &prev) == 0);
            CHECK(zcs_slot_get_keyframe(s, k, &e) == 0);
            CHECK(e.utc_ms >= prev.utc_ms);
            CHECK(e.file_offset > prev.file_offset);
        }
        zcs_slot_close(s);
    }
    zcs_pool_close(p);
    return 0;
}

static int test_writer_waits_keyframe(void)
{
    zcs_pool *p;
    zcs_pool_opts po = pool_opts(run_dir("waitkey"), SLOT_BYTES * 4ULL, 7);
    zcs_writer_opts wo;
    zcs_writer *w;
    uint8_t pack[2048];
    size_t pl;

    p = zcs_pool_open(&po);
    CHECK(p != NULL);
    memset(&wo, 0, sizeof(wo));
    wo.pool = p;
    wo.channel_id = 7;
    wo.stream = "live/1001_0002";
    w = zcs_writer_create(&wo);
    CHECK(w != NULL);
    pl = make_ps_pack(pack, 300, 'Z');

    zcs_writer_begin_frame(w, 0, 0, 1700000000000LL, 1700000000000ULL);
    CHECK(zcs_writer_push(w, pack, pl, 1700000000000ULL) == 0); /* 丢弃，不报错 */
    CHECK(!zcs_writer_active(w));
    CHECK(zcs_writer_bytes(w) == 0);

    zcs_writer_begin_frame(w, 1, 0, 1700000000500LL, 1700000000500ULL);
    CHECK(zcs_writer_active(w));
    CHECK(zcs_writer_push(w, pack, pl, 1700000000500ULL) == 0);
    CHECK(zcs_writer_bytes(w) == pl);
    zcs_writer_close(w);
    zcs_writer_destroy(w);
    zcs_pool_close(p);
    return 0;
}

static int test_config_bridge(void)
{
    zcs_settings cfg;
    zcs_pool_opts po;
    zcs_writer_opts wo;

    zcs_settings_default(&cfg);
    /* 默认 2TB / 7 天 */
    CHECK(cfg.capacity_gb == 2048);
    CHECK(cfg.retention_days == 7);

    zcs_pool_opts_from_config(&po, &cfg);
    CHECK(po.capacity_bytes == 2048ULL * ZCS_GB);
    CHECK(po.retention_days == 7);
    CHECK(po.slot_bytes == 256ULL * ZCS_MB);
    CHECK(po.index_bytes == 1024u * 1024u);

    zcs_writer_opts_from_config(&wo, &cfg, NULL, 9, "cam1");
    CHECK(wo.channel_id == 9);
    CHECK(wo.flush_bytes == 512u * 1024u);
    CHECK(wo.flush_ms == 1000u);
    CHECK(wo.slot_max_ms == 900u * 1000u);
    CHECK(wo.slot_seal_margin == 4ULL * ZCS_MB);

    /* 0/负值全部退回默认，不允许把池算成 0 容量 */
    cfg.capacity_gb = 0;
    cfg.slot_size_mb = -1;
    zcs_pool_opts_from_config(&po, &cfg);
    CHECK(po.capacity_bytes == 2ULL * 1024ULL * ZCS_GB);
    CHECK(po.slot_bytes == 256ULL * ZCS_MB);
    return 0;
}

/*
 * 切槽发生在关键帧，上一槽最后一个 GOP 的尾部（关键帧之后到切槽前的非关键帧）
 * 已经写进数据区。回归点：封口时 seg_end 必须推进到这一截尾巴的真实末帧，
 * 否则相邻段之间出现 ≈GOP 长度的空洞，且按时间窗口查询会漏掉这段。
 */
static int test_writer_tail_end(void)
{
    zcs_pool *p;
    zcs_pool_opts po = pool_opts(run_dir("tail"), SLOT_BYTES * 8ULL, 7);
    zcs_writer_opts wo;
    zcs_writer *w;
    uint8_t pack[2048];
    size_t pl;
    uint64_t t0 = 1700000000000ULL;
    uint32_t ids[8];
    uint32_t n;
    uint32_t i;
    int found = 0;

    p = zcs_pool_open(&po);
    CHECK(p != NULL);
    memset(&wo, 0, sizeof(wo));
    wo.pool = p;
    wo.channel_id = 55;
    wo.stream = "live/1001_0009";
    wo.flush_bytes = 4096;
    wo.flush_ms = 1000;
    wo.slot_max_ms = 1000;
    wo.slot_seal_margin = 64 * 1024;
    w = zcs_writer_create(&wo);
    CHECK(w != NULL);

    pl = make_ps_pack(pack, 600, 'T');
    /* 关键帧 t0；非关键帧 t0+500 / t0+1000；关键帧 t0+1500 处触发切槽。
     * 期望：第一槽 [t0, t0+1000]（末帧而非最后关键帧），第二槽从 t0+1500 起。 */
    zcs_writer_begin_frame(w, 1, 0, (int64_t)t0, t0);
    CHECK(zcs_writer_push(w, pack, pl, t0) == 0);
    zcs_writer_begin_frame(w, 0, 90000, (int64_t)(t0 + 500), t0 + 500);
    CHECK(zcs_writer_push(w, pack, pl, t0 + 500) == 0);
    zcs_writer_begin_frame(w, 0, 180000, (int64_t)(t0 + 1000), t0 + 1000);
    CHECK(zcs_writer_push(w, pack, pl, t0 + 1000) == 0);
    zcs_writer_begin_frame(w, 1, 270000, (int64_t)(t0 + 1500), t0 + 1500);
    CHECK(zcs_writer_push(w, pack, pl, t0 + 1500) == 0);
    /* 计数含"首次开槽"，故首次 1 + 这里 1 次真实切槽 = 2。 */
    CHECK(zcs_writer_rotations(w) == 2);
    zcs_writer_close(w);
    zcs_writer_destroy(w);

    /* 第一槽：段尾 = t0+1000（真实末帧），而不是最后关键帧 t0。 */
    n = zcs_pool_find_range(p, t0, t0 + 5000, ids, 8);
    CHECK(n >= 2);
    for (i = 0; i < n; ++i) {
        zcs_slot *s = zcs_pool_open_slot(p, ids[i]);

        CHECK(s != NULL);
        if (zcs_slot_segment_start_ms(s) == t0) {
            found = 1;
            CHECK(zcs_slot_keyframe_count(s) == 1); /* 只有 t0 一个关键帧 */
            CHECK(zcs_slot_segment_end_ms(s) == t0 + 1000);
        }
        zcs_slot_close(s);
    }
    CHECK(found);

    /* 关键回归：窗口落在"最后关键帧之后、下一槽开始之前"，必须命中第一槽。
     * 修复前 seg_end 停在 t0，此查询返回 0 条。 */
    n = zcs_pool_find_range(p, t0 + 700, t0 + 900, ids, 8);
    CHECK(n == 1);
    {
        zcs_pool_info info;

        CHECK(zcs_pool_get_info_by_id(p, ids[0], &info) == 0);
        CHECK(info.seg_start_ms == t0);
        CHECK(info.seg_end_ms == t0 + 1000);
    }
    zcs_pool_close(p);
    return 0;
}

int main(void)
{
#if defined(_WIN32)
    _mkdir(TEST_ROOT);
    snprintf(g_root, sizeof(g_root), TEST_ROOT "/run_%d", (int)_getpid());
    _mkdir(g_root);
#else
    mkdir(TEST_ROOT, 0755);
    snprintf(g_root, sizeof(g_root), TEST_ROOT "/run_%d", (int)getpid());
    mkdir(g_root, 0755);
#endif

    if (test_pool_defaults() != 0) {
        return 1;
    }
    if (test_config_bridge() != 0) {
        return 1;
    }
    if (test_pool_evict_and_pin() != 0) {
        return 1;
    }
    if (test_pool_expire() != 0) {
        return 1;
    }
    if (test_pool_reopen() != 0) {
        return 1;
    }
    if (test_writer_rotate() != 0) {
        return 1;
    }
    if (test_writer_waits_keyframe() != 0) {
        return 1;
    }
    if (test_writer_tail_end() != 0) {
        return 1;
    }
    printf("test_zcs_server_pool: OK\n");
    return 0;
}
