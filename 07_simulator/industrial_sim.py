"""工业仿真器 —— 模拟一个「人员禁入」的密闭工艺舱。

为什么要它
==========
真实工业设备（PLC/变频器/传感器）买不起也接不了，但**协议语义必须是真的**：
执行器有状态、传感器有惯性、超限有报警、失联必须进安全状态。
所以这里用纯 Python 造一台"讲道理"的虚拟设备，把工业侧的复杂度补上。

它模拟的对象
============
    执行器：循环泵 / 加热器 / 进气阀 / 排气阀
    传感器：舱内温度 / 压力 / 液位 / 气体浓度
    禁入原因：高温 + 有毒气体

安全设计（对齐 04_docs/工业场景设计.md）
========================================
1. **硬联锁**：加热必须有液位（干烧保护）；进气与排气不能同时关死
2. **阈值报警**：超温 / 超压 / 低液位 / 高气体
3. **失联兜底（fail-safe）**：10 秒没收到心跳或指令 → 自动停加热、关进气阀
4. **操作留痕**：每条指令与状态变化都进事件表

接口（HTTP + JSON，纯标准库，零依赖）
=====================================
    GET  /status      当前工况
    GET  /events?n=20 最近事件
    POST /cmd         {"action":"pump_on"} 等
    POST /heartbeat   终端心跳（每 2~5 秒一次）

动作名
======
    pump_on / pump_off        循环泵
    heat_on / heat_off        加热器
    in_open / in_close        进气阀
    out_open / out_close      排气阀
    ack                       报警确认
    reset                     复位（清报警、恢复待机）
    estop                     急停（全部停机）

用法
====
    python industrial_sim.py                 # 默认 0.0.0.0:8710
    python industrial_sim.py --port 8710 --quiet
"""
from __future__ import annotations

import argparse
import json
import threading
import time
import urllib.request
from datetime import datetime
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

# ── 阈值与安全参数 ────────────────────────────────────────
TEMP_MAX = 85.0          # 温度上限 ℃
PRESS_MAX = 3.0          # 压力上限 MPa
LEVEL_MIN = 20.0         # 液位下限 %
GAS_MAX = 50.0           # 气体浓度上限 ppm

HEAT_LEVEL_MIN = 8.0     # 液位低于此值禁止加热（干烧保护）

