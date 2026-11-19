cmake_minimum_required(VERSION 3.13)

project(Z3DK)
enable_testing()

if(NOT DEFINED Z3DK_GIT_SHA)
  find_package(Git QUIET)
  if(GIT_FOUND)
    execute_process(
      COMMAND "${GIT_EXECUTABLE}" rev-parse --short HEAD
      WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
      OUTPUT_VARIABLE Z3DK_GIT_SHA
      OUTPUT_STRIP_TRAILING_WHITESPACE
      ERROR_QUIET
    )
  endif()
  if(NOT Z3DK_GIT_SHA)
    set(Z3DK_GIT_SHA "unknown")
  endif()
endif()

# When using Homebrew LLVM/Clang on macOS, link against its libc++ to avoid
# ABI mismatches (e.g. missing std::__1::__hash_memory with system libc++).
if(APPLE AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  get_filename_component(_COMPILER_DIR "${CMAKE_CXX_COMPILER}" DIRECTORY)
  get_filename_component(_LLVM_PREFIX "${_COMPILER_DIR}" DIRECTORY)
  set(_LIBCXX_DIR "${_LLVM_PREFIX}/lib/c++")
  if(EXISTS "${_LIBCXX_DIR}/libc++.dylib")
    string(APPEND CMAKE_EXE_LINKER_FLAGS " -L${_LIBCXX_DIR} -Wl,-rpath,${_LIBCXX_DIR}")
    string(APPEND CMAKE_SHARED_LINKER_FLAGS " -L${_LIBCXX_DIR} -Wl,-rpath,${_LIBCXX_DIR}")
  endif()
endif()

# Global Output Directories
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

add_subdirectory(src)
