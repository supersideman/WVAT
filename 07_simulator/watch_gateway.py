"""电脑直连网关（模式 B）—— 手表 ↔ 仿真器，**不经过手机**。

为什么有它
==========
设计文档 §3《双链路》里本来就写了两种模式：

    模式 A（主场）：手表 → 蓝牙 → 手机 → WiFi/HTTP → 仿真器   （手机当网关，便携）
    模式 B（兜底）：手表 → 蓝牙 → 电脑 → 仿真器                （少一跳，现场网络异常时切换）

以前只实现了 A。这个模块就是 B：把手机 App 里的 GatewayCore 那套东西
（串口收发 / OV 协议 / 去重 / 回执 / 确认卡 / AI 趋势与风险）在 PC 上实现一份，
仿真器自己当网关。

⚠️ 同一时间只能有一种模式：HC-05 只能连一台主机。
   测模式 B 之前要在手机上断开手表（或者在 Windows 蓝牙里关掉手机的串口连接）。
   手表固件**一行都不用改**：协议还是 OV+AI / OV+AR / OV+EV。
"""
from __future__ import annotations

import os
import sys
import threading
import time
from collections import deque
from datetime import datetime

HERE = os.path.dirname(os.path.abspath(__file__))
VENDOR = os.path.join(HERE, "..", "vendor", "_pylibs")

# pyserial 随仓库带在 vendor/_pylibs（零第三方安装的前提）。
# 必须在这里就挂上 sys.path：_try_auto() 会先占口，之前只在 _ensure_serial()
# 里插路径、auto 分支又排在插路径之前 → auto 模式永远报"pyserial 不可用"。
if VENDOR not in sys.path and os.path.isdir(VENDOR):
    sys.path.insert(0, VENDOR)

# ── 与手机端 GatewayCore 保持同一套数（改一边就要改另一边）──
TEMP_LIMIT = 85.0
GAS_LIMIT = 50.0
PRESS_LIMIT = 3.0
LEVEL_MIN = 8.0          # 干烧保护
LEVEL_ALARM = 20.0       # 低液位报警线
PUMP_FULL_LEVEL = 98.0   # 进料泵防溢流上限

DEDUP_WINDOW = 8
PROPOSAL_TIMEOUT = 20.0  # 确认卡 20 秒没人理就作废（手表端 15 秒先取消）
IO_INTERVAL = 1.0        # 工况帧 1 秒 1 帧（HC-05 在 5 帧/秒下掉过线）
AI_MIN_INTERVAL = 3.0    # AI 预警最小间隔
AI_OFF_NOTIFY = 5.0      # AI 关闭时多久提醒手表一次
TIME_SYNC_INTERVAL = 30.0
PING_INTERVAL = 5.0      # 比手机端 20 秒短：失联判定是 10 秒，得在这之前有应答
SAMPLE_INTERVAL = 1.0

# 采样向量的下标
I_TEMP, I_LEVEL, I_GAS, I_PRESS = 1, 2, 3, 4


