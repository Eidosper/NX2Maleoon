@echo off
setlocal
rem NX2Maleoon Release Installer - GUI launcher (ASCII-only content, encoding safe)
set "HERE=%~dp0"
set "PYW=C:\Users\Ei\AppData\Local\Programs\Python\Python313\pythonw.exe"
set "PY=C:\Users\Ei\AppData\Local\Programs\Python\Python313\python.exe"
if exist "%PYW%" (
    start "" "%PYW%" "%HERE%src\run_gui.py"
    exit /b 0
)
if exist "%PY%" (
    start "" "%PY%" "%HERE%src\run_gui.py"
    exit /b 0
)
where pythonw.exe >nul 2>nul
if %errorlevel%==0 (
    start "" pythonw.exe "%HERE%src\run_gui.py"
    exit /b 0
)
start "" python "%HERE%src\run_gui.py"
endlocal
