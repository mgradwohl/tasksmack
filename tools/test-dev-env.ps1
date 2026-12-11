# Tests for tools/dev-env.ps1 (#4906), against a fake Visual Studio installation (a vcvars64.bat that sets
# INCLUDE, LIB and VCToolsVersion the way the real one does, by prepending to what is already there) and a fake
# vswhere, so no Visual Studio is needed: a stale INCLUDE is replaced, not appended to; dot-sourcing changes the
# caller's session; -Command hands a colon-separated --gtest_filter to the command whole and returns its exit code;
# no Visual Studio gives a clear message and a non-zero exit. Registered in CTest on Windows with PowerShell 7;
# can also run directly with pwsh -File.
#Requires -Version 7
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

function Assert-True {
    param([bool]$Condition, [string]$Message)
    if (-not $Condition) { throw $Message }
}

$devEnv = Join-Path $PSScriptRoot 'dev-env.ps1'
$pwsh = (Get-Process -Id $PID).Path
$root = Join-Path ([IO.Path]::GetTempPath()) "tasksmack-dev-env-tests-$([guid]::NewGuid().ToString('N'))"
try {
    # The fake installation's folder has a space, as "Program Files (x86)" does.
    $install = Join-Path $root 'fake vs\Build Tools'
    $build = Join-Path $install 'VC\Auxiliary\Build'
    New-Item -ItemType Directory -Path $build -Force | Out-Null
    $bat = @(
        '@echo off',
        'set "INCLUDE=%~dp0fakeinclude;%INCLUDE%"',
        'set "LIB=%~dp0fakelib;%LIB%"',
        'set "VCToolsVersion=14.99.12345"',
        'set "VSINSTALLDIR=%~dp0"',
        'set "PATH=%~dp0fakebin;%PATH%"'
    ) -join "`r`n"
    [IO.File]::WriteAllText((Join-Path $build 'vcvars64.bat'), "$bat`r`n")
    $fakeVswhere = Join-Path $root 'vswhere.cmd'
    [IO.File]::WriteAllText($fakeVswhere, "@echo $install`r`n")
    $echoArgs = Join-Path $root 'echoargs.cmd'
    [IO.File]::WriteAllText($echoArgs, "@echo ARGS[%*]`r`n@exit /b 7`r`n")

    # The session's stale environment: a removed toolset in INCLUDE, LIB and PATH, and a stale VCToolsInstallDir.
    $stale = 'C:\Fake\VC\Tools\MSVC\14.51.0'
    $staleEnv = {
        $env:INCLUDE = 'C:\Fake\VC\Tools\MSVC\14.51.0\include'
        $env:LIB = 'C:\Fake\VC\Tools\MSVC\14.51.0\lib\x64'
        $env:VCToolsInstallDir = 'C:\Fake\VC\Tools\MSVC\14.51.0\'
        $env:PATH = 'C:\Fake\VC\Tools\MSVC\14.51.0\bin\Hostx64\x64;' + $env:PATH
    }

    # Dot-sourced with the installation given: the caller's session gets the new environment, replacing the stale one.
    foreach ($case in @(
            @{ Name = 'InstallPath'; Args = "-InstallPath '$install' -Method VcVars" }
            @{ Name = 'VsWherePath'; Args = "-VsWherePath '$fakeVswhere' -Method VcVars" }
        )) {
        $script = "$staleEnv; . '$devEnv' $($case.Args); 'INCLUDE=' + `$env:INCLUDE; 'LIB=' + `$env:LIB; 'VER=' + `$env:VCToolsVersion; 'DIR=[' + `$env:VCToolsInstallDir + ']'; 'PATH=' + `$env:PATH"
        $output = & $pwsh -NoProfile -Command $script 2>&1 | Out-String
        $label = $case.Name
        Assert-True ($LASTEXITCODE -eq 0) "[$label] dot-sourcing failed:`n$output"
        Assert-True ($output -match 'dev-env: entered Visual Studio at .*\(MSVC toolset 14\.99\.12345, x64\)') "[$label] no entered line:`n$output"
        Assert-True ($output -match '(?m)^VER=14\.99\.12345\s*$') "[$label] VCToolsVersion not set in the caller's session:`n$output"
        Assert-True ($output -match '(?m)^INCLUDE=.*fakeinclude;?\s*$') "[$label] INCLUDE is not just the new one:`n$output"
        Assert-True ($output -match '(?m)^LIB=.*fakelib;?\s*$') "[$label] LIB is not just the new one:`n$output"
        Assert-True (-not $output.Contains($stale)) "[$label] the stale toolset survived:`n$output"
        Assert-True ($output -match '(?m)^DIR=\[\]\s*$') "[$label] the stale VCToolsInstallDir survived:`n$output"
        Assert-True ($output -match '(?m)^PATH=.*fakebin') "[$label] the new PATH entry is missing:`n$output"
    }

    # Dot-sourced, it changes the caller's environment and nothing else: the caller's own variables (even ones named
    # like its parameters), functions and error preference survive, and none of the script's are left behind,
    # whether it entered Visual Studio or found none.
    foreach ($case in @(
            @{ Name = 'entered'; Args = "-InstallPath '$install' -Method VcVars" }
            @{ Name = 'none found'; Args = "-InstallPath '$(Join-Path $root 'nothing-here')'" }
        )) {
        $script = "`$ErrorActionPreference = 'Continue'; `$Command = 'mine-c'; `$Arch = 'mine-a'; `$install = 'mine-i'; " +
        "function Find-VsInstall { 'mine-f' }; . '$devEnv' $($case.Args) 2>`$null; " +
        "'EAP=' + `$ErrorActionPreference; 'MINE=' + `$Command + ',' + `$Arch + ',' + `$install + ',' + (Find-VsInstall); " +
        "'LEFT=' + [bool](Get-Variable vsVarPattern, newEnv, json, DevEnvCommand, DevEnvArch -ErrorAction SilentlyContinue) + ',' + " +
        "[bool](Get-Command Invoke-CleanChild -ErrorAction SilentlyContinue)"
        $output = & $pwsh -NoProfile -Command $script 2>&1 | Out-String
        $label = $case.Name
        Assert-True ($output -match '(?m)^EAP=Continue\s*$') "[$label] the caller's ErrorActionPreference changed:`n$output"
        Assert-True ($output -match '(?m)^MINE=mine-c,mine-a,mine-i,mine-f\s*$') "[$label] the caller's own variables or function changed:`n$output"
        Assert-True ($output -match '(?m)^LEFT=False,False\s*$') "[$label] the script's variables or helpers were left in the caller's session:`n$output"
    }

    # A variable whose value spans lines (a PEM key, say) comes through unchanged.
    $script = "`$env:DEVENV_MULTILINE = `"line one`nline two`nline three`"; . '$devEnv' -InstallPath '$install' -Method VcVars; " +
    "'LINES=' + (`$env:DEVENV_MULTILINE -split '\n').Count"
    $output = & $pwsh -NoProfile -Command $script 2>&1 | Out-String
    Assert-True ($output -match '(?m)^LINES=3\s*$') "A multi-line environment variable was cut short:`n$output"

    # -Command: the colon-separated gtest filter arrives whole, and the command's exit code is the script's.
    $filter = '--gtest_filter=-*OnDisplay*:UiScenario*:ApplicationTest.*'
    $output = & $pwsh -NoProfile -File $devEnv -InstallPath $install -Method VcVars -Command ('"' + $echoArgs + '" ' + $filter) 2>&1 | Out-String
    Assert-True ($LASTEXITCODE -eq 7) "-Command must return the command's exit code 7, got $LASTEXITCODE`:`n$output"
    Assert-True ($output.Contains("ARGS[$filter]")) "The filter did not arrive whole:`n$output"

    # The command runs in the new environment.
    $output = & $pwsh -NoProfile -File $devEnv -InstallPath $install -Method VcVars -Command 'echo VER=%VCToolsVersion%' 2>&1 | Out-String
    Assert-True ($LASTEXITCODE -eq 0 -and $output -match '(?m)^VER=14\.99\.12345\s*$') "-Command did not see the environment:`n$output"

    # No Visual Studio: a clear message and a non-zero exit, from the script and when dot-sourced.
    $missing = Join-Path $root 'nothing-here'
    foreach ($arguments in @(@('-InstallPath', $missing), @('-VsWherePath', $missing))) {
        $output = & $pwsh -NoProfile -File $devEnv @arguments 2>&1 | Out-String
        Assert-True ($LASTEXITCODE -ne 0) "No Visual Studio ($arguments) must exit non-zero"
        Assert-True ($output -match 'dev-env: no Visual Studio with the C\+\+ tools') "No Visual Studio ($arguments) message:`n$output"
        Assert-True ($output.Contains('setup-dev.ps1')) "The message must name the fix:`n$output"
    }
    $output = & $pwsh -NoProfile -Command ". '$devEnv' -InstallPath '$missing'; 'still here, exit=' + `$LASTEXITCODE" 2>&1 | Out-String
    Assert-True ($output -match 'still here, exit=1') "Dot-sourced with no Visual Studio must keep the session and set the exit code 1:`n$output"

    Write-Host 'dev-env.ps1 tests passed'
}
finally {
    Remove-Item -LiteralPath $root -Recurse -Force -ErrorAction SilentlyContinue
}
