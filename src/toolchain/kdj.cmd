@echo off
setlocal
if /i "%~1"=="update" goto update
if /i "%~1"=="version" goto version
if /i "%~1"=="--version" goto version
if "%~1"=="" goto help
if /i "%~1"=="--help" goto help
if /i "%~1"=="-h" goto help
goto usage

:version
set "version=development"
if exist "%~dp0..\VERSION" set /p "version="<"%~dp0..\VERSION"
echo KDJ %version%
exit /b 0

:update
if not "%~3"=="" goto usage
set "version=latest"
if not "%~2"=="" set "version=%~2"
"%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe" -NoLogo -NoProfile -File "%~dp0..\libexec\install.ps1" -Update -Version "%version%"
exit /b %errorlevel%

:usage
echo usage: kdj update [VERSION] ^| kdj --version 1>&2
exit /b 2

:help
echo usage: kdj update [VERSION] ^| kdj --version
