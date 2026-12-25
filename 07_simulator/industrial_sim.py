"""工业仿真器 —— 模拟一个「人员禁入」的密闭工艺舱（带可视化 HMI）。

为什么要它
==========
真实工业设备（PLC/变频器/传感器）买不起也接不了，但**协议语义必须是真的**：
执行器有状态、传感器有惯性、超限有报警、失联必须进安全状态。
所以这里用纯 Python 造一台"讲道理"的虚拟设备，把工业侧的复杂度补上。

它模拟的对象（一个**真空/密闭热处理舱**，人员禁入）
====================================================
    执行器：进料泵 / 出料泵 / 加热器 / 制冷机 / 进气阀 / 排气阀
    传感器：舱内温度 / 压力 / 液位 / 气体浓度
    禁入原因：高温 + 有毒气体
    （这套 4 执行器 + 4 传感器的组合也适合：反应釜、涂装烘干炉、危化品储罐）

安全设计（对齐 04_docs/工业场景设计.md）
========================================
1. **硬联锁**：加热必须有液位（干烧保护）；进气与排气不能同时关死
2. **阈值报警**：超温 / 超压 / 低液位 / 高气体
3. **失联兜底（fail-safe）**：10 秒没收到心跳或指令 → 自动停加热、关进气阀
4. **操作留痕**：每条指令与状态变化都进事件表

物理模型（都是可调参数，常量只是默认值）
========================================
    加热：temp += heat_rate * dt（有液位时），否则向 ambient 散热
    泵  ：液位 += pump_flow * dt，压力 += pump_press * dt（进料泵，不是循环）
    出料：液位 -= drain_flow * dt（溶液多了往外排）
    制冷：temp -= cool_rate * dt，最低 cool_min（AI 恢复"温度高了给个制冷"）
    加热：同时蒸发（液位 -= evap_level * dt）与挥发（气体 += vapor * dt）
    进气：气体 += in_gas * dt，压力 += in_press * dt（**只加气，不补液**）
    排气：压力 -= out_press * dt，气体 -= out_gas * dt
    热胀：压力随加热增量上升（thermal_press）
    渗漏：气体来源（leak），默认 0，演示时可加
    演示倍速 time_scale：只放大步长，不改物理

接口（HTTP + JSON，纯标准库，零依赖）
====================================
    GET  /status      当前工况（JSON，给手机/外部看）
    GET  /events?n=20 最近事件
    POST /cmd         {"action":"pump_on"} 等
    POST /heartbeat   终端心跳（每 2~5 秒一次）

    另有 HMI（默认 127.0.0.1:8712，浏览器打开）：
    GET  /            可视化面板（hmi.html）
    GET  /api/state   工况 + 最近事件
    POST /api/param   改工艺参数（演示用）
    POST /api/cmd     模拟器侧下发动作（演示用，和 /cmd 等价）
    POST /api/reset   工况归零（执行器全停、传感器回初值、参数保留）

动作名
======
    pump_on / pump_off        进料泵（补液）
    drain_on / drain_off      出料泵（排液）
    heat_on / heat_off        加热器
    cool_on / cool_off        制冷机
    in_open / in_close        进气阀
    out_open / out_close      排气阀
    ack                       报警确认
    reset                     复位（清报警、恢复待机）
    estop                     急停（全部停机）

用法
====
    python industrial_sim.py                 # 默认 0.0.0.0:8710（本机 HTTP）
    python industrial_sim.py --port 8710 --quiet
    python industrial_sim.py --remote http://192.168.43.1:8711   # 反向轮询手机
    python industrial_sim.py --remote ... --hmi 8712             # 同时开可视化面板
"""
from __future__ import annotations

import argparse
import json
import os
import random
import threading
import time
import urllib.request
from datetime import datetime
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

# ── 报警阈值（默认值，HMI 可改）────────────────────────────
TEMP_MAX = 85.0          # 温度上限 ℃
PRESS_MAX = 3.0          # 压力上限 MPa
LEVEL_MIN = 20.0         # 液位下限 %
GAS_MAX = 50.0           # 气体浓度上限 ppm

