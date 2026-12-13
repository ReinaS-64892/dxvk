# DXVK Quad Subdivision 実装設計

## 目的と最初の実装単位

VRChat の海面など、Unity の標準 Quad を巨大化して斜めから見たときに Radeon で報告されているちらつきを軽減する。仮説は、同じ面を小さい三角形に分けるとラスタライズ結果が安定するというもの。原因と効果は実機で未確認。

1. **先に細分化の効果を切り分ける。** Unity の D3D11 シーンに単位 Quad を置き、一つの Renderer のメッシュだけを原形・32×32・128×128で切り替える。まず頂点変形のない材質を使う。重なる面を除き、モデル変換、材質、深度設定、解像度、カメラ軌道を固定する。Radeon の GPU・ドライバ・DXVK 版、距離・視線角・スケールと、ちらつくフレームを記録する。手動細分化で改善しなければ、DXVK 自動置換の有効性は保留する。
2. **対象 draw を採取し、検出のみで通す。** 再現シーンと対象の海面について、API 呼び出し、IA、VS/PS、CB の更新・結合範囲、深度・色パス、左右眼の描画方式を採取する。Unity 側でスケールと姿勢だけを変えた対照を用意する。GPU キャプチャで分かる最終状態と、D3D11 呼び出しの記録で分かる更新方法を区別する。実物の記録がない間は合成 fixture で検出器と格子生成を進められる。対象の海面にヒットするという判断は記録が揃ってから行う。
3. **確認した一組の描画経路で置換する。** 下の契約を満たすプロファイルを登録し、元の draw と同じ位置で細分化メッシュを一度描く。Radeon の再現で効果を確認し、対象外理由の件数に基づいて対応範囲を広げる。

## 観察したコードと変更境界

| 調査した版 | 設計に使う事実 |
| --- | --- |
| 実装先 DXVK `19ed75f1` | `src/d3d11/d3d11_context.cpp` の DrawIndexed / DrawIndexedInstanced は BatchDrawIndexed に合流する。同関数は dirty binding を適用し、直前と同型の draw を CS chunk に追記する。入力 semantic の照合は `d3d11_device.cpp` の CreateInputLayout、元 DXBC の取得は `d3d11_shader.cpp` が入口。 |
| `/home/reina/old/qvfr/dxvk` の `2b7d9cdc` | `src/dxvk/dxvk_shader_ir.cpp` は Position 出力を識別する。`dxvk_qvfr_render.cpp` の final pre-raster stage に関するコメントと処理では、元の clip position を維持し viewport/scissor で写像する。この経路からモデル→ワールドの行列スロットは得られない。 |
| `/home/reina/dfr/dxvk` の `54010d54` | `git diff --name-only 0cfe0898...54010d54` では dxvk_context、graphics、shader、cmdlist、framebuffer、device_info、Vulkan loader、VRS 関連ファイル等に差分がある。D3D11 配下はこの差分の外にある。 |

検出・格子・キャッシュは新規の `src/d3d11/d3d11_quad_subdivision.{h,cpp}` にまとめる。既存コードの接点は D3D11 の draw、設定、必要なリソース情報と更新通知、同ディレクトリの meson.build に絞る。共有バックエンドの改造、シェーダー書き換え、新規 Vulkan 機能は要求しない。マージ前に両ブランチの merge-base から変更ファイルを再比較し、統合ビルドで QS と DFR の各 on/off を組み合わせて両眼と VRS の動作を確認する。

## どの draw を置換するか

設定案は `d3d11.quadSubdivision = 0|32|128`。0 が既定、値は一辺の分割数。不正値は無効として初期化時に一度だけ記録する。初版は明示的に有効にした D3D11 immediate context の直接 indexed triangle list を扱う。デスクトップ・眼ごとに draw を発行する VR 描画から始める。instanceCount=1、firstInstance=0、per-instance 入力なしを要求する。single-pass instanced stereo の二眼 draw、indirect、deferred、結合メッシュに埋まった大きな draw は初版の対象外。対象 VRChat シーンがこの範囲外なら診断でそれを示し、実機対応完了とはしない。

**形状の証拠。** indexCount=6 は候補の入口。IB の bind offset と firstIndex、16/32-bit index、符号付き baseVertex、各 VB の bind offset・stride・element offset を適用し、全読取範囲をオーバーフロー検査する。参照先がちょうど四頂点、非退化な二三角形、共有辺が対角線で逆向き、外周の winding が一貫していることを確認する。POSITION0 がローカル XY の (±0.5, ±0.5, 0) の四隅に一対一対応することを検査する（float32 の初期絶対許容差 1e-5）。UV0 はキャプチャで確認した単位正方形の対応、使用する法線・接線は確認した一定値とする。頂点番号、バッファ全長、三角形の列挙順は固定しない。D3D11 が確認できるのはプリミティブとの形状一致まで。シェーダーと変換の条件も必須とする。

