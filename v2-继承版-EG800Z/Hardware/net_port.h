#ifndef __NET_PORT_H
#define __NET_PORT_H

#include "stm32f10x.h"
#include <stdbool.h>

/*
 * ============================================================================
 *  网络端口层：USART2(PA2/PA3) 引脚宏 + 接收缓冲结构 + 全局状态声明
 * ----------------------------------------------------------------------------
 *  取代原 esp8266.h。esp8266.h 是 ESP8266 时代的头文件，里面 90% 是
 *  ESP-AT 的函数声明/枚举/宏，EG800Z 一个都用不到，留着只会让人误以为
 *  项目还在用 ESP8266。这里只保留真正被引用的部分。
 *
 *  引脚宏名仍沿用 macESP8266_xxx（net_eg800z.c / stm32f10x_it.c 里引用很多），
 *  改名字收益小、改动面大，故保持原样，只在这里注明是 USART2。
 *
 *  谁在用：
 *    net_eg800z.h -> 本文件（接收缓冲别名 NET_RX_BUF / USART2 宏 / 全局状态）
 *    System/Time.c -> 本文件（g_MqttTimRecvPending / g_MqttTimeRecvBuf）
 * ============================================================================
 */

#if defined ( __CC_ARM   )
#pragma anon_unions
#endif

/* 最大接收缓存字节数：USART2 中断往里塞，主循环轮询 */
#define RX_BUF_MAX_LEN     1024

extern struct STRUCT_USARTx_Fram
{
    char Data_RX_BUF[RX_BUF_MAX_LEN];

    union {
        __IO u16 InfAll;
        struct {
            __IO u16 FramLength     :15;   /* 已收字节数 */
            __IO u16 FramFinishFlag :1;    /* IDLE 中断置 1，表示一帧收完 */
        } InfBit;
    };
} strEsp8266_Fram_Record;

/* ---------------- USART2 硬件端口（PA2 TX / PA3 RX，115200） ---------------- */
#define macESP8266_USART_BAUD_RATE            115200
#define macESP8266_USARTx                     USART2
#define macESP8266_USART_APBxClock_FUN        RCC_APB1PeriphClockCmd
#define macESP8266_USART_CLK                  RCC_APB1Periph_USART2
#define macESP8266_USART_GPIO_APBxClock_FUN   RCC_APB2PeriphClockCmd
#define macESP8266_USART_GPIO_CLK             RCC_APB2Periph_GPIOA
#define macESP8266_USART_TX_PORT              GPIOA
#define macESP8266_USART_TX_PIN               GPIO_Pin_2
#define macESP8266_USART_RX_PORT              GPIOA
#define macESP8266_USART_RX_PIN               GPIO_Pin_3
#define macESP8266_USART_IRQ                  USART2_IRQn
#define macESP8266_USART_INT_FUN              USART2_IRQHandler

/* ---------------- 全局状态（定义在 Hardware/net_eg800z.c） ---------------- */
extern volatile uint8_t ucTcpClosedFlag;
extern volatile uint8_t g_NetBusy;          /* 原 g_ESP8266RawBusy：串口/上传忙 */
extern volatile uint8_t g_MqttConnected;
extern volatile uint8_t g_MqttSubRecvPending;
extern volatile uint8_t g_MqttTimRecvPending;
extern volatile uint8_t g_NetEchoOn;
extern char g_MqttSubRecvBuf[RX_BUF_MAX_LEN];
extern char g_MqttTimeRecvBuf[RX_BUF_MAX_LEN];

#endif /* __NET_PORT_H */
