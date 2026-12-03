# build_full_aarch64.ps1 - full-tree AArch64 ("Arch64") kernel build (clang+lld).
# Linux-style per-ISA full build; sibling superunicode/vip/storage included.
param(
  [string]$SrcRoot = (Resolve-Path (Join-Path $PSScriptRoot '..\..\..')),
  [string]$OutDir  = (Join-Path $SrcRoot 'build-arch64-full'),
  [string]$Clang   = 'C:\Program Files\LLVM\bin\clang.exe',
  [string]$Lld     = 'C:\Program Files\LLVM\bin\ld.lld.exe'
)
$SIB = (Resolve-Path (Join-Path $SrcRoot '..')).Path
$OUT = $OutDir
New-Item -ItemType Directory -Force -Path $OUT | Out-Null
$objDir = Join-Path $OUT 'obj'; New-Item -ItemType Directory -Force -Path $objDir | Out-Null

$flags = @('--target=aarch64-none-elf','-ffreestanding','-fno-stack-protector','-fno-pic','-fno-pie','-nostdlib','-std=c99','-O1','-mgeneral-regs-only','-mstrict-align','-DOW_ARCH=OW_ARCH_AARCH64',
  "-I$SrcRoot\inc","-I$SrcRoot\inc\bancode","-I$SrcRoot\bancode","-I$SrcRoot\arch\aarch64\include",
  "-I$SIB\superunicode\include","-I$SIB\superunicode\sust\include","-I$SIB\superunicode\sutf\include","-I$SIB\superunicode\superunicode_extended\include","-I$SIB\superunicode\suf\include","-I$SIB\superunicode\sust\include","-I$SIB\superunicode\sutf\include",
  "-I$SIB\superunicode\include\sust","-I$SIB\superunicode\include\sutf",
  "-I$SIB\vip","-I$SIB\OpenWindows-Storage\common\include","-I$SIB\OpenWindows-Storage\owfs\include","-I$SIB\OpenWindows-Storage\usfs\include",
  "-I$SrcRoot\build-cmake4\generated","-I$SrcRoot\build-generated\generated")

# ---- collect sources ----------------------------------------------------
$kernelDirs = 'core','hal','ps','syscall','kapi','sync','dpc','usermode','kdb','vfs','net','shell','rc','cis','kirql','irql','lib','diag','sentinel','kapa','sanitizer','storage','bancode','arch'
$kernel = @()
foreach ($d in $kernelDirs) {
  $dir = Join-Path $SrcRoot $d
  if (Test-Path $dir) {
    Get-ChildItem -Recurse -Include *.c -Path $dir -ErrorAction SilentlyContinue | ForEach-Object { $kernel += $_.FullName }
  }
}
# exclude x86-only HAL + AArch64 own entries
$kernel = $kernel | Where-Object { $_ -notmatch 'hal\\htl\.c$' } | Where-Object { $_ -notmatch '\\arch\\aarch64\\(kernel|hal|mm|ps)\\' } | Where-Object { $_ -notmatch '\\build' }

$arch = @(
 "$SrcRoot\arch\aarch64\boot\boot_aarch64_full.S",
 "$SrcRoot\arch\aarch64\hal\interrupts_aarch64.S",
 "$SrcRoot\arch\aarch64\ps\switch_aarch64.S",
 "$SrcRoot\arch\aarch64\mm\mmu_aarch64.c",
 "$SrcRoot\arch\aarch64\kernel\ow_arch64_full_main.c",
 "$SrcRoot\arch\aarch64\kernel\ow_irq_backend_aarch64.c",
 "$SrcRoot\arch\aarch64\kernel\ow_string_aarch64.c",
 "$SrcRoot\arch\aarch64\hal\ow_aarch64_exc.c",
 "$SrcRoot\hal\htl_aarch64.c"
)
# kernel scan already pulled in arch/*; remove any dup + x86 backend dup
$arch = $arch | Where-Object { Test-Path $_ }

# sibling superunicode: FULL recursive scan of src + sutf
$sib = @()
foreach ($p in @("$SIB\superunicode\src","$SIB\superunicode\sutf\src","$SIB\superunicode\sust\src","$SIB\superunicode\suf\src")) {
  if (Test-Path $p) { Get-ChildItem -Recurse -Include *.c -Path $p -ErrorAction SilentlyContinue | ForEach-Object { $sib += $_.FullName } }
}
$sib += (Join-Path $SIB 'superunicode\superunicode_extended\src\suf_parser.c')
if (Test-Path (Join-Path $SIB 'superunicode\superunicode_extended')) { Get-ChildItem -Recurse -Include *.c -Path (Join-Path $SIB 'superunicode\superunicode_extended') -ErrorAction SilentlyContinue | ForEach-Object { $sib += $_.FullName } }
if (Test-Path (Join-Path $SIB 'vip\univip_fvip.c')) { $sib += (Join-Path $SIB 'vip\univip_fvip.c') }
foreach ($sd in @("$SIB\OpenWindows-Storage\common\src","$SIB\OpenWindows-Storage\owfs\src","$SIB\OpenWindows-Storage\usfs\src")) { if (Test-Path $sd) { Get-ChildItem -Include *.c -Path $sd -ErrorAction SilentlyContinue | ForEach-Object { $sib += $_.FullName } } }

$sib += (Join-Path $SIB "superunicode\sutf\src\sucs_mode.c"),(Join-Path $SIB "superunicode\sutf\src\sutf8.c"),(Join-Path $SIB "superunicode\src\suas\suas_skto.c"),(Join-Path $SIB "superunicode\src\suts\suts_scts.c"),(Join-Path $SIB "superunicode\src\suts\suts_scte.c")
$all = @(); $all += $kernel; $all += $arch; $all += $sib
$all = $all | Where-Object { $_ } | Sort-Object -Unique
Write-Host ("total sources: {0}" -f $all.Count)

$objs = @(); $n=0; $failed=@()
foreach ($s in $all) {
  $n++
  $o = Join-Path $objDir ("o{0}.o" -f $n)
  & $Clang @flags -c $s -o $o 2>$null
  if ($LASTEXITCODE -ne 0) { $failed += $s } else { $objs += $o }
}
Write-Host ("compiled {0}, failed {1}" -f $objs.Count, $failed.Count)
$failed | Select-Object -First 10 | ForEach-Object { Write-Host "CFAIL $_" }

$ldScript = "$SrcRoot\arch\aarch64\kernel\vmlinux.lds"
& $Lld -nostdlib -static -T $ldScript -o (Join-Path $OUT 'openwinkrnl-aarch64-full.elf') @objs 2>&1 | Select-Object -First 50
Write-Host ("link={0} -> {1}" -f $LASTEXITCODE, (Join-Path $OUT 'openwinkrnl-aarch64-full.elf'))
