@echo off
setlocal
cd /d "%~dp0"

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
set VS=
"%VSWHERE%" -latest -property installationPath > "%TEMP%\left4tracker_vs.txt"
set /p VS=<"%TEMP%\left4tracker_vs.txt"
del "%TEMP%\left4tracker_vs.txt" >nul 2>&1
if not defined VS (
    echo Visual Studio 2022 with the C++ desktop workload is needed.
    exit /b 1
)
call "%VS%\VC\Auxiliary\Build\vcvars64.bat" >nul 2>&1 || exit /b 1

rem Fresh object files: a moved or deleted source must not be linked from an old build
if exist obj rmdir /s /q obj
mkdir obj
if not exist bin mkdir bin

set IM=third_party\imgui
if not exist %IM%\imgui.cpp (
    echo Dear ImGui is missing: run  git submodule update --init
    exit /b 1
)
set CFLAGS=/nologo /MP /O2 /EHsc /std:c++17 /utf-8 /MT /W3 /DUNICODE /D_UNICODE /DNOMINMAX /DWIN32_LEAN_AND_MEAN ^
   /I%IM% /I%IM%\backends /Ithird_party\json /Ithird_party\lua /Isrc
cl %CFLAGS% /Fo"obj\\" /c ^
   src\*.cpp %IM%\imgui.cpp %IM%\imgui_draw.cpp %IM%\imgui_tables.cpp %IM%\imgui_widgets.cpp ^
   %IM%\backends\imgui_impl_win32.cpp %IM%\backends\imgui_impl_dx11.cpp third_party\bink\bink.cpp || exit /b 1

rem miniz unzips the packages the store downloads: reading only, from memory
cl /nologo /O2 /MT /W3 /DMINIZ_NO_STDIO /DMINIZ_NO_TIME /DMINIZ_NO_ARCHIVE_WRITING_APIS /Fo"obj\\" /c third_party\miniz\miniz.c || exit /b 1

rem Lua, for feature scripts. Built as C++ (/TP): a script error then unwinds the tracker's code
rem properly instead of jumping over it. Only the safe libraries are in third_party\lua (no io, os,
rem package or debug), so a script can't reach them.
mkdir obj\lua
cl /nologo /MP /O2 /EHsc /MT /W3 /wd4334 /TP /Fo"obj\\lua\\" /c third_party\lua\*.c || exit /b 1

rem Version info (src\version.h), and the app icon when assets\icon.ico exists
set RCFLAGS=
if exist assets\icon.ico set RCFLAGS=/dHAVE_ICON
rc /nologo %RCFLAGS% /fo obj\app.res src\app.rc || exit /b 1
set RES=obj\app.res

link /nologo /OUT:bin\left4tracker.exe /SUBSYSTEM:WINDOWS /ENTRY:mainCRTStartup obj\*.obj obj\lua\*.obj %RES% ^
   d3d11.lib dxgi.lib d3dcompiler.lib ws2_32.lib winhttp.lib winsqlite3.lib windowscodecs.lib bcrypt.lib ^
   ole32.lib shell32.lib user32.lib gdi32.lib advapi32.lib dwmapi.lib comdlg32.lib winmm.lib || exit /b 1

rem Themes, languages and feature packages are read from folders next to the exe
xcopy /y /q /i themes bin\themes >nul || exit /b 1
xcopy /y /q /i locales bin\locales >nul || exit /b 1
rem Only the repo's packages are refreshed: others you put in bin\features yourself stay
for /d %%F in (features\*) do (
    if exist "bin\features\%%~nxF" rmdir /s /q "bin\features\%%~nxF"
    xcopy /y /q /i /e "%%F" "bin\features\%%~nxF" >nul || exit /b 1
)

rem Programs a package runs are built from src\features\<id>\build-files.bat <VS folder> <output folder> <obj folder>
for /d %%F in (src\features\*) do (
    if exist "%%F\build-files.bat" (
        mkdir "obj\features\%%~nxF"
        call "%%F\build-files.bat" "%VS%" "bin\features\%%~nxF" "obj\features\%%~nxF" || exit /b 1
    )
)

echo.
echo Built: bin\left4tracker.exe with bin\themes, bin\locales and bin\features
