# v1 · 继承版-ESP8266（WiFi 方案）

> 上一届交接过来的代码，本项目的起点。录音 + MQTT 上报 + 音频上传整条链路
> 都是在这一版跑通的，联网靠 ESP-01S（ESP8266）。

---

## 一、定位

这是**历史版本**，保留用于对照与讲演进史。当前不建议在实际演示中使用，原因很简单：
它依赖 WiFi，校园网信号一弱就传不完 320KB。但它把"喊话 → 录音 → 上传 → 小程序"
跑通了，是 v2 的基础。

如果要做演示，用 [`v2`](../v2-继承版-EG800Z/)。如果只想本地录音，用 [`v3`](../v3-重写版/)。

---

## 二、能做什么

1. **关键词触发**：ASRPRO 串口吐命令号（1~42），`switch` 分发到 18 个告警函数；
2. **按键触发**：PB9 报警；
3. **录音 10 秒**：320044 字节 WAV 存 TF 卡；
4. **连 WiFi**：ESP-01S 作 STA 接入，AT 指令驱动；
5. **MQTT 上报**：自定义 TCP + MQTT 组包（`AT+CIPSTART` / `CIPSEND` 手拼协议）；
6. **上传音频**：TCP 透传 + `CIPSEND` 分块 PUT（**256 字节/块**）；
7. **NTP 对时**：6 小时一次；
8. **绑定码**：PB3 触发，OLED 显示 6 位数字；
9. **AT 穿透调试**：PB5 进入，可直接发 AT 指令（**进去出不来，只能断电**）。

---

## 三、关键参数

| 参数 | 值 | 位置 |
|---|---|---|
| 采样率 | 16000 Hz（实际 16129 Hz，分频取整误差） | `User/main.c` |
| 录音时长 | 10 秒 | `AUDIO_RECORD_SECONDS` |
| WAV 大小 | 320044 字节 | — |
| 上传块大小 | **256 字节** | `CAMPUS_HTTP_UPLOAD_CHUNK_SIZE` |
| 上传应答超时 | 90 秒 | `CAMPUS_HTTP_UPLOAD_RESPONSE_TIMEOUT_MS` |
| MQTT QoS | 1 | `CAMPUS_MQTT_QOS` |
| 心跳间隔 | 60 秒 | `CAMPUS_ONLINE_INTERVAL_MS` |
| NTP 间隔 | 6 小时 | `CAMPUS_NTP_SYNC_INTERVAL_MS` |
| 绑定码有效期 | 30 秒 | `CAMPUS_BIND_CODE_VALID_MS` |
| 去重缓存 | 6 条 | `CAMPUS_DEDUP_CACHE_SIZE` |

---

## 四、上传怎么做的

ESP8266 时代用的是**透传**（`AT+CIPMODE=1`，即 `UnvarnishSend`）：
串口写什么，模块就往 TCP 连接里发什么，不再回 `>` 提示符。

```
AT+CIPSTART="TCP","<host>",<port>
AT+CIPMODE=1
AT+CIPSEND                    → 回 ">"
  （此后串口写入的字节直接进 TCP，不再需要逐块握手）
  写 HTTP 请求头
  写 320KB WAV（按 256 字节一段写，中间靠延时控速）
+++                           → 退出透传
```

优势是**没有逐块握手**，劣势是：

- 无法知道服务器什么时候回包（透传模式下收包要靠 `+IPD`）；
- 一旦空口抖动，写入的字节会丢，而且没有任何反馈；
- 320KB 实测 53~113 秒，经常超过后端 5 分钟的签名有效期。

这也是 v2 换 4G 时下决心改架构的直接原因。

---

## 五、源码结构

```
v1-继承版-ESP8266/
├── Project.uvprojx
├── User/main.c              主流程（741 行）
├── Hardware/
│   ├── esp8266.c/.h         ★ ESP8266 AT 驱动（824 行）
│   ├── campus_config.h      配置（WiFi、MQTT、设备号）
│   ├── campus_mqtt.c        业务层：上报、上传、绑定码、去重
│   ├── Serial.c / usart.c   串口
│   ├── Key.c / LED.c        按键与灯
│   ├── OLED.c / MyI2C.c     显示
│   └── tf_card.c / sd_spi.c TF 卡
├── Alarm/alarm.c            18 个 Alarm_xxx() 包装 + Alarm_VoiceKeyword
├── Time.c                   时间与 NTP 缓存
├── Library/ Start/ System/  标准库与启动文件
├── ff.c / diskio.c          FatFs
└── RTE/
```

> 目录里还能看到 `oss_api.c`、`oss_c_sdk/`、`third_party/`、`Onenet/` ——
> 这些是早期尝试阿里云 OSS SDK 和 OneNET 平台留下的残留，**工程里已不参与编译**，
> 本仓库没有把它们拷进来。

---

## 六、编译与烧录

```
Keil MDK 5 + ARMCC V5.06 + STM32F1xx_DFP
打开 Project.uvprojx → F7 → F8（ST-Link，SWD，Port 选 SW）
```

**编码**：本目录源文件是 **UTF-8**，`printf` 只能写英文，中文只能放注释。

### 关于重新编译（重要）

这一版当年是烧进板子跑通过的。但如果用现在这份工程在 **MDK-Lite** 下做**全量重编译**，
链接阶段会出现若干 `.bss` / `.data` 段无处安放（ESP8266 那套 AT 缓冲 + OSS 结构体
比较吃 RAM，C8T6 只有 20KB）。

处理办法（任选其一）：

1. **不动它**——直接使用当年烧进去的固件，或找作者要备份；
2. **裁 RAM**：把 `esp8266.c` 里的 `RX_BUF_MAX_LEN` 调小（默认 1024，可降到 512），
   并确认 OSS 相关结构体没有被链接；
3. 换成 RAM 更大的芯片（CBT6 是 20KB，RBT6 是 64KB）重新配置工程。

---

## 七、已知问题

| 问题 | 说明 |
|---|---|
| 上传慢 / 常超时 | 320KB × 256 字节块，握手极多；WiFi 信号弱时必挂 |
| 采样率 16129 Hz | TIM3 分频取整导致，与标称 16000 差 0.8%，v3 已修正 |
| 断网后不自愈 | 只做有限次重连，长时间断网要重启 |
| PB5 进穿透模式出不来 | 只能断电，v3 已删除该功能 |
| 42 条命令 switch 占空间 | 由 v2 改成查表 |

---

## 八、和 v2 的差异

| | v1 | v2 |
|---|---|---|
| 网络 | ESP8266 WiFi | EG800Z 4G |
| AT 驱动文件 | `esp8266.c` | `net_eg800z.c` |
| 上传 | 透传 + `CIPSEND` 分块 | `QFUPL` + `QHTTPPUTFILE` |
| 块大小 | 256 字节 | 不适用（一次成型） |
| 录音 | 10 秒 | 8 秒 |
| 心跳 / NTP | 60s / 6h | 120s / 24h |
| 语音命令 | switch 42 个 case | 查表 |
| 其余业务代码 | —— **完全一致** | —— |

`diff -rq` 只有 `campus_config.h`、`campus_mqtt.c` 两个文件有改动，
新增 `net_eg800z.c/.h`，其余 26 个文件一模一样。这就是"接口形状不变"的价值。

---

## 九、相关文档

- [`../docs/版本对比.md`](../docs/版本对比.md)
- [`../docs/硬件与接线.md`](../docs/硬件与接线.md)
- [`../docs/构建与烧录.md`](../docs/构建与烧录.md)
