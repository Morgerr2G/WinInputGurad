# YinputGuard

**简体中文** | [English](README.en.md)

Windows 11 x64 微软拼音中英文状态保持工具，使用 C++20 和 Win32 开发。

通过快捷键或托盘切换中英文目标，并自动同步当前输入窗口。支持暂停控制、自定义快捷键、开机启动和管理员程序兼容。

## 使用

1. 运行安装包，或将便携 ZIP 完整解压到固定的可写目录后运行 `YinputGuard.exe`。两种版本功能相同。
2. 默认按 **Ctrl + 空格** 切换中英文，也可通过托盘菜单切换或暂停。
3. 双击托盘打开设置，修改快捷键或管理排除名单。

托盘“中／英”表示目标状态，绿色表示最近一次同步已验证，橙色表示等待或未同步。“停”表示暂停，“免”表示当前程序已排除，“!” 表示名单加载失败。

程序使用固定托盘标识，状态变化和权限切换共用同一个图标。

偏好保存在程序目录的 `YinputGuard.ini`。开机启动和管理员兼容默认关闭；首次运行其他电脑时可能需要安装 Microsoft Visual C++ x64 运行库。

升级或移动程序后，若自启动仍指向旧位置，可在设置中点击“更新为当前程序”，立即更新启动路径。取消其他设置不会撤销这次更新；保留旧启动项也不影响修改其他选项。

自动适配 32 位和 64 位应用，无需手动选择。32 位辅助进程按需启动，使用与主程序相同的权限；缺少辅助文件时会提示无法控制，不会强行切换。

## 安装与升级

- **安装包**：仅安装给当前用户，默认目录为 `%LocalAppData%\Programs\YinputGuard`，可自选本地目录；安装时不主动申请管理员权限。
- 再次安装时沿用上次安装目录，保留配置。更换目录时迁移 INI、排除名单和可确认属于旧安装的自启动项；配置冲突会停止迁移。
- 卸载时可选“完全卸载”（默认）或“保留配置”。完全卸载只清除本程序的 INI、日志和已知名单文件；手动放入的其他文件会保留。静默卸载默认完全卸载，添加 `/KEEPDATA=1` 可保留配置。
- 安装器清理本软件旧版托盘记录，只处理已登记的旧安装文件，不删除手动解压的便携目录。安装或卸载前请从托盘退出程序。
- **便携包**：不检查或迁移旧安装。升级时保留 `data` 和 `YinputGuard.ini`，只替换四个运行文件：`YinputGuard.exe`、`YinputGuard.ImeBridge.dll`、`YinputGuard.BridgeHost32.exe`、`YinputGuard.ImeBridge32.dll`。

首次改用安装包时，选择原便携目录可保留其中的配置；选择其他目录时需自行复制 `data` 和 INI，安装器不会猜测配置来源。

## 排除名单

程序默认尝试控制所有普通桌面应用。两份名单位于程序目录的 `data` 文件夹，**命中任意一份的程序不受控制**。首次启动生成空名单，可在设置中增删，也可手动编辑 UTF-8 JSON，保存后约 1 秒生效。

**`WhiteListProcess.json`：按进程文件名排除，同名程序都会生效。**

```json
{
  "version": 1,
  "excluded_processes": ["game.exe"]
}
```

**`WhiteListExecute.json`：按可执行文件绝对路径排除。**

```json
{
  "version": 1,
  "excluded_executables": ["D:/Apps/Editor/Editor.exe"]
}
```

匹配不区分大小写，不支持通配符。路径必须是盘符绝对路径或 UNC 路径；JSON 中使用反斜杠时需写成 `\\`。空数组表示不排除任何程序。

名单保存独立于主设置。任一文件损坏或缺失时，工具暂缓控制并释放热键，修复后自动恢复。升级时保留 `data` 和 INI，只替换 EXE、DLL；旧版 `whitelist.json` 会自动迁移，新旧文件并存时会提示冲突。

## 构建

需要 PowerShell 7.2+、MSVC 的 x86/x64 C++ 工具、Windows SDK，以及 Visual Studio 的 CMake/Ninja 工具。用 [构建脚本](tools/build.ps1) 一次构建两种架构，以下路径按实际安装位置替换：

```powershell
pwsh -File .\tools\build.ps1 -BuildDirectory C:\Build\YinputGuard `
  -VisualStudioRoot "C:\Program Files\Microsoft Visual Studio\2022\Community" `
  -WindowsSdkRoot "C:\Program Files (x86)\Windows Kits\10" -Test
```

四个运行文件输出到指定构建目录，32 位中间产物位于其 `x86` 子目录。直接配置 CMake 时，需要通过 `YIG_X86_COMPONENTS_DIRECTORY` 提供已构建的 32 位组件。桥接集成测试会创建独立测试窗口；已有正式实例运行或无法取得焦点时，该组测试会跳过。

使用 Inno Setup 7 和[打包脚本](tools/package.ps1) 生成便携 ZIP 与安装 EXE。构建、打包工作目录和输出目录均放在源码目录外：

```powershell
pwsh -File .\tools\package.ps1 -BuildDirectory C:\Build\YinputGuard `
  -InnoSetupCompiler "C:\Tools\InnoSetup\ISCC.exe" `
  -WorkDirectory C:\Build\YinputGuard-package -PackageDirectory C:\Releases `
  -Version 0.5.2
```

安装器集成测试入口为 `tests/installer_tests.ps1`，参数为 `-BuildDirectory`、`-InnoSetupCompiler` 和 `-TestDirectory`（均为绝对路径）。测试使用独立安装标识和注册表路径，不启动正式程序。

## 兼容范围

- 当前面向 Windows 11 x64、32 位／64 位应用和微软拼音；ARM64 及其他输入法暂不支持。
- 管理员程序需开启“管理员程序兼容”；游戏、远程桌面及不同应用的兼容性仍需验证。
- 按 Win 打开搜索后，可用本程序的快捷键切换微软拼音。程序读取 Windows 任务栏“中／英”的实际状态，在搜索框中只响应主动快捷键。系统模式按钮或搜索输入框无法识别时会显示未同步。
- 自动同步遇到未完成的拼音组合会等待；主动切换会先尝试取消组合，再切换模式。
- 切换和同步存在延迟，不能保证应用切换瞬间的第一键。同步失败会显示状态，不强行写入。
- 在系统搜索中，快捷键根据搜索框实际的“中／英”状态切换。若有未上屏的拼音，程序在快捷键释放后发送一次 Esc 取消组合，保留已输入的文字。它通过搜索框所属的输入法窗口设置模式，再从任务栏指示器读回结果，键盘焦点留在原搜索框。程序不读取搜索文字或拼音内容。
