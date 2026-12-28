package moe.shinon71.urn

object UrnNative {
    private var loaded = false

    fun ensureLoaded() {
        if (loaded) return
        System.loadLibrary("SDL3")
        System.loadLibrary("urn_android")
        loaded = true
    }

    @JvmStatic
    external fun nativeScanGame(gameDir: String, iconOutPath: String): String

    @JvmStatic
    external fun nativeSetLaunchTarget(gameDir: String, saveRoot: String)

    @JvmStatic
    external fun nativeSetLaunchConfig(
        gameDir: String,
        saveRoot: String,
        targetFps: Int,
        renderHeight: Int,
        traceLogs: Boolean,
        dxvkHud: Boolean,
        muteAudio: Boolean,
        deepProfile: Boolean,
        d3d9Backend: String
    )

    @JvmStatic external fun nativeSetDeepProfile(enabled: Boolean)
    @JvmStatic external fun nativeSetMemDebug(enabled: Boolean)
    @JvmStatic external fun nativeSetFontsDir(fontsDir: String)

    @JvmStatic external fun nativeInjectKey(vk: Int, pressed: Boolean)
    @JvmStatic external fun nativeInjectMouseButton(button: Int, pressed: Boolean)
    @JvmStatic external fun nativeInjectMouseDelta(dx: Int, dy: Int)
    @JvmStatic external fun nativeInjectMouseWheel(delta: Int)
    @JvmStatic external fun nativeSetVirtualGamepad(
        active: Boolean, buttons: Int,
        lt: Int, rt: Int,
        lx: Int, ly: Int, rx: Int, ry: Int
    )
    @JvmStatic external fun nativeIsRelativeMouseMode(): Boolean
    @JvmStatic external fun nativeHasPhysicalGamepad(): Boolean
    @JvmStatic external fun nativeRunSelfTest(): String
    @JvmStatic external fun nativeGetPerfStats(batteryTempC: Float): String
}
