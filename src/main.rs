use anyhow::{anyhow, bail, Context, Result};
use clap::{Parser, Subcommand};
use serde::Deserialize;
use std::collections::HashMap;
use std::fs::{self, File};
use std::io::Read;
use std::os::unix::fs::PermissionsExt;
use std::path::{Path, PathBuf};
use std::process::Command;
use std::thread::sleep;
use std::time::Duration;

const HOOK_PATH: &str = "/etc/NetworkManager/dispatcher.d/99-nmcli-hotspot";

#[derive(Parser)]
#[command(
    name = "nmcli-hotspot",
    version,
    about = "NetworkManager-native virtual Wi-Fi AP manager for sharing Wi-Fi on a single wireless card"
)]
struct Cli {
    /// Path to TOML config file (default: /etc/nmcli-hotspot.toml)
    #[arg(short, long, global = true)]
    config: Option<PathBuf>,

    /// Physical Wi-Fi interface (auto-detected if omitted)
    #[arg(long, global = true)]
    phy: Option<String>,

    /// Virtual AP interface name
    #[arg(long, global = true)]
    ap: Option<String>,

    /// NetworkManager connection profile name
    #[arg(long, global = true)]
    profile: Option<String>,

    /// Hotspot SSID
    #[arg(long, global = true)]
    ssid: Option<String>,

    /// WPA2 password (min 8 chars)
    #[arg(long, env = "HOTSPOT_PSK", global = true)]
    password: Option<String>,

    /// MAC address for the virtual AP interface (random locally-administered if omitted)
    #[arg(long, global = true)]
    mac: Option<String>,

    #[command(subcommand)]
    command: Commands,
}

#[derive(Subcommand)]
enum Commands {
    /// Start the virtual AP hotspot and sync channel with the host Wi-Fi connection
    Start,
    /// Stop the hotspot and clean up virtual interface and firewall rules
    Stop {
        /// Also delete the saved NetworkManager connection profile
        #[arg(long)]
        delete_profile: bool,
    },
    /// Restart the hotspot to re-sync with the host Wi-Fi frequency/channel
    Restart,
    /// Show hotspot state, channel, and connected clients with DHCP lease info
    Status {
        /// Output status as JSON (for status bars and scripts)
        #[arg(long)]
        json: bool,
    },
    /// Verify wireless card AP+managed support, NetworkManager status, and dependencies
    Check,
    /// Install a NetworkManager dispatcher hook to auto-sync the hotspot on Wi-Fi connect/roam
    InstallHook,
    /// Remove the NetworkManager dispatcher hook
    UninstallHook,
}

#[derive(Deserialize, Default)]
struct FileConfig {
    phy: Option<String>,
    ap: Option<String>,
    profile: Option<String>,
    ssid: Option<String>,
    password: Option<String>,
    mac: Option<String>,
}

struct Config {
    phy: String,
    ap: String,
    profile: String,
    ssid: String,
    password: Option<String>,
    mac: Option<String>,
}

struct RollbackGuard<'a> {
    cfg: &'a Config,
    armed: bool,
}

impl Drop for RollbackGuard<'_> {
    fn drop(&mut self) {
        if self.armed {
            eprintln!("Startup failed; rolling back virtual interface and firewall rules...");
            cleanup_resources(self.cfg, false);
        }
    }
}

fn load_config(cli: &Cli) -> Result<Config> {
    let path = cli
        .config
        .clone()
        .unwrap_or_else(|| PathBuf::from("/etc/nmcli-hotspot.toml"));

    let file_cfg: FileConfig = if path.exists() {
        let raw = fs::read_to_string(&path)
            .with_context(|| format!("Failed to read config file {}", path.display()))?;
        toml::from_str(&raw).with_context(|| format!("Invalid TOML in {}", path.display()))?
    } else {
        FileConfig::default()
    };

    let phy = match cli.phy.clone().or(file_cfg.phy) {
        Some(p) => p,
        None => detect_phy()?,
    };

    Ok(Config {
        phy,
        ap: cli
            .ap
            .clone()
            .or(file_cfg.ap)
            .unwrap_or_else(|| "ap0".to_string()),
        profile: cli
            .profile
            .clone()
            .or(file_cfg.profile)
            .unwrap_or_else(|| "nmcli-hotspot".to_string()),
        ssid: cli
            .ssid
            .clone()
            .or(file_cfg.ssid)
            .unwrap_or_else(|| "nmcli-hotspot".to_string()),
        password: cli.password.clone().or(file_cfg.password),
        mac: cli.mac.clone().or(file_cfg.mac),
    })
}

