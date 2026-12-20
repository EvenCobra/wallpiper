{
  description = "Nix flake for wallpiper, a native Wallpaper Engine translation layer for Linux";

  inputs.nixpkgs.url = "github:NixOS/nixpkgs/nixos-26.05";

  outputs = { self, nixpkgs }:
    let
      systems = [ "x86_64-linux" ];
      forAllSystems = f: nixpkgs.lib.genAttrs systems (system: f system);

      mkPackage = system: portal:
        nixpkgs.legacyPackages.${system}.callPackage ./nix/package.nix {
          src = self;
          inherit portal;
        };
    in
    {
      packages = forAllSystems (system:
        let
          core = mkPackage system null;
        in
        {
          default = core;
          wallpiper = core;
        }
      );

      nixosModules.default = import ./nix/module.nix { inherit self; };
      nixosModules.wallpiper = self.nixosModules.default;
    };
}
