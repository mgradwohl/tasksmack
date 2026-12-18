# Tests for tools/release.ps1 (#4854): its argument checks, and the commands and text it builds. gh is never
# called for a step that is refused up front, and the Tag step only prints. Registered in CTest on Windows with
# PowerShell 7; can also run directly with pwsh -File. Nothing is downloaded, pushed or dispatched.
#Requires -Version 7
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

function Assert-True {
    param([bool]$Condition, [string]$Message)
    if (-not $Condition) { throw $Message }
}

$script = Join-Path $PSScriptRoot 'release.ps1'
$errors = $null
[void][System.Management.Automation.Language.Parser]::ParseFile($script, [ref]$null, [ref]$errors)
Assert-True (@($errors).Count -eq 0) "release.ps1 does not parse: $errors"

. $script

# Version and branch helpers.
foreach ($good in '0.11.1', '1.0.0', '10.20.30') { Assert-True (Test-ReleaseVersion $good) "$good should be accepted" }
foreach ($bad in 'v0.11.1', '0.11', '0.11.1.2', '0.11.x', '', ' 0.11.1') { Assert-True (-not (Test-ReleaseVersion $bad)) "'$bad' should be refused" }
Assert-True ((Get-ReleaseBranch '0.11.1') -eq 'release/0.11') 'release branch of 0.11.1'
Assert-True ((Get-ReleaseBranch '1.20.3') -eq 'release/1.20') 'release branch of 1.20.3'

