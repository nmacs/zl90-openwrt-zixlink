// SPDX-License-Identifier: GPL-2.0
/*
 * modemd — dual-SIM LTE manager for OpenWrt (SIMCom A7602E-H / RNDIS и др.)
 *
 * Инициализация модемов зашита в драйверы (drv_table). В конфиге — только
 * SIM-специфика, железо, политика USBNET и мониторинг.
 *
 * build:
 *   -DHAVE_GPIOD=1  libgpiod 1.x
 *   -DHAVE_GPIOD=2  libgpiod 2.x
 *   (без флага)     sysfs GPIO (нужен CONFIG_GPIO_SYSFS)
 * libs: -luci -lubox -lblobmsg_json [-lgpiod]
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <libubox/blobmsg_json.h>
#include <linux/if_link.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <linux/watchdog.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/ip.h>
#include <netinet/ip_icmp.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <syslog.h>
#include <termios.h>
#include <time.h>
#include <uci.h>
#include <unistd.h>

#undef HAVE_GPIOD

#if HAVE_GPIOD
#include <gpiod.h>
#endif

#define MAX_SIMS 2
#define MAX_TGT 8
#define MAX_SEQ 40
#define SEQ_LEN 256
#define MAX_STQ 48
#define AT_RESP 8192
#define JSON_SZ 65536
#define CTRL_BUF 16384
#define SMS_MAX 100
#define SMS_TEXT 1600
#define SMS_HEX_SZ (SMS_TEXT * 4 + 8)  /* hex UTF-16BE + NUL */
#define SMS_PAY_SZ (SMS_TEXT * 4 + 16) /* hex + 0x1A + NUL, с запасом */
#define SMS_JOBS 16
#define SMS_DEL 64

/* ============================ лог / утилиты ============================ */
static int fg = 0, loglevel = LOG_INFO;
static volatile sig_atomic_t stop_req;

static void lg(int p, const char *fmt, ...)
{
	if (p > loglevel) {
		return;
	}

	va_list ap;
	va_start(ap, fmt);

	if (fg) {
		vfprintf(stderr, fmt, ap);
		fputc('\n', stderr);
	} else {
		vsyslog(p, fmt, ap);
	}

	va_end(ap);
}

#define DBG(...) lg(LOG_DEBUG, __VA_ARGS__)
#define INFO(...) lg(LOG_INFO, __VA_ARGS__)
#define WARN(...) lg(LOG_WARNING, __VA_ARGS__)
#define ERR(...) lg(LOG_ERR, __VA_ARGS__)

static int64_t now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void msleep(int ms)
{
	struct timespec ts = {ms / 1000, (long)(ms % 1000) * 1000000L};
	nanosleep(&ts, NULL);
}

static int rdfile(const char *path, char *buf, size_t n)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		return -1;
	}

	int r = read(fd, buf, n - 1);
	close(fd);
	if (r < 0) {
		return -1;
	}

	buf[r] = 0;
	while (r > 0 &&
		   (buf[r - 1] == '\n' || buf[r - 1] == '\r' || buf[r - 1] == ' ')) {
		buf[--r] = 0;
	}

	return r;
}

static int wrfile(const char *path, const char *fmt, ...)
{
	char b[512];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(b, sizeof b, fmt, ap);
	va_end(ap);
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (fd < 0) {
		return -1;
	}
	int r = write(fd, b, strlen(b));
	close(fd);
	return r;
}

static pid_t spawn(char *const argv[], const char *env_extra)
{
	pid_t p = fork();
	if (p == 0) {
		if (env_extra) {
			putenv(strdup(env_extra));
		}
		setsid();
		int fd = open("/dev/null", O_RDWR);
		if (fd >= 0) {
			dup2(fd, 0);
			dup2(fd, 1);
			dup2(fd, 2);
			if (fd > 2) {
				close(fd);
			}
		}
		execvp(argv[0], argv);
		_exit(127);
	}
	return p;
}

