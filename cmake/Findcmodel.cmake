# Findcmodel.cmake — locate the cmod (cmodel) library and headers.
#
# Override these cache variables as needed:
#   CMODEL_ROOT       cmod source tree root         (default: ../cmod)
#   CMODEL_BUILD_DIR  cmod build output directory   (default: ${CMODEL_ROOT}/build/lib)
#
# Exposes:
#   cmodel_FOUND, cmodel_INCLUDE_DIRS, cmodel_LIBRARIES
#   Imported target: cmodel::cmodel

get_filename_component(_pico_cmake_dir "${CMAKE_CURRENT_LIST_DIR}" ABSOLUTE)
get_filename_component(_pico_src_root "${_pico_cmake_dir}/.." ABSOLUTE)
get_filename_component(_pico_workspace "${_pico_src_root}/.." ABSOLUTE)

set(CMODEL_ROOT "${_pico_workspace}/cmod" CACHE PATH "cmod source tree root")
set(CMODEL_BUILD_DIR "${CMODEL_ROOT}/build/lib" CACHE PATH "cmod build output directory")

find_path(CMODEL_INCLUDE_DIR
    NAMES cmodel/cmodel.h
    HINTS "${CMODEL_ROOT}/include"
    NO_DEFAULT_PATH)

set(_cmodel_saved_suffixes "${CMAKE_FIND_LIBRARY_SUFFIXES}")
set(CMAKE_FIND_LIBRARY_SUFFIXES ".a")
find_library(CMODEL_LIBRARY
    NAMES cmodel
    HINTS "${CMODEL_BUILD_DIR}"
    NO_DEFAULT_PATH)
set(CMAKE_FIND_LIBRARY_SUFFIXES "${_cmodel_saved_suffixes}")

include(FindPackageHandleStandardArgs)
find_package_handle_standard_args(cmodel
    REQUIRED_VARS CMODEL_INCLUDE_DIR CMODEL_LIBRARY)

if(cmodel_FOUND)
    set(cmodel_INCLUDE_DIRS "${CMODEL_INCLUDE_DIR}")
    get_filename_component(_cmodel_build_parent "${CMODEL_BUILD_DIR}/.." ABSOLUTE)
    foreach(_cmod_gen_inc "${_cmodel_build_parent}/include" "${CMODEL_ROOT}/build/include")
        if(EXISTS "${_cmod_gen_inc}/cmodel/cm_config.h")
            list(APPEND cmodel_INCLUDE_DIRS "${_cmod_gen_inc}" "${_cmod_gen_inc}/cmodel")
        endif()
    endforeach()
    list(REMOVE_DUPLICATES cmodel_INCLUDE_DIRS)
    set(cmodel_LIBRARIES "${CMODEL_LIBRARY}")

    if(NOT TARGET cmodel::cmodel)
        add_library(cmodel::cmodel UNKNOWN IMPORTED)
        set_target_properties(cmodel::cmodel PROPERTIES
            IMPORTED_LOCATION "${CMODEL_LIBRARY}"
            INTERFACE_INCLUDE_DIRECTORIES "${cmodel_INCLUDE_DIRS}")
    endif()
endif()

mark_as_advanced(CMODEL_INCLUDE_DIR CMODEL_LIBRARY)
