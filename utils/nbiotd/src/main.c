/* main.c - configuration, modem FSM, bridge, ubus API, event loop */
#include "nbiotd.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <libubox/blobmsg.h>
#include <libubox/ulog.h>
#include <libubus.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <uci.h>
#include <unistd.h>

struct cfg cfg;
struct state S;
char logring[LOG_N][160];
int log_head, log_cnt;

static struct ubus_context *ubus;
static struct uci_context *uc;
static struct uci_package *upkg;
static struct uloop_timeout ub_t;

/* ------------------------------------------------------------------ */
/* Logging / FSM helpers                                               */
/* ------------------------------------------------------------------ */

void logmsg(int prio, const char *fmt, ...)
{
	char b[160];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(b, sizeof b, fmt, ap);
	va_end(ap);
	ulog(prio, "%s\n", b);
	snprintf(logring[log_head], sizeof logring[0], "%ld %s", (long)time(NULL),
			 b);
	log_head = (log_head + 1) % LOG_N;
	if (log_cnt < LOG_N) {
		log_cnt++;
	}
}

static const char *stn[] = {"off",		"reset_assert", "reset_release",
							"boot",		"at_sync",		"init",
							"register", "get_ip",		"wait_host",
							"connect",	"online",		"backoff"};

const char *st_name(int s)
{
	return (s >= 0 && s <= ST_BACKOFF) ? stn[s] : "?";
}

void fsm_goto(int st, int ms)
{
	S.st = st;
	uloop_timeout_set(&S.t_fsm, ms);
}

/* Restart the socket open sequence from step 0 */
static void open_restart(int ms)
{
	S.ostep = 0;
	S.open_at = time(NULL);
	fsm_goto(ST_OPEN, ms);
}

/* ------------------------------------------------------------------ */
/* Configuration: one UCI package, kept loaded so we can commit        */
/* ------------------------------------------------------------------ */

static const char *uget(struct uci_section *s, const char *o)
{
	struct uci_option *op = uci_lookup_option(uc, s, o);
	return (op && op->type == UCI_TYPE_STRING) ? op->v.string : NULL;
}

#define US(dst, key)                                                           \
	do {                                                                       \
		const char *_v = uget(s, key);                                         \
		if (_v)                                                                \
			snprintf(dst, sizeof dst, "%s", _v);                               \
	} while (0)
#define UI(dst, key)                                                           \
	do {                                                                       \
		const char *_v = uget(s, key);                                         \
		if (_v)                                                                \
			dst = atoi(_v);                                                    \
	} while (0)

static void cfg_defaults(void)
{
	memset(&cfg, 0, sizeof cfg);
	cfg.enabled = 1;
	cfg.baud = 115200;
	cfg.reset_ms = 250;
	cfg.boot_ms = 3000;
	cfg.sock_id = 0;
	cfg.chunk = 128;
	cfg.allow_at = 1;
	cfg.at_log = 1;
	cfg.pdp_cid = 0;
	cfg.port = 9600;
	cfg.lport = 5000;
	cfg.sbaud = 9600;
	cfg.sbits = 8;
	cfg.sstop = 1;
	cfg.reg_tmo = 180;
	cfg.ka = 30;
	cfg.discard_idle = 1;
	cfg.dns_local = 1;
	cfg.recv_hex_field = -1;
	cfg.status_ok = 3;
	strcpy(cfg.flow, "none");
	strcpy(cfg.mode, "tcp");
	strcpy(cfg.laddr, "127.0.0.1");
	strcpy(cfg.spar, "none");
	strcpy(cfg.sflow, "none");
	strcpy(cfg.profile, "generic");
	strcpy(cfg.reg_cmd, "AT+CEREG?");
	strcpy(cfg.reg_pfx, "+CEREG:");
	strcpy(cfg.ip_cmd, "AT+CGPADDR=%c");
	strcpy(cfg.ip_pfx, "+CGPADDR: %c,");
	strcpy(cfg.sig_cmd, "AT+CESQ");
	strcpy(cfg.send_ok, "OK");
	strcpy(cfg.send_mode, "prompt_raw");
	strcpy(cfg.recv_mode, "len_raw");
}

static void cfg_load(void)
{
	for (int i = 0; i < cfg.n_init; i++) {
		free(cfg.init[i]);
	}
	cfg_defaults();

	if (upkg) {
		uci_unload(uc, upkg);
		upkg = NULL;
	}
	if (uci_load(uc, "nbiotd", &upkg) != UCI_OK || !upkg) {
		ERR("cannot load /etc/config/nbiotd");
		return;
	}

	struct uci_section *s = uci_lookup_section(uc, upkg, "link");
	if (s) {
		UI(cfg.enabled, "enabled");
		US(cfg.host, "host");
		UI(cfg.port, "port");
		US(cfg.apn, "apn");
		US(cfg.user, "user");
		US(cfg.pass, "pass");
		UI(cfg.dns_local, "dns_local");
		US(cfg.mode, "mode");
		US(cfg.laddr, "listen_addr");
		UI(cfg.lport, "listen_port");
		UI(cfg.discard_idle, "discard_idle");
		US(cfg.sdev, "serial_device");
		UI(cfg.sbaud, "serial_baud");
		UI(cfg.sbits, "serial_bits");
		UI(cfg.sstop, "serial_stop");
		US(cfg.spar, "serial_parity");
		US(cfg.sflow, "serial_flow");
		UI(cfg.hb, "heartbeat");
		US(cfg.hb_data, "hb_data");
		UI(cfg.hb_hex, "hb_hex");
		UI(cfg.ka, "keepalive");
		UI(cfg.reg_tmo, "reg_timeout");
	}

	s = uci_lookup_section(uc, upkg, "modem");
	if (s) {
		US(cfg.dev, "device");
		UI(cfg.baud, "baudrate");
		US(cfg.flow, "flow");
		US(cfg.gpio, "reset_gpio");
		UI(cfg.reset_low, "reset_low");
		UI(cfg.reset_ms, "reset_ms");
		UI(cfg.boot_ms, "boot_ms");
		US(cfg.reset_cmd, "reset_cmd");
		US(cfg.profile, "profile");
		UI(cfg.sock_id, "sock_id");
		UI(cfg.chunk, "chunk");
		UI(cfg.poll_ms, "poll_ms");
		UI(cfg.allow_at, "allow_at");
		UI(cfg.pdp_cid, "pdp_cid");
		UI(cfg.at_log, "at_log");
	}

	s = uci_lookup_section(uc, upkg, cfg.profile);
	if (s) {
		US(cfg.apn_cmd, "apn_cmd");
		US(cfg.reg_cmd, "reg_cmd");
		US(cfg.reg_pfx, "reg_pfx");
		US(cfg.ip_cmd, "ip_cmd");
		US(cfg.ip_pfx, "ip_pfx");
		US(cfg.sig_cmd, "sig_cmd");
		US(cfg.stats_cmd, "stats_cmd");
		US(cfg.vbat_cmd, "vbat_cmd");
		US(cfg.create_cmd, "create_cmd");
		US(cfg.create_pfx, "create_pfx");
		US(cfg.rxmode_cmd, "rxmode_cmd");
		US(cfg.connect_cmd, "connect_cmd");
		US(cfg.open_cmd, "open_cmd");
		US(cfg.open_urc, "open_urc");
		US(cfg.status_cmd, "status_cmd");
		US(cfg.status_pfx, "status_pfx");
		UI(cfg.status_ok, "status_ok");
		US(cfg.send_cmd, "send_cmd");
		US(cfg.send_ok, "send_ok");
		US(cfg.send_mode, "send_mode");
		US(cfg.recv_cmd, "recv_cmd");
		US(cfg.recv_pfx, "recv_pfx");
		US(cfg.recv_urc, "recv_urc");
		US(cfg.recv_hex_pfx, "recv_hex_pfx");
		US(cfg.recv_mode, "recv_mode");
		UI(cfg.recv_hex_field, "recv_hex_field");
		US(cfg.closed_urc, "closed_urc");
		US(cfg.close_cmd, "close_cmd");
		US(cfg.ka_cmd, "ka_cmd");
		UI(cfg.transparent, "transparent");

		struct uci_option *o = uci_lookup_option(uc, s, "init");
		if (o && o->type == UCI_TYPE_LIST) {
			struct uci_element *e;
			uci_foreach_element(&o->v.list, e)
			{
				if (cfg.n_init < 16) {
					cfg.init[cfg.n_init++] = strdup(e->name);
				}
			}
		}
	} else {
		ERR("AT profile '%s' not found", cfg.profile);
	}

	/* ip_pfx may contain %c; it is used as a literal prefix afterwards */
	{
		char t[64];
		expand(t, sizeof t, cfg.ip_pfx, "", 0, 0, NULL);
		snprintf(cfg.ip_pfx, sizeof cfg.ip_pfx, "%s", t);
	}

	if (cfg.chunk < 16) {
		cfg.chunk = 16;
	}
	if (cfg.chunk > AT_CHUNK_MAX) {
		cfg.chunk = AT_CHUNK_MAX;
	}
	if (cfg.poll_ms < 0) {
		cfg.poll_ms = 0;
	}
	if (cfg.reg_tmo < 30) {
		cfg.reg_tmo = 30;
	}
}

