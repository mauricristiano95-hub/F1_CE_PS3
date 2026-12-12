// Front-end additions written in Lua. The menus are Lua scripts (offline.wad script packs: u32 name hash, u32 size,
// chunk), and the game links the whole Lua 5.0/5.1-work library, parser included, so new behaviour can be added as Lua
// source run in the game's own state instead of patched bytecode:
//  - 0x7521C loads a script by name from the current pack (lua_load 0x58935C with its own reader) and, when asked,
//    runs it (lua_pcall 0x58C1DC at 0x75424). The probe after that call runs kPatch (luaL_loadbuffer 0x5A3CF8 +
//    lua_pcall) with F1CE_CHUNK set to the script's name, so the patch can extend the classes a script defines.
//    Screen scripts are loaded without running (the engine runs them in their own environments); include classes
//    run here. kPatch adds "QUIT GAME" to the navigation bar (see its comments).
//  - os.exit (0x5A9120, never called by the game's scripts) requests the same shutdown as closing the window.
//  - print (luaB_print 0x5A566C) calls a handler the retail game never sets; F1CE_LUA_PRINT=1 logs its arguments.
//  - Lua errors unwind with setjmp/longjmp, which translated code cannot do (see lua_rawrunprotected_hook).
// Things that cost time: the parser allows at most 16 operators in one expression chain ("chunk has too many syntax
// levels"); running Lua can reallocate the thread's stack, so host code keeps stack positions as indices
// (lua_gettop/lua_settop), never as L->top pointers (a stale one corrupted the engine's next push much later).
// F1CE_LUA_PATCH=<file> replaces kPatch (development); F1CE_LUA_LOG=1 logs every script load.
// Hooks and probes in tools/recomp.py.
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>

#include "host.h"
#include "kernel.h"
#include "rsx.h"

