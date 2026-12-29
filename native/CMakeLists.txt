cmake_minimum_required(VERSION 3.20)
project(ipa_runner LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Third-party sources live outside the source tree (see native/README.md).
set(IPA_DEPS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../.build/native-deps" CACHE PATH "dynarmic, boost and miniz")
set(IPA_DYNARMIC_DIR "${IPA_DEPS_DIR}/dynarmic-a41c380" CACHE PATH "")
set(IPA_BOOST_DIR "${IPA_DEPS_DIR}/boost_1_86_0" CACHE PATH "")
set(IPA_MINIZ_DIR "${IPA_DEPS_DIR}/miniz" CACHE PATH "")

if (MSVC)
    # Symbols for --profile and crash dumps; code generation is unchanged.
    add_compile_options(/Zi)
    add_link_options(/DEBUG /OPT:REF /OPT:ICF)
endif()

# dynarmic: A64 frontend only, bundled externals, header-only Boost.
set(DYNARMIC_FRONTENDS "A64" CACHE STRING "" FORCE)
set(DYNARMIC_TESTS OFF CACHE BOOL "" FORCE)
set(DYNARMIC_USE_BUNDLED_EXTERNALS ON CACHE BOOL "" FORCE)
set(DYNARMIC_WARNINGS_AS_ERRORS OFF CACHE BOOL "" FORCE)
set(DYNARMIC_USE_PRECOMPILED_HEADERS OFF CACHE BOOL "" FORCE)
set(Boost_INCLUDE_DIR "${IPA_BOOST_DIR}" CACHE PATH "" FORCE)
set(BOOST_ROOT "${IPA_BOOST_DIR}" CACHE PATH "" FORCE)
add_subdirectory("${IPA_DYNARMIC_DIR}" dynarmic EXCLUDE_FROM_ALL)

add_library(ipa_miniz STATIC "${IPA_MINIZ_DIR}/miniz.c")
target_include_directories(ipa_miniz PUBLIC "${IPA_MINIZ_DIR}")
target_compile_definitions(ipa_miniz PUBLIC MINIZ_NO_ZLIB_COMPATIBLE_NAMES _CRT_SECURE_NO_WARNINGS)

add_executable(ipa-runner
    src/main.cpp
    src/guest_memory.cpp
    src/file_page.cpp
    src/data_file.cpp
    src/macho.cpp
    src/bundle.cpp
    src/inflate.cpp
    src/loader.cpp
    src/hle.cpp
    src/heap.cpp
    src/cpu.cpp
    src/profiler.cpp
    src/translations.cpp
    src/precompile_app.cpp
    src/guest_process.cpp
    src/libsystem.cpp
    src/dyld_cache.cpp
    src/shared_cache.cpp
    src/commpage.cpp
    src/feature_flags.cpp
    src/quiescence.cpp
    src/kernel.cpp
    src/launchd_domain.cpp
    src/service_history.cpp
    src/mig.cpp
    src/iosurface.cpp
    src/shared_event.cpp
    src/device_tree.cpp
    src/surface_memory.cpp
    src/cf_plist.cpp
    src/vt_paravirt.cpp
    src/media_decoder.cpp
    src/media_encoder.cpp
    src/vt_encode.cpp
    src/bsd.cpp
    src/ulock.cpp
    src/wait_set.cpp
    src/ipc_mutex.cpp
    src/psynch_condition.cpp
    src/psynch_rwlock.cpp
    src/workqueue.cpp
    src/kqueue.cpp
    src/exec.cpp
    src/kernel_files.cpp
    src/power_sources.cpp
    src/key_store.cpp
    src/host_names.cpp
    src/alert.cpp
    src/photo_library.cpp
    src/photo_bridge.cpp
    src/kernel_aio.cpp
    src/data_volume.cpp
    src/file_locks.cpp
    src/file_poll.cpp
    src/network_calls.cpp
    src/socket_attribution.cpp
    src/interface_ioctl.cpp
    src/multicast.cpp
    src/socket_options.cpp
    src/multipath.cpp
    src/signals.cpp
    src/process_calls.cpp
    src/network_control.cpp
    src/socket_kinds_info.cpp
    src/route_socket.cpp
    src/local_stream.cpp
    src/local_socket_calls.cpp
    src/dns_service.cpp
    src/mdns.cpp
    src/host_network.cpp
    src/network_interfaces.cpp
    src/necp_network.cpp
    src/thread_switch.cpp
    src/host_calendar.cpp
    src/sandbox_user_state.cpp
    src/necp_client.cpp
    src/root_volume.cpp
    src/bridge.cpp
    src/display_settings.cpp
    src/device_settings.cpp
    src/dyld_pager.cpp
    src/code_signature.cpp
    src/entitlements.cpp
    src/cms_agility.cpp
)
target_link_libraries(ipa-runner PRIVATE dynarmic ipa_miniz)
set(IPA_RUNNER_OUTPUT_NAME "ipa-runner" CACHE STRING "Runner filename for staged builds")
set_target_properties(ipa-runner PROPERTIES OUTPUT_NAME "${IPA_RUNNER_OUTPUT_NAME}")
if (WIN32)
    foreach(sdk_file D3D12Core.dll d3d12SDKLayers.dll LICENSE.txt LICENSE-CODE.txt)
        configure_file("${IPA_DEPS_DIR}/agility-1.614.1/${sdk_file}" "D3D12/${sdk_file}" COPYONLY)
    endforeach()
    foreach(warp_file d3d10warp.dll LICENSE.TXT "distributable files.txt")
        configure_file("${IPA_DEPS_DIR}/warp-1.0.23/${warp_file}" "WARP/${warp_file}" COPYONLY)
    endforeach()
    target_sources(ipa-runner PRIVATE src/d3d12_sdk.cpp src/audio_input.cpp src/microphone.cpp
                   src/camera.cpp src/camera_prompt.cpp src/camera_frame.cpp src/camera_mf.cpp)
    target_sources(ipa-runner PRIVATE src/render_window.cpp src/window_input.cpp src/window_drop.cpp src/key_map.cpp src/key_overlay.cpp src/vendor_identifier.cpp src/device_identity.cpp src/keychain.cpp src/certificate_trust.cpp src/process_clock.cpp src/task_statistics.cpp src/vm_queries.cpp src/audio_output.cpp src/ioaudio2.cpp src/open_link.cpp src/file_picker.cpp)
    target_link_libraries(ipa-runner PRIVATE gdiplus delayimp)
    target_link_options(ipa-runner PRIVATE /DELAYLOAD:gdiplus.dll)
    set(IPA_PVR_DIR "${IPA_DEPS_DIR}/powervr-63f0098")
    set(detex_dir "${IPA_DEPS_DIR}/detex-cab1158")
    add_library(ipa_etc STATIC src/etc.cpp "${detex_dir}/decompress-eac.c" "${detex_dir}/decompress-etc.c" "${detex_dir}/clamp.c")
    target_include_directories(ipa_etc PRIVATE "${detex_dir}")
    if(MSVC AND NOT CMAKE_C_COMPILER_ID MATCHES "Clang")
        target_compile_options(ipa_etc PRIVATE "/FI${CMAKE_CURRENT_SOURCE_DIR}/src/detex_msvc.h")
    endif()
    add_library(ipa_d3d12 STATIC src/d3d12_surface.cpp src/d3d12_overlay.cpp src/d3d12_metal.cpp src/d3d12_pipeline.cpp src/d3d12_draw.cpp src/d3d12_texture.cpp src/astc.cpp src/bc7_encode.cpp "${IPA_PVR_DIR}/PVRTDecompress.cpp")
    set_source_files_properties(src/bc7_encode.cpp PROPERTIES COMPILE_OPTIONS "/arch:AVX2") # behind bc7_available()
    set(IPA_ASTC_DIR "${IPA_DEPS_DIR}/astc-encoder-5.3.0")
    file(GLOB astc_sources CONFIGURE_DEPENDS "${IPA_ASTC_DIR}/*.cpp")
    add_library(ipa_astc STATIC ${astc_sources})
    target_include_directories(ipa_astc PUBLIC "${IPA_ASTC_DIR}")
    target_compile_definitions(ipa_astc PUBLIC ASTCENC_DECOMPRESS_ONLY PRIVATE ASTCENC_SSE=41 ASTCENC_AVX=0 ASTCENC_POPCNT=1 ASTCENC_F16C=0 ASTCENC_NEON=0 ASTCENC_SVE=0)
    target_link_libraries(ipa_d3d12 PRIVATE ipa_astc ipa_etc)
    target_include_directories(ipa_d3d12 PRIVATE "${IPA_PVR_DIR}")
    target_include_directories(ipa_d3d12 PUBLIC src)
    option(IPA_EMBED_D3D12_OVERLAY_SHADERS "Compile fixed D3D12 compositor shaders at build time" ON)
    if(IPA_EMBED_D3D12_OVERLAY_SHADERS AND NOT CMAKE_CROSSCOMPILING)
        add_executable(ipa_overlay_shader_builder EXCLUDE_FROM_ALL tools/d3d12_overlay_bytecode.cpp)
        target_include_directories(ipa_overlay_shader_builder PRIVATE src)
        target_link_libraries(ipa_overlay_shader_builder PRIVATE d3dcompiler)
        set(overlay_generated "${CMAKE_CURRENT_BINARY_DIR}/generated")
        set(overlay_bytecode "${overlay_generated}/ipa_overlay_bytecode.h")
        add_custom_command(
            OUTPUT "${overlay_bytecode}"
            COMMAND "${CMAKE_COMMAND}" -E make_directory "${overlay_generated}"
            COMMAND $<TARGET_FILE:ipa_overlay_shader_builder> "${overlay_bytecode}"
            DEPENDS ipa_overlay_shader_builder "${CMAKE_CURRENT_SOURCE_DIR}/src/d3d12_overlay_hlsl.h"
            COMMENT "Compiling built-in D3D12 overlay shaders"
            VERBATIM
        )
        target_sources(ipa_d3d12 PRIVATE "${overlay_bytecode}")
        target_include_directories(ipa_d3d12 PRIVATE "${overlay_generated}")
        target_compile_definitions(ipa_d3d12 PRIVATE IPA_EMBED_D3D12_OVERLAY_SHADERS=1)

        # Audit the fixed in-project shader compiler recipe and reflected ABI on CPU.
        set(overlay_abi_dir "${CMAKE_CURRENT_BINARY_DIR}/overlay_abi_probe")
        set(overlay_abi_header "${overlay_abi_dir}/ipa_overlay_bytecode.h")
        add_custom_command(
            OUTPUT "${overlay_abi_header}"
            COMMAND "${CMAKE_COMMAND}" -E make_directory "${overlay_abi_dir}"
            COMMAND $<TARGET_FILE:ipa_overlay_shader_builder> "${overlay_abi_header}"
            DEPENDS ipa_overlay_shader_builder "${CMAKE_CURRENT_SOURCE_DIR}/src/d3d12_overlay_hlsl.h"
            COMMENT "Generating probe-private overlay bytecode"
            VERBATIM
        )
        add_executable(overlay-shader-abi-cpu-probe EXCLUDE_FROM_ALL ../tests/overlay_shader_abi_cpu.cpp "${overlay_abi_header}")
        set_target_properties(overlay-shader-abi-cpu-probe PROPERTIES OUTPUT_NAME "overlay-shader-abi-cpu-probe${IPA_VM_PROBE_SUFFIX}")
        target_compile_features(overlay-shader-abi-cpu-probe PRIVATE cxx_std_20)
        target_include_directories(overlay-shader-abi-cpu-probe PRIVATE src "${overlay_abi_dir}")
        target_compile_options(overlay-shader-abi-cpu-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
        target_compile_definitions(overlay-shader-abi-cpu-probe PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
        target_link_libraries(overlay-shader-abi-cpu-probe PRIVATE d3dcompiler dxguid)

    endif()

    # Serializer/deserializer only; no render adapter or device creation.
    add_executable(overlay-root-layout-cpu-probe EXCLUDE_FROM_ALL ../tests/overlay_root_layout_cpu.cpp)
    set_target_properties(overlay-root-layout-cpu-probe PROPERTIES OUTPUT_NAME "overlay-root-layout-cpu-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(overlay-root-layout-cpu-probe PRIVATE cxx_std_20)
    target_include_directories(overlay-root-layout-cpu-probe PRIVATE src)
    target_compile_options(overlay-root-layout-cpu-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(overlay-root-layout-cpu-probe PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
    target_link_libraries(overlay-root-layout-cpu-probe PRIVATE d3d12)

    # Fake descriptor writer; no D3D12 runtime dependency.
    add_executable(overlay-srv-table-cpu-probe EXCLUDE_FROM_ALL ../tests/overlay_srv_table_cpu.cpp)
    set_target_properties(overlay-srv-table-cpu-probe PROPERTIES OUTPUT_NAME "overlay-srv-table-cpu-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(overlay-srv-table-cpu-probe PRIVATE cxx_std_20)
    target_include_directories(overlay-srv-table-cpu-probe PRIVATE src)
    target_compile_options(overlay-srv-table-cpu-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(overlay-srv-table-cpu-probe PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)

    # Preflight all ordinary overlay bitmap metadata before renderer mutation.
    add_executable(overlay-bitmap-preflight-cpu-probe EXCLUDE_FROM_ALL ../tests/overlay_bitmap_preflight_cpu.cpp)
    set_target_properties(overlay-bitmap-preflight-cpu-probe PROPERTIES OUTPUT_NAME "overlay-bitmap-preflight-cpu-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(overlay-bitmap-preflight-cpu-probe PRIVATE cxx_std_20)
    target_include_directories(overlay-bitmap-preflight-cpu-probe PRIVATE src)
    target_compile_options(overlay-bitmap-preflight-cpu-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(overlay-bitmap-preflight-cpu-probe PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)

    # Owned row buffer/mapping callback only; no D3D runtime/device.
    add_executable(overlay-upload-transaction-cpu-probe EXCLUDE_FROM_ALL ../tests/overlay_upload_transaction_cpu.cpp)
    set_target_properties(overlay-upload-transaction-cpu-probe PROPERTIES OUTPUT_NAME "overlay-upload-transaction-cpu-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(overlay-upload-transaction-cpu-probe PRIVATE cxx_std_20)
    target_include_directories(overlay-upload-transaction-cpu-probe PRIVATE src)
    target_compile_options(overlay-upload-transaction-cpu-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(overlay-upload-transaction-cpu-probe PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)

    # Packed owned bitmap -> coverage -> dirty rows, all CPU bytes.
    add_executable(overlay-bitmap-coverage-cpu-probe EXCLUDE_FROM_ALL ../tests/overlay_bitmap_coverage_cpu.cpp)
    set_target_properties(overlay-bitmap-coverage-cpu-probe PROPERTIES OUTPUT_NAME "overlay-bitmap-coverage-cpu-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(overlay-bitmap-coverage-cpu-probe PRIVATE cxx_std_20)
    target_include_directories(overlay-bitmap-coverage-cpu-probe PRIVATE src)
    target_compile_options(overlay-bitmap-coverage-cpu-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(overlay-bitmap-coverage-cpu-probe PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
    # Owned CPU bitmap scissor geometry and pixel model, no command list.
    add_executable(overlay-scissor-cpu-probe EXCLUDE_FROM_ALL ../tests/overlay_bitmap_scissor_cpu.cpp)
    set_target_properties(overlay-scissor-cpu-probe PROPERTIES OUTPUT_NAME "overlay-scissor-cpu-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(overlay-scissor-cpu-probe PRIVATE cxx_std_20)
    target_include_directories(overlay-scissor-cpu-probe PRIVATE src)
    target_compile_options(overlay-scissor-cpu-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(overlay-scissor-cpu-probe PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
    # Isolated native x64 CPU experiment. Never a production runtime path.
    add_executable(overlay-sse2-zero-block-cpu-probe EXCLUDE_FROM_ALL ../tests/overlay_sse2_zero_block_cpu.cpp)
    set_target_properties(overlay-sse2-zero-block-cpu-probe PROPERTIES OUTPUT_NAME "overlay-sse2-zero-block-cpu-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(overlay-sse2-zero-block-cpu-probe PRIVATE cxx_std_20)
    target_include_directories(overlay-sse2-zero-block-cpu-probe PRIVATE src)
    target_compile_options(overlay-sse2-zero-block-cpu-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(overlay-sse2-zero-block-cpu-probe PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
    # Owned alternative rectangle model, never linked into the renderer.
    add_executable(bitmap-disjoint-upload-cpu-probe EXCLUDE_FROM_ALL ../tests/bitmap_disjoint_upload_cpu.cpp)
    set_target_properties(bitmap-disjoint-upload-cpu-probe PROPERTIES OUTPUT_NAME "bitmap-disjoint-upload-cpu-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(bitmap-disjoint-upload-cpu-probe PRIVATE cxx_std_20)
    target_include_directories(bitmap-disjoint-upload-cpu-probe PRIVATE src)
    target_compile_options(bitmap-disjoint-upload-cpu-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(bitmap-disjoint-upload-cpu-probe PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
    # Independent owned CPU staging performance experiment; no device/command-list path.
    add_executable(bitmap-disjoint-copy-ab-cpu-probe EXCLUDE_FROM_ALL ../tests/bitmap_disjoint_copy_ab.cpp)
    set_target_properties(bitmap-disjoint-copy-ab-cpu-probe PROPERTIES OUTPUT_NAME "bitmap-disjoint-copy-ab-cpu-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(bitmap-disjoint-copy-ab-cpu-probe PRIVATE cxx_std_20)
    target_include_directories(bitmap-disjoint-copy-ab-cpu-probe PRIVATE src)
    target_compile_options(bitmap-disjoint-copy-ab-cpu-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(bitmap-disjoint-copy-ab-cpu-probe PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
    # Ordinary overlay output-merger fields and generated CPU color math.
    add_executable(overlay-blend-cpu-probe EXCLUDE_FROM_ALL ../tests/overlay_blend_cpu.cpp)
    set_target_properties(overlay-blend-cpu-probe PROPERTIES OUTPUT_NAME "overlay-blend-cpu-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(overlay-blend-cpu-probe PRIVATE cxx_std_20)
    target_include_directories(overlay-blend-cpu-probe PRIVATE src)
    target_compile_options(overlay-blend-cpu-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(overlay-blend-cpu-probe PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)

    # Owned presentation metadata and a recorder model; no D3D runtime/device.
    add_executable(present-overlay-preflight-cpu-probe EXCLUDE_FROM_ALL ../tests/present_overlay_preflight_cpu.cpp)
    set_target_properties(present-overlay-preflight-cpu-probe PROPERTIES OUTPUT_NAME "present-overlay-preflight-cpu-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(present-overlay-preflight-cpu-probe PRIVATE cxx_std_20)
    target_include_directories(present-overlay-preflight-cpu-probe PRIVATE src)
    target_compile_options(present-overlay-preflight-cpu-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(present-overlay-preflight-cpu-probe PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)

    # Candidate-only zero-band coverage measurement on owned CPU RGBA buffers.
    add_executable(overlay-zero-band-cpu-probe EXCLUDE_FROM_ALL ../tests/overlay_zero_band_cpu.cpp)
    set_target_properties(overlay-zero-band-cpu-probe PROPERTIES OUTPUT_NAME "overlay-zero-band-cpu-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(overlay-zero-band-cpu-probe PRIVATE cxx_std_20)
    target_include_directories(overlay-zero-band-cpu-probe PRIVATE src)
    target_compile_options(overlay-zero-band-cpu-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(overlay-zero-band-cpu-probe PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)

    # Owned heap/slot tokens, no descriptor COM calls or graphics runtime.
    add_executable(overlay-heap-transaction-cpu-probe EXCLUDE_FROM_ALL ../tests/overlay_heap_transaction_cpu.cpp)
    set_target_properties(overlay-heap-transaction-cpu-probe PROPERTIES OUTPUT_NAME "overlay-heap-transaction-cpu-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(overlay-heap-transaction-cpu-probe PRIVATE cxx_std_20)
    target_include_directories(overlay-heap-transaction-cpu-probe PRIVATE src)
    target_compile_options(overlay-heap-transaction-cpu-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(overlay-heap-transaction-cpu-probe PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)

    # Owned pitched RGBA rows and a local buffer-to-texture command model.
    add_executable(overlay-copy-footprint-cpu-probe EXCLUDE_FROM_ALL ../tests/overlay_copy_footprint_cpu.cpp)
    set_target_properties(overlay-copy-footprint-cpu-probe PROPERTIES OUTPUT_NAME "overlay-copy-footprint-cpu-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(overlay-copy-footprint-cpu-probe PRIVATE cxx_std_20)
    target_include_directories(overlay-copy-footprint-cpu-probe PRIVATE src)
    target_compile_options(overlay-copy-footprint-cpu-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(overlay-copy-footprint-cpu-probe PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)

    # Owned backdrop geometry/copy projection; no graphics runtime.
    add_executable(backdrop-region-cpu-probe EXCLUDE_FROM_ALL ../tests/backdrop_region_cpu.cpp)
    set_target_properties(backdrop-region-cpu-probe PROPERTIES OUTPUT_NAME "backdrop-region-cpu-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(backdrop-region-cpu-probe PRIVATE cxx_std_20)
    target_include_directories(backdrop-region-cpu-probe PRIVATE src)
    target_compile_options(backdrop-region-cpu-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(backdrop-region-cpu-probe PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
    # Ordinary backdrop display-panel math, not a backdrop render.
    add_executable(backdrop-panel-cpu-probe EXCLUDE_FROM_ALL ../tests/backdrop_panel_cpu.cpp)
    set_target_properties(backdrop-panel-cpu-probe PROPERTIES OUTPUT_NAME "backdrop-panel-cpu-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(backdrop-panel-cpu-probe PRIVATE cxx_std_20)
    target_include_directories(backdrop-panel-cpu-probe PRIVATE src)
    target_compile_options(backdrop-panel-cpu-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(backdrop-panel-cpu-probe PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)

    # Owned scalar sampler model, actual CPU weights and test-only ROI.
    add_executable(backdrop-support-cpu-probe EXCLUDE_FROM_ALL ../tests/backdrop_support_cpu.cpp)
    set_target_properties(backdrop-support-cpu-probe PROPERTIES OUTPUT_NAME "backdrop-support-cpu-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(backdrop-support-cpu-probe PRIVATE cxx_std_20)
    target_include_directories(backdrop-support-cpu-probe PRIVATE src)
    target_compile_options(backdrop-support-cpu-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(backdrop-support-cpu-probe PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)

    # Owned separate backdrop pass windows; no production enablement.
    add_executable(backdrop-split-windows-cpu-probe EXCLUDE_FROM_ALL ../tests/backdrop_split_windows_cpu.cpp)
    set_target_properties(backdrop-split-windows-cpu-probe PROPERTIES OUTPUT_NAME "backdrop-split-windows-cpu-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(backdrop-split-windows-cpu-probe PRIVATE cxx_std_20)
    target_include_directories(backdrop-split-windows-cpu-probe PRIVATE src)
    target_compile_options(backdrop-split-windows-cpu-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(backdrop-split-windows-cpu-probe PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)

    # Owned output dimensions and explicit optional transfer estimates.
    add_executable(surface-resize-capacity-cpu-probe EXCLUDE_FROM_ALL ../tests/surface_resize_capacity_cpu.cpp)
    set_target_properties(surface-resize-capacity-cpu-probe PROPERTIES OUTPUT_NAME "surface-resize-capacity-cpu-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(surface-resize-capacity-cpu-probe PRIVATE cxx_std_20)
    target_include_directories(surface-resize-capacity-cpu-probe PRIVATE src)
    target_compile_options(surface-resize-capacity-cpu-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(surface-resize-capacity-cpu-probe PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
    # Host surface completion decisions with test callbacks only.
    add_executable(surface-fence-cpu-probe EXCLUDE_FROM_ALL ../tests/surface_fence_completion_cpu.cpp)
    set_target_properties(surface-fence-cpu-probe PROPERTIES OUTPUT_NAME "surface-fence-cpu-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(surface-fence-cpu-probe PRIVATE cxx_std_20)
    target_include_directories(surface-fence-cpu-probe PRIVATE src)
    target_compile_options(surface-fence-cpu-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    # Full ordinary present-plan CPU model; no window, event or D3D commands.
    add_executable(owned-present-pipeline-cpu-probe EXCLUDE_FROM_ALL ../tests/owned_present_pipeline_cpu.cpp)
    set_target_properties(owned-present-pipeline-cpu-probe PROPERTIES OUTPUT_NAME "owned-present-pipeline-cpu-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(owned-present-pipeline-cpu-probe PRIVATE cxx_std_20)
    target_include_directories(owned-present-pipeline-cpu-probe PRIVATE src)
    target_compile_options(owned-present-pipeline-cpu-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(owned-present-pipeline-cpu-probe PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
    # Presentation extent calculation with generated CPU display/drawable dimensions.
    add_executable(present-extent-cpu-probe EXCLUDE_FROM_ALL ../tests/present_output_extent_cpu.cpp)
    set_target_properties(present-extent-cpu-probe PROPERTIES OUTPUT_NAME "present-extent-cpu-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(present-extent-cpu-probe PRIVATE cxx_std_20)
    target_include_directories(present-extent-cpu-probe PRIVATE src)
    target_compile_options(present-extent-cpu-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(present-extent-cpu-probe PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)

    # Owned parent resize proposals, no window or input APIs.
    add_executable(window-aspect-resize-cpu-probe EXCLUDE_FROM_ALL ../tests/window_aspect_resize_cpu.cpp)
    set_target_properties(window-aspect-resize-cpu-probe PROPERTIES OUTPUT_NAME "window-aspect-resize-cpu-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(window-aspect-resize-cpu-probe PRIVATE cxx_std_20)
    target_include_directories(window-aspect-resize-cpu-probe PRIVATE src)
    target_compile_options(window-aspect-resize-cpu-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(window-aspect-resize-cpu-probe PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)

    # Owned IOAudio2 telemetry and PCM frame bytes; no audio runtime or device.
    add_executable(audio-cycle-levels-cpu-probe EXCLUDE_FROM_ALL ../tests/audio_cycle_levels_cpu.cpp)
    set_target_properties(audio-cycle-levels-cpu-probe PROPERTIES OUTPUT_NAME "audio-cycle-levels-cpu-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(audio-cycle-levels-cpu-probe PRIVATE cxx_std_20)
    target_include_directories(audio-cycle-levels-cpu-probe PRIVATE src)
    target_compile_options(audio-cycle-levels-cpu-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(audio-cycle-levels-cpu-probe PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)

    # Candidate-only SSE2 level math, no PCM changes and no audio runtime.
    add_executable(audio-levels-sse2-cpu-probe EXCLUDE_FROM_ALL ../tests/audio_levels_sse2_cpu.cpp)
    set_target_properties(audio-levels-sse2-cpu-probe PROPERTIES OUTPUT_NAME "audio-levels-sse2-cpu-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(audio-levels-sse2-cpu-probe PRIVATE cxx_std_20)
    target_include_directories(audio-levels-sse2-cpu-probe PRIVATE src)
    target_compile_options(audio-levels-sse2-cpu-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(audio-levels-sse2-cpu-probe PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
    # Owned raw audio telemetry only, with per-process x64 FP settings.
    add_executable(audio-levels-denorm-cpu-probe EXCLUDE_FROM_ALL ../tests/audio_levels_denorm_cpu.cpp)
    set_target_properties(audio-levels-denorm-cpu-probe PROPERTIES OUTPUT_NAME "audio-levels-denorm-cpu-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(audio-levels-denorm-cpu-probe PRIVATE cxx_std_20)
    target_include_directories(audio-levels-denorm-cpu-probe PRIVATE src)
    target_compile_options(audio-levels-denorm-cpu-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus /fp:strict)
    target_compile_definitions(audio-levels-denorm-cpu-probe PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)

    # Same owned dispatch fixture with default and compile-time scalar paths.
    foreach(audio_levels_target IN ITEMS audio-levels-dispatch-cpu-probe audio-levels-dispatch-scalar-cpu-probe)
        add_executable(${audio_levels_target} EXCLUDE_FROM_ALL ../tests/audio_levels_dispatch_cpu.cpp)
        set_target_properties(${audio_levels_target} PROPERTIES OUTPUT_NAME "${audio_levels_target}${IPA_VM_PROBE_SUFFIX}")
        target_compile_features(${audio_levels_target} PRIVATE cxx_std_20)
        target_include_directories(${audio_levels_target} PRIVATE src)
        target_compile_options(${audio_levels_target} PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
        target_compile_definitions(${audio_levels_target} PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS IPA_AUDIO_LEVELS_ROUTE_TEST_COUNTS=1)
    endforeach()
    target_compile_definitions(audio-levels-dispatch-scalar-cpu-probe PRIVATE IPA_AUDIO_LEVELS_FORCE_SCALAR=1)

    add_executable(audio-cycle-levels-scalar-cpu-probe EXCLUDE_FROM_ALL ../tests/audio_cycle_levels_cpu.cpp)
    set_target_properties(audio-cycle-levels-scalar-cpu-probe PROPERTIES OUTPUT_NAME "audio-cycle-levels-scalar-cpu-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(audio-cycle-levels-scalar-cpu-probe PRIVATE cxx_std_20)
    target_include_directories(audio-cycle-levels-scalar-cpu-probe PRIVATE src)
    target_compile_options(audio-cycle-levels-scalar-cpu-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(audio-cycle-levels-scalar-cpu-probe PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS IPA_AUDIO_LEVELS_FORCE_SCALAR=1)

    # Owned audio timeline diagnostics in both production dispatch configurations.
    foreach(audio_boundary_target IN ITEMS audio-cycle-boundaries-cpu-probe audio-cycle-boundaries-scalar-cpu-probe)
        add_executable(${audio_boundary_target} EXCLUDE_FROM_ALL ../tests/audio_cycle_boundaries_cpu.cpp)
        set_target_properties(${audio_boundary_target} PROPERTIES OUTPUT_NAME "${audio_boundary_target}${IPA_VM_PROBE_SUFFIX}")
        target_compile_features(${audio_boundary_target} PRIVATE cxx_std_20)
        target_include_directories(${audio_boundary_target} PRIVATE src)
        target_compile_options(${audio_boundary_target} PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
        target_compile_definitions(${audio_boundary_target} PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
    endforeach()
    target_compile_definitions(audio-cycle-boundaries-scalar-cpu-probe PRIVATE IPA_AUDIO_LEVELS_FORCE_SCALAR=1)





    target_link_libraries(ipa_d3d12 PUBLIC d3d12 dxgi d3dcompiler bcrypt)
    add_executable(d3d12-surface-probe ../samples/host/d3d12_surface.cpp src/guest_memory.cpp src/file_page.cpp)
    set(IPA_SURFACE_PROBE_NAME "d3d12-surface-probe" CACHE STRING "Surface probe filename for staged builds")
    set_target_properties(d3d12-surface-probe PROPERTIES OUTPUT_NAME "${IPA_SURFACE_PROBE_NAME}")
    target_sources(d3d12-surface-probe PRIVATE src/d3d12_sdk.cpp)
    target_link_libraries(d3d12-surface-probe PRIVATE onecore)
    target_link_libraries(d3d12-surface-probe PRIVATE ipa_d3d12)
    target_link_libraries(ipa-runner PRIVATE bcrypt crypt32 winsqlite3 onecore ipa_d3d12 dbghelp winmm avrt ole32 ws2_32 iphlpapi dnsapi mfplat mfuuid)
    add_executable(trust-cache-probe ../samples/host/trust_cache.cpp src/code_signature.cpp src/cms_agility.cpp
                   src/entitlements.cpp src/cf_plist.cpp src/macho.cpp)
    target_include_directories(trust-cache-probe PRIVATE src "${IPA_BOOST_DIR}")
    target_compile_options(trust-cache-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(trust-cache-probe PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX)
    target_link_libraries(trust-cache-probe PRIVATE bcrypt crypt32)
    add_executable(cache-cow-probe ../samples/host/cache_cow.cpp src/guest_memory.cpp src/file_page.cpp
                   src/shared_cache.cpp src/commpage.cpp src/dyld_cache.cpp src/code_signature.cpp src/cms_agility.cpp
                   src/entitlements.cpp src/cf_plist.cpp src/macho.cpp)
    set(IPA_CACHE_PROBE_NAME "cache-cow-probe" CACHE STRING "Shared region test executable for staged builds")
    set_target_properties(cache-cow-probe PROPERTIES OUTPUT_NAME "${IPA_CACHE_PROBE_NAME}")
    target_include_directories(cache-cow-probe PRIVATE src "${IPA_BOOST_DIR}")
    target_compile_options(cache-cow-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(cache-cow-probe PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX)
    target_link_libraries(cache-cow-probe PRIVATE bcrypt crypt32 psapi onecore)
    add_executable(sparse-vm-probe ../samples/host/sparse_vm.cpp src/guest_memory.cpp src/file_page.cpp)
    target_include_directories(sparse-vm-probe PRIVATE src)
    target_compile_options(sparse-vm-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(sparse-vm-probe PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX)
    target_link_libraries(sparse-vm-probe PRIVATE psapi onecore)
    add_executable(jit-placement-probe ../samples/host/jit_placement.cpp src/guest_memory.cpp src/file_page.cpp)
    target_include_directories(jit-placement-probe PRIVATE src)
    target_compile_options(jit-placement-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(jit-placement-probe PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX)
    target_link_libraries(jit-placement-probe PRIVATE psapi onecore)
    add_executable(memory-entry-probe ../samples/host/memory_entry.cpp src/guest_memory.cpp src/file_page.cpp)
    target_include_directories(memory-entry-probe PRIVATE src)
    target_compile_options(memory-entry-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(memory-entry-probe PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX)
    target_link_libraries(memory-entry-probe PRIVATE psapi onecore)
    add_executable(surface-cache-probe ../samples/host/surface_cache.cpp src/surface_memory.cpp src/guest_memory.cpp src/file_page.cpp)
    target_include_directories(surface-cache-probe PRIVATE src)
    target_compile_options(surface-cache-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(surface-cache-probe PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX)
    target_link_libraries(surface-cache-probe PRIVATE psapi onecore)
    set(IPA_VM_PROBE_SUFFIX "" CACHE STRING "Suffix for staged memory probes")
    add_executable(audio-burst-probe ../samples/host/audio_burst.cpp src/audio_output.cpp src/guest_memory.cpp src/file_page.cpp)
    set_target_properties(audio-burst-probe PROPERTIES OUTPUT_NAME "audio-burst-probe${IPA_VM_PROBE_SUFFIX}")
    target_include_directories(audio-burst-probe PRIVATE src)
    target_compile_options(audio-burst-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(audio-burst-probe PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX)
    target_link_libraries(audio-burst-probe PRIVATE winmm ole32 psapi onecore)
    # Pure CPU fixture: intentionally does not open or link a system audio device.
    add_executable(audio-pcm-probe ../samples/host/audio_pcm.cpp)
    set_target_properties(audio-pcm-probe PROPERTIES OUTPUT_NAME "audio-pcm-probe${IPA_VM_PROBE_SUFFIX}")
    target_include_directories(audio-pcm-probe PRIVATE src)
    target_compile_options(audio-pcm-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(audio-pcm-probe PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX)
    option(IPA_AUDIO_PCM_TEST_FENV "Enable strict floating-point status checks only in the CPU PCM probe" OFF)
    if(IPA_AUDIO_PCM_TEST_FENV)
        target_compile_options(audio-pcm-probe PRIVATE /fp:strict)
        target_compile_definitions(audio-pcm-probe PRIVATE IPA_AUDIO_PCM_TEST_FENV=1)
    endif()
    # Independent synthetic composition, built only when explicitly requested.
    add_executable(audio-pcm-composition-probe EXCLUDE_FROM_ALL ../samples/host/audio_pcm_composition.cpp)
    set_target_properties(audio-pcm-composition-probe PROPERTIES OUTPUT_NAME "audio-pcm-composition-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(audio-pcm-composition-probe PRIVATE cxx_std_20)
    target_include_directories(audio-pcm-composition-probe PRIVATE src)
    target_compile_options(audio-pcm-composition-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(audio-pcm-composition-probe PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX)
    # Ordinary CPU buffer count planning plus fake packet writer. No playback endpoint.
    add_executable(audio-queue-budget-cpu-probe EXCLUDE_FROM_ALL ../tests/audio_queue_budget_cpu.cpp)
    set_target_properties(audio-queue-budget-cpu-probe PROPERTIES OUTPUT_NAME "audio-queue-budget-cpu-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(audio-queue-budget-cpu-probe PRIVATE cxx_std_20)
    target_include_directories(audio-queue-budget-cpu-probe PRIVATE src)
    target_compile_options(audio-queue-budget-cpu-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(audio-queue-budget-cpu-probe PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
    # Ordinary one-shot audio write stop ordering with owned callbacks only.
    add_executable(audio-write-gate-cpu-probe EXCLUDE_FROM_ALL ../tests/audio_write_gate_cpu.cpp)
    set_target_properties(audio-write-gate-cpu-probe PROPERTIES OUTPUT_NAME "audio-write-gate-cpu-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(audio-write-gate-cpu-probe PRIVATE cxx_std_20)
    target_include_directories(audio-write-gate-cpu-probe PRIVATE src)
    target_compile_options(audio-write-gate-cpu-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    # Ordinary direct writer and batched-owner selection with fake CPU PCM packets.
    add_executable(audio-direct-slot-cpu-probe EXCLUDE_FROM_ALL ../tests/audio_direct_slot_cpu.cpp)
    set_target_properties(audio-direct-slot-cpu-probe PROPERTIES OUTPUT_NAME "audio-direct-slot-cpu-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(audio-direct-slot-cpu-probe PRIVATE cxx_std_20)
    target_include_directories(audio-direct-slot-cpu-probe PRIVATE src)
    target_compile_options(audio-direct-slot-cpu-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    # Owned cross-component CPU/audio fake writer, never opens an endpoint.
    add_executable(owned-audio-pipeline-cpu-probe EXCLUDE_FROM_ALL ../tests/owned_audio_pipeline_cpu.cpp)
    set_target_properties(owned-audio-pipeline-cpu-probe PROPERTIES OUTPUT_NAME "owned-audio-pipeline-cpu-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(owned-audio-pipeline-cpu-probe PRIVATE cxx_std_20)
    target_include_directories(owned-audio-pipeline-cpu-probe PRIVATE src)
    target_compile_options(owned-audio-pipeline-cpu-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(owned-audio-pipeline-cpu-probe PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)

    # Real AudioOutput entry with independent WinMM symbols and program-owned events only.
    add_executable(owned-audio-reopen-win-stub-probe EXCLUDE_FROM_ALL ../tests/owned_audio_reopen_win_stub.cpp)
    set_target_properties(owned-audio-reopen-win-stub-probe PROPERTIES OUTPUT_NAME "owned-audio-reopen-win-stub-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(owned-audio-reopen-win-stub-probe PRIVATE cxx_std_20)
    target_compile_options(owned-audio-reopen-win-stub-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus /Gy)
    target_compile_definitions(owned-audio-reopen-win-stub-probe PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
    target_link_options(owned-audio-reopen-win-stub-probe PRIVATE /OPT:REF)
    target_link_libraries(owned-audio-reopen-win-stub-probe PRIVATE ole32)

    # Production vnode/SQLite volume, with a probe-local fault at the file-writer call.
    add_executable(owned-data-volume-win-probe EXCLUDE_FROM_ALL ../tests/owned_data_volume_win.cpp
        src/data_volume.cpp src/cf_plist.cpp)
    set_target_properties(owned-data-volume-win-probe PROPERTIES OUTPUT_NAME "owned-data-volume-win-probe${IPA_VM_PROBE_SUFFIX}")
    target_include_directories(owned-data-volume-win-probe PRIVATE src "${IPA_BOOST_DIR}" "${IPA_DYNARMIC_DIR}/src")
    target_compile_options(owned-data-volume-win-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus /Gy)
    target_compile_definitions(owned-data-volume-win-probe PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS IPA_OWNED_DATA_VOLUME_PROBE=1)
    target_link_libraries(owned-data-volume-win-probe PRIVATE winsqlite3 bcrypt)

    # Encode self-generated NV12 in system memory, then use the production host decoder.
    add_executable(owned-h264-lifecycle-win-probe EXCLUDE_FROM_ALL ../tests/owned_h264_lifecycle_win.cpp src/media_decoder.cpp)
    set_target_properties(owned-h264-lifecycle-win-probe PROPERTIES OUTPUT_NAME "owned-h264-lifecycle-win-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(owned-h264-lifecycle-win-probe PRIVATE cxx_std_20)
    target_include_directories(owned-h264-lifecycle-win-probe PRIVATE src)
    target_compile_options(owned-h264-lifecycle-win-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(owned-h264-lifecycle-win-probe PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
    target_link_libraries(owned-h264-lifecycle-win-probe PRIVATE mfplat mfuuid ole32)

    # Exercise the real host video worker with an in-memory receiver and own media.
    add_executable(owned-vt-session-win-probe EXCLUDE_FROM_ALL ../tests/owned_vt_session_win.cpp src/media_decoder.cpp src/media_encoder.cpp src/vt_encode.cpp src/cf_plist.cpp src/ipc_mutex.cpp)
    set_target_properties(owned-vt-session-win-probe PROPERTIES OUTPUT_NAME "owned-vt-session-win-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(owned-vt-session-win-probe PRIVATE cxx_std_20)
    target_include_directories(owned-vt-session-win-probe PRIVATE src "${IPA_BOOST_DIR}" "${IPA_DYNARMIC_DIR}/src")
    target_compile_options(owned-vt-session-win-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus /Gy)
    target_compile_definitions(owned-vt-session-win-probe PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
    target_link_libraries(owned-vt-session-win-probe PRIVATE mfplat mfuuid ole32)

    # Shared host controller for the ordinary A/V stop and reopen fixture.
    add_executable(owned-av-session-win-probe EXCLUDE_FROM_ALL ../tests/owned_vt_session_win.cpp
        ../tests/owned_audio_reopen_win_stub.cpp src/media_decoder.cpp src/media_encoder.cpp src/vt_encode.cpp src/cf_plist.cpp src/ipc_mutex.cpp)
    set_target_properties(owned-av-session-win-probe PROPERTIES OUTPUT_NAME "owned-av-session-win-probe${IPA_VM_PROBE_SUFFIX}")
    target_include_directories(owned-av-session-win-probe PRIVATE src "${IPA_BOOST_DIR}" "${IPA_DYNARMIC_DIR}/src")
    target_compile_options(owned-av-session-win-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus /Gy)
    target_compile_definitions(owned-av-session-win-probe PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS IPA_OWNED_AV_JOURNEY=1)
    target_link_libraries(owned-av-session-win-probe PRIVATE mfplat mfuuid ole32)





    # Owned threads and synthetic clock ticks only; no audio adapter or device import.
    add_executable(audio-clock-thread-cpu-probe EXCLUDE_FROM_ALL ../tests/audio_clock_threads.cpp)
    set_target_properties(audio-clock-thread-cpu-probe PROPERTIES OUTPUT_NAME "audio-clock-thread-cpu-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(audio-clock-thread-cpu-probe PRIVATE cxx_std_20)
    target_include_directories(audio-clock-thread-cpu-probe PRIVATE src)
    target_compile_options(audio-clock-thread-cpu-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(audio-clock-thread-cpu-probe PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX)

    # Real monotonic wait_until on private threads; no audio adapter or device.
    add_executable(audio-clock-real-wait-cpu-probe EXCLUDE_FROM_ALL ../tests/audio_clock_real_wait.cpp)
    set_target_properties(audio-clock-real-wait-cpu-probe PROPERTIES OUTPUT_NAME "audio-clock-real-wait-cpu-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(audio-clock-real-wait-cpu-probe PRIVATE cxx_std_20)
    target_include_directories(audio-clock-real-wait-cpu-probe PRIVATE src)
    target_compile_options(audio-clock-real-wait-cpu-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(audio-clock-real-wait-cpu-probe PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX)

    # Isolated private timer stop/race regression. No audio/draw adapter.
    add_executable(audio-timer-stop-race-cpu-probe EXCLUDE_FROM_ALL ../tests/audio_timer_stop_race.cpp)
    set_target_properties(audio-timer-stop-race-cpu-probe PROPERTIES OUTPUT_NAME "audio-timer-stop-race-cpu-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(audio-timer-stop-race-cpu-probe PRIVATE cxx_std_20)
    target_include_directories(audio-timer-stop-race-cpu-probe PRIVATE src)
    target_compile_options(audio-timer-stop-race-cpu-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(audio-timer-stop-race-cpu-probe PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)

    # Reusable CPU-only private clock waiter- and stop-contract fixture.
    add_executable(audio-clock-waiter-cpu-probe EXCLUDE_FROM_ALL ../tests/audio_clock_waiter_win.cpp)
    set_target_properties(audio-clock-waiter-cpu-probe PROPERTIES OUTPUT_NAME "audio-clock-waiter-cpu-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(audio-clock-waiter-cpu-probe PRIVATE cxx_std_20)
    target_include_directories(audio-clock-waiter-cpu-probe PRIVATE src)
    target_compile_options(audio-clock-waiter-cpu-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(audio-clock-waiter-cpu-probe PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)



    add_executable(pointer-motion-probe ../samples/host/pointer_motion.cpp)
    set_target_properties(pointer-motion-probe PROPERTIES OUTPUT_NAME "pointer-motion-probe${IPA_VM_PROBE_SUFFIX}")
    target_include_directories(pointer-motion-probe PRIVATE src)
    target_compile_options(pointer-motion-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(pointer-motion-probe PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX)
    # Standalone CPU-only conversion checks; the DXGI header provides enum/types only.
    add_executable(frame-preview-cpu-probe EXCLUDE_FROM_ALL ../samples/host/frame_preview_cpu.cpp)
    set_target_properties(frame-preview-cpu-probe PROPERTIES OUTPUT_NAME "frame-preview-cpu-probe${IPA_VM_PROBE_SUFFIX}")
    target_include_directories(frame-preview-cpu-probe PRIVATE src)
    target_compile_options(frame-preview-cpu-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(frame-preview-cpu-probe PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX)
    # Pure composition checks. Only build this probe when explicitly named.
    add_executable(picture-preview-composition-probe EXCLUDE_FROM_ALL ../samples/host/picture_preview_composition.cpp)
    set_target_properties(picture-preview-composition-probe PROPERTIES OUTPUT_NAME "picture-preview-composition-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(picture-preview-composition-probe PRIVATE cxx_std_20)
    target_include_directories(picture-preview-composition-probe PRIVATE src)
    target_compile_options(picture-preview-composition-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(picture-preview-composition-probe PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
    # Serialized BMP contract for self-authored frames; no GPU or file I/O.
    add_executable(frame-bmp-cpu-probe EXCLUDE_FROM_ALL ../samples/host/frame_bmp_cpu.cpp)
    set_target_properties(frame-bmp-cpu-probe PROPERTIES OUTPUT_NAME "frame-bmp-cpu-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(frame-bmp-cpu-probe PRIVATE cxx_std_20)
    target_include_directories(frame-bmp-cpu-probe PRIVATE src)
    target_compile_options(frame-bmp-cpu-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(frame-bmp-cpu-probe PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
    # Fixed in-process WIC BMP codec with archived owned bytes; no driver or default gate.
    add_executable(frame-bmp-wic-interop-probe EXCLUDE_FROM_ALL ../tests/frame_bmp_wic_win.cpp)
    set_target_properties(frame-bmp-wic-interop-probe PROPERTIES OUTPUT_NAME "frame-bmp-wic-interop-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(frame-bmp-wic-interop-probe PRIVATE cxx_std_20)
    target_compile_options(frame-bmp-wic-interop-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(frame-bmp-wic-interop-probe PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
    target_link_libraries(frame-bmp-wic-interop-probe PRIVATE ole32 windowscodecs)

    # Generated owned RGB10 capture readback through the same fixed CPU WIC codec.
    add_executable(capture-rgb10-wic-cpu-probe EXCLUDE_FROM_ALL ../tests/frame_bmp_wic_win.cpp)
    set_target_properties(capture-rgb10-wic-cpu-probe PROPERTIES OUTPUT_NAME "capture-rgb10-wic-cpu-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(capture-rgb10-wic-cpu-probe PRIVATE cxx_std_20)
    target_include_directories(capture-rgb10-wic-cpu-probe PRIVATE src)
    target_compile_options(capture-rgb10-wic-cpu-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(capture-rgb10-wic-cpu-probe PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS IPA_OWNED_RGB10_WIC_FIXTURE=1)
    target_link_libraries(capture-rgb10-wic-cpu-probe PRIVATE ole32 windowscodecs)

    # Synthetic timestamp telemetry; no clock read, window, or device.
    add_executable(frame-summary-timestamps-cpu-probe EXCLUDE_FROM_ALL ../tests/frame_summary_timestamps.cpp)
    set_target_properties(frame-summary-timestamps-cpu-probe PROPERTIES OUTPUT_NAME "frame-summary-timestamps-cpu-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(frame-summary-timestamps-cpu-probe PRIVATE cxx_std_20)
    target_include_directories(frame-summary-timestamps-cpu-probe PRIVATE src)
    target_compile_options(frame-summary-timestamps-cpu-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    # Optional telemetry origin and duration contracts with synthetic times.
    add_executable(frame-summary-origin-cpu-probe EXCLUDE_FROM_ALL ../tests/frame_summary_origin.cpp)
    set_target_properties(frame-summary-origin-cpu-probe PROPERTIES OUTPUT_NAME "frame-summary-origin-cpu-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(frame-summary-origin-cpu-probe PRIVATE cxx_std_20)
    target_include_directories(frame-summary-origin-cpu-probe PRIVATE src)
    target_compile_options(frame-summary-origin-cpu-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    # Owned worker-order fixture for FrameSummary, synthetic timestamps only.
    add_executable(frame-summary-concurrency-cpu-probe EXCLUDE_FROM_ALL ../tests/frame_summary_concurrency_cpu.cpp)
    set_target_properties(frame-summary-concurrency-cpu-probe PROPERTIES OUTPUT_NAME "frame-summary-concurrency-cpu-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(frame-summary-concurrency-cpu-probe PRIVATE cxx_std_20)
    target_include_directories(frame-summary-concurrency-cpu-probe PRIVATE src)
    target_compile_options(frame-summary-concurrency-cpu-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    # Capture byte-row packing with self-authored buffers only.
    add_executable(capture-rows-cpu-probe EXCLUDE_FROM_ALL ../tests/capture_rows.cpp)
    set_target_properties(capture-rows-cpu-probe PROPERTIES OUTPUT_NAME "capture-rows-cpu-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(capture-rows-cpu-probe PRIVATE cxx_std_20)
    target_include_directories(capture-rows-cpu-probe PRIVATE src)
    target_compile_options(capture-rows-cpu-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(capture-rows-cpu-probe PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
    # Scene-only/full-layout CPU model with generated bytes. No capture or DXGI runtime.
    add_executable(capture-scene-cpu-probe EXCLUDE_FROM_ALL ../tests/capture_scene_sampling_cpu.cpp)
    set_target_properties(capture-scene-cpu-probe PROPERTIES OUTPUT_NAME "capture-scene-cpu-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(capture-scene-cpu-probe PRIVATE cxx_std_20)
    target_include_directories(capture-scene-cpu-probe PRIVATE src)
    target_compile_options(capture-scene-cpu-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(capture-scene-cpu-probe PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
    # Ordinary filesystem behavior using a single owned, generated BMP.
    add_executable(capture-file-cpu-probe EXCLUDE_FROM_ALL ../tests/capture_file_win.cpp)
    set_target_properties(capture-file-cpu-probe PROPERTIES OUTPUT_NAME "capture-file-cpu-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(capture-file-cpu-probe PRIVATE cxx_std_20)
    target_include_directories(capture-file-cpu-probe PRIVATE src)
    target_compile_options(capture-file-cpu-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(capture-file-cpu-probe PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
    # Exclusive create failures leave caller-owned capture input undisturbed.
    add_executable(capture-file-retry-cpu-probe EXCLUDE_FROM_ALL ../tests/capture_file_retry_win.cpp)
    set_target_properties(capture-file-retry-cpu-probe PROPERTIES OUTPUT_NAME "capture-file-retry-cpu-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(capture-file-retry-cpu-probe PRIVATE cxx_std_20)
    target_include_directories(capture-file-retry-cpu-probe PRIVATE src)
    target_compile_options(capture-file-retry-cpu-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(capture-file-retry-cpu-probe PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
    # Fault-injected owned BMP writer test, separate from default build.
    add_executable(capture-file-fault-cpu-probe EXCLUDE_FROM_ALL ../tests/capture_file_fault_win.cpp)
    set_target_properties(capture-file-fault-cpu-probe PROPERTIES OUTPUT_NAME "capture-file-fault-cpu-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(capture-file-fault-cpu-probe PRIVATE cxx_std_20)
    target_include_directories(capture-file-fault-cpu-probe PRIVATE src)
    target_compile_options(capture-file-fault-cpu-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(capture-file-fault-cpu-probe PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
    # Owned RGB10 capture byte pipeline; explicit target only.
    add_executable(capture-pipeline-rgb10-cpu-probe EXCLUDE_FROM_ALL ../tests/capture_pipeline_rgb10.cpp)
    set_target_properties(capture-pipeline-rgb10-cpu-probe PROPERTIES OUTPUT_NAME "capture-pipeline-rgb10-cpu-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(capture-pipeline-rgb10-cpu-probe PRIVATE cxx_std_20)
    target_include_directories(capture-pipeline-rgb10-cpu-probe PRIVATE src)
    target_compile_options(capture-pipeline-rgb10-cpu-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(capture-pipeline-rgb10-cpu-probe PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
    # Private never-shown control objects for real positioning semantics.
    add_executable(hidden-picture-placement-probe EXCLUDE_FROM_ALL ../tests/picture_layout_win32.cpp)
    set_target_properties(hidden-picture-placement-probe PROPERTIES OUTPUT_NAME "hidden-picture-placement-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(hidden-picture-placement-probe PRIVATE cxx_std_20)
    target_include_directories(hidden-picture-placement-probe PRIVATE src)
    target_compile_options(hidden-picture-placement-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(hidden-picture-placement-probe PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
    target_link_libraries(hidden-picture-placement-probe PRIVATE user32)
    # Optional owned-buffer experiment; never included in builds or gates by default.
    add_executable(capture-row-copy-bench EXCLUDE_FROM_ALL ../tests/bench_capture_row_copy.cpp)
    set_target_properties(capture-row-copy-bench PROPERTIES OUTPUT_NAME "capture-row-copy-bench${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(capture-row-copy-bench PRIVATE cxx_std_20)
    target_include_directories(capture-row-copy-bench PRIVATE src)
    target_compile_options(capture-row-copy-bench PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(capture-row-copy-bench PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
    # Direct CPU texture wrapper on self-authored blocks; no graphics adapter.
    add_executable(astc-owned-cpu-probe EXCLUDE_FROM_ALL ../tests/astc_owned_cpu.cpp src/astc.cpp)
    set_target_properties(astc-owned-cpu-probe PROPERTIES OUTPUT_NAME "astc-owned-cpu-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(astc-owned-cpu-probe PRIVATE cxx_std_20)
    target_include_directories(astc-owned-cpu-probe PRIVATE src)
    target_compile_options(astc-owned-cpu-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(astc-owned-cpu-probe PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
    target_link_libraries(astc-owned-cpu-probe PRIVATE ipa_astc)
    # The BC7 blocks of large pictures, decoded by WARP. Takes a file of ASTC pictures for quality and time.
    add_executable(bc7-encode-probe EXCLUDE_FROM_ALL ../tests/bc7_encode.cpp src/bc7_encode.cpp src/astc.cpp)
    set_target_properties(bc7-encode-probe PROPERTIES OUTPUT_NAME "bc7-encode-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(bc7-encode-probe PRIVATE cxx_std_20)
    target_include_directories(bc7-encode-probe PRIVATE src)
    target_compile_options(bc7-encode-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(bc7-encode-probe PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
    target_link_libraries(bc7-encode-probe PRIVATE ipa_astc d3d11 d3dcompiler)
    # Owned ETC2/EAC color blocks through the existing CPU-only library.
    add_executable(etc-owned-cpu-probe EXCLUDE_FROM_ALL ../tests/etc_owned_cpu.cpp)
    set_target_properties(etc-owned-cpu-probe PROPERTIES OUTPUT_NAME "etc-owned-cpu-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(etc-owned-cpu-probe PRIVATE cxx_std_20)
    target_include_directories(etc-owned-cpu-probe PRIVATE src)
    target_compile_options(etc-owned-cpu-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(etc-owned-cpu-probe PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
    target_link_libraries(etc-owned-cpu-probe PRIVATE ipa_etc)
    # Optional one-branch signed EAC experiment; no default gate membership.
    add_executable(etc-signed-copy-bench EXCLUDE_FROM_ALL ../tests/bench_etc_signed_copy.cpp)
    set_target_properties(etc-signed-copy-bench PROPERTIES OUTPUT_NAME "etc-signed-copy-bench${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(etc-signed-copy-bench PRIVATE cxx_std_20)
    target_include_directories(etc-signed-copy-bench PRIVATE src "${detex_dir}")
    target_compile_options(etc-signed-copy-bench PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus "/FI${CMAKE_CURRENT_SOURCE_DIR}/src/detex_msvc.h")
    target_compile_definitions(etc-signed-copy-bench PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
    target_link_libraries(etc-signed-copy-bench PRIVATE ipa_etc)
    # Owned PVRTC mip pixels via the vendor CPU decoder, no renderer link.
    add_executable(pvrtc-owned-cpu-probe EXCLUDE_FROM_ALL ../tests/pvrtc_owned_cpu.cpp "${IPA_PVR_DIR}/PVRTDecompress.cpp")
    set_target_properties(pvrtc-owned-cpu-probe PROPERTIES OUTPUT_NAME "pvrtc-owned-cpu-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(pvrtc-owned-cpu-probe PRIVATE cxx_std_20)
    target_include_directories(pvrtc-owned-cpu-probe PRIVATE src "${IPA_PVR_DIR}")
    target_compile_options(pvrtc-owned-cpu-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(pvrtc-owned-cpu-probe PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
    # Independently generated valid full mip word grids, pure CPU decoder only.
    add_executable(pvrtc-word-mip-cpu-probe EXCLUDE_FROM_ALL ../tests/pvrtc_word_topology_cpu.cpp "${IPA_PVR_DIR}/PVRTDecompress.cpp")
    set_target_properties(pvrtc-word-mip-cpu-probe PROPERTIES OUTPUT_NAME "pvrtc-word-mip-cpu-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(pvrtc-word-mip-cpu-probe PRIVATE cxx_std_20)
    target_include_directories(pvrtc-word-mip-cpu-probe PRIVATE src "${IPA_PVR_DIR}")
    target_compile_options(pvrtc-word-mip-cpu-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(pvrtc-word-mip-cpu-probe PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
    # Owned RGB-only binary16-to-BGR10_XR CPU check, fresh process per rounding mode.
    add_executable(metal-xr-rounding-cpu-probe EXCLUDE_FROM_ALL ../tests/metal_xr_rounding_cpu.cpp)
    set_target_properties(metal-xr-rounding-cpu-probe PROPERTIES OUTPUT_NAME "metal-xr-rounding-cpu-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(metal-xr-rounding-cpu-probe PRIVATE cxx_std_20)
    target_include_directories(metal-xr-rounding-cpu-probe PRIVATE src)
    target_compile_options(metal-xr-rounding-cpu-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus /fp:strict)
    target_compile_definitions(metal-xr-rounding-cpu-probe PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
    # Join owned CPU XR unpack and RGBA8 preview conversion; no graphics API calls.
    add_executable(metal-xr-preview-cpu-probe EXCLUDE_FROM_ALL ../tests/metal_xr_preview_cpu.cpp)
    set_target_properties(metal-xr-preview-cpu-probe PROPERTIES OUTPUT_NAME "metal-xr-preview-cpu-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(metal-xr-preview-cpu-probe PRIVATE cxx_std_20)
    target_include_directories(metal-xr-preview-cpu-probe PRIVATE src)
    target_compile_options(metal-xr-preview-cpu-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus /fp:strict)
    target_compile_definitions(metal-xr-preview-cpu-probe PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
    # Compose owned ASTC-HDR decode with the CPU BMP writer, never a renderer.
    add_executable(astc-hdr-bmp-cpu-probe EXCLUDE_FROM_ALL ../tests/astc_hdr_bmp_cpu.cpp src/astc.cpp)
    set_target_properties(astc-hdr-bmp-cpu-probe PROPERTIES OUTPUT_NAME "astc-hdr-bmp-cpu-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(astc-hdr-bmp-cpu-probe PRIVATE cxx_std_20)
    target_include_directories(astc-hdr-bmp-cpu-probe PRIVATE src)
    target_compile_options(astc-hdr-bmp-cpu-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(astc-hdr-bmp-cpu-probe PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
    target_link_libraries(astc-hdr-bmp-cpu-probe PRIVATE ipa_astc)
    # Checked block subrectangle geometry; the fixture has no transfer route.
    add_executable(compressed-box-cpu-probe EXCLUDE_FROM_ALL ../tests/compressed_block_geometry_cpu.cpp)
    set_target_properties(compressed-box-cpu-probe PROPERTIES OUTPUT_NAME "compressed-box-cpu-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(compressed-box-cpu-probe PRIVATE cxx_std_20)
    target_include_directories(compressed-box-cpu-probe PRIVATE src)
    target_compile_options(compressed-box-cpu-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    # Owned texture view address math only; no graphics device or copy host.
    add_executable(texture-copy-subresource-cpu-probe EXCLUDE_FROM_ALL ../tests/texture_copy_subresource_cpu.cpp)
    set_target_properties(texture-copy-subresource-cpu-probe PROPERTIES OUTPUT_NAME "texture-copy-subresource-cpu-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(texture-copy-subresource-cpu-probe PRIVATE cxx_std_20)
    target_include_directories(texture-copy-subresource-cpu-probe PRIVATE src)
    target_compile_options(texture-copy-subresource-cpu-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    # Ordinary sampled-view mapping and fake descriptor heap transaction (CPU only).
    add_executable(texture-sample-view-cpu-probe EXCLUDE_FROM_ALL ../tests/texture_sample_view_cpu.cpp)
    set_target_properties(texture-sample-view-cpu-probe PROPERTIES OUTPUT_NAME "texture-sample-view-cpu-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(texture-sample-view-cpu-probe PRIVATE cxx_std_20)
    target_include_directories(texture-sample-view-cpu-probe PRIVATE src)
    target_compile_options(texture-sample-view-cpu-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(texture-sample-view-cpu-probe PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
    # Test composition of ordinary CPU graphics metadata and owned pixels.
    add_executable(owned-graphics-composition-cpu-probe EXCLUDE_FROM_ALL ../tests/owned_graphics_composition_cpu.cpp)
    set_target_properties(owned-graphics-composition-cpu-probe PROPERTIES OUTPUT_NAME "owned-graphics-composition-cpu-probe${IPA_VM_PROBE_SUFFIX}")
    target_compile_features(owned-graphics-composition-cpu-probe PRIVATE cxx_std_20)
    target_include_directories(owned-graphics-composition-cpu-probe PRIVATE src)
    target_compile_options(owned-graphics-composition-cpu-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(owned-graphics-composition-cpu-probe PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
    set(IPA_CPU_FRAME_PREVIEW_TABLE_INCLUDE "" CACHE PATH "Optional fixture table directory for the CPU preview probe only")
    if(IPA_CPU_FRAME_PREVIEW_TABLE_INCLUDE)
        target_include_directories(frame-preview-cpu-probe PRIVATE "${IPA_CPU_FRAME_PREVIEW_TABLE_INCLUDE}")
        target_compile_definitions(frame-preview-cpu-probe PRIVATE IPA_CPU_FRAME_PREVIEW_EXPERIMENT=1)
    endif()
    set(IPA_CPU_FRAME_PREVIEW_ACTUAL_INCLUDE "" CACHE PATH "Optional actual-loop fixtures for the CPU preview probe only")
    if(IPA_CPU_FRAME_PREVIEW_ACTUAL_INCLUDE)
        target_include_directories(frame-preview-cpu-probe PRIVATE "${IPA_CPU_FRAME_PREVIEW_ACTUAL_INCLUDE}")
        target_compile_definitions(frame-preview-cpu-probe PRIVATE IPA_CPU_FRAME_PREVIEW_ACTUAL_EXPERIMENT=1)
    endif()
    option(IPA_FRAME_PREVIEW_CPU_FORCE_SCALAR "Force the LUT path in the standalone CPU probe" OFF)
    if(IPA_FRAME_PREVIEW_CPU_FORCE_SCALAR)
        target_compile_definitions(frame-preview-cpu-probe PRIVATE IPA_CAPTURE_FORCE_SCALAR_RGB10=1)
        target_compile_definitions(picture-preview-composition-probe PRIVATE IPA_CAPTURE_FORCE_SCALAR_RGB10=1)
        target_compile_definitions(frame-bmp-cpu-probe PRIVATE IPA_CAPTURE_FORCE_SCALAR_RGB10=1)
        target_compile_definitions(capture-pipeline-rgb10-cpu-probe PRIVATE IPA_CAPTURE_FORCE_SCALAR_RGB10=1)
        target_compile_definitions(capture-rgb10-wic-cpu-probe PRIVATE IPA_CAPTURE_FORCE_SCALAR_RGB10=1)
    endif()
    foreach(probe sparse-vm-probe jit-placement-probe memory-entry-probe surface-cache-probe)
        set_target_properties(${probe} PROPERTIES OUTPUT_NAME "${probe}${IPA_VM_PROBE_SUFFIX}")
    endforeach()
    # Precompiled Metal shaders (AIR bitcode) to DXIL.
    set(air_sources src/air_module.cpp src/air_module.h src/air_constants.cpp src/air_constants.h src/air_stitch.cpp src/air_stitch.h
                    src/air_to_dxil.cpp src/air_to_dxil.h src/dxil_assembler.cpp)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${air_sources})
    set(air_digest "")
    foreach(air_source ${air_sources})
        file(SHA256 "${CMAKE_CURRENT_SOURCE_DIR}/${air_source}" digest)
        string(APPEND air_digest "${digest}")
    endforeach()
    string(SHA256 air_digest "${air_digest}")
    add_library(ipa_air STATIC src/air_module.cpp src/air_constants.cpp src/air_stitch.cpp src/air_to_dxil.cpp src/dxil_assembler.cpp src/metallib.cpp)
    target_include_directories(ipa_air PUBLIC src)
    target_compile_options(ipa_air PUBLIC /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(ipa_air PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX)
    target_sources(ipa-runner PRIVATE src/metal_library.cpp src/metal_air.cpp)
    set_source_files_properties(src/metal_air.cpp PROPERTIES COMPILE_DEFINITIONS "IPA_AIR_TRANSLATOR=\"${air_digest}\"")
    target_link_libraries(ipa-runner PRIVATE ipa_air)
    add_executable(metallib-tool tools/metallib_tool.cpp)
    set(IPA_AIR_TOOL_NAME "metallib-tool" CACHE STRING "Offline AIR tool filename for staged builds")
    set_target_properties(metallib-tool PROPERTIES OUTPUT_NAME "${IPA_AIR_TOOL_NAME}")
    target_link_libraries(metallib-tool PRIVATE ipa_air ole32)
    target_compile_definitions(metallib-tool PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX)
else()
    find_package(OpenSSL REQUIRED COMPONENTS Crypto)
    find_package(SQLite3 REQUIRED)
    target_link_libraries(ipa-runner PRIVATE OpenSSL::Crypto SQLite::SQLite3)
endif()
target_include_directories(ipa-runner PRIVATE src "${IPA_BOOST_DIR}")
set(profile_catalog "${CMAKE_CURRENT_SOURCE_DIR}/../src/display_profiles.json")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${profile_catalog}")
file(READ "${profile_catalog}" DISPLAY_PROFILES)
get_filename_component(DEV_LIBRARY_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../app" ABSOLUTE)
configure_file(src/display_profiles.h.in display_profiles.h @ONLY)
if (MSVC)
    # File-only probe using the runtime's actual display settings reader; no guest/device.
    add_executable(DisplaySettingsFileProbe EXCLUDE_FROM_ALL ../tests/display_settings_file_probe.cpp src/display_settings.cpp)
    target_sources(DisplaySettingsFileProbe PRIVATE src/bundle.cpp src/inflate.cpp)
    target_link_libraries(DisplaySettingsFileProbe PRIVATE ipa_miniz)
    target_include_directories(DisplaySettingsFileProbe PRIVATE src "${IPA_BOOST_DIR}" "${CMAKE_CURRENT_BINARY_DIR}")
    target_compile_options(DisplaySettingsFileProbe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(DisplaySettingsFileProbe PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)

    # Owned file-only child for the offscreen Studio frame lifecycle gate.
    add_executable(StudioOwnedFrameStub EXCLUDE_FROM_ALL ../tests/studio_owned_frame_stub.cpp src/display_settings.cpp)
    target_link_libraries(StudioOwnedFrameStub PRIVATE ipa_miniz)
    target_include_directories(StudioOwnedFrameStub PRIVATE src "${IPA_BOOST_DIR}" "${CMAKE_CURRENT_BINARY_DIR}")
    target_compile_options(StudioOwnedFrameStub PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(StudioOwnedFrameStub PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)

endif()
target_include_directories(ipa-runner PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
# See src/translator_identity.cmake: which builds can use each other's stored translations.
add_custom_target(translator_identity BYPRODUCTS "${CMAKE_CURRENT_BINARY_DIR}/translator_identity.h"
    COMMAND "${CMAKE_COMMAND}" "-DOUT=${CMAKE_CURRENT_BINARY_DIR}/translator_identity.h" "-DDYNARMIC=${IPA_DYNARMIC_DIR}"
        "-DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/src"
        "-DTOOLS=${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION} ${CMAKE_BUILD_TYPE} ${CMAKE_CXX_FLAGS} ${CMAKE_CXX_FLAGS_RELEASE}"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/src/translator_identity.cmake" VERBATIM)
add_dependencies(ipa-runner translator_identity)
if ("$ENV{IPA_TEST_MDNS_LOOPBACK}" STREQUAL "1")
    set_source_files_properties(src/mdns.cpp PROPERTIES COMPILE_DEFINITIONS IPA_TEST_MDNS_LOOPBACK)
endif()
if (MSVC AND CMAKE_GENERATOR MATCHES "Ninja")
    # On localized Windows, cl /showIncludes can emit CP936 while Ninja's
    # manifest is UTF-8. Ninja then records zero header dependencies and can
    # link mutually incompatible Process/Kernel layouts after a header edit.
    file(GLOB runtime_headers CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/*.h"
         "${CMAKE_CURRENT_SOURCE_DIR}/guest/shim/*.h")
    file(GLOB runtime_sources CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp"
         "${CMAKE_CURRENT_SOURCE_DIR}/tools/*.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/../samples/host/*.cpp")
    set_property(SOURCE ${runtime_sources} APPEND PROPERTY OBJECT_DEPENDS "${runtime_headers}")
    set_property(SOURCE src/display_settings.cpp APPEND PROPERTY OBJECT_DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/display_profiles.h")
    # A translator-only edit can otherwise leave the runner accepting the
    # previous build's host code despite regenerating this header.
    set_property(SOURCE src/translations.cpp APPEND PROPERTY OBJECT_DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/translator_identity.h")
endif()
if (MSVC)
    target_compile_options(ipa-runner PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(ipa-runner PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX)
    # Guest code needs the 512 GiB reservation; large address aware is the x64 default.
else()
    target_compile_options(ipa-runner PRIVATE -Wall)
endif()

# Shared-cache inspection and dynarmic coverage scanner (route B research).
add_executable(dyld-cache-tool tools/cache_tool.cpp src/dyld_cache.cpp src/macho.cpp)
target_link_libraries(dyld-cache-tool PRIVATE dynarmic merry::mcl fmt::fmt tsl::robin_map)
target_include_directories(dyld-cache-tool PRIVATE src "${IPA_DYNARMIC_DIR}/src" "${IPA_BOOST_DIR}")
if (MSVC AND IPA_STAGE_SYMBOL_DIRECTORY)
    # Keep the normal layout for published binaries and all runtime dependencies.
    foreach(binary ipa-runner metallib-tool d3d12-surface-probe cache-cow-probe
            sparse-vm-probe jit-placement-probe memory-entry-probe surface-cache-probe audio-burst-probe)
        get_target_property(staged_name ${binary} OUTPUT_NAME)
        if (staged_name MATCHES "-s[0-9]+[a-z]?$")
            set_target_properties(${binary} PROPERTIES PDB_OUTPUT_DIRECTORY "${IPA_STAGE_SYMBOL_DIRECTORY}")
        endif()
    endforeach()
endif()
if (MSVC)
    target_compile_options(dyld-cache-tool PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(dyld-cache-tool PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX)
endif()
