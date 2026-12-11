@echo off
rem ALIGN-GATE wrapper: run check-alignment.py with python from PATH. args passthrough;
rem exit code = python exit code (0 clean, 1 violation, 2 usage).
python "%~dp0..\modules\test-framework\check-alignment.py" %*
