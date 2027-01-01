package moe.shinon71.urn

import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.content.Intent
import android.graphics.BitmapFactory
import android.net.Uri
import android.os.Build
import android.os.Bundle
import android.os.Environment
import android.provider.DocumentsContract
import android.provider.Settings
import androidx.activity.ComponentActivity
import androidx.activity.compose.BackHandler
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.compose.setContent
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.Image
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.*
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.grid.GridCells
import androidx.compose.foundation.lazy.grid.LazyVerticalGrid
import androidx.compose.foundation.lazy.grid.items
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import java.util.concurrent.ConcurrentHashMap
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.Add
import androidx.compose.material.icons.filled.BugReport
import androidx.compose.material.icons.filled.ContentCopy
import androidx.compose.material.icons.filled.Delete
import androidx.compose.material.icons.filled.FolderOpen
import androidx.compose.material.icons.filled.PlayArrow
import androidx.compose.material.icons.filled.Refresh
import androidx.compose.material.icons.filled.Settings
import androidx.compose.material.icons.filled.Speed
import androidx.compose.material.icons.filled.Terminal
import androidx.compose.material.icons.filled.Tune
import androidx.compose.material.icons.filled.VideogameAsset
import androidx.compose.material3.*
import androidx.compose.runtime.*
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.ImageBitmap
import androidx.compose.ui.graphics.asImageBitmap
import androidx.compose.ui.layout.ContentScale
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import org.json.JSONObject
import java.io.File
import java.util.UUID

class UrnLibraryActivity : ComponentActivity() {
    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        requestHighRefreshRate()
        UrnNative.ensureLoaded()
        UrnFontPreloader.prefetchAsync(this)
        setContent {
            UrnTheme {
                UrnAppShell()
            }
        }
    }

    private fun requestHighRefreshRate() {
        val disp = display ?: return
        val cur = disp.mode ?: return
        val best = disp.supportedModes
            .filter { it.physicalWidth == cur.physicalWidth && it.physicalHeight == cur.physicalHeight }
            .maxByOrNull { it.refreshRate } ?: return
        window.attributes = window.attributes.apply {
            preferredDisplayModeId = best.modeId
            preferredRefreshRate = best.refreshRate
        }
    }
}

private val iconBitmapCache = ConcurrentHashMap<String, ImageBitmap>()

private enum class UrnTab(val label: String) {
    LIBRARY("Library"),
    SETTINGS("Settings")
}

@Composable
private fun UrnTheme(content: @Composable () -> Unit) {
    val colors = darkColorScheme(
        primary = Color(0xFFE09F3E),
        onPrimary = Color(0xFF1A1205),
        secondary = Color(0xFF8AB4F8),
        background = Color(0xFF0E1015),
        surface = Color(0xFF161A23),
        surfaceVariant = Color(0xFF222836),
        outline = Color(0xFF323A4D),
        onBackground = Color(0xFFECEFF4),
        onSurface = Color(0xFFECEFF4),
        onSurfaceVariant = Color(0xFF9AA4B8)
    )
    MaterialTheme(colorScheme = colors, content = content)
}

private fun treeUriToFilesystemPath(uri: Uri): String? {
    val docId = try {
        DocumentsContract.getTreeDocumentId(uri)
    } catch (_: Throwable) {
        return null
    }
    val parts = docId.split(":")
    val vol = parts.getOrNull(0) ?: return null
    val rel = parts.getOrNull(1) ?: ""
    return if (vol.equals("primary", ignoreCase = true)) {
        val base = Environment.getExternalStorageDirectory().absolutePath
        if (rel.isEmpty()) base else "$base/$rel"
    } else {
        "/storage/$vol/$rel"
    }
}