fn run_out(bin: &str, args: &[&str]) -> Result<String> {
    let out = Command::new(bin)
        .args(args)
        .output()
        .with_context(|| format!("Failed to execute `{bin}`"))?;
    if !out.status.success() {
        let stderr = String::from_utf8_lossy(&out.stderr);
        bail!("`{} {}` failed: {}", bin, args.join(" "), stderr.trim());
    }
    Ok(String::from_utf8_lossy(&out.stdout).to_string())
}

fn run_ok(bin: &str, args: &[&str]) -> Result<()> {
    run_out(bin, args).map(|_| ())
}

fn run_ignore(bin: &str, args: &[&str]) {
    let _ = Command::new(bin).args(args).output();
}

fn require_root() -> Result<()> {
    let uid = run_out("id", &["-u"])?;
    if uid.trim() != "0" {
        bail!("This command must be run as root (use sudo).");
    }
    Ok(())
}

fn detect_phy() -> Result<String> {
    let out = run_out("iw", &["dev"])?;
    for line in out.lines() {
        if let Some(iface) = line.trim().strip_prefix("Interface ") {
            return Ok(iface.trim().to_string());
        }
    }
    Err(anyhow!(
        "No wireless interface found. Specify one with --phy."
    ))
}

fn random_mac() -> Result<String> {
    let mut bytes = [0u8; 5];
    File::open("/dev/urandom")?.read_exact(&mut bytes)?;
    Ok(format!(
        "02:{:02x}:{:02x}:{:02x}:{:02x}:{:02x}",
        bytes[0], bytes[1], bytes[2], bytes[3], bytes[4]
    ))
}

fn freq_to_band_channel(freq: u32) -> Result<(&'static str, u32)> {
    if (2412..=2472).contains(&freq) {
        Ok(("bg", (freq - 2407) / 5))
    } else if freq == 2484 {
        Ok(("bg", 14))
    } else if (5000..5925).contains(&freq) {
        Ok(("a", (freq - 5000) / 5))
    } else {
        bail!("Unsupported Wi-Fi frequency: {freq} MHz");
    }
}

fn cleanup_resources(cfg: &Config, delete_profile: bool) {
    run_ignore("nmcli", &["connection", "down", &cfg.profile]);
    run_ignore("iw", &["dev", &cfg.ap, "del"]);
    run_ignore(
        "iptables",
        &[
            "-D",
            "FORWARD",
            "-i",
            &cfg.ap,
            "-o",
            &cfg.phy,
            "-s",
            "10.42.0.0/24",
            "-j",
            "ACCEPT",
        ],
    );
    run_ignore(
        "iptables",
        &[
            "-D",
            "FORWARD",
            "-i",
            &cfg.phy,
            "-o",
            &cfg.ap,
            "-d",
            "10.42.0.0/24",
            "-m",
            "conntrack",
            "--ctstate",
            "ESTABLISHED,RELATED",
            "-j",
            "ACCEPT",
        ],
    );
    if delete_profile {
        run_ignore("nmcli", &["connection", "delete", &cfg.profile]);
    }
}

fn read_dhcp_leases(ap: &str) -> HashMap<String, (String, String)> {
    let mut leases = HashMap::new();
    let path = format!("/var/lib/NetworkManager/dnsmasq-{ap}.leases");
    if let Ok(content) = fs::read_to_string(path) {
        for line in content.lines() {
            let parts: Vec<&str> = line.split_whitespace().collect();
            if parts.len() >= 4 {
                let mac = parts[1].to_lowercase();
                let ip = parts[2].to_string();
                let hostname = parts[3].to_string();
                leases.insert(mac, (ip, hostname));
            }
        }
    }
    leases
}

