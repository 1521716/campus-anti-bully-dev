#include "Hardware/net_eg800z.h"
#include "Hardware/campus_mqtt.h"
#include "Time.h"
#include "System/Delay.h"

#include <string.h>
#include <stdio.h>
#include <stdlib.h>

/* 过程性日志开关。
 * MDK-Lite 只允许 32KB 代码，所以每步成功提示做成编译期开关：
 *   0 = 只保留错误日志（默认，省约 600 字节 Flash）
 *   1 = 每步都打印，排障时改这里重新编译即可
 * 注意：置 1 后映像体积会回到 33.5KB 左右，在 MDK-Lite 下链接会超限。
 */
#ifndef NET_VERBOSE
#define NET_VERBOSE 0
#endif
#if NET_VERBOSE
#define NET_VLOG(...)   printf(__VA_ARGS__)
#else
#define NET_VLOG(...)   ((void)0)
#endif
/*
 * ============================================================================
 *  EG800Z-CN AT 驱动实现
 * ----------------------------------------------------------------------------
 *  和原 esp8266.c 的关系：
 *    - 全局变量（strEsp8266_Fram_Record、g_MqttConnected 等）原来定义在
 *      esp8266.c 里，那个文件移出工程后由本文件接管定义，符号名保持不变，
 *      这样 campus_mqtt.c 里大量的 strEsp8266_Fram_Record.xxx 引用不用改。
 *    - 接收机制、命令收发、等待响应的思路和原版一致（轮询线性缓冲），
 *      因为这套机制在实测中证明是可靠的，换的只是 AT 指令集。
 *    - 新增了"分步联网 + 每步判据"的逻辑，把 EMQX 建链拆成
 *      QMTOPEN / QMTCONN / QMTSUB 三步，每步单独判断，出错能定位。
 * ============================================================================
 */

/* ---------------------------------------------------------------------------
 *  全局变量（原 esp8266.c 的定义搬过来，名字不变）
 * ------------------------------------------------------------------------ */
volatile uint8_t ucTcpClosedFlag = 0;
volatile uint8_t g_ESP8266RawBusy = 0;
/* 1 = 模块的每个字节都转发到 USART1（调试用）；0 = 静默。
 * 只影响"转发给人看"，Data_RX_BUF 照旧填，SEND OK 判断完全不受影响。
 * 上传 320KB 要 QISEND 三百多次，每次都回 ">" 和 "SEND OK"，
 * 全打印出来就是上千行噪音，还会白占串口时间。 */
volatile uint8_t g_NetEchoOn = 1U;
volatile uint8_t g_MqttConnected = 0;
volatile uint8_t g_MqttSubRecvPending = 0;
volatile uint8_t g_MqttTimRecvPending = 0;
char g_MqttSubRecvBuf[RX_BUF_MAX_LEN] = { 0 };
char g_MqttTimeRecvBuf[RX_BUF_MAX_LEN] = { 0 };

/* 接收帧记录：中断往里塞字节，主循环轮询 FramLength 找关键字 */
struct STRUCT_USARTx_Fram strEsp8266_Fram_Record = { 0 };

/* ---------------------------------------------------------------------------
 *  内部函数声明
 * ------------------------------------------------------------------------ */
static void    Net_GpioConfig(void);
static void    Net_UsartConfig(void);
static void    Net_NvicConfig(void);
static void    Net_SendRawBytes(const uint8_t *pBuf, u32 ulLength);
static uint8_t Net_WaitQuiet(u32 quietMs, u32 totalMs);
static void    Net_ClearRx(void);
static bool    Net_CmdOk(char *cmd, u32 waittime);
static bool    Net_CmdLine(char *cmd, char *reply1, char *reply2, u32 waittime);
static bool    Net_BufOk(void);
static bool    Net_BufHas(const char *s);
static bool    Net_AtProbe(void);
static bool    Net_WaitRegister(void);
static bool    Net_ActivatePdp(void);
static bool    Net_MqttOpen(void);
static bool    Net_MqttConn(void);
static bool    Net_MqttSub(void);

