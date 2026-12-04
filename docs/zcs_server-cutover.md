# zcs_server 收口：进程内链接 libzms

2026-12 起，zcs_server 不再维护自己的流媒体栈：协议、会话、转发、VOD、WebAPI、配置等全部由
zmedia-server 提供（以源码内联 `add_subdirectory` 方式构建）；本仓库只保留云存储业务
（槽位池 / PS 写入 / 索引 / 回放定位 / SQLite 持久化 / 平台 API / 宿主 webhook）与平台对接。

## 构建

zmedia-server 作为 git submodule 放在 `3rdpart/zmedia-server`（首次检出后先
`git submodule update --init --recursive`）；未初始化时回退到同级 `../zmedia-server`，
也可用 `-DZMS_SOURCE_DIR=<path>` 指定来源。改完 zmedia-server 源码后重新构建本工程即生效，
无需 install / 拷贝。

```sh
git submodule update --init --recursive
cmake -S . -B build-zms-link -G "Visual Studio 16 2019" -A x64 \
  -DZCS_BUILD_TESTS=ON -DZN_BUILD_EXAMPLES=ON \
  -DOPENSSL_ROOT_DIR="C:/Program Files/OpenSSL-Win64"
cmake --build build-zms-link --config Release
cd build-zms-link && ctest -C Release --output-on-failure
```

本仓库 `3rdpart/` 只保留官方 SQLite amalgamation（3.45.1），固定版本随源码编译，不依赖系统
sqlite。zbase / znet / zmedia 等由内联的 zmedia-server 提供，不再维护 vendored 副本。

## 宿主扩展点

zcs_server 独有行为通过注册钩子注入 libzms，默认不注册时 zms 行为不变：

| 扩展 | 位置 | 作用 |
| --- | --- | --- |
| `/index/api/zcs_server/*` | `src/ops/api/webapi/webapi_zcs_host.c` | `zms_web_api_set_host_dispatch()`，解析 query 后复用 record/playback 处理器 |
| `.zslot` demuxer | `src/media/container/zslot/zslot_demuxer.c` | `zms_container_register_demuxer()`，vtable 的 `codecs` 回调供 `file_reader` 读取赛道 |
| 回放槽位解析 | `src/ops/server/zcs_server.c` | `zms_vod_set_slot_resolver()`；纯 RTSP 回放按 stream 末尾槽位号定位 |
| 存储 webhook / 保活 | `src/host/zcs_storage_hook.c` | 本仓库组装注册/心跳/`on_record_object` 载荷，投递用 zms 通用 `zms_webhook_post_json()` |
| 本地 SQLite | `src/storage/zcs_db.c` | 任务 `want/state`、录像对象、删除队列；启动对账与自动续录 |
| MP4/fMP4 sink | `src/egress/recorder/zcs_sink.c` | 文件分段、HLS 分片、对象登记、保留期回收 |
| fMP4 HLS 文件路由 | `src/host/zcs_hls_route.c` | `/zcs_server/hls/<object>/<file>` 只读服务 |

业务层只依赖内联 zmedia-server 的公共头（`zms/**`，以及 znet/zbase/libmov 的公共头）；
WebAPI 的 HTTP 路由（含 `/index/api/record/download`）由 zms 原生提供，zcs_server 通过
`zms_web_api_set_host_dispatch()` 接管 `/index/api/zcs_server/*`。

## 配置边界

配置文件与 zmedia-server 分离，各管一段：

- `conf/config.ini`（zcs_server）：`[zms]`（zms 配置定位 dir/file）、`[storage]`、`[db]`、
  `[callback]`（存储侧回调 on_storage_* / on_record_object；旧名 `[hook]` 兼容）。由 zcs_server 自解析，未知键忽略。
- `conf/zms_config.ini`（zmedia-server）：`[general]` / `[auth]` / `[rtsp]` / `[http]` / `[api]` /
  `[protocol]` / `[record]` / `[play]` / `[proxy]` / `[ssl]` 等，由 `zms_config_load_ini()` 解析。
- 启动只传 `--config conf/config.ini`；组合根据 `[zms]` 定位并加载 zms_config.ini，再把服务端事实
  （externIP / http+rtsp 端口 / `[api] secret`）经 `zcs_settings_apply_zms()` 读入，不在 config.ini
  重复配置。`storage_server_id` 属于 zcs_server，与 zms 的 `media_server_id` 各是各的。

## 门禁

- `ctest -C Release`：5 个存储单测（含 `test_zcs_db`、`test_zcs_sink_gc`）+ 2 个静态检查 + `smoke_e2e` +
  `zcs_record_playback_e2e` + `zcs_crash_recovery_e2e` + `zcs_formats_e2e`。
- `zcs_record_playback_e2e.py`：真实 ffmpeg 推流 → `record/start/query` → VOD HTTP-FLV
  回放（ffprobe 校验 DTS 单调）→ `playback/stop` → `record/delete`；失败时保留 workdir
  并打印服务日志尾部。
- `zcs_crash_recovery_e2e.py`：PS 与 MP4 双通道录制中强杀进程 → 重启（不启动平台）→
  已封口对象可查 → `want=1` 任务自动续录产生新段 → 显式 stop 后重启不再恢复。
- `zcs_formats_e2e.py`：format=2 写 MP4 并 ffprobe/HTTP-FLV 回放；format=3 写
  init+m4s+m3u8，ffprobe 校验 HLS、HTTP 拉取分片；按对象删除并确认文件清理。
- 需要 `ffmpeg`/`ffprobe`，可用 `FFMPEG`/`FFPROBE` 环境变量指定；未安装时 SKIP。
