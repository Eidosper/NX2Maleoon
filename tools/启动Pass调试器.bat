@echo off
cd /d "%~dp0"
py -3.13 "%~dp0pass_debugger.py"
if errorlevel 1 (
 echo FAILED: need Python 3.13 with tkinter
 pause
)
