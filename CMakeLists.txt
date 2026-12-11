cmake_minimum_required(VERSION 3.20)

project(dwrast_rasterizer
    VERSION 0.1.0
    LANGUAGES C CXX
)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

find_package(PkgConfig REQUIRED)
find_package(Threads REQUIRED)
pkg_check_modules(GTK4 REQUIRED IMPORTED_TARGET gtk4)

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

set(DWRAST_COMPILE_OPTIONS
    -Wall
    -Wextra
    -Wpedantic
    -O3
    -march=native
    -flto
    -mavx2
    -mfma
)

add_executable(dwrast_rasterizer
    src/main.cpp
    src/gtkui/ui.cpp
    ${DWRAST_CORE_SOURCES}
)

target_compile_definitions(dwrast_rasterizer
    PRIVATE
        DWRAST_VERSION="${PROJECT_VERSION}"
)

target_link_libraries(dwrast_rasterizer
    PRIVATE
        PkgConfig::GTK4
        Threads::Threads
)

target_compile_options(dwrast_rasterizer PRIVATE ${DWRAST_COMPILE_OPTIONS})

enable_testing()

add_executable(dwrast_tests
    tests/test_main.cpp
    tests/test_image.cpp
    tests/test_texture.cpp
    ${DWRAST_CORE_SOURCES}
)

target_compile_options(dwrast_tests PRIVATE ${DWRAST_COMPILE_OPTIONS})
target_link_libraries(dwrast_tests PRIVATE Threads::Threads)
target_compile_definitions(dwrast_tests PRIVATE DWRAST_TEST_DATA_DIR="${CMAKE_SOURCE_DIR}/tests/data")

add_test(NAME dwrast_tests COMMAND dwrast_tests)
