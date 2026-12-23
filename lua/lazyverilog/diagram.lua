--- `:Diagram`: the modules of the current buffer as ASCII art.
---
--- The server draws; this file asks for the picture, shows it in a scratch
--- window and jumps from a block to the source.

local M = {}

local HEADER = 3 -- lines above the picture

local state = {
	bufnr      = nil, -- the diagram
	source_buf = nil,
	full       = false,
	modules    = {},
	blocks     = {},
	request    = 0, -- the newest request; answers to older ones are dropped
}

local function notify(msg, level)
	vim.notify("[LazyVerilog] Diagram: " .. msg, level or vim.log.levels.WARN)
end

-- The window of the diagram in this tab.
local function diagram_win()
	if not (state.bufnr and vim.api.nvim_buf_is_valid(state.bufnr)) then return nil end
	for _, win in ipairs(vim.api.nvim_tabpage_list_wins(0)) do
		if vim.api.nvim_win_get_buf(win) == state.bufnr then return win end
	end
end

-- The region of `regions` that row `row` (0-based, of the picture) is in.
local function region_at(regions, row)
	for _, region in ipairs(regions) do
		if row >= region.row and row <= region.endRow then return region end
	end
end

-- What the cursor of the diagram is on.
local function under_cursor()
	local row = vim.api.nvim_win_get_cursor(0)[1] - 1 - HEADER
	return region_at(state.modules, row), region_at(state.blocks, row)
end

local function jump_to(uri_or_buf, line, col)
	local target = type(uri_or_buf) == "number" and uri_or_buf or vim.uri_to_bufnr(uri_or_buf)
	local win = vim.fn.win_findbuf(target)[1]
		or (state.source_buf and vim.fn.win_findbuf(state.source_buf)[1])
	if win then
		vim.api.nvim_set_current_win(win)
	else
		vim.cmd("aboveleft split")
	end
	if vim.api.nvim_get_current_buf() ~= target then
		vim.cmd("normal! m'")
		local ok, err = pcall(vim.api.nvim_set_current_buf, target)
		if not ok then return notify(tostring(err), vim.log.levels.ERROR) end
		vim.bo[target].buflisted = true
	end
	pcall(vim.api.nvim_win_set_cursor, 0, { math.max(line, 1), col or 0 })
	vim.cmd("normal! zvzz")
end

local function jump_source()
	local module, block = under_cursor()
	local region = block or module
	if not region then return notify("no block here") end
	if not vim.api.nvim_buf_is_valid(state.source_buf) then return notify("the source buffer is gone") end
	jump_to(state.source_buf, region.line, 0)
end

local function jump_definition()
	local _, block = under_cursor()
	if not (block and block.defUri) then return notify("no module definition for this") end
	jump_to(block.defUri, block.defLine, block.defCol)
end

local function set_syntax()
	local links = {
		LazyVerilogDiagramTitle  = "Title",
		LazyVerilogKeyGuide      = "Comment",
		LazyVerilogDiagramModule = "Type",
		LazyVerilogDiagramMark   = "Special",
		LazyVerilogDiagramWarn   = "WarningMsg",
		LazyVerilogDiagramNote   = "Comment",
	}
	for group, target in pairs(links) do
		vim.api.nvim_set_hl(0, group, { link = target, default = true })
	end
	vim.cmd([=[
		syntax clear
		syntax match LazyVerilogDiagramTitle  /\%1l.*/
		syntax match LazyVerilogKeyGuide      /\%2l.*/
		syntax match LazyVerilogDiagramNote   /^  [^ |+-].*/ contains=LazyVerilogDiagramWarn
		syntax match LazyVerilogDiagramModule /\(| \)\@<=\(module\|interface\|program\) \S\+/
		syntax match LazyVerilogDiagramModule /\( : \)\@<=\S\+/
		syntax match LazyVerilogDiagramMark   /\[\(\(has a \)\?FIFO\|synchronizer?\|interface\|\S\+ flops\)[^\]]*\]/
		syntax match LazyVerilogDiagramWarn   /(module not found)\|(no driver)\|-?-\|=?=/
		syntax match LazyVerilogDiagramWarn   /^  \(syntax error\|module not found\|outputs without\|code an\).*/
	]=])
end

-- Row of the picture to put the cursor on.
local function start_row(target)
	for _, module in ipairs(state.modules) do
		if target.module == module.name then
			for _, block in ipairs(state.blocks) do
				if block.name == target.block and block.row >= module.row and block.endRow <= module.endRow then
					return block.row
				end
			end
			return module.row
		end
	end
	for _, module in ipairs(state.modules) do
		if target.line and target.line >= module.line and target.line <= module.endLine then
			return module.row
		end
	end
	return state.modules[1] and state.modules[1].row or 0
end

