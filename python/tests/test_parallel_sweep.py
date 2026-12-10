"""Exercise the example CLI in fresh interpreters, including the OpenMP backend."""
from __future__ import annotations

import json
import os
from pathlib import Path
import subprocess
import sys

import pytest

from lobcore import openmp_enabled, read_log_file


EXAMPLES = Path(__file__).resolve().parents[1] / "examples"
RUNNER = EXAMPLES / "parallel_sweep.py"


def run_sweep(tmp_path, jobs, *, workers=2, factory="sweep_model:make_experiment",
              output_name="results", extra_path=None):
    if workers > 1 and not openmp_enabled():
        pytest.skip("OpenMP build required")
    source = tmp_path / f"{output_name}.json"
    source.write_text(json.dumps(jobs), encoding="utf-8")
    output = tmp_path / output_name
    env = os.environ.copy()
    env["PYTHONPATH"] = os.pathsep.join(
        [str(EXAMPLES), str(extra_path or EXAMPLES), *sys.path]
    )
    completed = subprocess.run(
        [sys.executable, str(RUNNER), "--factory", factory, "--jobs", str(source),
         "--output", str(output), "--workers", str(workers)],
        env=env, capture_output=True, text=True, timeout=90,
    )
    return completed, output


@pytest.mark.parametrize("workers", [2, 3])
def test_parallel_matches_serial_bytes_and_input_order(tmp_path, workers):
    jobs = [
        {"seed": seed, "rule": rule, "end_time": 30, "buy_qty": qty}
        for seed, rule, qty in [
            (42, "price_time", 4), (43, "pro_rata", 3),
            (44, "price_time", 2), (42, "price_time", 4),
        ]
    ]
    serial, serial_dir = run_sweep(tmp_path, jobs, workers=1, output_name="serial")
    parallel, parallel_dir = run_sweep(tmp_path, jobs, workers=workers)
    assert serial.returncode == 0, serial.stderr
    assert parallel.returncode == 0, parallel.stderr
    assert (serial_dir / "summary.json").read_bytes() == (parallel_dir / "summary.json").read_bytes()
    summary = json.loads((parallel_dir / "summary.json").read_text())
    assert [row["config"] for row in summary] == jobs
    for row in summary:
        filename = row["log"]
        assert (serial_dir / filename).read_bytes() == (parallel_dir / filename).read_bytes()
        meta, log = read_log_file(str(parallel_dir / filename))
        assert meta.master_seed == row["config"]["seed"]
        assert meta.allocation_rule == row["config"]["rule"]
        assert len(log) == row["records"] > 0
        assert (log["kind"] == 1).any()
    # Reusing a worker must not reuse a prior experiment's mutable agents/RNG.
    assert (parallel_dir / summary[0]["log"]).read_bytes() == (parallel_dir / summary[3]["log"]).read_bytes()


def test_factory_runs_in_the_same_process(tmp_path):
    (tmp_path / "worker_model.py").write_text(
        "import multiprocessing\n"
        "from sweep_model import make_experiment as make\n"
        "def make_experiment(**config):\n"
        "    assert multiprocessing.current_process().name == 'MainProcess'\n"
        "    return make(**config)\n", encoding="utf-8",
    )
    result, _ = run_sweep(tmp_path, [{"seed": 1}, {"seed": 2}],
                          factory="worker_model:make_experiment", extra_path=tmp_path)
    assert result.returncode == 0, result.stderr


@pytest.mark.parametrize("workers", [1, 2])
def test_failure_is_reported_and_has_no_success_manifest(tmp_path, workers):
    result, output = run_sweep(tmp_path, [{"seed": 1}, {"seed": 2, "buy_qty": 0}],
                               workers=workers)
    assert result.returncode != 0
    assert "job 1" in result.stderr
    assert not (output / "summary.json").exists()


def test_existing_output_is_never_overwritten(tmp_path):
    output = tmp_path / "results"
    output.mkdir()
    sentinel = output / "summary.json"
    sentinel.write_text("keep me", encoding="utf-8")
    result, _ = run_sweep(tmp_path, [{"seed": 1}])
    assert result.returncode != 0
    assert sentinel.read_text() == "keep me"


@pytest.mark.parametrize("jobs,workers", [([], 2), ([1], 2), ({"seed": 1}, 2),
                                         ([{"seed": 1}], 0)])
def test_invalid_input_does_not_create_output(tmp_path, jobs, workers):
    result, output = run_sweep(tmp_path, jobs, workers=workers)
    assert result.returncode != 0
    assert not output.exists()