fn json_escape(s: &str) -> String {
    let mut out = String::with_capacity(s.len());
    for ch in s.chars() {
        match ch {
            '"' => out.push_str("\\\""),
            '\\' => out.push_str("\\\\"),
            '\n' => out.push_str("\\n"),
            '\r' => out.push_str("\\r"),
            '\t' => out.push_str("\\t"),
            c => out.push(c),
        }
    }
    out
}

fn cmd_check() -> Result<()> {
    println!("Checking system readiness for nmcli-hotspot...");

    let iw_list = run_out("iw", &["list"])?;
    let has_combo = iw_list
        .lines()
        .any(|l| l.contains("managed") && l.contains("AP"));
    if has_combo {
        println!("[OK] Wireless hardware supports simultaneous managed + AP mode.");
    } else {
        println!("[WARN] Could not confirm simultaneous managed + AP mode in `iw list`.");
    }

    match run_out("nmcli", &["-t", "-f", "RUNNING", "general"]) {
        Ok(state) if state.trim() == "running" => {
            println!("[OK] NetworkManager daemon is running.");
        }
        _ => println!("[FAIL] NetworkManager is not running (required backend)."),
    }

    for bin in ["iw", "ip", "nmcli", "iptables", "sysctl"] {
        match Command::new(bin).arg("--version").output() {
            Ok(_) => println!("[OK] Found `{bin}`"),
            Err(_) => println!("[FAIL] Missing `{bin}` in PATH"),
        }
    }
    Ok(())
}

fn cmd_status(cfg: &Config, as_json: bool) -> Result<()> {
    let info = run_out("iw", &["dev", &cfg.ap, "info"]).ok();
    let active = info.is_some();

    let mut channel_info = String::new();
    let mut ssid = cfg.ssid.clone();
    if let Some(ref text) = info {
        for line in text.lines() {
            let trimmed = line.trim();
            if let Some(s) = trimmed.strip_prefix("ssid ") {
                ssid = s.trim().to_string();
            } else if trimmed.starts_with("channel ") {
                channel_info = trimmed.to_string();
            }
        }
    }

    let leases = read_dhcp_leases(&cfg.ap);
    let mut clients: Vec<(String, String, String)> = Vec::new();
    let dump = if active {
        run_out("iw", &["dev", &cfg.ap, "station", "dump"]).unwrap_or_default()
    } else {
        String::new()
    };

    for line in dump.lines() {
        if let Some(mac) = line
            .strip_prefix("Station ")
            .and_then(|rest| rest.split_whitespace().next())
        {
            let mac_lc = mac.to_lowercase();
            let (ip, host) = leases
                .get(&mac_lc)
                .cloned()
                .unwrap_or_else(|| ("unknown".to_string(), "*".to_string()));
            clients.push((mac_lc, ip, host));
        }
    }

    if as_json {
        let client_json: Vec<String> = clients
            .iter()
            .map(|(mac, ip, host)| {
                format!(
                    "{{\"mac\":\"{}\",\"ip\":\"{}\",\"hostname\":\"{}\"}}",
                    json_escape(mac),
                    json_escape(ip),
                    json_escape(host)
                )
            })
            .collect();
        println!(
            "{{\"active\":{},\"phy\":\"{}\",\"ap\":\"{}\",\"ssid\":\"{}\",\"channel\":\"{}\",\"client_count\":{},\"clients\":[{}]}}",
            active,
            json_escape(&cfg.phy),
            json_escape(&cfg.ap),
            json_escape(&ssid),
            json_escape(&channel_info),
            clients.len(),
            client_json.join(",")
        );
        return Ok(());
    }

    if !active {
        println!("Status: INACTIVE (interface `{}` not present)", cfg.ap);
        return Ok(());
    }

    println!("Status: ACTIVE");
    println!("  Physical IF : {}", cfg.phy);
    println!("  Virtual AP  : {}", cfg.ap);
    println!("  SSID        : {ssid}");
    if !channel_info.is_empty() {
        println!("  Radio       : {channel_info}");
    }
    println!("  Clients ({}) :", clients.len());
    for (mac, ip, host) in clients {
        println!("    - {mac}  {ip}  ({host})");
    }
    Ok(())
}

