package moe.shinon71.urn.touch

import org.json.JSONArray
import org.json.JSONObject
import java.io.File

enum class TouchPreset(val displayName: String) {
    DIRECT_VN("Direct Touch / VN"),
    WASD_LOOK("PC WASD + 3D Look"),
    XINPUT_GAMEPAD("Xbox XInput Gamepad"),
    RPG_2D("2D / RPG Arrows")
}

enum class ControlKind {
    STICK_WASD,
    STICK_XINPUT_L,
    STICK_XINPUT_R,
    DPAD_ARROWS,
    BUTTON
}

enum class ButtonShape {
    CIRCLE,
    ROUND_RECT, // crisp rounded square (RPG / VN clusters)
    PILL        // slim horizontal pill (LB/LT/RB/RT/Back/Start)
}

enum class ActionType {
    KEY,          // code = Win32 VK_*
    MOUSE_BTN,    // code = 1(LMB), 2(RMB), 3(MMB)
    MOUSE_WHEEL,  // code = +120 / -120
    XINPUT_BTN,   // code = XINPUT_GAMEPAD_* bitmask
    XINPUT_TRIG   // code = 0(LT), 1(RT)
}

data class TouchControl(
    val id: String,
    var label: String,
    val kind: ControlKind,
    var x: Float,         // normalized 0..1 (computed symmetrically in dp on preset init!)
    var y: Float,         // normalized 0..1
    var sizeDp: Float,
    var actionType: ActionType = ActionType.KEY,
    var actionCode: Int = 0,
    var toggleHold: Boolean = false,
    var shape: ButtonShape = ButtonShape.CIRCLE
)

data class TouchProfile(
    var preset: TouchPreset = TouchPreset.DIRECT_VN,
    var opacity: Float = 0.52f,
    var lookSensitivity: Float = 1.4f,
    var floatingLeftStick: Boolean = true,
    var outerRingSprint: Boolean = true,
    var haptics: Boolean = true,
    var overlayVisible: Boolean = true,
    val controls: MutableList<TouchControl> = mutableListOf()
)

data class RebindOption(val label: String, val type: ActionType, val code: Int)

object TouchDefaults {
    val rebindCatalog: List<RebindOption> = listOf(
        RebindOption("Space", ActionType.KEY, 0x20),
        RebindOption("Shift", ActionType.KEY, 0xA0),
        RebindOption("Ctrl", ActionType.KEY, 0xA2),
        RebindOption("Alt", ActionType.KEY, 0xA4),
        RebindOption("Tab", ActionType.KEY, 0x09),
        RebindOption("Esc", ActionType.KEY, 0x1B),
        RebindOption("Enter", ActionType.KEY, 0x0D),
        RebindOption("E", ActionType.KEY, 'E'.code),
        RebindOption("F", ActionType.KEY, 'F'.code),
        RebindOption("Q", ActionType.KEY, 'Q'.code),
        RebindOption("R", ActionType.KEY, 'R'.code),
        RebindOption("I", ActionType.KEY, 'I'.code),
        RebindOption("M", ActionType.KEY, 'M'.code),
        RebindOption("Z", ActionType.KEY, 'Z'.code),
        RebindOption("X", ActionType.KEY, 'X'.code),
        RebindOption("C", ActionType.KEY, 'C'.code),
        RebindOption("LMB", ActionType.MOUSE_BTN, 1),
        RebindOption("RMB", ActionType.MOUSE_BTN, 2),
        RebindOption("Wheel Up", ActionType.MOUSE_WHEEL, 120),
        RebindOption("Wheel Dn", ActionType.MOUSE_WHEEL, -120),
        RebindOption("Xbox A", ActionType.XINPUT_BTN, 0x1000),
        RebindOption("Xbox B", ActionType.XINPUT_BTN, 0x2000),
        RebindOption("Xbox X", ActionType.XINPUT_BTN, 0x4000),
        RebindOption("Xbox Y", ActionType.XINPUT_BTN, 0x8000),
        RebindOption("LB", ActionType.XINPUT_BTN, 0x0100),
        RebindOption("RB", ActionType.XINPUT_BTN, 0x0200),
        RebindOption("LT", ActionType.XINPUT_TRIG, 0),
        RebindOption("RT", ActionType.XINPUT_TRIG, 1),
        RebindOption("Start", ActionType.XINPUT_BTN, 0x0010),
        RebindOption("Back", ActionType.XINPUT_BTN, 0x0020)
    )

