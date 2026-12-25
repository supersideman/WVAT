/**
 * @file    user_link.c
 * @brief   指令链路实现 · USART1 + 中断接收 + LVGL 定时器轮询
 */
#include "user_link.h"

#include <stdio.h>
#include <string.h>

#include "lvgl.h"
#include "main.h"
#include "usart.h"      /* huart1 */
#include "ui_main.h"
#include "user_clock.h"
#include "ui_rec.h"
#include "ui_history.h"      /* 录音页：显示识别文字 */
#include "ui_monitor.h"     /* 监控页：显示天气 */
#include "ui_confirm.h"     /* 确认卡：AI 提案要人拍板 */
#include "ui_drawer.h"      /* 提案到达时把抽屉的超时守卫重置 */

/* 128 而不是 96：OV+AP 提案帧要带一句"依据 + 预计影响"（约 38 个汉字 ≈ 114 字节），
 * 96 字节会把 AI 的解释截断——而截断的理由等于没有理由。
 * 代价是每路多 32 字节，两路（USB/蓝牙）共 64 字节 RAM。 */
#define LINK_LINE_MAX   128
#define LINK_POLL_MS    30

/* ── 蓝牙（HC-05）第二通道 ────────────────────────────────────
 * 接线：HC-05 TXD → PA3（USART2_RX）
 *       HC-05 RXD → PA2（USART2_TX，飞线）
 *       VCC → 3V3、GND → GND、EN/KEY 悬空、STATE 不接
 *
 * 波特率：HC-05 出厂是 9600 8N1（**不是** USART1 的 115200）。
 * 想改成 115200 得先让它进 AT 模式（EN 拉高再上电，38400 发 AT+BAUD8），
 * 改完只需把下面的 BT_BAUD 跟着改，其余代码一行都不用动。
 */
#define BT_BAUD         9600u
#define BT_TX_TIMEOUT   100

/* 发出去的数据同时送到 USB 串口和蓝牙：
 * 网关接在哪一路都能用，不用在固件里选。 */

/* ── 接收侧（中断里只写这些）───────────────────────────── */
static uint8_t s_rx_byte;
static char    s_line[LINK_LINE_MAX];
static volatile uint16_t s_len = 0;

/* 中断 → 主循环 的一格信箱：够用且绝不阻塞 */
static volatile bool s_ar_ready = false;   /* 收到一条 AR */
static volatile bool s_ar_ok    = false;   /* 该 AR 是否 OK */

/* 授时信箱：ISR 里只存数据，真正写 RTC 交给定时器 */
static volatile bool     s_time_ready = false;
static volatile uint16_t s_time_h = 0, s_time_m = 0, s_time_s = 0;
static volatile uint16_t s_time_y = 0, s_time_mon = 0, s_time_day = 0;

/* 回执文字信箱：网关回来的 "音量 77%""已切到下一首" 这类短语 */
static volatile bool s_reply_ready = false;
static char s_reply_buf[64];

/* 语音识别结果信箱：ISR 里只存文字，界面刷新交给定时器 */
static volatile bool s_asr_ready = false;
static char s_asr_buf[96];

/* 心跳应答信箱：收到 PING 就置位，由定时器回 PONG。
 * ⚠️ 为什么不在中断里直接回：9600 波特率发 9 个字节要 9ms，
 *    放在中断里会长时间阻塞，可能拖垮 FreeRTOS 的节拍。 */
static volatile bool s_pong_pending = false;

/* 天气信箱：网关推来的 OV+EV=WX,<类别>,<温度>。
 * 解析在中断里做（纯数值，很快），真正刷界面交给 30ms 定时器。 */
static volatile bool s_wx_ready = false;
static volatile int  s_wx_kind  = -1;
static volatile int  s_wx_temp  = 0;

/* 工况信箱：手机网关推来的 OV+EV=IO,<泵>,<加热>,<进气>,<排气>,<温度>,<压力×10>,<液位>,<气体>,<报警>
 * 中断里只做纯数值解析，刷新界面交给定时器（阶段 3 的监控页会用）*/
static volatile bool s_io_ready = false;
static volatile int  s_io_pump = 0, s_io_heat = 0, s_io_iv = 0, s_io_ov = 0;
static volatile int  s_io_temp = 0, s_io_press10 = 0, s_io_level = 0, s_io_gas = 0;
static volatile int  s_io_alarm = 0;
static volatile unsigned long s_io_last_ms = 0;

