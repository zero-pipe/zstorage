# Zero Cloud Storage (ZCS)

ZCS 是零云存储组件：按通道主动拉流，把视频以 MPEG-PS 写进预分配的槽位文件（`.zslot`），提供录像查询与 RTSP 回放。回放只走 RTSP，平台只下发一个 `rtsp://.../playback/<stream>?start=<ms>` 地址；拖动靠会话 `Range: npt=` 或带新 `?start=` 重连定位。

## 定位

- **做**：PS 录像落盘、关键帧索引、录像查询/删除、节点状态上报、RTSP 回放、平台回调（webhook）。
- **不做**：MP4 点播/录制、HLS/DASH/HTTP-FLV 播放、WebRTC、SRT、ONVIF、GB28181。相关模块已从代码和配置中裁剪。

媒体/协议/会话栈由 zmedia-server 提供，作为 git submodule 放在 `3rdpart/zmedia-server`，通过 `add_subdirectory` 源码内联构建（产出 `zms` 目标及传递依赖 `znet`/`zbase`/`lib*`/`zmedia_core`）。本仓库只保留云存储业务；其它 `3rdpart/` 仅含固定版本 SQLite。

## 构建与运行

首次检出后先拉取子模块。默认使用 `3rdpart/zmedia-server`（未初始化时回退到同级 `../zmedia-server`），也可用 `-DZMS_SOURCE_DIR=<path>` 指向任意 zmedia-server 源码树。改完 zmedia-server 源码后重新构建本工程即生效，无需 install / 拷贝。

```bash
git submodule update --init --recursive
cmake -S . -B build -DZN_BUILD_EXAMPLES=ON
cmake --build build --config Release

# Windows
.\build\examples\Release\zcs.exe --config .\conf\config.ini
# Linux
./build/examples/zcs --config conf/config.ini
```

配置分两份，边界与 zmedia-server 分离：

- `conf/config.ini`（zcs_server 业务）：`[zms]`（zms 配置定位）、`[storage]`（槽位/容量/保留/拉流兜底）、`[db]`（本地 SQLite）、`[callback]`（存储侧回调：节点注册/心跳/封口；旧名 `[hook]` 兼容）。
- `conf/zms_config.ini`（zmedia-server）：流媒体/协议/端口/鉴权/媒体侧 webhook 等；服务端事实（externIP、端口、`[api] secret`、media_server_id）以它为准，zcs_server 启动后自动读取，不再在 config.ini 重复配置。

模板：`conf/config.ini.example` / `conf/zms_config.ini.example`；`cp` 后最小化修改 `externIP` 即可（zms 模板已瘦身成"只改 externIP"）。调优/高级键见参考手册 `conf/zms_config.advanced.example`（按需拷回 zms_config.ini，省略即用默认值）。启动仍只传 `--config conf/config.ini`（内部据 `[zms]` 定位 zms_config.ini）。

## HTTP API

录像与查询：

| 接口 | 说明 |
|------|------|
| `/index/api/zcs_server/record/start` | 创建录制任务（channel + 可选 rtsp_url） |
| `/index/api/zcs_server/record/stop` | 停止录制任务并封口 |
| `/index/api/zcs_server/record/list` | 录制任务列表 |
| `/index/api/zcs_server/record/query` | 按通道和时间段查询录像片段 |
| `/index/api/zcs_server/record/delete` | 按槽位号删除录像 |
| `/index/api/zcs_server/node/status` | 节点状态（容量、用量、活跃任务） |

回放只走 RTSP：平台只下发一个 RTSP 地址即可，无需再调 HTTP 控制面。

```
rtsp://<host>:<rtsp_port>/playback/<stream>?start=<段内相对毫秒>
```

- app 名由 `[record] playback_app` 配置（默认 `playback`）。
- `stream` 末尾连续数字即槽位号（如 `ps_42`、`42`）；数字前须为开头或 `_`。
- `start` 可省略（从段首起播），也可用 RTSP `Range: npt=` 显式定位（客户端拖动时优先采用）。
- 每个 RTSP 会话各自打开独立 play lane（reader + fifo + 偏移），不同客户端可看不同位置，
  互不影响；会话 TEARDOWN 后源在 `reader_count` 归零、经 none_reader 延时后回收。
- DESCRIBE 时按 URL 直接打开对应 `.zslot` 源，全程不经过 HTTP 控制面。

HTTP 回放接口仅为兼容保留（`start` 只登记起始偏移，不做运行中 seek）：

| 接口 | 说明 |
|------|------|
| `/index/api/zcs_server/playback/start` | 定位到片段并登记 VOD 源，返回 RTSP 流名；`start` 为段内相对毫秒 |
| `/index/api/zcs_server/playback/stop` | 请求停止回放源（读者/lane 仍在时延后到空闲回收，不即时释放） |

## 回放链路

```
RTSP DESCRIBE → find_or_open(playback app) → 槽位解析 → vod_source_open(.zslot)
  → 每会话 play lane → file_reader → zslot_demuxer
  → MPEG-PS 解复用 → H.264/H.265/AAC → rtp_play_pump → RTSP 出流
```

录像链路：

```
record/start → 拉流代理(RTSP) → live_ingest → gop_queue
  → egress_zcs_recorder → zcs_writer → 槽位文件 + 关键帧索引
  → 封口回调上报平台
```

## 测试

```bash
ctest --test-dir build -C Release -LE integration
```
