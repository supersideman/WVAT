"""桌面版仿真面板（tkinter 原生窗口）—— 和 hmi.html 同一套信息，但不用浏览器。

为什么做桌面版
==============
答辩现场不想开浏览器、也不想被标签页/地址栏分散注意力；
一个窗口把「工艺舱动画 + 读数 + 报警 + AI 参谋 + 参数滑块 + 操作按钮」
全摆在一个屏幕上，关掉窗口就退干净。

实现约定
========
· 只用标准库 tkinter（零第三方依赖），Windows 自带 Tcl/Tk 8.6
· 数据全部来自同一个 PLANT 对象（和网页面板、串口网关共享）：
  读快照 → 更新界面；不存第二份状态
· 定时刷新：主循环 250ms 刷数字，100ms 刷动画（火苗/气泡/叶轮/流动）
· 参数滑块：按住拖动时先攒着，松手 250ms 后一次性 POST 给 PLANT（避免刷事件）
"""
from __future__ import annotations

import tkinter as tk
from collections import deque

# ── 配色（和 hmi.html 对齐）────────────────────────────────
BG = "#0e1116"
PANEL = "#151b23"
CARD = "#1b2129"
LINE = "#2a3441"
TXT = "#e8edf2"
DIM = "#7c8b9a"
ACCENT = "#35d0ba"
WARN = "#ffc24b"
DANGER = "#ff5c5c"

FONT = ("Microsoft YaHei UI", 10)
FONT_S = ("Microsoft YaHei UI", 9)
FONT_B = ("Microsoft YaHei UI", 10, "bold")
FONT_H = ("Microsoft YaHei UI", 12, "bold")
FONT_BIG = ("Microsoft YaHei UI", 20, "bold")

# 参数表：key -> (标签, 单位, 最小, 最大, 步长)
PARAMS = {
    "ambient":        ("环境温度", "℃", 0, 45, 0.5),
    "heat_rate":      ("加热功率", "℃/s", 0.01, 0.5, 0.005),
    "cool_k":         ("散热系数", "/s", 0, 0.05, 0.001),
    "heat_stop":      ("硬保护温度", "℃", 60, 115, 1),
    "cool_rate":      ("制冷速率", "℃/s", 0.01, 0.5, 0.005),
    "cool_min":       ("制冷下限", "℃", 5, 40, 1),
    "pump_flow":      ("进料流量", "%/s", 0.01, 0.5, 0.01),
    "pump_press":     ("泵压", "MPa/s", 0, 0.02, 0.001),
    "pump_max_level": ("防溢流液位", "%", 80, 100, 1),
    "drain_flow":     ("出料流量", "%/s", 0.01, 0.5, 0.01),
    "heat_min_level": ("干烧保护液位", "%", 0, 30, 1),
    "evap_level":     ("加热蒸发", "%/s", 0, 0.2, 0.005),
    "in_gas":         ("进气带气", "ppm/s", 0, 1.5, 0.01),
    "in_press":       ("进气升压", "MPa/s", 0, 0.02, 0.001),
    "out_press":      ("排气泄压", "MPa/s", 0, 0.04, 0.001),
    "out_gas":        ("排气排毒", "ppm/s", 0, 1.5, 0.01),
    "vapor":          ("加热挥发", "ppm/s", 0, 0.8, 0.01),
    "leak":           ("环境渗漏", "ppm/s", 0, 0.5, 0.01),
    "thermal_press":  ("热胀系数", "MPa/℃", 0, 0.02, 0.001),
    "temp_max":       ("超温阈值", "℃", 30, 110, 1),
    "press_max":      ("超压阈值", "MPa", 0.2, 5, 0.1),
    "level_min":      ("低液位阈值", "%", 0, 80, 1),
    "gas_max":        ("气体阈值", "ppm", 1, 150, 1),
    "time_scale":     ("演示倍速（1=真实）", "x", 0.1, 60, 1),
    "noise":          ("传感器噪声", "±", 0, 3, 0.1),
}

PARAM_GROUPS = {
    "热工": ["ambient", "heat_rate", "cool_k", "heat_stop",
             "cool_rate", "cool_min", "thermal_press"],
    "进料 / 进气 / 排气": ["pump_flow", "pump_press", "pump_max_level", "drain_flow",
                     "in_gas", "in_press", "out_press", "out_gas"],
    "过程 / 联锁": ["heat_min_level", "evap_level", "vapor", "leak"],
    "阈值 / 演示": ["temp_max", "press_max", "level_min", "gas_max",
                  "time_scale", "noise"],
}