HEAT_LEVEL_MIN = 8.0     # 液位低于此值禁止加热（干烧保护）

LOST_TIMEOUT = 10.0      # 失联判定（秒）
TICK = 1.0               # 仿真步长（秒）

# ── 可调工艺参数（HMI 上拖动，默认值 = 原来写死的常量）──────
DEFAULT_PARAMS = {
    # 热工（**以下都是"真实时间"量级**；默认 time_scale=20，看到的速率 = 这些 ×20）
    "ambient": 25.0,         # 环境温度 ℃
    "heat_rate": 0.08,       # 满功率升温速率 ℃/s（≈4.8℃/min）
    "cool_k": 0.0015,        # 散热系数 /s（时间常数≈11 分钟）
    "heat_stop": 95.0,       # 温度硬保护：到时自动切加热 ℃
    "cool_rate": 0.075,      # 制冷速率 ℃/s（≈4.5℃/min）
    "cool_min": 20.0,        # 制冷下限 ℃（冷媒温度，降不到更低）
    # 进料泵（A21）：把液体泵进舱内 —— 不是"循环"，也不抽液
    "pump_flow": 0.10,       # 送液速率 %/s（≈6%/min）
    "pump_press": 0.00225,   # 泵压 MPa/s（≈0.135MPa/min）
    "pump_max_level": 98.0,  # 液位到此禁止启泵（防溢流）
    # 出料泵：溶液多了就往舱外排
    "drain_flow": 0.11,      # 出料速率 %/s
    # 干烧保护 + 加热的副作用
    "heat_min_level": 8.0,   # 液位低于此值禁止加热
    "evap_level": 0.0125,    # 加热时蒸发掉液位 %/s
    "vapor": 0.015,          # 加热时物料挥发 ppm/s
    # 进气阀（A23）：通工艺气体 —— 只加气、带压，不碰液位
    "in_gas": 0.11,          # 带入气体 ppm/s
    "in_press": 0.001,       # 供气带压 MPa/s
    # 排气阀（A27）：泄压 + 把气体带走
    "out_press": 0.0045,     # 泄压速率 MPa/s
    "out_gas": 0.15,         # 排出气体 ppm/s
    # 其他过程量
    "leak": 0.0,             # 环境渗漏 ppm/s（默认 0）
    "thermal_press": 0.0015, # 热胀系数 MPa/℃（升温会涨压）
    # 报警阈值
    "temp_max": 85.0,
    "press_max": 3.0,
    "level_min": 20.0,
    "gas_max": 50.0,
    # 演示
    "time_scale": 20.0,      # 演示倍速（1.0 = 真实时间；默认 ×20 相当于原来的演示节奏）
    "noise": 0.0,            # 传感器噪声（只影响上报值，不影响内部状态）
}

# 参数合法范围：服务端兜底，别信前端
PARAM_RANGE = {
    "ambient": (0.0, 45.0),
    "heat_rate": (0.01, 0.5),
    "cool_k": (0.0, 0.05),
    "heat_stop": (60.0, 115.0),
    "cool_rate": (0.01, 0.5),
    "cool_min": (5.0, 40.0),
    "pump_flow": (0.01, 0.5),
    "pump_press": (0.0, 0.02),
    "pump_max_level": (80.0, 100.0),
    "drain_flow": (0.01, 0.5),
    "heat_min_level": (0.0, 30.0),
    "evap_level": (0.0, 0.2),
    "in_gas": (0.0, 1.5),
    "in_press": (0.0, 0.02),
    "out_press": (0.0, 0.04),
    "out_gas": (0.0, 1.5),
    "vapor": (0.0, 0.8),
    "leak": (0.0, 0.5),
    "thermal_press": (0.0, 0.02),
    "temp_max": (30.0, 110.0),
    "press_max": (0.2, 5.0),
    "level_min": (0.0, 80.0),
    "gas_max": (1.0, 150.0),
    "time_scale": (0.1, 60.0),
    "noise": (0.0, 3.0),
}

