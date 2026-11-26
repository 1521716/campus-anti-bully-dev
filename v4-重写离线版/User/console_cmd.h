/*==============================================================================
 * File    : User/console_cmd.h
 * Brief   : Mailbox between the USART1 interrupt and the main loop.
 *
 * Why this header exists
 * ----------------------
 * USART1 (the debug port connected to the PC) used to be echo-only.
 * We now also accept one-line text commands, the most important one being
 * a manual clock setting such as:
 *
 *        2026-11-11 19:40:00<Enter>
 *
 * The interrupt handler must stay as short as possible, so it does NOT parse
 * anything. It only collects bytes into g_ConsoleLine and raises
 * g_ConsoleReady when a complete line has arrived. The main loop calls
 * Console_Poll() to do the parsing.
 *
 * This is exactly the same pattern as g_AudioHalfReady / g_AudioFullReady
 * used by the DMA audio path: interrupt produces, main loop consumes.
 *
 * NOTE: this file is pure ASCII on purpose. Keil ARMCC V5 decodes sources
 *       using the system code page (GBK on a Chinese Windows), so any
 *       non-ASCII byte in a shared header is a needless risk.
 *============================================================================*/

#ifndef __CONSOLE_CMD_H
#define __CONSOLE_CMD_H

#include "stm32f10x.h"

/*
 * Maximum length of one command line, including the terminating '\0'.
 * 48 is far more than the 19 characters of "2026-11-11 19:40:12".
 */
#define CONSOLE_LINE_MAX        48U

/*
 * The mailbox itself. Defined in User/stm32f10x_it.c (the producer).
 *
 * g_ConsoleLine   raw bytes of the current line, always '\0' terminated
 *                 before g_ConsoleReady is set.
 * g_ConsoleLen    how many bytes are currently stored.
 * g_ConsoleReady  1 = a complete line is waiting for the main loop.
 *                 While it is 1, the interrupt stops storing new bytes,
 *                 so the main loop can read the buffer without a race.
 */
extern volatile char    g_ConsoleLine[CONSOLE_LINE_MAX];
extern volatile uint8_t g_ConsoleLen;
extern volatile uint8_t g_ConsoleReady;

#endif /* __CONSOLE_CMD_H */
