@echo off
rem Sound test: runs the intro four ways, appending each run to DEBUG.LOG.
rem Listen to each run, press a key to end it, and note which runs sounded right.
rem Bring DEBUG.LOG back along with your notes.

echo.
echo Run 1 of 4: default settings
pause
main /debug

echo.
echo Run 2 of 4: /compat (plain Sound Blaster 2.0 commands)
pause
main /debug /compat

echo.
echo Run 3 of 4: /rate:11025
pause
main /debug /rate:11025

echo.
echo Run 4 of 4: /compat /rate:11025
pause
main /debug /compat /rate:11025

echo.
echo Done. Results are in DEBUG.LOG
