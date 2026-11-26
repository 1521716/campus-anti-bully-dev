/*==============================================================================
 * 文件名  ：User/main.c
 * 版本    ：【离线版 v1.0】基于"联网测试win"版裁剪重写
 * 芯片    ：STM32F103C8T6（64KB Flash / 20KB RAM）
 *
 * ---------------------------------------------------------------------------
 * 一、这个版本能做什么
 * ---------------------------------------------------------------------------
 *   喊关键词（或按 PB9）→ 录 10 秒声音 → 存成 WAV 文件 → 放在 TF 卡根目录。
 *   全程不需要 WiFi、不需要服务器、不需要联网对时，上电就能用。
 *
 * ---------------------------------------------------------------------------
 * 二、和原版相比，"去掉"了什么（都是为了摆脱后端）
 * ---------------------------------------------------------------------------
 *   1. ESP8266 初始化、连 WiFi、MQTT 连接/订阅/心跳/重连   —— 全部删除
 *   2. 录音上传（HTTP PUT + 透传 320KB）、告警上报、确认回执 —— 全部删除
 *   3. NTP 网络对时（Time.c 那一整套）                      —— 不再调用
 *   4. 设备绑定码（6 位数字 + OLED 显示）                   —— 全部删除
 *   5. AT 透传调试模式（按 PB5 进入 g_PassthroughMode）     —— 全部删除
 *   6. 42 种报警类型的区分                                  —— 只保留编号，用于日志
 *
 *   注意：esp8266.c / campus_mqtt.c / Alarm/alarm.c / Time.c 这些文件
 *         仍然留在 Keil 工程里参与编译，但【已经没有任何调用者】。
 *         之所以不把它们从工程里删掉，是为了避免链接错误（见文件末尾说明）。
 *
 * ---------------------------------------------------------------------------
 * 三、新增了什么
 * ---------------------------------------------------------------------------
 *   1. 本地文件命名：REC_<年月日>_<时分秒>.WAV
 *      例：REC_20261111_194012.WAV = 2026 年 11 月 11 日 19:40:12 录的那一段
 *      （时间来自"离线时钟"，见 第四部分（续）；不联网也能有日期）
 *   2. 带时间戳和标签的串口日志 Log_Printf()，形如：
 *      [   12.345][REC ] 开始录音 -> 0:/REC_20261111_194012.WAV
 *      串口助手请把编码设为 GBK/ANSI，否则中文日志会显示成乱码。
 *   3. 离线时钟：不联网也能算出年月日时分秒（详见 第四部分（续）），
 *      并支持串口手动校准，例如发送 "2026-11-11 19:40:00"
 *   4. 录音超时保护：15 秒内没写够目标字节就强制收尾，防止"永远正在录音"
 *   5. 采样率精确到 16000Hz（原版实际是 16129Hz，会在文件头注释里解释）
 *   6. 录音期间不读按键、不处理语音，避免阻塞式按键把录音打断
 *
 * ---------------------------------------------------------------------------
 * 四、引脚与接线速查
 * ---------------------------------------------------------------------------
 *   PA1        麦克风模拟输入（MAX9814 的 OUT）
 *   PA0        LED 指示灯（低电平点亮）
 *   PA9/PA10   USART1 调试串口 115200（接电脑，看日志）
 *   PB10/PB11  USART3 语音模块 9600（接 ASRPRO）
 *   PB3/PB5/PB9 三个按键（内部上拉，按下读到 0）
 *   PA4~PA7    TF 卡 SPI1（CS/SCK/MISO/MOSI）
 *============================================================================*/

/*------------------------------------------------------------------------------
 * 头文件
 * 说明：只保留离线运行必需的部分。
 *       esp8266.h / campus_mqtt.h / campus_config.h / Time.h / OLED.h
 *       这些联网或显示相关的头文件已经全部移除。
 *----------------------------------------------------------------------------*/
#include "stm32f10x.h"
#include "System/Delay.h"                 /* Delay_ms / Delay_us            */
#include "System/bsp_timer.h"             /* GENERAL_TIM_Init / App_Millis  */
#include "Hardware/Serial.h"              /* USART3：语音模块 + printf 重定向 */
#include "Hardware/usart.h"               /* USART1：调试串口配置            */
#include "Hardware/Key.h"                 /* Key_Init / Key_GetNum          */
#include "Hardware/LED.h"                 /* LED0_ON / LED0_OFF             */
#include "Hardware/tf_card.h"             /* TF 卡挂载 + FatFs(ff.h)        */
#include "Library/stm32f10x_adc.h"        /* ADC1                           */
#include "Library/stm32f10x_dma.h"        /* DMA1_Channel1                  */
#include "Library/stm32f10x_tim.h"        /* TIM3                           */
#include "Library/misc.h"                 /* NVIC 优先级分组                */
#include "User/console_cmd.h"             /* 串口命令行信箱（与中断共用）   */
#include <stdio.h>
#include <string.h>
#include <stdarg.h>                       /* Log_Printf 用的可变参数        */

/*==============================================================================
 * 第一部分：可调参数
 * 想改录音时长、采样率，只改这一块就够了。
 *============================================================================*/

/*
 * 采样率：每秒采多少个点。
 * 16000Hz 是语音的常用值：既能听清人说话，又不会让文件太大。
 * 每秒 16000 点 × 2 字节 = 32KB/秒，10 秒约 320KB，一张小卡能存几千条。
 */
#define AUDIO_SAMPLE_RATE_HZ        16000U

/*
 * DMA 缓冲区大小（单位：采样点，不是字节）。
 * 800 个点 @16000Hz = 50ms 装满一圈，半圈 25ms。
 * 也就是说主循环每 25ms 被叫醒一次去写卡。
 * 这个值越大 → 主循环越轻松，但录音中断延迟越大、占用的 RAM 越多。
 * 【注意】不要随意调大：Audio_ToWav_WriteHalf 里有个 400 点的栈数组，
 *         栈总共只有 4KB（见 startup_stm32f10x_md.s 的 Stack_Size）。
 */
#define AUDIO_DMA_BUF_SIZE          800U
#define AUDIO_DMA_HALF_SIZE         (AUDIO_DMA_BUF_SIZE / 2U)   /* 400 */

/*
 * 单次录音时长（秒）。
 * 目标字节数 = 采样率 × 秒数 × 2（每个采样点存 2 字节）。
 * 16000 × 10 × 2 = 320000 字节。
 * 录音靠"写够这么多字节"来结束，不是靠计时器（见 Wav_Stop 的注释）。
 */
#define AUDIO_RECORD_SECONDS        10U
#define AUDIO_WAV_BYTES_TARGET      (AUDIO_SAMPLE_RATE_HZ * AUDIO_RECORD_SECONDS * 2U)

/*
 * 录音超时保护（毫秒）。
 * 正常情况下 10 秒就写够了；如果 15 秒还没够，说明卡写不动了，
 * 强制结束，避免设备永远停在"正在录音"状态（那种状态下按键全哑）。
 */
#define AUDIO_RECORD_TIMEOUT_MS     15000U

/*
 * 定时器计数频率。
 * 这里不再是原版的 1MHz，而是 32000Hz —— 因为 72MHz ÷ 32000 = 2250（整除），
 * 再让定时器每 2 个计数溢出一次，就正好得到 16000Hz 的采样节拍。
 * 原版用 1MHz ÷ 16000 = 62（整数除法），减 1 得 61，
 * 实际频率 = 1e6/(61+1) = 16129Hz，比标称值快了 0.8%，
 * 导致 WAV 头写 16000 但实际按 16129 录，回放音调偏低。
 */
#define AUDIO_TIMER_TICK_HZ         32000U

/* 按键键码（对应 Key_GetNum 的返回值，见 Key.c） */
#define KEY_ID_BACKUP               1U    /* PB5：备用触发键 */
#define KEY_ID_ALARM                2U    /* PB9：主报警键   */

/* 日志缓冲区大小。一条日志最长 96 字节，超出的部分会被截断。 */
#define LOG_BUF_SIZE                96U

/* 开机计数的保存文件（放在 TF 卡根目录，内容固定 4 位数字，如 "0003"）。
 * 现在文件名改用日期了，这个文件只用于"第几次开机"的统计与日志，
 * 保留它是因为它便宜（1 个扇区）而且排错时有用。 */
#define BOOTCNT_PATH                "0:/BOOTCNT.TXT"

/* 最近一次已知时间的保存文件，内容形如 "2026-11-11 19:40:12"。
 * 用途只有一个：让下次开机不用从"编译时间"重新开始（见 第四部分（续））。 */
#define LASTTIME_PATH               "0:/LASTTIME.TXT"

/*
 * 开关：开机时是否用 LASTTIME.TXT 里记录的时间作为基准。
 *   1 = 用（默认）。好处是断电重启后时间不会倒退回编译那天；
 *       代价是设备关机多久，时间就落后多久（关机期间没人计时）。
 *   0 = 不用，每次都从编译时间开始。适合"每次烧完立刻演示"的场景。
 */
#define TIME_CONTINUE_FROM_CARD     1U

/*==============================================================================
 * 第二部分：全局变量
 *============================================================================*/

/*------------------------------------------------------------------------------
 * 下面这三个变量是【中断和主循环之间的唯一联系】。
 *
 * g_AudioHalfReady / g_AudioFullReady：DMA 中断里置 1，主循环里读并清 0。
 *   必须加 volatile，否则编译器看到"主循环里没人修改它"，
 *   会把 if (g_AudioHalfReady) 优化成常量判断，导致永远进不去。
 *
 * g_AudioAdcBuf：DMA 的目标内存，ADC 采到的原始值就往这里放。
 *   800 个 uint16_t = 1600 字节 RAM，是这个工程里最大的一块内存。
 *----------------------------------------------------------------------------*/
volatile uint8_t  g_AudioHalfReady = 0;
volatile uint8_t  g_AudioFullReady = 0;
uint16_t          g_AudioAdcBuf[AUDIO_DMA_BUF_SIZE];

/*
 * g_WavRecording：当前是否正在录音。1=正在录，0=空闲。
 *   这是全工程的"状态总开关"，App_IsRecording() 就是返回它。
 *   置 1 在 Wav_Start 末尾，清 0 在 Wav_Stop 开头。
 */
static uint8_t  g_WavRecording = 0;

/* 已经写进文件的音频字节数（不含 44 字节文件头），用来判断何时该停。 */
static uint32_t g_WavDataBytes = 0;

/* 本次录音的开始时刻与超时时刻（单位毫秒，来自 App_Millis 的开机计时） */
static uint32_t g_RecordStartMs = 0;
static uint32_t g_RecordTimeoutMs = 0;

