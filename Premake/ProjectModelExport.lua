--
-- ProjectModelExport.lua, version 0.1.0
--
-- Hart's project-model exporter for Premake 5.0.0-beta2. A workspace's premake5.lua loads it with
-- dofile before it declares the workspace. From then on, every Visual Studio action (vs2010 and
-- later) also writes <workspace location>/<WorkspaceName>.ProjectModel.json and one
-- compile_commands.json per configuration, right after the .sln. Other actions are untouched.
-- The format is Docs/ProjectModel.md in the Hart repository.
--
-- Source of truth: Tools/Premake/ProjectModelExport.lua in the Hart repository. Copies in other
-- repositories are never edited: change the source, then copy it over (Hart decision D11).
--

local p = premake

-- Loaded twice (a copy included from two scripts): hand back the first module, so the hook is
-- installed once and settings made through either result land in the same table.
local loadedKey = "hart.ProjectModelExport"
if package.loaded[loadedKey] then
	return package.loaded[loadedKey]
end

local m = {}
package.loaded[loadedKey] = m

m.version = "0.2.0"

-- Settings (Docs/ProjectModel.md, "How it runs"). nil means the default.
m.compileCommandsDir = nil   -- default ".hart/{platform}/{configuration}", relative to the workspace location
m.regenerate = nil           -- default: the running Premake command line, in its working directory
m.clangd = true              -- when the workspace has no .clangd, write one for the first configuration
m.inputs = nil               -- default: the scripts Premake loaded in this run

local defaultCompileCommandsDir = ".hart/{platform}/{configuration}"


---------------------------------------------------------------------------------------------------
-- Scripts loaded in this run (the default generator.inputs)
---------------------------------------------------------------------------------------------------

-- Premake's include() calls the global dofile, and records what it included in io._includedFiles.
-- Wrapping dofile from here on catches every later dofile and include; io._includedFiles adds the
-- includes made before this file was loaded. A plain dofile made before that is missed, which is
-- why a workspace loads this file first.
local loadedScripts = {}
local loadedScriptSet = {}

local function recordScript(fileName)
	if type(fileName) ~= "string" or fileName:startswith("$/") then
		return   -- scripts embedded in premake5.exe
	end
	local absolute = path.getabsolute(fileName)
	if not os.isfile(absolute) then
		absolute = os.locate(fileName)
	end
	if absolute and os.isfile(absolute) and not loadedScriptSet[absolute:lower()] then
		loadedScriptSet[absolute:lower()] = true
		table.insert(loadedScripts, absolute)
	end
end

if _MAIN_SCRIPT then
	recordScript(_MAIN_SCRIPT)
end
recordScript(debug.getinfo(1, "S").source:match("^@(.*)$"))

do
	local baseDofile = dofile
	-- Global by necessity: include() and the scripts look dofile up in _G.
	_G.dofile = function(fileName, ...)
		recordScript(fileName)
		return baseDofile(fileName, ...)
	end
end


---------------------------------------------------------------------------------------------------
-- JSON: a small deterministic writer. Objects keep insertion order; null, [] and {} are explicit.
---------------------------------------------------------------------------------------------------

local jsonNull = setmetatable({}, { __tostring = function() return "null" end })
local objectMeta = {}
local arrayMeta = {}

-- object("key", value, "key", value, ...). A nil value is written as null.
local function object(...)
	local result = setmetatable({ keys = {}, values = {} }, objectMeta)
	local count = select("#", ...)
	for i = 1, count, 2 do
		local key, value = select(i, ...)
		table.insert(result.keys, key)
		result.values[key] = value
	end
	return result
end

local function objectSet(obj, key, value)
	if obj.values[key] == nil and not table.contains(obj.keys, key) then
		table.insert(obj.keys, key)
	end
	obj.values[key] = value
end

local function array(list)
	local result = { items = {} }
	for i, value in ipairs(list or {}) do
		result.items[i] = value
	end
	return setmetatable(result, arrayMeta)
end

local function arrayAdd(arr, value)
	table.insert(arr.items, value)
end

local escapes = { ['"'] = '\\"', ["\\"] = "\\\\", ["\b"] = "\\b", ["\f"] = "\\f", ["\n"] = "\\n", ["\r"] = "\\r", ["\t"] = "\\t" }

local function encodeString(value)
	return '"' .. value:gsub('[%c"\\]', function(c)
		return escapes[c] or string.format("\\u%04x", c:byte())
	end) .. '"'
end

