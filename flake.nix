{
  description = "LumaCinema - Linux-first Wayland/Vulkan HDR cinema player and local media library";

  inputs = {
    nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";
  };

  outputs =
    { self, nixpkgs }:
    let
      system = "x86_64-linux";
      pkgs = import nixpkgs { inherit system; };
      lumacinema = pkgs.callPackage ./packaging/nix/package.nix { };
    in
    {
      packages.${system} = {
        default = lumacinema;
        inherit lumacinema;
      };

      devShells.${system}.default = pkgs.mkShell {
        name = "lumacinema-dev";

        nativeBuildInputs = with pkgs; [
          cmake
          ninja
          pkg-config
          python3
          rustc
          cargo
          rustfmt
          clippy
          wayland-scanner
          qt6.qtshadertools
          qt6.qtsvg
        ];

        buildInputs = with pkgs; [
          qt6.qtbase
          qt6.qtdeclarative
          qt6.qtmultimedia
          qt6.qtwayland
          vulkan-headers
          vulkan-loader
          libglvnd
          wayland
          wayland-protocols
          libplacebo
          ffmpeg
          mpv-unwrapped
          libass
          pipewire
          alsa-lib
          libsecret
          sqlite
          liburing
        ];

        shellHook = ''
          export QT_QUICK_CONTROLS_STYLE=Basic
        '';
      };
    };
}