/* FatFs 的文件对象与文件路径。同一时刻只录一个文件，所以只需一份。 */
static FIL      g_WavFile;
static char     g_WavPath[64];

/* ADC/TIM/DMA 这一套是否已经启动，避免重复初始化。 */
static uint8_t  g_AudioCaptureRunning = 0;

/* 开机编号（1..9999），从 TF 卡的 BOOTCNT.TXT 读出来再加 1。
 * 现在只用于日志（"本次开机编号 = 0003"），不再参与文件命名。 */
static uint16_t g_BootCount = 1;

/*------------------------------------------------------------------------------
 * 离线时钟的三个变量（详见 第四部分（续））
 *
 *   g_TimeBaseSec  基准时刻，单位是"自 1970-01-01 00:00:00 起过了多少秒"
 *   g_TimeBaseMs   设定这个基准时，App_Millis() 的值（毫秒）
 *   g_TimeReady    0 = 还没定过基准，任何一个读数动作都会先用编译时间兜底
 *
 * 当前时刻 = g_TimeBaseSec + (App_Millis() - g_TimeBaseMs) / 1000
 *----------------------------------------------------------------------------*/
static uint32_t g_TimeBaseSec = 0;
static uint32_t g_TimeBaseMs  = 0;
static uint8_t  g_TimeReady   = 0;

/* 时间是从哪儿来的，只用于日志里那行"（来源=xxx）" */
#define TIME_SRC_BUILD   0U     /* 编译时间 __DATE__ / __TIME__ */
#define TIME_SRC_CARD    1U     /* TF 卡上的 LASTTIME.TXT       */
#define TIME_SRC_MANUAL  2U     /* 串口手动校准                 */
static uint8_t  g_TimeSource  = TIME_SRC_BUILD;

/* 语音串口收到的一行命令（最多 19 个字符 + '\0'）。 */
static char     g_VoiceLine[20];

/*==============================================================================
 * 第三部分：函数原型声明
 * C 语言要求"用之前先声明"。这些函数都在本文件内部使用（static）。
 *============================================================================*/
static void     Log_Printf(const char *tag, const char *fmt, ...);
static uint8_t  App_TimeDue(uint32_t nowMs, uint32_t dueMs);
static uint8_t  BootCount_LoadAndIncrease(void);
static void     Time_Init(void);
static void     Time_Ensure(void);
static uint32_t Time_NowEpoch(void);
static void     Time_Format(uint32_t epoch, char *out, uint8_t compact);
static uint8_t  Time_Parse(const char *s, uint32_t *epoch);
static void     Time_SaveToCard(void);
static const char *Time_SourceName(void);
static void     Console_Poll(void);
static uint8_t  Wav_CreateNewFile(uint32_t nowMs);
static FRESULT  Wav_WriteHeader(FIL *fp, uint32_t dataBytes);
static uint8_t  Wav_Start(uint32_t nowMs);
static void     Wav_Stop(void);
static void     ADC1_CH1_Init(void);
static void     TIM3_TRGO_Init(uint32_t sampleRateHz);
static void     DMA1_Channel1_ADC1_Init(uint16_t *buf, uint16_t size);
static void     Audio_Capture_Start(void);
static void     Audio_Capture_Stop(void);
static void     Audio_ToWav_WriteHalf(uint16_t startIndex);
static uint8_t  VoiceCommand_Parse(const char *cmd, uint8_t *commandNumber);
static void     VoiceCommand_Handle(const char *cmd);
static void     VoiceCommand_Process(void);
static void     Alarm_Trigger(const char *source, uint8_t code);

/*==============================================================================
 * 第四部分：通用工具
 *============================================================================*/

/**
 * @brief  带时间戳的串口日志（【离线版新增】）
 * @param  tag  标签，4 个字符以内，如 "BOOT" "TF" "REC"
 * @param  fmt  格式化字符串，用法和 printf 一样
 * @retval 无
 *
 * 输出格式：[   12.345][REC ] 开始录音 -> 0:/REC_20261111_194012.WAV
 *         ^^^^^^^^^  ^^^^
 *          开机秒数    标签
 *
 * 为什么要自己包一层：原版直接 printf("...") ，出问题时你不知道
 * 每条日志是开机第几秒打印的，也就没法算"从触发到开始录音花了多久"。
 * 本文所有日志都带时间戳，排查时序问题非常有用。
 *
 * 注意：它依赖 App_Millis()，所以 GENERAL_TIM_Init() 必须在它之前调用。
 */
static void Log_Printf(const char *tag, const char *fmt, ...)
{
    char     buf[LOG_BUF_SIZE];
    uint32_t ms;
    int      used;
    va_list  ap;

    ms = App_Millis();                                   /* 开机后过了多少毫秒 */

    /* 先写时间戳和标签，used 返回已经写进去的字符数 */
    used = snprintf(buf, sizeof(buf), "[%5lu.%03lu][%-4s] ",
                    (unsigned long)(ms / 1000U),          /* 秒 */
                    (unsigned long)(ms % 1000U),          /* 毫秒 */
                    tag);
    if (used < 0) {
        return;
    }
    if ((uint32_t)used >= sizeof(buf)) {                  /* 被截断了，防止越界 */
        used = (int)sizeof(buf) - 1;
    }

    /* 再把用户的内容接着写在后面 */
    va_start(ap, fmt);
    vsnprintf(buf + used, sizeof(buf) - (uint32_t)used, fmt, ap);
    va_end(ap);

    printf("%s\r\n", buf);                                /* 从 USART1 发出 */
}

/**
 * @brief  判断"到点了吗"，并且能安全处理 32 位毫秒计数器的溢出
 * @param  nowMs  当前时刻（App_Millis 的读数）
 * @param  dueMs  约定的到期时刻（也是 App_Millis 的读数）
 * @retval 1 = 已经到点或超过；0 = 还没到
 *
 * 为什么不直接写 nowMs >= dueMs？
 *   App_Millis 是 uint32_t，跑到 49.7 天会归零。
 *   假设 dueMs = 4294967000（快归零时设的），归零后 nowMs 变成 100，
 *   此时 nowMs >= dueMs 会得到"假"，这个定时任务就永远不再执行了。
 *
 * 用"差值再转成有符号数"就没有这个问题：
 *   只要两次相隔不超过 24.9 天，(int32_t)(now - due) 的符号就永远正确。
 *   now=100, due=4294967000 → 差值是 392（因为无符号减法绕回来了）→ 正数 → 到点。
 */
static uint8_t App_TimeDue(uint32_t nowMs, uint32_t dueMs)
{
    return ((int32_t)(nowMs - dueMs) >= 0) ? 1U : 0U;
}

/*==============================================================================
 * 第四部分（续）：离线时钟 —— 没有网络，也要知道"现在几点"
 *
 * ---------------------------------------------------------------------------
 * 一、为什么需要它
 * ---------------------------------------------------------------------------
 *   原版的时间来自 NTP（联网对时），文件名叫 2026-05-31_19_14_29_0.wav。
 *   离线版没有网络，板子上也没装纽扣电池，一断电就不知道时间了。
 *
 *   这里的做法是"三档兜底"，开机时按优先级挑一个作为【基准时刻】：
 *
 *     ① 串口校准值   你在串口助手敲  2026-11-11 19:40:00  再回车（最准）
 *     ② TF 卡记录值  上次录音结束时把时间写进 LASTTIME.TXT，这次接着往下走
 *     ③ 编译时间     __DATE__ / __TIME__，也就是你点 Build 的那一刻（兜底）
 *
 *   定下基准之后：
 *        当前时间 = 基准时刻 + (开机到现在过了多少秒)
 *   因为 TIM4 的 1ms 节拍由 72MHz 晶振分频而来，很准，
 *   只要不断电，走时误差一天不到一秒。
 *
 * ---------------------------------------------------------------------------
 * 二、必须说清楚的局限（这一点别自欺欺人）
 * ---------------------------------------------------------------------------
 *   这套东西保证"顺序"，保证不了"绝对准确"：
 *   机器关着的时候没人计时，断电多久，时间就落后多久。
 *
 *   想要真正准的时间，只有两条路：
 *     - 外挂 DS3231 时钟模块（十块钱，自带纽扣电池，断电照走）
 *     - 用 STM32 自己的 RTC + LSE 32.768kHz 晶振 + VBAT 电池
 *
 *   所以：自己看录像、按时间顺序找文件 —— 这个方案够用；
 *         要交给学校当证据 —— 请务必加上面两种硬件之一。
 *
 * ---------------------------------------------------------------------------
 * 三、为什么自己算日历，而不用库函数
 * ---------------------------------------------------------------------------
 *   单片机上的 time.h 依赖 newlib 的时区表和一堆表驱动代码，
 *   在 Keil + microlib 环境下常常链接不到，或者一调用就占用几 KB Flash。
 *   这里用的是一个非常经典的纯整数算法（Howard Hinnant 的 days_from_civil），
 *   三十行代码，没有查表、没有浮点、不依赖任何库，而且 1970~2100 全对。
 *============================================================================*/

/**
 * @brief  把公历日期换算成"1970-01-01 起过了多少天"
 * @param  year  年（如 2026）
 * @param  month 月（1~12）
 * @param  day   日（1~31）
 * @retval 天数。1970-01-01 返回 0，2026-11-11 返回 20768
 *
 * 【它凭什么能算对】
 *   历法最麻烦的是"闰年"：四年一闰、百年不闰、四百年又闰。
 *   这个算法把日期先映射到一个"400 年为一轮"的坐标系里，
 *   400 年正好是 146097 天（整数），于是闰年规则被压缩成两个除法。
 *
 *   你不需要背它，只要知道：输入年月日，输出天数，且不受时区影响。
 */
static int32_t Time_DaysFromCivil(int year, int month, int day)
{
    int yy, era, yoe, doy, doe;

    yy  = year - ((month <= 2) ? 1 : 0);         /* 把 1、2 月算到上一年 */
    era = (yy >= 0 ? yy : yy - 399) / 400;       /* 第几个 400 年        */
    yoe = yy - era * 400;                        /* 这一轮里第几年 0~399 */
    doy = (153 * (month + ((month > 2) ? -3 : 9)) + 2) / 5 + day - 1;
    doe = yoe * 365 + yoe / 4 - yoe / 100 + doy; /* 这一轮里第几天      */

    return (int32_t)era * 146097 + (int32_t)doe - 719468;
}

/**
 * @brief  把"1970 起过了多少秒"拆回年月日时分秒
 * @param  epoch   秒数
 * @param  year    输出：年
 * @param  month   输出：月
 * @param  day     输出：日
 * @param  hour    输出：时
 * @param  minute  输出：分
 * @param  second  输出：秒
 *
 * 这是 Time_DaysFromCivil 的逆运算。时分秒部分简单：
 *   一天 86400 秒，取余数就是当天的位置，再逐级除以 3600 / 60 即可。
 */
