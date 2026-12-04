# Native FreeBSD / GhostBSD Kernel Module Makefile for Fifine Headset (3142:0080)
#
# Build:   make
# Install: sudo make install
# Load:    sudo kldload snd_fifine

KMOD=	snd_fifine
SRCS=	fifine_usb.c fifine_pcm.c
SRCS+=	bus_if.h device_if.h usb_if.h channel_if.h mixer_if.h opt_usb.h

# Optional: enable extra compiler warnings during development
# Note: FreeBSD's DEFINE_CLASS_0 (CHANNEL_DECLARE/MIXER_DECLARE) omits the 'refs' field.
CFLAGS+= -Wall -Wextra -Wno-missing-field-initializers

load: ${KMOD}.ko
	kldload ./${KMOD}.ko

unload:
	kldunload ${KMOD}

install-devd:
	install -m 0644 devd/fifine_headset.conf /usr/local/etc/devd/fifine_headset.conf
	service devd restart

.include <bsd.kmod.mk>
