/**
 * @file    ui_drawer.c
 * @brief   抽屉页实现 · LVGL 8.2
 *
 * 设计约定（v5）
 * - 主界面已经有「播放/暂停」「下一首」，抽屉只放**拓展指令**，不重复
 * - 抽屉为 3 列 × 2 行 = 6 格
 * - 点指令后**留在抽屉**，不跳回主界面；反馈显示在顶部条右侧的小槽里
 * - 返回键固定在顶部条左侧
 */
#include "ui_drawer.h"

#include <stdint.h>

#include "ui_icons.h"
#include "ui_main.h"
#include "ui_stage.h"
#include "ui_theme.h"

#define COL(c) lv_color_hex(c)

LV_FONT_DECLARE(lv_font_cn_14);   /* 格子下方的中文标注 */

#define FB_ICON_SZ UI_DRW_FB_ICON_SZ

static lv_obj_t *s_drawer   = NULL;
static lv_obj_t *s_fb_intent = NULL;   /* 顶部反馈：刚点的意图图标 */
static lv_obj_t *s_fb_dot    = NULL;   /* 顶部反馈：结果圆点（绿/红）*/

/* 超时守卫：点了指令但没等到回执（网关没开/串口掉了/指令丢了），
   3 秒后显示 ✗——否则用户只看到"一直没反应"，无从判断是没执行还是没回复。 */
static bool      s_fb_waiting = false;
static uint32_t  s_fb_tick    = 0;
static ui_icon_t s_fb_kind    = UI_ICON_MOON;

/* ───────────────── 工具 ───────────────── */

static lv_obj_t *dbox(lv_obj_t *parent, int x, int y, int w, int h, int radius,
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

/**
 * 可点击 + 有按下反馈
 * ⚠️ 一定要给常态 bg_opa（哪怕跟背景同色），否则按下态只改颜色、透明度还是 0，
 *    看起来就是"没反馈"——返回键之前就踩了这个坑。
 */
static void dpressable(lv_obj_t *o, lv_event_cb_t cb, void *user_data)
{
    lv_obj_add_flag(o, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(o, COL(UI_C_CARD), 0);            /* 与顶部条同色，平时看不出 */
    lv_obj_set_style_bg_color(o, COL(UI_C_PRESSED), LV_STATE_PRESSED);
    if (cb) lv_obj_add_event_cb(o, cb, LV_EVENT_CLICKED, user_data);
}

/** 透明的图标槽：重画时只需 lv_obj_clean(槽) 再画图标 */
static void slot(lv_obj_t **out, lv_obj_t *parent, int x, int y, int size)
{
    *out = dbox(parent, x, y, size, size, 0, UI_C_CARD, LV_OPA_TRANSP);
}

/* ───────────────── 顶部反馈 ───────────────── */

/**
 * 重画顶部小反馈：左边意图图标，右边一个结果圆点
 *
 * 三种状态在视觉上必须一眼可分：
 *   state = -1  已发出、等回执 → **淡灰点**（说明"点到了、发出去了"）
 *   state =  0  失败 / 超时    → 红点
 *   state =  1  成功           → 绿点
 *
 * 之前等待态是完全不显示点，导致"刚点下"几乎没有可见反馈，容易以为没点上。
 */
static void fb_repaint(ui_icon_t kind, int state)
{
    if (!s_fb_intent) return;
    lv_obj_clean(s_fb_intent);

    ui_icon_draw(s_fb_intent, kind, FB_ICON_SZ / 2, FB_ICON_SZ / 2,
                 FB_ICON_SZ, state < 0 ? UI_C_DIM : UI_C_TEXT);

    if (!s_fb_dot) return;
    uint32_t dot_color = (state < 0) ? UI_C_DIM
                       : (state ? UI_C_ACCENT : UI_C_DANGER);
    lv_obj_set_style_bg_color(s_fb_dot, COL(dot_color), 0);
    lv_obj_set_style_bg_opa(s_fb_dot, LV_OPA_COVER, 0);
}

/** 超时守卫：常驻 200ms 轮询，靠 flag 判断，避免反复建/删定时器 */
static void fb_timer_cb(lv_timer_t *t)
{
    (void)t;
    if (!s_fb_waiting) return;
    if (lv_tick_elaps(s_fb_tick) < UI_DRW_FB_TIMEOUT_MS) return;

    s_fb_waiting = false;
    fb_repaint(s_fb_kind, 0);        /* 超时 → 按失败显示红叉 */
}

/* ───────────────── 事件 ───────────────── */

/** 点了某个意图格：发出去、留在本页，顶部先显示"等待"，回执到了再变 ✓/✗ */
static void fire_intent(ui_icon_t kind)
{
    ui_intent_cb_t cb = ui_main_get_intent_cb();

    s_fb_kind    = kind;
    s_fb_tick    = lv_tick_get();
    s_fb_waiting = true;

    fb_repaint(kind, -1);            /* 立刻给"已受理"的视觉反馈 */

    if (cb) {
        cb(kind);                    /* 真机：发 OV+AI=，等回执 */
    } else {
        ui_main_set_result(kind, true);   /* 无链路：本地假回执（会回调到这里）*/
    }
    /* 注意：**不切页**，留在抽屉里继续操作 */
}

static void on_intent_clicked(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    fire_intent((ui_icon_t)(intptr_t)lv_event_get_user_data(e));
}

/* ── 抽屉里的急停格：同样长按 2 秒（和主界面大按钮一致）──
 * 规则不能一个入口长按、一个入口单击 —— 手掌扫过就停机。 */
static uint32_t s_stop_t0 = 0;
static bool s_stop_armed = false;

static void stop_timer_cb(lv_timer_t *t)
{
    (void)t;
    if (!s_stop_armed) return;
    if (lv_tick_elaps(s_stop_t0) < 2000U) return;
    s_stop_armed = false;
    fire_intent(UI_ICON_STOP);
}

static void on_stop_press(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_PRESSED) {
        s_stop_armed = true;
        s_stop_t0 = lv_tick_get();
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        s_stop_armed = false;       /* 松手取消 */
    }
}

/** 点了返回：回主界面
 *  ⚠️ 动画方向用 MOVE_LEFT：抽屉现在是三页里最左边那一页，
 *     回主界面＝整屏向左推（和"从主界面右滑过来"对称）。 */
static void on_back_clicked(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    ui_stage_show_home(LV_SCR_LOAD_ANIM_MOVE_LEFT);
}

/* 背景向左滑 → 回主界面（与主界面"右滑进这里"对称）。
   抽屉格子和返回键自己是可点的，事件先被它们拿走，不会误翻页。 */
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

    if (dx <= -UI_PAGE_SWIPE_PX) {          /* 向左滑 → 回主界面 */
        ui_stage_show_home(LV_SCR_LOAD_ANIM_MOVE_LEFT);
    }
}

