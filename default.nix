{
  lib,
  hyprland,
  hyprlandPlugins,
}:
hyprlandPlugins.mkHyprlandPlugin {
  pluginName = "hyprscrolling";
  version = "0.1";
  src = ./.;

  inherit (hyprland) nativeBuildInputs;

  meta = with lib; {
    homepage = "https://github.com/kuroiko0429/hyprscroller-ng";
    description = "Hyprland scrolling layout plugin";
    license = with licenses; [ mit bsd3 ];
    platforms = platforms.linux;
  };
}
