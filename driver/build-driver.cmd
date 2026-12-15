@echo off
setlocal EnableExtensions
pushd "%~dp0.." || exit /b 1
set "TOOLS=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not defined VCToolsInstallDir (
  for /f "usebackq tokens=*" %%i in (`"%TOOLS%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VS=%%i"
  call :vc || exit /b 1
)
set "KIT=10.0.26100.0"
set "WDK=%CD%\third_party\wdk48\c"
set "SDK=%ProgramFiles(x86)%\Windows Kits\10"
set "OUT=%CD%\build_driver"
if not exist "%WDK%\Include\%KIT%\km\portcls.h" (
  echo Missing WDK. Run driver\fetch-wdk.ps1 first.
  exit /b 1
)
if not exist "%OUT%\unsigned" mkdir "%OUT%\unsigned"
cl.exe /nologo /std:c++20 /O2 /MT /EHsc /W4 /WX /Fo"%OUT%\bridge_tests.obj" /Fe"%OUT%\bridge_tests.exe" driver\tests\bridge_tests.cpp || exit /b 1
"%OUT%\bridge_tests.exe" || exit /b 1
cl.exe /nologo /std:c++20 /O2 /MT /EHsc /W4 /WX /guard:cf /DUNICODE /D_UNICODE /D_WIN32_WINNT=0x0A00 /DNTDDI_VERSION=0x0A000008 /Fo"%OUT%\setup.obj" /Fe"%OUT%\OnlyMeMicSetup.exe" driver\setup.cpp /link /guard:cf setupapi.lib newdev.lib cfgmgr32.lib advapi32.lib wintrust.lib || exit /b 1
set "INCLUDE=%WDK%\Include\%KIT%\km;%WDK%\Include\%KIT%\km\crt;%WDK%\Include\%KIT%\shared;%SDK%\Include\%KIT%\shared;%VCToolsInstallDir%include"
set "LIB=%WDK%\Lib\%KIT%\km\x64"
set "CC=/nologo /c /kernel /Zl /GR- /EHs-c- /O2 /Oi /Gy /GS /guard:cf /Zp8 /std:c++17 /W4 /WX /Zc:throwingNew- /Zc:threadSafeInit- /utf-8 /D_AMD64_ /DAMD64 /D_WIN64 /D_WIN32_WINNT=0x0A00 /DNTDDI_VERSION=0x0A000008 /DWINVER=0x0A00 /DUNICODE /D_UNICODE /DPOOL_NX_OPTIN=1 /DDEPRECATE_DDK_FUNCTIONS=1"
for %%f in (driver adapter stream miniport) do (
  cl.exe %CC% /Fo"%OUT%\%%f.obj" "driver\src\%%f.cpp" || exit /b 1
)
pushd "%OUT%" || exit /b 1
link.exe /nologo /WX /nodefaultlib /kernel /driver:wdm /subsystem:native,10.00 /machine:x64 /entry:GsDriverEntry /dynamicbase /nxcompat /integritycheck /guard:cf /opt:ref,icf /out:unsigned\OnlyMeMic.sys /debug:full /pdb:OnlyMeMic.pdb /PDBALTPATH:OnlyMeMic.pdb driver.obj adapter.obj stream.obj miniport.obj portcls.lib ntoskrnl.lib hal.lib ksguid.lib wmilib.lib bufferoverflowfastfailk.lib || exit /b 1
popd
copy /y driver\OnlyMeMic.inf "%OUT%\unsigned\OnlyMeMic.inf" >nul || exit /b 1
for %%m in (w u h) do (
  "%WDK%\tools\%KIT%\x64\infverif.exe" /%%m "%OUT%\unsigned\OnlyMeMic.inf" || exit /b 1
)
"%WDK%\bin\%KIT%\x86\Inf2Cat.exe" /driver:"%OUT%\unsigned" /os:10_VB_X64,10_CO_X64,10_NI_X64,10_GE_X64 /nocat || exit /b 1
popd
exit /b 0
:vc
if not defined VS exit /b 1
call "%VS%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
exit /b 0
