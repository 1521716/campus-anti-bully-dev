# v2 · 继承版-EG800Z（★ 当前主线）

> 把 v1 的 ESP8266 换成移远 EG800Z（Cat.1 4G），业务逻辑一行没改。
> **这是目前唯一能跑通"设备 → 服务器 → 小程序"完整链路的版本。**
> 2026-12-28 完成结构收尾与 3 个通信健壮性修复，并用 UPS 纯电池实测跑通全链路。

---

## 一、定位

上一届的代码（v1）联网靠 ESP-01S，依赖校园 WiFi，信号一弱就传不完 320KB。
2026-11-25 把联网模块换成 4G，同时把上传架构整个换掉，其余全部保留。

换模块能做到"业务逻辑不动"，是因为 v1 当初就把 AT 指令封成了
`ESP8266_*` 一组函数；v2 只是把实现换成 `Net_*`，函数形状一模一样：

| v1 | v2 |
|---|---|
| `ESP8266_Init()` | `Net_Init()` |
| `ESP8266_StaTcpClient()` | `Net_Connect()` |
| `ESP8266_Cmd()` | `Net_Cmd()` |
| `ESP8266_WaitResponse()` | `Net_WaitResponse()` |
| `ESP8266_SendRawBuffer()` | `Net_SendRawBuffer()` |

`campus_mqtt.c` 里的告警上报、去重缓存、绑定码、回执逻辑，一行没动。
2026-12-28 又按 v4 的目录标准整理了工程、清掉 ESP8266 时代残留，并修了 3 个真 bug
（详见第九节）。

---

## 二、能做什么

1. **关键词触发**：ASRPRO 识别到敏感词，串口吐命令号（1~42），查表得关键字；
2. **按键触发**：按 PB9 直接报警；
3. **录音 8 秒**：TIM3 触发 ADC1 采样，DMA 搬运，写 WAV 到 TF 卡（256044 字节）；
4. **上报事件**：MQTT `alarm/post`，带设备号、事件 ID、关键字；
5. **接收上传指令**：后端下发预签名 URL（`alarm/upload` 主题）；
6. **上传音频**：`QFUPL` 灌进模块 UFS → `QHTTPPUTFILE` 让模块自己 PUT 到 MinIO，约 42~50 秒；
7. **回报结果**：`alarm/confirm` 告诉后端成功/失败，后端据此更新 `file_status`；
   confirm 发送失败会记 pending，重连后自动补发；
8. **心跳**：每 120 秒发一次在线状态；
9. **NTP 对时**：每 24 小时一次；
10. **绑定码**：按 PB3，OLED 显示 6 位数字，30 秒有效，小程序扫码绑定。

---

## 三、关键参数

| 参数 | 值 | 位置 |
|---|---|---|
| 采样率 | 16000 Hz | `User/main.c: AUDIO_SAMPLE_RATE_HZ` |
| 录音时长 | **8 秒** | `User/main.c: AUDIO_RECORD_SECONDS` |
| 采样位深 / 声道 | 16bit / 单声道 | — |
| WAV 大小 | 256044 字节（44 字节头 + 256000 数据） | — |
| DMA 缓冲 | 800 点（50ms 一圈，半圈 25ms 唤醒一次） | `AUDIO_DMA_BUF_SIZE` |
| MQTT QoS | 1 | `campus_config.h: CAMPUS_MQTT_QOS` |
| MQTT keepalive | **180 秒** | `net_eg800z.c: AT+QMTCFG` |
| 心跳间隔 | **120 秒** | `CAMPUS_ONLINE_INTERVAL_MS` |
| NTP 间隔 | **24 小时** | `CAMPUS_NTP_SYNC_INTERVAL_MS` |
| 去重缓存 | 6 条 | `CAMPUS_DEDUP_CACHE_SIZE` |
| 上传 chunk | 512 字节（仅影响 `f_read` 次数） | `CAMPUS_HTTP_UPLOAD_CHUNK_SIZE` |
| 命令间隔 | 20ms | `NET_CMD_GAP_MS`（**不能设 0**，两颗命令挤一起会错位） |

> **keepalive 必须是 180 秒**。上传一次 42~50 秒，如果按默认 60 秒，
> 上传期间没空回心跳，broker 会把连接踢掉，回执就发不出去。

---

## 四、一次告警的完整时序（2026-12-28 21:12 实测，UPS 纯电池供电）

