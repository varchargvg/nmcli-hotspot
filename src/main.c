#define _POSIX_C_SOURCE 200809L

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define VERSION "0.1.4"
#define DEFAULT_CONFIG "/etc/nmcli-hotspot.conf"
#define HOOK_PATH "/etc/NetworkManager/dispatcher.d/99-nmcli-hotspot"

typedef struct {
    char config_path[512];
    char phy[64];
    char ap[64];
    char profile[128];
    char ssid[128];
    char password[128];
    char mac[32];
    bool delete_profile;
    bool json_out;
} Config;

typedef struct {
    char mac[32];
    char ip[64];
    char host[128];
} Lease;

static void print_usage(void) {
    printf(
        "Usage: nmcli-hotspot <command> [options]\n\n"
        "Commands:\n"
        "  start            Start the virtual AP and sync channel with host Wi-Fi\n"
        "  stop             Stop the hotspot and clean up interface + firewall rules\n"
        "  restart          Restart the hotspot to re-sync with host Wi-Fi channel\n"
        "  status           Show hotspot state, radio info, and connected clients\n"
        "  check            Verify AP+managed hardware support and NetworkManager\n"
        "  install-hook     Install NetworkManager dispatcher hook for auto-roam sync\n"
        "  uninstall-hook   Remove NetworkManager dispatcher hook\n\n"
        "Options:\n"
        "  -c, --config <path>   Config file path (default: /etc/nmcli-hotspot.conf)\n"
        "      --phy <iface>     Physical Wi-Fi interface (auto-detected if omitted)\n"
        "      --ap <iface>      Virtual AP interface name (default: ap0)\n"
        "      --profile <name>  NetworkManager profile name (default: nmcli-hotspot)\n"
        "      --ssid <name>     Hotspot SSID (default: nmcli-hotspot)\n"
        "      --password <psk>  WPA2 password, min 8 chars (or HOTSPOT_PSK env var)\n"
        "      --mac <mac>       Custom MAC for AP interface (random if omitted)\n"
        "      --delete-profile  Delete saved NetworkManager profile on 'stop'\n"
        "      --json            Output JSON on 'status'\n"
        "  -v, --version         Print version\n"
        "  -h, --help            Show this help message\n"
    );
}

static int run_cmd(const char *const argv[], char *out, size_t out_sz, bool quiet) {
    int pipefd[2] = {-1, -1};
    if (out && out_sz > 0) {
        out[0] = '\0';
        if (pipe(pipefd) != 0) return -1;
    }

    pid_t pid = fork();
    if (pid < 0) {
        if (pipefd[0] != -1) {
            close(pipefd[0]);
            close(pipefd[1]);
        }
        return -1;
    }

    if (pid == 0) {
        if (pipefd[0] != -1) {
            close(pipefd[0]);
            dup2(pipefd[1], STDOUT_FILENO);
            close(pipefd[1]);
        } else if (quiet) {
            int devnull = open("/dev/null", O_WRONLY);
            if (devnull >= 0) {
                dup2(devnull, STDOUT_FILENO);
                close(devnull);
            }
        }
        if (quiet) {
            int devnull = open("/dev/null", O_WRONLY);
            if (devnull >= 0) {
                dup2(devnull, STDERR_FILENO);
                close(devnull);
            }
        }
        execvp(argv[0], (char *const *)argv);
        _exit(127);
    }

    if (pipefd[0] != -1) {
        close(pipefd[1]);
        size_t total = 0;
        ssize_t n;
        while (total + 1 < out_sz &&
               (n = read(pipefd[0], out + total, out_sz - 1 - total)) > 0) {
            total += (size_t)n;
        }
        out[total] = '\0';
        close(pipefd[0]);
    }

    int status = 0;
    if (waitpid(pid, &status, 0) < 0) return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static char *trim(char *s) {
    while (*s && isspace((unsigned char)*s)) s++;
    size_t len = strlen(s);
    while (len > 0 && isspace((unsigned char)s[len - 1])) {
        s[--len] = '\0';
    }
    if (len >= 2 && ((s[0] == '"' && s[len - 1] == '"') ||
                     (s[0] == '\'' && s[len - 1] == '\''))) {
        s[len - 1] = '\0';
        s++;
    }
    return s;
}

static void copy_str(char *dst, size_t dst_sz, const char *src) {
    if (!src) return;
    snprintf(dst, dst_sz, "%s", src);
}

static void to_lower_str(char *s) {
    for (; *s; s++) {
        *s = (char)tolower((unsigned char)*s);
    }
}

static bool has_bin(const char *name) {
    const char *path_env = getenv("PATH");
    if (!path_env) return false;
    char *paths = strdup(path_env);
    if (!paths) return false;

    bool found = false;
    char full[1024];
    char *saveptr = NULL;
    for (char *dir = strtok_r(paths, ":", &saveptr); dir; dir = strtok_r(NULL, ":", &saveptr)) {
        snprintf(full, sizeof(full), "%s/%s", dir, name);
        if (access(full, X_OK) == 0) {
            found = true;
            break;
        }
    }
    free(paths);
    return found;
}

static bool detect_phy(char *out_phy, size_t sz) {
    char buf[4096];
    const char *argv[] = {"iw", "dev", NULL};
    if (run_cmd(argv, buf, sizeof(buf), true) != 0) return false;

    char *saveptr = NULL;
    for (char *line = strtok_r(buf, "\n", &saveptr); line; line = strtok_r(NULL, "\n", &saveptr)) {
        char *p = trim(line);
        if (strncmp(p, "Interface ", 10) == 0) {
            copy_str(out_phy, sz, trim(p + 10));
            return out_phy[0] != '\0';
        }
    }
    return false;
}

static bool random_mac(char *out_mac, size_t sz) {
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd < 0) return false;
    unsigned char b[5];
    ssize_t n = read(fd, b, sizeof(b));
    close(fd);
    if (n != (ssize_t)sizeof(b)) return false;
    snprintf(out_mac, sz, "02:%02x:%02x:%02x:%02x:%02x", b[0], b[1], b[2], b[3], b[4]);
    return true;
}

