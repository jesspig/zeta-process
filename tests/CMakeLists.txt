add_executable(zp_exitcode helpers/zp_exitcode.cpp)
add_executable(zp_bigout helpers/zp_bigout.cpp)
add_executable(zp_echo helpers/zp_echo.cpp)
add_executable(zp_sleep helpers/zp_sleep.cpp)
add_executable(zp_tree helpers/zp_tree.cpp)
add_executable(zp_pty_probe helpers/zp_pty_probe.cpp)
add_executable(zp_envprobe helpers/zp_envprobe.cpp)
add_executable(zp_pgid helpers/zp_pgid.cpp)
foreach(helper zp_exitcode zp_bigout zp_echo zp_sleep zp_tree zp_pty_probe zp_envprobe zp_pgid)
  set_target_properties(${helper} PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON)
endforeach()

add_executable(zeta_process_tests process_tests.cpp)
target_link_libraries(zeta_process_tests PRIVATE zeta_process)
set_target_properties(zeta_process_tests PROPERTIES
  CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON OUTPUT_NAME zeta_process_tests)
if(WIN32)
  target_link_libraries(zeta_process_tests PRIVATE kernel32)
endif()

foreach(scenario IN ITEMS
    exit_code spawn_failure big_output big_output_stderr bidirectional
    pty_echo_resize kill_tree timeout_cancel handle_leak idempotent_release
    env_filter spawn_timeout kill_single running_then_wait stdio_ignore detached_option
    move_assign_watchdog)
  add_test(NAME zeta_process.${scenario}
    COMMAND zeta_process_tests ${scenario} $<TARGET_FILE_DIR:zp_exitcode>)
  set_tests_properties(zeta_process.${scenario} PROPERTIES TIMEOUT 180)
endforeach()
