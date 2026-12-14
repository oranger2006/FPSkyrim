cmake_minimum_required(VERSION 3.22)

# CjBridge - SKSE plugin for Skyrim SE 1.6.1170
# Host side of the cross-game pixel bridge: publishes Skyrim's camera to the guest
# (Xash3D + CS 1.6) and composites the guest frame into Skyrim's back buffer.
# Reuses CommonLibSSE-NG already present in the SkyGun project.

set(PROJECT_NAME CjBridge)
project(${PROJECT_NAME} LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(COMMONLIB_DIR "D:/Janimemod/_ref/clsee/CommonLibSSE-NG-10.1.0")
if(EXISTS "${COMMONLIB_DIR}/CMakeLists.txt")
    add_subdirectory(${COMMONLIB_DIR} CommonLibSSE)
    set(COMMONLIB_TARGET CommonLibSSE)
else()
    message(FATAL_ERROR "CommonLibSSE-NG not found at ${COMMONLIB_DIR}")
endif()

set(MINHOOK_DIR "D:/Janimemod/_ref/minhook/minhook-master")
add_library(minhook STATIC
    "${MINHOOK_DIR}/src/buffer.c"
    "${MINHOOK_DIR}/src/hook.c"
    "${MINHOOK_DIR}/src/trampoline.c"
    "${MINHOOK_DIR}/src/hde/hde64.c"
)
target_include_directories(minhook PUBLIC "${MINHOOK_DIR}/include" "${MINHOOK_DIR}/src")
set_target_properties(minhook PROPERTIES C_STANDARD 11)

add_library(${PROJECT_NAME} SHARED skyrim/plugin.cpp)

target_link_libraries(${PROJECT_NAME} PRIVATE ${COMMONLIB_TARGET} minhook)

target_compile_options(${PROJECT_NAME} PRIVATE /utf-8 /MP)
set_target_properties(minhook PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreadedDLL")
target_compile_definitions(${PROJECT_NAME} PRIVATE CJBRIDGE_VERSION="0.1.0")

set_target_properties(${PROJECT_NAME} PROPERTIES
    OUTPUT_NAME "CjBridge"
    PREFIX ""
    SUFFIX ".dll"
)