/* ------------------------------------------------------------------ */
/* Whitelisted writes from LuCI (hardware/profile never writable)      */
/* ------------------------------------------------------------------ */

struct odef {
	const char *n;
	char t; /* b=bool, i=int, s=string, e=enum */
	int a, b;
	const char *e;
};

static const struct odef odefs[] = {
	{"enabled", 'b', 0, 1, NULL},
	{"host", 's', 0, 127, NULL},
	{"port", 'i', 1, 65535, NULL},
	{"apn", 's', 0, 63, NULL},
	{"user", 's', 0, 31, NULL},
	{"pass", 's', 0, 31, NULL},
	{"dns_local", 'b', 0, 1, NULL},
	{"mode", 'e', 0, 0, "tcp serial"},
	{"listen_addr", 's', 0, 47, NULL},
	{"listen_port", 'i', 1, 65535, NULL},
	{"discard_idle", 'b', 0, 1, NULL},
	{"serial_device", 's', 0, 63, NULL},
	{"serial_baud", 'e', 0, 0,
	 "1200 2400 4800 9600 19200 38400 57600 115200 230400 460800 921600"},
	{"serial_bits", 'e', 0, 0, "7 8"},
	{"serial_parity", 'e', 0, 0, "none even odd"},
	{"serial_stop", 'e', 0, 0, "1 2"},
	{"heartbeat", 'i', 0, 3600, NULL},
	{"hb_data", 's', 0, 127, NULL},
	{"hb_hex", 'b', 0, 1, NULL},
	{"keepalive", 'i', 0, 3600, NULL},
	{"reg_timeout", 'i', 30, 600, NULL},
	{NULL, 0, 0, 0, NULL}};

static const struct odef *odef_find(const char *k)
{
	for (const struct odef *d = odefs; d->n; d++) {
		if (!strcmp(d->n, k)) {
			return d;
		}
	}
	return NULL;
}

/* Accept the usual boolean spellings, normalize to "0"/"1" */
static int bool_norm(const char *v, char *out, size_t sz)
{
	if (!strcmp(v, "1") || !strcasecmp(v, "true") || !strcasecmp(v, "on") ||
		!strcasecmp(v, "yes")) {
		snprintf(out, sz, "1");
		return 0;
	}
	if (!strcmp(v, "0") || !strcasecmp(v, "false") || !strcasecmp(v, "off") ||
		!strcasecmp(v, "no")) {
		snprintf(out, sz, "0");
		return 0;
	}
	return -1;
}

static void odef_normalize(const char *k, char *v, size_t sz)
{
	const struct odef *d = odef_find(k);

	if (d && d->t == 'b') {
		char tmp[4];
		if (!bool_norm(v, tmp, sizeof tmp)) {
			snprintf(v, sz, "%s", tmp);
		}
	}
}

/* Validate one option. Returns 1 if acceptable.
 * *skip=1 means "value not provided, ignore it".
 * On rejection *why points to a static reason string. */
static int odef_check(const char *k, const char *v, int *skip, const char **why)
{
	const struct odef *d = odef_find(k);

	*skip = 0;
	*why = "option not whitelisted";
	if (!d) {
		return 0;
	}

	/* Only characters that would break UCI quoting; spaces are allowed */
	if (strpbrk(v, "\r\n'\\")) {
		*why = "illegal characters (CR/LF/quote/backslash)";
		return 0;
	}

	/* Empty: meaningful for strings, "not provided" for the rest */
	if (!*v) {
		if (d->t != 's') {
			*skip = 1;
		}
		return 1;
	}

	switch (d->t) {
	case 'b': {
		char tmp[4];
		if (!bool_norm(v, tmp, sizeof tmp)) {
			return 1;
		}
		*why = "expected 0/1";
		return 0;
	}
	case 'i': {
		char *end;
		long x = strtol(v, &end, 10);
		if (*end || x < d->a || x > d->b) {
			*why = "integer out of range";
			return 0;
		}
		return 1;
	}
	case 's':
		if ((int)strlen(v) > d->b) {
			*why = "string too long";
			return 0;
		}
		if (!strcmp(k, "serial_device") && strncmp(v, "/dev/", 5)) {
			*why = "device path must start with /dev/";
			return 0;
		}
		if (!strcmp(k, "listen_addr")) {
			struct in_addr a;
			if (inet_pton(AF_INET, v, &a) != 1) {
				*why = "not an IPv4 address";
				return 0;
			}
		}
		return 1;
	case 'e': {
		char buf[128];
		char *sv = NULL;
		snprintf(buf, sizeof buf, "%s", d->e);
		for (char *t = strtok_r(buf, " ", &sv); t;
			 t = strtok_r(NULL, " ", &sv)) {
			if (!strcmp(t, v)) {
				return 1;
			}
		}
		*why = "value not in allowed list";
		return 0;
	}
	}
	*why = "internal error";
	return 0;
}

static int uci_put(const char *opt, const char *val)
{
	struct uci_ptr p;
	char path[128];
	int r;

	snprintf(path, sizeof path, "nbiotd.link.%s", opt);
	memset(&p, 0, sizeof p);
	r = uci_lookup_ptr(uc, &p, path,
					   true); /* NOTFOUND for a new option is fine */
	if (!p.p || !p.s) {
		ERR("uci_put: lookup %s failed (%d)", path, r);
		return -1;
	}
	p.value = val;
	if (uci_set(uc, &p) != UCI_OK) {
		ERR("uci_put: uci_set %s='%s' failed", path, val);
		return -1;
	}
	return 0;
}

static int attr_str(struct blob_attr *a, char *out, size_t sz)
{
	switch (blobmsg_type(a)) {
	case BLOBMSG_TYPE_STRING:
		snprintf(out, sz, "%s", blobmsg_get_string(a));
		return 0;
	case BLOBMSG_TYPE_INT32:
		snprintf(out, sz, "%u", blobmsg_get_u32(a));
		return 0;
	case BLOBMSG_TYPE_INT64:
		snprintf(out, sz, "%llu", (unsigned long long)blobmsg_get_u64(a));
		return 0;
	case BLOBMSG_TYPE_BOOL:
		snprintf(out, sz, "%d", blobmsg_get_u8(a) ? 1 : 0);
		return 0;
	default:
		return -1;
	}
}

enum { CFG_VALUES, CFG_DRYRUN, __CFG_MAX };
static const struct blobmsg_policy cfg_pol[__CFG_MAX] = {
	[CFG_VALUES] = {"values", BLOBMSG_TYPE_TABLE},
	[CFG_DRYRUN] = {"dry_run", BLOBMSG_TYPE_BOOL},
};

static int ub_cfg_set(struct ubus_context *c, struct ubus_object *o,
					  struct ubus_request_data *r, const char *m,
					  struct blob_attr *msg)
{
	struct blob_attr *tb[__CFG_MAX], *cur;
	unsigned rem;
	struct blob_buf b = {};
	const char *bad_key = NULL, *why = "";
	char bad_val[160] = "";
	int dry = 0, written = 0, skipped = 0;

