# ESP32-Postman（WS v3）

ESP32 是一个**无状态 HTTP 执行器**：与服务器保持一条 WebSocket 长连接，服务器下发
HTTP 请求任务，ESP32 执行后回传结果。设备只做三件事：

1. **连**：Wi-Fi STA + WS 长连接，连上即发 `hello`；
2. **跑**：单飞执行一条 HTTP 请求（不排队、不持久化、不自动重试）；
3. **报**：回传 `result`，每 30 s 发 `hb` 心跳。

设备不保存任务历史、不做业务判断；**注册表、在飞任务、超时、离线、结果关联全部由
Node-RED 网关负责**。

```
业务 flow ──POST /relay──▶ Node-RED 网关（唯一状态权威）
                                │  ws://.../envelope/v3
                                ▼
                        ESP32-Postman（单飞 HTTP）
                                │
                                ▼
                        目标服务器（LAN/内网 http/https）
```

协议契约：[docs/ESP32_Postman_WS_协议v3.md](docs/ESP32_Postman_WS_协议v3.md)（唯一权威）。

## 状态

| 阶段 | 内容 | 状态 |
|---|---|---|
| Phase 1 | 固件 v3：hello / hb / task / result，单飞 busy | ✅ S3 构建通过 |
| Phase 2 | Node-RED v3 网关：`/relay` `/devices` `/health` `/results` | ✅ 单测全 PASS |
| Phase 3 | fake device v3、echo 目标、NVS 配网脚本、v2 mock 归档 | ✅ |
| Phase 4 | 核心收敛 + extras 拆分；S3/C3 构建 | ✅ S3 核心 / S3 extras / C3 均通过 |
| Phase 5 | 端到端、真机回归、8 h 浸泡 | ⏳ |

## 硬件

- 开发板：**YD-ESP32-23**（ESP32-S3-WROOM-1 N16R8，8 MB flash，2 MB PSRAM）
- 串口：COM9（115200，CH343P）
- 生产目标：**ESP32-C3 4 MB**（单 app 分区，无 OTA）
- 可选 extras：WS2812 状态灯（GPIO48）、BOOT 键配网、GPIO 开关输入

## 构建

环境：ESP-IDF v6.0.2（`C:\esp\v6.0.2\esp-idf`）。

```powershell
. .\scripts\idf-env.ps1
idf.py build                 # 核心固件（不含 extras）
idf.py -p COM9 flash monitor
```

可选外设（AP 配网 / LED / NTP / GPIO 事件）：

```powershell
idf.py -B build-extras -D SDKCONFIG=sdkconfig.extras `
    -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.extras.defaults" build
```

是否启用 extras 由 `sdkconfig.extras.defaults` 里的 `CONFIG_PM_EXTRAS_ENABLE=y`
决定。`main/CMakeLists.txt` 始终注册 extras 源文件（IDF v6 的组件预扫描不支持
按配置条件注册），关闭时这些源文件经 `#if CONFIG_PM_EXTRAS_ENABLE` 编译为空
TU，不会链接进固件。`build-extras` 使用独立配置，不会影响核心 `sdkconfig`。

ESP32-C3 4 MB（单 app 分区，无 OTA）：

```powershell
$env:IDF_TARGET = "esp32c3"
idf.py -B build-c3 -D SDKCONFIG=sdkconfig.c3 `
    -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.c3.defaults" build
```

## 本地联调

三个终端即可跑通全链路：

```powershell
# 终端 A：Node-RED（导入 scripts/nodered/envelope-v3.json）
node-red -p 1880

# 终端 B：目标 HTTP 服务（/echo, /status/<n>, /slow/<sec>）
python scripts\echo_target.py --port 18080

# 终端 C：v3 伪设备（hello → task → result）
python scripts\ws_fake_device_v3.py --url ws://127.0.0.1:1880/envelope/v3 `
    --device-id e2e-fake-01 --hb 10
```

发一条中继请求：

```powershell
curl.exe -s -X POST http://127.0.0.1:1880/relay -H "Content-Type: application/json" `
  --data-raw '{"device_id":"e2e-fake-01","http":{"method":"POST","url":"http://127.0.0.1:18080/echo","headers":{"Content-Type":"application/json"},"body":"{\"x\":1}","timeout_ms":5000}}'
```

网关返回 `{ok,request_id,device_id,status,headers,body,truncated}`；设备忙 429、
离线 503、pending 超时 504、目标错误 502，目标自身的 HTTP 状态放在 200 回包的
`status` 字段里。

`GET /results` 可查最近任务结果历史（最多 50 条，`?limit=` 取最新 N 条）。

单测：

```powershell
node scripts\nodered\flow_unit_v3.js     # 期望 ALL PASS
```

## 配置

配置优先级：NVS `cfg` 命名空间 > Kconfig 默认值。USB 配网：

```powershell
python scripts\provision_nvs.py --port COM9 `
    --wifi-ssid MyNet --wifi-psk secret123 `
    --ws-url ws://192.168.1.10:1880/envelope/v3 --ws-token dev-token
```

| 配置项 | Kconfig / NVS key | 默认 |
|---|---|---|
| Wi-Fi SSID / 密码 | `PM_WIFI_SSID` / `PM_WIFI_PSK`，`cfg/wifi_ssid` `cfg/wifi_psk` | 空 |
| 网关 WS URL | `PM_WS_URL`，`cfg/ws_url` | 空 |
| WS Bearer token | `PM_WS_TOKEN`，`cfg/ws_token` | 空 |
| 跳过 wss/https 证书校验 | `PM_WS_TLS_SKIP_VERIFY`，`cfg/tls_skip` | y |
| 设备 ID | MAC 派生，`cfg/device_id` | `esp32-abc123` |
| HTTP 任务超时 | `PM_HTTP_TIMEOUT_MS` | 10000 ms |
| HTTP 响应体上限 | `PM_HTTP_RESP_BODY_MAX` | 8192 B |
| 是否编译 extras | `PM_EXTRAS_ENABLE` | n |
| AP 配网密码 / 按键 | `PM_PROV_AP_PSK` / `PM_PROV_BTN_GPIO` / `PM_PROV_BTN_HOLD_MS` | extras |
| GPIO 开关输入 | `PM_GPIO_EVT_ENABLE` / `PM_GPIO_SW_PINS` / `PM_GPIO_DEBOUNCE_MS` | extras |

核心配置为空时固件无法自行配网：用 `provision_nvs.py` 写入，或刷 extras 版本走
AP 网页配网（softAP `ESP-Postman-<MAC6>`，http://192.168.4.1/）。

## 目录

```
main/               核心：main.c storage wifi_mgr ws_link http_exec
main/extras/        可选：prov_web gpio_evt health_led ntp_sync
components/         vendored esp_websocket_client
scripts/nodered/    envelope-v3.json（唯一权威 flow）+ flow_unit_v3.js
scripts/            ws_fake_device_v3.py / echo_target.py / provision_nvs.py
docs/               v3 协议（权威）
partitions.csv      8 MB S3 分区表：双 OTA app，无 SPIFFS
partitions_c3.csv   4 MB C3 分区表：单 app，无 OTA
```

## 约束

- 单飞：同一设备同时只执行一条 HTTP，忙时立即回 `busy`。
- 无重试：断线期间的结果直接丢弃；调用方按需重试，非幂等请求请带幂等键。
- 无持久化：Node-RED 重启会丢失在飞请求，设备重连后重新 `hello`。
- 安全：设备可访问任意 http/https 目标，生产环境必须启用 `wss` + token +
  目标 allowlist，并把设备放在受限网段。
