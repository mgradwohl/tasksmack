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
        'set "PATH=%~dp0fakebin;%~dp0..\..\..\Common7\IDE;%~dp0..\..\..\MSBuild\Current\Bin;C:\Fake Kits\Windows Kits\10\bin\10.0.99999.0\x64;C:\Fake Kits\Microsoft SDKs\Windows\v10.0A\bin\NETFX 4.8 Tools;C:\Fake Win\Microsoft.NET\Framework64\v4.0.30319;C:\Fake Win\Microsoft.NET\Framework\v4.0.30319;%PATH%"'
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

    # Entering again and again leaves PATH the same: what Visual Studio adds (its own folders, Windows Kits, SDKs,
    # .NET Framework) is dropped before each entry, a user's entries before and after survive in order, and a
    # repeated entry appears once.
    $script = "`$env:PATH = 'C:\UserBefore;C:\Program Files\LLVM\bin;C:\UserBefore\;' + `$env:PATH + ';C:\UserAfter'; " +
    "`$lengths = foreach (`$i in 1..4) { . '$devEnv' -InstallPath '$install' -Method VcVars 6>`$null; `$env:PATH }; " +
    "foreach (`$p in `$lengths) { 'P=' + `$p }"
    $output = & $pwsh -NoProfile -Command $script 2>&1 | Out-String
    Assert-True ($LASTEXITCODE -eq 0) "Repeated dot-sourcing failed:`n$output"
    $paths = @($output -split "`r?`n" | Where-Object { $_ -like 'P=*' } | ForEach-Object { $_.Substring(2) })
    Assert-True ($paths.Count -eq 4) "Expected four PATHs:`n$output"
    Assert-True ($paths[1] -ceq $paths[2] -and $paths[2] -ceq $paths[3]) "PATH changed between entries 2, 3 and 4:`n$($paths -join "`n")"
    $entries = $paths[3] -split ';'
    # Each entry the fake Visual Studio adds is there exactly once: dropped before entering, kept when PATH is copied
    # back (#5261 review). The fake's own entries only: a runner's PATH has real ones too (the Azure CLI's Microsoft
    # SDKs folder, say).
    foreach ($needle in @('Fake Kits\Windows Kits\10\bin\10.0.99999.0\x64', 'Fake Kits\Microsoft SDKs\Windows\v10.0A\bin\NETFX 4.8 Tools',
            'Fake Win\Microsoft.NET\Framework64\v4.0.30319', 'Fake Win\Microsoft.NET\Framework\v4.0.30319', 'fake vs*Common7\IDE',
            'fake vs*MSBuild\Current\Bin')) {
        $count = @($entries | Where-Object { $_ -like "*$needle" -or $_ -like "*$needle\" }).Count
        Assert-True ($count -eq 1) "PATH has $needle $count times, not once:`n$($paths[3])"
    }
    Assert-True (@($entries | Where-Object { $_ -like '*fakebin' }).Count -eq 1) "fakebin is not in PATH exactly once:`n$($paths[3])"
    $before = [array]::IndexOf($entries, 'C:\UserBefore')
    $llvm = [array]::IndexOf($entries, 'C:\Program Files\LLVM\bin')
    $after = [array]::IndexOf($entries, 'C:\UserAfter')
    Assert-True ($before -ge 0 -and $llvm -gt $before -and $after -gt $llvm) "The user's PATH entries did not survive in order:`n$($paths[3])"
    Assert-True (@($entries | Where-Object { $_ -like 'C:\UserBefore*' }).Count -eq 1) "The repeated user entry was not de-duplicated:`n$($paths[3])"

    # Get-CleanPath on its own (taken from the script's text, as it lives inside the script's scope).
    $ast = [System.Management.Automation.Language.Parser]::ParseFile($devEnv, [ref]$null, [ref]$null)
    $fn = $ast.Find({ param($n) $n -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -eq 'Get-CleanPath' }, $true)
    Assert-True ($null -ne $fn) 'Get-CleanPath not found in dev-env.ps1'
    . ([scriptblock]::Create($fn.Extent.Text))
    $vs = 'C:\Program Files\Microsoft Visual Studio\2022\Community'
    $in = @('C:\a', "$vs\Common7\IDE\", "$vs\VC\Tools\MSVC\14.4\bin", 'c:\A\', '', "${vs}X\bin", 'C:\Program Files (x86)\Windows Kits\10\bin\10.0.1\x64',
        'C:\Program Files (x86)\Microsoft SDKs\Windows\v10.0A\bin', 'C:\Windows\Microsoft.NET\Framework64\v4.0.30319', 'C:\Windows\Microsoft.NET\Framework', 'C:\Program Files\LLVM\bin', 'C:\b') -join ';'
    $got = Get-CleanPath -Path $in -Install $vs
    Assert-True ($got -ceq "C:\a;${vs}X\bin;C:\Program Files\LLVM\bin;C:\b") "Get-CleanPath with an install gave: $got"
    $got = Get-CleanPath -Path "C:\a;$vs\x;c:\A\;;C:\b" -Install ''
    Assert-True ($got -ceq "C:\a;$vs\x;C:\b") "Get-CleanPath without an install gave: $got"
    # Without an install (the PATH copied back), what Visual Studio just added stays (#5261 review).
    $got = Get-CleanPath -Path $in -Install ''
    Assert-True ($got -ceq ($in -replace ';;', ';' -replace ';c:\\A\\', '')) "Get-CleanPath without an install dropped an entry: $got"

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
