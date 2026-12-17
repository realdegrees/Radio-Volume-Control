@echo off
REM Builds RadioVolumeControl.dll - the mod, as a Vodka native mod.
REM Run from an "x64 Native Tools Command Prompt for VS 2022".
REM
REM Set IMGUI_DIR to your Dear ImGui checkout, or edit the default below.

if "%IMGUI_DIR%"=="" set IMGUI_DIR=%USERPROFILE%\Documents\imgui

if not "%VSCMD_ARG_TGT_ARCH%"=="x64" (
    echo ERROR: this prompt builds %VSCMD_ARG_TGT_ARCH%, not x64.
    echo Open "x64 Native Tools Command Prompt for VS 2022" instead.
    exit /b 1
)

if not exist "%IMGUI_DIR%\imgui.cpp" (
    echo ERROR: Dear ImGui not found at %IMGUI_DIR%
    echo Set IMGUI_DIR to your imgui checkout.
    exit /b 1
)

if not exist build mkdir build

cl /nologo /LD /O2 /EHa /DNOMINMAX /D_CRT_SECURE_NO_WARNINGS ^
   /I"%IMGUI_DIR%" /I"%IMGUI_DIR%\backends" /I"third_party\minhook\include" /I"src" ^
   src\dllmain.cpp src\overlay_d3d12.cpp ^
   "%IMGUI_DIR%\imgui.cpp" "%IMGUI_DIR%\imgui_draw.cpp" "%IMGUI_DIR%\imgui_tables.cpp" "%IMGUI_DIR%\imgui_widgets.cpp" ^
   "%IMGUI_DIR%\backends\imgui_impl_win32.cpp" "%IMGUI_DIR%\backends\imgui_impl_dx12.cpp" ^
   third_party\minhook\src\hook.c third_party\minhook\src\buffer.c ^
   third_party\minhook\src\trampoline.c third_party\minhook\src\hde\hde64.c ^
   /Fe:build\RadioVolumeControl.dll /Fo:build\ ^
   /link user32.lib d3d12.lib dxgi.lib d3dcompiler.lib setupapi.lib hid.lib

if errorlevel 1 (
    echo.
    echo BUILD FAILED
    exit /b 1
)

echo.
echo OK - build\RadioVolumeControl.dll
echo Copy it, the two .ttf files and radio_style.ini into the mods folder beside vodka.exe.