namespace {
constexpr u32 kToc = 0x70F138;
constexpr u32 kLuaLoadBuffer = 0x5A3CF8, kLuaPcall = 0x58C1DC, kLuaToString = 0x58AB34, kLuaGetTop = 0x588D08,
              kLuaSetTop = 0x588D20, kLuaPushString = 0x5898FC;

const char kPatch[] = R"LUA(
-- "QUIT GAME" in the bottom bar of the Main Menu only (never in Career/submenus where it could be hit by accident),
-- reached with the pad by moving past the last (or before the first) item, chosen with SELECT: opens the game's
-- native confirmation dialog (gConfirm) before calling os.exit, which the runtime turns into the same shutdown as
-- closing the window. Not over a 3D scene (garage, race pause menus): os.getenv("F1CE_SCENE3D"), nor on the screens
-- that hide the title bar (the 3D driver/team previews).
-- This runs after every script the loader runs, each time with that script's globals table: xmove makes a real
-- global, as NavigationBars.lua does. The game's own tables get no new fields (only wrapped methods); the button's
-- state is F1CEQuit and the objects it keeps are in S.
-- The engine calls the pad handlers unprotected (a Lua error there ends the game), so the button's own logic runs
-- in pcall and falls back to the game's behaviour.
if F1CEQuit == nil then
  local state = {wrapped = setmetatable({}, {__mode = "k"})}
  xmove("F1CEQuit", {focused = false, shown = -1, onMainMenu = false, confirming = false,
                     menuPatched = "", configPatched = "", navPatched = "",
                     state = function() return state end})
end
local Q = F1CEQuit
local S = Q.state()
-- Keep helpers in one table: the game's Lua 5.1-work compiler allows at most 24 locals per function
local H = {}

function H.now()
  return os.time()
end

function H.visible()
  return Q.shown >= 0 and H.now() - Q.shown < 0.3
end

function H.label()
  local lang = game.language()
  local t = {[1] = "SPIEL BEENDEN", [2] = "QUITTER LE JEU", [3] = "ESCI DAL GIOCO", [4] = "SALIR DEL JUEGO",
             [5] = "LOPETA PELI", [10] = "SAIR DO JOGO"}
  return t[lang] or "QUIT GAME"
end

function H.confirmMessage()
  local lang = game.language()
  local t = {
    [1] = "SPIEL WIRKLICH BEENDEN?",
    [2] = "VOULEZ-VOUS VRAIMENT QUITTER LE JEU ?",
    [3] = "SEI SICURO DI VOLER USCIRE DAL GIOCO?",
    [4] = "SEGURO QUE QUIERES SALIR DEL JUEGO?",
    [5] = "HALUATKO VARMASTI LOPETTAA PELIN?",
    [10] = "TEM CERTEZA QUE DESEJA SAIR DO JOGO?",
  }
  return t[lang] or "ARE YOU SURE YOU WANT TO QUIT THE GAME?"
end

-- Offline/MainMenu.lua is the only screen whose menu outcomes start with SinglePlayer and include Extras
function H.isMainMenu(menu)
  if menu == nil or type(menu.mMenuOutcomeItems) ~= "table" then
    return false
  end
  local items = menu.mMenuOutcomeItems
  if items[1] ~= "SinglePlayer" then
    return false
  end
  local i = 2
  while items[i] ~= nil do
    if items[i] == "Extras" then
      return true
    end
    i = i + 1
  end
  return false
end

function H.confirmOpen()
  if Q.confirming then
    return true
  end
  return gConfirm ~= nil and gConfirm.blockOutcome == false
end

function H.canShowQuit()
  if not Q.onMainMenu or S.mainMenu == nil then
    return false
  end
  if S.mainMenu.mOutcomeSent == true or H.confirmOpen() then
    return false
  end
  return true
end

function H.selectable(menu, i)
  local item = menu.mMenuObjects[i]
  return item ~= nil and item.mState ~= nil and item.mState < 2
end

-- true when no selectable item lies beyond the current one in direction dir
function H.atEnd(menu, dir)
  local i = menu.mCurrentMenuItem + dir
  while i >= 1 and i <= menu.mMenuItemCount do
    if H.selectable(menu, i) then
      return false
    end
    i = i + dir
  end
  return true
end

function H.setArrows(menu, on)
  local arrows = menu.mSelectionArrow
  if arrows == nil then
    return
  end
  if on then
    if S.arrowsWere ~= nil then
      arrows.mActive = S.arrowsWere
    end
    S.arrowsWere = nil
  else
    S.arrowsWere = arrows.mActive
    arrows.mActive = false
  end
end

function H.unfocus()
  if Q.focused and S.menu ~= nil then
    H.setArrows(S.menu, true)
  end
  Q.focused = false
  S.menu = nil
  S.env = nil
end

function H.report(err)
  print("F1CE: Quit Game error: " .. tostring(err))
end

function H.restoreFocus()
  local menu = S.menu
  H.unfocus()
  if menu ~= nil and menu.mMenuObjects ~= nil then
    local cur = menu.mMenuObjects[menu.mCurrentMenuItem]
    if cur ~= nil and cur.mState == 0 then
      cur:setState(1)
    end
  end
end

function H.onConfirmQuit(result)
  Q.confirming = false
  if result == 1 then
    print("F1CE: Quit Game confirmed")
    os.exit()
  else
    print("F1CE: Quit Game cancelled")
    graph.pop()
  end
end

function H.quit()
  sfx.play(sfx.select)
  print("F1CE: Quit Game selected")
  H.restoreFocus()
  if gConfirm ~= nil and gConfirm.start ~= nil and localised ~= nil then
    Q.confirming = true
    local ok, err = pcall(function()
      local yesText = localised.string("MSC_YES")
      local noText = localised.string("MSC_NO")
      gConfirm.start(H.confirmMessage(), H.onConfirmQuit, yesText, noText, true)
    end)
    if ok then
      return
    end
    Q.confirming = false
    H.report(err)
  end
  os.exit()
end

-- the screen's own onSelect may act on the current item without calling Menu:userSelect (Quick Race and Grand Prix
-- Weekend, PreRace.lua: START RACE): take SELECT first. The screen is found on the call stack (its onMenuUp/onMenuDown
-- called Menu:moveSelection): the environment whose Menu is the menu moved, else the first one with an onSelect (a
-- level further up can be another screen's: wrapping that one left SELECT to the screen); returns the screen's env
function H.findScreen(menu)
  local first
  for level = 1, 12 do
    local ok, env = pcall(getfenv, level)
    if ok and type(env) == "table" and env ~= _G and type(rawget(env, "onSelect")) == "function" then
      if rawget(env, "Menu") == menu then
        return env
      end
      first = first or env
    end
  end
  return first
end

function H.hookScreen(env)
  if env == nil then
    return nil
  end
  local onSelect = rawget(env, "onSelect")
  if S.wrapped[env] ~= onSelect then
    local wrapped = function(state)
      if state == 1 and Q.focused and S.env == env and H.visible() and H.canShowQuit() then
        H.quit()
        return
      end
      return onSelect(state)
    end
    rawset(env, "onSelect", wrapped)
    S.wrapped[env] = wrapped
  end
  return env
end

function H.patchLifecycle(cls, isTextMenu)
  -- onActivate / onDeactivate live on ClassMenu (via __index), not directly on cls, so read without rawget
  local onActivate = cls.onActivate
  if onActivate ~= nil then
    cls.onActivate = function(self)
      H.unfocus()
      if isTextMenu and H.isMainMenu(self) then
        Q.onMainMenu = true
        S.mainMenu = self
      else
        Q.onMainMenu = false
        S.mainMenu = nil
      end
      return onActivate(self)
    end
  end
  local reactivate = cls.ReActivateMenu
  if reactivate ~= nil then
    cls.ReActivateMenu = function(self)
      H.unfocus()
      if isTextMenu and H.isMainMenu(self) then
        Q.onMainMenu = true
        S.mainMenu = self
      else
        Q.onMainMenu = false
        S.mainMenu = nil
      end
      return reactivate(self)
    end
  end
  local onDeactivate = cls.onDeactivate
  if onDeactivate ~= nil then
    cls.onDeactivate = function(self)
      if isTextMenu and (S.mainMenu == self or H.isMainMenu(self)) then
        Q.onMainMenu = false
        S.mainMenu = nil
        H.unfocus()
      end
      return onDeactivate(self)
    end
  end
end

-- Up/Down in a menu: true when the move was the button's (focus taken), false to let the menu move
function H.quitMove(self, dir)
  if Q.focused and (S.menu ~= self or not H.visible() or not H.canShowQuit()) then
    H.unfocus()
  end
  if not H.canShowQuit() or not H.isMainMenu(self) then
    return false
  end
  if dir == 0 or self.mMenuObjects == nil or self.mOutcomeSent == true then
    return false
  end
  if Q.focused then
    -- leave the button. The current item is still the one the button was taken from, its enlarged font and position
    -- untouched: on in the same direction is the menu's own move (it wraps to the other end), back re-highlights it
    -- without a move. updateItemHighlight shifts the current and previous items by relative offsets (MainMenu's
    -- enlarged font), so a move from any other item would leave labels displaced, more on every round trip.
    local back = (dir > 0) ~= (S.dir > 0)
    H.unfocus()
    if not back then
      return false
    end
    local cur = self.mMenuObjects[self.mCurrentMenuItem]
    if cur ~= nil and cur.mState == 0 then
      cur:setState(1)
    end
    self.mPreviousMenuItem = self.mCurrentMenuItem
    sfx.play(sfx.move)
    return true
  end
  if not H.visible() or not H.atEnd(self, dir) then
    return false
  end
  local cur = self.mMenuObjects[self.mCurrentMenuItem]
  if cur ~= nil and cur.mState == 1 then
    cur:setState(0)
  end
  -- as a real move does (screens animate from the previous item to the current one: MainMenu's picture)
  self.mPreviousMenuItem = self.mCurrentMenuItem
  Q.focused = true
  S.menu = self
  S.dir = dir
  H.setArrows(self, false)
  sfx.play(sfx.move)
  S.env = H.hookScreen(H.findScreen(self))
  return true
end

function H.patchMenu(cls, isTextMenu)
  local moveSelection = cls.moveSelection
  cls.moveSelection = function(self, dir)
    local ok, handled = pcall(H.quitMove, self, dir)
    if not ok then
      H.report(handled)
    elseif handled then
      return
    end
    return moveSelection(self, dir)
  end
  local userSelect = cls.userSelect
  if userSelect ~= nil then
    cls.userSelect = function(self)
      if Q.focused and S.menu == self and H.visible() and H.canShowQuit() then
        H.quit()
        return
      end
      return userSelect(self)
    end
  end
  -- config menus: left/right would change the row that was highlighted before the button took the focus
  local changeValue = rawget(cls, "changeValueOfSelection")
  if changeValue ~= nil then
    rawset(cls, "changeValueOfSelection", function(self, a, b)
      if Q.focused and S.menu == self then
        return
      end
      return changeValue(self, a, b)
    end)
  end
  -- track active menu so Quit Game only appears on the Main Menu
  H.patchLifecycle(cls, isTextMenu)
end

function H.drawArrow(sprite, x, y, w, h, mirrored)
  local d = gDimensionDefs
  sprite:rectangle(x, y, w, h)
  if mirrored then
    sprite:sts(d.SelectionArrowWST, d.MinST, -d.SelectionArrowWST, d.SelectionArrowHST)
  else
    sprite:sts(d.MinST, d.MinST, d.SelectionArrowWST, d.SelectionArrowHST)
  end
  sprite:draw()
end

-- made on the first draw, in the navigation bar's own callback (the game makes its pens and sprites in its scripts)
function H.makeResources()
  S.pen = pen(gFonts.Small)
  S.pen:scalex(1)
  S.pen:alignv(pen.alignbottom)
  S.pen:alignh(pen.aligncentre)
  S.pen:subpixels(true)
  S.pos = point(0, 0)
  S.text = H.label()
  S.arrowTexture = texture("Frontend/Textures/Selection_Arrows_half.pct")
  S.arrowTexture:wrapu(texture.clamp)
  S.arrowTexture:wrapv(texture.clamp)
  S.arrows = {sprite(), sprite(), sprite(), sprite()}
  local red = colour(255, 0, 0, 255)
  S.arrows[1]:texture(S.arrowTexture)
  S.arrows[2]:texture(S.arrowTexture)
  S.arrows[3]:texture(S.arrowTexture)
  S.arrows[4]:texture(S.arrowTexture)
  S.arrows[1]:colour(red)
  S.arrows[2]:colour(red)
  S.arrows[3]:colour(red)
  S.arrows[4]:colour(red)
end

function H.drawQuit(nb)
  Q.shown = H.now()
  if S.pen == nil then
    H.makeResources()
  end
  local d = gDimensionDefs
  local cx = d.screenWidth / 2
  local y = gLayoutDefs.okButY + d.navigationButtonOffsetY
  S.pos.x = cx
  S.pos.y = y
  S.penShadow.DrawShadow(S.text, nb.mTextColour, nb.mShadowColour, S.pen, S.pos)
  S.pen:position(S.pos)
  S.pen:colour(nb.mTextColour)
  S.pen:draw(S.text)
  if Q.focused then
    local w = d.selectionArrowWidth
    local h = d.selectionArrowHeight
    -- (y grows upwards: a rectangle's y is its bottom edge; centred on the capitals, as the menu's arrows)
    local half = S.pen:width(S.text) / 2
    local bottom = y + S.pen:height(gFonts.LetterAUniCode) / 2 - h / 2
    local step = w * 0.55
    local gap = 4
    H.drawArrow(S.arrows[1], cx - half - gap - w - step, bottom, w, h, false)
    H.drawArrow(S.arrows[2], cx - half - gap - w, bottom, w, h, false)
    H.drawArrow(S.arrows[3], cx + half + gap, bottom, w, h, true)
    H.drawArrow(S.arrows[4], cx + half + gap + step, bottom, w, h, true)
  end
end

function H.patchNavigation(env)
  local nb = rawget(env, "NavigationButtons")
  if nb == nil or Q.navPatched == tostring(nb) then
    return
  end
  Q.navPatched = tostring(nb)
  S.penShadow = rawget(env, "PenShadow")
  local onRender = nb.onRender
  nb.onRender = function(self)
    onRender(self)
    -- (the 3D preview screens, driver and team select, trophies, unlocks, hide the title and draw too little for
    -- F1CE_SCENE3D)
    local o = gNavBarOverride
    if H.canShowQuit() and o.mShowNavButtons and o.mShowTitle ~= false then
      if self.mButtons ~= nil and not S.broken and not os.getenv("F1CE_SCENE3D") then
        local ok, err = pcall(H.drawQuit, self)
        if not ok then
          S.broken = true
          H.report(err)
        end
      end
    end
  end
  print("F1CE: Quit Game added to the navigation bar (Main Menu only)")
end

-- "Unlock all classic cars and Jerez" (launcher: F1CE_UNLOCK_ALL). The menus ask game.reward_classiccar(n) (the
-- unlockable classic cars, n = 1..4: team select, pre-race, garage, Records) and game.reward_circuit(1) (Jerez:
-- circuit select, pre-race) whether a reward was earned; the answer is bits of the game state (+0x244 / +0x248,
-- 0x1FBEE8 / 0x1FBD60) set by the reward screens. Only the question is answered here, nothing is written: the
-- profile keeps its real progress and the reward screens still come when a reward is won. reward_circuit(2) is
-- asked too (pre-race) and has no track behind it.
-- game is a userdata whose functions are the fields of its metatable: they are replaced there (storing a field in
-- game itself faults in the engine, outside Lua's error handling).
if os.getenv("F1CE_UNLOCK_ALL") and type(getmetatable(game)) == "table" then
  if F1CEUnlockAll == nil then
    xmove("F1CEUnlockAll", {})
  end
  local U = F1CEUnlockAll
  local mt = getmetatable(game)
  local reward = rawget(mt, "reward_classiccar")
  if reward ~= nil and reward ~= U.classic then
    U.classic = function(n, set)
      if set == nil then
        return true
      end
      return reward(n, set)
    end
    rawset(mt, "reward_classiccar", U.classic)
    print("F1CE: classic cars unlocked")
  end
  local rewardCircuit = rawget(mt, "reward_circuit")
  if rewardCircuit ~= nil and rewardCircuit ~= U.circuit then
    U.circuit = function(n, set)
      if set == nil and n == 1 then
        return true
      end
      return rewardCircuit(n, set)
    end
    rawset(mt, "reward_circuit", U.circuit)
    print("F1CE: Jerez unlocked")
  end
end

-- "Races with classic cars" (launcher: F1CE_CLASSIC_RACES): the classic cars in Quick Race, each race a grid of the
-- player's classic car only (cars of different eras cannot race each other), the drivers the season's.
-- The classic cars are the team records after the num_teams() season teams, numclassiccars() of them (free ones,
-- then rewards). The menus list them only in Time Trial: PreRace.lua (Menu.generateTeams), the 3D team select's
-- activation and gCarRenderer.setForTeamSelect (its car models) add them when game.gamemode() ==
-- game.mode_testdrive. In Quick Race that question gets mode_testdrive from these builders only: armed by the
-- num_teams() the two screens call first (PreRace: while its team list is still empty, so not for generateDrivers,
-- whose Time Trial entry is the classic car's own driver), disarmed by the numclassiccars() that follows the
-- question; setForTeamSelect asks without num_teams and is wrapped. The classic cars' own rules stay
-- (game.teamIsClassic: no driving aids, ...).
-- The player drives a classic car as a season driver, as every Quick Race: the classic cars' drivers (Time Trial's)
-- have no helmet a race can load, and their records have placeholder names. So in Quick Race the team choices'
-- classic driver is not taken (the driver stays), PreRace's driver choice keeps a classic team (the team row picks
-- the car, the driver row the driver), and PreRace's activation, which puts Alonso in a classic team outside Time
-- Trial, is skipped when the player has a season driver. A player with none races as Alonso.
-- The grid (GridGenerator.lua randomGridRealistic, or the quick start's copy below) is stored with game.grid(i,
-- driver, team) and closed by game.entrantcount(n): with a classic player team every car is that team's, in the
-- order the game drew (the player last).
if os.getenv("F1CE_CLASSIC_RACES") and type(getmetatable(game)) == "table" then
  if F1CEClassicRaces == nil then
    xmove("F1CEClassicRaces", {entries = {}, wrapped = setmetatable({}, {__mode = "k"})})
  end
  local C = F1CEClassicRaces
  local mt = getmetatable(game)

  function C.quickRace()
    return C.gamemode() == game.mode_custom_race_1p
  end

  -- PreRace.lua or the 3D team select (TeamSelect.lua), by their own globals (the Menu class can be shared)
  function C.isPreRace(env)
    return rawget(env, "setTeam") ~= nil and rawget(env, "setDriver") ~= nil and rawget(env, "getTeam") ~= nil
  end
  function C.isTeamSelect(env)
    return type(rawget(env, "TeamSelect")) == "table" and type(rawget(env, "Menu")) == "table" and
           rawget(rawget(env, "Menu"), "mTeamSelect") ~= nil
  end

  -- the screen of the function that called the wrapper (pcall, this function and the wrapper come first)
  function C.listScreen()
    for level = 2, 5 do
      local ok, env = pcall(getfenv, level)
      if ok and type(env) == "table" and env ~= _G and (C.isPreRace(env) or C.isTeamSelect(env)) then
        return env
      end
    end
    return nil
  end

  -- PreRace's team list is being made (generateTeams empties it, then asks num_teams)
  function C.teamList(env)
    local menu = rawget(env, "Menu")
    local team = type(menu) == "table" and menu.mTeam
    return type(team) == "table" and type(team.mValueMappings) == "table" and next(team.mValueMappings) == nil
  end

  function C.seasonDriver(driver)
    for t = 1, C.num_teams() do
      local info = game.teaminfo(t)
      if info.driver1 == driver or info.driver2 == driver then
        return true
      end
    end
    return false
  end

  function C.classicDriver(driver)
    local info = game.driverinfo(driver)
    return info ~= nil and info.team ~= nil and game.teamIsClassic(info.team) == true
  end

  -- PreRace's driver choice: setDriver(driver, player) sets the driver's team too; a classic team stays
  function C.wrapSetDriver(env)
    local setDriver = rawget(env, "setDriver")
    if C.wrapped[env] == setDriver then
      return
    end
    local wrapped = function(driver, player)
      local current = game.playercurrent()
      game.playercurrent(player)
      local team = game.playerteam()
      game.playercurrent(current)
      setDriver(driver, player)
      if C.quickRace() and game.teamIsClassic(team) then
        game.playercurrent(player)
        game.playerteam(team)
        game.playercurrent(current)
      end
    end
    rawset(env, "setDriver", wrapped)
    C.wrapped[env] = wrapped
  end

  function C.classicGrid()
    return C.quickRace() and game.playercount() == 1 and game.teamIsClassic(game.playerteam())
  end

  function C.makeGrid(n)
    local team = game.playerteam()
    local player = game.playerdriver()
    if not C.seasonDriver(player) then
      player = "falonso"
      C.playerdriver(player)
    end
    local drivers = {}
    for i = 1, n do
      local d = C.entries[i]
      if d ~= nil and d ~= player then
        table.insert(drivers, d)
      end
    end
    while table.getn(drivers) > 21 do
      table.remove(drivers)
    end
    table.insert(drivers, player)
    for i = 1, table.getn(drivers) do
      C.grid(i, drivers[i], team)
    end
    C.entries = {}
    print("F1CE: classic race: " .. table.getn(drivers) .. " x " .. tostring(team) .. ", player " .. player)
    return table.getn(drivers)
  end

  if C.wrappers == nil then
    C.wrappers = {
      num_teams = function()
        if C.quickRace() then
          local env = C.listScreen()
          if env ~= nil and C.isPreRace(env) then
            C.wrapSetDriver(env)
            if not C.teamList(env) then
              env = nil
            end
          end
          if env ~= nil then
            C.armed = env
          end
        end
        return C.num_teams()
      end,
      numclassiccars = function()
        if C.listed ~= nil then
          C.keepDriver = C.isPreRace(C.listed)
        end
        C.armed = nil
        C.listed = nil
        return C.numclassiccars()
      end,
      gamemode = function(mode)
        if mode ~= nil then
          return C.gamemode(mode)
        end
        if C.force then
          return game.mode_testdrive
        end
        if C.armed ~= nil then
          local armed = C.armed
          C.armed = nil
          if C.listScreen() == armed then
            C.listed = armed
            return game.mode_testdrive
          end
        end
        local r = gCarRenderer
        if type(r) == "table" and type(rawget(r, "setForTeamSelect")) == "function" and
           rawget(r, "setForTeamSelect") ~= C.setForTeamSelect then
          local setFor = rawget(r, "setForTeamSelect")
          C.setForTeamSelect = function(self)
            C.force = C.quickRace()
            local ok, err = pcall(setFor, self)
            C.force = false
            if not ok then
              error(err)
            end
          end
          rawset(r, "setForTeamSelect", C.setForTeamSelect)
        end
        return C.gamemode()
      end,
      playerdriver = function(driver)
        if driver == nil then
          return C.playerdriver()
        end
        if C.quickRace() then
          local keep = C.keepDriver
          C.keepDriver = false
          if C.classicDriver(driver) then
            return
          end
          if keep and driver == "falonso" and game.teamIsClassic(game.playerteam()) and
             C.seasonDriver(C.playerdriver()) then
            return
          end
        end
        return C.playerdriver(driver)
      end,
      grid = function(i, driver, team)
        if driver ~= nil and C.classicGrid() then
          C.entries[i] = driver
        end
        if driver == nil then
          return C.grid(i)
        end
        return C.grid(i, driver, team)
      end,
      entrantcount = function(n)
        if n == nil then
          return C.entrantcount()
        end
        if C.classicGrid() then
          return C.entrantcount(C.makeGrid(n))
        end
        C.entries = {}
        return C.entrantcount(n)
      end,
    }
  end
  for name, wrapper in pairs(C.wrappers) do
    local f = rawget(mt, name)
    if f ~= nil and f ~= wrapper then
      C[name] = f
      rawset(mt, name, wrapper)
    end
  end
end

if gClassTextMenu ~= nil and Q.menuPatched ~= tostring(gClassTextMenu) then
  Q.menuPatched = tostring(gClassTextMenu)
  H.patchMenu(gClassTextMenu, true)
  print("F1CE: Quit Game added to the text menus (Main Menu only)")
end
-- the config menus (options: toggles and sliders) inherit from ClassMenu, not from gClassTextMenu
if gClassConfigMenu ~= nil and Q.configPatched ~= tostring(gClassConfigMenu) then
  Q.configPatched = tostring(gClassConfigMenu)
  H.patchMenu(gClassConfigMenu, false)
  print("F1CE: Quit Game config menu guard installed")
end
if gClassTextMenu ~= nil then
  H.patchNavigation(getfenv(gClassTextMenu.updateItemHighlight))
end

-- "START QUICK RACE" in the launcher (F1CE_QR_START, hle_quickrace.cpp): the game goes from its boot straight into a
-- Quick Race and waits on the race's Grid setup screen, as after START RACE in the Quick Race menu, without showing
-- the menus. What the menus would do:
--  - boot (the host covers the picture in black until the race loads): with no profile save the start below comes at
--    once, with the game's default settings; else the Press Start screen is skipped (graph.outcome "DoStartScreen" of
--    GameOrProfileMainSelector.lua becomes its first-boot "DoAutoLoadCheckPS3"; the launcher has made the chosen
--    profile the only one listed, so it is autoloaded), and the autoload's outcome "NoInGameAtBoot", which would show
--    the Main Menu, is replaced by the start (fallback: the Main Menu's activation);
--  - the start: Single Player > Quick Race set the game mode (mode_custom_race_1p) and the current player, PreRace.lua
--    the player count, the driver choice the player's driver and team; START RACE leads to GridGenerator.lua, whose GridSetup:gridSetup() makes
--    the Quick Race grid (randomGridRealistic, copied below: the screen's table is not reachable from here), clears
--    career mode and calls graph.finish(), which ends the front end and loads the race with the Quick Race settings
--    (the launcher's, written by hle_quickrace.cpp).
-- Once per game run: after F1CE_QR_STARTED the host answers F1CE_QR_START false, and the Quick Race menu shown after
-- the race is the player's.
if os.getenv("F1CE_QR_START") and type(graph) == "table" then
  if F1CEQuickStart == nil then
    xmove("F1CEQuickStart", {textPatched = ""})
  end
  local A = F1CEQuickStart

  local outcome = rawget(graph, "outcome")
  if outcome ~= nil and outcome ~= A.outcome then
    A.outcome = function(name)
      if name == "DoStartScreen" and os.getenv("F1CE_QR_START") then
        if os.getenv("F1CE_QR_NOPROFILE") then
          print("F1CE: quick start: no profile, the game's default settings")
          local ok, err = pcall(A.start)
          if ok then
            return
          end
          print("F1CE: quick start error: " .. tostring(err))
        end
        print("F1CE: quick start: Press Start skipped")
        return outcome("DoAutoLoadCheckPS3")
      end
      -- the profile autoload's end (MemoryCardPortal), which would show the Main Menu
      if name == "NoInGameAtBoot" and os.getenv("F1CE_QR_START") then
        local ok, err = pcall(A.start)
        if ok then
          return
        end
        print("F1CE: quick start error: " .. tostring(err))
      end
      return outcome(name)
    end
    rawset(graph, "outcome", A.outcome)
  end

  -- GridGenerator.lua GridSetup.groupindex / randomPositonRealistic / randomGridGenerator / sortGrid
  A.groupindex = {1, 1, 1, 1, 1, 1, 3, 3, 2, 2, 2, 2, 3, 3, 2, 2, 4, 4, 4, 4, 4, 4}
  function A.position(team, seat)
    return 200 * A.groupindex[2 * team - 2 + seat] + math.random(200)
  end
  function A.grid()
    local grid = {}
    local players = game.playercount()
    math.randomseed(os.time())
    for team = 1, game.num_teams() do
      local info = game.teaminfo(team)
      local p1 = A.position(team, 1)
      local p2 = A.position(team, 2)
      for player = 1, players do
        game.playercurrent(player)
        local driver = game.playerdriver()
        if info.driver1 == driver then
          p1 = 1000 + player
        elseif info.driver2 == driver then
          p2 = 1000 + player
        end
      end
      table.insert(grid, {info.driver1, info.name, p1})
      table.insert(grid, {info.driver2, info.name, p2})
    end
    table.sort(grid, function(a, b) return a[3] < b[3] end)
    local n = table.getn(grid)
    for i = 1, n do
      game.grid(i, grid[i][1], grid[i][2])
    end
    game.playercurrent(1)
    game.entrantcount(n)
  end

  -- the launcher's driver (else the profile's; no profile: the first team's first driver) with their team in the live
  -- team list (season packs), as GridGenerator.lua sets a demonstration's player
  function A.driver()
    local want = os.getenv("F1CE_QR_DRIVER")
    local first
    for team = 1, game.num_teams() do
      local info = game.teaminfo(team)
      first = first or info
      if want and (info.driver1 == want or info.driver2 == want) then
        game.playerdriver(want)
        game.playerteam(info.name)
        return
      end
    end
    if want then
      -- (with classic races: a classic car's driver, its team after the season teams)
    if want and os.getenv("F1CE_CLASSIC_RACES") then
      local n = game.num_teams()
      for team = n + 1, n + game.numclassiccars() do
        local info = game.teaminfo(team)
        if info.driver1 == want then
          game.playerdriver(want)
          game.playerteam(info.name)
          return
        end
      end
    end
    print("F1CE: quick start: driver " .. want .. " is in no team, the profile's driver races")
    end
    local current = game.playerdriver()
    if (current == nil or current == "") and first ~= nil then
      game.playerdriver(first.driver1)
      game.playerteam(first.name)
    end
  end

  function A.start()
    os.getenv("F1CE_QR_STARTED")
    game.gamemode(game.mode_custom_race_1p)
    game.playercurrent(1)
    game.playercount(1)
    A.driver()
    A.grid()
    game.career_mode(false)
    print("F1CE: quick start: race loading (track " .. tostring(game.track()) .. ", " .. tostring(game.playerdriver()) .. ")")
    graph.finish()
  end

  if gClassTextMenu ~= nil and A.textPatched ~= tostring(gClassTextMenu) then
    A.textPatched = tostring(gClassTextMenu)
    local onActivate = gClassTextMenu.onActivate
    gClassTextMenu.onActivate = function(self)
      local r = onActivate(self)
      if os.getenv("F1CE_QR_START") and H.isMainMenu(self) then
        local ok, err = pcall(A.start)
        if not ok then
          print("F1CE: quick start error: " .. tostring(err))
        end
      end
      return r
    end
  end
end
)LUA";

const bool g_log = getenv("F1CE_LUA_LOG") != nullptr;
const bool g_print = [] {
    const char* e = getenv("F1CE_LUA_PRINT");
    return e && *e && *e != '0';
}();

std::string patch_source() {
    if (const char* path = getenv("F1CE_LUA_PATCH")) {
        std::ifstream f(path, std::ios::binary);
        if (f) {
            std::stringstream ss;
            ss << f.rdbuf();
            LOG_I("frontend: Lua patch from %s", path);
            return ss.str();
        }
        LOG_W("F1CE_LUA_PATCH: cannot read %s", path);
    }
    return kPatch;
}

// Calls guest code at addr (not an OPD) and leaves the caller's registers as they were.
u64 call_code(PPUContext& c, u32 addr, std::initializer_list<u64> args) {
    const PPUContext saved = c;
    int i = 0;
    for (u64 a : args) c.r[3 + i++] = a;
    c.r[2] = kToc;
    call_indirect(c, addr);
    const u64 r = c.r[3];
    c = saved;
    return r;
}

u32 guest_string(const std::string& s) {
    const u32 ea = mem::alloc((u32)s.size() + 1);
    memcpy(gmem(ea), s.data(), s.size());
    st8(ea + (u32)s.size(), 0);
    return ea;
}

std::string chunk_name(PPUContext& c) {
    // 0x7521C keeps its name argument (u32 length, u32 string, also the chunk name given to lua_load) at r1 + 280
    const u32 len = ld32((u32)c.r[1] + 280), name = ld32((u32)c.r[1] + 284);
    return name ? gstr(name, len < 256 ? len : 256) : std::string();
}

// Runs src in state L: compile errors and runtime errors are logged and leave the stack as it was.
void run_lua(PPUContext& c, u32 L, const std::string& src, const char* what) {
    static u32 name_ea = guest_string("=f1ce_frontend");
    static u32 buf = 0, cap = 0;   // the HLE heap has no free: one buffer, grown when needed
    if (src.size() + 1 > cap) {
        cap = (u32)src.size() + 1024;
        buf = mem::alloc(cap);
    }
    memcpy(gmem(buf), src.data(), src.size());
    st8(buf + (u32)src.size(), 0);
    // (by index: running the patch can reallocate the thread's stack, so a saved L->top would point into the old one)
    const u64 top = call_code(c, kLuaGetTop, {L});
    u64 status = call_code(c, kLuaLoadBuffer, {L, buf, src.size(), name_ea});
    if (status == 0) status = call_code(c, kLuaPcall, {L, 0, 0, 0});
    if (status != 0) {
        const u32 msg = (u32)call_code(c, kLuaToString, {L, (u64)(s64)-1});
        LOG_W("frontend: Lua patch failed after %s (%llu): %s", what, (unsigned long long)status,
              msg ? gstr(msg, 1024).c_str() : "?");
    }
    call_code(c, kLuaSetTop, {L, top});
}
}  // namespace

// probe at 0x7534C: lua_load of a script returned (r3 status, r26 run it)
void lua_script_loaded(PPUContext& c) {
    if (g_log) LOG_I("frontend: script %s loaded (status %d, run %d)", chunk_name(c).c_str(), (int)c.r[3], (int)c.r[26]);
}

// probe at 0x75428: a script loaded by 0x7521C has run (r27 = lua_State)
void lua_script_ran(PPUContext& c) {
    static const std::string patch = patch_source();
    if (patch.find_first_not_of(" \r\n") == std::string::npos) return;
    const std::string name = chunk_name(c);
    std::string esc;
    for (char ch : name) {
        if (ch == '\\' || ch == '"') esc += '\\';
        esc += ch;
    }
    run_lua(c, (u32)c.r[27], "F1CE_CHUNK = \"" + esc + "\"\n" + patch, name.c_str());
}

// Lua errors unwind with the guest's setjmp/longjmp (0x668C54/0x668D78), which translated code cannot do: longjmp
// would return to its caller. The game's scripts never raise an error, but a protected call has to work for the
// patch (and makes script errors survivable), so the two ends of Lua's error handling run on host exceptions.
namespace {
struct LuaError { u32 jmp; };
}
// 0x58DE18 luaD_rawrunprotected(L, f, ud): runs f(L, ud) with a struct lua_longjmp (previous +0, jmp_buf +4,
// status +548) linked at L + 80; returns its status
bool lua_rawrunprotected_hook(PPUContext& c) {
    const PPUContext entry = c;
    const u32 L = (u32)c.r[3], f = (u32)c.r[4], sp = (u32)c.r[1] - 0x2A0, lj = sp + 0x70;
    st64(sp, c.r[1]);   // the frame the original allocates (back chain)
    st32(lj, ld32(L + 80));
    st32(lj + 548, 0);
    st32(L + 80, lj);
    c.r[1] = sp;
    c.r[3] = L;
    c.r[4] = entry.r[5];
    c.r[2] = ld32(f + 4);
    try {
        call_indirect(c, ld32(f));
    } catch (const LuaError& e) {
        if (e.jmp != lj) throw;
    }
    const u32 status = ld32(lj + 548);
    c = entry;
    st32(L + 80, ld32(lj));
    c.r[3] = (u64)(s64)(s32)status;
    return true;
}
// 0x58DDA4 luaD_throw(L, errcode)
bool lua_throw_hook(PPUContext& c) {
    const u32 jmp = ld32((u32)c.r[3] + 80);
    if (!jmp) {   // unprotected: the original calls the panic function and exits
        const u32 msg = (u32)call_code(c, kLuaToString, {c.r[3], (u64)(s64)-1});
        LOG_E("frontend: unprotected Lua error, the game exits: %s", msg ? gstr(msg, 1024).c_str() : "?");
        return false;
    }
    st32(jmp + 548, (u32)c.r[4]);
    throw LuaError{jmp};
}

// 0x5A9120 os.exit
bool lua_os_exit_hook(PPUContext& c) {
    LOG_I("frontend: Quit Game");
    host::request_quit();
    c.r[3] = 0;
    return true;
}

// 0x5A8EF0 os.getenv (never called by the game's scripts): os.getenv("F1CE_SCENE3D") is true while the frame shown
// is a 3D scene (garage, race, pause menus: >= 800 draws), where the patch keeps the button away;
// os.getenv("F1CE_UNLOCK_ALL") and ("F1CE_CLASSIC_RACES") are launcher options; F1CE_QR_*: the launcher's START QUICK RACE (hle_quickrace.cpp,
// some answer a string: lua_pushstring 0x5898FC, as the original os.getenv does)
bool quick_start_getenv(const std::string& name, bool& value, std::string& text);   // hle_quickrace.cpp
bool lua_os_getenv_hook(PPUContext& c) {
    static const bool unlock_all = [] {
        const char* e = getenv("F1CE_UNLOCK_ALL");
        return e && *e && *e != '0';
    }();
    static const bool classic_races = [] {
        const char* e = getenv("F1CE_CLASSIC_RACES");
        return e && *e && *e != '0';
    }();
    const u32 L = (u32)c.r[3];
    const u32 s = (u32)call_code(c, kLuaToString, {L, 1});
    if (!s) return false;
    const std::string name = gstr(s, 64);
    bool value;
    std::string text;
    if (name == "F1CE_SCENE3D") value = rsx::g_last_frame_draws >= 800;
    else if (name == "F1CE_UNLOCK_ALL") value = unlock_all;
    else if (name == "F1CE_CLASSIC_RACES") value = classic_races;
    else if (!quick_start_getenv(name, value, text)) return false;
    if (!text.empty()) {
        static std::string last;
        static u32 ea = 0;   // (the HLE heap has no free: one copy per distinct answer)
        if (text != last) ea = guest_string(last = text);
        call_code(c, kLuaPushString, {L, ea});
        c.r[3] = 1;
        return true;
    }
    const u32 top = ld32(L + 8);   // a C function always has room for its results
    st32(top, 1);                  // LUA_TBOOLEAN
    st32(top + 4, value ? 1 : 0);
    st32(L + 8, top + 8);
    c.r[3] = 1;
    return true;
}

// 0x5A566C print
bool lua_print_hook(PPUContext& c) {
    if (!g_print) return false;
    const u32 L = (u32)c.r[3];
    const int n = (int)(s32)call_code(c, kLuaGetTop, {L});
    std::string line;
    for (int i = 1; i <= n; i++) {
        const u32 s = (u32)call_code(c, kLuaToString, {L, (u64)i});
        if (i > 1) line += '\t';
        line += s ? gstr(s, 2048) : "?";
    }
    while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.pop_back();
    LOG_I("lua: %s", line.c_str());
    c.r[3] = 0;
    return true;
}

// 0x585A54(size, align): Lua fixed-pool allocator init.
// When resuming a mid-race Championship/Season save directly from the Main Menu (0x24D870),
// both the Main Menu Lua VM (including kPatch) and the in-game HUD/Pause Lua VM share this
// fixed pool. Stock 2.0-2.5 MB can run out of memory on heavier tracks (e.g. Silverstone,
// Nurburgring), causing luaM_realloc_ (0x586BA8) to return NULL -> memcpy (0x4DD724) fault.
bool lua_pool_hook(PPUContext& c) {
    if (g_online_image) return false;
    const u32 sz = (u32)c.r[3];
    if (sz > 0 && sz < 0x500000u) {
        c.r[3] = 0x500000u;
        LOG_I("frontend: expanded Lua memory pool 0x%x -> 0x500000", sz);
    }
    return false;
}
