@echo off
setlocal EnableExtensions

for %%I in ("%~dp0..") do set "ROOT_DIR=%%~fI"
set "VSIX_OUT=%ROOT_DIR%\build\noxlang-0.2.0.vsix"
set "OLD_COPY=%USERPROFILE%\.vscode\extensions\noxiouse.noxlang-0.1.0"

echo ============================================================================
echo Packaging and Installing NoxLang VS Code Extension (.vsix v0.2.0)
echo ============================================================================

:: Locate built noxlang.exe (prefer fresh Release build, then Ninja / VS builds)
set "NOXLANG_EXE="
if exist "%ROOT_DIR%\build-release\noxlang.exe" (
    set "NOXLANG_EXE=%ROOT_DIR%\build-release\noxlang.exe"
) else if exist "%ROOT_DIR%\build\noxlang.exe" (
    set "NOXLANG_EXE=%ROOT_DIR%\build\noxlang.exe"
) else if exist "%ROOT_DIR%\build\Release\noxlang.exe" (
    set "NOXLANG_EXE=%ROOT_DIR%\build\Release\noxlang.exe"
) else if exist "%ROOT_DIR%\build\Debug\noxlang.exe" (
    set "NOXLANG_EXE=%ROOT_DIR%\build\Debug\noxlang.exe"
) else (
    set "NOXLANG_EXE=%ROOT_DIR%\build-release\noxlang.exe"
    echo NOTE: "%NOXLANG_EXE%" does not exist yet. Build NoxLang so the live LSP/DAP can start!
)

:: Clean up any previous manual folder copy so VS Code registers cleanly via VSIX
if exist "%OLD_COPY%" rmdir /s /q "%OLD_COPY%"

:: Package a proper VSIX archive (zero npm / vsce required)
powershell -NoProfile -ExecutionPolicy Bypass -File "%ROOT_DIR%\scripts\package_vscode_vsix.ps1" -RootDir "%ROOT_DIR%" -OutputVsix "%VSIX_OUT%" -NoxlangExe "%NOXLANG_EXE%"
if errorlevel 1 (
    echo ERROR: Failed to package VSIX.
    goto :fail
)

:: Install officially through VS Code CLI (also check Antigravity/Cursor if present)
set "INSTALLED_ANY=0"

where code >nul 2>nul
if not errorlevel 1 (
    echo Installing into VS Code...
    call code --install-extension "%VSIX_OUT%" --force
    if not errorlevel 1 set "INSTALLED_ANY=1"
)

where agy >nul 2>nul
if not errorlevel 1 (
    echo Installing into Antigravity IDE...
    call agy --install-extension "%VSIX_OUT%" --force
    if not errorlevel 1 set "INSTALLED_ANY=1"
)

where cursor >nul 2>nul
if not errorlevel 1 (
    echo Installing into Cursor...
    call cursor --install-extension "%VSIX_OUT%" --force
    if not errorlevel 1 set "INSTALLED_ANY=1"
)

if "%INSTALLED_ANY%"=="0" (
    echo.
    echo WARNING: Could not find `code`, `agy`, or `cursor` CLI on PATH.
    echo You can still install manually in VS Code:
    echo   Extensions panel -^> "..." menu -^> "Install from VSIX..." -^> select:
    echo     %VSIX_OUT%
)

echo.
echo Done! Compiler / LSP path embedded automatically:
echo   %NOXLANG_EXE%
echo.
echo Next step: Reload VS Code (Ctrl+Shift+P -^> "Developer: Reload Window")
echo and open any .noxl file!
if /i not "%NRI_NO_PAUSE%"=="1" if /i not "%NOXLANG_NO_PAUSE%"=="1" pause
exit /b 0

:fail
echo.
echo VS Code extension installation failed.
if /i not "%NRI_NO_PAUSE%"=="1" if /i not "%NOXLANG_NO_PAUSE%"=="1" pause
exit /b 1
