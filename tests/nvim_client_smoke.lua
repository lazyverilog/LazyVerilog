-- Headless Neovim smoke for the shipped plugin against the real server.
--
--   LAZYVERILOG_REPO=<repo> LAZYVERILOG_LSP=<lazyverilog-lsp> \
--     nvim --headless -u NONE -i NONE -c "luafile tests/nvim_client_smoke.lua"
--
-- Exits 0 on success, 1 with a message on failure.  Registered with ctest
-- only when nvim is on PATH (CMakeLists.txt).

local function fail(msg)
	io.stderr:write("FAIL: " .. msg .. "\n")
	vim.cmd("cquit 1")
end

local function clients()
	return vim.lsp.get_clients({ name = "lazyverilog" })
end

-- The rendered RtlTree buffer: its first line is the "RtlTree (Depth: …" title.
local function rtltree_buf()
	for _, b in ipairs(vim.api.nvim_list_bufs()) do
		if vim.api.nvim_buf_is_loaded(b) then
			local first = vim.api.nvim_buf_get_lines(b, 0, 1, false)[1] or ""
			if first:match("^RtlTree %(Depth") then return b end
		end
	end
end

-- Open `file` alone, run `cmd`, and wait for a fresh tree buffer.  `:only`
-- closes the previous tree window, which wipes its buffer (bufhidden=wipe).
local function open_tree(file, cmd)
	vim.cmd("only")
	vim.cmd("edit " .. vim.fn.fnameescape(file))
	vim.wait(200, function() return rtltree_buf() == nil end, 20)
	vim.cmd(cmd)
	local buf
	vim.wait(10000, function()
		buf = rtltree_buf()
		return buf ~= nil
	end, 50)
	return buf
end

-- Tree rows (after title, key guide, blank) with their highlight spans.
local function tree_rows(buf)
	local ns = vim.api.nvim_create_namespace("LazyVerilogRtlTreeGuide")
	local lines = vim.api.nvim_buf_get_lines(buf, 3, -1, false)
	local rows = {}
	for i, line in ipairs(lines) do
		rows[i] = { line = line, hl = {} }
	end
	for _, m in ipairs(vim.api.nvim_buf_get_extmarks(buf, ns, 0, -1, { details = true })) do
		local r = rows[m[2] - 2]
		if r and m[4].hl_group then
			r.hl[m[4].hl_group] = r.line:sub(m[3] + 1, m[4].end_col)
		end
	end
	return rows
end

-- Display column where the `[file]` part starts.
local function file_col(line)
	local s = line:find("[", 1, true)
	return s and vim.fn.strdisplaywidth(line:sub(1, s - 1))
end

