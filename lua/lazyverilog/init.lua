--- LazyVerilog public API.
---
--- Minimal setup:
---   require('lazyverilog').setup()
---
--- Full example:
---   require('lazyverilog').setup({
---     on_attach = function(client, bufnr)
---       -- your keymaps / extra config here
---     end,
---   })
---
--- Formatting/linting behavior is configured in `lazyverilog.toml` at the
--- project root, not through setup().

local config   = require("lazyverilog.config")
local lsp      = require("lazyverilog.lsp")

local M        = {}
local _cfg     = nil

-- ---------------------------------------------------------------------------
-- RtlTree state
-- ---------------------------------------------------------------------------

local _rtltree = {
	bufnr      = nil, -- tree buffer handle
	source_buf = nil, -- source RTL buffer handle
	line_data  = {}, -- 1-indexed array: nil/guide rows or {name, file, line, col, depth}
	hl_ns      = nil, -- highlight namespace
	jumping    = false, -- guard: suppress BufEnter sync during jump
	command    = nil, -- last command used ("lazyverilog.rtlTree" or …Reverse)
	align      = nil, -- per-command align override (nil = setup() default)
}

-- Forward declaration so M.setup() can reference it before the definition below.
local _rtltree_sync

--- Show a floating window listing file:line locations that rename could not resolve.
local function _show_rename_unresolved(locations)
	local lines = { "Rename applied. Unresolved locations (manual update needed):", "" }
	for _, loc in ipairs(locations) do
		table.insert(lines, "  " .. loc)
	end
	local buf = vim.api.nvim_create_buf(false, true)
	vim.api.nvim_buf_set_lines(buf, 0, -1, false, lines)
	vim.bo[buf].bufhidden = "wipe"
	vim.bo[buf].modifiable = false
	local max_w = 0
	for _, l in ipairs(lines) do max_w = math.max(max_w, #l) end
	local width      = math.min(math.max(max_w + 4, 50), vim.o.columns - 10)
	local height     = math.min(#lines, math.floor(vim.o.lines * 0.4))
	local row        = math.floor((vim.o.lines - height) / 2)
	local col        = math.floor((vim.o.columns - width) / 2)
	local win        = vim.api.nvim_open_win(buf, true, {
		relative  = "editor",
		row       = row,
		col       = col,
		width     = width,
		height    = height,
		style     = "minimal",
		border    = "rounded",
		title     = " Rename: Unresolved ",
		title_pos = "center",
	})
	vim.wo[win].wrap = false
	vim.keymap.set("n", "q", "<cmd>close<cr>", { buffer = buf, silent = true })
	vim.keymap.set("n", "<Esc>", "<cmd>close<cr>", { buffer = buf, silent = true })
end

--- Show AutoFF preview floating window. On [y], calls apply_cmd with apply_args.
local function _autoff_show_preview(title, pairs, client, bufnr, apply_cmd, apply_args)
	local lines = { title, "" }
	local has_reset, has_capture = false, false
	for _, p in ipairs(pairs) do
		if p.missing_if then has_reset = true end
		if p.missing_else then has_capture = true end
	end
	if has_reset then
		table.insert(lines, "  Reset (if) block:")
		for _, p in ipairs(pairs) do
			if p.missing_if then
				table.insert(lines, string.format("    %s <= '0;", p.dst))
			end
		end
		table.insert(lines, "")
	end
	if has_capture then
		table.insert(lines, "  Capture (else) block:")
		for _, p in ipairs(pairs) do
			if p.missing_else then
				table.insert(lines, string.format("    %s <= %s;", p.dst, p.src))
			end
		end
		table.insert(lines, "")
	end
	table.insert(lines, "  [y] Apply   [n/Esc/q] Cancel")

	local width  = math.min(80, math.max(44, vim.o.columns - 20))
	local height = math.min(30, math.max(5, #lines))
	local row    = math.floor((vim.o.lines - height) / 2)
	local col    = math.floor((vim.o.columns - width) / 2)

	local buf    = vim.api.nvim_create_buf(false, true)
	vim.api.nvim_buf_set_option(buf, "buftype", "nofile")
	vim.api.nvim_buf_set_option(buf, "bufhidden", "wipe")
	vim.api.nvim_buf_set_option(buf, "buflisted", false)
	vim.api.nvim_buf_set_option(buf, "swapfile", false)
	vim.api.nvim_buf_set_lines(buf, 0, -1, false, lines)
	vim.api.nvim_buf_set_option(buf, "modifiable", false)

	local win = vim.api.nvim_open_win(buf, true, {
		relative  = "editor",
		row       = row,
		col       = col,
		width     = width,
		height    = height,
		style     = "minimal",
		border    = "rounded",
		title     = " AutoFF Preview ",
		title_pos = "center",
	})

	local ns = vim.api.nvim_create_namespace("lazyverilog_autoff_preview")
	vim.api.nvim_buf_add_highlight(buf, ns, "Title", 0, 0, -1)
	vim.api.nvim_buf_add_highlight(buf, ns, "DiagnosticInfo", #lines - 1, 0, -1)

	local function close()
		if vim.api.nvim_win_is_valid(win) then vim.api.nvim_win_close(win, true) end
	end

	local function apply()
		close()
		client:request("workspace/executeCommand", {
			command   = apply_cmd,
			arguments = apply_args,
		}, function(aerr, edit)
			if aerr then
				vim.notify("[LazyVerilog] AutoFF apply: " .. tostring(aerr.message),
					vim.log.levels.ERROR)
				return
			end
			if edit and edit.changes then
				vim.lsp.util.apply_workspace_edit(edit, client.offset_encoding or "utf-8")
			end
		end, bufnr)
	end

	local ko = { noremap = true, silent = true, buffer = buf }
	vim.keymap.set("n", "y", apply, ko)
	vim.keymap.set("n", "n", close, ko)
	vim.keymap.set("n", "<Esc>", close, ko)
	vim.keymap.set("n", "q", close, ko)
	_ = win
end

--- Shared handler body for autoff/autoffAll code action commands.
local function _autoff_command_handler(preview_cmd, preview_args, apply_cmd, apply_args, ctx)
	local client = vim.lsp.get_client_by_id(ctx.client_id)
	if not client then return end
	local uri   = preview_args[1]
	local bufnr = vim.uri_to_bufnr(uri)
	client:request("workspace/executeCommand", {
		command   = preview_cmd,
		arguments = preview_args,
	}, function(err, result)
		if err or not result or result.error then
			local msg = (result and result.error) or tostring(err)
			local lvl = (result and result.warn) and vim.log.levels.WARN or vim.log.levels.ERROR
			vim.notify("[LazyVerilog] AutoFF: " .. (msg or "error"), lvl)
			return
		end
		if not result.pairs or #result.pairs == 0 then
			vim.notify("[LazyVerilog] AutoFF: nothing to insert", vim.log.levels.INFO)
			return
		end
		vim.schedule(function()
			_autoff_show_preview(
				"AutoFF: Insert flip-flop assignments?",
				result.pairs, client, bufnr, apply_cmd, apply_args
			)
		end)
	end, bufnr)
end

---@param user_config? table
function M.setup(user_config)
	-- The plugin calls the LSP client with the method syntax (client:request) that
	-- Neovim 0.11 introduced; on 0.10 every command would fail later with an
	-- obscure argument error, so refuse up front with a clear message.
	if vim.fn.has("nvim-0.11") ~= 1 then
		vim.notify("[LazyVerilog] requires Neovim 0.11 or newer (running "
			.. tostring(vim.version()) .. ")", vim.log.levels.ERROR)
		return
	end
	_cfg = config.resolve(user_config)

	-- A user may install LazyVerilog as an ft-lazy plugin:
	--
	--   {
	--     "lazyverilog/LazyVerilog",
	--     ft = { "systemverilog", "verilog" },
	--     config = function() require("lazyverilog").setup() end,
	--   }
	--
	-- In that setup, lazy.nvim loads this module *because* the current buffer's
	-- FileType event already fired.  Therefore it is not enough to only register
	-- a future FileType autocmd below; setup() must also attach the LSP to any
	-- already-open matching buffers.  Keep the extension mapping here as well so
	-- a clean Neovim profile that has no SystemVerilog filetype rules still gets
	-- a usable filetype before the LazyVerilog autocmds run.
	--
	-- `extensions` (#215) feeds both the mapping and the filename autocmds
	-- below.  An extension Neovim has no rule for is "systemverilog"; the server
	-- parses every file the same way whatever its filetype.
	local known_filetype = { sv = "systemverilog", svh = "systemverilog", v = "verilog", vh = "verilog" }
	local extensions = _cfg.extensions or {}
	local valid = type(extensions) == "table"
	if valid then
		for k, ext in pairs(extensions) do
			if type(k) ~= "number" or type(ext) ~= "string" or ext:gsub("^%.", "") == "" then
				valid = false
				break
			end
		end
	end
	if not valid then
		extensions = config.defaults.extensions
		if not M._warned_extensions then
			M._warned_extensions = true
			vim.notify(
				"[LazyVerilog] extensions must be a list of non-empty strings such as "
					.. '{ "sv", "v" }; using the default list.',
				vim.log.levels.ERROR
			)
		end
	end
	local extension_filetypes, extension_patterns = {}, {}
	for _, ext in ipairs(extensions) do
		ext = ext:gsub("^%.", "")
		extension_filetypes[ext] = known_filetype[ext] or "systemverilog"
		table.insert(extension_patterns, "*." .. ext)
	end
	vim.filetype.add({ extension = extension_filetypes })

	local function is_lazyverilog_filetype(ft)
		for _, configured in ipairs(_cfg.filetypes or {}) do
			if ft == configured then
				return true
			end
		end
		return false
	end

	local function start_for_buffer(bufnr)
		if not vim.api.nvim_buf_is_valid(bufnr) then
			return
		end
		if not vim.api.nvim_buf_is_loaded(bufnr) then
			return
		end
		local name = vim.api.nvim_buf_get_name(bufnr)
		if name == "" then
			return
		end

		-- If setup() runs before filetype detection has populated the buffer, ask
		-- Neovim to detect it now from the filename.  Passing the filename is more
		-- reliable than passing only the buffer in a minimal clean profile where
		-- normal filetype detection has not run yet.
		if vim.bo[bufnr].filetype == "" then
			local detected = vim.filetype.match({ filename = name, buf = bufnr })
			if detected then
				vim.bo[bufnr].filetype = detected
			end
		end

		if not is_lazyverilog_filetype(vim.bo[bufnr].filetype) then
			return
		end
		if not vim.lsp.get_clients({ bufnr = bufnr, name = "lazyverilog" })[1] then
			lsp.start(_cfg, bufnr)
		end
	end

	-- Register an autocommand that starts the server when a SV/V file is opened.
	vim.api.nvim_create_augroup("LazyVerilog", { clear = true })
	vim.api.nvim_create_autocmd("FileType", {
		group    = "LazyVerilog",
		pattern  = _cfg.filetypes,
		callback = function(ev)
			-- vim.lsp.start() deduplicates: reuses an existing client with the same
			-- name and root_dir, and attaches it to the current buffer.  We must call
			-- it for EVERY matching buffer so that files opened later (e.g. via netrw)
			-- also get didOpen / didChange / didSave events sent to the server.
			start_for_buffer(ev.buf)
		end,
		desc     = "Start lazyverilog LSP server",
	})

	-- An empty pattern list would mean "*": no extensions, no filename autocmds.
	if #extension_patterns > 0 then
		vim.api.nvim_create_autocmd({ "BufReadPost", "BufNewFile", "BufWinEnter" }, {
			group    = "LazyVerilog",
			pattern  = extension_patterns,
			callback = function(ev)
				-- A completely clean Neovim profile may not have filetype detection turned
				-- on yet.  Start from the filename as a fallback so release smoke tests and
				-- minimal user configs still attach the LSP.
				start_for_buffer(ev.buf)
			end,
			desc     = "Start lazyverilog LSP server for SV/V filenames",
		})
	end

	-- Attach immediately to buffers whose FileType event already fired before this
	-- plugin was loaded.  This is the normal path when lazy.nvim loads the plugin
	-- from an `ft = ...` specification.
	for _, bufnr in ipairs(vim.api.nvim_list_bufs()) do
		start_for_buffer(bufnr)
	end

	-- No BufWritePre hook here: the server advertises willSaveWaitUntil, and
	-- Neovim's LSP client sends it on every write and applies the edits.  The
	-- server formats there only when [format].enable_format_on_save is set.

	-- Sync RtlTree highlight when switching to an RTL buffer.
	if #extension_patterns > 0 then
		vim.api.nvim_create_autocmd("BufEnter", {
			group    = "LazyVerilog",
			pattern  = extension_patterns,
			callback = function()
				_rtltree_sync(vim.api.nvim_get_current_buf())
			end,
			desc     = "Sync RtlTree highlight with current buffer",
		})
	end

	-- Notify the server when the project config is saved from Neovim.  The LSP
	-- module also installs a libuv watcher for external mtime/content changes,
	-- but this BufWritePost path is a useful fallback on platforms/filesystems
	-- where file watching is unavailable or coalesced away.
	vim.api.nvim_create_autocmd("BufWritePost", {
		group    = "LazyVerilog",
		pattern  = "lazyverilog.toml",
		callback = function(ev)
			lsp.notify_config_changed_for_path(ev.file, "lazyverilog.toml saved")
		end,
		desc     = "Notify LazyVerilog LSP after lazyverilog.toml changes",
	})

	-- Register :Interface <inst> or :Interface <inst1> <inst2> user command.
	--
	-- Use `nargs = "*"` instead of `"+"` so Neovim dispatches zero-argument
	-- calls to this callback.  That lets us show LazyVerilog's command-specific
	-- usage text instead of Neovim stopping earlier with the generic:
	--
	--     E471: Argument required
	--
	-- Examples:
	--   :Interface u_cpu
	--   :Interface u_cpu u_bus
	--   :Interface              " Shows the usage notification below.
	vim.api.nvim_create_user_command("Interface", function(opts)
		local args = vim.split(vim.trim(opts.args), "%s+")
		if #args < 1 or args[1] == "" then
			vim.notify("[LazyVerilog] Usage: :Interface <inst>  or  :Interface <inst1> <inst2>",
				vim.log.levels.ERROR)
			return
		end
		if #args == 1 then
			M.single_interface(args[1])
		else
			M.interface(args[1], args[2])
		end
	end, { nargs = "*" })

	-- Register :RtlTree / :RtlTreeReverse [align|noalign] user commands.  The
	-- optional argument overrides `rtltree.align` from setup() for this tree.
	local function rtltree_command(name, fn)
		vim.api.nvim_create_user_command(name, function(opts)
			local arg = vim.trim(opts.args)
			if arg == "" then
				fn()
			elseif arg == "align" or arg == "noalign" then
				fn({ align = arg == "align" })
			else
				vim.notify("[LazyVerilog] Usage: :" .. name .. " [align|noalign]", vim.log.levels.ERROR)
			end
		end, {
			nargs    = "?",
			complete = function() return { "align", "noalign" } end,
		})
	end
	rtltree_command("RtlTree", M.rtltree)
	rtltree_command("RtlTreeReverse", M.rtltreereverse)

	-- Register :Diagram [full] [module] user command.
	require("lazyverilog.diagram").setup_command()

	-- Register :Lint user command.
	vim.api.nvim_create_user_command("Lint", function()
		M.lint()
	end, { nargs = 0 })

	-- Register :LintAll user command.
	vim.api.nvim_create_user_command("LintAll", function()
		M.lint_all()
	end, { nargs = 0 })

	-- Register :Connect <module1> <module2> user command.
	vim.api.nvim_create_user_command("Connect", function(opts)
		local args = vim.split(vim.trim(opts.args), "%s+")
		if #args < 2 or args[1] == "" or args[2] == "" then
			vim.notify("[LazyVerilog] Usage: :Connect <module1> <module2>", vim.log.levels.ERROR)
			return
		end
		M.connect(args[1], args[2])
	end, { nargs = "*" })

	-- Register :Format user command.  With a visual range, only those lines are edited.
	vim.api.nvim_create_user_command("Format", function(opts)
		M.format(opts.range > 0 and "v" or "n", opts.line1, opts.line2)
	end, { range = true })

	-- Register server→client notification for partial renames.
	vim.lsp.handlers["lazyverilog/renameUnresolved"] = function(err, result, _ctx, _config)
		if err or not result or not result.locations or #result.locations == 0 then return end
		vim.schedule(function() _show_rename_unresolved(result.locations) end)
	end

	-- AutoFF: intercept code-action commands client-side to show the floating
	-- confirmation preview.  Some server versions/code paths return the preview
	-- command directly (`lazyverilog.autoffPreview`), while older/local wrappers may
	-- use the shorter client-only command (`lazyverilog.autoff`).  Register both so
	-- Neovim does not fall back to a plain workspace/executeCommand request that
	-- returns preview JSON without displaying the confirmation window.
	local function handle_autoff_preview_command(cmd, ctx)
		local uri  = cmd.arguments and cmd.arguments[1]
		local line = cmd.arguments and cmd.arguments[2]
		if not uri then return end
		_autoff_command_handler(
			"lazyverilog.autoffPreview", { uri, line },
			"lazyverilog.autoffApply", { uri, line },
			ctx
		)
	end

	vim.lsp.commands["lazyverilog.autoff"] = handle_autoff_preview_command
	vim.lsp.commands["lazyverilog.autoffPreview"] = handle_autoff_preview_command

	local function handle_autoff_all_preview_command(cmd, ctx)
		local uri = cmd.arguments and cmd.arguments[1]
		if not uri then return end
		_autoff_command_handler(
			"lazyverilog.autoffAllPreview", { uri },
			"lazyverilog.autoffAllApply", { uri },
			ctx
		)
	end

	vim.lsp.commands["lazyverilog.autoffAll"] = handle_autoff_all_preview_command
	vim.lsp.commands["lazyverilog.autoffAllPreview"] = handle_autoff_all_preview_command

	-- "Register FOO as ... in lazyverilog.toml": Neovim applies the action's edit
	-- to the toml buffer, then runs this.  The server computed the edit from the
	-- file on disk and never sees the buffer, so an unsaved toml would neither
	-- reload the config nor reach the next action (a second accept would add
	-- [format.macros] twice).  Save it when the buffer is now exactly the text the
	-- edit was computed for -- it had no unsaved changes before -- and otherwise
	-- leave the user's changes alone and ask them to save.
	vim.lsp.commands["lazyverilog.macroRoleRegistered"] = function(cmd, _ctx)
		local uri = cmd.arguments and cmd.arguments[1]
		local expected = cmd.arguments and cmd.arguments[2]
		if type(uri) ~= "string" or type(expected) ~= "string" then return end
		local bufnr = vim.uri_to_bufnr(uri)
		if not vim.api.nvim_buf_is_loaded(bufnr) or not vim.bo[bufnr].modified then return end
		local lines = vim.api.nvim_buf_get_lines(bufnr, 0, -1, false)
		local text = table.concat(lines, "\n")
		expected = expected:gsub("\r\n", "\n")
		-- Compared without trailing newlines: how a buffer ends depends on
		-- 'eol'/'fixeol' and on where the edit landed (an empty toml, or one
		-- without a final newline, keeps an extra empty last line).
		local function trimmed(t)
			return (t:gsub("\n+$", ""))
		end
		if trimmed(text) == trimmed(expected) then
			-- That extra empty line would be written as a blank line.
			if #lines > 1 and lines[#lines] == "" and text == expected and vim.bo[bufnr].fixeol then
				vim.api.nvim_buf_set_lines(bufnr, #lines - 1, #lines, false, {})
			end
			vim.api.nvim_buf_call(bufnr, function()
				vim.cmd("silent update")
			end)
		else
			vim.notify("[LazyVerilog] Check and save lazyverilog.toml to apply the new macro role.",
				vim.log.levels.WARN)
		end
	end

	-- AutoWire: intercept code-action command client-side to show floating preview.
	vim.lsp.commands["lazyverilog.autowire"] = function(_cmd, _ctx)
		M.autowire()
	end

	-- `include "sub/" folder items carry VS Code's command to reopen the menu
	-- (#214).  Neovim has no such command; without one it reports an error on
	-- accept.  Kept if another plugin already defines it.
	vim.lsp.commands["editor.action.triggerSuggest"] = vim.lsp.commands["editor.action.triggerSuggest"]
		or function()
			vim.schedule(function()
				local ok, cmp = pcall(require, "cmp")
				local ok_blink, blink = pcall(require, "blink.cmp")
				if ok then
					cmp.complete()
				elseif ok_blink and type(blink.show) == "function" then
					pcall(blink.show)
				elseif vim.lsp.completion and vim.lsp.completion.get then
					vim.lsp.completion.get()
				end
			end)
		end
end

--- Expose the resolved config for inspection / testing.
function M.get_config()
	return _cfg
end

-- ---------------------------------------------------------------------------
-- RtlTree helpers
-- ---------------------------------------------------------------------------

-- Highlight groups for the parts of a tree row.  `default = true` keeps any
-- user override; linking a group to `Normal` renders that part as plain text.
-- Called on every render so a `:colorscheme` (which clears links) recovers.
local function _rtltree_define_hl()
	local links = {
		LazyVerilogRtlTreeTitle    = "Title",
		LazyVerilogKeyGuide        = "Comment",
		LazyVerilogRtlTreeModule   = "Type",
		LazyVerilogRtlTreeInstance = "Identifier",
		LazyVerilogRtlTreeFile     = "Comment",
		LazyVerilogRtlTreeGuide    = "NonText",
		LazyVerilogRtlTreeMarker   = "WarningMsg",
	}
	for group, target in pairs(links) do
		pcall(vim.api.nvim_set_hl, 0, group, { link = target, default = true })
	end
end

local _rtltree_path_modes = { cwd = true, project = true, tail = true, absolute = true }
local _rtltree_warned_path_mode = false

-- Resolve `setup({ rtltree = { path } })`; unknown values warn once, use "cwd".
local function _rtltree_path_mode()
	local mode = _cfg and _cfg.rtltree and _cfg.rtltree.path
	if mode == nil then return "cwd" end
	if _rtltree_path_modes[mode] then return mode end
	if not _rtltree_warned_path_mode then
		_rtltree_warned_path_mode = true
		vim.notify("[LazyVerilog] rtltree.path must be \"cwd\", \"project\", \"tail\" or "
			.. "\"absolute\"; got " .. vim.inspect(mode) .. ", using \"cwd\"", vim.log.levels.WARN)
	end
	return "cwd"
end

-- Local path of a node's file (the server sends absolute file:// URIs).
local function _rtltree_fname(file)
	return file:match("^file://") and vim.uri_to_fname(file) or file
end

-- Comparable form of a path: normalized, case-folded on Windows.
local function _rtltree_path_key(path)
	path = vim.fs.normalize(path)
	return vim.fn.has("win32") == 1 and path:lower() or path
end

-- Display form of a node's file.
-- `cache` memoizes the "project" root lookup per directory for one render.
local function _rtltree_display_path(file, mode, cache)
	local path = _rtltree_fname(file)
	if mode == "absolute" then
		return path
	elseif mode == "tail" then
		return vim.fn.fnamemodify(path, ":t")
	elseif mode == "project" then
		local dir = vim.fs.dirname(path)
		local root = cache[dir]
		if root == nil then
			root = vim.fs.root(path, "lazyverilog.toml") or false
			cache[dir] = root
		end
		if root then
			local norm_root = vim.fs.normalize(root)
			local norm_path = vim.fs.normalize(path)
			if norm_path:sub(1, #norm_root + 1) == norm_root .. "/" then
				return norm_path:sub(#norm_root + 2)
			end
		end
		return path
	end
	return vim.fn.fnamemodify(path, ":~:.")
end

-- Collect one tree node (recursive) as a row record of separate parts.
-- Appends to `rows` and `line_data`; `_rtltree_layout` turns rows into text.
local function _rtltree_render(node, rows, line_data, prefix, is_last, depth, opts)
	local row = { guide = "", name = node.name or "", inst = "", file = "", marker = "" }
	if opts.show_instance_name and node.inst and node.inst ~= "" and node.inst ~= node.name then
		row.inst = "(" .. node.inst .. ")"
	end
	if opts.show_file and node.file and node.file ~= "" then
		row.file = "[" .. _rtltree_display_path(node.file, opts.path_mode, opts.path_cache) .. "]"
	end
	if node.recursive then
		row.marker = "<recursive>"
	elseif node.unknown then
		row.marker = "<unknown>"
	end
	if depth > 0 then
		row.guide = prefix .. (is_last and "└─ " or "├─ ")
	end
	table.insert(rows, row)
	table.insert(line_data, {
		name  = node.name,
		file  = node.file,
		line  = node.line,
		col   = node.col,
		depth = depth,
	})

	local children = node.children or {}
	local n = #children
	for i, child in ipairs(children) do
		local child_is_last = (i == n)
		local child_prefix
		if depth == 0 then
			child_prefix = ""
		else
			child_prefix = prefix .. (is_last and "   " or "│  ")
		end
		_rtltree_render(child, rows, line_data, child_prefix, child_is_last, depth + 1, opts)
	end
end

-- Turn row records into text lines plus highlight spans.  Span columns are
-- byte offsets (extmark columns); alignment pads by display width, since the
-- tree guides are multibyte.  Unaligned output matches the historical layout.
local function _rtltree_layout(rows, align)
	local w_name, w_inst = 0, 0
	if align then
		for _, r in ipairs(rows) do
			w_name = math.max(w_name, vim.fn.strdisplaywidth(r.guide .. r.name))
			w_inst = math.max(w_inst, vim.fn.strdisplaywidth(r.inst))
		end
	end
	local any_inst = w_inst > 0

	local lines, spans = {}, {}
	for _, r in ipairs(rows) do
		local parts, hl = {}, {}
		local len = 0
		local function put(text, group)
			if text == "" then return end
			if group then table.insert(hl, { group, len, len + #text }) end
			table.insert(parts, text)
			len = len + #text
		end
		local function pad(n)
			if n > 0 then put(string.rep(" ", n)) end
		end

		put(r.guide, "LazyVerilogRtlTreeGuide")
		put(r.name, "LazyVerilogRtlTreeModule")
		local has_tail = r.inst ~= "" or r.file ~= "" or r.marker ~= ""
		if align then
			if has_tail then
				pad(w_name - vim.fn.strdisplaywidth(r.guide .. r.name))
				if any_inst then
					put(" ")
					put(r.inst, "LazyVerilogRtlTreeInstance")
					if r.file ~= "" or r.marker ~= "" then
						pad(w_inst - vim.fn.strdisplaywidth(r.inst))
					end
				end
			end
		elseif r.inst ~= "" then
			put(" ")
			put(r.inst, "LazyVerilogRtlTreeInstance")
		end
		if r.file ~= "" then
			put("  ")
			put(r.file, "LazyVerilogRtlTreeFile")
		end
		if r.marker ~= "" then
			put("  ")
			put(r.marker, "LazyVerilogRtlTreeMarker")
		end
		table.insert(lines, table.concat(parts))
		table.insert(spans, hl)
	end
	return lines, spans
end

local function _rtltree_stats(node, depth)
	if not node then
		return 0, 0
	end

	local rows = 1
	local max_depth = depth
	for _, child in ipairs(node.children or {}) do
		local child_rows, child_max_depth = _rtltree_stats(child, depth + 1)
		rows = rows + child_rows
		max_depth = math.max(max_depth, child_max_depth)
	end
	return rows, max_depth
end

-- foldexpr accessor (called from Neovim via v:lua).
function M._rtltree_foldexpr(lnum)
	local data = _rtltree.line_data[lnum]
	if not data or data.guide or data.depth == nil then return "0" end
	return tostring(data.depth)
end

local function _rtltree_jump(split_cmd)
	local row  = vim.api.nvim_win_get_cursor(0)[1]
	local data = _rtltree.line_data[row]
	if not data or not data.file or data.file == "" then
		vim.notify("[LazyVerilog] no definition for this node", vim.log.levels.WARN)
		return
	end
	local path = _rtltree_fname(data.file)

	local function place_cursor()
		-- Server lines are 1-based, with 0/nil meaning "unknown".  Columns are
		-- 0-based, matching nvim_win_set_cursor().  When older servers do not
		-- provide locations, opening the file still succeeds and the cursor is
		-- left wherever Neovim places it.
		if data.line and data.line > 0 then
			pcall(vim.api.nvim_win_set_cursor, 0, { data.line, math.max(data.col or 0, 0) })
			vim.cmd("normal! zvzz")
		end
	end

	if split_cmd then
		vim.cmd(split_cmd .. " " .. vim.fn.fnameescape(path))
		place_cursor()
		return
	end

	-- Jump in the source window, preserving tree window.
	-- Guard against the BufEnter autocmd firing mid-jump.
	_rtltree.jumping = true
	for _, win in ipairs(vim.api.nvim_list_wins()) do
		if _rtltree.source_buf and vim.api.nvim_win_get_buf(win) == _rtltree.source_buf then
			vim.api.nvim_set_current_win(win)
			vim.cmd("edit " .. vim.fn.fnameescape(path))
			place_cursor()
			_rtltree.jumping = false
			return
		end
	end
	vim.cmd("edit " .. vim.fn.fnameescape(path))
	place_cursor()
	_rtltree.jumping = false
end

local function _rtltree_build_buf(lines, spans)
	local buf = vim.api.nvim_create_buf(false, true)
	pcall(vim.api.nvim_buf_set_name, buf, "RtlTree")

	vim.api.nvim_buf_set_option(buf, "buftype", "nofile")
	vim.api.nvim_buf_set_option(buf, "bufhidden", "wipe")
	vim.api.nvim_buf_set_option(buf, "buflisted", false)
	vim.api.nvim_buf_set_option(buf, "swapfile", false)
	vim.api.nvim_buf_set_option(buf, "modifiable", true)
	vim.api.nvim_buf_set_lines(buf, 0, -1, false, lines)
	vim.api.nvim_buf_set_option(buf, "modifiable", false)
	vim.api.nvim_buf_set_option(buf, "readonly", true)
	_rtltree_define_hl()
	-- Static per-render highlights.  Kept apart from `_rtltree.hl_ns`, which
	-- `_rtltree_sync` clears on every BufEnter.
	local ns = vim.api.nvim_create_namespace("LazyVerilogRtlTreeGuide")
	vim.api.nvim_buf_add_highlight(buf, ns, "LazyVerilogRtlTreeTitle", 0, 0, -1)
	vim.api.nvim_buf_add_highlight(buf, ns, "LazyVerilogKeyGuide", 1, 0, -1)
	for row, row_spans in pairs(spans) do
		for _, s in ipairs(row_spans) do
			vim.api.nvim_buf_set_extmark(buf, ns, row - 1, s[2], {
				end_col  = s[3],
				hl_group = s[1],
			})
		end
	end

	local function map(key, fn)
		vim.keymap.set("n", key, fn, { noremap = true, silent = true, buffer = buf })
	end

	map("<CR>", function() _rtltree_jump(nil) end)
	map("o", function() _rtltree_jump("split") end)
	map("v", function() _rtltree_jump("vsplit") end)
	map("t", function() _rtltree_jump("tabedit") end)
	map("r", function() M._rtltree_refresh() end)
	map("q", function() vim.api.nvim_buf_delete(buf, { force = true }) end)

	return buf
end

local function _rtltree_show(tree, source_buf)
	local opts = { show_instance_name = true, show_file = true }
	if tree.show_instance_name ~= nil then
		opts.show_instance_name = tree.show_instance_name
	end
	if tree.show_file ~= nil then
		opts.show_file = tree.show_file
	end
	if _cfg and _cfg.rtltree then
		if _cfg.rtltree.show_instance_name ~= nil then
			opts.show_instance_name = _cfg.rtltree.show_instance_name
		end
		if _cfg.rtltree.show_file ~= nil then
			opts.show_file = _cfg.rtltree.show_file
		end
	end

	opts.path_mode  = _rtltree_path_mode()
	opts.path_cache = {}

	local align = _rtltree.align
	if align == nil then
		align = (_cfg and _cfg.rtltree and _cfg.rtltree.align) == true
	end

	local instance_rows, max_depth = _rtltree_stats(tree, 0)
	local lines     = {
		string.format("RtlTree (Depth: %d / Instance: %d)", max_depth + 1, instance_rows),
		"Keys: [Enter] jump  [o] split  [v] vsplit  [t] tab  [r] refresh  [q] exit",
		"",
	}
	local line_data = {
		{ guide = true },
		{ guide = true },
		{ guide = true },
	}
	local rows = {}
	_rtltree_render(tree, rows, line_data, "", true, 0, opts)
	local tree_lines, tree_spans = _rtltree_layout(rows, align)
	local spans = {}
	for i, l in ipairs(tree_lines) do
		table.insert(lines, l)
		spans[#lines] = tree_spans[i]
	end

	-- Find existing tree window
	local tree_win = nil
	if _rtltree.bufnr and vim.api.nvim_buf_is_valid(_rtltree.bufnr) then
		for _, win in ipairs(vim.api.nvim_list_wins()) do
			if vim.api.nvim_win_get_buf(win) == _rtltree.bufnr then
				tree_win = win
				break
			end
		end
	end

	local source_win = vim.api.nvim_get_current_win()
	if not tree_win then
		vim.cmd("vsplit")
		tree_win = vim.api.nvim_get_current_win()
		vim.api.nvim_set_current_win(source_win)
	end

	local buf           = _rtltree_build_buf(lines, spans)

	_rtltree.bufnr      = buf
	_rtltree.source_buf = source_buf
	_rtltree.line_data  = line_data
	-- command is set by the caller before _rtltree_show is invoked
	if not _rtltree.hl_ns then
		_rtltree.hl_ns = vim.api.nvim_create_namespace("RtlTreeHighlight")
	end

	vim.api.nvim_win_set_buf(tree_win, buf)
	vim.api.nvim_win_call(tree_win, function()
		vim.wo.wrap           = false
		vim.wo.number         = false
		vim.wo.relativenumber = false
		vim.wo.foldmethod     = "expr"
		vim.wo.foldexpr       = "v:lua.require('lazyverilog')._rtltree_foldexpr(v:lnum)"
		vim.wo.foldlevel      = 99
		vim.wo.foldenable     = true
	end)
end

local function _rtltree_find_client(source_buf)
	-- Try source buffer first; fall back to any attached lazyverilog client
	-- (needed when the tree buffer, not the source buffer, is focused).
	local clients = vim.lsp.get_clients({ bufnr = source_buf, name = "lazyverilog" })
	if #clients == 0 then
		clients = vim.lsp.get_clients({ name = "lazyverilog" })
	end
	return vim.tbl_filter(function(c) return c.name == "lazyverilog" end, clients)[1]
end

local function _rtltree_request(source_buf, command, retries)
	local uri    = vim.uri_from_bufnr(source_buf)
	local client = _rtltree_find_client(source_buf)

	if not client then
		if retries > 0 then
			if _cfg then lsp.start(_cfg, bufnr) end
			vim.defer_fn(function()
				_rtltree_request(source_buf, command, retries - 1)
			end, 500)
		else
			vim.notify("[LazyVerilog] no LSP client attached", vim.log.levels.WARN)
		end
		return
	end

	client:request("workspace/executeCommand", {
		command   = command,
		arguments = { uri },
	}, function(err, result)
		if err then
			vim.notify("[LazyVerilog] RtlTree: " .. tostring(err.message), vim.log.levels.ERROR)
			return
		end
		if not result then
			vim.notify("[LazyVerilog] RtlTree: no hierarchy found", vim.log.levels.WARN)
			return
		end
		vim.schedule(function()
			_rtltree_show(result, source_buf)
		end)
	end, source_buf)
end

function M._rtltree_refresh()
	local src = _rtltree.source_buf
	if not (src and vim.api.nvim_buf_is_valid(src)) then
		vim.notify("[LazyVerilog] RtlTree: no source buffer", vim.log.levels.WARN)
		return
	end
	local cmd = _rtltree.command or "lazyverilog.rtlTree"
	_rtltree_request(src, cmd, 3)
end

-- Highlight the tree node whose file matches the currently focused buffer.
-- Assigned (not declared) here so it fills the forward declaration above.
_rtltree_sync = function(bufnr)
	if _rtltree.jumping then return end
	if not (_rtltree.bufnr and vim.api.nvim_buf_is_valid(_rtltree.bufnr)) then return end
	if not _rtltree.hl_ns then return end

	local current_path = vim.api.nvim_buf_get_name(bufnr)
	if current_path == "" then return end
	current_path = _rtltree_path_key(current_path)

	vim.api.nvim_buf_clear_namespace(_rtltree.bufnr, _rtltree.hl_ns, 0, -1)

	for i, data in ipairs(_rtltree.line_data) do
		if data.file and data.file ~= "" then
			if _rtltree_path_key(_rtltree_fname(data.file)) == current_path then
				vim.api.nvim_buf_add_highlight(
					_rtltree.bufnr, _rtltree.hl_ns, "CursorLine", i - 1, 0, -1
				)
			end
		end
	end
end

-- ---------------------------------------------------------------------------
-- Public RtlTree API
-- ---------------------------------------------------------------------------

--- Open the module hierarchy for the current buffer.
---@param opts? { align?: boolean }  `align` overrides `setup({ rtltree = { align } })`
---  for this tree (kept across `r` refreshes); nil uses the config default.
function M.rtltree(opts)
	local cmd = "lazyverilog.rtlTree"
	_rtltree.command = cmd
	_rtltree.align = opts and opts.align
	_rtltree_request(vim.api.nvim_get_current_buf(), cmd, 3)
end

--- Open the reverse hierarchy (where the current module is instantiated).
---@param opts? { align?: boolean }  see M.rtltree()
function M.rtltreereverse(opts)
	local cmd = "lazyverilog.rtlTreeReverse"
	_rtltree.command = cmd
	_rtltree.align = opts and opts.align
	_rtltree_request(vim.api.nvim_get_current_buf(), cmd, 3)
end

--- Draw the modules of the current buffer as ASCII art.
---@param opts? { full?: boolean, module?: string }  see lua/lazyverilog/diagram.lua
function M.diagram(opts)
	require("lazyverilog.diagram").open(opts)
end

-- ---------------------------------------------------------------------------
-- :Format command
-- ---------------------------------------------------------------------------

--- Format the current buffer.
---
--- In normal mode (mode == "n") the whole file is formatted.  In visual mode
--- (mode == "v") the formatter still receives the whole file for context, but
--- only the selected line range is edited.
---
--- Typical key-map:
---   vim.keymap.set("n", "<leader>f", function() require("lazyverilog").format("n") end)
---   vim.keymap.set("v", "<leader>f", function() require("lazyverilog").format("v") end)
---
--- Or create a :Format user-command:
---   :Format
---   :'<,'>Format
function M.format(mode, line1, line2)
	local bufnr = vim.api.nvim_get_current_buf()
	local client = vim.lsp.get_clients({ bufnr = bufnr, name = "lazyverilog" })[1]
	if not client then
		vim.notify("[LazyVerilog] Format: lazyverilog LSP client not attached", vim.log.levels.ERROR)
		return
	end

	local uri = vim.uri_from_bufnr(bufnr)
	local args
	if mode == "v" then
		local start_line
		local end_line
		if line1 and line2 then
			start_line = line1 - 1
			end_line   = line2
		else
			-- getpos("'<") / getpos("'>") are set when leaving visual mode.
			local start_pos = vim.fn.getpos("'<")
			local end_pos   = vim.fn.getpos("'>")
			start_line = math.min(start_pos[2], end_pos[2]) - 1
			end_line   = math.max(start_pos[2], end_pos[2])
		end
		args = { uri, "range", start_line, end_line }
	else
		args = { uri, "full" }
	end

	client:request("workspace/executeCommand", {
		command   = "lazyverilog.format",
		arguments = args,
	}, function(err, edit)
		if err then
			vim.notify("[LazyVerilog] Format: " .. tostring(err.message), vim.log.levels.ERROR)
			return
		end
		if edit and edit.changes then
			vim.lsp.util.apply_workspace_edit(edit, client.offset_encoding or "utf-8")
		end
	end, bufnr)
end

-- ---------------------------------------------------------------------------
-- Interface
-- ---------------------------------------------------------------------------

local _interface_buf    = nil
local _single_iface_buf = nil
local _interface_meta   = {} -- [buf] = meta; avoids vim.b serialisation loss
local _interface_request     -- forward declaration; assigned below _interface_show

local function _lsp_client(src_bufnr)
	local clients = vim.lsp.get_clients({ bufnr = src_bufnr, name = "lazyverilog" })
	return vim.tbl_filter(function(c) return c.name == "lazyverilog" end, clients)[1]
end

local function _interface_connect_flow(buf)
	local meta = _interface_meta[buf]
	if not meta then return end
	local n = #meta.row_data

	vim.ui.input({ prompt = "Connect — inst1 row # (1-" .. n .. "): " }, function(s1)
		if not s1 or s1 == "" then return end
		local r1 = tonumber(s1)
		if not r1 or r1 < 1 or r1 > n then
			vim.notify("[LazyVerilog] invalid row: " .. s1, vim.log.levels.ERROR); return
		end
		vim.ui.input({ prompt = "Connect — inst2 row # (1-" .. n .. "): " }, function(s2)
			if not s2 or s2 == "" then return end
			local r2 = tonumber(s2)
			if not r2 or r2 < 1 or r2 > n then
				vim.notify("[LazyVerilog] invalid row: " .. s2, vim.log.levels.ERROR); return
			end
			local rd1 = meta.row_data[r1]
			local rd2 = meta.row_data[r2]
			if rd1.inst1_port == "" then
				vim.notify("[LazyVerilog] row " .. r1 .. " has no inst1 port", vim.log.levels.ERROR); return
			end
			if rd2.inst2_port == "" then
				vim.notify("[LazyVerilog] row " .. r2 .. " has no inst2 port", vim.log.levels.ERROR); return
			end
			local d1 = rd1.inst1_dir or ""
			local d2 = rd2.inst2_dir or ""
			if d1 ~= "" and d2 ~= "" and d1 == d2 and d1 ~= "inout" then
				vim.notify(
					string.format("[LazyVerilog] Cannot connect: both ports are '%s'", d1),
					vim.log.levels.ERROR)
				return
			end
			vim.ui.input({ prompt = "Wire name: " }, function(wire_name)
				if not wire_name or wire_name == "" then return end
				-- prefer output port's type for the wire declaration
				local wire_type
				if rd1.inst1_dir == "output" and rd1.inst1_type ~= "" then
					wire_type = rd1.inst1_type
				elseif rd2.inst2_dir == "output" and rd2.inst2_type ~= "" then
					wire_type = rd2.inst2_type
				else
					wire_type = rd1.inst1_type ~= "" and rd1.inst1_type
					    or rd2.inst2_type ~= "" and rd2.inst2_type
					    or "logic"
				end
				local client = _lsp_client(meta.src_bufnr)
				if not client then
					vim.notify("[LazyVerilog] no LSP client", vim.log.levels.WARN); return
				end
				client:request("workspace/executeCommand", {
					command   = "lazyverilog.interfaceConnect",
					arguments = { meta.uri, meta.inst1_name, meta.inst2_name,
						rd1.inst1_port, rd2.inst2_port, wire_name, wire_type },
				}, function(err, result)
					if err then
						vim.notify("[LazyVerilog] Connect: " .. tostring(err.message),
							vim.log.levels.ERROR)
						return
					end
					if result and result.error then
						vim.notify("[LazyVerilog] Connect: " .. tostring(result.error),
							vim.log.levels.ERROR)
						return
					end
					if result and result.changes then
						vim.lsp.util.apply_workspace_edit(result, "utf-8")
					end
					vim.schedule(function()
						_interface_request(meta.src_bufnr, meta.uri,
							meta.inst1_name, meta.inst2_name, 1)
					end)
				end, meta.src_bufnr)
			end)
		end)
	end)
end

local function _interface_disconnect_flow(buf)
	local meta = _interface_meta[buf]
	if not meta then return end
	local n = #meta.row_data

	vim.ui.input({ prompt = "Disconnect — row # (1-" .. n .. "): " }, function(s)
		if not s or s == "" then return end
		local r = tonumber(s)
		if not r or r < 1 or r > n then
			vim.notify("[LazyVerilog] invalid row: " .. s, vim.log.levels.ERROR); return
		end
		local rd = meta.row_data[r]
		if rd.signal == "" then
			vim.notify("[LazyVerilog] row " .. r .. " has no connection", vim.log.levels.WARN); return
		end
		local client = _lsp_client(meta.src_bufnr)
		if not client then
			vim.notify("[LazyVerilog] no LSP client", vim.log.levels.WARN); return
		end
		client:request("workspace/executeCommand", {
			command   = "lazyverilog.interfaceDisconnect",
			arguments = { meta.uri, meta.inst1_name, meta.inst2_name,
				rd.inst1_port, rd.inst2_port, rd.signal },
		}, function(err, result)
			if err then
				vim.notify("[LazyVerilog] Disconnect: " .. tostring(err.message), vim.log.levels.ERROR)
				return
			end
			if result and result.error then
				vim.notify("[LazyVerilog] Disconnect: " .. tostring(result.error),
					vim.log.levels.ERROR)
				return
			end
			if result and result.changes then
				vim.lsp.util.apply_workspace_edit(result, "utf-8")
			end
			vim.schedule(function()
				_interface_request(meta.src_bufnr, meta.uri,
					meta.inst1_name, meta.inst2_name, 1)
			end)
		end, meta.src_bufnr)
	end)
end

local function _interface_show(data, src_bufnr, uri)
	local inst1_name = data.inst1 and data.inst1.name or "inst1"
	local inst2_name = data.inst2 and data.inst2.name or "inst2"
	local ports1     = data.inst1 and data.inst1.ports or {}
	local ports2     = data.inst2 and data.inst2.ports or {}
	local conns      = data.connections or {}

	local port1_dir  = {}
	local port2_dir  = {}
	for _, p in ipairs(ports1) do port1_dir[p.name] = p.direction end
	for _, p in ipairs(ports2) do port2_dir[p.name] = p.direction end

	local port2_map = {}
	for _, p in ipairs(ports2) do port2_map[p.name] = p end

	local rows     = {}
	local covered2 = {}

	for _, conn in ipairs(conns) do
		local p2 = port2_map[conn.inst2_port]
		local p1
		for _, p in ipairs(ports1) do
			if p.name == conn.inst1_port then
				p1 = p; break
			end
		end
		local d1 = port1_dir[conn.inst1_port] or ""
		local d2 = port2_dir[conn.inst2_port] or ""
		local connected = conn.signal ~= ""
		table.insert(rows, {
			c1t        = p1 and (p1.type or "") or "",
			c1n        = p1 and (p1.name or "") or "",
			c2t        = conn.signal_type or "",
			c2n        = conn.signal or "",
			c3t        = p2 and (p2.type or "") or "",
			c3n        = p2 and (p2.name or "") or "",
			connected  = connected,
			warn_dir   = connected and d1 ~= "" and d2 ~= "" and d1 == d2 and d1 ~= "inout",
			inst1_port = conn.inst1_port or "",
			inst2_port = conn.inst2_port or "",
			signal     = conn.signal or "",
			sig_type   = conn.signal_type or "",
			inst1_dir  = d1,
			inst2_dir  = d2,
		})
		if conn.inst2_port ~= "" then covered2[conn.inst2_port] = true end
	end

	for _, p in ipairs(ports2) do
		if not covered2[p.name] then
			local d2  = port2_dir[p.name] or ""
			local sig = p.signal or ""
			local sgt = p.signal_type or ""
			table.insert(rows, {
				c1t = "",
				c1n = "",
				c2t = sgt,
				c2n = sig,
				c3t = p.type or "",
				c3n = p.name or "",
				connected = sig ~= "",
				warn_dir = false,
				inst1_port = "",
				inst2_port = p.name or "",
				signal = sig,
				sig_type = sgt,
				inst1_dir = "",
				inst2_dir = d2,
			})
		end
	end

	local n_rows = #rows
	local w_num  = math.max(2, #tostring(n_rows))

	-- Seed each width with the visible sub-header labels.  When two instances
	-- have no shared connections, the middle signal column has no data rows, but
	-- fmt_subhdr() still prints "type name" there.  Starting from width 1 made
	-- col2_w smaller than its own header, so the row separators after the middle
	-- column appeared shifted:
	--
	--     | type name |   -- header uses 9 cells
	--     |     |        -- data column was only 3 cells
	--
	-- Keep all three columns at least as wide as their displayed headers.
	local w1t    = #"type"; local w1n = #"name"
	local w2t    = #"type"; local w2n = #"name"
	local w3t    = #"type"; local w3n = #"name"

	for _, r in ipairs(rows) do
		if #r.c1t > w1t then w1t = #r.c1t end
		if #r.c1n > w1n then w1n = #r.c1n end
		if #r.c2t > w2t then w2t = #r.c2t end
		if #r.c2n > w2n then w2n = #r.c2n end
		if #r.c3t > w3t then w3t = #r.c3t end
		if #r.c3n > w3n then w3n = #r.c3n end
	end

	local col1_w = w1t + 1 + w1n
	local col2_w = w2t + 1 + w2n
	local col3_w = w3t + 1 + w3n

	if #inst1_name > col1_w then
		w1n = w1n + (#inst1_name - col1_w); col1_w = #inst1_name
	end
	if #inst2_name > col3_w then
		w3n = w3n + (#inst2_name - col3_w); col3_w = #inst2_name
	end

	local SEP_R = " \xe2\x86\x92 " -- →
	local SEP_L = " \xe2\x86\x90 " -- ←
	local SEP_B = " \xe2\x86\x94 " -- ↔
	local SEP_P = " | "

	-- sl based on inst1 direction, sr based on inst2 direction (independent).
	-- p1_empty (no inst1 port): sl forced to "|", sr still shows inst2 direction.
	local function row_seps(d1, d2, p1_empty)
		local function sl(d)
			if p1_empty then return SEP_P end
			if d == "output" then
				return SEP_R
			elseif d == "input" then
				return SEP_L
			elseif d == "inout" then
				return SEP_B
			else
				return SEP_P
			end
		end
		local function sr(d)
			if d == "input" then
				return SEP_R
			elseif d == "output" then
				return SEP_L
			elseif d == "inout" then
				return SEP_B
			else
				return SEP_P
			end
		end
		return sl(d1), sr(d2)
	end

	local num_blank = string.rep(" ", w_num) .. "  "

	local function fmt_header()
		return num_blank .. "| "
		    .. string.format("%-" .. col1_w .. "s", inst1_name) .. SEP_P
		    .. string.format("%-" .. col2_w .. "s", "") .. SEP_P
		    .. string.format("%-" .. col3_w .. "s", inst2_name) .. " |"
	end

	local function fmt_subhdr()
		local s1 = string.format("%-" .. w1t .. "s", "type") .. " "
		    .. string.format("%-" .. w1n .. "s", "name")
		local s2 = string.format("%-" .. w2t .. "s", "type") .. " "
		    .. string.format("%-" .. w2n .. "s", "name")
		local s3 = string.format("%-" .. w3t .. "s", "type") .. " "
		    .. string.format("%-" .. w3n .. "s", "name")
		return num_blank .. "| " .. s1 .. SEP_P .. s2 .. SEP_P .. s3 .. " |"
	end

	local sep_line = string.rep("─", w_num + 4 + col1_w + 3 + col2_w + 3 + col3_w + 2)

	local function fmt_data_row(num, r)
		local sl, sr = row_seps(r.inst1_dir, r.inst2_dir, r.inst1_port == "")
		local num_str = string.format("%" .. w_num .. "d", num) .. "  | "
		local c1 = string.format("%-" .. w1t .. "s", r.c1t) .. " "
		    .. string.format("%-" .. w1n .. "s", r.c1n)
		local c2 = string.format("%-" .. w2t .. "s", r.c2t) .. " "
		    .. string.format("%-" .. w2n .. "s", r.c2n)
		local c3 = string.format("%-" .. w3t .. "s", r.c3t) .. " "
		    .. string.format("%-" .. w3n .. "s", r.c3n)
		return num_str .. c1 .. sl .. c2 .. sr .. c3 .. " |"
	end

	local footer     = num_blank .. "  [C]onnect  [D]isconnect  q:quit"
	local lines      = { fmt_header(), fmt_subhdr(), sep_line }
	local dim_lnums  = {}
	local warn_lnums = {}
	local row_data   = {}

	for i, r in ipairs(rows) do
		local lnum = #lines -- 0-based index for nvim highlight
		if not r.connected then
			table.insert(dim_lnums, lnum)
		elseif r.warn_dir then
			table.insert(warn_lnums, lnum)
		end
		table.insert(lines, fmt_data_row(i, r))
		table.insert(row_data, {
			inst1_port = r.inst1_port,
			inst2_port = r.inst2_port,
			signal     = r.signal,
			sig_type   = r.sig_type,
			inst1_type = r.c1t,
			inst2_type = r.c3t,
			inst1_dir  = r.inst1_dir,
			inst2_dir  = r.inst2_dir,
		})
	end
	table.insert(lines, sep_line)
	table.insert(lines, footer)

	local buf
	local source_win = vim.api.nvim_get_current_win()

	if _interface_buf and vim.api.nvim_buf_is_valid(_interface_buf) then
		buf = _interface_buf
		vim.api.nvim_buf_set_option(buf, "modifiable", true)
		vim.api.nvim_buf_set_lines(buf, 0, -1, false, lines)
		vim.api.nvim_buf_set_option(buf, "modifiable", false)
	else
		buf = vim.api.nvim_create_buf(false, true)
		pcall(vim.api.nvim_buf_set_name, buf, "Interface")
		vim.api.nvim_buf_set_option(buf, "buftype", "nofile")
		vim.api.nvim_buf_set_option(buf, "bufhidden", "wipe")
		vim.api.nvim_buf_set_option(buf, "buflisted", false)
		vim.api.nvim_buf_set_option(buf, "swapfile", false)
		vim.api.nvim_buf_set_option(buf, "modifiable", true)
		vim.api.nvim_buf_set_lines(buf, 0, -1, false, lines)
		vim.api.nvim_buf_set_option(buf, "modifiable", false)
		vim.api.nvim_buf_set_option(buf, "readonly", true)

		vim.keymap.set("n", "q", function()
			_interface_meta[buf] = nil
			vim.api.nvim_buf_delete(buf, { force = true })
		end, { noremap = true, silent = true, buffer = buf })

		vim.keymap.set("n", "C", function()
			vim.schedule(function() _interface_connect_flow(buf) end)
		end, { noremap = true, buffer = buf })

		vim.keymap.set("n", "D", function()
			vim.schedule(function() _interface_disconnect_flow(buf) end)
		end, { noremap = true, buffer = buf })

		_interface_buf  = buf

		local _width    = math.min(120, math.max(60, vim.o.columns - 10))
		local _height   = math.min(40, math.max(5, #lines + 2))
		local _row      = math.floor((vim.o.lines - _height) / 2)
		local _col      = math.floor((vim.o.columns - _width) / 2)
		local iface_win = vim.api.nvim_open_win(buf, true, {
			relative  = "editor",
			row       = _row,
			col       = _col,
			width     = _width,
			height    = _height,
			style     = "minimal",
			border    = "rounded",
			title     = " Interface ",
			title_pos = "center",
			focusable = true,
		})
		vim.api.nvim_win_call(iface_win, function()
			vim.wo.wrap           = false
			vim.wo.number         = false
			vim.wo.relativenumber = false
		end)
	end

	_interface_meta[buf] = {
		src_bufnr  = src_bufnr,
		uri        = uri,
		inst1_name = inst1_name,
		inst2_name = inst2_name,
		row_data   = row_data,
	}

	local ns = vim.api.nvim_create_namespace("lazyverilog_interface")
	vim.api.nvim_buf_clear_namespace(buf, ns, 0, -1)
	vim.api.nvim_buf_add_highlight(buf, ns, "Title", 0, 0, -1)
	vim.api.nvim_buf_add_highlight(buf, ns, "Special", 1, 0, -1)
	vim.api.nvim_buf_add_highlight(buf, ns, "Comment", 2, 0, -1)
	for _, lnum in ipairs(dim_lnums) do
		vim.api.nvim_buf_add_highlight(buf, ns, "Comment", lnum, 0, -1)
	end
	for _, lnum in ipairs(warn_lnums) do
		vim.api.nvim_buf_add_highlight(buf, ns, "WarningMsg", lnum, 0, -1)
	end
	-- footer: sep_line + help line (last two lines)
	local total = #lines
	vim.api.nvim_buf_add_highlight(buf, ns, "Comment", total - 2, 0, -1)
	vim.api.nvim_buf_add_highlight(buf, ns, "Comment", total - 1, 0, -1)
end

_interface_request = function(bufnr, uri, inst1_name, inst2_name, retries)
	local clients = vim.lsp.get_clients({ bufnr = bufnr, name = "lazyverilog" })
	if #clients == 0 then
		if retries > 0 then
			if _cfg then lsp.start(_cfg, bufnr) end
			vim.defer_fn(function()
				_interface_request(bufnr, uri, inst1_name, inst2_name, retries - 1)
			end, 500)
		else
			vim.notify("[LazyVerilog] no LSP client attached", vim.log.levels.WARN)
		end
		return
	end
	local client = vim.tbl_filter(function(c) return c.name == "lazyverilog" end, clients)[1]
	client:request("workspace/executeCommand", {
		command   = "lazyverilog.interface",
		arguments = { uri, inst1_name, inst2_name },
	}, function(err, result)
		if err then
			vim.notify("[LazyVerilog] Interface: " .. tostring(err.message), vim.log.levels.ERROR)
			return
		end
		if not result then
			vim.notify("[LazyVerilog] Interface: no data returned", vim.log.levels.WARN)
			return
		end
		if result.error then
			vim.notify("[LazyVerilog] " .. result.error, vim.log.levels.ERROR)
			return
		end
		vim.schedule(function()
			_interface_show(result, bufnr, uri)
		end)
	end, bufnr)
end

function M.interface(inst1_name, inst2_name)
	local bufnr = vim.api.nvim_get_current_buf()
	local uri   = vim.uri_from_bufnr(bufnr)
	_interface_request(bufnr, uri, inst1_name, inst2_name, 3)
end

-- ---------------------------------------------------------------------------
-- Single-instance interface view  (:Interface <inst>)
-- ---------------------------------------------------------------------------

local function _single_interface_show(data, src_bufnr, uri)
	local inst_name = data.inst and data.inst.name or "inst"
	local rows_data = data.rows or {}

	local rows = {}
	for _, r in ipairs(rows_data) do
		table.insert(rows, {
			c1t       = r.port_type or "",
			c1n       = r.port_name or "",
			c2t       = r.signal_type or "",
			c2n       = r.signal or "",
			c3t       = r.other_inst or "", -- instance name
			c3m       = r.other_type or "", -- other port type
			c3n       = r.other_port or "", -- other port name
			port_dir  = r.port_dir or "",
			other_dir = r.other_dir or "",
		})
	end

	local n_rows = #rows
	local w_num  = math.max(2, #tostring(n_rows))

	local w1t    = 1; local w1n = 1
	local w2t    = 1; local w2n = 1
	local w3t    = 1; local w3m = 1; local w3n = 1
	for _, r in ipairs(rows) do
		if #r.c1t > w1t then w1t = #r.c1t end
		if #r.c1n > w1n then w1n = #r.c1n end
		if #r.c2t > w2t then w2t = #r.c2t end
		if #r.c2n > w2n then w2n = #r.c2n end
		if #r.c3t > w3t then w3t = #r.c3t end
		if #r.c3m > w3m then w3m = #r.c3m end
		if #r.c3n > w3n then w3n = #r.c3n end
	end
	-- ensure sub-col widths >= their header label lengths
	if w3t < #"inst" then w3t = #"inst" end
	if w3m < #"type" then w3m = #"type" end
	if w3n < #"port" then w3n = #"port" end

	local col1_w = w1t + 1 + w1n
	local col2_w = w2t + 1 + w2n
	local col3_w = w3t + 1 + w3m + 1 + w3n

	local HDR1 = inst_name
	local HDR2 = "wire"
	local HDR3 = "connections"
	if #HDR1 > col1_w then
		w1n = w1n + (#HDR1 - col1_w); col1_w = #HDR1
	end
	if #HDR2 > col2_w then
		w2n = w2n + (#HDR2 - col2_w); col2_w = #HDR2
	end
	if #HDR3 > col3_w then
		w3n = w3n + (#HDR3 - col3_w); col3_w = #HDR3
	end

	local SEP_R = " \xe2\x86\x92 "
	local SEP_L = " \xe2\x86\x90 "
	local SEP_B = " \xe2\x86\x94 "
	local SEP_P = " | "

	local function sep12(port_dir, no_sig)
		if no_sig then return SEP_P end
		if port_dir == "output" then
			return SEP_R
		elseif port_dir == "input" then
			return SEP_L
		elseif port_dir == "inout" then
			return SEP_B
		else
			return SEP_P
		end
	end

	local function sep23(other_dir, no_other)
		if no_other then return SEP_P end
		if other_dir == "input" then
			return SEP_R
		elseif other_dir == "output" then
			return SEP_L
		elseif other_dir == "inout" then
			return SEP_B
		else
			return SEP_P
		end
	end

	local function fmt1(r)
		return string.format("%-" .. w1t .. "s", r.c1t) .. " " .. string.format("%-" .. w1n .. "s", r.c1n)
	end
	local function fmt2(r)
		return string.format("%-" .. w2t .. "s", r.c2t) .. " " .. string.format("%-" .. w2n .. "s", r.c2n)
	end
	local function fmt3(r)
		return string.format("%-" .. w3t .. "s", r.c3t) .. " "
		    .. string.format("%-" .. w3m .. "s", r.c3m) .. " "
		    .. string.format("%-" .. w3n .. "s", r.c3n)
	end

	local num_pad   = string.rep(" ", w_num + 2)
	local sub_hdr1  = string.format("%-" .. w1t .. "s", "type") .. " " .. string.format("%-" .. w1n .. "s", "name")
	local sub_hdr2  = string.format("%-" .. w2t .. "s", "type") .. " " .. string.format("%-" .. w2n .. "s", "name")
	local sub_hdr3  = string.format("%-" .. w3t .. "s", "inst") .. " "
	    .. string.format("%-" .. w3m .. "s", "type") .. " "
	    .. string.format("%-" .. w3n .. "s", "port")

	local sep_len   = w_num + 2 + 2 + col1_w + 3 + col2_w + 3 + col3_w + 2
	local sep_line  = string.rep("\xe2\x94\x80", sep_len)

	local lines     = {}
	local dim_lnums = {}
	table.insert(lines, num_pad .. "| " .. string.format("%-" .. col1_w .. "s", HDR1) ..
		" | " .. string.format("%-" .. col2_w .. "s", HDR2) ..
		" | " .. string.format("%-" .. col3_w .. "s", HDR3) .. " |")
	table.insert(lines, num_pad .. "| " .. sub_hdr1 .. " | " .. sub_hdr2 .. " | " .. sub_hdr3 .. " |")
	table.insert(lines, sep_line)

	for i, r in ipairs(rows) do
		local lnum    = #lines
		local num_str = string.format("%" .. w_num .. "d", i)
		local s12     = sep12(r.port_dir, r.c2n == "")
		local s23     = sep23(r.other_dir, r.c3n == "")
		if r.c2n == "" then table.insert(dim_lnums, lnum) end
		table.insert(lines, num_str .. "  | " .. fmt1(r) .. s12 .. fmt2(r) .. s23 .. fmt3(r) .. " |")
	end

	table.insert(lines, sep_line)
	table.insert(lines, " q:quit")

	local source_win = vim.api.nvim_get_current_win()
	local buf
	if _single_iface_buf and vim.api.nvim_buf_is_valid(_single_iface_buf) then
		buf = _single_iface_buf
		vim.api.nvim_buf_set_option(buf, "modifiable", true)
		vim.api.nvim_buf_set_lines(buf, 0, -1, false, lines)
		vim.api.nvim_buf_set_option(buf, "modifiable", false)
	else
		buf = vim.api.nvim_create_buf(false, true)
		pcall(vim.api.nvim_buf_set_name, buf, "SingleInterface")
		vim.api.nvim_buf_set_option(buf, "buftype", "nofile")
		vim.api.nvim_buf_set_option(buf, "bufhidden", "wipe")
		vim.api.nvim_buf_set_option(buf, "buflisted", false)
		vim.api.nvim_buf_set_option(buf, "swapfile", false)
		vim.api.nvim_buf_set_option(buf, "modifiable", true)
		vim.api.nvim_buf_set_lines(buf, 0, -1, false, lines)
		vim.api.nvim_buf_set_option(buf, "modifiable", false)
		vim.api.nvim_buf_set_option(buf, "readonly", true)
		_single_iface_buf = buf

		vim.keymap.set("n", "q", function()
			_interface_meta[buf] = nil
			_single_iface_buf = nil
			vim.api.nvim_buf_delete(buf, { force = true })
		end, { noremap = true, silent = true, buffer = buf })

		local _width    = math.min(120, math.max(60, vim.o.columns - 10))
		local _height   = math.min(40, math.max(5, #lines + 2))
		local _row      = math.floor((vim.o.lines - _height) / 2)
		local _col      = math.floor((vim.o.columns - _width) / 2)
		local iface_win = vim.api.nvim_open_win(buf, true, {
			relative  = "editor",
			row       = _row,
			col       = _col,
			width     = _width,
			height    = _height,
			style     = "minimal",
			border    = "rounded",
			title     = " Single Interface ",
			title_pos = "center",
			focusable = true,
		})
		vim.api.nvim_win_call(iface_win, function()
			vim.wo.wrap           = false
			vim.wo.number         = false
			vim.wo.relativenumber = false
		end)
	end

	_interface_meta[buf] = { src_bufnr = src_bufnr, uri = uri, inst_name = inst_name }

	local ns = vim.api.nvim_create_namespace("lazyverilog_single_interface")
	vim.api.nvim_buf_clear_namespace(buf, ns, 0, -1)
	vim.api.nvim_buf_add_highlight(buf, ns, "Title", 0, 0, -1)
	vim.api.nvim_buf_add_highlight(buf, ns, "Special", 1, 0, -1)
	vim.api.nvim_buf_add_highlight(buf, ns, "Comment", 2, 0, -1)
	for _, lnum in ipairs(dim_lnums) do
		vim.api.nvim_buf_add_highlight(buf, ns, "Comment", lnum, 0, -1)
	end
	local total = #lines
	vim.api.nvim_buf_add_highlight(buf, ns, "Comment", total - 2, 0, -1)
	vim.api.nvim_buf_add_highlight(buf, ns, "Comment", total - 1, 0, -1)
end

local _single_interface_request
_single_interface_request = function(bufnr, uri, inst_name, retries)
	local clients = vim.lsp.get_clients({ bufnr = bufnr, name = "lazyverilog" })
	if #clients == 0 then
		if retries > 0 then
			if _cfg then lsp.start(_cfg, bufnr) end
			vim.defer_fn(function()
				_single_interface_request(bufnr, uri, inst_name, retries - 1)
			end, 500)
		else
			vim.notify("[LazyVerilog] no LSP client attached", vim.log.levels.WARN)
		end
		return
	end
	local client = vim.tbl_filter(function(c) return c.name == "lazyverilog" end, clients)[1]
	client:request("workspace/executeCommand", {
		command   = "lazyverilog.singleInterface",
		arguments = { uri, inst_name },
	}, function(err, result)
		if err then
			vim.notify("[LazyVerilog] Interface: " .. tostring(err.message), vim.log.levels.ERROR)
			return
		end
		if not result then
			vim.notify("[LazyVerilog] Interface: no data returned", vim.log.levels.WARN)
			return
		end
		if result.error then
			vim.notify("[LazyVerilog] " .. result.error, vim.log.levels.ERROR)
			return
		end
		vim.schedule(function()
			_single_interface_show(result, bufnr, uri)
		end)
	end, bufnr)
end

function M.single_interface(inst_name)
	local bufnr = vim.api.nvim_get_current_buf()
	local uri   = vim.uri_from_bufnr(bufnr)
	_single_interface_request(bufnr, uri, inst_name, 3)
end

-- ---------------------------------------------------------------------------
-- autowire / autowire_preview
-- ---------------------------------------------------------------------------

local function _autowire_request(bufnr, command, label, retries, line, callback)
	local clients = vim.lsp.get_clients({ bufnr = bufnr, name = "lazyverilog" })
	if #clients == 0 then
		if retries > 0 then
			if _cfg then lsp.start(_cfg, bufnr) end
			vim.defer_fn(function()
				_autowire_request(bufnr, command, label, retries - 1, line, callback)
			end, 500)
		else
			vim.notify("[LazyVerilog] no LSP client attached", vim.log.levels.WARN)
		end
		return
	end
	local client = vim.tbl_filter(function(c) return c.name == "lazyverilog" end, clients)[1]
	local uri = vim.uri_from_bufnr(bufnr)
	client:request("workspace/executeCommand", {
		command = command,
		arguments = { uri, line },
	}, function(err, result)
		if err then
			vim.notify("[LazyVerilog] " .. label .. ": " .. tostring(err.message), vim.log.levels.ERROR)
			return
		end
		callback(result, client)
	end, bufnr)
end

--- AutoWire: show a floating preview window; [y] applies, [n/Esc/q] cancels.
function M.autowire()
	local src_bufnr = vim.api.nvim_get_current_buf()
	local cursor_line = vim.api.nvim_win_get_cursor(0)[1] - 1
	_autowire_request(src_bufnr, "lazyverilog.autowirepreview", "AutoWire", 3, cursor_line, function(result, _client)
		if not result or #result == 0 then
			vim.notify("[LazyVerilog] AutoWire: nothing to add or update", vim.log.levels.INFO)
			return
		end
		vim.schedule(function()
			local hint   = "  [y] Apply  [n/Esc/q] Cancel"
			local lines  = vim.list_extend(vim.deepcopy(result), { "", hint })

			local width  = math.min(120, math.max(50, vim.o.columns - 20))
			local height = math.min(40, math.max(5, #lines))
			local row    = math.floor((vim.o.lines - height) / 2)
			local col    = math.floor((vim.o.columns - width) / 2)

			local buf    = vim.api.nvim_create_buf(false, true)
			vim.api.nvim_buf_set_option(buf, "buftype", "nofile")
			vim.api.nvim_buf_set_option(buf, "bufhidden", "wipe")
			vim.api.nvim_buf_set_option(buf, "buflisted", false)
			vim.api.nvim_buf_set_option(buf, "swapfile", false)
			vim.api.nvim_buf_set_lines(buf, 0, -1, false, lines)
			vim.api.nvim_buf_set_option(buf, "modifiable", false)

			local win = vim.api.nvim_open_win(buf, true, {
				relative  = "editor",
				row       = row,
				col       = col,
				width     = width,
				height    = height,
				style     = "minimal",
				border    = "rounded",
				title     = " AutoWire Preview ",
				title_pos = "center",
			})

			-- Syntax highlights
			local ns = vim.api.nvim_create_namespace("lazyverilog_autowire")
			local section_hl = {
				["Will add:"]      = "DiagnosticOk",
				["Will update:"]   = "DiagnosticWarn",
				["Failed to add:"] = "DiagnosticError",
			}
			for i, line in ipairs(result) do
				local hl = section_hl[vim.trim(line)]
				if hl then
					vim.api.nvim_buf_add_highlight(buf, ns, hl, i - 1, 0, -1)
				end
			end
			vim.api.nvim_buf_add_highlight(buf, ns, "DiagnosticInfo", #lines - 1, 0, -1)

			local function close()
				if vim.api.nvim_win_is_valid(win) then
					vim.api.nvim_win_close(win, true)
				end
			end

			local function apply()
				close()
				_autowire_request(src_bufnr, "lazyverilog.autowire", "AutoWire", 3, cursor_line,
					function(edit, client)
						if edit then
							vim.lsp.util.apply_workspace_edit(edit, client.offset_encoding)
						end
					end)
			end

			local ko = { noremap = true, silent = true, buffer = buf }
			vim.keymap.set("n", "y", apply, ko)
			vim.keymap.set("n", "n", close, ko)
			vim.keymap.set("n", "<Esc>", close, ko)
			vim.keymap.set("n", "q", close, ko)
		end)
	end)
end

-- ---------------------------------------------------------------------------
-- Connect
-- ---------------------------------------------------------------------------

local function _float_select(items, opts, callback)
	if #items == 0 then
		vim.schedule(function() callback(nil) end); return
	end
	local title = opts.prompt or "Select:"
	local fmt   = opts.format_item or tostring
	local lines = {}
	for i, item in ipairs(items) do
		table.insert(lines, string.format(" %-3d %s", i, fmt(item)))
	end
	local width  = math.min(120, math.max(40, vim.o.columns - 20))
	local height = math.min(20, math.max(3, #lines))
	local row    = math.floor((vim.o.lines - height) / 2)
	local col    = math.floor((vim.o.columns - width) / 2)
	local buf    = vim.api.nvim_create_buf(false, true)
	vim.api.nvim_buf_set_option(buf, "buftype", "nofile")
	vim.api.nvim_buf_set_option(buf, "bufhidden", "wipe")
	vim.api.nvim_buf_set_option(buf, "swapfile", false)
	vim.api.nvim_buf_set_lines(buf, 0, -1, false, lines)
	vim.api.nvim_buf_set_option(buf, "modifiable", false)
	local win = vim.api.nvim_open_win(buf, true, {
		relative = "editor",
		row = row,
		col = col,
		width = width,
		height = height,
		style = "minimal",
		border = "rounded",
		title = " " .. title .. " ",
		title_pos = "center",
	})
	local ns  = vim.api.nvim_create_namespace("lazyverilog_picker")
	local cur = 1
	local function hl()
		vim.api.nvim_buf_clear_namespace(buf, ns, 0, -1)
		vim.api.nvim_buf_add_highlight(buf, ns, "CursorLine", cur - 1, 0, -1)
		vim.api.nvim_win_set_cursor(win, { cur, 0 })
	end
	local function close()
		if vim.api.nvim_win_is_valid(win) then vim.api.nvim_win_close(win, true) end
	end
	local ko = { noremap = true, silent = true, buffer = buf }
	vim.keymap.set("n", "j", function()
		cur = math.min(cur + 1, #items); hl()
	end, ko)
	vim.keymap.set("n", "k", function()
		cur = math.max(cur - 1, 1); hl()
	end, ko)
	vim.keymap.set("n", "<CR>", function()
		local sel = items[cur]; close(); vim.schedule(function() callback(sel) end)
	end, ko)
	for _, key in ipairs({ "<Esc>", "q" }) do
		vim.keymap.set("n", key, function()
			close(); vim.schedule(function() callback(nil) end)
		end, ko)
	end
	hl()
end

local function _connect_force_insert(win)
	local function enter()
		if win and vim.api.nvim_win_is_valid(win) then
			vim.api.nvim_set_current_win(win)
			pcall(vim.cmd, "startinsert!")
		end
	end
	-- Enter insert mode now, after the current scheduled callback, and once more
	-- on a tiny timer.  Some prompt chains close the previous floating input and
	-- call `stopinsert` while the next prompt is being created; the delayed call
	-- makes the new prompt win that race.
	enter()
	vim.schedule(enter)
	vim.defer_fn(enter, 20)
end

local function _float_input(opts, callback)
	local prompt  = opts.prompt or "Input:"
	local default = opts.default or ""
	local context = opts.context
	local width   = math.min(90, math.max(30, vim.o.columns - 30))
	local input_row = math.floor((vim.o.lines - 1) / 2)
	if context and context ~= "" then input_row = input_row + 2 end
	local col     = math.floor((vim.o.columns - width) / 2)

	local context_buf, context_win
	if context and context ~= "" then
		context_buf = vim.api.nvim_create_buf(false, true)
		vim.api.nvim_buf_set_option(context_buf, "buftype", "nofile")
		vim.api.nvim_buf_set_option(context_buf, "bufhidden", "wipe")
		vim.api.nvim_buf_set_option(context_buf, "swapfile", false)
		vim.api.nvim_buf_set_lines(context_buf, 0, -1, false, { "  " .. context })
		vim.api.nvim_buf_set_option(context_buf, "modifiable", false)
		context_win = vim.api.nvim_open_win(context_buf, false, {
			relative = "editor",
			row = input_row - 3,
			col = col,
			width = width,
			height = 1,
			style = "minimal",
			border = "rounded",
			title = " Connect route ",
			title_pos = "center",
		})
	end

	local buf     = vim.api.nvim_create_buf(false, true)
	vim.api.nvim_buf_set_option(buf, "buftype", "nofile")
	vim.api.nvim_buf_set_option(buf, "bufhidden", "wipe")
	vim.api.nvim_buf_set_option(buf, "swapfile", false)
	vim.api.nvim_buf_set_lines(buf, 0, -1, false, { default })
	local win = vim.api.nvim_open_win(buf, true, {
		relative = "editor",
		row = input_row,
		col = col,
		width = width,
		height = 1,
		style = "minimal",
		border = "rounded",
		title = " " .. prompt .. " ",
		title_pos = "center",
	})
	_connect_force_insert(win)
	local function close()
		if context_win and vim.api.nvim_win_is_valid(context_win) then vim.api.nvim_win_close(context_win, true) end
		if vim.api.nvim_win_is_valid(win) then vim.api.nvim_win_close(win, true) end
	end
	local ko = { noremap = true, silent = true, buffer = buf }
	vim.keymap.set("i", "<CR>", function()
		local text = vim.api.nvim_get_current_line()
		close(); vim.cmd("stopinsert")
		vim.schedule(function() callback(text ~= "" and text or nil) end)
	end, ko)
	for _, key in ipairs({ "<Esc>" }) do
		vim.keymap.set({ "i", "n" }, key, function()
			close(); vim.cmd("stopinsert")
			vim.schedule(function() callback(nil) end)
		end, ko)
	end
	_ = win -- suppress unused warning
end

local function _fuzzy_match(needle, haystack)
	needle = tostring(needle or ""):lower()
	haystack = tostring(haystack or ""):lower()
	if needle == "" then return true end
	local pos = 1
	for i = 1, #needle do
		local ch = needle:sub(i, i)
		pos = haystack:find(ch, pos, true)
		if not pos then return false end
		pos = pos + 1
	end
	return true
end

local function _float_port_input(opts, callback)
	local prompt = opts.prompt or "Port:"
	local default = opts.default or ""
	local candidates = opts.candidates or {}
	local candidate_set = {}
	for _, name in ipairs(candidates) do
		candidate_set[tostring(name)] = true
	end

	local width = math.min(90, math.max(40, vim.o.columns - 30))
	local context = opts.context
	local list_height = math.min(12, math.max(5, #candidates + 2))
	local route_height = (context and context ~= "") and 3 or 0
	local row = math.floor((vim.o.lines - list_height - route_height - 3) / 2)
	local input_row = row + route_height
	local col = math.floor((vim.o.columns - width) / 2)

	local input_buf = vim.api.nvim_create_buf(false, true)
	vim.api.nvim_buf_set_option(input_buf, "buftype", "nofile")
	vim.api.nvim_buf_set_option(input_buf, "bufhidden", "wipe")
	vim.api.nvim_buf_set_option(input_buf, "swapfile", false)
	vim.api.nvim_buf_set_lines(input_buf, 0, -1, false, { default })

	local list_buf = vim.api.nvim_create_buf(false, true)
	vim.api.nvim_buf_set_option(list_buf, "buftype", "nofile")
	vim.api.nvim_buf_set_option(list_buf, "bufhidden", "wipe")
	vim.api.nvim_buf_set_option(list_buf, "swapfile", false)
	vim.api.nvim_buf_set_option(list_buf, "modifiable", true)

	local context_buf, context_win
	if context and context ~= "" then
		context_buf = vim.api.nvim_create_buf(false, true)
		vim.api.nvim_buf_set_option(context_buf, "buftype", "nofile")
		vim.api.nvim_buf_set_option(context_buf, "bufhidden", "wipe")
		vim.api.nvim_buf_set_option(context_buf, "swapfile", false)
		vim.api.nvim_buf_set_lines(context_buf, 0, -1, false, { "  " .. context })
		vim.api.nvim_buf_set_option(context_buf, "modifiable", false)
		context_win = vim.api.nvim_open_win(context_buf, false, {
			relative = "editor",
			row = row,
			col = col,
			width = width,
			height = 1,
			style = "minimal",
			border = "rounded",
			title = " Connect route ",
			title_pos = "center",
		})
	end

	local input_win = vim.api.nvim_open_win(input_buf, true, {
		relative = "editor",
		row = input_row,
		col = col,
		width = width,
		height = 1,
		style = "minimal",
		border = "rounded",
		title = " " .. prompt .. " ",
		title_pos = "center",
	})
	local list_win = vim.api.nvim_open_win(list_buf, false, {
		relative = "editor",
		row = input_row + 3,
		col = col,
		width = width,
		height = list_height,
		style = "minimal",
		border = "rounded",
		title = " Port candidates ",
		title_pos = "center",
	})

	local ns = vim.api.nvim_create_namespace("lazyverilog_port_picker")
	local filtered = {}
	local cur = 1
	local closed = false

	local function close()
		if closed then return end
		closed = true
		if context_win and vim.api.nvim_win_is_valid(context_win) then vim.api.nvim_win_close(context_win, true) end
		if vim.api.nvim_win_is_valid(input_win) then vim.api.nvim_win_close(input_win, true) end
		if vim.api.nvim_win_is_valid(list_win) then vim.api.nvim_win_close(list_win, true) end
	end

	local function current_text()
		if not vim.api.nvim_buf_is_valid(input_buf) then return "" end
		return vim.api.nvim_buf_get_lines(input_buf, 0, 1, false)[1] or ""
	end

	local function render()
		local text = current_text()
		filtered = {}
		for _, name in ipairs(candidates) do
			if _fuzzy_match(text, name) then table.insert(filtered, name) end
		end
		if cur > #filtered then cur = math.max(1, #filtered) end
		local lines = {}
		table.insert(lines, "Type to fuzzy filter. <Tab>: highlighted existing port. <Enter>: typed/new port.")
		local candidate_start = #lines + 1
		if #filtered == 0 then
			table.insert(lines, "  no existing port matches; <Enter> will add '" .. text .. "'")
		else
			for i, name in ipairs(filtered) do
				local suffix = candidate_set[text] and name == text and "  [exact]" or ""
				table.insert(lines, string.format(" %-3d %s%s", i, name, suffix))
			end
		end
		vim.api.nvim_buf_set_option(list_buf, "modifiable", true)
		vim.api.nvim_buf_set_lines(list_buf, 0, -1, false, lines)
		vim.api.nvim_buf_clear_namespace(list_buf, ns, 0, -1)
		vim.api.nvim_buf_add_highlight(list_buf, ns, "Comment", 0, 0, -1)
		if #filtered > 0 then
			vim.api.nvim_buf_add_highlight(list_buf, ns, "CursorLine", candidate_start + cur - 2, 0, -1)
		end
		vim.api.nvim_buf_set_option(list_buf, "modifiable", false)
	end

	local function finish(value)
		close(); vim.cmd("stopinsert")
		vim.schedule(function() callback(value) end)
	end

	local function accept_typed()
		local text = vim.trim(current_text())
		if text == "" then finish(nil); return end
		-- Exact existing port names are reused.  Any other typed name is passed to
		-- the server as a new boundary port to add to the module header.
		finish(text)
	end

	local function accept_highlighted()
		-- <Tab> means "use the highlighted existing port".  When the candidate
		-- list is empty there is no highlighted existing port, so keep the prompt
		-- open instead of silently accepting the typed/new name and advancing the
		-- Connect flow.  <Enter> remains the explicit "accept typed/new port"
		-- action shown in the help line.
		if #filtered == 0 then return end
		finish(filtered[cur])
	end

	local ko = { noremap = true, silent = true, buffer = input_buf }
	vim.keymap.set("i", "<CR>", accept_typed, ko)
	vim.keymap.set("i", "<Tab>", accept_highlighted, ko)
	vim.keymap.set("i", "<Down>", function()
		if #filtered > 0 then cur = math.min(cur + 1, #filtered); render() end
	end, ko)
	vim.keymap.set("i", "<Up>", function()
		if #filtered > 0 then cur = math.max(cur - 1, 1); render() end
	end, ko)
	vim.keymap.set({ "i", "n" }, "<Esc>", function() finish(nil) end, ko)
	vim.api.nvim_create_autocmd({ "TextChangedI", "TextChanged" }, {
		buffer = input_buf,
		callback = function() cur = 1; render() end,
	})
	render()
	_connect_force_insert(input_win)
	_ = input_win
	_ = list_win
end

local function _connect_show_preview(preview, callback)
	local lines = {}
	local hl_map = {}

	table.insert(lines, string.format("Connect: %s %s  (wire at %s)",
		preview.wire_type or "", preview.wire_name or "", preview.lca_module or ""))
	table.insert(lines, "")

	for _, edit in ipairs(preview.edits or {}) do
		local l = string.format("  %s:%d  %s", edit.file or "", edit.line or 0, edit.description or "")
		table.insert(lines, l)
		hl_map[#lines] = edit.is_warning and "DiagnosticWarn" or "DiagnosticOk"
	end

	for _, w in ipairs(preview.warnings or {}) do
		table.insert(lines, "  [WARN] " .. w)
		hl_map[#lines] = "DiagnosticWarn"
	end

	table.insert(lines, "")
	table.insert(lines, "  [y] Apply    [n / Esc / q] Cancel")

	local buf = vim.api.nvim_create_buf(false, true)
	vim.api.nvim_buf_set_option(buf, "buftype", "nofile")
	vim.api.nvim_buf_set_option(buf, "bufhidden", "wipe")
	vim.api.nvim_buf_set_option(buf, "swapfile", false)
	vim.api.nvim_buf_set_lines(buf, 0, -1, false, lines)
	vim.api.nvim_buf_set_option(buf, "modifiable", false)

	local width  = math.min(100, math.max(50, vim.o.columns - 20))
	local height = math.min(30, #lines + 2)
	local row    = math.floor((vim.o.lines - height) / 2)
	local col    = math.floor((vim.o.columns - width) / 2)

	local win    = vim.api.nvim_open_win(buf, true, {
		relative  = "editor",
		row       = row,
		col       = col,
		width     = width,
		height    = height,
		style     = "minimal",
		border    = "rounded",
		title     = " Connect Preview ",
		title_pos = "center",
	})

	local ns     = vim.api.nvim_create_namespace("lazyverilog_connect")
	for i, hl in pairs(hl_map) do
		vim.api.nvim_buf_add_highlight(buf, ns, hl, i - 1, 0, -1)
	end
	vim.api.nvim_buf_add_highlight(buf, ns, "DiagnosticInfo", #lines - 1, 0, -1)

	local function close_win()
		if vim.api.nvim_win_is_valid(win) then
			vim.api.nvim_win_close(win, true)
		end
	end

	local opts = { noremap = true, silent = true }
	vim.api.nvim_buf_set_keymap(buf, "n", "y", "", vim.tbl_extend("force", opts, {
		callback = function()
			close_win(); callback(true)
		end,
	}))
	for _, key in ipairs({ "n", "<Esc>", "q" }) do
		vim.api.nvim_buf_set_keymap(buf, "n", key, "", vim.tbl_extend("force", opts, {
			callback = function()
				close_win(); callback(false)
			end,
		}))
	end
end

local function _connect_split_path(path)
	local parts = {}
	for part in tostring(path or ""):gmatch("[^%.]+") do
		table.insert(parts, part)
	end
	return parts
end

local function _connect_join_path(parts, count)
	local out = {}
	for i = 1, count do
		table.insert(out, parts[i])
	end
	return table.concat(out, ".")
end

local function _connect_lca_len(path_a, path_b)
	local a = _connect_split_path(path_a)
	local b = _connect_split_path(path_b)
	local n = math.min(#a, #b)
	local i = 1
	while i <= n and a[i] == b[i] do
		i = i + 1
	end
	return i - 1, a, b
end

local function _connect_boundary_paths(source_path, dest_path)
	local lca_len, src, dst = _connect_lca_len(source_path, dest_path)
	local source_up = {}
	-- Immediate parent of the source leaf, then upward to the child of LCA.
	for i = #src - 1, lca_len + 1, -1 do
		table.insert(source_up, _connect_join_path(src, i))
	end

	local dest_down = {}
	-- Child of LCA, then downward to the immediate parent of the destination leaf.
	for i = lca_len + 1, #dst - 1 do
		table.insert(dest_down, _connect_join_path(dst, i))
	end
	return source_up, dest_down
end

local function _connect_suggest_port(base_port, boundary_path)
	local inst = tostring(boundary_path or ""):match("([^%.]+)$") or ""
	inst = inst:gsub("^u_", "")
	if inst == "" then return base_port end
	return tostring(base_port or "sig") .. "_" .. inst
end


local function _connect_path_to_module_map(mods)
	local path_to_module = {}
	for module_name, mod in pairs(mods or {}) do
		for _, inst in ipairs(mod.instances or {}) do
			if inst.hierarchical_path then
				path_to_module[inst.hierarchical_path] = module_name
			end
		end
	end
	return path_to_module
end

local function _connect_port_candidates(mods, path_to_module, boundary_path, direction)
	local module_name = path_to_module[boundary_path]
	local mod = module_name and mods[module_name] or nil
	local names = {}
	if not mod then return names, module_name end
	for _, port in ipairs(mod.ports or {}) do
		if not direction or port.direction == direction then
			table.insert(names, port.name)
		end
	end
	table.sort(names)
	return names, module_name
end

local function _connect_request_children(client, bufnr, uri, parent_path, callback)
	client:request("workspace/executeCommand", {
		command   = "lazyverilog.connectHierarchyChildren",
		arguments = { uri, parent_path or "" },
	}, function(err, result)
		if err then
			vim.notify("[LazyVerilog] Connect hierarchy: " .. tostring(err.message), vim.log.levels.ERROR)
			callback(nil)
			return
		end
		if not result or result.error then
			vim.notify("[LazyVerilog] Connect hierarchy: " .. (result and result.error or "no data"),
				vim.log.levels.ERROR)
			callback(nil)
			return
		end
		callback(result.children or {})
	end, bufnr)
end

local function _connect_select_instance(client, bufnr, uri, roots, target_module, path_to_module, callback)
	local function remember(nodes)
		for _, node in ipairs(nodes or {}) do
			if node.hierarchical_path and node.module_name then
				path_to_module[node.hierarchical_path] = node.module_name
			end
		end
	end

	-- Do not ask the user to manually choose a root/top-level expansion path.
	-- The user already told us the semantic target module via `:Connect A B`;
	-- showing package/library roots such as `uvm_pkg` or `cpu_pkg` is just
	-- implementation noise.  Instead, walk the lazy hierarchy in the background,
	-- collect only concrete instances whose module type matches target_module,
	-- and present that filtered list.
	--
	-- This preserves the server-side fix for large projects: connectInfo no
	-- longer constructs every hierarchical path in one response.  The client
	-- still may need to visit many nodes if the requested module is absent or
	-- very deep, but that cost is now paid only by this targeted Connect flow,
	-- not every time Connect metadata is opened.
	local queue = vim.deepcopy(roots or {})
	local seen = {}
	local matches = {}
	local max_nodes = 10000
	local visited_count = 0

	local function drain()
		if #queue == 0 then
			if #matches == 0 then
				vim.notify("[LazyVerilog] Connect: no instances of '" .. target_module .. "' found",
					vim.log.levels.ERROR)
				callback(nil)
				return
			end

			table.sort(matches, function(a, b)
				return tostring(a.hierarchical_path or "") < tostring(b.hierarchical_path or "")
			end)
			_float_select(matches, {
				prompt      = "Select " .. target_module .. " instance:",
				format_item = function(it)
					return (it.inst_name or "") .. "  (" .. (it.hierarchical_path or "") .. ")"
				end,
			}, callback)
			return
		end

		if visited_count >= max_nodes then
			vim.notify("[LazyVerilog] Connect: stopped hierarchy search after " .. max_nodes ..
				" nodes; narrow the project/filelist", vim.log.levels.WARN)
			callback(nil)
			return
		end

		local node = table.remove(queue, 1)
		local path = node and node.hierarchical_path or ""
		if path == "" or seen[path] then
			vim.schedule(drain)
			return
		end
		seen[path] = true
		visited_count = visited_count + 1
		remember({ node })

		if not node.root and node.module_name == target_module then
			table.insert(matches, node)
			vim.schedule(drain)
			return
		end

		_connect_request_children(client, bufnr, uri, path, function(children)
			if not children then callback(nil); return end
			remember(children)
			for _, child in ipairs(children) do
				if child.hierarchical_path and not seen[child.hierarchical_path] then
					table.insert(queue, child)
				end
			end
			drain()
		end)
	end

	drain()
end

local function _connect_prompt_boundary_ports(requests, idx, acc, callback)
	if idx > #requests then
		callback(acc)
		return
	end
	local req = requests[idx]
	_float_port_input({
		prompt = req.prompt,
		default = req.default,
		candidates = req.candidates or {},
		context = req.context,
	}, function(name)
		if not name then
			callback(nil)
			return
		end
		table.insert(acc, name)
		_connect_prompt_boundary_ports(requests, idx + 1, acc, callback)
	end)
end

--- Connect an output port of module1 instances to an input port of module2 instances
--- via interactive pickers and a floating preview.
function M.connect(module1, module2)
	if not module1 or module1 == "" or not module2 or module2 == "" then
		vim.notify("[LazyVerilog] Usage: :Connect <module1> <module2>", vim.log.levels.ERROR)
		return
	end

	local src_bufnr = vim.api.nvim_get_current_buf()
	local uri = vim.uri_from_bufnr(src_bufnr)

	local function _try_connect(retries)
		local clients = vim.lsp.get_clients({ bufnr = src_bufnr, name = "lazyverilog" })
		local client = vim.tbl_filter(function(c) return c.name == "lazyverilog" end, clients)[1]
		if not client then
			if retries > 0 then
				if _cfg then lsp.start(_cfg, bufnr) end
				vim.defer_fn(function() _try_connect(retries - 1) end, 500)
			else
				vim.notify("[LazyVerilog] no LSP client attached", vim.log.levels.WARN)
			end
			return
		end

		client:request("workspace/executeCommand", {
			command   = "lazyverilog.connectInfo",
			arguments = { uri, "lazy" },
		}, function(err, data)
			if err then
				vim.notify("[LazyVerilog] Connect: " .. tostring(err.message), vim.log.levels.ERROR)
				return
			end
			if not data or data.error then
				vim.notify("[LazyVerilog] Connect: " .. (data and data.error or "no data"),
					vim.log.levels.ERROR)
				return
			end

			local mods = data.modules or {}
			if not mods[module1] then
				vim.notify("[LazyVerilog] Connect: module '" .. module1 .. "' not found",
					vim.log.levels.ERROR); return
			end
			if not mods[module2] then
				vim.notify("[LazyVerilog] Connect: module '" .. module2 .. "' not found",
					vim.log.levels.ERROR); return
			end

			local mod1 = mods[module1]
			local mod2 = mods[module2]
			local path_to_module = _connect_path_to_module_map(mods)
			local roots = data.roots or {}

			vim.schedule(function()
				-- Step 1: pick inst1
				if #roots == 0 then
					vim.notify("[LazyVerilog] Connect: no hierarchy roots found",
						vim.log.levels.ERROR); return
				end
				_connect_select_instance(client, src_bufnr, uri, roots, module1, path_to_module, function(inst1)
					if not inst1 then return end

					-- Step 2: pick or type the source leaf output port.  If the
					-- typed name is not in the existing output-port list, the server
					-- will add it to the leaf module header before wiring the instance.
					local out_port_names = {}
					for _, p in ipairs(mod1.ports or {}) do
						if p.direction == "output" then table.insert(out_port_names, p.name) end
					end
					table.sort(out_port_names)
					_float_port_input({
						prompt = "Source output port of " .. module1 .. ":",
						default = "",
						candidates = out_port_names,
					}, function(port1_name)
						if not port1_name then return end
						local port1 = { name = port1_name }

						-- Step 3: pick inst2
						_connect_select_instance(client, src_bufnr, uri, roots, module2, path_to_module, function(inst2)
							if not inst2 then return end

							-- Step 4: pick or type the destination leaf input port.
							local in_port_names = {}
							for _, p in ipairs(mod2.ports or {}) do
								if p.direction == "input" then table.insert(in_port_names, p.name) end
							end
							table.sort(in_port_names)
							_float_port_input({
								prompt = "Destination input port of " .. module2 .. ":",
								default = "",
								candidates = in_port_names,
							}, function(port2_name)
								if not port2_name then return end
								local port2 = { name = port2_name }
								local connect_route = inst1.hierarchical_path .. "." .. port1.name ..
								    " -> " .. inst2.hierarchical_path .. "." .. port2.name

								-- Step 5: wire name
								_float_input({ prompt = "Wire name at common root:", context = connect_route },
									function(wire_name)
										if not wire_name then return end

											-- Step 6: ask for hierarchy boundary ports, from source toward destination.
											local source_boundary_paths, dest_boundary_paths =
											    _connect_boundary_paths(inst1.hierarchical_path, inst2.hierarchical_path)
											local source_requests = {}
											for _, path in ipairs(source_boundary_paths) do
												local candidates, boundary_module = _connect_port_candidates(mods, path_to_module, path, "output")
												table.insert(source_requests, {
													prompt = "Output port on " .. path ..
													    (boundary_module and (" [" .. boundary_module .. "]") or "") ..
													    " to export " .. port1.name .. ":",
													default = "",
													candidates = candidates,
													context = connect_route,
												})
											end
											local dest_requests = {}
											for _, path in ipairs(dest_boundary_paths) do
												local candidates, boundary_module = _connect_port_candidates(mods, path_to_module, path, "input")
												table.insert(dest_requests, {
													prompt = "Input port on " .. path ..
													    (boundary_module and (" [" .. boundary_module .. "]") or "") ..
													    " to import " .. port2.name .. ":",
													default = "",
													candidates = candidates,
													context = connect_route,
												})
											end

											_connect_prompt_boundary_ports(source_requests, 1, {}, function(source_ports)
												if not source_ports then return end
												_connect_prompt_boundary_ports(dest_requests, 1, {}, function(dest_ports_down)
													if not dest_ports_down then return end

													-- The server applies destination steps from the leaf upward, while the UI asks
													-- from the LCA child downward so prompts read source-to-destination.
													local dest_ports_leaf_up = {}
													for i = #dest_ports_down, 1, -1 do
														table.insert(dest_ports_leaf_up, dest_ports_down[i])
													end

													-- Step 7: preview
													local apply_args = {
														uri,
														inst1.hierarchical_path,
														port1.name,
														inst2.hierarchical_path,
														port2.name,
														wire_name,
														table.concat(source_ports, "\n"),
														table.concat(dest_ports_leaf_up, "\n"),
													}
													client:request("workspace/executeCommand", {
														command   = "lazyverilog.connectApplyPreview",
														arguments = apply_args,
													}, function(perr, preview)
														if perr then
															vim.notify("[LazyVerilog] Connect: " .. tostring(perr.message),
																vim.log.levels.ERROR); return
														end
														if not preview or preview.error then
															vim.notify("[LazyVerilog] Connect: " ..
																(preview and preview.error or "no preview"),
																vim.log.levels.ERROR); return
														end

														vim.schedule(function()
															_connect_show_preview(preview, function(confirmed)
																if not confirmed then return end

																-- Step 8: apply
																client:request("workspace/executeCommand", {
																	command   = "lazyverilog.connectApply",
																	arguments = apply_args,
																}, function(aerr, result)
																	if aerr then
																		vim.notify("[LazyVerilog] Connect apply: " .. tostring(aerr.message),
																			vim.log.levels.ERROR); return
																	end
																	if result and result.error then
																		vim.notify("[LazyVerilog] Connect: " .. result.error,
																			vim.log.levels.ERROR); return
																	end
																	if result and result.changes then
																		vim.lsp.util.apply_workspace_edit(result, "utf-8")
																	end
																end, src_bufnr)
															end)
														end)
													end, src_bufnr)
												end)
											end)
									end)
							end)
						end)
					end)
				end)
			end)
		end, src_bufnr)
	end
	_try_connect(3)
end

--- Internal: show lint results in a vertical split.
---
--- The split is deliberately a plain nofile buffer instead of quickfix.  The
--- diagnostics are produced by the LazyVerilog server command and may include
--- parse, lint, and optional semantic diagnostics; keeping them in a dedicated
--- buffer makes `:Lint` a self-contained inspection command that does not
--- clobber the user's project quickfix list.  Press <CR> on an entry to jump to
--- its location, or q/Esc to close the list.
local function _lint_highlight_buffer(buf, items)
	local ns = vim.api.nvim_create_namespace("LazyVerilogLint")

	-- Define plugin-specific groups as defaults only.  Linking to the standard
	-- Diagnostic groups lets existing colorschemes decide the concrete colors,
	-- while still giving this nofile buffer clear visual structure.
	local links = {
		LazyVerilogLintTitle = "Title",
		LazyVerilogLintFile  = "Directory",
		LazyVerilogLintLine  = "LineNr",
		LazyVerilogLintError = "DiagnosticError",
		LazyVerilogLintWarn  = "DiagnosticWarn",
		LazyVerilogLintInfo  = "DiagnosticInfo",
		LazyVerilogLintHint  = "DiagnosticHint",
		LazyVerilogKeyGuide  = "Comment",
	}
	for group, target in pairs(links) do
		pcall(vim.api.nvim_set_hl, 0, group, { link = target, default = true })
	end

	vim.api.nvim_buf_add_highlight(buf, ns, "LazyVerilogLintTitle", 0, 0, -1)
	vim.api.nvim_buf_add_highlight(buf, ns, "LazyVerilogKeyGuide", 1, 0, -1)

	local severity_group = {
		E = "LazyVerilogLintError",
		W = "LazyVerilogLintWarn",
		I = "LazyVerilogLintInfo",
		H = "LazyVerilogLintHint",
	}

	for i, item in ipairs(items) do
		local lnum = i + 2 -- title, guide, and blank lines precede the first diagnostic.
		local line = vim.api.nvim_buf_get_lines(buf, lnum, lnum + 1, false)[1] or ""
		local severity_start, severity_end = line:find("^%[[A-Z]%]")
		if severity_start then
			vim.api.nvim_buf_add_highlight(
				buf,
				ns,
				severity_group[item.type] or "LazyVerilogLintWarn",
				lnum,
				severity_start - 1,
				severity_end
			)
		end
		local class_start, class_end = line:find("%s%[[^%]]+%]", severity_end or 1)
		if class_start then
			vim.api.nvim_buf_add_highlight(
				buf,
				ns,
				"LazyVerilogLintInfo",
				lnum,
				class_start,
				class_end
			)
		end
		if item.filename and item.filename ~= "" then
			local file_start, file_end = line:find(item.filename, 1, true)
			if file_start then
				vim.api.nvim_buf_add_highlight(buf, ns, "LazyVerilogLintFile", lnum, file_start - 1, file_end)
			end
		end
	end
end

local function _show_lint_split(items, label)
	local lines = {
		string.format("%s diagnostics (%d)", label, #items),
		"Keys: [Enter] jump  [q]/[Esc] exit",
		"",
	}
	for _, item in ipairs(items) do
		local class = item.class and item.class ~= "" and (" " .. item.class) or ""
		table.insert(lines, string.format(
			"[%s]%s %s:%d:%d: %s",
			item.type,
			class,
			item.filename,
			item.lnum,
			item.col,
			item.text
		))
	end

	local source_win = vim.api.nvim_get_current_win()
	local buf = vim.api.nvim_create_buf(false, true)
	vim.bo[buf].buftype = "nofile"
	vim.bo[buf].bufhidden = "wipe"
	vim.bo[buf].buflisted = false
	vim.bo[buf].swapfile = false
	vim.api.nvim_buf_set_lines(buf, 0, -1, false, lines)
	vim.bo[buf].modifiable = false
	vim.b[buf].lazyverilog_lint_items = items
	_lint_highlight_buffer(buf, items)

	-- Split the current window, then replace the split's buffer.  `:vnew`
	-- would create an extra unnamed buffer before we install the lint buffer,
	-- leaving a stray listed [No Name] buffer behind.
	vim.cmd("rightbelow vertical split")
	local win = vim.api.nvim_get_current_win()
	vim.api.nvim_win_set_buf(win, buf)
	vim.wo[win].wrap = false
	vim.wo[win].number = false
	vim.wo[win].relativenumber = false
	vim.bo[buf].filetype = "lazyverilog-lint"

	local function close()
		if vim.api.nvim_win_is_valid(win) then
			vim.api.nvim_win_close(win, true)
		end
	end

	local function jump()
		local row = vim.api.nvim_win_get_cursor(0)[1]
		local item = vim.b[buf].lazyverilog_lint_items[row - 3]
		if not item then
			return
		end
		if vim.api.nvim_win_is_valid(source_win) then
			vim.api.nvim_set_current_win(source_win)
		else
			vim.cmd("wincmd p")
		end
		vim.cmd("edit " .. vim.fn.fnameescape(item.filename))
		vim.api.nvim_win_set_cursor(0, { item.lnum, math.max(item.col - 1, 0) })
	end

	local map_opts = { buffer = buf, noremap = true, silent = true }
	vim.keymap.set("n", "q", close, map_opts)
	vim.keymap.set("n", "<Esc>", close, map_opts)
	vim.keymap.set("n", "<CR>", jump, map_opts)
end

--- Internal: request lint results and display them in a vertical split.
--- @param filter_file string|nil  absolute path to restrict results to, or nil for all files
--- @param label string            prefix for notify messages (e.g. "Lint" or "LintAll")
--- @param command string          server executeCommand name
--- @param opts table|nil          optional behavior, e.g. { progress = true }
local function _run_lint(filter_file, label, command, opts)
	opts = opts or {}
	local src_bufnr = vim.api.nvim_get_current_buf()
	local clients = vim.lsp.get_clients({ bufnr = src_bufnr, name = "lazyverilog" })
	if #clients == 0 then
		clients = vim.lsp.get_clients({ name = "lazyverilog" })
	end
	local client = nil
	for _, c in ipairs(clients) do
		if c.name == "lazyverilog" then
			client = c
			break
		end
	end
	if not client then
		vim.notify("[LazyVerilog] no LSP client attached", vim.log.levels.WARN)
		return
	end
	local current_uri = vim.uri_from_bufnr(src_bufnr)
	local progress_timer = nil
	local progress_started_at = nil
	if opts.progress then
		progress_started_at = vim.loop.hrtime()
		progress_timer = vim.loop.new_timer()
		if progress_timer then
			progress_timer:start(1000, 3000, vim.schedule_wrap(function()
				local elapsed = (vim.loop.hrtime() - progress_started_at) / 1e9
				vim.notify(
					string.format("[LazyVerilog] %s still running... %.0fs elapsed", label, elapsed),
					vim.log.levels.INFO
				)
			end))
		end
	end
	local function stop_progress()
		if progress_timer then
			progress_timer:stop()
			progress_timer:close()
			progress_timer = nil
		end
	end
	client:request("workspace/executeCommand", {
		command = command,
		arguments = { current_uri },
	}, function(err, result)
		stop_progress()
		if err then
			vim.notify("[LazyVerilog] " .. label .. ": " .. tostring(err.message), vim.log.levels.ERROR)
			return
		end
		if not result or #result == 0 then
			vim.notify("[LazyVerilog] " .. label .. ": no violations found", vim.log.levels.INFO)
			return
		end
		vim.schedule(function()
			local items = {}
			local severity_map = { Error = "E", Warning = "W", Hint = "I", Information = "I" }
			local function split_lint_class(message)
				local class, rest = message:match("^(%[[^%]]+%])%s*(.*)$")
				if class then
					return class, rest
				end
				return "", message
			end
			for _, d in ipairs(result) do
				if filter_file == nil or d.file == filter_file then
					local class, text = split_lint_class(d.message)
					table.insert(items, {
						filename = d.file,
						lnum     = d.line,
						col      = d.col,
						class    = class,
						text     = text,
						type     = severity_map[d.severity] or "W",
					})
				end
			end
			if #items == 0 then
				vim.notify("[LazyVerilog] " .. label .. ": no violations found", vim.log.levels.INFO)
				return
			end
			table.sort(items, function(a, b)
				if a.filename ~= b.filename then return a.filename < b.filename end
				if a.lnum ~= b.lnum then return a.lnum < b.lnum end
				if a.col ~= b.col then return a.col < b.col end
				return a.text < b.text
			end)
			_show_lint_split(items, label)
			vim.notify(
				string.format("[LazyVerilog] %s: %d violation(s)", label, #items),
				vim.log.levels.INFO
			)
		end)
	end, src_bufnr)
end

--- Run lint on the current file only and populate the quickfix list.
function M.lint()
	local src_bufnr = vim.api.nvim_get_current_buf()
	local current_file = vim.uri_to_fname(vim.uri_from_bufnr(src_bufnr))
	_run_lint(current_file, "Lint", "lazyverilog.lint")
end

--- Show diagnostics for all indexed project files from the .f filelist.
function M.lint_all()
	local choice = vim.fn.confirm(
		"LazyVerilog LintAll will synchronously parse and lint all .f files. This may take a while. Continue?",
		"&Yes\n&No",
		2
	)
	if choice ~= 1 then
		vim.notify("[LazyVerilog] LintAll cancelled", vim.log.levels.INFO)
		return
	end
	vim.notify("[LazyVerilog] LintAll: parsing and linting all .f files...", vim.log.levels.INFO)
	_run_lint(nil, "LintAll", "lazyverilog.lintAll", { progress = true })
end

return M
