# PROJECT:     liberoxs (LiberNT's kernel in a macOS process)
# LICENSE:     GPL-3.0-or-later (https://spdx.org/licenses/GPL-3.0-or-later)
# PURPOSE:     The liberoxs sound card: k1xaudio's Windows side over the Mac's speakers

add_library(lxaudio MODULE
    lxaudio.cpp
    ../k1xaudio/miniport.cpp
    ../k1xaudio/k1xaudio.cpp
    ../k1xaudio/stream.cpp
    ../k1xaudio/guid.cpp
    ../k1xaudio/purecall.cpp
    lxaudio.rc)

target_include_directories(lxaudio PRIVATE ../k1xaudio)
set_module_type(lxaudio kernelmodedriver)
target_link_libraries(lxaudio libcntpr ${PSEH_LIB})
add_importlibs(lxaudio ntoskrnl hal portcls)
add_cd_file(TARGET lxaudio DESTINATION reactos/system32/drivers FOR all)
add_driver_inf(lxaudio lxaudio.inf)
