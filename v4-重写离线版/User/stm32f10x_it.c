/**
  ******************************************************************************
  * @file    Project/STM32F10x_StdPeriph_Template/stm32f10x_it.c
  * @author  MCD Application Team
  * @version V3.5.0
  * @date    08-April-2011
  * @brief   Main Interrupt Service Routines.
  *          This file provides template for all exceptions handler and
  *          peripherals interrupt service routine.
  ******************************************************************************
  *
  * 【离线版改动说明】
  *   原版这个文件里有四大块中断：
  *     1. USART1 中断：把电脑串口助手敲的字【转发给 ESP8266】（透传调试用）
  *     2. USART2 中断：接收 ESP8266 的数据，解析 +IPD 和 +MQTTSUBRECV，
  *        并把 MQTT 连接状态、TCP 断开状态记录到全局变量
  *     3. USART3 中断：接收 ASRPRO 语音模块的命令  ← 保留
  *     4. DMA1 通道1 中断：音频半满/全满            ← 保留
  *
  *   离线版只保留 3 和 4：
  *     - USART1 做"原样回显"，并顺手把字节攒成一行交给主循环解析
  *       （用来手动校准时间，见 User/console_cmd.h）
  *     - USART2 整个处理逻辑删除，只留一个空壳，防止中断误触发时跑飞
  *
  *   这样做的直接好处：g_PassthroughMode 这个"进去了就出不来"的标志
  *   彻底消失了，设备不会再因为误按 PB5 而假死。
  ******************************************************************************
  */

/* Includes ------------------------------------------------------------------*/
#include "stm32f10x_it.h"
#include "Hardware/Serial.h"          /* Serial_VoiceRxIRQHandler（语音串口）*/
#include "Hardware/usart.h"           /* DEBUG_USART_IRQHandler → USART1_IRQHandler */
#include "User/console_cmd.h"         /* 串口命令行信箱（g_ConsoleLine 等）         */
#include "Library/stm32f10x_dma.h"    /* DMA_GetITStatus 等 */

/*
 * 这两个变量定义在 main.c 里，是 DMA 中断与主循环之间的"信箱"：
 * 中断只负责把信封（标志）放进信箱，主循环负责取信并处理。
 * 加 volatile 是因为它们的值会在中断里被改变，
 * 编译器不能把对它们的读取优化掉。
 */
extern volatile uint8_t g_AudioHalfReady;
extern volatile uint8_t g_AudioFullReady;

/*
 * 串口命令行的"信箱"（声明在 User/console_cmd.h）。
 *
 * 生产者 = 下面的 USART1 中断：把字节一个个存进 g_ConsoleLine，
 *          收到回车时补 '\0' 并把 g_ConsoleReady 置 1。
 * 消费者 = main.c 的 Console_Poll()：读走这一行、清标志、再解析。
 *
 * 为什么定义在这里而不是 main.c：
 *   它的生命周期完全由中断掌握，放在中断文件旁边最不容易搞错。
 */
volatile char    g_ConsoleLine[CONSOLE_LINE_MAX];
volatile uint8_t g_ConsoleLen   = 0;
volatile uint8_t g_ConsoleReady = 0;

/** @addtogroup STM32F10x_StdPeriph_Template
  * @{
  */

/* Private typedef -----------------------------------------------------------*/
/* Private define ------------------------------------------------------------*/
/* Private macro -------------------------------------------------------------*/
/* Private variables ---------------------------------------------------------*/
/* Private function prototypes -----------------------------------------------*/
/* Private functions ---------------------------------------------------------*/

/******************************************************************************/
/*            Cortex-M3 Processor Exceptions Handlers                         */
/******************************************************************************/

/**
  * @brief  This function handles NMI exception.
  * @param  None
  * @retval None
  */
void NMI_Handler(void)
{
}

/**
  * @brief  This function handles Hard Fault exception.
  * @param  None
  * @retval None
  */
void HardFault_Handler(void)
{
  /* Go to infinite loop when Hard Fault exception occurs */
  while (1)
  {
  }
}

/**
  * @brief  This function handles Memory Manage exception.
  * @param  None
  * @retval None
  */
void MemManage_Handler(void)
{
  /* Go to infinite loop when Memory Manage exception occurs */
  while (1)
  {
  }
}

/**
  * @brief  This function handles Bus Fault exception.
  * @param  None
  * @retval None
  */
void BusFault_Handler(void)
{
  /* Go to infinite loop when Bus Fault exception occurs */
  while (1)
  {
  }
}

/**
  * @brief  This function handles Usage Fault exception.
  * @param  None
  * @retval None
  */
