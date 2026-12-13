# TASK-090 on Linux (L5-COREGS3.md at git 1fbd6bf5): the CoreGS 3.0 core library, its fixtures and offline tools.
#
# The same targets, sources and tests as the TASK-090 blocks of native/CMakeLists.txt, which stays the Windows build
# file. Included twice by cmake/LinuxHost.cmake:
#   - GT4_COREGS3_LINUX_PART=core, before cmake/LinuxCoreGS.cmake: gt4_coregs3 (pure C++), the fixtures and tools that
#     need nothing else. CoreGS 2.0's backend links gt4_coregs3 (the live `present` layer reads its frame ring), so the
#     library has to exist first, as on Windows.
#   - GT4_COREGS3_LINUX_PART=textures, after cmake/LinuxCoreGS.cmake when GT4_LINUX_HW_GS=ON: the texture decoder, the
#     per-frame texture table and the HUD layer, which reuse CoreGS 2.0's local memory, CLUT, LOD and replacement
#     libraries, plus their fixtures and the texture tool.
# The observe-only hooks (coregs3_hooks.cpp) are not here: they belong to the game executable and only to a build whose
# EE library carries the calls scripts/coregs3_units.py inserts (GT4_COREGS3=ON).
# Differences from the Windows file: -Wall -Wextra instead of /W4; nothing else.

if(GT4_COREGS3_LINUX_PART STREQUAL "core")
    add_library(gt4_coregs3 STATIC
        "${GT4_NATIVE}/coregs3/coregs3_scene.cpp" "${GT4_NATIVE}/coregs3/coregs3_chain.cpp"
        "${GT4_NATIVE}/coregs3/coregs3_vif.cpp" "${GT4_NATIVE}/coregs3/coregs3_shape.cpp"
        "${GT4_NATIVE}/coregs3/coregs3_render.cpp" "${GT4_NATIVE}/coregs3/coregs3_vertex.cpp"
        "${GT4_NATIVE}/coregs3/coregs3_lighting.cpp" "${GT4_NATIVE}/coregs3/coregs3_png.cpp"
        "${GT4_NATIVE}/coregs3/coregs3_gif.cpp" "${GT4_NATIVE}/coregs3/coregs3_timeline.cpp"
        "${GT4_NATIVE}/coregs3/coregs3_presentation.cpp" "${GT4_NATIVE}/coregs3/coregs3_host_clock.cpp"
        "${GT4_NATIVE}/coregs3/coregs3_present.cpp" "${GT4_NATIVE}/coregs3/coregs3_sampler.cpp"
        "${GT4_NATIVE}/coregs3/coregs3_tap_file.cpp" "${GT4_NATIVE}/coregs3/coregs3_reflection.cpp"
        "${GT4_NATIVE}/coregs3/coregs3_vram.cpp" "${GT4_NATIVE}/coregs3/coregs3_world.cpp"
        "${GT4_NATIVE}/coregs3/coregs3_gsstream_file.cpp" "${GT4_NATIVE}/coregs3/coregs3_gsdecode.cpp"
        "${GT4_NATIVE}/coregs3/coregs3_wet_composite.cpp" "${GT4_NATIVE}/coregs3/coregs3_live_world.cpp")
    target_include_directories(gt4_coregs3 PUBLIC "${GT4_NATIVE}/coregs3" PRIVATE "${GT4_NATIVE}")
    target_compile_options(gt4_coregs3 PRIVATE ${GT4_WARNINGS})

    # gt4_coregs3_fixture(<target> <test name> <sources...>): a fixture linked with gt4_coregs3 and registered in CTest.
    function(gt4_coregs3_fixture target test_name)
        list(TRANSFORM ARGN PREPEND "${GT4_NATIVE}/coregs3/")
        add_executable(${target} ${ARGN})
        target_link_libraries(${target} PRIVATE gt4_coregs3)
        target_include_directories(${target} PRIVATE "${GT4_NATIVE}")
        target_compile_options(${target} PRIVATE ${GT4_WARNINGS})
        add_test(NAME ${test_name} COMMAND $<TARGET_FILE:${target}>)
    endfunction()

    gt4_coregs3_fixture(coregs3_fixture native_coregs3 coregs3_fixture.cpp)
    gt4_coregs3_fixture(coregs3_vertex_fixture native_coregs3_vertex coregs3_vertex_fixture.cpp)
    gt4_coregs3_fixture(coregs3_lighting_fixture native_coregs3_lighting coregs3_lighting_fixture.cpp)
    gt4_coregs3_fixture(coregs3_lighting_families_fixture native_coregs3_lighting_families
        coregs3_lighting_families_fixture.cpp)
    gt4_coregs3_fixture(coregs3_live_world_fixture native_coregs3_live_world coregs3_live_world_fixture.cpp)
    gt4_coregs3_fixture(coregs3_timeline_fixture native_coregs3_timeline coregs3_timeline_fixture.cpp)
    gt4_coregs3_fixture(coregs3_presentation_fixture native_coregs3_presentation coregs3_presentation_fixture.cpp)
    gt4_coregs3_fixture(coregs3_host_clock_fixture native_coregs3_host_clock coregs3_host_clock_fixture.cpp)
    gt4_coregs3_fixture(coregs3_texture_fixture native_coregs3_texture coregs3_texture_fixture.cpp)
    gt4_coregs3_fixture(coregs3_sampler_fixture native_coregs3_sampler coregs3_sampler_fixture.cpp)
    gt4_coregs3_fixture(coregs3_reflection_fixture native_coregs3_reflection coregs3_reflection_fixture.cpp)
    gt4_coregs3_fixture(coregs3_track_fixture native_coregs3_track coregs3_track_fixture.cpp)
    gt4_coregs3_fixture(coregs3_wet_composite_fixture native_coregs3_wet_composite coregs3_wet_composite_fixture.cpp)
    # The `.gt4gs` writer is compiled into these two directly (gt4_mtvu_runtime carries the donor worker), and they
    # take a work directory, as on Windows.
    foreach(gt4_coregs3_stream_fixture IN ITEMS gsstream gsdecode)
        add_executable(coregs3_${gt4_coregs3_stream_fixture}_fixture
            "${GT4_NATIVE}/coregs3/coregs3_${gt4_coregs3_stream_fixture}_fixture.cpp"
            "${GT4_NATIVE}/coregs3/coregs3_gsstream.cpp")
        target_link_libraries(coregs3_${gt4_coregs3_stream_fixture}_fixture PRIVATE gt4_coregs3)
        target_include_directories(coregs3_${gt4_coregs3_stream_fixture}_fixture PRIVATE "${GT4_NATIVE}")
        target_compile_options(coregs3_${gt4_coregs3_stream_fixture}_fixture PRIVATE ${GT4_WARNINGS})
        add_test(NAME native_coregs3_${gt4_coregs3_stream_fixture}
            COMMAND $<TARGET_FILE:coregs3_${gt4_coregs3_stream_fixture}_fixture>
            "${CMAKE_BINARY_DIR}/coregs3_${gt4_coregs3_stream_fixture}_work")
    endforeach()

    # The offline tools: a capture in, a native PNG out (gt4_coregs3_render); the VU1 tap analysis (gt4_coregs3_tap);
    # the `.gt4gs` PATH2/PATH3 stream tool (gt4_coregs3_gs).
    foreach(gt4_coregs3_tool IN ITEMS render tap gs)
        add_executable(gt4_coregs3_${gt4_coregs3_tool} "${GT4_NATIVE}/tools/coregs3_${gt4_coregs3_tool}_main.cpp")
        target_link_libraries(gt4_coregs3_${gt4_coregs3_tool} PRIVATE gt4_coregs3)
        target_include_directories(gt4_coregs3_${gt4_coregs3_tool} PRIVATE "${GT4_NATIVE}")
        target_compile_options(gt4_coregs3_${gt4_coregs3_tool} PRIVATE ${GT4_WARNINGS})
    endforeach()
