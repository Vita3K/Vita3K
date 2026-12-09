# Optional firmware startup presentation

Enable the visual startup sequence in Settings > Emulator by clearing **Disable Firmware Boot Animation**.
The setting is stored as show-firmware-startup in config.yml (disabled by default).
For a one-process override, use --show-firmware-startup or --skip-startup.
These flags are mutually exclusive and do not alter the saved setting.

The animation reads images from locally installed firmware; it does not execute a bootloader.
The supplementary vector marks are attributed in data/startup-logos/SOURCES.md.
No firmware or game content is bundled.

Windows: both SDL and Qt present in the actual game window, before initializing its renderer.
Linux/macOS: Qt uses an in-process dialog; the SDL direct frontend has no startup presentation yet.
Missing or invalid startup artwork should not prevent launching a game.
Shader progress displays only for an actual cached shader precompilation.
Audio changes address startup discontinuities and stream synchronization; they do not implement missing NGS effects.
