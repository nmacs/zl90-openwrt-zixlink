/* at.c - AT command engine, serial helpers, byte-exact payload handling */
#include "nbiotd.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

/* ------------------------------------------------------------------ */
/* Buffers                                                             */
/* ------------------------------------------------------------------ */

size_t buf_put(struct buf *b, const void *p, size_t n)
{
	if (n > BUF_SZ - b->n) {
		n = BUF_SZ - b->n;
	}
	memcpy(b->d + b->n, p, n);
	b->n += n;
	return n;
}

void buf_drop(struct buf *b, size_t n)
{
	if (n > b->n) {
		n = b->n;
	}
	memmove(b->d, b->d + n, b->n - n);
	b->n -= n;
}

/* ------------------------------------------------------------------ */
/* Serial port                                                         */
/* ------------------------------------------------------------------ */

static speed_t spd(int b)
{
	switch (b) {
	case 1200:
		return B1200;
	case 2400:
		return B2400;
	case 4800:
		return B4800;
	case 9600:
		return B9600;
	case 19200:
		return B19200;
	case 38400:
		return B38400;
	case 57600:
		return B57600;
	case 230400:
		return B230400;
	case 460800:
		return B460800;
	case 921600:
		return B921600;
	default:
		return B115200;
	}
}

int tty_open(const char *dev, int baud, const char *flow, int bits,
			 const char *par, int stop)
{
	int fd = open(dev, O_RDWR | O_NOCTTY | O_NONBLOCK);
	if (fd < 0) {
		ERR("open %s: %s", dev, strerror(errno));
		return -1;
	}

	struct termios t;
	if (tcgetattr(fd, &t)) {
		ERR("tcgetattr %s: %s", dev, strerror(errno));
		close(fd);
		return -1;
	}

	cfmakeraw(&t);
	cfsetispeed(&t, spd(baud));
	cfsetospeed(&t, spd(baud));
	t.c_cflag |= CLOCAL | CREAD;
	t.c_cflag &= ~CSIZE;
	t.c_cflag |= (bits == 7) ? CS7 : CS8;
	t.c_cflag &= ~(PARENB | PARODD);
	if (par && !strcmp(par, "even")) {
		t.c_cflag |= PARENB;
	} else if (par && !strcmp(par, "odd")) {
		t.c_cflag |= PARENB | PARODD;
	}
	if (stop == 2) {
		t.c_cflag |= CSTOPB;
	} else {
		t.c_cflag &= ~CSTOPB;
	}

	t.c_cflag &= ~CRTSCTS;
	t.c_iflag &= ~(IXON | IXOFF | IXANY);
	if (flow && !strcmp(flow, "rtscts")) {
		t.c_cflag |= CRTSCTS;
	} else if (flow && !strcmp(flow, "xonxoff")) {
		t.c_iflag |= IXON | IXOFF;
	}

	t.c_cc[VMIN] = 0;
	t.c_cc[VTIME] = 0;
	tcsetattr(fd, TCSANOW, &t);
	tcflush(fd, TCIOFLUSH);
	return fd;
}

/* Bounded write: retries on EAGAIN for up to ~1 s. Used for short AT writes. */
int wr_full(int fd, const void *p, size_t n)
{
	const uint8_t *s = p;
	size_t off = 0;
	int stall = 0;

	while (off < n) {
		ssize_t k = write(fd, s + off, n - off);
		if (k > 0) {
			off += (size_t)k;
			stall = 0;
			continue;
		}
		if (k < 0 && errno == EINTR) {
			continue;
		}
		if (k < 0 && errno == EAGAIN && stall++ < 500) {
			usleep(2000);
			continue;
		}
		return -1;
	}
	return 0;
}

/* ------------------------------------------------------------------ */
/* Hex helpers (L660 always uses hex payloads when SKTCFG=0)            */
/* ------------------------------------------------------------------ */

static size_t hex_encode(char *o, size_t osz, const uint8_t *d, size_t n)
{
	static const char hx[] = "0123456789ABCDEF";
	size_t k = 0;

	for (size_t i = 0; i < n && k + 2 < osz; i++) {
		o[k++] = hx[d[i] >> 4];
		o[k++] = hx[d[i] & 15];
	}
	o[k] = 0;
	return k;
}

static int hexval(int c)
{
	if (c >= '0' && c <= '9') {
		return c - '0';
	}
	if (c >= 'A' && c <= 'F') {
		return c - 'A' + 10;
	}
	if (c >= 'a' && c <= 'f') {
		return c - 'a' + 10;
	}
	return -1;
}

