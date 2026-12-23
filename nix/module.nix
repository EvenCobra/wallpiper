{ self }:
{ config, lib, pkgs, ... }:

let
  cfg = config.services.wallpiper;
  portalNames = [ "gnome" "kde" "hyprland" "sway" "cosmic" "i3" ];

  # Build only the portal selected by the user, using the system's nixpkgs so
  # the mutter/Qt dependencies match the desktop environment.
  package =
    if cfg.package != null then cfg.package
    else if cfg.portal == null then null
    else pkgs.callPackage ./package.nix {
      src = self;
      portal = cfg.portal;
    };

  sessionEnvVars =
    [
      "WAYLAND_DISPLAY"
      "XDG_RUNTIME_DIR"
      "XDG_CURRENT_DESKTOP"
    ]
    ++ lib.optional (cfg.portal == "hyprland") "HYPRLAND_INSTANCE_SIGNATURE";

  # Accept either a Proton launcher path or a Proton package (for example
  # `pkgs.proton-ge-bin`). Proton packages expose their launcher in the
  # `steamcompattool` output rather than in their default output.
  protonBinIsPackage = builtins.isAttrs cfg.protonBin && lib.isDerivation cfg.protonBin;
  protonBinPath =
    if cfg.protonBin == null then null
    else if protonBinIsPackage then
      let
        base = cfg.protonBin.steamcompattool or cfg.protonBin;
      in
      "${base}/proton"
    else cfg.protonBin;

  # Default output of nixpkgs' proton-ge-bin is a warning text file. Compare
  # against it when the package exists in this nixpkgs to catch the common
  # `protonBin = "${pkgs.proton-ge-bin}"` mistake.
  protonGeDefault =
    if builtins.hasAttr "proton-ge-bin" pkgs
    then "${pkgs.proton-ge-bin}"
    else null;

  baseEnv = {
    WALLPIPER_PORTAL = cfg.portal;
    WALLPIPER_TEMP_DIR = cfg.tempDir;
    WALLPIPER_TRAY_OPTS = cfg.trayOpts;
  }
  // lib.optionalAttrs (cfg.steamRoot != null) {
    WALLPIPER_STEAM_ROOT = cfg.steamRoot;
  }
  // lib.optionalAttrs (protonBinPath != null) {
    WALLPIPER_PROTON_BIN = protonBinPath;
  }
  // lib.optionalAttrs (cfg.weExe != null) {
    WALLPIPER_WE_EXE = cfg.weExe;
  }
  // lib.optionalAttrs (cfg.wineBin != null) {
    WALLPIPER_WINE_BIN = cfg.wineBin;
  }
  // lib.optionalAttrs (cfg.runtimeDir != null) {
    WALLPIPER_RUNTIME_DIR = cfg.runtimeDir;
  }
  // lib.optionalAttrs (cfg.captureRenderNode != null) {
    WALLPIPER_CAPTURE_RENDER_NODE = cfg.captureRenderNode;
  }
  // lib.optionalAttrs (cfg.weUiScaleFactor != null) {
    WALLPIPER_WE_UI_SCALE_FACTOR =
      if builtins.isFloat cfg.weUiScaleFactor
      then builtins.toJSON cfg.weUiScaleFactor
      else toString cfg.weUiScaleFactor;
  }
  // lib.optionalAttrs cfg.debug {
    WALLPIPER_DEBUG = "1";
  }
  // cfg.extraEnvironment;

  # The package wraps wallpiperctl with the runtime libraries/PATH needed to
  # launch Wine; this wrapper supplies the configured daemon environment so
  # control commands work from a regular shell.
  wallpiperctlWrapper = pkgs.writeShellScriptBin "wallpiperctl" ''
    ${lib.concatStringsSep "\n" (lib.mapAttrsToList (name: value: "export ${lib.escapeShellArg name}=${lib.escapeShellArg value}") baseEnv)}
    exec ${lib.escapeShellArg "${package}/libexec/wallpiper/wallpiperctl"} "$@"
  '';
