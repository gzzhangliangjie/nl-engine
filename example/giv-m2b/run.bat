@echo off
setlocal
rem GIV2b M-GIV2b - city-chain spatiotemporal filter acceptance.
rem ASCII only; CRLF; no parentheses in echo blocks.
rem Usage: run.bat verify   exit 0 = all checks green.
rem
rem City-chain S12 filter reuse (Phase 2/3): --gi runs runCityGi, --city-filter
rem wires the S12 temporal->spatial->sync filter chain, --filter-gi-dump
rem direct-outs the GI component (compose bypass) so the MAE gate measures the
rem GI component itself, not the composite (city composite GI share is small,
rem MAE ratio distorts there - measured 4.78 on composite, unusable).
rem
rem REF = --gi --filter-gi-dump           (no filter -> jitter off ->
rem                                        deterministic fixed-oct-grid GI)
rem OFF = --gi --city-filter --filter-sync --filter-gi-dump   (temporal+sync)
rem ON  = OFF + --spatial                 (temporal + 5x5 joint bilateral)
rem
rem City traceCB Q12-E jitter (tcb[18]/[19]) is gated on params.filterTemporal,
rem so REF runs jitter-free and OFF/ON accumulate against per-frame jittered
rem traces. 64-frame window: alpha=0.1 needs >40 frames to converge (measured:
rem hf 1.856@8f -> 1.675@64f monotonic).
rem
rem MAER=6.0 is calibrated from measurement (dx12 64f: ratio 5.069), NOT from
rem the S12 1.15. Structural reason: at 64 frames temporal has converged, so
rem OFF ~= REF (denominator MAE 0.132) and ANY spatial smoothing inflates the
rem ratio; absolute drift MAE(ON,ref)=0.667/255 (~0.26%) is sub-perceptual and
rem structure is guarded by edgeGradRatio 0.575 (>= 0.30). S12 used a 16-frame
rem window (larger denominator), hence its smaller 1.15.
rem
rem dx12/vulkan are UNROLLED on purpose: under cmd //c launched from a POSIX
rem shell, a for %%B loop is mangled to a literal %B.
rem
rem Assertions per backend:
rem   - all three shots exit 0 and log deviceErrors=0
rem   - check-s12-spatial.py onoffref: ON != OFF, hf(ON) <= HFR*hf(OFF),
rem     MAE(ON,ref) <= MAER*MAE(OFF,ref), edgeGradRatio >= 0.30
rem   - negative control: using OFF as ON must be rejected, nonzero exit
rem   - tool selftest must pass

set "ROOT=%~dp0..\.."
set "OUT=%~dp0"
set "SCENE=%ROOT%\example\cg2-m0\city.scene.engine"
set "SHOT=--no-hud --frames 64"
set "HFR=0.90"
set "MAER=6.0"
set "MINDIFF=1000"
set FAIL=0

rem ---- DX12 ----
echo [shot] dx12 REF  no-filter deterministic GI dump
"%ROOT%\build\DX12\viewer.exe" --scene "%SCENE%" --gi --filter-gi-dump %SHOT% --screenshot "%OUT%verify-ref-dx12.png" > "%OUT%verify-ref-dx12.log" 2>&1
if errorlevel 1 ( echo [FAIL] dx12 REF viewer exited nonzero & set FAIL=1 ) else ( echo [OK] dx12 REF exit 0 )
findstr /C:"deviceErrors=0" "%OUT%verify-ref-dx12.log" <nul >nul
if errorlevel 1 ( echo [FAIL] dx12 REF device errors & set FAIL=1 ) else ( echo [OK] dx12 REF deviceErrors=0 )

echo [shot] dx12 OFF  temporal plus sync, no spatial
"%ROOT%\build\DX12\viewer.exe" --scene "%SCENE%" --gi --city-filter --filter-sync --filter-gi-dump %SHOT% --screenshot "%OUT%verify-off-dx12.png" > "%OUT%verify-off-dx12.log" 2>&1
if errorlevel 1 ( echo [FAIL] dx12 OFF viewer exited nonzero & set FAIL=1 ) else ( echo [OK] dx12 OFF exit 0 )
findstr /C:"deviceErrors=0" "%OUT%verify-off-dx12.log" <nul >nul
if errorlevel 1 ( echo [FAIL] dx12 OFF device errors & set FAIL=1 ) else ( echo [OK] dx12 OFF deviceErrors=0 )

