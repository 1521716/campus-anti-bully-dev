#include "campus_mqtt.h"
#include "campus_config.h"
#include "net_eg800z.h"
#include "ff.h"
#include "LED.h"
#include "System/Delay.h"
#include "System/bsp_timer.h"
#include "Time.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ===========================================================================
 *  业务层总览：campus_mqtt.c 到底管什么
 * ---------------------------------------------------------------------------
 *  这一层不直接碰串口 —— 所有 AT 收发都走 net_eg800z.c 的 Net_Cmd /
 *  Net_WaitResponse。这里只做四件事：
 *      · 把业务数据拼成 JSON，通过 MQTT 主题发出去
 *      · 把后端下发的 JSON 解析出来
 *      · 按后端给的预签名 URL 把 WAV 传上 MinIO
 *      · 记住处理过的指令，防止同一条命令重复上传
 *
 *  全文按"子系统"分段，找代码先找段：
 *      〇 内部数据结构与静态缓冲    —— 下面这一小段
 *      一 报文组装与发布            —— BuildTimestamp/JsonGetString/PublishJson...
 *      二 订阅报文解析              —— ExtractMqttSubPayload / SaveSubRecvFromRaw
 *      三 上传指令去重              —— DedupFind / DedupRemember
 *      四 文件上传（TF -> MinIO）    —— ParsePutFileUrc / Upload* / HttpPutOnce
 *      五 业务闭环                  —— PublishOnline/Bind/AlarmPost/Confirm/心跳
 *
 *  一次完整告警从按下按钮到小程序能听，经过这些函数（按发生顺序）：
 *
 *    [PB9 按下] main.c: Alarm_ButtomDown -> App_TryStartAlarmRecording
 *        ↓ 录满 10 秒
 *    Wav_Stop -> Campus_MQTT_SetPendingAlarm   记下事件类型和文案
 *             -> Campus_MQTT_PostAlarmForFile  发 alarm/post（带文件名/大小）
 *        ↓ 后端落库、生成预签名 URL，通过 alarm/upload 下发
 *    Net 中断收到 +QMTRECV -> g_MqttSubRecvPending=1
 *        ↓ 主循环
 *    Campus_MQTT_ProcessSubRecv
 *        -> Campus_ExtractMqttSubPayload  取出 JSON
 *        -> Campus_DedupFind/Remember     这条指令处理过没有
 *        -> Campus_HttpPutFile            上传 WAV（下面"子系统四"）
 *        -> Campus_MQTT_PublishConfirm    发 alarm/confirm，告诉后端成没成
 *        ↓
 *    后端把 event.file_status 置 SUCCESS，小程序才能拉到音频
 *
 *  时序上要注意一点：上传要 50~60 秒，全程占用串口，期间心跳发不出去。
 *  所以上传前会置 g_NetBusy=1，让主循环的心跳/重连/按键都让路；
 *  同时把 MQTT keepalive 放到 180 秒（net_eg800z.c: Net_MqttOpen）。
 * =========================================================================== */

/* ---------------------------------------------------------------------------
 *  子系统〇：内部数据结构与静态缓冲
 * ------------------------------------------------------------------------ */
// 后端上传指令去重记录，避免同一条MQTT消息重复触发文件上传。
typedef struct {
	char mqtt_msg_id[48];
	char event_id[64];
	char object_key[160];
	uint8_t used;
	uint8_t finished;
	uint8_t success;
	uint8_t confirmPending;	/* confirm 没发出去，等重连后补发 */
} CAMPUS_DEDUP_ENTRY;

// 当前待上传告警的上下文；由告警触发时写入，文件上传确认后清空。
typedef struct {
	char event_type[16];
	char alarm_info[48];
	char wav_path[64];
	char post_msg_id[48];
	uint32_t file_size;
	uint8_t active;
} CAMPUS_ALARM_CONTEXT;

static CAMPUS_DEDUP_ENTRY g_DedupCache[CAMPUS_DEDUP_CACHE_SIZE];
static uint8_t g_DedupCursor = 0;
static CAMPUS_ALARM_CONTEXT g_AlarmCtx;
static uint32_t g_MsgCounter = 0;

static char g_PayloadBuf[CAMPUS_MQTT_PAYLOAD_MAX_LEN];
static char g_MqttCmdBuf[CAMPUS_MQTT_CMD_MAX_LEN];
static uint8_t g_UploadBuf[CAMPUS_HTTP_UPLOAD_CHUNK_SIZE];
static char g_UploadUrl[CAMPUS_HTTP_PATH_MAX_LEN];
static char g_SubPayload[RX_BUF_MAX_LEN];

/* ---------------------------------------------------------------------------
 *  子系统一：报文组装与发布
 * ----------------------------------------------------------------------------
 *  时间戳、msg_id、JSON 字段读写，以及所有 QMTPUBEX 的发射口。
 *  上层的 PublishOnline / PublishBindCode / PostAlarmForFile / PublishConfirm
 *  都只是"拼字符串 + 调 PublishJson"，没有自己的协议细节。
 * ------------------------------------------------------------------------ */
// 生成毫秒级时间戳文本；时间未同步时由Time模块给出兜底格式。
static void Campus_BuildTimestamp(char *out, uint32_t outSize)
{
	if ((out == 0) || (outSize == 0U)) {
		return;
	}
	(void)Time_GetTimestampMsText(out, outSize);
}