void UsageFault_Handler(void)
{
  /* Go to infinite loop when Usage Fault exception occurs */
  while (1)
  {
  }
}

/**
  * @brief  This function handles SVCall exception.
  * @param  None
  * @retval None
  */
void SVC_Handler(void)
{
}

/**
  * @brief  This function handles Debug Monitor exception.
  * @param  None
  * @retval None
  */
void DebugMon_Handler(void)
{
}

/**
  * @brief  This function handles PendSVC exception.
  * @param  None
  * @retval None
  */
void PendSV_Handler(void)
{
}

/**
  * @brief  This function handles SysTick Handler.
  * @param  None
  * @retval None
  *
  * 注意：这个 SysTick 是空的，工程里的 1ms 节拍并不是它提供的。
  * 真正的毫秒计数来自 TIM4（见 System/bsp_timer.c 的 GENERAL_TIM_IRQHandler），
  * 那边的中断里会执行 g_AppMillis++。
  */
void SysTick_Handler(void)
{
}

/******************************************************************************/
/*                    本工程实际使用的外设中断                                */
/******************************************************************************/

/**
  * @brief  DMA1 通道 1 中断：ADC 采样缓冲区"半满"或"全满"时触发
  * @param  无
  * @retval 无
  *
  * 【一分钟理解这个中断】
  *   DMA 把 ADC 采到的 800 个点循环往 g_AudioAdcBuf 里填：
  *
  *     填到第 400 个 ──> 触发 HT1（Half Transfer，半满）──> g_AudioHalfReady = 1
  *     填到第 800 个 ──> 触发 TC1（Transfer Complete，全满）──> g_AudioFullReady = 1
  *     然后自动回到第 0 个继续填（Circular 模式），如此往复。
  *
  *   主循环看到 g_AudioHalfReady 为 1，就把前半块（0~399）写进文件；
  *   看到 g_AudioFullReady 为 1，就把后半块（400~799）写进文件。
  *
  * 【为什么不在中断里直接写文件？】
  *   f_write 可能要几毫秒到几十毫秒（要等 SD 卡响应、要操作文件系统），
  *   在中断里做这么久会导致其他中断全部被拖住，串口会丢数据。
  *   所以中断只做一件事：置标志。真正的脏活留给主循环。
  *
  * 【为什么要两个标志，不能只用一个"全满"？】
  *   DMA 填满 800 个后会立刻回头覆盖第 0 个。如果 CPU 此时才开始搬前半块，
  *   很可能搬到一半就被新数据覆盖了，录音会出现"撕裂"的杂音。
  *   有了半满中断，CPU 就能在 DMA 写后半块的那 25ms 里从容搬走前半块。
  */
void DMA1_Channel1_IRQHandler(void)
{
	if (DMA_GetITStatus(DMA1_IT_HT1) != RESET)
	{
		DMA_ClearITPendingBit(DMA1_IT_HT1);   /* 先清中断标志，否则会反复进入 */
		g_AudioHalfReady = 1;                 /* 通知主循环：前半块可以搬了 */
	}
	if (DMA_GetITStatus(DMA1_IT_TC1) != RESET)
	{
		DMA_ClearITPendingBit(DMA1_IT_TC1);
		g_AudioFullReady = 1;                 /* 通知主循环：后半块可以搬了 */
	}
}

/**
  * @brief  USART1 中断（调试串口，接电脑）
  * @param  无
  * @retval 无
  *
  * 【离线版改动】原版这里有一个分支：
  *     if (g_PassthroughMode) { 转发给 ESP8266 }
  *     else                   { 原样回显 }
  *   现在 ESP8266 不在了，"转发"这条路也就没意义，只保留回显。
  *
  * 回显的意思是：你在串口助手里敲一个字符，它会被原样发回给你，
  * 所以屏幕上能看到自己输入的内容。如果没有这句，你会以为键盘没反应。
  *
  * 注意：DEBUG_USART_IRQHandler 是一个宏，展开后就是 USART1_IRQHandler
  *       （定义见 Hardware/usart.h 第 58 行），这是厂家例程留下的命名习惯。
  */
