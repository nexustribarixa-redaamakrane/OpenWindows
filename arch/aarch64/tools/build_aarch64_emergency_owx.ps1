param(
  [string]$SrcRoot = (Resolve-Path (Join-Path $PSScriptRoot '..\..\..')).Path,
  [string]$Clang = 'C:\Program Files\LLVM\bin\clang.exe',
  [string]$Lld = 'C:\Program Files\LLVM\bin\ld.lld.exe',
  [string]$OutDir = ''
)
$ErrorActionPreference = 'Stop'
if ([string]::IsNullOrEmpty($OutDir)) { $OutDir = Join-Path $SrcRoot 'build-arch64-emergency' }
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
$flags = @('--target=aarch64-none-elf','-ffreestanding','-fno-stack-protector','-fno-pic','-fno-pie','-nostdlib','-mgeneral-regs-only','-std=c99','-O2','-I',(Join-Path $SrcRoot 'inc'),'-I',(Join-Path $SrcRoot 'arch/aarch64/include'))
$targets = @(
  @{ Name='owinitv'; Entry='owinitv_main'; Base='0x44100000' },
  @{ Name='owrs';    Entry='owrs_main';    Base='0x44110000' },
  @{ Name='owsh';    Entry='owsh_main';    Base='0x44120000' }
)
foreach ($t in $targets) {
  $lds = Join-Path $OutDir ("{0}.a64.ld" -f $t.Name)
  @"
ENTRY($($t.Entry))
SECTIONS {
  . = $($t.Base);
  .text : { *(.text .text.*) }
  .rodata : ALIGN(16) { *(.rodata .rodata.*) }
  .data : ALIGN(16) { *(.data .data.*) }
  .bss : ALIGN(16) { *(.bss .bss.* COMMON) }
  /DISCARD/ : { *(.comment .note*) }
}
"@ | Set-Content -Path $lds -Encoding ascii
  $srcf = Join-Path $SrcRoot ("emergency/{0}.c" -f $t.Name)
  $obj = Join-Path $OutDir ("{0}.a64.o" -f $t.Name)
  $elf = Join-Path $OutDir ("{0}.a64.elf" -f $t.Name)
  $owx = Join-Path $OutDir ("{0}.a64.owx" -f $t.Name)
  & $Clang @flags -c $srcf -o $obj
  if ($LASTEXITCODE -ne 0) { throw "compile failed: $($t.Name)" }
  & $Lld -nostdlib -static -T $lds -e $($t.Entry) -o $elf $obj
  if ($LASTEXITCODE -ne 0) { throw "link failed: $($t.Name)" }
  & python (Join-Path $SrcRoot 'tools/owx_pack.py') $elf $owx --subsystem 0x05 --arch aarch64
  if ($LASTEXITCODE -ne 0) { throw "pack failed: $($t.Name)" }
  Write-Host "OK $owx"
}
