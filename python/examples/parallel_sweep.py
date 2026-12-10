"""Run independent experiments on C++ OpenMP threads; see docs/parallel-sweep.md."""
from __future__ import annotations

import argparse
import importlib
import json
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


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--factory", required=True, help="importable module:function")
    parser.add_argument("--jobs", required=True, type=Path, help="JSON array of factory keyword arguments")
    parser.add_argument("--output", required=True, type=Path, help="new directory; existing paths are refused")
    parser.add_argument("--threads", "--workers", dest="threads", type=int, default=1,
                        help="C++ OpenMP threads (1 runs serially)")
    parser.add_argument("--batch-size", type=int, help="live experiments per batch (default: thread count)")
    args = parser.parse_args(argv)
    batch_size = args.batch_size if args.batch_size is not None else args.threads
    if args.threads < 1 or batch_size < 1:
        parser.error("threads and batch-size must be >= 1")
    try:
        from lobcore import Experiment, openmp_enabled, run_experiments, write_log_file

        configs = json.loads(args.jobs.read_text(encoding="utf-8"))
        if not isinstance(configs, list) or not configs or any(not isinstance(c, dict) for c in configs):
            raise ValueError("jobs must be a non-empty JSON array of objects")
        factory = _factory(args.factory)
        if args.threads > 1 and not openmp_enabled():
            raise RuntimeError("OpenMP is disabled; rebuild with LOBCORE_ENABLE_OPENMP=ON")
        args.output.mkdir(parents=True, exist_ok=False)
        started = time.perf_counter()
        summary = []
        for start in range(0, len(configs), batch_size):
            models = []
            for index in range(start, min(start + batch_size, len(configs))):
                try:
                    experiment = factory(**configs[index])
                    if not isinstance(experiment, Experiment):
                        raise TypeError("factory must return a fresh lobcore.Experiment")
                    models.append(experiment)
                except Exception as exc:
                    raise RuntimeError(f"job {index} failed ({configs[index]!r}): {exc}") from exc
            try:
                results = run_experiments(models, threads=args.threads)
            except Exception as exc:
                raise RuntimeError(f"batch starting at job {start} failed: {exc}") from exc
            for offset, result in enumerate(results):
                index = start + offset
                filename = f"{index:06d}.loblog"
                target = args.output / filename
                temporary = target.with_suffix(".tmp")
                write_log_file(str(temporary), result.meta, result.log)
                temporary.replace(target)
                summary.append({"index": index, "config": configs[index], "log": filename,
                                "state_hash": f"{result.state_hash:016x}", "records": len(result.log)})
            # Bound peak native/log memory by batch size, not total job count.
            del results, models, result, experiment
        temporary = args.output / "summary.tmp"
        temporary.write_text(json.dumps(summary, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
        temporary.replace(args.output / "summary.json")
        print(f"Completed {len(summary)} jobs in {time.perf_counter() - started:.3f}s: {args.output}")
        return 0
    except Exception as exc:
        print(f"Sweep failed: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
