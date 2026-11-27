# fpd-hid-bridge: Pi4 USB-C HID bridge for a remote display fed by an external PC
cmake_minimum_required(VERSION 3.10)

project(fpd-hid-bridge VERSION 0.2.0 LANGUAGES C)
include(GNUInstallDirs)

# cJSON (MIT, third_party/cjson/README.md) is built with the bridge's own warning flags and used
# only by the control thread (control.c); the touch path never calls it.
add_executable(fpd-hid-bridge src/fpd-hid-bridge.c src/control.c third_party/cjson/cJSON.c)
target_include_directories(fpd-hid-bridge PRIVATE src third_party/cjson)
target_compile_options(fpd-hid-bridge PRIVATE -Wall -Wextra)
target_link_libraries(fpd-hid-bridge PRIVATE m)
set_target_properties(fpd-hid-bridge PROPERTIES C_STANDARD 11 C_EXTENSIONS ON)
# The control channel runs on its own thread, off the touch path (docs/hid-control-protocol.md §7.1).
set(THREADS_PREFER_PTHREAD_FLAG ON)
find_package(Threads REQUIRED)
target_link_libraries(fpd-hid-bridge PRIVATE Threads::Threads)

set(FPD_BIN_DIR "${CMAKE_INSTALL_PREFIX}/${CMAKE_INSTALL_BINDIR}")
set(FPD_SHARE_DIR "${CMAKE_INSTALL_PREFIX}/${CMAKE_INSTALL_DATADIR}/fpd-hid-bridge")
set(FPD_DOC_DIR "${FPD_SHARE_DIR}")

install(TARGETS fpd-hid-bridge RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(PROGRAMS
    src/fpd-usb-gadget.sh
    src/fpd-bridge-mode.sh
    src/fpd-bridge-opts.sh
    DESTINATION ${CMAKE_INSTALL_BINDIR}
)

foreach(unit fpd-usb-bridge.service fpd-hid-bridge.service fpd-usb-dhcp.service fpd-usb-firewall.service qt-demo-launcher-video-source.conf)
    configure_file(systemd/${unit}.in ${CMAKE_CURRENT_BINARY_DIR}/${unit} @ONLY)
endforeach()

if(NOT DEFINED INSTALL_SYSTEMD_SERVICES OR INSTALL_SYSTEMD_SERVICES)
    install(FILES
        ${CMAKE_CURRENT_BINARY_DIR}/fpd-usb-bridge.service
        ${CMAKE_CURRENT_BINARY_DIR}/fpd-hid-bridge.service
        ${CMAKE_CURRENT_BINARY_DIR}/fpd-usb-dhcp.service
        ${CMAKE_CURRENT_BINARY_DIR}/fpd-usb-firewall.service
        DESTINATION lib/systemd/system
    )
endif()

# The launcher drop-in and the PC-side files are copied by the image hook / by
# hand, so they are installed as data.
install(FILES
    ${CMAKE_CURRENT_BINARY_DIR}/qt-demo-launcher-video-source.conf
    README.md
    host/70-fpd-hid-bridge.rules
    etc/90-fpd-usb0.conf
    etc/fpd-usb0.nft
    DESTINATION ${CMAKE_INSTALL_DATADIR}/fpd-hid-bridge
)
install(PROGRAMS host/fpd-ctl DESTINATION ${CMAKE_INSTALL_DATADIR}/fpd-hid-bridge)

message(STATUS "fpd-hid-bridge: configured (bin ${FPD_BIN_DIR})")