@OptIn(ExperimentalMaterial3Api::class)
@Composable
private fun UrnAppShell() {
    val context = LocalContext.current
    val scope = rememberCoroutineScope()
    var activeTab by remember { mutableStateOf(UrnTab.LIBRARY) }
    var games by remember { mutableStateOf(GameLibraryStore.load(context)) }
    var hasAllFiles by remember { mutableStateOf(GameLibraryStore.hasAllFilesAccess()) }
    var statusMessage by remember { mutableStateOf<String?>(null) }
    var showPathDialog by remember { mutableStateOf(false) }
    var settings by remember { mutableStateOf(SettingsStore.load(context)) }
    var manualPath by remember { mutableStateOf("${GameLibraryStore.gamesRoot().absolutePath}/") }
    var logDialogTitle by remember { mutableStateOf<String?>(null) }
    var logDialogText by remember { mutableStateOf("") }

    BackHandler(enabled = activeTab != UrnTab.LIBRARY) {
        activeTab = UrnTab.LIBRARY
    }

    fun updateSettings(next: UrnSettings) {
        settings = next
        scope.launch(Dispatchers.IO) { SettingsStore.save(context, next) }
    }

    fun scanFolderToEntry(folderPath: String): GameEntry? {
        val clean = folderPath.trimEnd('/')
        if (!File(clean).isDirectory) return null
        val id = UUID.nameUUIDFromBytes(clean.toByteArray()).toString()
        val iconFile = File(GameLibraryStore.iconsDir(context), "$id.png")
        val raw = UrnNative.nativeScanGame(clean, iconFile.absolutePath)
        val json = try { JSONObject(raw) } catch (_: Throwable) { null } ?: return null
        if (!json.optBoolean("ok", false)) {
            iconFile.delete()
            return null
        }
        return GameEntry(
            id = id,
            folderPath = clean,
            productName = json.optString("product").ifBlank { File(clean).name },
            companyName = json.optString("company"),
            engine = json.optString("engine"),
            version = json.optString("version"),
            arch = json.optString("arch"),
            exeName = json.optString("exe"),
            iconPath = if (json.optBoolean("hasIcon", false) && iconFile.isFile) iconFile.absolutePath else null,
            saveId = json.optString("saveId")
        )
    }

    fun refreshUrnGamesFolder(showStatus: Boolean = true) {
        if (!GameLibraryStore.hasAllFilesAccess()) return
        val currentSnapshot = games
        scope.launch {
            val (merged, foundCount, rootPath) = withContext(Dispatchers.IO) {
                val root = GameLibraryStore.gamesRoot()
                if (!root.exists()) root.mkdirs()
                val discovered = mutableListOf<GameEntry>()
                root.listFiles()?.sortedBy { it.name.lowercase() }?.forEach { sub ->
                    if (sub.isDirectory && !sub.name.startsWith("_") && !sub.name.startsWith(".")) {
                        scanFolderToEntry(sub.absolutePath)?.let { discovered.add(it) }
                    }
                }
                val existingManual = currentSnapshot.filter { e ->
                    File(e.folderPath).isDirectory && discovered.none { it.folderPath == e.folderPath }
                }
                val res = discovered + existingManual
                GameLibraryStore.save(context, res)
                Triple(res, discovered.size, root.absolutePath)
            }
            games = merged
            if (showStatus) {
                statusMessage = "Scanned $rootPath · found $foundCount game(s)"
            }
        }
    }

    LaunchedEffect(hasAllFiles) {
        if (hasAllFiles) refreshUrnGamesFolder(showStatus = false)
    }

    fun addGameByPath(folderPath: String) {
        val clean = folderPath.trimEnd('/')
        val currentSnapshot = games
        scope.launch {
            val entry = withContext(Dispatchers.IO) {
                if (!File(clean).isDirectory) null else scanFolderToEntry(clean)
            }
            if (entry == null) {
                statusMessage = "No Windows game executable found in: $clean"
                return@launch
            }
            val updated = listOf(entry) + currentSnapshot.filterNot { it.folderPath == entry.folderPath }
            games = updated
            withContext(Dispatchers.IO) { GameLibraryStore.save(context, updated) }
            statusMessage = "Added ${entry.productName} (${entry.engine} · ${entry.arch})"
        }
    }

    val folderPicker = rememberLauncherForActivityResult(ActivityResultContracts.OpenDocumentTree()) { uri ->
        if (uri != null) {
            val path = treeUriToFilesystemPath(uri)
            if (path != null) addGameByPath(path)
            else statusMessage = "Could not resolve path for $uri"
        }
    }

    var fontStats by remember { mutableStateOf(UrnFontPreloader.stats(context)) }
    var fontBusy by remember { mutableStateOf(false) }
    var fontStatusNote by remember { mutableStateOf<String?>(null) }

    LaunchedEffect(activeTab) {
        if (activeTab == UrnTab.SETTINGS) {
            fontStats = withContext(Dispatchers.IO) { UrnFontPreloader.stats(context) }
        }
    }

    val fontPicker = rememberLauncherForActivityResult(ActivityResultContracts.OpenDocument()) { uri ->
        if (uri != null) {
            scope.launch {
                val res = withContext(Dispatchers.IO) { UrnFontPreloader.importFont(context, uri) }
                fontStats = withContext(Dispatchers.IO) { UrnFontPreloader.stats(context) }
                fontStatusNote = res.fold(
                    onSuccess = { name -> "Imported $name" },
                    onFailure = { err -> "Import failed: ${err.message}" }
                )
            }
        }
    }

    val permLauncher = rememberLauncherForActivityResult(ActivityResultContracts.StartActivityForResult()) {
        hasAllFiles = Build.VERSION.SDK_INT < Build.VERSION_CODES.R || Environment.isExternalStorageManager()
    }

    Scaffold(
        containerColor = MaterialTheme.colorScheme.background,
        topBar = {
            TopAppBar(
                title = {
                    Row(verticalAlignment = Alignment.CenterVertically) {
                        Text(
                            if (activeTab == UrnTab.LIBRARY) "Urn" else "Settings",
                            fontWeight = FontWeight.Bold,
                            fontSize = 22.sp
                        )
                        if (activeTab == UrnTab.LIBRARY) {
                            Spacer(Modifier.width(10.dp))
                            Surface(
                                color = MaterialTheme.colorScheme.surfaceVariant,
                                shape = RoundedCornerShape(6.dp)
                            ) {
                                Text(
                                    "FEX · DXVK · ARM64",
                                    modifier = Modifier.padding(horizontal = 8.dp, vertical = 3.dp),
                                    fontSize = 11.sp,
                                    color = MaterialTheme.colorScheme.primary
                                )
                            }
                        }
                    }
                },
                actions = {
                    if (activeTab == UrnTab.LIBRARY) {
                        IconButton(onClick = { refreshUrnGamesFolder(showStatus = true) }) {
                            Icon(Icons.Default.Refresh, contentDescription = "Refresh Library")
                        }
                        IconButton(onClick = { showPathDialog = true }) {
                            Icon(Icons.Default.FolderOpen, contentDescription = "Add by Path")
                        }
                    }
                },
                colors = TopAppBarDefaults.topAppBarColors(
                    containerColor = MaterialTheme.colorScheme.background
                )
            )
        },
        bottomBar = {
            NavigationBar(
                containerColor = MaterialTheme.colorScheme.surface,
                tonalElevation = 0.dp
            ) {
                NavigationBarItem(
                    selected = activeTab == UrnTab.LIBRARY,
                    onClick = { activeTab = UrnTab.LIBRARY },
                    icon = { Icon(Icons.Default.VideogameAsset, contentDescription = "Library") },
                    label = { Text("Library") }
                )
                NavigationBarItem(
                    selected = activeTab == UrnTab.SETTINGS,
                    onClick = { activeTab = UrnTab.SETTINGS },
                    icon = { Icon(Icons.Default.Settings, contentDescription = "Settings") },
                    label = { Text("Settings") }
                )
            }
        },
        floatingActionButton = {
            if (activeTab == UrnTab.LIBRARY) {
                ExtendedFloatingActionButton(
                    onClick = { folderPicker.launch(null) },
                    containerColor = MaterialTheme.colorScheme.primary,
                    contentColor = MaterialTheme.colorScheme.onPrimary,
                    icon = { Icon(Icons.Default.Add, contentDescription = "Add Game") },
                    text = { Text("Add Game", fontWeight = FontWeight.SemiBold) }
                )
            }
        }
    ) { padding ->
        when (activeTab) {
            UrnTab.LIBRARY -> {
                LibraryPage(
                    modifier = Modifier.fillMaxSize().padding(padding),
                    games = games,
                    hasAllFiles = hasAllFiles,
                    statusMessage = statusMessage,
                    onDismissStatus = { statusMessage = null },
                    onGrantStorage = {
                        val intent = Intent(
                            Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION,
                            Uri.parse("package:${context.packageName}")
                        )
                        permLauncher.launch(intent)
                    },
                    onPlay = { game ->
                        val intent = Intent(context, UrnGameActivity::class.java).apply {
                            putExtra(UrnGameActivity.EXTRA_GAME_DIR, game.folderPath)
                            putExtra(UrnGameActivity.EXTRA_SAVE_ROOT, GameLibraryStore.saveRoot(context).absolutePath)
                            putExtra(UrnGameActivity.EXTRA_SAVE_ID, game.saveDirName())
                        }
                        context.startActivity(intent)
                    },
                    onLogs = { game ->
                        logDialogTitle = game.productName
                        logDialogText = GameLibraryStore.readLatestLog(context, game)
                    },
                    onDelete = { game ->
                        val updated = games.filterNot { it.id == game.id }
                        games = updated
                        GameLibraryStore.save(context, updated)
                    }
                )
            }

            UrnTab.SETTINGS -> {
                SettingsPage(
                    modifier = Modifier.fillMaxSize().padding(padding),
                    settings = settings,
                    hasAllFiles = hasAllFiles,
                    gamesRootPath = GameLibraryStore.gamesRoot().absolutePath,
                    fontStats = fontStats,
                    fontBusy = fontBusy,
                    fontStatusNote = fontStatusNote,
                    onSettingsChanged = { updateSettings(it) },
                    onDownloadFonts = {
                        if (!fontBusy) {
                            fontBusy = true
                            fontStatusNote = "Downloading metric-compatible core fonts..."
                            scope.launch {
                                val res = withContext(Dispatchers.IO) { UrnFontPreloader.downloadNow(context) }
                                fontStats = withContext(Dispatchers.IO) { UrnFontPreloader.stats(context) }
                                fontBusy = false
                                fontStatusNote = res.fold(
                                    onSuccess = { st -> "Ready: ${st.corePresent}/${st.coreTotal} core fonts cached" },
                                    onFailure = { err -> "Download failed: ${err.message}" }
                                )
                            }
                        }
                    },
                    onImportFont = { fontPicker.launch(arrayOf("*/*")) },
                    onClearFonts = {
                        scope.launch {
                            withContext(Dispatchers.IO) { UrnFontPreloader.clearAll(context) }
                            fontStats = withContext(Dispatchers.IO) { UrnFontPreloader.stats(context) }
                            fontStatusNote = "Cleared cached fonts (will fall back to Android system fonts)"
                        }
                    },
                    onRefreshLibrary = {
                        refreshUrnGamesFolder(showStatus = true)
                        activeTab = UrnTab.LIBRARY
                    },
                    onAddByPath = { showPathDialog = true },
                    onGrantStorage = {
                        val intent = Intent(
                            Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION,
                            Uri.parse("package:${context.packageName}")
                        )
                        permLauncher.launch(intent)
                    },
                    onViewCrashLog = {
                        logDialogTitle = "Latest Crash Log"
                        logDialogText = GameLibraryStore.readLatestCrashAcrossAll(context)
                    },
                    onRunSelfTest = {
                        logDialogTitle = "FEX / ABI Self-Test"
                        logDialogText = UrnNative.nativeRunSelfTest()
                    }
                )
            }
        }
    }

    if (showPathDialog) {
        AlertDialog(
            onDismissRequest = { showPathDialog = false },
            title = { Text("Add Game Folder Path") },
            text = {
                Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
                    Text(
                        "Enter the full path to a Windows game folder containing the game executable.",
                        fontSize = 13.sp,
                        color = MaterialTheme.colorScheme.onSurfaceVariant
                    )
                    OutlinedTextField(
                        value = manualPath,
                        onValueChange = { manualPath = it },
                        label = { Text("Folder Path") },
                        singleLine = true,
                        modifier = Modifier.fillMaxWidth()
                    )
                }
            },
            confirmButton = {
                TextButton(onClick = {
                    showPathDialog = false
                    addGameByPath(manualPath)
                }) { Text("Scan & Add") }
            },
            dismissButton = {
                TextButton(onClick = { showPathDialog = false }) { Text("Cancel") }
            }
        )
    }

    if (logDialogTitle != null) {
        AlertDialog(
            onDismissRequest = { logDialogTitle = null },
            title = { Text("Logs · $logDialogTitle", maxLines = 1, overflow = TextOverflow.Ellipsis) },
            text = {
                Surface(
                    color = Color(0xFF0B0D12),
                    shape = RoundedCornerShape(10.dp),
                    modifier = Modifier.fillMaxWidth()
                ) {
                    Text(
                        logDialogText,
                        fontFamily = FontFamily.Monospace,
                        fontSize = 11.sp,
                        lineHeight = 15.sp,
                        modifier = Modifier
                            .padding(12.dp)
                            .heightIn(max = 420.dp)
                            .verticalScroll(rememberScrollState())
                    )
                }
            },
            dismissButton = {
                TextButton(onClick = {
                    val cm = context.getSystemService(Context.CLIPBOARD_SERVICE) as? ClipboardManager
                    cm?.setPrimaryClip(ClipData.newPlainText("Urn Log", logDialogText))
                    statusMessage = "Copied log to clipboard"
                }) {
                    Icon(Icons.Default.ContentCopy, contentDescription = null, modifier = Modifier.size(16.dp))
                    Spacer(Modifier.width(6.dp))
                    Text("Copy")
                }
            },
            confirmButton = {
                TextButton(onClick = { logDialogTitle = null }) { Text("Close") }
            }
        )
    }
}

