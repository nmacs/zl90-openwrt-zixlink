/* gpio.c - modem reset line: GPIO chardev v2, legacy sysfs, or external command
 */
#include "nbiotd.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/gpio.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

static int chip_fd = -1, line_fd = -1, sysfs_fd = -1;

void gpio_init(void)
{
	const char *spec = cfg.gpio;

	if (!spec[0] || line_fd >= 0 || sysfs_fd >= 0 || cfg.reset_cmd[0]) {
		return;
	}

	const char *colon = strchr(spec, ':');
	if (colon) {
		/* Character device: "gpiochipN:offset" (kernel 5.10+, preferred) */
		char path[64];
		int off = atoi(colon + 1);

		snprintf(path, sizeof path, "/dev/%.*s", (int)(colon - spec), spec);
		chip_fd = open(path, O_RDONLY | O_CLOEXEC);
		if (chip_fd < 0) {
			ERR("open %s: %s", path, strerror(errno));
			return;
		}
#ifdef GPIO_V2_GET_LINE_IOCTL
		struct gpio_v2_line_request req;
		memset(&req, 0, sizeof req);
		req.offsets[0] = (uint32_t)off;
		req.num_lines = 1;
		req.config.flags = GPIO_V2_LINE_FLAG_OUTPUT |
						   (cfg.reset_low ? GPIO_V2_LINE_FLAG_ACTIVE_LOW : 0);
		req.config.num_attrs = 1;
		req.config.attrs[0].mask = 1;
		req.config.attrs[0].attr.id = GPIO_V2_LINE_ATTR_ID_OUTPUT_VALUES;
		req.config.attrs[0].attr.values = 0; /* start deasserted */
		snprintf(req.consumer, sizeof req.consumer, "nbiotd");

		if (ioctl(chip_fd, GPIO_V2_GET_LINE_IOCTL, &req) < 0) {
			ERR("GPIO_V2_GET_LINE %s:%d: %s", path, off, strerror(errno));
			close(chip_fd);
			chip_fd = -1;
			return;
		}
		line_fd = req.fd;
		INF("reset line %s:%d active-%s ready", path, off,
			cfg.reset_low ? "low" : "high");
#else
		ERR("kernel headers without GPIO v2; use reset_cmd instead");
		close(chip_fd);
		chip_fd = -1;
#endif
		return;
	}

	/* Legacy sysfs fallback: plain GPIO number */
	int num = atoi(spec);
	char p[96];
	int f;

	f = open("/sys/class/gpio/export", O_WRONLY);
	if (f >= 0) {
		if (dprintf(f, "%d", num) < 0) { /* already exported is fine */
		}
		close(f);
	}
	snprintf(p, sizeof p, "/sys/class/gpio/gpio%d/direction", num);
	f = open(p, O_WRONLY);
	if (f >= 0) {
		if (dprintf(f, "%s", cfg.reset_low ? "high" : "low") < 0) {
		}
		close(f);
	}
	snprintf(p, sizeof p, "/sys/class/gpio/gpio%d/value", num);
	sysfs_fd = open(p, O_WRONLY);
	if (sysfs_fd < 0) {
		ERR("gpio%d sysfs: %s (try reset_gpio=gpiochipN:M)", num,
			strerror(errno));
	} else {
		INF("reset line gpio%d (sysfs) active-%s ready", num,
			cfg.reset_low ? "low" : "high");
	}
}

void gpio_reset(int on)
{
	/* External command must perform the whole pulse itself */
	if (cfg.reset_cmd[0]) {
		if (on) {
			int r = system(cfg.reset_cmd);
			if (r) {
				ERR("reset_cmd exited with %d", r);
			}
		}
		return;
	}

#ifdef GPIO_V2_LINE_SET_VALUES_IOCTL
	if (line_fd >= 0) {
		struct gpio_v2_line_values v;
		memset(&v, 0, sizeof v);
		v.mask = 1;
		v.bits = on ? 1 : 0;
		if (ioctl(line_fd, GPIO_V2_LINE_SET_VALUES_IOCTL, &v) < 0) {
			ERR("gpio set: %s", strerror(errno));
		}
		return;
	}
#endif

	if (sysfs_fd >= 0) {
		if (dprintf(sysfs_fd, "%d", cfg.reset_low ? !on : !!on) < 0) {
			ERR("gpio sysfs write: %s", strerror(errno));
		}
	}
}

void gpio_close(void)
{
	if (line_fd >= 0) {
		gpio_reset(0);
		close(line_fd);
		line_fd = -1;
	}
	if (chip_fd >= 0) {
		close(chip_fd);
		chip_fd = -1;
	}
	if (sysfs_fd >= 0) {
		gpio_reset(0);
		close(sysfs_fd);
		sysfs_fd = -1;
	}
}
