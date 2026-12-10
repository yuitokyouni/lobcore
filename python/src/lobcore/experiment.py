from __future__ import annotations

from contextlib import contextmanager
from dataclasses import dataclass
import operator
import copy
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

    def start(self) -> World:
        """Start an owned, resumable world without mutating this experiment's agents.

        Checkpoints currently support Agent objects with copyable owned state.
        Raw step_fn closures have no safe generic state-copy contract.
        """
        if self._step_fn is not None:
            raise TypeError("checkpoint worlds require Agent objects; raw step_fn is unsupported")
        with _exclusive_experiments([self]):
            try:
                agents = copy.deepcopy(self._agents)
            except Exception as error:
                raise TypeError("agent state cannot be checkpointed; implement __deepcopy__") from error
            if any(a is b for a, b in zip(agents, self._agents)):
                raise TypeError("checkpoint agents must be independent copies")
            owned = Experiment(seed=self.seed, agents=agents, end_time=self.end_time,
                               rule=self.rule, n_markets=self.n_markets, strict=self.strict,
                               agent_config=copy.deepcopy(self.agent_config))
            return World(owned, owned._prepare(()))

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


class World:
    """One mutable market world. Use a context manager or close() when finished."""

    def __init__(self, experiment: Experiment, prepared, dropped=()) -> None:
        self._experiment = experiment
        self._prepared = prepared
        self._dropped = tuple(dropped)
        self._closed = False

    def _check(self):
        if self._closed:
            raise RuntimeError("world is closed")
        return self._prepared[0]

    @property
    def agents(self) -> tuple[Agent, ...]:
        self._check()
        self._prepared[0].now()  # Apply the native busy guard before exposing state.
        return tuple(self._prepared[3]._agents)

    def run_until(self, until: int) -> None:
        """Process events strictly before until (an exclusive time boundary)."""
        self._check()
        with _exclusive_experiments([self._experiment]):
            self._prepared[0].run_until(operator.index(until))

    def run(self) -> ExperimentResult:
        self._check()
        with _exclusive_experiments([self._experiment]):
            self._prepared[0].run()
            return self.result()

    def result(self) -> ExperimentResult:
        """Return the complete prefix plus continuation, as an owned log array."""
        self._check()
        result = self._experiment._collect(self._prepared, ())
        result.meta.agent_config = copy.deepcopy(result.meta.agent_config)
        if self._dropped:
            result.meta.agent_config["dropped_event_seqs"] = list(self._dropped)
        return result

    def pending_orders(self):
        return self._check().pending_orders()

    def drop_pending_order(self, event_seq: int) -> bool:
        """Remove exactly one queued AddLimit; preserve RNG and all other seqs."""
        seq = operator.index(event_seq)
        self._check()
        with _exclusive_experiments([self._experiment]):
            removed = self._prepared[0].drop_pending_order(seq)
            if removed:
                self._dropped += (seq,)
            return removed

    def _fork(self) -> World:
        kernel, market_ids, n_agents, adapter = self._prepared
        self._check()
        clone = adapter.clone_unbound()
        child = kernel.fork(clone.step)
        try:
            adapter.clone_agents_into(clone, child)
            # Freeze experiment metadata separately for each branch.
            experiment = Experiment(seed=self._experiment.seed, end_time=self._experiment.end_time,
                                    rule=self._experiment.rule, n_markets=len(market_ids),
                                    strict=self._experiment.strict, agents=clone._agents,
                                    agent_config=copy.deepcopy(self._experiment.agent_config))
            return World(experiment, (child, list(market_ids), n_agents, clone), self._dropped)
        except BaseException:
            clone.bind_kernel(None)
            raise

    def checkpoint(self) -> Checkpoint:
        """Save an independent in-memory state; fork it repeatedly to restore."""
        self._check()
        with _exclusive_experiments([self._experiment]):
            return Checkpoint(self._fork())

    def close(self) -> None:
        if not self._closed:
            with _exclusive_experiments([self._experiment]):
                if self._check().is_running():
                    raise RuntimeError("world is running")
                _release_adapter(self._prepared)
                self._closed = True
                self._prepared = None
                self._experiment = None

    def __enter__(self):
        self._check()
        return self

    def __exit__(self, *args):
        self.close()

    def __del__(self):
        # World itself is outside the native-callback-adapter ownership cycle.
        if getattr(self, "_prepared", None) is not None:
            _release_adapter(self._prepared)


class Checkpoint:
    """An opaque, reusable in-memory snapshot. No disk serialization is implied."""

    def __init__(self, saved: World) -> None:
        self.__saved = saved

    def fork(self) -> World:
        with _exclusive_experiments([self.__saved._experiment]):
            return self.__saved._fork()


def run_branches(worlds: Iterable[World], *, threads: int = 1) -> list[ExperimentResult]:
    """Continue worldlines through the existing native OpenMP ensemble runner."""
    threads = operator.index(threads)
    if threads < 1:
        raise ValueError("threads must be >= 1")
    if threads > 1 and not openmp_enabled():
        raise RuntimeError("OpenMP is disabled; rebuild with LOBCORE_ENABLE_OPENMP=ON")
    jobs = list(worlds)
    if any(not isinstance(world, World) for world in jobs):
        raise TypeError("all branches must be World instances")
    if len({id(world) for world in jobs}) != len(jobs):
        raise ValueError("worlds must be distinct")
    for world in jobs:
        world._check()
    with _exclusive_experiments([world._experiment for world in jobs]):
        run_kernels([world._prepared[0] for world in jobs], threads)
        return [world.result() for world in jobs]