# 报警位
AL_TEMP = 1
AL_PRESS = 2
AL_LEVEL = 4
AL_GAS = 8
AL_LOST = 16
AL_ESTOP = 32

ALARM_NAMES = [
    (AL_TEMP, "超温"),
    (AL_PRESS, "超压"),
    (AL_LEVEL, "低液位"),
    (AL_GAS, "气体超标"),
    (AL_LOST, "终端失联"),
    (AL_ESTOP, "急停"),
]


class Plant:
    """工艺舱状态机 + 一张假但讲道理的物理模型。"""

    def __init__(self) -> None:
        self.lock = threading.Lock()
        self.params: dict = dict(DEFAULT_PARAMS)
        self._reset_locked()

    # ── 复位（保留参数）────────────────────────────────────
    def _reset_locked(self) -> None:
        # 执行器
        self.pump = False
        self.heat = False
        self.in_valve = False
        self.out_valve = False
        self.cool = False          # 制冷机（AI 恢复 / 面板手动）
        self.drain = False         # 出料泵（液位偏高时排液）

        # 传感器（初值：舱内已有一点温度，液位中等）
        self.temp = 28.0
        self.press = 0.2
        self.level = 62.0
        self.gas = 3.0

        self.estop = False
        self.acknowledged = False       # 报警已确认（只是清显示，不改工况）
        self.alarm = 0
        self.last_beat = time.time()
        self.lost = False
        self.ai: dict = {}              # 手机回传的 AI 摘要（只给 HMI 看）
        self.ai_ts = 0.0
        self.events: list[dict] = []
        self.boot_ts = time.time()

    def reset(self) -> None:
        """HMI 上的「工况归零」：执行器全停、传感器回初值，参数保留。"""
        with self.lock:
            self._reset_locked()
            self.log("reset", "工况已归零（参数保留）")

    def set_params(self, updates: dict) -> dict:
        """改工艺参数（HMI 用）。返回实际生效的值；不认识的键直接忽略。"""
        with self.lock:
            changed = {}
            for k, v in updates.items():
                if k not in PARAM_RANGE:
                    continue
                lo, hi = PARAM_RANGE[k]
                try:
                    fv = float(v)
                except (TypeError, ValueError):
                    continue
                fv = max(lo, min(hi, fv))
                self.params[k] = fv
                changed[k] = fv
            if changed:
                self.log("param", "参数调整：" + " ".join(
                    "%s=%g" % (k, v) for k, v in changed.items()))
            return changed

    # ── 事件 ──────────────────────────────────────────────
    def log(self, kind: str, text: str) -> None:
        self.events.append({
            "ts": datetime.now().strftime("%H:%M:%S"),
            "kind": kind,
            "text": text,
        })
        if len(self.events) > 200:
            self.events = self.events[-200:]

    def recent_events(self, n: int = 12) -> list[dict]:
        with self.lock:
            return list(self.events[-n:])

    # ── AI 摘要（手机算、随 /sync 回传，只服务 HMI 大屏）─────
    def set_ai(self, ai: dict) -> None:
        with self.lock:
            self.ai = dict(ai)
            self.ai_ts = time.time()

    def ai_view(self) -> dict:
        with self.lock:
            d = dict(self.ai)
            d["age_ms"] = int((time.time() - self.ai_ts) * 1000) if self.ai_ts else -1
            return d

    # ── 报警计算 ──────────────────────────────────────────
    def _calc_alarm(self) -> None:
        p = self.params
        a = 0
        if self.temp >= p["temp_max"]:
            a |= AL_TEMP
        if self.press >= p["press_max"]:
            a |= AL_PRESS
        if self.level <= p["level_min"]:
            a |= AL_LEVEL
        if self.gas >= p["gas_max"]:
            a |= AL_GAS
        if self.lost:
            a |= AL_LOST
        if self.estop:
            a |= AL_ESTOP

        if a != self.alarm:
            # 新出现的报警需要重新确认
            new = a & ~self.alarm
            if new:
                self.acknowledged = False
            self.alarm = a
            if a:
                self.log("alarm", "报警：" + self.alarm_text(a))
            else:
                self.log("alarm", "报警解除")

    def alarm_text(self, mask: int | None = None) -> str:
        mask = self.alarm if mask is None else mask
        if mask == 0:
            return ""
        names = [n for bit, n in ALARM_NAMES if mask & bit]
        return "/".join(names)

    def enter_safe(self, why: str) -> None:
        """主动进入安全状态：停加热、关进气阀，并标记失联。
        反向轮询模式下，手机（终端）联系不上时由电脑调用。"""
        with self.lock:
            if self.lost:
                return
            self.lost = True
            self.heat = False
            self.in_valve = False
            self.log("safety", why)

    # ── 每步物理 ──────────────────────────────────────────
    def step(self, dt: float) -> None:
        with self.lock:
            p = self.params
            dt = dt * max(0.1, min(p["time_scale"], 60.0))

            # 失联判定：到时间就进安全状态（只做一次）
            if not self.lost and time.time() - self.last_beat > LOST_TIMEOUT:
                self.lost = True
                self.log("safety", "终端失联 %.0f 秒 → 自动停加热、关进气阀" % LOST_TIMEOUT)
                self.heat = False
                self.in_valve = False

            if self.estop:
                self.pump = self.heat = False
                self.in_valve = self.out_valve = False
                self.cool = self.drain = False

            # 加热：有液位才升温，否则向环境温度散热
            #   加热同时会蒸发（液位↓）和挥发（气体↑）——这是过程副作用，不是执行器
            #   直接改出来的（2026-12-16 改：原来"进气阀补液"把进气/补液混成一个阀，
            #   语义不对，故拆开：进料泵负责液位、进气阀只管气体）
            dtemp = 0.0
            if self.heat and self.level > p["heat_min_level"]:
                dtemp = p["heat_rate"] * dt
                self.temp += dtemp
                self.level -= p["evap_level"] * dt      # 蒸发
                if p["vapor"] > 0:
                    self.gas += p["vapor"] * dt
            else:
                self.temp -= (self.temp - p["ambient"]) * p["cool_k"] * dt

            # 制冷机：开则按 cool_rate 降温，最低到 cool_min
            #   （AI 自动恢复"温度高了给个制冷"就靠这个执行器——原来模型只有加热、
            #    没有降温手段，所以只能干等它慢慢散热，那就不是"恢复"而是"等"了）
            if self.cool:
                self.temp -= p["cool_rate"] * dt
                if self.temp < p["cool_min"]:
                    self.temp = p["cool_min"]

            # 液位：进料泵加液，出料泵排液
            if self.pump:
                self.level += p["pump_flow"] * dt
            if self.drain:
                self.level -= p["drain_flow"] * dt
            self.level = max(0.0, min(100.0, self.level))

            # 防溢流：液位到顶自动停泵（硬保护，和 95℃ 切加热同一类）
            if self.pump and self.level >= 100.0:
                self.pump = False
                self.log("safety", "液位 100% → 防溢流自动停泵")

            # 压力：泵打压；进气带压；排气阀泄压；升温热胀
            if self.pump:
                self.press += p["pump_press"] * dt
            if self.in_valve:
                self.press += p["in_press"] * dt
            if self.out_valve:
                self.press -= p["out_press"] * dt
            if dtemp:
                self.press += p["thermal_press"] * dtemp
            self.press = max(0.0, min(6.0, self.press))

            # 气体：进气带进来，排气带走，另有挥发（上面）与渗漏
            if self.in_valve:
                self.gas += p["in_gas"] * dt
            if self.out_valve:
                self.gas -= p["out_gas"] * dt
            if p["leak"] > 0:
                self.gas += p["leak"] * dt
            self.gas = max(0.0, min(200.0, self.gas))

            # 温度上限保护：到 heat_stop 自动切加热（硬件保护）
            if self.temp >= p["heat_stop"] and self.heat:
                self.heat = False
                self.log("safety", "温度 %.0f℃ → 硬件保护切断加热" % p["heat_stop"])

            self.temp = max(20.0, min(120.0, self.temp))
            self._calc_alarm()

    # ── 指令 ──────────────────────────────────────────────
    def command(self, action: str) -> tuple[bool, str]:
        """执行一条指令。返回 (ok, 给终端看的回执)。"""
        with self.lock:
            self.last_beat = time.time()
            if self.lost:
                self.lost = False
                self.log("safety", "终端恢复通信")

            p = self.params
            if self.estop and action not in ("reset",):
                return False, "急停中，需先复位"

            if action == "pump_on":
                if self.level >= p["pump_max_level"]:
                    return False, "液位 %.0f%% 已满，禁止启动进料泵（溢流风险）" % self.level
                self.pump = True
                self.log("cmd", "进料泵 启动")
                return True, "进料泵已启动"

            if action == "pump_off":
                self.pump = False
                self.log("cmd", "进料泵 停止")
                return True, "进料泵已停止"

            if action == "heat_on":
                if self.level <= p["heat_min_level"]:
                    return False, "液位 %.0f%% 低于 %.0f%% 安全下限，干烧风险，拒绝加热" % (
                        self.level, p["heat_min_level"])
                self.heat = True
                self.log("cmd", "加热器 启动")
                return True, "加热器已启动（%.0f℃ → 目标 %.0f℃）" % (self.temp, p["temp_max"])

            if action == "heat_off":
                self.heat = False
                self.log("cmd", "加热器 停止")
                return True, "加热器已停止"

            if action == "in_open":
                self.in_valve = True
                self.log("cmd", "进气阀 打开")
                return True, "进气阀已打开"

            if action == "in_close":
                self.in_valve = False
                self.log("cmd", "进气阀 关闭")
                return True, "进气阀已关闭"

            if action == "out_open":
                self.out_valve = True
                self.log("cmd", "排气阀 打开")
                return True, "排气阀已打开"

            if action == "out_close":
                self.out_valve = False
                self.log("cmd", "排气阀 关闭")
                return True, "排气阀已关闭"

            if action == "cool_on":
                self.cool = True
                self.log("cmd", "制冷机 启动")
                return True, "制冷机已启动（目标冷却到 %.0f℃）" % p["cool_min"]

            if action == "cool_off":
                self.cool = False
                self.log("cmd", "制冷机 停止")
                return True, "制冷机已停止"

            if action == "drain_on":
                self.drain = True
                self.log("cmd", "出料泵 启动")
                return True, "出料泵已启动"

            if action == "drain_off":
                self.drain = False
                self.log("cmd", "出料泵 停止")
                return True, "出料泵已停止"

            if action == "ack":
                self.acknowledged = True
                self.log("cmd", "报警已确认")
                return True, "报警已确认"

            if action == "reset":
                self.estop = False
                self.pump = self.heat = False
                self.in_valve = self.out_valve = False
                self.cool = self.drain = False
                self.acknowledged = True
                self.log("cmd", "系统复位")
                return True, "已复位（全部停止）"

            if action == "estop":
                self.estop = True
                self.pump = self.heat = False
                self.in_valve = self.out_valve = False
                self.cool = self.drain = False
                self.log("safety", "急停触发：全部执行器停止")
                return True, "急停已执行"

            return False, "未知动作：%s" % action

    # ── 状态快照 ──────────────────────────────────────────
    def snapshot(self) -> dict:
        with self.lock:
            # 先重算一次报警位：指令刚改过执行器状态时，
            # 物理步进还没跑，不重算的话回执里的报警是旧值（踩过）
            self._calc_alarm()
            p = self.params
            noise = float(p.get("noise", 0.0))

            def nz(v: float) -> float:
                return round(v + random.gauss(0.0, noise), 1) if noise > 0 else round(v, 1)

            return {
                "temp": nz(self.temp),
                "press": round(self.press + (random.gauss(0.0, noise * 0.02) if noise > 0 else 0), 2),
                "level": nz(self.level),
                "gas": round(self.gas + (random.gauss(0.0, noise) if noise > 0 else 0), 1),
                "pump": self.pump,
                "heat": self.heat,
                "in_valve": self.in_valve,
                "out_valve": self.out_valve,
                "cool": self.cool,
                "drain": self.drain,
                "alarm": self.alarm,
                "alarm_text": self.alarm_text(),
                "ack": self.acknowledged,
                "estop": self.estop,
                "lost": self.lost,
                "uptime": int(time.time() - self.boot_ts),
                "limits": {
                    "temp": p["temp_max"],
                    "press": p["press_max"],
                    "level": p["level_min"],
                    "gas": p["gas_max"],
                    "heat_stop": p["heat_stop"],
                },
                "params": dict(p),
            }