static bool freq_to_band_channel(int freq, const char **band, int *channel) {
    if (freq >= 2412 && freq <= 2472) {
        *band = "bg";
        *channel = (freq - 2407) / 5;
        return true;
    }
    if (freq == 2484) {
        *band = "bg";
        *channel = 14;
        return true;
    }
    if (freq >= 5000 && freq < 5925) {
        *band = "a";
        *channel = (freq - 5000) / 5;
        return true;
    }
    return false;
}

static void load_config_file(Config *cfg) {
    FILE *f = fopen(cfg->config_path, "r");
    if (!f) return;

    char line[512];
    while (fgets(line, sizeof(line), f)) {
        char *p = trim(line);
        if (*p == '\0' || *p == '#') continue;
        char *eq = strchr(p, '=');
        if (!eq) continue;
        *eq = '\0';
        char *k = trim(p);
        char *v = trim(eq + 1);

        if (strcmp(k, "phy") == 0 || strcmp(k, "PHY") == 0) copy_str(cfg->phy, sizeof(cfg->phy), v);
        else if (strcmp(k, "ap") == 0 || strcmp(k, "AP") == 0) copy_str(cfg->ap, sizeof(cfg->ap), v);
        else if (strcmp(k, "profile") == 0 || strcmp(k, "PROFILE") == 0) copy_str(cfg->profile, sizeof(cfg->profile), v);
        else if (strcmp(k, "ssid") == 0 || strcmp(k, "SSID") == 0) copy_str(cfg->ssid, sizeof(cfg->ssid), v);
        else if (strcmp(k, "password") == 0 || strcmp(k, "PASSWORD") == 0) copy_str(cfg->password, sizeof(cfg->password), v);
        else if (strcmp(k, "mac") == 0 || strcmp(k, "MAC") == 0) copy_str(cfg->mac, sizeof(cfg->mac), v);
    }
    fclose(f);
}

