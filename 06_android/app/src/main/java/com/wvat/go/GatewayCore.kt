package com.wvat.go

import android.os.Handler
import android.os.Looper
import org.json.JSONObject
import java.util.Calendar

/**
 * 网关核心：手机侧的全部周期任务与指令分发。
 *
 * 与 PC 端 02_gateway/gateway.py 的职责对应，但方向转了工业（阶段 2）：
 *
 *   ① 授时   连上手表就发 OV+EV=TIME，之后每 30 秒
 *   ② 心跳   对**手表**每 20 秒 PING（判链路）；对**仿真器**每 3 秒 heartbeat（防 fail-safe）
 *   ③ 状态   每 1 秒拉一次仿真器 /status → 转成 OV+EV=IO 帧推给手表
 *   ④ 指令   手表 OV+AI=<id>,<code> → 映射成仿真器动作 → 回 OV+AR
 *   ⑤ 天气   每 5 分钟（保留，日期页用）
 *
 * 动作映射（工业语义，2026-11-22 定）
 *   A21 循环泵 启/停（按当前状态取反）
 *   A22 加热器 启/停
 *   A23 进气阀 开/关
 *   A24 查询状态（回执现场数据）
 *   A25 报警确认
 *   A26 复位
 *   A99 急停
 */
class GatewayCore(
    private val send: (String) -> Boolean,
    private val actions: Actions,
    private val sim: SimClient?,
    private val log: (String) -> Unit,
) {
    companion object {
        private const val TICK_MS = 500L
        private const val TIME_SYNC_MS = 30_000L
        private const val PING_MS = 20_000L
        private const val SIM_BEAT_MS = 3_000L
        private const val SIM_POLL_MS = 1_000L
        private const val WX_MS = 300_000L
        private const val MAX_MISSED_PONG = 3
        private const val DEDUP_WINDOW = 8
    }

    private val handler = Handler(Looper.getMainLooper())
    private var running = false

    private var lastTimeSync = 0L
    private var lastPing = 0L
    private var lastBeat = 0L
    private var lastPoll = 0L
    private var lastWx = 0L
    private var missedPong = 0
    private var sawDevice = false

    private var lastReqId = 0
    private val seenReqIds = ArrayDeque<Int>()

    /** 最近一次从仿真器拿到的工况；用于"启/停"取反与状态回执 */
    @Volatile private var lastStatus: JSONObject? = null

    val isRunning: Boolean get() = running

    fun start() {
        if (running) return
        running = true
        lastTimeSync = 0L
        lastPing = 0L
        lastBeat = 0L
        lastPoll = 0L
        lastWx = 0L
        missedPong = 0
        sawDevice = false
        lastReqId = 0
        seenReqIds.clear()
        handler.post(tick)
        log("网关已启动：授时 30s · 手表心跳 20s · 仿真器心跳 3s · 工况 1s")
    }

    fun stop() {
        running = false
        handler.removeCallbacks(tick)
        log("网关已停止")
    }

    // ── 周期任务 ──────────────────────────────────────────
    private val tick = object : Runnable {
        override fun run() {
            if (!running) return
            val now = System.currentTimeMillis()

            if (now - lastTimeSync >= TIME_SYNC_MS) {
                lastTimeSync = now
                sendTime()
            }

            if (now - lastPing >= PING_MS) {
                lastPing = now
                send(OvProtocol.ping())
                missedPong++
                if (missedPong > MAX_MISSED_PONG) {
                    log("[!] 手表心跳超时（可能断电/复位）")
                    missedPong = 0
                    lastReqId = 0
                    seenReqIds.clear()
                }
            }

            // 仿真器心跳：不发它就会判"终端失联"并进 fail-safe
            if (sim != null && now - lastBeat >= SIM_BEAT_MS) {
                lastBeat = now
                sim.heartbeat()
            }

            // 工况轮询 → 推给手表
            if (sim != null && now - lastPoll >= SIM_POLL_MS) {
                lastPoll = now
                pollStatus()
            }

            if (sawDevice && now - lastWx >= WX_MS) {
                lastWx = now
                pushWeather()
            }

            handler.postDelayed(this, TICK_MS)
        }
    }

    private fun sendTime() {
        val c = Calendar.getInstance()
        send(
            OvProtocol.timeEvent(
                c.get(Calendar.HOUR_OF_DAY), c.get(Calendar.MINUTE), c.get(Calendar.SECOND),
                c.get(Calendar.YEAR), c.get(Calendar.MONTH) + 1, c.get(Calendar.DAY_OF_MONTH),
            )
        )
    }

    private fun pollStatus() {
        sim ?: return
        sim.status { o ->
            if (o == null) return@status
            lastStatus = o
            val frame = ioFrame(o)
            handler.post { send(frame) }
        }
    }

    /**
     * 工况帧：OV+EV=IO,<泵>,<加热>,<进气>,<排气>,<温度>,<压力×10>,<液位>,<气体>,<报警>
     * 例：OV+EV=IO,1,0,1,0,68,24,55,12,0
     *     泵运行/加热停/进气开/排汽关/68℃/2.4MPa/液位55%/气体12ppm/无报警
     */
    private fun ioFrame(o: JSONObject): String {
        fun b(k: String) = if (o.optBoolean(k, false)) 1 else 0
        val press10 = Math.round(o.optDouble("press", 0.0) * 10).toInt()
        return "OV+EV=IO,%d,%d,%d,%d,%d,%d,%d,%d,%d\r\n".format(
            b("pump"), b("heat"), b("in_valve"), b("out_valve"),
            Math.round(o.optDouble("temp", 0.0)).toInt(),
            press10,
            Math.round(o.optDouble("level", 0.0)).toInt(),
            Math.round(o.optDouble("gas", 0.0)).toInt(),
            o.optInt("alarm", 0),
        )
    }

    private fun pushWeather() {
        Weather.update(WX_MS) {
            if (!Weather.hasData()) return@update
            handler.post {
                send(OvProtocol.wxEvent(Weather.kind, Weather.temp))
                log("→ 天气 类别${Weather.kind} ${Weather.temp}℃")
            }
        }
    }

    fun forceWeather() {
        lastWx = System.currentTimeMillis()
        Weather.update(WX_MS, force = true) {
            handler.post {
                if (Weather.hasData()) {
                    send(OvProtocol.wxEvent(Weather.kind, Weather.temp))
                    log("→ 天气（手动）类别${Weather.kind} ${Weather.temp}℃")
                } else {
                    log("天气取失败：${Weather.lastError}")
                }
            }
        }
    }

    // ── 收到手表一行 ──────────────────────────────────────
    fun onLine(line: String) {
        val frame = OvProtocol.parse(line)
        if (frame == null) {
            log("设备: $line")
            return
        }
        when (frame.kind) {
            OvProtocol.KIND_PONG -> {
                missedPong = 0
                sawDevice = true
            }
            OvProtocol.KIND_PING -> send(OvProtocol.pong())
            OvProtocol.KIND_REQ -> {
                sawDevice = true
                onRequest(frame)
            }
            else -> Unit
        }
    }

    private fun onRequest(frame: OvProtocol.Frame) {
        val id = frame.reqId
        val code = frame.code

        if (id in seenReqIds) {
            log("↺ 忽略重复请求 #$id")
            return
        }
        seenReqIds.addLast(id)
        while (seenReqIds.size > DEDUP_WINDOW) seenReqIds.removeFirst()
        lastReqId = id

        log("← #$id $code${if (frame.arg.isNotEmpty()) " ${frame.arg}" else ""}")

        // 工业动作 → 仿真器
        val action = industrialAction(code)
        if (action != null) {
            if (sim == null) {
                send(OvProtocol.ack(id, false, "未配置仿真器地址"))
                log("→ ERR 未配置仿真器地址")
                return
            }
            sim.cmd(action) { ok, text ->
                handler.post {
                    if (ok) pollStatus()          // 立刻刷新一次工况
                    send(OvProtocol.ack(id, ok, text))
                    log((if (ok) "→ OK " else "→ ERR ") + text)
                }
            }
            return
        }

        // 本地动作（状态查询、AI 兜底占位）
        val local = actions.run(code)
        if (local == null) {
            send(OvProtocol.ack(id, false, "不支持的动作 $code"))
            log("→ ERR 不支持的动作 $code")
            return
        }
        send(OvProtocol.ack(id, true, local))
        log("→ OK $local")
    }

    /** 手表动作码 → 仿真器动作名；不认识的返回 null */
    private fun industrialAction(code: String): String? {
        val s = lastStatus
        return when (code) {
            "A21" -> if (s?.optBoolean("pump", false) == true) "pump_off" else "pump_on"
            "A22" -> if (s?.optBoolean("heat", false) == true) "heat_off" else "heat_on"
            "A23" -> if (s?.optBoolean("in_valve", false) == true) "in_close" else "in_open"
            "A25" -> "ack"
            "A26" -> "reset"
            "A99" -> "estop"
            else -> null
        }
    }

    /** 给界面用的工况摘要 */
    fun statusText(): String {
        val s = lastStatus ?: return "仿真器未连接"
        return "%.1f℃ %.2fMPa 液位%.0f%% 气体%.0fppm%s".format(
            s.optDouble("temp"), s.optDouble("press"),
            s.optDouble("level"), s.optDouble("gas"),
            s.optString("alarm_text").let { if (it.isEmpty()) "" else " · 报警:$it" },
        )
    }
}
