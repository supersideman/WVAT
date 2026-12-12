package com.wvat.go

import org.json.JSONArray
import org.json.JSONObject
import java.io.BufferedInputStream
import java.io.OutputStream
import java.net.ServerSocket
import java.net.Socket

/**
 * 手机侧的极简 HTTP 服务端（反向轮询模式）。
 *
 * 为什么是"反向"
 * --------------
 * 正向（手机去连电脑的 8710）会被 Windows 防火墙拦，还要两边同一网段。
 * 反过来：手机开热点当中心，电脑作为客户端每 200ms 主动来 POST 一次，
 * Android 不拦入站，于是**完全不需要动任何系统防火墙设置**。
 * 工业上这就是"设备网关主动上报 + 拉令"，是 NAT/防火墙后面的常见做法。
 *
 * 协议（一次往返三件事）
 * ----------------------
 *   PC → 手机  POST /sync
 *               {"status": {工况...}, "results": [{"id":101,"ok":true,"text":"..."}]}
 *   手机 → PC   {"cmds": [{"id":102,"action":"heat_on"}]}
 *
 * 用 ServerSocket 手写 HTTP：项目原则是零第三方依赖，
 * 而且我们只需要一个端点，没必要引入 Web 服务器框架。
 */
class LinkServer(
    private val port: Int,
    private val handler: (status: JSONObject, results: JSONArray) -> String,
    private val log: (String) -> Unit,
) {
    @Volatile private var running = false
    private var thread: Thread? = null
    private var server: ServerSocket? = null

    fun start(): Boolean {
        if (running) return true
        return try {
            server = ServerSocket(port)          // 绑 0.0.0.0，热点的客户端才连得进来
            running = true
            thread = Thread({ acceptLoop() }, "link-server").apply { isDaemon = true; start() }
            log("同步服务已启动：监听 $port（等电脑来同步）")
            true
        } catch (e: Exception) {
            log("同步服务启动失败（端口 $port 被占用？）：${e.message}")
            false
        }
    }

    fun stop() {
        running = false
        runCatching { server?.close() }
        server = null
        thread = null
    }

    private fun acceptLoop() {
        while (running) {
            val sock = try {
                server?.accept() ?: break
            } catch (_: Exception) {
                break
            }
            // 每连接一个线程：请求很少（5 次/秒），开销可忽略
            Thread({ handle(sock) }, "link-conn").apply { isDaemon = true; start() }
        }
    }

    private fun handle(sock: Socket) {
        try {
            sock.soTimeout = 3000
            val input = BufferedInputStream(sock.getInputStream())

            // ── 读请求头（直到**空行** "\r\n\r\n"）──
            // 踩过的坑：最初写成"遇到第一个 \r\n 就停"，结果只读到请求行，
            // Content-Length 永远拿不到 → body 为空 → 手机看工况永远是空的，
            // 表现是"设备已同步"但一帧 OV+EV=IO 都发不出去。
            val header = StringBuilder()
            while (true) {
                val b = input.read()
                if (b < 0) return
                header.append(b.toChar())
                val n = header.length
                if (n >= 4 && header[n - 4] == '\r' && header[n - 3] == '\n' &&
                    header[n - 2] == '\r' && header[n - 1] == '\n') break
                if (n > 8192) return       // 防御异常长的头
            }

            val lines = header.toString().split("\r\n")
            val requestLine = lines.firstOrNull() ?: return
            val path = requestLine.split(' ').getOrNull(1) ?: "/"

            var contentLength = 0
            for (i in 1 until lines.size) {
                val l = lines[i]
                if (l.startsWith("Content-Length:", ignoreCase = true)) {
                    contentLength = l.substringAfter(':').trim().toIntOrNull() ?: 0
                }
            }

            // ── 读 body ──
            val body = ByteArray(contentLength)
            var read = 0
            while (read < contentLength) {
                val n = input.read(body, read, contentLength - read)
                if (n <= 0) break
                read += n
            }

            val text = String(body, 0, read, Charsets.UTF_8)
            val obj = runCatching { JSONObject(text.ifEmpty { "{}" }) }.getOrDefault(JSONObject())

            val reply = if (path.startsWith("/sync")) {
                val status = obj.optJSONObject("status") ?: JSONObject()
                val results = obj.optJSONArray("results") ?: JSONArray()
                "{\"cmds\":${handler(status, results)}}"
            } else {
                "{\"error\":\"not found\"}"
            }

            writeResponse(sock, reply)
        } catch (_: Exception) {
            // 网络抖动/客户端断开都不该影响主流程
        } finally {
            runCatching { sock.close() }
        }
    }

    private fun writeResponse(sock: Socket, json: String) {
        val bytes = json.toByteArray(Charsets.UTF_8)
        val head = "HTTP/1.1 200 OK\r\n" +
            "Content-Type: application/json; charset=utf-8\r\n" +
            "Content-Length: ${bytes.size}\r\n" +
            "Connection: close\r\n\r\n"
        val out: OutputStream = sock.getOutputStream()
        out.write(head.toByteArray(Charsets.US_ASCII))
        out.write(bytes)
        out.flush()
    }
}