static void Time_BreakDown(uint32_t epoch, int *year, int *month, int *day,
                           int *hour, int *minute, int *second)
{
    int32_t z, era, doe, yoe, y, doy, mp;

    *second = (int)(epoch % 60U);
    *minute = (int)((epoch / 60U) % 60U);
    *hour   = (int)((epoch / 3600U) % 24U);

    z = (int32_t)(epoch / 86400U);
    z += 719468;
    era = (z >= 0 ? z : z - 146096) / 146097;
    doe = z - era * 146097;
    yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    y   = yoe + era * 400;
    doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    mp  = (5 * doy + 2) / 153;

    *day   = (int)(doy - (153 * mp + 2) / 5 + 1);
    *month = (int)(mp + ((mp < 10) ? 3 : -9));
    *year  = (int)(y + ((*month <= 2) ? 1 : 0));
}

/**
 * @brief  用年月日时分秒算出 epoch 秒数
 */
static uint32_t Time_MakeEpoch(int y, int mo, int d, int h, int mi, int s)
{
    int32_t days = Time_DaysFromCivil(y, mo, d);
    return (uint32_t)(days * 86400) + (uint32_t)(h * 3600 + mi * 60 + s);
}

/**
 * @brief  把 "Nov" 这类英文月份缩写转成 1~12，认不出返回 0
 *
 * __DATE__ 是编译器生成的宏，形如 "Nov 11 2026" / "Nov  1 2026"，
 * 月份永远用英文三个字母，所以这里只能自己比对。
 */
static uint8_t Time_MonthFromName(const char *p)
{
    static const char *const names[12] = {
        "Jan", "Feb", "Mar", "Apr", "May", "Jun",
        "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
    };
    uint8_t i;

    for (i = 0; i < 12U; i++) {
        if ((p[0] == names[i][0]) && (p[1] == names[i][1]) && (p[2] == names[i][2])) {
            return (uint8_t)(i + 1U);
        }
    }
    return 0;
}

/**
 * @brief  用"编译时间"设定基准（兜底方案）
 *
 * __DATE__ = "Nov 11 2026"，__TIME__ = "19:23:45"。
 * 注意日期里个位数是空格补齐的（"Nov  1 2026"），所以第 4 个字符可能是空格。
 *
 * 这两个宏的值是【编译那一刻】，不是你运行的那一刻。
 * 烧完固件马上跑，误差就是几十秒；烧完放一周再跑，文件日期就差一周。
 * 这也是为什么要有"串口校准"和"LASTTIME 续接"这两个更好的来源。
 */
static void Time_UseBuildTime(void)
{
    const char *d = __DATE__;
    const char *t = __TIME__;
    int y, mo, dd, hh, mi, ss;

    y  = (d[7] - '0') * 1000 + (d[8] - '0') * 100 + (d[9] - '0') * 10 + (d[10] - '0');
    mo = (int)Time_MonthFromName(d);
    dd = ((d[4] == ' ') ? 0 : (d[4] - '0')) * 10 + (d[5] - '0');
    hh = (t[0] - '0') * 10 + (t[1] - '0');
    mi = (t[3] - '0') * 10 + (t[4] - '0');
    ss = (t[6] - '0') * 10 + (t[7] - '0');

    if (mo == 0) {                       /* 解析失败也不许崩，退到一个合理值 */
        mo = 1;
        dd = 1;
    }

    g_TimeBaseSec = Time_MakeEpoch(y, mo, dd, hh, mi, ss);
    g_TimeBaseMs  = App_Millis();        /* 记下"这一刻的秒表读数" */
    g_TimeReady   = 1U;
    g_TimeSource  = TIME_SRC_BUILD;
}

/**
 * @brief  保证基准已经设过（第一次调用时用编译时间兜底）
 *
 * 为什么需要它：FatFs 在 f_mount / f_open 时就会调用 get_fattime()，
 * 那时候 main() 可能还没走到 Time_Init()。没有兜底就会读到 1970 年，
 * 文件时间变成 1980-01-01，资源管理器里看着像坏了。
 */
static void Time_Ensure(void)
{
    if (g_TimeReady == 0U) {
        Time_UseBuildTime();
    }
}

/**
 * @brief  取当前时刻（epoch 秒）
 *
 * 这个函数会被 get_fattime()、文件名生成、日志等多处调用，
 * 它只做加法，非常便宜（几个时钟周期），可以随便调。
 */
static uint32_t Time_NowEpoch(void)
{
    Time_Ensure();
    return g_TimeBaseSec + ((App_Millis() - g_TimeBaseMs) / 1000U);
}

/**
 * @brief  把 epoch 秒格式化成字符串
 * @param  epoch    时刻
 * @param  out      输出缓冲区，至少 20 字节
 * @param  compact  1 = "20261111_194012"（用于文件名）
 *                  0 = "2026-11-11 19:40:12"（用于日志 / 存档）
 */
static void Time_Format(uint32_t epoch, char *out, uint8_t compact)
{
    int y, mo, d, hh, mi, ss;

    Time_BreakDown(epoch, &y, &mo, &d, &hh, &mi, &ss);

    if (compact != 0U) {
        (void)sprintf(out, "%04d%02d%02d_%02d%02d%02d", y, mo, d, hh, mi, ss);
    } else {
        (void)sprintf(out, "%04d-%02d-%02d %02d:%02d:%02d", y, mo, d, hh, mi, ss);
    }
}

/**
 * @brief  从一串文字里解析出年月日时分秒
 * @param  s      输入字符串，如 "2026-11-11 19:40:12"
 * @param  epoch  输出：解析成功时写入 epoch 秒
 * @retval 1 = 解析成功；0 = 格式不对或数值越界
 *
 * 设计得很宽松：
 *   - 前面有别的字符会自动跳过（你敲 "TIME 2026-11-11 19:40:12" 也行）
 *   - 分隔符随便是什么（- / . 空格 : 都可以），只要求"数字 分隔符 数字..."
 *   - 但必须正好 6 个数字段，顺序是 年 月 日 时 分 秒
 *
 * 之所以不用 sscanf：Keil + microlib 下 sscanf 的格式支持和浮点一样容易出坑，
 * 而这段逻辑只有二十行，自己写反而更可控、更省 Flash。
 */
static uint8_t Time_Parse(const char *s, uint32_t *epoch)
{
    int v[6];
    int n = 0;

    if (s == NULL) {
        return 0;
    }

    /* 跳过开头的非数字（允许 "TIME " 之类的前缀） */
    while ((*s != '\0') && ((*s < '0') || (*s > '9'))) {
        s++;
    }
    if (*s == '\0') {
        return 0;
    }

    while (n < 6) {
        int val = 0;
        int digits = 0;

        while ((*s >= '0') && (*s <= '9')) {
            val = val * 10 + (int)(*s - '0');
            s++;
            digits++;
            if (digits > 4) {            /* 不可能有 5 位以上的字段 */
                return 0;
            }
        }
        if (digits == 0) {
            return 0;
        }
        v[n] = val;
        n++;

        if (n >= 6) {
            break;
        }

        /* 跳过分隔符（可以是一个或多个非数字字符） */
        while ((*s != '\0') && ((*s < '0') || (*s > '9'))) {
            s++;
        }
        if (*s == '\0') {
            return 0;                    /* 数字段不够 6 个 */
        }
    }

    if ((v[0] < 2000) || (v[0] > 2099)) { return 0; }   /* 年 */
    if ((v[1] < 1) || (v[1] > 12))      { return 0; }   /* 月 */
    if ((v[2] < 1) || (v[2] > 31))      { return 0; }   /* 日 */
    if ((v[3] > 23) || (v[4] > 59) || (v[5] > 59)) { return 0; }

    *epoch = Time_MakeEpoch(v[0], v[1], v[2], v[3], v[4], v[5]);
    return 1;
}

/**
 * @brief  尝试用 TF 卡上的 LASTTIME.TXT 续接时间
 * @retval 1 = 用上了卡里的时间；0 = 没有文件 / 内容无效 / 比编译时间还早
 *
 * 存在的意义：烧完固件放两天再开机，"编译时间"就落后两天了。
 * 而卡里记着"上次录音结束时是几点"，至少比编译时间更接近现实。
 *
 * 注意一个刻意的判断：卡里的时间如果【早于】编译时间，就忽略它。
 * 因为那说明这张卡是旧的（换了固件、换了板子），
 * 沿用旧时间会让新录的文件排到老文件前面去，看着更乱。
 */
static uint8_t Time_LoadFromCard(void)
{
#if (TIME_CONTINUE_FROM_CARD == 0U)
    return 0;
#else
    FIL      f;
    UINT     br = 0;
    char     buf[24];
    uint32_t saved;

    if (TF_Card_Mount() != FR_OK) {
        return 0;                        /* 卡没挂上，那就只能用编译时间了 */
    }
    if (f_open(&f, LASTTIME_PATH, FA_READ) != FR_OK) {
        return 0;                        /* 第一次开机没有这个文件，很正常 */
    }

    (void)memset(buf, 0, sizeof(buf));
    (void)f_read(&f, buf, (UINT)(sizeof(buf) - 1U), &br);
    (void)f_close(&f);

    if (br == 0U) {
        return 0;
    }
    if (!Time_Parse(buf, &saved)) {
        return 0;
    }
    if (saved <= g_TimeBaseSec) {        /* 比编译时间还早，视为旧数据 */
        return 0;
    }

    g_TimeBaseSec = saved;
    g_TimeBaseMs  = App_Millis();
    g_TimeReady   = 1U;
    g_TimeSource  = TIME_SRC_CARD;
    return 1;
#endif
}

/**
 * @brief  把当前时间写进 LASTTIME.TXT（不会影响正在录的 WAV）
 *
 * 什么时候调用：每次录音收尾时（Wav_Stop 里）。
 * 为什么不每次都写：TF 卡的擦写寿命有限，而且没必要——
 *   断电最多丢"最后这一段录音"的十几秒，下次开机补回来的误差也就这么多。
 */
static void Time_SaveToCard(void)
{
#if (TIME_CONTINUE_FROM_CARD == 0U)
    return;                              /* 宏关掉就完全不碰这个文件 */
#else
    FIL  f;
    UINT bw = 0;
    char buf[24];

    if (TF_Card_Mount() != FR_OK) {
        return;                          /* 卡没挂上就什么也不做，反正不影响录音 */
    }
    if (f_open(&f, LASTTIME_PATH, FA_CREATE_ALWAYS | FA_WRITE) != FR_OK) {
        return;
    }

    Time_Format(Time_NowEpoch(), buf, 0);
    (void)f_write(&f, buf, (UINT)strlen(buf), &bw);
    (void)f_sync(&f);                    /* 立刻落盘，防止马上断电 */
    (void)f_close(&f);
#endif
}

