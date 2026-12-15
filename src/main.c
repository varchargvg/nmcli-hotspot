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
#include <unistd.h>

#define VERSION "0.1.1"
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
        char *saveptr = NULL;
        for (char *line = strtok_r(buf, "\n", &saveptr); line; line = strtok_r(NULL, "\n", &saveptr)) {
            if (strstr(line, "managed") && strstr(line, "AP")) {
                combo = true;
                break;
            }
        }
        if (combo) {
            printf("[OK] Wireless hardware supports simultaneous managed + AP mode.\n");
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