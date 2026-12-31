# spell-lsp（NeoVim 連携）

spell の言語サーバー `spell-lsp` を NeoVim で使うための連携物です。
診断、ホバー、意味ハイライト、補完、シグネチャヘルプ、インレイヒント、修正案（quickfix）、
計算量の codeLens、定義ジャンプ、ハイライト・参照・改名、ドキュメントシンボルに対応しています。
Helix の設定例は `docs/editor.html` にあります。

## ビルドと配置

```sh
cd src
make            # spell と spell-lsp ができる
```

`spell-lsp` と `prelude.sp`、標準ライブラリの `std/` は **同じフォルダに置いて** PATH の通った場所へ
コピーしてください（コンパイラ本体と同じく、prelude と `std/`（`std/core.sp` など）は実行ファイル相対で探します）。
`std/` が無いと、すべての文書で標準ライブラリが見つからないエラーが出ます。

```sh
cp src/spell-lsp src/prelude.sp ~/.local/bin/
cp -r src/std ~/.local/bin/        # prelude.sp が読み込む標準ライブラリ
```

## NeoVim の設定

### NeoVim 0.11 以降（`vim.lsp.config` / `vim.lsp.enable`）

`init.lua` にこの 2 行を書きます。

```lua
vim.opt.runtimepath:prepend('/path/to/spell/tools/neovim')
vim.lsp.enable('spell')
```

このフォルダを `runtimepath` に入れると、サーバーの設定（`lsp/spell.lua`）・ファイルタイプ検出
（`ftdetect/`）・構文ハイライト（`syntax/`）・字下げ（`indent/`）がまとめて読まれます。
`lsp/spell.lua` はインレイヒントと codeLens を有効にし、意味ハイライトのリンクも張ります。
推論型のヒントも出すときは、`vim.lsp.enable` の前に上書きします。

```lua
vim.lsp.config('spell', {
  init_options = { inlayHints = { types = true } },
})
```

### `vim.lsp.start` を使う場合

下の 1〜3 を設定します。上の 2 行とはどちらか一方を使ってください（両方だとサーバーが 2 つ起動します）。

1. ファイルタイプ検出: `ftdetect/spell.vim` を自分の `runtimepath` 配下の
   `ftdetect/` へコピーするか、`spell-lsp.lua` の冒頭にある
   `vim.filetype.add` の形で `*.sp` を登録します。
2. サーバー起動: `spell-lsp.lua` の中身を `init.lua` 等へ貼ります。
   `FileType spell` で `vim.lsp.start` により `spell-lsp` が起動します。
   インレイヒントは `vim.lsp.inlay_hint.enable(true)` で有効にします。
3. インデント: `indent/spell.vim` を自分の `runtimepath` 配下の `indent/` へ
   コピーします。`:` 形式・`{}` 形式のどちらのブロックでも、開いた行の
   次行が1段下がり、`}` / `else` / `elif` / `|` の行で1段戻ります。

## 動作

- ファイルを開く・編集するたびに全文をチェックし、見つかったエラーを
  すべて `publishDiagnostics` で表示します（上限50件）。
- 構文エラー・型エラーの両方が対象です。位置情報のあるエラーは該当箇所に、
  ないものはファイル先頭に出ます。
- チェックは子プロセスで実行されます（コンパイラの状態を持ち越さないため）。
  編集が続けて届いたときは、同じ文書の古い版を飛ばして最新の版だけを解析します。
  1 回の解析は 5 秒で打ち切り、1 行目に「解析が時間切れになりました」を出します
  （環境変数 `SPELL_LSP_TIMEOUT_MS` でミリ秒単位に変えられます）。
- 診断の列は、クライアントが `initialize` で交渉した位置エンコーディング
  （UTF-16、または `positionEncodings` に `utf-8` があればバイト単位）に合わせます。
  日本語や絵文字を含む行でも、下線は正しい位置に出ます。
- 自作モジュールの相対 `import` は、サーバーの起動ディレクトリではなく
  **開いている文書のあるディレクトリ** を基準に解決します。
  解決できない `import` は、その `import` 文の行に出ます。
- `prelude.sp` や `std/*.sp`（標準ライブラリ）自身を開いて編集しても、
  組み込みの標準ライブラリと二重定義にならず、本文のエラーだけが出ます。

## ホバー

Markdown で関数・メソッドの署名と `#[doc]` の説明、変数・フィールドの型、クラスの概要を表示します。
`print` や `max` などの組み込みには標準ライブラリ文書の説明を表示します。ユーザー定義の関数には
最悪計算量を1行で表示します。ホバーと意味ハイライトは、編集時に作った解析結果を再利用します。

## 補完とシグネチャヘルプ

`.` の後では、受け手の型に応じてフィールドとメソッドを提案します。メソッドチェーンの途中でも使えます。
識別子の補完では、スコープ内の変数、関数、クラス、標準ライブラリ、キーワードから候補を出します。
呼び出しの `(` や `,` では、関数・メソッド・コンストラクタの署名を表示し、現在の引数を示します。
署名には `ro`・`rw` と、`print` の `sep`・`end` などの既定値が表示されます。

## インレイヒント

呼び出しで `rw` 渡しになる引数の前に `rw` を表示します（記号形の `&` は使いません）。
束縛の初回と `:=` には推論型を表示できます。既定は `rw` だけが有効で、
`initializationOptions` か `workspace/didChangeConfiguration` の
`{"inlayHints": {"rwArguments": true, "types": false}}` で切り替えます。