/* ───────────────── 构建 ───────────────── */

typedef struct {
    ui_icon_t icon;
    uint32_t  color;
    const char *label;      /* 格子下方的中文标注（图标看不懂就靠它）*/
} drw_item_t;

/* 6 个拓展指令（主界面已占用 A21 进料泵、A22 加热）
 *
 * 排布按"安全 → 阀 → 查询"分组：
 *   第 1 行：急停 / 报警确认 / AI恢复
 *   第 2 行：进气阀 / 查询工况 / 排气阀
 *
 * 历史改动（2026-12-12，都是真机上暴露出来的）：
 *   1) 复位原来用 UI_ICON_BACK（←），和抽屉左上角的返回键**同形** →
 *      现场按了返回，A26 一次都没发出去。换成 UI_ICON_RESET（电源符）。
 *   2) 补上排气阀 A27。设备侧一直有 out_open/out_close，但界面上没入口，
 *      气体一旦超标就再也降不下来（实测 78ppm 卡死）。
 *      挤掉的是原来第 6 格的"语音"——主界面那个大麦克风按钮已经够用，
 *      抽屉里这一格是重复入口。
 *
 * 2026-12-25 两处改动：
 *   3) 每格加中文标注 —— 光有图标用户看不懂（用户原话）。
 *   4) 第 3 格从"复位"改成"AI恢复"（A28）：按下后由手机/电脑的 AI 读当前工况，
 *      自动执行该补的补、该排的排，直到回到正常工况。
 *      设备侧那个"直接复位"挪到仿真器面板上，人工用。 */
static const drw_item_t k_items[6] = {
    { UI_ICON_STOP,    UI_C_DANGER, "急停"     },   /* A99 */
    { UI_ICON_OK,      UI_C_TEXT,   "报警确认" },   /* A25 */
    { UI_ICON_RESET,   UI_C_ACCENT, "AI恢复"   },   /* A28 */
    { UI_ICON_VALVE,   UI_C_TEXT,   "进气阀"   },   /* A23 */
    { UI_ICON_LIST,    UI_C_TEXT,   "查询"     },   /* A24 */
    { UI_ICON_EXHAUST, UI_C_ACCENT, "排气阀"   },   /* A27 */
};

/** 格子下方的中文标注（2026-12-25 加：只有图标用户看不懂）*/
static void drw_label(lv_obj_t *card, const char *txt)
{
    lv_obj_t *l = lv_label_create(card);
    lv_obj_set_pos(l, 0, UI_DRW_LABEL_Y);
    lv_obj_set_width(l, UI_DRW_W);
    lv_obj_set_style_text_font(l, &lv_font_cn_14, 0);
    lv_obj_set_style_text_color(l, COL(UI_C_TEXT), 0);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(l, txt);
}

