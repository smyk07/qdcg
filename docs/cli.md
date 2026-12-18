# `qdcg` CLI Reference

`qdcg` is the user-facing command-line interface. It manages a per-repository background worker and sends structural queries to it.

## Usage

```text
qdcg [--list-queries] <command> [options]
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
qdcg query <qop> <symbol> [--repo PATH] [-c CONTEXT] [--worker-bin PATH]
```

Arguments:

- `qop`: query operation. Run `qdcg --list-queries` to see all operations.
- `symbol`: symbol name, qualified name, file path, or `path:line`, depending on the operation. For `find_most_called`, use `""`, `"*"`, or `"."` for all files, or a file path, module name, or directory path to scope results.
- `-c`, `--context`: snippet context lines for snippet-bearing queries:
  - `-1` disables snippets
  - `0` returns only the matching line
  - positive values add surrounding lines

  For `call_graph`, `context` sets traversal depth. For `find_most_called`, it sets the top-N limit (`0` uses the default of `10`; negative values are invalid).

Queries read the graph currently loaded by the worker; they do not scan or reindex the repository. If no snapshot exists yet, run `qdcg index --repo PATH` first. The worker loads the latest snapshot during startup, and `qdcg index` updates the loaded graph immediately.

See [Query reference](queries.md) for every operation.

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

`qdcg` starts a worker automatically when needed. The worker loads the latest snapshot at startup (or starts with an empty graph if none exists), is persistent per repository, may outlive a single CLI invocation, and exits after the configured idle timeout or on `shutdown`.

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

`qdcg` currently prints pretty-printed JSON. Successful responses have `"status": true`; errors have `"status": false` and an `"error"` message. The process exits with a nonzero status on failure.