## 修正案と計算量

次の診断には修正案（quickfix）を返します。

| 診断 | 修正案 |
|---|---|
| 関数内で `rw` 宣言なしにグローバルを変更した | 関数の先頭に `rw name` を追加 |
| 無印の引数の要素を書き換えた | 仮引数を `rw name` にする／`name := name` を挿入 |
| 未定義の名前に綴りの近い候補がある | 候補へ置き換える |
| 未使用の変数 | `_name` へ改名 |

参照クラス（`value class` でないクラス）のインスタンスを受け取る引数では、`name := name` が
コピーにならないので `rw` にする案だけを出します。

各 `def` の上には codeLens で最悪計算量を表示し、実行すると内訳を出します。
トップレベル実行文のある文書では、最初の実行文の行にファイル全体の見積もり
（`全体: 最悪 O(…)`。そこから呼ぶ関数を含む）も出ます。定義だけのファイルと、
トップレベル実行文の無い `def main()` だけのファイルには出しません（後者は `def main` の行が全体を表します）。
`@@` の上の見積もりは 1 ケース分なので `ケースごと:` を付け、ケース数を掛けた `全体:` と区別します。

## 定義ジャンプ・参照・改名・アウトライン

定義ジャンプは利用者のコードと import したモジュールのほか、`prelude.sp` と `std/` の実ファイルにも飛びます。
ハイライト・参照・改名は開いているファイルの中だけが対象です。改名は書き換えた本文を解析し直し、
名前の指す先と診断が変わらないときだけ編集を返します。std / prelude と別ファイルの定義は改名できません。
型パラメータと enum の変種は対象外で、定義の本文を持たない組み込み（`print` など）には飛べません。
ドキュメントシンボルは本文から直接作るので、型エラーや入力途中の構文エラーがあっても返します。

## 意味ハイライト（step 141）

`textDocument/semanticTokens/full` で、識別子の意味ごとに色分けするための
トークンを返します。対応表（サーバーの返す種別 → NeoVim 側のリンク先）は
`spell-lsp.lua` が設定します:

| 対象 | 種別 | リンク先 |
|---|---|---|
| クラス名（定義・使用） | `class` | `@type` |
| 組み込み型・注釈位置の型名 | `type` | `@type` |
| 関数（定義・呼び出し） | `function`（定義は修飾子 `declaration`） | `@function` |
| メソッド（定義・呼び出し） | `method`（定義は修飾子 `declaration`） | `@function.method` |
| 引数 | `parameter` | `@variable.parameter` |
| ローカル変数 | `variable` | `@variable` |
| フィールド（`self.x` の x 等） | `property` | `@property` |
| `self` | `variable` + 修飾子 `selfRef` | `@variable.builtin` |
| コメント | `comment` | `@comment` |

キーワード・文字列・数値・演算子は対象外で、従来の構文ハイライト
（`syntax/spell.vim`）のままです。フォールバック側でもコメントは
`@comment` へリンクするよう揃えてあります。

- 定義位置はトークン列から、 使用位置は型検査後の解決結果から拾います。
  コンパイルエラーのある文書でも、拾えた分（コメント・定義位置など）
  だけを返し、サーバーは落ちません。
- 列の単位は LSP 標準の UTF-16 です。クライアントが
  `positionEncodings` で `utf-8` を提示した場合はそちらに合わせます
  （診断・ホバーの列も同じ単位です）。

## 制限事項

- 同期方式は Full（全文送信）です。
- 診断は最大50件までです。
- 未定義変数の読み取りも診断します（step 144）。複合代入（`x += 1`、`x++` など）の
  対象は読み＋書きとして扱い、他に束縛が無ければ未定義として出します
  （step 147 以降はコンパイラ本体でもエラーになります。LSP 側の走査は、型検査が
  失敗する文書でも診断を出すための補完として残っています）。
- 未使用変数（束縛されたのに一度も読まれない変数）は警告として出します（step 148）。
  対象はローカル変数・グローバル・ループ変数で、引数と `_` で始まる名前は対象外です。

## 動作確認

```sh
python3 tools/neovim/lsp_smoke.py [spell-lsp のパス]
```

サーバーを起動して JSON-RPC を流し、正常系・型エラー・構文エラー・
修正で診断が消えること・shutdown/exit を確認します。意味ハイライトの
検証（色見本プログラムに対する種別の対応・日本語コメントの列）も含みます。
失敗があれば終了コード 1 で終わります。`python3 tests/run.py tools:lsp-smoke` でも
実行でき、全件テスト（`tests/cases/tools.test`）に登録されています。
診断の列（utf-8 / utf-16）・ホバー・標準ライブラリを開いたとき・相対 import・
時間切れと連続編集、解析キャッシュ、補完、シグネチャヘルプ、インレイヒント、修正案、codeLens、
ナビゲーション、ドキュメントシンボルは `python3 tests/run.py tools:lsp` でまとめて確認できます。

構文ハイライトの文字列の色付けは `python3 tools/neovim/syntax_smoke.py`
（`python3 tests/run.py tools:neovim-syntax`）で確認します。
字下げは `python3 tools/neovim/indent_smoke.py`
（`python3 tests/run.py tools:neovim-indent`）で確認します。
0.11 以降向けの `lsp/spell.lua` は `python3 tools/neovim/lsp_config_smoke.py`
（`python3 tests/run.py tools:neovim-lsp-config`）で確認します。
