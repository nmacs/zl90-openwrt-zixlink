CFLAGS  ?= -O2 -Wall -Wextra -std=gnu11
LDLIBS  ?= -luci -lubox -lblobmsg_json
modemd: main.c
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $< $(LDLIBS)
clean:
	rm -f modemd
