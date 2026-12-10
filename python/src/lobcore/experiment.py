from __future__ import annotations

from contextlib import contextmanager
from dataclasses import dataclass
import operator
from typing import Any, Iterable

import numpy as np

from lobcore._core import Kernel, KernelConfig, openmp_enabled, run_kernels
from lobcore.agent import Agent, BatchAdapter
from lobcore.log import LOG_DTYPE, ExperimentMeta


@dataclass
class ExperimentResult:
    log: np.ndarray
    meta: ExperimentMeta
    state_hash: int


@dataclass
class ExperimentPairResult:
    factual: ExperimentResult
    baseline: ExperimentResult
    suppress_agent_ids: tuple[int, ...]


def _kernel_log(kernel: Kernel) -> np.ndarray:
    raw = kernel.log_bytes()
    if not raw:
        return np.empty(0, dtype=LOG_DTYPE)
    # Copy the bytes, not structured fields: NumPy need not copy padding as
    # part of a structured-array assignment. Keep the existing writable result.
    return np.frombuffer(bytearray(raw), dtype=LOG_DTYPE)


class Experiment:
    def __init__(
        self,
        *,
        seed: int,
        agents: list[Agent] | None = None,
        end_time: int,
        rule: str = "price_time",
        n_markets: int = 1,
        strict: bool = False,
        agent_config: dict[str, Any] | None = None,
        step_fn: Any | None = None,
    ) -> None:
        self.seed = int(seed)
        self.end_time = int(end_time)
        self.rule = rule
        self.n_markets = int(n_markets)
        self.strict = strict
        self.agent_config = agent_config or {}
        self._agents = agents or []
        self._step_fn = step_fn

    def run(self, *, suppress_agent_ids: Iterable[int] = ()) -> ExperimentResult:
        return self._run_once(suppress=tuple(int(x) for x in suppress_agent_ids))

    def run_pair(self, suppress_agent_ids: Iterable[int]) -> ExperimentPairResult:
        suppress = tuple(int(x) for x in suppress_agent_ids)
        factual = self._run_once(suppress=())
        baseline = self._run_once(suppress=suppress)
        return ExperimentPairResult(
            factual=factual,
            baseline=baseline,
            suppress_agent_ids=suppress,
        )

    def _run_once(self, suppress: tuple[int, ...]) -> ExperimentResult:
        with _exclusive_experiments([self]):
            prepared = self._prepare(suppress)
            try:
                prepared[0].run()
                return self._collect(prepared, suppress)
            finally:
                _release_adapter(prepared)

    def _prepare(self, suppress: tuple[int, ...]):
        cfg = KernelConfig()
        cfg.end_time = self.end_time
        cfg.master_seed = self.seed
        kernel = Kernel(cfg)

        market_ids = [kernel.add_market(self.rule) for _ in range(self.n_markets)]

        adapter: BatchAdapter | None = None
        if self._step_fn is not None:
            step = self._step_fn
            n_agents = int(self.agent_config.get("n_agents", len(self._agents)))
        else:
            adapter = BatchAdapter(self._agents, strict=self.strict)
            step = adapter.step
            n_agents = len(self._agents)

        if n_agents == 0:
            raise ValueError("Experiment requires at least one agent")

        ids = kernel.add_batch_agents(step, n_agents)
        if adapter is not None:
            adapter.bind_kernel(kernel)
        try:
            for aid in suppress:
                kernel.suppress_agent(int(aid))
            for aid in ids:
                kernel.schedule_wakeup(1, aid)
        except BaseException:
            if adapter is not None:
                adapter.bind_kernel(None)
            raise
        return kernel, market_ids, n_agents, adapter

    def _collect(self, prepared, suppress: tuple[int, ...]) -> ExperimentResult:
        kernel, market_ids, n_agents, _ = prepared
        meta = ExperimentMeta(
            master_seed=self.seed,
            allocation_rule=self.rule,
            n_agents=n_agents,
            n_markets=len(market_ids),
            end_time=self.end_time,
            agent_config={**self.agent_config, "suppress_agent_ids": list(suppress)},
        )
        state_hash = 0
        for mid in market_ids:
            state_hash ^= kernel.market_state_hash(mid)
        return ExperimentResult(log=_kernel_log(kernel), meta=meta, state_hash=state_hash)


# Accessed under the GIL, including while native kernels release it. This also
# prevents concurrent calls from reusing live agent state across two ensembles.
_active_models: set[int] = set()


@contextmanager
def _exclusive_experiments(experiments):
    claimed: set[int] = set()
    for experiment in experiments:
        if not isinstance(experiment, Experiment):
            raise TypeError("all jobs must be Experiment instances")
        models = ([experiment._step_fn] if experiment._step_fn is not None
                  else experiment._agents)
        identities = {id(experiment), *(id(model) for model in models)}
        identities.update(id(model.__self__) for model in models
                          if getattr(model, "__self__", None) is not None)
        if claimed.intersection(identities) or _active_models.intersection(identities):
            raise ValueError("experiments must not share active agent or step state")
        claimed.update(identities)
    _active_models.update(claimed)
    try:
        yield
    finally:
        _active_models.difference_update(claimed)


def _release_adapter(prepared):
    adapter = prepared[3]
    if adapter is not None:
        # Break kernel -> bound callback -> adapter -> kernel ownership cycles
        # on the caller thread, including when a Python callback fails.
        adapter.bind_kernel(None)


def run_experiments(experiments: Iterable[Experiment], *, threads: int = 1) -> list[ExperimentResult]:
    """Run independent, fresh experiments on C++ OpenMP CPU threads, in input order.

    Python callbacks acquire the shared GIL; native exchange work releases it.
    Agent objects/callables must be distinct across jobs. Global/closure state
    and model-created output files must also be isolated by the caller.
    """
    threads = operator.index(threads)
    if threads < 1:
        raise ValueError("threads must be >= 1")
    if threads > 1 and not openmp_enabled():
        raise RuntimeError("OpenMP is disabled; rebuild with LOBCORE_ENABLE_OPENMP=ON")
    jobs = list(experiments)
    with _exclusive_experiments(jobs):
        prepared = []
        try:
            for experiment in jobs:
                prepared.append(experiment._prepare(()))
            run_kernels([p[0] for p in prepared], threads)
            return [experiment._collect(p, ()) for experiment, p in zip(jobs, prepared)]
        finally:
            for p in prepared:
                _release_adapter(p)