# The assets a release has, and the tag commands.
$assets = Get-ExpectedAssets '0.11.1'
foreach ($name in 'TaskSmack-0.11.1-win64.exe', 'TaskSmack-0.11.1-windows-arm64.exe', 'TaskSmack-0.11.1-win64.zip',
    'TaskSmack-0.11.1-windows-arm64.zip', 'TaskSmack-0.11.1-Linux.deb', 'SHA256SUMS', 'SHA256SUMS.bundle') {
    Assert-True ($name -in $assets) "$name missing from the expected assets"
}
$sha = 'a' * 40
$commands = Get-TagCommands -Value '0.11.1' -CommitSha $sha
Assert-True ($commands -contains "git tag -a v0.11.1 $sha -m `"TaskSmack 0.11.1`"") "tag command: $commands"
Assert-True ($commands -contains 'git push origin v0.11.1') "push command: $commands"

# The expected signer is the workflow's.
Assert-True ((Get-ExpectedSigner) -eq 'Matt Gradwohl') 'expected signer'

# The bump pull request follows the template's headings and names the one changed line.
$body = Get-BumpPullRequestBody -Value '0.11.1' -Branch 'release/0.11' -TrackerNumber 4851
foreach ($heading in '## Description', '## PR Size', '## Type of Change', '## Checklist', '## Testing', '## Additional Notes') {
    Assert-True ($body.Contains($heading)) "bump body lacks '$heading'"
}
Assert-True ($body.Contains('project(TaskSmack VERSION 0.11.1 LANGUAGES C CXX)')) 'bump body names the line'
# #4863: the tracker is named, with no placeholder for a person to fill in, and not as "Fixes": the bump doesn't close it.
Assert-True ($body.Contains('Part of #4851')) "bump body doesn't name the tracker: $body"
Assert-True (-not $body.Contains('Fixes #')) 'bump body still says Fixes'
Assert-True (-not $body.Contains('<!--')) 'bump body still has a placeholder'

# The tracker is the "[RELEASE ...] ... tracker" issue, as the release dashboard reads it; the lowest when two are.
$issues = @(
    [pscustomobject]@{ number = 4860; title = '[Testing] At v0.11.1''s release: an installed 0.11.0 notices 0.11.1' }
    [pscustomobject]@{ number = 4851; title = '[RELEASE 0.11.1] v0.11.1 release tracker' }
    [pscustomobject]@{ number = 4870; title = '[RELEASE 0.11.1] Code-review sweep' }
)
Assert-True ((Select-ReleaseTracker $issues) -eq 4851) 'the tracker among the milestone''s issues'
Assert-True ((Select-ReleaseTracker @($issues + [pscustomobject]@{ number = 4900; title = '[release 0.11.1] second Tracker' })) -eq 4851) 'the lowest of two trackers'
Assert-True ($null -eq (Select-ReleaseTracker @($issues[0], $issues[2]))) 'no tracker among issues without one'
Assert-True ($null -eq (Select-ReleaseTracker @())) 'no tracker in an empty list'

# Find-ReleaseTracker asks for the open issues on the vX.Y.Z milestone, and refuses with no tracker. gh is mocked.
$saved = ${function:Invoke-GhJson}
try {
    $script:ghArguments = $null
    function Invoke-GhJson { param([string[]]$Arguments) $script:ghArguments = $Arguments; return $issues }
    Assert-True ((Find-ReleaseTracker '0.11.1') -eq 4851) 'Find-ReleaseTracker found the tracker'
    $joined = $script:ghArguments -join ' '
    Assert-True ($joined -match '--milestone v0\.11\.1' -and $joined -match '--state open') "tracker lookup's gh arguments: $joined"
    function Invoke-GhJson { param([string[]]$Arguments) return @($issues[0]) }
    $refused = $null
    try { Find-ReleaseTracker '0.11.1' | Out-Null } catch { $refused = $_.Exception.Message }
    Assert-True ($refused -match '-Tracker N' -and $refused -match 'v0\.11\.1') "no tracker should be refused, naming -Tracker: $refused"
}
finally {
    Set-Item -Path function:Invoke-GhJson -Value $saved
}

# Argument checks, run as a real process so a throw is an exit code. Each is refused before gh is called, so they run
# with no gh on PATH, as on a newcomer's machine (#5144).
$pwshPath = (Get-Process -Id $PID).Path
$noGh = (($env:PATH -split [IO.Path]::PathSeparator) | Where-Object { $_ -and -not (Test-Path (Join-Path $_ 'gh.exe')) -and -not (Test-Path (Join-Path $_ 'gh')) }) -join [IO.Path]::PathSeparator
function Invoke-Release {
    param([string[]]$Arguments, [string]$Path = $noGh)
    $saved = $env:PATH
    try {
        $env:PATH = $Path
        $output = & $pwshPath -NoProfile -File $script @Arguments 2>&1 | Out-String
    }
    finally {
        $env:PATH = $saved
    }
    return [pscustomobject]@{ ExitCode = $LASTEXITCODE; Output = $output }
}
foreach ($case in @(
        @{ Args = @(); Expect = 'Give -Step' }
        @{ Args = @('-Step', 'Bogus'); Expect = 'ValidateSet|Bogus' }
        @{ Args = @('-Step', 'Bump', '-Version', 'v0.11.1'); Expect = 'X\.Y\.Z' }
        @{ Args = @('-Step', 'Bump'); Expect = 'X\.Y\.Z' }
        @{ Args = @('-Step', 'Bump', '-Version', '0.11.0'); Expect = 'patch releases' }
        @{ Args = @('-Step', 'Bump', '-Version', '0.11.1', '-Tracker', '0'); Expect = 'Tracker' }
        @{ Args = @('-Step', 'Tag', '-Version', '0.11.1'); Expect = '-Sha' }
        @{ Args = @('-Step', 'Tag', '-Version', '0.11.1', '-Sha', 'abc123'); Expect = '40-hex' }
        @{ Args = @('-Step', 'Tag', '-Version', '0.11', '-Sha', ('a' * 40)); Expect = 'X\.Y\.Z' }
        @{ Args = @('-Step', 'DryRun'); Expect = '-Ref' }
        @{ Args = @('-Step', 'DryRun', '-Ref', ('b' * 40)); Expect = 'branch name' }
        @{ Args = @('-Step', 'DryRun', '-Ref', 'release/0.11', '-Sha', 'short'); Expect = '40-hex' }
        @{ Args = @('-Step', 'Verify', '-Version', '0.11'); Expect = 'X\.Y\.Z' }
        @{ Args = @('-Step', 'Status', '-Version', 'latest'); Expect = 'X\.Y\.Z' }
        @{ Args = @('-Step', 'WinGet', '-Version', 'latest'); Expect = 'X\.Y\.Z' }
    )) {
    $result = Invoke-Release $case.Args
    Assert-True ($result.ExitCode -ne 0) "release.ps1 $($case.Args -join ' ') should fail"
    Assert-True ($result.Output -match $case.Expect) "release.ps1 $($case.Args -join ' '): expected /$($case.Expect)/ in: $($result.Output)"
}

# A step that gets as far as calling gh, on a machine without it, says gh is needed: Status reports each part unavailable.
$result = Invoke-Release @('-Step', 'Status', '-Version', '0.11.1')
Assert-True ($result.Output -match 'unavailable: gh \(GitHub CLI\) is required') "-Step Status without gh: $($result.Output)"

# The WinGet step (#4866): the path decision and the re-run guard, with gh mocked. Functions redefined here win over
# release.ps1's, so no gh call, sleep or network is made.
function Start-Sleep { param([int]$Seconds) }
function New-FakePr {
    param([int]$Number, [string]$Title, [string]$State = 'open', [string[]]$Labels = @(), [bool]$Merged = $false)
    return [pscustomobject]@{
        number = $Number; title = $Title; state = $State; html_url = "https://example.test/pull/$Number"
        labels = @($Labels | ForEach-Object { [pscustomobject]@{ name = $_ } })
        pull_request = [pscustomobject]@{ merged_at = $(if ($Merged) { '2026-11-24T00:00:00Z' } else { $null }) }
    }
}
function New-FakeState {
    param([bool]$Package, [bool]$Version = $false, $Open = @(), $All = @())
    return [pscustomobject]@{ PackageExists = $Package; VersionExists = $Version; OpenForVersion = @($Open); AllPullRequests = @($All) }
}
$first = New-FakePr 1 'New package: TaskSmack.TaskSmack version 0.11.0'
$update = New-FakePr 2 'Update: TaskSmack.TaskSmack to 0.11.1' -Labels 'Needs-CLA'

$d = Get-WingetDecision -Value '0.11.1' -State (New-FakeState $true -All @($first))
Assert-True ($d.Path -eq 'A' -and $d.CanRerun) 'package present, no version, no open PR: path A, re-run allowed'
$d = Get-WingetDecision -Value '0.11.1' -State (New-FakeState $true -Open @($update) -All @($update, $first))
Assert-True ($d.Path -eq 'A' -and -not $d.CanRerun -and @($d.VersionPrs).Count -eq 1) 'open PR for the version: path A, no re-run'
$d = Get-WingetDecision -Value '0.11.1' -State (New-FakeState $true -Version $true -All @($first))
Assert-True ($d.Path -eq 'A' -and -not $d.CanRerun) 'version already there: no re-run'
$d = Get-WingetDecision -Value '0.11.0' -State (New-FakeState $false -All @($first))
Assert-True ($d.Path -eq 'B' -and -not $d.CanRerun) 'package absent, first submission open: path B'
$d = Get-WingetDecision -Value '0.11.0' -State (New-FakeState $false -All @((New-FakePr 1 $first.title -State 'closed')))
Assert-True ($d.Path -eq 'C' -and -not $d.CanRerun) 'package absent, first submission closed unmerged: path C'
$d = Get-WingetDecision -Value '0.11.0' -State (New-FakeState $false -All @((New-FakePr 1 $first.title -State 'closed' -Merged $true)))
Assert-True ($d.Path -eq 'B') 'package absent, first submission merged but not visible yet: path B'
$d = Get-WingetDecision -Value '0.11.0' -State (New-FakeState $false)
Assert-True ($d.Path -eq 'C') 'package absent, no submission at all: path C'
Assert-True (Test-WingetTitleHasVersion 'Update: TaskSmack.TaskSmack to 0.11.1' '0.11.1') 'version in title'
Assert-True (-not (Test-WingetTitleHasVersion 'Update: TaskSmack.TaskSmack to 0.11.10' '0.11.1')) '0.11.10 is not 0.11.1'
Assert-True (-not (Test-WingetTitleHasVersion 'Update: TaskSmack.TaskSmack to 10.11.1' '0.11.1')) '10.11.1 is not 0.11.1'
Assert-True (@(@(Get-WingetHandSubmitCommands '0.11.0') -match 'wingetcreate submit').Count -eq 1) 'hand-submit commands'

# Status codes: a 404 is absent, a 200 present, a 5xx or rate limit is retried and then throws.
$script:ghCalls = @()
$script:ghReplies = @()
function Invoke-GhRaw {
    param([string[]]$Arguments)
    $script:ghCalls += , $Arguments
    $reply = $script:ghReplies[[math]::Min($script:ghCalls.Count, $script:ghReplies.Count) - 1]
    return [pscustomobject]@{ ExitCode = 0; Lines = @($reply) }
}
$script:ghReplies = @('HTTP/2.0 404 Not Found'); $script:ghCalls = @()
Assert-True ((Get-WingetHttpStatus 'repos/x/y') -eq 404) '404 is absent'
$script:ghReplies = @('HTTP/2.0 200 OK'); $script:ghCalls = @()
Assert-True ((Get-WingetHttpStatus 'repos/x/y') -eq 200) '200 is present'
$script:ghReplies = @('HTTP/2.0 502 Bad Gateway', 'HTTP/2.0 403 Forbidden', 'HTTP/2.0 200 OK'); $script:ghCalls = @()
Assert-True ((Get-WingetHttpStatus 'repos/x/y') -eq 200) 'a 5xx and a rate limit are retried'
Assert-True ($script:ghCalls.Count -eq 3) "three tries, got $($script:ghCalls.Count)"
$script:ghReplies = @('HTTP/2.0 500 Server Error'); $script:ghCalls = @()
$threw = $false
try { Get-WingetHttpStatus 'repos/x/y' | Out-Null } catch { $threw = $true }
Assert-True ($threw -and $script:ghCalls.Count -eq 4) 'a persistent 5xx throws after four tries'
$script:ghReplies = @('HTTP/2.0 401 Unauthorized'); $script:ghCalls = @()
$threw = $false
try { Get-WingetHttpStatus 'repos/x/y' | Out-Null } catch { $threw = $true }
Assert-True ($threw -and $script:ghCalls.Count -eq 1) 'a 401 throws at once'

# The re-run guard: gh run rerun is called only for path A with the version absent and no open PR.
$script:reruns = @()
$script:fake = $null
function Get-WingetState { param([string]$Value) return $script:fake }
function Invoke-GhJson {
    param([string[]]$Arguments)
    if ($Arguments[0] -eq 'run' -and $Arguments[1] -eq 'list') {
        return @([pscustomobject]@{ databaseId = 99; status = 'completed'; conclusion = 'success'; url = 'https://example.test/run/99'; headBranch = 'v0.11.1' })
    }
    if ($Arguments[0] -eq 'run' -and $Arguments[1] -eq 'view') {
        # The run's attempt moves on with each re-run, as GitHub's does; the wait counts only the new attempt.
        return [pscustomobject]@{ status = 'completed'; attempt = 1 + @($script:reruns).Count; jobs = @([pscustomobject]@{ name = 'Submit the WinGet Update'; databaseId = 555; conclusion = 'success' }) }
    }
    throw "unexpected gh $($Arguments -join ' ')"
}
function Invoke-Gh {
    param([string[]]$Arguments)
    if ($Arguments[0] -eq 'run' -and $Arguments[1] -eq 'rerun') { $script:reruns += , $Arguments; return @() }
    throw "unexpected gh $($Arguments -join ' ')"
}
function Search-WingetPullRequests { param([string]$Qualifiers) return @($update) }

foreach ($case in @(
        @{ Name = 'path B'; State = (New-FakeState $false -All @($first)) }
        @{ Name = 'path C'; State = (New-FakeState $false) }
        @{ Name = 'version present'; State = (New-FakeState $true -Version $true -All @($first)) }
        @{ Name = 'open PR'; State = (New-FakeState $true -Open @($update) -All @($update, $first)) }
    )) {
    $script:fake = $case.State; $script:reruns = @()
    Invoke-WingetStep -Value '0.11.1' -Rerun *> $null
    Assert-True ($script:reruns.Count -eq 0) "-Rerun must not re-run on $($case.Name)"
}
$script:fake = New-FakeState $true -All @($first); $script:reruns = @()
Invoke-WingetStep -Value '0.11.1' *> $null
Assert-True ($script:reruns.Count -eq 0) 'without -Rerun nothing is re-run'
$script:fake = New-FakeState $true -All @($first)
$output = Invoke-WingetStep -Value '0.11.1' -Rerun 6>&1 | Out-String
Assert-True ($script:reruns.Count -eq 1) 'path A, version absent, no open PR: one re-run'
Assert-True (($script:reruns[0] -join ' ') -eq 'run rerun 99 --repo mgradwohl/tasksmack --job 555') "rerun arguments: $($script:reruns[0] -join ' ')"
Assert-True ($output -match 'Result: success' -and $output -match 'Needs-CLA: sign the CLA as tasksmack-boop') "re-run output: $output"

# Invoke-WingetStep takes the re-run rule from Get-WingetDecision (#5236): a CanRerun of $false stops it before any run
# lookup, even for a state the old hand-copied rule would have let through.
$realDecision = ${function:Get-WingetDecision}
$script:decisionCalls = 0
function Get-WingetDecision { param([string]$Value, $State) $script:decisionCalls++; return [pscustomobject]@{ Path = 'A'; CanRerun = $false; VersionPrs = @(); FirstSubmissions = @() } }
$script:fake = New-FakeState $true -All @($first); $script:reruns = @()
$output = Invoke-WingetStep -Value '0.11.1' -Rerun 6>&1 | Out-String
Assert-True ($script:decisionCalls -ge 1 -and $script:reruns.Count -eq 0) 'CanRerun = $false from the decision stops the re-run'
Assert-True ($output -match 'Not re-running') "the refusal says so: $output"
Set-Item -Path function:Get-WingetDecision -Value $realDecision

# The Bump step (#5236): which pull requests stop it, and reusing a pushed bump branch. git and gh are mocked.
$script:bumpPrs = @()
$script:remoteHeads = @()
$script:remoteCmake = ''
$script:gitCalls = @()
$script:ghCreates = @()
function Invoke-GhJson { param([string[]]$Arguments) return $script:bumpPrs }
function Find-ReleaseTracker { param([string]$Value) return 4851 }
function Invoke-Git {
    param([string[]]$Arguments, [string]$WorkDir = $RepoRoot)
    $script:gitCalls += , $Arguments
    switch ($Arguments[0]) {
        'fetch' { return @() }
        'ls-remote' { return $script:remoteHeads }
        'show' { return $script:remoteCmake -split "`n" }
        'worktree' { throw 'SENTINEL: reached worktree add' }
        default { throw "unexpected git $($Arguments -join ' ')" }
    }
}
function Invoke-Gh {
    param([string[]]$Arguments)
    if ($Arguments[0] -eq 'pr' -and $Arguments[1] -eq 'create') { $script:ghCreates += , $Arguments; return @('https://example.test/pull/1') }
    throw "unexpected gh $($Arguments -join ' ')"
}
function New-BumpPr { param([string]$State, [int]$Number = 7) return [pscustomobject]@{ number = $Number; state = $State; url = "https://example.test/pull/$Number" } }
function Invoke-Bump {
    $script:gitCalls = @(); $script:ghCreates = @()
    $result = [pscustomobject]@{ Output = ''; Error = $null }
    try { $result.Output = Invoke-BumpStep -Value '0.11.1' -TrackerNumber 4851 6>&1 | Out-String } catch { $result.Error = $_.Exception.Message }
    return $result
}
$script:bumpPrs = @(New-BumpPr 'OPEN')
$r = Invoke-Bump
Assert-True ($null -eq $r.Error -and $r.Output -match 'Already open: #7' -and $script:ghCreates.Count -eq 0) "an open bump PR stops the step: $($r.Output) $($r.Error)"
$script:bumpPrs = @(New-BumpPr 'CLOSED' 6), (New-BumpPr 'MERGED' 5)
$r = Invoke-Bump
Assert-True ($null -eq $r.Error -and $r.Output -match 'Already done: #5 \(MERGED\)' -and $script:ghCreates.Count -eq 0) "a merged bump PR is reported as done: $($r.Output) $($r.Error)"
$script:bumpPrs = @(New-BumpPr 'CLOSED' 6)
$script:remoteHeads = @()
$r = Invoke-Bump
Assert-True ($r.Error -match 'SENTINEL' -and $r.Output -notmatch 'Already') "a closed unmerged PR does not stop the step: $($r.Output) $($r.Error)"