/* ---------------------------------------------------------------------------
 *  USART2 中断：把字节追加进线性缓冲
 * ----------------------------------------------------------------------------
 *  这一段是从原 it.c 的中断里搬过来的，保留了三个原来就有用的行为：
 *    1. 回显到 USART1：电脑上能直接看到模块吐回来的 AT 日志，调试必须
 *    2. 缓冲满时丢掉前半段：保证长时间运行不会因为一次超长 URC 卡死
 *    3. IDLE 时置 FramFinishFlag 并补 '\0'：主循环靠这个判断"一帧收完了"
 *
 *  删掉的是 4G 用不到的部分：
 *    - +IPD 解析（ESP-AT 才有，Quectel 没有这个概念）
 *    - +MQTTCONNECTED / +MQTTDISCONNECTED（换成 +QMTSTAT / CLOSED）
 * ------------------------------------------------------------------------ */
void Net_RxIRQHandler(void)
{
    volatile uint32_t dummy;
    uint8_t ch;

    if (USART_GetITStatus(macESP8266_USARTx, USART_IT_RXNE) != RESET)
    {
        ch = (uint8_t)(USART_ReceiveData(macESP8266_USARTx) & 0xFFU);

        /* 回显到调试串口，方便看 AT 交互；上传期间可临时静音 */
        if (g_NetEchoOn != 0U)
        {
            USART_SendData(USART1, ch);
        }

        /* 缓冲满时把后半段搬到前半段，丢掉最旧的一半。
         * 这是原版就有的保护，比"满了就丢新字节"更实用：
         * 至少最新收到的内容总能进来。 */
        if (NET_RX_LEN >= (RX_BUF_MAX_LEN - 1U))
        {
            memmove(NET_RX_BUF,
                    NET_RX_BUF + (RX_BUF_MAX_LEN / 2),
                    RX_BUF_MAX_LEN / 2);
            NET_RX_LEN = RX_BUF_MAX_LEN / 2;
        }

        NET_RX_BUF[NET_RX_LEN++] = (char)ch;
    }

    if (USART_GetITStatus(macESP8266_USARTx, USART_IT_IDLE) != RESET)
    {
        dummy = macESP8266_USARTx->SR;     /* 先读 SR */
        dummy = macESP8266_USARTx->DR;     /* 再读 DR，清 IDLE 的标准做法 */
        (void)dummy;

        NET_RX_DONE = 1U;

        if (NET_RX_LEN < RX_BUF_MAX_LEN)
        {
            NET_RX_BUF[NET_RX_LEN] = '\0';
        }

        /* 订阅消息先攒起来，主循环里再解析。
         * 中断里绝不能做 JSON 解析或写卡，否则会漏字节。 */
        if ((g_ESP8266RawBusy == 0U) &&
            (strstr(NET_RX_BUF, "+QMTRECV") != 0))
        {
            uint16_t oldLen  = 0;
            uint16_t copyLen = NET_RX_LEN;

            if (g_MqttSubRecvPending != 0U)
            {
                oldLen = (uint16_t)strlen(g_MqttSubRecvBuf);
            }
            if ((oldLen + copyLen) >= RX_BUF_MAX_LEN)
            {
                oldLen = 0;
            }

            memcpy(g_MqttSubRecvBuf + oldLen,
                   NET_RX_BUF,
                   copyLen);
            g_MqttSubRecvBuf[oldLen + copyLen] = '\0';
            g_MqttSubRecvPending = 1U;
            NET_RX_LEN = 0;
        }

        /* 模块主动上报连接断开：+QMTSTAT: 0,<errcode> */
        if (strstr(NET_RX_BUF, "+QMTSTAT:") != 0)
        {
            g_MqttConnected = 0U;
        }

        /* socket 被关掉（透传上传结束时模块会打 CLOSED）。
         * 注意这里只在匹配时置 1，不清零 —— 原版每次都赋值，
         * 会把前面已经置上的标志冲掉，导致上传流程误判。 */
        if (strstr(NET_RX_BUF, "CLOSED") != 0)
        {
            ucTcpClosedFlag = 1U;
        }
    }
}

/* ---------------------------------------------------------------------------
 *  GPIO / USART / NVIC 配置
 * ----------------------------------------------------------------------------
 *  和 ESP8266 版本的关键差别：不配 RST 引脚。
 *  ESP8266 有 PA8 接 RST，靠拉低复位模块；EG800Z 是 LGA 封装贴在底板上，
 *  板上没有把 RST 引到 STM32，所以这里只做串口。
 *  模块复位靠"断电重上电"，这也是为什么上电后要等 15 秒。
 * ------------------------------------------------------------------------ */