local function check_rtltree(dir)
	local top = dir .. "/top.sv"

	local buf = open_tree(top, "RtlTree")
	if not buf then return "RtlTree: no tree buffer" end
	local rows = tree_rows(buf)
	if #rows < 2 then return "RtlTree: expected 2 rows, got " .. #rows end
	if rows[1].hl.LazyVerilogRtlTreeModule ~= "top" then
		return "RtlTree: root module not highlighted: " .. vim.inspect(rows[1])
	end
	local sub = rows[2]
	if sub.hl.LazyVerilogRtlTreeModule ~= "sub" or sub.hl.LazyVerilogRtlTreeInstance ~= "(u_sub)"
		or not (sub.hl.LazyVerilogRtlTreeFile or ""):match("sub%.sv%]$")
		or sub.hl.LazyVerilogRtlTreeGuide ~= "└─ " then
		return "RtlTree: child row highlights wrong: " .. vim.inspect(sub)
	end
	if file_col(rows[1].line) == file_col(rows[2].line) then
		return "RtlTree: unaligned layout unexpectedly aligned: " .. vim.inspect(rows)
	end

	-- rtltree.path: how `[file]` is shown.  The server sends absolute URIs.
	local cfg = require("lazyverilog").get_config()
	local orig_cwd = vim.fn.getcwd()
	local function file_span(mode, cwd)
		cfg.rtltree.path = mode
		vim.cmd("cd " .. vim.fn.fnameescape(cwd))
		local b = open_tree(top, "RtlTree")
		local r = b and tree_rows(b)[2]
		return r and r.hl.LazyVerilogRtlTreeFile
	end
	-- Resolved, normalized and (on Windows) case-folded: temp dirs may differ
	-- in case or 8.3 short names, and Windows paths use `\`.
	local function path_key(p)
		p = vim.fs.normalize(vim.fn.resolve(vim.fn.fnamemodify(p, ":p")))
		return vim.fn.has("win32") == 1 and p:lower() or p
	end
	local function check_paths()
		local span = file_span("cwd", dir)
		if span ~= "[sub.sv]" then return "rtltree.path=cwd: expected [sub.sv], got " .. tostring(span) end
		span = file_span("absolute", dir)
		if not (span and span:match("^%[.*%]$") and path_key(span:sub(2, -2)) == path_key(dir .. "/sub.sv")) then
			return "rtltree.path=absolute: expected [" .. dir .. "/sub.sv], got " .. tostring(span)
		end
		span = file_span("tail", "/")
		if span ~= "[sub.sv]" then return "rtltree.path=tail: expected [sub.sv], got " .. tostring(span) end
	end
	local path_err = check_paths()
	cfg.rtltree.path = nil
	vim.cmd("cd " .. vim.fn.fnameescape(orig_cwd))
	if path_err then return path_err end

	buf = open_tree(top, "RtlTree align")
	if not buf then return "RtlTree align: no tree buffer" end
	rows = tree_rows(buf)
	if not file_col(rows[1].line) or file_col(rows[1].line) ~= file_col(rows[2].line) then
		return "RtlTree align: file column not aligned: " .. vim.inspect(rows)
	end
	if rows[2].hl.LazyVerilogRtlTreeInstance ~= "(u_sub)" then
		return "RtlTree align: instance highlight wrong: " .. vim.inspect(rows[2])
	end

	-- A bad argument reports usage and leaves the open tree alone.
	local notified
	local orig_notify = vim.notify
	vim.notify = function(msg) notified = msg end
	vim.cmd("RtlTree bogus")
	vim.notify = orig_notify
	if not (notified or ""):match("Usage: :RtlTree") then
		return "RtlTree bogus: expected usage message, got " .. tostring(notified)
	end
	if rtltree_buf() ~= buf then return "RtlTree bogus: tree buffer replaced" end

	buf = open_tree(dir .. "/sub.sv", "RtlTreeReverse")
	if not buf then return "RtlTreeReverse: no tree buffer" end
	rows = tree_rows(buf)
	if rows[1].hl.LazyVerilogRtlTreeModule ~= "sub" then
		return "RtlTreeReverse: root module wrong: " .. vim.inspect(rows)
	end
	local found_top = false
	for _, r in ipairs(rows) do
		if r.hl.LazyVerilogRtlTreeModule == "top" then found_top = true end
	end
	if not found_top then return "RtlTreeReverse: parent top missing: " .. vim.inspect(rows) end
	return nil
end

-- AutoInst with positional connections, from the code action menu: one edit
-- applied, one refusal whose reason the user gets to see.
local function check_autoinst(dir)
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
	vim.cmd("only")
	vim.cmd("edit " .. vim.fn.fnameescape(dir .. "/top.sv"))
	local buf = vim.api.nvim_get_current_buf()

	local shown = {}
	local orig = vim.lsp.handlers["window/showMessage"]
	vim.lsp.handlers["window/showMessage"] = function(_, result) table.insert(shown, result.message) end
	-- The files are indexed in the background: ask again until the action is there.
	local function apply(line, done)
		return vim.wait(15000, function()
			vim.api.nvim_win_set_cursor(0, { line, 6 })
			vim.lsp.buf.code_action({
				apply = true,
				filter = function(a) return a.title:match("^AutoInst") ~= nil end,
			})
			return vim.wait(500, done, 20)
		end, 20)
	end
	local refused = apply(3, function() return #shown > 0 end)
	local before = vim.api.nvim_buf_get_lines(buf, 0, -1, false)
	local expanded = apply(2, function() return vim.api.nvim_buf_line_count(buf) > 4 end)
	vim.lsp.handlers["window/showMessage"] = orig
	if not refused or not shown[1]:find("depends on an `ifdef (cond.sv)", 1, true) then
		return "AutoInst: no reason shown for cond: " .. vim.inspect(shown)
	end
	if #before ~= 4 then return "AutoInst: a refusal edited the buffer: " .. vim.inspect(before) end
	local text = table.concat(vim.api.nvim_buf_get_lines(buf, 1, 5, false), "\n")
	vim.cmd("silent edit!")
	if not expanded or text ~= "  sub u_sub(\n    x,\n    a\n  );" then
		return "AutoInst: wrong positional list: " .. text
	end
end

local function main()
	local repo = assert(os.getenv("LAZYVERILOG_REPO"), "LAZYVERILOG_REPO unset")
	local server = assert(os.getenv("LAZYVERILOG_LSP"), "LAZYVERILOG_LSP unset")

	local dir = vim.fn.tempname()
	vim.fn.mkdir(dir, "p")
	local files = {
		["top.sv"] = { "module top(input logic clk);", "  sub u_sub(.clk(clk));", "endmodule" },
		["sub.sv"] = { "module sub(input logic clk);", "endmodule" },
		["leaf.sv"] = { "module leaf;", "endmodule" },
	}
	for name, lines in pairs(files) do
		vim.fn.writefile(lines, dir .. "/" .. name)
	end

	vim.opt.rtp:prepend(repo)
	require("lazyverilog").setup({ cmd = server, inlay_hints = false, folding = false })

	vim.cmd("edit " .. vim.fn.fnameescape(dir .. "/top.sv"))
	if not vim.wait(10000, function() return #clients() > 0 end, 50) then
		return fail("no lazyverilog client started")
	end
	vim.cmd("edit " .. vim.fn.fnameescape(dir .. "/sub.sv"))
	vim.cmd("split " .. vim.fn.fnameescape(dir .. "/leaf.sv"))
	-- Give every FileType/BufReadPost/BufWinEnter start a chance to run.
	vim.wait(1500, function() return false end, 50)

	local cl = clients()
	if #cl ~= 1 then
		return fail(("expected one lazyverilog client for three buffers, got %d"):format(#cl))
	end
	local attached = vim.tbl_count(cl[1].attached_buffers)
	if attached ~= 3 then
		return fail(("expected the client attached to three buffers, got %d"):format(attached))
	end

	local err = check_rtltree(dir)
	if err then return fail(err) end
	err = check_autoinst(dir .. "/positional")
	if err then return fail(err) end

	print("nvim-client-smoke: ok")
	vim.cmd("qa!")
end

-- An error must exit nonzero rather than leave headless nvim waiting.
local ok, err = xpcall(main, debug.traceback)
if not ok then
	fail(tostring(err))
end
