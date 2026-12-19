@echo off
rem Splat2nRecomp: double-click to play (runs tools\20_playtest.ps1: the last build, no time limit; close the game window to stop)
powershell -ExecutionPolicy Bypass -File "%~dp0tools\20_playtest.ps1" %*
pause
