# nmcli-hotspot


A NetworkManager-native CLI for sharing Wi-Fi over a virtual AP interface (`ap0`) on the same wireless card—without running standalone `hostapd` or `dnsmasq` daemons.

## How It Differs from `linux-wifi-hotspot` (`create_ap`)
- **NetworkManager-native:** Delegates AP hosting, DHCP, and NAT directly to NetworkManager (`ipv4.method shared`) instead of spawning separate `hostapd` and `dnsmasq` instances.
- **Automatic channel/band tracking:** Matches the host Wi-Fi frequency and includes a NetworkManager dispatcher hook (`install-hook`) to re-sync automatically when roaming.
- **Client & status reporting:** Combines `iw station dump` with NetworkManager DHCP leases (`status --json`).

## Quick Start

```bash
# Check hardware AP+managed support and NetworkManager status
nmcli-hotspot check

# Start hotspot (auto-detects physical Wi-Fi interface)
sudo nmcli-hotspot start --ssid MyHotspot --password MyPassword123

# Check status and connected clients
nmcli-hotspot status

# Stop hotspot and clean up interface + iptables rules
sudo nmcli-hotspot stop
