@echo off
rem tiramisu\tools\build-msix.bat - Windows launcher for tools\build-msix.sh
rem
rem   tools\build-msix.bat [out-dir] [--edge-spoof] [--skip-build] [--skip-gate]
rem
rem The real build runs on the bash side (makemsix / osslsigncode / openssl /
rem clang-cl crossbuild): this file only finds Git Bash or WSL bash and calls
rem tools/build-msix.sh with every argument forwarded. Exit code propagates.
setlocal
cd /d "%~dp0.."

set "BASH="
if exist "%ProgramFiles%\Git\bin\bash.exe" set "BASH=%ProgramFiles%\Git\bin\bash.exe"
if not defined BASH if exist "%ProgramFiles%\Git\usr\bin\bash.exe" set "BASH=%ProgramFiles%\Git\usr\bin\bash.exe"
if not defined BASH for /f "delims=" %%B in ('where bash 2^>nul') do if not defined BASH set "BASH=%%B"
if not defined BASH (
  where wsl >nul 2>&1 && set "BASH=wsl"
)
if not defined BASH (
  echo ERROR: no bash found. Install Git for Windows ^(https://git-scm.com^) or WSL.
  echo Then re-run: tools\build-msix.bat
  exit /b 2
)

if "%BASH%"=="wsl" goto :wsl
"%BASH%" tools/build-msix.sh %*
exit /b %ERRORLEVEL%

:wsl
for /f "delims=" %%P in ('wsl wslpath -a "%CD%"') do set "ROOT=%%P"
wsl bash -c "cd %ROOT% && bash tools/build-msix.sh %*"
exit /b %ERRORLEVEL%
