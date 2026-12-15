cmake_minimum_required(VERSION 3.16)

project(mediafilter2
    VERSION 0.1.0
    DESCRIPTION "Audio/video filter nodes without internal threads"
    LANGUAGES CXX)

option(MEDIAFILTER2_BUILD_TESTS      "Build unit tests"  ON)
option(MEDIAFILTER2_BUILD_EXAMPLES   "Build examples"    ON)
option(MEDIAFILTER2_BUILD_BENCHMARKS "Build benchmarks"  ON)
option(MEDIAFILTER2_WITH_CUDA        "Enable CUDA device-surface backend when available" ON)
option(MEDIAFILTER2_WITH_X11         "Enable X11 screen capture when available" ON)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type" FORCE)
endif()

find_package(Threads REQUIRED)

if(MEDIAFILTER2_WITH_X11)
    find_package(X11 QUIET)
    find_library(EPOXY_LIBRARY epoxy)
    find_library(EGL_LIBRARY EGL)
    find_package(OpenGL QUIET)
endif()

# ---------------------------------------------------------------- library
set(MEDIAFILTER2_SOURCES
    src/picture_raw.cpp
    src/pcm_data.cpp
    src/frame_clone.cpp
    src/capture_exclusion.cpp
    src/media_buffer.cpp
    src/buffer_pool.cpp
    src/texture_ref.cpp
    src/nvbuf_surface.cpp
    src/async_frame_buffer.cpp
    src/audio_gain_filter.cpp
    src/video_flip_filter.cpp
    src/audio_source_filter.cpp
    src/video_source_filter.cpp
    src/async_video_source_filter.cpp
    src/filter_registry.cpp
    src/json.cpp
    src/mp4_demuxer.cpp
    src/media_splitter.cpp
    src/demux_common.cpp
    src/demux_codec_config.cpp
    src/demux_file.cpp
    src/avi_demuxer.cpp
    src/media_demuxer.cpp
    src/clock.cpp
    src/runtime_policy.cpp
    src/executor.cpp
    src/mediafilter_graph.cpp
    src/nvenc_encoder.cpp
)

if(MEDIAFILTER2_WITH_CUDA)
    find_package(CUDAToolkit QUIET)
    if(CUDAToolkit_FOUND)
        list(APPEND MEDIAFILTER2_SOURCES src/cuda_surface.cpp src/nvenc_filter.cpp)
        if(MEDIAFILTER2_WITH_X11 AND X11_FOUND AND X11_Xext_FOUND
           AND X11_Xcomposite_FOUND AND EPOXY_LIBRARY AND EGL_LIBRARY)
            list(APPEND MEDIAFILTER2_SOURCES
                src/screen_capture_filter.cpp
                src/video_display_filter.cpp
                src/xshm_capture.cpp
                src/xcomposite_capture.cpp)
        endif()
    endif()
endif()

add_library(mediafilter2 STATIC ${MEDIAFILTER2_SOURCES})
add_library(mediafilter2::mediafilter2 ALIAS mediafilter2)

target_include_directories(mediafilter2 PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>)
target_include_directories(mediafilter2 PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/nvenc)

target_compile_features(mediafilter2 PUBLIC cxx_std_17)
set_target_properties(mediafilter2 PROPERTIES POSITION_INDEPENDENT_CODE ON)

if(MEDIAFILTER2_WITH_CUDA AND CUDAToolkit_FOUND)
    target_link_libraries(mediafilter2 PUBLIC CUDA::cudart PRIVATE CUDA::cuda_driver)
    target_compile_definitions(mediafilter2 PUBLIC MEDIAFILTER2_WITH_CUDA=1)
    message(STATUS "mediafilter2: CUDA backend enabled (CUDAToolkit ${CUDAToolkit_VERSION})")

    if(MEDIAFILTER2_WITH_X11 AND X11_FOUND AND X11_Xext_FOUND
       AND X11_Xcomposite_FOUND AND EPOXY_LIBRARY AND EGL_LIBRARY)
        target_compile_definitions(mediafilter2 PUBLIC MEDIAFILTER2_WITH_X11=1)
        target_link_libraries(mediafilter2 PRIVATE
            X11::X11 X11::Xext X11::Xcomposite
            ${EPOXY_LIBRARY} ${EGL_LIBRARY})
        if(TARGET OpenGL::GL)
            target_link_libraries(mediafilter2 PRIVATE OpenGL::GL)
        endif()
        message(STATUS "mediafilter2: X11 screen capture enabled (xcomposite + xshm)")
    endif()
endif()

if(MSVC)
    target_compile_options(mediafilter2 PRIVATE /W4)
else()
    target_compile_options(mediafilter2 PRIVATE -Wall -Wextra -Wpedantic)
endif()

# ---------------------------------------------------------------- install
include(GNUInstallDirs)
install(TARGETS mediafilter2
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(DIRECTORY include/mediafilter2
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})