static void cleanup_resources(const Config *cfg, bool del_profile) {
    const char *nm_down[] = {"nmcli", "connection", "down", cfg->profile, NULL};
    const char *iw_del[] = {"iw", "dev", cfg->ap, "del", NULL};
    const char *ipt_del1[] = {
        "iptables", "-D", "FORWARD", "-i", cfg->ap, "-o", cfg->phy,
        "-s", "10.42.0.0/24", "-j", "ACCEPT", NULL
    };
    const char *ipt_del2[] = {
        "iptables", "-D", "FORWARD", "-i", cfg->phy, "-o", cfg->ap,
        "-d", "10.42.0.0/24", "-m", "conntrack", "--ctstate",
        "ESTABLISHED,RELATED", "-j", "ACCEPT", NULL
    };

    run_cmd(nm_down, NULL, 0, true);
    run_cmd(iw_del, NULL, 0, true);
    run_cmd(ipt_del1, NULL, 0, true);
    run_cmd(ipt_del2, NULL, 0, true);

    if (del_profile) {
        const char *nm_del[] = {"nmcli", "connection", "delete", cfg->profile, NULL};
        run_cmd(nm_del, NULL, 0, true);
    }
}

static void print_json_escaped(const char *s) {
    for (; *s; s++) {
        switch (*s) {
            case '"': printf("\\\""); break;
            case '\\': printf("\\\\"); break;
            case '\n': printf("\\n"); break;
            case '\r': printf("\\r"); break;
            case '\t': printf("\\t"); break;
            default: putchar(*s); break;
        }
    }
}

static int cmd_check(void) {
    printf("Checking system readiness for nmcli-hotspot...\n");

    char buf[16384];
    const char *iw_argv[] = {"iw", "list", NULL};
    if (run_cmd(iw_argv, buf, sizeof(buf), true) == 0) {
        bool combo = false;
        bool single_managed = false;
        char *saveptr = NULL;
        for (char *line = strtok_r(buf, "\n", &saveptr); line; line = strtok_r(NULL, "\n", &saveptr)) {
            if (strstr(line, "managed") && strstr(line, "AP")) {
                combo = true;
                if (strstr(line, "managed } <= 1")) {
                    single_managed = true;
                }
                break;
            }
        }
        if (combo && !single_managed) {
            printf("[OK] Wireless hardware supports simultaneous managed + AP mode.\n");
        } else if (combo && single_managed) {
            printf("[WARN] Hardware supports managed + AP, but enforces '#{ managed } <= 1'.\n");
            printf("       NetworkManager's wpa_supplicant backend may fail with EBUSY on this card.\n");
        } else {
            printf("[WARN] Could not confirm simultaneous managed + AP mode in 'iw list'.\n");
        }
    } else {
        printf("[FAIL] Unable to run 'iw list'.\n");
    }

    char nm_buf[128];
    const char *nm_argv[] = {"nmcli", "-t", "-f", "RUNNING", "general", NULL};
    if (run_cmd(nm_argv, nm_buf, sizeof(nm_buf), true) == 0 &&
        strcmp(trim(nm_buf), "running") == 0) {
        printf("[OK] NetworkManager daemon is running.\n");
    } else {
        printf("[FAIL] NetworkManager is not running (required backend).\n");
    }

    const char *bins[] = {"iw", "ip", "nmcli", "iptables", "sysctl", NULL};
    for (int i = 0; bins[i]; i++) {
        if (has_bin(bins[i])) {
            printf("[OK] Found '%s'\n", bins[i]);
        } else {
            printf("[FAIL] Missing '%s' in PATH\n", bins[i]);
        }
    }
    return 0;
}

