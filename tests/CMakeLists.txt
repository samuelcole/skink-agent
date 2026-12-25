find_package(Python3 3.12 REQUIRED COMPONENTS Interpreter)
add_executable(codex-fixture fixtures/codex.cpp)
target_compile_features(codex-fixture PRIVATE cxx_std_20)
target_include_directories(codex-fixture PRIVATE ${llama_dir}/vendor)
set_target_properties(codex-fixture PROPERTIES OUTPUT_NAME codex
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/fixture")
add_custom_target(agent-tests DEPENDS codex-fixture)

# A scripted "native" provider, so task-log permission timing (allow, deny,
# cancel) is exact, the same way fixtures/memory.cpp keeps memory timing
# exact: production session/store/MCP/ACP code, a deterministic model.
add_executable(tasks-agent ../src/main.cpp fixtures/tasks.cpp)
target_link_libraries(tasks-agent PRIVATE skink-core CURL::libcurl)
add_dependencies(agent-tests tasks-agent)

add_executable(lookup-agent ../src/main.cpp fixtures/lookup.cpp)
target_link_libraries(lookup-agent PRIVATE skink-core CURL::libcurl)
add_dependencies(agent-tests lookup-agent)
add_test(NAME lookup COMMAND Python3::Interpreter
  "${CMAKE_CURRENT_SOURCE_DIR}/integration/lookup.py" "$<TARGET_FILE:lookup-agent>")
set_tests_properties(lookup PROPERTIES TIMEOUT 300)

add_executable(core-test unit/core.cpp)
target_link_libraries(core-test PRIVATE skink-core)
add_dependencies(agent-tests core-test)
add_test(NAME core COMMAND core-test)

add_executable(passage-test unit/passage.cpp)
target_link_libraries(passage-test PRIVATE skink-core)
add_dependencies(agent-tests passage-test)
add_test(NAME passage COMMAND passage-test)

set(SKINK_TEST_MODEL "" CACHE FILEPATH "GGUF for local inference and lifecycle checks")
function(agent_test name script)
  add_test(NAME ${name} COMMAND Python3::Interpreter
    "${CMAKE_CURRENT_SOURCE_DIR}/integration/${script}.py"
    "$<TARGET_FILE:skink-agent>" ${ARGN})
  set_tests_properties(${name} PROPERTIES TIMEOUT 300)
endfunction()

agent_test(codex isolation)
agent_test(codex-reuse codex_reuse)
agent_test(gateway gateway)
agent_test(turn-failures turn_failures)
agent_test(frames frames)
if(SKINK_TEST_MODEL)
  if(NOT EXISTS "${SKINK_TEST_MODEL}")
    message(FATAL_ERROR "Missing SKINK_TEST_MODEL: ${SKINK_TEST_MODEL}")
  endif()
  agent_test(local compat "${SKINK_TEST_MODEL}")
  agent_test(memory memory "${SKINK_TEST_MODEL}")
  agent_test(controls controls "${SKINK_TEST_MODEL}")
  agent_test(lifecycle lifecycle "${SKINK_TEST_MODEL}")
  agent_test(memory-fit memory_fit "${SKINK_TEST_MODEL}")
  # The shipped model takes minutes on a busy CPU.
  set_tests_properties(memory-fit PROPERTIES TIMEOUT 900)
  agent_test(startup startup "${SKINK_TEST_MODEL}")
  add_test(NAME tasks COMMAND Python3::Interpreter
    "${CMAKE_CURRENT_SOURCE_DIR}/integration/tasks.py"
    "$<TARGET_FILE:tasks-agent>" "${SKINK_TEST_MODEL}")
  set_tests_properties(tasks PROPERTIES TIMEOUT 300)
else()
  message(STATUS "Set SKINK_TEST_MODEL to enable local and lifecycle tests")
endif()

add_test(NAME together COMMAND Python3::Interpreter
  "${CMAKE_CURRENT_SOURCE_DIR}/integration/together.py" "$<TARGET_FILE:skink-agent>"
  "$<TARGET_FILE:tasks-agent>")
set_tests_properties(together PROPERTIES TIMEOUT 300)
if(NOT WIN32)
  add_executable(local-listener-test unit/local_listener.cpp)
  target_link_libraries(local-listener-test PRIVATE skink-core)
  add_dependencies(agent-tests local-listener-test)
  add_test(NAME local-listener COMMAND local-listener-test)
  add_executable(clients-test unit/clients.cpp)
  target_link_libraries(clients-test PRIVATE skink-core)
  add_dependencies(agent-tests clients-test)
  add_test(NAME clients COMMAND clients-test)
  set_tests_properties(clients PROPERTIES TIMEOUT 90)
  if(APPLE)
    add_executable(window-door-test unit/window_door.cpp ../src/platform/window_key.cpp)
    target_link_libraries(window-door-test PRIVATE skink-core)
    add_dependencies(agent-tests window-door-test skink-window)
    add_test(NAME window-door COMMAND window-door-test)
    set_tests_properties(window-door PROPERTIES TIMEOUT 60)
  endif()
  add_test(NAME sharing COMMAND Python3::Interpreter
    "${CMAKE_CURRENT_SOURCE_DIR}/integration/sharing.py" "$<TARGET_FILE:skink-agent>"
    "$<TARGET_FILE:tasks-agent>")
  set_tests_properties(sharing PROPERTIES TIMEOUT 120)
  agent_test(races races "$<TARGET_FILE:tasks-agent>")
  agent_test(service service "$<TARGET_FILE:tasks-agent>")
endif()

add_test(NAME items COMMAND Python3::Interpreter
  "${CMAKE_CURRENT_SOURCE_DIR}/integration/items.py" "$<TARGET_FILE:tasks-agent>"
  "$<TARGET_FILE:skink-agent>")
set_tests_properties(items PROPERTIES TIMEOUT 120)

add_test(NAME drafts COMMAND Python3::Interpreter
  "${CMAKE_CURRENT_SOURCE_DIR}/integration/drafts.py" "$<TARGET_FILE:tasks-agent>"
  "$<TARGET_FILE:skink-agent>")
set_tests_properties(drafts PROPERTIES TIMEOUT 120)

add_test(NAME suggestions COMMAND Python3::Interpreter
  "${CMAKE_CURRENT_SOURCE_DIR}/integration/suggestions.py" "$<TARGET_FILE:tasks-agent>"
  "$<TARGET_FILE:skink-agent>")
set_tests_properties(suggestions PROPERTIES TIMEOUT 120)

add_test(NAME install-agent COMMAND Python3::Interpreter
  "${CMAKE_CURRENT_SOURCE_DIR}/integration/install.py"
  "${CMAKE_COMMAND}" "${CMAKE_BINARY_DIR}")

add_executable(tool-context-test unit/tool_context.cpp)
target_link_libraries(tool-context-test PRIVATE skink-core)
add_dependencies(agent-tests tool-context-test)
add_test(NAME tool-context COMMAND tool-context-test)

# writesCommand() has no header; this links turn.cpp's own anonymous
# namespace straight into the test rather than duplicating its logic.
add_executable(turn-text-test unit/turn_text.cpp)
target_link_libraries(turn-text-test PRIVATE skink-core)
add_dependencies(agent-tests turn-text-test)
add_test(NAME turn-text COMMAND turn-text-test)

add_executable(completion-test unit/completion.cpp)
target_link_libraries(completion-test PRIVATE skink-core)
add_dependencies(agent-tests completion-test)
add_test(NAME completion COMMAND completion-test)

add_executable(memory-agent ../src/main.cpp fixtures/memory.cpp)
target_link_libraries(memory-agent PRIVATE skink-core CURL::libcurl)
add_dependencies(agent-tests memory-agent)
add_test(NAME memory-approval COMMAND Python3::Interpreter
  "${CMAKE_CURRENT_SOURCE_DIR}/integration/memory_approval.py" "$<TARGET_FILE:memory-agent>")
# Every process start and two loopback servers share this integration budget.
set_tests_properties(memory-approval PROPERTIES TIMEOUT 120)
add_test(NAME page-safety COMMAND Python3::Interpreter
  "${CMAKE_CURRENT_SOURCE_DIR}/integration/page_safety.py" "$<TARGET_FILE:memory-agent>")
set_tests_properties(page-safety PROPERTIES TIMEOUT 120)
add_test(NAME acting COMMAND Python3::Interpreter
  "${CMAKE_CURRENT_SOURCE_DIR}/integration/acting.py" "$<TARGET_FILE:memory-agent>")
set_tests_properties(acting PROPERTIES TIMEOUT 120)
if(NOT WIN32)
  add_test(NAME sharing-actions COMMAND Python3::Interpreter
    "${CMAKE_CURRENT_SOURCE_DIR}/integration/sharing_actions.py" "$<TARGET_FILE:memory-agent>")
  set_tests_properties(sharing-actions PROPERTIES TIMEOUT 60)
  add_test(NAME service-actions COMMAND Python3::Interpreter
    "${CMAKE_CURRENT_SOURCE_DIR}/integration/service_actions.py" "$<TARGET_FILE:memory-agent>")
  set_tests_properties(service-actions PROPERTIES TIMEOUT 120)
endif()
add_test(NAME shared-memory COMMAND Python3::Interpreter
  "${CMAKE_CURRENT_SOURCE_DIR}/integration/shared_memory.py"
  "$<TARGET_FILE:skink-agent>" "$<TARGET_FILE:memory-agent>")
set_tests_properties(shared-memory PROPERTIES TIMEOUT 480)
add_executable(memory-service-test unit/memory_service.cpp)
target_link_libraries(memory-service-test PRIVATE skink-core)
add_dependencies(agent-tests memory-service-test)
add_test(NAME memory-sharing COMMAND Python3::Interpreter
  "${CMAKE_CURRENT_SOURCE_DIR}/integration/memory_sharing.py"
  "$<TARGET_FILE:memory-service-test>")
set_tests_properties(memory-sharing PROPERTIES TIMEOUT 120)
add_executable(site-guides-test unit/site_guides.cpp)
target_link_libraries(site-guides-test PRIVATE skink-core)
add_dependencies(agent-tests site-guides-test)
add_test(NAME site-guides COMMAND site-guides-test)

add_test(NAME archive COMMAND Python3::Interpreter
  "${CMAKE_CURRENT_SOURCE_DIR}/integration/archive.py" "$<TARGET_FILE:memory-agent>")
set_tests_properties(archive PROPERTIES TIMEOUT 120)

add_executable(page-safety-test unit/page_safety.cpp)
target_link_libraries(page-safety-test PRIVATE skink-core)
add_dependencies(agent-tests page-safety-test)
add_test(NAME page-safety-rules COMMAND page-safety-test)

add_executable(addresses-test unit/addresses.cpp)
target_link_libraries(addresses-test PRIVATE skink-core)
add_dependencies(agent-tests addresses-test)
add_test(NAME addresses COMMAND addresses-test)
