# spell MCP サーバー

AI が `spell` を推測で書かずに、リファレンス確認・コンパイル診断・実行・ホバー取得をしながら書くための stdio MCP サーバーです。

Python 3 標準ライブラリのみで動作し、追加パッケージのインストールは不要です。

対応する MCP の版は `2026-07-28`（`server/discover` とリクエストごとの `_meta`）と、
`initialize` を使う `2025-11-25` / `2025-06-18` / `2025-03-26` / `2024-11-05` です。

## 前提

先にコンパイラと LSP をビルドしてください。

```bash
make -C src
```

## 提供ツール

| ツール名 | 内容 |
| --- | --- |
| `spell_list_references` | `docs/lib/*.html` の一覧と概要、`src/prelude.sp` と `src/std/*.sp` の行数を返します。 |
| `spell_search_reference` | `src/prelude.sp`、`src/std/*.sp`、`docs/lib/*.html` **のみ**を横断検索します（`docs/language-design.md` は除外）。 |
| `spell_read_reference` | `docs/lib/<name>.html`（プレーンテキスト化）または `src/prelude.sp` / `src/std/*.sp` の指定行範囲を読みます。 |
| `spell_check` | `spell-lsp` で診断（エラー・警告）を取得します。既定では `spell -S` でのコンパイル確認も同時に行います。 |
| `spell_run` | ソースを一時ファイルに書いて実行し、`stdout` / `stderr` / `exit_code` / `timed_out` を返します。 |
| `spell_hover` | `spell-lsp` の `textDocument/hover`（計算量レポート）と `semanticTokens/full`（指定位置のトークン種別）を返します。 |

## 環境変数（任意）

- `SPELL_BIN`: `spell` バイナリのパス（既定: `<repo>/src/spell`）
- `SPELL_LSP_BIN`: `spell-lsp` バイナリのパス（既定: `<repo>/src/spell-lsp`）
- `SPELL_REPO_ROOT`: リポジトリルートのパス（既定: このスクリプトから自動推定）

## 起動方法

```bash
python3 tools/mcp/spell_mcp.py
```

`python3` が PATH にない環境では Nix devShell 経由で起動します。

```bash
nix develop -c python3 tools/mcp/spell_mcp.py
```

## MCP クライアント設定例

```json
{
  "mcpServers": {
    "spell": {
      "command": "python3",
      "args": ["/path/to/spell/tools/mcp/spell_mcp.py"]
    }
  }
}
```

Nix 環境で使う場合:

```json
{
  "mcpServers": {
    "spell": {
      "command": "nix",
      "args": ["develop", "/path/to/spell", "-c", "python3", "/path/to/spell/tools/mcp/spell_mcp.py"]
    }
  }
}
```

## 動作確認

```bash
python3 tools/mcp/test_mcp.py
```

（または `nix develop -c python3 tools/mcp/test_mcp.py`）