static void Net_GpioConfig(void)
{
    GPIO_InitTypeDef GPIO_InitStructure;

    macESP8266_USART_GPIO_APBxClock_FUN(macESP8266_USART_GPIO_CLK, ENABLE);

    /* TX：复用推挽输出 */
    GPIO_InitStructure.GPIO_Pin   = macESP8266_USART_TX_PIN;
    GPIO_InitStructure.GPIO_Mode  = GPIO_Mode_AF_PP;
    GPIO_InitStructure.GPIO_Speed = GPIO_Speed_50MHz;
    GPIO_Init(macESP8266_USART_TX_PORT, &GPIO_InitStructure);

    /* RX：浮空输入 */
    GPIO_InitStructure.GPIO_Pin  = macESP8266_USART_RX_PIN;
    GPIO_InitStructure.GPIO_Mode = GPIO_Mode_IN_FLOATING;
    GPIO_Init(macESP8266_USART_RX_PORT, &GPIO_InitStructure);
}

static void Net_UsartConfig(void)
{
    USART_InitTypeDef USART_InitStructure;

    macESP8266_USART_APBxClock_FUN(macESP8266_USART_CLK, ENABLE);

    USART_InitStructure.USART_BaudRate            = macESP8266_USART_BAUD_RATE;
    USART_InitStructure.USART_WordLength          = USART_WordLength_8b;
    USART_InitStructure.USART_StopBits            = USART_StopBits_1;
    USART_InitStructure.USART_Parity              = USART_Parity_No;
    USART_InitStructure.USART_HardwareFlowControl = USART_HardwareFlowControl_None;
    USART_InitStructure.USART_Mode                = USART_Mode_Rx | USART_Mode_Tx;
    USART_Init(macESP8266_USARTx, &USART_InitStructure);

    USART_ITConfig(macESP8266_USARTx, USART_IT_RXNE, ENABLE);
    USART_ITConfig(macESP8266_USARTx, USART_IT_IDLE, ENABLE);

    Net_NvicConfig();

    USART_Cmd(macESP8266_USARTx, ENABLE);
}

static void Net_NvicConfig(void)
{
    NVIC_InitTypeDef NVIC_InitStructure;

    NVIC_PriorityGroupConfig(macNVIC_PriorityGroup_x);

    NVIC_InitStructure.NVIC_IRQChannel                   = macESP8266_USART_IRQ;
    NVIC_InitStructure.NVIC_IRQChannelPreemptionPriority = 0;
    NVIC_InitStructure.NVIC_IRQChannelSubPriority        = 0;
    NVIC_InitStructure.NVIC_IRQChannelCmd                = ENABLE;
    NVIC_Init(&NVIC_InitStructure);
}

/* ---------------------------------------------------------------------------
 *  对外：初始化
 * ------------------------------------------------------------------------ */
void Net_Init(void)
{
    Net_GpioConfig();
    Net_UsartConfig();

    Net_ClearRx();

    NET_VLOG("[NET ] EG800Z UART ready (USART2 PA2/PA3 115200, APN=%s)\r\n", NET_APN);
}

/* ---------------------------------------------------------------------------
 *  底层收发
 * ------------------------------------------------------------------------ */
static void Net_ClearRx(void)
{
    NET_RX_LEN     = 0;
    NET_RX_DONE = 0;
    NET_RX_BUF[0]        = '\0';
}

static void Net_SendRawBytes(const uint8_t *pBuf, u32 ulLength)
{
    u32 i;

    for (i = 0; i < ulLength; i++)
    {
        USART_SendData(macESP8266_USARTx, pBuf[i]);
        while (USART_GetFlagStatus(macESP8266_USARTx, USART_FLAG_TXE) == RESET)
        {
        }
    }
}

void Net_SendRawBuffer(const uint8_t *pBuf, u32 ulLength)
{
    if ((pBuf == 0) || (ulLength == 0U))
    {
        return;
    }

    Net_SendRawBytes(pBuf, ulLength);
}