static int cmd_status(const Config *cfg) {
    char info[4096];
    const char *info_argv[] = {"iw", "dev", cfg->ap, "info", NULL};
    bool active = (run_cmd(info_argv, info, sizeof(info), true) == 0);

    char ssid[128];
    char channel_info[128] = "";
    copy_str(ssid, sizeof(ssid), cfg->ssid);

    if (active) {
        char *saveptr = NULL;
        for (char *line = strtok_r(info, "\n", &saveptr); line; line = strtok_r(NULL, "\n", &saveptr)) {
            char *p = trim(line);
            if (strncmp(p, "ssid ", 5) == 0) {
                copy_str(ssid, sizeof(ssid), trim(p + 5));
            } else if (strncmp(p, "channel ", 8) == 0) {
                copy_str(channel_info, sizeof(channel_info), p);
            }
        }
    }

    Lease leases[64];
    int lease_count = 0;
    char lease_path[256];
    snprintf(lease_path, sizeof(lease_path), "/var/lib/NetworkManager/dnsmasq-%s.leases", cfg->ap);
    FILE *lf = fopen(lease_path, "r");
    if (lf) {
        char line[512];
        while (lease_count < 64 && fgets(line, sizeof(line), lf)) {
            long ts = 0;
            char mac[32], ip[64], host[128];
            if (sscanf(line, "%ld %31s %63s %127s", &ts, mac, ip, host) == 4) {
                to_lower_str(mac);
                copy_str(leases[lease_count].mac, sizeof(leases[lease_count].mac), mac);
                copy_str(leases[lease_count].ip, sizeof(leases[lease_count].ip), ip);
                copy_str(leases[lease_count].host, sizeof(leases[lease_count].host), host);
                lease_count++;
            }
        }
        fclose(lf);
    }

    Lease clients[64];
    int client_count = 0;
    if (active) {
        char dump[16384];
        const char *dump_argv[] = {"iw", "dev", cfg->ap, "station", "dump", NULL};
        if (run_cmd(dump_argv, dump, sizeof(dump), true) == 0) {
            char *saveptr = NULL;
            for (char *line = strtok_r(dump, "\n", &saveptr);
                 line && client_count < 64;
                 line = strtok_r(NULL, "\n", &saveptr)) {
                if (strncmp(line, "Station ", 8) == 0) {
                    char mac[32];
                    if (sscanf(line + 8, "%31s", mac) == 1) {
                        to_lower_str(mac);
                        copy_str(clients[client_count].mac, sizeof(clients[client_count].mac), mac);
                        copy_str(clients[client_count].ip, sizeof(clients[client_count].ip), "unknown");
                        copy_str(clients[client_count].host, sizeof(clients[client_count].host), "*");
                        for (int i = 0; i < lease_count; i++) {
                            if (strcmp(leases[i].mac, mac) == 0) {
                                copy_str(clients[client_count].ip, sizeof(clients[client_count].ip), leases[i].ip);
                                copy_str(clients[client_count].host, sizeof(clients[client_count].host), leases[i].host);
                                break;
                            }
                        }
                        client_count++;
                    }
                }
            }
        }
    }

    if (cfg->json_out) {
        printf("{\"active\":%s,\"phy\":\"", active ? "true" : "false");
        print_json_escaped(cfg->phy);
        printf("\",\"ap\":\"");
        print_json_escaped(cfg->ap);
        printf("\",\"ssid\":\"");
        print_json_escaped(ssid);
        printf("\",\"channel\":\"");
        print_json_escaped(channel_info);
        printf("\",\"client_count\":%d,\"clients\":[", client_count);
        for (int i = 0; i < client_count; i++) {
            if (i > 0) putchar(',');
            printf("{\"mac\":\"");
            print_json_escaped(clients[i].mac);
            printf("\",\"ip\":\"");
            print_json_escaped(clients[i].ip);
            printf("\",\"hostname\":\"");
            print_json_escaped(clients[i].host);
            printf("\"}");
        }
        printf("]}\n");
        return 0;
    }

    if (!active) {
        printf("Status: INACTIVE (interface '%s' not present)\n", cfg->ap);
        return 0;
    }

    printf("Status: ACTIVE\n");
    printf("  Physical IF : %s\n", cfg->phy);
    printf("  Virtual AP  : %s\n", cfg->ap);
    printf("  SSID        : %s\n", ssid);
    if (channel_info[0]) {
        printf("  Radio       : %s\n", channel_info);
    }
    printf("  Clients (%d) :\n", client_count);
    for (int i = 0; i < client_count; i++) {
        printf("    - %s  %s  (%s)\n", clients[i].mac, clients[i].ip, clients[i].host);
    }
    return 0;
}

static int cmd_stop(const Config *cfg) {
    if (geteuid() != 0) {
        fprintf(stderr, "Error: This command must be run as root (use sudo).\n");
        return 1;
    }
    cleanup_resources(cfg, cfg->delete_profile);
    printf("Hotspot stopped.\n");
    return 0;
}

static bool wait_for_ap_ready(const char *ap, int timeout_sec) {
    char buf[2048];
    const char *argv[] = {"nmcli", "-t", "-f", "DEVICE,STATE", "device", NULL};
    char prefix[80];
    snprintf(prefix, sizeof(prefix), "%s:", ap);
    size_t plen = strlen(prefix);
    struct timespec ts = {0, 200000000L}; /* 200ms */

    for (int i = 0; i < timeout_sec * 5; i++) {
        if (run_cmd(argv, buf, sizeof(buf), true) == 0) {
            char *saveptr = NULL;
            for (char *line = strtok_r(buf, "\n", &saveptr); line; line = strtok_r(NULL, "\n", &saveptr)) {
                if (strncmp(line, prefix, plen) == 0) {
                    const char *state = line + plen;
                    if (strcmp(state, "disconnected") == 0 || strcmp(state, "connected") == 0) {
                        return true;
                    }
                }
            }
        }
        nanosleep(&ts, NULL);
    }
    return false;
}

