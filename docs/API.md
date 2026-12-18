# djagent：模块内常驻程序的接口约定

djagent 是跑在大疆 4G 模块（移远 QDC507，MDM9607，Linux 3.18，glibc 2.22，armel）Linux 侧的单进程常驻程序：
- 通过 QMI 收短信 / 来电事件、读短信 PDU、发短信、读信号；
- 自带 HTTP 服务，插着模块的设备用浏览器打开 `http://192.168.225.1/` 即可使用（模块用 ECM 网卡把自己设成 192.168.225.1，主机从 DHCP 拿 .20–.30）。

分层：

| 文件 | 负责 |
|---|---|
| `src/http_main.c`、`src/jparse.c` | main()、poll 主循环、HTTP/SSE、静态页、请求体 JSON 解析 |
| `src/backend.h` | HTTP 层 ↔ 调制解调器层的接口 |
| `src/backend_qmi.c`、`src/qmi_link.c`、`src/pdu.c`、`src/store.c` | 真后端：QMI、PDU 编解码、jsonl 持久化 |
| `src/backend_mock.c` | 假数据后端，开发前端用 |
| `src/push.c` | Bark 推送：配置、队列、调 curl，由 http_main 驱动，两个后端共用 |
| `src/sbuf.c` | 可增长缓冲区、JSON 字符串转义 |
| `web/` + `tools/embed.py` | 前端单页，构建时 gzip 后嵌进二进制 |

## 运行约定

- 命令行：`djagent [-l 192.168.225.1:80] [-d /tmp/djagent]`。`-l` 默认 `192.168.225.1:80`；`-d` 是数据目录（默认 `/tmp/djagent`；`deploy/install.sh` 安装后用 `/data/djagent/data`）。
- 只绑 bridge0 的地址（默认 192.168.225.1），不绑 0.0.0.0，避免从 4G 公网侧可达。启动时 bridge0 还没地址就每 3 秒重试 bind。
- 单线程主循环（poll）。QMI 指示回调在 QCCI 自己的线程里，只允许把数据拷进队列 + 写 pipe 唤醒主循环；不得在回调里做同步 QMI 请求（会死锁）。
- 内存预算：常驻 RSS ≤ 2 MB（模块 Linux 侧 MemFree 只有 ~2.7 MB，MemAvailable ~16 MB）。不要大静态数组。
- SIGTERM 干净退出（释放 QMI client）。日志写 stderr，一行一条，带时间。

## HTTP 接口

所有 JSON 用 UTF-8，时间一律 ISO 8601 带时区（北京时间 `+08:00`，模块系统时钟是 UTC，自己加 8 小时）。未知字段给 `null`，不要省略键。错误返回 4xx/5xx + `{"ok":false,"error":"中文说明"}`。

### `GET /`、`GET /<静态文件>`
嵌入的前端页面。`index.html` 设 `Cache-Control: no-cache`。

### `GET /api/status`
```json
{
  "ok": true,
  "time": "2026-12-18T15:30:00+08:00",
  "uptime_s": 1234,
  "modem": {"operator": "中国电信", "rat": "LTE", "band": "B3", "rsrp": -95, "rsrq": -10, "sinr": 12.5, "rssi": -65, "bars": 4, "registered": true, "ims": true},
  "data": {"connected": true, "ipv4": "10.1.2.3"},
  "agent": {"version": "0.1.0", "rss_kb": 900, "store_dir": "/tmp/djagent", "sms_count": 12, "call_count": 3, "me_used": 3, "me_total": 255,
            "push": {"enabled": true, "has_key": true, "queued": 0, "last_ok": "2026-12-18T15:29:10+08:00", "last_error": null}}
}
```
`bars` 0–5，按 RSRP 换算：≥-85→5，≥-95→4，≥-105→3，≥-115→2，≥-125→1，否则 0。
`agent.push` 见下面「推送」；`queued` 含正在发送的那条，`last_error` 在下一次推送成功后清空。