PLANT = Plant()


# ── 仿真线程 ──────────────────────────────────────────────
def sim_loop(quiet: bool) -> None:
    while True:
        PLANT.step(TICK)
        if not quiet:
            s = PLANT.snapshot()
            print("[sim] %.1f℃ %.2fMPa 液位%.0f%% 气体%.0fppm | 泵%d 加热%d 进气%d 排气%d | %s"
                  % (s["temp"], s["press"], s["level"], s["gas"],
                     s["pump"], s["heat"], s["in_valve"], s["out_valve"],
                     s["alarm_text"] or "正常"), flush=True)
        time.sleep(TICK)


# ── 反向轮询（手机做服务端，电脑主动去同步）──────────────
#
# 为什么有这个模式
# ----------------
# 正向（手机来连电脑的 8710）会被 Windows 防火墙拦，而且要求两边同一网段。
# 反过来就干净得多：
#   · 手机开热点当下"中心"，电脑作为客户端连上去
#   · 电脑每 200ms 主动 POST 一次：上报工况 + 领取指令
#   · Android 不拦入站，所以手机侧不用做任何系统配置
# 工业上这就是"设备网关主动上报 + 拉令"，是 NAT/防火墙后面常见做法。
#
# 一次往返完成三件事：
#   ① 上报当前工况（status）
#   ② 回填上一条指令的执行结果（results）
#   ③ 领取新指令（cmds）
def remote_loop(url: str, quiet: bool) -> None:
    results: list[dict] = []          # 待回填的指令结果
    last_ok = time.time()
    tick = 0.2
    last_print = 0.0

    while True:
        body = {"status": PLANT.snapshot(), "results": results}
        results = []
        try:
            data = json.dumps(body, ensure_ascii=False).encode("utf-8")
            req = urllib.request.Request(
                url.rstrip("/") + "/sync", data=data,
                headers={"Content-Type": "application/json"},
            )
            with urllib.request.urlopen(req, timeout=2) as resp:
                reply = json.loads(resp.read().decode("utf-8"))
            last_ok = time.time()
            with PLANT.lock:
                PLANT.last_beat = time.time()
                PLANT.lost = False

            # 响应体两种都认：老版是纯数组 [cmds]，新版是 {"cmds": [...], "ai": {...}}
            if isinstance(reply, list):
                cmds, ai = reply, None
            else:
                cmds, ai = reply.get("cmds", []), reply.get("ai")
            if isinstance(ai, dict):
                PLANT.set_ai(ai)          # AI 摘要只给 HMI 大屏用，不进终端链路

            for c in cmds:
                cid = c.get("id", 0)
                action = str(c.get("action", ""))
                ok, text = PLANT.command(action)
                results.append({"id": cid, "ok": ok, "text": text})

            if not quiet and time.time() - last_print >= 1.0:
                last_print = time.time()
                s = PLANT.snapshot()
                print("[sim] %.1f℃ %.2fMPa 液位%.0f%% 气体%.0fppm | 泵%d 加热%d 进气%d 排气%d | %s"
                      % (s["temp"], s["press"], s["level"], s["gas"],
                         s["pump"], s["heat"], s["in_valve"], s["out_valve"],
                         s["alarm_text"] or "正常"), flush=True)
        except Exception as e:                     # noqa: BLE001
            # 联系不上手机＝终端失联；超过 10 秒就进安全状态
            if time.time() - last_ok > LOST_TIMEOUT:
                PLANT.enter_safe("终端（手机）失联 %.0f 秒 → 自动停加热、关进气阀" % LOST_TIMEOUT)
            if not quiet:
                print("[sim] 同步失败：%s %s" % (type(e).__name__, e), flush=True)
        time.sleep(tick)


