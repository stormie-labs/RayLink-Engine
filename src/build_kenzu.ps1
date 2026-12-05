param(
    [string]$MSBuild = '',
    [ValidateRange(1,16)][int]$Jobs = 2,
    [switch]$PrepareOnly,
    [switch]$RebuildShaders
)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$shaderRoot = Join-Path $PSScriptRoot '3rd party/FidelityFX-FSR3'
$sdk = Join-Path $root '_build/deps/FidelityFX-SDK'
$compiler = Join-Path $sdk 'sdk/tools/binary_store/FidelityFX_SC.exe'
function Run([string]$Program, [string[]]$Arguments) {
    & $Program @Arguments
    if ($LASTEXITCODE -ne 0) { throw "$Program failed with exit $LASTEXITCODE" }
}
Push-Location $root
try {
    if (-not (Test-Path -LiteralPath $compiler)) {
        if (Test-Path -LiteralPath $sdk) { throw "Incomplete SDK cache: $sdk. Inspect it before retrying." }
        New-Item -ItemType Directory -Path (Split-Path -Parent $sdk) -Force | Out-Null
        Run git @('clone','--depth','1','--branch','v1.1.4','--filter=blob:none','--sparse',
            'https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK.git',$sdk)
        Run git @('-C',$sdk,'sparse-checkout','set','--no-cone','/sdk/tools/binary_store/')
    }
    $revision = (& git -C $sdk rev-parse HEAD).Trim()
    if ($LASTEXITCODE -ne 0) { throw 'Cannot verify the FidelityFX SDK checkout.' }
    $tag = (& git -C $sdk rev-parse 'v1.1.4^{commit}').Trim()
    if ($LASTEXITCODE -ne 0 -or $revision -ne $tag) { throw 'Expected the pinned FidelityFX SDK v1.1.4 checkout.' }
    $inputs = @(
        (Join-Path $shaderRoot 'include'), (Join-Path $shaderRoot 'shaders'),
        (Join-Path $shaderRoot 'src/backends/dx12/shaders')
    ) | ForEach-Object { Get-ChildItem -LiteralPath $_ -File -Recurse }
    $inputs += Get-Item -LiteralPath (Join-Path $shaderRoot 'compile_shaders.ps1'),(Join-Path $shaderRoot 'compile_shaders_dx12.ps1'),$compiler
    $hashes = $inputs | Sort-Object FullName | ForEach-Object { (Get-FileHash -LiteralPath $_.FullName -Algorithm SHA256).Hash }
    $hashText = $hashes -join "`n"
    $stamp = Join-Path $root '_build/deps/fsr-shader-inputs.txt'
    $same = (Test-Path -LiteralPath $stamp) -and ([System.IO.File]::ReadAllText($stamp) -eq $hashText)
    $dx12Count = @(Get-ChildItem -LiteralPath (Join-Path $shaderRoot 'generated_dx12') -Filter '*_permutations.h' -ErrorAction SilentlyContinue).Count
    $upscaleCount = @(Get-ChildItem -LiteralPath (Join-Path $shaderRoot 'generated') -Filter '*.h' -ErrorAction SilentlyContinue).Count
    if ($RebuildShaders -or -not $same -or $dx12Count -ne 72 -or $upscaleCount -eq 0) {
        Run powershell.exe @('-NoLogo','-NoProfile','-ExecutionPolicy','Bypass','-File',(Join-Path $shaderRoot 'compile_shaders.ps1'))
        Run powershell.exe @('-NoLogo','-NoProfile','-ExecutionPolicy','Bypass','-File',(Join-Path $shaderRoot 'compile_shaders_dx12.ps1'),'-Compiler',$compiler)
        [System.IO.File]::WriteAllText($stamp,$hashText)
    }
    if ($PrepareOnly) { Write-Host 'FSR dependencies prepared.'; return }
    if (-not $MSBuild) {
        $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio/Installer/vswhere.exe'
        if (-not (Test-Path -LiteralPath $vswhere)) { throw 'Visual Studio Installer/vswhere.exe is missing. Pass -MSBuild explicitly.' }
        $MSBuild = (& $vswhere -latest -products '*' -requires Microsoft.Component.MSBuild -find 'MSBuild/**/Bin/amd64/MSBuild.exe' | Select-Object -First 1)
    }
    if (-not $MSBuild -or -not (Test-Path -LiteralPath $MSBuild)) { throw 'MSBuild was not found.' }
    # The template solution builds the dedicated DX12 project in its DX11-AVX configuration.
    Run $MSBuild @((Join-Path $PSScriptRoot 'engine-vs2022.sln'),'-t:xrEngineDX12','-p:Configuration=DX11-AVX',
        '-p:Platform=x64','-p:CL_MPCount=4',"-m:$Jobs",'-nr:false','-nologo','-v:minimal')
    $output = Join-Path $root '_build/_game/bin_dbg/AnomalyDX12AVX.exe'
    if (-not (Test-Path -LiteralPath $output)) { throw 'Build returned successfully but the DX12 executable is missing.' }
    Write-Host "DX12 executable: $output"
} finally { Pop-Location }