/* 给 MQTT 业务层用：等到串口静默，确保当前这一行已经收完整。
 * 用于 "+QMTPUBEX: 0,0,0" 这类"标题先到、参数后到"的短窗口判断。 */
void Net_WaitRxQuiet(void)
{
    (void)Net_WaitQuiet(20U, 300U);
}

/* 轮询接收缓冲，等任一关键字出现；返回 1 表示出现，0 表示超时 */
uint8_t Net_WaitResponse(const char *reply1, const char *reply2, u32 waittime)
{
    u32 elapsed = 0;

    while (1)
    {
        NET_RX_BUF[NET_RX_LEN] = '\0';

        if ((reply1 != 0) && (strstr(NET_RX_BUF, reply1) != 0))
        {
            return 1U;
        }
        if ((reply2 != 0) && (strstr(NET_RX_BUF, reply2) != 0))
        {
            return 1U;
        }

        if (elapsed >= waittime)
        {
            break;
        }

        Delay_ms(1);
        elapsed++;
    }

    NET_RX_BUF[NET_RX_LEN] = '\0';
    return 0U;
}

/* 等接收缓冲安静下来（连续 quietMs 毫秒没有新字节），最多等 totalMs */
static uint8_t Net_WaitQuiet(u32 quietMs, u32 totalMs)
{
    u32 elapsed = 0;
    u32 quiet   = 0;
    u16 lastLength = NET_RX_LEN;

    while (1)
    {
        u16 currentLength = NET_RX_LEN;

        NET_RX_BUF[currentLength] = '\0';

        if (currentLength != lastLength)
        {
            lastLength = currentLength;
            quiet = 0;
        }
        else if (quiet >= quietMs)
        {
            return 1U;
        }
        else
        {
            quiet++;
        }

        if (elapsed >= totalMs)
        {
            break;
        }

        Delay_ms(1);
        elapsed++;
    }

    return (quiet >= quietMs) ? 1U : 0U;
}

/* 发一条命令，等 reply1 / reply2 任一出现 */
bool Net_Cmd(char *cmd, char *reply1, char *reply2, u32 waittime)
{
    if (cmd == 0)
    {
        return false;
    }

    /* 命令之间留静默，防止响应错位（实测过的问题） */
    Delay_ms(NET_CMD_GAP_MS);

    Net_ClearRx();
    USART_printf(macESP8266_USARTx, "%s\r\n", cmd);

    if ((reply1 == 0) && (reply2 == 0))
    {
        return true;
    }

    if (!Net_WaitResponse(reply1, reply2, waittime))
    {
        return false;
    }

    NET_RX_BUF[NET_RX_LEN] = '\0';
    return true;
}

/* 发命令 + 等整行落定（本项目最常用的组合，单独包一层）
 *
 * 为什么需要它：Net_Cmd 一命中关键字就返回，而
 *     "+CEREG: 0,1" / "+QMTOPEN: 0,0" / "+QMTCONN: 0,0,0"
 * 这些回包的值比标题晚 1~2ms 才到，主循环 1ms 轮询刚好可能卡在中间。
 * 结果就是"明明成功了却判失败"，紧接着 g_MqttConnected=0 触发重连 ——
 * 这个坑在 CEREG 上踩过一次，在 +QHTTPPUTFILE 上又踩过一次。
 * 把静默等待焊在命令层，调用方就不会有人忘记加。
 *
 * 适用：标题 + 固定值 的应答。
 * 不适用：值是变量的 URC（如 +QHTTPPUTFILE: 0,200,0），那种必须
 *         "解析成功才算收到"，见 campus_mqtt.c 的 Campus_ParsePutFileUrc。
 */
static bool Net_CmdLine(char *cmd, char *reply1, char *reply2, u32 waittime)
{
    if (!Net_Cmd(cmd, reply1, reply2, waittime))
    {
        return false;
    }

    (void)Net_WaitQuiet(20U, 300U);
    return true;
}

/* 缓冲区里是否出现 "OK" 且没有 "ERROR" */
static bool Net_BufOk(void)
{
    NET_RX_BUF[NET_RX_LEN] = '\0';

    if (strstr(NET_RX_BUF, "ERROR") != 0)
    {
        return false;
    }
    return (strstr(NET_RX_BUF, "OK") != 0) ? true : false;
}

