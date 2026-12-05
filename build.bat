@echo off
setlocal
where cl >nul 2>nul
if errorlevel 1 (
  echo MSVC compiler not found.
  echo Open "x64 Native Tools Command Prompt for VS 2022" and run build.bat again.
  exit /b 1
)
cl /nologo /O2 /MT /EHsc /std:c++17 /Fe:gba.exe gba.cpp /link /SUBSYSTEM:WINDOWS user32.lib gdi32.lib winmm.lib comdlg32.lib shell32.lib
if errorlevel 1 exit /b %errorlevel%
echo.
echo Build complete: gba.exe