def fmt(v) -> str:
    try:
        n = float(v)
    except (TypeError, ValueError):
        return "--"
    a = abs(n)
    if a >= 10:
        return str(round(n, 1))
    if a >= 1:
        return str(round(n, 2))
    return str(round(n, 3))


class SimGui:
    def __init__(self, plant, gateway=None, mode: str = "本地"):
        self.plant = plant
        self.gw = gateway
        self.mode = mode

        self.root = tk.Tk()
        self.root.title("WVAT 工业仿真 · 密闭工艺舱")
        self.root.geometry("1280x860")
        self.root.minsize(1180, 800)
        self.root.configure(bg=BG)

        self._sliders = {}
        self._vals = {}
        self._pending = {}
        self._param_after = None
        self._syncing = False

        self._hist_t = deque(maxlen=300)
        self._hist_temp = deque(maxlen=300)
        self._hist_gas = deque(maxlen=300)
        self._hist_press = deque(maxlen=300)

        self._bubbles = []
        self._flames = []
        self._tick_n = 0

        self._build()
        self._tick()
        self._animate()

    # ══════════════ 布局 ══════════════
    def _build(self) -> None:
        self._build_header()

        body = tk.Frame(self.root, bg=BG)
        body.pack(fill=tk.BOTH, expand=True, padx=12, pady=(0, 12))

        left = tk.Frame(body, bg=PANEL, highlightbackground=LINE, highlightthickness=1)
        left.pack(side=tk.LEFT, fill=tk.BOTH, expand=False)
        tk.Label(left, text="工艺舱（剖面）", bg=PANEL, fg=DIM, font=FONT_S).pack(anchor="w", padx=12, pady=(8, 0))
        self._build_scene(left)

        right = tk.Frame(body, bg=BG)
        right.pack(side=tk.LEFT, fill=tk.BOTH, expand=True, padx=(12, 0))
        self._build_readings(right)
        self._build_alarm(right)
        self._build_pills(right)
        self._build_ai(right)
        self._build_trend(right)
        self._build_buttons(right)
        self._build_events(right)

    def _build_header(self) -> None:
        bar = tk.Frame(self.root, bg=PANEL, height=48)
        bar.pack(fill=tk.X)
        bar.pack_propagate(False)
        tk.Label(bar, text="密闭工艺舱 · 工业仿真", bg=PANEL, fg=TXT,
                 font=FONT_H).pack(side=tk.LEFT, padx=14)
        tk.Label(bar, text="手表 → %s → 设备" % self.mode, bg=PANEL, fg=DIM,
                 font=FONT_S).pack(side=tk.LEFT)

        self.lbl_mode = tk.Label(bar, text="", bg=PANEL, fg=DIM, font=FONT_S)
        self.lbl_mode.pack(side=tk.LEFT, padx=16)

        self.btn_ai = tk.Button(bar, text="AI 辅助", bg=CARD, fg=TXT, font=FONT_S,
                                relief=tk.FLAT, activebackground=LINE,
                                command=self._toggle_ai)
        self.btn_ai.pack(side=tk.RIGHT, padx=(0, 14))

        self.lbl_estop = tk.Label(bar, text="急停 off", bg=PANEL, fg=DIM, font=FONT_B)
        self.lbl_estop.pack(side=tk.RIGHT, padx=10)

        self.lbl_term = tk.Label(bar, text="终端 —", bg=PANEL, fg=DIM, font=FONT_B)
        self.lbl_term.pack(side=tk.RIGHT, padx=10)

        self.lbl_clock = tk.Label(bar, text="", bg=PANEL, fg=DIM, font=FONT_S)
        self.lbl_clock.pack(side=tk.RIGHT, padx=14)

    def _build_scene(self, parent) -> None:
        c = tk.Canvas(parent, width=600, height=640, bg=PANEL, highlightthickness=0)
        c.pack(padx=8, pady=6)
        self.cv = c

        # 循环回路（底色管道 + 流动虚线）
        c.create_line(180, 360, 180, 440, 120, 440, fill=LINE, width=8,
                      capstyle=tk.ROUND, joinstyle=tk.ROUND)
        c.create_line(80, 440, 60, 440, 60, 100, 140, 100, fill=LINE, width=8,
                      capstyle=tk.ROUND, joinstyle=tk.ROUND)
        self.flow_loop = c.create_line(180, 360, 180, 440, 120, 440, 80, 440,
                                       60, 440, 60, 100, 140, 100,
                                       fill=ACCENT, width=3, dash=(8, 10), state=tk.HIDDEN)

        # 进气 / 排气
        c.create_line(0, 190, 140, 190, fill=LINE, width=8)
        c.create_line(460, 190, 600, 190, fill=LINE, width=8)
        self.flow_in = c.create_line(0, 190, 140, 190, fill=ACCENT, width=3,
                                     dash=(8, 10), state=tk.HIDDEN)
        self.flow_out = c.create_line(460, 190, 600, 190, fill=ACCENT, width=3,
                                      dash=(8, 10), state=tk.HIDDEN)

        # 阀门（两个三角 + 阀杆）
        self.v_in = [c.create_polygon(66, 178, 86, 190, 66, 202, fill=LINE, outline=""),
                     c.create_polygon(94, 178, 74, 190, 94, 202, fill=LINE, outline="")]
        c.create_rectangle(77, 168, 83, 178, fill=LINE, outline="")
        self.v_out = [c.create_polygon(446, 178, 466, 190, 446, 202, fill=LINE, outline=""),
                      c.create_polygon(474, 178, 454, 190, 474, 202, fill=LINE, outline="")]
        c.create_rectangle(457, 168, 463, 178, fill=LINE, outline="")

        # 进料泵
        c.create_oval(78, 418, 122, 462, fill=CARD, outline=LINE, width=3)
        self.imp = [c.create_line(100, 440, 100, 424, fill=ACCENT, width=3),
                    c.create_line(100, 440, 114, 448, fill=ACCENT, width=3),
                    c.create_line(100, 440, 86, 448, fill=ACCENT, width=3)]

        # 舱体
        c.create_rectangle(140, 40, 460, 360, outline="#3a4757", width=3, fill="#101820")
        self.gas_rect = c.create_rectangle(148, 48, 452, 352, fill="#b6e34b",
                                           outline="", stipple="gray25", state=tk.HIDDEN)
        self.liq_rect = c.create_rectangle(148, 352, 452, 352, fill="#1f8f9c", outline="")
        self.wave = c.create_line(148, 352, 452, 352, fill="#7fd8e6",
                                  width=2, smooth=True)

        # 气泡
        for i in range(5):
            x = 180 + i * 46
            self._bubbles.append(c.create_oval(x, 340, x + 6, 346,
                                               fill="#7fd8e6", outline="", state=tk.HIDDEN))

        # 舱底燃烧器 + 三簇火焰
        c.create_rectangle(186, 476, 338, 488, fill="#242d38", outline="#3a4757")
        for cx in (212, 262, 312):
            outer = c.create_polygon(*self._flame_pts(cx, 476, 34, 78),
                                     fill="#ff9d3c", outline="", smooth=True,
                                     state=tk.HIDDEN)
            inner = c.create_polygon(*self._flame_pts(cx, 474, 18, 46),
                                     fill="#ffd166", outline="", smooth=True,
                                     state=tk.HIDDEN)
            self._flames.append((outer, inner, cx))

        # 出料管（溶液多了 AI 会开它排液；虚线高亮 = 正在排）
        c.create_line(420, 360, 420, 470, fill=LINE, width=8)
        self.flow_drain = c.create_line(420, 360, 420, 470, fill=ACCENT, width=3,
                                        dash=(8, 10), state=tk.HIDDEN)
        c.create_text(432, 420, text="出料", anchor="w", fill=DIM, font=FONT_S)

        # 制冷机（温度高了给个制冷）：亮起 = 制冷中
        self.cool_box = c.create_rectangle(410, 500, 520, 548, fill=CARD,
                                           outline=LINE, width=2)
        self.cool_txt = c.create_text(465, 524, text="制冷机 停", fill=DIM, font=FONT_S)

        # 标注
        c.create_text(8, 180, text="进气", anchor="w", fill=DIM, font=FONT_S)
        c.create_text(592, 180, text="排气", anchor="e", fill=DIM, font=FONT_S)
        c.create_text(24, 500, text="进料泵", anchor="w", fill=DIM, font=FONT_S)
        c.create_text(200, 28, text="工艺舱（最高 95℃ / 3.0MPa）", fill=DIM, font=FONT_S)
        self.cv_state = c.create_text(150, 600, text="", anchor="w", fill=DIM, font=FONT_S)

    @staticmethod
    def _flame_pts(cx, base_y, w, h):
        """火苗轮廓：上尖下圆，交给 smooth 打圆。"""
        pts = [
            cx, base_y - h,
            cx + w * 0.35, base_y - h * 0.55,
            cx + w * 0.50, base_y - h * 0.20,
            cx + w * 0.42, base_y,
            cx, base_y + 2,
            cx - w * 0.42, base_y,
            cx - w * 0.50, base_y - h * 0.20,
            cx - w * 0.35, base_y - h * 0.55,
        ]
        return pts

    def _build_readings(self, parent) -> None:
        f = tk.Frame(parent, bg=BG)
        f.pack(fill=tk.X)
        self._cards = {}
        spec = [("temp", "温度", "℃"), ("press", "压力", "MPa"),
                ("level", "液位", "%"), ("gas", "气体", "ppm")]
        for key, name, unit in spec:
            card = tk.Frame(f, bg=CARD, highlightbackground=LINE, highlightthickness=1)
            card.pack(side=tk.LEFT, fill=tk.X, expand=True, padx=3)
            tk.Label(card, text=name, bg=CARD, fg=DIM, font=FONT_S).pack(anchor="w", padx=8, pady=(6, 0))
            row = tk.Frame(card, bg=CARD)
            row.pack(anchor="w", padx=8)
            val = tk.Label(row, text="--", bg=CARD, fg=TXT, font=FONT_BIG)
            val.pack(side=tk.LEFT)
            tk.Label(row, text=unit, bg=CARD, fg=DIM, font=FONT_S).pack(side=tk.LEFT, padx=(2, 0), pady=(8, 0))
            bar = tk.Canvas(card, height=4, bg="#0d1319", highlightthickness=0)
            bar.pack(fill=tk.X, padx=8, pady=(2, 8))
            fill = bar.create_rectangle(0, 0, 0, 4, fill=ACCENT, outline="")
            self._cards[key] = (card, val, bar, fill)

    def _build_alarm(self, parent) -> None:
        self.lbl_alarm = tk.Label(parent, text="运行正常", bg="#0d241f", fg=ACCENT,
                                  font=FONT_B, anchor="w", padx=10, pady=6)
        self.lbl_alarm.pack(fill=tk.X, pady=(8, 0))

    def _build_pills(self, parent) -> None:
        f = tk.Frame(parent, bg=BG)
        f.pack(fill=tk.X, pady=(8, 0))
        self._pills = {}
        for key, name in [("pump", "进料"), ("heat", "加热"), ("in_valve", "进气"),
                          ("out_valve", "排气"), ("cool", "制冷"), ("drain", "出料"),
                          ("ack", "报警"), ("lost", "终端")]:
            lbl = tk.Label(f, text=name + " —", bg=CARD, fg=DIM, font=FONT_S,
                           padx=8, pady=2)
            lbl.pack(side=tk.LEFT, padx=(0, 6))
            self._pills[key] = lbl

    def _build_ai(self, parent) -> None:
        box = tk.Frame(parent, bg=CARD, highlightbackground=LINE, highlightthickness=1)
        box.pack(fill=tk.X, pady=(10, 0))
        tk.Label(box, text="AI 参谋（手机 / 电脑网关计算）", bg=CARD, fg=DIM,
                 font=FONT_S).pack(anchor="w", padx=10, pady=(6, 2))

        row = tk.Frame(box, bg=CARD)
        row.pack(fill=tk.X, padx=10)
        self.ai_state = tk.Label(row, text="等待 AI…", bg=CARD, fg=DIM, font=FONT_S)
        self.ai_state.pack(side=tk.LEFT)
        self.ai_risk = tk.Label(row, text="风险 --", bg=CARD, fg=TXT, font=FONT_B)
        self.ai_risk.pack(side=tk.RIGHT)

        self.ai_bar = tk.Canvas(box, height=6, bg="#0d1319", highlightthickness=0)
        self.ai_bar.pack(fill=tk.X, padx=10, pady=(4, 4))
        self.ai_bar_fill = self.ai_bar.create_rectangle(0, 0, 0, 6, fill=ACCENT, outline="")

        self.ai_trend = tk.Label(box, text="", bg=CARD, fg=TXT, font=FONT_S, justify=tk.LEFT)
        self.ai_trend.pack(anchor="w", padx=10)
        self.ai_advice = tk.Label(box, text="", bg=CARD, fg=WARN, font=FONT_S,
                                  anchor="w", justify=tk.LEFT, wraplength=520)
        self.ai_advice.pack(anchor="w", padx=10, pady=(2, 8), fill=tk.X)

    def _build_trend(self, parent) -> None:
        self.trend = tk.Canvas(parent, height=120, bg=BG, highlightthickness=0)
        self.trend.pack(fill=tk.X, pady=(8, 0))

    def _build_buttons(self, parent) -> None:
        f = tk.Frame(parent, bg=BG)
        f.pack(fill=tk.X, pady=(8, 0))
        btns = [("进料 开", "pump_on"), ("进料 停", "pump_off"),
                ("出料 开", "drain_on"), ("出料 停", "drain_off"),
                ("制冷 开", "cool_on"), ("制冷 停", "cool_off"),
                ("加热 开", "heat_on"), ("加热 停", "heat_off"),
                ("进气 开", "in_open"), ("进气 关", "in_close"),
                ("排气 开", "out_open"), ("排气 关", "out_close")]
        for text, cmd in btns:
            tk.Button(f, text=text, bg=CARD, fg=TXT, font=FONT_S, relief=tk.FLAT,
                      activebackground=LINE,
                      command=lambda c=cmd: self.plant.command(c)).pack(
                side=tk.LEFT, padx=2, pady=2)

        f2 = tk.Frame(parent, bg=BG)
        f2.pack(fill=tk.X, pady=(2, 0))
        for text, cmd, fg in [("报警确认", "ack", TXT), ("复位", "reset", TXT),
                              ("急停", "estop", DANGER), ("重置工况", "reset_all", WARN)]:
            if cmd == "reset_all":
                cb = self._reset_plant
            else:
                cb = (lambda c=cmd: self.plant.command(c))
            tk.Button(f2, text=text, bg=CARD, fg=fg, font=FONT_S, relief=tk.FLAT,
                      activebackground=LINE, command=cb).pack(side=tk.LEFT, padx=2, pady=2)

        tk.Button(f2, text="参数设置…", bg=CARD, fg=TXT, font=FONT_S, relief=tk.FLAT,
                  activebackground=LINE, command=self._open_params).pack(
            side=tk.RIGHT, padx=2, pady=2)

    def _build_events(self, parent) -> None:
        self.events = tk.Text(parent, height=8, bg=CARD, fg=DIM, font=("Consolas", 9),
                              relief=tk.FLAT, wrap=tk.WORD, state=tk.DISABLED)
        self.events.pack(fill=tk.BOTH, expand=True, pady=(6, 0))

    # ══════════════ 参数窗口 ══════════════
    def _reset_plant(self) -> None:
        self.plant.reset()
        self._pending.clear()

    def _toggle_ai(self) -> None:
        if self.gw is None:
            return
        self.gw.set_ai_enabled(not self.gw.ai_enabled)

    def _open_params(self) -> None:
        top = tk.Toplevel(self.root)
        top.title("工艺参数（演示可调）")
        top.geometry("640x720")
        top.configure(bg=BG)

        nb = ttk_notebook(top)
        for group, keys in PARAM_GROUPS.items():
            tab = tk.Frame(nb, bg=BG)
            nb.add(tab, text=group)
            _build_param_group(self, tab, keys)
        nb.pack(fill=tk.BOTH, expand=True, padx=8, pady=8)

    def _slider_changed(self, key, value) -> None:
        if self._syncing:
            return
        # 打开参数窗口时 set() 也会触发一次 command：值没变就别当成用户拖动
        try:
            if abs(float(value) - float(self.plant.params.get(key, -999))) < 1e-9:
                return
        except (TypeError, ValueError):
            pass
        self._pending[key] = float(value)
        if self._param_after is not None:
            self.root.after_cancel(self._param_after)
        self._param_after = self.root.after(250, self._flush_params)

    def _flush_params(self) -> None:
        self._param_after = None
        if not self._pending:
            return
        p = dict(self._pending)
        self._pending.clear()
        self.plant.set_params(p)

    # ══════════════ 动画 ══════════════
    def _animate(self) -> None:
        self._tick_n += 1
        s = self._last

        if s is not None:
            # 火苗：只在加热时显示，随机抖动
            heating = bool(s.get("heat"))
            for i, (outer, inner, cx) in enumerate(self._flames):
                if heating:
                    h = 70 + ((self._tick_n * 7 + i * 23) % 17) - 8
                    self.cv.coords(outer, *self._flame_pts(cx, 476, 34, h))
                    self.cv.itemconfig(outer, state=tk.NORMAL)
                    self.cv.itemconfig(inner, state=tk.NORMAL)
                else:
                    self.cv.itemconfig(outer, state=tk.HIDDEN)
                    self.cv.itemconfig(inner, state=tk.HIDDEN)

            # 气泡
            for i, b in enumerate(self._bubbles):
                if heating:
                    y = 340 - ((self._tick_n * 3 + i * 27) % 150)
                    self.cv.coords(b, 180 + i * 46, y, 186 + i * 46, y + 6)
                    self.cv.itemconfig(b, state=tk.NORMAL)
                else:
                    self.cv.itemconfig(b, state=tk.HIDDEN)

            # 叶轮
            import math
            ang = self._tick_n * 12 if s.get("pump") else 0
            for i, item in enumerate(self.imp):
                a = math.radians(ang + i * 120 - 90)
                self.cv.coords(item, 100, 440, 100 + 16 * math.cos(a), 440 + 16 * math.sin(a))

            # 流动虚线（dashoffset 在部分 Tk 版本不支持，忽略异常）
            for item, on in ((self.flow_loop, s.get("pump")),
                             (self.flow_in, s.get("in_valve")),
                             (self.flow_out, s.get("out_valve"))):
                self.cv.itemconfig(item, state=tk.NORMAL if on else tk.HIDDEN)

        self.root.after(100, self._animate)

    # ══════════════ 刷新 ══════════════
    def _tick(self) -> None:
        s = self.plant.snapshot()
        self._last = s
        lim = s["limits"]

        # 读数卡
        for key, text, frac, over in [
            ("temp", "%.1f" % s["temp"], s["temp"] / lim["temp"], s["temp"] >= lim["temp"]),
            ("press", "%.2f" % s["press"], s["press"] / lim["press"], s["press"] >= lim["press"]),
            ("level", "%.0f" % s["level"], s["level"] / 100.0, s["level"] <= lim["level"]),
            ("gas", "%.0f" % s["gas"], s["gas"] / lim["gas"], s["gas"] >= lim["gas"]),
        ]:
            card, val, bar, fill = self._cards[key]
            val.config(text=text, fg=DANGER if over else TXT)
            bar.update_idletasks()
            w = max(1, bar.winfo_width())
            bar.coords(fill, 0, 0, int(max(0.0, min(1.0, frac)) * w), 4)
            bar.itemconfig(fill, fill=DANGER if over else ACCENT)

        # 报警条
        if s["alarm"]:
            self.lbl_alarm.config(text="报警：" + (s["alarm_text"] or ""),
                                  bg="#2b0d0d", fg=DANGER)
        else:
            self.lbl_alarm.config(text="运行正常", bg="#0d241f", fg=ACCENT)

        # 胶囊
        for key, name, on in [("pump", "进料", s["pump"]), ("heat", "加热", s["heat"]),
                              ("in_valve", "进气", s["in_valve"]),
                              ("out_valve", "排气", s["out_valve"]),
                              ("cool", "制冷", s["cool"]), ("drain", "出料", s["drain"])]:
            self._pills[key].config(text=name + (" 运行" if on else " 停"),
                                    bg=ACCENT if on else CARD,
                                    fg="#0b2b26" if on else DIM)
        self._pills["ack"].config(text="报警" + (" 已确认" if s["ack"] else " 未确认"),
                                  bg=ACCENT if (s["alarm"] and s["ack"]) else CARD,
                                  fg="#0b2b26" if (s["alarm"] and s["ack"]) else DIM)
        self._pills["lost"].config(text="终端 " + ("失联" if s["lost"] else "在线"),
                                   bg=DANGER if s["lost"] else ACCENT,
                                   fg="#2b0b0b" if s["lost"] else "#0b2b26")

        self.lbl_term.config(text="终端 " + ("失联" if s["lost"] else "在线"),
                             fg=DANGER if s["lost"] else ACCENT)
        self.lbl_estop.config(text="急停 " + ("on" if s["estop"] else "off"),
                              fg=DANGER if s["estop"] else DIM)
        self.lbl_clock.config(text=__import__("time").strftime("%H:%M:%S"))

        # 场景
        liq = max(0.0, min(100.0, s["level"])) / 100.0
        y = 352 - liq * 304
        self.cv.coords(self.liq_rect, 148, y, 452, 352)
        self.cv.coords(self.wave, 148, y, 452, y)
        self.cv.itemconfig(self.gas_rect, state=tk.NORMAL if s["gas"] > lim["gas"] * 0.1 else tk.HIDDEN)
        self.cv.itemconfig(self.gas_rect, stipple="gray25" if s["gas"] > lim["gas"] * 0.5 else "gray12")
        def onoff(b):
            return "运行" if b else "停"
        self.cv.itemconfig(self.cv_state,
                           text="加热 %s · 进料 %s · 制冷 %s · 出料 %s" % (
                               onoff(s["heat"]), onoff(s["pump"]),
                               onoff(s["cool"]), onoff(s["drain"])))

        # 出料管高亮 / 制冷机亮灯
        self.cv.itemconfig(self.flow_drain, state=tk.NORMAL if s["drain"] else tk.HIDDEN)
        self.cv.itemconfig(self.cool_box,
                           fill="#12384f" if s["cool"] else CARD,
                           outline="#4a9eff" if s["cool"] else LINE)
        self.cv.itemconfig(self.cool_txt,
                           text="制冷机 运行" if s["cool"] else "制冷机 停",
                           fill="#7fd8e6" if s["cool"] else DIM)

        for group, on, color in ((self.v_in, s["in_valve"], ACCENT),
                                 (self.v_out, s["out_valve"], ACCENT)):
            for item in group:
                self.cv.itemconfig(item, fill=color if on else LINE)

        # AI 面板
        ai = self.plant.ai_view()
        alive = ai.get("age_ms", -1) is not None and 0 <= ai.get("age_ms", -1) <= 5000
        if not alive:
            self.ai_state.config(text="等待网关回传 AI…", fg=DIM)
            self.ai_risk.config(text="风险 --")
            self.ai_trend.config(text="")
            self.ai_advice.config(text="")
            self.ai_bar.coords(self.ai_bar_fill, 0, 0, 0, 6)
        elif not ai.get("enabled", True):
            self.ai_state.config(text="AI 辅助已关闭（只剩硬联锁）", fg=WARN)
            self.ai_risk.config(text="风险 --")
            self.ai_trend.config(text="")
            self.ai_advice.config(text="关闭时：无趋势预警、无确认卡提案；硬联锁照常拦截危险操作", fg=DIM)
            self.ai_bar.coords(self.ai_bar_fill, 0, 0, 0, 6)
        else:
            self.ai_state.config(text="AI 辅助在线", fg=ACCENT)
            risk = int(ai.get("risk", 0))
            self.ai_risk.config(text="风险 %d / 100" % risk,
                                fg=DANGER if risk >= 70 else (WARN if risk >= 40 else TXT))
            self.ai_trend.config(text="温度 %+.2f ℃/s%s · 气体 %+.2f ppm/s%s" % (
                ai.get("temp_slope", 0.0), self._eta_text(ai.get("temp_eta", -1)),
                ai.get("gas_slope", 0.0), self._eta_text(ai.get("gas_eta", -1))))
            self.ai_advice.config(text=ai.get("advice", ""), fg=WARN)
            self.ai_bar.update_idletasks()
            w = max(1, self.ai_bar.winfo_width())
            self.ai_bar.coords(self.ai_bar_fill, 0, 0, int(risk / 100.0 * w), 6)
            self.ai_bar.itemconfig(self.ai_bar_fill,
                                   fill=DANGER if risk >= 70 else (WARN if risk >= 40 else ACCENT))

        self.btn_ai.config(text=("AI 辅助：开" if (self.gw and self.gw.ai_enabled)
                                 else "AI 辅助：关" if self.gw else "AI 开关（手机端）"),
                           state=tk.NORMAL if self.gw else tk.DISABLED)
        self.lbl_mode.config(text=("串口 %s %s" % (self.gw.port,
                               "已开" if self.gw.connected else "未开")) if self.gw else "")

        # 趋势
        self._hist_t.append(s["temp"])
        self._hist_temp.append(s["temp"])
        self._hist_gas.append(s["gas"])
        self._hist_press.append(s["press"])
        self._draw_trend()

        # 事件
        ev = self.plant.recent_events(14)
        text = "\n".join("[%s] %s" % (e["ts"], e["text"]) for e in reversed(ev))
        if self.events.get("1.0", tk.END).strip() != text.strip():
            self.events.config(state=tk.NORMAL)
            self.events.delete("1.0", tk.END)
            self.events.insert("1.0", text)
            self.events.config(state=tk.DISABLED)

        # 参数滑块同步（不覆盖正在拖的）
        if self._sliders:
            self._syncing = True
            for k, sc in self._sliders.items():
                v = s["params"].get(k)
                if v is not None and abs(float(sc.get()) - v) > 1e-9:
                    sc.set(v)
            self._syncing = False

        self.root.after(250, self._tick)

    @staticmethod
    def _eta_text(eta) -> str:
        try:
            eta = int(eta)
        except (TypeError, ValueError):
            return ""
        if eta == 0:
            return " · 已超限"
        if eta > 0:
            return " · 预计 %d 秒后超限" % eta
        return ""

    def _draw_trend(self) -> None:
        c = self.trend
        c.delete("all")
        w = max(200, c.winfo_width())
        h = 120
        c.create_line(0, h - 1, w, h - 1, fill="#20303f")
        n = 300
        top = 16                       # 顶部留给图例
        for arr, color, mx in ((self._hist_temp, "#ff9d3c", 110.0),
                               (self._hist_gas, "#b6e34b", 100.0),
                               (self._hist_press, "#4a9eff", 4.0)):
            if len(arr) < 2:
                continue
            pts = []
            for i, v in enumerate(arr):
                x = i * (w - 8) / (n - 1) + 4
                y = h - 4 - min(1.0, v / mx) * (h - 4 - top)
                pts.extend((x, y))
            c.create_line(*pts, fill=color, width=2)

        # 图例：三条线各是什么（2026-12-25 用户反馈"这个线给个注释"）
        #   每条各自按自己的量程归一化，所以是"趋势"不是绝对值对比
        lx = 6
        for label, color in (("温度 ℃", "#ff9d3c"),
                             ("气体 ppm", "#b6e34b"),
                             ("压力 MPa", "#4a9eff")):
            c.create_line(lx, 8, lx + 14, 8, fill=color, width=2)
            c.create_text(lx + 18, 8, text=label, anchor="w", fill=color,
                          font=("Microsoft YaHei UI", 8))
            lx += 108

    # ══════════════ 运行 ══════════════
    def run(self) -> None:
        self.root.mainloop()


