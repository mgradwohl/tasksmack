# Tests for tools/ui-compare.ps1 (#4907), the cases of tests/tools/test_ui_compare_sh.py that apply plus the run
# itself: argument checks and their exit codes (#4213), dependency seeding (#4214), and a whole run with a stub
# cmake and ctest (the script's TASKSMACK_UI_COMPARE_CMAKE and _CTEST seams) in a throwaway git repository: the
# worktree and output layout, the report call (tools/ui-compare-report.py, unchanged), what each failure exits
# with, and that only the worktrees the run made are removed. Nothing is built and no window opens: the real
# scenario suite needs the desktop. Registered in CTest on Windows with PowerShell 7; can also run directly
# with pwsh -File. TASKSMACK_TEST_PYTHON names the Python for the report (CMake passes it), else `python`.
#Requires -Version 7
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

function Assert-True {
    param([bool]$Condition, [string]$Message)
    if (-not $Condition) { throw $Message }
}

$hostPwsh = (Get-Process -Id $PID).Path
$python = $env:TASKSMACK_TEST_PYTHON
if (-not $python) {
    $found = Get-Command python -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($found) { $python = $found.Source }
}
$git = (Get-Command git -CommandType Application | Select-Object -First 1).Source

$root = Join-Path ([System.IO.Path]::GetTempPath()) "tasksmack-test-ui-compare-$PID"
$repo = Join-Path $root 'repo'
$stubs = Join-Path $root 'stubs'
$callLog = Join-Path $root 'calls.log'
$script:RepoScript = Join-Path $repo 'tools\ui-compare.ps1'

function Invoke-Git {
    param([string]$Directory, [string[]]$Arguments)
    $out = & $git -C $Directory -c user.name=t -c user.email=t@example.invalid -c commit.gpgsign=false @Arguments 2>&1 | Out-String
    if ($LASTEXITCODE -ne 0) { throw "git $($Arguments -join ' ') failed: $out" }
    return $out.Trim()
}

function Write-TextFile {
    param([string]$Path, [string]$Text)
    New-Item -ItemType Directory -Force -Path (Split-Path -Parent $Path) | Out-Null
    [System.IO.File]::WriteAllText($Path, $Text, [System.Text.UTF8Encoding]::new($false))
}

# Runs the script copy in the throwaway repository; stdout and stderr apart.
function Invoke-UiCompare {
    param([string[]]$Arguments, [hashtable]$Environment = @{}, [string]$Directory = $root)
    $errFile = Join-Path $root 'stderr.txt'
    $saved = @{}
    foreach ($name in $Environment.Keys) {
        $saved[$name] = [Environment]::GetEnvironmentVariable($name)
        [Environment]::SetEnvironmentVariable($name, $Environment[$name])
    }
    Push-Location -LiteralPath $Directory
    try {
        $out = & $hostPwsh -NoProfile -File $script:RepoScript @Arguments 2>$errFile | Out-String
        $code = $LASTEXITCODE
    }
    finally {
        Pop-Location
        foreach ($name in $saved.Keys) { [Environment]::SetEnvironmentVariable($name, $saved[$name]) }
    }
    return [pscustomobject]@{ ExitCode = $code; Out = $out; Err = (Get-Content -LiteralPath $errFile -Raw -ErrorAction SilentlyContinue) }
}

function Get-WorktreePath {
    return , @((Invoke-Git $repo @('worktree', 'list', '--porcelain')) -split '\r?\n' | Where-Object { $_ -like 'worktree *' })
}

