# SPDX-License-Identifier: GPL-3.0-or-later
# liberoxs: a fix to FEX, the Intel emulator, leaving its tree as it is. Read at FEX's project() call
# (CMAKE_PROJECT_FEX_INCLUDE, fex-arm64ec.cmake): one of its files is built from a changed copy.
#
# FEX makes a code buffer usable piece by piece, with one mark of how far for whichever buffer is newest.
# Threads that take room while another starts a new buffer can compare with the old buffer's mark, and then
# write where nothing is committed: a 32-bit program that made much code died now and then (tests/soak/jit.c).
# Here each buffer is committed whole and the mark is never looked at. It costs commit charge, 16 MB at first.
function(liberoxs_fex)
    set(_name Interface/Core/SharedCodeBufferManager.cpp)
    set(_file "${FEX_SOURCE_DIR}/FEXCore/Source/${_name}")
    file(READ "${_file}" _text)
    # before anyone can see the buffer, commit it whole; then the mark says that all of anything is committed.
    # (The texts have semicolons, so no lists.)
    set(_from1 "  Latest = Buffer;\n")
    set(_to1 "  LOGMAN_THROW_A_FMT(FEXCore::Allocator::VirtualCommit(Buffer->Ptr, Buffer->UsableSize(), true), \"Failed to commit the code buffer\");\n  CodeBufferCommitted.store(reinterpret_cast<uint8_t*>(~uintptr_t {0}), std::memory_order_release);\n  Latest = Buffer;\n")
    set(_from2 "  CodeBufferCommitted.store(CodeBufferBase, std::memory_order_release);\n")
    set(_to2 "")
    foreach(_n 1 2)
        string(FIND "${_text}" "${_from${_n}}" _at)
        if(_at EQUAL -1)
            message(FATAL_ERROR "${_name} no longer has \"${_from${_n}}\": see submodules/liberoxs-fex.cmake")
        endif()
        string(REPLACE "${_from${_n}}" "${_to${_n}}" _text "${_text}")
    endforeach()
    set(_copy "${CMAKE_BINARY_DIR}/liberoxs/SharedCodeBufferManager.cpp")
    file(CONFIGURE OUTPUT "${_copy}" CONTENT "@_text@" @ONLY)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_file}")
    get_target_property(_sources FEXCore_object SOURCES)
    list(FIND _sources "${_name}" _at)
    if(_at EQUAL -1)
        message(FATAL_ERROR "FEXCore_object no longer has ${_name}: see submodules/liberoxs-fex.cmake")
    endif()
    list(REMOVE_AT _sources ${_at})
    list(APPEND _sources "${_copy}")
    set_property(TARGET FEXCore_object PROPERTY SOURCES "${_sources}")
endfunction()
set(FEX_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
cmake_language(DEFER CALL liberoxs_fex)
