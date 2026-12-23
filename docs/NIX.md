## NixOS / Nix flake

The repository ships a flake with portal-specific packages and a NixOS module.
Only `x86_64-linux` is supported.

### Packages

```sh
# Core only (no portal)
$ nix build .#wallpiper
```

The flake intentionally exposes only the core package as a build output.
Portal-specific packages are built on demand by the NixOS module for the
single portal selected via `services.wallpiper.portal`, so unrelated portals
(and their desktop dependencies) are never built.

Each portal package installs all binaries together in
`$out/libexec/wallpiper/` so `wallpiperd` can find its portal, preload shim,
Vulkan layer, and `dwmapi.dll`. `wallpiperd` and `wallpiperctl` are exposed on
`PATH` through `$out/bin`. The NixOS module also installs a higher-priority
`wallpiperctl` wrapper (see below) so control commands work from a normal
shell without manually exporting the daemon's environment.

### NixOS module

Add the flake as an input and import `nixosModules.default`:

```nix
{
  inputs = {
    nixpkgs.url = "github:NixOS/nixpkgs/nixos-26.05";
    wallpiper.url = "github:shdwmtr/wallpiper";
  };

  outputs = { nixpkgs, wallpiper, ... }: {
    nixosConfigurations.myhost = nixpkgs.lib.nixosSystem {
      system = "x86_64-linux";
      modules = [
        ./configuration.nix
        wallpiper.nixosModules.default
        {
          services.wallpiper = {
            enable = true;
            portal = "hyprland";
            steamRoot = "/home/alice/.local/share/Steam";
          };
        }
      ];
    };
  };
}
```

Or with the local checkout:
`wallpiper.url = "path:/home/alice/Projects/wallpiper";`

The module installs the portal package system-wide and runs `wallpiperd` as a
systemd user service (`systemd.user.services.wallpiper`) started with
`graphical-session.target`. The service pulls the live `WAYLAND_DISPLAY`,
`XDG_RUNTIME_DIR`, and `XDG_CURRENT_DESKTOP` values from the systemd user
manager (and adds them to the display-manager import list) instead of
hardcoding them. It maps the options below to the environment variables
documented in [ENVIRONMENT_VARIABLES.md](./ENVIRONMENT_VARIABLES.md).

| Option | Env var | Default | Notes |
| --- | --- | --- | --- |
| `services.wallpiper.enable` | – | `false` | Enables the module. |
| `services.wallpiper.portal` | `WALLPIPER_PORTAL` | – (required) | One of `gnome`, `kde`, `hyprland`, `sway`, `cosmic`, `i3`. Selects the matching package. |
| `services.wallpiper.package` | – | portal package | Override the package. |
| `services.wallpiper.tempDir` | `WALLPIPER_TEMP_DIR` | `/tmp/wallpiper` | Ephemeral files and sockets. |
| `services.wallpiper.runtimeDir` | `WALLPIPER_RUNTIME_DIR` | unset | Defaults to `$XDG_STATE_HOME/wallpiper`. |
| `services.wallpiper.steamRoot` | `WALLPIPER_STEAM_ROOT` | unset | Absolute path; auto-detected when unset. |
| `services.wallpiper.protonBin` | `WALLPIPER_PROTON_BIN` | unset | Path to the `proton` launcher, or a Proton package such as `pkgs.proton-ge-bin`. Auto-detected under Steam when unset. |
| `services.wallpiper.weExe` | `WALLPIPER_WE_EXE` | unset | Wallpaper Engine executable path. |
| `services.wallpiper.wineBin` | `WALLPIPER_WINE_BIN` | unset | Wine binary for control commands. |
| `services.wallpiper.captureRenderNode` | `WALLPIPER_CAPTURE_RENDER_NODE` | unset | DRM render node as `major:minor`. |
| `services.wallpiper.weUiScaleFactor` | `WALLPIPER_WE_UI_SCALE_FACTOR` | unset | Integer, float, or string. |
| `services.wallpiper.trayOpts` | `WALLPIPER_TRAY_OPTS` | `native` | `native`, `notray`, or `passthrough`. |
| `services.wallpiper.debug` | `WALLPIPER_DEBUG` | `false` | Sets `WALLPIPER_DEBUG=1` on the wallpiperd service for verbose diagnostics. |
| `services.wallpiper.extraEnvironment` | – | `{}` | Extra environment variables for the service and the `wallpiperctl` wrapper. |
| `services.wallpiper.systemd.enable` | – | `true` | Set to `false` to only install the package and manage the daemon yourself. |

