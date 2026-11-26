#ifndef __CAMPUS_CONFIG_H
#define __CAMPUS_CONFIG_H

/* Server and device configuration. Replace placeholders before flashing. */
#define CAMPUS_WIFI_SSID                 "xiaohui"
#define CAMPUS_WIFI_PASSWORD             "1122334455"

#define CAMPUS_EMQX_HOST                 "47.116.107.124"
#define CAMPUS_EMQX_PORT                 1883
#define CAMPUS_EMQX_PORT_STR             "1883"

#define CAMPUS_PRODUCT_TYPE              "anti_bullying_1" //"anti_bullying_1"
#define CAMPUS_DEVICE_ID                 "dev002"		//"dev002"
#define CAMPUS_DEVICE_SECRET             "@Zyh056610"//"@Zyh056610"

#define CAMPUS_MQTT_CLIENT_ID            CAMPUS_DEVICE_ID
#define CAMPUS_MQTT_USERNAME             "anti_bullying_1"
#define CAMPUS_MQTT_PASSWORD             "@Zyh056610"
#define CAMPUS_MQTT_QOS                  1

#define CAMPUS_ALARM_FILE_NAME           "alarm.wav"
#define CAMPUS_ALARM_CONTENT_TYPE        "audio/wav+"
/* 注意上面这个 "audio/wav+" 尾巴上多了个加号，是历史遗留。
 * 实测对象存到 MinIO 后 Content-Type 是 application/x-www-form-urlencoded
 * （AT+QHTTPPUTFILE 不带 Content-Type），所以这个字段目前只出现在 alarm/post
 * 报文里、没真正生效。真要修，在后端生成下载链接时加
 * response-content-type=audio%2Fwav 最省事，不用动固件。 */

/* 上传分块大小。
 * 现在走"AT+QFUPL 灌进模块 UFS + AT+QHTTPPUTFILE 让模块自己传"，
 * 块大小只影响 f_read 的调用次数，不再影响任何 AT 往返，512 足够。
 * 历史：早期缓冲模式（逐块 QISEND）下 512 是上限，改 1024 会因背压把
 * 模块缓冲灌死（串口 114ms/块 > 空口 80ms/块，每块积压 46ms 最终堵死）。 */
#define CAMPUS_HTTP_UPLOAD_CHUNK_SIZE    512U
#define CAMPUS_HTTP_PATH_MAX_LEN         768U
#define CAMPUS_MQTT_PAYLOAD_MAX_LEN      512U
#define CAMPUS_MQTT_CMD_MAX_LEN          1024U
#define CAMPUS_DEDUP_CACHE_SIZE          6U

/* status/online 心跳间隔。
 * 120 秒上报一次：链路空闲时 4G 模块能更快进休眠，省流量也省功耗。
 * 必须小于 MQTT keepalive（net_eg800z.c 里设的 180 秒），否则会被 broker
 * 判定超时踢线；120 < 180 仍有余量。后端若按“多久没上报就判离线”的策略，
 * 阈值要大于这个值，否则小程序会误显示离线。 */
#define CAMPUS_ONLINE_INTERVAL_MS        120000UL
#define CAMPUS_ONLINE_RETRY_MS           10000UL
#define CAMPUS_BIND_CODE_VALID_MS        30000UL
/* NTP 校时间隔：24 小时一次。模组走 4G 网络，时间长期漂移很小，
 * 每天校一次足够；原来 6 小时一次纯属浪费流量。 */
#define CAMPUS_NTP_SYNC_INTERVAL_MS      86400000UL
#define CAMPUS_NTP_RETRY_MS              5000UL
#define CAMPUS_NTP_TIMEZONE_HOURS        8

#define CAMPUS_TOPIC_ALARM_POST          "device/" CAMPUS_PRODUCT_TYPE "/" CAMPUS_DEVICE_ID "/alarm/post"
#define CAMPUS_TOPIC_ALARM_CONFIRM       "device/" CAMPUS_PRODUCT_TYPE "/" CAMPUS_DEVICE_ID "/alarm/confirm"
#define CAMPUS_TOPIC_STATUS_ONLINE       "device/" CAMPUS_PRODUCT_TYPE "/" CAMPUS_DEVICE_ID "/status/online"
#define CAMPUS_TOPIC_ALARM_UPLOAD        "device/" CAMPUS_PRODUCT_TYPE "/" CAMPUS_DEVICE_ID "/alarm/upload"
#define CAMPUS_TOPIC_BIND                "device/" CAMPUS_PRODUCT_TYPE "/" CAMPUS_DEVICE_ID "/bind"

/* ---------------------------------------------------------------------------
 * MQTT 指令（Quectel EG800Z 版）
 * ----------------------------------------------------------------------------
 * 原来是 ESP-AT 的两步式（MQTTUSERCFG 配账号 + MQTTCONN 连），
 * 移远是三步：QMTOPEN 建 TCP -> QMTCONN 认证 -> QMTSUB 订阅。
 * 拆开的好处是失败能定位：OPEN 挂是网络/端口，CONN 挂是账号，SUB 挂是权限。
 * ------------------------------------------------------------------------ */
#define CAMPUS_MQTT_OPEN_CMD             "AT+QMTOPEN=0,\"" CAMPUS_EMQX_HOST "\"," CAMPUS_EMQX_PORT_STR
#define CAMPUS_MQTT_CONN_CMD             "AT+QMTCONN=0,\"" CAMPUS_MQTT_CLIENT_ID "\",\"" CAMPUS_MQTT_USERNAME "\",\"" CAMPUS_MQTT_PASSWORD "\""
#define CAMPUS_MQTT_SUB_UPLOAD_CMD       "AT+QMTSUB=0,1,\"" CAMPUS_TOPIC_ALARM_UPLOAD "\",1"

/* 兼容旧名字：esp8266.h 里还引用着 CAMPUS_MQTT_USER_CMD，指向 QMTOPEN。
 * 那个头文件现在只提供结构体和引脚宏，不会再有人真的发这条命令。 */
#define CAMPUS_MQTT_USER_CMD             CAMPUS_MQTT_OPEN_CMD

/* ---------------------------------------------------------------------------
 * NTP 校时（Quectel 版）
 * ----------------------------------------------------------------------------
 * ESP-AT 要两步：CIPSNTPCFG 配服务器，CIPSNTPTIME? 再查。
 * Quectel 一步：AT+QNTP=1,"server",123，直接返回
 *     +QNTP: 1,"2026/11/23,21:40:00+32"
 * 所以这里两个宏内容一样，保留两个名字只是为了不动 esp8266.h 的引用。
 * ------------------------------------------------------------------------ */
#define CAMPUS_NTP_CONFIG_CMD            "AT+QNTP=1,\"ntp.aliyun.com\",123"
#define CAMPUS_NTP_GET_TIME_CMD          CAMPUS_NTP_CONFIG_CMD

#endif
