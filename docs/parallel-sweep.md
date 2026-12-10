# 独立した市場実験をCPUで並列実行する

シード・配分規則・パラメータが異なる独立実験を、Python標準の
`ProcessPoolExecutor` で複数のCPUプロセスへ分配するサンプルです。
Pythonエージェントも各プロセスで実行するため、GILを共有しません。
一つの実験内のイベント順序、マッチング、乱数生成、公開APIは変更しません。
OpenMPやGPUへの移植は含みません。

## 実行

READMEの手順でPythonパッケージをインストール後、リポジトリ直下で実行します。

```sh
python python/examples/parallel_sweep.py \
  --factory sweep_model:make_experiment \
  --jobs python/examples/sweep_jobs.json \
  --workers 4 --output work/sweep-parallel

python python/examples/parallel_sweep.py \
  --factory sweep_model:make_experiment \
  --jobs python/examples/sweep_jobs.json \
  --workers 1 --output work/sweep-serial
```

`--workers 1` は親プロセスで逐次実行します。2以上は明示的な `spawn` で
ワーカーを起動します。Linuxでもforkに依存せず、実行済みの核やPythonの
コールバックを子プロセスに引き継ぎません。ワーカー数は実験数を上限とします。

出力先は新規ディレクトリに限定し、既存の空ディレクトリも上書きしません。
実験番号順の `000000.loblog` などに既存形式のメタデータと完全なログを保存します。
`summary.json` は入力順に、設定・ログファイル名・最終状態ハッシュ（16進文字列）・
レコード数を記録します。大きいログ配列は親へ転送しません。

全実験が成功した場合だけ `summary.json` を公開します。失敗すると終了コードは非ゼロで、
エラーには0始まりの実験番号と設定を表示します。完了済みのログや書きかけの
`.tmp` は調査用に残る場合がありますが、成功集計は生成しません。
実行中の他のジョブは終了まで待つ場合があります。再試行には別の出力先を指定します。

## 自分のモデルを接続する

JSONは実験を生成する関数に渡すキーワード引数の配列です。サンプルの
`sweep_model.py` は単純な確率的発注モデルであり、実市場に較正したモデルではありません。
研究モデルはimport可能なPythonモジュールに置きます。

```python
# my_model.py
from lobcore import Experiment


def make_experiment(*, seed, rule, end_time, **parameters):
    agents = make_fresh_agents(**parameters)  # 研究側で定義する
    return Experiment(seed=seed, rule=rule, end_time=end_time,
                      agents=agents, strict=True, agent_config=parameters)
```

```sh
PYTHONPATH=/path/to/research python python/examples/parallel_sweep.py \
  --factory my_model:make_experiment --jobs jobs.json \
  --workers 4 --output work/my-sweep
```

関数は毎回**未実行のExperimentと新しいエージェント／stepオブジェクト**を生成してください。
同じワーカーが複数実験を担当するため、グローバル変数にエージェント・履歴・
乱数生成器をキャッシュしないでください。関数は設定だけを受け取り、核や
エージェントそのものをプロセス間で受け渡しません。lambdaやノートブック内の
ローカル関数ではなく、`module:function` でimportできる関数を指定します。

乱数は明示したシードと `ctx.rng(component)` 等のストリームから取得します。
PID、実時間、ワーカー番号からシードを生成しないでください。
同じシードを制度間で揃える場合は、JSONに同じ値を指定します。
外生系列や介入前の一致など、比較実験の条件は実験側で定義します。
エージェント内の例外も失敗として検出するには `strict=True` を使用します。

モデルが自分でファイルを書く場合は、実験ごとに異なる保存先を設定してください。
NumPy等が内部で複数スレッドを使うモデルでは、必要に応じて起動前に
`OMP_NUM_THREADS=1 OPENBLAS_NUM_THREADS=1` 等を設定し、CPUの過剰利用を避けます。

## 検証と性能の判断

```sh
python -m pytest python/tests/test_parallel_sweep.py -q
```

テストは1・2・3プロセスで全ログファイル（メタデータを含む）と集計を比較し、
同じシードの再利用、異なる配分規則・パラメータ、子プロセス内での生成、
失敗時の終了コード、上書き防止を確認します。

プロセス起動・import・ログ保存の時間もかかるため、短い実験では逐次実行の方が
速い場合があります。表示時間は全ジョブの生成・実行・保存とワーカー起動／終了を
含みます（親の初回importと入力検査は含みません）。実際の研究ワークロードで
`--workers 1` と複数ワーカーを比較してください。
各実験は個別の核と全ログをメモリに保持するため、メモリと保存容量も考慮して
ワーカー数を指定します。これはスクリプト例で、インストール済み `lobcore` の
新しい公開APIではありません。
