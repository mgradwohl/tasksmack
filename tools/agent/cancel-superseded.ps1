# tools/agent/cancel-superseded.ps1 -- Cancel a pull request's Actions runs that are still queued or running for a
# commit that is no longer its head (#4134, #4512, #4905), so a push doesn't leave the old commit's CI spending
# minutes. The PowerShell twin of cancel-superseded.sh.
#
# Usage:
#   pwsh tools/agent/cancel-superseded.ps1 [-DryRun] [-Repo OWNER/NAME] <PR number>
#
# Only runs on the pull request's own branch whose commit isn't its current head are cancelled; the head's runs,
# and every other branch's, are left alone. Runs are found by branch name and kept only when their head is in this
# repository, so a fork's same-named branch is never touched (#5237). It refuses a pull request from a fork and one
# whose head is `main` or `release/*`.
# -DryRun prints what it would cancel. $env:GH overrides the gh executable.
# Exits 0 when done (or nothing needed cancelling), 2 on a usage error or a refused pull request, 7 when GitHub
# couldn't be reached or a run that's still going couldn't be cancelled. The head is read again after the runs are
# listed, so a push in between keeps its new runs.

#Requires -Version 7
[CmdletBinding(PositionalBinding = $false)]
param(
    [switch]$DryRun,
    [string]$Repo = '',
    [switch]$Help,
    [Parameter(ValueFromRemainingArguments)][string[]]$Rest
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

function Stop-Tool {
    param([int]$Code, [string]$Message)
    if ($Message) { [Console]::Error.WriteLine($Message) }
    exit $Code
}

# gh's stdout as one string, or $null when it exits non-zero. stderr is dropped, as the .sh's callers do.
function Invoke-Gh {
    param([string[]]$GhArgs)
    $output = & $script:Gh @GhArgs 2>$null
    if ($LASTEXITCODE -ne 0) { return $null }
    return ((@($output) | ForEach-Object { "$_" }) -join "`n")
}

function Invoke-CancelSuperseded {
    $script:Gh = if ($env:GH) { $env:GH } else { 'gh' }
    $prs = @()
    $help = [bool]$Help
    foreach ($arg in @($Rest | Where-Object { $null -ne $_ })) {
        if ($arg -in '-h', '--help', '-?') { $help = $true; continue }
        if ($arg.StartsWith('-')) { Stop-Tool 2 "cancel-superseded: unknown option $arg" }
        $prs += $arg
    }
    if ($help) {
        foreach ($line in (Get-Content -LiteralPath $PSCommandPath)) {
            if ($line -notmatch '^#') { break }
            [Console]::Out.WriteLine(($line -replace '^# ?', ''))
        }
        return 0
    }
    if ($prs.Count -gt 1) { Stop-Tool 2 'cancel-superseded: one pull request at a time' }
    if ($prs.Count -eq 0 -or $prs[0] -notmatch '^\d+$') { Stop-Tool 2 'cancel-superseded: give a pull request number' }
    $pr = $prs[0]
    $repo = $Repo
    if (-not $repo) {
        $text = Invoke-Gh @('repo', 'view', '--json', 'nameWithOwner')
        if ($null -eq $text) { return 7 }
        $repo = ($text | ConvertFrom-Json).nameWithOwner
    }
    # Before any gh call, so a bad name is a usage error: only characters a GitHub name can have, as the .sh's --jq
    # filter needs.
    if ($repo -notmatch '^[A-Za-z0-9._-]+/[A-Za-z0-9._-]+$') { Stop-Tool 2 "cancel-superseded: not a repository name: $repo" }

    $text = Invoke-Gh @('pr', 'view', $pr, '--repo', $repo, '--json', 'headRefName,headRefOid,isCrossRepository')
    if ($null -eq $text) { return 7 }
    $info = $text | ConvertFrom-Json
    $headRef = [string]$info.headRefName
    $headSha = [string]$info.headRefOid
    if (-not $headRef -or -not $headSha) { Stop-Tool 7 "cancel-superseded: #$pr has no head" }
    if ($info.isCrossRepository -ne $false) {
        Stop-Tool 2 "cancel-superseded: #$pr comes from a fork; its branch name could match this repository's runs"
    }
    if ($headRef -eq 'main' -or $headRef -like 'release/*') {
        Stop-Tool 2 "cancel-superseded: #$pr's head is ${headRef}: never cancel that branch's runs"
    }

    # Only runs whose head is in this repository (#5237): a fork's pull request on a branch of the same name
    # (patch-1) lists under that name too, and its CI isn't this pull request's to cancel. gh run list can't say
    # which repository a run's head came from; the REST API's head_repository can.
    $text = Invoke-Gh @('api', '--method', 'GET', "repos/$repo/actions/runs", '-f', "branch=$headRef", '-F', 'per_page=100')
    if ($null -eq $text) { return 7 }
    $running = 'queued', 'in_progress', 'waiting', 'pending', 'requested'
    $parsed = if ($text.Trim()) { $text | ConvertFrom-Json } else { $null }
    $listed = if ($parsed -and $parsed.PSObject.Properties['workflow_runs']) { @($parsed.workflow_runs | Where-Object { $_ }) } else { @() }
    $runs = @($listed | Where-Object {
            $_.status -in $running -and $_.PSObject.Properties['head_repository'] -and $_.head_repository -and
            [string]$_.head_repository.full_name -ieq $repo
        })
    # The head again, after the list: a push in between must not have its own new runs cancelled as old ones.
    $text = Invoke-Gh @('pr', 'view', $pr, '--repo', $repo, '--json', 'headRefOid')
    if ($null -eq $text) { return 7 }
    $nowHead = [string]($text | ConvertFrom-Json).headRefOid
    if (-not $nowHead) { return 7 }

    $count = 0
    $failed = 0
    foreach ($run in $runs) {
        $id = [string]$run.id
        $sha = [string]$run.head_sha
        $workflow = [string]$run.name
        if (-not $id -or $sha -eq $headSha -or $sha -eq $nowHead) { continue }
        $count++
        $short = $sha.Substring(0, [Math]::Min(8, $sha.Length))
        if ($DryRun) {
            [Console]::Out.WriteLine("would cancel $workflow run $id (commit $short)")
        }
        elseif ($null -ne (Invoke-Gh @('run', 'cancel', $id, '--repo', $repo))) {
            [Console]::Out.WriteLine("cancelled $workflow run $id (commit $short)")
        }
        elseif ((Invoke-Gh @('run', 'view', $id, '--repo', $repo, '--json', 'status')) -match '"status"\s*:\s*"completed"') {
            # It finished in the meantime, so there was nothing to cancel.
            [Console]::Out.WriteLine("$workflow run $id (commit $short) finished before it could be cancelled")
        }
        else {
            [Console]::Error.WriteLine("cancel-superseded: couldn't cancel $workflow run $id (commit $short)")
            $failed++
        }
    }
    [Console]::Out.WriteLine("#${pr}: $count superseded run(s) on $headRef; head is $($nowHead.Substring(0, [Math]::Min(8, $nowHead.Length)))")
    if ($failed -ne 0) { return 7 }
    return 0
}

exit (Invoke-CancelSuperseded)
