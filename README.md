# QDCG

Queryable Directed Code Graph: indexes repositories and answers structural code queries for LLM agents.
Repo includes implementation, agent tool interface and skill for syntax and semantic aware codebase understanding.

## Build

### Prerequisites

Required for the C++ build:

- CMake **3.25+**
- Ninja
- A C++23 compiler (GCC 13+, Clang 16+, MSVC 14.52+ recommended)
- Git, for CMake `FetchContent`
- vcpkg, or equivalent system packages for: (windows only)
  - protobuf
  - abseil
  - OpenSSL
  - doctest
- Network access during the first configure, to fetch:
  - nlohmann/json
  - tree-sitter
  - tree-sitter-python
  - Asio
  - doctest

For the Python CLI and integration tests:

- Python 3.13+
- uv

Debug Build:

```bash
cmake -G Ninja -B build
cmake --build build
```

Release build:

```bash
cmake -G Ninja -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

The binaries are written to:

```text
build/bin/qdcg-index
build/bin/qdcg-query
build/bin/qdcg-worker
```

### Run Tests

```bash
# Debug
ctest --test-dir build --output-on-failure
uv run python -m unittest discover -s tests -v

# Release
ctest --test-dir build-release --output-on-failure
uv run python -m unittest discover -s tests -v
```

## Indexing

`qdcg-index` builds and maintains snapshots under `<repo>/.qdcg/`.

```bash
# Full rebuild
./build/bin/qdcg-index build --repo /path/to/repo

# Incremental reindex
./build/bin/qdcg-index reindex --repo /path/to/repo

# Inspect the current snapshot
./build/bin/qdcg-index stats --repo /path/to/repo
```

`--repo` defaults to the current directory.

Build behavior:

- `build` performs a full rebuild and writes a snapshot.
- `reindex` diffs against the current snapshot and reuses unchanged files.
- Both commands update `.qdcg/manifest.json` and retain up to 3 snapshots.
- Snapshots are named from the repository Merkle root.

## Agent CLI

`qdcg` is the Python-facing CLI. It automatically starts a detached `qdcg-worker` for the selected repository and sends queries over authenticated loopback TCP. Workers are persistent for the session and may outlive the CLI command that started them.

```bash
# List available query operations
uv run qdcg --list-queries

# Build or refresh the graph through the worker
uv run qdcg index --repo /path/to/repo

# Run a query through the worker
uv run qdcg query find_def pkg.module.function --repo /path/to/repo -c 2

# Worker lifecycle
uv run qdcg ping --repo /path/to/repo
uv run qdcg status --repo /path/to/repo
uv run qdcg shutdown --repo /path/to/repo
```

The `query` command forwards:

- `qop`: query operation
- `symbol`: symbol or file path
- `context`: snippet context (`-c` / `--context`)

Common worker options:

| Option                | Description                                            |
| --------------------- | ------------------------------------------------------ |
| `--repo PATH`         | Repository root. Defaults to `.`                       |
| `--worker-bin PATH`   | Explicit `qdcg-worker` path; otherwise auto-discovered |
| `--idle-timeout N`    | Worker idle timeout in seconds. Defaults to `300`      |
| `--start-timeout N`   | Seconds to wait for a new worker. Defaults to `5`      |
| `--request-timeout N` | Seconds to wait for a response. Defaults to `30`       |

Worker state lives in `<repo>/.qdcg/`:

```text
worker.json    endpoint: host, port, pid, token, format_version
worker.lock    startup lock
qdcg.log       Python-captured worker stdout/stderr
worker.logs    C++ worker application log
manifest.json  current snapshot and retained snapshots
```

`qdcg-worker` is an internal binary and should normally be started through `qdcg`. It requires `--repo-root` and `--endpoint-file`; `--idle-timeout` is optional.

The CLI currently prints raw pretty JSON. Human/TTY formatting is not implemented yet.

## One-shot querying

`qdcg-query` is a one-shot query binary. It loads the current snapshot from the manifest unless `--snapshot` is provided.

```bash
# List supported query operations
./build/bin/qdcg-query --list-queries
```

```bash
# Find a definition by qualified name, then fall back to fuzzy name matching
./build/bin/qdcg-query \
  --repo /path/to/repo \
  --op find_def \
  --symbol pkg.module.function \
  --context 2

# Find incoming references/calls/imports for a symbol
./build/bin/qdcg-query \
  --repo /path/to/repo \
  --op find_refs \
  --symbol pkg.module.function \
  --context -1

# Traverse outgoing Calls edges
./build/bin/qdcg-query \
  --repo /path/to/repo \
  --op call_graph \
  --symbol pkg.module.function \
  --context 2

# List extracted nodes in a file
./build/bin/qdcg-query \
  --repo /path/to/repo \
  --op file_context \
  --symbol path/to/file.py
```

Options:

| Option            | Description                                                                                                         |
| ----------------- | ------------------------------------------------------------------------------------------------------------------- |
| `--repo PATH`     | Repository root. Defaults to `.`                                                                                    |
| `--snapshot PATH` | Use an explicit snapshot instead of resolving via the manifest                                                      |
| `--op OP`         | `find_def`, `find_refs`, `call_graph`, or `file_context`                                                            |
| `--symbol SYM`    | Symbol name, qualified name, or file path, depending on the operation                                               |
| `--context N`     | Snippet context. `-1` disables snippets, `0` includes only the matching line, positive values add surrounding lines |

`qdcg-query` output is JSON. Every response includes:

```json
{
  "format_version": 1,
  "op": "find_def",
  "status": true,
  "results": []
}
```

## Project layout

```text
cpp/apps/               qdcg-index, qdcg-query, and qdcg-worker entrypoints
cpp/include/core/       public core headers, including IPC
cpp/src/core/           graph, indexer, snapshot, manifest, query engine, and IPC
cpp/src/core/lang/ts/   Tree-sitter and Python extractors
cpp/tests/              doctest test suite
proto/                  snapshot protobuf schema
src/qdcg/               Python `qdcg` CLI and worker IPC client
tests/                  Python worker/IPC integration tests
```

## Similar work

- [Reliable Graph-RAG for Codebases: AST-Derived Graphs vs LLM-Extracted Knowledge Graphs](https://arxiv.org/abs/2601.08773)
- [CodexGraph: Bridging Large Language Models and Code Repositories via Code Graph Databases](https://arxiv.org/abs/2408.03910)
- [RepoGraph: Enhancing AI Software Engineering with Repository-level Code Graph](https://arxiv.org/abs/2410.14684v1)
- [LocAgent: Graph-Guided LLM Agents for Code Localization](https://arxiv.org/abs/2503.09089)

---

Diploma Capstone Project by Samyak Bambole, Saransh Mhadaye, Soham Geedh and Aayush Rane.