@Composable
private fun LibraryPage(
    modifier: Modifier,
    games: List<GameEntry>,
    hasAllFiles: Boolean,
    statusMessage: String?,
    onDismissStatus: () -> Unit,
    onGrantStorage: () -> Unit,
    onPlay: (GameEntry) -> Unit,
    onLogs: (GameEntry) -> Unit,
    onDelete: (GameEntry) -> Unit
) {
    Column(
        modifier = modifier.padding(horizontal = 20.dp, vertical = 8.dp),
        verticalArrangement = Arrangement.spacedBy(14.dp)
    ) {
        if (!hasAllFiles && Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            Card(
                colors = CardDefaults.cardColors(containerColor = Color(0xFF2B2112)),
                shape = RoundedCornerShape(14.dp),
                modifier = Modifier.fillMaxWidth()
            ) {
                Row(
                    modifier = Modifier.padding(16.dp),
                    verticalAlignment = Alignment.CenterVertically
                ) {
                    Column(Modifier.weight(1f), verticalArrangement = Arrangement.spacedBy(4.dp)) {
                        Text("All Files Access Needed", fontWeight = FontWeight.SemiBold, color = Color(0xFFF6C667))
                        Text(
                            "Grant storage access so Urn can load unmodified Windows game folders directly.",
                            fontSize = 12.sp,
                            color = Color(0xFFD6C7A9)
                        )
                    }
                    Spacer(Modifier.width(12.dp))
                    Button(onClick = onGrantStorage) { Text("Grant") }
                }
            }
        }

        statusMessage?.let { msg ->
            Surface(
                color = MaterialTheme.colorScheme.surfaceVariant,
                shape = RoundedCornerShape(10.dp),
                modifier = Modifier.fillMaxWidth()
            ) {
                Row(
                    modifier = Modifier.padding(horizontal = 14.dp, vertical = 10.dp),
                    verticalAlignment = Alignment.CenterVertically
                ) {
                    Text(msg, fontSize = 13.sp, modifier = Modifier.weight(1f))
                    TextButton(onClick = onDismissStatus, contentPadding = PaddingValues(horizontal = 8.dp)) {
                        Text("OK", fontSize = 12.sp)
                    }
                }
            }
        }

        if (games.isEmpty()) {
            Box(modifier = Modifier.fillMaxSize(), contentAlignment = Alignment.Center) {
                Column(
                    horizontalAlignment = Alignment.CenterHorizontally,
                    modifier = Modifier.padding(horizontal = 24.dp)
                ) {
                    Icon(
                        Icons.Default.VideogameAsset,
                        contentDescription = null,
                        modifier = Modifier.size(64.dp),
                        tint = MaterialTheme.colorScheme.onSurfaceVariant
                    )
                    Spacer(Modifier.height(14.dp))
                    Text("No games added yet", fontSize = 18.sp, fontWeight = FontWeight.Medium)
                    Spacer(Modifier.height(8.dp))
                    Text(
                        "Drop Windows game folders into /sdcard/UrnGames and tap Refresh, or tap \"Add Game\".",
                        fontSize = 13.sp,
                        color = MaterialTheme.colorScheme.onSurfaceVariant
                    )
                }
            }
        } else {
            LazyVerticalGrid(
                columns = GridCells.Adaptive(minSize = 175.dp),
                horizontalArrangement = Arrangement.spacedBy(14.dp),
                verticalArrangement = Arrangement.spacedBy(14.dp),
                contentPadding = PaddingValues(top = 4.dp, bottom = 96.dp)
            ) {
                items(games, key = { it.id }) { game ->
                    GameCard(
                        game = game,
                        onPlay = { onPlay(game) },
                        onLogs = { onLogs(game) },
                        onDelete = { onDelete(game) }
                    )
                }
            }
        }
    }
}