in
{
  options.services.wallpiper = {
    enable = lib.mkEnableOption "Wallpiper, a native Wallpaper Engine translation layer";

    portal = lib.mkOption {
      type = lib.types.nullOr (lib.types.enum portalNames);
      default = null;
      example = "hyprland";
      description = ''
        Desktop portal to install and run. This selects the matching
        `wallpiper-portal-<name>` package and sets `WALLPIPER_PORTAL`.
        `gnome` and `kde` also install their Shell extension / Plasma
        Wallpaper plugin.
      '';
    };

    package = lib.mkOption {
      type = lib.types.nullOr lib.types.package;
      default = null;
      description = ''
        Override the wallpiper package. By default the portal-specific
        package matching {option}`services.wallpiper.portal` is used.
      '';
    };

    tempDir = lib.mkOption {
      type = lib.types.str;
      default = "/tmp/wallpiper";
      description = "Directory for ephemeral wallpiper files and sockets (`WALLPIPER_TEMP_DIR`).";
    };

    runtimeDir = lib.mkOption {
      type = lib.types.nullOr lib.types.str;
      default = null;
      example = "/home/alice/.local/state/wallpiper";
      description = ''
        Persistent state directory (`WALLPIPER_RUNTIME_DIR`). When unset,
        wallpiper uses `$XDG_STATE_HOME/wallpiper` or
        `~/.local/state/wallpiper`.
      '';
    };

    steamRoot = lib.mkOption {
      type = lib.types.nullOr lib.types.str;
      default = null;
      example = "/home/alice/.local/share/Steam";
      description = ''
        Steam library root (`WALLPIPER_STEAM_ROOT`). Use an absolute path;
        when unset wallpiper auto-detects common Steam locations.
      '';
    };

    protonBin = lib.mkOption {
      type = lib.types.nullOr (lib.types.either lib.types.package lib.types.str);
      default = null;
      example = "pkgs.proton-ge-bin";
      description = ''
        Path to the Proton launcher (`WALLPIPER_PROTON_BIN`), or a Proton
        package such as `pkgs.proton-ge-bin`. When a package is given, its
        `steamcompattool` output's `proton` launcher is used. Do not
        interpolate the package's default output
        (`"''${pkgs.proton-ge-bin}"`): for `proton-ge-bin` that output is only
        a warning text file, not a readable directory. When unset wallpiper
        auto-detects a Proton installation under Steam.
      '';
    };

    weExe = lib.mkOption {
      type = lib.types.nullOr lib.types.str;
      default = null;
      example = "/home/alice/.local/share/Steam/steamapps/common/wallpaper_engine/wallpaper64.exe";
      description = ''
        Path to Wallpaper Engine's executable (`WALLPIPER_WE_EXE`). Defaults
        to the path under {option}`services.wallpiper.steamRoot`.
      '';
    };

    wineBin = lib.mkOption {
      type = lib.types.nullOr lib.types.str;
      default = null;
      example = "/home/alice/.local/share/Steam/compatibilitytools.d/GE-Proton11-5/files/bin/wine";
      description = ''
        Path to the Wine binary used for control commands (`WALLPIPER_WINE_BIN`).
        Normally derived from the Proton installation.
      '';
    };

    captureRenderNode = lib.mkOption {
      type = lib.types.nullOr lib.types.str;
      default = null;
      example = "226:1";
      description = ''
        DRM render node as `major:minor` for the renderer to use
        (`WALLPIPER_CAPTURE_RENDER_NODE`). Auto-detected from the active
        portal when unset.
      '';
    };

    weUiScaleFactor = lib.mkOption {
      type = lib.types.nullOr (lib.types.either lib.types.int (lib.types.either lib.types.float lib.types.str));
      default = null;
      example = 1.5;
      description = ''
        Forces a scale factor on Wallpaper Engine's properties panel
        (`WALLPIPER_WE_UI_SCALE_FACTOR`).
      '';
    };

    trayOpts = lib.mkOption {
      type = lib.types.enum [ "native" "notray" "passthrough" ];
      default = "native";
      description = ''
        How the Wallpaper Engine tray icon is translated
        (`WALLPIPER_TRAY_OPTS`):
        - `native`: over StatusNotifierItem/dbusmenu (supported by all portals)
        - `notray`: no tray icon
        - `passthrough`: legacy XEmbed tray icon
      '';
    };

    debug = lib.mkOption {
      type = lib.types.bool;
      default = false;
      description = ''
        Enable verbose diagnostic logging by setting `WALLPIPER_DEBUG=1` on
        the wallpiperd user service. Wayland portal processes spawned by the
        daemon inherit this. For the GNOME and KDE portals, which run inside
        gnome-shell/plasmashell, also put `WALLPIPER_DEBUG=1` in that desktop
        session's environment (for example `~/.config/environment.d/` or
        `~/.config/plasma-workspace/env/`) and restart the shell.
      '';
    };

    extraEnvironment = lib.mkOption {
      type = lib.types.attrsOf lib.types.str;
      default = { };
      example = { WALLPIPER_DEBUG = "1"; };
      description = ''
        Extra environment variables passed to the wallpiperd user service and
        the `wallpiperctl` wrapper.
      '';
    };

    systemd.enable = lib.mkOption {
      type = lib.types.bool;
      default = true;
      description = "Run wallpiperd as a systemd user service in the graphical session.";
    };
  };

  config = lib.mkIf cfg.enable (lib.mkMerge [
    {
      assertions = [
        {
          assertion = cfg.portal != null;
          message = "services.wallpiper.portal must be set to one of: ${lib.concatStringsSep ", " portalNames}.";
        }
        {
          assertion = cfg.protonBin == null
            || protonBinIsPackage
            || protonGeDefault == null
            || cfg.protonBin != protonGeDefault;
          message = "services.wallpiper.protonBin was set to the default output of pkgs.proton-ge-bin, which is a warning text file. Pass `pkgs.proton-ge-bin` directly instead.";
        }
      ];
    }

    (lib.mkIf (cfg.portal != null) {
      # Give the configured wrapper priority over the raw `$out/bin/wallpiperctl`
      # symlink while keeping the package's `wallpiperd`, portal, and GNOME
      # session paths intact.
      environment.systemPackages = [ package (lib.hiPrio wallpiperctlWrapper) ];

      services.desktopManager.gnome.sessionPath = lib.mkIf (cfg.portal == "gnome") [ package ];

      # Ensure sessions started through the display-manager wrapper import the
      # live Wayland/desktop variables into the systemd user manager.
      services.xserver.displayManager.importedVariables = sessionEnvVars;

      systemd.user.services.wallpiper = lib.mkIf cfg.systemd.enable {
        description = "Wallpiper daemon";
        wantedBy = [ "graphical-session.target" ];
        partOf = [ "graphical-session.target" ];
        after = [ "graphical-session.target" ];
        path = [ pkgs.fontconfig ];
        environment = baseEnv;
        serviceConfig = {
          Type = "simple";
          ExecStart = "${package}/bin/wallpiperd";
          Restart = "on-failure";
          RestartSec = 2;
          # Pull the current session values from the systemd user manager
          # rather than baking them in at build time.
          PassEnvironment = sessionEnvVars;
        };
        unitConfig.StartLimitIntervalSec = 0;
      };
    })
  ]);
}
