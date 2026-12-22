# liberoxs: lxcon.exe, the Mac terminal as a program's console (liberoxs host/kcon.c)

add_executable(lxcon lxcon.c)
set_module_type(lxcon win32gui UNICODE)
add_importlibs(lxcon msvcrt advapi32 kernel32 ntdll)
add_cd_file(TARGET lxcon DESTINATION reactos/system32 FOR all)