local function show(result, target)
	if target.refresh and not (state.bufnr and vim.api.nvim_buf_is_valid(state.bufnr)) then
		return -- closed while the answer was on its way
	end
	state.source_buf, state.full = target.source, target.full
	state.modules, state.blocks = result.modules, result.blocks
	if target.module and not target.refresh then
		local found = false
		for _, module in ipairs(state.modules) do found = found or module.name == target.module end
		if not found then notify(("no module %s in this buffer"):format(target.module)) end
	end
	local name = vim.fn.fnamemodify(vim.api.nvim_buf_get_name(state.source_buf), ":t")
	local lines = {
		("Diagram of %s%s"):format(name, state.full and " (full)" or ""),
		"Keys: [Enter] source  [d] module definition  [f] "
			.. (state.full and "overview" or "full") .. "  [r] refresh  [q] exit",
		"",
	}
	vim.list_extend(lines, result.lines)

	local win = diagram_win()
	if not win and target.refresh then
		win = vim.fn.win_findbuf(state.bufnr)[1] -- in another tab; the user has moved on
		if not win then return end
	elseif not win then
		if state.bufnr and vim.api.nvim_buf_is_valid(state.bufnr) then -- in another tab
			vim.api.nvim_buf_delete(state.bufnr, { force = true })
		end
		vim.cmd("botright split")
		win = vim.api.nvim_get_current_win()
		local buf = vim.api.nvim_create_buf(false, true)
		state.bufnr = buf
		vim.api.nvim_win_set_buf(win, buf)
		pcall(vim.api.nvim_buf_set_name, buf, "Diagram")
		vim.bo[buf].buftype = "nofile"
		vim.bo[buf].bufhidden = "wipe"
		vim.bo[buf].swapfile = false
		for option, value in pairs({
			wrap = false, number = false, relativenumber = false, list = false, spell = false,
			signcolumn = "no", foldcolumn = "0", foldenable = false, cursorline = true,
		}) do
			vim.api.nvim_set_option_value(option, value, { scope = "local", win = win })
		end
		local function map(key, fn, desc)
			vim.keymap.set("n", key, fn, { buffer = buf, silent = true, nowait = true, desc = desc })
		end
		map("<CR>", jump_source, "Go to the source of the block")
		map("d", jump_definition, "Go to the module of the instance")
		map("f", function() M.refresh(not state.full) end, "Toggle every wire on its own")
		map("r", function() M.refresh() end, "Draw again")
		map("q", function()
			state.request = state.request + 1 -- no answer opens it again
			vim.api.nvim_buf_delete(buf, { force = true })
		end, "Close")
	end
	if target.focus then vim.api.nvim_set_current_win(win) end
	vim.bo[state.bufnr].modifiable = true
	vim.api.nvim_buf_set_lines(state.bufnr, 0, -1, false, lines)
	vim.bo[state.bufnr].modifiable = false
	vim.api.nvim_win_call(win, function()
		set_syntax()
		pcall(vim.api.nvim_win_set_cursor, win, { start_row(target) + 1 + HEADER, 0 })
		vim.cmd("normal! zt")
	end)
end

-- `tries`: the server answers `pending` while it parses the newest text.
local function request(target, tries, id)
	if id ~= state.request then return end
	local source = target.source
	if not (source and vim.api.nvim_buf_is_valid(source)) then
		return notify("no source buffer")
	end
	local client = vim.lsp.get_clients({ bufnr = source, name = "lazyverilog" })[1]
	local function again()
		vim.defer_fn(function() request(target, tries - 1, id) end, 200)
	end
	if not client then
		-- One that just opened gets its client in a moment; other files never do.
		local filetype = vim.bo[source].filetype
		if tries > 0 and (filetype == "verilog" or filetype == "systemverilog") then return again() end
		return notify("no LSP client attached")
	end
	client:request("workspace/executeCommand", {
		command   = "lazyverilog.diagram",
		arguments = { vim.uri_from_bufnr(source), vim.o.columns, target.full and 1 or 0 },
	}, function(err, result)
		if id ~= state.request then return end
		if err then
			notify(tostring(err.message), vim.log.levels.ERROR)
		elseif type(result) ~= "table" then
			notify("nothing to draw for this buffer")
		elseif result.pending then
			if tries > 0 then again() else notify("the buffer is still being parsed; try again") end
		else
			show(result, target)
		end
	end, source)
end

local function ask(target)
	state.request = state.request + 1
	request(target, 50, state.request)
end

--- Draw again what is shown, on the same block.
---@param full? boolean  nil keeps the current form
function M.refresh(full)
	if full == nil then full = state.full end
	local module, block = under_cursor()
	ask({
		refresh = true, source = state.source_buf, full = full,
		module = module and module.name, block = block and block.name,
	})
end

--- Draw the current buffer.
---@param opts? { full?: boolean, module?: string }
---  full: one row per wire, no shortened names.  module: the one to go to;
---  the module under the cursor by default.
function M.open(opts)
	opts = opts or {}
	local source, line = vim.api.nvim_get_current_buf(), vim.api.nvim_win_get_cursor(0)[1]
	if source == state.bufnr then -- run in the diagram: the same source again
		if not opts.module then return M.refresh(opts.full == true) end
		source, line = state.source_buf, nil
	end
	ask({ focus = true, source = source, full = opts.full == true, module = opts.module, line = line })
end

function M.setup_command()
	vim.api.nvim_create_user_command("Diagram", function(opts)
		local full, module = false, nil
		for _, arg in ipairs(opts.fargs) do
			if arg == "full" and not full then
				full = true
			elseif not module then
				module = arg
			else
				return notify("Usage: :Diagram [full] [module]", vim.log.levels.ERROR)
			end
		end
		M.open({ full = full, module = module })
	end, {
		nargs    = "*",
		complete = function() return { "full" } end,
	})
end

return M
