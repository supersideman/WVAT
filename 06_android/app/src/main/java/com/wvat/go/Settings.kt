package com.wvat.go

import android.content.Context
import android.content.SharedPreferences

/**
 * 持久化设置（阶段 0）。
 *
 * 为什么需要它
 * ------------
 * 之前城市坐标写死在 Weather.kt 里、每次连接都要重新选设备。
 * 工业场景里终端是要反复开机使用的，这些必须记住：
 *   · 城市（天气要用）
 *   · 上次连接的设备（开机自动提示，减少操作步骤）
 *   · 是否自动重连
 *
 * 用 SharedPreferences：系统自带、零依赖、写入立即生效。
 * （以后要存操作日志、AI 配置，也放这里或换成 Room。）
 */
object Settings {

    private const val PREF = "wvat_settings"

    private const val K_CITY = "city_name"
    private const val K_LAT = "lat"
    private const val K_LON = "lon"
    private const val K_DEV_ADDR = "dev_addr"
    private const val K_DEV_NAME = "dev_name"
    private const val K_SYNC_PORT = "sync_port"
    private const val K_AI = "ai_enabled"

    /** 同步服务端口：电脑（设备网关）会连这个端口来同步 */
    private const val DEFAULT_SYNC_PORT = 8711

    private lateinit var sp: SharedPreferences

    fun init(ctx: Context) {
        if (::sp.isInitialized) return
        sp = ctx.applicationContext.getSharedPreferences(PREF, Context.MODE_PRIVATE)
        // 首次运行：把 Weather 里的默认城市写进去，界面才能显示"当前城市"
        if (!sp.contains(K_LAT)) {
            saveCity(Weather.city, Weather.lat, Weather.lon)
        }
        // 读出城市，覆盖 Weather 的默认值
        Weather.city = sp.getString(K_CITY, Weather.city) ?: Weather.city
        Weather.lat = sp.getString(K_LAT, null)?.toDoubleOrNull() ?: Weather.lat
        Weather.lon = sp.getString(K_LON, null)?.toDoubleOrNull() ?: Weather.lon
    }

    // ── 城市 ──────────────────────────────────────────────
    fun saveCity(name: String, lat: Double, lon: Double) {
        if (!::sp.isInitialized) return
        sp.edit()
            .putString(K_CITY, name)
            .putString(K_LAT, lat.toString())
            .putString(K_LON, lon.toString())
            .apply()
        Weather.city = name
        Weather.lat = lat
        Weather.lon = lon
    }

    fun cityName(): String = if (::sp.isInitialized) sp.getString(K_CITY, "北京") ?: "北京" else "北京"

    // ── 上次连接的设备 ────────────────────────────────────
    fun saveDevice(address: String, name: String) {
        if (!::sp.isInitialized) return
        sp.edit().putString(K_DEV_ADDR, address).putString(K_DEV_NAME, name).apply()
    }

    fun lastDeviceAddress(): String =
        if (::sp.isInitialized) sp.getString(K_DEV_ADDR, "") ?: "" else ""

    fun lastDeviceName(): String =
        if (::sp.isInitialized) sp.getString(K_DEV_NAME, "") ?: "" else ""

    // ── 同步服务端口 ──────────────────────────────────────
    fun syncPort(): Int =
        if (::sp.isInitialized) sp.getInt(K_SYNC_PORT, DEFAULT_SYNC_PORT) else DEFAULT_SYNC_PORT

    fun saveSyncPort(port: Int) {
        if (!::sp.isInitialized) return
        sp.edit().putInt(K_SYNC_PORT, port).apply()
    }

    // ── AI 辅助总开关（演示降级用）────────────────────────
    /**
     * 默认开。关掉之后：不发趋势预警、不发确认卡提案（直接执行），
     * 但**硬联锁仍然生效**——这正是设计文档 §4.5 要演示的"AI 是增强不是依赖"。
     */
    fun aiEnabled(): Boolean =
        if (::sp.isInitialized) sp.getBoolean(K_AI, true) else true

    fun setAiEnabled(on: Boolean) {
        if (!::sp.isInitialized) return
        sp.edit().putBoolean(K_AI, on).apply()
    }
}
