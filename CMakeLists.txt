cmake_minimum_required(VERSION 3.24)
project(ses VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
option(SES_ENABLE_UNITY_BUILD "Combine source files to reduce compile overhead" ON)
if(SES_ENABLE_UNITY_BUILD)
  set(CMAKE_UNITY_BUILD ON)
  set(CMAKE_UNITY_BUILD_BATCH_SIZE 8)
endif()
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)
set(CMAKE_INCLUDE_CURRENT_DIR ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release)
endif()

find_package(Qt6 6.5 REQUIRED COMPONENTS Core Gui Widgets Svg Network Test)

option(SES_BUILD_TESTS "Build ses tests" ON)
option(SES_ENABLE_TSAN "Build with ThreadSanitizer (RT gate, separate build dir)" OFF)
option(SES_HARDEN_BINARY
  "Enable compiler/linker hardening (stack protector, FORTIFY_SOURCE, RELRO)" ON)
set(SES_AUDIOCPP_ROOT "" CACHE PATH
  "Root of an audio.cpp v0.9.5 library archive (include/ and lib[s]/)")
set(SES_AUDIOCPP_SOURCE_DIR "" CACHE PATH
  "Local audio.cpp v0.9.5 source tree; takes precedence over network fetching")
option(SES_FETCH_AUDIOCPP
  "Fetch and build pinned audio.cpp v0.9.5 when no local source or archive is set" OFF)

add_compile_options(-Wall -Wextra)

