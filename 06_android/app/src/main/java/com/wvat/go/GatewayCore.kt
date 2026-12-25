package com.wvat.go

import android.os.Handler
import android.os.Looper
import org.json.JSONArray
import org.json.JSONObject
import java.util.Calendar

/**
 * 网关核心：手机侧的周期任务与指令分发。
 *
 * 链路方向（2026-11-30 定）：**反向轮询**
 *   电脑（仿真器/设备网关）每 200ms 主动 POST 到手机的 /sync，
 *   一次往返完成"上报工况 + 回填结果 + 领取新指令"。
 *   好处：Android 不拦入站，完全不需要在 Windows 上配防火墙。
 *
 * 手机这边要做的事
 * ----------------
 *   ① 授时   连上手表就发 OV+EV=TIME，之后每 30 秒
 *   ② 心跳   对**手表**每 20 秒 PING（判蓝牙链路）
 *   ③ 指令   手表 OV+AI=<id>,<code> → 排队 → 等设备来领
 *   ④ 工况   /sync 里带来的 status → 转 OV+EV=IO 推给手表
 *   ⑤ 回执   /sync 里带来的 results → 转 OV+AR 回手表
 *   ⑥ 天气   每 5 分钟（日期页用，保留）
 *   ⑦ 参谋   高风险启动类动作 → 先回 OV+AP 提案，人点了确认（,OK）才下发
 *
 * 动作码映射：A21 进料泵 / A22 加热 / A23 进气阀 / A24 查询 / A25 报警确认 /
 *             A26 复位 / A27 排气阀 / A99 急停
 */