```
21:12:44.272  WAV rec start: 0:/2026-12-28_21_12_32_0.wav
21:12:52.390  WAV saved, bytes=256000              ← 8.1 秒录完
21:12:52.522  alarm/post ok                        ← MQTT 上报事件（+QMTPUBEX: 0,0,0）
21:12:52.984  +QMTRECV: ...alarm/upload...         ← 收到预签名 URL（361 字节）
              upload url 361
              upload start
21:13:16.286  upload staged 256044                 ← 灌 UFS 用了 23.2 秒
                  （随后静默约 25 秒，数据不走串口）
21:13:41.312  upload done                          ← 模块 PUT 完成，HTTP 200
21:13:41.439  +QMTPUBEX: 0,0,0                     ← alarm/confirm 回执发出
21:14:34.992  +QMTPUBEX: 0,0,0                     ← 下一个 online 心跳（120s 周期）
```

总耗时：从喊话到回执 **约 57 秒**（录音 8 + 上传 48）。

> 更早一次插充电器的记录是 50 秒（2026-11-25）；纯电池这次 PUT 阶段多花约 7 秒，
> 属于基站/网络波动，不影响成功。

---

## 五、上传为什么这么绕

三段式，缺一不可：

```
① AT+QFUPL="UFS:cw.wav",256044,120
     CONNECT → 灌 WAV 裸流 → 等 +QFUPL:
     （把文件搬进模块自己的 647KB UFS 分区）

② AT+QHTTPURL=361,80
     CONNECT → 灌 URL（不带回车）→ OK
     （告诉模块往哪儿 PUT）

③ AT+QHTTPPUTFILE="UFS:cw.wav",120
     等 +QHTTPPUTFILE: <err>,<status>,<len>
     （模块自己读文件、自己发 HTTP，数据不经过 UART）
```

**为什么不用更简单的 `AT+QHTTPPUT`？**
它的数据模式实测**上限 65535 字节**（65324 能收、65637 回 ERROR），
规格书写 `(1-1024000)` 是虚的。256KB 一包塞不进去。

**为什么不用逐块 `QISEND`？**
320KB 要 1250 次 `>`+`SEND OK` 握手，实测 53~113 秒，空口一抖就 12 秒超时。
把块从 512 提到 1024 会因背压把模块缓冲灌死（第 64 块卡住）。

**透传（`access_mode=2`）为什么不行？**
这颗固件（`EG800ZCNLAR07A05M04`）`AT+QIOPEN ...,0,2` 恒回 ERROR，
`AT+QIGETERROR` 给出 `552,invalid parameters` —— `access_mode` 只接受 0/1。

完整推导、失败的尝试、URC 解析的坑，见
[`../docs/EG800Z上传链路开发日志.md`](../docs/EG800Z上传链路开发日志.md)。

---

## 六、源码结构（2026-12-28 整理后，与 v4 对齐）

```
v2-继承版-EG800Z/
├── Project.uvprojx          Keil 工程（双击打开），分组见下
├── Project.uvoptx           调试/用户选项
├── User/
│   ├── main.c               主流程：初始化、录音、按键、语音命令查表
│   └── stm32f10x_it.c       USART1/USART2 中断、DMA 标志
├── Hardware/
│   ├── campus_config.h      ★ 所有可调参数与凭据（改配置只看这个文件）
│   ├── campus_mqtt.c        ★ 业务层：MQTT 上报、上传三段式、去重、绑定码
│   ├── net_eg800z.c         ★ 4G AT 驱动层：联网、MQTT、NTP
│   ├── net_eg800z.h         对外接口 + NET_RX_BUF/LEN/DONE 短别名
│   ├── net_port.h           最小端口层：USART2 引脚宏、接收缓冲、全局状态声明
│   ├── Serial.c             USART3（ASRPRO）+ printf 重定向
│   ├── usart.c              USART1 调试口
│   ├── Key.c / LED.c        按键与灯
│   ├── OLED.c / MyI2C.c     OLED 与软件 I2C
│   ├── tf_card.c / sd_spi.c TF 卡挂载与 SPI
│   └── Common.c             通用工具
├── Alarm/alarm.c            告警触发（v2 已合并成 Alarm_VoiceKeyword）
├── System/
│   ├── Time.c / Time.h      时间戳与 NTP 结果缓存
│   ├── Delay.c / Delay.h    延时
│   └── bsp_timer.c / bsp_gpio.c
├── FatFs/                   FatFs 文件系统（ff.c/h、ffconf.h、diskio.c/h 等 7 个）
├── Library/                 STM32 标准外设库
├── Start/                   启动文件 + CMSIS
└── RTE/                     Keil 运行时环境头
```

Keil 工程分组：`Start / Library / System / Hardware / User / Alarm / Time / SD / FatFs`，
IncludePath：`.\Start;.\Library;.\User;.\System;.\Hardware;.\FatFs;.`。

### 分层

