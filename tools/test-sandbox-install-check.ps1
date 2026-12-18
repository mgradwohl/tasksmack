# Tests for tools/sandbox-install-check.ps1 (#4854): its argument checks, the .wsb it writes and the check script
# that runs inside the Sandbox. No Sandbox starts and nothing is downloaded (-WriteOnly). Registered in CTest on
# Windows with PowerShell 7; can also run directly with pwsh -File.
#Requires -Version 7
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

function Assert-True {
    param([bool]$Condition, [string]$Message)
    if (-not $Condition) { throw $Message }
}

$script = Join-Path $PSScriptRoot 'sandbox-install-check.ps1'
$errors = $null
[void][System.Management.Automation.Language.Parser]::ParseFile($script, [ref]$null, [ref]$errors)
Assert-True (@($errors).Count -eq 0) "sandbox-install-check.ps1 does not parse: $errors"

. $script

# The .wsb: valid XML, the mapped folder read-write at C:\ws, the LogonCommand, and networking by mode.
$wsb = New-SandboxConfig -HostFolder 'C:\Temp\check one' -ScriptName 'inside.ps1'
$xml = [xml]$wsb
Assert-True ($xml.Configuration.Networking -eq 'Disable') 'networking is off without winget'
Assert-True ($xml.Configuration.MappedFolders.MappedFolder.HostFolder -eq 'C:\Temp\check one') 'host folder'
Assert-True ($xml.Configuration.MappedFolders.MappedFolder.SandboxFolder -eq 'C:\ws') 'sandbox folder'
Assert-True ($xml.Configuration.MappedFolders.MappedFolder.ReadOnly -eq 'false') 'mapped folder is read-write'
Assert-True ($xml.Configuration.LogonCommand.Command -eq 'powershell.exe -NoProfile -ExecutionPolicy Bypass -File C:\ws\inside.ps1') 'logon command'
Assert-True (([xml](New-SandboxConfig -HostFolder 'C:\x' -ScriptName 'a.ps1' -Network)).Configuration.Networking -eq 'Enable') 'networking on with -Network'
# #4875: the vGPU is on, or TaskSmack has no OpenGL 3.3 driver in the Sandbox and stops at an error dialog.
Assert-True ($xml.Configuration.vGPU -eq 'Enable') 'the .wsb turns the vGPU on'

# The in-Sandbox script: parses, is ASCII (Windows PowerShell 5.1 reads it as the ANSI code page), fills every
# token, and carries the checks.
$direct = New-CheckScript -InstallerName 'TaskSmack-0.11.0-win64.exe' -ExpectedVersion '0.11.0' -OutDirExpression '(Split-Path -Parent $MyInvocation.MyCommand.Path)'
$viaWinget = New-CheckScript -InstallerName 'winget manifest 0.11.0' -ExpectedVersion '0.11.0' -ViaWinGet -OutDirExpression "(Join-Path `$env:USERPROFILE 'Desktop\x')"
foreach ($text in $direct, $viaWinget) {
    $parseErrors = $null
    [void][System.Management.Automation.Language.Parser]::ParseInput($text, [ref]$null, [ref]$parseErrors)
    Assert-True (@($parseErrors).Count -eq 0) "the generated check script does not parse: $parseErrors"
    Assert-True ($text -notmatch '[^\x00-\x7F]') 'the generated check script must be ASCII-only'
    Assert-True ($text -notmatch '__[A-Z]+__') 'a template token was left unfilled'
    foreach ($needle in 'WOW6432Node', 'TaskSmack Contributors', "expectedVersion = '0.11.0'", 'RESULT: ', "'DONE'", 'results.md', 'AddSeconds(60)') {
        Assert-True ($text.Contains($needle)) "the generated check script lacks '$needle'"
    }
}
Assert-True ($direct.Contains("-ArgumentList '/S' -Wait -PassThru")) 'direct mode installs silently'
Assert-True ($direct.Contains('Uninstall.exe') -and $direct.Contains('87')) 'direct mode runs the uninstaller and names exit 87'
Assert-True (-not $direct.Contains('winget uninstall')) 'direct mode does not use winget'
Assert-True ($viaWinget.Contains('uninstall --name TaskSmack --exact --silent') -and -not $viaWinget.Contains("-ArgumentList '/S'")) 'winget mode uninstalls through winget'