    // Computes pixel-symmetrical layouts in dp for the exact screen dimensions (wDp x hDp),
    // eliminating horizontal stretching across 16:9 / 20:9 / 21:9 devices!
    fun controlsForPreset(preset: TouchPreset, wDp: Float = 860f, hDp: Float = 400f): MutableList<TouchControl> {
        val w = wDp.coerceAtLeast(480f)
        val h = hDp.coerceAtLeast(280f)
        fun nx(dpFromLeft: Float) = (dpFromLeft / w).coerceIn(0.03f, 0.97f)
        fun nxR(dpFromRight: Float) = ((w - dpFromRight) / w).coerceIn(0.03f, 0.97f)
        fun ny(dpFromTop: Float) = (dpFromTop / h).coerceIn(0.05f, 0.95f)
        fun nyB(dpFromBottom: Float) = ((h - dpFromBottom) / h).coerceIn(0.05f, 0.95f)

        return when (preset) {
            TouchPreset.DIRECT_VN -> {
                val cell = 54f
                val gap = 10f
                val r1 = 42f
                val r2 = r1 + cell + gap
                val b1 = 44f
                val b2 = b1 + cell + gap
                mutableListOf(
                    TouchControl("vn_skip",  "SKIP",  ControlKind.BUTTON, nxR(r2), nyB(b2), cell, ActionType.KEY, 0xA2, true, ButtonShape.ROUND_RECT),
                    TouchControl("vn_next",  "NEXT",  ControlKind.BUTTON, nxR(r1), nyB(b2), cell, ActionType.KEY, 0x20, false, ButtonShape.ROUND_RECT),
                    TouchControl("vn_esc",   "ESC",   ControlKind.BUTTON, nxR(r2), nyB(b1), cell, ActionType.KEY, 0x1B, false, ButtonShape.ROUND_RECT),
                    TouchControl("vn_rmb",   "RMB",   ControlKind.BUTTON, nxR(r1), nyB(b1), cell, ActionType.MOUSE_BTN, 2, false, ButtonShape.ROUND_RECT)
                )
            }
            TouchPreset.RPG_2D -> {
                val cell = 54f
                val gap = 12f
                val r1 = 46f
                val r2 = r1 + cell + gap
                val b1 = 48f
                val b2 = b1 + cell + gap
                mutableListOf(
                    TouchControl("dpad",     "DPAD",  ControlKind.DPAD_ARROWS, nx(98f), nyB(98f), 136f),
                    TouchControl("btn_ent",  "ENTER", ControlKind.BUTTON, nxR(r2), nyB(b2), cell, ActionType.KEY, 0x0D, false, ButtonShape.CIRCLE),
                    TouchControl("btn_esc",  "ESC",   ControlKind.BUTTON, nxR(r1), nyB(b2), cell, ActionType.KEY, 0x1B, false, ButtonShape.CIRCLE),
                    TouchControl("btn_z",    "Z",     ControlKind.BUTTON, nxR(r2), nyB(b1), cell, ActionType.KEY, 'Z'.code, false, ButtonShape.CIRCLE),
                    TouchControl("btn_x",    "X",     ControlKind.BUTTON, nxR(r1), nyB(b1), cell, ActionType.KEY, 'X'.code, false, ButtonShape.CIRCLE)
                )
            }
            TouchPreset.WASD_LOOK -> {
                val cell = 52f
                val gap = 12f
                val r1 = 48f
                val r2 = r1 + cell + gap
                val b1 = 48f
                val b2 = b1 + cell + gap
                mutableListOf(
                    TouchControl("wasd",    "WASD",  ControlKind.STICK_WASD, nx(96f), nyB(98f), 118f),
                    TouchControl("run",     "SHIFT", ControlKind.BUTTON, nx(62f), ny(118f), 58f, ActionType.KEY, 0xA0, true, ButtonShape.PILL),
                    TouchControl("crouch",  "CTRL",  ControlKind.BUTTON, nx(130f), ny(118f), 58f, ActionType.KEY, 0xA2, true, ButtonShape.PILL),
                    TouchControl("lmb",     "LMB",   ControlKind.BUTTON, nxR(r2), nyB(b2), cell, ActionType.MOUSE_BTN, 1, false, ButtonShape.CIRCLE),
                    TouchControl("rmb",     "RMB",   ControlKind.BUTTON, nxR(r1), nyB(b2), cell, ActionType.MOUSE_BTN, 2, false, ButtonShape.CIRCLE),
                    TouchControl("e_btn",   "E",     ControlKind.BUTTON, nxR(r2), nyB(b1), cell, ActionType.KEY, 'E'.code, false, ButtonShape.CIRCLE),
                    TouchControl("space",   "JUMP",  ControlKind.BUTTON, nxR(r1), nyB(b1), cell, ActionType.KEY, 0x20, false, ButtonShape.CIRCLE),
                    TouchControl("tab",     "TAB",   ControlKind.BUTTON, nx(w * 0.5f - 38f), ny(28f), 54f, ActionType.KEY, 0x09, false, ButtonShape.PILL),
                    TouchControl("esc",     "ESC",   ControlKind.BUTTON, nx(w * 0.5f + 38f), ny(28f), 54f, ActionType.KEY, 0x1B, false, ButtonShape.PILL)
                )
            }
            TouchPreset.XINPUT_GAMEPAD -> {
                // True equilateral diamond in dp (dx == dy == 46dp), mirrored sticks & slim shoulder pills!
                val dCenterX = w - 96f
                val dCenterY = h - 102f
                val dRad = 46f
                mutableListOf(
                    TouchControl("lstick",  "L",     ControlKind.STICK_XINPUT_L, nx(96f), nyB(102f), 116f),
                    TouchControl("rstick",  "R",     ControlKind.STICK_XINPUT_R, nxR(230f), nyB(86f), 96f),
                    TouchControl("btn_y",   "Y",     ControlKind.BUTTON, nx(dCenterX), ny(dCenterY - dRad), 44f, ActionType.XINPUT_BTN, 0x8000, false, ButtonShape.CIRCLE),
                    TouchControl("btn_a",   "A",     ControlKind.BUTTON, nx(dCenterX), ny(dCenterY + dRad), 44f, ActionType.XINPUT_BTN, 0x1000, false, ButtonShape.CIRCLE),
                    TouchControl("btn_x",   "X",     ControlKind.BUTTON, nx(dCenterX - dRad), ny(dCenterY), 44f, ActionType.XINPUT_BTN, 0x4000, false, ButtonShape.CIRCLE),
                    TouchControl("btn_b",   "B",     ControlKind.BUTTON, nx(dCenterX + dRad), ny(dCenterY), 44f, ActionType.XINPUT_BTN, 0x2000, false, ButtonShape.CIRCLE),
                    // Symmetrical slim shoulder pills
                    TouchControl("lt",      "LT",    ControlKind.BUTTON, nx(60f),  ny(96f),  58f, ActionType.XINPUT_TRIG, 0, false, ButtonShape.PILL),
                    TouchControl("lb",      "LB",    ControlKind.BUTTON, nx(128f), ny(96f),  58f, ActionType.XINPUT_BTN, 0x0100, false, ButtonShape.PILL),
                    TouchControl("rb",      "RB",    ControlKind.BUTTON, nxR(128f), ny(96f), 58f, ActionType.XINPUT_BTN, 0x0200, false, ButtonShape.PILL),
                    TouchControl("rt",      "RT",    ControlKind.BUTTON, nxR(60f),  ny(96f), 58f, ActionType.XINPUT_TRIG, 1, false, ButtonShape.PILL),
                    // Symmetrical centered top utility pills
                    TouchControl("back",    "BACK",  ControlKind.BUTTON, nx(w * 0.5f - 40f), ny(28f), 58f, ActionType.XINPUT_BTN, 0x0020, false, ButtonShape.PILL),
                    TouchControl("start",   "START", ControlKind.BUTTON, nx(w * 0.5f + 40f), ny(28f), 58f, ActionType.XINPUT_BTN, 0x0010, false, ButtonShape.PILL)
                )
            }
        }
    }

