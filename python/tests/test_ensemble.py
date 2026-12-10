from __future__ import annotations

import threading
from concurrent.futures import ThreadPoolExecutor

import pytest

from lobcore import Agent, Experiment, Kernel, KernelConfig, BatchAction, openmp_enabled, run_experiments
from lobcore._core import run_kernels


class Noise(Agent):
    def __init__(self, side, qty=3):
        self.side, self.qty = side, qty
        self.draws = []
        self.threads = set()

    def on_wakeup(self, view, ctx):
        self.threads.add(threading.get_ident())
        self.draws.append(ctx.rng(0).next_u64())
        ctx.submit(0, self.side, 100 + self.draws[-1] % 3, self.qty)
        if view.now < 12:
            ctx.schedule_wakeup(view.now + 2)


def make(seed=42, rule='price_time', qty=4):
    return Experiment(seed=seed, rule=rule, end_time=15, strict=True,
                      agents=[Noise('sell'), Noise('sell'), Noise('buy', qty)])


@pytest.mark.parametrize('threads', [1, 2, 4])
def test_native_ensemble_matches_serial_bytes_rng_and_order(threads):
    if threads > 1 and not openmp_enabled():
        pytest.skip('OpenMP build required')
    configs = [(42, 'price_time', 4), (43, 'pro_rata', 3), (42, 'price_time', 4)]
    serial_models = [make(*c) for c in configs]
    models = [make(*c) for c in configs]
    serial = [e.run() for e in serial_models]
    parallel = run_experiments(models, threads=threads)
    for expected, actual, a, b in zip(serial, parallel, serial_models, models):
        assert expected.log.tobytes() == actual.log.tobytes()
        assert expected.meta == actual.meta
        assert expected.state_hash == actual.state_hash
        assert [x.draws for x in a._agents] == [x.draws for x in b._agents]
    assert parallel[0].log.tobytes() == parallel[2].log.tobytes()
    if threads > 1:
        assert len(set.union(*(a.threads for e in models for a in e._agents))) > 1


@pytest.mark.parametrize('threads', [1, 2])
def test_callback_exception_survives_and_other_jobs_finish(threads):
    if threads > 1 and not openmp_enabled():
        pytest.skip('OpenMP build required')

    class Broken(Agent):
        def on_wakeup(self, view, ctx):
            raise ValueError('model failed')

    good, bad = make(), Experiment(seed=42, agents=[Broken()], end_time=4, strict=True)
    with pytest.raises(RuntimeError, match='kernel 1 failed') as error:
        run_experiments([good, bad], threads=threads)
    assert isinstance(error.value.__cause__, ValueError)
    assert str(error.value.__cause__) == 'model failed'
    assert good._agents[0].draws
    # Ownership claims must be released after failures.
    run_experiments([make()], threads=1)


def test_serial_run_keeps_original_exception_type():
    class Broken(Agent):
        def on_wakeup(self, view, ctx):
            raise ValueError('original')
    with pytest.raises(ValueError, match='original'):
        Experiment(seed=1, agents=[Broken()], end_time=4, strict=True).run()


def test_rejects_shared_live_state_before_running():
    a, b = make(), make()
    with pytest.raises(ValueError, match='share'):
        run_experiments([a, a])
    b._agents[0] = a._agents[0]
    with pytest.raises(ValueError, match='share'):
        run_experiments([a, b])
    assert a._agents[0].draws == []
    kernel = Kernel()
    with pytest.raises(ValueError, match='distinct'):
        run_kernels([kernel, kernel])


def test_step_callback_and_validation():
    def step(obs):
        action = BatchAction()
        action.next_wakeups = [0]
        return action
    exp = Experiment(seed=1, end_time=3, step_fn=step, agent_config={'n_agents': 1})
    assert len(run_experiments([exp])) == 1
    other = Experiment(seed=2, end_time=3, step_fn=step, agent_config={'n_agents': 1})
    with pytest.raises(ValueError, match='share'):
        run_experiments([exp, other])
    assert run_experiments([]) == []
    with pytest.raises(ValueError, match='threads'):
        run_experiments([], threads=0)
    if not openmp_enabled():
        with pytest.raises(RuntimeError, match='OpenMP'):
            run_experiments([make()], threads=2)


def test_busy_kernel_and_retained_rng_are_guarded():
    # Event.wait releases the GIL. The parent must still be unable to touch the
    # native kernel while the worker's callback is paused.
    entered, finish = threading.Event(), threading.Event()
    kernel = Kernel(KernelConfig())
    retained_rng = kernel.rng_for(0, 0)

    def step(obs):
        entered.set()
        assert finish.wait(10)
        assert kernel.now() == obs.now  # own callback access is allowed
        retained_rng.next_u64()
        action = BatchAction()
        action.next_wakeups = [0]
        return action

    kernel.add_batch_agents(step, 1)
    kernel.schedule_wakeup(1, 0)
    with ThreadPoolExecutor(max_workers=1) as pool:
        future = pool.submit(run_kernels, [kernel], 1)
        try:
            assert entered.wait(10)
            for operation in (kernel.now, kernel.log_bytes, retained_rng.next_u64,
                              lambda: kernel.schedule_wakeup(2, 0), kernel.run,
                              lambda: run_kernels([kernel])):
                with pytest.raises(RuntimeError, match='running'):
                    operation()
        finally:
            finish.set()
        future.result(timeout=10)
    retained_rng.next_u64()
    assert kernel.now() == 1
