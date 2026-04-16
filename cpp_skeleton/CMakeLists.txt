cmake_minimum_required(VERSION 3.20)
project(agent_ffi_cpp_skeleton LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(DEFAULT_AJNA_FFI_ROOT "D:/Ajna/ajna-browser-core/third_party/ajna_ffi")
set(DEFAULT_ESSI_RS_RELEASE_DIR
    "D:/Ajna/blockchain/essi-rs/src/target/x86_64-pc-windows-msvc/release")
set(AJNA_FFI_ROOT "${DEFAULT_AJNA_FFI_ROOT}" CACHE PATH "Path to third_party/ajna_ffi")

set(AJNA_FFI_INCLUDE_DIR "${AJNA_FFI_ROOT}/include")
set(DEFAULT_AJNA_FFI_LIB_DIR "${AJNA_FFI_ROOT}/lib/windows")
set(DEFAULT_AJNA_FFI_IMPORT_LIB "${DEFAULT_AJNA_FFI_LIB_DIR}/agent_ffi.dll.lib")
set(DEFAULT_AJNA_FFI_DLL "${DEFAULT_AJNA_FFI_LIB_DIR}/agent_ffi.dll")

set(ESSI_RS_DLL_IMPORT_LIB "${DEFAULT_ESSI_RS_RELEASE_DIR}/agent_ffi.dll.lib")
set(ESSI_RS_IMPORT_LIB "${DEFAULT_ESSI_RS_RELEASE_DIR}/agent_ffi.lib")
set(ESSI_RS_DLL "${DEFAULT_ESSI_RS_RELEASE_DIR}/agent_ffi.dll")

# Prefer direct essi-rs artifacts when available so new FFI APIs can be tested
# immediately (without first staging into ajna-browser-core).
if(EXISTS "${ESSI_RS_DLL_IMPORT_LIB}")
  set(DEFAULT_AJNA_FFI_IMPORT_LIB "${ESSI_RS_DLL_IMPORT_LIB}")
elseif(EXISTS "${ESSI_RS_IMPORT_LIB}")
  set(DEFAULT_AJNA_FFI_IMPORT_LIB "${ESSI_RS_IMPORT_LIB}")
endif()

if(EXISTS "${ESSI_RS_DLL}")
  set(DEFAULT_AJNA_FFI_DLL "${ESSI_RS_DLL}")
endif()

set(AJNA_FFI_IMPORT_LIB "${DEFAULT_AJNA_FFI_IMPORT_LIB}" CACHE FILEPATH
    "Path to agent_ffi import library (.dll.lib/.lib)")
set(AJNA_FFI_DLL "${DEFAULT_AJNA_FFI_DLL}" CACHE FILEPATH
    "Path to runtime agent_ffi.dll")

if(NOT EXISTS "${AJNA_FFI_INCLUDE_DIR}/agent_ffi.h")
  message(FATAL_ERROR "Missing header: ${AJNA_FFI_INCLUDE_DIR}/agent_ffi.h")
endif()

if(NOT EXISTS "${AJNA_FFI_IMPORT_LIB}")
  message(FATAL_ERROR "Missing import lib: ${AJNA_FFI_IMPORT_LIB}")
endif()

if(NOT EXISTS "${AJNA_FFI_DLL}")
  message(FATAL_ERROR "Missing runtime DLL: ${AJNA_FFI_DLL}")
endif()

message(STATUS "Using agent_ffi include: ${AJNA_FFI_INCLUDE_DIR}")
message(STATUS "Using agent_ffi import lib: ${AJNA_FFI_IMPORT_LIB}")
message(STATUS "Using agent_ffi DLL: ${AJNA_FFI_DLL}")

add_executable(agent_ffi_starter
  src/main.cpp
  src/two_agent_goal_demo.cpp
  src/local_mediator_demo.cpp
)

target_include_directories(agent_ffi_starter PRIVATE
  "${AJNA_FFI_INCLUDE_DIR}"
)

target_link_libraries(agent_ffi_starter PRIVATE
  "${AJNA_FFI_IMPORT_LIB}"
  ws2_32
  userenv
  bcrypt
  winhttp
)

target_compile_definitions(agent_ffi_starter PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)

add_custom_command(TARGET agent_ffi_starter POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
    "${AJNA_FFI_DLL}"
    "$<TARGET_FILE_DIR:agent_ffi_starter>/agent_ffi.dll"
  COMMENT "Copying agent_ffi.dll next to agent_ffi_starter.exe"
)
