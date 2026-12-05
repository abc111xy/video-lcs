package com.streamcast.app

import android.net.Uri

/**
 * 全局配置与默认值。
 * 后端为「发布为应用」部署的中继服务，默认值已内置，接入即可用。
 */
object AppConfig {
    /** 平台部署域名（「发布为应用」分配的稳定域名） */
    const val SITE_HOST = "spl.app.workbuddy.host"

    /**
     * 平台访问码。裸域名会被网关拦成「链接不完整」，
     * 因此 WebSocket、网页、账号接口的每一个请求都必须带上 sharecode。
     */
    const val SITE_CODE = "QCSF2IFMSA"

    /** 中继服务 WebSocket 地址 */
    const val DEFAULT_SERVER = "wss://$SITE_HOST/ws?sharecode=$SITE_CODE"

    const val PREFS = "streamcast_prefs"
    const val KEY_SERVER = "server"
    const val KEY_ROOM = "room"
    const val KEY_RESOLUTION = "resolution"
    const val KEY_AUDIO = "audio"
    const val KEY_TOKEN = "token"
    const val KEY_USER_EMAIL = "user_email"
    const val KEY_PRIVATE = "private_room"
    const val KEY_TITLE = "room_title"
    const val KEY_NICKNAME = "nickname"
    const val KEY_AVATAR = "avatar"
    const val KEY_THEME = "theme"

    /** 实验性功能：免责声明同意版本、远程控制总开关 */
    const val KEY_EXP_ACK = "exp_ack"
    const val KEY_REMOTE_CONTROL = "remote_control"

    const val KEY_FPS = "fps"
    const val KEY_QUALITY = "quality"

    /** 最近一次开播拿到的分享码（进程内共享，供首页与直播间展示） */
    const val KEY_SHARE_CODE = "share_code"
    @Volatile
    var lastShareCode: String = ""

    const val DEFAULT_FPS = 8
    const val MAX_FPS = 60
    const val DEFAULT_QUALITY = 50

    /** 手机原生分辨率（不做缩放） */
    const val RES_NATIVE = 0

    /** 分辨率预设：取屏幕短边像素；0 表示原生分辨率 */
    val RESOLUTION_PRESETS = listOf(270, 480, 720, 1080, RES_NATIVE)

    const val DEFAULT_RESOLUTION = 720

    /** 设备音频同步默认关闭，需用户显式开启 */
    const val DEFAULT_AUDIO = false

    /** 音频参数（发送端编码 / 接收端解码 / 网页端解码共用） */
    const val AUDIO_SAMPLE_RATE = 44100
    const val AUDIO_CHANNELS = 2
    const val AUDIO_BIT_RATE = 96000

    /**
     * 二进制帧类型标记。
     * 视频帧在 JPEG 模式下保持原有的裸 JPEG（以 0xFFD8 开头），不加前缀；
     * 音频帧以 0x02 开头，H.264 视频帧以 0x03 开头，编解码配置以 0x04 开头。
     * JPEG 不可能以 0x02/0x03/0x04 开头，因此不会混淆。
     */
    const val FRAME_AUDIO: Byte = 0x02
    const val FRAME_VIDEO_H264: Byte = 0x03
    const val FRAME_CODEC_CONFIG: Byte = 0x04
    /** 实验性：H.265 访问单元与参数集（VPS/SPS/PPS） */
    const val FRAME_VIDEO_HEVC: Byte = 0x06
    const val FRAME_CODEC_CONFIG_HEVC: Byte = 0x07

    /** 发送端丢弃积压后发出的「请跳到下一个关键帧」提示 */
    const val FRAME_RESYNC: Byte = 0x05

    /** 编码方式 */
    const val ENCODER_H264 = "h264"
    const val ENCODER_H265 = "h265"
    const val ENCODER_JPEG = "jpeg"

    /** 直播来源：屏幕 / 摄像头 */
    const val MODE_SCREEN = "screen"
    const val MODE_CAMERA = "camera"
    const val KEY_MODE = "live_mode"

    /** 摄像头直播的分辨率预设：只开放常用的三档，避免一眼看不出差异 */
    val CAMERA_PRESETS = listOf(480, 720, 1080)

    /** 摄像头直播默认帧率（比屏幕直播更看重流畅度） */
    const val DEFAULT_CAMERA_FPS = 20

    // ---------------------------------------------------------------- 实验性功能
    /** 免责声明版本：与 /disclaimer.html 保持一致，更新时旧同意自动失效 */
    const val EXP_VERSION = "1.0"

    /** 单次远程控制最长时长（与服务端 30 分钟上限对齐，仅用于界面提示） */
    const val CONTROL_MAX_MINUTES = 30

    const val KEY_ENCODER = "encoder"