class WatchGateway(threading.Thread):
    """串口网关线程：打开 HC-05 的 SPP 口，收发 OV+ 协议。"""

    def __init__(self, plant, port: str, baud: int = 9600, quiet: bool = False):
        super().__init__(daemon=True)
        self.plant = plant
        self.port = port
        self.baud = baud
        self.quiet = quiet
        self.running = True

        self.ai_enabled = True

        self._ser = None
        self._buf = b""
        self._next_open = 0.0

        self.samples: deque = deque(maxlen=40)
        self.seen: deque = deque(maxlen=DEDUP_WINDOW)
        self.proposals: dict = {}          # code -> {req_id, code, at}

        now = time.time()
        self._last_sample = 0.0
        self._last_io = 0.0
        self._last_ai = 0.0
        self._last_ai_sec = -1
        self._last_time = 0.0
        self._last_ping = 0.0
        self._last_print = 0.0
        self._last_err = ""

        # AI 自动恢复（A28）状态
        self._recovering = False
        self._rec_start = 0.0
        self._rec_req = 0
        self._rec_last = 0.0
        self._rec_note = ""

    # ── 日志 ──────────────────────────────────────────────
    def _log(self, msg: str) -> None:
        if not self.quiet:
            print("[gw] " + msg, flush=True)

    # ── 串口 ──────────────────────────────────────────────
    def _ensure_serial(self) -> bool:
        if self._ser is not None:
            return True
        now = time.time()
        if now < self._next_open:
            return False
        if self.port == "auto":
            if self._try_auto():
                return True
            self._open_error("没找到会回 PONG 的手表串口（确认 HC-05 已连到本机，且手机没占着它）")
            return False
        try:
            if VENDOR not in sys.path:
                sys.path.insert(0, VENDOR)
            import serial  # type: ignore
        except ImportError as exc:
            self._open_error("pyserial 不可用：%s" % exc)
            return False
        try:
            self._ser = serial.Serial(self.port, self.baud, timeout=0, write_timeout=1.0)
            self._buf = b""
            self._last_err = ""
            self._log("串口 %s @ %d 已打开" % (self.port, self.baud))
            return True
        except Exception as exc:                    # noqa: BLE001
            self._open_error("打不开 %s：%s" % (self.port, exc))
            return False

    def _try_auto(self) -> bool:
        """自动找串口：电脑上蓝牙 SPP 有好几个口，只有一个连着 HC-05。
        逐个打开 @9600 发一次 PING，谁回 PONG 就是它。"""
        try:
            import serial
            from serial.tools import list_ports
        except ImportError as exc:
            self._open_error("pyserial 不可用：%s" % exc)
            return False
        for p in list_ports.comports():
            desc = (p.description or "")
            # 只试蓝牙 SPP / 串行口，不去碰别的设备
            if not any(k in desc for k in ("蓝牙", "Bluetooth", "串行", "Serial")):
                continue
            try:
                ser = serial.Serial(p.device, self.baud, timeout=0.2, write_timeout=0.5)
            except Exception:                       # noqa: BLE001
                continue
            try:
                ser.reset_input_buffer()
                ser.write(b"OV+PING\r\n")
                buf = b""
                end = time.time() + 1.2
                while time.time() < end:
                    chunk = ser.read(64)
                    if chunk:
                        buf += chunk
                        if b"PONG" in buf:
                            ser.reset_input_buffer()
                            self._ser, self._buf = ser, b""
                            self.port = p.device
                            self._last_err = ""
                            self._log("自动选中串口 %s @ %d" % (p.device, self.baud))
                            return True
            except Exception:                       # noqa: BLE001
                pass
            try:
                ser.close()
            except Exception:                       # noqa: BLE001
                pass
        return False

    def _open_error(self, why: str) -> None:
        self._next_open = time.time() + 2.0
        if why != self._last_err:                   # 同样的错只报一次，免得刷屏
            self._last_err = why
            print("[gw] " + why + "（每 2 秒重试）", flush=True)

    def _drop(self, why: str) -> None:
        if self._ser is not None:
            try:
                self._ser.close()
            except Exception:                       # noqa: BLE001
                pass
        self._ser = None
        self._next_open = time.time() + 2.0
        self._log("串口掉线（%s），每 2 秒重连" % why)

    def _send(self, text: str) -> None:
        if self._ser is None:
            return
        try:
            self._ser.write(text.encode("utf-8"))
        except Exception as exc:                    # noqa: BLE001
            self._drop(str(exc))

    def _poll_serial(self) -> list:
        if not self._ensure_serial():
            return []
        try:
            n = self._ser.in_waiting
            if n:
                self._buf += self._ser.read(n)
        except Exception as exc:                    # noqa: BLE001
            self._drop(str(exc))
            return []
        out = []
        while b"\n" in self._buf:
            raw, self._buf = self._buf.split(b"\n", 1)
            text = raw.decode("utf-8", "replace").strip()
            if text:
                out.append(text)
        # 行缓冲保护：垃圾数据别无限攒
        if len(self._buf) > 4096:
            self._buf = b""
        return out

    # ── 主循环 ────────────────────────────────────────────
    def run(self) -> None:
        while self.running:
            for line in self._poll_serial():
                self._on_line(line)
            self._tick()
            time.sleep(0.05)

    def stop(self) -> None:
        self.running = False
        if self._ser is not None:
            try:
                self._ser.close()
            except Exception:                       # noqa: BLE001
                pass
            self._ser = None

    # ── 收帧 ──────────────────────────────────────────────
    def _on_line(self, line: str) -> None:
        # 收到任何字节都算"终端在"——它给 fail-safe 的 last_beat 续命
        with self.plant.lock:
            was_lost = self.plant.lost
            self.plant.last_beat = time.time()
            if was_lost:
                self.plant.lost = False
                self.plant.log("safety", "终端恢复通信")

        if line.startswith("OV+PING"):
            self._send("OV+PONG\r\n")
            return
        if line.startswith("OV+PONG"):
            return
        if line.startswith("OV+AI="):
            self._on_request(line[6:])
            return

    def _ack(self, req_id: int, ok: bool, text: str) -> None:
        self._send("OV+AR=%d,%s,%s\r\n" % (req_id, "OK" if ok else "ERR", clean_text(text)))

    def _on_request(self, body: str) -> None:
        parts = body.split(",")
        if len(parts) < 2:
            return
        try:
            req_id = int(parts[0])
        except ValueError:
            return
        code = parts[1].strip()
        arg = ",".join(parts[2:]).strip() if len(parts) > 2 else ""

        # ① 确认卡表态：必须绕过去重表（它是一次新意图，不是重传）
        if arg in ("OK", "NO"):
            self._verdict(req_id, code, arg == "OK")
            return

        if req_id in self.seen:
            self._log("↺ 忽略重复请求 #%d" % req_id)
            return
        self.seen.append(req_id)
        self._log("← #%d %s %s" % (req_id, code, arg))

        # ③ AI 自动恢复（A28）：不是一条设备动作，是一段"看工况决定做什么"的流程
        if code == "A28":
            self._start_recovery(req_id)
            return

        action = self._industrial_action(code)
        if action is not None:
            deny = self._pre_check(code)
            if deny is not None:
                self._ack(req_id, False, deny)
                self._log("→ 拒绝 %s：%s" % (code, deny))
                return
            prop = self._build_proposal(code)
            if prop is not None:
                self.proposals[code] = {"req_id": req_id, "code": code, "at": time.time()}
                self._send("OV+AP=%d,%d,%s\r\n" % (req_id, prop[0], clean_text(prop[1])))
                self._log("→ 提案 %s（level %d）：%s" % (code, prop[0], prop[1]))
                return
            ok, text = self.plant.command(action)
            self._ack(req_id, ok, text)
            self._log(("→ OK " if ok else "→ ERR ") + text)
            return

        if code == "A24":
            text = self._status_text()
            self._ack(req_id, True, text)
            self._log("→ OK " + text)
            return

        # 自由文本（语音老通道）已搁置：明确回执，不要装没听见
        if code == "T":
            self._ack(req_id, False, "语音指令暂未启用")
            return

        self._ack(req_id, False, "不支持的动作 %s" % code)

    def _verdict(self, req_id: int, code: str, ok: bool) -> None:
        p = self.proposals.pop(code, None)
        self._log("← #%d %s %s（确认卡）" % (req_id, code, "OK" if ok else "NO"))
        if p is None:
            self._ack(req_id, False, "提案已过期，请重新操作")
            return
        if not ok:
            self._ack(req_id, False, "已取消，未下发")
            return

        deny = self._recheck(code)          # 卡挂着的时候状态可能变了，要复检
        if deny is not None:
            self._ack(req_id, False, deny)
            return
        action = self._industrial_action(code)
        if action is None:
            self._ack(req_id, False, "不支持的动作 %s" % code)
            return
        ok2, text = self.plant.command(action)
        self._ack(req_id, ok2, text)
        self._log(("→ OK " if ok2 else "→ ERR ") + text)

    # ── 与手机端同源的动作映射/联锁/提案 ───────────────────
    def _s(self) -> dict:
        return self.plant.snapshot()

    def _industrial_action(self, code: str) -> str | None:
        s = self._s()
        if code == "A21":
            return "pump_off" if s["pump"] else "pump_on"
        if code == "A22":
            return "heat_off" if s["heat"] else "heat_on"
        if code == "A23":
            return "in_close" if s["in_valve"] else "in_open"
        if code == "A27":
            return "out_close" if s["out_valve"] else "out_open"
        if code == "A25":
            return "ack"
        if code == "A26":
            return "reset"
        if code == "A99":
            return "estop"
        return None

    def _pre_check(self, code: str) -> str | None:
        s = self._s()
        level = s["level"]
        if code == "A22" and not s["heat"] and level < LEVEL_MIN:
            return "液位 %.0f%% 低于 %.0f%% 安全下限，拒绝加热（干烧风险）" % (level, LEVEL_MIN)
        if code == "A21" and not s["pump"] and level >= PUMP_FULL_LEVEL:
            return "液位 %.0f%% 已满，禁止启动进料泵（溢流风险）" % level
        return None

    def _recheck(self, code: str) -> str | None:
        """确认后复检：卡挂着的十几秒里工况可能已经变了。"""
        return self._pre_check(code)

    def _build_proposal(self, code: str):
        if not self.ai_enabled:
            return None
        s = self._s()
        if code == "A22":
            if s["heat"]:
                return None
            return (1, "液位%.0f%% %d℃，可加热；升到 %d℃ 会报超温，建议到点前停"
                    % (s["level"], round(s["temp"]), int(TEMP_LIMIT)))
        if code == "A21":
            if s["pump"]:
                return None
            return (1, "液位%.0f%% 可启动；进料泵会补液并升压，注意 %.0f%% 防溢流"
                    % (s["level"], PUMP_FULL_LEVEL))
        if code == "A26":
            return (0, "将停止全部执行器、清除报警与确认状态")
        return None

    def _status_text(self) -> str:
        s = self._s()
        alarm = s.get("alarm_text") or ""
        return "%.1f℃ %.2fMPa 液位%.0f%% 气体%.0fppm%s" % (
            s["temp"], s["press"], s["level"], s["gas"],
            (" · 报警:" + alarm) if alarm else "")

    # ── 周期发送 ──────────────────────────────────────────
    def _tick(self) -> None:
        now = time.time()
        s = self._s()

        # 采样（AI 用）
        if now - self._last_sample >= SAMPLE_INTERVAL:
            self._last_sample = now
            self.samples.append((now, s["temp"], s["level"], s["gas"], s["press"]))

        # 授时
        if now - self._last_time >= TIME_SYNC_INTERVAL:
            self._last_time = now
            self._send("OV+EV=TIME,%s\r\n" % datetime.now().strftime("%H:%M:%S,%Y-%m-%d"))

        # 心跳（比手机端密：失联判定只有 10 秒）
        if now - self._last_ping >= PING_INTERVAL:
            self._last_ping = now
            self._send("OV+PING\r\n")

        # 工况帧：1 秒 1 帧
        if now - self._last_io >= IO_INTERVAL:
            self._last_io = now
            self._send("OV+EV=IO,%d,%d,%d,%d,%d,%d,%d,%d,%d\r\n" % (
                int(s["pump"]), int(s["heat"]), int(s["in_valve"]), int(s["out_valve"]),
                round(s["temp"]), round(s["press"] * 10), round(s["level"]), round(s["gas"]),
                s["alarm"]))
            self._update_ai(s, now)

        # 提案超时
        for code in list(self.proposals.keys()):
            p = self.proposals[code]
            if now - p["at"] > PROPOSAL_TIMEOUT:
                del self.proposals[code]
                self._ack(p["req_id"], False, "确认超时（20s 未确认）")
                self._log("→ ERR 确认超时（%s）" % code)

        self._recovery_tick(s, now)          # AI 自动恢复（A28）

        if not self.quiet and now - self._last_print >= 1.0:
            self._last_print = now
            print("[sim] %.1f℃ %.2fMPa 液位%.0f%% 气体%.0fppm | 泵%d 加热%d 进气%d 排气%d | %s"
                  % (s["temp"], s["press"], s["level"], s["gas"],
                     s["pump"], s["heat"], s["in_valve"], s["out_valve"],
                     s["alarm_text"] or "正常"), flush=True)

    # ── AI 自动恢复（A28）：与手机端 GatewayCore.recoveryTick 同一套规则 ──
    #
    # 这是"仿真场景"里的恢复，不是把数据改回去：
    #   温度高 → 开制冷机，等它真的降到目标（原来的模型只有加热没有制冷，
    #            只能干等自然散热——那不是恢复，是等）
    #   气体多 → 开排气阀，等浓度真的降下来
    #   压力高 → 开排气阀泄压
    #   溶液多 → 开出料泵排液；溶液少 → 开进料泵补液
    #   另外先把加热/进气关掉、急停先复位
    # 每一步都执行真实设备动作，用时间+物理把工况拉回"正常带"（带滞回）。
    RECOVER_TIMEOUT = 180.0
    RECOVER_STEP = 1.0
    REC_TEMP_HIGH = 70.0     # 高于此：开制冷
    REC_TEMP_OK = 60.0       # 降到这以下：停制冷
    REC_GAS_HIGH = 30.0      # 高于此：开排气
    REC_GAS_OK = 20.0        # 降到这以下：关排气
    REC_PRESS_HIGH = 2.5
    REC_PRESS_OK = 2.0
    REC_LEVEL_LOW = 30.0     # 低于此：进料
    REC_LEVEL_LOW_OK = 35.0
    REC_LEVEL_HIGH = 85.0    # 高于此：出料
    REC_LEVEL_HIGH_OK = 80.0

    def _start_recovery(self, req_id: int) -> None:
        if not self.ai_enabled:
            self._ack(req_id, False, "AI 辅助已关闭，无法自动恢复（请人工复位）")
            self._log("→ ERR AI 辅助关闭，拒绝 A28")
            return
        if self._recovering:
            self._ack(req_id, True, "AI 正在恢复中…")
            return
        self._recovering = True
        self._rec_did = False
        self._rec_start = time.time()
        self._rec_req = req_id
        self._rec_last = 0.0
        self._rec_note = ""
        self._ack(req_id, True, "AI 开始自检恢复…")
        self.plant.log("ai", "AI 自动恢复：开始检查工况")
        self._log("→ AI 自动恢复：开始检查工况")

    def _recovery_tick(self, s: dict, now: float) -> None:
        if not self._recovering:
            return
        if now - self._rec_start > self.RECOVER_TIMEOUT:
            self._recovering = False
            self._ack(self._rec_req, False, "AI 恢复超时，请人工处理")
            self._log("→ ERR AI 恢复超时")
            return

        estop = bool(s["estop"]); heat = bool(s["heat"]); pump = bool(s["pump"])
        inv = bool(s["in_valve"]); outv = bool(s["out_valve"])
        cool = bool(s.get("cool", False)); drain = bool(s.get("drain", False))
        temp, press, level, gas = s["temp"], s["press"], s["level"], s["gas"]

        action = note = ""
        if estop:
            action, note = "reset", "先复位急停"
        elif inv:
            action, note = "in_close", "关闭进气阀"
        elif heat:
            action, note = "heat_off", "停掉加热"
        elif temp >= self.REC_TEMP_HIGH and not cool:
            action, note = "cool_on", "温度偏高（%.0f℃），开制冷" % temp
        elif (gas >= self.REC_GAS_HIGH or press >= self.REC_PRESS_HIGH) and not outv:
            action, note = "out_open", "气体/压力偏高，开排气阀"
        elif level < self.REC_LEVEL_LOW and not pump:
            action, note = "pump_on", "液位偏低，进料泵补液"
        elif level > self.REC_LEVEL_HIGH and not drain:
            action, note = "drain_on", "液位偏高，出料泵排液"
        elif pump and level >= self.REC_LEVEL_LOW_OK:
            action, note = "pump_off", "液位已回升，停进料泵"
        elif cool and temp <= self.REC_TEMP_OK:
            action, note = "cool_off", "温度已降下来，停制冷"
        elif drain and level <= self.REC_LEVEL_HIGH_OK:
            action, note = "drain_off", "液位已回落，停出料泵"
        elif outv and gas < self.REC_GAS_OK and press < self.REC_PRESS_OK:
            action, note = "out_close", "气体/压力已回落，关排气阀"

        if not action:
            # 没有动作可做：要么都回到正常带（收尾），要么在等物理过程（冷却/排气中）
            normal = (not estop and not heat and not pump and not inv and not outv
                      and not cool and not drain
                      and temp < self.REC_TEMP_HIGH and gas < self.REC_GAS_HIGH
                      and press < self.REC_PRESS_HIGH
                      and self.REC_LEVEL_LOW <= level <= self.REC_LEVEL_HIGH)
            if normal:
                self._recovering = False
                if self._rec_did:
                    secs = int(now - self._rec_start)
                    msg = "AI 已恢复正常工况（用时 %d 秒）" % secs
                    self.plant.log("ai", "AI 自动恢复完成，用时 %d 秒" % secs)
                else:
                    msg = "当前工况已正常，无需恢复"
                    self.plant.log("ai", "AI 检查：工况正常，无需恢复")
                self._ack(self._rec_req, True, msg)
                self._log("→ " + msg)
            return

        if note and note != self._rec_note:
            self._rec_note = note
            self._ack(self._rec_req, True, "AI 恢复中：" + note)
        if now - self._rec_last < self.RECOVER_STEP:
            return
        self._rec_last = now
        self._rec_did = True
        ok, text = self.plant.command(action)
        self.plant.log("ai", "AI 恢复：%s → %s" % (note, text))
        self._log("→ AI 恢复：%s（%s）" % (note, text))

    # ── AI 层：趋势 / 风险 / 建议（与手机端同一套算法）───────
    def _slope(self, idx: int) -> float:
        snap = list(self.samples)
        if len(snap) < 10:
            return 0.0
        t0 = snap[0][0]
        n = float(len(snap))
        mx = sum((t[0] - t0) for t in snap) / n
        my = sum(t[idx] for t in snap) / n
        num = den = 0.0
        for t in snap:
            x = t[0] - t0
            num += (x - mx) * (t[idx] - my)
            den += (x - mx) * (x - mx)
        return num / den if den > 1e-6 else 0.0

    def _eta(self, idx: int, limit: float) -> int:
        if len(self.samples) < 10:
            return -1
        slope = self._slope(idx)
        if slope < 0.02:
            return -1
        cur = self.samples[-1][idx]
        if cur >= limit:
            return 0
        eta = int((limit - cur) / slope)
        return eta if 1 <= eta <= 1800 else -1

    def _risk(self, s: dict) -> int:
        def up(v, lim):
            return max(0.0, min(1.0, (v / lim - 0.7) / 0.3))
        def low(v, lim):
            return max(0.0, min(1.0, (lim - v) / lim))
        r = max(up(s["temp"], TEMP_LIMIT), up(s["gas"], GAS_LIMIT),
                up(s["press"], PRESS_LIMIT), low(s["level"], LEVEL_ALARM))
        if 1 <= self._eta(I_TEMP, TEMP_LIMIT) <= 60:
            r = max(r, 0.7)
        if 1 <= self._eta(I_GAS, GAS_LIMIT) <= 60:
            r = max(r, 0.7)
        return int(round(r * 100))

    def _advice(self, s: dict, risk: int) -> str:
        et = self._eta(I_TEMP, TEMP_LIMIT)
        if 1 <= et <= 600:
            return "温度预计 %d 秒后超 %d℃，建议提前停加热" % (et, int(TEMP_LIMIT))
        eg = self._eta(I_GAS, GAS_LIMIT)
        if 1 <= eg <= 600:
            return "气体预计 %d 秒后超标，建议先开排气阀" % eg
        ep = self._eta(I_PRESS, PRESS_LIMIT)
        if 1 <= ep <= 600:
            return "压力预计 %d 秒后超 %.1fMPa，建议开排气阀泄压" % (ep, PRESS_LIMIT)
        if s["level"] < LEVEL_ALARM:
            return "液位低于 %d%% 下限，避免加热（干烧风险）" % int(LEVEL_ALARM)
        return "工况接近报警线，建议核对参数" if risk >= 70 else "工况平稳，无预警"

    def _update_ai(self, s: dict, now: float) -> None:
        # 给 HMI 大屏（桌面/网页都用这份）
        risk = self._risk(s)
        self.plant.set_ai({
            "enabled": self.ai_enabled,
            "temp": s["temp"], "gas": s["gas"], "press": s["press"], "level": s["level"],
            "temp_slope": round(self._slope(I_TEMP), 2),
            "gas_slope": round(self._slope(I_GAS), 2),
            "temp_eta": self._eta(I_TEMP, TEMP_LIMIT),
            "gas_eta": self._eta(I_GAS, GAS_LIMIT),
            "press_eta": self._eta(I_PRESS, PRESS_LIMIT),
            "risk": risk,
            "advice": self._advice(s, risk),
        })

        if not self.ai_enabled:
            if now - self._last_ai >= AI_OFF_NOTIFY:
                self._last_ai = now
                self._last_ai_sec = -1
                self._send("OV+EV=AI,3,0\r\n")
            return

        sec = self._eta(I_TEMP, TEMP_LIMIT)
        if sec != self._last_ai_sec and now - self._last_ai >= AI_MIN_INTERVAL:
            self._last_ai_sec = sec
            self._last_ai = now
            if sec > 0:
                self._send("OV+EV=AI,1,%d\r\n" % sec)
                self._log("→ AI 预警：预计 %d 秒后超温" % sec)

    # ── 供界面调用 ────────────────────────────────────────
    @property
    def connected(self) -> bool:
        """SPP 串口是否打开（桌面面板标题栏要看这个）"""
        return self._ser is not None

    def set_ai_enabled(self, on: bool) -> None:
        self.ai_enabled = on
        self._last_ai_sec = -1
        self._last_ai = 0.0
        self._log("AI 辅助：%s" % ("开" if on else "关"))


def clean_text(text: str, max_bytes: int = 90) -> str:
    """按 UTF-8 字节截断（一个汉字 3 字节），别让一帧顶爆手表的行缓冲。"""
    text = text.replace("\r", " ").replace("\n", " ")
    out = ""
    n = 0
    for ch in text:
        b = len(ch.encode("utf-8"))
        if n + b > max_bytes:
            break
        out += ch
        n += b
    return out
