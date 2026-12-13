cmake_minimum_required(VERSION 3.25)
set(CMAKE_POLICY_VERSION_MINIMUM 3.5)
project(livenessd VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

include(FetchContent)
include(CTest)
set(FETCHCONTENT_UPDATES_DISCONNECTED ON)

# Reuse compilation results across clean build trees when a compiler cache is
# available. This matters here because gRPC/protobuf are compiled from source.
option(LIVENESS_USE_COMPILER_CACHE "Use ccache/sccache when available" ON)
if(LIVENESS_USE_COMPILER_CACHE AND NOT DEFINED CMAKE_CXX_COMPILER_LAUNCHER)
  find_program(LIVENESS_CCACHE_PROGRAM NAMES ccache sccache)
  if(LIVENESS_CCACHE_PROGRAM)
    set(CMAKE_C_COMPILER_LAUNCHER "${LIVENESS_CCACHE_PROGRAM}" CACHE STRING "" FORCE)
    set(CMAKE_CXX_COMPILER_LAUNCHER "${LIVENESS_CCACHE_PROGRAM}" CACHE STRING "" FORCE)
    message(STATUS "Using compiler cache: ${LIVENESS_CCACHE_PROGRAM}")
  endif()
endif()

find_package(OpenSSL REQUIRED)
find_package(Threads REQUIRED)
find_package(ZLIB REQUIRED)

set(YAML_CPP_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(YAML_CPP_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
set(YAML_BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
FetchContent_Declare(
  yaml-cpp
  GIT_REPOSITORY https://github.com/jbeder/yaml-cpp.git
  GIT_TAG 0.8.0
  GIT_SHALLOW TRUE
)

set(JSON_BuildTests OFF CACHE BOOL "" FORCE)
FetchContent_Declare(
  nlohmann_json
  GIT_REPOSITORY https://github.com/nlohmann/json.git
  GIT_TAG v3.11.3
  GIT_SHALLOW TRUE
)

FetchContent_Declare(
  asio
  GIT_REPOSITORY https://github.com/chriskohlhoff/asio.git
  GIT_TAG asio-1-30-2
  GIT_SHALLOW TRUE
  SOURCE_SUBDIR cmake/no-project.txt
)

set(gRPC_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(gRPC_INSTALL OFF CACHE BOOL "" FORCE)
set(protobuf_INSTALL OFF CACHE BOOL "" FORCE)
set(utf8_range_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
set(ABSL_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
set(gRPC_BUILD_CODEGEN ON CACHE BOOL "" FORCE)
set(gRPC_BUILD_CSHARP_EXT OFF CACHE BOOL "" FORCE)
set(gRPC_BUILD_GRPC_CSHARP_PLUGIN OFF CACHE BOOL "" FORCE)
set(gRPC_BUILD_GRPC_NODE_PLUGIN OFF CACHE BOOL "" FORCE)
set(gRPC_BUILD_GRPC_OBJECTIVE_C_PLUGIN OFF CACHE BOOL "" FORCE)
set(gRPC_BUILD_GRPC_PHP_PLUGIN OFF CACHE BOOL "" FORCE)
set(gRPC_BUILD_GRPC_PYTHON_PLUGIN OFF CACHE BOOL "" FORCE)
set(gRPC_BUILD_GRPC_RUBY_PLUGIN OFF CACHE BOOL "" FORCE)
set(gRPC_SSL_PROVIDER package CACHE STRING "" FORCE)
set(gRPC_PROTOBUF_PROVIDER module CACHE STRING "" FORCE)
set(gRPC_ABSL_PROVIDER module CACHE STRING "" FORCE)
set(gRPC_CARES_PROVIDER module CACHE STRING "" FORCE)
set(gRPC_RE2_PROVIDER module CACHE STRING "" FORCE)
set(RE2_BUILD_TESTING OFF CACHE BOOL "" FORCE)
# Use the system zlib. gRPC's bundled zlib unconditionally registers its own
# example tests, which pollutes this project's ctest suite.
set(gRPC_ZLIB_PROVIDER package CACHE STRING "" FORCE)
set(protobuf_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(protobuf_BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(ABSL_PROPAGATE_CXX_STD ON CACHE BOOL "" FORCE)
FetchContent_Declare(
  grpc
  GIT_REPOSITORY https://github.com/grpc/grpc.git
  GIT_TAG v1.66.2
  GIT_SHALLOW TRUE
  GIT_SUBMODULES_RECURSE TRUE
)

FetchContent_MakeAvailable(yaml-cpp nlohmann_json asio grpc)

add_library(project_warnings INTERFACE)
target_compile_options(project_warnings INTERFACE
  $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wsign-conversion>
)

option(LIVENESS_ENABLE_SANITIZERS "Build with AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
if(LIVENESS_ENABLE_SANITIZERS)
  target_compile_options(project_warnings INTERFACE
    $<$<CXX_COMPILER_ID:GNU,Clang>:-fsanitize=address,undefined;-fno-omit-frame-pointer>
  )
  target_link_options(project_warnings INTERFACE
    $<$<CXX_COMPILER_ID:GNU,Clang>:-fsanitize=address,undefined>
  )
endif()

add_library(asio_headers INTERFACE)
target_include_directories(asio_headers SYSTEM INTERFACE ${asio_SOURCE_DIR}/asio/include)
target_compile_definitions(asio_headers INTERFACE ASIO_STANDALONE ASIO_NO_DEPRECATED)
target_link_libraries(asio_headers INTERFACE Threads::Threads OpenSSL::SSL OpenSSL::Crypto)

set(PROTO_FILE ${CMAKE_CURRENT_SOURCE_DIR}/proto/liveness.proto)
set(GENERATED_DIR ${CMAKE_CURRENT_BINARY_DIR}/generated)
file(MAKE_DIRECTORY ${GENERATED_DIR})
set(PROTO_SOURCES
  ${GENERATED_DIR}/liveness.pb.cc
  ${GENERATED_DIR}/liveness.grpc.pb.cc
)
set(PROTO_HEADERS
  ${GENERATED_DIR}/liveness.pb.h
  ${GENERATED_DIR}/liveness.grpc.pb.h
)
add_custom_command(
  OUTPUT ${PROTO_SOURCES} ${PROTO_HEADERS}
  COMMAND $<TARGET_FILE:protoc>
    --proto_path=${CMAKE_CURRENT_SOURCE_DIR}/proto
    --cpp_out=${GENERATED_DIR}
    --grpc_out=${GENERATED_DIR}
    --plugin=protoc-gen-grpc=$<TARGET_FILE:grpc_cpp_plugin>
    ${PROTO_FILE}
  DEPENDS ${PROTO_FILE} protoc grpc_cpp_plugin
  VERBATIM
)
add_library(liveness_proto STATIC ${PROTO_SOURCES})
target_include_directories(liveness_proto SYSTEM PUBLIC ${GENERATED_DIR})
target_link_libraries(liveness_proto PUBLIC grpc++ protobuf::libprotobuf)

add_library(liveness_common STATIC
  src/common/config.cc
  src/common/crypto.cc
  src/common/http_client.cc
  src/common/model.cc
  src/common/url.cc
  src/common/validation.cc
)
target_include_directories(liveness_common PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(liveness_common
  PUBLIC liveness_proto asio_headers yaml-cpp nlohmann_json::nlohmann_json
  PRIVATE project_warnings
)

add_library(liveness_agent_lib STATIC
  src/agent/agent_client.cc
  src/agent/ping_probe.cc
  src/agent/probe.cc
  src/agent/scheduler.cc
)
target_link_libraries(liveness_agent_lib PUBLIC liveness_common PRIVATE project_warnings)

add_library(liveness_server_lib STATIC
  src/server/auth.cc
  src/server/service.cc
  src/server/state_store.cc
  src/server/webhook.cc
  src/server/webhook_http.cc
)
target_link_libraries(liveness_server_lib PUBLIC liveness_common PRIVATE project_warnings)

add_executable(liveness-agent src/agent/main.cc)
target_link_libraries(liveness-agent PRIVATE liveness_agent_lib project_warnings)

add_executable(livenessd src/server/main.cc)
target_link_libraries(livenessd PRIVATE liveness_server_lib project_warnings)

if(BUILD_TESTING)
  function(add_liveness_test name source)
    add_executable(${name} ${source})
    target_link_libraries(${name} PRIVATE ${ARGN} project_warnings)
    target_include_directories(${name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    add_test(NAME ${name} COMMAND ${name})
  endfunction()

  add_liveness_test(model_test tests/model_test.cc liveness_common)
  add_liveness_test(url_test tests/url_test.cc liveness_common)
  add_liveness_test(config_test tests/config_test.cc liveness_common)
  add_liveness_test(crypto_test tests/crypto_test.cc liveness_common)
  add_liveness_test(state_store_test tests/state_store_test.cc liveness_server_lib)
  add_liveness_test(webhook_test tests/webhook_test.cc liveness_server_lib)
  add_liveness_test(auth_test tests/auth_test.cc liveness_server_lib)
  add_liveness_test(ping_test tests/ping_test.cc liveness_agent_lib)
  add_liveness_test(scheduler_test tests/scheduler_test.cc liveness_agent_lib)

  find_package(Python3 COMPONENTS Interpreter)
  find_program(OPENSSL_EXECUTABLE openssl)
  if(Python3_Interpreter_FOUND AND OPENSSL_EXECUTABLE)
    add_test(NAME integration_test
      COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/integration_test.py
        --server-binary $<TARGET_FILE:livenessd>
        --agent-binary $<TARGET_FILE:liveness-agent>
        --openssl ${OPENSSL_EXECUTABLE}
    )
    set_tests_properties(integration_test PROPERTIES TIMEOUT 60)
    add_test(NAME integration_test_ipv6
      COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/integration_test.py
        --server-binary $<TARGET_FILE:livenessd>
        --agent-binary $<TARGET_FILE:liveness-agent>
        --openssl ${OPENSSL_EXECUTABLE}
    )
    set_tests_properties(integration_test_ipv6 PROPERTIES
      TIMEOUT 60
      SKIP_RETURN_CODE 77
      ENVIRONMENT "LIVENESS_TEST_IPV6=1"
    )
  endif()
endif()

install(TARGETS livenessd liveness-agent RUNTIME DESTINATION bin)
install(FILES configs/server.example.yaml configs/agent.example.yaml
  DESTINATION share/livenessd/examples)
install(FILES deploy/systemd/livenessd.service deploy/systemd/liveness-agent.service
  DESTINATION share/livenessd/systemd)
