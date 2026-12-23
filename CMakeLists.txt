cmake_minimum_required(VERSION 3.16)
project(pico-agent VERSION 1.0.0 LANGUAGES C)

set(CMAKE_C_STANDARD 23)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# 默认 Release：确保 -O 优化存在，否则 -D_FORTIFY_SOURCE=2 会触发大量编译警告
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

# ── 内存安全检查（ASan / UBSan）────────────────────────────────────────
# PICO_SANITIZE=ON 展开为 address,undefined；也可传自定义列表（如 "address"）。
# 解析后的 flags 写入缓存 PICO_SANITIZE_FLAGS，供 tests/verify_*.sh 手工编译测试时复用。
set(PICO_SANITIZE "OFF" CACHE STRING "Enable sanitizers (ON = address,undefined, custom list, or OFF)")
string(TOUPPER "${PICO_SANITIZE}" _pico_sanitize_upper)
if(PICO_SANITIZE AND NOT _pico_sanitize_upper STREQUAL "OFF")
  if(_pico_sanitize_upper STREQUAL "ON")
    set(_pico_sanitize_flags "address,undefined")
  else()
    set(_pico_sanitize_flags "${PICO_SANITIZE}")
  endif()
else()
  set(_pico_sanitize_flags "")
endif()
set(PICO_SANITIZE_FLAGS "${_pico_sanitize_flags}" CACHE STRING "Resolved sanitizer flags" FORCE)

# ── 依赖查找 ────────────────────────────────────────────────────────────
# 通过自定义 Find 模块以 find_package 方式定位 csilk / csilk-ai / cmod，
# 路径由缓存变量（CSILK_ROOT / CSILK_BUILD_DIR / CSILK_AI_ROOT /
# CSILK_AI_BUILD_DIR / CMODEL_ROOT / CMODEL_BUILD_DIR）控制，不再硬编码。
# 例：cmake -S . -B build -DCSILK_ROOT=/opt/csilk -DCSILK_BUILD_DIR=/opt/csilk/build
list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")

find_package(csilk REQUIRED)
find_package(csilk_ai REQUIRED)
find_package(cmodel REQUIRED)
find_package(CURL REQUIRED)
find_package(OpenSSL REQUIRED)
find_package(Threads REQUIRED)

# csilk_db 在构建环境存在 libpq 时会编入 PostgreSQL 驱动，需要同步链接 libpq
find_library(PQ_LIBRARY NAMES pq libpq)
set(PICO_EXTRA_DB_LIBS "")
if(PQ_LIBRARY)
  list(APPEND PICO_EXTRA_DB_LIBS "${PQ_LIBRARY}")
endif()

# ── 源文件 ──────────────────────────────────────────────────────────────
file(GLOB_RECURSE PICO_SOURCES CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/src/*.c")

add_executable(pico-agent ${PICO_SOURCES})

target_compile_options(pico-agent PRIVATE
  -Wall -Wextra -Wpedantic
  -fstack-protector-strong -Wformat -Wformat-security
  -D_FORTIFY_SOURCE=2 -D_GNU_SOURCE
)

if(PICO_SANITIZE_FLAGS)
  target_compile_options(pico-agent PRIVATE
    "-fsanitize=${PICO_SANITIZE_FLAGS}"
    -fno-omit-frame-pointer
    -g
  )
  target_link_options(pico-agent PRIVATE
    "-fsanitize=${PICO_SANITIZE_FLAGS}"
  )
endif()

target_include_directories(pico-agent PRIVATE
  "${CMAKE_SOURCE_DIR}/src"
  ${csilk_INCLUDE_DIRS}
  ${csilk_ai_INCLUDE_DIRS}
  ${cmodel_INCLUDE_DIRS}
)

# ── 链接选项 ────────────────────────────────────────────────────────────
# -Wl,-E 导出自身符号：满足 csilk runtime 动态库中 OOM 测试钩子
# （g_oom_count / g_oom_fail_after，见 src/common/platform_stubs.c）的引用。
target_link_options(pico-agent PRIVATE
  -Wl,--allow-shlib-undefined
  -Wl,-E
)
foreach(_rpath_dir IN ITEMS "${CSILK_BUILD_DIR}" "${CSILK_AI_BUILD_DIR}" "${CMODEL_BUILD_DIR}")
  if(_rpath_dir)
    target_link_options(pico-agent PRIVATE "LINKER:-rpath,${_rpath_dir}")
  endif()
endforeach()

# --start-group/--end-group 处理 csilk 组件间的循环依赖
target_link_libraries(pico-agent PRIVATE
  "-Wl,--start-group"
  csilk::base
  csilk::db
  csilk::http
  csilk::app
  csilk::middleware
  csilk::runtime
  csilk::yyjson
  csilk_ai::ai
  cmodel::cmodel
  OpenSSL::SSL
  OpenSSL::Crypto
  CURL::libcurl
  uv
  nghttp2
  llhttp
  yaml
  sqlite3
  ${PICO_EXTRA_DB_LIBS}
  Threads::Threads
  ${CMAKE_DL_LIBS}
  m
  "-Wl,--end-group"
)

# ── 资源复制（config / sql 随构建产物一起输出） ────────────────────────
add_custom_target(pico_copy_assets ALL
  COMMAND ${CMAKE_COMMAND} -E copy_directory
    "${CMAKE_CURRENT_SOURCE_DIR}/config"
    "${CMAKE_BINARY_DIR}/config"
  COMMAND ${CMAKE_COMMAND} -E copy_directory
    "${CMAKE_CURRENT_SOURCE_DIR}/sql"
    "${CMAKE_BINARY_DIR}/sql"
)
add_dependencies(pico-agent pico_copy_assets)
