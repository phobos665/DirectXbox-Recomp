# kernel_arg_abi -- kernel exports pop, and read, the arguments the title
# passes. Portable; no game files. tools/kernel_audit/test_bridge_ordinals.py
# checks the size of every export.

add_executable(kernel_arg_abi_test test_main.c)
target_include_directories(kernel_arg_abi_test PRIVATE ${CMAKE_SOURCE_DIR}/src/kernel)
target_link_libraries(kernel_arg_abi_test PRIVATE xboxrecomp)

add_test(NAME kernel_arg_abi COMMAND kernel_arg_abi_test)
