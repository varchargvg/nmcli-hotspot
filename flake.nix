
{
  description = "NetworkManager-native virtual Wi-Fi AP manager for single-card hotspot sharing";

  inputs.nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";

  outputs = { self, nixpkgs }:
    let
      systems = [ "x86_64-linux" "aarch64-linux" ];
      forAllSystems = f: nixpkgs.lib.genAttrs systems (system: f nixpkgs.legacyPackages.${system});
    in {
      packages = forAllSystems (pkgs: rec {
        nmcli-hotspot = pkgs.stdenv.mkDerivation {
          pname = "nmcli-hotspot";
          version = "0.1.0";
          src = ./.;

          nativeBuildInputs = [ pkgs.makeWrapper ];

          installFlags = [ "PREFIX=$(out)" ];

          postInstall = ''
            wrapProgram $out/bin/nmcli-hotspot \
              --prefix PATH : ${pkgs.lib.makeBinPath (with pkgs; [
                iw
                iproute2
                networkmanager
                iptables
                procps
              ])}
          '';

          meta = with pkgs.lib; {
            description = "NetworkManager-native virtual Wi-Fi AP manager for single-card hotspot sharing";
            homepage = "https://github.com/varchargvg/nmcli-hotspot";
            license = licenses.mit;
            platforms = platforms.linux;
            mainProgram = "nmcli-hotspot";
          };
        };

        default = nmcli-hotspot;
      });
    };
}
