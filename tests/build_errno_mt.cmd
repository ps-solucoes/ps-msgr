@echo off
rem Builds test_errno_win32_mt.exe with MSVC /MT (tests/CMakeLists.txt). Every
rem path comes in the environment: cmd reads this file in the console's code
rem page, but expands variables as UTF-16.
call "%PSMSGR_VCVARS%" >nul || exit /b 1
cl /nologo /std:c11 /W4 /WX /MT /DPSMSGR_TEST_STATIC_CRT /I"%PSMSGR_INCLUDE%" /Fo"%PSMSGR_OUT%\test_errno_win32.obj" /Fe"%PSMSGR_OUT%\test_errno_win32_mt.exe" "%PSMSGR_SRC%" /link "%PSMSGR_IMPLIB%"
