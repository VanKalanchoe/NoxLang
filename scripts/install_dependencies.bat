@echo off
setlocal EnableExtensions

for %%I in ("%~dp0..") do set "ROOT_DIR=%%~fI"
set "VENDORS_DIR=%ROOT_DIR%\vendors"

if not exist "%VENDORS_DIR%" mkdir "%VENDORS_DIR%"

echo ============================================================================
echo Installing NoxLang dependencies into:
echo   %VENDORS_DIR%
echo ============================================================================

:: ----------------------------------------------------------------------------
:: 1. Catch2 (v3.7.1 unit test framework)
:: ----------------------------------------------------------------------------
set "CATCH2_VERSION=v3.7.1"
set "CATCH2_DIR=%VENDORS_DIR%\Catch2"

if not exist "%CATCH2_DIR%\CMakeLists.txt" (
    echo [1/1] Cloning Catch2 %CATCH2_VERSION% into "%CATCH2_DIR%"...
    if exist "%CATCH2_DIR%" rmdir /s /q "%CATCH2_DIR%"
    git clone --depth 1 --branch %CATCH2_VERSION% https://github.com/catchorg/Catch2.git "%CATCH2_DIR%"
    if errorlevel 1 (
        echo ERROR: Failed to clone Catch2 from https://github.com/catchorg/Catch2.git.
        goto :fail
    )
) else (
    echo [1/1] Catch2 already present in "%CATCH2_DIR%", skipping clone.
)

echo.
echo All NoxLang dependencies are ready in "%VENDORS_DIR%".
if /i not "%NRI_NO_PAUSE%"=="1" if /i not "%NOXLANG_NO_PAUSE%"=="1" pause
exit /b 0

:fail
echo.
echo Dependency installation failed.
if /i not "%NRI_NO_PAUSE%"=="1" if /i not "%NOXLANG_NO_PAUSE%"=="1" pause
exit /b 1