# A pushed branch that holds the bump is reused: straight to gh pr create, no worktree, no push.
$script:remoteHeads = @('abc123 refs/heads/chore/version-0.11.1')
$script:remoteCmake = "cmake_minimum_required(VERSION 3.28)`nproject(TaskSmack VERSION 0.11.1 LANGUAGES C CXX)"
$r = Invoke-Bump
Assert-True ($null -eq $r.Error -and $script:ghCreates.Count -eq 1) "a pushed bump branch gets its PR: $($r.Output) $($r.Error)"
$create = $script:ghCreates[0] -join ' '
Assert-True ($create -match '--head chore/version-0\.11\.1' -and $create -match '--base release/0\.11' -and $create -match '--milestone v0\.11\.1') "pr create arguments: $create"
Assert-True (@($script:gitCalls | Where-Object { $_[0] -in 'push', 'worktree', 'commit' }).Count -eq 0) 'reusing the branch does not build or push one'
# A remote branch without the bump stops with a message and touches nothing.
$script:remoteCmake = 'project(TaskSmack VERSION 0.11.0 LANGUAGES C CXX)'
$r = Invoke-Bump
Assert-True ($r.Error -match 'does not hold the bump' -and $r.Error -match 'never force-pushes' -and $script:ghCreates.Count -eq 0) "a stale remote bump branch is refused: $($r.Error)"
Assert-True (@($script:gitCalls | Where-Object { $_[0] -in 'push', 'worktree', 'branch' }).Count -eq 0) 'a stale remote branch is not pushed over or deleted'