    fun loadProfile(file: File, defaultPreset: TouchPreset, wDp: Float, hDp: Float): TouchProfile {
        if (!file.isFile) {
            return TouchProfile(preset = defaultPreset, controls = controlsForPreset(defaultPreset, wDp, hDp))
        }
        return try {
            val o = JSONObject(file.readText())
            val preset = runCatching { TouchPreset.valueOf(o.optString("preset")) }.getOrDefault(defaultPreset)
            val p = TouchProfile(
                preset = preset,
                opacity = o.optDouble("opacity", 0.52).toFloat().coerceIn(0.15f, 0.95f),
                lookSensitivity = o.optDouble("lookSensitivity", 1.4).toFloat().coerceIn(0.3f, 4.0f),
                floatingLeftStick = o.optBoolean("floatingLeftStick", true),
                outerRingSprint = o.optBoolean("outerRingSprint", true),
                haptics = o.optBoolean("haptics", true),
                overlayVisible = o.optBoolean("overlayVisible", true)
            )
            val arr = o.optJSONArray("controls")
            if (arr != null && arr.length() > 0) {
                for (i in 0 until arr.length()) {
                    val c = arr.getJSONObject(i)
                    p.controls.add(
                        TouchControl(
                            id = c.optString("id", "c_$i"),
                            label = c.optString("label", "Btn"),
                            kind = runCatching { ControlKind.valueOf(c.optString("kind")) }.getOrDefault(ControlKind.BUTTON),
                            x = c.optDouble("x", 0.5).toFloat().coerceIn(0.03f, 0.97f),
                            y = c.optDouble("y", 0.5).toFloat().coerceIn(0.05f, 0.95f),
                            sizeDp = c.optDouble("sizeDp", 50.0).toFloat().coerceIn(32f, 180f),
                            actionType = runCatching { ActionType.valueOf(c.optString("actionType")) }.getOrDefault(ActionType.KEY),
                            actionCode = c.optInt("actionCode", 0),
                            toggleHold = c.optBoolean("toggleHold", false),
                            shape = runCatching { ButtonShape.valueOf(c.optString("shape")) }.getOrDefault(ButtonShape.CIRCLE)
                        )
                    )
                }
            } else {
                p.controls.addAll(controlsForPreset(preset, wDp, hDp))
            }
            p
        } catch (_: Throwable) {
            TouchProfile(preset = defaultPreset, controls = controlsForPreset(defaultPreset, wDp, hDp))
        }
    }

    fun saveProfile(file: File, p: TouchProfile) {
        try {
            file.parentFile?.mkdirs()
            val arr = JSONArray()
            for (c in p.controls) {
                arr.put(JSONObject().apply {
                    put("id", c.id)
                    put("label", c.label)
                    put("kind", c.kind.name)
                    put("x", c.x.toDouble())
                    put("y", c.y.toDouble())
                    put("sizeDp", c.sizeDp.toDouble())
                    put("actionType", c.actionType.name)
                    put("actionCode", c.actionCode)
                    put("toggleHold", c.toggleHold)
                    put("shape", c.shape.name)
                })
            }
            val root = JSONObject().apply {
                put("preset", p.preset.name)
                put("opacity", p.opacity.toDouble())
                put("lookSensitivity", p.lookSensitivity.toDouble())
                put("floatingLeftStick", p.floatingLeftStick)
                put("outerRingSprint", p.outerRingSprint)
                put("haptics", p.haptics)
                put("overlayVisible", p.overlayVisible)
                put("controls", arr)
            }
            file.writeText(root.toString(2))
        } catch (_: Throwable) {
        }
    }
}