echo [shot] dx12 ON   temporal plus sync plus spatial
"%ROOT%\build\DX12\viewer.exe" --scene "%SCENE%" --gi --city-filter --filter-sync --spatial --filter-gi-dump %SHOT% --screenshot "%OUT%verify-on-dx12.png" > "%OUT%verify-on-dx12.log" 2>&1
if errorlevel 1 ( echo [FAIL] dx12 ON viewer exited nonzero & set FAIL=1 ) else ( echo [OK] dx12 ON exit 0 )
findstr /C:"deviceErrors=0" "%OUT%verify-on-dx12.log" <nul >nul
if errorlevel 1 ( echo [FAIL] dx12 ON device errors & set FAIL=1 ) else ( echo [OK] dx12 ON deviceErrors=0 )

echo [check] dx12 ON vs OFF vs REF
python "%ROOT%\tools\check-s12-spatial.py" onoffref "%OUT%verify-ref-dx12.png" "%OUT%verify-off-dx12.png" "%OUT%verify-on-dx12.png" %HFR% %MAER% %MINDIFF%
if errorlevel 1 ( echo [FAIL] dx12 onoffref & set FAIL=1 ) else ( echo [OK] dx12 onoffref )

rem ---- VULKAN ----
echo [shot] vulkan REF  no-filter deterministic GI dump
"%ROOT%\build\VULKAN\viewer.exe" --scene "%SCENE%" --gi --filter-gi-dump %SHOT% --screenshot "%OUT%verify-ref-vulkan.png" > "%OUT%verify-ref-vulkan.log" 2>&1
if errorlevel 1 ( echo [FAIL] vulkan REF viewer exited nonzero & set FAIL=1 ) else ( echo [OK] vulkan REF exit 0 )
findstr /C:"deviceErrors=0" "%OUT%verify-ref-vulkan.log" <nul >nul
if errorlevel 1 ( echo [FAIL] vulkan REF device errors & set FAIL=1 ) else ( echo [OK] vulkan REF deviceErrors=0 )

echo [shot] vulkan OFF  temporal plus sync, no spatial
"%ROOT%\build\VULKAN\viewer.exe" --scene "%SCENE%" --gi --city-filter --filter-sync --filter-gi-dump %SHOT% --screenshot "%OUT%verify-off-vulkan.png" > "%OUT%verify-off-vulkan.log" 2>&1
if errorlevel 1 ( echo [FAIL] vulkan OFF viewer exited nonzero & set FAIL=1 ) else ( echo [OK] vulkan OFF exit 0 )
findstr /C:"deviceErrors=0" "%OUT%verify-off-vulkan.log" <nul >nul
if errorlevel 1 ( echo [FAIL] vulkan OFF device errors & set FAIL=1 ) else ( echo [OK] vulkan OFF deviceErrors=0 )

echo [shot] vulkan ON   temporal plus sync plus spatial
"%ROOT%\build\VULKAN\viewer.exe" --scene "%SCENE%" --gi --city-filter --filter-sync --spatial --filter-gi-dump %SHOT% --screenshot "%OUT%verify-on-vulkan.png" > "%OUT%verify-on-vulkan.log" 2>&1
if errorlevel 1 ( echo [FAIL] vulkan ON viewer exited nonzero & set FAIL=1 ) else ( echo [OK] vulkan ON exit 0 )
findstr /C:"deviceErrors=0" "%OUT%verify-on-vulkan.log" <nul >nul
if errorlevel 1 ( echo [FAIL] vulkan ON device errors & set FAIL=1 ) else ( echo [OK] vulkan ON deviceErrors=0 )

echo [check] vulkan ON vs OFF vs REF
python "%ROOT%\tools\check-s12-spatial.py" onoffref "%OUT%verify-ref-vulkan.png" "%OUT%verify-off-vulkan.png" "%OUT%verify-on-vulkan.png" %HFR% %MAER% %MINDIFF%
if errorlevel 1 ( echo [FAIL] vulkan onoffref & set FAIL=1 ) else ( echo [OK] vulkan onoffref )

rem ---- negative control + tool selftest ----
echo [check] negative control - OFF used as ON must be rejected
python "%ROOT%\tools\check-s12-spatial.py" onoffref "%OUT%verify-ref-dx12.png" "%OUT%verify-off-dx12.png" "%OUT%verify-off-dx12.png" %HFR% %MAER% %MINDIFF% > "%OUT%verify-negative.log" 2>&1
if errorlevel 1 ( echo [OK] negative control rejected ) else ( echo [FAIL] negative control passed by mistake & set FAIL=1 )

echo [check] tool selftest
python "%ROOT%\tools\check-s12-spatial.py" selftest
if errorlevel 1 ( echo [FAIL] tool selftest & set FAIL=1 ) else ( echo [OK] tool selftest )

if %FAIL%==0 ( echo [ALL GREEN] giv-m2b verify ) else ( echo [FAIL] giv-m2b verify )
exit /b %FAIL%
