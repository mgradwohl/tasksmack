# tools/agent/pr-gate.ps1 -- Wait for a pull request's CI, rerun infrastructure flakes, and queue it to merge only
# when every check passed and every review thread is resolved (#4134, #4512, #4905). The merge gate of
# docs/dev/agent-conveyor.md, for agents and for contributors who want to gate their own pull request. The
# PowerShell twin of pr-gate.sh: the same checks, output and exit codes.
#
# Usage:
#   pwsh tools/agent/pr-gate.ps1 [options] <PR number>
#
# Options:
#   -NoMerge          Report whether it's ready; don't enable auto-merge.
#   -AnyAuthor        Gate a pull request someone else opened (a bot's, the other lane's). Only with the
#                     maintainer's go-ahead: AGENTS.md's merge authority covers your own pull requests.
#   -MaxReruns N      Rerun a head's failed jobs at most N times, and only failures tools/agent/classify-failure.ps1
#                     calls infrastructure (default 3). A real failure is never rerun.
#   -Timeout MIN      Give up after MIN minutes of waiting (default 120).
#   -Interval SEC     Seconds between polls (default 60).
#   -Repo OWNER/NAME  The repository (default: the one gh resolves for this checkout).
#   -Help             Show this help.
#
# What "ready" means, in order:
#   1. The pull request is open, not a draft, changes at least one file, isn't from main or a release branch, and
#      was opened by the account gh is signed in as (unless -AnyAuthor).
#   2. Every check on its current head finished, reading only the newest run of each check name, and each passed
#      or was skipped; every check the base branch's ruleset requires is among them; and two polls in a row saw
#      that, so a workflow that registers late isn't missed. A failure the classifier calls infrastructure (a
#      runner lost, a download that failed, a cache restored to the wrong drive) is rerun, up to -MaxReruns
#      times per head; any other failure stops the gate. Every check counts, not only the required ones.
#   3. No review thread is unresolved, GitHub has worked out that the pull request merges cleanly, and no other
#      open pull request holds the `merging` lock (docs/dev/labels.md; waited for up to 10 minutes).
#   4. A pull request labelled `performance` has passed Heavy Checks' benchmarks (benchmark-regression, and the
#      second runner when it ran) on its head (#4962, the maintainer's rule D4); a run whose scope skipped them
#      doesn't count. A pass on an earlier head carries over when that head is an ancestor of this one and the pull
#      request's own changes (every file and blob from its merge base) are the same at both: only main came in.
#      With neither, the gate dispatches a run (heavy-checks.yml, scope benchmark) on the branch, once per head
#      (recorded in the state folder), and waits for it; benchmarks that fail are a real failure.
# While it waits for that run, and only then, the pull request carries `held by gate`, so the release dashboard can
# say why one that looks ready is still open (#4545). A label GitHub won't change is ignored.
# Then it puts `merging` on the pull request, runs `gh pr merge --auto --squash --match-head-commit <the head it
# checked>`, waits up to 10 minutes for the merge, and takes `merging` off again. A push after the checks passed
# makes GitHub refuse the merge. It never uses --admin, never pushes, and never updates the branch.
#
# What it can't know: whether the feature freeze holds the pull request back, or whether a change still waits
# for the maintainer's OK (a workflow change, AGENTS.md). Gate such a pull request with -NoMerge.
#
# A GitHub API call that fails is retried, and an answer that can't change (not found, refused) stops the gate;
# it never merges on a failed read.
#
# One gate per pull request: a PID file in the state folder ($env:TASKSMACK_AGENT_STATE, default
# $env:LOCALAPPDATA\tasksmack-agent), created atomically, refuses a second one while the first runs. The rerun
# counts are kept there too. $env:GH overrides the gh executable (tests use a stub).
#
# Exit codes: 0 ready (and queued to merge, unless -NoMerge) or already merged while it waited, 1 a real check
# failure (or failed Heavy Checks benchmarks on a performance pull request), 2 usage error or a pull
# request the gate refuses, 3 a gate is already running for it, 4 unresolved review threads, 5 a merge conflict,
# 6 timed out waiting, 7 GitHub couldn't be reached.
#
# PowerShell parses this whole file before running any of it, so editing the script while a gate runs can't change
# what that gate does.

