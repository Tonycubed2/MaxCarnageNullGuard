cmake_minimum_required(VERSION 3.21)

project(MaxCarnageNullGuard VERSION 2.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_compile_options(/utf-8)

find_package(DirectXTK CONFIG REQUIRED)
find_package(CommonLibSSE CONFIG REQUIRED)

add_library(${PROJECT_NAME} SHARED
    src/main.cpp
    src/RagdollFilterFix.cpp
)

target_compile_definitions(${PROJECT_NAME}
    PRIVATE
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        SKSE_SUPPORT_XBYAK
)

target_link_libraries(${PROJECT_NAME}
    PRIVATE
        CommonLibSSE::CommonLibSSE
)

set_target_properties(${PROJECT_NAME} PROPERTIES
    OUTPUT_NAME "MaxCarnageNullGuard"
)