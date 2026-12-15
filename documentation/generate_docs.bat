@echo off
REM SPDX-License-Identifier: MIT
REM Copyright (c) 2026 Ashish kumar Verma
REM ============================================================================
REM  generate_docs.bat - regenerate the API documentation for this project
REM
REM  Double-click it, or run it from a command prompt. Nothing else is needed:
REM  it finds Doxygen itself, generates into documentation\html, and opens the
REM  result. Re-run it whenever the source changes.
REM
REM  Doxygen is not required to be on PATH. It is looked for in the places the
REM  Windows installer actually uses, because "add to PATH" is an optional box
REM  in that installer and is easy to miss.
REM ============================================================================
setlocal enabledelayedexpansion

cd /d "%~dp0"

set "DOXYGEN="

REM 1. On PATH?
where doxygen >nul 2>&1
if %errorlevel% equ 0 (
    set "DOXYGEN=doxygen"
    goto :found
)

REM 2. The usual install locations, machine then per-user.
for %%P in (
    "%ProgramFiles%\doxygen\bin\doxygen.exe"
    "%ProgramFiles(x86)%\doxygen\bin\doxygen.exe"
    "%LOCALAPPDATA%\Programs\doxygen\bin\doxygen.exe"
) do (
    if exist %%P (
        set "DOXYGEN=%%~P"
        goto :found
    )
)

echo.
echo  ERROR: Doxygen was not found.
echo.
echo  Install it with either of:
echo      winget install --id DimitriVanHeesch.Doxygen
echo      https://www.doxygen.nl/download.html
echo.
echo  Graphviz is optional. Installing it and setting HAVE_DOT = YES in
echo  Doxyfile adds call and caller graphs:
echo      winget install --id Graphviz.Graphviz
echo.
exit /b 1

:found
echo Using Doxygen at: !DOXYGEN!
"!DOXYGEN!" --version
echo.

REM Remove the previous output so deleted symbols do not linger as stale pages.
if exist "html" rmdir /s /q "html"

echo Generating documentation...
"!DOXYGEN!" Doxyfile
if %errorlevel% neq 0 (
    echo.
    echo  Doxygen reported an error. The Doxyfile in this folder was generated
    echo  from Doxygen 1.18.0; a much older version may reject some tags.
    echo  Regenerate a fresh template with:  doxygen -g Doxyfile.new
    exit /b %errorlevel%
)

echo.
if exist "html\index.html" (
    echo  Documentation written to: %~dp0html\index.html
    start "" "html\index.html"
) else (
    echo  WARNING: Doxygen finished but html\index.html was not produced.
    echo  Check INPUT and OUTPUT_DIRECTORY in Doxyfile.
    exit /b 1
)

endlocal