/**
 * @brief  返回时间来源的中文名字，只给日志用
 */
static const char *Time_SourceName(void)
{
    switch (g_TimeSource) {
        case TIME_SRC_CARD:   return "TF卡记录";
        case TIME_SRC_MANUAL: return "串口校准";
        default:              return "编译时间";
    }
}

/**
 * @brief  开机时确定时间基准，并打印一行日志
 *
 * 调用时机很关键：必须在 TF 卡挂载成功【之后】，
 * 因为要用卡里的 LASTTIME.TXT；但又必须在第一次录音【之前】。
 * 所以放 main() 里 TF 卡初始化那块后面。
 */
static void Time_Init(void)
{
    char buf[24];

    Time_Ensure();                       /* ① 先有编译时间兜底，保证永远不是 0 */
    (void)Time_LoadFromCard();           /* ② 卡上有更晚的记录就换成它      */
    Time_Format(Time_NowEpoch(), buf, 0);
    Log_Printf("TIME", "当前时间 %s（来源=%s）", buf, Time_SourceName());
}

/**
 * @brief  FatFs 需要的"取当前时间"接口（ff.h 里已声明）
 * @retval 打包成 32 位的 FAT 时间戳
 *
 * 【这是资源管理器里那个"修改日期"的真正来源】
 *   之前 ffconf.h 里 FF_FS_NORTC = 1，意思是"没有 RTC，全部用固定值"，
 *   那个固定值就是 2020-01-01 00:00 —— 你在电脑上看到的 2020/1/1 就是它。
 *   现在把 FF_FS_NORTC 改成 0，FatFs 就会来调用这个函数。
 *
 * FAT 的时间格式是老古董，32 位里塞了六个字段：
 *   bit 31~25  年（从 1980 起算，所以只能表示 1980~2107）
 *   bit 24~21  月（1~12）
 *   bit 20~16  日（1~31）
 *   bit 15~11  时（0~23）
 *   bit 10~5   分（0~59）
 *   bit 4~0    秒 ÷ 2（只能表示偶数秒，这是 FAT 的历史限制）
 */
DWORD get_fattime(void)
{
    int y, mo, d, hh, mi, ss;

    Time_BreakDown(Time_NowEpoch(), &y, &mo, &d, &hh, &mi, &ss);

    if (y < 1980) { y = 1980; }          /* FAT 起点，超出范围就夹住 */
    if (y > 2107) { y = 2107; }

    return ((DWORD)(y - 1980) << 25)
         | ((DWORD)mo << 21)
         | ((DWORD)d  << 16)
         | ((DWORD)hh << 11)
         | ((DWORD)mi << 5)
         | ((DWORD)(ss / 2));
}

/**
 * @brief  处理串口命令行（校准时间用）
 *
 * 【为什么要走"中断攒行 + 主循环解析"这条路】
 *   串口是一个字节一个字节来的，中断里只能做"把字节放进缓冲区"这种微秒级的事。
 *   解析字符串、算日期、打印回复都要几百微秒到几毫秒，
 *   放进中断会把别的中断（尤其是 25ms 一次的 DMA 音频中断）拖住。
 *   所以中断只负责攒行并置 g_ConsoleReady，真正的解析放这里。
 *   ——和 DMA 那两个标志（g_AudioHalfReady）是同一个套路。
 *
 * 【怎么用】（串口助手 115200，编码 GBK，勾选"加回车换行"）
 *   敲 2026-11-11 19:40:00  回车  → 校准时间
 *   敲 TIME?                 回车  → 查看当前时间
 *   其它内容                      → 提示格式
 */
static void Console_Poll(void)
{
    char     line[CONSOLE_LINE_MAX];
    uint8_t  i;
    uint32_t newEpoch;
    char     buf[24];

    if (g_ConsoleReady == 0U) {
        return;                          /* 绝大多数时候都从这里返回 */
    }

    /* ① 先把这一行复制到本地，再清标志 ——
     *    清完标志，中断就敢继续往信箱里放下一行了。 */
    for (i = 0; (i < (CONSOLE_LINE_MAX - 1U)) && (g_ConsoleLine[i] != '\0'); i++) {
        line[i] = g_ConsoleLine[i];
    }
    line[i] = '\0';

    g_ConsoleLen   = 0;
    g_ConsoleReady = 0;

    /* ② 你敲的回车本身会被回显，这里补一个换行，输出才不会连在一起 */
    printf("\r\n");

    /* ③ 查询命令 */
    if (strcmp(line, "TIME?") == 0) {
        Time_Format(Time_NowEpoch(), buf, 0);
        printf("now = %s (src=%s)\r\n", buf, Time_SourceName());
        return;
    }

    /* ④ 校准命令：任何能解析出 6 个数字段的字符串都算 */
    if (Time_Parse(line, &newEpoch)) {
        g_TimeBaseSec = newEpoch;
        g_TimeBaseMs  = App_Millis();
        g_TimeReady   = 1U;
        g_TimeSource  = TIME_SRC_MANUAL;

        Time_Format(newEpoch, buf, 0);
        printf("time set = %s\r\n", buf);

        Time_SaveToCard();               /* 顺便写进卡，下次开机接着用 */
        return;
    }

    /* ⑤ 都认不出，给个提示 */
    printf("unknown. type \"2026-11-11 19:40:00\" to set, \"TIME?\" to read\r\n");
}

/*==============================================================================
 * 第五部分：文件命名与开机统计
 *
 * 原版用 NTP 网络时间命名（2026-05-31_19_14_29_0.wav），
 * 离线版用"离线时钟"（第四部分（续））算出的日期命名：
 *
 *     REC_20261111_194012.WAV
 *         ^^^^^^^^ ^^^^^^
 *           年 月 日 时 分 秒
 *
 * 这里只剩两件小事：维护开机次数（只用于日志）、按时间创建文件。
 *============================================================================*/

/**
 * @brief  读取开机编号、加 1、再写回 TF 卡
 * @retval 1 = 读写成功；0 = 写回失败（但 g_BootCount 仍然有效）
 *
 * 记录"这是第几次开机"，纯属诊断信息：串口日志里会打一行，
 * 你一看就知道板子有没有被反复复位（比如电源不稳、程序跑飞）。
 *
 * 它以前还负责给文件命名（REC_0003_000045.WAV），
 * 现在文件名改用日期了（REC_20261111_194012.WAV），
 * 所以这个计数器只剩下"统计与排错"这一个用途。
 *
 * 文件内容就是 4 个 ASCII 数字，例如 "0003"。用最朴素的格式，
 * 是为了你在电脑上直接双击就能看懂，不需要任何工具。
 */
static uint8_t BootCount_LoadAndIncrease(void)
{
    FIL     f;
    FRESULT fr;
    UINT    br = 0;
    char    buf[8];
    uint16_t value = 0;
    uint8_t i;

    g_BootCount = 1;                      /* 兜底值：读不到就当第 1 次开机 */

    /* --- 第一步：尝试读取上次的编号 --- */
    fr = f_open(&f, BOOTCNT_PATH, FA_READ);
    if (fr == FR_OK) {
        if ((f_read(&f, buf, 4, &br) == FR_OK) && (br == 4)) {
            for (i = 0; i < 4U; i++) {
                if ((buf[i] < '0') || (buf[i] > '9')) {
                    value = 0;            /* 内容被改坏了，当作没读过 */
                    break;
                }
                value = (uint16_t)(value * 10U) + (uint16_t)(buf[i] - '0');
            }
        }
        (void)f_close(&f);
    } else {
        Log_Printf("TF", "未找到 %s（首次运行，属正常现象）", BOOTCNT_PATH);
    }

    /* --- 第二步：加 1，并保证落在 0001~9999 之间 --- */
    value++;
    if (value > 9999U) {
        value = 1U;                       /* 计数用完了就从头开始 */
    }

    /* --- 第三步：写回 --- */
    fr = f_open(&f, BOOTCNT_PATH, FA_CREATE_ALWAYS | FA_WRITE);
    if (fr != FR_OK) {
        g_BootCount = value;              /* 写不进去也让本次能正常命名 */
        return 0;
    }

    (void)snprintf(buf, sizeof(buf), "%04u", (unsigned)value);
    (void)f_write(&f, buf, 4, &br);
    (void)f_sync(&f);                     /* 立刻落盘，防止马上断电丢内容 */
    (void)f_close(&f);

    g_BootCount = value;
    return 1;
}

/**
 * @brief  用当前时间生成 WAV 文件名，并创建它
 * @param  nowMs  【保留但已不使用】触发时刻。
 *                文件名现在直接用真实时间，"开机第几秒"已经不需要了，
 *                参数留着只是为了不改 Wav_Start 的调用形式。
 * @retval 1 = 文件已创建；0 = 失败
 *
 * 命名规则：0:/REC_<年月日>_<时分秒>.WAV
 *   例：REC_20261111_194012.WAV
 *
 * 为什么把年月日放在前面：
 *   文件名按字典序排，就等于按时间排。你在电脑上点一下"名称"列，
 *   几千个文件自然就按录制顺序排好了，不用看"修改日期"那一列。
 *
 * 关于 bump 这个变量：
 *   正常情况下两次触发至少隔 10 秒，不可能撞名。
 *   但如果时间被重新校准（或者换了一张卡、卡上有旧文件），仍可能撞上。
 *   所以从 0 开始试，一旦发现"文件已存在"（FR_EXIST），
 *   就把时间 +1 秒再试，最多试 10 次。
 *   这样既不需要延时，也绝不会覆盖已有的录音。
 */
static uint8_t Wav_CreateNewFile(uint32_t nowMs)
{
    FRESULT  fr = FR_DISK_ERR;
    uint8_t  bump;
    char     stamp[20];
    uint32_t epoch;

    (void)nowMs;                          /* 见函数说明：这个参数已不再使用 */

    for (bump = 0; bump < 10U; bump++) {
        epoch = Time_NowEpoch() + (uint32_t)bump;
        Time_Format(epoch, stamp, 1U);    /* 例："20261111_194012" */

        (void)snprintf(g_WavPath, sizeof(g_WavPath),
                       "0:/REC_%s.WAV", stamp);

        /* FA_CREATE_NEW：文件已存在就报错，绝不覆盖老录音 */
        fr = f_open(&g_WavFile, g_WavPath, FA_CREATE_NEW | FA_WRITE);
        if (fr == FR_OK) {
            return 1;
        }
        if (fr != FR_EXIST) {
            break;                        /* 不是重名，是别的错误（卡坏了等）*/
        }
        Log_Printf("REC", "文件名已存在，换一个：%s", g_WavPath);
    }

    Log_Printf("REC", "创建文件失败 fr=%d", (int)fr);
    return 0;
}

