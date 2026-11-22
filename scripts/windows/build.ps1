# SPDX-License-Identifier: GPL-3.0-or-later
#
# Build the runtime for Windows x64: rt-boot with the window,
# live audio and our renderer on D3D11 (rt_render, no ARMSX2 code), plus the translators rc-codegen
# and rc-vucodegen, and install them under -Prefix:
#   <Prefix>\bin\rt-boot.exe, SDL2.dll, rc-codegen.exe, rc-vucodegen.exe, rc-build-module.exe, ttt-broker.exe (with -Pin also
#   resources\shaders\, ARMSX2's HLSL);  <Prefix>\play.bat (the developers' launcher,
#   scripts\windows\play.bat, when present).
# Our code only: no game file is read or written here (the module DLLs: build-module.ps1).
#
#   powershell -ExecutionPolicy Bypass -File scripts\windows\build.ps1 [-Root <root>] [-Pin <pin>] `
#       [-Repo <repo>] [-Deps <root>\deps] [-Build <root>\build] [-Prefix <root>] [-Tests]
#
# -Root is the one folder the defaults hang off: -Deps <root>\deps (setup.ps1's SDL2 and vcpkg),
# -Build <root>\build, -Prefix <root>. Without -Root: %TTT_ROOT% when set, else <repo>\build\windows
# (inside the checkout's ignored build\). -Repo defaults to the checkout this script is in.
#
# Without -Pin the default build: no ARMSX2 source; `--gs d3d11` draws with rt_render. -Pin is
# an ARMSX2 checkout at the project's pinned revision (fetched separately; not part of this
# source) for a development-only reference build with ARMSX2's GSDevice11 (`--render pin`), never
# a release. -Tests also builds every runtime test and runs ctest.
# -NoGpu leaves the GPU out (SoftGs only). -Release (scripts/release/package.py): no build
# path in the binaries (the PDB named without its folder, sources mapped to "src"). -Jobs N: ninja -j N.
param(
	[string]$Pin = "",
	[string]$Repo = "",
	[string]$Root = "",
	[string]$Deps = "",
	[string]$Build = "",
	[string]$Prefix = "",
	[string]$Sdl2Version = "2.32.10",
	[switch]$Tests,
	[switch]$NoGpu,
	[switch]$Release,
	[int]$Jobs = 0
)
$ErrorActionPreference = "Stop"
if (-not $Repo) { $Repo = (Resolve-Path (Join-Path $PSScriptRoot "..\..")).Path }
if (-not $Root) { $Root = $env:TTT_ROOT }
if (-not $Root) { $Root = Join-Path $Repo "build\windows" }
if (-not $Deps) { $Deps = Join-Path $Root "deps" }
if (-not $Build) { $Build = Join-Path $Root "build" }
if (-not $Prefix) { $Prefix = $Root }

$llvm = "C:\Program Files\LLVM\bin"
if (Test-Path $llvm) { $env:PATH = "$llvm;$env:PATH" }
foreach ($t in @("clang.exe", "cmake.exe", "ninja.exe")) {
	if (-not (Get-Command $t -ErrorAction SilentlyContinue)) { throw "$t not found: run scripts\windows\setup.ps1" }
}
$sdl = Join-Path $Deps "SDL2-$Sdl2Version"
$vcpkg = Join-Path $Deps "vcpkg"
if (-not (Test-Path (Join-Path $sdl "cmake"))) {
	throw "SDL2 not found under ${Deps}: run scripts\windows\setup.ps1 with the same -Root or -Deps (or set TTT_ROOT)"
}
$fw = { param($p) $p -replace '\\', '/' }

function Run([string]$what, [string]$exe, [string[]]$argv) {
	Write-Host "== $what"
	& $exe @argv
	if ($LASTEXITCODE -ne 0) { throw "$what failed ($LASTEXITCODE)" }
}

