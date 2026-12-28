# Keep raw block access inside the kernel while owning the installer separately.
set(INSTALLER_EXTRA_FILES "" CACHE STRING "Additional files to package at the root of EFS")
target_sources(KERNEL.EXE PRIVATE src/installer.c)
target_include_directories(KERNEL.EXE PRIVATE include)
set(commands "${EFI64DOS_WORKSPACE}/gnu/coreutils/commands.txt")
set(extra "${EFI64DOS_WORKSPACE}/system/utils/tools/commands.txt")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${commands}" "${extra}")
file(STRINGS "${commands}" userland)
file(STRINGS "${extra}" tools)
list(APPEND userland ${tools} sh bash awk type)
list(JOIN userland ".exe\",\n\"/bin/" names)
file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/userland.inc" CONTENT "\"/bin/${names}.exe\",\n")
configure_file("${EFI64DOS_WORKSPACE}/runit/include/files.inc"
               "${CMAKE_CURRENT_BINARY_DIR}/init_files.inc" COPYONLY)
set(catalog "${EFI64DOS_WORKSPACE}/system")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${catalog}/packages.json" "${catalog}/tools/packages.py")
execute_process(COMMAND python3 "${catalog}/tools/packages.py" --output "${CMAKE_CURRENT_BINARY_DIR}"
    COMMAND_ERROR_IS_FATAL ANY)
set(SETUP_PROFILE "${CMAKE_CURRENT_BINARY_DIR}/NETWORK.LST" PARENT_SCOPE)
set(INSTALLER_MANIFEST "${CMAKE_CURRENT_SOURCE_DIR}/INSTALL.LST" CACHE FILEPATH
    "File selection for installation media")

prepare_source(MbedTLS Mbed-TLS/mbedtls 0bebf8b8c7f07abe3571ded48a11aa907a1ffb20 library/ssl_tls.c)
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/cacert.pem")
    set(TLS_ROOTS "${CMAKE_CURRENT_SOURCE_DIR}/cacert.pem" CACHE FILEPATH "Mozilla CA bundle")
else()
    set(TLS_ROOTS "/opt/homebrew/opt/ca-certificates/share/ca-certificates/cacert.pem" CACHE FILEPATH "Mozilla CA bundle")
endif()
set(mozilla "${EFI64DOS_WORKSPACE}/ca-certificates/mozilla")
set(bundle "${CMAKE_BINARY_DIR}/ca-certificates.crt")
add_custom_command(OUTPUT "${bundle}"
    COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/tools/roots.py" "${mozilla}" "${TLS_ROOTS}" "${bundle}"
    DEPENDS tools/roots.py "${TLS_ROOTS}" "${mozilla}/certdata2pem.py"
        "${mozilla}/certdata.txt" "${mozilla}/blacklist.txt" VERBATIM)
target_include_directories(KERNEL.EXE PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
add_custom_target(tls-roots DEPENDS "${bundle}")
# Only hashes, PBKDF2 and constant-time primitives for offline kernel operations.
file(GLOB crypto_sources CONFIGURE_DEPENDS upstream/library/*.c)
add_library(account_crypto STATIC ${crypto_sources})
target_compile_definitions(account_crypto PUBLIC MBEDTLS_CONFIG_FILE="account_crypto.h")
target_include_directories(account_crypto PUBLIC tls upstream/include)
target_link_libraries(account_crypto PRIVATE kernel_platform)
target_compile_options(account_crypto PRIVATE -O2 -U_MSC_VER -Wno-macro-redefined)
target_link_libraries(KERNEL.EXE PRIVATE account_crypto)
target_sources(KERNEL.EXE PRIVATE src/download.c)
target_sources(KERNEL.EXE PRIVATE src/packages.c)
set_source_files_properties(src/packages.c TARGET_DIRECTORY KERNEL.EXE PROPERTIES COMPILE_OPTIONS "-U_MSC_VER")