/* AI 预警信箱：OV+EV=AI,<kind>,<val> */
static volatile int  s_ai_kind = 0;
static volatile int  s_ai_val  = 0;
static volatile unsigned long s_ai_ms = 0;

/* AI 参谋提案信箱：OV+AP=<id>,<level>,<文字>
 * 手机算完联锁与风险后，把"建议 + 依据"发下来，手表弹确认卡等人拍板。
 * 注意：这帧本身**不是指令**，指令要等人点了确认才补发。 */
static volatile bool s_ap_ready = false;
static volatile int  s_ap_level = 0;
static char s_ap_buf[100];

/* 链路活跃时间戳（tick）：用来点亮主界面右上角的链路指示
 *   U = USB 在线（青色） / B = 蓝牙在线（蓝色） / 灰点 = 都没数据
 * 只要某个口收到过字节就刷新它，界面那边由 30ms 定时器判断是否超时。 */
static volatile uint32_t s_last_usb_ms = 0;
static volatile uint32_t s_last_bt_ms  = 0;
#define LINK_ALIVE_MS   25000u   /* 网关每 20 秒发一次 PING，留 5 秒余量 */

/* ── 发送侧 ───────────────────────────────────────────── */
static uint8_t    s_req_id  = 0;
static ui_icon_t  s_pending = UI_ICON_MUSIC;   /* 正在等回执的意图 */

/* ── 蓝牙通道（USART2）状态 ───────────────────────────── */
static UART_HandleTypeDef s_huart_bt;
static uint8_t  s_bt_rx_byte;
static char     s_bt_line[LINK_LINE_MAX];
static volatile uint16_t s_bt_len = 0;
static bool     s_bt_ready = false;
static volatile bool s_bt_first_frame = false;   /* 收到第一帧时在 USB 上提示一次 */

/** 往 USB 串口打一行调试信息（设备启动日志走这里） */
static void link_dbg(const char *s)
{
    HAL_UART_Transmit(&huart1, (uint8_t *)s, (uint16_t)strlen(s), 100);
}

/** 把一帧同时发到 USB 串口和蓝牙（谁连着网关谁就能收到） */
static void link_send_frame(const char *buf, int n)
{
    if (n <= 0) return;
    HAL_UART_Transmit(&huart1, (uint8_t *)buf, (uint16_t)n, BT_TX_TIMEOUT);
    if (s_bt_ready) {
        HAL_UART_Transmit(&s_huart_bt, (uint8_t *)buf, (uint16_t)n, BT_TX_TIMEOUT);
    }
}

/** 初始化蓝牙通道：USART2 @ 9600，PA2=TX / PA3=RX（都是 AF7） */
static void bt_start(void)
{
    __HAL_RCC_GPIOA_CLK_ENABLE();
    __HAL_RCC_USART2_CLK_ENABLE();

    GPIO_InitTypeDef g = {0};
    g.Pin       = GPIO_PIN_2 | GPIO_PIN_3;
    g.Mode      = GPIO_MODE_AF_PP;
    g.Pull      = GPIO_PULLUP;          /* 模块没接时 RX 不会乱捡电平 */
    g.Speed     = GPIO_SPEED_FREQ_VERY_HIGH;
    g.Alternate = GPIO_AF7_USART2;
    HAL_GPIO_Init(GPIOA, &g);

    s_huart_bt.Instance          = USART2;
    s_huart_bt.Init.BaudRate     = BT_BAUD;
    s_huart_bt.Init.WordLength   = UART_WORDLENGTH_8B;
    s_huart_bt.Init.StopBits     = UART_STOPBITS_1;
    s_huart_bt.Init.Parity       = UART_PARITY_NONE;
    s_huart_bt.Init.Mode         = UART_MODE_TX_RX;
    s_huart_bt.Init.HwFlowCtl    = UART_HWCONTROL_NONE;
    s_huart_bt.Init.OverSampling = UART_OVERSAMPLING_16;

    if (HAL_UART_Init(&s_huart_bt) != HAL_OK) {
        link_dbg("[bt] USART2 初始化失败\r\n");
        return;
    }

    HAL_UART_Receive_IT(&s_huart_bt, &s_bt_rx_byte, 1);
    HAL_NVIC_SetPriority(USART2_IRQn, 5, 1);
    HAL_NVIC_EnableIRQ(USART2_IRQn);

    s_bt_ready = true;
    link_dbg("[bt] USART2 ready @9600 (PA2=TX, PA3=RX)\r\n");
}