/*==============================================================================
 * 第六部分：WAV 文件格式
 *============================================================================*/

/**
 * @brief  写入/回填 WAV 文件的 44 字节文件头
 * @param  fp         已打开的文件
 * @param  dataBytes  音频数据的真实字节数（刚开始录音时传 0）
 * @retval FR_OK 成功，其它值失败
 *
 * WAV 格式规定：文件最前面 44 字节是一张"表格"，写明采样率、
 * 声道数、位深、数据有多长。播放器靠这张表才知道怎么解读后面的数据。
 *
 * 麻烦在于：录音开始前我们并不知道最终会有多长。
 * 解决办法是"先占座、后补名"：
 *   1) 录音开始时先写一个"长度 = 0"的假头；
 *   2) 把读写指针移开（f_lseek 到第 44 字节），数据往后写；
 *   3) 录音结束时重新调用本函数，f_lseek 回到 0，把真长度覆盖上去。
 *
 * 这里所有多字节数字都是【小端】——低位字节放前面，因为 WAV 是
 * 微软定的格式，天生小端。所以只能一个字节一个字节手动拆开填。
 */
static FRESULT Wav_WriteHeader(FIL *fp, uint32_t dataBytes)
{
    uint8_t  hdr[44];
    uint32_t riffSize;
    uint32_t byteRate;
    uint16_t blockAlign;
    UINT     bw;
    FRESULT  fr;

    riffSize   = dataBytes + 36U;                       /* RIFF 段 = 数据 + 36 */
    byteRate   = AUDIO_SAMPLE_RATE_HZ * 2U;             /* 16000 × 2 = 32000  */
    blockAlign = 2U;                                    /* 单声道 16 位 = 2   */

    /* ---- 0~3：文件标识 "RIFF" ---- */
    hdr[0] = 'R'; hdr[1] = 'I'; hdr[2] = 'F'; hdr[3] = 'F';

    /* ---- 4~7：RIFF 段长度（从第 8 字节算起的总字节数）---- */
    hdr[4] = (uint8_t)riffSize;
    hdr[5] = (uint8_t)(riffSize >> 8);
    hdr[6] = (uint8_t)(riffSize >> 16);
    hdr[7] = (uint8_t)(riffSize >> 24);

    /* ---- 8~11：文件类型 "WAVE" ---- */
    hdr[8] = 'W'; hdr[9] = 'A'; hdr[10] = 'V'; hdr[11] = 'E';

    /* ---- 12~15：格式块标识 "fmt "（注意最后是个空格）---- */
    hdr[12] = 'f'; hdr[13] = 'm'; hdr[14] = 't'; hdr[15] = ' ';

    /* ---- 16~19：格式块长度，固定 16 ---- */
    hdr[16] = 16; hdr[17] = 0; hdr[18] = 0; hdr[19] = 0;

    /* ---- 20~21：编码方式，1 = PCM 无压缩 ---- */
    hdr[20] = 1; hdr[21] = 0;

    /* ---- 22~23：声道数，1 = 单声道 ---- */
    hdr[22] = 1; hdr[23] = 0;

    /* ---- 24~27：采样率 16000 ---- */
    hdr[24] = (uint8_t)AUDIO_SAMPLE_RATE_HZ;
    hdr[25] = (uint8_t)(AUDIO_SAMPLE_RATE_HZ >> 8);
    hdr[26] = (uint8_t)(AUDIO_SAMPLE_RATE_HZ >> 16);
    hdr[27] = (uint8_t)(AUDIO_SAMPLE_RATE_HZ >> 24);

    /* ---- 28~31：每秒字节数 = 采样率 × 2 ---- */
    hdr[28] = (uint8_t)byteRate;
    hdr[29] = (uint8_t)(byteRate >> 8);
    hdr[30] = (uint8_t)(byteRate >> 16);
    hdr[31] = (uint8_t)(byteRate >> 24);

    /* ---- 32~33：每个采样点的字节数（单声道 16 位 = 2）---- */
    hdr[32] = (uint8_t)blockAlign;
    hdr[33] = (uint8_t)(blockAlign >> 8);

    /* ---- 34~35：位深 16 位 ---- */
    hdr[34] = 16; hdr[35] = 0;

    /* ---- 36~39：数据块标识 "data" ---- */
    hdr[36] = 'd'; hdr[37] = 'a'; hdr[38] = 't'; hdr[39] = 'a';

    /* ---- 40~43：音频数据的真实字节数 ---- */
    hdr[40] = (uint8_t)dataBytes;
    hdr[41] = (uint8_t)(dataBytes >> 8);
    hdr[42] = (uint8_t)(dataBytes >> 16);
    hdr[43] = (uint8_t)(dataBytes >> 24);

    /* 把读写指针移回文件开头（不是删除文件，只是移动"笔尖"） */
    fr = f_lseek(fp, 0);
    if (fr != FR_OK) {
        Log_Printf("REC", "文件头定位失败 fr=%d", (int)fr);
        return fr;
    }

    fr = f_write(fp, hdr, sizeof(hdr), &bw);
    if ((fr != FR_OK) || (bw != sizeof(hdr))) {
        Log_Printf("REC", "文件头写入失败 fr=%d bw=%u", (int)fr, (unsigned)bw);
        return (fr != FR_OK) ? fr : FR_DISK_ERR;
    }

    return FR_OK;
}

/*==============================================================================
 * 第七部分：录音的启动与结束
 *============================================================================*/

/**
 * @brief  开始一次录音
 * @param  nowMs  触发时刻，用于生成文件名
 * @retval 1 = 已开始；0 = 失败（卡没插、卡没格式化、文件建不出来…）
 *
 * 这个函数做四件事，顺序不能乱：
 *   1. 挂载 TF 卡        —— 文件系统都没挂上，后面全白搭
 *   2. 建文件 + 写假文件头 —— 先占好 44 字节的位置
 *   3. 把指针移到第 44 字节 —— 之后的数据都从这里往后写
 *   4. 启动 ADC/TIM/DMA   —— 最后才让"传送带"转起来
 *
 * 为什么第 4 步放最后？
 *   和 Audio_Capture_Start 里的顺序是同一个道理：下游准备好，再开上游。
 *   如果先开定时器，ADC 和 DMA 还没配好，前几个触发就丢了，
 *   录出来的开头会缺一小段。
 */
static uint8_t Wav_Start(uint32_t nowMs)
{
    FRESULT fr;

    if (g_WavRecording) {                       /* 防重入：已经在录就忽略 */
        Log_Printf("REC", "忽略：已经在录音中");
        return 0;
    }

    Log_Printf("REC", "准备录音…");

    /* --- 1. 挂载 TF 卡 --- */
    fr = TF_Card_Mount();
    if (fr != FR_OK) {
        Log_Printf("REC", "TF卡挂载失败 fr=%d（查是否插卡、是否FAT32）", (int)fr);
        return 0;
    }

    /* --- 2. 建文件，并写入"长度=0"的假文件头 --- */
    if (!Wav_CreateNewFile(nowMs)) {
        return 0;
    }

    fr = Wav_WriteHeader(&g_WavFile, 0);
    if (fr != FR_OK) {
        (void)f_close(&g_WavFile);
        return 0;
    }

    /* --- 3. 把读写指针移到数据区起点（第 44 字节）--- */
    fr = f_lseek(&g_WavFile, 44);
    if (fr != FR_OK) {
        Log_Printf("REC", "定位到数据区失败 fr=%d", (int)fr);
        (void)f_close(&g_WavFile);
        return 0;
    }

    /* --- 4. 进入录音状态，启动采集 --- */
    g_WavDataBytes    = 0;
    g_WavRecording    = 1;                     /* 状态置 1，主循环开始写卡 */
    g_RecordStartMs   = nowMs;
    g_RecordTimeoutMs = nowMs + AUDIO_RECORD_TIMEOUT_MS;

    Audio_Capture_Start();                     /* TIM3 + ADC1 + DMA1 一起开 */

    Log_Printf("REC", "开始录音 -> %s", g_WavPath);
    return 1;
}

/**
 * @brief  结束录音并收尾
 * @retval 无
 *
 * 这个函数在整个工程里【只有两个调用点】，都在 Audio_ToWav_WriteHalf 里面：
 *   - 写够了目标字节数  → 正常结束
 *   - 写卡出错          → 异常结束
 * 另外主循环还有一个"超时保护"会调用它（离线版新增）。
 *
 * 也就是说：录音不是靠计时器停的，而是靠"已经写了多少字节"来停的。
 * 这一点很重要——如果写卡这个动作被卡住，字节数就永远不涨，
 * 录音也就永远不会结束（原版在透传模式下就踩过这个坑）。
 *
 * 收尾的五件事：
 *   1. 清录音标志（先清，避免收尾过程中的中断再进来）
 *   2. 停掉 TIM3/ADC/DMA
 *   3. 用真实长度重写 44 字节文件头
 *   4. f_sync 落盘 + f_close 关文件
 *   5. 灭灯 + 打印统计
 */
static void Wav_Stop(void)
{
    FRESULT  fr;
    uint32_t duration10;                       /* 时长 ×10，用于打印 x.x 秒 */
    uint32_t elapsedMs;                        /* 从触发到结束实际花了多久 */

    if (!g_WavRecording) {
        return;
    }

    g_WavRecording = 0;                        /* ① 先清标志 */
    Audio_Capture_Stop();                      /* ② 停采集  */

    fr = Wav_WriteHeader(&g_WavFile, g_WavDataBytes);   /* ③ 回填真实长度 */
    (void)f_sync(&g_WavFile);                  /* ④ 落盘，防断电丢数据 */
    (void)f_close(&g_WavFile);

    /* ④b 把"现在几点"记进 LASTTIME.TXT。
     *     下次开机时若发现它比编译时间还新，就用它接着往下走，
     *     这样文件名不会因为重新烧录而倒退回"编译那天"。 */
    Time_SaveToCard();

    /* ⑤ 打印统计：字节数 + 音频时长 + 实际耗时 + 路径 */
    duration10 = (g_WavDataBytes * 10U) / (AUDIO_SAMPLE_RATE_HZ * 2U);
    elapsedMs  = App_Millis() - g_RecordStartMs;
    Log_Printf("REC", "录音结束 %lu 字节 / %lu.%lu 秒（耗时 %lu ms）-> %s",
               (unsigned long)g_WavDataBytes,
               (unsigned long)(duration10 / 10U),
               (unsigned long)(duration10 % 10U),
               (unsigned long)elapsedMs,
               g_WavPath);

    if (fr != FR_OK) {
        Log_Printf("REC", "警告：文件头回填失败 fr=%d，文件可能无法播放", (int)fr);
    }

    LED0_OFF();
}

