import argparse
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

from .filtering import FilterError, apply_filter
from .ipc import IPC


def default_worker_path() -> Path:
    configured = os.environ.get("QDCG_WORKER")
    if configured:
        return Path(configured)

    name = "qdcg-worker.exe" if os.name == "nt" else "qdcg-worker"

    bundled = Path(__file__).resolve().parent / "bin" / name
    if bundled.exists():
        return bundled

    found = shutil.which(name)
    if found:
        return Path(found)

    repo_root = Path(__file__).resolve().parents[2]
    dev = repo_root / "build" / "bin" / name
    if dev.exists():
        return dev

    raise FileNotFoundError(
        f"qdcg-worker not found. Looked in:\n"
        f"  {bundled}  (wheel)\n"
        f"  PATH        (system install)\n"
        f"  {dev}  (dev build)\n"
        f"Build the C++ side with `cmake -G Ninja -B cpp/build && "
        f"cmake --build cpp/build`, or set QDCG_WORKER to an explicit path."
    )


def default_query_path() -> Path:
    configured = os.environ.get("QDCG_QUERY")
    if configured:
        return Path(configured)

    name = "qdcg-query.exe" if os.name == "nt" else "qdcg-query"

    bundled = Path(__file__).resolve().parent / "bin" / name
    if bundled.exists():
        return bundled

    found = shutil.which(name)
    if found:
        return Path(found)

    root = Path(__file__).resolve().parents[2]
    return root / "build" / "bin" / name


def add_worker_options(parser: argparse.ArgumentParser) -> None:
    parser.add_argument(
        "--repo",
        type=Path,
        default=Path("."),
        help="project root; worker files live in <repo>/.qdcg (default: .)",
    )

    parser.add_argument(
        "--worker-bin",
        type=Path,
        default=None,
        help="path to qdcg-worker",
    )

    parser.add_argument(
        "--idle-timeout",
        type=int,
        default=300,
        help="worker idle timeout in seconds (default: 300)",
    )

    parser.add_argument(
        "--start-timeout",
        type=float,
        default=5.0,
        help="seconds to wait for a new worker (default: 5.0)",
    )

    parser.add_argument(
        "--request-timeout",
        type=float,
        default=30.0,
        help="seconds to wait for a response (default: 30.0)",
    )


def run_list_queries() -> int:
    query_bin = default_query_path()

    if not query_bin.exists():
        print(
            f"qdcg: query binary not found: {query_bin}\n"
            "Build it with: cmake --build build --target qdcg-query",
            file=sys.stderr,
        )
        return 1

    try:
        result = subprocess.run(
            [str(query_bin), "--list-queries"],
            capture_output=True,
            text=True,
            timeout=10,
        )
    except OSError as exc:
        print(f"qdcg: {exc}", file=sys.stderr)
        return 1

    if result.returncode != 0:
        print(result.stderr or "qdcg: could not list queries", file=sys.stderr)
        return result.returncode

    print(result.stdout, end="")
    return 0


def run_worker_op(args: argparse.Namespace) -> int:
    worker_bin = args.worker_bin
    if worker_bin is None:
        worker_bin = default_worker_path()

    ipc = IPC(
        worker_bin=worker_bin,
        project_dir=args.repo,
        idle_timeout=args.idle_timeout,
        start_timeout=args.start_timeout,
        request_timeout=args.request_timeout,
    )

    params = {}
    if args.command == "query":
        params = {
            "qop": args.qop,
            "symbol": args.symbol,
            "context": args.context,
        }

    try:
        response = ipc.request(args.command, **params)
    except Exception as exc:  # noqa: BLE001 - CLI prints a single error
        print(f"qdcg: {exc}", file=sys.stderr)
        return 1

    if args.command == "query" and getattr(args, "filter_expr", None):
        try:
            response = apply_filter(response, args.filter_expr)
        except FilterError as exc:
            print(f"qdcg: invalid filter: {exc}", file=sys.stderr)
            return 1

    # simple json dump for now
    print(json.dumps(response, indent=2))

    return 0 if response.get("status") else 1


