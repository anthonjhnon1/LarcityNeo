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

if(MSVC)
  # C++ only: MASM (loader/replay_thunk.asm) takes none of these.
  add_compile_options("$<$<COMPILE_LANGUAGE:CXX>:/W4;/WX;/permissive-;/Zc:__cplusplus;/Zc:preprocessor;/utf-8;/EHsc;/GR-;/wd4324>")
  # 4324: padding from alignas, intended
  add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
else()
  add_compile_options(-Wall -Wextra -Werror -fno-rtti)
endif()

include(cmake/LarpTarget.cmake)

larp_library(larp_core
  src/core/counters.cpp
  src/core/base.cpp
  src/core/arena.cpp
  src/core/hash.cpp
  src/core/log.cpp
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

target_compile_definitions(larp_core PRIVATE LARP_SOURCE_ROOT="${PROJECT_SOURCE_DIR}")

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
  $<$<PLATFORM_ID:Windows>:src/gpu/pipeline_make_win.cpp>)
target_link_libraries(larp_gpu PUBLIC larp_shader larp_pipeline)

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
  $<$<PLATFORM_ID:Windows>:src/hle/modules/gameinput/mnk_win.cpp>
  src/hle/modules/gameinput/controls.cpp
  src/hle/modules/gameinput/bound_keys.cpp
  $<$<PLATFORM_ID:Windows>:src/hle/modules/gameinput/menumouse_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/hle/mouselook_win.cpp>
  $<$<PLATFORM_ID:Windows>:src/hle/modules/media_win.cpp>
  src/hle/rainrange.cpp
  src/hle/settings_file.cpp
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
target_link_libraries(larp_hle PUBLIC larp_loader larp_pe larp_core larp_game larp_formats
  $<$<PLATFORM_ID:Windows>:hid>)