# ── HTTP（原有接口：手机 / 脚本用）───────────────────────
class Handler(BaseHTTPRequestHandler):
    server_version = "WVATSim/0.2"

    def log_message(self, fmt, *args):      # 静音默认访问日志
        pass

    def _send(self, obj, code: int = 200) -> None:
        body = json.dumps(obj, ensure_ascii=False).encode("utf-8")
        self.send_response(code)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self) -> None:
        if self.path.startswith("/status"):
            self._send(PLANT.snapshot())
            return
        if self.path.startswith("/events"):
            n = 20
            if "n=" in self.path:
                try:
                    n = int(self.path.split("n=")[1].split("&")[0])
                except ValueError:
                    pass
            self._send({"events": PLANT.recent_events(n)})
            return
        if self.path == "/":
            self._send({"service": "WVAT industrial simulator",
                        "endpoints": ["/status", "/events?n=20", "POST /cmd", "POST /heartbeat"]})
            return
        self._send({"error": "not found"}, 404)

    def do_POST(self) -> None:
        try:
            length = int(self.headers.get("Content-Length") or 0)
            raw = self.rfile.read(length) if length else b"{}"
            data = json.loads(raw.decode("utf-8") or "{}")
        except Exception as e:                    # noqa: BLE001
            self._send({"ok": False, "text": "请求解析失败：%s" % e}, 400)
            return

        if self.path.startswith("/heartbeat"):
            with PLANT.lock:
                was_lost = PLANT.lost
                PLANT.last_beat = time.time()
                PLANT.lost = False
                if was_lost:
                    PLANT.log("safety", "终端恢复通信")
            self._send({"ok": True})
            return

        if self.path.startswith("/cmd"):
            action = str(data.get("action", "")).strip()
            ok, text = PLANT.command(action)
            self._send({"ok": ok, "text": text, "state": PLANT.snapshot()})
            return

        self._send({"error": "not found"}, 404)


