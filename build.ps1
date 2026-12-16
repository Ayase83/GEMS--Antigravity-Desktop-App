# =============================================================================
# build.ps1 — Native C++17 build script for Gems.exe (zero external DLLs)
# =============================================================================
# Compiles Windows resources (gems.ico icon + version metadata via windres.exe)
# then statically links all C++ sources (src_cpp\*.cpp) with g++.exe (MSYS2 UCRT64)
# to produce an ultra-lightweight standalone executable (~360 KB).
# =============================================================================

param(
    [string]$OutName = 'Gems.exe',
    [string]$OutPath = '',
    [string]$IconDir = ''
)

$ErrorActionPreference = 'Stop'

# 1. Locate project root and MSYS2 UCRT64 tools (g++ and windres)
$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$gpp = 'C:\msys64\ucrt64\bin\g++.exe'
$windres = 'C:\msys64\ucrt64\bin\windres.exe'
if (-not (Test-Path $gpp)) {
    $cmd = Get-Command 'g++' -ErrorAction SilentlyContinue
    if ($cmd) { $gpp = $cmd.Source }
}
if (-not (Test-Path $windres)) {
    $cmd = Get-Command 'windres' -ErrorAction SilentlyContinue
    if ($cmd) { $windres = $cmd.Source }
}
if (-not (Test-Path $gpp)) {
    throw "Compilateur C++ g++ introuvable (attendu : C:\msys64\ucrt64\bin\g++.exe)"
}

$outExe = if ([string]::IsNullOrWhiteSpace($OutPath)) { Join-Path $root $OutName } else { $OutPath }
$srcDir = Join-Path $root 'src_cpp'
$resIconDir = if ([string]::IsNullOrWhiteSpace($IconDir)) { Join-Path $root 'assets' } else { $IconDir }
$sources = Get-ChildItem -Path $srcDir -Filter '*.cpp' | ForEach-Object { $_.FullName }

# 2. Compile Windows resource file (gems.rc -> gems_res.o) to embed the app icon
$resObj = Join-Path (Split-Path -Parent $outExe) 'gems_res.o'
$rcPath = Join-Path $srcDir 'gems.rc'
if ((Test-Path $windres) -and (Test-Path $rcPath) -and (Test-Path (Join-Path $resIconDir 'gems.ico'))) {
    Write-Host "Compilation des ressources (icône Gems)..."
    & $windres -I $srcDir -I $resIconDir -i $rcPath -o $resObj -O coff
    if ($LASTEXITCODE -ne 0) {
        throw "Echec windres (code $LASTEXITCODE)"
    }
}

# 3. Compiler flags:
#    -O2 -s       : speed optimization + strip debug symbols (compact binary)
#    -mwindows    : Win32 GUI subsystem (no black console window on launch)
#    -static ...  : 100% static linking (no external MinGW DLLs required at runtime)
$args = @(
    '-O2',
    '-s',
    '-std=c++17',
    '-mwindows',
    '-municode',
    '-DUNICODE',
    '-D_UNICODE',
    '-Wall',
    '-Wextra',
    '-Wno-unused-parameter',
    '-static',
    '-static-libgcc',
    '-static-libstdc++',
    '-Wl,-Bstatic',
    '-lwinpthread',
    '-Wl,-Bdynamic'
)
$args += $sources
if (Test-Path $resObj) {
    $args += $resObj
}

# Native Windows system libraries (present on all Windows 10 / 11 installations)
$args += @(
    '-o', $outExe,
    '-lgdiplus',
    '-lcomctl32',
    '-lshell32',
    '-lole32',
    '-luser32',
    '-lgdi32',
    '-ladvapi32'
)

Write-Host "Compilation C++ natif de $outExe..."
& $gpp @args
$buildCode = $LASTEXITCODE
if (Test-Path $resObj) { Remove-Item $resObj -Force -ErrorAction SilentlyContinue }
if ($buildCode -ne 0) {
    throw "Echec de compilation C++ (code $buildCode)"
}

$sizeKb = [Math]::Round((Get-Item $outExe).Length / 1KB, 1)
Write-Host "Compile avec succes: $outExe ($sizeKb KB)"
