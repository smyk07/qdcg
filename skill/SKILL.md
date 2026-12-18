---
name: qdcg
description: Query Python repositories structurally with the qdcg CLI for definitions, references, call graphs, imports, inheritance, decorators, file outlines, and impact analysis. Use when exploring unfamiliar code or tracing relationships instead of grep or broad file reads.
---

# QDCG Code Graph Queries

Use `qdcg` for structural questions about a Python codebase: where a symbol is defined, who calls or references it, what it calls, imports/inheritance, decorated symbols, file outlines, and change impact. Fall back to grep or direct file reads for literal text, comments, strings, dynamic runtime behavior, or unresolved/external code.

## Prerequisites

- `qdcg` must be available on `PATH` (Python 3.13+ package).
- Run commands from the repository root or pass `--repo PATH`.
- Workspace state is stored under `<repo>/.qdcg/`.

Query immediately; `qdcg` starts a per-project worker and refreshes the graph automatically. Run `qdcg index --repo .` only when results look stale after significant edits. The worker also refreshes on queries, so explicit indexing is a fallback, not a required setup step.

```bash
qdcg --list-queries
```

If queries still behave stale after upgrading/reinstalling `qdcg`, restart the project worker:

```bash
qdcg shutdown --repo .
```

## Command Shape

```bash
qdcg query <qop> <symbol> [--repo PATH] [-c CONTEXT]
```

- Output is JSON. Successful responses have `"status": true` and `"results"`; errors have `"status": false` and `"error"`.
- Qualified names use repo-relative module paths with dots: `src/requests/models.py` → `src.requests.models.Request`.
- File arguments use repo-relative paths such as `src/requests/models.py`.
- `-c` / `--context` meaning depends on the query:
  - Snippet queries (`find_def`, `find_refs`, `symbol_context`, `find_enclosing_symbol`): `-1` disables snippets, `0` returns stored snippet, positive adds surrounding lines.
  - `call_graph`, `find_dependents`: traversal depth (`0` uses default `3`).
  - `find_most_called`: top N (`0` uses default `10`).
  - Ignored by other queries.

## Choose the Query

| Goal                                          | Query                                                   |
| --------------------------------------------- | ------------------------------------------------------- |
| Locate a definition                           | `find_def <qualified-or-symbol>`                        |
| Search symbols by name regex                  | `find_symbols '<regex>'`                                |
| Find symbols by decorator regex               | `find_decorated '<regex>'`                              |
| Outline a file                                | `file_summary <file-or-module>`                         |
| List all nodes in a file                      | `file_context <file>`                                   |
| Find symbol containing file line              | `find_enclosing_symbol <path>:<line>`                   |
| Incoming references/calls/imports/inheritance | `find_refs <symbol>`                                    |
| Direct callers                                | `find_callers <symbol>`                                 |
| Direct callees                                | `find_callees <symbol>`                                 |
| Transitive outgoing calls                     | `call_graph <symbol> -c <depth>`                        |
| Transitive incoming dependents                | `find_dependents <symbol-or-file> -c <depth>`           |
| Files importing a module/file                 | `find_importers <file-or-module>`                       |
| Files imported by a module/file               | `find_imports <file-or-module>`                         |
| Direct superclasses / subclasses              | `find_superclasses <class>` / `find_subclasses <class>` |
| Overload declarations/implementation          | `find_overloads <qualified-name>`                       |
| Ancestor methods overridden                   | `find_overrides <class.method>`                         |
| Most-called symbols                           | `find_most_called <scope-or-""> -c <N>`                 |
| Compact symbol bundle                         | `symbol_context <symbol> -c <context>`                  |

## Examples

### Definitions and discovery

```bash
# Definition with surrounding source context
qdcg query find_def src.requests.models.Request -c 2

# Find candidate symbols by name regex
qdcg query find_symbols '^handle_.*'

# Find FastAPI-style routes by decorator name
qdcg query find_decorated '^app\.(get|post|put|delete)$'

# Resolve an error location to its enclosing symbol
qdcg query find_enclosing_symbol src/requests/models.py:420 -c 2
```

### References, calls, and impact

```bash
# Incoming references, calls, imports, and inheritance edges
qdcg query find_refs src.requests.models.Request

# Direct callers and callees
qdcg query find_callers src.requests.models.Request
qdcg query find_callees src.requests.sessions.Session.request

# Transitive call graph and reverse dependents
qdcg query call_graph src.requests.sessions.Session.request -c 2
qdcg query find_dependents src.requests.models.Request -c 2

# Rank global or scoped call hotspots
qdcg query find_most_called "" -c 10
qdcg query find_most_called ./src/requests -c 10
```

### Files, outlines, and imports

```bash
# Top-level outline of a file or module
qdcg query file_summary src/requests/models.py

# All extracted nodes in a file
qdcg query file_context src/requests/models.py

# Internal imports and importers
qdcg query find_imports src/requests/sessions.py
qdcg query find_importers src/requests/models.py
```

### Inheritance and overloads

```bash
# Direct class hierarchy neighbors
qdcg query find_superclasses src.requests.sessions.Session
qdcg query find_subclasses pkg.module.BaseClass

# Overload declarations/implementation and overridden ancestor methods
qdcg query find_overloads pkg.module.overloaded_function
qdcg query find_overrides pkg.module.Child.method
```

### Context bundle

```bash
# Definitions, references, callers/callees, imports, inheritance, overrides, overloads
qdcg query symbol_context src.requests.sessions.Session -c 0
```

## Recommended Workflow

1. Start from a file/line or symbol name:
   - file/line → `find_enclosing_symbol <path>:<line>`
   - file/name → `file_summary <file>` or `find_symbols '<regex>'`
2. Resolve exact identity with `find_def` or `find_symbols`.
3. Trace relationships with `find_callers` / `find_callees`, then expand with `call_graph` or `find_dependents`.
4. Use `symbol_context` when you need definitions, neighbors, and imports in one response.
5. Keep output focused: prefer `-c -1` for metadata-only snippets, small depth values, and scoped `find_most_called` paths instead of whole-repo scans.

## Limitations and Gotchas

- Python is the supported language for symbols and semantic edges. JavaScript files appear as file nodes only.
- Semantic edges cover resolved repository-internal symbols only; external/stdlib calls and imports are omitted.
- `find_refs` may include structural `contains` edges; filter by `kind` when only semantic references matter.
- `find_most_called` counts static call sites, ignores direct self-recursion, and reports both `call_count` and `caller_count`.
- `find_decorated` matches decorator names without `@`; decorator arguments are preserved in each result's `decorators` array.
- `find_dependents` traverses incoming `Calls`, `References`, `Inherits`, and `Imports`; edge `src` is the dependent and `dst` is the dependency.
- `find_imports` / `find_importers` only include resolved internal files.
- Decorators are syntactic metadata, not proof of runtime behavior; aliases and dynamic expressions may not resolve semantically.
- If a result is empty for a symbol that clearly exists, try the full qualified name with `find_def` or inspect the file with `file_summary`/`file_context` before assuming absence.