// 生成MQTT消息ID：优先使用真实时间戳，未校时时使用运行毫秒数。
static void Campus_BuildMsgId(char *out, uint32_t outSize)
{
	char ts[24];
	uint32_t nowMs;
	uint8_t hasTime;

	if ((out == 0) || (outSize == 0U)) {
		return;
	}
	g_MsgCounter++;
	if (g_MsgCounter > 999UL) {
		g_MsgCounter = 1UL;
	}

	hasTime = Time_GetTimestampMsText(ts, sizeof(ts));
	if (hasTime) {
		(void)snprintf(out, outSize, "%s-%03lu-%s",
			ts,
			(unsigned long)g_MsgCounter,
			CAMPUS_DEVICE_ID);
	} else {
		nowMs = App_Millis();
		(void)snprintf(out, outSize, "u%010lu-%03lu-%s",
			(unsigned long)nowMs,
			(unsigned long)g_MsgCounter,
			CAMPUS_DEVICE_ID);
	}
}

// 从简单JSON对象中读取字符串字段；当前协议字段不包含转义引号。
static uint8_t Campus_JsonGetString(const char *json, const char *key, char *out, uint32_t outSize)
{
	char pattern[40];
	const char *p;
	const char *e;
	uint32_t len;

	if ((json == 0) || (key == 0) || (out == 0) || (outSize == 0U)) {
		return 0;
	}

	(void)snprintf(pattern, sizeof(pattern), "\"%s\":\"", key);
	p = strstr(json, pattern);
	if (p == 0) {
		out[0] = '\0';
		return 0;
	}
	p += strlen(pattern);
	e = strchr(p, '"');
	if (e == 0) {
		out[0] = '\0';
		return 0;
	}

	len = (uint32_t)(e - p);
	if (len >= outSize) {
		len = outSize - 1U;
	}
	(void)memcpy(out, p, len);
	out[len] = '\0';
	return 1;
}

/* ---------------------------------------------------------------------------
 *  子系统二：订阅报文解析
 * ----------------------------------------------------------------------------
 *  EG800Z 的 +QMTRECV 有两种固件格式（带不含长度字段），
 *  而且 payload 内部的引号是原样输出的、不转义，不能靠"找结尾引号"定边界。
 *  这段代码两边都要认，具体说明见 ExtractMqttSubPayload 内部注释。
 * ------------------------------------------------------------------------ */
// 从+QMTRECV原始回包里提取指定topic的payload。
static uint8_t Campus_ExtractMqttSubPayload(const char *raw, const char *topic, char *out, uint32_t outSize)
{
	const char *p;
	const char *topicStart;
	const char *topicEnd;
	const char *lenStart;
	const char *payloadStart;
	uint32_t topicLen;
	uint32_t payloadLen;
	uint32_t copied = 0U;
	uint32_t available;
	char topicBuf[160];

	if ((raw == 0) || (topic == 0) || (out == 0) || (outSize == 0U)) {
		return 0;
	}
	out[0] = '\0';

	p = raw;
	while ((p = strstr(p, "+QMTRECV:")) != 0) {
		topicStart = strchr(p, '"');
		if (topicStart == 0) {
			break;
		}
		topicStart++;
		topicEnd = strchr(topicStart, '"');
		if (topicEnd == 0) {
			break;
		}

		topicLen = (uint32_t)(topicEnd - topicStart);
		if (topicLen >= sizeof(topicBuf)) {
			topicLen = sizeof(topicBuf) - 1U;
		}
		(void)memcpy(topicBuf, topicStart, topicLen);
		topicBuf[topicLen] = '\0';

		lenStart = strchr(topicEnd + 1, ',');
		if (lenStart == 0) {
			break;
		}
		lenStart++;

		/* 两种固件格式都要认：
		 *   带长度  ：+QMTRECV: 0,1,"topic",12,"payload"   （EC200/EC600 常见）
		 *   不带长度：+QMTRECV: 0,1,"topic","payload"      （EG800Z 实测就是这种）
		 * 不带长度时 JSON 里的引号是原样输出的、没转义，所以不能靠找
		 * 结尾引号来定边界，只能取到行尾再把尾部那个引号削掉。 */
		if ((*lenStart >= '0') && (*lenStart <= '9')) {
			payloadLen = (uint32_t)atoi(lenStart);
			payloadStart = strchr(lenStart, ',');
			if ((payloadStart == 0) || (payloadLen == 0U)) {
				break;
			}
			payloadStart++;
			if (*payloadStart == '"') {
				payloadStart++;
			}
		} else {
			const char *lineEnd;

			payloadStart = lenStart;
			if (*payloadStart == '"') {
				payloadStart++;
			}
			lineEnd = payloadStart;
			while ((*lineEnd != '\0') && (*lineEnd != '\r') && (*lineEnd != '\n')) {
				lineEnd++;
			}
			payloadLen = (uint32_t)(lineEnd - payloadStart);
			while ((payloadLen > 0U) && (payloadStart[payloadLen - 1U] == '"')) {
				payloadLen--;
			}
			if (payloadLen == 0U) {
				break;
			}
		}

		available = (uint32_t)strlen(payloadStart);
		if (payloadLen > available) {
			payloadLen = available;
		}

		if (strcmp(topicBuf, topic) == 0) {
			if ((copied + payloadLen) >= outSize) {
				payloadLen = outSize - copied - 1U;
			}
			(void)memcpy(out + copied, payloadStart, payloadLen);
			copied += payloadLen;
			out[copied] = '\0';
			if ((copied + 1U) >= outSize) {
				break;
			}
		}

		p = payloadStart + payloadLen;
	}

	return (copied != 0U) ? 1U : 0U;
}

