@echo off
REM ============================================================
REM  Shim for the WinUI 3 (WinUIShell) RTGL launcher.
REM  Requires PowerShell 7.4+ (pwsh) and the WinUIShell module:
REM    winget install Microsoft.PowerShell
REM    Install-Module WinUIShell -Scope CurrentUser
REM
REM  Double-click to open the launcher GUI, or pass script args through:
REM    launch-dhewm3_rtgl.bat -NoGui -DryRun
REM    launch-dhewm3_rtgl.bat -ExtraArgs "+map game/mars_city1"
REM
REM  Env overrides still work: D3RTGL_BIN / D3RTGL_DIR / D3RTGL_DRYRUN=1
REM ============================================================
setlocal
where pwsh >nul 2>&1
if errorlevel 1 (
  echo [ERROR] PowerShell 7 pwsh.exe not found on PATH.
  echo         Install it with: winget install Microsoft.PowerShell
  echo         Then: pwsh -Command "Install-Module WinUIShell -Scope CurrentUser"
  pause
  exit /b 1
)
pwsh -NoProfile -ExecutionPolicy Bypass -File "%~dp0launch-dhewm3_rtgl.ps1" %*
set "RC=%ERRORLEVEL%"
if not "%RC%"=="0" (
  echo [launcher exited with code %RC%]
  pause
)
endlocal
exit /b %RC%
