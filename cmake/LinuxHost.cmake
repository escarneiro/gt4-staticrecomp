# TASK-074 (Linux build, plan step L1: host-only part; docs/linux/PLAN.md on branch linux/main): the Linux host-only build.
#
# Builds the platform-neutral host libraries and their CTest fixtures with Clang or GCC on Linux x86-64, so the pure
# rules (pacing, display aspect, hooks tables, controls, MTVU journal, memory card writer, performance accounting...) are
# checked on Linux too. It needs no private assets: no donor runtime, no EE game library, no SDL3 package, no Python
# environment. The game executable, the Vulkan/GPU fixtures and everything that talks to Win32 (window, WinMM/XInput
# input and audio, WinHTTP achievements, the GS stream shared-memory transport) are not built here yet; they are the
# later Linux steps (TASK-074 steps L1-L4).
#
# The Windows build never reads this file: the root CMakeLists.txt includes it only when WIN32 is false and then
# returns, so the qualified Windows recipe is unchanged.

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux" OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8
   OR NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$")
    message(FATAL_ERROR "The host-only build outside Windows targets Linux x86-64")
endif()
if(NOT CMAKE_CXX_COMPILER_ID MATCHES "^(Clang|GNU)$")
    message(FATAL_ERROR "The Linux host build needs Clang or GCC (found ${CMAKE_CXX_COMPILER_ID})")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")

# Same code-generation switches as the Windows tree (root CMakeLists.txt): SSE4.1 is the CPU floor; AVX2 and FMA
# contraction stay A/B options.
option(GT4_FP_CONTRACT_OFF "Build with -ffp-contract=off (control: no fused multiply-add)" OFF)
option(GT4_X86_64_V3 "Build for x86-64-v3 (AVX2, FMA); implies GT4_FP_CONTRACT_OFF" OFF)
option(GT4_SSE41 "Build for SSE4.1 (the launcher's CPU floor)" ON)
if(GT4_FP_CONTRACT_OFF OR GT4_X86_64_V3)
    add_compile_options(-ffp-contract=off)
endif()
if(GT4_X86_64_V3)
    add_compile_options(-march=x86-64-v3)
elseif(GT4_SSE41)
    add_compile_options(-msse4.1)
endif()

# TASK-074 L2 performance: profile-guided optimisation and ThinLTO of the whole Linux game, as the Windows release does
# (scripts/coregs2_bench/pgo-all.sh: the EE units, the VU AOT code, the runtime, the VU1 worker and the GS libraries
# from one profile). Here every one of them is built in this tree (the release units in gt4_game_units), so the flags
# apply to the whole directory. GT4_LINUX_PGO=generate instruments (a run writes LLVM_PROFILE_FILE when main returns,
# for example when the window is closed); GT4_LINUX_PGO=use optimises from GT4_LINUX_PGO_PROFILE (llvm-profdata merge
# output). Driven by scripts/linux/pgo-build.sh. Off by default: a build without these options is unchanged.
set(GT4_LINUX_PGO "" CACHE STRING "Whole-game PGO on Linux: empty, generate or use")
set_property(CACHE GT4_LINUX_PGO PROPERTY STRINGS "" generate use)
set(GT4_LINUX_PGO_PROFILE "" CACHE FILEPATH "Merged profile (llvm-profdata merge) for GT4_LINUX_PGO=use")
option(GT4_LINUX_THINLTO "ThinLTO of the whole Linux game (links with lld)" OFF)
if(GT4_LINUX_PGO OR GT4_LINUX_THINLTO)
    if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
        message(FATAL_ERROR "GT4_LINUX_PGO and GT4_LINUX_THINLTO need clang++ (-DCMAKE_CXX_COMPILER=clang++)")
    endif()
endif()
if(GT4_LINUX_PGO STREQUAL "generate")
    add_compile_options(-fprofile-generate)
    add_link_options(-fprofile-generate)
elseif(GT4_LINUX_PGO STREQUAL "use")
    if(NOT EXISTS "${GT4_LINUX_PGO_PROFILE}")
        message(FATAL_ERROR "GT4_LINUX_PGO=use needs GT4_LINUX_PGO_PROFILE")
    endif()
    add_compile_options("-fprofile-use=${GT4_LINUX_PGO_PROFILE}" -Wno-profile-instr-out-of-date
        -Wno-profile-instr-unprofiled -Wno-backend-plugin)
    # A new profile changes every object: rebuild them all when it changes.
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${GT4_LINUX_PGO_PROFILE}")
    file(SHA256 "${GT4_LINUX_PGO_PROFILE}" gt4_pgo_profile_sha256)
    add_compile_definitions(GT4_LINUX_PGO_PROFILE_SHA256="${gt4_pgo_profile_sha256}")
    message(STATUS "Linux PGO profile: ${GT4_LINUX_PGO_PROFILE} (sha256 ${gt4_pgo_profile_sha256})")
elseif(GT4_LINUX_PGO)
    message(FATAL_ERROR "Unknown GT4_LINUX_PGO '${GT4_LINUX_PGO}'; expected generate, use or empty")
endif()
if(GT4_LINUX_THINLTO)
    add_compile_options(-flto=thin)
    # --no-dependent-libraries: bitcode objects carry their `#pragma comment(lib, ...)` requests into the link, and the
    # only ones in the tree name Windows libraries (bcrypt.lib in gs_stream_client.cpp, winmm.lib in frame_clock.cpp).
    add_link_options(-flto=thin -fuse-ld=lld "-Wl,--thinlto-cache-dir=${CMAKE_BINARY_DIR}/thinlto-cache"
        -Wl,--no-dependent-libraries)
    # The archives hold LLVM bitcode: their symbol index must come from the LLVM archiver for lld to find members.
    get_filename_component(gt4_clang_dir "${CMAKE_CXX_COMPILER}" DIRECTORY)
    string(REGEX MATCH "^[0-9]+" gt4_clang_major "${CMAKE_CXX_COMPILER_VERSION}")
    find_program(GT4_LLVM_AR NAMES llvm-ar llvm-ar-${gt4_clang_major} HINTS "${gt4_clang_dir}")
    find_program(GT4_LLVM_RANLIB NAMES llvm-ranlib llvm-ranlib-${gt4_clang_major} HINTS "${gt4_clang_dir}")
    if(NOT GT4_LLVM_AR OR NOT GT4_LLVM_RANLIB)
        message(FATAL_ERROR "GT4_LINUX_THINLTO needs llvm-ar and llvm-ranlib (openSUSE: zypper install llvm)")
    endif()
    set(CMAKE_AR "${GT4_LLVM_AR}")
    set(CMAKE_RANLIB "${GT4_LLVM_RANLIB}")
endif()

set(GT4_TARGET "v200" CACHE STRING "Game target for the host hooks")
set_property(CACHE GT4_TARGET PROPERTY STRINGS v200 spec2)
if(GT4_TARGET STREQUAL "spec2")
    add_compile_definitions(GT4_TARGET_SPEC2)
elseif(NOT GT4_TARGET STREQUAL "v200")
    message(FATAL_ERROR "Unknown GT4_TARGET '${GT4_TARGET}'; expected v200 or spec2")
endif()
# The release pins of the target (1.3.0-rc14): the VU tables, the license guard and the release units are checked against
# them. Spec II (TASK-100 on Linux) has its own: slice408-spec2.json.
if(GT4_TARGET STREQUAL "spec2")
    set(gt4_release_manifest_file "${CMAKE_SOURCE_DIR}/docs/inputs/slice408-spec2.json")
else()
    set(gt4_release_manifest_file "${CMAKE_SOURCE_DIR}/docs/inputs/slice408-pcsx2.json")
endif()
get_filename_component(gt4_release_manifest_name "${gt4_release_manifest_file}" NAME)
# The perf accounting enum carries the MTVU categories in every target (native/CMakeLists.txt, TASK-011 step 3).
add_compile_definitions(GT4_MTVU_RUNTIME)

set(GT4_NATIVE "${CMAKE_SOURCE_DIR}/native")
# Counterpart of /W4 in the Windows tree.
set(GT4_WARNINGS -Wall -Wextra)

enable_testing()

# gt4_host_target(<name>): applies the shared include path and warning level to a host target.
function(gt4_host_target name)
    target_include_directories(${name} PRIVATE "${GT4_NATIVE}")
    target_compile_options(${name} PRIVATE ${GT4_WARNINGS})
endfunction()

function(gt4_host_library name)
    list(TRANSFORM ARGN PREPEND "${GT4_NATIVE}/")
    add_library(${name} STATIC ${ARGN})
    target_include_directories(${name} PUBLIC "${GT4_NATIVE}")
    target_compile_options(${name} PRIVATE ${GT4_WARNINGS})
endfunction()

function(gt4_host_fixture name)
    list(TRANSFORM ARGN PREPEND "${GT4_NATIVE}/")
    add_executable(${name} ${ARGN})
    gt4_host_target(${name})
endfunction()

# Libraries (same names and sources as native/CMakeLists.txt).
gt4_host_library(gt4_pacing pacing.cpp)
gt4_host_library(gt4_quickfix frame_skip.cpp window_mode.cpp race_display.cpp race_widescreen.cpp cursor_autohide.cpp
    display_aspect.cpp flare_limits.cpp camera_360.cpp fov_adjust.cpp trigger_range.cpp)
if(GT4_TARGET STREQUAL "spec2")
    gt4_host_library(gt4_quickfix_v200_fixture race_display.cpp race_widescreen.cpp display_aspect.cpp flare_limits.cpp
        camera_360.cpp fov_adjust.cpp trigger_range.cpp)
    target_compile_definitions(gt4_quickfix_v200_fixture PUBLIC GT4_TARGET_FIXTURE_V200)
    set(GT4_HOOK_FIXTURE_LIB gt4_quickfix_v200_fixture)
else()
    set(GT4_HOOK_FIXTURE_LIB gt4_quickfix)
