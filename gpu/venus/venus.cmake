# SPDX-License-Identifier: GPL-3.0-or-later
# Mesa's Venus as a Vulkan driver for Windows programs (docs/gpu.md). Read by LiberNT's Mesa through
# CMAKE_PROJECT_MesaLiberNT_INCLUDE (tools/gpu.sh), so that its tree stays as it is: the targets are added at its end.
set(LIBEROXS_GPU "${CMAKE_CURRENT_LIST_DIR}")

# one of Mesa's files with some of its text replaced, as a copy in the build folder; it must be there as expected
function(liberoxs_changed _var _file) # then pairs: the text, what it becomes
    file(READ "${PROJECT_SOURCE_DIR}/${_file}" _text)
    set(_pairs ${ARGN})
    while(_pairs)
        list(POP_FRONT _pairs _from _to)
        string(FIND "${_text}" "${_from}" _at)
        if(_at EQUAL -1)
            message(FATAL_ERROR "${_file} no longer has \"${_from}\": see gpu/venus/venus.cmake")
        endif()
        string(REPLACE "${_from}" "${_to}" _text "${_text}")
    endwhile()
    get_filename_component(_name "${_file}" NAME)
    file(CONFIGURE OUTPUT "${PROJECT_BINARY_DIR}/liberoxs/${_name}" CONTENT "@_text@" @ONLY)
    set(${_var} "${PROJECT_BINARY_DIR}/liberoxs/${_name}" PARENT_SCOPE)
endfunction()

