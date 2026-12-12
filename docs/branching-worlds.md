# 共通の履歴から市場の世界線を分岐する

`Experiment.start()` で一つの市場実験を開始し、`run_until(t)` で分岐点まで進め、
`checkpoint()` で**メモリ上のチェックポイント**を保存する。
同じチェックポイントから何度でも `fork()` でき、各世界線の続きを
`run_branches(worlds, threads=4)` で既存の C++ OpenMP 実行へ渡せる。
共通部分の計算は一回で済む。途中の世界線を再び保存し、さらに分岐することもできる。

## 一件の注文が到着しない世界線

```python
from contextlib import ExitStack
from lobcore import Agent, Experiment, run_branches


class Trader(Agent):
    def __init__(self, side):
        self.side = side
        self.noise = []

    def on_wakeup(self, view, ctx):
        z = ctx.rng(7).normal(0, 1)
        self.noise.append(z)
        ctx.submit(0, self.side, 100 + int(z > 0), 2)
        if view.now < 15:
            ctx.schedule_wakeup(view.now + 2)


experiment = Experiment(
    seed=42, end_time=20, strict=True,
    agents=[Trader("sell"), Trader("buy")],
)
with experiment.start() as root:
    root.run_until(2)
    # 時刻1の意思決定は完了、時刻2の注文配達はまだ起きていない。
    target = next(p for p in root.pending_orders() if p.agent_id == 1)
    checkpoint = root.checkpoint()

# 元の世界線を閉じた後もチェックポイントは使える。
with ExitStack() as stack:
    worlds = [stack.enter_context(checkpoint.fork()) for _ in range(1000)]
    assert worlds[1].drop_pending_order(target.event_seq)
    results = run_branches(worlds, threads=4)
    factual, absent = results[0], results[1]
    assert worlds[0].agents[1].noise == worlds[1].agents[1].noise
```

`threads>1` は `LOBCORE_ENABLE_OPENMP=ON` のビルドで利用できる。
通常の Python エージェント呼び出しは GIL を取得するため直列であり、C++ の市場処理を
CPU スレッドへ分配する。GPU への移植は含まない。

## 時刻と介入の意味

| 操作 | 意味 |
|---|---|
| `experiment.start()` | エージェントを複製して開始。元の実験テンプレートを変更しない |
| `world.run_until(t)` | `event.time < t` のイベントだけ処理。時刻 t は含まない |
| `world.checkpoint()` | 実行状態と Python 投資家を独立に保存。呼び出し元を進めない |
| `checkpoint.fork()` | 保存状態から独立した可変の世界線を復元 |
| `world.run()` | 設定済みの end_time 以下まで続きを実行し、全履歴を返す |
| `world.result()` | 現時点までのログを返す。先へ実行しない |
| `world.pending_orders()` | 配達待ちの AddLimit をイベント順に取得 |
| `world.drop_pending_order(event_seq)` | 指定した AddLimit 配達一件を除く。削除できれば True |
| `run_branches(worlds, threads=N)` | 各世界線の続きを実行。結果は入力順 |
| `world.close()` | コールバックとの参照を切り、市場・投資家の保持を解放 |

`pending_orders()` の各要素には `time`, `event_seq`, `agent_id`, `market_id`, `order_id`,
`order`（AddLimit の値）がある。異なる市場・時刻で同じ注文IDが使われても、
**配達イベントの連番**で一件を特定する。取消イベントは削除対象にしない。
既に到着した注文や、まだ意思決定されていない未来の注文は対象外。
既存注文を取り消す操作と、到着自体をなかったことにする操作は異なる。
後でその注文への取消が予定されていれば、取消イベントは通常どおり残る。

介入はイベントキューからの除外で行い、他のイベントの連番や次の採番位置を変更しない。
ログには配達がなかった注文の受付は記録されない。
結果の `meta.agent_config["dropped_event_seqs"]` に、親世界線から継承した分も含めて
除外した配達を記録する。注文番号・乱数消費・投資家の意思決定履歴は巻き戻さない。

`run_until` は同時刻の起床バッチを時間境界で分割しない。
`now()` は最後に処理したイベントの時刻であり、指定した境界まで時計だけを進めない。
境界を後から小さくすることはできない。`end_time` は従来どおり包含上限。

## 保存する状態と複製の契約

保存対象は全市場の板、配分規則、ログの受付連番、イベントキューと次のイベント連番、
処理済み履歴、遅延設定、停止・抑制状態、Python 投資家の状態と注文番号、
全乱数ストリームの内部状態である。正規乱数生成のキャッシュも引き継ぐ。
マスターシード、エージェントID・コンポーネントIDによる既存の乱数派生方法は変更しない。

