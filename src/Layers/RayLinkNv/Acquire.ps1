param([Alias('Archive')][string]$Source)
$ErrorActionPreference = 'Stop'
$manifest = Get-Content -Raw (Join-Path $PSScriptRoot 'sdk.json') | ConvertFrom-Json
$root = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..\..\..\_build\vendor\Streamline'))
$include = Join-Path $root 'include'
$runtime = Join-Path $root 'runtime'
foreach ($dir in $include,$runtime) { [void][IO.Directory]::CreateDirectory($dir) }
$Archive = Join-Path $root 'streamline.zip'
if ($Source) {
    $inputFile = (Resolve-Path -LiteralPath $Source).Path
    if ((Get-FileHash -LiteralPath $inputFile).Hash -ne $manifest.sha256) { throw 'Unexpected source archive hash' }
    if (!(Test-Path -LiteralPath $Archive) -or (Get-FileHash -LiteralPath $Archive).Hash -ne $manifest.sha256) {
        Copy-Item -LiteralPath $inputFile -Destination $Archive
    }
}
elseif (!(Test-Path -LiteralPath $Archive)) {
    $partial = Join-Path $root ([guid]::NewGuid().ToString() + '.download')
    Invoke-WebRequest -UseBasicParsing -Uri $manifest.url -OutFile $partial
    if ((Get-FileHash -LiteralPath $partial).Hash -ne $manifest.sha256) { throw 'Unexpected download hash' }
    Copy-Item -LiteralPath $partial -Destination $Archive
}
if ((Get-FileHash -LiteralPath $Archive).Hash -ne $manifest.sha256) { throw 'Unexpected NVIDIA archive hash' }
Add-Type -AssemblyName System.IO.Compression.FileSystem
$zip = [IO.Compression.ZipFile]::OpenRead((Resolve-Path -LiteralPath $Archive).Path)
try {
    foreach ($entry in $zip.Entries) {
        if ($entry.FullName -match '^include/(?!sl_nvperf\.h$)[a-z0-9_]+\.h$') {
            [IO.Compression.ZipFileExtensions]::ExtractToFile($entry,(Join-Path $include $entry.Name),$true)
        }
    }
    $pins = foreach ($file in $manifest.runtime.psobject.Properties) {
        $name = $file.Name
        if ($name -notmatch '^[a-z0-9_.-]+$') { throw "Unexpected file name $name" }
        $src = if ($name -in 'license.txt','3rd-party-licenses.md') { $name } else { "bin/x64/$name" }
        $dest = Join-Path $runtime $name
        [IO.Compression.ZipFileExtensions]::ExtractToFile($zip.GetEntry($src),$dest,$true)
        if ((Get-FileHash -LiteralPath $dest).Hash -ne $file.Value) { throw "Bad hash for $name" }
        if ($name.EndsWith('.dll')) {
            $signature = Get-AuthenticodeSignature -LiteralPath $dest
            if ($signature.Status -ne 'Valid' -or $signature.SignerCertificate.GetNameInfo(
                [Security.Cryptography.X509Certificates.X509NameType]::SimpleName,$false) -ne 'NVIDIA Corporation') {
                throw "Untrusted NVIDIA signature for $name ($($signature.Status))"
            }
            '{L"' + $name + '", "' + $file.Value + '"},'
        }
    }
    $pins | Set-Content -Encoding Ascii (Join-Path $include 'RayLinkPins.inl')
    $manifest.runtime.psobject.Properties.Name | ForEach-Object { Join-Path $runtime $_ } |
        Set-Content -Encoding UTF8 (Join-Path $root 'verified-files.txt')
}
finally { $zip.Dispose() }
