/**
 * @file    ui_confirm.c
 * @brief   确认卡实现 · LVGL 8.2
 *
 * 为什么要有这张卡（设计文档 §4.1「人在回路」）
 * ------------------------------------------------
 *     ① 手表按键 → 发意图（OV+AI=<id>,<code>）
 *     ② 手机评估：硬联锁拒绝 → 直接回执说明原因（守门员，不弹卡）
 *                  可执行但要人拍板 → 回提案（OV+AP），不发指令
 *     ③ 手表弹出这张卡：动作名 + AI 依据 + 【取消】【确认】
 *     ④ 人点【确认】→ 补发带 OK 的意图，动作这时才真正下发
 *
 *   AI 的产出是"可解释的提议"，不是"替人做决定"——出得了事能追到人。
 *
 * 实现要点
 * --------
 * · 卡片是**覆盖层**，建在 lv_scr_act() 上，不切屏：不涉及返回栈，
 *   也不打扰主界面/抽屉自己的横滑导航（这三页是独立屏幕）。
 * · 遮罩自己 CLICKABLE，把触摸全吃掉：卡片在时不能误点下面的格子。
 * · 15 秒没人理 = 取消，并给手机发 NO，避免卡片糊在屏幕上挡住工况。
 *   （手机侧的超时是 20 秒，留 5 秒余量，正常情况下手表先走。）
 */
#include "ui_confirm.h"

#include "lvgl.h"
#include "ui_icons.h"
#include "ui_theme.h"

LV_FONT_DECLARE(lv_font_cn_14);

#define COL(c) lv_color_hex(c)

/* 卡片几何：240×280 屏居中偏上，给下面的底部提示留白 */
#define C_W         216
#define C_H         168
#define C_X         ((UI_W - C_W) / 2)
#define C_Y         52
#define C_PAD       16
#define C_BTN_W     88
#define C_BTN_H     36
#define C_BTN_Y     (C_H - C_PAD - C_BTN_H)
#define C_TITLE_Y   (C_PAD + 4)
#define C_BODY_Y    (C_PAD + 36)
#define C_TIMEOUT_MS 15000UL

static lv_obj_t *s_mask  = NULL;
static lv_timer_t *s_timer = NULL;
static ui_icon_t s_kind  = UI_ICON_HEAT;
static uint32_t  s_opened = 0;

static ui_confirm_cb_t s_cb = NULL;

/* ───────────────── 工具 ───────────────── */

static lv_obj_t *cbox(lv_obj_t *parent, int x, int y, int w, int h, int radius,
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

static lv_obj_t *clabel(lv_obj_t *parent, int x, int y, int w,
                        lv_text_align_t align, uint32_t color, const char *txt)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_pos(l, x, y);
    lv_obj_set_width(l, w);
    lv_obj_set_style_text_font(l, &lv_font_cn_14, 0);
    lv_obj_set_style_text_color(l, COL(color), 0);
    lv_obj_set_style_text_align(l, align, 0);
    lv_label_set_text(l, txt);
    return l;
}

/** 中文按钮：底色 + 居中文字 + 按下变色 */
static lv_obj_t *cbtn(lv_obj_t *parent, int x, int y, int w, const char *txt,
                      uint32_t bg, uint32_t fg, lv_event_cb_t cb)
{
    lv_obj_t *b = cbox(parent, x, y, w, C_BTN_H, 12, bg, LV_OPA_COVER);
    lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_color(b, COL(UI_C_PRESSED), LV_STATE_PRESSED);
    if (cb) lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *l = clabel(b, 0, (C_BTN_H - 14) / 2, w, LV_TEXT_ALIGN_CENTER, fg, txt);
    (void)l;
    return b;
}

/** 动作中文名：卡片标题只写"要干什么"，不写码 */
static const char *intent_name(ui_icon_t kind)
{
    switch (kind) {
    case UI_ICON_HEAT:    return "加热器 启动";
    case UI_ICON_PUMP:    return "进料泵 启动";
    case UI_ICON_RESET:   return "AI 自动恢复";
    case UI_ICON_VALVE:   return "进气阀";
    case UI_ICON_EXHAUST: return "排气阀";
    case UI_ICON_STOP:    return "急停";
    case UI_ICON_OK:      return "报警确认";
    case UI_ICON_LIST:    return "查询工况";
    default:              return "指令确认";
    }
}

/* ───────────────── 结束与回调 ───────────────── */

