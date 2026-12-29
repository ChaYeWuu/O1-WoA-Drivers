$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$appProj = Join-Path $root 'src\O1DriverUpdater.App\O1DriverUpdater.App.csproj'
$relDir = Join-Path $root 'dist\release'

New-Item -ItemType Directory -Force $relDir | Out-Null

function Publish-Target([string]$rid, [string]$outName) {
    $stage = Join-Path $root "dist\_stage_$rid"
    if (Test-Path $stage) { Remove-Item $stage -Recurse -Force }
    Write-Host "`n[构建] 发布独立单文件 $rid -> $outName ..." -ForegroundColor Cyan
    & dotnet publish $appProj -c Release -r $rid --self-contained true `
        -p:PublishSingleFile=true `
        -p:IncludeNativeLibrariesForSelfExtract=true `
        -p:EnableCompressionInSingleFile=true `
        -p:DebugType=none `
        -p:DebugSymbols=false `
        -o $stage | Out-Host
    if ($LASTEXITCODE -ne 0) { throw "dotnet publish ($rid) failed" }

    $srcExe = Join-Path $stage 'O1DriverUpdater.exe'
    $dstExe = Join-Path $relDir $outName
    Copy-Item $srcExe $dstExe -Force
    $sha = (Get-FileHash -Algorithm SHA256 $dstExe).Hash.ToLowerInvariant()
    $mb = [math]::Round((Get-Item $dstExe).Length / 1MB, 2)
    Write-Host "✓ 生成完成：$dstExe ($mb MiB)  SHA-256=$sha" -ForegroundColor Green
    return "$sha  $outName"
}

$sums = @()
$sums += Publish-Target 'win-arm64' 'O1DriverUpdater-v1.2.0-arm64.exe'
$sums += Publish-Target 'win-x64'   'O1DriverUpdater-v1.2.0-x64.exe'

$sumFile = Join-Path $relDir 'SHA256SUMS.txt'
[System.IO.File]::WriteAllLines($sumFile, $sums, [System.Text.UTF8Encoding]::new($false))
Write-Host "`n✓ 校验文件已写入：$sumFile" -ForegroundColor Green
Get-Content $sumFile