# The runtime: Release, no sanitizers (the play build); rt_render's D3D11 backend unless -NoGpu,
# ARMSX2's D3D11 GS as well with -Pin. vcpkg gives zstd (the replacement pack) and the libraries
# of ARMSX2's GS.
$rt = Join-Path $Build "runtime"
$cfg = @("-S", (Join-Path $Repo "runtime"), "-B", $rt, "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release",
	"-DCMAKE_C_COMPILER=clang", "-DCMAKE_CXX_COMPILER=clang++", "-DRT_SANITIZE=OFF",
	"-DSDL2_DIR=$(& $fw (Join-Path $sdl 'cmake'))",
	"-DCMAKE_TOOLCHAIN_FILE=$(& $fw (Join-Path $vcpkg 'scripts\buildsystems\vcpkg.cmake'))", "-DVCPKG_TARGET_TRIPLET=x64-windows-static-md")
$relflags = @()
if ($Release) {
	$map = "-ffile-prefix-map=$(& $fw $Repo)=src"
	$relflags = @("-DCMAKE_C_FLAGS=$map", "-DCMAKE_CXX_FLAGS=$map", "-DCMAKE_EXE_LINKER_FLAGS=-Wl,/pdbaltpath:%_PDB%")
	$cfg += $relflags
}
if ($NoGpu) { $cfg += @("-DRT_RENDER_D3D11=OFF") }
elseif ($Pin) { $cfg += @("-DRT_GS_PIN_D3D11=ON", "-DRT_GS_PIN_DIR=$(& $fw $Pin)") }
Run "configure runtime" "cmake" $cfg
$targets = @("rt-boot", "rc-vucodegen", "ttt-broker")
if ($Tests) { $targets = @() }
$jflag = @()
if ($Jobs -gt 0) { $jflag = @("-j", "$Jobs") }
Run "build runtime" "ninja" (@("-C", $rt) + $jflag + $targets)
if ($Tests) {
	if ($Pin) { $env:RT_GS_HW_RESOURCES = Join-Path $Pin "bin\resources" }
	Run "ctest runtime" "ctest" @("--test-dir", $rt, "-j", "$([Environment]::ProcessorCount)", "--output-on-failure", "--timeout", "900")
}

# The translator (rc-codegen) from recomp/.
$rc = Join-Path $Build "recomp"
Run "configure recomp" "cmake" (@("-S", (Join-Path $Repo "recomp"), "-B", $rc, "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release",
	"-DCMAKE_C_COMPILER=clang", "-DCMAKE_CXX_COMPILER=clang++") + $relflags)
Run "build recomp" "ninja" (@("-C", $rc) + $jflag + @("rc-codegen", "rc-vucodegen", "rc-build-module"))

# Install.
$bin = Join-Path $Prefix "bin"
New-Item -ItemType Directory -Force $bin | Out-Null
Copy-Item -Force (Join-Path $rt "host\tools\rt-boot.exe") $bin
Copy-Item -Force (Join-Path $rt "net\ttt-broker.exe") $bin
Copy-Item -Force (Join-Path $sdl "lib\x64\SDL2.dll") $bin
Copy-Item -Force (Join-Path $rc "rc-codegen.exe") $bin
Copy-Item -Force (Join-Path $rc "rc-vucodegen.exe") $bin
Copy-Item -Force (Join-Path $rc "rc-build-module.exe") $bin
if ($Pin -and -not $NoGpu) {
	$res = Join-Path $bin "resources\shaders"
	New-Item -ItemType Directory -Force $res | Out-Null
	Copy-Item -Recurse -Force (Join-Path $Pin "bin\resources\shaders\*") $res
}
foreach ($f in @("play.bat")) {
	$src = Join-Path $PSScriptRoot $f
	if (-not (Test-Path $src)) { continue }  # the public source snapshot has no launcher
	$dst = Join-Path $Prefix $f
	if (-not (Test-Path $dst)) { Copy-Item $src $dst }
	else { Write-Host "kept $dst (scripts\windows\$f is the template)" }
}
Write-Host "installed under $Prefix"
