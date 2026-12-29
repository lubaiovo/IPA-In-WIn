# Included by build_native.ps1 at project(ipa_runner). Use the same graphics
# library and stage suffix as the surface probe, even in incremental builds.
function(add_native_probes)
    string(REPLACE "d3d12-surface-probe" "" suffix "${IPA_SURFACE_PROBE_NAME}")
    add_executable(wait-groups-probe EXCLUDE_FROM_ALL ../samples/host/wait_groups.cpp src/wait_set.cpp src/ipc_mutex.cpp)
    target_include_directories(wait-groups-probe PRIVATE src)
    set_target_properties(wait-groups-probe PROPERTIES OUTPUT_NAME "wait-groups-probe${suffix}")

    add_executable(translator-probe EXCLUDE_FROM_ALL ../tests/translator_probe.cpp src/guest_memory.cpp src/file_page.cpp)
    target_include_directories(translator-probe PRIVATE src)
    target_compile_definitions(translator-probe PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
    target_compile_options(translator-probe PRIVATE /utf-8 /permissive- /Zc:__cplusplus)
    target_link_libraries(translator-probe PRIVATE dynarmic psapi onecore)
    set_target_properties(translator-probe PROPERTIES OUTPUT_NAME "translator-probe${suffix}")

    add_library(graphics-probe-memory OBJECT EXCLUDE_FROM_ALL src/guest_memory.cpp src/file_page.cpp src/d3d12_sdk.cpp)
    foreach(kind IN ITEMS audit lock pipeline)
        set(target "d3d12-${kind}-probe")
        add_executable(${target} EXCLUDE_FROM_ALL "../samples/host/d3d12_${kind}.cpp")
        target_link_libraries(${target} PRIVATE graphics-probe-memory onecore ipa_d3d12)
        set_target_properties(${target} PROPERTIES OUTPUT_NAME "${target}${suffix}")
    endforeach()

    # Standalone timing target for scripts/dev/compare_native.py --case loopback.
    add_executable(network-loopback EXCLUDE_FROM_ALL ../samples/host/network_loopback.cpp
                   src/host_network.cpp src/network_interfaces.cpp)
    target_include_directories(network-loopback PRIVATE src)
    target_compile_definitions(network-loopback PRIVATE NOMINMAX)
    target_link_libraries(network-loopback PRIVATE ws2_32 iphlpapi ole32 uuid)
    set_target_properties(network-loopback PROPERTIES OUTPUT_NAME "network-loopback${suffix}")
endfunction()
cmake_language(DEFER CALL add_native_probes)