endif()
gt4_host_library(gt4_vulkan_extensions vulkan_extensions.cpp)
gt4_host_library(gt4_usb usb_ohci.cpp usb_dfp.cpp)
gt4_host_library(gt4_memcard memcard_store.cpp)
gt4_host_library(gt4_license_guard license_guard.cpp)
gt4_host_library(gt4_pad_mapping pad_mapping.cpp pad_choice.cpp input_recording.cpp)
gt4_host_library(gt4_perf_probe perf_probe.cpp perf_clock.cpp)
gt4_host_library(gt4_mtvu_measure mtvu_measure.cpp)
gt4_host_library(gt4_mtvu_journal mtvu_journal.cpp)
# The .gscap file format and the READ_FIFO probe only; the shared-memory transport (gs_stream_ipc.cpp) is Win32.
gt4_host_library(gt4_gs_stream_files gs_stream/gs_stream_file.cpp gs_stream/gs_readback_probe.cpp)
target_include_directories(gt4_gs_stream_files PUBLIC "${GT4_NATIVE}/gs_stream")

# Fixtures and their tests (test names match the Windows tree, so results compare one to one).
gt4_host_fixture(vulkan_extensions_fixture vulkan_extensions_fixture.cpp)
target_link_libraries(vulkan_extensions_fixture PRIVATE gt4_vulkan_extensions)
add_test(NAME native_vulkan_extensions COMMAND $<TARGET_FILE:vulkan_extensions_fixture>)

gt4_host_fixture(usb_dfp_fixture usb_dfp_fixture.cpp)
target_link_libraries(usb_dfp_fixture PRIVATE gt4_usb)
add_test(NAME native_usb_dfp COMMAND $<TARGET_FILE:usb_dfp_fixture>)

gt4_host_fixture(memcard_store_fixture memcard_store_fixture.cpp)
target_link_libraries(memcard_store_fixture PRIVATE gt4_memcard)
add_test(NAME native_memcard_store COMMAND $<TARGET_FILE:memcard_store_fixture> "${CMAKE_BINARY_DIR}/memcard_store_work")

gt4_host_fixture(license_guard_fixture license_guard_fixture.cpp)
target_link_libraries(license_guard_fixture PRIVATE gt4_license_guard)
add_test(NAME native_license_guard COMMAND $<TARGET_FILE:license_guard_fixture>)

gt4_host_fixture(standalone_fixture standalone_fixture.cpp standalone.cpp)
target_link_libraries(standalone_fixture PRIVATE gt4_pad_mapping)
target_compile_definitions(standalone_fixture PRIVATE GT4_STANDALONE_SAMPLE_DIR="${GT4_NATIVE}/standalone_samples")
add_test(NAME native_standalone COMMAND $<TARGET_FILE:standalone_fixture>)
# TASK-074: the Linux direct start from game.ini (native/linux/linux_standalone.cpp, on top of the shared key rules).
gt4_host_library(gt4_linux_standalone linux/linux_standalone.cpp standalone.cpp)
target_link_libraries(gt4_linux_standalone PUBLIC gt4_pad_mapping)
gt4_host_fixture(linux_standalone_fixture linux/linux_standalone_fixture.cpp)
target_link_libraries(linux_standalone_fixture PRIVATE gt4_linux_standalone)
add_test(NAME native_linux_standalone COMMAND $<TARGET_FILE:linux_standalone_fixture>)

gt4_host_fixture(game_target_fixture game_target_fixture.cpp game_target_spec2_fixture.cpp)
set_source_files_properties("${GT4_NATIVE}/game_target_fixture.cpp" PROPERTIES COMPILE_DEFINITIONS GT4_TARGET_FIXTURE_V200)
add_test(NAME native_game_target COMMAND $<TARGET_FILE:game_target_fixture>)

gt4_host_fixture(spec2_iop_fixture spec2_iop_fixture.cpp)
add_test(NAME native_spec2_iop COMMAND $<TARGET_FILE:spec2_iop_fixture>)

gt4_host_fixture(spec2_hooks_fixture spec2_hooks_fixture.cpp race_widescreen.cpp race_display.cpp license_guard.cpp)
target_compile_definitions(spec2_hooks_fixture PRIVATE GT4_TARGET_SPEC2)
add_test(NAME native_spec2_hooks COMMAND $<TARGET_FILE:spec2_hooks_fixture>)

gt4_host_fixture(mtvu_measure_fixture mtvu_measure_fixture.cpp)
target_link_libraries(mtvu_measure_fixture PRIVATE gt4_mtvu_measure)
add_test(NAME native_mtvu_measure COMMAND $<TARGET_FILE:mtvu_measure_fixture>)

gt4_host_fixture(mtvu_ring_fixture mtvu_ring_fixture.cpp)
add_test(NAME native_mtvu_ring COMMAND $<TARGET_FILE:mtvu_ring_fixture>)

gt4_host_fixture(mtvu_journal_fixture mtvu_journal_fixture.cpp)
target_link_libraries(mtvu_journal_fixture PRIVATE gt4_mtvu_journal)
add_test(NAME native_mtvu_journal COMMAND $<TARGET_FILE:mtvu_journal_fixture>)

gt4_host_fixture(mtvu_perf_fixture mtvu_perf_fixture.cpp)
target_link_libraries(mtvu_perf_fixture PRIVATE gt4_perf_probe)
add_test(NAME native_mtvu_perf COMMAND $<TARGET_FILE:mtvu_perf_fixture>)

gt4_host_fixture(mtvu_vif_batch_fixture mtvu_vif_batch_fixture.cpp)
add_test(NAME native_mtvu_vif_batch COMMAND $<TARGET_FILE:mtvu_vif_batch_fixture>)

gt4_host_fixture(mtvu_switch_fixture mtvu_switch_fixture.cpp)
add_test(NAME native_mtvu_switches COMMAND $<TARGET_FILE:mtvu_switch_fixture>)

gt4_host_fixture(gs_readback_probe_fixture gs_stream/gs_readback_probe_fixture.cpp)
target_link_libraries(gs_readback_probe_fixture PRIVATE gt4_gs_stream_files)
add_test(NAME native_gs_readback_probe
    COMMAND $<TARGET_FILE:gs_readback_probe_fixture> "${CMAKE_BINARY_DIR}/gs-readback-probe-work")

gt4_host_fixture(gs_submit_ring_fixture gs_submit_ring_fixture.cpp)
add_test(NAME native_gs_submit_ring COMMAND $<TARGET_FILE:gs_submit_ring_fixture>)

gt4_host_fixture(spu2_envelope_fixture spu2_envelope_fixture.cpp)
add_test(NAME native_spu2_envelope COMMAND $<TARGET_FILE:spu2_envelope_fixture>)

gt4_host_fixture(ipu_fast_fixture ipu_fast_fixture.cpp)
add_test(NAME native_ipu_fast COMMAND $<TARGET_FILE:ipu_fast_fixture>)

gt4_host_fixture(frame_skip_fixture frame_skip_fixture.cpp frame_skip.cpp)
target_link_libraries(frame_skip_fixture PRIVATE gt4_pacing)
add_test(NAME native_frame_skip COMMAND $<TARGET_FILE:frame_skip_fixture>)

gt4_host_fixture(pacing_fixture pacing_fixture.cpp)
target_link_libraries(pacing_fixture PRIVATE gt4_pacing)
add_test(NAME native_pacing COMMAND $<TARGET_FILE:pacing_fixture>)

gt4_host_fixture(controls_fixture controls_fixture.cpp controls.cpp)
target_compile_definitions(controls_fixture PRIVATE GT4_CONTROLS_EXAMPLES_DIR="${CMAKE_SOURCE_DIR}/docs/controls")
add_test(NAME native_controls COMMAND $<TARGET_FILE:controls_fixture>)

gt4_host_fixture(input_recording_fixture input_recording_fixture.cpp)
target_link_libraries(input_recording_fixture PRIVATE gt4_pad_mapping)
add_test(NAME native_input_recording COMMAND $<TARGET_FILE:input_recording_fixture> native_input_recording.txt)

gt4_host_fixture(pad_mapping_fixture pad_mapping_fixture.cpp controls.cpp)
target_link_libraries(pad_mapping_fixture PRIVATE gt4_pad_mapping)
add_test(NAME native_pad_mapping COMMAND $<TARGET_FILE:pad_mapping_fixture>)

gt4_host_fixture(shape_observer_fixture shape_observer_fixture.cpp shape_observer.cpp)
add_test(NAME native_shape_observer COMMAND $<TARGET_FILE:shape_observer_fixture>)

gt4_host_fixture(perf_accounting_fixture perf_accounting_fixture.cpp)
add_test(NAME native_performance_accounting COMMAND $<TARGET_FILE:perf_accounting_fixture>)

gt4_host_fixture(perf_probe_fixture perf_probe_fixture.cpp)
target_link_libraries(perf_probe_fixture PRIVATE gt4_perf_probe)
add_test(NAME native_performance_probe COMMAND $<TARGET_FILE:perf_probe_fixture>)

gt4_host_fixture(fpu_chop_fixture fpu_chop_fixture.cpp)
add_test(NAME native_fpu_chop COMMAND $<TARGET_FILE:fpu_chop_fixture>)

gt4_host_fixture(quickfix_fixture quickfix_fixture.cpp)
target_link_libraries(quickfix_fixture PRIVATE gt4_quickfix)
add_test(NAME native_quickfix COMMAND $<TARGET_FILE:quickfix_fixture>)

gt4_host_fixture(cursor_autohide_fixture cursor_autohide_fixture.cpp)
target_link_libraries(cursor_autohide_fixture PRIVATE gt4_quickfix)
add_test(NAME native_cursor_autohide COMMAND $<TARGET_FILE:cursor_autohide_fixture>)