static int run_wait(char *const argv[])
{
	pid_t p = spawn(argv, NULL);
	if (p < 0) {
		return -1;
	}
	int st = 0;
	while (waitpid(p, &st, 0) < 0 && errno == EINTR) {
	}
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static void spawn_stdin(char *const argv[], const char *data)
{
	int pp[2];
	if (pipe(pp) < 0) {
		return;
	}
	pid_t p = fork();
	if (p == 0) {
		close(pp[1]);
		dup2(pp[0], 0);
		close(pp[0]);
		setsid();
		int fd = open("/dev/null", O_RDWR);
		if (fd >= 0) {
			dup2(fd, 1);
			dup2(fd, 2);
			if (fd > 2) {
				close(fd);
			}
		}
		execvp(argv[0], argv);
		_exit(127);
	}
	close(pp[0]);
	if (p > 0) {
		size_t l = strlen(data), off = 0;
		while (off < l) {
			ssize_t w = write(pp[1], data + off, l - off);
			if (w <= 0) {
				break;
			}
			off += (size_t)w;
		}
	}
	close(pp[1]);
	if (p > 0) {
		waitpid(p, NULL, WNOHANG);
	}
}

static int str_copy(char *d, size_t n, const char *s, const char *what)
{
	size_t l = strlen(s);
	if (!n) {
		return -1;
	}

	if (l >= n) {
		WARN("%s: truncate '%.48s...' (%zu >= %zu)", what, s, l, n);
		snprintf(d, n, "%.*s", (int)(n - 1), s);
		return -1;
	}

	memcpy(d, s, l + 1);
	return 0;
}

static int path_join(char *d, size_t n, const char *dir, const char *name)
{
	int k = snprintf(d, n, "%s/%s", dir, name);
	if (k < 0 || (size_t)k >= n) {
		WARN("path too long: %s/%s", dir, name);
		return -1;
	}
	return 0;
}

static void unesc(char *d, size_t n, const char *s)
{
	size_t o = 0;
	for (; *s && o + 1 < n; s++) {
		if (*s == '\\' && s[1]) {
			s++;
			switch (*s) {
			case 'r':
				d[o++] = '\r';
				break;
			case 'n':
				d[o++] = '\n';
				break;
			case 't':
				d[o++] = '\t';
				break;
			default:
				d[o++] = *s;
			}
		} else {
			d[o++] = *s;
		}
	}
	d[o] = 0;
}

static void jesc(char *d, size_t n, const char *s)
{
	size_t o = 0;
	for (; *s && o + 7 < n; s++) {
		unsigned char c = (unsigned char)*s;
		if (c == '"' || c == '\\') {
			d[o++] = '\\';
			d[o++] = (char)c;
		} else if (c == '\n') {
			d[o++] = '\\';
			d[o++] = 'n';
		} else if (c == '\r') {
			d[o++] = '\\';
			d[o++] = 'r';
		} else if (c == '\t') {
			d[o++] = '\\';
			d[o++] = 't';
		} else if (c < 0x20) {
			o += (size_t)snprintf(d + o, n - o, "\\u%04x", c);
		} else {
			d[o++] = (char)c;
		}
	}
	d[o] = 0;
}

static size_t jl(char *b, size_t n, size_t p, const char *fmt, ...)
{
	if (p + 1 >= n) {
		return n ? n - 1 : 0;
	}
	va_list ap;
	va_start(ap, fmt);
	int k = vsnprintf(b + p, n - p, fmt, ap);
	va_end(ap);
	if (k < 0) {
		return p;
	}
	return (p + (size_t)k >= n) ? n - 1 : p + (size_t)k;
}

/* n-е поле CSV с учётом кавычек; кавычки снимаются */
static int csv_field(const char *s, int n, char *out, size_t on)
{
	int f = 0, q = 0;
	const char *st = s;
	size_t o = 0;
	for (const char *p = s;; p++) {
		if (*p == '"') {
			q = !q;
			continue;
		}
		if ((!q && *p == ',') || !*p) {
			if (f == n) {
				for (const char *c = st; c < p && o + 1 < on; c++) {
					if (*c != '"') {
						out[o++] = *c;
					}
				}
				out[o] = 0;
				return 0;
			}
			f++;
			st = p + 1;
			if (!*p) {
				break;
			}
		}
	}
	out[0] = 0;
	return -1;
}

/*looks like hex UCS2? */
static int is_hexstr(const char *s)
{
	size_t l = strlen(s);
	if (!l || (l % 4)) {
		return 0;
	}
	for (size_t i = 0; i < l; i++) {
		if (!isxdigit((unsigned char)s[i])) {
			return 0;
		}
	}
	return 1;
}

/* ============================== конфиг ============================== */
enum { REQ_ANY = 0, REQ_ALL, REQ_ICMP, REQ_TCP };

enum { RAT_AUTO = 0, RAT_GSM, RAT_WCDMA, RAT_LTE };

typedef struct {
	char host[96];
	int timeout;
} icmp_t;

typedef struct {
	char host[96];
	int port, timeout;
	char send[160], expect[64];
} tcp_t;

typedef struct {
	int mon_enable;
	int interval, icmp_timeout, tcp_timeout, require;
	int fail_redial, fail_reset, fail_switch, status_interval;
	icmp_t icmp[MAX_TGT];
	int n_icmp;
	tcp_t tcp[MAX_TGT];
	int n_tcp;
} mon_t;

typedef struct {
	char id[32], name[64];
	int enabled, priority;
	char gpio[80];
	int gpio_val;
	char det_gpio[80], det_bias[16];
	int det_level, det_debounce_ms, det_only_active;
	/* только SIM-специфика */
	char apn[96], user[64], pass[64], pin[16], iptype[12], cid[4], oper[16];
	int auth; /* 0 none 1 PAP 2 CHAP */
	int rat;  /* RAT_* */
	int metric, max_attempts;
	mon_t mon;
} sim_t;

static struct {
	char usbpath[64], vid[8], pid[8], modem[32];
	char g_reset[80], g_power[80], g_pwrkey[80];
	int reset_level, reset_ms, power_level, power_off_ms;
	int pwrkey_level, pwrkey_ms, boot_settle;
	int boot_timeout, sim_timeout, reg_timeout, ip_timeout, at_timeout;
	int tty_min, usb_settle_ms, probe_tries, off_delay_ms;
	int graceful_off; /* 0 нет, 1 CFUN=0, 2 CFUN=0 + CPOF */
	int watchdog, keep_on_exit;
	int det_poll_ms, det_block, revert_on_insert, det_only_active;
	int revert_interval, revert_idle_kb, backoff_max;
	char netif[IFNAMSIZ], netmode[16], netifd_iface[32], dhcp_script[128];
	char at_port[32], aux_port[32];
	char status_file[128], ctrl_sock[128];
	/* usbnet provisioning */
	int prov_enable, ip_mode, tpos, dhcps, dhcpe, netmode_usb, netport,
		prov_tries_max;
	char usbnet_mac[20], prov_stamp[128];
	/* sms */
	int sms_enable, sms_persist, sms_sync_interval, sms_delete_after;
	char sms_storage[8], sms_spool[128], sms_handler[128];
	char sms_allow[8][32];
	int n_allow;
	mon_t mon;
	sim_t sim[MAX_SIMS];
	int n_sim;
} cfg;

static struct uci_context *uctx;

static const char *oget(struct uci_section *s, const char *n)
{
	return uci_lookup_option_string(uctx, s, n);
}

static int oint(struct uci_section *s, const char *n, int d)
{
	const char *v = oget(s, n);
	return v ? atoi(v) : d;
}

static void ostr(struct uci_section *s, const char *n, char *d, size_t sz)
{
	const char *v = oget(s, n);
	if (v) {
		snprintf(d, sz, "%s", v);
	}
}

static void add_icmp(mon_t *m, const char *v)
{
	if (m->n_icmp >= MAX_TGT) {
		return;
	}
	icmp_t t;
	memset(&t, 0, sizeof t);
	if (str_copy(t.host, sizeof t.host, v, "icmp target") < 0) {
		return;
	}
	t.timeout = m->icmp_timeout;
	m->icmp[m->n_icmp++] = t;
}

static void add_tcp(mon_t *m, const char *v)
{
	if (m->n_tcp >= MAX_TGT) {
		return;
	}
	tcp_t t;
	memset(&t, 0, sizeof t);
	t.timeout = m->tcp_timeout;
	t.port = 443;
	char buf[384];
	int k = snprintf(buf, sizeof buf, "%s", v);
	if (k < 0 || (size_t)k >= sizeof buf) {
		WARN("tcp target too long");
		return;
	}
	char *p1 = strchr(buf, '|');
	if (p1) {
		*p1 = 0;
		char *p2 = strchr(p1 + 1, '|');
		if (p2) {
			*p2 = 0;
			unesc(t.expect, sizeof t.expect, p2 + 1);
		}
		unesc(t.send, sizeof t.send, p1 + 1);
	}
	char *c = strrchr(buf, ':');
	if (c) {
		*c = 0;
		t.port = atoi(c + 1);
	}
	if (t.port < 1 || t.port > 65535) {
		WARN("bad tcp port in '%s'", v);
		return;
	}
	if (str_copy(t.host, sizeof t.host, buf, "tcp host") < 0) {
		return;
	}
	m->tcp[m->n_tcp++] = t;
}

static void uci_list(struct uci_section *s, const char *name,
					 void (*fn)(void *, const char *), void *priv)
{
	struct uci_option *o = uci_lookup_option(uctx, s, name);
	if (!o) {
		return;
	}
	if (o->type == UCI_TYPE_LIST) {
		struct uci_element *e;
		uci_foreach_element(&o->v.list, e) fn(priv, e->name);
	} else {
		fn(priv, o->v.string);
	}
}

static void cb_icmp(void *p, const char *v)
{
	add_icmp((mon_t *)p, v);
}

static void cb_tcp(void *p, const char *v)
{
	add_tcp((mon_t *)p, v);
}

static void cb_allow(void *p, const char *v)
{
	(void)p;
	if (cfg.n_allow < 8) {
		str_copy(cfg.sms_allow[cfg.n_allow++], 32, v, "sms_allow");
	}
}

static void parse_mon(struct uci_section *s, mon_t *m)
{
	m->mon_enable = oint(s, "mon_enable", m->mon_enable);
	m->interval = oint(s, "interval", m->interval);
	m->icmp_timeout = oint(s, "icmp_timeout", m->icmp_timeout);
	m->tcp_timeout = oint(s, "tcp_timeout", m->tcp_timeout);
	m->fail_redial = oint(s, "fail_redial", m->fail_redial);
	m->fail_reset = oint(s, "fail_reset", m->fail_reset);
	m->fail_switch = oint(s, "fail_switch", m->fail_switch);
	m->status_interval = oint(s, "status_interval", m->status_interval);
	const char *r = oget(s, "require");
	if (r) {
		m->require = !strcmp(r, "all")	  ? REQ_ALL
					 : !strcmp(r, "icmp") ? REQ_ICMP
					 : !strcmp(r, "tcp")  ? REQ_TCP
										  : REQ_ANY;
	}
	if (uci_lookup_option(uctx, s, "icmp")) {
		m->n_icmp = 0;
		uci_list(s, "icmp", cb_icmp, m);
	}
	if (uci_lookup_option(uctx, s, "tcp")) {
		m->n_tcp = 0;
		uci_list(s, "tcp", cb_tcp, m);
	}
}

static void cfg_defaults(void)
{
	memset(&cfg, 0, sizeof cfg);
	str_copy(cfg.vid, sizeof cfg.vid, "1e0e", "vid");
	str_copy(cfg.pid, sizeof cfg.pid, "9011", "pid");
	str_copy(cfg.modem, sizeof cfg.modem, "auto", "modem");
	cfg.reset_level = 0;
	cfg.reset_ms = 300;
	cfg.power_level = 1;
	cfg.power_off_ms = 3000;
	cfg.pwrkey_level = 0;
	cfg.pwrkey_ms = 600;
	cfg.boot_settle = 500;
	cfg.boot_timeout = 70;
	cfg.sim_timeout = 30;
	cfg.reg_timeout = 60;
	cfg.ip_timeout = 30;
	cfg.at_timeout = 3;
	cfg.tty_min = 0;
	cfg.usb_settle_ms = 2500;
	cfg.probe_tries = 6;
	cfg.off_delay_ms = 2000;
	cfg.graceful_off = 1;
	cfg.det_poll_ms = 250;
	cfg.det_block = 1;
	cfg.revert_on_insert = 1;
	cfg.revert_interval = 900;
	cfg.revert_idle_kb = 512;
	cfg.backoff_max = 1800;
	str_copy(cfg.netif, sizeof cfg.netif, "lte0", "netif");
	str_copy(cfg.netmode, sizeof cfg.netmode, "netifd", "netmode");
	str_copy(cfg.netifd_iface, sizeof cfg.netifd_iface, "wwan", "netifd_iface");
	str_copy(cfg.dhcp_script, sizeof cfg.dhcp_script,
			 "/usr/lib/modemd/dhcp.script", "dhcp_script");
	str_copy(cfg.status_file, sizeof cfg.status_file, "/tmp/modemd/status.json",
			 "status_file");
	str_copy(cfg.ctrl_sock, sizeof cfg.ctrl_sock, "/var/run/modemd.sock",
			 "ctrl_sock");
	cfg.prov_enable = 0;
	cfg.ip_mode = cfg.tpos = cfg.dhcps = cfg.dhcpe = -1;
	cfg.netmode_usb = cfg.netport = -1;
	cfg.prov_tries_max = 2;
	str_copy(cfg.prov_stamp, sizeof cfg.prov_stamp, "/etc/modemd/usbnet.stamp",
			 "prov_stamp");
	cfg.sms_enable = 1;
	cfg.sms_sync_interval = 120;
	cfg.sms_delete_after = 1;
	str_copy(cfg.sms_storage, sizeof cfg.sms_storage, "ME", "sms_storage");
	str_copy(cfg.sms_spool, sizeof cfg.sms_spool, "/tmp/modemd/sms.json",
			 "sms_spool");
	mon_t *m = &cfg.mon;
	m->mon_enable = 1;
	m->interval = 10;
	m->icmp_timeout = 2000;
	m->tcp_timeout = 3000;
	m->require = REQ_ANY;
	m->fail_redial = 3;
	m->fail_reset = 6;
	m->fail_switch = 9;
	m->status_interval = 30;
	add_icmp(m, "1.1.1.1");
	add_icmp(m, "8.8.8.8");
	add_tcp(m, "1.1.1.1:443");
}

static void parse_globals(struct uci_section *s)
{
	ostr(s, "usbpath", cfg.usbpath, sizeof cfg.usbpath);
	ostr(s, "vid", cfg.vid, sizeof cfg.vid);
	ostr(s, "pid", cfg.pid, sizeof cfg.pid);
	ostr(s, "modem", cfg.modem, sizeof cfg.modem);
	ostr(s, "reset_gpio", cfg.g_reset, sizeof cfg.g_reset);
	ostr(s, "power_gpio", cfg.g_power, sizeof cfg.g_power);
	ostr(s, "pwrkey_gpio", cfg.g_pwrkey, sizeof cfg.g_pwrkey);
	cfg.reset_level = oint(s, "reset_level", cfg.reset_level);
	cfg.reset_ms = oint(s, "reset_ms", cfg.reset_ms);
	cfg.power_level = oint(s, "power_level", cfg.power_level);
	cfg.power_off_ms = oint(s, "power_off_ms", cfg.power_off_ms);
	cfg.pwrkey_level = oint(s, "pwrkey_level", cfg.pwrkey_level);
	cfg.pwrkey_ms = oint(s, "pwrkey_ms", cfg.pwrkey_ms);
	cfg.boot_settle = oint(s, "boot_settle_ms", cfg.boot_settle);
	cfg.boot_timeout = oint(s, "boot_timeout", cfg.boot_timeout);
	cfg.sim_timeout = oint(s, "sim_timeout", cfg.sim_timeout);
	cfg.reg_timeout = oint(s, "reg_timeout", cfg.reg_timeout);
	cfg.ip_timeout = oint(s, "ip_timeout", cfg.ip_timeout);
	cfg.at_timeout = oint(s, "at_timeout", cfg.at_timeout);
	cfg.tty_min = oint(s, "tty_min", cfg.tty_min);
	cfg.usb_settle_ms = oint(s, "usb_settle_ms", cfg.usb_settle_ms);
	cfg.probe_tries = oint(s, "probe_tries", cfg.probe_tries);
	cfg.off_delay_ms = oint(s, "off_delay_ms", cfg.off_delay_ms);
	cfg.graceful_off = oint(s, "graceful_off", cfg.graceful_off);
	cfg.watchdog = oint(s, "watchdog", cfg.watchdog);
	cfg.keep_on_exit = oint(s, "keep_on_exit", cfg.keep_on_exit);
	cfg.det_poll_ms = oint(s, "det_poll_ms", cfg.det_poll_ms);
	cfg.det_block = oint(s, "det_block", cfg.det_block);
	cfg.revert_on_insert = oint(s, "revert_on_insert", cfg.revert_on_insert);
	cfg.det_only_active = oint(s, "det_only_active", cfg.det_only_active);
	cfg.revert_interval = oint(s, "revert_interval", cfg.revert_interval);
	cfg.revert_idle_kb = oint(s, "revert_idle_kb", cfg.revert_idle_kb);
	cfg.backoff_max = oint(s, "backoff_max", cfg.backoff_max);
	ostr(s, "netif", cfg.netif, sizeof cfg.netif);
	ostr(s, "netmode", cfg.netmode, sizeof cfg.netmode);
	ostr(s, "netifd_iface", cfg.netifd_iface, sizeof cfg.netifd_iface);
	ostr(s, "dhcp_script", cfg.dhcp_script, sizeof cfg.dhcp_script);
	ostr(s, "at_port", cfg.at_port, sizeof cfg.at_port);
	ostr(s, "aux_port", cfg.aux_port, sizeof cfg.aux_port);
	ostr(s, "status_file", cfg.status_file, sizeof cfg.status_file);
	ostr(s, "ctrl_sock", cfg.ctrl_sock, sizeof cfg.ctrl_sock);
	cfg.prov_enable = oint(s, "usbnet_provision", cfg.prov_enable);
	cfg.ip_mode = oint(s, "usbnet_ip_mode", cfg.ip_mode);
	cfg.tpos = oint(s, "usbnet_tpos", cfg.tpos);
	cfg.dhcps = oint(s, "usbnet_dhcp_start", cfg.dhcps);
	cfg.dhcpe = oint(s, "usbnet_dhcp_end", cfg.dhcpe);
	cfg.netmode_usb = oint(s, "usbnet_mode", cfg.netmode_usb);
	cfg.netport = oint(s, "usbnet_port", cfg.netport);
	cfg.prov_tries_max = oint(s, "usbnet_max_tries", cfg.prov_tries_max);
	ostr(s, "usbnet_mac", cfg.usbnet_mac, sizeof cfg.usbnet_mac);
	ostr(s, "usbnet_stamp", cfg.prov_stamp, sizeof cfg.prov_stamp);
	if ((cfg.dhcps >= 0 || cfg.dhcpe >= 0) && cfg.tpos < 0) {
		cfg.tpos = 0;
	}
	if (cfg.dhcpe >= 0 && cfg.dhcps < 0) {
		cfg.dhcps = 100;
	}
	cfg.sms_enable = oint(s, "sms_enable", cfg.sms_enable);
	cfg.sms_persist = oint(s, "sms_persist", cfg.sms_persist);
	cfg.sms_sync_interval = oint(s, "sms_sync_interval", cfg.sms_sync_interval);
	cfg.sms_delete_after = oint(s, "sms_delete_after", cfg.sms_delete_after);
	ostr(s, "sms_storage", cfg.sms_storage, sizeof cfg.sms_storage);
	ostr(s, "sms_handler", cfg.sms_handler, sizeof cfg.sms_handler);
	if (cfg.sms_persist) {
		str_copy(cfg.sms_spool, sizeof cfg.sms_spool, "/etc/modemd/sms.json",
				 "spool");
	} else {
		ostr(s, "sms_spool", cfg.sms_spool, sizeof cfg.sms_spool);
	}
	cfg.n_allow = 0;
	uci_list(s, "sms_allow", cb_allow, NULL);
	loglevel = oint(s, "loglevel", loglevel);
}

static int rat_parse(const char *s)
{
	if (!s) {
		return RAT_AUTO;
	}
	if (!strcasecmp(s, "lte") || !strcasecmp(s, "4g")) {
		return RAT_LTE;
	}
	if (!strcasecmp(s, "wcdma") || !strcasecmp(s, "3g") ||
		!strcasecmp(s, "umts")) {
		return RAT_WCDMA;
	}
	if (!strcasecmp(s, "gsm") || !strcasecmp(s, "2g")) {
		return RAT_GSM;
	}
	return RAT_AUTO;
}

static void parse_sim(struct uci_section *s)
{
	if (cfg.n_sim >= MAX_SIMS) {
		return;
	}
	sim_t *c = &cfg.sim[cfg.n_sim++];
	memset(c, 0, sizeof *c);
	str_copy(c->id, sizeof c->id, s->e.name, "sim id");
	str_copy(c->name, sizeof c->name, s->e.name, "sim name");
	ostr(s, "name", c->name, sizeof c->name);
	c->enabled = oint(s, "enabled", 1);
	c->priority = oint(s, "priority", 100);
	ostr(s, "switch_gpio", c->gpio, sizeof c->gpio);
	c->gpio_val = oint(s, "switch_value", 1);
	ostr(s, "detect_gpio", c->det_gpio, sizeof c->det_gpio);
	ostr(s, "detect_bias", c->det_bias, sizeof c->det_bias);
	c->det_level = oint(s, "detect_level", 1);
	c->det_debounce_ms = oint(s, "detect_debounce_ms", 250);
	c->det_only_active = oint(s, "detect_only_active", cfg.det_only_active);
	ostr(s, "apn", c->apn, sizeof c->apn);
	ostr(s, "username", c->user, sizeof c->user);
	ostr(s, "password", c->pass, sizeof c->pass);
	ostr(s, "pin", c->pin, sizeof c->pin);
	ostr(s, "operator", c->oper, sizeof c->oper);
	str_copy(c->iptype, sizeof c->iptype, "IP", "iptype");
	ostr(s, "iptype", c->iptype, sizeof c->iptype);
	str_copy(c->cid, sizeof c->cid, "1", "cid");
	ostr(s, "cid", c->cid, sizeof c->cid);
	const char *a = oget(s, "auth");
	c->auth = a ? (!strcmp(a, "pap") ? 1 : !strcmp(a, "chap") ? 2 : 0) : 0;
	c->rat = rat_parse(oget(s, "rat"));
	c->metric = oint(s, "metric", 100);
	c->max_attempts = oint(s, "max_attempts", 2);
	c->mon = cfg.mon;
	parse_mon(s, &c->mon);
}

static void load_config(int initial)
{
	cfg_defaults();
	struct uci_package *pkg = NULL;
	if (!uctx) {
		uctx = uci_alloc_context();
	}
	if (uci_load(uctx, "modemd", &pkg) != UCI_OK || !pkg) {
		ERR("cannot load /etc/config/modemd");
		if (initial) {
			exit(1);
		}
		return;
	}
	struct uci_element *e;
	uci_foreach_element(&pkg->sections, e)
	{
		struct uci_section *s = uci_to_section(e);
		if (!strcmp(s->type, "globals")) {
			parse_globals(s);
		} else if (!strcmp(s->type, "monitor")) {
			parse_mon(s, &cfg.mon);
		}
	}
	uci_foreach_element(&pkg->sections, e)
	{
		struct uci_section *s = uci_to_section(e);
		if (!strcmp(s->type, "sim")) {
			parse_sim(s);
		}
	}
	uci_unload(uctx, pkg);
	if (!cfg.n_sim) {
		ERR("no sim sections");
		if (initial) {
			exit(1);
		}
	}
}

/* ============================ runtime ============================ */
enum {
	ST_OFF = 0,
	ST_PWRDOWN,
	ST_MUX,
	ST_BOOT,
	ST_WAIT_USB,
	ST_PORTS,
	ST_PROVISION,
	ST_PROV_WAIT,
	ST_SIMWAIT,
	ST_ATINIT,
	ST_WAIT_REG,
	ST_NETUP,
	ST_DIAL,
	ST_DHCP,
	ST_WAIT_IP,
	ST_ONLINE,
	ST_BACKOFF
};

static const char *st_name[] = {
	"off",		 "pwr_down",  "mux",	  "boot",	 "wait_usb", "ports",
	"provision", "prov_wait", "sim_wait", "at_init", "wait_reg", "net_up",
	"dial",		 "dhcp",	  "wait_ip",  "online",	 "backoff"};

static struct {
	int sim, state, attempt, fails, level, trial, fallback, switches;
	int tty_last, probes, prov_tries, fix_done;
	int64_t sm_next, boot_start, sim_start, reg_start, ip_start, online_since,
		tty_since;
	int64_t blocked[MAX_SIMS], backoff[MAX_SIMS];
	int64_t next_probe, next_status, next_revert, backoff_until, next_sms;
	int64_t rev_rx, rev_tx, stat_at;
	char ifname[IFNAMSIZ], ip[64], last_error[192];
	unsigned long long rx, tx;
	double rx_kbps, tx_kbps;
} rt;

static sim_t *cur(void)
{
	return &cfg.sim[rt.sim];
}

static mon_t *curmon(void)
{
	return &cur()->mon;
}

/* ============================== GPIO ============================== */
typedef struct {
	char spec[80];
	int valid, cur, sysfs, fd, is_input, sysfs_owned;
#if HAVE_GPIOD == 1
	struct gpiod_chip *chip;
	struct gpiod_line *line;
#elif HAVE_GPIOD == 2
	struct gpiod_chip *chip;
	struct gpiod_line_request *req;
	unsigned off;
#endif
} gpio_t;

static void gpio_close(gpio_t *g)
{
	if (!g->valid) {
		return;
	}
#if HAVE_GPIOD == 1
	if (g->line) {
		gpiod_line_release(g->line);
	}
	if (g->chip) {
		gpiod_chip_close(g->chip);
	}
	g->line = NULL;
	g->chip = NULL;
#elif HAVE_GPIOD == 2
	if (g->req) {
		gpiod_line_request_release(g->req);
	}
	if (g->chip) {
		gpiod_chip_close(g->chip);
	}
	g->req = NULL;
	g->chip = NULL;
#endif
	if (g->fd >= 0) {
		close(g->fd);
		g->fd = -1;
	}
	if (g->sysfs >= 0 && g->sysfs_owned) {
		wrfile("/sys/class/gpio/unexport", "%d", g->sysfs);
	}
	g->valid = 0;
	g->sysfs = -1;
	g->sysfs_owned = 0;
}

static int gpio_init(gpio_t *g, const char *spec, int initial)
{
	memset(g, 0, sizeof *g);
	g->fd = -1;
	g->sysfs = -1;
	if (!spec || !*spec) {
		return 0;
	}
	str_copy(g->spec, sizeof g->spec, spec, "gpio spec");
#if HAVE_GPIOD
	char tmp[80];
	str_copy(tmp, sizeof tmp, spec, "gpio spec");
	char *colon = strchr(tmp, ':');
	if (colon) {
		*colon = 0;
		int off = atoi(colon + 1);
		const char *name = tmp;
#if HAVE_GPIOD == 1
		g->chip = gpiod_chip_open_lookup(name);
		if (!g->chip) {
			ERR("gpiod: chip %s: %s", name, strerror(errno));
			return -1;
		}
		g->line = gpiod_chip_get_line(g->chip, off);
		if (!g->line ||
			gpiod_line_request_output(g->line, "modemd", initial) < 0) {
			ERR("gpiod: line %s:%d: %s", name, off, strerror(errno));
			gpio_close(g);
			return -1;
		}
#else
		char path[128];
		if (name[0] == '/') {
			snprintf(path, sizeof path, "%s", name);
		} else {
			snprintf(path, sizeof path, "/dev/%s", name);
		}
		g->chip = gpiod_chip_open(path);
		if (!g->chip) {
			ERR("gpiod2: %s: %s", path, strerror(errno));
			return -1;
		}
		g->off = (unsigned)off;
		struct gpiod_line_settings *st = gpiod_line_settings_new();
		gpiod_line_settings_set_direction(st, GPIOD_LINE_DIRECTION_OUTPUT);
		gpiod_line_settings_set_output_value(
			st, initial ? GPIOD_LINE_VALUE_ACTIVE : GPIOD_LINE_VALUE_INACTIVE);
		struct gpiod_line_config *lc = gpiod_line_config_new();
		gpiod_line_config_add_line_settings(lc, &g->off, 1, st);
		struct gpiod_request_config *rc = gpiod_request_config_new();
		gpiod_request_config_set_consumer(rc, "modemd");
		g->req = gpiod_chip_request_lines(g->chip, rc, lc);
		gpiod_request_config_free(rc);
		gpiod_line_config_free(lc);
		gpiod_line_settings_free(st);
		if (!g->req) {
			ERR("gpiod2: %s:%d: %s", name, off, strerror(errno));
			gpio_close(g);
			return -1;
		}
#endif
		g->cur = initial;
		g->valid = 1;
		INFO("gpio %s:%d = %d (output, libgpiod)", name, off, initial);
		return 0;
	}
#endif
	int num = atoi(g->spec);
	if (num <= 0) {
		ERR("bad gpio spec '%s' (sysfs mode expects a number)", spec);
		return -1;
	}
	g->sysfs = num;
	g->sysfs_owned = (wrfile("/sys/class/gpio/export", "%d", num) > 0);
	char p[128];
	snprintf(p, sizeof p, "/sys/class/gpio/gpio%d/direction", num);
	if (wrfile(p, "%s", initial ? "high" : "low") < 0) {
		ERR("sysfs gpio %d: %s", num, strerror(errno));
		return -1;
	}
	snprintf(p, sizeof p, "/sys/class/gpio/gpio%d/value", num);
	g->fd = open(p, O_RDWR | O_CLOEXEC);
	if (g->fd < 0) {
		return -1;
	}
	g->cur = initial;
	g->valid = 1;
	INFO("gpio %d = %d (output, sysfs)", num, initial);
	return 0;
}

static int gpio_init_input(gpio_t *g, const char *spec, const char *consumer,
						   const char *bias)
{
	(void)bias;
	memset(g, 0, sizeof *g);
	g->fd = -1;
	g->sysfs = -1;
	g->is_input = 1;
	if (!spec || !*spec) {
		return 0;
	}
	str_copy(g->spec, sizeof g->spec, spec, "gpio spec");
#if HAVE_GPIOD
	char tmp[80];
	str_copy(tmp, sizeof tmp, spec, "gpio spec");
	char *colon = strchr(tmp, ':');
	if (colon) {
		*colon = 0;
		int off = atoi(colon + 1);
		const char *name = tmp;
#if HAVE_GPIOD == 1
		g->chip = gpiod_chip_open_lookup(name);
		if (!g->chip) {
			ERR("gpiod: chip %s: %s", name, strerror(errno));
			return -1;
		}
		g->line = gpiod_chip_get_line(g->chip, off);
		if (!g->line || gpiod_line_request_input(g->line, consumer) < 0) {
			ERR("gpiod: input %s:%d: %s", name, off, strerror(errno));
			gpio_close(g);
			return -1;
		}
		if (bias[0] && strcmp(bias, "off")) {
			WARN("bias '%s' ignored with libgpiod v1 (задайте в DT)", bias);
		}
#else
		char path[128];
		if (name[0] == '/') {
			snprintf(path, sizeof path, "%s", name);
		} else {
			snprintf(path, sizeof path, "/dev/%s", name);
		}
		g->chip = gpiod_chip_open(path);
		if (!g->chip) {
			ERR("gpiod2: %s: %s", path, strerror(errno));
			return -1;
		}
		g->off = (unsigned)off;
		struct gpiod_line_settings *st = gpiod_line_settings_new();
		gpiod_line_settings_set_direction(st, GPIOD_LINE_DIRECTION_INPUT);
		if (!strcmp(bias, "pull-up")) {
			gpiod_line_settings_set_bias(st, GPIOD_LINE_BIAS_PULL_UP);
		} else if (!strcmp(bias, "pull-down")) {
			gpiod_line_settings_set_bias(st, GPIOD_LINE_BIAS_PULL_DOWN);
		} else {
			gpiod_line_settings_set_bias(st, GPIOD_LINE_BIAS_DISABLED);
		}
		struct gpiod_line_config *lc = gpiod_line_config_new();
		gpiod_line_config_add_line_settings(lc, &g->off, 1, st);
		struct gpiod_request_config *rc = gpiod_request_config_new();
		gpiod_request_config_set_consumer(rc, consumer);
		g->req = gpiod_chip_request_lines(g->chip, rc, lc);
		gpiod_request_config_free(rc);
		gpiod_line_config_free(lc);
		gpiod_line_settings_free(st);
		if (!g->req) {
			ERR("gpiod2: input %s:%d: %s", name, off, strerror(errno));
			gpio_close(g);
			return -1;
		}
#endif
		g->valid = 1;
		INFO("gpio %s:%d input (%s)", name, off, consumer);
		return 0;
	}
#endif
	int num = atoi(g->spec);
	if (num <= 0) {
		ERR("bad detect gpio '%s'", spec);
		return -1;
	}
	g->sysfs = num;
	g->sysfs_owned = (wrfile("/sys/class/gpio/export", "%d", num) > 0);
	char p[128];
	snprintf(p, sizeof p, "/sys/class/gpio/gpio%d/direction", num);
	if (wrfile(p, "in") < 0) {
		DBG("gpio%d direction: %s", num, strerror(errno));
	}
	snprintf(p, sizeof p, "/sys/class/gpio/gpio%d/value", num);
	g->fd = open(p, O_RDONLY | O_CLOEXEC);
	if (g->fd < 0) {
		ERR("gpio%d value: %s", num, strerror(errno));
		return -1;
	}
	g->valid = 1;
	INFO("gpio %d input (%s, sysfs)", num, consumer);
	return 0;
}

static int gpio_get(gpio_t *g)
{
	if (!g->valid) {
		return -1;
	}
#if HAVE_GPIOD == 1
	if (g->line) {
		int v = gpiod_line_get_value(g->line);
		return v < 0 ? -1 : !!v;
	}
#elif HAVE_GPIOD == 2
	if (g->req) {
		enum gpiod_line_value v = gpiod_line_request_get_value(g->req, g->off);
		return v == GPIOD_LINE_VALUE_ERROR ? -1
										   : (v == GPIOD_LINE_VALUE_ACTIVE);
	}
#endif
	if (g->fd >= 0) {
		char b[8];
		int r = pread(g->fd, b, sizeof b - 1, 0);
		if (r <= 0) {
			return -1;
		}
		b[r] = 0;
		return atoi(b) ? 1 : 0;
	}
	return -1;
}

static void gpio_set(gpio_t *g, int v)
{
	if (!g->valid || g->is_input) {
		return;
	}
	v = !!v;
	if (g->cur == v) {
		return;
	}
#if HAVE_GPIOD == 1
	if (g->line) {
		gpiod_line_set_value(g->line, v);
	}
#elif HAVE_GPIOD == 2
	if (g->req) {
		gpiod_line_request_set_value(g->req, g->off,
									 v ? GPIOD_LINE_VALUE_ACTIVE
									   : GPIOD_LINE_VALUE_INACTIVE);
	}
#endif
	if (g->fd >= 0) {
		char c = (char)('0' + v);
		if (pwrite(g->fd, &c, 1, 0) != 1) {
			WARN("gpio %s write: %s", g->spec, strerror(errno));
		}
	}
	g->cur = v;
	DBG("gpio %s -> %d", g->spec, v);
}

static gpio_t gp_reset, gp_power, gp_pwrkey;
static gpio_t gp_mux[MAX_SIMS], gp_det[MAX_SIMS];
static int gp_mux_n, gp_det_n;
static int mux_idx[MAX_SIMS], det_idx[MAX_SIMS];

static int pool_find(gpio_t *pool, int n, const char *spec)
{
	for (int j = 0; j < n; j++) {
		if (!strcmp(pool[j].spec, spec)) {
			return j;
		}
	}
	return -1;
}

static int mux_setup(void)
{
	gp_mux_n = 0;
	for (int i = 0; i < cfg.n_sim; i++) {
		mux_idx[i] = -1;
		if (!cfg.sim[i].gpio[0]) {
			continue;
		}
		int j = pool_find(gp_mux, gp_mux_n, cfg.sim[i].gpio);
		if (j < 0) {
			if (gp_mux_n >= MAX_SIMS) {
				ERR("too many mux lines");
				return -1;
			}
			j = gp_mux_n;
			if (gpio_init(&gp_mux[j], cfg.sim[i].gpio, 0) < 0) {
				return -1;
			}
			gp_mux_n++;
		}
		mux_idx[i] = j;
	}
	INFO("mux lines: %d (shared by %d SIMs)", gp_mux_n, cfg.n_sim);
	return 0;
}

static int det_setup(void)
{
	gp_det_n = 0;
	for (int i = 0; i < cfg.n_sim; i++) {
		det_idx[i] = -1;
		if (!cfg.sim[i].det_gpio[0]) {
			continue;
		}
		int j = pool_find(gp_det, gp_det_n, cfg.sim[i].det_gpio);
		if (j < 0) {
			if (gp_det_n >= MAX_SIMS) {
				ERR("too many detect lines");
				return -1;
			}
			j = gp_det_n;
			char cons[40];
			snprintf(cons, sizeof cons, "modemd-det-%s", cfg.sim[i].id);
			if (gpio_init_input(&gp_det[j], cfg.sim[i].det_gpio, cons,
								cfg.sim[i].det_bias) < 0) {
				return -1;
			}
			gp_det_n++;
		}
		det_idx[i] = j;
	}
	return 0;
}

/* ======================= наличие SIM (card detect) ======================= */
static struct {
	int valid, raw, raw_level, stable;
	int64_t raw_since, last;
} det[MAX_SIMS];

static void det_event(int i, int present);

static void det_init(void)
{
	for (int i = 0; i < MAX_SIMS; i++) {
		det[i].valid = 0;
		det[i].raw = det[i].stable = det[i].raw_level = -1;
		det[i].raw_since = det[i].last = 0;
	}
}

static int det_present(int i)
{
	if (i < 0 || i >= cfg.n_sim) {
		return 0;
	}
	if (!det[i].valid || det[i].stable < 0) {
		return 1;
	}
	if (cfg.sim[i].det_only_active && rt.sim != i) {
		return 1;
	}
	return det[i].stable;
}

static void det_poll(int force)
{
	int64_t t = now_ms();
	for (int i = 0; i < cfg.n_sim; i++) {
		det[i].valid = (det_idx[i] >= 0);
		if (!det[i].valid) {
			continue;
		}
		if (!force && t - det[i].last < cfg.det_poll_ms) {
			continue;
		}
		det[i].last = t;
		int v = gpio_get(&gp_det[det_idx[i]]);
		if (v < 0) {
			continue;
		}
		det[i].raw_level = v;
		int p = (v == cfg.sim[i].det_level);
		if (p != det[i].raw) {
			det[i].raw = p;
			det[i].raw_since = t;
		}
		if (det[i].stable == p) {
			continue;
		}
		if (force || det[i].stable < 0 ||
			t - det[i].raw_since >= cfg.sim[i].det_debounce_ms) {
			det[i].stable = p;
			INFO("SIM %s: card %s (gpio %s = %d, want %d)", cfg.sim[i].name,
				 p ? "INSERTED" : "REMOVED", cfg.sim[i].det_gpio, v,
				 cfg.sim[i].det_level);
			det_event(i, p);
		}
	}
}

/* ============================ USB / tty ============================ */
static struct {
	char name[32], netif[IFNAMSIZ], vid[8], pid[8];

	struct {
		char name[24];
		int ifnum;
	} tty[12];

	int n_tty, present;
} usb;

static void tty_add(const char *nm, int ifnum)
{
	if (strlen(nm) >= sizeof usb.tty[0].name) {
		return;
	}
	for (int i = 0; i < usb.n_tty; i++) {
		if (!strcmp(usb.tty[i].name, nm)) {
			return;
		}
	}
	if (usb.n_tty >= 12) {
		return;
	}
	str_copy(usb.tty[usb.n_tty].name, sizeof usb.tty[0].name, nm, "tty");
	usb.tty[usb.n_tty].ifnum = ifnum;
	usb.n_tty++;
}

static int usb_find(void)
{
	memset(&usb, 0, sizeof usb);
	DIR *d = opendir("/sys/bus/usb/devices");
	if (!d) {
		return -1;
	}
	struct dirent *e;
	while ((e = readdir(d))) {
		if (e->d_name[0] == '.' || strchr(e->d_name, ':') ||
			!strncmp(e->d_name, "usb", 3)) {
			continue;
		}
		if (strlen(e->d_name) >= sizeof usb.name) {
			continue;
		}
		char p[512], a[600], vid[8] = "", pid[8] = "";
		if (path_join(p, sizeof p, "/sys/bus/usb/devices", e->d_name) < 0) {
			continue;
		}
		if (path_join(a, sizeof a, p, "idVendor") == 0) {
			rdfile(a, vid, sizeof vid);
		}
		if (path_join(a, sizeof a, p, "idProduct") == 0) {
			rdfile(a, pid, sizeof pid);
		}
		int ok = cfg.usbpath[0]
					 ? !strcmp(e->d_name, cfg.usbpath)
					 : (!strcasecmp(vid, cfg.vid) && !strcasecmp(pid, cfg.pid));
		if (!ok) {
			continue;
		}
		str_copy(usb.name, sizeof usb.name, e->d_name, "usb dev");
		str_copy(usb.vid, sizeof usb.vid, vid, "vid");
		str_copy(usb.pid, sizeof usb.pid, pid, "pid");
		usb.present = 1;
		break;
	}
	closedir(d);
	if (!usb.present) {
		return -1;
	}
	d = opendir("/sys/bus/usb/devices");
	if (!d) {
		return 0;
	}
	size_t pl = strlen(usb.name);
	while ((e = readdir(d))) {
		if (strncmp(e->d_name, usb.name, pl) || e->d_name[pl] != ':') {
			continue;
		}
		int ifnum = atoi(e->d_name + pl + 1);
		char ip[512], np[560], tp[560];
		if (path_join(ip, sizeof ip, "/sys/bus/usb/devices", e->d_name) < 0) {
			continue;
		}
		if (path_join(np, sizeof np, ip, "net") == 0) {
			DIR *nd = opendir(np);
			if (nd) {
				struct dirent *ne;
				while ((ne = readdir(nd))) {
					if (ne->d_name[0] == '.' ||
						strlen(ne->d_name) >= sizeof usb.netif) {
						continue;
					}
					str_copy(usb.netif, sizeof usb.netif, ne->d_name, "netif");
					break;
				}
				closedir(nd);
			}
		}
		DIR *id = opendir(ip);
		if (!id) {
			continue;
		}
		struct dirent *ie;
		while ((ie = readdir(id))) {
			if (!strncmp(ie->d_name, "ttyUSB", 6) ||
				!strncmp(ie->d_name, "ttyACM", 6)) {
				tty_add(ie->d_name, ifnum);
			} else if (!strcmp(ie->d_name, "tty")) {
				if (path_join(tp, sizeof tp, ip, "tty") < 0) {
					continue;
				}
				DIR *td = opendir(tp);
				if (td) {
					struct dirent *te;
					while ((te = readdir(td))) {
						if (!strncmp(te->d_name, "ttyUSB", 6) ||
							!strncmp(te->d_name, "ttyACM", 6)) {
							tty_add(te->d_name, ifnum);
						}
					}
					closedir(td);
				}
			}
		}
		closedir(id);
	}
	closedir(d);
	for (int i = 1; i < usb.n_tty; i++) {
		for (int j = i;
			 j > 0 && atoi(usb.tty[j].name + 6) < atoi(usb.tty[j - 1].name + 6);
			 j--) {
			__typeof__(usb.tty[0]) t = usb.tty[j];
			usb.tty[j] = usb.tty[j - 1];
			usb.tty[j - 1] = t;
		}
	}
	return 0;
}

static int tty_open(const char *dev)
{
	char p[64];
	snprintf(p, sizeof p, "/dev/%s", dev);
	int fd = open(p, O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0) {
		DBG("open %s: %s", p, strerror(errno));
		return -1;
	}
	ioctl(fd, TIOCEXCL);
	struct termios t;
	if (tcgetattr(fd, &t) == 0) {
		cfmakeraw(&t);
		cfsetispeed(&t, B115200);
		cfsetospeed(&t, B115200);
		t.c_cflag |= CLOCAL | CREAD;
		t.c_cflag &= ~CRTSCTS;
		t.c_cc[VMIN] = 0;
		t.c_cc[VTIME] = 0;
		tcsetattr(fd, TCSANOW, &t);
	}
	tcflush(fd, TCIOFLUSH);
	return fd;
}

/* ============================== AT ============================== */
static int at_fd = -1, aux_fd = -1;
static char at_name[24], aux_name[24];

static struct {
	int reg, sim_ready, link_down;
	char last_urc[160];
} urc;

static int sms_cmti_flag; /* ставится из +CMTI, обрабатывается sms_tick */

static void urc_handle(const char *l)
{
	str_copy(urc.last_urc, sizeof urc.last_urc, l, "urc");
	if (!strncmp(l, "+CEREG:", 7) || !strncmp(l, "+CGREG:", 7)) {
		const char *c = strchr(l, ',');
		int st = c ? atoi(c + 1) : -1;
		urc.reg = (st == 1 || st == 5);
	} else if (!strncmp(l, "+CPIN:", 6)) {
		urc.sim_ready = !!strstr(l, "READY");
	} else if (!strncmp(l, "+CGEV:", 6)) {
		if (strstr(l, "DEACT")) {
			urc.link_down = 1;
			INFO("URC: %s", l);
		} else if (strstr(l, " ACT")) {
			urc.link_down = 0;
		}
	} else if (!strncmp(l, "+PDP:", 5)) {
		if (strstr(l, "DEACT")) {
			urc.link_down = 1;
		}
	} else if (!strcmp(l, "NO CARRIER")) {
		urc.link_down = 1;
		INFO("URC: %s", l);
	} else if (!strncmp(l, "+SIMCARD:", 9)) {
		urc.sim_ready = strstr(l, "AVAILABLE") && !strstr(l, "NOT AVAILABLE");
	} else if (!strncmp(l, "+CMTI:", 6)) {
		sms_cmti_flag = 1;
		INFO("URC: %s", l);
	} else if (!strncmp(l, "+CDSI:", 6)) {
		sms_cmti_flag = 1;
	}
	DBG("URC: %s", l);
}

static int at_final(const char *l, int *rc)
{
	if (!strcmp(l, "OK")) {
		*rc = 0;
		return 1;
	}
	if (!strncmp(l, "CONNECT", 7)) {
		*rc = 0;
		return 1;
	}
	if (!strcmp(l, "ERROR") || !strncmp(l, "+CME ERROR", 10) ||
		!strncmp(l, "+CMS ERROR", 10) || !strcmp(l, "NO CARRIER") ||
		!strcmp(l, "ABORTED") || !strcmp(l, "BUSY")) {
		*rc = -1;
		return 1;
	}
	return 0;
}

/* блокирующий вызов: только управляющий порт / отладка */
static int at_exec(int fd, const char *cmd, int tmo_ms, char *resp, size_t rn)
{
	if (fd < 0) {
		return -3;
	}
	if (resp && rn) {
		resp[0] = 0;
	}
	char ob[600];
	int on = snprintf(ob, sizeof ob, "%s\r", cmd);
	if (write(fd, ob, on) != on) {
		return -3;
	}
	char acc[AT_RESP];
	size_t al = 0;
	acc[0] = 0;
	char line[2048];
	size_t ll = 0;
	int64_t end = now_ms() + tmo_ms;
	int rc = -2;
	DBG("AT> %.120s", cmd);
	for (;;) {
		int left = (int)(end - now_ms());
		if (left <= 0) {
			break;
		}
		struct pollfd p = {fd, POLLIN, 0};
		int pr = poll(&p, 1, left);
		if (pr < 0) {
			if (errno == EINTR) {
				continue;
			}
			rc = -3;
			break;
		}
		if (!pr) {
			break;
		}
		char rb[1024];
		int r = read(fd, rb, sizeof rb);
		if (r < 0) {
			if (errno == EAGAIN || errno == EINTR) {
				continue;
			}
			rc = -3;
			break;
		}
		if (!r) {
			continue;
		}
		for (int i = 0; i < r; i++) {
			char c = rb[i];
			if (c == '\r' || c == '\n') {
				if (!ll) {
					continue;
				}
				line[ll] = 0;
				ll = 0;
				if (!strcmp(line, cmd)) {
					continue;
				}
				if (al + strlen(line) + 2 < sizeof acc) {
					al += (size_t)snprintf(acc + al, sizeof acc - al, "%s\n",
										   line);
				}
				urc_handle(line);
				int frc;
				if (at_final(line, &frc)) {
					rc = frc;
					goto done;
				}
			} else if (ll < sizeof line - 1) {
				line[ll++] = c;
			}
		}
	}
done:
	if (resp && rn) {
		str_copy(resp, rn, acc, "at resp");
	}
	DBG("AT< rc=%d %.200s", rc, acc[0] ? acc : "(empty)");
	return rc;
}

static void at_drain(int fd)
{
	char rb[1024];
	int r;
	while ((r = read(fd, rb, sizeof rb - 1)) > 0) {
		rb[r] = 0;
		char *s = rb, *e;
		while ((e = strpbrk(s, "\r\n"))) {
			*e = 0;
			if (*s) {
				urc_handle(s);
			}
			s = e + 1;
		}
	}
}

static void ports_close(void)
{
	if (at_fd >= 0) {
		close(at_fd);
	}
	if (aux_fd >= 0) {
		close(aux_fd);
	}
	at_fd = aux_fd = -1;
	at_name[0] = aux_name[0] = 0;
}

static int ports_probe(void)
{
	ports_close();
	char resp[512];
	for (int i = 0; i < usb.n_tty; i++) {
		const char *nm = usb.tty[i].name;
		int f_at = cfg.at_port[0] && !strcmp(nm, cfg.at_port);
		int f_aux = cfg.aux_port[0] && !strcmp(nm, cfg.aux_port);
		if ((cfg.at_port[0] || cfg.aux_port[0]) && !f_at && !f_aux) {
			continue;
		}
		int fd = tty_open(nm);
		if (fd < 0) {
			continue;
		}
		if (at_exec(fd, "AT", 800, resp, sizeof resp) != 0) {
			DBG("port %s: no AT answer", nm);
			close(fd);
			continue;
		}
		if (f_aux && !f_at) {
			aux_fd = fd;
			str_copy(aux_name, sizeof aux_name, nm, "aux");
			continue;
		}
		if (at_fd < 0) {
			at_fd = fd;
			str_copy(at_name, sizeof at_name, nm, "at");
		} else if (aux_fd < 0) {
			aux_fd = fd;
			str_copy(aux_name, sizeof aux_name, nm, "aux");
		} else {
			close(fd);
		}
	}
	if (at_fd >= 0) {
		INFO("AT ports: control=%s service=%s", at_name,
			 aux_fd >= 0 ? aux_name : "(shared)");
	}
	return at_fd >= 0 ? 0 : -1;
}

/* --------- асинхронная очередь (сервисный порт: статусы, SMS, LuCI) ---------
 */
typedef struct atq_job {
	struct atq_job *next;
	char cmd[600];
	char payload[SMS_PAY_SZ];
	int timeout_ms, phase; /* 1 = ждём '>', 2 = ждём финал */
	int64_t deadline;
	char resp[AT_RESP];
	size_t rl;
	char line[2048];
	size_t ll;
	void (*cb)(struct atq_job *, int, const char *);
	void *priv;
} atq_job;

static atq_job *atq_head, *atq_tail, *atq_act;

static int atq_submit(const char *cmd, const char *payload, int tmo,
					  void (*cb)(atq_job *, int, const char *), void *priv)
{
	atq_job *j = calloc(1, sizeof *j);
	if (!j) {
		return -1;
	}
	str_copy(j->cmd, sizeof j->cmd, cmd, "atq cmd");
	if (payload) {
		str_copy(j->payload, sizeof j->payload, payload, "atq payload");
	}
	j->timeout_ms = tmo;
	j->cb = cb;
	j->priv = priv;
	if (atq_tail) {
		atq_tail->next = j;
	} else {
		atq_head = j;
	}
	atq_tail = j;
	return 0;
}

static void atq_finish(atq_job *j, int rc)
{
	atq_act = NULL;
	if (j->cb) {
		j->cb(j, rc, j->resp);
	}
	free(j);
}

static void atq_flush(int rc)
{
	while (atq_head) {
		atq_job *j = atq_head;
		atq_head = j->next;
		if (!atq_head) {
			atq_tail = NULL;
		}
		if (j->cb) {
			j->cb(j, rc, "");
		}
		free(j);
	}
	if (atq_act) {
		atq_job *j = atq_act;
		atq_act = NULL;
		if (j->cb) {
			j->cb(j, rc, "");
		}
		free(j);
	}
}

static void atq_poll(int fd)
{
	int64_t t = now_ms();
	if (!atq_act) {
		if (fd < 0 || !atq_head) {
			return;
		}
		atq_act = atq_head;
		atq_head = atq_head->next;
		if (!atq_head) {
			atq_tail = NULL;
		}
		atq_act->phase = atq_act->payload[0] ? 1 : 2;
		atq_act->deadline =
			t + (atq_act->payload[0] ? 20000 : atq_act->timeout_ms);
		char ob[700];
		int n = snprintf(ob, sizeof ob, "%s\r", atq_act->cmd);
		DBG("ATQ> %.120s", atq_act->cmd);
		if (write(fd, ob, n) != n) {
			atq_finish(atq_act, -EIO);
			return;
		}
	}
	atq_job *j = atq_act;
	if (t > j->deadline) {
		WARN("ATQ timeout: %.80s", j->cmd);
		atq_finish(j, -ETIMEDOUT);
		return;
	}
	char rb[1024];
	int r;
	while ((r = read(fd, rb, sizeof rb)) > 0) {
		for (int i = 0; i < r; i++) {
			char c = rb[i];
			if (j->phase == 1 && c == '>') {
				int n = (int)strlen(j->payload);
				if (write(fd, j->payload, n) != n) {
					atq_finish(j, -EIO);
					return;
				}
				j->phase = 2;
				j->deadline = now_ms() + j->timeout_ms;
				j->ll = 0;
				continue;
			}
			if (c == '\r' || c == '\n') {
				if (!j->ll) {
					continue;
				}
				j->line[j->ll] = 0;
				j->ll = 0;
				if (strcmp(j->line, j->cmd)) {
					if (j->rl + strlen(j->line) + 2 < sizeof j->resp) {
						j->rl += (size_t)snprintf(j->resp + j->rl,
												  sizeof j->resp - j->rl,
												  "%s\n", j->line);
					}
				}
				urc_handle(j->line);
				int rc;
				if (at_final(j->line, &rc)) {
					atq_finish(j, rc);
					return;
				}
			} else if (j->ll < sizeof j->line - 1) {
				j->line[j->ll++] = c;
			}
		}
	}
}

/* ============================ драйверы ============================ */
typedef struct {
	char cmd[MAX_SEQ][SEQ_LEN];
	int crit[MAX_SEQ];
	int n;
} script_t;

static void sc_reset(script_t *s)
{
	s->n = 0;
}

static void sc_add(script_t *s, int crit, const char *fmt, ...)
{
	if (s->n >= MAX_SEQ) {
		return;
	}
	va_list ap;
	va_start(ap, fmt);
	int k = vsnprintf(s->cmd[s->n], SEQ_LEN, fmt, ap);
	va_end(ap);
	if (k >= SEQ_LEN) {
		WARN("AT cmd truncated: %s", s->cmd[s->n]);
	}
	s->crit[s->n] = crit;
	s->n++;
}

enum { SIG_NONE = 0, SIG_CPSI_A76, SIG_CPSI_SIM76, SIG_CESQ };

/* --- generic 3GPP --- */
static void g3_init(script_t *s, const sim_t *c)
{
	sc_add(s, 0, "ATE0");
	sc_add(s, 0, "AT+CMEE=2");
	sc_add(s, 0, "AT+CFUN=1");
	sc_add(s, 1, "AT+CGDCONT=%s,\"%s\",\"%s\"", c->cid, c->iptype, c->apn);
	if (c->auth) {
		sc_add(s, 0, "AT+CGAUTH=%s,%d,\"%s\",\"%s\"", c->cid, c->auth, c->pass,
			   c->user);
	}
	if (c->oper[0]) {
		sc_add(s, 0, "AT+COPS=1,2,\"%s\"", c->oper);
	}
	sc_add(s, 0, "AT+CGEREP=1,0");
}

static void g3_dial(script_t *s, const sim_t *c)
{
	sc_add(s, 0, "AT+CGACT=1,%s", c->cid);
}

static void g3_hang(script_t *s, const sim_t *c)
{
	sc_add(s, 0, "AT+CGACT=0,%s", c->cid);
}

static const char *const g3_st[] = {"AT+CSQ",		"AT+CESQ",	 "AT+COPS?",
									"AT+CEREG?",	"AT+CGREG?", "AT+CGACT?",
									"AT+CGPADDR=1", "AT+CGMR",	 "AT+CGMM",
									"AT+CGSN",		"AT+CIMI",	 NULL};

/* --- SIMCom A76XX (ASR1803): A7600/A7602/A7608/A7670/A7678 --- */
static void a76_init(script_t *s, const sim_t *c)
{
	sc_add(s, 0, "ATE0");
	sc_add(s, 0, "AT+CMEE=2");
	sc_add(
		s, 0,
		"AT+DIALMODE=1"); /* 1 = ВЫКЛ автодиал: освобождаем cid под смену APN */
	sc_add(s, 0, "AT+CFUN=1");
	sc_add(s, 1, "AT+CGDCONT=%s,\"%s\",\"%s\"", c->cid, c->iptype, c->apn);
	if (c->auth) { /* мануал 5.2.16: passwd ПЕРЕД user */
		sc_add(s, 0, "AT+CGAUTH=%s,%d,\"%s\",\"%s\"", c->cid, c->auth, c->pass,
			   c->user);
	}
	if (c->rat != RAT_AUTO) {
		static const int map[] = {2, 13, 14, 38};
		sc_add(s, 0, "AT+CNMP=%d", map[c->rat]);
	}
	if (c->oper[0]) {
		sc_add(s, 0, "AT+COPS=1,2,\"%s\"", c->oper);
	}
	sc_add(s, 0, "AT+CGEREP=1,0");
	sc_add(s, 0, "AT+CTZU=1");
	sc_add(s, 0, "AT+AUTOCSQ=0");
}

static void a76_dial(script_t *s, const sim_t *c)
{
	(void)c;
	sc_add(s, 0, "AT+DIALMODE=0");
}

static void a76_hang(script_t *s, const sim_t *c)
{
	(void)c;
	sc_add(s, 0, "AT+DIALMODE=1");
}

static const char *const a76_st[] = {"AT+CSQ",
									 "AT+CPSI?",
									 "AT+CPSITD?",
									 "AT+CNSMOD?",
									 "AT+COPS?",
									 "AT+CEREG?",
									 "AT+CGREG?",
									 "AT+CGATT?",
									 "AT+CGACT?",
									 "AT+CGPADDR=1",
									 "AT+DIALMODE?",
									 "AT+USBNETIP?",
									 "AT$MYCONFIG?",
									 "AT+CBC",
									 "AT+CPMUTEMP",
									 "AT+CNMP?",
									 "AT+CNBP?",
									 "AT+CICCID",
									 "AT+CIMI",
									 "AT+CGMR",
									 "AT+CGMM",
									 "AT+CGSN",
									 "AT+CEER",
									 "AT+CPMS?",
									 NULL};

/* --- SIMCom SIM7600 (Qualcomm) --- */
static void s76_init(script_t *s, const sim_t *c)
{
	sc_add(s, 0, "ATE0");
	sc_add(s, 0, "AT+CMEE=2");
	sc_add(s, 0, "AT+CFUN=1");
	sc_add(s, 1, "AT+CGDCONT=%s,\"%s\",\"%s\"", c->cid, c->iptype, c->apn);
	if (c->auth) {
		sc_add(s, 0, "AT+CGAUTH=%s,%d,\"%s\",\"%s\"", c->cid, c->auth, c->user,
			   c->pass);
	}
	if (c->rat != RAT_AUTO) {
		static const int map[] = {2, 13, 14, 38};
		sc_add(s, 0, "AT+CNMP=%d", map[c->rat]);
	}
	if (c->oper[0]) {
		sc_add(s, 0, "AT+COPS=1,2,\"%s\"", c->oper);
	}
	sc_add(s, 0, "AT+CGEREP=1,0");
}

static void s76_dial(script_t *s, const sim_t *c)
{
	sc_add(s, 0, "AT+CGACT=1,%s", c->cid);
}

static void s76_hang(script_t *s, const sim_t *c)
{
	sc_add(s, 0, "AT+CGACT=0,%s", c->cid);
}

static const char *const s76_st[] = {
	"AT+CSQ",	 "AT+CPSI?",	 "AT+COPS?", "AT+CEREG?",	"AT+CGREG?",
	"AT+CGACT?", "AT+CGPADDR=1", "AT+CBC",	 "AT+CPMUTEMP", "AT+CNMP?",
	"AT+CNBP?",	 "AT+CICCID",	 "AT+CIMI",	 "AT+CGMR",		"AT+CGMM",
	"AT+CGSN",	 "AT+CEER",		 NULL};

/* --- Quectel EC21/EC25/EG25/EP06 --- */
static void qct_init(script_t *s, const sim_t *c)
{
	sc_add(s, 0, "ATE0");
	sc_add(s, 0, "AT+CMEE=2");
	sc_add(s, 0, "AT+CFUN=1");
	sc_add(s, 1, "AT+CGDCONT=%s,\"%s\",\"%s\"", c->cid, c->iptype, c->apn);
	sc_add(s, 0, "AT+QICSGP=%s,1,\"%s\",\"%s\",\"%s\",%d", c->cid, c->apn,
		   c->user, c->pass, c->auth);
	if (c->rat != RAT_AUTO) {
		static const int map[] = {0, 1, 5, 3};
		sc_add(s, 0, "AT+QCFG=\"nwscanmode\",%d,1", map[c->rat]);
	}
	if (c->oper[0]) {
		sc_add(s, 0, "AT+COPS=1,2,\"%s\"", c->oper);
	}
}

static void qct_dial(script_t *s, const sim_t *c)
{
	(void)c;
	sc_add(s, 0, "AT$QCRMCALL=1,1");
}

static void qct_hang(script_t *s, const sim_t *c)
{
	(void)c;
	sc_add(s, 0, "AT$QCRMCALL=0,1");
}

static const char *const qct_st[] = {"AT+CSQ",	   "AT+QENG=\"servingcell\"",
									 "AT+QNWINFO", "AT+COPS?",
									 "AT+CEREG?",  "AT+CGREG?",
									 "AT+CGACT?",  "AT+CGPADDR=1",
									 "AT+QSPN",	   "AT+QCCID",
									 "AT+CIMI",	   "AT+QGMR",
									 "AT+CGMM",	   "AT+CGSN",
									 "AT+QTEMP",   NULL};

typedef struct modem_drv {
	const char *name;
	const char *models;
	int vid;
	void (*init)(script_t *, const sim_t *);
	void (*dial)(script_t *, const sim_t *);
	void (*hang)(script_t *, const sim_t *);
	const char *const *st;
	const char *usb_fix;
	const char *sig_cmd;
	int sig_fmt;
	int sms_concat; /* есть CMGSEX / CCONCINDEX */
} modem_drv_t;

static const modem_drv_t drv_generic = {
	"generic_3gpp", NULL, 0,		 g3_init,  g3_dial, g3_hang,
	g3_st,			NULL, "AT+CESQ", SIG_CESQ, 0};
static const modem_drv_t drv_table[] = {
	{"simcom_a76xx", "A7600|A7602|A7608|A7670|A7678|A7630", 0x1e0e, a76_init,
	 a76_dial, a76_hang, a76_st, "AT$MYCONFIG=\"USBNETMODE\",0,1", "AT+CPSI?",
	 SIG_CPSI_A76, 1},
	{"simcom_sim7600", "SIM7600|SIM7500|SIM7900", 0x1e0e, s76_init, s76_dial,
	 s76_hang, s76_st, "AT+CUSBPIDSWITCH=9011,1,1", "AT+CPSI?", SIG_CPSI_SIM76,
	 0},
	{"quectel_ec2x", "EC21|EC25|EG25|EP06|EG06|QUECTEL", 0x2c7c, qct_init,
	 qct_dial, qct_hang, qct_st, "AT+QCFG=\"usbnet\",3", "AT+CSQ", SIG_NONE, 0},
};

static struct {
	char manu[64], model[64], fw[64], imei[32];
	int vid, pid;
	const modem_drv_t *drv;
} modem = {.drv = &drv_generic};

static void resp_value(const char *resp, const char *pfx, char *out, size_t n)
{
	const char *s = pfx[0] ? strstr(resp, pfx) : NULL;
	s = s ? s + strlen(pfx) : resp;
	while (*s == ' ' || *s == '\r' || *s == '\n') {
		s++;
	}
	size_t o = 0;
	while (*s && *s != '\r' && *s != '\n' && o + 1 < n) {
		out[o++] = *s++;
	}
	out[o] = 0;
	while (o && out[o - 1] == ' ') {
		out[--o] = 0;
	}
}

static int match_list(const char *list, const char *s)
{
	if (!list || !s[0]) {
		return 0;
	}
	char buf[256];
	str_copy(buf, sizeof buf, list, "models");
	char *sv = NULL;
	for (char *p = strtok_r(buf, "|", &sv); p; p = strtok_r(NULL, "|", &sv)) {
		if (strcasestr(s, p)) {
			return 1;
		}
	}
	return 0;
}

static const modem_drv_t *drv_detect(void)
{
	size_t n = sizeof drv_table / sizeof drv_table[0];
	if (cfg.modem[0] && strcmp(cfg.modem, "auto")) {
		for (size_t i = 0; i < n; i++) {
			if (!strcmp(drv_table[i].name, cfg.modem)) {
				return &drv_table[i];
			}
		}
		if (!strcmp(cfg.modem, drv_generic.name)) {
			return &drv_generic;
		}
		WARN("unknown driver '%s', autodetect", cfg.modem);
	}
	for (size_t i = 0; i < n; i++) {
		if (match_list(drv_table[i].models, modem.model) ||
			match_list(drv_table[i].models, modem.manu)) {
			return &drv_table[i];
		}
	}
	for (size_t i = 0; i < n; i++) {
		if (drv_table[i].vid && drv_table[i].vid == modem.vid) {
			return &drv_table[i];
		}
	}
	return &drv_generic;
}

static void modem_identify(void)
{
	char r[512];
	modem.vid = (int)strtol(usb.vid, NULL, 16);
	modem.pid = (int)strtol(usb.pid, NULL, 16);
	at_exec(at_fd, "ATE0", 2000, r, sizeof r);
	if (at_exec(at_fd, "AT+CGMI", 3000, r, sizeof r) == 0) {
		resp_value(r, "", modem.manu, sizeof modem.manu);
	}
	if (at_exec(at_fd, "AT+CGMM", 3000, r, sizeof r) == 0) {
		resp_value(r, "", modem.model, sizeof modem.model);
	}
	if (at_exec(at_fd, "AT+CGMR", 3000, r, sizeof r) == 0) {
		resp_value(r, "+CGMR:", modem.fw, sizeof modem.fw);
	}
	if (at_exec(at_fd, "AT+CGSN", 3000, r, sizeof r) == 0) {
		resp_value(r, "", modem.imei, sizeof modem.imei);
	}
	modem.drv = drv_detect();
	INFO("modem: '%s' / '%s' fw=%s usb=%04x:%04x -> driver '%s'", modem.manu,
		 modem.model, modem.fw, modem.vid, modem.pid, modem.drv->name);
}

/* ============================ netlink / net ============================ */
static int nl_ev = -1;
static uint32_t nl_seq;

static int nl_req(struct nlmsghdr *n)
{
	int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
	if (fd < 0) {
		return -1;
	}
	n->nlmsg_flags |= NLM_F_REQUEST | NLM_F_ACK;
	n->nlmsg_seq = ++nl_seq;
	struct sockaddr_nl sa = {.nl_family = AF_NETLINK};
	if (sendto(fd, n, n->nlmsg_len, 0, (void *)&sa, sizeof sa) < 0) {
		close(fd);
		return -1;
	}
	char buf[2048];
	int ret = -1;
	for (int i = 0; i < 32; i++) {
		int r = recv(fd, buf, sizeof buf, 0);
		if (r <= 0) {
			break;
		}
		struct nlmsghdr *h = (void *)buf;
		for (; NLMSG_OK(h, (unsigned)r); h = NLMSG_NEXT(h, r)) {
			if (h->nlmsg_seq != nl_seq) {
				continue;
			}
			if (h->nlmsg_type == NLMSG_ERROR) {
				struct nlmsgerr *e = NLMSG_DATA(h);
				if (e->error) {
					errno = -e->error;
					ret = -1;
				} else {
					ret = 0;
				}
				goto out;
			}
		}
	}
out:
	close(fd);
	return ret;
}

static int if_flags(const char *name, int up)
{
	unsigned idx = if_nametoindex(name);
	if (!idx) {
		return -1;
	}

	struct {
		struct nlmsghdr n;
		struct ifinfomsg i;
	} r;

	memset(&r, 0, sizeof r);
	r.n.nlmsg_len = NLMSG_LENGTH(sizeof r.i);
	r.n.nlmsg_type = RTM_NEWLINK;
	r.i.ifi_family = AF_UNSPEC;
	r.i.ifi_index = (int)idx;
	r.i.ifi_change = IFF_UP;
	r.i.ifi_flags = up ? IFF_UP : 0;
	return nl_req(&r.n);
}

static int if_rename(const char *old, const char *nw)
{
	if (!strcmp(old, nw)) {
		return 0;
	}
	if (if_nametoindex(nw)) {
		WARN("ifname %s already exists", nw);
		return -1;
	}
	unsigned idx = if_nametoindex(old);
	if (!idx) {
		return -1;
	}
	if_flags(old, 0);

	struct {
		struct nlmsghdr n;
		struct ifinfomsg i;
		char b[256];
	} r;

	memset(&r, 0, sizeof r);
	r.n.nlmsg_len = NLMSG_LENGTH(sizeof r.i);
	r.n.nlmsg_type = RTM_NEWLINK;
	r.i.ifi_family = AF_UNSPEC;
	r.i.ifi_index = (int)idx;
	struct rtattr *a = (void *)((char *)&r + NLMSG_ALIGN(r.n.nlmsg_len));
	a->rta_type = IFLA_IFNAME;
	a->rta_len = (unsigned short)RTA_LENGTH(strlen(nw) + 1);
	memcpy(RTA_DATA(a), nw, strlen(nw) + 1);
	r.n.nlmsg_len = NLMSG_ALIGN(r.n.nlmsg_len) + RTA_ALIGN(a->rta_len);
	int rc = nl_req(&r.n);
	if (rc == 0) {
		INFO("netif %s -> %s", old, nw);
	} else {
		WARN("rename %s->%s: %s", old, nw, strerror(errno));
	}
	return rc;
}

static int if_ipv4(const char *name, char *ip, size_t n)
{
	struct ifaddrs *ia, *p;
	if (getifaddrs(&ia) < 0) {
		return -1;
	}
	int found = 0;
	for (p = ia; p; p = p->ifa_next) {
		if (!p->ifa_addr || p->ifa_addr->sa_family != AF_INET ||
			strcmp(p->ifa_name, name)) {
			continue;
		}
		if (ip) {
			inet_ntop(AF_INET, &((struct sockaddr_in *)p->ifa_addr)->sin_addr,
					  ip, n);
		}
		found = 1;
		break;
	}
	freeifaddrs(ia);
	return found;
}

static int if_carrier(const char *name)
{
	char p[160], b[16];
	snprintf(p, sizeof p, "/sys/class/net/%s/carrier", name);
	if (rdfile(p, b, sizeof b) < 0) {
		return -1;
	}
	return atoi(b);
}

static unsigned long long if_stat(const char *name, const char *what)
{
	char p[192], b[32];
	snprintf(p, sizeof p, "/sys/class/net/%s/statistics/%s", name, what);
	if (rdfile(p, b, sizeof b) < 0) {
		return 0;
	}
	return strtoull(b, NULL, 10);
}

static void nl_ev_init(void)
{
	nl_ev = socket(AF_NETLINK, SOCK_RAW | SOCK_NONBLOCK | SOCK_CLOEXEC,
				   NETLINK_ROUTE);
	if (nl_ev < 0) {
		return;
	}
	struct sockaddr_nl sa = {.nl_family = AF_NETLINK,
							 .nl_groups = RTMGRP_LINK | RTMGRP_IPV4_IFADDR};
	if (bind(nl_ev, (void *)&sa, sizeof sa) < 0) {
		close(nl_ev);
		nl_ev = -1;
	}
}

static pid_t dhcp_pid;

static void net_down(void)
{
	if (dhcp_pid > 0) {
		kill(dhcp_pid, SIGTERM);
		msleep(150);
		kill(dhcp_pid, SIGKILL);
		dhcp_pid = 0;
	}
	if (!strcmp(cfg.netmode, "netifd") && cfg.netifd_iface[0]) {
		char ifc[96];
		snprintf(ifc, sizeof ifc, "network.interface.%s", cfg.netifd_iface);
		char *av[] = {"ubus", "call", ifc, "down", NULL};
		run_wait(av);
	}
	if (rt.ifname[0]) {
		if_flags(rt.ifname, 0);
	}
	rt.ip[0] = 0;
}

static void net_prepare(void)
{
	str_copy(rt.ifname, sizeof rt.ifname, usb.netif, "ifname");
	if (!usb.netif[0]) {
		WARN("no RNDIS netdev");
		return;
	}
	if (cfg.netif[0] && strcmp(usb.netif, cfg.netif)) {
		if (if_rename(usb.netif, cfg.netif) == 0) {
			str_copy(rt.ifname, sizeof rt.ifname, cfg.netif, "ifname");
		}
	}
	if_flags(rt.ifname, 1);
}

static void net_dhcp(void)
{
	if (!rt.ifname[0]) {
		return;
	}
	if_flags(rt.ifname, 1);
	if (!strcmp(cfg.netmode, "netifd")) {
		char key[160], ifc[96];
		snprintf(key, sizeof key, "network.%s.metric=%d", cfg.netifd_iface,
				 cur()->metric);
		char *a1[] = {"uci", "set", key, NULL};
		run_wait(a1);
		char *a2[] = {"uci", "commit", "network", NULL};
		run_wait(a2);
		snprintf(ifc, sizeof ifc, "network.interface.%s", cfg.netifd_iface);
		char *a3[] = {"ubus", "call", ifc, "up", NULL};
		INFO("netifd: ifup %s metric %d", cfg.netifd_iface, cur()->metric);
		int rc = run_wait(a3);
		if (rc != 0) {
			ERR("netifd ifup failed rc=%d — проверьте 'uci show network.%s'",
				rc, cfg.netifd_iface);
		}
	} else if (!strcmp(cfg.netmode, "udhcpc")) {
		char pidf[128], env[64];
		snprintf(pidf, sizeof pidf, "/var/run/udhcpc-%s.pid", rt.ifname);
		snprintf(env, sizeof env, "MODEMD_METRIC=%d", cur()->metric);
		char *av[] = {"udhcpc",
					  "-i",
					  rt.ifname,
					  "-f",
					  "-R",
					  "-t",
					  "6",
					  "-T",
					  "2",
					  "-A",
					  "10",
					  "-s",
					  cfg.dhcp_script,
					  "-p",
					  pidf,
					  NULL};
		dhcp_pid = spawn(av, env);
		INFO("udhcpc pid %d on %s", (int)dhcp_pid, rt.ifname);
	} else {
		INFO("manual net mode: link %s up only", rt.ifname);
	}
}

static void log_netdiag(void)
{
	char os[32] = "?", ip[64] = "", p[192], r[512];
	snprintf(p, sizeof p, "/sys/class/net/%s/operstate", rt.ifname);
	rdfile(p, os, sizeof os);
	if_ipv4(rt.ifname, ip, sizeof ip);
	WARN("netdiag: if=%s carrier=%d operstate=%s ip=%s", rt.ifname,
		 if_carrier(rt.ifname), os, ip[0] ? ip : "-");
	if (at_fd < 0) {
		return;
	}
	const char *q[] = {"AT+DIALMODE?", "AT+CGACT?", "AT+CGATT?",
					   "AT+CGPADDR=1", "AT+CEER",	NULL};
	for (int i = 0; q[i]; i++) {
		if (at_exec(at_fd, q[i], 3000, r, sizeof r) == 0) {
			INFO("%s -> %s", q[i], r);
		}
	}
}

/* ============================ пробы (mon) ============================ */
static struct {
	int fd;
	uint16_t id, seq;
	int active, n_ok_i, n_ok_t;
	int64_t started, deadline;

	struct {
		char host[96];
		struct sockaddr_in sa;
		int64_t sent;
		int pending, rtt;
	} ic[MAX_TGT];

	struct {
		char host[96];
		int port, fd, phase, rtt, ok;
		int64_t sent;
		struct sockaddr_in sa;
		char rx[256];
		int rxl;
	} tc[MAX_TGT];

	int64_t cycles, ok_cycles;
	int last_ok, last_rtt_i, last_rtt_t;
} pr;

typedef struct {
	char host[96];
	struct in_addr a;
	int64_t at;
} dnsc_t;

static dnsc_t dnsc[16];

static int resolve_host(const char *host, struct in_addr *out)
{
	int64_t t = now_ms();
	for (int i = 0; i < 16; i++) {
		if (dnsc[i].host[0] && !strcmp(dnsc[i].host, host) &&
			t - dnsc[i].at < 300000) {
			*out = dnsc[i].a;
			return 0;
		}
	}
	if (!inet_pton(AF_INET, host, out)) {
		struct addrinfo hint = {.ai_family = AF_INET,
								.ai_socktype = SOCK_STREAM},
						*res = NULL;
		if (getaddrinfo(host, NULL, &hint, &res) != 0 || !res) {
			WARN("resolve %s failed", host);
			return -1;
		}
		*out = ((struct sockaddr_in *)res->ai_addr)->sin_addr;
		freeaddrinfo(res);
	}
	int slot = 0;
	for (int i = 0; i < 16; i++) {
		if (!dnsc[i].host[0]) {
			slot = i;
			break;
		}
	}
	str_copy(dnsc[slot].host, sizeof dnsc[slot].host, host, "dns");
	dnsc[slot].a = *out;
	dnsc[slot].at = t;
	return 0;
}

static uint16_t csum(const void *data, int len)
{
	const uint16_t *p = data;
	uint32_t s = 0;
	while (len > 1) {
		s += *p++;
		len -= 2;
	}
	if (len) {
		s += *(const uint8_t *)p;
	}
	while (s >> 16) {
		s = (s & 0xffff) + (s >> 16);
	}
	return (uint16_t)~s;
}

static void probe_init(void)
{
	pr.fd =
		socket(AF_INET, SOCK_RAW | SOCK_NONBLOCK | SOCK_CLOEXEC, IPPROTO_ICMP);
	if (pr.fd < 0) {
		ERR("ICMP socket: %s", strerror(errno));
	}
	pr.id = (uint16_t)(getpid() & 0xffff);
	for (int i = 0; i < MAX_TGT; i++) {
		pr.tc[i].fd = -1;
	}
}

static void probe_close_tcp(void)
{
	for (int i = 0; i < MAX_TGT; i++) {
		if (pr.tc[i].fd >= 0) {
			close(pr.tc[i].fd);
		}
		pr.tc[i].fd = -1;
		pr.tc[i].phase = 0;
	}
}

static void probe_start(const char *ifname, mon_t *m)
{
	memset(&pr.ic, 0, sizeof pr.ic);
	for (int i = 0; i < MAX_TGT; i++) {
		pr.tc[i].fd = -1;
		pr.tc[i].phase = 0;
		pr.tc[i].ok = 0;
		pr.tc[i].rxl = 0;
	}
	pr.n_ok_i = pr.n_ok_t = 0;
	pr.seq++;
	pr.started = now_ms();
	int maxw = m->icmp_timeout;
	if (pr.fd >= 0) {
		setsockopt(pr.fd, SOL_SOCKET, SO_BINDTODEVICE, ifname,
				   strlen(ifname) + 1);
		for (int i = 0; i < m->n_icmp; i++) {
			icmp_t *t = &m->icmp[i];
			str_copy(pr.ic[i].host, sizeof pr.ic[i].host, t->host, "icmp host");
			struct in_addr a;
			if (resolve_host(t->host, &a) < 0) {
				continue;
			}
			pr.ic[i].sa.sin_family = AF_INET;
			pr.ic[i].sa.sin_addr = a;

			struct {
				struct icmphdr h;
				char pad[32];
			} pkt;

			memset(&pkt, 0, sizeof pkt);
			pkt.h.type = ICMP_ECHO;
			pkt.h.un.echo.id = htons(pr.id);
			pkt.h.un.echo.sequence = htons((uint16_t)((pr.seq << 4) | i));
			memset(pkt.pad, 0xa5, sizeof pkt.pad);
			pkt.h.checksum = csum(&pkt, sizeof pkt);
			pr.ic[i].sent = now_ms();
			pr.ic[i].pending = 1;
			if (sendto(pr.fd, &pkt, sizeof pkt, 0, (void *)&pr.ic[i].sa,
					   sizeof pr.ic[i].sa) < 0) {
				DBG("icmp send %s: %s", t->host, strerror(errno));
			}
			if (t->timeout > maxw) {
				maxw = t->timeout;
			}
		}
	}
	for (int i = 0; i < m->n_tcp; i++) {
		tcp_t *t = &m->tcp[i];
		str_copy(pr.tc[i].host, sizeof pr.tc[i].host, t->host, "tcp host");
		pr.tc[i].port = t->port;
		struct in_addr a;
		if (resolve_host(t->host, &a) < 0) {
			continue;
		}
		pr.tc[i].sa.sin_family = AF_INET;
		pr.tc[i].sa.sin_port = htons((uint16_t)t->port);
		pr.tc[i].sa.sin_addr = a;
		int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
		if (fd < 0) {
			continue;
		}
		setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, ifname, strlen(ifname) + 1);
		pr.tc[i].fd = fd;
		pr.tc[i].sent = now_ms();
		pr.tc[i].phase = 1;
		if (connect(fd, (void *)&pr.tc[i].sa, sizeof pr.tc[i].sa) < 0 &&
			errno != EINPROGRESS) {
			close(fd);
			pr.tc[i].fd = -1;
			pr.tc[i].phase = 0;
		}
		if (t->timeout > maxw) {
			maxw = t->timeout;
		}
	}
	pr.deadline = pr.started + maxw + 100;
	pr.active = 1;
}