# #4875: the run passes only when TaskSmack's log reaches its main loop, not merely when the process is alive.
Assert-True ($direct.Contains("runApp = '1'") -and $viaWinget.Contains("runApp = ''")) 'the direct check runs TaskSmack; the winget one skips it'
Assert-True ($direct.Contains('Entering main loop') -and $direct.Contains('-RedirectStandardOutput')) 'the run reads TaskSmack''s captured log'
Assert-True ($direct.Contains('TASKSMACK_CONFIG_DIR') -and $direct.Contains('\[critical\]')) 'the run uses its own config folder and reports a [critical] line'
Assert-True (-not $direct.Contains("'WARN'")) 'an exit at startup is no longer a WARN'
Assert-True ($direct.Contains("updateCheck = ''")) 'no update check without -UpdateCheck'
$withUpdate = New-CheckScript -InstallerName 'TaskSmack-0.11.0-win64.exe' -ExpectedVersion '0.11.0' -WithUpdateCheck -OutDirExpression '(Split-Path -Parent $MyInvocation.MyCommand.Path)'
Assert-True ($withUpdate.Contains("updateCheck = '1'") -and $withUpdate.Contains("'check_daily = true'")) 'the update check turns check_daily on'
Assert-True ($withUpdate.Contains('is available|up to date') -and $withUpdate.Contains('Update check failed')) 'the update check reads its result from the log'

