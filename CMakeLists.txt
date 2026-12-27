# Keep raw block access inside the kernel while owning the installer separately.
set(INSTALLER_EXTRA_FILES "" CACHE STRING "Additional files to package at the root of EFS")
target_sources(KERNEL.EXE PRIVATE src/installer.c)
target_include_directories(KERNEL.EXE PRIVATE include)
set(INSTALLER_MANIFEST "${CMAKE_CURRENT_SOURCE_DIR}/INSTALL.LST" CACHE FILEPATH
    "File selection for installation media")
