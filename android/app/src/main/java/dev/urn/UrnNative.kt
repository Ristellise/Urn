package dev.urn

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
        traceLogs: Boolean,
        dxvkHud: Boolean,
        muteAudio: Boolean
    )
}
