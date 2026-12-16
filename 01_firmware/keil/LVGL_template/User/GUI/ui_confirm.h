/**
 * @file    ui_confirm.h
 * @brief   确认卡：AI 给建议，人拍板（人在回路的核心交互）
 */
#ifndef UI_CONFIRM_H
#define UI_CONFIRM_H

#include <stdbool.h>

#include "ui_icons.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 用户表态回调：confirmed=true 确认执行，false 取消（含超时自动取消）*/
typedef void (*ui_confirm_cb_t)(ui_icon_t kind, bool confirmed);

/** 注册回调。user_link 初始化时挂上：确认就补发一条带 OK 的意图。*/
void ui_confirm_set_cb(ui_confirm_cb_t cb);

/**
 * 弹一张确认卡。
 *
 * 手机收到意图后，如果判断"这个动作能执行、但该由人来拍板"，
 * 会回一帧 OV+AP=<id>,<level>,<text>；user_link 解析后调到这里。
 *
 * @param kind   触发提案的动作图标（卡片左上角显示它）
 * @param level  0=普通确认   1=有风险提示/带依据（黄）
 *              2=拒绝（红，只剩"知道了"，没有确认键）
 * @param text   AI 的依据 + 预计影响，一句话。
 *               长度受协议帧限制（LINK_LINE_MAX=128），约 38 个汉字。
 */
void ui_confirm_show(ui_icon_t kind, int level, const char *text);

/** 卡片是否开着（链路层据此决定要不要把回执显示到卡片上）*/
bool ui_confirm_is_open(void);

/** 关掉卡片（窗口态清理，不触发回调）*/
void ui_confirm_close(void);

#ifdef __cplusplus
}
#endif

#endif /* UI_CONFIRM_H */