/* Decodes a hex run; leading non-hex characters are skipped */
static size_t hex_decode(uint8_t *o, size_t osz, const char *s)
{
	size_t n = 0;
	int hi = -1, started = 0;

	for (; *s && n < osz; s++) {
		int v = hexval((unsigned char)*s);
		if (v < 0) {
			if (started) {
				break;
			}
			continue;
		}
		started = 1;
		if (hi < 0) {
			hi = v;
		} else {
			o[n++] = (uint8_t)((hi << 4) | v);
			hi = -1;
		}
	}
	return n;
}

/* ------------------------------------------------------------------ */
/* Template expansion                                                  */
/*   %a APN  %u user  %w password  %t auth proto  %c PDP cid            */
/*   %h host %p port  %n byte len  %i socket fd   %D hex payload       */
/* ------------------------------------------------------------------ */

void expand(char *o, size_t sz, const char *t, const char *h, int p, int n,
			const char *hex)
{
	size_t k = 0;
	char tmp[32];

	for (; *t && k + 1 < sz; t++) {
		if (*t != '%') {
			o[k++] = *t;
			continue;
		}
		t++;
		const char *v = NULL;
		switch (*t) {
		case 'h':
			v = h;
			break;
		case 'a':
			v = cfg.apn;
			break;
		case 'u':
			v = cfg.user;
			break;
		case 'w':
			v = cfg.pass;
			break;
		case 't':
			v = cfg.user[0] ? "1" : "0";
			break;
		case 'c':
			snprintf(tmp, sizeof tmp, "%d", cfg.pdp_cid);
			v = tmp;
			break;
		case 'D':
			v = hex ? hex : "";
			break;
		case 'p':
			snprintf(tmp, sizeof tmp, "%d", p);
			v = tmp;
			break;
		case 'n':
			snprintf(tmp, sizeof tmp, "%d", n);
			v = tmp;
			break;
		case 'i':
			snprintf(tmp, sizeof tmp, "%d", S.fd >= 0 ? S.fd : cfg.sock_id);
			v = tmp;
			break;
		case '%':
			v = "%";
			break;
		case 0:
			o[k++] = '%';
			t--;
			break;
		default:
			if (k + 2 < sz) {
				o[k++] = '%';
				o[k++] = *t;
			}
			continue;
		}
		while (v && *v && k + 1 < sz) {
			o[k++] = *v++;
		}
	}
	o[k] = 0;
}

/* ------------------------------------------------------------------ */
/* AT command queue (one command in flight)                            */
/* ------------------------------------------------------------------ */

struct atreq {
	struct list_head list;
	char cmd[AT_CMD_MAX];
	int tmo, prompt, prompted;
	uint8_t *pl;
	size_t pln;
	at_cb cb;
	void *priv;
	char *resp[AT_RESP_MAX];
	int n;
	struct uloop_timeout to;
};

static LIST_HEAD(q);
static struct atreq *cur;

static enum { RX_LINE, RX_RAW, RX_PASS } rxmode = RX_LINE;

static char line[AT_LINE_MAX];
static size_t llen;
static uint8_t *raw;
static size_t rawneed, rawgot;
static void (*rawcb)(uint8_t *, size_t, void *);
static void *rawpriv;

int at_busy(void)
{
	return cur || !list_empty(&q);
}

void at_pass(int on)
{
	rxmode = on ? RX_PASS : RX_LINE;
	llen = 0;
}

/* Switch the reader to raw mode for exactly n bytes (length-prefixed reads) */
void at_raw(size_t n, void (*cb)(uint8_t *, size_t, void *), void *priv)
{
	uint8_t *p = malloc(n);
	if (!p) {
		ERR("at_raw: out of memory");
		return;
	}
	raw = p;
	rawneed = n;
	rawgot = 0;
	rawcb = cb;
	rawpriv = priv;
	rxmode = RX_RAW;
}

static void req_free(struct atreq *r)
{
	for (int i = 0; i < r->n; i++) {
		free(r->resp[i]);
	}
	free(r->pl);
	free(r);
}

static void at_start(void);

/* Commands polled periodically: their bodies are just noise in the log */
static int at_quiet(const char *cmd)
{
	static const char *const noise[] = {
		"AT", "AT+CESQ", "AT+CSQ", "AT+NUESTATS", "AT+CBC", "AT+CEREG?", NULL
	};

	for (int i = 0; noise[i]; i++)
		if (!strcmp(cmd, noise[i]))
			return 1;
	return 0;
}

