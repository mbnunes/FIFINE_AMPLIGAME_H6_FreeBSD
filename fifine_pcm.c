/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * FreeBSD / GhostBSD sound(4) PCM & OSS Mixer child driver for
 * Fifine Headset (USB VID 0x3142, PID 0x0080).
 *
 * Attaches as a "pcm" child of "fifine_usb", exposing:
 *  - /dev/dspX   : Full-duplex PCM (Play 48kHz 16/24-bit Stereo,
 *                                   Rec 48/96/192kHz 16/24-bit Mono)
 *  - /dev/mixerX : Hardware UAC 1.0 mixer (vol -> FU49, mic -> FU50,
 *                                          monitor -> FU51)
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/module.h>
#include <sys/mutex.h>

#include <dev/sound/pcm/sound.h>
#include "mixer_if.h"

#include "fifine_reg.h"

/*
 * Supported hardware PCM formats (matching USB Interface 1 & 2 descriptors)
 */
static uint32_t fifine_play_fmt[] = {
	SND_FORMAT(AFMT_S16_LE, 2, 0),
	SND_FORMAT(AFMT_S24_LE, 2, 0),
	0
};

static struct pcmchan_caps fifine_play_caps = {
	.minspeed = 48000,
	.maxspeed = 48000,
	.fmtlist = fifine_play_fmt,
	.caps = 0,
};

static uint32_t fifine_rec_fmt[] = {
	SND_FORMAT(AFMT_S16_LE, 1, 0),
	SND_FORMAT(AFMT_S24_LE, 1, 0),
	0
};

static struct pcmchan_caps fifine_rec_caps = {
	.minspeed = 48000,
	.maxspeed = 192000,
	.fmtlist = fifine_rec_fmt,
	.caps = 0,
};

/*
 * PCM Channel Methods (channel_if.m)
 */
static void *
fifine_chan_init(kobj_t obj __unused, void *devinfo, struct snd_dbuf *b,
    struct pcm_channel *c, int dir)
{
	struct fifine_softc *sc = devinfo;
	struct fifine_chan *ch;

	ch = (dir == PCMDIR_PLAY) ? &sc->sc_play : &sc->sc_rec;
	ch->buf_maxsize = FIFINE_PCM_BUFSIZE;
	ch->buf = malloc(ch->buf_maxsize, M_DEVBUF, M_WAITOK | M_ZERO);

	if (sndbuf_setup(b, ch->buf, ch->buf_maxsize) != 0) {
		free(ch->buf, M_DEVBUF);
		ch->buf = NULL;
		return (NULL);
	}

	FIFINE_LOCK(sc);
	ch->pcm_ch = c;
	ch->pcm_buf = b;
	ch->bufsize = b->bufsize;
	ch->ptr = 0;
	FIFINE_UNLOCK(sc);

	return (ch);
}

static int
fifine_chan_free(kobj_t obj __unused, void *data)
{
	struct fifine_chan *ch = data;
	uint8_t *buf;

	fifine_chan_stop(ch->sc, ch);

	FIFINE_LOCK(ch->sc);
	buf = ch->buf;
	ch->buf = NULL;
	ch->bufsize = 0;
	ch->ptr = 0;
	ch->pcm_ch = NULL;
	ch->pcm_buf = NULL;
	FIFINE_UNLOCK(ch->sc);

	if (buf != NULL)
		free(buf, M_DEVBUF);

	return (0);
}

static int
fifine_chan_setformat(kobj_t obj __unused, void *data, uint32_t format)
{
	struct fifine_chan *ch = data;

	return (fifine_chan_setup(ch->sc, ch, format, ch->rate));
}

static uint32_t
fifine_chan_setspeed(kobj_t obj __unused, void *data, uint32_t speed)
{
	struct fifine_chan *ch = data;
	uint32_t chosen;

	if (ch->dir == PCMDIR_PLAY) {
		chosen = 48000;
	} else {
		/* Snap to discrete hardware capture rates: 48 / 96 / 192 kHz */
		if (speed >= 144000)
			chosen = 192000;
		else if (speed >= 72000)
			chosen = 96000;
		else
			chosen = 48000;
	}

	(void)fifine_chan_setup(ch->sc, ch, ch->format, chosen);
	return (chosen);
}

