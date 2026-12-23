{ lib
, stdenv
, src
, portal ? null
, pkg-config
, makeWrapper
, cmake
, ninja
, dbus
, vulkan-headers
, vulkan-loader
, python3
, fontconfig
, wayland
, wayland-protocols
, wayland-scanner
, libgbm
, mesa
, libGL
, libx11
, libxrandr
, libxcb
, mutter
, gnome-shell
, glib
, gobject-introspection
, gdk-pixbuf
, graphene
, cairo
, gsettings-desktop-schemas
, libxfixes
, libxi
, at-spi2-core
, libxkbcommon
, lcms2
, pixman
, libdrm
, gnutls
, libvdpau
, qt6
, kdePackages
}:

let
  mutterApi = mutter.passthru.libmutter_api_version or "18";
  gnomeShellMajor = lib.versions.major gnome-shell.version;
  isWaylandPortal = builtins.elem portal [ "hyprland" "sway" "cosmic" ];
  isGnome = portal == "gnome";
  isKde = portal == "kde";
  isI3 = portal == "i3";

  # Proton's bundled FFmpeg (used by winedmo for Wallpaper Engine video
  # wallpapers) links against these libraries, which are not included in the
  # Proton tarball and are not guaranteed to be exposed on NixOS.
  protonRuntimeLibraries = [
    vulkan-loader
    (lib.getLib gnutls)
    (lib.getLib libvdpau)
  ];
  runtimeLibraryPath = lib.makeLibraryPath protonRuntimeLibraries;
  runtimeBinPath = lib.makeBinPath [ python3 ];

  baseBuildInputs = [
    dbus
    vulkan-headers
    fontconfig
  ];

  portalBuildInputs =
    if isWaylandPortal then
      [ wayland wayland-protocols libgbm mesa libGL libx11 libxrandr ]
    else if isI3 then
      [ libxcb ]
    else if isGnome then
      [ mutter.dev mutter gobject-introspection glib cairo gsettings-desktop-schemas wayland libgbm mesa libGL libdrm libxrandr libx11 libxfixes libxi at-spi2-core libxkbcommon lcms2 pixman gdk-pixbuf graphene ]
    else if isKde then
      [ qt6.qtbase qt6.qtdeclarative libGL mesa vulkan-headers vulkan-loader libx11 libxrandr ]
    else
      [ ];

  portalNativeBuildInputs =
    if isWaylandPortal then
      [ wayland-scanner ]
    else if isGnome then
      [ gobject-introspection ]
    else if isKde then
      [ cmake ninja kdePackages.extra-cmake-modules ]
    else
      [ ];
in
stdenv.mkDerivation {
  pname = if portal == null then "wallpiper" else "wallpiper-portal-${portal}";
  version = "2.1.0";
  inherit src;

  dontWrapQtApps = true;
  dontConfigure = isKde;

  nativeBuildInputs = [
    pkg-config
    makeWrapper
  ] ++ portalNativeBuildInputs;

  buildInputs = baseBuildInputs ++ portalBuildInputs;

  postPatch = lib.optionalString isGnome ''
    substituteInPlace programs/wallpiper-portal-gnome/native/Makefile \
      --replace-fail "libmutter-18" "libmutter-${mutterApi}" \
      --replace-fail "mutter-cogl-18" "mutter-cogl-${mutterApi}" \
      --replace-fail "mutter-clutter-18" "mutter-clutter-${mutterApi}"
    substituteInPlace programs/wallpiper-portal-gnome/extension/metadata.json \
      --replace-fail '"50"' '"${gnomeShellMajor}"'
  '';

  buildPhase = ''
    runHook preBuild

    make build-core

    ${lib.optionalString isWaylandPortal ''
      make build-${portal}
    ''}
    ${lib.optionalString isI3 ''
      make build-i3
    ''}
    ${lib.optionalString isGnome ''
      make -C programs/wallpiper-portal-gnome/native build
    ''}
    ${lib.optionalString isKde ''
      cmake -S programs/wallpiper-portal-kde/native -B build/kde \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_INSTALL_PREFIX=$out \
        -DQT6_INSTALL_QML=${qt6.qtbase.qtQmlPrefix}
      cmake --build build/kde --parallel
    ''}

    runHook postBuild
  '';

  installPhase = ''
    runHook preInstall

    mkdir -p $out/libexec/wallpiper $out/bin

    install -m755 build/release/wallpiperd $out/libexec/wallpiper/
    install -m755 build/release/wallpiperctl $out/libexec/wallpiper/
    install -m755 build/release/libwallpiper-preload.so $out/libexec/wallpiper/
    install -m755 build/release/libVkLayer_wallpiper_capture.so $out/libexec/wallpiper/
    install -m644 build/release/dwmapi.dll $out/libexec/wallpiper/

    # wallpiperd spawns the Proton launcher and renderer outside Steam's FHS
    # sandbox. Proton's launcher has a `#!/usr/bin/env python3` shebang and
    # loads libvulkan.so.1 plus FFmpeg media dependencies at startup, so expose
    # them to the daemon and the processes it spawns even under systemd's
    # restricted PATH. wallpiperctl invokes Wine for control commands, so wrap
    # it with the same runtime environment.
    wrapProgram $out/libexec/wallpiper/wallpiperd \
      --prefix LD_LIBRARY_PATH : ${runtimeLibraryPath} \
      --prefix PATH : ${runtimeBinPath}
    wrapProgram $out/libexec/wallpiper/wallpiperctl \
      --prefix LD_LIBRARY_PATH : ${runtimeLibraryPath} \
      --prefix PATH : ${runtimeBinPath}

    ${lib.optionalString (lib.elem portal [ "hyprland" "sway" "cosmic" "i3" ]) ''
      install -m755 build/release/wallpiper-portal-${portal} $out/libexec/wallpiper/
    ''}

    ${lib.optionalString isGnome ''
      make -C programs/wallpiper-portal-gnome/native install \
        DESTDIR=$out PREFIX=/ LIBDIR=/lib
      mkdir -p $out/share/gnome-shell/extensions
      cp -r programs/wallpiper-portal-gnome/extension \
        $out/share/gnome-shell/extensions/wallpiper-gnome@wallpiper.dev
    ''}

    ${lib.optionalString isKde ''
      cmake --install build/kde
      mkdir -p $out/share/plasma/wallpapers/dev.wallpiper.kde
      cp -r programs/wallpiper-portal-kde/extension/. \
        $out/share/plasma/wallpapers/dev.wallpiper.kde/
    ''}

    ln -s ../libexec/wallpiper/wallpiperd $out/bin/wallpiperd
    ln -s ../libexec/wallpiper/wallpiperctl $out/bin/wallpiperctl

    install -Dm644 LICENSE $out/share/licenses/wallpiper/LICENSE

    runHook postInstall
  '';

  meta = {
    description = if portal == null
      then "Translation layer for Wallpaper Engine on Linux"
      else "Wallpiper translation layer with the ${portal} portal";
    homepage = "https://github.com/shdwmtr/wallpiper";
    license = lib.licenses.mit;
    platforms = [ "x86_64-linux" ];
    mainProgram = "wallpiperd";
  };
}