static void at_finish(int ok)
{
	struct atreq *r = cur;
	if (!r)
		return;

	uloop_timeout_cancel(&r->to);
	cur = NULL;

	/* Response body first, outcome last (so it is never truncated away) */
	if (cfg.at_log >= 2 || (cfg.at_log == 1 && !at_quiet(r->cmd))) {
		int lim = (r->n < AT_LOG_LINES) ? r->n : AT_LOG_LINES;
		for (int i = 0; i < lim; i++)
			INF("<< %s", r->resp[i]);
		if (r->n > lim)
			INF("<< ... %d more line(s)", r->n - lim);
	}

	{
		char sc[80];
		if (strlen(r->cmd) > sizeof(sc) - 4)
			snprintf(sc, sizeof sc, "%.70s...", r->cmd);
		else
			snprintf(sc, sizeof sc, "%s", r->cmd);
		INF("<< %s (%s)", ok == 1 ? "OK" : (ok == 0 ? "ERROR" : "TIMEOUT"), sc);
	}

	if (r->cb)
		r->cb(ok, r->resp, r->n, r->priv);
	req_free(r);
	at_start();
}

static void to_cb(struct uloop_timeout *t)
{
	struct atreq *r = container_of(t, struct atreq, to);
	/* outcome is logged by at_finish() */
	at_finish(-1);
}

static void at_start(void)
{
	if (cur || list_empty(&q)) {
		return;
	}

	cur = list_first_entry(&q, struct atreq, list);
	list_del(&cur->list);
	cur->n = 0;
	cur->prompted = 0;
	DBG(">> %s", cur->cmd);

	char l[AT_CMD_MAX + 2];
	int n = snprintf(l, sizeof l, "%s\r", cur->cmd);
	uloop_timeout_set(&cur->to,
					  (wr_full(S.mfd, l, (size_t)n) < 0) ? 1 : cur->tmo);
}

static struct atreq *req_new(at_cb cb, void *priv, int tmo, const char *cmd)
{
	struct atreq *r = calloc(1, sizeof *r);
	if (!r) {
		ERR("req_new: out of memory");
		return NULL;
	}
	snprintf(r->cmd, sizeof r->cmd, "%s", cmd);
	r->cb = cb;
	r->priv = priv;
	r->tmo = tmo;
	r->to.cb = to_cb;
	list_add_tail(&r->list, &q);
	return r;
}

void at_cmd(at_cb cb, void *priv, int tmo, const char *fmt, ...)
{
	char b[AT_CMD_MAX];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(b, sizeof b, fmt, ap);
	va_end(ap);
	req_new(cb, priv, tmo, b);
	at_start();
}

/* Command followed by a raw payload after the '>' prompt */
void at_data(at_cb cb, void *priv, int tmo, const char *cmd, const void *pl,
			 size_t pln)
{
	struct atreq *r = req_new(cb, priv, tmo, cmd);
	if (!r) {
		return;
	}
	r->prompt = 1;
	r->pl = malloc(pln);
	if (!r->pl) {
		ERR("at_data: out of memory");
		list_del(&r->list);
		free(r);
		return;
	}
	memcpy(r->pl, pl, pln);
	r->pln = pln;
	at_start();
}

/* Single entry point for payload sends: inline hex (L660) or raw prompt */
void at_send(const uint8_t *d, size_t n, at_cb cb, void *priv)
{
	char cmd[AT_CMD_MAX];

	if (n > AT_CHUNK_MAX) {
		n = AT_CHUNK_MAX;
	}

	if (!strcmp(cfg.send_mode, "inline_hex")) {
		char hex[2 * AT_CHUNK_MAX + 1];
		hex_encode(hex, sizeof hex, d, n);
		expand(cmd, sizeof cmd, cfg.send_cmd, "", 0, (int)n, hex);
		at_cmd(cb, priv, 20000, "%s", cmd);
	} else {
		expand(cmd, sizeof cmd, cfg.send_cmd, "", 0, (int)n, NULL);
		at_data(cb, priv, 20000, cmd, d, n);
	}
}

void at_flush(void)
{
	if (cur) {
		struct atreq *r = cur;
		uloop_timeout_cancel(&r->to);
		cur = NULL;
		DBG("<< FLUSHED (%s)", r->cmd);
		if (r->cb)
			r->cb(-1, NULL, 0, r->priv);
		req_free(r);
	}
	while (!list_empty(&q)) {
		struct atreq *r = list_first_entry(&q, struct atreq, list);
		list_del(&r->list);
		DBG("<< FLUSHED (%s)", r->cmd);
		if (r->cb)
			r->cb(-1, NULL, 0, r->priv);
		req_free(r);
	}
	free(raw);
	raw = NULL;
	at_pass(0);
}

