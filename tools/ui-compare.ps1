<#
.SYNOPSIS
    Compare TaskSmack's UI between two git refs (Windows).
.DESCRIPTION
    The PowerShell twin of tools/ui-compare.sh (#4907, #2712): builds each ref in a scratch worktree (the
    win-debug preset, -j 4, one build at a time), runs the UI scenario suite (UiScenarioTest, #2711) in
    capture mode, and writes the screenshot pairs, a pixel diff per step with the share of pixels that
    changed, and each run's warnings, errors and ImGui assertions into one directory with an index.html
    (tools/ui-compare-report.py, unchanged). For signing off a UI dependency bump (ImGui, ImPlot, SDL,
    FreeType):

        pwsh tools/ui-compare.ps1 origin/main renovate/imgui-1.94

    Both refs must have the scenario suite (tests/App/test_UiScenariosOnDisplay.cpp). The scenarios run on a
    synthetic machine, so the processes and charts match between runs; System Information still reads this
    machine, and live values (CPU %, times) move a little between runs, so a small change on every step is
    normal. Look at the diffs, not just the numbers.

    THE SCENARIOS OPEN A WINDOW AND DRIVE THE MOUSE on this desktop. Run it only when nobody is using the
    machine: the pointer's own moves mix with the scenarios' injected ones. (There is no Xvfb on Windows, so
    there is no -UseDisplay twin of the .sh's --use-display: Windows always runs on its desktop.)

    Dependencies: each worktree reuses this checkout's FetchContent sources (FETCHCONTENT_BASE_DIR when set,
    else .cache\fetchcontent, or -Seed) read-only, through FETCHCONTENT_SOURCE_DIR_<NAME>, for every
    dependency whose GIT_TAG in that ref matches the seed's checkout; a dependency the ref pins differently,
    such as the one being bumped, is downloaded into that worktree's own cache
    (TASKSMACK_FETCHCONTENT_CACHE_DIR, never an inherited FETCHCONTENT_BASE_DIR: that would change the
    sources of your other builds, #4214). A ref whose cmake\patches differ from this checkout's seeds
    nothing: a seeded source keeps the patches this checkout applied.

    Arguments, as ui-compare.sh's with PowerShell's spelling (-Out or --out; both work):
        -Out DIR     Report directory (default: ui-compare-<a>-vs-<b> under the current directory)
        -Seed DIR    FetchContent sources to reuse
        -Work DIR    Where the scratch worktrees go (default: a new directory under the temp directory)
        -Keep        Keep the worktrees and their builds afterwards
        -Jobs N      Build parallelism (default 4)
        -Help        Show the usage

    Exit codes: 0 done, 1 a configure, build or setup failure (or the report's own), 2 a usage error.

    Test seams (the environment variables tools/test-ui-compare.ps1 sets; never needed by hand): the
    programs the script runs may be named by TASKSMACK_UI_COMPARE_CMAKE, TASKSMACK_UI_COMPARE_CTEST and
    TASKSMACK_UI_COMPARE_PYTHON (each an executable or a .ps1; defaults cmake, ctest and python).
    The git repository the worktrees come from is this script's own checkout, so a test runs a copy of the
    script and report inside a throwaway repository.
#>
#Requires -Version 7
# Arguments are read from $args, not a param block, so that a usage error exits 2 with the usage, as
# ui-compare.sh does, instead of PowerShell's own binding error (exit 1).
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

$ScriptDir = $PSScriptRoot
$ProjectRoot = Split-Path -Parent $ScriptDir

# Where this checkout's configure put its dependency sources (cmake/Dependencies.cmake's order, #4214).
$script:Seed = if ($env:FETCHCONTENT_BASE_DIR) { $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($env:FETCHCONTENT_BASE_DIR) } else { Join-Path $ProjectRoot '.cache\fetchcontent' }
$script:Out = ''
$script:Work = ''
$script:Keep = $false
$script:Jobs = 4
$script:Worktrees = [System.Collections.Generic.List[string]]::new()

function Write-Err([string]$Message) {
    [Console]::Error.WriteLine($Message)
}

function Get-Usage {
    return @"
Usage: ui-compare.ps1 [OPTIONS] <ref-a> <ref-b>

Build both refs, run the UI scenarios in capture mode on each, and write a side-by-side report.
The scenarios open a window and drive the mouse: run this only when nobody is using the desktop.

Options:
  -Out DIR     Report directory (default: ui-compare-<a>-vs-<b> under the current directory)
  -Seed DIR    FetchContent sources to reuse (default: $($script:Seed))
  -Work DIR    Where the scratch worktrees go (default: a new directory under the temp directory)
  -Keep        Keep the worktrees and their builds afterwards
  -Jobs N      Build parallelism (default: 4)
  -Help        Show this help
"@
}

# "<name> <sha>" objects for each FetchContent_Declare() with a GIT_TAG under $Tree: the name lower-cased, as
# FetchContent names its <name>-src directory. The same line scan as ui-compare.sh's awk.
function Get-DeclaredPin {
    [CmdletBinding()]
    param([Parameter(Mandatory = $true)][string]$Tree)

    $treeFull = (Resolve-Path -LiteralPath $Tree).ProviderPath.TrimEnd('\', '/')
    $skip = @((Join-Path $treeFull 'build'), (Join-Path $treeFull '.cache'))
    $pins = [System.Collections.Generic.SortedSet[string]]::new([StringComparer]::Ordinal)
    $files = Get-ChildItem -LiteralPath $treeFull -Recurse -File -ErrorAction SilentlyContinue |
        Where-Object { $_.Name -eq 'CMakeLists.txt' -or $_.Extension -eq '.cmake' }
    foreach ($file in $files) {
        $inSkipped = $false
        foreach ($dir in $skip) {
            if ($file.FullName.StartsWith($dir + [System.IO.Path]::DirectorySeparatorChar, [StringComparison]::OrdinalIgnoreCase)) { $inSkipped = $true }
        }
        if ($inSkipped) { continue }
        $declaring = $false
        $name = ''
        foreach ($line in [System.IO.File]::ReadLines($file.FullName)) {
            $fields = @($line -split '\s+' | Where-Object { $_ })
            if ($line -match 'FetchContent_Declare\(') { $declaring = $true; $name = ''; continue }
            if ($declaring -and $name -eq '' -and $fields.Count -gt 0) { $name = $fields[0].ToLowerInvariant(); continue }
            if ($declaring -and $fields.Count -gt 1 -and $fields[0] -eq 'GIT_TAG') {
                [void]$pins.Add("$name $($fields[1])")
                $declaring = $false
            }
            if ($declaring -and $line -match '^\s*\)') { $declaring = $false }
        }
    }
    foreach ($pin in $pins) {
        $parts = $pin -split ' ', 2
        [pscustomobject]@{ Name = $parts[0]; Sha = $parts[1] }
    }
}

# -DFETCHCONTENT_SOURCE_DIR_<NAME>=<seed> for each dependency $Tree pins at the commit the seed has out;
# a dependency pinned differently is named on stderr and left out.
function Get-SeedArgument {
    [CmdletBinding()]
    param([Parameter(Mandatory = $true)][string]$Tree)

    foreach ($pin in @(Get-DeclaredPin -Tree $Tree)) {
        $seeded = Join-Path $script:Seed "$($pin.Name)-src"
        if (-not (Test-Path -LiteralPath (Join-Path $seeded '.git'))) { continue }
        $head = ''
        try { $head = (& git -C $seeded rev-parse HEAD 2>$null | Out-String).Trim() } catch { $head = '' }
        if ($head -and $head.StartsWith($pin.Sha, [StringComparison]::Ordinal)) {
            $upper = $pin.Name.ToUpperInvariant().Replace('-', '_')
            "-DFETCHCONTENT_SOURCE_DIR_$upper=$($seeded.Replace('\', '/'))"
        }
        else {
            $shortSha = $pin.Sha.Substring(0, [Math]::Min(12, $pin.Sha.Length))
            Write-Err "  $($pin.Name): $shortSha isn't the seed's checkout; downloaded for this ref"
        }
    }
}

# Whether $Tree's cmake\patches match this checkout's, which patched the seed's sources.
function Test-PatchesMatch {
    [CmdletBinding()]
    [OutputType([bool])]
    param([Parameter(Mandatory = $true)][string]$Tree)

    $theirs = Join-Path $Tree 'cmake\patches'
    $ours = Join-Path $ProjectRoot 'cmake\patches'
    if (-not (Test-Path -LiteralPath $theirs -PathType Container) -or -not (Test-Path -LiteralPath $ours -PathType Container)) {
        return $false
    }
    $listing = {
        param($Dir)
        $base = (Resolve-Path -LiteralPath $Dir).ProviderPath.TrimEnd('\') + '\'
        Get-ChildItem -LiteralPath $Dir -Recurse -File | Sort-Object FullName | ForEach-Object {
            "$($_.FullName.Substring($base.Length).Replace('\', '/')) $((Get-FileHash -LiteralPath $_.FullName -Algorithm SHA256).Hash)"
        }
    }
    return ((& $listing $theirs) -join "`n") -ceq ((& $listing $ours) -join "`n")
}

# The program a seam names, else the default; the .ps1 a seam may point at runs in this session.
function Get-Program([string]$Variable, [string]$Default) {
    $value = [Environment]::GetEnvironmentVariable($Variable)
    if ($value) { return $value }
    return $Default
}

function Get-PythonProgram {
    $named = $env:TASKSMACK_UI_COMPARE_PYTHON
    if ($named) { return $named }
    foreach ($candidate in @('python', 'python3', 'py')) {
        $found = Get-Command $candidate -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
        if ($found) { return $found.Source }
    }
    return 'python'
}

# Runs a program with its output in $Log; $true when it exited 0. Runs in $Directory.
function Invoke-Logged {
    param([string]$Program, [string[]]$Arguments, [string]$Directory, [string]$Log)
    Push-Location -LiteralPath $Directory
    $ErrorActionPreference = 'Continue'
    try {
        $global:LASTEXITCODE = 0
        & $Program @Arguments *> $Log
        return ($LASTEXITCODE -eq 0)
    }
    catch {
        $_.Exception.Message | Add-Content -LiteralPath $Log -Encoding utf8
        return $false
    }
    finally {
        Pop-Location
    }
}

# Builds one ref and runs its scenarios; $false when the ref can't be compared (the message is on stderr).
function Invoke-Side {
    param([string]$Side, [string]$Ref)

    $tree = Join-Path $script:Work $Side
    Write-Host "== ${Side}: $Ref"
    & git -C $ProjectRoot worktree add --force --detach $tree $Ref *> $null
    if ($LASTEXITCODE -ne 0) {
        Write-Err "Couldn't check out ${Ref} into a worktree (git worktree add failed)"
        return $false
    }
    $script:Worktrees.Add($tree)
    if (-not (Test-Path -LiteralPath (Join-Path $tree 'tests\App\test_UiScenariosOnDisplay.cpp'))) {
        Write-Err "$Ref has no UI scenario suite (tests/App/test_UiScenariosOnDisplay.cpp, #2711)"
        return $false
    }
    $seeds = [System.Collections.Generic.List[string]]::new()
    if (Test-PatchesMatch -Tree $tree) {
        foreach ($seedArgument in @(Get-SeedArgument -Tree $tree)) { $seeds.Add($seedArgument) }
    }
    else {
        Write-Err "  $Ref's cmake/patches differ from this checkout's: nothing is seeded, every dependency is downloaded"
    }
    # Its own dependency cache, whatever FETCHCONTENT_BASE_DIR says (#4214).
    $seeds.Add("-DTASKSMACK_FETCHCONTENT_CACHE_DIR=$($tree.Replace('\', '/'))/.cache/fetchcontent")

    $cmake = Get-Program 'TASKSMACK_UI_COMPARE_CMAKE' 'cmake'
    $ctest = Get-Program 'TASKSMACK_UI_COMPARE_CTEST' 'ctest'
    $sideOut = Join-Path $script:Out $Side
    $configureLog = Join-Path $script:Out "$Side-configure.log"
    $buildLog = Join-Path $script:Out "$Side-build.log"
    if (-not (Invoke-Logged $cmake (@('--preset', 'win-debug') + $seeds) $tree $configureLog)) {
        Write-Err "Configuring $Ref failed: $configureLog"
        return $false
    }
    if (-not (Invoke-Logged $cmake @('--build', '--preset', 'win-debug', '-j', "$($script:Jobs)", '--target', 'TaskSmackAppTests') $tree $buildLog)) {
        Write-Err "Building $Ref failed: $buildLog"
        return $false
    }
    if (Test-Path -LiteralPath $sideOut) { Remove-Item -LiteralPath $sideOut -Recurse -Force }
    New-Item -ItemType Directory -Force -Path $sideOut | Out-Null
    # -V: the suite's whole log, warnings included, whether it passes or not.
    $runLog = Join-Path $sideOut 'run.log'
    $savedCapture = $env:TASKSMACK_UI_CAPTURE_DIR
    $env:TASKSMACK_UI_CAPTURE_DIR = $sideOut
    try {
        $passed = Invoke-Logged $ctest @('--preset', 'win-debug', '-R', '^UiScenarioTest$', '-V') $tree $runLog
    }
    finally {
        if ($null -eq $savedCapture) { Remove-Item Env:\TASKSMACK_UI_CAPTURE_DIR -ErrorAction SilentlyContinue } else { $env:TASKSMACK_UI_CAPTURE_DIR = $savedCapture }
    }
    if (-not $passed) {
        Write-Err "  the scenarios failed on $Ref (see $runLog); the report shows what was captured"
    }
    $frames = @(Get-ChildItem -LiteralPath $sideOut -Recurse -File -Filter '*.png' -ErrorAction SilentlyContinue).Count
    Write-Host "  $frames frames"
    return $true
}

# Removes only what this run made: its worktrees, and the work directory when this run created it.
function Remove-Scratch {
    param([bool]$CreatedWork)
    if ($script:Keep) {
        Write-Host "Kept the worktrees under $($script:Work)"
        return
    }
    foreach ($tree in $script:Worktrees) {
        & git -C $ProjectRoot worktree remove --force $tree *> $null
        if (Test-Path -LiteralPath $tree) { Remove-Item -LiteralPath $tree -Recurse -Force -ErrorAction SilentlyContinue }
    }
    & git -C $ProjectRoot worktree prune *> $null
    if ($CreatedWork -and (Test-Path -LiteralPath $script:Work)) {
        Remove-Item -LiteralPath $script:Work -Recurse -Force -ErrorAction SilentlyContinue
    }
}

function Invoke-Main {
    param([string[]]$Arguments)

    $refs = [System.Collections.Generic.List[string]]::new()
    $i = 0
    while ($i -lt $Arguments.Count) {
        $arg = $Arguments[$i]
        switch -Regex ($arg) {
            '^(-|--)(out|seed|work|jobs)$' {
                # A value is required (#4213), as in the .sh.
                $option = $Matches[2].ToLowerInvariant()
                if ($i + 1 -ge $Arguments.Count -or [string]::IsNullOrEmpty($Arguments[$i + 1])) {
                    Write-Err "$arg requires a value"
                    Write-Err (Get-Usage)
                    return 2
                }
                $value = $Arguments[$i + 1]
                switch ($option) {
                    'out' { $script:Out = $value }
                    # Absolute now: the check runs here, but CMake reads the path inside the scratch worktree.
                    'seed' { $script:Seed = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($value) }
                    'work' { $script:Work = $value }
                    'jobs' {
                        $parsed = 0
                        if (-not [int]::TryParse($value, [ref]$parsed) -or $parsed -lt 1) {
                            Write-Err "$arg needs a positive number, not '$value'"
                            Write-Err (Get-Usage)
                            return 2
                        }
                        $script:Jobs = $parsed
                    }
                }
                $i += 2
                continue
            }
            '^(-|--)keep$' { $script:Keep = $true; $i++; continue }
            '^(-h|--help|-help|-\?|/\?)$' { Write-Host (Get-Usage); return 0 }
            '^-' { Write-Err "Unknown option: $arg"; Write-Err (Get-Usage); return 2 }
            default { $refs.Add($arg); $i++ }
        }
    }
    if ($refs.Count -ne 2) {
        Write-Err (Get-Usage)
        return 2
    }

    $slug = { param([string]$Ref) [regex]::Replace($Ref, '[^A-Za-z0-9._-]', '-').TrimEnd('-') }
    if (-not $script:Out) {
        $script:Out = Join-Path (Get-Location).ProviderPath "ui-compare-$(& $slug $refs[0])-vs-$(& $slug $refs[1])"
    }
    $createdWork = -not $script:Work
    if ($createdWork) {
        # Short and under the temp directory: a worktree's build paths run long.
        $script:Work = Join-Path ([System.IO.Path]::GetTempPath()) "tsuc-$([guid]::NewGuid().ToString('N').Substring(0, 8))"
    }
    New-Item -ItemType Directory -Force -Path $script:Out, $script:Work | Out-Null
    $script:Out = (Resolve-Path -LiteralPath $script:Out).ProviderPath
    $script:Work = (Resolve-Path -LiteralPath $script:Work).ProviderPath

    try {
        if (-not (Invoke-Side 'a' $refs[0])) { return 1 }
        if (-not (Invoke-Side 'b' $refs[1])) { return 1 }
        $python = Get-PythonProgram
        $global:LASTEXITCODE = 0
        & $python (Join-Path $ScriptDir 'ui-compare-report.py') $script:Out $refs[0] $refs[1] | Out-Host
        return $LASTEXITCODE
    }
    finally {
        Remove-Scratch -CreatedWork $createdWork
    }
}

# Dot-sourced (tools/test-ui-compare.ps1), it only defines its functions.
if ($MyInvocation.InvocationName -ne '.') {
    exit (Invoke-Main -Arguments @($args))
}
