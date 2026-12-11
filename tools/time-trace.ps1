<#
.SYNOPSIS
    Collect Clang -ftime-trace JSON files and open them in chrome://tracing (Windows).
.DESCRIPTION
    The PowerShell twin of tools/time-trace.sh (#4907): the same arguments, output and exit codes.

    Merges the trace files of build\<preset> (default: win-debug) into
    build\<preset>\time-trace-merged.json and opens it. -List only lists the trace files.
    The build must be configured with -DTASKSMACK_ENABLE_TIME_TRACE=ON (clang-cl writes the same
    .json files beside its object files that Clang does on Linux).

    Exit codes: 0 done (or help), 1 for an unknown option, a second preset, a missing build
    directory, or no trace files.
.PARAMETER Preset
    Positional: the preset whose build\<preset> directory to read. Default: win-debug.
.PARAMETER List
    -List (or --list): list the trace files without merging or opening.
.PARAMETER NoOpen
    -NoOpen (or --no-open): merge but don't open the merged file (the .sh only opens when xdg-open exists).
.EXAMPLE
    pwsh tools/time-trace.ps1
.EXAMPLE
    pwsh tools/time-trace.ps1 -List win-release
#>
#Requires -Version 7
# Arguments are read from $args, not a param block, so that an unknown option or a second preset exits 1
# with the usage, as time-trace.sh does, instead of PowerShell's own binding error.
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

$RepoRoot = Split-Path -Parent $PSScriptRoot
$preset = 'win-debug'
$presetSet = $false
$listOnly = $false
$noOpen = $false

function Write-Usage {
    @'
Usage: time-trace.ps1 [-List] [-NoOpen] [preset]

Merge the Clang -ftime-trace JSON files of build\<preset> (default: win-debug) into
build\<preset>\time-trace-merged.json and open it. -List only lists the trace files;
-NoOpen merges without opening. The build must be configured with -DTASKSMACK_ENABLE_TIME_TRACE=ON.
'@
}

function Write-Err([string]$Message) {
    [Console]::Error.WriteLine($Message)
}

foreach ($arg in $args) {
    switch -Regex ($arg) {
        '^(-|--)list$' { $listOnly = $true; continue }
        '^(-|--)no-?open$' { $noOpen = $true; continue }
        '^(-h|--help|-help|-\?|/\?)$' { Write-Usage; exit 0 }
        '^-' { Write-Err "Error: Unknown option: $arg"; Write-Usage; exit 1 }
        default {
            if ($presetSet) {
                Write-Err "Error: more than one preset given: $preset, $arg"
                exit 1
            }
            $preset = $arg
            $presetSet = $true
        }
    }
}

$buildDir = Join-Path (Join-Path $RepoRoot 'build') $preset
if (-not (Test-Path -LiteralPath $buildDir -PathType Container)) {
    Write-Err "Error: Build directory not found: $buildDir"
    Write-Err "Configure first: cmake --preset $preset -DTASKSMACK_ENABLE_TIME_TRACE=ON"
    exit 1
}

# Collect all trace JSON files. Clang emits each trace beside its object file under CMakeFiles\, named
# after the object without its .o/.obj suffix (Foo.cpp.obj -> Foo.cpp.json). Matching on the source
# suffix keeps out CMake's own JSON there (CXXDependInfo.json, InstallScripts.json, ...), which holds
# no trace events.
$buildFull = (Resolve-Path -LiteralPath $buildDir).ProviderPath
$traceFiles = @(
    Get-ChildItem -LiteralPath $buildFull -Recurse -File -ErrorAction SilentlyContinue |
        Where-Object {
            $_.FullName.Replace('\', '/') -like '*/CMakeFiles/*' -and
            $_.Name -match '\.(cpp|cc|cxx|c)\.json$'
        } |
        ForEach-Object { $_.FullName }
)
# Sorted by ordinal comparison of the '/'-separated path, as sort(1) does in the C locale.
$traceFiles = @($traceFiles | ForEach-Object { $_.Replace('\', '/') })
[Array]::Sort($traceFiles, [StringComparer]::Ordinal)

if ($traceFiles.Count -eq 0) {
    Write-Err "No -ftime-trace JSON files found in $buildDir."
    Write-Err 'Make sure the build was configured with -DTASKSMACK_ENABLE_TIME_TRACE=ON'
    exit 1
}

Write-Host "Found $($traceFiles.Count) trace file(s) in ${buildDir}:"
$prefix = $buildFull.TrimEnd('\', '/').Replace('\', '/') + '/'
foreach ($file in $traceFiles) {
    $relative = if ($file.StartsWith($prefix, [StringComparison]::OrdinalIgnoreCase)) { $file.Substring($prefix.Length) } else { $file }
    Write-Host "  $($relative)"
}

if ($listOnly) {
    exit 0
}

# Merge all trace events into a single JSON object for chrome://tracing.
$merged = Join-Path $buildDir 'time-trace-merged.json'
Write-Host ''
Write-Host "Merging into: $merged"

$eventCount = 0
$stream = [System.IO.File]::Create($merged)
try {
    $options = [System.Text.Json.JsonWriterOptions]::new()
    $options.Indented = $true
    $options.Encoder = [System.Text.Encodings.Web.JavaScriptEncoder]::UnsafeRelaxedJsonEscaping
    $writer = [System.Text.Json.Utf8JsonWriter]::new($stream, $options)
    try {
        $writer.WriteStartObject()
        $writer.WriteStartArray('traceEvents')
        foreach ($file in $traceFiles) {
            $document = $null
            try {
                $document = [System.Text.Json.JsonDocument]::Parse([System.ReadOnlyMemory[byte]]::new([System.IO.File]::ReadAllBytes($file)))
                $root = $document.RootElement
                $events = $null
                if ($root.ValueKind -eq [System.Text.Json.JsonValueKind]::Object) {
                    # The last "traceEvents" wins, as in Python's json.loads.
                    foreach ($property in $root.EnumerateObject()) {
                        if ($property.Name -ceq 'traceEvents') {
                            $events = if ($property.Value.ValueKind -eq [System.Text.Json.JsonValueKind]::Array) { $property.Value } else { $null }
                        }
                    }
                }
                elseif ($root.ValueKind -eq [System.Text.Json.JsonValueKind]::Array) {
                    $events = $root
                }
                if ($null -ne $events) {
                    foreach ($traceEvent in $events.EnumerateArray()) {
                        $traceEvent.WriteTo($writer)
                        $eventCount++
                    }
                }
            }
            catch {
                Write-Err "  Warning: skipping ${file}: $($_.Exception.Message)"
            }
            finally {
                if ($null -ne $document) { $document.Dispose() }
            }
        }
        $writer.WriteEndArray()
        $writer.WriteString('displayTimeUnit', 'ms')
        $writer.WriteEndObject()
        $writer.Flush()
    }
    finally {
        $writer.Dispose()
    }
}
finally {
    $stream.Dispose()
}
Write-Host "Merged $eventCount events from $($traceFiles.Count) files."

Write-Host ''
Write-Host 'Open the merged trace in your browser:'
Write-Host "  1. Go to chrome://tracing (or edge://tracing)"
Write-Host "  2. Click 'Load' and select: $merged"
Write-Host ''
Write-Host 'Alternatively, use Perfetto UI: https://ui.perfetto.dev'

# Try to open it with the file's default app, as the .sh does with xdg-open; never a failure.
if (-not $noOpen) {
    try { Invoke-Item -LiteralPath $merged } catch { }
}
