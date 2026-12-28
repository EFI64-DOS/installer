# The maintenance client is part of the base system even on minimal media.
add_executable(SETUP.EXE main.c)
target_link_libraries(SETUP.EXE PRIVATE EFI64DOS::runtime)
add_dependencies(SETUP.EXE host-tcc)
