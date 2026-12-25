/**
 * @file    ui_icons.c
 * @brief   纯图元图标库实现 · LVGL 8.2
 *
 * 约定：所有图标围绕 (cx, cy) 绘制，尺寸按 size 等比缩放
 *       → 同一个图标函数在 24px 和 34px 下都成立
 */
#include "ui_icons.h"
#include "ui_theme.h"

#define COL(c) lv_color_hex(c)

/* ── 图元工具 ─────────────────────────────────────────────── */

static lv_obj_t *put(lv_obj_t *p, int x, int y, int w, int h, int r, uint32_t color)
{
    lv_obj_t *o = lv_obj_create(p);
    lv_obj_remove_style_all(o);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w < 1 ? 1 : w, h < 1 ? 1 : h);
    lv_obj_set_style_bg_color(o, COL(color), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(o, r, 0);
    lv_obj_clear_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    return o;
}

static lv_obj_t *disc(lv_obj_t *p, int cx, int cy, int r, uint32_t color)
{
    return put(p, cx - r, cy - r, r * 2, r * 2, LV_RADIUS_CIRCLE, color);
}

static lv_obj_t *ring(lv_obj_t *p, int cx, int cy, int r, int w, uint32_t color)
{
    lv_obj_t *o = put(p, cx - r, cy - r, r * 2, r * 2, LV_RADIUS_CIRCLE, color);
    lv_obj_set_style_bg_opa(o, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_color(o, COL(color), 0);
    lv_obj_set_style_border_width(o, w, 0);
    return o;
}

/* ⚠️ lv_line 保存的是**指针**，不会拷贝点数组。
 * 所以每条线段都要有自己独立的点数组——共用会导致后画的覆盖先画的
 * （曾踩过：对勾最后只剩一笔）。
 * 现在的做法：polyline() 内部自己分配一份点数组，线段销毁时释放，
 * 调用方传进来的 static 数组只当"临时草稿"，不再被 lv_line 长期持有。 */

/** 线段对象被删除时，把为它分配的点数组还回去 */
static void line_del_cb(lv_event_t *e)
{
    void *buf = lv_event_get_user_data(e);
    if (buf) lv_mem_free(buf);
}

/**
 * 画折线（坐标系已彻底理顺版）。
 *
 * 坑与解法：
 *  1. lv_line 的绘制是 `点坐标 + 对象坐标`。若对象位置/尺寸与点的包围盒不匹配，
 *     线条就会错位甚至被裁掉——之前"对勾跑到按钮左上角"就是这个原因。
 *     现在：算出点的包围盒 → 把对象正好套在包围盒上 → 点转成相对坐标。
 *     这样无论父容器怎么变，线条都精确落在该在的位置。
 *  2. lv_line 默认可点击且带主题样式，会抢父容器点击，这里一并清掉。
 */
static lv_obj_t *polyline(lv_obj_t *p, lv_point_t *pts, uint16_t n,
                          int w, uint32_t color)
{
    if (n < 2) return NULL;

    /* 包围盒 */
    int minx = pts[0].x, maxx = pts[0].x;
    int miny = pts[0].y, maxy = pts[0].y;
    for (uint16_t i = 1; i < n; i++) {
        if (pts[i].x < minx) minx = pts[i].x;
        if (pts[i].x > maxx) maxx = pts[i].x;
        if (pts[i].y < miny) miny = pts[i].y;
        if (pts[i].y > maxy) maxy = pts[i].y;
    }

    lv_point_t *buf = lv_mem_alloc(sizeof(lv_point_t) * n);
    if (!buf) return NULL;
    for (uint16_t i = 0; i < n; i++) {
        buf[i].x = pts[i].x - minx;
        buf[i].y = pts[i].y - miny;
    }

    lv_obj_t *l = lv_line_create(p);
    lv_obj_remove_style_all(l);
    lv_obj_clear_flag(l, LV_OBJ_FLAG_CLICKABLE);
    /* 留出线宽余量，避免端点被自身边界切掉一半 */
    lv_obj_set_pos(l, minx - w, miny - w);
    lv_obj_set_size(l, (maxx - minx) + 2 * w + 2, (maxy - miny) + 2 * w + 2);
    lv_line_set_points(l, buf, n);
    lv_obj_set_style_line_color(l, COL(color), 0);
    lv_obj_set_style_line_width(l, w, 0);
    lv_obj_set_style_line_rounded(l, true, 0);
    lv_obj_add_event_cb(l, line_del_cb, LV_EVENT_DELETE, buf);
    return l;
}

static int px(int size, int num, int den) { return (size * num) / den; }

/* ── 各图标 ───────────────────────────────────────────────── */

static void ic_music(lv_obj_t *p, int cx, int cy, int s, uint32_t c)
{
    int stem = s / 9;
    int hr = s / 7;
    disc(p, cx - px(s, 1, 5), cy + px(s, 1, 4), hr, c);        /* 符头 1 */
    disc(p, cx + px(s, 1, 4), cy + px(s, 1, 8), hr, c);        /* 符头 2 */
    put(p, cx - px(s, 1, 5) - stem / 2, cy - px(s, 1, 4), stem, px(s, 1, 2), 0, c);
    put(p, cx + px(s, 1, 4) - stem / 2, cy - px(s, 1, 5), stem, px(s, 1, 2), 0, c);
    put(p, cx - px(s, 1, 5) - stem / 2, cy - px(s, 1, 4),
        px(s, 1, 2) + stem, stem, 0, c);                        /* 横梁 */
}

static void ic_moon(lv_obj_t *p, int cx, int cy, int s, uint32_t c)
{
    /* 实心圆 + 卡片底色圆挖缺 → 月牙 */
    int r = px(s, 2, 5);
    disc(p, cx, cy, r, c);
    disc(p, cx + px(s, 1, 5), cy - px(s, 1, 8), r, UI_C_CARD);
}

static void ic_folder(lv_obj_t *p, int cx, int cy, int s, uint32_t c)
{
    int w = s;
    int bh = px(s, 3, 5);
    int tabh = px(s, 1, 8);
    int bx = cx - px(s, 1, 2);
    int by = cy - px(s, 1, 4);
    put(p, bx, by, w, bh, s / 12, c);                    /* 主体 */
    /* 页签必须紧贴主体上边，否则看起来像电池 */
    put(p, bx, by - tabh, px(s, 2, 5), tabh, s / 14, c);
}

static void ic_grid(lv_obj_t *p, int cx, int cy, int s, uint32_t c)
{
    int q = px(s, 2, 5), gap = px(s, 1, 10), r = s / 12;
    put(p, cx - q - gap / 2, cy - q - gap / 2, q, q, r, c);
    put(p, cx + gap / 2,     cy - q - gap / 2, q, q, r, c);
    put(p, cx - q - gap / 2, cy + gap / 2,     q, q, r, c);
    put(p, cx + gap / 2,     cy + gap / 2,     q, q, r, c);
}

static void ic_mic(lv_obj_t *p, int cx, int cy, int s, uint32_t c)
{
    int bw = s / 3;                              /* 话筒帽宽 */
    int bh = s / 2;                              /* 话筒帽高 */
    int barw = s / 12 > 2 ? s / 12 : 2;          /* 线粗 */
    int sdx = (s * 30) / 100;                    /* U 型左右偏移 */
    int sy = cy - (s * 12) / 100;                /* U 型顶 */
    int sh = (s * 26) / 100;                     /* U 型高 */

    /* 话筒帽 */
    put(p, cx - bw / 2, cy - (s * 43) / 100, bw, bh, bw / 2, c);
    /* U 型支架：左竖 + 右竖 + 底横 */
    put(p, cx - sdx, sy, barw, sh, barw / 2, c);
    put(p, cx + sdx - barw, sy, barw, sh, barw / 2, c);
    put(p, cx - sdx, sy + sh - barw, sdx * 2, barw, barw / 2, c);
    /* 支杆 */
    put(p, cx - barw / 2, sy + sh, barw, (s * 14) / 100, barw / 2, c);
}

static void ic_next(lv_obj_t *p, int cx, int cy, int s, uint32_t c)
{
    /* 之前用描边三角 + 竖条，实机上像"▷|"两根细线，不像"下一首"。
       改成：4 级台阶拼实心三角（指向右）+ 右侧竖条 */
    int h = px(s, 3, 5);              /* 三角底部总高 */
    int stepw = px(s, 1, 9);          /* 每级台阶宽 */
    int x0 = cx - px(s, 2, 5);
    int barw = px(s, 1, 10) > 2 ? px(s, 1, 10) : 2;

    for (int i = 0; i < 4; i++) {
        int hh = h - (h * i) / 4;     /* 逐级变矮 → 右侧收成尖 */
        if (hh < 2) hh = 2;
        put(p, x0 + i * stepw, cy - hh / 2, stepw + 1, hh, 0, c);
    }
    /* 竖条：紧贴三角右侧，表示"跳下一首" */
    put(p, x0 + 4 * stepw + 1, cy - h / 2, barw, h, 0, c);
}

/** 喇叭锥体：后板 + 3 级递增台阶（LVGL 没有填充三角图元） */
static void vol_cone(lv_obj_t *p, int cx, int cy, int s, uint32_t c)
{
    int w = px(s, 1, 8);
    int h = px(s, 1, 5);
    int step = px(s, 1, 10);
    int x0 = cx - px(s, 2, 5);

    put(p, x0, cy - h, w, h * 2, 0, c);
    for (int i = 0; i < 3; i++) {
        int hh = h + step * (i + 1);
        put(p, x0 + w + i * step, cy - hh, step + 1, hh * 2, 0, c);
    }
}

/** 音量+：喇叭 + 加号 */
static void ic_vol(lv_obj_t *p, int cx, int cy, int s, uint32_t c)
{
    vol_cone(p, cx - px(s, 1, 10), cy, s, c);
    int b = px(s, 1, 12) > 1 ? px(s, 1, 12) : 2;   /* 笔画粗 */
    int L = px(s, 1, 4);                           /* 加号半长 */
    int ax = cx + px(s, 1, 3);
    put(p, ax - L, cy - b / 2, L * 2, b, 0, c);    /* 横 */
    put(p, ax - b / 2, cy - L, b, L * 2, 0, c);    /* 竖 */
}

/** 音量−：喇叭 + 减号（对应 A05 音量减，不是"静音"） */
static void ic_mute(lv_obj_t *p, int cx, int cy, int s, uint32_t c)
{
    vol_cone(p, cx - px(s, 1, 10), cy, s, c);
    int b = px(s, 1, 12) > 1 ? px(s, 1, 12) : 2;
    int L = px(s, 1, 4);
    int ax = cx + px(s, 1, 3);
    put(p, ax - L, cy - b / 2, L * 2, b, 0, c);    /* 只有横线 */
}

static void ic_list(lv_obj_t *p, int cx, int cy, int s, uint32_t c)
{
    int y0 = -px(s, 1, 4), dy = px(s, 1, 4), r = s / 12 > 1 ? s / 12 : 1;
    for (int i = 0; i < 3; i++) {
        int y = cy + y0 + i * dy;
        disc(p, cx - px(s, 2, 5), y, r, c);
        put(p, cx - px(s, 1, 6), y - r / 2 > 0 ? y - r / 2 : y,
            px(s, 3, 5), r * 2 > 2 ? r * 2 : 2, 0, c);
    }
}

static void ic_gear(lv_obj_t *p, int cx, int cy, int s, uint32_t c)
{
    int r = px(s, 1, 4), w = s / 10 > 2 ? s / 10 : 2;
    ring(p, cx, cy, r, w, c);
    disc(p, cx, cy, s / 12 > 1 ? s / 12 : 1, c);
    /* 8 个齿：用上下左右 + 四个斜角的小方块近似（避免三角函数依赖） */
    int t = s / 10 > 2 ? s / 10 : 2, L = px(s, 1, 2);
    put(p, cx - t / 2, cy - L, t, t, 0, c);
    put(p, cx - t / 2, cy + L - t, t, t, 0, c);
    put(p, cx - L, cy - t / 2, t, t, 0, c);
    put(p, cx + L - t, cy - t / 2, t, t, 0, c);
    int d = px(s, 1, 3);
    put(p, cx - d, cy - d, t, t, 0, c);
    put(p, cx + d - t, cy - d, t, t, 0, c);
    put(p, cx - d, cy + d - t, t, t, 0, c);
    put(p, cx + d - t, cy + d - t, t, t, 0, c);
}

static void ic_ok(lv_obj_t *p, int cx, int cy, int s, uint32_t c)
{
    static lv_point_t a[2], b[2];    /* 对勾的两笔，各自独立 */
    int w = s / 7 > 2 ? s / 7 : 3;
    a[0].x = cx - px(s, 1, 3);   a[0].y = cy;
    a[1].x = cx - px(s, 1, 12);  a[1].y = cy + px(s, 1, 4);
    polyline(p, a, 2, w, c);
    b[0].x = cx - px(s, 1, 12);  b[0].y = cy + px(s, 1, 4);
    b[1].x = cx + px(s, 1, 3);   b[1].y = cy - px(s, 1, 3);
    polyline(p, b, 2, w, c);
}

static void ic_cross(lv_obj_t *p, int cx, int cy, int s, uint32_t c)
{
    static lv_point_t a[2], b[2];    /* 叉的两笔，各自独立 */
    int d = px(s, 1, 4), w = s / 7 > 2 ? s / 7 : 3;
    a[0].x = cx - d; a[0].y = cy - d;
    a[1].x = cx + d; a[1].y = cy + d;
    polyline(p, a, 2, w, c);
    b[0].x = cx + d; b[0].y = cy - d;
    b[1].x = cx - d; b[1].y = cy + d;
    polyline(p, b, 2, w, c);
}

/** 返回箭头 < ：两笔 */
static void ic_back(lv_obj_t *p, int cx, int cy, int s, uint32_t c)
{
    static lv_point_t a[2], b[2];
    int w = s / 8 > 2 ? s / 8 : 2;
    int d = px(s, 1, 4);
    a[0].x = cx + d; a[0].y = cy - d;
    a[1].x = cx - d; a[1].y = cy;
    polyline(p, a, 2, w, c);
    b[0].x = cx - d; b[0].y = cy;
    b[1].x = cx + d; b[1].y = cy + d;
    polyline(p, b, 2, w, c);
}

/* ── 总入口 ───────────────────────────────────────────────── */

/* ── 工业图标 ───────────────────────────────────────────────
 *
 * 这些不是"装饰"，是工业终端的第一层可读性：
 * 戴手套、看小屏、语音嘈杂的现场，图标形状比文字更快被认出。
 * 全部用 put/disc/polyline 现画，零位图、零字库。
 */

/** 循环泵：泵壳（圆）+ 三片叶轮缺口 + 顶部出口管 */
static void ic_pump(lv_obj_t *p, int cx, int cy, int s, uint32_t c)
{
    int r  = (s * 30) / 100;
    int bw = (s * 13) / 100;            /* 出口管宽 */
    int bh = (s * 20) / 100;            /* 出口管高 */

    put(p, cx - bw / 2, cy - r - bh + 3, bw, bh, 1, c);   /* 出口管 */
    disc(p, cx, cy, r, c);                                 /* 泵壳 */

    /* 叶轮：三个等距缺口（用卡片底色挖，和月牙同一手法）*/
    int gr = (s * 9) / 100;
    disc(p, cx,                    cy - (s * 17) / 100, gr, UI_C_CARD);
    disc(p, cx - (s * 15) / 100,   cy + (s * 9) / 100,  gr, UI_C_CARD);
    disc(p, cx + (s * 15) / 100,   cy + (s * 9) / 100,  gr, UI_C_CARD);

    disc(p, cx, cy, (s * 6) / 100, c);                     /* 轴心 */
}

/** 加热：三道热浪（折线），横向 */
static void ic_heat(lv_obj_t *p, int cx, int cy, int s, uint32_t c)
{
    int w = (s * 2) / 26; if (w < 2) w = 2;
    int half = (s * 33) / 100;
    int amp  = (s * 9) / 100;
    int step = (s * 21) / 100;

    for (int i = -1; i <= 1; i++) {
        int y = cy + i * step;
        lv_point_t pts[3] = {
            { cx - half, y + amp },
            { cx,        y - amp },
            { cx + half, y + amp },
        };
        polyline(p, pts, 3, w, c);
    }
}

/** 阀门：蝶形阀体（两个三角）+ 阀杆 + 手轮 */
static void ic_valve(lv_obj_t *p, int cx, int cy, int s, uint32_t c)
{
    int w  = (s * 2) / 26; if (w < 2) w = 2;
    int hw = (s * 30) / 100;
    int hh = (s * 17) / 100;
    int ty = cy - hh, by = cy + hh;

    lv_point_t left[4]  = { {cx - hw, ty}, {cx - hw, by}, {cx, cy}, {cx - hw, ty} };
    lv_point_t right[4] = { {cx + hw, ty}, {cx + hw, by}, {cx, cy}, {cx + hw, ty} };
    polyline(p, left,  4, w, c);
    polyline(p, right, 4, w, c);

    /* 阀杆 */
    put(p, cx - w / 2, ty - (s * 14) / 100, w, (s * 14) / 100, 0, c);
    /* 手轮 */
    put(p, cx - (s * 11) / 100, ty - (s * 24) / 100, (s * 22) / 100, w, w / 2, c);
}

/** 急停：禁止符（环）+ 中间方块 */
static void ic_stop(lv_obj_t *p, int cx, int cy, int s, uint32_t c)
{
    int r = (s * 33) / 100;
    int q = (s * 21) / 100;

    disc(p, cx, cy, r, c);
    disc(p, cx, cy, r - (s * 9) / 100, UI_C_CARD);        /* 挖空成环 */
    put(p, cx - q / 2, cy - q / 2, q, q, (s * 6) / 100, c);
}

/** 复位：电源符 ⏻ —— 环 + 顶部缺口 + 竖杆
 *
 * 为什么不像个"回转箭头"：抽屉左上角那个"返回"就是箭头，
 * 复位原来也借 UI_ICON_BACK，两个格子长得一模一样 →
 * 真机上用户按了返回键，A26 一次都没发出去（2026-12-12 现场踩到）。
 * 电源符和箭头没有任何相似之处，误按概率基本为零。 */
static void ic_reset(lv_obj_t *p, int cx, int cy, int s, uint32_t c)
{
    int r   = (s * 32) / 100;
    int w   = (s * 9) / 100;  if (w < 2) w = 2;
    int gap = (s * 26) / 100;                 /* 顶部缺口宽 */

    ring(p, cx, cy, r, w, c);
    /* 用卡片底色在环顶部盖一道缺口（和月牙/叶轮同一手法）*/
    put(p, cx - gap / 2, cy - r, gap, w + 2, 0, UI_C_CARD);
    /* 竖杆：从缺口里往下伸到圆心附近 */
    put(p, cx - w / 2, cy - r + 1, w, r - (s * 4) / 100, w / 2, c);
}

/** 排气：管口 + 向上的箭头（气体往外/往上走）
 *
 * 进气阀用蝶形阀图标，排气阀必须一眼能区分——所以换"介质流向"的表达。
 * ⚠️ 比例踩过一次：三角压得太低会把下面的竖管整个盖住，
 *    画出来像一座"塔"而不是箭头。现在三角上移、竖管露出 4~6px。 */
static void ic_exhaust(lv_obj_t *p, int cx, int cy, int s, uint32_t c)
{
    int w = (s * 8) / 100;  if (w < 2) w = 2;
    int base_w = (s * 46) / 100;

    /* 向上的阶梯三角（LVGL 没有填充三角图元，沿用台阶法）
     * 28px 图标下：宽约 14、高约 12 */
    int band  = (s * 11) / 100; if (band < 2) band = 2;
    int stepw = (s * 7) / 100;  if (stepw < 2) stepw = 2;
    int top   = cy - (s * 38) / 100;
    for (int i = 0; i < 4; i++) {
        int ww = stepw * (2 * i + 1);          /* 越往下越宽 → 收成尖在上 */
        put(p, cx - ww / 2, top + i * band, ww, band, 0, c);
    }

    /* 竖管：从三角底下接下来，必须露出来（否则就成了塔）*/
    put(p, cx - w / 2, top + 4 * band - 1, w, (s * 20) / 100, 0, c);
    /* 管口横条 */
    put(p, cx - base_w / 2, cy + (s * 20) / 100, base_w, w, 0, c);
}

void ui_icon_draw(lv_obj_t *parent, ui_icon_t kind, int cx, int cy, int size,
                  uint32_t color)
{
    switch (kind) {
    case UI_ICON_MUSIC:  ic_music(parent, cx, cy, size, color);  break;
    case UI_ICON_MOON:   ic_moon(parent, cx, cy, size, color);   break;
    case UI_ICON_FOLDER: ic_folder(parent, cx, cy, size, color); break;
    case UI_ICON_GRID:   ic_grid(parent, cx, cy, size, color);   break;
    case UI_ICON_MIC:    ic_mic(parent, cx, cy, size, color);    break;
    case UI_ICON_NEXT:   ic_next(parent, cx, cy, size, color);   break;
    case UI_ICON_VOL:    ic_vol(parent, cx, cy, size, color);    break;
    case UI_ICON_MUTE:   ic_mute(parent, cx, cy, size, color);   break;
    case UI_ICON_LIST:   ic_list(parent, cx, cy, size, color);   break;
    case UI_ICON_GEAR:   ic_gear(parent, cx, cy, size, color);   break;
    case UI_ICON_OK:     ic_ok(parent, cx, cy, size, color);     break;
    case UI_ICON_CROSS:  ic_cross(parent, cx, cy, size, color);  break;
    case UI_ICON_BACK:   ic_back(parent, cx, cy, size, color);   break;
    /* ── 工业图标 ──
     * ⚠️ 下面四个函数 11-30 就写好了，但**没挂进这个 switch**，
     *    于是主界面"泵/加热"、抽屉"急停/进气阀"的格子在真机上是空白的。
     *    和 user_link.c 的 link_code_of() 漏 case 是同一个错误模式：
     *    加枚举 → 写了绘制函数 → 忘了加 dispatch。
     *    以后加图标，先加 case 再写函数。 */
    case UI_ICON_PUMP:    ic_pump(parent, cx, cy, size, color);    break;
    case UI_ICON_HEAT:    ic_heat(parent, cx, cy, size, color);    break;
    case UI_ICON_VALVE:   ic_valve(parent, cx, cy, size, color);   break;
    case UI_ICON_STOP:    ic_stop(parent, cx, cy, size, color);    break;
    case UI_ICON_RESET:   ic_reset(parent, cx, cy, size, color);   break;
    case UI_ICON_EXHAUST: ic_exhaust(parent, cx, cy, size, color); break;
    default: break;
    }
}

/**
 * 图标 → 中文短名（操作留痕用）。
 *
 * 为什么不复用确认卡里那套长名字：历史行只有 44px 高、文字区约 150px 宽，
 * 短名才放得下；长名字（"加热器 启动"）留给确认卡。
 * 这份表**必须覆盖所有会下发动作的图标**——漏一个就会在留痕里显示"操作"，
 * 那种记录在答辩现场等于没有。
 */
const char *ui_icon_label(ui_icon_t kind)
{
    switch (kind) {
    case UI_ICON_PUMP:    return "泵";
    case UI_ICON_HEAT:    return "加热";
    case UI_ICON_VALVE:   return "进气阀";
    case UI_ICON_EXHAUST: return "排气阀";
    case UI_ICON_STOP:    return "急停";
    case UI_ICON_OK:      return "报警确认";
    case UI_ICON_RESET:   return "AI恢复";
    case UI_ICON_LIST:    return "查询";
    case UI_ICON_MIC:     return "语音";
    default:              return "操作";
    }
}

/* ───────────────── 三页指示圆点 ───────────────── */

void ui_page_dots(lv_obj_t *parent, int bar_h, int active)
{
    int cy = (bar_h - UI_PAGEDOT_SZ) / 2;
    int cx = UI_W / 2;

    for (int i = 0; i < 3; i++) {
        lv_obj_t *d = lv_obj_create(parent);
        lv_obj_remove_style_all(d);
        lv_obj_set_pos(d, cx + (i - 1) * UI_PAGEDOT_OFF - UI_PAGEDOT_SZ / 2, cy);
        lv_obj_set_size(d, UI_PAGEDOT_SZ, UI_PAGEDOT_SZ);
        lv_obj_set_style_radius(d, UI_PAGEDOT_SZ / 2, 0);
        lv_obj_set_style_bg_color(d, lv_color_hex(i == active ? UI_C_ACCENT : UI_C_DIM), 0);
        lv_obj_set_style_bg_opa(d, LV_OPA_COVER, 0);
        lv_obj_clear_flag(d, LV_OBJ_FLAG_SCROLLABLE);
    }
}
