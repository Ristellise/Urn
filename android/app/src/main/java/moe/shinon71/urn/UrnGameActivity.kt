package moe.shinon71.urn

import android.app.AlertDialog
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.graphics.Color
import android.graphics.Typeface
import android.graphics.drawable.GradientDrawable
import android.os.BatteryManager
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.os.Process
import android.util.TypedValue
import android.view.Gravity
import android.view.View
import android.view.ViewGroup
import android.view.WindowInsets
import android.view.WindowInsetsController
import android.view.WindowManager
import android.widget.FrameLayout
import android.widget.LinearLayout
import android.widget.RelativeLayout
import android.widget.SeekBar
import android.widget.Switch
import android.widget.TextView
import moe.shinon71.urn.touch.*
import org.libsdl.app.SDLActivity
import java.io.File
import java.util.UUID

class UrnGameActivity : SDLActivity() {
    companion object {
        const val EXTRA_GAME_DIR = "urn_game_dir"
        const val EXTRA_SAVE_ROOT = "urn_save_root"
    }

    private var keepAspect16by9 = true
    private var deepProfileEnabled = false
    private var gameSaveDir: File? = null
    private lateinit var touchProfileFile: File
    private lateinit var touchProfile: TouchProfile
    private var touchOverlay: TouchOverlayView? = null
    private var pcKeyboard: PcKeyboardOverlayView? = null
    private var chevronBtn: TextView? = null
    private var editDoneBtn: TextView? = null
    private var perfHudView: TextView? = null
    private var perfTileBtn: TextView? = null
    private var perfHudVisible = true
    private val perfHandler = Handler(Looper.getMainLooper())
    private val perfPollRunnable = object : Runnable {
        override fun run() {
            val hud = perfHudView
            if (!perfHudVisible || hud == null || isFinishing || isDestroyed) return
            val tempC = readBatteryTempC()
            val text = UrnNative.nativeGetPerfStats(tempC)
            hud.text = text
            val isWarn = text.contains("SHADER COMPILE") || text.contains("ASSET IO") || text.contains("BOUND")
            hud.setTextColor(
                if (isWarn) Color.argb(245, 255, 224, 150)
                else Color.argb(235, 215, 245, 228)
            )
            perfHandler.postDelayed(this, 500L)
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        val gameDir = intent?.getStringExtra(EXTRA_GAME_DIR) ?: ""
        val saveRoot = intent?.getStringExtra(EXTRA_SAVE_ROOT)
            ?: GameLibraryStore.saveRoot(this).absolutePath
        val cfg = SettingsStore.load(this)
        keepAspect16by9 = cfg.keepAspectRatio
        deepProfileEnabled = cfg.deepProfile
        perfHudVisible = getSharedPreferences("urn_hud", Context.MODE_PRIVATE)
            .getBoolean("perf_hud_visible", true)

        val dm = resources.displayMetrics
        val landW = maxOf(dm.widthPixels, dm.heightPixels) / dm.density
        val landH = minOf(dm.widthPixels, dm.heightPixels) / dm.density
        val gameName = File(gameDir).name.ifBlank { "default" }
        gameSaveDir = File(saveRoot, gameName).apply { mkdirs() }
        touchProfileFile = File(gameSaveDir, "touch_layout.json")
        touchProfile = TouchDefaults.loadProfile(touchProfileFile, TouchPreset.DIRECT_VN, landW, landH)

        UrnNative.ensureLoaded()
        if (gameDir.isNotBlank()) {
            UrnNative.nativeSetLaunchConfig(
                gameDir, saveRoot,
                cfg.targetFps, cfg.renderHeight, cfg.traceLogs, cfg.dxvkHud, cfg.muteAudio, cfg.deepProfile, cfg.spinPace, cfg.d3d9Backend
            )
        }
        super.onCreate(savedInstanceState)

        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P) {
            window.attributes = window.attributes.apply {
                layoutInDisplayCutoutMode =
                    WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES
            }
        }
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            window.setDecorFitsSystemWindows(false)
        }

        mLayout?.setBackgroundColor(Color.BLACK)
        window.decorView.setBackgroundColor(Color.BLACK)

