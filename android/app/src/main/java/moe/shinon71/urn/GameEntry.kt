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
    val iconPath: String?
)

data class UrnSettings(
    val targetFps: Int = 60,
    val traceLogs: Boolean = false,
    val dxvkHud: Boolean = false,
    val muteAudio: Boolean = false,
    val keepAspectRatio: Boolean = true,
    val f2fsCache: Boolean = true
)

object SettingsStore {
    private const val PREFS = "urn_settings"

    fun load(context: Context): UrnSettings {
        val sp = context.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
        return UrnSettings(
            targetFps = sp.getInt("targetFps", 60),
            traceLogs = sp.getBoolean("traceLogs", false),
            dxvkHud = sp.getBoolean("dxvkHud", false),
            muteAudio = sp.getBoolean("muteAudio", false),
            keepAspectRatio = sp.getBoolean("keepAspectRatio", true),
            f2fsCache = sp.getBoolean("f2fsCache", true)
        )
    }

    fun save(context: Context, s: UrnSettings) {
        context.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit()
            .putInt("targetFps", s.targetFps)
            .putBoolean("traceLogs", s.traceLogs)
            .putBoolean("dxvkHud", s.dxvkHud)
            .putBoolean("muteAudio", s.muteAudio)
            .putBoolean("keepAspectRatio", s.keepAspectRatio)
            .putBoolean("f2fsCache", s.f2fsCache)
            .apply()
    }

    fun f2fsCacheDir(context: Context): File = File(context.cacheDir, "f2fs_assets")

    fun f2fsCacheBytes(context: Context): Long {
        fun walk(f: File): Long = if (f.isFile) f.length() else (f.listFiles()?.sumOf { walk(it) } ?: 0L)
        val dir = f2fsCacheDir(context)
        return if (dir.exists()) walk(dir) else 0L
    }

    fun clearF2fsCache(context: Context) {
        f2fsCacheDir(context).deleteRecursively()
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
                    iconPath = o.optString("iconPath").ifBlank { null }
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
            })
        }
        libraryFile(context).writeText(arr.toString(2))
    }

    fun readLatestLog(context: Context, entry: GameEntry): String {
        val saveDir = File(saveRoot(context), entry.productName)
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