function(liberoxs_venus)
    set(_vn "${PROJECT_SOURCE_DIR}/src/virtio/vulkan")
    set(_out "${PROJECT_BINARY_DIR}/src/virtio/vulkan")
    set(_gen "${PROJECT_SOURCE_DIR}/src/vulkan/util")
    set(_xml "${PROJECT_SOURCE_DIR}/src/vulkan/registry/vk.xml")
    file(MAKE_DIRECTORY "${_out}")
    add_custom_command(OUTPUT "${_out}/vn_entrypoints.h" "${_out}/vn_entrypoints.c"
        COMMAND "${Python3_EXECUTABLE}" "${_gen}/vk_entrypoints_gen.py" --xml "${_xml}" --proto --weak
            --out-h "${_out}/vn_entrypoints.h" --out-c "${_out}/vn_entrypoints.c" --prefix vn --beta false
        DEPENDS "${_gen}/vk_entrypoints_gen.py" "${_xml}" VERBATIM)
    add_custom_command(OUTPUT "${_out}/vn_drirc.c" "${_out}/vn_drirc.h"
        COMMAND "${Python3_EXECUTABLE}" "${_vn}/vn_drirc_gen.py" --import-path "${PROJECT_SOURCE_DIR}/src/util"
            --drirc-src "${_out}/vn_drirc.c" --drirc-hdr "${_out}/vn_drirc.h" --validate "${_vn}/00-venus-defaults.conf"
        DEPENDS "${_vn}/vn_drirc_gen.py" "${_vn}/00-venus-defaults.conf" VERBATIM)
    add_custom_target(venus_generated DEPENDS "${_out}/vn_entrypoints.h" "${_out}/vn_drirc.h")

    # the runtime's files are those that Mesa's PowerVR driver takes, without its DRM ones
    file(STRINGS "${PROJECT_SOURCE_DIR}/cmake/ImaginationTargets.cmake" _lines REGEX "vulkan/(runtime|wsi)/[^ ]*\\.(c|cpp)\"")
    set(_runtime)
    foreach(_line IN LISTS _lines)
        string(REGEX MATCH "\"(.*)\"" _ "${_line}")
        string(CONFIGURE "${CMAKE_MATCH_1}" _file)
        if(NOT _file MATCHES "drm_syncobj")
            list(APPEND _runtime "${_file}")
        endif()
    endforeach()
    list(REMOVE_DUPLICATES _runtime)
    # A window of no height (wined3d has a hidden one) is one row, as minImageExtent says anyway: a picture
    # without a size cannot be made, and Zink makes what the window's size says
    liberoxs_changed(_win32 src/vulkan/wsi/wsi_common_win32.cpp
        "(uint32_t)win_rect.right - (uint32_t)win_rect.left," "MAX2((uint32_t)win_rect.right - (uint32_t)win_rect.left, 1u),"
        "(uint32_t)win_rect.bottom - (uint32_t)win_rect.top\n" "MAX2((uint32_t)win_rect.bottom - (uint32_t)win_rect.top, 1u)\n"
        # two pictures at least: OpenGL drawing on the front of a window holds one while it asks for the next
        "wsi_vk_kmt_ready() ? 3 : 1" "wsi_vk_kmt_ready() ? 3 : 2"
        "      caps->surfaceCapabilities.minImageCount = 1" "      caps->surfaceCapabilities.minImageCount = 2"
        # say when the window has another size than its pictures
        "static VkResult\nwsi_win32_acquire_next_image(" "static VkResult\nwsi_win32_acquire_any_image("
        "static VkResult\nwsi_win32_queue_present_dxgi(" "#include \"${LIBEROXS_GPU}/include/lxwinsize.h\"\n\nstatic VkResult\nwsi_win32_queue_present_dxgi("
        "StretchBlt(chain->chain_dc," "lx_window_blt(chain->wnd,"
        # no red-first pictures for windows: they reach the window by a copy that takes them for blue-first
        "   { VK_FORMAT_R8G8B8A8_UNORM },\n" "")
    string(REGEX REPLACE "[^;]*wsi_common_win32\\.cpp" "${_win32}" _runtime "${_runtime}")

    file(GLOB _files "${_vn}/vn_*.c")
    list(FILTER _files EXCLUDE REGEX "vn_(android|renderer_vtest|renderer_virtgpu|renderer_sim_syncobj|instance)\\.c$")
    # Venus is not meant for Windows' own windows
    liberoxs_changed(_instance src/virtio/vulkan/vn_instance.c
        ".KHR_surface = true," ".KHR_surface = true, .KHR_win32_surface = true,")
    list(APPEND _files "${_instance}")
    # Pictures are shown by the thread that asks: handed to Venus' own thread for it, a window's second picture
    # could wait without end (the wgl_render test)
    liberoxs_changed(_present src/virtio/vulkan/vn_wsi.c "!VN_PERF(NO_ASYNC_PRESENT)" "false")
    list(FILTER _files EXCLUDE REGEX "/vulkan/vn_wsi\\.c$")
    list(APPEND _files "${_present}")

    set(_dx "${PROJECT_BINARY_DIR}/liberoxs-dx/include")
    file(WRITE "${_dx}/directx/d3d12.h" "#pragma once\n#include <d3d12.h>\n")
    file(WRITE "${_dx}/dxguids/dxguids.h" "#pragma once\n")
    foreach(_t venus_runtime vulkan_liberoxs)
        if(_t STREQUAL venus_runtime)
            add_library(${_t} STATIC EXCLUDE_FROM_ALL ${_runtime})
        else()
            add_library(${_t} SHARED EXCLUDE_FROM_ALL ${_files} "${LIBEROXS_GPU}/vn_renderer_liberoxs.c"
                "${_out}/vn_entrypoints.c" "${_out}/vn_drirc.c" "${MESA_VULKAN_DEF}")
        endif()
        mesa_zink_target_defaults(${_t})
        add_dependencies(${_t} venus_generated)
        target_include_directories(${_t} PRIVATE "${LIBEROXS_GPU}/include" "${_out}" "${_vn}" "${PROJECT_SOURCE_DIR}/src/virtio"
            "${PROJECT_SOURCE_DIR}/src/virtio/venus-protocol" "${PROJECT_BINARY_DIR}/src/vulkan/runtime" "${PROJECT_SOURCE_DIR}/src/vulkan/runtime"
            "${PROJECT_SOURCE_DIR}/include/winddk" "${LIBEROXS_GPU}/../../overlay/libernt/sdk/include/libernt")
        target_include_directories(${_t} PRIVATE "${PROJECT_SOURCE_DIR}/src/vulkan/wsi")
        target_include_directories(${_t} SYSTEM PRIVATE "${_dx}")
        target_compile_definitions(${_t} PRIVATE VN_USE_WSI_PLATFORM MESA_VK_LOG=0)
        target_compile_options(${_t} PRIVATE "$<$<COMPILE_LANGUAGE:C>:-Wno-override-init>" "$<$<COMPILE_LANGUAGE:C>:-Wno-initializer-overrides>")
    endforeach()
    target_compile_options(vulkan_liberoxs PRIVATE "SHELL:-include ${LIBEROXS_GPU}/include/lx_compat.h")
    # windows' pictures the ordinary Windows way: LiberNT's own is for its software renderers
    set_source_files_properties("${_win32}" PROPERTIES COMPILE_OPTIONS "-U__LIBERNT__")
    target_link_libraries(vulkan_liberoxs PRIVATE "-Wl,--whole-archive" venus_runtime "-Wl,--no-whole-archive"
        vulkan_util vtn nir compiler xmlconfig mesa_util mesa_util_simd blake3 mesa_util_c11
        "-static-libgcc" "-static-libstdc++" "-static" "-pthread" "-Wl,--gc-sections" "-Wl,-O1"
        "-lgdi32" "-luser32" "-ladvapi32" "-lole32" "-lshell32" "-luuid" "-lsynchronization")
    set_target_properties(vulkan_liberoxs PROPERTIES PREFIX "" LINKER_LANGUAGE CXX RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}")

    # OpenGL (mesa_gallium.dll) takes Zink, on that driver, only where a display adapter with a
    # driver of its own is; ours has none. Without a GPU Zink does not start, and it is Softpipe.
    # And software drawing goes to the window itself: our display has no surfaces that the compositor could share.
    liberoxs_changed(_wgl src/gallium/targets/wgl/wgl.c
        "!wgl_has_hardware_backend_adapter(false) || !wgl_hardware_adapter_owns_display(hDC)" "0"
        "strcmp(created_driver_name ? created_driver_name : \"\", \"softpipe\") == 0 ||" " ")
    get_target_property(_sources mesa_gallium SOURCES)
    list(FILTER _sources EXCLUDE REGEX "/targets/wgl/wgl\\.c$")
    set_target_properties(mesa_gallium PROPERTIES SOURCES "${_sources};${_wgl}"
        RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}")
    # With Zink, no window format that keeps a copy of the shown picture (PFD_SWAP_COPY): the copy back is
    # from the window just shown, where Zink ends the program or waits for ever. wined3d takes such a format
    # when there is one; without, it does its partial pictures another way.
    liberoxs_changed(_formats src/gallium/frontends/wgl/stw_pixelformat.c
        "pfi->pfd.dwFlags |= flags" "pfi->pfd.dwFlags |= stw_dev->zink && (flags & PFD_SWAP_COPY) ? (flags & ~PFD_SWAP_COPY) | PFD_SWAP_EXCHANGE : flags")
    # A hidden window is shown its pictures too: Zink has taken one of the window's few to draw in, and has it
    # back only by showing it. Skipped, the second or third picture was waited for without end.
    liberoxs_changed(_framebuffer src/gallium/frontends/wgl/stw_framebuffer.c
        "if (hwnd && !IsWindowVisible(hwnd))" "if (hwnd && !IsWindowVisible(hwnd) && !stw_dev->zink)")
    get_target_property(_wglsources wgl SOURCES)
    list(FILTER _wglsources EXCLUDE REGEX "/stw_(pixelformat|framebuffer)\\.c$")
    set_target_properties(wgl PROPERTIES SOURCES "${_wglsources};${_formats};${_framebuffer}")
    # OpenGL's squares, by a geometry shader where the Mac's driver has those: a square of one colour takes its last corner's,
    # but the driver always takes the first corner of a geometry shader's triangles. So the last corner goes first.
    # (LiberNT's test opengl32 wgl_flat_shading; a program's own geometry shaders with "flat" outputs are not helped.)
    liberoxs_changed(_zinkcompiler src/gallium/drivers/zink/zink_compiler.c
        "int mapping_last[] = {0, 1, 3, 1, 2, 3};" "int mapping_last[] = {3, 0, 1, 3, 1, 2};")
    get_target_property(_zinksources zink SOURCES)
    list(FILTER _zinksources EXCLUDE REGEX "/zink_compiler\\.c$")
    set_target_properties(zink PROPERTIES SOURCES "${_zinksources};${_zinkcompiler}")
    target_include_directories(zink PRIVATE "${PROJECT_SOURCE_DIR}/src/gallium/drivers/zink")
    # LiberNT's build tells only the last step about Zink; without this no window is ever a swap chain
    target_compile_definitions(wgl PRIVATE GALLIUM_ZINK VK_USE_PLATFORM_WIN32_KHR)
    target_include_directories(mesa_gallium PRIVATE "${PROJECT_SOURCE_DIR}/src/gallium/targets/wgl")
    set_source_files_properties("${_wgl}" PROPERTIES COMPILE_OPTIONS
        "-UGALLIUM_VC4;-idirafter;${LIBEROXS_GPU}/../../libernt/sdk/include/ddk;-idirafter;${LIBEROXS_GPU}/../../libernt/sdk/include/wine/ddk;-idirafter;${LIBEROXS_GPU}/../../libernt/sdk/include/psdk")
endfunction()
cmake_language(DEFER CALL liberoxs_venus)
