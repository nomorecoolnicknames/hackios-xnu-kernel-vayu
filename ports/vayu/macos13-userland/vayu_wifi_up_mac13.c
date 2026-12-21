/*
 * vayu_wifi_up_mac13.c -- Native macOS 13.4 Wi-Fi `en0` bringup & system directory helper
 *
 * Installed as `/redwood/bin/vayu-wifi-up` (and optionally `/Library/HakiOS/bin/vayu-wifi-up`),
 * launched by `com.hakios.wifi-native.macos.plist` (`Label = com.hakios.wifi-native`).
 *
 * Responsibilities:
 *   1. Ensure required writable system/cache/preferences directories exist BEFORE daemons
 *      hit ENOENT (`cfprefsd` 396x ENOENT, `HakiosMetal` shader cache, `Finder` Mobile Documents):
 *        - /private/var/db/hakios-metal-cache   (01777, shared by _windowserver UID 88 & root)
 *        - /private/var/tmp/hakios-metal-cache  (01777)
 *        - /private/var/db/LaunchServices       (0755)
 *        - /Library/Preferences/{,OpenDirectory,SystemConfiguration} (0755)
 *        - /private/var/hakios/wifi             (0700)
 *        - /private/var/root/Library/Preferences/ByHost (0700)
 *        - /Users/<user>/Library/{Preferences/ByHost,Caches,Mobile Documents} (preserving user uid:gid)
 *   2. Gate Wi-Fi actions on `macos_wifi_native=1` (unless `--force`), wait for `en0`,
 *      bring `en0` UP (`IFF_UP`), power on radio via Apple80211 ioctl (`SIOCSA80211`).
 *   3. Optionally associate using ONLY existing on-device config files (ZERO hardcoded secrets!):
 *        - `/private/var/hakios/wifi/wifi.conf`
 *        - `/Library/HakiOS/etc/wifi.conf`
 *        - `/redwood/etc/vayu-wifi/wifi.conf`
 *        - Or PMK file (`/redwood/etc/vayu-wifi/{wifi,gunwest}.pmk`) when `vayu_wifi_pmk_file=1`
 *          paired with `vayu_wifi_ssid` boot-arg or `/redwood/etc/vayu-wifi/ssid` file.
 *      Keys are handed once to the kernel via `SIOCSA80211` and immediately wiped with
 *      `vayu_wifi_up_secure_zero()`. No SSID secret, passphrase, or PMK is ever printed.
 *   4. Fix `configd` `SetInterfaceRank(en0) = Never (3)` & wake on-demand `airportd` via native
 *      macOS 13.4 utilities (`networksetup -detectnewhardware`, `-setnetworkserviceenabled Wi-Fi on`,
 *      `-getairportpower en0`, fallback `addNetworkInterface -i en0`, and `ipconfig set en0 DHCP`
 *      when linked without a non-link-local IPv4 address).
 *   5. Always exits 0 on normal completion so launchd `KeepAlive.SuccessfulExit=false` never loops.
 */
#define _DARWIN_C_SOURCE 1
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <signal.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "vayu_mac13_net_sweetd_f44_logic.h"

extern char **environ;

/* Apple80211 ioctl ABI matching bsd/dev/hakios.apple80211.c & src/wifi_ctl_macos.c */
#define VAYU_SIOCSA80211        0x802869c8u
#define VAYU_SIOCGA80211        0xc02869c9u

#define A80211_REQ_STATE        13
#define A80211_REQ_POWER        19
#define A80211_REQ_ASSOCIATE    20
#define A80211_REQ_ASSOC_RES    21

#define A80211_STATE_RUN        4
#define A80211_AUTH_OPEN        1
#define A80211_AUTH_WPA2_PSK    8
#define A80211_CIPHER_NONE      0
#define A80211_CIPHER_PMK       6
#define A80211_CIPHER_PASSPHRASE 10

struct vayu_apple80211req {
	char     name[16];
	int32_t  type;
	int32_t  value;
	uint32_t length;
	void    *data __attribute__((aligned(8)));
};

