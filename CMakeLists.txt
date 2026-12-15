cmake_minimum_required(VERSION 3.21)
project(zeta-process VERSION 0.1.0 LANGUAGES CXX)

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

option(ZETA_PROCESS_BUILD_TESTS "Build zeta-process tests" ${PROJECT_IS_TOP_LEVEL})
option(ZETA_PROCESS_WARNINGS_AS_ERRORS "Treat library warnings as errors" OFF)

add_library(zeta_process)
add_library(zeta::process ALIAS zeta_process)

target_sources(zeta_process PRIVATE
  src/process.cpp
  $<$<PLATFORM_ID:Windows>:src/process_win.cpp>
  $<$<NOT:$<PLATFORM_ID:Windows>>:src/process_posix.cpp>
)
target_include_directories(zeta_process PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)
target_compile_features(zeta_process PUBLIC cxx_std_20)
set_target_properties(zeta_process PROPERTIES
  OUTPUT_NAME zeta_process
  CXX_STANDARD 20
  CXX_STANDARD_REQUIRED ON
  CXX_EXTENSIONS OFF
  POSITION_INDEPENDENT_CODE ON
)

if(WIN32)
  # CreatePseudoConsole / ResizePseudoConsole / ClosePseudoConsole and the
  # Toolhelp process snapshot APIs.
  target_link_libraries(zeta_process PRIVATE kernel32)
else()
  # forkpty/openpty live in libutil on Linux; macOS folds them into libc.
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_libraries(zeta_process PRIVATE util)
  endif()
  find_package(Threads REQUIRED)
  target_link_libraries(zeta_process PRIVATE Threads::Threads)
endif()

if(MSVC)
  target_compile_options(zeta_process PRIVATE /W4 $<$<BOOL:${ZETA_PROCESS_WARNINGS_AS_ERRORS}>:/WX>)
elseif(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
  target_compile_options(zeta_process PRIVATE -Wall -Wextra $<$<BOOL:${ZETA_PROCESS_WARNINGS_AS_ERRORS}>:-Werror>)
endif()

install(TARGETS zeta_process EXPORT zeta-processTargets
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
  INCLUDES DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
)
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(EXPORT zeta-processTargets
  FILE zeta-processTargets.cmake
  DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/zeta-process
)
configure_package_config_file(
  ${CMAKE_CURRENT_SOURCE_DIR}/cmake/zeta-processConfig.cmake.in
  ${CMAKE_CURRENT_BINARY_DIR}/zeta-processConfig.cmake
  INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/zeta-process
)
write_basic_package_version_file(
  ${CMAKE_CURRENT_BINARY_DIR}/zeta-processConfigVersion.cmake
  VERSION ${PROJECT_VERSION}
  COMPATIBILITY SameMajorVersion
)
install(FILES
  ${CMAKE_CURRENT_BINARY_DIR}/zeta-processConfig.cmake
  ${CMAKE_CURRENT_BINARY_DIR}/zeta-processConfigVersion.cmake
  DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/zeta-process
)

if(ZETA_PROCESS_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()