// 发布MQTT时可能夹带订阅回包，这里先缓存起来，交给主循环统一处理。
static void Campus_SaveSubRecvFromRaw(const char *raw)
{
	uint32_t oldLen;
	uint32_t copyLen;

	if ((raw == 0) || (strstr(raw, "+QMTRECV") == 0)) {
		return;
	}

	oldLen = g_MqttSubRecvPending ? (uint32_t)strlen(g_MqttSubRecvBuf) : 0U;
	copyLen = (uint32_t)strlen(raw);
	if ((oldLen + copyLen) >= RX_BUF_MAX_LEN) {
		oldLen = 0U;
		if (copyLen >= RX_BUF_MAX_LEN) {
			copyLen = RX_BUF_MAX_LEN - 1U;
		}
	}

	(void)memcpy(g_MqttSubRecvBuf + oldLen, raw, copyLen);
	g_MqttSubRecvBuf[oldLen + copyLen] = '\0';
	g_MqttSubRecvPending = 1U;
}

// 使用QMTPUBEX指令发送JSON，payload长度在命令里给定，不受AT行长度限制。
static bool Campus_MQTT_PublishJson(const char *topic, const char *payload)
{
	int written;
	u32 payloadLen;
	bool ok = false;

	if ((topic == 0) || (payload == 0)) {
		return false;
	}

	payloadLen = (u32)strlen(payload);
	written = snprintf(g_MqttCmdBuf, sizeof(g_MqttCmdBuf),
		"AT+QMTPUBEX=0,0,0,0,\"%s\",%lu",
		topic,
		(unsigned long)payloadLen);
	if ((written <= 0) || ((uint32_t)written >= sizeof(g_MqttCmdBuf))) {
		printf("MQTT raw cmd too long\r\n");
		return false;
	}

	g_NetBusy = 1U;
	NET_RX_LEN = 0;
	NET_RX_DONE = 0;
	USART_printf(macESP8266_USARTx, "%s\r\n", g_MqttCmdBuf);
	/* 这里只等 ">"，不等 "OK"。
	 * EG800Z 实测对 QMTPUBEX(带长度) 直接回 ">"，不先回 OK；
	 * 而别家固件是 "OK\r\n>"。等 ">" 两种行为都兼容，
	 * 且不用再多等一轮 OK，省时也省 Flash。 */
	if (!Net_WaitResponse(">", "ERROR", 5000)) {
		printf("MQTT raw prompt timeout\r\n");
		printf("%s\r\n", NET_RX_BUF);
		Campus_SaveSubRecvFromRaw(NET_RX_BUF);
		g_MqttConnected = 0U;
		goto EXIT_PUBLISH;
	}
	if (strstr(NET_RX_BUF, "ERROR") != 0) {
		printf("MQTT raw command rejected\r\n");
		Campus_SaveSubRecvFromRaw(NET_RX_BUF);
		g_MqttConnected = 0U;
		goto EXIT_PUBLISH;
	}

	NET_RX_LEN = 0;
	NET_RX_DONE = 0;
	Net_SendRawBuffer((const uint8_t *)payload, payloadLen);
	/* 只等标题 "+QMTPUBEX: 0," —— 完整串 "+QMTPUBEX: 0,0,0" 的最后两个
	 * 字符要再过约 170us 才到，主循环 1ms 轮询正好可能卡在中间，
	 * 于是偶发"明明成功却判失败"，接着误置 g_MqttConnected=0 触发重连。
	 * 所以命中标题后先等整行收完，再判断结果码。 */
	if (!Net_WaitResponse("+QMTPUBEX: 0,", 0, 15000)) {
		printf("MQTT raw publish timeout\r\n");
		printf("%s\r\n", NET_RX_BUF);
		Campus_SaveSubRecvFromRaw(NET_RX_BUF);
		g_MqttConnected = 0U;
		goto EXIT_PUBLISH;
	}
	Net_WaitRxQuiet();
	Campus_SaveSubRecvFromRaw(NET_RX_BUF);

	if (strstr(NET_RX_BUF, "+QMTPUBEX: 0,0,0") == 0) {
		printf("MQTT raw publish failed\r\n");
		g_MqttConnected = 0U;
		goto EXIT_PUBLISH;
	}
	ok = true;

EXIT_PUBLISH:
	g_NetBusy = 0U;
	return ok;
}

// MQTT连接成功后的入口，当前只发布一次上线状态。
void Campus_MQTT_OnConnected(void)
{
	(void)Campus_MQTT_PublishOnline();
}