lv_obj_t *ui_drawer_create(void)
{
    if (s_drawer) return s_drawer;

    s_drawer = lv_obj_create(NULL);
    lv_obj_remove_style_all(s_drawer);
    lv_obj_set_size(s_drawer, UI_W, UI_H);
    lv_obj_set_style_bg_color(s_drawer, COL(UI_C_BG), 0);
    lv_obj_set_style_bg_opa(s_drawer, LV_OPA_COVER, 0);
    lv_obj_clear_flag(s_drawer, LV_OBJ_FLAG_SCROLLABLE);

    /* ── 顶部条：左返回、右反馈 ── */
    dbox(s_drawer, 0, 0, UI_W, UI_DRW_TOP_H, 0, UI_C_CARD, LV_OPA_COVER);

    /* 返回键：常态底色=顶部条同色（看不出），按下变亮一档 → 有明确反馈 */
    lv_obj_t *back = dbox(s_drawer, UI_BACK_X, UI_BACK_Y,
                          UI_BACK_SIZE, UI_BACK_SIZE, 8,
                          UI_C_CARD, LV_OPA_COVER);
    ui_icon_draw(back, UI_ICON_BACK, UI_BACK_SIZE / 2, UI_BACK_SIZE / 2,
                 UI_BACK_SIZE - 2, UI_C_TEXT);
    dpressable(back, on_back_clicked, NULL);

    slot(&s_fb_intent, s_drawer, UI_DRW_FB_X, UI_DRW_FB_Y, FB_ICON_SZ);

    /* 结果圆点：默认透明（等待中不显示），有结果才点亮 */
    s_fb_dot = dbox(s_drawer, UI_DRW_DOT_X, UI_DRW_DOT_Y,
                    UI_DRW_DOT_SZ, UI_DRW_DOT_SZ, LV_RADIUS_CIRCLE,
                    UI_C_ACCENT, LV_OPA_TRANSP);

    /* 超时守卫（常驻，200ms 一次）*/
    lv_timer_create(fb_timer_cb, 200, NULL);
    /* 急停长按计时（50ms 一次）*/
    lv_timer_create(stop_timer_cb, 50, NULL);

    /* ── 3×2 指令格 ── */
    for (int i = 0; i < 6; i++) {
        int col = i % 3;
        int row = i / 3;
        int x = UI_DRW_X0 + col * UI_DRW_STEP_X;
        int y = UI_DRW_Y0 + row * UI_DRW_STEP_Y;

        lv_obj_t *card = dbox(s_drawer, x, y, UI_DRW_W, UI_DRW_H,
                              UI_DRW_RADIUS, UI_C_CARD, LV_OPA_COVER);
        ui_icon_draw(card, k_items[i].icon, UI_DRW_W / 2, UI_DRW_ICON_CY,
                     UI_DRW_ICON_SZ, k_items[i].color);
        drw_label(card, k_items[i].label);
        if (k_items[i].icon == UI_ICON_STOP) {
            /* 急停格：长按 2 秒才发（普通 CLICKED 会一点就炸）*/
            lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_set_style_bg_color(card, COL(UI_C_PRESSED), LV_STATE_PRESSED);
            lv_obj_add_event_cb(card, on_stop_press, LV_EVENT_PRESSED, NULL);
            lv_obj_add_event_cb(card, on_stop_press, LV_EVENT_RELEASED, NULL);
            lv_obj_add_event_cb(card, on_stop_press, LV_EVENT_PRESS_LOST, NULL);
        } else {
            dpressable(card, on_intent_clicked, (void *)(intptr_t)k_items[i].icon);
        }
    }

    /* ── 底部页面条：三个圆点（本页在最左）+ 右侧 ">" ──
       位置 227~280 本来就是空的（格子结束在 227）。 */
    lv_obj_t *pbar = dbox(s_drawer, 0, UI_PAGEBAR_Y, UI_W, UI_PAGEBAR_H, 0,
                          UI_C_BG, LV_OPA_TRANSP);
    ui_page_dots(pbar, UI_PAGEBAR_H, 0);
    lv_obj_t *rg = dbox(pbar, UI_W - 26, (UI_PAGEBAR_H - 16) / 2, 16, 16, 0,
                        UI_C_BG, LV_OPA_TRANSP);
    lv_obj_t *rgl = lv_label_create(rg);
    lv_obj_set_style_text_font(rgl, UI_FONT_NUM14, 0);
    lv_obj_set_style_text_color(rgl, lv_color_hex(UI_C_DIM), 0);
    lv_label_set_text(rgl, ">");

    /* 整层背景：向左滑回主界面（放最后，只兜住没被格子接走的触点）*/
    lv_obj_add_flag(s_drawer, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_drawer, on_bg_pressed,  LV_EVENT_PRESSED,  NULL);
    lv_obj_add_event_cb(s_drawer, on_bg_released, LV_EVENT_RELEASED, NULL);

    return s_drawer;
}
void ui_drawer_set_result(ui_icon_t kind, bool ok)
{
    if (!s_drawer) return;              /* 抽屉还没建过，忽略 */
    s_fb_waiting = false;               /* 回执到了，撤销超时守卫 */
    fb_repaint(kind, ok ? 1 : 0);
}

void ui_drawer_keep_waiting(void)
{
    if (!s_drawer || !s_fb_waiting) return;
    s_fb_tick = lv_tick_get();          /* 重新计时：现在等的是人，不是设备 */
}

void ui_drawer_open(void)
{
    lv_obj_t *scr = ui_drawer_create();
    lv_scr_load_anim(scr, LV_SCR_LOAD_ANIM_MOVE_RIGHT, 200, 0, false);
}