# TASK-074 L2: the controls table and its keyboard scancodes (pure), used by the Linux window host.
gt4_host_library(gt4_controls controls.cpp keyboard_scancodes.cpp)
find_package(SDL3 CONFIG QUIET)
if(SDL3_FOUND)
    gt4_host_fixture(keyboard_scancodes_fixture keyboard_scancodes_fixture.cpp)
    target_link_libraries(keyboard_scancodes_fixture PRIVATE gt4_controls SDL3::Headers)
    add_test(NAME native_keyboard_scancodes COMMAND $<TARGET_FILE:keyboard_scancodes_fixture>)
    # TASK-074 L2: the Linux frame clock and the paced audio target (no audio device is opened).
    gt4_host_fixture(linux_pacing_fixture linux/linux_pacing_fixture.cpp linux/sdl_audio.cpp frame_clock.cpp)
    target_link_libraries(linux_pacing_fixture PRIVATE gt4_pacing SDL3::SDL3)
    add_test(NAME native_linux_pacing COMMAND $<TARGET_FILE:linux_pacing_fixture>)
    set_tests_properties(native_linux_pacing PROPERTIES RUN_SERIAL TRUE TIMEOUT 60)
    # TASK-018 on Linux: the racing wheel (wheel.toml, SDL3 joystick and haptics) feeding the virtual Driving Force Pro,
    # and the force effect player. Same sources as native_host_io's wheel part on Windows.
    find_package(Threads REQUIRED)
    gt4_host_library(gt4_wheel wheel.cpp dfp_haptics.cpp)
    target_link_libraries(gt4_wheel PUBLIC gt4_usb gt4_controls gt4_pad_mapping SDL3::SDL3 Threads::Threads)
    target_compile_options(gt4_wheel PRIVATE -include "${GT4_NATIVE}/host_compat.hpp")
    gt4_host_fixture(wheel_fixture wheel_fixture.cpp)
    target_compile_options(wheel_fixture PRIVATE -include "${GT4_NATIVE}/host_compat.hpp")
    target_link_libraries(wheel_fixture PRIVATE gt4_wheel)
    add_test(NAME native_wheel COMMAND $<TARGET_FILE:wheel_fixture>)
    # The fixture pins the wheel to an SDL3 virtual joystick and plays forces on a fake sink: a real wheel is never driven.
    set_tests_properties(native_wheel PROPERTIES RUN_SERIAL TRUE TIMEOUT 120)
endif()

# The guest-hook fixtures assert the v2.00 chains (GT4_HOOK_FIXTURE_LIB, as in the Windows tree).
foreach(hook IN ITEMS race_display race_widescreen display_aspect camera_360 fov_adjust trigger_range flare_limits)
    gt4_host_fixture(${hook}_fixture ${hook}_fixture.cpp)
    target_link_libraries(${hook}_fixture PRIVATE ${GT4_HOOK_FIXTURE_LIB})
    add_test(NAME native_${hook} COMMAND $<TARGET_FILE:${hook}_fixture>)
endforeach()

foreach(v200_fixture IN ITEMS license_guard_fixture race_display_fixture race_widescreen_fixture display_aspect_fixture
                               shape_observer_fixture)
    target_compile_definitions(${v200_fixture} PRIVATE GT4_TARGET_FIXTURE_V200)
endforeach()

