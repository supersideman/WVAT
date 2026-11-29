package com.wvat.go

import org.json.JSONObject
import java.net.HttpURLConnection
import java.net.URL
import java.util.concurrent.Executors

/**
 * 工业仿真器的 HTTP 客户端（阶段 2）。
 *
 * 为什么用 HttpURLConnection + org.json
 * ------------------------------------
 * 项目原则是"零第三方依赖"：这两个都是系统自带的，
 * 构建快、失败点少，答辩现场不怕依赖拉不下来。
 *
 * 线程模型
 * --------
 * 所有请求走**单线程池**：串行化能保证"指令 → 状态"的顺序不会乱，
 * 也避免并发连接把仿真器打拥。回调在池线程里执行，调用方自己 post 到主线程。
 */
class SimClient(baseUrl: String) {

    @Volatile var baseUrl: String = baseUrl

    private val pool = Executors.newSingleThreadExecutor { r ->
        Thread(r, "sim-http").apply { isDaemon = true }
    }

    private fun open(path: String, timeoutMs: Int = 3000): HttpURLConnection =
        (URL("$baseUrl$path").openConnection() as HttpURLConnection).apply {
            connectTimeout = timeoutMs
            readTimeout = timeoutMs
            useCaches = false
        }

    /** 心跳：告诉仿真器"终端还活着"，否则它会进 fail-safe */
    fun heartbeat() {
        pool.execute {
            var c: HttpURLConnection? = null
            try {
                c = open("/heartbeat")
                c.requestMethod = "POST"
                c.doOutput = true
                c.setRequestProperty("Content-Type", "application/json")
                c.outputStream.use { it.write("{}".toByteArray()) }
                c.inputStream.use { it.readBytes() }      // 必须读完，否则连接不释放
            } catch (_: Exception) {
            } finally {
                c?.disconnect()
            }
        }
    }

    /** 取当前工况；失败回调 null */
    fun status(cb: (JSONObject?) -> Unit) {
        pool.execute {
            var c: HttpURLConnection? = null
            try {
                c = open("/status")
                val text = c.inputStream.bufferedReader(Charsets.UTF_8).use { it.readText() }
                cb(JSONObject(text))
            } catch (_: Exception) {
                cb(null)
            } finally {
                c?.disconnect()
            }
        }
    }

    /** 下发一条动作；回调 (ok, 回执文字) */
    fun cmd(action: String, cb: (Boolean, String) -> Unit) {
        pool.execute {
            var c: HttpURLConnection? = null
            try {
                c = open("/cmd")
                c.requestMethod = "POST"
                c.doOutput = true
                c.setRequestProperty("Content-Type", "application/json")
                val body = JSONObject().put("action", action).toString()
                c.outputStream.use { it.write(body.toByteArray(Charsets.UTF_8)) }
                val text = c.inputStream.bufferedReader(Charsets.UTF_8).use { it.readText() }
                val o = JSONObject(text)
                cb(o.optBoolean("ok", false), o.optString("text", ""))
            } catch (e: Exception) {
                cb(false, "仿真器不可达（${e.javaClass.simpleName}）")
            } finally {
                c?.disconnect()
            }
        }
    }
}
