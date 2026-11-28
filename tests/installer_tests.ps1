#requires -Version 7.2
param(
    [Parameter(Mandatory)][string]$BuildDirectory,
    [Parameter(Mandatory)][string]$InnoSetupCompiler,
    [Parameter(Mandatory)][string]$TestDirectory,
    [switch]$UninstallPathChecksOnly
)
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
foreach ($path in @($BuildDirectory, $InnoSetupCompiler, $TestDirectory)) {
    if (-not [IO.Path]::IsPathFullyQualified($path)) { throw 'All paths must be absolute.' }
}
$sourceRoot = Split-Path -Parent $PSScriptRoot
$testRoot = [IO.Path]::GetFullPath($TestDirectory)
$sourcePrefix = [IO.Path]::GetFullPath($sourceRoot).TrimEnd('\') + '\'
if ($testRoot.StartsWith($sourcePrefix, [StringComparison]::OrdinalIgnoreCase)) {
    throw 'TestDirectory must be outside the source tree.'
}
$testId = [Guid]::NewGuid().ToString('N')
$runRoot = Join-Path $testRoot $testId
$temporary = Join-Path $runRoot 'tmp'
New-Item -ItemType Directory -Force -Path $runRoot,$temporary | Out-Null
$env:TEMP = $temporary
$env:TMP = $temporary
$env:TMPDIR = $temporary
$base = "Software\YinputGuard.InstallerTests\$testId"
$registryRoot = "HKCU:\$base"
$installKey = "$registryRoot\Installation"
$startupKey = "$registryRoot\Run"
$trayKey = "$registryRoot\NotifyIconSettings"
$uninstallKey = "HKCU:\Software\Microsoft\Windows\CurrentVersion\Uninstall\YIG.Test.$($testId)_is1"
$script:passed = 0

function Assert-True([bool]$Condition, [string]$Message) {
    if (-not $Condition) { throw "ASSERTION FAILED: $Message" }
}
function Assert-Equal($Expected, $Actual, [string]$Message) {
    Assert-True ($Expected -ceq $Actual) "$Message (expected '$Expected', actual '$Actual')"
}
function Pass([string]$Name) {
    $script:passed++
    Write-Host "PASS $Name"
}
function Run-Installer([string]$File, [string[]]$ExtraArguments, [string]$Name) {
    $arguments = @('/VERYSILENT','/SUPPRESSMSGBOXES','/SP-','/NORESTART','/NOICONS','/TASKS=""','/RUNAPP=0',
        ('/LOG="' + (Join-Path $runRoot "$Name.log") + '"')) + $ExtraArguments
    # Inno's uninstaller launches a second phase from its temporary directory.
    # Start-Process -Wait waits for the process tree; Process.WaitForExit does not.
    $process = Start-Process -FilePath $File -ArgumentList $arguments -WorkingDirectory $runRoot -WindowStyle Hidden -Wait -PassThru
    $process.Refresh()
    return $process.ExitCode
}
function Read-InstallDirectory {
    return (Get-ItemPropertyValue -LiteralPath $installKey -Name 'InstallDirectory')
}
function Write-Text([string]$Path, [string]$Text) {
    New-Item -ItemType Directory -Force -Path (Split-Path -Parent $Path) | Out-Null
    [IO.File]::WriteAllText($Path, $Text, [Text.UTF8Encoding]::new($false))
}
function Assert-Config([string]$Directory) {
    Assert-Equal $ini ([IO.File]::ReadAllText((Join-Path $Directory 'YinputGuard.ini'))) 'INI is preserved byte for byte'
    Assert-Equal $processes ([IO.File]::ReadAllText((Join-Path $Directory 'data\WhiteListProcess.json'))) 'Process list is preserved byte for byte'
    Assert-Equal $executables ([IO.File]::ReadAllText((Join-Path $Directory 'data\WhiteListExecute.json'))) 'Executable list is preserved byte for byte'
}
function Registry-Snapshot([string]$KeyPath) {
    $key = Get-Item -LiteralPath $KeyPath
    $values = [ordered]@{}
    foreach ($name in ($key.GetValueNames() | Sort-Object)) {
        $values[$name] = @{
            Kind = $key.GetValueKind($name).ToString()
            Data = $key.GetValue($name, $null, [Microsoft.Win32.RegistryValueOptions]::DoNotExpandEnvironmentNames)
        }
    }
    return ConvertTo-Json -InputObject $values -Depth 5 -Compress
}
function Installation-Snapshot([string]$Directory) {
    $files = [ordered]@{}
    foreach ($file in (Get-ChildItem -LiteralPath $Directory -File -Recurse | Sort-Object FullName)) {
        $files[[IO.Path]::GetRelativePath($Directory, $file.FullName)] = (Get-FileHash -LiteralPath $file.FullName).Hash
    }
    return ConvertTo-Json -Depth 5 -Compress -InputObject @{
        Files = $files
        Registration = Registry-Snapshot $installKey
        Uninstall = Registry-Snapshot $uninstallKey
        Startup = Registry-Snapshot $startupKey
    }
}
function Write-UninstallData([string]$Directory) {
    Write-Text (Join-Path $Directory 'YinputGuard.ini') $ini
    Write-Text (Join-Path $Directory 'YinputGuard.log') 'current diagnostic fixture'
    Write-Text (Join-Path $Directory 'YinputGuard.previous.log') 'previous diagnostic fixture'
    Write-Text (Join-Path $Directory 'data\WhiteListProcess.json') $processes
    Write-Text (Join-Path $Directory 'data\WhiteListExecute.json') $executables
    Write-Text (Join-Path $Directory 'data\whitelist.json') 'legacy diagnostic fixture'
}
function Assert-UninstallData([string]$Directory) {
    Assert-Config $Directory
    Assert-Equal 'current diagnostic fixture' ([IO.File]::ReadAllText((Join-Path $Directory 'YinputGuard.log'))) 'Current log is preserved'
    Assert-Equal 'previous diagnostic fixture' ([IO.File]::ReadAllText((Join-Path $Directory 'YinputGuard.previous.log'))) 'Previous log is preserved'
    Assert-Equal 'legacy diagnostic fixture' ([IO.File]::ReadAllText((Join-Path $Directory 'data\whitelist.json'))) 'Legacy data is preserved'
}
function Test-UninstallPathValidation([string]$Setup) {
    foreach ($name in @('unreadable ancestor','linked ancestor')) {
        $directory = Join-Path $runRoot $name
        $outside = Join-Path $runRoot "$name target"
        Assert-Equal 0 (Run-Installer $Setup @('/DIR="' + $directory + '"') "$name-install") 'Path-validation fixture installs'
        Write-Text (Join-Path $directory 'YinputGuard.ini') 'owned INI fixture'
        foreach ($list in @('WhiteListProcess.json','WhiteListExecute.json')) {
            Remove-Item -LiteralPath (Join-Path $directory "data\$list")
        }
        Remove-Item -LiteralPath (Join-Path $directory 'data')
        foreach ($list in @('WhiteListProcess.json','WhiteListExecute.json','whitelist.json')) {
            Write-Text (Join-Path $outside $list) "external fixture $list"
        }
        New-Item -ItemType Junction -Path (Join-Path $directory 'data') -Target $outside | Out-Null
        $arguments = @('/NOREDIRECTIONGUARD')
        if ($name -eq 'unreadable ancestor') { $arguments += '/TESTUNREADABLEDATA=1' }
        $uninstaller = Get-ItemPropertyValue -LiteralPath $installKey -Name 'UninstallExecutable'
        Assert-Equal 0 (Run-Installer $uninstaller $arguments "$name-uninstall") 'Uninstall finishes while retaining unverified data'
        foreach ($list in @('WhiteListProcess.json','WhiteListExecute.json','whitelist.json')) {
            Assert-True (Test-Path -LiteralPath (Join-Path $outside $list) -PathType Leaf) 'Unverified ancestry must not permit deletion of an external known filename'
            Assert-Equal "external fixture $list" ([IO.File]::ReadAllText((Join-Path $outside $list))) 'External data remains unchanged'
        }
        Assert-True (((Get-Item -LiteralPath (Join-Path $directory 'data')).Attributes -band [IO.FileAttributes]::ReparsePoint) -ne 0) 'An unverified data junction is retained'
        Assert-True (-not (Test-Path -LiteralPath (Join-Path $directory 'YinputGuard.ini'))) 'A separately verified owned file is removed'
        Assert-True (-not (Test-Path -LiteralPath $installKey)) 'Path-validation fixture removes its custom registration'
        Assert-True (-not (Test-Path -LiteralPath $uninstallKey)) 'Path-validation fixture removes its system registration'
        $log = Get-Content -LiteralPath (Join-Path $runRoot "$name-uninstall.log") -Raw
        Assert-True ($log.Contains('Retained a configuration or log path')) 'Unverified ancestry is reported'
        if ($name -eq 'unreadable ancestor') {
            Assert-True ($log.Contains('Installer test: unavailable path attributes:')) 'The attribute-query failure was actually injected'
        }
        Pass "$name cannot redirect known-data deletion"
    }
    $directory = Join-Path $runRoot 'verified ordinary ancestors'
    Assert-Equal 0 (Run-Installer $Setup @('/DIR="' + $directory + '"') 'verified-ancestors-install') 'Ordinary-directory fixture installs'
    foreach ($file in @('YinputGuard.ini','YinputGuard.log','YinputGuard.previous.log',
        'data\WhiteListProcess.json','data\WhiteListExecute.json','data\whitelist.json')) {
        Write-Text (Join-Path $directory $file) "owned fixture $file"
    }
    $uninstaller = Get-ItemPropertyValue -LiteralPath $installKey -Name 'UninstallExecutable'
    Assert-Equal 0 (Run-Installer $uninstaller @() 'verified-ancestors-uninstall') 'Verified ordinary files can still be removed'
    Assert-True (-not (Test-Path -LiteralPath $directory)) 'Verified ordinary ancestors allow removal of all owned files and empty directories'
    Assert-True (-not (Get-Content -LiteralPath (Join-Path $runRoot 'verified-ancestors-uninstall.log') -Raw).Contains('Retained a directory')) 'Clean uninstall has no false leftover warning'
    Pass 'verified ordinary ancestors allow complete uninstall'
}

Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class InstallerWindowFixture {
    private delegate IntPtr WindowProcedure(IntPtr window, uint message, IntPtr wParam, IntPtr lParam);
    private static readonly WindowProcedure procedure = DefWindowProcW;
    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    private struct WindowClass {
        public uint style; public IntPtr procedure; public int classBytes; public int windowBytes;
        public IntPtr instance; public IntPtr icon; public IntPtr cursor; public IntPtr background;
        public string menu; public string name;
    }
    [DllImport("user32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern ushort RegisterClassW(ref WindowClass value);
    [DllImport("user32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern IntPtr CreateWindowExW(uint extendedStyle, string className, string name, uint style,
        int x, int y, int width, int height, IntPtr parent, IntPtr menu, IntPtr instance, IntPtr parameter);
    [DllImport("user32.dll")]
    private static extern IntPtr DefWindowProcW(IntPtr window, uint message, IntPtr wParam, IntPtr lParam);
    [DllImport("user32.dll")]
    public static extern bool DestroyWindow(IntPtr window);
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode)]
    private static extern IntPtr GetModuleHandleW(string name);
    public static IntPtr Create(string name) {
        var value = new WindowClass { name = name, instance = GetModuleHandleW(null),
            procedure = Marshal.GetFunctionPointerForDelegate(procedure) };
        if (RegisterClassW(ref value) == 0) throw new System.ComponentModel.Win32Exception();
        var window = CreateWindowExW(0, name, "Installer test fixture", 0, 0, 0, 0, 0,
            IntPtr.Zero, IntPtr.Zero, value.instance, IntPtr.Zero);
        if (window == IntPtr.Zero) throw new System.ComponentModel.Win32Exception();
        return window;
    }
}
'@

Push-Location -LiteralPath $runRoot
try {
    $packager = Join-Path $sourceRoot 'tools\package.ps1'
    Assert-True (Test-Path -LiteralPath $packager -PathType Leaf) 'The package entry point exists'
    $fixtureBuild = Join-Path $runRoot 'build-input'
    New-Item -ItemType Directory -Force -Path $fixtureBuild | Out-Null
    $runtimeFiles = @('YinputGuard.exe','YinputGuard.ImeBridge.dll','YinputGuard.BridgeHost32.exe','YinputGuard.ImeBridge32.dll')
    foreach ($name in $runtimeFiles) { Copy-Item -LiteralPath (Join-Path $BuildDirectory $name) -Destination $fixtureBuild }
    Write-Text (Join-Path $fixtureBuild 'YinputGuard.ini') 'must not be packaged'
    Write-Text (Join-Path $fixtureBuild 'data\WhiteListProcess.json') '{"version":1,"excluded_processes":["private-fixture.exe"]}'
    $artifacts = & $packager -BuildDirectory $fixtureBuild -InnoSetupCompiler $InnoSetupCompiler `
        -WorkDirectory (Join-Path $runRoot 'package-work') -PackageDirectory (Join-Path $runRoot 'packages') `
        -Version '0.5.1' -InstallerTestId $testId
    $env:TEMP = $temporary
    $env:TMP = $temporary
    $env:TMPDIR = $temporary
    $setup = $artifacts.Installer
    $unpacked = Join-Path $runRoot 'zip-content'
    Expand-Archive -LiteralPath $artifacts.Zip -DestinationPath $unpacked
    Assert-True (-not (Test-Path -LiteralPath (Join-Path $unpacked 'YinputGuard.ini'))) 'Portable ZIP excludes build-tree user settings'
    $blank = Get-Content -LiteralPath (Join-Path $unpacked 'data\WhiteListProcess.json') -Raw | ConvertFrom-Json
    Assert-Equal 0 $blank.excluded_processes.Count 'Portable process list starts empty'
    $blank = Get-Content -LiteralPath (Join-Path $unpacked 'data\WhiteListExecute.json') -Raw | ConvertFrom-Json
    Assert-Equal 0 $blank.excluded_executables.Count 'Portable executable list starts empty'
    Pass 'portable package has clean defaults'

    if ($UninstallPathChecksOnly) {
        Test-UninstallPathValidation $setup
        Write-Host "Installer path tests: $script:passed passed; 0 failed. Artifacts: $runRoot"
        return
    }

    $first = Join-Path $runRoot 'first installation'
    $fixtureWindow = [InstallerWindowFixture]::Create("YIG.InstallerTest.$testId")
    try {
        Assert-True ((Run-Installer $setup @('/DIR="' + $first + '"') 'running-instance') -ne 0) 'Running instance prevents installation before files are changed'
        Assert-True (-not (Test-Path -LiteralPath $installKey)) 'Blocked install does not register a directory'
    } finally { [void][InstallerWindowFixture]::DestroyWindow($fixtureWindow) }
    Pass 'running portable or installed instance blocks installation'
    $failedFirst = Join-Path $runRoot 'failed first registration'
    Assert-True ((Run-Installer $setup @('/DIR="' + $failedFirst + '"','/TESTFAILREGISTRATION=1') 'failed-first-registration') -ne 0) 'Partial first-registration failure is reported'
    Assert-True (-not (Test-Path -LiteralPath (Join-Path $failedFirst 'YinputGuard.exe'))) 'Failed first registration rolls back runtime'
    Assert-True (-not (Test-Path -LiteralPath $installKey)) 'Failed first registration rolls back custom registration'
    Assert-True (-not (Test-Path -LiteralPath $uninstallKey)) 'Failed first registration rolls back the system uninstall entry'
    Pass 'first-registration failure rolls back files and both registrations'
    Assert-Equal 0 (Run-Installer $setup @('/DIR="' + $first + '"') 'first-install') 'First install succeeds'
    Assert-Equal $first (Read-InstallDirectory) 'First installation is registered'
    foreach ($name in $runtimeFiles) {
        Assert-Equal (Get-FileHash -LiteralPath (Join-Path $fixtureBuild $name)).Hash `
            (Get-FileHash -LiteralPath (Join-Path $first $name)).Hash 'Installed runtime matches ZIP payload'
    }
    Assert-True (-not (Test-Path -LiteralPath $startupKey)) 'First install does not enable startup'
    Pass 'first install registers only the test installation'

    $ini = "version=1`nmodifiers=6`nkey=74`nautostart=1`ndiagnostics=0`n"
    $processes = "{`"version`":1,`"excluded_processes`": [ `"editor.exe`" ]}`n"
    $executables = "{`"version`":1,`"excluded_executables`": [ `"C:\\Tools\\writer.exe`" ]}`n"
    Write-Text (Join-Path $first 'YinputGuard.ini') $ini
    Write-Text (Join-Path $first 'data\WhiteListProcess.json') $processes
    Write-Text (Join-Path $first 'data\WhiteListExecute.json') $executables
    Write-Text (Join-Path $first 'keep.txt') 'user-owned content'
    foreach ($key in @('101','102','103','104','105','106','107')) { New-Item -Path "$trayKey\$key" -Force | Out-Null }
    New-ItemProperty -LiteralPath "$trayKey\101" -Name 'ExecutablePath' -Value (Join-Path $first 'YinputGuard.exe') -PropertyType String | Out-Null
    New-ItemProperty -LiteralPath "$trayKey\101" -Name 'IconGuid' -Value '{9977c400-a20e-45b6-8652-1e8332b61b3b}' -PropertyType String | Out-Null
    New-ItemProperty -LiteralPath "$trayKey\101" -Name 'IsPromoted' -Value 1 -PropertyType DWord | Out-Null
    New-ItemProperty -LiteralPath "$trayKey\102" -Name 'ExecutablePath' -Value (Join-Path $first 'YinputGuard.exe') -PropertyType String | Out-Null
    New-ItemProperty -LiteralPath "$trayKey\102" -Name 'UID' -Value 1 -PropertyType DWord | Out-Null
    New-ItemProperty -LiteralPath "$trayKey\103" -Name 'ExecutablePath' -Value 'C:\Unrelated\OtherApp.exe' -PropertyType String | Out-Null
    New-ItemProperty -LiteralPath "$trayKey\104" -Name 'ExecutablePath' -Value (Join-Path $first 'YinputGuard.exe.backup') -PropertyType String | Out-Null
    New-ItemProperty -LiteralPath "$trayKey\105" -Name 'ExecutablePath' -Value 'C:\OldPortable\YinputGuard.exe' -PropertyType String | Out-Null
    New-ItemProperty -LiteralPath "$trayKey\105" -Name 'UID' -Value 1 -PropertyType DWord | Out-Null
    New-ItemProperty -LiteralPath "$trayKey\106" -Name 'ExecutablePath' -Value (Join-Path $first 'YinputGuard.exe') -PropertyType String | Out-Null
    New-ItemProperty -LiteralPath "$trayKey\106" -Name 'IconGuid' -Value '{88a0f2f7-23b2-4a24-b67f-d133e1fcfcee}' -PropertyType String | Out-Null
    New-ItemProperty -LiteralPath "$trayKey\107" -Name 'ExecutablePath' -Value 'C:\OldPortable\YinputGuard.exe' -PropertyType String | Out-Null
    New-ItemProperty -LiteralPath "$trayKey\107" -Name 'UID' -Value 1 -PropertyType DWord | Out-Null
    New-Item -Path "$trayKey\107\UnknownChild" | Out-Null
    $bridgeLock = [IO.File]::Open((Join-Path $first 'YinputGuard.ImeBridge.dll'), [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::Read)
    try {
        Assert-True ((Run-Installer $setup @('/DIR="' + $first + '"') 'locked-bridge') -ne 0) 'A locked bridge DLL aborts without closing its holder'
    } finally { $bridgeLock.Dispose() }
    Assert-Config $first
    Pass 'locked bridge DLL aborts without closing other applications'
    Assert-Equal 0 (Run-Installer $setup @('/DIR="' + $first + '"') 'same-path-upgrade') 'Same-path upgrade succeeds'
    Assert-Config $first
    Pass 'same-path upgrade preserves configuration'
    Assert-True (Test-Path -LiteralPath "$trayKey\101") 'Production GUID tray record is retained'
    Assert-Equal 1 (Get-ItemPropertyValue -LiteralPath "$trayKey\101" -Name 'IsPromoted') 'Current tray promotion preference is retained'
    Assert-True (-not (Test-Path -LiteralPath "$trayKey\102")) 'Exact-path legacy tray record is removed'
    Assert-True (Test-Path -LiteralPath "$trayKey\103") 'Other applications are not touched'
    Assert-True (Test-Path -LiteralPath "$trayKey\104") 'Executable paths must match exactly'
    Assert-True (-not (Test-Path -LiteralPath "$trayKey\105")) 'Verified UID=1 legacy record from an old portable path is removed'
    Assert-True (Test-Path -LiteralPath "$trayKey\106") 'Other GUID records are retained'
    Assert-True (Test-Path -LiteralPath "$trayKey\107\UnknownChild") 'Tray records with unknown child keys are not recursively deleted'
    Pass 'tray cleanup retains the current GUID and unrelated records'

    $oldRuntimeHashes = @{}
    for ($index = 0; $index -lt $runtimeFiles.Count; $index++) {
        $runtime = Join-Path $first $runtimeFiles[$index]
        # Valid PE overlays make every installed old file differ from the new
        # payload without executing or altering any machine-code section.
        [IO.File]::WriteAllBytes($runtime, ([IO.File]::ReadAllBytes($runtime) + [byte[]]@(89,73,71,79,76,68,$index)))
        $oldRuntimeHashes[$runtimeFiles[$index]] = (Get-FileHash -LiteralPath $runtime).Hash
    }
    $oldCustomRegistration = Registry-Snapshot $installKey
    $oldSystemRegistration = Registry-Snapshot $uninstallKey
    Assert-True ((Run-Installer $setup @('/DIR="' + $first + '"','/TESTFAILRUNTIME=1') 'same-path-runtime-failure') -ne 0) 'Same-path partial runtime replacement fails as requested'
    foreach ($name in $runtimeFiles) {
        Assert-True (Test-Path -LiteralPath (Join-Path $first $name)) "Same-path rollback retains $name"
        Assert-Equal $oldRuntimeHashes[$name] (Get-FileHash -LiteralPath (Join-Path $first $name)).Hash "Same-path rollback restores the old bytes of $name"
    }
    Assert-Config $first
    Assert-Equal $oldCustomRegistration (Registry-Snapshot $installKey) 'Same-path rollback preserves every custom registration value and type'
    Assert-Equal $oldSystemRegistration (Registry-Snapshot $uninstallKey) 'Same-path rollback preserves every system uninstall registration value and type'
    Pass 'same-path partial replacement restores all four old runtimes, configuration and registrations'
    Assert-Equal 0 (Run-Installer $setup @('/DIR="' + $first + '"') 'retry-after-same-path-failure') 'A normal upgrade remains possible after rollback'
    Assert-Config $first

    New-Item -Path $startupKey -Force | Out-Null
    $originalStartup = '"' + (Join-Path $first 'YinputGuard.exe') + '" --startup'
    New-ItemProperty -LiteralPath $startupKey -Name 'YinputGuard' -Value $originalStartup -PropertyType String -Force | Out-Null
    $oldUninstallCommand = Get-ItemPropertyValue -LiteralPath $uninstallKey -Name 'UninstallString'
    $failedMove = Join-Path $runRoot 'failed move registration'
    Assert-True ((Run-Installer $setup @('/DIR="' + $failedMove + '"','/TESTFAILREGISTRATION=1') 'failed-move-registration') -ne 0) 'Partial migration-registration failure is reported'
    Assert-Equal $first (Read-InstallDirectory) 'Failed migration restores the previous custom registration'
    Assert-Equal $oldUninstallCommand (Get-ItemPropertyValue -LiteralPath $uninstallKey -Name 'UninstallString') 'Failed migration restores the previous system uninstall entry'
    Assert-Equal $originalStartup (Get-ItemPropertyValue -LiteralPath $startupKey -Name 'YinputGuard') 'Failed registration does not migrate startup'
    Assert-True (Test-Path -LiteralPath (Join-Path $first 'YinputGuard.exe')) 'Failed migration retains the previous runtime'
    Assert-True (-not (Test-Path -LiteralPath (Join-Path $failedMove 'YinputGuard.exe'))) 'Failed migration removes uncommitted new runtime'
    Assert-Config $first
    Pass 'migration-registration failure restores a usable previous installation'
    Assert-True ((Run-Installer $setup @('/DIR="' + $failedMove + '"','/TESTFAILRUNTIME=1') 'failed-runtime-after-registration') -ne 0) 'Runtime installation failure is reported after custom registration was written'
    Assert-Equal $first (Read-InstallDirectory) 'Runtime rollback also restores custom registration'
    Assert-Equal $oldUninstallCommand (Get-ItemPropertyValue -LiteralPath $uninstallKey -Name 'UninstallString') 'Runtime rollback preserves the previous system uninstall entry'
    Assert-True (-not (Test-Path -LiteralPath (Join-Path $failedMove 'YinputGuard.exe'))) 'Runtime rollback removes files already copied to the new directory'
    Assert-Config $first
    Pass 'file-copy failure after registration restores both registration and runtime state'
    $conflict = Join-Path $runRoot 'conflicting installation'
    Write-Text (Join-Path $conflict 'YinputGuard.ini') 'different user configuration'
    $sourceConfigLock = [IO.File]::Open((Join-Path $first 'YinputGuard.ini'), [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::None)
    $targetConfigLock = [IO.File]::Open((Join-Path $conflict 'YinputGuard.ini'), [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::None)
    try {
        Assert-True ((Run-Installer $setup @('/DIR="' + $conflict + '"') 'unreadable-configuration-conflict') -ne 0) 'Unreadable configuration must not be assumed identical'
    } finally { $sourceConfigLock.Dispose(); $targetConfigLock.Dispose() }
    Assert-True ((Run-Installer $setup @('/DIR="' + $conflict + '"') 'configuration-conflict') -ne 0) 'Conflicting migration must fail'
    Assert-Equal 'different user configuration' ([IO.File]::ReadAllText((Join-Path $conflict 'YinputGuard.ini'))) 'Conflict target is not overwritten'
    Assert-Equal $first (Read-InstallDirectory) 'Conflict leaves the previous installation registered'
    Assert-Equal $originalStartup (Get-ItemPropertyValue -LiteralPath $startupKey -Name 'YinputGuard') 'Conflict does not rewrite startup'
    Assert-Config $first
    Pass 'configuration conflicts stop before replacing data'

    $aborted = Join-Path $runRoot 'aborted migration'
    Assert-True ((Run-Installer $setup @('/DIR="' + $aborted + '"','/TESTABORTAFTERCOPY=1') 'abort-after-copy') -ne 0) 'A simulated cancellation after copying aborts installation'
    Assert-Config $first
    Assert-Config $aborted
    Assert-Equal $first (Read-InstallDirectory) 'An aborted migration leaves the old registration intact'
    Assert-Equal $originalStartup (Get-ItemPropertyValue -LiteralPath $startupKey -Name 'YinputGuard') 'An aborted migration leaves startup intact'
    Pass 'cancellation after configuration copying retains both copies'

    $modifiedHost = Join-Path $first 'YinputGuard.BridgeHost32.exe'
    [IO.File]::WriteAllBytes($modifiedHost, ([IO.File]::ReadAllBytes($modifiedHost) + [byte[]]@(0,1,2,3)))
    $modifiedHostHash = (Get-FileHash -LiteralPath $modifiedHost).Hash
    $oldUninstaller = Get-ItemPropertyValue -LiteralPath $installKey -Name 'UninstallExecutable'
    $oldUninstallerLock = [IO.File]::Open($oldUninstaller, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::Read)
    $moved = Join-Path $runRoot 'moved installation'
    try {
        Assert-Equal 0 (Run-Installer $setup @('/DIR="' + $moved + '"') 'move-installation') 'Directory migration succeeds'
    } finally { $oldUninstallerLock.Dispose() }
    Assert-Config $moved
    Assert-Config $first
    Assert-Equal $moved (Read-InstallDirectory) 'Moved installation is registered'
    Assert-Equal ('"' + (Join-Path $moved 'YinputGuard.exe') + '" --startup') `
        (Get-ItemPropertyValue -LiteralPath $startupKey -Name 'YinputGuard') 'Verified existing startup follows the migration'
    Assert-True (Test-Path -LiteralPath (Join-Path $first 'keep.txt')) 'Migration preserves unknown old files'
    Assert-Equal 1 (Get-ItemPropertyValue -LiteralPath "$trayKey\101" -Name 'IsPromoted') 'Moving preserves the current GUID promotion preference'
    Assert-True (-not (Test-Path -LiteralPath (Join-Path $first 'YinputGuard.exe'))) 'Matching registered old runtime is removed'
    Assert-Equal $modifiedHostHash (Get-FileHash -LiteralPath $modifiedHost).Hash 'Modified old runtime is preserved'
    Assert-True (Test-Path -LiteralPath $oldUninstaller) 'Locked old uninstaller remains available for guard test'
    Assert-True ((Run-Installer $oldUninstaller @() 'stale-uninstaller') -ne 0) 'Old uninstaller refuses to uninstall the current registration'
    Assert-Equal $moved (Read-InstallDirectory) 'Old uninstaller leaves current registration intact'
    Assert-True (Test-Path -LiteralPath (Join-Path $moved 'YinputGuard.exe')) 'Old uninstaller leaves current runtime intact'
    Assert-Config $first
    Assert-Config $moved
    Pass 'migration preserves data and startup; stale uninstallers are harmless'

    $unownedStartup = '"C:\Unrelated\YinputGuard.exe" --startup'
    Set-ItemProperty -LiteralPath $startupKey -Name 'YinputGuard' -Value $unownedStartup
    $third = Join-Path $runRoot 'third installation'
    Assert-Equal 0 (Run-Installer $setup @('/DIR="' + $third + '"') 'unowned-startup') 'Migration with unowned startup succeeds'
    Assert-Equal $unownedStartup (Get-ItemPropertyValue -LiteralPath $startupKey -Name 'YinputGuard') 'Unverified startup is preserved'
    Assert-Config $third
    Assert-True (Test-Path -LiteralPath (Join-Path $moved 'YinputGuard.exe')) 'Old runtime remains when startup could not be migrated'
    Assert-True (-not (Test-Path -LiteralPath (Join-Path $moved 'unins000.exe'))) 'Verified old uninstaller is removed when it is not locked'
    Assert-True (-not (Test-Path -LiteralPath (Join-Path $moved 'unins000.dat'))) 'Verified old uninstall log is removed with its executable'
    Pass 'migration never rewrites an unverified startup command'

    $currentUninstaller = Get-ItemPropertyValue -LiteralPath $installKey -Name 'UninstallExecutable'
    Write-UninstallData $third
    $beforeUninstall = Installation-Snapshot $third
    foreach ($invalid in @('/KEEPDATA','/KEEPDATA=0','/KEEPDATA=2')) {
        Assert-True ((Run-Installer $currentUninstaller @($invalid) ('invalid-keep-data-' + $invalid.Replace('/','').Replace('=','-'))) -ne 0) 'Invalid retention arguments are rejected'
        Assert-Equal $beforeUninstall (Installation-Snapshot $third) 'Invalid arguments leave files, startup and both registrations unchanged'
    }
    Assert-True ((Run-Installer $currentUninstaller @('/KEEPDATA=1','/KEEPDATA=1') 'duplicate-keep-data') -ne 0) 'Duplicate retention arguments are rejected'
    Assert-Equal $beforeUninstall (Installation-Snapshot $third) 'Duplicate arguments leave the installation unchanged'
    Pass 'invalid uninstall arguments cannot select destructive defaults'
    # Inject only the dialog result in test builds; never display interactive
    # windows or send input while the user is working on this computer.
    Assert-True ((Run-Installer $currentUninstaller @('/TESTUNINSTALLCHOICE=cancel') 'cancel-data-choice') -ne 0) 'A cancelled data choice aborts uninstall'
    Assert-Equal $beforeUninstall (Installation-Snapshot $third) 'Choice-dialog cancellation changes no files or registration'
    Pass 'cancelled dialog-result fixture makes no changes'
    Assert-Equal 0 (Run-Installer $currentUninstaller @('/KEEPDATA=1') 'uninstall-keep-data') 'Uninstall with explicit data retention succeeds'
    Assert-UninstallData $third
    Assert-True (-not (Test-Path -LiteralPath (Join-Path $third 'YinputGuard.exe'))) 'Uninstall removes installed runtime'
    Assert-True (-not (Test-Path -LiteralPath $installKey)) 'Uninstall removes its own installation registration'
    Assert-Equal $unownedStartup (Get-ItemPropertyValue -LiteralPath $startupKey -Name 'YinputGuard') 'Uninstall preserves unowned startup'
    Pass 'explicit keep-data uninstall preserves configuration and logs'

    $linkedTarget = Join-Path $runRoot 'linked data target'
    $linkedExternal = Join-Path $runRoot 'outside selected directory'
    New-Item -ItemType Directory -Force -Path $linkedTarget,$linkedExternal | Out-Null
    New-Item -ItemType Junction -Path (Join-Path $linkedTarget 'data') -Target $linkedExternal | Out-Null
    Assert-True ((Run-Installer $setup @('/DIR="' + $linkedTarget + '"','/NOREDIRECTIONGUARD') 'linked-data') -ne 0) 'A linked data directory is rejected before writing configuration, even without OS mitigation support'
    Assert-True (-not (Test-Path -LiteralPath (Join-Path $linkedExternal 'WhiteListProcess.json'))) 'Installation does not follow a data junction outside the selected directory'
    Pass 'linked configuration directories cannot redirect installer writes'

    $portable = Join-Path $runRoot 'existing portable directory'
    New-Item -ItemType Directory -Force -Path $portable | Out-Null
    foreach ($name in $runtimeFiles) { Copy-Item -LiteralPath (Join-Path $fixtureBuild $name) -Destination $portable }
    Write-Text (Join-Path $portable 'YinputGuard.ini') $ini
    Write-Text (Join-Path $portable 'data\WhiteListProcess.json') $processes
    Write-Text (Join-Path $portable 'data\WhiteListExecute.json') $executables
    Assert-Equal 0 (Run-Installer $setup @('/DIR="' + $portable + '"') 'existing-portable') 'Installing into a user-selected portable directory succeeds'
    Assert-Config $portable
    Assert-Equal $unownedStartup (Get-ItemPropertyValue -LiteralPath $startupKey -Name 'YinputGuard') 'First install does not adopt an unregistered startup source'
    $currentUninstaller = Get-ItemPropertyValue -LiteralPath $installKey -Name 'UninstallExecutable'
    Assert-Equal 0 (Run-Installer $currentUninstaller @('/KEEPDATA=1') 'existing-portable-uninstall') 'Selected portable-directory installation can be uninstalled with data retention'
    Assert-Config $portable
    Pass 'user-selected portable directory keeps its existing configuration'

    $legacy = Join-Path $runRoot 'legacy portable directory'
    Write-Text (Join-Path $legacy 'YinputGuard.ini') $ini
    Write-Text (Join-Path $legacy 'data\whitelist.json') $processes
    Assert-Equal 0 (Run-Installer $setup @('/DIR="' + $legacy + '"') 'legacy-portable') 'Installation preserves a legacy portable whitelist'
    Assert-Equal $processes ([IO.File]::ReadAllText((Join-Path $legacy 'data\whitelist.json'))) 'Legacy whitelist content is preserved'
    Assert-True (-not (Test-Path -LiteralPath (Join-Path $legacy 'data\WhiteListProcess.json'))) 'Installer does not create a conflicting empty process list'
    $legacyMoved = Join-Path $runRoot 'moved legacy installation'
    Assert-Equal 0 (Run-Installer $setup @('/DIR="' + $legacyMoved + '"') 'legacy-migration') 'Migration carries the legacy whitelist'
    Assert-Equal $processes ([IO.File]::ReadAllText((Join-Path $legacyMoved 'data\whitelist.json'))) 'Moved legacy whitelist content is preserved'
    Assert-True (-not (Test-Path -LiteralPath (Join-Path $legacyMoved 'data\WhiteListProcess.json'))) 'Migration leaves legacy conversion to the application'
    $currentUninstaller = Get-ItemPropertyValue -LiteralPath $installKey -Name 'UninstallExecutable'
    Assert-Equal 0 (Run-Installer $currentUninstaller @('/KEEPDATA=1') 'legacy-uninstall') 'Legacy configuration installation can be uninstalled with data retention'
    Assert-Equal $processes ([IO.File]::ReadAllText((Join-Path $legacyMoved 'data\whitelist.json'))) 'Uninstall preserves the legacy whitelist'
    Pass 'legacy whitelist survives installation, migration and uninstall'

    $complete = Join-Path $runRoot 'complete uninstall'
    Assert-Equal 0 (Run-Installer $setup @('/DIR="' + $complete + '"') 'complete-install') 'Complete-uninstall fixture installs'
    Write-UninstallData $complete
    Write-Text (Join-Path $complete 'keep.txt') 'unknown root file'
    Write-Text (Join-Path $complete 'YinputGuard.ini.bak') 'manual backup'
    Write-Text (Join-Path $complete 'data\unknown\keep.txt') 'unknown nested data'
    Write-Text (Join-Path $complete 'data\.yig-exclusions.42.1.tmp') 'unrecognized temporary remnant'
    $currentUninstaller = Get-ItemPropertyValue -LiteralPath $installKey -Name 'UninstallExecutable'
    Assert-Equal 0 (Run-Installer $currentUninstaller @() 'complete-uninstall') 'Silent uninstall defaults to complete uninstall'
    foreach ($name in @('YinputGuard.ini','YinputGuard.log','YinputGuard.previous.log',
        'data\WhiteListProcess.json','data\WhiteListExecute.json','data\whitelist.json')) {
        Assert-True (-not (Test-Path -LiteralPath (Join-Path $complete $name))) "Complete uninstall removes the known file $name"
    }
    Assert-Equal 'unknown root file' ([IO.File]::ReadAllText((Join-Path $complete 'keep.txt'))) 'Unknown root files are preserved'
    Assert-Equal 'manual backup' ([IO.File]::ReadAllText((Join-Path $complete 'YinputGuard.ini.bak'))) 'Manual backups are preserved'
    Assert-Equal 'unknown nested data' ([IO.File]::ReadAllText((Join-Path $complete 'data\unknown\keep.txt'))) 'Unknown nested data is preserved'
    Assert-Equal 'unrecognized temporary remnant' ([IO.File]::ReadAllText((Join-Path $complete 'data\.yig-exclusions.42.1.tmp'))) 'Temporary remnants are not removed by a wildcard'
    Assert-True (-not (Test-Path -LiteralPath $installKey)) 'Complete uninstall removes its custom registration'
    Assert-True (-not (Test-Path -LiteralPath $uninstallKey)) 'Complete uninstall removes its system registration'
    Assert-True ((Get-Content -LiteralPath (Join-Path $runRoot 'complete-uninstall.log') -Raw).Contains('Retained a directory that is not empty')) 'Unknown-file leftovers are reported'
    Pass 'default complete uninstall removes only the six known data files'

    $empty = Join-Path $runRoot 'empty complete uninstall'
    Assert-Equal 0 (Run-Installer $setup @('/DIR="' + $empty + '"') 'empty-complete-install') 'Empty-directory fixture installs'
    Write-UninstallData $empty
    $currentUninstaller = Get-ItemPropertyValue -LiteralPath $installKey -Name 'UninstallExecutable'
    Assert-Equal 0 (Run-Installer $currentUninstaller @() 'empty-complete-uninstall') 'Complete uninstall succeeds when only owned files exist'
    Assert-True (-not (Test-Path -LiteralPath $empty)) 'Empty application and data directories are removed'
    Assert-True (-not (Get-Content -LiteralPath (Join-Path $runRoot 'empty-complete-uninstall.log') -Raw).Contains('Retained a directory')) 'Clean uninstall does not report the native uninstaller as a leftover'
    Pass 'complete uninstall removes empty directories without recursion'

    $interactiveKeep = Join-Path $runRoot 'keep configuration choice'
    Assert-Equal 0 (Run-Installer $setup @('/DIR="' + $interactiveKeep + '"') 'interactive-keep-install') 'Interactive-retention fixture installs'
    Write-UninstallData $interactiveKeep
    $currentUninstaller = Get-ItemPropertyValue -LiteralPath $installKey -Name 'UninstallExecutable'
    Assert-Equal 0 (Run-Installer $currentUninstaller @('/TESTUNINSTALLCHOICE=keep') 'interactive-keep-uninstall') 'A keep-configuration dialog result succeeds'
    Assert-UninstallData $interactiveKeep
    Assert-True (-not (Test-Path -LiteralPath (Join-Path $interactiveKeep 'YinputGuard.exe'))) 'Interactive retention removes the program'
    Pass 'keep-configuration dialog-result fixture preserves all six data files'

    $unsafe = Join-Path $runRoot 'unsafe complete uninstall'
    $outside = Join-Path $runRoot 'uninstall link target'
    Assert-Equal 0 (Run-Installer $setup @('/DIR="' + $unsafe + '"') 'unsafe-complete-install') 'Unsafe-data fixture installs'
    Write-Text (Join-Path $unsafe 'YinputGuard.ini') $ini
    Write-Text (Join-Path $unsafe 'YinputGuard.log') 'locked diagnostic fixture'
    Write-Text (Join-Path $unsafe 'YinputGuard.previous.log\keep.txt') 'directory posing as a log'
    foreach ($name in @('WhiteListProcess.json','WhiteListExecute.json')) {
        Remove-Item -LiteralPath (Join-Path $unsafe "data\$name")
        Write-Text (Join-Path $outside $name) 'outside linked data'
    }
    # Only the two generated files and now-empty fixture directory are removed.
    Remove-Item -LiteralPath (Join-Path $unsafe 'data')
    New-Item -ItemType Junction -Path (Join-Path $unsafe 'data') -Target $outside | Out-Null
    $logLock = [IO.File]::Open((Join-Path $unsafe 'YinputGuard.log'), [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::Read)
    try {
        $currentUninstaller = Get-ItemPropertyValue -LiteralPath $installKey -Name 'UninstallExecutable'
        Assert-Equal 0 (Run-Installer $currentUninstaller @('/NOREDIRECTIONGUARD') 'unsafe-complete-uninstall') 'Full uninstall retains unsafe or occupied data without following links'
    } finally { $logLock.Dispose() }
    Assert-True (-not (Test-Path -LiteralPath (Join-Path $unsafe 'YinputGuard.ini'))) 'Safe known data is still removed'
    Assert-True (((Get-Item -LiteralPath (Join-Path $unsafe 'data')).Attributes -band [IO.FileAttributes]::ReparsePoint) -ne 0) 'Data junction itself is retained'
    foreach ($name in @('WhiteListProcess.json','WhiteListExecute.json')) {
        Assert-Equal 'outside linked data' ([IO.File]::ReadAllText((Join-Path $outside $name))) 'Uninstall never follows data links'
    }
    Assert-Equal 'locked diagnostic fixture' ([IO.File]::ReadAllText((Join-Path $unsafe 'YinputGuard.log'))) 'A locked known log is retained'
    Assert-Equal 'directory posing as a log' ([IO.File]::ReadAllText((Join-Path $unsafe 'YinputGuard.previous.log\keep.txt'))) 'A known filename that is a directory is retained'
    $unsafeLog = Get-Content -LiteralPath (Join-Path $runRoot 'unsafe-complete-uninstall.log') -Raw
    Assert-True ($unsafeLog.Contains('Retained a configuration or log path that uses a link')) 'Linked data is reported'
    Assert-True ($unsafeLog.Contains('not a regular file')) 'Non-file data is reported'
    Assert-True ($unsafeLog.Contains('Could not remove a configuration or log file')) 'Locked data is reported'
    Pass 'full uninstall preserves and reports links, non-files and locked data'

    Test-UninstallPathValidation $setup

    Write-Host "Installer integration tests: $script:passed passed; 0 failed. Artifacts: $runRoot"
} finally {
    Pop-Location
    # These exact per-run registry keys contain test fixtures only. Never touch production Run or tray keys.
    if (Test-Path -LiteralPath $registryRoot) { Remove-Item -LiteralPath $registryRoot -Recurse -Force }
    if (Test-Path -LiteralPath $uninstallKey) { Remove-Item -LiteralPath $uninstallKey -Recurse -Force }
}
