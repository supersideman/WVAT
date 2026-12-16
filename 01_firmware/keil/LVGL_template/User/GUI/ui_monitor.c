/**
 * @file    ui_monitor.c
 * @brief   监控页 · LVGL 8.2
 *
 * 三页横向导航里最左边那页（取代原来的日期页）：
 *
 *   ┌─────────────────────────────┐
 *   │ 18:14 · 11/30               │  顶部小字（时间/日期）
 *   │                             │
 *   │   68        2.4             │  温度(44pt)    压力(44pt)
 *   │   ℃        MPa              │
 *   │                             │
 *   │ 液位 55%   气体 12ppm        │  14px 中文
 *   │ ┌─────────────────────────┐ │
 *   │ │      运行正常            │ │  报警条（绿）/ 报警文字（红）
 *   │ └─────────────────────────┘ │
 *   │ 泵 开 · 加热 停 · 进气 开    │  执行器状态
 *   │                             │
 *   │   ○ ● ○        >            │  页面圆点
 *   └─────────────────────────────┘
 *
 * 数据来源：user_link 的 link_get_io()（手机网关 1 秒推一次）。
 * 超过 5 秒没收到新工况 → 顶部报警条变红显示"失去监控"，
 * 这是"人员禁入"场景里最重要的一条提示：**看不见 = 危险**。
 */
#include "ui_monitor.h"

#include <stdio.h>

#include "main.h"          /* HAL_GetTick */
#include "lvgl.h"
#include "ui_icons.h"
#include "ui_stage.h"
#include "ui_theme.h"
#include "user_link.h"

LV_FONT_DECLARE(lv_font_cn_14);

#define COL(c) lv_color_hex(c)

/* 布局 */
#define M_TOP_Y       4      /* 时间/日期小字 */
#define M_TEMP_Y      24     /* 温度大字顶边 */
#define M_UNIT_Y      72     /* 单位小字 */
#define M_ROW2_Y      92     /* 液位/气体 */
#define M_ALARM_Y     112    /* 报警条 */
#define M_ALARM_H     30
#define M_ACT_Y       150    /* 执行器状态 */
#define M_WX_Y        172    /* 天气 */
#define M_AI_Y        192    /* AI 预警 */

#define M_STALE_MS    5000UL /* 超过这么久没新工况就算失去监控 */

static lv_obj_t *s_scr = NULL;
static bool      s_visible = false;

static lv_obj_t *s_lbl_time  = NULL;
static lv_obj_t *s_lbl_temp  = NULL;
static lv_obj_t *s_lbl_press = NULL;
static lv_obj_t *s_lbl_level = NULL;
static lv_obj_t *s_lbl_gas   = NULL;
static lv_obj_t *s_lbl_act   = NULL;
static lv_obj_t *s_lbl_wx    = NULL;
static lv_obj_t *s_lbl_ai    = NULL;
static lv_obj_t *s_alarm_bar = NULL;
static lv_obj_t *s_lbl_alarm = NULL;
static lv_timer_t *s_timer   = NULL;

/* 缓存的天气文字（由网关推来）*/
static int s_wx_kind = -1;
static int s_wx_temp = 0;

/* ───────────────── 工具 ───────────────── */

static lv_obj_t *mbox(lv_obj_t *parent, int x, int y, int w, int h, int radius,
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

static lv_obj_t *mlabel(lv_obj_t *parent, int x, int y, int w, const lv_font_t *font,
                        uint32_t color, lv_text_align_t align, const char *txt)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_pos(l, x, y);
    lv_obj_set_width(l, w);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, COL(color), 0);
    lv_obj_set_style_text_align(l, align, 0);
    lv_label_set_text(l, txt);
    return l;
}

/** 报警位 → 简短中文（和 gateway 侧 ALARM_NAMES 对应）*/
static const char *alarm_text(int alarm)
{
    if (alarm == 0) return "";
    if (alarm & 1)  return "超温";
    if (alarm & 2)  return "超压";
    if (alarm & 4)  return "低液位";
    if (alarm & 8)  return "气体超标";
    if (alarm & 16) return "终端失联";
    if (alarm & 32) return "急停";
    return "报警";
}

