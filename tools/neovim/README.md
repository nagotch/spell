# spell-lsp（NeoVim 連携）

spell の言語サーバー `spell-lsp` を NeoVim で使うための連携物です。
対応範囲は **診断（エラー表示）** と **意味ハイライト（semantic tokens、step 141）** です。
補完・ホバー・定義ジャンプ等は未対応です。

## ビルドと配置

```sh
cd src
make            # spell と spell-lsp ができる
```

`spell-lsp` と `prelude.sp` は **同じフォルダに置いて** PATH の通った場所へコピーしてください
（コンパイラ本体と同じく、prelude は実行ファイル相対で探します）。

```sh
cp src/spell-lsp src/prelude.sp ~/.local/bin/
```

## NeoVim の設定

1. ファイルタイプ検出: `ftdetect/spell.vim` を自分の `runtimepath` 配下の
   `ftdetect/` へコピーするか、`spell-lsp.lua` の冒頭にある
   `vim.filetype.add` の形で `*.sp` を登録します。
2. サーバー起動: `spell-lsp.lua` の中身を `init.lua` 等へ貼ります。
   `FileType spell` で `vim.lsp.start` により `spell-lsp` が起動します。
3. インデント: `indent/spell.vim` を自分の `runtimepath` 配下の `indent/` へ
   コピーします。`:` 形式・`{}` 形式のどちらのブロックでも、開いた行の
   次行が1段下がり、`}` / `else` / `elif` / `|` の行で1段戻ります。

## 動作

- ファイルを開く・編集するたびに全文をチェックし、見つかったエラーを
  すべて `publishDiagnostics` で表示します（上限50件）。
- 構文エラー・型エラーの両方が対象です。位置情報のあるエラーは該当箇所に、
  ないものはファイル先頭に出ます。
- チェックは変更のたびに子プロセスで実行されます（コンパイラの状態を持ち越さないため）。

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
  （診断の列は従来どおりコードポイント単位です）。

## 制限事項

- 診断の位置の列は「文字（コードポイント）単位」で返します。BMP の文字（日本語を含む）
  では LSP 標準の UTF-16 単位と一致しますが、BMP 外の文字（絵文字等）が
  エラー位置より前にある行では列がずれることがあります。
  （意味ハイライトの列は上記のとおり UTF-16 / utf-8 に正しく合わせます。）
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
python3 tools/neovim/lsp_smoke.py
```

サーバーを起動して JSON-RPC を流し、正常系・型エラー・構文エラー・
修正で診断が消えること・shutdown/exit を確認します。意味ハイライトの
検証（色見本プログラムに対する種別の対応・日本語コメントの列）も含みます。
