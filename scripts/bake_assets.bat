@echo off
setlocal
set "ROOT=%~dp0.."
pushd "%ROOT%" || exit /b 1

set "BAKER=build\out\Windows_64_Debug\AssetBakeTool.exe"
if not exist "%BAKER%" (
    echo AssetBakeTool not found. Build it with: cmake --build build --config Debug --target AssetBakeTool
    popd
    exit /b 1
)

"%BAKER%" --mount asset_mount.toml %*
set "RESULT=%ERRORLEVEL%"
popd
exit /b %RESULT%
