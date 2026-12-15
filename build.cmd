@echo off
setlocal
if not exist build mkdir build
cl /nologo /std:c++20 /EHsc /O2 /MD /W4 /Fo:build\m111_bridge.obj /Fe:build\m111_bridge.exe src\m111_bridge.cpp /link /SUBSYSTEM:CONSOLE
exit /b %errorlevel%

