/**
 * @file    user_link.h
 * @brief   手表 ↔ PC 网关的指令链路
 *
 * **两路并行**（同一套协议，谁的网关在线谁就能收）：
 *   USART1 / CH340N  115200 8N1  —— USB 有线
 *   USART2 / HC-05     9600 8N1  —— 蓝牙（PA2=TX, PA3=RX, AF7）
 *
 * 发送时两个口都发；接收时两路各自攒行、共用同一个解析器。
 * 蓝牙初始化失败不影响 USB 那条链路。
 *
 * 协议（与 PC 端 gateway.py 完全一致）：
 *   手表 → PC   OV+AI=<REQ_ID>,<CODE>\r\n
 *   PC → 手表   OV+AR=<REQ_ID>,<STATUS>,<TEXT>\r\n
 *   手表 → PC   OV+AI=<REQ_ID>,<CODE>,OK|NO    确认卡的表态（人在回路）
 *   PC → 手表   OV+AP=<REQ_ID>,<level>,<TEXT>  AI 参谋提案：能执行但要人拍板
 *
 * 「人在回路」这一次往返：
 *   ① 按键 → OV+AI=<id>,A22
 *   ② 手机评估：硬联锁拒绝就回 AR 说明原因（守门员）；否则回 AP 提案（参谋）
 *   ③ 手表弹确认卡，显示 AI 的依据
 *   ④ 人点确认 → OV+AI=<新id>,A22,OK → 手机这时才把指令下发给设备
 *   注意 ④ 必须用新的 REQ_ID，否则会被手机侧去重表当成重传丢掉。
 *
 * 设计要点
 * - 串口中断只负责"收字节、攒成行、置标志"，**绝不在中断里碰 LVGL**
 * - LVGL 更新由 lv_timer 在 LVGL 任务上下文里做（30ms 轮询一次）
 * - 因此不需要改动作者的 Task 文件
 */
#ifndef USER_LINK_H
#define USER_LINK_H

#include <stdbool.h>
#include <stdint.h>

#include "ui_icons.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 初始化：注册意图回调 + 启动 USART1 接收中断 + 建轮询定时器 */
void link_init(void);

/** 主动发一条意图（UI 的意图回调会调它） */
void link_send_intent(ui_icon_t kind);

/**
 * 发一条**带参数**的意图。目前只有确认卡用：
 *   arg = "OK" 确认执行 / "NO" 取消
 * 走 OV+AI=<新的 REQ_ID>,<CODE>,<arg>。
 */
void link_send_intent_arg(ui_icon_t kind, const char *arg);

/**
 * 发一段自由文本（录音页确认后调用）
 * 走 OV+AI=<id>,T,<文字>，由网关的慢通道理解并执行。
 */
void link_send_text(const char *text);

/** 通知网关开始/结束录音（A08,start / A08,stop）*/
void link_send_mic_ctrl(bool start);

/** 图标 → 协议动作码（A01/A03/A07/A08） */
const char *link_code_of(ui_icon_t kind);

/** 开关蓝牙通道（USART2）。关掉会 DeInit 串口与引脚；重新打开会重新初始化。
 *  设置页的 BT 行调用它——关掉能省电，排查"到底是不是蓝牙在拖后腿"时也好用。 */
void link_bt_set_enabled(bool on);
bool link_bt_is_enabled(void);

/** 最近一次收到的工业工况（手机网关推来的 OV+EV=IO）*/
typedef struct {
    int pump, heat, in_valve, out_valve;   /* 执行器：0=停 1=运行 */
    int temp;                              /* 温度 ℃ */
    int press10;                           /* 压力 ×10（24 表示 2.4MPa）*/
    int level;                             /* 液位 % */
    int gas;                               /* 气体浓度 ppm */
    int alarm;                             /* 报警位（见 04_docs/工业场景设计.md）*/
    unsigned long last_ms;                 /* 最近一次收到的 tick；0 = 从未收到 */

    /* AI 辅助层推来的预警（手机端算好，手表只负责显示）*/
    int ai_kind;                           /* 0=无 1=温度预计超限 2=其他 3=AI 辅助不可用 */
    int ai_val;                            /* kind=1 时为预计剩余秒数 */
    unsigned long ai_ms;                   /* 收到时刻；用于判过期 */
} link_io_t;

/** 取最近一次工况（结构体拷贝，可在任意上下文调用）*/
void link_get_io(link_io_t *out);

/** 当前活跃链路：0=无 1=USB 2=蓝牙
 *  判据是"最近 25 秒内哪一路收到过字节"（网关每 20 秒发一次 PING）。*/
int  link_active_kind(void);

#ifdef __cplusplus
}
#endif

#endif /* USER_LINK_H */
