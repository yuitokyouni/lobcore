# 独立した取引所・実験のOpenMP並列実行

C++の `run_kernels` が、独立した `Kernel::run()` をOpenMPの
`parallel for` でCPUスレッドへ分配します。各取引所の注文板・イベントキュー・
時計・乱数・ログを分離し、一つの市場のイベント順序は従来どおりです。
Pythonからは `run_experiments(experiments, threads=4)` で利用できます。

## ビルド

OpenMPは既定で無効です。有効にしたビルドだけOpenMPランタイムに依存します。
無効のまま複数スレッドを要求すると、逐次実行へ黙って切り替えずエラーにします。

GCCとOpenMPランタイムが利用できるLinux環境では、READMEのインストール手順を次のように変更します。

```sh
python -m pip install -e './python[test]' -Ccmake.define.LOBCORE_ENABLE_OPENMP=ON
python -c 'from lobcore import openmp_enabled; print(openmp_enabled())'
python -m pytest python/tests -q
```

C++だけを使う場合：

```sh
cmake -S . -B build-omp -DCMAKE_BUILD_TYPE=Debug -DLOBCORE_ENABLE_OPENMP=ON
cmake --build build-omp
ctest --test-dir build-omp --output-on-failure
```

macOSのApple Clangには通常libompが別途必要です。Homebrewを利用する例：

```sh
brew install libomp
omp_prefix="$(brew --prefix libomp)"
python -m pip install -e './python[test]' \
  -Ccmake.define.LOBCORE_ENABLE_OPENMP=ON \
  -Ccmake.define.OpenMP_CXX_FLAGS='-Xclang -fopenmp' \
  -Ccmake.define.OpenMP_CXX_INCLUDE_DIR="$omp_prefix/include" \
  -Ccmake.define.OpenMP_CXX_LIB_NAMES=omp \
  -Ccmake.define.OpenMP_omp_LIBRARY="$omp_prefix/lib/libomp.dylib"
```

OpenMP対応コンパイラとランタイムが必要です。OpenMPを有効にしたPython拡張の
配布では、利用先でも互換性のあるランタイムを利用できるようにしてください。

## Pythonから実行する

研究側で毎回新しいExperiment・エージェントを生成します。

```python
from lobcore import run_experiments

# make_experimentは研究側の関数。引数に応じて新しいモデルを返す。
experiments = [make_experiment(seed=seed, rule=rule)
               for seed in range(10)
               for rule in ('price_time', 'pro_rata')]
results = run_experiments(experiments, threads=4)
```

結果は入力と同じ順序の `ExperimentResult` のリストです。`threads=1` はC++の
逐次実行を使います。各結果のメタデータ・完全なログ・最終状態ハッシュを比較できます。
全ジョブを終了または失敗まで処理してから、最も若い入力番号の失敗を報告します。
Pythonコールバックの例外は `RuntimeError('kernel N failed')` の `__cause__` に
元の例外とトレースバックを保持します。既存の `Experiment.run()` は従来どおり
元の例外型を返します。エージェントの失敗を検出するには `strict=True` を指定します。

同じExperiment・Agent・step関数（同じインスタンスの束縛メソッドを含む）を
複数の実験で共有するとエラーにします。別の呼び出しで実行中の同じモデルも拒否します。
関数のクロージャやグローバル変数まで自動分離することはできません。
履歴・乱数生成器・保存先・外部サービスの応答などは研究側で実験ごとに管理します。
同じオブジェクトを後で再実行しても、エージェントの学習状態等はリセットされません。

## Pythonエージェントとの境界

1. 呼び出し元がGILを保持した状態で、実験ごとの核・Agent・コールバックを準備します。
2. GILを解放し、C++のOpenMPループで各核を実行します。
3. Pythonエージェントを呼ぶ間だけ、そのスレッドがGILを取得します。
4. 全スレッドの終了後、呼び出し元がGILを再取得して結果を取り出します。

通常のCPythonではPythonの判断コードはGILを共有するため直列になります。
C++の取引所処理は並列ですが、Python呼び出しが多いモデルでの高速化は保証しません。
PythonのGILを解放するNumPy等の処理は別の挙動になり得ます。内部スレッドを使う
ライブラリと併用する場合は、必要に応じて `OPENBLAS_NUM_THREADS=1` 等を設定します。

実行中のKernelは自身のコールバックからだけアクセスできます。他の実行中の核への
アクセス、外部スレッドからの読み書き、再帰的な同一Kernelの実行を拒否します。
実行前に取得したRngハンドルも、値を引くたびに同じ所有権チェックを行います。
Pythonオブジェクトの保持・破棄と例外変換はGILを保持した状態で行います。
Pythonのメインインタープリタを対象とし、サブインタープリタやfree-threaded Pythonは
この変更の検証対象に含めません。

