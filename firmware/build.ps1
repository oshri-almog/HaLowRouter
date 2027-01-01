# Build (and optionally flash) HaLowRouter with arduino-cli and the Heltec ESP_HaLow core.
#
#   .\build.ps1                 # set up toolchain on first run, then compile
#   .\build.ps1 -Port COM7      # compile and flash over USB
#   .\build.ps1 -Clean          # full rebuild (wipes the output, skips the core cache)
#
# Board / HaLow backend (the defaults are the RC32 + Heltec's HaLow library, unchanged):
#   .\build.ps1 -HalowBackend morse    # RC32 with HaLowRouter's own Morse STA backend
#                                      #   -> build\rc32-morse\
#   .\build.ps1 -Board xiao            # Seeed XIAO ESP32S3 + Wi-Fi HaLow Module (always Morse)
#                                      #   -> build\xiao\  (board files: boards\xiao\)
#   .\build.ps1 -Board xiao -XiaoStaging   # first XIAO flash only: USB networking off by default
#   .\build.ps1 -Board xiao -XiaoModule elecrow   # XIAO + Elecrow Wireless Module for Wi-Fi HaLow
#                                      #   -> build\xiao-elecrow\  (board files: boards\xiao-elecrow\)
#   -ExtraDefines "-DHLR_HALOW_SUBBANDS=0"  # optional Morse backend knobs
#
# The SDK (arduino-cli + Heltec core + compiler) lives in -SdkDir, by default
# %LOCALAPPDATA%\HaLowRouter-sdk. Keep that path SHORT: the GCC toolchain's
# internal include paths otherwise exceed the Windows 260-character limit
# ("fatal error: bits/c++config.h: No such file or directory").
# It does not touch an existing Arduino IDE installation, and it never modifies the core.
param(
  [string]$Port = "",
  [switch]$Clean,
  [string]$CliVersion = "1.1.1",
  [string]$SdkDir = (Join-Path $env:LOCALAPPDATA "HaLowRouter-sdk"),
  [ValidateSet('rc32', 'xiao')] [string]$Board = 'rc32',
  [ValidateSet('', 'heltec', 'morse')] [string]$HalowBackend = '',
  [switch]$XiaoStaging,
  [ValidateSet('seeed', 'elecrow')] [string]$XiaoModule = 'seeed',
  [string]$ExtraDefines = ""
)
$ErrorActionPreference = "Stop"
# Run a native command without PowerShell 5.1 turning its stderr output into errors.
function Invoke-Native([scriptblock]$Cmd) {
  $old = $ErrorActionPreference; $ErrorActionPreference = "Continue"
  try { & $Cmd 2>&1 | ForEach-Object { "$_" } } finally { $ErrorActionPreference = $old }
}
# Copy only when the content differs (keeps mtimes stable, so nothing rebuilds needlessly)
function Copy-IfChanged([string]$Src, [string]$Dst) {
  if ((Test-Path $Dst) -and (Get-FileHash $Src).Hash -eq (Get-FileHash $Dst).Hash) { return }
  New-Item -ItemType Directory -Force (Split-Path $Dst) | Out-Null
  Copy-Item -Force $Src $Dst
}

if (-not $HalowBackend) { if ($Board -eq 'xiao') { $HalowBackend = 'morse' } else { $HalowBackend = 'heltec' } }
if ($Board -eq 'xiao' -and $HalowBackend -ne 'morse') {
  throw "-Board xiao needs -HalowBackend morse (Heltec's HaLow library needs a per-chip license this board does not have)"
}
if ($XiaoStaging -and $Board -ne 'xiao') { throw "-XiaoStaging is for -Board xiao only" }
if ($XiaoModule -ne 'seeed' -and $Board -ne 'xiao') { throw "-XiaoModule is for -Board xiao only" }
# board name in the OTA image tag (board.h HLR_BOARD_NAME): the Elecrow module has its own pin map
$TagBoard = $Board; if ($XiaoModule -eq 'elecrow') { $TagBoard = 'xiaoe' }
if ($ExtraDefines -and $ExtraDefines -notmatch '^(\s*-D[A-Za-z_][A-Za-z0-9_]*(=[A-Za-z0-9_]+)?)+\s*$') {
  throw "-ExtraDefines takes only -DNAME or -DNAME=value flags"
}
$Variant   = "$TagBoard-$HalowBackend"       # rc32-heltec (default) | rc32-morse | xiao-morse | xiaoe-morse
$IsDefault = $Variant -eq 'rc32-heltec' -and -not $ExtraDefines

