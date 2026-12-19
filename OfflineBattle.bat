@echo off
rem Splat2nRecomp offline battle test (OFFLINE_BATTLES_PLAN.md, Phase 0/1): a Turf War on Humpback Pump Track, you + bots (3 v 3).
rem Plays on a COPY of the Claude save (saves\_offtest), so no real save is touched. Never online. Close the window to stop.
cd /d "%~dp0"
if not exist saves\_offtest mkdir saves\_offtest
copy /y saves\Claude\*.* saves\_offtest\ >nul
set SPLAT_SCENE_MAP=Fld_Wave00_Vss
set SPLAT_OFFBAT_BOTS=1
set SPLAT_OFFBAT_DIAG=1
powershell -ExecutionPolicy Bypass -File "%~dp0tools\20_playtest.ps1" -Save _offtest -Scene Versus %*
pause