        installTouchAndChrome()
        window.decorView.post {
            applyImmersiveFullscreen()
            applySurfaceAspectRatio()
        }
        window.decorView.addOnLayoutChangeListener { _, _, _, _, _, _, _, _, _ ->
            applySurfaceAspectRatio()
        }
    }

    override fun onWindowFocusChanged(hasFocus: Boolean) {
        super.onWindowFocusChanged(hasFocus)
        if (hasFocus) {
            applyImmersiveFullscreen()
            applySurfaceAspectRatio()
        }
    }

    override fun onDestroy() {
        perfHandler.removeCallbacks(perfPollRunnable)
        touchOverlay?.releaseAllInputs()
        pcKeyboard?.releaseAll()
        super.onDestroy()
    }

    private fun applyImmersiveFullscreen() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            window.insetsController?.let { c ->
                c.hide(WindowInsets.Type.statusBars() or WindowInsets.Type.navigationBars())
                c.systemBarsBehavior = WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
            }
        }
    }

    private fun applySurfaceAspectRatio() {
        val surface = mSurface ?: return
        val parent = mLayout ?: return
        val pw = parent.width
        val ph = parent.height
        if (pw <= 0 || ph <= 0) return

        val (targetW, targetH) = if (keepAspect16by9) {
            val aspect = 16.0 / 9.0
            if (pw.toDouble() / ph.toDouble() > aspect) {
                Pair((ph * aspect).toInt(), ph)
            } else {
                Pair(pw, (pw / aspect).toInt())
            }
        } else {
            Pair(pw, ph)
        }

        val lp = surface.layoutParams
        if (lp is RelativeLayout.LayoutParams) {
            if (lp.width != targetW || lp.height != targetH) {
                lp.width = targetW
                lp.height = targetH
                lp.addRule(RelativeLayout.CENTER_IN_PARENT, RelativeLayout.TRUE)
                surface.layoutParams = lp
            }
        } else if (lp is FrameLayout.LayoutParams) {
            if (lp.width != targetW || lp.height != targetH) {
                lp.width = targetW
                lp.height = targetH
                lp.gravity = Gravity.CENTER
                surface.layoutParams = lp
            }
        }
    }

    private fun makeIconTile(glyph: String, onClick: () -> Unit): TextView {
        val dp = resources.displayMetrics.density
        val sz = (36 * dp).toInt()
        return TextView(this).apply {
            text = glyph
            gravity = Gravity.CENTER
            setTextColor(Color.argb(230, 235, 240, 248))
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 15f)
            alpha = 0.58f
            layoutParams = LinearLayout.LayoutParams(sz, sz).apply { bottomMargin = (8 * dp).toInt() }
            background = GradientDrawable().apply {
                setColor(Color.argb(180, 26, 30, 38))
                cornerRadius = 8 * dp
                setStroke((1 * dp).toInt(), Color.argb(70, 200, 210, 225))
            }
            setOnClickListener { onClick() }
        }
    }

    private fun installTouchAndChrome() {
        val root = window.decorView as? ViewGroup ?: return
        val dp = resources.displayMetrics.density

        // 1. Fullscreen zero-GC multitouch overlay
        val overlay = TouchOverlayView(
            this,
            touchProfile,
            onInspectControl = { ctrl -> showControlInspector(ctrl) },
            onProfileChanged = { TouchDefaults.saveProfile(touchProfileFile, touchProfile) }
        )
        root.addView(overlay, FrameLayout.LayoutParams(
            FrameLayout.LayoutParams.MATCH_PARENT,
            FrameLayout.LayoutParams.MATCH_PARENT
        ))
        touchOverlay = overlay

        // 2. Translucent PC Mini-Keyboard (hidden until toggled)
        val kbd = PcKeyboardOverlayView(this) {
            pcKeyboard?.visibility = View.GONE
            applyImmersiveFullscreen()
        }.apply { visibility = View.GONE }
        val kbdLp = FrameLayout.LayoutParams(
            FrameLayout.LayoutParams.MATCH_PARENT,
            (225 * dp).toInt(),
            Gravity.BOTTOM
        ).apply {
            leftMargin = (24 * dp).toInt()
            rightMargin = (24 * dp).toInt()
            bottomMargin = (8 * dp).toInt()
        }
        root.addView(kbd, kbdLp)
        pcKeyboard = kbd

        // 3. Clean vertical top-right icon rail tucked neatly in the black pillarbox margin:
        //    [☰ Menu] [👁/◌ Hide/Show Controls] [✎ Edit Layout] [⌨ PC Keyboard]
        val rail = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            gravity = Gravity.CENTER_HORIZONTAL
        }
        val menuTile = makeIconTile("☰") { showQuickMenu() }
        val hideTile = makeIconTile(if (touchProfile.overlayVisible) "◉" else "◎") {
            touchProfile.overlayVisible = !touchProfile.overlayVisible
            if (!touchProfile.overlayVisible) touchOverlay?.releaseAllInputs()
            chevronBtn?.text = if (touchProfile.overlayVisible) "◉" else "◎"
            TouchDefaults.saveProfile(touchProfileFile, touchProfile)
            touchOverlay?.invalidate()
        }
        chevronBtn = hideTile
        val editTile = makeIconTile("✎") {
            val next = !(touchOverlay?.editMode ?: false)
            if (next) {
                touchProfile.overlayVisible = true
                chevronBtn?.text = "◉"
            }
            setEditMode(next)
        }
        val kbdTile = makeIconTile("⌨") { togglePcKeyboard() }
        val perfTile = makeIconTile("⚡") { togglePerfHud() }.apply {
            alpha = if (perfHudVisible) 0.88f else 0.45f
        }
        perfTileBtn = perfTile

        rail.addView(menuTile)
        rail.addView(perfTile)
        rail.addView(hideTile)
        rail.addView(editTile)
        rail.addView(kbdTile)

        val railLp = FrameLayout.LayoutParams(
            FrameLayout.LayoutParams.WRAP_CONTENT,
            FrameLayout.LayoutParams.WRAP_CONTENT,
            Gravity.TOP or Gravity.END
        ).apply {
            topMargin = (14 * dp).toInt()
            rightMargin = (12 * dp).toInt()
        }
        root.addView(rail, railLp)

        val doneEdit = TextView(this).apply {
            text = "✓ Done"
            setTextColor(Color.BLACK)
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 12f)
            setPadding((14 * dp).toInt(), (7 * dp).toInt(), (14 * dp).toInt(), (7 * dp).toInt())
            background = GradientDrawable().apply {
                setColor(Color.rgb(224, 159, 62))
                cornerRadius = 16 * dp
            }
            visibility = View.GONE
            setOnClickListener { setEditMode(false) }
        }
        editDoneBtn = doneEdit
        root.addView(doneEdit, FrameLayout.LayoutParams(
            FrameLayout.LayoutParams.WRAP_CONTENT,
            FrameLayout.LayoutParams.WRAP_CONTENT,
            Gravity.TOP or Gravity.CENTER_HORIZONTAL
        ).apply { topMargin = (46 * dp).toInt() })

        // 4. Non-interactive top-left live Performance & Thermal HUD (2 Hz poll, zero touch capture)
        val hud = TextView(this).apply {
            typeface = Typeface.MONOSPACE
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 10.5f)
            setTextColor(Color.argb(235, 215, 245, 228))
            setLineSpacing(2 * dp, 1.0f)
            setPadding((10 * dp).toInt(), (7 * dp).toInt(), (10 * dp).toInt(), (7 * dp).toInt())
            background = GradientDrawable().apply {
                setColor(Color.argb(172, 12, 16, 22))
                cornerRadius = 8 * dp
                setStroke((1 * dp).toInt(), Color.argb(75, 130, 210, 175))
            }
            isClickable = false
            isFocusable = false
            visibility = if (perfHudVisible) View.VISIBLE else View.GONE
            text = "Urn Perf HUD initializing..."
        }
        perfHudView = hud
        root.addView(hud, FrameLayout.LayoutParams(
            FrameLayout.LayoutParams.WRAP_CONTENT,
            FrameLayout.LayoutParams.WRAP_CONTENT,
            Gravity.TOP or Gravity.START
        ).apply {
            topMargin = (10 * dp).toInt()
            leftMargin = (12 * dp).toInt()
        })
        if (perfHudVisible) {
            perfHandler.removeCallbacks(perfPollRunnable)
            perfHandler.postDelayed(perfPollRunnable, 300L)
        }
    }

    private fun togglePerfHud() {
        perfHudVisible = !perfHudVisible
        getSharedPreferences("urn_hud", Context.MODE_PRIVATE)
            .edit().putBoolean("perf_hud_visible", perfHudVisible).apply()
        perfHudView?.visibility = if (perfHudVisible) View.VISIBLE else View.GONE
        perfTileBtn?.alpha = if (perfHudVisible) 0.88f else 0.45f
        perfHandler.removeCallbacks(perfPollRunnable)
        if (perfHudVisible) {
            perfHandler.post(perfPollRunnable)
        }
        applyImmersiveFullscreen()
    }

    private fun readBatteryTempC(): Float {
        return try {
            val bm = registerReceiver(null, IntentFilter(Intent.ACTION_BATTERY_CHANGED))
            val raw = bm?.getIntExtra(BatteryManager.EXTRA_TEMPERATURE, -1) ?: -1
            if (raw > 0) raw / 10.0f else -1.0f
        } catch (_: Throwable) {
            -1.0f
        }
    }

    private fun togglePcKeyboard() {
        val kbd = pcKeyboard ?: return
        if (kbd.visibility == View.VISIBLE) {
            kbd.releaseAll()
            kbd.visibility = View.GONE
        } else {
            kbd.visibility = View.VISIBLE
        }
        applyImmersiveFullscreen()
    }

    private fun setEditMode(on: Boolean) {
        touchOverlay?.editMode = on
        editDoneBtn?.visibility = if (on) View.VISIBLE else View.GONE
        if (!on) TouchDefaults.saveProfile(touchProfileFile, touchProfile)
        applyImmersiveFullscreen()
    }

    private fun showQuickMenu() {
        val aspectLabel = if (keepAspect16by9) "Aspect Ratio: 16:9 (switch to Fill)" else "Aspect Ratio: Fill (switch to 16:9)"
        val presetLabel = "Touch Preset: ${touchProfile.preset.displayName}"
        val profLabel   = if (deepProfileEnabled) "Deep CPU / API Profiler: ON" else "Deep CPU / API Profiler: OFF"
        val items = arrayOf(
            presetLabel,
            "Edit Touch Layout (Drag / Resize / Rebind)",
            "Touch Opacity & Look Sensitivity",
            "Toggle PC Mini-Keyboard",
            "Android System IME (CJK Text Input)",
            profLabel,
            aspectLabel,
            "Quit Back to Urn"
        )
        AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
            .setTitle("Urn Controls")
            .setItems(items) { _, which ->
                when (which) {
                    0 -> showPresetPicker()
                    1 -> {
                        touchProfile.overlayVisible = true
                        chevronBtn?.text = "‹"
                        setEditMode(true)
                    }
                    2 -> showTouchTuningDialog()
                    3 -> togglePcKeyboard()
                    4 -> showTextInput(0, 0, 1, 1, 0)
                    5 -> {
                        deepProfileEnabled = !deepProfileEnabled
                        UrnNative.nativeSetDeepProfile(deepProfileEnabled)
                        val cur = SettingsStore.load(this)
                        SettingsStore.save(this, cur.copy(deepProfile = deepProfileEnabled))
                        if (deepProfileEnabled && !perfHudVisible) togglePerfHud()
                    }
                    6 -> {
                        keepAspect16by9 = !keepAspect16by9
                        val cur = SettingsStore.load(this)
                        SettingsStore.save(this, cur.copy(keepAspectRatio = keepAspect16by9))
                        applySurfaceAspectRatio()
                    }
                    7 -> {
                        touchOverlay?.releaseAllInputs()
                        pcKeyboard?.releaseAll()
                        finishAndRemoveTask()
                        Process.killProcess(Process.myPid())
                    }
                }
            }
            .setOnDismissListener { applyImmersiveFullscreen() }
            .show()
    }

    private fun showPresetPicker() {
        val presets = TouchPreset.values()
        val names = presets.map { it.displayName }.toTypedArray()
        AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
            .setTitle("Select Touch Preset")
            .setSingleChoiceItems(names, presets.indexOf(touchProfile.preset)) { dlg, idx ->
                touchProfile.overlayVisible = true
                chevronBtn?.text = "‹"
                touchOverlay?.applyPreset(presets[idx])
                dlg.dismiss()
            }
            .setOnDismissListener { applyImmersiveFullscreen() }
            .show()
    }

    private fun showTouchTuningDialog() {
        val dp = resources.displayMetrics.density
        val box = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding((20 * dp).toInt(), (12 * dp).toInt(), (20 * dp).toInt(), (8 * dp).toInt())
        }
        val opLabel = TextView(this).apply { text = "Opacity: ${(touchProfile.opacity * 100).toInt()}%"; setTextColor(Color.WHITE) }
        val opSeek = SeekBar(this).apply {
            max = 80
            progress = ((touchProfile.opacity - 0.15f) * 100f).toInt().coerceIn(0, 80)
            setOnSeekBarChangeListener(object : SeekBar.OnSeekBarChangeListener {
                override fun onProgressChanged(s: SeekBar?, p: Int, u: Boolean) {
                    touchProfile.opacity = 0.15f + p / 100f
                    opLabel.text = "Opacity: ${(touchProfile.opacity * 100).toInt()}%"
                    touchOverlay?.invalidate()
                }
                override fun onStartTrackingTouch(s: SeekBar?) {}
                override fun onStopTrackingTouch(s: SeekBar?) {}
            })
        }
        val sensLabel = TextView(this).apply { text = "Camera Look Sensitivity: ${"%.1f".format(touchProfile.lookSensitivity)}x"; setTextColor(Color.WHITE) }
        val sensSeek = SeekBar(this).apply {
            max = 37
            progress = ((touchProfile.lookSensitivity - 0.3f) * 10f).toInt().coerceIn(0, 37)
            setOnSeekBarChangeListener(object : SeekBar.OnSeekBarChangeListener {
                override fun onProgressChanged(s: SeekBar?, p: Int, u: Boolean) {
                    touchProfile.lookSensitivity = 0.3f + p / 10f
                    sensLabel.text = "Camera Look Sensitivity: ${"%.1f".format(touchProfile.lookSensitivity)}x"
                }
                override fun onStartTrackingTouch(s: SeekBar?) {}
                override fun onStopTrackingTouch(s: SeekBar?) {}
            })
        }
        val floatSw = Switch(this).apply {
            text = "Floating Left Stick"
            setTextColor(Color.WHITE)
            isChecked = touchProfile.floatingLeftStick
            setOnCheckedChangeListener { _, v -> touchProfile.floatingLeftStick = v }
        }
        val sprintSw = Switch(this).apply {
            text = "Outer-Ring Auto-Sprint (WASD)"
            setTextColor(Color.WHITE)
            isChecked = touchProfile.outerRingSprint
            setOnCheckedChangeListener { _, v -> touchProfile.outerRingSprint = v }
        }
        box.addView(opLabel); box.addView(opSeek)
        box.addView(sensLabel); box.addView(sensSeek)
        box.addView(floatSw); box.addView(sprintSw)

        AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
            .setTitle("Touch Controls Tuning")
            .setView(box)
            .setPositiveButton("Save") { _, _ -> TouchDefaults.saveProfile(touchProfileFile, touchProfile) }
            .setNeutralButton("+ Add Button") { _, _ ->
                touchProfile.controls.add(
                    TouchControl("btn_${UUID.randomUUID().toString().take(6)}", "E", ControlKind.BUTTON, 0.50f, 0.50f, 52f, ActionType.KEY, 'E'.code)
                )
                TouchDefaults.saveProfile(touchProfileFile, touchProfile)
                setEditMode(true)
                touchOverlay?.invalidate()
            }
            .setOnDismissListener { applyImmersiveFullscreen() }
            .show()
    }

    private fun showControlInspector(ctrl: TouchControl) {
        val actions = arrayListOf(
            "Resize (${ctrl.sizeDp.toInt()}dp)",
            if (ctrl.toggleHold) "Mode: Toggle-Hold (switch to Momentary)" else "Mode: Momentary (switch to Toggle-Hold)",
            "Rebind Key / Action",
            "Delete Control"
        )
        AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
            .setTitle("Control: ${ctrl.label}")
            .setItems(actions.toTypedArray()) { _, idx ->
                when (idx) {
                    0 -> {
                        ctrl.sizeDp = when {
                            ctrl.sizeDp < 52f -> 56f
                            ctrl.sizeDp < 68f -> 72f
                            ctrl.sizeDp < 100f -> 110f
                            ctrl.sizeDp < 140f -> 148f
                            else -> 44f
                        }
                        TouchDefaults.saveProfile(touchProfileFile, touchProfile)
                        touchOverlay?.invalidate()
                    }
                    1 -> {
                        ctrl.toggleHold = !ctrl.toggleHold
                        TouchDefaults.saveProfile(touchProfileFile, touchProfile)
                        touchOverlay?.invalidate()
                    }
                    2 -> {
                        val cat = TouchDefaults.rebindCatalog
                        val labels = cat.map { it.label }.toTypedArray()
                        AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
                            .setTitle("Bind ${ctrl.label} to...")
                            .setItems(labels) { _, which ->
                                val opt = cat[which]
                                ctrl.label = opt.label
                                ctrl.actionType = opt.type
                                ctrl.actionCode = opt.code
                                TouchDefaults.saveProfile(touchProfileFile, touchProfile)
                                touchOverlay?.invalidate()
                            }
                            .show()
                    }
                    3 -> {
                        touchProfile.controls.removeAll { it.id == ctrl.id }
                        TouchDefaults.saveProfile(touchProfileFile, touchProfile)
                        touchOverlay?.invalidate()
                    }
                }
            }
            .setOnDismissListener { applyImmersiveFullscreen() }
            .show()
    }

    override fun getLibraries(): Array<String> = arrayOf(
        "SDL3",
        "dxvk_dxgi",
        "dxvk_d3d11",
        "dxvk_d3d9",
        "urn_android"
    )

    override fun getMainSharedObject(): String = "liburn_android.so"

    override fun getArguments(): Array<String> {
        val gameDir = intent?.getStringExtra(EXTRA_GAME_DIR) ?: ""
        return if (gameDir.isNotBlank()) arrayOf(gameDir) else emptyArray()
    }
}
