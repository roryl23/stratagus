{
  description = "Stratagus engine and development environment";

  inputs = {
    nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";
    third-party = {
      url = "github:roryl23/dependencies/21d836a5a01cd9165c745612d33b951de85c8889";
      flake = false;
    };
  };

  outputs =
    {
      nixpkgs,
      third-party,
      ...
    }:
    let
      system = "x86_64-linux";
      pkgs = nixpkgs.legacyPackages.${system};
      stratagus = pkgs.callPackage ./package.nix {
        src = ./.;
        thirdParty = third-party;
      };
    in
    {
      packages.${system}.default = stratagus;
      apps.${system}.default = {
        type = "app";
        program = pkgs.lib.getExe stratagus;
      };
      devShells.${system}.default = pkgs.mkShell {
        inputsFrom = [ stratagus ];
        packages = [ pkgs.gdb ];
        TIMIDITY_CFG = "${pkgs.freepats}/freepats.cfg";
      };
      checks.${system}.installed = pkgs.runCommand "stratagus-installed" { } ''
        # The engine exits with -1 for usage, including an explicit -h.
        ${stratagus}/bin/stratagus -h > help || test "$?" = 255
        grep -F 'Usage:' help
        for feature in ZLIB BZ2LIB VORBIS THEORA; do
          grep -qw "$feature" help
        done
        ${stratagus}/bin/png2stratagus > png-help || test "$?" = 1
        grep -F 'INFILE OUTFILE' png-help
        test -s ${stratagus}/bin/freepats/freepats.cfg
        for header in game-launcher gameutils tinyfiledialogs; do
          test -s "${stratagus}/include/stratagus-$header.h"
        done
        touch "$out"
      '';
    };
}