static bool Net_BufHas(const char *s)
{
    if (s == 0)
    {
        return false;
    }

    NET_RX_BUF[NET_RX_LEN] = '\0';
    return (strstr(NET_RX_BUF, s) != 0) ? true : false;
}

/* 发命令并判断"真的 OK"（不只是收到 OK/ERROR 任一个） */
static bool Net_CmdOk(char *cmd, u32 waittime)
{
    if (!Net_Cmd(cmd, "OK", "ERROR", waittime))
    {
        return false;
    }
    return Net_BufOk();
}

/* ---------------------------------------------------------------------------
 *  AT 探测
 * ----------------------------------------------------------------------------
 *  模块上电后要 15~20 秒才响应 AT，而且中途可能还在重启循环里（RDY 反复出现）。
 *  所以这里给足重试：每次 1 秒超时，最多 30 次，共约 30 秒。
 *  这比原版 ESP8266 的 20 次更宽，因为 4G 模块启动本来就慢。
 * ------------------------------------------------------------------------ */
static bool Net_AtProbe(void)
{
    uint8_t retry;

    /* 不再先干等 15 秒：模块可能早就开好了（手动按过 PWK），
     * 干等只是白白拖慢启动。直接开始探测，冷启动靠 30 次重试兜住。 */
    for (retry = 0; retry < 30U; retry++)
    {
        if (Net_Cmd("AT", "OK", 0, 1000))
        {
            /* 关回显：后面日志干净，也少一层解析歧义 */
            (void)Net_CmdOk("ATE0", 1000);
            NET_VLOG("[NET ] module answered AT\r\n");
            return true;
        }
        Delay_ms(1000);
    }

    printf("[NET ] no AT: check power / TX-RX / GND\r\n");
    return false;
}

/* ---------------------------------------------------------------------------
 *  等网络注册
 * ----------------------------------------------------------------------------
 *  CEREG 第二位：1 = 本地网已注册，5 = 漫游已注册，2 = 搜索中，3 = 被拒。
 *  原版 ESP8266 是连 WiFi，这一步对应"JoinAP"。
 * ------------------------------------------------------------------------ */
static bool Net_WaitRegister(void)
{
    u32 elapsed = 0;

    while (elapsed < NET_REGISTER_TIMEOUT_MS)
    {
        /* 用 CmdLine：Net_Cmd 只要看到 "CEREG:" 就返回，而 ",1" 可能还在路上。
         * 只认标题就判断的话，6 次轮询会全是"已注册"却判成超时 —— 实测踩过。 */
        if (Net_CmdLine("AT+CEREG?", "CEREG:", "ERROR", 3000))
        {
            if (Net_BufHas("+CEREG: 0,1") || Net_BufHas("+CEREG: 0,5"))
            {
                NET_VLOG("[NET ] network registered\r\n");

                /* 顺手看一下信号，方便现场调天线 */
                if (Net_Cmd("AT+CSQ", "+CSQ:", 0, 3000))
                {
                    char *p = strstr(NET_RX_BUF, "+CSQ:");
                    if (p != 0)
                    {
                        printf("[NET ] signal %s\r\n", p);
                    }
                }

                (void)Net_CmdOk("AT+CGATT=1", 5000);
                return true;
            }
        }

        Delay_ms(2000);
        elapsed += 5000U;   /* 约 2 秒查询 + 2 秒等待 + 命令间隔 */
    }

    printf("[NET ] register timeout (check SIM / antenna)\r\n");
    return false;
}

/* ---------------------------------------------------------------------------
 *  激活 PDP 拿 IP
 * ----------------------------------------------------------------------------
 *  对应原版"连上 WiFi 就有网"这一步，4G 必须显式激活。
 *  失败常见原因：APN 不对、卡没流量、定向卡白名单。
 * ------------------------------------------------------------------------ */
