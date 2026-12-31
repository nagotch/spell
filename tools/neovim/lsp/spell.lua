-- spell-lsp の設定（NeoVim 0.11 以降の vim.lsp.config / vim.lsp.enable 用）。
--
-- init.lua に次の 2 行を書くと、*.sp を開いたときにサーバーが起動する:
--
--   vim.opt.runtimepath:prepend('/path/to/spell/tools/neovim')
--   vim.lsp.enable('spell')
--
-- runtimepath に入れると、ファイルタイプ検出（ftdetect/）・構文ハイライト
-- （syntax/）・字下げ（indent/）も同じフォルダから読まれる。
-- 前提: spell-lsp が PATH にあること（prelude.sp と std/ を同じフォルダに置く）。
--
-- 推論型のインレイヒントは既定で出る。消したいときは、enable の前に上書きする:
--
--   vim.lsp.config('spell', {
--     init_options = { inlayHints = { types = false } },
--   })

-- 意味ハイライトの種別を treesitter 系のハイライトグループへ寄せる。
-- カラースキームの切り替えで消えないよう、ColorScheme のたびに張り直す
local function semantic_links()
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

-- def の上に出る計算量（codeLens）を表示し、本文の変化に追従させる
local function enable_code_lens(bufnr)
  if vim.lsp.codelens.enable then -- 0.12 以降は有効にするだけでよい
    vim.lsp.codelens.enable(true, { bufnr = bufnr })
    return
  end
  local group = vim.api.nvim_create_augroup('SpellCodeLens' .. bufnr, { clear = true })
  vim.api.nvim_create_autocmd({ 'BufEnter', 'InsertLeave', 'TextChanged' }, {
    group = group,
    buffer = bufnr,
    callback = function()
      vim.lsp.codelens.refresh({ bufnr = bufnr })
    end,
  })
  vim.lsp.codelens.refresh({ bufnr = bufnr })
end

return {
  cmd = { 'spell-lsp' },
  filetypes = { 'spell' },
  root_markers = { '.git' },
  -- rw は呼び出し側で rw 渡しになる引数の表示、types は推論型の表示
  init_options = {
    inlayHints = { rwArguments = true, types = true },
  },
  on_init = function()
    semantic_links()
    vim.api.nvim_create_autocmd('ColorScheme', {
      group = vim.api.nvim_create_augroup('SpellSemanticLinks', { clear = true }),
      callback = semantic_links,
    })
  end,
  on_attach = function(_, bufnr)
    -- インレイヒントは NeoVim の既定では無効なので、ここで有効にする
    vim.lsp.inlay_hint.enable(true, { bufnr = bufnr })
    enable_code_lens(bufnr)
  end,
}
