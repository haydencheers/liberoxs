# liberoxs: the Mac's GPU for programs, Vulkan and OpenGL (docs/gpu.md). The libraries are Mesa's, built by
# liberoxs' tools/gpu.sh beside this tree; an image without them has software drawing only, as before.
set(_lxgpu "${REACTOS_SOURCE_DIR}/../build/gpu")
if(EXISTS "${_lxgpu}/system32/vulkan_liberoxs.dll" AND EXISTS "${_lxgpu}/system32/mesa_gallium.dll")
    add_cd_file(FILE "${_lxgpu}/system32/vulkan_liberoxs.dll" "${_lxgpu}/system32/mesa_gallium.dll"
        "${CMAKE_CURRENT_SOURCE_DIR}/liberoxs_icd.json" DESTINATION reactos/system32 FOR all)
    # system images as far as code integrity goes, like the ones LiberNT builds (sdk/cmake/ci.cmake)
    set_property(GLOBAL APPEND PROPERTY CI_SYSTEM_FILES "${_lxgpu}/system32/vulkan_liberoxs.dll" "${_lxgpu}/system32/mesa_gallium.dll")
    if(EXISTS "${_lxgpu}/x86/vulkan_liberoxs.dll" AND EXISTS "${_lxgpu}/x86/mesa_gallium.dll")
        add_cd_file(FILE "${_lxgpu}/x86/vulkan_liberoxs.dll" "${_lxgpu}/x86/mesa_gallium.dll"
            "${CMAKE_CURRENT_SOURCE_DIR}/liberoxs_icd.json" DESTINATION reactos/SysWOW64 FOR all)
        set_property(GLOBAL APPEND PROPERTY CI_SYSTEM_FILES "${_lxgpu}/x86/vulkan_liberoxs.dll" "${_lxgpu}/x86/mesa_gallium.dll")
    endif()
    add_registry_inf(lxgpu.inf)
else()
    message(STATUS "liberoxs: no graphics drivers in ${_lxgpu} (tools/gpu.sh builds them)")
endif()
