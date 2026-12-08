<#
.SYNOPSIS
    Swap the cached LLVM tree in for the runner image's own LLVM (#1406, #1761).
.DESCRIPTION
    Called by setup-windows-llvm's "Use cached LLVM install" step after an exact cache hit.

    The preferred path is replace-don't-overlay: rename the image's LLVM aside and move the cached
    tree into its place. Both are renames on C:, so they are instant and leave no stale files from
    the image's LLVM version behind.

    The rename can be refused with "Access denied" when something on the runner holds a handle
    under the image's LLVM directory (Defender scanning it, or another process). That is usually
    transient, so the rename is retried with backoff. If it is still refused, the cached tree is
    copied over the image's tree instead (robocopy), which only needs the individual files it
    overwrites to be writable, not the whole directory to be free.

    The destination can't move elsewhere (C:\llvm-<version> plus PATH/LLVM_ROOT): the Windows
    configure/build steps in reusable-build-test.yml and release.yml set LLVM_ROOT to
    C:\Program Files\LLVM at step level, which overrides anything exported via GITHUB_ENV, and
    the presets derive CMAKE_C(XX)_COMPILER from LLVM_ROOT.

    If the move of the cached tree fails after the rename, the image's LLVM is renamed back to the
    destination and the error is rethrown, so the step fails naming the move (#2248).

    actions/cache keeps C:\llvm-cache relative to the workspace when the saving run's workspace was on
    C: too, so an entry saved there unpacks onto the workspace's drive once the runner image moves
    the workspace (windows-11-arm moved it to D: in November 2026, #4895). The tree is then looked
    for at <drive>:\llvm-cache\LLVM on every other drive and copied back to $Source. If it is found
    nowhere, or the copy fails, the step warns and reports used=false, and the pinned installer runs
    instead of the build failing.

    Writes used=true or used=false to GITHUB_OUTPUT: whether the cached tree is now in place.

    The "Verify LLVM" step that follows checks clang's version, so a bad swap fails there.
.PARAMETER Source
    The cached LLVM tree (restored by actions/cache).
.PARAMETER Destination
    Where the build expects LLVM.
.PARAMETER MaxAttempts
    Rename attempts before falling back to the copy.
.PARAMETER DelaySeconds
    Base backoff; attempt N waits N * DelaySeconds before the next try.
#>
[CmdletBinding()]
param(
    [string]$Source = 'C:\llvm-cache\LLVM',
    [string]$Destination = 'C:\Program Files\LLVM',
    [int]$MaxAttempts = 5,
    [int]$DelaySeconds = 3
)

$ErrorActionPreference = 'Stop'

# Tells action.yml whether the cached tree is in place; without it, the pinned installer runs.
function Set-Used([bool]$Used) {
    if ($env:GITHUB_OUTPUT) {
        "used=$($Used.ToString().ToLowerInvariant())" | Out-File -FilePath $env:GITHUB_OUTPUT -Encoding utf8 -Append
    }
}

if (-not (Test-Path -LiteralPath $Source)) {
    # The same path under another drive's root: where an entry saved with the workspace on C: lands
    # once the workspace is on another drive (#4895).
    $relative = (Split-Path -Path $Source -NoQualifier).TrimStart('\')
    $found = Get-PSDrive -PSProvider FileSystem |
        ForEach-Object { Join-Path $_.Root $relative } |
        Where-Object { $_ -ne $Source -and (Test-Path -LiteralPath $_) } |
        Select-Object -First 1
    if (-not $found) {
        Write-Host "::warning title=LLVM cache empty::cache hit, but $Source does not exist on any drive; installing the pinned LLVM instead (#4895)"
        Set-Used $false
        exit 0
    }
    # Copied back to $Source rather than moved from there into place: the swap below relies on
    # renames within C:, and /COPY:DAT keeps the timestamps ccache's compiler check needs.
    Write-Host "::warning title=LLVM cache restored elsewhere::$Source does not exist, but $found does: the runner's workspace moved drives since the entry was saved (#4895); copying it to $Source"
    robocopy $found $Source /E /MOVE /COPY:DAT /DCOPY:DAT /R:2 /W:5 /NFL /NDL /NP
    # robocopy exit codes below 8 mean success.
    if ($LASTEXITCODE -ge 8) {
        Write-Host "::warning title=LLVM cache copy failed::robocopy of $found to $Source exited with $LASTEXITCODE; installing the pinned LLVM instead"
        Set-Used $false
        exit 0
    }
}

$asideName = (Split-Path -Leaf $Destination) + '.runner-image'
$aside = Join-Path (Split-Path -Parent $Destination) $asideName
$renamed = $false

if (Test-Path -LiteralPath $Destination) {
    if (Test-Path -LiteralPath $aside) {
        Write-Host "::error title=LLVM swap failed::$aside already exists"
        exit 1
    }
    for ($attempt = 1; $attempt -le $MaxAttempts; $attempt++) {
        try {
            Rename-Item -LiteralPath $Destination -NewName $asideName
            $renamed = $true
            break
        } catch {
            Write-Host "::warning title=Rename of image LLVM refused::attempt $attempt/$MaxAttempts`: $($_.Exception.Message)"
            if ($attempt -lt $MaxAttempts) { Start-Sleep -Seconds ($DelaySeconds * $attempt) }
        }
    }

    if (-not $renamed) {
        # Overlay fallback. Files that only the image's LLVM ships stay behind (e.g. its
        # lib\clang\<major> headers); clang doesn't look at another major's resource directory.
        # /COPY:DAT keeps the cached timestamps, which ccache's compiler check depends on.
        Write-Host "::warning title=Overlaying cached LLVM::could not rename $Destination aside after $MaxAttempts attempts; copying the cached LLVM over it instead"
        robocopy $Source $Destination /E /IS /IT /COPY:DAT /DCOPY:DAT /R:5 /W:5 /NFL /NDL /NP
        # robocopy exit codes below 8 mean success.
        if ($LASTEXITCODE -ge 8) {
            Write-Host "::error title=LLVM swap failed::robocopy of $Source over $Destination exited with $LASTEXITCODE"
            exit 1
        }
        Write-Host "Copied cached LLVM over $Destination"
        Set-Used $true
        exit 0
    }
    Write-Host "Renamed image LLVM aside to $aside"
}

try {
    Move-Item -LiteralPath $Source -Destination $Destination -ErrorAction Stop
} catch {
    $moveError = $_
    Write-Host "::error title=LLVM swap failed::moving $Source to $Destination failed: $($moveError.Exception.Message)"
    # Put the image's LLVM back (#2248), so the failure is reported here, not later as a missing
    # clang.exe. When the rename inside Move-Item is refused, it falls back to copy-and-delete and
    # can leave a partial tree at the destination; that tree is ours, so it is removed first.
    if ($renamed) {
        try {
            if (Test-Path -LiteralPath $Destination) {
                Remove-Item -LiteralPath $Destination -Recurse -Force -ErrorAction Stop
            }
            Rename-Item -LiteralPath $aside -NewName (Split-Path -Leaf $Destination) -ErrorAction Stop
            Write-Host "Restored image LLVM from $aside to $Destination"
        } catch {
            Write-Host "::error title=LLVM restore failed::could not restore $aside to $Destination`: $($_.Exception.Message)"
        }
    }
    throw "Moving cached LLVM from $Source to $Destination failed: $($moveError.Exception.Message)"
}
Write-Host "Moved cached LLVM to $Destination"
Set-Used $true
exit 0
