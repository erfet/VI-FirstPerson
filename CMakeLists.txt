cmake_minimum_required(VERSION 3.20)
project(vi_firstperson LANGUAGES CXX VERSION 1.1.1)

# Builds dxgi.dll: a proxy that forwards DXGI to System32 and turns on the
# game's own first-person camera. MSVC is preferred - antivirus heuristics tend
# to flag MinGW-built proxy dlls (VI-Ultrawide hit exactly that and moved to
# MSVC in v0.1.4).
#
#   MSVC:   cmake -S . -B build -A x64 && cmake --build build --config Release
#   MinGW:  x86_64-w64-mingw32-g++ -std=c++20 -O2 -mcx16 -shared -static-libgcc \
#             -static-libstdc++ -s -o dxgi.dll src/main.cpp -lkernel32 -luser32 -lgdi32

add_library(dxgi SHARED src/main.cpp)
set_target_properties(dxgi PROPERTIES
    OUTPUT_NAME "dxgi"
    PREFIX ""
    CXX_STANDARD 20
    CXX_STANDARD_REQUIRED ON)
target_compile_definitions(dxgi PRIVATE VIFP_VERSION="${PROJECT_VERSION}" WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(dxgi PRIVATE kernel32 user32 gdi32)

if(MSVC)
    target_compile_options(dxgi PRIVATE /W4 /O2)
    # Static CRT, so no VC++ redistributable is needed next to the game.
    set_property(TARGET dxgi PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded")
    target_link_options(dxgi PRIVATE /MANIFEST:NO)
else()
    target_compile_options(dxgi PRIVATE -Wall -Wextra -O2 -mcx16)
    target_link_options(dxgi PRIVATE -static-libgcc -static-libstdc++ -s)
endif()
