{
  lib,
  hyprland,
  hyprlandPlugins,
}:
hyprlandPlugins.mkHyprlandPlugin {
  pluginName = "hyprmorph";
  version = "0.1";
  src = ./.;

  inherit (hyprland) nativeBuildInputs;

  meta = with lib; {
    homepage = "https://github.com/hyprwm/hyprland-plugins/tree/main/hyprmorph";
    description = "Interactive 1:1 live window morphing plugin for Hyprland";
    license = licenses.bsd3;
    platforms = platforms.linux;
  };
}
