# One-click Release build & unit test runner for OnlyMe (MSVC 2022 + CMake + Ninja)
param(
    [switch]$RunTests
)

$ErrorActionPreference = "Stop"
$bt = "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools"
$vcvars = "$bt\VC\Auxiliary\Build\vcvars64.bat"
$cmake = "$bt\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
$ninja = "$bt\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja\ninja.exe"

if (!(Test-Path $vcvars)) {
    throw "VS 2022 Build Tools not found at $bt"
}

cmd.exe /c "`"$vcvars`" && `"$cmake`" -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release `"-DCMAKE_MAKE_PROGRAM=$ninja`" && `"$cmake`" --build build"
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

if ($RunTests) {
    .\build\onlyme_bridge_tests.exe
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    .\build\onlyme_tests.exe
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
}

Write-Host "Build OK: build\onlyme.exe, build\onlyme-tray.exe, build\onlyme_tests.exe" -ForegroundColor Green
