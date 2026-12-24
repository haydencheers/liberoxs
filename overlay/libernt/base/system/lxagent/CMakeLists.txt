# liberoxs: lxagent.exe, the Mac's clipboard and window for Windows (liberoxs host/kagent.c)

add_executable(lxagent lxagent.c)
set_module_type(lxagent win32gui UNICODE)
target_link_libraries(lxagent uuid)
add_importlibs(lxagent shlwapi version win32u user32 gdi32 shell32 ole32 advapi32 msvcrt kernel32 ntdll)
add_cd_file(TARGET lxagent DESTINATION reactos/system32 FOR all)