static int cmd_start(const Config *cfg) {
    if (geteuid() != 0) {
        fprintf(stderr, "Error: This command must be run as root (use sudo).\n");
        return 1;
    }

    char ap_mac[32];
    if (cfg->mac[0]) {
        copy_str(ap_mac, sizeof(ap_mac), cfg->mac);
    } else if (!random_mac(ap_mac, sizeof(ap_mac))) {
        fprintf(stderr, "Error: Failed to generate random MAC address.\n");
        return 1;
    }

    printf("Waiting for %s to connect...\n", cfg->phy);
    char link_info[2048];
    bool connected = false;
    const char *link_argv[] = {"iw", "dev", cfg->phy, "link", NULL};

    for (int i = 0; i < 90; i++) {
        if (run_cmd(link_argv, link_info, sizeof(link_info), true) == 0 &&
            strstr(link_info, "Connected to") != NULL) {
            connected = true;
            break;
        }
        sleep(2);
    }

    if (!connected) {
        fprintf(stderr, "Error: %s did not connect within 180 seconds.\n", cfg->phy);
        return 1;
    }

    int freq = 0;
    char *freq_ptr = strstr(link_info, "freq:");
    if (freq_ptr) {
        freq = atoi(freq_ptr + 5);
    }
    if (freq <= 0) {
        fprintf(stderr, "Error: Could not determine host Wi-Fi frequency.\n");
        return 1;
    }

    const char *band = NULL;
    int channel = 0;
    if (!freq_to_band_channel(freq, &band, &channel)) {
        fprintf(stderr, "Error: Unsupported Wi-Fi frequency: %d MHz\n", freq);
        return 1;
    }

    char ch_str[16];
    snprintf(ch_str, sizeof(ch_str), "%d", channel);
    printf("Host Wi-Fi: %d MHz -> matching band %s, channel %d\n", freq, band, channel);

    /* 1. Clear stale ap0 and P2P virtual interface occupying the 2nd slot */
    char p2p_if[80];
    snprintf(p2p_if, sizeof(p2p_if), "p2p-dev-%s", cfg->phy);
    const char *p2p_del[] = {"iw", "dev", p2p_if, "del", NULL};
    const char *nm_unmanaged_pre[] = {"nmcli", "device", "set", cfg->ap, "managed", "no", NULL};
    const char *ap_del_pre[] = {"iw", "dev", cfg->ap, "del", NULL};
    run_cmd(p2p_del, NULL, 0, true);
    run_cmd(nm_unmanaged_pre, NULL, 0, true);
    run_cmd(ap_del_pre, NULL, 0, true);

    /* 2. Create ap0 as __ap and set MAC while DOWN */
    const char *ap_add[] = {"iw", "dev", cfg->phy, "interface", "add", cfg->ap, "type", "__ap", NULL};
    if (run_cmd(ap_add, NULL, 0, false) != 0) {
        fprintf(stderr, "Error: Failed to create __ap interface %s.\n", cfg->ap);
        return 1;
    }

    const char *ip_down[] = {"ip", "link", "set", cfg->ap, "down", NULL};
    const char *ip_mac[] = {"ip", "link", "set", cfg->ap, "address", ap_mac, NULL};
    if (run_cmd(ip_down, NULL, 0, false) != 0 ||
        run_cmd(ip_mac, NULL, 0, false) != 0) {
        fprintf(stderr, "Error: Failed to configure %s MAC; rolling back.\n", cfg->ap);
        cleanup_resources(cfg, false);
        return 1;
    }

    /* 3. Create or update NM profile with band, channel, and preserve MAC */
    char profiles[4096];
    const char *nm_show[] = {"nmcli", "-t", "-f", "NAME", "connection", "show", NULL};
    if (run_cmd(nm_show, profiles, sizeof(profiles), false) != 0) {
        cleanup_resources(cfg, false);
        return 1;
    }

    bool profile_exists = false;
    char *saveptr = NULL;
    for (char *line = strtok_r(profiles, "\n", &saveptr); line; line = strtok_r(NULL, "\n", &saveptr)) {
        if (strcmp(line, cfg->profile) == 0) {
            profile_exists = true;
            break;
        }
    }

    if (!profile_exists) {
        if (strlen(cfg->password) < 8) {
            fprintf(stderr, "Error: WPA2 password (min 8 chars) required via --password, HOTSPOT_PSK, or %s.\n", cfg->config_path);
            cleanup_resources(cfg, false);
            return 1;
        }
        const char *nm_add[] = {
            "nmcli", "connection", "add", "type", "wifi", "ifname", cfg->ap,
            "con-name", cfg->profile, "autoconnect", "no", "ssid", cfg->ssid,
            "802-11-wireless.mode", "ap",
            "802-11-wireless.band", band,
            "802-11-wireless.channel", ch_str,
            "802-11-wireless.cloned-mac-address", "preserve",
            "wifi-sec.key-mgmt", "wpa-psk",
            "wifi-sec.psk", cfg->password, "ipv4.method", "shared",
            "ipv6.method", "ignore", NULL
        };
        if (run_cmd(nm_add, NULL, 0, false) != 0) {
            fprintf(stderr, "Error: Failed to create NetworkManager profile.\n");
            cleanup_resources(cfg, false);
            return 1;
        }
    } else {
        const char *nm_sync[] = {
            "nmcli", "connection", "modify", cfg->profile,
            "connection.interface-name", cfg->ap,
            "802-11-wireless.ssid", cfg->ssid,
            "802-11-wireless.band", band,
            "802-11-wireless.channel", ch_str,
            "802-11-wireless.cloned-mac-address", "preserve", NULL
        };
        if (run_cmd(nm_sync, NULL, 0, false) != 0) {
            cleanup_resources(cfg, false);
            return 1;
        }
        if (strlen(cfg->password) >= 8) {
            const char *nm_psk[] = {
                "nmcli", "connection", "modify", cfg->profile,
                "wifi-sec.key-mgmt", "wpa-psk",
                "wifi-sec.psk", cfg->password, NULL
            };
            if (run_cmd(nm_psk, NULL, 0, false) != 0) {
                cleanup_resources(cfg, false);
                return 1;
            }
        }
    }

    const char *nm_managed[] = {"nmcli", "device", "set", cfg->ap, "managed", "yes", NULL};
    if (run_cmd(nm_managed, NULL, 0, false) != 0) {
        cleanup_resources(cfg, false);
        return 1;
    }

    /* 4. Poll for readiness; fall back to type managed if __ap stalls */
    if (!wait_for_ap_ready(cfg->ap, 5)) {
        fprintf(stderr, "Info: %s unavailable as __ap; retrying as managed...\n", cfg->ap);
        run_cmd(nm_unmanaged_pre, NULL, 0, true);
        run_cmd(ap_del_pre, NULL, 0, true);
        run_cmd(p2p_del, NULL, 0, true);

        const char *ap_add_mgr[] = {"iw", "dev", cfg->phy, "interface", "add", cfg->ap, "type", "managed", NULL};
        if (run_cmd(ap_add_mgr, NULL, 0, false) != 0 ||
            run_cmd(ip_down, NULL, 0, false) != 0 ||
            run_cmd(ip_mac, NULL, 0, false) != 0 ||
            run_cmd(nm_managed, NULL, 0, false) != 0 ||
            !wait_for_ap_ready(cfg->ap, 5)) {
            fprintf(stderr, "Error: Timed out waiting for %s to become ready in NetworkManager; rolling back.\n", cfg->ap);
            cleanup_resources(cfg, false);
            return 1;
        }
    }

    const char *sysctl_fwd[] = {"sysctl", "-w", "net.ipv4.ip_forward=1", NULL};
    const char *nm_up[] = {"nmcli", "connection", "up", cfg->profile, "ifname", cfg->ap, NULL};

    if (run_cmd(sysctl_fwd, NULL, 0, false) != 0 ||
        run_cmd(nm_up, NULL, 0, false) != 0) {
        fprintf(stderr, "Error: Failed to bring up hotspot connection; rolling back.\n");
        cleanup_resources(cfg, false);
        return 1;
    }

    const char *ipt_chk1[] = {
        "iptables", "-C", "FORWARD", "-i", cfg->ap, "-o", cfg->phy,
        "-s", "10.42.0.0/24", "-j", "ACCEPT", NULL
    };
    const char *ipt_ins1[] = {
        "iptables", "-I", "FORWARD", "1", "-i", cfg->ap, "-o", cfg->phy,
        "-s", "10.42.0.0/24", "-j", "ACCEPT", NULL
    };
    if (run_cmd(ipt_chk1, NULL, 0, true) != 0 &&
        run_cmd(ipt_ins1, NULL, 0, false) != 0) {
        cleanup_resources(cfg, false);
        return 1;
    }

    const char *ipt_chk2[] = {
        "iptables", "-C", "FORWARD", "-i", cfg->phy, "-o", cfg->ap,
        "-d", "10.42.0.0/24", "-m", "conntrack", "--ctstate",
        "ESTABLISHED,RELATED", "-j", "ACCEPT", NULL
    };
    const char *ipt_ins2[] = {
        "iptables", "-I", "FORWARD", "2", "-i", cfg->phy, "-o", cfg->ap,
        "-d", "10.42.0.0/24", "-m", "conntrack", "--ctstate",
        "ESTABLISHED,RELATED", "-j", "ACCEPT", NULL
    };
    if (run_cmd(ipt_chk2, NULL, 0, true) != 0 &&
        run_cmd(ipt_ins2, NULL, 0, false) != 0) {
        cleanup_resources(cfg, false);
        return 1;
    }

    printf("Hotspot '%s' started on %s (%s).\n", cfg->ssid, cfg->ap, ap_mac);
    return 0;
}

