{
  lib,
  stdenv,
  cmake,
  ninja,
  pkg-config,
  SDL2,
  SDL2_image,
  SDL2_mixer,
  bzip2,
  freepats,
  libmng,
  libogg,
  libpng,
  libtheora,
  libvorbis,
  libx11,
  lua5_1,
  toluapp,
  zlib,
  src,
  thirdParty,
}:
stdenv.mkDerivation {
  pname = "stratagus";
  version = "3.3.3";

  src = lib.fileset.toSource {
    root = src;
    fileset = lib.fileset.unions [
      (src + /CMakeLists.txt)
      (src + /cmake)
      (src + /cmake_uninstall.cmake.in)
      (src + /doc/stratagus.6)
      (src + /gameheaders)
      (src + /src)
      (src + /tools/genversion.cpp)
      (src + /tools/png2stratagus.cpp)
    ];
  };

  # Guisan, mDNS and spiritless_po are part of the pinned dependencies tree.
  postUnpack = ''
    ln -s ${thirdParty} "$sourceRoot/third-party"
  '';

  strictDeps = true;
  nativeBuildInputs = [
    cmake
    ninja
    pkg-config
    toluapp
  ];
  buildInputs = [
    SDL2
    SDL2_image
    SDL2_mixer
    bzip2
    libmng
    libogg
    libpng
    libtheora
    libvorbis
    libx11
    lua5_1
    toluapp
    zlib
  ];

  cmakeFlags = [
    "-DBUILD_TESTING=OFF"
    "-DENABLE_DEV=ON"
    "-DGAMEDIR:STRING=bin"
    "-DDOWNLOAD_FREEPATS=OFF"
  ];

  # Stratagus looks for these patches next to the running executable.
  postInstall = ''
    ln -s ${freepats} "$out/bin/freepats"
  '';

  meta = {
    description = "Real-time strategy game engine for War1gus and other games";
    mainProgram = "stratagus";
    license = lib.licenses.gpl2Only;
    platforms = [ "x86_64-linux" ];
  };
}
