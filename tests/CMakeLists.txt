function(lampvm_configure_test_target target)
    target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        target_compile_definitions(${target} PRIVATE
                _POSIX_C_SOURCE=200809L _DEFAULT_SOURCE)
    endif()
    if(VM_ASAN)
        target_compile_options(${target} PRIVATE -fsanitize=address)
        target_link_options(${target} PRIVATE -fsanitize=address)
    endif()
    if(VM_UBSAN)
        target_compile_options(${target} PRIVATE -fsanitize=undefined)
        target_link_options(${target} PRIVATE -fsanitize=undefined)
    endif()
endfunction()

foreach(engine classic cached threaded jit)
    add_test(NAME vm_${engine} COMMAND lampvm test --engine ${engine})
    set_tests_properties(vm_${engine} PROPERTIES
            LABELS "vm;${engine}"
            TIMEOUT 60
            ENVIRONMENT "SDL_AUDIODRIVER=dummy")
endforeach()

# The VM, ISA and host-device tests need no guest kernel checkout.
if(EXISTS "${PROJECT_SOURCE_DIR}/kernel/src/net/socket.c")
    add_executable(guest_network_test guest_network_test.c
            ../kernel/src/net/socket.c ../kernel/src/net/tcp.c
            ../kernel/src/net/ip.c ../kernel/src/net/arp.c)
    lampvm_configure_test_target(guest_network_test)
    add_test(NAME guest_network_test COMMAND guest_network_test)
    set_tests_properties(guest_network_test PROPERTIES LABELS guest TIMEOUT 30)
else()
    message(STATUS "No Octans kernel submodule; guest_network_test will not run. Use 'git submodule update --init kernel' to enable it.")
endif()

add_executable(gpu_2d_test gpu_2d_test.c)
lampvm_add_gpu_2d(gpu_2d_test ${PROJECT_SOURCE_DIR})
target_link_libraries(gpu_2d_test PRIVATE Threads::Threads)
lampvm_configure_test_target(gpu_2d_test)
add_test(NAME gpu_2d_serial COMMAND gpu_2d_test software 1)
add_test(NAME gpu_2d_parallel COMMAND gpu_2d_test software 4)
if(APPLE AND VM_GPU_METAL)
    add_test(NAME gpu_2d_metal COMMAND gpu_2d_test metal 4)
    set_tests_properties(gpu_2d_metal PROPERTIES LABELS device SKIP_RETURN_CODE 77 TIMEOUT 60)
elseif(NOT APPLE)
    add_test(NAME gpu_2d_vulkan COMMAND gpu_2d_test vulkan 4)
    set_tests_properties(gpu_2d_vulkan PROPERTIES LABELS device SKIP_RETURN_CODE 77 TIMEOUT 60)
endif()
set_tests_properties(gpu_2d_serial gpu_2d_parallel PROPERTIES LABELS device TIMEOUT 30)

add_executable(async_test
        async_test.c
        ../src/async/async_base.c
        ../src/async/async_poll.c
        ../src/async/async_kqueue.c
        ../src/async/async_uring.c
        ../src/async/async_iocp.c)
target_link_libraries(async_test PRIVATE Threads::Threads)
add_executable(ether_nat_test ether_nat_test.c)
foreach(test_target async_test ether_nat_test)
    lampvm_configure_test_target(${test_target})
    add_test(NAME ${test_target} COMMAND ${test_target})
    set_tests_properties(${test_target} PROPERTIES LABELS device TIMEOUT 30)
endforeach()


find_package(Python3 QUIET COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND)
    foreach(engine classic jit)
        add_test(NAME vnc_keyboard_${engine}
                COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/vnc_keyboard_test.py
                        $<TARGET_FILE:lampvm> ${engine})
        set_tests_properties(vnc_keyboard_${engine} PROPERTIES LABELS "device;vnc" TIMEOUT 30)
        add_test(NAME serial_input_${engine}
                COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/serial_input_test.py
                        $<TARGET_FILE:lampvm> ${engine})
        set_tests_properties(serial_input_${engine} PROPERTIES LABELS "device;serial" TIMEOUT 30)
    endforeach()
endif()
