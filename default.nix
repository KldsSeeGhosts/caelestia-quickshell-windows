{
  lib,
  nix-gitignore,
  pkgs,
  stdenv,
  keepDebugInfo,

  pkg-config,
  cmake,
  ninja,
  spirv-tools,
  qt6,
  cli11,
  libdrm,

  gitRev ? (let
    headExists = builtins.pathExists ./.git/HEAD;
    headContent = builtins.readFile ./.git/HEAD;
  in if headExists
     then (let
       matches = builtins.match "ref: refs/heads/(.*)\n" headContent;
     in if matches != null
        then builtins.readFile ./.git/refs/heads/${builtins.elemAt matches 0}
        else headContent)
     else "unknown"),

  debug ? false,
  withQtSvg ? true,
}: let
  unwrapped = stdenv.mkDerivation {
    pname = "quickshell${lib.optionalString debug "-debug"}";
    version = "0.3.2";
    src = nix-gitignore.gitignoreSource "/default.nix\n" ./.;

    dontWrapQtApps = true; # see wrappers

    nativeBuildInputs = [
      cmake
      ninja
      spirv-tools
      pkg-config
    ];

    buildInputs = [
      qt6.qtbase
      qt6.qtdeclarative
      qt6.qtshadertools
      libdrm
      cli11
    ]
    ++ lib.optional withQtSvg qt6.qtsvg;

    cmakeBuildType = if debug then "Debug" else "RelWithDebInfo";

    cmakeFlags = [
      (lib.cmakeFeature "DISTRIBUTOR" "Official-Nix-Flake")
      (lib.cmakeFeature "INSTALL_QML_PREFIX" qt6.qtbase.qtQmlPrefix)
      (lib.cmakeBool "DISTRIBUTOR_DEBUGINFO_AVAILABLE" true)
      (lib.cmakeFeature "GIT_REVISION" gitRev)
    ];

    # How to get debuginfo in gdb from a release build:
    # 1. build `quickshell.debug`
    # 2. set NIX_DEBUG_INFO_DIRS="<quickshell.debug store path>/lib/debug"
    # 3. launch gdb / coredumpctl and debuginfo will work
    separateDebugInfo = !debug;
    dontStrip = debug;

    meta = with lib; {
      homepage = "https://quickshell.org";
      description = "Flexbile QtQuick based desktop shell toolkit";
      license = licenses.lgpl3Only;
      platforms = platforms.linux;
      mainProgram = "quickshell";
    };
  };

  wrapper = unwrapped.stdenv.mkDerivation {
    inherit (unwrapped) version meta buildInputs;
    pname = "${unwrapped.pname}-wrapped";

    nativeBuildInputs = unwrapped.nativeBuildInputs ++ [ qt6.wrapQtAppsHook ];

    dontUnpack = true;
    dontConfigure = true;
    dontBuild = true;

    installPhase = ''
      mkdir -p $out
      cp -r ${unwrapped}/* $out
    '';

    passthru = {
      unwrapped = unwrapped;
      withModules = modules: wrapper.overrideAttrs (prev: {
        buildInputs = prev.buildInputs ++ modules;
      });
    };
  };
in wrapper
