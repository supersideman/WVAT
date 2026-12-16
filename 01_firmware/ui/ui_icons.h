/**
 * @file    ui_icons.h
 * @brief   纯图元图标库（零位图、零字库）
 *
 * 全部用 LVGL 原生对象拼（圆 / 圆角矩形），所以：
 *   - 不占 Flash（没有位图数组）
 *   - 不占额外 RAM（对象本来就存在）
 *   - 颜色可随时改（跟随主题）
 *
 * 图标库里每个函数都按「中心点 + 半径量级」绘制，
 * 想加大减小只改 size 参数，不用改坐标。
 */
#ifndef UI_ICONS_H
#define UI_ICONS_H

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 图标种类 */
typedef enum {
    UI_ICON_MUSIC = 0,   /* ♪ 两个符头 */
    UI_ICON_MOON,        /* 月牙 */
    UI_ICON_FOLDER,      /* 文件夹 */
    UI_ICON_GRID,        /* 田字格（更多）*/
    UI_ICON_MIC,         /* 麦克风 */
    UI_ICON_NEXT,        /* 下一个 */
    UI_ICON_VOL,         /* 音量 */
    UI_ICON_MUTE,        /* 静音 */
    UI_ICON_LIST,        /* 列表（状态）*/
    UI_ICON_GEAR,        /* 齿轮（设置）*/
    UI_ICON_OK,          /* 对勾 */
    UI_ICON_CROSS,       /* 叉 */
    UI_ICON_BACK,        /* 返回箭头 < */
    /* ── 工业图标（2026-11-30 转向后新增）── */
    UI_ICON_PUMP,        /* 循环泵：泵壳 + 叶轮 + 出口管 */
    UI_ICON_HEAT,        /* 加热：三道热浪 */
    UI_ICON_VALVE,       /* 阀门：蝶形阀体 + 阀杆手轮（进气阀用）*/
    UI_ICON_STOP,        /* 急停：禁止符 + 方块 */
    /* ── 2026-12-12 补两个 ──
     * 为什么必须补：
     *  1) 复位原来借用 UI_ICON_BACK（返回箭头），和抽屉左上角的返回键
     *     **长得一模一样** → 真机上按错，指令根本没发出去（日志里没有 A26）。
     *  2) 4 个执行器里排气阀一直没有按钮，气体超标后降不下来。
     */
    UI_ICON_RESET,       /* 复位：电源符（环 + 缺口 + 竖杆），和返回箭头彻底区分 */
    UI_ICON_EXHAUST,     /* 排气：管道 + 向上的三段箭头 */
} ui_icon_t;

/**
 * 在 parent 上画一个图标
 * @param parent  父对象
 * @param kind    图标种类
 * @param cx,cy   图标中心（相对父对象）
 * @param size    图标整体尺寸（像素，建议 24~34）
 * @param color   颜色
 */
void ui_icon_draw(lv_obj_t *parent, ui_icon_t kind, int cx, int cy, int size,
                  uint32_t color);

/**
 * 图标对应的**中文短名**（4 字以内）。
 *
 * 用途：操作留痕（历史页）每行要写"干了什么"——历史记录是给人和答辩看的，
 * 不能只存一个 A22 让人去查表。确认卡的标题另有更长的说法（"加热器 启动"），
 * 这里刻意只放短名，好塞进 44px 的行里。
 */
const char *ui_icon_label(ui_icon_t kind);

/**
 * 画"三页指示"的三个圆点（左=更多指令，中=主界面，右=设置）。
 * 三个页面共用同一套坐标，保证翻页时圆点位置完全一致、不跳动。
 *
 * @param parent   父对象（一般是底部页面条）
 * @param bar_h    页面条高度（用来垂直居中）
 * @param active   当前页：0=左 1=中 2=右
 */
void ui_page_dots(lv_obj_t *parent, int bar_h, int active);

#ifdef __cplusplus
}
#endif

#endif /* UI_ICONS_H */
