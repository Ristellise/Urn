package moe.shinon71.urn

import android.content.Context
import android.os.Build
import android.os.Environment
import org.json.JSONArray
import org.json.JSONObject
import java.io.File

data class GameEntry(
    val id: String,
    val folderPath: String,
    val productName: String,
    val companyName: String,
    val engine: String,
    val version: String,
    val arch: String,
    val exeName: String,
    val iconPath: String?,
    val saveId: String = ""
) {
    fun saveDirName(): String = saveId.ifBlank { productName }
}

data class UrnSettings(
    val targetFps: Int = 60,
    val renderHeight: Int = 1080, // 720, 900, 1080, or 0 (Native)
    val traceLogs: Boolean = false,
    val dxvkHud: Boolean = false,
    val muteAudio: Boolean = false,
    val keepAspectRatio: Boolean = true,
    val deepProfile: Boolean = false,
    val memDebug: Boolean = false,
    val d3d9Backend: String = "auto" // "auto", "dxvk", or "gles3"
)

object SettingsStore {
    private const val PREFS = "urn_settings"

    fun load(context: Context): UrnSettings {
        // Reclaim any disk space previously used by legacy duplicate f2fs_assets staging
        runCatching { File(context.cacheDir, "f2fs_assets").deleteRecursively() }
        val sp = context.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
        return UrnSettings(
            targetFps = sp.getInt("targetFps", 60),
            renderHeight = sp.getInt("renderHeight", 1080),
            traceLogs = sp.getBoolean("traceLogs", false),
            dxvkHud = sp.getBoolean("dxvkHud", false),
            muteAudio = sp.getBoolean("muteAudio", false),
            keepAspectRatio = sp.getBoolean("keepAspectRatio", true),
            deepProfile = sp.getBoolean("deepProfile", false),
            memDebug = sp.getBoolean("memDebug", false),
            d3d9Backend = sp.getString("d3d9Backend", "auto") ?: "auto"
        )
    }

    fun save(context: Context, s: UrnSettings) {
        context.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit()
            .putInt("targetFps", s.targetFps)
            .putInt("renderHeight", s.renderHeight)
            .putBoolean("traceLogs", s.traceLogs)
            .putBoolean("dxvkHud", s.dxvkHud)
            .putBoolean("muteAudio", s.muteAudio)
            .putBoolean("keepAspectRatio", s.keepAspectRatio)
            .putBoolean("deepProfile", s.deepProfile)
            .putBoolean("memDebug", s.memDebug)
            .putString("d3d9Backend", s.d3d9Backend)
            .apply()
    }
}

object GameLibraryStore {
    private fun libraryFile(context: Context): File = File(context.filesDir, "library.json")

    fun gamesRoot(): File = File(Environment.getExternalStorageDirectory(), "UrnGames")

    fun hasAllFilesAccess(): Boolean =
        Build.VERSION.SDK_INT < Build.VERSION_CODES.R || Environment.isExternalStorageManager()

    // Store saves & crash logs inside /sdcard/UrnGames/_saves when storage access is granted
    // so crash logs & saves are trivially accessible via any file manager or `adb pull`.
    fun saveRoot(context: Context): File {
        if (hasAllFilesAccess()) {
            val ext = File(gamesRoot(), "_saves")
            if (ext.isDirectory || ext.mkdirs()) return ext
        }
        return File(context.filesDir, "saves").apply { mkdirs() }
    }

    fun iconsDir(context: Context): File = File(context.filesDir, "icons").apply { mkdirs() }

    fun readLatestCrashAcrossAll(context: Context): String {
        val roots = listOf(saveRoot(context), File(context.filesDir, "saves")).distinctBy { it.absolutePath }
        val crashes = mutableListOf<File>()
        for (root in roots) {
            if (!root.isDirectory) continue
            root.listFiles()?.forEach { gameDir ->
                File(gameDir, "crashes").listFiles()?.forEach { f ->
                    if (f.isFile && f.name.endsWith(".txt")) crashes.add(f)
                }
            }
        }
        val latest = crashes.maxByOrNull { it.lastModified() }
            ?: return "No crash logs recorded yet.\n\nLogs directory:\n${saveRoot(context).absolutePath}"
        return "File: ${latest.absolutePath}\n\n" + latest.readText().takeLast(10000)
    }

    fun load(context: Context): List<GameEntry> {
        val f = libraryFile(context)
        if (!f.isFile) return emptyList()
        return try {
            val arr = JSONArray(f.readText())
            (0 until arr.length()).map { i ->
                val o = arr.getJSONObject(i)
                GameEntry(
                    id = o.optString("id"),
                    folderPath = o.optString("folderPath"),
                    productName = o.optString("productName"),
                    companyName = o.optString("companyName"),
                    engine = o.optString("engine"),
                    version = o.optString("version"),
                    arch = o.optString("arch"),
                    exeName = o.optString("exeName"),
                    iconPath = o.optString("iconPath").ifBlank { null },
                    saveId = o.optString("saveId")
                )
            }
        } catch (_: Throwable) {
            emptyList()
        }
    }

    fun save(context: Context, entries: List<GameEntry>) {
        val arr = JSONArray()
        for (e in entries) {
            arr.put(JSONObject().apply {
                put("id", e.id)
                put("folderPath", e.folderPath)
                put("productName", e.productName)
                put("companyName", e.companyName)
                put("engine", e.engine)
                put("version", e.version)
                put("arch", e.arch)
                put("exeName", e.exeName)
                put("iconPath", e.iconPath ?: "")
                put("saveId", e.saveId)
            })
        }
        libraryFile(context).writeText(arr.toString(2))
    }

    fun readLatestLog(context: Context, entry: GameEntry): String {
        val saveDir = File(saveRoot(context), entry.saveDirName())
        val logFile = File(saveDir, "urn_latest.log")
        val crashDir = File(saveDir, "crashes")
        val sb = StringBuilder()
        if (crashDir.isDirectory) {
            val latestCrash = crashDir.listFiles()?.maxByOrNull { it.lastModified() }
            if (latestCrash != null && latestCrash.isFile) {
                sb.append("=== Latest Crash (${latestCrash.name}) ===\n")
                sb.append(latestCrash.readText().takeLast(6000)).append("\n\n")
            }
        }
        if (logFile.isFile) {
            sb.append("=== Session Log (urn_latest.log) ===\n")
            sb.append(logFile.readText().takeLast(6000))
        }
        return sb.toString().ifBlank { "No logs yet for ${entry.productName}." }
    }
}