static bool Net_ActivatePdp(void)
{
    uint8_t tryCnt;

    (void)Net_CmdOk("AT+CGATT=1", 5000);

    if (!Net_CmdOk("AT+QICSGP=1,1,\"" NET_APN "\"", 3000))
    {
        printf("[NET ] QICSGP failed (APN=%s)\r\n", NET_APN);
        return false;
    }

    for (tryCnt = 0; tryCnt < 2U; tryCnt++)
    {
        if (Net_CmdOk("AT+QIACT=1", NET_PDP_TIMEOUT_MS))
        {
            /* 只有拿到 IP 才算真的激活。"+CGPADDR: 1,"10.x.x.x"" 同样是
             * 标题先到、地址后到，用 CmdLine 等整行落定再找 "." */
            (void)Net_CmdLine("AT+CGPADDR=1", ":", "ERROR", 5000);
            if (Net_BufHas("+CGPADDR:") && Net_BufHas("."))
            {
                char *p = strstr(NET_RX_BUF, "+CGPADDR:");
                printf("[NET ] PDP active %s\r\n", (p != 0) ? p : "");
                return true;
            }
        }

        printf("[NET ] PDP retry %u\r\n", (unsigned)(tryCnt + 1U));
        (void)Net_Cmd("AT+QIDEACT=1", "OK", "ERROR", 10000);
        Delay_ms(2000);
    }

    printf("[NET ] PDP fail (APN/whitelist)\r\n");
    return false;
}

/* ---------------------------------------------------------------------------
 *  MQTT 三步：OPEN -> CONN -> SUB
 * ----------------------------------------------------------------------------
 *  这是和 ESP8266 差别最大的地方：
 *    ESP-AT:  MQTTUSERCFG（配账号）-> MQTTCONN（连+认证一起）
 *    Quectel: QMTOPEN（先建 TCP）-> QMTCONN（认证）-> QMTSUB
 *  拆成三步的好处是失败能定位：OPEN 失败是网络/端口，CONN 失败是账号，
 *  SUB 失败是权限。
 * ------------------------------------------------------------------------ */
static bool Net_MqttOpen(void)
{
    uint8_t tryCnt;
    char   *p;

    /* 先关一次连接 0：模块可能还留着上一次的 TCP（手动 AT 测试没关、
     * 或上次固件异常复位）。此时对同一路再 QMTOPEN 会直接返回 0,2。
     * 本来就没连接时这条命令回 ERROR，忽略即可。 */
    (void)Net_Cmd("AT+QMTCLOSE=0", "OK", "ERROR", 5000);

    /* 保活时间放到 120 秒：上传 320KB 时主循环被占住一分多钟，期间发不出
     * 心跳，默认 60 秒（broker 1.5 倍即 90 秒）就可能被判掉线。
     * 个别固件不支持这条，回 ERROR 也无妨，忽略结果。 */
    (void)Net_Cmd("AT+QMTCFG=\"keepalive\",0,180", "OK", "ERROR", 3000);

    for (tryCnt = 0; tryCnt < 2U; tryCnt++)
    {
        /* 用 CmdLine：只等 "+QMTOPEN:" 说明标题到了，",0" 可能还在路上。
         * 必须看到 +QMTOPEN: 0,0，第二个 0 才是成功 */
        if (Net_CmdLine(CAMPUS_MQTT_OPEN_CMD, "+QMTOPEN:", "ERROR", NET_MQTT_TIMEOUT_MS))
        {
            if (Net_BufHas("+QMTOPEN: 0,0"))
            {
                NET_VLOG("[NET ] MQTT broker TCP connected\r\n");
                return true;
            }

            p = strstr(NET_RX_BUF, "+QMTOPEN:");
            printf("[NET ] QMTOPEN failed %s\r\n", (p != 0) ? p : "(no result code)");
        }
        else
        {
            printf("[NET ] QMTOPEN timeout\r\n");
        }

        /* 0,2 多半是残留连接没清掉，关一次再重试 */
        if (tryCnt == 0U)
        {
            (void)Net_Cmd("AT+QMTCLOSE=0", "OK", "ERROR", 5000);
            Delay_ms(1000);
        }
    }

    return false;
}

