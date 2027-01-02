@echo off
setlocal
if not defined JVAV_MAMBA set "JVAV_MAMBA=mamba.exe"
if "%JVAV_CODEQL_REPOSITORY%"=="1" (
    python tools/code_scanning.py --emit-codeql "%JVAV_MAMBA%"
) else (
    "%JVAV_MAMBA%" --emit-codeql --project .
)
exit /b %errorlevel%