fn cmd_stop(cfg: &Config, delete_profile: bool) -> Result<()> {
    require_root()?;
    cleanup_resources(cfg, delete_profile);
    println!("Hotspot stopped.");
    Ok(())
}

fn cmd_start(cfg: &Config) -> Result<()> {
    require_root()?;

    let ap_mac = match &cfg.mac {
        Some(m) => m.clone(),
        None => random_mac()?,
    };

    println!("Waiting for {} to connect...", cfg.phy);
    let mut link_info = String::new();
    for _ in 0..90 {
        let out = run_out("iw", &["dev", &cfg.phy, "link"]).unwrap_or_default();
        if out.lines().any(|l| l.starts_with("Connected to")) {
            link_info = out;
            break;
        }
        sleep(Duration::from_secs(2));
    }

    if link_info.is_empty() {
        bail!("{} did not connect within 180 seconds.", cfg.phy);
    }

    let freq: u32 = link_info
        .lines()
        .find_map(|l| {
            l.trim()
                .strip_prefix("freq:")
                .and_then(|v| v.trim().split('.').next())
                .and_then(|v| v.parse().ok())
        })
        .ok_or_else(|| anyhow!("Could not determine host Wi-Fi frequency."))?;

    let (band, channel) = freq_to_band_channel(freq)?;
    let ch_str = channel.to_string();
    println!("Host Wi-Fi: {freq} MHz -> matching band {band}, channel {channel}");

    let mut guard = RollbackGuard { cfg, armed: true };

    if run_out("iw", &["dev", &cfg.ap, "info"]).is_err() {
        run_ok(
            "iw",
            &[
                "dev",
                &cfg.phy,
                "interface",
                "add",
                &cfg.ap,
                "type",
                "managed",
            ],
        )?;
    }

    sleep(Duration::from_secs(2));
    run_ignore("nmcli", &["device", "set", &cfg.ap, "managed", "no"]);
    run_ok("ip", &["link", "set", &cfg.ap, "down"])?;
    run_ok("iw", &["dev", &cfg.ap, "set", "type", "__ap"])?;
    run_ok("ip", &["link", "set", &cfg.ap, "address", &ap_mac])?;

    let profiles = run_out("nmcli", &["-t", "-f", "NAME", "connection", "show"])?;
    if !profiles.lines().any(|l| l == cfg.profile) {
        let password = cfg.password.as_deref().unwrap_or("");
        if password.len() < 8 {
            bail!(
                "WPA2 password (min 8 chars) required via --password, HOTSPOT_PSK, or /etc/nmcli-hotspot.toml."
            );
        }
        run_ok(
            "nmcli",
            &[
                "connection",
                "add",
                "type",
                "wifi",
                "ifname",
                &cfg.ap,
                "con-name",
                &cfg.profile,
                "autoconnect",
                "no",
                "ssid",
                &cfg.ssid,
                "802-11-wireless.mode",
                "ap",
                "wifi-sec.key-mgmt",
                "wpa-psk",
                "wifi-sec.psk",
                password,
                "ipv4.method",
                "shared",
                "ipv6.method",
                "ignore",
            ],
        )?;
    }

    run_ok(
        "nmcli",
        &[
            "connection",
            "modify",
            &cfg.profile,
            "802-11-wireless.band",
            band,
            "802-11-wireless.channel",
            &ch_str,
        ],
    )?;

    run_ok("nmcli", &["device", "set", &cfg.ap, "managed", "yes"])?;
    sleep(Duration::from_secs(3));

    run_ok("sysctl", &["-w", "net.ipv4.ip_forward=1"])?;
    run_ok(
        "nmcli",
        &["connection", "up", &cfg.profile, "ifname", &cfg.ap],
    )?;

    if run_out(
        "iptables",
        &[
            "-C",
            "FORWARD",
            "-i",
            &cfg.ap,
            "-o",
            &cfg.phy,
            "-s",
            "10.42.0.0/24",
            "-j",
            "ACCEPT",
        ],
    )
    .is_err()
    {
        run_ok(
            "iptables",
            &[
                "-I",
                "FORWARD",
                "1",
                "-i",
                &cfg.ap,
                "-o",
                &cfg.phy,
                "-s",
                "10.42.0.0/24",
                "-j",
                "ACCEPT",
            ],
        )?;
    }

    if run_out(
        "iptables",
        &[
            "-C",
            "FORWARD",
            "-i",
            &cfg.phy,
            "-o",
            &cfg.ap,
            "-d",
            "10.42.0.0/24",
            "-m",
            "conntrack",
            "--ctstate",
            "ESTABLISHED,RELATED",
            "-j",
            "ACCEPT",
        ],
    )
    .is_err()
    {
        run_ok(
            "iptables",
            &[
                "-I",
                "FORWARD",
                "2",
                "-i",
                &cfg.phy,
                "-o",
                &cfg.ap,
                "-d",
                "10.42.0.0/24",
                "-m",
                "conntrack",
                "--ctstate",
                "ESTABLISHED,RELATED",
                "-j",
                "ACCEPT",
            ],
        )?;
    }

    guard.armed = false;
    println!("Hotspot '{}' started on {} ({}).", cfg.ssid, cfg.ap, ap_mac);
    Ok(())
}