@Composable
private fun SettingsPage(
    modifier: Modifier,
    settings: UrnSettings,
    hasAllFiles: Boolean,
    gamesRootPath: String,
    fontStats: FontCacheStats,
    fontBusy: Boolean,
    fontStatusNote: String?,
    onSettingsChanged: (UrnSettings) -> Unit,
    onDownloadFonts: () -> Unit,
    onImportFont: () -> Unit,
    onClearFonts: () -> Unit,
    onRefreshLibrary: () -> Unit,
    onAddByPath: () -> Unit,
    onGrantStorage: () -> Unit,
    onViewCrashLog: () -> Unit,
    onRunSelfTest: () -> Unit
) {
    LazyColumn(
        modifier = modifier,
        contentPadding = PaddingValues(horizontal = 20.dp, vertical = 14.dp),
        verticalArrangement = Arrangement.spacedBy(20.dp)
    ) {
        // 1. Graphics & Display
        item(key = "gfx") {
            SettingsSectionCard(title = "Graphics & Display") {
                SegmentedSettingRow(
                    title = "D3D9 Renderer",
                    subtitle = "Auto selects GLES 3.0 on Mali GPUs and DXVK (Vulkan) on Adreno",
                    options = listOf("auto" to "Auto", "dxvk" to "DXVK", "gles3" to "GLES 3.0"),
                    selectedKey = settings.d3d9Backend,
                    onSelect = { onSettingsChanged(settings.copy(d3d9Backend = it)) }
                )
                HorizontalDivider(color = MaterialTheme.colorScheme.outline.copy(alpha = 0.35f))
                SegmentedSettingRow(
                    title = "Virtual Resolution",
                    subtitle = "720p cuts software-rendered pixel load by 2.25× vs 1080p",
                    options = listOf(720 to "720p", 900 to "900p", 1080 to "1080p", 0 to "Native"),
                    selectedKey = settings.renderHeight,
                    onSelect = { onSettingsChanged(settings.copy(renderHeight = it)) }
                )
                HorizontalDivider(color = MaterialTheme.colorScheme.outline.copy(alpha = 0.35f))
                SegmentedSettingRow(
                    title = "Target FPS",
                    subtitle = "Frame rate cap enforced by the frame pacer",
                    options = listOf(30 to "30", 60 to "60", 120 to "120", 0 to "Max"),
                    selectedKey = settings.targetFps,
                    onSelect = { onSettingsChanged(settings.copy(targetFps = it)) }
                )
                HorizontalDivider(color = MaterialTheme.colorScheme.outline.copy(alpha = 0.35f))
                SwitchSettingRow(
                    title = "Keep 16:9 Aspect Ratio",
                    subtitle = "Letterbox ultrawide phone displays instead of stretching",
                    checked = settings.keepAspectRatio,
                    onCheckedChange = { onSettingsChanged(settings.copy(keepAspectRatio = it)) }
                )
            }
        }

        // 2. Audio
        item(key = "perf") {
            SettingsSectionCard(title = "Audio") {
                SwitchSettingRow(
                    title = "Mute Audio",
                    subtitle = "Use dummy SDL audio driver (zero audio mixer overhead)",
                    checked = settings.muteAudio,
                    onCheckedChange = { onSettingsChanged(settings.copy(muteAudio = it)) }
                )
            }
        }

        // 2.5 Fonts
        item(key = "fonts") {
            val mbStr = String.format("%.1f MB", fontStats.totalBytes / (1024.0 * 1024.0))
            val customStr = if (fontStats.customCount > 0) " · +${fontStats.customCount} custom" else ""
            val summary = if (fontBusy || fontStats.downloading) {
                "Downloading core fonts..."
            } else {
                "${fontStats.corePresent}/${fontStats.coreTotal} core fonts cached ($mbStr$customStr)"
            }
            SettingsSectionCard(title = "Fonts") {
                Column(verticalArrangement = Arrangement.spacedBy(2.dp)) {
                    Text("Windows Core Replacement Fonts", fontSize = 15.sp, fontWeight = FontWeight.Medium)
                    Text(
                        summary,
                        fontSize = 12.sp,
                        color = if (fontStats.corePresent >= fontStats.coreTotal) MaterialTheme.colorScheme.primary
                                else MaterialTheme.colorScheme.onSurfaceVariant
                    )
                    Text(
                        "Matches Linux/Windows metrics (DejaVu, Arimo/Arial, Tinos/Times, Cousine/Courier, Carlito/Calibri) or import custom .ttf/.ttc fonts.",
                        fontSize = 11.sp,
                        color = MaterialTheme.colorScheme.onSurfaceVariant
                    )
                    if (!fontStatusNote.isNullOrBlank()) {
                        Text(
                            fontStatusNote,
                            fontSize = 12.sp,
                            color = MaterialTheme.colorScheme.secondary,
                            modifier = Modifier.padding(top = 4.dp)
                        )
                    }
                }
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(10.dp)
                ) {
                    Button(
                        onClick = onDownloadFonts,
                        enabled = !fontBusy,
                        modifier = Modifier.weight(1f),
                        contentPadding = PaddingValues(vertical = 10.dp)
                    ) {
                        Text(
                            if (fontStats.corePresent >= fontStats.coreTotal) "Verify" else "Download",
                            fontSize = 13.sp
                        )
                    }
                    OutlinedButton(
                        onClick = onImportFont,
                        enabled = !fontBusy,
                        modifier = Modifier.weight(1f),
                        contentPadding = PaddingValues(vertical = 10.dp)
                    ) {
                        Text("Import .ttf", fontSize = 13.sp)
                    }
                    OutlinedButton(
                        onClick = onClearFonts,
                        enabled = !fontBusy && (fontStats.corePresent > 0 || fontStats.customCount > 0),
                        contentPadding = PaddingValues(horizontal = 14.dp, vertical = 10.dp)
                    ) {
                        Text("Clear", fontSize = 13.sp)
                    }
                }
            }
        }

        // 3. Diagnostics & Profiling
        item(key = "diag") {
            SettingsSectionCard(title = "Diagnostics & Profiling") {
                SwitchSettingRow(
                    title = "Deep CPU / API Profiler",
                    subtitle = "Track JIT vs Host API time and top hotspots in HUD & logcat",
                    checked = settings.deepProfile,
                    onCheckedChange = { onSettingsChanged(settings.copy(deepProfile = it)) }
                )
                HorizontalDivider(color = MaterialTheme.colorScheme.outline.copy(alpha = 0.35f))
                SwitchSettingRow(
                    title = "Memory Leak Diagnostics",
                    subtitle = "Log RSS, Anon, GPU/Dev VMAs, Guest VM/Heap, COM & Sync counts to UrnMem & urn_mem.txt",
                    checked = settings.memDebug,
                    onCheckedChange = { onSettingsChanged(settings.copy(memDebug = it)) }
                )
                HorizontalDivider(color = MaterialTheme.colorScheme.outline.copy(alpha = 0.35f))
                SwitchSettingRow(
                    title = "DXVK Vulkan HUD",
                    subtitle = "Overlay Vulkan driver info and live DXVK FPS",
                    checked = settings.dxvkHud,
                    onCheckedChange = { onSettingsChanged(settings.copy(dxvkHud = it)) }
                )
                HorizontalDivider(color = MaterialTheme.colorScheme.outline.copy(alpha = 0.35f))
                SwitchSettingRow(
                    title = "Verbose Trace Logs",
                    subtitle = "Record full Win32/VFS API traces to urn_latest.log",
                    checked = settings.traceLogs,
                    onCheckedChange = { onSettingsChanged(settings.copy(traceLogs = it)) }
                )
                HorizontalDivider(color = MaterialTheme.colorScheme.outline.copy(alpha = 0.35f))
                Row(
                    modifier = Modifier.fillMaxWidth().padding(top = 4.dp),
                    horizontalArrangement = Arrangement.spacedBy(12.dp)
                ) {
                    OutlinedButton(
                        onClick = onViewCrashLog,
                        modifier = Modifier.weight(1f),
                        contentPadding = PaddingValues(vertical = 12.dp)
                    ) {
                        Icon(Icons.Default.BugReport, contentDescription = null, modifier = Modifier.size(18.dp))
                        Spacer(Modifier.width(6.dp))
                        Text("Crash Logs", fontSize = 13.sp)
                    }
                    OutlinedButton(
                        onClick = onRunSelfTest,
                        modifier = Modifier.weight(1f),
                        contentPadding = PaddingValues(vertical = 12.dp)
                    ) {
                        Icon(Icons.Default.Speed, contentDescription = null, modifier = Modifier.size(18.dp))
                        Spacer(Modifier.width(6.dp))
                        Text("Self-Test", fontSize = 13.sp)
                    }
                }
            }
        }

        // 4. Storage & Library
        item(key = "storage") {
            SettingsSectionCard(title = "Storage & Library") {
                Column(verticalArrangement = Arrangement.spacedBy(4.dp)) {
                    Text("Default Games Folder", fontSize = 14.sp, fontWeight = FontWeight.Medium)
                    Text(
                        gamesRootPath,
                        fontSize = 12.sp,
                        fontFamily = FontFamily.Monospace,
                        color = MaterialTheme.colorScheme.onSurfaceVariant
                    )
                }
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(12.dp)
                ) {
                    OutlinedButton(
                        onClick = onRefreshLibrary,
                        modifier = Modifier.weight(1f),
                        contentPadding = PaddingValues(vertical = 12.dp)
                    ) {
                        Icon(Icons.Default.Refresh, contentDescription = null, modifier = Modifier.size(18.dp))
                        Spacer(Modifier.width(6.dp))
                        Text("Rescan", fontSize = 13.sp)
                    }
                    OutlinedButton(
                        onClick = onAddByPath,
                        modifier = Modifier.weight(1f),
                        contentPadding = PaddingValues(vertical = 12.dp)
                    ) {
                        Icon(Icons.Default.FolderOpen, contentDescription = null, modifier = Modifier.size(18.dp))
                        Spacer(Modifier.width(6.dp))
                        Text("Add Path", fontSize = 13.sp)
                    }
                }
                if (!hasAllFiles && Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                    Button(
                        onClick = onGrantStorage,
                        modifier = Modifier.fillMaxWidth()
                    ) {
                        Text("Grant All Files Storage Access")
                    }
                }
            }
        }
    }
}

