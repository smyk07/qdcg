# `qdcg` CLI Reference

`qdcg` is the user-facing command-line interface. It manages a per-repository background worker and sends structural queries to it.

## Usage

```text
qdcg [--list-queries] [--install-skill [--repo PATH]] <command> [options]
```

Commands:

| Command                | Description                                  |
| ---------------------- | -------------------------------------------- |
| `index`                | Build or refresh the repository graph.       |
| `query <qop> <symbol>` | Run a structural query.                      |
| `ping`                 | Check whether the project worker is running. |
| `status`               | Show worker status and request count.        |
| `shutdown`             | Stop the project worker.                     |
| `--list-queries`       | List available query operations and exit.    |
| `--install-skill`      | Install the bundled skill for a project.     |

`--list-queries` is a top-level option and does not require a command or repository.

## `qdcg index`

Builds or refreshes the graph for a repository.

```bash
qdcg index --repo /path/to/repo
```

The repository root defaults to the current directory. Graph state is stored under `<repo>/.qdcg/`. The command builds/refreshes the snapshot, commits it, and replaces the running worker's in-memory graph. Queries do not rebuild the graph, so rerun `qdcg index` after source changes.

## `qdcg query`

Runs a query operation against a repository.

```bash
qdcg query <qop> <symbol> [--repo PATH] [-c CONTEXT] [--filter EXPR] [--worker-bin PATH]
```

Arguments:

- `qop`: query operation. Run `qdcg --list-queries` to see all operations.
- `symbol`: symbol name, qualified name, file path, or `path:line`, depending on the operation. For `find_most_called`, use `""`, `"*"`, or `"."` for all files, or a file path, module name, or directory path to scope results.
- `-c`, `--context`: snippet context lines for snippet-bearing queries:
  - `-1` disables snippets
  - `0` uses the stored definition/edge snippet (the node's line range, or the edge line)
  - positive values add surrounding lines

  For `call_graph`, `context` sets traversal depth. For `find_dependents` and `impact_analysis`, it sets max dependency depth. For `find_most_called`, it sets the top-N limit (`0` uses the default of `10`; negative values are invalid).
- `--filter EXPR`: filter/select parts of `results` before printing. The outer response envelope (`status`, `error`, `id`, `format_version`) is preserved, and error responses bypass filtering.

Queries read the graph currently loaded by the worker; they do not scan or reindex the repository. If no snapshot exists yet, run `qdcg index --repo PATH` first. The worker loads the latest snapshot during startup, and `qdcg index` updates the loaded graph immediately.

See [Query reference](queries.md) for every operation.

## Output filtering

`--filter` on `qdcg query` applies a small selector to the query's `results` payload before JSON is printed to stdout. Filter expressions support:

- dotted field access: `nodes`, `nodes[].qualified_name`, `edges[].line`
- array traversal with `[]`: `[].qualified_name`
- shorthand object projection: `nodes[].{file,line,name,qualified_name}`, `{nodes,edges}`
- keyed nested projection: `{nodes: nodes[].{id,file,line,depth}, edges: edges[].{src,dst,kind,line}}`
- optional bracketed grouping in keyed values: `{imports: [imports[].{file,import_lines}]}` (equivalent to `{imports: imports[].{file,import_lines}}`)
- top-level array projection: `[].{file,line,qualified_name}`

Examples:

```bash
qdcg query find_symbols '^parse' --filter 'nodes[].{file,line,name,qualified_name}'
qdcg query find_refs pkg.mod.func \
  --filter '[].{file,references: [references[].{line,kind,snippet}]}'
qdcg query find_dependents pkg.mod.func -c 2 \
  --filter '{nodes: nodes[].{id,qualified_name,depth}, edges: edges[].{src,dst,kind,line}}'
qdcg query file_summary src/requests/sessions.py \
  --filter '{file,name,imports: [imports[].{file,import_lines}], symbols: [symbols[].{name,qualified_name,line,end_line}]}'
qdcg query find_def pkg.mod.func --filter '[].{file,line,qualified_name}'
```

Projections keep only the fields listed in the expression; shorthand entries omit fields absent from the object. When filtering `nodes` and `edges` together, keep `id` on `nodes` so edge `src`/`dst` node IDs remain interpretable. Keyed entries evaluate their nested selector against the current object and error if a requested path is missing. Missing path components, invalid filter syntax, or applying `nodes` to a non-object payload print an error and exit nonzero. Filtering happens in the Python CLI; it is not sent to the worker and does not change query/index behavior. With no `--filter`, output is unchanged raw JSON.

## `qdcg --install-skill`

Copies the skill bundled with the installed package to a repository's agent skills directory:

```bash
qdcg --install-skill --repo /path/to/repo
```

Installs to `<repo>/.agents/skills/qdcg/SKILL.md`. The repository defaults to the current directory, and an existing destination file is overwritten.

## Worker lifecycle

```bash
qdcg ping --repo /path/to/repo
qdcg status --repo /path/to/repo
qdcg shutdown --repo /path/to/repo
```

`qdcg` starts a worker automatically when needed. The worker loads the latest snapshot at startup (or starts with an empty graph if none exists), is persistent per repository, may outlive a single CLI invocation, and exits after the configured idle timeout or on `shutdown`. If a new worker fails to become ready within `--start-timeout`, or a request gets no response within `--request-timeout`, `qdcg` stops that worker process and removes its endpoint file so it cannot remain as a stale background process.

## Common options

These options are available on `index`, `query`, `ping`, `status`, and `shutdown`:

| Option                | Description                                          |
| --------------------- | ---------------------------------------------------- |
| `--repo PATH`         | Repository root. Defaults to `.`.                    |
| `--worker-bin PATH`   | Override the internal worker executable path.        |
| `--idle-timeout N`    | Worker idle timeout in seconds. Defaults to `300`.   |
| `--start-timeout N`   | Seconds to wait for a new worker. Defaults to `5.0`. |
| `--request-timeout N` | Seconds to wait for a response. Defaults to `30.0`.  |

## Output

`qdcg` prints compact single-line JSON. Successful responses have `"status": true`; errors have `"status": false` and an `"error"` message. The process exits with a nonzero status on failure.