static void icmp_recv(void)
{
	unsigned char buf[512];
	int n = recv(pr.fd, buf, sizeof buf, 0);
	if (n <= 0) {
		return;
	}
	struct iphdr *ip = (void *)buf;
	int hl = ip->ihl * 4;
	if (n < hl + (int)sizeof(struct icmphdr)) {
		return;
	}
	struct icmphdr *h = (void *)(buf + hl);
	if (h->type != ICMP_ECHOREPLY || ntohs(h->un.echo.id) != pr.id) {
		return;
	}
	int idx = ntohs(h->un.echo.sequence) & 0xf;
	if (idx < MAX_TGT && pr.ic[idx].pending) {
		pr.ic[idx].pending = 0;
		pr.ic[idx].rtt = (int)(now_ms() - pr.ic[idx].sent);
		pr.n_ok_i++;
		pr.last_rtt_i = pr.ic[idx].rtt;
		DBG("icmp %s ok %d ms", pr.ic[idx].host, pr.ic[idx].rtt);
	}
}

static void tcp_progress(int i, short rev, mon_t *m)
{
	if (pr.tc[i].fd < 0 || pr.tc[i].ok) {
		return;
	}
	tcp_t *t = &m->tcp[i];
	if (pr.tc[i].phase == 1 && (rev & (POLLOUT | POLLERR | POLLHUP))) {
		int err = 0;
		socklen_t l = sizeof err;
		getsockopt(pr.tc[i].fd, SOL_SOCKET, SO_ERROR, &err, &l);
		if (err) {
			close(pr.tc[i].fd);
			pr.tc[i].fd = -1;
			pr.tc[i].phase = 0;
			return;
		}
		pr.tc[i].rtt = (int)(now_ms() - pr.tc[i].sent);
		if (t->send[0]) {
			if (write(pr.tc[i].fd, t->send, strlen(t->send)) < 0) {
				close(pr.tc[i].fd);
				pr.tc[i].fd = -1;
				pr.tc[i].phase = 0;
				return;
			}
			pr.tc[i].phase = 2;
		} else {
			pr.tc[i].ok = 1;
			pr.n_ok_t++;
			pr.last_rtt_t = pr.tc[i].rtt;
			close(pr.tc[i].fd);
			pr.tc[i].fd = -1;
			pr.tc[i].phase = 0;
		}
	} else if (pr.tc[i].phase == 2 && (rev & (POLLIN | POLLERR | POLLHUP))) {
		int r = read(pr.tc[i].fd, pr.tc[i].rx + pr.tc[i].rxl,
					 sizeof pr.tc[i].rx - 1 - pr.tc[i].rxl);
		if (r > 0) {
			pr.tc[i].rxl += r;
			pr.tc[i].rx[pr.tc[i].rxl] = 0;
			if (!t->expect[0] || strstr(pr.tc[i].rx, t->expect)) {
				pr.tc[i].ok = 1;
				pr.n_ok_t++;
				pr.last_rtt_t = pr.tc[i].rtt;
				close(pr.tc[i].fd);
				pr.tc[i].fd = -1;
				pr.tc[i].phase = 0;
			}
		} else if (r == 0 || (r < 0 && errno != EAGAIN)) {
			close(pr.tc[i].fd);
			pr.tc[i].fd = -1;
			pr.tc[i].phase = 0;
		}
	}
}

