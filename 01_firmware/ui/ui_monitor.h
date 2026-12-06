/**
 * @file    ui_monitor.h
 * @brief   监控页（三页里最左边那页）：现场工况大字 + 报警条 + 失联提示
 *
 * 为什么它取代了"日期页"
 * ----------------------
 * 转向工业以后，终端的第一职责是"看"，日期不是重点。
 * 时间与日期缩成顶部一行小字，主区域全部让给温度/压力/液位/气体。
 */
#ifndef UI_MONITOR_H
#define UI_MONITOR_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/** 打开监控页（从主界面向右滑进入）*/
void ui_monitor_open(void);

/** 关闭监控页（向左滑或点底部条回主界面）*/
void ui_monitor_close(void);

/** 监控页是否正开着 */
bool ui_monitor_visible(void);

/** 顶部时间日期（由 user_clock 的 1 秒定时器调用）
 *  @param time_str "18:14"   @param date_str "11/30" */
void ui_monitor_set_time(const char *time_str, const char *date_str);

/** 天气（由网关推来）：kind 0晴 1多云 2雨 3雪，负数表示无数据 */
void ui_monitor_set_weather(int kind, int temp);

#ifdef __cplusplus
}
#endif

#endif /* UI_MONITOR_H */
