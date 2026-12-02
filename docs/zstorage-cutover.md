# zstorage 收口：进程内链接 libzms

2026-12 起，zstorage 不再维护自己的流媒体栈：协议、会话、转发、VOD、WebAPI、配置等全部由
安装版 `libzms` 提供；本仓库只保留云存储业务（槽位池 / PS 写入 / 索引 / 回放定位 /
平台 API / 宿主 webhook）与平台对接。

## 构建

```sh
# 1) zmedia-server：构建并安装 SDK（含 znet / zice）
cmake -S . -B build-release -DCMAKE_BUILD_TYPE=Release
cmake --build build-release --config Release
cmake --install build-release --config Release --prefix <ZMS_PREFIX>

# 2) zstorage：只保留业务源码，链接安装产物
cmake -S . -B build-zms-link -G "Visual Studio 16 2019" -A x64 \
  -DZMS_PREFIX=<ZMS_PREFIX> -DZCS_BUILD_TESTS=ON -DZN_BUILD_EXAMPLES=ON \
  -DOPENSSL_ROOT_DIR="C:/Program Files/OpenSSL-Win64"
cmake --build build-zms-link --config Release
cd build-zms-link && ctest -C Release --output-on-failure
```

zstorage 仍保留 `3rdpart/`（zbase / znet / zmedia/*）用于解析 `zms.lib` 的传递符号；
这些副本与 zmedia-server 的 vendored 副本已对齐（含 UDP 8MB `SO_RCVBUF`、同批次定时器
取消 UAF 防护）。

## 宿主扩展点

zstorage 独有行为通过注册钩子注入 libzms，默认不注册时 zms 行为不变：

| 扩展 | 位置 | 作用 |
| --- | --- | --- |
| `/index/api/zstorage/*` | `src/ops/api/webapi/webapi_zs_host.c` | `zms_web_api_set_host_dispatch()`，解析 query 后复用 record/playback 处理器 |
| `.zslot` demuxer | `src/media/container/zslot/zslot_demuxer.c` | `zms_container_register_demuxer()`，vtable 的 `codecs` 回调供 `file_reader` 读取赛道 |
| 回放槽位解析 | `src/ops/server/zcs_server.c` | `zms_vod_set_slot_resolver()`；纯 RTSP 回放按 stream 末尾槽位号定位 |
| 存储 webhook / 保活 | `src/ops/server/zcs_server.c` | `zms_webhook_storage_started()` / `zms_webhook_start_storage_keepalive()`，统计由 zstorage 注入 |

私有头文件（HTTP session / WebAPI query map）放在 `src/host/`，是 zms 内部结构的布局副本；
修改 zms 对应结构时必须同步更新，且新字段只能追加在末尾。

## 门禁

- `ctest -C Release`：3 个存储单测 + 2 个静态检查 + `smoke_e2e` + `zs_record_playback_e2e`。
- `zs_record_playback_e2e.py`：真实 ffmpeg 推流 → `record/start/query` → VOD HTTP-FLV
  回放（ffprobe 校验 DTS 单调）→ `playback/stop` → `record/delete`；失败时保留 workdir
  并打印服务日志尾部。
- 需要 `ffmpeg`/`ffprobe`，可用 `FFMPEG`/`FFPROBE` 环境变量指定；未安装时 SKIP。