// 组装并发布设备在线状态，用于上线通知和周期心跳。
bool Campus_MQTT_PublishOnline(void)
{
	char msgId[48];
	char timestamp[24];

	Campus_BuildMsgId(msgId, sizeof(msgId));
	Campus_BuildTimestamp(timestamp, sizeof(timestamp));
	(void)snprintf(g_PayloadBuf, sizeof(g_PayloadBuf),
		"{\"mqtt_msg_id\":\"%s\",\"product_type\":\"%s\",\"device_id\":\"%s\",\"status\":\"online\",\"timestamp\":%s}",
		msgId,
		CAMPUS_PRODUCT_TYPE,
		CAMPUS_DEVICE_ID,
		timestamp);

	return Campus_MQTT_PublishJson(CAMPUS_TOPIC_STATUS_ONLINE, g_PayloadBuf);
}

bool Campus_MQTT_PublishBindCode(const char *bindCode)
{
	char msgId[48];
	int written;

	if ((bindCode == 0) || (strlen(bindCode) != 6U)) {
		return false;
	}

	Campus_BuildMsgId(msgId, sizeof(msgId));
	written = snprintf(g_PayloadBuf, sizeof(g_PayloadBuf),
		"{\"mqtt_msg_id\":\"%s\",\"product_type\":\"%s\",\"device_id\":\"%s\",\"bind_code\":\"%s\"}",
		msgId,
		CAMPUS_PRODUCT_TYPE,
		CAMPUS_DEVICE_ID,
		bindCode);
	if ((written <= 0) || ((uint32_t)written >= sizeof(g_PayloadBuf))) {
		printf("bind payload too long\r\n");
		return false;
	}

	return Campus_MQTT_PublishJson(CAMPUS_TOPIC_BIND, g_PayloadBuf);
}

// 告警发生时先保存事件类型和文案，等待录音文件生成后再上报文件信息。
bool Campus_MQTT_SetPendingAlarm(const char *eventType, const char *alarmInfo)
{
	if ((eventType == 0) || (alarmInfo == 0)) {
		return false;
	}

	(void)memset(&g_AlarmCtx, 0, sizeof(g_AlarmCtx));
	(void)strncpy(g_AlarmCtx.event_type, eventType, sizeof(g_AlarmCtx.event_type) - 1U);
	(void)strncpy(g_AlarmCtx.alarm_info, alarmInfo, sizeof(g_AlarmCtx.alarm_info) - 1U);
	g_AlarmCtx.active = 1U;
	return true;
}

// 上报告警录音文件元数据；后端收到后会通过订阅topic返回预签名上传URL。
bool Campus_MQTT_PostAlarmForFile(const char *wavPath, uint32_t fileSize)
{
	char msgId[48];
	char timestamp[24];
	const char *fileName;
	int written;

	if ((wavPath == 0) || (wavPath[0] == '\0') || (g_AlarmCtx.active == 0U)) {
		return false;
	}

	fileName = strrchr(wavPath, '/');
	if (fileName != 0) {
		fileName++;
	} else {
		fileName = strrchr(wavPath, '\\');
		fileName = (fileName != 0) ? (fileName + 1) : wavPath;
	}

	Campus_BuildMsgId(msgId, sizeof(msgId));
	Campus_BuildTimestamp(timestamp, sizeof(timestamp));
	(void)strncpy(g_AlarmCtx.post_msg_id, msgId, sizeof(g_AlarmCtx.post_msg_id) - 1U);
	(void)strncpy(g_AlarmCtx.wav_path, wavPath, sizeof(g_AlarmCtx.wav_path) - 1U);
	g_AlarmCtx.file_size = fileSize;

	written = snprintf(g_PayloadBuf, sizeof(g_PayloadBuf),
		"{\"mqtt_msg_id\":\"%s\",\"product_type\":\"%s\",\"device_id\":\"%s\",\"event_type\":\"%s\",\"alarm_info\":\"%s\",\"file_name\":\"%s\",\"file_size\":%lu,\"content_type\":\"%s\",\"timestamp\":%s}",
		msgId,
		CAMPUS_PRODUCT_TYPE,
		CAMPUS_DEVICE_ID,
		g_AlarmCtx.event_type,
		g_AlarmCtx.alarm_info,
		fileName,
		(unsigned long)fileSize,
		CAMPUS_ALARM_CONTENT_TYPE,
		timestamp);
	if ((written <= 0) || ((uint32_t)written >= sizeof(g_PayloadBuf))) {
		printf("alarm/post payload too long\r\n");
		g_AlarmCtx.active = 0U;
		return false;
	}

	if (!Campus_MQTT_PublishJson(CAMPUS_TOPIC_ALARM_POST, g_PayloadBuf)) {
		printf("alarm/post failed\r\n");
		return false;
	}

	printf("alarm/post ok\r\n");
	return true;
}

/* ---------------------------------------------------------------------------
 *  子系统三：上传指令去重
 * ----------------------------------------------------------------------------
 *  为什么要去重：MQTT 是 QoS1，后端重发、模块重连重投都很常见。
 *  同一条上传指令如果跑两遍，会白传 320KB（55 秒），还可能把上一轮的
 *  临时文件状态搞乱。
 *  缓存只在 RAM 里，掉电即失；够用，因为重投总是发生在同一次上电内。
 *  6 个槽位按环形游标覆盖，满了就丢最旧的。
 * ------------------------------------------------------------------------ */