static bool Net_MqttConn(void)
{
    /* 用 CmdLine 等整行收完，否则 "0,0,0" 还没到就判断，会误判成认证失败 */
    if (!Net_CmdLine(CAMPUS_MQTT_CONN_CMD, "+QMTCONN:", "ERROR", NET_MQTT_TIMEOUT_MS))
    {
        printf("[NET ] QMTCONN no response\r\n");
        return false;
    }

    /* 必须看到 +QMTCONN: 0,0,0，三个 0 才是"连上且认证通过" */
    if (!Net_BufHas("+QMTCONN: 0,0,0"))
    {
        char *p = strstr(NET_RX_BUF, "+QMTCONN:");
        printf("[NET ] QMTCONN %s (4/5=auth)\r\n", (p != 0) ? p : "");
        return false;
    }

    g_MqttConnected = 1U;
    NET_VLOG("[NET ] MQTT logged in (auth ok)\r\n");
    return true;
}

static bool Net_MqttSub(void)
{
    /* 用 CmdLine：+QMTSUB: 0,<msgid>,<result>,<qos> 的值同样后到 */
    if (!Net_CmdLine(CAMPUS_MQTT_SUB_UPLOAD_CMD, "+QMTSUB:", "ERROR", 8000))
    {
        printf("[NET ] QMTSUB no response\r\n");
        return false;
    }

    if (Net_BufHas("ERROR"))
    {
        printf("[NET ] QMTSUB rejected\r\n");
        return false;
    }

    NET_VLOG("[NET ] subscribed alarm/upload\r\n");
    return true;
}

/* ---------------------------------------------------------------------------
 *  对外：完整联网
 * ------------------------------------------------------------------------ */
bool Net_Connect(void)
{
    NET_VLOG("\r\n[NET ] ===== EG800Z connect start =====\r\n");

    g_MqttConnected = 0U;

    if (!Net_AtProbe())
    {
        return false;
    }

    if (!Net_Cmd("AT+CPIN?", "+CPIN: READY", "ERROR", 3000))
    {
        printf("[NET ] SIM not ready\r\n");
        return false;
    }
    NET_VLOG("[NET ] SIM ready\r\n");

    if (!Net_WaitRegister())
    {
        return false;
    }

    if (!Net_ActivatePdp())
    {
        return false;
    }

    /* PDP 没起来就别往下走，否则 QMTOPEN 一定超时，白等 30 秒 */
    if (!Net_MqttOpen())
    {
        return false;
    }

    if (!Net_MqttConn())
    {
        (void)Net_Cmd("AT+QMTCLOSE=0", "OK", "ERROR", 5000);
        return false;
    }

    if (!Net_MqttSub())
    {
        /* 订阅失败不影响发布，只影响收后端下发指令 */
        printf("[NET ] subscribe failed, publish still works\r\n");
    }

    /* 通知业务层：可以开始发在线状态了 */
    Campus_MQTT_OnConnected();

    /* 校时失败不影响主流程，业务层有本地时间兜底 */
    (void)Net_SyncTime();

    NET_VLOG("[NET ] ===== connect done =====\r\n\r\n");
    return true;
}


/* 每月天数（含闰年），时区换算跨天时要用 */
static int Net_DaysInMonth(int y, int m)
{
    static const unsigned char dm[12] = {31,28,31,30,31,30,31,31,30,31,30,31};

    if ((m == 2) && (((y % 4) == 0) && (((y % 100) != 0) || ((y % 400) == 0))))
    {
        return 29;
    }
    return (int)dm[(m - 1)];
}

/* ---------------------------------------------------------------------------
 *  NTP 校时
 * ----------------------------------------------------------------------------
 *  ESP-AT 是两步：CIPSNTPCFG 配服务器 + CIPSNTPTIME? 查询
 *  Quectel 一步：AT+QNTP=1,"ntp.aliyun.com"，直接返回
 *      +QNTP: 1,"2026/11/23,21:40:00+32"
 *  注意返回格式是 "年/月/日,时:分:秒+时区"，和 ESP 的英文月份格式完全不同，
 *  所以用 Time_ParseDateTime 顺序取数，不能用原来的 sscanf（省 C 库空间）。
 * ------------------------------------------------------------------------ */
