<#
.SYNOPSIS
    Enters the newest Visual Studio developer environment (x64 by default) (#4906).
.DESCRIPTION
    A Visual Studio update that removes an MSVC toolset (14.51 to 14.52, say) leaves the INCLUDE and LIB of
    already-open shells pointing at folders that are gone, and every build then fails. This script loads the
    current environment instead of adding to the stale one: it builds the environment in a child process that
    starts without INCLUDE, LIB, LIBPATH, the VS variables and the old toolset's PATH entries, then copies the
    result over this session's, so a stale value is replaced, never appended to.

    The Visual Studio is the newest one vswhere finds with the C++ tools (Build Tools included). The environment
    comes from Enter-VsDevShell (Microsoft.VisualStudio.DevShell.dll) when the installation has it, and from
    vcvars64.bat / vcvarsall.bat otherwise.

    Two ways to use it:
      . tools/dev-env.ps1                  # dot-sourced: the caller's own session gets the environment
      pwsh -NoProfile -File tools/dev-env.ps1 -Command '<one command line>'
    The second form runs the command line, as one string, through cmd.exe and exits with its exit code. Do not
    forward arguments through `pwsh -File wrapper.ps1 <exe> <args...>`: PowerShell splits an argument that
    starts with `-` at its first `:`, so --gtest_filter=-*OnDisplay*:UiScenario* would arrive in two pieces.
.PARAMETER Command
    A whole command line to run in the environment, as a single string.
.PARAMETER Arch
    x64 (the default) or arm64: the target architecture.
.PARAMETER Method
    Auto (Enter-VsDevShell when available, else vcvars), DevShell or VcVars.
.PARAMETER VsWherePath
    vswhere.exe to use instead of the installed one (a test seam).
.PARAMETER InstallPath
    A Visual Studio installation directory to use instead of asking vswhere (a test seam).
.EXAMPLE
    . tools/dev-env.ps1; clang-cl --version
.EXAMPLE
    pwsh -NoProfile -File tools/dev-env.ps1 -Command 'build\win-debug\bin\TaskSmackTests.exe --gtest_filter=-*OnDisplay*:UiScenario*'
#>
#Requires -Version 7
[CmdletBinding()]
param(
    [string]$Command,
    [ValidateSet('x64', 'arm64')]
    [string]$Arch = 'x64',
    [ValidateSet('Auto', 'DevShell', 'VcVars')]
    [string]$Method = 'Auto',
    [string]$VsWherePath,
    [string]$InstallPath
)

# Dot-sourced, `return` ends this script and keeps the caller's session; run as a script, `exit` sets the code.
$devEnvDotSourced = $MyInvocation.InvocationName -eq '.'
# Dot-sourced, this script runs in the caller's scope: its error preference is put back, and its helpers and
# variables removed, when it ends (the try/finally below), so the caller's session keeps only the environment.
$devEnvSavedErrorAction = $ErrorActionPreference
$ErrorActionPreference = 'Stop'
$devEnvComSpec = if ($env:ComSpec) { $env:ComSpec } else { 'cmd.exe' }

# The variables a Visual Studio environment sets (and a stale one leaves behind): removed before entering.
$devEnvVarPattern = '^(INCLUDE|LIB|LIBPATH|EXTERNAL_INCLUDE|CAExcludePath|IFCPATH|DevEnvDir|Platform|UCRTVersion|UniversalCRTSdkDir|' +
'VCIDEInstallDir|VCINSTALLDIR|VCToolsInstallDir|VCToolsRedistDir|VCToolsVersion|VSINSTALLDIR|VisualStudioVersion|' +
'VS\d+COMNTOOLS|VSCMD_.*|__VSCMD_.*|__DOTNET.*|Framework.*|NETFXSDK.*|WindowsLibPath|WindowsSdk.*|WindowsSDK.*)$'

function Stop-DevEnv {
    param([string]$Message)
    [Console]::Error.WriteLine("dev-env: $Message")
    $global:LASTEXITCODE = 1
    if ($devEnvDotSourced) { return }
    exit 1
}

function Find-VsInstall {
    if ($InstallPath) {
        if (Test-Path -LiteralPath $InstallPath -PathType Container) { return $InstallPath }
        return $null
    }
    $vswhere = $VsWherePath
    if (-not $vswhere) {
        $vswhere = Join-Path ([Environment]::GetFolderPath('ProgramFilesX86')) 'Microsoft Visual Studio\Installer\vswhere.exe'
    }
    if (-not (Test-Path -LiteralPath $vswhere)) { return $null }
    try {
        $found = @(& $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath 2>$null)
    }
    catch { return $null }
    $first = $found | ForEach-Object { "$_".Trim() } | Where-Object { $_ } | Select-Object -First 1
    if ($first -and (Test-Path -LiteralPath $first -PathType Container)) { return $first }
    return $null
}

# Start a process with the stale Visual Studio variables and toolset PATH entries removed from its environment,
# and return its standard output lines (the process's exit code is checked).
function Invoke-CleanChild {
    param([string]$FileName, [string[]]$ArgumentList, [string]$RawArguments)
    $psi = [System.Diagnostics.ProcessStartInfo]::new($FileName)
    if ($RawArguments) { $psi.Arguments = $RawArguments } else { foreach ($a in $ArgumentList) { $psi.ArgumentList.Add($a) } }
    $psi.UseShellExecute = $false
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError = $true
    $psi.StandardOutputEncoding = [System.Text.Encoding]::UTF8
    foreach ($name in @($psi.Environment.Keys)) {
        if ($name -match $devEnvVarPattern) { $null = $psi.Environment.Remove($name) }
    }
    $path = $psi.Environment['PATH']
    if ($path) {
        $kept = $path -split ';' | Where-Object { $_ -and $_ -notmatch '\\VC\\Tools\\MSVC\\' }
        $psi.Environment['PATH'] = $kept -join ';'
    }
    $process = [System.Diagnostics.Process]::Start($psi)
    $stderr = $process.StandardError.ReadToEndAsync()
    $stdout = $process.StandardOutput.ReadToEnd()
    $process.WaitForExit()
    if ($process.ExitCode -ne 0) {
        throw "$FileName exited with $($process.ExitCode): $($stderr.Result.Trim())"
    }
    return $stdout -split '\r?\n'
}

function Get-DevShellEnvironment {
    param([string]$Install, [string]$ArchName)
    $dll = Join-Path $Install 'Common7\Tools\Microsoft.VisualStudio.DevShell.dll'
    $hostArch = if ($env:PROCESSOR_ARCHITECTURE -eq 'ARM64') { 'arm64' } else { 'x64' }
    $script = "Import-Module -Name '$($dll.Replace("'", "''"))'; " +
    "Enter-VsDevShell -VsInstallPath '$($Install.Replace("'", "''"))' -SkipAutomaticLocation -DevCmdArguments '-arch=$ArchName -host_arch=$hostArch' | Out-Null; " +
    "foreach (`$e in [Environment]::GetEnvironmentVariables().GetEnumerator()) { '{0}={1}' -f `$e.Key, `$e.Value }"
    $pwsh = (Get-Process -Id $PID).Path
    return Invoke-CleanChild -FileName $pwsh -ArgumentList @('-NoProfile', '-NonInteractive', '-Command', $script)
}

function Get-VcVarsEnvironment {
    param([string]$Install, [string]$ArchName)
    $build = Join-Path $Install 'VC\Auxiliary\Build'
    if ($ArchName -eq 'x64') {
        $call = '"' + (Join-Path $build 'vcvars64.bat') + '"'
        $bat = Join-Path $build 'vcvars64.bat'
    }
    else {
        $hostArch = if ($env:PROCESSOR_ARCHITECTURE -eq 'ARM64') { 'arm64' } else { 'x64' }
        $target = if ($hostArch -eq 'arm64') { 'arm64' } else { 'x64_arm64' }
        $bat = Join-Path $build 'vcvarsall.bat'
        $call = '"' + $bat + '" ' + $target
    }
    if (-not (Test-Path -LiteralPath $bat)) { throw "$bat not found" }
    # cmd /s strips the outer quotes; the set after vcvars prints every variable as NAME=VALUE.
    $raw = '/d /s /c "chcp 65001 >nul & call ' + $call + ' >nul && set"'
    return Invoke-CleanChild -FileName $devEnvComSpec -RawArguments $raw
}

try {
    $install = Find-VsInstall
    if (-not $install) {
        Stop-DevEnv 'no Visual Studio with the C++ tools (Microsoft.VisualStudio.Component.VC.Tools.x86.x64) found. Run pwsh tools/setup-dev.ps1 to install Visual Studio 2026 Build Tools.'
        return
    }

    $useDevShell = $Method -eq 'DevShell' -or ($Method -eq 'Auto' -and (Test-Path -LiteralPath (Join-Path $install 'Common7\Tools\Microsoft.VisualStudio.DevShell.dll')))
    try {
        $lines = if ($useDevShell) { Get-DevShellEnvironment -Install $install -ArchName $Arch } else { Get-VcVarsEnvironment -Install $install -ArchName $Arch }
    }
    catch {
        Stop-DevEnv "could not enter the Visual Studio environment of $install : $_"
        return
    }

    # Parse NAME=VALUE (cmd's own "=C:=..." entries start with =, and are skipped).
    $newEnv = [ordered]@{}
    foreach ($line in $lines) {
        if ($line -match '^([^=\s][^=]*)=(.*)$') { $newEnv[$Matches[1]] = $Matches[2] }
    }
    if (-not $newEnv.Contains('INCLUDE') -or -not $newEnv.Contains('LIB')) {
        Stop-DevEnv "entering $install did not set INCLUDE and LIB"
        return
    }

    # Replace, don't merge: drop the session's stale Visual Studio variables the new environment doesn't set.
    foreach ($entry in @(Get-ChildItem Env:)) {
        if ($entry.Name -match $devEnvVarPattern -and -not $newEnv.Contains($entry.Name)) {
            [Environment]::SetEnvironmentVariable($entry.Name, $null, 'Process')
        }
    }
    foreach ($name in $newEnv.Keys) {
        if ([Environment]::GetEnvironmentVariable($name, 'Process') -ne $newEnv[$name]) {
            [Environment]::SetEnvironmentVariable($name, $newEnv[$name], 'Process')
        }
    }

    $toolset = if ($newEnv.Contains('VCToolsVersion')) { $newEnv['VCToolsVersion'] } else { 'unknown version' }
    Write-Host "dev-env: entered Visual Studio at $install (MSVC toolset $toolset, $Arch)"

    if ($PSBoundParameters.ContainsKey('Command')) {
        $psi = [System.Diagnostics.ProcessStartInfo]::new($devEnvComSpec)
        $psi.Arguments = '/d /s /c "' + $Command + '"'
        $psi.UseShellExecute = $false
        $process = [System.Diagnostics.Process]::Start($psi)
        $process.WaitForExit()
        $global:LASTEXITCODE = $process.ExitCode
        if (-not $devEnvDotSourced) { exit $process.ExitCode }
    }
}
finally {
    if ($devEnvDotSourced) {
        $ErrorActionPreference = $devEnvSavedErrorAction
        Remove-Item -Path Function:Stop-DevEnv, Function:Find-VsInstall, Function:Invoke-CleanChild, Function:Get-DevShellEnvironment,
            Function:Get-VcVarsEnvironment -ErrorAction SilentlyContinue
        Remove-Variable -Name Command, Arch, Method, VsWherePath, InstallPath, devEnvComSpec, devEnvVarPattern, install,
            useDevShell, lines, newEnv, toolset, devEnvSavedErrorAction, devEnvDotSourced -ErrorAction SilentlyContinue
    }
}
