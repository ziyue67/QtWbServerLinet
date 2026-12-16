@echo off
setlocal
chcp 65001 >nul
set "QT_DIR=D:\Qt\6.5.3\mingw_64"
set "MINGW_DIR=D:\Qt\Tools\mingw1120_64"
set "PATH=%QT_DIR%\bin;%MINGW_DIR%\bin;%PATH%"

cd /d "%~dp0"
set "BUILD_DIR=build\Desktop_Qt_6_5_3_MinGW_64_bit_Release"
set "DIST_DIR=dist\QtWbServerLinet-win64"
set "ZIP_FILE=dist\QtWbServerLinet-win64.zip"

cmake -S . -B "%BUILD_DIR%" -G "MinGW Makefiles" -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH="%QT_DIR%" -DCMAKE_CXX_COMPILER="%MINGW_DIR%/bin/g++.exe" -DCMAKE_MAKE_PROGRAM="%MINGW_DIR%/bin/mingw32-make.exe"
if errorlevel 1 goto :fail

cmake --build "%BUILD_DIR%" -j 4
if errorlevel 1 goto :fail

if exist "%DIST_DIR%" rmdir /s /q "%DIST_DIR%"
cmake --install "%BUILD_DIR%" --config Release --prefix "%DIST_DIR%"
if errorlevel 1 goto :fail

if exist "%ZIP_FILE%" del /q "%ZIP_FILE%"
powershell -NoProfile -Command "Compress-Archive -Path '%DIST_DIR%\*' -DestinationPath '%ZIP_FILE%' -Force"
echo.
echo [OK] Release 打包完成：
echo   目录：%DIST_DIR%
echo   压缩包：%ZIP_FILE%
exit /b 0

:fail
echo [FAIL] 构建/打包失败，退出码 %errorlevel%
exit /b 1