# ── HMI（可视化面板，只绑 127.0.0.1）──────────────────────
HMI_HTML = os.path.join(os.path.dirname(os.path.abspath(__file__)), "hmi.html")


class HmiHandler(BaseHTTPRequestHandler):
    """浏览器面板用的接口。只在本机监听，不参与终端链路。"""

    server_version = "WVATHmi/0.2"

    def log_message(self, fmt, *args):
        pass

    def _send(self, obj, code: int = 200) -> None:
        body = json.dumps(obj, ensure_ascii=False).encode("utf-8") \
            if not isinstance(obj, bytes) else obj
        ctype = "application/json; charset=utf-8"
        if isinstance(obj, bytes):
            ctype = "text/html; charset=utf-8"
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self) -> None:
        if self.path in ("/", "/index.html"):
            try:
                with open(HMI_HTML, "rb") as fh:
                    self._send(fh.read())
            except OSError as e:
                self._send({"error": "hmi.html 读不到：%s" % e}, 500)
            return
        if self.path.startswith("/api/state"):
            self._send({"status": PLANT.snapshot(),
                        "events": PLANT.recent_events(12),
                        "ai": PLANT.ai_view()})
            return
        self._send({"error": "not found"}, 404)

    def do_POST(self) -> None:
        try:
            length = int(self.headers.get("Content-Length") or 0)
            raw = self.rfile.read(length) if length else b"{}"
            data = json.loads(raw.decode("utf-8") or "{}")
        except Exception as e:                    # noqa: BLE001
            self._send({"ok": False, "text": "请求解析失败：%s" % e}, 400)
            return

        if self.path.startswith("/api/param"):
            changed = PLANT.set_params(data if isinstance(data, dict) else {})
            self._send({"ok": bool(changed), "changed": changed,
                        "params": dict(PLANT.params)})
            return

        if self.path.startswith("/api/cmd"):
            action = str(data.get("action", "")).strip()
            ok, text = PLANT.command(action)
            self._send({"ok": ok, "text": text, "state": PLANT.snapshot()})
            return

        if self.path.startswith("/api/reset"):
            PLANT.reset()
            self._send({"ok": True, "state": PLANT.snapshot()})
            return

        self._send({"error": "not found"}, 404)


