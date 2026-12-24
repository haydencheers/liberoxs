@echo off
rem liberoxs: one long mixed run in the terminal (soak.py, which ends it). Each pass says what went wrong, if anything.
rem   soak.cmd THREADS
set bad=0
for /L %%i in (1,1,1000000) do call :pass %%i %1
exit /b 0
:pass
M:\threads.exe %2 200 > %SystemDrive%\soak.txt
find "wrong results: 0" %SystemDrive%\soak.txt > nul || call :oops %1 threads %SystemDrive%\soak.txt
for %%a in (aarch64 x86_64 i686) do call :programs %1 %%a
for %%a in (x86_64 i686) do call :run %1 jit-%%a.exe 10
M:\checks-x86_64.exe > %SystemDrive%\soak.txt 2>&1 || call :oops %1 checks-x86_64 %SystemDrive%\soak.txt
M:\checks-i686.exe > %SystemDrive%\soak.txt 2>&1 || call :oops %1 checks-i686 %SystemDrive%\soak.txt
copy /y M:\threads.exe %SystemDrive%\soak.bin > nul || call :oops %1 copy
fc /b M:\threads.exe %SystemDrive%\soak.bin > nul || call :oops %1 compare
del %SystemDrive%\soak.bin
dir /s %SystemDrive%\Windows\inf > nul || call :oops %1 dir
echo SOAK pass %1 bad %bad%
exit /b 0
:programs
rem hello ends with 42
M:\hello-%2.exe > nul
if not %errorlevel%==42 call :oops %1 hello-%2
call :run %1 alert-%2.exe 10
exit /b 0
:run
M:\%2 %3 > %SystemDrive%\soak.txt 2>&1 || call :oops %1 %2 %SystemDrive%\soak.txt
exit /b 0
:oops
set code=%errorlevel%
set /a bad+=1
echo SOAK WRONG in pass %1: %2 (code %code%)
if not "%3"=="" type %3
exit /b 0
