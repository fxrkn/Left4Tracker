-- Crashes: what the game's own crash dumps (left4dead2_crash_*.mdmp) say, in plain words.
--
-- l4d2-crashes.exe reads them and prints one JSON value per line; this script shows it. A dump holds a piece
-- of the game's memory: the program only hands over module names, addresses and a few named fields, and
-- nothing is sent anywhere. Settings in config.ini: crashes.seen (newest dump already announced).

local T = tracker.T
local function N_(text) return text end
local feature = { tab = N_("Crashes") }

local KINDS = {
    read = N_("read from an address that isn't there"), write = N_("wrote to an address that isn't there"),
    execute = N_("ran into an address that isn't code"), read_null = N_("read through an empty pointer"),
    write_null = N_("wrote through an empty pointer"), call_null = N_("called through an empty pointer"),
    access = N_("access violation"), stack_overflow = N_("stack overflow"), illegal = N_("illegal instruction"),
    privileged = N_("privileged instruction"), divide = N_("division error"), breakpoint = N_("the game stopped itself"),
    cpp = N_("unhandled C++ exception"), heap = N_("damaged memory (heap)"), fastfail = N_("failed a security check"),
    no_memory = N_("out of memory"), page = N_("a file or the page file couldn't be read"),
    none = N_("no error recorded"), other = N_("another error"),
}

local ERRORS = {
    no_game = N_("The game folder wasn't found (Settings > Game files)."),
    cant_read = N_("The file can't be read (still being written?)."),
    not_a_dump = N_("Not a crash dump, or an empty one."),
    damaged = N_("The dump is damaged or cut short."),
    not_32bit = N_("A 64-bit dump: the game is a 32-bit program, so this isn't one of its crashes."),
    no_dump = N_("That dump isn't there any more."),
    cant_recycle = N_("It couldn't be moved to the Recycle Bin, so it was left where it is."),
    failed = N_("The crashes program failed."),
}

local function hex(s) return (s:gsub(".", function(c) return string.format("%02x", c:byte()) end)) end
local function error_text(code) return T(ERRORS[code] or code) end

-- ------------------------------------------------------------------ talking to the program

local dumps, addons_package = {}, false
local loaded, busy, problem = false, nil, nil
local selected, details = nil, nil     -- a dump's name, and what "details" said about it
local show_report = false
local popup, subject = nil, nil
local next_peek = 0

local function run(args, on_line, done)
    if busy then return false end
    local ok = false
    table.insert(args, 1, "{game_bin}")
    local id, why = program.start("l4d2-crashes.exe", args, function(line)
        local v = json.decode(line)
        if type(v) ~= "table" then return end
        if v.t == "done" then ok = true
        elseif v.t == "error" then problem = v.code
        elseif on_line then on_line(v) end
    end, function()
        busy = nil
        if not ok and not problem then problem = "failed" end
        if done then done(ok) end
    end)
    if not id then
        problem = why
        return false
    end
    busy = args[2]
    return true
end

-- One toast for dumps newer than any seen before; none for what was there the first time
local function announce(newest)
    local seen = tracker.get("seen", 0)
    if seen == 0 then
        tracker.set("seen", math.max(newest, tracker.now()))
    elseif newest > seen then
        tracker.set("seen", newest)
        tracker.toast(T("The game left a new crash dump. See the Crashes tab."))
    end
end

local function load_details(name)
    selected, details, show_report = name, nil, false
    if busy then return end
    problem = nil
    run({ "details", hex(name) }, function(v)
        if v.t == "details" and v.name == selected then details = v end
    end)
end

