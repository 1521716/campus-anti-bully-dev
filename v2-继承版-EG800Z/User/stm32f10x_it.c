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
  * @attention
  *
  * THE PRESENT FIRMWARE WHICH IS FOR GUIDANCE ONLY AIMS AT PROVIDING CUSTOMERS
  * WITH CODING INFORMATION REGARDING THEIR PRODUCTS IN ORDER FOR THEM TO SAVE
  * TIME. AS A RESULT, STMICROELECTRONICS SHALL NOT BE HELD LIABLE FOR ANY
  * DIRECT, INDIRECT OR CONSEQUENTIAL DAMAGES WITH RESPECT TO ANY CLAIMS ARISING
  * FROM THE CONTENT OF SUCH FIRMWARE AND/OR THE USE MADE BY CUSTOMERS OF THE
  * CODING INFORMATION CONTAINED HEREIN IN CONNECTION WITH THEIR PRODUCTS.
  *
  * <h2><center>&copy; COPYRIGHT 2011 STMicroelectronics</center></h2>
  ******************************************************************************
  */

/* Includes ------------------------------------------------------------------*/
#include "stm32f10x_it.h"
#include <string.h> 
#include "Hardware/Serial.h"
#include "Hardware/usart.h"
#include "Hardware/net_eg800z.h"
#include "Time.h"
 #include "Library/stm32f10x_dma.h"
extern volatile uint8_t flag;
extern volatile uint8_t g_PassthroughMode;
 extern volatile uint8_t g_AudioHalfReady;
 extern volatile uint8_t g_AudioFullReady;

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
  */
void SysTick_Handler(void)
{
}
/*串口中断服务函数*/


void DMA1_Channel1_IRQHandler(void)
{
	if (DMA_GetITStatus(DMA1_IT_HT1) != RESET)
	{
		DMA_ClearITPendingBit(DMA1_IT_HT1);
		g_AudioHalfReady = 1;
	}
	if (DMA_GetITStatus(DMA1_IT_TC1) != RESET)
	{
		DMA_ClearITPendingBit(DMA1_IT_TC1);
		g_AudioFullReady = 1;
	}
}


void DEBUG_USART_IRQHandler(void)//串口1中断服务函数
{ 
  uint8_t ucTemp;
	if(USART_GetITStatus(USART1,USART_IT_RXNE)!=RESET)
	{		
		ucTemp = USART_ReceiveData(USART1);
    if (g_PassthroughMode)
    {
    	USART_SendData(macESP8266_USARTx, ucTemp);
    }
    else
    {
    	USART_SendData(USART1,ucTemp);
    }
	}	     
}

void USART3_IRQHandler(void)
{
	Serial_VoiceRxIRQHandler();
}


void ProcessMQTTSubRecv(void);

/**
  * @brief  USART2 中断入口（EG800Z 4G 模块）
  * @param  无
  * @retval 无
  *
  * 真正的接收逻辑在 Hardware/net_eg800z.c 的 Net_RxIRQHandler() 里。
  *
  * 为什么分两层：
  *   向量表里的函数名写死在启动文件里，必须叫 USART2_IRQHandler
  *   （这里靠 macESP8266_USART_INT_FUN 宏展开成它），改不了；
  *   但接收和协议解析属于联网模块，塞在这个文件里会越来越臃肿。
  *   所以这里只留一行转发，实现搬到 net_eg800z.c。
  *
  * 对比原 ESP8266 版本：
  *   原来这个函数有 85 行，在中断里做了回显、缓冲搬移、+IPD 解析、
  *   +MQTTSUBRECV 拼接、连接状态维护五件事。
  *   现在全部下移到 net_eg800z.c，并把 +IPD / +MQTTSUBRECV 换成
  *   4G 模块对应的 +QMTRECV / +QMTSTAT。
  */
void macESP8266_USART_INT_FUN ( void )
{
	Net_RxIRQHandler();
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
