#ifndef __ALARM_H
#define __ALARM_H

#include "stm32f10x.h"

uint8_t App_IsRecording(void);
uint8_t App_TryStartAlarmRecording(void);

/* 触发一次告警录音。
 * key: 2 = 面板报警按钮（PB9）。
 * 语音命令那 40 条不各写一个函数，统一走 Alarm_VoiceKeyword() 传关键字，
 * 命令号到关键字的映射表在 User/main.c 的 kVoiceAlarmKeyword[]。 */
void Alarm_ButtomDown(uint8_t key);
void Alarm_VoiceKeyword(const char *alarmInfo);
#endif
