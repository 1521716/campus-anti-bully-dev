#include "stm32f10x.h"
#include "alarm.h"
#include "Hardware/campus_mqtt.h"
#include "Hardware/LED.h"

static void Alarm_StartRecord(const char *eventType, const char *alarmInfo)
{
	if (App_IsRecording()) {
		return;
	}

	if (Campus_MQTT_SetPendingAlarm(eventType, alarmInfo) && App_TryStartAlarmRecording()) {
		LED0_ON();
	}
}

void Alarm_ButtomDown(uint8_t key)
{
	if (key == 2U) {
		Alarm_StartRecord("BUTTON", "button_alarm");
	}
}

/* 原来这里有 18 个 Alarm_xxx() 函数（Alarm_Voice / Alarm_Fire / Alarm_Kill /
 * Alarm_Fight / ...），实现都是 Alarm_StartRecord("VOICE", "<固定词>")，
 * 除字符串外完全等价，已全部删除。
 * 现在统一由 Alarm_VoiceKeyword() 传关键字，命令号→关键字的表在
 * User/main.c 的 kVoiceAlarmKeyword[] 里。加新命令只改那张表，不用动这里。 */

void Alarm_VoiceKeyword(const char *alarmInfo)
{
	if ((alarmInfo == 0) || (alarmInfo[0] == '\0')) {
		return;
	}
	Alarm_StartRecord("VOICE", alarmInfo);
}
