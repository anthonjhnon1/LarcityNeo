cmake_minimum_required(VERSION 3.28)
project(larpcity LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(LARP_TESTS "Build unit tests" ON)

# Zydis 4.1.1 (MIT, third_party/zydis): x86-64 decoding for the loader
# (relocate, replay, console_insn), in place of iced-x86. Added before our
# warning flags so they do not apply to it.
enable_language(C)
if(MSVC)
  enable_language(ASM_MASM)  # loader/replay_thunk.asm
endif()
set(ZYDIS_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
set(ZYDIS_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(ZYDIS_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(ZYDIS_BUILD_DOXYGEN OFF CACHE BOOL "" FORCE)
set(ZYDIS_BUILD_MAN OFF CACHE BOOL "" FORCE)
set(ZYDIS_BUILD_SHARED_LIB OFF CACHE BOOL "" FORCE)
set(ZYDIS_FEATURE_ENCODER OFF CACHE BOOL "" FORCE)
set(ZYCORE_BUILD_SHARED_LIB OFF CACHE BOOL "" FORCE)
add_subdirectory(third_party/zydis EXCLUDE_FROM_ALL SYSTEM)

# D3D12 Memory Allocator 3.3.0 (MIT, third_party/d3d12ma, as the release's larp-gpu builds it): the heaps of
# gpu/texheap.h. Added before our warning flags, as Zydis; its namespace is renamed so that it links beside the
# Rust layer's own copy of it.
if(WIN32)
  add_library(larp_d3d12ma STATIC third_party/d3d12ma/D3D12MemAlloc.cpp)
  target_include_directories(larp_d3d12ma SYSTEM PUBLIC third_party/d3d12ma)
  target_compile_definitions(larp_d3d12ma PUBLIC D3D12MA=larp_d3d12ma NOMINMAX WIN32_LEAN_AND_MEAN)
  if(MSVC)
    target_compile_options(larp_d3d12ma PRIVATE /w)
  endif()
endif()

if(MSVC)
  # C++ only: MASM (loader/replay_thunk.asm) takes none of these.
  add_compile_options("$<$<COMPILE_LANGUAGE:CXX>:/W4;/WX;/permissive-;/Zc:__cplusplus;/Zc:preprocessor;/utf-8;/EHsc;/GR-;/wd4324>")
  # 4324: padding from alignas, intended
  add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
  # No path of the build machine in what is built: `__FILE__`, `std::source_location` and `assert` name a file
  # from the tree's root (`src\core\log.cpp`), and the program names its .pdb by file name alone, not by the
  # folder it was linked in. (cmake/RustGpu.cmake does the same for the Rust layer.)
  add_compile_options("$<$<COMPILE_LANGUAGE:CXX>:/d1trimfile:${PROJECT_SOURCE_DIR}/>")
  add_link_options("$<$<STREQUAL:$<TARGET_PROPERTY:TYPE>,EXECUTABLE>:/PDBALTPATH:%_PDB%>")
else()
  add_compile_options(-Wall -Wextra -Werror -fno-rtti)
endif()

include(cmake/LarpTarget.cmake)

larp_library(larp_core
  src/core/counters.cpp
  src/core/base.cpp
  src/core/arena.cpp
  src/core/hash.cpp
  src/core/hash_avx2.cpp
  src/core/cpu.cpp
  src/core/crc32.cpp
  src/core/log.cpp
  src/core/perf_log.cpp
  src/core/config.cpp
  $<IF:$<PLATFORM_ID:Windows>,src/core/platform_win.cpp,src/core/platform_posix.cpp>)

# The BCPack table file becomes a C array (larp_bcpack_tables).
set(LARP_BCPACK_BIN ${PROJECT_SOURCE_DIR}/src/formats/bcpack_tables.bin)
set(LARP_BCPACK_CPP ${CMAKE_BINARY_DIR}/gen/bcpack_tables.cpp)
add_custom_command(OUTPUT ${LARP_BCPACK_CPP}
  COMMAND ${CMAKE_COMMAND} -DIN=${LARP_BCPACK_BIN} -DOUT=${LARP_BCPACK_CPP} -DNAME=larp_bcpack_tables
          -P ${PROJECT_SOURCE_DIR}/cmake/Embed.cmake
  DEPENDS ${LARP_BCPACK_BIN} ${PROJECT_SOURCE_DIR}/cmake/Embed.cmake)

larp_library(larp_formats
  src/formats/deflate.cpp
  src/formats/bcpack.cpp
  src/formats/xma.cpp
  src/formats/texture.cpp
  src/formats/gfx.cpp
  ${LARP_BCPACK_CPP})
target_link_libraries(larp_formats PUBLIC larp_core)
# Issue #28: MSVC 19.50 and later (Visual Studio 18) at /O2 build a deflate.cpp that cannot decode
# fixed-Huffman blocks (the empty fixed block and the fixed "aaaaa" stream are refused). Its SSA optimizer
# off for this one file makes it right; `larp run` checks the decoder at its start either way (run.cpp).
if(MSVC AND CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL 19.50)
  set_source_files_properties(src/formats/deflate.cpp TARGET_DIRECTORY larp_formats PROPERTIES
    COMPILE_OPTIONS "/d2SSAOptimizer-")
endif()

# The tree this binary was built from, for `ensure_outside_repo`'s first rule (a developer's cache folder below
# the tree). Not in a test release (-DNEO_RELEASE=ON): the path of the build machine does not go into a
# published program, and the second rule (a `.larp-root` in any folder above) still holds there.
if(NOT NEO_RELEASE)
  target_compile_definitions(larp_core PRIVATE LARP_SOURCE_ROOT="${PROJECT_SOURCE_DIR}")
endif()

larp_library(larp_pe
  src/pe/image.cpp)
target_link_libraries(larp_pe PUBLIC larp_core)

larp_library(larp_game
  src/game/sgd5.cpp
  src/game/hooks.cpp
  src/game/mips.cpp
  src/game/subrender.cpp
  src/game/settings.cpp
  src/game/prompts.cpp
  $<$<PLATFORM_ID:Windows>:src/game/prompts_font_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/game/prompts_hook_win.cpp>
  src/game/debug.cpp)
target_link_libraries(larp_game PUBLIC larp_formats $<$<PLATFORM_ID:Windows>:gdi32>)

# larp-pipeline: content-addressed conversion cache.
larp_library(larp_pipeline
  src/pipeline/cache.cpp
)
target_link_libraries(larp_pipeline PUBLIC larp_core)

larp_library(larp_loader
  src/loader/image/prepare.cpp
  src/loader/console_insn.cpp
  src/loader/relocate.cpp
  $<$<PLATFORM_ID:Windows>:src/loader/relocate_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/loader/tls_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/loader/detour_win.cpp>
  src/loader/hooks.cpp
  $<$<PLATFORM_ID:Windows>:src/loader/thunks_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/loader/crash_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/loader/crash_report_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/loader/stacks_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/loader/image_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/loader/threads_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/loader/after_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/loader/callhook_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/loader/replay_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/loader/replay_thunk.asm>
  $<$<PLATFORM_ID:Windows>:src/loader/tls_watch_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/loader/console_insn_win.cpp>)
target_link_libraries(larp_loader PUBLIC larp_pe PRIVATE Zydis $<$<PLATFORM_ID:Windows>:ntdll>)

# larp-gpu: the graphics layer (pure parts so far).
larp_library(larp_gpu
  src/gpu/primitive.cpp
  src/gpu/sampler.cpp
  src/gpu/frame.cpp
  $<$<PLATFORM_ID:Windows>:src/gpu/object_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/gpu/dxgi_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/gpu/root_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/gpu/device_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/gpu/fence_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/gpu/signature_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/gpu/resource_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/gpu/heaps_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/gpu/residency_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/gpu/perf_flags_win.cpp>
  src/gpu/pix.cpp
  $<$<PLATFORM_ID:Windows>:src/gpu/queue_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/gpu/list_win.cpp>
  src/gpu/query.cpp
  src/gpu/formats.cpp
  $<$<PLATFORM_ID:Windows>:src/gpu/descriptor_record_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/gpu/descriptor_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/gpu/descriptor_host_win.cpp>)
target_link_libraries(larp_gpu PUBLIC larp_core larp_formats)
# pipeline.rs and pipeline/*.rs, shader_cache.rs: pipelines, their lists and blobs on disk, the workers.
target_sources(larp_gpu PRIVATE src/gpu/shader_cache.cpp
  $<$<PLATFORM_ID:Windows>:src/gpu/pipeline_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/gpu/pipeline_state_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/gpu/pipeline_created_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/gpu/pipeline_blobs_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/gpu/pipeline_translate_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/gpu/pipeline_host_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/gpu/pipeline_make_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/gpu/pipeline_samplers_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/gpu/pipeline_manifest_win.cpp>)
target_link_libraries(larp_gpu PUBLIC larp_shader larp_pipeline)
# The leaves the release added and what is ported after them (design/PROGRESS.md rows 17t on).
target_sources(larp_gpu PRIVATE src/gpu/output_mode.cpp src/gpu/dof.cpp src/gpu/submitzones.cpp
  $<$<PLATFORM_ID:Windows>:src/gpu/hdr_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/gpu/hud_layout_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/gpu/tdr_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/gpu/nvapi_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/gpu/ownedslab_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/gpu/barriers_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/gpu/hudless_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/gpu/descriptor_stage_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/gpu/texevents_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/gpu/texevents_registry_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/gpu/texevents_objects_win.cpp>
  src/gpu/shadow.cpp
  $<$<PLATFORM_ID:Windows>:src/gpu/mips_win.cpp>
  src/gpu/regions.cpp src/gpu/bufobj.cpp src/gpu/shadow_table.cpp src/gpu/shadow_copy.cpp
  src/gpu/shadow_lookup.cpp)

# larp-gpu's draw.rs (design/PROGRESS.md row 17zo on), in steps.
target_sources(larp_gpu PRIVATE src/gpu/draw.cpp src/gpu/draw_copies.cpp src/gpu/draw_set.cpp src/gpu/draw_prep.cpp src/gpu/draw_ready.cpp $<$<PLATFORM_ID:Windows>:src/gpu/draw_lists.cpp> $<$<PLATFORM_ID:Windows>:src/gpu/draw_tables.cpp> $<$<PLATFORM_ID:Windows>:src/gpu/draw_entries.cpp> $<$<PLATFORM_ID:Windows>:src/gpu/draw_heap.cpp> $<$<PLATFORM_ID:Windows>:src/gpu/draw_roots.cpp> $<$<PLATFORM_ID:Windows>:src/gpu/draw_bind.cpp> $<$<PLATFORM_ID:Windows>:src/gpu/draw_dispatch.cpp> $<$<PLATFORM_ID:Windows>:src/gpu/draw_win.cpp>)

# larp-gpu's host.rs (design/PROGRESS.md, the gpu-host rows), in steps.
target_sources(larp_gpu PRIVATE src/gpu/host_copies.cpp)
target_sources(larp_gpu PRIVATE src/gpu/host_pure.cpp)
target_sources(larp_gpu PRIVATE src/gpu/host_retire.cpp $<$<PLATFORM_ID:Windows>:src/gpu/host_retire_win.cpp>)
target_sources(larp_gpu PRIVATE src/gpu/host_report.cpp $<$<PLATFORM_ID:Windows>:src/gpu/host_report_win.cpp>)
target_sources(larp_gpu PRIVATE src/gpu/host_device.cpp $<$<PLATFORM_ID:Windows>:src/gpu/host_device_win.cpp>)
target_sources(larp_gpu PRIVATE src/gpu/host_adapter.cpp $<$<PLATFORM_ID:Windows>:src/gpu/host_adapter_win.cpp>)
target_sources(larp_gpu PRIVATE src/gpu/host.cpp $<$<PLATFORM_ID:Windows>:src/gpu/host_win.cpp>)
target_sources(larp_gpu PRIVATE src/gpu/host_answers.cpp)
target_sources(larp_gpu PRIVATE src/gpu/host_buffers.cpp $<$<PLATFORM_ID:Windows>:src/gpu/host_buffers_win.cpp>)

# larp-gpu's memory-management cluster (design/PROGRESS.md rows 17zc on): hostmem.rs, cardmem.rs and texheap.rs.
target_sources(larp_gpu PRIVATE $<$<PLATFORM_ID:Windows>:src/gpu/hostmem_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/gpu/cardmem_win.cpp> $<$<PLATFORM_ID:Windows>:src/gpu/texheap_win.cpp>)
if(WIN32)
  target_link_libraries(larp_gpu PRIVATE larp_d3d12ma)
endif()

# The frame-presentation modules (mfg, framewaits, planes, the overlay, reflex, the upscalers, the frame generators).
target_sources(larp_gpu PRIVATE src/gpu/mfg.cpp
  $<$<PLATFORM_ID:Windows>:src/gpu/mfg_win.cpp>
  src/gpu/present_hooks.cpp
  $<$<PLATFORM_ID:Windows>:src/gpu/framewaits_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/gpu/planes_win.cpp>
  src/gpu/overlay.cpp
  $<$<PLATFORM_ID:Windows>:src/gpu/overlay_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/gpu/overlay_font_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/gpu/overlay_perf_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/gpu/reflex_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/gpu/ffx_win.cpp>
  )  # larp_gpu: presentation
# The overlay's text beyond its own font and the small performance panel are drawn with GDI; F9 is polled.
target_link_libraries(larp_gpu PUBLIC $<$<PLATFORM_ID:Windows>:gdi32> $<$<PLATFORM_ID:Windows>:user32>)

# finals.rs and streamed.rs.
target_sources(larp_gpu PRIVATE src/gpu/finals.cpp $<$<PLATFORM_ID:Windows>:src/gpu/streamed_win.cpp>)

# pager.rs.
target_sources(larp_gpu PRIVATE $<$<PLATFORM_ID:Windows>:src/gpu/pager_win.cpp>)

# allocators.rs and poolheap.rs.
target_sources(larp_gpu PRIVATE $<$<PLATFORM_ID:Windows>:src/gpu/allocators_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/gpu/poolheap_win.cpp>)

# staging.rs and heapfeed.rs.
target_sources(larp_gpu PRIVATE $<$<PLATFORM_ID:Windows>:src/gpu/staging_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/gpu/heapfeed_win.cpp>)

# larp-shader: the console shader translator (the GFX10 decoder so far).
larp_library(larp_shader
  src/shader/gfx10.cpp
  src/shader/gfx10_fields.cpp
  src/shader/gfx10_sp3.cpp
  src/shader/dxbc.cpp
  src/shader/native.cpp
  src/shader/spill.cpp
  src/shader/ir.cpp
  src/shader/structure.cpp
  src/shader/resource.cpp
  src/shader/emit/bitcode.cpp
  src/shader/emit/pairs.cpp
  src/shader/emit/container.cpp
  src/shader/emit/validator_win.cpp)
target_link_libraries(larp_shader PUBLIC larp_core larp_formats)
# larp-shader emit/wave.rs, counted.rs and threading.rs.
target_sources(larp_shader PRIVATE src/shader/emit/wave.cpp src/shader/emit/counted.cpp src/shader/emit/threading.cpp)
# larp-shader emit/by_hash.rs with its tables, emit/sites.rs (the table and the synthetic instructions) and the
# switches of emit/mod.rs and lower.rs around them.
target_sources(larp_shader PRIVATE src/shader/emit/by_hash.cpp src/shader/emit/sites.cpp src/shader/emit/sites_plan.cpp
  src/shader/emit/emit.cpp)
# shader::sources(): the library's own sources but the tables of the rules by hash (lib.rs `sources`).
file(GLOB_RECURSE LARP_SHADER_SOURCES RELATIVE ${PROJECT_SOURCE_DIR} CONFIGURE_DEPENDS
  src/shader/*.cpp src/shader/*.h src/shader/*.inc include/larp/shader/*.h)
list(REMOVE_ITEM LARP_SHADER_SOURCES src/shader/emit/by_hash_tables.inc src/shader/emit/sites_table.inc)
list(SORT LARP_SHADER_SOURCES)
list(JOIN LARP_SHADER_SOURCES "\n" LARP_SHADER_SOURCE_LINES)
file(CONFIGURE OUTPUT ${CMAKE_BINARY_DIR}/gen/shader_sources.txt CONTENT "${LARP_SHADER_SOURCE_LINES}\n" @ONLY)
list(TRANSFORM LARP_SHADER_SOURCES PREPEND ${PROJECT_SOURCE_DIR}/ OUTPUT_VARIABLE LARP_SHADER_SOURCE_PATHS)
add_custom_command(OUTPUT ${CMAKE_BINARY_DIR}/gen/shader_sources.cpp
  COMMAND ${CMAKE_COMMAND} -DROOT=${PROJECT_SOURCE_DIR} -DLIST=${CMAKE_BINARY_DIR}/gen/shader_sources.txt
          -DOUT=${CMAKE_BINARY_DIR}/gen/shader_sources.cpp -P ${PROJECT_SOURCE_DIR}/cmake/ShaderSources.cmake
  DEPENDS ${LARP_SHADER_SOURCE_PATHS} ${CMAKE_BINARY_DIR}/gen/shader_sources.txt
          ${PROJECT_SOURCE_DIR}/cmake/ShaderSources.cmake)
target_sources(larp_shader PRIVATE ${CMAKE_BINARY_DIR}/gen/shader_sources.cpp)
# The lowering and the translate driver: larp-shader io.rs, emit/shader.rs, bitcode/opt.rs, made.rs, alike.rs,
# own_bits.rs, rect.rs, host.rs's stub shaders, emit/lower.rs with its submodules (the lower_*.cpp files, in the
# Rust's order), and the driver of emit/mod.rs (translate.cpp).
target_sources(larp_shader PRIVATE src/shader/io.cpp src/shader/emit/shader.cpp src/shader/emit/opt.cpp
  src/shader/emit/made.cpp src/shader/emit/alike.cpp src/shader/emit/own_bits.cpp src/shader/emit/rect.cpp
  src/shader/emit/host_stubs.cpp src/shader/emit/translate.cpp
  src/shader/emit/lower_free_a.cpp src/shader/emit/lower_free_b.cpp src/shader/emit/lower_free_c.cpp
  src/shader/emit/lower_run_a.cpp src/shader/emit/lower_run_b.cpp src/shader/emit/lower_run_c.cpp
  src/shader/emit/lower_values_a.cpp src/shader/emit/lower_values_b.cpp
  src/shader/emit/lower_inst_a.cpp src/shader/emit/lower_inst_b.cpp src/shader/emit/lower_inst_c.cpp
  src/shader/emit/lower_valu_a.cpp src/shader/emit/lower_valu_b.cpp src/shader/emit/lower_valu_c.cpp
  src/shader/emit/lower_valu_d.cpp
  src/shader/emit/lower_io_a.cpp src/shader/emit/lower_io_b.cpp src/shader/emit/lower_io_c.cpp
  src/shader/emit/lower_rayquery.cpp src/shader/emit/lower_intersect.cpp src/shader/emit/lower_halves.cpp
  src/shader/emit/lower_perm.cpp)

# larp-hle: the console system API.
larp_library(larp_hle
  src/hle/gpu_hooks.cpp
  src/hle/registry.cpp
  $<$<PLATFORM_ID:Windows>:src/hle/host_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/hle/runtime_win.cpp>
  src/hle/resolver.cpp
  src/hle/pending.cpp
  src/hle/modules/all.cpp
  $<$<PLATFORM_ID:Windows>:src/hle/modules/kernel_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/hle/modules/files_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/hle/modules/placement_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/hle/modules/waits_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/hle/modules/gameinput_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/hle/modules/gameinput/sdl_win.cpp>
  src/hle/modules/gameinput/script.cpp
  $<$<PLATFORM_ID:Windows>:src/hle/modules/dstorage_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/hle/modules/dstorage/store_win.cpp>
  src/hle/modules/gameinput/stats.cpp
  $<$<PLATFORM_ID:Windows>:src/hle/modules/gameinput/mouse_win.cpp>
  src/hle/modules/gameinput/controls.cpp
  src/hle/modules/gameinput/bound_keys.cpp
  $<$<PLATFORM_ID:Windows>:src/hle/mapmouse_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/hle/mousehook_win.cpp>
  src/hle/inputnames.cpp
  $<$<PLATFORM_ID:Windows>:src/hle/modules/media_win.cpp>
  src/hle/rainrange.cpp
  src/hle/settings_file.cpp
  src/hle/settings_menu.cpp
  $<$<PLATFORM_ID:Windows>:src/hle/modules/net_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/hle/modules/dsp_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/hle/modules/audio_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/hle/modules/xsystem_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/hle/modules/xgame_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/hle/modules/lifecycle_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/hle/modules/storage_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/hle/modules/display_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/hle/modules/xgamesave_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/hle/modules/xstore_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/hle/modules/xgameruntime_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/hle/modules/xasync_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/hle/modules/xuser_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/hle/modules/xgameui_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/hle/modules/xpackage_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/hle/modules/xnetworking_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/hle/modules/speech_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/hle/modules/xmem_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/hle/modules/d3d12x_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/hle/modules/xg_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/hle/modules/apu_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/hle/settings_win.cpp>
)
target_link_libraries(larp_hle PUBLIC larp_loader larp_pe larp_core larp_game larp_formats)

# larp: the command-line front end (`run`, `config`). apps/larp/gpu.cpp is the
# one place the GPU layer behind the runtime is chosen.
if(WIN32)
  add_executable(larp apps/larp/main.cpp apps/larp/cli.cpp apps/larp/run.cpp apps/larp/gpu.cpp)
  target_link_libraries(larp PRIVATE larp_hle larp_gpu larp_loader larp_game larp_core)
  # The title hooks of hooks.rs, pieces.rs and copyback.rs (apps/larp/hooks.h).
  target_sources(larp PRIVATE apps/larp/hooks.cpp apps/larp/pieces.cpp apps/larp/copyback.cpp)
  # The Opus decoder, the layer's options, the upscaler's and the ray-tracing builder's import hooks.
  target_sources(larp PRIVATE apps/larp/imports.cpp)
  # What the settings menu over the game takes from the program (F10).
  target_sources(larp PRIVATE apps/larp/menu_host.cpp)
  # `larp inspect` (inspect.rs).
  target_sources(larp PRIVATE apps/larp/inspect.cpp)
  # The title hooks of mips.rs, subrender.rs and heap_events.rs.
  target_sources(larp PRIVATE apps/larp/mips.cpp apps/larp/mips_layer_rust.cpp apps/larp/subrender.cpp
    apps/larp/subrender_thunks.asm apps/larp/heap_events.cpp)
  # Keyboard key caps for the title's button prompts (LARP_PROMPTS): the style's choice and the hook's placing.
  target_sources(larp PRIVATE apps/larp/prompts.cpp apps/larp/prompts_style.cpp)
  # What `larp run` reads and decides before the title's image is touched (run.rs, main.rs).
  target_sources(larp PRIVATE apps/larp/start.cpp)
  # `larp nv-profile` (nvprofile.rs).
  target_sources(larp PRIVATE apps/larp/nvprofile.cpp)
  # `larp zip-logs` (ziplogs.rs).
  target_sources(larp PRIVATE apps/larp/ziplogs.cpp)
  target_link_libraries(larp PRIVATE setupapi)
  # The build's name in the log's `larp build` line (the Rust's LARP_BUILD): -DLARP_BUILD=<name>, else
  # `cpp-<commit>` of the checkout when it was configured (build.ps1 configures at every build), else `dev`.
  # A release also names itself for people: its title ("Test 2") comes after the edition's name in the window
  # title, and its name (neo-t2) is handed to the Rust layer's build too (cmake/RustGpu.cmake), so its caption
  # and its log line carry the same name. The commit is in the log's first line either way.
  #
  # The test release's number is NEO_TEST, the one place it is written: -DNEO_RELEASE=ON names the build
  # `neo-t<NEO_TEST>` with the title `Test <NEO_TEST>`, and Test N is -DNEO_TEST=N (or the default below)
  # with no other edit. LARP_BUILD and LARP_BUILD_TITLE, when given, are taken instead.
  set(NEO_TEST "2" CACHE STRING "The number of LarpCity Neo's test release (Test N, neo-tN)")
  option(NEO_RELEASE "Name this build as the test release NEO_TEST: neo-t<N>, \"Test <N>\"" OFF)
  set(LARP_BUILD "" CACHE STRING "The build's name in the log")
  set(LARP_BUILD_TITLE "" CACHE STRING "A release's name in the window title, after the edition's (ASCII)")
  if(NOT NEO_TEST MATCHES "^[1-9][0-9]*$")
    message(FATAL_ERROR "NEO_TEST: `${NEO_TEST}` is not a test release's number")
  endif()
  # The names in effect (also read by cmake/RustGpu.cmake).
  set(LARP_BUILD_IN_EFFECT "${LARP_BUILD}")
  set(LARP_BUILD_TITLE_IN_EFFECT "${LARP_BUILD_TITLE}")
  if(NEO_RELEASE)
    if(LARP_BUILD_IN_EFFECT STREQUAL "")
      set(LARP_BUILD_IN_EFFECT "neo-t${NEO_TEST}")
    endif()
    if(LARP_BUILD_TITLE_IN_EFFECT STREQUAL "")
      set(LARP_BUILD_TITLE_IN_EFFECT "Test ${NEO_TEST}")
    endif()
  endif()
  execute_process(COMMAND git -C "${PROJECT_SOURCE_DIR}" rev-parse --short HEAD
    OUTPUT_VARIABLE larp_commit OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET RESULT_VARIABLE larp_commit_rc)
  if(NOT larp_commit_rc EQUAL 0 OR larp_commit STREQUAL "")
    set(larp_commit "unknown")
  endif()
  set(larp_build_name "${LARP_BUILD_IN_EFFECT}")
  if(larp_build_name STREQUAL "")
    if(larp_commit STREQUAL "unknown")
      set(larp_build_name "dev")
    else()
      set(larp_build_name "cpp-${larp_commit}")
    endif()
  endif()
  file(CONFIGURE OUTPUT "${PROJECT_BINARY_DIR}/generated/larp_build_name.h"
    CONTENT "#define LARP_BUILD_NAME \"@larp_build_name@\"
#define LARP_BUILD_COMMIT \"@larp_commit@\"
#define LARP_BUILD_TITLE \"@LARP_BUILD_TITLE_IN_EFFECT@\"
" @ONLY)
  target_include_directories(larp PRIVATE "${PROJECT_BINARY_DIR}/generated")
endif()

if(LARP_TESTS)
  enable_testing()
  add_executable(larp_unit
    tests/unit/main.cpp
    tests/unit/core/base_test.cpp
    tests/unit/core/arena_test.cpp
    tests/unit/core/hash_test.cpp
    tests/unit/core/platform_test.cpp
    tests/unit/core/log_test.cpp
    tests/unit/core/config_test.cpp
    tests/unit/core/flat_map_test.cpp
    tests/unit/core/hier_bitset_test.cpp
    tests/unit/core/interval_map_test.cpp
    tests/unit/core/spsc_ring_test.cpp
    tests/unit/core/counters_test.cpp
    tests/unit/core/zydis_smoke_test.cpp
    tests/unit/core/crc32_test.cpp
    tests/unit/core/perf_log_test.cpp
    tests/unit/loader/console_insn_test.cpp
    tests/unit/loader/tls_relocate_test.cpp
    tests/unit/loader/detour_test.cpp
    tests/unit/loader/crash_test.cpp
    tests/unit/loader/crash_report_test.cpp
    tests/unit/loader/loader_test.cpp
    tests/unit/pipeline/cache_test.cpp
    tests/unit/hle/hle1_test.cpp
    tests/unit/hle/hle2_test.cpp
    tests/unit/hle/hle3_test.cpp
    tests/unit/hle/hle4_test.cpp
    tests/unit/hle/hle5_test.cpp
    tests/unit/hle/hle6a_test.cpp
    tests/unit/hle/hle6b_test.cpp
    tests/unit/hle/input_release_test.cpp
    tests/unit/hle/hle7_test.cpp
    tests/unit/hle/hle8_test.cpp
    tests/unit/hle/xmem_release_test.cpp
    tests/unit/hle/dstorage_release_test.cpp
    tests/unit/hle/hle9_test.cpp
    tests/unit/hle/release_config_test.cpp
    tests/unit/hle/settings_menu_test.cpp
    apps/larp/cli.cpp
    tests/unit/gpu/leaf_test.cpp
    tests/unit/gpu/frame_test.cpp
    tests/unit/gpu/object_test.cpp
    tests/unit/gpu/dxgi_test.cpp
    tests/unit/gpu/root_test.cpp
    tests/unit/gpu/device_test.cpp
    tests/unit/gpu/fence_test.cpp
    tests/unit/gpu/heaps_test.cpp
    tests/unit/gpu/residency_test.cpp
    tests/unit/gpu/queue_test.cpp
    tests/unit/gpu/list_test.cpp
    tests/unit/gpu/pipeline_test.cpp
    tests/unit/gpu/query_test.cpp
    tests/unit/gpu/resource_test.cpp
    tests/unit/gpu/formats_test.cpp
    tests/unit/gpu/descriptor_record_test.cpp
    tests/unit/gpu/descriptor_test.cpp
    tests/unit/gpu/descriptor_host_test.cpp
    tests/unit/shader/gfx10_test.cpp
    tests/unit/shader/dxbc_test.cpp
    tests/unit/shader/native_test.cpp
    tests/unit/shader/ir_test.cpp
    tests/unit/shader/spill_test.cpp
    tests/unit/shader/structure_test.cpp
    tests/unit/shader/resource_test.cpp
    tests/unit/shader/emit_test.cpp
    tests/unit/pe/image_test.cpp
    tests/unit/formats/bcpack_test.cpp
    tests/unit/formats/xma_test.cpp
    tests/unit/formats/texture_test.cpp
    tests/unit/formats/deflate_test.cpp
    tests/unit/formats/gfx_test.cpp
    tests/unit/game/prompts_test.cpp)
  target_include_directories(larp_unit PRIVATE tests/unit)
  target_compile_definitions(larp_unit PRIVATE LARP_SOURCE_ROOT="${PROJECT_SOURCE_DIR}")
  target_link_libraries(larp_unit PRIVATE larp_core larp_pe larp_formats larp_loader larp_game larp_pipeline larp_hle larp_gpu larp_shader Zydis)
  # larp-gpu: the release's small leaves and the modules ported after them.
  target_sources(larp_unit PRIVATE tests/unit/gpu/small_leaves_test.cpp tests/unit/gpu/ownedslab_test.cpp
    tests/unit/gpu/barriers_test.cpp tests/unit/gpu/hudless_test.cpp
    tests/unit/gpu/descriptor_stage_test.cpp tests/unit/gpu/texevents_test.cpp
    tests/unit/gpu/texevents_registry_test.cpp tests/unit/gpu/shadow_test.cpp
    tests/unit/gpu/mips_test.cpp tests/unit/gpu/regions_test.cpp
    tests/unit/gpu/bufobj_test.cpp tests/unit/gpu/shadow_table_test.cpp
    tests/unit/gpu/shadow_copy_test.cpp tests/unit/gpu/shadow_lookup_test.cpp)
  # larp-gpu: host.rs.
  target_sources(larp_unit PRIVATE tests/unit/gpu/host_copies_test.cpp)
  target_sources(larp_unit PRIVATE tests/unit/gpu/host_pure_test.cpp)
  target_sources(larp_unit PRIVATE tests/unit/gpu/host_retire_test.cpp)
  target_sources(larp_unit PRIVATE tests/unit/gpu/host_report_test.cpp)
  target_sources(larp_unit PRIVATE tests/unit/gpu/host_device_test.cpp)
  target_sources(larp_unit PRIVATE tests/unit/gpu/host_adapter_test.cpp)
  target_sources(larp_unit PRIVATE tests/unit/gpu/host_test.cpp)
  target_sources(larp_unit PRIVATE tests/unit/gpu/host_answers_test.cpp)
  target_sources(larp_unit PRIVATE tests/unit/gpu/host_buffers_test.cpp)
  # larp-gpu's memory-management cluster.
  target_sources(larp_unit PRIVATE tests/unit/gpu/cardmem_test.cpp)
  # larp-gpu: draw.rs.
  target_sources(larp_unit PRIVATE tests/unit/gpu/draw_test.cpp tests/unit/gpu/draw_copies_test.cpp tests/unit/gpu/draw_set_test.cpp tests/unit/gpu/draw_prep_test.cpp tests/unit/gpu/draw_ready_test.cpp tests/unit/gpu/draw_lists_test.cpp tests/unit/gpu/draw_tables_test.cpp tests/unit/gpu/draw_entries_test.cpp tests/unit/gpu/draw_heap_test.cpp tests/unit/gpu/draw_roots_test.cpp tests/unit/gpu/draw_bind_test.cpp tests/unit/gpu/draw_dispatch_test.cpp)
  # larp-gpu: the frame-presentation modules.
  target_sources(larp_unit PRIVATE tests/unit/gpu/mfg_test.cpp
    tests/unit/gpu/framewaits_test.cpp tests/unit/gpu/planes_test.cpp
    tests/unit/gpu/overlay_test.cpp
    tests/unit/gpu/reflex_test.cpp
    tests/unit/gpu/ffx_test.cpp
    )  # larp_unit: presentation
  target_sources(larp_unit PRIVATE tests/unit/gpu/finals_test.cpp)
  target_sources(larp_unit PRIVATE tests/unit/gpu/pager_test.cpp)
  target_sources(larp_unit PRIVATE tests/unit/gpu/poolheap_test.cpp)
  target_sources(larp_unit PRIVATE tests/unit/gpu/heapfeed_test.cpp)
  # apps/larp title hooks (no GPU layer behind them here: apps/larp/layer.h).
  target_sources(larp_unit PRIVATE tests/unit/app/hooks_test.cpp apps/larp/hooks.cpp apps/larp/pieces.cpp apps/larp/copyback.cpp)
  # `larp inspect` on made images.
  target_sources(larp_unit PRIVATE tests/unit/apps/inspect_test.cpp apps/larp/inspect.cpp)
  # apps/larp mips, subrender and heap_events (a stand-in layer in the tests).
  target_sources(larp_unit PRIVATE tests/unit/apps/title_hooks_test.cpp tests/unit/apps/heap_events_test.cpp
    apps/larp/mips.cpp apps/larp/subrender.cpp apps/larp/subrender_thunks.asm apps/larp/heap_events.cpp)
  # The prompt style's choice and the keys the key caps show.
  target_sources(larp_unit PRIVATE tests/unit/apps/prompts_test.cpp apps/larp/prompts_style.cpp)
  target_sources(larp_unit PRIVATE tests/unit/apps/start_test.cpp apps/larp/start.cpp)
  # Regressions taken from pull requests of the public repository (larpcity-neo#7, #9, #10), a file each.
  target_sources(larp_unit PRIVATE tests/unit/hle/script_press_test.cpp)
  target_sources(larp_unit PRIVATE tests/unit/hle/async_pending_test.cpp)
  target_sources(larp_unit PRIVATE tests/unit/hle/taskqueue_delay_test.cpp)
  # `.` and `..` in a path of a virtual drive (larpcity-neo#6).
  target_sources(larp_unit PRIVATE tests/unit/hle/files_paths_test.cpp)
  # The `exposure` option and the layer's part for it (larpcity-neo#8).
  target_sources(larp_unit PRIVATE tests/unit/hle/settings_exposure_test.cpp)
  # `larp zip-logs` on made folders.
  target_sources(larp_unit PRIVATE tests/unit/apps/ziplogs_test.cpp apps/larp/ziplogs.cpp)
  # `larp nv-profile` on a driver of the test's own: none reaches nvapi64.dll.
  target_sources(larp_unit PRIVATE tests/unit/apps/nvprofile_test.cpp apps/larp/nvprofile.cpp)
  add_test(NAME larp_unit COMMAND larp_unit)

  add_executable(pe_inspect tools/pe_inspect.cpp)
  target_link_libraries(pe_inspect PRIVATE larp_pe)

  # The refdiff tests below run cmake/RefdiffGolden.cmake, which splits ARGS at spaces as a command line: a
  # path of the source tree in ARGS is written in quotes, so a checkout at a path with a space in it is one
  # argument still.
  add_executable(refdiff tools/refdiff.cpp tools/refdiff_emit.cpp tools/refdiff_rules.cpp)
  # `refdiff translate`, `emit lower|io|analyses`, `translate-cache` (tools/refdiff_lower.cpp).
  target_sources(refdiff PRIVATE tools/refdiff_lower.cpp)
  # `refdiff golden-match`: for the tests with LOCALIZED_TEXT, the goldens' English Windows system texts against
  # the texts of this machine's language (tools/refdiff_golden.cpp).
  target_sources(refdiff PRIVATE tools/refdiff_golden.cpp)
  # The translator end to end against the Rust (tools/refdiff_lower.cpp; cases of the Rust's `refdiff translate-gen`):
  # whole containers translated (the host shader's fields and its DXIL by hash, or the error), then `io::raise` and
  # `lower::lower` on their own, on 500 of the 20,000 cases; the module passes on the first 130 bitcode cases.
  add_test(NAME refdiff_translate COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=translate "-DARGS=\"${PROJECT_SOURCE_DIR}/tests/unit/translate_cases_500.txt\""
    -DOUT=${PROJECT_BINARY_DIR}/translate_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/translate_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  add_test(NAME refdiff_emit_lower COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=emit "-DARGS=lower \"${PROJECT_SOURCE_DIR}/tests/unit/translate_cases_500.txt\""
    -DOUT=${PROJECT_BINARY_DIR}/emit_lower_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/emit_lower_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  add_test(NAME refdiff_emit_opt COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=emit "-DARGS=opt 130"
    -DOUT=${PROJECT_BINARY_DIR}/emit_opt_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/emit_opt_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # io.rs `raise` and the analyses the lowering starts from (lower.rs's regions, made.rs, alike.rs, own_bits.rs)
  # on the 1,500 emit-gen programs.
  add_test(NAME refdiff_emit_io COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=emit "-DARGS=io \"${PROJECT_SOURCE_DIR}/tests/unit/emit_programs_1500.txt\""
    -DOUT=${PROJECT_BINARY_DIR}/emit_io_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/emit_io_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  add_test(NAME refdiff_emit_analyses COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=emit "-DARGS=analyses \"${PROJECT_SOURCE_DIR}/tests/unit/emit_programs_1500.txt\""
    -DOUT=${PROJECT_BINARY_DIR}/emit_analyses_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/emit_analyses_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  target_link_libraries(refdiff PRIVATE larp_formats larp_loader larp_game larp_hle larp_gpu larp_shader Zydis)
  # SGD5 + DEFLATE against zlib-rs: the first 300 cases the Rust harness printed.
  add_test(NAME refdiff_sgd5 COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=sgd5
    "-DARGS=\"${PROJECT_SOURCE_DIR}/tests/unit/formats/sgd5_corpus.bin\" 300"
    -DOUT=${PROJECT_BINARY_DIR}/sgd5_out.txt
    -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/formats/sgd5_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # larp-formats xma.rs as released (06c7b857) on made packet streams (packets without frames, the 0x7fff
  # sentinel, short lengths, skipped packets, cut buffers; carry/resume): 1,500 cases of `refdiff xma-stream`.
  add_test(NAME refdiff_xma_stream COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=xma-stream -DARGS=1500
    -DOUT=${PROJECT_BINARY_DIR}/xma_stream_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/xma_stream_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # console_insn::classify vs larp-loader (iced-x86): 5,000 windows; and the SSE4a/loop math.
  add_test(NAME refdiff_insn COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=insn "-DARGS=\"${PROJECT_SOURCE_DIR}/tests/unit/loader_insn_corpus.bin\""
    -DOUT=${PROJECT_BINARY_DIR}/insn_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/loader_insn_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  add_test(NAME refdiff_insn_math COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=insn-math "-DARGS=3000"
    -DOUT=${PROJECT_BINARY_DIR}/insn_math_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/loader_insn_math_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # larp-shader gfx10/mod.rs's decoder vs the Rust on synthetic programs: 3,000 of 50,000.
  add_test(NAME refdiff_gfx10 COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=gfx10 -DARGS=3000
    -DOUT=${PROJECT_BINARY_DIR}/gfx10_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/gfx10_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # larp-shader gfx10/fields.rs vs the Rust on synthetic instructions: 5,000 of 400,000.
  add_test(NAME refdiff_gfx10_fields COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=gfx10-fields -DARGS=5000
    -DOUT=${PROJECT_BINARY_DIR}/gfx10_fields_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/gfx10_fields_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # larp-shader gfx10/sp3.rs vs the Rust on synthetic instructions: 5,000 of 400,000.
  add_test(NAME refdiff_gfx10_text COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=gfx10-text -DARGS=5000
    -DOUT=${PROJECT_BINARY_DIR}/gfx10_text_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/gfx10_text_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # larp-shader dxbc.rs + dxil.rs vs the Rust on synthetic containers: 4,000 of 200,000.
  add_test(NAME refdiff_dxbc COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=dxbc -DARGS=4000
    -DOUT=${PROJECT_BINARY_DIR}/dxbc_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/dxbc_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # larp-shader native.rs vs the Rust on synthetic XDAT/XBCH/FSSM data: 2,000 of 50,000.
  add_test(NAME refdiff_native COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=native -DARGS=2000
    -DOUT=${PROJECT_BINARY_DIR}/native_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/native_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # larp-shader ir.rs (SSA form and its transforms) vs the Rust on synthetic programs: 2,000 of 20,000.
  add_test(NAME refdiff_ir COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=ir "-DARGS=\"${PROJECT_SOURCE_DIR}/tests/unit/ir_programs_20000.txt\" 2000"
    -DOUT=${PROJECT_BINARY_DIR}/ir_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/ir_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # larp-shader spill.rs (spilled user-data table) vs the Rust: 1,500 programs of the Rust's `refdiff spill-gen`.
  add_test(NAME refdiff_spill COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=spill "-DARGS=\"${PROJECT_SOURCE_DIR}/tests/unit/spill_programs_1500.txt\""
    -DOUT=${PROJECT_BINARY_DIR}/spill_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/spill_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # larp-shader structure.rs (per-lane form, lane booleans) vs the Rust: 1,000 of the 20,000 ir programs,
  # and 1,500 of 3,000 lane-mask programs (the Rust's `refdiff structure-gen`).
  add_test(NAME refdiff_structure COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=structure "-DARGS=\"${PROJECT_SOURCE_DIR}/tests/unit/ir_programs_20000.txt\" 1000"
    -DOUT=${PROJECT_BINARY_DIR}/structure_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/structure_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  add_test(NAME refdiff_structure_masks COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=structure "-DARGS=\"${PROJECT_SOURCE_DIR}/tests/unit/structure_programs_1500.txt\""
    -DOUT=${PROJECT_BINARY_DIR}/structure_masks_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/structure_masks_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # larp-shader resource.rs (descriptor and address tracking) vs the Rust: 800 of 20,000 descriptor programs
  # (the Rust's `refdiff resource-gen`), and 600 of the 20,000 ir programs.
  add_test(NAME refdiff_resource COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=resource "-DARGS=\"${PROJECT_SOURCE_DIR}/tests/unit/resource_programs_800.txt\""
    -DOUT=${PROJECT_BINARY_DIR}/resource_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/resource_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  add_test(NAME refdiff_resource_ir COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=resource "-DARGS=\"${PROJECT_SOURCE_DIR}/tests/unit/ir_programs_20000.txt\" 600"
    -DOUT=${PROJECT_BINARY_DIR}/resource_ir_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/resource_ir_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # larp-shader emit/bitcode.rs, container.rs and sampler.rs vs the Rust on synthetic cases: 2,000 of 50,000
  # modules, 1,000 of 50,000 containers, 1,000 of 100,000 samplers.
  add_test(NAME refdiff_emit_bitcode COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=emit "-DARGS=bitcode 2000"
    -DOUT=${PROJECT_BINARY_DIR}/emit_bitcode_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/emit_bitcode_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  add_test(NAME refdiff_emit_container COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=emit "-DARGS=container 1000"
    -DOUT=${PROJECT_BINARY_DIR}/emit_container_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/emit_container_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  add_test(NAME refdiff_emit_sampler COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=emit "-DARGS=sampler 1000"
    -DOUT=${PROJECT_BINARY_DIR}/emit_sampler_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/emit_sampler_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # larp-shader emit/bitcode/pairs.rs (lane pairs) vs the Rust: 1,500 of 300,000 synthetic modules.
  add_test(NAME refdiff_emit_pairs COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=emit "-DARGS=pairs 1500"
    -DOUT=${PROJECT_BINARY_DIR}/emit_pairs_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/emit_pairs_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # larp-shader emit/wave.rs (whole-wave sections), counted.rs (loops that count to a literal) and threading.rs
  # (constant edges of uniform diamonds) vs the Rust: 1,500 of 30,000 programs of the Rust's `refdiff emit-gen`.
  target_sources(larp_unit PRIVATE tests/unit/shader/emit_wave_test.cpp)
  foreach(module wave counted threading)
    add_test(NAME refdiff_emit_${module} COMMAND ${CMAKE_COMMAND}
      -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=emit "-DARGS=${module} \"${PROJECT_SOURCE_DIR}/tests/unit/emit_programs_1500.txt\""
      -DOUT=${PROJECT_BINARY_DIR}/emit_${module}_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/emit_${module}_golden.txt
      -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  endforeach()
  # larp-shader emit/by_hash.rs (the rules by hash and their digest), the switches of emit/mod.rs and the table and
  # synthetic instructions of emit/sites.rs vs the Rust: every table, and 400 of 24,000 cases of the Rust's
  # `refdiff by-hash-gen`.
  target_sources(larp_unit PRIVATE tests/unit/shader/emit_rules_test.cpp tests/unit/shader/emit_sites_test.cpp)
  add_test(NAME refdiff_emit_by_hash COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=emit "-DARGS=by-hash \"${PROJECT_SOURCE_DIR}/tests/unit/by_hash_cases_400.txt\""
    -DOUT=${PROJECT_BINARY_DIR}/emit_by_hash_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/emit_by_hash_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # larp-shader emit/sites.rs's checks and substitution vs the Rust: 1,500 of 80,000 cases of the Rust's
  # `refdiff sites-gen`; and what the checks read of each instruction (ir::operand_reads among it) on 1,500 of
  # the 20,000 ir-gen programs.
  add_test(NAME refdiff_emit_sites COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=emit "-DARGS=sites \"${PROJECT_SOURCE_DIR}/tests/unit/sites_cases_1500.txt\""
    -DOUT=${PROJECT_BINARY_DIR}/emit_sites_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/emit_sites_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  add_test(NAME refdiff_emit_reads COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=emit "-DARGS=reads \"${PROJECT_SOURCE_DIR}/tests/unit/ir_programs_20000.txt\" 1500"
    -DOUT=${PROJECT_BINARY_DIR}/emit_reads_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/emit_reads_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # larp-gpu descriptor.rs's record codecs and shape hash vs the Rust: 2,000 of 30,000 cases.
  add_test(NAME refdiff_gpu_records COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=gpu-records -DARGS=2000
    -DOUT=${PROJECT_BINARY_DIR}/gpu_records_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/gpu_records_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # larp-gpu resource.rs's format tables (every format number) and mip_count vs the Rust: 2,000 of 20,000 cases.
  add_test(NAME refdiff_gpu_formats COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=gpu-formats -DARGS=2000
    -DOUT=${PROJECT_BINARY_DIR}/gpu_formats_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/gpu_formats_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # larp-gpu primitive.rs (rectangle lists, half floats) and sampler.rs vs the Rust: 2,000 of 20,000 cases.
  add_test(NAME refdiff_gpu_leaf COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=gpu-leaf -DARGS=2000
    -DOUT=${PROJECT_BINARY_DIR}/gpu_leaf_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/gpu_leaf_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # larp-gpu output_mode.rs, hdr.rs, hud_layout.rs, tdr.rs, nvapi.rs, dof.rs and ownedslab.rs vs the Rust:
  # 1,000 of 25,000 cases (tools/refdiff_gpu.cpp).
  target_sources(refdiff PRIVATE tools/refdiff_gpu.cpp)
  # The frame-presentation modules' modes (tools/refdiff_gpu_present.cpp), 2,000 of 30,000 cases each.
  target_sources(refdiff PRIVATE tools/refdiff_gpu_present.cpp)
  # larp-gpu mfg.rs (the switch, the architectures, the policy and its notes, PE images and their gates) vs the Rust.
  add_test(NAME refdiff_gpu_mfg COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=gpu-mfg -DARGS=2000
    -DOUT=${PROJECT_BINARY_DIR}/gpu_mfg_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/gpu_mfg_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # larp-gpu framewaits.rs (the lines of a report from sums of every magnitude) vs the Rust.
  add_test(NAME refdiff_gpu_framewaits COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=gpu-framewaits -DARGS=2000
    -DOUT=${PROJECT_BINARY_DIR}/gpu_framewaits_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/gpu_framewaits_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # larp-gpu planes.rs (the exposure and its figures, the viewport that keeps the aspect, a plane's draw) vs the Rust.
  add_test(NAME refdiff_gpu_planes COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=gpu-planes -DARGS=2000
    -DOUT=${PROJECT_BINARY_DIR}/gpu_planes_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/gpu_planes_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # larp-gpu overlay.rs and overlay/ (a panel's fit, its drawing, the encodings, the squeeze, the frame lows, the panels' settings, the small panel) vs the Rust.
  add_test(NAME refdiff_gpu_overlay COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=gpu-overlay -DARGS=2000
    -DOUT=${PROJECT_BINARY_DIR}/gpu_overlay_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/gpu_overlay_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # larp-gpu reflex.rs (the frames' numbers from tick to present, the markers NVAPI is given, the line) vs the Rust.
  add_test(NAME refdiff_gpu_reflex COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=gpu-reflex -DARGS=2000
    -DOUT=${PROJECT_BINARY_DIR}/gpu_reflex_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/gpu_reflex_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # larp-gpu ffx.rs (a DXGI format as FidelityFX names it, a texture's description, the library's path, a loaded library's text) vs the Rust.
  add_test(NAME refdiff_gpu_ffx COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=gpu-ffx -DARGS=2000
    -DOUT=${PROJECT_BINARY_DIR}/gpu_ffx_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/gpu_ffx_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # refdiff: presentation
  add_test(NAME refdiff_gpu_leaves COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=gpu-leaves -DARGS=1000
    -DOUT=${PROJECT_BINARY_DIR}/gpu_leaves_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/gpu_leaves_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # larp-gpu barriers.rs with no host (sides, layouts, brackets, global barriers, title calls read) vs the Rust:
  # 2,000 of 20,000 cases.
  add_test(NAME refdiff_gpu_barriers COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=gpu-barriers -DARGS=2000
    -DOUT=${PROJECT_BINARY_DIR}/gpu_barriers_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/gpu_barriers_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # larp-gpu descriptor/stage.rs with no host (the index of ranges, the words a record carries, the order of
  # lists, the log of changes) vs the Rust: 2,000 of 20,000 cases.
  add_test(NAME refdiff_gpu_stage COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=gpu-stage -DARGS=2000
    -DOUT=${PROJECT_BINARY_DIR}/gpu_stage_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/gpu_stage_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  add_test(NAME refdiff_gpu_texevents COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=gpu-texevents -DARGS=2000
    -DOUT=${PROJECT_BINARY_DIR}/gpu_texevents_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/gpu_texevents_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  add_test(NAME refdiff_gpu_shadow COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=gpu-shadow -DARGS=2000
    -DOUT=${PROJECT_BINARY_DIR}/gpu_shadow_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/gpu_shadow_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  add_test(NAME refdiff_gpu_mips COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=gpu-mips -DARGS=2000
    -DOUT=${PROJECT_BINARY_DIR}/gpu_mips_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/gpu_mips_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  add_test(NAME refdiff_gpu_regions COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=gpu-regions -DARGS=2000
    -DOUT=${PROJECT_BINARY_DIR}/gpu_regions_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/gpu_regions_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  add_test(NAME refdiff_gpu_bufobj COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=gpu-bufobj -DARGS=2000
    -DOUT=${PROJECT_BINARY_DIR}/gpu_bufobj_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/gpu_bufobj_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  add_test(NAME refdiff_gpu_shadow_table COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=gpu-shadow-table -DARGS=2000
    -DOUT=${PROJECT_BINARY_DIR}/gpu_shadow_table_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/gpu_shadow_table_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # shadow.rs's copies (tools/refdiff_gpu_copy.cpp), 2,000 of 30,000 cases.
  target_sources(refdiff PRIVATE tools/refdiff_gpu_copy.cpp)
  add_test(NAME refdiff_gpu_shadow_copy COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=gpu-shadow-copy -DARGS=2000
    -DOUT=${PROJECT_BINARY_DIR}/gpu_shadow_copy_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/gpu_shadow_copy_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # shadow.rs's pool of threads and its work (tools/refdiff_gpu_wide.cpp), 2,000 of 30,000 cases.
  target_sources(refdiff PRIVATE tools/refdiff_gpu_wide.cpp)
  add_test(NAME refdiff_gpu_shadow_wide COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=gpu-shadow-wide -DARGS=2000
    -DOUT=${PROJECT_BINARY_DIR}/gpu_shadow_wide_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/gpu_shadow_wide_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # shadow.rs's lookup of title buffers' copies (tools/refdiff_gpu_lookup.cpp), 2,000 of 30,000 cases.
  target_sources(refdiff PRIVATE tools/refdiff_gpu_lookup.cpp)
  add_test(NAME refdiff_gpu_shadow_lookup COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=gpu-shadow-lookup -DARGS=2000
    -DOUT=${PROJECT_BINARY_DIR}/gpu_shadow_lookup_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/gpu_shadow_lookup_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # host.rs's copy queue runs (tools/refdiff_gpu_host_runs.cpp), 2,000 of 30,000 cases.
  target_sources(refdiff PRIVATE tools/refdiff_gpu_host_runs.cpp)
  add_test(NAME refdiff_gpu_host_runs COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=gpu-host-runs -DARGS=2000
    -DOUT=${PROJECT_BINARY_DIR}/gpu_host_runs_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/gpu_host_runs_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # host.rs's pure helpers (tools/refdiff_gpu_host_pure.cpp), 2,000 of 30,000 cases.
  target_sources(refdiff PRIVATE tools/refdiff_gpu_host_pure.cpp)
  add_test(NAME refdiff_gpu_host_pure COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=gpu-host-pure -DARGS=2000
    -DOUT=${PROJECT_BINARY_DIR}/gpu_host_pure_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/gpu_host_pure_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # host.rs's retirement, trail and submitting phase (tools/refdiff_gpu_host_retire.cpp), 2,000 of 30,000 cases.
  target_sources(refdiff PRIVATE tools/refdiff_gpu_host_retire.cpp)
  add_test(NAME refdiff_gpu_host_retire COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=gpu-host-retire -DARGS=2000
    -DOUT=${PROJECT_BINARY_DIR}/gpu_host_retire_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/gpu_host_retire_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # host.rs's report lines and failure reporting (tools/refdiff_gpu_host_report.cpp), 2,000 of 30,000 cases.
  target_sources(refdiff PRIVATE tools/refdiff_gpu_host_report.cpp)
  add_test(NAME refdiff_gpu_host_report COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=gpu-host-report -DARGS=2000
    -DOUT=${PROJECT_BINARY_DIR}/gpu_host_report_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/gpu_host_report_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # host.rs's device choice, barrier checks and features (tools/refdiff_gpu_host_device.cpp), 2,000 of 30,000 cases.
  target_sources(refdiff PRIVATE tools/refdiff_gpu_host_device.cpp)
  add_test(NAME refdiff_gpu_host_device COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=gpu-host-device -DARGS=2000 -DLOCALIZED_TEXT=ON
    -DOUT=${PROJECT_BINARY_DIR}/gpu_host_device_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/gpu_host_device_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # host.rs's device checks at its making and its adapter's answers (tools/refdiff_gpu_host_adapter.cpp), 2,000 of 30,000.
  target_sources(refdiff PRIVATE tools/refdiff_gpu_host_adapter.cpp)
  add_test(NAME refdiff_gpu_host_adapter COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=gpu-host-adapter -DARGS=2000
    -DOUT=${PROJECT_BINARY_DIR}/gpu_host_adapter_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/gpu_host_adapter_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # host.rs's struct Host, host() and create() (tools/refdiff_gpu_host_create.cpp), 2,000 of 30,000.
  target_sources(refdiff PRIVATE tools/refdiff_gpu_host_create.cpp)
  add_test(NAME refdiff_gpu_host_create COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=gpu-host-create -DARGS=2000 -DLOCALIZED_TEXT=ON
    -DOUT=${PROJECT_BINARY_DIR}/gpu_host_create_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/gpu_host_create_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # host.rs's Host answers asked once and the hooks they fill (tools/refdiff_gpu_host_answers.cpp), 2,000 of 30,000.
  target_sources(refdiff PRIVATE tools/refdiff_gpu_host_answers.cpp)
  add_test(NAME refdiff_gpu_host_answers COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=gpu-host-answers -DARGS=2000 -DLOCALIZED_TEXT=ON
    -DOUT=${PROJECT_BINARY_DIR}/gpu_host_answers_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/gpu_host_answers_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # host.rs's notes and names of host objects, Counted, read-back and upload buffers
  # (tools/refdiff_gpu_host_buffers.cpp), 2,000 of 30,000.
  target_sources(refdiff PRIVATE tools/refdiff_gpu_host_buffers.cpp)
  add_test(NAME refdiff_gpu_host_buffers COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=gpu-host-buffers -DARGS=2000 -DLOCALIZED_TEXT=ON
    -DOUT=${PROJECT_BINARY_DIR}/gpu_host_buffers_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/gpu_host_buffers_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # draw.rs's State::dispatch and dispatch_mesh (tools/refdiff_gpu_draw_dispatch.cpp), 2,000 of 30,000.
  target_sources(refdiff PRIVATE tools/refdiff_gpu_draw_dispatch.cpp)
  add_test(NAME refdiff_gpu_draw_dispatch COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=gpu-draw-dispatch -DARGS=2000
    -DOUT=${PROJECT_BINARY_DIR}/gpu_draw_dispatch_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/gpu_draw_dispatch_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # draw.rs's State::bind (tools/refdiff_gpu_draw_bind.cpp), 2,000 of 30,000.
  target_sources(refdiff PRIVATE tools/refdiff_gpu_draw_bind.cpp)
  add_test(NAME refdiff_gpu_draw_bind COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=gpu-draw-bind -DARGS=2000
    -DOUT=${PROJECT_BINARY_DIR}/gpu_draw_bind_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/gpu_draw_bind_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # draw.rs's root views made at a bind and host command signatures (tools/refdiff_gpu_draw_roots.cpp), 2,000 of 30,000.
  target_sources(refdiff PRIVATE tools/refdiff_gpu_draw_roots.cpp)
  add_test(NAME refdiff_gpu_draw_roots COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=gpu-draw-roots -DARGS=2000
    -DOUT=${PROJECT_BINARY_DIR}/gpu_draw_roots_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/gpu_draw_roots_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # draw.rs's pass over the view heap's buffer views (tools/refdiff_gpu_draw_heap.cpp), 2,000 of 30,000.
  target_sources(refdiff PRIVATE tools/refdiff_gpu_draw_heap.cpp)
  add_test(NAME refdiff_gpu_draw_heap COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=gpu-draw-heap -DARGS=2000
    -DOUT=${PROJECT_BINARY_DIR}/gpu_draw_heap_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/gpu_draw_heap_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # draw.rs's entries of a table's list made at a bind (tools/refdiff_gpu_draw_entries.cpp), 2,000 of 30,000.
  target_sources(refdiff PRIVATE tools/refdiff_gpu_draw_entries.cpp)
  add_test(NAME refdiff_gpu_draw_entries COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=gpu-draw-entries -DARGS=2000
    -DOUT=${PROJECT_BINARY_DIR}/gpu_draw_entries_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/gpu_draw_entries_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # draw.rs's view tables of a stage put together for a bind (tools/refdiff_gpu_draw_tables.cpp), 2,000 of 30,000.
  target_sources(refdiff PRIVATE tools/refdiff_gpu_draw_tables.cpp)
  add_test(NAME refdiff_gpu_draw_tables COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=gpu-draw-tables -DARGS=2000
    -DOUT=${PROJECT_BINARY_DIR}/gpu_draw_tables_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/gpu_draw_tables_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # draw.rs's lists of a table's view slots (tools/refdiff_gpu_draw_lists.cpp), 2,000 of 30,000.
  target_sources(refdiff PRIVATE tools/refdiff_gpu_draw_lists.cpp)
  add_test(NAME refdiff_gpu_draw_lists COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=gpu-draw-lists -DARGS=2000
    -DOUT=${PROJECT_BINARY_DIR}/gpu_draw_lists_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/gpu_draw_lists_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # draw.rs's views made ready before a draw (tools/refdiff_gpu_draw_ready.cpp), 2,000 of 30,000.
  target_sources(refdiff PRIVATE tools/refdiff_gpu_draw_ready.cpp)
  add_test(NAME refdiff_gpu_draw_ready COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=gpu-draw-ready -DARGS=2000
    -DOUT=${PROJECT_BINARY_DIR}/gpu_draw_ready_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/gpu_draw_ready_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # draw.rs's asks before a draw is recorded (tools/refdiff_gpu_draw_prep.cpp), 2,000 of 30,000.
  target_sources(refdiff PRIVATE tools/refdiff_gpu_draw_prep.cpp)
  add_test(NAME refdiff_gpu_draw_prep COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=gpu-draw-prep -DARGS=2000
    -DOUT=${PROJECT_BINARY_DIR}/gpu_draw_prep_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/gpu_draw_prep_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # draw.rs's setters and quad class (tools/refdiff_gpu_draw_set.cpp), 2,000 of 30,000.
  target_sources(refdiff PRIVATE tools/refdiff_gpu_draw_set.cpp)
  add_test(NAME refdiff_gpu_draw_set COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=gpu-draw-set -DARGS=2000
    -DOUT=${PROJECT_BINARY_DIR}/gpu_draw_set_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/gpu_draw_set_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # draw.rs's host copies by address and constant views (tools/refdiff_gpu_draw_copies.cpp), 2,000 of 30,000.
  target_sources(refdiff PRIVATE tools/refdiff_gpu_draw_copies.cpp)
  add_test(NAME refdiff_gpu_draw_copies COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=gpu-draw-copies -DARGS=2000
    -DOUT=${PROJECT_BINARY_DIR}/gpu_draw_copies_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/gpu_draw_copies_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # draw.rs's state that needs no host (tools/refdiff_gpu_draw.cpp), 2,000 of 30,000 cases.
  target_sources(refdiff PRIVATE tools/refdiff_gpu_draw.cpp)
  add_test(NAME refdiff_gpu_draw_state COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=gpu-draw-state -DARGS=2000
    -DOUT=${PROJECT_BINARY_DIR}/gpu_draw_state_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/gpu_draw_state_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # larp-gpu's memory-management cluster (tools/refdiff_gpu_mem.cpp), 2,000 of 30,000 cases each.
  target_sources(refdiff PRIVATE tools/refdiff_gpu_mem.cpp)
  # cardmem.rs and hostmem.rs: the figures, the classes, the account and its line.
  add_test(NAME refdiff_gpu_cardmem COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=gpu-cardmem -DARGS=2000
    -DOUT=${PROJECT_BINARY_DIR}/gpu_cardmem_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/gpu_cardmem_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # finals.rs and streamed.rs: the table of final ranges, a host copy's parts, the pager's windows.
  add_test(NAME refdiff_gpu_finals COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=gpu-finals -DARGS=2000
    -DOUT=${PROJECT_BINARY_DIR}/gpu_finals_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/gpu_finals_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # pager.rs: the shapes, the refusals' line, the allocator over resource maps.
  add_test(NAME refdiff_gpu_pager COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=gpu-pager -DARGS=2000
    -DOUT=${PROJECT_BINARY_DIR}/gpu_pager_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/gpu_pager_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # poolheap.rs: the alias pool's layout.
  add_test(NAME refdiff_gpu_poolheap COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=gpu-poolheap -DARGS=2000
    -DOUT=${PROJECT_BINARY_DIR}/gpu_poolheap_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/gpu_poolheap_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # heapfeed.rs and staging.rs: the fed heap's ranges, copies and lines, the upload arenas.
  add_test(NAME refdiff_gpu_heapfeed COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=gpu-heapfeed -DARGS=2000
    -DOUT=${PROJECT_BINARY_DIR}/gpu_heapfeed_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/gpu_heapfeed_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # zlib inflate into a fixed buffer (dstorage's inflate_into) vs zlib-rs: 1,500 of 6,000 cases.
  add_test(NAME refdiff_zlib COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=zlib "-DARGS=\"${PROJECT_SOURCE_DIR}/tests/unit/formats_zlib_corpus.bin\""
    -DOUT=${PROJECT_BINARY_DIR}/zlib_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/formats_zlib_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # The settings file (larp-hle settings/file.rs) vs the Rust: defaults, every setting, 500 of 3,000 files.
  add_test(NAME refdiff_settings_file COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=settings-file "-DARGS=\"${PROJECT_SOURCE_DIR}/tests/unit/hle_settings_corpus.bin\""
    -DOUT=${PROJECT_BINARY_DIR}/settings_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/hle_settings_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # crash.rs's clwb_len / clwb_loop / cmp_flags vs the Rust: 3,000 of 80,000 cases.
  add_test(NAME refdiff_crash_pure COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=crash-pure "-DARGS=\"${PROJECT_SOURCE_DIR}/tests/unit/loader_clwb_corpus.bin\""
    -DOUT=${PROJECT_BINARY_DIR}/clwb_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/loader_clwb_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # Every larp-game table and lookup, printed as Rust's {:?} (refdiff-rs game-dump).
  add_test(NAME refdiff_game_dump COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=game-dump "-DARGS="
    -DOUT=${PROJECT_BINARY_DIR}/game_dump_out.txt
    -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/game_dump_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
endif()

# The Rust GPU layer behind a C ABI for larp.exe (LARP_RUST_GPU, design/HYBRID.md).
include(cmake/RustGpu.cmake)

# The mods loader of `larp run` (apps/larp/mods.h), after the Rust source is known.
include(cmake/Mods.cmake)

# larp_bench, the micro-benchmarks (built on request only).
include(cmake/Bench.cmake)

# Micro-benchmarks of the runtime's own optimisations (larp/hle/perf_switch.h), built only when asked for.
include(cmake/HlePerf.cmake)

# LarpNeo.exe, the launcher of the package (apps/launcher), and its tests.
include(cmake/Launcher.cmake)
