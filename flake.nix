{
  description = "oklang development shell";

  inputs = {
    nixpkgs.url = "nixpkgs";
    #nixpkgs.url = "github:NixOS/nixpkgs/nixos-26.05";
  };

  outputs = { self, nixpkgs }:
    let
      system = "x86_64-linux";
      pkgs = import nixpkgs { inherit system; };
    in
    {
      devShells.${system}.default = pkgs.mkShell {
        packages = with pkgs; [
          gcc
          cmake
          ninja
          git
        ];

        CMAKE_EXPORT_COMPILE_COMMANDS = "ON";
      };
    };
}
