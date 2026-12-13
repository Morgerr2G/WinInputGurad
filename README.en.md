# YinputGuard

[简体中文](README.md) | **English**

A Chinese/English input mode keeper for Microsoft Pinyin on Windows 11 x64, built with C++20 and Win32.

Choose a target mode using a keyboard shortcut or the system tray. YinputGuard then attempts to synchronize the focused input field with that mode. It supports pausing control, custom shortcuts, startup at sign-in, and optional support for elevated applications.

## Usage

1. Run the installer, or extract the complete portable ZIP into a fixed writable directory and run `YinputGuard.exe`. Both packages provide the same features.
2. Press **Ctrl + Space** to switch between Chinese and English. You can also switch modes or pause control from the tray menu.
3. Double-click the tray icon to open settings, change the shortcut, or manage exclusions.

The tray labels “中” (Chinese) and “英” (English) show the target mode. Green means the most recent synchronization was verified; orange means waiting or not synchronized. “停” means paused, “免” means the current app is excluded, and “!” indicates an exclusion list could not be loaded.

A persistent tray identity keeps state changes and privilege transitions on the same icon.

Preferences are stored in `YinputGuard.ini` next to the EXE. Startup at sign-in and administrator compatibility are disabled by default. Running on another PC may require the Microsoft Visual C++ x64 Redistributable.

After upgrading or moving the app, use “更新为当前程序” (Update to current program) in settings if the startup entry still points to the old location. This takes effect immediately and is not undone by cancelling other settings. You can also keep the old entry and change other preferences.

The correct bridge is selected automatically for 32-bit and 64-bit applications. The 32-bit helper starts on demand with the same privileges as the main application. Missing companion files are reported without forcing an input mode change.

## Installation and upgrades

- **Installer**: installs for the current user, defaults to `%LocalAppData%\Programs\YinputGuard`, and allows another local directory. Setup does not request administrator privileges.
- Upgrades reuse the previous installation directory and preserve configuration. Changing directories migrates the INI, exclusion lists, and a startup entry verified to belong to the previous installation. Conflicting configuration stops migration.
- Uninstall offers “完全卸载” (complete uninstall, the default) or “保留配置” (keep configuration). Complete uninstall removes only this app's INI, logs, and known exclusion files; other files you added are preserved. Silent uninstall defaults to complete removal; add `/KEEPDATA=1` to retain configuration.
- Setup removes this app's legacy tray records and only cleans up registered old installation files. It does not delete manually extracted portable directories. Exit YinputGuard from its tray menu before installing or uninstalling.
- **Portable ZIP**: does not check or migrate previous installations. For upgrades, keep `data` and `YinputGuard.ini` and replace only the four runtime files: `YinputGuard.exe`, `YinputGuard.ImeBridge.dll`, `YinputGuard.BridgeHost32.exe`, and `YinputGuard.ImeBridge32.dll`.

When first switching to the installer, selecting the existing portable directory preserves its configuration. If you choose a different directory, copy `data` and the INI yourself; Setup does not guess their source.

## Exclusion lists

YinputGuard attempts to manage standard desktop applications by default. The two files below are stored in the `data` directory next to the EXE. **An application matching either list is excluded from control.** Empty lists are created on first launch. Edit them in settings or as UTF-8 JSON; saved changes take effect in about one second.

**`WhiteListProcess.json`: exclude by process filename, affecting every app with that executable name.**

```json
{
  "version": 1,
  "excluded_processes": ["game.exe"]
}
```

**`WhiteListExecute.json`: exclude by the executable's absolute path.**

```json
{
  "version": 1,
  "excluded_executables": ["D:/Apps/Editor/Editor.exe"]
}
```

Matching is case-insensitive and does not support wildcards. Paths must be drive-qualified absolute paths or UNC paths. Escape backslashes as `\\` in JSON. An empty array excludes nothing.

Each list is saved independently of the main settings. If either file is invalid or missing, control is suspended and the hotkey is released until the files are valid again. When upgrading, keep `data` and the INI file and replace only the EXE and DLL. The legacy `whitelist.json` is migrated automatically; a conflict is reported if both the old and new process-list files exist.

## Building

Requires PowerShell 7.2+, the MSVC x86/x64 C++ tools, the Windows SDK, and Visual Studio's CMake/Ninja tools. Use the [build script](tools/build.ps1) to build both architectures. Adjust these paths to match your installation:

```powershell
pwsh -File .\tools\build.ps1 -BuildDirectory C:\Build\YinputGuard `
  -VisualStudioRoot "C:\Program Files\Microsoft Visual Studio\2022\Community" `
  -WindowsSdkRoot "C:\Program Files (x86)\Windows Kits\10" -Test
```

The four runtime files are placed in the specified build directory; 32-bit build artifacts stay in its `x86` subdirectory. Direct CMake builds need `YIG_X86_COMPONENTS_DIRECTORY` pointing to prebuilt 32-bit components. Bridge integration tests create separate test windows; they are skipped if another production instance is running or the tests cannot obtain focus.

Use Inno Setup 7 and the [packaging script](tools/package.ps1) to generate a portable ZIP and a Setup EXE. Keep build, packaging work, and output directories outside the source tree:

```powershell
pwsh -File .\tools\package.ps1 -BuildDirectory C:\Build\YinputGuard `
  -InnoSetupCompiler "C:\Tools\InnoSetup\ISCC.exe" `
  -WorkDirectory C:\Build\YinputGuard-package -PackageDirectory C:\Releases `
  -Version 0.5.2
```

Run installer integration tests with `tests/installer_tests.ps1`, supplying absolute paths for `-BuildDirectory`, `-InnoSetupCompiler`, and `-TestDirectory`. Tests use a separate installation identity and registry paths and do not launch the production app.

## Compatibility

- Targets Windows 11 x64, 32-bit/64-bit applications, and Microsoft Pinyin. ARM64 and other input methods are not currently supported.
- Elevated applications require the administrator compatibility option. Compatibility with games, remote desktop sessions, and individual applications still needs verification.
- After opening Windows Search with the Windows key, use the configured shortcut to switch Microsoft Pinyin. In the search field, only an explicit shortcut can change the system mode. If the search field or the Windows taskbar mode indicator is unavailable, the tray reports that the mode is unverified.
- Automatic synchronization waits while a Pinyin composition is active. A manual switch first attempts to cancel the composition, then changes the mode.
- Switching and synchronization are asynchronous, so the first keystroke immediately after switching applications is not guaranteed to use the target mode. Failed synchronization is reported rather than forcing a change.
- In Windows Search, the shortcut toggles the mode currently shown for the search field. If a Pinyin composition is active, the app sends one Escape after the shortcut is released. Committed text stays in place. The app sets the mode through the editor's IME window and checks the taskbar indicator while keyboard focus stays in the search field. It does not read the search text or composition text.
