@echo off
rem liberoxs: one long mixed run in the terminal (soak.sh). Each pass says what went wrong, if anything.
rem   soak.cmd PASSES THREADS
set bad=0
for /L %%i in (1,1,%1) do call :pass %%i %2
echo SOAK end bad %bad%
exit /b 0
:pass
M:\threads.exe %2 %2 200 > %SystemDrive%\soak.txt
find "wrong results: 0" %SystemDrive%\soak.txt > nul || call :oops %1 threads
for %%a in (aarch64 x86_64 i686) do call :hello %1 %%a
M:\checks-x64.exe > %SystemDrive%\soak2.txt || call :oops %1 checks-x64
M:\checks-x86.exe > %SystemDrive%\soak3.txt || call :oops %1 checks-x86
copy /y M:\threads.exe %SystemDrive%\soak.bin > nul || call :oops %1 copy
fc /b M:\threads.exe %SystemDrive%\soak.bin > nul || call :oops %1 compare
del %SystemDrive%\soak.bin
dir /s %SystemDrive%\Windows\inf > nul || call :oops %1 dir
echo SOAK pass %1 bad %bad%
exit /b 0
:hello
rem these end with 42
M:\hello-%2.exe > nul
if not %errorlevel%==42 call :oops %1 hello-%2
exit /b 0
:oops
set /a bad+=1
echo SOAK WRONG in pass %1: %2
exit /b 0
