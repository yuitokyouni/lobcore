"""Small stochastic workload for the CPU sweep example, not a calibrated market."""
from lobcore import Agent, Experiment


class SubmitEveryTick(Agent):
    def __init__(self, side, qty, end_time):
        self.side = side
        self.qty = qty
        self.end_time = end_time

    def on_wakeup(self, view, ctx):
        # Explicit kernel streams: worker count and scheduling never seed RNGs.
        price = 100 + int(ctx.rng(0).next_u64() % 3)
        ctx.submit(0, self.side, price, self.qty)
        if view.now + 2 < self.end_time:
            ctx.schedule_wakeup(view.now + 2)


def make_experiment(*, seed, rule="price_time", end_time=20, buy_qty=4):
    if buy_qty <= 0:
        raise ValueError("buy_qty must be positive")
    # Fresh state even if two consecutive jobs use the same worker and seed.
    agents = [SubmitEveryTick("sell", 2, end_time),
              SubmitEveryTick("sell", 5, end_time),
              SubmitEveryTick("buy", buy_qty, end_time)]
    return Experiment(seed=seed, rule=rule, end_time=end_time, agents=agents,
                      strict=True, agent_config={"buy_qty": buy_qty})
