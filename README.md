# dji-dongle-inbox

**English:** A tiny SMS / call inbox that runs *inside* the DJI Cellular Dongle (1st gen, Quectel QDC507). Plug the dongle into an iPad, iPhone or any computer that supports USB Ethernet, open `http://192.168.225.1/` in a browser, and read and send SMS, see incoming calls and signal status. Bark push notifications are optional. No computer is needed in daily use. The docs are in Chinese; `docs/API.md` describes the HTTP API.

> **非官方项目**：与大疆（DJI）、移远（Quectel）、高通（Qualcomm）没有任何关系。安装时会往模块里写入程序和一个开机脚本，可以完整卸载，不刷固件。但改动设备总有风险，请自行判断。

---

把大疆一代 4G 模块（Cellular Dongle，内部是移远 QDC507）当成 iPad 的 4G 网卡用时，SIM 卡收到的短信和来电平时看不到。本项目在模块自带的 Linux 里放一个约 120 KB 的常驻程序 **djagent**。插着模块的设备用浏览器打开 `http://192.168.225.1/`，就能：

- **收短信**：按联系人分会话显示。长短信自动拼接；中文和 emoji 正常显示；验证码会高亮，并带「复制」按钮。
- **发短信**：在会话里直接回复。超过一条的长度时自动分段发送。
- **来电**：页面开着时，顶部弹出来电横幅；同时记录未接来电（模块不接听，也不挂断）。
- **状态**：运营商、制式、频段、信号格数（RSRP、RSRQ、SINR）、数据连接。
- **推送（可选）**：通过 [Bark](https://github.com/Finb/Bark)，iPad 或 iPhone 没打开网页时，也能收到短信和来电的系统通知。验证码可以一键复制；来电通知会持续响铃 30 秒，挂断后变成「未接来电」。
- **添加到主屏幕**：可以像 App 一样全屏打开。不需要开发者账号，没有签名过期的问题。

## 工作原理

```
[iPad / 手机 / 电脑] ──USB（ECM 网卡）── [4G 模块]
  浏览器 http://192.168.225.1/              ├─ 基带：4G、短信、通话
                                            └─ Linux（MDM9607）
                                                 └─ djagent
                                                      ├─ QMI：收短信、收来电事件，读短信 PDU，发短信，读信号
                                                      ├─ HTTP + SSE：网页和实时事件（只监听 192.168.225.1）
                                                      ├─ 存储：/data/djagent/data/*.jsonl
                                                      └─ Bark 推送：经模块自己的 4G → Bark → APNs → iPad
```

- djagent 通过 dlopen 加载模块自带的高通 QMI 客户端库，用 raw 消息和 WMS、Voice、NAS 服务通信。它不占用 USB 的 AT 口，所以模块插在 Mac 上时可以和 [DJOneHub](https://github.com/ZenGeekLabs/DJOneHub) 同时运行。
- 网页是一个原生 HTML/JS 单页，编译时 gzip 压缩后嵌进 djagent，不依赖任何外部资源。

## 兼容性

| 设备 | 能否把模块识别成网卡 | 实测 |
|---|---|---|
| iPad（USB‑C） | 能 | ✅ 全部功能（收发短信、验证码、来电横幅、Bark 推送、添加到主屏幕） |
| iPhone | 支持 USB 以太网 | 未测 |
| Mac | 能 | 只通过 adb 转发测过接口 |
| Android / Linux | 一般支持 | 未测 |
| Windows | 不确定，可能需要驱动 | 未测 |

模块和网络：大疆一代 4G 模块（USB `2ca3:4006`，移远 QDC507，内核 3.18.44，固件编译日期 2024-06-20）。实测用的是中国电信卡，LTE、VoLTE：短信走 IMS（3GPP 格式），来电期间 4G 数据不中断。其他运营商和其他固件版本没有测过。

## 准备工作（只需做一次，要借一台电脑）

1. **把模块的上网方式切到 ECM**。这是 iPad、iPhone 能把模块识别成「以太网」的前提。在 DJOneHub 的 AT 调试页（或任何能给模块发 AT 命令的工具）里发送：
   ```
   AT+QCFG="usbnet",1
   ```
   模块会自动重启。可以用 `AT+QCFG="usbnet"` 读回来确认，应该是 `1`。
2. **给 iPad、iPhone 用时，关掉模块的 USB 音频**，否则 iPad 可能把声音输出切到模块上。用 [DJOneHub-mac-enhanced](https://github.com/rogerbush007-a11y/DJOneHub-mac-enhanced) 的「设置 → 连接模式 → iPhone/iPad 模式」即可。也可以手动把 `AT+QCFG="usbcfg"` 的最后一位改成 0。DJOneHub 在模块重新插回 Mac 时会自动恢复 USB 音频，所以每次从 Mac 换到 iPad 前都要再切一次。
3. 在电脑上准备好 `adb`（Android platform-tools）。模块进入 adb 就是 root，`adb devices` 里显示为 `(no serial number)`。

## 安装

1. 拿到 `djagent`：从 GitHub Releases 下载编好的版本（如果有的话），或者按下面的「构建」步骤自己编译，产物在 `out/djagent`。
2. 模块插在电脑上，在仓库根目录运行：
   ```sh
   deploy/install.sh            # 安装或更新；多个设备时用 ADB="adb -s <serial>" 或 ADB="adb -t <id>" 指定
   ```
   脚本会写入 `/data/djagent/`（程序、守护脚本、数据），并在只读的根分区上加一个开机脚本：临时 remount 成可写，加 `/etc/init.d/djagent` 和 `/etc/rc5.d/S99djagent`，然后改回只读。之后升级程序不会再动根分区。
3. 拔下模块，插到 iPad 上。等设置里出现「以太网」后，用 Safari 打开 `http://192.168.225.1/`，再「分享 → 添加到主屏幕」。

### 卸载

```sh
deploy/uninstall.sh          # 删除程序和开机脚本，保留已存的短信
deploy/uninstall.sh --purge  # 连同数据一起删除
```

只想临时停用的话，在模块上执行 `touch /data/djagent/disabled`。

## Bark 推送（可选）

1. 在 iPad 的 App Store 安装 **Bark**（名为「Bark - Custom Notifications」，开发者 Finb，免费），打开后允许通知，复制首页上的推送地址，形如 `https://api.day.app/xxxx/...`。
2. 在 djagent 网页的「状态」页底部「推送设置」里粘贴这个地址，打开推送并保存，再点「发送测试推送」。
3. 有几个开关可以单独控制：推送短信、推送来电、通知里是否带短信正文。

**隐私**：推送经模块自己的 4G 发给 Bark 服务器，再由 Apple 推送服务送达设备，短信内容会经过这两方。不想让正文出去，可以关掉「带正文」，通知里只显示「收到 1 条短信，来自 …」；也可以自建 [bark-server](https://github.com/Finb/bark-server)，把地址换成自己的服务器。Bark 的 key 以明文存在模块的 `/data/djagent/data/push.json`（权限 0600）。

## 使用须知

- **模块自带的短信存储只有 23 条**。插在 iPad 上时没有别的程序去清理，存满后就收不到新短信。所以安装后默认开启自动清理（`DJAGENT_PRUNE_ME=1`）：超过 80% 时，删除最旧的、且已经存进 djagent 的短信。删的只是模块存储里的那份，网页里照常能看到。
- **iPadOS 有线网络优先**：模块插着时，即使连着 Wi‑Fi，iPad 也会优先走模块的 4G，流量走 SIM 卡。
- 网页只监听 `192.168.225.1:80`，也就是模块和主机之间的 USB 网卡，从 4G 公网侧访问不到。没有登录密码：能用 USB 插上模块的人，就能看到短信。
- 发短信时，后台会阻塞到发送完成（通常约 1 秒，最长 50 秒）。这期间网页其他操作会暂停。
- 模块刚开机、时钟还没同步时，系统时间是 1980 年，这期间记下的来电时间会出错。短信用的是短信自带的时间戳，不受影响。
- 运行日志在模块的 `/tmp/djagent.log`（上限 256 KB，重启后清空）。

## 构建

交叉编译需要 [zig](https://ziglang.org/download/)（0.17.1 测试通过），可以在 macOS 或 Linux 上编译。目标平台是 `arm-linux-gnueabi.2.22`（armel 软浮点，glibc 2.22）。

```sh
./build.sh              # out/djagent
./build.sh qmicli       # out/qmicli：在模块上调试 QMI（status / routes / scan / watch / encode / send）
./build.sh djagent-mock # out/djagent-mock：假数据后端，跑在模块上
./build.sh host-mock    # out/host-mock：假数据后端，跑在本机，用来开发网页
./build.sh all
REMOTE=user@linux-host RZIG=/path/to/zig ./rbuild.sh   # 本机没有 zig 时，在远端编译并拷回
```

注意：必须带 `-Wl,-z,lazy` 链接（build.sh 已经加上）。zig 默认用 BIND_NOW 链接，引用 `stderr` 这类 libc 数据符号的程序在模块的 glibc 2.22 上会在进入 main 之前崩溃（exit 139）。

### 测试

```sh
tests/run.sh   # C 单元测试（ASan/UBSan）+ 网页逻辑测试 + 用 node 驱动 host-mock 的界面测试，不需要模块
```

开发网页时：`DJAGENT_CURL=tests/fake_curl.sh out/host-mock -l 127.0.0.1:8088 -d /tmp/djagent-mock-data`，然后在浏览器打开 `http://127.0.0.1:8088/`。`DJAGENT_CURL` 让推送走假 curl，不会真的发出去。

## 目录

| 路径 | 内容 |
|---|---|
| `src/` | djagent：HTTP/SSE（`http_main.c`）、QMI 后端（`backend_qmi.c`、`qmi_link.c`）、PDU 编解码（`pdu.c`）、存储（`store.c`）、Bark 推送（`push.c`）、假后端（`backend_mock.c`）、调试工具（`tool_qmicli.c`） |
| `web/` | 网页（编译时嵌入） |
| `deploy/` | `install.sh`、`uninstall.sh`、守护脚本 `run.sh`、开机脚本 `djagent.init` |
| `tests/` | 单元测试与界面测试 |
| `tools/` | `embed.py`（打包网页）、`mkicon.py`（生成图标） |
| `docs/API.md` | HTTP 接口 |
| `docs/QMI_NOTES.zh.md` | QMI 调研笔记：消息格式、PDU 解码要点、资料来源 |

## 致谢

- [DJOneHub](https://github.com/ZenGeekLabs/DJOneHub) 和 [DJOneHub-mac-enhanced](https://github.com/rogerbush007-a11y/DJOneHub-mac-enhanced)：Mac 端的模块管理工具，让大疆 4G 模块当网卡用这件事变得可行。
- [ModemDeck](https://github.com/human-agent65535/ModemDeck)：记录了 QDC507 的 usbnet 取值和刷机风险。
- [libqmi](https://gitlab.freedesktop.org/mobile-broadband/libqmi)：QMI 消息定义的主要参考资料。
- [Bark](https://github.com/Finb/Bark)：iOS 推送。

## 许可证

[MIT](LICENSE)
