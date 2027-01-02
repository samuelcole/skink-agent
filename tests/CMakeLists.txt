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
  "${CMAKE_CURRENT_SOURCE_DIR}/integration/lookup.py" "$<TARGET_FILE:lookup-agent>" 1/2)
add_test(NAME lookup-more COMMAND Python3::Interpreter
  "${CMAKE_CURRENT_SOURCE_DIR}/integration/lookup.py" "$<TARGET_FILE:lookup-agent>" 2/2)
set_tests_properties(lookup lookup-more PROPERTIES TIMEOUT 300)
# Everything the AI is sent in each situation, compared with a saved copy.
add_test(NAME instructions COMMAND Python3::Interpreter
  "${CMAKE_CURRENT_SOURCE_DIR}/integration/instructions.py" "$<TARGET_FILE:lookup-agent>")
set_tests_properties(instructions PROPERTIES TIMEOUT 300)

add_executable(core-test unit/core.cpp)
target_link_libraries(core-test PRIVATE skink-core)
add_dependencies(agent-tests core-test)
add_test(NAME core COMMAND core-test)

add_executable(passage-test unit/passage.cpp)
target_link_libraries(passage-test PRIVATE skink-core)
add_dependencies(agent-tests passage-test)
add_test(NAME passage COMMAND passage-test)

set(SKINK_TEST_MODEL "" CACHE FILEPATH "GGUF for local inference and lifecycle checks")
if(SKINK_TEST_MODEL AND NOT EXISTS "${SKINK_TEST_MODEL}")
  message(FATAL_ERROR "Missing SKINK_TEST_MODEL: ${SKINK_TEST_MODEL}")
endif()

function(agent_test name script)
  cmake_parse_arguments(PARSE_ARGV 2 test "MODEL" "TARGET" "")
  if(NOT test_TARGET)
    set(test_TARGET skink-agent)
  endif()
  set(path "${CMAKE_CURRENT_SOURCE_DIR}/integration/${script}.py")
  set(binary "$<TARGET_FILE:${test_TARGET}>")
  if(test_MODEL)
    add_test(NAME ${name} COMMAND Python3::Interpreter "${path}" "${binary}"
      ${test_UNPARSED_ARGUMENTS} "${SKINK_TEST_MODEL}")
    set(model_tests ${model_tests} ${name} PARENT_SCOPE)
  else()
    add_test(NAME ${name} COMMAND Python3::Interpreter "${path}" "${binary}"
      ${test_UNPARSED_ARGUMENTS})
  endif()
  set_tests_properties(${name} PROPERTIES TIMEOUT 300)
endfunction()

agent_test(codex isolation)
agent_test(codex-reuse codex_reuse)
agent_test(gateway gateway)
agent_test(chat-provenance gateway --chat-provenance)
# Exercise the production timeouts once, not on every platform.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  agent_test(gateway-idle gateway --idle)
endif()
agent_test(turn-failures turn_failures)
agent_test(turn-endings turn_endings)
agent_test(frames frames)
agent_test(local compat MODEL)
agent_test(long-task long_task MODEL)
agent_test(memory memory MODEL)
agent_test(controls controls MODEL)
agent_test(lifecycle lifecycle MODEL)
agent_test(memory-fit memory_fit MODEL)
# The shipped model takes minutes on a busy CPU.
set_tests_properties(memory-fit PROPERTIES TIMEOUT 900)
agent_test(startup startup MODEL)
agent_test(tasks tasks MODEL TARGET tasks-agent)

add_test(NAME together COMMAND Python3::Interpreter
  "${CMAKE_CURRENT_SOURCE_DIR}/integration/together.py" "$<TARGET_FILE:skink-agent>"
  "$<TARGET_FILE:tasks-agent>")
set_tests_properties(together PROPERTIES TIMEOUT 900)

add_test(NAME items COMMAND Python3::Interpreter
  "${CMAKE_CURRENT_SOURCE_DIR}/integration/items.py" "$<TARGET_FILE:tasks-agent>"
  "$<TARGET_FILE:skink-agent>")
