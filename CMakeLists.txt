cmake_minimum_required(VERSION 3.22)

set(TARGET AbioticThirdPersonCpp)
project(${TARGET})

add_library(${TARGET} SHARED
    src/dllmain.cpp
    src/AbioticThirdPersonCpp.cpp
    src/NativeDetours.cpp
)

target_include_directories(${TARGET} PRIVATE "include")
target_link_libraries(${TARGET} PRIVATE UE4SS PolyHook_2)
