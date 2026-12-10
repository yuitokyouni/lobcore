"""Run independent Experiment factories on CPU processes; see docs/parallel-sweep.md."""
from __future__ import annotations

import argparse
from concurrent.futures import ProcessPoolExecutor
import importlib
import json
import multiprocessing
from pathlib import Path
import sys
import time


def _factory(spec):
    module, separator, name = spec.partition(":")
    if not separator or not module or not name:
        raise ValueError("factory must be an importable module:function")
    factory = getattr(importlib.import_module(module), name)
    if not callable(factory):
        raise TypeError("factory must be callable")
    return factory


def _run_job(task):
    index, config, factory_spec, output = task
    try:
        from lobcore import Experiment, write_log_file

        # Construct inside the worker on every call. Never pickle a live kernel,
        # callback, RNG or previously run Experiment into another process.
        experiment = _factory(factory_spec)(**config)
        if not isinstance(experiment, Experiment):
            raise TypeError("factory must return a fresh lobcore.Experiment")
        result = experiment.run()
        filename = f"{index:06d}.loblog"
        target = Path(output) / filename
        temporary = target.with_suffix(".tmp")
        write_log_file(str(temporary), result.meta, result.log)
        temporary.replace(target)
        # Large logs stay on disk rather than being copied through the pool.
        return {"index": index, "config": config, "log": filename,
                "state_hash": f"{result.state_hash:016x}", "records": len(result.log)}
    except Exception as exc:
        raise RuntimeError(f"job {index} failed ({config!r}): {exc}") from exc


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--factory", required=True, help="importable module:function")
    parser.add_argument("--jobs", required=True, type=Path, help="JSON array of factory keyword arguments")
    parser.add_argument("--output", required=True, type=Path, help="new directory; existing paths are refused")
    parser.add_argument("--workers", type=int, default=1, help="CPU processes (1 runs serially)")
    args = parser.parse_args(argv)
    if args.workers < 1:
        parser.error("workers must be >= 1")
    try:
        configs = json.loads(args.jobs.read_text(encoding="utf-8"))
        if not isinstance(configs, list) or not configs or any(not isinstance(c, dict) for c in configs):
            raise ValueError("jobs must be a non-empty JSON array of objects")
        _factory(args.factory)  # Fail on a bad import before creating any output.
        args.output.mkdir(parents=True, exist_ok=False)
        tasks = [(i, c, args.factory, str(args.output.resolve())) for i, c in enumerate(configs)]
        started = time.perf_counter()
        if args.workers == 1:
            results = list(map(_run_job, tasks))
        else:
            # Explicit spawn works on Linux/macOS/Windows and avoids inheriting
            # native-library or Python callback state via fork.
            with ProcessPoolExecutor(max_workers=min(args.workers, len(tasks)),
                                     mp_context=multiprocessing.get_context("spawn")) as pool:
                results = list(pool.map(_run_job, tasks, chunksize=1))
        # map preserves input order regardless of completion order. Publish a
        # success manifest only when every job completed and wrote its log.
        temporary = args.output / "summary.tmp"
        temporary.write_text(json.dumps(results, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
        temporary.replace(args.output / "summary.json")
        print(f"Completed {len(results)} jobs in {time.perf_counter() - started:.3f}s: {args.output}")
        return 0
    except Exception as exc:
        print(f"Sweep failed: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
