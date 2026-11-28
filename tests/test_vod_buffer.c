/**
 * @file test_vod_buffer.c
 * @brief 点播环形缓冲：写满换槽不得毁掉 reader 当前那一帧，满时按背压处理。
 */
#include "zcs/core/frame.h"
#include "zcs/core/stream/buffer.h"

#include <stdio.h>
#include <string.h>

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "check failed: %s (%s:%d)\n", #cond, __FILE__, __LINE__);             \
            return 1;                                                                              \
        }                                                                                          \
    } while (0)

static uint8_t g_payload[256];

static int push(zcs_vod_buffer *buf, uint32_t dts_ms)
{
    zcs_frame f;

    memset(&f, 0, sizeof(f));
    memset(g_payload, (int)(dts_ms & 0xffu), sizeof(g_payload));
    f.data = g_payload;
    f.size = sizeof(g_payload);
    f.dts_ms = dts_ms;
    f.pts_ms = dts_ms;
    f.codec = ZCS_CODEC_H264;
    f.track = ZCS_TRACK_VIDEO;
    return zcs_vod_buffer_write(buf, &f) == ZN_OK ? 0 : 1;
}

/* 复现"回放卡死 + vod_peek_fail 刷屏"的现场：环形缓冲写到满窗口时，旧实现会用
 * write_seq - cap 去清"最老帧"，而那正好是 reader 当前的 read_seq —— 帧被清空后
 * peek 永远拿不到数据，且 writer 之后被背压挡住，形成死锁。 */
static int test_full_window_keeps_reader_frame(void)
{
    zcs_vod_buffer *buf = zcs_vod_buffer_create(4);
    zcs_vod_buffer_reader *rd;
    zcs_gop_slot slot;
    int i;

    CHECK(buf != NULL);
    for (i = 0; i < 4; ++i) {
        CHECK(push(buf, (uint32_t)(i * 40)) == 0);
    }
    rd = zcs_vod_buffer_reader_attach(buf, 1);
    CHECK(rd != NULL);

    memset(&slot, 0, sizeof(slot));
    CHECK(zcs_vod_buffer_reader_peek_muxed(rd, &slot) == 1);
    zcs_vod_buffer_reader_advance(rd);
    CHECK(zcs_vod_buffer_reader_lag(rd) == 3);
    CHECK(zcs_gop_slot_dts_ms(&slot) == 0);

    /* 窗口刚好写满：这一写不能让 reader 当前的第 1 帧消失 */
    CHECK(push(buf, 160) == 0);
    CHECK(zcs_vod_buffer_reader_lag(rd) == 4);

    memset(&slot, 0, sizeof(slot));
    CHECK(zcs_vod_buffer_reader_peek_muxed(rd, &slot) == 1);
    CHECK(slot.len == sizeof(g_payload));
    CHECK(zcs_gop_slot_dts_ms(&slot) == 40);
    CHECK(slot.data[0] == 40);

    zcs_vod_buffer_reader_detach(rd);
    zcs_vod_buffer_destroy(buf);
    return 0;
}

/* 满窗口后必须返回背压，让调用方等待消费，而不是覆盖未读数据。 */
static int test_backpressure_when_full(void)
{
    zcs_vod_buffer *buf = zcs_vod_buffer_create(4);
    zcs_vod_buffer_reader *rd;
    zcs_gop_slot slot;
    int i;

    CHECK(buf != NULL);
    for (i = 0; i < 4; ++i) {
        CHECK(push(buf, (uint32_t)(i * 40)) == 0);
    }
    CHECK(push(buf, 160) != 0);
    CHECK(zcs_vod_buffer_pending(buf) == 4);

    rd = zcs_vod_buffer_reader_attach(buf, 1);
    CHECK(rd != NULL);
    for (i = 0; i < 4; ++i) {
        memset(&slot, 0, sizeof(slot));
        CHECK(zcs_vod_buffer_reader_peek_muxed(rd, &slot) == 1);
        CHECK(zcs_gop_slot_dts_ms(&slot) == (uint32_t)(i * 40));
        zcs_vod_buffer_reader_advance(rd);
    }
    CHECK(zcs_vod_buffer_reader_lag(rd) == 0);
    CHECK(zcs_vod_buffer_reader_read_muxed(rd, &slot) == 0);

    /* 消费完之后可以继续写，且新帧就是刚写的第 5 帧 */
    CHECK(push(buf, 160) == 0);
    memset(&slot, 0, sizeof(slot));
    CHECK(zcs_vod_buffer_reader_peek_muxed(rd, &slot) == 1);
    CHECK(zcs_gop_slot_dts_ms(&slot) == 160);
    zcs_vod_buffer_reader_advance(rd);

    zcs_vod_buffer_reader_detach(rd);
    zcs_vod_buffer_destroy(buf);
    return 0;
}

int main(void)
{
    if (test_full_window_keeps_reader_frame() != 0) {
        return 1;
    }
    if (test_backpressure_when_full() != 0) {
        return 1;
    }
    printf("test_vod_buffer: OK\n");
    return 0;
}
