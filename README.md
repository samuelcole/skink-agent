# Skink agent

Skink agent runs a local GGUF model or connects to Codex or a Chat Completions gateway. Clients use the Agent Client Protocol (ACP) over standard input and output to send messages, manage tasks and resume conversations.

The [terminal client](examples/terminal/README.md) shows how to build a to-do list and chat using only Python’s standard library. The agent keeps the tasks and messages, so you can switch clients without starting over.

## Build

Build on Apple silicon for macOS or x86-64 for Linux and Windows. You’ll need CMake 3.24+, Ninja, a C++20 compiler and libcurl with TLS support. The first configure downloads checksum-pinned sources for [agent.cpp PR 30](https://github.com/mozilla-ai/agent.cpp/pull/30), its llama.cpp revision and libuv. Python 3.12 is used for the tests.

- **macOS** — Install the Xcode command line tools and Ninja. Use the `metal` preset for Apple silicon acceleration or `cpu` to match CI.
- **Linux** — On Ubuntu 24.04 install `build-essential cmake ninja-build libcurl4-openssl-dev`. The Linux launcher uses glibc 2.34 or newer.
- **Windows** — In an x64 Visual Studio developer shell, install Ninja and run `vcpkg install curl:x64-windows`. Set `CMAKE_TOOLCHAIN_FILE` to the absolute path of `scripts/buildsystems/vcpkg.cmake` under that vcpkg installation before configuring. Keep the runtime DLLs next to `skink-agent.exe`.

From the repository root, activate a Python 3.12 environment. Set `MODEL` to the absolute path of a tool-capable GGUF and `STORE` to a private chat directory. On Windows also install `pywin32==311`. These commands use a POSIX shell.

```sh
python -m pip install psutil==7.0.0
cmake --preset cpu -DSKINK_TEST_MODEL="$MODEL"
cmake --build --preset cpu --parallel 4
ctest --preset cpu
cmake --install build/cpu --component Agent --prefix stage
./stage/bin/skink-agent acp "$MODEL" "$STORE"
```

Use `metal` in place of `cpu` throughout for accelerated builds. Reuse the same build directory for incremental builds. The Agent component stages the executable and Windows runtime DLLs under `bin/`. To build just the agent without Python, configure with `-DBUILD_TESTING=OFF` and run `cmake --build build/cpu --target skink-agent`.

`skink-agent acp` waits for JSON-RPC messages, not typed questions. To chat interactively, [run the terminal client](examples/terminal/README.md#run-it). Use a private `STORE`: the agent saves chat history there in plain text.

## Documentation

| Start here | What it covers |
| --- | --- |
| [Local models](docs/local-model.md) | Model loading, RAM limits and idle unloading |
| [Providers](docs/providers.md) | Codex, gateways, long conversations and adding a provider |
| [Development and testing](docs/testing.md) | Source layout, test fixtures and CI coverage |

### Building a client

- [ACP transport](docs/protocol.md): startup, streaming, session replay, requests for the person to take over and browser controls.
- [Tasks and drafts](docs/tasks.md): list, update, archive and search tasks, save drafts and handle suggestions.
- [Task records](docs/task-records.md): what the agent logs and how it recovers interrupted turns.
- [Preferences and file storage](docs/storage.md): revisions, concurrent edits and safe writes.

### Pages and memory

- [Looking things up](docs/lookup.md): search, page reading and what happens when the person takes over.
- [Page permissions and approvals](docs/permissions.md): site grants, clicking, typing and disclosure rules.
- [Site guides](docs/site-guides.md): experimental support for a site’s own search.
- [Memory](docs/memory.md): service startup, recall, saving and disclosure.

## License

[Apache License 2.0](LICENSE). Dependencies fetched by the build keep their own licenses.
