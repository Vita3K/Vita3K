package org.vita3k.emulator.ui.screens.settings

import android.content.Context
import androidx.compose.runtime.Composable
import androidx.compose.ui.res.stringResource
import org.vita3k.emulator.R
import org.vita3k.emulator.data.EmulatorConfig

internal enum class HardwareProfile(val key: String) {
    Light("light"),
    Moderate("moderate"),
    Heavy("heavy");

    fun applyTo(config: EmulatorConfig, renderer: String): EmulatorConfig = config.copy().apply {
        // Keep the Android-side performance optimizations enabled in every profile.
        cpuOpt = true
        asyncPipelineCompilation = true
        shaderCache = true
        textureCache = true
        when (this@HardwareProfile) {
            Light -> {
                resolutionMultiplier = 0.75f
                screenFilter = "Bilinear"
                anisotropicFiltering = 1
                highAccuracy = false
            }
            Moderate -> {
                resolutionMultiplier = 1.0f
                screenFilter = "Bilinear"
                anisotropicFiltering = 1
                highAccuracy = false
            }
            Heavy -> {
                resolutionMultiplier = 2.0f
                screenFilter = if (renderer.equals("Vulkan", ignoreCase = true)) "FSR" else "Bicubic"
                anisotropicFiltering = 8
                highAccuracy = false
            }
        }
    }

    companion object {
        fun fromKey(key: String?): HardwareProfile =
            entries.firstOrNull { it.key == key } ?: Moderate
    }
}

internal object HardwareProfileStore {
    private const val PREFS = "hardware_profile"
    private const val KEY_PROFILE = "selected_profile"

    fun load(context: Context): HardwareProfile =
        HardwareProfile.fromKey(
            context.applicationContext.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
                .getString(KEY_PROFILE, HardwareProfile.Moderate.key)
        )

    fun save(context: Context, profile: HardwareProfile) {
        context.applicationContext.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
            .edit()
            .putString(KEY_PROFILE, profile.key)
            .apply()
    }
}

@Composable
internal fun HardwareProfileSettingsSection(
    profile: HardwareProfile,
    onProfileSelected: (HardwareProfile) -> Unit,
    onShowHelp: (SettingsHelpEntry) -> Unit
) {
    val options = listOf(
        stringResource(R.string.settings_hardware_profile_light),
        stringResource(R.string.settings_hardware_profile_moderate),
        stringResource(R.string.settings_hardware_profile_heavy)
    )
    val descriptions = listOf(
        stringResource(R.string.settings_hardware_profile_light_desc),
        stringResource(R.string.settings_hardware_profile_moderate_desc),
        stringResource(R.string.settings_hardware_profile_heavy_desc)
    )
    SettingsSectionCard(
        title = stringResource(R.string.settings_hardware_profile_title),
        summary = stringResource(R.string.settings_hardware_profile_summary),
        onShowHelp = onShowHelp
    ) {
        SettingsChoiceSelector(
            title = stringResource(R.string.settings_tab_hardware_profile),
            options = options,
            selectedIndex = profile.ordinal,
            onSelected = { onProfileSelected(HardwareProfile.entries[it]) },
            summary = descriptions[profile.ordinal],
            onShowHelp = onShowHelp
        )
        SettingsNote(text = stringResource(R.string.settings_hardware_profile_restart_note))
    }
}