$Here     = Split-Path -Parent $MyInvocation.MyCommand.Path
$Ard      = $SdkDir
$Tools    = Join-Path $SdkDir "cli"
$Core     = Join-Path $Ard "hardware\heltec\esp_halow"
$Sketch   = Join-Path $Here "HaLowRouter"
$Out      = Join-Path $Here "build"
$Fqbn     = "heltec:esp_halow:HT-RC3268"
$CliCfg   = Join-Path $Ard "arduino-cli.yaml"
$Tag      = ""                                # file name suffix of non-default variants
if (-not $IsDefault) {
  if ($Board -eq 'xiao') { $Tag = "xiao" } else { $Tag = "rc32-$HalowBackend" }
  if ($XiaoModule -eq 'elecrow') { $Tag += "-elecrow" }
  if ($XiaoStaging) { $Tag += "-staging" }
  if ($ExtraDefines) { $Tag += "-custom" }
  $Out = Join-Path $Here "build\$Tag"
}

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
if ($Clean -and (Test-Path $Out)) {
  # the default output folder also holds the other variants' folders: keep those
  if ($IsDefault) { Get-ChildItem $Out -File | Remove-Item -Force } else { Remove-Item -Recurse -Force $Out }
}
$PrefixMap = ""
foreach ($d in @($SdkDir, $env:LOCALAPPDATA)) {
  if ($d -notmatch '\s') { $PrefixMap += " -fmacro-prefix-map=$d=." }
}
$Defs = ""
if ($HalowBackend -eq 'morse') { $Defs += " -DHLR_HALOW_MORSE=1" }
if ($XiaoStaging) { $Defs += " -DHLR_XIAO_STAGING=1" }
if ($ExtraDefines) { $Defs += " " + $ExtraDefines.Trim() }
$ExtraLibs = "-Wl,--wrap=esp_eth_mac_new_w5500 -Wl,--wrap=esp_eth_phy_new_w5500"
# HaLow data-path RAM guard (HaLowRouter\memguard.h): every variant links these Morse libraries
$ExtraLibs += " -Wl,--wrap=mmwlan_alloc_mmpkt_for_tx -Wl,--wrap=mmwlan_tx_wait_until_ready -Wl,--wrap=mmhal_wlan_alloc_mmpkt_for_rx"
# the HaLow driver's assert handler: the restart is recorded (sys.last_restart halow_assert, netmgr.cpp)
$ExtraLibs += " -Wl,--wrap=mmosal_impl_assert"
# the HaLow driver's own error messages go into the log (HaLowRouter\halow_log.h)
$ExtraLibs += " -Wl,--wrap=mmosal_printf"
# Uplink arbitration (HaLowRouter\uplink_wrap.h): every variant links these lwIP wraps
$ExtraLibs += " -Wl,--wrap=netif_set_default -Wl,--wrap=dns_setserver"
# IPv4 fragment reassembly in front of lwIP (HaLowRouter\ipfrag.h): the prebuilt lwIP has no IP_REASSEMBLY
$ExtraLibs += " -Wl,--wrap=ip4_input"
# the NAT for UDP (HaLowRouter\udpnat.h): lwIP's own keeps one destination per inner address and port
$ExtraLibs += " -Wl,--wrap=ip_napt_forward -Wl,--wrap=ip_napt_recv"
# traffic counters for the status page and the display (HaLowRouter\netstats.h): every variant
$ExtraLibs += " -Wl,--wrap=ethernet_input -Wl,--wrap=ethernet_output"
# the uplink engine's test-fault filter sees every received frame (uplinks.cpp, Heltec builds)
if ($HalowBackend -ne 'morse') { $ExtraLibs += " -Wl,--wrap=tcpip_input" }
$CleanArg = @(); if ($Clean) { $CleanArg = @("--clean") }
# vendored libraries (TinyUSB_HaLow for USB networking), see libraries\TinyUSB_HaLow\README.md
$Libs = Join-Path $Here "libraries"
$VariantArgs = @()
if (-not $IsDefault) {
  # own sketch cache per variant (no full-rebuild ping-pong with the default build)
  $VariantArgs += @("--build-path", (Join-Path $SdkDir "build\$Variant$(if ($Tag -match '-staging|-custom') { '-x' })"))
}
if ($Board -eq 'xiao') {
  # Board files are copied to a folder without spaces outside the core: build.variant.path
  # must be a Windows path (the partitions prebuild hook runs through cmd /c) and -L cannot
  # take a quoted path inside build.extra_libs.
  if ($SdkDir -match '\s') { throw "SdkDir must not contain spaces for -Board xiao" }
  $XiaoSrc = Join-Path $Here "boards\xiao"
  $Mod     = if ($XiaoModule -eq 'elecrow') { 'xiao-elecrow' } else { 'xiao' }
  $XiaoDir = Join-Path $SdkDir "boards\$Mod"
  # only the pin map differs between the XIAO modules: partitions and BCF come from boards\xiao
  Copy-IfChanged (Join-Path $Here "boards\$Mod\pins_arduino.h") (Join-Path $XiaoDir "variant\pins_arduino.h")
  Copy-IfChanged (Join-Path $XiaoSrc "partitions.csv") (Join-Path $XiaoDir "variant\partitions.csv")
  Copy-IfChanged (Join-Path $XiaoSrc "libbcf_mf16858.a") (Join-Path $XiaoDir "bcf\libbcf_mf16858.a")
  if (Select-String -Quiet -CaseSensitive -Pattern '^\s*#\s*define\s+(HT_RC3268|HALOW_LDO)' (Join-Path $XiaoDir "variant\pins_arduino.h")) {
    throw "the XIAO variant must not define HT_RC3268 / HALOW_LDO_* (GPIO3 is the MM6108 IRQ)"
  }
  $ExtraLibs = "-L$((Join-Path $XiaoDir 'bcf') -replace '\\','/') $ExtraLibs"
  $VariantArgs += @("--build-property", "build.variant.path=$(Join-Path $XiaoDir 'variant')",
                    "--build-property", "build.bcf_lib=bcf_mf16858")
}
Invoke-Native { & $cli --config-file $CliCfg compile @CleanArg --fqbn $Fqbn --output-dir $Out --libraries $Libs @VariantArgs `
  --build-property "build.partitions=default_8MB" --build-property "upload.maximum_size=3342336" `
  --build-property "compiler.c.extra_flags=-MMD -c $PrefixMap$Defs" `
  --build-property "compiler.cpp.extra_flags=-MMD -c $PrefixMap$Defs" `
  --build-property "build.extra_libs=$ExtraLibs" $Sketch }
