cmake_minimum_required(VERSION 3.29)

project(Recuber
    VERSION 0.1.0
    DESCRIPTION "D2RLoader plugin that recalls Horadric Cube recipes"
    LANGUAGES CXX RC)

if(NOT WIN32)
    message(FATAL_ERROR "Recuber is a Windows DLL; on Linux, configure with a mingw preset.")
endif()

if(MINGW)
    # Applies to the SDK examples too: no "lib" prefix, and no dependency on
    # the MinGW runtime DLLs at load time.
    set(CMAKE_SHARED_LIBRARY_PREFIX "")
    string(APPEND CMAKE_SHARED_LINKER_FLAGS " -static")
endif()

include(FetchContent)
# SDK 0.6.0, plugin ABI 5.
FetchContent_Declare(D2RLPluginSDK
    GIT_REPOSITORY https://github.com/D2RLoader/PluginSDK.git
    GIT_TAG 0b8f35a75278d2c83b499c06bb6641fd69c3e8b5)
FetchContent_MakeAvailable(D2RLPluginSDK)

add_library(Recuber SHARED src/plugin.cpp src/plugin.rc)
d2rlplugin_embed_config(TARGET Recuber FILE config/recuber.toml)

target_link_libraries(Recuber PRIVATE D2RLPlugin::D2RLPlugin)
target_compile_features(Recuber PRIVATE cxx_std_20)
set_target_properties(Recuber PROPERTIES
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
    OUTPUT_NAME d2rl-recuber)

target_compile_definitions(Recuber PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)

if(MSVC)
    target_compile_options(Recuber PRIVATE /W4 /permissive- /utf-8)
else()
    target_compile_options(Recuber PRIVATE -Wall -Wextra -Wpedantic
        # The SDK's own style leaves zeroed fields out of designated initializers.
        -Wno-missing-field-initializers)
endif()

# Unit tests for the logic that makes no SDK calls. On Linux they run in Wine.
enable_testing()
add_executable(RecuberTests tests/recipe_tests.cpp)
target_compile_features(RecuberTests PRIVATE cxx_std_20)
target_link_options(RecuberTests PRIVATE $<$<BOOL:${MINGW}>:-static>)
add_test(NAME recipe COMMAND RecuberTests)
