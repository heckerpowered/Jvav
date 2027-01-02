@echo off
setlocal
if not defined JVAV_MAMBA set "JVAV_MAMBA=mamba.exe"
"%JVAV_MAMBA%" --emit-codeql --project .
exit /b %errorlevel%