class GatewayCore(
    private val send: (String) -> Boolean,
    private val actions: Actions,
    private val log: (String) -> Unit,
) {
    companion object {
        private const val TICK_MS = 500L
        private const val TIME_SYNC_MS = 30_000L
        private const val PING_MS = 20_000L
        private const val WX_MS = 300_000L
        private const val MAX_MISSED_PONG = 3
        private const val DEDUP_WINDOW = 8
        private const val CMD_TIMEOUT_MS = 10_000L   // 设备 10 秒不领指令就作废
        private const val PROPOSAL_TIMEOUT_MS = 20_000L // 确认卡 20 秒没人理就作废
        private const val SYNC_ALIVE_MS = 5_000L     // 设备多久没同步算失联
        private const val TEMP_LIMIT = 85.0          // 与仿真器阈值一致（趋势预测用）
        private const val LEVEL_MIN = 8.0            // 干烧保护下限（与仿真器一致）
        private const val PUMP_FULL_LEVEL = 98.0     // 进料泵防溢流上限（与仿真器一致）
        private const val GAS_LIMIT = 50.0           // 气体报警阈值（与仿真器一致）
        private const val PRESS_LIMIT = 3.0          // 压力报警阈值（与仿真器一致）
        private const val LEVEL_ALARM = 20.0         // 低液位报警线（与仿真器一致）
        private const val AI_MIN_INTERVAL_MS = 3_000L
        private const val AI_OFF_NOTIFY_MS = 5_000L  // AI 关闭时多久提醒一次手表
        private const val IO_INTERVAL_MS = 1_000L    // 工况帧限速：1 秒一帧
        private const val RECOVER_TIMEOUT_MS = 180_000L  // AI 自动恢复最长多久
        private const val RECOVER_STEP_MS = 1_000L       // 恢复动作最小间隔
        // 恢复的目标带（带滞回：越过 HIGH 才动，回到 OK 才停）
        private const val REC_TEMP_HIGH = 70.0
        private const val REC_TEMP_OK = 60.0
        private const val REC_GAS_HIGH = 30.0
        private const val REC_GAS_OK = 20.0
        private const val REC_PRESS_HIGH = 2.5
        private const val REC_PRESS_OK = 2.0
        private const val REC_LEVEL_LOW = 30.0
        private const val REC_LEVEL_LOW_OK = 35.0
        private const val REC_LEVEL_HIGH = 85.0
        private const val REC_LEVEL_HIGH_OK = 80.0
    }

    private val handler = Handler(Looper.getMainLooper())
    private var running = false

    private var lastTimeSync = 0L
    private var lastPing = 0L
    private var lastWx = 0L
    private var missedPong = 0
    private var sawDevice = false

    private var lastReqId = 0
    private val seenReqIds = ArrayDeque<Int>()

    /** 最近一次同步时间：判断电脑侧是否还活着 */
    @Volatile private var lastSyncAt = 0L

    /** 最近一次工况（界面显示 + "启/停"取反用） */
    @Volatile private var lastStatus: JSONObject? = null

    /** 待设备领取的指令 */
    private class Pending(val cmdId: Int, val watchReqId: Int, val action: String, val at: Long)

    /**
     * 已下发但**等人拍板**的提案（人在回路）。
     * 按动作码归档：同一动作同时只可能有一张卡在手表上，
     * 用 code 当 key 比用 id 稳（手表的确认帧用的是新 id）。
     */
    private class Proposal(val watchReqId: Int, val code: String, val at: Long)

    private val lock = Any()
    private val pending = mutableListOf<Pending>()
    private val proposals = HashMap<String, Proposal>()
    private var nextCmdId = 1

    // ── AI 辅助层（哨兵）：工况采样，用于趋势预测 ──────────────
    private class Sample(val t: Long, val temp: Double, val level: Double,
                         val gas: Double, val press: Double)
    private val samples = ArrayDeque<Sample>()
    private var lastIoSent = 0L
    private var lastAiSent = 0L
    private var lastAiSec = -1

    /** AI 辅助总开关（演示降级用）。关掉后预警/提案停发，硬联锁照旧。 */
    @Volatile var aiEnabled: Boolean = Settings.aiEnabled()

    fun applyAiEnabled(on: Boolean) {     // 不能叫 setAiEnabled：会和属性 setter 撞 JVM 签名
        aiEnabled = on
        lastAiSec = -1      // 重新开启时让第一帧预警立刻出去
        lastAiSent = 0L
        log(if (on) "AI 辅助已开启" else "AI 辅助已关闭（预测与提案停发）")
    }

    // ── AI 自动恢复（A28）──────────────────────────────────
    // 急停/异常之后按手表上的【AI恢复】：读当前工况，**真的去操作设备**，直到
    // 工况回到"正常带"：
    //   温度高 → 开制冷机，等它真的降到目标（不是干等自然散热）
    //   气体多 → 开排气阀，等浓度真的降下来
    //   压力高 → 开排气阀泄压
    //   溶液多 → 开出料泵排液；溶液少 → 开进料泵补液
    //   另外先停加热、关进气阀、复位急停
    // 每一步仍受设备硬联锁约束；恢复不了就超时报错，交回给人。
    @Volatile private var recovering = false
    private var recoverStart = 0L
    private var recoverReqId = 0
    private var recoverLast = 0L
    private var recoverNote = ""
    private var recoverDid = false

    private fun startRecovery(reqId: Int) {
        if (!aiEnabled) {
            send(OvProtocol.ack(reqId, false, "AI 辅助已关闭，无法自动恢复（请人工复位）"))
            log("→ ERR AI 辅助关闭，拒绝 A28")
            return
        }
        if (recovering) {
            send(OvProtocol.ack(reqId, true, "AI 正在恢复中…"))
            return
        }
        recovering = true
        recoverDid = false
        recoverStart = System.currentTimeMillis()
        recoverReqId = reqId
        recoverLast = 0L
        recoverNote = ""
        send(OvProtocol.ack(reqId, true, "AI 开始自检恢复…"))
        log("→ AI 自动恢复：开始检查工况")
    }

    private fun recoveryTick() {
        if (!recovering) return
        val s = lastStatus ?: return
        val now = System.currentTimeMillis()

        if (now - recoverStart > RECOVER_TIMEOUT_MS) {
            recovering = false
            send(OvProtocol.ack(recoverReqId, false, "AI 恢复超时，请人工处理"))
            log("→ ERR AI 恢复超时（%d 秒）".format(RECOVER_TIMEOUT_MS / 1000))
            return
        }

        val estop = s.optBoolean("estop")
        val heat = s.optBoolean("heat")
        val pump = s.optBoolean("pump")
        val inv = s.optBoolean("in_valve")
        val outv = s.optBoolean("out_valve")
        val cool = s.optBoolean("cool", false)
        val drain = s.optBoolean("drain", false)
        val temp = s.optDouble("temp", 0.0)
        val press = s.optDouble("press", 0.0)
        val level = s.optDouble("level", 0.0)
        val gas = s.optDouble("gas", 0.0)

        var action = ""
        var note = ""
        when {
            estop -> { action = "reset"; note = "先复位急停" }
            inv -> { action = "in_close"; note = "关闭进气阀" }
            heat -> { action = "heat_off"; note = "停掉加热" }
            temp >= REC_TEMP_HIGH && !cool ->
                { action = "cool_on"; note = "温度偏高（%.0f℃），开制冷".format(temp) }
            (gas >= REC_GAS_HIGH || press >= REC_PRESS_HIGH) && !outv ->
                { action = "out_open"; note = "气体/压力偏高，开排气阀" }
            level < REC_LEVEL_LOW && !pump ->
                { action = "pump_on"; note = "液位偏低，进料泵补液" }
            level > REC_LEVEL_HIGH && !drain ->
                { action = "drain_on"; note = "液位偏高，出料泵排液" }
            pump && level >= REC_LEVEL_LOW_OK ->
                { action = "pump_off"; note = "液位已回升，停进料泵" }
            cool && temp <= REC_TEMP_OK ->
                { action = "cool_off"; note = "温度已降下来，停制冷" }
            drain && level <= REC_LEVEL_HIGH_OK ->
                { action = "drain_off"; note = "液位已回落，停出料泵" }
            outv && gas < REC_GAS_OK && press < REC_PRESS_OK ->
                { action = "out_close"; note = "气体/压力已回落，关排气阀" }
        }

        if (action.isEmpty()) {
            // 没有动作可做：要么都回到正常带（收尾），要么在等物理过程（冷却/排气中）
            val normal = !estop && !heat && !pump && !inv && !outv && !cool && !drain &&
                temp < REC_TEMP_HIGH && gas < REC_GAS_HIGH && press < REC_PRESS_HIGH &&
                level in REC_LEVEL_LOW..REC_LEVEL_HIGH
            if (normal) {
                recovering = false
                val secs = (now - recoverStart) / 1000
                if (recoverDid) {
                    send(OvProtocol.ack(recoverReqId, true, "AI 已恢复正常工况（用时 %d 秒）".format(secs)))
                    log("→ AI 自动恢复完成，用时 %d 秒".format(secs))
                } else {
                    send(OvProtocol.ack(recoverReqId, true, "当前工况已正常，无需恢复"))
                    log("→ AI 检查：工况正常，无需恢复")
                }
            }
            return
        }

        if (note.isNotEmpty() && note != recoverNote) {
            recoverNote = note
            send(OvProtocol.ack(recoverReqId, true, "AI 恢复中：$note"))
        }
        if (now - recoverLast < RECOVER_STEP_MS) return
        recoverLast = now
        recoverDid = true
        enqueue(recoverReqId, "A28", action)
        log("→ AI 恢复：$note（$action）")
    }

    val isRunning: Boolean get() = running

    fun start() {
        if (running) return
        running = true
        lastTimeSync = 0L
        lastPing = 0L
        lastWx = 0L
        lastIoSent = 0L
        missedPong = 0
        sawDevice = false
        lastReqId = 0
        seenReqIds.clear()
        synchronized(lock) { pending.clear(); proposals.clear(); nextCmdId = 1 }
        recovering = false
        handler.post(tick)
        log("网关已启动：授时 30s · 手表心跳 20s · 等设备同步")
    }

    fun stop() {
        running = false
        handler.removeCallbacks(tick)
        synchronized(lock) { pending.clear(); proposals.clear() }
        recovering = false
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

            if (sawDevice && now - lastWx >= WX_MS) {
                lastWx = now
                pushWeather()
            }

            // 设备超过 10 秒不来领指令 → 作废并回执超时
            val expired: List<Pending>
            synchronized(lock) {
                expired = pending.filter { now - it.at > CMD_TIMEOUT_MS }
                pending.removeAll(expired)
            }
            for (p in expired) {
                send(OvProtocol.ack(p.watchReqId, false, "设备未响应（10s 超时）"))
                log("→ ERR #${p.watchReqId} 指令超时（${p.action}）")
            }

            // 提案超时：20 秒没人拍板就作废。
            // 手表端自己 15 秒会自动收起并发 NO，所以正常情况下走不到这里；
            // 这条是兜底（手表断链/复位时提案不能一直挂着占位）。
            val staleProposals: List<Proposal>
            synchronized(lock) {
                staleProposals = proposals.values.filter { now - it.at > PROPOSAL_TIMEOUT_MS }
                for (p in staleProposals) proposals.remove(p.code)
            }
            for (p in staleProposals) {
                send(OvProtocol.ack(p.watchReqId, false, "确认超时（20s 未确认）"))
                log("→ ERR #${p.watchReqId} 确认超时（${p.code}）")
            }

            recoveryTick()          // AI 自动恢复（A28）：一步步把工况拉回正常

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

    // ────────────────── /sync 处理（LinkServer 线程）──────────────────
    /**
     * 电脑来同步一次：上报工况 + 回填结果 + 领取指令。
     * 返回要下发的指令 JSON 数组字符串。
     *
     * ⚠️ 这个方法在 LinkServer 的连接线程里执行，不能碰 UI；
     *    发给手表的帧是串口写操作，跨线程安全。
     */
    fun onSync(status: JSONObject, results: JSONArray): String {
        val wasAlive = lastSyncAt > 0 && System.currentTimeMillis() - lastSyncAt < SYNC_ALIVE_MS
        lastSyncAt = System.currentTimeMillis()

        // ① 工况 → 手表（**限速 1 秒一帧**）
        //    曾经每收到一次 /sync（200ms）就发一帧，等于 5 帧/秒。
        //    9600 波特率虽然吃得下，但 HC-05 在持续小包流下出现过
        //    "read failed, socket might closed" 掉线，且手表端也没必要看这么快。
        if (status.length() > 0) {
            lastStatus = status
            val now = System.currentTimeMillis()
            if (now - lastIoSent >= IO_INTERVAL_MS) {
                lastIoSent = now
                send(ioFrame(status))
            }
            updateTrend(status)          // AI 哨兵：采样 + 趋势预测
        }

        // ② 指令结果 → 回执手表
        for (i in 0 until results.length()) {
            val r = results.optJSONObject(i) ?: continue
            val cid = r.optInt("id", -1)
            val ok = r.optBoolean("ok", false)
            val text = r.optString("text", "")
            val p = synchronized(lock) {
                val hit = pending.firstOrNull { it.cmdId == cid }
                if (hit != null) pending.remove(hit)
                hit
            }
            if (p != null) {
                send(OvProtocol.ack(p.watchReqId, ok, text))
                log((if (ok) "→ OK " else "→ ERR ") + text)
            }
        }

        // ③ 取待下发指令
        val out = JSONArray()
        synchronized(lock) {
            for (p in pending) {
                out.put(JSONObject().put("id", p.cmdId).put("action", p.action))
            }
        }

        if (!wasAlive) log("设备已同步（链路建立）")

        // ④ 响应：指令 + AI 摘要
        //    AI 摘要给 HMI 大屏用（详见 aiReport 的注释）。
        val resp = JSONObject()
        resp.put("cmds", out)
        resp.put("ai", aiReport())
        return resp.toString()
    }

    /**
     * 工况帧：OV+EV=IO,<泵>,<加热>,<进气>,<排气>,<温度>,<压力×10>,<液位>,<气体>,<报警>
     * 例：OV+EV=IO,1,0,1,0,68,24,55,12,0
     */
    private fun ioFrame(o: JSONObject): String {
        fun b(k: String) = if (o.optBoolean(k, false)) 1 else 0
        return "OV+EV=IO,%d,%d,%d,%d,%d,%d,%d,%d,%d\r\n".format(
            b("pump"), b("heat"), b("in_valve"), b("out_valve"),
            Math.round(o.optDouble("temp", 0.0)).toInt(),
            Math.round(o.optDouble("press", 0.0) * 10).toInt(),
            Math.round(o.optDouble("level", 0.0)).toInt(),
            Math.round(o.optDouble("gas", 0.0)).toInt(),
            o.optInt("alarm", 0),
        )
    }

    // ────────────────── AI 辅助层 ──────────────────
    //
    // 两个角色（见 04_docs/工业场景设计.md）：
    //   · 哨兵：平时盯趋势，提前喊"还有 N 秒超温"（这里）
    //   · 参谋：指令下发前做联锁预检，明显违规的直接拦下并说明原因（preCheck）
    //
    // 原则：AI 只给结论和建议，**决策权始终在人**。
    // 所以手表上只显示"预警 约3分钟后超温"，要不要停加热仍由人按。

    private fun updateTrend(o: JSONObject) {
        val now = System.currentTimeMillis()
        synchronized(lock) {
            samples.addLast(Sample(now,
                o.optDouble("temp", 0.0), o.optDouble("level", 0.0),
                o.optDouble("gas", 0.0), o.optDouble("press", 0.0)))
            while (samples.size > 40) samples.removeFirst()
        }

        // 降级：AI 关闭时仍要告诉手表"辅助不可用"（手表那行 15 秒过期，所以定时重发），
        // 否则预警会默默消失，分不清是"没预警"还是"AI 关了"。
        if (!aiEnabled) {
            if (now - lastAiSent > AI_OFF_NOTIFY_MS) {
                lastAiSent = now
                lastAiSec = -1
                send("OV+EV=AI,3,0\r\n")
            }
            return
        }

        val sec = etaTempSeconds()
        if (sec != lastAiSec && now - lastAiSent > AI_MIN_INTERVAL_MS) {
            lastAiSec = sec
            lastAiSent = now
            if (sec > 0) {
                send("OV+EV=AI,1,$sec\r\n")
                log("→ AI 预警：预计 $sec 秒后超温")
            }
        }
    }

    /**
     * 用最近约 20~40 秒的采样做最小二乘拟合，估计还有多少秒到 85℃。
     *
     * 为什么用"斜率外推"而不是模型/神经网络：
     *   ① 完全可解释——"依据：近 20 秒温度斜率 1.8℃/s"，人可以直接判断它对不对；
     *   ② 无需训练数据、无需算力，手机上几十毫秒算完；
     *   ③ 工业现场的升温过程本来就近似线性，够用。
     * 返回 -1 表示"不预警"（没在升温 / 采样不足 / 已经超限）。
     */
    private fun etaTempSeconds(): Int {
        val snap = synchronized(lock) { samples.toList() }
        if (snap.size < 10) return -1

        val t0 = snap.first().t
        val xs = DoubleArray(snap.size) { (snap[it].t - t0) / 1000.0 }
        val ys = DoubleArray(snap.size) { snap[it].temp }
        val n = xs.size.toDouble()
        val mx = xs.sum() / n
        val my = ys.sum() / n
        var num = 0.0
        var den = 0.0
        for (i in xs.indices) {
            num += (xs[i] - mx) * (ys[i] - my)
            den += (xs[i] - mx) * (xs[i] - mx)
        }
        if (den < 1e-6) return -1
        val slope = num / den                     // ℃/s
        if (slope < 0.02) return -1               // 没在升温，就不用吓人
        val cur = ys.last()
        if (cur >= TEMP_LIMIT) return 0
        val eta = ((TEMP_LIMIT - cur) / slope).toInt()
        return if (eta in 1..1800) eta else -1
    }

    // ── 通用趋势拟合（温度/气体/压力都能复用）─────────────────
    /** 最近约 40 秒采样做最小二乘，返回斜率（单位/秒）。采样不足返回 0。*/
    private fun slopeOf(get: (Sample) -> Double): Double {
        val snap = synchronized(lock) { samples.toList() }
        if (snap.size < 10) return 0.0
        val t0 = snap.first().t
        val n = snap.size.toDouble()
        var mx = 0.0
        var my = 0.0
        for (s in snap) { mx += (s.t - t0) / 1000.0; my += get(s) }
        mx /= n; my /= n
        var num = 0.0
        var den = 0.0
        for (s in snap) {
            val x = (s.t - t0) / 1000.0
            num += (x - mx) * (get(s) - my)
            den += (x - mx) * (x - mx)
        }
        return if (den < 1e-6) 0.0 else num / den
    }

    /**
     * 外推到 limit 还要多少秒；-1 = 不预警（采样不足 / 没在上升 / 已经超限）。
     * 斜率 <0.02 就不吓人：现场传感器抖动会造成假上升。
     */
    private fun etaTo(get: (Sample) -> Double, limit: Double): Int {
        val snap = synchronized(lock) { samples.toList() }
        if (snap.size < 10) return -1
        val slope = slopeOf(get)
        if (slope < 0.02) return -1
        val cur = get(snap.last())
        if (cur >= limit) return 0
        val eta = ((limit - cur) / slope).toInt()
        return if (eta in 1..1800) eta else -1
    }

    // ── 风险分 / 建议 / 给大屏的 AI 摘要 ────────────────────
    /**
     * 风险分 0~100：取"离报警线最近的那个量"，再加一档"预测 60 秒内越限"的提前量。
     * 不是黑箱——每个分量都是 "当前值 / 阈值" 的线性映射，屏幕上看得到依据。
     */
    private fun riskScore(): Int {
        val s = lastStatus ?: return 0
        fun up(v: Double, lim: Double) = ((v / lim - 0.7) / 0.3).coerceIn(0.0, 1.0)
        fun low(v: Double, lim: Double) = ((lim - v) / lim).coerceIn(0.0, 1.0)
        var r = maxOf(
            up(s.optDouble("temp", 0.0), TEMP_LIMIT),
            up(s.optDouble("gas", 0.0), GAS_LIMIT),
            up(s.optDouble("press", 0.0), PRESS_LIMIT),
            low(s.optDouble("level", 100.0), LEVEL_ALARM),
        )
        if (etaTempSeconds() in 1..60) r = maxOf(r, 0.7)
        if (etaTo({ it.gas }, GAS_LIMIT) in 1..60) r = maxOf(r, 0.7)
        return (r * 100).toInt().coerceIn(0, 100)
    }

    /** 一句话建议：优先说"最快要出事的那个量"，都给不出就报平稳。 */
    private fun adviceText(risk: Int): String {
        val etaT = etaTempSeconds()
        if (etaT in 1..600) return "温度预计 $etaT 秒后超 ${TEMP_LIMIT.toInt()}℃，建议提前停加热"
        val etaG = etaTo({ it.gas }, GAS_LIMIT)
        if (etaG in 1..600) return "气体预计 $etaG 秒后超标，建议先开排气阀"
        val etaP = etaTo({ it.press }, PRESS_LIMIT)
        if (etaP in 1..600) return "压力预计 $etaP 秒后超 ${PRESS_LIMIT}MPa，建议开排气阀泄压"
        val s = lastStatus
        if (s != null && s.optDouble("level", 100.0) < LEVEL_ALARM)
            return "液位低于 ${LEVEL_ALARM.toInt()}% 下限，避免加热（干烧风险）"
        return if (risk >= 70) "工况接近报警线，建议核对参数" else "工况平稳，无预警"
    }

    /**
     * 给 HMI 大屏看的 AI 摘要，随 /sync 响应回给电脑。
     *
     * 为什么让它回来：演示时观众看的是投影的电脑屏幕。以前 AI 只在手机算、
     * 只在手表上显示一行字，大屏上完全看不到"AI 在干什么"。现在电脑把这份
     * 摘要存下来画成「AI 参谋」面板——设备怎么动、AI 怎么想，同一个屏幕看完。
     * 也正好体现"端-边协同"：AI 在手机，设备在电脑，手表只负责给人看。
     */
    private fun aiReport(): JSONObject {
        val o = JSONObject()
        o.put("enabled", aiEnabled)
        val s = lastStatus ?: return o
        o.put("temp", s.optDouble("temp", 0.0))
        o.put("gas", s.optDouble("gas", 0.0))
        o.put("press", s.optDouble("press", 0.0))
        o.put("level", s.optDouble("level", 0.0))
        o.put("temp_slope", Math.round(slopeOf { it.temp } * 100) / 100.0)
        o.put("gas_slope", Math.round(slopeOf { it.gas } * 100) / 100.0)
        o.put("temp_eta", etaTempSeconds())
        o.put("gas_eta", etaTo({ it.gas }, GAS_LIMIT))
        o.put("press_eta", etaTo({ it.press }, PRESS_LIMIT))
        val risk = riskScore()
        o.put("risk", risk)
        o.put("advice", adviceText(risk))
        return o
    }

    /** 联锁预检：明显违规的指令不发往设备，直接回执原因 */
    private fun preCheck(code: String): String? {
        val s = lastStatus ?: return null
        val level = s.optDouble("level", 100.0)
        if (code == "A22" && !s.optBoolean("heat", false) && level < LEVEL_MIN) {
            return "液位 %.0f%% 低于 8%% 安全下限，拒绝加热（干烧风险）".format(level)
        }
        // 进料泵是"往舱里补液"，不是抽液：禁止条件是液位太满（溢流风险）
        if (code == "A21" && !s.optBoolean("pump", false) && level >= PUMP_FULL_LEVEL) {
            return "液位 %.0f%% 已满，禁止启动进料泵（溢流风险）".format(level)
        }
        return null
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
        val arg = frame.arg

        // ① 确认卡的表态（OV+AI=<id>,<code>,OK|NO）
        //    必须**绕过去重表**：它是"对某个提案的答复"，是一个新意图，
        //    不是同一条请求的重传。手表那边也确实用了新的 REQ_ID。
        if (arg == "OK" || arg == "NO") {
            handleVerdict(id, code, arg == "OK")
            return
        }

        if (id in seenReqIds) {
            log("↺ 忽略重复请求 #$id")
            return
        }
        seenReqIds.addLast(id)
        while (seenReqIds.size > DEDUP_WINDOW) seenReqIds.removeFirst()
        lastReqId = id

        log("← #$id $code${if (arg.isNotEmpty()) " $arg" else ""}")

        // ③ AI 自动恢复（A28）：这不是一条设备动作，是一段"看工况决定做什么"的流程
        if (code == "A28") {
            startRecovery(id)
            return
        }

        // ② 工业动作：守门员 → 参谋 → 直行
        val action = industrialAction(code)
        if (action != null) {
            // ②a 硬联锁：明确违规，直接驳回并说明原因（这里不弹卡，
            //     弹了等于把一个"就是不能干"的决定推给人去点"确认"）
            val deny = preCheck(code)
            if (deny != null) {
                send(OvProtocol.ack(id, false, deny))
                log("→ 拒绝 $code：$deny")
                return
            }

            // ②b 参谋：能执行，但该由人拍板 → 回提案，**先不下发**
            val prop = buildProposal(code)
            if (prop != null) {
                synchronized(lock) {
                    proposals[code] = Proposal(id, code, System.currentTimeMillis())
                }
                send(OvProtocol.proposal(id, prop.level, prop.text))
                log("→ 提案 $code（level ${prop.level}）：${prop.text}")
                return
            }

            // ②c 其余动作直行
            enqueue(id, code, action)
            return
        }

        // A24 查询工况：回答现场数据（不再是手机音量/天气——那是消费电子时代的遗留）
        if (code == "A24") {
            val txt = statusText()
            send(OvProtocol.ack(id, true, txt))
            log("→ OK $txt")
            return
        }

        // 其余本地动作
        val local = actions.run(code)
        if (local == null) {
            send(OvProtocol.ack(id, false, "不支持的动作 $code"))
            log("→ ERR 不支持的动作 $code")
            return
        }
        send(OvProtocol.ack(id, true, local))
        log("→ OK $local")
    }

    // ────────────────── 人在回路：提案与表态 ──────────────────
    //
    // 「确认卡」在手机侧就三句话：
    //   ① 能执行、但该由人拍板 → 回提案（OV+AP），**先不下发**
    //   ② 人点确认（OV+AI=<id>,<code>,OK）→ 重新评估一遍再下发
    //   ③ 取消 / 过期 / 复检不过 → 用回执说清楚为什么不干
    //
    // 为什么确认后要"重新评估"：卡挂在屏幕上的这十几秒里工况可能已经变了
    // （液位掉了、报警升级了）。拿旧结论执行，等于把守门员绕过去了。

    /** 把指令放进待领队列（设备每次 /sync 来领） */
    private fun enqueue(watchReqId: Int, code: String, action: String) {
        val cid = synchronized(lock) {
            val c = nextCmdId++
            pending.add(Pending(c, watchReqId, action, System.currentTimeMillis()))
            c
        }
        log("→ 排队 #$cid $action（等设备领取）")
    }

    /** 提案内容：level + 一句话（依据 + 预计影响）*/
    private class Prop(val level: Int, val text: String)

    /**
     * 哪些动作要人点头？
     *   · 只有"启动 / 高风险"这一类；停止、阀、查询、报警确认都不拦。
     *   · **急停尤其不能拦**——那是逃生动作，多一步确认就多一分危险。
     *
     * 没有工况（还没同步上来）时不提案：宁可直行，也不给一条编不出来的依据。
     */
    private fun buildProposal(code: String): Prop? {
        // AI 辅助关闭：不走确认卡，只留硬联锁（设计文档 §4.5 的降级路径）
        if (!aiEnabled) return null
        val s = lastStatus ?: return null
        return when (code) {
            "A22" -> if (s.optBoolean("heat", false)) null
                     else Prop(1, "液位%.0f%% %d℃，可加热；升到 %d℃ 会报超温，建议到点前停"
                         .format(s.optDouble("level", 0.0),
                                 Math.round(s.optDouble("temp", 0.0)).toInt(),
                                 TEMP_LIMIT.toInt()))
            "A21" -> if (s.optBoolean("pump", false)) null
                     else Prop(1, "液位%.0f%% 可启动；进料泵会补液并升压，注意 %.0f%% 防溢流"
                         .format(s.optDouble("level", 0.0), PUMP_FULL_LEVEL))
            "A26" -> Prop(0, "将停止全部执行器、清除报警与确认状态")
            else -> null
        }
    }

    /** 确认卡的表态：OK 执行 / NO 取消 */
    private fun handleVerdict(id: Int, code: String, ok: Boolean) {
        val p = synchronized(lock) { proposals.remove(code) }
        log("← #$id $code ${if (ok) "OK" else "NO"}（确认卡）")

        if (p == null) {
            send(OvProtocol.ack(id, false, "提案已过期，请重新操作"))
            log("→ ERR #$id 提案已过期（$code）")
            return
        }
        if (!ok) {
            send(OvProtocol.ack(id, false, "已取消，未下发"))
            log("→ ERR 已取消（$code）")
            return
        }
        val deny = preCheck(code)          // 复检：卡挂着的时候工况可能变了
        if (deny != null) {
            send(OvProtocol.ack(id, false, deny))
            log("→ 拒绝（确认后复检）$code：$deny")
            return
        }
        val action = industrialAction(code)
        if (action == null) {
            send(OvProtocol.ack(id, false, "不支持的动作 $code"))
            return
        }
        enqueue(id, code, action)
    }

    /** 手表动作码 → 设备动作名；按当前工况取反实现"启/停" */
    private fun industrialAction(code: String): String? {
        val s = lastStatus
        return when (code) {
            "A21" -> if (s?.optBoolean("pump", false) == true) "pump_off" else "pump_on"
            "A22" -> if (s?.optBoolean("heat", false) == true) "heat_off" else "heat_on"
            "A23" -> if (s?.optBoolean("in_valve", false) == true) "in_close" else "in_open"
            // 排气阀：设备侧一直有 out_open/out_close，手表上 2026-12-12 才补入口
            "A27" -> if (s?.optBoolean("out_valve", false) == true) "out_close" else "out_open"
            "A25" -> "ack"
            "A26" -> "reset"
            "A99" -> "estop"
            else -> null
        }
    }

    /** 设备最近一次同步距今多久（毫秒）；从未同步返回 -1 */
    fun sinceSync(): Long {
        val t = lastSyncAt
        return if (t == 0L) -1 else System.currentTimeMillis() - t
    }

    /** 给界面用的工况摘要 */
    fun statusText(): String {
        val s = lastStatus ?: return "等待设备同步…"
        val alarm = s.optString("alarm_text")
        return "%.1f℃ %.2fMPa 液位%.0f%% 气体%.0fppm%s".format(
            s.optDouble("temp"), s.optDouble("press"),
            s.optDouble("level"), s.optDouble("gas"),
            if (alarm.isEmpty()) "" else " · 报警:$alarm",
        )
    }
}
