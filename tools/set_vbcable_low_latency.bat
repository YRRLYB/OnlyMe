@echo off
reg add "HKLM\SOFTWARE\VB-Audio\Cable" /v VBAudioCableWDM_Latency /t REG_DWORD /d 1024 /f /reg:64
pnputil /restart-device "ROOT\MEDIA\0003"
reg query "HKLM\SOFTWARE\VB-Audio\Cable" /reg:64
pause
