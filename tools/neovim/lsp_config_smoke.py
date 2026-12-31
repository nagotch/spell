#!/usr/bin/env python3
"""lsp/spell.lua（vim.lsp.enable 形式）をヘッドレス NeoVim で確認する。

runtimepath に tools/neovim を足して enable するだけで、サーバーが起動し、
インレイヒント（推論型は既定で出る）と codeLens（ファイル全体を含む）が有効になることを見る。
nvim が無いか 0.11 より古い環境では何もせず成功する。
"""
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
SOURCE = """seen = [0] * 3

def fill(rw a: [int], v: int):
    a[0] = v

def main():
    rw seen
    fill(seen, 3)
    print(seen.sum)
"""

INIT = """
vim.opt.runtimepath:prepend(vim.env.SPELL_NEOVIM)
vim.lsp.enable('spell')
"""

CHECK = """
local function main()
  local buf = vim.api.nvim_get_current_buf()
  assert(vim.bo.filetype == 'spell', 'filetype: ' .. vim.bo.filetype)
  local function wait(what, ready)
    assert(vim.wait(20000, ready), what)
  end
  wait('サーバーが起動しない', function() return #vim.lsp.get_clients({ bufnr = buf }) > 0 end)
  wait('インレイヒントが無い', function() return #vim.lsp.inlay_hint.get({ bufnr = buf }) > 0 end)
  local hints = {}
  for _, item in ipairs(vim.lsp.inlay_hint.get({ bufnr = buf })) do
    local hint = item.inlay_hint
    local label = type(hint.label) == 'string' and hint.label or hint.label[1].value
    table.insert(hints, hint.position.line .. ' ' .. label)
  end
  table.sort(hints)
  assert(table.concat(hints, ', ') == '0 : [int], 7 rw', vim.inspect(hints))
  wait('codeLens が無い', function() return #vim.lsp.codelens.get({ bufnr = buf }) > 0 end)
  local titles = {}
  for _, item in ipairs(vim.lsp.codelens.get({ bufnr = buf })) do
    local lens = item.lens or item
    table.insert(titles, lens.command.title)
  end
  assert(table.concat(titles, ' / '):find('全体: ', 1, true), vim.inspect(titles))
  assert(#vim.lsp.get_clients({ bufnr = buf }) == 1)
end
local ok, err = pcall(main)
io.stdout:write(ok and 'ok' or tostring(err), '\\n')
vim.cmd('qa!')
"""


def main():
    nvim = shutil.which("nvim")
    if not nvim:
        print("nvim が無いので省略します")
        return 0
    version = subprocess.run([nvim, "--clean", "--headless", "-c",
                              "lua io.stdout:write(vim.fn.has('nvim-0.11'))", "-c", "qa!"],
                             capture_output=True, text=True, timeout=60).stdout
    if version.strip() != "1":
        print("nvim が 0.11 より古いので省略します")
        return 0
    server = Path(sys.argv[1] if len(sys.argv) > 1 else HERE / ".." / ".." / "src" / "spell-lsp")
    with tempfile.TemporaryDirectory() as tmp:
        document, init, check = (Path(tmp) / n for n in ("demo.sp", "init.lua", "check.lua"))
        document.write_text(SOURCE)
        init.write_text(INIT)
        check.write_text(CHECK)
        env = dict(os.environ, HOME=tmp, SPELL_NEOVIM=str(HERE),
                   PATH=f"{server.resolve().parent}{os.pathsep}{os.environ.get('PATH', '')}")
        for name in ("XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_STATE_HOME", "XDG_CACHE_HOME"):
            env[name] = tmp
        result = subprocess.run(
            [nvim, "--clean", "--headless", "-u", str(init), "-i", "NONE", str(document),
             "-c", f"luafile {check}"],
            env=env, capture_output=True, text=True, timeout=90)
    output = result.stdout.strip()
    assert output.endswith("ok"), (output, result.stderr)
    print("neovim lsp config: passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