### `GET /api/sms?since=<id>&limit=<n>`
返回 id > since 的短信，按 id 升序；`since` 缺省 0，`limit` 缺省 500、上限 2000。
```json
{"ok": true, "messages": [
  {"id": 12, "peer": "+8613800138000", "dir": "in", "ts": "2026-12-18T15:04:45+08:00",
   "body": "test 2", "parts": 1, "status": "received"}
], "last_id": 12}
```
- `id`：djagent 自己的存储里单调递增，不是模块存储索引。
- `dir`：`in` / `out`。`status`：`received`（收）、`sending` / `sent` / `failed`（发）。长短信拼好后算一条，`parts` 为分段数；超过 10 分钟仍缺段，就把已有分段按顺序拼起来入库，`status` 记 `partial`。

### `POST /api/sms/send`
请求 `{"to": "+8613800138000", "body": "你好"}`。号码允许 `+`、数字，长度 3–20。正文 1–1000 个字符。
成功 `{"ok": true, "id": 13}`（入库后的 id，`dir: out`，`status: sent`）；失败 `{"ok": false, "error": "...", "id": 13}`（也入库，`status: failed`）。同步阻塞，最长 60 秒。

### `POST /api/sms/delete`
请求 `{"ids": [1, 2]}` → `{"ok": true, "deleted": 2}`。只删 djagent 自己存储里的，不碰模块存储。

### `GET /api/calls?since=<id>&limit=<n>`
```json
{"ok": true, "calls": [
  {"id": 3, "number": "+8613800138000", "dir": "in", "start": "2026-12-18T15:06:05+08:00",
   "end": "2026-12-18T15:06:27+08:00", "answered": false}
], "last_id": 3}
```
进行中的来电 `end` 为 `null`。模块不接听，来电一律 `answered: false`。

### `GET /api/events`（Server-Sent Events）
`Content-Type: text/event-stream`，连接常开。事件：
- `event: sms` + `data: <短信对象>`：新收到或新发出的短信。
- `event: call` + `data: {"id":3,"number":"...","state":"ringing"|"ended","start":"...","end":null}`。
- `event: status` + `data: <与 /api/status 相同的对象>`：每 30 秒一次，或有变化时。
- 每 15 秒发一行注释 `: ping` 保活。
最多同时 4 个 SSE 连接，超出时关掉最旧的。

## 推送（Bark）

收到短信或来电时，模块用自己的 4G 调 `/usr/bin/curl`（环境变量 `DJAGENT_CURL` 可换路径）向 Bark 服务器发 `POST <server>/push`，iPad 上的 Bark App 弹出系统通知；网页不用开着。配置存在 `<数据目录>/push.json`（权限 0600）：
```json
{"enabled": true, "server": "https://api.day.app", "key": "<Bark key>", "sms": true, "call": true, "body": true}
```
没有这个文件时：`enabled` 为 false，没有 key，`sms`、`call`、`body` 为 true。

### `GET /api/push`
```json
{"ok": true, "enabled": true, "server": "https://api.day.app", "key": "****St9z", "has_key": true,
 "sms": true, "call": true, "body": true,
 "queued": 0, "last_ok": "2026-12-18T15:29:10+08:00", "last_error": null, "last_error_at": null,
 "sending": false, "retry_in_s": null,
 "test": {"id": 2, "state": "ok", "error": null, "at": "2026-12-18T15:29:10+08:00"}}
```
- `key` 打码，只露后 4 位；没设置时为 `null`。完整 key 不会从任何接口读出来。
- `retry_in_s`：队列在退避等待时，离下次重试的秒数；否则 `null`。
- `test`：最近一次测试推送，没测过为 `null`；`state` 为 `pending` / `ok` / `error`。