static int cmd_install_hook(const Config *cfg) {
    if (geteuid() != 0) {
        fprintf(stderr, "Error: This command must be run as root (use sudo).\n");
        return 1;
    }

    char bin_path[1024];
    if (access("/run/current-system/sw/bin/nmcli-hotspot", X_OK) == 0) {
        snprintf(bin_path, sizeof(bin_path), "/run/current-system/sw/bin/nmcli-hotspot");
    } else {
        ssize_t len = readlink("/proc/self/exe", bin_path, sizeof(bin_path) - 1);
        if (len <= 0) {
            fprintf(stderr, "Error: Could not resolve binary path.\n");
            return 1;
        }
        bin_path[len] = '\0';
    }

    mkdir("/etc/NetworkManager", 0755);
    mkdir("/etc/NetworkManager/dispatcher.d", 0755);

    FILE *f = fopen(HOOK_PATH, "w");
    if (!f) {
        fprintf(stderr, "Error: Failed to write %s: %s\n", HOOK_PATH, strerror(errno));
        return 1;
    }

    fprintf(
        f,
        "#!/usr/bin/env bash\n"
        "IFACE=\"$1\"\n"
        "ACTION=\"$2\"\n\n"
        "if [[ \"$IFACE\" != \"%s\" ]]; then\n"
        "  exit 0\n"
        "fi\n\n"
        "case \"$ACTION\" in\n"
        "  up|connectivity-change)\n"
        "    \"%s\" --phy \"%s\" restart >/dev/null 2>&1 &\n"
        "    ;;\n"
        "  down)\n"
        "    \"%s\" --phy \"%s\" stop >/dev/null 2>&1\n"
        "    ;;\n"
        "esac\n",
        cfg->phy, bin_path, cfg->phy, bin_path, cfg->phy
    );
    fclose(f);
    chmod(HOOK_PATH, 0755);

    printf("Installed NetworkManager dispatcher hook at %s for interface '%s'.\n", HOOK_PATH, cfg->phy);
    return 0;
}