if ($LASTEXITCODE) { throw "compile failed" }

# 5a) post-link checks
$AppBin = Join-Path $Out "HaLowRouter.ino.bin"
$Elf    = Join-Path $Out "HaLowRouter.ino.elf"
$Map    = Join-Path $Out "HaLowRouter.ino.map"
# every variant: the HaLow RAM guard wraps must be linked (memguard.cpp)
$nmAll = Join-Path $Core "tools\xtensa-esp32s3-elf\bin\xtensa-esp32s3-elf-nm.exe"
$wrapSyms = Invoke-Native { & $nmAll $Elf }
if ($LASTEXITCODE) { throw "nm failed on $Elf" }
foreach ($w in '__wrap_mmwlan_alloc_mmpkt_for_tx', '__wrap_mmwlan_tx_wait_until_ready', '__wrap_mmhal_wlan_alloc_mmpkt_for_rx') {
  if (-not ($wrapSyms | Select-String -CaseSensitive -Quiet "\b$w\b")) { throw "HaLow RAM guard not linked: $w missing" }
}
# every variant: the HaLow driver's assert is recorded before its restart (netmgr.cpp)
if (-not ($wrapSyms | Select-String -CaseSensitive -Quiet '\b__wrap_mmosal_impl_assert\b')) { throw "HaLow assert record not linked: __wrap_mmosal_impl_assert missing" }
# every variant: the HaLow driver's messages reach the log (halow_log.cpp)
if (-not ($wrapSyms | Select-String -CaseSensitive -Quiet '\b__wrap_mmosal_printf\b')) { throw "HaLow driver messages not linked: __wrap_mmosal_printf missing" }
# every variant: the uplink wraps (uplink_wrap.cpp, extern "C" so unmangled)
foreach ($w in '__wrap_netif_set_default', '__wrap_dns_setserver', '__wrap_ip4_input') {
  if (-not ($wrapSyms | Select-String -CaseSensitive -Quiet "\b$w\b")) { throw "uplink wrap not linked: $w missing" }
}
# every variant: the NAT for UDP (udpnat.cpp, extern "C" so unmangled)
foreach ($w in '__wrap_ip_napt_forward', '__wrap_ip_napt_recv') {
  if (-not ($wrapSyms | Select-String -CaseSensitive -Quiet "\b$w\b")) { throw "UDP NAT not linked: $w missing" }
}
# every variant: the traffic counters (netstats.cpp, extern "C" so unmangled)
foreach ($w in '__wrap_ethernet_input', '__wrap_ethernet_output') {
  if (-not ($wrapSyms | Select-String -CaseSensitive -Quiet "\b$w\b")) { throw "traffic counters not linked: $w missing" }
}
# every variant: the uplink health probes (ulprobe.cpp; its tick is extern "C" so unmangled)
if (-not ($wrapSyms | Select-String -CaseSensitive -Quiet '\bulProbeTickT\b')) { throw "probe core not linked: ulProbeTickT missing" }
# the optional LoRa radio (lora.cpp + RadioLib): the LR2021 on the RC32, the SX1262 on the XIAO
$hasLr = [bool]($wrapSyms | Select-String -CaseSensitive -Quiet '_ZN6LR2021')
$hasSx = [bool]($wrapSyms | Select-String -CaseSensitive -Quiet '_ZN6SX1262')
if ($Board -eq 'xiao' -and ($hasLr -or -not $hasSx)) { throw "XIAO build must link the SX1262 radio and not the LR2021 (LR2021 $hasLr, SX1262 $hasSx)" }
if ($Board -ne 'xiao' -and ($hasSx -or -not $hasLr)) { throw "RC32 build must link the LR2021 radio and not the SX1262 (LR2021 $hasLr, SX1262 $hasSx)" }
# every variant: exactly one board tag, matching the variant (OTA board marker, see HaLowRouter\imgtag.h)
$bin = [IO.File]::ReadAllBytes($AppBin)
$txt = [Text.Encoding]::ASCII.GetString($bin)
$tags = [regex]::Matches($txt, 'HLRBOARD=([a-z0-9]{1,7});HLRHALOW=([a-z0-9]{1,7});')
if ($tags.Count -ne 1 -or $tags[0].Groups[1].Value -ne $TagBoard -or $tags[0].Groups[2].Value -ne $HalowBackend) {
  throw "image tag check failed: expected exactly one HLRBOARD=$TagBoard;HLRHALOW=$HalowBackend; (found $($tags.Count))"
}
if ($bin[0] -ne 0xE9 -or $bin[2] -ne 0x02 -or $bin[3] -ne 0x3F) { throw "image header is not DIO / 8MB / 80m" }
if ($HalowBackend -eq 'morse') {
  # Heltec's HaLow wrapper (and its license check) must not be linked into a Morse build
  $nm = Join-Path $Core "tools\xtensa-esp32s3-elf\bin\xtensa-esp32s3-elf-nm.exe"
  $syms = Invoke-Native { & $nm -C $Elf }
  if ($LASTEXITCODE) { throw "nm failed" }
  foreach ($bad in 'halowtcpipInit\(', 'HalowClass::init\(', '\bcalRTC\(', '\breadlicense\(', 'check_input_license\(',
                   'key_get_heltec_license\(', 'HalowAPClass::', '\sHalowClass::', '\sHaLow$') {
    if ($syms | Select-String -CaseSensitive -Quiet $bad) { throw "Morse build links Heltec HaLow wrapper code: $bad" }
  }
  foreach ($need in 'bcf_binary_start', 'firmware_binary_start', 'mmwlan_sta_enable', 'mmipal_init') {
    if (-not ($syms | Select-String -CaseSensitive -Quiet "\b$need\b")) { throw "Morse build is missing $need" }
  }
  # one uplink only: the multi-uplink engine (uplinks.cpp; its uplinksLoop is extern "C") must not be linked
  if ($wrapSyms | Select-String -CaseSensitive -Quiet '\buplinksLoop\b') { throw "Morse build must not link the uplink engine" }
  # no mesh on this backend: meshgw.cpp compiles empty (its tick is extern "C" so unmangled)
  if ($wrapSyms | Select-String -CaseSensitive -Quiet '\bmeshgwTickT\b') { throw "Morse build must not link the several-gateway mesh code" }
  # no HaLow AP on this backend: the station-to-station relay (halow_relay.cpp) must not be linked
  if ($wrapSyms | Select-String -CaseSensitive -Quiet '\bbssRelayInput\b') { throw "Morse build must not link the HaLow station relay" }
  $mapTxt = [IO.File]::ReadAllText($Map)
  if ($mapTxt.Contains("libheltec_halow.a(HaLow.cpp.o)")) { throw "Morse build pulled libheltec_halow.a(HaLow.cpp.o)" }
  if ($Board -eq 'xiao') {
    if (-not $mapTxt.Contains("libbcf_mf16858.a(bcf_mf16858.mbin.o)")) { throw "XIAO build does not link the mf16858 BCF" }
    if ($mapTxt.Contains("libbcf_HC01")) { throw "XIAO build links the RC32 (HC01) BCF" }
  }
  Write-Host "Post-link checks: no Heltec HaLow wrapper / license code linked, BCF + MM6108 firmware present"
} elseif (-not ($wrapSyms | Select-String -CaseSensitive -Quiet '\buplinksLoop\b')) {
  throw "uplink engine not linked: uplinksLoop missing"
} elseif (-not ($wrapSyms | Select-String -CaseSensitive -Quiet '\b__wrap_tcpip_input\b')) {
  throw "uplink engine's input filter not linked: __wrap_tcpip_input missing"
} elseif (-not ($wrapSyms | Select-String -CaseSensitive -Quiet '\bmeshgwTickT\b')) {
  throw "several-gateway mesh code not linked: meshgwTickT missing"
}
if ($HalowBackend -ne 'morse' -and -not ($wrapSyms | Select-String -CaseSensitive -Quiet '\bbssRelayInput\b')) {
  # the HaLow AP's station-to-station relay (halow_relay.cpp; extern "C" so unmangled)
  throw "HaLow station relay not linked: bssRelayInput missing"
}
Write-Host "Post-link checks: uplink wraps linked, probe core linked$(if ($HalowBackend -eq 'morse') { ', no uplink engine, no mesh gateway code, no station relay' } else { ', uplink engine, mesh gateway code and station relay linked' })"

