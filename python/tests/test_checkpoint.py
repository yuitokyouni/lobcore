from __future__ import annotations

import pytest
from lobcore import Agent, Experiment, run_branches, openmp_enabled


class Trader(Agent):
    def __init__(self, side):
        self.side, self.draws, self.ids = side, [], []

    def on_wakeup(self, view, ctx):
        self.draws.append(ctx.rng(7).normal(0, 1))
        self.ids.append(ctx.submit(0, self.side, 100 + int(self.draws[-1] > 0), 2))
        if view.now < 15:
            ctx.schedule_wakeup(view.now + 2)


def experiment(rule='price_time'):
    return Experiment(seed=42, end_time=20, rule=rule, strict=True,
                      agents=[Trader('sell'), Trader('buy')])


@pytest.mark.parametrize('rule', ['price_time', 'pro_rata'])
@pytest.mark.parametrize('threads', [1, 2, 4])
def test_world_forks_preserve_bytes_state_and_python_agents(rule, threads):
    if threads > 1 and not openmp_enabled():
        pytest.skip('OpenMP build required')
    exp = experiment(rule)
    expected = experiment(rule).run()
    with exp.start() as root:
        root.run_until(8)
        prefix = root.result().log.tobytes()
        checkpoint = root.checkpoint()
        worlds = [checkpoint.fork() for _ in range(5)]
        try:
            worlds[0].run_until(12)
            with worlds[0].checkpoint().fork() as nested:
                assert nested.run().log.tobytes() == expected.log.tobytes()
            results = run_branches(worlds, threads=threads)
            for result in results:
                assert result.log.tobytes() == expected.log.tobytes()
                assert result.state_hash == expected.state_hash
                assert result.meta == expected.meta
            assert root.result().log.tobytes() == prefix
            assert root.run().log.tobytes() == expected.log.tobytes()
            assert root.run().log.tobytes() == expected.log.tobytes()
        finally:
            for world in worlds:
                world.close()
    assert exp._agents[0].draws == []  # start owns cloned models


def test_omit_exact_pending_order_and_compare_with_manual_reference():
    with experiment().start() as root:
        root.run_until(2)
        pending = root.pending_orders()
        assert len(pending) == 2
        checkpoint = root.checkpoint()
        with checkpoint.fork() as absent, checkpoint.fork() as factual:
            assert absent.drop_pending_order(pending[0].event_seq)
            assert not absent.drop_pending_order(pending[0].event_seq)
            assert len(root.pending_orders()) == 2
            reference = experiment()
            # Existing suppress_agent drops every order: use an agent which
            # consumes the same RNG and skips only its first submission instead.
            class SkipFirst(Trader):
                def on_wakeup(self, view, ctx):
                    super().on_wakeup(view, ctx)
                    if len(self.draws) == 1:
                        ctx.orders.clear()
            reference._agents[0] = SkipFirst('sell')
            got, control = run_branches([absent, factual])
            expected = reference.run()
            assert got.log.tobytes() == expected.log.tobytes()
            assert got.state_hash == expected.state_hash
            assert control.log.tobytes() == experiment().run().log.tobytes()
            assert absent.agents[0].draws == factual.agents[0].draws
            assert absent.agents[0].ids == factual.agents[0].ids
            # Intervention provenance does not alter the factual metadata.
            assert got.meta.agent_config['dropped_event_seqs'] == [pending[0].event_seq]
            assert 'dropped_event_seqs' not in control.meta.agent_config


def test_one_thousand_worlds_and_repeatable_immutable_checkpoint():
    exp = Experiment(seed=1, end_time=3, agents=[Trader('sell')], strict=True)
    with exp.start() as root:
        root.run_until(2)
        checkpoint = root.checkpoint()
        worlds = [checkpoint.fork() for _ in range(1000)]
        try:
            results = run_branches(worlds, threads=4 if openmp_enabled() else 1)
            assert len(results) == 1000
            assert len({r.log.tobytes() for r in results}) == 1
            worlds[0].agents[0].draws.append(999)
            with checkpoint.fork() as restored:
                assert 999 not in restored.agents[0].draws
                assert restored.run().log.tobytes() == results[0].log.tobytes()
        finally:
            for world in worlds:
                world.close()