struct vayu_apple80211_assoc {
	uint32_t version;
	uint16_t mode;
	uint16_t auth_lower;
	uint16_t auth_upper;
	uint16_t unused_0;
	uint32_t ssid_length;
	uint8_t  ssid[32];
	uint8_t  bssid[6];
	uint8_t  unused_1[2];
	uint32_t key_version;
	uint32_t key_len;
	uint32_t key_cipher;
	uint16_t key_flags;
	uint16_t key_index;
	uint8_t  key[64];
	uint8_t  tail[0x250 - 0x88];
};

_Static_assert(sizeof(struct vayu_apple80211req) == 40,
    "apple80211req ABI size must remain 40 bytes");
_Static_assert(sizeof(struct vayu_apple80211_assoc) == 592,
    "apple80211_assoc ABI size must remain 592 bytes");
_Static_assert(offsetof(struct vayu_apple80211_assoc, key) == 0x48,
    "apple80211_assoc key field must stay at offset 0x48");

struct vayu_apple80211_power {
	uint32_t version;
	uint32_t count;
	uint32_t state[4];
};

static const char *g_ifname = "en0";
static bool g_dry_run = false;

/* ---- Directory creation helpers (cfprefsd + HakiosMetal shader cache + Finder) ---- */

static bool
ensure_dir_one(const char *path, mode_t mode, bool force_chmod, uid_t uid, gid_t gid, bool set_owner)
{
	struct stat st;

	if (stat(path, &st) == 0) {
		if (!S_ISDIR(st.st_mode)) {
			fprintf(stderr, "vayu-wifi-up: %s exists and is not a directory\n", path);
			return false;
		}
		if (force_chmod && !g_dry_run) {
			(void)chmod(path, mode);
		}
		return true;
	}
	if (g_dry_run) {
		printf("vayu-wifi-up: [dry-run] mkdir -m %04o %s\n", (unsigned)mode, path);
		return true;
	}
	if (mkdir(path, mode) != 0 && errno != EEXIST) {
		fprintf(stderr, "vayu-wifi-up: mkdir %s: %s\n", path, strerror(errno));
		return false;
	}
	if (force_chmod) {
		(void)chmod(path, mode);
	}
	if (set_owner) {
		(void)chown(path, uid, gid);
	}
	return true;
}

static bool
ensure_dir_p(const char *path, mode_t mode, bool force_chmod, uid_t uid, gid_t gid, bool set_owner)
{
	char buf[512];
	size_t len = strlen(path);

	if (len == 0 || len >= sizeof(buf)) {
		return false;
	}
	memcpy(buf, path, len + 1U);
	for (size_t i = 1; i < len; i++) {
		if (buf[i] == '/') {
			buf[i] = '\0';
			(void)ensure_dir_one(buf, 0755, false, uid, gid, set_owner);
			buf[i] = '/';
		}
	}
	return ensure_dir_one(buf, mode, force_chmod, uid, gid, set_owner);
}

static void
ensure_user_pref_dirs(const char *users_root)
{
	DIR *dir = opendir(users_root);
	struct dirent *ent;
	unsigned users_seen = 0;

	if (dir == NULL) {
		fprintf(stderr, "vayu-wifi-up: opendir %s: %s\n", users_root, strerror(errno));
		return;
	}
	while ((ent = readdir(dir)) != NULL) {
		char home[384], sub[512];
		struct stat st;

		if (!vayu_wifi_up_valid_username(ent->d_name)) {
			continue;
		}
		if (snprintf(home, sizeof(home), "%s/%s", users_root, ent->d_name) >= (int)sizeof(home)) {
			continue;
		}
		if (lstat(home, &st) != 0 || !S_ISDIR(st.st_mode)) {
			continue;
		}
		static const char *const rels[] = {
			"Library",
			"Library/Preferences",
			"Library/Preferences/ByHost",
			"Library/Caches",
			"Library/Mobile Documents",
		};
		for (size_t i = 0; i < sizeof(rels) / sizeof(rels[0]); i++) {
			if (snprintf(sub, sizeof(sub), "%s/%s", home, rels[i]) < (int)sizeof(sub)) {
				(void)ensure_dir_one(sub, 0755, false, st.st_uid, st.st_gid, true);
			}
		}
		users_seen++;
	}
	closedir(dir);
	printf("vayu-wifi-up: ensured Library/Preferences/ByHost for %u user(s) under %s\n",
	    users_seen, users_root);
}

