package moe.shinon71.urn

import android.content.Context
import android.net.Uri
import android.provider.OpenableColumns
import android.util.Log
import java.io.File
import java.io.FileOutputStream
import java.net.HttpURLConnection
import java.net.URL
import java.util.concurrent.atomic.AtomicBoolean
import java.util.zip.ZipInputStream

data class FontCacheStats(
    val corePresent: Int,
    val coreTotal: Int,
    val customCount: Int,
    val totalBytes: Long,
    val downloading: Boolean,
)

/**
 * One-time background preloader & cache manager for metric-compatible open-source Windows
 * replacement fonts (DejaVu for Verdana/Tahoma/Lucida, Arimo for Arial, Tinos for Times New Roman,
 * Cousine for Courier New, Carlito for Calibri) plus user-imported .ttf/.otf/.ttc fonts.
 * Cached persistently under `filesDir/fonts/` so Android and Linux render Windows GDI text identically.
 */
object UrnFontPreloader {
    private const val TAG = "UrnFonts"
    private val inFlight = AtomicBoolean(false)

    private const val DEJAVU_ZIP_URL =
        "https://github.com/dejavu-fonts/dejavu-fonts/releases/download/version_2_37/dejavu-fonts-ttf-2.37.zip"

    private val DEJAVU_WANT = setOf(
        "DejaVuSans.ttf",
        "DejaVuSans-Bold.ttf",
        "DejaVuSerif.ttf",
        "DejaVuSerif-Bold.ttf",
        "DejaVuSansMono.ttf",
        "DejaVuSansMono-Bold.ttf",
    )

    private val DIRECT_FONTS = listOf(
        "Arimo-VF.ttf"        to "https://github.com/google/fonts/raw/main/ofl/arimo/Arimo%5Bwght%5D.ttf",
        "Tinos-Regular.ttf"   to "https://github.com/google/fonts/raw/main/ofl/tinos/Tinos-Regular.ttf",
        "Tinos-Bold.ttf"      to "https://github.com/google/fonts/raw/main/ofl/tinos/Tinos-Bold.ttf",
        "Cousine-Regular.ttf" to "https://github.com/google/fonts/raw/main/ofl/cousine/Cousine-Regular.ttf",
        "Cousine-Bold.ttf"    to "https://github.com/google/fonts/raw/main/ofl/cousine/Cousine-Bold.ttf",
        "Carlito-Regular.ttf" to "https://github.com/google/fonts/raw/main/ofl/carlito/Carlito-Regular.ttf",
        "Carlito-Bold.ttf"    to "https://github.com/google/fonts/raw/main/ofl/carlito/Carlito-Bold.ttf",
    )

    private val CORE_NAMES: Set<String> = DEJAVU_WANT + DIRECT_FONTS.map { it.first }

    fun fontsDir(context: Context): File = File(context.filesDir, "fonts").apply { mkdirs() }

    fun isReady(dir: File): Boolean = CORE_NAMES.all { File(dir, it).isFile }

    fun stats(context: Context): FontCacheStats {
        val dir = fontsDir(context)
        val files = dir.listFiles()?.filter { it.isFile && !it.name.endsWith(".tmp") } ?: emptyList()
        val corePresent = files.count { it.name in CORE_NAMES }
        val customCount = files.count { it.name !in CORE_NAMES }
        val bytes = files.sumOf { it.length() }
        return FontCacheStats(corePresent, CORE_NAMES.size, customCount, bytes, inFlight.get())
    }

    fun prefetchAsync(context: Context) {
        val dir = fontsDir(context)
        if (isReady(dir)) return
        if (!inFlight.compareAndSet(false, true)) return
        Thread({
            try {
                downloadMissing(dir)
            } catch (t: Throwable) {
                Log.w(TAG, "Font preload skipped (${t.message})")
            } finally {
                inFlight.set(false)
            }
        }, "urn-font-preload").apply {
            isDaemon = true
            start()
        }
    }

    fun downloadNow(context: Context): Result<FontCacheStats> {
        val dir = fontsDir(context)
        if (!inFlight.compareAndSet(false, true)) {
            return Result.success(stats(context))
        }
        return try {
            downloadMissing(dir)
            Result.success(stats(context))
        } catch (t: Throwable) {
            Log.w(TAG, "Font download failed: ${t.message}")
            Result.failure(t)
        } finally {
            inFlight.set(false)
        }
    }