def test_uncheckpointable_state_and_raw_callbacks_fail_explicitly():
    def raw(obs):
        pass
    with pytest.raises(TypeError, match='step_fn'):
        Experiment(seed=1, end_time=2, step_fn=raw).start()
    class Resource(Trader):
        def __deepcopy__(self, memo):
            raise TypeError('external resource')
    with pytest.raises(TypeError, match='checkpoint'):
        Experiment(seed=1, end_time=2, agents=[Resource('buy')]).start()
    with experiment().start() as root:
        with pytest.raises(ValueError, match='distinct'):
            run_branches([root, root])
        with pytest.raises(ValueError, match='threads'):
            run_branches([root], threads=0)
        root.run_until(10)
        with pytest.raises(ValueError, match='backwards'):
            root.run_until(9)
    with pytest.raises(RuntimeError, match='closed'):
        root.run()


def test_stopped_agents_counters_and_retained_rng_handles_are_copied():
    class RetainsRng(Trader):
        def on_wakeup(self, view, ctx):
            if not hasattr(self, 'stream'):
                self.stream = ctx.rng(1)
            self.draws.append(self.stream.next_u64())
            super().on_wakeup(view, ctx)
    class Stops(Agent):
        def on_wakeup(self, view, ctx):
            raise ValueError('stopped')
    exp = Experiment(seed=2, end_time=20, agents=[RetainsRng('sell'), Stops()])
    with exp.start() as root:
        root.run_until(8)
        with root.checkpoint().fork() as child:
            assert child.run().log.tobytes() == root.run().log.tobytes()
            assert child.agents[0].draws == root.agents[0].draws


def test_callback_cannot_checkpoint_or_reenter_running_world():
    class Reentrant(Agent):
        def on_wakeup(self, view, ctx):
            with pytest.raises(RuntimeError, match='running'):
                ctx._kernel.fork(lambda obs: None)
            with pytest.raises(RuntimeError, match='running'):
                ctx._kernel.run_until(10)
    with Experiment(seed=1, end_time=2, agents=[Reentrant()], strict=True).start() as world:
        world.run_until(2)


def test_failed_world_cannot_continue_or_checkpoint():
    class Broken(Agent):
        def on_wakeup(self, view, ctx):
            raise ValueError('failed model')
    with Experiment(seed=1, end_time=2, agents=[Broken()], strict=True).start() as world:
        with pytest.raises(ValueError, match='failed model'):
            world.run_until(2)
        with pytest.raises(RuntimeError, match='failed'):
            world.checkpoint()
        with pytest.raises(RuntimeError, match='failed'):
            world.run()


def test_running_world_rejects_concurrent_copy_close_and_execution():
    import threading
    from concurrent.futures import ThreadPoolExecutor
    entered, finish = threading.Event(), threading.Event()

    class Blocking(Agent):
        def on_wakeup(self, view, ctx):
            entered.set()
            assert finish.wait(10)
            ctx.submit(0, 'sell', 100, 1)

    with Experiment(seed=1, end_time=3, agents=[Blocking()], strict=True).start() as world:
        with ThreadPoolExecutor(max_workers=1) as pool:
            future = pool.submit(world.run)
            try:
                assert entered.wait(10)
                for operation in (world.checkpoint, world.close, world.run,
                                  lambda: world.run_until(3),
                                  lambda: run_branches([world])):
                    with pytest.raises(ValueError, match='active'):
                        operation()
                with pytest.raises(RuntimeError, match='running'):
                    world.result()
            finally:
                finish.set()
            assert len(future.result(timeout=10).log) == 1


def test_retained_callback_views_require_explicit_owned_state_copy():
    class SavesView(Agent):
        def on_wakeup(self, view, ctx):
            self.view = view
    with Experiment(seed=1, end_time=3, agents=[SavesView()]).start() as world:
        world.run_until(2)
        with pytest.raises(TypeError, match='checkpoint') as error:
            world.checkpoint()
        assert 'callback-scoped' in str(error.value.__cause__)


def test_checkpoint_survives_source_close_and_inherits_intervention_history():
    with experiment().start() as root:
        root.run_until(2)
        root.drop_pending_order(root.pending_orders()[0].event_seq)
        checkpoint = root.checkpoint()
    with checkpoint.fork() as restored:
        assert len(restored.pending_orders()) == 1
        restored.run_until(8)
        nested = restored.checkpoint()
        result = restored.run()
    with nested.fork() as child:
        assert child.run().log.tobytes() == result.log.tobytes()
        assert child.result().meta == result.meta