static int probe_eval(mon_t *m)
{
	int ok = pr.n_ok_i + pr.n_ok_t, tot = m->n_icmp + m->n_tcp;
	switch (m->require) {
	case REQ_ALL:
		return tot > 0 && ok == tot;
	case REQ_ICMP:
		return pr.n_ok_i > 0;
	case REQ_TCP:
		return pr.n_ok_t > 0;
	default:
		return ok > 0;
	}
}

/* ============================== SMS ============================== */
/* UTF-8 <-> UTF-16BE hex (UCS2), с суррогатными парами */
static int utf8_to_hex(const char *s, char *hex, size_t hn)
{
	size_t o = 0;
	int units = 0;
	while (*s) {
		unsigned c, b = (unsigned char)*s++;
		int n;
		if (b < 0x80) {
			c = b;
			n = 0;
		} else if ((b & 0xE0) == 0xC0) {
			c = b & 0x1F;
			n = 1;
		} else if ((b & 0xF0) == 0xE0) {
			c = b & 0x0F;
			n = 2;
		} else if ((b & 0xF8) == 0xF0) {
			c = b & 0x07;
			n = 3;
		} else {
			return -1;
		}
		for (int i = 0; i < n; i++) {
			if ((s[i] & 0xC0) != 0x80) {
				return -1;
			}
			c = (c << 6) | (s[i] & 0x3F);
		}
		s += n;
		if (c > 0xFFFF) {
			c -= 0x10000;
			if (o + 8 >= hn) {
				return -1;
			}
			o += (size_t)snprintf(hex + o, hn - o, "%04X%04X",
								  0xD800 + (c >> 10), 0xDC00 + (c & 0x3FF));
			units += 2;
		} else {
			if (o + 4 >= hn) {
				return -1;
			}
			o += (size_t)snprintf(hex + o, hn - o, "%04X", c);
			units++;
		}
	}
	hex[o] = 0;
	return units;
}