# The in-Sandbox run decision, executed: the generated script's run section, with Start-Process faked so a process
# that is alive but never reached its main loop FAILs, an exit FAILs, and only a log with the main loop PASSes.
function Invoke-RunSection {
    param([string[]]$LogLines, [bool]$Exited, [string]$UpdateCheckFlag = '')
    $outDir = Join-Path ([System.IO.Path]::GetTempPath()) "tasksmack-run-section-$PID-$([guid]::NewGuid().ToString('N'))"
    New-Item -ItemType Directory -Force $outDir | Out-Null
    try {
        $start = $direct.IndexOf('    if (-not $runApp)')
        $end = $direct.IndexOf('    # Nothing to uninstall')
        $section = $direct.Substring($start, $end - $start)
        $prelude = @'
$rows = New-Object System.Collections.ArrayList
function Add-Row($Check, $Status, $Detail) { [void]$rows.Add([pscustomobject]@{ Check = $Check; Status = $Status; Detail = $Detail }) }
function Test-Path { param([Parameter(Position = 0)][string]$Path) return $true }
function Start-Sleep { param([int]$Seconds) }
function Stop-Process { param([int]$Id, [switch]$Force, $ErrorAction) }
function Start-Process {
    param([string]$FilePath, [switch]$PassThru, [string]$RedirectStandardOutput, [string]$RedirectStandardError)
    Set-Content -Path $RedirectStandardOutput -Value $fakeLog
    $global:fakeSeenConfigDir = $env:TASKSMACK_CONFIG_DIR
    return [pscustomobject]@{ Handle = 1; HasExited = $fakeExited; ExitCode = 1; Id = 42 }
}
'@
        $block = [scriptblock]::Create($prelude + "`n" + $section + "`n" + 'return $rows')
        # %APPDATA% points into the scratch folder, so the update check's config.toml never reaches the runner's own.
        $saved = @{ Config = $env:TASKSMACK_CONFIG_DIR; Level = $env:TASKSMACK_LOG_LEVEL; AppData = $env:APPDATA }
        $env:APPDATA = Join-Path $outDir 'AppData'
        $env:TASKSMACK_CONFIG_DIR = 'left over from the caller'
        $global:fakeSeenConfigDir = $null
        try {
            return & {
                param($outDir, $folder, $runApp, $updateCheck, $fakeLog, $fakeExited, $block)
                . $block
            } $outDir 'C:\Program Files\TaskSmack' '1' $UpdateCheckFlag $LogLines $Exited $block
        }
        finally {
            $script:lastAppData = $env:APPDATA
            $script:lastConfig = if (Test-Path (Join-Path $env:APPDATA 'TaskSmack\config.toml')) { Get-Content -Raw (Join-Path $env:APPDATA 'TaskSmack\config.toml') } else { $null }
            $env:TASKSMACK_CONFIG_DIR = $saved.Config; $env:TASKSMACK_LOG_LEVEL = $saved.Level; $env:APPDATA = $saved.AppData
        }
    }
    finally { Remove-Item -LiteralPath $outDir -Recurse -Force -ErrorAction SilentlyContinue }
}
$started = @('[2026-12-08 10:00:00.000] [TaskSmack] [info]   Renderer: Microsoft Basic Render Driver', '[2026-12-08 10:00:01.000] [TaskSmack] [info] Entering main loop')
$glFailure = @('[2026-12-08 10:00:00.000] [TaskSmack] [critical] Failed to create OpenGL context: no driver')
$rows = @(Invoke-RunSection -LogLines $started -Exited $false)
Assert-True ($global:fakeSeenConfigDir -like '*config') "the plain run gets its own config folder: '$global:fakeSeenConfigDir'"
Assert-True ($null -eq $script:lastConfig) 'the plain run writes no config.toml into %APPDATA%'
Assert-True ($rows.Count -eq 1 -and $rows[0].Status -eq 'PASS' -and $rows[0].Detail -match 'main loop') "a started TaskSmack passes: $($rows | Out-String)"
$rows = @(Invoke-RunSection -LogLines $glFailure -Exited $false)
Assert-True ($rows[0].Status -eq 'FAIL' -and $rows[0].Detail -match 'Failed to create OpenGL context') "alive on an OpenGL error dialog fails with the log line: $($rows | Out-String)"
$rows = @(Invoke-RunSection -LogLines $glFailure -Exited $true)
Assert-True ($rows[0].Status -eq 'FAIL' -and $rows[0].Detail -match 'exited') "an exit at startup fails: $($rows | Out-String)"
$rows = @(Invoke-RunSection -LogLines ($started + '[2026-12-08 10:00:05.000] [TaskSmack] [info] Update check: TaskSmack 0.11.1 is available (https://github.com/mgradwohl/tasksmack/releases/tag/v0.11.1)') -Exited $false -UpdateCheckFlag '1')
Assert-True ($rows.Count -eq 2 -and $rows[1].Check -eq 'Update check' -and $rows[1].Status -eq 'PASS') "an update found passes: $($rows | Out-String)"
# TASKSMACK_CONFIG_DIR is a test hook that turns the HTTPS client off: the update check's run must not have it.
Assert-True ($null -eq $global:fakeSeenConfigDir) "the update check runs without TASKSMACK_CONFIG_DIR: '$global:fakeSeenConfigDir'"
Assert-True ($script:lastConfig -match 'check_daily = true') "the update check seeds %APPDATA%\TaskSmack\config.toml: '$script:lastConfig'"
$rows = @(Invoke-RunSection -LogLines ($started + '[2026-12-08 10:00:05.000] [TaskSmack] [debug] Update check failed: timed out') -Exited $false -UpdateCheckFlag '1')
Assert-True ($rows[1].Status -eq 'FAIL' -and $rows[1].Detail -match 'timed out') "a failed update check fails: $($rows | Out-String)"
$rows = @(Invoke-RunSection -LogLines $started -Exited $false -UpdateCheckFlag '1')
Assert-True ($rows[1].Status -eq 'FAIL' -and $rows[1].Detail -match 'no update check result') "no update check result fails: $($rows | Out-String)"

