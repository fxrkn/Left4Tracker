@echo off
rem Called by build.bat: build-files.bat <VS folder> <output folder> <obj folder>
setlocal
set "VS=%~1"
set "OUT=%~2"
set "OBJ=%~3"
set "SRC=%~dp0..\.."
if not exist "%OBJ%" mkdir "%OBJ%"
cmd /c ""%VS%\VC\Auxiliary\Build\vcvars64.bat" >nul 2>&1 && cl /nologo /O1 /EHsc /std:c++17 /utf-8 /MT /W3 /DUNICODE /D_UNICODE /DNOMINMAX /DWIN32_LEAN_AND_MEAN /I"%SRC%" /I"%SRC%\..\third_party\json" /Fo"%OBJ%\\" /Fe"%OUT%\l4d2-addons.exe" "%~dp0l4d2-addons.cpp" "%SRC%\vpk.cpp" "%SRC%\util.cpp" "%SRC%\i18n.cpp" advapi32.lib user32.lib shell32.lib" || exit /b 1