#Requires -Version 7
[CmdletBinding(PositionalBinding = $false)]
param(
    [switch]$NoMerge,
    [switch]$AnyAuthor,
    [string]$MaxReruns = '3',
    [string]$Timeout = '120',
    [string]$Interval = '60',
    [string]$Repo = '',
    [switch]$Help,
    # The pull request number, and anything else: an unknown option is a usage error (exit 2), not a binding error.
    [Parameter(ValueFromRemainingArguments)][string[]]$Rest
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

$script:LockMinutes = 10
# How long one holder of the merging lock is waited for; tests shorten it (TASKSMACK_GATE_LOCK_SECONDS).
$script:LockWaitSeconds = $(if ($env:TASKSMACK_GATE_LOCK_SECONDS -match '^\d+$') { [int]$env:TASKSMACK_GATE_LOCK_SECONDS } else { $script:LockMinutes * 60 })
$script:HeavyDispatches = 3 # Heavy Checks runs the gate dispatches on one head that may finish without benchmarking (#5237)
$script:HeldLabel = 'held by gate'

# What stops the gate, with the exit code to give. Thrown so the cleanup in the caller's finally always runs.
class GateExit : System.Exception {
    [int]$Code
    GateExit([int]$code, [string]$message) : base($message) { $this.Code = $code }
}

function Show-Usage {
    param([switch]$ToError)
    foreach ($line in (Get-Content -LiteralPath $PSCommandPath)) {
        if ($line -notmatch '^#') { break }
        $text = $line -replace '^# ?', ''
        if ($ToError) { [Console]::Error.WriteLine($text) } else { [Console]::Out.WriteLine($text) }
    }
}

function Stop-Gate {
    param([int]$Code, [string]$Message)
    throw [GateExit]::new($Code, $Message)
}

function Write-GateLog {
    param([string]$Message)
    [Console]::Out.WriteLine("pr-gate #${script:Pr}: $Message")
}

function Get-ShortSha {
    param([string]$Sha)
    $Sha.Substring(0, [Math]::Min(8, $Sha.Length))
}

# gh once: its exit code, stdout as one string and the last non-blank line of stderr.
# How many polls in a row gh pr checks may fail to answer before the gate stops with exit 7.
$CHECKS_TRIES = 4
$HEAVY_WORKFLOW = 'heavy-checks.yml'
# GitHub's compare API lists at most this many files: at the limit, nothing carries over.
$COMPARE_FILE_LIMIT = 300

function Invoke-Gh {
    param([string[]]$GhArgs)
    $previous = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try {
        $all = @(& $script:Gh @GhArgs 2>&1)
        $code = $LASTEXITCODE
    }
    catch [System.Management.Automation.CommandNotFoundException] {
        $all = @([System.Management.Automation.ErrorRecord]::new([System.Exception]::new("can't run $($script:Gh): $($_.Exception.Message)"), 'GhNotFound', 'ObjectNotFound', $null))
        $code = 127
    }
    finally {
        $ErrorActionPreference = $previous
    }
    $out = [System.Collections.Generic.List[string]]::new()
    $err = [System.Collections.Generic.List[string]]::new()
    foreach ($item in $all) {
        if ($item -is [System.Management.Automation.ErrorRecord]) { $err.Add("$item") } else { $out.Add("$item") }
    }
    $errLines = @(($err -join "`n") -split '\r?\n' | Where-Object { $_.Trim() })
    [pscustomobject]@{
        Code      = $code
        Out       = ($out -join "`n")
        ErrorText = ($err -join "`n")
        LastError = $(if ($errLines.Count) { $errLines[-1] } else { '' })
    }
}

# gh, retried. Returns its output, or $null after the last attempt, or stops the gate with exit 2 on an answer
# that can't change (not found, a request GitHub refuses) unless -NoStop. The last error is in $script:LastError.
function Invoke-GhTry {
    param([string[]]$GhArgs, [switch]$NoStop)
    $script:LastError = ''
    for ($attempt = 1; $attempt -le 4; $attempt++) {
        $result = Invoke-Gh $GhArgs
        if ($result.Code -eq 0) { return $result.Out }
        $script:LastError = $result.LastError
        if ($result.ErrorText -match '(?i)HTTP 4(0[0-2]|04|22)|Could not resolve to a|not found|no pull requests? found|is not mergeable|Head branch was modified|unknown (flag|command)') {
            if ($NoStop) { return $null }
            Stop-Gate 2 "GitHub refused: gh $($GhArgs -join ' ') -- $(if ($script:LastError) { $script:LastError } else { 'no message' })"
        }
        if ($attempt -lt 4 -and $script:RetrySleep -gt 0) { Start-Sleep -Seconds ($script:RetrySleep * $attempt) }
    }
    return $null
}

# gh, retried; a read that still fails stops the gate with exit 7.
function Invoke-GhRetry {
    param([string[]]$GhArgs)
    $out = Invoke-GhTry $GhArgs
    if ($null -eq $out) {
        Stop-Gate 7 "GitHub didn't answer: gh $($GhArgs -join ' ') -- $(if ($script:LastError) { $script:LastError } else { 'no message' })"
    }
    return $out
}

function ConvertFrom-GhJson {
    param([string]$Text)
    if (-not $Text -or -not $Text.Trim()) { return $null }
    return ($Text | ConvertFrom-Json)
}

# gh --paginate prints one JSON document per page, back to back: split them apart.
function Split-JsonDocuments {
    param([string]$Text)
    $depth = 0
    $inString = $false
    $escaped = $false
    $start = -1
    for ($i = 0; $i -lt $Text.Length; $i++) {
        $c = $Text[$i]
        if ($inString) {
            if ($escaped) { $escaped = $false }
            elseif ($c -eq '\') { $escaped = $true }
            elseif ($c -eq '"') { $inString = $false }
            continue
        }
        switch ($c) {
            '"' { $inString = $true }
            { $_ -eq '{' -or $_ -eq '[' } { if ($depth -eq 0) { $start = $i }; $depth++ }
            { $_ -eq '}' -or $_ -eq ']' } {
                $depth--
                if ($depth -eq 0 -and $start -ge 0) { $Text.Substring($start, $i - $start + 1); $start = -1 }
            }
        }
    }
}

# The benchmark rule for a `performance` pull request (#4962): 'pass' or 'wait', or stops the gate with exit 1 on
# failed benchmarks.
function Get-HeavyChecks {
    param([string]$Pr, [string]$Repo, [string]$Base, [string]$HeadRef, [string]$HeadSha, [string]$Record)
    $view = ConvertFrom-GhJson (Invoke-GhRetry @('pr', 'view', $Pr, '--repo', $Repo, '--json', 'labels'))
    $labels = @(if ($view -and $view.PSObject.Properties['labels']) { @($view.labels) | Where-Object { $_ } | ForEach-Object { [string]$_.name } })
    if ($labels -notcontains 'performance') { return 'pass' }

    # Heavy Checks runs on the branch, newest first.
    $runs = @(@(ConvertFrom-GhJson (Invoke-GhRetry @('run', 'list', '--repo', $Repo, '--workflow', $HEAVY_WORKFLOW, '--branch', $HeadRef,
                    '--limit', '50', '--json', 'databaseId,headSha,status,createdAt,url'))) |
            Where-Object { $_ } | Sort-Object -Property { [datetimeoffset]::Parse([string]$_.createdAt, [cultureinfo]::InvariantCulture) } -Descending)

    # A finished run is judged by its benchmark jobs, not its conclusion: a run whose scope skipped them (coverage,
    # windows-asan) says nothing, and a coverage failure says nothing about speed (#4964 review).
    foreach ($run in @($runs | Where-Object { [string]$_.headSha -eq $HeadSha })) {
        if ([string]$run.status -ne 'completed') {
            Write-GateLog "Heavy Checks is running on this head ($($run.url)); waiting"
            return 'wait'
        }
        switch (Get-BenchmarkVerdict -Repo $Repo -RunId ([string]$run.databaseId)) {
            'pass' { Write-GateLog "Heavy Checks' benchmarks passed on this head ($($run.url))"; return 'pass' }
            'fail' { Stop-Gate 1 "Heavy Checks' benchmarks failed on head $(Get-ShortSha $HeadSha), a performance pull request's benchmark gate ($($run.url))" }
        }
        # This run didn't benchmark: an older one on the head may have.
    }

    # None on this head: a pass on an earlier one carries over when that head is an ancestor of this one and the pull
    # request's own changes are the same at both, file for file and blob for blob: only main came in since.
    $ownNow = $null
    $tried = [System.Collections.Generic.HashSet[string]]::new()
    foreach ($run in $runs) {
        $sha = [string]$run.headSha
        if (-not $sha -or $sha -eq $HeadSha -or [string]$run.status -ne 'completed' -or -not $tried.Add($sha)) { continue }
        if ((Get-BenchmarkVerdict -Repo $Repo -RunId ([string]$run.databaseId)) -ne 'pass') { continue }
        # Not Invoke-GhRetry: an old head GitHub no longer has (a force-push) answers 404, which only means it can't
        # carry over. Any failure here just dispatches a fresh run.
        $answer = Invoke-Gh @('api', "repos/$Repo/compare/$sha...$HeadSha")
        if ($answer.Code -ne 0) { continue }
        $relation = ConvertFrom-GhJson $answer.Out
        if (-not $relation -or -not $relation.PSObject.Properties['status'] -or [string]$relation.status -ne 'ahead') { continue }
        if ($null -eq $ownNow) {
            $ownNow = Get-OwnChanges -Repo $Repo -Base $Base -Sha $HeadSha
            if ($null -eq $ownNow) { break }
        }
        $ownThen = Get-OwnChanges -Repo $Repo -Base $Base -Sha $sha
        if ($null -ne $ownThen -and $ownThen -ceq $ownNow) {
            Write-GateLog "Heavy Checks' benchmarks passed on $(Get-ShortSha $sha), and this pull request's own changes are the same since ($($run.url)); it carries over"
            return 'pass'
        }
    }

    # Nothing to go on: dispatch one and wait for it. Every run on this head has finished without benchmarking (one
    # still going returned above), so the record keeps the newest of those runs' ids at each dispatch: "sha id" per
    # line. A newer one finished since means that run ended without a verdict (push-scope failed, or concurrency
    # cancelled it), and it's dispatched again, up to HeavyDispatches times, rather than waited for until the
    # timeout (#5237). Ids, not a count: GitHub's run ids only grow, and a count stops growing once the 50-run
    # listing is full (#5262 review). The same file format as pr-gate.sh's.
    [long]$newest = 0
    foreach ($run in @($runs | Where-Object { [string]$_.headSha -eq $HeadSha })) {
        $runId = [long]0
        if ([long]::TryParse([string]$run.databaseId, [System.Globalization.NumberStyles]::None, [cultureinfo]::InvariantCulture, [ref]$runId) -and $runId -gt $newest) { $newest = $runId }
    }
    $dispatched = 0
    [long]$lastId = 0
    if (Test-Path -LiteralPath $Record) {
        foreach ($line in @(Get-Content -LiteralPath $Record)) {
            $fields = @(([string]$line).Trim() -split '\s+', 2)
            if ($fields[0] -cne $HeadSha) { continue }
            $dispatched++
            # A line from before #5237 has no id, and a non-numeric one isn't one: both read as 0, so any finished
            # run on the head counts as newer.
            $parsedId = [long]0
            $lastId = if ($fields.Count -gt 1 -and [long]::TryParse($fields[1], [System.Globalization.NumberStyles]::None, [cultureinfo]::InvariantCulture, [ref]$parsedId)) { $parsedId } else { 0 }
        }
    }
    if ($dispatched -gt 0 -and $newest -le $lastId) {
        Write-GateLog 'waiting for the Heavy Checks run dispatched on this head to start'
        return 'wait'
    }
    if ($dispatched -ge $script:HeavyDispatches) {
        Stop-Gate 1 "Heavy Checks ran $dispatched time(s) on head $(Get-ShortSha $HeadSha) and never benchmarked it; look at its runs (scope benchmark) on $HeadRef"
    }
    [void](Invoke-GhRetry @('workflow', 'run', $HEAVY_WORKFLOW, '--repo', $Repo, '--ref', $HeadRef, '-f', 'scope=benchmark'))
    # LF, not Add-Content's CRLF: pr-gate.sh reads the same file and would keep the \r in the id.
    [System.IO.File]::AppendAllText($Record, "$HeadSha $newest`n")
    if ($dispatched -gt 0) {
        Write-GateLog "performance: the Heavy Checks run dispatched on this head finished without benchmarking; dispatched another ($HeadRef), waiting"
    }
    else {
        Write-GateLog "performance: no Heavy Checks benchmarks on this head; dispatched a run (scope benchmark) on $HeadRef, waiting"
    }
    return 'wait'
}

# pass, fail or none for a Heavy Checks run's benchmarks: its benchmark-regression job, and the second runner when
# that ran. 'none' when the run's scope skipped them.
function Get-BenchmarkVerdict {
    param([string]$Repo, [string]$RunId)
    $view = ConvertFrom-GhJson (Invoke-GhRetry @('run', 'view', $RunId, '--repo', $Repo, '--json', 'jobs'))
    $conclusions = @{}
    if ($view -and $view.PSObject.Properties['jobs']) {
        foreach ($job in @($view.jobs | Where-Object { $_ })) {
            $conclusions[[string]$job.name] = $(if ($job.PSObject.Properties['conclusion']) { [string]$job.conclusion } else { '' })
        }
    }
    $first = if ($conclusions.ContainsKey('benchmark-regression')) { $conclusions['benchmark-regression'] } else { 'skipped' }
    $second = if ($conclusions.ContainsKey('benchmark-second-runner')) { $conclusions['benchmark-second-runner'] } else { 'skipped' }
    if ($first -in 'skipped', '') { return 'none' }
    if ($first -ne 'success') { return 'fail' }
    if ($second -in 'success', 'skipped', '') { return 'pass' }
    return 'fail'
}

# The pull request's own changes at head $Sha, from its merge base with $Base: "file<TAB>blob" lines, sorted, as one
# string. $null on no answer, and at the compare API's file limit, where the list would be cut short.
function Get-OwnChanges {
    param([string]$Repo, [string]$Base, [string]$Sha)
    $answer = Invoke-Gh @('api', "repos/$Repo/compare/$Base...$Sha")
    if ($answer.Code -ne 0) { return $null }
    $compare = ConvertFrom-GhJson $answer.Out
    if (-not $compare -or -not $compare.PSObject.Properties['files']) { return $null }
    $files = @(@($compare.files) | Where-Object { $_ })
    if ($files.Count -eq 0 -or $files.Count -ge $COMPARE_FILE_LIMIT) { return $null }
    $lines = @($files | ForEach-Object { "$([string]$_.filename)`t$(if ($_.PSObject.Properties['sha']) { [string]$_.sha } else { '' })" })
    return (@($lines | Sort-Object -CaseSensitive -Culture '') -join "`n")
}

function Get-RunId { param([string]$Url) if ($Url -match '/actions/runs/(\d+)') { $Matches[1] } else { '' } }
function Get-JobId { param([string]$Url) if ($Url -match '/job/(\d+)') { $Matches[1] } else { '' } }

# One gate per pull request: the PID file is held open, unshared for writing, for the gate's whole life, so the
# operating system is the lock. A second gate can't open it and stops with exit 3; a file left by a gate that died
# isn't held, so the next gate simply takes it. No PID is trusted and no command line is read (#4954 review).
function Lock-PidFile {
    param([string]$PidFile)
    # Exclusive on every platform (#5237). Windows: sharing read still refuses a second writer and lets the loser read
    # the PID. Linux and macOS: .NET maps the share mode to flock, and FileShare.Read there is a shared lock that two
    # gates both get, so it must be None; flock is advisory, so the loser can still read the file.
    $share = if ($IsWindows) { [System.IO.FileShare]::Read } else { [System.IO.FileShare]::None }
    try {
        $stream = [System.IO.File]::Open($PidFile, [System.IO.FileMode]::OpenOrCreate, [System.IO.FileAccess]::ReadWrite, $share)
    }
    catch [System.IO.IOException] {
        $other = ''
        try {
            # Opened sharing read and write, since the holder has it open for writing.
            $reader = [System.IO.StreamReader]::new([System.IO.File]::Open($PidFile, 'Open', 'Read', 'ReadWrite'))
            try { $other = $reader.ReadToEnd().Trim() } finally { $reader.Dispose() }
        }
        catch { $other = '' }
        Stop-Gate 3 "a gate is already running for #${script:Pr} ($(if ($other) { "PID $other, " })$PidFile)"
    }
    $stream.SetLength(0)
    $bytes = [System.Text.Encoding]::ASCII.GetBytes("$PID`n")
    $stream.Write($bytes, 0, $bytes.Length)
    $stream.Flush()
    $script:PidStream = $stream
    $script:PidFile = $PidFile
}

# Puts `held by gate` on the pull request, once, and takes it off again. The label only informs, so one try and no
# failure stops the gate. It stays on until the wait is over or the head moves: changing it starts the
# label-triggered checks, and a gate that took it off for those would switch it on and off.
function Set-Hold {
    if ($script:HoldTried) { return }
    $script:HoldTried = $true
    $reply = Invoke-Gh @('pr', 'edit', $script:Pr, '--repo', $script:RepoName, '--add-label', $script:HeldLabel)
    if ($reply.Code -eq 0) { $script:Held = $true } else { Write-GateLog "couldn't add '$script:HeldLabel'; going on" }
}
function Clear-Hold {
    $script:HoldTried = $false
    if (-not $script:Held) { return }
    $reply = Invoke-Gh @('pr', 'edit', $script:Pr, '--repo', $script:RepoName, '--remove-label', $script:HeldLabel)
    # Still held after a failure, so the exit tries again.
    if ($reply.Code -eq 0) { $script:Held = $false } else { Write-GateLog "couldn't take '$script:HeldLabel' off" }
}

# On any exit: take `merging` and `held by gate` off if this gate put them on, and remove the PID file
# while it's still this gate's.
function Invoke-Cleanup {
    if ($script:Locked) {
        try { [void](Invoke-Gh @('pr', 'edit', $script:Pr, '--repo', $script:RepoName, '--remove-label', 'merging')) } catch { Write-Verbose "label removal failed: $_" }
    }
    try { Clear-Hold } catch { Write-Verbose "label removal failed: $_" }
    if ($script:PidStream) {
        # The lock is let go, then the file removed. A gate that took it in between holds it unshared, so the
        # removal fails and its file stays: harmless either way.
        $script:PidStream.Dispose()
        $script:PidStream = $null
        try { Remove-Item -LiteralPath $script:PidFile -Force -ErrorAction Stop } catch { Write-Verbose "pid file left: $_" }
    }
}

function Invoke-PrGate {
    $script:Pr = ''
    $script:PidFile = ''
    $script:PidStream = $null
    $script:Locked = $false
    $script:Held = $false
    $script:HoldTried = $false
    $script:LastError = ''
    $script:RepoName = ''
    $script:Gh = if ($env:GH) { $env:GH } else { 'gh' }
    $script:RetrySleep = 10
    if ($env:TASKSMACK_AGENT_RETRY_SLEEP -match '^\d+$') { $script:RetrySleep = [int]$env:TASKSMACK_AGENT_RETRY_SLEEP }

    $help = [bool]$Help
    foreach ($arg in @($Rest | Where-Object { $null -ne $_ })) {
        if ($arg -in '-h', '--help', '-?') { $help = $true; continue }
        if ($arg.StartsWith('-')) { Show-Usage -ToError; Stop-Gate 2 "unknown option $arg" }
        if ($script:Pr) { Stop-Gate 2 'one pull request at a time' }
        $script:Pr = $arg
    }
    if ($help) { Show-Usage; return 0 }
    if ($script:Pr -notmatch '^\d+$') { Show-Usage -ToError; Stop-Gate 2 'give a pull request number' }
    foreach ($value in $MaxReruns, $Timeout, $Interval) {
        if ($value -notmatch '^\d+$') { Stop-Gate 2 "not a whole number: $value" }
    }
    $maxReruns = [int]$MaxReruns
    $timeoutMin = [int]$Timeout
    $interval = [int]$Interval
    $pr = $script:Pr

    try {
        $repo = $Repo
        if (-not $repo) {
            $repo = (ConvertFrom-GhJson (Invoke-GhRetry @('repo', 'view', '--json', 'nameWithOwner'))).nameWithOwner
        }
        if ($repo -notmatch '^[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+$') { Stop-Gate 2 "not OWNER/NAME: $repo" }
        $script:RepoName = $repo
        $classify = Join-Path $PSScriptRoot 'classify-failure.ps1'

        # One gate per pull request of a repository.
        $state = $env:TASKSMACK_AGENT_STATE
        if (-not $state) {
            $base = if ($env:LOCALAPPDATA) { $env:LOCALAPPDATA } else { Join-Path $HOME '.local/state' }
            $state = Join-Path $base 'tasksmack-agent'
        }
        [void](New-Item -ItemType Directory -Path $state -Force)
        $key = "$($repo.Replace('/', '_'))-$pr"
        Lock-PidFile (Join-Path $state "gate-$key.pid")

        # 1. What the gate refuses outright.
        $info = ConvertFrom-GhJson (Invoke-GhRetry @('pr', 'view', $pr, '--repo', $repo, '--json', 'state,isDraft,headRefName,headRefOid,baseRefName,changedFiles,author,labels'))
        $headSha = [string]$info.headRefOid
        $headRef = [string]$info.headRefName
        $baseRef = [string]$info.baseRefName
        $author = [string]$info.author.login
        if ($info.state -ne 'OPEN') { Stop-Gate 2 "#$pr is $($info.state), not open" }
        if ($info.isDraft -ne $false) { Stop-Gate 2 "#$pr is a draft" }
        if ($headRef -eq 'main' -or $headRef -like 'release/*') { Stop-Gate 2 "#$pr's head is ${headRef}: never gate main or a release branch itself" }
        if (-not ("$($info.changedFiles)" -match '^\d+$' -and [int]$info.changedFiles -gt 0)) { Stop-Gate 2 "#$pr changes no files (an empty branch)" }
        if (-not $AnyAuthor) {
            $me = [string](ConvertFrom-GhJson (Invoke-GhRetry @('api', 'user'))).login
            if ($author -ne $me) { Stop-Gate 2 "#$pr was opened by $author, not ${me}: merging it needs the maintainer's go-ahead (-AnyAuthor)" }
        }
        # Left on by a gate that was killed. This one puts it back if it has to wait too.
        $script:Held = @(if ($info.PSObject.Properties['labels']) { $info.labels | Where-Object { $_ } | ForEach-Object { [string]$_.name } }) -ccontains $script:HeldLabel
        Clear-Hold
        Write-GateLog "head $(Get-ShortSha $headSha) ($headRef -> $baseRef)"

        # The checks the base branch's ruleset requires: each must be among the head's checks.
        $rules = @(ConvertFrom-GhJson (Invoke-GhRetry @('api', "repos/$repo/rules/branches/$baseRef")))
        $required = @($rules | Where-Object { $_ -and $_.type -eq 'required_status_checks' } |
                ForEach-Object { $_.parameters.required_status_checks } | ForEach-Object { [string]$_.context } | Sort-Object -Unique -CaseSensitive)

        # 2 and 3. Checks on the current head, then threads, conflicts and the lock; any change goes round again.
        $clock = [System.Diagnostics.Stopwatch]::StartNew()
        $deadline = $timeoutMin * 60
        $rerunsFile = Join-Path $state "reruns-$key"
        $heavyRecord = Join-Path $state "heavy-$key"
        $greenPolls = 0
        $lockSince = $null
        $lockHolders = ''
        $checkFailures = 0
        while ($true) {
            $now = ConvertFrom-GhJson (Invoke-GhRetry @('pr', 'view', $pr, '--repo', $repo, '--json', 'headRefOid,state'))
            # Auto-merge turned on before the gate may land it first (#5035): GitHub then never says whether it merges
            # cleanly, so nothing below would end the wait.
            if ($now.state -eq 'MERGED') {
                Write-GateLog 'merged'
                return 0
            }
            if ($now.state -eq 'CLOSED') { Stop-Gate 2 "#$pr was closed before it merged" }
            $nowHead = [string]$now.headRefOid
            if ($nowHead -ne $headSha) {
                Write-GateLog "the head moved to $(Get-ShortSha $nowHead); gating that"
                Clear-Hold
                $headSha = $nowHead
                $greenPolls = 0
            }
            # gh pr checks exits non-zero while checks are pending or failing, so its status isn't the answer: its
            # JSON is. "No checks reported" is pending (read again next poll). Anything else with no JSON is GitHub
            # not answering: CHECKS_TRIES of those in a row stop the gate with exit 7, its last error kept.
            $reply = Invoke-Gh @('pr', 'checks', $pr, '--repo', $repo, '--json', 'name,workflow,bucket,startedAt,link')
            # A gh without pr checks --json (an old package) won't answer however often it's asked (#5248).
            if ($reply.Code -ne 0 -and $reply.ErrorText -match 'unknown flag: --json') {
                $ghVersion = (Invoke-Gh @('--version')).Out -split '\r?\n' | Select-Object -First 1
                Stop-Gate 2 "this gh ($ghVersion) has no 'pr checks --json', which the gate reads checks with: install a current gh (winget upgrade GitHub.cli)"
            }
            $rows = @()
            $answered = $true
            try { $rows = @(ConvertFrom-GhJson $reply.Out) } catch { $answered = $false }
            if ($reply.Code -ne 0 -and -not $reply.Out.Trim()) {
                $answered = $reply.ErrorText -match '(?i)no checks reported'
            }
            if ($answered) {
                $checkFailures = 0
            }
            else {
                $checkFailures++
                $rows = @()
                if ($checkFailures -ge $CHECKS_TRIES) {
                    # The first line that says something: gh's usage text after an error ends in a blank line (#5248).
                    $said = @($reply.ErrorText -split '\r?\n' | Where-Object { $_.Trim() }) | Select-Object -First 1
                    Stop-Gate 7 "GitHub didn't answer: gh pr checks $pr -- $(if ($said) { $said } else { 'no message' })"
                }
            }
            $rows = @($rows | Where-Object { $_ })
            # Only the newest run of each check (#4128); check names are compared case-sensitively, as GitHub does.
            $newest = foreach ($group in ($rows | Group-Object -CaseSensitive { "$($_.workflow)/$($_.name)" })) {
                $best = $null
                foreach ($row in $group.Group) {
                    if ($null -eq $best -or [datetime]$row.startedAt -ge [datetime]$best.startedAt) { $best = $row }
                }
                $best
            }
            $newest = @($newest)
            $pending = 0
            $otherPending = 0
            $failed = [System.Collections.Generic.List[object]]::new()
            $names = [System.Collections.Generic.List[string]]::new()
            foreach ($row in $newest) {
                $names.Add([string]$row.name)
                switch ([string]$row.bucket) {
                    { $_ -in 'pass', 'skipping' } { }
                    'pending' {
                        $pending++
                        if ([string]$row.name -cnotin 'benchmark-regression', 'benchmark-second-runner') { $otherPending++ }
                    }
                    default {
                        $workflow = [string]$row.workflow
                        $failed.Add([pscustomobject]@{ Label = "$(if ($workflow) { "$workflow / " })$($row.name)"; Url = [string]$row.link })
                    }
                }
            }
            $missing = @($required | Where-Object { $names -cnotcontains $_ })

            if ($newest.Count -eq 0 -or $pending -gt 0) {
                $greenPolls = 0
                # Heavy Checks' benchmarks, already running when the gate started, are all that's left.
                if ($pending -gt 0 -and $otherPending -eq 0) { Set-Hold }
            }
            elseif ($failed.Count -gt 0) {
                $greenPolls = 0
                # Every failure is classified before anything is rerun: one real failure stops the gate. An
                # aggregate job's failure (CI Success) follows from another job's in the same run, so it's left to
                # that one.
                $runIds = [System.Collections.Generic.List[string]]::new()
                $real = [System.Collections.Generic.List[string]]::new()
                $derived = [System.Collections.Generic.List[object]]::new()
                $failedRuns = @($failed | ForEach-Object { Get-RunId $_.Url })
                foreach ($entry in $failed) {
                    $label = $entry.Label
                    $url = $entry.Url
                    $runId = Get-RunId $url
                    $jobId = Get-JobId $url
                    if (-not $runId -or -not $jobId) {
                        $real.Add("${label}: not an Actions job ($(if ($url) { $url } else { 'no link' }))")
                        continue
                    }
                    $jobLog = Invoke-GhTry @('run', 'view', $runId, '--repo', $repo, '--job', $jobId, '--log-failed') -NoStop
                    # A job cancelled at its timeout has no failed step's log: read the whole job's instead.
                    if ($null -ne $jobLog -and -not $jobLog.Trim()) {
                        $jobLog = Invoke-GhTry @('run', 'view', $runId, '--repo', $repo, '--job', $jobId, '--log') -NoStop
                    }
                    if ($null -eq $jobLog) {
                        $real.Add("${label}: its log couldn't be read ($script:LastError) ($url)")
                        continue
                    }
                    $verdict = (($jobLog | & $classify) -join "`n")
                    switch ($LASTEXITCODE) {
                        0 {
                            Write-GateLog "${label}: $verdict"
                            if ($runId -notin $runIds) { $runIds.Add($runId) }
                        }
                        3 { $derived.Add([pscustomobject]@{ Label = $label; Run = $runId; Url = $url; Verdict = $verdict }) }
                        default { $real.Add("${label}: $verdict ($url)") }
                    }
                }
                foreach ($entry in $derived) {
                    # Another failed job in the same run explains it; alone in its run, it's a real failure.
                    if (@($failedRuns | Where-Object { $_ -eq $entry.Run }).Count -gt 1) {
                        Write-GateLog "$($entry.Label): follows from another failed job in run $($entry.Run)"
                    }
                    else {
                        $real.Add("$($entry.Label): $($entry.Verdict), and no other job in its run failed ($($entry.Url))")
                    }
                }
                if ($real.Count -gt 0) {
                    [Console]::Error.WriteLine("pr-gate #${pr}: failed:")
                    foreach ($item in $real) { [Console]::Error.WriteLine("  $item") }
                    return 1
                }
                $doneReruns = 0
                if (Test-Path -LiteralPath $rerunsFile) {
                    $doneReruns = @([System.IO.File]::ReadAllLines($rerunsFile) | Where-Object { $_ -ceq $headSha }).Count
                }
                if ($doneReruns -ge $maxReruns) {
                    Stop-Gate 1 "head $(Get-ShortSha $headSha) still fails after $doneReruns reruns of its infrastructure failures"
                }
                foreach ($rerunId in $runIds) {
                    Write-GateLog "rerunning the failed jobs of run $rerunId"
                    [void](Invoke-GhRetry @('run', 'rerun', $rerunId, '--repo', $repo, '--failed'))
                }
                [System.IO.File]::AppendAllText($rerunsFile, "$headSha`n")
            }
            elseif ($missing.Count -gt 0) {
                $greenPolls = 0
                Write-GateLog "waiting for required check(s) not reported yet: $($missing -join ' ')"
            }
            else {
                $greenPolls++
                if ($greenPolls -ge 2) {
                    Write-GateLog 'every check passed'
                    # Review threads, every page.
                    $owner, $nameOnly = $repo.Split('/', 2)
                    $query = 'query($owner: String!, $name: String!, $number: Int!, $endCursor: String) {
                      repository(owner: $owner, name: $name) { pullRequest(number: $number) {
                        reviewThreads(first: 100, after: $endCursor) {
                          nodes { isResolved } pageInfo { hasNextPage endCursor } } } } }'
                    $pages = Invoke-GhRetry @('api', 'graphql', '--paginate', '-F', "owner=$owner", '-F', "name=$nameOnly", '-F', "number=$pr", '-f', "query=$query")
                    $unresolved = 0
                    foreach ($page in (Split-JsonDocuments $pages)) {
                        $nodes = @((ConvertFrom-GhJson $page).data.repository.pullRequest.reviewThreads.nodes)
                        $unresolved += @($nodes | Where-Object { $_ -and -not $_.isResolved }).Count
                    }
                    if ($unresolved -ne 0) { Stop-Gate 4 "#$pr has $unresolved unresolved review thread(s)" }

                    $mergeInfo = ConvertFrom-GhJson (Invoke-GhRetry @('pr', 'view', $pr, '--repo', $repo, '--json', 'mergeable,headRefOid'))
                    $mergeable = [string]$mergeInfo.mergeable
                    $mergeHead = [string]$mergeInfo.headRefOid
                    if ($mergeHead -ne $headSha) {
                        Write-GateLog "the head moved to $(Get-ShortSha $mergeHead); gating that"
                        Clear-Hold
                        $headSha = $mergeHead
                        $greenPolls = 0
                    }
                    elseif ($mergeable -eq 'CONFLICTING') {
                        Stop-Gate 5 "#$pr has a merge conflict with $baseRef"
                    }
                    elseif ($mergeable -ne 'MERGEABLE') {
                        Write-GateLog "GitHub hasn't worked out whether it merges cleanly ($(if ($mergeable) { $mergeable } else { 'no answer' })); waiting"
                    }
                    elseif ((Get-HeavyChecks -Pr $pr -Repo $repo -Base $baseRef -HeadRef $headRef -HeadSha $headSha -Record $heavyRecord) -ne 'pass') {
                        # A performance pull request's Heavy Checks run is still to come or still running.
                        Set-Hold
                    }
                    elseif ($NoMerge) {
                        Clear-Hold
                        Write-GateLog 'ready (-NoMerge: not queued)'
                        return 0
                    }
                    else {
                        Clear-Hold
                        $holders = @(@(ConvertFrom-GhJson (Invoke-GhRetry @('pr', 'list', '--repo', $repo, '--state', 'open', '--label', 'merging', '--json', 'number'))) |
                                Where-Object { $_ } | ForEach-Object { [string]$_.number } | Where-Object { $_ -ne $pr })
                        if ($holders.Count -eq 0) { break }
                        # The wait is per holder (#5237): a new one gets the whole wait, not what's left of the last's.
                        $holderKey = ($holders -join ' ')
                        if ($holderKey -cne $lockHolders) {
                            $lockHolders = $holderKey
                            $lockSince = $clock.Elapsed.TotalSeconds
                        }
                        if ($clock.Elapsed.TotalSeconds - $lockSince -ge $script:LockWaitSeconds) {
                            Write-GateLog "#$($holders -join ' #') has held the merging lock for $([int][Math]::Floor($script:LockWaitSeconds / 60)) min; going ahead"
                            break
                        }
                        Write-GateLog "waiting for #$($holders -join ' #') to finish merging (the merging lock)"
                    }
                }
            }
            if ($clock.Elapsed.TotalSeconds -ge $deadline) { Stop-Gate 6 "timed out after $timeoutMin min with $pending check(s) pending" }
            if ($interval -gt 0) { Start-Sleep -Seconds $interval }
        }

        # Merge: take the lock, queue the merge for the head that was checked, and hold the lock until it merges.
        [void](Invoke-GhRetry @('pr', 'edit', $pr, '--repo', $repo, '--add-label', 'merging'))
        $script:Locked = $true
        [void](Invoke-GhRetry @('pr', 'merge', $pr, '--repo', $repo, '--auto', '--squash', '--match-head-commit', $headSha))
        Write-GateLog "ready; auto-merge is on (squash, head $(Get-ShortSha $headSha))"
        $lockClock = [System.Diagnostics.Stopwatch]::StartNew()
        while ($lockClock.Elapsed.TotalSeconds -lt $script:LockMinutes * 60) {
            $nowState = ''
            $answer = Invoke-GhTry @('pr', 'view', $pr, '--repo', $repo, '--json', 'state') -NoStop
            if ($answer) { try { $nowState = [string](ConvertFrom-GhJson $answer).state } catch { $nowState = '' } }
            if ($nowState -eq 'MERGED') {
                Write-GateLog 'merged'
                return 0
            }
            if ($nowState -eq 'CLOSED') { Stop-Gate 2 "#$pr was closed before it merged" }
            if ($interval -gt 0) { Start-Sleep -Seconds $interval }
        }
        Write-GateLog "not merged within $script:LockMinutes min; auto-merge stays on, and the merging lock is released"
        return 0
    }
    finally {
        Invoke-Cleanup
    }
}

$previousEncoding = [Console]::OutputEncoding
try {
    [Console]::OutputEncoding = [System.Text.UTF8Encoding]::new($false)
    $exitCode = Invoke-PrGate
}
catch [GateExit] {
    [Console]::Error.WriteLine("pr-gate: $($_.Exception.Message)")
    $exitCode = $_.Exception.Code
}
finally {
    [Console]::OutputEncoding = $previousEncoding
}
exit $exitCode