```
main.c
  ├─ VoiceCommand_Handle()     命令号 → kVoiceAlarmKeyword[] → 关键字
  ├─ Alarm_VoiceKeyword()      触发录音 + 上报
  └─ 主循环                     录音写卡、按键扫描、MQTT 重连/保活、NTP
        │
Campus_MQTT_*  （campus_mqtt.c，业务层）
  ├─ Campus_MQTT_ReportAlarm()     alarm/post
  ├─ Campus_HandleUploadCmd()      解析 upload_url → 上传
  ├─ Campus_UploadStageToUfs()     ① QFUPL
  ├─ Campus_UploadSetUrl()         ② QHTTPURL
  ├─ Campus_UploadPutFile()        ③ QHTTPPUTFILE
  ├─ Campus_MQTT_PublishConfirm()  alarm/confirm（失败由 Service 补发）
  └─ Campus_MQTT_Service()         心跳 + confirm 补发
        │
Net_*  （net_eg800z.c，AT 驱动层）
  ├─ Net_Init / Net_Connect        PDP + MQTT 连接
  ├─ Net_Cmd / Net_CmdLine         发命令、等应答
  ├─ Net_Publish / Net_Poll        发布、收 URC
  └─ Net_SyncTime                  NTP
```

**要加功能，先判断加在哪一层**：改 JSON 字段去 `campus_mqtt.c`，
改 AT 指令去 `net_eg800z.c`，改流程去 `main.c`。

---

## 七、硬件与供电要求（纯电池稳定运行的前提）

```
手机充电器 5V/2A+ ──Type-C──> UPS 模块（5V/3A，2 节 18650 并联）
                                  │ UPS+ / UPS−
                                  ▼
                           5V 母线（面包板上轨）
                  ┌───────────────┼────────────────┐
             STM32 5V        EG800Z VIN        ASRPRO 5V
                  │ 3.3V 输出
                  ▼
           3.3V 母线（下轨）→ MAX9814 / TF 卡 / OLED / LED
```

- **EG800Z 的 VIN/GND 必须用短杜邦线（≤5cm）** 接到 5V 母线；
- **紧贴 EG800Z 的 VIN/GND 跨接 1000µF/16V 电解电容**（长脚 + 接 VIN，短脚 − 接 GND）；
- ST-Link 的 3.3V 不接；EG800Z / ASRPRO 的 USB/Type-C 运行时不插；
  USB-TTL 只接 TX/RX/GND；
- UPS 必须装电池才能带载（只插 Type-C 不装电池，一接负载母线会掉到 3V）。

> 2026-12 之前纯电池"能成功 1~2 次后必超时/模块复位"，根因不是电池容量，而是
> 长杜邦线阻抗 + 缺少局部储能，发射瞬间把 VIN 拉低导致模块欠压复位。
> 短杜邦线 + 就近 1000µF 电容后，纯电池连续多次与完整流程均通过。

面包板逐脚接法见 [`../docs/硬件资料/整机接线表-面包板版.html`](../docs/硬件资料/整机接线表-面包板版.html)。

---

## 八、编译与烧录

```
Keil MDK 5 + ARMCC V5.06 + STM32F1xx_DFP
打开 Project.uvprojx → F7 编译 → F8 烧录（ST-Link，SWD，Port 选 SW）
```

命令行：

```bat
"D:\Keil5\UV4\UV4.exe" -b Project.uvprojx -j0 -o build_out.log
```

**体积**（2026-12-28 全量重建，0 Error / 0 Warning）：
ROM **31964 / 32768（余 804）**，RAM **17560 / 20480（余 2920）**。
Code=28596，RO-data=3176，RW-data=192，ZI-data=17368。

**编码**：本目录全部源文件是 **UTF-8**，`printf` 只能写英文，
中文只能放注释里——否则 ARMCC 报 `#870-D`。

详细见 [`../docs/构建与烧录.md`](../docs/构建与烧录.md)。

---

## 九、已知问题与坑

