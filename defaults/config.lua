-- HyperBlood's default configuration as a Lua script.
--
-- Copy this file to ~/.config/hyprblood/config.lua (or point HYPRBLOOD_CONFIG
-- at it) and edit. hyprblood runs it with Lua 5.4 and turns the result into
-- the same `key = value` lines the plain `config` file uses, so anything Lua
-- can do is allowed: local variables, loops, conditionals, helper functions,
-- os.getenv(), string concatenation.
--
-- `config.lua` wins over a plain `config` file when both exist. A config file
-- (plain or Lua) replaces the whole default keymap and takes over the session:
-- start the bar and wallpaper yourself with exec_once if you want them.
--
-- Globals:
--   gaps        integer 0..64       px around and between tiled windows
--   kb_layout   string              xkb layout ("us", "de", ...)
--   kb_variant  string              xkb variant ("" for none)
--   kb_options  string              xkb options ("ctrl:nocaps", ...)
--   kb_repeat   { rate, delay }     keys/s and ms before repeat starts
--
-- Functions:
--   bind(mods, key, action[, argument])
--   bind("SUPER, Return, spawn foot")         -- or one Hyprland-style line
--   exec_once(command)                        -- run when the session starts (max 8)

gaps = 10
kb_layout = "us"
kb_variant = ""
kb_options = ""
kb_repeat = { 25, 600 }

-- ── session ───────────────────────────────────────────────────────────────
exec_once("swaybg -i " .. os.getenv("HOME") .. "/.config/hyprblood/wallpaper.png")
exec_once("waybar -c " .. os.getenv("HOME") .. "/.config/hyprblood/waybar/config.jsonc -s " .. os.getenv("HOME") .. "/.config/hyprblood/waybar/style.css")

-- ── windows and session ───────────────────────────────────────────────────
bind("SUPER", "Return", "spawn", "foot")
-- the launcher opens wofi with the shipped HyperBlood theme; hyprblood exports
-- HYPRBLOOD_DEFAULTS (the defaults/ folder next to the binary) to its children
bind("SUPER", "D", "spawn", 'sh "$HYPRBLOOD_DEFAULTS/wofi.sh"')
bind("SUPER", "Q", "close")
bind("SUPER", "C", "close")
bind("SUPER SHIFT", "Q", "quit")
bind("SUPER", "Escape", "quit")
bind("SUPER SHIFT", "Escape", "quit")
bind("SUPER SHIFT", "R", "reload")

-- ── focus and stacking ────────────────────────────────────────────────────
bind("SUPER", "J", "focus next")
bind("SUPER", "K", "focus prev")
bind("SUPER SHIFT", "J", "swap next")
bind("SUPER SHIFT", "K", "swap prev")

-- ── window state ──────────────────────────────────────────────────────────
bind("SUPER", "F", "fullscreen")
bind("SUPER", "V", "float")

-- ── workspaces 1..9 (a loop instead of 18 lines) ──────────────────────────
for n = 1, 9 do
    bind("SUPER", tostring(n), "workspace " .. n)
    bind("SUPER SHIFT", tostring(n), "movetoworkspace " .. n)
end
