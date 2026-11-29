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
    private const val K_SIM_URL = "sim_url"

    /** 仿真器默认地址：手机和电脑要在同一局域网，实际 IP 由用户在界面上填 */
    private const val DEFAULT_SIM_URL = "http://192.168.1.100:8710"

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

    // ── 工业仿真器地址 ────────────────────────────────────
    fun saveSimUrl(url: String) {
        if (!::sp.isInitialized) return
        sp.edit().putString(K_SIM_URL, url.trim()).apply()
    }

    fun simUrl(): String =
        if (::sp.isInitialized) sp.getString(K_SIM_URL, DEFAULT_SIM_URL) ?: DEFAULT_SIM_URL
        else DEFAULT_SIM_URL
}