# Argument checks, run as a real process: each is refused before anything is touched.
function Invoke-Check {
    param([string[]]$Arguments)
    $output = & pwsh -NoProfile -File $script @Arguments 2>&1 | Out-String
    return [pscustomobject]@{ ExitCode = $LASTEXITCODE; Output = $output }
}
$fixtures = Join-Path ([System.IO.Path]::GetTempPath()) "tasksmack-sandbox-test-$PID"
New-Item -ItemType Directory -Force $fixtures | Out-Null
try {
    $installer = Join-Path $fixtures 'TaskSmack-0.11.0-win64.exe'
    Set-Content -LiteralPath $installer -Value 'not an installer'
    $oddName = Join-Path $fixtures 'setup.exe'
    Set-Content -LiteralPath $oddName -Value 'x'
    foreach ($case in @(
            @{ Args = @(); Expect = 'Give -Version' }
            @{ Args = @('-Version', '0.11.0', '-Installer', $installer); Expect = 'not both' }
            @{ Args = @('-Version', 'v0.11.0'); Expect = 'X\.Y\.Z' }
            @{ Args = @('-Installer', $installer, '-WinGet'); Expect = '-WinGet needs -Version' }
            @{ Args = @('-Version', '0.11.0', '-WinGet', '-UpdateCheck'); Expect = 'vGPU' }
            @{ Args = @('-Installer', (Join-Path $fixtures 'missing.exe')); Expect = 'does not exist' }
            @{ Args = @('-Installer', $oddName); Expect = 'TaskSmack-X\.Y\.Z-win64\.exe' }
            @{ Args = @('-Installer', $installer, '-WorkDir', 'C:\a&b'); Expect = 'WorkDir' }
        )) {
        $result = Invoke-Check $case.Args
        Assert-True ($result.ExitCode -ne 0) "sandbox-install-check.ps1 $($case.Args -join ' ') should fail"
        Assert-True ($result.Output -match $case.Expect) "sandbox-install-check.ps1 $($case.Args -join ' '): expected /$($case.Expect)/ in: $($result.Output)"
    }

    # -WriteOnly with a local installer writes the folder and starts nothing.
    $work = Join-Path $fixtures 'work'
    $result = Invoke-Check @('-Installer', $installer, '-WorkDir', $work, '-WriteOnly')
    Assert-True ($result.ExitCode -eq 0) "-WriteOnly failed: $($result.Output)"
    foreach ($name in 'TaskSmack-0.11.0-win64.exe', 'sandbox-install-check-inside.ps1', 'check.wsb') {
        Assert-True (Test-Path -LiteralPath (Join-Path $work $name)) "-WriteOnly did not write $name"
    }
    $written = Get-Content -LiteralPath (Join-Path $work 'sandbox-install-check-inside.ps1') -Raw
    Assert-True ($written.Contains("installerName = 'TaskSmack-0.11.0-win64.exe'") -and $written.Contains("expectedVersion = '0.11.0'")) 'the written script names the installer and version'
    Assert-True (([xml](Get-Content -LiteralPath (Join-Path $work 'check.wsb') -Raw)).Configuration.MappedFolders.MappedFolder.HostFolder -eq (Resolve-Path $work).Path) 'the written .wsb maps the work folder'
    Assert-True (-not (Test-Path -LiteralPath (Join-Path $work 'DONE'))) '-WriteOnly must not produce a result'
}
finally {
    Remove-Item -LiteralPath $fixtures -Recurse -Force -ErrorAction SilentlyContinue
}

# The WinGet branch runs inside the script's top level, which can't be mocked, so check its source (#5236): the date
# lookup and the manifest build are each followed by an exit-code check that throws, and a re-run clears this
# version's old manifest folder first.
$source = Get-Content -LiteralPath $script -Raw
Assert-True ($source -match 'gh release view[^\n]*\n\s*if \(\$LASTEXITCODE -ne 0[^\n]*throw') 'gh release view is followed by an exit-code check that throws'
Assert-True ($source -match 'winget-manifest\.ps1\x27\)[^\n]*\n\s*if \(\$LASTEXITCODE -ne 0[^\n]*throw') 'winget-manifest.ps1 is followed by an exit-code check that throws'
Assert-True ($source -match 'Remove-Item -LiteralPath \$oldManifests') 'a re-run clears the version''s old manifest folder'

Write-Host 'sandbox-install-check tests passed'
