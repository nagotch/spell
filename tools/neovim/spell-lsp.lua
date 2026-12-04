-- spell-lsp を NeoVim から起動する最小スニペット。
-- このファイルの中身を自分の init.lua（またはプラグイン設定）へ貼る。
-- 前提: spell-lsp が PATH に入っていること（prelude.sp が
-- spell-lsp と同じフォルダに置かれていること）。

-- *.sp を spell ファイルタイプとして認識させる
vim.filetype.add({
  extension = {
    sp = 'spell',
  },
})

-- 意味ハイライト（step 141）のリンク: spell-lsp が返す semantic
-- tokens の種別を、treesitter 系のハイライトグループへ寄せる。
-- これで Python（treesitter）と同じ色の通り道になる。
-- リンク先が無い環境でも nvim_set_hl の link はエラーにならない。
-- カラースキームの切り替えでリンクが消えないよう、ColorScheme
-- のたびに張り直す
local function spell_semantic_links()
  local links = {
    ['@lsp.type.class.spell'] = '@type',
    ['@lsp.type.type.spell'] = '@type',
    ['@lsp.type.function.spell'] = '@function',
    ['@lsp.type.method.spell'] = '@function.method',
    ['@lsp.type.parameter.spell'] = '@variable.parameter',
    ['@lsp.type.variable.spell'] = '@variable',
    ['@lsp.type.property.spell'] = '@property',
    ['@lsp.type.comment.spell'] = '@comment',
    ['@lsp.typemod.variable.selfRef.spell'] = '@variable.builtin',
  }
  for from, to in pairs(links) do
    vim.api.nvim_set_hl(0, from, { link = to, default = true })
  end
end
spell_semantic_links()
vim.api.nvim_create_autocmd('ColorScheme', {
  callback = spell_semantic_links,
})

-- spell バッファを開いたら言語サーバーを起動する
vim.api.nvim_create_autocmd('FileType', {
  pattern = 'spell',
  callback = function(args)
    vim.lsp.start({
      name = 'spell-lsp',
      cmd = { 'spell-lsp' },
      root_dir = vim.fs.root(0, { '.git' }) or vim.fn.getcwd(),
    }, { bufnr = args.buf })
  end,
})