// 在去重缓存中查找已处理或正在处理的上传指令。
static CAMPUS_DEDUP_ENTRY *Campus_DedupFind(const char *mqttMsgId, const char *eventId)
{
	uint8_t i;

	for (i = 0; i < CAMPUS_DEDUP_CACHE_SIZE; i++) {
		if ((g_DedupCache[i].used != 0U) &&
			(strcmp(g_DedupCache[i].mqtt_msg_id, mqttMsgId) == 0) &&
			(strcmp(g_DedupCache[i].event_id, eventId) == 0)) {
			return &g_DedupCache[i];
		}
	}
	return 0;
}

// 记住一条上传指令；缓存满后按环形游标覆盖最旧槽位。
static CAMPUS_DEDUP_ENTRY *Campus_DedupRemember(const char *mqttMsgId, const char *eventId, const char *objectKey)
{
	CAMPUS_DEDUP_ENTRY *entry;

	/* Ring-cache dedup: mqtt_msg_id + event_id identifies one upload command. */
	entry = Campus_DedupFind(mqttMsgId, eventId);
	if (entry != 0) {
		return entry;
	}

	entry = &g_DedupCache[g_DedupCursor];
	g_DedupCursor++;
	if (g_DedupCursor >= CAMPUS_DEDUP_CACHE_SIZE) {
		g_DedupCursor = 0U;
	}

	(void)memset(entry, 0, sizeof(*entry));
	entry->used = 1U;
	(void)strncpy(entry->mqtt_msg_id, mqttMsgId, sizeof(entry->mqtt_msg_id) - 1U);
	(void)strncpy(entry->event_id, eventId, sizeof(entry->event_id) - 1U);
	(void)strncpy(entry->object_key, objectKey, sizeof(entry->object_key) - 1U);
	return entry;
}

/* ===========================================================================
 *  子系统四：文件上传（TF 卡 WAV -> MinIO）
 * ---------------------------------------------------------------------------
 *  为什么不用 AT+QHTTPPUT 一把梭：
 *    · 它的数据模式实测在 65535 字节封顶（65324 收、65637 拒，
 *      规格书上写的 1-1024000 是虚的），320KB 一包塞不进去；
 *    · 逐块 QISEND 要六百多次 ">" + "SEND OK" 握手，实测 53~113 秒，
 *      空口一抖就 12 秒超时。
 *  于是改成"让模块自己搬数据"，UART 只在两头出现，分三段：
 *    ① AT+QFUPL         TF 卡 -> 模块 UFS（单向灌 320KB，零握手，约 29 秒）
 *    ② AT+QHTTPURL      下发预签名 URL（UART 灌 361 字节）
 *    ③ AT+QHTTPPUTFILE  模块 UFS -> 服务器（数据不走 UART，约 25 秒）
 *  结果以 URC 上报：+QHTTPPUTFILE: <err>,<http_status>,<content_length>，
 *  err=0 且 status=200/201 即成功，不必再用 AT+QHTTPREAD 去读响应体。
 *  光看串口这三次是"分不清谁是谁"的，因此日志里用 staged / done 两个词打点。
 * ======================================================================== */

/* 解析 "+QHTTPPUTFILE: <err>,<status>,<len>"。
 *
 * 这一行会被串口切成几段到：只看到标题就去取数，status 还没到就被读成 0，
 * 于是 200 被误判成 rejected（实测就是这么翻的车：对象已在 MinIO 里、
 * 小程序却显示"上传失败"）。所以"逗号和状态码都齐了"才返回 1，
 * 否则返回 0，让调用方隔一会儿再用同一行解析一遍。 */
static uint8_t Campus_ParsePutFileUrc(uint32_t *errCode, uint32_t *status)
{
	const char *p;
	uint32_t e = 0U;
	uint32_t s = 0U;
	uint16_t len = NET_RX_LEN;

	/* 关键：帧还没收完时（FramFinishFlag=0），NET_RX_LEN 后面是上一帧的
	 * 陈字节，不是 '\0'。直接用 strstr 会一路读到旧数据里，把
	 * "+QHTTPPUTFILE: 0,2" 后面接上旧数字当成 "0,23" 之类 —— 实测就是
	 * 这么把 200 读成 2、把成功判成失败（2026-11-25 18:56 那次）。
	 * 这里在当前长度处补一个 '\0'：中断下次写字节正好写在这个位置，
	 * 会被覆盖，不影响中断；只是给主循环一个可靠的边界。 */
	if (len >= RX_BUF_MAX_LEN) {
		len = RX_BUF_MAX_LEN - 1U;
	}
	NET_RX_BUF[len] = '\0';

	p = strstr(NET_RX_BUF, "+QHTTPPUTFILE:");
	if (p == 0) {
		return 0U;
	}
	p += 14;	// strlen("+QHTTPPUTFILE:")
	while (*p == ' ') {
		p++;
	}
	if ((*p < '0') || (*p > '9')) {
		return 0U;
	}
	while ((*p >= '0') && (*p <= '9')) {
		e = (e * 10U) + (uint32_t)(*p - '0');
		p++;
	}
	if (*p != ',') {
		return 0U;
	}
	p++;
	while (*p == ' ') {
		p++;
	}
	if ((*p < '0') || (*p > '9')) {
		return 0U;
	}
	while ((*p >= '0') && (*p <= '9')) {
		s = (s * 10U) + (uint32_t)(*p - '0');
		p++;
	}
	/* 第三个字段（长度）前的这个逗号必须已经收到，否则说明状态码只到了
	 * 一半（"200" 只来了个 "2"），此时读出的是残值，不能当结论。 */
	if (*p != ',') {
		return 0U;
	}

	*errCode = e;
	*status = s;
	return 1U;
}

