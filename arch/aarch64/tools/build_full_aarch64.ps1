# build_full_aarch64.ps1 - full-tree AArch64 ("Arch64") kernel build (clang+lld).
# Linux-style per-ISA full build; sibling superunicode/vip/storage included.
#
# (Rewritten to robustly collect sources - earlier version silently dropped
#  sibling objects due to PowerShell scoping/collection.  Nothing is hidden:
#  compile failures are reported, linker output is shown, no fake symbols.)
param(
  [string]$SrcRoot = (Resolve-Path (Join-Path $PSScriptRoot '..\..\..')),
  [string]$OutDir  = '',
  [string]$Clang   = 'C:\Program Files\LLVM\bin\clang.exe',
  [string]$Lld     = 'C:\Program Files\LLVM\bin\ld.lld.exe'
)

$SIB = (Resolve-Path (Join-Path $SrcRoot '..')).Path
if ([string]::IsNullOrEmpty($OutDir)) { $OutDir = Join-Path $SrcRoot 'build-arch64-full' }
$OUT = $OutDir
$objDir = Join-Path $OUT 'obj'
New-Item -ItemType Directory -Force -Path $OUT | Out-Null
New-Item -ItemType Directory -Force -Path $objDir | Out-Null

$superunicode = Join-Path $SIB 'superunicode'
$vipDir       = Join-Path $SIB 'vip'
$ows          = Join-Path $SIB 'OpenWindows-Storage'
$owe          = Join-Path $SIB 'OpenWindows-Essentials'
$genA         = Join-Path $SrcRoot 'build-cmake4\generated'
$genB         = Join-Path $SrcRoot 'build-generated\generated'

$incs = @(
  "-I$SrcRoot\inc","-I$SrcRoot\inc\bancode","-I$SrcRoot\bancode","-I$SrcRoot\arch\aarch64\include","-I$SrcRoot\arch\aarch64\include\freestanding",
  "-I$superunicode\include","-I$superunicode\sust\include","-I$superunicode\sutf\include",
  "-I$superunicode\suf\include","-I$superunicode\superunicode\include","-I$superunicode\superunicode_extended\include",
  "-I$superunicode\sust\include\sust","-I$superunicode\include\sust","-I$superunicode\include\sutf","-I$superunicode\suf\include\suf",
  "-I$vipDir","-I$ows\common\include","-I$ows\owfs\include","-I$ows\usfs\include",
  "-I$genA","-I$genB","-I$owe\vendor\superunicode\suf\include"
)
$flags = @(
  '--target=aarch64-none-elf','-ffreestanding','-fno-stack-protector','-fno-pic','-fno-pie',
  '-nostdlib','-std=c99','-O1','-mgeneral-regs-only','-mstrict-align','-DOW_ARCH=OW_ARCH_AARCH64','-DCIS_DEV_TRUST'
) + $incs
$flagsAsm = @(
  '--target=aarch64-none-elf','-ffreestanding','-fno-stack-protector','-fno-pic','-fno-pie',
  '-nostdlib','-mstrict-align','-DOW_ARCH=OW_ARCH_AARCH64','-DCIS_DEV_TRUST'
) + $incs

function Get-CFiles([string]$path, [switch]$recurse) {
  if (-not (Test-Path $path)) { return @() }
  $gci = if ($recurse) { Get-ChildItem -Recurse -Include *.c -Path $path -ErrorAction SilentlyContinue | Where-Object { $_.FullName -notmatch '\b(suf_builder|suf_conv|extsucs_ucd_names)\b' -and $_.FullName -notmatch '\\(build|build-[^\\]*|tests?|test|compat|unified|tools|examples|benchmark|template|sdk|plugin)\\' -and $_.FullName -notmatch '\\ow_mem\.c$' -and $_.FullName -notmatch '\\ow_htl\.c$' } }
         else          { Get-ChildItem -Include *.c -Path $path -ErrorAction SilentlyContinue }
  return @($gci | ForEach-Object { $_.FullName })
}

