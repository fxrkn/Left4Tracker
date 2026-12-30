-- Addons: what is in the game's addons folders, which of them clash, sets of them saved as presets, and a
-- guided search for the one that breaks your game.
--
-- l4d2-addons.exe does the reading and is the only thing that writes addonlist.txt; this script shows what
-- it prints (one JSON value per line) and passes it commands. Names go to it as hex, so any character works.
-- Settings in config.ini: addons.view, show_same, sort, result_kind, result_name (the last search's answer).

local T = tracker.T
local function N_(text) return text end
local feature = { tab = N_("Addons") }

local VIEWS = { N_("Addons"), N_("Conflicts"), N_("Presets"), N_("Find the culprit") }
local SORTS = { N_("Name"), N_("Size, biggest first"), N_("Author"), N_("On first") }

local ERRORS = {
    game_running = N_("The game is running. Close it first: it rewrites addonlist.txt itself."),
    no_game = N_("The game folder wasn't found (Settings > Game files)."),
    bad_list = N_("addonlist.txt isn't in a form this understands, so it was left alone."),
    cant_read_list = N_("addonlist.txt can't be read."),
    write_failed = N_("addonlist.txt couldn't be written (is it read-only?)."),
    changed = N_("addonlist.txt changed meanwhile. Look again and repeat."),
    data_folder = N_("The addons-data folder next to Left4Tracker can't be written."),
    cant_encode = N_("An addon's name can't be written into addonlist.txt."),
    bad_presets = N_("The presets file (addons-data\\presets.json) is damaged."),
    bad_search = N_("The saved search is damaged. Restore a backup under Presets."),
    search_active = N_("A search for a broken addon is under way. Finish or stop it first."),
    nothing_on = N_("No addon is on, so there is nothing to search."),
    bad_backup = N_("That backup is damaged."),
    busy = N_("Another change is still being made."),
}

local KINDS = {
    weapon = N_("weapon model or texture"), weapon_sound = N_("weapon sound"),
    survivor = N_("survivor"), survivor_sound = N_("survivor voice or sound"),
    infected = N_("infected"), infected_sound = N_("infected sound"),
    music = N_("music"), sound = N_("sound"), script = N_("script"), ui = N_("menus and HUD"), map = N_("map"),
    effect = N_("effects"), model = N_("objects"), texture = N_("textures"), config = N_("game settings"),
    other = N_("other files"),
}

local function hex(s) return (s:gsub(".", function(c) return string.format("%02x", c:byte()) end)) end

-- ------------------------------------------------------------------ talking to the program

local data = { addons = {}, by_name = {}, presets = {}, backups = {}, search = nil, list_state = "ok", running = false }
local loaded = false
local busy, progress, total = nil, 0, 0
local problem = nil          -- the last error, as its code (or the text program.start gave)
local conflicts, conflicts_stale = nil, true
local plan, popup, subject = nil, nil, nil
local result = { kind = tracker.get("result_kind", ""), name = tracker.get("result_name", "") }

local function set_result(kind, name)
    result = { kind = kind, name = name }
    tracker.set("result_kind", kind)
    tracker.set("result_name", name)
end

-- One run of the program at a time. on_line gets each decoded line; done(ok) when it ended.
local function run(args, on_line, done)
    if busy then return false end
    local ok = false
    table.insert(args, 1, "{game_bin}")
    local id, why = program.start("l4d2-addons.exe", args, function(line)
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
    busy, progress, total = args[2], 0, 0
    return true
end

local function refresh(keep_problem)
    if busy then return end
    local new = { addons = {}, by_name = {}, presets = {}, backups = {}, search = nil, list_state = "ok", running = false }
    if not keep_problem then problem = nil end
    loaded = true
    run({ "list" }, function(v)
        if v.t == "count" then
            total, new.list_state, new.running = v.n, v.list, v.running
        elseif v.t == "addon" then
            progress = progress + 1
            new.addons[#new.addons + 1] = v
            new.by_name[v.name] = v
        elseif v.t == "preset" then new.presets[#new.presets + 1] = v
        elseif v.t == "backup" then new.backups[#new.backups + 1] = v.file
        elseif v.t == "search" then new.search = v end
    end, function(ok)
        if ok then data = new end
    end)
end

-- A command that changes something: afterwards the list is read again
local function change(args)
    if busy then return end
    problem = nil
    run(args, function(v)
        if v.t == "result" then set_result(v.kind, v.name) end
    end, function()
        conflicts_stale = true
        refresh(true)
    end)
end

local function check_conflicts()
    if busy then return end
    local found = { groups = {} }
    problem, conflicts_stale = nil, false
    run({ "conflicts" }, function(v)
        if v.t == "count" then total = v.n
        elseif v.t == "read" then progress = progress + 1
        elseif v.t == "group" then found.groups[#found.groups + 1] = v
        elseif v.t == "conflicts" then found.unreadable = v.unreadable end
    end, function(ok)
        if ok then conflicts = found end
    end)
end

local function ask_plan(id, name)
    if busy then return end
    problem, plan = nil, nil
    run({ "preset-plan", tostring(id) }, function(v)
        if v.t == "plan" then plan = v end
    end, function(ok)
        if ok and plan then popup, subject = "apply", { id = id, name = name } end
    end)
end

-- ------------------------------------------------------------------ what is shown

local function title_of(name)
    local a = data.by_name[name]
    return a and a.title or (name:gsub("^workshop\\", "workshop "):gsub("%.vpk$", ""))
end

local function size_text(bytes)
    if bytes >= 1048576 then return string.format("%.1f MB", bytes / 1048576) end
    return string.format("%d KB", math.ceil(bytes / 1024))
end

local query, rows, rows_of = "", {}, {}

local function filtered(sort)
    if rows_of.addons == data.addons and rows_of.query == query and rows_of.sort == sort then return rows end
    rows_of = { addons = data.addons, query = query, sort = sort }
    rows = {}
    local q = query:lower()
    for _, a in ipairs(data.addons) do
        local text = ((a.title or "") .. "\n" .. a.name .. "\n" .. (a.author or "")):lower()
        if text:find(q, 1, true) then rows[#rows + 1] = a end
    end
    local function name(a) return (a.title or a.name):lower() end
    table.sort(rows, function(a, b)
        if sort == 2 and a.size ~= b.size then return a.size > b.size end
        if sort == 3 and (a.author or ""):lower() ~= (b.author or ""):lower() then
            -- no author goes last
            if not a.author or not b.author then return a.author ~= nil end
            return a.author:lower() < b.author:lower()
        end
        if sort == 4 and a.on ~= b.on then return a.on end
        if name(a) ~= name(b) then return name(a) < name(b) end
        return a.name < b.name
    end)
    return rows
end

local function counts()
    local on = 0
    for _, a in ipairs(data.addons) do
        if a.on then on = on + 1 end
    end
    return #data.addons, on
end

local function draw_list()
    local n, on = counts()
    local locked = busy ~= nil or data.search ~= nil
    ui.align_text()
    ui.text(string.format(T("%d addons, %d on"), n, on))
    ui.same_line()
    ui.next_width(220)
    query = ui.input_text("##search", query, T("Search"), 100)
    ui.same_line()
    ui.next_width(180)
    local sort = math.min(math.max(math.tointeger(tracker.get("sort", 1)) or 1, 1), #SORTS)
    local names = {}
    for i, s in ipairs(SORTS) do names[i] = T(s) end
    local picked, changed = ui.combo("##sort", sort, names)
    if changed then tracker.set("sort", picked) sort = picked end
    ui.same_line()
    ui.begin_disabled(busy ~= nil)
    if ui.button(T("Refresh")) then refresh() end
    ui.end_disabled()
    ui.same_line()
    ui.begin_disabled(locked or on == 0)
    if ui.button(T("Turn all off")) then popup = "all_off" end
    ui.end_disabled()

    if n == 0 then
        if loaded and not busy then ui.text_disabled(T("There are no addons in the game's addons folder.")) end
        return
    end
    local list = filtered(sort)
    if ui.begin_table("addons", 6, { row_bg = true, scroll_y = true, borders = true }) then
        ui.table_column(T("On"), 34)
        ui.table_column(T("Title"))
        ui.table_column(T("Author"), 170)
        ui.table_column(T("Version"), 62)
        ui.table_column(T("Size"), 78)
        ui.table_column("Workshop", 84)
        ui.table_freeze(0, 1)
        ui.table_headers()
        ui.clipper(#list, function(i)
            local a = list[i]
            ui.next_row()
            ui.push_id(a.name)
            ui.next_column()
            ui.begin_disabled(locked)
            local v, ticked = ui.checkbox("##on", a.on)
            if ticked then
                a.on = v
                change({ "set", hex(a.name), v and "1" or "0" })
            end
            ui.end_disabled()
            ui.next_column()
            ui.align_text()
            if a.bad then ui.text_colored("red", string.format(T("%s (can't be read)"), title_of(a.name)))
            else ui.text(title_of(a.name)) end
            ui.tooltip((a.title and a.title .. "\n" or "") .. a.name)
            ui.next_column()
            ui.text(a.author or "")
            if a.author then ui.tooltip(a.author) end
            ui.next_column()
            ui.text_disabled(a.version or "")
            ui.next_column()
            ui.text_disabled(size_text(a.size))
            ui.next_column()
            if a.workshop and ui.small_button(T("Open") .. "##w") then
                tracker.open_url("https://steamcommunity.com/sharedfiles/filedetails/?id=" .. a.workshop)
            end
            ui.pop_id()
        end)
        ui.end_table()
    end
end

local open_groups = {}

local function draw_conflicts()
    if conflicts_stale and not busy then check_conflicts() end
    ui.push_wrap()
    ui.text_disabled(T("Files that more than one addon that is on has. Which addon the game takes them from isn't known here: if something looks or sounds wrong, turn one of them off."))
    ui.pop_wrap()
    ui.begin_disabled(busy ~= nil)
    if ui.button(T("Check again")) then check_conflicts() end
    ui.end_disabled()
    ui.same_line()
    local same = tracker.get("show_same", false)
    local v, changed = ui.checkbox(T("Also show identical copies (harmless)"), same)
    if changed then tracker.set("show_same", v) same = v end
    if not conflicts then return end
    if conflicts.unreadable and conflicts.unreadable > 0 then
        ui.text_colored("yellow", string.format(T("%d addons can't be read and were left out."), conflicts.unreadable))
    end
    ui.begin_child("groups", 0, 0)
    -- Real conflicts first, then the ones that only share addon scripts, then identical copies
    local rows, clashes = {}, 0
    for pass = 1, 3 do
        for _, g in ipairs(conflicts.groups) do
            local is = g.differ > 0 and 1 or g.harmless > 0 and 2 or 3
            if is == pass and (pass < 3 or same) then rows[#rows + 1] = g end
        end
        if pass == 1 then
            clashes = #rows
            if clashes == 0 and not busy then ui.text_colored("green", T("No conflicts between the addons that are on.")) end
        end
    end
    local heading = false
    for _, g in ipairs(rows) do
        if g.differ == 0 and g.harmless > 0 and not heading then
            heading = true
            ui.spacing()
            ui.separator_text(T("Probably harmless"))
            ui.push_wrap()
            ui.text_disabled(T("The game runs these scripts from every addon that has one, so one doesn't replace the other. Two addons can still get in each other's way."))
            ui.pop_wrap()
        end
        local key = table.concat(g.addons, "|")
        ui.push_id(key)
        ui.separator()
        ui.push_wrap()
        local titles = {}
        for i, name in ipairs(g.addons) do titles[i] = title_of(name) end
        ui.text(table.concat(titles, "  +  "))
        local kinds = {}
        for kind, count in pairs(g.kinds) do kinds[#kinds + 1] = { kind = kind, count = count } end
        table.sort(kinds, function(a, b) return a.count > b.count or a.count == b.count and a.kind < b.kind end)
        for i, k in ipairs(kinds) do kinds[i] = T(KINDS[k.kind] or KINDS.other) .. " (" .. k.count .. ")" end
        local what = table.concat(kinds, ", ")
        if g.differ > 0 then
            ui.text_colored("yellow", string.format(T("Different files: %s"), what))
            if g.harmless > 0 then
                ui.text_disabled(string.format(T("and addon scripts that each run: %d (probably harmless)"), g.harmless))
            end
            if g.same > 0 then ui.text_disabled(string.format(T("and %d identical ones"), g.same)) end
        elseif g.harmless > 0 then
            ui.text_disabled(string.format(T("Addon scripts that each run: %d"), g.harmless))
            if g.same > 0 then ui.text_disabled(string.format(T("and %d identical ones"), g.same)) end
        else
            ui.text_disabled(string.format(T("Identical copies, harmless: %s"), what))
        end
        ui.pop_wrap()
        if ui.small_button((open_groups[key] and T("Hide") or T("Details")) .. "##d") then
            open_groups[key] = not open_groups[key]
        end
        if open_groups[key] then
            ui.indent()
            for _, name in ipairs(g.addons) do ui.text_disabled(name) end
            local listed = 0
            for _, f in ipairs(g.files) do
                if f[2] or f[3] or same then
                    listed = listed + 1
                    if f[2] then ui.text(f[1]) else ui.text_disabled(f[1]) end
                end
            end
            local all = g.differ + g.harmless + (same and g.same or 0)
            if all > listed then ui.text_disabled(string.format(T("... and %d more"), all - listed)) end
            ui.unindent()
        end
        ui.pop_id()
    end
    ui.end_child()
end

local new_name = ""

local function backup_text(file)
    local y, m, d, h, min, s, why = file:match("_(%d%d%d%d)(%d%d)(%d%d)%-(%d%d)(%d%d)(%d%d)%-%d+_(%a+)%.txt$")
    if not y then return file end
    local reason = why == "search" and T("before a search") or why == "restore" and T("before a restore") or T("first change of the day")
    return string.format("%s-%s-%s %s:%s:%s  (%s)", y, m, d, h, min, s, reason)
end

local function draw_presets()
    local locked = busy ~= nil or data.search ~= nil
    ui.push_wrap()
    ui.text_disabled(T("A preset remembers which addons are on and off. Addons you get after saving one are left as they are."))
    ui.pop_wrap()
    ui.next_width(260)
    new_name = ui.input_text("##name", new_name, T("Name"), 60)
    ui.same_line()
    ui.begin_disabled(locked or new_name:match("^%s*$") ~= nil or #data.addons == 0)
    if ui.button(T("Save the current set")) then
        change({ "preset-save", hex(new_name) })
        new_name = ""
    end
    ui.end_disabled()
    if #data.presets > 0 and ui.begin_table("presets", 3, { row_bg = true, borders = true }) then
        ui.table_column(T("Preset"))
        ui.table_column(T("Addons on"), 90)
        ui.table_column("##actions", 270)
        ui.table_headers()
        for _, p in ipairs(data.presets) do
            ui.next_row()
            ui.push_id(p.id)
            ui.next_column()
            ui.align_text()
            ui.text(p.name)
            ui.next_column()
            ui.text_disabled(tostring(p.on))
            ui.next_column()
            ui.begin_disabled(locked)
            if ui.button(T("Apply...")) then ask_plan(p.id, p.name) end
            ui.end_disabled()
            ui.same_line()
            ui.begin_disabled(busy ~= nil)
            if ui.button(T("Rename...")) then popup, subject = "rename", { id = p.id, name = p.name, text = p.name } end
            ui.same_line()
            if ui.button(T("Delete")) then popup, subject = "delete", { id = p.id, name = p.name } end
            ui.end_disabled()
            ui.pop_id()
        end
        ui.end_table()
    end
    ui.spacing()
    ui.separator_text(T("Backups of addonlist.txt"))
    if #data.backups == 0 then
        ui.text_disabled(T("None yet: one is made before the first change of a day."))
    end
    for i, file in ipairs(data.backups) do
        ui.push_id(i)
        ui.begin_disabled(locked)
        if ui.small_button(T("Restore...")) then popup, subject = "restore", { file = file } end
        ui.end_disabled()
        ui.same_line()
        ui.text(backup_text(file))
        ui.pop_id()
    end
end

local function draw_search()
    ui.push_wrap()
    local s = data.search
    if result.kind ~= "" and not s then
        if result.kind == "found" then
            ui.text_colored("yellow", string.format(T("Found it: %s"), title_of(result.name)))
            ui.text_disabled(result.name)
            ui.text(T("Your addons are as before. Turn this one off in the list, or replace it."))
        elseif result.kind == "together" then
            ui.text_colored("yellow", string.format(T("%s is part of it, but doesn't break the game by itself."), title_of(result.name)))
            ui.text(T("It takes two or more addons together, and this search can't pin down the others. Turning that one off should stop the problem. Your addons are as before."))
        else
            ui.text_colored("yellow", T("It isn't one of your addons: the problem stayed with all of them off."))
            ui.text(T("Your addons are as before. Look elsewhere: the game files (Steam can verify them), the server, or your settings."))
        end
        if ui.button(T("OK")) then set_result("", "") end
        ui.spacing()
        ui.separator()
    end
    if not s then
        local _, on = counts()
        ui.text(T("Something breaks or crashes your game and you don't know which addon? This turns some of them off, you try the game, and answer whether it is still broken. Your set is put back at the end, or when you stop."))
        ui.text_disabled(T("Each round: close the game before you answer, then start it and try again."))
        ui.begin_disabled(busy ~= nil or on == 0)
        if ui.button(string.format(T("Start with the %d addons that are on"), on)) then
            set_result("", "")
            change({ "search-start" })
        end
        ui.end_disabled()
    elseif s.phase ~= "damaged" then
        if s.phase == "alloff" then
            ui.text(T("First check: all your addons are now off."))
        elseif s.phase == "confirm" then
            ui.text(string.format(T("Last check: only %s is on now."), title_of(s.name)))
        else
            ui.text(string.format(T("%d suspects left. %d of your %d addons are off for this round."), s.suspects, s.off, s.total))
        end
        ui.text(T("Start the game and try what was broken. Then close the game and answer."))
        ui.spacing()
        ui.text_colored("blue", T("Is it still broken?"))
        ui.begin_disabled(busy ~= nil)
        if ui.button(T("Yes"), 110) then change({ "search-answer", "yes" }) end
        ui.same_line()
        if ui.button(T("No"), 110) then change({ "search-answer", "no" }) end
        ui.same_line()
        if ui.button(T("Stop and put my addons back")) then change({ "search-stop" }) end
        ui.end_disabled()
    end
    ui.pop_wrap()
end

-- ------------------------------------------------------------------ popups

local function some(list)
    for i = 1, math.min(#list, 8) do
        ui.text_disabled("    " .. title_of(list[i]))
    end
    if #list > 8 then ui.text_disabled("    " .. string.format(T("... and %d more"), #list - 8)) end
end

local POPUPS = {
    all_off = { N_("Turn all addons off?"), function()
        ui.text(T("Every addon will be off. A preset or a backup brings them back."))
        if ui.button(T("Turn all off")) then change({ "all-off" }) return true end
    end },
    apply = { N_("Apply this preset?"), function()
        ui.text(subject.name)
        ui.text(string.format(T("Turned on: %d"), #plan.on))
        some(plan.on)
        ui.text(string.format(T("Turned off: %d"), #plan.off))
        some(plan.off)
        if #plan.missing > 0 then
            ui.text_colored("yellow", string.format(T("In the preset but not installed: %d"), #plan.missing))
            some(plan.missing)
        end
        if #plan.newer > 0 then
            ui.text(string.format(T("Newer than the preset, left as they are: %d"), #plan.newer))
            some(plan.newer)
        end
        ui.begin_disabled(busy ~= nil or #plan.on + #plan.off == 0)
        local yes = ui.button(T("Apply"))
        ui.end_disabled()
        if yes then change({ "preset-apply", tostring(subject.id), plan.hash }) return true end
    end },
    rename = { N_("Rename preset"), function()
        subject.text = ui.input_text("##new", subject.text, T("Name"), 60)
        ui.begin_disabled(busy ~= nil or subject.text:match("^%s*$") ~= nil)
        local yes = ui.button(T("Rename"))
        ui.end_disabled()
        if yes then change({ "preset-rename", tostring(subject.id), hex(subject.text) }) return true end
    end },
    delete = { N_("Delete preset?"), function()
        ui.text(subject.name)
        if ui.button(T("Delete")) then change({ "preset-delete", tostring(subject.id) }) return true end
    end },
    restore = { N_("Restore this backup?"), function()
        ui.text(backup_text(subject.file))
        ui.text(T("addonlist.txt becomes what it was then. What it is now is backed up first."))
        if ui.button(T("Restore")) then change({ "backup-restore", subject.file }) return true end
    end },
}

local open_popup_name = nil

local function draw_popups()
    if popup then
        open_popup_name, popup = popup, nil
        ui.open_popup(T(POPUPS[open_popup_name][1]))
    end
    local p = open_popup_name and POPUPS[open_popup_name]
    if p and ui.begin_popup_modal(T(p[1])) then
        local done = p[2]()
        ui.same_line()
        if ui.button(T("Cancel")) or done then
            ui.close_popup()
            open_popup_name = nil
        end
        ui.end_popup()
    end
end

-- ------------------------------------------------------------------ the tab

local last_drawn = -1e9

function feature.draw()
    -- Read again when the tab is opened: the folder may have changed, or the game started
    if tracker.clock() - last_drawn > 2 and not busy then refresh() end
    last_drawn = tracker.clock()

    local view = math.min(math.max(math.tointeger(tracker.get("view", 1)) or 1, 1), #VIEWS)
    if ui.begin_table("views", #VIEWS) then
        for _ = 1, #VIEWS do ui.table_column("", 150) end
        ui.next_row()
        for i, name in ipairs(VIEWS) do
            ui.next_column()
            if ui.selectable(T(name) .. "##view" .. i, i == view) then tracker.set("view", i) end
        end
        ui.end_table()
    end
    ui.separator()

    ui.push_wrap()
    if data.search and view ~= 4 then
        ui.text_colored("yellow", T("A search for a broken addon is under way: your addons are not as you set them."))
        ui.begin_disabled(busy ~= nil)
        if ui.button(T("Put my addons back")) then change({ "search-stop" }) end
        ui.end_disabled()
    end
    if data.running then
        ui.text_colored("yellow", T("The game is running: close it to change which addons are on."))
    end
    if problem then
        ui.text_colored("red", T(ERRORS[problem] or (problem == "failed" and N_("The addons program failed.") or problem)))
    end
    if data.list_state == "bad" or data.list_state == "bad_list" then
        ui.text_colored("red", T(ERRORS.bad_list))
    end
    if busy == "list" or busy == "conflicts" then
        ui.text_disabled(string.format(T("Reading addons... %d / %d"), progress, total))
    end
    ui.pop_wrap()

    if view == 1 then draw_list()
    elseif view == 2 then draw_conflicts()
    elseif view == 3 then draw_presets()
    else draw_search() end
    draw_popups()
end

return feature
