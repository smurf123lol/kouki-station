# Прошивка Kouki Station на Windows без установленного ESP-IDF.
#
#   powershell -File tools/flash-windows.ps1 -Port COM3
#
[CmdletBinding()]
param(
    [string]$Port = 'COM3',
    [int]$Baud = 921600,
    [string]$BuildDir = ''
)

$ErrorActionPreference = 'Stop'

$repo = Split-Path -Parent $PSScriptRoot
if (-not $BuildDir) {
    # Ищем сначала в firmware/_scratch/build-master, затем в firmware/build
    $candidates = @(
        (Join-Path $repo 'firmware\_scratch\build-master'),
        (Join-Path $repo 'firmware\build')
    )
    foreach ($cand in $candidates) {
        if (Test-Path (Join-Path $cand 'kouki_station.bin')) {
            $BuildDir = $cand
            break
        }
    }
}

if (-not $BuildDir -or -not (Test-Path $BuildDir)) {
    throw "Каталог сборки не найден. Укажите -BuildDir."
}

$bootloader = Join-Path $BuildDir 'bootloader\bootloader.bin'
$partitions = Join-Path $BuildDir 'partition_table\partition-table.bin'
$otadata    = Join-Path $BuildDir 'ota_data_initial.bin'
$app        = Join-Path $BuildDir 'kouki_station.bin'
$srmodels   = Join-Path $BuildDir 'srmodels\srmodels.bin'

foreach ($f in @($bootloader, $partitions, $app)) {
    if (-not (Test-Path $f)) {
        throw "Нет файла $f — проверьте сборку."
    }
}

$modelArgs = @()
if ((Test-Path $srmodels) -and ((Get-Item $srmodels).Length -gt 1024)) {
    $modelArgs = @('0x820000', $srmodels)
} else {
    Write-Host 'srmodels.bin нет или пустой: прошиваю без внешнего раздела моделей' -ForegroundColor Yellow
}

$otaArgs = @()
if (Test-Path $otadata) {
    $otaArgs = @('0xf000', $otadata)
}

python -m esptool version | Out-Null
if ($LASTEXITCODE -ne 0) {
    throw 'esptool не найден (python -m esptool). Установите: pip install esptool'
}

Write-Host "Пишу $Port на $Baud из $BuildDir..." -ForegroundColor Cyan

$flashArgs = @(
    '--chip', 'esp32s3',
    '-p', $Port,
    '-b', $Baud,
    '--before', 'default_reset',
    '--after', 'hard_reset',
    'write_flash',
    '--flash_mode', 'dio',
    '--flash_size', '16MB',
    '--flash_freq', '80m',
    '0x0', $bootloader,
    '0x8000', $partitions
)

if ($otaArgs.Count -gt 0) {
    $flashArgs += $otaArgs
}

$flashArgs += @('0x20000', $app)

if ($modelArgs.Count -gt 0) {
    $flashArgs += $modelArgs
}

python -m esptool @flashArgs

if ($LASTEXITCODE -ne 0) {
    throw "esptool вернул код $LASTEXITCODE"
}

Write-Host "Готово. Плата перезагрузилась; монитор порта: python -m serial.tools.miniterm $Port 115200" -ForegroundColor Green