static void
ensure_system_dirs(const char *root_prefix, const char *users_override)
{
	char p[512];
	const char *pfx = (root_prefix != NULL) ? root_prefix : "";
	static const struct {
		const char *path;
		mode_t      mode;
		bool        force_chmod;
	} sysdirs[] = {
		{ "/private/var/db/hakios-metal-cache",          01777, true  },
		{ "/private/var/tmp/hakios-metal-cache",         01777, true  },
		{ "/private/var/db/LaunchServices",              0755,  false },
		{ "/Library/Preferences",                        0755,  false },
		{ "/Library/Preferences/OpenDirectory",          0755,  false },
		{ "/Library/Preferences/SystemConfiguration",    0755,  false },
		{ "/private/var/hakios/wifi",                    0700,  false },
		{ "/private/var/root/Library/Preferences/ByHost",0700,  false },
	};
	unsigned ok_cnt = 0;

	for (size_t i = 0; i < sizeof(sysdirs) / sizeof(sysdirs[0]); i++) {
		if (snprintf(p, sizeof(p), "%s%s", pfx, sysdirs[i].path) < (int)sizeof(p)) {
			if (ensure_dir_p(p, sysdirs[i].mode, sysdirs[i].force_chmod, 0, 0, false)) {
				ok_cnt++;
			}
		}
	}
	printf("vayu-wifi-up: ensured %u/%zu system cache/prefs directories\n",
	    ok_cnt, sizeof(sysdirs) / sizeof(sysdirs[0]));

	if (users_override != NULL) {
		ensure_user_pref_dirs(users_override);
	} else if (snprintf(p, sizeof(p), "%s/Users", pfx) < (int)sizeof(p)) {
		ensure_user_pref_dirs(p);
	}
}

/* ---- Apple80211 & BSD interface helpers ---- */

static int
a80211_get(int sock, int32_t type, void *buf, uint32_t len, int32_t *val_out)
{
	struct vayu_apple80211req req;

	memset(&req, 0, sizeof(req));
	strncpy(req.name, g_ifname, sizeof(req.name) - 1U);
	req.type = type;
	req.length = len;
	req.data = buf;
	if (ioctl(sock, VAYU_SIOCGA80211, &req) != 0) {
		return errno != 0 ? errno : EIO;
	}
	if (val_out != NULL) {
		*val_out = req.value;
	}
	return 0;
}

static int
a80211_set(int sock, int32_t type, void *buf, uint32_t len, int32_t val)
{
	struct vayu_apple80211req req;

	memset(&req, 0, sizeof(req));
	strncpy(req.name, g_ifname, sizeof(req.name) - 1U);
	req.type = type;
	req.value = val;
	req.length = len;
	req.data = buf;
	if (ioctl(sock, VAYU_SIOCSA80211, &req) != 0) {
		return errno != 0 ? errno : EIO;
	}
	return 0;
}

