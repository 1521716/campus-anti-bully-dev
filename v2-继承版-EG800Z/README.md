# v2 · 继承版-EG800Z（★ 当前主线）

> 把 v1 的 ESP8266 换成移远 EG800Z（Cat.1 4G），业务逻辑一行没改。
> **这是目前唯一能跑通"设备 → 服务器 → 小程序"完整链路的版本。**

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

---

## 二、能做什么

1. **关键词触发**：ASRPRO 识别到敏感词，串口吐命令号（1~42），查表得关键字；
2. **按键触发**：按 PB9 直接报警；
3. **录音 8 秒**：TIM3 触发 ADC1 采样，DMA 搬运，写 WAV 到 TF 卡（256044 字节）；
4. **上报事件**：MQTT `alarm/post`，带设备号、事件 ID、关键字；
5. **接收上传指令**：后端下发预签名 URL（`alarm/upload` 主题）；
6. **上传音频**：`QFUPL` 灌进模块 UFS → `QHTTPPUTFILE` 让模块自己 PUT 到 MinIO，**42 秒**；
7. **回报结果**：`alarm/confirm` 告诉后端成功/失败，后端据此更新 `file_status`；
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

> **keepalive 必须是 180 秒**。上传一次 42 秒，如果按默认 60 秒，
> 上传期间没空回心跳，broker 会把连接踢掉，回执就发不出去。

---

## 四、一次告警的完整时序（2026-11-25 19:14 实测）

```
19:17:31.161  cmd 24 len 2                        ← ASRPRO 吐出命令号 "24"
19:17:31.348  WAV rec start: 0:/2026-11-25_19_14_43_0.wav
19:17:39.569  WAV saved, bytes=256000             ← 8.2 秒录完
19:17:39.724  alarm/post ok                       ← MQTT 上报事件（+QMTPUBEX: 0,0,0）
19:17:40.098  +QMTRECV: ...alarm/upload...        ← 收到预签名 URL（361 字节）
              upload url 361
              upload start
19:18:03.280  upload staged 256044                ← 灌 UFS 用了 23.5 秒
                  （静默 18.5 秒，数据不走串口）
19:18:21.769  upload done                         ← 模块 PUT 完成，HTTP 200
19:18:21.910  +QMTPUBEX: 0,0,0                    ← alarm/confirm 回执发出
```

总耗时：从喊话到回执 **约 50 秒**（录音 8 + 上传 42）。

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

## 六、源码结构

```
v2-继承版-EG800Z/
├── Project.uvprojx          Keil 工程（双击打开）
├── Project.uvoptx           调试/用户选项
├── User/main.c              主流程：初始化、录音、按键、语音命令查表
├── Hardware/
│   ├── campus_config.h      ★ 所有可调参数与凭据（改配置只看这个文件）
│   ├── campus_mqtt.c        ★ 业务层：MQTT 上报、上传三段式、去重、绑定码
│   ├── net_eg800z.c         ★ 4G AT 驱动层：联网、MQTT、NTP
│   ├── net_eg800z.h         对外接口 + NET_RX_BUF/LEN/DONE 短别名
│   ├── Serial.c             USART3 + printf 重定向
│   ├── usart.c              USART1 调试口
│   ├── Key.c / LED.c        按键与灯
│   ├── OLED.c / MyI2C.c     OLED 与软件 I2C
│   ├── tf_card.c / sd_spi.c TF 卡挂载与 SPI
│   └── Common.c             通用工具
├── Alarm/alarm.c            告警触发（v2 已合并成 Alarm_VoiceKeyword）
├── Time.c                   时间戳与 NTP 结果缓存
├── Library/                 STM32 标准外设库
├── Start/                   启动文件 + CMSIS
├── System/                  Delay、定时器
├── ff.c / ff.h / ffconf.h   FatFs
├── diskio.c                 FatFs 的 SPI 磁盘驱动
└── RTE/                     Keil 运行时环境头
```

### 分层

