/* nbiotd.h - NB-IoT bridge daemon, shared declarations */
#ifndef NBIOTD_H
#define NBIOTD_H

#define _GNU_SOURCE

#include <libubox/list.h>
#include <libubox/uloop.h>
#include <libubox/utils.h>
#include <stddef.h>
#include <stdint.h>
#include <syslog.h>
#include <time.h>

#define BUF_SZ 16384
#define LOG_N 64
#define AT_CMD_MAX 3072	 /* inline hex payload can be long */
#define AT_CHUNK_MAX 512 /* L660 SKTRXGET max is 512 bytes */
#define AT_RESP_MAX 128
#define AT_LINE_MAX 4096
#define PROBE_MAX 48
#define AT_LOG_LINES 12   /* max response body lines logged per command */

struct buf {
	uint8_t d[BUF_SZ];
	size_t n;
};

size_t buf_put(struct buf *b, const void *p, size_t n);
void buf_drop(struct buf *b, size_t n);

/* Modem state machine */
enum {
	ST_OFF,
	ST_RESET_A,	  /* assert reset line */
	ST_RESET_R,	  /* release reset line */
	ST_BOOT,	  /* open tty after boot delay */
	ST_SYNC,	  /* autobaud: send AT until OK */
	ST_INIT,	  /* init list + identification */
	ST_REG,		  /* wait for EPS registration */
	ST_IP,		  /* query PDP address */
	ST_WAIT_HOST, /* registered, remote host/port not configured yet */
	ST_OPEN,	  /* create / connect / verify socket */
	ST_ONLINE,	  /* bridge active */
	ST_BACKOFF	  /* error backoff, then full reset */
};

const char *st_name(int st);

struct cfg {
	int enabled;

	/* hardware section (not writable from LuCI) */
	char dev[64];
	int baud;
	char flow[8];
	char gpio[32];
	int reset_low, reset_ms, boot_ms;
	char reset_cmd[160];
	char profile[32];
	int sock_id, chunk, poll_ms, allow_at, pdp_cid, at_log;

	/* link section (writable from LuCI via ubus config_set) */
	char apn[64], user[32], pass[32];
	char host[128];
	int port;
	char mode[8];
	char laddr[48];
	int lport;
	char sdev[64];
	int sbaud, sbits, sstop;
	char spar[8], sflow[8];
	int hb, hb_hex, ka, reg_tmo, discard_idle, dns_local;
	char hb_data[128];

	/* AT profile (not writable from LuCI) */
	char *init[16];
	int n_init;
	char apn_cmd[96], reg_cmd[32], reg_pfx[24], ip_cmd[32], ip_pfx[32],
		sig_cmd[32];
	char stats_cmd[32], vbat_cmd[16];
	char create_cmd[96], create_pfx[24], rxmode_cmd[48];
	char connect_cmd[160], open_cmd[160], open_urc[48];
	char status_cmd[48], status_pfx[24];
	int status_ok;
	char send_cmd[128], send_ok[24], send_mode[16];
	char recv_cmd[64], recv_pfx[24], recv_urc[48], recv_hex_pfx[48],
		recv_mode[16];
	int recv_hex_field;
	char closed_urc[48], close_cmd[64], ka_cmd[96];
	int transparent;
};

extern struct cfg cfg;

struct state {
	int mfd, lfd, cfd, sfd;
	struct uloop_fd u_m, u_l, u_c, u_s;
	struct uloop_timeout t_fsm, t_tick, t_poll;
	struct buf up, down;

	int st, istep, ostep, tries, backoff;
	int sock_up, send_busy, rx_pend, link_fails, ka_done;
	int fd; /* socket fd returned by the module, -1 if none */

	time_t started, reg_at, online_at, open_at;
	time_t last_tx, last_sig, last_at, last_ext;

	uint64_t tx, rx;
	int reconns, rsrp, rsrq, sinr, csq, reg;
	int snr, ecl, txpwr, vbat;

	char model[32], fw[64], imei[24], imsi[24], iccid[24];
	char ip[64], err[96], peer[64];
	char cell[16], earfcn[12], pci[8], band[8];

	volatile int reload, quit;
};

extern struct state S;

/* In-memory log ring, exposed on the status page */
extern char logring[LOG_N][160];
extern int log_head, log_cnt;

void logmsg(int prio, const char *fmt, ...);
#define DBG(...) logmsg(LOG_DEBUG, __VA_ARGS__)
#define INF(...) logmsg(LOG_INFO, __VA_ARGS__)
#define ERR(...) logmsg(LOG_ERR, __VA_ARGS__)

/* AT engine (at.c) */
typedef void (*at_cb)(int ok, char **resp, int n, void *priv);

void at_cmd(at_cb cb, void *priv, int tmo, const char *fmt, ...);
void at_data(at_cb cb, void *priv, int tmo, const char *cmd, const void *pl,
			 size_t pln);
void at_send(const uint8_t *d, size_t n, at_cb cb, void *priv);
void at_raw(size_t n, void (*cb)(uint8_t *, size_t, void *), void *priv);
void at_flush(void);
int at_busy(void);
void at_feed(const uint8_t *p, size_t n);
void at_pass(int on);

int tty_open(const char *dev, int baud, const char *flow, int bits,
			 const char *par, int stop);
int wr_full(int fd, const void *p, size_t n);
void expand(char *out, size_t sz, const char *tpl, const char *host, int port,
			int len, const char *hex);

/* GPIO reset (gpio.c) */
void gpio_init(void);
void gpio_reset(int on);
void gpio_close(void);

/* Bridge / FSM helpers (main.c) */
void pump(void);
void link_down(const char *why);
void fsm_goto(int st, int delay_ms);
void local_close(void);

#endif /* NBIOTD_H */