static bool
iface_bring_up(int sock)
{
	struct ifreq ifr;

	memset(&ifr, 0, sizeof(ifr));
	strncpy(ifr.ifr_name, g_ifname, sizeof(ifr.ifr_name) - 1U);
	if (ioctl(sock, SIOCGIFFLAGS, &ifr) != 0) {
		fprintf(stderr, "vayu-wifi-up: SIOCGIFFLAGS(%s): %s\n", g_ifname, strerror(errno));
		return false;
	}
	if ((ifr.ifr_flags & IFF_UP) == 0) {
		ifr.ifr_flags |= IFF_UP;
		if (!g_dry_run && ioctl(sock, SIOCSIFFLAGS, &ifr) != 0) {
			fprintf(stderr, "vayu-wifi-up: SIOCSIFFLAGS(%s, IFF_UP): %s\n", g_ifname, strerror(errno));
			return false;
		}
		printf("vayu-wifi-up: set %s IFF_UP\n", g_ifname);
	}
	return true;
}

static bool
iface_has_routable_ipv4(const char *ifname)
{
	struct ifaddrs *ifap = NULL, *cur;
	bool found = false;

	if (getifaddrs(&ifap) != 0 || ifap == NULL) {
		return false;
	}
	for (cur = ifap; cur != NULL; cur = cur->ifa_next) {
		if (cur->ifa_name == NULL || cur->ifa_addr == NULL) {
			continue;
		}
		if (strcmp(cur->ifa_name, ifname) != 0 || cur->ifa_addr->sa_family != AF_INET) {
			continue;
		}
		const struct sockaddr_in *sin = (const struct sockaddr_in *)cur->ifa_addr;
		uint32_t addr = ntohl(sin->sin_addr.s_addr);
		if (addr != 0 && (addr >> 16) != 0xa9feU && (addr >> 24) != 127U) {
			found = true;
			break;
		}
	}
	freeifaddrs(ifap);
	return found;
}

/* ---- Bounded subprocess runner (native macOS tools only) ---- */

static int
run_tool_bounded(const char *path, char *const argv[], int timeout_sec)
{
	pid_t pid = 0;
	int err, st = 0;
	time_t deadline;

	if (access(path, X_OK) != 0) {
		return ENOENT;
	}
	if (g_dry_run) {
		printf("vayu-wifi-up: [dry-run] exec %s\n", path);
		return 0;
	}
	err = posix_spawn(&pid, path, NULL, NULL, argv, environ);
	if (err != 0) {
		fprintf(stderr, "vayu-wifi-up: spawn %s: %s\n", path, strerror(err));
		return err;
	}
	deadline = time(NULL) + timeout_sec;
	for (;;) {
		pid_t w = waitpid(pid, &st, WNOHANG);
		if (w == pid) {
			return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
		}
		if (w < 0) {
			return errno;
		}
		if (time(NULL) >= deadline) {
			(void)kill(pid, SIGKILL);
			(void)waitpid(pid, &st, 0);
			fprintf(stderr, "vayu-wifi-up: %s timed out after %d s\n", path, timeout_sec);
			return ETIMEDOUT;
		}
		usleep(100000);
	}
}

/* ---- Zero-secret on-device config loader ---- */

static bool
read_small_file(const char *path, char *buf, size_t cap, size_t *out_len)
{
	int fd = open(path, O_RDONLY);
	ssize_t n;

	if (fd < 0) {
		return false;
	}
	n = read(fd, buf, cap - 1U);
	close(fd);
	if (n <= 0) {
		return false;
	}
	buf[n] = '\0';
	*out_len = (size_t)n;
	return true;
}