# Binary hardening (P6): stack canaries, fortified libc calls in optimized
# builds, and a non-writable GOT / immediate binding at load. Sanitizer builds
# keep their own instrumentation; hardening still composes with them.
if(SES_HARDEN_BINARY AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  add_compile_options(-fstack-protector-strong)
  if(NOT SES_ENABLE_TSAN)
    add_compile_options($<$<NOT:$<CONFIG:Debug>>:-D_FORTIFY_SOURCE=3>)
  endif()
  if(UNIX AND NOT APPLE)
    add_link_options(-Wl,-z,relro -Wl,-z,now)
  endif()
endif()

if(SES_ENABLE_TSAN)
  message(STATUS "ThreadSanitizer enabled — use a separate build dir, e.g. build-tsan")
  add_compile_options(-fsanitize=thread -fno-omit-frame-pointer -g)
  add_link_options(-fsanitize=thread)
endif()

# ---- third-party runtime deps used by core/engine. libsndfile: decode -------
# complement (OGG length+seek, export control; ROADMAP §4). soxr: high-quality
# SRC — master output + import (ROADMAP §3). libzstd: journal snapshot objects
# (DESIGN §6.2). LGPL/Apache-2.0+BSD → dynamic link via pkg-config.
find_package(PkgConfig REQUIRED)
pkg_check_modules(SNDFILE REQUIRED IMPORTED_TARGET sndfile)
pkg_check_modules(SOXR REQUIRED IMPORTED_TARGET soxr)
pkg_check_modules(ZSTD REQUIRED IMPORTED_TARGET libzstd)

# ---- core: pure data + logic. Qt6::Core + the QtWidgets undo framework
# (QUndoStack/QUndoCommand live in Widgets upstream; core contains no GUI code).
add_library(ses_core STATIC
  src/core/model/Project.cpp
  src/core/model/ProjectModel.cpp
  src/core/commands/Commands.cpp
  src/core/render/FadeCurve.cpp
  src/core/render/RenderPlanBuilder.cpp
  src/core/persistence/Settings.cpp
  src/core/persistence/AtomicFile.cpp
  src/core/persistence/ProjectValidation.cpp
  src/core/persistence/SnapshotJournal.cpp
  src/core/persistence/ProjectStore.cpp
  src/core/persistence/SessionController.cpp
  src/core/media/MediaProbe.cpp
  src/core/media/AudioBuffer.cpp
  src/core/media/MediaCache.cpp
  src/core/media/StreamingCache.cpp
)
target_include_directories(ses_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(ses_core PUBLIC Qt6::Core Qt6::Widgets PkgConfig::ZSTD)

# ---- miniaudio: single header, single implementation TU (ROADMAP §2.2) -------
if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/external/miniaudio/miniaudio.h")
  message(FATAL_ERROR
    "external/miniaudio/miniaudio.h is missing — vendor it first:\n"
    "  curl -fsSL -o external/miniaudio/miniaudio.h \"\n"
    "    https://raw.githubusercontent.com/mackron/miniaudio/0.11.25/miniaudio.h\"\n"
    "  then record its sha256 in external/miniaudio/CHECKSUMS (docs/ROADMAP.md §2.2)")
endif()
add_library(miniaudio INTERFACE)
target_include_directories(miniaudio INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/external/miniaudio)

# ---- engine: RT audio facade (NO Qt on the RT path). Real device + decode ---
# pool live here (engine ──► core for the MediaCache/Arena types, DESIGN §3).
add_library(ses_engine STATIC
  src/engine/Engine.cpp
  src/engine/dsp/Resampler.cpp
  src/engine/rt/PlanMixer.cpp
  src/engine/io/miniaudio_impl.cpp
  src/engine/io/AudioDevice.cpp
  src/engine/io/Decode.cpp
  src/engine/io/StreamingDecode.cpp
  src/engine/io/Export.cpp
)
target_include_directories(ses_engine PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
# Keep the 95k-line header out of unity batches (ROADMAP §2.2).
set_source_files_properties(src/engine/io/miniaudio_impl.cpp
  PROPERTIES SKIP_UNITY_BUILD_INCLUSION ON)
target_link_libraries(ses_engine PUBLIC miniaudio ses_core PkgConfig::SNDFILE PkgConfig::SOXR)

# ---- inference: catalog + optional in-process audio.cpp C ABI ---------------
set(SES_AUDIOCPP_TARGET "")

if(SES_AUDIOCPP_ROOT AND SES_AUDIOCPP_SOURCE_DIR)
  message(FATAL_ERROR "Set only one of SES_AUDIOCPP_ROOT and SES_AUDIOCPP_SOURCE_DIR")
endif()

if(SES_AUDIOCPP_ROOT)
  find_path(_ses_audio_cpp_include_dir audiocpp.h
    PATHS "${SES_AUDIOCPP_ROOT}/include" NO_DEFAULT_PATH NO_CACHE)
  find_library(_ses_audio_cpp_library
    NAMES audiocpp
    PATHS "${SES_AUDIOCPP_ROOT}/lib" "${SES_AUDIOCPP_ROOT}/libs"
    NO_DEFAULT_PATH NO_CACHE)
  if(NOT _ses_audio_cpp_include_dir OR NOT _ses_audio_cpp_library)
    message(FATAL_ERROR
      "SES_AUDIOCPP_ROOT must contain include/audiocpp.h and lib[s]/libaudiocpp")
  endif()
  add_library(ses_audio_cpp UNKNOWN IMPORTED GLOBAL)
  set_target_properties(ses_audio_cpp PROPERTIES
    IMPORTED_LOCATION "${_ses_audio_cpp_library}"
    INTERFACE_INCLUDE_DIRECTORIES "${_ses_audio_cpp_include_dir}")
  set(SES_AUDIOCPP_TARGET ses_audio_cpp)
  set(SES_AUDIOCPP_INCLUDE_DIR "${_ses_audio_cpp_include_dir}")
elseif(SES_AUDIOCPP_SOURCE_DIR OR SES_FETCH_AUDIOCPP)
  # Keep the source build aligned with the release plan. Silero VAD is part of
  # the framework runtime and is linked independently of this custom model list.
  set(AUDIOCPP_BUILD_C_API ON CACHE BOOL "" FORCE)
  set(AUDIOCPP_DEPLOYMENT_BUILD ON CACHE BOOL "" FORCE)
  set(AUDIOCPP_MODEL_SET custom CACHE STRING "" FORCE)
  set(AUDIOCPP_MODELS
    "niagara_asr,sense_asr,sanotts,pocket_tts_small,builtin_audio_utils,mossformer2,audiosr,universr,meanvc2,tone_color_vc,magenta_realtime_2"
    CACHE STRING "" FORCE)
  set(ENGINE_ENABLE_NATIVE_CPU OFF CACHE BOOL "" FORCE)
  # Portable CPU kernels require per-ISA ggml-cpu variants with runtime
  # dispatch: ENGINE_ENABLE_NATIVE_CPU=OFF alone still compiles every enabled
  # ISA flag into one binary (GGML_AVX2=ON et al. become unconditional), which
  # is not portable and crashes with SIGILL on the AVX-only reference machine.
  set(ENGINE_ENABLE_CPU_ALL_VARIANTS ON CACHE BOOL "" FORCE)
  set(ENGINE_ENABLE_CUDA OFF CACHE BOOL "" FORCE)
  set(ENGINE_ENABLE_HIP OFF CACHE BOOL "" FORCE)
  set(ENGINE_ENABLE_VULKAN OFF CACHE BOOL "" FORCE)
  set(ENGINE_ENABLE_WEBGPU OFF CACHE BOOL "" FORCE)
  set(ENGINE_ENABLE_SYCL OFF CACHE BOOL "" FORCE)
  set(ENGINE_ENABLE_METAL OFF CACHE BOOL "" FORCE)
  set(ENGINE_BUILD_TESTS OFF CACHE BOOL "" FORCE)
  set(ENGINE_BUILD_EXTENDED_TESTS OFF CACHE BOOL "" FORCE)
  set(ENGINE_BUILD_MODEL_TESTS OFF CACHE BOOL "" FORCE)
  set(ENGINE_BUILD_WARMBENCH OFF CACHE BOOL "" FORCE)

  set(_ses_previous_unity_build "${CMAKE_UNITY_BUILD}")
  set(CMAKE_UNITY_BUILD OFF)
  if(SES_AUDIOCPP_SOURCE_DIR)
    set(_ses_audio_cpp_source "${SES_AUDIOCPP_SOURCE_DIR}")
    if(NOT EXISTS "${_ses_audio_cpp_source}/CMakeLists.txt")
      message(FATAL_ERROR "SES_AUDIOCPP_SOURCE_DIR is not an audio.cpp source tree")
    endif()
    add_subdirectory("${_ses_audio_cpp_source}"
      "${CMAKE_BINARY_DIR}/_deps/audio_cpp-build" EXCLUDE_FROM_ALL)
  else()
    include(FetchContent)
    FetchContent_Declare(audiocpp
      GIT_REPOSITORY https://github.com/0xShug0/audio.cpp.git
      GIT_TAG v0.9.5
      GIT_SHALLOW TRUE
      GIT_SUBMODULES_RECURSE TRUE)
    FetchContent_MakeAvailable(audiocpp)
    set(_ses_audio_cpp_source "${audiocpp_SOURCE_DIR}")
  endif()
  set(CMAKE_UNITY_BUILD "${_ses_previous_unity_build}")
  if(NOT TARGET audiocpp)
    message(FATAL_ERROR "audio.cpp v0.9.5 did not provide the audiocpp C ABI target")
  endif()
  set(SES_AUDIOCPP_TARGET audiocpp)
  set(SES_AUDIOCPP_INCLUDE_DIR "${_ses_audio_cpp_source}/include")
else()
  message(STATUS
    "audio.cpp is not configured; set SES_AUDIOCPP_ROOT, "
    "SES_AUDIOCPP_SOURCE_DIR, or SES_FETCH_AUDIOCPP=ON to enable the C ABI")
endif()

add_library(ses_inference STATIC
  src/inference/Catalog.cpp
  src/inference/abi/Runtime.cpp
  src/inference/abi/Vad.cpp
)
target_include_directories(ses_inference PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(ses_inference PUBLIC Qt6::Core ses_core)
if(SES_AUDIOCPP_TARGET)
  target_include_directories(ses_inference PRIVATE "${SES_AUDIOCPP_INCLUDE_DIR}")
  target_link_libraries(ses_inference PUBLIC ${SES_AUDIOCPP_TARGET})
  target_compile_definitions(ses_inference PUBLIC SES_HAS_AUDIOCPP=1)
endif()

# ---- ui: Qt Widgets + Svg, styled entirely by QSS ----------------------------
add_library(ses_ui STATIC
  assets/assets.qrc
  src/ui/theme/ThemeManager.cpp
  src/ui/theme/Icons.cpp
  src/ui/shell/MainWindow.cpp
  src/ui/shell/ExportDialog.cpp
  src/ui/shell/DeviceRecovery.cpp
  src/ui/shell/Transport.cpp
  src/ui/shell/Smoke.cpp
  src/ui/timeline/TimelineWidget.cpp
  src/ui/timeline/TrackHeaders.cpp
  src/ui/mixer/AbFader.cpp
  src/ui/mixer/MixerPanel.cpp
  src/ui/panels/HistoryPanel.cpp
  src/ui/panels/AiPanel.cpp
  src/ui/panels/ModelManagerPanel.cpp
  src/ui/widgets/EmptyState.cpp
  src/ui/widgets/Toast.cpp
  src/ui/widgets/CoachMarks.cpp
  src/ui/widgets/CheatSheet.cpp
)
target_link_libraries(ses_ui PUBLIC Qt6::Widgets Qt6::Svg Qt6::Network ses_core ses_engine ses_inference)

# ---- app ---------------------------------------------------------------------
add_executable(ses src/app/main.cpp)
target_link_libraries(ses PRIVATE ses_ui)

# ---- tests -------------------------------------------------------------------
if(SES_BUILD_TESTS)
  enable_testing()
  add_executable(tst_core tests/tst_core.cpp)
  target_link_libraries(tst_core PRIVATE ses_core Qt6::Test)
  add_test(NAME core COMMAND tst_core)
  set_tests_properties(core PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

  add_executable(tst_persistence tests/tst_persistence.cpp)
  target_link_libraries(tst_persistence PRIVATE ses_core Qt6::Test)
  add_test(NAME persistence COMMAND tst_persistence)
  set_tests_properties(persistence PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

  add_executable(tst_inference tests/tst_inference.cpp)
  target_link_libraries(tst_inference PRIVATE ses_inference Qt6::Test)
  add_test(NAME inference COMMAND tst_inference)
  set_tests_properties(inference PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
  if(SES_AUDIOCPP_TARGET)
    # The no-download Silero VAD fixtures live in the audio.cpp tree this build
    # links against; an archive-based build can point elsewhere with the cache
    # variables or the SES_VAD_* environment variables. Absent fixtures skip
    # the tests; they never count as passes.
    set(SES_SILERO_VAD_DIR "" CACHE PATH
      "Directory of the bundled silero_vad framework model (audio.cpp assets)")
    set(SES_VAD_SAMPLE_WAV "" CACHE PATH
      "Speech WAV fixture for the no-download Silero VAD test")
    if(NOT SES_SILERO_VAD_DIR AND _ses_audio_cpp_source)
      set(SES_SILERO_VAD_DIR "${_ses_audio_cpp_source}/assets/framework/models/silero_vad")
    endif()
    if(NOT SES_VAD_SAMPLE_WAV AND _ses_audio_cpp_source)
      set(SES_VAD_SAMPLE_WAV "${_ses_audio_cpp_source}/assets/resources/sample_16k.wav")
    endif()
    target_compile_definitions(tst_inference PRIVATE
      "SES_VAD_MODEL_DIR_DEFAULT=\"${SES_SILERO_VAD_DIR}\""
      "SES_VAD_SAMPLE_WAV_DEFAULT=\"${SES_VAD_SAMPLE_WAV}\"")
  endif()

  add_executable(tst_engine tests/tst_engine.cpp)
  target_link_libraries(tst_engine PRIVATE ses_engine Qt6::Test)
  add_test(NAME engine COMMAND tst_engine)

  add_executable(tst_ui tests/tst_ui.cpp)
  target_link_libraries(tst_ui PRIVATE ses_ui Qt6::Test)
  add_test(NAME ui COMMAND tst_ui)
  set_tests_properties(ui PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

  # RT allocation guard (DESIGN §13): a malloc interposer is preloaded into
  # this test only; the engine arms it inside the audio callback. Not built
  # under TSan (the two instrumentation runtimes do not compose).
  if(NOT SES_ENABLE_TSAN)
    add_library(ses_rt_alloc_interposer SHARED tests/rt_alloc_interposer.cpp)
    target_link_libraries(ses_rt_alloc_interposer PRIVATE ${CMAKE_DL_LIBS})
    set_target_properties(ses_rt_alloc_interposer PROPERTIES
      PREFIX "" OUTPUT_NAME "ses_rt_alloc_interposer")

    add_executable(tst_rtalloc tests/tst_rtalloc.cpp)
    target_link_libraries(tst_rtalloc PRIVATE ses_engine ${CMAKE_DL_LIBS})
    add_dependencies(tst_rtalloc ses_rt_alloc_interposer)
    add_test(NAME rt_alloc COMMAND tst_rtalloc)
    set_tests_properties(rt_alloc PROPERTIES
      ENVIRONMENT "LD_PRELOAD=$<TARGET_FILE:ses_rt_alloc_interposer>;SES_RT_ALLOC_REQUIRED=1"
      SKIP_RETURN_CODE 77)
  endif()
endif()