Python 投資家は `copy.deepcopy` の契約で複製する。同じ世界内の共有オブジェクト関係は
保持し、別世界の可変状態とは分ける。保存された `Rng` ハンドルは新しい核へつなぎ直す。
`View`・`MarketView`・`Context` はコールバック中だけのオブジェクトなので、投資家が保持すると
保存を明示的に拒否する。履歴として必要なら価格や数量などの値を取り出して保存する。

独自の `__deepcopy__(memo)` を実装する場合は、memo を使って所有する可変状態を複製し、
同じ Agent 自身を返さないこと。ファイル、外部サービス、学習器・GPUモデル、可変の
グローバル変数やクロージャは自動的に保存されない。これらを使うモデルは、状態の所有と
複製方法を定義してから接続する。複製できない状態は例外として伝える。
生の `step_fn` は安全な一般的複製方法がないため、新しい世界線 API の対象外。
既存の `Experiment.run()` と `run_experiments()` では引き続き利用できる。

実行中の核の保存・再入実行・外部からの操作は拒否する。コールバックが例外で失敗した
世界線は継続・保存できず、破棄して成功済みのチェックポイントから作り直す。
複製後の Agent を直接編集する場合も、世界線が停止中にだけ行う。

乱数の状態を揃えることと、介入後の各イベントへ乱数を対応づけることは別である。
介入である投資家自身の乱数消費回数や起床回数が変わると、そのストリーム内ではずれ得る。
この実装はイベントキーによる乱数割当への置き換えや、介入後の世界線の再合流を行わない。

初版は板・キュー・過去ログを世界線ごとに深く複製する。共通部分は計算を再利用するが、
記憶領域の共有（copy-on-write）は行わない。大きな実験で1000世界線を保持する際は、
全履歴を含む複製分のメモリが必要。チェックポイントのファイル保存・プロセス間転送も未対応。

## C++ API と継続実行への変更

`Kernel::run_until(t)` と `Kernel::fork(replacement_batch_step)` を利用する。
ネイティブの Agent・Market・AllocationRule は `clone() const` で独立状態を返す。
未実装の場合は通常の実行には影響せず、分岐時だけ例外になる。
標準の ContinuousMarket・価格時間優先・ProRata とバッチ所属プレースホルダは対応済み。
バッチのコールバックは所有者が複製・再接続した関数を明示的に渡す必要がある。
C++ API の同じ核への並行アクセスは呼び出し側で同期する。

**`Kernel::run()` は既存状態の続きを実行し、ログ・処理イベント数を累積する仕様になる。**
従来の再呼び出し時のログ消去・件数リセットは行わない。新しい独立実験は新しい Kernel を作る。
`KernelConfig.max_events` は各呼び出しごとではなく、一つの世界線での累積上限として扱う。
境界に達して止めても、その予算をリセットしない。

## 検証と条件限定の性能比較

無介入での連続実行と、保存・再開・ネストした分岐のログのバイト列・最終板状態・乱数を照合する。
一注文除外は、同じ乱数を消費して最初の一注文だけ送信しない別実装と照合する。
1000世界線、停止エージェント、保持した乱数ハンドル、同時刻バッチ、複数市場、配分規則、
ログ番号、失敗・並行アクセスの扱いをテストする。

Google Benchmark の `lobcore_checkpoint_bench` は、4000注文のうち最初の3600注文を共通部分とし、
16または100世界線を最後まで走らせる。すべて最初から実行する方式と、共通部分を一回実行して
複製・継続する方式の双方で、構築・キュー投入・ログ保存・複製・破棄まで計測に含める。
双方とも逐次実行で、OpenMP効果と切り分ける。Python呼び出しは含まない。

```sh
cmake -S . -B build-rel -DCMAKE_BUILD_TYPE=Release -DLOBCORE_BUILD_BENCH=ON
cmake --build build-rel
./build-rel/bench/lobcore_checkpoint_bench --benchmark_min_time=3x \
  --benchmark_repetitions=3 --benchmark_report_aggregates_only=true
```

AppleClang 21 / macOS arm64 のローカル測定（2026-12-10、実時間中央値）:

| 世界線数 | 毎回最初から | 共通部分を複製・継続 | 比率 |
|---|---:|---:|---:|
| 16 | 27.66 ms | 4.67 ms | 5.93倍 |
| 100 | 174.61 ms | 20.64 ms | 8.46倍 |

これは注文が交互に売買され板が小さい合成条件の比較であり、大きな板やPythonモデルでの
性能保証ではない。複製負荷と共通部分の長さによって効果は変わる。
