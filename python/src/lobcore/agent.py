from __future__ import annotations

import copy
from dataclasses import dataclass, field
from typing import Any

from lobcore._core import (
    AddLimit,
    BatchAction,
    BatchObservation,
    CancelOrder,
    Kernel,
    OrderSubmission,
    Rng,
    Side,
)


@dataclass
class LevelView:
    price: int
    qty: int


@dataclass
class MarketView:
    best_bid: LevelView | None
    best_ask: LevelView | None
    _remaining_fn: Any = field(default=None, repr=False)

    def __deepcopy__(self, memo):
        raise TypeError("MarketView is callback-scoped; store plain values instead")

    def remaining(self, order_id: int) -> int | None:
        if self._remaining_fn is None:
            raise NotImplementedError(
                "View.remaining requires kernel binding (Experiment or BatchAdapter.bind_kernel)"
            )
        return self._remaining_fn(order_id)


@dataclass
class View:
    now: int
    markets: list[MarketView]

    def __deepcopy__(self, memo):
        raise TypeError("View is callback-scoped; store plain values instead")

    @classmethod
    def from_observation(cls, obs: BatchObservation, remaining_fns: list[Any] | None = None) -> View:
        markets: list[MarketView] = []
        for i, snap in enumerate(obs.markets):
            bid = None if snap.best_bid is None else LevelView(snap.best_bid.price, snap.best_bid.qty)
            ask = None if snap.best_ask is None else LevelView(snap.best_ask.price, snap.best_ask.qty)
            rem = None
            if remaining_fns is not None and i < len(remaining_fns):
                rem = remaining_fns[i]
            markets.append(MarketView(best_bid=bid, best_ask=ask, _remaining_fn=rem))
        return cls(now=int(obs.now), markets=markets)

    def market(self, market_id: int) -> MarketView:
        return self.markets[market_id]


class Context:
    def __init__(
        self,
        agent_id: int,
        now: int,
        *,
        kernel: Kernel | None = None,
        order_id_base: int | None = None,
        _seq_start: int = 0,
    ) -> None:
        self.agent_id = int(agent_id)
        self.now = int(now)
        self.orders: list[OrderSubmission] = []
        self.next_wakeup: int | None = None
        self._seq = int(_seq_start)
        self._kernel = kernel
        # エージェント ID 上位 32bit + 連番で衝突を避ける
        self._order_id_base = (
            order_id_base if order_id_base is not None else (self.agent_id << 32)
        )

    def __deepcopy__(self, memo):
        raise TypeError("Context is callback-scoped; store plain values instead")

    def rng(self, component: int) -> Rng:
        if self._kernel is None:
            raise NotImplementedError(
                "Context.rng requires kernel binding (Experiment or BatchAdapter.bind_kernel)"
            )
        return self._kernel.rng_for(self.agent_id, int(component))

    def submit(
        self,
        market_id: int,
        side: str,
        price: int,
        qty: int,
        order_id: int | None = None,
    ) -> int:
        if qty <= 0:
            raise ValueError("qty must be positive")
        if order_id is None:
            self._seq += 1
            order_id = self._order_id_base + self._seq
        side_enum = Side.Buy if side.lower() in ("buy", "b", "bid") else Side.Sell
        add = AddLimit()
        add.id = int(order_id)
        add.side = side_enum
        add.price = int(price)
        add.qty = int(qty)
        sub = OrderSubmission()
        sub.agent_id = self.agent_id
        sub.market_id = int(market_id)
        sub.msg = add
        self.orders.append(sub)
        return int(order_id)

    def cancel(self, market_id: int, order_id: int) -> None:
        c = CancelOrder()
        c.id = int(order_id)
        sub = OrderSubmission()
        sub.agent_id = self.agent_id
        sub.market_id = int(market_id)
        sub.msg = c
        self.orders.append(sub)

    def schedule_wakeup(self, t: int) -> None:
        if t <= self.now:
            raise ValueError("wakeup time must be > now")
        self.next_wakeup = int(t)


class Agent:
    def on_wakeup(self, view: View, ctx: Context) -> None:
        raise NotImplementedError

    def on_notification(self, note: Any, view: View, ctx: Context) -> None:
        return None


class BatchAdapter:
    def __init__(self, agents: list[Agent], *, strict: bool = False) -> None:
        self._agents = agents
        self._strict = strict
        self._stopped: set[int] = set()
        self._kernel: Kernel | None = None
        # エージェントごとの採番カウンタを永続保持する。
        # Context は起床ごとに再生成されるため、カウンタをここで管理しないと
        # 毎起床 _seq=0 にリセットされ order_id が衝突する。
        self._seq: dict[int, int] = {}

    def bind_kernel(self, kernel: Kernel | None) -> None:
        self._kernel = kernel

    def clone_unbound(self) -> BatchAdapter:
        # The new native kernel is installed after cloning its callback owner.
        # Retained RNG proxies are then copied with an explicit owner mapping.
        clone = BatchAdapter([], strict=self._strict)
        clone._stopped = self._stopped.copy()
        clone._seq = self._seq.copy()
        return clone

    def clone_agents_into(self, clone: BatchAdapter, kernel: Kernel) -> None:
        memo = {id(self): clone}
        if self._kernel is not None:
            memo[id(self._kernel)] = kernel
        try:
            clone._agents = copy.deepcopy(self._agents, memo)
        except Exception as error:
            raise TypeError("agent state cannot be checkpointed; implement __deepcopy__ for owned state") from error
        if any(a is b for a, b in zip(self._agents, clone._agents)):
            raise TypeError("checkpoint agents must be independent copies")
        clone.bind_kernel(kernel)

    def _remaining_fns(self) -> list[Any] | None:
        if self._kernel is None:
            return None
        fns: list[Any] = []
        for mid in range(self._kernel.market_count()):
            fns.append(lambda oid, market_id=mid: self._kernel.market_remaining(market_id, oid))
        return fns

    def step(self, obs: BatchObservation) -> BatchAction:
        view = View.from_observation(obs, remaining_fns=self._remaining_fns())
        orders: list[OrderSubmission] = []
        wakeups: list[int] = []
        for aid in obs.agent_ids:
            aid_i = int(aid)
            if aid_i in self._stopped or aid_i >= len(self._agents):
                wakeups.append(0)
                continue
            ctx = Context(
                agent_id=aid_i,
                now=int(obs.now),
                kernel=self._kernel,
                _seq_start=self._seq.get(aid_i, 0),
            )
            try:
                self._agents[aid_i].on_wakeup(view, ctx)
            except Exception:
                if self._strict:
                    raise
                self._stopped.add(aid_i)
                wakeups.append(0)
                continue
            orders.extend(ctx.orders)
            self._seq[aid_i] = ctx._seq
            wakeups.append(ctx.next_wakeup or 0)
        act = BatchAction()
        act.orders = orders
        act.next_wakeups = wakeups
        return act