void DEBUG_USART_IRQHandler(void)
{
	uint8_t ucTemp;

	if (USART_GetITStatus(USART1, USART_IT_RXNE) != RESET)
	{
		ucTemp = USART_ReceiveData(USART1);   /* 读数据寄存器会顺带清掉 RXNE 标志 */

		/*----------------------------------------------------------------------
		 * 离线版新增：把接收到的字节攒成"一行"，存进信箱
		 *
		 * 为什么中断里不做解析？
		 *   解析要算日期、比字符串、还要 printf 回复，动辄几百微秒到几毫秒。
		 *   在中断里做这么久，会把 25ms 一次的 DMA 音频中断拖住，
		 *   录音就可能出现断续。所以中断只做"搬字节"这种微秒级的活。
		 *--------------------------------------------------------------------*/
		if ((ucTemp == (uint8_t)'\r') || (ucTemp == (uint8_t)'\n'))
		{
			/* 收到回车/换行：一行结束。空行不算，免得连按回车触发空命令 */
			if (g_ConsoleLen > 0U)
			{
				g_ConsoleLine[g_ConsoleLen] = '\0';
				g_ConsoleReady = 1U;          /* 举手报告：有一行等主循环处理 */
			}
		}
		else if ((ucTemp == 0x08U) || (ucTemp == 0x7FU))
		{
			/* 退格键：只把长度减一（屏幕上由串口助手自己擦） */
			if (g_ConsoleLen > 0U)
			{
				g_ConsoleLen--;
			}
		}
		else
		{
			/* 只有当"上一行还没被取走"时才停手：
			 * 这样主循环读缓冲区的时候，中断绝不会同时改写它。 */
			if ((g_ConsoleReady == 0U) && (g_ConsoleLen < (CONSOLE_LINE_MAX - 1U)))
			{
				g_ConsoleLine[g_ConsoleLen] = (char)ucTemp;
				g_ConsoleLen++;
			}
		}

		USART_SendData(USART1, ucTemp);       /* 原样发回去（回显）  */
		while (USART_GetFlagStatus(USART1, USART_FLAG_TXE) == RESET);
	}
}

/**
  * @brief  USART3 中断：接收 ASRPRO 语音模块发来的命令
  * @param  无
  * @retval 无
  *
  * 真正的接收逻辑在 Hardware/Serial.c 的 Serial_VoiceRxIRQHandler() 里，
  * 那边会逐字节攒成一行（遇到 \r\n 算一行结束），再放进队列。
  * 主循环通过 Serial_ReadVoiceCommand() 把行取出来处理。
  *
  * 这里只做一件事：转交给 Serial.c，保持中断文件干净。
  */
void USART3_IRQHandler(void)
{
	Serial_VoiceRxIRQHandler();
}

/**
  * @brief  USART2 中断（原 ESP8266 专用）—— 离线版已停用
  * @param  无
  * @retval 无
  *
  * 原版这个函数有 90 多行，做四件事：
  *   1. 把 ESP8266 收到的每个字节回显到 USART1（方便看 AT 交互）
  *   2. 从 +IPD 数据里取第一个字节存进 flag（遥控小车时代的遗留）
  *   3. 识别 +MQTTSUBRECV，把订阅消息拼进缓冲区并置 g_MqttSubRecvPending
  *   4. 识别 +MQTTCONNECTED / +MQTTDISCONNECTED / CLOSED，维护连接状态
  *
  * 离线版不再初始化 USART2，也不再给它的 NVIC 开中断，
  * 所以这个函数正常情况下永远不会被执行。
  *
  * 那为什么还要留一个空壳？
  *   如果彻底删掉，启动文件里的默认处理函数会被使用（那是一个 while(1) 死循环）。
  *   万一哪天误开了 USART2 的中断，程序就会莫名其妙卡死在这里。
  *   留一个"读了数据就丢"的空实现，最坏情况也只是丢几个字节，不会死机。
  */
void USART2_IRQHandler(void)
{
	volatile uint32_t dummy;

	if (USART_GetITStatus(USART2, USART_IT_RXNE) != RESET)
	{
		dummy = USART_ReceiveData(USART2);    /* 读一下清标志，数据丢弃 */
		(void)dummy;
	}
	if (USART_GetITStatus(USART2, USART_IT_IDLE) != RESET)
	{
		dummy = USART2->SR;                   /* 先读 SR */
		dummy = USART2->DR;                   /* 再读 DR，这是清 IDLE 的标准做法 */
		(void)dummy;
	}
}

/******************************************************************************/
/*                 STM32F10x Peripherals Interrupt Handlers                   */
/*  Add here the Interrupt Handler for the used peripheral(s) (PPP), for the  */
/*  available peripheral interrupt handler's name please refer to the startup */
/*  file (startup_stm32f10x_xx.s).                                            */
/******************************************************************************/

/**
  * @brief  This function handles PPP interrupt request.
  * @param  None
  * @retval None
  */
/*void PPP_IRQHandler(void)
{
}*/

/**
  * @}
  */


/******************* (C) COPYRIGHT 2011 STMicroelectronics *****END OF FILE****/
