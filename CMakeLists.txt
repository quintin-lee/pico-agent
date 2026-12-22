cmake_minimum_required(VERSION 3.16)
project(pico-agent VERSION 1.0.0 LANGUAGES C)

set(CMAKE_C_STANDARD 23)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# 默认 Release：确保 -O 优化存在，否则 -D_FORTIFY_SOURCE=2 会触发大量编译警告
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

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

# ── 源文件 ──────────────────────────────────────────────────────────────
file(GLOB_RECURSE PICO_SOURCES CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/src/*.c")

# decimal 使用原生 __int128 后端，-Wpedantic 下豁免（与 Minefolio 一致）
set_source_files_properties(
  "${CMAKE_SOURCE_DIR}/src/core/financial/decimal.c"
  "${CMAKE_SOURCE_DIR}/src/core/financial/decimal_parse.c"
  PROPERTIES COMPILE_OPTIONS "-Wno-pedantic")

add_executable(pico-agent ${PICO_SOURCES})

target_compile_options(pico-agent PRIVATE
  -Wall -Wextra -Wpedantic
  -fstack-protector-strong -Wformat -Wformat-security
  -D_FORTIFY_SOURCE=2 -D_GNU_SOURCE
)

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
