# tools/agent/classify-failure.ps1 -- Say whether a failed CI job's log is an infrastructure flake or a real failure
# (#4134, #4512, #4905). tools/agent/pr-gate.ps1 reruns only the flakes. The PowerShell twin of classify-failure.sh.
#
# Usage:
#   gh run view <run> --job <job> --log-failed | pwsh tools/agent/classify-failure.ps1
#   pwsh tools/agent/classify-failure.ps1 <log file>
#
# Prints "infrastructure: <what matched>" and exits 0, "real: <why>" and exits 1, or "derived: <line>" and exits 3
# for an aggregate job (ci.yml's CI Success, OSV's) whose log only says which other jobs failed: the gate then
# judges those jobs instead. 2 on a usage error.
#
# A real failure wins: a log with a failed test, a compiler error or a failed build step is real whatever else it
# holds, so a flaky network can't hide a broken test. Infrastructure is a short list of what the runner, the
# network or a cache does on its own: a runner lost or shut down, a download or name lookup that failed, a 5xx
# or rate-limit reply, a full disk, an apt mirror mid-sync, and a cached tree restored to the wrong drive (#4895).
# A job the runner cancelled at its timeout counts too: the gate's rerun limit stops a real hang.
# Anything else is real, so a new kind of flake is reported, not rerun forever; add its pattern to
# failure-patterns.txt, which classify-failure.sh reads too.

#Requires -Version 7
[CmdletBinding(PositionalBinding = $false)]
param(
    [Parameter(ValueFromPipeline)][AllowEmptyString()][string]$PipedText,
    [Parameter(ValueFromRemainingArguments)][string[]]$Rest
)

begin {
    $ErrorActionPreference = 'Stop'
    Set-StrictMode -Version Latest
    $piped = [System.Collections.Generic.List[string]]::new()
}
process {
    if ($MyInvocation.ExpectingInput) { $piped.Add($PipedText) }
}
end {
    $rest = @($Rest | Where-Object { $null -ne $_ })
    if ($rest.Count -eq 1 -and $rest[0] -in '-h', '--help', '-Help', '-?') {
        $lines = Get-Content -LiteralPath $PSCommandPath
        foreach ($line in $lines) {
            if ($line -notmatch '^#') { break }
            $line -replace '^# ?', ''
        }
        exit 0
    }
    if ($rest.Count -gt 1) {
        [Console]::Error.WriteLine('classify-failure: give one log file, or the log on stdin')
        exit 2
    }
    if ($rest.Count -eq 1) {
        if (-not (Test-Path -LiteralPath $rest[0] -PathType Leaf)) {
            [Console]::Error.WriteLine("classify-failure: no such file: $($rest[0])")
            exit 2
        }
        $text = [System.IO.File]::ReadAllText((Resolve-Path -LiteralPath $rest[0]).ProviderPath)
    }
    elseif ($MyInvocation.ExpectingInput) {
        $text = $piped -join "`n"
    }
    else {
        # stdin as UTF-8, whatever the console's code page: gh's logs carry marks such as a cross.
        [Console]::OutputEncoding = [System.Text.UTF8Encoding]::new($false)
        $reader = [System.IO.StreamReader]::new([Console]::OpenStandardInput(), [System.Text.UTF8Encoding]::new($false))
        try { $text = $reader.ReadToEnd() } finally { $reader.Dispose() }
    }

    $patternsFile = Join-Path $PSScriptRoot 'failure-patterns.txt'
    if (-not (Test-Path -LiteralPath $patternsFile -PathType Leaf)) {
        [Console]::Error.WriteLine("classify-failure: no pattern file: $patternsFile")
        exit 2
    }
    $patterns = @(foreach ($entry in [System.IO.File]::ReadAllLines($patternsFile)) {
            $entry = $entry.TrimEnd("`r")
            if ($entry -eq '' -or $entry.StartsWith('#')) { continue }
            $space = $entry.IndexOf(' ')
            if ($space -lt 1) { continue }
            [pscustomobject]@{
                Kind  = $entry.Substring(0, $space)
                # [[:space:]] is POSIX; .NET spells it \s.
                Regex = $entry.Substring($space + 1).Replace('[[:space:]]', '\s')
            }
        })
    $lines = $text -split '\r?\n'

    function Find-FirstLine {
        param([string]$Pattern, [bool]$IgnoreCase)
        $options = if ($IgnoreCase) { [System.Text.RegularExpressions.RegexOptions]::IgnoreCase } else { [System.Text.RegularExpressions.RegexOptions]::None }
        $regex = [regex]::new($Pattern, $options)
        foreach ($line in $lines) {
            if ($regex.IsMatch($line)) { return $line }
        }
        return $null
    }
    function Get-Head {
        param([string]$Line)
        if ($Line.Length -gt 200) { $Line.Substring(0, 200) } else { $Line }
    }

    foreach ($kind in 'real', 'infra') {
        foreach ($entry in $patterns | Where-Object { $_.Kind -ceq $kind }) {
            $line = Find-FirstLine -Pattern $entry.Regex -IgnoreCase ($kind -ceq 'infra')
            if ($null -ne $line) {
                if ($kind -ceq 'real') {
                    "real: $(Get-Head $line)"
                    exit 1
                }
                "infrastructure: $(Get-Head $line)"
                exit 0
            }
        }
    }
    # An aggregate job's "<job> did not succeed: failure" lines, and nothing else it recognised.
    $line = Find-FirstLine -Pattern 'did not succeed( or have an intentional skip)?: (failure|cancelled)' -IgnoreCase $false
    if ($null -ne $line) {
        "derived: $(Get-Head $line)"
        exit 3
    }
    'real: no infrastructure pattern matched'
    exit 1
}
