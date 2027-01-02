package org.vita3k.emulator.data

import android.content.Context
import androidx.appcompat.app.AppCompatDelegate
import org.vita3k.emulator.R
import androidx.core.os.LocaleListCompat

data class UiLanguageOption(
    val tag: String,
    val labelRes: Int
)

object UiLanguages {
    private const val PREFS_NAME = "vita3k_frontend"
    private const val PREF_UI_LANGUAGE = "ui_language"

    val options: List<UiLanguageOption> = listOf(
        UiLanguageOption("", R.string.settings_ui_language_system_default),
        UiLanguageOption("en", R.string.settings_ui_language_english),
        UiLanguageOption("pt-BR", R.string.settings_lang_portuguese_br)
    )

    fun currentTag(context: Context): String =
        context.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
            .getString(PREF_UI_LANGUAGE, "") ?: ""

    fun applyStored(context: Context) {
        apply(currentTag(context))
    }

    fun applyAndPersist(context: Context, tag: String) {
        context.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
            .edit()
            .putString(PREF_UI_LANGUAGE, tag)
            .apply()
        apply(tag)
    }

    fun apply(tag: String) {
        val locales = if (tag.isBlank()) {
            LocaleListCompat.getEmptyLocaleList()
        } else {
            LocaleListCompat.forLanguageTags(tag)
        }
        AppCompatDelegate.setApplicationLocales(locales)
    }
}