### `POST /api/push`
请求体里只放要改的字段，没写的不变：
```json
{"key": "https://api.day.app/<key>/这里改成你自己的推送内容", "enabled": true}
```
- `key`：Bark key，或者 Bark App 里显示的完整地址（`https://api.day.app/<key>/…`、`api.day.app/<key>`、自建服务器 `https://host[:port][/前缀]/<key>/…` 都行），完整地址会同时改 `server`。空字符串表示删除 key。认不出时 400。
- `server`：只改服务器，`http://` 或 `https://` 开头；空字符串恢复默认 `https://api.day.app`。
- `enabled`、`sms`、`call`、`body`：布尔值。`body` 为 false 时通知里不带短信正文，只写「收到 1 条短信，来自 xxx」。
成功返回和 `GET /api/push` 一样的对象。先写临时文件、fsync，再 rename。关掉推送或删掉 key 时，清空待发队列；关掉短信或来电时，只清掉对应的那类。

### `POST /api/push/test`
请求体 `{}`。立即返回 `{"ok": true, "test_id": 3, "waiting": false}`，不等结果（`waiting` 为 true 表示前面还有一条推送正在发，最多 20 秒）。前端每秒查一次 `GET /api/push`，直到 `test.id` 等于 `test_id` 且 `state` 不是 `pending`。没有 key 时 400。`enabled` 为 false 也能测试。

### 推送内容
| 事件 | title | body | 其他字段 |
|---|---|---|---|
| 收到短信（`dir: in`） | 短信里的【签名】，没有就用号码（`+86 138 0013 8000` 格式） | 短信正文，超过 1200 字节截断加「…」 | `group: 短信`，`level: timeSensitive`；识别出验证码时加 `copy: <验证码>`、`autoCopy: "1"` |
| 收到短信，`body: false` | `新短信` | `收到 1 条短信，来自 <签名或号码>` | 同上，不带 `copy` |
| 来电响铃 | `来电：<号码>` | `正在响铃` | `group: 来电`，`level: timeSensitive`，`call: "1"`（Bark 循环响铃 30 秒） |
| 来电结束 | `未接来电：<号码>` | `15:06 来电，响铃 22 秒` | 和响铃那条用同一个 `id`，Bark 会用它替换响铃那条通知；响铃那条已送达时 `level: passive`（不再亮屏响铃），否则 `timeSensitive` |
| 测试 | `djagent 测试推送` | 说明文字和时间 | `group: 测试` |

所有推送都带 `url`（`http://<监听地址>/`，点通知打开网页）和 `id`（短信 `djsms-<id>-<ts>`，来电 `djcall-<id>-<start>`）。验证码识别和网页里的 `findCode()` 是同一套规则（C 移植，`tests/code_cases.tsv` 两边共用）。

规则：
- 只推收到的短信。启动扫描补进来的旧短信，时间戳早于 24 小时的不推；模块时钟还没同步（早于 2024 年）时无法判断，照推。
- 同时只跑一个 curl（`-m 20`，25 秒没结束就 SIGKILL）。JSON 从 stdin 传给 curl，key 和正文都不出现在命令行里。
- HTTP 2xx 算成功。curl 出错、HTTP 429 或 5xx 算暂时失败：这条放回队首，等 10 秒、20 秒……最长 10 分钟再试，每次等待只试一次。其他 4xx 说明 key 或服务器不对：清空队列，错误写进 `last_error`。
- 队列在内存里，最多 50 条，满了丢最旧的；进队超过 24 小时还没发出去的丢掉；重启后不保留。

## 模块存储与 DJOneHub 共存

- 新短信默认存在模块 ME 存储里。模块插在 Mac 上时 DJOneHub 每 8 秒用 AT `+CMGD` 清 ME；插在 iPad 上时没人清，会攒满。
- djagent 收到新短信事件后 raw read → 解码 → 写自己的存储（按 PDU 哈希去重），**不立刻删 ME**，以免抢走 DJOneHub 的消息。ME 已用超过 80% 时，删最旧的、且已入库的那些。
- 启动时把 ME 和 SIM 里现有的短信都扫一遍并去重入库，补上 djagent 没运行时收到的。