# The Verify step (#5246): from the first version with RPMs (0.12.0) both are required, listed in SHA256SUMS and
# attested; a release from before them is still verifiable without. gh is mocked; the download writes fake files.
Assert-True (@($assets -match '\.rpm$').Count -eq 0) 'v0.11.1 has no RPMs'
$rpmAssets = Get-ExpectedAssets '0.12.0'
foreach ($name in 'TaskSmack-0.12.0-Linux.rpm', 'TaskSmack-0.12.0-linux-aarch64.rpm') {
    Assert-True ($name -in $rpmAssets) "$name missing from v0.12.0's expected assets"
}
$script:fakeFiles = @()
$script:fakeSums = @()
$script:noAttestation = @()
$script:attested = @()
function Invoke-Gh {
    param([string[]]$Arguments)
    if ($Arguments[0] -eq 'release' -and $Arguments[1] -eq 'download') {
        $dir = $Arguments[$Arguments.IndexOf('--dir') + 1]
        foreach ($name in $script:fakeFiles) { Set-Content -LiteralPath (Join-Path $dir $name) -Value "content of $name" }
        $lines = foreach ($name in $script:fakeSums) {
            "$((Get-FileHash -LiteralPath (Join-Path $dir $name) -Algorithm SHA256).Hash.ToLowerInvariant())  $name"
        }
        Set-Content -LiteralPath (Join-Path $dir 'SHA256SUMS') -Value $lines
        return @()
    }
    throw "unexpected gh $($Arguments -join ' ')"
}
function Invoke-GhJson { param([string[]]$Arguments) return [pscustomobject]@{ body = 'Real notes.'; isDraft = $false; isPrerelease = $false } }
function gh {
    # gh attestation verify <path> ...: fails for the files in $script:noAttestation.
    $name = Split-Path -Leaf $args[2]
    $script:attested += $name
    $global:LASTEXITCODE = $(if ($name -in $script:noAttestation) { 1 } else { 0 })
}
# Authenticode is not what these cases test: the zips "contain" an exe, and every signature is valid.
function Expand-Archive {
    param([string]$LiteralPath, [string]$DestinationPath, [switch]$Force)
    New-Item -ItemType Directory -Force $DestinationPath | Out-Null
    Set-Content -LiteralPath (Join-Path $DestinationPath 'TaskSmack.exe') -Value 'exe'
}
function Get-AuthenticodeSignature {
    param([string]$LiteralPath)
    return [pscustomobject]@{ Status = 'Valid'; SignerCertificate = [pscustomobject]@{ Subject = 'CN=Matt Gradwohl' }; TimeStamperCertificate = [pscustomobject]@{} }
}
function Invoke-VerifyCase {
    param([string]$Value, [string[]]$Files, [string[]]$Sums, [string[]]$NoAttestation = @())
    $script:fakeFiles = $Files; $script:fakeSums = $Sums; $script:noAttestation = $NoAttestation; $script:attested = @()
    $result = [pscustomobject]@{ Output = ''; Error = $null; Attested = @() }
    $script:log = [System.Collections.Generic.List[string]]::new()
    # Local to this call: the step's Write-Host lines are kept, so the failing rows can be read after its throw.
    function Write-Host { param([Parameter(ValueFromRemainingArguments)]$Text) $script:log.Add("$Text") }
    # A cosign that accepts: the fixture's SHA256SUMS.bundle is fake, so a real cosign on the host would fail every
    # case, and whether one is installed must not decide them. Get-Command finds this function too.
    function cosign { $global:LASTEXITCODE = 0 }
    try { Invoke-VerifyStep -Value $Value | Out-Null } catch { $result.Error = $_.Exception.Message }
    $result.Output = $script:log -join "`n"
    $result.Attested = $script:attested
    return $result
}
$packagesOf = { param($v) @(Get-ExpectedAssets $v | Where-Object { $_ -match '\.(exe|zip|deb|rpm|tar\.gz)$' }) }
$all = @(Get-ExpectedAssets '0.12.0')
$allPackages = & $packagesOf '0.12.0'
$rpm = 'TaskSmack-0.12.0-Linux.rpm'
$rpmArm = 'TaskSmack-0.12.0-linux-aarch64.rpm'
$r = Invoke-VerifyCase '0.12.0' -Files $all -Sums $allPackages
Assert-True ($null -eq $r.Error -and $r.Output -match '\*\*PASS\*\*') "a complete v0.12.0 passes: $($r.Output) $($r.Error)"
Assert-True ($rpm -in $r.Attested -and $rpmArm -in $r.Attested) "both RPMs reach gh attestation verify: $($r.Attested -join ', ')"
foreach ($missingRpm in $rpm, $rpmArm) {
    $r = Invoke-VerifyCase '0.12.0' -Files @($all | Where-Object { $_ -ne $missingRpm }) -Sums @($allPackages | Where-Object { $_ -ne $missingRpm })
    Assert-True ($r.Error -and $r.Output -match "missing: $([regex]::Escape($missingRpm))") "$missingRpm absent from the assets must fail: $($r.Output)"
    $r = Invoke-VerifyCase '0.12.0' -Files $all -Sums @($allPackages | Where-Object { $_ -ne $missingRpm })
    Assert-True ($r.Error -and $r.Output -match "not listed: $([regex]::Escape($missingRpm))") "$missingRpm absent from SHA256SUMS must fail: $($r.Output)"
    $r = Invoke-VerifyCase '0.12.0' -Files $all -Sums $allPackages -NoAttestation @($missingRpm)
    Assert-True ($r.Error -and $r.Output -match "FAIL\s+Attestation $([regex]::Escape($missingRpm))") "$missingRpm without an attestation must fail: $($r.Output)"
}
$old = @(Get-ExpectedAssets '0.11.1')
$r = Invoke-VerifyCase '0.11.1' -Files $old -Sums (& $packagesOf '0.11.1')
Assert-True ($null -eq $r.Error -and $r.Output -match '\*\*PASS\*\*') "v0.11.1 has no RPMs and still passes: $($r.Output) $($r.Error)"
Assert-True (@($r.Attested -match '\.rpm$').Count -eq 0) 'no RPM is attested for v0.11.1'
Remove-Item function:gh, function:Expand-Archive, function:Get-AuthenticodeSignature

Write-Host 'release tests passed'