def skill_source_path() -> Path:
    bundled = Path(__file__).resolve().parent / "skill" / "SKILL.md"
    if bundled.is_file():
        return bundled

    repo_root = Path(__file__).resolve().parents[2]
    dev = repo_root / "skill" / "SKILL.md"
    if dev.is_file():
        return dev

    return bundled


def install_skill(repo: Path) -> int:
    source = skill_source_path()

    if not source.is_file():
        print(f"qdcg: bundled skill not found: {source}", file=sys.stderr)
        return 1

    destination = repo / ".agents" / "skills" / "qdcg" / "SKILL.md"

    try:
        destination.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(source, destination)
    except OSError as exc:
        print(f"qdcg: could not install skill: {exc}", file=sys.stderr)
        return 1

    print(f"qdcg: installed skill at {destination}")
    return 0


def main(argv: list[str] | None = None) -> int:
    if argv is None:
        argv = sys.argv[1:]

    parser = argparse.ArgumentParser(
        prog="qdcg",
        description="Queryable Directed Code Graph: Interface for Agents and Users",
    )

    parser.add_argument(
        "--list-queries",
        action="store_true",
        help="list available query operations and exit",
    )

    parser.add_argument(
        "--install-skill",
        action="store_true",
        help="copy the bundled qdcg skill to <repo>/.agents/skills/qdcg/SKILL.md and exit",
    )

    parser.add_argument(
        "--repo",
        dest="skill_repo",
        type=Path,
        metavar="PATH",
        default=Path("."),
        help="repository root for --install-skill (default: .)",
    )

    subparsers = parser.add_subparsers(dest="command")

    # index sub-command
    index_parser = subparsers.add_parser(
        "index",
        help="build or refresh the repository index",
        description="Build or update QDCG snapshots for a repository.",
    )
    add_worker_options(index_parser)
    index_parser.set_defaults(func=run_worker_op)

    # query sub-command
    query_parser = subparsers.add_parser(
        "query",
        help="run a structural code query",
        description="Query definitions, references, calls, imports, or file context.",
    )

    query_parser.add_argument(
        "qop",
        type=str,
        help=f"query operation: run {parser.prog} --list-queries to learn more.",
    )

    query_parser.add_argument(
        "symbol",
        type=str,
        help="symbol name, qualified name, file path, path:line, or file/module/directory scope for find_most_called",
    )

    query_parser.add_argument(
        "-c",
        "--context",
        type=int,
        default=0,
        help="snippet lines (-1 disables, 0 matching line, >0 adds context), call_graph depth, or find_most_called top N",
    )

    query_parser.add_argument(
        "--filter",
        dest="filter_expr",
        metavar="EXPR",
        help="filter results before printing, e.g. 'nodes[].{file,line,qualified_name}', 'edges[]', or '{nodes,edges}'",
    )

    add_worker_options(query_parser)
    query_parser.set_defaults(func=run_worker_op)

    # worker related sub-commands
    worker_ping_parser = subparsers.add_parser(
        "ping",
        help="check whether the project worker is running",
        description="Send a ping to the project worker.",
    )
    add_worker_options(worker_ping_parser)
    worker_ping_parser.set_defaults(func=run_worker_op)

    worker_status_parser = subparsers.add_parser(
        "status",
        help="show worker status",
        description="Show the worker request count and format version.",
    )
    add_worker_options(worker_status_parser)
    worker_status_parser.set_defaults(func=run_worker_op)

    worker_shutdown_parser = subparsers.add_parser(
        "shutdown",
        help="stop the project worker",
        description="Stop the worker and remove its endpoint file.",
    )
    add_worker_options(worker_shutdown_parser)
    worker_shutdown_parser.set_defaults(func=run_worker_op)

    args = parser.parse_args(argv)

    if args.list_queries:
        return run_list_queries()

    if args.install_skill:
        return install_skill(args.skill_repo)

    if args.command is None:
        parser.error("the following arguments are required: command")

    return args.func(args)


if __name__ == "__main__":
    raise SystemExit(main())
