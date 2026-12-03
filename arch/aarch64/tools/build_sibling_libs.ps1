# build_sibling_libs.ps1 - build sibling superunicode + vip + OpenWindows-Storage
# for AArch64 as STATIC LIBRARIES (.a) with their OWN CMake, to link instead of
# scraping sibling sources monolithically.  clang --target=aarch64-none-elf,
# freestanding, my arch/aarch64/include/freestanding on the path.  MinGW Makefiles
# (not MSVC/Visual Studio) + only *_static/vip/owfs targets (skip test tools).
param(
  [string]$SrcRoot = (Resolve-Path (Join-Path $PSScriptRoot '..\..\..')),
  [string]$Clang   = 'C:\Program Files\LLVM\bin\clang.exe',
  [string]$OutDir  = ''
)
$SIB = (Resolve-Path (Join-Path $SrcRoot '..')).Path
if ([string]::IsNullOrEmpty($OutDir)) { $OutDir = Join-Path $SrcRoot 'build-arch64-full\sibling-libs' }
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

$env:PATH = "C:\w64devkit\bin;C:\Program Files\LLVM\bin;$env:PATH"
$freestanding = Join-Path $SrcRoot 'arch\aarch64\include\freestanding'
$cflags = "--target=aarch64-none-elf -ffreestanding -mgeneral-regs-only -mstrict-align -nostdlib -I$freestanding -I$SrcRoot\inc"

function Build-Sibling($name, $src, $build, $targets) {
  Write-Host "== $name =="
  if (Test-Path $build) { Remove-Item -Recurse -Force $build }
  & cmake -S $src -B $build -G 'MinGW Makefiles' "-DCMAKE_C_COMPILER=$Clang" "-DCMAKE_C_FLAGS=$cflags" -DCMAKE_SYSTEM_NAME=Generic 2>&1 | Select-Object -Last 1
  if ($LASTEXITCODE -ne 0) { Write-Host "  CONFIGURE FAILED"; return }
  & cmake --build $build --target @targets 2>&1 | Select-Object -Last 1
  # copy produced .a
  Get-ChildItem -Recurse -Filter *.a -Path $build -ErrorAction SilentlyContinue | ForEach-Object {
    Copy-Item $_.FullName (Join-Path $OutDir $_.Name) -Force; Write-Host ("  lib {0}" -f $_.Name)
  }
  # also sibling in-tree bin outputs
  Get-ChildItem -Recurse -Filter *.a -Path $src -ErrorAction SilentlyContinue | Where-Object { $_.FullName -notmatch 'build-aarch64|build-arch64' } | ForEach-Object {
    Copy-Item $_.FullName (Join-Path $OutDir $_.Name) -Force
  }
}

Build-Sibling 'superunicode' (Join-Path $SIB 'superunicode') (Join-Path $OutDir 'su-build') @('suas_static','suts_static','sust_static','sutf_static','sutr_static','superunicode_static','superunicode_extended_static')
Build-Sibling 'vip' (Join-Path $SIB 'vip') (Join-Path $OutDir 'vip-build') @('vip')
Build-Sibling 'OpenWindows-Storage' (Join-Path $SIB 'OpenWindows-Storage') (Join-Path $OutDir 'ows-build') @('owfs','usfs','ow_common')

Write-Host ("`nsibling libs in {0}:" -f $OutDir)
Get-ChildItem -Filter *.a $OutDir -ErrorAction SilentlyContinue | ForEach-Object { Write-Host ("  {0}" -f $_.Name) }
