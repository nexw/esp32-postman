# ESP32-Postman WS 协议 v3（v3-lite）

> 状态：权威草案，2026-12-02  
> 适用：ESP32-Postman 固件 + Node-RED envelope gateway  
> 替代：v2 `role/kind/event/action` 线格式（保留旧路径用于灰度）

## 1. 目标与边界

v3 只解决一件事：**服务器通过一条长连接，让设备执行一次 HTTP 请求并返回结果**。

- 设备无状态：不持久化任务/结果，不排队，不自动重试，不保存业务状态。
- 服务器是状态权威：设备注册、在飞任务、超时、离线、结果关联都在 Node-RED。
- 传输固定为 WebSocket 文本帧；不引入 MQTT/broker。
- 不支持流式/二进制 body；body 与响应都有硬上限。

非目标：OTA、设备端队列、exactly-once、多租户。GPIO 采集不属于核心契约，
仅在 `extras` 构建中作为可选能力存在（见 5.1）。

## 2. 帧格式

所有帧都是单个 UTF-8 JSON 文本消息，顶层字段：

| 字段 | 类型 | 说明 |
|---|---|---|
| `v` | number | 协议版本，固定 `3` |
| `type` | string | `task` / `hello` / `hb` / `result`（extras 另有 `gpio`） |
| `id` | string | 任务关联 ID，仅 task/result 使用 |

未知 `type`、未知字段一律忽略；缺少必需字段的 task 回 `result(status:0,error:"bad_request")`。

## 3. 下行：task

```json
{
  "v": 3,
  "type": "task",
  "id": "req-8f3a2c",
  "http": {
    "method": "POST",
    "url": "http://192.168.1.10:8080/api/ingest",
    "headers": {
      "Content-Type": "application/json"
    },
    "body": "{\"x\":1}",
    "timeout_ms": 5000
  }
}
```

约束：

- `id`：必填，1..63 字节；由服务器生成，设备只回显。
- `http.method`：`GET/POST/PUT/PATCH/DELETE/HEAD/OPTIONS`。
- `http.url`：只允许 `http://` / `https://`，长度 < 512；不自动跟随重定向。
- `http.headers`：可选对象，最多 16 个；name ≤128，value ≤512。
- `http.body`：可选字符串或 JSON 值；JSON 值序列化为紧凑文本；序列化后 ≤16 KB。
- `http.timeout_ms`：可选，500..120000，默认 10000；是单次 HTTP 执行的预算。

## 4. 上行：hello

每次 WS（重）连接成功后立即发送，服务器据此建立 `device_id -> session` 映射。

```json
{
  "v": 3,
  "type": "hello",
  "device_id": "esp32-abc123",
  "fw": "esp32-postman/0.3.0",
  "ip": "192.168.1.5"
}
```

- `device_id` 由 MAC 后 3 字节派生，格式 `esp32-xxxxxx`；不要求 NVS 配置。
- 服务器收到 hello 后把设备置为 `online`；同一 `device_id` 的新 session 顶替旧 session。
- session 发生变化时，该设备旧的 pending 任务应失败（`device_reconnected`），不要等超时。

## 5. 上行：hb

```json
{
  "v": 3,
  "type": "hb",
  "device_id": "esp32-abc123",
  "rssi": -45,
  "heap_free": 123456,
  "uptime_s": 123
}
```

- 固定 30 秒一次；只在 WS 已连接时发送。
- 服务器用到达时间刷新 `last_seen`，并更新 `rssi/heap_free/uptime_s`。
- 超过 90 秒没有 hello/hb，服务器把设备置为 `offline`。
- 心跳到达时服务器应把设备重新置为 `online`（设备可能刚经历一次短暂断链但未重连）。
- 心跳不负责维持 socket；WS 的 PING/PONG 由 `ws_link` 处理。

### 5.1 extras：gpio（可选）

仅 `CONFIG_PM_EXTRAS_ENABLE=y` 且配置了开关引脚时发送；核心构建不会出现该帧。
服务器不认识时可忽略。

```json
{
  "v": 3,
  "type": "gpio",
  "seq": 12,
  "events": [
    {"pin": 4, "level": 1, "edge": "rise", "seq": 12}
  ]
}
```

- `seq`：本次上电后的单调计数，重连后从服务器侧重新建立基线。
- 多路变化可在合并窗口内打成同一帧，`events` 最多 8 条。
- 链路断开期间的变化直接丢弃，不缓存、不补发。

## 6. 上行：result

### 6.1 执行完成（目标返回了 HTTP 状态码）

```json
{
  "v": 3,
  "type": "result",
  "id": "req-8f3a2c",
  "status": 200,
  "headers": ["Content-Type: application/json", "Server: nginx"],
  "body": "{\"ok\":true}",
  "truncated": false
}
```

- `status` > 0：目标 HTTP 状态码，4xx/5xx 也是正常结果。
- `headers`：`"Name: value"` 字符串数组，最多 32 行；超限时 `truncated:true`。
- `body`：响应体文本，最多 8 KB；超限时 `truncated:true`。
- 3xx 原样返回，不跟随。

