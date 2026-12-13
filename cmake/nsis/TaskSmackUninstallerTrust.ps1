<#
.SYNOPSIS
    The NSIS installer's checks on a TaskSmack folder, and its lock of the install folder (#4444, #4445, #4659,
    #4660, #4669).
.DESCRIPTION
    cmake/CPackProjectConfig.cmake.in embeds this script in the installer and runs it (Windows PowerShell,
    through nsExec) from the upgrade step, which an elevated installer, or a SYSTEM WinGet or Intune
    upgrade, runs silently.

    -Mode Uninstaller: exit 0 when running the old Uninstall.exe at -Path, elevated, is safe, 1 when it isn't.
      Safe means admin-only: the file, its folder and every folder above can be changed by no one but SYSTEM,
      Administrators and TrustedInstaller (the owners, the write rights of every allow entry), nor can what an
      install put in the folder, which the uninstaller deletes by name (#5096), none is a link
      or junction, and the volume is a fixed NTFS one: the same test TaskSmackHelper and Replace Task Manager
      apply to an install (BrokerHelper::checkUnchangeableNamed). Over a volume's root, Delete doesn't count: a
      root can't be deleted or renamed (#4850). A valid signature isn't enough (#4660): the
      verdict is on a path a standard user could swap before the installer starts it, and even the genuine
      uninstaller deletes its files by path, through any junction a standard user planted in the folder.
    -Mode Folder: exit 0 when -Path, with what an install put in it, or the nearest folder above it that exists, is
      admin-only (the uninstaller deletes nothing in one that isn't).
    -Mode CanLock: exit 0 when the install folder -Path is admin-only, with what an install put in it; 2 when it isn't
      but Replace can make it so; 1 when it can't:
      it holds something an install doesn't put there, it or a folder above it is a link or junction, or a
      folder above it isn't admin-only, so the folder itself could be replaced. Changes nothing (#4669).
    -Mode Replace: Lock for a folder CanLock answered 2 for: never left as it is, even if it looks admin-only by now.
      Whoever can change its permissions could make it look so for a moment (#5096). A folder Administrators own,
      made to look so before CanLock first sees it, is still taken as admin-only: its permissions can't show that
      someone has it open.
    -Mode Lock: leaves an admin-only install folder at -Path, as Program Files is, or exits 1 and says why. The
      folder that is there is never taken over (#5096): its permissions can be changed, but whoever opened it, or
      something in it, before that keeps the access they were given. A new folder is made beside it, owned by
      Administrators from the moment it exists, with only SYSTEM and Administrators able to change it and Users able
      to read and run what is in it. Then the old one is moved aside and the new one into its place. The old one is
      removed when it is empty; else it stays, as it was, with TaskSmack's old files in it, and the output says
      where. A folder that is in use can't be moved, and refuses the lock (#4669).

    Any error counts as not trusted. The first line written says why. Only Lock and Replace change anything, and
    nothing inside the old folder (#4659: an elevated delete in a folder a standard user can write follows their
    junctions; #4669: so does an elevated write). tests/tools/test_nsis_upgrade.py runs the script on temporary
    folders, unelevated.
.PARAMETER Mode
    Uninstaller, Folder, CanLock, Lock or Replace.
.PARAMETER Path
    The Uninstall.exe, or the folder.
#>
param(
    [Parameter(Mandatory)][ValidateSet('Uninstaller', 'Folder', 'CanLock', 'Lock', 'Replace')][string]$Mode,
    [Parameter(Mandatory)][string]$Path
)
$ErrorActionPreference = 'Stop'
# Windows' own modules only, before any command is looked up (#5060): the default list starts with the user's own
# Documents\WindowsPowerShell\Modules, where any program running as the user can put one.
$env:PSModulePath = "$PSHOME\Modules"

# SYSTEM, BUILTIN\Administrators, NT SERVICE\TrustedInstaller.
$TrustedSids = @('S-1-5-18', 'S-1-5-32-544', 'S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478464')
$Rights = [System.Security.AccessControl.FileSystemRights]
# What changes an item itself: its data, its attributes, its name and its security.
$ChangesItem = $Rights::WriteData -bor $Rights::AppendData -bor $Rights::WriteExtendedAttributes -bor
    $Rights::WriteAttributes -bor $Rights::Delete -bor $Rights::ChangePermissions -bor $Rights::TakeOwnership
# What lets someone replace a folder's child, or the folder: removing children, the folder's own name and security.
$ChangesChildren = $Rights::DeleteSubdirectoriesAndFiles -bor $Rights::Delete -bor $Rights::ChangePermissions -bor
    $Rights::TakeOwnership

# $Mask for $Item, without Delete when $Item is a volume's root directory (#4850): a root can't be deleted or renamed,
# so Delete there replaces nothing below it. Windows Sandbox's C:\ gives Authenticated Users Modify on the root itself.
function Get-ItemMask([string]$Item, $Mask) {
    $root = [System.IO.Path]::GetPathRoot($Item)
    if (-not $root -or $root.TrimEnd('\', '/') -ne $Item.TrimEnd('\', '/')) { return $Mask }
    return [System.Security.AccessControl.FileSystemRights]([int]$Mask -band (-bnot [int]$Rights::Delete))
}

# Why $Item can be changed by someone who isn't an administrator, or $null when no one can.
function Get-ChangeProblem([string]$Item, $Mask) {
    $info = Get-Item -LiteralPath $Item -Force
    if ($info.Attributes -band [System.IO.FileAttributes]::ReparsePoint) { return "$Item is a link or junction" }
    # .NET's own reader, not Get-Acl: no module to load, and the same answer in any PSModulePath.
    $acl = $info.GetAccessControl()
    $owner = $acl.GetOwner([System.Security.Principal.SecurityIdentifier]).Value
    if ($owner -notin $TrustedSids) { return "$Item is owned by $owner" }
    foreach ($rule in $acl.GetAccessRules($true, $true, [System.Security.Principal.SecurityIdentifier])) {
        if ($rule.AccessControlType -ne 'Allow') { continue }
        # An inherit-only entry (CREATOR OWNER's, say) applies to what is made inside, not to this item.
        if ($rule.PropagationFlags -band [System.Security.AccessControl.PropagationFlags]::InheritOnly) { continue }
        $sid = $rule.IdentityReference.Value
        if ($sid -in $TrustedSids) { continue }
        if (($rule.FileSystemRights -band $Mask) -ne 0) { return "$sid can change $Item" }
    }
    return $null
}

# Why $Target (a file or a folder) and the folders above it aren't admin-only, or $null when they are.
function Get-AdminOnlyProblem([string]$Target) {
    $full = [System.IO.Path]::GetFullPath($Target)
    $root = [System.IO.Path]::GetPathRoot($full)
    if (-not $root -or $root.StartsWith('\\')) { return "$full isn't on a local drive" }
    $drive = New-Object System.IO.DriveInfo($root)
    if ($drive.DriveType -ne 'Fixed' -or $drive.DriveFormat -ne 'NTFS') { return "$root isn't a fixed NTFS volume" }
    $item = Get-Item -LiteralPath $full -Force
    # A folder's children too: someone who may only delete what is in it could still swap a file there (#5096).
    $mask = if ($item.PSIsContainer) { $ChangesItem -bor $ChangesChildren } else { $ChangesItem }
    $problem = Get-ChangeProblem $full (Get-ItemMask $full $mask)
    if ($problem) { return $problem }
    $folder = if ($item.PSIsContainer) { $full } else { [System.IO.Path]::GetDirectoryName($full) }
    if (-not $item.PSIsContainer) {
        $problem = Get-ChangeProblem $folder (Get-ItemMask $folder ($ChangesItem -bor $ChangesChildren))
        if ($problem) { return $problem }
    }
    $parent = [System.IO.Path]::GetDirectoryName($folder)
    while ($parent) {
        $problem = Get-ChangeProblem $parent (Get-ItemMask $parent $ChangesChildren)
        if ($problem) { return $problem }
        $parent = [System.IO.Path]::GetDirectoryName($parent)
    }
    return $null
}

# What an install puts in its folder (CPack's file list): the only names a folder may hold for Lock to take it.
$InstallNames = @('TaskSmack.exe', 'TaskSmackHelper.exe', 'LICENSE.txt', 'Uninstall.exe', 'third_party_licenses', 'share')
# What a program started from its folder may load from there: a DLL, or a file or folder that says which to load.
$LoadedExtensions = @('.dll', '.manifest', '.config', '.local')
# A locked folder's security: Administrators own it; SYSTEM and Administrators have full control, Users read and run
# (0x1200a9); everything in it inherits that, and nothing is inherited from the folder above.
$LockedSddl = 'O:BAG:BAD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;0x1200a9;;;BU)'

# Whether $Item is a reparse point (a link, a junction, a mount point): its own attributes, never its target's.
function Test-ReparsePoint([string]$Item) {
    return ([System.IO.File]::GetAttributes($Item) -band [System.IO.FileAttributes]::ReparsePoint) -ne 0
}

# Why a folder above $Folder could be replaced by someone who isn't an administrator (and with it $Folder), or $null.
function Get-AboveProblem([string]$Folder) {
    $root = [System.IO.Path]::GetPathRoot($Folder)
    if (-not $root -or $root.StartsWith('\\')) { return "$Folder isn't on a local drive" }
    $drive = New-Object System.IO.DriveInfo($root)
    if ($drive.DriveType -ne 'Fixed' -or $drive.DriveFormat -ne 'NTFS') { return "$root isn't a fixed NTFS volume" }
    $parent = [System.IO.Path]::GetDirectoryName($Folder)
    while ($parent) {
        $problem = Get-ChangeProblem $parent (Get-ItemMask $parent $ChangesChildren)
        if ($problem) { return $problem }
        $parent = [System.IO.Path]::GetDirectoryName($parent)
    }
    return $null
}

# The first thing in $Folder an install doesn't put there (anything in share but share\tasksmack too), or $null.
function Get-ForeignEntry([string]$Folder) {
    foreach ($child in [System.IO.Directory]::EnumerateFileSystemEntries($Folder)) {
        if ([System.IO.Path]::GetFileName($child) -notin $InstallNames) { return $child }
    }
    $share = Join-Path $Folder 'share'
    if ([System.IO.Directory]::Exists($share)) {
        if (Test-ReparsePoint $share) { return "$share (a link or junction)" }
        foreach ($child in [System.IO.Directory]::EnumerateFileSystemEntries($share)) {
            if ([System.IO.Path]::GetFileName($child) -ne 'tasksmack') { return $child }
        }
    }
    return $null
}

# Why something in $Folder (not $Folder itself) can be changed by someone who isn't an administrator, or $null.
function Get-TreeProblem([string]$Folder) {
    foreach ($child in [System.IO.Directory]::GetFileSystemEntries($Folder)) {
        $problem = Get-EntryProblem $child
        if ($problem) { return $problem }
    }
    return $null
}

# Why $Item, a file or a folder with all it holds, can be changed by someone who isn't an administrator, or $null.
function Get-EntryProblem([string]$Item) {
    if (Test-ReparsePoint $Item) { return "$Item is a link or junction" }
    if (-not [System.IO.Directory]::Exists($Item)) { return Get-ChangeProblem $Item $ChangesItem }
    $problem = Get-ChangeProblem $Item ($ChangesItem -bor $ChangesChildren)
    if ($problem) { return $problem }
    return Get-TreeProblem $Item
}

# Why what an install put in $Folder, itself admin-only, can be changed by someone who isn't an administrator, or $null.
# A folder made admin-only by hand, or by a Lock that stopped half way, can still hold a user's own files or a junction,
# which an elevated write or delete would follow (#5096). So does a file Windows or .NET may load into a program started
# from the folder, whatever its name. Anything else there is never written, deleted or loaded.
function Get-ContentsProblem([string]$Folder) {
    $here = @([System.IO.Directory]::GetFileSystemEntries($Folder))
    foreach ($item in $here) {
        $name = [System.IO.Path]::GetFileName($item)
        if ($name -notin $InstallNames -and [System.IO.Path]::GetExtension($name) -notin $LoadedExtensions) { continue }
        if ($name -ne 'share') { $problem = Get-EntryProblem $item }
        elseif (Test-ReparsePoint $item) { $problem = "$item is a link or junction" }
        else {
            $problem = Get-ChangeProblem $item ($ChangesItem -bor $ChangesChildren)
            $ours = Join-Path $item 'tasksmack'
            $held = [System.IO.Directory]::Exists($item) -and ($ours -in [System.IO.Directory]::GetFileSystemEntries($item))
            if (-not $problem -and $held) { $problem = Get-EntryProblem $ours }
        }
        if ($problem) { return $problem }
    }
    return $null
}

# Why the install folder $Folder, the folders above it or what an install put in it can be changed by someone who isn't
# an administrator, or $null when none can.
function Get-InstallProblem([string]$Folder) {
    $problem = Get-AdminOnlyProblem $Folder
    if ($problem) { return $problem }
    return Get-ContentsProblem $Folder
}

# $Given as a full path. Throws for one with no folder after its drive: "C:" is the current folder of drive C to .NET.
function Get-InstallFolder([string]$Given) {
    if ($Given -notmatch '^[A-Za-z]:[\\/]+[^\\/]') { throw "it isn't a folder on a drive" }
    $full = [System.IO.Path]::GetFullPath($Given)
    if ($full -eq [System.IO.Path]::GetPathRoot($full)) { throw "it isn't a folder on a drive" }  # "C:\.", say
    return $full.TrimEnd('\')
}

# Why Lock can't take the install folder $Folder, or $null when it can. Changes nothing.
function Get-LockProblem([string]$Folder, [string]$Given) {
    # A short (8.3) name is another folder's, or no one's, once the folder it stood for has moved.
    if ($Folder -ne $Given.Replace('/', '\').TrimEnd('\')) { return "$Given is another name of $Folder, so that one has to be used" }
    if (-not [System.IO.Directory]::Exists($Folder)) { return "$Folder doesn't exist" }
    if (Test-ReparsePoint $Folder) { return "$Folder is a link or junction" }
    $foreign = Get-ForeignEntry $Folder
    if ($foreign) { return "$Folder holds $foreign, which isn't TaskSmack's" }
    return Get-AboveProblem $Folder
}

# $Folder's name with -$What- and a random part nobody can guess.
function Get-NameBeside([string]$Folder, [string]$What) {
    return "$Folder.$What-" + [System.Guid]::NewGuid().ToString('N')
}

# Moves a folder, trying for 5 seconds: a scanner may have something in it open for a moment. Fails when $To exists.
function Move-Folder([string]$From, [string]$To) {
    for ($try = 1; ; ++$try) {
        try { [System.IO.Directory]::Move($From, $To); return }
        catch {
            if ($try -ge 10) { throw "$From can't be moved, so something may be using it: $($_.Exception.InnerException.Message)" }
            Start-Sleep -Milliseconds 500
        }
    }
}

# Removes $Folder if it is empty and returns whether it did. Never recursively: an elevated delete of what is in it
# would follow a junction planted there (#4659).
function Remove-EmptyFolder([string]$Folder) {
    try { [System.IO.Directory]::Delete($Folder, $false); return $true } catch { return $false }
}

# Puts a new, empty folder with $Sddl as its security in $Folder's place, and returns where the old one is now, or $null
# when it was empty and is gone. The new one is made under a name nobody can guess and only then moved into place, which
# fails if someone has put a folder there meanwhile: .NET's CreateDirectory doesn't say whether it made the folder.
function Switch-ToNewFolder([string]$Folder, [string]$Sddl) {
    $security = New-Object System.Security.AccessControl.DirectorySecurity
    $security.SetSecurityDescriptorSddlForm($Sddl)
    $new = Get-NameBeside $Folder 'new'
    $old = Get-NameBeside $Folder 'old'
    $null = [System.IO.Directory]::CreateDirectory($new, $security)
    try { Move-Folder $Folder $old } catch { $null = Remove-EmptyFolder $new; throw }
    try { Move-Folder $new $Folder }
    catch {
        $why = $_.Exception.Message
        $null = Remove-EmptyFolder $new
        # The old one back, so nothing has changed. Nothing is installed in it: the lock is refused.
        try { [System.IO.Directory]::Move($old, $Folder) } catch { $why += " TaskSmack's old files are in $old." }
        throw $why
    }
    if (Remove-EmptyFolder $old) { return $null }
    return $old
}

try {
    switch ($Mode) {
        'Uninstaller' {
            $problem = Get-AdminOnlyProblem $Path
            if (-not $problem) { $problem = Get-ContentsProblem ([System.IO.Path]::GetDirectoryName([System.IO.Path]::GetFullPath($Path))) }
            if (-not $problem) { Write-Output "$Path is trusted: it and its folders can be changed only by administrators."; exit 0 }
            Write-Output "$Path is not trusted: $problem."
            exit 1
        }
        'Folder' {
            $existing = [System.IO.Path]::GetFullPath($Path)
            while ($existing -and -not (Test-Path -LiteralPath $existing)) { $existing = [System.IO.Path]::GetDirectoryName($existing) }
            if (-not $existing) { Write-Output "$Path has no folder above it that exists."; exit 1 }
            $problem = if (Test-Path -LiteralPath $Path -PathType Container) { Get-InstallProblem $existing } else { Get-AdminOnlyProblem $existing }
            if (-not $problem) { Write-Output "$Path can be changed only by administrators."; exit 0 }
            Write-Output "$Path isn't admin-only: $problem."
            exit 1
        }
        'CanLock' {
            $folder = Get-InstallFolder $Path
            if ([System.IO.Directory]::Exists($folder) -and -not (Get-InstallProblem $folder)) {
                Write-Output "$folder can be changed only by administrators."
                exit 0
            }
            $problem = Get-LockProblem $folder $Path
            if ($problem) { Write-Output "$folder can't be made admin-only: $problem."; exit 1 }
            Write-Output "$folder can be made admin-only."
            exit 2
        }
        { $_ -in 'Lock', 'Replace' } {
            $folder = Get-InstallFolder $Path
            if ($Mode -eq 'Lock' -and [System.IO.Directory]::Exists($folder) -and -not (Get-InstallProblem $folder)) {
                Write-Output "$folder can be changed only by administrators."
                exit 0
            }
            $problem = Get-LockProblem $folder $Path
            if ($problem) { Write-Output "$folder can't be made admin-only: $problem."; exit 1 }
            $old = Switch-ToNewFolder $folder $LockedSddl
            $problem = Get-AdminOnlyProblem $folder
            if ($problem) { Write-Output "$folder couldn't be made admin-only: $problem."; exit 1 }
            Write-Output "Made $folder admin-only: only SYSTEM and Administrators can change it."
            if ($old) { Write-Output "TaskSmack's old files are in $old. TaskSmack doesn't use them, and they can be deleted." }
            exit 0
        }
    }
} catch {
    Write-Output "$Path is not trusted: $($_.Exception.Message)"
    exit 1
}
