-- Headless Neovim smoke for AutoInst with positional connections, applied from
-- the code action menu: one edit, and one refusal whose reason is shown.
--
--   LAZYVERILOG_REPO=<repo> LAZYVERILOG_LSP=<lazyverilog-lsp> \
--     nvim --headless -u NONE -i NONE -c "luafile tests/nvim_autoinst_smoke.lua"

local function fail(msg)
	io.stderr:write("FAIL: " .. msg .. "\n")
	vim.cmd("cquit 1")
end

local function main()
	local repo = assert(os.getenv("LAZYVERILOG_REPO"), "LAZYVERILOG_REPO unset")
	local server = assert(os.getenv("LAZYVERILOG_LSP"), "LAZYVERILOG_LSP unset")

	local dir = vim.fn.tempname()
	vim.fn.mkdir(dir, "p")
	local files = {
		["lazyverilog.toml"] = { "[design]", 'vcode = "files.f"', "[autoinst]", "use_named_arguments = false" },
		["files.f"] = { "top.sv", "sub.sv", "cond.sv" },
		["top.sv"] = { "module top;", "  sub u_sub (.b(x));", "  cond u_cond ();", "endmodule" },
		["sub.sv"] = { "module sub (b, a);", "  input a;", "  input b;", "endmodule" },
		["cond.sv"] = { "module cond (input a", "`ifdef DFT", "  , input scan", "`endif", ");", "endmodule" },
	}
	for name, lines in pairs(files) do
		vim.fn.writefile(lines, dir .. "/" .. name)
	end

	local shown = {}
	-- The plugin shows server messages through vim.notify.
	vim.notify = function(msg)
		if msg:find("AutoInst", 1, true) then table.insert(shown, msg) end
	end
	vim.opt.rtp:prepend(repo)
	require("lazyverilog").setup({ cmd = server, inlay_hints = false, folding = false })
	vim.cmd("edit " .. vim.fn.fnameescape(dir .. "/top.sv"))
	local buf = vim.api.nvim_get_current_buf()
	if not vim.wait(10000, function()
		return #vim.lsp.get_clients({ name = "lazyverilog", bufnr = buf }) > 0
	end, 50) then
		return fail("no lazyverilog client started")
	end

	-- The files are indexed in the background: ask again until the action is there.
	local function apply(line, done)
		return vim.wait(20000, function()
			vim.api.nvim_win_set_cursor(0, { line, 6 })
			vim.lsp.buf.code_action({
				apply = true,
				filter = function(a) return a.title:match("^AutoInst") ~= nil end,
			})
			return vim.wait(1000, done, 20)
		end, 20)
	end

	if not apply(3, function() return #shown > 0 end)
		or not shown[1]:find("depends on an `ifdef (cond.sv)", 1, true) then
		return fail("no reason shown for cond: " .. vim.inspect(shown))
	end
	if vim.api.nvim_buf_line_count(buf) ~= 4 then return fail("a refusal edited the buffer") end

	apply(2, function() return vim.api.nvim_buf_line_count(buf) > 4 end)
	local text = table.concat(vim.api.nvim_buf_get_lines(buf, 1, 5, false), "\n")
	if text ~= "  sub u_sub(\n    x,\n    a\n  );" then return fail("wrong positional list: " .. text) end

	print("nvim-autoinst-smoke: ok")
	vim.cmd("qa!")
end

-- An error must exit nonzero rather than leave headless nvim waiting.
local ok, err = xpcall(main, debug.traceback)
if not ok then
	fail(tostring(err))
end