/** 关闭蓝牙通道：停中断、DeInit 串口、引脚恢复默认 */
static void bt_stop(void)
{
    if (!s_bt_ready) return;

    HAL_NVIC_DisableIRQ(USART2_IRQn);
    HAL_UART_DeInit(&s_huart_bt);
    HAL_GPIO_DeInit(GPIOA, GPIO_PIN_2 | GPIO_PIN_3);

    s_bt_ready = false;
    s_bt_len   = 0;
    s_last_bt_ms = 0;
    link_dbg("[bt] USART2 已关闭\r\n");
}

void link_bt_set_enabled(bool on)
{
    if (on) bt_start();
    else    bt_stop();
}

bool link_bt_is_enabled(void)
{
    return s_bt_ready;
}

void link_get_io(link_io_t *out)
{
    if (!out) return;
    out->pump     = s_io_pump;
    out->heat     = s_io_heat;
    out->in_valve = s_io_iv;
    out->out_valve = s_io_ov;
    out->temp     = s_io_temp;
    out->press10  = s_io_press10;
    out->level    = s_io_level;
    out->gas      = s_io_gas;
    out->alarm    = s_io_alarm;
    out->last_ms  = s_io_last_ms;
    out->ai_kind  = s_ai_kind;
    out->ai_val   = s_ai_val;
    out->ai_ms    = s_ai_ms;
}

int link_active_kind(void)
{
    uint32_t now = HAL_GetTick();
    bool usb_ok = (s_last_usb_ms != 0) && ((now - s_last_usb_ms) < LINK_ALIVE_MS);
    bool bt_ok  = (s_last_bt_ms  != 0) && ((now - s_last_bt_ms)  < LINK_ALIVE_MS);

    if (usb_ok && bt_ok) {
        return ((now - s_last_usb_ms) <= (now - s_last_bt_ms)) ? 1 : 2;
    }
    if (usb_ok) return 1;
    if (bt_ok)  return 2;
    return 0;
}

/* ═══════════════════════ 工具 ═══════════════════════ */

const char *link_code_of(ui_icon_t kind)
{
    switch (kind) {
    case UI_ICON_MUSIC:  return "A21";   /* 循环泵 启/停（工业）*/
    case UI_ICON_NEXT:   return "A22";   /* 加热器 启/停（工业）*/
    case UI_ICON_MOON:   return "A99";   /* 急停（工业）*/
    case UI_ICON_VOL:    return "A25";   /* 报警确认（工业）*/
    case UI_ICON_MUTE:   return "A26";   /* 复位（工业）*/
    case UI_ICON_FOLDER: return "A23";   /* 进气阀 开/关（工业）*/
    case UI_ICON_LIST:   return "A24";   /* 查询工况（工业）*/
    case UI_ICON_GRID:   return "A24";   /* 兼容：主界面「更多」格 */
    case UI_ICON_MIC:    return "A08";   /* 语音（待接） */

    /* 工业图标（2026-11-30 新增的枚举）——漏了这三行会让主界面三个格子
     * 全部落到 default 发 A24，表现是"按什么都在查工况"。
     * 这是转向工业后最容易漏的一处：枚举加了，switch 没加。 */
    case UI_ICON_PUMP:   return "A21";   /* 循环泵 启/停 */
    case UI_ICON_HEAT:   return "A22";   /* 加热器 启/停 */
    case UI_ICON_VALVE:  return "A23";   /* 进气阀 开/关 */
    case UI_ICON_STOP:   return "A99";   /* 急停 */

    /* 2026-12-12 补：复位与排气阀（复位原来复用 UI_ICON_BACK，和"返回"同形，按错过）。 */
    /* 2026-12-25：第 3 格从"复位"改成"AI 自动恢复"（A28）。
     *   按下后由手机（模式 A）或电脑网关（模式 B）读当前工况，自动执行该补的补、
     *   该排的排，直到回到正常工况——不是无脑重置。
     *   设备侧那个"直接复位"（A26）仍保留给仿真器面板上的人工恢复用。 */
    case UI_ICON_RESET:   return "A28";   /* AI 自动恢复 */
    case UI_ICON_EXHAUST: return "A27";   /* 排气阀 开/关 */

    default:             return "A24";
    }
}

/* ═══════════════════════ 发送 ═══════════════════════ */

