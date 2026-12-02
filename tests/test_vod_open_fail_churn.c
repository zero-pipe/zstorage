/**
 * @file test_vod_open_fail_churn.c
 * @brief 反复打开一个不存在的 VOD 文件：注册→打开失败→注销 的纯生命周期 churn。
 *
 * 现象：现场通过 /playback/ghost_9.flv 连续请求（单线程、每次失败）约百次，
 *       进程 0xc0000374 堆损坏。此测试把该路径从 HTTP/路由中剥离出来，
 *       单独跑「open_vhost 失败 + find_or_open_ex 失败」的循环，便于定位。
 */
#include "zcs/core/stream/hub.h"
#include "zcs/vod/io/source.h"
#include "zcs/ops/config/config.h"
#include "zn/poller/poller.h"

#include <stdio.h>
#include <string.h>

#define ROUNDS 5000
#define MISSING_PATH "./www/__zcs_no_such_slot__.zslot"

static int fails;

static int churn_direct_open(zn_poller *pol)
{
    int i;

    for (i = 0; i < ROUNDS; ++i) {
        zcs_media_source *s = zcs_vod_source_open_vhost(ZCS_DEFAULT_VHOST, "playback",
                                                        "ghost_9", MISSING_PATH, pol);
        if (s) {
            fprintf(stderr, "unexpected open success at %d\n", i);
            return 1;
        }
    }
    return 0;
}

static int resolver_missing(const char *app, const char *stream, char *out, size_t cap)
{
    (void)app;
    (void)stream;
    if (!out || cap == 0) {
        return -1;
    }
    snprintf(out, cap, "%s", MISSING_PATH);
    return 0;
}

static int churn_find_or_open(zn_poller *pol)
{
    int i;

    zcs_vod_set_slot_resolver(resolver_missing);
    for (i = 0; i < ROUNDS; ++i) {
        zcs_media_source *s = zcs_vod_source_find_or_open_ex(
            ZCS_SCHEMA_RTSP, ZCS_DEFAULT_VHOST, "playback", "ghost_9", pol);
        if (s) {
            fprintf(stderr, "unexpected find/open success at %d\n", i);
            zcs_vod_set_slot_resolver(NULL);
            return 1;
        }
    }
    zcs_vod_set_slot_resolver(NULL);
    return 0;
}

int main(void)
{
    zcs_config cfg;
    zn_poller *pol;

    memset(&cfg, 0, sizeof(cfg));
    zcs_vod_config_apply(&cfg);

    pol = zn_poller_create();
    if (!pol) {
        fprintf(stderr, "poller create failed\n");
        return 1;
    }

    fprintf(stderr, "phase: direct open churn x%d\n", ROUNDS);
    fails += churn_direct_open(pol);
    fprintf(stderr, "phase: find_or_open churn x%d\n", ROUNDS);
    fails += churn_find_or_open(pol);

    zn_poller_destroy(pol);
    if (fails) {
        return 1;
    }
    printf("vod open fail churn: ok\n");
    return 0;
}