static bool
load_device_wifi_conf(const vayu_mac13_bootargs_t *ba, vayu_wifi_up_conf_t *conf,
    const char **used_path)
{
	char raw[2048];
	size_t n = 0;
	static const char *const conf_candidates[] = {
		"/private/var/hakios/wifi/wifi.conf",
		"/Library/HakiOS/etc/wifi.conf",
		"/redwood/etc/vayu-wifi/wifi.conf",
	};

	*used_path = NULL;
	vayu_wifi_up_secure_zero(conf, sizeof(*conf));

	for (size_t i = 0; i < sizeof(conf_candidates) / sizeof(conf_candidates[0]); i++) {
		if (!read_small_file(conf_candidates[i], raw, sizeof(raw), &n)) {
			continue;
		}
		const char *why = NULL;
		bool ok = vayu_wifi_up_parse_conf(conf, raw, n, &why);
		vayu_wifi_up_secure_zero(raw, sizeof(raw));
		if (ok) {
			*used_path = conf_candidates[i];
			return true;
		}
		fprintf(stderr, "vayu-wifi-up: ignoring invalid %s (%s)\n",
		    conf_candidates[i], why != NULL ? why : "parse error");
	}

	/* Fallback: kernel PMK file (vayu_wifi_pmk_file=1) + SSID from boot-arg or ssid file */
	if (ba != NULL && ba->vayu_wifi_pmk_file) {
		static const char *const pmk_candidates[] = {
			"/redwood/etc/vayu-wifi/wifi.pmk",
			"/redwood/etc/vayu-wifi/gunwest.pmk",
		};
		char ssid_buf[VAYU_WIFI_UP_SSID_MAX + 8U];
		size_t ssid_n = 0;

		memset(ssid_buf, 0, sizeof(ssid_buf));
		if (ba->vayu_wifi_ssid_len > 0) {
			memcpy(ssid_buf, ba->vayu_wifi_ssid, ba->vayu_wifi_ssid_len);
			ssid_n = ba->vayu_wifi_ssid_len;
		} else if (read_small_file("/redwood/etc/vayu-wifi/ssid", ssid_buf, sizeof(ssid_buf), &ssid_n)) {
			const char *sp = ssid_buf;
			while (ssid_n > 0 && (sp[ssid_n - 1U] == '\n' || sp[ssid_n - 1U] == '\r')) {
				ssid_n--;
			}
		}
		if (ssid_n > 0 && ssid_n <= VAYU_WIFI_UP_SSID_MAX) {
			for (size_t i = 0; i < sizeof(pmk_candidates) / sizeof(pmk_candidates[0]); i++) {
				uint8_t pmk[VAYU_WIFI_UP_PMK_BYTES];
				if (!read_small_file(pmk_candidates[i], raw, sizeof(raw), &n)) {
					continue;
				}
				bool ok = vayu_wifi_up_parse_pmk_hex(raw, n, pmk);
				vayu_wifi_up_secure_zero(raw, sizeof(raw));
				if (ok) {
					memcpy(conf->ssid, ssid_buf, ssid_n);
					conf->ssid[ssid_n] = '\0';
					conf->ssid_len = (uint32_t)ssid_n;
					memcpy(conf->key, pmk, sizeof(pmk));
					conf->key_len = VAYU_WIFI_UP_PMK_BYTES;
					conf->have_key = true;
					conf->key_is_pmk = true;
					conf->open = false;
					vayu_wifi_up_secure_zero(pmk, sizeof(pmk));
					*used_path = pmk_candidates[i];
					return true;
				}
				vayu_wifi_up_secure_zero(pmk, sizeof(pmk));
			}
		}
	}
	return false;
}

static void
try_associate_from_conf(int sock, const vayu_wifi_up_conf_t *conf, const char *src_path)
{
	struct vayu_apple80211_assoc assoc;
	int err, res = 0, state = 0;

	memset(&assoc, 0, sizeof(assoc));
	assoc.version = 1;
	assoc.mode = 1;
	assoc.auth_lower = A80211_AUTH_OPEN;
	assoc.auth_upper = conf->open ? A80211_AUTH_OPEN : A80211_AUTH_WPA2_PSK;
	assoc.ssid_length = conf->ssid_len;
	memcpy(assoc.ssid, conf->ssid, conf->ssid_len);
	if (!conf->open) {
		assoc.key_version = 1;
		assoc.key_len = conf->key_len;
		assoc.key_cipher = conf->key_is_pmk ? A80211_CIPHER_PMK : A80211_CIPHER_PASSPHRASE;
		memcpy(assoc.key, conf->key, conf->key_len);
	}

	printf("vayu-wifi-up: joining %s (ssid_len=%u, mode=%s, source=%s)\n",
	    g_ifname, conf->ssid_len,
	    conf->open ? "open" : (conf->key_is_pmk ? "wpa2-pmk" : "wpa2-passphrase"),
	    src_path);

	if (g_dry_run) {
		vayu_wifi_up_secure_zero(&assoc, sizeof(assoc));
		return;
	}

	err = a80211_set(sock, A80211_REQ_ASSOCIATE, &assoc, sizeof(assoc), 0);
	vayu_wifi_up_secure_zero(&assoc, sizeof(assoc));
	if (err != 0) {
		fprintf(stderr, "vayu-wifi-up: ASSOCIATE refused: %s\n", strerror(err));
		return;
	}
	for (unsigned tick = 0; tick < 60U; tick++) {
		if (a80211_get(sock, A80211_REQ_ASSOC_RES, NULL, 0, &res) == 0 && res != 0) {
			break;
		}
		if (a80211_get(sock, A80211_REQ_STATE, NULL, 0, &state) == 0 && state == A80211_STATE_RUN) {
			break;
		}
		usleep(250000);
	}
	printf("vayu-wifi-up: association result=%d state=%d\n", res, state);
}