# ---------------------------------------------------------------- examples
if(MEDIAFILTER2_BUILD_EXAMPLES)
    add_executable(mediafilter2_demo examples/demo_app.cpp)
    target_link_libraries(mediafilter2_demo PRIVATE mediafilter2)

    add_executable(mediafilter2_graph_demo examples/graph_demo.cpp)
    target_link_libraries(mediafilter2_graph_demo PRIVATE mediafilter2)

    add_executable(mediafilter2_demux examples/media_demux_demo.cpp)
    target_link_libraries(mediafilter2_demux PRIVATE mediafilter2)

    # 兼容旧命令名；两个目标都自动识别 MP4/MOV/AVI。
    add_executable(mediafilter2_mp4_demux examples/media_demux_demo.cpp)
    target_link_libraries(mediafilter2_mp4_demux PRIVATE mediafilter2)

    if(CUDAToolkit_FOUND AND X11_FOUND AND X11_Xext_FOUND)
        add_executable(mediafilter2_screen_nvenc_demo examples/screen_nvenc_demo.cpp)
        target_link_libraries(mediafilter2_screen_nvenc_demo PRIVATE mediafilter2)

        add_executable(mediafilter2_screen_display_demo examples/screen_nvenc_display_demo.cpp)
        target_link_libraries(mediafilter2_screen_display_demo PRIVATE mediafilter2)

        if(NOT MSVC)
            target_compile_options(mediafilter2_screen_display_demo PRIVATE -Wall -Wextra)
        endif()

        if(NOT MSVC)
            target_compile_options(mediafilter2_screen_nvenc_demo PRIVATE -Wall -Wextra)
        endif()
    endif()

    if(NOT MSVC)
        target_compile_options(mediafilter2_demo PRIVATE -Wall -Wextra)
        target_compile_options(mediafilter2_graph_demo PRIVATE -Wall -Wextra)
        target_compile_options(mediafilter2_demux PRIVATE -Wall -Wextra)
        target_compile_options(mediafilter2_mp4_demux PRIVATE -Wall -Wextra)
    endif()
endif()

# ---------------------------------------------------------------- benchmarks
if(MEDIAFILTER2_BUILD_BENCHMARKS)
    add_executable(mediafilter2_bench benchmarks/bench_pipeline.cpp)
    target_link_libraries(mediafilter2_bench PRIVATE mediafilter2 Threads::Threads)

    add_executable(mediafilter2_lockfree_bench benchmarks/bench_lockfree.cpp)
    target_link_libraries(mediafilter2_lockfree_bench PRIVATE mediafilter2 Threads::Threads)

    add_executable(mediafilter2_direct_bench benchmarks/bench_direct.cpp)
    target_link_libraries(mediafilter2_direct_bench PRIVATE mediafilter2 Threads::Threads)

    add_executable(mediafilter2_latest_bench benchmarks/bench_latest_slot.cpp)
    target_link_libraries(mediafilter2_latest_bench PRIVATE mediafilter2 Threads::Threads)

    add_executable(mediafilter2_graph_owned_bench benchmarks/bench_graph_owned.cpp)
    target_link_libraries(mediafilter2_graph_owned_bench PRIVATE mediafilter2 Threads::Threads)
    target_link_libraries(mediafilter2_lockfree_bench PRIVATE mediafilter2 Threads::Threads)

    add_executable(mediafilter2_buffer_bench benchmarks/bench_buffer.cpp)
    target_link_libraries(mediafilter2_buffer_bench PRIVATE mediafilter2 Threads::Threads)

    add_executable(mediafilter2_pool_bench benchmarks/bench_pool_concurrent.cpp)
    target_link_libraries(mediafilter2_pool_bench PRIVATE mediafilter2 Threads::Threads)

    add_executable(mediafilter2_mp4_demux_bench benchmarks/bench_mp4_demux.cpp)
    target_link_libraries(mediafilter2_mp4_demux_bench PRIVATE mediafilter2 Threads::Threads)

    if(CUDAToolkit_FOUND AND X11_FOUND AND X11_Xext_FOUND)
        add_executable(mediafilter2_screen_nvenc_bench benchmarks/bench_screen_nvenc.cpp)
        target_link_libraries(mediafilter2_screen_nvenc_bench PRIVATE mediafilter2 Threads::Threads)
    endif()

    if(NOT MSVC)
        target_compile_options(mediafilter2_bench PRIVATE -Wall -Wextra)
        target_compile_options(mediafilter2_buffer_bench PRIVATE -Wall -Wextra)
        target_compile_options(mediafilter2_pool_bench PRIVATE -Wall -Wextra)
        target_compile_options(mediafilter2_mp4_demux_bench PRIVATE -Wall -Wextra)
        target_compile_options(mediafilter2_lockfree_bench PRIVATE -Wall -Wextra)
        target_compile_options(mediafilter2_direct_bench PRIVATE -Wall -Wextra)
        target_compile_options(mediafilter2_graph_owned_bench PRIVATE -Wall -Wextra)
        target_compile_options(mediafilter2_latest_bench PRIVATE -Wall -Wextra)
        if(TARGET mediafilter2_screen_nvenc_bench)
            target_compile_options(mediafilter2_screen_nvenc_bench PRIVATE -Wall -Wextra)
        endif()
    endif()
endif()

# ---------------------------------------------------------------- tests
if(MEDIAFILTER2_BUILD_TESTS)
    enable_testing()

    add_executable(mediafilter2_tests
        tests/test_main.cpp
        tests/test_frame_data.cpp
        tests/test_mediafilter.cpp
        tests/test_chain.cpp
        tests/test_filters.cpp
        tests/test_json.cpp
        tests/test_graph_config.cpp
        tests/test_graph_runtime.cpp
        tests/test_graph_source.cpp
        tests/test_buffer.cpp
        tests/test_texture_surface.cpp
        tests/test_async_frame_buffer.cpp
        tests/test_async_source.cpp
        tests/test_executor.cpp
        tests/test_runtime.cpp
        tests/test_lockfree.cpp
        tests/test_cuda_surface.cpp
        tests/test_screen_nvenc.cpp
        tests/test_mp4_demux.cpp
        tests/test_mov_avi_demux.cpp)

    target_link_libraries(mediafilter2_tests PRIVATE mediafilter2 Threads::Threads)
    target_compile_definitions(mediafilter2_tests PRIVATE
        MEDIAFILTER2_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/data")

    if(NOT MSVC)
        target_compile_options(mediafilter2_tests PRIVATE -Wall -Wextra)
    endif()

    add_test(NAME mediafilter2_tests COMMAND mediafilter2_tests)
endif()