### Proton and Vulkan runtime

`wallpiperd` spawns Wallpaper Engine through Proton outside Steam's FHS
sandbox. On NixOS that sandbox normally provides `libvulkan.so.1` and
`python3` (Proton's launcher uses a `#!/usr/bin/env python3` shebang), while
the systemd user unit has a restricted `PATH`. Proton's bundled FFmpeg media
stack (used by `winedmo` for video wallpapers) also links against `gnutls`
and `libvdpau`, which are not bundled with Proton and may not be exposed by
`programs.nix-ld.libraries`. The Nix package wraps both `wallpiperd` and
`wallpiperctl` to prepend nixpkgs' `vulkan-loader`, `gnutls`, and `libvdpau`
to `LD_LIBRARY_PATH` and `python3` to `PATH`; the Proton launcher and
Wine/DXVK processes inherit both. No store paths or NixOS-specific behavior
are hardcoded in the C code.

The NixOS module wraps `wallpiperctl` with the same configured environment
(`WALLPIPER_PORTAL`, `WALLPIPER_STEAM_ROOT`, `WALLPIPER_PROTON_BIN`,
`WALLPIPER_WINE_BIN`, render node, debug flags, and
`services.wallpiper.extraEnvironment`) and executes the package's wrapped
binary. This lets `wallpiperctl set`, `wallpiperctl pause`, and other
Wallpaper Engine control commands find and invoke Wine from a regular shell.
The module wrapper has higher priority than the package's raw `wallpiperctl`
symlink and is installed through `environment.systemPackages` alongside the
package.

For `services.wallpiper.protonBin`, pass the Proton package directly or a
launcher path:

```nix
services.wallpiper.protonBin = pkgs.proton-ge-bin;
# or explicitly:
# services.wallpiper.protonBin = "${pkgs.proton-ge-bin.steamcompattool}/proton";
```

Do not interpolate the default output with `"${pkgs.proton-ge-bin}"`: that
output is a warning text file, not the Proton directory. The module asserts
against this common mistake and resolves the package's `steamcompattool`
output automatically.

### Desktop notes

- **GNOME:** The extension is installed system-wide and the package is added to
  `services.desktopManager.gnome.sessionPath` so the `Wallpiper` typelib and
  library resolve. Enable the extension once, then log out and back in:

  ```sh
  $ gnome-extensions enable wallpiper-gnome@wallpiper.dev
  ```

  The derivation patches the extension `shell-version` and the mutter
  pkg-config API version to match the nixpkgs GNOME release.

  The GNOME portal runs inside `gnome-shell`, so it does not inherit the
  `wallpiperd` service environment. For verbose diagnostics of the GNOME
  portal, set `WALLPIPER_DEBUG=1` in the GNOME session environment (for
  example `~/.config/environment.d/90-wallpiper.conf`), log out and back in,
  then check the user journal for `gnome-shell`.
- **KDE:** The QML plugin is installed to the Qt 6 QML import path and the
  Plasma wallpaper package to `share/plasma/wallpapers/dev.wallpiper.kde`.
  Select **Wallpiper** from System Settings → Wallpaper → Wallpaper type and
  restart plasmashell (or log out and back in).

  The KDE portal runs inside `plasmashell`, so it does not inherit the
  `wallpiperd` service environment. For verbose diagnostics of the KDE
  portal, set `WALLPIPER_DEBUG=1` in the Plasma session environment (for
  example `~/.config/plasma-workspace/env/wallpiper.sh`), log out and back in,
  then check the user journal for `plasmashell`.
- **Hyprland / Sway / COSMIC / i3:** No extra desktop plugin is needed; set
  `services.wallpiper.portal` to the matching compositor.

### Local development

```sh
$ nix flake check
$ nix build .#wallpiper
```

`flake.lock` pins nixpkgs to `nixos-26.05`, which matches the GNOME Shell 50 /
mutter 18 (`libmutter-18`) ABI expected by the GNOME portal.