| 问题 | 现象 | 现状 |
|---|---|---|
| 纯电池上传超时 / 模块复位 | `upload put timeout` 180s、IP 变化、confirm 丢 | **已解决（硬件）**：EG800Z 短杜邦线 + 紧贴 VIN/GND 并 1000µF/16V |
| `AT+CPIN?` 误判成功 | 没卡 / 卡未就绪时仍判 SIM ready，一路走到搜网超时 | **已修**：`Net_CmdLine` + 必须含 `+CPIN: READY` 且无 ERROR |
| `QHTTPPUTFILE` 收到 ERROR 白等 | 会话忙 703 等直接 ERROR，仍继续等 180 秒 | **已修**：收到 ERROR 立即返回失败 |
| `alarm/confirm` 失败无补发 | 上传成功但模块刚好复位，后端 uploading 超时被判 FAILED | **已修**：去重表加 `confirmPending`，MQTT 恢复后由 `Campus_MQTT_Service()` 补发 |
| `+QHTTPPUTFILE:` 分片到达 | status 读成 0 或 2，200 被判成 rejected | **已修**：`Campus_ParsePutFileUrc()` 要求第三段逗号到齐，并 100×20ms 重试 |
| 缓冲帧残值 | `strstr` 读进上一帧的旧字节 | **已修**：解析前按 `NET_RX_LEN` 补 `'\0'` |
| 上传期间串口静默 ~25 秒 | 以为死机 | 正常：PUT 阶段数据不走 UART |
| NET 灯快闪 | 以为掉线 | 正常：`125ms/125ms` 就是"数据传输中" |
| `+QMTOPEN` 偶发 6 秒 | 平时 1 秒 | 偶发，基站分配延迟，不影响功能 |
| `TF Mount fr=13` | 上电第一次挂载失败（`FR_NO_FILESYSTEM`） | 录音时 `Wav_Start()` 会重新 `TF_Card_Mount()` 自愈；可加 2~3 次重试让它更干净 |
| PB5 按键 | 原 AT 透传入口 | **已删除**：`g_PassthroughMode`/`Open_Penetmode()` 已移除，PB5 不再有功能 |
| 绑定码 OLED | 占用 ~1.7KB Flash | 想加功能时优先砍这个 |
| 小程序显示原始关键字 | 20~42 号显示成 `coercion_shut_up` | 前端映射表待补，与固件无关 |

---

## 十、2026-12-28 结构清理与 bug 修复摘要

**清理（对齐 v4 的目录标准）**
- 删除：`Onenet/`、`oss_c_sdk/`、`oss_api.*`、`third_party/`、`ALARM.c/h`、顶层重复的
  `core_cm3.h` / `stm32f10x_conf.h`、`Hardware/esp8266.c`、`Hardware/bsp_Alarm.c/h`、
  `Hardware/net_eg800z.c.bak`、`.linktest/`、各类 build 日志与备份；
- 移动：FatFs 相关 7 个文件 → `FatFs/`；`Time.c/h` → `System/`；
- 删 `Hardware/esp8266.h` → 新建最小端口层 `Hardware/net_port.h`（68 行）；
- `g_ESP8266RawBusy` → `g_NetBusy`；删 `flag` 死代码、删 `ProcessMQTTSubRecv()` 转发壳；
- `campus_config.h` 删 `CAMPUS_WIFI_SSID/PASSWORD`、`CAMPUS_MQTT_USER_CMD`、
  `CAMPUS_NTP_GET_TIME_CMD` 兼容别名；
- 删 AT 透传：`g_PassthroughMode`、`Open_Penetmode()`、主循环分支、USART1 转发；
- Keil 工程新增 `FatFs` 组；`SD` 组只留 `tf_card`/`sd_spi`；IncludePath 修正为
  `.\Start;.\Library;.\User;.\System;.\Hardware;.\FatFs;.`；
- 保留：绑定码（BindCode + OLED）、`g_MqttConnected` 等变量名。

**修复 3 个 bug**（见表第九节前 4 行）。

---

## 十一、想改东西改哪里

| 想改什么 | 改哪个文件 |
|---|---|
| APN、服务器地址、设备号、密钥 | `Hardware/campus_config.h` |
| 录音时长、采样率 | `User/main.c` 顶部两个宏 |
| 加/改语音命令 | `User/main.c: kVoiceAlarmKeyword[]` + `VOICE_CMD_MAX` |
| 上报 JSON 字段 | `Hardware/campus_mqtt.c: Campus_MQTT_ReportAlarm()` |
| 上传超时、重试次数 | `Hardware/campus_mqtt.c` 的 `Upload*` 三个函数 |
| AT 指令、重连策略 | `Hardware/net_eg800z.c` |
| 心跳、NTP 间隔 | `Hardware/campus_config.h` |

改完务必：`F7` 编译看 ROM 是否超 32768；烧录后按 PB9 跑一次全链路；
到服务器确认 `file_status=SUCCESS`。

---

## 十二、相关文档

- [`../docs/EG800Z上传链路开发日志.md`](../docs/EG800Z上传链路开发日志.md) —— 上传架构的全部推导、踩坑与 2026-12-28 验证
- [`../docs/硬件与接线.md`](../docs/硬件与接线.md) —— 引脚、供电与接线
- [`../docs/硬件资料/整机接线表-面包板版.html`](../docs/硬件资料/整机接线表-面包板版.html) —— 面包板逐脚接线表
- [`../docs/语音命令与敏感词表.md`](../docs/语音命令与敏感词表.md) —— 42 条命令对照
- [`../docs/版本对比.md`](../docs/版本对比.md) —— 与其余三版的差异
