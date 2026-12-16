# nmcli-hotspot

A lightweight, NetworkManager-native CLI written in pure POSIX C for sharing Wi-Fi over a virtual AP interface (`ap0`) on a single wireless card—without running standalone `hostapd` or `dnsmasq` daemons.

## How It Differs from `linux-wifi-hotspot` (`create_ap`)

- **NetworkManager-native:** Delegates AP hosting, DHCP, and NAT directly to NetworkManager (`ipv4.method shared`) instead of spawning separate `hostapd` and `dnsmasq` services.
- **Zero library dependencies:** Written in standard C11 using POSIX `libc` only—compiles in under a second with `make` and `gcc`/`clang`.
- **Automatic channel/band sync:** Detects the host Wi-Fi frequency and configures the virtual AP on the matching band and channel, with an optional NetworkManager dispatcher hook (`install-hook`) to re-sync automatically on connect or roam.
- **Client & DHCP lease inspection:** Combines `iw station dump` with NetworkManager's `dnsmasq` lease table (`status` and `status --json`).

## Requirements

- A wireless card and driver supporting simultaneous `managed` and `AP` modes (verify with `nmcli-hotspot check`)
- Running `NetworkManager` daemon
- Runtime utilities: `iw`, `ip` (`iproute2`), `nmcli`, `iptables`, and `sysctl`

## Installation

### Nix / NixOS (Flakes)

Run directly without installing:
```bash
nix run github:varchargvg/nmcli-hotspot -- check
sudo nix run github:varchargvg/nmcli-hotspot -- start --ssid MyHotspot --password MyPassword123
```

Install into your user profile:
```bash
nix profile install github:varchargvg/nmcli-hotspot
```

Add declaratively to a NixOS `flake.nix` and open DHCP/DNS ports on `ap0` in `configuration.nix`:
```nix
# flake.nix
{
  inputs = {
    nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";
    nmcli-hotspot.url = "github:varchargvg/nmcli-hotspot";
    nmcli-hotspot.inputs.nixpkgs.follows = "nixpkgs";
  };

  outputs = { self, nixpkgs, nmcli-hotspot, ... }@inputs: {
    nixosConfigurations.my-host = nixpkgs.lib.nixosSystem {
      system = "x86_64-linux";
      specialArgs = { inherit inputs; };
      modules = [ ./configuration.nix ];
    };
  };
}
```
```nix
# configuration.nix
{ inputs, pkgs, ... }:
{
  environment.systemPackages = [
    inputs.nmcli-hotspot.packages.${pkgs.stdenv.hostPlatform.system}.default
  ];

  networking.firewall.checkReversePath = "loose";
  networking.firewall.interfaces."ap0" = {
    allowedUDPPorts = [ 53 67 ];
    allowedTCPPorts = [ 53 ];
  };
}
```

### From Default Config File /etc/nixos/configuration.nix

'''bash
environment.systemPackages = with pkgs; [
    # ... your other packages ...
    (stdenv.mkDerivation {
      pname = "nmcli-hotspot";
      version = "0.1.4";
      src = lib.cleanSource /home/user-name/project/nmcli-hotspot;

      nativeBuildInputs = [ makeWrapper ];

      installPhase = ''
        runHook preInstall
        install -Dm755 nmcli-hotspot $out/bin/nmcli-hotspot
        wrapProgram $out/bin/nmcli-hotspot \
          --prefix PATH : ${lib.makeBinPath [
            iw
            iproute2
            networkmanager
            iptables
            procps
          ]}
        runHook postInstall
      '';
    })
  ];
'''


### Build from Source (Any Linux)

```bash
make
sudo make install
```

## Usage

```bash
# Check wireless hardware AP+managed support and required tools
nmcli-hotspot check

# Start hotspot (auto-detects physical Wi-Fi interface)
sudo nmcli-hotspot start --ssid MyHotspot --password MyPassword123

# Show active status, radio channel, and connected clients
nmcli-hotspot status

# Output status as JSON (for Waybar, Polybar, or scripts)
nmcli-hotspot status --json

# Restart hotspot to re-sync with a new host Wi-Fi channel
sudo nmcli-hotspot restart

# Stop hotspot and clean up virtual interface + iptables rules
sudo nmcli-hotspot stop

# Stop hotspot and remove the saved NetworkManager profile
sudo nmcli-hotspot stop --delete-profile
```

### All Options

```text
Usage: nmcli-hotspot <command> [options]

Commands:
  start            Start the virtual AP and sync channel with host Wi-Fi
  stop             Stop the hotspot and clean up interface + firewall rules
  restart          Restart the hotspot to re-sync with host Wi-Fi channel
  status           Show hotspot state, radio info, and connected clients
  check            Verify AP+managed hardware support and NetworkManager
  install-hook     Install NetworkManager dispatcher hook for auto-roam sync
  uninstall-hook   Remove NetworkManager dispatcher hook

Options:
  -c, --config <path>   Config file path (default: /etc/nmcli-hotspot.conf)
      --phy <iface>     Physical Wi-Fi interface (auto-detected if omitted)
      --ap <iface>      Virtual AP interface name (default: ap0)
      --profile <name>  NetworkManager profile name (default: nmcli-hotspot)
      --ssid <name>     Hotspot SSID (default: nmcli-hotspot)
      --password <psk>  WPA2 password, min 8 chars (or HOTSPOT_PSK env var)
      --mac <mac>       Custom MAC for AP interface (random if omitted)
      --delete-profile  Delete saved NetworkManager profile on 'stop'
      --json            Output JSON on 'status'
  -v, --version         Print version
  -h, --help            Show this help message
```

## Configuration File (`/etc/nmcli-hotspot.conf`)

Create `/etc/nmcli-hotspot.conf` to avoid passing `--ssid` and `--password` on every run (CLI flags take precedence over config file values):

```ini
phy = "wlp2s0"
ap = "ap0"
profile = "nmcli-hotspot"
ssid = "MyHotspot"
password = "MyPassword123"
```

Restrict permissions on the file if it stores your passphrase:
```bash
sudo chmod 600 /etc/nmcli-hotspot.conf
```

## Automatic Roam & Channel Sync

Install the NetworkManager dispatcher hook so the hotspot automatically restarts and matches the host channel whenever your Wi-Fi connects or roams:

```bash
sudo nmcli-hotspot install-hook
```

Remove the hook with:
```bash
sudo nmcli-hotspot uninstall-hook
```

## License

MIT