/* ① 把 TF 卡上的 WAV 灌进模块文件系统 UFS。
 *
 *    CONNECT 之后进数据模式：之后每一个字节都会被当成文件内容，中间没有
 *    任何应答，所以只能"闷头灌"，靠 +QFUPL: <长度>,<md5> 这一行确认结果。
 *    320044 字节光在 115200 下就要 28 秒，模块再算一遍 MD5，
 *    所以等候给到 60 秒。 */
static uint8_t Campus_UploadStageToUfs(FIL *fp, uint32_t fileSize)
{
	FRESULT fr;
	UINT br;
	char cmd[56];
	uint32_t sent = 0U;

	(void)snprintf(cmd, sizeof(cmd), "AT+QFUPL=\"UFS:cw.wav\",%lu,120", (unsigned long)fileSize);
	if (!Net_Cmd(cmd, "CONNECT", "ERROR", 8000) ||
		(strstr(NET_RX_BUF, "ERROR") != 0)) {
		printf("upload fs open fail\r\n");
		return 0U;
	}

	/* 分块读卡再原样倒进串口。块大小只影响 f_read 的调用次数，
	 * 这里没有一次 AT 握手，512 足够（历史包袱见 campus_config.h）。 */
	while (1) {
		fr = f_read(fp, g_UploadBuf, sizeof(g_UploadBuf), &br);
		if (fr != FR_OK) {
			printf("upload read fail fr=%d\r\n", (int)fr);
			return 0U;
		}
		if (br == 0U) {
			break;
		}
		Net_SendRawBuffer(g_UploadBuf, (u32)br);
		sent += (uint32_t)br;
	}

	if (sent != fileSize) {
		printf("upload short %lu/%lu\r\n", (unsigned long)sent, (unsigned long)fileSize);
		return 0U;
	}

	if (!Net_WaitResponse("+QFUPL:", "ERROR", 60000) ||
		(strstr(NET_RX_BUF, "+QFUPL:") == 0)) {
		printf("upload fs write fail %s\r\n", NET_RX_BUF);
		return 0U;
	}

	printf("upload staged %lu\r\n", (unsigned long)sent);
	return 1U;
}

/* ② 下发预签名 URL。
 *
 *    CONNECT 之后原样灌 URL 字节。结尾绝不能带回车 ——
 *    长度在命令里已经声明（urlLen），多出来的回车会被算进 URL，
 *    签名立刻对不上，服务器回 403。 */
static uint8_t Campus_UploadSetUrl(uint32_t urlLen)
{
	char cmd[40];

	(void)snprintf(cmd, sizeof(cmd), "AT+QHTTPURL=%lu,80", (unsigned long)urlLen);
	if (!Net_Cmd(cmd, "CONNECT", "ERROR", 8000) ||
		(strstr(NET_RX_BUF, "ERROR") != 0)) {
		printf("upload url cmd fail\r\n");
		return 0U;
	}

	Net_SendRawBuffer((const uint8_t *)g_UploadUrl, urlLen);
	if (!Net_WaitResponse("OK", "ERROR", 15000) ||
		(strstr(NET_RX_BUF, "ERROR") != 0)) {
		printf("upload url set fail\r\n");
		return 0U;
	}

	return 1U;
}

/* ③ 让模块自己从 UFS 读文件做 HTTP PUT。
 *
 *    这一步才真的在跑 4G：数据完全不经过 UART，所以调试口会静默 20~30 秒，
 *    模组上的 NET 灯同时快闪（125ms 亮 / 125ms 灭 = 数据传输中），都属正常。
 *    超时给足 180 秒：320KB 实测 25 秒，空口差的时候能到一分钟以上。
 *    结果只有一个 URC，而且分成几段到，必须"解析成功"才算收到。 */
static uint8_t Campus_UploadPutFile(void)
{
	uint8_t i;
	uint8_t got;
	uint32_t status = 0U;
	uint32_t errCode = 0U;

	/* Net_Cmd 收到 OK 或 ERROR 都返回 true，所以这里必须再查一次 ERROR：
	 * 模块直接回 ERROR（会话忙 703、参数被拒等）时立刻失败，不要接着白等 180 秒。 */
	if (!Net_Cmd("AT+QHTTPPUTFILE=\"UFS:cw.wav\",120", "OK", "ERROR", 15000) ||
		(strstr(NET_RX_BUF, "ERROR") != 0)) {
		printf("upload put cmd fail [%s]\r\n", NET_RX_BUF);
		return 0U;
	}

	if (!Net_WaitResponse("+QHTTPPUTFILE:", "ERROR", 180000)) {
		printf("upload put timeout\r\n");
		return 0U;
	}

	/* 标题到了不代表整行到了：最多再等 2 秒把 ,status,len 等齐 */
	got = 0U;
	for (i = 0U; i < 100U; i++) {
		if (Campus_ParsePutFileUrc(&errCode, &status)) {
			got = 1U;
			break;
		}
		Delay_ms(20);
	}
	if (got == 0U) {
		printf("upload put urc lost\r\n");
		return 0U;
	}

	/* 只认 err=0 且 200/201。403 = 签名过期，405 = 方法不对，
	 * 703 = 上一轮会话没清干净，这几个码会直接打在上面的日志里。 */
	if ((errCode == 0U) && ((status == 200U) || (status == 201U))) {
		return 1U;
	}

	printf("upload rejected err=%lu status=%lu\r\n",
		(unsigned long)errCode, (unsigned long)status);
	return 0U;
}

