# build_sibling_libs.ps1 - build sibling superunicode + vip + OpenWindows-Storage
# as AArch64-none-elf STATIC LIBRARIES using clang + llvm-ar into a CLEAN dir.
#
# (Replaces relying on sibling CMake's per-target ARCHIVE_OUTPUT_DIRECTORY /
#  in-tree bin outputs, which silently dropped libs / pulled MSVC .obj.  We
#  compile sibling freestanding sources ourselves and `llvm-ar rcs`.)
#
# Sibling CMake can still be used (see git history); this is the robust path.
param(
  [string]$SrcRoot = (Resolve-Path (Join-Path $PSScriptRoot '..\..\..')),
  [string]$Clang   = 'C:\Program Files\LLVM\bin\clang.exe',
  [string]$Ar      = 'C:\Program Files\LLVM\bin\llvm-ar.exe',
  [string]$OutDir  = ''
)
$SIB = (Resolve-Path (Join-Path $SrcRoot '..')).Path
if ([string]::IsNullOrEmpty($OutDir)) { $OutDir = Join-Path $SrcRoot 'build-arch64-full\sibling-libs' }
if (Test-Path $OutDir) { Remove-Item -Recurse -Force $OutDir }
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

$freestanding = Join-Path $SrcRoot 'arch\aarch64\include\freestanding'
$SU = Join-Path $SIB 'superunicode'
$incs = @("-I$freestanding","-I$SrcRoot\inc","-I$SU\include","-I$SU\sust\include","-I$SU\sutf\include","-I$SU\suf\include","-I$SU\suf\include\suf","-I$SU\superunicode_extended\include","-I$SU\include\sust","-I$SU\include\sutf","-I$SIB\vip","-I$SIB\OpenWindows-Storage\common\include","-I$SIB\OpenWindows-Storage\owfs\include","-I$SIB\OpenWindows-Storage\usfs\include","-I$SrcRoot\build-cmake4\generated","-I$SrcRoot\build-generated\generated")
$cflags = @('--target=aarch64-none-elf','-ffreestanding','-nostdlib','-std=c99','-O1','-mstrict-align','-fno-stack-protector','-fno-pic','-fno-pie')

function Get-CFiles([string]$p,[switch]$r){
  if(-not(Test-Path $p)){return @()}
  $g=if($r){Get-ChildItem -Recurse -Include *.c -Path $p -EA SilentlyContinue | Where-Object { $_.FullName -notmatch '\\(build|tests?|test|compat|unified|tools|template|sdk|plugin)\\' }}else{Get-ChildItem -Include *.c -Path ($p + '\\*') -EA SilentlyContinue}
  @($g|ForEach-Object FullName)
}

function Build-Ar([string]$name,[string[]]$srcs,[string]$libname){
  Write-Host ("== {0} ==" -f $name)
  $od = Join-Path $OutDir ($name + '-obj'); New-Item -ItemType Directory -Force -Path $od | Out-Null
  $objs=@(); $n=0; $f=0
  foreach($s in ($srcs | Sort-Object -Unique)){
    if(-not $s){continue}; $n++
    $o = Join-Path $od ("o{0}.o" -f $n)
    $err = & $Clang @cflags @incs -c $s -o $o 2>&1
    if($LASTEXITCODE -ne 0){ $f++; Write-Host ("  CFAIL {0}" -f (Split-Path $s -Leaf)) } else { $objs += $o }
  }
  $lib = Join-Path $OutDir $libname
  if($objs.Count -gt 0){ & $Ar rcs $lib @objs; Write-Host ("  {0}  ({1} obj, {2} failed)" -f $libname,$objs.Count,$f) }
  else { Write-Host ("  {0} NOT created (0 obj)" -f $libname) }
}

# ---- superunicode (everything freestanding; exclude non-freestanding suf_builder/suf_conv) ----
$suSrcs = @()
foreach($p in @("$SU\src","$SU\sutf\src","$SU\sust\src","$SU\suf\src","$SU\superunicode_extended\src")){ $suSrcs += Get-CFiles $p -r }
$suSrcs += (Join-Path $SU 'suf\src\suf_parser.c'),(Join-Path $SU 'sutf\src\sucs_mode.c'),(Join-Path $SU 'sutf\src\sutf8.c')
$suSrcs = $suSrcs | Where-Object { $_ -notmatch '\b(suf_builder|suf_conv|extsucs_ucd_names)\b' }
Build-Ar 'superunicode' $suSrcs 'libsuperunicode.a'

# ---- vip ----
Build-Ar 'vip' @((Join-Path $SIB 'vip\univip_fvip.c')) 'libvip.a'

# ---- OpenWindows-Storage ----
$owsCommon = Get-CFiles (Join-Path $SIB 'OpenWindows-Storage\common\src')
Build-Ar 'ow_common' $owsCommon 'libow_common.a'
Build-Ar 'owfs' (Get-CFiles (Join-Path $SIB 'OpenWindows-Storage\owfs\src')) 'libowfs.a'
Build-Ar 'usfs' (Get-CFiles (Join-Path $SIB 'OpenWindows-Storage\usfs\src')) 'libusfs.a'

Write-Host ("`nsibling libs in {0}:" -f $OutDir)
Get-ChildItem -Filter *.a $OutDir -EA SilentlyContinue | ForEach-Object { Write-Host ("  {0}" -f $_.Name) }
