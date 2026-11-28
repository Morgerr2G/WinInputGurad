#requires -Version 7.2
param(
    [Parameter(Mandatory)][string]$BuildDirectory,
    [Parameter(Mandatory)][string]$VisualStudioRoot,
    [Parameter(Mandatory)][string]$WindowsSdkRoot,
    [switch]$Sanitize,
    [switch]$Test,
    [string]$ShowIncludesPrefix
)
$ErrorActionPreference = 'Stop'
foreach ($candidate in @($BuildDirectory, $VisualStudioRoot, $WindowsSdkRoot)) {
    if (-not [IO.Path]::IsPathFullyQualified($candidate)) { throw 'All paths must be absolute.' }
}
$sourceRoot = Split-Path -Parent $PSScriptRoot
$vcRoot = Get-ChildItem -LiteralPath (Join-Path $VisualStudioRoot 'VC\Tools\MSVC') -Directory |
    Where-Object { Test-Path -LiteralPath (Join-Path $_.FullName 'bin\Hostx64\x64\cl.exe') } |
    Sort-Object { [version]$_.Name } -Descending | Select-Object -First 1 -ExpandProperty FullName
$sdkVersion = Get-ChildItem -LiteralPath (Join-Path $WindowsSdkRoot 'Include') -Directory |
    Where-Object { Test-Path -LiteralPath (Join-Path $_.FullName 'um\Windows.h') } |
    Sort-Object { [version]$_.Name } -Descending | Select-Object -First 1 -ExpandProperty Name
if (-not $vcRoot -or -not $sdkVersion) { throw 'MSVC or Windows SDK is incomplete.' }
$cmakeRoot = Join-Path $VisualStudioRoot 'Common7\IDE\CommonExtensions\Microsoft\CMake'
$cmake = Join-Path $cmakeRoot 'CMake\bin\cmake.exe'
if (-not (Test-Path -LiteralPath $cmake)) { throw 'Visual Studio CMake tools are missing.' }
New-Item -ItemType Directory -Force -Path $BuildDirectory,(Join-Path $BuildDirectory 'tmp') | Out-Null
$env:TEMP = Join-Path $BuildDirectory 'tmp'
$env:TMP = $env:TEMP
$env:TMPDIR = $env:TEMP
$env:PATH = "$vcRoot\bin\Hostx64\x64;$WindowsSdkRoot\bin\$sdkVersion\x64;$cmakeRoot\CMake\bin;$cmakeRoot\Ninja;$env:PATH"
$env:INCLUDE = "$vcRoot\include;$WindowsSdkRoot\Include\$sdkVersion\ucrt;$WindowsSdkRoot\Include\$sdkVersion\shared;$WindowsSdkRoot\Include\$sdkVersion\um;$WindowsSdkRoot\Include\$sdkVersion\winrt"
$env:LIB = "$vcRoot\lib\x64;$WindowsSdkRoot\Lib\$sdkVersion\ucrt\x64;$WindowsSdkRoot\Lib\$sdkVersion\um\x64"
$sanitizer = if ($Sanitize) { 'ON' } else { 'OFF' }
$arguments = @('-S', $sourceRoot, '-B', $BuildDirectory, '-G', 'Ninja', '-DCMAKE_CXX_COMPILER=cl.exe',
    '-DCMAKE_BUILD_TYPE=RelWithDebInfo', "-DYINPUTGUARD_SANITIZE=$sanitizer")
if ($ShowIncludesPrefix) { $arguments += "-DYIG_MSVC_INCLUDE_PREFIX=$ShowIncludesPrefix" }
& $cmake @arguments
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
& $cmake --build $BuildDirectory
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
if ($Test) {
    & (Join-Path $cmakeRoot 'CMake\bin\ctest.exe') --test-dir $BuildDirectory --output-on-failure
    exit $LASTEXITCODE
}