set_tests_properties(items PROPERTIES TIMEOUT 120)
if(UNIX)
  add_test(NAME list-lock COMMAND Python3::Interpreter
    "${CMAKE_CURRENT_SOURCE_DIR}/integration/list_lock.py" "$<TARGET_FILE:tasks-agent>")
  set_tests_properties(list-lock PROPERTIES TIMEOUT 60)
endif()

add_test(NAME drafts COMMAND Python3::Interpreter
  "${CMAKE_CURRENT_SOURCE_DIR}/integration/drafts.py" "$<TARGET_FILE:tasks-agent>"
  "$<TARGET_FILE:skink-agent>")
set_tests_properties(drafts PROPERTIES TIMEOUT 120)

add_test(NAME suggestions COMMAND Python3::Interpreter
  "${CMAKE_CURRENT_SOURCE_DIR}/integration/suggestions.py" "$<TARGET_FILE:tasks-agent>"
  "$<TARGET_FILE:skink-agent>")
set_tests_properties(suggestions PROPERTIES TIMEOUT 120)

add_test(NAME terminal-example COMMAND Python3::Interpreter
  "${CMAKE_CURRENT_SOURCE_DIR}/integration/terminal_example.py" "$<TARGET_FILE:tasks-agent>"
  "$<TARGET_FILE:skink-agent>")
set_tests_properties(terminal-example PROPERTIES TIMEOUT 120)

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

# Opt-in local-model observer; not installed or part of the shipped agent.
add_executable(eval-agent EXCLUDE_FROM_ALL ../src/main.cpp fixtures/eval.cpp)
target_link_libraries(eval-agent PRIVATE skink-core CURL::libcurl)
add_dependencies(agent-tests eval-agent)
add_test(NAME eval-scoring COMMAND Python3::Interpreter
  "${CMAKE_CURRENT_SOURCE_DIR}/eval/test_summary.py")
set_tests_properties(eval-scoring PROPERTIES TIMEOUT 30)

add_executable(memory-agent ../src/main.cpp fixtures/memory.cpp)
target_link_libraries(memory-agent PRIVATE skink-core CURL::libcurl)
add_dependencies(agent-tests memory-agent)
add_test(NAME memory-approval COMMAND Python3::Interpreter
  "${CMAKE_CURRENT_SOURCE_DIR}/integration/memory_approval.py" "$<TARGET_FILE:memory-agent>")
# Every process start and two loopback servers share this integration budget.
set_tests_properties(memory-approval PROPERTIES TIMEOUT 120)
add_test(NAME memory-queue COMMAND Python3::Interpreter
  "${CMAKE_CURRENT_SOURCE_DIR}/integration/memory_queue.py" "$<TARGET_FILE:memory-agent>")
set_tests_properties(memory-queue PROPERTIES TIMEOUT 120)
add_test(NAME memory-wire COMMAND Python3::Interpreter
  "${CMAKE_CURRENT_SOURCE_DIR}/integration/memory_wire.py"
  "$<TARGET_FILE:skink-agent>" "$<TARGET_FILE:memory-agent>")
set_tests_properties(memory-wire PROPERTIES TIMEOUT 300)
add_test(NAME page-safety COMMAND Python3::Interpreter
  "${CMAKE_CURRENT_SOURCE_DIR}/integration/page_safety.py" "$<TARGET_FILE:memory-agent>"
  "$<TARGET_FILE:skink-agent>")
set_tests_properties(page-safety PROPERTIES TIMEOUT 120)
add_test(NAME acting COMMAND Python3::Interpreter
  "${CMAKE_CURRENT_SOURCE_DIR}/integration/acting.py" "$<TARGET_FILE:memory-agent>")
# Each check has its own, shorter limit in acting.py, which names one that hangs.
set_tests_properties(acting PROPERTIES TIMEOUT 300)
add_test(NAME closing COMMAND Python3::Interpreter
  "${CMAKE_CURRENT_SOURCE_DIR}/integration/acting.py" "$<TARGET_FILE:memory-agent>" closing)
set_tests_properties(closing PROPERTIES TIMEOUT 300)
add_test(NAME press-policy COMMAND Python3::Interpreter
  "${CMAKE_CURRENT_SOURCE_DIR}/integration/press_policy.py" "$<TARGET_FILE:memory-agent>")
