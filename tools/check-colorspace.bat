@echo off
rem M-CS0 wrapper: run check-colorspace.py with python from PATH.
rem args pass through; exit code = python exit code (0 report/clean, 1 --strict violation, 2 usage).
python "%~dp0..\modules\test-framework\check-colorspace.py" %*