# Same scheduling as the Windows tree: fixtures that write files or measure time run alone.
set_tests_properties(native_mtvu_measure native_mtvu_ring native_mtvu_journal native_mtvu_perf native_mtvu_vif_batch
    native_quickfix native_race_display native_race_widescreen native_shape_observer native_performance_accounting
    native_performance_probe native_gs_submit_ring native_flare_limits native_gs_readback_probe
    PROPERTIES RUN_SERIAL TRUE TIMEOUT 120 WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")

# TASK-074: CoreGS 2.0 (native/hw_gs) libraries, shaders and their tests; off by default (cmake/LinuxCoreGS.cmake).
# TASK-090: the CoreGS 3.0 core library comes first, because CoreGS 2.0's backend links it (cmake/LinuxCoreGS3.cmake);
# its texture part needs CoreGS 2.0's libraries and follows them.
set(GT4_COREGS3_LINUX_PART core)
include("${CMAKE_SOURCE_DIR}/cmake/LinuxCoreGS3.cmake")
option(GT4_LINUX_HW_GS "Build CoreGS 2.0 (native/hw_gs) on Linux" OFF)
if(GT4_LINUX_HW_GS)
    include("${CMAKE_SOURCE_DIR}/cmake/LinuxCoreGS.cmake")
    set(GT4_COREGS3_LINUX_PART textures)
    include("${CMAKE_SOURCE_DIR}/cmake/LinuxCoreGS3.cmake")
endif()

# Optional TASK-074 L1 targets, all off by default (the host-only build above needs none of them):
#   GT4_DONOR + GT4_LINUX_PRODUCER  -> gt4_headless_smoke: the donor runtime with its CPU rasterizer, the donor's
#                                      headless host and a recorded Linux game library.
#   GT4_DONOR + GT4_LINUX_PORT_DIR + GT4_LINUX_SHADER_DIR
#                                   -> the native Vulkan GS backend (native_vulkan.cpp, headless on Linux) with
#                                      vulkan_fixture and its CTest entries; with GT4_LINUX_PRODUCER as well,
#                                      gt4_vulkan_headless_smoke (the game drawn by the Vulkan GS backend).
# The runtime source list is RUNTIME_SOURCES of native/CMakeLists.txt. VU1 microcode runs in the donor interpreter
# (the weak register_generated_vu). No window, audio or input: L2 adds those.
set(GT4_DONOR "" CACHE PATH "Verified ps2-web-recomp checkout (private/references/ps2-web-recomp)")
set(GT4_LINUX_PRODUCER "" CACHE PATH "Linux candidate EE producer directory holding linux-library.json")
set(GT4_LINUX_PORT_DIR "" CACHE PATH "Native Vulkan port derived by scripts/prepare_external_vulkan.py")
set(GT4_LINUX_SHADER_DIR "" CACHE PATH "SPIR-V shaders built by tools/wgsl_spirv from the donor gs.wgsl")
if((GT4_LINUX_PRODUCER OR GT4_LINUX_PORT_DIR OR GT4_LINUX_SHADER_DIR) AND NOT GT4_DONOR)
    message(FATAL_ERROR "The optional Linux runtime targets need GT4_DONOR")
endif()
if(GT4_DONOR)
    if(NOT EXISTS "${GT4_DONOR}/runtime/include/ps2/system.hpp" OR NOT EXISTS "${GT4_DONOR}/host/main.cpp")
        message(FATAL_ERROR "GT4_DONOR is not a ps2-web-recomp checkout; run scripts/ee_producer.py prepare first")
    endif()
    find_package(Threads REQUIRED)
    set(gt4_donor_runtime)
    foreach(source IN ITEMS memory dispatch system kernel hw cop disc dmac vif vu_micro vu_jit vu_jit_web
                            ipu/ipu gs/gif gs/queue gs/raster iop/cpu iop/kernel iop/libs iop/hw iop/spu2 iop/sio2
                            iop/io iop/cdvd iop/sif iop/cdvdfsv)
        list(APPEND gt4_donor_runtime "${GT4_DONOR}/runtime/src/${source}.cpp")
    endforeach()
endif()

if(GT4_DONOR)
    # TASK-074 L2: the VU microcode recompiler (tools/vu_recomp) and its standalone controls, as in its own
    # CMakeLists.txt (which the Windows tree uses); they need only the donor headers.
    set(gt4_vu_src "${CMAKE_SOURCE_DIR}/tools/vu_recomp/src")
    set(gt4_vu_tests "${CMAKE_SOURCE_DIR}/tools/vu_recomp/tests")
    set(gt4_vu_donor_includes "${GT4_DONOR}/runtime/include" "${GT4_DONOR}/runtime/src")
    add_library(gt4_vu_recomp_core STATIC "${gt4_vu_src}/vurecomp.cpp" "${gt4_vu_src}/sha256.cpp")
    target_include_directories(gt4_vu_recomp_core PUBLIC "${gt4_vu_src}" ${gt4_vu_donor_includes})
    target_compile_options(gt4_vu_recomp_core PRIVATE ${GT4_WARNINGS})
    add_executable(gt4_vu_recomp "${gt4_vu_src}/vurecomp_main.cpp")
    target_link_libraries(gt4_vu_recomp PRIVATE gt4_vu_recomp_core)
    add_library(gt4_vu_fixtures STATIC "${gt4_vu_tests}/vu_fixtures.cpp")
    target_include_directories(gt4_vu_fixtures PUBLIC "${gt4_vu_tests}" ${gt4_vu_donor_includes})
    add_executable(gt4_vu_recomp_core_tests "${gt4_vu_tests}/core_tests.cpp")
    target_link_libraries(gt4_vu_recomp_core_tests PRIVATE gt4_vu_recomp_core gt4_vu_fixtures)
    add_executable(gt4_vu0_emitter_tests "${gt4_vu_tests}/vu0_emitter_tests.cpp")
    target_link_libraries(gt4_vu0_emitter_tests PRIVATE gt4_vu_recomp_core)
    add_test(NAME vu_recomp_core COMMAND $<TARGET_FILE:gt4_vu_recomp_core_tests>)
    add_test(NAME vu0_emitter COMMAND $<TARGET_FILE:gt4_vu0_emitter_tests>)
    set_tests_properties(vu_recomp_core vu0_emitter PROPERTIES RUN_SERIAL TRUE TIMEOUT 1800
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
endif()

if(GT4_LINUX_PRODUCER AND GT4_TARGET STREQUAL "spec2")
    # The producer library is the v2.00 translation; Spec II's game code comes only from GT4_LINUX_GAME_UNITS.
    message(FATAL_ERROR "GT4_LINUX_PRODUCER holds the v2.00 library; a Spec II build takes GT4_LINUX_GAME_UNITS instead")
endif()
if(GT4_LINUX_PRODUCER)
    # The library must be the one ee_producer.py record-library verified and recorded, byte for byte.
    set(gt4_linux_library "${GT4_LINUX_PRODUCER}/game-build/libps2game.a")
    if(NOT EXISTS "${GT4_LINUX_PRODUCER}/linux-library.json" OR NOT EXISTS "${gt4_linux_library}")
        message(FATAL_ERROR "GT4_LINUX_PRODUCER has no recorded Linux library; run ee_producer.py record-library")
    endif()
    file(READ "${GT4_LINUX_PRODUCER}/linux-library.json" gt4_linux_receipt)
    string(JSON gt4_linux_expected GET "${gt4_linux_receipt}" library sha256)
    file(SHA256 "${gt4_linux_library}" gt4_linux_actual)
    if(NOT gt4_linux_actual STREQUAL gt4_linux_expected)
        message(FATAL_ERROR "libps2game.a differs from its linux-library.json record")
    endif()
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${GT4_LINUX_PRODUCER}/linux-library.json"
        "${gt4_linux_library}")

    # gs/gs.cpp holds the GS model; without PS2_GPU it draws with the donor's CPU rasterizer.
    add_library(gt4_ps2runtime_headless STATIC ${gt4_donor_runtime} "${GT4_DONOR}/runtime/src/gs/gs.cpp")
    target_include_directories(gt4_ps2runtime_headless PUBLIC "${GT4_DONOR}/runtime/include"
        PRIVATE "${GT4_DONOR}/runtime/src" "${GT4_DONOR}/runtime/src/gs")
    target_link_libraries(gt4_ps2runtime_headless PUBLIC Threads::Threads)

    add_executable(gt4_headless_smoke "${GT4_DONOR}/host/main.cpp")
    # The game library and the runtime call each other (dispatch tables and runtime services): link them as a group.
    target_link_libraries(gt4_headless_smoke PRIVATE
        "$<LINK_GROUP:RESCAN,${gt4_linux_library},gt4_ps2runtime_headless>")
endif()

if(GT4_LINUX_PORT_DIR OR GT4_LINUX_SHADER_DIR)
    if(NOT GT4_LINUX_PORT_DIR OR NOT GT4_LINUX_SHADER_DIR)
        message(FATAL_ERROR "The Linux Vulkan backend needs both GT4_LINUX_PORT_DIR and GT4_LINUX_SHADER_DIR")
    endif()
    foreach(port_file IN ITEMS gpu.cpp gpu.hpp gs.cpp main.cpp)
        if(NOT EXISTS "${GT4_LINUX_PORT_DIR}/${port_file}")
            message(FATAL_ERROR "GT4_LINUX_PORT_DIR lacks ${port_file}; run scripts/prepare_external_vulkan.py")
        endif()
    endforeach()
    # The shaders are naga's output for the pinned donor gs.wgsl; they must be byte-identical to the Windows pins.
    file(READ "${CMAKE_SOURCE_DIR}/docs/inputs/slice114-native-base.json" gt4_shader_manifest)
    string(JSON gt4_dependency_count LENGTH "${gt4_shader_manifest}" runtime_dependencies)
    math(EXPR gt4_dependency_last "${gt4_dependency_count} - 1")
    set(gt4_shader_count 0)
    foreach(index RANGE ${gt4_dependency_last})
        string(JSON gt4_dependency_path GET "${gt4_shader_manifest}" runtime_dependencies ${index} path)
        if(gt4_dependency_path MATCHES "/shaders/([a-z_]+\\.spv)$")
            set(gt4_shader "${GT4_LINUX_SHADER_DIR}/${CMAKE_MATCH_1}")
            string(JSON gt4_shader_expected GET "${gt4_shader_manifest}" runtime_dependencies ${index} sha256)
            if(NOT EXISTS "${gt4_shader}")
                message(FATAL_ERROR "Missing shader ${gt4_shader}; run tools/wgsl_spirv")
            endif()
            file(SHA256 "${gt4_shader}" gt4_shader_actual)
            if(NOT gt4_shader_actual STREQUAL gt4_shader_expected)
                message(FATAL_ERROR "${gt4_shader} differs from docs/inputs/slice114-native-base.json")
            endif()
            set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${gt4_shader}")
            math(EXPR gt4_shader_count "${gt4_shader_count} + 1")
        endif()
    endforeach()
    if(NOT gt4_shader_count EQUAL 9)
        message(FATAL_ERROR "Expected 9 pinned shaders, found ${gt4_shader_count}")
    endif()

    gt4_host_library(gt4_install_paths install_paths.cpp)

    # TASK-074 L2 performance: the release profile's VU path. GT4_LINUX_RUNTIME_CAPSULE is a capsule from
    # scripts/prepare_perf_runtime.py --mtvu (the VU1 worker thread, with the VU0/VU1 AOT registries); its seven sources
    # must equal the slice178 pins. GT4_LINUX_VU1_GENERATED_DIR / GT4_LINUX_VU0_GENERATED_DIR are tools/vu_recomp output
    # (production command lines in docs/linux/L2-PERFORMANCE.md) whose tables must equal the slice408 (1.3.0-rc14) pins.
    # All three together or none; without them the runtime is the donor's (VU interpreter, no worker).
    set(GT4_LINUX_RUNTIME_CAPSULE "" CACHE PATH "prepare_perf_runtime.py --mtvu capsule")
    set(GT4_LINUX_VU1_GENERATED_DIR "" CACHE PATH "gt4_vu_recomp VU1 output (vu1_generated.cpp)")
    set(GT4_LINUX_VU0_GENERATED_DIR "" CACHE PATH "gt4_vu_recomp VU0 output (vu0_generated.cpp)")
    set(gt4_linux_aot OFF)
    if(GT4_LINUX_RUNTIME_CAPSULE OR GT4_LINUX_VU1_GENERATED_DIR OR GT4_LINUX_VU0_GENERATED_DIR)
        if(NOT GT4_LINUX_RUNTIME_CAPSULE OR NOT GT4_LINUX_VU1_GENERATED_DIR OR NOT GT4_LINUX_VU0_GENERATED_DIR)
            message(FATAL_ERROR "The Linux VU AOT runtime needs GT4_LINUX_RUNTIME_CAPSULE, GT4_LINUX_VU1_GENERATED_DIR "
                                "and GT4_LINUX_VU0_GENERATED_DIR together")
        endif()
        set(gt4_capsule_sources system.cpp vif.cpp vu_micro.cpp gif.cpp memory.cpp hw.cpp dmac.cpp)
        # TASK-100 S7b (slice276, Spec II only): the frame-cost profile plus the IOP reboot rule in iop/sif.cpp
        # (prepare_perf_runtime.py --mtvu --gs-stream --frame-cost --vu0-aot --spec2-iop).
        set(gt4_capsule_candidates slice178-main-runtime slice191-gs-stream-runtime slice262-frame-cost-runtime)
        if(GT4_TARGET STREQUAL "spec2")
            list(APPEND gt4_capsule_sources sif.cpp)
            set(gt4_capsule_candidates slice276-spec2-iop-runtime)
        endif()
        file(GLOB gt4_capsule_files RELATIVE "${GT4_LINUX_RUNTIME_CAPSULE}" "${GT4_LINUX_RUNTIME_CAPSULE}/*")
        list(SORT gt4_capsule_files)
        set(gt4_capsule_expected runtime.json ${gt4_capsule_sources})
        list(SORT gt4_capsule_expected)
        if(NOT gt4_capsule_files STREQUAL gt4_capsule_expected)
            message(FATAL_ERROR "GT4_LINUX_RUNTIME_CAPSULE must hold exactly ${gt4_capsule_expected} (target ${GT4_TARGET})")
        endif()
        # Three pinned profiles: prepare_perf_runtime.py --mtvu (slice178), --gs-stream (slice191: the same plus the GS
        # stream hooks in gif.cpp and hw.cpp, which CoreGS needs) and --gs-stream --frame-cost (slice262: the release's
        # source capsule, with the TASK-084 frame-cost hooks). The capsule must equal one of them in every source.
        set(gt4_capsule_profile "")
        foreach(candidate IN LISTS gt4_capsule_candidates)
            file(READ "${CMAKE_SOURCE_DIR}/docs/inputs/${candidate}.json" gt4_capsule_manifest)
            set(gt4_capsule_matches ON)
            foreach(source IN LISTS gt4_capsule_sources)
                string(JSON gt4_capsule_expected_hash GET "${gt4_capsule_manifest}" source_sha256 "${source}")
                file(SHA256 "${GT4_LINUX_RUNTIME_CAPSULE}/${source}" gt4_capsule_actual_hash)
                if(NOT gt4_capsule_actual_hash STREQUAL gt4_capsule_expected_hash)
                    set(gt4_capsule_matches OFF)
                endif()
            endforeach()
            if(gt4_capsule_matches)
                set(gt4_capsule_profile "${candidate}")
                break()
            endif()
        endforeach()
        if(NOT gt4_capsule_profile)
            message(FATAL_ERROR "GT4_LINUX_RUNTIME_CAPSULE differs from every accepted pin of target ${GT4_TARGET} "
                                "(${gt4_capsule_candidates}); derive it with prepare_perf_runtime.py (docs/linux/L2-PERFORMANCE.md, "
                                "docs/linux/L2-SPEC2.md)")
        endif()
        message(STATUS "Linux runtime capsule: ${gt4_capsule_profile} (every source equals its pin)")
        set(gt4_capsule_gs_stream OFF)
        if(gt4_capsule_profile MATCHES "^slice(191-gs-stream|262-frame-cost|276-spec2-iop)-runtime$")
            set(gt4_capsule_gs_stream ON)
        endif()
        if(gt4_capsule_gs_stream AND NOT GT4_LINUX_HW_GS)
            message(FATAL_ERROR "The --gs-stream capsule feeds CoreGS: configure with -DGT4_LINUX_HW_GS=ON")
        endif()
        foreach(source IN LISTS gt4_capsule_sources)
            set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${GT4_LINUX_RUNTIME_CAPSULE}/${source}")
            # The capsule copy replaces the donor file (gif.cpp lives in gs/ in the donor).
            set(gt4_donor_path "${GT4_DONOR}/runtime/src/${source}")
            if(source STREQUAL "gif.cpp")
                set(gt4_donor_path "${GT4_DONOR}/runtime/src/gs/gif.cpp")
            elseif(source STREQUAL "sif.cpp")
                set(gt4_donor_path "${GT4_DONOR}/runtime/src/iop/sif.cpp")
            endif()
            list(REMOVE_ITEM gt4_donor_runtime "${gt4_donor_path}")
            list(APPEND gt4_donor_runtime "${GT4_LINUX_RUNTIME_CAPSULE}/${source}")
        endforeach()
        # The pinned vu_micro.cpp (scripts/vu1_aot_overlay.inc, vu0_aot_overlay.inc) has two lambdas that return both
        # std::strtoull (unsigned long long) and std::uint64_t: one type with MSVC, two types on Linux (unsigned long), so
        # clang and GCC refuse them. The pinned file is checked above; the build compiles a copy with exactly those two
        # returns cast to std::uint64_t (the same value). The lasting fix belongs in the two overlays, with new pins.
        file(READ "${GT4_LINUX_RUNTIME_CAPSULE}/vu_micro.cpp" gt4_vu_micro)
        set(gt4_report_return "if (period) return std::strtoull(period, nullptr, 10);")
        string(REPLACE "${gt4_report_return}" "" gt4_vu_micro_without "${gt4_vu_micro}")
        string(LENGTH "${gt4_vu_micro}" gt4_length_with)
        string(LENGTH "${gt4_vu_micro_without}" gt4_length_without)
        string(LENGTH "${gt4_report_return}" gt4_length_return)
        math(EXPR gt4_return_count "(${gt4_length_with} - ${gt4_length_without}) / ${gt4_length_return}")
        if(NOT gt4_return_count EQUAL 2)
            message(FATAL_ERROR "Expected the two report_every returns in the capsule vu_micro.cpp, found ${gt4_return_count}")
        endif()
        string(REPLACE "${gt4_report_return}"
            "if (period) return static_cast<std::uint64_t>(std::strtoull(period, nullptr, 10));" gt4_vu_micro "${gt4_vu_micro}")
        file(WRITE "${CMAKE_BINARY_DIR}/linux_capsule/vu_micro.cpp" "${gt4_vu_micro}")
        list(REMOVE_ITEM gt4_donor_runtime "${GT4_LINUX_RUNTIME_CAPSULE}/vu_micro.cpp")
        list(APPEND gt4_donor_runtime "${CMAKE_BINARY_DIR}/linux_capsule/vu_micro.cpp")
        file(READ "${gt4_release_manifest_file}" gt4_release_manifest)
        string(JSON gt4_vu1_expected GET "${gt4_release_manifest}" vu1_aot generated_source_sha256)
        string(JSON gt4_vu0_expected GET "${gt4_release_manifest}" vu0_aot table_sha256)
        file(SHA256 "${GT4_LINUX_VU1_GENERATED_DIR}/vu1_generated.cpp" gt4_vu1_actual)
        file(SHA256 "${GT4_LINUX_VU0_GENERATED_DIR}/vu0_generated.cpp" gt4_vu0_actual)
        if(NOT gt4_vu1_actual STREQUAL gt4_vu1_expected OR NOT gt4_vu0_actual STREQUAL gt4_vu0_expected)
            message(FATAL_ERROR "The VU1/VU0 tables differ from docs/inputs/${gt4_release_manifest_name}")
        endif()
        file(GLOB gt4_vu1_parts "${GT4_LINUX_VU1_GENERATED_DIR}/vu1_generated_*.cpp")
        list(SORT gt4_vu1_parts)
        set(gt4_vu_generated "${GT4_LINUX_VU1_GENERATED_DIR}/vu1_generated.cpp" ${gt4_vu1_parts}
            "${GT4_LINUX_VU0_GENERATED_DIR}/vu0_generated.cpp")
        set_source_files_properties(${gt4_vu_generated} PROPERTIES COMPILE_OPTIONS "-Wno-unused-label")
        list(APPEND gt4_donor_runtime ${gt4_vu_generated} "${CMAKE_SOURCE_DIR}/tools/vu_recomp/src/sha256.cpp"
            "${GT4_NATIVE}/mtvu_bridge.cpp")
        # TASK-090: the VU1 tap and the `.gt4gs` recorder live with the worker (an unconfigured tap is one branch).
        gt4_host_library(gt4_mtvu_runtime mtvu_runtime.cpp coregs3/coregs3_tap.cpp coregs3/coregs3_gsstream.cpp)
        target_include_directories(gt4_mtvu_runtime PUBLIC "${GT4_NATIVE}/coregs3")
        target_link_libraries(gt4_mtvu_runtime PUBLIC gt4_mtvu_journal gt4_mtvu_measure gt4_perf_probe gt4_quickfix)
        # The perf accounting layout must match in every unit (native/CMakeLists.txt does the same).
        target_compile_definitions(gt4_perf_probe PUBLIC GT4_PERF_VU_SPLIT GT4_VU1_AOT GT4_VU0_AOT)
        set(gt4_linux_aot ON)
    endif()

    # TASK-017/TASK-080: the license guard capsule of the release (prepare_license_guard.py --display-aspect
    # --frame-counters, with the license guard overlay of the slice262 capsule, git bc6d3d04): the license demo guard, the
    # race camera aspect hook and the HUD canvas hook (dispatch.cpp), the halt dump (kernel.cpp, with the frame
    # counters) and the FSV trace (cdvdfsv.cpp). Its three sources must equal the slice408 (1.3.0-rc14) pins.
    # TASK-082 on Linux: or the capsule the release is actually built with (scripts/coregs2_bench/game/configure.cmd,
    # both games): slice376-frame-render-license-guard-runtime, prepare_license_guard.py --display-aspect --frame-counters
    # --frame-skip at the current overlays, which adds the frame skip hook (scripts/frame_skip_overlay.inc). The slice408
    # pins name the slice262/slice277 guard (scripts/pin_release_130.py); without the hook GT4_FRAME_SKIP does nothing.
    set(GT4_LINUX_LICENSE_GUARD "" CACHE PATH "prepare_license_guard.py capsule equal to the release's guard (slice408 or slice376)")
    if(GT4_LINUX_LICENSE_GUARD)
        file(GLOB gt4_guard_files RELATIVE "${GT4_LINUX_LICENSE_GUARD}" "${GT4_LINUX_LICENSE_GUARD}/*")
        list(SORT gt4_guard_files)
        if(NOT gt4_guard_files STREQUAL "cdvdfsv.cpp;dispatch.cpp;kernel.cpp;runtime.json")
            message(FATAL_ERROR "GT4_LINUX_LICENSE_GUARD must hold exactly cdvdfsv.cpp, dispatch.cpp, kernel.cpp and runtime.json")
        endif()
        file(READ "${gt4_release_manifest_file}" gt4_guard_manifest)
        file(READ "${CMAKE_SOURCE_DIR}/docs/inputs/slice376-frame-render-license-guard-runtime.json" gt4_guard_skip_manifest)
        set(gt4_guard_matches_release ON)
        set(gt4_guard_matches_skip ON)
        foreach(source IN ITEMS cdvdfsv.cpp dispatch.cpp kernel.cpp)
            string(JSON gt4_guard_expected GET "${gt4_guard_manifest}" license_guard_source_sha256 "${source}")
            string(JSON gt4_guard_skip_expected GET "${gt4_guard_skip_manifest}" source_sha256 "${source}")
            file(SHA256 "${GT4_LINUX_LICENSE_GUARD}/${source}" gt4_guard_actual)
            if(NOT gt4_guard_actual STREQUAL gt4_guard_expected)
                set(gt4_guard_matches_release OFF)
            endif()
            if(NOT gt4_guard_actual STREQUAL gt4_guard_skip_expected)
                set(gt4_guard_matches_skip OFF)
            endif()
            set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${GT4_LINUX_LICENSE_GUARD}/${source}")
        endforeach()
        if(NOT gt4_guard_matches_release AND NOT gt4_guard_matches_skip)
            message(FATAL_ERROR "License guard differs from docs/inputs/${gt4_release_manifest_name} and from "
                                "docs/inputs/slice376-frame-render-license-guard-runtime.json")
        endif()
        list(REMOVE_ITEM gt4_donor_runtime "${GT4_DONOR}/runtime/src/dispatch.cpp" "${GT4_DONOR}/runtime/src/kernel.cpp"
             "${GT4_DONOR}/runtime/src/iop/cdvdfsv.cpp")
        list(APPEND gt4_donor_runtime "${GT4_LINUX_LICENSE_GUARD}/dispatch.cpp" "${GT4_LINUX_LICENSE_GUARD}/kernel.cpp"
             "${GT4_LINUX_LICENSE_GUARD}/cdvdfsv.cpp")
        set_source_files_properties("${GT4_LINUX_LICENSE_GUARD}/cdvdfsv.cpp" PROPERTIES
            INCLUDE_DIRECTORIES "${GT4_DONOR}/runtime/src/iop")
        if(gt4_guard_matches_skip)
            message(STATUS "Linux license guard capsule: equals the slice376 capsule (with the frame skip hook)")
        else()
            message(STATUS "Linux license guard capsule: equals the slice408 pins (no frame skip hook)")
        endif()
    endif()

    # TASK-018 on Linux (native DFP wheel): the USB capsule of scripts/prepare_usb_runtime.py, as GT4_USB_RUNTIME_SOURCE in
    # native/CMakeLists.txt. Its iop/hw.cpp sends the OHCI registers to native/usb_ohci.cpp while the virtual Driving Force
    # Pro is plugged in (wheel.toml enabled = true, or GT4_DFP=1); otherwise the donor's register stub answers as before.
    # Both files must equal the slice409 pins (the same derived bytes as the Windows game builds).
    set(GT4_LINUX_USB_RUNTIME "" CACHE PATH "prepare_usb_runtime.py capsule (hw.cpp, runtime.json)")
    if(GT4_LINUX_USB_RUNTIME)
        file(READ "${CMAKE_SOURCE_DIR}/docs/inputs/slice409-usb-runtime.json" gt4_usb_manifest)
        foreach(index RANGE 1)
            string(JSON gt4_usb_pinned_path GET "${gt4_usb_manifest}" files ${index} path)
            string(JSON gt4_usb_pinned_sha GET "${gt4_usb_manifest}" files ${index} sha256)
            get_filename_component(gt4_usb_name "${gt4_usb_pinned_path}" NAME)
            if(NOT EXISTS "${GT4_LINUX_USB_RUNTIME}/${gt4_usb_name}")
                message(FATAL_ERROR "GT4_LINUX_USB_RUNTIME has no ${gt4_usb_name}; derive it with prepare_usb_runtime.py")
            endif()
            file(SHA256 "${GT4_LINUX_USB_RUNTIME}/${gt4_usb_name}" gt4_usb_actual)
            if(NOT gt4_usb_actual STREQUAL gt4_usb_pinned_sha)
                message(FATAL_ERROR "USB capsule ${gt4_usb_name} differs from docs/inputs/slice409-usb-runtime.json")
            endif()
            set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${GT4_LINUX_USB_RUNTIME}/${gt4_usb_name}")
        endforeach()
        list(REMOVE_ITEM gt4_donor_runtime "${GT4_DONOR}/runtime/src/iop/hw.cpp")
        list(APPEND gt4_donor_runtime "${GT4_LINUX_USB_RUNTIME}/hw.cpp")
        set_source_files_properties("${GT4_LINUX_USB_RUNTIME}/hw.cpp" PROPERTIES
            INCLUDE_DIRECTORIES "${GT4_DONOR}/runtime/src/iop;${GT4_NATIVE}")
        message(STATUS "Linux USB capsule: equals the slice409 pins (virtual Driving Force Pro)")
    endif()

    # TASK-058 on Linux (crash-safe saves): the memory card capsule of scripts/prepare_memcard_flush.py, as
    # GT4_MEMCARD_RUNTIME_SOURCE in native/CMakeLists.txt. Its iop/sio2.cpp writes the card through native/memcard_store.cpp
    # (a temporary file, flushed to disk, then renamed over the card) instead of rewriting the card in place, and the game
    # host writes a pending save at exit (GT4_MEMCARD_FLUSH_OVERLAY). sio2.cpp must equal its receipt and the slice408 pin.
    set(GT4_LINUX_MEMCARD_RUNTIME "" CACHE PATH "prepare_memcard_flush.py capsule (sio2.cpp, runtime.json)")
    set(gt4_linux_memcard_flush OFF)
    if(GT4_LINUX_MEMCARD_RUNTIME)
        if(NOT EXISTS "${GT4_LINUX_MEMCARD_RUNTIME}/sio2.cpp" OR NOT EXISTS "${GT4_LINUX_MEMCARD_RUNTIME}/runtime.json")
            message(FATAL_ERROR "GT4_LINUX_MEMCARD_RUNTIME needs sio2.cpp and runtime.json; derive it with prepare_memcard_flush.py")
        endif()
        file(READ "${GT4_LINUX_MEMCARD_RUNTIME}/runtime.json" gt4_memcard_receipt)
        string(JSON gt4_memcard_receipt_sha GET "${gt4_memcard_receipt}" sio2_sha256)
        file(READ "${gt4_release_manifest_file}" gt4_memcard_release)
        string(JSON gt4_memcard_pinned_sha GET "${gt4_memcard_release}" memcard_capsule_sha256 sio2.cpp)
        file(SHA256 "${GT4_LINUX_MEMCARD_RUNTIME}/sio2.cpp" gt4_memcard_actual)
        if(NOT gt4_memcard_actual STREQUAL gt4_memcard_receipt_sha OR NOT gt4_memcard_actual STREQUAL gt4_memcard_pinned_sha)
            message(FATAL_ERROR "Memory card sio2.cpp differs from its runtime.json or from docs/inputs/${gt4_release_manifest_name}")
        endif()
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${GT4_LINUX_MEMCARD_RUNTIME}/sio2.cpp")
        list(REMOVE_ITEM gt4_donor_runtime "${GT4_DONOR}/runtime/src/iop/sio2.cpp")
        list(APPEND gt4_donor_runtime "${GT4_LINUX_MEMCARD_RUNTIME}/sio2.cpp")
        set_source_files_properties("${GT4_LINUX_MEMCARD_RUNTIME}/sio2.cpp" PROPERTIES
            INCLUDE_DIRECTORIES "${GT4_DONOR}/runtime/src/iop;${GT4_NATIVE}")
        set(gt4_linux_memcard_flush ON)
        message(STATUS "Linux memory card capsule: equals the slice408 pin (atomic card writes, flush at exit)")
    endif()

    # TASK-027 IN-490 on Linux: the IPU capsule of scripts/prepare_ipu_fast.py, as GT4_IPU_RUNTIME_SOURCE in
    # native/CMakeLists.txt. Its ipu/ipu.cpp decodes the game's videos (behind the menus) with the bit reader, inverse DCT
    # and colour conversion of native/ipu_fast.hpp, exactly the donor's results. The receipt (runtime.json) must equal the
    # release pin (ipu_capsule_sha256) and pins ipu.cpp.
    set(GT4_LINUX_IPU_RUNTIME "" CACHE PATH "prepare_ipu_fast.py capsule (ipu.cpp, runtime.json)")
    if(GT4_LINUX_IPU_RUNTIME)
        if(NOT EXISTS "${GT4_LINUX_IPU_RUNTIME}/ipu.cpp" OR NOT EXISTS "${GT4_LINUX_IPU_RUNTIME}/runtime.json")
            message(FATAL_ERROR "GT4_LINUX_IPU_RUNTIME needs ipu.cpp and runtime.json; derive it with prepare_ipu_fast.py")
        endif()
        file(READ "${gt4_release_manifest_file}" gt4_ipu_release)
        string(JSON gt4_ipu_pinned_receipt GET "${gt4_ipu_release}" ipu_capsule_sha256)
        file(SHA256 "${GT4_LINUX_IPU_RUNTIME}/runtime.json" gt4_ipu_receipt_actual)
        file(READ "${GT4_LINUX_IPU_RUNTIME}/runtime.json" gt4_ipu_receipt)
        string(JSON gt4_ipu_receipt_sha GET "${gt4_ipu_receipt}" ipu_sha256)
        file(SHA256 "${GT4_LINUX_IPU_RUNTIME}/ipu.cpp" gt4_ipu_actual)
        if(NOT gt4_ipu_receipt_actual STREQUAL gt4_ipu_pinned_receipt OR NOT gt4_ipu_actual STREQUAL gt4_ipu_receipt_sha)
            message(FATAL_ERROR "IPU capsule differs from docs/inputs/${gt4_release_manifest_name} or from its runtime.json")
        endif()
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${GT4_LINUX_IPU_RUNTIME}/ipu.cpp"
            "${GT4_LINUX_IPU_RUNTIME}/runtime.json")
        list(REMOVE_ITEM gt4_donor_runtime "${GT4_DONOR}/runtime/src/ipu/ipu.cpp")
        list(APPEND gt4_donor_runtime "${GT4_LINUX_IPU_RUNTIME}/ipu.cpp")
        set_source_files_properties("${GT4_LINUX_IPU_RUNTIME}/ipu.cpp" PROPERTIES
            INCLUDE_DIRECTORIES "${GT4_DONOR}/runtime/src;${GT4_NATIVE}")
        message(STATUS "Linux IPU capsule: equals the slice408 pin (fast video decoder)")
    endif()

    # TASK-125 on Linux (issue #104, GT Auto bubbles): the SPU2 capsule of scripts/prepare_spu2_runtime.py, as
    # GT4_SPU2_RUNTIME_SOURCE in native/CMakeLists.txt. Its iop/spu2.cpp takes the exponential envelope decrease from
    # native/spu2_envelope.hpp, so a released voice reaches silence and is turned off instead of playing on at a low level.
    # The receipt (runtime.json) must equal the release pin (spu2_capsule_sha256) and pins spu2.cpp.
    set(GT4_LINUX_SPU2_RUNTIME "" CACHE PATH "prepare_spu2_runtime.py capsule (spu2.cpp, runtime.json)")
    if(GT4_LINUX_SPU2_RUNTIME)
        if(NOT EXISTS "${GT4_LINUX_SPU2_RUNTIME}/spu2.cpp" OR NOT EXISTS "${GT4_LINUX_SPU2_RUNTIME}/runtime.json")
            message(FATAL_ERROR "GT4_LINUX_SPU2_RUNTIME needs spu2.cpp and runtime.json; derive it with prepare_spu2_runtime.py")
        endif()
        file(READ "${gt4_release_manifest_file}" gt4_spu2_release)
        string(JSON gt4_spu2_pinned_receipt GET "${gt4_spu2_release}" spu2_capsule_sha256)
        file(SHA256 "${GT4_LINUX_SPU2_RUNTIME}/runtime.json" gt4_spu2_receipt_actual)
        file(READ "${GT4_LINUX_SPU2_RUNTIME}/runtime.json" gt4_spu2_receipt)
        string(JSON gt4_spu2_receipt_sha GET "${gt4_spu2_receipt}" spu2_sha256)
        file(SHA256 "${GT4_LINUX_SPU2_RUNTIME}/spu2.cpp" gt4_spu2_actual)
        if(NOT gt4_spu2_receipt_actual STREQUAL gt4_spu2_pinned_receipt OR NOT gt4_spu2_actual STREQUAL gt4_spu2_receipt_sha)
            message(FATAL_ERROR "SPU2 capsule differs from docs/inputs/${gt4_release_manifest_name} or from its runtime.json")
        endif()
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${GT4_LINUX_SPU2_RUNTIME}/spu2.cpp"
            "${GT4_LINUX_SPU2_RUNTIME}/runtime.json")
        list(REMOVE_ITEM gt4_donor_runtime "${GT4_DONOR}/runtime/src/iop/spu2.cpp")
        list(APPEND gt4_donor_runtime "${GT4_LINUX_SPU2_RUNTIME}/spu2.cpp")
        set_source_files_properties("${GT4_LINUX_SPU2_RUNTIME}/spu2.cpp" PROPERTIES
            INCLUDE_DIRECTORIES "${GT4_DONOR}/runtime/src/iop;${GT4_NATIVE}")
        message(STATUS "Linux SPU2 capsule: equals the slice408 pin (envelope decrease reaches silence)")
    endif()

    add_library(gt4_ps2runtime_vulkan STATIC ${gt4_donor_runtime} "${GT4_LINUX_PORT_DIR}/gs.cpp"
        "${GT4_LINUX_PORT_DIR}/gpu.cpp" "${GT4_NATIVE}/native_vulkan.cpp")
    # TASK-134 fast headers, on by default as in native/CMakeLists.txt: the donor's runtime headers with exact faster forms
    # of fp::add, fp::mul, the VU0 macro operations (native/fp4.hpp) and vfix. The release VU0 table includes ps2/fp4.hpp
    # from this folder. native_vu_fast_ops compares each form with the donor's.
    option(GT4_FAST_HEADERS "Build the runtime with the exact faster donor headers" ON)
    if(GT4_FAST_HEADERS)
        set(GT4_PYTHON "${CMAKE_SOURCE_DIR}/private/tooling-venv/bin/python" CACHE FILEPATH "Python for the derivation scripts")
        set(gt4_fast_headers "${CMAKE_BINARY_DIR}/fast_headers")
        execute_process(COMMAND "${GT4_PYTHON}" -I "${CMAKE_SOURCE_DIR}/scripts/prepare_fast_headers.py" "${GT4_DONOR}"
                        "${gt4_fast_headers}" RESULT_VARIABLE gt4_fast_result)
        if(NOT gt4_fast_result EQUAL 0)
            message(FATAL_ERROR "scripts/prepare_fast_headers.py failed")
        endif()
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/scripts/prepare_fast_headers.py"
            "${GT4_NATIVE}/fp4.hpp")
        target_include_directories(gt4_ps2runtime_vulkan BEFORE PUBLIC "${gt4_fast_headers}")
        add_executable(vu_fast_ops_fixture "${GT4_NATIVE}/vu_fast_ops_fixture.cpp")
        target_include_directories(vu_fast_ops_fixture PRIVATE "${gt4_fast_headers}" "${CMAKE_SOURCE_DIR}/tools/vu_recomp/src"
            "${GT4_DONOR}/runtime/include" "${GT4_DONOR}/runtime/src" "${GT4_NATIVE}")
        add_test(NAME native_vu_fast_ops COMMAND $<TARGET_FILE:vu_fast_ops_fixture>)
    elseif(gt4_linux_aot)
        message(FATAL_ERROR "The release VU0 table needs GT4_FAST_HEADERS (it includes ps2/fp4.hpp)")
    endif()
    if(GT4_LINUX_LICENSE_GUARD)
        target_link_libraries(gt4_ps2runtime_vulkan PUBLIC gt4_license_guard gt4_quickfix)
    endif()
    if(gt4_linux_memcard_flush)
        target_link_libraries(gt4_ps2runtime_vulkan PUBLIC gt4_memcard)
    endif()

    # TASK-074 game patches: the game library from the release's translated units (the slice217 aspect units with the
    # hook sites of scripts/camera360_units.py), built with the fast headers as the release builds it. The folder must
    # equal the slice408 output inventory pin, else the build stops.
    #
    # TASK-090 (docs/linux/L5-COREGS3.md): with GT4_COREGS3=ON the folder must instead be scripts/coregs3_units.py's
    # output from those units. The check then takes the CoreGS 3.0 insertions out of the five instrumented units (and
    # requires that putting them back gives the files byte for byte), and the result must equal the same slice408 pin:
    # the hooks are the only difference from the release.
    set(GT4_LINUX_GAME_UNITS "" CACHE PATH "camera360_units.py output equal to the release's units (slice408 pin)")
    option(GT4_COREGS3 "Link the CoreGS 3.0 observe-only capture hooks (GT4_LINUX_GAME_UNITS from scripts/coregs3_units.py)"
        OFF)
    if(GT4_LINUX_GAME_UNITS)
        if(NOT GT4_FAST_HEADERS)
            message(FATAL_ERROR "The release units are built with the fast headers (GT4_FAST_HEADERS=ON)")
        endif()
        if(GT4_COREGS3)
            set(gt4_units_mode coregs3)
        else()
            set(gt4_units_mode release)
        endif()
        execute_process(COMMAND "${GT4_PYTHON}" -c [=[
import hashlib, json, sys
from pathlib import Path
sys.path.insert(0, sys.argv[1])
import camera360_units as units
folder, pin_file, mode = Path(sys.argv[2]), sys.argv[3], sys.argv[4]
records = units.inventory(folder)
if mode == 'coregs3':
    import coregs3_units
    instrumented = {unit for unit, *_ in coregs3_units.INSERTS}
    for record in records:
        if record['path'] not in instrumented:
            continue
        text = (folder / record['path']).read_text(encoding='utf-8')
        original = coregs3_units.remove_insertions(record['path'], text)
        if coregs3_units.apply_insertions(record['path'], original) != text:
            print('the CoreGS 3.0 insertions of ' + record['path'] + ' are not exactly the scripted ones')
            sys.exit(1)
        data = original.encode('utf-8')
        record['size_bytes'] = len(data)
        record['sha256'] = hashlib.sha256(data).hexdigest()
digest = units.inventory_digest(records)
pin = json.load(open(pin_file))['camera360_units']['output_inventory_sha256']
print(digest)
sys.exit(0 if digest == pin else 1)
]=] "${CMAKE_SOURCE_DIR}/scripts" "${GT4_LINUX_GAME_UNITS}" "${gt4_release_manifest_file}" "${gt4_units_mode}"
            RESULT_VARIABLE gt4_units_result OUTPUT_VARIABLE gt4_units_digest OUTPUT_STRIP_TRAILING_WHITESPACE)
        if(NOT gt4_units_result EQUAL 0)
            message(FATAL_ERROR "GT4_LINUX_GAME_UNITS (${gt4_units_mode}) inventory ${gt4_units_digest} differs from the "
                                "slice408 pin")
        endif()
        if(GT4_COREGS3)
            message(STATUS "Linux game units: release inventory ${gt4_units_digest} plus the CoreGS 3.0 hooks")
        else()
            message(STATUS "Linux game units: release inventory ${gt4_units_digest}")
        endif()
        file(GLOB gt4_game_unit_sources "${GT4_LINUX_GAME_UNITS}/*.cpp")
        add_library(gt4_game_units STATIC ${gt4_game_unit_sources})
        target_include_directories(gt4_game_units BEFORE PRIVATE "${gt4_fast_headers}")
        target_include_directories(gt4_game_units PRIVATE "${GT4_LINUX_GAME_UNITS}" "${GT4_DONOR}/runtime/include")
        target_compile_options(gt4_game_units PRIVATE -Wno-unused-label -Wno-unused-variable -fPIE)
        set(gt4_linux_library gt4_game_units)
    endif()

    # The host functions the release units call (camera_360_hook.cpp, fov_adjust_hook.cpp, display_aspect_hook.cpp: they
    # read guest registers and RAM, so they belong to the game executable, as in gt4vulkan on Windows). Linked with every
    # game executable; with the baseline library nothing calls them.
    add_library(gt4_patch_hooks STATIC "${GT4_NATIVE}/camera_360_hook.cpp" "${GT4_NATIVE}/fov_adjust_hook.cpp"
        "${GT4_NATIVE}/display_aspect_hook.cpp")
    target_link_libraries(gt4_patch_hooks PUBLIC gt4_ps2runtime_vulkan gt4_quickfix)
    target_compile_options(gt4_patch_hooks PRIVATE ${GT4_WARNINGS})
    # TASK-090: the host side of the observe-only hooks scripts/coregs3_units.py inserts (only with those units).
    if(GT4_COREGS3)
        if(NOT GT4_LINUX_GAME_UNITS)
            message(FATAL_ERROR "GT4_COREGS3=ON needs GT4_LINUX_GAME_UNITS from scripts/coregs3_units.py")
        endif()
        target_sources(gt4_patch_hooks PRIVATE "${GT4_NATIVE}/coregs3/coregs3_hooks.cpp")
        target_link_libraries(gt4_patch_hooks PUBLIC gt4_coregs3)
        target_compile_definitions(gt4_patch_hooks PUBLIC GT4_COREGS3_HOOKS)
    endif()

    if(gt4_linux_aot)
        target_include_directories(gt4_ps2runtime_vulkan PUBLIC "${CMAKE_SOURCE_DIR}/tools/vu_recomp/src")
        target_compile_definitions(gt4_ps2runtime_vulkan PUBLIC GT4_PERF_PROBE)
        target_link_libraries(gt4_ps2runtime_vulkan PUBLIC gt4_mtvu_runtime)
        if(gt4_capsule_gs_stream)
            # TASK-074 CoreGS: the GS stream seam with GT4_RENDERER=hw taken in process by CoreGS (native/hw_gs). The
            # GS process transport compiles but refuses on Linux (gs_stream_ipc.cpp); the port must come from
            # prepare_external_vulkan.py --gs-stream-hooks --linux-surfaces.
            file(STRINGS "${GT4_LINUX_PORT_DIR}/gs.cpp" gt4_port_stream_hook REGEX "attach_linux_window")
            if(NOT gt4_port_stream_hook)
                message(FATAL_ERROR "The --gs-stream capsule needs a port derived with --gs-stream-hooks --linux-surfaces")
            endif()
            gt4_host_library(gt4_gs_stream gs_stream/gs_stream_ipc.cpp gs_stream/gs_stream_file.cpp
                gs_stream/gs_readback_probe.cpp)
            target_include_directories(gt4_gs_stream PUBLIC "${GT4_NATIVE}/gs_stream")
            add_library(gt4_hw_stream_sink STATIC "${GT4_HW}/hw_gs_stream_sink.cpp" "${GT4_HW}/hw_gs_prepare.cpp"
                "${GT4_HW}/hw_cpu_sampler_linux.cpp")
            target_include_directories(gt4_hw_stream_sink PRIVATE "${GT4_NATIVE}")
            target_link_libraries(gt4_hw_stream_sink PUBLIC gt4_hw_backend gt4_quickfix)
            gt4_hw_compile(gt4_hw_stream_sink)
            gt4_host_library(gt4_gs_stream_client gs_stream/gs_stream_client.cpp)
            target_link_libraries(gt4_gs_stream_client PUBLIC gt4_gs_stream gt4_perf_probe gt4_install_paths gt4_quickfix
                gt4_hw_stream_sink)
            target_compile_definitions(gt4_gs_stream_client PRIVATE GT4_GS_STREAM_HW INTERFACE GT4_GS_STREAM_CLIENT)
            target_link_libraries(gt4_ps2runtime_vulkan PUBLIC gt4_gs_stream_client)
        endif()

        # The AOT controls of tools/vu_recomp (registered as in the root CMakeLists.txt): the emitter's fixture corpus
        # against the donor interpreter, and the release VU1/VU0 tables in the linked runtime against the interpreter.
        set(gt4_vu_fixture_root "${CMAKE_BINARY_DIR}/vu_recomp")
        add_executable(gt4_vu_fixture_writer "${gt4_vu_tests}/fixture_writer.cpp")
        target_link_libraries(gt4_vu_fixture_writer PRIVATE gt4_vu_fixtures)
        add_custom_command(
            OUTPUT "${gt4_vu_fixture_root}/generated/vu1_generated.cpp" "${gt4_vu_fixture_root}/generated/manifest.json"
            COMMAND "${CMAKE_COMMAND}" -E rm -rf "${gt4_vu_fixture_root}/corpus" "${gt4_vu_fixture_root}/generated"
            COMMAND $<TARGET_FILE:gt4_vu_fixture_writer> "${gt4_vu_fixture_root}/corpus"
            COMMAND $<TARGET_FILE:gt4_vu_recomp> "${gt4_vu_fixture_root}/corpus" "${gt4_vu_fixture_root}/generated"
            DEPENDS gt4_vu_fixture_writer gt4_vu_recomp VERBATIM)
        add_executable(gt4_vu_differential_tests "${gt4_vu_tests}/differential_tests.cpp" "${gt4_vu_tests}/gif_capture.cpp"
            "${gt4_vu_fixture_root}/generated/vu1_generated.cpp")
        set_source_files_properties("${gt4_vu_fixture_root}/generated/vu1_generated.cpp" PROPERTIES
            COMPILE_OPTIONS "-Wno-unused-label")
        add_executable(gt4_vu1_aot_registry_test "${gt4_vu_tests}/vu1_aot_registry_test.cpp" "${gt4_vu_tests}/gif_capture.cpp")
        add_executable(gt4_vu0_differential_tests "${gt4_vu_tests}/vu0_differential_tests.cpp" "${gt4_vu_tests}/gif_capture.cpp")
        add_executable(gt4_vu0_aot_registry_test "${gt4_vu_tests}/vu0_aot_registry_test.cpp" "${gt4_vu_tests}/gif_capture.cpp")
        foreach(vu_test IN ITEMS gt4_vu_differential_tests gt4_vu1_aot_registry_test gt4_vu0_differential_tests
                                 gt4_vu0_aot_registry_test)
            target_include_directories(${vu_test} PRIVATE "${gt4_vu_src}" "${gt4_vu_tests}")
            target_link_libraries(${vu_test} PRIVATE gt4_vu_fixtures gt4_ps2runtime_vulkan)
        endforeach()
        set(GT4_LINUX_VU0_IMAGE "" CACHE FILEPATH "Pinned VU0 image (scripts/vu0_image.py build) for the VU0 AOT controls")
        add_test(NAME vu_recomp_differential COMMAND $<TARGET_FILE:gt4_vu_differential_tests>)
        add_test(NAME vu1_aot_registry COMMAND $<TARGET_FILE:gt4_vu1_aot_registry_test>)
        set_tests_properties(vu_recomp_differential vu1_aot_registry PROPERTIES RUN_SERIAL TRUE TIMEOUT 1800
            WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}" ENVIRONMENT "GT4_VU_CORPUS_DIR=")
        if(GT4_LINUX_VU0_IMAGE)
            add_test(NAME vu0_aot_registry COMMAND $<TARGET_FILE:gt4_vu0_aot_registry_test> "${GT4_LINUX_VU0_IMAGE}")
            add_test(NAME vu0_aot_differential COMMAND $<TARGET_FILE:gt4_vu0_differential_tests> "${GT4_LINUX_VU0_IMAGE}")
            set_tests_properties(vu0_aot_registry vu0_aot_differential PROPERTIES RUN_SERIAL TRUE TIMEOUT 3600
                WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
        endif()
    endif()
    target_include_directories(gt4_ps2runtime_vulkan PUBLIC "${GT4_DONOR}/runtime/include" "${GT4_DONOR}/runtime/src"
        "${GT4_DONOR}/runtime/src/gs" "${GT4_NATIVE}" "${GT4_LINUX_PORT_DIR}")
    target_compile_definitions(gt4_ps2runtime_vulkan PUBLIC PS2_GPU GT4_VULKAN_SHADER_DIR="${GT4_LINUX_SHADER_DIR}")
    target_link_libraries(gt4_ps2runtime_vulkan PUBLIC gt4_pacing gt4_quickfix gt4_install_paths gt4_vulkan_extensions
        gt4_usb gt4_perf_probe Threads::Threads ${CMAKE_DL_LIBS})

    add_executable(vulkan_fixture "${GT4_NATIVE}/fixture.cpp")
    target_link_libraries(vulkan_fixture PRIVATE gt4_ps2runtime_vulkan)
    # Same checks as the Windows native_vulkan_pixels entries, minus presentation (headless until L2). The default
    # entry runs on the loader's choice of GPU; the lavapipe entry forces Mesa's software driver when it is installed.
    add_test(NAME native_vulkan_pixels COMMAND $<TARGET_FILE:vulkan_fixture>)
    add_test(NAME native_vulkan_pixels_sync COMMAND $<TARGET_FILE:vulkan_fixture>)
    set_tests_properties(native_vulkan_pixels_sync PROPERTIES ENVIRONMENT "GT4_GS_SYNC=1")
    set(gt4_tests_vulkan native_vulkan_pixels native_vulkan_pixels_sync)
    find_file(GT4_LAVAPIPE_ICD lvp_icd.x86_64.json PATHS /usr/share/vulkan/icd.d /etc/vulkan/icd.d NO_DEFAULT_PATH)
    if(GT4_LAVAPIPE_ICD)
        add_test(NAME native_vulkan_pixels_lavapipe COMMAND $<TARGET_FILE:vulkan_fixture>)
        set_tests_properties(native_vulkan_pixels_lavapipe PROPERTIES ENVIRONMENT "VK_DRIVER_FILES=${GT4_LAVAPIPE_ICD}")
        list(APPEND gt4_tests_vulkan native_vulkan_pixels_lavapipe)
    endif()
    set_tests_properties(${gt4_tests_vulkan} PROPERTIES RUN_SERIAL TRUE TIMEOUT 300
        PASS_REGULAR_EXPRESSION "PASS: real Vulkan" WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")

    # A game library: the v2.00 producer's, or the release units (v2.00 or Spec II), which replace it.
    if(gt4_linux_library)
        # TASK-074 L2: the game in an SDL3 window (native/linux/sdl_window.cpp). It needs a port derived with
        # scripts/prepare_external_vulkan.py --linux-surfaces, whose attach_surface takes X11 and Wayland handles.
        file(STRINGS "${GT4_LINUX_PORT_DIR}/gpu.cpp" gt4_linux_surface_attach REGEX "g_vulkan\\.attach_x11")
        if(NOT SDL3_FOUND)
            message(STATUS "gt4_linux_window not built: SDL3 (CMake package) not found")
        elseif(NOT gt4_linux_surface_attach)
            message(STATUS "gt4_linux_window not built: derive GT4_LINUX_PORT_DIR with --linux-surfaces")
        else()
            # The port's main.cpp runs as gt4_donor_main behind native/linux/linux_main.cpp (as game_main.cpp on Windows),
            # with the game patches' host functions the release units call.
            # The port's main.cpp is compiled once more on its own, renamed (source properties are per directory and
            # the headless runners keep it as their main).
            add_library(gt4_port_donor_main OBJECT "${GT4_LINUX_PORT_DIR}/main.cpp")
            target_compile_definitions(gt4_port_donor_main PRIVATE PS2_WINDOW main=gt4_donor_main)
            target_link_libraries(gt4_port_donor_main PRIVATE gt4_ps2runtime_vulkan)
            add_executable(gt4_linux_window $<TARGET_OBJECTS:gt4_port_donor_main> "${GT4_NATIVE}/linux/linux_main.cpp"
                "${GT4_NATIVE}/linux/sdl_window.cpp" "${GT4_NATIVE}/linux/sdl_audio.cpp" "${GT4_NATIVE}/sdl_gamepad.cpp"
                "${GT4_NATIVE}/frame_clock.cpp" "${GT4_NATIVE}/linux/libm_atan2f.cpp")
            # TASK-074 L4 (docs/linux/L4-COMPAT.md): the game's own correctly rounded atan2f (CORE-MATH, as glibc 2.43),
            # so VU EATAN results do not depend on the system's glibc. Exact IEEE arithmetic: no contraction there.
            set_source_files_properties("${GT4_NATIVE}/linux/libm_atan2f.cpp" PROPERTIES COMPILE_OPTIONS "-ffp-contract=off")
            target_compile_definitions(gt4_linux_window PRIVATE PS2_WINDOW)
            if(TARGET gt4_hw_stream_sink)
                # TASK-074 L4: `--prepare-shaders` for the launcher, as gt4vulkan on Windows (IN-507).
                target_compile_definitions(gt4_linux_window PRIVATE GT4_HW_SHADER_PREPARE)
            endif()
            if(gt4_linux_memcard_flush)
                target_compile_definitions(gt4_linux_window PRIVATE GT4_MEMCARD_FLUSH_OVERLAY)
            endif()
            set_source_files_properties("${GT4_LINUX_PORT_DIR}/main.cpp" PROPERTIES
                COMPILE_OPTIONS "-include;${GT4_NATIVE}/host_compat.hpp")
            target_compile_options(gt4_linux_window PRIVATE ${GT4_WARNINGS})
            target_link_libraries(gt4_linux_window PRIVATE gt4_controls gt4_pad_mapping gt4_wheel gt4_linux_standalone SDL3::SDL3
                "$<LINK_GROUP:RESCAN,${gt4_linux_library},gt4_patch_hooks,gt4_ps2runtime_vulkan>")
        endif()

        # The port's main.cpp is the donor host with PS2_GS=gpu forced (no silent CPU raster fallback); its
        # _putenv_s call comes from native/host_compat.hpp.
        add_executable(gt4_vulkan_headless_smoke "${GT4_LINUX_PORT_DIR}/main.cpp")
        target_compile_options(gt4_vulkan_headless_smoke PRIVATE -include "${GT4_NATIVE}/host_compat.hpp")
        target_link_libraries(gt4_vulkan_headless_smoke PRIVATE
            "$<LINK_GROUP:RESCAN,${gt4_linux_library},gt4_patch_hooks,gt4_ps2runtime_vulkan>")
    endif()
endif()
