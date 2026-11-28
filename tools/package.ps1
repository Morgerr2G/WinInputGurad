#requires -Version 7.2
param(
    [Parameter(Mandatory)][string]$BuildDirectory,
    [Parameter(Mandatory)][string]$InnoSetupCompiler,
    [Parameter(Mandatory)][string]$WorkDirectory,
    [Parameter(Mandatory)][string]$PackageDirectory,
    [Parameter(Mandatory)][ValidatePattern('^\d+\.\d+\.\d+(\.\d+)?$')][string]$Version,
    [ValidatePattern('^[a-f0-9]{32}$')][string]$InstallerTestId
)
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
$sourceRoot = Split-Path -Parent $PSScriptRoot
foreach ($path in @($BuildDirectory, $InnoSetupCompiler, $WorkDirectory, $PackageDirectory)) {
    if (-not [IO.Path]::IsPathFullyQualified($path)) { throw 'All paths must be absolute.' }
}
$sourcePrefix = [IO.Path]::GetFullPath($sourceRoot).TrimEnd('\') + '\'
foreach ($path in @($WorkDirectory, $PackageDirectory)) {
    $fullPath = [IO.Path]::GetFullPath($path)
    if ($fullPath.Equals($sourceRoot, [StringComparison]::OrdinalIgnoreCase) -or
        $fullPath.StartsWith($sourcePrefix, [StringComparison]::OrdinalIgnoreCase)) {
        throw 'Packaging work and outputs must be outside the source tree.'
    }
}
if (-not (Test-Path -LiteralPath $InnoSetupCompiler -PathType Leaf)) {
    throw 'Inno Setup 7 ISCC.exe was not found. Supply its absolute path; this script does not install tools.'
}
$runtimeFiles = @('YinputGuard.exe','YinputGuard.ImeBridge.dll','YinputGuard.BridgeHost32.exe','YinputGuard.ImeBridge32.dll')
foreach ($name in $runtimeFiles) {
    if (-not (Test-Path -LiteralPath (Join-Path $BuildDirectory $name) -PathType Leaf)) {
        throw "Required runtime is missing: $name"
    }
}
$temporary = Join-Path $WorkDirectory 'tmp'
$stage = Join-Path $WorkDirectory ('stage-' + [Guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Force -Path $WorkDirectory,$PackageDirectory,$temporary,$stage,(Join-Path $stage 'data') | Out-Null
$env:TEMP = $temporary
$env:TMP = $temporary
$env:TMPDIR = $temporary
Push-Location -LiteralPath $WorkDirectory
try {
    # Copy an explicit release manifest: never pick up user settings, diagnostics, PDBs, or test executables.
    foreach ($name in $runtimeFiles) { Copy-Item -LiteralPath (Join-Path $BuildDirectory $name) -Destination $stage }
    foreach ($name in @('README.md','README.en.md','LICENSE')) {
        $source = Join-Path $sourceRoot $name
        if (Test-Path -LiteralPath $source -PathType Leaf) { Copy-Item -LiteralPath $source -Destination $stage }
    }
    [IO.File]::WriteAllText((Join-Path $stage 'data\WhiteListProcess.json'),
        "{`n  `"version`": 1,`n  `"excluded_processes`": []`n}`n", [Text.UTF8Encoding]::new($false))
    [IO.File]::WriteAllText((Join-Path $stage 'data\WhiteListExecute.json'),
        "{`n  `"version`": 1,`n  `"excluded_executables`": []`n}`n", [Text.UTF8Encoding]::new($false))
    $zip = Join-Path $PackageDirectory "YinputGuard-$Version-win-x64.zip"
    Compress-Archive -Path (Join-Path $stage '*') -DestinationPath $zip -CompressionLevel Optimal -Force
    $arguments = @('--no-ide-signtools', '--quiet-progress', "--output-dir=$PackageDirectory",
        "/DAppVersion=$Version", "/DPayloadDirectory=$stage")
    if ($InstallerTestId) { $arguments += "/DInstallerTestId=$InstallerTestId" }
    $arguments += Join-Path $sourceRoot 'installer\YinputGuard.iss'
    $compilerOutput = @(& $InnoSetupCompiler @arguments 2>&1)
    $compilerExitCode = $LASTEXITCODE
    [IO.File]::WriteAllLines((Join-Path $WorkDirectory 'installer-compile.log'), [string[]]$compilerOutput)
    foreach ($line in $compilerOutput) { Write-Host $line }
    if ($compilerExitCode -ne 0) { throw "Installer compilation failed: $compilerExitCode" }
    $installer = Join-Path $PackageDirectory "YinputGuard-$Version-setup-x64.exe"
    if (-not (Test-Path -LiteralPath $installer -PathType Leaf)) { throw 'Installer compiler did not produce the expected file.' }
    [pscustomobject]@{
        Zip = $zip
        Installer = $installer
        StagingDirectory = $stage
        TestMode = [bool]$InstallerTestId
    }
} finally { Pop-Location }
