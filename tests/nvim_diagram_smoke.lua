-- Headless Neovim smoke for `:Diagram`: the window, the unsaved buffer, full,
-- refresh, jumps to the source and to the module, usage and closing.
--
--   LAZYVERILOG_REPO=<repo> LAZYVERILOG_LSP=<lazyverilog-lsp> \
--     nvim --headless -u NONE -i NONE -c "luafile tests/nvim_diagram_smoke.lua"

local function fail(msg)
	io.stderr:write("FAIL: " .. msg .. "\n")
	vim.cmd("cquit 1")
end

local function main()
	local repo = assert(os.getenv("LAZYVERILOG_REPO"), "LAZYVERILOG_REPO unset")
	local server = assert(os.getenv("LAZYVERILOG_LSP"), "LAZYVERILOG_LSP unset")

	local dir = vim.fn.tempname()
	vim.fn.mkdir(dir, "p")
	local wide = { "module wide (input clk," }
	for i = 1, 20 do table.insert(wide, ("  input in_%d,"):format(i)) end
	vim.list_extend(wide, { "  output reg q);", "  always @(posedge clk) q <= in_1" })
	for i = 2, 20 do table.insert(wide, ("    ^ in_%d"):format(i)) end
	vim.list_extend(wide, { "    ;", "endmodule" })
	local files = {
		["lazyverilog.toml"] = { "[design]", 'vcode = "files.f"' },
		["files.f"] = { "top.sv", "sub.sv", "wide.sv" },
		["sub.sv"] = { "", "module sub (input a, output y);", "  assign y = !a;", "endmodule" },
		["top.sv"] = {
			"module first; endmodule",
			"module top (input a, output y);",
			"  wire n;",
			"  sub u_one (.a(a), .y(n));",
			"  sub u_two (.a(n), .y(y));",
			"endmodule",
		},
		["wide.sv"] = wide,
	}
	for name, lines in pairs(files) do
		vim.fn.writefile(lines, dir .. "/" .. name)
	end

	local shown = {}
	vim.notify = function(msg) table.insert(shown, msg) end
	vim.o.columns = 120
	vim.o.lines = 60
	vim.opt.rtp:prepend(repo)
	require("lazyverilog").setup({ cmd = server, inlay_hints = false, folding = false })
	vim.cmd("edit " .. vim.fn.fnameescape(dir .. "/top.sv"))
	local source = vim.api.nvim_get_current_buf()

	local function picture()
		local buf = vim.fn.bufnr("^Diagram$")
		return buf > 0 and table.concat(vim.api.nvim_buf_get_lines(buf, 0, -1, false), "\n") or ""
	end
	local function wait_for(text, ask)
		return vim.wait(20000, function()
			if ask then ask() end
			return vim.wait(1000, function() return picture():find(text, 1, true) ~= nil end, 20)
		end, 20)
	end
	local function press(key)
		vim.api.nvim_feedkeys(vim.api.nvim_replace_termcodes(key, true, false, true), "xt", false)
	end

	-- Right after opening: no client yet, then the index.  The command waits
	-- for the client by itself; the index is asked for again.
	vim.api.nvim_win_set_cursor(0, { 4, 0 })
	vim.cmd("Diagram")
	if not wait_for("u_one : sub") then return fail("no diagram: " .. picture() .. vim.inspect(shown)) end
	if not wait_for("--- n ---", function() vim.cmd("Diagram") end) then return fail("sub not found: " .. picture()) end
	if vim.api.nvim_get_current_buf() == source then return fail("the diagram has no focus") end
	if #vim.api.nvim_tabpage_list_wins(0) ~= 2 then return fail("more than one diagram window") end
	if vim.wo.wrap or vim.bo.modifiable then return fail("the window wraps or can be edited") end
	if not vim.api.nvim_get_current_line():find("^%s*%+%-%-") then return fail("not at a module") end
	local below = vim.api.nvim_buf_get_lines(0, vim.fn.line("."), vim.fn.line(".") + 1, false)[1]
	if not below:find("module top", 1, true) then return fail("not at the module of the cursor: " .. below) end

	-- To the instance in the source, and to its module.
	vim.fn.search("u_two : sub")
	press("<CR>")
	if vim.api.nvim_get_current_buf() ~= source or vim.fn.line(".") ~= 5 then
		return fail("<CR> went to line " .. vim.fn.line("."))
	end
	vim.cmd("wincmd p")
	press("d")
	if vim.fn.expand("%:t") ~= "sub.sv" or vim.fn.line(".") ~= 2 then
		return fail("d went to " .. vim.fn.expand("%:t") .. ":" .. vim.fn.line("."))
	end
	vim.api.nvim_set_current_buf(source)

	-- The buffer, not the file; and the text of now, however soon it is asked.
	vim.api.nvim_buf_set_lines(source, 4, 5, false, { "  sub u_edited (.a(n), .y(y));" })
	vim.cmd("Diagram")
	if not wait_for("u_edited : sub") then return fail("the edit is not drawn: " .. picture()) end
	if picture():find("u_two", 1, true) then return fail("old text is drawn") end

	-- Overview and full, by key and by argument.
	vim.cmd("wincmd k")
	vim.cmd("edit " .. vim.fn.fnameescape(dir .. "/wide.sv"))
	vim.cmd("Diagram")
	if not wait_for("+9 more") then return fail("no overview: " .. picture()) end
	press("f")
	if not wait_for("(full)") or not picture():find("in_20 --", 1, true) then return fail("f: " .. picture()) end
	press("f")
	if not wait_for("+9 more") then return fail("f twice: " .. picture()) end
	press("r")
	vim.cmd("wincmd k")
	vim.cmd("Diagram full wide")
	if not wait_for("(full)") then return fail(":Diagram full") end

	-- In the diagram itself: another module, and one there is not.
	vim.api.nvim_set_current_win(vim.fn.win_findbuf(vim.fn.bufnr("^Diagram$"))[1])
	shown = {}
	vim.cmd("Diagram nowhere")
	if not vim.wait(20000, function() return (shown[1] or ""):find("no module nowhere", 1, true) ~= nil end, 20) then
		return fail("an unknown module is not told: " .. vim.inspect(shown))
	end

	-- In another tab the diagram opens there, not in the first tab.
	vim.cmd("tabnew " .. vim.fn.fnameescape(dir .. "/wide.sv"))
	vim.cmd("Diagram")
	if not vim.wait(20000, function() return #vim.api.nvim_tabpage_list_wins(0) == 2 end, 20) then
		return fail("no diagram in the second tab")
	end
	vim.cmd("tabonly")

	shown = {}
	vim.cmd("Diagram full a b")
	if not (shown[1] or ""):find("Usage: :Diagram", 1, true) then return fail("no usage: " .. vim.inspect(shown)) end

	vim.api.nvim_set_current_win(vim.fn.win_findbuf(vim.fn.bufnr("^Diagram$"))[1])
	press("r")
	press("q")
	vim.wait(1500, function() return false end, 50) -- the answer to r arrives
	if vim.fn.bufnr("^Diagram$") > 0 then return fail("q did not close it") end

	print("nvim-diagram-smoke: ok")
	vim.cmd("qa!")
end

-- An error must exit nonzero rather than leave headless nvim waiting.
local ok, err = xpcall(main, debug.traceback)
if not ok then
	fail(tostring(err))
end
