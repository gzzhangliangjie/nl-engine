@echo off
rem M-T5 signal-gear gate: three beads + stop line + phase HUD (viewer --signal-hud).
rem Runs selftest / top+street renders both backends (with --hud --signal-hud) /
rem determinism fc /b. Anchors = findstr. Scene = t3-traffic-city (shared fixture).
setlocal
set "ROOT=%~dp0..\.."
set "EXE=%ROOT%\build\DX12\viewer.exe"
set "TOOL=%ROOT%\build\DX12\traffic-tools.exe"
set "CITY=%ROOT%\example\t3-traffic-city"
set "OUT=%~dp0"

echo [seg1] traffic-tools selftest (M-T5 role/nodePhase segments included, 5278)
"%TOOL%" selftest > "%OUT%selftest.log" 2>&1
findstr /c:"traffic selftest: PASS (5278 asserts)" "%OUT%selftest.log" >nul || (
    echo [ERROR] traffic selftest not PASS 5278
    exit /b 1
)

echo [seg2] viewer top-down renders (signal gear + phase HUD, both backends)
"%EXE%" --traffic-city "%CITY%." --traffic-steps 75 --hud --signal-hud --screenshot "%OUT%t5-top.png" --frames 8 --size 960x540 --yaw 0 --pitch -89 --dist 48 > "%OUT%t5-top-DX12.log" 2>&1
findstr /c:"traffic-city: 42 cars registered" "%OUT%t5-top-DX12.log" >nul || ( echo [ERROR] register anchor missing DX12 & exit /b 1 )
findstr /c:"| signal posts=168 | beads=504 | stop lines=168" "%OUT%t5-top-DX12.log" >nul || ( echo [ERROR] signal gear anchor missing DX12 & exit /b 1 )
findstr /c:"traffic-city: frame=" "%OUT%t5-top-DX12.log" >nul || ( echo [ERROR] odometer anchor missing DX12 & exit /b 1 )
findstr /c:"screenshot written" "%OUT%t5-top-DX12.log" >nul || ( echo [ERROR] top DX12 shot missing & exit /b 1 )
"%ROOT%\build\VULKAN\viewer.exe" --traffic-city "%CITY%." --traffic-steps 75 --hud --signal-hud --screenshot "%OUT%t5-top-VULKAN.png" --frames 8 --size 960x540 --yaw 0 --pitch -89 --dist 48 > "%OUT%t5-top-VULKAN.log" 2>&1
findstr /c:"| signal posts=168 | beads=504 | stop lines=168" "%OUT%t5-top-VULKAN.log" >nul || ( echo [ERROR] signal gear anchor missing VULKAN & exit /b 1 )
findstr /c:"screenshot written" "%OUT%t5-top-VULKAN.log" >nul || ( echo [ERROR] top VULKAN shot missing & exit /b 1 )

echo [seg3] viewer street renders (bead close-up, both backends)
"%EXE%" --traffic-city "%CITY%." --traffic-steps 75 --hud --signal-hud --screenshot "%OUT%t5-street.png" --frames 8 --size 960x540 --yaw 28 --pitch -10 --dist 30 > "%OUT%t5-street-DX12.log" 2>&1
findstr /c:"screenshot written" "%OUT%t5-street-DX12.log" >nul || ( echo [ERROR] street DX12 shot missing & exit /b 1 )
"%ROOT%\build\VULKAN\viewer.exe" --traffic-city "%CITY%." --traffic-steps 75 --hud --signal-hud --screenshot "%OUT%t5-street-VULKAN.png" --frames 8 --size 960x540 --yaw 28 --pitch -10 --dist 30 > "%OUT%t5-street-VULKAN.log" 2>&1
findstr /c:"screenshot written" "%OUT%t5-street-VULKAN.log" >nul || ( echo [ERROR] street VULKAN shot missing & exit /b 1 )

echo [seg4] determinism: same args twice (with --hud --signal-hud), PNG byte-identical
"%EXE%" --traffic-city "%CITY%." --traffic-steps 75 --hud --signal-hud --screenshot "%OUT%t5-det-a.png" --frames 8 --size 960x540 --yaw 0 --pitch -89 --dist 48 > "%OUT%t5-det-a.log" 2>&1
"%EXE%" --traffic-city "%CITY%." --traffic-steps 75 --hud --signal-hud --screenshot "%OUT%t5-det-b.png" --frames 8 --size 960x540 --yaw 0 --pitch -89 --dist 48 > "%OUT%t5-det-b.log" 2>&1
fc /b >nul "%OUT%t5-det-a.png" "%OUT%t5-det-b.png" || ( echo [ERROR] signal-hud PNG not deterministic & exit /b 1 )

del "%OUT%t5-det-a.png" "%OUT%t5-det-b.png" 2>nul
echo t5-signal-gear ALL GREEN
endlocal
