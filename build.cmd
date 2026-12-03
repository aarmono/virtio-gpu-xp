@echo off
rem Build both drivers for Windows XP x86 with WDK 7.1.
rem Usage: build.cmd [fre|chk]   (default: chk)
setlocal

if not defined WDKROOT if exist D:\WinDDK\7600.16385.1\bin\setenv.bat set WDKROOT=D:\WinDDK\7600.16385.1
if not defined WDKROOT set WDKROOT=C:\WinDDK\7600.16385.1
set CFG=%1
if "%CFG%"=="" set CFG=chk

if not exist "%WDKROOT%\bin\setenv.bat" (
    echo WDK 7.1 not found at %WDKROOT%. Set WDKROOT.
    exit /b 1
)

call "%WDKROOT%\bin\setenv.bat" %WDKROOT%\ %CFG% x86 WXP no_oacr
cd /d "%~dp0"
rem build.exe, not build: cmd looks in the current folder first, and a bare
rem "build" would find this script and run it again.
build.exe -cZg
exit /b %ERRORLEVEL%
