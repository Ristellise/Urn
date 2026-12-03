package moe.shinon71.urn.touch

import android.content.Context
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.RectF
import android.graphics.Typeface
import android.view.HapticFeedbackConstants
import android.view.MotionEvent
import android.view.View
import moe.shinon71.urn.UrnNative

// Compact, translucent, holdable PC Mini-Keyboard that injects real Win32 VK + PS/2 scancodes
// directly into Urn without shrinking or resizing the game's Vulkan surface.
class PcKeyboardOverlayView(
    context: Context,
    private val onClose: () -> Unit
) : View(context) {

    private data class KeyCap(
        val label: String,
        val vk: Int,
        val weight: Float = 1f,
        val isModifier: Boolean = false,
        val isFnToggle: Boolean = false,
        val isClose: Boolean = false
    )

    private var fnMode = false
    private val latchedMods = HashSet<Int>() // VK_LSHIFT, VK_LCONTROL, VK_LMENU
    private val activePointers = HashMap<Int, KeyCap>()
    private val keyRects = ArrayList<Pair<RectF, KeyCap>>()

    private val dp = resources.displayMetrics.density
    private val bgPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = Color.argb(205, 14, 17, 24) }
    private val keyPaint = Paint(Paint.ANTI_ALIAS_FLAG)
    private val borderPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeWidth = 1.2f * dp
        color = Color.argb(120, 160, 175, 200)
    }
    private val textPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        color = Color.WHITE
        textAlign = Paint.Align.CENTER
        typeface = Typeface.create(Typeface.DEFAULT, Typeface.BOLD)
    }

    private fun currentRows(): List<List<KeyCap>> {
        val row0 = if (fnMode) {
            listOf(
                KeyCap("Esc", 0x1B), KeyCap("F1", 0x70), KeyCap("F2", 0x71), KeyCap("F3", 0x72),
                KeyCap("F4", 0x73), KeyCap("F5", 0x74), KeyCap("F6", 0x75), KeyCap("F7", 0x76),
                KeyCap("F8", 0x77), KeyCap("F9", 0x78), KeyCap("F10", 0x79), KeyCap("F11", 0x7A),
                KeyCap("F12", 0x7B), KeyCap("✕", 0, isClose = true)
            )
        } else {
            listOf(
                KeyCap("Esc", 0x1B), KeyCap("1", '1'.code), KeyCap("2", '2'.code), KeyCap("3", '3'.code),
                KeyCap("4", '4'.code), KeyCap("5", '5'.code), KeyCap("6", '6'.code), KeyCap("7", '7'.code),
                KeyCap("8", '8'.code), KeyCap("9", '9'.code), KeyCap("0", '0'.code),
                KeyCap("Bksp", 0x08, 1.4f), KeyCap("✕", 0, 1.0f, isClose = true)
            )
        }
        val row1 = listOf(
            KeyCap("Tab", 0x09, 1.2f), KeyCap("Q", 'Q'.code), KeyCap("W", 'W'.code), KeyCap("E", 'E'.code),
            KeyCap("R", 'R'.code), KeyCap("T", 'T'.code), KeyCap("Y", 'Y'.code), KeyCap("U", 'U'.code),
            KeyCap("I", 'I'.code), KeyCap("O", 'O'.code), KeyCap("P", 'P'.code), KeyCap("Del", 0x2E, 1.2f)
        )
        val row2 = listOf(
            KeyCap("Fn", 0, 1.2f, isFnToggle = true), KeyCap("A", 'A'.code), KeyCap("S", 'S'.code),
            KeyCap("D", 'D'.code), KeyCap("F", 'F'.code), KeyCap("G", 'G'.code), KeyCap("H", 'H'.code),
            KeyCap("J", 'J'.code), KeyCap("K", 'K'.code), KeyCap("L", 'L'.code), KeyCap("Enter", 0x0D, 1.8f)
        )
        val row3 = listOf(
            KeyCap("Shift", 0xA0, 1.5f, isModifier = true), KeyCap("Z", 'Z'.code), KeyCap("X", 'X'.code),
            KeyCap("C", 'C'.code), KeyCap("V", 'V'.code), KeyCap("B", 'B'.code), KeyCap("N", 'N'.code),
            KeyCap("M", 'M'.code), KeyCap("↑", 0x26), KeyCap("PgUp", 0x21, 1.1f), KeyCap("PgDn", 0x22, 1.1f)
        )
        val row4 = listOf(
            KeyCap("Ctrl", 0xA2, 1.4f, isModifier = true),
            KeyCap("Alt", 0xA4, 1.3f, isModifier = true),
            KeyCap("Space", 0x20, 4.4f),
            KeyCap("←", 0x25, 1.1f),
            KeyCap("↓", 0x28, 1.1f),
            KeyCap("→", 0x27, 1.1f)
        )
        return listOf(row0, row1, row2, row3, row4)
    }

    private fun rebuildLayout() {
        keyRects.clear()
        val w = width.toFloat()
        val h = height.toFloat()
        if (w <= 0f || h <= 0f) return
        val rows = currentRows()
        val pad = 4f * dp
        val rowH = (h - pad * (rows.size + 1)) / rows.size
        var y = pad
        for (row in rows) {
            val totalWeight = row.sumOf { it.weight.toDouble() }.toFloat()
            val availW = w - pad * (row.size + 1)
            var x = pad
            for (k in row) {
                val kw = availW * (k.weight / totalWeight)
                keyRects.add(Pair(RectF(x, y, x + kw, y + rowH), k))
                x += kw + pad
            }
            y += rowH + pad
        }
    }

    override fun onSizeChanged(w: Int, h: Int, oldw: Int, oldh: Int) {
        super.onSizeChanged(w, h, oldw, oldh)
        rebuildLayout()
    }

    fun releaseAll() {
        for ((_, k) in activePointers) {
            if (k.vk != 0 && !k.isModifier) UrnNative.nativeInjectKey(k.vk, false)
        }
        activePointers.clear()
        for (modVk in latchedMods) UrnNative.nativeInjectKey(modVk, false)
        latchedMods.clear()
        invalidate()
    }

    override fun onTouchEvent(ev: MotionEvent): Boolean {
        val action = ev.actionMasked
        val idx = ev.actionIndex
        val pid = ev.getPointerId(idx)
        val px = ev.getX(idx)
        val py = ev.getY(idx)

        when (action) {
            MotionEvent.ACTION_DOWN, MotionEvent.ACTION_POINTER_DOWN -> {
                val hit = keyRects.firstOrNull { it.first.contains(px, py) }?.second ?: return true
                performHapticFeedback(HapticFeedbackConstants.KEYBOARD_TAP)
                when {
                    hit.isClose -> {
                        releaseAll()
                        onClose()
                    }
                    hit.isFnToggle -> {
                        fnMode = !fnMode
                        rebuildLayout()
                    }
                    hit.isModifier -> {
                        val nowOn = !latchedMods.contains(hit.vk)
                        if (nowOn) latchedMods.add(hit.vk) else latchedMods.remove(hit.vk)
                        UrnNative.nativeInjectKey(hit.vk, nowOn)
                    }
                    hit.vk != 0 -> {
                        activePointers[pid] = hit
                        UrnNative.nativeInjectKey(hit.vk, true)
                    }
                }
                invalidate()
                return true
            }
            MotionEvent.ACTION_UP, MotionEvent.ACTION_POINTER_UP, MotionEvent.ACTION_CANCEL -> {
                val hit = activePointers.remove(pid)
                if (hit != null && hit.vk != 0) {
                    UrnNative.nativeInjectKey(hit.vk, false)
                    invalidate()
                }
                return true
            }
        }
        return true
    }

    override fun onDraw(canvas: Canvas) {
        if (keyRects.isEmpty()) rebuildLayout()
        canvas.drawRoundRect(0f, 0f, width.toFloat(), height.toFloat(), 12f * dp, 12f * dp, bgPaint)
        textPaint.textSize = 12f * dp
        for ((rect, k) in keyRects) {
            val down = activePointers.values.any { it === k }
            val latched = (k.isModifier && latchedMods.contains(k.vk)) || (k.isFnToggle && fnMode)
            keyPaint.color = when {
                k.isClose -> Color.argb(210, 155, 45, 55)
                latched   -> Color.argb(230, 46, 160, 108)
                down      -> Color.argb(235, 224, 159, 62)
                else      -> Color.argb(185, 34, 40, 54)
            }
            canvas.drawRoundRect(rect, 6f * dp, 6f * dp, keyPaint)
            canvas.drawRoundRect(rect, 6f * dp, 6f * dp, borderPaint)
            val ty = rect.centerY() - (textPaint.descent() + textPaint.ascent()) * 0.5f
            canvas.drawText(k.label, rect.centerX(), ty, textPaint)
        }
    }
}
