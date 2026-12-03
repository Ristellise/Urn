package dev.urn

import android.app.AlertDialog
import android.graphics.Color
import android.graphics.drawable.GradientDrawable
import android.os.Build
import android.os.Bundle
import android.os.Process
import android.util.TypedValue
import android.view.Gravity
import android.view.ViewGroup
import android.view.WindowInsets
import android.view.WindowInsetsController
import android.view.WindowManager
import android.widget.FrameLayout
import android.widget.RelativeLayout
import android.widget.TextView
import org.libsdl.app.SDLActivity

class UrnGameActivity : SDLActivity() {
    companion object {
        const val EXTRA_GAME_DIR = "urn_game_dir"
        const val EXTRA_SAVE_ROOT = "urn_save_root"
    }

    private var keepAspect16by9 = true
    private var menuPill: TextView? = null

    override fun onCreate(savedInstanceState: Bundle?) {
        val gameDir = intent?.getStringExtra(EXTRA_GAME_DIR) ?: ""
        val saveRoot = intent?.getStringExtra(EXTRA_SAVE_ROOT)
            ?: GameLibraryStore.saveRoot(this).absolutePath
        val cfg = SettingsStore.load(this)
        keepAspect16by9 = cfg.keepAspectRatio

        UrnNative.ensureLoaded()
        if (gameDir.isNotBlank()) {
            UrnNative.nativeSetLaunchConfig(
                gameDir, saveRoot,
                cfg.targetFps, cfg.traceLogs, cfg.dxvkHud, cfg.muteAudio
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

        installOverlayPill()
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

    private fun installOverlayPill() {
        val root = window.decorView as? ViewGroup ?: return
        val dp = resources.displayMetrics.density
        val pill = TextView(this).apply {
            text = "☰  Urn"
            setTextColor(Color.WHITE)
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 12f)
            alpha = 0.55f
            setPadding((12 * dp).toInt(), (6 * dp).toInt(), (12 * dp).toInt(), (6 * dp).toInt())
            background = GradientDrawable().apply {
                setColor(Color.argb(180, 18, 22, 30))
                cornerRadius = 18 * dp
                setStroke((1 * dp).toInt(), Color.argb(110, 224, 159, 62))
            }
            setOnClickListener { showQuickMenu() }
        }
        val lp = FrameLayout.LayoutParams(
            FrameLayout.LayoutParams.WRAP_CONTENT,
            FrameLayout.LayoutParams.WRAP_CONTENT,
            Gravity.TOP or Gravity.START
        ).apply {
            topMargin = (14 * dp).toInt()
            leftMargin = (18 * dp).toInt()
        }
        root.addView(pill, lp)
        menuPill = pill
    }

    private fun showQuickMenu() {
        val aspectLabel = if (keepAspect16by9) "Aspect Ratio: 16:9 (switch to Fill)" else "Aspect Ratio: Fill (switch to 16:9)"
        val items = arrayOf(
            aspectLabel,
            "Toggle On-Screen Keyboard",
            "Quit Back to Urn"
        )
        AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
            .setTitle("Urn")
            .setItems(items) { _, which ->
                when (which) {
                    0 -> {
                        keepAspect16by9 = !keepAspect16by9
                        val cur = SettingsStore.load(this)
                        SettingsStore.save(this, cur.copy(keepAspectRatio = keepAspect16by9))
                        applySurfaceAspectRatio()
                        applyImmersiveFullscreen()
                    }
                    1 -> {
                        showTextInput(0, 0, 1, 1, 0)
                    }
                    2 -> {
                        finishAndRemoveTask()
                        Process.killProcess(Process.myPid())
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
