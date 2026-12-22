# Findcsilk_ai.cmake — locate the csilk-ai AI package (libcsilk_ai + headers).
#
# Override these cache variables as needed:
#   CSILK_AI_ROOT       csilk-ai source tree root       (default: ../csilk-ai)
#   CSILK_AI_BUILD_DIR  AI package build output dir     (default: ${CSILK_AI_ROOT}/build-ai)
#
# Exposes:
#   csilk_ai_FOUND, csilk_ai_INCLUDE_DIRS, csilk_ai_LIBRARIES
#   Imported target: csilk_ai::ai

get_filename_component(_pico_cmake_dir "${CMAKE_CURRENT_LIST_DIR}" ABSOLUTE)
get_filename_component(_pico_src_root "${_pico_cmake_dir}/.." ABSOLUTE)
get_filename_component(_pico_workspace "${_pico_src_root}/.." ABSOLUTE)

set(CSILK_AI_ROOT "${_pico_workspace}/csilk-ai" CACHE PATH "csilk-ai source tree root")
set(CSILK_AI_BUILD_DIR "${CSILK_AI_ROOT}/build-ai" CACHE PATH "csilk-ai AI package build output directory")

find_path(CSILK_AI_INCLUDE_DIR
    NAMES csilk/drivers/ai.h
    HINTS "${CSILK_AI_ROOT}/packages/ai/include"
    NO_DEFAULT_PATH)

set(_csilk_ai_saved_suffixes "${CMAKE_FIND_LIBRARY_SUFFIXES}")
set(CMAKE_FIND_LIBRARY_SUFFIXES ".a")
find_library(CSILK_AI_LIBRARY
    NAMES csilk_ai
    HINTS "${CSILK_AI_BUILD_DIR}"
    NO_DEFAULT_PATH)
set(CMAKE_FIND_LIBRARY_SUFFIXES "${_csilk_ai_saved_suffixes}")

include(FindPackageHandleStandardArgs)
find_package_handle_standard_args(csilk_ai
    REQUIRED_VARS CSILK_AI_INCLUDE_DIR CSILK_AI_LIBRARY)

if(csilk_ai_FOUND)
    set(csilk_ai_INCLUDE_DIRS "${CSILK_AI_INCLUDE_DIR}")
    # Other csilk-ai packages are header-only from our code's perspective;
    # add their include roots when present so includes keep resolving.
    foreach(_pkg vector workflow mcp raft)
        set(_inc "${CSILK_AI_ROOT}/packages/${_pkg}/include")
        if(EXISTS "${_inc}")
            list(APPEND csilk_ai_INCLUDE_DIRS "${_inc}")
        endif()
    endforeach()
    set(csilk_ai_LIBRARIES "${CSILK_AI_LIBRARY}")

    if(NOT TARGET csilk_ai::ai)
        add_library(csilk_ai::ai UNKNOWN IMPORTED)
        set_target_properties(csilk_ai::ai PROPERTIES
            IMPORTED_LOCATION "${CSILK_AI_LIBRARY}"
            INTERFACE_INCLUDE_DIRECTORIES "${csilk_ai_INCLUDE_DIRS}")
    endif()
endif()

mark_as_advanced(CSILK_AI_INCLUDE_DIR CSILK_AI_LIBRARY)