**変換の証拠。** 初版は採取した VS バイトコードの完全一致をキーに、検証済みの ObjectToWorld の CB slot、変数の byte offset、行列の格納順と乗算規約を登録する。DXBC reflection に unity_ObjectToWorld が残る場合は型・サイズ・bind point を調査の出発点とする。名前が消えている場合は VS の POSITION から clip 出力までの積を追い、スケール・平行移動・回転を個別に変えたダンプでワールド変換の中間値を照合する。登録用の実値は実測してから加える。MVP しか得られない VS、動的添字、別インスタンス用の行列、意味が曖昧な四連続レジスタは unknown とする。FOV や眼の変更で推定スケールが変わるプロファイルは棄却する。

draw ごとに VS の現在の binding と範囲を解決する。CB の先頭は firstConstant × 16 bytes。そこに変数 offset を加え、必要な行列全体が有効範囲内か確認する。数学上の列ベクトル規約に変換した有限なアフィン行列 M に対し、四隅の二辺の方向 ex=(1,0,0,0)、ey=(0,1,0,0) を変換する。**max(length((M ex).xyz), length((M ey).xyz)) ≥ 100** を採用する。面内片軸だけ100倍でも対象。回転、負スケール、親の非一様スケールに対応し、平行移動と法線方向だけの拡大を除外する。面積ゼロの変換は除外する。[D3D11.1 の CB 範囲の単位](https://learn.microsoft.com/en-us/windows/win32/api/d3d11_1/nf-d3d11_1-id3d11devicecontext1-vssetconstantbuffers1)

**描画の意味。** 初版のプロファイルは VS と PS の組で承認する。位置と補間される varying が元の各三角形上でアフィンであること、定数属性が一定であることを命令列または対応ソースで確認する。頂点波変形、頂点テクスチャ参照、頂点ごとの非線形な照明や霧、SV_VertexID・SV_PrimitiveID 依存、UAV 副作用は対象外。海面の波が PS の法線・UV アニメーションだけなら候補になる。HS/DS/GS、stream output、wireframe、対象 draw を含む pipeline statistics query も除外する。深度 prepass と色パスで共有する面は両パスを採取し、深度比較による欠けがない組を承認する。

## バッファ内容と差し替えの寿命

- 初版のジオメトリは生成時の CPU 初期データを持つ immutable VB/IB に限定する。プロファイルに必要な入力 layout の semantic、slot、format、offset を CreateInputLayout 時に正規化して保持する。最初は使用属性が float32 の単一 per-vertex stream を扱い、他の形式は対象外理由を数える。元データの保持にはデバイス単位のバイト上限を設け、上限超過は元 draw に戻す。
- CB は対象 capture が使う CPU 更新経路を一つずつ実装する。初期データ・UpdateSubresource 系なら入力から所有コピーを取り、部分更新は byte 範囲単位で既知状態を合わせる。dynamic WRITE_DISCARD が必要なら Map 成功時に世代を更新し、有効な Map ポインタの寿命内で必要範囲を Unmap 時に採取する。書き込まれた範囲を保証できない更新は unknown。現行の immediate Unmap は通常 buffer を処理しないため、追跡対象専用の経路が必要になる。write-combined メモリ読み出しのコストも計測する。
- GPU copy、追跡できない更新、discard、共有・外部アクセス、deferred command list の再生で古い値を採用しない。初版は共有資源を除外し、再生など書き込み先を列挙できない境界で可変 CB の既知状態を一括失効させてよい。次の完全な既知更新で復帰する。draw は API 順序上の世代と binding から判定を確定し、CS 実行時に CPU ポインタを参照しない。GPU readback や draw ごとの同期は行わない。
- 元の二三角形をそれぞれ N 段の重心格子で分割する。共有対角線の頂点は同じ整数格子キーで一度だけ生成し、各子の winding と親の対角線を保持する。位置・UV・対応する可変 float 属性は親の三頂点から線形補間し、一定属性は元ビットを複製する。元 layout/stride で VB を作り、IB は R16_UINT。N=32 は 1,089 頂点・2,048 三角形・6,144 indices、N=128 は 16,641 頂点・32,768 三角形・98,304 indices。後者も最大 index は16 bitに収まる。
- デバイス所有の有限キャッシュで、元四頂点の使用属性・layout/stride・順序付き三角形・N が同一の格子を再利用する。キーは内容を直接比較する。行列値は格子のキーから外す。上限超過・割当失敗で部分的な bind を残さない。アップロードは DXVK 既存の初期化経路、実行中の寿命は所有参照と通常のコマンドリスト資源追跡に委ねる。
- BatchDrawIndexed で dirty binding 適用後、既存バッチへの追記前に候補を分岐する。全判定と確保が成功した場合に限り、独立した EmitCs に置換 VB/IB と元の slice/stride/index type の所有参照を捕捉する。同じコマンド内で一時 bind → drawIndexed（firstIndex=0、vertexOffset=0）→ 元の binding を復元する。D3D11 側の IA state に書き戻さず、前後の draw が置換をまたいでバッチ化されないことを確認する。対象外または失敗時は既存経路で元の draw を一回だけ発行する。

## 合否と引き継ぎ

| 確認項目 | 合格条件 |
| --- | --- |
| 検出 | 99.9/100/100.1 倍で対象が境界どおりに変わる。回転・鏡映・片軸拡大・法線のみ拡大、CB range offset、負の baseVertex、別対角線も確認。fullscreen quad、別 VS、部分更新後の未知行列、壊れた index は置換ゼロ。 |
| 格子と状態 | 32/128 で上記の頂点・index 数、全 index 範囲、巻き順、対角線上の UV 連続性を検査。通常→置換→通常を IA の再 bind なしで連続発行し、最後の draw、深度、カリング、左右眼の UV が基準と一致する。 |
| 実機 | 同じカメラ運動を記録し、元・手動格子・DXVK 格子を比較する。ちらつく画素や欠落フレームを海面領域で数え、静止時の輪郭と深度も比較。対象 draw の置換、手動格子と同傾向の改善、対象外部分の表示を確認する。 |
| 費用 | 同一シーンで無効・32・128 の CPU/GPU フレーム時間（中央値と p95）、置換数、キャッシュ使用量、初回生成時間を記録。無効時は追跡・生成ゼロ。128 は32の16倍の三角形を発行するため別々に評価する。 |

診断は明示的に有効化した集計で candidate、quad 一致、VS/PS 不一致、行列不明、倍率不足、未対応入力・状態、置換数を分ける。実機記録には設定、shader 識別子、照合した CB 範囲、倍率、分割数を添える。この設計時点では対象 VRChat draw の採取、Radeon での比較、DFR との統合実行は未実施。Sol の最初の成果物は再現条件と検出結果であり、その結果から本番対象のプロファイルを決める。

## 初版の設定と検証方法

既定は無効。VRChat で候補だけを見る場合は次の設定を使う。ログを有効にすると、形状が一致した VS/PS の元 DXBC 全体の SHA-1 と候補集計が出る。集計は候補4,096件ごととデバイス破棄時に出る。`instanced` は複数インスタンスまたは firstInstance 非ゼロ、`geometry_unknown` は初期データを確認できなかった VB/IB を含む。

```ini
d3d11.quadSubdivision = 32
d3d11.quadSubdivisionDiagnostics = True
```

置換には `DXVK_QUAD_ANALYSIS_PATH` の `verified-target` に対象の Plane analysis report を置く。実行時に VS・PS と形状のハッシュを照合し、モデル行列の位置を頂点シェーダーで確認する。

ジオメトリは初期データ付きの immutable VB/IB、単一の float32 ストリーム、POSITION0 と UV0 が必須。NORMAL0・TANGENT0 は使用する場合に一定であることを確認する。CB は初期データと CPU 側の UpdateSubresource 系を追跡し、重なる部分更新や隣接する部分更新を一つの既知範囲として保持する。離れた更新範囲は直近の範囲を採用する。Map 書き込みや GPU copy の後はその範囲を失効させ、deferred command list の再生時は可変 CB の世代を進める。CPU スナップショットはデバイスあたり32 MiB、分割メッシュは最大64件かつ64 MiB。

`tests/quad_subdivision.cpp` はウィンドウを作らずに Wine または Windows 上の D3D11 で実行できる。Windows x64 DLL をビルドする場合は、リポジトリ直下で次を実行する。

```sh
git submodule update --init --recursive
meson setup build-qs --cross-file build-win64.txt --buildtype=release
ninja -C build-qs src/d3d11/d3d11.dll src/dxgi/dxgi.dll
x86_64-w64-mingw32-g++ -std=c++17 -O2 -static tests/quad_subdivision.cpp \
  -o build-qs/quad_subdivision.exe -ld3d11 -ld3dcompiler
```

EXE と DLL 2本を同じディレクトリに置く。先に `wine ./quad_subdivision.exe --dump-shaders` を実行し、`sha1sum quad_vs.dxbc quad_ps.dxbc` の値をプロファイルに使う。CB スロットとレイアウトは `2,16,rows`。設定を0・32・128に切り替え、`WINEDLLOVERRIDES='d3d11,dxgi=n' wine ./quad_subdivision.exe` を実行する。中心ピクセルの色と、pipeline statistics query 内で三角形が2枚のままであることを検査する。対象 draw は11件、置換は4件が期待値。

## Steam での VRChat 診断

GE-Proton11-12 の x64 `d3d11.dll` と `dxgi.dll` を同じ QS ビルドの DLL に差し替える。Steam のツール ID と表示名は `GE-Proton-QS` とし、GE の `version` を保持する。ワークスペース直下の `GE-Proton-QS` には診断用 `qs-diagnostics.conf` と、差し替えた DLL の SHA-256 を含む `qs-build.json` が入る。

Steam を終了してからツールへのリンクを作り、Steam の再起動後に VRChat の互換性ツールとして `GE-Proton-QS` を選ぶ。

```sh
ln -s /home/reina/dxvk-qs/GE-Proton-QS ~/.steam/root/compatibilitytools.d/GE-Proton-QS
```

VRChat の起動オプションで診断を有効にする。Wine 上の Windows パスとして `Z:/` を使う。

```sh
DXVK_CONFIG_FILE=Z:/home/reina/dxvk-qs/GE-Proton-QS/qs-diagnostics.conf DXVK_LOG_LEVEL=info DXVK_LOG_PATH=Z:/home/reina/dxvk-qs/GE-Proton-QS/logs %command%
```

対象の海面を表示した後、VRChat を通常終了する。ログの `D3D11 quad subdivision` 行で候補数と対象外理由を確認する。初回の診断設定ではプロファイルが空なので、置換数の期待値は0。プレイヤーの描画方式、メッシュと行列の配置、DXBC を照合できた組を登録してから32と128を比較する。

## VRChat 初回ログからの診断更新

RTX 3060 の初回ログの最終集計は候補114,688件、対象外96,619件、ジオメトリ不明18,069件、形状一致0件。最初にジオメトリ不明として記録された組は VB・IB とも `D3D11_USAGE_DYNAMIC`。ログは累積値なので、その組と後半の海面を関連付ける証拠はまだない。

診断が有効なときは、immediate context の WRITE_DISCARD と Unmap を経た動的 VB/IB について、既存の CPU マッピングから候補 draw が参照するバイトを調べる。既知の世代に対する WRITE_NO_OVERWRITE も観測する。GPU copy、DiscardResource、外部公開、deferred command list の再生などで観測可能な範囲を失効させる。動的ジオメトリは診断専用で、プロファイルが一致しても元 draw を発行する。

`mapped_geometry` は動的マッピングを参照できた候補数、`dynamic_quad` はそのうち形状が一致した件数。比較のため、従来の `unsupported` 集計を描画状態・レイアウト・属性に分けた。形状一致ログには候補の通し番号、VS/PS のダンプ名、VS の定数バッファ範囲も含める。

合成テストは `--probe-dynamic` を指定すると、動的 VB/IB の WRITE_DISCARD、WRITE_NO_OVERWRITE、command list 再生による失効、再マップによる復帰を検証する。診断を有効にしてプロファイルを指定した場合、追加した4 draw のうち `dynamic_quad=3`、`geometry_unknown=1`、全体の置換件数は4件。

RTX 3060 の2回目のログは候補81,920件、動的ジオメトリを読めた6,954件、属性で対象外になった69,669件、形状一致0件。最初のジオメトリ不明の組は VB/IB とも `D3D11_USAGE_DEFAULT`。

診断時の `position_quad` は、UV・法線などの検証を省き、POSITION0 とインデックスだけでローカル XY の単位 Quad と一致した数。float32 の POSITION0 の先頭3成分を読み、他の属性が別ストリームにある場合にも判定する。 `position_checked` と `position_unknown` は位置の判定を試せた数とバッファ内容が不明だった数。診断用に64 KiB 以下の DEFAULT VB/IB の初期データと CPU 更新を保持する。GPU 書き込みが可能なバッファは除外する。DEFAULT ジオメトリと POSITION0 のみの一致は置換に使わない。

合成テストの `--probe-position` は DEFAULT バッファの初期データと UpdateSubresource、別ストリームを使ったレイアウトを含む。診断とプロファイルが有効な場合の期待値は `position_quad=14`、`default_quad=1`、`replaced=4`。

## 対象面を非表示にする診断

`quadSubdivisionDiagnostics = True` と `quadSubdivision = 32` を有効にした上で、`d3d11.quadSubdivisionHide` に `VS_SHA1,PS_SHA1` を指定すると、対応する位置一致 draw を省く。複数組はセミコロン区切り。`all` は位置が一致した全候補を対象にする。サイズの判定に使う行列や置換プロファイルの登録は不要。非表示にした draw は `hidden` に集計し、組の初回記録には `hidden 1` が付く。同じシェーダーの組で描画される他の単位 Quad も対象になる。

GE-Proton-QS には、ツクヨミを表示した回の後半で初出だった4組を指定した `qs-hide-late-quads.conf` と、全位置一致を対象とする `qs-hide-all-quads.conf` を用意する。通常設定と比較する場合は、起動オプションの `DXVK_CONFIG_FILE` を `qs-diagnostics.conf` に戻す。

合成テストの `--expect-hidden` は、位置が一致した14件の中心画素がクリア色になり、残り3件（パイプライン統計クエリ、複数インスタンス、バッファ観測の失効）の中心画素が描画されることを検証する。

## 確認済みシェーダーのキャプチャ

ツクヨミでは A2-1 のみを非表示にしたときに問題の面が消えた。該当する VS の SHA-1 は `e1e88566f2727c5ed38e9f1e2a1d18ef176a9190`、PS は `3b9733995bfdc48ffdd13cc1323351a06d2cd8bb`。VS は b0〜b6 に動的 CB を結合していた。この記録で非表示に十分なシェーダーの組は特定できた。モデル→ワールド行列の位置と用途は DXBC と定数バッファの値を照合して確認する。

`d3d11.quadSubdivisionCapture` に `VS_SHA1,PS_SHA1` を指定し、`DXVK_QUAD_CAPTURE_PATH` を既存ディレクトリに設定する。この組の DXBC をシェーダー生成時に保存する。位置が一致する draw から、VS に結合した CB の有効範囲を1秒に最大1回採取し、デバイスごとに16枠を順に上書きする。各 CB は最大16 KiB。ファイル名とスロット、firstConstant、サイズはログに記録する。書き込み範囲を保証できない動的バッファの内容は、行列を調べるための診断サンプルとして使用する。

同梱の `qs-capture-tsukuyomi.conf` は非表示を解除した状態で、この組だけを採取する。合成テストの `--probe-capture` では既知の動的 CB を b2 に結合し、`firstConstant=16` から始まる256バイトと元 DXBC を確認できる。

## ツクヨミの置換プロファイル

取得した VS の命令列は `b2[0..3]` の4列でローカル位置をワールド位置に変換し、続けて `b3[17..20]` でクリップ座標に変換する。`b2[0..3]` は16サンプルですべて同じで、面内2軸は約1,500倍。`b3` の当該範囲は10通りに変化した。VS の法線・接線の正規化は、元 Quad で一定の属性にだけ適用される。PS で使う可変入力の補間は linear で、確認した命令列に UAV や PrimitiveID の使用はない。

この組の承認には、配布物の `qs-tsukuyomi-water.conf` または同じ VS・PS の解析レポートを `verified-target` に置く。`qs-distance.conf`、`qs-tsukuyomi-10m.conf`、`qs-tsukuyomi-1m.conf` は分割粒度を選ぶ起動設定。

## ワールド空間で約10 mの格子

`d3d11.quadSubdivision = 10m` は、検証済みのモデル変換で求めた面内の長辺を10 mで割り、切り上げた数を一辺の分割数に使う。たとえば1,500 mなら150分割で、45,000三角形になる。現行の二三角形の分割と同じ対角線・頂点属性を保つため、短辺にも同じ分割数を適用する。32・128 の固定設定と、100倍以上という置換の入口も引き続き使える。

一辺の上限は512。診断の `adaptive_capped` は上限に達した置換回数を示し、`longest grid side` は生成した格子の推定長辺を示す。65,536頂点を超える格子は内部的に32ビットのインデックスを使う。キャッシュは格子の分割数もキーに含め、既存のデバイスあたり64 MiBの上限内で再利用する。

`--probe-adaptive` は1,500 m、3,000 m、6,000 mの面を用意し、150分割・300分割・512分割の上限とインデックス形式の切り替えを確認する。1,500 mを再描画し、新しいメッシュの生成を要さず再利用されることも確認する。

## 1 m の格子と分割上限

`d3d11.quadSubdivision = 1m` では、モデル変換で求めた長辺を1 mで割って切り上げる。既定の上限は一辺2,048分割。10 mの既定上限は従来どおり512分割。可変分割の上限は `d3d11.quadSubdivisionMaxSubdivisions` で1〜2,048の範囲に設定できる。

ツクヨミの約1,500 mの平面では約450万三角形、頂点ストライド48バイトの場合は置換の頂点・インデックスバッファで約155 MiBになる。上限を512より高くした可変設定では、メッシュキャッシュの予算をデバイスあたり320 MiBにする。診断ログには起動時の格子サイズと上限、初回置換時の実測スケールと `longest grid side`、上限で丸めた件数の `adaptive_capped` が出る。

Radeon RX 6700 XT の提供ログは10 m用設定を読み込んだ一方、実行中の DXVK は DFR の `54010d54d3a41e00` だった。このログから QS の置換やちらつき改善の有無は判定できない。再検証では Steam の互換性ツールとログの DXVK コミットを確認する。

## バックグラウンドでの自動判定

`d3d11.quadSubdivisionAnalyze = full` で自動プロファイル判定を有効化する。`d3d11.quadSubdivision = 0` と組み合わせると解析専用になる。`DXVK_LOG_LEVEL=info` で結果を確認できる。`DXVK_QUAD_ANALYSIS_PATH` を指定すると候補ごとの `.conf` が作成され、実行中に下記のディレクトリ間で移動できる。

D3D11 フロントエンドは、従来の厳しい形状・入力・状態の検査に合格した draw に対して、有効な VS 定数バッファ範囲から最大1 KiBずつ所有コピーを取る。サンプルは VS/PS の組あたり最大毎秒1件、デバイスあたり10 msに1件まで。16件のキューが埋まった場合やロックを即座に取得できない場合は次回に回す。ワーカーは DXBC と定数の所有データだけを扱い、D3D11 context や現在の GPU バッファを参照しない。CPU 保持する DXBC はデバイスあたり64 MiB、1本あたり128 KiBを上限とする。

初版は列ベクトルの4連続レジスタによる2段の変換を命令列から追う。前段が POSITION0 を変換し、後段が結果を SV_Position に渡すことを確かめる。同じスロットに並ぶモデル行列と逆行列を実データで照合する。サイズが100以上の候補について、VS の出力が検証済み属性に対してアフィンであることと、PS が対応済みの補間・命令を使うことを確認する。MVP のみ、別形式の行列積、頂点変形、未知の属性やシェーダー命令は診断で保留する。RDEF による名前解決と多三角形メッシュは現段階の検出対象外。

ツクヨミの取得済みDXBCと動的CBで、`b2[0]` と約1,500 mを自動特定して候補を保存できた。逆行列を破損した対照と、PS が PrimitiveID を読む対照では候補を生成しなかった。合成の通常描画では解析有効時のチェックサムが既存の比較画像と一致した。他のワールドでの検出範囲と、異なる深度パスにまたがる描画の妥当性は実機で確認する。

## 原点からの距離で分割するモード

`d3d11.quadSubdivision = distance` で有効になる。承認済みの描画について、VS のモデル変換からワールド座標を求め、ワールド原点からの距離で分割する。モデル変換は頂点シェーダーの変換パターンから特定し、後段の座標変換を認識できない場合も、隣接する逆行列で確認できれば使う。

| 原点からの距離 | 目標の辺長 |
| --- | --- |
| 100 m 以下 | 10 m 以下 |
| 100 m 超から 1,000 m 以下 | 100 m 以下 |
| 1,000 m 超から 10,000 m 以下 | 1,000 m 以下 |
| 10,000 m 超から 100,000 m 以下 | 10,000 m 以下 |
| 以降 | 距離が一桁伸びるごとに辺長も10倍 |

同じ Quad の原点に近い部分を細かく、遠い部分を粗くする。長い辺で囲まれた内側も細かくできるよう、原点から辺の最近点までの距離からその辺の長さを引いて距離帯を選ぶ。共有辺は両側で同じ位置で分割する。モデル変換とジオメトリが同一なら、カメラが移動しても完成済みのメッシュを再利用する。メッシュ生成、GPU バッファの作成、アップロードの完了待ちはワーカーで行い、公開まで元の draw を使う。固定格子用の `quadSubdivisionMaxSubdivisions` はこのモードには適用されない。

インスタンス描画ではインスタンス数、開始インスタンス、インスタンス単位の入力ストリームを引き継ぐ。承認済みの描画が入力レイアウトや変換の条件を満たさない場合は `D3D11 quad distance: skipped verified draw` に理由とシェーダーハッシュが出る。

承認済みの距離分割では、32ビット・16ビット浮動小数点と、各成分が8ビット・16ビットの正規化属性を補間する。整数や未対応形式の属性は補間重みが最も大きい元頂点の値を使う。頂点属性が複数スロットに分かれていても同じ頂点列として分割し、各スロットへ元のストライドで再結合する。読み取れない頂点バッファがある場合は元の描画を使う。完全解析では、置換した描画の属性セマンティクス・DXGI 形式・補間方法を `vertex inputs` に記録する。
位置以外の未結合スロットと、ストライド 0 で一定値を供給するスロットは元のバインドを使う。分割用バッファのストライドを超える入力は、参照する属性が収まる範囲に詰め直す。

## プロファイルを実行中に切り替える

`DXVK_QUAD_ANALYSIS_PATH` を指定すると、QS は指定先と下記の4ディレクトリを作成し、約250 ms間隔で状態を確認する。分割対象を描画に反映するには `distance` や `10m` などの分割モードを選ぶ。解析が `off` の場合、パスを指定したときは `verified-target` のプロファイルで分割対象を照合する。

| ディレクトリ | `.conf` ファイルを置いたときの動作 |
| --- | --- |
| `verified-target` | ファイル内のプロファイルを分割に使用する |
| `debug-hide` | 同じシェーダーの組に一致する位置 Quad を非表示にする |
| `suggestion` | 解析で得た候補を保存する。ここに戻すと、同じ組の分割と非表示が解除される |
| `verified-untarget` | 確認済みの対象外を保管する。描画への作用は `suggestion` と同じ |

解析が出力した Plane analysis report はそのまま移動できる。承認は VS・PS、形状、モデル行列の位置が一致する描画に適用する。同じレポートを `suggestion` や `verified-untarget` に戻すと解除される。

以前の `verifid-target` は `verified-target` に移行する。両方が存在する場合は、新しいディレクトリに同じ組のファイルがないものに限り、旧ディレクトリに残ったプロファイルを読み込む。

## 平面の解析モード

| `d3d11.quadSubdivisionAnalyze` | 調べる形状 | 距離分割と併用する設定 |
| --- | --- | --- |
| `off`（既定） | 承認済みプロファイルの照合のみ | `qs-distance.conf` |
| `primitive` | Unity Quad と Unity Plane | `qs-distance-primitive.conf` |
| `full` | 標準プリミティブ、任意の連結平面、分割プロファイル候補 | `qs-distance-full.conf` |

標準プリミティブは、ローカル XY の 1 × 1 m の Quad（2三角形、4格子点）と、ローカル XZ の 10 × 10 m の Plane（200三角形、121格子点）を、座標と各セルの三角形の組み合わせで照合する。モデル変換を確認できた場合はワールド空間での幅と最長辺を記録する。ローカル形状だけ確認できた場合も候補を出す。

完全解析は、直接描画する三角形リストとストリップから `POSITION0` の連結平面を検出する。三角形の頂点順と法線の向きに関係なく、共有辺と頂点の同一平面性で連結を判定する。ワールド空間での幅が100 m以上の平面を報告する。モデル変換が読めない場合もローカル座標で平面を検出し、`-local.conf` として報告する。ワールド寸法が不明な描画にはメートル単位の下限を適用しない。複数三角形の描画では、孤立した三角形だけの候補を除く。モデル変換は、頂点シェーダーの投影まで追跡できるものと、定数バッファ内の隣接する逆行列との積で検証できるものに対応する。

ジオメトリシェーダー付きの描画は入力メッシュを解析する。`full` は隣接情報付き三角形の主三角形と、テッセレーションで使う3点以上のパッチ制御点も調べる。計測値はシェーダー実行前の形状を表す。これらのレポートを `debug-hide` に移すと元の描画全体を非表示にできる。`verified-target` と `distance` を使うと、HS・DS を使う3制御点パッチをローカル座標で分割し、新しいパッチを元の HS・DS に渡す。手動サイズと分割幅は入力パッチに適用される。パッチ番号やパッチごとのテッセレーション結果に依存するシェーダーでは、元の描画から見た目が変わることがある。他のパッチ形式や GS 付きの描画は照合結果をログに出し、元のパイプラインで描画を続ける。

`DXVK_QUAD_ANALYSIS_PATH` を指定すると、標準形状は `suggestion/unity-quad-*.conf` または `suggestion/unity-plane-*.conf`、汎用平面は `suggestion/plane-*.conf` にハッシュと計測値を保存する。すべての解析レポートを `debug-hide` に移動できる。解析モードの実行中にシェーダーと形状が一致する描画全体を非表示にする。`verified-target` に置くと分割を承認する。標準 Quad、標準 Plane、汎用平面の各レポートを `distance` で処理する。混在する描画は検出した連結平面を分割し、他の三角形を元の形のまま含める。頂点データが取得できない場合は元の描画を続け、見送った理由をログに出す。モデル変換が不明な場合は、モデル原点からの距離で分割する。手動ワールドサイズがなければ、原点近くの目標辺長が元の最長辺の1/8になるようにモデル座標の単位を換算する。距離分割したメッシュを初めて使ったときは `D3D11 quad distance: using` がログに出る。

標準形状のサンプリングは Quad と Plane それぞれ最大75 msに1回。ワーカーにはサンプルで参照された最大600頂点の座標だけを渡す。形状判定とファイル出力はワーカーで行う。

従来の `True` は `full` と同じ。新しいキーを省略した場合は従来の `quadSubdivisionAnalyzePlanes = True` も使用できる。

## ワールド寸法が不明な平面の手動設定

モデル変換が不明な場合、`verified-target` のレポートに以下の値を指定するとモデル座標をメートルに換算できる。レポートの変更は実行中に反映される。

```text
# Manual world size (m): 1500
```

`Manual world size (m)` は分割する平面のローカル境界箱の対角線に割り当てる実寸。換算した座標でもモデル原点を基準とし、原点付近は10 m、遠方では距離帯に応じた辺長で分割する。既存レポートの `Manual split size (m)` は読み飛ばす。

承認済みレポートに `# Use model origin: true` を入れると、モデル変換を取得できる場合もモデル原点を使う。手動ワールドサイズを指定していればその大きさに換算し、省略時は取得したモデル変換の倍率を使う。指定なしではワールド変換を取得できた描画にワールド原点を使う。

分割メッシュが予算を超えた場合は元の描画を使い、ログに指定した実寸、生成途中の三角形数、予算、VS・PS ハッシュを出す。

## Manager IPC

解析の有効・無効はプロセス起動時の `DXVK_QS_ANALYSIS=1` または `DXVK_QS_ANALYSIS=0` で指定する。未指定時は既存の DXVK 設定を使う。

Manager は `/dev/shm/vrchat_qs/control` に `RSQS2 <mode> <distance> <session-id>` を送る。mode は 1（primitive）または 2（full）、distance は 0 または 1。mode の切り替えは起動時に解析を有効にした場合に適用する。解析が有効な間は両モードに共通のジオメトリとシェーダー情報を保持し、モード変更で解析ワーカーやバッファ追跡を作り直さない。QS はセッションの `analysis-status` に `RSQS2 <mode>` を返す。0 は無効、1 と 2 は現在のモード。

Wine では既定で `Z:\dev\shm\vrchat_qs` を使い、`DXVK_QS_IPC_PATH` で上書きできる。DXVK は100 msごとに確認し、Manager の更新が3秒途切れると Manager の距離分割とプロファイルを解除する。解析は起動設定で続ける。

セッション内の `profiles` は、先頭に `V`（分割対象）または `H`（一時非表示）を付けた既存の Plane analysis report を `0x1e` で区切る。非表示は解析中だけ適用する。解析候補は同セッションの一時ディレクトリ `suggestion/` に返す。ユーザーが承認したレポートを設定ディレクトリに保存するのは Manager の役割。

解析を使う場合はアプリの起動前に有効にする。QS 全体が無効な間に作られたシェーダーやバッファの情報は保持されない。

### GPU バッファの非同期読み戻し

承認済み距離分割の描画に一致し、CPU 側で必要な範囲を読めない場合に限り、GPU から読み戻す。インデックス範囲を先に読み、実際に参照する頂点の範囲を求める。元の描画はコピー完了まで継続し、取得したデータの形状ハッシュが承認済みレポートと一致した場合に分割を行う。

読み戻し対象は CPU 側から変更を追跡できる頂点・インデックスバッファ。描画あたり最大4,096要素を調べ、コピーは範囲あたり1 MiB、同時に保持する範囲は16件まで。バッファの変更を検出した場合は古いコピーを再利用しない。ログの `queued asynchronous GPU geometry readback` は読み戻しの予約、`quad distance: using` は分割後の描画を示す。