# ---- collect sources (no hidden scoping) --------------------------------
$kernelDirs = 'core','hal','ps','syscall','kapi','sync','dpc','usermode','kdb','vfs','net','shell','rc','cis','kirql','irql','lib','diag','sentinel','kapa','sanitizer','storage','bancode','arch'
$kernel = New-Object System.Collections.Generic.List[string]
foreach ($d in $kernelDirs) {
  foreach ($f in (Get-CFiles (Join-Path $SrcRoot $d) -recurse)) { $kernel.Add($f) }
}
# exclude x86-only HAL + AArch64-own + build dirs
$kernelOut = New-Object System.Collections.Generic.List[string]
foreach ($f in $kernel) {
  if ($f -match 'hal\\htl\.c$') { continue }
  if ($f -match '\\arch\\aarch64\\(kernel|hal|mm|ps)\\') { continue }
  if ($f -match '\\build') { continue }
  $kernelOut.Add($f)
}

$arch = @(
  (Join-Path $SrcRoot 'arch\aarch64\boot\boot_aarch64_full.S'),
  (Join-Path $SrcRoot 'arch\aarch64\hal\interrupts_aarch64.S'),
  (Join-Path $SrcRoot 'arch\aarch64\ps\switch_aarch64.S'),
  (Join-Path $SrcRoot 'arch\aarch64\mm\mmu_aarch64.c'),
  (Join-Path $SrcRoot 'arch\aarch64\kernel\ow_arch64_full_main.c'),
  (Join-Path $SrcRoot 'arch\aarch64\kernel\ow_aarch64_bringup_init.c'),
  (Join-Path $SrcRoot 'arch\aarch64\kernel\ow_string_aarch64.c'),
  (Join-Path $SrcRoot 'arch\aarch64\kernel\ow_irq_backend_aarch64.c'),
  (Join-Path $SrcRoot 'arch\aarch64\kernel\ow_softfloat_stubs.c'),
  (Join-Path $SrcRoot 'arch\aarch64\hal\ow_aarch64_exc.c'),
  (Join-Path $SrcRoot 'hal\htl_aarch64.c')
) | Where-Object { Test-Path $_ }

$sib = New-Object System.Collections.Generic.List[string]
foreach ($p in @(
  (Join-Path $superunicode 'src'),
  (Join-Path $superunicode 'sutf\src'),
  (Join-Path $superunicode 'sust\src'),
  (Join-Path $superunicode 'suf\src'),
  (Join-Path $superunicode 'superunicode\src'),
  (Join-Path $superunicode 'superunicode_extended\src'),
  (Join-Path $ows 'common\src'),
  (Join-Path $ows 'owfs\src'),
  (Join-Path $ows 'usfs\src')
)) { foreach ($f in (Get-CFiles $p -recurse)) { $sib.Add($f) } }

foreach ($f in @(
  (Join-Path $vipDir 'univip_fvip.c')
)) { if (Test-Path $f) { $sib.Add($f) } }

$all = New-Object System.Collections.Generic.List[string]
foreach ($f in $kernelOut) { if ($f) { $all.Add($f) } }
foreach ($f in $arch)      { if ($f) { $all.Add($f) } }
foreach ($f in $sib)       { if ($f) { $all.Add($f) } }
$all = $all | Sort-Object -Unique

Write-Host ("total sources: {0}  (kernel {1}, arch {2}, sibling {3})" -f $all.Count, $kernelOut.Count, $arch.Count, $sib.Count)

# ---- compile ------------------------------------------------------------
$objs = New-Object System.Collections.Generic.List[string]
$failed = New-Object System.Collections.Generic.List[string]
$n = 0
foreach ($s in $all) {
  $n++
  $o = Join-Path $objDir ("o{0}.o" -f $n)
  # extension-aware: .S via clang, .c via clang; capture error, never hide.
  $useFlags = if ($s -match '\.(S|s)$') { $flagsAsm } else { $flags }
  $err = & $Clang @useFlags -c $s -o $o 2>&1
  if ($LASTEXITCODE -ne 0) {
    $failed.Add($s)
    Write-Host ("CFAIL {0}`n      {1}" -f $s, (($err | Select-Object -First 2) -join "`n      "))
  } else {
    $objs.Add($o)
  }
}
Write-Host ("compiled {0}, failed {1}" -f $objs.Count, $failed.Count)

# ---- link ---------------------------------------------------------------
$ldScript = Join-Path $SrcRoot 'arch\aarch64\kernel\vmlinux.lds'
$elf = Join-Path $OUT 'openwinkrnl-aarch64-full.elf'
$objArr = $objs.ToArray()
& $Lld -nostdlib -static -T $ldScript -o $elf @objArr 2>&1 | Select-Object -First 60
Write-Host ("link={0} -> {1}" -f $LASTEXITCODE, $elf)