	blob_buf_init(&b, 0);
	blobmsg_parse(cfg_pol, __CFG_MAX, tb, blob_data(msg), blob_len(msg));
	if (!tb[CFG_VALUES]) {
		blob_buf_free(&b);
		return UBUS_STATUS_INVALID_ARGUMENT;
	}

	/* Tolerate accidental double-wrap {"values":{"values":{...}}} */
	{
		struct blob_attr *inner;
		unsigned r2;
		int cnt = 0;
		blobmsg_for_each_attr(inner, tb[CFG_VALUES], r2) cnt++;
		if (cnt == 1) {
			blobmsg_for_each_attr(inner, tb[CFG_VALUES], r2)
			{
				if (blobmsg_name(inner) &&
					!strcmp(blobmsg_name(inner), "values") &&
					blobmsg_type(inner) == BLOBMSG_TYPE_TABLE) {
					tb[CFG_VALUES] = inner;
				}
			}
		}
	}

	if (tb[CFG_DRYRUN]) {
		dry = blobmsg_get_u8(tb[CFG_DRYRUN]) ? 1 : 0;
	}

	/* Pass 1: validate everything, write nothing */
	blobmsg_for_each_attr(cur, tb[CFG_VALUES], rem)
	{
		const char *k = blobmsg_name(cur);
		char v[160];
		int skip = 0;

		if (!k) {
			bad_key = "?";
			why = "unnamed attribute";
			goto bad;
		}
		if (attr_str(cur, v, sizeof v)) {
			bad_key = k;
			why = "unsupported value type";
			goto bad;
		}
		odef_normalize(k, v, sizeof v);
		if (!odef_check(k, v, &skip, &why)) {
			bad_key = k;
			snprintf(bad_val, sizeof bad_val, "%s", v);
			goto bad;
		}
		if (skip) {
			skipped++;
		}
	}

	if (dry) {
		blobmsg_add_u32(&b, "result", 0);
		blobmsg_add_u32(&b, "dry_run", 1);
		blobmsg_add_u32(&b, "skipped", skipped);
		goto out;
	}

	/* Pass 2: write and commit */
	blobmsg_for_each_attr(cur, tb[CFG_VALUES], rem)
	{
		const char *k = blobmsg_name(cur);
		char v[160];
		int skip = 0;
		const char *w = "";

		if (!k || attr_str(cur, v, sizeof v)) {
			continue;
		}
		odef_normalize(k, v, sizeof v);
		if (!odef_check(k, v, &skip, &w) || skip) {
			continue;
		}
		if (uci_put(k, v)) {
			bad_key = k;
			snprintf(bad_val, sizeof bad_val, "%s", v);
			why = "uci write failed (see logread)";
			goto bad;
		}
		written++;
	}

	if (!written) {
		blobmsg_add_u32(&b, "result", 0);
		blobmsg_add_u32(&b, "written", 0);
		blobmsg_add_u32(&b, "skipped", skipped);
		goto out;
	}

	if (!upkg || uci_commit(uc, &upkg, false) != UCI_OK) {
		blobmsg_add_u32(&b, "result", 1);
		blobmsg_add_string(&b, "error", "uci commit failed");
		ERR("config_set: uci commit failed");
		goto out;
	}

	S.reload = 1; /* applied by tick_cb */
	blobmsg_add_u32(&b, "result", 0);
	blobmsg_add_u32(&b, "written", written);
	blobmsg_add_u32(&b, "skipped", skipped);
	goto out;

bad: {
	char m2[224];
	snprintf(m2, sizeof m2, "%s: %s (value '%s')", bad_key ? bad_key : "?", why,
			 bad_val);
	blobmsg_add_u32(&b, "result", 1);
	blobmsg_add_string(&b, "error", m2);
	ERR("config_set rejected: %s", m2);
}
out:
	ubus_send_reply(c, r, b.head);
	blob_buf_free(&b);
	return 0;
}

/* ------------------------------------------------------------------ */
/* Port / link lifecycle                                               */
/* ------------------------------------------------------------------ */

static void modem_read(struct uloop_fd *u, unsigned ev);

static void modem_open(void)
{
	if (S.mfd >= 0) {
		return;
	}
	S.mfd = tty_open(cfg.dev, cfg.baud, cfg.flow, 8, "none", 1);
	if (S.mfd < 0) {
		return;
	}
	S.u_m.fd = S.mfd;
	S.u_m.cb = modem_read;
	uloop_fd_add(&S.u_m, ULOOP_READ);
}

void local_close(void)
{
	if (S.cfd >= 0) {
		uloop_fd_delete(&S.u_c);
		close(S.cfd);
		S.cfd = -1;
		S.peer[0] = 0;
		INF("local client closed");
	}
}

static void bridge_close(void)
{
	if (S.sfd >= 0) {
		uloop_fd_delete(&S.u_s);
		close(S.sfd);
		S.sfd = -1;
	}
	if (S.lfd >= 0) {
		uloop_fd_delete(&S.u_l);
		close(S.lfd);
		S.lfd = -1;
	}
}

static void close_all(void)
{
	at_flush();
	local_close();
	bridge_close();
	if (S.mfd >= 0) {
		uloop_fd_delete(&S.u_m);
		close(S.mfd);
		S.mfd = -1;
	}
	S.sock_up = S.send_busy = S.rx_pend = 0;
	S.fd = -1;
	S.ostep = 0;
	S.up.n = S.down.n = 0;
}

void link_down(const char *why)
{
	snprintf(S.err, sizeof S.err, "%s", why);
	ERR("link down: %s", why);
	S.sock_up = 0;
	S.reconns++;
	S.ka_done = 0;

	/* Close the socket using the fd the module assigned us */
	if (cfg.close_cmd[0] && S.mfd >= 0 && S.fd >= 0) {
		char c[128];
		expand(c, sizeof c, cfg.close_cmd, "", 0, 0, NULL);
		at_cmd(NULL, NULL, 5000, "%s", c);
	}
	S.fd = -1;

	/* Soft reconnect first, full modem reset after repeated failures */
	if (++S.link_fails < 3 && (S.reg == 1 || S.reg == 5)) {
		open_restart(1000);
	} else {
		fsm_goto(ST_BACKOFF, 0);
	}
}

/* ------------------------------------------------------------------ */
/* Bridge data path                                                    */
/* ------------------------------------------------------------------ */

static void local_read(struct uloop_fd *u, unsigned ev)
{
	uint8_t b[1024];
	size_t space = BUF_SZ - S.up.n;

	if (!space) {
		return;
	}
	ssize_t k = read(u->fd, b, space > sizeof b ? sizeof b : space);
	if (k > 0) {
		buf_put(&S.up, b, (size_t)k);
		pump();
		return;
	}
	if (k == 0 || (k < 0 && errno != EAGAIN && errno != EINTR)) {
		if (u->fd == S.cfd) {
			local_close();
		} else {
			uloop_fd_delete(u);
			close(S.sfd);
			S.sfd = -1;
			ERR("local serial port closed");
		}
	}
}

static void accept_cb(struct uloop_fd *u, unsigned ev)
{
	struct sockaddr_in a;
	socklen_t al = sizeof a;
	int fd = accept(u->fd, (struct sockaddr *)&a, &al);

	if (fd < 0) {
		return;
	}
	if (S.cfd >= 0) {
		INF("dropping previous local client");
		local_close();
	}

	int one = 1;
	setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
	setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof one);
	fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);

	S.cfd = fd;
	S.u_c.fd = fd;
	S.u_c.cb = local_read;
	uloop_fd_add(&S.u_c, ULOOP_READ);
	snprintf(S.peer, sizeof S.peer, "%s:%u", inet_ntoa(a.sin_addr),
			 ntohs(a.sin_port));
	INF("local client %s", S.peer);
	pump();
}

static void modem_read(struct uloop_fd *u, unsigned ev)
{
	uint8_t b[1024];
	ssize_t k = read(u->fd, b, sizeof b);

	if (k > 0) {
		at_feed(b, (size_t)k);
		return;
	}
	if (k == 0 || (k < 0 && errno != EAGAIN && errno != EINTR)) {
		link_down("modem tty error");
	}
}