/* ------------------------------------------------------------------ */
/* Input parsing                                                       */
/* ------------------------------------------------------------------ */

static int final_res(const char *l, int *ok)
{
	if (!strcmp(l, "OK") || !strcmp(l, "CONNECT") || !strcmp(l, "CONNECT OK") ||
		(cfg.send_ok[0] && !strcmp(l, cfg.send_ok))) {
		*ok = 1;
		return 1;
	}
	if (!strcmp(l, "ERROR") || !strncmp(l, "+CME ERROR", 10) ||
		!strncmp(l, "+CMS ERROR", 10) || !strncmp(l, "+SOCKET ERROR", 13) ||
		!strncmp(l, "SOCKET ERROR", 12) || !strcmp(l, "SEND FAIL") ||
		!strcmp(l, "ABORTED") || !strcmp(l, "NO CARRIER") ||
		!strcmp(l, "BUSY")) {
		*ok = 0;
		return 1;
	}
	return 0;
}

/* Exactly N raw bytes received after a length-prefixed response */
static void deliver(uint8_t *d, size_t n, void *priv)
{
	(void)priv;
	S.rx += n;
	buf_put(&S.down, d, n);
	if (n >= (size_t)cfg.chunk) {
		S.rx_pend = 1; /* more data probably pending in the module */
	}
}

/* Split "a,b,c" in place; returns field count */
static int split_csv(char *s, char **f, int max)
{
	int nf = 0;
	char *sv = NULL;

	for (char *t = strtok_r(s, ",", &sv); t && nf < max;
		 t = strtok_r(NULL, ",", &sv)) {
		f[nf++] = t;
	}
	return nf;
}

static char *unquote(char *v)
{
	while (*v == ' ' || *v == '"') {
		v++;
	}
	char *q = strchr(v, '"');
	if (q) {
		*q = 0;
	}
	return v;
}

