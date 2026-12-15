# Only reset the portable data inside a configured InlongSlicer build tree.
param(
    [Parameter(Mandatory)][string] $BuildRoot,
    [Parameter(Mandatory)][ValidateSet('Release', 'SingleConfig', 'Install', 'InlongOnly')][string] $Layout,
    [ValidatePattern('^[a-zA-Z0-9_-]*$')][string] $Configuration = 'Release'
)
$ErrorActionPreference = 'Stop'
$root = [IO.Path]::GetFullPath($BuildRoot).TrimEnd('\', '/')
$cache = Get-Content -LiteralPath (Join-Path $root 'CMakeCache.txt')
if ($cache -notcontains 'CMAKE_PROJECT_NAME:STATIC=InlongSlicer' -or
    $cache -notcontains ('CMAKE_CACHEFILE_DIR:INTERNAL=' + $root.Replace('\', '/'))) {
    throw "Unexpected InlongSlicer build root: $root"
}
$relative = switch ($Layout) {
    'Release'      { "src\$Configuration" }
    'SingleConfig' { 'src' }
    'Install'      { 'InlongSlicer' }
    'InlongOnly'   { 'InlongSlicer_InlongOnly' }
}
$output = [IO.Path]::GetFullPath((Join-Path $root $relative))
$data = Join-Path $output 'data_dir'
if (-not $data.StartsWith($root + '\', [StringComparison]::OrdinalIgnoreCase)) {
    throw "Unexpected portable data path: $data"
}
function Assert-LocalEntry([IO.FileSystemInfo] $Entry) {
    if ($Entry.Attributes -band [IO.FileAttributes]::ReparsePoint) {
        throw "Refusing to reset a redirected path: $($Entry.FullName)"
    }
}
for ($dir = [IO.DirectoryInfo]::new($data); $null -ne $dir; $dir = $dir.Parent) {
    if (Test-Path -LiteralPath $dir.FullName) {
        Assert-LocalEntry (Get-Item -Force -LiteralPath $dir.FullName)
    }
    if ($dir.FullName -eq $root) { break }
}
if ($Layout -in 'Release','SingleConfig' -and $Configuration -ne 'Release') {
    [void][IO.Directory]::CreateDirectory($data)
    return
}
if (Test-Path -LiteralPath $data) {
    if (-not (Test-Path -LiteralPath $data -PathType Container)) { throw "Expected a directory: $data" }
    # Reject nested junctions before removing any entry, including hidden files.
    $pending = [Collections.Generic.Stack[string]]::new()
    $pending.Push($data)
    while ($pending.Count) {
        foreach ($item in Get-ChildItem -LiteralPath $pending.Pop() -Force) {
            Assert-LocalEntry $item
            if ($item.PSIsContainer) { $pending.Push($item.FullName) }
        }
    }
}
# InlongOnly swaps a checked staging tree atomically. The old data stays with
# the previous package until publication succeeds, so rollback remains possible.
if ($Layout -eq 'InlongOnly') { return }
[void][IO.Directory]::CreateDirectory($data)
foreach ($item in Get-ChildItem -LiteralPath $data -Force) {
    Remove-Item -LiteralPath $item.FullName -Force -Recurse
}
if (Get-ChildItem -LiteralPath $data -Force) { throw "Portable data directory is not empty: $data" }
Write-Output "Reset portable data directory: $data"