### 6.2 设备/链路失败（没有目标状态码）

```json
{"v":3,"type":"result","id":"req-8f3a2c","status":0,"error":"busy"}
```

`error` 枚举：

| error | 含义 | 服务器建议映射 |
|---|---|---|
| `busy` | 设备已有在飞任务 | 429 / Retry-After |
| `timeout` | 目标连接/读取超时 | 504 |
| `dns` | 域名解析失败 | 502 |
| `connect` | 连接失败 | 502 |
| `tls` | TLS 握手/校验失败 | 502 |
| `http` | HTTP 客户端内部错误 | 502 |
| `bad_request` | task 字段非法 | 502（服务器 bug） |
| `unsupported_method` | method 不支持 | 502 |
| `bad_url` | URL 非法 | 502 |
| `too_large` | body/响应超限 | 413 / 502 |
| `internal` | 设备内部错误 | 502 |

`status:0` 必须同时有 `error`；`status>0` 不应带 `error`。

## 7. 执行语义

### 7.1 设备侧

- **单飞**：同一时刻最多一个任务；收到第二个 task 时立即回 `busy`，不排队。
- **不持久化**：执行结果发送失败就丢弃；设备重启/断线不会重放。
- **不重试**：设备不自动重发 task 或 result。
- **无去重**：设备不保存 `id` 历史；服务器必须避免盲目重发非幂等请求。

### 7.2 服务器侧

- 每台设备同时最多一个 pending 任务；已有 pending 时对新请求回 429 `device_busy`。
- pending 超时 = `timeout_ms + 2000`；超时回 504 并删除 pending。
- 设备离线时回 503 `device_offline`；离线判定阈值 90 秒。
- 重复/未知 `result.id` 只记录日志，不重复回包。
- 默认**不自动重试**。如果调用方需要重试，必须提供幂等键（例如 `Idempotency-Key` 头），由目标服务去重；网关只负责透传。
- Node-RED 重启后在飞任务丢失；设备会在 5–30 秒内重新 hello 重建注册表。这是可接受的边界，不把状态放回设备。

## 8. 服务器状态机（建议）

```text
WS connect ──wait hello──▶ online
     ▲                        │
     │ hello                  │ hb: last_seen=now
     │                        │ 90s no hb: offline
     └────────────────────────┘

online + task → pending[id] → send WS
result(id) ──▶ pending 命中 → 删除 → 回 HTTP
             └ 未命中 → 日志（重复/未知）
sweep: pending 超时 → 504；设备超时 → offline + 503
```

设备记录建议：

```js
{
  session, status, last_seen,
  fw, ip, rssi, heap_free, uptime_s
}
```

pending 记录建议：

```js
{
  res,            // Node-RED http response 上下文
  device_id,
  due_at,
  sent_at
}
```

## 9. 限制

| 项 | 上限 |
|---|---:|
| WS 单条文本消息 | 32 KB |
| task body | 16 KB |
| 响应 body | 8 KB |
| 请求头 | 16 个 |
| 响应头 | 32 行 |
| HTTP 超时 | 500–120000 ms |
| 单设备在飞任务 | 1 |

超限时设备回 `result(status:0,error:"too_large")` 或 `truncated:true`；不得崩溃或静默截断任务。

## 10. 安全

- 生产使用 `wss://` + 证书校验；`tls_skip=true` 只用于内网/实验室。
- WS 握手带 `Authorization: Bearer <token>`；Node-RED 前置 Caddy/NGINX 校验。
- Node-RED 编辑器不对外暴露；只暴露 `/relay`、`/devices`、`/health`、`/results` 与 WS 路径。
- 设备本质上是内网 HTTP 执行器（SSRF 风险）；网关应对目标 host/port 做 allowlist，至少限制 scheme。
- 不要把同一 token 长期公开在 URL/日志里。

## 11. Node-RED 映射

对外 API：

- `POST /relay`：请求体 `{ "device_id": "...", "http": { ... } }`，同步返回 `{ok, request_id, status, headers, body, truncated}` 或网关错误。
- `GET /devices`：设备注册表（不含 session）。
- `GET /health`：网关健康与计数。
- `GET /results`：最近任务结果历史（环形缓冲，最多 50 条；`?limit=` 返回最新 N 条，默认 20）。匹配成功的 result、重连失败（device_reconnected）与网关超时（timeout）都会记录。

WS 路径：

- v3：`/envelope/v3`（本仓库唯一在用的 flow）
- v2：`/envelope/ws` 仅存在于 `archive/v2-mocks/nodered/` 的旧 flow，用于灰度回滚；不再作为交付物

## 12. 迁移

1. 若现场仍有 v2 设备：单独导入 `archive/v2-mocks/nodered/` 的旧 flow，并让它监听 `/envelope/ws`。
2. 新固件配置 `ws_url` 指向 `/envelope/v3`。
3. 逐台升级设备；v2 设备继续走旧 flow。
4. 全部设备升级后停止旧 flow。
5. 回滚：设备改回 `/envelope/ws` 并刷回 v2 固件；新旧协议不混跑在同一连接上。