static uint32_t
fifine_chan_setblocksize(kobj_t obj __unused, void *data, uint32_t blocksize)
{
	struct fifine_chan *ch = data;
	uint32_t unit, blksz, blkcnt;

	/* Align blocksize to 8ms USB transfer granularity */
	unit = (ch->rate / 1000) * ch->bytes_per_frame * FIFINE_NFRAMES;
	if (unit == 0)
		unit = 1536;

	blksz = unit;
	if (blocksize > unit)
		blksz = (blocksize / unit) * unit;
	if (blksz > ch->buf_maxsize / 2)
		blksz = ((ch->buf_maxsize / 2) / unit) * unit;
	if (blksz < unit)
		blksz = unit;

	blkcnt = ch->buf_maxsize / blksz;
	if (blkcnt < 2)
		blkcnt = 2;

	(void)sndbuf_resize(ch->pcm_buf, blkcnt, blksz);

	/*
	 * Keep ch->bufsize strictly equal to snd_dbuf->bufsize so USB
	 * callbacks wrap at the exact same boundary as sound(4) chn_dmaupdate.
	 */
	FIFINE_LOCK(ch->sc);
	ch->bufsize = ch->pcm_buf->bufsize;
	ch->ptr = 0;
	FIFINE_UNLOCK(ch->sc);

	return (ch->pcm_buf->blksz);
}

static int
fifine_chan_trigger(kobj_t obj __unused, void *data, int go)
{
	struct fifine_chan *ch = data;

	if (!PCMTRIG_COMMON(go))
		return (0);

	switch (go) {
	case PCMTRIG_START:
		fifine_chan_start(ch->sc, ch);
		break;
	case PCMTRIG_STOP:
	case PCMTRIG_ABORT:
		fifine_chan_stop(ch->sc, ch);
		break;
	default:
		break;
	}

	return (0);
}

static uint32_t
fifine_chan_getptr(kobj_t obj __unused, void *data)
{
	struct fifine_chan *ch = data;
	uint32_t ptr;

	FIFINE_LOCK(ch->sc);
	ptr = (ch->bufsize > 0 && ch->ptr < ch->bufsize) ? ch->ptr : 0;
	FIFINE_UNLOCK(ch->sc);

	return (ptr);
}

static struct pcmchan_caps *
fifine_chan_getcaps(kobj_t obj __unused, void *data)
{
	struct fifine_chan *ch = data;

	return ((ch->dir == PCMDIR_PLAY) ?
	    &fifine_play_caps : &fifine_rec_caps);
}

static kobj_method_t fifine_chan_methods[] = {
	KOBJMETHOD(channel_init,		fifine_chan_init),
	KOBJMETHOD(channel_free,		fifine_chan_free),
	KOBJMETHOD(channel_setformat,		fifine_chan_setformat),
	KOBJMETHOD(channel_setspeed,		fifine_chan_setspeed),
	KOBJMETHOD(channel_setblocksize,	fifine_chan_setblocksize),
	KOBJMETHOD(channel_trigger,		fifine_chan_trigger),
	KOBJMETHOD(channel_getptr,		fifine_chan_getptr),
	KOBJMETHOD(channel_getcaps,		fifine_chan_getcaps),
	KOBJMETHOD_END
};
CHANNEL_DECLARE(fifine_chan);

/*
 * OSS Mixer Methods (mixer_if.m) -> UAC 1.0 Feature Units 49, 50, 51
 */
static int
fifine_mixer_init(struct snd_mixer *m)
{
	mix_setdevs(m, SOUND_MASK_VOLUME | SOUND_MASK_MIC |
	    SOUND_MASK_MONITOR);
	mix_setrecdevs(m, SOUND_MASK_MIC);
	return (0);
}

static int
fifine_mixer_set(struct snd_mixer *m, unsigned dev, unsigned left,
    unsigned right)
{
	struct fifine_softc *sc = mix_getdevinfo(m);
	uint32_t dirty = 0;

	if (left > 100)
		left = 100;
	if (right > 100)
		right = 100;

	FIFINE_LOCK(sc);
	switch (dev) {
	case SOUND_MIXER_VOLUME:
		sc->sc_mix.hp_left = (uint8_t)left;
		sc->sc_mix.hp_right = (uint8_t)right;
		sc->sc_mix.hp_mute = (left == 0 && right == 0) ? 1 : 0;
		dirty = FIFINE_MIX_DIRTY_HP_VOL | FIFINE_MIX_DIRTY_HP_MUTE;
		break;

	case SOUND_MIXER_MIC:
		sc->sc_mix.mic_vol = (uint8_t)left;
		sc->sc_mix.mic_mute = (left == 0) ? 1 : 0;
		dirty = FIFINE_MIX_DIRTY_MIC_VOL | FIFINE_MIX_DIRTY_MIC_MUTE;
		right = left;
		break;

	case SOUND_MIXER_MONITOR:
		if (!sc->sc_mix.side_inited) {
			/*
			 * FreeBSD mixer_init() applies a 75% default to
			 * SOUND_MIXER_MONITOR; keep sidetone muted on attach.
			 */
			sc->sc_mix.side_inited = 1;
			left = 0;
		}
		sc->sc_mix.side_vol = (uint8_t)left;
		sc->sc_mix.side_mute = (left == 0) ? 1 : 0;
		dirty = FIFINE_MIX_DIRTY_SIDE_VOL | FIFINE_MIX_DIRTY_SIDE_MUTE;
		right = left;
		break;

	default:
		FIFINE_UNLOCK(sc);
		return (0);
	}

	if (dirty != 0)
		fifine_mixer_schedule(sc, dirty);
	FIFINE_UNLOCK(sc);

	return (left | (right << 8));
}