fn cmd_install_hook(cfg: &Config) -> Result<()> {
    require_root()?;
    let bin_path = if Path::new("/run/current-system/sw/bin/nmcli-hotspot").exists() {
        "/run/current-system/sw/bin/nmcli-hotspot".to_string()
    } else {
        std::env::current_exe()?
            .to_str()
            .ok_or_else(|| anyhow!("Non-UTF8 binary path"))?
            .to_string()
    };

    let script = format!(
        r#"#!/usr/bin/env bash
IFACE="$1"
ACTION="$2"

if [[ "$IFACE" != "{phy}" ]]; then
  exit 0
fi

case "$ACTION" in
  up|connectivity-change)
    "{bin}" --phy "{phy}" restart >/dev/null 2>&1 &
    ;;
  down)
    "{bin}" --phy "{phy}" stop >/dev/null 2>&1
    ;;
esac
"#,
        phy = cfg.phy,
        bin = bin_path
    );

    fs::create_dir_all("/etc/NetworkManager/dispatcher.d")?;
    fs::write(HOOK_PATH, script)?;
    fs::set_permissions(HOOK_PATH, fs::Permissions::from_mode(0o755))?;
    println!(
        "Installed NetworkManager dispatcher hook at {HOOK_PATH} for interface '{}'.",
        cfg.phy
    );
    Ok(())
}

fn cmd_uninstall_hook() -> Result<()> {
    require_root()?;
    if Path::new(HOOK_PATH).exists() {
        fs::remove_file(HOOK_PATH)?;
        println!("Removed {HOOK_PATH}.");
    } else {
        println!("No dispatcher hook found at {HOOK_PATH}.");
    }
    Ok(())
}

fn main() -> Result<()> {
    let cli = Cli::parse();
    match cli.command {
        Commands::Check => cmd_check(),
        Commands::Status { json } => cmd_status(&load_config(&cli)?, json),
        Commands::Stop { delete_profile } => cmd_stop(&load_config(&cli)?, delete_profile),
        Commands::Start => cmd_start(&load_config(&cli)?),
        Commands::Restart => {
            let cfg = load_config(&cli)?;
            cmd_stop(&cfg, false)?;
            cmd_start(&cfg)
        }
        Commands::InstallHook => cmd_install_hook(&load_config(&cli)?),
        Commands::UninstallHook => cmd_uninstall_hook(),
    }
}