bool Net_SyncTime(void)
{
    char  timeStr[32];
    char *p;
    char *q;
    int   year = 0, month = 0, day = 0, hour = 0, minute = 0, second = 0;
    int   times[6];
    int   tzQuarter = 0;
    int   totalMin;
    const char *r;

    if (!Net_Cmd("AT+QNTP=1,\"ntp.aliyun.com\",123", "OK", "ERROR", 15000))
    {
        printf("[NET ] QNTP no response\r\n");
        return false;
    }

    if (!Net_BufOk())
    {
        printf("[NET ] QNTP rejected\r\n");
        return false;
    }

    /* 时间在 +QNTP: 后面，可能要再等一会儿才到 */
    if (!Net_WaitResponse("+QNTP:", "ERROR", 5000))
    {
        printf("[NET ] QNTP returned no time\r\n");
        return false;
    }

    /* 和 CEREG 同一个坑：看到标题时时间串还在路上，等整行收完再解析 */
    (void)Net_WaitQuiet(20U, 300U);

    p = strstr(NET_RX_BUF, "+QNTP:");
    if (p == 0)
    {
        return false;
    }

    /* 找第一个引号，里面就是 "2026/11/23,21:40:00+32" */
    q = strchr(p, '"');
    if (q == 0)
    {
        return false;
    }
    q++;

    if (!Time_ParseDateTime(q, times, 6U))
    {
        printf("[NET ] QNTP parse error: %s\r\n", q);
        return false;
    }
    year   = times[0];
    month  = times[1];
    day    = times[2];
    hour   = times[3];
    minute = times[4];
    second = times[5];

    /* 有些固件给两位年份 */
    if (year < 100)
    {
        year += 2000;
    }
    if ((year < 2024) || (month < 1) || (month > 12))
    {
        printf("[NET ] QNTP time invalid: %04d-%02d-%02d\r\n", year, month, day);
        return false;
    }

    /* QNTP 给的是 UTC，秒后面的 "+32" 是时区（单位 15 分钟，+32 即东八区）。
     * 不换算的话本地时间会差 8 小时，录像文件名就全错了。
     * 日期部分是 '/' 和 ','，时间里是 ':'，只有时区带正负号，直接找它。 */
    r = q;
    while ((*r != '\0') && (*r != '"'))
    {
        if ((*r == '+') || (*r == '-'))
        {
            int sign = (*r == '-') ? -1 : 1;

            r++;
            while ((*r >= '0') && (*r <= '9'))
            {
                tzQuarter = (tzQuarter * 10) + (int)(*r - '0');
                r++;
            }
            tzQuarter *= sign;
            break;
        }
        r++;
    }

    /* 加时区偏移，跨天/跨月都要进位 */
    totalMin = (hour * 60) + minute + (tzQuarter * 15);
    while (totalMin < 0)
    {
        totalMin += 1440;
        day--;
        if (day < 1)
        {
            month--;
            if (month < 1)
            {
                month = 12;
                year--;
            }
            day = Net_DaysInMonth(year, month);
        }
    }
    while (totalMin >= 1440)
    {
        totalMin -= 1440;
        day++;
        if (day > Net_DaysInMonth(year, month))
        {
            day = 1;
            month++;
            if (month > 12)
            {
                month = 1;
                year++;
            }
        }
    }
    hour   = totalMin / 60;
    minute = totalMin % 60;

    (void)snprintf(timeStr, sizeof(timeStr), "%04d-%02d-%02d %02d:%02d:%02d",
                   year, month, day, hour, minute, second);

    (void)strncpy(g_MqttTimeRecvBuf, timeStr, RX_BUF_MAX_LEN - 1U);
    g_MqttTimeRecvBuf[RX_BUF_MAX_LEN - 1U] = '\0';
    (void)Time_UpdateFromString(timeStr);
    g_MqttTimRecvPending = 1U;

    NET_VLOG("[NET ] time sync ok %s\r\n", timeStr);
    return true;
}

/* ---------------------------------------------------------------------------
 *  ProcessMQTTSubRecv
 *  原来定义在 esp8266.c:821（函数体只有一句转发）。esp8266.c 被移出工程后
 *  这个符号就没人提供了，链接会报 L6218E（main.o 和 esp8266.h:192 都还在引用）。
 *  补在这里，语义不变：把"有订阅消息待处理"这件事交给 MQTT 业务层。
 * ------------------------------------------------------------------------ */
void ProcessMQTTSubRecv(void)
{
    Campus_MQTT_ProcessSubRecv();
}
