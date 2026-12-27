# build_full_aarch64_libs.ps1 - full-tree AArch64 kernel: compile my kernel + arch
# objs, build sibling libs (build_sibling_libs.ps1), then:
#   ld.lld -nostdlib -T arch/aarch64/kernel/vmlinux.lds \
#     openwinkrnl-aarch64-full.elf <kernel>.o <arch>.o --start-group sibling-libs/*.a --end-group
param(
  [string]$SrcRoot = (Resolve-Path (Join-Path $PSScriptRoot '..\..\..')),
  [string]$Clang   = 'C:\Program Files\LLVM\bin\clang.exe',
  [string]$Lld     = 'C:\Program Files\LLVM\bin\ld.lld.exe',
  [string]$OutDir  = '',
  [switch]$Boot
)
$SIB = (Resolve-Path (Join-Path $SrcRoot '..')).Path
if ([string]::IsNullOrEmpty($OutDir)) { $OutDir = Join-Path $SrcRoot 'build-arch64-full' }
$objDir = Join-Path $OutDir 'obj'
$libDir = Join-Path $OutDir 'sibling-libs'
New-Item -ItemType Directory -Force -Path $objDir | Out-Null

$superunicode = Join-Path $SIB 'superunicode'; $vipDir = Join-Path $SIB 'vip'; $ows = Join-Path $SIB 'OpenWindows-Storage'; $owe = Join-Path $SIB 'OpenWindows-Essentials'
$freestanding = Join-Path $SrcRoot 'arch\aarch64\include\freestanding'
$flags = @('--target=aarch64-none-elf','-ffreestanding','-fno-stack-protector','-fno-pic','-fno-pie','-nostdlib','-mgeneral-regs-only','-std=c99','-O1','-mstrict-align','-DOW_ARCH=OW_ARCH_AARCH64','-DCIS_DEV_TRUST',
  "-I$SrcRoot\inc","-I$SrcRoot\inc\bancode","-I$SrcRoot\bancode","-I$SrcRoot\arch\aarch64\include","-I$freestanding",
  "-I$superunicode\include","-I$superunicode\sust\include","-I$superunicode\sutf\include","-I$superunicode\suf\include","-I$superunicode\superunicode_extended\include",
  "-I$superunicode\include\sust","-I$superunicode\include\sutf","-I$superunicode\suf\include\suf",
  "-I$vipDir","-I$ows\common\include","-I$ows\owfs\include","-I$ows\usfs\include",
  "-I$SrcRoot\build-cmake4\generated","-I$SrcRoot\build-generated\generated","-I$owe\vendor\superunicode\suf\include")

function Get-CFiles([string]$p,[switch]$r){ if(-not(Test-Path $p)){return @()}; $g=if($r){Get-ChildItem -Recurse -Include *.c -Path $p -EA SilentlyContinue}else{Get-ChildItem -Include *.c -Path $p -EA SilentlyContinue}; @($g|ForEach-Object FullName) }

# ---- my 75 kernel objs + 9 arch objs -----------------------------------
$kernelDirs = 'core','hal','ps','syscall','kapi','sync','dpc','usermode','kdb','vfs','net','shell','rc','cis','kirql','irql','lib','diag','sentinel','kapa','sanitizer','storage','bancode','arch'
$kernel = New-Object System.Collections.Generic.List[string]
foreach ($d in $kernelDirs) { foreach ($f in (Get-CFiles (Join-Path $SrcRoot $d) -r)) { $kernel.Add($f) } }
$kernel = $kernel | Where-Object { $_ -notmatch 'hal\\htl\.c$' -and $_ -notmatch 'hal\\idt\.c$' -and $_ -notmatch 'hal\\kbd\.c$' -and $_ -notmatch '\\arch\\aarch64\\(kernel|hal|mm|ps)\\' -and $_ -notmatch '\\build' }

