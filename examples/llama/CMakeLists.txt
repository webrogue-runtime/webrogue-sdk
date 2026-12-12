cmake_minimum_required(VERSION 3.22.0 FATAL_ERROR)

project(LLama LANGUAGES C CXX)

set(LLAMA_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(LLAMA_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(LLAMA_BUILD_SERVER OFF CACHE BOOL "" FORCE)

set(GGML_WEBGPU ON CACHE BOOL "" FORCE)
set(GGML_CPU ON CACHE BOOL "" FORCE)


add_compile_options(-D_WASI_EMULATED_SIGNAL)
add_subdirectory(llama.cpp)

find_package(SDL3 REQUIRED)
find_package(SDL3_ttf REQUIRED)

add_executable(main main.cpp)

target_link_libraries(
    main
    webgpu
    llama
    SDL3
    SDL3_ttf
    freetype
    png
    zlib
    wr4c
    dl
)