# larp: the command-line front end (`run`, `config`). apps/larp/gpu.cpp is the
# one place the GPU layer behind the runtime is chosen.
if(WIN32)
  add_executable(larp apps/larp/main.cpp apps/larp/cli.cpp apps/larp/run.cpp apps/larp/gpu.cpp)
  target_link_libraries(larp PRIVATE larp_hle larp_gpu larp_loader larp_game larp_core)
  # The title hooks of hooks.rs, pieces.rs and copyback.rs (apps/larp/hooks.h).
  target_sources(larp PRIVATE apps/larp/hooks.cpp apps/larp/pieces.cpp apps/larp/copyback.cpp)
  # The Opus decoder, the layer's options, the upscaler's and the ray-tracing builder's import hooks.
  target_sources(larp PRIVATE apps/larp/imports.cpp)
  # The title hooks of mips.rs, subrender.rs and heap_events.rs.
  target_sources(larp PRIVATE apps/larp/mips.cpp apps/larp/mips_layer_rust.cpp apps/larp/subrender.cpp
    apps/larp/subrender_thunks.asm apps/larp/heap_events.cpp)
  # Keyboard key caps for the title's button prompts (LARP_PROMPTS): the style's choice and the hook's placing.
  target_sources(larp PRIVATE apps/larp/prompts.cpp apps/larp/prompts_style.cpp)
  target_link_libraries(larp PRIVATE setupapi)
  # The build's name in the log's `larp build` line (the Rust's LARP_BUILD): -DLARP_BUILD=<name>, else
  # `cpp-<commit>` of the checkout when it was configured (build.ps1 configures at every build), else `dev`.
  # A release also names itself for people: -DLARP_BUILD_TITLE="Test 1" puts "Test 1" after the edition's name
  # in the window title, and -DLARP_BUILD=neo-t1 is handed to the Rust layer's build too (cmake/RustGpu.cmake),
  # so its caption and its log line carry the same name. The commit is in the log's first line either way.
  set(LARP_BUILD "" CACHE STRING "The build's name in the log")
  set(LARP_BUILD_TITLE "" CACHE STRING "A release's name in the window title, after the edition's (ASCII)")
  execute_process(COMMAND git -C "${PROJECT_SOURCE_DIR}" rev-parse --short HEAD
    OUTPUT_VARIABLE larp_commit OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET RESULT_VARIABLE larp_commit_rc)
  if(NOT larp_commit_rc EQUAL 0 OR larp_commit STREQUAL "")
    set(larp_commit "unknown")
  endif()
  set(larp_build_name "${LARP_BUILD}")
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
#define LARP_BUILD_TITLE \"@LARP_BUILD_TITLE@\"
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
    tests/unit/loader/console_insn_test.cpp
    tests/unit/loader/tls_relocate_test.cpp
    tests/unit/loader/detour_test.cpp
    tests/unit/loader/crash_test.cpp
    tests/unit/loader/loader_test.cpp
    tests/unit/pipeline/cache_test.cpp
    tests/unit/hle/hle1_test.cpp
    tests/unit/hle/hle2_test.cpp
    tests/unit/hle/hle3_test.cpp
    tests/unit/hle/hle4_test.cpp
    tests/unit/hle/hle5_test.cpp
    tests/unit/hle/hle6a_test.cpp
    tests/unit/hle/hle6b_test.cpp
    tests/unit/hle/hle7_test.cpp
    tests/unit/hle/hle8_test.cpp
    tests/unit/hle/hle9_test.cpp
    tests/unit/hle/release_config_test.cpp
    apps/larp/cli.cpp
    tests/unit/gpu/leaf_test.cpp
    tests/unit/gpu/frame_test.cpp
    tests/unit/gpu/object_test.cpp
    tests/unit/gpu/dxgi_test.cpp
    tests/unit/gpu/root_test.cpp
    tests/unit/gpu/device_test.cpp
    tests/unit/gpu/fence_test.cpp
    tests/unit/gpu/heaps_test.cpp
    tests/unit/gpu/queue_test.cpp
    tests/unit/gpu/list_test.cpp
    tests/unit/gpu/pipeline_test.cpp
    tests/unit/gpu/descriptor_test.cpp
    tests/unit/gpu/descriptor_host_test.cpp
    tests/unit/gpu/query_test.cpp
    tests/unit/gpu/resource_test.cpp
    tests/unit/gpu/formats_test.cpp
    tests/unit/gpu/descriptor_record_test.cpp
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
  # apps/larp title hooks (no GPU layer behind them here: apps/larp/layer.h).
  target_sources(larp_unit PRIVATE tests/unit/app/hooks_test.cpp apps/larp/hooks.cpp apps/larp/pieces.cpp apps/larp/copyback.cpp)
  # apps/larp mips, subrender and heap_events (a stand-in layer in the tests).
  target_sources(larp_unit PRIVATE tests/unit/apps/title_hooks_test.cpp tests/unit/apps/heap_events_test.cpp
    apps/larp/mips.cpp apps/larp/subrender.cpp apps/larp/subrender_thunks.asm apps/larp/heap_events.cpp)
  # The prompt style's choice and the keys the key caps show.
  target_sources(larp_unit PRIVATE tests/unit/apps/prompts_test.cpp apps/larp/prompts_style.cpp)
  add_test(NAME larp_unit COMMAND larp_unit)

  add_executable(pe_inspect tools/pe_inspect.cpp)
  target_link_libraries(pe_inspect PRIVATE larp_pe)

  add_executable(refdiff tools/refdiff.cpp tools/refdiff_emit.cpp tools/refdiff_rules.cpp)
  target_link_libraries(refdiff PRIVATE larp_formats larp_loader larp_game larp_hle larp_gpu larp_shader Zydis)
  # SGD5 + DEFLATE against zlib-rs: the first 300 cases the Rust harness printed.
  add_test(NAME refdiff_sgd5 COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=sgd5
    "-DARGS=${PROJECT_SOURCE_DIR}/tests/unit/formats/sgd5_corpus.bin 300"
    -DOUT=${PROJECT_BINARY_DIR}/sgd5_out.txt
    -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/formats/sgd5_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # console_insn::classify vs larp-loader (iced-x86): 5,000 windows; and the SSE4a/loop math.
  add_test(NAME refdiff_insn COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=insn "-DARGS=${PROJECT_SOURCE_DIR}/tests/unit/loader_insn_corpus.bin"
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
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=ir "-DARGS=${PROJECT_SOURCE_DIR}/tests/unit/ir_programs_20000.txt 2000"
    -DOUT=${PROJECT_BINARY_DIR}/ir_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/ir_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # larp-shader spill.rs (spilled user-data table) vs the Rust: 1,500 programs of the Rust's `refdiff spill-gen`.
  add_test(NAME refdiff_spill COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=spill "-DARGS=${PROJECT_SOURCE_DIR}/tests/unit/spill_programs_1500.txt"
    -DOUT=${PROJECT_BINARY_DIR}/spill_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/spill_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # larp-shader structure.rs (per-lane form, lane booleans) vs the Rust: 1,000 of the 20,000 ir programs,
  # and 1,500 of 3,000 lane-mask programs (the Rust's `refdiff structure-gen`).
  add_test(NAME refdiff_structure COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=structure "-DARGS=${PROJECT_SOURCE_DIR}/tests/unit/ir_programs_20000.txt 1000"
    -DOUT=${PROJECT_BINARY_DIR}/structure_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/structure_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  add_test(NAME refdiff_structure_masks COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=structure "-DARGS=${PROJECT_SOURCE_DIR}/tests/unit/structure_programs_1500.txt"
    -DOUT=${PROJECT_BINARY_DIR}/structure_masks_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/structure_masks_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # larp-shader resource.rs (descriptor and address tracking) vs the Rust: 800 of 20,000 descriptor programs
  # (the Rust's `refdiff resource-gen`), and 600 of the 20,000 ir programs.
  add_test(NAME refdiff_resource COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=resource "-DARGS=${PROJECT_SOURCE_DIR}/tests/unit/resource_programs_800.txt"
    -DOUT=${PROJECT_BINARY_DIR}/resource_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/resource_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  add_test(NAME refdiff_resource_ir COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=resource "-DARGS=${PROJECT_SOURCE_DIR}/tests/unit/ir_programs_20000.txt 600"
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
      -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=emit "-DARGS=${module} ${PROJECT_SOURCE_DIR}/tests/unit/emit_programs_1500.txt"
      -DOUT=${PROJECT_BINARY_DIR}/emit_${module}_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/emit_${module}_golden.txt
      -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  endforeach()
  # larp-shader emit/by_hash.rs (the rules by hash and their digest), the switches of emit/mod.rs and the table and
  # synthetic instructions of emit/sites.rs vs the Rust: every table, and 400 of 24,000 cases of the Rust's
  # `refdiff by-hash-gen`.
  target_sources(larp_unit PRIVATE tests/unit/shader/emit_rules_test.cpp tests/unit/shader/emit_sites_test.cpp)
  add_test(NAME refdiff_emit_by_hash COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=emit "-DARGS=by-hash ${PROJECT_SOURCE_DIR}/tests/unit/by_hash_cases_400.txt"
    -DOUT=${PROJECT_BINARY_DIR}/emit_by_hash_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/emit_by_hash_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # larp-shader emit/sites.rs's checks and substitution vs the Rust: 1,500 of 80,000 cases of the Rust's
  # `refdiff sites-gen`; and what the checks read of each instruction (ir::operand_reads among it) on 1,500 of
  # the 20,000 ir-gen programs.
  add_test(NAME refdiff_emit_sites COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=emit "-DARGS=sites ${PROJECT_SOURCE_DIR}/tests/unit/sites_cases_1500.txt"
    -DOUT=${PROJECT_BINARY_DIR}/emit_sites_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/emit_sites_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  add_test(NAME refdiff_emit_reads COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=emit "-DARGS=reads ${PROJECT_SOURCE_DIR}/tests/unit/ir_programs_20000.txt 1500"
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
  # zlib inflate into a fixed buffer (dstorage's inflate_into) vs zlib-rs: 1,500 of 6,000 cases.
  add_test(NAME refdiff_zlib COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=zlib "-DARGS=${PROJECT_SOURCE_DIR}/tests/unit/formats_zlib_corpus.bin"
    -DOUT=${PROJECT_BINARY_DIR}/zlib_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/formats_zlib_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # The settings file (larp-hle settings/file.rs) vs the Rust: defaults, every setting, 500 of 3,000 files.
  add_test(NAME refdiff_settings_file COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=settings-file "-DARGS=${PROJECT_SOURCE_DIR}/tests/unit/hle_settings_corpus.bin"
    -DOUT=${PROJECT_BINARY_DIR}/settings_out.txt -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/unit/hle_settings_golden.txt
    -P ${PROJECT_SOURCE_DIR}/cmake/RefdiffGolden.cmake)
  # crash.rs's clwb_len / clwb_loop / cmp_flags vs the Rust: 3,000 of 80,000 cases.
  add_test(NAME refdiff_crash_pure COMMAND ${CMAKE_COMMAND}
    -DREFDIFF=$<TARGET_FILE:refdiff> -DMODE=crash-pure "-DARGS=${PROJECT_SOURCE_DIR}/tests/unit/loader_clwb_corpus.bin"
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