elseif(GT4_COREGS3_LINUX_PART STREQUAL "textures")
    target_sources(gt4_coregs3 PRIVATE "${GT4_NATIVE}/coregs3/coregs3_texture.cpp"
        "${GT4_NATIVE}/coregs3/coregs3_texture_frame.cpp" "${GT4_NATIVE}/coregs3/coregs3_hud.cpp")
    target_link_libraries(gt4_coregs3 PUBLIC gt4_hw_core hw_gs_replace hw_gs_lod)
    target_compile_definitions(gt4_coregs3 PUBLIC GT4_COREGS3_TEXTURES)

    gt4_coregs3_fixture(coregs3_texture_decode_fixture native_coregs3_texture_decode coregs3_texture_decode_fixture.cpp)
    gt4_coregs3_fixture(coregs3_texture_state_fixture native_coregs3_texture_state coregs3_texture_state_fixture.cpp)
    gt4_coregs3_fixture(coregs3_pass_texture_fixture native_coregs3_pass_textures coregs3_pass_texture_fixture.cpp)
    gt4_coregs3_fixture(coregs3_car_pair_memory_fixture native_coregs3_car_pair_memory coregs3_car_pair_memory_fixture.cpp)
    gt4_coregs3_fixture(coregs3_target_copy_fixture native_coregs3_target_copy coregs3_target_copy_fixture.cpp)
    gt4_coregs3_fixture(coregs3_wet_live_fixture native_coregs3_wet_live coregs3_wet_live_fixture.cpp)
    gt4_coregs3_fixture(coregs3_wet_reflection_fixture native_coregs3_wet_reflection
        coregs3_wet_reflection_fixture.cpp)
    gt4_coregs3_fixture(coregs3_hud_fixture native_coregs3_hud coregs3_hud_fixture.cpp)

    add_executable(gt4_coregs3_texture "${GT4_NATIVE}/tools/coregs3_texture_main.cpp")
    target_link_libraries(gt4_coregs3_texture PRIVATE gt4_coregs3)
    target_include_directories(gt4_coregs3_texture PRIVATE "${GT4_NATIVE}")
    target_compile_options(gt4_coregs3_texture PRIVATE ${GT4_WARNINGS})
else()
    message(FATAL_ERROR "cmake/LinuxCoreGS3.cmake: set GT4_COREGS3_LINUX_PART to core or textures")
endif()
