cmake_minimum_required(VERSION 3.20)
project(ChronoShift LANGUAGES CXX)

if(NOT WIN32)
    message(FATAL_ERROR "ChronoShift is a Windows-only prototype.")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(BUILD_SHARED_LIBS OFF CACHE BOOL "Build MinHook statically" FORCE)
add_subdirectory(third_party/minhook EXCLUDE_FROM_ALL)

add_library(chronoshift STATIC
    src/iat_hooks.cpp
)
target_include_directories(chronoshift PUBLIC include)
target_link_libraries(chronoshift PUBLIC minhook)
target_compile_definitions(chronoshift PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00)

add_executable(hook_demo src/demo.cpp)
target_link_libraries(hook_demo PRIVATE chronoshift)
target_compile_definitions(hook_demo PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00)

add_executable(chronoshift_tests tests/core_tests.cpp)
target_link_libraries(chronoshift_tests PRIVATE chronoshift)
target_compile_definitions(chronoshift_tests PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00)

add_executable(ChronoShiftProbe src/target_probe.cpp)
target_compile_definitions(ChronoShiftProbe PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00)

add_executable(ChronoShiftInjectionSmoke tests/injection_smoke.cpp)
target_compile_definitions(ChronoShiftInjectionSmoke PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00)

# Target used by the launcher end-to-end test; the name encodes its bitness so
# both build trees can coexist in one release folder.
if(CMAKE_SIZEOF_VOID_P EQUAL 8)
    set(CHRONOSHIFT_ARGDUMP_NAME "ChronoShiftArgDump64")
else()
    set(CHRONOSHIFT_ARGDUMP_NAME "ChronoShiftArgDump32")
endif()
add_executable(ChronoShiftArgDump src/arg_dump.cpp)
set_target_properties(ChronoShiftArgDump PROPERTIES OUTPUT_NAME "${CHRONOSHIFT_ARGDUMP_NAME}")
target_compile_definitions(ChronoShiftArgDump PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00)

add_executable(ChronoShiftLauncherSmoke tests/launcher_smoke.cpp)
target_compile_definitions(ChronoShiftLauncherSmoke PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00)

# Screenshot / read-back helper used during UI verification (not shipped).
add_executable(ChronoShiftGuiShot tests/gui_shot.cpp)
add_executable(ChronoShiftIconProbe tests/icon_probe.cpp)
add_executable(ChronoShiftThumbProbe tests/thumb_probe.cpp)
add_executable(ChronoShiftIconDump tests/icon_dump.cpp)
target_compile_definitions(ChronoShiftThumbProbe PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00)
target_link_libraries(ChronoShiftThumbProbe PRIVATE shlwapi shell32 ole32 uuid)
target_compile_definitions(ChronoShiftIconProbe PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00)
target_link_libraries(ChronoShiftIconProbe PRIVATE shlwapi shell32 ole32 uuid)
target_compile_definitions(ChronoShiftLauncherSmoke PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00)

add_library(chronoshift_hook SHARED src/hook_exports.cpp)
if(CMAKE_SIZEOF_VOID_P EQUAL 8)
    set(CHRONOSHIFT_HOOK_NAME "chronoshift_hook64")
    set(CHRONOSHIFT_HOOK_DEF "${CMAKE_CURRENT_SOURCE_DIR}/src/hook_exports64.def")
else()
    set(CHRONOSHIFT_HOOK_NAME "chronoshift_hook32")
    set(CHRONOSHIFT_HOOK_DEF "${CMAKE_CURRENT_SOURCE_DIR}/src/hook_exports32.def")
endif()
# 32-bit builds decorate the stdcall export; the .def file publishes the
# undecorated name the injector looks up.
target_sources(chronoshift_hook PRIVATE "${CHRONOSHIFT_HOOK_DEF}")
set_target_properties(chronoshift_hook PROPERTIES PREFIX "" OUTPUT_NAME "${CHRONOSHIFT_HOOK_NAME}")
target_link_libraries(chronoshift_hook PRIVATE chronoshift)
target_compile_definitions(chronoshift_hook PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00)

add_executable(ChronoShift WIN32 src/launcher.cpp)
if(CMAKE_SIZEOF_VOID_P EQUAL 8)
    set(CHRONOSHIFT_GUI_NAME "ChronoShift")
else()
    # In the x86 build this same source is the helper the 64-bit GUI delegates
    # 32-bit targets to, and can also serve as the GUI on 32-bit Windows.
    set(CHRONOSHIFT_GUI_NAME "ChronoShift32")
endif()
set_target_properties(ChronoShift PROPERTIES OUTPUT_NAME "${CHRONOSHIFT_GUI_NAME}")
# Explorer shows the product name / version from this resource, matching the
# "ChronoShift V1.0" caption.
enable_language(RC)
if(MINGW)
    set(CMAKE_RC_FLAGS "${CMAKE_RC_FLAGS} --codepage=65001")
endif()
target_sources(ChronoShift PRIVATE src/version.rc)
if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    target_compile_definitions(ChronoShift PRIVATE CHRONOSHIFT_X86_BUILD)
endif()
target_link_libraries(ChronoShift PRIVATE user32 gdi32 comdlg32 comctl32 shell32 ole32 uuid advapi32)
if(MINGW)
    # Keep the in-process test from caching IAT function pointers across install.
    target_compile_options(hook_demo PRIVATE -O0)
    foreach(target ChronoShift hook_demo chronoshift_tests ChronoShiftProbe ChronoShiftInjectionSmoke
                   ChronoShiftArgDump ChronoShiftLauncherSmoke ChronoShiftGuiShot
                   ChronoShiftIconProbe ChronoShiftThumbProbe ChronoShiftIconDump)
        target_link_options(${target} PRIVATE -municode -static -static-libgcc -static-libstdc++)
    endforeach()
    target_link_options(chronoshift_hook PRIVATE -static -static-libgcc -static-libstdc++)
endif()
target_compile_definitions(ChronoShift PRIVATE UNICODE _UNICODE _WIN32_WINNT=0x0A00)
add_dependencies(ChronoShift chronoshift_hook)
if(MSVC)
    foreach(target chronoshift hook_demo chronoshift_tests ChronoShiftProbe ChronoShiftInjectionSmoke chronoshift_hook ChronoShift)
        target_compile_options(${target} PRIVATE /utf-8 /W4 /permissive- /EHsc)
    endforeach()
endif()

enable_testing()
add_test(NAME chronoshift_core COMMAND chronoshift_tests)
add_test(NAME chronoshift_hook_injection COMMAND ChronoShiftInjectionSmoke)
add_test(NAME chronoshift_launcher_smoke COMMAND ChronoShiftLauncherSmoke)
