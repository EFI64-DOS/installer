# Keep raw block access inside the kernel while owning the installer separately.
set(INSTALLER_EXTRA_FILES "" CACHE STRING "Additional files to package at the root of EFS")
target_sources(KERNEL.EXE PRIVATE src/installer.c)
target_include_directories(KERNEL.EXE PRIVATE include)
configure_file("${EFI64DOS_WORKSPACE}/busybox/include/applets.def"
               "${CMAKE_CURRENT_BINARY_DIR}/busybox_applets.def" COPYONLY)
set(catalog "${EFI64DOS_WORKSPACE}/system")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${catalog}/packages.json" "${catalog}/tools/packages.py")
execute_process(COMMAND python3 "${catalog}/tools/packages.py" --output "${CMAKE_CURRENT_BINARY_DIR}"
    COMMAND_ERROR_IS_FATAL ANY)
set(SETUP_PROFILE "${CMAKE_CURRENT_BINARY_DIR}/NETWORK.LST" PARENT_SCOPE)
set(INSTALLER_MANIFEST "${CMAKE_CURRENT_SOURCE_DIR}/INSTALL.LST" CACHE FILEPATH
    "File selection for installation media")

prepare_source(MbedTLS Mbed-TLS/mbedtls 0bebf8b8c7f07abe3571ded48a11aa907a1ffb20 library/ssl_tls.c)
set(TLS_ROOTS "/opt/homebrew/etc/ca-certificates/cert.pem" CACHE FILEPATH "Mozilla CA bundle")
add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/trust.h"
    COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/tools/roots.py" "${TLS_ROOTS}" "${CMAKE_CURRENT_BINARY_DIR}/trust.h"
    DEPENDS tools/roots.py "${TLS_ROOTS}" VERBATIM)
file(GLOB tls_sources CONFIGURE_DEPENDS upstream/library/*.c)
add_library(installer_tls STATIC ${tls_sources} "${CMAKE_CURRENT_BINARY_DIR}/trust.h")
target_compile_definitions(installer_tls PUBLIC MBEDTLS_CONFIG_FILE="edos_tls.h")
target_include_directories(installer_tls PUBLIC tls upstream/include "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(installer_tls PRIVATE kernel_platform)
target_compile_options(installer_tls PRIVATE -O2 -U_MSC_VER -Wno-macro-redefined)
target_link_libraries(KERNEL.EXE PRIVATE installer_tls)
target_sources(KERNEL.EXE PRIVATE src/download.c)
set_source_files_properties(src/download.c TARGET_DIRECTORY KERNEL.EXE PROPERTIES COMPILE_OPTIONS "-U_MSC_VER")
target_sources(KERNEL.EXE PRIVATE src/packages.c)
set_source_files_properties(src/packages.c TARGET_DIRECTORY KERNEL.EXE PROPERTIES COMPILE_OPTIONS "-U_MSC_VER")