try {
    New-Item -ItemType Directory -Force -Path $stubs | Out-Null

    # --- the throwaway repository: the script, its report, a scenario suite and the dependency pins -------
    New-Item -ItemType Directory -Force -Path (Join-Path $repo 'tools') | Out-Null
    Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'ui-compare.ps1') -Destination (Join-Path $repo 'tools')
    Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'ui-compare-report.py') -Destination (Join-Path $repo 'tools')
    Write-TextFile (Join-Path $repo 'tests\App\test_UiScenariosOnDisplay.cpp') "// the scenario suite`n"
    Write-TextFile (Join-Path $repo 'cmake\patches\imgui.patch') "patch`n"

    # The seed: an imgui checkout, whose head is what ref "one" pins; ref "two" pins a bump.
    $seedDir = Join-Path $root 'seed'
    $seeded = Join-Path $seedDir 'imgui-src'
    New-Item -ItemType Directory -Force -Path $seeded | Out-Null
    Invoke-Git $seeded @('init', '-q') | Out-Null
    Write-TextFile (Join-Path $seeded 'imgui.h') "// x`n"
    Invoke-Git $seeded @('add', '.') | Out-Null
    Invoke-Git $seeded @('commit', '-q', '-m', 'seed') | Out-Null
    $seedHead = Invoke-Git $seeded @('rev-parse', 'HEAD')

    function Write-Pins([string]$Sha) {
        Write-TextFile (Join-Path $repo 'cmake\Dependencies.cmake') @"
FetchContent_Declare(
    ImGui
    # the version comment the bump updates
    GIT_REPOSITORY https://example.invalid/imgui.git
    GIT_TAG $Sha # v1.0
)
"@
    }
    Invoke-Git $repo @('init', '-q', '-b', 'main') | Out-Null
    Write-Pins $seedHead
    Invoke-Git $repo @('add', '.') | Out-Null
    Invoke-Git $repo @('commit', '-q', '-m', 'one') | Out-Null
    Invoke-Git $repo @('tag', 'one') | Out-Null
    Write-Pins ('f' * 40)
    Invoke-Git $repo @('commit', '-qam', 'two') | Out-Null
    Invoke-Git $repo @('tag', 'two') | Out-Null
    Write-TextFile (Join-Path $repo 'cmake\patches\imgui.patch') "another patch`n"
    Invoke-Git $repo @('commit', '-qam', 'three') | Out-Null
    Invoke-Git $repo @('tag', 'three') | Out-Null
    Invoke-Git $repo @('rm', '-q', 'tests/App/test_UiScenariosOnDisplay.cpp') | Out-Null
    Invoke-Git $repo @('commit', '-qm', 'no suite') | Out-Null
    Invoke-Git $repo @('tag', 'nosuite') | Out-Null
    Invoke-Git $repo @('checkout', '-q', 'one') | Out-Null
    $script:RepoScript = Join-Path $repo 'tools\ui-compare.ps1'

    # --- the stubs -----------------------------------------------------------------------------------------
    # cmake: logs its arguments and the side's directory name; FAKE_FAIL=<configure|build>:<a|b> fails that step.
    Write-TextFile (Join-Path $stubs 'fake-cmake.ps1') @'
$side = Split-Path -Leaf (Get-Location)
$stage = if ($args -contains '--build') { 'build' } else { 'configure' }
Add-Content -LiteralPath $env:FAKE_CALL_LOG -Value "cmake <$side> $($args -join ' ')"
if ($env:FAKE_FAIL -eq "${stage}:$side") { Write-Output "$stage failed"; exit 3 }
Write-Output "cmake $stage ok"
exit 0
'@
    # ctest: records the capture directory, and writes the frames the real suite would: a's two steps equal b's
    # first and differ in b's second. FAKE_NO_FRAMES=1 writes none; FAKE_CTEST_FAIL=1 exits 1 after the frames.
    $same = 'iVBORw0KGgoAAAANSUhEUgAAAAIAAAABCAYAAAD0In+KAAAADklEQVR4nGM4wcX1H4QBEBcDt9mFvUwAAAAASUVORK5CYII='
    $diff = 'iVBORw0KGgoAAAANSUhEUgAAAAIAAAABCAYAAAD0In+KAAAAEUlEQVR4nGM4wcX1n+sE138AD1kDtwh5E2EAAAAASUVORK5CYII='
    Write-TextFile (Join-Path $stubs 'fake-ctest.ps1') @"
