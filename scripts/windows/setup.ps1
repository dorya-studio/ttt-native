# SPDX-License-Identifier: GPL-3.0-or-later
#
# The Windows build's tools and libraries, idempotent:
#   - winget: CMake, Ninja, LLVM (clang, lld, llvm-ml64), the Visual Studio 2022 Build Tools
#     with the x64 C++ tools and the Windows 11 SDK (the MSVC C++ library and the Windows
#     import libraries clang links against);
#   - SDL2's development package for Visual C++ (rt-boot's window, keyboard and audio);
#   - vcpkg and the libraries of the reference GS (-Pin builds) and the replacement pack (zstd, libpng, libjpeg-turbo, libwebp, freetype,
#     directx-headers) as static libraries with the dynamic C runtime (x64-windows-static-md).
# Run from an elevated PowerShell (the Build Tools installer needs it):
#   powershell -ExecutionPolicy Bypass -File scripts\windows\setup.ps1 [-Root <root>] [-Deps <root>\deps]
# -Deps defaults to <root>\deps, the folder build.ps1 reads; without -Root: %TTT_ROOT% when set,
# else <repo>\build\windows (inside this checkout's ignored build\), as in build.ps1.
param(
	[string]$Root = "",
	[string]$Deps = "",
	[string]$Sdl2Version = "2.32.10",
	[switch]$NoWinget
)
$ErrorActionPreference = "Stop"
if (-not $Root) { $Root = $env:TTT_ROOT }
if (-not $Root) { $Root = Join-Path (Resolve-Path (Join-Path $PSScriptRoot "..\..")).Path "build\windows" }
if (-not $Deps) { $Deps = Join-Path $Root "deps" }

function Winget-Install([string]$id, [string[]]$extra = @()) {
	& winget list --id $id -e --accept-source-agreements *> $null
	if ($LASTEXITCODE -eq 0) { Write-Host "have $id"; return }
	Write-Host "installing $id"
	& winget install --id $id -e --silent --accept-package-agreements --accept-source-agreements --disable-interactivity @extra
	if ($LASTEXITCODE -ne 0) { throw "winget install $id failed ($LASTEXITCODE)" }
}

if (-not $NoWinget) {
	Winget-Install "Kitware.CMake"
	Winget-Install "Ninja-build.Ninja"
	Winget-Install "LLVM.LLVM"
	Winget-Install "Microsoft.VisualStudio.2022.BuildTools" @("--override",
		"--quiet --wait --norestart --nocache --add Microsoft.VisualStudio.Component.VC.Tools.x86.x64 --add Microsoft.VisualStudio.Component.Windows11SDK.22621")
}

New-Item -ItemType Directory -Force $Deps | Out-Null

# SDL2 (the VC development package carries cmake\sdl2-config.cmake and lib\x64\SDL2.dll).
$sdl = Join-Path $Deps "SDL2-$Sdl2Version"
if (-not (Test-Path (Join-Path $sdl "cmake\sdl2-config.cmake"))) {
	$zip = Join-Path $Deps "SDL2-devel-$Sdl2Version-VC.zip"
	$url = "https://github.com/libsdl-org/SDL/releases/download/release-$Sdl2Version/SDL2-devel-$Sdl2Version-VC.zip"
	Write-Host "downloading $url"
	& curl.exe -sSLf -o $zip $url
	if ($LASTEXITCODE -ne 0) { throw "download failed: $url" }
	& tar.exe -xf $zip -C $Deps
	if ($LASTEXITCODE -ne 0) { throw "unpack failed: $zip" }
}
Write-Host "SDL2: $sdl"

# vcpkg and the libraries of the reference GS (-Pin builds) and zstd.
$vcpkg = Join-Path $Deps "vcpkg"
if (-not (Test-Path (Join-Path $vcpkg ".git"))) {
	& git clone --depth 1 https://github.com/microsoft/vcpkg.git $vcpkg
	if ($LASTEXITCODE -ne 0) { throw "git clone vcpkg failed" }
}
if (-not (Test-Path (Join-Path $vcpkg "vcpkg.exe"))) {
	& (Join-Path $vcpkg "bootstrap-vcpkg.bat") -disableMetrics
	if ($LASTEXITCODE -ne 0) { throw "bootstrap-vcpkg failed" }
}
& (Join-Path $vcpkg "vcpkg.exe") install zstd libpng libjpeg-turbo libwebp freetype directx-headers `
	--triplet x64-windows-static-md --clean-after-build
if ($LASTEXITCODE -ne 0) { throw "vcpkg install failed" }
Write-Host "vcpkg: $vcpkg (triplet x64-windows-static-md)"
Write-Host "setup done"
