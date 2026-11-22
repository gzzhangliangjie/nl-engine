@echo off
rem city assets pairing gate wrapper: run check_city_assets.py with python from PATH.
rem args pass through; exit code = python exit code (0 ok / 1 broken / 0 selftest).
python "%~dp0check_city_assets.py" %*
