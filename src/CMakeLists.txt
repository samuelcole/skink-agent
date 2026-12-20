add_library(skink-core STATIC
  acp/server.cpp
  agent/session.cpp
  agent/turn.cpp
  memory/service.cpp
  memory/turns.cpp
  tools/pages.cpp
  storage/store.cpp
  storage/permissions.cpp
  platform/platform.cpp
  net/http.cpp
  providers/provider.cpp
  providers/completion.cpp
  providers/local/inference.cpp
  providers/local/local.cpp
  providers/gateway/gateway.cpp
  providers/codex/cli.cpp
  providers/codex/codex.cpp
  ${engine_SOURCE_DIR}/src/agent.cpp
  ${engine_SOURCE_DIR}/src/model.cpp
)
target_compile_features(skink-core PUBLIC cxx_std_20)
target_include_directories(skink-core PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR} ${engine_SOURCE_DIR}/src ${llama_dir}/vendor)
# llama-ext.h is a staging header for llama's own device-memory query API.
# llama's "src" is otherwise private to the llama target itself, and adding
# the whole directory to our own search path would shadow common/unicode.h
# with llama's unrelated, same-named src/unicode.h (store.cpp's <unicode.h>
# is a different file). Generate a one-line wrapper in its own directory
# instead, with an absolute #include that bypasses the search path.
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/skink-llama-ext/llama-ext.h"
  "#include \"${llama_dir}/src/llama-ext.h\"\n")
target_include_directories(skink-core PRIVATE
  "${CMAKE_CURRENT_BINARY_DIR}/skink-llama-ext")
target_link_libraries(skink-core PUBLIC llama-common PRIVATE
  llama-server-impl llama vendor::hash CURL::libcurl uv_a)
if(WIN32)
  target_link_libraries(skink-core PRIVATE advapi32)
  target_compile_definitions(skink-core PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN)
endif()

add_executable(skink-agent main.cpp)
target_link_libraries(skink-agent PRIVATE skink-core CURL::libcurl)
set_target_properties(skink-agent PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
