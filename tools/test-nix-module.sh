#!/usr/bin/env bash
#
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Ethan Alexander
#
# Regression test for the NixOS module's protonBin handling and wallpiperctl
# wrapper:
# - a Proton package resolves to its steamcompattool/proton launcher
# - a launcher string is passed through unchanged
# - the old default-output string for proton-ge-bin is rejected
# - wallpiperctl is a high-priority wrapper exporting the service environment
#
set -euo pipefail

repo=${1:-$(cd "$(dirname "$0")/.." && pwd)}

result=$(nix eval --impure --json --expr "
let
  f = builtins.getFlake (toString $repo);
  nixpkgs = f.inputs.nixpkgs;
  pkgs = nixpkgs.legacyPackages.x86_64-linux;
  evalWith = portal: protonBin: (nixpkgs.lib.nixosSystem {
    system = \"x86_64-linux\";
    modules = [
      f.nixosModules.default
      ({ lib, ... }: {
        system.stateVersion = \"26.05\";
        fileSystems.\"/\" = { device = \"/dev/null\"; fsType = \"ext4\"; };
        boot.loader.grub.enable = false;
        services.xserver.enable = lib.mkForce false;
        services.wallpiper = {
          enable = true;
          inherit portal protonBin;
          extraEnvironment = { WALLPIPER_TEST_QUOTED = \"value with space\"; };
        };
      })
    ];
  }).config;
  failedAssertions = cfg: builtins.map (a: a.message) (builtins.filter (a: !a.assertion) cfg.assertions);
  valid = evalWith \"hyprland\" pkgs.proton-ge-bin;
  stringPath = evalWith \"hyprland\" \"/custom/path/proton\";
  bad = evalWith \"hyprland\" \"\${pkgs.proton-ge-bin}\";
  gnome = evalWith \"gnome\" pkgs.proton-ge-bin;
  wrapperPackages = builtins.filter
    (p: nixpkgs.lib.hasInfix \"wallpiper\" (p.name or \"\"))
    valid.environment.systemPackages;
  wrapper = builtins.head (builtins.filter
    (p: nixpkgs.lib.hasInfix \"wallpiperctl\" (p.name or \"\"))
    wrapperPackages);
  package = builtins.head (builtins.filter
    (p: nixpkgs.lib.hasInfix \"wallpiper-portal-hyprland\" (p.name or \"\"))
    wrapperPackages);
in {
  validEnv = valid.systemd.user.services.wallpiper.environment.WALLPIPER_PROTON_BIN;
  validFailed = failedAssertions valid;
  stringEnv = stringPath.systemd.user.services.wallpiper.environment.WALLPIPER_PROTON_BIN;
  stringFailed = failedAssertions stringPath;
  badFailed = failedAssertions bad;
  unitExec = valid.systemd.user.services.wallpiper.serviceConfig.ExecStart;
  wrapperText = wrapper.drvAttrs.text;
  wrapperPriority = wrapper.meta.priority or 5;
  packagePriority = package.meta.priority or 5;
  packagePath = toString package;
  packageInstallPhase = builtins.unsafeDiscardStringContext (package.drvAttrs.installPhase or \"\");
  packageIsInSystemPackages = builtins.any (p: (p.name or \"\") == (package.name or \"\")) valid.environment.systemPackages;
  wrapperIsInSystemPackages = builtins.any (p: (p.name or \"\") == (wrapper.name or \"\")) valid.environment.systemPackages;
  gnomeSessionHasPackage = builtins.any
    (p: nixpkgs.lib.hasInfix \"wallpiper\" (p.name or \"\"))
    gnome.services.desktopManager.gnome.sessionPath;
}
")

python3 - "$result" <<'PY'
import json
import sys

data = json.loads(sys.argv[1])
wrapper_text = data["wrapperText"]
checks = [
    (
        "package resolves steamcompattool/proton",
        data["validEnv"].endswith("steamcompattool/proton"),
        data["validEnv"],
    ),
    (
        "string path passes through",
        data["stringEnv"] == "/custom/path/proton",
        data["stringEnv"],
    ),
    (
        "package has no failed assertions",
        len(data["validFailed"]) == 0,
        data["validFailed"],
    ),
    (
        "string path has no failed assertions",
        len(data["stringFailed"]) == 0,
        data["stringFailed"],
    ),
    (
        "proton-ge-bin default output string is rejected",
        len(data["badFailed"]) == 1,
        data["badFailed"],
    ),
    (
        "unit uses wrapped wallpiperd binary",
        data["unitExec"].endswith("/bin/wallpiperd"),
        data["unitExec"],
    ),
    (
        "wrapper and package are installed together",
        data["packageIsInSystemPackages"] and data["wrapperIsInSystemPackages"],
        data,
    ),
    (
        "wrapper has higher priority than package",
        data["wrapperPriority"] < data["packagePriority"],
        (data["wrapperPriority"], data["packagePriority"]),
    ),
    (
        "GNOME session path still includes package",
        data["gnomeSessionHasPackage"],
        data,
    ),
    (
        "wrapper exports portal configuration",
        "export WALLPIPER_PORTAL=hyprland" in wrapper_text
        and f"export WALLPIPER_PROTON_BIN={data['validEnv']}" in wrapper_text,
        wrapper_text,
    ),
    (
        "wrapper exports extraEnvironment safely",
        "export WALLPIPER_TEST_QUOTED='value with space'" in wrapper_text,
        wrapper_text,
    ),
    (
        "package wraps daemon and ctl with media runtime libraries",
        "wrapProgram $out/libexec/wallpiper/wallpiperd" in data["packageInstallPhase"]
        and "wrapProgram $out/libexec/wallpiper/wallpiperctl" in data["packageInstallPhase"]
        and "vulkan-loader" in data["packageInstallPhase"]
        and "gnutls" in data["packageInstallPhase"]
        and "libvdpau" in data["packageInstallPhase"]
        and "python3" in data["packageInstallPhase"],
        data["packageInstallPhase"],
    ),
    (
        "wrapper execs package wallpiperctl",
        f'exec {data["packagePath"]}/libexec/wallpiper/wallpiperctl "$@"'
        in wrapper_text,
        wrapper_text,
    ),
]

failed = False
for name, ok, value in checks:
    if ok:
        print(f"PASS {name}")
    else:
        failed = True
        print(f"FAIL {name}: {value}", file=sys.stderr)
sys.exit(1 if failed else 0)
PY

echo "all nix module regression checks passed"
