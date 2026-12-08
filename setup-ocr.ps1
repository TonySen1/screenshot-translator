# Windows x64, PowerShell 5.1+. Run once at build/package time, never at capture time.
# Downloads and verifies ONNX Runtime C API DLL, minimal VC++ runtime DLLs, and 3 PaddleOCR ONNX models.
# Zero Python, OpenCV, NumPy, or Pillow dependencies (~49 MB total).
[CmdletBinding()]
param(
    [string]$CacheDirectory = $(if ($env:PI_SCRATCH_DIR) { Join-Path $env:PI_SCRATCH_DIR 'ocr-downloads' } else { Join-Path $env:TEMP 'screenshot-translator-ocr-cache' }),
    [switch]$Offline
)
$ErrorActionPreference = 'Stop'
if (-not [Environment]::Is64BitOperatingSystem) { throw 'OCR requires 64-bit Windows 10/11.' }
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
Add-Type -AssemblyName System.IO.Compression.FileSystem

$root = $PSScriptRoot
$manifestPath = Join-Path $root 'ocr\runtime-lock.json'
$manifest = Get-Content -Raw -LiteralPath $manifestPath | ConvertFrom-Json
$cache = [IO.Path]::GetFullPath($CacheDirectory)
New-Item -ItemType Directory -Force -Path $cache | Out-Null

function Get-CachedFile {
    param([string]$Name, [string]$Url, [string]$Sha256)
    $dest = Join-Path $cache $Name
    if ((Test-Path -LiteralPath $dest) -and
        ((Get-FileHash -LiteralPath $dest -Algorithm SHA256).Hash.ToLowerInvariant() -eq $Sha256)) {
        return $dest
    }
    if ($Offline) { throw "Offline cache missing or checksum mismatch: $dest" }
    $part = "$dest.part"
    for ($attempt = 1; $attempt -le 3; $attempt++) {
        try {
            Write-Host "Download: $Name"
            Invoke-WebRequest -UseBasicParsing -Uri $Url -OutFile $part
            $actual = (Get-FileHash -LiteralPath $part -Algorithm SHA256).Hash.ToLowerInvariant()
            if ($actual -ne $Sha256) { throw "SHA256 mismatch for ${Name}: got $actual, expected $Sha256" }
            Move-Item -LiteralPath $part -Destination $dest -Force
            return $dest
        } catch {
            if (Test-Path -LiteralPath $part) { Remove-Item -LiteralPath $part -Force }
            if ($attempt -eq 3) { throw }
            Start-Sleep -Seconds $attempt
        }
    }
}

$ortZip = Get-CachedFile -Name $manifest.onnxruntime.name -Url $manifest.onnxruntime.url -Sha256 $manifest.onnxruntime.sha256
$vcAppx = Get-CachedFile -Name $manifest.vc_runtime.name  -Url $manifest.vc_runtime.url  -Sha256 $manifest.vc_runtime.sha256
$modelFiles = @()
foreach ($m in $manifest.models) {
    $modelFiles += @{ Name = $m.name; Path = (Get-CachedFile -Name $m.name -Url $m.url -Sha256 $m.sha256) }
}

$build = Join-Path $root 'build'
New-Item -ItemType Directory -Force -Path $build | Out-Null
$stage  = Join-Path $build ('ocr-stage-' + [Guid]::NewGuid().ToString('N'))
$target = Join-Path $build 'ocr'
$backup = Join-Path $build ('ocr-old-' + [Guid]::NewGuid().ToString('N'))

try {
    New-Item -ItemType Directory -Path $stage | Out-Null
    $modelsDir = Join-Path $stage 'models'
    New-Item -ItemType Directory -Path $modelsDir | Out-Null

    # 1. Extract onnxruntime.dll
    $z = [IO.Compression.ZipFile]::OpenRead($ortZip)
    try {
        $entry = $z.Entries | Where-Object { $_.FullName -like "*$($manifest.onnxruntime.dll_entry)" } | Select-Object -First 1
        if (-not $entry) { throw "Missing $($manifest.onnxruntime.dll_entry) in $($manifest.onnxruntime.name)" }
        [IO.Compression.ZipFileExtensions]::ExtractToFile($entry, (Join-Path $stage 'onnxruntime.dll'), $true)
    } finally {
        $z.Dispose()
    }

    # 2. Extract minimal VC++ runtime DLLs next to onnxruntime.dll
    $z = [IO.Compression.ZipFile]::OpenRead($vcAppx)
    try {
        foreach ($dll in $manifest.vc_runtime.dlls) {
            $entry = $z.Entries | Where-Object { $_.FullName -ieq $dll } | Select-Object -First 1
            if (-not $entry) { throw "Missing $dll in $($manifest.vc_runtime.name)" }
            [IO.Compression.ZipFileExtensions]::ExtractToFile($entry, (Join-Path $stage $dll), $true)
        }
    } finally {
        $z.Dispose()
    }

    # 3. Copy verified ONNX models and lockfile
    foreach ($m in $modelFiles) {
        Copy-Item -LiteralPath $m.Path -Destination (Join-Path $modelsDir $m.Name) -Force
    }
    Copy-Item -LiteralPath $manifestPath -Destination (Join-Path $stage 'runtime-lock.json') -Force

    if (Test-Path -LiteralPath $target) { Move-Item -LiteralPath $target -Destination $backup }
    try {
        Move-Item -LiteralPath $stage -Destination $target
    } catch {
        if (Test-Path -LiteralPath $backup) { Move-Item -LiteralPath $backup -Destination $target }
        throw
    }
    if (Test-Path -LiteralPath $backup) { Remove-Item -LiteralPath $backup -Recurse -Force }

    $totalBytes = (Get-ChildItem -LiteralPath $target -Recurse -File | Measure-Object Length -Sum).Sum
    Write-Host ("Native OCR runtime ready: {0} ({1:N2} MB)" -f $target, ($totalBytes / 1MB))
    Write-Host 'Ship the entire build\ocr directory next to the application. No Python required.'
} finally {
    if (Test-Path -LiteralPath $stage) { Remove-Item -LiteralPath $stage -Recurse -Force }
}
