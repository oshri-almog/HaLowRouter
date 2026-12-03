# Rebuild libbcf_mf16858.a from bcf_mf16858.mbin (same layout as the Heltec core's
# tools\bcf\libbcf_*.a: one object, section .rodata._fw_mbin, symbols
# bcf_binary_start / bcf_binary_end / bcf_binary_size, which mmhal.c reads).
#
#   .\make_bcf_lib.ps1                      # uses the SDK toolchain from build.ps1's default SdkDir
#   .\make_bcf_lib.ps1 -Mbin other.mbin     # e.g. Seeed's bcf_mf16858_us.mbin as a fallback
#
# objcopy derives the symbol names from the input file name, so the blob is copied
# to a temporary folder as "bcf.mbin" first.
param(
  [string]$Mbin = (Join-Path $PSScriptRoot "bcf_mf16858.mbin"),
  [string]$Out = (Join-Path $PSScriptRoot "libbcf_mf16858.a"),
  [string]$SdkDir = (Join-Path $env:LOCALAPPDATA "HaLowRouter-sdk")
)
$ErrorActionPreference = "Stop"
$bin = Join-Path $SdkDir "hardware\heltec\esp_halow\tools\xtensa-esp32s3-elf\bin"
$objcopy = Join-Path $bin "xtensa-esp32s3-elf-objcopy.exe"
$ar = Join-Path $bin "xtensa-esp32s3-elf-ar.exe"
if (-not (Test-Path $objcopy)) { throw "toolchain not found in $bin (run build.ps1 once)" }
$tmp = Join-Path ([IO.Path]::GetTempPath()) ("hlr-bcf-" + [Guid]::NewGuid().ToString("N"))
New-Item -ItemType Directory $tmp | Out-Null
try {
  Copy-Item $Mbin (Join-Path $tmp "bcf.mbin")
  Push-Location $tmp
  try {
    & $objcopy -I binary -O elf32-xtensa-le -B xtensa `
      --rename-section .data=.rodata._fw_mbin,alloc,load,readonly,data,contents `
      --redefine-sym _binary_bcf_mbin_start=bcf_binary_start `
      --redefine-sym _binary_bcf_mbin_end=bcf_binary_end `
      --redefine-sym _binary_bcf_mbin_size=bcf_binary_size `
      bcf.mbin bcf_mf16858.mbin.o
    if ($LASTEXITCODE) { throw "objcopy failed" }
    if (Test-Path $Out) { Remove-Item $Out }
    & $ar rcs $Out bcf_mf16858.mbin.o
    if ($LASTEXITCODE) { throw "ar failed" }
  } finally { Pop-Location }
} finally { Remove-Item -Recurse -Force $tmp }
Write-Host "Wrote $Out"
