-- Login: the client's login screen in this UI's look (hs.LoginScreen, app/lua_ui_pregame.cpp; a Hailstone screen, not
-- the original's). Built so a player does one thing at a time:
--   the top bar     Hailstone, the server played on (a list of the saved ones, Add a server, Manage servers), then
--                   Box set, Add-ons (with what waits there), Settings, this build (the updater's word on it, What's
--                   new) and Quit
--   the cards       the sign-in card (Setup, Characters or Account) in the middle of the screen, and a panel (Servers,
--                   Settings, Box set or Add-ons) beside it when one is open; a screen too narrow for both shows the
--                   panel in the card's place:
--                     Setup         the first start (view.firstStart: no login has gone through yet): the game
--                                   files, the server (the one eqhost.txt named, when it did) and the account, a
--                                   step each
--                     Characters    the characters seen on the server's accounts, the one played last picked; Play
--                                   logs in, picks its world and enters it (a password typed under the list when its
--                                   account has none saved)
--                     Account       username and password, the saved accounts as buttons above them, Remember me
--                                   (then Save my password), Log in
--                     Servers       the saved servers, each one's name, address, interface and files; Save, Delete
--                     Settings      the music, the interface, the game files, the texture pack
--                     Box set       the accounts that log in together, each in a window of its own, and what each
--                                   plays
--                     Add-ons       the store and the add-ons installed (docs/addons.md)
--                     What's new    this release's notes (from this build's popup)
-- An error says what to do about it beside it: a server that does not answer offers its settings, a refused password
-- the field again (status.kind). Everything the client's own screen (ui/dev_screens.cpp login_screen) offers is here.
local API = hs.UI
local P = dofile("lib/pregame.lua")
local T = P.T
local C = T.color

local ENTER = ui.InputTextFlags.EnterReturnsTrue

local st = {
  frame = -10,        -- the frame the screen was last drawn (a gap: it appears again)
  mode = nil,         -- the sign-in card: "characters" or "account" (nil: picked as the screen appears)
  panel = nil,        -- nil (the sign-in card), "servers", "settings" or "boxset"
  setup = nil,        -- the first start's steps: { step = 1..3 }, nil when not setting up
  focusPass = false,  -- the password field takes the keyboard next frame
  focusUser = false,  -- the username field does
  tested = nil,       -- test.login as last applied
  notesTested = false,-- test.whatsnew applied
  packAtStart = nil,  -- the texture pack as the screen first showed it (a change is read at the next start)
}
local port = { active = false, text = "" } -- the Port field's own text while it is typed in (it may be empty then)
local forgetName = nil  -- the account the Forget question is about
local removeName = nil  -- the add-on the Remove question is about
local removeAsk = false -- a row's Remove was pressed: the question opens at the window's level
local addonTab = nil    -- the add-ons card's tab to select next frame ("store" or "mine"), nil: as it is
local testedTab = nil   -- test.addontab as last applied
local held = nil        -- the view drawn last frame: hs.LoginScreen gives true while it still holds (its revision)

-- (built once: tables and long texts made each frame are garbage the collector works through)
local CLOSE, DONE, LOOK, FORGET = { "Close" }, { "Done" }, { "Look" }, { "Forget" }
local NO_KEYRING_NOTE = "No system keyring was found (libsecret, the Credential Manager or the Keychain), so "
  .. "passwords are not saved."
local KEYRING_TIP = "Kept in your system's keyring once the server accepts it, never in Hailstone's folder. "
  .. "The box set needs it."
local PLUGIN_WARNING = "A plugin is a program: these permissions limit what it does through Hailstone, not what it "
  .. "can do on your computer. Install only plugins you trust."
local TOOL_WARNING = "A tool is a program of its own: it runs on your computer with your rights, outside Hailstone, "
  .. "which starts it when you ask. Install only tools you trust."
local UPSCALER_WARNING = "An upscaler runs inside Hailstone with your rights: it sees only the frames it upscales "
  .. "through Hailstone, but it is a program and can do anything on your computer. Install only upscalers you trust. "
  .. "Pick it under Options, Graphics, Upscaler; it starts the next time the game does."
local UI_TIP = "The look and layout of the game's windows on this server, kept with it. The screen changes to it now."
local DELETE_NOTE = "Its folder (the server's files, maps and the characters' files) moves to servers/.deleted/, from "
  .. "where it can be brought back by hand."
local ADDRESS_HINT = "login.example.com:5999"

local function packName(view, id)
  for _, p in ipairs(view.uiPacks) do
    if p.id == id then return p.name end
  end
  return id
end

local function serverName(view)
  if view.transient then return "Test login" end
  local sv = view.servers[view.selected]
  return sv and sv.name or "New server"
end

-- servers/<id>/assets of the server's files folder (the whole path is the tooltip).
local function shortPath(path)
  return path:match("([^/\\]+[/\\][^/\\]+[/\\][^/\\]+)[/\\]?$") or path
end

local function wrapped(text, col)
  ui.PushTextWrapPos(0)
  if col then ui.TextColored(col[1], col[2], col[3], 1, text) else ui.TextWrapped(text) end
  ui.PopTextWrapPos()
end

-- A text field showing the view's `key`; an edit goes to the client at once. Returns whether Enter was pressed.
local function field(view, id, key, hint, flags)
  local text, enter = ui.InputTextWithHint(id, hint, view[key], 256, (flags or 0) | ENTER)
  if text ~= view[key] then
    API.pregame.LoginSet(key, text)
    view[key] = text
    held = nil -- (written here: the next frame reads the client's view whole again)
  end
  return enter
end

-- The Port field: its own text while typed in, so it can be cleared to type another number.
local function portField(view)
  local shown = port.active and port.text or tostring(view.port)
  local text, enter = ui.InputTextWithHint("##port", "Port", shown, 5, ui.InputTextFlags.CharsDecimal | ENTER)
  port.active, port.text = ui.IsItemActive(), text
  local n = tonumber(text)
  if n and n ~= view.port then API.pregame.LoginSet("port", math.floor(n)) end
  return enter
end

-- The address and the port on one line ("host:port" typed in the address fills both: hs.LoginSet "host"). A name
-- that is only the address follows it (emptied: the address shows and is saved in its place).
local function addressFields(view, s)
  local follow, before = view.name ~= "" and view.name == view.host, view.host
  ui.SetNextItemWidth(ui.GetContentRegionAvail() - 78 * s)
  local enter = field(view, "##host", "host", ADDRESS_HINT)
  if follow and view.host ~= before then
    API.pregame.LoginSet("name", "")
    view.name = ""
  end
  P.Tip("The login server's address, as the server's website gives it. A port after a colon goes in Port.")
  ui.SameLine()
  ui.SetNextItemWidth(70 * s)
  return portField(view) or enter
end

-- A muted label level with the text of the field beside it (ImGui's AlignTextToFramePadding is not bound: the
-- card's frame padding is 5 * s).
local function label(text, s)
  local x, y = ui.GetCursorPos()
  ui.SetCursorPos(x, y + 5 * s)
  P.Muted(text)
end

-- A two-column row: a muted label, then the control (the rest of the width).
local function detail(text, s, draw)
  ui.TableNextRow()
  ui.TableNextColumn()
  label(text, s)
  ui.TableNextColumn()
  ui.SetNextItemWidth(-1)
  return draw()
end

local function beginDetails(id, s, labelW)
  if not ui.BeginTable(id, 2, ui.TableFlags.SizingFixedFit) then return false end
  ui.TableSetupColumn("label", ui.TableColumnFlags.WidthFixed, (labelW or 84) * s)
  ui.TableSetupColumn("value", ui.TableColumnFlags.WidthStretch, 0)
  return true
end

-- Whether the box set can show: a saved server with saved accounts.
local function canBox(view)
  return not view.transient and view.selected > 0 and #view.accounts > 0
end

local function openServers()
  st.panel = "servers"
  API.pregame.LoginSet("addonsOpen", false)
end

-- ---------------------------------------------------------------- the status line
-- The status, and the fix for an error beside it (status.kind): the server's settings when no server answered, the
-- password field again when the server refused it.
local function statusLine(view, s)
  P.Status(view.status, view.busy, s)
  local status = view.status
  if not status.error or view.busy then return end
  if status.kind == "connect" and not view.transient then
    if ui.Button(st.setup and "Check the address" or "Check the server's address") then
      if st.setup then st.setup.step = 2 else openServers() end
    end
    P.Tip("No login server answered at " .. view.host .. ":" .. view.port)
  elseif status.kind == "account" then
    if ui.Button("Type the password again") then
      if not st.setup then st.mode = "account" end
      API.pregame.LoginSet("password", "")
      st.focusPass = true
    end
  end
end

local function sessionButton(view, bh)
  if view.sessionTicketAvailable and not view.busy then
    if ui.Button("Sign in with session", -1, bh) then API.pregame.LoginDo("resume_token") end
    P.Tip("Use the session your launcher started, without a password")
  end
end

-- ---------------------------------------------------------------- the account form
-- The saved accounts as a row of buttons (the picked one in the accent colour); many of them: a list.
local function savedAccounts(view, s)
  if view.transient or #view.accounts == 0 then return end
  P.Muted("Saved accounts")
  if #view.accounts > 6 then
    ui.SetNextItemWidth(-1)
    if ui.BeginCombo("##accounts", view.username ~= "" and view.username or "Pick an account") then
      for _, a in ipairs(view.accounts) do
        ui.PushID(a.username)
        if ui.Selectable(a.username, a.username == view.username) then API.pregame.LoginDo("account", a.username) end
        P.Tip(a.passwordSaved and "Password saved" or "No password saved")
        ui.PopID()
      end
      ui.EndCombo()
    end
    return
  end
  local avail = ui.GetContentRegionAvail()
  local used = 0
  for i, a in ipairs(view.accounts) do
    local w = ui.CalcTextSize(a.username) + 16 * s
    if i > 1 and used + 8 * s + w <= avail then
      ui.SameLine(0, 8 * s)
      used = used + 8 * s + w
    else
      used = w
    end
    ui.PushID(a.username)
    local clicked
    if a.username == view.username then clicked = P.Primary(a.username, 0, 0, true)
    else clicked = ui.Button(a.username) end
    if clicked then
      API.pregame.LoginDo("account", a.username)
      st.focusPass = not a.passwordSaved
    end
    P.Tip(a.passwordSaved and "Password saved: one click and Log in" or "No password saved")
    ui.PopID()
  end
  ui.Dummy(0, 2 * s)
end

-- Remember me (the username in the server's accounts), then Save my password once it is ticked and there is a
-- keyring: ticking Remember me ticks both.
local function rememberRow(view, s)
  if view.transient then return end
  local v, changed = ui.Checkbox("Remember me", view.remember)
  if changed then
    if v then
      API.pregame.LoginSet("remember", true)
      if view.canSavePasswords then API.pregame.LoginSet("savePassword", true) end
    else
      API.pregame.LoginSet("savePassword", false)
      API.pregame.LoginSet("remember", false)
    end
  end
  P.Tip("Keep this account in the server's list, one click away next time.")
  if not view.canSavePasswords then
    wrapped(NO_KEYRING_NOTE, C.faint)
  elseif view.remember then
    ui.SameLine(0, 16 * s)
    local sv, ch = ui.Checkbox("Save my password", view.savePassword)
    if ch then API.pregame.LoginSet("savePassword", sv) end
    P.Tip(KEYRING_TIP)
  end
end

-- Username and password. Returns whether Enter was pressed in one of them.
local function credentials(view, appearing)
  local submit = false
  if (appearing and view.username == "") or st.focusUser then
    ui.SetKeyboardFocusHere()
    st.focusUser = false
  end
  ui.SetNextItemWidth(-1)
  submit = field(view, "##user", "username", "Username") or submit
  -- a saved account typed in full counts as picked (its saved password comes with it)
  if ui.IsItemDeactivatedAfterEdit() and view.password == "" and view.username ~= "" then
    API.pregame.LoginDo("account", view.username)
  end
  if (appearing and view.username ~= "" and view.password == "") or st.focusPass then
    ui.SetKeyboardFocusHere()
    st.focusPass = false
  end
  ui.SetNextItemWidth(-1)
  submit = field(view, "##pass", "password", "Password", ui.InputTextFlags.Password) or submit
  return submit
end

-- ---------------------------------------------------------------- the characters
-- "Level 50 CLR  ·  World"
local function characterLine(c)
  local who = c.level > 0 and string.format("Level %d %s", c.level, c.classes) or c.classes
  if c.world ~= "" then who = who .. "  \194\183  " .. c.world end
  return who
end

local function characterList(view, s)
  local _, lh = ui.CalcTextSize("Ag")
  local rowH = lh * 2 + 14 * s
  local shown = math.min(#view.characters, 6)
  ui.PushStyleVar(ui.StyleVar.ItemSpacing, 8 * s, 4 * s)
  ui.BeginChild("##quick", 0, shown * (rowH + 4 * s), false)
  for i, c in ipairs(view.characters) do
    ui.PushID(i)
    local clicked, double, x0, y0, x1 = P.Row("##row", view.quick == i, rowH, s)
    if clicked and view.quick ~= i then
      API.pregame.LoginSet("quick", i)
      -- its account in the fields: the password typed under the list is for it
      if c.account ~= view.username then API.pregame.LoginDo("account", c.account) end
      st.focusPass = not c.passwordSaved
    end
    if double and c.passwordSaved then API.pregame.LoginDo("play", i) end
    if ui.IsItemHovered() then
      ui.SetTooltip(string.format("%s on %s\nAccount %s%s", c.name, c.world, c.account,
        c.passwordSaved and "\nDouble-click to play" or "\nNo saved password: type it below, then Play."))
    end
    local tx = x0 + 14 * s
    T.Text(tx, y0 + 6 * s, c.name, C.text)
    T.Text(tx, y0 + 7 * s + lh, characterLine(c), C.muted, T.font.small)
    local right = x1 - 10 * s
    local pill = not c.passwordSaved and "needs password" or c.last and "last played" or nil
    if pill then
      ui.PushFont(T.font.tiny)
      local pw = ui.CalcTextSize(pill) + 12 * s
      ui.PopFont()
      P.Pill(right - pw, y0 + 7 * s, pill, c.passwordSaved and C.accent or C.gold, s)
    end
    T.Text(right, y0 + 7 * s + lh, c.account, C.faint, T.font.small, "right")
    ui.PopID()
  end
  ui.EndChild()
  ui.PopStyleVar()
end

local function charactersCard(view, s, bh)
  P.Title("Welcome back", serverName(view), s)
  ui.BeginDisabled(view.busy)
  characterList(view, s)
  local q = view.characters[view.quick]
  local submit = false
  if q and not q.passwordSaved then
    ui.Dummy(0, 2 * s)
    P.Muted("Password for " .. q.account)
    if st.focusPass then
      ui.SetKeyboardFocusHere()
      st.focusPass = false
    end
    ui.SetNextItemWidth(-1)
    submit = field(view, "##pass", "password", "Password", ui.InputTextFlags.Password)
  end
  ui.Dummy(0, 4 * s)
  local canPlay = q ~= nil and not view.busy and (q.passwordSaved or view.password ~= "")
  if P.Primary(q and ("Play " .. q.name) or "Pick a character", -1, bh * 1.2, canPlay) then submit = true end
  -- Enter plays the picked character (the arrows pick another) while nothing is typed in
  local io = ui.GetIO()
  if not io.typing and ui.IsWindowFocused() then
    if ui.IsKeyPressed(ui.Key.Enter) then submit = true end
    local n = #view.characters
    if n > 0 and ui.IsKeyPressed(ui.Key.DownArrow) then API.pregame.LoginSet("quick", view.quick % n + 1) end
    if n > 0 and ui.IsKeyPressed(ui.Key.UpArrow) then API.pregame.LoginSet("quick", (view.quick - 2) % n + 1) end
  end
  if submit and canPlay then API.pregame.LoginDo("play") end
  ui.EndDisabled()
  statusLine(view, s)
  sessionButton(view, bh)
  ui.Dummy(0, 2 * s)
  ui.BeginDisabled(view.busy)
  if P.Link("Log in with another account") then
    st.mode = "account"
    st.focusUser = true
  end
  P.Tip("Type a username and password, then pick the world and the character")
  ui.EndDisabled()
end

local function accountCard(view, s, bh, appearing)
  P.Title("Log in", serverName(view), s)
  local submit = false
  ui.BeginDisabled(view.busy)
  if view.transient then
    P.Muted("Server")
    submit = addressFields(view, s) or submit
    ui.Dummy(0, 2 * s)
  end
  savedAccounts(view, s)
  submit = credentials(view, appearing) or submit
  rememberRow(view, s)
  ui.Dummy(0, 4 * s)
  if P.Primary("Log in", -1, bh * 1.2, view.ready) then submit = true end
  if submit and view.ready then API.pregame.LoginDo("login") end
  ui.EndDisabled()
  statusLine(view, s)
  sessionButton(view, bh)
  if #view.characters > 0 then
    ui.Dummy(0, 2 * s)
    ui.BeginDisabled(view.busy)
    if P.Link("Back to your characters") then st.mode = "characters" end
    ui.EndDisabled()
  end
end

-- ---------------------------------------------------------------- the first start
local STEPS = { "Game files", "Server", "Account" }

-- "1 Game files   2 Server   3 Account": the steps done in green, this one in the accent colour.
local function stepper(step, s)
  for i, name in ipairs(STEPS) do
    if i > 1 then ui.SameLine(0, 18 * s) end
    local col = i < step and C.good or i == step and C.accent or C.faint
    ui.TextColored(col[1], col[2], col[3], 1, string.format("%d  %s", i, name))
  end
  ui.Dummy(0, 4 * s)
end

local function gameFolderPicker(view)
  local current = view.gameFolders[1]
  if not current then
    wrapped("No game files are picked yet.", C.danger)
  else
    ui.TextColored(C.text[1], C.text[2], C.text[3], 1, current.label)
    ui.PushTextWrapPos(0)
    P.Faint(current.path)
    ui.PopTextWrapPos()
  end
  if view.gameFolderFixed then
    P.Faint("Set by --game-dir or EQ_GAME_DIR.")
    return
  end
  if #view.gameFolders > 1 then
    ui.SetNextItemWidth(-1)
    if ui.BeginCombo("##recentgame", "Use one used before") then
      for i, f in ipairs(view.gameFolders) do
        if i > 1 then
          ui.PushID(i)
          ui.BeginDisabled(not f.usable)
          if ui.Selectable(f.label .. "  \194\183  " .. f.path, false) then API.pregame.LoginDo("gameFolder", i) end
          ui.EndDisabled()
          if not f.usable then P.Tip("Not usable now: it is gone or changed since") end
          ui.PopID()
        end
      end
      ui.EndCombo()
    end
  end
  if ui.Button("Use another folder...") then API.pregame.LoginDo("browse") end
end

local function setupCard(view, s, bh, appearing)
  local step = st.setup.step
  P.Title("Welcome to Hailstone", "Three steps and you are in", s)
  stepper(step, s)
  ui.BeginDisabled(view.busy)
  if step == 1 then
    P.Heading("Your game files")
    wrapped("Hailstone plays with your own EverQuest files, RoF2 or live. It never changes anything in that folder.")
    ui.Dummy(0, 2 * s)
    gameFolderPicker(view)
    ui.Dummy(0, 6 * s)
    if P.Primary("Next", -1, bh, view.gameFolders[1] ~= nil) then st.setup.step = 2 end
  elseif step == 2 then
    P.Heading("Your server")
    wrapped(view.host ~= "" and ("This server is filled in already. Keep it, or type the login address your server "
      .. "gives on its website, such as " .. ADDRESS_HINT .. ".")
      or ("Type the login address your server gives on its website, such as " .. ADDRESS_HINT .. "."))
    ui.Dummy(0, 2 * s)
    local next = false
    if beginDetails("##setupserver", s, 70) then
      detail("Address", s, function() next = addressFields(view, s) or next end)
      detail("Name", s, function()
        field(view, "##name", "name", view.host ~= "" and view.host or "Optional: how the list shows it")
      end)
      ui.EndTable()
    end
    ui.Dummy(0, 6 * s)
    if ui.Button("Back", 90 * s, bh) then st.setup.step = 1 end
    ui.SameLine()
    if P.Primary("Next", -1, bh, view.host ~= "") then next = true end
    if next and view.host ~= "" then
      API.pregame.LoginDo("save") -- (a folder for its own files is made with it)
      st.setup.step = 3
      st.focusUser = true
    end
  else
    P.Heading("Your account")
    wrapped("The username and password you made for " .. serverName(view) .. ".")
    ui.Dummy(0, 2 * s)
    local submit = credentials(view, appearing)
    rememberRow(view, s)
    ui.Dummy(0, 6 * s)
    if ui.Button("Back", 90 * s, bh * 1.2) then st.setup.step = 2 end
    ui.SameLine()
    if P.Primary("Log in", -1, bh * 1.2, view.ready) then submit = true end
    if submit and view.ready then API.pregame.LoginDo("login") end
  end
  ui.EndDisabled()
  statusLine(view, s)
  ui.Dummy(0, 2 * s)
  ui.BeginDisabled(view.busy)
  if P.Link("Skip setup") then
    st.setup = nil
    st.mode = "account"
  end
  P.Tip("Go to the usual login screen; Settings and the server list have everything set up here")
  ui.EndDisabled()
end

-- ---------------------------------------------------------------- servers
-- The UI pack the server is played with (hs.LoginSet "ui"): the screen changes to it at once, and a saved server
-- keeps it at once.
local function interfaceCombo(view)
  if ui.BeginCombo("##ui", packName(view, view.ui)) then
    for _, p in ipairs(view.uiPacks) do
      ui.PushID(p.id)
      local available = p.available ~= false
      ui.BeginDisabled(not available)
      if ui.Selectable(p.name, p.id == view.ui) and available and p.id ~= view.ui then API.pregame.LoginSet("ui", p.id) end
      ui.EndDisabled()
      P.Tip((p.description or "") .. "\nMade for: " .. p.input
        .. (available and "" or "\nUnavailable: " .. (p.reason or "")))
      ui.PopID()
    end
    ui.EndCombo()
  end
  P.Tip(UI_TIP)
end

local function serverDetails(view, s)
  local picked = view.selected > 0
  local sv = view.servers[view.selected]
  local changed = not picked or sv.name ~= view.name or sv.host ~= view.host or sv.port ~= view.port
  P.Heading(picked and view.name ~= "" and view.name or picked and view.host or "New server")
  if beginDetails("##server", s, 74) then
    detail("Name", s, function() field(view, "##name", "name", view.host ~= "" and view.host or "Server name") end)
    detail("Address", s, function() addressFields(view, s) end)
    detail("Interface", s, function() interfaceCombo(view) end)
    detail("Files", s, function()
      local x, y = ui.GetCursorPos()
      ui.SetCursorPos(x, y + 5 * s) -- (level with the label)
      if picked then
        ui.PushTextWrapPos(0)
        P.Faint(shortPath(view.assetsDir))
        ui.PopTextWrapPos()
        P.Tip(view.assetsDir .. "\nThe server's own client files, found before the game files.")
        if ui.SmallButton("Open folder") then API.pregame.LoginDo("openAssets") end
      else
        wrapped("A folder for the server's own files is made when it is saved.", C.faint)
      end
    end)
    ui.EndTable()
  end
  ui.Dummy(0, 2 * s)
  local label = picked and "Save changes" or "Save server"
  if P.Primary(label, 0, 0, view.host ~= "" and changed) then API.pregame.LoginDo("save") end
  if picked then
    ui.SameLine()
    if P.Danger("Delete server", 0, 0, true) then ui.OpenPopup("##deleteserver") end
    if changed then
      ui.SameLine()
      local x, y = ui.GetCursorPos()
      ui.SetCursorPos(x, y + 5 * s)
      P.Faint("Not saved yet")
    end
  end
  if P.Confirm("##deleteserver", string.format("Delete \"%s\"?", serverName(view)), DELETE_NOTE, "Delete", s) then
    API.pregame.LoginDo("delete")
  end
end

local function serversCard(view, s, bh)
  P.Title("Servers", "The servers you play on", s)
  ui.BeginDisabled(view.busy)
  if ui.BeginTable("##serverslayout", 2, ui.TableFlags.SizingFixedFit) then
    ui.TableSetupColumn("list", ui.TableColumnFlags.WidthFixed, 170 * s)
    ui.TableSetupColumn("details", ui.TableColumnFlags.WidthStretch, 0)
    ui.TableNextRow()
    ui.TableNextColumn()
    for i, sv in ipairs(view.servers) do
      ui.PushID(i)
      if ui.Selectable(sv.name, i == view.selected) and i ~= view.selected then API.pregame.LoginDo("select", i) end
      P.Tip(sv.host .. ":" .. sv.port)
      ui.PopID()
    end
    if #view.servers > 0 then ui.Separator() end
    if ui.Selectable("+ Add a server", view.selected <= 0) and view.selected > 0 then API.pregame.LoginDo("new") end
    ui.TableNextColumn()
    serverDetails(view, s)
    ui.EndTable()
  end
  ui.EndDisabled()
  P.Status(view.status, view.busy, s)
  P.AlignRight(P.ButtonsWidth(DONE, s))
  if ui.Button("Done") then st.panel = nil end
end

-- ---------------------------------------------------------------- settings
-- The texture pack (hs.Option "texture_pack", display.texture_folder; the Options window's Textures row too): Off,
-- then each folder of Hailstone's textures/, such as a pack Hailstone Texture Studio built. Read at the next start:
-- textures already loaded stay as they are.
local function texturePack(s)
  local pack = API.settings.Option("texture_pack")
  if pack == nil then return end
  st.packAtStart = st.packAtStart or pack
  detail("Textures", s, function()
    local choices = API.settings.OptionChoices("texture_pack")
    if ui.BeginCombo("##texture_pack", choices[pack + 1] or "A folder of its own") then
      for i, name in ipairs(choices) do
        if ui.Selectable(name, i == pack + 1) and i ~= pack + 1 then API.settings.SetOption("texture_pack", i - 1) end
      end
      ui.EndCombo()
    end
    P.Tip("Replacement textures from a folder of Hailstone's textures folder, such as a pack Texture Studio built. "
      .. "Off: the game's own.")
    if pack ~= st.packAtStart then P.Faint("Used from the next start") end
  end)
end

local function settingsCard(view, s, bh)
  P.Title("Settings", "This computer's, for every server", s)
  ui.BeginDisabled(view.busy)
  if beginDetails("##settings", s, 84) then
    detail("Music", s, function()
      local v, changed = ui.Checkbox("##music", view.music)
      if changed then API.pregame.LoginSet("music", v) end
      ui.SameLine()
      P.Faint("On the login, server and character screens")
    end)
    if not view.transient then
      detail("Interface", s, function()
        interfaceCombo(view)
        P.Faint("Kept with " .. serverName(view))
      end)
    end
    if view.gameFolders[1] then
      detail("Game files", s, function()
        local current = view.gameFolders[1]
        if view.gameFolderFixed then
          label(current.label, s)
          P.Tip(current.path .. "\nSet by --game-dir or EQ_GAME_DIR.")
          return
        end
        if ui.BeginCombo("##gamefiles", current.label) then
          for i, f in ipairs(view.gameFolders) do
            ui.PushID(i)
            ui.BeginDisabled(not f.usable)
            if ui.Selectable(f.label, i == 1) and i ~= 1 then API.pregame.LoginDo("gameFolder", i) end
            ui.EndDisabled()
            P.Tip(f.path .. (f.usable and "" or "\nNot usable now: see Browse."))
            ui.PopID()
          end
          ui.Separator()
          if ui.Selectable("Browse...") then API.pregame.LoginDo("browse") end
          ui.EndCombo()
        end
        P.Tip("The EverQuest files to play with, RoF2 or live: " .. current.path .. "\nA server's own files go over them.")
      end)
    end
    texturePack(s)
    if view.triunePatcher and view.triunePatcher.enabled then
      detail("Triune Patcher", s, function()
        if ui.Button("Project Triune Patcher...") then st.panel = "triunepatcher" end
        P.Faint(view.triunePatcher.channel == "test" and "Test channel" or "Live channel")
      end)
    end
    ui.EndTable()
  end
  ui.EndDisabled()
  P.Status(view.status, view.busy, s)
  P.AlignRight(P.ButtonsWidth(DONE, s))
  if ui.Button("Done") then st.panel = nil end
end

-- ---------------------------------------------------------------- the box set
-- The server's box sets (view.boxSets, core/box_sets.h): named lists of characters that log in together, each in a
-- Hailstone window of its own. Tabs: Characters (the set's entries: who plays what, tags, a selection to act on),
-- Options (how the windows start), Copy settings (one character's to many) and, while a set plays from here,
-- Launch (hs.BoxLaunch). Every edit is saved at once (hs.LoginDo "box...").
local BL = dofile("lib/boxlaunch.lua")

local function characterLabel(c)
  local who = c.level > 0 and string.format("  \194\183  %d %s", c.level, c.classes) or ""
  return c.name .. who .. "  \194\183  " .. c.world
end
local box = {
  tab = nil,        -- the tab to select next frame
  filter = "",      -- the Characters tab's search
  tag = "",         -- its tag filter ("" all)
  sel = {},         -- selected entries, by account (lower case)
  newTag = "",      -- the tag the selection gets
  rename = nil,     -- the set's name while it is renamed
  newName = "",     -- a new set's name
  copyFrom = nil,   -- the account whose character's settings are copied
  copyParts = 63,   -- core/character_copy.h CopyPart bits
  copyTo = "all",   -- "all", "tag" or "selected"
  copyTag = "",
  password = "",    -- the password saved for the accounts without one
  launchSeen = nil, -- the launch the Launch tab last opened for
}
local COPY_PARTS = {
  { 1, "Window layout", "The windows' places and sizes, the chat windows, the UI's per-character settings" },
  { 2, "Hot buttons and socials", "The hot bars, socials, abilities, saved hotbar sets and blocked buffs" },
  { 4, "Chat", "Chat filters and colours" },
  { 8, "Game options", "The Options window's game settings" },
  { 16, "Client settings and keys", "Graphics, sound, mouse and key bindings kept for the character" },
  { 32, "Lua scripts' autorun", "Which Lua scripts start by themselves for the character (the Scripts window's Autorun); the scripts and their own settings are shared already" },
}
local BG_FPS = { { 0, "Each window's own setting" }, { 30, "30 frames a second" }, { 10, "10 frames a second" },
  { 5, "5 frames a second" }, { -1, "Nothing (only the focused window draws)" } }

local function lower(s) return (s or ""):lower() end

local function accountOf(view, name)
  for _, a in ipairs(view.accounts) do if lower(a.username) == lower(name) then return a end end
end

local function entryLabel(e)
  if e.character ~= "" then return e.character end
  return e.world ~= "" and ("Character select on " .. e.world) or "Character select"
end

-- What an entry plays: its account's characters, or character select on a world.
local function playsPicker(view, i, e, width)
  local a = accountOf(view, e.username)
  ui.SetNextItemWidth(width)
  if ui.BeginCombo("##plays", entryLabel(e), ui.ComboFlags.HeightLarge) then
    for j, c in ipairs(a and a.characters or {}) do
      ui.PushID(j)
      if ui.Selectable(characterLabel(c), c.name == e.character and c.world == e.world) then
        API.pregame.LoginDo("boxEntrySet", i, "world", c.world)
        API.pregame.LoginDo("boxEntrySet", i, "character", c.name)
      end
      ui.PopID()
    end
    if a and #a.characters > 0 then ui.Separator() end
    ui.TextDisabled("Pick at character select:")
    if ui.Selectable("  on the world played last", e.character == "" and e.world == "") then
      API.pregame.LoginDo("boxEntrySet", i, "world", "")
    end
    for _, w in ipairs(view.worlds) do
      ui.PushID(w)
      if ui.Selectable("  on " .. w, e.character == "" and e.world == w) then
        API.pregame.LoginDo("boxEntrySet", i, "world", w)
      end
      ui.PopID()
    end
    ui.EndCombo()
  end
end

local function selectedList(set)
  local out = {}
  for i, e in ipairs(set.entries) do if box.sel[lower(e.username)] then out[#out + 1] = i end end
  return out
end

local function matches(e)
  if box.tag ~= "" and e.tag ~= box.tag then return false end
  if box.filter == "" then return true end
  local f = lower(box.filter)
  return lower(e.character):find(f, 1, true) or lower(e.username):find(f, 1, true) or lower(e.tag):find(f, 1, true)
end

local function tagsOf(set)
  local seen, out = {}, {}
  for _, e in ipairs(set.entries) do
    if e.tag ~= "" and not seen[e.tag] then
      seen[e.tag] = true
      out[#out + 1] = e.tag
    end
  end
  table.sort(out)
  return out
end

-- The set picker and what is done to a set (new, rename, duplicate, export, import, delete).
local function boxSetHeader(view, set, s)
  ui.SetNextItemWidth(260 * s)
  if ui.BeginCombo("##boxsets", set and set.name or "No set yet", ui.ComboFlags.HeightLarge) then
    for i, bs in ipairs(view.boxSets) do
      ui.PushID(i)
      local on = 0
      for _, e in ipairs(bs.entries) do if e.on then on = on + 1 end end
      if ui.Selectable(string.format("%s  (%d)", bs.name, on), i == view.boxSet) then
        API.pregame.LoginDo("boxSetPick", i)
        box.sel = {}
      end
      ui.PopID()
    end
    ui.EndCombo()
  end
  P.Tip("The set to play and edit")
  ui.SameLine()
  if ui.Button("New") then
    box.newName = ""
    ui.OpenPopup("##boxnew")
  end
  P.Tip("A new, empty set")
  ui.SameLine()
  ui.BeginDisabled(not set)
  if ui.Button("More...") then ui.OpenPopup("##boxmore") end
  ui.EndDisabled()
  P.Tip("Rename, copy, export or delete this set; import a set")
  if not set then
    ui.SameLine()
    if ui.Button("Import") then
      local text = ui.GetClipboardText() or ""
      if not API.pregame.LoginDo("boxImport", text) then box.importFailed = true end
    end
    P.Tip("Add a set copied from another computer (its export, on the clipboard)")
  end

  if ui.BeginPopup("##boxnew") then
    P.Muted("The new set's name")
    ui.SetNextItemWidth(240 * s)
    if ui.IsWindowAppearing() then ui.SetKeyboardFocusHere() end
    local text, enter = ui.InputTextWithHint("##newname", "Raid, Group A ...", box.newName, 64, ENTER)
    box.newName = text
    if (ui.Button("Make it") or enter) then
      API.pregame.LoginDo("boxSetNew", box.newName ~= "" and box.newName or "New set")
      box.sel = {}
      box.tab = "characters"
      ui.CloseCurrentPopup()
    end
    ui.EndPopup()
  end
  local deleteAsk = false
  if ui.BeginPopup("##boxmore") then
    if box.rename == nil and ui.IsWindowAppearing() then box.rename = set and set.name or "" end
    P.Muted("Name")
    ui.SetNextItemWidth(220 * s)
    local text, enter = ui.InputText("##rename", box.rename or "", 64, ENTER)
    box.rename = text
    ui.SameLine()
    if (ui.Button("Rename") or enter) and box.rename ~= "" then
      if API.pregame.LoginDo("boxSetRename", box.rename) then ui.CloseCurrentPopup() end
    end
    ui.Separator()
    if ui.Selectable("Make a copy of this set") then API.pregame.LoginDo("boxSetDuplicate") end
    if ui.Selectable("Export (copy it to the clipboard)") then ui.SetClipboardText(view.boxExport) end
    P.Tip("Its characters and options as text, to paste on another computer (no passwords)")
    if ui.Selectable("Import a set from the clipboard") then
      if not API.pregame.LoginDo("boxImport", ui.GetClipboardText() or "") then box.importFailed = true end
    end
    ui.Separator()
    if ui.Selectable("Delete this set...") then deleteAsk = true end
    ui.EndPopup()
  else
    box.rename = nil
  end
  if deleteAsk then ui.OpenPopup("##boxdelete") end
  if P.Confirm("##boxdelete", string.format("Delete the set %s?", set and set.name or ""),
      "Only the set: the accounts, characters and their settings stay.", "Delete", s) then
    API.pregame.LoginDo("boxSetDelete")
    box.sel = {}
  end
  if box.importFailed then
    box.importFailed = nil
    box.importNote = "The clipboard holds no box set (copy one with Export first)."
  end
end

-- The Characters tab: the set's entries, a search, tags, a selection, adding accounts.
local function boxCharacters(view, set, s, bh)
  -- adding: the saved accounts not in the set yet
  local missing = {}
  for _, a in ipairs(view.accounts) do
    local inSet = false
    for _, e in ipairs(set.entries) do if lower(e.username) == lower(a.username) then inSet = true end end
    if not inSet then missing[#missing + 1] = a end
  end
  ui.SetNextItemWidth(170 * s)
  ui.BeginDisabled(#missing == 0)
  if ui.BeginCombo("##boxadd", #missing == 0 and "Every account is in" or "Add an account", ui.ComboFlags.HeightLarge) then
    if ui.Selectable(string.format("Add all %d", #missing)) then
      for _, a in ipairs(missing) do API.pregame.LoginDo("boxEntryAdd", a.username) end
    end
    ui.Separator()
    for _, a in ipairs(missing) do
      ui.PushID(a.username)
      if ui.Selectable(a.username .. (a.character ~= "" and ("  \194\183  " .. a.character) or "")) then
        API.pregame.LoginDo("boxEntryAdd", a.username)
      end
      ui.PopID()
    end
    ui.EndCombo()
  end
  ui.EndDisabled()
  P.Tip("One account plays one character at a time, so a set holds each account once. An account is saved here "
    .. "once you log in with it with Remember me ticked.")
  ui.SameLine()
  ui.SetNextItemWidth(170 * s)
  box.filter = ui.InputTextWithHint("##boxfilter", "Search", box.filter, 64)
  local tags = tagsOf(set)
  if #tags > 0 then
    ui.SameLine()
    ui.SetNextItemWidth(130 * s)
    if ui.BeginCombo("##boxtag", box.tag == "" and "All tags" or box.tag) then
      if ui.Selectable("All tags", box.tag == "") then box.tag = "" end
      for _, t in ipairs(tags) do if ui.Selectable(t, box.tag == t) then box.tag = t end end
      ui.EndCombo()
    end
  end

  -- what the selection gets
  local sel = selectedList(set)
  if #sel > 0 then
    P.Muted(string.format("%d selected:", #sel))
    ui.SameLine()
    if ui.SmallButton("Play") then API.pregame.LoginDo("boxEntriesSet", sel, "on", true) end
    P.Tip("They log in when the set plays")
    ui.SameLine()
    if ui.SmallButton("Leave out") then API.pregame.LoginDo("boxEntriesSet", sel, "on", false) end
    P.Tip("They stay in the set but do not log in")
    ui.SameLine()
    if ui.SmallButton("Minimized") then API.pregame.LoginDo("boxEntriesSet", sel, "minimized", true) end
    ui.SameLine()
    if ui.SmallButton("Not minimized") then API.pregame.LoginDo("boxEntriesSet", sel, "minimized", false) end
    ui.SameLine()
    ui.SetNextItemWidth(90 * s)
    box.newTag = ui.InputTextWithHint("##newtag", "Tag", box.newTag, 32)
    ui.SameLine()
    if ui.SmallButton("Tag") then API.pregame.LoginDo("boxEntriesSet", sel, "tag", box.newTag) end
    P.Tip("Give them this tag (empty: none). Tags pick who settings are copied to, and filter the list.")
    ui.SameLine()
    if ui.SmallButton("Remove") then
      API.pregame.LoginDo("boxEntriesSet", sel, "remove")
      box.sel = {}
    end
    ui.SameLine()
    if ui.SmallButton("Clear") then box.sel = {} end
  end

  local _, lh = ui.CalcTextSize("Ag")
  local rowH = lh + 12 * s
  local height = math.min(#set.entries + 1, 12) * rowH + 6 * s
  local flags = ui.TableFlags.RowBg | ui.TableFlags.BordersInnerH | ui.TableFlags.SizingFixedFit | ui.TableFlags.ScrollY
  local menuAt, forget = nil, nil
  if #set.entries == 0 then
    ui.Dummy(0, 6 * s)
    wrapped("No characters yet: add the accounts that play together.", C.muted)
  elseif ui.BeginTable("##boxentries", 5, flags, 0, height) then
    ui.TableSetupScrollFreeze(0, 1)
    ui.TableSetupColumn("##sel", ui.TableColumnFlags.WidthFixed, 22 * s)
    ui.TableSetupColumn("Plays", ui.TableColumnFlags.WidthStretch)
    ui.TableSetupColumn("Account", ui.TableColumnFlags.WidthFixed, 120 * s)
    ui.TableSetupColumn("Tag", ui.TableColumnFlags.WidthFixed, 80 * s)
    ui.TableSetupColumn("##state", ui.TableColumnFlags.WidthFixed, 150 * s)
    ui.TableHeadersRow()
    local first = true -- the first entry that is on plays in this window (unless this window is the launcher)
    for i, e in ipairs(set.entries) do
      local plays = e.on and first and not set.launcher
      if e.on then first = false end
      if matches(e) then
        ui.PushID(i)
        ui.TableNextRow()
        ui.TableNextColumn()
        local key = lower(e.username)
        local v, changed = ui.Checkbox("##sel", box.sel[key] == true)
        if changed then box.sel[key] = v or nil end
        ui.TableNextColumn()
        local on, onChanged = ui.Checkbox("##on", e.on)
        if onChanged then API.pregame.LoginDo("boxEntrySet", i, "on", on) end
        P.Tip(e.on and "Logs in when the set plays" or "Left out: stays in the set, does not log in")
        ui.SameLine()
        playsPicker(view, i, e, -1)
        ui.TableNextColumn()
        ui.Text(e.username)
        if ui.BeginPopupContextItem("##row") then
          if ui.MenuItem("Move up", false, i > 1) then API.pregame.LoginDo("boxEntryMove", i, i - 1) end
          if ui.MenuItem("Move down", false, i < #set.entries) then API.pregame.LoginDo("boxEntryMove", i, i + 1) end
          if ui.MenuItem("Move to the top", false, i > 1) then API.pregame.LoginDo("boxEntryMove", i, 1) end
          if ui.MenuItem("Start minimized", e.minimized) then
            API.pregame.LoginDo("boxEntrySet", i, "minimized", not e.minimized)
          end
          ui.Separator()
          if ui.MenuItem("Take out of the set") then API.pregame.LoginDo("boxEntryRemove", i) end
          if ui.MenuItem("Forget the account...") then forget = e.username end
          ui.EndPopup()
        end
        P.Tip("Right click: move, minimized, take out, forget")
        ui.TableNextColumn()
        ui.SetNextItemWidth(-1)
        local tag, tagEnter = ui.InputTextWithHint("##tag", "", e.tag, 32, ENTER)
        if tagEnter or (ui.IsItemDeactivatedAfterEdit() and tag ~= e.tag) then
          API.pregame.LoginDo("boxEntrySet", i, "tag", tag)
        end
        ui.TableNextColumn()
        local pill, col
        if not e.saved then pill, col = "not a saved account", C.danger
        elseif not e.passwordSaved then pill, col = "no saved password", C.gold
        elseif e.online then pill, col = "playing now", C.good
        elseif plays then pill, col = "this window", C.accent
        elseif e.on and e.minimized then pill, col = "minimized", C.muted end
        if pill then
          local x, y = ui.GetCursorScreenPos()
          local pw, ph = P.Pill(x, y + 3 * s, pill, col, s)
          ui.Dummy(pw, ph)
        end
        ui.PopID()
      end
    end
    ui.EndTable()
  end
  if forget then
    forgetName = forget
    ui.OpenPopup("##forgetaccount")
  end
  if P.Confirm("##forgetaccount", string.format("Forget %s on this server?", forgetName or ""),
      "Its saved password leaves the system keyring, and it leaves every box set.", "Forget", s) and forgetName then
    API.pregame.LoginDo("forget", forgetName)
  end
end

-- The Options tab: how the set's windows start.
local function boxOptions(view, set, s)
  if beginDetails("##boxopts", s, 170) then
  detail("Space the logins", s, function()
    ui.SetNextItemWidth(-1)
    if ui.BeginCombo("##pacing", set.pacing == "ready" and "Wait until windows are ready" or "A fixed delay") then
      if ui.Selectable("Wait until windows are ready", set.pacing == "ready") then
        API.pregame.LoginDo("boxSetOption", "pacing", "ready")
      end
      P.Tip("The next window starts once fewer than the limit are logging in or loading. Best for big sets.")
      if ui.Selectable("A fixed delay", set.pacing == "delay") then API.pregame.LoginDo("boxSetOption", "pacing", "delay") end
      ui.EndCombo()
    end
  end)
  if set.pacing == "ready" then
    detail("Loading at once", s, function()
      ui.SetNextItemWidth(-1)
      local n, changed = ui.SliderInt("##maxloading", set.maxLoading, 1, 16)
      if changed then API.pregame.LoginDo("boxSetOption", "maxLoading", n) end
      P.Tip("How many windows may be logging in or loading a zone at the same time")
    end)
  end
  detail(set.pacing == "ready" and "Seconds apart at least" or "Seconds between windows", s, function()
    ui.SetNextItemWidth(-1)
    local n, changed = ui.SliderInt("##delay", set.delay, 0, 60)
    if changed then API.pregame.LoginDo("boxSetOption", "delay", n) end
  end)
  detail("This window", s, function()
    ui.SetNextItemWidth(-1)
    if ui.BeginCombo("##launcher", set.launcher and "Stays here and starts the others" or "Plays the first character") then
      if ui.Selectable("Plays the first character", not set.launcher) then
        API.pregame.LoginDo("boxSetOption", "launcher", false)
      end
      if ui.Selectable("Stays here and starts the others", set.launcher) then
        API.pregame.LoginDo("boxSetOption", "launcher", true)
      end
      P.Tip("This window stays at the login screen showing every window's progress; each character gets a window")
      ui.EndCombo()
    end
  end)
  detail("Background windows draw", s, function()
    local now = BG_FPS[1][2]
    for _, o in ipairs(BG_FPS) do if o[1] == set.backgroundFps then now = o[2] end end
    ui.SetNextItemWidth(-1)
    if ui.BeginCombo("##bgfps", now) then
      for _, o in ipairs(BG_FPS) do
        if ui.Selectable(o[2], o[1] == set.backgroundFps) then API.pregame.LoginDo("boxSetOption", "backgroundFps", o[1]) end
      end
      ui.EndCombo()
    end
    P.Tip("While another window has the focus. Fewer frames leave the computer more room for many windows; the "
      .. "game still runs in each.")
  end)
  ui.EndTable()
  end
  local v, changed = ui.Checkbox("Lay the windows out in a grid over the screens", set.arrange)
  if changed then API.pregame.LoginDo("boxSetOption", "arrange", v) end
  P.Tip("Each window gets a place in a grid over every display, sized to fit them all")
  v, changed = ui.Checkbox("Start a window again when it crashes (three times at most)", set.relaunch)
  if changed then API.pregame.LoginDo("boxSetOption", "relaunch", v) end
end

-- The Copy settings tab: one character's settings to many.
local function boxCopy(view, set, s)
  wrapped("Copy one character's settings to others in this set. Their files are backed up first: Undo puts them "
    .. "back. Characters playing now are left out.", C.muted)
  ui.Dummy(0, 2 * s)
  local fromIndex, from = nil, nil
  for i, e in ipairs(set.entries) do
    if e.character ~= "" and box.copyFrom and lower(e.username) == lower(box.copyFrom) then fromIndex, from = i, e end
  end
  if beginDetails("##boxcopy", s, 110) then
  detail("From", s, function()
    ui.SetNextItemWidth(-1)
    if ui.BeginCombo("##from", from and (from.character .. "  \194\183  " .. from.username) or "Pick a character",
        ui.ComboFlags.HeightLarge) then
      for _, e in ipairs(set.entries) do
        if e.character ~= "" then
          ui.PushID(e.username)
          if ui.Selectable(e.character .. "  \194\183  " .. e.username, from == e) then box.copyFrom = e.username end
          ui.PopID()
        end
      end
      ui.EndCombo()
    end
  end)
  local tags = tagsOf(set)
  local sel = selectedList(set)
  detail("To", s, function()
    local label = box.copyTo == "tag" and ("The characters tagged " .. (box.copyTag ~= "" and box.copyTag or "..."))
      or box.copyTo == "selected" and string.format("The selected characters (%d)", #sel)
      or "Every other character in the set"
    ui.SetNextItemWidth(-1)
    if ui.BeginCombo("##to", label) then
      if ui.Selectable("Every other character in the set", box.copyTo == "all") then box.copyTo = "all" end
      for _, t in ipairs(tags) do
        if ui.Selectable("The characters tagged " .. t, box.copyTo == "tag" and box.copyTag == t) then
          box.copyTo, box.copyTag = "tag", t
        end
      end
      if ui.Selectable(string.format("The selected characters (%d)", #sel), box.copyTo == "selected") then
        box.copyTo = "selected"
      end
      ui.EndCombo()
    end
  end)
  ui.EndTable()
  end
  P.Muted("What")
  for k, p in ipairs(COPY_PARTS) do
    if k % 2 == 0 then ui.SameLine(280 * s) end
    local on = (box.copyParts & p[1]) ~= 0
    local v, changed = ui.Checkbox(p[2], on)
    if changed then box.copyParts = v and (box.copyParts | p[1]) or (box.copyParts & ~p[1]) end
    P.Tip(p[3])
  end
  -- the targets
  local to, playing, unset = {}, 0, 0
  for i, e in ipairs(set.entries) do
    local picked = box.copyTo == "all" or (box.copyTo == "tag" and e.tag == box.copyTag)
      or (box.copyTo == "selected" and box.sel[lower(e.username)])
    if picked and i ~= fromIndex then
      if e.character == "" then unset = unset + 1
      elseif e.online then playing = playing + 1
      else to[#to + 1] = i end
    end
  end
  ui.Dummy(0, 4 * s)
  local note = {}
  if playing > 0 then note[#note + 1] = string.format("%d playing now", playing) end
  if unset > 0 then note[#note + 1] = string.format("%d with no character picked", unset) end
  if #note > 0 then P.Faint("Left out: " .. table.concat(note, ", ")) end
  local ok = fromIndex ~= nil and #to > 0 and box.copyParts ~= 0 and not view.boxLaunching
  local goLabel = fromIndex and string.format("Copy to %d character%s", #to, #to == 1 and "" or "s") or "Copy"
  if P.Primary(goLabel .. "###boxcopygo", 0, 0, ok) then
    ui.OpenPopup("##boxcopyask")
  end
  if view.boxCopyBackup ~= "" then
    ui.SameLine()
    if ui.Button("Undo the last copy") then API.pregame.LoginDo("boxCopyUndo") end
    P.Tip("Puts back what the last copy replaced: " .. view.boxCopyBackup)
  end
  if P.Confirm("##boxcopyask", string.format("Replace the settings of %d character%s?", #to, #to == 1 and "" or "s"),
      "With " .. (from and from.character or "") .. "'s. Their files are backed up first.", "Copy", s) then
    API.pregame.LoginDo("boxCopy", fromIndex, to, box.copyParts)
  end
end

-- The accounts the set needs a password for: one password saved for all of them.
local function boxPasswords(view, s)
  if #view.boxMissing == 0 then box.password = "" return end
  if not view.canSavePasswords then
    wrapped(NO_KEYRING_NOTE, C.gold)
    return
  end
  local names = table.concat(view.boxMissing, ", ")
  if #names > 120 then names = names:sub(1, 117) .. "..." end
  wrapped(string.format("%d account%s with no saved password: %s", #view.boxMissing,
    #view.boxMissing == 1 and "" or "s", names), C.gold)
  ui.SetNextItemWidth(220 * s)
  local text, enter = ui.InputTextWithHint("##boxpass", "Their password", box.password, 128,
    ui.InputTextFlags.Password | ENTER)
  box.password = text
  ui.SameLine()
  if (ui.Button(string.format("Save for %d", #view.boxMissing)) or enter) and box.password ~= "" then
    API.pregame.LoginDo("boxPasswords", box.password, view.boxMissing)
    box.password = ""
  end
  P.Tip("Saved in your system's keyring for each of them, as Save my password does. Accounts that use different "
    .. "passwords: log in with each once instead.")
end

local function boxSetCard(view, s, bh)
  P.Title("Box sets", "Characters that play together, each in its own window", s)
  local set = view.boxSets[view.boxSet]
  boxSetHeader(view, set, s)
  if box.importNote then
    P.Faint(box.importNote)
    if ui.IsMouseClicked(ui.Mouse.Left) then box.importNote = nil end
  end
  ui.Dummy(0, 2 * s)
  local launch = API.pregame.BoxLaunch()
  if launch and box.launchSeen ~= launch.set then
    box.launchSeen = launch.set
    box.tab = "launch"
  elseif not launch then
    box.launchSeen = nil
  end
  if set or launch then
    if ui.BeginTabBar("##boxtabs") then
      local function tab(id, label)
        local flags = box.tab == id and ui.TabItemFlags.SetSelected or 0
        return ui.BeginTabItem(label .. "###" .. id, flags)
      end
      if set and tab("characters", string.format("Characters (%d)", #set.entries)) then
        boxCharacters(view, set, s, bh)
        ui.EndTabItem()
      end
      if set and tab("options", "Options") then
        boxOptions(view, set, s)
        ui.EndTabItem()
      end
      if set and tab("copy", "Copy settings") then
        boxCopy(view, set, s)
        ui.EndTabItem()
      end
      if launch and tab("launch", string.format("Playing (%d/%d)", launch.inWorld, #launch.rows)) then
        BL.Summary(launch, s)
        BL.Buttons(launch, s)
        BL.Table(launch, s, math.min(#launch.rows + 1, 12) * (select(2, ui.CalcTextSize("Ag")) + 10 * s))
        ui.EndTabItem()
      end
      box.tab = nil
      ui.EndTabBar()
    end
  else
    wrapped("A box set is a list of characters that log in together, each in a Hailstone window of its own. Make one "
      .. "with New, or import one copied from another computer.", C.muted)
  end
  if set then
    ui.Dummy(0, 2 * s)
    boxPasswords(view, s)
  end
  P.Status(view.boxStatus.text ~= "" and view.boxStatus or nil, false, s)
  if set then
    local playLabel = view.boxLaunching and "A box set is playing"
      or view.boxCount == 0 and "Tick the characters to play"
      or string.format("Play %s (%d)", set.name, view.boxCount)
    if P.Primary(playLabel .. "###loginbox", -1, bh * 1.2, view.boxReady and not view.busy) then
      API.pregame.LoginDo("boxPlay")
      if not set.launcher then st.panel = nil else box.tab = "launch" end
    end
    if not view.boxReady and not view.boxLaunching and #view.boxMissing > 0 then
      P.Tip("Save the passwords above first")
    end
  end
  P.AlignRight(P.ButtonsWidth(CLOSE, s))
  if ui.Button("Close") then st.panel = nil end
end

-- ---------------------------------------------------------------- add-ons
-- The add-on manager (view.addons, docs/addons.md): a GitHub link, the install card of the add-on it names with
-- what it asks to do, and every script and plugin. The server's own are listed with nothing that removes or stops
-- them: the server sends them at each login and they always run there.
local function bullets(list, s)
  for _, line in ipairs(list) do ui.BulletText(line) end
end

local function offerCard(o, s, bh)
  ui.Dummy(0, 4 * s)
  P.Heading(string.format("%s %s", o.name, o.version))
  P.Muted(string.format("A %s%s, from %s", o.autoload and "managed add-on" or o.kind, o.author ~= "" and (" by " .. o.author) or "", o.source))
  ui.PushTextWrapPos(0)
  if o.description ~= "" then ui.TextWrapped(o.description) end
  if o.autoload then ui.TextWrapped("Starts automatically when enabled. Manage it from My add-ons.") end
  if o.installedVersion ~= "" then P.Faint("Installed now: " .. o.installedVersion) end
  if (o.neededBy or "") ~= "" then P.Faint(o.neededBy .. " names it: install it only if you want it too.") end
  if o.kind ~= "tool" and o.kind ~= "upscaler" and o.kind ~= "ui" then
    ui.Text("It asks to:")
    bullets(o.caps, s)
  end
  if o.needs and #o.needs > 0 then
    ui.Text("Other add-ons:")
    bullets(o.needs, s)
  end
  P.Faint(o.key ~= "" and ("Signed with key " .. o.key .. ": later versions must carry the same key.")
    or "Not signed: later versions come from whoever controls the repository.")
  if o.kind == "ui" then
    ui.TextColored(C.gold[1], C.gold[2], C.gold[3], 1, "Full client interface access")
    ui.TextWrapped("A UI pack can call host interface, account and game actions. Install only interfaces you trust.")
  elseif o.kind == "plugin" or o.kind == "tool" or o.kind == "upscaler" then
    ui.TextColored(C.gold[1], C.gold[2], C.gold[3], 1, o.kind == "tool" and TOOL_WARNING
      or o.kind == "upscaler" and UPSCALER_WARNING or PLUGIN_WARNING)
  end
  if o.older then
    ui.TextColored(C.gold[1], C.gold[2], C.gold[3], 1, string.format(
      "This is an older version than the one installed (%s): installing it goes back to %s.",
      o.installedVersion, o.version))
  end
  if o.blocked ~= "" then ui.TextColored(C.danger[1], C.danger[2], C.danger[3], 1, o.blocked) end
  ui.PopTextWrapPos()
  ui.Dummy(0, 2 * s)
  local label = o.older and "Install the older version" or (o.installedVersion == "" and "Install" or "Install this version")
  if P.Primary(label, 0, bh, o.blocked == "") then
    API.pregame.LoginDo("addonInstall", o.older and "older" or nil)
    addonTab = "mine" -- (where it shows up, with its progress)
  end
  ui.SameLine()
  if ui.Button("Cancel") then API.pregame.LoginDo("addonCancel") end
  ui.SameLine()
  if ui.Button("Repository") then API.pregame.LoginDo("addonPage") end
  P.Tip(o.page)
end

local function addonRow(a, r, s, busy)
  ui.PushID(r.group .. ":" .. r.name)
  local label = r.name .. (r.version ~= "" and (" " .. r.version) or "") .. "  \194\183  " .. (r.managed and "add-on" or r.kind)
  if r.state ~= "" and r.state ~= "uptodate" and r.state ~= "idle" then label = label .. "  \194\183  " .. r.state end
  if ui.TreeNode(label .. "##row") then
    ui.PushTextWrapPos(0)
    if r.description ~= "" then ui.TextWrapped(r.description) end
    if r.source ~= "" then P.Faint("from " .. r.source .. (r.signed and ", signed" or "")) end
    if r.stateText ~= "" then
      local col = (r.state == "failed" or r.state == "blocked") and C.danger or C.accent
      ui.TextColored(col[1], col[2], col[3], 1, r.stateText)
    end
    if #r.caps > 0 then
      P.Muted("May:")
      bullets(r.caps, s)
    end
    if #r.newCaps > 0 then
      P.Muted("The new version also asks to:")
      bullets(r.newCaps, s)
    end
    if #r.modified > 0 then P.Faint(string.format("You changed %d of its files.", #r.modified)) end
    if r.note ~= "" then P.Faint(r.note) end
    ui.PopTextWrapPos()
    if r.canStart then
      if P.Primary("Start", 0, 0, true) then API.pregame.LoginDo("addonStart", r.name) end
      P.Tip("Start " .. r.name .. " (it opens a window of its own)")
      ui.SameLine()
    end
    if r.group == "installed" then
      if r.managed then
        ui.BeginDisabled(busy == true)
        local enabled, changedEnabled = ui.Checkbox("Enabled", r.enabled)
        if changedEnabled then API.pregame.LoginDo("addonEnabled", r.name, enabled) end
        ui.EndDisabled()
        ui.TextDisabled("Starts automatically when this server allows it.")
      end
      local v, changed = ui.Checkbox("Update by itself", r.autoUpdate)
      if changed then API.pregame.LoginDo("addonAuto", r.name, v) end
      P.Tip("Install newer versions at start when they ask for nothing more")
      if r.canUpdate then
        ui.SameLine()
        local what = r.state == "approval" and "Approve and update" or r.state == "modified" and "Update anyway"
          or r.state == "failed" and "Try again" or "Update"
        if ui.Button(what) then API.pregame.LoginDo("addonUpdate", r.name) end
      end
      if r.page ~= "" then
        ui.SameLine()
        if ui.Button("Repository") then API.pregame.LoginDo("addonPage", r.name) end
        P.Tip(r.page)
      end
      ui.SameLine()
      ui.BeginDisabled(not r.canRemove)
      if ui.Button("Remove") then
        removeName = r.name
        removeAsk = true -- (opened beside its BeginPopup: this row's ID scope would give the popup another ID)
      end
      ui.EndDisabled()
    end
    -- the server's compiled plugin: the player's word on it (docs/plugins.md "The server's compiled plugins ask first")
    if r.consent == "allowed" then
      if ui.Button("Don't allow it any more") then API.pregame.LoginDo("addonRevoke", r.name) end
      P.Tip("It stops running on this server; the server's features that need it go too")
      ui.SameLine()
    elseif r.consent == "denied" then
      if ui.Button("Ask me again") then API.pregame.LoginDo("addonAskAgain", r.name) end
      P.Tip("Your next visit asks again whether it may run")
      ui.SameLine()
    end
    if r.folder ~= "" then
      if r.group == "installed" then ui.SameLine() end
      if ui.Button("Open folder") then API.pregame.LoginDo("addonFolder", r.name) end
    end
    ui.TreePop()
  end
  ui.PopID()
end

local ADDON_GROUPS = { { "installed", "Installed" }, { "manual", "In your folders" }, { "server", "" } }

-- The link field: an add-on found somewhere else than the store.
local function linkField(a, s)
  ui.SetNextItemWidth(-(P.ButtonsWidth(LOOK, s) + 8 * s))
  local text, enter = ui.InputTextWithHint("##addonlink", "https://github.com/owner/repo", a.link, 400, ENTER)
  if text ~= a.link then
    API.pregame.LoginSet("addonLink", text)
    a.link = text
    held = nil
  end
  P.Tip("Paste a link to an add-on's GitHub repository, a release of it or a branch")
  ui.SameLine()
  if (P.Primary("Look", 0, 0, not a.inspecting and a.link ~= "") or enter) and not a.inspecting then
    API.pregame.LoginDo("addonInspect")
  end
end

-- An add-on of the store (view.addons.store, docs/addons.md "Finding add-ons"): its name and kind, the servers it is
-- made for, what it does, and Install (its install card: nothing is installed until the player says yes there).
local STORE_LOOK_TIP = "What it is and what it asks to do: nothing is installed yet"
local function storeItem(a, it, s, lh)
  ui.PushID("store:" .. it.source)
  local x0, y0 = ui.GetCursorScreenPos()
  local w = ui.GetContentRegionAvail()
  ui.Indent(10 * s)
  ui.Dummy(0, 2 * s)
  ui.PushFont(T.font.large)
  ui.TextColored(C.text[1], C.text[2], C.text[3], 1, it.name)
  ui.PopFont()
  local kind = (it.kind == "plugin" or it.kind == "script" or it.kind == "tool" or it.kind == "upscaler"
    or it.kind == "ui") and it.kind or nil
  if kind or it.worlds ~= "" then
    ui.SameLine()
    local px, py = ui.GetCursorScreenPos()
    local pw = 0
    if kind then pw = P.Pill(px, py + 3 * s, kind, C.accent, s) + 6 * s end
    if it.worlds ~= "" then P.Pill(px + pw, py + 3 * s, "for " .. it.worlds, C.gold, s) end
    ui.NewLine()
  end
  ui.PushTextWrapPos(x0 + w - 10 * s - ui.GetWindowPos())
  if it.description ~= "" then ui.TextWrapped(it.description) end
  local by = {}
  if it.version ~= "" then by[#by + 1] = "version " .. it.version end
  if it.author ~= "" then by[#by + 1] = "by " .. it.author end
  if #by > 0 then P.Faint(table.concat(by, "  \194\183  ")) end
  if it.state == "unavailable" then
    ui.TextColored(C.danger[1], C.danger[2], C.danger[3], 1, it.problem)
  end
  ui.PopTextWrapPos()
  local busy = a.inspecting or not a.available
  if it.state == "install" then
    if P.Primary("Install", 0, 0, not busy) then API.pregame.LoginDo("addonStoreLook", it.source) end
    P.Tip(STORE_LOOK_TIP)
  elseif it.state == "update" then
    if P.Primary("Update to " .. it.version, 0, 0, not busy) then API.pregame.LoginDo("addonStoreLook", it.source) end
    P.Tip("You have " .. it.installedVersion .. ". " .. STORE_LOOK_TIP)
  elseif it.state == "installed" then
    ui.TextColored(C.good[1], C.good[2], C.good[3], 1, "Installed: version " .. it.installedVersion)
  elseif it.state == "manual" then
    P.Faint("One of this name is in your folders already.")
  end
  ui.Unindent(10 * s)
  ui.Dummy(0, 2 * s)
  local _, y1 = ui.GetCursorScreenPos()
  ui.DrawRect(x0, y0, x0 + w, y1 - 4 * s, C.frameBorder[1], C.frameBorder[2], C.frameBorder[3], 1, 6 * s, 1)
  ui.Dummy(0, 2 * s)
  ui.PopID()
end

local function storeTab(a, s, lh)
  if a.available and not a.browsed and not a.browsing then API.pregame.LoginDo("addonBrowse") end
  ui.BeginChild("##addonstore", 0, 19 * lh, false)
  if a.browsing then
    P.Spinner(lh / 2, s)
    ui.SameLine()
    P.Muted("Finding add-ons...")
  elseif not a.available then
    ui.PushTextWrapPos(0)
    P.Faint(a.whyOff)
    ui.PopTextWrapPos()
  elseif #a.store == 0 then
    ui.PushTextWrapPos(0)
    P.Faint(a.storeError ~= "" and a.storeError or "No add-ons are listed yet.")
    ui.PopTextWrapPos()
  else
    for _, it in ipairs(a.store) do storeItem(a, it, s, lh) end
  end
  ui.EndChild()
  if a.available then
    P.Muted("Have a link to an add-on from somewhere else?")
    linkField(a, s)
  end
end

local function mineTab(a, s, lh, busy)
  local groups = ADDON_GROUPS
  groups[3][2] = a.server ~= "" and ("From " .. a.server) or "From this server"
  ui.BeginChild("##addonlist", 0, 19 * lh, false)
  local any = false
  for _, g in ipairs(groups) do
    local first = true
    for _, r in ipairs(a.rows) do
      if r.group == g[1] then
        if first then
          P.Heading(g[2])
          first = false
        end
        any = true
        addonRow(a, r, s, busy)
      end
    end
  end
  if not any then P.Faint("No scripts or plugins yet. Find some in the Find add-ons tab.") end
  ui.EndChild()
  if a.available then
    if ui.Button("Check for updates") then API.pregame.LoginDo("addonCheck") end
    P.Tip("Look for newer versions of your add-ons now")
  end
end

local function addonsCard(view, s, bh, standalone)
  local a = view.addons
  P.Title("Add-ons", "Extra windows and features for Hailstone", s)
  if standalone then
    P.AlignRight(P.ButtonsWidth(CLOSE, s))
    if ui.Button("Close") then API.pregame.LoginSet("addonsOpen", false) end
  end
  P.Status(a.status, a.inspecting or a.moving, s)
  if a.offer then
    offerCard(a.offer, s, bh)
    ui.Dummy(0, 4 * s)
  end
  local _, lh = ui.CalcTextSize("Ag")
  -- testing: test.addontab = store or mine in ui/settings/modern.txt picks that tab, for screenshots and the tests
  local test = T.Setting("test.addontab")
  if test and test ~= "" and test ~= testedTab then addonTab = test end
  testedTab = test
  if ui.BeginTabBar("##addontabs") then
    if ui.BeginTabItem("Find add-ons", addonTab == "store" and ui.TabItemFlags.SetSelected or 0) then
      storeTab(a, s, lh)
      ui.EndTabItem()
    end
    local mine = 0
    for _, r in ipairs(a.rows) do if r.group == "installed" then mine = mine + 1 end end
    local label = mine > 0 and string.format("My add-ons (%d)###mine", mine) or "My add-ons###mine"
    if ui.BeginTabItem(label, addonTab == "mine" and ui.TabItemFlags.SetSelected or 0) then
      mineTab(a, s, lh, view.busy)
      ui.EndTabItem()
    end
    ui.EndTabBar()
  end
  addonTab = nil
  if a.available and a.browsed then
    if ui.Button("Refresh the list") then API.pregame.LoginDo("addonBrowse", true) end
    P.Tip("Fetch the list of add-ons again")
    if not standalone then ui.SameLine() end
  end
  if not standalone then
    P.AlignRight(P.ButtonsWidth(CLOSE, s))
    if ui.Button("Close") then API.pregame.LoginSet("addonsOpen", false) end
  end

  if removeAsk then
    removeAsk = false
    ui.OpenPopup("##removeaddon")
  end
  if P.Confirm("##removeaddon", string.format("Remove %s?", removeName or ""),
      "Its own files go; files of yours in its folder (its settings) stay.", "Remove", s) and removeName then
    API.pregame.LoginDo("addonRemove", removeName)
  end
end

-- ---------------------------------------------------------------- notices
-- The updater's news (view.update, docs/updater.md): its sentence and its buttons, in the build's popup.
local function updateNotice(view, s)
  local u = view.update
  if not u then return end
  local col = u.state == "failed" and C.danger or C.accent
  ui.PushStyleColor(ui.Col.Text, col[1], col[2], col[3], col[4] or 1)
  ui.TextWrapped(u.text)
  ui.PopStyleColor()
  if u.state == "downloading" and u.progress >= 0 then ui.ProgressBar(u.progress, -1, 4 * s, "") end
  local first = true
  local function button(label, action, primary, tip)
    if not first then ui.SameLine() end
    first = false
    local clicked
    if primary then clicked = P.Primary(label, 0, 0, true) else clicked = ui.Button(label) end
    if clicked then API.pregame.LoginDo(action) end
    P.Tip(tip)
  end
  if u.canRestart then
    local label = u.restartLabel or "Restart now"
    button(label, "updateRestart", true, "Install " .. u.version)
  end
  if u.canDownload then
    button(u.state == "failed" and "Try again" or "Download", "updateDownload", true, "Download " .. u.version)
  end
  if u.hasNotes then button("Release notes", "updateNotes", false, u.notes) end
  if u.canSkip then button("Skip", "updateSkip", false, "Not offered again until a newer release comes") end
  ui.Dummy(0, 2 * s)
end

-- The picked server's suggested add-ons (view.addons.suggestions, docs/addons.md "Suggested add-ons"): its sentence,
-- then Look at it (the install card: nothing is installed yet), Not now and Don't ask again.
local function suggestionNotice(view, s)
  for _, sg in ipairs(view.addons.suggestions or {}) do
    ui.PushID("suggest:" .. sg.source)
    ui.PushStyleColor(ui.Col.Text, C.accent[1], C.accent[2], C.accent[3], C.accent[4] or 1)
    ui.TextWrapped(sg.text)
    ui.PopStyleColor()
    if P.Primary(sg.required and "Review required add-on" or "Look at it", 0, 0, not view.busy) then
      API.pregame.LoginDo("addonSuggestLook", sg.source)
    end
    P.Tip("What it is and what it asks to do: nothing is installed yet")
    if not sg.required then
      ui.SameLine()
      if ui.Button("Not now") then API.pregame.LoginDo("addonSuggestLater", sg.source) end
      P.Tip("Not suggested again until Hailstone starts again")
      ui.SameLine()
      if ui.Button("Don't ask again") then API.pregame.LoginDo("addonSuggestNever", sg.source) end
      P.Tip("Not suggested again for this server")
    end
    ui.Dummy(0, 2 * s)
    ui.PopID()
  end
end

-- ---------------------------------------------------------------- this build
-- The build's popup (view.about, docs/updater.md "What the player sees"): whether it is up to date, or the updater's
-- news with its buttons, What's new (this release's part of CHANGELOG.md) and Hailstone's GitHub page.
local ABOUT_COLORS = { uptodate = "good", checking = "muted", newer = "gold", unknown = "faint", off = "faint",
  behind = "bad" }

local function aboutPopup(view, s)
  local a = view.about
  ui.PushStyleVar(ui.StyleVar.WindowPadding, 14 * s, 12 * s)
  local open = ui.BeginPopup("##about")
  ui.PopStyleVar()
  if not open then return end
  ui.PushTextWrapPos(ui.GetCursorPos() + 320 * s)
  ui.PushFont(T.font.large)
  ui.TextColored(C.text[1], C.text[2], C.text[3], 1, "Hailstone " .. a.version)
  ui.PopFont()
  if a.build ~= "" then P.Faint("This build: " .. a.build) end
  if view.update then
    updateNotice(view, s)
  else
    local col = C[ABOUT_COLORS[a.status] or "faint"]
    ui.TextColored(col[1], col[2], col[3], 1, a.text)
  end
  ui.PopTextWrapPos()
  ui.Dummy(0, 2 * s)
  ui.BeginDisabled(#a.notes == 0)
  if ui.Button("What's new") then
    st.panel = "notes"
    API.pregame.LoginSet("addonsOpen", false)
    ui.CloseCurrentPopup()
  end
  ui.EndDisabled()
  P.Tip(#a.notes == 0 and "The release notes are not in this Hailstone folder (CHANGELOG.md)."
    or "What changed in this version")
  if a.page ~= "" then
    ui.SameLine()
    if ui.Button("GitHub") then API.pregame.LoginDo("openProject") end
    P.Tip("Hailstone's page, in your web browser:\n" .. a.page)
  end
  ui.EndPopup()
end

local TRIUNE_PHASE_LABEL = {
  idle = "Ready",
  fetching = "Fetching manifest...",
  checking = "Checking files...",
  scanning = "Scanning file integrity...",
  downloading = "Downloading updates...",
  deleting = "Applying deletes...",
  reloading = "Reloading assets...",
  complete = "Complete",
  cancelled = "Cancelled",
  failed = "Failed",
}

local function triunePatcherCard(view, s)
  local tp = view.triunePatcher or {}
  P.Heading("Project Triune Patcher")
  P.Faint(tp.gameDir or "")
  ui.Dummy(0, 4 * s)

  local chLabel = tp.channel == "test" and "Test" or "Live"
  ui.BeginDisabled(tp.running)
  if ui.BeginCombo("Channel##triunechan", chLabel) then
    if ui.Selectable("Live", tp.channel ~= "test") then API.pregame.LoginDo("triunePatchChannel", "live") end
    if ui.Selectable("Test", tp.channel == "test") then API.pregame.LoginDo("triunePatchChannel", "test") end
    ui.EndCombo()
  end
  ui.EndDisabled()
  ui.Dummy(0, 6 * s)

  local phaseLabel = TRIUNE_PHASE_LABEL[tp.phase] or (tp.phase or "Ready")
  local frac = 0
  if tp.phase == "downloading" and (tp.bytesTotal or 0) > 0 then
    frac = math.min(1, (tp.bytesDone or 0) / tp.bytesTotal)
  elseif (tp.filesTotal or 0) > 0 then
    frac = math.min(1, (tp.filesDone or 0) / tp.filesTotal)
  elseif tp.phase == "complete" then
    frac = 1
  end
  ui.ProgressBar(frac, -1, 0, phaseLabel)

  local statsText = string.format("Files: %d / %d", math.floor(tp.filesDone or 0), math.floor(tp.filesTotal or 0))
  if (tp.bytesTotal or 0) > 0 then
    statsText = statsText .. string.format("  ·  %.1f / %.1f MiB", (tp.bytesDone or 0) / 1048576, tp.bytesTotal / 1048576)
  end
  P.Faint(statsText)
  if tp.currentFile and tp.currentFile ~= "" then
    P.Faint(tp.currentFile)
  elseif tp.summary and tp.summary ~= "" then
    P.Status({ text = tp.summary, error = tp.phase == "failed" }, tp.running, s)
  end
  ui.Dummy(0, 6 * s)

  ui.BeginDisabled(tp.running or view.busy)
  if ui.Button("Patch Project Triune") then API.pregame.LoginDo("triunePatchUpdate") end
  ui.SameLine()
  if ui.Button("File Integrity Scan") then API.pregame.LoginDo("triunePatchScan") end
  ui.EndDisabled()
  ui.SameLine()
  ui.BeginDisabled(not tp.running)
  if ui.Button("Cancel") then API.pregame.LoginDo("triunePatchCancel") end
  ui.EndDisabled()

  P.AlignRight(P.ButtonsWidth(DONE, s))
  if ui.Button("Done") then st.panel = "settings" end
end

-- What's new: a panel beside the sign-in card, as the others are, not a popup over it.
local function notesCard(view, s)
  local a = view.about
  local io = ui.GetIO()
  P.Heading("What's new in Hailstone " .. a.version)
  ui.BeginChild("##notes", 0, math.max(120 * s, math.min(460 * s, io.height - 300 * s)), false)
  ui.PushTextWrapPos(0)
  for _, line in ipairs(a.notes) do
    ui.TextColored(C.accent[1], C.accent[2], C.accent[3], 1, "\194\183")
    ui.SameLine()
    ui.Indent(14 * s)
    ui.TextWrapped(line)
    ui.Unindent(14 * s)
    ui.Dummy(0, 1 * s)
  end
  ui.PopTextWrapPos()
  ui.EndChild()
  ui.Dummy(0, 2 * s)
  if a.page ~= "" then
    if ui.Button("Open GitHub") then API.pregame.LoginDo("openProject") end
    ui.SameLine()
  end
  P.AlignRight(P.ButtonsWidth(CLOSE, s))
  if ui.Button("Close") then st.panel = nil end
end

-- ---------------------------------------------------------------- the top bar
-- What waits in the add-ons: the picked server's suggestions and the updates to approve or install.
local function addonsWaiting(view)
  local n = #(view.addons.suggestions or {})
  for _, r in ipairs(view.addons.rows) do
    if r.group == "installed" and r.canUpdate then n = n + 1 end
  end
  return n
end

-- The server played on: the saved ones, then Add a server and Manage servers.
local function serverSwitcher(view, s)
  if view.transient then
    label("Test login  \194\183  " .. view.host .. ":" .. view.port, s)
    return
  end
  if st.setup then return end
  ui.SetNextItemWidth(math.max(80 * s, math.min(230 * s, (ui.GetContentRegionAvail()))))
  if ui.BeginCombo("##servers", serverName(view), ui.ComboFlags.HeightLarge) then
    for i, sv in ipairs(view.servers) do
      ui.PushID(i)
      if ui.Selectable(sv.name, i == view.selected) and i ~= view.selected then
        API.pregame.LoginDo("select", i)
        st.mode = nil -- (that server's characters, or its account form)
      end
      P.Tip(sv.host .. ":" .. sv.port)
      ui.PopID()
    end
    if #view.servers > 0 then ui.Separator() end
    if ui.Selectable("+ Add a server") then
      API.pregame.LoginDo("new")
      openServers()
    end
    if ui.Selectable("Manage servers...") then openServers() end
    ui.EndCombo()
  end
  P.Tip(view.host ~= "" and ("The server you play on: " .. view.host .. ":" .. view.port) or "The server you play on")
end

local barButtons = {} -- (the right-hand buttons' labels, kept from frame to frame for their width)

-- The next of the bar's buttons on this line, else on the next one (a narrow window).
local function flow(text, s)
  ui.SameLine()
  if ui.GetContentRegionAvail() < P.ButtonsWidth({ text }, s) then ui.NewLine() end
end

local function topBar(view, s)
  ui.BeginDisabled(view.busy)
  ui.PushFont(T.font.large)
  local x, y = ui.GetCursorPos()
  ui.SetCursorPos(x, y + 3 * s)
  ui.TextColored(C.text[1], C.text[2], C.text[3], 1, "Hailstone")
  ui.PopFont()
  ui.SameLine(0, 18 * s)
  serverSwitcher(view, s)
  ui.EndDisabled()

  -- the right-hand buttons
  local box = canBox(view) and not st.setup
  local waiting = addonsWaiting(view)
  local about = view.about
  for i = #barButtons, 1, -1 do barButtons[i] = nil end
  local boxLabel = view.boxCount > 0 and string.format("Box set (%d)", view.boxCount) or "Box set"
  local addonsLabel = waiting > 0 and string.format("Add-ons (%d)", waiting) or "Add-ons"
  local aboutLabel = view.update and "Update available" or about.version
  if box then barButtons[#barButtons + 1] = boxLabel end
  barButtons[#barButtons + 1] = addonsLabel
  barButtons[#barButtons + 1] = "Settings"
  barButtons[#barButtons + 1] = aboutLabel
  barButtons[#barButtons + 1] = "Quit"
  local width = P.ButtonsWidth(barButtons, s)
  ui.SameLine()
  if ui.GetContentRegionAvail() < width then ui.NewLine() end
  P.AlignRight(width)
  ui.BeginDisabled(view.busy)
  if box then
    if ui.Button(boxLabel .. "###box") then
      st.panel = st.panel ~= "boxset" and "boxset" or nil
      API.pregame.LoginSet("addonsOpen", false)
    end
    P.Tip("Log in several accounts at once, each in its own window")
    flow(addonsLabel, s)
  end
  local waitingCol = waiting > 0 and C.accent or C.text
  ui.PushStyleColor(ui.Col.Text, waitingCol[1], waitingCol[2], waitingCol[3], 1)
  if ui.Button(addonsLabel .. "###addons") then
    API.pregame.LoginSet("addonsOpen", not view.addons.open)
    st.panel = nil
  end
  ui.PopStyleColor()
  P.Tip(waiting > 0 and "Add-ons waiting for you: this server's suggestions and updates"
    or "Find and install extra windows and features, and keep them up to date")
  flow("Settings", s)
  if ui.Button("Settings") then
    st.panel = st.panel ~= "settings" and "settings" or nil
    API.pregame.LoginSet("addonsOpen", false)
  end
  P.Tip("The music, the interface, the game files and the texture pack")
  flow(aboutLabel, s)
  ui.EndDisabled()
  local clicked
  if view.update then
    clicked = P.Primary(aboutLabel .. "###about", 0, 0, true)
  else
    local col = C[ABOUT_COLORS[about.status] or "faint"]
    ui.PushStyleColor(ui.Col.Text, col[1], col[2], col[3], 1)
    clicked = ui.Button(aboutLabel .. "###about")
    ui.PopStyleColor()
  end
  if clicked then ui.OpenPopup("##about") end
  P.Tip(view.update and view.update.text or ("Hailstone " .. about.version .. ": " .. about.text))
  flow("Quit", s)
  if ui.Button("Quit") then API.pregame.LoginDo("quit") end
  aboutPopup(view, s)
  -- testing: test.whatsnew = 1 in ui/settings/modern.txt opens What's new once, for screenshots and the tests
  if not st.notesTested and #about.notes > 0 and T.Setting("test.whatsnew") == "1" then
    st.notesTested = true
    st.panel = "notes"
  end
end

-- ---------------------------------------------------------------- the screen
local function signInCard(view, s, bh)
  local appearing = ui.IsWindowAppearing()
  suggestionNotice(view, s)
  if st.setup then
    setupCard(view, s, bh, appearing)
  elseif st.mode == "characters" and #view.characters > 0 then
    charactersCard(view, s, bh)
  else
    accountCard(view, s, bh, appearing)
  end
end

local BAR = { key = "login.bar", draw = topBar }
local SIGN_IN = { key = "login", draw = signInCard, w = 440 }
local CARDS = {
  servers = { key = "login.servers", draw = serversCard, w = 620 },
  settings = { key = "login.settings", draw = settingsCard, w = 480 },
  boxset = { key = "login.boxset", draw = boxSetCard, w = 760 },
  addons = { key = "login.addons", draw = addonsCard, w = 520 },
  triunepatcher = { key = "login.triunepatcher", draw = triunePatcherCard, w = 520 },
  notes = { key = "login.notes", draw = notesCard, w = 560 },
}
local BAR_OPTS = { padX = 12, padY = 8, alpha = 0.82 }

local function drawCard(c, view, s, bh, x, y, w, maxHeight, opts)
  local ok, err = true
  if P.Begin(c.key, x, y, w, s, maxHeight, opts) then
    ok, err = pcall(c.draw, view, s, bh, true)
  end
  P.End()
  if not ok then error(err, 0) end
end

-- As the screen appears: the setup on a first start, else the characters when there are any, else the account form.
local function appear(view)
  st.panel = nil
  st.setup = view.firstStart and { step = 1 } or nil
  st.mode = #view.characters > 0 and "characters" or "account"
  -- testing: test.login = addons, boxset (boxoptions, boxcopy: its tabs; boxplay plays the set; boxcopygo copies
  -- the first character's settings to the rest, test.boxcopyparts the parts, 63 all; boxundo undoes the last copy), servers, settings, notes, account or setup (and setup2, setup3) in
  -- ui/settings/modern.txt opens that card as the screen first appears, and again when the screen appears after the
  -- setting changed, for screenshots and the tests
  local test = ui.GetSetting("test.login") or ""
  if test ~= st.tested then
    st.tested = test
    if test == "addons" then API.pregame.LoginSet("addonsOpen", true)
    elseif test == "boxset" or test == "servers" or test == "settings" or test == "notes" then
      st.panel = test
    elseif test == "boxoptions" or test == "boxcopy" then
      st.panel = "boxset"
      box.tab = test == "boxoptions" and "options" or "copy"
    elseif test == "boxplay" then -- (a live box set run with no mouse)
      st.panel = "boxset"
      box.tab = "launch"
      API.pregame.LoginDo("boxPlay")
    elseif test == "boxcopygo" or test == "boxundo" then -- (the same: copy the first entry to the rest, or undo it)
      st.panel = "boxset"
      box.tab = "copy"
      if test == "boxundo" then
        API.pregame.LoginDo("boxCopyUndo")
      else
        local set = view.boxSets[view.boxSet]
        local to = {}
        for i = 2, set and #set.entries or 0 do to[#to + 1] = i end
        API.pregame.LoginDo("boxCopy", 1, to, tonumber(ui.GetSetting("test.boxcopyparts") or "") or 63)
      end
    elseif test == "more" then st.panel = "settings" -- (the old More options' name, for older screenshot scripts)
    elseif test == "account" then st.mode = "account"
    elseif test:match("^setup") then st.setup = { step = tonumber(test:sub(6)) or 1 } end
  end
end

ui.window("Login", function()
  local view = API.pregame.LoginScreen(held and held.revision)
  if view == true then view = held else held = view end
  local frame = ui.GetFrameCount()
  if not view then
    st.frame = -10
    return
  end
  if frame - st.frame > 1 then appear(view) end
  st.frame = frame
  if st.mode == nil then st.mode = #view.characters > 0 and "characters" or "account" end
  if st.panel == "boxset" and not canBox(view) then st.panel = nil end
  if (st.panel == "servers") and view.transient then st.panel = nil end
  if st.panel == "notes" and #view.about.notes == 0 then st.panel = nil end
  -- Escape closes the card on top (not while a field has the keyboard)
  local io = ui.GetIO()
  if st.panel and not io.typing and ui.IsKeyPressed(ui.Key.Escape) then st.panel = nil end

  local s = P.Scale()
  local _, lh = ui.CalcTextSize("Ag")
  local bh = lh + 14 * s
  local margin, gap = 16 * s, 18 * s
  drawCard(BAR, view, s, bh, margin, margin, io.width - 2 * margin, nil, BAR_OPTS)
  local _, barH = P.Size(BAR.key, 0, 48 * s)
  local top = margin + barH + gap

  -- The sign-in card, with the add-ons or a panel beside it when the screen is wide enough for both (each may give up
  -- a little of its width for that); a narrower screen shows the add-ons or the panel in the card's place.
  local panel = view.addons.open and CARDS.addons or CARDS[st.panel]
  local room = io.width - 2 * margin
  local maxH = function(y) return math.max(1, io.height - margin - y) end
  local fit = panel and room / ((SIGN_IN.w + panel.w) * s + gap) or 0
  if panel and fit >= 0.85 then
    fit = math.min(1, fit)
    local w1, w2 = SIGN_IN.w * s * fit, panel.w * s * fit
    local _, h1 = P.Size(SIGN_IN.key, w1, 420 * s)
    local _, h2 = P.Size(panel.key, w2, 420 * s)
    local x = (io.width - w1 - gap - w2) / 2
    local y = math.max(top, (io.height - math.max(h1, h2)) / 2)
    drawCard(SIGN_IN, view, s, bh, x, y, w1, maxH(y))
    drawCard(panel, view, s, bh, x + w1 + gap, y, w2, maxH(y))
  else
    local c = panel or SIGN_IN
    local w = math.max(1, math.min(c.w * s, room))
    local _, h = P.Size(c.key, w, 420 * s)
    local y = math.max(top, (io.height - h) / 2)
    drawCard(c, view, s, bh, (io.width - w) / 2, y, w, maxH(y))
  end
end)
