@echo off
rem SPDX-License-Identifier: GPL-3.0-or-later
setlocal
if defined VIRTUAL_ENV (
    "%VIRTUAL_ENV%\Scripts\python.exe" -I -B "%~dp0rescue.py" %*
) else (
    py -3 -I -B "%~dp0rescue.py" %*
)
exit /b %errorlevel%
