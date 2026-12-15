@echo off
setlocal
set "BT=C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools"
set "VCVARS=%BT%\VC\Auxiliary\Build\vcvars64.bat"
set "CMAKE=%BT%\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
set "NINJA=%BT%\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja\ninja.exe"

call "%VCVARS%" || exit /b 1
"%CMAKE%" -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release "-DCMAKE_MAKE_PROGRAM=%NINJA%" || exit /b 1
"%CMAKE%" --build build || exit /b 1

if /i "%1"=="--test" (
    build\onlyme_bridge_tests.exe || exit /b 1
    build\onlyme_tests.exe || exit /b 1
)
echo Build OK: build\onlyme.exe, build\onlyme-tray.exe, build\onlyme_tests.exe
