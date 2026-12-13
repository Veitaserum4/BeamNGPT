@echo off
rem Configures (first run) and builds _work/build with Visual Studio's clang-cl.
rem   scripts\build.cmd [extra meson setup args]
setlocal
call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
set "PATH=C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Tools\Llvm\x64\bin;%PATH%"
set CC=clang-cl
set CXX=clang-cl
cd /d "%~dp0.."
if not exist _work\build\build.ninja (
  meson setup _work\build --backend=ninja -Dopenremix_include=%USERPROFILE%/Desktop/UnityRTX/OpenRemix/public/include %* || exit /b 1
)
meson compile -C _work\build || exit /b 1
