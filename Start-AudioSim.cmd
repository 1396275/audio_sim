@echo off
setlocal DisableDelayedExpansion
set "AUDIOSIM_LAUNCH_ROOT=%~dp0"
powershell.exe -NoLogo -NoProfile -NonInteractive -Command ^
  "$root = $env:AUDIOSIM_LAUNCH_ROOT;" ^
  "$app = Get-Item -LiteralPath (Join-Path $root 'Run\AudioSim.exe') -ErrorAction SilentlyContinue;" ^
  "$preview = Get-Item -LiteralPath (Join-Path $root 'build\windows-release\CAN-Graph\AudioSim.exe') -ErrorAction SilentlyContinue;" ^
  "if ($preview -and (-not $app -or $preview.LastWriteTimeUtc -gt $app.LastWriteTimeUtc)) { $app = $preview };" ^
  "if (-not $app) { Write-Error 'Run Tools\Build-AudioSim.ps1 first.'; exit 1 };" ^
  "Start-Process -FilePath $app.FullName -WorkingDirectory $app.DirectoryName -ErrorAction Stop"
if errorlevel 1 (
  pause
  exit /b 1
)