static void
configure_macos_network_services(int sock)
{
	int state = 0;

	/* 1. Ask SystemConfiguration/configd to create a NetworkService for newly-attached en0 */
	char *const detect_args[] = { (char *)"networksetup", (char *)"-detectnewhardware", NULL };
	(void)run_tool_bounded("/usr/sbin/networksetup", detect_args, 15);

	char *const enable_args[] = {
		(char *)"networksetup", (char *)"-setnetworkserviceenabled", (char *)"Wi-Fi", (char *)"on", NULL
	};
	(void)run_tool_bounded("/usr/sbin/networksetup", enable_args, 10);

	/* 2. Wake on-demand com.apple.airportd via native CoreWLAN/airportd MachService query */
	char *const wake_args[] = {
		(char *)"networksetup", (char *)"-getairportpower", (char *)g_ifname, NULL
	};
	(void)run_tool_bounded("/usr/sbin/networksetup", wake_args, 10);

	/* 3. Fallback: Apple's addNetworkInterface (if present) ensures configd service rank != Never */
	char *const addif_args[] = {
		(char *)"addNetworkInterface", (char *)"-i", (char *)g_ifname, NULL
	};
	(void)run_tool_bounded("/usr/sbin/addNetworkInterface", addif_args, 15);

	/* 4. If associated (RUN) but still lacking a routable IPv4 address, request DHCP on en0 */
	if (a80211_get(sock, A80211_REQ_STATE, NULL, 0, &state) == 0 &&
	    state == A80211_STATE_RUN && !iface_has_routable_ipv4(g_ifname)) {
		char *const dhcp_args[] = {
			(char *)"ipconfig", (char *)"set", (char *)g_ifname, (char *)"DHCP", NULL
		};
		printf("vayu-wifi-up: %s linked without IPv4; requesting DHCP via ipconfig\n", g_ifname);
		(void)run_tool_bounded("/usr/sbin/ipconfig", dhcp_args, 15);
	}
}

static void
read_kernel_bootargs(vayu_mac13_bootargs_t *out)
{
	char raw[4096];
	size_t len = sizeof(raw) - 1U;

	memset(raw, 0, sizeof(raw));
	if (sysctlbyname("kern.bootargs", raw, &len, NULL, 0) == 0) {
		raw[len < sizeof(raw) ? len : sizeof(raw) - 1U] = '\0';
		vayu_mac13_parse_bootargs(raw, out);
	} else {
		memset(out, 0, sizeof(*out));
	}
}

static void
usage(void)
{
	printf("usage: vayu-wifi-up [--dirs-only] [--force] [--dry-run] [--ifname en0] "
	    "[--wait-secs 60] [--root-prefix DIR] [--users-root DIR]\n");
}

