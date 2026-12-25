add_library(skink-core STATIC
  acp/server.cpp
  acp/clients.cpp
  acp/local_listener.cpp
  acp/items.cpp
  acp/suggestions.cpp
  agent/session.cpp
  agent/turn.cpp
  memory/service.cpp
  memory/turns.cpp
  memory/site_privacy.cpp
  tools/frames.cpp
  tools/lookup.cpp
  tools/passage.cpp
  tools/pages.cpp
  tools/page_actions.cpp
  tools/disclosure.cpp
  tools/bot_check.cpp
  tools/archive.cpp
  storage/store.cpp
  storage/permissions.cpp
  storage/tasks.cpp
  storage/preferences.cpp
  storage/items.cpp
  storage/drafts.cpp
  storage/search.cpp
  storage/suggestions.cpp
  learning/site_guides.cpp
  platform/platform.cpp
  platform/window_door.cpp
  platform/text.cpp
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
# The source holds text in several scripts.
target_compile_options(skink-core PUBLIC
  $<$<AND:$<COMPILE_LANGUAGE:CXX>,$<CXX_COMPILER_ID:MSVC>>:/utf-8>)
target_include_directories(skink-core PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR} ${engine_SOURCE_DIR}/src ${llama_dir}/vendor)
# llama-ext.h lives in llama's private src/, whose unicode.h would shadow common's.
# Reach it through a one-line wrapper instead of adding that directory.
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/skink-llama-ext/llama-ext.h"
  "#include \"${llama_dir}/src/llama-ext.h\"\n")
# Its Unicode tables, under a name that isn't common's either.
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/skink-llama-ext/llama-unicode.h"
  "#include \"${llama_dir}/src/unicode.h\"\n")
target_include_directories(skink-core PRIVATE
  "${CMAKE_CURRENT_BINARY_DIR}/skink-llama-ext")
target_link_libraries(skink-core PUBLIC llama-common PRIVATE
  llama-server-impl llama vendor::hash CURL::libcurl uv_a)
if(APPLE)
  target_link_libraries(skink-core PRIVATE "-framework Security" "-framework CoreFoundation")
endif()
if(WIN32)
  target_link_libraries(skink-core PRIVATE advapi32)
  target_compile_definitions(skink-core PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN)
endif()

if(APPLE)
  # What Skink's app loads to reach an agent that runs as a service.
  add_library(skink-window SHARED platform/window_key.cpp platform/window_door.cpp)
  target_compile_features(skink-window PRIVATE cxx_std_20)
  target_include_directories(skink-window PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  target_link_libraries(skink-window PRIVATE "-framework Security" "-framework CoreFoundation")
  set_target_properties(skink-window PROPERTIES CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
endif()

add_executable(skink-agent main.cpp)
target_link_libraries(skink-agent PRIVATE skink-core CURL::libcurl)
set_target_properties(skink-agent PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