static int hex_to_utf8(const char *hex, char *out, size_t on)
{
	size_t o = 0, L = strlen(hex);
	if (L % 4) {
		str_copy(out, on, hex, "non-ucs2");
		return -1;
	}
	for (size_t i = 0; i + 4 <= L; i += 4) {
		unsigned u, v;
		if (sscanf(hex + i, "%4x", &u) != 1) {
			return -1;
		}
		if (u >= 0xD800 && u <= 0xDBFF && i + 8 <= L &&
			sscanf(hex + i + 4, "%4x", &v) == 1 && v >= 0xDC00 && v <= 0xDFFF) {
			u = 0x10000 + ((u - 0xD800) << 10) + (v - 0xDC00);
			i += 4;
		}
		if (u < 0x80) {
			if (o + 1 >= on) {
				break;
			}
			out[o++] = (char)u;
		} else if (u < 0x800) {
			if (o + 2 >= on) {
				break;
			}
			out[o++] = (char)(0xC0 | (u >> 6));
			out[o++] = (char)(0x80 | (u & 0x3F));
		} else if (u < 0x10000) {
			if (o + 3 >= on) {
				break;
			}
			out[o++] = (char)(0xE0 | (u >> 12));
			out[o++] = (char)(0x80 | ((u >> 6) & 0x3F));
			out[o++] = (char)(0x80 | (u & 0x3F));
		} else {
			if (o + 4 >= on) {
				break;
			}
			out[o++] = (char)(0xF0 | (u >> 18));
			out[o++] = (char)(0x80 | ((u >> 12) & 0x3F));
			out[o++] = (char)(0x80 | ((u >> 6) & 0x3F));
			out[o++] = (char)(0x80 | (u & 0x3F));
		}
	}
	out[o] = 0;
	return 0;
}

static void sms_ts_decode(const char *hex, char *out, size_t on)
{
	char raw[64] = "";
	if (is_hexstr(hex)) {
		hex_to_utf8(hex, raw, sizeof raw);
	} else {
		str_copy(raw, sizeof raw, hex, "scts");
	}
	/* "25/12/02,14:33:21+12" -> "2025-12-02 14:33:21" */
	int yy, mo, dd, hh, mi, ss;
	if (sscanf(raw, "%d/%d/%d,%d:%d:%d", &yy, &mo, &dd, &hh, &mi, &ss) == 6) {
		snprintf(out, on, "20%02d-%02d-%02d %02d:%02d:%02d", yy, mo, dd, hh, mi,
				 ss);
	} else {
		str_copy(out, on, raw, "scts");
	}
}

typedef struct {
	int id, used, dir, read, parts, midx;
	char peer[40], text[SMS_TEXT], ts[32], sim[32];
	int64_t at;
} sms_msg_t;

static sms_msg_t sms_db[SMS_MAX];
static int sms_next_id = 1;

typedef struct {
	int id, used, state; /* 0 queued 1 sending 2 sent 3 failed */
	char to[40], text[SMS_TEXT], err[80], sim[32];
	int parts, done, mr;
	int64_t ts;
} sms_job_t;

static sms_job_t sms_jobs[SMS_JOBS];
static int sms_job_next = 1;

static int sms_ready, sms_init_i, sms_sync_busy, sms_del[SMS_DEL], sms_del_n,
	sms_del_i;
static int sms_mr = 1;
static char sms_init_list[8][96];
static int sms_init_n;

static void sms_spool_save(void);
static void sms_handler_run(sms_msg_t *m);

static sms_msg_t *sms_alloc(void)
{
	for (int i = 0; i < SMS_MAX; i++) {
		if (!sms_db[i].used) {
			return &sms_db[i];
		}
	}
	/* вытесняем самое старое прочитанное */
	int oldest = -1;
	for (int i = 0; i < SMS_MAX; i++) {
		if (sms_db[i].read &&
			(oldest < 0 || sms_db[i].at < sms_db[oldest].at)) {
			oldest = i;
		}
	}
	if (oldest < 0) {
		oldest = 0;
	}
	memset(&sms_db[oldest], 0, sizeof sms_db[0]);
	return &sms_db[oldest];
}

static void sms_store(int dir, const char *peer, const char *text,
					  const char *ts, int parts)
{
	sms_msg_t *m = sms_alloc();
	memset(m, 0, sizeof *m);
	m->used = 1;
	m->id = sms_next_id++;
	m->dir = dir;
	m->read = (dir == 1);
	m->parts = parts;
	m->at = now_ms();
	str_copy(m->peer, sizeof m->peer, peer, "peer");
	str_copy(m->text, sizeof m->text, text, "text");
	str_copy(m->ts, sizeof m->ts, ts, "ts");
	str_copy(m->sim, sizeof m->sim, cur()->id, "sim");
	sms_spool_save();
	if (dir == 0) {
		sms_handler_run(m);
	}
}

static void sms_handler_run(sms_msg_t *m)
{
	if (!cfg.sms_handler[0]) {
		return;
	}
	if (cfg.n_allow) {
		int ok = 0;
		for (int i = 0; i < cfg.n_allow; i++) {
			if (!strcmp(cfg.sms_allow[i], m->peer)) {
				ok = 1;
				break;
			}
		}
		if (!ok) {
			INFO("sms handler: sender %s not in allowlist", m->peer);
			return;
		}
	}
	char *b = malloc(8192);
	if (!b) {
		return;
	}
	char e1[128], e2[SMS_TEXT * 2], e3[64];
	jesc(e1, sizeof e1, m->peer);
	jesc(e2, sizeof e2, m->text);
	jesc(e3, sizeof e3, m->ts);
	snprintf(b, 8192,
			 "{\"id\":%d,\"from\":\"%s\",\"text\":\"%s\",\"ts\":\"%s\",\"sim\":"
			 "\"%s\"}\n",
			 m->id, e1, e2, e3, m->sim);
	char *av[] = {cfg.sms_handler, NULL};
	spawn_stdin(av, b);
	free(b);
}

/* --- отправка --- */
static void sms_send_part(sms_job_t *j);

static void sms_send_cb(atq_job *q, int rc, const char *resp)
{
	sms_job_t *j = (sms_job_t *)q->priv;
	if (!j || !j->used) {
		return;
	}
	if (rc != 0) {
		j->state = 3;
		snprintf(j->err, sizeof j->err, "AT rc=%d %.60s", rc, resp);
		WARN("sms job %d failed: %s", j->id, j->err);
		return;
	}
	const char *p = strstr(resp, "+CMGS:");
	if (!p) {
		p = strstr(resp, "+CMGSEX:");
	}
	if (p) {
		j->mr = atoi(strchr(p, ':') + 1);
	}
	j->done++;
	if (j->done >= j->parts) {
		j->state = 2;
		char ts[32];
		time_t t = time(NULL);
		struct tm tm;
		localtime_r(&t, &tm);
		strftime(ts, sizeof ts, "%Y-%m-%d %H:%M:%S", &tm);
		sms_store(1, j->to, j->text, ts, j->parts);
		INFO("sms job %d sent (%d parts, mr=%d)", j->id, j->parts, j->mr);
	} else {
		sms_send_part(j);
	}
}

static void sms_send_part(sms_job_t *j)
{
	char hex[SMS_HEX_SZ], num[256], cmd[600], pay[SMS_PAY_SZ];
	int units = utf8_to_hex(j->text, hex, sizeof hex);
	if (units < 0) {
		j->state = 3;
		str_copy(j->err, sizeof j->err, "utf8 error", "e");
		return;
	}
	utf8_to_hex(j->to, num, sizeof num);
	int toda = (j->to[0] == '+') ? 145 : 129;
	j->state = 1;
	if (j->parts == 1) {
		snprintf(cmd, sizeof cmd, "AT+CMGS=\"%s\",%d", num, toda);
		snprintf(pay, sizeof pay, "%s\x1a", hex);
	} else {
		int per = 67, off = j->done * per * 4;
		int rest = (int)strlen(hex) - off;
		int take = per;
		if (rest <= per * 4) {
			take = rest / 4;
		} else {
			unsigned hi;
			if (sscanf(hex + off + (per - 1) * 4, "%4x", &hi) == 1 &&
				hi >= 0xD800 && hi <= 0xDBFF) {
				take = per - 1;
			}
		}
		if (modem.drv->sms_concat) {
			snprintf(cmd, sizeof cmd, "AT+CMGSEX=\"%s\",%d,%d,%d,%d", num, toda,
					 j->mr ? j->mr : sms_mr, j->done + 1, j->parts);
		} else {
			snprintf(cmd, sizeof cmd, "AT+CMGS=\"%s\",%d", num, toda);
		}
		snprintf(pay, sizeof pay, "%.*s\x1a", take * 4, hex + off);
	}
	atq_submit(cmd, pay, 60000, sms_send_cb, j);
}

static int sms_send(const char *to, const char *text)
{
	if (!cfg.sms_enable) {
		return -1;
	}
	if (!sms_ready) {
		return -2;
	}
	if (!to || !to[0] || !text || !text[0]) {
		return -3;
	}
	sms_job_t *j = NULL;
	for (int i = 0; i < SMS_JOBS; i++) {
		if (!sms_jobs[i].used) {
			j = &sms_jobs[i];
			break;
		}
	}
	if (!j) {
		return -4;
	}
	memset(j, 0, sizeof *j);
	j->used = 1;
	j->id = sms_job_next++;
	j->state = 0;
	j->ts = now_ms();
	str_copy(j->to, sizeof j->to, to, "to");
	str_copy(j->text, sizeof j->text, text, "text");
	str_copy(j->sim, sizeof j->sim, cur()->id, "sim");
	char hex[SMS_HEX_SZ];
	int units = utf8_to_hex(text, hex, sizeof hex);
	if (units < 0) {
		j->used = 0;
		return -3;
	}
	j->parts = (units <= 70) ? 1 : (units + 66) / 67;
	if (j->parts > 15) {
		j->parts = 15;
	}
	j->mr = (sms_mr++ & 0xFF) + 1;
	sms_send_part(j);
	return j->id;
}

/* --- приём: CMGL + CCONCINDEX --- */
static void sms_del_cb(atq_job *q, int rc, const char *resp)
{
	(void)q;
	(void)rc;
	(void)resp;
	sms_del_i++;
	if (sms_del_i < sms_del_n) {
		char c[48];
		snprintf(c, sizeof c, "AT+CMGD=%d", sms_del[sms_del_i]);
		atq_submit(c, NULL, 15000, sms_del_cb, NULL);
	} else {
		sms_del_n = sms_del_i = 0;
		sms_sync_busy = 0;
	}
}

static void sms_start_delete(void)
{
	if (!cfg.sms_delete_after || !sms_del_n) {
		sms_del_n = 0;
		sms_sync_busy = 0;
		return;
	}
	sms_del_i = 0;
	char c[48];
	snprintf(c, sizeof c, "AT+CMGD=%d", sms_del[0]);
	atq_submit(c, NULL, 15000, sms_del_cb, NULL);
}

static void sms_conc_cb(atq_job *q, int rc, const char *resp)
{
	(void)q;
	if (rc == 0 && resp[0]) {
		char tmp[AT_RESP];
		str_copy(tmp, sizeof tmp, resp, "conc");
		char *sv = NULL;
		for (char *ln = strtok_r(tmp, "\n", &sv); ln;
			 ln = strtok_r(NULL, "\n", &sv)) {
			if (strncmp(ln, "+CCONCINDEX:", 12)) {
				continue;
			}
			int idx[SMS_DEL], n = 0;
			char *sv2 = NULL;
			char *p = strtok_r(ln + 12, ",", &sv2);
			int total = p ? atoi(p) : 0;
			while ((p = strtok_r(NULL, ",", &sv2)) && n < SMS_DEL) {
				idx[n++] = atoi(p);
			}
			if (total < 2 || n < total) {
				continue;
			}
			char text[SMS_TEXT];
			text[0] = 0;
			char peer[40] = "", ts[32] = "";
			size_t o = 0;
			int found = 0;
			for (int k = 0; k < n; k++) {
				for (int i = 0; i < SMS_MAX; i++) {
					if (!sms_db[i].used || sms_db[i].midx != idx[k]) {
						continue;
					}
					if (!found) {
						str_copy(peer, sizeof peer, sms_db[i].peer, "peer");
						str_copy(ts, sizeof ts, sms_db[i].ts, "ts");
						found = 1;
					}
					size_t l = strlen(sms_db[i].text);
					if (o + l < sizeof text) {
						memcpy(text + o, sms_db[i].text, l);
						o += l;
					}
					sms_db[i].used = 0; /* убираем сегмент */
					break;
				}
			}
			text[o] = 0;
			if (found) {
				sms_store(0, peer, text, ts, n);
			}
		}
	}
	sms_spool_save();
	sms_start_delete();
}

static void sms_cmgl_cb(atq_job *q, int rc, const char *resp)
{
	(void)q;
	sms_del_n = 0;
	if (rc == 0 && resp[0]) {
		char tmp[AT_RESP];
		str_copy(tmp, sizeof tmp, resp, "cmgl");
		char *lines[128];
		int nl = 0;
		char *sv = NULL;
		for (char *ln = strtok_r(tmp, "\n", &sv); ln && nl < 128;
			 ln = strtok_r(NULL, "\n", &sv)) {
			lines[nl++] = ln;
		}
		for (int i = 0; i < nl; i++) {
			if (strncmp(lines[i], "+CMGL:", 6)) {
				continue;
			}
			const char *h = lines[i] + 6;
			while (*h == ' ') {
				h++;
			}
			char f[8][256];
			for (int k = 0; k < 8; k++) {
				csv_field(h, k, f[k], sizeof f[k]);
			}
			int idx = atoi(f[0]);
			char peer[64], ts[64];
			if (is_hexstr(f[2])) {
				hex_to_utf8(f[2], peer, sizeof peer);
			} else {
				str_copy(peer, sizeof peer, f[2], "oa");
			}
			sms_ts_decode(f[4], ts, sizeof ts);
			const char *body = (i + 1 < nl) ? lines[i + 1] : "";
			if (!strncmp(body, "+CMGL:", 6) || !strcmp(body, "OK")) {
				body = "";
			}
			char text[SMS_TEXT];
			if (is_hexstr(body)) {
				hex_to_utf8(body, text, sizeof text);
			} else {
				str_copy(text, sizeof text, body, "body");
			}
			sms_msg_t *m = sms_alloc();
			memset(m, 0, sizeof *m);
			m->used = 1;
			m->id = sms_next_id++;
			m->dir = 0;
			m->read = 0;
			m->parts = 1;
			m->midx = idx;
			m->at = now_ms();
			str_copy(m->peer, sizeof m->peer, peer, "peer");
			str_copy(m->text, sizeof m->text, text, "text");
			str_copy(m->ts, sizeof m->ts, ts, "ts");
			str_copy(m->sim, sizeof m->sim, cur()->id, "sim");
			if (sms_del_n < SMS_DEL) {
				sms_del[sms_del_n++] = idx;
			}
		}
	}
	if (modem.drv->sms_concat && sms_del_n > 1) {
		atq_submit("AT+CCONCINDEX", NULL, 15000, sms_conc_cb, NULL);
	} else {
		/* нескладываемые — сразу публикуем */
		for (int i = 0; i < SMS_MAX; i++) {
			if (sms_db[i].used && sms_db[i].midx > 0 && !sms_db[i].read &&
				sms_db[i].dir == 0) {
				sms_msg_t mm = sms_db[i];
				sms_db[i].used = 0;
				sms_store(0, mm.peer, mm.text, mm.ts, 1);
			}
		}
		sms_spool_save();
		sms_start_delete();
	}
}

static void sms_init_cb(atq_job *q, int rc, const char *resp)
{
	(void)q;
	if (rc != 0) {
		WARN("sms init step %d rc=%d %.60s", sms_init_i, rc, resp);
	}
	sms_init_i++;
	if (sms_init_i < sms_init_n) {
		atq_submit(sms_init_list[sms_init_i], NULL, 15000, sms_init_cb, NULL);
		return;
	}
	sms_ready = 1;
	INFO("SMS ready (storage=%s, charset=UCS2)", cfg.sms_storage);
	sms_cmti_flag = 1;
}

static void sms_init(void)
{
	sms_ready = 0;
	sms_init_i = 0;
	sms_init_n = 0;
	sms_sync_busy = 0;
	sms_del_n = sms_del_i = 0;
	if (!cfg.sms_enable) {
		return;
	}
	str_copy(sms_init_list[sms_init_n++], 96, "AT+CMGF=1", "i");
	str_copy(sms_init_list[sms_init_n++], 96, "AT+CSDH=1", "i");
	snprintf(sms_init_list[sms_init_n++], 96, "AT+CPMS=\"%s\",\"%s\",\"%s\"",
			 cfg.sms_storage, cfg.sms_storage, cfg.sms_storage);
	str_copy(sms_init_list[sms_init_n++], 96, "AT+CNMI=2,1,0,0,0", "i");
	str_copy(sms_init_list[sms_init_n++], 96, "AT+CSMP=17,167,0,8", "i");
	str_copy(sms_init_list[sms_init_n++], 96, "AT+CSCS=\"UCS2\"", "i");
	atq_submit(sms_init_list[0], NULL, 15000, sms_init_cb, NULL);
}

static void sms_tick(void)
{
	if (!cfg.sms_enable || !sms_ready || sms_sync_busy) {
		return;
	}
	int64_t t = now_ms();
	static int64_t last;
	if (!sms_cmti_flag && t - last < (int64_t)cfg.sms_sync_interval * 1000) {
		return;
	}
	sms_cmti_flag = 0;
	last = t;
	sms_sync_busy = 1;
	atq_submit("AT+CMGL=\"ALL\"", NULL, 30000, sms_cmgl_cb, NULL);
}

static void sms_spool_save(void)
{
	char *b = malloc(JSON_SZ);
	if (!b) {
		return;
	}
	size_t p = 0;
	p = jl(b, JSON_SZ, p, "{\"messages\":[");
	int first = 1;
	for (int i = 0; i < SMS_MAX; i++) {
		if (!sms_db[i].used || sms_db[i].midx) {
			continue;
		}
		char e1[128], e2[SMS_TEXT * 2], e3[64];
		jesc(e1, sizeof e1, sms_db[i].peer);
		jesc(e2, sizeof e2, sms_db[i].text);
		jesc(e3, sizeof e3, sms_db[i].ts);
		p = jl(b, JSON_SZ, p,
			   "%s{\"id\":%d,\"dir\":\"%s\",\"peer\":\"%s\",\"text\":\"%s\","
			   "\"ts\":\"%s\",\"read\":%d,\"parts\":%d,\"sim\":\"%s\"}",
			   first ? "" : ",", sms_db[i].id, sms_db[i].dir ? "out" : "in", e1,
			   e2, e3, sms_db[i].read, sms_db[i].parts, sms_db[i].sim);
		first = 0;
	}
	p = jl(b, JSON_SZ, p, "],\"next_id\":%d}\n", sms_next_id);
	(void)p;
	if (cfg.sms_persist) {
		mkdir("/etc/modemd", 0755);
	}
	wrfile(cfg.sms_spool, "%s", b);
	free(b);
}