int
main(int argc, char **argv)
{
	bool dirs_only = false, force = false;
	int wait_secs = 60;
	const char *root_prefix = NULL;
	const char *users_root = NULL;
	vayu_mac13_bootargs_t ba;
	vayu_wifi_up_conf_t conf;
	const char *conf_src = NULL;
	int sock = -1;
	int32_t state = 0;

	setvbuf(stdout, NULL, _IOLBF, 0);
	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--dirs-only") == 0) {
			dirs_only = true;
		} else if (strcmp(argv[i], "--force") == 0) {
			force = true;
		} else if (strcmp(argv[i], "--dry-run") == 0) {
			g_dry_run = true;
		} else if (strcmp(argv[i], "--ifname") == 0 && i + 1 < argc) {
			g_ifname = argv[++i];
		} else if (strcmp(argv[i], "--wait-secs") == 0 && i + 1 < argc) {
			wait_secs = atoi(argv[++i]);
			if (wait_secs < 1) wait_secs = 1;
			if (wait_secs > 300) wait_secs = 300;
		} else if (strcmp(argv[i], "--root-prefix") == 0 && i + 1 < argc) {
			root_prefix = argv[++i];
		} else if (strcmp(argv[i], "--users-root") == 0 && i + 1 < argc) {
			users_root = argv[++i];
		} else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
			usage();
			return 0;
		} else {
			usage();
			return 2;
		}
	}

	/* Step 1: Always ensure cache + cfprefsd + Finder directories exist */
	ensure_system_dirs(root_prefix, users_root);
	if (dirs_only) {
		return 0;
	}

	/* Step 2: Check opt-in gate (macos_wifi_native=1) */
	read_kernel_bootargs(&ba);
	if (!force && !ba.macos_wifi_native) {
		printf("vayu-wifi-up: macos_wifi_native not set; system dirs done, exiting cleanly\n");
		return 0;
	}

	/* Step 3: Wait for en0 to attach (WCN3990 firmware + initial scan takes ~30-45s) */
	for (int elapsed = 0; elapsed < wait_secs * 2; elapsed++) {
		if (if_nametoindex(g_ifname) != 0) {
			break;
		}
		usleep(500000);
	}
	if (if_nametoindex(g_ifname) == 0) {
		fprintf(stderr, "vayu-wifi-up: %s did not appear within %d s\n", g_ifname, wait_secs);
		return 0; /* Clean exit: do not crash-loop launchd */
	}

	sock = socket(AF_INET, SOCK_DGRAM, 0);
	if (sock < 0) {
		fprintf(stderr, "vayu-wifi-up: socket: %s\n", strerror(errno));
		return 0;
	}

	/* Step 4: Bring en0 UP and power radio ON via Apple80211 ioctl */
	(void)iface_bring_up(sock);
	{
		struct vayu_apple80211_power pwr;
		memset(&pwr, 0, sizeof(pwr));
		pwr.version = 1;
		pwr.count = 1;
		pwr.state[0] = 1;
		if (!g_dry_run) {
			(void)a80211_set(sock, A80211_REQ_POWER, &pwr, sizeof(pwr), 1);
		}
	}

	/* Step 5: Associate from on-device config/PMK file if not already linked */
	if (a80211_get(sock, A80211_REQ_STATE, NULL, 0, &state) != 0 || state != A80211_STATE_RUN) {
		if (load_device_wifi_conf(&ba, &conf, &conf_src)) {
			try_associate_from_conf(sock, &conf, conf_src);
			vayu_wifi_up_secure_zero(&conf, sizeof(conf));
		} else {
			printf("vayu-wifi-up: no on-device wifi.conf/PMK found; leaving join to UI/wifi_ctl_macos\n");
		}
	} else {
		printf("vayu-wifi-up: %s already associated (state=RUN)\n", g_ifname);
	}

	/* Step 6: Register Wi-Fi service with configd (fixes Rank=Never) & wake airportd */
	configure_macos_network_services(sock);

	close(sock);
	printf("vayu-wifi-up: done (%s ready)\n", g_ifname);
	return 0;
}
