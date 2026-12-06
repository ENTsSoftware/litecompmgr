PACKAGES = x11 x11-xcb xcb xcb-present xcomposite xfixes xdamage xrender
LIBS = `pkg-config --libs ${PACKAGES}` -lm
INCS = `pkg-config --cflags ${PACKAGES}`
CFLAGS ?= -O2 -flto -pipe
CFLAGS += -Wall -fno-plt -std=gnu11 -MMD -MP
PREFIX = /usr/local
MANDIR = ${PREFIX}/share/man/man1

OBJS=litecompmgr.o comp_rect.o cm-root.o cm-global.o cm-util.o cm-window.o cm-event.o
DEPS=$(OBJS:.o=.d)

.c.o:
	$(CC) $(CFLAGS) $(INCS) -c $*.c

litecompmgr: $(OBJS)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(OBJS) $(LIBS)

install: litecompmgr
	@mkdir -p "${PREFIX}/bin"
	@cp litecompmgr "${PREFIX}/bin"
	@mkdir -p "${MANDIR}"
	@cp litecompmgr.1 "${MANDIR}"

uninstall:
	@rm -f "${PREFIX}/bin/litecompmgr"
	@rm -f "${MANDIR}/litecompmgr.1"

clean:
	rm -f $(OBJS) $(DEPS) litecompmgr
	rm -f tests/test_core tests/litecompmgr-asan tests/xclient tests/*.log

check:
	sh tests/run-unit.sh

check-integration:
	sh tests/run-integration.sh

-include $(DEPS)

.PHONY: uninstall clean check check-integration