static void sms_spool_load(void)
{
	struct stat st;
	if (stat(cfg.sms_spool, &st) < 0 || st.st_size > 4 * 1024 * 1024) {
		return;
	}
	char *b = malloc((size_t)st.st_size + 1);
	if (!b) {
		return;
	}
	int fd = open(cfg.sms_spool, O_RDONLY | O_CLOEXEC);
	if (fd >= 0) {
		int r = read(fd, b, (size_t)st.st_size);
		close(fd);
		if (r > 0) {
			b[r] = 0;
			struct blob_buf bb;
			memset(&bb, 0, sizeof bb);
			blob_buf_init(&bb, 0);
			if (blobmsg_add_json_from_string(&bb, b)) {
				struct blob_attr *tb[2];
				static const struct blobmsg_policy pol[] = {
					{.name = "messages", .type = BLOBMSG_TYPE_ARRAY},
					{.name = "next_id", .type = BLOBMSG_TYPE_INT32},
				};
				blobmsg_parse(pol, 2, tb, blob_data(bb.head),
							  blob_len(bb.head));
				if (tb[1]) {
					sms_next_id = (int)blobmsg_get_u32(tb[1]);
				}
				if (tb[0]) {
					struct blob_attr *it;
					size_t rem;
					blobmsg_for_each_attr(it, tb[0], rem)
					{
						struct blob_attr *mb[8];
						static const struct blobmsg_policy mp[] = {
							{.name = "id", .type = BLOBMSG_TYPE_INT32},
							{.name = "dir", .type = BLOBMSG_TYPE_STRING},
							{.name = "peer", .type = BLOBMSG_TYPE_STRING},
							{.name = "text", .type = BLOBMSG_TYPE_STRING},
							{.name = "ts", .type = BLOBMSG_TYPE_STRING},
							{.name = "read", .type = BLOBMSG_TYPE_INT32},
							{.name = "parts", .type = BLOBMSG_TYPE_INT32},
							{.name = "sim", .type = BLOBMSG_TYPE_STRING},
						};
						blobmsg_parse(mp, 8, mb, blobmsg_data(it),
									  blobmsg_data_len(it));
						sms_msg_t *m = sms_alloc();
						memset(m, 0, sizeof *m);
						m->used = 1;
						m->id =
							mb[0] ? (int)blobmsg_get_u32(mb[0]) : sms_next_id++;
						m->dir =
							(mb[1] && !strcmp(blobmsg_get_string(mb[1]), "out"))
								? 1
								: 0;
						if (mb[2]) {
							str_copy(m->peer, sizeof m->peer,
									 blobmsg_get_string(mb[2]), "peer");
						}
						if (mb[3]) {
							str_copy(m->text, sizeof m->text,
									 blobmsg_get_string(mb[3]), "text");
						}
						if (mb[4]) {
							str_copy(m->ts, sizeof m->ts,
									 blobmsg_get_string(mb[4]), "ts");
						}
						m->read = mb[5] ? (int)blobmsg_get_u32(mb[5]) : 0;
						m->parts = mb[6] ? (int)blobmsg_get_u32(mb[6]) : 1;
						if (mb[7]) {
							str_copy(m->sim, sizeof m->sim,
									 blobmsg_get_string(mb[7]), "sim");
						}
						m->at = now_ms();
						if (m->id >= sms_next_id) {
							sms_next_id = m->id + 1;
						}
					}
				}
			}
			blob_buf_free(&bb);
		}
	}
	free(b);
}

/* ============================ статусы ============================ */
static struct {
	char cmd[96], resp[1024];
	int rc;
	int64_t at;
} stq[MAX_STQ];

static int n_stq, stq_i;

static void status_table(void)
{
	n_stq = 0;
	for (int i = 0; modem.drv->st[i] && n_stq < MAX_STQ; i++) {
		str_copy(stq[n_stq].cmd, sizeof stq[0].cmd, modem.drv->st[i], "stq");
		stq[n_stq].resp[0] = 0;
		n_stq++;
	}
	stq_i = 0;
}

static const char *stq_get(const char *cmd)
{
	for (int i = 0; i < n_stq; i++) {
		if (!strcmp(stq[i].cmd, cmd)) {
			return stq[i].resp;
		}
	}
	return "";
}

static void stq_cb(atq_job *q, int rc, const char *resp)
{
	int i = (int)(intptr_t)q->priv;
	if (i < 0 || i >= n_stq) {
		return;
	}
	stq[i].rc = rc;
	stq[i].at = now_ms();
	str_copy(stq[i].resp, sizeof stq[i].resp, resp, "stq resp");
}

static void status_json(char *b, size_t n);

static void status_write(void)
{
	char *b = malloc(JSON_SZ);
	if (!b) {
		return;
	}
	status_json(b, JSON_SZ);
	char tmp[192];
	snprintf(tmp, sizeof tmp, "%s.tmp", cfg.status_file);
	mkdir("/tmp/modemd", 0755);
	wrfile(tmp, "%s", b);
	rename(tmp, cfg.status_file);
	free(b);
}

static void status_tick(void)
{
	if (!n_stq) {
		return;
	}
	int i = stq_i % n_stq;
	atq_submit(stq[i].cmd, NULL, 5000, stq_cb, (void *)(intptr_t)i);
	stq_i++;
	if (stq_i % n_stq == 0) {
		unsigned long long rx = if_stat(rt.ifname, "rx_bytes"),
						   tx = if_stat(rt.ifname, "tx_bytes");
		int64_t t = now_ms();
		if (rt.stat_at && t > rt.stat_at) {
			rt.rx_kbps = (double)(rx - rt.rx) * 8.0 / (double)(t - rt.stat_at);
			rt.tx_kbps = (double)(tx - rt.tx) * 8.0 / (double)(t - rt.stat_at);
		}
		rt.rx = rx;
		rt.tx = tx;
		rt.stat_at = t;
		status_write();
	}
}

static void status_json(char *b, size_t n)
{
	char e[2048];
	sim_t *c = cur();
	int64_t t = now_ms();
	size_t p = 0;
	int csq = -1, rsrp = 0, rsrq = 0, sinr = 0, rssi = 0;
	const char *s = stq_get("AT+CSQ");
	if (strstr(s, "+CSQ:")) {
		int r, b2;
		if (sscanf(strstr(s, "+CSQ:") + 5, " %d,%d", &r, &b2) >= 1) {
			csq = r;
			if (r < 99) {
				rssi = -113 + 2 * r;
			}
		}
	}
	char mode[32] = "", band[64] = "";
	{
		char tmp[1024], *tok[24];
		int nt = 0;
		const char *sig = stq_get(modem.drv->sig_cmd);
		const char *c0 = strchr(sig, ':');
		if (c0) {
			c0++;
			while (*c0 == ' ') {
				c0++; /* <-- пропускаем пробел(ы) после двоеточия */
			}
			str_copy(tmp, sizeof tmp, c0, "sig");
			char *sv = NULL;
			for (char *q = strtok_r(tmp, ",\n", &sv); q && nt < 24;
				 q = strtok_r(NULL, ",\n", &sv)) {
				tok[nt++] = q;
			}
		}
		if (modem.drv->sig_fmt == SIG_CPSI_A76 ||
			modem.drv->sig_fmt == SIG_CPSI_SIM76) {
			if (nt > 0) {
				str_copy(mode, sizeof mode, tok[0], "mode");
			}
			if (nt > 6) {
				str_copy(band, sizeof band, tok[6], "band");
			}
		}
		switch (modem.drv->sig_fmt) {
		case SIG_CPSI_A76:
			if (nt >= 14 && !strcmp(mode, "LTE")) {
				int q = atoi(tok[10]), pr2 = atoi(tok[11]), ri = atoi(tok[12]);
				if (q != 255) {
					rsrq = (q - 40) / 2;
				}
				if (pr2 != 255) {
					rsrp = pr2 - 140;
				}
				if (ri != 255 && !rssi) {
					rssi = ri - 110;
				}
				sinr = atoi(tok[13]);
			}
			break;
		case SIG_CPSI_SIM76:
			if (nt >= 14 && !strcmp(mode, "LTE")) {
				rsrq = atoi(tok[10]);
				rsrp = atoi(tok[11]);
				if (!rssi) {
					rssi = atoi(tok[12]);
				}
				sinr = atoi(tok[13]);
			}
			break;
		case SIG_CESQ:
			if (nt >= 6) {
				int q = atoi(tok[4]), pr2 = atoi(tok[5]);
				if (q < 255) {
					rsrq = -20 + q / 2;
				}
				if (pr2 < 255) {
					rsrp = -140 + pr2;
				}
			}
			break;
		default:
			break;
		}
	}
	int volt = 0;
	s = stq_get("AT+CBC");
	if (strstr(s, "+CBC:")) {
		const char *v = strstr(s, "+CBC:") + 5;
		int v1, v2, v3;
		float f;
		if (sscanf(v, "%d,%d,%d", &v1, &v2, &v3) == 3) {
			volt = v3;
		} else if (sscanf(v, "%f", &f) == 1) {
			volt = (int)(f * 1000.0f + 0.5f);
		}
	}
	int temp = -999;
	s = stq_get("AT+CPMUTEMP");
	if (strchr(s, ':')) {
		temp = atoi(strchr(s, ':') + 1);
	}
	char pdp[64] = "";
	resp_value(stq_get("AT+CGPADDR=1"), "+CGPADDR:", pdp, sizeof pdp);
	if (strchr(pdp, ',')) {
		memmove(pdp, strchr(pdp, ',') + 1, strlen(strchr(pdp, ',') + 1) + 1);
	}

	p = jl(b, n, p, "{\"state\":\"%s\",\"sim\":\"%s\",\"sim_name\":\"",
		   st_name[rt.state], c->id);
	jesc(e, sizeof e, c->name);
	p = jl(b, n, p, "%s\",\"priority\":%d", e, c->priority);
	p = jl(b, n, p,
		   ",\"online_seconds\":%lld,\"switches\":%d,\"fails\":%d,\"attempt\":%"
		   "d,\"trial\":%d",
		   rt.state == ST_ONLINE ? (long long)((t - rt.online_since) / 1000)
								 : 0LL,
		   rt.switches, rt.fails, rt.attempt, rt.trial);
	jesc(e, sizeof e, rt.last_error);
	p = jl(b, n, p, ",\"last_error\":\"%s\"", e);
	p = jl(b, n, p,
		   ",\"usb\":{\"path\":\"%s\",\"vid\":\"%s\",\"pid\":\"%s\",\"netif\":"
		   "\"%s\","
		   "\"at_port\":\"%s\",\"aux_port\":\"%s\",\"present\":%d}",
		   usb.name, usb.vid, usb.pid, rt.ifname, at_name, aux_name,
		   usb.present);
	p = jl(b, n, p, ",\"driver\":\"%s\",\"sms_ready\":%d", modem.drv->name,
		   sms_ready);
	p = jl(b, n, p,
		   ",\"modem\":{\"csq\":%d,\"rssi\":%d,\"rsrp\":%d,\"rsrq\":%d,"
		   "\"sinr\":%d,"
		   "\"volt_mv\":%d,\"temp_c\":%d",
		   csq, rssi, rsrp, rsrq, sinr, volt, temp);
	char oper[64] = "";
	{
		const char *o = stq_get("AT+COPS?");
		const char *q = o ? strchr(o, '"') : NULL;
		if (q) {
			const char *e = strchr(q + 1, '"');
			if (e && (size_t)(e - q - 1) < sizeof oper) {
				memcpy(oper, q + 1, (size_t)(e - q - 1));
				oper[e - q - 1] = 0;
			}
		}
	}
#define JSTR(key, val)                                                         \
	do {                                                                       \
		jesc(e, sizeof e, (val));                                              \
		p = jl(b, n, p, ",\"" key "\":\"%s\"", e);                             \
	} while (0)
	JSTR("mode", mode);
	JSTR("band", band);
	JSTR("model", modem.model);
	JSTR("manu", modem.manu);
	JSTR("fw", modem.fw);
	JSTR("imei", modem.imei);
	JSTR("pdp_ip", pdp);
	JSTR("imsi", stq_get("AT+CIMI"));
	JSTR("iccid", stq_get("AT+CICCID"));
	JSTR("oper", oper);
	JSTR("oper_raw", stq_get("AT+COPS?"));
	JSTR("last_urc", urc.last_urc);
#undef JSTR
	p = jl(b, n, p, "}");
	p = jl(b, n, p,
		   ",\"net\":{\"ifname\":\"%s\",\"ip\":\"%s\",\"carrier\":%d,"
		   "\"rx_bytes\":%llu,\"tx_bytes\":%llu,\"rx_kbps\":%.1f,\"tx_kbps\":%."
		   "1f}",
		   rt.ifname, rt.ip, if_carrier(rt.ifname), rt.rx, rt.tx, rt.rx_kbps,
		   rt.tx_kbps);
	p = jl(b, n, p,
		   ",\"monitor\":{\"enabled\":%d,\"interval\":%d,\"cycles\":%lld,\"ok_"
		   "cycles\":%lld,"
		   "\"last_ok\":%d,\"icmp_ok\":%d,\"tcp_ok\":%d,\"rtt_icmp\":%d,\"rtt_"
		   "tcp\":%d}",
		   curmon()->mon_enable, curmon()->interval, pr.cycles, pr.ok_cycles,
		   pr.last_ok, pr.n_ok_i, pr.n_ok_t, pr.last_rtt_i, pr.last_rtt_t);
	p = jl(b, n, p, ",\"sims\":[");
	for (int i = 0; i < cfg.n_sim; i++) {
		jesc(e, sizeof e, cfg.sim[i].name);
		p = jl(
			b, n, p,
			"%s{\"id\":\"%s\",\"name\":\"%s\",\"priority\":%d,\"enabled\":%d,"
			"\"active\":%d,\"present\":%d,\"det_raw\":%d,\"blocked_for\":%lld}",
			i ? "," : "", cfg.sim[i].id, e, cfg.sim[i].priority,
			cfg.sim[i].enabled, i == rt.sim, det_present(i), det[i].raw_level,
			rt.blocked[i] > t ? (long long)((rt.blocked[i] - t) / 1000) : 0LL);
	}
	p = jl(b, n, p, "],\"at\":{");
	int first = 1;
	for (int i = 0; i < n_stq; i++) {
		if (!stq[i].resp[0]) {
			continue;
		}
		jesc(e, sizeof e, stq[i].cmd);
		p = jl(b, n, p, "%s\"%s\":", first ? "" : ",", e);
		char e2[2400];
		jesc(e2, sizeof e2, stq[i].resp);
		p = jl(b, n, p, "\"%s\"", e2);
		first = 0;
	}
	p = jl(b, n, p, "}}\n");
	(void)p;
}

/* ============================ железо ============================ */
static void hw_off(void)
{
	if (gp_reset.valid) {
		gpio_set(&gp_reset, cfg.reset_level);
	}
	if (gp_power.valid) {
		gpio_set(&gp_power, !cfg.power_level);
	}
}

static void hw_on(void)
{
	if (gp_power.valid) {
		gpio_set(&gp_power, cfg.power_level);
		msleep(cfg.boot_settle);
	}
	if (gp_pwrkey.valid) {
		gpio_set(&gp_pwrkey, cfg.pwrkey_level);
		msleep(cfg.pwrkey_ms);
		gpio_set(&gp_pwrkey, !cfg.pwrkey_level);
	}
	if (gp_reset.valid) {
		gpio_set(&gp_reset, cfg.reset_level);
		msleep(cfg.reset_ms);
		gpio_set(&gp_reset, !cfg.reset_level);
	}
}

/* ========================= выбор SIM / автомат ========================= */
static script_t bu, dl;
static int bu_i, dl_i;
static int wd_fd = -1, sig_fd = -1, ctrl_fd = -1;

static void sim_block(int i)
{
	int64_t b = rt.backoff[i] ? rt.backoff[i] * 2 : 60000;
	int64_t max = (int64_t)cfg.backoff_max * 1000;
	if (b > max) {
		b = max;
	}
	rt.backoff[i] = b;
	rt.blocked[i] = now_ms() + b;
	WARN("SIM %s blocked %lld s", cfg.sim[i].name, (long long)(b / 1000));
}

static int best_sim(void)
{
	int best = -1;
	for (int i = 0; i < cfg.n_sim; i++) {
		if (!cfg.sim[i].enabled) {
			continue;
		}
		if (cfg.det_block && !det_present(i)) {
			continue;
		}
		if (best < 0 || cfg.sim[i].priority < cfg.sim[best].priority) {
			best = i;
		}
	}
	return best;
}

static int pick_sim(void)
{
	int64_t t = now_ms();
	int best = -1;
	for (int i = 0; i < cfg.n_sim; i++) {
		if (!cfg.sim[i].enabled || i == rt.sim || rt.blocked[i] > t) {
			continue;
		}
		if (cfg.det_block && !det_present(i)) {
			continue;
		}
		if (best < 0 || cfg.sim[i].priority < cfg.sim[best].priority) {
			best = i;
		}
	}
	return best;
}

static int first_enabled(void)
{
	for (int i = 0; i < cfg.n_sim; i++) {
		if (cfg.sim[i].enabled) {
			return i;
		}
	}
	return -1;
}

static void select_sim(int i, const char *why)
{
	if (i < 0 || i >= cfg.n_sim) {
		return;
	}
	INFO("=== select SIM %s (%s): %s ===", cfg.sim[i].name, cfg.sim[i].id, why);
	rt.sim = i;
	rt.attempt = rt.fails = rt.level = rt.fix_done = 0;
	rt.probes = 0;
	rt.tty_last = -1;
	rt.tty_since = now_ms();
	rt.switches++;
	rt.state = ST_OFF;
	rt.sm_next = now_ms();
	// rt.last_rtt_reset = 0;
	pr.last_rtt_i = pr.last_rtt_t = 0;
	probe_close_tcp();
	pr.active = 0;
	atq_flush(-ECANCELED);
	sms_ready = 0;
	status_write();
}

static void det_event(int i, int present)
{
	if (present) {
		rt.blocked[i] = 0;
		rt.backoff[i] = 0;
		if (rt.state == ST_BACKOFF) {
			rt.backoff_until = now_ms();
		}
		if (i != rt.sim && cfg.revert_on_insert && rt.state == ST_ONLINE &&
			cfg.sim[i].enabled && cfg.sim[i].priority < cur()->priority) {
			INFO("SIM %s inserted (higher priority) -> revert check",
				 cfg.sim[i].name);
			rt.next_revert = now_ms();
		}
		return;
	}
	if (!cfg.det_block || i != rt.sim) {
		return;
	}
	snprintf(rt.last_error, sizeof rt.last_error,
			 "SIM card removed (card detect)");
	ERR("%s", rt.last_error);
	rt.trial = 0;
	int k = pick_sim();
	if (k >= 0) {
		select_sim(k, "card removed");
	} else {
		rt.state = ST_BACKOFF;
		rt.backoff_until = now_ms() + 2000;
	}
}

static void go_online(void)
{
	rt.state = ST_ONLINE;
	rt.online_since = now_ms();
	rt.level = 0;
	rt.next_probe = now_ms();
	rt.next_revert = now_ms() + (int64_t)cfg.revert_interval * 1000;
	rt.next_sms = now_ms() + 3000;
	rt.rev_rx = if_stat(rt.ifname, "rx_bytes");
	rt.rev_tx = if_stat(rt.ifname, "tx_bytes");
	INFO("ONLINE: sim=%s if=%s ip=%s", cur()->name, rt.ifname, rt.ip);
	sms_init();
	status_write();
}

static void sm_fail(const char *reason)
{
	rt.attempt++;
	snprintf(rt.last_error, sizeof rt.last_error, "%s (sim %s, attempt %d)",
			 reason, cur()->name, rt.attempt);
	ERR("%s", rt.last_error);
	if (rt.trial) {
		rt.trial = 0;
		sim_block(rt.sim);
		select_sim(rt.fallback, "trial failed, revert");
		return;
	}
	if (rt.attempt < cur()->max_attempts) {
		rt.state = ST_BACKOFF;
		rt.backoff_until = now_ms() + 3000LL * rt.attempt;
		return;
	}
	sim_block(rt.sim);
	int k = pick_sim();
	if (k >= 0) {
		select_sim(k, "bringup failed");
	} else {
		rt.attempt = 0;
		rt.state = ST_BACKOFF;
		rt.backoff_until = now_ms() + 30000;
	}
}

static void build_script(void)
{
	const sim_t *c = cur();
	sc_reset(&bu);
	modem.drv->init(&bu, c);
	bu_i = 0;
	sc_reset(&dl);
	modem.drv->dial(&dl, c);
	dl_i = 0;
}

static int reg_check(void)
{
	char r[512];
	if (at_exec(at_fd, "AT+CEREG?", 2500, r, sizeof r) == 0 &&
		strstr(r, "+CEREG:")) {
		const char *c = strchr(strstr(r, "+CEREG:"), ',');
		int st = c ? atoi(c + 1) : 0;
		if (st == 1 || st == 5) {
			return 1;
		}
	}
	if (at_exec(at_fd, "AT+CGREG?", 2500, r, sizeof r) == 0 &&
		strstr(r, "+CGREG:")) {
		const char *c = strchr(strstr(r, "+CGREG:"), ',');
		int st = c ? atoi(c + 1) : 0;
		if (st == 1 || st == 5) {
			return 1;
		}
	}
	return 0;
}

/* --- провижининг USBNET (AUTO_SAVE + self-reset) --- */
typedef struct {
	int mode, tpos, dhcps, dhcpe, lease, n;
} usbnetip_t;

static int prov_get_ip(usbnetip_t *o)
{
	char r[512];
	memset(o, 0, sizeof *o);
	if (at_exec(at_fd, "AT+USBNETIP?", 3000, r, sizeof r) != 0) {
		return -1;
	}
	const char *p = strstr(r, "+USBNETIP:");
	if (!p) {
		return -1;
	}
	o->n = sscanf(p + 10, " %d ,%d,%d,%d,%d", &o->mode, &o->tpos, &o->dhcps,
				  &o->dhcpe, &o->lease);
	return o->n >= 1 ? 0 : -1;
}

