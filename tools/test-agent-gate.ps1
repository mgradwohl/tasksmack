# Tests for the agent merge gate's PowerShell versions in tools/agent/ (#4905, #4134, #4512): pr-gate.ps1,
# classify-failure.ps1 and cancel-superseded.ps1, driven through a fake gh. The twin of
# tests/tools/test_agent_gate_sh.py, which covers the .sh versions with the same cases.
#
# The fake gh is a PowerShell script named in $env:GH: for each call it finds the first scenario rule whose
# patterns all match its arguments, answers with that rule's next answer (the last one repeats), exits with its
# code, and logs the call. So a test states what GitHub answers, in order, and then checks what the gate did:
# whether it merged, reran or stopped, and with which exit code. The tools read gh's JSON themselves (no --jq), so
# the stub only hands back text. Nothing reaches GitHub, and the real gh is never run. Registered in CTest on
# Windows with PowerShell 7; can also run directly with pwsh -File.
#Requires -Version 7
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

$agentDir = Join-Path $PSScriptRoot 'agent'
$gate = Join-Path $agentDir 'pr-gate.ps1'
$classify = Join-Path $agentDir 'classify-failure.ps1'
$cancel = Join-Path $agentDir 'cancel-superseded.ps1'
$pwshExe = Join-Path $PSHOME $(if ($IsWindows) { 'pwsh.exe' } else { 'pwsh' })

$root = Join-Path ([IO.Path]::GetTempPath()) "tasksmack-agent-gate-tests-$([guid]::NewGuid().ToString('N'))"
New-Item -ItemType Directory -Path $root | Out-Null
$stubPath = Join-Path $root 'gh-stub.ps1'
$scenarioPath = Join-Path $root 'scenario.json'
$usedPath = Join-Path $root 'used.json'
$logPath = Join-Path $root 'calls.log'
$statePath = Join-Path $root 'agent-state'

