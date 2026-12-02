# Build (and optionally flash) HaLowRouter with arduino-cli and the Heltec ESP_HaLow core.
#
#   .\build.ps1                 # set up toolchain on first run, then compile
#   .\build.ps1 -Port COM7      # compile and flash over USB
#   .\build.ps1 -Clean          # full rebuild (wipes the output, skips the core cache)
#
# The SDK (arduino-cli + Heltec core + compiler) lives in -SdkDir, by default
# %LOCALAPPDATA%\HaLowRouter-sdk. Keep that path SHORT: the GCC toolchain's
# internal include paths otherwise exceed the Windows 260-character limit
# ("fatal error: bits/c++config.h: No such file or directory").
# It does not touch an existing Arduino IDE installation.
param(
  [string]$Port = "",
  [switch]$Clean,
  [string]$CliVersion = "1.1.1",
  [string]$SdkDir = (Join-Path $env:LOCALAPPDATA "HaLowRouter-sdk")
)
$ErrorActionPreference = "Stop"
# Run a native command without PowerShell 5.1 turning its stderr output into errors.
function Invoke-Native([scriptblock]$Cmd) {
  $old = $ErrorActionPreference; $ErrorActionPreference = "Continue"
  try { & $Cmd 2>&1 | ForEach-Object { "$_" } } finally { $ErrorActionPreference = $old }
}
$Here     = Split-Path -Parent $MyInvocation.MyCommand.Path
$Ard      = $SdkDir
$Tools    = Join-Path $SdkDir "cli"
$Core     = Join-Path $Ard "hardware\heltec\esp_halow"
$Sketch   = Join-Path $Here "HaLowRouter"
$Out      = Join-Path $Here "build"
$Fqbn     = "heltec:esp_halow:HT-RC3268"
$CliCfg   = Join-Path $Ard "arduino-cli.yaml"

New-Item -ItemType Directory -Force $Ard, $Tools | Out-Null

# 1) arduino-cli
$cli = (Get-Command arduino-cli -ErrorAction SilentlyContinue).Source
if (-not $cli) {
  $cli = Join-Path $Tools "arduino-cli.exe"
  if (-not (Test-Path $cli)) {
    $zip = Join-Path $Tools "arduino-cli.zip"
    $url = "https://github.com/arduino/arduino-cli/releases/download/v$CliVersion/arduino-cli_${CliVersion}_Windows_64bit.zip"
    Write-Host "Downloading arduino-cli $CliVersion ..."
    Invoke-WebRequest $url -OutFile $zip
    Expand-Archive $zip -DestinationPath $Tools -Force
    Remove-Item $zip
  }
}

# 2) private arduino-cli config (sketchbook = .arduino)
if (-not (Test-Path $CliCfg)) {
  @"
directories:
  user: $($Ard -replace '\\','/')
  data: $((Join-Path $Ard 'data') -replace '\\','/')
  downloads: $((Join-Path $Ard 'staging') -replace '\\','/')
"@ | Set-Content -Encoding utf8 $CliCfg
}

# 3) Heltec ESP_HaLow core (+ its compiler/esptool via tools\get.py)
if (-not (Test-Path (Join-Path $Core "platform.txt"))) {
  Write-Host "Cloning Heltec ESP_HaLow core ..."
  New-Item -ItemType Directory -Force (Split-Path $Core) | Out-Null
  Invoke-Native { git -c core.longpaths=true clone --depth 1 https://github.com/HelTecAutomation/ESP_HaLow.git $Core }
  if ($LASTEXITCODE) { throw "git clone failed" }
  Invoke-Native { git -C $Core -c core.longpaths=true submodule update --init --recursive }
}
if (-not (Test-Path (Join-Path $Core "tools\xtensa-esp32s3-elf"))) {
  Write-Host "Downloading ESP32-S3 toolchain (tools\get.py) ..."
  Push-Location (Join-Path $Core "tools")
  try { Invoke-Native { python get.py } } finally { Pop-Location }
  if ($LASTEXITCODE) { throw "tools\get.py failed" }
}

# 4) embed the web UI
Invoke-Native { python -I (Join-Path $Here "tools\embed_web.py") }
if ($LASTEXITCODE) { throw "embed_web.py failed" }

# 5) compile
#    -fmacro-prefix-map keeps local folder names (which contain the Windows user name) out of
#    __FILE__ strings in the binary. The SDK and arduino-cli's sketch build folder both live
#    under %LOCALAPPDATA% (skipped if that path has a space, which would split the flag).
if ($Clean -and (Test-Path $Out)) { Remove-Item -Recurse -Force $Out }
$PrefixMap = ""
foreach ($d in @($SdkDir, $env:LOCALAPPDATA)) {
  if ($d -notmatch '\s') { $PrefixMap += " -fmacro-prefix-map=$d=." }
}
$CleanArg = @(); if ($Clean) { $CleanArg = @("--clean") }
Invoke-Native { & $cli --config-file $CliCfg compile @CleanArg --fqbn $Fqbn --output-dir $Out `
  --build-property "build.partitions=default_8MB" --build-property "upload.maximum_size=3342336" `
  --build-property "compiler.c.extra_flags=-MMD -c $PrefixMap" `
  --build-property "compiler.cpp.extra_flags=-MMD -c $PrefixMap" `
  --build-property "build.extra_libs=-Wl,--wrap=esp_eth_mac_new_w5500 -Wl,--wrap=esp_eth_phy_new_w5500" $Sketch }
if ($LASTEXITCODE) { throw "compile failed" }

# 5b) one image for a blank chip (web flasher / esptool at 0x0):
#     bootloader @0x0, partition table @0x8000, boot_app0 @0xe000, app @0x10000
$Esptool = Join-Path $Core "tools\esptool\esptool.exe"
$Merged  = Join-Path $Out "HaLowRouter-merged.bin"
Invoke-Native { & $Esptool --chip esp32s3 merge_bin -o $Merged --flash_mode dio --flash_freq 80m --flash_size 8MB `
  0x0 (Join-Path $Out "HaLowRouter.ino.bootloader.bin") 0x8000 (Join-Path $Out "HaLowRouter.ino.partitions.bin") `
  0xe000 (Join-Path $Core "tools\partitions\boot_app0.bin") 0x10000 (Join-Path $Out "HaLowRouter.ino.bin") }
if ($LASTEXITCODE) { throw "merge_bin failed" }
Write-Host "`nFirmware: $Out\HaLowRouter.ino.bin  (use this file for web OTA updates)"
Write-Host "Full image: $Merged  (flash at 0x0 on a blank board, or use the web flasher)"

# 6) flash
if ($Port) {
  Invoke-Native { & $cli --config-file $CliCfg upload --fqbn $Fqbn -p $Port --input-dir $Out $Sketch }
  if ($LASTEXITCODE) { throw "upload failed (hold BOOT while pressing RST to enter the bootloader)" }
}
