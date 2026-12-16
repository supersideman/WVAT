package com.wvat.go

import android.content.Context
import android.content.Intent
import android.media.AudioManager
import android.provider.AlarmClock
import android.provider.Settings

/**
 * 动作执行层。
 *
 * 方向已转工业（见 04_docs/工业场景设计.md）：
 * **媒体控制（播放/暂停、上一首下一首、音量±）不再是主线，已停用。**
 *
 * 现在的处理分两类：
 *   ① 工业动作（A21~A26 / A99）—— 阶段 0 只回执"仿真器未接入"，
 *      阶段 2 接上工业仿真器后改为下发 HTTP 请求。
 *   ② 手机自身能力（打开 App、设闹钟、打开无障碍设置）—— 保留，
 *      给后面 AI 兜底用。
 *
 * 设计约定：本类只负责"执行 + 返回一句给手表看的回执"，不碰 UI、不碰网络。
 */
class Actions(private val ctx: Context) {

    private val audio: AudioManager
        get() = ctx.getSystemService(Context.AUDIO_SERVICE) as AudioManager

    /** 工业动作的占位回执（阶段 2 会换成真实的仿真器下发） */
    private fun pending(what: String): String = "仿真器未接入（$what 暂不可用）"

    /**
     * 按动作码分发，返回给手表的回执文字。
     * 返回 null 表示"不认识这个码"，由上层交给 AI 兜底。
     */
    fun run(code: String): String? = when (code) {
        // ── 工业动作（阶段 0 占位）───────────────────────
        // ⚠️ 这几个分支**已经走不到了**：工业码先经过 GatewayCore.industrialAction()
        //    转成设备动作名（A21~A23/A25~A27/A99 全部命中），轮不到这里。
        //    文案保留只为"万一哪天通路改了"有个兜底，语义已按工业场景对齐。
        "A21" -> pending("进料泵启停")
        "A22" -> pending("加热器启停")
        "A23" -> pending("进气阀开关")
        "A24" -> status()          // 查询状态：阶段 0 先返回手机侧信息，阶段 2 换成现场数据
        "A25" -> pending("报警确认")
        "A26" -> pending("设备复位")
        "A27" -> pending("排气阀开关")
        "A99" -> pending("急停")

        // ── 已停用：媒体控制 ─────────────────────────────
        // 保留回执而不返回 null，是为了让手表显示"已停用"而不是"不支持"，
        // 界面上更好理解，也避免被误当成 AI 兜底去处理。
        "A01", "A02", "A04", "A05" -> "该功能已停用（媒体控制不在本方案中）"

        else -> null
    }

    // ── 状态查询（阶段 0 过渡实现）────────────────────────
    fun status(): String {
        val vol = volumePercent()
        val vText = if (vol < 0) "音量？" else "音量 $vol%"
        return if (Weather.hasData()) {
            val w = when (Weather.kind) {
                0 -> "晴"; 1 -> "多云"; 2 -> "雨"; else -> "雪"
            }
            "$vText · $w ${Weather.temp}℃"
        } else {
            "$vText · 天气未连接"
        }
    }

    /** 当前媒体音量百分比（仅用于状态回执，不再提供音量调节动作）*/
    private fun volumePercent(): Int = runCatching {
        val max = audio.getStreamMaxVolume(AudioManager.STREAM_MUSIC).coerceAtLeast(1)
        val cur = audio.getStreamVolume(AudioManager.STREAM_MUSIC)
        cur * 100 / max
    }.getOrDefault(-1)

    // ── 手机自身能力（留给 AI 兜底）──────────────────────
    fun setAlarm(hour: Int, minute: Int, label: String = ""): String = runCatching {
        val i = Intent(AlarmClock.ACTION_SET_ALARM).apply {
            putExtra(AlarmClock.EXTRA_HOUR, hour)
            putExtra(AlarmClock.EXTRA_MINUTES, minute)
            putExtra(AlarmClock.EXTRA_SKIP_UI, true)
            if (label.isNotEmpty()) putExtra(AlarmClock.EXTRA_MESSAGE, label)
            addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
        }
        ctx.startActivity(i)
        String.format("已设 %02d:%02d 的闹钟", hour, minute)
    }.getOrElse { "设闹钟失败" }

    fun openApp(pkg: String): String = runCatching {
        val i = ctx.packageManager.getLaunchIntentForPackage(pkg)
            ?: return "没找到 $pkg"
        i.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
        ctx.startActivity(i)
        "已打开 $pkg"
    }.getOrElse { "打开 $pkg 失败" }

    fun openAccessibilitySettings(): String = runCatching {
        ctx.startActivity(
            Intent(Settings.ACTION_ACCESSIBILITY_SETTINGS)
                .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
        )
        "已打开无障碍设置"
    }.getOrElse { "打开设置失败" }
}