/*==============================================================================
 * 第八部分：ADC + TIM3 + DMA —— 把声音变成数字
 *
 * 三级流水线，全部由硬件自动完成，CPU 不参与搬运：
 *
 *   TIM3（节拍器）──每秒 16000 次──> ADC1（采样）──> DMA1（搬到内存）
 *
 * 为什么要这么搭？
 *   16000 次/秒 = 每 62.5 微秒一次。如果让 CPU 手动读 ADC 再存数组，
 *   光中断开销就占满了，什么也干不了。用定时器触发 + DMA 搬运，
 *   CPU 只在"攒够半块"时被打扰一次（每秒 40 次），轻松得多。
 *============================================================================*/

/**
 * @brief  配置 PA1 为模拟输入，ADC1 由 TIM3 的 TRGO 信号触发
 * @retval 无
 *
 * 关键参数解释：
 *   ADC_ExternalTrigConv_T3_TRGO —— 外部触发源选 TIM3 的 TRGO。
 *        这意味着 ADC 自己不主动采样，完全听定时器的指挥。
 *   ADC_ContinuousConvMode = DISABLE —— 每次触发只转换 1 个点，
 *        不是连续疯狂采样。节奏由 TIM3 控制。
 *   ADC_SampleTime_239Cycles5 —— 采样时间取最长，因为麦克风输出阻抗较高，
 *        采久一点电压更稳。239.5+12.5=252 个 ADC 周期 ≈ 21 微秒，
 *        小于 62.5 微秒 的采样间隔，来得及。
 */
static void ADC1_CH1_Init(void)
{
    GPIO_InitTypeDef GPIO_InitStructure;
    ADC_InitTypeDef  ADC_InitStructure;

    RCC_ADCCLKConfig(RCC_PCLK2_Div6);        /* ADC 时钟 = 72MHz/6 = 12MHz */
    RCC_APB2PeriphClockCmd(RCC_APB2Periph_GPIOA | RCC_APB2Periph_ADC1, ENABLE);

    /* PA1 配成模拟输入（AIN）：不带上拉下拉，直接进 ADC */
    GPIO_InitStructure.GPIO_Mode  = GPIO_Mode_AIN;
    GPIO_InitStructure.GPIO_Pin   = GPIO_Pin_1;
    GPIO_InitStructure.GPIO_Speed = GPIO_Speed_50MHz;
    GPIO_Init(GPIOA, &GPIO_InitStructure);

    ADC_DeInit(ADC1);

    ADC_InitStructure.ADC_Mode               = ADC_Mode_Independent;  /* 单独工作 */
    ADC_InitStructure.ADC_ScanConvMode       = DISABLE;               /* 只扫 1 个通道 */
    ADC_InitStructure.ADC_ContinuousConvMode = DISABLE;               /* 单次转换 */
    ADC_InitStructure.ADC_ExternalTrigConv   = ADC_ExternalTrigConv_T3_TRGO;
    ADC_InitStructure.ADC_DataAlign          = ADC_DataAlign_Right;   /* 右对齐，直接读就是 0~4095 */
    ADC_InitStructure.ADC_NbrOfChannel       = 1;
    ADC_Init(ADC1, &ADC_InitStructure);

    /* 规则通道 1 = 通道 1（PA1），采样时间 239.5 周期 */
    ADC_RegularChannelConfig(ADC1, ADC_Channel_1, 1, ADC_SampleTime_239Cycles5);

    ADC_DMACmd(ADC1, ENABLE);                /* 允许 ADC 向 DMA 发请求 */
    ADC_ExternalTrigConvCmd(ADC1, ENABLE);   /* 允许外部触发（TIM3）*/
    ADC_Cmd(ADC1, ENABLE);

    /* ADC 上电后必须做一次自校准，否则读数会有固定偏差 */
    Delay_ms(2);
    ADC_ResetCalibration(ADC1);
    while (ADC_GetResetCalibrationStatus(ADC1));
    ADC_StartCalibration(ADC1);
    while (ADC_GetCalibrationStatus(ADC1));
}

/**
 * @brief  配置 TIM3，让它每 1/16000 秒产生一次更新事件，并输出到 TRGO
 * @param  sampleRateHz  目标采样率（本工程固定 16000）
 * @retval 无
 *
 * 【离线版改动】原版这里是这样算的：
 *     timerClockHz = 1000000;                          // 先把定时器降到 1MHz
 *     prescaler = 72 - 1 = 71;                         // 72MHz / 72 = 1MHz
 *     period    = (1000000 / 16000) - 1 = 62 - 1 = 61; // 整数除法丢了 0.5
 *   实际频率 = 1e6 / (61+1) = 16129Hz，比 16000 快了 0.8%。
 *   结果：WAV 头写 16000，实际按 16129 录 → 回放音调偏低、时长偏短。
 *
 * 现在改成：
 *     定时器计数频率 32000Hz（72e6 / 2250 = 32000，整除，没有误差）
 *     每 2 个计数溢出一次（period = 1）
 *     → 32000 / 2 = 16000Hz，精确命中。
 *
 * 顺带复习那个 -1：定时器是"数到 period 就归零"，数 N 次要填 N-1。
 */
static void TIM3_TRGO_Init(uint32_t sampleRateHz)
{
    uint32_t timerClockHz;
    uint16_t prescaler;
    uint16_t period;
    TIM_TimeBaseInitTypeDef TIM_TimeBaseStructure;

    RCC_APB1PeriphClockCmd(RCC_APB1Periph_TIM3, ENABLE);

    timerClockHz = AUDIO_TIMER_TICK_HZ;                     /* 32000 */
    prescaler = (uint16_t)(SystemCoreClock / timerClockHz) - 1U;  /* 72e6/32000-1 = 2249 */
    period    = (uint16_t)((timerClockHz / sampleRateHz) - 1U);   /* 32000/16000-1 = 1  */

    TIM_TimeBaseStructure.TIM_ClockDivision     = TIM_CKD_DIV1;
    TIM_TimeBaseStructure.TIM_CounterMode       = TIM_CounterMode_Up;
    TIM_TimeBaseStructure.TIM_Prescaler         = prescaler;
    TIM_TimeBaseStructure.TIM_Period            = period;
    TIM_TimeBaseStructure.TIM_RepetitionCounter = 0;
    TIM_TimeBaseInit(TIM3, &TIM_TimeBaseStructure);

    /* 把"更新事件"接到 TRGO 引脚上，ADC 就是靠这根内部信号触发的 */
    TIM_SelectOutputTrigger(TIM3, TIM_TRGOSource_Update);

    TIM_Cmd(TIM3, ENABLE);
}

/**
 * @brief  配置 DMA1 通道 1，把 ADC 的转换结果自动搬进内存数组
 * @param  buf   目标数组（本工程是 g_AudioAdcBuf）
 * @param  size  数组长度（800）
 * @retval 无
 *
 * 五个必须理解的点：
 *   DMA_PeripheralBaseAddr = &ADC1->DR  —— 数据源是 ADC 的数据寄存器。
 *        每转换完一个点，新结果就刷新到 ADC1->DR 这个地址上。
 *   DMA_MemoryBaseAddr = buf            —— 数据要搬到哪里。
 *   DMA_DIR = PeripheralSRC             —— 方向：从外设读到内存。
 *   DMA_Mode = Circular                 —— 循环模式：搬满 800 个后自动回到开头，
 *        永远不停。录音能一直进行就靠它。
 *   DMA_ITConfig(HT/TC)                 —— 半满(400)和全满(800)各产生一次中断。
 *        只有全满中断不够用：DMA 满了会立刻回头覆盖开头，
 *        而 CPU 还没搬完前半，声音就会撕裂。所以必须"填一半就报一次"。
 *
 * 优先级设 High、抢占优先级 1：和语音串口同级。
 * 音频晚几微秒人耳听不出来，所以不需要抢最高优先级。
 */
static void DMA1_Channel1_ADC1_Init(uint16_t *buf, uint16_t size)
{
    DMA_InitTypeDef DMA_InitStructure;
    NVIC_InitTypeDef NVIC_InitStructure;

    RCC_AHBPeriphClockCmd(RCC_AHBPeriph_DMA1, ENABLE);

    DMA_DeInit(DMA1_Channel1);

    DMA_InitStructure.DMA_PeripheralBaseAddr = (uint32_t)&ADC1->DR;      /* 源：ADC 数据寄存器 */
    DMA_InitStructure.DMA_MemoryBaseAddr     = (uint32_t)buf;            /* 目标：内存数组 */
    DMA_InitStructure.DMA_DIR                = DMA_DIR_PeripheralSRC;    /* 外设 → 内存 */
    DMA_InitStructure.DMA_BufferSize         = size;                     /* 搬 800 个 */
    DMA_InitStructure.DMA_PeripheralInc      = DMA_PeripheralInc_Disable;/* 外设地址不变 */
    DMA_InitStructure.DMA_MemoryInc          = DMA_MemoryInc_Enable;     /* 内存地址递增 */
    DMA_InitStructure.DMA_PeripheralDataSize = DMA_PeripheralDataSize_HalfWord; /* 16 位 */
    DMA_InitStructure.DMA_MemoryDataSize     = DMA_MemoryDataSize_HalfWord;     /* 16 位 */
    DMA_InitStructure.DMA_Mode               = DMA_Mode_Circular;        /* 循环，不停 */
    DMA_InitStructure.DMA_Priority           = DMA_Priority_High;
    DMA_InitStructure.DMA_M2M                = DMA_M2M_Disable;          /* 不是内存到内存 */
    DMA_Init(DMA1_Channel1, &DMA_InitStructure);

    DMA_ITConfig(DMA1_Channel1, DMA_IT_HT, ENABLE);   /* 半满中断：填到第 400 个 */
    DMA_ITConfig(DMA1_Channel1, DMA_IT_TC, ENABLE);   /* 全满中断：填到第 800 个 */

    NVIC_InitStructure.NVIC_IRQChannel                   = DMA1_Channel1_IRQn;
    NVIC_InitStructure.NVIC_IRQChannelPreemptionPriority = 1;
    NVIC_InitStructure.NVIC_IRQChannelSubPriority        = 1;
    NVIC_InitStructure.NVIC_IRQChannelCmd                = ENABLE;
    NVIC_Init(&NVIC_InitStructure);

    DMA_Cmd(DMA1_Channel1, ENABLE);
}

