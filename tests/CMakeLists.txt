# Tests that need no VM: `ctest --test-dir <build> --output-on-failure`.
add_executable(lsm-input-commands-test input_commands.cpp)
target_compile_options(lsm-input-commands-test PRIVATE -Wall -Wextra)
target_link_libraries(lsm-input-commands-test PRIVATE lsmcore)
add_test(NAME input-commands COMMAND lsm-input-commands-test)

add_executable(lsm-qmp-socket-test qmp_socket.cpp)
target_compile_options(lsm-qmp-socket-test PRIVATE -Wall -Wextra)
target_link_libraries(lsm-qmp-socket-test PRIVATE lsmcore)
add_test(NAME qmp-socket COMMAND lsm-qmp-socket-test)

add_executable(lsm-setup-status-test setup_status.cpp)
target_link_libraries(lsm-setup-status-test PRIVATE lsmcore)
add_test(NAME setup-status COMMAND lsm-setup-status-test)
add_test(NAME setup-e2e COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/setup_e2e.sh $<TARGET_FILE:lsm> ${CMAKE_CURRENT_SOURCE_DIR}/fake-reims-ctl)

add_executable(lsm-window-scene-test window_scene.cpp)
target_include_directories(lsm-window-scene-test PRIVATE ${PROJECT_SOURCE_DIR}/src/lsm)
add_test(NAME window-scene COMMAND lsm-window-scene-test)
add_executable(lsm-computer-use-test computer_use.cpp)
target_compile_options(lsm-computer-use-test PRIVATE -Wall -Wextra)
target_link_libraries(lsm-computer-use-test PRIVATE lsm-computer-use)
add_test(NAME computer-use COMMAND lsm-computer-use-test)

add_executable(lsm-capture-frame-test capture_frame.cpp)
target_link_libraries(lsm-capture-frame-test PRIVATE lsm-capture-frame)
add_test(NAME capture-frame COMMAND lsm-capture-frame-test)

add_test(NAME prepare-prebuilt COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/prepare_prebuilt.sh ${PROJECT_SOURCE_DIR}/src/lsm/lsm-prepare.sh)

add_executable(lsm-vsock-mount-test vsock_mount.cpp)
target_compile_options(lsm-vsock-mount-test PRIVATE -Wall -Wextra)
target_link_libraries(lsm-vsock-mount-test PRIVATE lsmcore)
add_test(NAME vsock-mount COMMAND lsm-vsock-mount-test)

find_package(SDL3 REQUIRED CONFIG)
add_executable(lsm-direct-input-clipboard-test direct_input_clipboard.cpp ${PROJECT_SOURCE_DIR}/src/lsm/sdl_presenter.cpp)
target_compile_options(lsm-direct-input-clipboard-test PRIVATE -Wall -Wextra -Wno-missing-field-initializers)
target_link_libraries(lsm-direct-input-clipboard-test PRIVATE lsm-session SDL3::SDL3)
add_test(NAME direct-input-clipboard COMMAND lsm-direct-input-clipboard-test)

add_executable(lsm-host-invariants-test host_invariants.cpp ${PROJECT_SOURCE_DIR}/src/lsm/sdl_presenter.cpp)
target_compile_options(lsm-host-invariants-test PRIVATE -Wall -Wextra -Wno-missing-field-initializers)
target_link_libraries(lsm-host-invariants-test PRIVATE lsm-session SDL3::SDL3)
find_package(PkgConfig REQUIRED)
pkg_check_modules(WAYLAND_CLIENT IMPORTED_TARGET wayland-client)
if(WAYLAND_CLIENT_FOUND)
    target_compile_definitions(lsm-host-invariants-test PRIVATE LSM_HAVE_WAYLAND_SHM=1)
    target_link_libraries(lsm-host-invariants-test PRIVATE PkgConfig::WAYLAND_CLIENT)
endif()
add_test(NAME host-invariants COMMAND lsm-host-invariants-test)

add_executable(lsm-idle-pause-test idle_pause.cpp)
target_compile_options(lsm-idle-pause-test PRIVATE -Wall -Wextra)
target_link_libraries(lsm-idle-pause-test PRIVATE lsm-session lsm-computer-use)
add_test(NAME idle-pause COMMAND lsm-idle-pause-test $<TARGET_FILE:lsm>)

# Benchmarks against a running macOS runtime (not run by ctest).
add_executable(lsm-capture-check bench/capture_check.cpp)
target_compile_options(lsm-capture-check PRIVATE -Wall -Wextra)
target_include_directories(lsm-capture-check PRIVATE ${PROJECT_SOURCE_DIR}/src/lsm)
target_link_libraries(lsm-capture-check PRIVATE lsmcore lsm-capture-frame)

add_executable(lsm-session-bench bench/session_bench.cpp)
target_compile_options(lsm-session-bench PRIVATE -Wall -Wextra)
target_link_libraries(lsm-session-bench PRIVATE lsm-session)