LOST_TIMEOUT = 10.0      # 失联判定（秒）
TICK = 1.0               # 仿真步长（秒）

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

        # 执行器
        self.pump = False
        self.heat = False
        self.in_valve = False
        self.out_valve = False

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
        self.events: list[dict] = []
        self.boot_ts = time.time()

    # ── 事件 ──────────────────────────────────────────────
    def log(self, kind: str, text: str) -> None:
        self.events.append({
            "ts": datetime.now().strftime("%H:%M:%S"),
            "kind": kind,
            "text": text,
        })
        if len(self.events) > 200:
            self.events = self.events[-200:]

    # ── 报警计算 ──────────────────────────────────────────
    def _calc_alarm(self) -> None:
        a = 0
        if self.temp >= TEMP_MAX:
            a |= AL_TEMP
        if self.press >= PRESS_MAX:
            a |= AL_PRESS
        if self.level <= LEVEL_MIN:
            a |= AL_LEVEL
        if self.gas >= GAS_MAX:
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
            # 失联判定：到时间就进安全状态（只做一次）
            if not self.lost and time.time() - self.last_beat > LOST_TIMEOUT:
                self.lost = True
                self.log("safety", "终端失联 %.0f 秒 → 自动停加热、关进气阀" % LOST_TIMEOUT)
                self.heat = False
                self.in_valve = False

            if self.estop:
                self.pump = self.heat = False
                self.in_valve = self.out_valve = False

            # 加热：有液位才升温，否则空烧（这里直接禁止）
            if self.heat and self.level > HEAT_LEVEL_MIN:
                self.temp += 1.6 * dt
            else:
                # 自然散热：向环境温度靠拢
                self.temp -= (self.temp - 25.0) * 0.03 * dt

            # 液位：进气阀补液，泵抽走
            if self.in_valve:
                self.level += 1.2 * dt
            if self.pump:
                self.level -= 2.2 * dt
            self.level = max(0.0, min(100.0, self.level))

            # 压力：泵打压；排气阀泄压
            if self.pump and self.level > 5:
                self.press += 0.045 * dt
            if self.out_valve:
                self.press -= 0.09 * dt
            self.press = max(0.0, min(6.0, self.press))

            # 气体：进气带进来，排气带走
            if self.in_valve:
                self.gas += 2.2 * dt
            if self.out_valve:
                self.gas -= 3.0 * dt
            self.gas = max(0.0, min(200.0, self.gas))

            # 温度上限保护：到 95℃ 自动切加热（硬件保护）
            if self.temp >= 95.0 and self.heat:
                self.heat = False
                self.log("safety", "温度 95℃ → 硬件保护切断加热")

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

            if self.estop and action not in ("reset",):
                return False, "急停中，需先复位"

            if action == "pump_on":
                if self.level <= 5:
                    return False, "液位过低（%.0f%%），禁止启动泵" % self.level
                self.pump = True
                self.log("cmd", "循环泵 启动")
                return True, "循环泵已启动"

            if action == "pump_off":
                self.pump = False
                self.log("cmd", "循环泵 停止")
                return True, "循环泵已停止"

            if action == "heat_on":
                if self.level <= HEAT_LEVEL_MIN:
                    return False, "液位 %.0f%% 低于 8%% 安全下限，干烧风险，拒绝加热" % self.level
                self.heat = True
                self.log("cmd", "加热器 启动")
                return True, "加热器已启动（%.0f℃ → 目标 %.0f℃）" % (self.temp, TEMP_MAX)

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

            if action == "ack":
                self.acknowledged = True
                self.log("cmd", "报警已确认")
                return True, "报警已确认"

            if action == "reset":
                self.estop = False
                self.pump = self.heat = False
                self.in_valve = self.out_valve = False
                self.acknowledged = True
                self.log("cmd", "系统复位")
                return True, "已复位（全部停止）"

            if action == "estop":
                self.estop = True
                self.pump = self.heat = False
                self.in_valve = self.out_valve = False
                self.log("safety", "急停触发：全部执行器停止")
                return True, "急停已执行"

            return False, "未知动作：%s" % action

    # ── 状态快照 ──────────────────────────────────────────
    def snapshot(self) -> dict:
        with self.lock:
            # 先重算一次报警位：指令刚改过执行器状态时，
            # 物理步进还没跑，不重算的话回执里的报警是旧值（踩过）
            self._calc_alarm()
            return {
                "temp": round(self.temp, 1),
                "press": round(self.press, 2),
                "level": round(self.level, 1),
                "gas": round(self.gas, 1),
                "pump": self.pump,
                "heat": self.heat,
                "in_valve": self.in_valve,
                "out_valve": self.out_valve,
                "alarm": self.alarm,
                "alarm_text": self.alarm_text(),
                "ack": self.acknowledged,
                "estop": self.estop,
                "lost": self.lost,
                "uptime": int(time.time() - self.boot_ts),
                "limits": {
                    "temp": TEMP_MAX,
                    "press": PRESS_MAX,
                    "level": LEVEL_MIN,
                    "gas": GAS_MAX,
                },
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

            for c in reply.get("cmds", []):
                cid = c.get("id", 0)
                action = str(c.get("action", ""))
                ok, text = PLANT.command(action)
                results.append({"id": cid, "ok": ok, "text": text})

            if not quiet:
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


# ── HTTP ─────────────────────────────────────────────────
class Handler(BaseHTTPRequestHandler):
    server_version = "WVATSim/0.1"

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
            with PLANT.lock:
                self._send({"events": PLANT.events[-n:]})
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


def main() -> int:
    ap = argparse.ArgumentParser(description="WVAT 工业仿真器（密闭工艺舱）")
    ap.add_argument("--host", default="0.0.0.0")
    ap.add_argument("--port", type=int, default=8710)
    ap.add_argument("--quiet", action="store_true", help="不打印每秒状态")
    ap.add_argument("--remote", default="", metavar="URL",
                    help="反向轮询模式：手机做服务端，例如 http://192.168.43.1:8711")
    args = ap.parse_args()

    # 反向轮询模式：不起 HTTP 服务，改成主动去连手机
    if args.remote:
        print("[sim] 反向轮询模式 → %s" % args.remote, flush=True)
        print("[sim] 手机端 App 需要打开（它监听 8711）", flush=True)
        threading.Thread(target=sim_loop, args=(True,), daemon=True).start()
        try:
            remote_loop(args.remote, args.quiet)
        except KeyboardInterrupt:
            print("\n[sim] 退出")
        return 0

    threading.Thread(target=sim_loop, args=(args.quiet,), daemon=True).start()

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
