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
// F1CE_LUA_PATCH=<file> replaces kPatch, F1CE_LUA_SETTINGS_PATCH=<file> kSettingsPatch (development); F1CE_LUA_LOG=1
// logs every script load.
// Hooks and probes in tools/recomp.py.
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <string>

#include "buttons.h"
#include "host.h"
#include "kernel.h"
#include "photo.h"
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
      S.activeMenu = self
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
      if S.activeMenu == self then
        S.activeMenu = nil
      end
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

-- the controller in use changed: its name (localised_text_hook) in the title and in the menu that show it
function H.renamePad()
  local key = "MEN_CON_WIRELESS"
  local old, new = S.padName, localised.string(key)
  S.padName = new
  if old == nil or old == new then
    return
  end
  if gNavigationTitle ~= nil and gNavigationTitle.title == old then
    gNavigationTitle.setText(key, 0.2)
  end
  local rows = S.activeMenu ~= nil and S.activeMenu.mMenuObjects or {}
  for i = 1, table.getn(rows) do
    if rows[i].mTitle == key then
      rows[i].mLTitle = new
    end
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
    if os.getenv("F1CE_PAD_CHANGED") or S.padName == nil then
      local ok, err = pcall(H.renamePad)
      if not ok then
        S.padName = ""
        H.report(err)
      end
    end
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

-- "Unlock all classic cars and Jerez" (launcher: F1CE_UNLOCK_ALL) + extra reward circuit slot 20 when entities.bin
-- has 20+ tracks (F1CE_EXTRA_CIRCUIT). The menus ask game.reward_classiccar(n) (the unlockable classic cars, n = 1..4:
-- team select, pre-race, garage, Records) and game.reward_circuit(n) (n = 1: Jerez, n = 2: 20th track in PreRace)
-- whether a reward was earned; the answer is bits of the game state (+0x244 / +0x248, 0x1FBEE8 / 0x1FBD60) set by the
-- reward screens. Only the question is answered here, nothing is written: the profile keeps its real progress and the
-- reward screens still come when a reward is won. With stock 19 tracks, reward_circuit(2) keeps its stock behavior.
-- game is a userdata whose functions are the fields of its metatable: they are replaced there (storing a field in
-- game itself faults in the engine, outside Lua's error handling).
do
  local unlockAll = os.getenv("F1CE_UNLOCK_ALL")
  local extraCircuit = os.getenv("F1CE_EXTRA_CIRCUIT")
  if (unlockAll or extraCircuit) and type(getmetatable(game)) == "table" then
    if F1CEUnlockAll == nil then
      xmove("F1CEUnlockAll", {})
    end
    local U = F1CEUnlockAll
    local mt = getmetatable(game)
    if unlockAll then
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
    end
    local rewardCircuit = rawget(mt, "reward_circuit")
    if rewardCircuit ~= nil and rewardCircuit ~= U.circuit then
      U.circuit = function(n, set)
        if set == nil then
          if unlockAll and n == 1 then
            return true
          end
          if n == 2 and os.getenv("F1CE_EXTRA_CIRCUIT") then
            return true
          end
        end
        return rewardCircuit(n, set)
      end
      rawset(mt, "reward_circuit", U.circuit)
      if unlockAll and extraCircuit then
        print("F1CE: Jerez and extra reward circuit (slot 20) unlocked")
      elseif unlockAll then
        print("F1CE: Jerez unlocked")
      else
        print("F1CE: extra reward circuit (slot 20) unlocked")
      end
    end
  end
end

-- Season packs and the career's team logos: Career/Recruitment/Offer.lua (the job offer's TeamLogos/Big/<id>.pct) and
-- Include/ClassPDA.lua (the career menu's PDA: TeamLogos/Small/<id>.pct, backdrop PDA_Backdrop_<id>_<status>) make
-- Lookup = the 2006 full team names -> team id, then index it with the team's full name (job:GetClient(),
-- player.GetTeam()). A pack's full name ("ING Renault F1 Team") is not in it, and the concatenation with nil ends the
-- game (screen code runs unprotected). Both call platform.IsPS3() between making Lookup and using it: that call gives
-- the caller's Lookup a fallback, the id of the record with that full name (os.getenv "F1CE_TEAM_ID <name>"); packs
-- keep the ids, which name the logo files.
if F1CETeamLogos == nil then
  xmove("F1CETeamLogos", {})
end
do
  local T = F1CETeamLogos
  local fns = platform
  if type(fns) ~= "table" then
    fns = getmetatable(platform)
  end
  local isPS3 = type(fns) == "table" and rawget(fns, "IsPS3")
  if type(isPS3) == "function" and isPS3 ~= T.isPS3 then
    local fallback = {__index = function(t, name)
      local id = nil
      if type(name) == "string" then
        id = os.getenv("F1CE_TEAM_ID " .. name)
      end
      if id ~= nil then
        rawset(t, name, id)
      end
      return id
    end}
    T.isPS3 = function()
      -- (the caller is level 3 here: pcall is level 1, this function 2)
      for level = 3, 4 do
        local ok, env = pcall(getfenv, level)
        local lookup = ok and type(env) == "table" and rawget(env, "Lookup")
        if type(lookup) == "table" then
          if getmetatable(lookup) == nil then
            setmetatable(lookup, fallback)
          end
          break
        end
      end
      return isPS3()
    end
    rawset(fns, "IsPS3", T.isPS3)
    print("F1CE: team logo names from the database")
  end
end

-- Dynamic extra tracks (slots 20..N when entities.bin has > 19 tracks): populate CircuitSelect's mTrackNames[20..N]
-- and fallback mTrackMovieNames[20..N] from game.trackinfo(i).name, and deduplicate mTrackSelect.mValueMappings.
-- Numeric 18.0 -> N guards across Offline.luc and PauseMenu/CustomRace1P.luc are patched in lua_script_pre_load.
if os.getenv("F1CE_EXTRA_TRACKS") and ClassConfigMenu ~= nil then
  if F1CEExtraTracks == nil then
    xmove("F1CEExtraTracks", {wrappedInit = false, wrappedAct = false})
  end
  local X = F1CEExtraTracks
  if not X.wrappedInit and type(ClassConfigMenu.onInit) == "function" then
    local origInit = ClassConfigMenu.onInit
    ClassConfigMenu.onInit = function(self)
      local r = origInit(self)
      if type(self.mTrackNames) == "table" and game ~= nil and game.trackinfo ~= nil then
        local n = game.trackinfo()
        if type(n) == "number" and n > 19 then
          for i = 20, n do
            if self.mTrackNames[i] == nil then
              local info = game.trackinfo(i)
              if info ~= nil and info.name ~= nil then
                self.mTrackNames[i] = info.name
              end
            end
            if type(self.mTrackMovieNames) == "table" and self.mTrackMovieNames[i] == nil then
              self.mTrackMovieNames[i] = self.mTrackMovieNames[19]
            end
          end
        end
      end
      return r
    end
    X.wrappedInit = true
  end
  if not X.wrappedAct and type(ClassConfigMenu.onActivate) == "function" then
    local origAct = ClassConfigMenu.onActivate
    ClassConfigMenu.onActivate = function(self)
      local r = origAct(self)
      local ts = self.mTrackSelect
      if type(ts) == "table" and type(ts.mValueMappings) == "table" then
        local seen = {}
        local out = {}
        for _, e in ipairs(ts.mValueMappings) do
          local id = type(e) == "table" and e[2] or nil
          if id == nil or not seen[id] then
            if id ~= nil then
              seen[id] = true
            end
            table.insert(out, e)
          end
        end
        ts.mValueMappings = out
      end
      return r
    end
    X.wrappedAct = true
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

-- The Display Settings rows (kSettingsPatch, hle_frontend.cpp): a chunk of its own, run by the host once the menu
-- classes are there to patch (os.getenv("F1CE_SETTINGS_PATCH")), not after every script like this one: its texts
-- would make each of those runs allocate a large chunk, and the Lua heap (a fixed pool, no collection when it is
-- full) ran out.
if (gClassConfigMenu ~= nil and Q.settingsPatched ~= tostring(gClassConfigMenu)) or
   (gClassPauseMenu ~= nil and Q.pausePatched ~= tostring(gClassPauseMenu)) then
  os.getenv("F1CE_SETTINGS_PATCH")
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

