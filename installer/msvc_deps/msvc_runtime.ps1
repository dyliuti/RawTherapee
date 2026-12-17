# Shared by the dependency recipes and the engine driver. Never mix build
# trees, generated headers or install prefixes between CRTs.
$Runtime = $Runtime.ToUpperInvariant()
$md = $Runtime -eq 'MD'
$suffix = if ($md) { '-md' } else { '' }
$cmakeRuntime = if ($md) { 'MultiThreadedDLL' } else { 'MultiThreaded' }
$installer = Split-Path $PSScriptRoot -Parent
$basePrefix = Join-Path $installer "msvc-prefix$suffix"
$srcdir = Join-Path $PSScriptRoot "src$suffix"
$blddir = Join-Path $PSScriptRoot "build$suffix"
if (-not $Prefix) { $Prefix = $basePrefix }
$Prefix = [IO.Path]::GetFullPath($Prefix)
$otherSuffix = if ($md) { '' } else { '-md' }
foreach ($name in @('msvc-prefix', 'msvc-prefix-pe')) {
    $other = Join-Path $installer "$name$otherSuffix"
    if (($Prefix.TrimEnd('\') + '\').StartsWith("$other\", [StringComparison]::OrdinalIgnoreCase)) {
        throw "Refusing to write /$Runtime into $other"
    }
}
