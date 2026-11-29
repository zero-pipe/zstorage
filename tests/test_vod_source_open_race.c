/**
 * @file test_vod_source_open_race.c
 * @brief 点播源并发打开：打开失败只能注销一次，句柄不得二次 free。
 *
 * 现场：客户端回放一个已经不存在的 slot，HTTP playback/start 与 RTSP DESCRIBE
 * 两路同时到达，两边 register_vod_ex 拿到同一个源节点、各自 open 失败，然后各自
 * unregister_vod —— 同一个节点 free 两次，进程 0xc0000005（堆破坏）。
 * 修复后：打开过程被 vod_opening 串行化，且 unregister 只认仍在注册表里的句柄。
 */
#include "zcs/core/stream/hub.h"
#include "zcs/vod/io/source.h"
#include "zcs/ops/config/config.h"
#include "zn/poller/poller.h"
#include "zb/os/thread.h"
#include "zb/os/platform.h"

#include <stdio.h>
#include <string.h>

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "check failed: %s (%s:%d)\n", #cond, __FILE__, __LINE__);              \
            return 1;                                                                              \
        }                                                                                          \
    } while (0)

#define RACE_THREADS 12
#define RACE_ROUNDS 60
#define MISSING_PATH "./www/__zcs_no_such_file__.mp4"

static volatile int g_stop;
static zn_poller *g_poller;
static volatile int g_opened_ok;

static void poller_main(void *user)
{
    zn_poller_run((zn_poller *)user, &g_stop);
}

/* 所有线程都在打开同一个不存在的文件：每个调用都必须返回 NULL（失败），
 * 但绝不能把注册表里的同一个节点 free 两次。 */
static void open_missing_worker(void *user)
{
    int i;

    (void)user;
    for (i = 0; i < RACE_ROUNDS; ++i) {
        zcs_media_source *s = zcs_vod_source_open_vhost(ZCS_DEFAULT_VHOST, "playback",
                                                        "missing_slot.mp4", MISSING_PATH, g_poller);
        if (s) {
            g_opened_ok = 1;
        }
    }
}

/* 注销必须幂等：对同一个句柄重复调用只能是空操作，不能二次 free。 */
static int test_double_unregister_is_safe(void)
{
    zcs_media_source *s = zcs_media_source_register_vod_ex(ZCS_SCHEMA_RTMP, ZCS_DEFAULT_VHOST,
                                                           "playback", "dup_unregister.mp4");

    CHECK(s != NULL);
    zcs_media_source_unregister_vod(s);
    zcs_media_source_unregister_vod(s);
    zcs_media_source_unregister_vod(s);
    return 0;
}

/* 控制面 playback/start 的起始偏移字段：新源默认 0，可设置/清零（RTSP 首 PLAY 用）。 */
static int test_initial_seek_field(void)
{
    zcs_media_source *s = zcs_media_source_register_vod_ex(ZCS_SCHEMA_RTMP, ZCS_DEFAULT_VHOST,
                                                           "playback", "init_seek.mp4");

    CHECK(s != NULL);
    CHECK(s->vod_initial_seek_ms == 0);
    zcs_vod_source_set_initial_seek_ms(s, 637491);
    CHECK(s->vod_initial_seek_ms == 637491);
    zcs_vod_source_set_initial_seek_ms(s, 0);
    CHECK(s->vod_initial_seek_ms == 0);
    zcs_media_source_unregister_vod(s);
    return 0;
}

/* 纯 RTSP 回放：playback app 下的流走槽位路径解析器直接打开，其它 app 不走。 */
static int g_resolver_calls;
static int g_resolver_ret;
static char g_resolver_path[512];

static int test_slot_resolver(const char *app, const char *stream, char *out, size_t cap)
{
    (void)app;
    (void)stream;
    g_resolver_calls++;
    if (g_resolver_ret != 0) {
        return g_resolver_ret;
    }
    if (!out || cap == 0) {
        return -1;
    }
    snprintf(out, cap, "%s", g_resolver_path);
    return 0;
}

static int test_playback_app_routing(void)
{
    zcs_media_source *s;

    CHECK(zcs_vod_is_playback_app("playback") == 1);
    CHECK(zcs_vod_is_playback_app("vod") == 0);
    CHECK(zcs_vod_is_playback_app(NULL) == 0);

    zcs_vod_set_slot_resolver(test_slot_resolver);

    /* 解析器报失败：回放 app 打开失败返回 NULL，且解析器确实被调用一次 */
    g_resolver_calls = 0;
    g_resolver_ret = -1;
    s = zcs_vod_source_find_or_open_ex(ZCS_SCHEMA_RTSP, ZCS_DEFAULT_VHOST, "playback", "ps_7",
                                       g_poller);
    CHECK(s == NULL);
    CHECK(g_resolver_calls == 1);

    /* 解析器给出不存在的槽位路径：以 reader 打开失败告终（NULL），解析器仍被调用 */
    g_resolver_calls = 0;
    g_resolver_ret = 0;
    snprintf(g_resolver_path, sizeof(g_resolver_path), "./www/__zcs_no_such_slot__.zslot");
    s = zcs_vod_source_find_or_open_ex(ZCS_SCHEMA_RTSP, ZCS_DEFAULT_VHOST, "playback", "ps_7",
                                       g_poller);
    CHECK(s == NULL);
    CHECK(g_resolver_calls == 1);

    /* 非回放 app：不走槽位解析器 */
    g_resolver_calls = 0;
    g_resolver_ret = 0;
    s = zcs_vod_source_find_or_open_ex(ZCS_SCHEMA_RTSP, ZCS_DEFAULT_VHOST, "live", "ps_7",
                                       g_poller);
    CHECK(s == NULL);
    CHECK(g_resolver_calls == 0);

    zcs_vod_set_slot_resolver(NULL);
    return 0;
}

int main(void)
{
    zb_thread *poller_th;
    zb_thread *ths[RACE_THREADS];
    zcs_config cfg;
    int i;

    /* 初始化 vod 配置默认值（playback_app="playback"），供回放 app 判定使用 */
    memset(&cfg, 0, sizeof(cfg));
    zcs_vod_config_apply(&cfg);

    g_poller = zn_poller_create();
    CHECK(g_poller != NULL);
    poller_th = zb_thread_create(poller_main, g_poller);
    CHECK(poller_th != NULL);
    for (i = 0; i < 200 && !zn_poller_is_running(g_poller); ++i) {
        zb_sleep_ms(1);
    }
    CHECK(zn_poller_is_running(g_poller));

    CHECK(test_double_unregister_is_safe() == 0);
    CHECK(test_initial_seek_field() == 0);
    CHECK(test_playback_app_routing() == 0);

    for (i = 0; i < RACE_THREADS; ++i) {
        ths[i] = zb_thread_create(open_missing_worker, NULL);
        CHECK(ths[i] != NULL);
    }
    for (i = 0; i < RACE_THREADS; ++i) {
        CHECK(zb_thread_join(ths[i]) == ZB_OK);
        zb_thread_destroy(ths[i]);
    }
    CHECK(g_opened_ok == 0);

    g_stop = 1;
    zn_poller_wake(g_poller);
    CHECK(zb_thread_join(poller_th) == ZB_OK);
    zb_thread_destroy(poller_th);
    zn_poller_destroy(g_poller);
    g_poller = NULL;
    printf("vod source open race: ok\n");
    return 0;
}
