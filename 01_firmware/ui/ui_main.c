/**
 * @file    ui_main.c
 * @brief   主界面（图形化版）· LVGL 8.2
 *
 * 布局：时钟(数字) + 日期(数字) + 结果回执 + 3 个意图格 + 急停大按钮（长按 2 秒）
 * 全屏没有中文，只用到内置 Montserrat 数字 → 零字库成本
 */
#include "ui_main.h"
#include "ui_theme.h"
#include "ui_icons.h"
#include "ui_drawer.h"
#include "ui_monitor.h"
#include "ui_settings.h"
#include "ui_status.h"
#include "ui_history.h"

#define COL(c) lv_color_hex(c)

LV_FONT_DECLARE(lv_font_cn_14);   /* 回执文字用中文字库 */

static lv_obj_t *s_scr;
static lv_obj_t *s_lbl_time;
static lv_obj_t *s_lbl_date;
static lv_obj_t *s_lbl_reply;      /* 回执横条中间的文字 */

/* 结果回执：左侧意图图标 + 右侧状态图标 */
#define RESULT_ICON_SZ 20
static ui_icon_t s_res_intent = UI_ICON_MUSIC;
static uint32_t   s_res_intent_col = UI_C_DIM;
static bool       s_res_ok = true;

static lv_obj_t *s_res_slot_intent;   /* 左侧图标容器 */
static lv_obj_t *s_res_slot_status;   /* 右侧状态容器 */

/* 链路状态指示（右上角：圆点 + 字母）*/
static lv_obj_t *s_link_dot;
static lv_obj_t *s_link_txt;
static ui_link_t s_link_shown = UI_LINK_NONE;

static ui_intent_cb_t s_intent_cb = NULL;   /* 链路层注册的意图回调（可为空）*/
static ui_text_cb_t   s_text_cb   = NULL;   /* 录音页确认发送时用 */
static ui_mic_cb_t    s_mic_cb    = NULL;   /* 录音开始/结束（电脑麦克风兜底）*/

/* ── 主界面大按钮：长按 2 秒急停 ─────────────────────────
 * 这个位置原来是麦克风按钮（语音已停用，2026-12-16）。
 * 急停放主界面最显眼处，且必须长按 2 秒（设计文档 §5.1）：
 * 单击就急停的话，手掌扫过屏幕整个车间就停了。按住期间松手 = 取消。 */
#define ESTOP_HOLD_MS   2000U
static lv_obj_t *s_estop_hint = NULL;   /* 按钮下方的提示字："长按 2 秒"/"按住 2 秒…" */
static lv_obj_t *s_estop_veil = NULL;   /* 按住时盖住全屏的红色急停界面 */
static lv_obj_t *s_estop_arc  = NULL;   /* 进度环（转满 2 秒才发急停） */
static lv_timer_t *s_estop_timer = NULL;
static uint32_t s_estop_t0 = 0;         /* 按下时刻 */
static bool s_estop_armed = false;      /* 手指还按着 */
static bool s_estop_fired = false;      /* 这一次按下已经触发过 */

/* ───────────────── 工具 ───────────────── */

static lv_obj_t *box(lv_obj_t *parent, int x, int y, int w, int h, int radius,
                     uint32_t color, lv_opa_t opa)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_bg_color(o, COL(color), 0);
    lv_obj_set_style_bg_opa(o, opa, 0);
    lv_obj_set_style_radius(o, radius, 0);
    lv_obj_clear_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    return o;
}

static lv_obj_t *num_label(lv_obj_t *parent, int x, int y, int w,
                           const lv_font_t *font, uint32_t color, const char *txt)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_pos(l, x, y);
    lv_obj_set_width(l, w);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, COL(color), 0);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(l, txt);
    return l;
}

/* ───────────────── 触摸事件 ───────────────── */

/* 前向声明：回调里要用 */
static void on_tile_clicked(lv_event_t *e);

/**
 * 通用：让一个对象"按下去有反应"
 * - 显式加 CLICKABLE（保险，base lv_obj 默认就有）
 * - PRESSED 状态换背景色 → 手指按下立刻能看到
 */