void link_send_intent(ui_icon_t kind)
{
    char buf[48];
    s_req_id = (uint8_t)((s_req_id + 1) & 0xFF);
    s_pending = kind;

    int n = snprintf(buf, sizeof(buf), "OV+AI=%u,%s\r\n",
                     (unsigned)s_req_id, link_code_of(kind));
    if (n > 0) {
        link_send_frame(buf, n);
    }

    /* 操作留痕：按下就算一条（灰点=等结果），回执回来再补状态和文字。
     * 这一步以前只发生在语音识别那条路上，所以按按钮下发的动作**一条都不记** ——
     * 而"操作留痕"恰恰是设计文档 §八 创新点 3 里 fail-safe 的组成部分。 */
    ui_history_add(ui_icon_label(kind));
}

/** 带参数的意图：确认卡用，arg = "OK"（执行）/ "NO"（取消）
 *
 * ⚠️ 一定用**新的** REQ_ID，不要沿用原请求的 id：手机侧的去重表
 *    (seenReqIds) 按 id 判重，同 id 的第二条会被当成重传静默丢掉，
 *    表现是"点了确认什么都没发生"。 */
void link_send_intent_arg(ui_icon_t kind, const char *arg)
{
    char buf[64];
    if (!arg || arg[0] == '\0') return;

    s_req_id = (uint8_t)((s_req_id + 1) & 0xFF);
    s_pending = kind;

    int n = snprintf(buf, sizeof(buf), "OV+AI=%u,%s,%s\r\n",
                     (unsigned)s_req_id, link_code_of(kind), arg);
    if (n > 0) {
        link_send_frame(buf, n);
    }
}

void link_send_text(const char *text)
{
    char buf[128];
    if (!text || text[0] == '\0') return;

    s_req_id = (uint8_t)((s_req_id + 1) & 0xFF);
    s_pending = UI_ICON_MIC;      /* 回执时在界面显示麦克风图标 */

    /* T = 自由文本通道；内容由网关的关键词/LLM 映射成白名单动作 */
    int n = snprintf(buf, sizeof(buf), "OV+AI=%u,T,%s\r\n",
                     (unsigned)s_req_id, text);
    if (n > 0) {
        link_send_frame(buf, n);
    }
}
/** 通知网关开始/结束录音（电脑麦克风兜底方案用）
 *  为什么要分 start/stop：用户说的话在按开始与按停止之间，
 *  等停止才录音就录不到人声了。*/
void link_send_mic_ctrl(bool start)
{
    char buf[48];
    s_req_id = (uint8_t)((s_req_id + 1) & 0xFF);
    s_pending = UI_ICON_MIC;
    int n = snprintf(buf, sizeof(buf), "OV+AI=%u,A08,%s\r\n",
                     (unsigned)s_req_id, start ? "start" : "stop");
    if (n > 0) {
        link_send_frame(buf, n);
    }
}

/* ═══════════════════════ 接收 ═══════════════════════ */

/**
 * 解析一条完整行。
 * 认识两种帧：
 *   OV+AR=<id>,<STATUS>,<TEXT>            指令回执
 *   OV+EV=TIME,<HH:MM:SS>,<YYYY-MM-DD>    PC 授时（用于校正 RTC）
 */