    fun importFont(context: Context, uri: Uri): Result<String> {
        return try {
            val dir = fontsDir(context)
            var displayName: String? = null
            context.contentResolver.query(uri, arrayOf(OpenableColumns.DISPLAY_NAME), null, null, null)?.use { c ->
                if (c.moveToFirst()) displayName = c.getString(0)
            }
            val safeName = (displayName ?: "custom_font.ttf")
                .substringAfterLast('/')
                .replace(Regex("[^A-Za-z0-9._ -]"), "_")
                .ifBlank { "custom_font.ttf" }
            val dst = File(dir, safeName)
            val tmp = File(dir, "$safeName.tmp")
            context.contentResolver.openInputStream(uri)?.use { inp ->
                FileOutputStream(tmp).use { out ->
                    inp.copyTo(out)
                }
            } ?: return Result.failure(IllegalStateException("Could not open selected file"))
            if (dst.exists()) dst.delete()
            tmp.renameTo(dst)
            Log.i(TAG, "Imported custom font: $safeName (${dst.length()} bytes)")
            Result.success(safeName)
        } catch (t: Throwable) {
            Result.failure(t)
        }
    }

    fun clearAll(context: Context) {
        val dir = fontsDir(context)
        dir.listFiles()?.forEach { it.delete() }
    }

    private fun openUrl(urlStr: String): HttpURLConnection {
        var cur = urlStr
        for (hop in 0 until 5) {
            val conn = (URL(cur).openConnection() as HttpURLConnection).apply {
                instanceFollowRedirects = false
                connectTimeout = 10_000
                readTimeout = 30_000
                setRequestProperty("User-Agent", "urn-redist/1.0")
            }
            val code = conn.responseCode
            if (code in 301..308) {
                val loc = conn.getHeaderField("Location")
                conn.disconnect()
                if (loc.isNullOrBlank()) throw IllegalStateException("Redirect without Location")
                cur = URL(URL(cur), loc).toString()
                continue
            }
            if (code != HttpURLConnection.HTTP_OK) {
                conn.disconnect()
                throw IllegalStateException("HTTP $code for $cur")
            }
            return conn
        }
        throw IllegalStateException("Too many redirects for $urlStr")
    }

    private fun downloadMissing(dir: File) {
        val needDejaVu = DEJAVU_WANT.any { !File(dir, it).isFile }
        if (needDejaVu) {
            Log.i(TAG, "Preloading DejaVu core fonts into ${dir.absolutePath} ...")
            val conn = openUrl(DEJAVU_ZIP_URL)
            try {
                var count = 0
                val buf = ByteArray(65536)
                ZipInputStream(conn.inputStream.buffered()).use { zis ->
                    while (true) {
                        val entry = zis.nextEntry ?: break
                        val base = entry.name.substringAfterLast('/')
                        if (!entry.isDirectory && base in DEJAVU_WANT) {
                            val dst = File(dir, base)
                            if (!dst.isFile) {
                                val tmp = File(dir, "$base.tmp")
                                FileOutputStream(tmp).use { out ->
                                    while (true) {
                                        val n = zis.read(buf)
                                        if (n <= 0) break
                                        out.write(buf, 0, n)
                                    }
                                }
                                tmp.renameTo(dst)
                                count++
                            }
                        }
                        zis.closeEntry()
                    }
                }
                Log.i(TAG, "Extracted $count DejaVu font files")
            } finally {
                conn.disconnect()
            }
        }

        val buf = ByteArray(65536)
        for ((name, url) in DIRECT_FONTS) {
            val dst = File(dir, name)
            if (dst.isFile) continue
            try {
                val conn = openUrl(url)
                try {
                    val tmp = File(dir, "$name.tmp")
                    FileOutputStream(tmp).use { out ->
                        conn.inputStream.use { inp ->
                            while (true) {
                                val n = inp.read(buf)
                                if (n <= 0) break
                                out.write(buf, 0, n)
                            }
                        }
                    }
                    tmp.renameTo(dst)
                } finally {
                    conn.disconnect()
                }
            } catch (t: Throwable) {
                Log.w(TAG, "Failed to preload $name: ${t.message}")
            }
        }
        Log.i(TAG, "Core font preload complete (ready=${isReady(dir)})")
    }
}