/* 上传主流程。
 *
 * 只做三件事：置忙、按顺序串起①②③、收尾清理。
 * 具体每一步的 AT 细节都在上面三个函数里，这里读起来应该像一段话。
 * 串口日志恰好就是这个顺序：
 *     upload start -> upload staged 320044 -> （静默 25 秒）-> upload done */
static uint8_t Campus_HttpPutOnce(FIL *fp, uint32_t fileSize)
{
	uint8_t ok = 0U;

	printf("upload start\r\n");
	/* 上传期间独占串口：置忙之后心跳、重连、按键都会被主循环让开 */
	g_NetBusy = 1U;
	/* 数据期间模块只回极少几行，320KB 的过程没必要刷到调试口 */
	NET_ECHO_OFF();
	ucTcpClosedFlag = 0;

	/* 清掉上一轮可能残留的会话与临时文件。
	 * contextid / responseheader 本来是持久配置，发一次就够；这里每轮都重发，
	 * 是为了兜住"模块意外复位后配置丢失"，代价只有几十毫秒。 */
	(void)Net_Cmd("AT+QHTTPSTOP", "OK", "ERROR", 3000);
	(void)Net_Cmd("AT+QHTTPCFG=\"contextid\",1", "OK", "ERROR", 3000);
	(void)Net_Cmd("AT+QHTTPCFG=\"responseheader\",1", "OK", "ERROR", 3000);
	(void)Net_Cmd("AT+QFDEL=\"UFS:cw.wav\"", "OK", "ERROR", 3000);

	if (Campus_UploadStageToUfs(fp, fileSize) &&
		Campus_UploadSetUrl((uint32_t)strlen(g_UploadUrl)) &&
		Campus_UploadPutFile()) {
		ok = 1U;
	}

	/* 失败要显式停会话，否则下一轮 PUTFILE 会被 703（会话忙）直接拒掉；
	 * 无论成败都要删临时文件 —— UFS 一共只有 647KB 可用。 */
	if (ok == 0U) {
		(void)Net_Cmd("AT+QHTTPSTOP", "OK", "ERROR", 3000);
	}
	(void)Net_Cmd("AT+QFDEL=\"UFS:cw.wav\"", "OK", "ERROR", 3000);

	NET_ECHO_ON();
	g_NetBusy = 0U;
	if (ok != 0U) {
		printf("upload done\r\n");
	}
	return ok;
}

// 打开本地WAV文件，交给模块内置HTTP客户端上传。
static uint8_t Campus_HttpPutFile(const char *url, const char *path, const char *objectKey)
{
	FIL fp;
	FRESULT fr;
	uint32_t fileSize;
	uint8_t ok = 0U;

	if ((url == 0) || (path == 0) || (path[0] == '\0')) {
		return 0U;
	}
	if (strncmp(url, "http://", 7) != 0) {
		printf("only http url supported\r\n");
		return 0U;
	}
	if (strlen(url) >= sizeof(g_UploadUrl)) {
		printf("upload url too long\r\n");
		return 0U;
	}
	if ((strstr(url, "X-Amz-Credential=") == 0) || (strstr(url, "X-Amz-Signature=") == 0)) {
		printf("upload url missing signed query\r\n");
		return 0U;
	}
	(void)objectKey;
	(void)strcpy(g_UploadUrl, url);
	printf("upload url %lu\r\n", (unsigned long)strlen(g_UploadUrl));

	fr = f_open(&fp, path, FA_READ);
	if (fr != FR_OK) {
		printf("upload open fail fr=%d\r\n", (int)fr);
		return 0U;
	}

	fileSize = (uint32_t)f_size(&fp);
	if ((fileSize == 0U) || (fileSize > 1024000UL)) {
		printf("upload size bad %lu\r\n", (unsigned long)fileSize);
		(void)f_close(&fp);
		return 0U;
	}

	ok = Campus_HttpPutOnce(&fp, fileSize);

	NET_RX_LEN = 0;
	NET_RX_DONE = 0;
	(void)f_close(&fp);
	LED0_OFF();
	return ok;
}

/* ---------------------------------------------------------------------------
 *  子系统五：业务闭环
 * ----------------------------------------------------------------------------
 *  上线心跳、绑定码、告警上报、确认回执，以及订阅消息的总调度。
 *  main.c 每个主循环调一次 Campus_MQTT_Service（心跳）
 *  和处理一次 Campus_MQTT_ProcessSubRecv（收指令）。
 * ------------------------------------------------------------------------ */