static int cmd_uninstall_hook(void) {
    if (geteuid() != 0) {
        fprintf(stderr, "Error: This command must be run as root (use sudo).\n");
        return 1;
    }
    if (unlink(HOOK_PATH) == 0) {
        printf("Removed %s.\n", HOOK_PATH);
    } else {
        printf("No dispatcher hook found at %s.\n", HOOK_PATH);
    }
    return 0;
}

int main(int argc, char **argv) {
    Config cfg;
    memset(&cfg, 0, sizeof(cfg));
    copy_str(cfg.config_path, sizeof(cfg.config_path), DEFAULT_CONFIG);
    copy_str(cfg.ap, sizeof(cfg.ap), "ap0");
    copy_str(cfg.profile, sizeof(cfg.profile), "nmcli-hotspot");
    copy_str(cfg.ssid, sizeof(cfg.ssid), "nmcli-hotspot");

    const char *env_psk = getenv("HOTSPOT_PSK");
    if (env_psk) copy_str(cfg.password, sizeof(cfg.password), env_psk);

    const char *cmd = NULL;
    const char *cli_phy = NULL;
    const char *cli_ap = NULL;
    const char *cli_profile = NULL;
    const char *cli_ssid = NULL;
    const char *cli_password = NULL;
    const char *cli_mac = NULL;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_usage();
            return 0;
        }
        if (strcmp(argv[i], "-v") == 0 || strcmp(argv[i], "--version") == 0) {
            printf("nmcli-hotspot %s\n", VERSION);
            return 0;
        }
        if (strcmp(argv[i], "--delete-profile") == 0) {
            cfg.delete_profile = true;
            continue;
        }
        if (strcmp(argv[i], "--json") == 0) {
            cfg.json_out = true;
            continue;
        }
        if ((strcmp(argv[i], "-c") == 0 || strcmp(argv[i], "--config") == 0) && i + 1 < argc) {
            copy_str(cfg.config_path, sizeof(cfg.config_path), argv[++i]);
            continue;
        }
        if (strcmp(argv[i], "--phy") == 0 && i + 1 < argc) {
            cli_phy = argv[++i];
            continue;
        }
        if (strcmp(argv[i], "--ap") == 0 && i + 1 < argc) {
            cli_ap = argv[++i];
            continue;
        }
        if (strcmp(argv[i], "--profile") == 0 && i + 1 < argc) {
            cli_profile = argv[++i];
            continue;
        }
        if (strcmp(argv[i], "--ssid") == 0 && i + 1 < argc) {
            cli_ssid = argv[++i];
            continue;
        }
        if (strcmp(argv[i], "--password") == 0 && i + 1 < argc) {
            cli_password = argv[++i];
            continue;
        }
        if (strcmp(argv[i], "--mac") == 0 && i + 1 < argc) {
            cli_mac = argv[++i];
            continue;
        }
        if (argv[i][0] != '-' && !cmd) {
            cmd = argv[i];
            continue;
        }
        fprintf(stderr, "Unknown option or argument: %s\n", argv[i]);
        print_usage();
        return 1;
    }

    if (!cmd) {
        print_usage();
        return 1;
    }

    if (strcmp(cmd, "check") == 0) {
        return cmd_check();
    }
    if (strcmp(cmd, "uninstall-hook") == 0) {
        return cmd_uninstall_hook();
    }

    load_config_file(&cfg);
    if (cli_phy) copy_str(cfg.phy, sizeof(cfg.phy), cli_phy);
    if (cli_ap) copy_str(cfg.ap, sizeof(cfg.ap), cli_ap);
    if (cli_profile) copy_str(cfg.profile, sizeof(cfg.profile), cli_profile);
    if (cli_ssid) copy_str(cfg.ssid, sizeof(cfg.ssid), cli_ssid);
    if (cli_password) copy_str(cfg.password, sizeof(cfg.password), cli_password);
    if (cli_mac) copy_str(cfg.mac, sizeof(cfg.mac), cli_mac);

    if (cfg.phy[0] == '\0' && !detect_phy(cfg.phy, sizeof(cfg.phy))) {
        fprintf(stderr, "Error: No wireless interface found. Specify one with --phy.\n");
        return 1;
    }

    if (strcmp(cmd, "status") == 0) return cmd_status(&cfg);
    if (strcmp(cmd, "stop") == 0) return cmd_stop(&cfg);
    if (strcmp(cmd, "start") == 0) return cmd_start(&cfg);
    if (strcmp(cmd, "restart") == 0) {
        int rc = cmd_stop(&cfg);
        if (rc != 0) return rc;
        return cmd_start(&cfg);
    }
    if (strcmp(cmd, "install-hook") == 0) return cmd_install_hook(&cfg);

    fprintf(stderr, "Unknown command: %s\n", cmd);
    print_usage();
    return 1;
}
