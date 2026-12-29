# Build only the offline resizer and filesystem library. Never use host
# configure probes for sizes or endianness in the kernel's LLP64 ABI.
set(archive "${CMAKE_CURRENT_BINARY_DIR}/e2fs.tar.xz")
set(src "${CMAKE_CURRENT_BINARY_DIR}/e2fsprogs-1.47.2")
set(digest 08242e64ca0e8194d9c1caad49762b19209a06318199b63ce74ae4ef2d74e63c)
# Installer releases include the unmodified upstream archive in SOURCE.TGZ.
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/e2fs.tar.xz")
    file(SHA256 "${CMAKE_CURRENT_SOURCE_DIR}/e2fs.tar.xz" actual)
    if(NOT actual STREQUAL digest)
        message(FATAL_ERROR "Unexpected e2fsprogs source archive")
    endif()
    configure_file(e2fs.tar.xz "${archive}" COPYONLY)
else()
    file(DOWNLOAD https://mirrors.edge.kernel.org/pub/linux/kernel/people/tytso/e2fsprogs/v1.47.2/e2fsprogs-1.47.2.tar.xz
        "${archive}" EXPECTED_HASH SHA256=${digest} TLS_VERIFY ON)
endif()
if(NOT EXISTS "${src}/resize/resize2fs.c")
    file(ARCHIVE_EXTRACT INPUT "${archive}" DESTINATION "${CMAKE_CURRENT_BINARY_DIR}")
endif()
set(lib "${src}/lib/ext2fs")
set(ASM_TYPES_HEADER "#include <stdint.h>")
set(SIZEOF_INT 4)
set(SIZEOF_LONG 4)
set(SIZEOF_SHORT 2)
set(SIZEOF_LONG_LONG 8)
set(PUBLIC_CONFIG_HEADER "#define HAVE_SYS_TYPES_H 1\n#define SIZEOF_TIME_T 8")
configure_file("${lib}/ext2_types.h.in" ext2fs/ext2_types.h @ONLY)
file(STRINGS "${lib}/ext2_err.et.in" errors REGEX "^ec[ \t]+")
set(code 2133571328)
set(header "#include <et/com_err.h>\n")
foreach(line IN LISTS errors)
    string(REGEX REPLACE "^ec[ \t]+([A-Za-z0-9_]+),.*" "\\1" symbol "${line}")
    string(APPEND header "#define ${symbol} (${code}L)\n")
    math(EXPR code "${code}+1")
endforeach()
file(CONFIGURE OUTPUT ext2fs/ext2_err.h CONTENT "@header@" @ONLY)
find_program(HOST_CC NAMES cc clang REQUIRED)
if(NOT EXISTS "${CMAKE_CURRENT_BINARY_DIR}/crc32c_table.h")
    execute_process(COMMAND "${HOST_CC}" "${lib}/gen_crc32ctable.c" -o gen_crc WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}" COMMAND_ERROR_IS_FATAL ANY)
    execute_process(COMMAND "${CMAKE_CURRENT_BINARY_DIR}/gen_crc" OUTPUT_FILE "${CMAKE_CURRENT_BINARY_DIR}/crc32c_table.h" COMMAND_ERROR_IS_FATAL ANY)
endif()
set(units alloc alloc_sb alloc_stats alloc_tables badblocks bb_inode bitmaps bitops blkmap64_ba blkmap64_rb blknum
    block bmap check_desc closefs crc16 crc32c csum dblist dblist_dir dirblock dirhash dir_iterate dupfs
    expanddir ext_attr extent fallocate fileio freefs gen_bitmap gen_bitmap64 get_num_dirs get_pathname
    hashmap i_block icount ind_block initialize inline inline_data inode io_manager link lookup mkdir mkjournal mmp
    namei newdir nls_utf8 openfs orphan punch read_bb read_bb_file res_gdt rw_bitmaps sha512 swapfs
    symlink unlink valid_blk rbtree)
list(TRANSFORM units APPEND ".c")
list(TRANSFORM units PREPEND "${lib}/")
# Drop Unix process profiling. Return corruption errors to Setup instead
# of attempting to exit the kernel on invalid resize inode metadata.
file(READ "${src}/resize/resize2fs.c" resize)
string(REGEX REPLACE "(init|print)_resource_track\\([^;]*;" "" resize "${resize}")
string(REPLACE "exit(1);" "return EXT2_ET_FILESYSTEM_CORRUPTED;" resize "${resize}")
file(CONFIGURE OUTPUT resize.c CONTENT "@resize@" @ONLY)
add_library(setup_ext STATIC ${units} "${CMAKE_CURRENT_BINARY_DIR}/resize.c" "${src}/resize/extent.c")
target_link_libraries(setup_ext PRIVATE kernel_platform)
target_include_directories(setup_ext PRIVATE . "${CMAKE_CURRENT_BINARY_DIR}" "${src}/lib" "${src}/resize" ../../drivers/include)
target_compile_options(setup_ext PRIVATE -Os -ffunction-sections -fdata-sections)
target_link_libraries(KERNEL.EXE PRIVATE setup_ext)
target_sources(setup_ext PRIVATE disk.c)
target_include_directories(setup_ext PRIVATE ../include)
# Malformed filesystems or large relocation maps must report allocation
# failure to Setup rather than invoking the kernel's fatal allocator.
target_compile_definitions(setup_ext PRIVATE malloc=HeapTryAlloc calloc=ExtCalloc realloc=HeapTryRealloc)