`$side = Split-Path -Leaf (Get-Location)
Add-Content -LiteralPath `$env:FAKE_CALL_LOG -Value "ctest <`$side> `$(`$args -join ' ') -> `$env:TASKSMACK_UI_CAPTURE_DIR"
Write-Output '1: [info] scenarios start'
Write-Output '1: [warning] a stale texture was reused'
if (`$env:FAKE_NO_FRAMES -ne '1') {
    [System.IO.File]::WriteAllBytes((Join-Path `$env:TASKSMACK_UI_CAPTURE_DIR '01-start.png'), [Convert]::FromBase64String('$same'))
    `$second = if (`$side -eq 'b') { '$diff' } else { '$same' }
    [System.IO.File]::WriteAllBytes((Join-Path `$env:TASKSMACK_UI_CAPTURE_DIR '02-next.png'), [Convert]::FromBase64String(`$second))
}
if (`$env:FAKE_CTEST_FAIL -eq '1') { exit 1 }
exit 0
"@
    $seams = @{
        TASKSMACK_UI_COMPARE_CMAKE  = (Join-Path $stubs 'fake-cmake.ps1')
        TASKSMACK_UI_COMPARE_CTEST  = (Join-Path $stubs 'fake-ctest.ps1')
        TASKSMACK_UI_COMPARE_PYTHON = $python
        FAKE_CALL_LOG               = $callLog
        FAKE_FAIL                   = ''
        FAKE_NO_FRAMES              = ''
        FAKE_CTEST_FAIL             = ''
    }

    function Merge-Seam([hashtable]$Overrides) {
        $merged = $seams.Clone()
        foreach ($key in $Overrides.Keys) { $merged[$key] = $Overrides[$key] }
        return $merged
    }

    # --- argument checks (#4213) -------------------------------------------------------------------------
    foreach ($flag in @('-h', '--help', '-Help')) {
        $r = Invoke-UiCompare @($flag)
        Assert-True ($r.ExitCode -eq 0) "$flag must exit 0, exited $($r.ExitCode): $($r.Err)"
        Assert-True ($r.Out -like '*Usage: ui-compare.ps1*') "$flag must print the usage: $($r.Out)"
    }
    foreach ($option in @('-Out', '-Seed', '-Work', '-Jobs', '--out', '--seed', '--work')) {
        $r = Invoke-UiCompare @($option)
        Assert-True ($r.ExitCode -eq 2) "$option without its value must exit 2, exited $($r.ExitCode): $($r.Err)"
        Assert-True ($r.Err -like "*$option requires a value*") "$option names itself: $($r.Err)"
        Assert-True ($r.Err -like '*Usage:*') "$option prints the usage on stderr: $($r.Err)"
    }
    $r = Invoke-UiCompare @('-Out', '')
    Assert-True ($r.ExitCode -eq 2 -and $r.Err -like '*requires a value*') "An empty value is no value: $($r.ExitCode) $($r.Err)"
    $r = Invoke-UiCompare @('-Jobs', 'many', 'one', 'two')
    Assert-True ($r.ExitCode -eq 2 -and $r.Err -like '*needs a positive number*') "A bad -Jobs exits 2: $($r.ExitCode) $($r.Err)"
    $r = Invoke-UiCompare @('--bogus', 'one', 'two')
    Assert-True ($r.ExitCode -eq 2 -and $r.Err -like '*Unknown option: --bogus*') "An unknown option exits 2: $($r.ExitCode) $($r.Err)"
    foreach ($refs in @(@(), @('one'), @('one', 'two', 'three'))) {
        $r = Invoke-UiCompare $refs
        Assert-True ($r.ExitCode -eq 2) "$($refs.Count) refs must exit 2, exited $($r.ExitCode)"
        Assert-True ($r.Err -like '*Usage:*<ref-a> <ref-b>*') "$($refs.Count) refs print the usage: $($r.Err)"
    }

    # --- the functions, sourced (tests/tools/test_ui_compare_sh.py's cases) -------------------------------
    $saved = $env:FETCHCONTENT_BASE_DIR
    try {
        $env:FETCHCONTENT_BASE_DIR = (Join-Path $root 'elsewhere\cache')
        $probe = & $hostPwsh -NoProfile -Command ". '$($script:RepoScript)'; `$script:Seed" | Out-String
        Assert-True ($probe.Trim() -eq (Join-Path $root 'elsewhere\cache')) "The default seed follows FETCHCONTENT_BASE_DIR (#4214): $probe"
        Remove-Item Env:\FETCHCONTENT_BASE_DIR
        $probe = & $hostPwsh -NoProfile -Command ". '$($script:RepoScript)'; `$script:Seed" | Out-String
        Assert-True ($probe.Trim() -eq (Join-Path $repo '.cache\fetchcontent')) "Else it is .cache\fetchcontent of this checkout: $probe"
    }
    finally {
        if ($null -ne $saved) { $env:FETCHCONTENT_BASE_DIR = $saved } else { Remove-Item Env:\FETCHCONTENT_BASE_DIR -ErrorAction SilentlyContinue }
    }

    . $script:RepoScript
    $script:Seed = $seedDir
    $pins = @(Get-DeclaredPin -Tree $repo)
    Assert-True ($pins.Count -eq 1 -and $pins[0].Name -eq 'imgui') "declared_pins reads each dependency's tag: $($pins | Out-String)"
    Assert-True ($pins[0].Sha -eq $seedHead) "The tag is read, not the comment after it: $($pins[0].Sha)"

    $treeOne = Join-Path $root 'tree-one'
    Invoke-Git $repo @('worktree', 'add', '--detach', $treeOne, 'one') | Out-Null
    $stderrBefore = Join-Path $root 'seed-stderr.txt'
    $args1 = @(Get-SeedArgument -Tree $treeOne 2>$stderrBefore)
    Assert-True (($args1 -join '|') -eq "-DFETCHCONTENT_SOURCE_DIR_IMGUI=$($seeded.Replace('\', '/'))") "A dependency is seeded at the seed's own commit: $($args1 -join '|')"
    $treeTwo = Join-Path $root 'tree-two'
    Invoke-Git $repo @('worktree', 'add', '--detach', $treeTwo, 'two') | Out-Null
    $bumpedErr = & $hostPwsh -NoProfile -Command ". '$($script:RepoScript)'; `$script:Seed = '$seedDir'; Get-SeedArgument -Tree '$treeTwo'" 2>&1 | Out-String
    Assert-True ($bumpedErr -notlike '*-DFETCHCONTENT_SOURCE_DIR*') "The bumped dependency is downloaded, not seeded: $bumpedErr"
    Assert-True ($bumpedErr -like "*imgui: ffffffffffff isn't the seed's checkout*") "The bumped dependency is named: $bumpedErr"
    Assert-True (Test-PatchesMatch -Tree $treeOne) 'The same patches match'
    Assert-True (Test-PatchesMatch -Tree $treeTwo) 'Ref two has the same patches'
    $treeThree = Join-Path $root 'tree-three'
    Invoke-Git $repo @('worktree', 'add', '--detach', $treeThree, 'three') | Out-Null
    Assert-True (-not (Test-PatchesMatch -Tree $treeThree)) 'A changed patch (#4214): the ref is not seeded'
    foreach ($tree in @($treeOne, $treeTwo, $treeThree)) { Invoke-Git $repo @('worktree', 'remove', '--force', $tree) | Out-Null }

    if (-not $python) {
        Write-Host 'No Python found: skipping the runs that call tools/ui-compare-report.py'
        Write-Host 'ui-compare tests passed'
        return
    }
    $baseWorktrees = (Get-WorktreePath).Count

    # --- a whole run with stubbed build and run -----------------------------------------------------------
    $work = Join-Path $root 'work'
    New-Item -ItemType Directory -Force -Path $work | Out-Null
    Write-TextFile (Join-Path $work 'keep-me.txt') 'not the run''s'
    $out = Join-Path $root 'report'
    Remove-Item -LiteralPath $callLog -ErrorAction SilentlyContinue
    $r = Invoke-UiCompare @('-Out', $out, '-Work', $work, '-Jobs', '2', '-Seed', $seedDir, 'one', 'three') $seams
    Assert-True ($r.ExitCode -eq 0) "A run must exit 0, exited $($r.ExitCode): $($r.Err)`n$($r.Out)"
    Assert-True ($r.Err -like "*three's cmake/patches differ*") "Ref three's other patches stop seeding: $($r.Err)"
    foreach ($path in @('a\01-start.png', 'a\02-next.png', 'b\01-start.png', 'b\02-next.png', 'a\run.log', 'b\run.log',
            'diff\01-start.png', 'diff\02-next.png', 'index.html', 'a-configure.log', 'a-build.log', 'b-configure.log', 'b-build.log')) {
        Assert-True (Test-Path -LiteralPath (Join-Path $out $path)) "The report directory holds $path"
    }
    Assert-True ((Get-Content -LiteralPath (Join-Path $out 'a-configure.log') -Raw) -like '*cmake configure ok*') 'The configure output goes to the log'
    $index = Get-Content -LiteralPath (Join-Path $out 'index.html') -Raw
    Assert-True ($index -like '*UI compare: one vs three*') 'The report names both refs'
    Assert-True ($index -like '*0.00% changed*' -and $index -like '*50.00% changed*') "The report has each step's changed share: $index"
    Assert-True ($index -like '*a stale texture was reused*') 'The report lists the run''s warnings'
    Assert-True ($r.Out -like '*== a: one*' -and $r.Out -like '*== b: three*' -and $r.Out -like '*2 frames*') "Progress and frame counts are printed: $($r.Out)"
    Assert-True ($r.Out -like '*ui-compare-report: 2 steps*') "The report script's summary is passed on: $($r.Out)"
    $calls = @(Get-Content -LiteralPath $callLog)
    Assert-True ($calls.Count -eq 6) "Three calls a side (configure, build, ctest): $($calls -join "`n")"
    Assert-True ($calls[0] -like 'cmake <a> --preset win-debug *-DTASKSMACK_FETCHCONTENT_CACHE_DIR=*/a/.cache/fetchcontent') "Configure uses the win-debug preset and the worktree's own cache: $($calls[0])"
    Assert-True ($calls[3] -like 'cmake <b> --preset win-debug *' -and $calls[3] -notlike '*FETCHCONTENT_SOURCE_DIR*') "A ref with other patches seeds nothing: $($calls[3])"
    Assert-True ($calls[1] -eq 'cmake <a> --build --preset win-debug -j 2 --target TaskSmackAppTests') "The build: $($calls[1])"
    Assert-True ($calls[2] -like "ctest <a> --preset win-debug -R ^UiScenarioTest`$ -V -> $out\a") "The suite runs in capture mode into the report's a: $($calls[2])"
    Assert-True ($calls[5] -like "ctest <b> * -> $out\b") "...and b: $($calls[5])"
    Assert-True ((Get-WorktreePath).Count -eq $baseWorktrees) "The run's worktrees are removed: $(Get-WorktreePath)"
    Assert-True (-not (Test-Path -LiteralPath (Join-Path $work 'a')) -and -not (Test-Path -LiteralPath (Join-Path $work 'b'))) 'The scratch directories are gone'
    Assert-True (Test-Path -LiteralPath (Join-Path $work 'keep-me.txt')) 'Only the run''s own scratch is removed, not what else is in -Work'

    # --- seeding in a real run: ref one pins what the seed has out -----------------------------------------
    Remove-Item -LiteralPath $callLog -ErrorAction SilentlyContinue
    $out2 = Join-Path $root 'report2'
    $r = Invoke-UiCompare @('-Out', $out2, '-Seed', $seedDir, 'one', 'two') $seams
    Assert-True ($r.ExitCode -eq 0) "The second run exits 0: $($r.Err)"
    $calls = @(Get-Content -LiteralPath $callLog)
    Assert-True ($calls[0] -like "*-DFETCHCONTENT_SOURCE_DIR_IMGUI=$($seeded.Replace('\', '/')) *") "Ref one is seeded with the seed's imgui: $($calls[0])"
    Assert-True ($calls[3] -notlike '*FETCHCONTENT_SOURCE_DIR*') "Ref two, which bumps imgui, downloads it: $($calls[3])"
    Assert-True ($r.Err -like "*imgui: ffffffffffff isn't the seed's checkout*") "The bump is named: $($r.Err)"
    # This run's own scratch directory, read from the cache argument it passed (other tsuc-* folders in the temp
    # folder belong to other runs, or to a -Keep run, and aren't this test's business).
    $scratch = [regex]::Match($calls[0], '(tsuc-[0-9a-f]{8})').Groups[1].Value
    Assert-True ([bool]$scratch) "The run's scratch directory is named in its cmake call: $($calls[0])"
    $defaultWork = Join-Path ([System.IO.Path]::GetTempPath()) $scratch
    Assert-True (-not (Test-Path -LiteralPath $defaultWork)) "The default scratch directory is removed: $defaultWork"
    Assert-True ((Get-WorktreePath).Count -eq $baseWorktrees) 'No worktree is left'
    Assert-True ($out2 -and (Test-Path -LiteralPath (Join-Path $out2 'index.html'))) 'The default-work run wrote its report'

    # --- a relative -Seed is made absolute: CMake reads it inside the scratch worktree, not here -------------
    Remove-Item -LiteralPath $callLog -ErrorAction SilentlyContinue
    $out3 = Join-Path $root 'report3'
    $r = Invoke-UiCompare @('-Out', $out3, '-Seed', (Split-Path -Leaf $seedDir), 'one', 'two') $seams (Split-Path -Parent $seedDir)
    Assert-True ($r.ExitCode -eq 0) "The relative-seed run exits 0: $($r.Err)"
    $calls = @(Get-Content -LiteralPath $callLog)
    Assert-True ($calls[0] -like "*-DFETCHCONTENT_SOURCE_DIR_IMGUI=$($seeded.Replace('\', '/')) *") "A relative -Seed reaches CMake as the absolute path: $($calls[0])"

    # --- the default report directory: ui-compare-<a>-vs-<b> in the current directory ----------------------
    $cwd = Join-Path $root 'cwd'
    New-Item -ItemType Directory -Force -Path $cwd | Out-Null
    $r = Invoke-UiCompare @('-Seed', $seedDir, 'origin/main', 'feature/x y') $seams $cwd
    # The refs don't exist in the throwaway repository, so the run fails at its first checkout: the directory
    # and the way it names the refs are what is checked.
    Assert-True ($r.ExitCode -eq 1) "An unknown ref exits 1, exited $($r.ExitCode)"
    Assert-True ($r.Err -like "*Couldn't check out origin/main*") "The unknown ref is named: $($r.Err)"
    Assert-True (Test-Path -LiteralPath (Join-Path $cwd 'ui-compare-origin-main-vs-feature-x-y') -PathType Container) 'The default report directory is ui-compare-<a>-vs-<b>, with the refs made file-name safe'

    # --- failures -------------------------------------------------------------------------------------------
    $failCase = @(
        @{ Fail = 'configure:b'; Message = '*Configuring two failed*b-configure.log*' }
        @{ Fail = 'build:a'; Message = '*Building one failed*a-build.log*' }
    )
    foreach ($case in $failCase) {
        $outF = Join-Path $root "report-$($case.Fail -replace '[:]', '-')"
        $r = Invoke-UiCompare @('-Out', $outF, 'one', 'two') (Merge-Seam @{ FAKE_FAIL = $case.Fail })
        Assert-True ($r.ExitCode -eq 1) "$($case.Fail) must exit 1, exited $($r.ExitCode)"
        Assert-True ($r.Err -like $case.Message) "$($case.Fail) names the log: $($r.Err)"
        Assert-True (-not (Test-Path -LiteralPath (Join-Path $outF 'index.html'))) "$($case.Fail) writes no report"
        Assert-True ((Get-WorktreePath).Count -eq $baseWorktrees) "$($case.Fail) still removes the worktrees"
    }
    $r = Invoke-UiCompare @('-Out', (Join-Path $root 'report-nosuite'), 'one', 'nosuite') $seams
    Assert-True ($r.ExitCode -eq 1 -and $r.Err -like '*nosuite has no UI scenario suite*') "A ref without the suite exits 1, naming it: $($r.ExitCode) $($r.Err)"
    Assert-True ((Get-WorktreePath).Count -eq $baseWorktrees) 'A ref without the suite still removes the worktrees'

    # A failed scenario run is a warning: the report shows what was captured.
    $outC = Join-Path $root 'report-ctestfail'
    $r = Invoke-UiCompare @('-Out', $outC, 'one', 'two') (Merge-Seam @{ FAKE_CTEST_FAIL = '1' })
    Assert-True ($r.ExitCode -eq 0) "Failing scenarios still make a report, exited $($r.ExitCode): $($r.Err)"
    Assert-True ($r.Err -like '*the scenarios failed on one*run.log*') "The failing ref and its log are named: $($r.Err)"
    Assert-True (Test-Path -LiteralPath (Join-Path $outC 'index.html')) 'The report is written'

    # No frame from either side: the report script's exit 1 is the script's.
    $outN = Join-Path $root 'report-noframes'
    $r = Invoke-UiCompare @('-Out', $outN, 'one', 'two') (Merge-Seam @{ FAKE_NO_FRAMES = '1' })
    Assert-True ($r.ExitCode -eq 1) "No frames must exit 1, exited $($r.ExitCode)"
    Assert-True ($r.Err -like '*no frames under*') "The report script says so: $($r.Err)"

    # --- -Keep ----------------------------------------------------------------------------------------------
    $workK = Join-Path $root 'work-keep'
    $r = Invoke-UiCompare @('-Out', (Join-Path $root 'report-keep'), '-Work', $workK, '-Keep', 'one', 'two') $seams
    Assert-True ($r.ExitCode -eq 0) "-Keep exits 0: $($r.Err)"
    Assert-True ($r.Out -like "*Kept the worktrees under $workK*") "-Keep says where: $($r.Out)"
    Assert-True ((Test-Path -LiteralPath (Join-Path $workK 'a\tests\App\test_UiScenariosOnDisplay.cpp')) -and (Test-Path -LiteralPath (Join-Path $workK 'b\tests\App\test_UiScenariosOnDisplay.cpp'))) '-Keep leaves both worktrees'
    foreach ($side in @('a', 'b')) { Invoke-Git $repo @('worktree', 'remove', '--force', (Join-Path $workK $side)) | Out-Null }

    Write-Host 'ui-compare tests passed'
}
finally {
    if (Test-Path -LiteralPath $repo) {
        & $git -C $repo worktree prune 2>$null
    }
    Remove-Item -LiteralPath $root -Recurse -Force -ErrorAction SilentlyContinue
}
