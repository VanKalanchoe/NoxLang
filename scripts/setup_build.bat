@echo off
setlocal EnableExtensions

for %%I in ("%~dp0..") do set "ROOT_DIR=%%~fI"
set "BUILD_DIR=%ROOT_DIR%\build"

:: Options (pass as first argument):
::   (default)  Visual Studio 18 2026 + ClangCL
::   --msvc     Visual Studio 18 2026 + MSVC
::   --ninja    Ninja generator (uses default C++23 compiler on PATH, e.g. g++/clang++)
:: Any additional arguments are forwarded directly to CMake (e.g. -DNOX_BUILD_TESTS=OFF).
set "MODE=vs-clangcl"
if /i "%~1"=="--msvc" (
    set "MODE=vs-msvc"
    shift
) else if /i "%~1"=="--ninja" (
    set "MODE=ninja"
    shift
)

set "EXTRA_ARGS="
:collect_args
if "%~1"=="" goto :args_done
set "EXTRA_ARGS=%EXTRA_ARGS% %1"
shift
goto :collect_args
:args_done

if /i "%MODE%"=="ninja" (
    echo Configuring NoxLang with Ninja...
    cmake -S "%ROOT_DIR%" -B "%BUILD_DIR%" -G "Ninja" %EXTRA_ARGS%
) else if /i "%MODE%"=="vs-msvc" (
    echo Configuring NoxLang with Visual Studio 18 2026 + MSVC...
    cmake -S "%ROOT_DIR%" -B "%BUILD_DIR%" -G "Visual Studio 18 2026" -A x64 %EXTRA_ARGS%
) else (
    echo Configuring NoxLang with Visual Studio 18 2026 + ClangCL...
    cmake -S "%ROOT_DIR%" -B "%BUILD_DIR%" -G "Visual Studio 18 2026" -T ClangCL -A x64 %EXTRA_ARGS%
)

if errorlevel 1 (
    echo.
    echo CMake configuration failed. Make sure you ran scripts\install_dependencies.bat first.
    if /i not "%NRI_NO_PAUSE%"=="1" if /i not "%NOXLANG_NO_PAUSE%"=="1" pause
    exit /b 1
)

echo.
if /i "%MODE%"=="ninja" (
    echo Build configured in: "%BUILD_DIR%"
    echo Build with: cmake --build "%BUILD_DIR%"
    echo Test with:  ctest --test-dir "%BUILD_DIR%" --output-on-failure
) else (
    echo Solution generated: "%BUILD_DIR%\NoxLang.slnx"
    echo Open it in JetBrains Rider or Visual Studio 2026 to build and run.
)
if /i not "%NRI_NO_PAUSE%"=="1" if /i not "%NOXLANG_NO_PAUSE%"=="1" pause
exit /b 0
