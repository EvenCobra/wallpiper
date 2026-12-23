# Environment Variables

## WALLPIPER_DEBUG
**DEFAULT**: unset

**DESCRIPTION**: Set to `1` to enable verbose diagnostic logging on stderr.
Any other value (or leaving it unset) keeps verbose logging off. Each line is
prefixed with `[wallpiper:<component>]`, where the component names the daemon,
portal, or subsystem that emitted it.

This is intended for troubleshooting startup, portal selection, socket
binding, render-node detection, EGL/Vulkan dmabuf import, and capture
failures.

Where the diagnostics appear:
* `wallpiperd` logs to stderr, which the NixOS systemd user service captures
  in the journal (`journalctl --user -u wallpiper -f`).
* Wayland portal processes spawned by `wallpiperd` inherit its environment,
  so setting `WALLPIPER_DEBUG=1` on `wallpiperd` is enough; their log is
  written alongside the daemon's portal log (for example
  `/tmp/wallpiperd-portal-<name>.log` under the configured temp directory).
* The GNOME Shell and KDE Plasma portals run inside `gnome-shell` /
  `plasmashell`, not as children of `wallpiperd`, so they do **not** inherit
  the daemon's environment. To diagnose those portals, also set
  `WALLPIPER_DEBUG=1` in the desktop session's environment (for example
  `~/.config/environment.d/90-wallpiper.conf` or
  `~/.config/plasma-workspace/env/wallpiper.sh`), log out and back in, and
  check the user journal around `gnome-shell` or `plasmashell`.

## WALLPIPER_PORTAL (*)
**DESCRIPTION**: Which portal to use: hyprland, sway, cosmic, i3, gnome, kde.

## WALLPIPER_STEAM_ROOT
**DEFAULT**: auto-detected (`~/.local/share/Steam`, `~/.steam/steam`, `~/.steam/root`, or the Flatpak path)

**DESCRIPTION**: Your Steam library root.

## WALLPIPER_PROTON_BIN
**DEFAULT**: auto-detected under compatibilitytools.d/*/proton or steamapps/common/Proton */proton

**DESCRIPTION**: Path to the proton binary to run Wallpaper Engine with. On NixOS this must point at the `proton` launcher (for `nixpkgs`'s `proton-ge-bin`, use the `steamcompattool` output); the NixOS module also accepts the package directly.

## WALLPIPER_WE_EXE
**DEFAULT**: `$WALLPIPER_STEAM_ROOT/steamapps/common/wallpaper_engine/wallpaper64.exe`

**DESCRIPTION**: Path to Wallpaper Engine's executable.

## WALLPIPER_TEMP_DIR
**DEFAULT**: /tmp/wallpiper

**DESCRIPTION**: Directory used for ephemeral, session-scoped files, control sockets, the Vulkan capture 
layer's search path, tracked renderer PIDs, etc.

## WALLPIPER_RUNTIME_DIR
**DEFAULT**: `$XDG_STATE_HOME/wallpiper`, or `~/.local/state/wallpiper`

**DESCRIPTION**: Directory used for state that should persist across reboots.

## WALLPIPER_WE_UI_SCALE_FACTOR
**DEFAULT**: unset (no scaling override)

**DESCRIPTION**: Forces N scale factor on Wallpaper Engine's properties-panel process. Not auto-detected.

## WALLPIPER_TRAY_OPTS
**DEFAULT**: native

**DESCRIPTION**: Controls how the Wallpaper Engine tray icon is translated.

**OPTIONS**: [`native`, `notray`, `passthrough`]
* `native`: over org.kde.StatusNotifierItem/dbusmenu. Supports all portals.
* `notray`: no tray rendered at all
* `passthrough`: pushes a raw legacy XEmbed tray icon, which only appears if your desktop runs a legacy tray host.