// The Display Settings rows (see kPatch: run once the menu classes are there to patch, by os.getenv("F1CE_SETTINGS_PATCH")).
const char kSettingsPatch[] = R"LUA(
local Q = F1CEQuit
local S = Q.state()
-- Launcher settings in the game's own menus. Options > Display Settings (Options/DisplaySettings.lua, a ClassConfigMenu
-- titled MEN_DS) gets INTERNAL RESOLUTION, GRAPHICS PRESET, ANTI-ALIASING and RENDERER as its first rows, then
-- ADVANCED SETTINGS, which shows the launcher's other video options in the same screen: select on it puts their rows
-- in place of the screen's (G.showPage), select or back there puts the screen's back. The rows are toggle rows like the
-- screen's own: left/right call their setGetFunction at once, and leaving the screen asks to keep or revert the changes
-- (gNavigationButtons setConfirmRevert: hasChanged / revert, row by row; the menu's revertValues and getNumChanged also
-- go over the page not shown). Values go to the host as the launcher's (hle_settings.cpp): os.getenv("F1CE_GET:<key>")
-- reads one (false: it cannot change in this run, the row is left out), os.getenv("F1CE_SET:<key>=<value>") applies it
-- and saves it in the launcher's ini; DEFAULT is the launcher's default choice. The preset row shows the preset the
-- current values match (CUSTOM otherwise), so it follows the rows of its options and the other way round. Rows marked
-- restart are saved for the next start only (renderer, GPU...), as their help says.
-- The screen rebuilds its rows (mMenuObjects, mHelpText) in customActivate (pauseCustomActivate in the race pause
-- menu, which runs the same script) and then calls onActivate, which the config menus take from gClassConfigMenu and
-- the pause menu's dialog from gClassPauseMenu.onPauseActivate: the rows are put in there. Their texts go through
-- localised.string like the game's keys, which answers a string it has no entry for with the string itself: they are
-- given as the text to show, in the language of game.language() (G.text). The row objects delegate to
-- gClassConfigMenuToggleItem, as the game's ClassConfigMenuToggleItem() does.
-- The screen has no scroll frame (Driving Aids has one, built by its script) and shows 8 rows (10 in the race pause
-- menu's dialog, as its Screen Layout): with more, those are shown, sliding to follow the selection (G.layout, from the
-- menu's updateItemHighlight, which every selection move and ReActivateMenu end with), with the game's scroll bar
-- beside them (G.makeBar).
-- Select and back are the screen script's globals onSelect / onBack / onDeSelect (its P1Select... call them by name),
-- wrapped in that script's globals table (getfenv of the menu's customActivate).
local G = {}
-- words of several rows
G.W = {
  orig = {en = "ORIGINAL", it = "ORIGINALE", fi = "ALKUPERAINEN"},
  on = {en = "ON", de = "AN", fr = "ACTIVE", it = "ATTIVO", es = "ACTIVADO", fi = "PAALLA", pt = "LIGADO"},
  off = {en = "OFF", de = "AUS", fr = "DESACTIVE", it = "DISATTIVATO", es = "DESACTIVADO", fi = "POIS", pt = "DESLIGADO"},
  low = {en = "LOW", de = "NIEDRIG", fr = "BASSE", it = "BASSA", es = "BAJA", fi = "MATALA", pt = "BAIXA"},
  medium = {en = "MEDIUM", de = "MITTEL", fr = "MOYENNE", it = "MEDIA", es = "MEDIA", fi = "KESKITASO", pt = "MEDIA"},
  high = {en = "HIGH", de = "HOCH", fr = "HAUTE", it = "ALTA", es = "ALTA", fi = "KORKEA", pt = "ALTA"},
  internal = {en = "INTERNAL RES.", de = "INTERNE AUFL.", fr = "RES. INTERNE", it = "RIS. INTERNA", es = "RES. INTERNA",
              fi = "SIS. RESOLUUTIO", pt = "RES. INTERNA"},
  auto = {en = "AUTOMATIC", de = "AUTOMATISCH", fr = "AUTOMATIQUE", it = "AUTOMATICA", es = "AUTOMATICA",
          fi = "AUTOMAATTINEN", pt = "AUTOMATICA"},
  near = {en = "NEAR", de = "NAH", fr = "PROCHE", it = "VICINA", es = "CERCA", fi = "LAHELLA", pt = "PERTO"},
  far = {en = "FAR", de = "WEIT", fr = "LOIN", it = "LONTANA", es = "LEJOS", fi = "KAUKANA", pt = "LONGE"},
  veryFar = {en = "VERY FAR", de = "SEHR WEIT", fr = "TRES LOIN", it = "MOLTO LONTANA", es = "MUY LEJOS",
             fi = "HYVIN KAUKANA", pt = "MUITO LONGE"},
  lod0 = {en = "LOD0 ONLY", de = "NUR LOD0", fr = "LOD0 SEUL", it = "SOLO LOD0", es = "SOLO LOD0", fi = "VAIN LOD0",
          pt = "SO LOD0"},
  balanced = {en = "BALANCED", de = "AUSGEWOGEN", fr = "EQUILIBRE", it = "BILANCIATA", es = "EQUILIBRADA",
              fi = "TASAPAINO", pt = "EQUILIBRADA"},
  bright = {en = "BRIGHT", de = "HELL", fr = "LUMINEUX", it = "LUMINOSA", es = "BRILLANTE", fi = "KIRKAS",
            pt = "BRILHANTE"},
  custom = {en = "CUSTOM", de = "EIGENE", fr = "PERSO", it = "PERSONALIZZATA", es = "PERSONALIZADA", fi = "OMA",
            pt = "PERSONALIZADA"},
  adaptive = {en = "ADAPTIVE", de = "ADAPTIV", fr = "ADAPTATIVE", it = "ADATTIVA", es = "ADAPTATIVA", fi = "MUKAUTUVA",
              pt = "ADAPTATIVA"},
  none = {en = "NONE", de = "KEINE", fr = "AUCUNE", it = "NESSUNO", es = "NINGUNO", fi = "EI RAJAA", pt = "NENHUM"},
  live = {en = "LIVE", de = "DYNAMISCH", fr = "DYNAMIQUES", it = "DINAMICI", es = "DINAMICOS", fi = "DYNAAMISET",
          pt = "DINAMICOS"},
  static = {en = "STATIC", de = "STATISCH", fr = "STATIQUES", it = "STATICI", es = "ESTATICOS", fi = "STAATTISET",
            pt = "ESTATICOS"},
  everyFrame = {en = "EVERY FRAME", de = "JEDES BILD", fr = "CHAQUE IMAGE", it = "OGNI FOTOGRAMMA",
                es = "CADA FOTOGRAMA", fi = "JOKA KUVA", pt = "CADA QUADRO"},
  restartTag = {en = "(RESTART GAME)", de = "(NEUSTART)", fr = "(REDEMARRER LE JEU)", it = "(RIAVVIA IL GIOCO)",
                es = "(REINICIAR JUEGO)", fi = "(KAYNNISTA UUDELLEEN)", pt = "(REINICIAR JOGO)"},
  restart = {en = " Applies the next time the game starts.", de = " Gilt ab dem naechsten Spielstart.",
             fr = " Prend effet au prochain lancement du jeu.", it = " Ha effetto al prossimo avvio del gioco.",
             es = " Se aplica la proxima vez que se inicie el juego.",
             fi = " Tulee voimaan, kun peli kaynnistetaan seuraavan kerran.",
             pt = " Aplica-se na proxima vez que o jogo iniciar."},
}
-- "<label> (ORIGINAL)"
function G.o(label)
  return {cat = {label, " (", G.W.orig, ")"}}
