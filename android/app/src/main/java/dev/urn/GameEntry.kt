package dev.urn

import android.content.Context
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
    val keepAspectRatio: Boolean = true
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
            keepAspectRatio = sp.getBoolean("keepAspectRatio", true)
        )
    }

    fun save(context: Context, s: UrnSettings) {
        context.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit()
            .putInt("targetFps", s.targetFps)
            .putBoolean("traceLogs", s.traceLogs)
            .putBoolean("dxvkHud", s.dxvkHud)
            .putBoolean("muteAudio", s.muteAudio)
            .putBoolean("keepAspectRatio", s.keepAspectRatio)
            .apply()
    }
}

object GameLibraryStore {
    private fun libraryFile(context: Context): File = File(context.filesDir, "library.json")

    fun saveRoot(context: Context): File = File(context.filesDir, "saves").apply { mkdirs() }

    fun iconsDir(context: Context): File = File(context.filesDir, "icons").apply { mkdirs() }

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