## 設定一覧から実行するサンプル

```sh
python python/examples/parallel_sweep.py \
  --factory sweep_model:make_experiment --jobs python/examples/sweep_jobs.json \
  --threads 4 --output work/sweep-openmp
```

JSONは実験生成関数へ渡すキーワード引数の配列です。研究側のモジュールを使う場合は
`PYTHONPATH` を設定し、`--factory my_model:make_experiment` を指定します。
関数は未実行のExperimentと新しいAgent／stepオブジェクトを返してください。
同梱モデルは単純な確率的発注例であり、実市場に較正したモデルではありません。

`--batch-size` は一度にメモリへ載せる実験数で、既定はスレッド数です。
バッチ内の全ログを回収・保存してから次へ進むため、実験数全体に比例した
ログメモリの保持を避けます。直接 `run_experiments` を使う場合は、呼び出し側で
同様にバッチへ分割してください。各実験は全ログをメモリに保持します。

出力先は新規ディレクトリに限定し、空でも既存のディレクトリは上書きしません。
入力番号に対応する `000000.loblog` 等へメタデータ付きログを保存し、全実験成功時のみ
`summary.json` に入力順の設定・ファイル名・16進状態ハッシュ・レコード数を記録します。
失敗時は非ゼロの終了コードとなり、生成段階なら実験番号、実行段階ならバッチ先頭番号と
バッチ内のKernel番号を表示します。完了済みログや `.tmp` が残る場合がありますが、
成功集計は作成しません。`--workers` は `--threads` の互換エイリアスです。

## 性能測定と検証

```sh
python -m pytest python/tests -q
cmake -S . -B build-rel -DCMAKE_BUILD_TYPE=Release \
  -DLOBCORE_ENABLE_OPENMP=ON -DLOBCORE_BUILD_BENCH=ON
cmake --build build-rel
./build-rel/bench/lobcore_ensemble_bench --benchmark_repetitions=3
```

Google Benchmarkでは、同じC++取引所ワークロードを1・2・4スレッドで比較します。
16個の独立した核に各4,000注文を入力し、核の生成と破棄を計測区間から除外します。
Pythonは含みません。研究モデルではPython呼び出し・準備・ログ保存も含めて
別途比較してください。以前のプロセス方式の測定値は、この方式の測定値には使えません。

参考測定（2026-12-10、macOS 26.3.1 arm64、Apple Clang 21.0.0、LLVM libomp
21.1.8、Release、`--benchmark_min_time=0.1s --benchmark_repetitions=3`）：

| スレッド数 | 3回の中央値 | 1スレッドに対する速度比 |
|---|---:|---:|
| 1（逐次参照） | 23.765 ms | 1.00 |
| 2 | 26.708 ms | 0.89 |
| 4 | 8.222 ms | 2.89 |

実行時のロードアベレージは2.23 / 3.35 / 3.19でした。2スレッドでは遅くなっており、
ワークロードと環境に依存する参考値です。Pythonエージェントを含む速度比ではありません。

テストでは逐次実行とのログ・状態ハッシュ・乱数列の一致、実際の複数スレッド実行、
重複入力、Pythonの例外伝播、共有モデルの拒否、実行中の核とRngのアクセス制御、
ログ保存と上書き防止を確認します。CIはOpenMP有効・無効をそれぞれ検証します。
CIのベンチマーク確認は各ケース1反復（`--benchmark_min_time=1x`）に固定し、
準備時間を計測から外す既存ケースでも反復数の自動調整で長時間化しないようにします。
性能比較には上記の反復測定を別途使用してください。

## GPU移植に向けて残る作業

今回の実装は**CPU上のOpenMP並列化**です。独立実験を並列処理単位に分ける基盤になりますが、
`parallel for` を `target` に置き換えるだけではGPUへ移植できません。

- Pythonコールバックはホスト側に残るため、観測と行動をまとめて受け渡す境界が必要です。
- 現在の可変長コンテナ、ポインタ、仮想関数、イベントキュー、動的ログを、デバイスで
  扱える配列・容量管理・メモリ配置へ整理する必要があります。
- ホストとデバイスのデータ転送、乱数ストリーム、ログの回収方式を設計し、CPU版との
  注文順序・結果一致と性能を検証する必要があります。

参考：[pybind11のGIL管理](https://pybind11.readthedocs.io/en/stable/advanced/misc.html)、
[OpenMP API仕様](https://www.openmp.org/wp-content/uploads/OpenMP-API-Specification-6-0.pdf)。