end
G.onOff = {{G.o(G.W.on), "DEFAULT"}, {"VAR_OFF", "0"}}   -- (VAR_OFF, VAR_ON: the game's own OFF / ON)
G.toggle = {{"VAR_OFF", "0"}, {"VAR_ON", "1"}}

-- page main: Display Settings; page adv: Advanced Settings
G.specs = {
  {key = "F1CE_SCALE", page = "main",
   title = {en = "INTERNAL RESOLUTION", de = "INTERNE AUFLOESUNG", fr = "RESOLUTION INTERNE", it = "RISOLUZIONE INTERNA",
            es = "RESOLUCION INTERNA", fi = "SISAINEN RESOLUUTIO", pt = "RESOLUCAO INTERNA"},
   help = {en = "The resolution the game renders at. 1280x720 is the original.",
           de = "Die Aufloesung, in der das Spiel rendert. 1280x720 ist das Original.",
           fr = "La resolution de rendu du jeu. 1280x720 est l'originale.",
           it = "La risoluzione a cui il gioco viene renderizzato. 1280x720 e' l'originale.",
           es = "La resolucion a la que se renderiza el juego. 1280x720 es la original.",
           fi = "Resoluutio, jolla peli piirretaan. 1280x720 on alkuperainen.",
           pt = "A resolucao em que o jogo e renderizado. 1280x720 e a original."},
   choices = {{"904x565", "904x565"}, {"1280x720", "1"}, {"1280x800", "1280x800"}, {"1440x900", "1440x900"},
              {"1920x1080", "1.5"}, {"2560x1080", "2560x1080"}, {"2560x1440", "2"}, {"3440x1440", "3440x1440"},
              {"3840x1080", "3840x1080"}, {"3840x2160", "3"}, {"5120x1440", "5120x1440"}, {"5120x2880", "4"}}},
  {key = "preset", page = "main",
   title = {en = "GRAPHICS PRESET", de = "GRAFIKQUALITAET", fr = "QUALITE GRAPHIQUE", it = "QUALITA GRAFICA",
            es = "CALIDAD GRAFICA", fi = "GRAFIIKAN LAATU", pt = "QUALIDADE GRAFICA"},
   help = {en = "Sets anti-aliasing, shadows, reflections, textures, car detail, motion blur and heat haze at once.",
           de = "Stellt Kantenglaettung, Schatten, Spiegelungen, Texturen, Fahrzeugdetails und Effekte auf einmal ein.",
           fr = "Regle anticrenelage, ombres, reflets, textures, details des voitures et effets en une fois.",
           it = "Imposta insieme anti-aliasing, ombre, riflessi, texture, dettaglio delle auto ed effetti.",
           es = "Ajusta a la vez antialiasing, sombras, reflejos, texturas, detalle de los coches y efectos.",
           fi = "Asettaa kerralla reunanpehmennyksen, varjot, heijastukset, tekstuurit, autojen tarkkuuden ja efektit.",
           pt = "Ajusta de uma vez anti-serrilhado, sombras, reflexos, texturas, detalhe dos carros e efeitos."},
   choices = {{G.W.orig, "original"}, {G.W.low, "low"}, {G.W.medium, "medium"}, {G.W.high, "high"},
              {G.W.custom, "custom"}}},
  {key = "F1CE_MSAA", page = "main",
   title = {en = "ANTI-ALIASING", de = "KANTENGLAETTUNG", fr = "ANTICRENELAGE", es = "ANTIALIASING",
            fi = "REUNANPEHMENNYS", pt = "ANTI-SERRILHADO"},
   help = {en = "Smooths the edges of the 3D scene. 4X is the original, off is the lightest on the GPU.",
           de = "Glaettet die Kanten der 3D-Szene. 4X ist das Original, aus schont die Grafikkarte am meisten.",
           fr = "Lisse les bords de la scene 3D. 4X est l'original, desactive est le plus leger pour le GPU.",
           it = "Smussa i bordi della scena 3D. 4X e' l'originale, disattivato e' il piu' leggero per la GPU.",
           es = "Suaviza los bordes de la escena 3D. 4X es el original, desactivado es lo mas ligero para la GPU.",
           fi = "Pehmentaa 3D-kuvan reunat. 4X on alkuperainen, pois paalta kuormittaa naytonohjainta vahiten.",
           pt = "Suaviza as bordas da cena 3D. 4X e o original, desligado e o mais leve para a GPU."},
   choices = {{"VAR_OFF", "1"}, {"2X", "2"}, {"4X", "4"}, {"8X", "8"}}},
  {key = "F1CE_RENDERER", page = "main", restart = true,
   title = {en = "RENDERER", fr = "MOTEUR DE RENDU", es = "RENDERIZADOR", fi = "RENDEROIJA", pt = "RENDERIZADOR"},
   help = {en = "Vulkan or OpenGL.", de = "Vulkan oder OpenGL.", fr = "Vulkan ou OpenGL.", it = "Vulkan o OpenGL.",
           es = "Vulkan u OpenGL.", fi = "Vulkan tai OpenGL.", pt = "Vulkan ou OpenGL."},
   choices = {{"VULKAN", "DEFAULT"}, {"OPENGL", "opengl"}}},
  {key = "ADVANCED", page = "main", link = true,
   title = {en = "ADVANCED SETTINGS", de = "ERWEITERTE EINSTELLUNGEN", fr = "PARAMETRES AVANCES",
            it = "IMPOSTAZIONI AVANZATE", es = "AJUSTES AVANZADOS", fi = "LISAASETUKSET", pt = "AJUSTES AVANCADOS"},
   help = {en = "Shadows, textures, reflections, effects, window and frame rate. Select to open.",
           de = "Schatten, Texturen, Spiegelungen, Effekte, Fenster und Bildrate. Zum Oeffnen auswaehlen.",
           fr = "Ombres, textures, reflets, effets, fenetre et frequence d'images. Selectionner pour ouvrir.",
           it = "Ombre, texture, riflessi, effetti, finestra e frame rate. Seleziona per aprire.",
           es = "Sombras, texturas, reflejos, efectos, ventana y tasa de fotogramas. Selecciona para abrir.",
           fi = "Varjot, tekstuurit, heijastukset, efektit, ikkuna ja kuvataajuus. Valitse avataksesi.",
           pt = "Sombras, texturas, reflexos, efeitos, janela e taxa de quadros. Selecione para abrir."},
   choices = {{"", "open"}}},

  {key = "F1CE_GPU", page = "adv", restart = true, gpus = true,
   title = {en = "GPU", de = "GRAFIKKARTE", fr = "CARTE GRAPHIQUE", it = "SCHEDA VIDEO", es = "TARJETA GRAFICA",
            fi = "NAYTONOHJAIN", pt = "PLACA DE VIDEO"},
   help = {en = "The graphics card the game runs on.", de = "Die Grafikkarte, auf der das Spiel laeuft.",
           fr = "La carte graphique utilisee par le jeu.", it = "La scheda video su cui gira il gioco.",
           es = "La tarjeta grafica en la que se ejecuta el juego.", fi = "Naytonohjain, jolla peli toimii.",
           pt = "A placa de video em que o jogo roda."},
   choices = {{G.W.auto, "DEFAULT"}}},
  {key = "F1CE_SHADOW_RES", page = "adv",
   title = {en = "SHADOW MAPS", de = "SCHATTEN", fr = "OMBRES", it = "OMBRE", es = "SOMBRAS", fi = "VARJOT",
            pt = "SOMBRAS"},
   help = {en = "Sharper car and track shadows cost GPU time. 1024x2048 is the original.",
           de = "Schaerfere Schatten kosten GPU-Zeit. 1024x2048 ist das Original.",
           fr = "Des ombres plus nettes coutent du temps GPU. 1024x2048 est l'original.",
           it = "Ombre piu' nitide costano tempo di GPU. 1024x2048 e' l'originale.",
           es = "Sombras mas nitidas cuestan tiempo de GPU. 1024x2048 es el original.",
           fi = "Teravammat varjot kuormittavat naytonohjainta. 1024x2048 on alkuperainen.",
           pt = "Sombras mais nitidas custam tempo de GPU. 1024x2048 e o original."},
   choices = {{"512x1024", "0.5"}, {G.o("1024x2048"), "1"}, {G.W.internal, "DEFAULT"}, {"2048x4096", "2"}}},
  {key = "F1CE_TEX_RES", page = "adv",
   title = {en = "TEXTURES", de = "TEXTUREN", it = "TEXTURE", es = "TEXTURAS", fi = "TEKSTUURIT", pt = "TEXTURAS"},
   help = {en = "Smaller textures save video memory on small GPUs.",
           de = "Kleinere Texturen sparen Grafikspeicher auf kleinen GPUs.",
           fr = "Des textures plus petites economisent la memoire video des petits GPU.",
           it = "Texture piu' piccole risparmiano memoria video sulle GPU piccole.",
           es = "Texturas mas pequenas ahorran memoria de video en GPU pequenas.",
           fi = "Pienemmat tekstuurit saastavat videomuistia pienilla naytonohjaimilla.",
           pt = "Texturas menores economizam memoria de video em GPUs pequenas."},
   choices = {{G.o(G.W.high), "DEFAULT"}, {G.W.medium, "1"}, {G.W.low, "2"}}},
  {key = "F1CE_ANISO", page = "adv", restart = true,
   title = {en = "ANISOTROPIC FILTER", de = "ANISOTROPER FILTER", fr = "FILTRAGE ANISOTROPE", it = "FILTRO ANISOTROPICO",
            es = "FILTRO ANISOTROPICO", fi = "ANISOTROOPPINEN SUODATUS", pt = "FILTRO ANISOTROPICO"},
   help = {en = "Sharper track, kerbs and walls seen at a shallow angle.",
           de = "Schaerfere Strecke, Randsteine und Mauern unter flachem Winkel.",
           fr = "Piste, vibreurs et murs plus nets vus en angle rasant.",
           it = "Pista, cordoli e muri piu' nitidi visti di scorcio.",
           es = "Pista, pianos y muros mas nitidos vistos en angulo.",
           fi = "Teravampi rata, reunakivet ja seinat loivassa kulmassa.",
           pt = "Pista, zebras e muros mais nitidos vistos em angulo."},
   choices = {{G.o(G.W.off), "DEFAULT"}, {"2X", "2"}, {"4X", "4"}, {"8X", "8"}}},
  {key = "F1CE_CAR_LOD", page = "adv",
   title = {en = "CAR DETAIL DISTANCE", de = "FAHRZEUGDETAILS", fr = "DETAIL DES VOITURES", it = "DETTAGLIO AUTO",
            es = "DETALLE DE COCHES", fi = "AUTOJEN TARKKUUS", pt = "DETALHE DOS CARROS"},
   help = {en = "How far away the cars switch to their simpler models. Costs CPU and GPU time.",
           de = "Ab welcher Entfernung die Autos einfachere Modelle nutzen. Kostet CPU- und GPU-Zeit.",
           fr = "Distance a laquelle les voitures passent a des modeles simplifies. Coute du temps CPU et GPU.",
           it = "Distanza a cui le auto passano ai modelli semplificati. Costa tempo di CPU e GPU.",
           es = "Distancia a la que los coches pasan a modelos simples. Cuesta tiempo de CPU y GPU.",
           fi = "Etaisyys, jolla autot vaihtuvat yksinkertaisempiin malleihin. Kuormittaa suoritinta ja naytonohjainta.",
           pt = "Distancia em que os carros mudam para modelos simples. Custa tempo de CPU e GPU."},
   choices = {{G.W.near, "0.5"}, {G.o("15/25/50 M"), "DEFAULT"}, {G.W.far, "2"}, {G.W.veryFar, "4"},
              {G.W.lod0, "0"}}},
  {key = "F1CE_CROWD", page = "adv",
   title = {en = "CROWD", de = "ZUSCHAUER", fr = "PUBLIC", it = "PUBBLICO", es = "PUBLICO", fi = "YLEISO",
            pt = "PUBLICO"},
   help = {en = "Off: empty grandstands, a little lighter on the CPU and GPU. The crowd's sound stays.",
           de = "Aus: leere Tribuenen, etwas leichter fuer CPU und GPU. Der Ton bleibt.",
           fr = "Desactive : tribunes vides, un peu plus leger pour le CPU et le GPU. Le son reste.",
           it = "Disattivato: tribune vuote, un po' piu' leggero per CPU e GPU. Il suono resta.",
           es = "Desactivado: gradas vacias, algo mas ligero para la CPU y la GPU. El sonido se mantiene.",
           fi = "Pois: tyhjat katsomot, hieman kevyempi suorittimelle ja naytonohjaimelle. Aani sailyy.",
           pt = "Desligado: arquibancadas vazias, um pouco mais leve para CPU e GPU. O som continua."},
   choices = G.onOff},
  {key = "F1CE_FULLSCREEN", page = "adv",
   title = {en = "FULL SCREEN", de = "VOLLBILD", fr = "PLEIN ECRAN", it = "SCHERMO INTERO", es = "PANTALLA COMPLETA",
            fi = "KOKO NAYTTO", pt = "TELA CHEIA"},
   help = {en = "F11 also switches it.", de = "F11 schaltet ebenfalls um.", fr = "F11 bascule aussi.",
           it = "Anche F11 lo attiva e disattiva.", es = "F11 tambien lo cambia.", fi = "Myos F11 vaihtaa sen.",
           pt = "F11 tambem alterna."},
   choices = G.toggle},
  {key = "F1CE_WINDOW", page = "adv",
   title = {en = "WINDOW SIZE", de = "FENSTERGROESSE", fr = "TAILLE DE FENETRE", it = "DIMENSIONE FINESTRA",
            es = "TAMANO DE VENTANA", fi = "IKKUNAN KOKO", pt = "TAMANHO DA JANELA"},
   help = {en = "The window's size when not in full screen.", de = "Die Fenstergroesse ausserhalb des Vollbilds.",
           fr = "La taille de la fenetre hors plein ecran.", it = "La dimensione della finestra fuori dallo schermo intero.",
           es = "El tamano de la ventana fuera de pantalla completa.", fi = "Ikkunan koko, kun ei olla koko naytossa.",
           pt = "O tamanho da janela fora da tela cheia."},
   choices = {{"1280x720", "DEFAULT"}, {"1600x900", "1600x900"}, {"1920x1080", "1920x1080"},
              {"2560x1080", "2560x1080"}, {"2560x1440", "2560x1440"}, {"3440x1440", "3440x1440"},
              {"3840x1080", "3840x1080"}, {"3840x2160", "3840x2160"}, {"5120x1440", "5120x1440"}}},
  {key = "F1CE_STRETCH", page = "adv",
   title = {en = "STRETCH TO FILL", de = "STRECKEN", fr = "ETIRER", it = "ADATTA ALLO SCHERMO", es = "ESTIRAR",
            fi = "VENYTA", pt = "ESTICAR"},
   help = {en = "Stretches the picture to fill the window instead of keeping its aspect ratio.",
           de = "Streckt das Bild auf die Fenstergroesse statt das Seitenverhaeltnis zu halten.",
           fr = "Etire l'image a la fenetre au lieu de garder ses proportions.",
           it = "Allarga l'immagine a tutta la finestra invece di mantenerne le proporzioni.",
           es = "Estira la imagen a la ventana en lugar de mantener su proporcion.",
           fi = "Venyttaa kuvan ikkunan kokoiseksi kuvasuhteen sailyttamisen sijaan.",
           pt = "Estica a imagem para a janela em vez de manter a proporcao."},
   choices = G.toggle},
  {key = "F1CE_EXPOSURE", page = "adv",
   title = {en = "SUN EXPOSURE", de = "SONNENBLENDUNG", fr = "EXPOSITION AU SOLEIL", it = "ESPOSIZIONE AL SOLE",
            es = "EXPOSICION AL SOL", fi = "AURINGON VALOTUS", pt = "EXPOSICAO AO SOL"},
   help = {en = "How dark the picture may get facing the sun. F9 / Shift+F9 adjust it (custom).",
           de = "Wie dunkel das Bild gegen die Sonne werden darf. F9 / Umschalt+F9 stellen es ein (eigene).",
           fr = "A quel point l'image s'assombrit face au soleil. F9 / Maj+F9 la reglent (perso).",
           it = "Quanto si scurisce l'immagine controsole. F9 / Maiusc+F9 la regolano (personalizzata).",
           es = "Cuanto se oscurece la imagen frente al sol. F9 / Mayus+F9 la ajustan (personalizada).",
           fi = "Kuinka tummaksi kuva saa menna aurinkoa kohti. F9 / Vaihto+F9 saatavat sita (oma).",
           pt = "Quanto a imagem escurece contra o sol. F9 / Shift+F9 ajustam (personalizada)."},
   choices = {{G.W.orig, "DEFAULT"}, {G.W.balanced, "4"}, {G.W.bright, "2.5"}, {G.W.custom, "custom"}}},
  {key = "F1CE_VSYNC", page = "adv",
   title = {en = "VERTICAL SYNC", de = "VSYNC", fr = "SYNCHRO VERTICALE", it = "SINCRONIA VERTICALE",
            es = "SINCRONIZACION VERTICAL", fi = "PYSTYTAHDISTYS", pt = "SINCRONIA VERTICAL"},
   help = {en = "Adaptive: no wait when a frame is late.", de = "Adaptiv: kein Warten, wenn ein Bild zu spaet ist.",
           fr = "Adaptative : pas d'attente quand une image est en retard.",
           it = "Adattiva: nessuna attesa quando un fotogramma e' in ritardo.",
           es = "Adaptativa: sin espera cuando un fotograma llega tarde.", fi = "Mukautuva: ei odotusta, kun kuva myohastyy.",
           pt = "Adaptativa: sem espera quando um quadro atrasa."},
   choices = {{"VAR_ON", "DEFAULT"}, {"VAR_OFF", "0"}, {G.W.adaptive, "-1"}}},
  {key = "F1CE_60FPS", page = "adv", restart = true,
   title = {en = "UP TO 60 FPS", de = "BIS ZU 60 FPS", fr = "JUSQU'A 60 IPS", it = "FINO A 60 FPS", es = "HASTA 60 FPS",
            fi = "JOPA 60 FPS", pt = "ATE 60 FPS"},
   help = {en = "Experimental: game speed unchanged, some shadows can flash.",
           de = "Experimentell: Spieltempo unveraendert, manche Schatten koennen flackern.",
           fr = "Experimental : vitesse du jeu inchangee, des ombres peuvent clignoter.",
           it = "Sperimentale: velocita' di gioco invariata, alcune ombre possono lampeggiare.",
           es = "Experimental: velocidad del juego sin cambios, algunas sombras pueden parpadear.",
           fi = "Kokeellinen: pelin nopeus ennallaan, jotkin varjot voivat valkkya.",
           pt = "Experimental: velocidade do jogo inalterada, algumas sombras podem piscar."},
   choices = G.toggle},
  {key = "F1CE_FPS_CAP", page = "adv",
   title = {en = "60 FPS MODE CAP", de = "60-FPS-BEGRENZUNG", fr = "LIMITE MODE 60 IPS", it = "LIMITE MODALITA 60 FPS",
            es = "LIMITE MODO 60 FPS", fi = "60 FPS -TILAN RAJA", pt = "LIMITE MODO 60 FPS"},
   help = {en = "With up to 60 fps: a steady 30 or 45 fps on machines that cannot hold 60.",
           de = "Mit bis zu 60 FPS: konstante 30 oder 45 FPS auf Rechnern, die 60 nicht halten.",
           fr = "Avec jusqu'a 60 ips : 30 ou 45 ips stables sur les machines qui ne tiennent pas 60.",
           it = "Con fino a 60 fps: 30 o 45 fps stabili sui PC che non reggono i 60.",
           es = "Con hasta 60 fps: 30 o 45 fps estables en equipos que no mantienen 60.",
           fi = "Jopa 60 fps -tilassa: tasaiset 30 tai 45 fps koneilla, jotka eivat pysty 60:een.",
           pt = "Com ate 60 fps: 30 ou 45 fps estaveis em maquinas que nao mantem 60."},
   choices = {{G.W.none, "DEFAULT"}, {"30 FPS", "30"}, {"45 FPS", "45"}}},
  {key = "F1CE_FXAA", page = "adv",
   title = {en = "FXAA"},
   help = {en = "FXAA on the final image (softens what MSAA leaves).",
           de = "FXAA auf dem fertigen Bild (glaettet, was MSAA uebrig laesst).",
           fr = "FXAA sur l'image finale (adoucit ce que le MSAA laisse).",
           it = "FXAA sull'immagine finale (ammorbidisce cio' che l'MSAA lascia).",
           es = "FXAA sobre la imagen final (suaviza lo que deja el MSAA).",
           fi = "FXAA lopulliseen kuvaan (pehmentaa sen, mita MSAA jattaa).",
           pt = "FXAA na imagem final (suaviza o que o MSAA deixa)."},
   choices = G.toggle},
  {key = "F1CE_POSTFX", page = "adv",
   title = {en = "POST-PROCESSING", de = "NACHBEARBEITUNG", fr = "POST-TRAITEMENT", es = "POSTPROCESADO",
            fi = "JALKIKASITTELY", pt = "POS-PROCESSAMENTO"},
   help = {en = "Off: no motion blur, bloom, light rays, depth of field or heat haze.",
           de = "Aus: keine Bewegungsunschaerfe, kein Bloom, keine Lichtstrahlen, Tiefenschaerfe oder Hitzeflimmern.",
           fr = "Desactive : ni flou de mouvement, ni flou lumineux, rayons, profondeur de champ ou brume de chaleur.",
           it = "Disattivato: niente sfocatura di movimento, bloom, raggi di luce, profondita' di campo o distorsione.",
           es = "Desactivado: sin desenfoque de movimiento, resplandor, rayos de luz, profundidad de campo ni calima.",
           fi = "Pois: ei liike-epatarkkuutta, hehkua, valonsateita, syvyysteravyytta eika lampovareilya.",
           pt = "Desligado: sem desfoque de movimento, brilho, raios de luz, profundidade de campo ou distorcao."},
   choices = G.onOff},
  {key = "F1CE_MOTION_BLUR", page = "adv",
   title = {en = "MOTION BLUR", de = "BEWEGUNGSUNSCHAERFE", fr = "FLOU DE MOUVEMENT", it = "SFOCATURA DI MOVIMENTO",
            es = "DESENFOQUE DE MOVIMIENTO", fi = "LIIKE-EPATARKKUUS", pt = "DESFOQUE DE MOVIMENTO"},
   help = {en = "The game's motion blur.", de = "Die Bewegungsunschaerfe des Spiels.", fr = "Le flou de mouvement du jeu.",
           it = "La sfocatura di movimento del gioco.", es = "El desenfoque de movimiento del juego.",
           fi = "Pelin liike-epatarkkuus.", pt = "O desfoque de movimento do jogo."},
   choices = G.onOff},
  {key = "F1CE_BLOOM", page = "adv",
   title = {en = "BLOOM", fr = "FLOU LUMINEUX", es = "RESPLANDOR", fi = "HEHKU", pt = "BRILHO"},
   help = {en = "The glow around bright parts of the picture.", de = "Das Leuchten um helle Bildteile.",
           fr = "Le halo autour des parties claires de l'image.", it = "Il bagliore attorno alle parti luminose.",
           es = "El brillo alrededor de las zonas claras.", fi = "Hehku kuvan kirkkaiden kohtien ymparilla.",
           pt = "O brilho em volta das partes claras da imagem."},
   choices = G.onOff},
  {key = "F1CE_LIGHT_RAYS", page = "adv",
   title = {en = "LIGHT RAYS", de = "LICHTSTRAHLEN", fr = "RAYONS DE LUMIERE", it = "RAGGI DI LUCE", es = "RAYOS DE LUZ",
            fi = "VALONSATEET", pt = "RAIOS DE LUZ"},
   help = {en = "The rays of light from the sun.", de = "Die Lichtstrahlen der Sonne.", fr = "Les rayons du soleil.",
           it = "I raggi di luce del sole.", es = "Los rayos de luz del sol.", fi = "Auringon valonsateet.",
           pt = "Os raios de luz do sol."},
   choices = G.onOff},
  {key = "F1CE_DOF", page = "adv",
   title = {en = "DEPTH OF FIELD", de = "TIEFENSCHAERFE", fr = "PROFONDEUR DE CHAMP", it = "PROFONDITA DI CAMPO",
            es = "PROFUNDIDAD DE CAMPO", fi = "SYVYYSTERAVYYS", pt = "PROFUNDIDADE DE CAMPO"},
   help = {en = "The blur of what is out of focus (replays, garage and menu scenes).",
           de = "Die Unschaerfe ausserhalb des Fokus (Wiederholungen, Garage, Menues).",
           fr = "Le flou de ce qui n'est pas net (ralentis, garage, menus).",
           it = "La sfocatura di cio' che e' fuori fuoco (replay, garage e menu).",
           es = "El desenfoque de lo que esta fuera de foco (repeticiones, garaje y menus).",
           fi = "Epatarkkuus tarkennuksen ulkopuolella (uusinnat, talli ja valikot).",
           pt = "O desfoque do que esta fora de foco (replays, garagem e menus)."},
   choices = G.onOff},
  {key = "F1CE_HEAT_HAZE", page = "adv",
   title = {en = "HEAT HAZE", de = "HITZEFLIMMERN", fr = "BRUME DE CHALEUR", it = "DISTORSIONE DA CALORE",
            es = "CALIMA", fi = "LAMPOVAREILY", pt = "DISTORCAO DE CALOR"},
   help = {en = "The shimmer behind the cars' exhausts, from the next session.",
           de = "Das Flimmern hinter den Auspuffen, ab der naechsten Sitzung.",
           fr = "Le scintillement derriere les echappements, a la prochaine session.",
           it = "Il tremolio dietro gli scarichi, dalla prossima sessione.",
           es = "La vibracion tras los escapes, desde la proxima sesion.",
           fi = "Vareily pakoputkien takana, seuraavasta sessiosta alkaen.",
           pt = "A ondulacao atras dos escapes, a partir da proxima sessao."},
   choices = G.onOff},
  {key = "F1CE_REFLECTIONS", page = "adv",
   title = {en = "REFLECTIONS", de = "SPIEGELUNGEN", fr = "REFLETS", it = "RIFLESSI", es = "REFLEJOS", fi = "HEIJASTUKSET",
            pt = "REFLEXOS"},
   help = {en = "Static: the scene at the start. Off: a plain sheen. Both save CPU time.",
           de = "Statisch: die Szene vom Start. Aus: ein einfacher Glanz. Beide sparen CPU-Zeit.",
           fr = "Statiques : la scene du depart. Desactive : un simple brillant. Les deux economisent le CPU.",
           it = "Statici: la scena alla partenza. Disattivati: una semplice lucentezza. Entrambi risparmiano CPU.",
           es = "Estaticos: la escena del inicio. Desactivados: un brillo simple. Ambos ahorran CPU.",
           fi = "Staattiset: alun nakyma. Pois: pelkka kiilto. Molemmat saastavat suoritinta.",
           pt = "Estaticos: a cena do inicio. Desligado: um brilho simples. Ambos economizam CPU."},
   choices = {{G.o(G.W.live), "DEFAULT"}, {G.W.static, "static"}, {"VAR_OFF", "0"}}},
  {key = "F1CE_CUBE_HZ", page = "adv",
   title = {en = "REFLECTION UPDATES", de = "SPIEGELUNGS-UPDATES", fr = "MAJ DES REFLETS", it = "AGGIORNAMENTO RIFLESSI",
            es = "ACTUALIZAR REFLEJOS", fi = "HEIJASTUSTEN PAIVITYS", pt = "ATUALIZAR REFLEXOS"},
   help = {en = "How often the reflections are drawn again. 1/2: half of them every frame.",
           de = "Wie oft die Spiegelungen neu gezeichnet werden. 1/2: jedes Bild die Haelfte.",
           fr = "Frequence a laquelle les reflets sont redessines. 1/2 : la moitie a chaque image.",
           it = "Quanto spesso i riflessi vengono ridisegnati. 1/2: meta' a ogni fotogramma.",
           es = "Con que frecuencia se redibujan los reflejos. 1/2: la mitad en cada fotograma.",
           fi = "Kuinka usein heijastukset piirretaan uudelleen. 1/2: puolet joka kuvassa.",
           pt = "Com que frequencia os reflexos sao redesenhados. 1/2: metade a cada quadro."},
   choices = {{G.o("30/S"), "DEFAULT"}, {G.W.everyFrame, "0"}, {{cat = {G.W.everyFrame, " 1/2"}}, "half"},
              {"20/S", "20"}, {"15/S", "15"}, {"10/S", "10"}}},
  {key = "F1CE_CUBE_RES", page = "adv",
   title = {en = "REFLECTION RESOLUTION", de = "SPIEGELUNGSAUFLOESUNG", fr = "RESOLUTION DES REFLETS",
            it = "RISOLUZIONE RIFLESSI", es = "RESOLUCION REFLEJOS", fi = "HEIJASTUSTEN RESOLUUTIO",
            pt = "RESOLUCAO REFLEXOS"},
   help = {en = "The reflection map's faces. 256x256 is the original.",
           de = "Die Seiten der Spiegelungskarte. 256x256 ist das Original.",
           fr = "Les faces de la carte des reflets. 256x256 est l'original.",
           it = "Le facce della mappa dei riflessi. 256x256 e' l'originale.",
           es = "Las caras del mapa de reflejos. 256x256 es el original.",
           fi = "Heijastuskartan sivut. 256x256 on alkuperainen.",
           pt = "As faces do mapa de reflexos. 256x256 e o original."},
   choices = {{"64x64", "0.25"}, {"128x128", "0.5"}, {G.o("256x256"), "1"}, {G.W.internal, "DEFAULT"},
              {"512x512", "2"}}},
  {key = "F1CE_CUBE_DIST", page = "adv",
   title = {en = "REFLECTION DISTANCE", de = "SPIEGELUNGSDISTANZ", fr = "DISTANCE DES REFLETS", it = "DISTANZA RIFLESSI",
            es = "DISTANCIA REFLEJOS", fi = "HEIJASTUSTEN ETAISYYS", pt = "DISTANCIA REFLEXOS"},
   help = {en = "How far the reflections show the scenery. Shorter saves some CPU time.",
           de = "Wie weit die Spiegelungen die Umgebung zeigen. Kuerzer spart etwas CPU-Zeit.",
           fr = "Jusqu'ou les reflets montrent le decor. Plus court economise un peu de CPU.",
           it = "Fin dove i riflessi mostrano lo scenario. Piu' corta risparmia un po' di CPU.",
           es = "Hasta donde muestran los reflejos el escenario. Mas corta ahorra algo de CPU.",
           fi = "Kuinka kauas heijastukset nayttavat maiseman. Lyhyempi saastaa hieman suoritinta.",
           pt = "Ate onde os reflexos mostram o cenario. Mais curta economiza um pouco de CPU."},
   choices = {{G.W.orig, "DEFAULT"}, {"200 M", "200"}, {"100 M", "100"}, {"50 M", "50"}, {"25 M", "25"}}},
}
G.advTitle = G.specs[5].title

-- a text table's entry in the game's language (English when it has none), {cat = {...}} its parts joined, a plain
-- string as it is
function G.text(t)
  if type(t) ~= "table" then
    return t
  end
  if t.cat ~= nil then
    local s = ""
    for i = 1, table.getn(t.cat) do
      s = s .. G.text(t.cat[i])
    end
    return s
  end
  local langs = {[1] = "de", [2] = "fr", [3] = "it", [4] = "es", [5] = "fi", [10] = "pt"}
  local l = langs[game.language()]
  if l ~= nil and t[l] ~= nil then
    return t[l]
  end
  return t.en
end

function G.help(spec)
  if spec.restart then
    return G.text(spec.help) .. G.text(G.W.restart)
  end
  return G.text(spec.help)
end

function G.delegate(name)
  return function(a, b, c, d)
    return gClassConfigMenuToggleItem[name](a, b, c, d)
  end
end

function G.newRow(spec)
  local names = {"onInit", "onActivate", "onDeactivate", "onRender", "configXPositions", "setItemPositionX",
                 "setPositionX", "setPositionY", "getNameWidth", "getToggleOffset", "getNameHeight", "setWidth",
                 "getValueWidth", "setState", "addValue", "addValue2P", "revert", "hasChanged"}
  local row = {}
  for i = 1, table.getn(names) do
    row[names[i]] = G.delegate(names[i])
  end
  local key = spec.key
  if spec.link then
    row.setGetFunction = function(v)
      return "open"
    end
    -- no value, box nor arrows: a way into another page, like the Options menu's entries. The row draws the value
    -- whose entry matches setGetFunction among mValueCount ones: none
    row.onActivate = function(self, font)
      gClassConfigMenuToggleItem.onActivate(self, font)
      self.mValueCount = 0
    end
    row.addValue = function()
    end
    row.addValue2P = row.addValue
  else
    row.setGetFunction = function(v)
      if v == nil then
        return os.getenv("F1CE_GET:" .. key)
      end
      os.getenv("F1CE_SET:" .. key .. "=" .. v)
    end
  end
  if spec.restart then
    row.onRender = function(self)
      gClassConfigMenuToggleItem.onRender(self)
      local ok, err = pcall(G.drawTag, self)
      if not ok and not G.tagFailed then
        G.tagFailed = true
        print("F1CE: Display Settings restart tag failed: " .. tostring(err))
      end
    end
  end
  return row
end

-- a next-start row's (RESTART GAME) after its title, in the small font, drawn as the row draws its title (shadow, then
-- the title's colour: highlighted when selected)
function G.drawTag(row)
  if row.mTag == nil or row.mNamePos == nil or row.mNamePen == nil or row.mDrawRect == nil then
    return
  end
  -- (as the row: nothing while the screen's transition has it off to the left)
  if row.mDrawRect.x <= -((row.mNameWidth or 0) + (row.mValueWidth or 0) + 72) then
    return
  end
  if row.mTagPen == nil then
    row.mTagPen = pen(gFonts.Small)
    row.mTagPos = point(0, 0)
  end
  local tp, pos = row.mTagPen, row.mTagPos
  pos.x = row.mNamePos.x + row.mNamePen:width(row.mLTitle) + 12
  pos.y = row.mNamePos.y
  local col = row.mNameCol
  if row.mState == 1 then
    col = row.mButton.mHighlightCol
  end
  tp:position(pos)
  -- (PenShadow is a global of the game's menu scripts: the row class's)
  local shadow = getfenv(gClassConfigMenuToggleItem.onRender).PenShadow
  if row.mState ~= 2 and shadow ~= nil then
    shadow.DrawShadow(row.mTag, col, row.mDropShadowCol, tp, pos)
  end
  tp:colour(col)
  tp:draw(row.mTag)
end

-- the choices, with the current value added when it is none of them (a launcher value set by hand); the GPU row
-- lists the host's GPUs after Automatic
function G.mappings(spec)
  local cur = spec.link and "open" or os.getenv("F1CE_GET:" .. spec.key)
  local m, found = {}, false
  local choices = spec.choices
  if spec.gpus then
    choices = {spec.choices[1]}
    local i = 1
    while i <= 16 and os.getenv("F1CE_GET:F1CE_GPU_VALUE:" .. i) do
      table.insert(choices, {os.getenv("F1CE_GET:F1CE_GPU_LABEL:" .. i), os.getenv("F1CE_GET:F1CE_GPU_VALUE:" .. i)})
      i = i + 1
    end
  end
  for i = 1, table.getn(choices) do
    local c = choices[i]
    m[i] = {G.text(c[1]), c[2]}
    if c[2] == cur then
      found = true
    end
  end
  if not found then
    table.insert(m, {cur, cur})
  end
  return m
end

-- the rows of a page that the host has (row objects by key, kept per menu), with their help texts; not the rows
-- for the next start in the race pause menu (the game has to be restarted for them, not just the race)
function G.pageRows(rows, page, pause)
  local objs, help = {}, {}
  for i = 1, table.getn(G.specs) do
    local spec = G.specs[i]
    if spec.page == page and not (pause and spec.restart) and (spec.link or os.getenv("F1CE_GET:" .. spec.key)) then
      local row = rows[spec.key]
      if row == nil then
        row = G.newRow(spec)
        rows[spec.key] = row
        rows[row] = spec
      end
      row.mTitle = G.text(spec.title)
      if spec.restart then
        row.mTag = G.text(G.W.restartTag)
      end
      row.mValueMappings = G.mappings(spec)
      table.insert(objs, row)
      table.insert(help, G.help(spec))
    end
  end
  return objs, help
end

-- S.pages[menu]: page = "main" / "adv", main and adv = {objs, help, cur}, seen = rows activated on this visit (their
-- mOldValue is what revert goes back to), visible = the rows drawn on the screen (the pause dialog's last one cut by
-- its edge), window = those the selection moves in, y0 / top = their place, pause = in the race pause menu's dialog
function G.addRows(menu, pause)
  if menu.mMenuTitle ~= "MEN_DS" or type(menu.mMenuObjects) ~= "table" or type(menu.mHelpText) ~= "table" then
    return
  end
  if gClassConfigMenuToggleItem == nil then
    return
  end
  S.rows = S.rows or setmetatable({}, {__mode = "k"})
  S.pages = S.pages or setmetatable({}, {__mode = "k"})
  local rows = S.rows[menu]
  if rows == nil then
    rows = {}
    S.rows[menu] = rows
  end
  for i = 1, table.getn(menu.mMenuObjects) do
    if rows[menu.mMenuObjects[i]] then
      return
    end
  end
  local objs, help = G.pageRows(rows, "main", pause)
  for i = 1, table.getn(objs) do
    table.insert(menu.mMenuObjects, i, objs[i])
    table.insert(menu.mHelpText, i, help[i])
  end
  local p = {page = "main", seen = {}, top = 1, visible = pause and 10 or 8, window = pause and 9 or 8, pause = pause}
  p.main = {objs = menu.mMenuObjects, help = menu.mHelpText}
  p.adv = {cur = 1}
  p.adv.objs, p.adv.help = G.pageRows(rows, "adv", pause)
  for i = 1, table.getn(menu.mMenuObjects) do
    p.seen[menu.mMenuObjects[i]] = true
  end
  S.pages[menu] = p
  G.wrapMenu(menu, p)
  G.wrapRender(menu)
  p.env = G.wrapScreen(menu)
end

-- methods replaced in the menu object (the screen's Menu holds its class's methods itself): the placed rows, and both
-- pages in revert / changed count
function G.wrapMenu(menu, p)
  S.menuWrapped = S.menuWrapped or setmetatable({}, {__mode = "k"})
  if not S.menuWrapped[menu] then
    S.menuWrapped[menu] = true
    local highlight, reactivate = menu.updateItemHighlight, menu.ReActivateMenu
    local revert, changed = menu.revertValues, menu.getNumChanged
    menu.updateItemHighlight = function(self, d)
      local ok, y = pcall(G.layout, self)
      if not ok then
        print("F1CE: Display Settings layout failed: " .. tostring(y))
      end
      ok, y = pcall(G.arrowY, self)
      local row = self.mMenuObjects[self.mCurrentMenuItem]
      if not ok or y == nil or row == nil then
        return highlight(self, d)
      end
      local now = row.mPosY
      row.mPosY = y
      local r = highlight(self, d)
      row.mPosY = now
      return r
    end
    menu.ReActivateMenu = function(self)
      local q = S.pages[self]
      if q ~= nil then
        q.y0 = nil
      end
      return reactivate(self)
    end
    menu.revertValues = function(self)
      revert(self)
      local hidden = G.hiddenRows(self)
      for i = 1, table.getn(hidden) do
        hidden[i]:revert()
      end
    end
    menu.getNumChanged = function(self)
      return changed(self) + table.getn(G.hiddenRows(self))
    end
  end
end

-- the rows of the page not shown that were changed on this visit
function G.hiddenRows(menu)
  local p = S.pages[menu]
  local list = {}
  if p == nil then
    return list
  end
  local other = p.page == "main" and p.adv.objs or p.main.objs
  for i = 1, table.getn(other) do
    local row = other[i]
    if p.seen[row] and row:hasChanged() then
      table.insert(list, row)
    end
  end
  return list
end

-- The rows in one column scrolled by the rows above the shown ones, each drawn through a clip rectangle over the
-- shown rows (p.clip: there is one): draw.rectangle(r) puts the origin at r's corner and clips to it, as the game's clip frames use it, and every
-- toggle row calls it with its mDrawRect before drawing (and the selection arrow is drawn right after them). Rows are
-- placed in that rectangle's space. A change of the first shown row slides there in G.SLIDE seconds, linearly, as the
-- game's scroll frames (scrollTimeConst, their drawRect moved); G.place again each frame meanwhile (G.wrapRender).
-- y0 = where ReActivateMenu put the first row, y grows upwards.
G.SLIDE = 0.2

function G.layout(menu)
  local p = S.pages[menu]
  if p == nil then
    return
  end
  local objs = menu.mMenuObjects
  local n = table.getn(objs)
  if n <= p.window then
    p.bar = nil
    p.clip = nil
    return
  end
  if p.y0 == nil then
    local spacing, pen = menu.mMenuSpacingY, menu.MenuPen:height()
    p.y0, p.spacing, p.top, p.start = objs[1].mPosY, spacing, 1, nil
    p.clipBottom = p.y0 - (p.visible - 1) * spacing - (spacing - pen) * 0.5
    if p.pause then   -- (the 10th row goes under the dialog's bottom edge, as in Screen Layout's)
      local d = gDimensionDefs
      p.clipBottom = math.max(p.clipBottom, (d.screenHeight - d.pauseDialogHeight) / 2 + d.dialogGridTextureHeight)
    end
    p.clipHeight = p.y0 + pen + (spacing - pen) * 0.5 - p.clipBottom
    p.clip = true
    p.restore = rectangle(gLayoutDefs.screenLeft, 0, gDimensionDefs.screenWidth, gDimensionDefs.scrollPanelHeight)
    p.bar = G.makeBar(menu, p, n)
  end
  local cur = menu.mCurrentMenuItem
  local top = p.top
  if cur < top then
    top = cur
  elseif cur > top + p.window - 1 then
    top = cur - p.window + 1
  end
  top = math.max(1, math.min(top, n - p.window + 1))
  if top ~= p.top then
    p.from = G.offset(p)
    p.start = os.time()
    p.top = top
  end
  G.place(menu, p)
  local bar = p.bar
  if bar ~= nil then
    bar.ScrollFrame.scrollOffset = top - 1
    gClassClipFrame.updateMarkerPosition(bar)
  end
end

-- how far the column is scrolled now (rows above the first shown one, sliding there)
function G.offset(p)
  local to = (p.top - 1) * p.spacing
  if p.start == nil then
    return to
  end
  local t = (os.time() - p.start) / G.SLIDE
  if t >= 1 or t < 0 then
    p.start = nil
    return to
  end
  return p.from + (to - p.from) * t
end

-- each row its own clip rectangle (the screen's transition slides the rows in one by one: setPositionX moves their
-- mDrawRect), made again when the row's activation made it a new mDrawRect
function G.place(menu, p)
  local d = G.offset(p) - p.clipBottom
  local objs = menu.mMenuObjects
  for i = 1, table.getn(objs) do
    local row = objs[i]
    row:setPositionY(p.y0 - (i - 1) * p.spacing + d)
    if row.mDrawRect ~= row.mClipRect or row.mClipBottom ~= p.clipBottom then
      local x = row.mDrawRect ~= nil and row.mDrawRect.x or gLayoutDefs.screenLeft
      row.mClipRect = rectangle(x, p.clipBottom, gDimensionDefs.screenWidth, p.clipHeight)
      row.mClipBottom = p.clipBottom
      row.mDrawRect = row.mClipRect
    end
  end
end

-- the selection arrow's place: the selected row's where the slide ends, on the screen (the arrows set their own draw
-- rectangle)
function G.arrowY(menu)
  local p = S.pages[menu]
  if p == nil or p.clip == nil then
    return nil
  end
  return p.y0 - (menu.mCurrentMenuItem - p.top) * p.spacing
end

-- The game's scroll bar (gClassClipFrame's: bar, ends, arrows and a marker sized rows shown / rows) beside the shown
-- rows. Its methods take a clip frame (drawn in its own space through its drawRect) and a scroll frame's counts: here a
-- table standing for both. Main menu: at the layout's scroll bar x, as on the screens with a scroll frame; pause
-- dialog: past the rows' right edge, as Driving Aids places it.
function G.makeBar(menu, p, n)
  if gClassClipFrame == nil then
    return nil
  end
  local spacing = menu.mMenuSpacingY
  local bottom = p.y0 - (p.visible - 1) * spacing - spacing * 0.25
  if p.pause then   -- (within the dialog, as the rows)
    bottom = math.max(bottom, p.clipBottom + spacing * 0.25)
  end
  local height = p.y0 + menu.MenuPen:height() + spacing * 0.25 - bottom
  local bar = setmetatable({clipBottom = bottom, clipHeight = height,
                            drawRect = rectangle(0, bottom, gDimensionDefs.screenWidth, height),
                            ScrollFrame = {scrollItemCount = n, scrollItemsOnScreen = p.window, scrollOffset = 0,
                                           scrollActive = true}}, {__index = gClassClipFrame})
  gClassClipFrame.onInit(bar)
  gClassClipFrame.setupScrollbar(bar)
  if p.pause then
    local d = gDimensionDefs
    gClassClipFrame.setScrollBarPositionX(bar, (d.screenWidth - d.pauseDialogWidth) * 0.5 + d.pauseDialogWidth -
                                          d.dialogTextHorizantalBuffer)
  end
  return bar
end

-- the menu's render (the screen's own, or the pause dialog's onPauseRender put there when the dialog opens) with the
-- rows where the slide is, then the scroll bar; the draw rectangle the rows leave otherwise is put back after
function G.wrapRender(menu)
  S.renderWrapped = S.renderWrapped or setmetatable({}, {__mode = "k"})
  local render = menu.onRender
  if type(render) ~= "function" or S.renderWrapped[render] then
    return
  end
  local wrapped = function(self, a, b)
    local p = S.pages[self]
    if p ~= nil and p.clip ~= nil and p.start ~= nil then
      G.place(self, p)
    end
    local r = render(self, a, b)
    if p ~= nil and p.clip ~= nil then
      if p.bar ~= nil then
        draw.rectangle(p.bar.drawRect)
        local ok, err = pcall(gClassClipFrame.onRender, p.bar)
        if not ok then
          print("F1CE: Display Settings scroll bar failed: " .. tostring(err))
          p.bar = nil
        end
      end
      draw.rectangle(p.restore)
    end
    return r
  end
  S.renderWrapped[wrapped] = true
  menu.onRender = wrapped
end

-- shows a page in place of the other: the rows' values read again (the preset follows the advanced rows), and the
-- value each row had when the screen opened kept for revert (onActivate takes the current one). The race pause menu's
-- dialog (the screen's Dialog, its body the menu) has its own title, and puts the rows' right edge at its own after
-- activating its body (as there).
function G.showPage(menu, page)
  local p = S.pages[menu]
  local from, to = p[p.page], p[page]
  from.cur = menu.mCurrentMenuItem
  local rows = S.rows[menu]
  local old = {}
  for i = 1, table.getn(to.objs) do
    local row = to.objs[i]
    if p.seen[row] then
      old[row] = row.mOldValue
    end
    if rows[row] ~= nil then
      row.mValueMappings = G.mappings(rows[row])
    end
  end
  p.page = page
  menu.mMenuObjects = to.objs
  menu.mHelpText = to.help
  menu.mCurrentMenuItem = to.cur or 1
  menu.mPreviousMenuItem = menu.mCurrentMenuItem
  menu:ReActivateMenu()
  for i = 1, table.getn(to.objs) do
    local row = to.objs[i]
    if old[row] ~= nil then
      row.mOldValue = old[row]
    end
    p.seen[row] = true
  end
  local title = page == "adv" and G.text(G.advTitle) or localised.string(menu.mMenuTitle)
  local dialog = p.env and rawget(p.env, "Dialog")
  if p.pause and type(dialog) == "table" and dialog.mBody == menu then
    local d = gDimensionDefs
    local x = (d.screenWidth - d.pauseDialogWidth) * 0.5 + d.pauseDialogWidth - d.dialogTextHorizantalBuffer * 2
    for i = 1, menu.mMenuItemCount do
      menu.mMenuObjects[i]:setItemPositionX(x)
    end
    dialog.mDialogTitle = title
  elseif gNavigationTitle then
    gNavigationTitle.setText(title, 0.5)
  end
end

-- select / back of the screen (p: 1 = pressed). Main page: select on ADVANCED SETTINGS opens it (else the screen's
-- own: keep the changes and leave). Advanced page: select and back return to the main page.
function G.press(menu, button, p)
  local q = S.pages[menu]
  if q == nil then
    return false
  end
  if q.page == "adv" then
    if p == 1 then
      sfx.play(sfx.back)
      G.showPage(menu, "main")
    end
    return true
  end
  local row = menu.mMenuObjects[menu.mCurrentMenuItem]
  if button == "onSelect" and S.rows[menu][row] ~= nil and S.rows[menu][row].link then
    if p == 1 then
      sfx.play(sfx.accept)
      G.showPage(menu, "adv")
    end
    return true
  end
  return false
end

function G.wrapScreen(menu)
  local f = rawget(menu, "customActivate") or rawget(menu, "pauseCustomActivate")
  if type(f) ~= "function" then
    return nil
  end
  local env = getfenv(f)
  S.screenWrapped = S.screenWrapped or setmetatable({}, {__mode = "k"})
  local names = {"onSelect", "onBack", "onDeSelect"}
  for i = 1, table.getn(names) do
    local name = names[i]
    local orig = rawget(env, name)
    if type(orig) == "function" and not S.screenWrapped[orig] then
      local wrapped = function(p)
        local m = rawget(env, "Menu")
        local ok, handled = pcall(G.press, m, name, p)
        if not ok then
          print("F1CE: Display Settings " .. name .. " failed: " .. tostring(handled))
        elseif handled then
          return
        end
        return orig(p)
      end
      S.screenWrapped[wrapped] = true
      rawset(env, name, wrapped)
    end
  end
  return env
end

-- CAREER START under DIFFICULTY in Single Player > Career (Profiles/CareerSettings.lua: a ClassConfigMenu titled MEN_CAR
-- with Continue, Start Career, Difficulty and Race Options, made once by the script): the launcher's Mods > Career
-- start, used by the next new career (career_start.cpp). The script's customActivate marks the rows selectable
-- (mMenuSelectableItems) before onActivate, where the row is put in; its updateButtons hides SELECT on the Difficulty
-- row only (a left / right row), the new row gets the same. Back reverts it with the screen's other values.
G.career = {key = "F1CE_CAREER_START",
  title = {en = "CAREER START", de = "KARRIERESTART", fr = "DEBUT DE CARRIERE", it = "INIZIO CARRIERA",
           es = "INICIO DE CARRERA", fi = "URAN ALKU", pt = "INICIO DE CARREIRA"},
  help = {en = "The offers of a new career. Living legend: every team offers its first driver's seat. Famous driver: " ..
               "its second seat. Rising star: a trial for its second seat. Pay driver: the backmarkers offer their " ..
               "second seat. Who are you?: the original trials.",
          de = "Die Angebote einer neuen Karriere. Lebende Legende: jedes Team bietet das Cockpit des ersten Fahrers. " ..
               "Beruehmter Fahrer: das zweite Cockpit. Aufsteigender Star: einen Test fuer das zweite Cockpit. " ..
               "Bezahlfahrer: die Teams am Ende des Feldes bieten das zweite Cockpit. Wer bist du?: die originalen Tests.",
          fr = "Les offres d'une nouvelle carriere. Legende vivante : chaque ecurie offre sa place de premier pilote. " ..
               "Pilote celebre : sa place de second pilote. Etoile montante : un essai pour cette place. Pilote " ..
               "payant : les ecuries du fond de grille offrent leur place de second pilote. Qui es-tu ? : les essais " ..
               "d'origine.",
          it = "Le offerte di una nuova carriera. Leggenda vivente: ogni squadra offre il posto di primo pilota. " ..
               "Pilota famoso: il posto di secondo pilota. Stella nascente: un test per il posto di secondo pilota. " ..
               "Pilota pagante: le squadre di fondo offrono il posto di secondo pilota. Chi sei?: i test originali.",
          es = "Las ofertas de una nueva carrera. Leyenda viva: cada equipo ofrece su puesto de primer piloto. Piloto " ..
               "famoso: su puesto de segundo piloto. Estrella emergente: una prueba para ese puesto. Piloto de pago: " ..
               "los equipos de cola ofrecen su puesto de segundo piloto. Quien eres?: las pruebas originales.",
          fi = "Uuden uran tarjoukset. Elava legenda: jokainen talli tarjoaa ykkoskuljettajan paikkaa. Kuuluisa " ..
               "kuljettaja: kakkoskuljettajan paikkaa. Nouseva tahti: koeajoa kakkoskuljettajan paikasta. Maksava " ..
               "kuljettaja: hannan tallit tarjoavat kakkoskuljettajan paikkaa. Kuka olet?: alkuperaiset koeajot.",
          pt = "As ofertas de uma nova carreira. Lenda viva: cada equipa oferece o lugar de primeiro piloto. Piloto " ..
               "famoso: o lugar de segundo piloto. Estrela em ascensao: um teste para esse lugar. Piloto pagante: as " ..
               "equipas do fundo da grelha oferecem o lugar de segundo piloto. Quem e voce?: os testes originais."},
  choices = {
    {{en = "LIVING LEGEND", de = "LEBENDE LEGENDE", fr = "LEGENDE VIVANTE", it = "LEGGENDA VIVENTE", es = "LEYENDA VIVA",
      fi = "ELAVA LEGENDA", pt = "LENDA VIVA"}, "legend"},
    {{en = "FAMOUS DRIVER", de = "BERUEHMTER FAHRER", fr = "PILOTE CELEBRE", it = "PILOTA FAMOSO", es = "PILOTO FAMOSO",
      fi = "KUULUISA KULJETTAJA", pt = "PILOTO FAMOSO"}, "famous"},
    {{en = "RISING STAR", de = "AUFSTEIGENDER STAR", fr = "ETOILE MONTANTE", it = "STELLA NASCENTE",
      es = "ESTRELLA EMERGENTE", fi = "NOUSEVA TAHTI", pt = "ESTRELA EM ASCENSAO"}, "rising"},
    {{en = "PAY DRIVER", de = "BEZAHLFAHRER", fr = "PILOTE PAYANT", it = "PILOTA PAGANTE", es = "PILOTO DE PAGO",
      fi = "MAKSAVA KULJETTAJA", pt = "PILOTO PAGANTE"}, "pay"},
    {{en = "WHO ARE YOU?", de = "WER BIST DU?", fr = "QUI ES-TU ?", it = "CHI SEI?", es = "QUIEN ERES?",
      fi = "KUKA OLET?", pt = "QUEM E VOCE?"}, "DEFAULT"}}}

function G.careerRow(menu)
  if menu.mMenuTitle ~= "MEN_CAR" or type(rawget(menu, "mDifficulty")) ~= "table" then
    return
  end
  if type(menu.mMenuObjects) ~= "table" or type(menu.mHelpText) ~= "table" then
    return
  end
  if type(menu.mMenuSelectableItems) ~= "table" or gClassConfigMenuToggleItem == nil then
    return
  end
  if not os.getenv("F1CE_GET:" .. G.career.key) then
    return
  end
  S.careerRows = S.careerRows or setmetatable({}, {__mode = "k"})
  S.careerButtons = S.careerButtons or setmetatable({}, {__mode = "k"})
  local row = S.careerRows[menu]
  if row == nil then
    row = G.newRow(G.career)
    S.careerRows[menu] = row
  end
  row.mTitle = G.text(G.career.title)
  row.mValueMappings = G.mappings(G.career)
  if menu.updateButtons ~= S.careerButtons[menu] then
    local buttons = menu.updateButtons
    local wrapped = function(self)
      buttons(self)
      if self.mMenuObjects[self.mCurrentMenuItem] == row then
        gNavigationButtons.setBack()
      end
    end
    S.careerButtons[menu] = wrapped
    menu.updateButtons = wrapped
  end
  local at = nil
  for i = 1, table.getn(menu.mMenuObjects) do
    if menu.mMenuObjects[i] == row then
      return
    end
    if menu.mMenuObjects[i] == menu.mDifficulty then
      at = i + 1
    end
  end
  if at ~= nil then
    table.insert(menu.mMenuObjects, at, row)
    table.insert(menu.mHelpText, at, G.text(G.career.help))
    table.insert(menu.mMenuSelectableItems, at, true)
  end
end

-- PHOTO MODE and ENVIRONMENT MODE (hle_photo.cpp), the second and third rows of the race pause menus and the replay menu: known by their first row. The
-- menu stays open under it; choosing a row locks a menu (mOutcomeSent), which is undone when Photo Mode has ended.
-- The rows are in the menu's lists only while onActivate makes the menu's objects from them (G.photoRowDone takes them
-- out again): the race weekend's onSelectButton knows its SAVE AND QUIT row as mMenuTextItems[9]
function G.photoRow(menu)
  local items = menu.mMenuTextItems
  local label = G.text({en = "PHOTO MODE", de = "FOTOMODUS", fr = "MODE PHOTO", it = "MODALITA FOTO", es = "MODO FOTO",
                        fi = "VALOKUVATILA", pt = "MODO FOTO"})
  if items == nil or (items[1] ~= "PAU_CONT" and items[1] ~= "PAU_CR") then
    return
  end
  os.getenv("F1CE_PHOTO:menu")
  if items[2] == label or menu.mMenuCallbackItems == nil or not os.getenv("F1CE_PHOTO:available") then
    return
  end
  local more = {mMenuValidators = function() return true end, mMenuSelectableItems = true, mHelpText = "", mMenuOutcomeItems = false}
  menu.f1ceRowLists = {items, menu.mMenuCallbackItems}
  for name in pairs(more) do
    if menu[name] ~= nil then
      table.insert(menu.f1ceRowLists, menu[name])
    end
  end
  local function add(at, text, what)
    table.insert(items, at, text)
    table.insert(menu.mMenuCallbackItems, at, function(self)
      self.f1cePhoto = true
      os.getenv(what)
    end)
    for name, value in pairs(more) do
      if menu[name] ~= nil then
        table.insert(menu[name], at, value)
      end
    end
  end
  add(2, label, "F1CE_PHOTO:enter")
  add(3, G.text({en = "ENVIRONMENT MODE", de = "UMGEBUNGSMODUS", fr = "MODE ENVIRONNEMENT", it = "MODALITA AMBIENTE",
                 es = "MODO ENTORNO", fi = "YMPARISTOTILA", pt = "MODO AMBIENTE"}), "F1CE_PHOTO:environment")
end

function G.photoRowDone(menu)
  local lists = menu.f1ceRowLists
  menu.f1ceRowLists = nil
  for _, list in ipairs(lists or {}) do
    table.remove(list, 3)
    table.remove(list, 2)
  end
end

if gClassConfigMenu ~= nil and Q.settingsPatched ~= tostring(gClassConfigMenu) then
  Q.settingsPatched = tostring(gClassConfigMenu)
  local onActivate = gClassConfigMenu.onActivate
  gClassConfigMenu.onActivate = function(self)
    local ok, err = pcall(G.addRows, self, false)
    if not ok then
      print("F1CE: Display Settings rows failed: " .. tostring(err))
    end
    ok, err = pcall(G.careerRow, self)
    if not ok then
      print("F1CE: Career start row failed: " .. tostring(err))
    end
    return onActivate(self)
  end
  print("F1CE: in-game settings rows installed")
end
-- the race pause menu's Display Settings: its dialog sets Menu.onActivate = gClassPauseMenu.onPauseActivate when it
-- opens (Dialog.onCustomInit), which goes on to gClassTextMenu.onActivate, not gClassConfigMenu's: wrapped before that
if gClassPauseMenu ~= nil and Q.pausePatched ~= tostring(gClassPauseMenu) then
  Q.pausePatched = tostring(gClassPauseMenu)
  local onPauseActivate = gClassPauseMenu.onPauseActivate
  gClassPauseMenu.onPauseActivate = function(self)
    local ok, err = pcall(G.addRows, self, true)
    if not ok then
      print("F1CE: pause Display Settings rows failed: " .. tostring(err))
    end
    ok, err = pcall(G.photoRow, self)
    if not ok then
      print("F1CE: Photo Mode row failed: " .. tostring(err))
    end
    onPauseActivate(self)
    G.photoRowDone(self)
  end
  local onPauseRender, onPauseDeactivate = gClassPauseMenu.onPauseRender, gClassPauseMenu.onPauseDeactivate
  if onPauseRender ~= nil then
    gClassPauseMenu.onPauseRender = function(self, a, b)
      if self.f1cePhoto and not os.getenv("F1CE_PHOTO:active") then
        self.f1cePhoto = nil
        self.mOutcomeSent = false
      end
      return onPauseRender(self, a, b)
    end
  end
  if onPauseDeactivate ~= nil then
    gClassPauseMenu.onPauseDeactivate = function(self, a, b)
      os.getenv("F1CE_PHOTO:menu_closed")
      return onPauseDeactivate(self, a, b)
    end
  end
  print("F1CE: in-game settings rows installed (pause menu)")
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

// F1CE_LUA_SETTINGS_PATCH=<file> replaces kSettingsPatch (development)
const std::string& settings_source() {
    static const std::string src = [] {
        if (const char* path = getenv("F1CE_LUA_SETTINGS_PATCH")) {
            std::ifstream f(path, std::ios::binary);
            std::stringstream ss;
            if (f) return (ss << f.rdbuf(), ss.str());
            LOG_W("F1CE_LUA_SETTINGS_PATCH: cannot read %s", path);
        }
        return std::string(kSettingsPatch);
    }();
    return src;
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

u32 extra_tracks_count();   // extra_tracks.cpp

namespace {
struct LuaConstPatch {
    const char* suffix;
    int func_idx;
    int const_idx;
    float expect;
    bool zero_target;   // true -> 0.0f, false -> (float)n_tracks
};

// Verified pre-order 0-based (func_idx, const_idx) across Offline.luc and PauseMenu/CustomRace1P.luc.
constexpr LuaConstPatch kExtraTrackLuaPatches[] = {
    {"offline/prerace.lua", 15, 0, 18.0f, false},
    {"offline/prerace.lua", 15, 14, 2.0f, true},
    {"offline/prerace.lua", 17, 43, 18.0f, false},
    {"offline/prerace.lua", 21, 4, 18.0f, false},
    {"offline/prerace2p.lua", 20, 0, 18.0f, false},
    {"offline/tvmodeprerace.lua", 9, 0, 18.0f, false},
    {"offline/preracebackground.lua", 2, 4, 18.0f, false},
    {"offline/circuitselect.lua", 5, 43, 18.0f, false},
    {"options/difficultymenu.lua", 9, 4, 18.0f, false},
    {"options/drivingaids.lua", 14, 9, 18.0f, false},
    {"options/raceoptions.lua", 16, 4, 18.0f, false},
    {"options/screenlayout.lua", 4, 6, 18.0f, false},
};

struct LuaScan {
    u8* data;
    u32 size;
    u32 pos;
    int func_idx;
    int patched;
    const char* suffix;
    float n_tracks_f;
    bool bad;
    u32 u32_le() {
        if (pos + 4 > size) { bad = true; return 0; }
        const u32 v = (u32)data[pos] | ((u32)data[pos + 1] << 8) | ((u32)data[pos + 2] << 16) | ((u32)data[pos + 3] << 24);
        pos += 4;
        return v;
    }
    void skip_str() {
        const u32 n = u32_le();
        if (bad || pos + n > size) { bad = true; return; }
        pos += n;
    }
    void scan_func() {
        if (bad) return;
        const int fi = func_idx++;
        skip_str();            // source
        (void)u32_le();        // linedefined
        if (pos + 4 > size) { bad = true; return; }
        pos += 4;              // nups, npar, vararg, maxstack
        const u32 nlines = u32_le();
        if (bad || pos + nlines * 4u > size) { bad = true; return; }
        pos += nlines * 4u;
        const u32 nloc = u32_le();
        for (u32 i = 0; i < nloc && !bad; i++) {
            skip_str();
            if (pos + 8 > size) { bad = true; return; }
            pos += 8;
        }
        const u32 nups = u32_le();
        for (u32 i = 0; i < nups && !bad; i++) skip_str();
        const u32 nconsts = u32_le();
        for (u32 ci = 0; ci < nconsts && !bad; ci++) {
            if (pos >= size) { bad = true; return; }
            const u8 t = data[pos++];
            if (t == 0) continue;
            if (t == 1) { if (pos >= size) { bad = true; return; } pos++; continue; }
            if (t == 3) {
                if (pos + 4 > size) { bad = true; return; }
                float cur;
                memcpy(&cur, data + pos, 4);
                for (const auto& rule : kExtraTrackLuaPatches) {
                    if (strcmp(rule.suffix, suffix) == 0 && rule.func_idx == fi && rule.const_idx == (int)ci) {
                        if (cur == rule.expect) {
                            const float rep = rule.zero_target ? 0.0f : n_tracks_f;
                            memcpy(data + pos, &rep, 4);
                            patched++;
                        } else {
                            LOG_W("extra tracks: %s func %d k[%d] expected %.1f got %.1f", suffix, fi, (int)ci,
                                  rule.expect, cur);
                        }
                    }
                }
                pos += 4;
                continue;
            }
            if (t == 4) { skip_str(); continue; }
            bad = true;
            return;
        }
        const u32 nprotos = u32_le();
        for (u32 i = 0; i < nprotos && !bad; i++) scan_func();
        const u32 ncode = u32_le();
        if (bad || pos + ncode * 4u > size) { bad = true; return; }
        pos += ncode * 4u;
    }
};
}  // namespace

// probe at 0x75348: right before bl lua_load(r3=L, r4=reader, r5=r28={u32 size, u32 ptr}, r6=name)
void lua_script_pre_load(PPUContext& c) {
    const u32 n_tracks = extra_tracks_count();
    if (n_tracks <= 19u) return;
    std::string norm = chunk_name(c);
    for (char& ch : norm) ch = (ch == '\\') ? '/' : (char)tolower((unsigned char)ch);
    const char* matched = nullptr;
    for (const auto& rule : kExtraTrackLuaPatches) {
        const size_t slen = strlen(rule.suffix);
        if (norm.size() >= slen && norm.compare(norm.size() - slen, slen, rule.suffix) == 0) {
            matched = rule.suffix;
            break;
        }
    }
    if (!matched) return;
    const u32 ud = (u32)c.r[28];
    const u32 sz = ld32(ud);
    const u32 ptr = ld32(ud + 4);
    if (sz < 14 || !mem::readable(ptr, sz)) return;
    if (memcmp(gmem(ptr), "\x1bLua\x51\x01", 6) != 0) return;
    static u32 patch_buf = 0, patch_cap = 0;
    if (sz > patch_cap) {
        patch_cap = sz + 4096u;
        patch_buf = mem::alloc(patch_cap);
    }
    memcpy(gmem(patch_buf), gmem(ptr), sz);
    LuaScan scan{gmem(patch_buf), sz, 14u, 0, 0, matched, (float)n_tracks, false};
    scan.scan_func();
    if (!scan.bad && scan.patched > 0) {
        st32(ud + 4, patch_buf);
        LOG_I("extra tracks: patched %d constant(s) in %s for %u tracks", scan.patched, matched, n_tracks);
    } else if (scan.bad) {
        LOG_W("extra tracks: failed to scan Lua chunk %s (pos %u/%u)", matched, scan.pos, sz);
    }
}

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
// some answer a string: lua_pushstring 0x5898FC, as the original os.getenv does); "F1CE_TEAM_ID <full name>": the id of
// the team record with that full name (season packs and the career's team logos, see kPatch)
bool quick_start_getenv(const std::string& name, bool& value, std::string& text);   // hle_quickrace.cpp
bool ingame_setting(const std::string& name, bool& value, std::string& text);   // hle_settings.cpp (F1CE_GET: / F1CE_SET:)
namespace {
// team records (vector 0x1011087C: +4 begin, +8 end): +0xC string pool (the id first), +0x30 the full name's offset
std::string team_id(const std::string& full_name) {
    const u32 begin = ld32(0x1011087C + 4), end = ld32(0x1011087C + 8);
    for (u32 p = begin; begin && p < end; p += 4) {
        const u32 rec = ld32(p), pool = ld32(rec + 0xC), off = ld32(rec + 0x30);
        if (off != 0xFFFFFFFF && gstr(pool + off, 128) == full_name) return gstr(pool, 64);
    }
    return {};
}
}  // namespace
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
    const std::string name = gstr(s, 160);
    bool value = false;
    std::string text;
    if (name.rfind("F1CE_TEAM_ID ", 0) == 0) {
        text = team_id(name.substr(13));
        if (text.empty()) return false;
    } else if (name == "F1CE_SETTINGS_PATCH") run_lua(c, L, settings_source(), "the settings rows"), value = true;
    else if (name == "F1CE_PAD_CHANGED") {   // since the last call
        static u32 seen = 0;
        const u32 v = buttons::version();
        value = v != seen;
        seen = v;
    } else if (name == "F1CE_SCENE3D") value = rsx::g_last_frame_draws >= 800;
    else if (name == "F1CE_UNLOCK_ALL") value = unlock_all;
    else if (name == "F1CE_EXTRA_CIRCUIT") {
        value = extra_tracks_count() >= 20u;
    } else if (name == "F1CE_EXTRA_TRACKS") {
        value = extra_tracks_count() >= 20u;
    }
    else if (name == "F1CE_CLASSIC_RACES") value = classic_races;
    else if (photo::lua(name, value)) {}
    else if (!ingame_setting(name, value, text) && !quick_start_getenv(name, value, text)) return false;
    if (!text.empty()) {
        static std::map<std::string, u32> copies;   // (the HLE heap has no free: one copy per distinct answer)
        u32& ea = copies[text];
        if (!ea) ea = guest_string(text);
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

// 0x3B268 (ONLINE.BIN 0x3BDC0): a text of the game's language by its key; strings are {u32 length, u32 ea}, r3 = where the
// result goes, r4 = the key (the result when there is no such text). The Controls menu's "SIXAXIS WIRELESS CONTROLLER"
// becomes the name of the controller in use (buttons.cpp).
bool localised_text_hook(PPUContext& c) {
    static const char KEY[] = "MEN_CON_WIRELESS";
    static thread_local bool inside = false;
    const u32 ea = (u32)c.r[4], out = (u32)c.r[3];
    if (c.r[4] >> 32 != sizeof(KEY) - 1 || inside || memcmp(gmem(ea), KEY, sizeof(KEY) - 1)) return false;
    const PPUContext saved = c;
    inside = true;
    call_indirect(c, g_online_image ? 0x3BDC0 : 0x3B268);   // the game's own text first
    inside = false;
    c = saved;
    const std::string game = gstr(ld32(out + 4), 160), name = buttons::controller_name(game);
    if (name != game) {
        static std::mutex m;
        static std::map<std::string, u32> copies;   // (never freed: one copy per name)
        std::lock_guard lk(m);
        u32& text = copies[name];
        if (!text) text = guest_string(name);
        st32(out, (u32)name.size());
        st32(out + 4, text);
    }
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