/**
 * @brief  启动音频采集（DMA → ADC → TIM 依次打开）
 * @retval 无
 *
 * 顺序说明：下游先开，上游后开。
 *   DMA 是传送带，ADC 是采样器，TIM 是节拍器。
 *   如果先开节拍器，ADC 和 DMA 还没准备好，前几个节拍就白打了，
 *   录出来的开头会缺一小段。所以必须"从最下游开始往上开"。
 *   关闭的时候正好相反（见 Audio_Capture_Stop）。
 */
static void Audio_Capture_Start(void)
{
    if (g_AudioCaptureRunning) {
        return;
    }

    g_AudioHalfReady = 0;                     /* 清掉上一轮残留的标志 */
    g_AudioFullReady = 0;

    DMA1_Channel1_ADC1_Init(g_AudioAdcBuf, AUDIO_DMA_BUF_SIZE);  /* ① 传送带 */
    ADC1_CH1_Init();                                             /* ② 采样器 */
    TIM3_TRGO_Init(AUDIO_SAMPLE_RATE_HZ);                        /* ③ 节拍器 */

    g_AudioCaptureRunning = 1;
}

/**
 * @brief  停止音频采集（顺序与启动相反：上游先关）
 * @retval 无
 */
static void Audio_Capture_Stop(void)
{
    if (!g_AudioCaptureRunning) {
        return;
    }

    TIM_Cmd(TIM3, DISABLE);                  /* ① 先关节拍器，不再产生触发 */
    ADC_ExternalTrigConvCmd(ADC1, DISABLE);  /* ② 关外部触发 */
    ADC_DMACmd(ADC1, DISABLE);               /* ③ 关 DMA 请求 */
    DMA_Cmd(DMA1_Channel1, DISABLE);         /* ④ 关 DMA 通道 */
    ADC_Cmd(ADC1, DISABLE);                  /* ⑤ 关 ADC */

    DMA_ClearITPendingBit(DMA1_IT_HT1 | DMA1_IT_TC1);
    g_AudioHalfReady = 0;
    g_AudioFullReady = 0;
    g_AudioCaptureRunning = 0;
}

/**
 * @brief  把 DMA 缓冲区里的半块（400 个采样点）转成 16 位 PCM 写进 WAV
 * @param  startIndex  从数组的哪个位置开始取：0 = 前半，400 = 后半
 * @retval 无
 *
 * 整个过程分三步做"格式转换"：
 *
 *   ① 减 2048：去掉直流偏置
 *      麦克风安静时输出约 1.65V，ADC 读到的正好是 2048（12 位的一半）。
 *      说话时波形是围绕 2048 上下摆动的。但 WAV 要求以 0 为中线，
 *      所以要把这个"地基"减掉。
 *        安静 2048 → 0
 *        说话 3000 → 952
 *
 *   ② 左移 4 位（×16）：对齐量程
 *      ADC 是 12 位，减完范围约 ±2048；WAV 是 16 位，范围 ±32768。
 *      差 16 倍，左移 4 位正好补上。这不是"调音量"，
 *      而是把 12 位的刻度换算到 16 位的刻度上。
 *
 *   ③ 削顶：防止溢出
 *      万一某个采样点特别响，放大后超过 32767，int16_t 会"绕回"成负数，
 *      听起来就是刺耳的爆音。所以先夹在 ±32767 之间再存。
 *
 * 【性能提示】pcm[400] 是局部数组，占 800 字节栈空间。
 * 启动文件里 Stack_Size = 0x1000（4KB），这一个数组就吃掉 1/5。
 * 所以不要贸然把 AUDIO_DMA_HALF_SIZE 调大。
 */
static void Audio_ToWav_WriteHalf(uint16_t startIndex)
{
    FRESULT  fr;
    UINT     bw;
    uint16_t i;
    int16_t  pcm[AUDIO_DMA_HALF_SIZE];

    if (!g_WavRecording) {
        return;                               /* 没在录，直接走人 */
    }

    /* 已经写够了，收尾（这里是"正常结束"的入口之一） */
    if (g_WavDataBytes >= AUDIO_WAV_BYTES_TARGET) {
        Wav_Stop();
        return;
    }

    /* 400 个 12 位采样 → 400 个 16 位 PCM */
    for (i = 0; i < AUDIO_DMA_HALF_SIZE; i++) {
        int32_t x = (int32_t)g_AudioAdcBuf[startIndex + i] - 2048;  /* ① 去偏置 */
        x <<= 4;                                                    /* ② 放大 16 倍 */
        if (x > 32767) {
            x = 32767;                                              /* ③ 削顶 */
        }
        if (x < -32768) {
            x = -32768;
        }
        pcm[i] = (int16_t)x;
    }

    /* 一次写 800 字节（400 点 × 2 字节） */
    fr = f_write(&g_WavFile, (const void *)pcm,
                 (UINT)(AUDIO_DMA_HALF_SIZE * 2U), &bw);
    if ((fr != FR_OK) || (bw != (UINT)(AUDIO_DMA_HALF_SIZE * 2U))) {
        Log_Printf("REC", "写卡失败 fr=%d bw=%u，提前结束", (int)fr, (unsigned)bw);
        Wav_Stop();
        return;
    }

    g_WavDataBytes += (uint32_t)bw;

    /* 写满目标就收尾（这里是"正常结束"的另一个入口） */
    if (g_WavDataBytes >= AUDIO_WAV_BYTES_TARGET) {
        Wav_Stop();
    }
}

/*==============================================================================
 * 第九部分：报警触发
 *============================================================================*/

/**
 * @brief  触发一次报警录音
 * @param  source  "KEY-PB9" / "KEY-PB5" / "VOICE"，只用于日志
 * @param  code    语音命令编号（按键触发时传 0）
 * @retval 无
 *
 * 【离线版】这个函数替代了原来 Alarm/alarm.c 里的 Alarm_StartRecord()。
 * 原版它还要做两件事：把事件类型记到内存(g_AlarmCtx)、发给后端。
 * 现在只做一件事：录音。
 *
 * 那个"报警类型"（打架/火灾/绑架…）在离线版里不再有实际作用，
 * 只作为命令编号打印到日志里，方便你知道是哪句话触发的。
 */
static void Alarm_Trigger(const char *source, uint8_t code)
{
    if (g_WavRecording) {
        Log_Printf("ALARM", "忽略：正在录音中");
        return;
    }

    if (code != 0U) {
        Log_Printf("ALARM", "触发报警！来源=%s 命令编号=%u", source, (unsigned)code);
    } else {
        Log_Printf("ALARM", "触发报警！来源=%s", source);
    }

    if (Wav_Start(App_Millis())) {
        LED0_ON();                            /* 灯亮 = 正在录音 */
    } else {
        Log_Printf("ALARM", "录音启动失败，请检查TF卡是否插好、是否FAT32");
    }
}

/*
 * 下面两个函数是【为了兼容 Keil 工程里仍然参与编译的 Alarm/alarm.c】。
 * 那个文件里引用了 App_IsRecording() 和 App_TryStartAlarmRecording()，
 * 如果这里把它们改成 static 或者删掉，链接时会报"未定义符号"。
 * 离线版已经不调用 alarm.c 的任何函数了，保留这两个符号只是为了能编译通过。
 */
uint8_t App_IsRecording(void)
{
    return g_WavRecording;
}

uint8_t App_TryStartAlarmRecording(void)
{
    if (g_WavRecording) {
        return 0;
    }
    return Wav_Start(App_Millis()) ? 1U : 0U;
}

/*==============================================================================
 * 第十部分：语音命令
 *
 * 数据流：ASRPRO 识别到关键词 → 从 USART3 发来一个数字 + 回车换行
 *         → Serial.c 的中断把这一行放进队列
 *         → 主循环里 VoiceCommand_Process 取出并处理
 *
 * ASRPRO 只认关键词，不理解句子。它把每个关键词编成 1~42 号，
 * STM32 这边收到编号后查表执行。离线版只关心"有没有触发"，
 * 具体是哪个词只打印出来看。
 *============================================================================*/

/**
 * @brief  把字符串解析成 1~255 的整数
 * @param  cmd            输入字符串，如 "6"
 * @param  commandNumber  解析结果输出
 * @retval 1 = 解析成功；0 = 不是纯数字，或超出范围
 *
 * 规则：
 *   - 空串、以 '0' 开头的一律不认（"0" 和 "06" 都算无效）
 *   - 只要出现非数字字符就失败
 *   - 超过 255 失败（编号表最大 42，留足余量）
 */
static uint8_t VoiceCommand_Parse(const char *cmd, uint8_t *commandNumber)
{
    uint16_t value = 0U;

    if ((cmd == 0) || (commandNumber == 0) || (*cmd == '\0')) {
        return 0U;
    }
    if (*cmd == '0') {
        return 0U;
    }

    while (*cmd != '\0') {
        if ((*cmd < '0') || (*cmd > '9')) {
            return 0U;
        }
        value = (uint16_t)(value * 10U) + (uint16_t)(*cmd - '0');
        if (value > 255U) {
            return 0U;
        }
        cmd++;
    }

    *commandNumber = (uint8_t)value;
    return 1U;
}

/**
 * @brief  处理一条语音命令
 * @param  cmd  去掉回车换行后的命令字符串
 * @retval 无
 *
 * 【离线版简化】原版这里有 42 个 case，每个都调用不同的 Alarm_xxx()，
 * 用来把"打架/火灾/绑架"等类型发给后端。离线版不需要类型，
 * 所以只保留两个调试用的灯控命令，其余 3~42 全部当作"触发录音"。
 *
 * 命令表：
 *   1       → 点亮 LED（调试用）
 *   2       → 熄灭 LED（调试用）
 *   3 ~ 42  → 触发一次录音，编号只打印在日志里
 *   其他    → 忽略
 */
static void VoiceCommand_Handle(const char *cmd)
{
    uint8_t number;

    if (!VoiceCommand_Parse(cmd, &number)) {
        Log_Printf("VOICE", "无法解析的命令：\"%s\"（长度 %d）", cmd, (int)strlen(cmd));
        return;
    }

    Log_Printf("VOICE", "收到命令编号 %u", (unsigned)number);

    switch (number) {
        case 1U:
            LED0_ON();
            Log_Printf("VOICE", "命令1：点亮LED");
            break;

        case 2U:
            LED0_OFF();
            Log_Printf("VOICE", "命令2：熄灭LED");
            break;

        default:
            if ((number >= 3U) && (number <= 42U)) {
                Alarm_Trigger("VOICE", number);
            } else {
                Log_Printf("VOICE", "命令 %u 不在 3~42 范围内，忽略", (unsigned)number);
            }
            break;
    }
}

