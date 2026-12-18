cmake_minimum_required(VERSION 3.24)
project(skink_agent VERSION 0.2.0 LANGUAGES C CXX)
include(FetchContent)
FetchContent_Declare(engine
  URL https://codeload.github.com/mozilla-ai/agent.cpp/tar.gz/581aecbc71aec0efc50feefee70b7daf9535fdbb
  URL_HASH SHA256=14b9105dfccde7d33800313b3f116df677cbc55486c97770bd68cf91f97bd081
  SOURCE_SUBDIR skip)
FetchContent_Declare(llamasrc
  URL https://codeload.github.com/ggml-org/llama.cpp/tar.gz/a7fb71fab83b474a0892b9a05aaa3a8ddca2729b
  URL_HASH SHA256=c12f603cee691d24e2ffdc0eae24ec3950df5623eccaa4c4608cc31ab7b14acf
  SOURCE_SUBDIR skip)
FetchContent_Declare(libuv
  URL https://codeload.github.com/libuv/libuv/tar.gz/refs/tags/v1.51.0
  URL_HASH SHA256=27e55cf7083913bfb6826ca78cde9de7647cded648d35f24163f2d31bb9f51cd)
set(LIBUV_BUILD_SHARED OFF)
FetchContent_MakeAvailable(engine llamasrc libuv)
find_package(CURL REQUIRED)
set(BUILD_SHARED_LIBS OFF)
set(GGML_METAL_EMBED_LIBRARY ON)
set(GGML_NATIVE OFF)
set(LLAMA_BUILD_COMMON ON)
set(LLAMA_BUILD_TOOLS ON)
set(LLAMA_BUILD_SERVER ON)
set(LLAMA_BUILD_UI OFF)
set(LLAMA_USE_PREBUILT_UI OFF)
set(LLAMA_OPENSSL OFF)
set(LLAMA_CURL OFF)
set(LLAMA_BUILD_TESTS OFF)
set(LLAMA_BUILD_EXAMPLES OFF)
# agent.cpp normally disables the server. Build the same pinned llama.cpp
# once, sharing it between the agent loop and its private inference worker.
set(llama_dir ${llamasrc_SOURCE_DIR})
add_subdirectory(${llama_dir} llama EXCLUDE_FROM_ALL)
add_executable(skink-agent main.cpp platform.cpp provider.cpp http.cpp cli.cpp codex.cpp inference.cpp ${engine_SOURCE_DIR}/src/agent.cpp ${engine_SOURCE_DIR}/src/model.cpp)
target_compile_features(skink-agent PRIVATE cxx_std_20)
target_include_directories(skink-agent PRIVATE ${engine_SOURCE_DIR}/src ${llama_dir}/vendor)
target_link_libraries(skink-agent PRIVATE llama-server-impl llama-common llama vendor::hash CURL::libcurl uv_a)
if(WIN32)
  target_link_libraries(skink-agent PRIVATE advapi32)
  target_compile_definitions(skink-agent PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
endif()

# A native executable also exercises Windows argv and stdio without a shell.
add_executable(codex-fixture EXCLUDE_FROM_ALL tests/codex.cpp)
target_compile_features(codex-fixture PRIVATE cxx_std_20)
target_include_directories(codex-fixture PRIVATE ${llama_dir}/vendor)
set_target_properties(codex-fixture PROPERTIES OUTPUT_NAME codex
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/fixture")
