<#
.SYNOPSIS
    Enters the newest Visual Studio developer environment (x64 by default) (#4906).
.DESCRIPTION
    A Visual Studio update that removes an MSVC toolset (14.51 to 14.52, say) leaves the INCLUDE and LIB of
    already-open shells pointing at folders that are gone, and every build then fails. This script loads the
    current environment instead of adding to the stale one: it builds the environment in a child process that
    starts without INCLUDE, LIB, LIBPATH, the VS variables and every PATH entry Visual Studio adds (its own
    folders, the Windows Kits and SDK tool folders, the .NET Framework folders), then copies the result over
    this session's, so a stale value is replaced, never appended to. PATH is also de-duplicated, so entering
    again and again leaves it the same length (it would otherwise reach cmd's 8191-character limit, where
    VsDevCmd fails).

    The Visual Studio is the newest one vswhere finds with the C++ tools (Build Tools included). The environment
    comes from Enter-VsDevShell (Microsoft.VisualStudio.DevShell.dll) when the installation has it, and from
    vcvars64.bat / vcvarsall.bat otherwise.

    Two ways to use it:
      . tools/dev-env.ps1                  # dot-sourced: the caller's own session gets the environment
      pwsh -NoProfile -File tools/dev-env.ps1 -Command '<one command line>'
    The second form runs the command line, as one string, through cmd.exe and exits with its exit code. Do not
    forward arguments through `pwsh -File wrapper.ps1 <exe> <args...>`: PowerShell splits an argument that
    starts with `-` at its first `:`, so --gtest_filter=-*OnDisplay*:UiScenario* would arrive in two pieces.
.PARAMETER DevEnvCommand
    -Command: a whole command line to run in the environment, as a single string.
.PARAMETER DevEnvArch
    -Arch: x64 (the default) or arm64, the target architecture.
.PARAMETER DevEnvMethod
    -Method: Auto (Enter-VsDevShell when available, else vcvars), DevShell or VcVars.
.PARAMETER DevEnvVsWherePath
    -VsWherePath: a vswhere.exe to use instead of the installed one (a test seam).
.PARAMETER DevEnvInstallPath
    -InstallPath: a Visual Studio installation directory to use instead of asking vswhere (a test seam).
.EXAMPLE
    . tools/dev-env.ps1; clang-cl --version
.EXAMPLE
    pwsh -NoProfile -File tools/dev-env.ps1 -Command 'build\win-debug\bin\TaskSmackTests.exe --gtest_filter=-*OnDisplay*:UiScenario*'
#>
#Requires -Version 7
# The parameters carry a DevEnv prefix and the public names as aliases: dot-sourced, a script's parameters are
# bound in the caller's scope, and a plain $Command or $Arch there would be overwritten. Everything else runs in
# a child scope (the & { } below), so the caller keeps its own variables, functions and error preference, and
# only the process environment changes.
[CmdletBinding()]
param(
    [Alias('Command')]
    [string]$DevEnvCommand,
    [Alias('Arch')]
    [ValidateSet('x64', 'arm64')]
    [string]$DevEnvArch = 'x64',
    [Alias('Method')]
    [ValidateSet('Auto', 'DevShell', 'VcVars')]
    [string]$DevEnvMethod = 'Auto',
    [Alias('VsWherePath')]
    [string]$DevEnvVsWherePath,
    [Alias('InstallPath')]
    [string]$DevEnvInstallPath
)

& {
    param([bool]$DotSourced, [bool]$HasCommand, [string]$Command, [string]$Arch, [string]$Method, [string]$VsWherePath,
        [string]$InstallPath)

    $ErrorActionPreference = 'Stop'
    $comSpec = if ($env:ComSpec) { $env:ComSpec } else { 'cmd.exe' }
    $pwsh = (Get-Process -Id $PID).Path

    # The variables a Visual Studio environment sets (and a stale one leaves behind): removed before entering.
    $vsVarPattern = '^(INCLUDE|LIB|LIBPATH|EXTERNAL_INCLUDE|CAExcludePath|IFCPATH|DevEnvDir|Platform|UCRTVersion|UniversalCRTSdkDir|' +
    'VCIDEInstallDir|VCINSTALLDIR|VCToolsInstallDir|VCToolsRedistDir|VCToolsVersion|VSINSTALLDIR|VisualStudioVersion|' +
    'VS\d+COMNTOOLS|VSCMD_.*|__VSCMD_.*|__DOTNET.*|Framework.*|NETFXSDK.*|WindowsLibPath|WindowsSdk.*|WindowsSDK.*)$'

    # Prints the whole environment as JSON, so a value spanning lines (a PEM key, say) survives the trip intact.
    $dumpEnv = [Convert]::ToBase64String([Text.Encoding]::Unicode.GetBytes(
            '[Console]::OutputEncoding = [Text.Encoding]::UTF8; [Environment]::GetEnvironmentVariables() | ConvertTo-Json -Compress'))

    function Stop-DevEnv {
        param([string]$Message)
        [Console]::Error.WriteLine("dev-env: $Message")
        $global:LASTEXITCODE = 1
        if (-not $DotSourced) { exit 1 }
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

    # Returns a PATH string without empty or repeated entries (case-insensitive, a trailing backslash ignored, the
    # first one kept). With -Install, before entering, also without the entries Visual Studio's environment adds
    # (everything under the installation being entered, the Windows Kits bin and Microsoft SDKs\Windows folders, the
    # .NET Framework folders and the MSVC toolset folders). Everything else keeps its order, so entering twice gives
    # the same PATH.
    function Get-CleanPath {
        param([string]$Path, [string]$Install)
        $root = if ($Install) { $Install.TrimEnd('\', '/') + '\' } else { $null }
        $vsPathPattern = '\\VC\\Tools\\MSVC\\|\\Windows Kits\\\d+\\bin\\|\\Microsoft SDKs\\Windows\\|\\Microsoft\.NET\\Framework(64)?(\\|$)'
        $seen = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
        $kept = [System.Collections.Generic.List[string]]::new()
        foreach ($entry in ($Path -split ';')) {
            if (-not $entry.Trim()) { continue }
            $normalized = $entry.Trim().TrimEnd('\', '/')
            # Only before entering (with -Install): the PATH copied back holds the entries Visual Studio just added.
            if ($root -and ($normalized + '\').StartsWith($root, [StringComparison]::OrdinalIgnoreCase)) { continue }
            if ($root -and ($normalized + '\') -match $vsPathPattern) { continue }
            if ($seen.Add($normalized)) { $kept.Add($entry) }
        }
        return $kept -join ';'
    }

    # Start a process with the stale Visual Studio variables and every PATH entry Visual Studio adds removed from
    # its environment, and return its standard output (the process's exit code is checked).
    function Invoke-CleanChild {
        param([string]$FileName, [string[]]$ArgumentList, [string]$RawArguments, [string]$Install)
        $psi = [System.Diagnostics.ProcessStartInfo]::new($FileName)
        if ($RawArguments) { $psi.Arguments = $RawArguments } else { foreach ($a in $ArgumentList) { $psi.ArgumentList.Add($a) } }
        $psi.UseShellExecute = $false
        $psi.RedirectStandardOutput = $true
        $psi.RedirectStandardError = $true
        $psi.StandardOutputEncoding = [System.Text.Encoding]::UTF8
        foreach ($name in @($psi.Environment.Keys)) {
            if ($name -match $vsVarPattern) { $null = $psi.Environment.Remove($name) }
        }
        $path = $psi.Environment['PATH']
        if ($path) { $psi.Environment['PATH'] = Get-CleanPath -Path $path -Install $Install }
        $process = [System.Diagnostics.Process]::Start($psi)
        $stderr = $process.StandardError.ReadToEndAsync()
        $stdout = $process.StandardOutput.ReadToEnd()
        $process.WaitForExit()
        if ($process.ExitCode -ne 0) {
            throw "$FileName exited with $($process.ExitCode): $($stderr.Result.Trim())"
        }
        return $stdout
    }

    function Get-DevShellEnvironment {
        param([string]$Install, [string]$ArchName)
        $dll = Join-Path $Install 'Common7\Tools\Microsoft.VisualStudio.DevShell.dll'
        $hostArch = if ($env:PROCESSOR_ARCHITECTURE -eq 'ARM64') { 'arm64' } else { 'x64' }
        $script = "Import-Module -Name '$($dll.Replace("'", "''"))'; " +
        "Enter-VsDevShell -VsInstallPath '$($Install.Replace("'", "''"))' -SkipAutomaticLocation -DevCmdArguments '-arch=$ArchName -host_arch=$hostArch' | Out-Null; " +
        '[Console]::OutputEncoding = [Text.Encoding]::UTF8; [Environment]::GetEnvironmentVariables() | ConvertTo-Json -Compress'
        return Invoke-CleanChild -FileName $pwsh -ArgumentList @('-NoProfile', '-NonInteractive', '-Command', $script) -Install $Install
    }

    function Get-VcVarsEnvironment {
        param([string]$Install, [string]$ArchName)
        $build = Join-Path $Install 'VC\Auxiliary\Build'
        if ($ArchName -eq 'x64') {
            $bat = Join-Path $build 'vcvars64.bat'
            $call = '"' + $bat + '"'
        }
        else {
            $hostArch = if ($env:PROCESSOR_ARCHITECTURE -eq 'ARM64') { 'arm64' } else { 'x64' }
            $target = if ($hostArch -eq 'arm64') { 'arm64' } else { 'x64_arm64' }
            $bat = Join-Path $build 'vcvarsall.bat'
            $call = '"' + $bat + '" ' + $target
        }
        if (-not (Test-Path -LiteralPath $bat)) { throw "$bat not found" }
        # cmd /s strips the outer quotes. After vcvars, a PowerShell prints the environment as JSON: cmd's own `set`
        # would print a multi-line value as several lines, and lose it.
        $raw = '/d /s /c "call ' + $call + ' >nul && "' + $pwsh + '" -NoProfile -NonInteractive -EncodedCommand ' + $dumpEnv + '"'
        return Invoke-CleanChild -FileName $comSpec -RawArguments $raw -Install $Install
    }

    $install = Find-VsInstall
    if (-not $install) {
        Stop-DevEnv 'no Visual Studio with the C++ tools (Microsoft.VisualStudio.Component.VC.Tools.x86.x64) found. Run pwsh tools/setup-dev.ps1 to install Visual Studio 2026 Build Tools.'
        return
    }

    $useDevShell = $Method -eq 'DevShell' -or ($Method -eq 'Auto' -and (Test-Path -LiteralPath (Join-Path $install 'Common7\Tools\Microsoft.VisualStudio.DevShell.dll')))
    try {
        $json = if ($useDevShell) { Get-DevShellEnvironment -Install $install -ArchName $Arch } else { Get-VcVarsEnvironment -Install $install -ArchName $Arch }
        $newEnv = $json | ConvertFrom-Json -AsHashtable
    }
    catch {
        Stop-DevEnv "could not enter the Visual Studio environment of $install : $_"
        return
    }
    if ($null -eq $newEnv -or -not $newEnv.ContainsKey('INCLUDE') -or -not $newEnv.ContainsKey('LIB')) {
        Stop-DevEnv "entering $install did not set INCLUDE and LIB"
        return
    }

    # Replace, don't merge: drop the session's stale Visual Studio variables the new environment doesn't set.
    foreach ($entry in @(Get-ChildItem Env:)) {
        if ($entry.Name -match $vsVarPattern -and -not $newEnv.ContainsKey($entry.Name)) {
            [Environment]::SetEnvironmentVariable($entry.Name, $null, 'Process')
        }
    }
    # Only what Visual Studio sets is taken: its own variables, PATH, and variables the session doesn't have yet.
    # Any other variable keeps the session's value, since Enter-VsDevShell reads the environment back through
    # cmd's `set` and cuts a value that spans lines (a PEM key, say) to its first line.
    foreach ($name in $newEnv.Keys) {
        $current = [Environment]::GetEnvironmentVariable($name, 'Process')
        $owned = $name -match $vsVarPattern -or $name -eq 'PATH' -or $null -eq $current
        $value = if ($name -eq 'PATH') { Get-CleanPath -Path $newEnv[$name] } else { $newEnv[$name] }
        if ($owned -and $current -cne $value) {
            [Environment]::SetEnvironmentVariable($name, $value, 'Process')
        }
    }

    $toolset = if ($newEnv.ContainsKey('VCToolsVersion')) { $newEnv['VCToolsVersion'] } else { 'unknown version' }
    Write-Host "dev-env: entered Visual Studio at $install (MSVC toolset $toolset, $Arch)"

    if ($HasCommand) {
        $psi = [System.Diagnostics.ProcessStartInfo]::new($comSpec)
        $psi.Arguments = '/d /s /c "' + $Command + '"'
        $psi.UseShellExecute = $false
        $process = [System.Diagnostics.Process]::Start($psi)
        $process.WaitForExit()
        $global:LASTEXITCODE = $process.ExitCode
        if (-not $DotSourced) { exit $process.ExitCode }
    }
} ($MyInvocation.InvocationName -eq '.') $PSBoundParameters.ContainsKey('DevEnvCommand') $DevEnvCommand $DevEnvArch $DevEnvMethod $DevEnvVsWherePath $DevEnvInstallPath

# Dot-sourced, the parameters were bound in the caller's scope: take them out again.
if ($MyInvocation.InvocationName -eq '.') {
    Remove-Variable -Name DevEnvCommand, DevEnvArch, DevEnvMethod, DevEnvVsWherePath, DevEnvInstallPath -ErrorAction SilentlyContinue
}