static void make_pressable(lv_obj_t *o, lv_event_cb_t cb, void *user_data)
{
    lv_obj_add_flag(o, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_color(o, COL(UI_C_PRESSED), LV_STATE_PRESSED);
    if (cb) lv_obj_add_event_cb(o, cb, LV_EVENT_CLICKED, user_data);
}

/** 意图格被点击：如果有链路就交给它，否则本地演示 */
static void on_tile_clicked(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    ui_icon_t kind = (ui_icon_t)(intptr_t)lv_event_get_user_data(e);
    if (s_intent_cb) {
        s_intent_cb(kind);      /* 真机：发指令，等回执再更新回执条 */
    } else {
        ui_main_set_result(kind, true);   /* 无链路：本地假回执，便于调试 UI */
    }
}

/** 点「更多」格：滑入抽屉页（不发送意图） */
static void on_more_clicked(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    ui_drawer_open();
}

/** 点回执条 → 操作历史（原"语音历史"，现在也记按钮动作）*/
static void on_receipt_clicked(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    ui_history_open();
}

/** 按住时盖住全屏的红色急停界面：大圆环进度 + 急停图标
 *  首次按下时创建，之后只复用；松手 / 触发只是隐藏。 */
static void estop_veil_build(void)
{
    if (s_estop_veil) return;

    s_estop_veil = box(s_scr, 0, 0, UI_W, UI_H, 0, 0x2B0D0D, LV_OPA_COVER);
    lv_obj_add_flag(s_estop_veil, LV_OBJ_FLAG_CLICKABLE);   /* 吃掉触摸，别点到底下 */

    s_estop_arc = lv_arc_create(s_estop_veil);
    lv_obj_set_pos(s_estop_arc, 40, 34);
    lv_obj_set_size(s_estop_arc, 160, 160);
    lv_arc_set_range(s_estop_arc, 0, (int16_t)ESTOP_HOLD_MS);
    lv_arc_set_value(s_estop_arc, 0);
    lv_obj_set_style_bg_opa(s_estop_arc, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_arc_width(s_estop_arc, 10, LV_PART_MAIN);
    lv_obj_set_style_arc_color(s_estop_arc, COL(0x3A1A1A), LV_PART_MAIN);
    lv_obj_set_style_arc_width(s_estop_arc, 10, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(s_estop_arc, COL(UI_C_DANGER), LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(s_estop_arc, LV_OPA_TRANSP, LV_PART_KNOB);
    lv_obj_clear_flag(s_estop_arc, LV_OBJ_FLAG_CLICKABLE);

    ui_icon_draw(s_estop_veil, UI_ICON_STOP, UI_W / 2, 112, 44, UI_C_TEXT);

    num_label(s_estop_veil, 0, 196, UI_W, &lv_font_cn_14,
              UI_C_DANGER, "急停");
    num_label(s_estop_veil, 0, 220, UI_W, &lv_font_cn_14,
              UI_C_DIM, "按住转满 · 松手取消");
}

/** 长按计时：进度环转满 2 秒才真正发急停 */
static void estop_timer_cb(lv_timer_t *t)
{
    (void)t;
    if (!s_estop_armed) return;

    uint32_t el = lv_tick_elaps(s_estop_t0);
    if (s_estop_arc) {
        int v = (el >= ESTOP_HOLD_MS) ? (int)ESTOP_HOLD_MS : (int)el;
        lv_arc_set_value(s_estop_arc, (int16_t)v);
    }
    if (el < ESTOP_HOLD_MS) return;

    s_estop_armed = false;
    s_estop_fired = true;
    if (s_estop_veil) lv_obj_add_flag(s_estop_veil, LV_OBJ_FLAG_HIDDEN);
    if (s_estop_hint) lv_label_set_text(s_estop_hint, "已发出急停");

    /* 走和意图格同一条通道：user_link 的 on_ui_intent → link_send_intent(STOP) = A99 */
    if (s_intent_cb) s_intent_cb(UI_ICON_STOP);
    else ui_main_set_result(UI_ICON_STOP, true);   /* 无链路：本地演示 */
}

/** 急停大按钮的按下/松开：按下弹红色急停界面，松手立刻消失、不到 2 秒不发 */
static void on_estop_press(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_PRESSED) {
        s_estop_armed = true;
        s_estop_fired = false;
        s_estop_t0 = lv_tick_get();
        estop_veil_build();
        if (s_estop_arc) lv_arc_set_value(s_estop_arc, 0);
        if (s_estop_veil) lv_obj_clear_flag(s_estop_veil, LV_OBJ_FLAG_HIDDEN);
        if (s_estop_hint) lv_label_set_text(s_estop_hint, "按住 2 秒…");
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        s_estop_armed = false;
        if (s_estop_veil) lv_obj_add_flag(s_estop_veil, LV_OBJ_FLAG_HIDDEN);
        if (!s_estop_fired && s_estop_hint) lv_label_set_text(s_estop_hint, "长按 2 秒");
    }
}

/**
 * 底部页面条：点击或左右滑动都进设置页。
 */
static void on_pagebar_released(lv_event_t *e)
{
    (void)e;
    ui_settings_open();
}

/* ── 整层背景的横向翻页 ──
 *
 * 为什么挂在"主界面这一层的父对象"上而不是每个控件上：
 *   时钟、日期、链路指示这些标签**不可点击**，手指落在它们上面时，
 *   LVGL 的命中测试会继续往上找，最终落到这一层 → 我们收到了事件。
 *   而落在意图格/回执条/急停按钮上时，那些控件自己是可点的，
 *   事件先被它们拿走，所以本层收不到 → **滑过按钮不会误翻页**。
 *
 * 也就是说：这一层天然就是"所有空白区域"的合并区（含整个时钟区），
 * 比原来那条 26px 的底部窄条好按得多，又不需要给子控件加事件冒泡。
 */
static int s_press_x = -1;

static void on_bg_pressed(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_PRESSED) return;
    lv_indev_t *indev = lv_indev_get_act();
    if (!indev) return;
    lv_point_t p;
    lv_indev_get_point(indev, &p);
    s_press_x = p.x;
}

static void on_bg_released(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_RELEASED) return;
    if (s_press_x < 0) return;

    int dx = 0;
    lv_indev_t *indev = lv_indev_get_act();
    if (indev) {
        lv_point_t p;
        lv_indev_get_point(indev, &p);
        dx = p.x - s_press_x;
    }
    s_press_x = -1;

    if (dx <= -UI_PAGE_SWIPE_PX) {          /* 向左滑 → 右页：设置 */
        ui_settings_open();
    } else if (dx >= UI_PAGE_SWIPE_PX) {    /* 向右滑 → 左页：日期 */
        ui_monitor_open();
    }
}

/** 格子下方的中文标注（图标语义变了，光看图标认不出来）*/
static void tile_label(lv_obj_t *card, const char *txt)
{
    lv_obj_t *l = lv_label_create(card);
    lv_obj_set_pos(l, 0, UI_TILE_SIZE - 18);
    lv_obj_set_width(l, UI_TILE_SIZE);
    lv_obj_set_style_text_font(l, &lv_font_cn_14, 0);
    lv_obj_set_style_text_color(l, COL(UI_C_DIM), 0);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(l, txt);
}

/** 一个意图格：66×66 圆角卡片 + 图标 + 中文标注（可点、有按下反馈） */
static lv_obj_t *tile(lv_obj_t *parent, int x, ui_icon_t kind, uint32_t color,
                      const char *label)
{
    lv_obj_t *card = box(parent, x, UI_TILE_Y, UI_TILE_SIZE, UI_TILE_SIZE,
                         UI_TILE_RADIUS, UI_C_CARD, LV_OPA_COVER);
    /* 图标上移 6px，把底部让给中文 */
    ui_icon_draw(card, kind, UI_TILE_SIZE / 2, UI_ICON_CY - 6, 30, color);
    tile_label(card, label);
    make_pressable(card, on_tile_clicked, (void *)(intptr_t)kind);
    return card;
}

/** 「更多」格：外形一样，但点它是跳转而不是发意图 */
static lv_obj_t *tile_more(lv_obj_t *parent, int x)
{
    lv_obj_t *card = box(parent, x, UI_TILE_Y, UI_TILE_SIZE, UI_TILE_SIZE,
                         UI_TILE_RADIUS, UI_C_CARD, LV_OPA_COVER);
    ui_icon_draw(card, UI_ICON_GRID, UI_TILE_SIZE / 2, UI_ICON_CY - 6, 30, UI_C_ACCENT);
    tile_label(card, "更多");
    make_pressable(card, on_more_clicked, NULL);
    return card;
}

/** 重画结果回执（清空容器再画，只有 2 个对象，代价可接受） */
static void result_repaint(void)
{
    if (!s_res_slot_intent) return;
    lv_obj_clean(s_res_slot_intent);
    lv_obj_clean(s_res_slot_status);
    ui_icon_draw(s_res_slot_intent, s_res_intent, RESULT_ICON_SZ / 2 + 1,
                 RESULT_ICON_SZ / 2, RESULT_ICON_SZ, s_res_intent_col);
    ui_icon_draw(s_res_slot_status,
                 s_res_ok ? UI_ICON_OK : UI_ICON_CROSS,
                 RESULT_ICON_SZ / 2 + 1, RESULT_ICON_SZ / 2, RESULT_ICON_SZ,
                 s_res_ok ? UI_C_ACCENT : UI_C_DANGER);
}

/* ───────────────── 对外接口 ───────────────── */

void ui_main_build(lv_obj_t *parent)
{
    /* parent 可以是独立屏幕，也可以是 ui_stage 里的一个层 */
    s_scr = parent;
    lv_obj_remove_style_all(parent);
    lv_obj_set_size(parent, UI_W, UI_H);
    lv_obj_set_style_bg_color(parent, COL(UI_C_BG), 0);
    lv_obj_set_style_bg_opa(parent, LV_OPA_COVER, 0);
    lv_obj_clear_flag(parent, LV_OBJ_FLAG_SCROLLABLE);

    /* 时钟：真实值由 user_clock 的 1s 定时器写入；未对时前显示占位符 */
    s_lbl_time = num_label(s_scr, 0, UI_TIME_Y, UI_W, UI_FONT_NUM44,
                           UI_C_TEXT, "--:--");

    /* 链路状态：右上角小圆点 + 字母（时钟居中，右上角是空的）*/
    s_link_dot = box(s_scr, UI_LINK_DOT_X, UI_LINK_DOT_Y, UI_LINK_DOT_SZ,
                     UI_LINK_DOT_SZ, UI_LINK_DOT_SZ / 2, UI_C_DIM, LV_OPA_COVER);
    s_link_txt = num_label(s_scr, UI_LINK_TXT_X, UI_LINK_TXT_Y, UI_LINK_TXT_W,
                           UI_FONT_NUM14, UI_C_DIM, "");
    s_link_shown = UI_LINK_NONE;

    /* 日期：纯数字，例如 "10/20"（不需要字库） */
    s_lbl_date = num_label(s_scr, 0, UI_DATE_Y, UI_W, UI_FONT_NUM14,
                           UI_C_DIM, "--/--");

    /* 结果回执：一张卡片 + 左意图图标 + 右状态图标 */
    lv_obj_t *res = box(s_scr, UI_RESULT_X, UI_RESULT_Y, UI_RESULT_W, UI_RESULT_H,
                        UI_RESULT_RADIUS, UI_C_CARD, LV_OPA_COVER);

    s_res_slot_intent = box(res, 8, (UI_RESULT_H - RESULT_ICON_SZ) / 2,
                            RESULT_ICON_SZ, RESULT_ICON_SZ, 0,
                            UI_C_CARD, LV_OPA_TRANSP);
    s_res_slot_status = box(res, UI_RESULT_W - 8 - RESULT_ICON_SZ,
                            (UI_RESULT_H - RESULT_ICON_SZ) / 2,
                            RESULT_ICON_SZ, RESULT_ICON_SZ, 0,
                            UI_C_CARD, LV_OPA_TRANSP);
    /* 回执文字：塞在两个图标中间的空位里（宽 152px ≈ 10 个汉字）*/
    s_lbl_reply = lv_label_create(res);
    lv_obj_set_pos(s_lbl_reply, 32, 7);   /* 字库墨迹在行框 0..14，y=7 时视觉居中 */
    lv_obj_set_size(s_lbl_reply, UI_RESULT_W - 64, RESULT_ICON_SZ);
    lv_obj_set_style_text_font(s_lbl_reply, &lv_font_cn_14, 0);
    lv_obj_set_style_text_color(s_lbl_reply, COL(UI_C_DIM), 0);
    lv_obj_set_style_text_align(s_lbl_reply, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(s_lbl_reply, LV_LABEL_LONG_DOT);   /* 太长省略，不换行 */
    lv_label_set_text(s_lbl_reply, "");

    result_repaint();

    /* 回执条 = 语音历史入口（不新增按钮，复用已有元素：
       用户看到"刚才那条结果"时，自然想点开看更多）*/
    lv_obj_add_flag(res, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_color(res, COL(UI_C_PRESSED), LV_STATE_PRESSED);
    lv_obj_add_event_cb(res, on_receipt_clicked, LV_EVENT_CLICKED, NULL);

    /* 3 个意图格：只放最常用的两个 + 「更多」
       （拓展指令都在抽屉里，避免和抽屉重复）*/
    /* 工业语义（2026-11-30）：泵 / 加热 / 更多
     * 动作码映射见 user_link.c 的 link_code_of()：A21 泵、A22 加热 */
    tile(s_scr, UI_TILE_X0,                UI_ICON_PUMP, UI_C_ACCENT, "泵");
    tile(s_scr, UI_TILE_X0 + UI_TILE_STEP, UI_ICON_HEAT, UI_C_WARN,   "加热");
    tile_more(s_scr, UI_TILE_X0 + UI_TILE_STEP * 2);

    /* 急停大按钮：长按 2 秒触发（原来是麦克风按钮，语音已停用 2026-12-16）*/
    lv_obj_t *btn = box(s_scr, UI_BTN_X, UI_BTN_Y, UI_BTN_W, UI_BTN_H,
                        UI_BTN_RADIUS, UI_C_BTN, LV_OPA_COVER);
    lv_obj_set_style_border_color(btn, COL(UI_C_DANGER), 0);
    lv_obj_set_style_border_width(btn, UI_BTN_BORDER, 0);
    ui_icon_draw(btn, UI_ICON_STOP, 38, UI_BTN_H / 2, 30, UI_C_DANGER);
    {
        lv_obj_t *t1 = lv_label_create(btn);
        lv_obj_set_pos(t1, 64, 8);
        lv_obj_set_style_text_font(t1, &lv_font_cn_14, 0);
        lv_obj_set_style_text_color(t1, COL(UI_C_DANGER), 0);
        lv_label_set_text(t1, "急停");

        s_estop_hint = lv_label_create(btn);
        lv_obj_set_pos(s_estop_hint, 64, 30);
        lv_obj_set_style_text_font(s_estop_hint, &lv_font_cn_14, 0);
        lv_obj_set_style_text_color(s_estop_hint, COL(UI_C_DIM), 0);
        lv_label_set_text(s_estop_hint, "长按 2 秒");
    }
    /* 按下反馈 + 事件：按下开始计时、松开取消（长按由 50ms 定时器判定）*/
    lv_obj_add_flag(btn, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_color(btn, COL(UI_C_PRESSED), LV_STATE_PRESSED);
    lv_obj_set_style_border_width(btn, UI_BTN_BORDER + 1, LV_STATE_PRESSED);
    lv_obj_add_event_cb(btn, on_estop_press, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(btn, on_estop_press, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(btn, on_estop_press, LV_EVENT_PRESS_LOST, NULL);
    if (!s_estop_timer) s_estop_timer = lv_timer_create(estop_timer_cb, 50, NULL);

    /* 底部页面条：三个圆点（中间=本页）+ 两侧箭头。
       点一下或横向滑动 → 左右翻页（左=更多指令，右=设置）。 */
    lv_obj_t *pbar = box(s_scr, 0, UI_PAGEBAR_Y, UI_W, UI_PAGEBAR_H, 0,
                         UI_C_BG, LV_OPA_TRANSP);
    ui_page_dots(pbar, UI_PAGEBAR_H, 1);
    num_label(pbar, 8, (UI_PAGEBAR_H - 16) / 2, 16, UI_FONT_NUM14, UI_C_DIM, "<");
    num_label(pbar, UI_W - 26, (UI_PAGEBAR_H - 16) / 2, 16, UI_FONT_NUM14,
              UI_C_DIM, ">");
    lv_obj_add_flag(pbar, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(pbar, on_pagebar_released, LV_EVENT_RELEASED, NULL);

    /* 整层背景也能横向翻页（覆盖时钟/日期/空白区，见上面 on_bg_* 的说明）。
       必须放在最后：让这一层的可点性只兜住"没被任何子控件接走"的触点。 */
    lv_obj_add_flag(parent, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(parent, on_bg_pressed,  LV_EVENT_PRESSED,  NULL);
    lv_obj_add_event_cb(parent, on_bg_released, LV_EVENT_RELEASED, NULL);
}

/** 独立屏幕版本（一般不用了：开机走 ui_stage）*/
lv_obj_t *ui_main_create(void)
{
    lv_obj_t *scr = lv_obj_create(NULL);
    ui_main_build(scr);
    return scr;
}

void ui_main_set_intent_cb(ui_intent_cb_t cb)
{
    s_intent_cb = cb;
}

ui_intent_cb_t ui_main_get_intent_cb(void)
{
    return s_intent_cb;
}

void ui_main_set_text_cb(ui_text_cb_t cb)
{
    s_text_cb = cb;
}

ui_text_cb_t ui_main_get_text_cb(void)
{
    return s_text_cb;
}

void ui_main_set_mic_cb(ui_mic_cb_t cb)
{
    s_mic_cb = cb;
}

ui_mic_cb_t ui_main_get_mic_cb(void)
{
    return s_mic_cb;
}

void ui_main_set_result(ui_icon_t intent, bool ok)
{
    s_res_intent = intent;
    s_res_ok = ok;
    s_res_intent_col = ok ? UI_C_TEXT : UI_C_DIM;
    result_repaint();

    /* 抽屉可能正开着：把回执也送到它顶部的小反馈槽 */
    ui_drawer_set_result(intent, ok);

    /* 状态页正开着（语音流程）：转到全屏结果，1.2 秒后自动返回 */
    if (ui_status_visible()) {
        ui_status_show_result(intent, ok, UI_ST_HOLD_MS);
    }
}

void ui_main_set_reply(const char *text)
{
    if (!s_lbl_reply) return;
    lv_label_set_text(s_lbl_reply, (text && text[0]) ? text : "");
}

void ui_main_set_link(ui_link_t link)
{
    if (link == s_link_shown) return;      /* 状态没变就不重绘（可高频调用）*/
    s_link_shown = link;

    uint32_t col;
    const char *txt;
    switch (link) {
    case UI_LINK_USB: col = UI_C_ACCENT; txt = "U"; break;   /* 青：USB 在线 */
    case UI_LINK_BT:  col = UI_C_INFO;   txt = "B"; break;   /* 蓝：蓝牙在线 */
    default:          col = UI_C_DIM;    txt = "";  break;   /* 灰：离线 */
    }
    if (s_link_dot) lv_obj_set_style_bg_color(s_link_dot, COL(col), 0);
    if (s_link_txt) {
        lv_obj_set_style_text_color(s_link_txt, COL(col), 0);
        lv_label_set_text(s_link_txt, txt);
    }
}

void ui_main_set_time(const char *time_str, const char *date_str)
{
    if (s_lbl_time && time_str) lv_label_set_text(s_lbl_time, time_str);
    if (s_lbl_date && date_str) lv_label_set_text(s_lbl_date, date_str);
}
