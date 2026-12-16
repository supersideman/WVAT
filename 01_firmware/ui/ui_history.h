/**
 * @file    ui_history.h
 * @brief   操作历史页：看"刚才做过什么、结果如何"
 *
 * 设计意图
 * - 让手表像个"助手"而不是"遥控器"：能看到刚才的操作记录。
 * - 入口不新增按钮：主界面上那条**结果回执**就是入口，点它进历史。
 * - 目前存内存（8 条），掉电即失；将来可落到板载 W25Q128（16MB）做持久化。
 *
 * 里面有两种记录，共用一张表：
 *   · 按钮动作（留痕）：第一行是动作短名（"加热"），第二行是回执/提案文字
 *   · 语音指令：第一行是识别出的那句话，第二行是回执文字
 *
 * ⚠️ 这张表对"失效安全"不是装饰：人员禁入场景里，谁在什么时候让设备做了什么、
 *    结果如何，必须能翻回去看（设计文档 §八 创新点 3「操作留痕」）。
 */
#ifndef UI_HISTORY_H
#define UI_HISTORY_H

#include <stdbool.h>

#include "lvgl.h"
#include "ui_theme.h"

/** 最多保留几条记录（8 条 × 约 140 字节 ≈ 1.1KB RAM） */
#define UI_HIST_MAX        8
/** 第一行（动作名 / 语音转写）上限（UTF-8 字节）*/
#define UI_HIST_TEXT_MAX   52
/** 第二行（回执 / 提案文字）上限。协议正文上限 90 字节，这里截到 72 够读 */
#define UI_HIST_DETAIL_MAX 72

/** 新增一条记录（状态先记为"等待中"，收到回执后再更新） */
void ui_history_add(const char *text);

/** 更新最近一条记录的执行结果（true=成功 / false=失败）+ 回执文字（可为 NULL）*/
void ui_history_mark_last(bool ok, const char *detail);

/** 往最近一条记录写"提案文字"（确认卡阶段，结果还没出来）。
 *  让留痕里能看到"AI 当时怎么说的"，而不仅看得到成败。 */
void ui_history_note_last(const char *detail);

/** 打开 / 关闭历史页 */
void ui_history_open(void);
void ui_history_close(void);

/** 清空全部历史（设置页的 CLR 行调用）*/
void ui_history_clear(void);

/** 历史页是否可见 */
bool ui_history_visible(void);

#endif /* UI_HISTORY_H */
