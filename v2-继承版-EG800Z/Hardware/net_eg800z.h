#ifndef __NET_EG800Z_H
#define __NET_EG800Z_H

#include "stm32f10x.h"
#include "Hardware/Common.h"
#include "Hardware/esp8266.h"          /* 复用 strEsp8266_Fram_Record / RX_BUF_MAX_LEN / USART2 引脚宏 */

/*
 * ============================================================================
 *  EG800Z-CN（移远 Cat.1 bis）AT 驱动层
 * ----------------------------------------------------------------------------
 *  这一层只管"把字节送进去、把响应取回来、按步骤把网连上"，
 *  不关心业务（什么告警、传哪个文件）。业务在 campus_mqtt.c。
 *
 *  内部分三层，看代码时先找对应层：
 *    第 1 层【硬件】Net_GpioConfig / Net_UsartConfig / Net_RxIRQHandler
 *            USART2(PA2/PA3,115200) + 中断把每个字节追加进环形线性缓冲
 *    第 2 层【事务】Net_Cmd / Net_CmdLine / Net_WaitResponse / Net_WaitQuiet
 *            "发一条命令、等一句话"的所有细节都在这里，上层不用碰串口
 *    第 3 层【流程】Net_Connect = 探测 -> 查卡 -> 搜网 -> PDP -> MQTT 三步 -> 校时
 *            每一步单独返回 bool，挂在哪一步一眼能看出来
 *
 *  对外接口刻意做成和原 esp8266.c "一样的形状"，这样业务层几乎不用改：
 *      ESP8266_Init()          -> Net_Init()
 *      ESP8266_StaTcpClient()  -> Net_Connect()
 *      ESP8266_Cmd()           -> Net_Cmd()
 *      ESP8266_WaitResponse()  -> Net_WaitResponse()
 *      ESP8266_SendRawBuffer() -> Net_SendRawBuffer()
 *      ESP8266_SyncTime()      -> Net_SyncTime()
 *
 *  文件上传不在这里：ESP 的透传（UnvarnishSend）在这颗固件上被裁掉了
 *  （AT+QIOPEN 的 access_mode=2 恒回 ERROR，QIGETERROR 是 552），
 *  改用模块内置 HTTP 客户端（AT+QFUPL 灌文件 + AT+QHTTPPUTFILE 上传），
 *  实现放在 campus_mqtt.c 的 Campus_HttpPutOnce。
 * ============================================================================
 */

/* ---------------------------------------------------------------------------
 * 接收缓冲的短别名
 * ----------------------------------------------------------------------------
 *  strEsp8266_Fram_Record（定义在 esp8266.h）是原 ESP8266 版本留下的结构体，
 *  名字里带 ESP8266，但这里装的是 EG800Z 的数据。它被两个模块引用 60 多次，
 *  全写出来会把业务代码行拉得很长，还容易看漏"到底在读写哪个字段"。
 *
 *    NET_RX_BUF   收到的原始字节，'\0' 结尾（只在 IDLE 中断里补）
 *    NET_RX_LEN   已经收了多少字节，中断里自增
 *    NET_RX_DONE  至少收完一帧（IDLE 触发过）
 *
 *  注意：这三个都是"实时"值，随时会被中断改写。
 *  读到关键字后不要马上取参数，先 Net_WaitRxQuiet() 等整行落定 ——
 *  这是本项目踩过两次的坑（+CEREG: 0,1 和 +QHTTPPUTFILE: 0,200,0
 *  都是"标题先到、值后到"，只认标题就解析会把结果读成 0 / 判超时）。
 * ------------------------------------------------------------------------ */
#define NET_RX_BUF      (strEsp8266_Fram_Record.Data_RX_BUF)
#define NET_RX_LEN      (strEsp8266_Fram_Record.InfBit.FramLength)
#define NET_RX_DONE     (strEsp8266_Fram_Record.InfBit.FramFinishFlag)

