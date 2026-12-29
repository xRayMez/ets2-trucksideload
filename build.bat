@echo off
cd /d "%~dp0"
cl /nologo /LD /std:c++17 /EHsc /O2 /MT texmount.cpp minhook\src\*.c minhook\src\hde\*.c d3d11.lib user32.lib /link /DEF:texmount.def /OUT:texmount.dll
