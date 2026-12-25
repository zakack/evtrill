cmake_minimum_required(VERSION 3.13)

project(evtrill VERSION 0.1.0 LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON)

include(GNUInstallDirs)

find_package(PkgConfig REQUIRED)
pkg_check_modules(LIBEVDEV REQUIRED libevdev)
pkg_check_modules(LIBYAML  REQUIRED yaml-0.1)

# Installation directories for the systemd system unit and udev rule.
# Default to what the host's systemd/udev report; override with -D for
# packaging.
if(NOT SYSTEMD_SYSTEM_UNIT_DIR)
    pkg_get_variable(SYSTEMD_SYSTEM_UNIT_DIR systemd systemdsystemunitdir)
    if(NOT SYSTEMD_SYSTEM_UNIT_DIR)
        set(SYSTEMD_SYSTEM_UNIT_DIR "${CMAKE_INSTALL_LIBDIR}/systemd/system")
    endif()
endif()
if(NOT UDEV_RULES_DIR)
    pkg_get_variable(UDEV_DIR udev udevdir)
    if(UDEV_DIR)
        set(UDEV_RULES_DIR "${UDEV_DIR}/rules.d")
    else()
        set(UDEV_RULES_DIR "${CMAKE_INSTALL_LIBDIR}/udev/rules.d")
    endif()
endif()

add_executable(evtrill evtrill.c)

target_compile_definitions(evtrill PRIVATE
    EVTRILL_VERSION="${PROJECT_VERSION}"
    SYS_CONFIG="${CMAKE_INSTALL_FULL_SYSCONFDIR}/evtrill/config.yaml"
    DEF_CONFIG="${CMAKE_INSTALL_FULL_DATADIR}/evtrill/config.yaml"
)

target_compile_options(evtrill PRIVATE
    -Wall -Wextra
    ${LIBEVDEV_CFLAGS_OTHER}
    ${LIBYAML_CFLAGS_OTHER}
)

target_include_directories(evtrill PRIVATE
    ${LIBEVDEV_INCLUDE_DIRS}
    ${LIBYAML_INCLUDE_DIRS}
)

target_link_directories(evtrill PRIVATE
    ${LIBEVDEV_LIBRARY_DIRS}
    ${LIBYAML_LIBRARY_DIRS}
)

target_link_libraries(evtrill PRIVATE
    ${LIBEVDEV_LIBRARIES}
    ${LIBYAML_LIBRARIES}
    m
)

# Developer tools. Not installed, but deliberately part of the default build:
# each #includes evtrill.c so it exercises the daemon's own state machine
# rather than a copy, and that guarantee is worthless if the binary can go
# stale. EXCLUDE_FROM_ALL let `cmake --build build` skip them silently, which
# produced a `replay` validating configs against rules the daemon no longer
# had. A few seconds of build time is the cheaper mistake.
#   ./build/replay TRACE.csv   replay a `evtrill -T` recording
#   ./build/rocksolve TRACE.csv...  solve backplate_mm from recorded rocks
#   ./build/machinetest        assertions over the state machine and config
foreach(tool replay rocksolve machinetest)
    add_executable(${tool} tools/${tool}.c)

    target_compile_definitions(${tool} PRIVATE
        EVTRILL_VERSION="${PROJECT_VERSION}"
        SYS_CONFIG="${CMAKE_INSTALL_FULL_SYSCONFDIR}/evtrill/config.yaml"
        DEF_CONFIG="${CMAKE_INSTALL_FULL_DATADIR}/evtrill/config.yaml"
    )
    target_compile_options(${tool} PRIVATE
        -Wall -Wextra
        ${LIBEVDEV_CFLAGS_OTHER} ${LIBYAML_CFLAGS_OTHER}
    )
    target_include_directories(${tool} PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${LIBEVDEV_INCLUDE_DIRS} ${LIBYAML_INCLUDE_DIRS}
    )
    target_link_directories(${tool} PRIVATE
        ${LIBEVDEV_LIBRARY_DIRS} ${LIBYAML_LIBRARY_DIRS}
    )
    target_link_libraries(${tool} PRIVATE
        ${LIBEVDEV_LIBRARIES} ${LIBYAML_LIBRARIES} m
    )
endforeach()

configure_file(evtrill.service.in evtrill.service @ONLY)

install(TARGETS evtrill RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(FILES   config.yaml             DESTINATION ${CMAKE_INSTALL_DATADIR}/evtrill)
install(FILES   ${CMAKE_CURRENT_BINARY_DIR}/evtrill.service
                                        DESTINATION ${SYSTEMD_SYSTEM_UNIT_DIR})
install(FILES   70-evtrill.rules
                                        DESTINATION ${UDEV_RULES_DIR})