```
main.c
  ├─ VoiceCommand_Handle()     命令号 → kVoiceAlarmKeyword[] → 关键字
  ├─ Alarm_VoiceKeyword()      触发录音 + 上报
  └─ App_Loop()                录音写卡、按键扫描
        │
Campus_MQTT_*  （campus_mqtt.c，业务层）
  ├─ Campus_MQTT_ReportAlarm()     alarm/post
  ├─ Campus_HandleUploadCmd()      解析 upload_url → 上传
  ├─ Campus_UploadStageToUfs()     ① QFUPL
  ├─ Campus_UploadSetUrl()         ② QHTTPURL
  ├─ Campus_UploadPutFile()        ③ QHTTPPUTFILE
  └─ Campus_MQTT_SendConfirm()     alarm/confirm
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

## 七、编译与烧录

```
Keil MDK 5 + ARMCC V5.06 + STM32F1xx_DFP
打开 Project.uvprojx → F7 编译 → F8 烧录（ST-Link，SWD，Port 选 SW）
```

命令行：

```bat
"D:\Keil5\UV4\UV4.exe" -b Project.uvprojx -j0 -o build_out.log
```

**体积**：ROM 31940 / 32768（余 828），RAM 17560 / 20480（余 2920）。
**编码**：本目录全部源文件是 **UTF-8**，`printf` 只能写英文，
中文只能放注释里——否则 ARMCC 报 `#870-D`。

详细见 [`../docs/构建与烧录.md`](../docs/构建与烧录.md)。

---

## 八、已知问题与坑

| 问题 | 现象 | 现状 |
|---|---|---|
| `+QHTTPPUTFILE:` 分片到达 | status 读成 0 或 2，200 被判成 rejected | **已修**：`Campus_ParsePutFileUrc()` 要求第三段逗号到齐，并 100×20ms 重试 |
| 缓冲帧残值 | `strstr` 读进上一帧的旧字节 | **已修**：解析前按 `NET_RX_LEN` 补 `'\0'` |
| 上传期间串口静默 18 秒 | 以为死机 | 正常：PUT 阶段数据不走 UART |
| NET 灯快闪 | 以为掉线 | 正常：`125ms/125ms` 就是"数据传输中" |
| `+QMTOPEN` 偶发 6 秒 | 平时 1 秒 | 偶发，基站分配延迟，不影响功能 |
| `TF Mount fr=13` | 挂载失败 | 未处理，重插卡/重上电可恢复 |
| PB5 进 AT 穿透模式 | 进去出不来 | 已知缺陷，只能断电 |
| 绑定码 OLED | 占用 ~1.7KB Flash | 想加功能时优先砍这个 |
| 小程序显示原始关键字 | 20~42 号显示成 `coercion_shut_up` | 前端映射表待补，与固件无关 |

---

## 九、想改东西改哪里

| 想改什么 | 改哪个文件 |
|---|---|
| WiFi/APN、服务器地址、设备号、密钥 | `Hardware/campus_config.h` |
| 录音时长、采样率 | `User/main.c` 顶部两个宏 |
| 加/改语音命令 | `User/main.c: kVoiceAlarmKeyword[]` + `VOICE_CMD_MAX` |
| 上报 JSON 字段 | `Hardware/campus_mqtt.c: Campus_MQTT_ReportAlarm()` |
| 上传超时、重试次数 | `Hardware/campus_mqtt.c` 的 `Upload*` 三个函数 |
| AT 指令、重连策略 | `Hardware/net_eg800z.c` |
| 心跳、NTP 间隔 | `Hardware/campus_config.h` |

改完务必：`F7` 编译看 ROM 是否超 32768；烧录后按 PB9 跑一次全链路；
到服务器确认 `file_status=SUCCESS`。

---

## 十、相关文档

- [`../docs/EG800Z上传链路开发日志.md`](../docs/EG800Z上传链路开发日志.md) —— 上传架构的全部推导与踩坑
- [`../docs/语音命令与敏感词表.md`](../docs/语音命令与敏感词表.md) —— 42 条命令对照
- [`../docs/硬件与接线.md`](../docs/硬件与接线.md) —— 引脚与接线
- [`../docs/版本对比.md`](../docs/版本对比.md) —— 与其余三版的差异