/* ───────────────── 刷新（每 200ms）───────────────── */

static void refresh_cb(lv_timer_t *t)
{
    (void)t;

    link_io_t io;
    link_get_io(&io);

    unsigned long now = HAL_GetTick();
    bool has = (io.last_ms != 0);
    bool stale = !has || (now - io.last_ms > M_STALE_MS);

    /* ── 数值 ── */
    char buf[24];

    if (stale) {
        /* 失去监控时数值不清零，只是变暗：让人知道"这是最后看到的" */
        lv_obj_set_style_text_color(s_lbl_temp, COL(UI_C_DIM), 0);
        lv_obj_set_style_text_color(s_lbl_press, COL(UI_C_DIM), 0);
    } else {
        lv_obj_set_style_text_color(s_lbl_temp, COL(UI_C_TEXT), 0);
        lv_obj_set_style_text_color(s_lbl_press, COL(UI_C_TEXT), 0);
    }

    snprintf(buf, sizeof(buf), "%d", io.temp);
    lv_label_set_text(s_lbl_temp, buf);

    snprintf(buf, sizeof(buf), "%d.%d", io.press10 / 10, io.press10 % 10);
    lv_label_set_text(s_lbl_press, buf);

    snprintf(buf, sizeof(buf), "液位 %d%%", io.level);
    lv_label_set_text(s_lbl_level, buf);

    snprintf(buf, sizeof(buf), "气体 %dppm", io.gas);
    lv_label_set_text(s_lbl_gas, buf);

    /* ── 执行器状态 ── */
    snprintf(buf, sizeof(buf), "泵 %s · 加热 %s · 进气 %s",
             io.pump ? "开" : "停", io.heat ? "开" : "停", io.in_valve ? "开" : "关");
    lv_label_set_text(s_lbl_act, buf);

    /* ── 报警条：失联优先，其次真实报警，最后"运行正常" ── */
    if (stale) {
        lv_obj_set_style_bg_color(s_alarm_bar, COL(UI_C_DANGER), 0);
        lv_obj_set_style_bg_opa(s_alarm_bar, LV_OPA_30, 0);
        lv_obj_set_style_text_color(s_lbl_alarm, COL(UI_C_DANGER), 0);
        lv_label_set_text(s_lbl_alarm, "失去监控 · 检查手机与蓝牙");
    } else if (io.alarm) {
        lv_obj_set_style_bg_color(s_alarm_bar, COL(UI_C_DANGER), 0);
        lv_obj_set_style_bg_opa(s_alarm_bar, LV_OPA_30, 0);
        lv_obj_set_style_text_color(s_lbl_alarm, COL(UI_C_DANGER), 0);
        snprintf(buf, sizeof(buf), "报警：%s", alarm_text(io.alarm));
        lv_label_set_text(s_lbl_alarm, buf);
    } else {
        lv_obj_set_style_bg_color(s_alarm_bar, COL(UI_C_ACCENT), 0);
        lv_obj_set_style_bg_opa(s_alarm_bar, LV_OPA_20, 0);
        lv_obj_set_style_text_color(s_lbl_alarm, COL(UI_C_ACCENT), 0);
        lv_label_set_text(s_lbl_alarm, "运行正常");
    }

    /* ── 天气 ── */
    if (s_wx_kind >= 0) {
        static const char *const w[] = {"晴", "多云", "雨", "雪"};
        int k = (s_wx_kind >= 0 && s_wx_kind <= 3) ? s_wx_kind : 0;
        snprintf(buf, sizeof(buf), "%s %d℃", w[k], s_wx_temp);
        lv_label_set_text(s_lbl_wx, buf);
    } else {
        lv_label_set_text(s_lbl_wx, "");
    }

    /* ── AI 预警 ──
     * 这是"人在回路"的体现：手机算趋势，手表只把结论摆出来，
     * 决策（要不要停加热）仍然由人做。 */
    if (s_lbl_ai) {
        bool ai_ok = (io.ai_ms != 0) && (now - io.ai_ms < 15000UL);
        if (ai_ok && io.ai_kind == 1) {
            char ai[40];
            int sec = io.ai_val > 0 ? io.ai_val : 0;
            if (sec >= 60) {
                snprintf(ai, sizeof(ai), "预警 约%d分钟后超温", (sec + 59) / 60);
            } else {
                snprintf(ai, sizeof(ai), "预警 %d秒后超温", sec);
            }
            lv_obj_set_style_text_color(s_lbl_ai, COL(UI_C_WARN), 0);
            lv_label_set_text(s_lbl_ai, ai);
        } else if (ai_ok && io.ai_kind == 2) {
            lv_obj_set_style_text_color(s_lbl_ai, COL(UI_C_INFO), 0);
            lv_label_set_text(s_lbl_ai, "AI 建议：注意工况");
        } else if (ai_ok && io.ai_kind == 3) {
            /* AI 辅助被关掉（演示降级）：必须明确告诉人"现在没有辅助"，
             * 而不是让这一行空着——空着分不清是"没有预警"还是"AI 没了"。
             * 硬联锁不受影响，其余功能照旧。 */
            lv_obj_set_style_text_color(s_lbl_ai, COL(UI_C_DIM), 0);
            lv_label_set_text(s_lbl_ai, "AI 辅助不可用");
        } else {
            lv_label_set_text(s_lbl_ai, "");
        }
    }
}

