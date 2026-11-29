cmake_minimum_required(VERSION 3.19)
project(trace_callgraph LANGUAGES C CXX)

find_package(LLVM 14.0.6 EXACT REQUIRED CONFIG)
find_package(Clang REQUIRED CONFIG)
find_program(CLANG_EXECUTABLE NAMES clang-14 clang
             HINTS "${LLVM_TOOLS_BINARY_DIR}" NO_DEFAULT_PATH REQUIRED)
execute_process(COMMAND "${CLANG_EXECUTABLE}" -print-resource-dir
                OUTPUT_VARIABLE CLANG_RESOURCE_DIR OUTPUT_STRIP_TRAILING_WHITESPACE
                COMMAND_ERROR_IS_FATAL ANY)

add_executable(callgraph-tool
    src/main.cpp
    src/backward_slice.cpp
    src/decompose.cpp
    src/decompose_command.cpp
    src/fragment_ranges.cpp
    src/memory_effects.cpp
    src/source_index.cpp
    src/witness_json.cpp
)
target_compile_features(callgraph-tool PRIVATE cxx_std_17)
target_include_directories(callgraph-tool SYSTEM PRIVATE ${LLVM_INCLUDE_DIRS} ${CLANG_INCLUDE_DIRS})
target_compile_definitions(callgraph-tool PRIVATE CLANG_RESOURCE_DIR="${CLANG_RESOURCE_DIR}")
target_link_libraries(callgraph-tool PRIVATE clang-cpp LLVM)
