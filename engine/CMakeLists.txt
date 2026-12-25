cmake_minimum_required(VERSION 3.28)
project(laplacedb LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 26)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(LDB_WERROR "Treat warnings as errors" OFF)
set(LDB_SANITIZE "" CACHE STRING "Sanitizer: address (ASan+UBSan), thread, or empty")

add_compile_options(-Wall -Wextra -Wno-missing-field-initializers)  # no -Wpedantic: unsigned __int128 is used on purpose
if(LDB_WERROR)
  add_compile_options(-Werror)
endif()
if(LDB_SANITIZE STREQUAL "address")
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
  # System protobuf/absl are built without ASan; their headers poison containers under __SANITIZE_ADDRESS__.
  add_compile_options(-U__SANITIZE_ADDRESS__)
  add_link_options(-fsanitize=address,undefined)
elseif(LDB_SANITIZE STREQUAL "thread")
  add_compile_options(-fsanitize=thread)
  add_link_options(-fsanitize=thread)
endif()

find_package(PkgConfig REQUIRED)
pkg_check_modules(SODIUM REQUIRED IMPORTED_TARGET libsodium)
pkg_check_modules(LZ4 REQUIRED IMPORTED_TARGET liblz4)
pkg_check_modules(ZSTD REQUIRED IMPORTED_TARGET libzstd)
find_package(nlohmann_json REQUIRED)
find_package(Threads REQUIRED)
find_path(ASIO_INCLUDE_DIR asio.hpp REQUIRED)
pkg_check_modules(PQ REQUIRED IMPORTED_TARGET libpq)  # tests only: real PostgreSQL client

# gRPC / protobuf (EngineAdmin, SPEC §10). Generated code is built without -Werror.
find_package(Protobuf CONFIG REQUIRED)
find_package(gRPC CONFIG REQUIRED)
pkg_check_modules(CURL IMPORTED_TARGET libcurl)  # optional: https:// import sources
set(LDB_PROTO_DIR ${CMAKE_CURRENT_SOURCE_DIR}/proto)
set(LDB_GEN_DIR ${CMAKE_CURRENT_BINARY_DIR}/gen)
file(MAKE_DIRECTORY ${LDB_GEN_DIR})
set(LDB_GEN_SRCS)
foreach(proto engine_admin worker)
  set(_srcs ${LDB_GEN_DIR}/${proto}.pb.cc ${LDB_GEN_DIR}/${proto}.grpc.pb.cc)
  add_custom_command(
    OUTPUT ${_srcs} ${LDB_GEN_DIR}/${proto}.pb.h ${LDB_GEN_DIR}/${proto}.grpc.pb.h
    COMMAND $<TARGET_FILE:protobuf::protoc> --proto_path=${LDB_PROTO_DIR} --cpp_out=${LDB_GEN_DIR}
            --grpc_out=${LDB_GEN_DIR} --plugin=protoc-gen-grpc=$<TARGET_FILE:gRPC::grpc_cpp_plugin>
            ${LDB_PROTO_DIR}/${proto}.proto
    DEPENDS ${LDB_PROTO_DIR}/${proto}.proto
    COMMENT "protoc ${proto}.proto")
  list(APPEND LDB_GEN_SRCS ${_srcs})
endforeach()
add_library(ldb_grpc STATIC ${LDB_GEN_SRCS})
target_include_directories(ldb_grpc PUBLIC ${LDB_GEN_DIR})
# -fno-sanitize=all: generated code misbehaves under ASan/UBSan with the system protobuf (crash in Serialize).
target_compile_options(ldb_grpc PRIVATE -w -fno-sanitize=all)
target_link_libraries(ldb_grpc PUBLIC gRPC::grpc++ protobuf::libprotobuf)

# Core library, everything except main(). Sources are globbed, so a new file needs no edit here.
file(GLOB_RECURSE LDB_CORE_SOURCES CONFIGURE_DEPENDS src/*.cpp)
list(FILTER LDB_CORE_SOURCES EXCLUDE REGEX "src/server/main\.cpp$")
add_library(ldb_core ${LDB_CORE_SOURCES})
target_include_directories(ldb_core PUBLIC src ${ASIO_INCLUDE_DIR})
target_compile_definitions(ldb_core PUBLIC ASIO_STANDALONE ASIO_NO_DEPRECATED)
target_link_libraries(ldb_core PUBLIC PkgConfig::SODIUM PkgConfig::LZ4 PkgConfig::ZSTD nlohmann_json::nlohmann_json Threads::Threads ldb_grpc)
if(CURL_FOUND)
  target_link_libraries(ldb_core PUBLIC PkgConfig::CURL)
  target_compile_definitions(ldb_core PUBLIC LDB_HAVE_CURL=1)
endif()

add_executable(laplaced src/server/main.cpp)
target_link_libraries(laplaced PRIVATE ldb_core)

enable_testing()
find_package(GTest REQUIRED)
file(GLOB_RECURSE LDB_TEST_SOURCES CONFIGURE_DEPENDS tests/*.cpp)
add_executable(ldb_tests ${LDB_TEST_SOURCES})
target_link_libraries(ldb_tests PRIVATE ldb_core GTest::gtest_main PkgConfig::PQ)
include(GoogleTest)
if(LDB_SANITIZE STREQUAL "address")
  # System protobuf is not ASan-annotated; container-overflow reports on its RepeatedField are false positives.
  gtest_discover_tests(ldb_tests PROPERTIES ENVIRONMENT "ASAN_OPTIONS=detect_container_overflow=0")
else()
  gtest_discover_tests(ldb_tests)
endif()
