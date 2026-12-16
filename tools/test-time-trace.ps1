# Tests for tools/time-trace.ps1 (#4907): the argument checks and their exit codes, which JSON files count as
# traces, and the merged file and its summary, on fixture trace files in a throwaway copy of the repo layout
# (the script finds build\<preset> next to its own tools\ directory). Nothing is built, and -NoOpen keeps the
# merged file from being opened. Registered in CTest on Windows with PowerShell 7; can also run directly
# with pwsh -File.
#Requires -Version 7
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

function Assert-True {
    param([bool]$Condition, [string]$Message)
    if (-not $Condition) { throw $Message }
}

$hostPwsh = (Get-Process -Id $PID).Path
$root = Join-Path ([System.IO.Path]::GetTempPath()) "tasksmack-test-time-trace-$PID"
New-Item -ItemType Directory -Force -Path (Join-Path $root 'tools') | Out-Null
$script = Join-Path $root 'tools\time-trace.ps1'

# Runs the script copy; stdout and stderr apart, the exit code last.
function Invoke-TimeTrace {
    param([string[]]$Arguments)
    $errFile = Join-Path $root 'stderr.txt'
    $out = & $hostPwsh -NoProfile -File $script @Arguments 2>$errFile | Out-String
    $code = $LASTEXITCODE
    return [pscustomobject]@{ ExitCode = $code; Out = $out; Err = (Get-Content -LiteralPath $errFile -Raw -ErrorAction SilentlyContinue) }
}

function Write-Fixture {
    param([string]$Path, [string]$Text)
    New-Item -ItemType Directory -Force -Path (Split-Path -Parent $Path) | Out-Null
    [System.IO.File]::WriteAllText($Path, $Text, [System.Text.UTF8Encoding]::new($false))
}