static void link_parse_line(char *line)
{
    if (strncmp(line, "OV+AR=", 6) == 0) {
        unsigned id = 0;
        char status[8] = {0};
        if (sscanf(line + 6, "%u,%7[^,]", &id, status) < 2) {
            return;
        }
        /* 中断上下文只置标志，UI 更新交给定时器 */
        s_ar_ok    = (strcmp(status, "OK") == 0);
        s_ar_ready = true;

        /* 第三个字段是回执文字（可能没有）。格式：OV+AR=<id>,<STATUS>,<TEXT>
           不用 sscanf("%[^,]") 取——文字里可能含逗号，
           定位到第二个逗号之后整段收下更稳。 */
        {
            const char *p = strchr(line + 6, ',');
            if (p) p = strchr(p + 1, ',');
            if (p) {
                p++;
                size_t n = 0;
                while (p[n] != '\0' && p[n] != '\r' && p[n] != '\n'
                       && n < sizeof(s_reply_buf) - 1) {
                    n++;
                }
                memcpy(s_reply_buf, p, n);
                s_reply_buf[n] = '\0';
                s_reply_ready  = true;
            }
        }
        return;
    }

    if (strncmp(line, "OV+EV=TIME,", 11) == 0) {
        unsigned h = 0, mi = 0, sec = 0, y = 0, mon = 0, day = 0;
        if (sscanf(line + 11, "%u:%u:%u,%u-%u-%u",
                   &h, &mi, &sec, &y, &mon, &day) == 6) {
            /* RTC 的写操作要等同步标志，耗时较长，不能在中断里做，
               所以只把数据放进信箱，由 30ms 定时器真正写入 */
            s_time_h = h; s_time_m = mi; s_time_s = sec;
            s_time_y = y; s_time_mon = mon; s_time_day = day;
            s_time_ready = true;
        }
        return;
    }

    /* 心跳：网关每 20 秒发一次 OV+PING，必须回 PONG。
     * ⚠️ 以前这里漏了这条，网关每 60 秒就判一次"掉线"并清空去重表。 */
    if (strncmp(line, "OV+PING", 7) == 0) {
        s_pong_pending = true;         /* 实际发送交给定时器，中断里不阻塞 */
        return;
    }

    /* 天气：网关定时推送 OV+EV=WX,<类别>,<温度>
     *   类别 0=晴 1=多云 2=雨 3=雪（雷雨归雨、雾归多云，网关侧已归一）
     *   温度 整数摄氏度，可为负                                     */
    if (strncmp(line, "OV+EV=WX,", 9) == 0) {
        int k = -1, t = 0;
        if (sscanf(line + 9, "%d,%d", &k, &t) == 2 && k >= 0 && k <= 3) {
            s_wx_kind  = k;
            s_wx_temp  = t;
            s_wx_ready = true;         /* 界面刷新交给定时器 */
        }
        return;
    }

    /* 工业工况：OV+EV=IO,<泵>,<加热>,<进气>,<排气>,<温度>,<压力×10>,<液位>,<气体>,<报警> */
    if (strncmp(line, "OV+EV=IO,", 9) == 0) {
        int p, h, iv, ov, t, pr, lv, g, al;
        if (sscanf(line + 9, "%d,%d,%d,%d,%d,%d,%d,%d,%d",
                   &p, &h, &iv, &ov, &t, &pr, &lv, &g, &al) == 9) {
            s_io_pump = p; s_io_heat = h; s_io_iv = iv; s_io_ov = ov;
            s_io_temp = t; s_io_press10 = pr; s_io_level = lv; s_io_gas = g;
            s_io_alarm = al;
            s_io_last_ms = HAL_GetTick();
            s_io_ready = true;
        }
        return;
    }

    /* AI 预警：OV+EV=AI,<kind>,<val>（手机端趋势预测的结果）*/
    if (strncmp(line, "OV+EV=AI,", 9) == 0) {
        int k, v;
        if (sscanf(line + 9, "%d,%d", &k, &v) == 2) {
            s_ai_kind = k;
            s_ai_val  = v;
            s_ai_ms   = HAL_GetTick();
        }
        return;
    }

    /* AI 参谋提案：OV+AP=<id>,<level>,<文字>
     *
     * 这是"人在回路"的入口：手机判断某动作**能执行但不该由它决定**，
     * 就回这一帧（不发指令）。手表弹确认卡，人点了确认才补发带 OK 的意图。
     *
     * id 这里故意不收：确认帧用的是**新的** REQ_ID，靠动作码找提案。
     * 如果沿用原 id，手机侧的去重表会把它当成重传直接丢掉（踩过）。
     * 文字里可能带逗号，所以前两个字段切完，剩下整段都算文字。 */
    if (strncmp(line, "OV+AP=", 6) == 0) {
        const char *p  = line + 6;
        const char *c1 = strchr(p, ',');
        if (!c1) return;
        const char *c2 = strchr(c1 + 1, ',');
        if (!c2) return;

        int lv = (int)(c2[-1] - '0');        /* level 只有 0/1/2 三种 */
        if (lv < 0 || lv > 2) lv = 0;

        size_t n = 0;
        const char *t = c2 + 1;
        while (t[n] != '\0' && t[n] != '\r' && t[n] != '\n'
               && n < sizeof(s_ap_buf) - 1) {
            n++;
        }
        memcpy(s_ap_buf, t, n);
        s_ap_buf[n] = '\0';

        s_ap_level = lv;
        s_ap_ready = true;
        return;
    }

    if (strncmp(line, "OV+EV=ASR,", 10) == 0) {        const char *p = line + 10;
        size_t i = 0;
        while (p[i] != '\0' && i < sizeof(s_asr_buf) - 1) {
            s_asr_buf[i] = p[i];
            i++;
        }
        s_asr_buf[i] = '\0';
        s_asr_ready = true;
        return;
    }

    /* 其它帧（PING/PONG 等）忽略 */
}

