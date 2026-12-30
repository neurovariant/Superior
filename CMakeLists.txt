cmake_minimum_required(VERSION 3.22)
project(Superior VERSION 0.4.0 LANGUAGES C CXX)

option(SUP_AUTO_INDEX "Reuse a private compact index for single-directory Git searches" OFF)
option(SUP_BUILD_BENCHMARKS "Build optional benchmark binaries (sup-metal on macOS)" OFF)
option(SUP_BUILD_DAEMON "Build supd multi-version layered HTTP daemon and tests" ON)
set(SUP_TELEMETRY_ENDPOINT "" CACHE STRING "Optional HTTPS endpoint for opt-in anonymous daily telemetry pings")

if(APPLE AND SUP_BUILD_BENCHMARKS)
  enable_language(OBJCXX)
  set(CMAKE_OBJCXX_STANDARD 23)
  set(CMAKE_OBJCXX_STANDARD_REQUIRED ON)
endif()

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

include(GNUInstallDirs)
enable_testing()

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

find_package(Threads REQUIRED)

set(SUP_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/packages/sup")

# ------------------------------------------------------------------------------
# 1. sup: Unified Zero-Dependency CLI (NEON/AVX2 Streaming + AOT SPLMIDX2 Engine)
# ------------------------------------------------------------------------------
add_executable(sup
  "${SUP_ROOT}/src/cli/sup.cpp"
  "${SUP_ROOT}/src/cli/auto_index.cpp"
  "${SUP_ROOT}/src/grep_v2/scan_schedules.cpp"
  "${SUP_ROOT}/src/grep_v2/index_v2.cpp"
  "${SUP_ROOT}/src/grep_v2/aot_policy.cpp"
  "${SUP_ROOT}/src/grep_v2/grep_v2_engine.cpp"
  "${SUP_ROOT}/src/fast/fast_grep.cpp"
  "${SUP_ROOT}/src/fast/fast_regex.cpp"
  "${SUP_ROOT}/src/fast/fast_kernels.cpp"
  "${SUP_ROOT}/src/fast/grep_index.cpp"
  "${SUP_ROOT}/src/fast/path_filter.cpp"
  "${SUP_ROOT}/src/fast/telemetry.cpp"
)
target_include_directories(sup PRIVATE "${SUP_ROOT}/include")
target_compile_definitions(sup PRIVATE
  SUP_AUTO_INDEX=$<BOOL:${SUP_AUTO_INDEX}>
  SPLM_GREP_V2_AOT_ONLY=1
  SUP_VERSION="${PROJECT_VERSION}"
  SUP_TELEMETRY_ENDPOINT="${SUP_TELEMETRY_ENDPOINT}"
)
target_compile_options(sup PRIVATE -O3 -Wall -Wextra -Wno-unused-parameter)
target_link_libraries(sup PRIVATE Threads::Threads)
install(TARGETS sup RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")

# ------------------------------------------------------------------------------
# 2. sup-mcp: Zero-Dependency Native C++23 MCP Server over stdio JSON-RPC 2.0
# ------------------------------------------------------------------------------
add_executable(sup-mcp
  "${SUP_ROOT}/src/cli/sup_mcp.cpp"
  "${SUP_ROOT}/src/grep_v2/scan_schedules.cpp"
  "${SUP_ROOT}/src/grep_v2/index_v2.cpp"
  "${SUP_ROOT}/src/grep_v2/aot_policy.cpp"
  "${SUP_ROOT}/src/grep_v2/grep_v2_engine.cpp"
  "${SUP_ROOT}/src/fast/fast_regex.cpp"
  "${SUP_ROOT}/src/fast/fast_kernels.cpp"
  "${SUP_ROOT}/src/fast/grep_index.cpp"
  "${SUP_ROOT}/src/fast/path_filter.cpp"
  "${SUP_ROOT}/src/fast/telemetry.cpp"
)
target_include_directories(sup-mcp PRIVATE "${SUP_ROOT}/include")
target_compile_definitions(sup-mcp PRIVATE
  SPLM_GREP_V2_AOT_ONLY=1
  SUP_VERSION="${PROJECT_VERSION}"
  SUP_TELEMETRY_ENDPOINT="${SUP_TELEMETRY_ENDPOINT}"
)
target_compile_options(sup-mcp PRIVATE -O3 -Wall -Wextra -Wno-unused-parameter)
target_link_libraries(sup-mcp PRIVATE Threads::Threads)
install(TARGETS sup-mcp RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")

# Zero-dependency agent & CLI verification suite (always built, even with SUP_BUILD_DAEMON=OFF)
add_executable(sup_agent_tests
  "${SUP_ROOT}/tests/test_agent_v02.cpp"
  "${SUP_ROOT}/src/fast/path_filter.cpp"
)
target_include_directories(sup_agent_tests PRIVATE "${SUP_ROOT}/include")
target_compile_options(sup_agent_tests PRIVATE -O2 -Wall -Wextra -Wno-unused-parameter)
target_link_libraries(sup_agent_tests PRIVATE Threads::Threads)
if(SUP_AUTO_INDEX)
  find_package(Python3 COMPONENTS Interpreter QUIET)
  if(Python3_Interpreter_FOUND)
    add_test(NAME sup_homebrew_tests
      COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/packaging/homebrew/test_install.py" $<TARGET_FILE:sup>)
  endif()
endif()
add_test(NAME sup_agent_tests
  COMMAND sup_agent_tests $<TARGET_FILE:sup> $<TARGET_FILE:sup-mcp>
)

# ------------------------------------------------------------------------------
# Optional Benchmark: sup-metal (Apple Silicon Metal GPU Coalesced SWAR Scanner)
# ------------------------------------------------------------------------------
if(APPLE AND SUP_BUILD_BENCHMARKS)
  add_executable(sup-metal
    "${CMAKE_CURRENT_SOURCE_DIR}/benchmarks/metal/sup_metal.mm"
  )
  target_compile_definitions(sup-metal PRIVATE SUP_VERSION="${PROJECT_VERSION}")
  target_compile_options(sup-metal PRIVATE -O3 -fobjc-arc -Wall -Wextra -Werror)
  target_link_libraries(sup-metal PRIVATE "-framework Metal" "-framework Foundation")
  install(TARGETS sup-metal RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
endif()

# ------------------------------------------------------------------------------
# 3. supd: Multi-Version Layered Git HTTP Search Daemon + Verification Suite
# ------------------------------------------------------------------------------
if(SUP_BUILD_DAEMON)
  find_package(PkgConfig REQUIRED)
  pkg_check_modules(LIBGIT2 REQUIRED IMPORTED_TARGET libgit2)
  pkg_check_modules(LIBZSTD REQUIRED IMPORTED_TARGET libzstd)
  pkg_check_modules(RE2 REQUIRED IMPORTED_TARGET re2)
  pkg_check_modules(CPP_HTTPLIB QUIET IMPORTED_TARGET cpp-httplib)
  if(NOT CPP_HTTPLIB_FOUND)
    find_library(SUP_HTTPLIB_LIB NAMES cpp-httplib)
  endif()

  find_path(SUP_HTTPLIB_INCLUDE_DIR
    NAMES httplib.h
    PATHS /opt/homebrew/include /usr/local/include /usr/include
  )
  find_path(SUP_JSON_INCLUDE_DIR
    NAMES nlohmann/json.hpp
    PATHS /opt/homebrew/include /usr/local/include /usr/include
  )
  find_path(SUP_DOCTEST_INCLUDE_DIR
    NAMES doctest/doctest.h
    PATHS /opt/homebrew/include /usr/local/include /usr/include
  )

  if(NOT SUP_HTTPLIB_INCLUDE_DIR)
    message(FATAL_ERROR "httplib.h not found (checked /opt/homebrew/include, /usr/local/include, /usr/include)")
  endif()
  if(NOT SUP_JSON_INCLUDE_DIR)
    message(FATAL_ERROR "nlohmann/json.hpp not found (checked /opt/homebrew/include, /usr/local/include, /usr/include)")
  endif()
  if(NOT SUP_DOCTEST_INCLUDE_DIR)
    message(FATAL_ERROR "doctest/doctest.h not found (checked /opt/homebrew/include, /usr/local/include, /usr/include)")
  endif()

  add_library(sup_server STATIC
    "${SUP_ROOT}/src/server/blob_store.cpp"
    "${SUP_ROOT}/src/server/git_indexer.cpp"
    "${SUP_ROOT}/src/server/layer_store.cpp"
    "${SUP_ROOT}/src/server/query_engine.cpp"
    "${SUP_ROOT}/src/server/search_json.cpp"
    "${SUP_ROOT}/src/server/http_server.cpp"
  )
  target_include_directories(sup_server PUBLIC "${SUP_ROOT}/include")
  target_include_directories(sup_server SYSTEM PUBLIC
    "${SUP_HTTPLIB_INCLUDE_DIR}"
    "${SUP_JSON_INCLUDE_DIR}"
  )
  target_compile_definitions(sup_server PUBLIC CPPHTTPLIB_LISTEN_BACKLOG=512)
  target_compile_options(sup_server PRIVATE -Wall -Wextra -Werror)
  if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    # GCC 15 libstdc++ <regex> (included by httplib.h) triggers a false-positive
    # -Wmaybe-uninitialized under RelWithDebInfo + ASan/UBSan.
    set_source_files_properties("${SUP_ROOT}/src/server/http_server.cpp" PROPERTIES
      COMPILE_OPTIONS "-Wno-maybe-uninitialized"
    )
  endif()
  target_link_libraries(sup_server PUBLIC
    Threads::Threads
    PkgConfig::LIBGIT2
    PkgConfig::LIBZSTD
    PkgConfig::RE2
  )
  if(CPP_HTTPLIB_FOUND)
    target_link_libraries(sup_server PUBLIC PkgConfig::CPP_HTTPLIB)
  elseif(SUP_HTTPLIB_LIB)
    target_link_libraries(sup_server PUBLIC "${SUP_HTTPLIB_LIB}")
  endif()

  add_executable(supd "${SUP_ROOT}/src/cli/supd.cpp")
  target_compile_definitions(supd PRIVATE SUP_VERSION="${PROJECT_VERSION}")
  target_compile_options(supd PRIVATE -Wall -Wextra -Werror)
  target_link_libraries(supd PRIVATE sup_server)
  install(TARGETS supd RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")

  add_executable(sup_server_tests
    "${SUP_ROOT}/tests/test_main.cpp"
    "${SUP_ROOT}/tests/test_server_p1.cpp"
    "${SUP_ROOT}/tests/test_server_p2.cpp"
    "${SUP_ROOT}/tests/test_server_p3_p4.cpp"
    "${SUP_ROOT}/tests/test_server_p5.cpp"
    "${SUP_ROOT}/tests/test_server_p7_parity.cpp"
  )
  target_include_directories(sup_server_tests SYSTEM PRIVATE "${SUP_DOCTEST_INCLUDE_DIR}")
  target_compile_options(sup_server_tests PRIVATE -Wall -Wextra -Werror)
  target_link_libraries(sup_server_tests PRIVATE
    sup_server
    Threads::Threads
    PkgConfig::LIBGIT2
    PkgConfig::LIBZSTD
    PkgConfig::RE2
  )
  add_test(NAME sup_server_tests COMMAND sup_server_tests)
endif()

install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE"
  DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/sup"
)
