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
set(LIBUV_BUILD_SHARED OFF CACHE BOOL "Build shared libuv")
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
# Share one llama.cpp build between agent.cpp and the in-process chat route.
set(llama_dir ${llamasrc_SOURCE_DIR})
add_subdirectory(${llama_dir} llama EXCLUDE_FROM_ALL)
