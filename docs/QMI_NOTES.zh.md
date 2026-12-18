# QMI 原始消息规格：QDC507（MDM9607）上用 QCCI raw 接口收短信与来电

- 日期：2026-12-18
- 适用：移远 QDC507（MDM9607，Linux 3.18，glibc 2.22，armel 软浮点），程序用 dlopen 加载模块自带的 `libqmi_cci.so.1` 和 `libqmiservices.so.1`，通过 raw 接口与 WMS、Voice 通信。
- 这是开发前的调研笔记。实际实现见 `src/qmi_link.c`、`src/backend_qmi.c`、`src/pdu.c`；与本文不一致处以代码和下面的实测为准。
- **后来在模块上实测的结果**（覆盖本文的推断）：`libqmi_cci.so.1` 导出 `qmi_client_*`；服务对象版本三元组 WMS v01 `(1,0x18,6)`、Voice v02 `(2,0x4D,6)`、NAS v01 `(1,0xBA,6)`；raw 响应只含 TLV（Set Event Report 响应 7 字节 `02 04 00 00 00 00 00`）；List Messages 只发必选 TLV 返回 `MissingArgument`，须带 mode TLV 0x11；中国电信 VoLTE 短信为 3GPP 格式（format 0x06，`sms_on_ims=1`）；ME（NV）只有 23 个短信位。
- 证据等级：**【已证实】** 读到了源码或官方 IDL 原文；**【推断】** 由源码推导，或从别的版本外推；**【待实测】** 必须在模块上确认。
- 来源都钉在具体 commit 上，链接见第 6 节。正文用方括号缩写引用，例如 [Q24-common.c#L944]。
- 本文没有连接或操作任何设备。附录里的 C 代码在本机 macOS 上用 clang 编译过，PDU 解码器另外在 ASan/UBSan 下跑过 8 组测试向量；没有在模块上运行过。

---

## 结论先行

| # | 结论 | 等级 |
|---|---|---|
| 1 | `qmi_client_send_raw_msg_sync` 的 req/resp 缓冲**只含 TLV**。库在发送时自己加 7 字节 QCCI 头（`cntl_flag u8, txn_id u16, msg_id u16, msg_len u16`），收到响应后先去掉头再拷给调用者。响应超过 `resp_buf_len` 时被**静默截断** | 已证实（两个版本的 QCCI 源码一致） |
| 2 | `qmi_client_ind_cb` 拿到的 `ind_buf` 是**原始 TLV**（已去头），不需要 decode；回调返回后缓冲即被 `free` | 已证实 |
| 3 | **不符合预期：`qmi_client_os_params` 的大小随版本变化。** 2011–2016 版是 `{u32,u32,pthread_cond_t,pthread_mutex_t}`，在 armel glibc 2.22 上占 80 字节；2024 年 BSD 版多了 `clock` 和 `pthread_condattr_t`，占 96 字节。模块上是哪一版还不知道。好在读过的两个版本里，`qmi_client_init_instance` 都**不读也不写**调用者传入的 os_params。做法：传一块 256 字节、8 字节对齐、零初始化、进程级生命周期的缓冲 | 布局与用法已证实；模块版本待实测 |
| 4 | **不符合预期：`*_get_service_object_internal_v0N(maj, min, tool)` 是严格相等比较。** minor 必须和模块上那份 `libqmiservices` 编译时的值完全一致，否则返回 NULL。公开源码里的 minor（WMS 0x17、Voice 0x39、NAS 0x92，来自 msm8996）只能作参考。做法：运行时对 minor 0..255 穷举（函数无副作用，开销可忽略） | 比较逻辑已证实；模块值待实测 |
| 5 | **不符合预期：Get/Set Routes 的编号容易记反。** Set Routes = 0x0032，Get Routes = 0x0033（libqmi 和高通 IDL 一致）。Set Routes 改的是整个调制解调器的短信路由，会影响 AT 侧（DJOneHub）收短信，**不要调用**；Get Routes 只读，可以用来诊断 | 编号已证实；全局影响为推断 |
| 6 | **不符合预期：List Messages 的可选 TLV 编号，libqmi 和高通 IDL 对不上**：libqmi 是 tag=0x11、mode=0x12，高通 IDL 是 tag=0x10、mode=0x11。建议只发必选的 0x01 | 两份来源均已证实，哪份对待实测 |
| 7 | Raw Read 返回的 GW 数据**带 SMSC 前缀**；Event Report 里的 transfer-route 数据（TLV 0x11）按 ModemManager 的实现**不带** SMSC 前缀 | Raw Read 已证实；transfer-route 已证实（MM 代码），本模块待实测 |
| 8 | Raw Read 的 "SMS on IMS" 请求 TLV（0x11）在 IDL minor 9 起已废弃，不要发 | 已证实（IDL 注释） |
| 9 | **不符合预期：** qmi_client.h 并不都是 BSD 许可。实际上 2011–2016 版的 qmi-framework 头文件写的是 "Qualcomm Proprietary and Confidential"；BSD-3-Clause 的是 2024 年开源的 `qualcomm/qmi-framework`，而它把绝大多数函数改名成了 `qmi_cci_*`（只有 `qmi_client_send_raw_msg_sync` 保留原名）。模块上的旧库应仍导出 `qmi_client_*` | 许可与改名已证实；模块导出名待实测 |
| 10 | 回调跑在该 client **自己的读线程**里：在回调里对同一 client 调 `*_sync` 只能等到超时；在回调里调 `qmi_client_release` 会 join 自己而死锁。回调只做拷贝，再交给主线程处理 | 线程结构已证实；两种后果为推断 |
| 11 | 中国电信 VoLTE 下，短信可能是 3GPP2（CDMA）格式。看 Raw Read 响应的 `format`：0x06 走第 4 节；0x00 是 3GPP2 承载数据，本文不覆盖 | 待实测 |

---

## 0. 通用：QMI TLV 线格式

| 项 | 内容 | 等级与来源 |
|---|---|---|
| 消息体 | 若干 TLV 首尾相接，顺序不保证 | 已证实 [L-wms]、[Q24-idl.c#L1494] |
| TLV | `type u8` + `length u16 小端` + `value[length]` | 已证实 [Q24-idl.c#L1494-L1500]（先写 BYTE0 再写 BYTE1） |
| 整数 | 一律小端 | 已证实 [L-wms]、[Q24-idl.c] |
| 响应结果 | 每个响应都有 TLV 0x02，值为 `u16 result`（0 成功、1 失败）+ `u16 error`（QMI 协议错误码） | 已证实 [L-common] |
| 未知 TLV | 解码方忽略 type≥0x10 的未知可选 TLV；type<0x10 的未知 TLV 报 `UNKNOWN_MANDATORY_TLV` | 已证实 [Q24-idl.c#L996-L1010] |
| 结构体内的数组 | 长度前缀默认 u8；IDL 标 `SZ_IS_16` 时为 u16；标 `SZ_IS_32` 时为 4 字节（低 2 字节有效） | 已证实 [Q24-idl.c#L557-L600] |
| 字符串 | 单独占满一个 TLV 时没有长度前缀（长度即 TLV length）；在结构体内时前缀 u8 | 已证实 [L-vstr#L69-L77]、[Q24-idl.c#L562] |
| 常用错误码 | 17 MissingArgument，26 NoEffect，48 InvalidArgument，49 InvalidIndex，50 NoEntry，52 DeviceNotReady，94 NotSupported | 已证实 [L-err] |

---

## 1. QCCI C API

### 1.1 库、符号与初始化

| 项 | 内容 | 等级与来源 |
|---|---|---|
| 库 | `libqmi_cci.so.1`（QCCI 客户端），`libqmiservices.so.1`（IDL 生成的服务对象）。依赖由动态链接器自动拉起 | 已在模块上实测 |
| 打开方式 | `dlopen(..., RTLD_NOW \| RTLD_GLOBAL)`，先 cci 后 services | 推断 |
| 框架初始化 | `dlopen` 时由库的构造函数自动完成（旧版 `qmi_fw_cci_init` → `qmi_cci_init()` + 启动 IPC Router 传输；2024 版同类构造函数叫 `qcci_fw_init`），**不需要也不存在**公开的初始化调用 | 已证实 [M-target.c#L138-L142]、[Q24-os.c#L136] |
| 传输 | MDM9607 应用侧通过 IPC Router（`AF_MSM_IPC` 套接字）连到调制解调器上的服务；每个 client 一个套接字、一个读线程 | 已证实 [M-ipcr.c#L246]、[M-ipcr.c#L287]；本模块推断 |
| 函数符号 | `qmi_client_init_instance`、`qmi_client_send_raw_msg_sync`、`qmi_client_release`、`qmi_client_register_error_cb` | 已证实（旧版名）[QOLD-client.h]；模块导出待实测 |
| 先例 | 有开源项目以同样方式（dlopen + dlsym）调用 QCCI | 已证实 [QOLD-readmac2.c] |

### 1.2 类型与常量

| 名字 | 定义 | 等级与来源 |
|---|---|---|
| `qmi_client_type` | `typedef struct qmi_client_struct *qmi_client_type;`（不透明指针） | 已证实 [QOLD-client.h]、[Q24-cci.h#L44] |
| `qmi_idl_service_object_type` | `typedef struct qmi_idl_service_object *qmi_idl_service_object_type;` | 已证实 [QOLD-idl.h]、[Q24-idl.h#L52] |
| `qmi_client_error_type` | 旧版 `typedef int`；2024 版是取值相同的 enum `qmi_cci_error_type` | 已证实 [QOLD-client.h]、[Q24-cci.h#L26-L42] |
| `qmi_service_instance` | `typedef unsigned int qmi_service_instance;` | 已证实 [QOLD-client.h]、[Q24-cci.h#L64] |
| `QMI_CLIENT_INSTANCE_ANY` | `0xffff` | 已证实 [QOLD-client.h]、[Q24-cci.h#L48] |
| `QMI_NO_ERR` | `0`；其他错误码见 `qmi_min.h` | 已证实 同上 |
| `qmi_client_os_params` | 见 1.6 | — |

### 1.3 函数原型（旧版 `qmi_client_*`，即模块上应有的名字）

全部【已证实】，出自 [QOLD-client.h]，与 [M-cci.c] 的实现一致：

```c
qmi_client_error_type qmi_client_init_instance(
    qmi_idl_service_object_type service_obj,
    qmi_service_instance        instance_id,   /* QMI_CLIENT_INSTANCE_ANY */
    qmi_client_ind_cb           ind_cb,
    void                       *ind_cb_data,
    qmi_client_os_params       *os_params,
    uint32_t                    timeout,       /* 毫秒；0 = 一直等到服务出现 */
    qmi_client_type            *user_handle);

qmi_client_error_type qmi_client_send_raw_msg_sync(
    qmi_client_type  user_handle,
    unsigned int     msg_id,
    void            *req_buf,
    unsigned int     req_buf_len,
    void            *resp_buf,
    unsigned int     resp_buf_len,
    unsigned int    *resp_buf_recv_len,         /* 旧版要求非 NULL */
    unsigned int     timeout_msecs);            /* 0 = 不超时 */

qmi_client_error_type qmi_client_release(qmi_client_type user_handle);

qmi_client_error_type qmi_client_register_error_cb(
    qmi_client_type      user_handle,
    qmi_client_error_cb  err_cb,
    void                *err_cb_data);
```

补充细节：

| 项 | 内容 | 等级与来源 |
|---|---|---|
| `init_instance` 内部流程 | 先 `get_service_instance`，找到就直接 `qmi_client_init`；找不到就建一个 notifier，等服务出现或超时，返回 `QMI_TIMEOUT_ERR` | 已证实 [M-cci.c#L2492-L2557]、[Q24-common.c#L2611-L2666] |
| `send_raw_msg_sync` 参数检查 | 旧版：`resp_buf` 或 `resp_buf_recv_len` 为 NULL 时返回 `QMI_INTERNAL_ERR`；`req_buf_len>0` 而 `req_buf==NULL` 时同样报错。`req_buf_len==0` 时 `req_buf` 可以为 NULL（例如 Get Routes） | 已证实 [M-cci.c#L1881-L1903] |
| 返回值含义 | `QMI_NO_ERR` 只表示收到了响应，业务结果要看响应里的 TLV 0x02 | 已证实 [M-cci.c#L1293-L1297]（raw 事务不解析内容，直接置 `QMI_NO_ERR`） |
| `release` | 内部调用 `release_async` 后**无超时等待**释放完成 | 已证实 [M-cci.c#L2090-L2116] |
| `register_error_cb` | 只对已连接的 client 有效；服务端退出（例如调制解调器重启）时回调，错误码一般是 `QMI_SERVICE_ERR` | 已证实 [QOLD-client.h] 注释；错误码取值为推断 |

### 1.4 回调签名

```c
typedef void (*qmi_client_ind_cb)(qmi_client_type user_handle, unsigned int msg_id,
                                  void *ind_buf, unsigned int ind_buf_len, void *ind_cb_data);
typedef void (*qmi_client_error_cb)(qmi_client_type user_handle,
                                    qmi_client_error_type error, void *err_cb_data);
```

| 问题 | 答案 | 等级与来源 |
|---|---|---|
| `ind_buf` 是原始 TLV 还是要先 decode？ | **原始 TLV**，库已去掉 7 字节头。头文件注释原文是 "Pointer to the raw/undecoded indication"。实现里先 `buf += QMI_HEADER_SIZE`，再按 `cntl_flag==0x04` 分到 `ind_cb(handle, msg_id, msg_len ? buf : NULL, msg_len, data)` | 已证实 [QOLD-client.h]、[M-cci.c#L1226-L1250]、[Q24-common.c#L986] |
| `ind_buf` 的生命周期 | 读线程为每个包 `calloc` 一块缓冲，回调返回后立即 `free`，需要的话在回调里拷贝 | 已证实 [M-ipcr.c#L128-L166] |
| 回调在哪个线程 | 该 client 自己的读线程（每个 client 一个） | 已证实 [M-ipcr.c#L100]、[M-ipcr.c#L287] |
| 回调里能否同步发送 | 不要。这个 client 的响应也由同一读线程处理，回调阻塞时响应无法送达，只能等到超时 | 推断（依据上一行） |
| 回调里能否 release | 不能。release 无超时等待，传输关闭时 `pthread_join` 读线程，即 join 自己 | 线程结构已证实 [M-ipcr.c#L370-L379]；死锁为推断 |

### 1.5 raw 接口的缓冲格式（重点）

**结论：请求和响应都只有 TLV，不含 QMI 头。**【已证实】

- 发送时，库按 `req_buf_len + 7` 分配缓冲，用 `encode_header(buf, QMI_REQUEST_CONTROL_FLAG=0x00, txn_id, msg_id, req_buf_len)` 写 7 字节头，再把调用者的 `req_buf` 原样拷到头后面。见 [M-cci.c#L1915-L1951]、[Q24-common.c#L1329-L1345]。
- 头格式：`cntl_flag u8 | txn_id u16 | msg_id u16 | msg_len u16`，`QMI_HEADER_SIZE = 7`；`cntl_flag` 请求 0x00、响应 0x02、指示 0x04。见 [Q24-hdr#L17-L20]、[Q24-hdr#L102-L131]。这是 IPC Router 上的 QMI 头，**不是** USB QMUX 的 6 字节 QMUX 头加 `ctl/txn/msgid/len`。
- 接收时，`buf += 7; len -= 7`，然后对 raw 事务 `memcpy(rx_buf, buf, MIN(len, rx_buf_len)); reply_len = MIN(...)`。见 [M-cci.c#L1233-L1297]、[Q24-common.c#L940-L945]。所以 `resp_buf` 太小时会被截断而不报错。建议 WMS 用 1 KB、Voice 用 4 KB。
- 实测验证法【待实测】：Set Event Report 成功时，`*resp_buf_recv_len` 应为 7，内容 `02 04 00 00 00 00 00`。如果是 14 并以 `02 xx xx 01 00 07 00` 开头，说明拿到的是带头的数据。注意头里响应的 `cntl_flag` 恰好也是 0x02，只看第一个字节分辨不出来。

### 1.6 `qmi_client_os_params`（重点）

**两份已知定义**【已证实】：

| 版本 | 定义 | armel glibc 2.22 上的大小与偏移 | 来源 |
|---|---|---|---|
| 2011–2016（Proprietary 头；msm8996 厂商树与 readmac2 镜像一致） | `{ uint32_t sig_set; uint32_t timed_out; pthread_cond_t cond; pthread_mutex_t mutex; }` | **80 B**：cond@8，mutex@56 | [QOLD-ext.h]、[M-ext.h#L19-L26] |
| 2024 BSD（QRTR 版） | `{ uint32_t sig_set; uint32_t timed_out; uint32_t clock; pthread_cond_t cond; pthread_condattr_t attr; pthread_mutex_t mutex; }` | **96 B**：cond@16，attr@64，mutex@68，结构体按 8 对齐 | [Q24-ext.h#L16-L25] |

- 计算依据：glibc 2.22 ARM 的 `pthread_cond_t` 是 48 字节、含 `long long __align`（8 字节对齐），`pthread_mutex_t` 24 字节，`pthread_condattr_t` 4 字节，见 [glibc-arm#L24-L28]、[glibc-arm#L92-L107]。我按这些尺寸复刻了联合体，用 clang 针对 `armv5te-unknown-linux-gnueabi` 做了 `_Static_assert`，确认 80/96 和上面的偏移。
- **调用者的 os_params 在 `qmi_client_init_instance` 里会不会被用到？** 两个版本都不会【已证实】：
  - 服务已在时走 `qmi_client_init(..., os_params, ...)`。连接型 client 只把 os_params 传给 `QMI_CCI_OS_SIGNAL_INIT(&clnt->signal, os_params)`，而 Linux 上这个宏（或函数）根本不引用 os_params；`ext_os_params` 传的是 NULL。见 [M-cci.c#L1564]、[M-ext.h#L30-L37]、[Q24-common.c#L395-L445]、[Q24-os.c#L168-L192]。
  - 服务不在时，notifier 用的是库函数**栈上自己的** `notifier_os_params`（库自身的 sizeof）。`QMI_CCI_COPY_OS_PARAMS` 在 Linux 上默认是空宏。见 [M-cci.c#L36-L37]、[M-cci.c#L2523-L2551]。
- **会写它的是 `qmi_client_notifier_init`**：它把 os_params 当作外部信号量整块初始化（`pthread_cond_init`/`mutex_init`），并长期保存这个指针。见 [M-cci.c#L270-L272]、[M-cci.c#L1438]。本方案不调用它。
- **建议**（`qmi_min.h` 里的 `qmi_min_os_params_t`）：256 字节、8 字节对齐、静态存储（零初始化，进程级生命周期），每个 client 一块。旧版传 NULL 也能工作（[QOLD-readmac2.c] 给 `qmi_client_init` 传的就是 NULL），但不建议依赖。
- **在模块上判定版本**【待实测】：把 `libqmi_cci.so.1` 拷到 Mac，用 `llvm-objdump -d` 看 `qmi_client_notifier_init` 内联的信号初始化。旧版会 `pthread_cond_init(p+8)`、`pthread_mutex_init(p+56)`；新版会 `pthread_condattr_init(p+64)`、`pthread_cond_init(p+16, p+64)`、`pthread_mutex_init(p+68)`。

### 1.7 服务对象与 IDL 版本号

**访问函数**【已证实】，见 [M-wms.h#L4443-L4457] 与 [M-wms.c#L2174-L2182]：

```c
qmi_idl_service_object_type wms_get_service_object_internal_v01(int32_t idl_maj_version,
                                                                int32_t idl_min_version,
                                                                int32_t library_version);
#define wms_get_service_object_v01() \
    wms_get_service_object_internal_v01(WMS_V01_IDL_MAJOR_VERS, WMS_V01_IDL_MINOR_VERS, WMS_V01_IDL_TOOL_VERS)
/* 实现：三个参数任一 != 编译值就 return NULL；否则返回 &wms_qmi_idl_service_object_v01 */
```

Voice 用 `voice_get_service_object_internal_v02`（[M-voice.c#L4353]），NAS 用 `nas_get_service_object_internal_v01`（[M-nas.c#L8697]），模板相同。

| 服务 | service ID | MAJOR | MINOR（msm8996 参考值） | TOOL | 来源 |
|---|---|---|---|---|---|
| WMS v01 | 0x05 | 0x01 | 0x17 | 0x06 | [M-wms.h#L71-L75]、[M-wms.c#L2159-L2171] |
| Voice v02 | 0x09 | 0x02 | 0x39 | 0x06 | [M-voice.h#L71-L75]、[M-voice.c#L4338-L4350] |
| NAS v01 | 0x03 | 0x01 | 0x92 | 0x06 | [M-nas.h#L71-L75]、[M-nas.c#L8682-L8694] |

- MAJOR 与服务号【已证实】，在 IPC Router 查找服务时会用到（实例字段低 8 位就是 major）[M-ipcr.c#L28-L35]。
- **MINOR 对查找服务没有影响，只用在上面那个严格比较里**。MDM9607 那份库的 minor 一定和 msm8996 不同【推断】，所以要穷举【待实测】：

```c
for (tool = 0x06 起，再试 1..0x10)
    for (minor = 0; minor <= 0xFF; minor++)
        if ((o = f(major, minor, tool)) != NULL) return o;   /* 把 minor/tool 打到日志里 */
```

- 备选：服务对象本身是非 static 的全局变量（`struct qmi_idl_service_object wms_qmi_idl_service_object_v01 = {...}`，[M-wms.c#L2159]）。如果 .so 导出了它，可以直接 `dlsym(svcs, "wms_qmi_idl_service_object_v01")`【待实测：`readelf --dyn-syms`】。
- **不要自己伪造服务对象**：库按其中的 `max_msg_len` 给读线程分配接收缓冲（WMS 46422 字节、Voice 21007 字节），伪造的值偏小会截断消息。见 [M-cci.c#L1558-L1585]、[M-ipcr.c#L128-L136]。

### 1.8 推荐调用顺序与线程模型

1. `pipe()` 建好回调到主线程的通道（单条记录不超过 `PIPE_BUF`=4096 字节，写入是原子的）。
2. `dlopen` cci 与 services，`dlsym` 四个函数和两个服务对象访问函数。
3. 穷举得到 WMS、Voice 服务对象（1.7）。
4. 对每个服务调 `qmi_client_init_instance(obj, QMI_CLIENT_INSTANCE_ANY, on_ind, (void*)svc_id, &os_params_静态块, 10000, &h)`，再调 `qmi_client_register_error_cb(h, on_err, (void*)svc_id)`。
5. WMS 发 Set Event Report（2.3），Voice 发 Indication Register（3.2）。检查响应的 TLV 0x02，错误码 26（NoEffect）也当作成功。
6. 主线程从管道读记录，串行处理：调 Raw Read、解码、推送通知。
7. `on_err` 只往管道写一条“服务掉线”记录。主线程收到后 `qmi_client_release` 旧句柄，再回到第 4 步重连并重新注册（服务重启后注册不会保留【推断】）。

完整骨架见附录 A（本机 macOS 上编译通过，没有在模块上运行过）。

---

## 2. WMS（service 0x05）

主要依据：[L-wms]（libqmi JSON）与 [M-wms.h]/[M-wms.c]（高通 IDL 生成代码）逐条对照。两者一致的写“已证实”；不一致的单独标出。

### 2.1 消息 ID

| 消息 | ID | 方向 | 用途 |
|---|---|---|---|
| Set Event Report | 0x0001 | 请求/响应 | 打开新短信指示 |
| Event Report | 0x0001 | 指示 | 新短信到达 |
| Raw Read | 0x0022 | 请求/响应 | 读一条短信的原始 PDU |
| Modify Tag | 0x0023 | 请求/响应 | 留作后用 |
| Delete | 0x0024 | 请求/响应 | 留作后用（第一版不调用） |
| Get Message Protocol | 0x0030 | 请求/响应 | 可选：查默认协议（0 CDMA，1 WCDMA） |
| List Messages | 0x0031 | 请求/响应 | 留作后用 |
| **Set Routes** | **0x0032** | 请求/响应 | **不要调用**（2.7） |
| **Get Routes** | **0x0033** | 请求/响应 | 只读诊断 |
| Send Ack | 0x0037 | 请求/响应 | 只在 transfer-route 场景需要（2.4） |

全部【已证实】：[M-wms.h#L4330-L4361]、[L-wms]。

### 2.2 枚举

| 枚举 | 取值 | 等级与来源 |
|---|---|---|
| storage type | 0x00 UIM（AT 的 "SM"），0x01 NV（AT 的 "ME"），0xFF NONE | 已证实 [L-enwms#L54-L56]、[M-wms.h#L181-L183]；AT 对应关系见 [MM-helpers#L2250-L2261] |
| message mode | 0x00 CDMA，0x01 GW（3GPP） | 已证实 [L-enwms#L101-L102]、[M-wms.h#L272-L273] |
| message format | 0x00 CDMA，0x06 GW 点对点，0x07 GW 广播，0x08 MWI | 已证实 [L-enwms#L85-L88]、[M-wms.h#L226-L229] |
| message tag | 0x00 MT_READ，0x01 MT_NOT_READ，0x02 MO_SENT，0x03 MO_NOT_SENT | 已证实 [L-enwms#L381-L384]、[M-wms.h#L890-L893] |
| ack indicator | 0x00 需要 ACK，0x01 不需要 | 已证实 [L-enwms#L69-L70] |
| receipt action | 0x00 丢弃，0x01 存储并通知，0x02 只转发，0x03 转发并自动 ACK | 已证实 [L-enwms#L451-L455] |

背景里说新短信默认存在 ME，对应 QMI 的 **NV（0x01）**。

### 2.3 Set Event Report（0x0001）请求

| TLV | 名称 | 布局 | 说明 |
|---|---|---|---|
| 0x10 | New MT Message Indicator | `u8`：1 开启 | 本方案只发这一个 |
| 0x11 | MO SMS Call Control Info | `u8` | 仅 IDL 有，不发 |
| 0x12 | MWI Message Indicator | `u8` | 仅 IDL 有，不发 |

- 请求体（7 字节以内）：`10 01 00 01`。响应：TLV 0x02。
- IDL 原文是 "Sets the WMS event reporting conditions **for the control point**"，即按 client 注册，不影响别的 client【已证实 [M-wms.h#L128]】。
- 依据：[L-wms#L30-L42]、[M-wms.h#L129-L157]。

### 2.4 Event Report（0x0001）指示

| TLV | 名称 | 字节布局 | 说明 |
|---|---|---|---|
| 0x10 | MT Message | `u8 storage_type`，`u32 memory_index`（共 5 字节） | 存储并通知路由时出现：拿着它去 Raw Read |
| 0x11 | Transfer Route MT Message | `u8 ack_indicator`，`u32 transaction_id`，`u8 format`，`u16 len`，`u8 data[len]`（len≤255） | 只转发路由时出现：短信不入库，数据直接在这里 |
| 0x12 | Message Mode | `u8`：0 CDMA，1 GW | Raw Read 时原样带上；缺省按 GW（MM 的做法） |
| 0x13 | ETWS Message | `u8 notification_type`，`u16 len`，`data` | 忽略 |
| 0x14 | ETWS PLMN Info | `u16 mcc`，`u16 mnc` | 忽略 |
| 0x15 | SMSC Address | 字符串，占满整个 TLV，无长度前缀 | 可选 |
| 0x16 | SMS on IMS | `u8`：1 表示经 IMS 收到 | 只记录；读取方式不变 |
| 0x17 | Call Control Info | — | 仅 IDL 有（[M-wms.c] 表中），忽略 |

- 依据：[L-wms#L45-L116]、[M-wms.c] `wms_event_report_ind_msg_data_v01`、[M-wms.h#L239-L262]。全部【已证实】。
- 处理流程【已证实，照 ModemManager 的实现】：有 0x10 就用（storage, index, mode）发 Raw Read；有 0x11 就直接解码其中数据，并在 `ack_indicator==0x00` 时 Send Ack。见 [MM-qmi.c#L8248-L8345]。
- **本方案对 0x11 的处理**：先只解码和记录，**不发 Send Ack**。原因是 AT 侧（DJOneHub/ATCoP）可能也在 ACK，两边同时 ACK 或都不 ACK 的后果都没有验证过【推断】。正常配置下（存储到 ME）应该只出现 0x10【待实测，见 2.7 的 Get Routes】。
- 0x11 里的 data **没有 SMSC 前缀**：MM 对 transfer-route 消息设置 `transfer_route=TRUE`，跳过 SMSC 解析。见 [MM-3gpp.c#L419-L440]、[MM-qmi.c#L7772-L7800]【已证实（MM）；本模块待实测】。

### 2.5 Raw Read（0x0022）

请求：

| TLV | 名称 | 布局 | 说明 |
|---|---|---|---|
| 0x01（必选） | Message Memory Storage ID | `u8 storage_type`，`u32 memory_index` | 从 Event Report 0x10 原样抄 |
| 0x10 | Message Mode | `u8` | 从 Event Report 0x12 抄，缺省 0x01 |
| 0x11 | SMS on IMS | `u8` | **不要发**：IDL 注明 "deprecated from minor version 9" [M-wms.h#L983-L991] |

响应：

| TLV | 名称 | 布局 |
|---|---|---|
| 0x02 | Result | `u16 result`，`u16 error` |
| 0x01 | Raw Message Data | `u8 message_tag`，`u8 format`，`u16 len`，`u8 data[len]`（len≤255，IDL 标 `SZ_IS_16`，所以前缀是 2 字节） |

- 例：读 NV 第 5 条、GW 模式，请求体 12 字节：`01 05 00 01 05 00 00 00 10 01 00 01`。
- 依据：[L-wms#L276-L320]、[M-wms.h#L947-L992]、[M-wms.c#L167-L180]（`wms_read_raw_message_data_type`）。【已证实】
- `format==0x06` 时，`data` 是 **SMSC 地址 + TPDU**（第 4 节）【已证实：MM 对非 transfer-route 消息先解析 SMSC [MM-3gpp.c#L421-L440]；openqti 读出的数据第一个字节就是 SMSC 长度 [OQ-sms.c#L294-L299]】。
- 错误处理：如果 DJOneHub 已经用 `AT+CMGD` 删掉了这一条，响应会带错误码（预计是 49 InvalidIndex 或 50 NoEntry）【待实测】。按“已被别人处理”记日志即可，不要重试。
- **Raw Read 会不会把 tag 从 MT_NOT_READ 改成 MT_READ？** IDL 描述只写“读出原始格式”，没有提到改 tag [M-wms.h#L965-L966]【待实测】。如果会改，DJOneHub 靠“未读”状态找新短信时可能漏掉。验证法：Raw Read 前后各做一次 `AT+CMGL=0`（PDU 模式下 0 表示未读），对比结果。

### 2.6 List Messages（0x0031）、Modify Tag（0x0023）、Delete（0x0024）：留作后用

**List Messages 请求**

| TLV | libqmi [L-wms#L396-L433] | 高通 IDL [M-wms.c#L726-L739]、[M-wms.h#L1216-L1245] |
|---|---|---|
| 0x01（必选） | Storage Type `u8` | storage_type `u8` |
| 0x10 | — | **tag_type `u8`** |
| 0x11 | **Message Tag `u8`** | **message_mode `u8`** |
| 0x12 | **Message Mode `u8`** | — |

- **两份来源冲突**。高通 IDL 是调制解调器固件的源定义，所以 IDL 更可信【推断】。旁证：2013 年 NetworkManager 邮件列表上，某设备只发 storage+mode 时返回 MissingArgument，加上 libqmi 的 “tag” TLV（0x11，按 IDL 恰好是 mode）后就成功了 [nm-list]【推断】。
- **建议**：只发必选的 0x01，按响应里每条的 tag 自己过滤。如果返回 17（MissingArgument），再加上 IDL 的 mode TLV `11 01 00 01` 重试【待实测】。
- 响应 TLV 0x01：`u32 count`，然后 count 个 `{u32 memory_index, u8 tag}`（IDL 标 `SZ_IS_32`，两份来源一致）【已证实】。

**Modify Tag 请求**：TLV 0x01 = `u8 storage_type, u32 index, u8 tag`；TLV 0x10 = `u8 message_mode`【已证实 [L-wms#L323-L347]、[M-wms.c] modify_tag】。

**Delete 请求**：0x01 `u8 storage_type`（必选）；0x10 `u32 index`；0x11 `u8 tag`；0x12 `u8 message_mode`【已证实 [L-wms#L350-L378]、[M-wms.c] delete】。只带 0x01 而不带 index 会按 tag 或模式**批量删除**，用之前务必想清楚。第一版不调用，清理工作留给 DJOneHub。

### 2.7 Get Routes（0x0033）/ Set Routes（0x0032）

- **编号**：Set Routes = **0x0032**，Get Routes = **0x0033**【已证实 [M-wms.h#L4351-L4353]、[L-wms#L436-L501]】。
- **Get Routes 响应**：TLV 0x01 = `u16 count`，然后 count 个 `{u8 message_type(0=点对点), u8 message_class(0..3, 4=无, 5=CDMA), u8 storage, u8 receipt_action}`；TLV 0x10 = `u8 transfer_status_report`。请求体为空（`req_buf_len=0`）【已证实 [M-wms.c] get_routes_resp（`SZ_IS_16`）、[L-wms#L470-L501]】。
- **为什么不调用 Set Routes**：
  1. 它设置的是整个调制解调器收短信时“存还是转发”。IDL 描述是 "Sets the action performed upon WMS message receipt for the specified message routes"，没有 Set Event Report 那样的 "for the control point" 限定 [M-wms.h#L1404-L1407] 对照 [M-wms.h#L128]【措辞已证实；全局生效为推断】。
  2. AT 侧的 `+CNMI`/`+CPMS` 在高通 ATCoP 里改的是同一张路由表【推断】。改成只转发后，短信不再写进 ME，DJOneHub 的 `AT+CMGL` 就看不到；改存储位置会让 DJOneHub 和我们各读一处。
  3. 只转发路由要求有 client 负责 ACK，否则网络侧会重发，或者短信丢失【推断】。
  4. 设置可能写进 NV，重启后仍然生效【推断】。
- **建议**：启动时调一次 Get Routes 打日志，期望点对点各 class 都是 `storage=0x01(NV), action=0x01(存储并通知)`【待实测】。class 0（闪信）可能被配成只转发，这时会走 Event Report 的 0x11。

### 2.8 收短信流程（汇总）

```
Event Report 指示
 ├─ 有 0x10 (storage, index)：Raw Read {0x01: storage+index, 0x10: mode}
 │     └─ 响应 0x01: tag, format, data
 │          ├─ format==0x06：sms_decode_deliver(data, len, has_smsc=1)   （附录 B）
 │          └─ format==0x00：3GPP2，先十六进制记日志（本文不覆盖）
 └─ 有 0x11 (transfer route)：sms_decode_deliver(data, len, has_smsc=0)；只记日志，不 ACK
长短信：按 (发件人, ref, total) 收集 seq=1..total，凑齐后拼接；超时（建议 24h）就按已收到的部分输出
去重：(storage, index) 会被复用，键用 (发件人, SCTS, ref, seq) 或 PDU 哈希
```

**中国电信 IMS 短信的格式**【待实测】：没找到公开资料说明中国电信 VoLTE 下 IMS 短信用 3GPP 还是 3GPP2 格式。如果 Event Report 的 0x12 是 0x00、或 Raw Read 的 format 是 0x00，就是 3GPP2 承载数据（C.S0015），需要另写解析器。

---

## 3. Voice（service 0x09，IDL v02）

主要依据：[L-voice] 与 [M-voice.h]/[M-voice.c]/[M-vcommon.h]/[M-vcommon.c] 逐条对照。

### 3.1 消息 ID

| 消息 | ID | 等级与来源 |
|---|---|---|
| Indication Register | 0x0003 | 已证实 [M-voice.h#L8854]、[L-voice#L22-L26] |
| All Call Status（指示） | 0x002E | 已证实 [M-voice.h#L8882]、[L-voice#L180-L183] |
| Get All Call Info | 0x002F | 已证实 [M-voice.h#L8883]、[L-voice#L244-L247] |

### 3.2 Indication Register（0x0003）请求

全部是可选的 `u8` 布尔 TLV（0 关，1 开）。本方案只发 **0x13**：

| TLV | 名称 | 默认值（IDL 注释） |
|---|---|---|
| 0x10 | DTMF Events | 关 |
| 0x11 | Voice Privacy Events | 关 |
| 0x12 | Supplementary Service Notification Events | 关 |
| **0x13** | **Call Notification Events**（All Call Status 的开关） | **开** |
| 0x14 | Handover Events | 关 |
| 0x15 | Speech Codec Events | 关 |
| 0x16 | USSD Notification Events | — |
| 0x18 / 0x19 / 0x1A / 0x1B / 0x1C / 0x1D | Modification / UUS / AOC / Conference / Ext Burst Intl / MT Page Miss | — |

- 请求体：`13 01 00 01`；响应只有 TLV 0x02。
- 依据：[L-voice#L22-L106]、[M-voice.c#L1113-L1153]（TLV 号）、[M-voice.h#L186-L221]（默认值，call_events 是 "Enable (default)"）【已证实】。0x16 及以后的 TLV 号以 libqmi 为准，IDL 从 0x17 起排列不同（例如 0x17 在 IDL 里是 sups_events），本方案用不到。
- 默认就是开，显式再开一次也没有坏处。返回 26（NoEffect）同样视为成功。

### 3.3 All Call Status（0x002E）指示

| TLV | 名称 | 字节布局 | 等级与来源 |
|---|---|---|---|
| 0x01（必有） | Call Information | `u8 n`，然后 n 个固定 7 字节：`{u8 call_id, u8 state, u8 type, u8 direction, u8 mode, u8 is_multiparty, u8 als}` | 已证实 [L-voice#L184-L212]、[M-voice.c#L373-L396]（全为 1 字节字段） |
| 0x10 | Remote Party Number | `u8 n`，然后 n 个**变长**：`{u8 call_id, u8 presentation, u8 len, char number[len]}`（ASCII，无 NUL，len≤81） | 已证实 [L-voice#L213-L227]、[M-voice.c#L398-L411]、[L-vstr#L74-L77]（结构体内字符串前缀 u8） |
| 0x11 | Remote Party Name | `u8 n`，n 个 `{u8 call_id, u8 presentation, u8 coding_scheme, u8 len, u8 name[len]}` | 已证实 [M-voice.c#L413-L426]；libqmi 未收录 |
| 0x12 | Alerting Type | `u8 n`，n 个 `{u8 call_id, u8 alerting_type}`（0 网络，1 本地） | 已证实 [L-voice#L228-L240]、[M-voice.c#L431-L439] |
| 0x14 | Call End Reason | `u8 n`，n 个 `{u8 call_id, u16 end_reason}` | 已证实 [M-vcommon.c#L29-L37]；libqmi 未收录 |
| 0x25 | IP Number Info | `u8 n`，n 个 `{u8 call_id, u8 presentation, u8 len, char ip_num[len]}`（len≤128） | IDL 已证实 [M-voice.c#L631-L643]；VoLTE 来电时是否出现、内容是不是 SIP URI，待实测 |

IDL 里 0x13、0x15–0x2E 还有很多 TLV（srv_opt、alpha_id、conn_party_num、sip_uri、is_srvcc、remote_party_number_ext2 等）[M-voice.c#L1809]，用不到就按通用 TLV 规则跳过。

**枚举**【已证实 [L-envoice#L63-L164]、[M-vcommon.h#L85-L131]、[M-voice.h#L1166-L1250]】：

| 字段 | 取值 |
|---|---|
| state | 0x01 ORIGINATION，**0x02 INCOMING**，0x03 CONVERSATION，0x04 CC_IN_PROGRESS，0x05 ALERTING，0x06 HOLD，**0x07 WAITING**（呼叫等待），0x08 DISCONNECTING，**0x09 END**，**0x0A SETUP**（3GPP 里 MT 呼叫的建立阶段），0x0B PRE_ALERTING（只有 libqmi 收录） |
| type | 0x00 VOICE，0x01 VOICE_FORCED，**0x02 VOICE_IP（VoLTE）**，0x03 VT，0x09 EMERGENCY，0x0A SUPS，0x0B EMERGENCY_IP |
| direction | 0x01 MO（去电），**0x02 MT（来电）** |
| mode | 0x00 无服务，0x01 CDMA，0x02 GSM，0x03 UMTS，**0x04 LTE**，0x05 TDS，0x06 未知，0x07 WLAN |
| presentation | 0x00 允许显示，0x01 限制（隐藏号码），0x02 不可用，0x04 公用电话 |

### 3.4 来电判定逻辑（建议）

- 每条指示都是**当前全部通话的快照**。按 `call_id` 维护状态表：
  - `direction==MT` 且 state 属于 {SETUP 0x0A, INCOMING 0x02, WAITING 0x07}，并且这个 id 还没通知过：推送“来电 <号码>”。号码在 0x10 里按 call_id 查找；查不到或 presentation≠0 时显示“未知/隐藏号码”。
  - state 变成 CONVERSATION 0x03：标记“已接听”。
  - state 变成 END 0x09：没接听过就推送“未接来电”，然后删掉这条记录。**END 那条快照里可能已经没有号码**，要用之前缓存的。
- 号码规范化：可能是 `13xxxxxxxxx`、`+8613xxxxxxxxx` 或 `8613...`，统一去掉 `+86`/`86` 前缀，得到 11 位手机号【待实测：VoLTE 下实际是哪种】。
- VoLTE 呼叫预计是 `mode=0x04, type=0x02`【推断，待实测】。如果 0x10 为空，再看 0x25（IP Number Info）【待实测】。

### 3.5 Get All Call Info（0x002F）：留作后用

请求为空。响应的 TLV 号**和指示不同**【已证实 [M-voice.c#L2072-L2090]、[L-voice#L244-L310]】：

| TLV | 内容 |
|---|---|
| 0x02 | Result |
| 0x10 | Call Information，元素布局同 3.3 的 0x01 |
| 0x11 | Remote Party Number，元素布局同 3.3 的 0x10 |
| 0x12 | Remote Party Name |
| 0x13 | Alerting Type |

用途：进程启动或重连后，补一次当前通话状态。

---

## 4. 3GPP SMS-DELIVER PDU 解码要点

规范：TS 23.040 [TS23040]（PDU 结构）、TS 23.038 [TS23038]（字母表与 DCS）。附录 B 是按本节写的参考实现，已用测试向量验证。

### 4.1 Raw Read 数据的整体布局

```
[SMSC 长度 L(1)] [SMSC TOA(1) + BCD((L-1) 字节)]   ← 只在 Raw Read 数据里有；L=0 表示没有 SMSC
[首字节(1)] [TP-OA: 长度(1) TOA(1) 号码(ceil(len/2))] [TP-PID(1)] [TP-DCS(1)] [TP-SCTS(7)] [TP-UDL(1)] [TP-UD]
```

- SMSC 前缀：Raw Read 数据有【已证实 [MM-3gpp.c#L421-L440]、[OQ-sms.c#L294-L299]】；transfer-route 数据没有【已证实（MM）[MM-3gpp.c#L441-L442]】。注意 SMSC 的长度单位是**八位组数（含 TOA）**，而 TP-OA 的长度单位是**半字节（号码位）数**，两者不同。
- 首字节（TS 23.040 9.2.2.1）：bit1..0 = TP-MTI，**必须为 00（SMS-DELIVER）**，否则跳过（01 是存储的 MO 短信 SUBMIT，10 是 STATUS-REPORT）；bit2 = TP-MMS；bit5 = TP-SRI；**bit6 = TP-UDHI**（有用户数据头）；bit7 = TP-RP。

### 4.2 发件人地址 TP-OA（TS 23.040 9.1.2.5）

| 字段 | 规则 |
|---|---|
| Address-Length | “有效半字节数”，不含填充的 0xF。字节数 = (len+1)/2 |
| TOA | bit7 固定为 1；bit6..4 = TON：000 未知，**001 国际（显示时加 `+`）**，010 国内，**101 字母数字**；bit3..0 = NPI（0001 = E.164） |
| 号码（TON≠101） | 半字节 BCD，每个字节**低半字节在前**；0xF 为填充；0xA/0xB 分别是 `*`/`#` |
| 号码（TON=101） | GSM 7 位打包，septet 数 = len×4/7（向下取整），然后按 4.5 查表转 UTF-8 |

例：`05 81 01 80 F6` → 5 位、TOA=0x81 → "10086"；`0D 91 68 31 08 20 00 05 F0` → "+8613800200500"。

### 4.3 TP-PID / TP-DCS（TS 23.038 第 4 章）

| DCS 位 7..4 | 字母表 |
|---|---|
| 00xx、01xx（通用编码；01xx 是“读后自动删除”组） | bit5=1 表示**压缩**（不支持，按无法解码处理）；bit3..2：00 GSM7，01 8 位数据，10 **UCS2**，11 保留（按 GSM7） |
| 1000..1011 | 保留组，按 GSM7 处理（规范原文：“Any reserved codings shall be assumed to be the GSM 7 bit default alphabet”） |
| 1100、1101 | 留言指示组（MWI），正文是 GSM7 |
| 1110 | MWI，正文是 UCS2 |
| 1111 | bit2：0 GSM7，1 8 位数据；bit1..0 是 class |

常见值：0x00 GSM7，0x08 UCS2（国内中文短信基本都是这个），0x04 8 位数据，0x18 UCS2 + class 0（闪信，可能不入库）。依据 [TS23038] 第 4 章【已证实】。

### 4.4 TP-SCTS 时间戳（TS 23.040 9.2.3.11）

- 7 个字节依次为 年 月 日 时 分 秒 时区，每个字节是**半字节交换的两位十进制**：值 = (b & 0x0F)×10 + (b >> 4)。年份按 2000+YY。
- 时区字节：单位是 15 分钟；**bit3 是符号位**（1 为负）；值 = (b & 0x07)×10 + (b >> 4)。例：0x23 → +32 → UTC+8；0x8A → −28 → UTC−7。【已证实 [TS23040] 9.2.3.11 原文 "bit 3 of the seventh octet ... represents the algebraic sign"】

### 4.5 TP-UDL、TP-UD、UDH 与长短信（TS 23.040 9.2.3.16、9.2.3.24）

- **TP-UDL 的单位**：GSM7 时是 **septet 数**（包括 UDH 和填充位占的 septet）；8 位数据和 UCS2 时是**字节数**（包括 UDH）。GSM7 的 UD 字节数 = ceil(UDL×7/8)。
- **UDH**（UDHI=1 时）：UD 开头是 `UDHL(1)`，后面跟 UDHL 字节的 IE 列表，每个 IE 是 `IEI(1) IEDL(1) 数据(IEDL)`。IE 顺序不固定，遇到不认识的 IE 按 IEDL 跳过。
  - **IEI 0x00**：长短信，8 位参考号，IEDL=3：`ref(1) total(1) seq(1)`，seq 从 1 开始。
  - **IEI 0x08**：长短信，16 位参考号，IEDL=4：`ref_hi(1) ref_lo(1) total(1) seq(1)`。
  - 0x24/0x25（国家语言单移/锁移表）是土耳其语、印度语言等用的，国内可以忽略。
- **GSM7 + UDH 的填充位**：头占 (UDHL+1)×8 位，正文从**下一个 septet 边界**开始。正文起始位 = ceil((UDHL+1)×8/7)×7，正文 septet 数 = UDL − ceil((UDHL+1)×8/7)。例：UDHL=5（常见的 6 字节长短信头）→ 头占 48 位，正文从第 49 位开始（1 个填充位），头算 7 个 septet。
- **UCS2 + UDH**：正文从 UD 第 UDHL+1 字节开始，共 UDL−(UDHL+1) 字节。
- 依据 [TS23040] 9.2.3.24 原文：UDL "shall ... be the total length of the TP-User-Data field including the Header"；"If 7 bit data is used and the TP-UD-Header does not finish on a septet boundary then fill bits are inserted"【已证实】。

### 4.6 GSM 7 位解包与字符表

- **解包**（TS 23.038 6.1.2.1.1，低位优先）：第 k 个 septet 的位偏移 bit = start_bit + 7k，i = bit/8，s = bit%8。`v = b[i] >> s`；若 s>1，再 `v |= b[i+1] << (8−s)`；最后 `v &= 0x7F`。必须检查 bit+7 ≤ 总位数。
- **基本表**：128 项转 Unicode，取自 Unicode 的 GSM0338.TXT [GSM0338]，完整数组见附录 B。容易出错的几个：**0x00 是 `@`，不是 NUL**；0x02 `$`；0x11 `_`；0x1B 是转义；0x24 `¤`；0x40 `¡`；0x60 `¿`。
- **扩展表**（0x1B 之后的一个 septet）：0x0A 换页 U+000C；0x14 `^`；0x28 `{`；0x29 `}`；0x2F `\`；0x3C `[`；0x3D `~`；0x3E `]`；0x40 `|`；**0x65 `€`**。其他值按规范显示基本表里的对应字符；末尾单独一个 0x1B 显示为空格 [TS23038] 6.2.1、6.2.1.1【已证实】。
- 长度以 UDL 为准；转义序列占 2 个 septet。

### 4.7 UCS2

- 大端 16 位码元。实际上手机会发 UTF-16 代理对（例如 emoji），所以按 UTF-16BE 解码并合并代理对，再转 UTF-8。字节数为奇数时丢掉最后一个字节。

### 4.8 测试向量（附录 B 已全部通过）

| 用例 | PDU（十六进制） | 期望 |
|---|---|---|
| UCS2 中文 + SMSC | `0891683108200005F0 04 05 81 0180F6 00 08 62218151035423 04 4F60597D` | SMSC +8613800200500，发件人 10086，2026-12-18 15:30:45 UTC+8，"你好" |
| GSM7，无 SMSC（transfer-route），国际号码 | `04 0D91 683108200005F0 00 00 62218151035423 0A E8329BFD4697D9EC37` | +8613800200500，"hellohello" |
| GSM7 + UDH(IEI 00) | 头 `05 00 03 A7 02 01`，UDL=12，正文 "hello" 从第 49 位开始 | ref=0xA7，2 段中的第 1 段，"hello" |
| UCS2 + UDH(IEI 08) + 字母数字发件人 | `00 44 0BD0 C7F7FBCC2E03 00 08 62218151035423 09 06080412340302 4F60` | 发件人 "Google"，ref=0x1234，3 段中的第 2 段，"你" |
| GSM7 扩展表 | UDL=3，UD `E14D19`（septet 61 1B 65） | "a€" |
| 负时区 | 时区字节 0x8A | −28（UTC−7） |
| UTF-16 代理对 | UCS2 `D83DDE00` | U+1F600 |

### 4.9 可内嵌的现成实现：没有找到完全合适的 MIT/BSD C 库

| 候选 | 许可 | 结论 |
|---|---|---|
| openqti `sms.c`（`pdu_decode`、`decode_number`、`sms_decode_timestamp`、`gsm7_to_ascii`）[OQ-sms.c] | **MIT** [OQ-lic] | 可以摘函数参考，但与 openqti 的结构体耦合；GSM7 只转 ASCII，没有完整的 UTF-8 表 |
| obsy/sms_tool `pdu_lib/pdu.c` [sms_tool] | **Apache-2.0**（宽松，但不是 MIT/BSD） | 能独立使用，支持 SMSC 前缀、GSM7、UCS2。但 GSM7 输出 Latin-1 而非 UTF-8；长短信只读 UDH 的最后 3 字节，16 位参考号会被截成 8 位；内部有固定 320 字节缓冲。不建议直接内嵌 |
| darcyg/c-pdu | MIT | 面向单片机，功能太少，不适用 |
| warthog618/sms [warthog] | MIT（Go） | 实现完整（含扩展表和国家语言表），适合用来交叉核对，不能直接嵌入 C |
| ModemManager `mm-sms-part-3gpp.c` [MM-3gpp.c] | GPL | 只能参考逻辑，不要拷贝代码 |

**建议**：直接用附录 B（约 200 行，仅依赖 `string.h`，按本节写成，字符表来自 Unicode GSM0338.TXT）。它是本次新写的代码，没有许可负担。如果坚持用现成库，openqti 的 MIT 函数是唯一许可完全符合的选项，但要自己补 UTF-8 字符表和 UDH 解析。

---

## 5. 待实测清单（按优先级）

| # | 要确认的事 | 怎么确认 | 影响 |
|---|---|---|---|
| 1 | 模块上 `libqmi_cci.so.1` 导出的是 `qmi_client_*` 还是 `qmi_cci_*` | 拷到 Mac 后执行 `llvm-readelf --dyn-syms libqmi_cci.so.1 \| grep -E 'qmi_(client\|cci)_'` | 决定 dlsym 用哪组名字 |
| 2 | **`qmi_client_os_params` 是 80 字节版还是 96 字节版** | `llvm-objdump -d` 看 `qmi_client_notifier_init` 里 `pthread_cond_init`/`pthread_mutex_init` 的偏移（见 1.6）。本方案用 256 字节缓冲，两种都安全 | 只影响以后要不要用 notifier |
| 3 | WMS、Voice 的 IDL minor/tool | 运行附录 A，看 `get_svc` 打出的日志；或 `dlsym` 服务对象数据符号 | 拿不到服务对象就无法初始化 |
| 4 | **raw 缓冲确实只有 TLV** | Set Event Report 的 `resp_buf_recv_len` 应为 7，内容 `02 04 00 00 00 00 00`（见 1.5） | 决定整个解析层 |
| 5 | 当前短信路由 | 启动时调 Get Routes 打日志，期望 `storage=1, action=1` | 决定会收到 0x10 还是 0x11 |
| 6 | 中国电信 IMS 短信的格式 | 看 Event Report 的 0x12/0x16 和 Raw Read 的 format | 0x00 就需要 3GPP2 解析器 |
| 7 | Raw Read 会不会改 tag | Raw Read 前后各执行一次 `AT+CMGL=0` 对比 | 会不会让 DJOneHub 漏短信 |
| 8 | 被 `AT+CMGD` 删掉后 Raw Read 返回什么错误码 | 让 DJOneHub 先删，观察 TLV 0x02 | 错误分类 |
| 9 | VoLTE 来电时号码出现在哪个 TLV、什么格式 | 打印 All Call Status 的所有 TLV | 号码规范化 |
| 10 | 与 `qmi_simple_ril_test` 同时运行有无干扰 | 两个同时开，各打一次电话、收一条短信 | 共存 |
| 11 | 我们的二进制能在模块上加载 | 用 arm-linux-gnueabi（软浮点）工具链编译，且依赖的 glibc 符号版本不高于 2.22 | 能否运行 |

---

## 6. 来源索引

QCCI 框架：

- [Q24-lic]: https://github.com/qualcomm/qmi-framework/blob/9cd3155405e5985e8e06071c998ed1c650fdde60/LICENSE （BSD-3-Clause，2024）
- [Q24-cci.h]: https://github.com/qualcomm/qmi-framework/blob/9cd3155405e5985e8e06071c998ed1c650fdde60/include/qmi_cci.h
- [Q24-ext.h]: https://github.com/qualcomm/qmi-framework/blob/9cd3155405e5985e8e06071c998ed1c650fdde60/include/qmi_cci_target_ext.h
- [Q24-idl.h]: https://github.com/qualcomm/qmi-framework/blob/9cd3155405e5985e8e06071c998ed1c650fdde60/include/qmi_idl_lib.h
- [Q24-common.c]: https://github.com/qualcomm/qmi-framework/blob/9cd3155405e5985e8e06071c998ed1c650fdde60/qcci/qcci_common.c
- [Q24-os.c]: https://github.com/qualcomm/qmi-framework/blob/9cd3155405e5985e8e06071c998ed1c650fdde60/qcci/qcci_os.c
- [Q24-hdr]: https://github.com/qualcomm/qmi-framework/blob/9cd3155405e5985e8e06071c998ed1c650fdde60/common/qmi_common.h
- [Q24-idl.c]: https://github.com/qualcomm/qmi-framework/blob/9cd3155405e5985e8e06071c998ed1c650fdde60/qencdec/qmi_idl_lib.c
- [QOLD-client.h]: https://github.com/thewisenerd/readmac2/blob/0d0766857de23efa9ab8dafcdc61a4b962c98b1e/qmi-framework/inc/qmi_client.h （2011–2015，Proprietary 头的镜像）
- [QOLD-ext.h]: https://github.com/thewisenerd/readmac2/blob/0d0766857de23efa9ab8dafcdc61a4b962c98b1e/qmi-framework/inc/qmi_cci_target_ext.h
- [QOLD-idl.h]: https://github.com/thewisenerd/readmac2/blob/0d0766857de23efa9ab8dafcdc61a4b962c98b1e/qmi-framework/inc/qmi_idl_lib.h
- [QOLD-readmac2.c]: https://github.com/thewisenerd/readmac2/blob/0d0766857de23efa9ab8dafcdc61a4b962c98b1e/xiaomi_readmac2.c （dlopen QCCI 的先例）
- [M-cci.c]: https://github.com/bcyj/android_tools_leeco_msm8996/blob/f242858a8cbb2c9ad9b5b2e53d75380ae775727a/qmi-framework/qcci/src/qmi_cci_common.c
- [M-target.c]: https://github.com/bcyj/android_tools_leeco_msm8996/blob/f242858a8cbb2c9ad9b5b2e53d75380ae775727a/qmi-framework/qcci/src/qmi_cci_target.c
- [M-ipcr.c]: https://github.com/bcyj/android_tools_leeco_msm8996/blob/f242858a8cbb2c9ad9b5b2e53d75380ae775727a/qmi-framework/qcci/src/qmi_cci_xport_ipc_router.c
- [M-ext.h]: https://github.com/bcyj/android_tools_leeco_msm8996/blob/f242858a8cbb2c9ad9b5b2e53d75380ae775727a/qmi-framework/inc/qmi_cci_target_ext.h
- [glibc-arm]: https://sourceware.org/git/?p=glibc.git;a=blob;f=sysdeps/arm/nptl/bits/pthreadtypes.h;hb=refs/tags/glibc-2.22
- [dragonwing]: https://dragonwingdocs.qualcomm.com/archives/2.1/System/IPC-Guide/qmi/client-api （官方 API 概述，没有写缓冲格式和 os_params，只作旁证）

高通 IDL 生成代码（msm8996 厂商树，Qualcomm Proprietary，本文只引用其中的事实）：

- [M-wms.h]: https://github.com/bcyj/android_tools_leeco_msm8996/blob/f242858a8cbb2c9ad9b5b2e53d75380ae775727a/qmi/services/wireless_messaging_service_v01.h
- [M-wms.c]: https://github.com/bcyj/android_tools_leeco_msm8996/blob/f242858a8cbb2c9ad9b5b2e53d75380ae775727a/qmi/services/wireless_messaging_service_v01.c
- [M-voice.h]: https://github.com/bcyj/android_tools_leeco_msm8996/blob/f242858a8cbb2c9ad9b5b2e53d75380ae775727a/qmi/services/voice_service_v02.h
- [M-voice.c]: https://github.com/bcyj/android_tools_leeco_msm8996/blob/f242858a8cbb2c9ad9b5b2e53d75380ae775727a/qmi/services/voice_service_v02.c
- [M-vcommon.h]: https://github.com/bcyj/android_tools_leeco_msm8996/blob/f242858a8cbb2c9ad9b5b2e53d75380ae775727a/qmi/services/voice_service_common_v02.h
- [M-vcommon.c]: https://github.com/bcyj/android_tools_leeco_msm8996/blob/f242858a8cbb2c9ad9b5b2e53d75380ae775727a/qmi/services/voice_service_common_v02.c
- [M-nas.h]: https://github.com/bcyj/android_tools_leeco_msm8996/blob/f242858a8cbb2c9ad9b5b2e53d75380ae775727a/qmi/services/network_access_service_v01.h
- [M-nas.c]: https://github.com/bcyj/android_tools_leeco_msm8996/blob/f242858a8cbb2c9ad9b5b2e53d75380ae775727a/qmi/services/network_access_service_v01.c

libqmi（commit 1cad48593c83，2026-11-14）：

- [L-wms]: https://gitlab.freedesktop.org/mobile-broadband/libqmi/-/blob/1cad48593c8335b9b18992f97bf5320b110a112a/data/qmi-service-wms.json
- [L-voice]: https://gitlab.freedesktop.org/mobile-broadband/libqmi/-/blob/1cad48593c8335b9b18992f97bf5320b110a112a/data/qmi-service-voice.json
- [L-common]: https://gitlab.freedesktop.org/mobile-broadband/libqmi/-/blob/1cad48593c8335b9b18992f97bf5320b110a112a/data/qmi-common.json
- [L-enwms]: https://gitlab.freedesktop.org/mobile-broadband/libqmi/-/blob/1cad48593c8335b9b18992f97bf5320b110a112a/src/libqmi-glib/qmi-enums-wms.h
- [L-envoice]: https://gitlab.freedesktop.org/mobile-broadband/libqmi/-/blob/1cad48593c8335b9b18992f97bf5320b110a112a/src/libqmi-glib/qmi-enums-voice.h
- [L-err]: https://gitlab.freedesktop.org/mobile-broadband/libqmi/-/blob/1cad48593c8335b9b18992f97bf5320b110a112a/src/libqmi-glib/qmi-errors.h
- [L-vstr]: https://gitlab.freedesktop.org/mobile-broadband/libqmi/-/blob/1cad48593c8335b9b18992f97bf5320b110a112a/build-aux/qmi-codegen/VariableString.py

ModemManager（commit 2c0ecd73fc02，2026-11-17）：

- [MM-qmi.c]: https://gitlab.freedesktop.org/mobile-broadband/ModemManager/-/blob/2c0ecd73fc024f3f906a38b4490f31bee65b437e/src/mm-broadband-modem-qmi.c
- [MM-3gpp.c]: https://gitlab.freedesktop.org/mobile-broadband/ModemManager/-/blob/2c0ecd73fc024f3f906a38b4490f31bee65b437e/src/mm-sms-part-3gpp.c
- [MM-helpers]: https://gitlab.freedesktop.org/mobile-broadband/ModemManager/-/blob/2c0ecd73fc024f3f906a38b4490f31bee65b437e/src/mm-modem-helpers-qmi.c

openqti（meta-qcom scarthgap，commit 790adee13a5a，MIT；它不走 QCCI，而是在 `/dev/smdcntl8` 上借用主机会话的 QMUX 包，所以只参考 TLV 和 PDU 部分）：

- [OQ-sms.c]: https://github.com/the-modem-distro/meta-qcom/blob/790adee13a5a66483490f974cb6d3f5b0f86a999/recipes-modem/openqti/files/src/sms.c
- [OQ-lic]: https://github.com/the-modem-distro/meta-qcom/blob/790adee13a5a66483490f974cb6d3f5b0f86a999/recipes-modem/openqti/LICENSE.md

规范与字符表：

- [TS23040]: https://www.etsi.org/deliver/etsi_ts/123000_123099/123040/16.00.00_60/ts_123040v160000p.pdf （3GPP TS 23.040 V16.0.0）
- [TS23038]: https://www.etsi.org/deliver/etsi_ts/123000_123099/123038/17.00.00_60/ts_123038v170000p.pdf （3GPP TS 23.038 V17.0.0）
- [GSM0338]: https://www.unicode.org/Public/MAPPINGS/ETSI/GSM0338.TXT

其他：

- [sms_tool]: https://github.com/obsy/sms_tool/blob/6d84013450b17ed6567eab42c55d820b17e52e7e/pdu_lib/pdu.c
- [warthog]: https://github.com/warthog618/sms
- [nm-list]: https://mail.gnome.org/archives/networkmanager-list/2013-May/msg00113.html

---

## 附录 A：QCCI raw 客户端骨架（C99）

只在本机 macOS 上用 `clang -std=c99 -Wall -Wextra -pedantic -fsyntax-only` 编译通过，**没有在模块上运行过**。

```c
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "qmi_min.h"

static qmi_client_init_instance_fn      p_init;
static qmi_client_send_raw_msg_sync_fn  p_send;
static qmi_client_release_fn            p_release;
static qmi_client_register_error_cb_fn  p_reg_err;

static qmi_min_os_params_t g_osp_wms, g_osp_voice;   /* 静态 = 零初始化 + 进程生命周期 */
static qmi_client_type     g_wms, g_voice;
static int                 g_pipe[2];                 /* 回调线程 -> 主线程 */

/* ---------- TLV 工具 ---------- */
static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
/* 找 type==t 的 TLV，返回 value 指针；畸形或找不到返回 NULL */
static const uint8_t *tlv_find(const uint8_t *b, unsigned len, uint8_t t, uint16_t *vlen) {
    unsigned off = 0;
    while (off + QMI_TLV_HDR_LEN <= len) {
        uint16_t l = rd16(b + off + 1);
        if (off + QMI_TLV_HDR_LEN + l > len) return NULL;
        if (b[off] == t) { *vlen = l; return b + off + QMI_TLV_HDR_LEN; }
        off += QMI_TLV_HDR_LEN + l;
    }
    return NULL;
}
static unsigned tlv_put(uint8_t *d, uint8_t t, const void *v, uint16_t l) {
    d[0] = t; d[1] = (uint8_t)l; d[2] = (uint8_t)(l >> 8);
    memcpy(d + QMI_TLV_HDR_LEN, v, l);
    return QMI_TLV_HDR_LEN + l;
}
/* 0 = 成功；>0 = QMI 协议错误码；-1 = 没有 TLV 0x02 */
static int resp_error(const uint8_t *r, unsigned len) {
    uint16_t l; const uint8_t *v = tlv_find(r, len, QMI_TLV_RESULT, &l);
    if (!v || l < 4) return -1;
    return rd16(v) == QMI_RESULT_SUCCESS ? 0 : (int)rd16(v + 2);
}

/* ---------- 服务对象：穷举 minor（tool 先试 0x06） ---------- */
static qmi_idl_service_object_type get_svc(void *lib, const char *sym, int32_t major) {
    qmi_get_service_object_internal_fn f;
    int32_t tool, minor, t;
    *(void **)(&f) = dlsym(lib, sym);
    if (!f) return NULL;
    for (t = 0; t <= 0x10; t++) {
        tool = (t == 0) ? QMI_MIN_IDL_TOOL_VERS_MSM8996 : t;
        for (minor = 0; minor <= 0xFF; minor++) {
            qmi_idl_service_object_type o = f(major, minor, tool);
            if (o) { fprintf(stderr, "%s: major=%d minor=0x%02x tool=0x%02x\n", sym, major, minor, tool); return o; }
        }
    }
    return NULL;
}

/* ---------- 回调：只拷贝，不调 QCCI ---------- */
static void on_ind(qmi_client_type h, unsigned int msg_id, void *buf, unsigned int len, void *ctx) {
    uint8_t rec[4000]; uint16_t n;
    (void)h;
    if (len > sizeof rec - 5) len = sizeof rec - 5;      /* 两种指示实际都远小于此 */
    rec[0] = (uint8_t)(uintptr_t)ctx;                     /* QMI_SVC_WMS / QMI_SVC_VOICE */
    rec[1] = (uint8_t)msg_id; rec[2] = (uint8_t)(msg_id >> 8);
    n = (uint16_t)len; rec[3] = (uint8_t)n; rec[4] = (uint8_t)(n >> 8);
    if (len && buf) memcpy(rec + 5, buf, len);
    if (write(g_pipe[1], rec, 5 + len) < 0) { /* 管道满：丢弃并计数 */ }
}
static void on_err(qmi_client_type h, qmi_client_error_type e, void *ctx) {
    uint8_t rec[5] = { (uint8_t)(uintptr_t)ctx, 0xFF, 0xFF, 0, 0 };  /* msg_id=0xFFFF 表示服务掉线 */
    (void)h; (void)e;
    if (write(g_pipe[1], rec, sizeof rec) < 0) { }
}

static int open_client(qmi_idl_service_object_type o, uint8_t svc, qmi_min_os_params_t *osp, qmi_client_type *h) {
    qmi_client_error_type rc = p_init(o, QMI_CLIENT_INSTANCE_ANY, on_ind, (void *)(uintptr_t)svc, osp, 10000, h);
    if (rc != QMI_NO_ERR) { fprintf(stderr, "init svc 0x%02x rc=%d\n", svc, rc); return -1; }
    p_reg_err(*h, on_err, (void *)(uintptr_t)svc);
    return 0;
}

/* ---------- WMS ---------- */
static void wms_raw_read(uint8_t storage, uint32_t idx, uint8_t mode) {
    uint8_t req[32], resp[1024], sid[5];
    unsigned n = 0, rlen = 0; uint16_t l; const uint8_t *v; int e;
    sid[0] = storage; sid[1] = (uint8_t)idx; sid[2] = (uint8_t)(idx >> 8);
    sid[3] = (uint8_t)(idx >> 16); sid[4] = (uint8_t)(idx >> 24);
    n += tlv_put(req + n, QMI_WMS_RR_TLV_STORAGE_ID, sid, 5);
    n += tlv_put(req + n, QMI_WMS_RR_TLV_MESSAGE_MODE, &mode, 1);
    if (p_send(g_wms, QMI_WMS_RAW_READ, req, n, resp, sizeof resp, &rlen, 5000) != QMI_NO_ERR) return;
    if ((e = resp_error(resp, rlen)) != 0) { fprintf(stderr, "raw read err %d（可能已被 AT+CMGD 删除）\n", e); return; }
    v = tlv_find(resp, rlen, QMI_WMS_RR_RESP_TLV_RAW_DATA, &l);
    if (!v || l < 4 || 4u + rd16(v + 2) > l) return;
    /* v[0]=tag v[1]=format rd16(v+2)=len v+4=data */
    if (v[1] == QMI_WMS_FORMAT_GW_PP) { /* sms_decode_deliver(v + 4, rd16(v + 2), 1, &msg); */ }
    else { /* format 0x00 = 3GPP2/CDMA：本规格不覆盖，先 hexdump */ }
}
static void wms_on_event(const uint8_t *b, unsigned len) {
    uint16_t l; const uint8_t *v; uint8_t mode = QMI_WMS_MODE_GW;
    if ((v = tlv_find(b, len, QMI_WMS_ER_TLV_MESSAGE_MODE, &l)) && l >= 1) mode = v[0];
    if ((v = tlv_find(b, len, QMI_WMS_ER_TLV_MT_MESSAGE, &l)) && l >= 5) {
        wms_raw_read(v[0], rd32(v + 1), mode);
    } else if ((v = tlv_find(b, len, QMI_WMS_ER_TLV_TRANSFER_ROUTE_MT, &l)) && l >= 8 && 8u + rd16(v + 6) <= l) {
        /* v[0]=ack_ind rd32(v+1)=txn v[5]=format data=v+8 len=rd16(v+6)；数据不含 SMSC 前缀 */
        /* if (v[5] == QMI_WMS_FORMAT_GW_PP) sms_decode_deliver(v + 8, rd16(v + 6), 0, &msg); */
    }
}

/* ---------- Voice ---------- */
static int voice_number(const uint8_t *v, uint16_t l, uint8_t id, char *out, size_t cap) {
    unsigned cnt, off = 1, k;
    if (!v || l < 1) return 0;
    for (cnt = v[0], k = 0; k < cnt; k++) {
        uint8_t nlen;
        if (off + 3 > l) return 0;
        nlen = v[off + 2];
        if (off + 3 + nlen > l) return 0;
        if (v[off] == id) {
            size_t m = nlen < cap - 1 ? nlen : cap - 1;
            memcpy(out, v + off + 3, m); out[m] = 0;
            return 1;            /* v[off+1] 为 presentation indicator */
        }
        off += 3u + nlen;
    }
    return 0;
}
static void voice_on_all_call_status(const uint8_t *b, unsigned len) {
    uint16_t cl, nl; unsigned i, n;
    const uint8_t *ci = tlv_find(b, len, QMI_VOICE_ACS_TLV_CALL_INFO, &cl);
    const uint8_t *rn = tlv_find(b, len, QMI_VOICE_ACS_TLV_REMOTE_NUMBER, &nl);
    if (!ci || cl < 1) return;
    n = ci[0];
    if (1u + n * QMI_VOICE_CALL_INFO_ELEM_LEN > cl) return;
    for (i = 0; i < n; i++) {
        const uint8_t *e = ci + 1 + QMI_VOICE_CALL_INFO_ELEM_LEN * i;
        char num[96] = "";
        voice_number(rn, nl, e[0], num, sizeof num);
        if (e[3] == QMI_VOICE_CALL_DIRECTION_MT &&
            (e[1] == QMI_VOICE_CALL_STATE_INCOMING || e[1] == QMI_VOICE_CALL_STATE_WAITING ||
             e[1] == QMI_VOICE_CALL_STATE_SETUP)) {
            /* 来电：按 call id 去重后通知（num 可能为空，需缓存） */
        } else if (e[1] == QMI_VOICE_CALL_STATE_END) {
            /* 结束：若该 id 从未进入 CONVERSATION 则为未接来电 */
        }
    }
}

int main(void) {
    void *cci, *svcs; qmi_idl_service_object_type wms_o, voice_o;
    uint8_t one = 1, req[16], resp[256]; unsigned n, rlen;
    if (pipe(g_pipe) != 0) return 1;
    cci  = dlopen(QMI_MIN_LIB_CCI, RTLD_NOW | RTLD_GLOBAL);
    svcs = dlopen(QMI_MIN_LIB_SERVICES, RTLD_NOW | RTLD_GLOBAL);
    if (!cci || !svcs) { fprintf(stderr, "dlopen: %s\n", dlerror()); return 1; }
    *(void **)(&p_init)    = dlsym(cci, QMI_MIN_SYM_INIT_INSTANCE);
    *(void **)(&p_send)    = dlsym(cci, QMI_MIN_SYM_SEND_RAW_SYNC);
    *(void **)(&p_release) = dlsym(cci, QMI_MIN_SYM_RELEASE);
    *(void **)(&p_reg_err) = dlsym(cci, QMI_MIN_SYM_REGISTER_ERR_CB);
    if (!p_init || !p_send || !p_release || !p_reg_err) return 1;
    wms_o   = get_svc(svcs, QMI_MIN_SYM_WMS_GET_SVC, QMI_MIN_WMS_IDL_MAJOR);
    voice_o = get_svc(svcs, QMI_MIN_SYM_VOICE_GET_SVC, QMI_MIN_VOICE_IDL_MAJOR);
    if (!wms_o || !voice_o) return 1;
    if (open_client(wms_o, QMI_SVC_WMS, &g_osp_wms, &g_wms) || open_client(voice_o, QMI_SVC_VOICE, &g_osp_voice, &g_voice)) return 1;

    n = tlv_put(req, QMI_WMS_SER_TLV_NEW_MT_MSG, &one, 1);                 /* 10 01 00 01 */
    if (p_send(g_wms, QMI_WMS_SET_EVENT_REPORT, req, n, resp, sizeof resp, &rlen, 5000) != QMI_NO_ERR || resp_error(resp, rlen)) return 1;
    n = tlv_put(req, QMI_VOICE_IR_TLV_CALL_EVENTS, &one, 1);               /* 13 01 00 01 */
    if (p_send(g_voice, QMI_VOICE_INDICATION_REGISTER, req, n, resp, sizeof resp, &rlen, 5000) != QMI_NO_ERR || resp_error(resp, rlen)) return 1;

    for (;;) {                                                             /* 主线程：串行处理 */
        uint8_t hdr[5], body[4000]; uint16_t id, l;
        if (read(g_pipe[0], hdr, 5) != 5) break;
        id = rd16(hdr + 1); l = rd16(hdr + 3);
        if (l && read(g_pipe[0], body, l) != (ssize_t)l) break;
        if (id == 0xFFFF) { /* 服务掉线：在主线程 p_release 后重新 open_client + 重新注册 */ continue; }
        if (hdr[0] == QMI_SVC_WMS && id == QMI_WMS_EVENT_REPORT_IND) wms_on_event(body, l);
        else if (hdr[0] == QMI_SVC_VOICE && id == QMI_VOICE_ALL_CALL_STATUS_IND) voice_on_all_call_status(body, l);
    }
    p_release(g_wms); p_release(g_voice);
    return 0;
}
```

说明：

- `resp_error` 返回 26（NoEffect）时，注册类请求按成功处理。上面为了简短没有单独写这个分支。
- 管道是阻塞的，写满时回调线程会阻塞。如果不希望这样，给写端设置 `O_NONBLOCK`，写失败时计数丢弃。

## 附录 B：SMS-DELIVER 解码参考实现（C99，仅依赖 string.h）

在本机用 `clang -std=c99 -Wall -Wextra -pedantic -fsanitize=address,undefined` 编译，4.8 节的 8 组向量全部通过（含一组截断输入）；另外针对 `armv5te-unknown-linux-gnueabi` 做了语法检查。

```c
#include <stdint.h>
#include <stddef.h>
#include <string.h>

typedef struct {
    char     smsc[24];       /* 可能为空串 */
    char     sender[64];     /* UTF-8；TON=国际时带 '+' */
    uint8_t  sender_toa, pid, dcs;
    int      year, mon, day, hour, min, sec, tz_quarters; /* year 为 2000+YY；tz 以 15 分钟计，可为负 */
    int      alphabet;       /* 0=GSM7 1=8bit 2=UCS2 -1=压缩(不支持) */
    int      has_concat;     /* UDH 里有 IEI 0x00/0x08 */
    uint16_t concat_ref; uint8_t concat_total, concat_seq;
    char     text[720];      /* UTF-8，NUL 结尾；8bit 时为空 */
    size_t   text_len;
    const uint8_t *ud8; size_t ud8_len; /* alphabet==1 时指向去掉 UDH 后的原始字节 */
} sms_deliver_t;

/* GSM 7 bit 默认字母表 -> Unicode（Unicode GSM0338.TXT；0x1B 单独处理） */
static const uint16_t gsm7_base[128] = {
    0x0040, 0x00A3, 0x0024, 0x00A5, 0x00E8, 0x00E9, 0x00F9, 0x00EC,
    0x00F2, 0x00E7, 0x000A, 0x00D8, 0x00F8, 0x000D, 0x00C5, 0x00E5,
    0x0394, 0x005F, 0x03A6, 0x0393, 0x039B, 0x03A9, 0x03A0, 0x03A8,
    0x03A3, 0x0398, 0x039E, 0x00A0, 0x00C6, 0x00E6, 0x00DF, 0x00C9,
    0x0020, 0x0021, 0x0022, 0x0023, 0x00A4, 0x0025, 0x0026, 0x0027,
    0x0028, 0x0029, 0x002A, 0x002B, 0x002C, 0x002D, 0x002E, 0x002F,
    0x0030, 0x0031, 0x0032, 0x0033, 0x0034, 0x0035, 0x0036, 0x0037,
    0x0038, 0x0039, 0x003A, 0x003B, 0x003C, 0x003D, 0x003E, 0x003F,
    0x00A1, 0x0041, 0x0042, 0x0043, 0x0044, 0x0045, 0x0046, 0x0047,
    0x0048, 0x0049, 0x004A, 0x004B, 0x004C, 0x004D, 0x004E, 0x004F,
    0x0050, 0x0051, 0x0052, 0x0053, 0x0054, 0x0055, 0x0056, 0x0057,
    0x0058, 0x0059, 0x005A, 0x00C4, 0x00D6, 0x00D1, 0x00DC, 0x00A7,
    0x00BF, 0x0061, 0x0062, 0x0063, 0x0064, 0x0065, 0x0066, 0x0067,
    0x0068, 0x0069, 0x006A, 0x006B, 0x006C, 0x006D, 0x006E, 0x006F,
    0x0070, 0x0071, 0x0072, 0x0073, 0x0074, 0x0075, 0x0076, 0x0077,
    0x0078, 0x0079, 0x007A, 0x00E4, 0x00F6, 0x00F1, 0x00FC, 0x00E0,
};
/* 扩展表（ESC 0x1B 之后）；未定义的码按 23.038 6.2.1.1 显示基本表字符 */
static uint16_t gsm7_ext(uint8_t c) {
    switch (c) {
    case 0x0A: return 0x000C; case 0x14: return 0x005E; case 0x28: return 0x007B;
    case 0x29: return 0x007D; case 0x2F: return 0x005C; case 0x3C: return 0x005B;
    case 0x3D: return 0x007E; case 0x3E: return 0x005D; case 0x40: return 0x007C;
    case 0x65: return 0x20AC; default:   return gsm7_base[c & 0x7F];
    }
}

static size_t utf8_put(char *o, size_t cap, size_t pos, uint32_t cp) {
    unsigned char b[4]; size_t n;
    if (cp < 0x80)        { b[0] = (unsigned char)cp; n = 1; }
    else if (cp < 0x800)  { b[0] = 0xC0 | (cp >> 6);  b[1] = 0x80 | (cp & 0x3F); n = 2; }
    else if (cp < 0x10000){ b[0] = 0xE0 | (cp >> 12); b[1] = 0x80 | ((cp >> 6) & 0x3F); b[2] = 0x80 | (cp & 0x3F); n = 3; }
    else                  { b[0] = 0xF0 | (cp >> 18); b[1] = 0x80 | ((cp >> 12) & 0x3F);
                            b[2] = 0x80 | ((cp >> 6) & 0x3F); b[3] = 0x80 | (cp & 0x3F); n = 4; }
    if (pos + n + 1 > cap) return pos;          /* 放不下就丢弃，保证 NUL 结尾 */
    memcpy(o + pos, b, n); o[pos + n] = 0; return pos + n;
}

/* 从 bit 偏移 start_bit 起解出 nsept 个 septet（LSB 优先打包，TS 23.038 6.1.2.1.1）并转 UTF-8 */
static size_t gsm7_to_utf8(const uint8_t *b, size_t blen, size_t start_bit, size_t nsept,
                           char *out, size_t cap) {
    size_t pos = 0, k; int esc = 0;
    if (cap) out[0] = 0;
    for (k = 0; k < nsept; k++) {
        size_t bit = start_bit + 7 * k, i = bit >> 3; unsigned s = bit & 7, v;
        if (bit + 7 > blen * 8) break;              /* 越界保护 */
        v = b[i] >> s;
        if (s > 1) v |= (unsigned)b[i + 1] << (8 - s);
        v &= 0x7F;
        if (esc)            { pos = utf8_put(out, cap, pos, gsm7_ext((uint8_t)v)); esc = 0; }
        else if (v == 0x1B) esc = 1;
        else                pos = utf8_put(out, cap, pos, gsm7_base[v]);
    }
    if (esc) pos = utf8_put(out, cap, pos, 0x0020);  /* 结尾孤立 ESC 按空格显示 */
    return pos;
}

/* 半字节 BCD（低半字节在前），0xF 为填充 */
static void bcd_to_str(const uint8_t *p, unsigned ndigits, char *out, size_t cap) {
    static const char map[] = "0123456789*#abc";
    size_t o = 0; unsigned i;
    for (i = 0; i < ndigits && o + 1 < cap; i++) {
        unsigned nib = (i & 1) ? (p[i / 2] >> 4) : (p[i / 2] & 0x0F);
        if (nib == 0x0F) break;
        out[o++] = map[nib];
    }
    out[o] = 0;
}
static int bcd2(uint8_t b) { return (b & 0x0F) * 10 + (b >> 4); }   /* 交换半字节的两位十进制 */

static int dcs_alphabet(uint8_t dcs) {            /* TS 23.038 第 4 章 */
    uint8_t g = dcs >> 4;
    if (g <= 0x07) {                               /* 00xx / 01xx */
        if (dcs & 0x20) return -1;                 /* 压缩 */
        switch ((dcs >> 2) & 3) { case 1: return 1; case 2: return 2; default: return 0; } /* 11 保留→按 GSM7 */
    }
    if (g == 0x0E) return 2;                       /* MWI store, UCS2 */
    if (g == 0x0F) return (dcs & 0x04) ? 1 : 0;
    return 0;                                      /* 1100/1101 为 GSM7；1000..1011 保留→按 GSM7 */
}

/* has_smsc：Raw Read 返回的数据为 1；Event Report 的 transfer-route 数据按 ModemManager 为 0。
 * 返回 0 成功；<0 格式错误；-2 表示不是 SMS-DELIVER（例如 MO 的 SUBMIT 或 STATUS-REPORT） */
int sms_decode_deliver(const uint8_t *p, size_t n, int has_smsc, sms_deliver_t *m) {
    size_t i = 0, oabytes, udbytes, hdr = 0;
    uint8_t fo, oalen, toa, udl;
    const uint8_t *ud;
    memset(m, 0, sizeof *m);
    if (has_smsc) {                                /* SMSC：长度(八位组数，含 TOA) + TOA + BCD */
        uint8_t sl;
        if (n < 1) return -1;
        sl = p[0];
        if ((size_t)1 + sl > n) return -1;
        if (sl >= 2) {
            size_t o = 0;
            if ((p[1] & 0x70) == 0x10) m->smsc[o++] = '+';
            bcd_to_str(p + 2, (unsigned)(sl - 1) * 2, m->smsc + o, sizeof m->smsc - o);
        }
        i = (size_t)1 + sl;
    }
    if (i + 3 > n) return -1;
    fo = p[i++];
    if ((fo & 0x03) != 0x00) return -2;            /* TP-MTI 必须为 00 */
    oalen = p[i++];                                 /* TP-OA 长度 = 有效半字节数 */
    toa = p[i++]; m->sender_toa = toa;
    oabytes = ((size_t)oalen + 1) / 2;
    if (i + oabytes > n) return -1;
    if ((toa & 0x70) == 0x50) {                    /* TON=101 字母数字：GSM7 打包 */
        gsm7_to_utf8(p + i, oabytes, 0, (size_t)oalen * 4 / 7, m->sender, sizeof m->sender);
    } else {
        size_t o = 0;
        if ((toa & 0x70) == 0x10) m->sender[o++] = '+';
        bcd_to_str(p + i, oalen, m->sender + o, sizeof m->sender - o);
    }
    i += oabytes;
    if (i + 10 > n) return -1;                     /* PID + DCS + SCTS(7) + UDL */
    m->pid = p[i++];
    m->dcs = p[i++];
    m->year = 2000 + bcd2(p[i]); m->mon = bcd2(p[i + 1]); m->day = bcd2(p[i + 2]);
    m->hour = bcd2(p[i + 3]);    m->min = bcd2(p[i + 4]); m->sec = bcd2(p[i + 5]);
    m->tz_quarters = ((p[i + 6] & 0x07) * 10 + (p[i + 6] >> 4)) * ((p[i + 6] & 0x08) ? -1 : 1);
    i += 7;
    udl = p[i++];
    ud = p + i;
    m->alphabet = dcs_alphabet(m->dcs);
    udbytes = (m->alphabet == 0) ? ((size_t)udl * 7 + 7) / 8 : udl;
    if (udbytes > n - i) return -1;
    if (fo & 0x40) {                               /* TP-UDHI：UDHL + IE 列表 */
        size_t j;
        if (udbytes < 1) return -1;
        hdr = (size_t)ud[0] + 1;
        if (hdr > udbytes) return -1;
        for (j = 1; j + 2 <= hdr; ) {
            uint8_t iei = ud[j], iedl = ud[j + 1];
            if (j + 2 + iedl > hdr) break;
            if (iei == 0x00 && iedl == 3) {
                m->has_concat = 1; m->concat_ref = ud[j + 2];
                m->concat_total = ud[j + 3]; m->concat_seq = ud[j + 4];
            } else if (iei == 0x08 && iedl == 4) {
                m->has_concat = 1; m->concat_ref = (uint16_t)((ud[j + 2] << 8) | ud[j + 3]);
                m->concat_total = ud[j + 4]; m->concat_seq = ud[j + 5];
            }
            j += 2 + (size_t)iedl;
        }
    }
    if (m->alphabet == 0) {
        size_t start = (hdr * 8 + 6) / 7 * 7;     /* UDH 后补填充位到 septet 边界 */
        if (udl < start / 7) return -1;
        m->text_len = gsm7_to_utf8(ud, udbytes, start, udl - start / 7, m->text, sizeof m->text);
    } else if (m->alphabet == 2) {                 /* UCS2，按 UTF-16BE 处理代理对 */
        size_t k, end, pos = 0;
        if (udl < hdr) return -1;
        end = hdr + ((udl - hdr) & ~(size_t)1);    /* 奇数字节时丢弃最后 1 字节 */
        for (k = hdr; k + 2 <= end; k += 2) {
            uint32_t cu = ((uint32_t)ud[k] << 8) | ud[k + 1];
            if (cu >= 0xD800 && cu <= 0xDBFF && k + 4 <= end) {
                uint32_t lo = ((uint32_t)ud[k + 2] << 8) | ud[k + 3];
                if (lo >= 0xDC00 && lo <= 0xDFFF) { cu = 0x10000 + ((cu - 0xD800) << 10) + (lo - 0xDC00); k += 2; }
            }
            pos = utf8_put(m->text, sizeof m->text, pos, cu);
        }
        m->text_len = pos;
    } else if (m->alphabet == 1) {
        if (udl < hdr) return -1;
        m->ud8 = ud + hdr; m->ud8_len = udl - hdr;
    }
    return 0;
}
```