/* ───────────────── 手势 ───────────────── */

static void on_back(lv_event_t *e)
{
    (void)e;
    ui_monitor_close();
}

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

    if (dx <= -UI_PAGE_SWIPE_PX) {      /* 向左滑 → 右页：控制页（主界面）*/
        ui_monitor_close();
    }
}

/* ───────────────── 构建 ───────────────── */

static void build(void)
{
    s_scr = lv_obj_create(NULL);
    lv_obj_remove_style_all(s_scr);
    lv_obj_set_size(s_scr, UI_W, UI_H);
    lv_obj_set_style_bg_color(s_scr, COL(UI_C_BG), 0);
    lv_obj_set_style_bg_opa(s_scr, LV_OPA_COVER, 0);
    lv_obj_clear_flag(s_scr, LV_OBJ_FLAG_SCROLLABLE);

    /* 顶部：时间 · 日期 */
    s_lbl_time = mlabel(s_scr, 12, M_TOP_Y, UI_W - 24, &lv_font_cn_14,
                        UI_C_DIM, LV_TEXT_ALIGN_LEFT, "--:-- · --/--");

    /* 左右两半：温度 / 压力（44 号大字）*/
    s_lbl_temp  = mlabel(s_scr, 0,   M_TEMP_Y, UI_W / 2, UI_FONT_NUM44,
                         UI_C_TEXT, LV_TEXT_ALIGN_CENTER, "--");
    s_lbl_press = mlabel(s_scr, UI_W / 2, M_TEMP_Y, UI_W / 2, UI_FONT_NUM44,
                         UI_C_TEXT, LV_TEXT_ALIGN_CENTER, "--");

    mlabel(s_scr, 0, M_UNIT_Y, UI_W / 2, &lv_font_cn_14,
           UI_C_DIM, LV_TEXT_ALIGN_CENTER, "温度 ℃");
    mlabel(s_scr, UI_W / 2, M_UNIT_Y, UI_W / 2, &lv_font_cn_14,
           UI_C_DIM, LV_TEXT_ALIGN_CENTER, "压力 MPa");

    /* 液位 / 气体 */
    s_lbl_level = mlabel(s_scr, 16, M_ROW2_Y, UI_W / 2 - 16, &lv_font_cn_14,
                         UI_C_TEXT, LV_TEXT_ALIGN_LEFT, "液位 --%");
    s_lbl_gas   = mlabel(s_scr, UI_W / 2, M_ROW2_Y, UI_W / 2 - 16, &lv_font_cn_14,
                         UI_C_TEXT, LV_TEXT_ALIGN_RIGHT, "气体 --ppm");

    /* 报警条 */
    s_alarm_bar = mbox(s_scr, 12, M_ALARM_Y, UI_W - 24, M_ALARM_H, 8,
                       UI_C_ACCENT, LV_OPA_20);
    s_lbl_alarm = mlabel(s_alarm_bar, 0, (M_ALARM_H - 18) / 2, UI_W - 24,
                         &lv_font_cn_14, UI_C_ACCENT, LV_TEXT_ALIGN_CENTER, "等待数据");

    /* 执行器状态 */
    s_lbl_act = mlabel(s_scr, 0, M_ACT_Y, UI_W, &lv_font_cn_14,
                       UI_C_DIM, LV_TEXT_ALIGN_CENTER, "—");

    /* 天气 */
    s_lbl_wx = mlabel(s_scr, 0, M_WX_Y, UI_W, &lv_font_cn_14,
                      UI_C_DIM, LV_TEXT_ALIGN_CENTER, "");

    /* AI 预警（手机端趋势预测；超过 15 秒没更新就当作过期）*/
    s_lbl_ai = mlabel(s_scr, 0, M_AI_Y, UI_W, &lv_font_cn_14,
                      UI_C_WARN, LV_TEXT_ALIGN_CENTER, "");

    /* 底部页面条：三个圆点（本页在最左）+ 右侧 ">" */
    lv_obj_t *bar = mbox(s_scr, 0, UI_PAGEBAR_Y, UI_W, UI_PAGEBAR_H, 0,
                         UI_C_BG, LV_OPA_TRANSP);
    ui_page_dots(bar, UI_PAGEBAR_H, 0);
    lv_obj_t *rg = mbox(bar, UI_W - 26, (UI_PAGEBAR_H - 16) / 2, 16, 16, 0,
                        UI_C_BG, LV_OPA_TRANSP);
    lv_obj_t *rgl = lv_label_create(rg);
    lv_obj_set_style_text_font(rgl, &lv_font_cn_14, 0);
    lv_obj_set_style_text_color(rgl, COL(UI_C_DIM), 0);
    lv_label_set_text(rgl, ">");

    lv_obj_add_flag(bar, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(bar, on_back, LV_EVENT_CLICKED, NULL);

    /* 整层背景向左滑回控制页 */
    lv_obj_add_flag(s_scr, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_scr, on_bg_pressed,  LV_EVENT_PRESSED,  NULL);
    lv_obj_add_event_cb(s_scr, on_bg_released, LV_EVENT_RELEASED, NULL);

    /* 200ms 刷新一次：工况是 1 秒推一次，200ms 足够跟手又不浪费 */
    s_timer = lv_timer_create(refresh_cb, 200, NULL);
    refresh_cb(NULL);
}

/* ───────────────── 对外接口 ───────────────── */

void ui_monitor_set_time(const char *time_str, const char *date_str)
{
    if (!s_lbl_time) return;
    char buf[32];
    snprintf(buf, sizeof(buf), "%s · %s",
             time_str ? time_str : "--:--", date_str ? date_str : "--/--");
    lv_label_set_text(s_lbl_time, buf);
}

void ui_monitor_set_weather(int kind, int temp)
{
    s_wx_kind = kind;
    s_wx_temp = temp;
}

void ui_monitor_open(void)
{
    if (!s_scr) build();
    lv_scr_load_anim(s_scr, LV_SCR_LOAD_ANIM_MOVE_RIGHT, 200, 0, false);
    s_visible = true;
    if (s_timer) lv_timer_resume(s_timer);   /* 只在可见时刷新，隐藏时不占 CPU */
    refresh_cb(NULL);
}

void ui_monitor_close(void)
{
    if (!s_visible) return;
    s_visible = false;
    if (s_timer) lv_timer_pause(s_timer);
    ui_stage_show_home(LV_SCR_LOAD_ANIM_MOVE_LEFT);
}

bool ui_monitor_visible(void)
{
    return s_visible;
}
