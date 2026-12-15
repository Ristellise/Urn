package moe.shinon71.urn

import android.content.Intent
import android.graphics.BitmapFactory
import android.net.Uri
import android.os.Build
import android.os.Bundle
import android.os.Environment
import android.provider.DocumentsContract
import android.provider.Settings
import androidx.activity.ComponentActivity
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.compose.setContent
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.Image
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.*
import androidx.compose.foundation.lazy.grid.GridCells
import androidx.compose.foundation.lazy.grid.LazyVerticalGrid
import androidx.compose.foundation.lazy.grid.items
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.Add
import androidx.compose.material.icons.filled.BugReport
import androidx.compose.material.icons.filled.Delete
import androidx.compose.material.icons.filled.FolderOpen
import androidx.compose.material.icons.filled.PlayArrow
import androidx.compose.material.icons.filled.Refresh
import androidx.compose.material.icons.filled.Settings
import androidx.compose.material.icons.filled.Terminal
import androidx.compose.material.icons.filled.VideogameAsset
import androidx.compose.material3.*
import androidx.compose.runtime.*
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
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
        UrnNative.ensureLoaded()
        setContent {
            UrnTheme {
                UrnLibraryScreen()
            }
        }
    }
}

@Composable
private fun UrnTheme(content: @Composable () -> Unit) {
    val colors = darkColorScheme(
        primary = Color(0xFFE09F3E),
        onPrimary = Color(0xFF1A1205),
        secondary = Color(0xFF8AB4F8),
        background = Color(0xFF0F1116),
        surface = Color(0xFF171A22),
        surfaceVariant = Color(0xFF212633),
        onBackground = Color(0xFFECEFF4),
        onSurface = Color(0xFFECEFF4),
        onSurfaceVariant = Color(0xFF9BA4B5)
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
private fun UrnLibraryScreen() {
    val context = LocalContext.current
    var games by remember { mutableStateOf(GameLibraryStore.load(context)) }
    var hasAllFiles by remember { mutableStateOf(GameLibraryStore.hasAllFilesAccess()) }
    var statusMessage by remember { mutableStateOf<String?>(null) }
    var showPathDialog by remember { mutableStateOf(false) }
    var showSettingsDialog by remember { mutableStateOf(false) }
    var settings by remember { mutableStateOf(SettingsStore.load(context)) }
    var manualPath by remember { mutableStateOf("${GameLibraryStore.gamesRoot().absolutePath}/") }
    var logDialogTitle by remember { mutableStateOf<String?>(null) }
    var logDialogText by remember { mutableStateOf("") }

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
            iconPath = if (json.optBoolean("hasIcon", false) && iconFile.isFile) iconFile.absolutePath else null
        )
    }

    fun refreshUrnGamesFolder(showStatus: Boolean = true) {
        if (!GameLibraryStore.hasAllFilesAccess()) return
        val root = GameLibraryStore.gamesRoot()
        if (!root.exists()) root.mkdirs()
        val discovered = mutableListOf<GameEntry>()
        root.listFiles()?.sortedBy { it.name.lowercase() }?.forEach { sub ->
            if (sub.isDirectory && !sub.name.startsWith("_") && !sub.name.startsWith(".")) {
                scanFolderToEntry(sub.absolutePath)?.let { discovered.add(it) }
            }
        }
        // Keep still-existing manual entries outside UrnGames, deduplicating by folderPath
        val existingManual = games.filter { e ->
            File(e.folderPath).isDirectory && discovered.none { it.folderPath == e.folderPath }
        }
        val merged = discovered + existingManual
        games = merged
        GameLibraryStore.save(context, merged)
        if (showStatus) {
            statusMessage = "Scanned ${root.absolutePath} · found ${discovered.size} game(s)"
        }
    }

    LaunchedEffect(hasAllFiles) {
        if (hasAllFiles) refreshUrnGamesFolder(showStatus = false)
    }

    fun addGameByPath(folderPath: String) {
        val clean = folderPath.trimEnd('/')
        if (!File(clean).isDirectory) {
            statusMessage = "Folder not accessible: $clean"
            return
        }
        val entry = scanFolderToEntry(clean)
        if (entry == null) {
            statusMessage = "No Windows game executable found in: $clean"
            return
        }
        val updated = listOf(entry) + games.filterNot { it.folderPath == entry.folderPath }
        games = updated
        GameLibraryStore.save(context, updated)
        statusMessage = "Added ${entry.productName} (${entry.engine} · ${entry.arch})"
    }

    val folderPicker = rememberLauncherForActivityResult(ActivityResultContracts.OpenDocumentTree()) { uri ->
        if (uri != null) {
            val path = treeUriToFilesystemPath(uri)
            if (path != null) addGameByPath(path)
            else statusMessage = "Could not resolve path for $uri"
        }
    }

    val permLauncher = rememberLauncherForActivityResult(ActivityResultContracts.StartActivityForResult()) {
        hasAllFiles = Build.VERSION.SDK_INT < Build.VERSION_CODES.R || Environment.isExternalStorageManager()
    }

    Scaffold(
        topBar = {
            TopAppBar(
                title = {
                    Row(verticalAlignment = Alignment.CenterVertically) {
                        Text("Urn", fontWeight = FontWeight.Bold, fontSize = 22.sp)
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
                },
                actions = {
                    IconButton(onClick = { refreshUrnGamesFolder(showStatus = true) }) {
                        Icon(Icons.Default.Refresh, contentDescription = "Refresh UrnGames")
                    }
                    IconButton(onClick = {
                        logDialogTitle = "Latest Crash Log"
                        logDialogText = GameLibraryStore.readLatestCrashAcrossAll(context)
                    }) {
                        Icon(Icons.Default.BugReport, contentDescription = "Crash Logs")
                    }
                    IconButton(onClick = { showPathDialog = true }) {
                        Icon(Icons.Default.FolderOpen, contentDescription = "Add by path")
                    }
                    IconButton(onClick = { showSettingsDialog = true }) {
                        Icon(Icons.Default.Settings, contentDescription = "Settings")
                    }
                },
                colors = TopAppBarDefaults.topAppBarColors(
                    containerColor = MaterialTheme.colorScheme.background
                )
            )
        },
        floatingActionButton = {
            ExtendedFloatingActionButton(
                onClick = { folderPicker.launch(null) },
                icon = { Icon(Icons.Default.Add, contentDescription = "Add Game") },
                text = { Text("Add Game") }
            )
        }
    ) { padding ->
        Column(
            modifier = Modifier
                .fillMaxSize()
                .padding(padding)
                .padding(horizontal = 16.dp)
        ) {
            if (!hasAllFiles && Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                Card(
                    colors = CardDefaults.cardColors(containerColor = Color(0xFF2B2112)),
                    modifier = Modifier.fillMaxWidth().padding(bottom = 12.dp)
                ) {
                    Row(
                        modifier = Modifier.padding(14.dp),
                        verticalAlignment = Alignment.CenterVertically
                    ) {
                        Column(Modifier.weight(1f)) {
                            Text("All Files Access Needed", fontWeight = FontWeight.SemiBold, color = Color(0xFFF6C667))
                            Text(
                                "Grant storage access so Urn can load unmodified Windows game folders directly.",
                                fontSize = 12.sp,
                                color = Color(0xFFD6C7A9)
                            )
                        }
                        Spacer(Modifier.width(12.dp))
                        Button(onClick = {
                            val intent = Intent(
                                Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION,
                                Uri.parse("package:${context.packageName}")
                            )
                            permLauncher.launch(intent)
                        }) {
                            Text("Grant")
                        }
                    }
                }
            }

            statusMessage?.let { msg ->
                Surface(
                    color = MaterialTheme.colorScheme.surfaceVariant,
                    shape = RoundedCornerShape(8.dp),
                    modifier = Modifier.fillMaxWidth().padding(bottom = 12.dp)
                ) {
                    Text(msg, modifier = Modifier.padding(12.dp), fontSize = 13.sp)
                }
            }

            if (games.isEmpty()) {
                Box(modifier = Modifier.fillMaxSize(), contentAlignment = Alignment.Center) {
                    Column(horizontalAlignment = Alignment.CenterHorizontally) {
                        Icon(
                            Icons.Default.VideogameAsset,
                            contentDescription = null,
                            modifier = Modifier.size(64.dp),
                            tint = MaterialTheme.colorScheme.onSurfaceVariant
                        )
                        Spacer(Modifier.height(12.dp))
                        Text("No games added yet", fontSize = 18.sp, fontWeight = FontWeight.Medium)
                        Spacer(Modifier.height(6.dp))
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
                    horizontalArrangement = Arrangement.spacedBy(12.dp),
                    verticalArrangement = Arrangement.spacedBy(12.dp),
                    contentPadding = PaddingValues(bottom = 96.dp)
                ) {
                    items(games, key = { it.id }) { game ->
                        GameCard(
                            game = game,
                            onPlay = {
                                val intent = Intent(context, UrnGameActivity::class.java).apply {
                                    putExtra(UrnGameActivity.EXTRA_GAME_DIR, game.folderPath)
                                    putExtra(UrnGameActivity.EXTRA_SAVE_ROOT, GameLibraryStore.saveRoot(context).absolutePath)
                                }
                                context.startActivity(intent)
                            },
                            onLogs = {
                                logDialogTitle = game.productName
                                logDialogText = GameLibraryStore.readLatestLog(context, game)
                            },
                            onDelete = {
                                val updated = games.filterNot { it.id == game.id }
                                games = updated
                                GameLibraryStore.save(context, updated)
                            }
                        )
                    }
                }
            }
        }
    }

    if (showPathDialog) {
        AlertDialog(
            onDismissRequest = { showPathDialog = false },
            title = { Text("Add Game Folder Path") },
            text = {
                OutlinedTextField(
                    value = manualPath,
                    onValueChange = { manualPath = it },
                    label = { Text("Folder Path") },
                    singleLine = true,
                    modifier = Modifier.fillMaxWidth()
                )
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

    if (showSettingsDialog) {
        AlertDialog(
            onDismissRequest = { showSettingsDialog = false },
            title = { Text("Urn Settings") },
            text = {
                Column(
                    verticalArrangement = Arrangement.spacedBy(10.dp),
                    modifier = Modifier.verticalScroll(rememberScrollState())
                ) {
                    Text("Target FPS", fontWeight = FontWeight.Medium, fontSize = 13.sp)
                    Row(horizontalArrangement = Arrangement.spacedBy(6.dp)) {
                        listOf(30 to "30", 60 to "60", 120 to "120", 0 to "Max").forEach { (fps, label) ->
                            FilterChip(
                                selected = settings.targetFps == fps,
                                onClick = {
                                    settings = settings.copy(targetFps = fps)
                                    SettingsStore.save(context, settings)
                                },
                                label = { Text(label, fontSize = 12.sp) }
                            )
                        }
                    }
                    Text("Virtual Resolution", fontWeight = FontWeight.Medium, fontSize = 13.sp)
                    Row(horizontalArrangement = Arrangement.spacedBy(6.dp)) {
                        listOf(720 to "720p", 900 to "900p", 1080 to "1080p", 0 to "Native").forEach { (rh, label) ->
                            FilterChip(
                                selected = settings.renderHeight == rh,
                                onClick = {
                                    settings = settings.copy(renderHeight = rh)
                                    SettingsStore.save(context, settings)
                                },
                                label = { Text(label, fontSize = 12.sp) }
                            )
                        }
                    }
                    Text("D3D9 Renderer (Auto picks GLES 3.0 on Mali)", fontSize = 13.sp, color = MaterialTheme.colorScheme.onSurfaceVariant)
                    Row(horizontalArrangement = Arrangement.spacedBy(6.dp)) {
                        listOf("auto" to "Auto", "dxvk" to "DXVK", "gles3" to "GLES 3.0").forEach { (key, label) ->
                            FilterChip(
                                selected = settings.d3d9Backend == key,
                                onClick = {
                                    settings = settings.copy(d3d9Backend = key)
                                    SettingsStore.save(context, settings)
                                },
                                label = { Text(label, fontSize = 12.sp) }
                            )
                        }
                    }
                    Row(verticalAlignment = Alignment.CenterVertically) {
                        Column(Modifier.weight(1f)) {
                            Text("Precision Frame Pacer", fontSize = 14.sp)
                            Text("Hybrid sleep + yield/spin tail for flat frametimes (Special K style)", fontSize = 11.sp, color = MaterialTheme.colorScheme.onSurfaceVariant)
                        }
                        Switch(
                            checked = settings.spinPace,
                            onCheckedChange = {
                                settings = settings.copy(spinPace = it)
                                SettingsStore.save(context, settings)
                            }
                        )
                    }
                    Row(verticalAlignment = Alignment.CenterVertically) {
                        Column(Modifier.weight(1f)) {
                            Text("Deep CPU / API Profiler", fontSize = 14.sp)
                            Text("Show JIT vs Host API timing + top hotspots in HUD & urn_profile.txt", fontSize = 11.sp, color = MaterialTheme.colorScheme.onSurfaceVariant)
                        }
                        Switch(
                            checked = settings.deepProfile,
                            onCheckedChange = {
                                settings = settings.copy(deepProfile = it)
                                SettingsStore.save(context, settings)
                            }
                        )
                    }
                    Row(verticalAlignment = Alignment.CenterVertically) {
                        Column(Modifier.weight(1f)) {
                            Text("Keep 16:9 Aspect Ratio", fontSize = 14.sp)
                            Text("Letterbox widescreen phones instead of stretching", fontSize = 11.sp, color = MaterialTheme.colorScheme.onSurfaceVariant)
                        }
                        Switch(
                            checked = settings.keepAspectRatio,
                            onCheckedChange = {
                                settings = settings.copy(keepAspectRatio = it)
                                SettingsStore.save(context, settings)
                            }
                        )
                    }
                    Row(verticalAlignment = Alignment.CenterVertically) {
                        Column(Modifier.weight(1f)) {
                            Text("DXVK Vulkan HUD", fontSize = 14.sp)
                            Text("Show live FPS & Adreno GPU info", fontSize = 11.sp, color = MaterialTheme.colorScheme.onSurfaceVariant)
                        }
                        Switch(
                            checked = settings.dxvkHud,
                            onCheckedChange = {
                                settings = settings.copy(dxvkHud = it)
                                SettingsStore.save(context, settings)
                            }
                        )
                    }
                    Row(verticalAlignment = Alignment.CenterVertically) {
                        Column(Modifier.weight(1f)) {
                            Text("Verbose Trace Logs", fontSize = 14.sp)
                            Text("Write detailed VFS/API logs for debugging", fontSize = 11.sp, color = MaterialTheme.colorScheme.onSurfaceVariant)
                        }
                        Switch(
                            checked = settings.traceLogs,
                            onCheckedChange = {
                                settings = settings.copy(traceLogs = it)
                                SettingsStore.save(context, settings)
                            }
                        )
                    }
                    Row(verticalAlignment = Alignment.CenterVertically) {
                        Column(Modifier.weight(1f)) {
                            Text("Mute Audio", fontSize = 14.sp)
                            Text("Use dummy SDL audio driver", fontSize = 11.sp, color = MaterialTheme.colorScheme.onSurfaceVariant)
                        }
                        Switch(
                            checked = settings.muteAudio,
                            onCheckedChange = {
                                settings = settings.copy(muteAudio = it)
                                SettingsStore.save(context, settings)
                            }
                        )
                    }
                }
            },
            confirmButton = {
                TextButton(onClick = { showSettingsDialog = false }) { Text("Done") }
            }
        )
    }

    if (logDialogTitle != null) {
        AlertDialog(
            onDismissRequest = { logDialogTitle = null },
            title = { Text("Logs · $logDialogTitle") },
            text = {
                Text(
                    logDialogText,
                    fontFamily = FontFamily.Monospace,
                    fontSize = 11.sp,
                    modifier = Modifier.heightIn(max = 420.dp).verticalScroll(rememberScrollState())
                )
            },
            dismissButton = {
                TextButton(onClick = {
                    logDialogTitle = "FEX / ABI Self-Test"
                    logDialogText = UrnNative.nativeRunSelfTest()
                }) { Text("⚡ Run Self-Test") }
            },
            confirmButton = {
                TextButton(onClick = { logDialogTitle = null }) { Text("Close") }
            }
        )
    }
}

@Composable
private fun GameCard(
    game: GameEntry,
    onPlay: () -> Unit,
    onLogs: () -> Unit,
    onDelete: () -> Unit
) {
    val bmp = remember(game.iconPath) {
        game.iconPath?.let { p ->
            try { BitmapFactory.decodeFile(p) } catch (_: Throwable) { null }
        }
    }
    Card(
        colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.surface),
        shape = RoundedCornerShape(14.dp)
    ) {
        Column(modifier = Modifier.padding(12.dp)) {
            Box(
                modifier = Modifier
                    .fillMaxWidth()
                    .height(104.dp)
                    .clip(RoundedCornerShape(10.dp))
                    .background(MaterialTheme.colorScheme.surfaceVariant),
                contentAlignment = Alignment.Center
            ) {
                if (bmp != null) {
                    Image(
                        bitmap = bmp.asImageBitmap(),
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
            Spacer(Modifier.height(10.dp))
            Text(
                game.productName,
                fontWeight = FontWeight.SemiBold,
                fontSize = 15.sp,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis
            )
            Text(
                "${game.engine} · ${game.arch}",
                fontSize = 11.sp,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis
            )
            Spacer(Modifier.height(10.dp))
            Row(verticalAlignment = Alignment.CenterVertically) {
                Button(
                    onClick = onPlay,
                    modifier = Modifier.weight(1f),
                    contentPadding = PaddingValues(horizontal = 10.dp, vertical = 6.dp)
                ) {
                    Icon(Icons.Default.PlayArrow, contentDescription = null, modifier = Modifier.size(18.dp))
                    Spacer(Modifier.width(4.dp))
                    Text("Play", fontSize = 13.sp)
                }
                IconButton(onClick = onLogs, modifier = Modifier.size(34.dp)) {
                    Icon(Icons.Default.Terminal, contentDescription = "Logs", modifier = Modifier.size(18.dp))
                }
                IconButton(onClick = onDelete, modifier = Modifier.size(34.dp)) {
                    Icon(Icons.Default.Delete, contentDescription = "Remove", modifier = Modifier.size(18.dp))
                }
            }
        }
    }
}