static int prov_get_net(int *nm, int *np)
{
	char r[512];
	if (at_exec(at_fd, "AT$MYCONFIG?", 3000, r, sizeof r) != 0) {
		return -1;
	}
	const char *p = strstr(r, "MYCONFIG:");
	if (!p) {
		return -1;
	}
	p = strchr(p, ',');
	if (!p) {
		return -1;
	}
	*nm = atoi(p + 1);
	const char *q = strchr(p + 1, ',');
	*np = q ? atoi(q + 1) : -1;
	return 0;
}

static void prov_desired(char *d, size_t n)
{
	snprintf(d, n, "ip=%d/%d/%d/%d net=%d/%d", cfg.ip_mode, cfg.tpos, cfg.dhcps,
			 cfg.dhcpe, cfg.netmode_usb, cfg.netport);
}

static int prov_stamp_match(void)
{
	char have[192], want[192];
	prov_desired(want, sizeof want);
	if (rdfile(cfg.prov_stamp, have, sizeof have) < 0) {
		return 0;
	}
	return !strcmp(have, want);
}

static void prov_stamp_write(void)
{
	char want[192];
	prov_desired(want, sizeof want);
	mkdir("/etc/modemd", 0755);
	wrfile(cfg.prov_stamp, "%s", want);
}

/* вернуть 1 если что-то применили (модем уйдёт в сброс) */
static int prov_apply(void)
{
	usbnetip_t ip;
	int have_ip = (prov_get_ip(&ip) == 0);
	int cur_nm = -1, cur_np = -1;
	int have_net = (prov_get_net(&cur_nm, &cur_np) == 0);
	if (have_ip) {
		INFO("usbnet: ip mode=%d tpos=%d pool=%d-%d lease=%d (n=%d)", ip.mode,
			 ip.tpos, ip.dhcps, ip.dhcpe, ip.lease, ip.n);
	}
	if (have_net) {
		INFO("usbnet: mode=%d port=%d", cur_nm, cur_np);
	}
	int need_ip = 0, need_net = 0;
	if (cfg.ip_mode >= 0) {
		if (!have_ip || ip.mode != cfg.ip_mode) {
			need_ip = 1;
		} else if (ip.n >= 4) {
			if (cfg.tpos >= 0 && ip.tpos != cfg.tpos) {
				need_ip = 1;
			}
			if (cfg.dhcps >= 0 && ip.dhcps != cfg.dhcps) {
				need_ip = 1;
			}
			if (cfg.dhcpe >= 0 && ip.dhcpe != cfg.dhcpe) {
				need_ip = 1;
			}
		} else if ((cfg.tpos >= 0 || cfg.dhcps >= 0 || cfg.dhcpe >= 0) &&
				   !prov_stamp_match()) {
			need_ip = 1;
		}
	}
	if (cfg.netmode_usb >= 0) {
		if (!have_net || cur_nm != cfg.netmode_usb ||
			(cfg.netport >= 0 && cur_np != cfg.netport)) {
			need_net = 1;
		}
	}
	if (!need_ip && !need_net) {
		prov_stamp_write();
		return 0;
	}
	if (rt.prov_tries >= cfg.prov_tries_max) {
		ERR("usbnet provisioning FAILED after %d tries — working as-is",
			rt.prov_tries);
		return 0;
	}
	rt.prov_tries++;
	WARN("usbnet provisioning %d/%d: applying (modem will self-reset)",
		 rt.prov_tries, cfg.prov_tries_max);
	char cmd[192], r[512];
	if (need_net) {
		snprintf(cmd, sizeof cmd, "AT$MYCONFIG=\"USBNETMODE\",%d,%d",
				 cfg.netmode_usb, cfg.netport >= 0 ? cfg.netport : 1);
		at_exec(at_fd, cmd, 10000, r, sizeof r);
	}
	if (need_ip) {
		if (cfg.ip_mode == 0) {
			char a1[24] = "", a2[24] = "", a3[24] = "";
			if (cfg.tpos >= 0) {
				snprintf(a1, sizeof a1, ",%d", cfg.tpos);
			}
			if (cfg.dhcps >= 0) {
				snprintf(a2, sizeof a2, ",%d", cfg.dhcps);
			}
			if (cfg.dhcpe >= 0) {
				snprintf(a3, sizeof a3, ",%d", cfg.dhcpe);
			}
			snprintf(cmd, sizeof cmd, "AT+USBNETIP=0%s%s%s", a1, a2, a3);
		} else {
			snprintf(cmd, sizeof cmd, "AT+USBNETIP=1");
		}
		at_exec(at_fd, cmd, 10000, r, sizeof r);
	}
	return 1;
}

static void sm_step(void)
{
	int64_t t = now_ms();
	char r[AT_RESP];
	sim_t *c = cur();
	switch (rt.state) {
	case ST_OFF:
		if (cfg.graceful_off && at_fd >= 0) {
			at_exec(at_fd, "AT+CFUN=0", 8000, r, sizeof r);
			if (cfg.graceful_off >= 2) {
				at_exec(at_fd, "AT+CPOF", 10000, r, sizeof r);
			}
		}
		atq_flush(-ECANCELED);
		sms_ready = 0;
		net_down();
		ports_close();
		rt.state = ST_PWRDOWN;
		rt.sm_next = t + cfg.off_delay_ms;
		break;
	case ST_PWRDOWN:
		hw_off();
		rt.tty_last = -1;
		rt.tty_since = 0;
		rt.probes = 0;
		rt.state = ST_MUX;
		rt.sm_next = t + (gp_power.valid ? cfg.power_off_ms : 300);
		break;
	case ST_MUX:
		if (cfg.det_block && !det_present(rt.sim)) {
			int k = pick_sim();
			if (k >= 0) {
				select_sim(k, "card absent");
				break;
			}
			rt.state = ST_BACKOFF;
			rt.backoff_until = t + 5000;
			break;
		}
		for (int i = 0; i < cfg.n_sim; i++) {
			if (mux_idx[i] >= 0) {
				gpio_set(&gp_mux[mux_idx[i]], i == rt.sim
												  ? cfg.sim[i].gpio_val
												  : !cfg.sim[i].gpio_val);
			}
		}
		INFO("SIM mux -> %s", c->name);
		rt.state = ST_BOOT;
		rt.sm_next = t + 200;
		break;
	case ST_BOOT:
		det_poll(1);
		if (cfg.det_block && !det_present(rt.sim)) {
			int k = pick_sim();
			if (k >= 0) {
				select_sim(k, "card absent after mux");
				break;
			}
			rt.state = ST_BACKOFF;
			rt.backoff_until = t + 5000;
			break;
		}
		hw_on();
		rt.boot_start = t;
		rt.tty_last = -1;
		rt.tty_since = t;
		INFO("modem boot, waiting USB %s",
			 cfg.usbpath[0] ? cfg.usbpath : "(vid/pid)");
		rt.state = ST_WAIT_USB;
		rt.sm_next = t + 1000;
		break;
	case ST_WAIT_USB:
		usb_find();
		if (usb.n_tty != rt.tty_last) {
			rt.tty_last = usb.n_tty;
			rt.tty_since = t;
			DBG("usb: %d tty, netif=%s (settling)", usb.n_tty,
				usb.netif[0] ? usb.netif : "-");
		}
		{
			int need = cfg.tty_min ? cfg.tty_min : 1;
			int settled = usb.present && usb.n_tty >= need &&
						  (t - rt.tty_since) >= cfg.usb_settle_ms;
			if (settled && (usb.netif[0] || modem.drv->usb_fix)) {
				INFO("USB %s: %d tty, netif=%s", usb.name, usb.n_tty,
					 usb.netif[0] ? usb.netif : "(none)");
				rt.probes = 0;
				rt.state = ST_PORTS;
				rt.sm_next = t;
			} else if (t - rt.boot_start > (int64_t)cfg.boot_timeout * 1000) {
				sm_fail("USB enumeration timeout");
			} else {
				rt.sm_next = t + 300;
			}
		}
		break;
	case ST_PORTS:
		if (ports_probe() == 0) {
			modem_identify();
			status_table();
			build_script();
			rt.state = ST_PROVISION;
			rt.sm_next = t;
		} else if (++rt.probes < cfg.probe_tries) {
			DBG("no AT port yet (%d/%d)", rt.probes, cfg.probe_tries);
			rt.sm_next = t + 1000;
		} else {
			sm_fail("no AT-capable tty port");
		}
		break;
	case ST_PROVISION:
		if (cfg.prov_enable && prov_apply()) {
			net_down();
			ports_close();
			rt.boot_start = t;
			rt.state = ST_PROV_WAIT;
			rt.sm_next = t + 8000;
			break;
		}
		rt.sim_start = t;
		rt.state = ST_SIMWAIT;
		rt.sm_next = t;
		break;
	case ST_PROV_WAIT:
		usb_find();
		if (usb.present && usb.n_tty > 0 && usb.netif[0]) {
			rt.boot_start = t;
			rt.tty_last = -1;
			rt.tty_since = t;
			rt.probes = 0;
			rt.state = ST_WAIT_USB;
			rt.sm_next = t;
		} else if (t - rt.boot_start > 60000) {
			sm_fail("modem did not return after provisioning");
		} else {
			rt.sm_next = t + 500;
		}
		break;
	case ST_SIMWAIT:
		if (at_exec(at_fd, "AT+CPIN?", 3000, r, sizeof r) == 0) {
			if (strstr(r, "READY")) {
				if (det[rt.sim].valid && !det_present(rt.sim)) {
					WARN("CPIN READY but card detect says absent — проверьте "
						 "detect_level");
				}
				rt.state = ST_ATINIT;
				rt.sm_next = t;
				break;
			}
			if (strstr(r, "SIM PIN") && c->pin[0]) {
				char cmd[64];
				snprintf(cmd, sizeof cmd, "AT+CPIN=\"%s\"", c->pin);
				at_exec(at_fd, cmd, 6000, r, sizeof r);
			}
		}
		if (t - rt.sim_start > (int64_t)cfg.sim_timeout * 1000) {
			sm_fail("SIM not ready (CPIN)");
		} else {
			rt.sm_next = t + 1000;
		}
		break;
	case ST_ATINIT:
		if (!usb.netif[0] && modem.drv->usb_fix && !rt.fix_done) {
			WARN("no netdev: applying '%s'", modem.drv->usb_fix);
			at_exec(at_fd, modem.drv->usb_fix, 10000, r, sizeof r);
			rt.fix_done = 1;
			rt.state = ST_OFF;
			rt.sm_next = t;
			break;
		}
		if (bu_i < bu.n) {
			int rc = at_exec(at_fd, bu.cmd[bu_i], cfg.at_timeout * 1000, r,
							 sizeof r);
			if (rc != 0) {
				if (bu.crit[bu_i]) {
					char m[320];
					snprintf(m, sizeof m, "AT init failed: %s", bu.cmd[bu_i]);
					sm_fail(m);
					break;
				}
				WARN("non-critical AT rc=%d: %s", rc, bu.cmd[bu_i]);
			}
			bu_i++;
			rt.sm_next = t + 20;
		} else {
			rt.reg_start = t;
			rt.state = ST_WAIT_REG;
			rt.sm_next = t;
		}
		break;
	case ST_WAIT_REG:
		if (reg_check()) {
			INFO("registered on network");
			rt.state = ST_NETUP;
			rt.sm_next = t;
		} else if (t - rt.reg_start > (int64_t)cfg.reg_timeout * 1000) {
			sm_fail("no network registration");
		} else {
			rt.sm_next = t + 2000;
		}
		break;
	case ST_NETUP: /* rename + link up ДО диала */
		usb_find();
		net_prepare();
		rt.state = ST_DIAL;
		rt.sm_next = t + 200;
		break;
	case ST_DIAL:
		if (dl_i < dl.n) {
			int rc = at_exec(at_fd, dl.cmd[dl_i], 30000, r, sizeof r);
			if (rc != 0) {
				WARN("dial rc=%d: %s", rc, dl.cmd[dl_i]);
			}
			dl_i++;
			rt.sm_next = t + 150;
		} else {
			rt.state = ST_DHCP;
			rt.sm_next = t + 300;
		}
		break;
	case ST_DHCP:
		net_dhcp();
		rt.ip_start = t;
		rt.state = ST_WAIT_IP;
		rt.sm_next = t + 1000;
		break;
	case ST_WAIT_IP:
		if (rt.ifname[0] && if_ipv4(rt.ifname, rt.ip, sizeof rt.ip) > 0) {
			go_online();
		} else if (t - rt.ip_start > (int64_t)cfg.ip_timeout * 1000) {
			log_netdiag();
			sm_fail("no IP on RNDIS interface (DHCP timeout)");
		} else {
			rt.sm_next = t + 500;
		}
		break;
	case ST_ONLINE:
		rt.sm_next = t + 1000;
		if (!if_nametoindex(rt.ifname)) {
			sm_fail("RNDIS netdev disappeared");
			break;
		}
		if (!if_ipv4(rt.ifname, rt.ip, sizeof rt.ip)) {
			sm_fail("IP address lost");
			break;
		}
		if (urc.link_down) {
			urc.link_down = 0;
			WARN("modem reported PDP deactivation");
		}
		break;
	case ST_BACKOFF:
		if (t >= rt.backoff_until) {
			rt.state = ST_OFF;
			rt.sm_next = t;
		} else {
			rt.sm_next = t + 200;
		}
		break;
	}
}

static void on_probe_result(int ok)
{
	mon_t *m = curmon();
	pr.cycles++;
	if (ok) {
		pr.ok_cycles++;
	}
	pr.last_ok = ok;
	if (ok) {
		rt.fails = 0;
		rt.level = 0;
		if (now_ms() - rt.online_since > 300000) {
			rt.backoff[rt.sim] = 0;
		}
		return;
	}
	rt.fails++;
	WARN("internet check FAILED (%d/%d) sim=%s icmp=%d tcp=%d", rt.fails,
		 m->fail_switch, cur()->name, pr.n_ok_i, pr.n_ok_t);
	if (rt.trial) {
		rt.trial = 0;
		sim_block(rt.sim);
		select_sim(rt.fallback, "trial: no internet");
		return;
	}
	if (rt.fails >= m->fail_switch) {
		int k = pick_sim();
		if (k >= 0) {
			sim_block(rt.sim);
			select_sim(k, "monitor: switch SIM");
			return;
		}
	}
	if (rt.fails >= m->fail_reset && rt.level < 2) {
		rt.level = 2;
		WARN("escalation: modem RESET");
		rt.state = ST_OFF;
		rt.sm_next = now_ms();
		return;
	}
	if (rt.fails >= m->fail_redial && rt.level < 1) {
		rt.level = 1;
		WARN("escalation: RE-DIAL");
		script_t hu;
		sc_reset(&hu);
		modem.drv->hang(&hu, cur());
		char rr[512];
		for (int i = 0; i < hu.n; i++) {
			if (at_fd >= 0) {
				at_exec(at_fd, hu.cmd[i], 15000, rr, sizeof rr);
			}
		}
		net_down();
		sc_reset(&dl);
		modem.drv->dial(&dl, cur());
		dl_i = 0;
		rt.state = ST_DIAL;
		rt.sm_next = now_ms();
		return;
	}
}

static void revert_check(void)
{
	if (!cfg.revert_interval || cfg.n_sim < 2 || rt.state != ST_ONLINE) {
		return;
	}
	int64_t t = now_ms();
	if (t < rt.next_revert) {
		return;
	}
	rt.next_revert = t + (int64_t)cfg.revert_interval * 1000;
	int best = best_sim();
	if (best < 0 || best == rt.sim || rt.blocked[best] > t) {
		return;
	}
	unsigned long long rx = if_stat(rt.ifname, "rx_bytes"),
					   tx = if_stat(rt.ifname, "tx_bytes");
	unsigned long long kb = (rx - rt.rev_rx + tx - rt.rev_tx) / 1024;
	rt.rev_rx = rx;
	rt.rev_tx = tx;
	if (cfg.revert_idle_kb && kb > (unsigned)cfg.revert_idle_kb) {
		INFO("revert postponed: %llu KB traffic", kb);
		return;
	}
	INFO("revert trial: %s -> %s", cur()->name, cfg.sim[best].name);
	rt.trial = 1;
	rt.fallback = rt.sim;
	select_sim(best, "revert to higher priority");
}

/* ============================ control ============================ */
static int ctrl_addr(struct sockaddr_un *sa)
{
	memset(sa, 0, sizeof *sa);
	sa->sun_family = AF_UNIX;
	size_t l = strlen(cfg.ctrl_sock);
	if (l >= sizeof sa->sun_path) {
		ERR("ctrl_sock too long (%zu >= %zu)", l, sizeof sa->sun_path);
		return -1;
	}
	memcpy(sa->sun_path, cfg.ctrl_sock, l + 1);
	return 0;
}

static void ctrl_init(void)
{
	ctrl_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (ctrl_fd < 0) {
		return;
	}
	struct sockaddr_un sa;
	if (ctrl_addr(&sa) < 0) {
		close(ctrl_fd);
		ctrl_fd = -1;
		return;
	}
	unlink(cfg.ctrl_sock);
	if (bind(ctrl_fd, (void *)&sa, sizeof sa) < 0 || listen(ctrl_fd, 8) < 0) {
		ERR("ctrl socket %s: %s", cfg.ctrl_sock, strerror(errno));
		close(ctrl_fd);
		ctrl_fd = -1;
		return;
	}
	chmod(cfg.ctrl_sock, 0600);
}

static void sms_list_json(char *b, size_t n, const char *folder, int limit,
						  int offset)
{
	size_t p = 0;
	p = jl(b, n, p, "{\"messages\":[");
	int first = 1, skipped = 0, cnt = 0;
	for (int i = SMS_MAX - 1; i >= 0; i--) {
		sms_msg_t *m = &sms_db[i];
		if (!m->used || m->midx) {
			continue;
		}
		if (folder && folder[0] && strcmp(folder, "all")) {
			if (!strcmp(folder, "in") && m->dir != 0) {
				continue;
			}
			if (!strcmp(folder, "out") && m->dir != 1) {
				continue;
			}
			if (!strcmp(folder, "unread") && m->read) {
				continue;
			}
		}
		if (skipped < offset) {
			skipped++;
			continue;
		}
		if (limit > 0 && cnt >= limit) {
			break;
		}
		char e1[128], e2[SMS_TEXT * 2], e3[64], e4[64];
		jesc(e1, sizeof e1, m->peer);
		jesc(e2, sizeof e2, m->text);
		jesc(e3, sizeof e3, m->ts);
		jesc(e4, sizeof e4, m->sim);
		p = jl(b, n, p,
			   "%s{\"id\":%d,\"dir\":\"%s\",\"peer\":\"%s\",\"text\":\"%s\","
			   "\"ts\":\"%s\",\"read\":%d,\"parts\":%d,\"sim\":\"%s\"}",
			   first ? "" : ",", m->id, m->dir ? "out" : "in", e1, e2, e3,
			   m->read, m->parts, e4);
		first = 0;
		cnt++;
	}
	p = jl(b, n, p, "],\"count\":%d,\"sms_ready\":%d}\n", cnt, sms_ready);
	(void)p;
}

static void sms_outbox_json(char *b, size_t n)
{
	size_t p = 0;
	p = jl(b, n, p, "{\"jobs\":[");
	int first = 1;
	for (int i = 0; i < SMS_JOBS; i++) {
		sms_job_t *j = &sms_jobs[i];
		if (!j->used) {
			continue;
		}
		char e1[128], e2[256], e3[SMS_TEXT * 2];
		jesc(e1, sizeof e1, j->to);
		jesc(e2, sizeof e2, j->err);
		jesc(e3, sizeof e3, j->text);
		p = jl(b, n, p,
			   "%s{\"id\":%d,\"state\":\"%s\",\"to\":\"%s\",\"text\":\"%s\","
			   "\"parts\":%d,\"done\":%d,\"mr\":%d,\"error\":\"%s\",\"sim\":\"%"
			   "s\"}",
			   first ? "" : ",", j->id,
			   j->state == 0   ? "queued"
			   : j->state == 1 ? "sending"
			   : j->state == 2 ? "sent"
							   : "failed",
			   e1, e3, j->parts, j->done, j->mr, e2, j->sim);
		first = 0;
	}
	p = jl(b, n, p, "]}\n");
	(void)p;
}

static int sms_find(int id)
{
	for (int i = 0; i < SMS_MAX; i++) {
		if (sms_db[i].used && !sms_db[i].midx && sms_db[i].id == id) {
			return i;
		}
	}
	return -1;
}