@Composable
private fun SettingsSectionCard(
    title: String,
    content: @Composable ColumnScope.() -> Unit
) {
    Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
        Text(
            title.uppercase(),
            fontSize = 12.sp,
            fontWeight = FontWeight.Bold,
            letterSpacing = 0.8.sp,
            color = MaterialTheme.colorScheme.primary,
            modifier = Modifier.padding(start = 4.dp)
        )
        Card(
            colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.surface),
            shape = RoundedCornerShape(16.dp),
            modifier = Modifier.fillMaxWidth()
        ) {
            Column(
                modifier = Modifier.padding(horizontal = 18.dp, vertical = 16.dp),
                verticalArrangement = Arrangement.spacedBy(14.dp),
                content = content
            )
        }
    }
}

@Composable
private fun <T> SegmentedSettingRow(
    title: String,
    subtitle: String,
    options: List<Pair<T, String>>,
    selectedKey: T,
    onSelect: (T) -> Unit
) {
    val pillShape = RoundedCornerShape(10.dp)
    val selectedColor = MaterialTheme.colorScheme.primary
    val onSelectedColor = MaterialTheme.colorScheme.onPrimary
    val trackColor = MaterialTheme.colorScheme.surfaceVariant
    val textColor = MaterialTheme.colorScheme.onSurface

    Column(verticalArrangement = Arrangement.spacedBy(10.dp)) {
        Column(verticalArrangement = Arrangement.spacedBy(2.dp)) {
            Text(title, fontSize = 15.sp, fontWeight = FontWeight.Medium)
            Text(subtitle, fontSize = 12.sp, color = MaterialTheme.colorScheme.onSurfaceVariant)
        }
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .clip(pillShape)
                .background(trackColor)
                .border(1.dp, MaterialTheme.colorScheme.outline.copy(alpha = 0.5f), pillShape)
                .padding(3.dp),
            horizontalArrangement = Arrangement.spacedBy(3.dp)
        ) {
            options.forEach { (key, label) ->
                val isSel = selectedKey == key
                Box(
                    modifier = Modifier
                        .weight(1f)
                        .clip(RoundedCornerShape(8.dp))
                        .background(if (isSel) selectedColor else Color.Transparent)
                        .clickable { onSelect(key) }
                        .padding(vertical = 9.dp),
                    contentAlignment = Alignment.Center
                ) {
                    Text(
                        text = label,
                        fontSize = 12.sp,
                        fontWeight = if (isSel) FontWeight.Bold else FontWeight.Medium,
                        color = if (isSel) onSelectedColor else textColor,
                        maxLines = 1
                    )
                }
            }
        }
    }
}