static void bridge_open(void)
{
	if (!strcmp(cfg.mode, "serial")) {
		if (S.sfd >= 0) {
			return;
		}
		S.sfd = tty_open(cfg.sdev, cfg.sbaud, cfg.sflow, cfg.sbits, cfg.spar,
						 cfg.sstop);
		if (S.sfd < 0) {
			snprintf(S.err, sizeof S.err, "cannot open %s", cfg.sdev);
			return;
		}
		S.u_s.fd = S.sfd;
		S.u_s.cb = local_read;
		uloop_fd_add(&S.u_s, ULOOP_READ);
		INF("bridge -> %s @%d", cfg.sdev, cfg.sbaud);
	} else {
		if (S.lfd >= 0) {
			return;
		}
		S.lfd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
		if (S.lfd < 0) {
			ERR("socket: %s", strerror(errno));
			return;
		}
		int one = 1;
		setsockopt(S.lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
		struct sockaddr_in a;
		memset(&a, 0, sizeof a);
		a.sin_family = AF_INET;
		a.sin_port = htons((uint16_t)cfg.lport);
		inet_pton(AF_INET, cfg.laddr, &a.sin_addr);
		if (bind(S.lfd, (struct sockaddr *)&a, sizeof a) || listen(S.lfd, 2)) {
			ERR("bind %s:%d: %s", cfg.laddr, cfg.lport, strerror(errno));
			close(S.lfd);
			S.lfd = -1;
			return;
		}
		S.u_l.fd = S.lfd;
		S.u_l.cb = accept_cb;
		uloop_fd_add(&S.u_l, ULOOP_READ);
		INF("bridge -> listen %s:%d", cfg.laddr, cfg.lport);
	}
}

static void send_done(int ok, char **resp, int n, void *priv)
{
	S.send_busy = 0;
	if (ok != 1) {
		link_down("send failed");
	}
	pump();
}

void pump(void)
{
	static int prefer_rx;
	int lfd = (S.cfd >= 0) ? S.cfd : S.sfd;

	/* modem -> local end */
	if (lfd >= 0 && S.down.n) {
		ssize_t k = write(lfd, S.down.d, S.down.n);
		if (k > 0) {
			buf_drop(&S.down, (size_t)k);
		} else if (k < 0 && errno != EAGAIN && errno != EINTR && lfd == S.cfd) {
			local_close();
		}
	} else if (lfd < 0 && cfg.discard_idle && S.st == ST_ONLINE && S.down.n) {
		S.down.n = 0;
	}

	int do_rx = (S.st == ST_ONLINE) && S.rx_pend && !at_busy() &&
				cfg.recv_cmd[0] && (S.down.n + (size_t)cfg.chunk <= BUF_SZ);
	int do_tx = (S.st == ST_ONLINE) && S.sock_up && !S.send_busy && S.up.n &&
				cfg.send_cmd[0];

	/* AT is half-duplex: alternate fairly when both directions are pending */
	if (do_rx && (prefer_rx || !do_tx)) {
		char cmd[AT_CMD_MAX];
		expand(cmd, sizeof cmd, cfg.recv_cmd, "", 0, cfg.chunk, NULL);
		S.rx_pend = 0;
		at_cmd(NULL, NULL, 5000, "%s", cmd);
		prefer_rx = 0;
	} else if (do_tx) {
		size_t n = S.up.n > (size_t)cfg.chunk ? (size_t)cfg.chunk : S.up.n;
		S.send_busy = 1;
		S.tx += n;
		S.last_tx = time(NULL);
		at_send(S.up.d, n, send_done, NULL);
		buf_drop(&S.up, n);
		prefer_rx = 1;
	}

	/* Backpressure: stop reading the local end when the uplink buffer is full
	 */
	if (S.cfd >= 0) {
		if (S.up.n < BUF_SZ / 2) {
			uloop_fd_add(&S.u_c, ULOOP_READ);
		} else {
			uloop_fd_delete(&S.u_c);
		}
	}
	if (S.sfd >= 0) {
		if (S.up.n < BUF_SZ / 2) {
			uloop_fd_add(&S.u_s, ULOOP_READ);
		} else {
			uloop_fd_delete(&S.u_s);
		}
	}
}

/* ------------------------------------------------------------------ */
/* Modem state machine                                                 */
/* ------------------------------------------------------------------ */

static void first_val(char **r, int n, char *out, size_t sz)
{
	out[0] = 0;
	if (n < 1) {
		return;
	}
	char *v = strchr(r[0], ':');
	v = v ? v + 1 : r[0];
	while (*v == ' ' || *v == '"') {
		v++;
	}
	snprintf(out, sz, "%s", v);
	char *q = strchr(out, '"');
	if (q) {
		*q = 0;
	}
}

static void sig_cb(int ok, char **r, int n, void *priv)
{
	if (ok != 1) {
		return;
	}
	for (int i = 0; i < n; i++) {
		if (!strncmp(r[i], "+CESQ:", 6)) {
			int v[6] = {0};
			if (sscanf(r[i] + 6, "%d,%d,%d,%d,%d,%d", &v[0], &v[1], &v[2],
					   &v[3], &v[4], &v[5]) == 6) {
				S.rsrq = (v[4] < 255) ? -20 + v[4] / 2 : 0;
				S.rsrp = (v[5] < 255) ? -140 + v[5] : 0;
			}
		} else if (!strncmp(r[i], "+CSQ:", 5)) {
			int c = 99;
			if (sscanf(r[i] + 5, "%d", &c) == 1) {
				S.csq = c;
			}
		}
	}
}

/* AT+NUESTATS: plain "Name:value" lines, max response 5 s */
static void nustats_cb(int ok, char **r, int n, void *priv)
{
	if (ok != 1) {
		return;
	}
	for (int i = 0; i < n; i++) {
		char *v = strchr(r[i], ':');
		if (!v) {
			continue;
		}
		*v++ = 0;
		while (*v == ' ') {
			v++;
		}
		if (!strcmp(r[i], "Cell ID")) {
			snprintf(S.cell, sizeof S.cell, "%s", v);
		} else if (!strcmp(r[i], "EARFCN")) {
			snprintf(S.earfcn, sizeof S.earfcn, "%s", v);
		} else if (!strcmp(r[i], "PCI")) {
			snprintf(S.pci, sizeof S.pci, "%s", v);
		} else if (!strcmp(r[i], "CURRENT BAND")) {
			snprintf(S.band, sizeof S.band, "%s", v);
		} else if (!strcmp(r[i], "SNR")) {
			S.snr = atoi(v);
		} else if (!strcmp(r[i], "ECL")) {
			S.ecl = atoi(v);
		} else if (!strcmp(r[i], "TX power")) {
			S.txpwr = atoi(v);
		}
	}
}

static void cbc_cb(int ok, char **r, int n, void *priv)
{
	if (ok != 1) {
		return;
	}
	for (int i = 0; i < n; i++) {
		if (!strncmp(r[i], "+CBC:", 5)) {
			S.vbat = atoi(r[i] + 5);
		}
	}
}

/* Returns 1=command ready, 2=skip this step, 0=init finished */
static int init_cmd(char *o, size_t sz, int i)
{
	if (i < cfg.n_init) {
		expand(o, sz, cfg.init[i], "", 0, 0, NULL);
		return 1;
	}
	switch (i - cfg.n_init) {
	case 0:
		snprintf(o, sz, "AT+CGMM");
		return 1;
	case 1:
		snprintf(o, sz, "AT+CGMR");
		return 1;
	case 2:
		snprintf(o, sz, "AT+CGSN=1");
		return 1;
	case 3:
		snprintf(o, sz, "AT+CIMI");
		return 1;
	case 4:
		snprintf(o, sz, "AT+QCCID");
		return 1; /* L660; AT+ECICCID also works */
	case 5:
		if (cfg.apn[0] && cfg.apn_cmd[0]) {
			expand(o, sz, cfg.apn_cmd, "", 0, 0, NULL);
			return 1;
		}
		return 2;
	case 6: {
		/* n=1: URC is +CEREG:<stat>, query is +CEREG:<n>,<stat> */
		char *q = strchr(cfg.reg_cmd, '?');
		if (q) {
			snprintf(o, sz, "%.*s=1", (int)(q - cfg.reg_cmd), cfg.reg_cmd);
			return 1;
		}
		return 2;
	}
	}
	return 0;
}

static void init_cb(int ok, char **r, int n, void *priv)
{
	int i = S.istep, base = cfg.n_init;

	if (ok == 1 && n) {
		char v[64];
		first_val(r, n, v, sizeof v);
		if (i == base + 0) {
			snprintf(S.model, sizeof S.model, "%s", v);
		}
		if (i == base + 1) {
			snprintf(S.fw, sizeof S.fw, "%s", v);
		}
		if (i == base + 2) {
			snprintf(S.imei, sizeof S.imei, "%s", v);
		}
		if (i == base + 3) {
			snprintf(S.imsi, sizeof S.imsi, "%s", v);
		}
		if (i == base + 4) {
			snprintf(S.iccid, sizeof S.iccid, "%s", v);
		}
	}
	S.istep++;
	fsm_goto(ST_INIT, 10);
}

static void sync_cb(int ok, char **r, int n, void *priv)
{
	if (ok == 1) {
		S.istep = 0;
		S.link_fails = 0;
		INF("AT sync ok");
		fsm_goto(ST_INIT, 10);
		return;
	}
	if (++S.tries < 30) {
		fsm_goto(ST_SYNC, 300);
	} else {
		snprintf(S.err, sizeof S.err, "no AT response");
		fsm_goto(ST_BACKOFF, 0);
	}
}

static void reg_cb(int ok, char **r, int n, void *priv)
{
	/* S.reg is updated by urc() for both query responses and URCs */
	if (S.reg == 1 || S.reg == 5) {
		INF("registered (%d)", S.reg);
		fsm_goto(ST_IP, 10);
		return;
	}
	if (S.reg == 3) {
		snprintf(S.err, sizeof S.err, "registration denied (SIM/APN/band)");
		fsm_goto(ST_BACKOFF, 0);
		return;
	}
	if (time(NULL) - S.reg_at > cfg.reg_tmo) {
		snprintf(S.err, sizeof S.err, "attach timeout");
		fsm_goto(ST_BACKOFF, 0);
		return;
	}
	fsm_goto(ST_REG, 2000);
}

static void ip_cb(int ok, char **r, int n, void *priv)
{
	if (ok == 1) {
		for (int i = 0; i < n; i++) {
			if (!strncmp(r[i], cfg.ip_pfx, strlen(cfg.ip_pfx))) {
				char *v = r[i] + strlen(cfg.ip_pfx);
				while (*v == ' ' || *v == '"') {
					v++;
				}
				snprintf(S.ip, sizeof S.ip, "%s", v);
				char *q = strchr(S.ip, '"');
				if (q) {
					*q = 0;
				}
			}
		}
	}
	if (cfg.sig_cmd[0]) {
		at_cmd(sig_cb, NULL, 6000, "%s", cfg.sig_cmd);
	}
	open_restart(50);
}

/* Open step 0: create socket, the module returns the fd */
static void create_cb(int ok, char **r, int n, void *priv)
{
	if (ok != 1) {
		snprintf(S.err, sizeof S.err, "socket create failed");
		fsm_goto(ST_BACKOFF, 0);
		return;
	}
	for (int i = 0; i < n; i++) {
		if (cfg.create_pfx[0] &&
			!strncmp(r[i], cfg.create_pfx, strlen(cfg.create_pfx))) {
			S.fd = atoi(r[i] + strlen(cfg.create_pfx));
		}
	}

	if (S.fd < 0) {
		snprintf(S.err, sizeof S.err, "no socket fd returned");
		fsm_goto(ST_BACKOFF, 0);
		return;
	}
	INF("socket created, fd=%d", S.fd);

	if (cfg.rxmode_cmd[0]) {
		at_cmd(NULL, NULL, 3000, "%s", cfg.rxmode_cmd);
	}

	S.ostep = 1;
	fsm_goto(ST_OPEN, 20);
}

/* Open step 1: connect (L660 answers OK synchronously, up to 35 s) */
static void connect_cb(int ok, char **r, int n, void *priv)
{
	if (ok != 1) {
		snprintf(S.err, sizeof S.err, "connect failed");
		fsm_goto(ST_BACKOFF, 0);
		return;
	}
	S.open_at = time(NULL);
	if (cfg.status_cmd[0]) {
		S.ostep = 2;
		fsm_goto(ST_OPEN, 20);
	} else if (!cfg.open_urc[0]) {
		S.sock_up = 1;
	}
}

/* Open step 2: verify status (1=not connected, 2=connecting, 3=connected) */
static void status_cb(int ok, char **r, int n, void *priv)
{
	int st = -1;

	if (ok == 1) {
		for (int i = 0; i < n; i++) {
			if (cfg.status_pfx[0] &&
				!strncmp(r[i], cfg.status_pfx, strlen(cfg.status_pfx))) {
				st = atoi(r[i] + strlen(cfg.status_pfx));
			}
		}
	}

	if (st == cfg.status_ok) {
		S.sock_up = 1; /* tick promotes to ST_ONLINE */
		return;
	}
	if (st == 2 && time(NULL) - S.open_at < 40) {
		fsm_goto(ST_OPEN, 1000);
		return;
	}
	snprintf(S.err, sizeof S.err, "socket not connected (status %d)", st);
	fsm_goto(ST_BACKOFF, 0);
}

static void fsm_run(struct uloop_timeout *t)
{
	char cmd[AT_CMD_MAX];

	switch (S.st) {
	case ST_OFF:
		/* Bridge stopped, keep the tty usable for the AT console */
		at_flush();
		local_close();
		bridge_close();
		S.sock_up = 0;
		S.fd = -1;
		S.up.n = S.down.n = 0;
		break;

	case ST_RESET_A:
		close_all();
		gpio_init();
		gpio_reset(1);
		INF("modem reset assert");
		fsm_goto(ST_RESET_R, cfg.reset_ms);
		break;

	case ST_RESET_R:
		gpio_reset(0);
		fsm_goto(ST_BOOT, cfg.boot_ms);
		break;

	case ST_BOOT:
		modem_open();
		if (S.mfd < 0) {
			snprintf(S.err, sizeof S.err, "cannot open %s", cfg.dev);
			fsm_goto(ST_BACKOFF, 0);
			break;
		}
		at_flush();
		S.tries = 0;
		fsm_goto(ST_SYNC, 100);
		break;

	case ST_SYNC:
		at_cmd(sync_cb, NULL, 800, "AT");
		break;

	case ST_INIT: {
		int k = init_cmd(cmd, sizeof cmd, S.istep);
		if (k == 0) {
			S.reg_at = time(NULL);
			fsm_goto(ST_REG, 10);
			break;
		}
		if (k == 2) {
			S.istep++;
			fsm_goto(ST_INIT, 1);
			break;
		}
		at_cmd(init_cb, NULL, 30000, "%s", cmd); /* AT+CFUN max response 25 s */
		break;
	}

	case ST_REG:
		at_cmd(reg_cb, NULL, 5000, "%s", cfg.reg_cmd);
		break;

	case ST_IP:
		expand(cmd, sizeof cmd, cfg.ip_cmd, "", 0, 0, NULL);
		at_cmd(ip_cb, NULL, 5000, "%s", cmd);
		break;

	case ST_WAIT_HOST:
		/* Modem is registered; tick watches for host/port in the config */
		break;

	case ST_OPEN: {
		char host[128];

		/* Do not even create a socket until the remote endpoint is configured
		 */
		if (!cfg.host[0] || cfg.port < 1 || cfg.port > 65535) {
			INF("remote host/port not configured, waiting");
			fsm_goto(ST_WAIT_HOST, 10);
			break;
		}

		if (S.ostep == 0) {
			if (!cfg.create_cmd[0]) { /* dialect with fixed socket id */
				S.fd = cfg.sock_id;
				S.ostep = 1;
				fsm_goto(ST_OPEN, 0);
				break;
			}
			S.fd = -1;
			at_cmd(create_cb, NULL, 5000, "%s", cfg.create_cmd);
			break;
		}

		if (S.ostep == 1) {
			snprintf(host, sizeof host, "%s", cfg.host);
			/* Many NB-IoT modules have no resolver; resolve on the router */
			if (cfg.dns_local && cfg.host[0] && !strchr(cfg.host, ':')) {
				struct addrinfo hints, *ai = NULL;
				memset(&hints, 0, sizeof hints);
				hints.ai_family = AF_INET;
				if (!getaddrinfo(cfg.host, NULL, &hints, &ai) && ai) {
					inet_ntop(AF_INET,
							  &((struct sockaddr_in *)ai->ai_addr)->sin_addr,
							  host, sizeof host);
					freeaddrinfo(ai);
				}
			}
			const char *tpl =
				cfg.connect_cmd[0] ? cfg.connect_cmd : cfg.open_cmd;
			if (!tpl[0]) {
				snprintf(S.err, sizeof S.err,
						 "no connect/open command in profile");
				fsm_goto(ST_BACKOFF, 0);
				break;
			}
			expand(cmd, sizeof cmd, tpl, host, cfg.port, 0, NULL);
			INF("connecting %s:%d (fd %d)", host, cfg.port, S.fd);
			at_cmd(connect_cb, NULL, 45000, "%s", cmd);
			break;
		}

		expand(cmd, sizeof cmd, cfg.status_cmd, "", 0, 0, NULL);
		at_cmd(status_cb, NULL, 5000, "%s", cmd);
		break;
	}

	case ST_ONLINE:
		bridge_open();
		pump();
		break;

	case ST_BACKOFF:
		close_all();
		S.backoff = S.backoff ? (S.backoff * 2 > 60 ? 60 : S.backoff * 2) : 2;
		ERR("backoff %ds (%s)", S.backoff, S.err);
		S.reg = 0;
		fsm_goto(ST_RESET_A, S.backoff * 1000);
		break;
	}
}

/* ------------------------------------------------------------------ */
/* AT console (deferred ubus reply)                                    */
/* ------------------------------------------------------------------ */

struct at_rpc {
	struct ubus_context *ctx;
	struct ubus_request_data req;
};

static void at_rpc_done(int ok, char **resp, int n, void *priv)
{
	struct at_rpc *r = priv;
	struct blob_buf b = {};

	blob_buf_init(&b, 0);
	blobmsg_add_u32(&b, "ok", ok == 1);
	blobmsg_add_u32(&b, "result", ok);
	void *a = blobmsg_open_array(&b, "response");
	for (int i = 0; i < n; i++) {
		blobmsg_add_string(&b, NULL, resp[i]);
	}
	blobmsg_close_array(&b, a);

	ubus_send_reply(r->ctx, &r->req, b.head);
	ubus_complete_deferred_request(r->ctx, &r->req, UBUS_STATUS_OK);
	blob_buf_free(&b);
	free(r);
}

enum { AT_CMD, AT_TMO, __AT_MAX };
static const struct blobmsg_policy at_pol[__AT_MAX] = {
	[AT_CMD] = {"cmd", BLOBMSG_TYPE_STRING},
	[AT_TMO] = {"timeout", BLOBMSG_TYPE_INT32}};

static int ub_at(struct ubus_context *c, struct ubus_object *o,
		 struct ubus_request_data *r, const char *m, struct blob_attr *msg)
{
	struct blob_attr *tb[__AT_MAX];

	blobmsg_parse(at_pol, __AT_MAX, tb, blob_data(msg), blob_len(msg));

	if (!cfg.allow_at) {
		ERR("at: denied (allow_at=0 in hardware section)");
		return UBUS_STATUS_PERMISSION_DENIED;
	}
	if (!tb[AT_CMD]) {
		ERR("at: 'cmd' parameter missing or not a string");
		return UBUS_STATUS_INVALID_ARGUMENT;
	}

	const char *cmd = blobmsg_get_string(tb[AT_CMD]);
	if (!*cmd || strlen(cmd) > 180) {
		ERR("at: bad command length");
		return UBUS_STATUS_INVALID_ARGUMENT;
	}

	modem_open();
	if (S.mfd < 0) {
		ERR("at: cannot open %s", cfg.dev);
		return UBUS_STATUS_NOT_FOUND;
	}
	if (cfg.transparent && S.sock_up) {
		ERR("at: blocked in transparent mode");
		return UBUS_STATUS_PERMISSION_DENIED;
	}

	int tmo = tb[AT_TMO] ? (int)blobmsg_get_u32(tb[AT_TMO]) : 5000;
	if (tmo < 500) tmo = 500;
	if (tmo > 60000) tmo = 60000;

	struct at_rpc *x = calloc(1, sizeof *x);
	if (!x)
		return UBUS_STATUS_UNKNOWN_ERROR;

	INF("at console: '%s' (timeout %d ms)", cmd, tmo);

	x->ctx = c;
	ubus_defer_request(c, r, &x->req);
	at_cmd(at_rpc_done, x, tmo, "%s", cmd);
	return UBUS_STATUS_OK;   /* reply is sent later from at_rpc_done */
}

/* ------------------------------------------------------------------ */
/* AT probe sweep (asynchronous, results polled via probe_result)      */
/* ------------------------------------------------------------------ */

static const char *probe_list[] = {
	"ATI", "AT+CGMI", "AT+CGMM", "AT+CGMR", "AT+CGSN=1", "AT+CIMI", "AT+QCCID",
	"AT+CPIN?", "AT+CFUN?", "AT+CEREG?", "AT+CGATT?", "AT+CGDCONT?",
	"AT+CGACT?", "AT+CGPADDR=%c", "AT+CSQ", "AT+CESQ", "AT+NUESTATS", "AT+CBC",
	"AT+CPSMS?", "AT+CEDRXS?", "AT+QSCLK?", "AT+ECPMUCFG?", "AT+ECURC?",
	"AT+QBAND?", "AT+ECBAND?", "AT+IPR?",
	/* Test commands (=?): report syntax only, no sockets are opened */
	"AT+SKTCFG?", "AT+SKTCREATE=?", "AT+SKTSEND=?", "AT+SKTRXGET=?",
	"AT+SKTSTATUS=?", "AT+SKTDELETE=?", "AT+ECNBIOTRAI=?", NULL};

static struct {
	int running, idx, n;

	struct {
		char cmd[48];
		int ok;
		char resp[400];
	} r[PROBE_MAX];
} probe;

static void probe_next(void);

static int probe_tmo(const char *cmd)
{
	if (!strncmp(cmd, "AT+NUESTATS", 11)) {
		return 8000;
	}
	if (!strncmp(cmd, "AT+QENG", 7)) {
		return 65000;
	}
	if (!strncmp(cmd, "AT+CGATT", 8)) {
		return 8000;
	}
	if (!strncmp(cmd, "AT+QBAND", 7)) {
		return 26000;
	}
	if (!strncmp(cmd, "AT+ECBAND", 8)) {
		return 26000;
	}
	return 3000;
}

static void probe_cb(int ok, char **resp, int n, void *priv)
{
	int i = probe.idx;

	probe.r[i].ok = ok;
	probe.r[i].resp[0] = 0;
	for (int j = 0; j < n; j++) {
		size_t l = strlen(probe.r[i].resp);
		snprintf(probe.r[i].resp + l, sizeof(probe.r[i].resp) - l, "%s%s",
				 l ? " | " : "", resp[j]);
	}
	probe.idx++;
	probe.n = probe.idx;
	probe_next();
}

static void probe_next(void)
{
	if (!probe.running) {
		return;
	}
	if (!probe_list[probe.idx] || probe.idx >= PROBE_MAX) {
		probe.running = 0;
		INF("AT probe finished");
		return;
	}
	char cmd[64];
	expand(cmd, sizeof cmd, probe_list[probe.idx], "", 0, 0, NULL);
	snprintf(probe.r[probe.idx].cmd, sizeof probe.r[0].cmd, "%s", cmd);
	at_cmd(probe_cb, NULL, probe_tmo(cmd), "%s", cmd);
}

static int ub_probe(struct ubus_context *c, struct ubus_object *o,
					struct ubus_request_data *r, const char *m,
					struct blob_attr *msg)
{
	if (!cfg.allow_at) {
		return UBUS_STATUS_PERMISSION_DENIED;
	}
	modem_open();
	if (S.mfd < 0) {
		return UBUS_STATUS_NOT_FOUND;
	}
	if (!probe.running) {
		memset(&probe, 0, sizeof probe);
		probe.running = 1;
		probe_next();
	}
	return 0;
}

static int ub_probe_res(struct ubus_context *c, struct ubus_object *o,
						struct ubus_request_data *r, const char *m,
						struct blob_attr *msg)
{
	struct blob_buf b = {};
	int total = 0;

	while (probe_list[total]) {
		total++;
	}
	blob_buf_init(&b, 0);
	blobmsg_add_u32(&b, "running", probe.running);
	blobmsg_add_u32(&b, "done", probe.n);
	blobmsg_add_u32(&b, "total", total);

	void *a = blobmsg_open_array(&b, "items");
	for (int i = 0; i < probe.n; i++) {
		void *t = blobmsg_open_table(&b, NULL);
		blobmsg_add_string(&b, "cmd", probe.r[i].cmd);
		blobmsg_add_u32(&b, "ok", probe.r[i].ok == 1);
		blobmsg_add_string(&b, "response", probe.r[i].resp);
		blobmsg_close_table(&b, t);
	}
	blobmsg_close_array(&b, a);

	ubus_send_reply(c, r, b.head);
	blob_buf_free(&b);
	return 0;
}

/* ------------------------------------------------------------------ */
/* ubus status / control                                               */
/* ------------------------------------------------------------------ */

static void kv(struct blob_buf *b, const char *k, const char *v)
{
	blobmsg_add_string(b, k, v ? v : "");
}

static int ub_status(struct ubus_context *c, struct ubus_object *o,
					 struct ubus_request_data *r, const char *m,
					 struct blob_attr *msg)
{
	struct blob_buf b = {};
	time_t now = time(NULL);

	blob_buf_init(&b, 0);
	kv(&b, "state", st_name(S.st));
	blobmsg_add_u32(&b, "enabled", cfg.enabled);
	blobmsg_add_u32(&b, "uptime", (uint32_t)(now - S.started));
	blobmsg_add_u32(&b, "online_for",
					S.sock_up ? (uint32_t)(now - S.online_at) : 0);
	blobmsg_add_u32(&b, "reconnects", S.reconns);
	kv(&b, "last_error", S.err);

	void *t = blobmsg_open_table(&b, "hardware");
	kv(&b, "device", cfg.dev);
	blobmsg_add_u32(&b, "baudrate", cfg.baud);
	kv(&b, "flow", cfg.flow);
	kv(&b, "reset_gpio", cfg.gpio);
	kv(&b, "profile", cfg.profile);
	blobmsg_add_u32(&b, "chunk", cfg.chunk);
	blobmsg_add_u32(&b, "pdp_cid", cfg.pdp_cid);
	kv(&b, "send_mode", cfg.send_mode);
	kv(&b, "recv_mode", cfg.recv_mode);
	blobmsg_add_u32(&b, "at_log", cfg.at_log);
	blobmsg_close_table(&b, t);

	t = blobmsg_open_table(&b, "modem");
	kv(&b, "model", S.model);
	kv(&b, "firmware", S.fw);
	kv(&b, "imei", S.imei);
	kv(&b, "imsi", S.imsi);
	kv(&b, "iccid", S.iccid);
	kv(&b, "ip", S.ip);
	blobmsg_add_u32(&b, "registered", S.reg);
	blobmsg_add_u32(&b, "csq", S.csq);
	blobmsg_add_u32(&b, "rsrp", S.rsrp);
	blobmsg_add_u32(&b, "rsrq", S.rsrq);
	blobmsg_add_u32(&b, "sinr", S.sinr);
	blobmsg_add_u32(&b, "socket_fd", S.fd);
	kv(&b, "cell", S.cell);
	kv(&b, "earfcn", S.earfcn);
	kv(&b, "pci", S.pci);
	kv(&b, "band", S.band);
	blobmsg_add_u32(&b, "snr", S.snr);
	blobmsg_add_u32(&b, "ecl", S.ecl);
	blobmsg_add_u32(&b, "tx_power_cb", S.txpwr);
	blobmsg_add_u32(&b, "vbat_mv", S.vbat);
	blobmsg_close_table(&b, t);

	t = blobmsg_open_table(&b, "remote");
	kv(&b, "host", cfg.host);
	blobmsg_add_u32(&b, "port", cfg.port);
	blobmsg_add_u32(&b, "connected", S.sock_up);
	blobmsg_add_u64(&b, "tx_bytes", S.tx);
	blobmsg_add_u64(&b, "rx_bytes", S.rx);
	blobmsg_close_table(&b, t);

	t = blobmsg_open_table(&b, "local");
	kv(&b, "mode", cfg.mode);
	if (!strcmp(cfg.mode, "serial")) {
		kv(&b, "device", cfg.sdev);
		blobmsg_add_u32(&b, "baudrate", cfg.sbaud);
		blobmsg_add_u32(&b, "open", S.sfd >= 0);
	} else {
		kv(&b, "listen", cfg.laddr);
		blobmsg_add_u32(&b, "port", cfg.lport);
		kv(&b, "client", S.peer);
		blobmsg_add_u32(&b, "connected", S.cfd >= 0);
	}
	blobmsg_add_u32(&b, "buf_up", (uint32_t)S.up.n);
	blobmsg_add_u32(&b, "buf_down", (uint32_t)S.down.n);
	blobmsg_close_table(&b, t);

	t = blobmsg_open_array(&b, "log");
	for (int i = 0; i < log_cnt; i++) {
		int idx = (log_head - log_cnt + i + LOG_N) % LOG_N;
		blobmsg_add_string(&b, NULL, logring[idx]);
	}
	blobmsg_close_array(&b, t);

	ubus_send_reply(c, r, b.head);
	blob_buf_free(&b);
	return 0;
}

static int ub_reconn(struct ubus_context *c, struct ubus_object *o,
					 struct ubus_request_data *r, const char *m,
					 struct blob_attr *msg)
{
	S.link_fails = 99;
	link_down("manual reconnect");
	return 0;
}

static int ub_reset(struct ubus_context *c, struct ubus_object *o,
					struct ubus_request_data *r, const char *m,
					struct blob_attr *msg)
{
	S.backoff = 0;
	S.link_fails = 0;
	fsm_goto(ST_RESET_A, 10);
	return 0;
}

static const struct ubus_method nb_methods[] = {
	UBUS_METHOD_NOARG("status", ub_status),
	UBUS_METHOD_NOARG("reconnect", ub_reconn),
	UBUS_METHOD_NOARG("reset", ub_reset),
	UBUS_METHOD("config_set", ub_cfg_set, cfg_pol),
	UBUS_METHOD("at", ub_at, at_pol),
	UBUS_METHOD_NOARG("probe", ub_probe),
	UBUS_METHOD_NOARG("probe_result", ub_probe_res),
};

static struct ubus_object_type nb_type = UBUS_OBJECT_TYPE("nbiotd", nb_methods);
static struct ubus_object nb_obj = {.name = "nbiotd",
									.type = &nb_type,
									.methods = nb_methods,
									.n_methods = ARRAY_SIZE(nb_methods)};

static void ub_try(struct uloop_timeout *t)
{
	if (ubus) {
		return;
	}
	ubus = ubus_connect(NULL);
	if (!ubus) {
		uloop_timeout_set(t, 3000);
		return;
	}
	ubus_add_uloop(ubus);
	if (ubus_add_object(ubus, &nb_obj)) {
		ERR("ubus_add_object failed");
	} else {
		INF("ubus object 'nbiotd' registered");
	}
}

/* ------------------------------------------------------------------ */
/* Periodic tick, signals, main                                        */
/* ------------------------------------------------------------------ */

static void poll_cb(struct uloop_timeout *t)
{
	S.rx_pend = 1;
	pump();
	uloop_timeout_set(t, cfg.poll_ms > 0 ? cfg.poll_ms : 1000);
}

static void alive_cb(int ok, char **r, int n, void *priv)
{
	if (ok != 1) {
		link_down("modem not responding");
	}
}

/* Periodic socket liveness: AT+SKTSTATUS=<fd> -> 1/2/3 */
static void sktstat_cb(int ok, char **r, int n, void *priv)
{
	int st = -1;

	if (ok == 1) {
		for (int i = 0; i < n; i++) {
			if (!strncmp(r[i], "+SKTSTATUS:", 11)) {
				st = atoi(r[i] + 11);
			}
		}
	} else {
		/* +SOCKET ERROR (e.g. "NO FIND CLIENT") = socket is gone */
		link_down("socket lost (status query failed)");
		return;
	}

	if (st == 1) {
		link_down("socket not connected (status 1)");
	}
	/* st==3 healthy; st==2 connecting is handled by the open/verify path */
}

static void tick_cb(struct uloop_timeout *t)
{
	time_t now = time(NULL);

	if (S.quit) {
		close_all();
		gpio_reset(0);
		gpio_close();
		uloop_end();
		return;
	}

	if (S.reload) {
		S.reload = 0;
		char olddev[64], oldhost[128], oldapn[64], oldmode[8], oldladdr[48],
			oldsdev[64];
		int oldbaud = cfg.baud, oldport = cfg.port, oldlport = cfg.lport;

		snprintf(olddev, sizeof olddev, "%s", cfg.dev);
		snprintf(oldhost, sizeof oldhost, "%s", cfg.host);
		snprintf(oldapn, sizeof oldapn, "%s", cfg.apn);
		snprintf(oldmode, sizeof oldmode, "%s", cfg.mode);
		snprintf(oldladdr, sizeof oldladdr, "%s", cfg.laddr);
		snprintf(oldsdev, sizeof oldsdev, "%s", cfg.sdev);

		cfg_load();
		INF("configuration reloaded");

		if (cfg.enabled) {
			if (strcmp(olddev, cfg.dev) || oldbaud != cfg.baud ||
				strcmp(oldapn, cfg.apn)) {
				/* Wiring or PDN changed: full modem reset / re-attach */
				fsm_goto(ST_RESET_A, 10);
			} else if (strcmp(oldhost, cfg.host) || oldport != cfg.port) {
				/* Remote endpoint changed: reopen the modem socket */
				if (S.st == ST_ONLINE || S.st == ST_OPEN) {
					link_down("remote endpoint changed");
				}
			} else if (S.st == ST_ONLINE &&
					   (strcmp(oldmode, cfg.mode) ||
						strcmp(oldladdr, cfg.laddr) || oldlport != cfg.lport ||
						strcmp(oldsdev, cfg.sdev))) {
				/* Local endpoint changed */
				local_close();
				bridge_close();
				bridge_open();
			}
		}
	}

	if (!cfg.enabled) {
		if (S.st != ST_OFF) {
			fsm_goto(ST_OFF, 0);
		}
	} else if (S.st == ST_OFF) {
		fsm_goto(ST_RESET_A, 10);
	}

	/* Registered, but remote host/port are not configured: just wait */
	if (S.st == ST_WAIT_HOST) {
		if (S.reg != 1 && S.reg != 5) {
			/* Registration was lost while waiting: re-attach */
			S.reg_at = time(NULL);
			fsm_goto(ST_REG, 10);
		} else if (cfg.host[0] && cfg.port >= 1 && cfg.port <= 65535) {
			INF("remote endpoint configured, connecting");
			open_restart(10);
		} else if (cfg.ka && now - S.last_at >= cfg.ka) {
			/* Modem liveness while waiting */
			S.last_at = now;
			at_cmd(alive_cb, NULL, 3000, "AT");
		}
	}

	if (S.st == ST_OPEN && !S.sock_up && now - S.open_at > 60) {
		link_down("connect timeout");
	}

	if (S.st == ST_OPEN && S.sock_up) {
		S.online_at = now;
		S.backoff = 0;
		S.link_fails = 0;
		S.err[0] = 0;
		S.ka_done = 0;
		S.last_sig = S.last_ext = S.last_at = now;
		INF("ONLINE");
		fsm_goto(ST_ONLINE, 10);
	}

	if (S.st == ST_ONLINE) {
		if (!S.sock_up) {
			link_down("socket lost");
		} else {
			if (cfg.ka_cmd[0] && !S.ka_done) {
				S.ka_done = 1;
				at_cmd(NULL, NULL, 3000, "%s", cfg.ka_cmd);
			}
			/* Application heartbeat injects bytes into the stream.
			 * Keep it disabled for transparent binary protocols. */
			if (cfg.hb && now - S.last_tx >= cfg.hb && cfg.hb_data[0]) {
				uint8_t hb[64];
				size_t n = 0;
				if (cfg.hb_hex) {
					for (const char *p = cfg.hb_data;
						 p[0] && p[1] && n < sizeof hb; p += 2) {
						char t2[3] = {p[0], p[1], 0};
						hb[n++] = (uint8_t)strtol(t2, NULL, 16);
					}
				} else {
					int k = snprintf((char *)hb, sizeof hb, "%s", cfg.hb_data);
					n = (k > 0) ? (size_t)k : 0;
					if (n > sizeof hb) {
						n = sizeof hb;
					}
				}
				if (n) {
					buf_put(&S.up, hb, n);
				}
			}
			if (cfg.sig_cmd[0] && now - S.last_sig >= 30) {
				S.last_sig = now;
				at_cmd(sig_cb, NULL, 6000, "%s", cfg.sig_cmd);
			}
			if (now - S.last_ext >= 60) {
				S.last_ext = now;
				if (cfg.stats_cmd[0]) {
					at_cmd(nustats_cb, NULL, 8000, "%s", cfg.stats_cmd);
				}
				if (cfg.vbat_cmd[0]) {
					at_cmd(cbc_cb, NULL, 8000, "%s", cfg.vbat_cmd);
				}
			}
			if (cfg.ka && now - S.last_at >= cfg.ka) {
				S.last_at = now;
				at_cmd(alive_cb, NULL, 3000, "AT");
				if (S.sock_up && S.fd >= 0 && cfg.status_cmd[0]) {
					char c[64];
					expand(c, sizeof c, cfg.status_cmd, "", 0, 0, NULL);
					at_cmd(sktstat_cb, NULL, 3000, "%s",
						   c); /* TCP socket alive */
				}
			}
			pump();
		}
	}

	uloop_timeout_set(t, 1000);
}

static void sigh(int sig)
{
	if (sig == SIGHUP) {
		S.reload = 1;
	} else {
		S.quit = 1;
	}
}

int main(void)
{
	ulog_open(ULOG_STDIO | ULOG_SYSLOG, LOG_DAEMON, "nbiotd");
	uloop_init();
	uc = uci_alloc_context();

	memset(&S, 0, sizeof S);
	S.mfd = S.lfd = S.cfd = S.sfd = -1;
	S.fd = -1;
	S.started = time(NULL);
	cfg_load();

	signal(SIGHUP, sigh);
	signal(SIGTERM, sigh);
	signal(SIGINT, sigh);
	signal(SIGPIPE, SIG_IGN);

	S.t_fsm.cb = fsm_run;
	S.t_tick.cb = tick_cb;
	S.t_poll.cb = poll_cb;
	ub_t.cb = ub_try;
	uloop_timeout_set(&S.t_tick, 100);
	uloop_timeout_set(&ub_t, 10);
	if (cfg.poll_ms > 0) {
		uloop_timeout_set(&S.t_poll, cfg.poll_ms);
	}
	fsm_goto(cfg.enabled ? ST_RESET_A : ST_OFF, 100);

	INF("nbiotd started: %s @%d, profile %s, mode %s", cfg.dev, cfg.baud,
		cfg.profile, cfg.mode);
	uloop_run();

	close_all();
	gpio_reset(0);
	gpio_close();
	if (ubus) {
		ubus_free(ubus);
	}
	if (upkg) {
		uci_unload(uc, upkg);
	}
	uci_free_context(uc);
	uloop_done();
	return 0;
}
