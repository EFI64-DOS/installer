# Keep raw block access inside the kernel while owning the installer separately.
set(INSTALLER_EXTRA_FILES "" CACHE STRING "Additional files to package at the root of EFS")
target_sources(KERNEL.EXE PRIVATE src/installer.c src/setup_gui.c)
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
target_sources(KERNEL.EXE PRIVATE src/download.c)
target_sources(KERNEL.EXE PRIVATE src/packages.c src/version.c src/online.c)
set_source_files_properties(src/packages.c src/version.c src/online.c TARGET_DIRECTORY KERNEL.EXE PROPERTIES COMPILE_OPTIONS "-U_MSC_VER")

# Use one version for the installed marker and the GitHub release tag.
# A checkout produces development media unless explicitly building a release.
set(version_file "${catalog}/VERSION")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${version_file}")
file(READ "${version_file}" version)
string(STRIP "${version}" version)
set(component_re "(0|[1-9][0-9]*)")
if(NOT version MATCHES "^${component_re}[.]${component_re}[.]${component_re}(-rc[.][1-9][0-9]*)?$")
    message(FATAL_ERROR "Expected MAJOR.MINOR.PATCH or MAJOR.MINOR.PATCH-rc.N in ${version_file}")
endif()
string(REGEX MATCHALL "[0-9]+" version_parts "${version}")
foreach(part IN LISTS version_parts)
    if(part GREATER 999999999)
        message(FATAL_ERROR "Installer version components must be at most nine digits")
    endif()
endforeach()
set(installer_tag "installer-${version}")
option(EFI64DOS_RELEASE_MEDIA "Embed the release tag without the development suffix" OFF)
set(EFI64DOS_SETUP_VERSION "${installer_tag}")
if(NOT EFI64DOS_RELEASE_MEDIA)
    string(APPEND EFI64DOS_SETUP_VERSION "-dev")
endif()
# identify() has a 48-byte buffer including the newline and terminator.
string(LENGTH "${EFI64DOS_SETUP_VERSION}" marker_length)
if(marker_length GREATER 46)
    message(FATAL_ERROR "Installer version exceeds the on-disk marker size")
endif()
file(GENERATE OUTPUT "${CMAKE_BINARY_DIR}/installer-tag.txt" CONTENT "${installer_tag}\n")
message(STATUS "Setup version: ${EFI64DOS_SETUP_VERSION}")
file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/setup_version.h"
     CONTENT "#define SETUP_VERSION \"${EFI64DOS_SETUP_VERSION}\"\n")
add_subdirectory(ext)