# The fake gh. $args are gh's arguments; the answer's `out` goes to stdout, `err` to stderr.
[IO.File]::WriteAllText($stubPath, @'
$ghArgs = @($args | ForEach-Object { "$_" })
$joined = $ghArgs -join ' '
$rules = @(Get-Content -LiteralPath $env:FAKE_GH_SCENARIO -Raw | ConvertFrom-Json)
$used = Get-Content -LiteralPath $env:FAKE_GH_STATE -Raw | ConvertFrom-Json -AsHashtable
Add-Content -LiteralPath $env:FAKE_GH_LOG -Value (ConvertTo-Json -InputObject $ghArgs -Compress)
for ($index = 0; $index -lt $rules.Count; $index++) {
    $rule = $rules[$index]
    $all = $true
    foreach ($pattern in @($rule.match)) {
        if ($joined -notmatch $pattern) { $all = $false; break }
    }
    if (-not $all) { continue }
    $n = if ($used.ContainsKey("$index")) { [int]$used["$index"] } else { 0 }
    $answers = @($rule.answers)
    $answer = $answers[[Math]::Min($n, $answers.Count - 1)]
    $used["$index"] = $n + 1
    Set-Content -LiteralPath $env:FAKE_GH_STATE -Value (ConvertTo-Json -InputObject $used -Compress)
    if ($answer.PSObject.Properties['err'] -and $answer.err) { Write-Error -Message $answer.err -ErrorAction Continue }
    if ($answer.PSObject.Properties['out']) { Write-Output ([string]$answer.out) }
    $code = 0
    if ($answer.PSObject.Properties['code']) { $code = [int]$answer.code }
    exit $code
}
Write-Error -Message "fake gh: no rule for: $joined" -ErrorAction Continue
exit 99
'@)

$failures = [System.Collections.Generic.List[string]]::new()
$passed = 0
$script:CurrentTest = ''

function Assert-True {
    param([bool]$Condition, [string]$Message)
    if (-not $Condition) { throw $Message }
}

function Assert-Code {
    param($Result, [int]$Expected)
    Assert-True ($Result.Code -eq $Expected) "exit code $($Result.Code), expected $Expected`n--- stdout`n$($Result.Out)`n--- stderr`n$($Result.Err)"
}

function Assert-Contains {
    param([string]$Text, [string]$Needle)
    Assert-True ($Text.Contains($Needle)) "expected [$Needle] in:`n$Text"
}

function Invoke-Test {
    param([string]$Name, [scriptblock]$Body)
    $script:CurrentTest = $Name
    # Each test starts with an empty state folder, as the .sh tests' fresh temp folder does.
    Remove-Item -LiteralPath $statePath -Recurse -Force -ErrorAction SilentlyContinue
    try {
        & $Body
        $script:passed++
    }
    catch {
        $failures.Add("FAIL $Name`n  $($_.Exception.Message -replace "`n", "`n  ")")
    }
}

# ---- Answers ----------------------------------------------------------------------------------------------------
$HEAD = 'a' * 40
$OTHER = 'c' * 40
$ME = 'maintainer'

# A file another process holds open for writing: read sharing read and write, as ReadAllText won't.
function Read-HeldFile {
    param([string]$Path)
    $reader = [IO.StreamReader]::new([IO.File]::Open($Path, 'Open', 'Read', 'ReadWrite'))
    try { $reader.ReadToEnd() } finally { $reader.Dispose() }
}
function New-Answer {
    param([string]$Out = '', [string]$Err = '', [int]$Code = 0)
    @{ out = $Out; err = $Err; code = $Code }
}
function Get-Json {
    param($Value, [int]$Code = 0)
    @{ out = (ConvertTo-Json -InputObject $Value -Depth 10 -Compress); err = ''; code = $Code }
}
function Get-PrView {
    param([hashtable]$Changes = @{})
    $value = [ordered]@{
        state = 'OPEN'; isDraft = $false; headRefName = 'fix/thing'; headRefOid = $HEAD; baseRefName = 'main'
        changedFiles = 3; author = @{ login = $ME }; mergeable = 'MERGEABLE'; isCrossRepository = $false
    }
    foreach ($key in $Changes.Keys) { $value[$key] = $Changes[$key] }
    Get-Json $value
}
function Get-Check {
    param([string]$Bucket, [string]$Name, [int]$Index = 0, [string]$Workflow = 'CI', [string]$Started = '2026-12-08T10:00:00Z', [int]$Run = -1)
    $runId = if ($Run -ge 0) { $Run } else { 100 + $Index }
    @{ bucket = $Bucket; name = $Name; workflow = $Workflow; startedAt = $Started; link = "https://github.com/o/r/actions/runs/$runId/job/$(900 + $Index)" }
}
# gh pr checks' JSON: (bucket, name) pairs, each an Actions job in its own run; exit 8 while any is pending.
function Get-Checks {
    param([string[][]]$Rows)
    $checks = @(for ($i = 0; $i -lt $Rows.Count; $i++) { Get-Check -Bucket $Rows[$i][0] -Name $Rows[$i][1] -Index $i })
    $code = if (@($Rows | Where-Object { $_[0] -eq 'pending' }).Count) { 8 } else { 0 }
    Get-Json $checks -Code $code
}
function Get-Threads {
    param([int[]]$Pages = @(0))
    $out = foreach ($count in $Pages) {
        $nodes = @(for ($i = 0; $i -lt $count; $i++) { @{ isResolved = $false } }) + @(@{ isResolved = $true })
        ConvertTo-Json -InputObject @{ data = @{ repository = @{ pullRequest = @{ reviewThreads = @{ nodes = $nodes; pageInfo = @{ hasNextPage = $false; endCursor = $null } } } } } } -Depth 10 -Compress
    }
    New-Answer -Out ($out -join '')
}

# The scenario of a gate run: what each gh call answers. First matching rule wins, so specific rules come first.
function Get-GateRules {
    param([hashtable[]]$CheckAnswers, [hashtable]$View = $null, [string]$Log = '', [int[]]$Holders = @(), [int[]]$ThreadPages = @(0))
    if (-not $View) { $View = Get-PrView }
    $required = @(@{ type = 'required_status_checks'; parameters = @{ required_status_checks = @(@{ context = 'build' }) } }, @{ type = 'deletion' })
    @(
        @{ match = @('pr view', '--json state$'); answers = @(Get-Json @{ state = 'MERGED' }) }
        @{ match = @('pr view'); answers = @($View) }
        @{ match = @('api user'); answers = @(Get-Json @{ login = $ME }) }
        @{ match = @('rules/branches/main'); answers = @(Get-Json $required) }
        @{ match = @('pr checks'); answers = $CheckAnswers }
        @{ match = @('run view'); answers = @(New-Answer -Out $Log) }
        @{ match = @('run rerun'); answers = @(New-Answer) }
        @{ match = @('api graphql'); answers = @(Get-Threads $ThreadPages) }
        @{ match = @('pr list', 'merging'); answers = @(Get-Json @($Holders | ForEach-Object { @{ number = $_ } })) }
        @{ match = @('pr edit'); answers = @(New-Answer) }
        @{ match = @('pr merge'); answers = @(New-Answer) }
    )
}
function Set-Rule {
    param([hashtable[]]$Rules, [string[]]$Match, [hashtable[]]$Answers)
    foreach ($rule in $Rules) {
        if (($rule.match -join '|') -eq ($Match -join '|')) { $rule.answers = $Answers; return $Rules }
    }
    throw "no rule $($Match -join ' ')"
}

# ---- Running a tool ---------------------------------------------------------------------------------------------
function Invoke-Tool {
    param([string]$Script, [hashtable[]]$Rules = @(), [string[]]$ToolArgs = @(), [string]$StdIn = $null)
    [IO.File]::WriteAllText($scenarioPath, (ConvertTo-Json -InputObject @($Rules) -Depth 10))
    [IO.File]::WriteAllText($usedPath, '{}')
    [IO.File]::WriteAllText($logPath, '')
    $info = [System.Diagnostics.ProcessStartInfo]::new($pwshExe)
    foreach ($a in @('-NoProfile', '-NonInteractive', '-File', $Script) + $ToolArgs) { $info.ArgumentList.Add($a) }
    $info.RedirectStandardOutput = $true
    $info.RedirectStandardError = $true
    $info.RedirectStandardInput = $null -ne $StdIn
    $info.StandardOutputEncoding = [Text.Encoding]::UTF8
    $info.StandardErrorEncoding = [Text.Encoding]::UTF8
    $info.UseShellExecute = $false
    $process = [System.Diagnostics.Process]::Start($info)
    $outTask = $process.StandardOutput.ReadToEndAsync()
    $errTask = $process.StandardError.ReadToEndAsync()
    if ($null -ne $StdIn) {
        $bytes = [Text.UTF8Encoding]::new($false).GetBytes($StdIn)
        $process.StandardInput.BaseStream.Write($bytes, 0, $bytes.Length)
        $process.StandardInput.Close()
    }
    if (-not $process.WaitForExit(90000)) {
        $process.Kill($true)
        throw "$Script ran for over 90 s"
    }
    $process.WaitForExit()
    [pscustomobject]@{ Code = $process.ExitCode; Out = $outTask.Result; Err = $errTask.Result }
}

function Invoke-Gate {
    param([hashtable[]]$Rules, [string[]]$More, [string]$Minutes = '1')
    Invoke-Tool -Script $gate -Rules $Rules -ToolArgs (@('-Repo', 'o/r', '-Interval', '0', '-Timeout', $Minutes) + $More)
}

function Get-Calls {
    @(Get-Content -LiteralPath $logPath | Where-Object { $_ } | ForEach-Object { (@($_ | ConvertFrom-Json) -join ' ') })
}
function Test-Called {
    param([string[]]$Words)
    foreach ($call in Get-Calls) {
        if (@($Words | Where-Object { -not $call.Contains($_) }).Count -eq 0) { return $true }
    }
    return $false
}
function Get-CallCount {
    param([string]$Word)
    @(Get-Calls | Where-Object { $_.Contains($Word) }).Count
}

$saved = @{}
foreach ($name in 'GH', 'FAKE_GH_SCENARIO', 'FAKE_GH_STATE', 'FAKE_GH_LOG', 'TASKSMACK_AGENT_STATE', 'TASKSMACK_AGENT_RETRY_SLEEP', 'TASKSMACK_GATE_LOCK_SECONDS') {
    $saved[$name] = [Environment]::GetEnvironmentVariable($name)
}
try {
    $env:GH = $stubPath
    $env:FAKE_GH_SCENARIO = $scenarioPath
    $env:FAKE_GH_STATE = $usedPath
    $env:FAKE_GH_LOG = $logPath
    $env:TASKSMACK_AGENT_STATE = $statePath
    $env:TASKSMACK_AGENT_RETRY_SLEEP = '0'

    # ---- pr-gate.ps1 --------------------------------------------------------------------------------------------
    Invoke-Test 'green with no threads queues the merge for the checked head' {
        $r = Invoke-Gate (Get-GateRules @((Get-Checks @(@('pass', 'build'), @('skipping', 'docs'))))) '4900'
        Assert-Code $r 0
        Assert-True (Test-Called 'pr merge', '4900', '--auto', '--squash', "--match-head-commit $HEAD") 'no merge call for the head'
        Assert-True (-not (Test-Called '--admin')) 'used --admin'
    }
    Invoke-Test 'it holds the merging lock until the merge' {
        $r = Invoke-Gate (Get-GateRules @(Get-Checks @(, @('pass', 'build')))) '4900'
        Assert-Code $r 0
        $calls = Get-Calls
        $add = [array]::FindIndex($calls, [Predicate[string]] { param($c) $c.Contains('--add-label merging') })
        $merge = [array]::FindIndex($calls, [Predicate[string]] { param($c) $c.Contains('pr merge') })
        $remove = [array]::FindIndex($calls, [Predicate[string]] { param($c) $c.Contains('--remove-label merging') })
        Assert-True ($add -ge 0 -and $add -lt $merge -and $merge -lt $remove) "lock order add=$add merge=$merge remove=$remove"
        Assert-Contains $r.Out 'merged'
    }
    Invoke-Test "it waits for another pull request's merging lock" {
        $rules = Get-GateRules @(Get-Checks @(, @('pass', 'build')))
        $rules = Set-Rule $rules @('pr list', 'merging') @((Get-Json @(@{ number = 4901 })), (Get-Json @(@{ number = 4900 }, @{ number = 4901 })), (Get-Json @()))
        $r = Invoke-Gate $rules '4900'
        Assert-Code $r 0
        Assert-Contains $r.Out 'waiting for #4901'
        Assert-True ((Get-CallCount 'pr list') -eq 3) "pr list called $(Get-CallCount 'pr list') times"
    }
    Invoke-Test 'a new holder of the merging lock gets the whole wait' {
        # #5237: the wait was timed from the first holder, so a second one that took the lock later got only what was
        # left of it. Each poll is a second apart and the wait is 4: #4901 holds it for about 3 polls, then #4902 for 4
        # more, crossing the original deadline (4 s after #4901 first appeared) before the lock is released.
        $rules = Get-GateRules @(Get-Checks @(, @('pass', 'build')))
        $holder = { param($n) Get-Json @(@{ number = $n }) }
        $rules = Set-Rule $rules @('pr list', 'merging') @((& $holder 4901), (& $holder 4901), (& $holder 4901), (& $holder 4902), (& $holder 4902), (& $holder 4902), (& $holder 4902), (Get-Json @()))
        $env:TASKSMACK_GATE_LOCK_SECONDS = '4'
        try { $r = Invoke-Tool -Script $gate -Rules $rules -ToolArgs '-Repo', 'o/r', '-Interval', '1', '-Timeout', '1', '4900' }
        finally { $env:TASKSMACK_GATE_LOCK_SECONDS = $null }
        Assert-Code $r 0
        Assert-Contains $r.Out 'waiting for #4902'
        Assert-True (-not $r.Out.Contains('going ahead')) 'went ahead of the second holder'
        Assert-True ((Get-CallCount 'pr list') -eq 8) "pr list called $(Get-CallCount 'pr list') times"
    }
    Invoke-Test 'a holder that keeps the merging lock is gone ahead of' {
        $rules = Set-Rule (Get-GateRules @(Get-Checks @(, @('pass', 'build')))) @('pr list', 'merging') @(Get-Json @(@{ number = 4901 }))
        $env:TASKSMACK_GATE_LOCK_SECONDS = '0'
        try { $r = Invoke-Gate $rules '4900' }
        finally { $env:TASKSMACK_GATE_LOCK_SECONDS = $null }
        Assert-Code $r 0
        Assert-Contains $r.Out '#4901 has held the merging lock'
        Assert-True (Test-Called 'pr merge') 'no merge'
    }
    Invoke-Test '-NoMerge only reports' {
        $r = Invoke-Gate (Get-GateRules @(Get-Checks @(, @('pass', 'build')))) '-NoMerge', '4900'
        Assert-Code $r 0
        Assert-Contains $r.Out 'ready'
        Assert-True (-not (Test-Called 'pr merge')) 'merged'
        Assert-True (-not (Test-Called 'pr edit')) 'edited labels'
    }
    Invoke-Test 'it waits for pending checks' {
        $answers = @((Get-Checks @(, @('pending', 'build'))), (Get-Checks @(, @('pending', 'build'))), (Get-Checks @(, @('pass', 'build'))))
        $r = Invoke-Gate (Get-GateRules $answers) '4900'
        Assert-Code $r 0
        Assert-True (Test-Called 'pr merge') 'did not merge'
    }
    Invoke-Test 'green must be seen twice' {
        # The second poll finds a workflow that registered late, and it's still running.
        $answers = @((Get-Checks @(, @('pass', 'build'))), (Get-Checks @(@('pass', 'build'), @('pending', 'arm64'))), (Get-Checks @(@('pass', 'build'), @('pass', 'arm64'))))
        $r = Invoke-Gate (Get-GateRules $answers) '4900'
        Assert-Code $r 0
        Assert-True ((Get-CallCount 'pr checks') -eq 4) "pr checks called $(Get-CallCount 'pr checks') times"
    }
    Invoke-Test 'a required check not reported yet is waited for' {
        $r = Invoke-Gate (Get-GateRules @(Get-Checks @(, @('pass', 'lint')))) '4900' -Minutes '0'
        Assert-Code $r 6
        Assert-Contains $r.Out 'not reported yet: build'
        Assert-True (-not (Test-Called 'pr merge')) 'merged'
    }
    Invoke-Test 'only the newest run of each check counts' {
        $older = Get-Check 'fail' 'build' 0 -Started '2026-12-08T09:00:00Z'
        $newer = Get-Check 'pass' 'build' 1 -Started '2026-12-08T10:00:00Z'
        $cancelled = Get-Check 'cancel' 'lint' 2 -Started '2026-12-08T09:30:00Z'
        $relint = Get-Check 'pass' 'lint' 3 -Started '2026-12-08T09:45:00Z'
        $r = Invoke-Gate (Get-GateRules @(Get-Json @($newer, $cancelled, $older, $relint))) '4900'
        Assert-Code $r 0
        Assert-True (-not (Test-Called 'run view')) 'read a log'
    }
    Invoke-Test 'an empty workflow field keeps the link' {
        $row = Get-Check 'fail' 'osv-scanner' 0 -Workflow ''
        $row.link = 'https://github.com/o/r/security/code-scanning'
        $r = Invoke-Gate (Get-GateRules @(Get-Json @($row, (Get-Check 'pass' 'build' 1)))) '4900'
        Assert-Code $r 1
        Assert-Contains $r.Err 'osv-scanner: not an Actions job (https://github.com/o/r/security/code-scanning)'
    }
    Invoke-Test 'no checks yet is pending, not green' {
        $r = Invoke-Gate (Get-GateRules @((New-Answer -Err "no checks reported on the 'fix/thing' branch" -Code 1))) '4900' -Minutes '0'
        Assert-Code $r 6
        Assert-True (-not (Test-Called 'pr merge')) 'merged'
    }
    Invoke-Test 'a checks read GitHub keeps failing is GitHub unreachable, not pending' {
        $r = Invoke-Gate (Get-GateRules @((New-Answer -Err 'HTTP 502: Bad Gateway (https://api.github.com/graphql)' -Code 1))) '4900'
        Assert-Code $r 7
        Assert-Contains $r.Err 'HTTP 502'
        Assert-True (-not (Test-Called 'pr merge')) 'merged'
    }
    Invoke-Test 'a gh without pr checks --json stops at once and says so' {
        # #5248: an old gh has no pr checks --json; asking again can't help, and the usage text it prints ends in a
        # blank line, which left the old message empty.
        $answer = New-Answer -Err "unknown flag: --json`n`nUsage:  gh pr checks [<number>] [flags]`n`n" -Code 1
        $rules = @(@{ match = @('--version'); answers = @(New-Answer -Out "gh version 2.46.0 (2025-12-13 Ubuntu 2.46.0-4)`n") }) + (Get-GateRules @($answer))
        $r = Invoke-Gate $rules '4900'
        Assert-Code $r 2
        Assert-Contains $r.Err 'gh version 2.46.0'
        Assert-Contains $r.Err "pr checks --json"
        Assert-Contains $r.Err 'winget upgrade GitHub.cli'
        Assert-True (@(Get-Calls | Where-Object { $_.Contains('pr checks') }).Count -eq 1) 'asked for the checks more than once'
        Assert-True (-not (Test-Called 'pr merge')) 'merged'
    }
    Invoke-Test 'an unanswered checks read keeps the first line that says something' {
        $r = Invoke-Gate (Get-GateRules @((New-Answer -Err "`nHTTP 502: Bad Gateway`nsome detail`n`n" -Code 1))) '4900'
        Assert-Code $r 7
        Assert-Contains $r.Err '-- HTTP 502: Bad Gateway'
    }
    Invoke-Test 'one failed checks read among answers is retried' {
        $answers = @((New-Answer -Err 'HTTP 502: Bad Gateway' -Code 1), (Get-Checks @(, @('pass', 'build'))))
        $r = Invoke-Gate (Get-GateRules $answers) '4900'
        Assert-Code $r 0
        Assert-True (Test-Called 'pr merge') 'did not merge'
    }
    Invoke-Test 'checks whose names differ only in case are told apart' {
        # A failing optional lint and a newer passing Lint: grouped case-insensitively, the pass would hide the failure.
        $rows = @((Get-Check 'pass' 'build' 0), (Get-Check 'fail' 'lint' 1 -Started '2026-12-08T09:00:00Z'), (Get-Check 'pass' 'Lint' 2 -Started '2026-12-08T11:00:00Z'))
        $log = "lint`tRun`t2026-12-08T10:00:00Z [  FAILED  ] LintTest.Style`n"
        $r = Invoke-Gate (Get-GateRules @(Get-Json $rows) -Log $log) '4900'
        Assert-Code $r 1
        Assert-True (-not (Test-Called 'pr merge')) 'merged'
    }
    Invoke-Test 'a real failure stops without a rerun' {
        $log = "build`tTest`t2026-12-08T10:00:00Z [  FAILED  ] SensorHomesTest.Places`n"
        $r = Invoke-Gate (Get-GateRules @(Get-Checks @(@('pass', 'lint'), @('fail', 'build'))) -Log $log) '4900'
        Assert-Code $r 1
        Assert-Contains $r.Err 'SensorHomesTest'
        Assert-True (-not (Test-Called 'run rerun')) 'reran'
        Assert-True (-not (Test-Called 'pr merge')) 'merged'
    }
    Invoke-Test "a log that can't be read is a failure, not a rerun" {
        $rules = Get-GateRules @(Get-Checks @(, @('fail', 'build')))
        $rules = Set-Rule $rules @('run view') @((New-Answer -Err "failed to get run log: log not found`n" -Code 1))
        $r = Invoke-Gate $rules '4900'
        Assert-Code $r 1
        Assert-Contains $r.Err "couldn't be read"
        Assert-True (-not (Test-Called 'run rerun')) 'reran'
    }
    Invoke-Test 'an infrastructure failure is rerun, then merged' {
        $log = "arm64`tSetup`t2026-12-08T10:00:00Z ##[error]The runner has received a shutdown signal.`n"
        $answers = @((Get-Checks @(, @('fail', 'build'))), (Get-Checks @(, @('pending', 'build'))), (Get-Checks @(, @('pass', 'build'))))
        $r = Invoke-Gate (Get-GateRules $answers -Log $log) '4900'
        Assert-Code $r 0
        Assert-True (Test-Called 'run rerun', '100', '--failed') 'no rerun of run 100'
        Assert-True (Test-Called 'pr merge') 'did not merge'
    }
    Invoke-Test 'an empty failed log reads the whole job' {
        # A job cancelled at its timeout: --log-failed is empty, and the whole log says why.
        $rules = Get-GateRules @((Get-Checks @(, @('fail', 'build'))), (Get-Checks @(, @('pass', 'build'))))
        $rules = @(
            @{ match = @('run view', '--log-failed'); answers = @(New-Answer) }
            @{ match = @('run view', '--log'); answers = @(New-Answer -Out "docs`tInstall`tt ##[error]The operation was canceled.`n") }
        ) + $rules
        $r = Invoke-Gate $rules '4900'
        Assert-Code $r 0
        Assert-True (Test-Called 'run rerun', '100', '--failed') 'no rerun of run 100'
    }
    Invoke-Test 'the aggregate job follows the flake in its run' {
        $flake = Get-Check 'fail' 'build' 0 -Run 100
        $aggregate = Get-Check 'fail' 'CI Success' 1 -Run 100
        $rules = Get-GateRules @((Get-Json @($flake, $aggregate)), (Get-Checks @(, @('pass', 'build'))))
        $rules = @(
            @{ match = @('run view', '--job 900'); answers = @(New-Answer -Out "b`tSetup`tt ##[error]The runner has received a shutdown signal.`n") }
            @{ match = @('run view', '--job 901'); answers = @(New-Answer -Out "s`tCheck`tt X Linux debug build did not succeed: failure`n") }
        ) + $rules
        $r = Invoke-Gate $rules '4900'
        Assert-Code $r 0
        Assert-True (Test-Called 'run rerun', '100', '--failed') 'no rerun of run 100'
        Assert-Contains $r.Out 'follows from another failed job'
    }
    Invoke-Test 'an aggregate failing alone is real' {
        $log = "s`tCheck`tt X Documentation hygiene did not succeed: failure`n"
        $r = Invoke-Gate (Get-GateRules @(Get-Checks @(@('pass', 'build'), @('fail', 'CI Success'))) -Log $log) '4900'
        Assert-Code $r 1
        Assert-Contains $r.Err 'no other job in its run failed'
        Assert-True (-not (Test-Called 'run rerun')) 'reran'
    }
    Invoke-Test 'reruns stop at the limit' {
        $log = "x`ty`t2026-12-08T10:00:00Z Could not resolve host: github.com`n"
        $r = Invoke-Gate (Get-GateRules @(Get-Checks @(, @('fail', 'build'))) -Log $log) '-MaxReruns', '2', '4900'
        Assert-Code $r 1
        Assert-Contains $r.Err 'after 2 reruns'
        Assert-True ((Get-CallCount 'run rerun') -eq 2) "reran $(Get-CallCount 'run rerun') times"
        Assert-True (-not (Test-Called 'pr merge')) 'merged'
    }
    Invoke-Test 'one real failure among flakes reruns nothing' {
        $rules = Get-GateRules @(Get-Checks @(@('fail', 'arm64'), @('fail', 'build')))
        $rules = Set-Rule $rules @('run view') @((New-Answer -Out "x`tSetup`tt No space left on device`n"), (New-Answer -Out "x`tBuild`tt src/a.cpp:1:2: error: boom`n"))
        $r = Invoke-Gate $rules '4900'
        Assert-Code $r 1
        Assert-True (-not (Test-Called 'run rerun')) 'reran'
    }
    Invoke-Test 'unresolved threads block the merge, on any page' {
        $r = Invoke-Gate (Get-GateRules @(Get-Checks @(, @('pass', 'build'))) -ThreadPages 0, 2) '4900'
        Assert-Code $r 4
        Assert-Contains $r.Err '2 unresolved'
        Assert-True (Test-Called 'api graphql', '--paginate', 'endCursor') 'did not paginate'
        Assert-True (-not (Test-Called 'pr merge')) 'merged'
    }
    Invoke-Test 'a conflict blocks the merge' {
        $r = Invoke-Gate (Get-GateRules @(Get-Checks @(, @('pass', 'build'))) -View (Get-PrView @{ mergeable = 'CONFLICTING' })) '4900'
        Assert-Code $r 5
        Assert-True (-not (Test-Called 'pr merge')) 'merged'
    }
    Invoke-Test 'an unknown mergeable state is waited for' {
        $rules = Get-GateRules @(Get-Checks @(, @('pass', 'build')))
        # pr view answers, in order: the refusal checks, two polls' head reads, then the merge-time read.
        $rules = Set-Rule $rules @('pr view') @((Get-PrView), (Get-PrView), (Get-PrView), (Get-PrView @{ mergeable = 'UNKNOWN' }), (Get-PrView), (Get-PrView))
        $r = Invoke-Gate $rules '4900'
        Assert-Code $r 0
        Assert-Contains $r.Out "hasn't worked out"
        $r = Invoke-Gate (Get-GateRules @(Get-Checks @(, @('pass', 'build'))) -View (Get-PrView @{ mergeable = 'UNKNOWN' })) '4900' -Minutes '0'
        Assert-Code $r 6
        Assert-True (-not (Test-Called 'pr merge')) 'merged'
    }
    Invoke-Test 'a pull request auto-merge lands while the gate waits ends the gate' {
        # GitHub works out mergeable for an open pull request only, so a merged one reads UNKNOWN for good (#5035).
        foreach ($bucket in 'pending', 'pass') {
            $rules = Get-GateRules @(Get-Checks @(, @($bucket, 'build')))
            $rules = Set-Rule $rules @('pr view') @((Get-PrView), (Get-PrView), (Get-PrView @{ state = 'MERGED'; mergeable = 'UNKNOWN' }))
            $r = Invoke-Gate $rules '4900'
            Assert-Code $r 0
            Assert-Contains $r.Out 'merged'
            Assert-True (-not (Test-Called 'pr merge')) 'queued a merge for a merged pull request'
        }
    }
    Invoke-Test 'a pull request closed while the gate waits stops the gate' {
        $rules = Get-GateRules @(Get-Checks @(, @('pending', 'build')))
        $rules = Set-Rule $rules @('pr view') @((Get-PrView), (Get-PrView), (Get-PrView @{ state = 'CLOSED' }))
        $r = Invoke-Gate $rules '4900'
        Assert-Code $r 2
        Assert-Contains $r.Err 'closed before it merged'
    }
    Invoke-Test 'a push after the checks passed is gated again' {
        $rules = Get-GateRules @(Get-Checks @(, @('pass', 'build')))
        $rules = Set-Rule $rules @('pr view') @((Get-PrView), (Get-PrView), (Get-PrView), (Get-PrView @{ headRefOid = $OTHER }))
        $r = Invoke-Gate $rules '4900'
        Assert-Code $r 0
        Assert-Contains $r.Out 'head moved to cccccccc'
        Assert-True (Test-Called 'pr merge', "--match-head-commit $OTHER") 'did not merge the new head'
        Assert-True (-not (Test-Called 'pr merge', "--match-head-commit $HEAD")) 'merged the old head'
    }
    Invoke-Test 'it refuses what it must not gate' {
        $cases = [ordered]@{
            'not open'                = Get-PrView @{ state = 'CLOSED' }
            'draft'                   = Get-PrView @{ isDraft = $true }
            'never gate main'         = Get-PrView @{ headRefName = 'main'; baseRefName = 'release/0.11' }
            'never gate main '        = Get-PrView @{ headRefName = 'release/0.11' }
            'empty branch'            = Get-PrView @{ changedFiles = 0 }
            'opened by renovate[bot]' = Get-PrView @{ author = @{ login = 'renovate[bot]' } }
        }
        foreach ($message in $cases.Keys) {
            $r = Invoke-Gate (Get-GateRules @(Get-Checks @(, @('pass', 'build'))) -View $cases[$message]) '4900'
            Assert-True ($r.Code -eq 2) "$message : exit $($r.Code)"
            Assert-Contains $r.Err $message.Trim()
            Assert-True (-not (Test-Called 'pr checks')) "$message : read checks"
            Assert-True (-not (Test-Called 'pr merge')) "$message : merged"
        }
    }
    Invoke-Test "-AnyAuthor gates someone else's pull request" {
        $rules = Get-GateRules @(Get-Checks @(, @('pass', 'build'))) -View (Get-PrView @{ author = @{ login = 'renovate[bot]' } })
        $r = Invoke-Gate $rules '-AnyAuthor', '4900'
        Assert-Code $r 0
        Assert-True (-not (Test-Called 'api user')) 'asked who is signed in'
        Assert-True (Test-Called 'pr merge') 'did not merge'
    }
    $pidFile = Join-Path $statePath 'gate-o_r-4900.pid'
    Invoke-Test 'one gate per pull request' {
        New-Item -ItemType Directory -Path $statePath -Force | Out-Null
        # A live gate holds its PID file open, unshared for writing: the holder does the same.
        $holder = Join-Path $root 'pr-gate-holder.ps1'
        [IO.File]::WriteAllText($holder, @"
`$s = [IO.File]::Open('$($pidFile -replace "'", "''")', 'OpenOrCreate', 'ReadWrite', `$(if (`$IsWindows) { 'Read' } else { 'None' }))
`$b = [Text.Encoding]::ASCII.GetBytes("`$PID``n"); `$s.SetLength(0); `$s.Write(`$b, 0, `$b.Length); `$s.Flush()
Start-Sleep -Seconds 60
"@)
        # The path is quoted: a temp folder under a profile with a space in its name must still work.
        $sleeper = Start-Process -FilePath $pwshExe -ArgumentList "-NoProfile -File `"$holder`"" -PassThru -WindowStyle Hidden
        try {
            $held = [Diagnostics.Stopwatch]::StartNew()
            while ($held.Elapsed.TotalSeconds -lt 20 -and -not ((Test-Path -LiteralPath $pidFile) -and (Read-HeldFile $pidFile).Trim() -eq "$($sleeper.Id)")) {
                Start-Sleep -Milliseconds 100
            }
            $r = Invoke-Gate (Get-GateRules @(Get-Checks @(, @('pass', 'build')))) '4900'
            Assert-Code $r 3
            Assert-Contains $r.Err 'already running'
            Assert-True (-not (Test-Called 'pr merge')) 'merged'
            Assert-True ((Read-HeldFile $pidFile).Trim() -eq "$($sleeper.Id)") "the holder's PID file was touched"
        }
        finally {
            $sleeper.Kill()
            $sleeper.WaitForExit()
            Remove-Item -LiteralPath $pidFile -Force -ErrorAction SilentlyContinue
        }
    }
    Invoke-Test 'a PID file nothing holds is taken over, whatever PID it names' {
        New-Item -ItemType Directory -Path $statePath -Force | Out-Null
        $dead = Start-Process -FilePath $pwshExe -ArgumentList '-NoProfile', '-Command', 'exit 0' -PassThru -WindowStyle Hidden
        $dead.WaitForExit()
        $sleeper = Start-Process -FilePath $pwshExe -ArgumentList '-NoProfile', '-Command', 'Start-Sleep -Seconds 60' -PassThru -WindowStyle Hidden
        try {
            foreach ($id in $dead.Id, $sleeper.Id) {
                [IO.File]::WriteAllText($pidFile, "$id`n")
                $r = Invoke-Gate (Get-GateRules @(Get-Checks @(, @('pass', 'build')))) '4900'
                Assert-True ($r.Code -eq 0) "PID $id : exit $($r.Code)`n$($r.Err)"
                Assert-True (-not (Test-Path -LiteralPath $pidFile)) "PID $id : the PID file is still there"
            }
        }
        finally {
            $sleeper.Kill()
            $sleeper.WaitForExit()
        }
    }
    Invoke-Test 'an API failure is retried and never merges' {
        $rules = Get-GateRules @(Get-Checks @(, @('pass', 'build')))
        $rules = Set-Rule $rules @('pr view') @((New-Answer -Err "HTTP 502`n" -Code 1), (New-Answer -Code 1), (Get-PrView))
        $r = Invoke-Gate $rules '4900'
        Assert-Code $r 0
        $rules = Get-GateRules @(Get-Checks @(, @('pass', 'build')))
        $rules = Set-Rule $rules @('api graphql') @((New-Answer -Err "connection reset`n" -Code 1))
        $r = Invoke-Gate $rules '4900'
        Assert-Code $r 7
        Assert-Contains $r.Err 'connection reset'
        Assert-True (-not (Test-Called 'pr merge')) 'merged'
    }
    Invoke-Test "an answer that can't change stops at once" {
        $rules = Get-GateRules @(Get-Checks @(, @('pass', 'build')))
        $rules = Set-Rule $rules @('pr view') @((New-Answer -Err "GraphQL: Could not resolve to a PullRequest with the number of 4900.`n" -Code 1))
        $r = Invoke-Gate $rules '4900'
        Assert-Code $r 2
        Assert-Contains $r.Err 'Could not resolve'
        Assert-True ((Get-CallCount 'pr view') -eq 1) "pr view called $(Get-CallCount 'pr view') times"
    }
    Invoke-Test 'it times out while checks are pending' {
        $r = Invoke-Gate (Get-GateRules @(Get-Checks @(, @('pending', 'build')))) '4900' -Minutes '0'
        Assert-Code $r 6
        Assert-Contains $r.Err 'timed out'
        Assert-True (-not (Test-Called 'pr merge')) 'merged'
    }
    Invoke-Test 'usage errors' {
        foreach ($toolArgs in @(@(), @('abc'), @('1', '2'), @('-Bogus', '1'), @('-MaxReruns', 'x', '1'))) {
            $r = Invoke-Tool -Script $gate -ToolArgs (@('-Repo', 'o/r') + $toolArgs)
            Assert-True ($r.Code -eq 2) "[$($toolArgs -join ' ')] : exit $($r.Code)`n$($r.Err)"
        }
    }

    # ---- pr-gate.ps1: the benchmark rule for a `performance` pull request (#4962, D4) ---------------------------
    function Get-HeavyRun {
        param([string]$Sha, [int]$Id, [string]$Status = 'completed', [string]$When = '2026-12-08T10:00:00Z')
        @{ databaseId = $Id; headSha = $Sha; status = $Status; createdAt = $When; url = "https://x/runs/$Id" }
    }
    $formatOnly = @(, @('src/UI/Format.h', 'b1'))
    # $Runs: the successive answers of `run list`. $Jobs: run id -> its benchmark jobs' conclusions (default: the
    # regression job passed). $OwnNow and $OwnThen: the pull request's own (file, blob) changes at HEAD and OTHER.
    function Get-PerfRules {
        param([object[]]$Runs, [hashtable]$Jobs = @{}, [string]$Relation = 'ahead', [object[]]$OwnNow = $formatOnly,
            [object[]]$OwnThen = $formatOnly, [string[]]$Labels = @('performance'))
        $ids = @($Runs | ForEach-Object { @($_) } | Where-Object { $_ } | ForEach-Object { [int]$_.databaseId } | Sort-Object -Unique)
        $jobRules = @(foreach ($id in $ids) {
                $verdict = if ($Jobs.ContainsKey($id)) { $Jobs[$id] } else { @{ 'benchmark-regression' = 'success' } }
                $list = @($verdict.Keys | ForEach-Object { @{ name = $_; conclusion = $verdict[$_] } }) + @(@{ name = 'coverage'; conclusion = 'failure' })
                @{ match = @("run view $id", '--json jobs'); answers = @(Get-Json @{ jobs = $list }) }
            })
        $diff = { param($files) Get-Json @{ files = @($files | ForEach-Object { @{ filename = $_[0]; sha = $_[1] } }) } }
        @(
            @{ match = @('pr view', '--json labels'); answers = @(Get-Json @{ labels = @($Labels | ForEach-Object { @{ name = $_ } }) }) }
            @{ match = @('run list', 'heavy-checks\.yml'); answers = @($Runs | ForEach-Object { Get-Json @($_) }) }
        ) + $jobRules + @(
            @{ match = @('workflow run', 'heavy-checks\.yml'); answers = @(New-Answer) }
            @{ match = @('api', "compare/$OTHER\.\.\.$HEAD"); answers = @(Get-Json @{ status = $Relation }) }
            @{ match = @('api', "compare/main\.\.\.$HEAD"); answers = @(& $diff $OwnNow) }
            @{ match = @('api', "compare/main\.\.\.$OTHER"); answers = @(& $diff $OwnThen) }
        ) + @(Get-GateRules @(Get-Checks @(, @('pass', 'build'))))
    }
    Invoke-Test 'performance: no label needs no Heavy Checks run' {
        $r = Invoke-Gate (Get-PerfRules -Runs @(, @()) -Labels @('bug')) '4900'
        Assert-Code $r 0
        Assert-True (-not (Test-Called 'run list')) 'read Heavy Checks runs'
        Assert-True (Test-Called 'pr merge') 'no merge'
    }
    Invoke-Test 'performance: benchmarks that passed on the head merge whatever else the run failed' {
        $r = Invoke-Gate (Get-PerfRules -Runs @(, @(Get-HeavyRun $HEAD 501))) '4900'
        Assert-Code $r 0
        Assert-Contains $r.Out 'benchmarks passed on this head'
        Assert-True ((Get-CallCount 'workflow run') -eq 0) 'dispatched a run'
        Assert-True (Test-Called 'pr merge') 'no merge'
    }
    Invoke-Test 'performance: benchmarks that failed on the head are a real failure' {
        foreach ($jobs in @(@{ 'benchmark-regression' = 'failure' }, @{ 'benchmark-regression' = 'success'; 'benchmark-second-runner' = 'failure' })) {
            $r = Invoke-Gate (Get-PerfRules -Runs @(, @(Get-HeavyRun $HEAD 501)) -Jobs @{ 501 = $jobs }) '4900'
            Assert-Code $r 1
            Assert-Contains $r.Err 'benchmarks failed on head'
            Assert-True (-not (Test-Called 'pr merge')) 'merged'
        }
    }
    Invoke-Test "performance: a run that skipped the benchmarks doesn't count" {
        $runs = @(@(Get-HeavyRun $HEAD 501), @((Get-HeavyRun $HEAD 502 -When '2026-12-08T11:00:00Z'), (Get-HeavyRun $HEAD 501)))
        $r = Invoke-Gate (Get-PerfRules -Runs $runs -Jobs @{ 501 = @{ 'benchmark-regression' = 'skipped' } }) '4900'
        Assert-Code $r 0
        Assert-True ((Get-CallCount 'workflow run') -eq 1) "dispatched $(Get-CallCount 'workflow run') times"
        Assert-True (Test-Called 'pr merge') 'no merge'
    }
    function Get-LabelCalls {
        (@(Get-Calls | Where-Object { $_ -match '^pr (edit|merge) ' } | ForEach-Object { $_ -match '--(?:add|remove)-label .+$' ? $Matches[0] : 'merge' }) -join ' | ')
    }
    $merging = '--add-label merging | merge | --remove-label merging'
    $hold = '--add-label held by gate | --remove-label held by gate'
    Invoke-Test 'held by gate: on once, until the wait for Heavy Checks ends' {
        $running = Get-HeavyRun $HEAD 501 -Status 'in_progress'
        $rules = Get-PerfRules -Runs @(@($running), @($running), @(Get-HeavyRun $HEAD 501))
        # The label starts checks of its own, which is no reason to take it off again.
        $green = Get-Checks @(, @('pass', 'build'))
        $rules = Set-Rule $rules @('pr checks') @($green, $green, (Get-Checks @(@('pass', 'build'), @('pending', 'revert-guard'))), $green)
        $r = Invoke-Gate $rules '4900'
        Assert-Code $r 0
        Assert-True ((Get-LabelCalls) -eq "$hold | $merging") "label calls: $(Get-LabelCalls)"
    }
    Invoke-Test 'held by gate: off when the benchmarks fail' {
        $runs = @(@(Get-HeavyRun $HEAD 501 -Status 'in_progress'), @(Get-HeavyRun $HEAD 501))
        $r = Invoke-Gate (Get-PerfRules -Runs $runs -Jobs @{ 501 = @{ 'benchmark-regression' = 'failure' } }) '4900'
        Assert-Code $r 1
        Assert-True ((Get-LabelCalls) -eq $hold) "label calls: $(Get-LabelCalls)"
    }
    Invoke-Test "held by gate: benchmarks already running when it starts, once they're all that's left" {
        $answers = @(
            (Get-Checks @(@('pending', 'build'), @('pending', 'benchmark-regression')))
            (Get-Checks @(@('pass', 'build'), @('pending', 'benchmark-regression')))
            (Get-Checks @(@('pass', 'build'), @('pass', 'benchmark-regression')))
        )
        $rules = Set-Rule (Get-PerfRules -Runs @(, @(Get-HeavyRun $HEAD 501))) @('pr checks') $answers
        $r = Invoke-Gate $rules '4900'
        Assert-Code $r 0
        Assert-True ((Get-LabelCalls) -eq "$hold | $merging") "label calls: $(Get-LabelCalls)"
        $calls = Get-Calls
        $on = [array]::FindIndex($calls, [Predicate[string]] { param($c) $c.Contains('--add-label held by gate') })
        Assert-True (@($calls[0..$on] | Where-Object { $_.Contains('pr checks') }).Count -eq 2) "held while CI's own checks ran"
    }
    Invoke-Test 'held by gate: off when the head moves' {
        $rules = Get-PerfRules -Runs @(@(Get-HeavyRun $HEAD 501 -Status 'in_progress'), @(Get-HeavyRun $OTHER 502))
        # The gate's first look, then one per poll and one more when green: the head moves after the hold.
        $rules = Set-Rule $rules @('pr view') @((Get-PrView), (Get-PrView), (Get-PrView), (Get-PrView), (Get-PrView @{ headRefOid = $OTHER }))
        $r = Invoke-Gate $rules '4900'
        Assert-Code $r 0
        Assert-Contains $r.Out 'the head moved to'
        Assert-True ((Get-LabelCalls) -eq "$hold | $merging") "label calls: $(Get-LabelCalls)"
    }
    Invoke-Test "held by gate: one that won't come off is tried again at the end" {
        $answers = @((New-Answer -Err "HTTP 502`n" -Code 1), (New-Answer))
        $rules = @(@{ match = @('--remove-label held by gate'); answers = $answers }) + @(Get-PerfRules -Runs @(@(Get-HeavyRun $HEAD 501 -Status 'in_progress'), @(Get-HeavyRun $HEAD 501)))
        $r = Invoke-Gate $rules '4900'
        Assert-Code $r 0
        Assert-Contains $r.Out "couldn't take 'held by gate' off"
        Assert-True ((Get-LabelCalls) -eq "$hold | $merging | --remove-label held by gate") "label calls: $(Get-LabelCalls)"
    }
    Invoke-Test "held by gate: off before the wait for another's merging lock" {
        $rules = Get-PerfRules -Runs @(@(Get-HeavyRun $HEAD 501 -Status 'in_progress'), @(Get-HeavyRun $HEAD 501))
        $rules = Set-Rule $rules @('pr list', 'merging') @((Get-Json @(, @{ number = 4901 })), (Get-Json @()))
        $r = Invoke-Gate $rules '4900'
        Assert-Code $r 0
        $calls = Get-Calls
        $off = [array]::FindIndex($calls, [Predicate[string]] { param($c) $c.Contains('--remove-label held by gate') })
        $list = [array]::FindIndex($calls, [Predicate[string]] { param($c) $c.Contains('pr list') })
        Assert-True ($off -ge 0 -and $off -lt $list) "off=$off list=$list"
    }
    Invoke-Test 'held by gate: one a killed gate left is taken off' {
        $view = Get-PrView @{ labels = @(@{ name = 'bug' }, @{ name = 'held by gate' }) }
        $r = Invoke-Gate (Get-GateRules @(Get-Checks @(, @('pass', 'build'))) -View $view) '4900'
        Assert-Code $r 0
        Assert-True ((Get-LabelCalls) -eq "--remove-label held by gate | $merging") "label calls: $(Get-LabelCalls)"
    }
    Invoke-Test "held by gate: a label GitHub refuses doesn't stop the gate" {
        $refused = @{ match = @('pr edit', 'held by gate'); answers = @(New-Answer -Err "'held by gate' not found`n" -Code 1) }
        $r = Invoke-Gate (@($refused) + @(Get-PerfRules -Runs @(@(Get-HeavyRun $HEAD 501 -Status 'in_progress'), @(Get-HeavyRun $HEAD 501)))) '4900'
        Assert-Code $r 0
        Assert-Contains $r.Out "couldn't add 'held by gate'"
        Assert-True (Test-Called 'pr merge') 'no merge'
    }
    Invoke-Test 'performance: no run dispatches one benchmark run on the branch and waits' {
        $runs = @(@(), @(), @(Get-HeavyRun $HEAD 501 -Status 'queued'), @(Get-HeavyRun $HEAD 501))
        $r = Invoke-Gate (Get-PerfRules -Runs $runs) '4900'
        Assert-Code $r 0
        Assert-True ((Get-CallCount 'workflow run') -eq 1) "dispatched $(Get-CallCount 'workflow run') times"
        Assert-True (Test-Called 'workflow run', 'heavy-checks.yml', '--ref fix/thing', '-f scope=benchmark') 'no benchmark dispatch on the branch'
        Assert-Contains (Get-Content -LiteralPath (Join-Path $statePath 'heavy-o_r-4900') -Raw) $HEAD
        Assert-True (Test-Called 'pr merge') 'no merge'
    }
    Invoke-Test 'performance: a head already dispatched for is not dispatched again' {
        New-Item -ItemType Directory -Path $statePath -Force | Out-Null
        Set-Content -LiteralPath (Join-Path $statePath 'heavy-o_r-4900') -Value $HEAD
        $r = Invoke-Gate (Get-PerfRules -Runs @(@(), @(Get-HeavyRun $HEAD 501))) '4900'
        Assert-Code $r 0
        Assert-Contains $r.Out 'waiting for the Heavy Checks run dispatched on this head'
        Assert-True ((Get-CallCount 'workflow run') -eq 0) 'dispatched again'
    }
    Invoke-Test 'performance: a dispatched run that finished without benchmarks is dispatched again' {
        # #5237: the record latched, so a dispatched run that ended without a verdict left every gate on the head
        # waiting for one that would never start.
        $skipped = @{ 501 = @{ 'benchmark-regression' = 'skipped' } }
        $runs = @(@(), @(Get-HeavyRun $HEAD 501), @((Get-HeavyRun $HEAD 502 -When '2026-12-08T11:00:00Z'), (Get-HeavyRun $HEAD 501)))
        $r = Invoke-Gate (Get-PerfRules -Runs $runs -Jobs $skipped) '4900'
        Assert-Code $r 0
        Assert-True ((Get-CallCount 'workflow run') -eq 2) "dispatched $(Get-CallCount 'workflow run') times"
        Assert-Contains $r.Out 'finished without benchmarking; dispatched another'
        $raw = [IO.File]::ReadAllText((Join-Path $statePath 'heavy-o_r-4900'))
        Assert-True (-not $raw.Contains("`r")) 'the record has a carriage return, which the .sh reader keeps'
        Assert-True ($raw -ceq "$HEAD 0`n$HEAD 501`n") "record: [$raw]"
        Assert-True (Test-Called 'pr merge') 'no merge'
    }
    Invoke-Test 'performance: a record with CRLF line endings is read' {
        New-Item -ItemType Directory -Path $statePath -Force | Out-Null
        [IO.File]::WriteAllText((Join-Path $statePath 'heavy-o_r-4900'), "$HEAD 501`r`n")
        $r = Invoke-Gate (Get-PerfRules -Runs @(@(), @(Get-HeavyRun $HEAD 501))) '4900'
        Assert-Code $r 0
        Assert-Contains $r.Out 'waiting for the Heavy Checks run dispatched on this head'
        Assert-True ((Get-CallCount 'workflow run') -eq 0) 'dispatched again'
    }
    # A listing of 50 runs, ids 512..561 oldest first: the 50-run cap drops the oldest as a newer one finishes, so the
    # count stays 50 and only the newest id moves (#5262 review).
    function Get-FullHeavyListing {
        $skipped = @{}
        $runs = @(for ($id = 561; $id -ge 512; $id--) {
                $skipped[$id] = @{ 'benchmark-regression' = 'skipped' }
                Get-HeavyRun $HEAD $id -When ('2026-12-08T10:{0:00}:00Z' -f ($id - 512))
            })
        # The second answer: a run that benchmarked and passed, so the gate's loop ends.
        @{ Runs = @($runs, @(Get-HeavyRun $HEAD 562)); Jobs = $skipped }
    }
    Invoke-Test 'performance: with the 50-run listing full, a newer finished run is progress' {
        New-Item -ItemType Directory -Path $statePath -Force | Out-Null
        [IO.File]::WriteAllText((Join-Path $statePath 'heavy-o_r-4900'), "$HEAD 560`n")
        $full = Get-FullHeavyListing
        $r = Invoke-Gate (Get-PerfRules -Runs $full.Runs -Jobs $full.Jobs) '4900'
        Assert-Code $r 0
        Assert-True ((Get-CallCount 'workflow run') -eq 1) "dispatched $(Get-CallCount 'workflow run') times"
        $raw = [IO.File]::ReadAllText((Join-Path $statePath 'heavy-o_r-4900'))
        Assert-True ($raw -ceq "$HEAD 560`n$HEAD 561`n") "record: [$raw]"
    }
    Invoke-Test 'performance: with the 50-run listing full and no newer run, the gate waits' {
        New-Item -ItemType Directory -Path $statePath -Force | Out-Null
        [IO.File]::WriteAllText((Join-Path $statePath 'heavy-o_r-4900'), "$HEAD 561`n")
        $full = Get-FullHeavyListing
        $r = Invoke-Gate (Get-PerfRules -Runs $full.Runs -Jobs $full.Jobs) '4900'
        Assert-Code $r 0
        Assert-Contains $r.Out 'waiting for the Heavy Checks run dispatched on this head'
        Assert-True ((Get-CallCount 'workflow run') -eq 0) 'dispatched again'
    }
    Invoke-Test 'performance: a record with a non-numeric id reads as 0, so a finished run is newer' {
        New-Item -ItemType Directory -Path $statePath -Force | Out-Null
        [IO.File]::WriteAllText((Join-Path $statePath 'heavy-o_r-4900'), "$HEAD abc`n")
        $r = Invoke-Gate (Get-PerfRules -Runs @(@(Get-HeavyRun $HEAD 501), @(Get-HeavyRun $HEAD 502)) -Jobs @{ 501 = @{ 'benchmark-regression' = 'skipped' } }) '4900'
        Assert-Code $r 0
        Assert-True ((Get-CallCount 'workflow run') -eq 1) "dispatched $(Get-CallCount 'workflow run') times"
        $raw = [IO.File]::ReadAllText((Join-Path $statePath 'heavy-o_r-4900'))
        Assert-True ($raw -ceq "$HEAD abc`n$HEAD 501`n") "record: [$raw]"
    }
    Invoke-Test "performance: a head Heavy Checks never benchmarks stops after three dispatches" {
        New-Item -ItemType Directory -Path $statePath -Force | Out-Null
        Set-Content -LiteralPath (Join-Path $statePath 'heavy-o_r-4900') -Value @("$HEAD 500", "$HEAD 501", "$HEAD 502")
        $skipped = @{ 'benchmark-regression' = 'skipped' }
        $runs = @(, @((Get-HeavyRun $HEAD 503 -When '2026-12-08T12:00:00Z'), (Get-HeavyRun $HEAD 502 -When '2026-12-08T11:00:00Z'), (Get-HeavyRun $HEAD 501)))
        $r = Invoke-Gate (Get-PerfRules -Runs $runs -Jobs @{ 501 = $skipped; 502 = $skipped; 503 = $skipped }) '4900'
        Assert-Code $r 1
        Assert-Contains $r.Err 'never benchmarked it'
        Assert-True ((Get-CallCount 'workflow run') -eq 0) 'dispatched again'
        Assert-True (-not (Test-Called 'pr merge')) 'merged'
    }
    Invoke-Test 'performance: runs are ordered by date, not by date text, across a year boundary' {
        # #5237: the .ps1 sorted on [string] of a [datetime], which is MM/dd/yyyy: 12/31/2026 sorts after 01/02/2027.
        $old = Get-HeavyRun $HEAD 501 -When '2026-12-31T10:00:00Z'
        $new = Get-HeavyRun $HEAD 502 -When '2027-01-02T10:00:00Z'
        $jobs = @{ 501 = @{ 'benchmark-regression' = 'success' }; 502 = @{ 'benchmark-regression' = 'failure' } }
        $r = Invoke-Gate (Get-PerfRules -Runs @(, @($old, $new)) -Jobs $jobs) '4900'
        Assert-Code $r 1
        Assert-Contains $r.Err $new.url
    }
    Invoke-Test "performance: an earlier pass carries over when the pull request's changes are the same" {
        $r = Invoke-Gate (Get-PerfRules -Runs @(, @(Get-HeavyRun $OTHER 501))) '4900'
        Assert-Code $r 0
        Assert-Contains $r.Out 'carries over'
        Assert-True ((Get-CallCount 'workflow run') -eq 0) 'dispatched a run'
    }
    Invoke-Test "performance: an earlier pass doesn't carry over a reverted change" {
        # #4964 review: the earlier head changed two files, and one was reverted since.
        $then = @(@('src/UI/Format.h', 'b1'), @('src/UI/Theme.h', 'b5'))
        $runs = @(@(Get-HeavyRun $OTHER 501), @((Get-HeavyRun $HEAD 502), (Get-HeavyRun $OTHER 501)))
        $r = Invoke-Gate (Get-PerfRules -Runs $runs -OwnThen $then) '4900'
        Assert-Code $r 0
        Assert-True (-not $r.Out.Contains('carries over')) 'carried over'
        Assert-True ((Get-CallCount 'workflow run') -eq 1) 'no dispatch'
    }
    Invoke-Test "performance: an earlier pass doesn't carry over to a head that isn't its descendant" {
        $runs = @(@(Get-HeavyRun $OTHER 501), @(Get-HeavyRun $HEAD 502))
        $r = Invoke-Gate (Get-PerfRules -Runs $runs -Relation 'diverged') '4900'
        Assert-Code $r 0
        Assert-True (-not $r.Out.Contains('carries over')) 'carried over'
        Assert-True ((Get-CallCount 'workflow run') -eq 1) 'no dispatch'
    }
    Invoke-Test "performance: a label GitHub won't answer stops the gate rather than merging" {
        $rules = Get-PerfRules -Runs @(, @())
        $rules[0].answers = @(New-Answer -Err 'HTTP 502: Bad Gateway' -Code 1)
        $r = Invoke-Gate $rules '4900'
        Assert-Code $r 7
        Assert-True (-not (Test-Called 'pr merge')) 'merged'
    }

    # ---- classify-failure.ps1 -----------------------------------------------------------------------------------
    function Get-Classified {
        param([string]$Line)
        Invoke-Tool -Script $classify -StdIn "job`tstep`t2026-12-08T10:00:00.0Z $Line`n"
    }
    Invoke-Test 'classifier: infrastructure' {
        foreach ($line in @(
                '##[error]The runner has received a shutdown signal.'
                'The hosted runner lost communication with the server.'
                '##[error]The operation was canceled.'
                'curl: (6) Could not resolve host: github.com'
                'E: Failed to fetch http://archive.ubuntu.com/... 503 Service Unavailable'
                'Error: cache hit, but C:\llvm-cache\LLVM does not exist'
                'write /home/runner/x: No space left on device'
                'gh: API rate limit exceeded for installation')) {
            $r = Get-Classified $line
            Assert-True ($r.Code -eq 0 -and $r.Out.StartsWith('infrastructure: ')) "[$line] : exit $($r.Code), $($r.Out)"
        }
    }
    Invoke-Test 'classifier: real' {
        foreach ($line in @(
                '[  FAILED  ] LinuxSensorsTest.LinksChipsToTheirComponents'
                "src/Domain/SensorHomes.cpp:12:3: error: no member named 'x'"
                'FAILED: src/CMakeFiles/TaskSmackApp.dir/a.cpp.o'
                '95% tests passed, 3 tests failed out of 60'
                '0% tests passed, 10 tests failed out of 10'
                'FAIL: test_it_waits (test_agent_gate_sh.PrGateTests.test_it_waits)'
                'something nobody has seen before')) {
            $r = Get-Classified $line
            Assert-True ($r.Code -eq 1 -and $r.Out.StartsWith('real: ')) "[$line] : exit $($r.Code), $($r.Out)"
        }
    }
    Invoke-Test "classifier: a clean ctest summary doesn't hide a flake" {
        $r = Invoke-Tool -Script $classify -StdIn "a`tb`tt 100% tests passed, 0 tests failed out of 900`na`tb`tt No space left on device`n"
        Assert-Code $r 0
    }
    Invoke-Test "classifier: an aggregate job's log is derived" {
        $r = Invoke-Tool -Script $classify -StdIn "s`tCheck`tt $([char]0x274C) Linux debug build did not succeed: failure`n"
        Assert-True ($r.Code -eq 3 -and $r.Out.StartsWith('derived: ')) "exit $($r.Code), $($r.Out)"
    }
    Invoke-Test 'classifier: a real failure wins over a flake' {
        $r = Invoke-Tool -Script $classify -StdIn "a`tb`tt Could not resolve host: x`na`tb`tt [  FAILED  ] Foo.Bar`n"
        Assert-Code $r 1
        Assert-Contains $r.Out 'Foo.Bar'
    }
    Invoke-Test 'classifier: a log file argument' {
        $log = Join-Path $root 'job.log'
        [IO.File]::WriteAllText($log, "The operation was canceled.`n")
        Assert-Code (Invoke-Tool -Script $classify -ToolArgs @($log)) 0
        Assert-Code (Invoke-Tool -Script $classify -ToolArgs @((Join-Path $root 'missing.log'))) 2
    }

    # ---- cancel-superseded.ps1 ----------------------------------------------------------------------------------
    $oldSha = 'b' * 40
    function Get-CancelRules {
        param([hashtable]$View = $null)
        if (-not $View) { $View = Get-PrView }
        $run = { param($id, $sha, $status, $name, $repo = 'o/r') @{ id = $id; head_sha = $sha; status = $status; name = $name; head_repository = @{ full_name = $repo } } }
        $runs = @(
            (& $run 11 $HEAD 'in_progress' 'CI')
            (& $run 12 $oldSha 'queued' 'CI')
            (& $run 13 $oldSha 'in_progress' '')
            (& $run 14 $oldSha 'completed' 'CI')
            # A fork's pull request on a branch of the same name (#5237): not this pull request's CI.
            (& $run 15 $oldSha 'in_progress' 'CI' 'someone/r')
        )
        @(
            @{ match = @('pr view'); answers = @($View) }
            @{ match = @('api', 'repos/o/r/actions/runs', 'branch=fix/thing'); answers = @(Get-Json @{ workflow_runs = $runs }) }
            @{ match = @('run cancel'); answers = @(New-Answer) }
            @{ match = @('run view'); answers = @(Get-Json @{ status = 'in_progress' }) }
        )
    }
    Invoke-Test "cancel: only the old commit's runs are cancelled" {
        $r = Invoke-Tool -Script $cancel -Rules (Get-CancelRules) -ToolArgs '-Repo', 'o/r', '4900'
        Assert-Code $r 0
        Assert-True (Test-Called 'run cancel', '12') 'run 12 not cancelled'
        Assert-True (Test-Called 'run cancel', '13') 'run 13 not cancelled'
        Assert-True (-not (Test-Called 'run cancel', '11')) 'cancelled the head run'
        Assert-True (-not (Test-Called 'run cancel', '14')) 'cancelled a finished run'
        Assert-True (-not (Test-Called 'run cancel', '15')) "a fork's run on a same-named branch was cancelled"
        Assert-Contains $r.Out '2 superseded run(s)'
    }
    Invoke-Test 'cancel: -DryRun cancels nothing' {
        $r = Invoke-Tool -Script $cancel -Rules (Get-CancelRules) -ToolArgs '-DryRun', '-Repo', 'o/r', '4900'
        Assert-Code $r 0
        Assert-True (-not (Test-Called 'run cancel')) 'cancelled'
        Assert-Contains $r.Out 'would cancel CI run 12'
    }
    Invoke-Test 'cancel: a push during the listing keeps its runs' {
        $rules = Get-CancelRules
        # The head moved to the "old" commit of the list between the two reads: its runs are the new head's.
        $rules[0] = @{ match = @('pr view'); answers = @((Get-PrView), (Get-PrView @{ headRefOid = $oldSha })) }
        $r = Invoke-Tool -Script $cancel -Rules $rules -ToolArgs '-Repo', 'o/r', '4900'
        Assert-Code $r 0
        Assert-True (-not (Test-Called 'run cancel', '12')) 'cancelled run 12'
        Assert-True (-not (Test-Called 'run cancel', '13')) 'cancelled run 13'
    }
    Invoke-Test 'cancel: a cancel that fails is reported' {
        $rules = Get-CancelRules
        $rules[2] = @{ match = @('run cancel'); answers = @(New-Answer -Code 1) }
        $r = Invoke-Tool -Script $cancel -Rules $rules -ToolArgs '-Repo', 'o/r', '4900'
        Assert-Code $r 7
        Assert-Contains $r.Err "couldn't cancel"
        $rules[3] = @{ match = @('run view'); answers = @(Get-Json @{ status = 'completed' }) }
        $r = Invoke-Tool -Script $cancel -Rules $rules -ToolArgs '-Repo', 'o/r', '4900'
        Assert-Code $r 0
        Assert-Contains $r.Out 'finished before it could be cancelled'
    }
    Invoke-Test 'cancel: it refuses a fork or a protected head' {
        $cases = @(
            @{ View = Get-PrView @{ isCrossRepository = $true; headRefName = 'main' }; Message = 'fork' }
            @{ View = Get-PrView @{ headRefName = 'main' }; Message = 'never cancel' }
            @{ View = Get-PrView @{ headRefName = 'release/0.11' }; Message = 'never cancel' }
        )
        foreach ($case in $cases) {
            $r = Invoke-Tool -Script $cancel -Rules (Get-CancelRules $case.View) -ToolArgs '-Repo', 'o/r', '4900'
            Assert-True ($r.Code -eq 2) "$($case.Message) : exit $($r.Code)"
            Assert-Contains $r.Err $case.Message
            Assert-True (-not (Test-Called 'actions/runs')) "$($case.Message) : listed runs"
        }
    }
    Invoke-Test "cancel: it refuses a repository name it can't put in a filter" {
        $r = Invoke-Tool -Script $cancel -Rules (Get-CancelRules) -ToolArgs '-Repo', 'o/r") | halt_error', '4900'
        Assert-Code $r 2
        Assert-Contains $r.Err 'not a repository name'
        # The name is checked before any gh call, so a malformed one is a usage error, not a GitHub failure (exit 7).
        Assert-True (-not (Test-Called 'pr view')) 'asked GitHub about the pull request first'
        Assert-True (-not (Test-Called 'actions/runs')) 'listed runs'
    }
    Invoke-Test 'cancel: the repository name is compared without regard to case' {
        $rules = Get-CancelRules
        $runs = @(
            @{ id = 21; head_sha = $oldSha; status = 'queued'; name = 'CI'; head_repository = @{ full_name = 'o/r' } }
            @{ id = 22; head_sha = $oldSha; status = 'queued'; name = 'CI'; head_repository = @{ full_name = 'someone/r' } }
        )
        $rules[1] = @{ match = @('api', 'repos/O/R/actions/runs', 'branch=fix/thing'); answers = @(Get-Json @{ workflow_runs = $runs }) }
        $r = Invoke-Tool -Script $cancel -Rules $rules -ToolArgs '-Repo', 'O/R', '4900'
        Assert-Code $r 0
        Assert-True (Test-Called 'run cancel', '21') 'run 21 (same repository, other case) not cancelled'
        Assert-True (-not (Test-Called 'run cancel', '22')) "a fork's run was cancelled"
    }
}
finally {
    foreach ($name in $saved.Keys) { [Environment]::SetEnvironmentVariable($name, $saved[$name]) }
    Remove-Item -LiteralPath $root -Recurse -Force -ErrorAction SilentlyContinue
}

if ($failures.Count -gt 0) {
    $failures | ForEach-Object { Write-Host $_ }
    throw "$($failures.Count) agent gate test(s) failed ($passed passed)"
}
Write-Host "agent gate tests passed ($passed)"