@Composable
private fun SwitchSettingRow(
    title: String,
    subtitle: String,
    checked: Boolean,
    onCheckedChange: (Boolean) -> Unit
) {
    Row(
        modifier = Modifier.fillMaxWidth(),
        verticalAlignment = Alignment.CenterVertically
    ) {
        Column(
            modifier = Modifier.weight(1f).padding(end = 16.dp),
            verticalArrangement = Arrangement.spacedBy(2.dp)
        ) {
            Text(title, fontSize = 15.sp, fontWeight = FontWeight.Medium)
            Text(subtitle, fontSize = 12.sp, color = MaterialTheme.colorScheme.onSurfaceVariant)
        }
        Switch(checked = checked, onCheckedChange = onCheckedChange)
    }
}

@Composable
private fun GameCard(
    game: GameEntry,
    onPlay: () -> Unit,
    onLogs: () -> Unit,
    onDelete: () -> Unit
) {
    val bmp by produceState<ImageBitmap?>(initialValue = game.iconPath?.let { iconBitmapCache[it] }, game.iconPath) {
        val path = game.iconPath ?: return@produceState
        val cached = iconBitmapCache[path]
        if (cached != null) {
            value = cached
            return@produceState
        }
        val decoded = withContext(Dispatchers.IO) {
            try { BitmapFactory.decodeFile(path)?.asImageBitmap() } catch (_: Throwable) { null }
        }
        if (decoded != null) {
            iconBitmapCache[path] = decoded
            value = decoded
        }
    }
    Card(
        colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.surface),
        shape = RoundedCornerShape(16.dp)
    ) {
        Column(modifier = Modifier.padding(14.dp)) {
            Box(
                modifier = Modifier
                    .fillMaxWidth()
                    .height(108.dp)
                    .clip(RoundedCornerShape(12.dp))
                    .background(MaterialTheme.colorScheme.surfaceVariant),
                contentAlignment = Alignment.Center
            ) {
                val iconBmp = bmp
                if (iconBmp != null) {
                    Image(
                        bitmap = iconBmp,
                        contentDescription = game.productName,
                        contentScale = ContentScale.Fit,
                        modifier = Modifier.size(72.dp)
                    )
                } else {
                    Icon(
                        Icons.Default.VideogameAsset,
                        contentDescription = null,
                        modifier = Modifier.size(44.dp),
                        tint = MaterialTheme.colorScheme.primary
                    )
                }
            }
            Spacer(Modifier.height(12.dp))
            Text(
                game.productName,
                fontWeight = FontWeight.SemiBold,
                fontSize = 15.sp,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis
            )
            Spacer(Modifier.height(2.dp))
            Text(
                "${game.engine} · ${game.arch}",
                fontSize = 11.sp,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis
            )
            Spacer(Modifier.height(12.dp))
            Row(
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(4.dp)
            ) {
                Button(
                    onClick = onPlay,
                    modifier = Modifier.weight(1f),
                    contentPadding = PaddingValues(horizontal = 12.dp, vertical = 8.dp)
                ) {
                    Icon(Icons.Default.PlayArrow, contentDescription = null, modifier = Modifier.size(18.dp))
                    Spacer(Modifier.width(4.dp))
                    Text("Play", fontSize = 13.sp, fontWeight = FontWeight.SemiBold)
                }
                IconButton(onClick = onLogs, modifier = Modifier.size(36.dp)) {
                    Icon(Icons.Default.Terminal, contentDescription = "Logs", modifier = Modifier.size(18.dp))
                }
                IconButton(onClick = onDelete, modifier = Modifier.size(36.dp)) {
                    Icon(Icons.Default.Delete, contentDescription = "Remove", modifier = Modifier.size(18.dp))
                }
            }
        }
    }
}
