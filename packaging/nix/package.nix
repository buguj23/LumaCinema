{
  lib,
  stdenv,
  rustPlatform,
  cmake,
  ninja,
  pkg-config,
  python3,
  qt6,
  vulkan-headers,
  vulkan-loader,
  libglvnd,
  wayland,
  wayland-protocols,
  wayland-scanner,
  libplacebo,
  ffmpeg,
  mpv-unwrapped,
  libass,
  pipewire,
  alsa-lib,
  libsecret,
  sqlite,
  liburing,
}:

let
  version = "0.7.0";

  lumaHub = rustPlatform.buildRustPackage {
    pname = "luma-hub";
    inherit version;

    src = lib.cleanSource ../../hub;

    cargoLock = {
      lockFile = ../../hub/Cargo.lock;
    };

    nativeBuildInputs = [
      pkg-config
    ];

    buildInputs = [
      sqlite
      liburing
    ];

    # Scanner unit tests expect runtime ffmpeg and dlopen image libraries outside the build sandbox.
    doCheck = false;
  };
in
stdenv.mkDerivation rec {
  pname = "lumacinema";
  inherit version;

  src = lib.cleanSource ../..;

  nativeBuildInputs = [
    cmake
    ninja
    pkg-config
    python3
    wayland-scanner
    qt6.wrapQtAppsHook
    qt6.qtshadertools
    qt6.qtsvg
  ];

  buildInputs = [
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
  ];

  cmakeFlags = [
    "-DBUILD_TESTING=OFF"
    "-DLUMA_REQUIRE_NATIVE_PLACEBO_ENGINE=ON"
    "-DENABLE_NVOF_PLUGIN=OFF"
  ];

  postInstall = ''
    install -Dm755 ${lumaHub}/bin/luma-hub $out/bin/luma-hub
    install -dm755 $out/lib/systemd/user
    substitute "$src/packaging/luma-hub.service.in" $out/lib/systemd/user/luma-hub.service \
      --replace-fail '@BINDIR@' "$out/bin"
  '';

  meta = with lib; {
    description = "Linux-first Wayland/Vulkan HDR cinema player and local media library";
    homepage = "https://github.com/buguj23/LumaCinema";
    license = with licenses; [
      mit
      lgpl21Plus
      lgpl3Plus
      asl20
      bsd3
      (licenses.cdla-permissive-20 or {
        spdxId = "CDLA-Permissive-2.0";
        fullName = "Community Data License Agreement Permissive 2.0";
        free = true;
      })
      isc
      (licenses.unicode-30 or {
        spdxId = "Unicode-3.0";
        fullName = "Unicode License v3";
        free = true;
      })
    ];
    platforms = [ "x86_64-linux" ];
    mainProgram = "luma-cinema";
  };
}
