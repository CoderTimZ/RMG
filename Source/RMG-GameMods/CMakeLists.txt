#
# RMG-GameMods CMakeLists.txt: the Game Mods' runtime, which runs a game's mods as sandboxed Lua scripts (RMG-Core
# links it, and hands it the emulator)
#

option(GAME_MODS_TESTS "Builds the Game Mods' unit tests (RMG-GameMods-Tests)" OFF)
# (the tests that run the real mods read them from a checkout of CoderTimZ/N64-Game-Mods; without one, they're skipped)
set(GAME_MODS_REPO "" CACHE PATH "A checkout of the Game Mods' repository, for the unit tests that run the real mods")

# Lua (built once, deterministic, with CORE-MATH: Source/3rdParty/CMakeLists.txt) and the runtime's own code compute
# floating-point results the same on every netplay machine (no fused multiply-adds)
add_library(RMG-GameMods STATIC
    Image.cpp
    Library.cpp
    ScriptLocale.cpp
    Manifest.cpp
    Runtime.cpp
    Sandbox.cpp
    Serializer.cpp
    Updates.cpp
)
target_include_directories(RMG-GameMods
    PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../3rdParty/mupen64plus-core/src/api ${LUA_DIR} ${CORE_MATH_DIR}
)
target_compile_options(RMG-GameMods PRIVATE ${DETERMINISTIC_FP_FLAGS})
target_link_libraries(RMG-GameMods PUBLIC lua)
set_target_properties(RMG-GameMods PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON POSITION_INDEPENDENT_CODE ON)

if (GAME_MODS_TESTS)
    add_executable(RMG-GameMods-Tests Tests/Tests.cpp)
    target_include_directories(RMG-GameMods-Tests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../3rdParty/mupen64plus-core/src/api ${LUA_DIR} ${CORE_MATH_DIR}
    )
    target_compile_options(RMG-GameMods-Tests PRIVATE ${DETERMINISTIC_FP_FLAGS})
    if (GAME_MODS_REPO)
        target_compile_definitions(RMG-GameMods-Tests PRIVATE GAME_MODS_DATA="${GAME_MODS_REPO}")
    endif()
    target_link_libraries(RMG-GameMods-Tests PRIVATE RMG-GameMods)
    set_target_properties(RMG-GameMods-Tests PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
endif()
