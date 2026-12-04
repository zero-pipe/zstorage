# zcs_server 对外接口文档

本目录由 `gen_api_doc.py` 生成，包含两份等价内容：

| 文件 | 用途 |
|---|---|
| `index.html` | 自包含静态文档（浏览器直接打开，左侧目录 + 详情） |
| `zcs_server-api.postman_collection.json` | Postman v2.1 集合，**可直接导入** |

重新生成：
```bash
python docs/api/gen_api_doc.py
```

## 导入 Postman

1. Postman → Import → 选择 `zcs_server-api.postman_collection.json`。
2. 打开集合变量，按现场修改：
   - `baseUrl`：`http://<host>:<http_port>`（默认 `http://127.0.0.1:8180`）
   - `host`：设备/IP（用于 RTSP/FLV 出流地址）
   - `secret`：`[api] secret`；若未配置，多数接口仅接受本机连接
   - `channel` / `stream` / `slot` / `start` / `end`
3. 除 `/index/api/system/health` 外，所有 `/index/api/*` 都自动带上 `secret` 查询参数。

## 鉴权约定

- `[api] secret` 非空：请求需带 `?secret=<secret>`。
- `[api] secret` 为空：WebAPI 只接受**本机连接**。
- 推/拉流的 token 鉴权走 `[auth]` 配置与 `/index/api/auth/tokens` 同步，不是这里的 `secret`。

## 典型流程

1. 录制：`zcs_server/record/start?channel=ch01[&url=rtsp://...]`（不给 url 时默认从 `[storage] pull_host:pull_port` 的 `/live/<channel>` 拉）。
2. 查询：`zcs_server/record/query?channel=ch01&start=<ms>&end=<ms>` → 得到 `slot` 与段起止（UTC ms）。
3. 回放：
   - RTSP：`rtsp://<host>:8654/playback/<channel>_<slot>?start=<段内相对ms>`
   - HTTP-FLV：`http://<host>:8180/playback/<channel>_<slot>.flv?start=<ms>&end=<ms>`
   - WS-FLV：`ws://<host>:8180/playback/<channel>_<slot>.flv?start=<ms>&end=<ms>`

> “查某时刻 T 前后 10 秒”：
> `rel_start = clamp((T-10000) - slot.start_utc, 0, dur)`，
> `rel_end = clamp((T+10000) - slot.start_utc, 0, dur)`。

## 说明

- 所有控制面接口为 **GET + Query 参数**，返回统一 `{"code":..,"msg":..,"data":..}`。
- 响应码：`0` 成功 / `-1` 通用错误 / `-100` 鉴权失败 / `-300` 参数错误 / `-500` 未找到。
- `media/*`、`proxy/*`、`rtp/*`、`record/*`、`system/*` 为 ZLM 兼容接口，字段细节以实际返回为准。
