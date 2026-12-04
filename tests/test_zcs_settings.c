/**
 * @file test_zcs_settings.c
 * @brief 配置边界单测：zcs_server 只解析自己的 config.ini；共享服务端事实来自 zms 配置。
 */
#include "zcs/config/zcs_settings.h"
#include "zms/ops/config/config.h"

#include <stdio.h>
#include <string.h>

#if defined(_WIN32)
#include <direct.h>
#else
#include <sys/stat.h>
#endif

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "check failed: %s (%s:%d)\n", #cond, __FILE__, __LINE__);              \
            return 1;                                                                              \
        }                                                                                          \
    } while (0)

#define TEST_DIR "./test_zcs_settings"

static const char *tpath(const char *name)
{
    static char buf[512];

    snprintf(buf, sizeof(buf), "%s/%s", TEST_DIR, name);
    return buf;
}

static void write_file(const char *path, const char *content)
{
    FILE *f = fopen(path, "wb");

    if (f) {
        fputs(content, f);
        fclose(f);
    }
}

int main(void)
{
    zcs_settings s;
    zms_config zcfg;
    char zpath[ZCS_SETTINGS_PATH_MAX];

#if defined(_WIN32)
    _mkdir(TEST_DIR);
#else
    mkdir(TEST_DIR, 0777);
#endif

    /* zms 配置：服务端事实的单一来源。 */
    write_file(tpath("zms_config.ini"),
               "[general]\n"
               "externIP=10.1.2.3\n"
               "[http]\n"
               "port=8088\n"
               "[api]\n"
               "secret=s3cr3t\n"
               "[rtsp]\n"
               "port=9554\n");

    /* zcs_server 配置：只含自己的段；故意塞一个 [rtsp] 段，验证它不被解析。 */
    write_file(tpath("config.ini"),
               "[zms]\n"
               "dir=" TEST_DIR "\n"
               "file=zms_config.ini\n"
               "[storage]\n"
               "enable=1\n"
               "server_id=node-01\n"
               "capacity_gb=100\n"
               "[db]\n"
               "path=./x.db\n"
               "auto_resume=1\n"
               "[hook]\n"
               "enable=1\n"
               "on_record_object=http://h/rec\n"
               "[rtsp]\n"
               "port=1234\n");

    CHECK(zcs_settings_load_ini(&s, tpath("config.ini")) == 0);
    CHECK(s.enable == 1);
    CHECK(strcmp(s.storage_server_id, "node-01") == 0);
    CHECK(s.capacity_gb == 100);
    CHECK(s.hook_enable == 1);
    CHECK(strcmp(s.on_record_object, "http://h/rec") == 0);
    /* zcs_server 不解析 zms 段：[rtsp] 被忽略，共享值保持空/0。 */
    CHECK(s.rtsp_port == 0);
    CHECK(s.http_port == 0);
    CHECK(s.extern_ip[0] == '\0');

    /* [zms] 定位 + 加载 zms 配置 + 灌入共享事实。 */
    CHECK(zcs_settings_resolve_zms_path(&s, tpath("config.ini"), zpath, sizeof(zpath)) == 0);
    CHECK(strstr(zpath, "zms_config.ini") != NULL);
    zms_config_default(&zcfg);
    CHECK(zms_config_load_ini(&zcfg, zpath) == 0);
    zcs_settings_apply_zms(&s, &zcfg);
    CHECK(strcmp(s.extern_ip, "10.1.2.3") == 0);
    CHECK(s.http_port == 8088);
    CHECK(s.rtsp_port == 9554);
    CHECK(strcmp(s.api_secret, "s3cr3t") == 0);
    /* storage_server_id 属于 zcs_server，不被 zms 覆盖。 */
    CHECK(strcmp(s.storage_server_id, "node-01") == 0);

    /* 新名 [callback] 与旧名 [hook] 等价：同一套字段。 */
    {
        zcs_settings sc;
        write_file(tpath("callback.ini"),
                   "[callback]\n"
                   "enable=1\n"
                   "on_record_object=http://cb/rec\n");
        zcs_settings_default(&sc);
        CHECK(zcs_settings_load_ini(&sc, tpath("callback.ini")) == 0);
        CHECK(sc.hook_enable == 1);
        CHECK(strcmp(sc.on_record_object, "http://cb/rec") == 0);
    }

    /* base_url + 相对路径拼接；绝对 URL 原样覆盖。 */
    {
        zcs_settings sb;
        write_file(tpath("callback_base.ini"),
                   "[callback]\n"
                   "base_url=http://10.0.0.1:18080/index/hook\n"
                   "on_storage_started=/on_storage_started\n"
                   "on_storage_keepalive=http://other:9000/k\n");
        zcs_settings_default(&sb);
        CHECK(zcs_settings_load_ini(&sb, tpath("callback_base.ini")) == 0);
        CHECK(strcmp(sb.on_storage_started,
                     "http://10.0.0.1:18080/index/hook/on_storage_started") == 0);
        CHECK(strcmp(sb.on_storage_keepalive, "http://other:9000/k") == 0);
    }

    /* dir 留空：默认相对 config.ini 所在目录解析。 */
    {
        zcs_settings s2;
        char zp2[ZCS_SETTINGS_PATH_MAX];

        zcs_settings_default(&s2);
        CHECK(zcs_settings_resolve_zms_path(&s2, tpath("config.ini"), zp2, sizeof(zp2)) == 0);
        CHECK(strstr(zp2, "test_zcs_settings/zms_config.ini") != NULL);
    }

    printf("test_zcs_settings: OK\n");
    return 0;
}
