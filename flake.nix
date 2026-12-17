{
  description = "Linux system monitor (CPU, RAM, network traffic) written in C++17";

  inputs = {
    nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";
  };

  outputs = { self, nixpkgs }:
    let
      supportedSystems = [
        "x86_64-linux"
        "aarch64-linux"
      ];
      forAllSystems = nixpkgs.lib.genAttrs supportedSystems;
      pkgsFor = system: nixpkgs.legacyPackages.${system};
    in
    {
      packages = forAllSystems (system:
        let
          pkgs = pkgsFor system;
        in
        rec {
          sys_monitor = pkgs.stdenv.mkDerivation {
            pname = "sys_monitor";
            version = "0.1.0";
            src = ./.;

            buildPhase = ''
              runHook preBuild
              $CXX -std=c++17 -O2 -Wall -Wextra -pthread sys_monitor.cpp -o sys_monitor
              runHook postBuild
            '';

            installPhase = ''
              runHook preInstall
              install -Dm755 sys_monitor "$out/bin/sys_monitor"
              runHook postInstall
            '';

            meta = with pkgs.lib; {
              description = "Lightweight Linux system monitor reading /proc";
              platforms = platforms.linux;
              mainProgram = "sys_monitor";
            };
          };

          default = sys_monitor;
        });

      apps = forAllSystems (system: {
        default = {
          type = "app";
          program = "${self.packages.${system}.default}/bin/sys_monitor";
        };
      });

      devShells = forAllSystems (system:
        let
          pkgs = pkgsFor system;
        in
        {
          default = pkgs.mkShell {
            inputsFrom = [ self.packages.${system}.default ];
            packages = with pkgs; [
              gdb
              clang-tools
            ];
          };
        });
    };
}