static uint32_t
fifine_mixer_setrecsrc(struct snd_mixer *m __unused, uint32_t src __unused)
{
	/* Hardware Selector Unit 33 has a single input pin: FU 50 (Mic) */
	return (SOUND_MASK_MIC);
}

static kobj_method_t fifine_mixer_methods[] = {
	KOBJMETHOD(mixer_init,		fifine_mixer_init),
	KOBJMETHOD(mixer_set,		fifine_mixer_set),
	KOBJMETHOD(mixer_setrecsrc,	fifine_mixer_setrecsrc),
	KOBJMETHOD_END
};
MIXER_DECLARE(fifine_mixer);

/*
 * Child "pcm" Newbus Driver Methods
 */
static int
fifine_pcm_probe(device_t dev)
{
	device_set_desc(dev, "Fifine Headset USB Audio");
	return (BUS_PROBE_DEFAULT);
}

static int
fifine_pcm_attach(device_t dev)
{
	struct fifine_softc *sc = device_get_ivars(dev);
	char status[SND_STATUSLEN];

	snprintf(status, sizeof(status), "on %s",
	    device_get_nameunit(device_get_parent(dev)));

	/*
	 * FreeBSD 14.3+ / 15-CURRENT split pcm_register() into pcm_init()
	 * followed by pcm_register(dev, status). Support both KPIs cleanly.
	 */
#if __FreeBSD_version >= 1500023 || \
    (__FreeBSD_version >= 1402500 && __FreeBSD_version < 1500000)
	pcm_init(dev, sc);
	pcm_addchan(dev, PCMDIR_PLAY, &fifine_chan_class, sc);
	pcm_addchan(dev, PCMDIR_REC, &fifine_chan_class, sc);

	if (mixer_init(dev, &fifine_mixer_class, sc) != 0) {
		device_printf(dev, "mixer_init failed\n");
		return (ENXIO);
	}

	if (pcm_register(dev, status) != 0) {
		device_printf(dev, "pcm_register failed\n");
		return (ENXIO);
	}
#else
	if (pcm_register(dev, sc, 1, 1) != 0) {
		device_printf(dev, "pcm_register failed\n");
		return (ENXIO);
	}

	pcm_addchan(dev, PCMDIR_PLAY, &fifine_chan_class, sc);
	pcm_addchan(dev, PCMDIR_REC, &fifine_chan_class, sc);

	if (mixer_init(dev, &fifine_mixer_class, sc) != 0) {
		device_printf(dev, "mixer_init failed\n");
		pcm_unregister(dev);
		return (ENXIO);
	}

	pcm_setstatus(dev, status);
#endif

	return (0);
}

static int
fifine_pcm_detach(device_t dev)
{
	int err;

	err = pcm_unregister(dev);
	if (err != 0)
		return (err);

	return (0);
}

static device_method_t fifine_pcm_methods[] = {
	DEVMETHOD(device_probe,		fifine_pcm_probe),
	DEVMETHOD(device_attach,	fifine_pcm_attach),
	DEVMETHOD(device_detach,	fifine_pcm_detach),
	DEVMETHOD_END
};

static driver_t fifine_pcm_driver = {
	.name = "pcm",
	.methods = fifine_pcm_methods,
	.size = PCM_SOFTC_SIZE,
};

#if __FreeBSD_version < 1400058
DRIVER_MODULE(fifine_pcm, fifine_usb, fifine_pcm_driver, pcm_devclass,
    NULL, NULL);
#else
DRIVER_MODULE(fifine_pcm, fifine_usb, fifine_pcm_driver, NULL, NULL);
#endif
MODULE_DEPEND(fifine_pcm, sound, SOUND_MINVER, SOUND_PREFVER, SOUND_MAXVER);
MODULE_DEPEND(fifine_pcm, fifine_usb, 1, 1, 1);
MODULE_VERSION(fifine_pcm, 1);