/* Returns 1 if the line was consumed as a URC / data notification */
static int urc(const char *l)
{
	/* Module dropped received data: stream integrity lost, force reconnect */
	if (cfg.recv_hex_pfx[0] && !strncmp(l, cfg.recv_hex_pfx, strlen(cfg.recv_hex_pfx)) &&
	    strstr(l, "memory full")) {
		ERR("modem dropped RX data: %s", l);
		link_down("module rx buffer overflow (data lost)");
		return 1;
	}

	/* +SKTERR:<fd>,<errno> (POSIX errno) */
	if (!strncmp(l, "+SKTERR:", 8)) {
		int fd = atoi(l + 8);
		const char *c = strchr(l + 8, ',');
		int e = c ? atoi(c + 1) : 0;
		if (S.fd >= 0 && fd != S.fd)
			return 1;
		if (e == 11 || e == 115) {   /* EAGAIN / EINPROGRESS: informational */
			DBG("socket fd %d errno %d (info)", fd, e);
			return 1;
		}
		char m[64];
		snprintf(m, sizeof m, "socket error fd=%d errno=%d", fd, e);
		link_down(m);
		return 1;
	}

	/* +ECPADDR:<cid>,"<ip>" - PDP address notification */
	if (!strncmp(l, "+ECPADDR:", 9)) {
		char b[128];
		snprintf(b, sizeof b, "%s", l + 9);
		char *f[4] = {0};
		int nf = split_csv(b, f, 4);
		if (nf > 1) {
			snprintf(S.ip, sizeof S.ip, "%s", unquote(f[1]));
			INF("PDP address: %s", S.ip);
		}
		return 1;
	}

	/* Hex payload inside a URC: +SKTRECV:<fd>,<len>,"<hex>" */
	if (cfg.recv_hex_pfx[0] && !strncmp(l, cfg.recv_hex_pfx, strlen(cfg.recv_hex_pfx))) {
		char b[AT_LINE_MAX];
		snprintf(b, sizeof b, "%s", l + strlen(cfg.recv_hex_pfx));
		char *f[16] = {0};
		int nf = split_csv(b, f, 16);
		if (nf > 0 && S.fd >= 0 && atoi(f[0]) != S.fd)
			return 1;
		int idx = (cfg.recv_hex_field < 0) ? nf - 1 : cfg.recv_hex_field;
		if (idx >= 0 && idx < nf) {
			char *hx = unquote(f[idx]);
			uint8_t d[AT_CHUNK_MAX];
			size_t k = hex_decode(d, sizeof d, hx);
			if (k) {
				S.rx += k;
				buf_put(&S.down, d, k);
				if (cfg.at_log >= 1)
					INF("rx %zu bytes from socket", k);
				if (cfg.at_log >= 2)
					INF("rx hex: %s", hx);
			}
		}
		return 1;
	}

	/* Length-prefixed binary read: "+QIRD: <len>" then raw bytes */
	if (cfg.recv_pfx[0] && !strncmp(l, cfg.recv_pfx, strlen(cfg.recv_pfx))) {
		const char *p = l + strlen(cfg.recv_pfx);
		const char *c = strrchr(p, ',');
		int n = atoi(c ? c + 1 : p);
		if (n > 0)
			at_raw((size_t)n, deliver, NULL);
		return 1;
	}

	if (cfg.recv_urc[0] && !strncmp(l, cfg.recv_urc, strlen(cfg.recv_urc))) {
		S.rx_pend = 1;
		return 1;
	}

	if (cfg.open_urc[0] && !strncmp(l, cfg.open_urc, strlen(cfg.open_urc))) {
		const char *c = strrchr(l, ',');
		if (!c || atoi(c + 1) == 0)
			S.sock_up = 1;
		else
			link_down("socket open rejected");
		return 1;
	}

	if (cfg.closed_urc[0] && !strncmp(l, cfg.closed_urc, strlen(cfg.closed_urc))) {
		link_down("closed by peer/network");
		return 1;
	}

	/* +CEREG:<stat> URC (n=1) and +CEREG:<n>,<stat> query response.
	 * Log only on change, otherwise the 2 s polling floods the log. */
	if (cfg.reg_pfx[0] && !strncmp(l, cfg.reg_pfx, strlen(cfg.reg_pfx))) {
		char b[64];
		snprintf(b, sizeof b, "%s", l + strlen(cfg.reg_pfx));
		char *f[4] = {0};
		int nf = split_csv(b, f, 4);
		if (nf > 0) {
			int r = atoi(f[nf > 1 ? 1 : 0]);
			if (r != S.reg)
				INF("registration: %d -> %d", S.reg, r);
			S.reg = r;
		}
		return 1;
	}

	return 0;
}

static void on_line(char *l)
{
	while (*l == ' ' || *l == '\t') {
		l++;
	}
	size_t n = strlen(l);
	while (n && (l[n - 1] == ' ' || l[n - 1] == '\t')) {
		l[--n] = 0;
	}
	if (!*l) {
		return;
	}

	if (urc(l)) {
		return;
	}

	if (!cur) {
		if (strcmp(l, "OK") && strcmp(l, "ERROR")) {
			DBG("<< %s (unsolicited)", l);
		}
		return;
	}

	int ok;
	if (final_res(l, &ok)) {
		if (ok && cfg.transparent && !strcmp(l, "CONNECT")) {
			at_pass(1);
		}
		at_finish(ok);
		return;
	}

	if (cur->n < AT_RESP_MAX) {
		cur->resp[cur->n++] = strdup(l);
	}
}

void at_feed(const uint8_t *p, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		uint8_t c = p[i];

		if (rxmode == RX_PASS) {
			S.rx++;
			buf_put(&S.down, &c, 1);
			continue;
		}

		if (rxmode == RX_RAW) {
			raw[rawgot++] = c;
			if (rawgot == rawneed) {
				rxmode = RX_LINE;
				uint8_t *d = raw;
				size_t k = rawgot;
				void (*f)(uint8_t *, size_t, void *) = rawcb;
				void *pr = rawpriv;
				raw = NULL;
				if (f) {
					f(d, k, pr);
				}
				free(d);
			}
			continue;
		}

		if (c == '\n') {
			line[llen] = 0;
			llen = 0;
			on_line(line);
			continue;
		}
		if (c == '\r') {
			continue;
		}
		if (llen < sizeof(line) - 1) {
			line[llen++] = (char)c;
		}

		/* Data prompt arrives without a newline */
		if (c == '>' && cur && cur->prompt && !cur->prompted) {
			cur->prompted = 1;
			if (cur->pl && wr_full(S.mfd, cur->pl, cur->pln) < 0) {
				ERR("payload write failed");
			}
		}
	}
	pump();
}
