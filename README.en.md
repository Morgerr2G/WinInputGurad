# YinputGuard

[简体中文](README.md) | **English**

A Chinese/English input mode keeper for Microsoft Pinyin on Windows 11 x64, built with C++20 and Win32.

Choose a target mode using a keyboard shortcut or the system tray. YinputGuard then attempts to synchronize the focused input field with that mode. It supports pausing control, custom shortcuts, startup at sign-in, and optional support for elevated applications.

## Usage

1. Place `YinputGuard.exe` and `YinputGuard.ImeBridge.dll` in the same writable directory, then run the EXE.
2. Press **Ctrl + Space** to switch between Chinese and English. You can also switch modes or pause control from the tray menu.
3. Double-click the tray icon to open settings, change the shortcut, or manage exclusions.

The tray labels “中” (Chinese) and “英” (English) show the target mode. Green means the most recent synchronization was verified; orange means waiting or not synchronized. “停” means paused, “免” means the current app is excluded, and “!” indicates an exclusion list could not be loaded.

Preferences are stored in `YinputGuard.ini` next to the EXE. Startup at sign-in and administrator compatibility are disabled by default. Running on another PC may require the Microsoft Visual C++ x64 Redistributable.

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

Requires MSVC with C++20 support, the Windows SDK, CMake 3.24+, and Ninja. Open an **x64 Native Tools Command Prompt for Visual Studio**, navigate to the project directory, and run:

```powershell
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
```

The application and bridge DLL are generated in `build`. Alternatively, use the [build script](tools/build.ps1). The bridge integration test creates a separate test window; it is skipped if another production instance is running or the test cannot obtain focus.

## Compatibility

- Targets Windows 11 x64, x64 applications, and Microsoft Pinyin. x86, ARM64, and other input methods are not currently supported.
- Elevated applications require the administrator compatibility option. Compatibility with games, remote desktop sessions, and individual applications still needs verification.
- Automatic synchronization waits while a Pinyin composition is active. A manual switch first attempts to cancel the composition, then changes the mode.
- Switching and synchronization are asynchronous, so the first keystroke immediately after switching applications is not guaranteed to use the target mode. Failed synchronization is reported rather than forcing a change.
- The production application does not simulate keystrokes or read entered text or Pinyin composition text.