set_tests_properties(press-policy PROPERTIES TIMEOUT 600)
add_test(NAME shared-memory COMMAND Python3::Interpreter
  "${CMAKE_CURRENT_SOURCE_DIR}/integration/shared_memory.py"
  "$<TARGET_FILE:skink-agent>" "$<TARGET_FILE:memory-agent>")
set_tests_properties(shared-memory PROPERTIES TIMEOUT 480)
add_test(NAME late-memory COMMAND Python3::Interpreter
  "${CMAKE_CURRENT_SOURCE_DIR}/integration/late_memory.py" "$<TARGET_FILE:skink-agent>")
set_tests_properties(late-memory PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77)
add_test(NAME closed-memory COMMAND Python3::Interpreter
  "${CMAKE_CURRENT_SOURCE_DIR}/integration/closed_memory.py" "$<TARGET_FILE:skink-agent>")
set_tests_properties(closed-memory PROPERTIES TIMEOUT 1500 SKIP_RETURN_CODE 77)
add_executable(memory-service-test unit/memory_service.cpp)
target_link_libraries(memory-service-test PRIVATE skink-core)
add_dependencies(agent-tests memory-service-test)
add_test(NAME memory-sharing COMMAND Python3::Interpreter
  "${CMAKE_CURRENT_SOURCE_DIR}/integration/memory_sharing.py"
  "$<TARGET_FILE:memory-service-test>")
set_tests_properties(memory-sharing PROPERTIES TIMEOUT 120)
add_test(NAME retry-memory COMMAND Python3::Interpreter
  "${CMAKE_CURRENT_SOURCE_DIR}/integration/retry_memory.py" "$<TARGET_FILE:skink-agent>")
set_tests_properties(retry-memory PROPERTIES TIMEOUT 300 SKIP_RETURN_CODE 77)
add_executable(site-guides-test unit/site_guides.cpp)
target_link_libraries(site-guides-test PRIVATE skink-core)
add_dependencies(agent-tests site-guides-test)
add_test(NAME site-guides COMMAND site-guides-test)

add_executable(site-steps-test unit/site_steps.cpp)
target_link_libraries(site-steps-test PRIVATE skink-core)
add_dependencies(agent-tests site-steps-test)
add_test(NAME site-steps COMMAND site-steps-test)

add_executable(site-text-test unit/site_text.cpp)
target_link_libraries(site-text-test PRIVATE skink-core)
add_dependencies(agent-tests site-text-test)
add_test(NAME site-text COMMAND site-text-test)

add_executable(site-tools-test unit/site_tools.cpp)
target_link_libraries(site-tools-test PRIVATE skink-core)
add_dependencies(agent-tests site-tools-test)
add_test(NAME site-tools COMMAND site-tools-test)

add_executable(workflows-test unit/workflows.cpp)
target_link_libraries(workflows-test PRIVATE skink-core)
add_dependencies(agent-tests workflows-test)
add_test(NAME workflows COMMAND workflows-test)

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

# CTest prints "100% tests passed" even when it lists disabled tests below.
# Follow that list with a reminder, and retire it on reconfigure with a model.
set(custom "${CMAKE_BINARY_DIR}/CTestCustom.cmake")
set(marker "# Generated by Skink for tests without SKINK_TEST_MODEL")
if(EXISTS "${custom}")
  file(STRINGS "${custom}" header LIMIT_COUNT 1)
  if(NOT header STREQUAL marker)
    message(WARNING "Leaving existing ${custom} alone; no Skink test footer")
    unset(custom)
  endif()
endif()
if(NOT SKINK_TEST_MODEL)
  set_tests_properties(${model_tests} PROPERTIES DISABLED TRUE)
  list(LENGTH model_tests count)
  list(JOIN model_tests ", " names)
  message(WARNING "SKINK_TEST_MODEL isn't set, so these tests won't run: ${names}")
  if(custom)
    file(WRITE "${custom}" "${marker}\nset(CTEST_CUSTOM_POST_TEST
  [[\"${CMAKE_COMMAND}\" -E echo \"Not the full suite: SKINK_TEST_MODEL isn't set, so ${count} tests can't run.\"]])\n")
  endif()
elseif(custom)
  file(REMOVE "${custom}")
endif()
