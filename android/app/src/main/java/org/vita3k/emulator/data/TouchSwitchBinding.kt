package org.vita3k.emulator.data

import android.content.Context
import android.view.KeyEvent

internal object TouchSwitchBinding {
    private const val PREFS_NAME = "controller_shortcuts"
    private const val KEY = "touchscreen_switch_key"
    const val UNASSIGNED = KeyEvent.KEYCODE_UNKNOWN

    fun load(context: Context): Int = preferences(context).getInt(KEY, UNASSIGNED)

    fun save(context: Context, keyCode: Int) {
        preferences(context).edit().putInt(KEY, keyCode).apply()
    }

    fun accepts(event: KeyEvent): Boolean =
        event.keyCode != UNASSIGNED && event.keyCode != KeyEvent.KEYCODE_BACK &&
            event.flags and (KeyEvent.FLAG_SOFT_KEYBOARD or KeyEvent.FLAG_FALLBACK) == 0

    private fun preferences(context: Context) =
        context.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
}
