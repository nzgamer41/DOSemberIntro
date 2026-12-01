@echo off
rem PicoGUS Sound Blaster static test, round 2: three runs, all logged to DEBUG.LOG.
rem For each run note: is the static there, and does it start while the logo
rem slides in or only once the scroller and music start?

echo.
echo Run 1 of 3: /nosound (sound card never touched)
pause
main /debug /nosound

echo.
echo Run 2 of 3: /nosound /lowio (no sound, quiet idle loop)
pause
main /debug /nosound /lowio

echo.
echo Run 3 of 3: /lowio (music on, quiet idle loop)
pause
main /debug /lowio

echo.
echo Done. Results are in DEBUG.LOG
