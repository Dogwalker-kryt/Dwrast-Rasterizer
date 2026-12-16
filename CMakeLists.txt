cmake_minimum_required(VERSION 3.20)

project(dwrast_rasterizer
    VERSION 0.1.0
    LANGUAGES C CXX
)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

find_package(Threads REQUIRED)

# the interactive window. without GTK4 everything else still builds: rendering to PPM, the benchmark, the tests
option(DWRAST_GTK "Build the interactive GTK4 window (-gtk)" ON)
if(DWRAST_GTK)
    find_package(PkgConfig)
    if(PKG_CONFIG_FOUND)
        pkg_check_modules(GTK4 IMPORTED_TARGET gtk4)
    endif()
    if(NOT GTK4_FOUND)
        message(WARNING "GTK4 not found, building without the window (-gtk). Install libgtk-4-dev for it, "
                        "or pass -DDWRAST_GTK=OFF to silence this.")
        set(DWRAST_GTK OFF)
    endif()
endif()

# everything except the window, shared by the app and the tests
set(DWRAST_CORE_SOURCES
    src/rasterizer/vector/vec.c
    src/obj_parser/obj_parser.c
    src/render/mesh.cpp
    src/render/renderer.cpp
    src/render/thread_pool.cpp
    src/render/material.cpp
    src/render/texture.cpp
    src/image/inflate.cpp
    src/image/png.cpp
    src/image/jpeg.cpp
    src/image/image.cpp
)

# link time optimization where the compiler and linker can do it (clang needs lld or the gold plugin for it)
include(CheckIPOSupported)
check_ipo_supported(RESULT DWRAST_LTO OUTPUT DWRAST_LTO_ERROR LANGUAGES C CXX)
if(NOT DWRAST_LTO)
    message(STATUS "link time optimization not available: ${DWRAST_LTO_ERROR}")
endif()

set(DWRAST_COMPILE_OPTIONS
    -Wall
    -Wextra
    -Wpedantic
    -O3
    -march=native
    -mavx2
    -mfma
)

add_executable(dwrast_rasterizer
    src/main.cpp
    ${DWRAST_CORE_SOURCES}
)

target_compile_definitions(dwrast_rasterizer
    PRIVATE
        DWRAST_VERSION="${PROJECT_VERSION}"
)

target_link_libraries(dwrast_rasterizer
    PRIVATE
        Threads::Threads
)

if(DWRAST_GTK)
    target_sources(dwrast_rasterizer PRIVATE src/gtkui/ui.cpp)
    target_compile_definitions(dwrast_rasterizer PRIVATE DWRAST_HAVE_GTK=1)
    target_link_libraries(dwrast_rasterizer PRIVATE PkgConfig::GTK4)
endif()

target_compile_options(dwrast_rasterizer PRIVATE ${DWRAST_COMPILE_OPTIONS})
set_property(TARGET dwrast_rasterizer PROPERTY INTERPROCEDURAL_OPTIMIZATION ${DWRAST_LTO})

enable_testing()

add_executable(dwrast_tests
    tests/test_main.cpp
    tests/test_image.cpp
    tests/test_texture.cpp
    ${DWRAST_CORE_SOURCES}
)

target_compile_options(dwrast_tests PRIVATE ${DWRAST_COMPILE_OPTIONS})
set_property(TARGET dwrast_tests PROPERTY INTERPROCEDURAL_OPTIMIZATION ${DWRAST_LTO})
target_link_libraries(dwrast_tests PRIVATE Threads::Threads)
target_compile_definitions(dwrast_tests PRIVATE DWRAST_TEST_DATA_DIR="${CMAKE_SOURCE_DIR}/tests/data")

add_test(NAME dwrast_tests COMMAND dwrast_tests)

# libFuzzer targets for the file parsers and the renderer, clang only: make fuzz builds them into build-fuzz/
option(DWRAST_FUZZERS "Build the libFuzzer targets in tests/fuzz (needs clang)" OFF)
if(DWRAST_FUZZERS)
    set(DWRAST_FUZZ_FLAGS -fsanitize=fuzzer,address,undefined,float-cast-overflow
                          -fno-sanitize-recover=undefined,float-cast-overflow -fno-omit-frame-pointer -g)
    foreach(target fuzz_image fuzz_model)
        add_executable(${target} tests/fuzz/${target}.cpp ${DWRAST_CORE_SOURCES})
        target_compile_options(${target} PRIVATE ${DWRAST_FUZZ_FLAGS} -O1 -march=native -mavx2 -mfma)
        target_link_options(${target} PRIVATE ${DWRAST_FUZZ_FLAGS})
        target_link_libraries(${target} PRIVATE Threads::Threads)
    endforeach()
endif()

# bench/compare_llvmpipe renders the same frames with DwRast and with Mesa's llvmpipe (OpenGL on the CPU):
# make compare checks that both draw the same image, then times both
option(DWRAST_COMPARE "Build bench/compare_llvmpipe (needs the EGL and OpenGL headers, runs on Mesa's llvmpipe)" OFF)
if(DWRAST_COMPARE)
    find_package(OpenGL REQUIRED COMPONENTS OpenGL EGL)
    add_executable(compare_llvmpipe bench/compare_llvmpipe.cpp ${DWRAST_CORE_SOURCES})
    target_include_directories(compare_llvmpipe PRIVATE src)
    target_compile_options(compare_llvmpipe PRIVATE ${DWRAST_COMPILE_OPTIONS})
    target_compile_definitions(compare_llvmpipe PRIVATE DWRAST_HAVE_GTK=0)
    set_property(TARGET compare_llvmpipe PROPERTY INTERPROCEDURAL_OPTIMIZATION ${DWRAST_LTO})
    target_link_libraries(compare_llvmpipe PRIVATE Threads::Threads OpenGL::OpenGL OpenGL::EGL)
endif()
