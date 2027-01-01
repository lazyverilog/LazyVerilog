-- Headless Neovim smoke for the commands that go through workspace/executeCommand:
-- :Connect with modules between the ends, :Interface, :RtlTree, :Lint, AutoWire and AutoFF.
--
--   LAZYVERILOG_REPO=<repo> LAZYVERILOG_LSP=<lazyverilog-lsp> \
--     nvim --headless -u NONE -i NONE -c "luafile tests/nvim_commands_smoke.lua"

local function main()
	local repo = assert(os.getenv("LAZYVERILOG_REPO"), "LAZYVERILOG_REPO unset")
	local server = assert(os.getenv("LAZYVERILOG_LSP"), "LAZYVERILOG_LSP unset")
	local dir = vim.fn.tempname()
	vim.fn.mkdir(dir, "p")
	local files = {
		["lazyverilog.toml"] = {
			"[design]", 'vcode = "files.f"', "[lint]", "enable = true", "[lint.style]", "trailing_whitespace = true",
		},
		["files.f"] = { "top.sv", "a.sv", "b.sv", "mid.sv", "ends.sv" },
		["top.sv"] = {
			"module top (input logic clk);", "  a u_a (", "    .clk(clk)", "  );", "  b u_b (", "    .clk(clk)", "  );",
			"endmodule",
		},
		["a.sv"] = {
			"module a (", "  input logic clk", ");", "  src u_s (", "    .clk(clk)", "  );", "endmodule",
		},
		["b.sv"] = {
			"module b (", "  input logic clk", ");", "  mid u_m (", "    .clk(clk)", "  );", "endmodule",
		},
		["mid.sv"] = {
			"module mid (", "  input logic clk", ");", "  snk u_k (", "    .clk(clk)", "  );", "endmodule",
		},
		["ends.sv"] = {
			"module src (input logic clk, output logic [3:0] d);", "endmodule",
			"module snk (input logic clk, input logic [3:0] q);", "endmodule",
		},
		["flop.sv"] = {
			"module flop (input logic clk, rst_n);", "  logic r_d, d;", "  always_ff @(posedge clk) begin",
			"  if (!rst_n) begin", "  end else begin", "  end", "  end", "  src u_s (.clk(clk), .d(net));  ", "endmodule",
		},
	}
	for name, lines in pairs(files) do vim.fn.writefile(lines, dir .. "/" .. name) end

	vim.o.hidden, vim.o.swapfile, vim.o.columns, vim.o.lines = true, false, 160, 50
	local shown = {}
	vim.notify = function(msg) table.insert(shown, msg) end
	vim.opt.rtp:prepend(repo)
	require("lazyverilog").setup({ cmd = server, inlay_hints = false, folding = false })

	local function wait(what, done)
		if not vim.wait(15000, done, 20) then
			error(what .. " did not happen; shown: " .. vim.inspect(shown) ..
				"\nthe window holds: " .. vim.inspect(vim.api.nvim_buf_get_lines(0, 0, -1, false)))
		end
	end
	local function edit(name)
		vim.cmd("edit " .. vim.fn.fnameescape(dir .. "/" .. name))
		local buf = vim.api.nvim_get_current_buf()
		wait("attaching to " .. name, function()
			return #vim.lsp.get_clients({ name = "lazyverilog", bufnr = buf }) > 0
		end)
		return buf
	end
	local function text(buf) return table.concat(vim.api.nvim_buf_get_lines(buf, 0, -1, false), "\n") end
	local function file(name)
		local buf = vim.fn.bufnr(dir .. "/" .. name)
		return buf < 0 and "" or text(buf)
	end
	local function has(haystack, needle)
		assert(haystack:find(needle, 1, true), "no '" .. needle .. "' in:\n" .. haystack)
	end
	-- Presses `key` in the current window through its buffer-local mapping.
	local function press(mode, key) vim.fn.maparg(key, mode, false, true).callback() end
	local function title()
		local shape = vim.api.nvim_win_get_config(0)
		return shape.title and shape.title[1] and shape.title[1][1] or ""
	end
	-- The prompt whose title holds `what`, answered.
	local function answer(what, value)
		wait("the prompt '" .. what .. "'", function() return title():find(what, 1, true) ~= nil end)
		if value then
			vim.api.nvim_buf_set_lines(0, 0, -1, false, { value })
			press("i", "<CR>")
		else
			press("n", "<CR>")
		end
	end

	-- The tree knows the files the index has read.
	local top = edit("top.sv")
	local function tree_shown()
		for _, buf in ipairs(vim.api.nvim_list_bufs()) do
			if vim.api.nvim_buf_is_loaded(buf) and text(buf):find("^RtlTree %(Depth") then
				return text(buf):find("u_k", 1, true) ~= nil
			end
		end
	end
	wait("the whole tree", function()
		vim.cmd("silent! only")
		vim.api.nvim_set_current_buf(top)
		vim.cmd("RtlTree")
		return vim.wait(1000, tree_shown, 20)
	end)
	vim.cmd("silent! only")
	vim.api.nvim_set_current_buf(top)

	-- Asked from source to destination, whatever order the server lists them in.
	vim.cmd("Connect src snk")
	answer("Select src instance")
	answer("Source output port", "d")
	answer("Select snk instance")
	answer("Destination input port", "q")
	answer("Wire name", "w")
	answer("top.u_a [a]", "from_a")
	answer("top.u_b [b]", "into_b")
	answer("top.u_b.u_m [mid]", "into_mid")
	wait("the preview", function() return vim.fn.maparg("y", "n", false, true).callback ~= nil end)
	press("n", "y")
	wait("the connection", function() return file("mid.sv"):find("into_mid", 1, true) ~= nil end)
	has(file("top.sv"), "logic [3:0] w;")
	has(file("top.sv"), ".from_a(w)")
	has(file("top.sv"), ".into_b(w)")
	has(file("a.sv"), ".d(from_a)")
	has(file("b.sv"), ".into_mid(into_b)")
	has(file("mid.sv"), ".q(into_mid)")

	-- A name that is no module is refused with the server's words.
	shown = {}
	vim.cmd("Connect src nothere")
	wait("a refusal", function() return #shown > 0 end)
	has(shown[1], "nothere")

	-- Of a file that is still being read again the server has what it was before.
	wait("the interface", function()
		vim.cmd("silent! only")
		vim.api.nvim_set_current_buf(top)
		vim.cmd("Interface u_a u_b")
		return vim.wait(1000, function()
			return vim.api.nvim_get_current_buf() ~= top and text(0):find("into_b", 1, true) ~= nil
		end, 20)
	end)
	press("n", "q")

	local flop = edit("flop.sv")
	require("lazyverilog").autowire()
	wait("the AutoWire preview", function() return title():find("AutoWire", 1, true) ~= nil end)
	press("n", "y")
	wait("the wire", function() return text(flop):find("logic [3:0] net;", 1, true) ~= nil end)

	vim.cmd("Lint")
	wait("the lint window", function() return vim.bo.filetype == "lazyverilog-lint" end)
	has(text(0), "trailing whitespace")
	press("n", "q")

	vim.lsp.commands["lazyverilog.autoffAllPreview"](
		{ arguments = { vim.uri_from_bufnr(flop) } }, {})
	wait("the AutoFF preview", function() return title():find("AutoFF", 1, true) ~= nil end)
	press("n", "y")
	wait("the flop", function() return text(flop):find("r_d <= d", 1, true) ~= nil end)

	print("nvim-commands-smoke: ok")
	vim.cmd("qa!")
end

-- An error must exit nonzero rather than leave headless nvim waiting.
local ok, err = xpcall(main, debug.traceback)
if not ok then
	io.stderr:write("FAIL: " .. tostring(err) .. "\n")
	vim.cmd("cquit 1")
end