/**
 * @brief  从语音串口队列里取出所有命令并处理
 * @retval 无
 *
 * 三层保护，缺一不可：
 *   ① 一进来就检查是否在录音 —— 录音期间不做任何语音处理
 *   ② while 里每轮再检查一次 —— 因为处理一条命令可能触发录音，
 *      一旦开始录音，剩下排队的命令必须立刻停止处理
 *   ③ 最后再清一次队列 —— 把录音期间堆积的命令全丢掉，
 *      否则录音一结束就会"补触发"好几次报警
 *
 * 这就是原版那个坑的解法：你连喊 5 声，只会录一次，不会排队录 5 次。
 */
static void VoiceCommand_Process(void)
{
    if (App_IsRecording()) {
        Serial_ClearVoiceCommands();
        return;
    }

    while (!App_IsRecording() &&
           Serial_ReadVoiceCommand(g_VoiceLine, sizeof(g_VoiceLine))) {
        VoiceCommand_Handle(g_VoiceLine);
    }

    if (App_IsRecording()) {
        Serial_ClearVoiceCommands();
    }
}

/*==============================================================================
 * 第十一部分：芯片唯一 ID（只用于启动日志）
 *============================================================================*/

/**
 * @brief  读取 STM32 出厂时烧好的 96 位唯一 ID，转成 24 个字符的十六进制串
 * @param  uid_str  输出缓冲区，至少 25 字节（24 字符 + '\0'）
 * @retval 无
 *
 * 这三个地址是 ST 定的，每颗芯片都不一样，可以当"身份证号"用。
 * 原版用它来生成设备绑定码；离线版只打印出来，方便你区分是哪块板子。
 */
void Get_STM32_UID(char *uid_str)
{
    uint32_t uid[3];

    uid[0] = *(uint32_t *)0x1FFFF7E8;
    uid[1] = *(uint32_t *)0x1FFFF7EC;
    uid[2] = *(uint32_t *)0x1FFFF7F0;
    sprintf(uid_str, "%08lX%08lX%08lX", uid[0], uid[1], uid[2]);
}

/*==============================================================================
 * 第十二部分：主函数
 *============================================================================*/

int main(void)
{
    uint32_t nowMs;
    uint8_t  key = 0;
    FRESULT  tfRes;
    char     uidStr[25];
    uint8_t  i;

    /*--------------------------------------------------------------------------
     * 初始化顺序说明：
     *   定时器最先，因为后面所有日志、超时判断都要用 App_Millis()。
     *   调试串口尽早，这样初始化过程本身就能被记录下来。
     *   外设（语音串口、按键）随后。
     *   TF 卡最后 —— 它最慢，而且可能失败，放在最后不阻塞前面的自检。
     *------------------------------------------------------------------------*/

    /* ① 1ms 系统节拍（TIM4）。Log_Printf 的秒数就来自这里。 */
    GENERAL_TIM_Init();

    /* ② LED 指示灯 */
    LED_Init();

    /* ③ 调试串口 USART1（PA9/PA10, 115200）。printf 的输出走这里。 */
    USART_Config();

    Log_Printf("BOOT", "==========================================");
    Log_Printf("BOOT", "校园防霸凌装置 离线版 v1.0");
    Log_Printf("BOOT", "采样率 %u Hz，单次录音 %u 秒，目标 %lu 字节",
               (unsigned)AUDIO_SAMPLE_RATE_HZ,
               (unsigned)AUDIO_RECORD_SECONDS,
               (unsigned long)AUDIO_WAV_BYTES_TARGET);

    /* ④ 语音串口 USART3（PB10/PB11, 9600），接 ASRPRO */
    Serial_Init();
    Log_Printf("BOOT", "语音串口就绪（PB10/PB11，9600）");

    /* ⑤ 按键 PB3/PB5/PB9（内部上拉，按下为低） */
    Key_Init();
    Log_Printf("BOOT", "按键就绪（PB9=报警，PB5=备用）");

    /* ⑥ 芯片唯一 ID */
    Get_STM32_UID(uidStr);
    Log_Printf("BOOT", "芯片 UID：%s", uidStr);

    /* ⑦ TF 卡：先做一次"插卡检测"，失败了也不影响后续运行 */
    tfRes = TF_Card_Reset();
    Log_Printf("TF", "初始化完成 fr=%d（0=成功 1=底层失败 13=无文件系统）",
               (int)tfRes);

    if (tfRes == FR_OK) {
        /* 读开机编号并 +1 写回。它现在只用于日志统计（文件名已改用日期）。 */
        if (BootCount_LoadAndIncrease()) {
            Log_Printf("TF", "本次开机编号 = %04u", (unsigned)g_BootCount);
        } else {
            Log_Printf("TF", "开机编号写回失败，本次暂用 %04u", (unsigned)g_BootCount);
        }
    } else {
        Log_Printf("TF", "TF卡当前不可用，触发报警时会再次尝试挂载");
    }

    /* ⑦b 确定时间基准（三种来源的优先级见 第四部分（续））。
     *     必须放在 TF 卡初始化之后：它要读卡上的 LASTTIME.TXT。
     *     卡没挂上也照样调用 —— 那样会退回到"编译时间"，只是日期不精确。 */
    Time_Init();
    Log_Printf("TIME", "串口发送 2026-11-11 19:40:00 可校准，TIME? 可查询");

    /* ⑧ 开机提示：LED 闪 2 下，表示初始化结束 */
    for (i = 0; i < 2U; i++) {
        LED0_ON();
        Delay_ms(120);
        LED0_OFF();
        Delay_ms(120);
    }

    /* ⑨ 给语音模块发一个测试串，让它响一声，确认接线是对的 */
    Serial_SendString("test");

    Log_Printf("BOOT", "自检完成，等待触发（按PB9 或 喊关键词）");
    Log_Printf("BOOT", "==========================================");

    /*--------------------------------------------------------------------------
     * 主循环
     *
     * 和原版最大的结构区别：
     *   原版整段业务被 if (g_PassthroughMode == 0U) 包着，
     *   而写卡那一段恰好也在里面 —— 于是透传模式下录音永远结束不了（死锁）。
     *   离线版没有透传模式，写卡无条件执行，这个坑就不存在了。
     *
     * 循环里只有四件事：
     *   A. 按键  → 触发录音
     *   B. 语音  → 触发录音 / 灯控
     *   C. 写卡  → 每 25ms 把半块数据存进文件（最重要）
     *   D. 超时保护
     *------------------------------------------------------------------------*/
    while (1) {
        nowMs = App_Millis();

        /*--- A. 按键 -------------------------------------------------------
         * 只在"没在录音"时读按键。
         * 原因：Key_GetNum() 里面有个 while 循环，按住不放会一直等松手。
         * 如果录音期间去读它，你一按住键，主循环就卡在那里写不了卡，
         * DMA 缓冲区会被新数据覆盖，录音就断了。
         *------------------------------------------------------------------*/
        if (!g_WavRecording) {
            /* 处理串口命令行（时间校准）。
             * 放在录音判断里面，是因为回复要 printf，几十个字节在
             * 115200 下要几毫秒，录音期间不该被这种小事打扰。 */
            Console_Poll();

            key = Key_GetNum();

            if (key == KEY_ID_ALARM) {
                Alarm_Trigger("KEY-PB9", 0);
            } else if (key == KEY_ID_BACKUP) {
                Alarm_Trigger("KEY-PB5", 0);
            }
        }

        /*--- B. 语音命令（内部自己判断是否在录音）-------------------------*/
        VoiceCommand_Process();

        /*--- C. 写卡（核心）-----------------------------------------------
         * g_AudioHalfReady / g_AudioFullReady 是 DMA 中断置的标志：
         *   半满 → 前半块（0~399）已就绪
         *   全满 → 后半块（400~799）已就绪
         *
         * 注意"先清 0 再处理"的顺序：
         *   如果反过来（先处理再清 0），f_write 的这几十毫秒里如果
         *   又来了一次中断置 1，最后被你清掉就丢了数据。
         *   先清 0，新来的中断会留下一个新的 1，下一轮继续消费。
         *------------------------------------------------------------------*/
        if (g_AudioHalfReady) {
            g_AudioHalfReady = 0;
            Audio_ToWav_WriteHalf(0);
        }

        if (g_AudioFullReady) {
            g_AudioFullReady = 0;
            Audio_ToWav_WriteHalf(AUDIO_DMA_HALF_SIZE);
        }

        /*--- D. 超时保护（离线版新增）------------------------------------
         * 正常情况下 10 秒就够了。如果 15 秒还没写够，说明卡写不动了
         * （卡太慢、接触不良、文件系统出错…）。
         * 这时必须强制收尾，否则 g_WavRecording 会一直是 1，
         * 设备就永远停在"正在录音"，按键全部失效。
         *------------------------------------------------------------------*/
        if (g_WavRecording && App_TimeDue(nowMs, g_RecordTimeoutMs)) {
            Log_Printf("REC", "超时保护：%u ms 内没写够数据，强制结束",
                       (unsigned)AUDIO_RECORD_TIMEOUT_MS);
            Wav_Stop();
        }
    }
}

/*==============================================================================
 * 附录：关于工程里那些"还在编译但已无人调用"的文件
 *--------------------------------------------------------------------------
 *  Keil 工程（Project.uvprojx）里目前仍然包含下面这些文件，它们能编译通过，
 *  但离线版的 main.c 一个都没调用：
 *
 *    Hardware/esp8266.c      ESP8266 的 AT 指令驱动（824 行）
 *    Hardware/campus_mqtt.c  MQTT 发布/订阅/上传（约 900 行）
 *    Alarm/alarm.c           报警入口（原版调用 MQTT）
 *    Time.c                  NTP 对时
 *    Hardware/OLED.c + MyI2C.c  绑定码显示用的屏幕
 *
 *  为什么先不删？
 *    1) Alarm/alarm.c 引用了 App_IsRecording 和 Campus_MQTT_*，
 *       一旦单独抽掉某个文件，会出现"未定义符号"的链接错误。
 *    2) 留在工程里只是多占几 KB Flash（总共用了约 36KB / 64KB），
 *       不影响运行，也不影响你阅读主线代码。
 *
 *  想彻底移除时的正确顺序（改完记得重新编译验证）：
 *    1) 从 Keil 工程里移除 Alarm/alarm.c —— 同时删掉 main.c 末尾那两个
 *       "兼容用"的 App_IsRecording / App_TryStartAlarmRecording（或改成 static）
 *    2) 移除 campus_mqtt.c —— 它只被 alarm.c 和 esp8266.c 引用
 *    3) 移除 esp8266.c 和 Time.c
 *    4) 移除 OLED.c / MyI2C.c
 *    注意：stm32f10x_it.c 里对 ESP8266 的那些处理也要一起删（本版本已删）。
 *============================================================================*/