/** USART1 单字节接收完成中断（HAL 的 __weak 回调，这里覆盖它）
 *  同一套协议也跑在 USART2（蓝牙）上，两路各自攒行、共用解析。 */
void HAL_UART_RxCpltCallback(UART_HandleTypeDef *huart)
{
    if (huart->Instance == USART1) {
        char c = (char)s_rx_byte;
        s_last_usb_ms = HAL_GetTick();      /* 有字节就说明 USB 链路活着 */
        if (c == '\n') {
            if (s_len > 0) {
                s_line[s_len] = '\0';
                link_parse_line(s_line);
                s_len = 0;
            }
        } else if (c != '\r') {
            if (s_len < LINK_LINE_MAX - 1) {
                s_line[s_len++] = c;
            } else {
                s_len = 0;             /* 超长行直接丢弃，防缓冲区被撑坏 */
            }
        }
        HAL_UART_Receive_IT(&huart1, &s_rx_byte, 1);
    } else if (huart->Instance == USART2) {
        char c = (char)s_bt_rx_byte;
        s_last_bt_ms = HAL_GetTick();       /* 有字节就说明蓝牙链路活着 */

        /* 收到蓝牙第一帧时在 USB 上提示一次：说明蓝牙链路真的通了 */
        if (!s_bt_first_frame) {
            s_bt_first_frame = true;
            link_dbg("[bt] 收到第一帧，蓝牙链路已通\r\n");
        }

        if (c == '\n') {
            if (s_bt_len > 0) {
                s_bt_line[s_bt_len] = '\0';
                link_parse_line(s_bt_line);
                s_bt_len = 0;
            }
        } else if (c != '\r') {
            if (s_bt_len < LINK_LINE_MAX - 1) {
                s_bt_line[s_bt_len++] = c;
            } else {
                s_bt_len = 0;
            }
        }
        HAL_UART_Receive_IT(&s_huart_bt, &s_bt_rx_byte, 1);
    }
}

/* ═══════════════════════ LVGL 定时器轮询 ═══════════════════════ */

/**
 * USART1 中断入口
 * ⚠️ CubeMX 生成的 stm32f4xx_it.c 里没有它（.ioc 里没勾 USART1 中断），
 *    而它在本工程中没有重复定义，所以放在这里最干净——不动生成文件。
 */
void USART1_IRQHandler(void)
{
    HAL_UART_IRQHandler(&huart1);
}

/** USART2（蓝牙）中断入口 */
void USART2_IRQHandler(void)
{
    HAL_UART_IRQHandler(&s_huart_bt);
}

