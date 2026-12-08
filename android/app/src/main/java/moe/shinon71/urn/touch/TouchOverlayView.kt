package moe.shinon71.urn.touch

import android.content.Context
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.Path
import android.graphics.RectF
import android.graphics.Typeface
import android.view.HapticFeedbackConstants
import android.view.MotionEvent
import android.view.View
import moe.shinon71.urn.UrnNative
import kotlin.math.abs
import kotlin.math.hypot
import kotlin.math.max
import kotlin.math.min

class TouchOverlayView(
    context: Context,
    var profile: TouchProfile,
    private val onInspectControl: (TouchControl) -> Unit,
    private val onProfileChanged: () -> Unit
) : View(context) {

    var editMode: Boolean = false
        set(value) {
            field = value
            releaseAllInputs()
            invalidate()
        }

    // Active per-pointer tracking (zero allocations during 120Hz touch moves!)
    private data class ActivePointer(
        val control: TouchControl?, // null = open-screen camera look / gesture
        var originX: Float,
        var originY: Float,
        var curX: Float,
        var curY: Float,
        var moved: Boolean = false
    )

    private val activePointers = HashMap<Int, ActivePointer>(8)
    private val latchedButtons = HashSet<String>()

    // Track current WASD / Arrow keys to emit clean edges only
    private var wasdMask = 0     // bits: 1=W, 2=S, 4=A, 8=D, 16=Shift
    private var dpadMask = 0     // bits: 1=Up, 2=Dn, 4=Lt, 8=Rt

    // Virtual XInput state
    private var xButtons = 0
    private var xLt = 0
    private var xRt = 0
    private var xLx = 0
    private var xLy = 0
    private var xRx = 0
    private var xRy = 0

    // Two-finger gesture state (2-finger tap = RMB, 2-finger drag = wheel)
    private var twoFingerStartMs = 0L
    private var twoFingerLastY = 0f
    private var twoFingerScrolled = false

    private val dp = resources.displayMetrics.density

    private val fillPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.FILL }
    private val strokePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeWidth = 1.25f * dp
    }
    private val knobPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.FILL }
    private val textPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        color = Color.WHITE
        textAlign = Paint.Align.CENTER
        typeface = Typeface.create(Typeface.DEFAULT, Typeface.NORMAL)
    }
    private val tmpRect = RectF()
    private val dpadPath = Path()

    fun applyPreset(preset: TouchPreset) {
        releaseAllInputs()
        profile.preset = preset
        profile.controls.clear()
        val wDp = if (width > 0) width / dp else resources.displayMetrics.widthPixels / dp
        val hDp = if (height > 0) height / dp else resources.displayMetrics.heightPixels / dp
        profile.controls.addAll(TouchDefaults.controlsForPreset(preset, wDp, hDp))
        syncXInput()
        onProfileChanged()
        invalidate()
    }

    fun releaseAllInputs() {
        setWasdMask(0)
        setDpadMask(0)
        for (id in latchedButtons.toList()) {
            profile.controls.find { it.id == id }?.let { emitButtonAction(it, false) }
        }
        latchedButtons.clear()
        for ((_, ap) in activePointers) {
            if (ap.control != null && ap.control.kind == ControlKind.BUTTON) {
                emitButtonAction(ap.control, false)
            }
        }
        activePointers.clear()
        xButtons = 0; xLt = 0; xRt = 0; xLx = 0; xLy = 0; xRx = 0; xRy = 0
        syncXInput()
    }

    private fun syncXInput() {
        val wantXInput = profile.preset == TouchPreset.XINPUT_GAMEPAD && profile.overlayVisible
        UrnNative.nativeSetVirtualGamepad(wantXInput, xButtons, xLt, xRt, xLx, xLy, xRx, xRy)
    }

    private fun hitTest(x: Float, y: Float): TouchControl? {
        val w = width.toFloat().coerceAtLeast(1f)
        val h = height.toFloat().coerceAtLeast(1f)
        for (c in profile.controls.asReversed()) {
            val cx = c.x * w
            val cy = c.y * h
            val sz = c.sizeDp * dp
            if (c.kind == ControlKind.BUTTON && c.shape == ButtonShape.PILL) {
                val hw = sz * 0.62f
                val hh = sz * 0.34f
                if (abs(x - cx) <= hw && abs(y - cy) <= hh) return c
            } else if (c.kind == ControlKind.BUTTON && c.shape == ButtonShape.ROUND_RECT) {
                val half = sz * 0.56f
                if (abs(x - cx) <= half && abs(y - cy) <= half) return c
            } else {
                val r = (sz * 0.5f) * 1.15f
                if (hypot((x - cx).toDouble(), (y - cy).toDouble()) <= r) return c
            }
        }
        return null
    }

    override fun onTouchEvent(ev: MotionEvent): Boolean {
        if (!profile.overlayVisible && !editMode) {
            // Even when overlay is hidden, handle 2-finger RMB/wheel & relative 3D camera look!
            return handleOpenScreenTouch(ev)
        }

        val action = ev.actionMasked
        val idx = ev.actionIndex
        val pid = ev.getPointerId(idx)
        val px = ev.getX(idx)
        val py = ev.getY(idx)

        if (editMode) {
            return handleEditTouch(ev, action, pid, px, py)
        }

        when (action) {
            MotionEvent.ACTION_DOWN, MotionEvent.ACTION_POINTER_DOWN -> {
                // Check 2-finger gesture when neither finger is on a control
                val hit = hitTest(px, py)
                if (hit != null) {
                    activePointers[pid] = ActivePointer(hit, hit.x * width, hit.y * height, px, py)
                    if (profile.haptics) performHapticFeedback(HapticFeedbackConstants.KEYBOARD_TAP)
                    onControlDown(hit, px, py)
                    invalidate()
                    return true
                }

                // Floating left stick: landing anywhere on left 40% in WASD/Gamepad mode!
                if (profile.floatingLeftStick && px < width * 0.40f && activePointers.values.none {
                        it.control?.kind == ControlKind.STICK_WASD || it.control?.kind == ControlKind.STICK_XINPUT_L
                    }) {
                    val leftStick = profile.controls.firstOrNull {
                        it.kind == ControlKind.STICK_WASD || it.kind == ControlKind.STICK_XINPUT_L
                    }
                    if (leftStick != null) {
                        activePointers[pid] = ActivePointer(leftStick, px, py, px, py)
                        if (profile.haptics) performHapticFeedback(HapticFeedbackConstants.KEYBOARD_TAP)
                        invalidate()
                        return true
                    }
                }

                // Relative 3D camera look on open screen (or 2-finger RMB/scroll)
                val relMode = UrnNative.nativeIsRelativeMouseMode() ||
                    (profile.preset == TouchPreset.WASD_LOOK && px >= width * 0.40f)
                if (relMode) {
                    activePointers[pid] = ActivePointer(null, px, py, px, py)
                    return true
                }

                // Two-finger tap/scroll on open screen in Direct Touch / VN mode
                if (ev.pointerCount == 2 && activePointers.isEmpty()) {
                    twoFingerStartMs = System.currentTimeMillis()
                    twoFingerLastY = (ev.getY(0) + ev.getY(1)) * 0.5f
                    twoFingerScrolled = false
                    return true
                }
                // Let single open-screen taps pass straight through to SDL3 for exact 1:1 mouse clicks!
                return false
            }

            MotionEvent.ACTION_MOVE -> {
                if (ev.pointerCount == 2 && activePointers.isEmpty() && twoFingerStartMs > 0L) {
                    val avgY = (ev.getY(0) + ev.getY(1)) * 0.5f
                    val dy = avgY - twoFingerLastY
                    if (abs(dy) > 18f * dp) {
                        twoFingerScrolled = true
                        UrnNative.nativeInjectMouseWheel(if (dy > 0) 120 else -120)
                        twoFingerLastY = avgY
                    }
                    return true
                }

                var handled = false
                for (i in 0 until ev.pointerCount) {
                    val id = ev.getPointerId(i)
                    val ap = activePointers[id] ?: continue
                    handled = true
                    val nx = ev.getX(i)
                    val ny = ev.getY(i)
                    val dx = nx - ap.curX
                    val dy = ny - ap.curY
                    ap.curX = nx
                    ap.curY = ny
                    val c = ap.control
                    if (c == null) {
                        val sx = (dx * profile.lookSensitivity).toInt()
                        val sy = (dy * profile.lookSensitivity).toInt()
                        if (sx != 0 || sy != 0) UrnNative.nativeInjectMouseDelta(sx, sy)
                    } else {
                        onControlMove(c, ap.originX, ap.originY, nx, ny)
                    }
                }
                if (handled) invalidate()
                return handled
            }

            MotionEvent.ACTION_UP, MotionEvent.ACTION_POINTER_UP, MotionEvent.ACTION_CANCEL -> {
                if (twoFingerStartMs > 0L && activePointers.isEmpty()) {
                    val dur = System.currentTimeMillis() - twoFingerStartMs
                    if (!twoFingerScrolled && dur < 280L) {
                        // Crisp 2-finger tap -> Right Click (menu/hide dialogue in VNs!)
                        UrnNative.nativeInjectMouseButton(2, true)
                        postDelayed({ UrnNative.nativeInjectMouseButton(2, false) }, 35L)
                    }
                    if (ev.pointerCount <= 2) twoFingerStartMs = 0L
                    return true
                }
                val ap = activePointers.remove(pid) ?: return false
                ap.control?.let { onControlUp(it) }
                invalidate()
                return true
            }
        }
        return false
    }

    private fun handleOpenScreenTouch(ev: MotionEvent): Boolean {
        val action = ev.actionMasked
        val idx = ev.actionIndex
        val pid = ev.getPointerId(idx)
        when (action) {
            MotionEvent.ACTION_DOWN, MotionEvent.ACTION_POINTER_DOWN -> {
                if (UrnNative.nativeIsRelativeMouseMode()) {
                    activePointers[pid] = ActivePointer(null, ev.getX(idx), ev.getY(idx), ev.getX(idx), ev.getY(idx))
                    return true
                }
                if (ev.pointerCount == 2) {
                    twoFingerStartMs = System.currentTimeMillis()
                    twoFingerLastY = (ev.getY(0) + ev.getY(1)) * 0.5f
                    twoFingerScrolled = false
                    return true
                }
                return false
            }
            MotionEvent.ACTION_MOVE -> {
                if (ev.pointerCount == 2 && twoFingerStartMs > 0L) {
                    val avgY = (ev.getY(0) + ev.getY(1)) * 0.5f
                    val dy = avgY - twoFingerLastY
                    if (abs(dy) > 18f * dp) {
                        twoFingerScrolled = true
                        UrnNative.nativeInjectMouseWheel(if (dy > 0) 120 else -120)
                        twoFingerLastY = avgY
                    }
                    return true
                }
                var handled = false
                for (i in 0 until ev.pointerCount) {
                    val ap = activePointers[ev.getPointerId(i)] ?: continue
                    handled = true
                    val nx = ev.getX(i); val ny = ev.getY(i)
                    val sx = ((nx - ap.curX) * profile.lookSensitivity).toInt()
                    val sy = ((ny - ap.curY) * profile.lookSensitivity).toInt()
                    ap.curX = nx; ap.curY = ny
                    if (sx != 0 || sy != 0) UrnNative.nativeInjectMouseDelta(sx, sy)
                }
                return handled
            }
            MotionEvent.ACTION_UP, MotionEvent.ACTION_POINTER_UP, MotionEvent.ACTION_CANCEL -> {
                if (twoFingerStartMs > 0L) {
                    if (!twoFingerScrolled && System.currentTimeMillis() - twoFingerStartMs < 280L) {
                        UrnNative.nativeInjectMouseButton(2, true)
                        postDelayed({ UrnNative.nativeInjectMouseButton(2, false) }, 35L)
                    }
                    twoFingerStartMs = 0L
                    return true
                }
                return activePointers.remove(pid) != null
            }
        }
        return false
    }

    private fun handleEditTouch(ev: MotionEvent, action: Int, pid: Int, px: Float, py: Float): Boolean {
        when (action) {
            MotionEvent.ACTION_DOWN -> {
                val hit = hitTest(px, py) ?: return true
                activePointers[pid] = ActivePointer(hit, px, py, px, py, moved = false)
                return true
            }
            MotionEvent.ACTION_MOVE -> {
                val ap = activePointers[pid] ?: return true
                val c = ap.control ?: return true
                if (hypot((px - ap.originX).toDouble(), (py - ap.originY).toDouble()) > 6f * dp) {
                    ap.moved = true
                }
                c.x = (px / max(1, width).toFloat()).coerceIn(0.03f, 0.97f)
                c.y = (py / max(1, height).toFloat()).coerceIn(0.05f, 0.95f)
                invalidate()
                return true
            }
            MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                val ap = activePointers.remove(pid) ?: return true
                val c = ap.control ?: return true
                if (ap.moved) {
                    onProfileChanged()
                } else {
                    onInspectControl(c)
                }
                invalidate()
                return true
            }
        }
        return true
    }

    private fun onControlDown(c: TouchControl, px: Float, py: Float) {
        when (c.kind) {
            ControlKind.BUTTON -> {
                if (c.toggleHold) {
                    val nowLatched = !latchedButtons.contains(c.id)
                    if (nowLatched) latchedButtons.add(c.id) else latchedButtons.remove(c.id)
                    emitButtonAction(c, nowLatched)
                } else {
                    emitButtonAction(c, true)
                }
            }
            ControlKind.DPAD_ARROWS,
            ControlKind.STICK_WASD,
            ControlKind.STICK_XINPUT_L,
            ControlKind.STICK_XINPUT_R -> onControlMove(c, c.x * width, c.y * height, px, py)
            else -> {}
        }
    }

    private fun onControlMove(c: TouchControl, ox: Float, oy: Float, px: Float, py: Float) {
        val r = (c.sizeDp * dp * 0.45f).coerceAtLeast(24f)
        val dx = px - ox
        val dy = py - oy
        val dist = hypot(dx.toDouble(), dy.toDouble()).toFloat()
        val nx = (dx / r).coerceIn(-1f, 1f)
        val ny = (dy / r).coerceIn(-1f, 1f)
        val dead = 0.22f

        when (c.kind) {
            ControlKind.STICK_WASD -> {
                var m = 0
                if (ny < -dead) m = m or 1
                if (ny > dead)  m = m or 2
                if (nx < -dead) m = m or 4
                if (nx > dead)  m = m or 8
                if (profile.outerRingSprint && dist > r * 1.15f && (m and 1) != 0) m = m or 16
                setWasdMask(m)
            }
            ControlKind.DPAD_ARROWS -> {
                var m = 0
                if (ny < -dead) m = m or 1
                if (ny > dead)  m = m or 2
                if (nx < -dead) m = m or 4
                if (nx > dead)  m = m or 8
                setDpadMask(m)
            }
            ControlKind.STICK_XINPUT_L -> {
                val scale = if (dist > r) r / dist else 1f
                xLx = ((dx * scale / r) * 32767f).toInt().coerceIn(-32767, 32767)
                xLy = (-(dy * scale / r) * 32767f).toInt().coerceIn(-32767, 32767)
                syncXInput()
            }
            ControlKind.STICK_XINPUT_R -> {
                val scale = if (dist > r) r / dist else 1f
                xRx = ((dx * scale / r) * 32767f).toInt().coerceIn(-32767, 32767)
                xRy = (-(dy * scale / r) * 32767f).toInt().coerceIn(-32767, 32767)
                syncXInput()
            }
            ControlKind.BUTTON -> {}
        }
    }

    private fun onControlUp(c: TouchControl) {
        when (c.kind) {
            ControlKind.BUTTON -> if (!c.toggleHold) emitButtonAction(c, false)
            ControlKind.STICK_WASD -> setWasdMask(0)
            ControlKind.DPAD_ARROWS -> setDpadMask(0)
            ControlKind.STICK_XINPUT_L -> { xLx = 0; xLy = 0; syncXInput() }
            ControlKind.STICK_XINPUT_R -> { xRx = 0; xRy = 0; syncXInput() }
        }
    }

    private fun setWasdMask(next: Int) {
        val diff = wasdMask xor next
        if (diff == 0) return
        if ((diff and 1) != 0)  UrnNative.nativeInjectKey('W'.code, (next and 1) != 0)
        if ((diff and 2) != 0)  UrnNative.nativeInjectKey('S'.code, (next and 2) != 0)
        if ((diff and 4) != 0)  UrnNative.nativeInjectKey('A'.code, (next and 4) != 0)
        if ((diff and 8) != 0)  UrnNative.nativeInjectKey('D'.code, (next and 8) != 0)
        if ((diff and 16) != 0) UrnNative.nativeInjectKey(0xA0, (next and 16) != 0)
        wasdMask = next
    }

    private fun setDpadMask(next: Int) {
        val diff = dpadMask xor next
        if (diff == 0) return
        if ((diff and 1) != 0) UrnNative.nativeInjectKey(0x26, (next and 1) != 0)
        if ((diff and 2) != 0) UrnNative.nativeInjectKey(0x28, (next and 2) != 0)
        if ((diff and 4) != 0) UrnNative.nativeInjectKey(0x25, (next and 4) != 0)
        if ((diff and 8) != 0) UrnNative.nativeInjectKey(0x27, (next and 8) != 0)
        dpadMask = next
    }

    private fun emitButtonAction(c: TouchControl, pressed: Boolean) {
        when (c.actionType) {
            ActionType.KEY -> UrnNative.nativeInjectKey(c.actionCode, pressed)
            ActionType.MOUSE_BTN -> UrnNative.nativeInjectMouseButton(c.actionCode, pressed)
            ActionType.MOUSE_WHEEL -> if (pressed) UrnNative.nativeInjectMouseWheel(c.actionCode)
            ActionType.XINPUT_BTN -> {
                xButtons = if (pressed) (xButtons or c.actionCode) else (xButtons and c.actionCode.inv())
                syncXInput()
            }
            ActionType.XINPUT_TRIG -> {
                if (c.actionCode == 0) xLt = if (pressed) 255 else 0 else xRt = if (pressed) 255 else 0
                syncXInput()
            }
        }
    }

    private fun drawPointedDpad(canvas: Canvas, cx: Float, cy: Float, r: Float, alphaBase: Int) {
        // 4 clean pointed directional petals around an open center gap (classic handheld/RPG aesthetic)
        val gap = r * 0.22f
        val tip = r * 0.96f
        val neck = r * 0.44f
        val halfW = r * 0.23f

        fun petal(dir: Int, lit: Boolean) {
            fillPaint.color = if (lit) Color.argb(min(235, alphaBase + 80), 224, 159, 62)
                              else Color.argb(min(210, alphaBase + 15), 34, 38, 48)
            strokePaint.color = if (lit) Color.argb(230, 255, 220, 140)
                                else Color.argb(min(170, alphaBase + 20), 170, 180, 198)
            dpadPath.reset()
            when (dir) {
                0 -> { // Up
                    dpadPath.moveTo(cx, cy - gap)
                    dpadPath.lineTo(cx - halfW, cy - neck)
                    dpadPath.lineTo(cx - halfW, cy - tip)
                    dpadPath.lineTo(cx + halfW, cy - tip)
                    dpadPath.lineTo(cx + halfW, cy - neck)
                }
                1 -> { // Down
                    dpadPath.moveTo(cx, cy + gap)
                    dpadPath.lineTo(cx - halfW, cy + neck)
                    dpadPath.lineTo(cx - halfW, cy + tip)
                    dpadPath.lineTo(cx + halfW, cy + tip)
                    dpadPath.lineTo(cx + halfW, cy + neck)
                }
                2 -> { // Left
                    dpadPath.moveTo(cx - gap, cy)
                    dpadPath.lineTo(cx - neck, cy - halfW)
                    dpadPath.lineTo(cx - tip, cy - halfW)
                    dpadPath.lineTo(cx - tip, cy + halfW)
                    dpadPath.lineTo(cx - neck, cy + halfW)
                }
                else -> { // Right
                    dpadPath.moveTo(cx + gap, cy)
                    dpadPath.lineTo(cx + neck, cy - halfW)
                    dpadPath.lineTo(cx + tip, cy - halfW)
                    dpadPath.lineTo(cx + tip, cy + halfW)
                    dpadPath.lineTo(cx + neck, cy + halfW)
                }
            }
            dpadPath.close()
            canvas.drawPath(dpadPath, fillPaint)
            canvas.drawPath(dpadPath, strokePaint)

            // Crisp small directional triangle glyph inside each petal
            textPaint.color = Color.argb(min(240, alphaBase + 80), 235, 240, 248)
            textPaint.textSize = r * 0.19f
            val glyph = when (dir) { 0 -> "▲"; 1 -> "▼"; 2 -> "◀"; else -> "▶" }
            val gx = when (dir) { 2 -> cx - (neck + tip) * 0.5f; 3 -> cx + (neck + tip) * 0.5f; else -> cx }
            val gy = when (dir) { 0 -> cy - (neck + tip) * 0.5f; 1 -> cy + (neck + tip) * 0.5f; else -> cy }
            canvas.drawText(glyph, gx, gy - (textPaint.descent() + textPaint.ascent()) * 0.5f, textPaint)
        }

        petal(0, (dpadMask and 1) != 0)
        petal(1, (dpadMask and 2) != 0)
        petal(2, (dpadMask and 4) != 0)
        petal(3, (dpadMask and 8) != 0)
    }

    override fun onDraw(canvas: Canvas) {
        if (!profile.overlayVisible && !editMode) return
        val w = width.toFloat()
        val h = height.toFloat()
        val alphaBase = (profile.opacity * 255f).toInt().coerceIn(30, 240)

        if (editMode) {
            fillPaint.color = Color.argb(60, 10, 14, 22)
            canvas.drawRect(0f, 0f, w, h, fillPaint)
            textPaint.textSize = 13f * dp
            textPaint.color = Color.rgb(246, 198, 103)
            canvas.drawText("EDIT MODE · Drag controls to move · Tap a control to resize/rebind", w * 0.5f, 28f * dp, textPaint)
        }

        for (c in profile.controls) {
            val active = activePointers.values.firstOrNull { it.control?.id == c.id }
            val latched = latchedButtons.contains(c.id)
            val useFloatOrigin = profile.floatingLeftStick && active != null &&
                (c.kind == ControlKind.STICK_WASD || c.kind == ControlKind.STICK_XINPUT_L)
            val cx = if (useFloatOrigin) active!!.originX else c.x * w
            val cy = if (useFloatOrigin) active!!.originY else c.y * h
            val sz = c.sizeDp * dp
            val r = sz * 0.5f
            val isPressed = active != null || latched

            if (c.kind == ControlKind.DPAD_ARROWS) {
                drawPointedDpad(canvas, cx, cy, r, alphaBase)
                continue
            }

            fillPaint.color = when {
                latched   -> Color.argb(min(225, alphaBase + 65), 46, 160, 108)
                isPressed -> Color.argb(min(225, alphaBase + 65), 224, 159, 62)
                else      -> Color.argb(alphaBase, 30, 34, 44)
            }
            strokePaint.color = when {
                editMode  -> Color.argb(230, 246, 198, 103)
                latched   -> Color.argb(220, 88, 224, 158)
                isPressed -> Color.argb(230, 255, 220, 140)
                else      -> Color.argb(min(150, alphaBase + 15), 180, 190, 206)
            }

            if (c.kind == ControlKind.STICK_WASD || c.kind == ControlKind.STICK_XINPUT_L || c.kind == ControlKind.STICK_XINPUT_R) {
                canvas.drawCircle(cx, cy, r, fillPaint)
                canvas.drawCircle(cx, cy, r, strokePaint)
                var kx = cx
                var ky = cy
                if (active != null) {
                    val dx = active.curX - cx
                    val dy = active.curY - cy
                    val d = hypot(dx.toDouble(), dy.toDouble()).toFloat()
                    val maxR = r * 0.52f
                    val sc = if (d > maxR) maxR / d else 1f
                    kx = cx + dx * sc
                    ky = cy + dy * sc
                }
                knobPaint.color = Color.argb(min(230, alphaBase + 55), 225, 232, 242)
                canvas.drawCircle(kx, ky, r * 0.34f, knobPaint)
            } else {
                when (c.shape) {
                    ButtonShape.ROUND_RECT -> {
                        val half = sz * 0.5f
                        tmpRect.set(cx - half, cy - half, cx + half, cy + half)
                        canvas.drawRoundRect(tmpRect, 10f * dp, 10f * dp, fillPaint)
                        canvas.drawRoundRect(tmpRect, 10f * dp, 10f * dp, strokePaint)
                    }
                    ButtonShape.PILL -> {
                        val hw = sz * 0.52f
                        val hh = sz * 0.25f
                        tmpRect.set(cx - hw, cy - hh, cx + hw, cy + hh)
                        canvas.drawRoundRect(tmpRect, hh, hh, fillPaint)
                        canvas.drawRoundRect(tmpRect, hh, hh, strokePaint)
                    }
                    ButtonShape.CIRCLE -> {
                        canvas.drawCircle(cx, cy, r, fillPaint)
                        canvas.drawCircle(cx, cy, r, strokePaint)
                    }
                }
                textPaint.color = Color.argb(min(245, alphaBase + 95), 240, 244, 250)
                textPaint.textSize = when (c.shape) {
                    ButtonShape.PILL -> 11f * dp
                    else -> (r * 0.44f).coerceIn(10f * dp, 14f * dp)
                }
                val ty = cy - (textPaint.descent() + textPaint.ascent()) * 0.5f
                canvas.drawText(c.label, cx, ty, textPaint)
            }
        }
    }
}