# 5b) one image for a blank chip (web flasher / esptool at 0x0):
#     bootloader @0x0, partition table @0x8000, boot_app0 @0xe000, app @0x10000
$Esptool = Join-Path $Core "tools\esptool\esptool.exe"
if ($IsDefault) { $Merged = Join-Path $Out "HaLowRouter-merged.bin" } else { $Merged = Join-Path $Out "HaLowRouter-$Tag-merged.bin" }
Invoke-Native { & $Esptool --chip esp32s3 merge_bin -o $Merged --flash_mode dio --flash_freq 80m --flash_size 8MB `
  0x0 (Join-Path $Out "HaLowRouter.ino.bootloader.bin") 0x8000 (Join-Path $Out "HaLowRouter.ino.partitions.bin") `
  0xe000 (Join-Path $Core "tools\partitions\boot_app0.bin") 0x10000 $AppBin }
if ($LASTEXITCODE) { throw "merge_bin failed" }
$OtaBin = $AppBin
if (-not $IsDefault) {
  # the OTA file carries the board in its name, so a wrong-board file is obvious
  $OtaBin = Join-Path $Out "HaLowRouter-$Tag.bin"
  Copy-Item -Force $AppBin $OtaBin
}
Write-Host "`nVariant: $Variant$(if ($XiaoStaging) { ' (staging: USB networking off by default)' })"
Write-Host "Firmware: $OtaBin  (use this file for web OTA updates)"
Write-Host "Full image: $Merged  (flash at 0x0 on a blank board, or use the web flasher)"

# 6) flash
if ($Port) {
  if ($Board -eq 'xiao') {
    Write-Warning ("XIAO: flash over its USB-Serial/JTAG port. Once USB networking (usb.mode=lan) is on, " +
      "that port only exists after 'dfu' / the 1200-baud touch / the web UI's flash-mode button; the XIAO's buttons are hard to reach.")
  }
  Invoke-Native { & $cli --config-file $CliCfg upload --fqbn $Fqbn -p $Port --input-dir $Out $Sketch }
  if ($LASTEXITCODE) { throw "upload failed (hold BOOT while pressing RST to enter the bootloader)" }
}