try {
    Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'time-trace.ps1') -Destination $script

    # --- help and usage errors ------------------------------------------------------------------------
    foreach ($flag in @('-h', '--help', '-Help')) {
        $r = Invoke-TimeTrace @($flag)
        Assert-True ($r.ExitCode -eq 0) "$flag must exit 0, exited $($r.ExitCode): $($r.Err)"
        Assert-True ($r.Out -like '*Usage: time-trace.ps1*') "$flag must print the usage: $($r.Out)"
    }
    $r = Invoke-TimeTrace @('--bogus')
    Assert-True ($r.ExitCode -eq 1) "An unknown option must exit 1, exited $($r.ExitCode)"
    Assert-True ($r.Err -like '*Unknown option: --bogus*') "An unknown option is named on stderr: $($r.Err)"
    Assert-True ($r.Out -like '*Usage:*') "An unknown option prints the usage: $($r.Out)"
    $r = Invoke-TimeTrace @('one', 'two')
    Assert-True ($r.ExitCode -eq 1) "A second preset must exit 1, exited $($r.ExitCode)"
    Assert-True ($r.Err -like '*more than one preset given: one, two*') "Both presets are named: $($r.Err)"

    # --- a missing build directory and an empty one -----------------------------------------------------
    $r = Invoke-TimeTrace @('-NoOpen')
    Assert-True ($r.ExitCode -eq 1) "No build directory must exit 1, exited $($r.ExitCode)"
    Assert-True ($r.Err -like '*Build directory not found*') "The missing directory is named: $($r.Err)"
    Assert-True ($r.Err -like '*cmake --preset win-debug -DTASKSMACK_ENABLE_TIME_TRACE=ON*') "The default preset is win-debug and the fix is named: $($r.Err)"
    $r = Invoke-TimeTrace @('nosuch')
    Assert-True ($r.Err -like '*cmake --preset nosuch -DTASKSMACK_ENABLE_TIME_TRACE=ON*') "A named preset is the one reported: $($r.Err)"

    $build = Join-Path $root 'build\win-debug'
    New-Item -ItemType Directory -Force -Path $build | Out-Null
    $r = Invoke-TimeTrace @('-NoOpen')
    Assert-True ($r.ExitCode -eq 1) "No trace files must exit 1, exited $($r.ExitCode)"
    Assert-True ($r.Err -like '*No -ftime-trace JSON files found*') "No traces is reported: $($r.Err)"

    # --- which files are traces -------------------------------------------------------------------------
    $traceA = '{"traceEvents":[{"name":"a1","ph":"X","ts":1,"dur":2},{"name":"a2","ph":"X","ts":3,"dur":4}],"beginningOfTime":1}'
    $traceB = '[{"name":"b1","ph":"X","ts":5,"dur":6}]'
    Write-Fixture (Join-Path $build 'CMakeFiles\App.dir\src\B.cpp.json') $traceB
    Write-Fixture (Join-Path $build 'CMakeFiles\App.dir\src\A.cpp.json') $traceA
    Write-Fixture (Join-Path $build 'CMakeFiles\App.dir\src\C.cc.json') '{"traceEvents":[{"name":"c1"}]}'
    # Not traces: CMake's own JSON beside them, and a trace-named file outside CMakeFiles.
    Write-Fixture (Join-Path $build 'CMakeFiles\App.dir\CXXDependInfo.json') '{"traceEvents":[{"name":"not-a-trace"}]}'
    Write-Fixture (Join-Path $build 'elsewhere\D.cpp.json') '{"traceEvents":[{"name":"not-a-trace"}]}'
    # A file that isn't JSON is skipped with a warning, and still counted among the files.
    Write-Fixture (Join-Path $build 'CMakeFiles\App.dir\src\Z.cpp.json') 'this is not json'

    $r = Invoke-TimeTrace @('-List')
    Assert-True ($r.ExitCode -eq 0) "-List must exit 0, exited $($r.ExitCode): $($r.Err)"
    Assert-True ($r.Out -like '*Found 4 trace file(s) in*') "-List counts the four traces: $($r.Out)"
    $listed = @($r.Out -split '\r?\n' | Where-Object { $_ -like '  CMakeFiles/*' })
    Assert-True (($listed -join '|') -eq '  CMakeFiles/App.dir/src/A.cpp.json|  CMakeFiles/App.dir/src/B.cpp.json|  CMakeFiles/App.dir/src/C.cc.json|  CMakeFiles/App.dir/src/Z.cpp.json') "-List names the traces, sorted, with forward slashes: $($listed -join '|')"
    Assert-True ($r.Out -notlike '*CXXDependInfo*' -and $r.Out -notlike '*elsewhere*') "CMake's JSON and files outside CMakeFiles are no traces: $($r.Out)"
    Assert-True (-not (Test-Path -LiteralPath (Join-Path $build 'time-trace-merged.json'))) '-List writes nothing'
    $r = Invoke-TimeTrace @('win-debug', '--list')
    Assert-True ($r.ExitCode -eq 0 -and $r.Out -like '*Found 4 trace file(s)*') 'The preset may come before --list'

    # --- the merge ----------------------------------------------------------------------------------------
    $r = Invoke-TimeTrace @('-NoOpen')
    Assert-True ($r.ExitCode -eq 0) "The merge must exit 0, exited $($r.ExitCode): $($r.Err)"
    Assert-True ($r.Out -like '*Merged 4 events from 4 files.*') "The summary counts events, and every file found: $($r.Out)"
    Assert-True ($r.Err -like '*Warning: skipping*Z.cpp.json*') "The bad file is named as skipped: $($r.Err)"
    Assert-True ($r.Out -like '*chrome://tracing*' -and $r.Out -like '*ui.perfetto.dev*') "The viewing hint is printed: $($r.Out)"
    $mergedPath = Join-Path $build 'time-trace-merged.json'
    Assert-True (Test-Path -LiteralPath $mergedPath) 'The merged file is written'
    $bytes = [System.IO.File]::ReadAllBytes($mergedPath)
    Assert-True (-not ($bytes.Length -ge 3 -and $bytes[0] -eq 0xEF -and $bytes[1] -eq 0xBB)) 'The merged file has no BOM'
    $merged = [System.Text.Encoding]::UTF8.GetString($bytes) | ConvertFrom-Json
    Assert-True ($merged.displayTimeUnit -eq 'ms') 'displayTimeUnit is ms'
    $names = @($merged.traceEvents | ForEach-Object { $_.name })
    Assert-True (($names -join ',') -eq 'a1,a2,b1,c1') "Events are merged in file order: $($names -join ',')"

    # Running it again doesn't pick its own output up as a trace (it isn't under CMakeFiles).
    $r = Invoke-TimeTrace @('-NoOpen')
    Assert-True ($r.Out -like '*Merged 4 events from 4 files.*') "A second run merges the same files: $($r.Out)"

    Write-Host 'time-trace tests passed'
}
finally {
    Remove-Item -LiteralPath $root -Recurse -Force -ErrorAction SilentlyContinue
}