local function refresh(keep_problem)
    if busy then return end
    local new, addons = {}, false
    if not keep_problem then problem = nil end
    loaded = true
    run({ "list" }, function(v)
        if v.t == "count" then addons = v.addons_package
        elseif v.t == "dump" then new[#new + 1] = v end
    end, function(ok)
        if not ok then return end
        dumps, addons_package = new, addons
        local still = false
        for _, d in ipairs(dumps) do still = still or d.name == selected end
        if not still then selected, details = nil, nil end
        if not selected and dumps[1] then load_details(dumps[1].name) end
    end)
end

function feature.update()
    if busy or tracker.clock() < next_peek then return end
    next_peek = tracker.clock() + 120
    local newest = nil
    run({ "peek" }, function(v)
        if v.t == "peek" then newest = v.newest end
    end, function(ok)
        if ok then
            if newest then announce(newest) end
        else
            problem = nil   -- no game folder yet: nothing to say until the tab is opened
        end
    end)
end

-- ------------------------------------------------------------------ words

local function place(d)
    if d.kind == "none" then return "-" end
    if d.module then return d.module .. "+" .. d.offset end
    return string.format(T("address %s, in no module"), d.offset or "?")
end

local function what(d)
    local text = T(KINDS[d.kind] or KINDS.other)
    if d.out_of_memory and d.kind ~= "no_memory" then text = text .. " (" .. T("memory nearly full") .. ")" end
    return text
end

local function same_count(d)
    if not d.same_key or d.same_key == "" then return 1 end
    local n = 0
    for _, o in ipairs(dumps) do
        if o.same_key == d.same_key then n = n + 1 end
    end
    return n
end

local function advice(d)
    local out = {}
    if d.out_of_memory then
        out[#out + 1] = string.format(T("The game had used %.1f of the %.0f GB it can address (it is a 32-bit program), so running out of memory may be the cause. Fewer or smaller addons (skins, sounds, maps) may help."),
            (d.used_mb or 0) / 1024, (d.limit_mb or 4096) / 1024)
    end
    if d.driver_crash then
        out[#out + 1] = string.format(T("The crash happened inside the graphics driver (%s). Updating or reinstalling the driver may help."), d.module)
    elseif d.owner == "other" or d.owner == "steam" then
        out[#out + 1] = string.format(T("The crash happened inside %s, which isn't part of the game or Windows. If it belongs to an overlay or tool you can turn off, try without it."), d.module)
    end
    if d.kind == "page" then
        out[#out + 1] = T("Windows couldn't read part of a file. A disk problem or damaged game files are possible: let Steam verify the game files.")
    elseif d.kind == "stack_overflow" then
        out[#out + 1] = T("Something called itself without end. A script from an addon or a server plugin can do that.")
    end
    if d.same >= 2 or d.same_place_other_build > 0 then
        if d.same >= 2 then
            out[#out + 1] = string.format(T("The game has crashed at this same place %d times. If you use addons, one of them may be behind it."), d.same)
        else
            out[#out + 1] = T("Another version of the game crashed at the same offset, so it may be the same problem. If you use addons, one of them may be behind it.")
        end
        if addons_package then
            out[#out + 1] = T("The Addons package can search for it: turn it on in Settings > Features, then Addons > Find the culprit.")
        else
            out[#out + 1] = T("The Addons package can search for it (it isn't installed: see Settings > Features > Get packages).")
        end
    end
    if d.current == false then
        out[#out + 1] = T("The game has been updated since this crash, so it may not happen any more.")
    end
    return out
end

-- ------------------------------------------------------------------ the tab

local function draw_details()
    local d = details
    if not d then
        if busy == "details" then ui.text_disabled(T("Reading the dump...")) end
        return
    end
    ui.separator_text(d.date)
    ui.push_wrap()
    ui.text(string.format(T("%s: %s"), place(d), what(d)))
    local facts = {}
    if d.code and d.kind ~= "none" then facts[#facts + 1] = string.format(T("error code %s"), d.code) end
    if d.module_version and d.module_version ~= "" then facts[#facts + 1] = string.format(T("module version %s"), d.module_version) end
    if d.module_date then facts[#facts + 1] = string.format(T("module built %s"), d.module_date) end
    if d.unloaded then facts[#facts + 1] = T("the module had already been unloaded") end
    ui.text_disabled(table.concat(facts, "  -  "))
    local note = d.note or {}
    facts = {}
    if note.build and note.build ~= "" then facts[#facts + 1] = string.format(T("game build %s"), note.build) end
    if d.engine_date then facts[#facts + 1] = string.format(T("engine.dll of %s"), d.engine_date) end
    if note.map and note.map ~= "" then facts[#facts + 1] = string.format(T("map %s"), note.map) end
    if note.uptime then facts[#facts + 1] = string.format(T("after %s"), tracker.format_duration(note.uptime)) end
    if note.on_server ~= nil then facts[#facts + 1] = note.on_server and T("on a server") or T("not on a server") end
    ui.text_disabled(table.concat(facts, "  -  "))
    if d.used_mb then
        ui.text_disabled(string.format(T("Memory addresses in use: %d of %d MB"), d.used_mb, d.limit_mb))
    end
    if note.gpu and note.gpu ~= "" then ui.text_disabled(note.gpu .. "  " .. (note.driver or "")) end
    if d.same_place_other_build > 0 then
        ui.text_disabled(string.format(T("%d more dump(s) crashed at the same offset in another version of that module."), d.same_place_other_build))
    end

    ui.spacing()
    ui.text_colored("blue", T("What you can try"))
    local tips = advice(d)
    for _, tip in ipairs(tips) do ui.text("-  " .. tip) end
    if #tips == 0 then ui.text_disabled(T("Nothing in this dump points to a particular cause.")) end

    ui.spacing()
    if tracker.copy_text then
        if ui.button(T("Copy report")) and tracker.copy_text(d.report) then tracker.toast(T("Report copied.")) end
        ui.same_line()
    end
    if ui.button(show_report and T("Hide report") or T("Show report")) then show_report = not show_report end
    if show_report then
        ui.indent()
        ui.text(d.report)
        ui.unindent()
    end

    ui.spacing()
    ui.separator_text(T("Seen on the stack"))
    ui.text_disabled(T("Without the game's symbols this is a guess: places the crashed thread may have come through, among old leftovers."))
    if #d.frames == 0 then ui.text_disabled(T("Nothing usable.")) end
    for _, f in ipairs(d.frames) do
        local line = f.module .. "+" .. f.offset
        if f.checked then ui.text(line)
        else ui.text_disabled(line .. "   " .. T("(not checked: the game file has changed since)")) end
    end

    ui.spacing()
    ui.separator_text(T("Loaded into the game from elsewhere"))
    ui.text_disabled(T("Overlays and other tools. Being here doesn't mean they had anything to do with the crash."))
    for _, m in ipairs(d.others) do
        ui.text(m.file .. (m.steam and "  (Steam)" or ""))
        ui.same_line()
        ui.text_disabled(m.folder)
    end
    ui.pop_wrap()
end

local function draw_popup()
    if popup then
        popup = false
        ui.open_popup(T("Delete this dump?"))
    end
    if subject and ui.begin_popup_modal(T("Delete this dump?")) then
        ui.text(string.format(T("%s (%.0f MB) goes to the Recycle Bin."), subject.date, subject.size / 1048576))
        local done = false
        ui.begin_disabled(busy ~= nil)
        if ui.button(T("Delete")) then
            problem = nil
            run({ "delete", hex(subject.name) }, nil, function() refresh(true) end)
            done = true
        end
        ui.end_disabled()
        ui.same_line()
        if ui.button(T("Cancel")) or done then
            ui.close_popup()
            subject = nil
        end
        ui.end_popup()
    end
end

local last_drawn = -1e9
local stale = false     -- the list is to be read again, once the program is free

function feature.draw()
    if tracker.clock() - last_drawn > 2 then stale = true end   -- the tab was just opened
    if stale and not busy then
        stale = false
        refresh()
    end
    -- what was asked for while the program was busy
    if not busy and selected and not details and not problem then load_details(selected) end
    last_drawn = tracker.clock()

    local bytes = 0
    for _, d in ipairs(dumps) do bytes = bytes + d.size end
    ui.align_text()
    ui.text(string.format(T("%d crash dumps, %.0f MB"), #dumps, bytes / 1048576))
    ui.same_line()
    ui.begin_disabled(busy ~= nil)
    if ui.button(T("Refresh")) then refresh() end
    ui.same_line()
    if ui.button(T("Open the folder")) then run({ "open" }) end
    ui.end_disabled()
    if problem then ui.text_colored("red", error_text(problem)) end

    if #dumps == 0 then
        if loaded and not busy and not problem then ui.text_disabled(T("No crash dumps in the game folder.")) end
    else
        local rows = math.min(#dumps, 6)
        ui.begin_child("list", 0, 34 + rows * 33)
        if ui.begin_table("dumps", 4, { row_bg = true, borders = true, scroll_y = true }) then
            ui.table_column(T("When"), 140)
            ui.table_column(T("Crashed at"))
            ui.table_column(T("What happened"))
            ui.table_column("##delete", 90)
            ui.table_freeze(0, 1)
            ui.table_headers()
            for _, d in ipairs(dumps) do
                ui.next_row()
                ui.push_id(d.name)
                ui.next_column()
                ui.align_text()
                if ui.selectable(d.date .. "##row", d.name == selected, { span_all = true, allow_overlap = true }) then
                    load_details(d.name)
                end
                ui.tooltip(d.name)
                ui.next_column()
                if d.error then
                    ui.text_disabled(d.name)
                    ui.next_column()
                    ui.text_colored("red", error_text(d.error))
                else
                    ui.text(place(d))
                    local n = same_count(d)
                    if n > 1 then
                        ui.same_line()
                        ui.text_colored("yellow", string.format(T("same crash, %d times"), n))
                    end
                    ui.next_column()
                    ui.text(what(d))
                end
                ui.next_column()
                if ui.small_button(T("Delete") .. "##d") then popup, subject = true, d end
                ui.pop_id()
            end
            ui.end_table()
        end
        ui.end_child()
        ui.begin_child("details", 0, 0)
        draw_details()
        ui.end_child()
    end
    draw_popup()
end

return feature
