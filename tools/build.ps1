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
$BuildDirectory = [IO.Path]::GetFullPath($BuildDirectory)
$sourcePrefix = [IO.Path]::GetFullPath($sourceRoot).TrimEnd('\', '/') + [IO.Path]::DirectorySeparatorChar
if ($BuildDirectory.Equals($sourceRoot, [StringComparison]::OrdinalIgnoreCase) -or
    $BuildDirectory.StartsWith($sourcePrefix, [StringComparison]::OrdinalIgnoreCase)) {
    throw 'BuildDirectory must be outside the source tree.'
}
$vcRoot = Get-ChildItem -LiteralPath (Join-Path $VisualStudioRoot 'VC\Tools\MSVC') -Directory |
    Where-Object {
        (Test-Path -LiteralPath (Join-Path $_.FullName 'bin\Hostx64\x64\cl.exe')) -and
        (Test-Path -LiteralPath (Join-Path $_.FullName 'bin\Hostx64\x86\cl.exe'))
    } |
    Sort-Object { [version]$_.Name } -Descending | Select-Object -First 1 -ExpandProperty FullName
$sdkVersion = Get-ChildItem -LiteralPath (Join-Path $WindowsSdkRoot 'Include') -Directory |
    Where-Object { Test-Path -LiteralPath (Join-Path $_.FullName 'um\Windows.h') } |
    Sort-Object { [version]$_.Name } -Descending | Select-Object -First 1 -ExpandProperty Name
if (-not $vcRoot -or -not $sdkVersion) { throw 'MSVC x64/x86 tools or Windows SDK are incomplete.' }
$cmakeRoot = Join-Path $VisualStudioRoot 'Common7\IDE\CommonExtensions\Microsoft\CMake'
$cmake = Join-Path $cmakeRoot 'CMake\bin\cmake.exe'
if (-not (Test-Path -LiteralPath $cmake)) { throw 'Visual Studio CMake tools are missing.' }
function Get-MsvcIncludePrefix([string]$Compiler, [string]$Directory) {
    New-Item -ItemType Directory -Force -Path $Directory | Out-Null
    $header = Join-Path $Directory 'yig-showincludes-probe.h'
    $source = Join-Path $Directory 'yig-showincludes-probe.cpp'
    [IO.File]::WriteAllText($header, '')
    [IO.File]::WriteAllText($source, '#include "' + $header.Replace('\', '/') + '"')
    $probeOutput = & $Compiler /nologo /utf-8 /showIncludes /EP $source 2>&1
    if ($LASTEXITCODE -ne 0) { throw "MSVC include-prefix probe failed: $($probeOutput -join [Environment]::NewLine)" }
    foreach ($line in $probeOutput) {
        $text = $line.ToString()
        $position = $text.Replace('/', '\').IndexOf($header, [StringComparison]::OrdinalIgnoreCase)
        if ($position -gt 0) { return $text.Substring(0, $position).TrimEnd() }
    }
    throw 'Cannot detect the MSVC include prefix. Supply -ShowIncludesPrefix explicitly.'
}
New-Item -ItemType Directory -Force -Path $BuildDirectory,(Join-Path $BuildDirectory 'tmp') | Out-Null
$env:TEMP = Join-Path $BuildDirectory 'tmp'
$env:TMP = $env:TEMP
$env:TMPDIR = $env:TEMP
$originalPath = $env:PATH
$env:INCLUDE = "$vcRoot\include;$WindowsSdkRoot\Include\$sdkVersion\ucrt;$WindowsSdkRoot\Include\$sdkVersion\shared;$WindowsSdkRoot\Include\$sdkVersion\um;$WindowsSdkRoot\Include\$sdkVersion\winrt"
$sanitizer = if ($Sanitize) { 'ON' } else { 'OFF' }
$x86BuildDirectory = Join-Path $BuildDirectory 'x86'
Push-Location -LiteralPath $BuildDirectory
try {
    foreach ($architecture in @('x86', 'x64')) {
        $compilerDirectory = Join-Path $vcRoot "bin\Hostx64\$architecture"
        $env:PATH = "$compilerDirectory;$WindowsSdkRoot\bin\$sdkVersion\x64;$cmakeRoot\CMake\bin;$cmakeRoot\Ninja;$originalPath"
        $env:LIB = "$vcRoot\lib\$architecture;$WindowsSdkRoot\Lib\$sdkVersion\ucrt\$architecture;$WindowsSdkRoot\Lib\$sdkVersion\um\$architecture"
        $architectureIncludePrefix = $ShowIncludesPrefix
        if (-not $architectureIncludePrefix) {
            $architectureIncludePrefix = Get-MsvcIncludePrefix -Compiler (Join-Path $compilerDirectory 'cl.exe') `
                -Directory (Join-Path $env:TEMP "showincludes-$architecture")
        }
        $architectureBuildDirectory = if ($architecture -eq 'x86') { $x86BuildDirectory } else { $BuildDirectory }
        $arguments = @('-S', $sourceRoot, '-B', $architectureBuildDirectory, '-G', 'Ninja',
            "-DCMAKE_CXX_COMPILER=$compilerDirectory\cl.exe", '-DCMAKE_BUILD_TYPE=RelWithDebInfo',
            '-DBUILD_TESTING=ON', "-DYINPUTGUARD_SANITIZE=$sanitizer")
        if ($architecture -eq 'x86') {
            $arguments += '-DYIG_X86_COMPONENTS_ONLY=ON'
        } else {
            $arguments += @('-DYIG_X86_COMPONENTS_ONLY=OFF', "-DYIG_X86_COMPONENTS_DIRECTORY=$x86BuildDirectory")
        }
        $arguments += "-DYIG_MSVC_INCLUDE_PREFIX=$architectureIncludePrefix"
        & $cmake @arguments
        if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
        & $cmake --build $architectureBuildDirectory
        if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
        if ($Sanitize) {
            $runtimeArchitecture = if ($architecture -eq 'x86') { 'i386' } else { 'x86_64' }
            $asanRuntime = Join-Path $compilerDirectory "clang_rt.asan_dynamic-$runtimeArchitecture.dll"
            if (-not (Test-Path -LiteralPath $asanRuntime)) { throw "AddressSanitizer runtime is missing: $asanRuntime" }
            Copy-Item -LiteralPath $asanRuntime -Destination $architectureBuildDirectory -Force
            if ($architecture -eq 'x64') {
                foreach ($testDirectory in @('production-test', 'routing-test', 'hook-cleanup-test', 'routing-missing-helper', 'routing-missing-library')) {
                    $destination = Join-Path $BuildDirectory $testDirectory
                    if (Test-Path -LiteralPath $destination -PathType Container) {
                        Copy-Item -LiteralPath $asanRuntime -Destination $destination -Force
                    }
                }
            }
        }
    }
    if ($Test) {
        & (Join-Path $cmakeRoot 'CMake\bin\ctest.exe') --test-dir $BuildDirectory --output-on-failure
        exit $LASTEXITCODE
    }
} finally {
    Pop-Location
}
