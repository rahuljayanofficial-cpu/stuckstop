@echo off
rem Build StuckStop for QNX 8.0 x86_64 on a Windows host.
rem Set QNX_SDP to your QNX SDP 8.0 folder (the one holding qnxsdp-env.bat).
if "%QNX_SDP%"=="" set QNX_SDP=%USERPROFILE%\qnx800
call "%QNX_SDP%\qnxsdp-env.bat" >nul || exit /b 1
cd /d "%~dp0" && make %*
