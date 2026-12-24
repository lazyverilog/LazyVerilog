local repo, lsp = os.getenv("LAZYVERILOG_REPO"), os.getenv("LAZYVERILOG_LSP")
local function out(s) io.stdout:write(s .. "\n") end
local bad = 0
local function check(name, ok, info) out((ok and "PASS " or "FAIL ") .. name .. (ok and "" or ("  " .. vim.inspect(info)))); if not ok then bad = bad + 1 end end
vim.opt.runtimepath:prepend(repo .. "/lua") ; vim.opt.runtimepath:prepend(repo)
package.path = repo .. "/lua/?.lua;" .. repo .. "/lua/?/init.lua;" .. package.path
vim.cmd("filetype on")
local notes = {}
vim.notify = function(m) table.insert(notes, m) end
require("lazyverilog").setup({ cmd = lsp })
local function write(p, t) local f = assert(io.open(p, "wb")); f:write(t); f:close() end
local function read(p) local f = assert(io.open(p, "rb")); local t = f:read("a"); f:close(); return t end
local SV = "`define FOO 1;\n`define BAR 2;\nmodule m;\n  int x, y;\n  initial begin\n    x = `FOO\n    y = 2;\n    x = `BAR\n    y = 3;\n  end\nendmodule\n"
local function act(line, name)
  -- the real path: vim.lsp.buf.code_action at the cursor, filtered, applied
  vim.api.nvim_win_set_cursor(0, { line, 9 })
  vim.lsp.buf.code_action({ apply = true, filter = function(a) return a.title:match("Register " .. name) ~= nil end })
end
local function case(tag, toml, before, want_saved)
  local d = vim.fn.tempname(); vim.fn.mkdir(d, "p")
  write(d .. "/lazyverilog.toml", toml); write(d .. "/a.sv", SV)
  notes = {}
  if before then before(d) end
  vim.cmd("edit " .. d .. "/a.sv"); vim.bo.filetype = "systemverilog"
  vim.wait(8000, function() local c = vim.lsp.get_clients({ bufnr = 0 }); return #c > 0 and c[1].initialized end, 50)
  vim.wait(1500)
  act(6, "FOO")
  local p = d .. "/lazyverilog.toml"
  local function buf() return vim.fn.bufnr(p) end
  local seen = vim.wait(5000, function() return read(p):match("FOO") ~= nil or #notes > 0 end, 50)
  local t = read(p)
  if want_saved then
    check(tag .. ": saved with FOO", t:match('statement_terminator_like = %["FOO"%]') ~= nil and #notes == 0 and not vim.bo[buf()].modified, { t, notes })
    out("----\n" .. t .. "----")
    vim.wait(1500)
    act(8, "BAR")
    vim.wait(5000, function() return read(p):match("BAR") ~= nil end, 50)
    t = read(p); local _, n = t:gsub("%[format%.macros%]", "")
    check(tag .. ": second action, one section", t:match("FOO") and t:match("BAR") and n == 1, t)
    -- formatting now honours the role
    vim.wait(1500); vim.lsp.buf.format({ timeout_ms = 5000 })
    out(table.concat(vim.api.nvim_buf_get_lines(0, 5, 9, false), "\n"))
  else
    check(tag .. ": not saved, warned", not t:match("FOO") and #notes > 0 and vim.bo[buf()].modified, { t, notes })
    out("  note: " .. tostring(notes[1]))
  end
  vim.cmd("silent! %bwipeout!")
end
case("closed toml", "[format]\nindent_size = 4\n", nil, true)
case("empty toml", "", nil, true)
case("no final newline", "[format]\nindent_size = 4", nil, true)
case("crlf toml", "[format]\r\nindent_size = 4\r\n", nil, true)
case("existing array", "[format.macros]\nstatement_like = [\"Z\"]\n", nil, true)
case("open clean toml", "[format]\nindent_size = 4\n", function(d) vim.cmd("edit " .. d .. "/lazyverilog.toml") end, true)
case("open dirty toml", "[format]\nindent_size = 4\n", function(d) vim.cmd("edit " .. d .. "/lazyverilog.toml"); vim.api.nvim_buf_set_lines(0, -1, -1, false, { "# mine" }) vim.o.hidden = true end, false)
out(bad == 0 and "ALL PASS" or (bad .. " FAILED"))
vim.cmd(bad == 0 and "qa!" or "cquit 1")