$arch = @(
 (Join-Path $SrcRoot 'arch\aarch64\boot\boot_aarch64_full.S'),
 (Join-Path $SrcRoot 'arch\aarch64\hal\interrupts_aarch64.S'),
 (Join-Path $SrcRoot 'arch\aarch64\ps\switch_aarch64.S'),
 (Join-Path $SrcRoot 'arch\aarch64\mm\mmu_aarch64.c'),
 (Join-Path $SrcRoot 'arch\aarch64\kernel\ow_arch64_full_main.c'),
 (Join-Path $SrcRoot 'arch\aarch64\kernel\ow_arch64_trace.c'),

 (Join-Path $SrcRoot 'arch\aarch64\kernel\ow_string_aarch64.c'),
 (Join-Path $SrcRoot 'arch\aarch64\kernel\ow_irq_backend_aarch64.c'),
 (Join-Path $SrcRoot 'arch\aarch64\kernel\ow_aarch64_bringup_init.c'),
 (Join-Path $SrcRoot 'arch\aarch64\kernel\ow_hal_stubs_aarch64.c'),
 (Join-Path $SrcRoot 'arch\aarch64\hal\ow_aarch64_exc.c'),
 (Join-Path $SrcRoot 'hal\htl_aarch64.c')) | Where-Object { Test-Path $_ }

$objs = New-Object System.Collections.Generic.List[string]; $failed = New-Object System.Collections.Generic.List[string]; $n=0
foreach ($s in (@($kernel)+@($arch) | Sort-Object -Unique)) {
  $n++; $o = Join-Path $objDir ("o{0}.o" -f $n)
  $err = & $Clang @flags -c $s -o $o 2>&1
  if ($LASTEXITCODE -ne 0) { $failed.Add($s); Write-Host ("CFAIL {0}" -f $s) } else { $objs.Add($o) }
}
Write-Host ("kernel+arch compiled {0}, failed {1} (kernel {2} + arch {3})" -f $objs.Count,$failed.Count,@($kernel).Count,@($arch).Count)

# ---- sibling static libs ------------------------------------------------
& (Join-Path $PSScriptRoot 'build_sibling_libs.ps1') -SrcRoot $SrcRoot -Clang $Clang -OutDir $libDir 2>&1 | Select-Object -Last 1

# ---- link ---------------------------------------------------------------
$libs = Get-ChildItem -Filter *.a -Path $libDir -ErrorAction SilentlyContinue | ForEach-Object FullName
$elf = Join-Path $OutDir 'openwinkrnl-aarch64-full.elf'
$ldScript = Join-Path $SrcRoot 'arch\aarch64\kernel\vmlinux.lds'
$objArr = $objs.ToArray()
Write-Host ("linking {0} objs + {1} sibling .a" -f $objArr.Count, $libs.Count)
& $Lld -nostdlib -static -T $ldScript -e ow_arch64_full_start -o $elf @objArr --start-group @libs --end-group
Write-Host ("link={0} -> {1}" -f $LASTEXITCODE, $elf)

# ---- optional QEMU full boot -------------------------------------------
if ($Boot -and $LASTEXITCODE -eq 0) {
  $qemu = 'C:\Program Files\qemu\qemu-system-aarch64.exe'; $serial = Join-Path $OutDir 'qemu_full_serial.log'
  if (Test-Path $qemu) {
    $p = Start-Process -FilePath $qemu -ArgumentList '-machine','virt','-cpu','cortex-a53','-m','512M','-nographic','-no-reboot','-kernel',$elf -RedirectStandardOutput $serial -RedirectStandardError "$serial.err" -PassThru
    $ok = $p.WaitForExit(20000); if (-not $ok) { $p.Kill() }
    Write-Host ("qemu exited={0} serial={1}" -f $ok, $serial); Get-Content $serial -ErrorAction SilentlyContinue | Select-Object -First 60
  } else { Write-Host "qemu-system-aarch64 not found" }
}