    /**
     * 依据分辨率/帧率/画质估算目标码率（bit/s）。
     * 经验系数约 0.08 bit/像素/帧，画质滑杆作为码率系数（0.5x ~ 1.6x）。
     */
    fun estimateBitrate(width: Int, height: Int, fps: Int, quality: Int): Int {
        val base = width.toDouble() * height.toDouble() * fps.toDouble() * 0.08
        val factor = (quality / 50.0).coerceIn(0.5, 1.6)
        return (base * factor).toLong().coerceIn(1_000_000L, 24_000_000L).toInt()
    }

    fun resolutionLabel(px: Int): String =
        if (px == RES_NATIVE) "原生" else "${px}P"

    /**
     * 按分辨率预设换算目标采集尺寸：预设值取屏幕「短边」像素，长边等比缩放。
     * 预设为原生（0）时不缩放；预设大于屏幕短边时不放大，避免无意义插值。
     * 界面预览与实际采集共用此函数，保证所见即所得。
     */
    fun targetSize(screenW: Int, screenH: Int, preset: Int): Pair<Int, Int> {
        val shortSide = minOf(screenW, screenH)
        val scale = if (preset == RES_NATIVE || shortSide <= 0) {
            1f
        } else {
            minOf(1f, preset.toFloat() / shortSide.toFloat())
        }
        var w = (screenW * scale).toInt()
        var h = (screenH * scale).toInt()
        // 采集面/编码器尺寸取偶数更稳妥
        w -= w % 2
        h -= h % 2
        return maxOf(w, 2) to maxOf(h, 2)
    }

    fun randomRoom(): String = (1000..9999).random().toString()

    // ---------------------------------------------------------------- 主题
    const val THEME_DARK = "dark"
    const val THEME_LIGHT = "light"
    const val THEME_SYSTEM = "system"

    /** 开源仓库（与用户协议中的地址保持一致） */
    const val REPO_URL = "https://github.com/abc111xy/video-lcs"

    /** 由 WebSocket 地址推导出网页接收端地址 */
    fun webUrl(server: String, room: String): String =
        withSiteCode("https://${webHost(server)}/watch.html?room=${Uri.encode(room)}")

    /** 分享码观看地址（平台拦链接时，码本身才是主要传播方式） */
    fun webCodeUrl(server: String, code: String): String =
        withSiteCode("https://${webHost(server)}/watch.html?code=${Uri.encode(code)}")

    /**
     * 给任意 URL 补上平台访问码。
     * 已带 sharecode 的原样返回；服务器地址自带 query 时用 & 拼接。
     */
    fun withSiteCode(url: String): String {
        val code = SITE_CODE.trim()
        if (code.isEmpty() || url.contains("sharecode=")) return url
        return url + (if (url.contains('?')) "&" else "?") + "sharecode=" + code
    }

    private fun webHost(server: String): String {
        var base = server.trim().substringBefore('?')
        base = base.removePrefix("wss://").removePrefix("ws://")
        base = base.removePrefix("https://").removePrefix("http://")
        if (base.endsWith("/ws")) base = base.dropLast(3)
        if (base.endsWith("/")) base = base.dropLast(1)
        return base
    }

    /**
     * 分享码判定：规整后 6 位且至少含一个字母。
     * 纯数字仍按房间号处理，避免和 6 位房间号混淆。
     */
    fun looksLikeShareCode(raw: String): Boolean {
        val s = normalizeShareCode(raw)
        return s.length == 6 && s.any { it in 'A'..'Z' }
    }

    fun normalizeShareCode(raw: String): String =
        raw.trim().uppercase().filter { it in '0'..'9' || it in 'A'..'Z' }

    fun formatShareCode(raw: String): String {
        val s = normalizeShareCode(raw)
        return if (s.length == 6) s.substring(0, 3) + "-" + s.substring(3) else raw.trim()
    }

    /** 由 WebSocket 地址推导出 HTTP API 根地址（账号接口用） */
    fun httpBase(server: String): String {
        val trimmed = server.trim().substringBefore('?')
        var base = trimmed.removePrefix("wss://").removePrefix("ws://")
        base = base.removePrefix("https://").removePrefix("http://")
        if (base.endsWith("/ws")) base = base.dropLast(3)
        if (base.endsWith("/")) base = base.dropLast(1)
        val secure = trimmed.startsWith("wss://") || trimmed.startsWith("https://")
        return (if (secure) "https://" else "http://") + base
    }

    /** 服务条款 / 隐私政策 / 实验性功能免责声明地址 */
    fun termsUrl(server: String): String = httpBase(server) + "/terms.html"
    fun privacyUrl(server: String): String = httpBase(server) + "/privacy.html"
    fun disclaimerUrl(server: String): String = httpBase(server) + "/disclaimer.html"

    fun isValidServer(server: String): Boolean {
        val s = server.trim()
        return s.startsWith("ws://") || s.startsWith("wss://")
    }
}
