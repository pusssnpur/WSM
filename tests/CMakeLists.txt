add_executable(wsm_core_tests wsm_core_tests.cpp)
target_link_libraries(wsm_core_tests PRIVATE
    wsm-core
    wsm-compositor
    wsm-services
    wsm-appman
)
add_test(NAME wsm_core_tests COMMAND wsm_core_tests)

add_executable(wsm_app_sync_tests wsm_app_sync_tests.cpp ../src/wsm-runtime/src/runtime_password.cpp)
target_link_libraries(wsm_app_sync_tests PRIVATE wsm-appman)
target_compile_definitions(wsm_app_sync_tests PRIVATE WSM_TEST_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fixtures/setup_assistant")
add_test(NAME wsm_app_sync_tests COMMAND wsm_app_sync_tests)

add_executable(wsm_qmp_input_tests wsm_qmp_input_tests.cpp)
add_executable(wsm_child_process_tests wsm_child_process_tests.cpp)
target_link_libraries(wsm_child_process_tests PRIVATE wsm-appman)
add_test(NAME wsm_child_process_tests COMMAND wsm_child_process_tests)
target_link_libraries(wsm_qmp_input_tests PRIVATE wsm-core)
add_test(NAME wsm_qmp_input_tests COMMAND wsm_qmp_input_tests)

add_executable(wsm_fullscreen_tests wsm_fullscreen_tests.cpp)
target_link_libraries(wsm_fullscreen_tests PRIVATE wsm-compositor)
add_test(NAME wsm_fullscreen_tests COMMAND wsm_fullscreen_tests)

add_executable(wsm_qmp_inheritance_tests wsm_qmp_inheritance_tests.cpp)
target_link_libraries(wsm_qmp_inheritance_tests PRIVATE wsm-core)
add_test(NAME wsm_qmp_inheritance_tests COMMAND wsm_qmp_inheritance_tests)

add_executable(wsm_runtime_storage_tests wsm_runtime_storage_tests.cpp)
target_link_libraries(wsm_runtime_storage_tests PRIVATE wsm-appman)
add_test(NAME wsm_runtime_storage_tests COMMAND wsm_runtime_storage_tests)

add_executable(wsm_macos27_tests wsm_macos27_tests.cpp)
target_include_directories(wsm_macos27_tests PRIVATE ../src/wsm-runtime/include)
add_test(NAME wsm_macos27_tests COMMAND wsm_macos27_tests)

find_program(WSM_TEST_BASH NAMES bash PATHS "${PROJECT_SOURCE_DIR}/toolchains/msys64/usr/bin" NO_DEFAULT_PATH)
if(WSM_TEST_BASH)
    add_executable(wsm_recovery_script_tests wsm_recovery_script_tests.cpp)
    target_link_libraries(wsm_recovery_script_tests PRIVATE wsm-appman)
    add_test(NAME wsm_recovery_script_tests COMMAND wsm_recovery_script_tests "${WSM_TEST_BASH}")
    add_test(NAME wsm_stage_installer_tests COMMAND "${WSM_TEST_BASH}"
        "${CMAKE_CURRENT_SOURCE_DIR}/wsm-stage-installer-tests.sh"
        "${PROJECT_SOURCE_DIR}/src/wsm-guest/provision/wsm-stage-installer.sh")
endif()

add_executable(wsm_graphics_fallback_tests wsm_graphics_fallback_tests.cpp)
target_include_directories(wsm_graphics_fallback_tests PRIVATE ../src/wsm-runtime/include)
add_test(NAME wsm_graphics_fallback_tests COMMAND wsm_graphics_fallback_tests)

add_executable(wsm_audio_tests wsm_audio_tests.cpp)
target_include_directories(wsm_audio_tests PRIVATE
    ../src/wsm-proto/include
    ../src/wsm-core/include
    ../src/wsm-services/include
)
add_test(NAME wsm_audio_tests COMMAND wsm_audio_tests)

add_executable(wsm_pro_audio_bench wsm_pro_audio_bench.cpp)
target_include_directories(wsm_pro_audio_bench PRIVATE
    ../src/wsm-proto/include
    ../src/wsm-services/include
)
