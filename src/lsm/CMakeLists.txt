find_package(SDL3 3.4 REQUIRED CONFIG)   # SDL_SavePNG_IO
find_package(Threads REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(LZ4 REQUIRED IMPORTED_TARGET liblz4)
pkg_check_modules(WAYLAND_CLIENT IMPORTED_TARGET GLOBAL wayland-client)

set(LSM_BUILD_VERSION "${PROJECT_VERSION}-dev" CACHE STRING "Version string that lsm --version prints")

# What `lsm` and the launcher share: the app library, desktop integration, and small helpers.
add_library(lsmcore STATIC
    desktop.cpp
    library.cpp
    qmp.cpp
    setup_status.cpp
    util.cpp
)
target_include_directories(lsmcore PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(lsmcore PUBLIC LSM_SOURCE_DIR="${PROJECT_SOURCE_DIR}" LSM_VERSION="${LSM_BUILD_VERSION}")
target_compile_options(lsmcore PRIVATE -Wall -Wextra)
target_link_libraries(lsmcore PUBLIC Threads::Threads)

add_library(lsm-capture-frame STATIC capture_frame.cpp)
target_compile_options(lsm-capture-frame PRIVATE -Wall -Wextra)
target_include_directories(lsm-capture-frame PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(lsm-capture-frame PUBLIC PkgConfig::LZ4)

# The window session without its SDL windows: what `lsm run` and the session benchmark share.
add_library(lsm-session STATIC
    independent_capture.cpp
    provision.cpp
    streamer.cpp
    streamer_independent.cpp
)
target_compile_options(lsm-session PRIVATE -Wall -Wextra)
target_link_libraries(lsm-session PUBLIC lsmcore lsm-capture-frame)

# lsm's screenshot, pointer and keyboard commands.
add_library(lsm-computer-use STATIC computer_use.cpp)
target_compile_options(lsm-computer-use PRIVATE -Wall -Wextra)
target_include_directories(lsm-computer-use PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(lsm-computer-use PUBLIC lsmcore SDL3::SDL3)

add_executable(lsm
    main.cpp
    sdl_presenter.cpp
)
target_compile_options(lsm PRIVATE -Wall -Wextra)
target_link_libraries(lsm PRIVATE lsm-session SDL3::SDL3 lsm-computer-use)
if(WAYLAND_CLIENT_FOUND)
    target_compile_definitions(lsm PRIVATE LSM_HAVE_WAYLAND_SHM=1)
    target_link_libraries(lsm PRIVATE PkgConfig::WAYLAND_CLIENT)
endif()

install(TARGETS lsm RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(PROGRAMS lsm-prepare.sh ${PROJECT_SOURCE_DIR}/scripts/lsm-vsock-sftp DESTINATION ${CMAKE_INSTALL_DATADIR}/lsm)
install(DIRECTORY ${PROJECT_SOURCE_DIR}/src/lsm-guest/ DESTINATION ${CMAKE_INSTALL_DATADIR}/lsm/lsm-guest)
install(FILES ${PROJECT_SOURCE_DIR}/assets/branding/lsm-mac.svg
        DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/scalable/apps)