// 将本次上传结果通过MQTT回传给后端，后端据此标记告警附件状态。
static bool Campus_MQTT_PublishConfirm(const char *eventId, const char *objectKey, uint8_t success)
{
	char msgId[48];
	int written;

	Campus_BuildMsgId(msgId, sizeof(msgId));
	written = snprintf(g_PayloadBuf, sizeof(g_PayloadBuf),
		"{\"mqtt_msg_id\":\"%s\",\"product_type\":\"%s\",\"device_id\":\"%s\",\"event_id\":\"%s\",\"object_key\":\"%s\",\"upload_status\":\"%s\"}",
		msgId,
		CAMPUS_PRODUCT_TYPE,
		CAMPUS_DEVICE_ID,
		eventId,
		objectKey,
		(success != 0U) ? "success" : "failed");
	if ((written <= 0) || ((uint32_t)written >= sizeof(g_PayloadBuf))) {
		printf("confirm payload too long\r\n");
		return false;
	}

	return Campus_MQTT_PublishJson(CAMPUS_TOPIC_ALARM_CONFIRM, g_PayloadBuf);
}

// 处理后端下发的上传指令：解析payload、去重、上传WAV、发送确认回执。
void Campus_MQTT_ProcessSubRecv(void)
{
	char *json;
	char mqttMsgId[48];
	char eventId[64];
	char objectKey[160];
	CAMPUS_DEDUP_ENTRY *entry;
	uint8_t uploadOk;

	if (g_MqttSubRecvPending == 0U) {
		return;
	}

	if (strstr(g_MqttSubRecvBuf, CAMPUS_TOPIC_ALARM_UPLOAD) == 0) {
		goto EXIT_PROCESS;
	}

	if (!Campus_ExtractMqttSubPayload(g_MqttSubRecvBuf, CAMPUS_TOPIC_ALARM_UPLOAD,
			g_SubPayload, sizeof(g_SubPayload))) {
		printf("alarm/upload payload extract fail\r\n");
		goto EXIT_PROCESS;
	}

	json = strchr(g_SubPayload, '{');
	if (json == 0) {
		printf("alarm/upload json start fail\r\n");
		goto EXIT_PROCESS;
	}

	if (!Campus_JsonGetString(json, "mqtt_msg_id", mqttMsgId, sizeof(mqttMsgId)) ||
		!Campus_JsonGetString(json, "event_id", eventId, sizeof(eventId)) ||
		!Campus_JsonGetString(json, "object_key", objectKey, sizeof(objectKey)) ||
		!Campus_JsonGetString(json, "upload_url", g_UploadUrl, sizeof(g_UploadUrl))) {
		printf("alarm/upload parse fail\r\n");
		goto EXIT_PROCESS;
	}

	entry = Campus_DedupFind(mqttMsgId, eventId);
	if ((entry != 0) && (entry->finished != 0U)) {
		printf("alarm/upload duplicate, confirm again\r\n");
		entry->confirmPending = Campus_MQTT_PublishConfirm(entry->event_id, entry->object_key, entry->success) ? 0U : 1U;
		goto EXIT_PROCESS;
	}

	entry = Campus_DedupRemember(mqttMsgId, eventId, objectKey);
	if ((g_AlarmCtx.active == 0U) || (g_AlarmCtx.wav_path[0] == '\0')) {
		printf("alarm/upload no local file\r\n");
		entry->finished = 1U;
		entry->success = 0U;
		entry->confirmPending = Campus_MQTT_PublishConfirm(eventId, objectKey, 0U) ? 0U : 1U;
		LED0_OFF();
		goto EXIT_PROCESS;
	}

	uploadOk = Campus_HttpPutFile(g_UploadUrl, g_AlarmCtx.wav_path, objectKey);
	entry->finished = 1U;
	entry->success = uploadOk ? 1U : 0U;
	/* confirm 发失败（比如上传完模块刚好复位）时记下 pending，
	 * 由 Campus_MQTT_Service 在重连成功后补发，避免后端一直停在 uploading 最后判失败。 */
	entry->confirmPending = Campus_MQTT_PublishConfirm(eventId, objectKey, entry->success) ? 0U : 1U;
	g_AlarmCtx.active = 0U;

EXIT_PROCESS:
	g_MqttSubRecvBuf[0] = '\0';
	g_MqttSubRecvPending = 0U;
}

// 主循环周期调用：在MQTT空闲时按间隔发布在线心跳，失败后缩短重试周期。
void Campus_MQTT_Service(uint32_t nowMs)
{
	static uint32_t s_nextOnlineMs = 0;
	uint32_t interval;
	uint8_t i;
	CAMPUS_DEDUP_ENTRY *e;

	if (g_MqttConnected == 0U || g_NetBusy != 0U) {
		return;
	}

	/* 先补发没送出去的 confirm（重连后 MQTT 一可用就发） */
	for (i = 0U; i < CAMPUS_DEDUP_CACHE_SIZE; i++) {
		e = &g_DedupCache[i];
		if ((e->used != 0U) && (e->finished != 0U) && (e->confirmPending != 0U)) {
			if (Campus_MQTT_PublishConfirm(e->event_id, e->object_key, e->success)) {
				e->confirmPending = 0U;
			} else {
				return;	/* 发了但失败：PublishJson 已把 connected 清零，等重连 */
			}
		}
	}

	if (s_nextOnlineMs == 0U) {
		s_nextOnlineMs = nowMs + CAMPUS_ONLINE_INTERVAL_MS;
		return;
	}

	if ((int32_t)(nowMs - s_nextOnlineMs) < 0) {
		return;
	}

	interval = Campus_MQTT_PublishOnline() ? CAMPUS_ONLINE_INTERVAL_MS : CAMPUS_ONLINE_RETRY_MS;
	s_nextOnlineMs = nowMs + interval;
}
