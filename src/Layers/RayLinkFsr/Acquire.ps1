[CmdletBinding(DefaultParameterSetName='Verify')]
param(
    [switch]$Intel,
    [Parameter(ParameterSetName='Online', Mandatory=$true)][switch]$Fetch,
    [Parameter(ParameterSetName='Offline', Mandatory=$true)][string]$Source
)
$ErrorActionPreference = 'Stop'
$vendor = if ($Intel) { 'XeSS' } else { 'FidelityFX' }
$repository = if ($Intel) { 'intel/xess' } else { 'GPUOpen-LibrariesAndSDKs/FidelityFX-SDK' }
$directory = if ($Intel) { 'intel-sdk' } else { 'sdk' }
$manifest = Get-Content -Raw -LiteralPath (Join-Path $PSScriptRoot "$directory.json") | ConvertFrom-Json
$base = "https://raw.githubusercontent.com/$repository/" + $manifest.commit
$cache = Join-Path $PSScriptRoot $directory
$allowed = @($manifest.files.PSObject.Properties.Name)

function Assert-CacheContents([string]$directory) {
    if ((Get-Item -Force -LiteralPath $directory).Attributes -band [IO.FileAttributes]::ReparsePoint) {
        throw "Unexpected linked SDK directory $directory"
    }
    foreach ($item in Get-ChildItem -Force -LiteralPath $directory) {
        if ($item.Attributes -band [IO.FileAttributes]::ReparsePoint) {
            throw "Unexpected linked SDK entry $($item.FullName)"
        }
        if ($item.PSIsContainer) { Assert-CacheContents $item.FullName }
        elseif ($item.FullName.Substring($cache.Length + 1).Replace('\','/') -notin $allowed) {
            throw "Unexpected SDK file $($item.FullName)"
        }
    }
}

if (Test-Path -LiteralPath $cache) { Assert-CacheContents $cache }
if ($Fetch) {
    # Keep platform certificate validation. Windows PowerShell may otherwise negotiate legacy TLS.
    [Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
}
foreach ($entry in $manifest.files.PSObject.Properties) {
    $file = Join-Path $cache $entry.Name
    if (!(Test-Path -LiteralPath $file)) {
        if (!$Fetch -and !$Source) { throw "Missing $file. Run Acquire.ps1 -Fetch or -Source <offline SDK root>." }
        New-Item -ItemType Directory -Force (Split-Path $file) | Out-Null
        if ($Source) { Copy-Item -LiteralPath (Join-Path $Source $entry.Name) -Destination $file }
        else { Invoke-WebRequest -UseBasicParsing -MaximumRedirection 0 "$base/$($entry.Name)" -OutFile $file }
    }
    if ((Get-FileHash -LiteralPath $file -Algorithm SHA256).Hash -ne $entry.Value) {
        throw "$vendor integrity check failed for $file"
    }
}
Assert-CacheContents $cache
Write-Output "Verified $vendor SDK $($manifest.version) at $($manifest.commit)"