/* ---------------------------------------------------------------------------
 * APN（换卡只需要改这一行）
 *   联通 3gnet   电信 ctnet   移动 cmnet
 * 项目最终用电信物联网卡，届时改成 ctnet 即可，其他代码不用动。
 * ------------------------------------------------------------------------ */
#define NET_APN                         "3gnet"

/* 上电到模块能响应 AT 的等待时间。
 * 实测这颗模块冷启动时要 20 秒以上才稳，给 15 秒 + AT 重试兜住。 */
#define NET_BOOT_WAIT_MS                15000U

/* 等网络注册（CEREG）的最长时间 */
#define NET_REGISTER_TIMEOUT_MS         30000U

/* 激活 PDP（QIACT）的最长时间。实测 30 秒内一定能完成，给 35 秒留余量。 */
#define NET_PDP_TIMEOUT_MS              35000U

/* MQTT 建链（QMTOPEN / QMTCONN）的超时 */
#define NET_MQTT_TIMEOUT_MS             30000U

/* 两条命令之间的静默间隔。
 * 实测这个模块"两条命令挤在一起"会返回错位的响应，必须留间隔。
 * 但不能太大：录音时 DMA 每 25ms 写满半块，主循环必须及时取走。 */
#define NET_CMD_GAP_MS                  20U

/* ---------------------------------------------------------------------------
 * 对外接口
 * ------------------------------------------------------------------------ */

/* 配置 USART2（PA2/PA3, 115200）+ NVIC，不发任何 AT。
 * 微秒级完成，不会拖慢开机。 */
void    Net_Init(void);

/* 完整联网流程：AT 探测 -> 查卡 -> 搜网 -> 附着 -> 激活 PDP -> 拿 IP
 *              -> MQTT 建链 -> 订阅 -> 校时。
 * 注意：这是阻塞的，内部最长可能花 60 秒（正常情况下 15~25 秒）。
 * 调用点应该只在开机阶段和"断线重连"时。 */
bool    Net_Connect(void);

/* 发一条 AT 命令并等待 reply1 / reply2 任一出现（或逻辑）。
 * 返回 1 表示收到了其中一个关键字，0 表示超时。
 * 注意：返回 1 不代表业务成功，调用方还要自己看缓冲区里是 OK 还是 ERROR，
 *      这和原来的 ESP8266_Cmd 行为一致。 */
bool    Net_Cmd(char *cmd, char *reply1, char *reply2, u32 waittime);

/* 在当前接收缓冲里轮询等待关键字出现 */
uint8_t Net_WaitResponse(const char *reply1, const char *reply2, u32 waittime);

/* 等串口静默 20ms（最多 300ms），确保刚刚命中的那一行参数已经收全。
 * 用在 "+QMTPUBEX: 0,0,0" / "+CGPADDR" 这类"标题先到、值后到"的判断前。 */
void    Net_WaitRxQuiet(void);

/* 把一段原始字节直接倒进 USART2（用于 MQTT payload、HTTP 透传） */
void    Net_SendRawBuffer(const uint8_t *pBuf, u32 ulLength);

/* 用 QNTP 校时，成功后写入 Time 模块 */
bool    Net_SyncTime(void);

/* USART2 中断入口，由 stm32f10x_it.c 转发过来。
 * 只做一件事：把收到的字节追加进 strEsp8266_Fram_Record.Data_RX_BUF。 */
void    Net_RxIRQHandler(void);

/* 模块回话是否转发到 USART1（只影响调试口显示，不影响协议判断）。
 * 上传期间关掉，否则三百多次 QISEND 会刷出上千行 "> SEND OK"。 */
extern volatile uint8_t g_NetEchoOn;
#define NET_ECHO_ON()   (g_NetEchoOn = 1U)
#define NET_ECHO_OFF()  (g_NetEchoOn = 0U)

#endif /* __NET_EG800Z_H */