local function encode(value, indent, out)
	local kind = type(value)
	if value == nil or value == jsonNull then
		table.insert(out, "null")
	elseif kind == "boolean" then
		table.insert(out, value and "true" or "false")
	elseif kind == "number" then
		if math.type(value) ~= "integer" then
			error("ProjectModelExport: only integers are written to JSON, got " .. tostring(value))
		end
		table.insert(out, tostring(value))
	elseif kind == "string" then
		table.insert(out, encodeString(value))
	elseif getmetatable(value) == arrayMeta then
		if #value.items == 0 then
			table.insert(out, "[]")
			return
		end
		local inner = indent .. "  "
		table.insert(out, "[\n")
		for i, item in ipairs(value.items) do
			table.insert(out, inner)
			encode(item, inner, out)
			table.insert(out, i < #value.items and ",\n" or "\n")
		end
		table.insert(out, indent .. "]")
	elseif getmetatable(value) == objectMeta then
		if #value.keys == 0 then
			table.insert(out, "{}")
			return
		end
		local inner = indent .. "  "
		table.insert(out, "{\n")
		for i, key in ipairs(value.keys) do
			table.insert(out, inner .. encodeString(key) .. ": ")
			encode(value.values[key], inner, out)
			table.insert(out, i < #value.keys and ",\n" or "\n")
		end
		table.insert(out, indent .. "}")
	else
		error("ProjectModelExport: cannot write a " .. kind .. " as JSON (use object() or array())")
	end
end

local function toJson(value)
	local out = {}
	encode(value, "", out)
	table.insert(out, "\n")
	return table.concat(out)
end


---------------------------------------------------------------------------------------------------
-- Files: atomic, and only when the content changed
---------------------------------------------------------------------------------------------------

-- Lua's os.rename can't replace an existing file on Windows, and Premake has no replacing rename.
-- cmd's `move /Y` renames with MoveFileEx(MOVEFILE_REPLACE_EXISTING), which on one NTFS volume
-- swaps the file in one step: a reader sees the old file or the new one, never a missing or
-- partial file. A path cmd would expand (%, !) or that move refuses falls back to remove-then-
-- rename, which leaves a moment with no file but never a partial one.
local function replaceFile(source, target)
	if not os.isfile(target) then
		return os.rename(source, target)
	end
	if not source:find("[%%!\"]") and not target:find("[%%!\"]") then
		local command = string.format('move /Y "%s" "%s" >nul 2>nul', path.translate(source), path.translate(target))
		if os.execute(command) and not os.isfile(source) then
			return true
		end
	end
	os.remove(target)
	return os.rename(source, target)
end

-- Returns "written" or "unchanged".
local function writeIfChanged(fileName, content)
	if os.isfile(fileName) and io.readfile(fileName) == content then
		return "unchanged"
	end

	local folder = path.getdirectory(fileName)
	if not os.isdir(folder) then
		local ok, err = os.mkdir(folder)
		if not ok then
			error(string.format("ProjectModelExport: cannot create %s: %s", folder, tostring(err)), 0)
		end
	end

	local temporary = fileName .. ".tmp"
	local file, err = io.open(temporary, "wb")
	if not file then
		error(string.format("ProjectModelExport: cannot write %s: %s", temporary, tostring(err)), 0)
	end
	local ok, writeErr = file:write(content)
	if ok then
		ok, writeErr = file:flush()
	end
	file:close()
	if ok then
		ok, writeErr = replaceFile(temporary, fileName)
	end
	if not ok then
		os.remove(temporary)
		error(string.format("ProjectModelExport: cannot write %s: %s", fileName, tostring(writeErr)), 0)
	end
	return "written"
end


---------------------------------------------------------------------------------------------------
-- Small helpers
---------------------------------------------------------------------------------------------------

-- A path for the model: forward slashes, relative to the workspace root when inside it.
local function modelPath(root, value)
	if value == nil then
		return nil
	end
	value = path.normalize(value):gsub("\\", "/")
	if not path.isabsolute(value) then
		return value
	end
	local lowerValue, lowerRoot = value:lower(), root:lower()
	if lowerValue == lowerRoot then
		return "."
	end
	if lowerRoot:sub(-1) ~= "/" then
		lowerRoot = lowerRoot .. "/"
	end
	if lowerValue:sub(1, #lowerRoot) == lowerRoot then
		return value:sub(#lowerRoot + 1)
	end
	return value
end

local function modelPaths(root, list)
	local result = {}
	for _, value in ipairs(list or {}) do
		table.insert(result, modelPath(root, value))
	end
	return result
end

-- A Windows command line split the way the C runtime splits it into argv (CommandLineToArgvW
-- rules, with the 2008+ "" rule inside quotes).
local function splitCommandLine(line)
	local args = {}
	local i, n = 1, #line
	while true do
		while i <= n and line:sub(i, i):match("[ \t]") do
			i = i + 1
		end
		if i > n then
			break
		end
		local current, quoted = {}, false
		while i <= n do
			local c = line:sub(i, i)
			if not quoted and (c == " " or c == "\t") then
				break
			elseif c == "\\" then
				local j = i
				while j <= n and line:sub(j, j) == "\\" do
					j = j + 1
				end
				local count = j - i
				if line:sub(j, j) == '"' then
					table.insert(current, string.rep("\\", count // 2))
					if count % 2 == 1 then
						table.insert(current, '"')
						j = j + 1
					end
				else
					table.insert(current, string.rep("\\", count))
				end
				i = j
			elseif c == '"' then
				if quoted and line:sub(i + 1, i + 1) == '"' then
					table.insert(current, '"')
					i = i + 2
				else
					quoted = not quoted
					i = i + 1
				end
			else
				table.insert(current, c)
				i = i + 1
			end
		end
		table.insert(args, table.concat(current))
	end
	return args
end

local function appendAll(target, list)
	for _, value in ipairs(list or {}) do
		table.insert(target, value)
	end
	return target
end

local function compareVersions(a, b)
	local partsA, partsB = string.explode(a, ".", true), string.explode(b, ".", true)
	for i = 1, math.max(#partsA, #partsB) do
		local x, y = tonumber(partsA[i]) or 0, tonumber(partsB[i]) or 0
		if x ~= y then
			return x < y
		end
	end
	return false
end


---------------------------------------------------------------------------------------------------
-- The machine: MSBuild, the default MSVC version, the newest Windows SDK
---------------------------------------------------------------------------------------------------

local machine

local function vswhere(arguments)
	local programFiles = os.getenv("ProgramFiles(x86)") or "C:\\Program Files (x86)"
	local exe = path.translate(path.join(programFiles, "Microsoft Visual Studio/Installer/vswhere.exe"))
	if not os.isfile(exe) then
		return nil
	end
	-- The outer quotes keep cmd from stripping the ones around the program path.
	local output, code = os.outputof(string.format('""%s" %s"', exe, arguments))
	if code ~= 0 or not output then
		return nil
	end
	local line = output:match("^%s*([^\r\n]+)")
	return line and line:gsub("\\", "/")
end

local function newestWindowsSdk()
	local root = os.getWindowsRegistry("HKLM:SOFTWARE\\Microsoft\\Windows Kits\\Installed Roots\\KitsRoot10")
	if not root or root == "" then
		root = path.join(os.getenv("ProgramFiles(x86)") or "C:/Program Files (x86)", "Windows Kits/10")
	end
	local newest
	for _, folder in ipairs(os.matchdirs(path.join(root, "Include/10.*"))) do
		local version = path.getname(folder)
		if os.isfile(path.join(folder, "um/Windows.h")) and (not newest or compareVersions(newest, version)) then
			newest = version
		end
	end
	return newest
end

local function getMachine()
	if machine then
		return machine
	end
	machine = {}
	machine.msbuild = vswhere('-latest -requires Microsoft.Component.MSBuild -find "MSBuild\\**\\Bin\\MSBuild.exe"') or "MSBuild.exe"
	machine.vsRoot = vswhere("-latest -requires Microsoft.Component.MSBuild -property installationPath")
	machine.windowsSdk = newestWindowsSdk()
	return machine
end

-- The MSVC version a toolset builds with when the scripts pin none (toolsversion). MSBuild reads
-- it from Microsoft.VCToolsVersion.<toolset>.default.props, else the unversioned file
-- (Microsoft.Cpp.VCTools.props); a side-by-side toolset install can pin the former to an older
-- MSVC than the newest installed.
local function defaultToolsVersion(toolsetVersion)
	local vsRoot = getMachine().vsRoot
	if not vsRoot then
		return nil
	end
	local folder = path.join(vsRoot, "VC/Auxiliary/Build")
	for _, name in ipairs({ "Microsoft.VCToolsVersion." .. toolsetVersion .. ".default.props", "Microsoft.VCToolsVersion.default.props" }) do
		local file = path.join(folder, name)
		if os.isfile(file) then
			return io.readfile(file):match("<VCToolsVersion[^>]*>%s*([%d%.]+)%s*<")
		end
	end
	return nil
end


---------------------------------------------------------------------------------------------------
-- Visual Studio's view of names and macros
---------------------------------------------------------------------------------------------------

-- MSBuild's name for a solution project in -t: the name as the .sln spells it, with % $ @ ; . ( ) '
-- turned into _ (ProjectInSolution.CleanseProjectName), behind its solution folders, joined by \.
-- Verified by running MSBuild on generated solutions: spaces stay, and "Outer/Inner" groups make
-- "Outer\Inner\Name".
local function cleanseMSBuildName(name)
	return (name:gsub("[%%%$@;%.%(%)']", "_"))
end

local function buildIds(wks)
	local result = {}
	p.tree.traverse(p.workspace.grouptree(wks), {
		onleaf = function(node)
			-- The .sln writes project names XML-escaped (vs2005.esc) and folder names as they are.
			local parts = { cleanseMSBuildName(p.vstudio.vs2005.esc(node.project.name)) }
			local parent = node.parent
			while parent and parent.parent do
				table.insert(parts, 1, cleanseMSBuildName(parent.name))
				parent = parent.parent
			end
			result[node.project.name] = table.concat(parts, "\\")
		end,
	})
	return result
end

-- Under Visual Studio actions Premake bakes path tokens (%{cfg.objdir}, %{cfg.buildtarget.directory},
-- ...) into MSBuild macros ($(IntDir), $(TargetDir), ...). The model wants concrete values, so these
-- macros are expanded back with the values MSBuild would give them.
local function msbuildMacros(cfg)
	local prj, wks = cfg.project, cfg.workspace
	local function folder(dir)
		return path.translate(dir) .. "\\"
	end
	local target = cfg.buildtarget
	return {
		intdir = folder(cfg.objdir),
		outdir = folder(target.directory),
		targetdir = folder(target.directory),
		projectdir = folder(prj.location),
		solutiondir = folder(wks.location),
		projectname = prj.name,
		solutionname = wks.name,
		targetname = target.prefix .. target.basename,
		targetfilename = target.name,
		targetext = target.extension,
		targetpath = path.translate(target.abspath),
		configuration = p.vstudio.projectPlatform(cfg),
		platform = p.vstudio.archFromConfig(cfg, true),
	}
end

local function expandMacros(value, macros)
	return (value:gsub("()%$%(([%w_]+)%)()", function(_, name, after)
		local expansion = macros[name:lower()]
		if not expansion then
			return nil
		end
		-- $(IntDir) ends with \; "$(IntDir)/Generated" must not become "...\\/Generated".
		local nextChar = value:sub(after, after)
		if (nextChar == "/" or nextChar == "\\") and expansion:sub(-1) == "\\" then
			expansion = expansion:sub(1, -2)
		end
		return expansion
	end))
end

local function expandMacrosInList(list, macros)
	local result = {}
	for _, value in ipairs(list or {}) do
		table.insert(result, expandMacros(value, macros))
	end
	return result
end

-- A build-event command as cmd runs it: macros expanded, %[path] made an absolute quoted Windows
-- path (Premake would make it relative to the project folder, where MSBuild runs the event), and
-- command tokens ({MKDIR}, {COPYFILE}, ...) translated.
local function expandCommands(list, cfg, macros)
	local result = {}
	for _, command in ipairs(list or {}) do
		command = expandMacros(command, macros)
		command = command:gsub("%%%[([^%]\r\n]*)%]", function(value)
			local absolute = path.getabsolute(value, cfg.project.basedir)
			if value:endswith("/") or value:endswith("\\") then
				absolute = absolute .. "/"
			end
			return '"' .. path.translate(absolute) .. '"'
		end)
		table.insert(result, os.translateCommands(command, "windows"))
	end
	return result
end


---------------------------------------------------------------------------------------------------
-- Resolved settings, mirroring Premake's vs2010 generator (vs2010_vcxproj.lua) and MSBuild's
-- defaults (Microsoft.Cl.Common.props, Microsoft.Link.Common.props)
---------------------------------------------------------------------------------------------------

local kinds = {
	ConsoleApp = "console-app",
	WindowedApp = "windowed-app",
	SharedLib = "shared-library",
	StaticLib = "static-library",
}

local roles = {}
for _, ext in ipairs({ ".c", ".cc", ".cpp", ".cxx", ".c++", ".cppm", ".ixx", ".m", ".mm" }) do roles[ext] = "source" end
for _, ext in ipairs({ ".h", ".hh", ".hpp", ".hxx", ".inl", ".ipp" }) do roles[ext] = "header" end
for _, ext in ipairs({ ".hlsl", ".hlsli", ".glsl", ".vert", ".frag", ".geom", ".comp", ".tesc", ".tese", ".fx", ".fxh" }) do roles[ext] = "shader" end
for _, ext in ipairs({ ".rc", ".manifest" }) do roles[ext] = "resource" end
roles[".natvis"] = "natvis"

local function fileRole(fileName)
	return roles[path.getextension(fileName):lower()] or "other"
end

-- m.languageStandard: only these reach LanguageStandard; anything else leaves MSVC's default, C++14.
local cppStandards = { ["C++14"] = "c++14", ["C++17"] = "c++17", ["C++20"] = "c++20", ["C++latest"] = "c++latest" }
-- m.languageStandardC: C11 and C17 only; otherwise the field is absent (toolchain default).
local cStandards = { C11 = "c11", C17 = "c17" }
-- m.optimization: no optimize writes Disabled.
local optimizeLevels = { Off = "off", Debug = "debug", Size = "size", Speed = "speed", Full = "full", On = "full" }
-- m.warningLevel: Default (and unset) is Level3.
local warningLevels = { Off = "off", Extra = "extra", High = "high", Everything = "everything" }

local function isLinkedKind(kind)
	return kind == p.CONSOLEAPP or kind == p.WINDOWEDAPP or kind == p.SHAREDLIB
end

-- m.debugInformationFormat. Without symbols, MSBuild's default is ProgramDatabase (/Zi).
local function debugInfo(cfg)
	local symbols = cfg.symbols
	if symbols == p.ON or symbols == "FastLink" or symbols == "Full" then
		local _, toolVersion = p.config.toolset(cfg)
		if cfg.debugformat == "c7" then
			return "embedded"
		elseif (cfg.clr and cfg.clr ~= p.OFF) or p.config.isOptimizedBuild(cfg) or cfg.editandcontinue == p.OFF
			or (toolVersion and toolVersion:startswith("LLVM-vs")) then
			return "separate"
		end
		return "edit-and-continue"
	elseif symbols == p.OFF then
		return "none"
	end
	return "separate"
end

-- m.useDebugLibraries / m.runtimeLibrary.
local function runtime(cfg)
	local value = p.config.getruntime(cfg) or iif(p.config.isDebugBuild(cfg), "Debug", "Release")
	return object("debug", value:endswith("Debug"), "static", cfg.staticruntime == "On")
end

-- The linker's PDB: m.generateDebugInformation writes false only for symbols "Off"; otherwise
-- MSBuild links with /DEBUG and writes $(OutDir)$(TargetName).pdb unless symbolspath says where.
local function linkerPdb(cfg)
	if not isLinkedKind(cfg.kind) or cfg.symbols == p.OFF then
		return nil
	end
	if cfg.symbolspath and cfg.debugformat ~= "c7" then
		return cfg.symbolspath
	end
	local target = cfg.buildtarget
	return path.join(target.directory, target.prefix .. target.basename .. ".pdb")
end

local function compileFor(cfg, root, macros)
	local defines = table.arraycopy(cfg.defines)
	if cfg.exceptionhandling == p.OFF then
		table.insert(defines, "_HAS_EXCEPTIONS=0")   -- m.clCompilePreprocessorDefinitions
	end

	local forceIncludes = {}
	for _, value in ipairs(cfg.forceincludes) do
		table.insert(forceIncludes, path.isabsolute(value) and modelPath(root, value) or value)
	end

	local pch = jsonNull
	if cfg.pchheader and not cfg.flags.NoPCH then
		pch = object("header", cfg.pchheader, "source", modelPath(root, cfg.pchsource))
	end

	local compile = object(
		"cppStandard", cppStandards[cfg.cppdialect] or "c++14",
		"cStandard", cStandards[cfg.cdialect],
		"defines", array(defines),
		"includeDirs", array(modelPaths(root, cfg.includedirs)),
		"externalIncludeDirs", array(modelPaths(root, cfg.externalincludedirs)),
		"forceIncludes", array(forceIncludes),
		"pch", pch,
		"optimize", optimizeLevels[cfg.optimize] or "off",
		"debugInfo", debugInfo(cfg),
		"runtime", runtime(cfg),
		"rtti", cfg.rtti ~= p.OFF,
		"exceptions", cfg.exceptionhandling ~= p.OFF,
		"warnings", object(
			"level", warningLevels[cfg.warnings] or "normal",
			"disabled", array(cfg.disablewarnings),
			"asErrors", (cfg.flags.FatalCompileWarnings and cfg.warnings ~= p.OFF) and true or false),
		"flags", array(expandMacrosInList(cfg.buildoptions, macros)))
	if not cStandards[cfg.cdialect] then
		-- Absent, not null: the schema reads a missing cStandard as "the toolchain's default".
		table.remove(compile.keys, table.indexof(compile.keys, "cStandard"))
	end
	return compile
end

local function linkFor(cfg, root)
	if not isLinkedKind(cfg.kind) then
		return jsonNull
	end
	local libraries = {}
	for _, link in ipairs(cfg.links) do
		if not p.workspace.findproject(cfg.workspace, link) then
			table.insert(libraries, path.isabsolute(link) and modelPath(root, link) or link)
		end
	end
	return object(
		"libraries", array(libraries),
		"libraryDirs", array(modelPaths(root, cfg.libdirs)),
		"flags", array(cfg.linkoptions))
end

local function outputFor(cfg, root)
	local importLibrary
	if cfg.kind == p.SHAREDLIB and not cfg.flags.NoImportLib then
		importLibrary = cfg.linktarget.abspath
	end
	return object(
		"file", modelPath(root, cfg.buildtarget.abspath),
		"importLibrary", modelPath(root, importLibrary),
		"symbols", modelPath(root, linkerPdb(cfg)),
		"intermediateDir", modelPath(root, cfg.objdir))
end

-- Visual Studio starts LocalDebuggerCommand, by default $(TargetPath), with the arguments joined by
-- spaces, in $(ProjectDir) unless debugdir says otherwise.
local function runFor(cfg, root, macros)
	local command = cfg.debugcommand and expandMacros(cfg.debugcommand, macros)
	if not command then
		if not (cfg.kind == p.CONSOLEAPP or cfg.kind == p.WINDOWEDAPP) then
			return jsonNull
		end
		command = cfg.buildtarget.abspath
	end
	local cwd = cfg.debugdir and expandMacros(cfg.debugdir, macros) or cfg.project.location
	local env = object()
	for _, entry in ipairs(expandMacrosInList(cfg.debugenvs, macros)) do
		local name, value = entry:match("^([^=]+)=(.*)$")
		if name then
			objectSet(env, name, value)
		end
	end
	return object(
		"command", modelPath(root, command),
		"args", array(splitCommandLine(table.concat(expandMacrosInList(cfg.debugargs, macros), " "))),
		"cwd", modelPath(root, cwd),
		"env", env)
end

local function stepsFor(cfg, macros)
	local preBuild = expandCommands(cfg.prebuildcommands, cfg, macros)
	local preLink = expandCommands(cfg.prelinkcommands, cfg, macros)
	local postBuild = expandCommands(cfg.postbuildcommands, cfg, macros)
	if #preBuild + #preLink + #postBuild == 0 then
		return jsonNull
	end
	return object("shell", "cmd", "preBuild", array(preBuild), "preLink", array(preLink), "postBuild", array(postBuild))
end


---------------------------------------------------------------------------------------------------
-- compile_commands.json
---------------------------------------------------------------------------------------------------

-- A file configuration only holds what the file's own filters set. The generator writes those as
-- per-file overrides on top of the project's settings; this view does the same for Premake's
-- toolset helpers: scalars from the file when set, lists joined, flags merged.
local function fileView(cfg, fcfg)
	return setmetatable({}, {
		__index = function(_, key)
			local fileValue = fcfg[key]
			local projectValue = cfg[key]
			if fileValue == nil then
				return projectValue
			end
			if type(fileValue) == "table" and type(projectValue) == "table" then
				if key == "flags" then
					local merged = table.shallowcopy(projectValue)
					for k, v in pairs(fileValue) do
						if type(k) == "number" then
							table.insert(merged, v)
						else
							merged[k] = v
						end
					end
					return merged
				end
				if #fileValue == 0 then
					return projectValue
				end
				return table.join(projectValue, fileValue)
			end
			return fileValue
		end,
	})
end

local debugInfoFlags = { ["separate"] = "/Zi", ["embedded"] = "/Z7", ["edit-and-continue"] = "/ZI" }

-- Flags that only matter to a real build: precompiled headers, output paths, parallel builds, and
-- the debug-information format (replaced by the one the generator picks).
local function isBuildOnlyFlag(flag)
	local body = flag:match("^[/-](.*)$")
	if not body then
		return false
	end
	for _, prefix in ipairs({ "Yc", "Yu", "Fp", "Fo", "Fd", "Fe", "Fa", "FR", "Fr", "Fm", "Fi", "MP" }) do
		if body:startswith(prefix) then
			return true
		end
	end
	return body == "Z7" or body == "Zi" or body == "ZI" or body == "Gm" or body == "Gm-"
end

local function addFlags(arguments, flags)
	for _, flag in ipairs(flags) do
		for _, argument in ipairs(splitCommandLine(flag)) do
			if not isBuildOnlyFlag(argument) then
				table.insert(arguments, argument)
			end
		end
	end
end

local function compileCommand(cfg, fcfg, macros)
	local view = fileView(cfg, fcfg)
	local msc = p.tools.msc
	local isC
	if view.compileas and view.compileas ~= "Default" then
		isC = p.languages.isc(view.compileas)
	else
		isC = path.iscfile(fcfg.abspath)
	end

	local arguments = { iif(cfg.toolset == "clang", "clang-cl.exe", "cl.exe"), "/c" }

	if isC then
		local standard = cStandards[view.cdialect]
		if standard then
			table.insert(arguments, "/std:" .. standard)
		end
	else
		table.insert(arguments, "/std:" .. (cppStandards[view.cppdialect] or "c++14"))
	end

	addFlags(arguments, isC and msc.getcflags(view) or msc.getcxxflags(view))
	local debugFlag = debugInfoFlags[debugInfo(view)]
	if debugFlag then
		table.insert(arguments, debugFlag)
	end

	-- Defines and paths are written here rather than taken from msc.getdefines/getincludedirs:
	-- those quote for a shell and make paths relative to the project, while arguments are already
	-- split and this file's directory is the workspace root.
	addFlags(arguments, p.config.mapFlags(view, msc.defines))   -- the character set's /D
	local defines = table.join(fcfg.defines, cfg.defines)
	if view.exceptionhandling == p.OFF then
		table.insert(defines, "_HAS_EXCEPTIONS=0")
	end
	for _, define in ipairs(defines) do
		table.insert(arguments, "/D" .. define)
	end
	for _, undefine in ipairs(table.join(fcfg.undefines, cfg.undefines)) do
		table.insert(arguments, "/U" .. undefine)
	end
	for _, dir in ipairs(table.join(fcfg.includedirs, cfg.includedirs)) do
		table.insert(arguments, "/I" .. dir)
	end
	for _, dir in ipairs(table.join(fcfg.externalincludedirs, cfg.externalincludedirs)) do
		table.insert(arguments, "/external:I" .. dir)
	end
	-- m.forceIncludes writes a file's own list without inheriting the project's.
	local forceIncludes = #fcfg.forceincludes > 0 and fcfg.forceincludes or cfg.forceincludes
	for _, include in ipairs(forceIncludes) do
		table.insert(arguments, "/FI" .. include)
	end
	addFlags(arguments, expandMacrosInList(table.join(fcfg.buildoptions, cfg.buildoptions), macros))

	if view.compileas and view.compileas ~= "Default" then
		table.insert(arguments, isC and "/TC" or "/TP")
	end
	table.insert(arguments, fcfg.abspath)

	return arguments
end


---------------------------------------------------------------------------------------------------
-- The export
---------------------------------------------------------------------------------------------------

local function toolchainFor(wcfg)
	local action = p.action.current()
	local toolset = wcfg.toolset or action.toolset
	local family = "msvc"
	if toolset == "clang" then
		family = "clang-cl"
	end
	local version = wcfg.toolsversion
	if not version and family == "msvc" then
		local _, toolsetVersion = p.tools.canonical(toolset)
		version = toolsetVersion and defaultToolsVersion(toolsetVersion)
	end
	local sdk = p.project.systemversion(wcfg)
	if not sdk or sdk == "latest" or sdk == "10.0" then
		sdk = getMachine().windowsSdk
	end
	return object("family", family, "version", version, "windowsSdk", sdk)
end

local systems = { windows = "windows", linux = "linux", macosx = "macos" }
local architectures = { x86_64 = "x86_64", ARM64 = "arm64", x86 = "x86", ARM = "arm" }

-- One entry per solution configuration, in the order the scripts declare them.
local function workspaceConfigurations(wks)
	local result = {}
	for wcfg in p.workspace.eachconfig(wks) do
		local platform = p.vstudio.solutionPlatform(wcfg)
		-- No architecture means the generator's x86 (Win32).
		local arch = wcfg.architecture or "x86"
		table.insert(result, {
			wcfg = wcfg,
			name = wcfg.buildcfg,
			platform = platform,
			id = wcfg.buildcfg .. "|" .. platform,
			system = systems[wcfg.system or "windows"] or wcfg.system,
			architecture = architectures[arch] or arch:lower(),
		})
	end
	return result
end

local function compileCommandsPath(wks, config)
	local dir = (m.compileCommandsDir or defaultCompileCommandsDir)
		:gsub("{platform}", function() return config.platform end)
		:gsub("{configuration}", function() return config.name end)
	return path.join(path.getabsolute(dir, wks.location), "compile_commands.json")
end

local function defaultRegenerate()
	local argv = { _PREMAKE_COMMAND }
	appendAll(argv, _ARGV)
	return { argv = argv, cwd = _WORKING_DIR or os.getcwd() }
end

local function generatorFor(wks, root)
	local regenerate = m.regenerate or defaultRegenerate()
	local cwd = regenerate.cwd or "."
	if path.isabsolute(cwd) then
		cwd = modelPath(root, cwd)
	end

	local inputs = {}
	if m.inputs then
		for _, input in ipairs(m.inputs) do
			table.insert(inputs, modelPath(root, path.getabsolute(input, wks.location)))
		end
	else
		local included = {}
		for fileName in pairs(io._includedFiles or {}) do
			if path.isabsolute(fileName) and os.isfile(fileName) then
				table.insert(included, fileName)
			end
		end
		table.sort(included)
		for _, fileName in ipairs(included) do
			recordScript(fileName)
		end
		inputs = modelPaths(root, loadedScripts)
	end

	return object(
		"name", "hart-premake-export",
		"version", m.version,
		"buildSystem", "premake " .. _PREMAKE_VERSION,
		"regenerate", object("argv", array(regenerate.argv), "cwd", cwd),
		"inputs", array(inputs))
end

local function workspaceFor(wks, root)
	local msbuild = getMachine().msbuild
	local solution = modelPath(root, p.filename(wks, ".sln"))
	local function command(...)
		return array(appendAll({ msbuild, solution, "-m", "-nologo", "-v:minimal", "-p:Configuration={configuration}", "-p:Platform={platform}" }, { ... }))
	end
	return object(
		"name", wks.name,
		"root", root,
		"startTarget", wks.startproject,
		"nativeProject", solution,
		"build", object(
			"cwd", ".",
			"all", command(),
			"target", command("-t:{target}"),
			"clean", command("-t:Clean")))
end

-- Is this file compiled by cl at all? The generator files a source under ClCompile unless a
-- buildaction or custom build rule in any configuration moves it elsewhere (m.categorizeFile).
local function isCompiledSource(prj, fcfg)
	return p.vstudio.vc2010.categorizeFile(prj, fcfg).name == "ClCompile"
end

local function targetFor(prj, configs, root, ids, commands)
	local files = array()
	local sources = {}
	for _, fcfg in ipairs(prj._.files) do
		local role = fileRole(fcfg.abspath)
		arrayAdd(files, object("path", modelPath(root, fcfg.abspath), "role", role))
		sources[fcfg] = role == "source" and isCompiledSource(prj, fcfg)
	end

	local configurations = object()
	for _, config in ipairs(configs) do
		local cfg = p.project.getconfig(prj, config.wcfg.buildcfg, config.wcfg.platform)
		local entry
		local builds = cfg and not cfg.flags.ExcludeFromBuild and cfg.kind ~= p.NONE and cfg.kind ~= p.MAKEFILE

		if not cfg then
			-- Not in this configuration (removeconfigurations, removeplatforms): no gaps, all empty.
			entry = object("kind", "utility", "excludedFiles", array(), "dependencies", array(),
				"compile", jsonNull, "link", jsonNull, "output", jsonNull, "run", jsonNull, "steps", jsonNull)
		else
			local macros = msbuildMacros(cfg)
			local excluded = array()
			for _, fcfg in ipairs(prj._.files) do
				local fileCfg = p.fileconfig.getconfig(fcfg, cfg)
				local role = fileRole(fcfg.abspath)
				if not fileCfg or fileCfg.flags.ExcludeFromBuild or (role == "source" and not sources[fcfg]) then
					arrayAdd(excluded, modelPath(root, fcfg.abspath))
				end
			end

			local dependencies = array()
			if builds then
				-- Visual Studio has no per-configuration project dependencies: a project's
				-- references and dependson are built first in every configuration.
				local linked = {}
				for _, dep in ipairs(p.config.getlinks(cfg, "siblings", "object")) do
					linked[dep.project.name] = true
				end
				for _, dep in ipairs(p.project.getdependencies(prj, "all")) do
					arrayAdd(dependencies, object("target", dep.name, "link", linked[dep.name] == true))
				end
			end

			if builds and kinds[cfg.kind] then
				entry = object(
					"kind", kinds[cfg.kind],
					"excludedFiles", excluded,
					"dependencies", dependencies,
					"compile", compileFor(cfg, root, macros),
					"link", linkFor(cfg, root),
					"output", outputFor(cfg, root),
					"run", runFor(cfg, root, macros),
					"steps", stepsFor(cfg, macros))

				for _, fcfg in ipairs(prj._.files) do
					local fileCfg = p.fileconfig.getconfig(fcfg, cfg)
					if sources[fcfg] and fileCfg and not fileCfg.flags.ExcludeFromBuild then
						table.insert(commands[config.id], object(
							"directory", root,
							"file", fcfg.abspath,
							"arguments", array(compileCommand(cfg, fileCfg, macros))))
					end
				end
			else
				-- Utility, None, Makefile, or excluded from the solution build: builds nothing, but
				-- may run steps (Utility) and may start something (debugcommand).
				entry = object(
					"kind", "utility",
					"excludedFiles", builds and excluded or array(),
					"dependencies", dependencies,
					"compile", jsonNull,
					"link", jsonNull,
					"output", jsonNull,
					"run", cfg.debugcommand and runFor(cfg, root, macros) or jsonNull,
					"steps", builds and stepsFor(cfg, macros) or jsonNull)
			end
		end
		objectSet(configurations, config.id, entry)
	end

	return object(
		"name", prj.name,
		"buildId", ids[prj.name],
		"group", prj.group or "",
		"language", p.project.isc(prj) and "c" or "c++",
		"nativeProject", modelPath(root, p.vstudio.projectfile(prj)),
		"files", files,
		"configurations", configurations)
end

-- clangd reads one configuration's compile_commands.json, and is told which by the workspace's
-- .clangd file. That file holds one user's choice (HartProject.py select rewrites its line), so it
-- is only written when there is none: a fresh checkout then has code intelligence for the first
-- configuration without a step of its own. Returns "written", or nil when it was left alone.
local function writeDefaultClangd(wks, root, configs)
	local fileName = path.join(wks.location, ".clangd")
	if m.clangd == false or #configs == 0 or os.isfile(fileName) then
		return nil
	end
	local folder = path.getdirectory(modelPath(root, compileCommandsPath(wks, configs[1])))
	return writeIfChanged(fileName,
		"# Which configuration's compile_commands.json clangd reads: the first one, until another is chosen\n" ..
		"# (HartProject.py select rewrites the line; the rest of this file is yours). It holds one user's\n" ..
		"# choice: do not commit it.\n" ..
		"CompileFlags:\n" ..
		"  CompilationDatabase: " .. folder .. "\n")
end

function m.export(wks)
	local root = path.normalize(wks.location):gsub("\\", "/")
	local configs = workspaceConfigurations(wks)
	local ids = buildIds(wks)

	local commands = {}
	for _, config in ipairs(configs) do
		commands[config.id] = {}
	end

	local targets = array()
	for prj in p.workspace.eachproject(wks) do
		if p.project.isc(prj) or p.project.iscpp(prj) then
			arrayAdd(targets, targetFor(prj, configs, root, ids, commands))
		end
	end

	local configurations = array()
	local written, unchanged = 0, 0
	local function count(result)
		if result == "written" then
			written = written + 1
		else
			unchanged = unchanged + 1
		end
	end

	for _, config in ipairs(configs) do
		local fileName = compileCommandsPath(wks, config)
		count(writeIfChanged(fileName, toJson(array(commands[config.id]))))
		arrayAdd(configurations, object(
			"id", config.id,
			"name", config.name,
			"platform", config.platform,
			"system", config.system,
			"architecture", config.architecture,
			"toolchain", toolchainFor(config.wcfg),
			"compileCommands", modelPath(root, fileName)))
	end

	local model = object(
		"schema", 1,
		"generator", generatorFor(wks, root),
		"workspace", workspaceFor(wks, root),
		"configurations", configurations,
		"targets", targets)
	count(writeIfChanged(path.join(wks.location, wks.name .. ".ProjectModel.json"), toJson(model)))
	if writeDefaultClangd(wks, root, configs) then
		written = written + 1
	end

	print(string.format("Hart project model %s: %d file(s) written, %d unchanged", m.version, written, unchanged))
end


---------------------------------------------------------------------------------------------------
-- The hook: right after a Visual Studio action (vs2010 and later) writes the .sln
---------------------------------------------------------------------------------------------------

require("vstudio")

p.override(p.vstudio.vs2005, "generateSolution", function(base, wks)
	base(wks)
	if _ACTION and _ACTION >= "vs2010" then
		m.export(wks)
	end
end)

return m
