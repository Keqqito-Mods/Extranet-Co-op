# Alternative build (MSVC or MinGW). The primary build is scripts/build_asi.ps1.
#   cmake -S . -B build-cmake -A x64 [-DME_GAME=2] && cmake --build build-cmake --config Release
cmake_minimum_required(VERSION 3.20)
project(MELECoop LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(MSVC)
    add_compile_options(/W4 /permissive- /MP /utf-8)
    add_compile_definitions(_CRT_SECURE_NO_WARNINGS NOMINMAX WIN32_LEAN_AND_MEAN)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
else()
    add_compile_definitions(WIN32_LEAN_AND_MEAN)
endif()

# --- Third party -------------------------------------------------------------
add_library(enet STATIC
    extern/enet/callbacks.c extern/enet/compress.c extern/enet/host.c extern/enet/list.c
    extern/enet/packet.c extern/enet/peer.c extern/enet/protocol.c extern/enet/win32.c)
target_include_directories(enet PUBLIC extern/enet/include)
target_link_libraries(enet PUBLIC ws2_32 winmm)

add_library(minhook STATIC
    extern/minhook/src/buffer.c extern/minhook/src/hook.c
    extern/minhook/src/trampoline.c extern/minhook/src/hde/hde64.c)
target_include_directories(minhook PUBLIC extern/minhook/include)

add_library(imgui STATIC
    extern/imgui/imgui.cpp extern/imgui/imgui_draw.cpp extern/imgui/imgui_tables.cpp
    extern/imgui/imgui_widgets.cpp extern/imgui/backends/imgui_impl_dx11.cpp
    extern/imgui/backends/imgui_impl_win32.cpp)
target_include_directories(imgui PUBLIC extern/imgui extern/imgui/backends)

# --- The ASI -----------------------------------------------------------------
# v0.16.0 (ME1/ME2 port): ME_GAME picks the game layer (1, 2 or 3; default 3): shared sources plus src/Game/LE<n>.
set(ME_GAME 3 CACHE STRING "Game to build for: 1 (ME1LECoop), 2 (ME2LECoop) or 3 (ME3LECoop)")
set_property(CACHE ME_GAME PROPERTY STRINGS 1 2 3)
set(ME_COOP_NAME "ME${ME_GAME}LECoop")
file(GLOB_RECURSE ME_COOP_SOURCES CONFIGURE_DEPENDS
    src/Core/*.cpp src/Network/*.cpp src/Util/*.cpp src/UI/*.cpp src/Game/Common/*.cpp src/Game/LE${ME_GAME}/*.cpp)
if(NOT ME_GAME EQUAL 3)   # v0.19.0: the co-op modules ME1 and ME2 share
    file(GLOB_RECURSE ME_COOP_PORT_SOURCES CONFIGURE_DEPENDS src/Game/Port/*.cpp)
    list(APPEND ME_COOP_SOURCES ${ME_COOP_PORT_SOURCES})
endif()
add_library(${ME_COOP_NAME} SHARED ${ME_COOP_SOURCES})
target_compile_definitions(${ME_COOP_NAME} PRIVATE ME_GAME=${ME_GAME})
target_include_directories(${ME_COOP_NAME} PRIVATE src src/Game/Common src/Game/LE${ME_GAME} src/Game/Port
    extern/steamworks_sdk/sdk/public)   # v0.12.0: Steam headers only
target_link_libraries(${ME_COOP_NAME} PRIVATE enet minhook imgui
    ws2_32 winmm psapi d3d11 dxgi d3dcompiler gdi32 dwmapi shell32 ole32 uuid version)
set_target_properties(${ME_COOP_NAME} PROPERTIES SUFFIX ".asi" PREFIX "" OUTPUT_NAME "${ME_COOP_NAME}")

# --- Engine-independent protocol / transport tests ----------------------------
add_executable(ProtocolTests tests/ProtocolTests.cpp src/Network/NetTransport.cpp src/Network/PacketInject.cpp)
target_include_directories(ProtocolTests PRIVATE src)
target_compile_definitions(ProtocolTests PRIVATE ME_GAME=${ME_GAME})
target_link_libraries(ProtocolTests PRIVATE enet)
enable_testing()
add_test(NAME ProtocolTests COMMAND ProtocolTests)