# ── ttk.Notebook 的薄封装（避免顶部 import ttk 时名字冲突）──
def ttk_notebook(parent):
    from tkinter import ttk
    return ttk.Notebook(parent)


def _build_param_group(gui, parent, keys) -> None:
    parent.configure(bg=BG)
    for i, key in enumerate(keys):
        label, unit, lo, hi, step = PARAMS[key]
        row = tk.Frame(parent, bg=BG)
        row.pack(fill=tk.X, padx=10, pady=6)
        tk.Label(row, text=label, bg=BG, fg=TXT, font=FONT_S, width=14,
                 anchor="w").pack(side=tk.LEFT)
        out = tk.Label(row, text="", bg=BG, fg=DIM, font=FONT_S, width=10, anchor="e")
        out.pack(side=tk.RIGHT)
        sc = tk.Scale(row, from_=lo, to=hi, resolution=step, orient=tk.HORIZONTAL,
                      showvalue=False, bg=BG, fg=TXT, troughcolor=CARD,
                      highlightthickness=0, activebackground=ACCENT, length=300)
        sc.pack(side=tk.LEFT, fill=tk.X, expand=True, padx=8)
        sc.set(gui.plant.params.get(key, lo))
        sc.configure(command=lambda v, k=key, o=out, u=unit: (
            o.config(text=fmt(v) + u), gui._slider_changed(k, v))[0])
        out.config(text=fmt(sc.get()) + unit)
        gui._sliders[key] = sc
        gui._vals[key] = out