def start_hmi(port: int) -> None:
    srv = ThreadingHTTPServer(("127.0.0.1", port), HmiHandler)
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    print("[hmi] 可视化面板 → http://127.0.0.1:%d" % port, flush=True)


def main() -> int:
    ap = argparse.ArgumentParser(description="WVAT 工业仿真器（密闭工艺舱）")
    ap.add_argument("--host", default="0.0.0.0")
    ap.add_argument("--port", type=int, default=8710)
    ap.add_argument("--quiet", action="store_true", help="不打印每秒状态")
    ap.add_argument("--remote", default="", metavar="URL",
                    help="模式 A（手机中继）：反向轮询手机网关，例如 http://192.168.43.1:8711")
    ap.add_argument("--watch", default="", metavar="COMx",
                    help="模式 B（电脑直连）：HC-05 的蓝牙 SPP 串口，例如 COM7")
    ap.add_argument("--baud", type=int, default=9600,
                    help="模式 B 串口波特率（HC-05 出厂 9600）")
    ap.add_argument("--gui", action="store_true",
                    help="打开桌面窗口面板（tkinter，不用浏览器）")
    ap.add_argument("--hmi", type=int, default=8712, help="可视化面板端口（127.0.0.1）")
    ap.add_argument("--no-hmi", action="store_true", help="不开可视化面板")
    args = ap.parse_args()

    if args.remote and args.watch:
        print("[sim] --remote 和 --watch 只能选一个：HC-05 同一时间只能连一台主机")
        return 2

    if not args.no_hmi:
        start_hmi(args.hmi)

    threading.Thread(target=sim_loop, args=(args.quiet,), daemon=True).start()

    gw = None
    if args.watch:
        # 模式 B：仿真器自己当网关，直接连手表的 HC-05 串口
        from watch_gateway import WatchGateway
        gw = WatchGateway(PLANT, args.watch, args.baud, quiet=args.quiet)
        gw.start()
        mode = "电脑直连（模式 B · %s）" % args.watch
        print("[sim] " + mode, flush=True)
    elif args.remote:
        print("[sim] 模式 A（手机中继）→ %s" % args.remote, flush=True)
        print("[sim] 手机端 App 需要打开（它监听 8711）", flush=True)
        threading.Thread(target=remote_loop, args=(args.remote, args.quiet),
                         daemon=True).start()
        mode = "手机中继（模式 A）"
    else:
        mode = "本地"

    if args.gui:
        from hmi_tk import SimGui
        SimGui(PLANT, gateway=gw, mode=mode).run()
        return 0

    # 无 GUI：模式 A/B 就靠后台线程跑，主线程挂住；本地模式还是起 HTTP 服务
    if args.remote or args.watch:
        try:
            while True:
                time.sleep(1.0)
        except KeyboardInterrupt:
            print("\n[sim] 退出")
        return 0

    srv = ThreadingHTTPServer((args.host, args.port), Handler)
    print("[sim] 工业仿真器已启动 → http://%s:%d" % (args.host, args.port), flush=True)
    print("[sim] 例：curl http://127.0.0.1:%d/status" % args.port, flush=True)
    print("[sim] 例：curl -X POST -d '{\"action\":\"heat_on\"}' http://127.0.0.1:%d/cmd" % args.port,
          flush=True)
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        print("\n[sim] 退出")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
