# Findcsilk.cmake — locate the csilk framework (headers + component libraries).
#
# Override these cache variables on the cmake command line if the dependency
# lives somewhere other than the sibling workspace layout:
#   CSILK_ROOT       csilk source tree root          (default: ../csilk)
#   CSILK_BUILD_DIR  csilk build output directory    (default: ${CSILK_ROOT}/build)
#
# Exposes:
#   csilk_FOUND, csilk_INCLUDE_DIRS, csilk_LIBRARIES
#   Imported targets: csilk::base, csilk::db, csilk::http, csilk::app,
#                     csilk::middleware, csilk::runtime

get_filename_component(_pico_cmake_dir "${CMAKE_CURRENT_LIST_DIR}" ABSOLUTE)
get_filename_component(_pico_src_root "${_pico_cmake_dir}/.." ABSOLUTE)
get_filename_component(_pico_workspace "${_pico_src_root}/.." ABSOLUTE)

set(CSILK_ROOT "${_pico_workspace}/csilk" CACHE PATH "csilk source tree root")
set(CSILK_BUILD_DIR "${CSILK_ROOT}/build" CACHE PATH "csilk build output directory")

find_path(CSILK_INCLUDE_DIR
    NAMES csilk/csilk.h
    HINTS "${CSILK_ROOT}/include"
    NO_DEFAULT_PATH)

# Prefer static archives: the prebuilt shared libs in this workspace have
# inconsistent exported symbols (e.g. g_oom_count, _csilk_generate_uuid)
# that fail at dlopen time. Static archives resolve everything at link time.
set(_csilk_saved_suffixes "${CMAKE_FIND_LIBRARY_SUFFIXES}")
set(CMAKE_FIND_LIBRARY_SUFFIXES ".a")
set(_csilk_modules base db http app middleware runtime)
foreach(_mod IN LISTS _csilk_modules)
    string(TOUPPER "${_mod}" _MOD)
    find_library(CSILK_${_MOD}_LIBRARY
        NAMES csilk-${_mod}
        HINTS "${CSILK_BUILD_DIR}"
        NO_DEFAULT_PATH)
endforeach()
# The csilk base static library inlines yyjson calls, so its build artifact must be linked explicitly
find_library(CSILK_YYJSON_LIBRARY
    NAMES yyjson
    HINTS "${CSILK_BUILD_DIR}"
    NO_DEFAULT_PATH)
set(CMAKE_FIND_LIBRARY_SUFFIXES "${_csilk_saved_suffixes}")

include(FindPackageHandleStandardArgs)
find_package_handle_standard_args(csilk
    REQUIRED_VARS
        CSILK_INCLUDE_DIR
        CSILK_BASE_LIBRARY
        CSILK_DB_LIBRARY
        CSILK_HTTP_LIBRARY
        CSILK_APP_LIBRARY
        CSILK_MIDDLEWARE_LIBRARY
        CSILK_RUNTIME_LIBRARY)

if(csilk_FOUND)
    set(csilk_INCLUDE_DIRS
        "${CSILK_INCLUDE_DIR}"
        "${CSILK_INCLUDE_DIR}/csilk"
        # csilk generates version.h into its binary include/ tree at configure
        # time (see csilk/cmake/dependencies.cmake).  Out-of-source builds keep
        # it there, so expose it alongside the source headers.
        "${CSILK_BUILD_DIR}/include")
    set(csilk_LIBRARIES "")
    foreach(_mod IN LISTS _csilk_modules)
        string(TOUPPER "${_mod}" _MOD)
        set(_lib "${CSILK_${_MOD}_LIBRARY}")
        list(APPEND csilk_LIBRARIES "${_lib}")
        if(NOT TARGET csilk::${_mod})
            add_library(csilk::${_mod} UNKNOWN IMPORTED)
            set_target_properties(csilk::${_mod} PROPERTIES
                IMPORTED_LOCATION "${_lib}"
                INTERFACE_INCLUDE_DIRECTORIES "${csilk_INCLUDE_DIRS}")
        endif()
    endforeach()
    if(CSILK_YYJSON_LIBRARY AND NOT TARGET csilk::yyjson)
        add_library(csilk::yyjson UNKNOWN IMPORTED)
        set_target_properties(csilk::yyjson PROPERTIES
            IMPORTED_LOCATION "${CSILK_YYJSON_LIBRARY}")
    endif()
endif()

mark_as_advanced(
    CSILK_INCLUDE_DIR
    CSILK_BASE_LIBRARY CSILK_DB_LIBRARY CSILK_HTTP_LIBRARY
    CSILK_APP_LIBRARY CSILK_MIDDLEWARE_LIBRARY CSILK_RUNTIME_LIBRARY)
