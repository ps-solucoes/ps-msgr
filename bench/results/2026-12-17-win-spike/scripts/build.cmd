@echo off
rem SPDX-License-Identifier: Apache-2.0
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul
cd /d %~dp0
cl /nologo /W4 /O2 /std:c11 spike.c
