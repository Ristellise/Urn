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
    var x: Float,         // normalized 0..1
    var y: Float,         // normalized 0..1
    var sizeDp: Float,
    var actionType: ActionType = ActionType.KEY,
    var actionCode: Int = 0,
    var toggleHold: Boolean = false
)

data class TouchProfile(
    var preset: TouchPreset = TouchPreset.DIRECT_VN,
    var opacity: Float = 0.55f,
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

    fun controlsForPreset(preset: TouchPreset): MutableList<TouchControl> = when (preset) {
        TouchPreset.DIRECT_VN -> mutableListOf(
            TouchControl("vn_rmb",   "RMB",  ControlKind.BUTTON, 0.93f, 0.86f, 52f, ActionType.MOUSE_BTN, 2, false),
            TouchControl("vn_skip",  "Skip", ControlKind.BUTTON, 0.85f, 0.86f, 52f, ActionType.KEY, 0xA2, true),
            TouchControl("vn_space", "Next", ControlKind.BUTTON, 0.93f, 0.68f, 52f, ActionType.KEY, 0x20, false),
            TouchControl("vn_esc",   "Esc",  ControlKind.BUTTON, 0.93f, 0.14f, 44f, ActionType.KEY, 0x1B, false)
        )
        TouchPreset.WASD_LOOK -> mutableListOf(
            TouchControl("wasd",    "WASD",  ControlKind.STICK_WASD, 0.12f, 0.72f, 132f),
            TouchControl("shift",   "Run",   ControlKind.BUTTON, 0.06f, 0.42f, 48f, ActionType.KEY, 0xA0, true),
            TouchControl("ctrl",    "Crouch",ControlKind.BUTTON, 0.15f, 0.42f, 48f, ActionType.KEY, 0xA2, true),
            TouchControl("space",   "Jump",  ControlKind.BUTTON, 0.92f, 0.78f, 58f, ActionType.KEY, 0x20, false),
            TouchControl("e_btn",   "E",     ControlKind.BUTTON, 0.82f, 0.84f, 52f, ActionType.KEY, 'E'.code, false),
            TouchControl("lmb",     "LMB",   ControlKind.BUTTON, 0.83f, 0.63f, 54f, ActionType.MOUSE_BTN, 1, false),
            TouchControl("rmb",     "RMB",   ControlKind.BUTTON, 0.92f, 0.56f, 52f, ActionType.MOUSE_BTN, 2, false),
            TouchControl("tab",     "Tab",   ControlKind.BUTTON, 0.85f, 0.14f, 44f, ActionType.KEY, 0x09, false),
            TouchControl("esc",     "Esc",   ControlKind.BUTTON, 0.93f, 0.14f, 44f, ActionType.KEY, 0x1B, false)
        )
        TouchPreset.XINPUT_GAMEPAD -> mutableListOf(
            TouchControl("lstick",  "L",     ControlKind.STICK_XINPUT_L, 0.12f, 0.72f, 132f),
            TouchControl("rstick",  "R",     ControlKind.STICK_XINPUT_R, 0.74f, 0.78f, 108f),
            TouchControl("btn_a",   "A",     ControlKind.BUTTON, 0.90f, 0.82f, 52f, ActionType.XINPUT_BTN, 0x1000),
            TouchControl("btn_b",   "B",     ControlKind.BUTTON, 0.96f, 0.68f, 52f, ActionType.XINPUT_BTN, 0x2000),
            TouchControl("btn_x",   "X",     ControlKind.BUTTON, 0.84f, 0.68f, 52f, ActionType.XINPUT_BTN, 0x4000),
            TouchControl("btn_y",   "Y",     ControlKind.BUTTON, 0.90f, 0.54f, 52f, ActionType.XINPUT_BTN, 0x8000),
            TouchControl("lb",      "LB",    ControlKind.BUTTON, 0.08f, 0.34f, 48f, ActionType.XINPUT_BTN, 0x0100),
            TouchControl("lt",      "LT",    ControlKind.BUTTON, 0.16f, 0.34f, 48f, ActionType.XINPUT_TRIG, 0),
            TouchControl("rb",      "RB",    ControlKind.BUTTON, 0.85f, 0.34f, 48f, ActionType.XINPUT_BTN, 0x0200),
            TouchControl("rt",      "RT",    ControlKind.BUTTON, 0.93f, 0.34f, 48f, ActionType.XINPUT_TRIG, 1),
            TouchControl("back",    "Back",  ControlKind.BUTTON, 0.44f, 0.12f, 44f, ActionType.XINPUT_BTN, 0x0020),
            TouchControl("start",   "Start", ControlKind.BUTTON, 0.56f, 0.12f, 44f, ActionType.XINPUT_BTN, 0x0010)
        )
        TouchPreset.RPG_2D -> mutableListOf(
            TouchControl("dpad",    "DPad",  ControlKind.DPAD_ARROWS, 0.13f, 0.72f, 140f),
            TouchControl("btn_z",   "Z",     ControlKind.BUTTON, 0.91f, 0.78f, 56f, ActionType.KEY, 'Z'.code),
            TouchControl("btn_x",   "X",     ControlKind.BUTTON, 0.82f, 0.82f, 52f, ActionType.KEY, 'X'.code),
            TouchControl("btn_c",   "C",     ControlKind.BUTTON, 0.92f, 0.56f, 50f, ActionType.KEY, 'C'.code),
            TouchControl("btn_sh",  "Shift", ControlKind.BUTTON, 0.83f, 0.60f, 48f, ActionType.KEY, 0xA0, true),
            TouchControl("btn_esc", "Esc",   ControlKind.BUTTON, 0.93f, 0.14f, 44f, ActionType.KEY, 0x1B)
        )
    }

    fun loadProfile(file: File, defaultPreset: TouchPreset): TouchProfile {
        if (!file.isFile) {
            return TouchProfile(preset = defaultPreset, controls = controlsForPreset(defaultPreset))
        }
        return try {
            val o = JSONObject(file.readText())
            val preset = runCatching { TouchPreset.valueOf(o.optString("preset")) }.getOrDefault(defaultPreset)
            val p = TouchProfile(
                preset = preset,
                opacity = o.optDouble("opacity", 0.55).toFloat().coerceIn(0.15f, 0.95f),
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
                            sizeDp = c.optDouble("sizeDp", 52.0).toFloat().coerceIn(32f, 180f),
                            actionType = runCatching { ActionType.valueOf(c.optString("actionType")) }.getOrDefault(ActionType.KEY),
                            actionCode = c.optInt("actionCode", 0),
                            toggleHold = c.optBoolean("toggleHold", false)
                        )
                    )
                }
            } else {
                p.controls.addAll(controlsForPreset(preset))
            }
            p
        } catch (_: Throwable) {
            TouchProfile(preset = defaultPreset, controls = controlsForPreset(defaultPreset))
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