/* обработка одного запроса; ответ в out */
static void ctrl_request(const char *req, char *out, size_t on)
{
	out[0] = 0;
	char cmd[64] = "", arg1[512] = "", arg2[SMS_TEXT] = "";
	int i1 = -1, i2 = -1;
	if (req[0] == '{') {
		struct blob_buf bb;
		memset(&bb, 0, sizeof bb);
		blob_buf_init(&bb, 0);
		if (!blobmsg_add_json_from_string(&bb, req)) {
			snprintf(out, on, "{\"error\":\"bad json\"}\n");
			blob_buf_free(&bb);
			return;
		}
		struct blob_attr *tb[6];
		static const struct blobmsg_policy pol[] = {
			{.name = "cmd", .type = BLOBMSG_TYPE_STRING},
			{.name = "arg", .type = BLOBMSG_TYPE_STRING},
			{.name = "to", .type = BLOBMSG_TYPE_STRING},
			{.name = "text", .type = BLOBMSG_TYPE_STRING},
			{.name = "id", .type = BLOBMSG_TYPE_INT32},
			{.name = "limit", .type = BLOBMSG_TYPE_INT32},
		};
		blobmsg_parse(pol, 6, tb, blob_data(bb.head), blob_len(bb.head));
		if (tb[0]) {
			str_copy(cmd, sizeof cmd, blobmsg_get_string(tb[0]), "cmd");
		}
		if (tb[1]) {
			str_copy(arg1, sizeof arg1, blobmsg_get_string(tb[1]), "arg");
		}
		if (tb[2]) {
			str_copy(arg1, sizeof arg1, blobmsg_get_string(tb[2]), "to");
		}
		if (tb[3]) {
			str_copy(arg2, sizeof arg2, blobmsg_get_string(tb[3]), "text");
		}
		if (tb[4]) {
			i1 = (int)blobmsg_get_u32(tb[4]);
		}
		if (tb[5]) {
			i2 = (int)blobmsg_get_u32(tb[5]);
		}
		blob_buf_free(&bb);
		if (!strcmp(cmd, "switch") && tb[1]) { /* arg = sim id */
		}
	} else {
		/* старый строчный протокол */
		char tmp[CTRL_BUF];
		str_copy(tmp, sizeof tmp, req, "req");
		char *sp = strchr(tmp, ' ');
		if (sp) {
			*sp = 0;
			str_copy(arg1, sizeof arg1, sp + 1, "arg");
		}
		str_copy(cmd, sizeof cmd, tmp, "cmd");
		if (!strcmp(cmd, "at")) {
			str_copy(arg2, sizeof arg2, arg1, "at");
		}
	}

	if (!strcmp(cmd, "status")) {
		status_json(out, on);
		return;
	}
	if (!strcmp(cmd, "sims")) {
		size_t p = 0;
		p = jl(out, on, p, "{\"sims\":[");
		for (int i = 0; i < cfg.n_sim; i++) {
			char e[128];
			jesc(e, sizeof e, cfg.sim[i].name);
			p = jl(out, on, p,
				   "%s{\"id\":\"%s\",\"name\":\"%s\",\"priority\":%d,"
				   "\"enabled\":%d,\"active\":%d,\"present\":%d,\"blocked_"
				   "until\":%lld}",
				   i ? "," : "", cfg.sim[i].id, e, cfg.sim[i].priority,
				   cfg.sim[i].enabled, i == rt.sim, det_present(i),
				   (long long)rt.blocked[i]);
		}
		p = jl(out, on, p, "]}\n");
		(void)p;
		return;
	}
	if (!strcmp(cmd, "gpio")) {
		size_t p = 0;
		int first = 1;
		p = jl(out, on, p, "{\"gpio\":[");

		struct {
			const char *role, *spec;
			gpio_t *g;
		} ln[] = {
			{"reset", cfg.g_reset, &gp_reset},
			{"power", cfg.g_power, &gp_power},
			{"pwrkey", cfg.g_pwrkey, &gp_pwrkey},
		};

		for (int i = 0; i < 3; i++) {
			if (!ln[i].spec[0]) {
				continue;
			}
			p = jl(out, on, p,
				   "%s{\"role\":\"%s\",\"spec\":\"%s\",\"value\":%d}",
				   first ? "" : ",", ln[i].role, ln[i].spec, gpio_get(ln[i].g));
			first = 0;
		}
		for (int j = 0; j < gp_mux_n; j++) {
			p = jl(out, on, p,
				   "%s{\"role\":\"mux\",\"spec\":\"%s\",\"value\":%d}",
				   first ? "" : ",", gp_mux[j].spec, gpio_get(&gp_mux[j]));
			first = 0;
		}
		for (int i = 0; i < cfg.n_sim; i++) {
			if (det_idx[i] < 0) {
				continue;
			}
			char e[64];
			jesc(e, sizeof e, cfg.sim[i].id);
			p = jl(out, on, p,
				   "%s{\"role\":\"detect\",\"sim\":\"%s\",\"spec\":\"%s\","
				   "\"value\":%d,\"want\":%d,\"present\":%d}",
				   first ? "" : ",", e, cfg.sim[i].det_gpio,
				   gpio_get(&gp_det[det_idx[i]]), cfg.sim[i].det_level,
				   det_present(i));
			first = 0;
		}
		p = jl(out, on, p, "]}\n");
		(void)p;
		return;
	}
	if (!strcmp(cmd, "switch")) {
		int idx = -1;
		for (int i = 0; i < cfg.n_sim; i++) {
			if (!strcmp(cfg.sim[i].id, arg1) ||
				!strcmp(cfg.sim[i].name, arg1) || atoi(arg1) == i + 1) {
				idx = i;
				break;
			}
		}
		if (idx < 0) {
			snprintf(out, on, "{\"error\":\"unknown sim\"}\n");
			return;
		}
		rt.trial = 0;
		rt.blocked[idx] = 0;
		select_sim(idx, "manual");
		snprintf(out, on, "{\"ok\":true}\n");
		return;
	}
	if (!strcmp(cmd, "reset")) {
		rt.trial = 0;
		rt.prov_tries = 0;
		rt.state = ST_OFF;
		rt.sm_next = now_ms();
		snprintf(out, on, "{\"ok\":true}\n");
		return;
	}
	if (!strcmp(cmd, "redial")) {
		net_down();
		sc_reset(&dl);
		modem.drv->dial(&dl, cur());
		dl_i = 0;
		rt.state = ST_DIAL;
		rt.sm_next = now_ms();
		snprintf(out, on, "{\"ok\":true}\n");
		return;
	}
	if (!strcmp(cmd, "reload")) {
		load_config(0);
		status_table();
		snprintf(out, on,
				 "{\"ok\":true,\"note\":\"hw changes need restart\"}\n");
		return;
	}
	if (!strcmp(cmd, "loglevel")) {
		loglevel = atoi(arg1);
		snprintf(out, on, "{\"ok\":true}\n");
		return;
	}
	if (!strcmp(cmd, "at")) {
		const char *c = arg2[0] ? arg2 : arg1;
		int fd = (aux_fd >= 0) ? aux_fd : at_fd;
		if (atq_act || fd < 0) {
			snprintf(out, on, "{\"error\":\"AT busy\"}\n");
			return;
		}
		char r[AT_RESP];
		int rc = at_exec(fd, c, 10000, r, sizeof r);
		char e[AT_RESP * 2];
		jesc(e, sizeof e, r);
		snprintf(out, on, "{\"rc\":%d,\"response\":\"%s\"}\n", rc, e);
		return;
	}
	if (!strcmp(cmd, "sms_list")) {
		sms_list_json(out, on, arg1, i2 > 0 ? i2 : 50, 0);
		return;
	}
	if (!strcmp(cmd, "sms_outbox")) {
		sms_outbox_json(out, on);
		return;
	}
	if (!strcmp(cmd, "sms_send")) {
		int id = sms_send(arg1, arg2);
		if (id > 0) {
			snprintf(out, on, "{\"queued\":true,\"job\":%d}\n", id);
		} else {
			snprintf(
				out, on,
				"{\"error\":\"send failed\",\"code\":%d,\"sms_ready\":%d}\n",
				id, sms_ready);
		}
		return;
	}
	if (!strcmp(cmd, "sms_sync")) {
		sms_cmti_flag = 1;
		snprintf(out, on, "{\"ok\":true}\n");
		return;
	}
	if (!strcmp(cmd, "sms_mark")) {
		int i = sms_find(i1);
		if (i < 0) {
			snprintf(out, on, "{\"error\":\"not found\"}\n");
			return;
		}
		sms_db[i].read = 1;
		sms_spool_save();
		snprintf(out, on, "{\"ok\":true}\n");
		return;
	}
	if (!strcmp(cmd, "sms_delete")) {
		int i = sms_find(i1);
		if (i < 0) {
			snprintf(out, on, "{\"error\":\"not found\"}\n");
			return;
		}
		sms_db[i].used = 0;
		sms_spool_save();
		snprintf(out, on, "{\"ok\":true}\n");
		return;
	}
	snprintf(
		out, on,
		"{\"error\":\"unknown cmd\",\"cmds\":[\"status\",\"sims\",\"gpio\","
		"\"switch\",\"reset\",\"redial\",\"reload\",\"loglevel\",\"at\","
		"\"sms_list\",\"sms_send\",\"sms_outbox\",\"sms_sync\",\"sms_mark\","
		"\"sms_delete\"]}\n");
}

static void ctrl_handle(void)
{
	int c = accept4(ctrl_fd, NULL, NULL, SOCK_CLOEXEC);
	if (c < 0) {
		return;
	}
	char *req = calloc(1, CTRL_BUF);
	char *out = malloc(JSON_SZ);
	if (!req || !out) {
		free(req);
		free(out);
		close(c);
		return;
	}
	size_t rl = 0;
	int64_t end = now_ms() + 800;
	while (now_ms() < end && rl + 1 < CTRL_BUF) {
		struct pollfd p = {c, POLLIN, 0};
		if (poll(&p, 1, 150) <= 0) {
			if (rl) {
				break;
			} else {
				continue;
			}
		}
		int r = read(c, req + rl, CTRL_BUF - 1 - rl);
		if (r <= 0) {
			break;
		}
		rl += (size_t)r;
		req[rl] = 0;
		if (memchr(req, '\n', rl)) {
			break;
		}
	}
	char *nl = strpbrk(req, "\r\n");
	if (nl) {
		*nl = 0;
	}
	if (req[0]) {
		ctrl_request(req, out, JSON_SZ);
	} else {
		snprintf(out, JSON_SZ, "{\"error\":\"empty request\"}\n");
	}
	size_t l = strlen(out), off = 0;
	while (off < l) {
		ssize_t w = write(c, out + off, l - off);
		if (w <= 0) {
			break;
		}
		off += (size_t)w;
	}
	free(req);
	free(out);
	close(c);
}

static int ctrl_client(const char *cmd)
{
	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	struct sockaddr_un sa;
	if (ctrl_addr(&sa) < 0) {
		close(fd);
		return 1;
	}
	if (connect(fd, (void *)&sa, sizeof sa) < 0) {
		fprintf(stderr, "connect %s: %s\n", cfg.ctrl_sock, strerror(errno));
		close(fd);
		return 1;
	}
	char *buf = NULL;
	size_t len = 0;
	if (!strcmp(cmd, "-")) {
		buf = malloc(CTRL_BUF);
		if (!buf) {
			close(fd);
			return 1;
		}
		len = fread(buf, 1, CTRL_BUF - 2, stdin);
		buf[len] = 0;
		char *nl = strpbrk(buf, "\r\n");
		if (nl) {
			*nl = 0;
		}
	} else {
		buf = strdup(cmd);
		len = strlen(buf);
	}
	if (write(fd, buf, len) < 0) {
	}
	if (write(fd, "\n", 1) < 0) {
	}
	free(buf);
	char b[8192];
	int r;
	while ((r = read(fd, b, sizeof b)) > 0) {
		if (write(1, b, r) < 0) {
			break;
		}
	}
	close(fd);
	return 0;
}

/* ============================== main ============================== */
static void sig_init(void)
{
	sigset_t m;
	sigemptyset(&m);
	sigaddset(&m, SIGTERM);
	sigaddset(&m, SIGINT);
	sigaddset(&m, SIGHUP);
	sigaddset(&m, SIGCHLD);
	sigprocmask(SIG_BLOCK, &m, NULL);
	sig_fd = signalfd(-1, &m, SFD_NONBLOCK | SFD_CLOEXEC);
	signal(SIGPIPE, SIG_IGN);
}

static void usage(const char *p)
{
	fprintf(stderr,
			"modemd — dual-SIM LTE manager\n"
			"  %s [-f] [-d 0..7] [-T] [-A 'AT+CMD'] [-C 'cmd'|'-' ]\n"
			"    -f  foreground (procd)\n"
			"    -T  discovery test, no modem reset\n"
			"    -A  one-shot AT (daemon must be stopped)\n"
			"    -C  control request; '-' = read JSON from stdin\n",
			p);
}

int main(int argc, char **argv)
{
	int test = 0, opt;
	const char *client = NULL, *atcmd = NULL;

	cfg_defaults();

	while ((opt = getopt(argc, argv, "fd:TA:C:h")) != -1) {
		switch (opt) {
		case 'f':
			fg = 1;
			break;
		case 'd':
			loglevel = atoi(optarg);
			break;
		case 'T':
			test = 1;
			fg = 1;
			break;
		case 'A':
			atcmd = optarg;
			fg = 1;
			break;
		case 'C':
			client = optarg;
			break;
		default:
			usage(argv[0]);
			return 1;
		}
	}

	load_config(1);

	if (client) {
		return ctrl_client(client);
	}

	if (atcmd) {
		usb_find();

		if (!usb.present) {
			fprintf(stderr, "modem not on USB\n");
			return 1;
		}

		if (ports_probe() < 0) {
			fprintf(stderr, "no AT port\n");
			return 1;
		}

		char r[AT_RESP];
		int rc = at_exec(at_fd, atcmd, 20000, r, sizeof r);
		printf("rc=%d\n%s\n", rc, r);
		ports_close();

		return rc == 0 ? 0 : 1;
	}

	openlog("modemd", LOG_PID, LOG_DAEMON);
	if (!fg) {
		pid_t p = fork();
		if (p > 0) {
			return 0;
		}

		if (p < 0) {
			return 1;
		}

		setsid();
		int fd = open("/dev/null", O_RDWR);
		if (fd >= 0) {
			dup2(fd, 0);
			dup2(fd, 1);
			dup2(fd, 2);
			if (fd > 2) {
				close(fd);
			}
		}
	}

	mkdir("/tmp/modemd", 0755);
	if (test) {
		usb_find();
		printf("usb: present=%d name=%s vid=%s pid=%s netif=%s\n", usb.present, usb.name, usb.vid, usb.pid, usb.netif);

		det_init();
		det_setup();
		det_poll(1);

		for (int i = 0; i < cfg.n_sim; i++) {
			printf("sim %s: mux=%s(%d) detect=%s level=%d present=%d\n",
				   cfg.sim[i].id, cfg.sim[i].gpio, cfg.sim[i].gpio_val,
				   cfg.sim[i].det_gpio[0] ? cfg.sim[i].det_gpio : "-",
				   cfg.sim[i].det_level, det_present(i));
		}

		for (int i = 0; i < usb.n_tty; i++) {
			char r[512], model[256] = "";
			int fd = tty_open(usb.tty[i].name);
			int rc = fd >= 0 ? at_exec(fd, "AT", 800, r, sizeof r) : -3;
			if (rc == 0) {
				at_exec(fd, "AT+CGMM", 800, model, sizeof model);
			}

			printf("  %-9s if=%d AT=%s %s\n", usb.tty[i].name, usb.tty[i].ifnum, rc == 0 ? "yes" : "no", model);
			if (fd >= 0) {
				close(fd);
			}
		}

		for (int i = 0; i < gp_det_n; i++) {
			gpio_close(&gp_det[i]);
		}

		return 0;
	}

	if (gpio_init(&gp_reset, cfg.g_reset, !cfg.reset_level) < 0) {
		return 1;
	}
	if (gpio_init(&gp_power, cfg.g_power, !cfg.power_level) < 0) {
		return 1;
	}
	if (gpio_init(&gp_pwrkey, cfg.g_pwrkey, !cfg.pwrkey_level) < 0) {
		return 1;
	}

	if (mux_setup() < 0) {
		return 1;
	}

	det_init();
	if (det_setup() < 0) {
		return 1;
	}

	det_poll(1);
	nl_ev_init();
	sig_init();
	ctrl_init();
	probe_init();
	status_table();
	sms_spool_load();

	if (cfg.watchdog) {
		wd_fd = open("/dev/watchdog", O_WRONLY | O_CLOEXEC);
		if (wd_fd >= 0) {
			int to = 30;
			ioctl(wd_fd, WDIOC_SETTIMEOUT, &to);
		} else {
			WARN("watchdog unavailable: %s", strerror(errno));
		}
	}

	int first = best_sim();
	if (first < 0) {
		first = first_enabled();
		if (first < 0) {
			ERR("no enabled SIM");
			return 1;
		}

		WARN("no SIM present (check detect_level/wiring), waiting");
		rt.sim = first;
		rt.state = ST_BACKOFF;
		rt.backoff_until = now_ms() + 2000;
		rt.sm_next = now_ms() + 2000;
	} else {
		rt.sim = first;
		rt.state = ST_OFF;
		rt.sm_next = now_ms();
	}

	rt.next_status = now_ms() + 2000;
	INFO("modemd started: %d SIM, usb=%s netif=%s/%s driver=%s sms=%d",
		 cfg.n_sim, cfg.usbpath[0] ? cfg.usbpath : "(vid/pid)", cfg.netif,
		 cfg.netmode, cfg.modem, cfg.sms_enable);

	int64_t wd_next = 0;
	while (!stop_req) {
		struct pollfd pf[8 + MAX_TGT];
		int n = 0, i_sig = -1, i_nl = -1, i_ctrl = -1, i_at = -1, i_aux = -1, i_icmp = -1, i_tcp[MAX_TGT];

		for (int i = 0; i < MAX_TGT; i++) {
			i_tcp[i] = -1;
		}

		if (sig_fd >= 0) {
			i_sig = n;
			pf[n++] = (struct pollfd){sig_fd, POLLIN, 0};
		}

		if (nl_ev >= 0) {
			i_nl = n;
			pf[n++] = (struct pollfd){nl_ev, POLLIN, 0};
		}

		if (ctrl_fd >= 0) {
			i_ctrl = n;
			pf[n++] = (struct pollfd){ctrl_fd, POLLIN, 0};
		}

		if (at_fd >= 0 && aux_fd < 0) {
			i_at = n;
			pf[n++] = (struct pollfd){at_fd, POLLIN, 0};
		}

		if (aux_fd >= 0 && !atq_act) {
			i_aux = n;
			pf[n++] = (struct pollfd){aux_fd, POLLIN, 0};
		}

		if (pr.active && pr.fd >= 0) {
			i_icmp = n;
			pf[n++] = (struct pollfd){pr.fd, POLLIN, 0};
		}

		if (pr.active) {
			for (int i = 0; i < curmon()->n_tcp; i++) {
				if (pr.tc[i].fd >= 0) {
					i_tcp[i] = n;
					pf[n++] = (struct pollfd){pr.tc[i].fd, POLLIN | POLLOUT, 0};
				}
			}
		}

		int64_t t = now_ms(), next = rt.sm_next;
		if (atq_head || atq_act) {
			next = t;
		}

		if (rt.state == ST_ONLINE) {
			int64_t np = pr.active ? pr.deadline : rt.next_probe;
			if (np < next) {
				next = np;
			}

			if (rt.next_status < next) {
				next = rt.next_status;
			}

			if (rt.next_revert && rt.next_revert < next) {
				next = rt.next_revert;
			}

			if (rt.next_sms < next) {
				next = rt.next_sms;
			}
		}

		int to = (int)(next - t);
		if (to < 0) {
			to = 0;
		}

		if (to > 200) {
			to = 200;
		}

		int rv = poll(pf, n, to);
		if (rv < 0 && errno != EINTR) {
			ERR("poll: %s", strerror(errno));
			msleep(100);
		}

		if (i_sig >= 0 && (pf[i_sig].revents & POLLIN)) {
			struct signalfd_siginfo si;
			while (read(sig_fd, &si, sizeof si) == (int)sizeof si) {
				if (si.ssi_signo == SIGTERM || si.ssi_signo == SIGINT) {
					stop_req = 1;
				} else if (si.ssi_signo == SIGHUP) {
					INFO("SIGHUP: reload");
					load_config(0);
					status_table();
				} else if (si.ssi_signo == SIGCHLD) {
					int st;
					if (dhcp_pid > 0 &&
						waitpid(dhcp_pid, &st, WNOHANG) == dhcp_pid) {
						WARN("udhcpc exited");
						dhcp_pid = 0;
					}

					while (waitpid(-1, &st, WNOHANG) > 0) {
					}
				}
			}
		}

		if (i_nl >= 0 && (pf[i_nl].revents & POLLIN)) {
			char b[4096];
			while (recv(nl_ev, b, sizeof b, 0) > 0) {
			}
		}

		if (i_ctrl >= 0 && (pf[i_ctrl].revents & POLLIN)) {
			ctrl_handle();
		}

		if (i_at >= 0 && (pf[i_at].revents & POLLIN)) {
			at_drain(at_fd);
		}

		if (i_aux >= 0 && (pf[i_aux].revents & POLLIN)) {
			at_drain(aux_fd);
		}

		if (i_icmp >= 0 && (pf[i_icmp].revents & POLLIN)) {
			icmp_recv();
		}

		if (pr.active) {
			for (int i = 0; i < curmon()->n_tcp; i++) {
				if (i_tcp[i] >= 0 && pf[i_tcp[i]].revents) {
					tcp_progress(i, pf[i_tcp[i]].revents, curmon());
				}
			}
		}

		det_poll(0);

		int svc = (aux_fd >= 0) ? aux_fd : ((at_fd >= 0 && (rt.state == ST_ONLINE || rt.state == ST_BACKOFF)) ? at_fd : -1);

		atq_poll(svc);

		t = now_ms();
		if (t >= rt.sm_next && !(aux_fd < 0 && atq_act)) {
			sm_step();
		}

		if (rt.state == ST_ONLINE) {
			if (curmon()->mon_enable) {
				if (pr.active && t >= pr.deadline) {
					int ok = probe_eval(curmon());
					probe_close_tcp();

					pr.active = 0;
					rt.next_probe = pr.started + (int64_t)curmon()->interval * 1000;
					on_probe_result(ok);
				} else if (!pr.active && t >= rt.next_probe) {
					probe_start(rt.ifname, curmon());
				}
			}

			if (t >= rt.next_status) {
				status_tick();
				int per = curmon()->status_interval * 1000 / (n_stq ? n_stq : 1);
				rt.next_status = t + (per < 150 ? 150 : per);
			}

			if (t >= rt.next_sms) {
				sms_tick();
				rt.next_sms = t + 2000;
			}
			revert_check();
		}

		if (wd_fd >= 0 && t >= wd_next) {
			if (write(wd_fd, "1", 1) < 0) {
			}

			wd_next = t + 5000;
		}
	}

	INFO("shutting down");
	atq_flush(-ECANCELED);
	net_down();
	ports_close();

	if (!cfg.keep_on_exit) {
		hw_off();
	}

	gpio_close(&gp_reset);
	gpio_close(&gp_power);
	gpio_close(&gp_pwrkey);

	for (int i = 0; i < gp_mux_n; i++) {
		gpio_close(&gp_mux[i]);
	}
	for (int i = 0; i < gp_det_n; i++) {
		gpio_close(&gp_det[i]);
	}

	if (wd_fd >= 0) {
		if (write(wd_fd, "V", 1) < 0) {
		}
		close(wd_fd);
	}

	unlink(cfg.ctrl_sock);
	sms_spool_save();
	status_write();

	return 0;
}
