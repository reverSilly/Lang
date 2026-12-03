cmake_minimum_required(VERSION 3.20)
project(LangCompiler LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(FetchContent)

# Optional LLVM AOT backend (minimum baseline LLVM 18; compatible with LLVM 18–23).
# Note: LLVM's LLVMConfigVersion.cmake requires exact major.minor matching (and LLVM 18+
# uses X.1.Z for releases), so we discover LLVM without a version arg and check major >= 18.
set(LANG_ENABLE_LLVM "AUTO" CACHE STRING "Enable LLVM AOT backend: AUTO, ON, or OFF")
set_property(CACHE LANG_ENABLE_LLVM PROPERTY STRINGS AUTO ON OFF)
string(TOUPPER "${LANG_ENABLE_LLVM}" _LANG_ENABLE_LLVM_UPPER)
if(NOT _LANG_ENABLE_LLVM_UPPER MATCHES "^(AUTO|ON|OFF)$")
    message(FATAL_ERROR "LANG_ENABLE_LLVM must be AUTO, ON, or OFF (got '${LANG_ENABLE_LLVM}')")
endif()

set(LANG_USE_LLVM FALSE)
if(NOT _LANG_ENABLE_LLVM_UPPER STREQUAL "OFF")
    set(_LANG_LLVM_HINTS
        /usr/lib/llvm-23/cmake
        /usr/lib/llvm-22/cmake
        /usr/lib/llvm-21/cmake
        /usr/lib/llvm-20/cmake
        /usr/lib/llvm-19/cmake
        /usr/lib/llvm-18/cmake
        /opt/homebrew/opt/llvm/lib/cmake/llvm
        /usr/local/opt/llvm/lib/cmake/llvm
    )
    find_package(LLVM CONFIG QUIET HINTS ${_LANG_LLVM_HINTS})
    if(LLVM_FOUND AND LLVM_VERSION_MAJOR GREATER_EQUAL 18)
        set(LANG_USE_LLVM TRUE)
    elseif(_LANG_ENABLE_LLVM_UPPER STREQUAL "ON")
        if(LLVM_FOUND)
            message(FATAL_ERROR
                "LLVM >= 18 is required, but found LLVM ${LLVM_PACKAGE_VERSION} at ${LLVM_DIR}. "
                "Install llvm-18-dev (or newer) or pass -DLLVM_DIR=<path-to-llvm-cmake>.")
        else()
            message(FATAL_ERROR
                "LLVM >= 18 not found (LANG_ENABLE_LLVM=ON). "
                "Install llvm-18-dev (or newer) or pass -DLLVM_DIR=<path-to-llvm-cmake>.")
        endif()
    endif()
endif()

if(LANG_USE_LLVM)
    find_program(LANG_CLANGXX_EXECUTABLE
        NAMES "clang++-${LLVM_VERSION_MAJOR}" clang++
        HINTS "${LLVM_TOOLS_BINARY_DIR}" "/usr/lib/llvm-${LLVM_VERSION_MAJOR}/bin"
    )
    if(NOT LANG_CLANGXX_EXECUTABLE)
        if(_LANG_ENABLE_LLVM_UPPER STREQUAL "ON")
            message(FATAL_ERROR
                "clang++-${LLVM_VERSION_MAJOR} not found (required to compile PureOps.cpp to embedded LLVM bitcode). "
                "Install clang-${LLVM_VERSION_MAJOR} or pass -DLANG_CLANGXX_EXECUTABLE=<path>.")
        else()
            message(STATUS "clang++-${LLVM_VERSION_MAJOR} not found; disabling LLVM AOT backend (AUTO)")
            set(LANG_USE_LLVM FALSE)
        endif()
    endif()
endif()

if(LANG_USE_LLVM)
    message(STATUS "LLVM AOT backend enabled (LLVM ${LLVM_PACKAGE_VERSION}, clang++: ${LANG_CLANGXX_EXECUTABLE})")
else()
    message(STATUS "LLVM AOT backend disabled (LANG_ENABLE_LLVM=${LANG_ENABLE_LLVM})")
endif()

# Optional Souffle Datalog static analyzer (build-time codegen via `souffle -g`, UPL-1.0)
set(LANG_ENABLE_SOUFFLE "AUTO" CACHE STRING "Enable Souffle static analysis: AUTO, ON, or OFF")
set_property(CACHE LANG_ENABLE_SOUFFLE PROPERTY STRINGS AUTO ON OFF)
string(TOUPPER "${LANG_ENABLE_SOUFFLE}" _LANG_ENABLE_SOUFFLE_UPPER)
if(NOT _LANG_ENABLE_SOUFFLE_UPPER MATCHES "^(AUTO|ON|OFF)$")
    message(FATAL_ERROR "LANG_ENABLE_SOUFFLE must be AUTO, ON, or OFF (got '${LANG_ENABLE_SOUFFLE}')")
endif()

set(LANG_USE_SOUFFLE FALSE)
if(NOT _LANG_ENABLE_SOUFFLE_UPPER STREQUAL "OFF")
    find_program(SOUFFLE_EXECUTABLE NAMES souffle)
    find_path(SOUFFLE_INCLUDE_DIR NAMES souffle/SouffleInterface.h)
    if(SOUFFLE_EXECUTABLE AND SOUFFLE_INCLUDE_DIR)
        set(LANG_USE_SOUFFLE TRUE)
    elseif(_LANG_ENABLE_SOUFFLE_UPPER STREQUAL "ON")
        message(FATAL_ERROR
            "Souffle not found (LANG_ENABLE_SOUFFLE=ON). "
            "Install Souffle (executable + souffle/SouffleInterface.h) or set -DLANG_ENABLE_SOUFFLE=OFF.")
    endif()
endif()

if(LANG_USE_SOUFFLE)
    message(STATUS "Souffle static analysis enabled (exe: ${SOUFFLE_EXECUTABLE}, inc: ${SOUFFLE_INCLUDE_DIR})")
else()
    message(STATUS "Souffle static analysis disabled (LANG_ENABLE_SOUFFLE=${LANG_ENABLE_SOUFFLE})")
endif()

# Locate system libffi (MIT License; see THIRD_PARTY_LICENSES.md)
find_package(PkgConfig QUIET)
if(PkgConfig_FOUND)
    pkg_check_modules(LIBFFI QUIET IMPORTED_TARGET libffi)
endif()

if(NOT LIBFFI_FOUND)
    find_path(LIBFFI_INCLUDE_DIR NAMES ffi.h PATH_SUFFIXES ffi)
    find_library(LIBFFI_LIBRARY NAMES ffi libffi)
    if(LIBFFI_INCLUDE_DIR AND LIBFFI_LIBRARY)
        add_library(PkgConfig::LIBFFI INTERFACE IMPORTED)
        target_include_directories(PkgConfig::LIBFFI INTERFACE ${LIBFFI_INCLUDE_DIR})
        target_link_libraries(PkgConfig::LIBFFI INTERFACE ${LIBFFI_LIBRARY})
        set(LIBFFI_FOUND TRUE)
    endif()
endif()

if(NOT LIBFFI_FOUND)
    message(FATAL_ERROR
        "libffi not found. Please install libffi development headers "
        "(e.g., `apt install libffi-dev`, `pacman -S libffi`, or `brew install libffi`).")
endif()

# Locate cereal (BSD-3-Clause; see THIRD_PARTY_LICENSES.md), with FetchContent fallback
find_package(cereal QUIET)
if(NOT cereal_FOUND)
    find_path(CEREAL_INCLUDE_DIR NAMES cereal/cereal.hpp)
    if(CEREAL_INCLUDE_DIR)
        add_library(cereal::cereal INTERFACE IMPORTED)
        target_include_directories(cereal::cereal SYSTEM INTERFACE ${CEREAL_INCLUDE_DIR})
    else()
        set(JUST_INSTALL_CEREAL ON CACHE BOOL "" FORCE)
        set(SKIP_PORTABILITY_TEST ON CACHE BOOL "" FORCE)
        set(BUILD_DOC OFF CACHE BOOL "" FORCE)
        set(BUILD_SANDBOX OFF CACHE BOOL "" FORCE)
        set(BUILD_TESTS OFF CACHE BOOL "" FORCE)
        FetchContent_Declare(
            cereal
            GIT_REPOSITORY https://github.com/USCiLab/cereal.git
            GIT_TAG v1.3.2
            GIT_SHALLOW TRUE
        )
        FetchContent_MakeAvailable(cereal)
        if(TARGET cereal::cereal)
            get_target_property(_cereal_real cereal::cereal ALIASED_TARGET)
            if(NOT _cereal_real)
                set(_cereal_real cereal::cereal)
            endif()
            get_target_property(_cereal_inc ${_cereal_real} INTERFACE_INCLUDE_DIRECTORIES)
            if(_cereal_inc)
                set_target_properties(${_cereal_real} PROPERTIES INTERFACE_SYSTEM_INCLUDE_DIRECTORIES "${_cereal_inc}")
            endif()
        endif()
    endif()
endif()

# Locate Boost.PFR (BSL-1.0; see THIRD_PARTY_LICENSES.md), with FetchContent fallback
find_path(BOOST_PFR_INCLUDE_DIR NAMES boost/pfr.hpp)
if(BOOST_PFR_INCLUDE_DIR)
    add_library(boost_pfr INTERFACE IMPORTED)
    target_include_directories(boost_pfr SYSTEM INTERFACE ${BOOST_PFR_INCLUDE_DIR})
else()
    FetchContent_Declare(
        boost_pfr
        GIT_REPOSITORY https://github.com/boostorg/pfr.git
        GIT_TAG 2.2.0
        GIT_SHALLOW TRUE
        SOURCE_SUBDIR _nonexistent_subdir
    )
    FetchContent_MakeAvailable(boost_pfr)
    add_library(boost_pfr INTERFACE)
    target_include_directories(boost_pfr SYSTEM INTERFACE ${boost_pfr_SOURCE_DIR}/include)
endif()

# ----------------------------------------------------------------------------
# Module 1: lang_runtime — minimal target runtime (AST codec + evaluator + FFI + AOT bridge)
# Zero parser and zero compile-time capabilities.
# ----------------------------------------------------------------------------
add_library(lang_runtime STATIC
    ast/AstCodec.cpp
    ast/AstIndex.cpp
    ast/AstPrinter.cpp
    runtime/PureOps.cpp
    runtime/FieldMap.cpp
    runtime/Shape.cpp
    runtime/FrameStack.cpp
    runtime/Prototype.cpp
    runtime/FfiDispatch.cpp
    runtime/Runtime.cpp
    runtime/AotBridge.cpp
    eval/Evaluator.cpp
    eval/CliArgs.cpp
)
target_include_directories(lang_runtime PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(lang_runtime PUBLIC PkgConfig::LIBFFI ${CMAKE_DL_LIBS})
target_link_libraries(lang_runtime PRIVATE cereal::cereal boost_pfr)
target_compile_options(lang_runtime PRIVATE -Wall -Wextra)
# GCC disables tail-call optimization for C++20 coroutine symmetric transfer at -O0/-O1
# unless -foptimize-sibling-calls is enabled, which causes stack overflow during Layer 1 bootstrap.
set_source_files_properties(eval/Evaluator.cpp PROPERTIES
    COMPILE_OPTIONS "$<$<CXX_COMPILER_ID:GNU>:-foptimize-sibling-calls>"
)

# Process-unique C entry shell for standalone AOT executables (links with app.o + lang_runtime)
add_library(lang_aot_entry STATIC aot_entry.cpp)
target_link_libraries(lang_aot_entry PUBLIC lang_runtime)
target_compile_options(lang_aot_entry PRIVATE -Wall -Wextra)

# Minimal packed-executable stub linking ONLY lang_runtime
add_executable(lang_stub stub_main.cpp)
target_link_libraries(lang_stub PRIVATE lang_runtime)
target_compile_options(lang_stub PRIVATE -Wall -Wextra)

# Build-time tool that embeds binary assets into generated C++ files
add_executable(embed_stub tools/embed_stub.cpp)
target_compile_options(embed_stub PRIVATE -Wall -Wextra)

set(EMBEDDED_STUB_CPP "${CMAKE_CURRENT_BINARY_DIR}/generated/EmbeddedStub.cpp")
file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/generated")
add_custom_command(
    OUTPUT "${EMBEDDED_STUB_CPP}"
    COMMAND embed_stub "$<TARGET_FILE:lang_stub>" "${EMBEDDED_STUB_CPP}"
    DEPENDS embed_stub lang_stub
    COMMENT "Embedding lang_stub into EmbeddedStub.cpp"
    VERBATIM
)

set(EMBEDDED_PURE_OPS_SOURCES)
if(LANG_USE_LLVM)
    set(PURE_OPS_BC "${CMAKE_CURRENT_BINARY_DIR}/generated/embedded_ops.bc")
    set(EMBEDDED_PURE_OPS_CPP "${CMAKE_CURRENT_BINARY_DIR}/generated/EmbeddedPureOps.cpp")
    add_custom_command(
        OUTPUT "${PURE_OPS_BC}"
        COMMAND "${LANG_CLANGXX_EXECUTABLE}"
            -std=c++20 -O1 -emit-llvm -fno-exceptions -fno-rtti
            -DLANG_PURE_OPS_BITCODE=1
            -c "${CMAKE_CURRENT_SOURCE_DIR}/runtime/PureOps.cpp"
            -o "${PURE_OPS_BC}"
        DEPENDS
            "${CMAKE_CURRENT_SOURCE_DIR}/runtime/PureOps.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/runtime/PureOps.cpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/runtime/FieldMap.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/runtime/Shape.h"
        COMMENT "Compiling runtime/PureOps.cpp to embedded_ops.bc"
        VERBATIM
    )
    add_custom_command(
        OUTPUT "${EMBEDDED_PURE_OPS_CPP}"
        COMMAND embed_stub
            "${PURE_OPS_BC}" "${EMBEDDED_PURE_OPS_CPP}"
            "backend/EmbeddedPureOps.h" "reverSilly::Lang::Backend" "embedded_pure_ops_bc"
        DEPENDS embed_stub "${PURE_OPS_BC}"
        COMMENT "Embedding embedded_ops.bc into EmbeddedPureOps.cpp"
        VERBATIM
    )
    list(APPEND EMBEDDED_PURE_OPS_SOURCES "${EMBEDDED_PURE_OPS_CPP}")
endif()

# ----------------------------------------------------------------------------
# Module 2: lang_compiler — parser + compile-time capabilities + optional LLVM/Souffle
# ----------------------------------------------------------------------------
add_library(lang_compiler STATIC
    parser/Peg.cpp
    parser/Layer0.cpp
    eval/Capabilities.cpp
    eval/RuntimeCaps.cpp
    eval/FfiCaps.cpp
    eval/CompilerCaps.cpp
    opt/AstInline.cpp
    analysis/StaticAnalysis.cpp
    backend/LlvmBackend.cpp
    backend/LlvmConstTable.cpp
    backend/LlvmIntrinsics.cpp
    backend/LlvmStaticFrame.cpp
    "${EMBEDDED_STUB_CPP}"
    ${EMBEDDED_PURE_OPS_SOURCES}
)
target_link_libraries(lang_compiler PUBLIC lang_runtime)
target_compile_options(lang_compiler PRIVATE -Wall -Wextra)

if(LANG_USE_LLVM)
    target_compile_definitions(lang_compiler PUBLIC LANG_HAS_LLVM=1)
    target_include_directories(lang_compiler SYSTEM PRIVATE ${LLVM_INCLUDE_DIRS})
    separate_arguments(LANG_LLVM_DEFS NATIVE_COMMAND ${LLVM_DEFINITIONS})
    target_compile_definitions(lang_compiler PRIVATE ${LANG_LLVM_DEFS})
    if(LLVM_LINK_LLVM_DYLIB AND TARGET LLVM)
        target_link_libraries(lang_compiler PRIVATE LLVM)
    else()
        llvm_map_components_to_libnames(LANG_LLVM_LIBS core support passes native bitreader linker)
        target_link_libraries(lang_compiler PRIVATE ${LANG_LLVM_LIBS})
    endif()
endif()

if(LANG_USE_SOUFFLE)
    find_package(Threads REQUIRED)
    set(SOUFFLE_DL_SRC "${CMAKE_CURRENT_SOURCE_DIR}/analysis/static_analysis.dl")
    set(SOUFFLE_GEN_CPP "${CMAKE_CURRENT_BINARY_DIR}/generated/lang_static_analysis.cpp")
    add_custom_command(
        OUTPUT "${SOUFFLE_GEN_CPP}"
        COMMAND "${SOUFFLE_EXECUTABLE}" -g "${SOUFFLE_GEN_CPP}" "${SOUFFLE_DL_SRC}"
        DEPENDS "${SOUFFLE_DL_SRC}"
        COMMENT "Synthesizing Souffle C++ analyzer from analysis/static_analysis.dl"
        VERBATIM
    )
    # Build as an OBJECT library propagated via INTERFACE $<TARGET_OBJECTS:...> so
    # downstream executables link the .o directly (never archived into liblang_compiler.a
    # where ld could drop ProgramFactory's static self-registration constructor).
    # Compile in C++17 mode because Souffle 2.5's CompiledSouffle.h/Brie.h/WriteStream.h
    # use C++17-only constructs (std::memory_order::memory_order_relaxed, tcb::make_span).
    add_library(lang_souffle_analysis OBJECT "${SOUFFLE_GEN_CPP}")
    set_target_properties(lang_souffle_analysis PROPERTIES
        CXX_STANDARD 17
        CXX_STANDARD_REQUIRED ON
        CXX_EXTENSIONS OFF
    )
    target_compile_definitions(lang_souffle_analysis PRIVATE __EMBEDDED_SOUFFLE__)
    target_include_directories(lang_souffle_analysis SYSTEM PRIVATE "${SOUFFLE_INCLUDE_DIR}")
    target_compile_options(lang_souffle_analysis PRIVATE -w)

    target_compile_definitions(lang_compiler PUBLIC LANG_HAS_SOUFFLE=1)
    target_include_directories(lang_compiler SYSTEM PRIVATE "${SOUFFLE_INCLUDE_DIR}")
    target_sources(lang_compiler INTERFACE $<TARGET_OBJECTS:lang_souffle_analysis>)
    target_link_libraries(lang_compiler PUBLIC Threads::Threads)
endif()

add_executable(lang main.cpp)
target_link_libraries(lang PRIVATE lang_compiler)
target_compile_options(lang PRIVATE -Wall -Wextra)

add_executable(lang_inspect tools/lang_inspect.cpp)
target_link_libraries(lang_inspect PRIVATE lang_compiler)
target_compile_options(lang_inspect PRIVATE -Wall -Wextra)

enable_testing()

add_executable(test_ast_codec tests/test_ast_codec.cpp)
target_link_libraries(test_ast_codec PRIVATE lang_runtime)
target_compile_options(test_ast_codec PRIVATE -Wall -Wextra -UNDEBUG)
add_test(NAME test_ast_codec COMMAND test_ast_codec)

add_executable(test_aot_bridge tests/test_aot_bridge.cpp)
target_link_libraries(test_aot_bridge PRIVATE lang_runtime)
target_compile_options(test_aot_bridge PRIVATE -Wall -Wextra -UNDEBUG)
add_test(NAME test_aot_bridge COMMAND test_aot_bridge)

foreach(test_name IN ITEMS test_ast_inline test_ast_printer test_step1 test_step2 test_step3 test_capabilities test_ffi test_llvm_backend test_static_analysis test_souffle_smoke)
    add_executable(${test_name} tests/${test_name}.cpp)
    target_link_libraries(${test_name} PRIVATE lang_compiler)
    target_compile_options(${test_name} PRIVATE -Wall -Wextra -UNDEBUG)
    add_test(NAME ${test_name} COMMAND ${test_name})
endforeach()

if(LANG_USE_SOUFFLE)
    target_include_directories(test_souffle_smoke SYSTEM PRIVATE "${SOUFFLE_INCLUDE_DIR}")
endif()

add_test(
    NAME test_layer1_e2e
    COMMAND lang ${CMAKE_CURRENT_SOURCE_DIR}/../tests/run_tests.lang
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/..
)

foreach(l1_test IN ITEMS
    test_literals
    test_ops
    test_control_flow
    test_blocks_and_bindings
    test_functions
    test_tuples
    test_raii_mem
    test_raii_syntax
)
    add_test(
        NAME layer1_${l1_test}
        COMMAND lang
            ${CMAKE_CURRENT_SOURCE_DIR}/../lib/std/start.lang
            ${CMAKE_CURRENT_SOURCE_DIR}/../lib/std/run.lang
            ${CMAKE_CURRENT_SOURCE_DIR}/../tests/layer1/${l1_test}.lang
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/..
    )
endforeach()
