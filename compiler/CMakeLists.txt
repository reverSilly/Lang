cmake_minimum_required(VERSION 3.20)
project(LangCompiler LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(FetchContent)

option(LANG_WERROR "Treat compiler warnings as errors on first-party targets" OFF)
option(LANG_ENABLE_SANITIZERS "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)

function(lang_apply_strict_flags target_name)
    target_compile_options(${target_name} PRIVATE -Wall -Wextra)
    if(LANG_WERROR)
        target_compile_options(${target_name} PRIVATE -Werror)
    endif()
    if(LANG_ENABLE_SANITIZERS AND NOT "${target_name}" STREQUAL "embed_stub")
        target_compile_options(${target_name} PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(${target_name} PRIVATE -fsanitize=address,undefined)
    endif()
endfunction()


macro(lang_parse_tri_option var upper_out)
    string(TOUPPER "${${var}}" ${upper_out})
    if(NOT ${upper_out} MATCHES "^(AUTO|ON|OFF)$")
        message(FATAL_ERROR "${var} must be AUTO, ON, or OFF (got '${${var}}')")
    endif()
endmacro()

# Optional LLVM AOT backend (baseline LLVM 18; LLVM's CMake config checks exact major.minor,
# so we omit the version arg and enforce LLVM_VERSION_MAJOR >= 18).
set(LANG_ENABLE_LLVM "AUTO" CACHE STRING "Enable LLVM AOT backend: AUTO, ON, or OFF")
set_property(CACHE LANG_ENABLE_LLVM PROPERTY STRINGS AUTO ON OFF)
lang_parse_tri_option(LANG_ENABLE_LLVM _LANG_LLVM_MODE)

set(LANG_USE_LLVM FALSE)
if(NOT _LANG_LLVM_MODE STREQUAL "OFF")
    find_package(LLVM CONFIG QUIET HINTS
        /usr/lib/llvm-23/cmake /usr/lib/llvm-22/cmake /usr/lib/llvm-21/cmake
        /usr/lib/llvm-20/cmake /usr/lib/llvm-19/cmake /usr/lib/llvm-18/cmake
        /opt/homebrew/opt/llvm/lib/cmake/llvm /usr/local/opt/llvm/lib/cmake/llvm)
    if(LLVM_FOUND AND LLVM_VERSION_MAJOR GREATER_EQUAL 18)
        set(LANG_USE_LLVM TRUE)
    elseif(_LANG_LLVM_MODE STREQUAL "ON")
        message(FATAL_ERROR "LLVM >= 18 is required (found '${LLVM_PACKAGE_VERSION}'). Install llvm-18-dev+ or pass -DLLVM_DIR=...")
    endif()
endif()

if(LANG_USE_LLVM)
    find_program(LANG_CLANGXX_EXECUTABLE
        NAMES "clang++-${LLVM_VERSION_MAJOR}" clang++
        HINTS "${LLVM_TOOLS_BINARY_DIR}" "/usr/lib/llvm-${LLVM_VERSION_MAJOR}/bin")
    if(NOT LANG_CLANGXX_EXECUTABLE)
        if(_LANG_LLVM_MODE STREQUAL "ON")
            message(FATAL_ERROR "clang++-${LLVM_VERSION_MAJOR} not found (required for PureOps bitcode). Install clang-${LLVM_VERSION_MAJOR} or pass -DLANG_CLANGXX_EXECUTABLE=...")
        endif()
        message(STATUS "clang++-${LLVM_VERSION_MAJOR} not found; disabling LLVM AOT backend (AUTO)")
        set(LANG_USE_LLVM FALSE)
    endif()
endif()
message(STATUS "LLVM AOT backend: ${LANG_USE_LLVM} (LANG_ENABLE_LLVM=${LANG_ENABLE_LLVM})")

# Optional Souffle Datalog static analyzer (build-time codegen via `souffle -g`, UPL-1.0)
set(LANG_ENABLE_SOUFFLE "AUTO" CACHE STRING "Enable Souffle static analysis: AUTO, ON, or OFF")
set_property(CACHE LANG_ENABLE_SOUFFLE PROPERTY STRINGS AUTO ON OFF)
lang_parse_tri_option(LANG_ENABLE_SOUFFLE _LANG_SOUFFLE_MODE)

set(LANG_USE_SOUFFLE FALSE)
if(NOT _LANG_SOUFFLE_MODE STREQUAL "OFF")
    find_program(SOUFFLE_EXECUTABLE NAMES souffle)
    find_path(SOUFFLE_INCLUDE_DIR NAMES souffle/SouffleInterface.h)
    if(SOUFFLE_EXECUTABLE AND SOUFFLE_INCLUDE_DIR)
        set(LANG_USE_SOUFFLE TRUE)
    elseif(_LANG_SOUFFLE_MODE STREQUAL "ON")
        message(FATAL_ERROR "Souffle not found (LANG_ENABLE_SOUFFLE=ON). Install Souffle or set -DLANG_ENABLE_SOUFFLE=OFF.")
    endif()
endif()
message(STATUS "Souffle static analysis: ${LANG_USE_SOUFFLE} (LANG_ENABLE_SOUFFLE=${LANG_ENABLE_SOUFFLE})")

# System libffi (MIT License)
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
    message(FATAL_ERROR "libffi not found. Install libffi development headers (e.g. libffi-dev).")
endif()

# cereal (BSD-3-Clause) & Boost.PFR (BSL-1.0), with FetchContent fallback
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
        FetchContent_Declare(cereal GIT_REPOSITORY https://github.com/USCiLab/cereal.git GIT_TAG v1.3.2 GIT_SHALLOW TRUE)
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

find_path(BOOST_PFR_INCLUDE_DIR NAMES boost/pfr.hpp)
if(BOOST_PFR_INCLUDE_DIR)
    add_library(boost_pfr INTERFACE IMPORTED)
    target_include_directories(boost_pfr SYSTEM INTERFACE ${BOOST_PFR_INCLUDE_DIR})
else()
    FetchContent_Declare(boost_pfr GIT_REPOSITORY https://github.com/boostorg/pfr.git GIT_TAG 2.2.0 GIT_SHALLOW TRUE SOURCE_SUBDIR _nonexistent_subdir)
    FetchContent_MakeAvailable(boost_pfr)
    add_library(boost_pfr INTERFACE)
    target_include_directories(boost_pfr SYSTEM INTERFACE ${boost_pfr_SOURCE_DIR}/include)
endif()

# ----------------------------------------------------------------------------
# Module 1: lang_rt_core — unified evaluation substrate (zero eval / AOT / cereal / LLVM)
# ----------------------------------------------------------------------------
add_library(lang_rt_core STATIC
    utility/VirtualStack.cpp
    runtime/PureOps.cpp runtime/FieldMap.cpp runtime/Shape.cpp
    runtime/FrameStack.cpp runtime/Prototype.cpp runtime/ProtoDesc.cpp runtime/FfiDispatch.cpp
    runtime/Runtime.cpp runtime/CliArgs.cpp runtime/AstValueBridge.cpp
)
target_include_directories(lang_rt_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(lang_rt_core PUBLIC PkgConfig::LIBFFI ${CMAKE_DL_LIBS})
lang_apply_strict_flags(lang_rt_core)

# ----------------------------------------------------------------------------
# Module 2: lang_interpreter — Core AST codec + tree-walking Evaluator (zero AotBridge)
# ----------------------------------------------------------------------------
add_library(lang_interpreter STATIC
    ast/AstCodec.cpp
    eval/Evaluator.cpp
)
target_link_libraries(lang_interpreter PUBLIC lang_rt_core)
target_link_libraries(lang_interpreter PRIVATE cereal::cereal boost_pfr)
lang_apply_strict_flags(lang_interpreter)
# GCC disables tail-call optimization for C++20 coroutine symmetric transfer at -O0/-O1
# unless -foptimize-sibling-calls is enabled, which causes stack overflow during Layer 1 bootstrap.
set_source_files_properties(eval/Evaluator.cpp PROPERTIES
    COMPILE_OPTIONS "$<$<CXX_COMPILER_ID:GNU>:-foptimize-sibling-calls>")
# cereal v1.3.2 (cereal/types/memory.hpp) uses std::aligned_storage, deprecated in C++23 by
# libstdc++ 14; Clang still diagnoses -Wdeprecated-declarations on -isystem template instantiations.
# Scope strictly to AstCodec.cpp (the only translation unit including cereal).
set_source_files_properties(ast/AstCodec.cpp PROPERTIES
    COMPILE_OPTIONS "-Wno-deprecated-declarations")

# ----------------------------------------------------------------------------
# Module 3: lang_aot_rt — AOT runtime bridge & entry (zero Evaluator / cereal / LLVM)
# ----------------------------------------------------------------------------
add_library(lang_aot_rt STATIC
    aot/AotBridge.cpp aot/aot_entry.cpp
)
target_link_libraries(lang_aot_rt PUBLIC lang_rt_core)
lang_apply_strict_flags(lang_aot_rt)

add_executable(lang_stub stub_main.cpp)
target_link_libraries(lang_stub PRIVATE lang_interpreter)
lang_apply_strict_flags(lang_stub)
# lang_stub is embedded verbatim into EmbeddedStub.cpp; strip DWARF debug sections
# so RelWithDebInfo/ASan builds stay compact and within VirtualStack's 64 MiB cap.
if(UNIX AND NOT APPLE)
    target_link_options(lang_stub PRIVATE -Wl,--strip-debug)
endif()

add_executable(embed_stub tools/embed_stub.cpp)
lang_apply_strict_flags(embed_stub)

set(EMBEDDED_STUB_CPP "${CMAKE_CURRENT_BINARY_DIR}/generated/EmbeddedStub.cpp")
file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/generated")
add_custom_command(
    OUTPUT "${EMBEDDED_STUB_CPP}"
    COMMAND embed_stub "$<TARGET_FILE:lang_stub>" "${EMBEDDED_STUB_CPP}"
    DEPENDS embed_stub lang_stub
    COMMENT "Embedding lang_stub into EmbeddedStub.cpp"
    VERBATIM)
# Generated byte-array blobs do not benefit from optimization/sanitizers and can OOM cc1plus under ASan.
set_source_files_properties("${EMBEDDED_STUB_CPP}" PROPERTIES
    COMPILE_OPTIONS "-O0;-g0;-fno-sanitize=all")

set(EMBEDDED_PURE_OPS_SOURCES)
if(LANG_USE_LLVM)
    set(PURE_OPS_BC "${CMAKE_CURRENT_BINARY_DIR}/generated/embedded_ops.bc")
    set(EMBEDDED_PURE_OPS_CPP "${CMAKE_CURRENT_BINARY_DIR}/generated/EmbeddedPureOps.cpp")
    add_custom_command(
        OUTPUT "${PURE_OPS_BC}"
        COMMAND "${LANG_CLANGXX_EXECUTABLE}"
            -std=c++20 -O1 -emit-llvm -fno-exceptions -fno-rtti
            -DLANG_PURE_OPS_BITCODE=1
            -c "${CMAKE_CURRENT_SOURCE_DIR}/runtime/PureOps.cpp" -o "${PURE_OPS_BC}"
        DEPENDS
            "${CMAKE_CURRENT_SOURCE_DIR}/runtime/PureOps.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/runtime/PureOps.cpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/runtime/CoreAbi.h"
        COMMENT "Compiling runtime/PureOps.cpp to embedded_ops.bc"
        VERBATIM)
    add_custom_command(
        OUTPUT "${EMBEDDED_PURE_OPS_CPP}"
        COMMAND embed_stub "${PURE_OPS_BC}" "${EMBEDDED_PURE_OPS_CPP}"
            "backend/EmbeddedPureOps.h" "reverSilly::Lang::Backend" "embedded_pure_ops_bc"
        DEPENDS embed_stub "${PURE_OPS_BC}"
        COMMENT "Embedding embedded_ops.bc into EmbeddedPureOps.cpp"
        VERBATIM)
    set_source_files_properties("${EMBEDDED_PURE_OPS_CPP}" PROPERTIES
        COMPILE_OPTIONS "-O0;-g0;-fno-sanitize=all")
    list(APPEND EMBEDDED_PURE_OPS_SOURCES "${EMBEDDED_PURE_OPS_CPP}")
endif()

# ----------------------------------------------------------------------------
# Module 4: lang_compiler — parser + caps + opt + analysis + optional LLVM/Souffle
# ----------------------------------------------------------------------------
add_library(lang_compiler STATIC
    parser/Peg.cpp parser/Layer0.cpp
    caps/Capabilities.cpp caps/CoreCaps.cpp caps/FfiCaps.cpp caps/CompilerCaps.cpp
    ast/AstPrinter.cpp opt/AstInline.cpp opt/PartialEval.cpp opt/AstConstProp.cpp opt/AstConstPropBuiltins.cpp opt/AstConstPropLattice.cpp opt/AstConstPropRewriter.cpp analysis/AstIndex.cpp analysis/StaticAnalysis.cpp
    backend/LlvmBackend.cpp backend/LlvmConstTable.cpp
    backend/LlvmIntrinsics.cpp backend/LlvmStaticFrame.cpp
    "${EMBEDDED_STUB_CPP}" ${EMBEDDED_PURE_OPS_SOURCES}
)
target_link_libraries(lang_compiler PUBLIC lang_interpreter)
lang_apply_strict_flags(lang_compiler)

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
        VERBATIM)
    # Propagate via OBJECT library so ld never drops ProgramFactory's static self-registration.
    # C++17 mode required by Souffle 2.5 headers (CompiledSouffle.h/Brie.h/WriteStream.h).
    add_library(lang_souffle_analysis OBJECT "${SOUFFLE_GEN_CPP}")
    set_target_properties(lang_souffle_analysis PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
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
lang_apply_strict_flags(lang)

add_executable(lang_inspect tools/lang_inspect.cpp)
target_link_libraries(lang_inspect PRIVATE lang_compiler)
lang_apply_strict_flags(lang_inspect)

enable_testing()

function(lang_add_unit_test test_name link_lib)
    add_executable(${test_name} tests/${test_name}.cpp)
    target_link_libraries(${test_name} PRIVATE ${link_lib})
    lang_apply_strict_flags(${test_name})
    target_compile_options(${test_name} PRIVATE -UNDEBUG)
    add_test(NAME ${test_name} COMMAND ${test_name})
endfunction()

lang_add_unit_test(test_virtual_stack lang_rt_core)
lang_add_unit_test(test_ast_codec lang_interpreter)
lang_add_unit_test(test_aot_bridge lang_aot_rt)

foreach(t IN ITEMS test_ast_inline test_ast_const_prop test_ast_printer test_step1 test_step2 test_step3
                   test_capabilities test_ffi test_llvm_backend test_static_analysis)
    lang_add_unit_test(${t} lang_compiler)
endforeach()


add_test(NAME test_layer1_e2e
    COMMAND lang ${CMAKE_CURRENT_SOURCE_DIR}/../lib/std/start.lang ${CMAKE_CURRENT_SOURCE_DIR}/../tests/run_tests.lang
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/..)

find_package(Python3 COMPONENTS Interpreter REQUIRED)

# Layer 1 tests using coroutines (#new/#resume), not yet lowered in LLVM AOT backend.
# They still run Pure Interpreter vs. Opt+Interpreter differential testing.
set(LANG_AOT_UNSUPPORTED_TESTS test_control_flow test_raii_syntax)

file(GLOB LANG_LAYER1_TEST_FILES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/../tests/layer1/*.lang")
list(SORT LANG_LAYER1_TEST_FILES)

foreach(l1_file IN LISTS LANG_LAYER1_TEST_FILES)
    get_filename_component(l1_test "${l1_file}" NAME_WE)
    set(_diff_cmd
        ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/../scripts/run_diff_test.py
        --lang $<TARGET_FILE:lang>
        --test "${l1_file}")
    if(LANG_USE_LLVM AND NOT "${l1_test}" IN_LIST LANG_AOT_UNSUPPORTED_TESTS)
        list(APPEND _diff_cmd
            --aot
            --cxx "${CMAKE_CXX_COMPILER}"
            --aot-rt $<TARGET_FILE:lang_aot_rt>
            --rt-core $<TARGET_FILE:lang_rt_core>)
    endif()
    add_test(NAME diff_layer1_${l1_test}
        COMMAND ${_diff_cmd}
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/..)
endforeach()