/** 在 LVGL 任务上下文里跑，所以可以安全地动控件 */
static void link_poll_timer(lv_timer_t *t)
{
    (void)t;

    /* ① PC 授时到达 → 写入 RTC（写 RTC 要等同步标志，不能放中断里） */
    if (s_time_ready) {
        s_time_ready = false;
        clock_set((uint16_t)s_time_y, (uint8_t)s_time_mon, (uint8_t)s_time_day,
                  (uint8_t)s_time_h, (uint8_t)s_time_m, (uint8_t)s_time_s);
    }

    /* ② 识别结果到达 → 显示到录音页 */
    if (s_asr_ready) {
        s_asr_ready = false;
        ui_rec_set_text(s_asr_buf);
        ui_history_add(s_asr_buf);   /* 同时记入语音历史 */
    }

    /* ②b 回执文字到达 → 显示在回执横条中间 */
    if (s_reply_ready) {
        s_reply_ready = false;
        ui_main_set_reply(s_reply_buf);
    }

    /* ③ 指令回执到达 → 更新回执横条与抽屉圆点 */
    if (s_ar_ready) {
        s_ar_ready = false;
        ui_main_set_result(s_pending, s_ar_ok);
        ui_history_mark_last(s_ar_ok, s_reply_buf);   /* 结果 + 回执文字一起留痕 */
    }

    /* ④ 收到过 PING → 在这里回 PONG（两路都发，谁连着网关谁收到） */
    if (s_pong_pending) {
        s_pong_pending = false;
        link_send_frame("OV+PONG\r\n", 9);
    }

    /* ⑤ 工况到达 → 执行器或报警变化时打一行串口日志（阶段 3 会改成刷新监控页）*/
    if (s_io_ready) {
        static int last_sig = -1;
        s_io_ready = false;
        int sig = (s_io_pump << 5) | (s_io_heat << 4) | (s_io_iv << 3) | (s_io_ov << 2) | s_io_alarm;
        if (sig != last_sig) {
            last_sig = sig;
            char io[96];
            snprintf(io, sizeof(io),
                     "[io] %dC %d.%dMPa L%d%% G%d 泵%d 加热%d 进气%d 排气%d 报警%d\r\n",
                     s_io_temp, s_io_press10 / 10, s_io_press10 % 10,
                     s_io_level, s_io_gas,
                     s_io_pump, s_io_heat, s_io_iv, s_io_ov, s_io_alarm);
            link_dbg(io);
        }
    }

    /* ⑥ 天气到达 → 更新日期页（LVGL 上下文）*/
    if (s_wx_ready) {
        s_wx_ready = false;
        ui_monitor_set_weather(s_wx_kind, s_wx_temp);
    }

    /* ⑦ AI 参谋提案到达 → 弹确认卡（人在回路：AI 只建议，拍板在人）
     *    s_pending 就是刚才发出去那条意图的图标——提案永远是"对着某一次按键"来的，
     *    所以卡片上的图标/动作名不会串。 */
    if (s_ap_ready) {
        s_ap_ready = false;
        ui_drawer_keep_waiting();       /* 设备没丢，只是在等人确认 */
        ui_history_note_last(s_ap_buf); /* 留痕里记下"AI 当时是怎么说的" */
        ui_confirm_show(s_pending, s_ap_level, s_ap_buf);
    }

    /* ⑤ 链路指示：最近 25 秒内谁收到过数据，就点亮谁
     *    U（青）= USB 在线，B（蓝）= 蓝牙在线，灰点 = 都没有
     *    判定逻辑统一在 link_active_kind()，避免和设置页各写一份走偏。 */
    {
        int kind = link_active_kind();
        ui_link_t st = (kind == 1) ? UI_LINK_USB
                     : (kind == 2) ? UI_LINK_BT
                                   : UI_LINK_NONE;
        ui_main_set_link(st);        /* 状态没变时内部直接返回，代价可忽略 */
    }
}

/* ═══════════════════════ 意图回调（UI → 链路）═══════════════════════ */

static void on_ui_mic(bool start)
{
    link_send_mic_ctrl(start);
}

static void on_ui_text(const char *text)
{
    link_send_text(text);
}

static void on_ui_intent(ui_icon_t kind)
{
    link_send_intent(kind);
}

/** 确认卡表态 → 补发一条带 OK/NO 的意图，动作这时才真正下发 */
static void on_ui_confirm(ui_icon_t kind, bool confirmed)
{
    link_send_intent_arg(kind, confirmed ? "OK" : "NO");
}

/* ═══════════════════════ 初始化 ═══════════════════════ */

void link_init(void)
{
    s_len = 0;
    s_ar_ready = false;

    /* UI 点意图时回调到这里（UI 本身不需要知道串口的存在） */
    ui_main_set_intent_cb(on_ui_intent);
    ui_main_set_text_cb(on_ui_text);   /* 录音页确认发送 */
    ui_main_set_mic_cb(on_ui_mic);     /* 录音开始/结束 */
    ui_confirm_set_cb(on_ui_confirm);  /* 确认卡的表态 → 补发 OK / NO */

    /* 启动中断接收 */
    HAL_UART_Receive_IT(&huart1, &s_rx_byte, 1);

    /* 蓝牙通道（USART2 @9600）。初始化失败也不影响 USB 那条链路 */
    bt_start();

    /* 使能 USART1 中断（CubeMX 没开，我们自己开）
     * 优先级 5：不高于 configLIBRARY_MAX_SYSCALL_INTERRUPT_PRIORITY，
     * 这样 ISR 里就算以后要调 FreeRTOS 的 FromISR 接口也安全 */
    HAL_NVIC_SetPriority(USART1_IRQn, 5, 1);
    HAL_NVIC_EnableIRQ(USART1_IRQn);

    /* 轮询回执，30ms 一次 */
    lv_timer_create(link_poll_timer, LINK_POLL_MS, NULL);
}