/** 收起卡片并通知上层（确认 / 取消都走这里，超时也算取消）*/
static void finish(bool confirmed)
{
    if (!s_mask) return;
    ui_confirm_close();
    if (s_cb) s_cb(s_kind, confirmed);
}

static void on_ok(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    finish(true);
}

static void on_cancel(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    finish(false);
}

/** 超时守卫：常驻 500ms 轮询，卡片关着时几乎零成本 */
static void guard_timer_cb(lv_timer_t *t)
{
    (void)t;
    if (!s_mask) return;
    if (lv_tick_elaps(s_opened) < C_TIMEOUT_MS) return;
    finish(false);            /* 没人理 = 取消，别让卡一直挡着工况 */
}

/* ───────────────── 对外接口 ───────────────── */

void ui_confirm_set_cb(ui_confirm_cb_t cb)
{
    s_cb = cb;
}

bool ui_confirm_is_open(void)
{
    return s_mask != NULL;
}

void ui_confirm_close(void)
{
    if (!s_mask) return;
    /* ⚠️ 必须用 del_async，不能直接 lv_obj_del：
     *    这个函数会被按钮自己的 CLICKED 回调调用，同步删掉按钮的祖先之后，
     *    LVGL 回到事件循环里还会去碰那个已释放的对象 → 死机/花屏。
     *    del_async 把释放推迟到本次 lv_timer_handler 结束，是官方给的解法。 */
    lv_obj_del_async(s_mask); /* 子对象（卡片/按钮/文字）随之释放 */
    s_mask = NULL;
}

void ui_confirm_show(ui_icon_t kind, int level, const char *text)
{
    ui_confirm_close();       /* 同一时刻只留一张卡 */

    if (!s_timer) s_timer = lv_timer_create(guard_timer_cb, 500, NULL);

    s_kind   = kind;
    s_opened = lv_tick_get();

    /* ── 遮罩：吞掉所有触摸，卡片在时点不到下面的格子 ── */
    s_mask = cbox(lv_scr_act(), 0, 0, UI_W, UI_H, 0, 0x000000, LV_OPA_60);
    lv_obj_add_flag(s_mask, LV_OBJ_FLAG_CLICKABLE);

    /* ── 卡片 ── */
    lv_obj_t *card = cbox(s_mask, C_X, C_Y, C_W, C_H, 16, UI_C_CARD, LV_OPA_COVER);

    /* 标题行：动作图标 + 中文名（颜色按风险等级）*/
    uint32_t tone = (level >= 2) ? UI_C_DANGER
                  : (level == 1) ? UI_C_WARN
                                 : UI_C_ACCENT;
    lv_obj_t *ic = cbox(card, C_PAD, C_PAD - 2, 28, 28, 0, UI_C_CARD, LV_OPA_TRANSP);
    ui_icon_draw(ic, kind, 14, 14, 26, tone);
    clabel(card, C_PAD + 36, C_TITLE_Y, C_W - C_PAD * 2 - 36,
           LV_TEXT_ALIGN_LEFT, UI_C_TEXT, intent_name(kind));

    /* 依据文字：AI 说什么就显示什么，不做二次加工（可解释性靠它）*/
    lv_obj_t *body = clabel(card, C_PAD, C_BODY_Y, C_W - C_PAD * 2,
                            LV_TEXT_ALIGN_LEFT,
                            (level >= 2) ? UI_C_DANGER
                          : (level == 1) ? UI_C_WARN
                                         : UI_C_TEXT,
                            text ? text : "");
    lv_label_set_long_mode(body, LV_LABEL_LONG_WRAP);
    lv_obj_set_height(body, C_BTN_Y - C_BODY_Y - 6);

    /* ── 按钮 ──
       拒绝（level>=2）：只给"知道了"——AI 说不能干就不给确认键，
       否则卡片等于把责任推回给人。 */
    if (level >= 2) {
        cbtn(card, (C_W - 120) / 2, C_BTN_Y, 120, "知道了",
             UI_C_PRESSED, UI_C_TEXT, on_cancel);
    } else {
        cbtn(card, C_PAD, C_BTN_Y, C_BTN_W, "取消",
             UI_C_PRESSED, UI_C_TEXT, on_cancel);
        cbtn(card, C_W - C_PAD - C_BTN_W, C_BTN_Y, C_BTN_W, "确认",
             UI_C_ACCENT, UI_C_BG, on_ok);
    }
}
