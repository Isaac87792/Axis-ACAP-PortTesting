PROG1	= port_testing
OBJS1	= main.c peers.c match.c pong.c battleship.c check.c events.c net.c crypto.c kit_resources.c kit_log.c kit_apps.c kit_configio.c ACAP.c cJSON.c
PROGS	= $(PROG1)

PKGS = glib-2.0 gio-2.0 axevent axparameter fcgi libcurl openssl

CFLAGS += $(shell PKG_CONFIG_PATH=$(PKG_CONFIG_PATH) pkg-config --cflags $(PKGS))
LDLIBS += $(shell PKG_CONFIG_PATH=$(PKG_CONFIG_PATH) pkg-config --libs $(PKGS))
LDLIBS  += -s -lm -ldl -lpthread
CFLAGS += -Wall -Wno-format-overflow -O2

all:	$(PROGS)

$(PROG1): $(OBJS1)
	$(CC) $(CFLAGS) $(LDFLAGS) $^ $(LDLIBS) -o $@

clean:
	rm -rf $(PROGS) *.o $(LIBDIR) *.eap* *_LICENSE.txt
