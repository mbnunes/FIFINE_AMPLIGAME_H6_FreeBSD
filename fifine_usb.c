/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Native FreeBSD / GhostBSD USB core driver for Fifine Headset (3142:0080).
 *
 * Manages:
 *  - USB probe/attach/detach on uhub (BUS_PROBE_SPECIFIC > generic uaudio)
 *  - Claiming Audio Control (IF 0), Playback (IF 1), Capture (IF 2), HID (IF 3)
 *  - Double-buffered Isochronous OUT (EP 0x01) & IN (EP 0x82) audio transfers
 *  - UAC 1.0 Control requests (Sampling Frequency, Feature Units 49/50/51)
 *  - HID Interrupt IN (EP 0x83) inline volume/mute/media buttons + devctl
 *  - Child "pcm" device creation for FreeBSD sound(4) / OSS (/dev/dspX)
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/conf.h>
#include <sys/devctl.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/module.h>
#include <sys/mutex.h>
#include <sys/sysctl.h>
#include <sys/taskqueue.h>

#include <dev/usb/usb.h>
#include <dev/usb/usbdi.h>
#include <dev/usb/usbdi_util.h>

#include <dev/sound/pcm/sound.h>

#include "fifine_reg.h"

#define FIFINE_DPRINTF(sc, fmt, ...) do {			\
	if ((sc)->sc_debug)					\
		device_printf((sc)->sc_dev, fmt, ##__VA_ARGS__);\
} while (0)

static device_probe_t	fifine_usb_probe;
static device_attach_t	fifine_usb_attach;
static device_detach_t	fifine_usb_detach;

static usb_callback_t	fifine_play_callback;
static usb_callback_t	fifine_rec_callback;
static usb_callback_t	fifine_hid_callback;

static void		fifine_mix_task_fn(void *arg, int pending);
static void		fifine_play_cfg_task_fn(void *arg, int pending);
static void		fifine_rec_cfg_task_fn(void *arg, int pending);

static const STRUCT_USB_HOST_ID fifine_devs[] = {
	{
		USB_VPI(FIFINE_VENDOR_ID, FIFINE_PRODUCT_ID, 0),
		USB_IFACE_CLASS(UICLASS_AUDIO),
		USB_IFACE_SUBCLASS(UISUBCLASS_AUDIOCONTROL),
	},
};

/* HID Interrupt IN transfer configuration (Interface 3, EP 0x83) */
static const struct usb_config fifine_hid_config[1] = {
	[0] = {
		.type = UE_INTERRUPT,
		.endpoint = FIFINE_EP_HID,
		.direction = UE_DIR_IN,
		.bufsize = FIFINE_HID_REPORT_LEN,
		.flags = { .short_xfer_ok = 1, },
		.callback = &fifine_hid_callback,
	},
};

/*
 * UAC 1.0 Control Helpers (must be called from sleepable context, no mutex held)
 */

static usb_error_t
fifine_uac_set_rate(struct fifine_softc *sc, uint8_t ep, uint32_t rate)
{
	struct usb_device_request req;
	uint8_t data[3];

	req.bmRequestType = UT_WRITE_CLASS_ENDPOINT;
	req.bRequest = FIFINE_UAC_SET_CUR;
	USETW(req.wValue, (FIFINE_EP_SAMPLING_FREQ_CTRL << 8));
	USETW(req.wIndex, ep);
	USETW(req.wLength, 3);

	data[0] = (uint8_t)(rate & 0xff);
	data[1] = (uint8_t)((rate >> 8) & 0xff);
	data[2] = (uint8_t)((rate >> 16) & 0xff);

	return (usbd_do_request_flags(sc->sc_udev, NULL, &req, data,
	    0, NULL, 1000));
}

static usb_error_t
fifine_uac_set_mute(struct fifine_softc *sc, uint8_t unit_id, uint8_t ch,
    uint8_t mute)
{
	struct usb_device_request req;
	uint8_t val = mute ? 1 : 0;

	req.bmRequestType = UT_WRITE_CLASS_INTERFACE;
	req.bRequest = FIFINE_UAC_SET_CUR;
	USETW(req.wValue, (FIFINE_FU_MUTE_CONTROL << 8) | ch);
	USETW(req.wIndex, ((uint16_t)unit_id << 8) | FIFINE_IFACE_AC);
	USETW(req.wLength, 1);

	return (usbd_do_request_flags(sc->sc_udev, NULL, &req, &val,
	    0, NULL, 1000));
}

static usb_error_t
fifine_uac_set_vol(struct fifine_softc *sc, uint8_t unit_id, uint8_t ch,
    int16_t db_256)
{
	struct usb_device_request req;
	uint8_t data[2];

	req.bmRequestType = UT_WRITE_CLASS_INTERFACE;
	req.bRequest = FIFINE_UAC_SET_CUR;
	USETW(req.wValue, (FIFINE_FU_VOLUME_CONTROL << 8) | ch);
	USETW(req.wIndex, ((uint16_t)unit_id << 8) | FIFINE_IFACE_AC);
	USETW(req.wLength, 2);

	data[0] = (uint8_t)(db_256 & 0xff);
	data[1] = (uint8_t)((db_256 >> 8) & 0xff);

	return (usbd_do_request_flags(sc->sc_udev, NULL, &req, data,
	    0, NULL, 1000));
}

static int16_t
fifine_oss_to_hw_vol(uint8_t pct, int16_t hw_min, int16_t hw_max)
{
	int32_t span;

	if (pct >= 100)
		return (hw_max);
	if (pct == 0)
		return (hw_min);

	span = (int32_t)hw_max - (int32_t)hw_min;
	return ((int16_t)((int32_t)hw_min + (span * (int32_t)pct) / 100));
}

/*
 * Async mixer worker: applies dirty OSS mixer values to UAC 1.0 Feature Units.
 */
static void
fifine_mix_task_fn(void *arg, int pending __unused)
{
	struct fifine_softc *sc = arg;
	struct fifine_mixer_state snap;
	usb_error_t err;
	int16_t vol;

	FIFINE_LOCK(sc);
	if (sc->sc_detaching) {
		FIFINE_UNLOCK(sc);
		return;
	}
	snap = sc->sc_mix;
	sc->sc_mix.dirty = 0;
	FIFINE_UNLOCK(sc);

	if (snap.dirty & FIFINE_MIX_DIRTY_HP_MUTE) {
		err = fifine_uac_set_mute(sc, FIFINE_UNIT_FU_HP_PLAY, 0,
		    snap.hp_mute);
		if (err != USB_ERR_NORMAL_COMPLETION)
			FIFINE_DPRINTF(sc, "FU49 mute error: %s\n",
			    usbd_errstr(err));
	}

	if (snap.dirty & FIFINE_MIX_DIRTY_HP_VOL) {
		vol = fifine_oss_to_hw_vol(snap.hp_left,
		    FIFINE_HP_VOL_MIN, FIFINE_HP_VOL_MAX);
		(void)fifine_uac_set_vol(sc, FIFINE_UNIT_FU_HP_PLAY, 1, vol);

		vol = fifine_oss_to_hw_vol(snap.hp_right,
		    FIFINE_HP_VOL_MIN, FIFINE_HP_VOL_MAX);
		(void)fifine_uac_set_vol(sc, FIFINE_UNIT_FU_HP_PLAY, 2, vol);
	}

	if (snap.dirty & FIFINE_MIX_DIRTY_MIC_MUTE) {
		(void)fifine_uac_set_mute(sc, FIFINE_UNIT_FU_MIC_REC, 0,
		    snap.mic_mute);
	}

	if (snap.dirty & FIFINE_MIX_DIRTY_MIC_VOL) {
		vol = fifine_oss_to_hw_vol(snap.mic_vol,
		    FIFINE_MIC_VOL_MIN, FIFINE_MIC_VOL_MAX);
		(void)fifine_uac_set_vol(sc, FIFINE_UNIT_FU_MIC_REC, 0, vol);
	}

	if (snap.dirty & FIFINE_MIX_DIRTY_SIDE_MUTE) {
		(void)fifine_uac_set_mute(sc, FIFINE_UNIT_FU_MIC_SIDE, 0,
		    snap.side_mute);
	}

	if (snap.dirty & FIFINE_MIX_DIRTY_SIDE_VOL) {
		vol = fifine_oss_to_hw_vol(snap.side_vol,
		    FIFINE_MIC_VOL_MIN, FIFINE_MIC_VOL_MAX);
		(void)fifine_uac_set_vol(sc, FIFINE_UNIT_FU_MIC_SIDE, 0, vol);
	}
}

void
fifine_mixer_schedule(struct fifine_softc *sc, uint32_t dirty_mask)
{
	FIFINE_LOCK_ASSERT(sc);

	if (sc->sc_detaching || sc->sc_tq == NULL)
		return;

	sc->sc_mix.dirty |= dirty_mask;
	taskqueue_enqueue(sc->sc_tq, &sc->sc_mix_task);
}

/*
 * Isochronous Playback Callback (EP 0x01 OUT, 48000 Hz, 2ch, 16-bit or 24-bit)
 */
static void
fifine_play_callback(struct usb_xfer *xfer, usb_error_t error)
{
	struct fifine_chan *ch = usbd_xfer_softc(xfer);
	struct fifine_softc *sc = ch->sc;
	struct usb_page_cache *pc;
	uint32_t frame_bytes, offset, n, chunk;
	int i;

	FIFINE_LOCK_ASSERT(sc);

	switch (USB_GET_STATE(xfer)) {
	case USB_ST_TRANSFERRED:
	case USB_ST_SETUP:
tr_setup:
		if (ch->pcm_ch != NULL && ch->running && !sc->sc_detaching) {
			FIFINE_UNLOCK(sc);
			chn_intr(ch->pcm_ch);
			FIFINE_LOCK(sc);
		}

		if (!ch->running || sc->sc_detaching || ch->buf == NULL ||
		    ch->bufsize == 0)
			return;

		/*
		 * Full-Speed Isoch OUT at 48000 Hz = exactly 48 samples/ms:
		 *  - Alt 1 (16-bit stereo): 48 * 4 = 192 bytes/frame
		 *  - Alt 2 (24-bit stereo): 48 * 6 = 288 bytes/frame
		 */
		frame_bytes = (ch->rate / 1000) * ch->bytes_per_frame;
		usbd_xfer_set_frames(xfer, FIFINE_NFRAMES);
		pc = usbd_xfer_get_frame(xfer, 0);
		offset = 0;

		if (ch->ptr >= ch->bufsize)
			ch->ptr = 0;

		for (i = 0; i < FIFINE_NFRAMES; i++) {
			n = frame_bytes;
			usbd_xfer_set_frame_len(xfer, i, n);

			while (n > 0) {
				chunk = ch->bufsize - ch->ptr;
				if (chunk > n)
					chunk = n;
				usbd_copy_in(pc, offset, ch->buf + ch->ptr,
				    chunk);
				ch->ptr += chunk;
				if (ch->ptr >= ch->bufsize)
					ch->ptr = 0;
				offset += chunk;
				n -= chunk;
			}
		}

		usbd_transfer_submit(xfer);
		break;

	default:
		if (error != USB_ERR_CANCELLED) {
			ch->xruns++;
			FIFINE_DPRINTF(sc, "play xfer error: %s\n",
			    usbd_errstr(error));
			if (ch->running && !sc->sc_detaching)
				goto tr_setup;
		}
		break;
	}
}

/*
 * Isochronous Capture Callback (EP 0x82 IN, Mono, 48/96/192 kHz, 16/24-bit)
 */
static void
fifine_rec_callback(struct usb_xfer *xfer, usb_error_t error)
{
	struct fifine_chan *ch = usbd_xfer_softc(xfer);
	struct fifine_softc *sc = ch->sc;
	struct usb_page_cache *pc;
	uint32_t frame_max, offset0, offset1, flen, chunk, n;
	int i, nframes;

	FIFINE_LOCK_ASSERT(sc);

	switch (USB_GET_STATE(xfer)) {
	case USB_ST_TRANSFERRED:
		if (ch->running && !sc->sc_detaching && ch->buf != NULL &&
		    ch->bufsize > 0) {
			pc = usbd_xfer_get_frame(xfer, 0);
			usbd_xfer_status(xfer, NULL, NULL, &nframes, NULL);
			frame_max = usbd_xfer_max_framelen(xfer);
			offset0 = 0;

			if (ch->ptr >= ch->bufsize)
				ch->ptr = 0;

			for (i = 0; i < nframes; i++) {
				offset1 = offset0;
				flen = usbd_xfer_frame_len(xfer, i);
				if (flen > frame_max)
					flen = frame_max;
				if (ch->bytes_per_frame > 0)
					flen -= flen % ch->bytes_per_frame;
				n = flen;
				while (n > 0) {
					chunk = ch->bufsize - ch->ptr;
					if (chunk > n)
						chunk = n;
					usbd_copy_out(pc, offset1,
					    ch->buf + ch->ptr, chunk);
					ch->ptr += chunk;
					if (ch->ptr >= ch->bufsize)
						ch->ptr = 0;
					offset1 += chunk;
					n -= chunk;
				}
				offset0 += frame_max;
			}

			if (ch->pcm_ch != NULL) {
				FIFINE_UNLOCK(sc);
				chn_intr(ch->pcm_ch);
				FIFINE_LOCK(sc);
			}
		}
		/* FALLTHROUGH */

	case USB_ST_SETUP:
tr_setup:
		if (!ch->running || sc->sc_detaching)
			return;

		frame_max = usbd_xfer_max_framelen(xfer);
		usbd_xfer_set_frames(xfer, FIFINE_NFRAMES);
		for (i = 0; i < FIFINE_NFRAMES; i++)
			usbd_xfer_set_frame_len(xfer, i, frame_max);

		usbd_transfer_submit(xfer);
		break;

	default:
		if (error != USB_ERR_CANCELLED) {
			ch->xruns++;
			FIFINE_DPRINTF(sc, "rec xfer error: %s\n",
			    usbd_errstr(error));
			if (ch->running && !sc->sc_detaching)
				goto tr_setup;
		}
		break;
	}
}

/*
 * Sleepable channel configuration workers (run on sc->sc_tq)
 */
static void
fifine_chan_configure_locked_free(struct fifine_softc *sc,
    struct fifine_chan *ch, uint8_t iface, uint8_t ep,
    usb_callback_t *cb, uint8_t dir_flag)
{
	struct usb_config cfg[FIFINE_NBUFS];
	struct usb_xfer *tmp_xfer[FIFINE_NBUFS];
	uint8_t ifaces[1];
	uint32_t maxpkt, rate;
	uint8_t alt, running, need_teardown;
	int idle_alt0;
	usb_error_t err;
	int i;

	FIFINE_LOCK(sc);
	if (sc->sc_detaching) {
		FIFINE_UNLOCK(sc);
		return;
	}
	running = ch->running;
	idle_alt0 = sc->sc_idle_alt0;
	alt = running ? ch->alt : (idle_alt0 ? FIFINE_ALT_ZERO : ch->active_alt);
	rate = ch->rate;
	need_teardown = ((!running && idle_alt0 && ch->active_alt != FIFINE_ALT_ZERO) ||
	    (running && ch->active_alt != alt));

	if (need_teardown) {
		for (i = 0; i < FIFINE_NBUFS; i++) {
			tmp_xfer[i] = ch->xfer[i];
			ch->xfer[i] = NULL;
		}
		ch->active_alt = FIFINE_ALT_ZERO;
		ch->active_rate = 0;
	}
	FIFINE_UNLOCK(sc);

	/* Tear down old USB transfers if stopping (idle_alt0) or switching alt */
	if (need_teardown) {
		usbd_transfer_unsetup(tmp_xfer, FIFINE_NBUFS);

		err = usbd_set_alt_interface_index(sc->sc_udev, iface, alt);
		if (err != USB_ERR_NORMAL_COMPLETION) {
			device_printf(sc->sc_dev,
			    "failed to set iface %u alt %u: %s\n",
			    iface, alt, usbd_errstr(err));
			return;
		}
	}

	if (!running)
		return;

	/* Configure endpoint sampling frequency via UAC 1.0 SET_CUR when needed */
	if (ch->active_alt != alt || ch->active_rate != rate) {
		err = fifine_uac_set_rate(sc, ep, rate);
		if (err != USB_ERR_NORMAL_COMPLETION) {
			FIFINE_DPRINTF(sc,
			    "SET_CUR rate %u on ep 0x%02x failed: %s\n",
			    rate, ep, usbd_errstr(err));
		}
		ch->active_rate = rate;
	}

	/* Allocate transfers if not already set up for this alt setting */
	if (ch->active_alt != alt) {
		if (dir_flag == UE_DIR_OUT) {
			maxpkt = (alt == FIFINE_ALT_24BIT) ?
			    FIFINE_PLAY_MAXPKT_24 : FIFINE_PLAY_MAXPKT_16;
		} else {
			maxpkt = (alt == FIFINE_ALT_24BIT) ?
			    FIFINE_REC_MAXPKT_24 : FIFINE_REC_MAXPKT_16;
		}

		memset(cfg, 0, sizeof(cfg));
		memset(tmp_xfer, 0, sizeof(tmp_xfer));
		for (i = 0; i < FIFINE_NBUFS; i++) {
			cfg[i].type = UE_ISOCHRONOUS;
			cfg[i].endpoint = ep;
			cfg[i].direction = dir_flag;
			cfg[i].frames = FIFINE_NFRAMES;
			cfg[i].bufsize = maxpkt * FIFINE_NFRAMES;
			cfg[i].flags.short_xfer_ok = 1;
			cfg[i].callback = cb;
		}

		ifaces[0] = iface;
		err = usbd_transfer_setup(sc->sc_udev, ifaces, tmp_xfer,
		    cfg, FIFINE_NBUFS, ch, &sc->sc_mtx);
		if (err != USB_ERR_NORMAL_COMPLETION) {
			device_printf(sc->sc_dev,
			    "usbd_transfer_setup(ep 0x%02x) failed: %s\n",
			    ep, usbd_errstr(err));
			return;
		}

		FIFINE_LOCK(sc);
		if (sc->sc_detaching) {
			FIFINE_UNLOCK(sc);
			usbd_transfer_unsetup(tmp_xfer, FIFINE_NBUFS);
			return;
		}
		for (i = 0; i < FIFINE_NBUFS; i++)
			ch->xfer[i] = tmp_xfer[i];
		ch->active_alt = alt;
		FIFINE_UNLOCK(sc);
	}

	FIFINE_LOCK(sc);
	if (ch->running && !sc->sc_detaching) {
		for (i = 0; i < FIFINE_NBUFS; i++) {
			if (ch->xfer[i] != NULL)
				usbd_transfer_start(ch->xfer[i]);
		}
	}
	FIFINE_UNLOCK(sc);
}

static void
fifine_play_cfg_task_fn(void *arg, int pending __unused)
{
	struct fifine_chan *ch = arg;

	fifine_chan_configure_locked_free(ch->sc, ch, FIFINE_IFACE_PLAY,
	    FIFINE_EP_PLAY, fifine_play_callback, UE_DIR_OUT);
}

static void
fifine_rec_cfg_task_fn(void *arg, int pending __unused)
{
	struct fifine_chan *ch = arg;

	fifine_chan_configure_locked_free(ch->sc, ch, FIFINE_IFACE_REC,
	    FIFINE_EP_REC, fifine_rec_callback, UE_DIR_IN);
}

/*
 * Channel control entry points called by fifine_pcm.c (non-blocking)
 */
int
fifine_chan_setup(struct fifine_softc *sc, struct fifine_chan *ch,
    uint32_t format, uint32_t rate)
{
	uint8_t alt, bpf;

	if (ch->dir == PCMDIR_PLAY) {
		if (rate != 48000)
			return (EINVAL);
		if (AFMT_ENCODING(format) == AFMT_S24_LE) {
			alt = FIFINE_ALT_24BIT;
			bpf = 6; /* 2ch * 3 bytes */
		} else {
			alt = FIFINE_ALT_16BIT;
			bpf = 4; /* 2ch * 2 bytes */
		}
	} else {
		if (rate != 48000 && rate != 96000 && rate != 192000)
			return (EINVAL);
		if (AFMT_ENCODING(format) == AFMT_S24_LE) {
			alt = FIFINE_ALT_24BIT;
			bpf = 3; /* 1ch * 3 bytes */
		} else {
			alt = FIFINE_ALT_16BIT;
			bpf = 2; /* 1ch * 2 bytes */
		}
	}

	FIFINE_LOCK(sc);
	ch->format = format;
	ch->rate = rate;
	ch->alt = alt;
	ch->bytes_per_frame = bpf;
	FIFINE_UNLOCK(sc);

	return (0);
}

void
fifine_chan_start(struct fifine_softc *sc, struct fifine_chan *ch)
{
	FIFINE_LOCK(sc);
	if (!sc->sc_detaching) {
		if (ch->pcm_buf != NULL && ch->pcm_buf->bufsize > 0)
			ch->bufsize = ch->pcm_buf->bufsize;
		ch->ptr = 0;
		ch->running = 1;
		taskqueue_enqueue(sc->sc_tq, &ch->cfg_task);
	}
	FIFINE_UNLOCK(sc);
}

void
fifine_chan_stop(struct fifine_softc *sc, struct fifine_chan *ch)
{
	int i;

	FIFINE_LOCK(sc);
	ch->running = 0;
	for (i = 0; i < FIFINE_NBUFS; i++) {
		if (ch->xfer[i] != NULL)
			usbd_transfer_stop(ch->xfer[i]);
	}
	if (!sc->sc_detaching && sc->sc_tq != NULL)
		taskqueue_enqueue(sc->sc_tq, &ch->cfg_task);
	FIFINE_UNLOCK(sc);
}

static void
fifine_hid_notify(struct fifine_softc *sc, const char *type)
{
	char data[64];
	int pcm_unit;

	pcm_unit = (sc->sc_pcm_dev != NULL) ?
	    device_get_unit(sc->sc_pcm_dev) : -1;

	snprintf(data, sizeof(data), "pcm=%d vol=%u mute=%u",
	    pcm_unit, sc->sc_mix.hp_left, sc->sc_mix.hp_mute);
	devctl_notify("FIFINE", "HID", type, data);
}

/*
 * HID Inline Controller Callback (Interface 3, EP 0x83 IN Interrupt)
 */
static void
fifine_hid_callback(struct usb_xfer *xfer, usb_error_t error)
{
	struct fifine_softc *sc = usbd_xfer_softc(xfer);
	struct usb_page_cache *pc;
	uint8_t report[FIFINE_HID_REPORT_LEN];
	uint8_t pressed, btn;
	int actlen;

	FIFINE_LOCK_ASSERT(sc);

	switch (USB_GET_STATE(xfer)) {
	case USB_ST_TRANSFERRED:
		usbd_xfer_status(xfer, &actlen, NULL, NULL, NULL);
		if (actlen >= 1 && sc->sc_hid_enabled && !sc->sc_detaching) {
			pc = usbd_xfer_get_frame(xfer, 0);
			usbd_copy_out(pc, 0, report,
			    min(actlen, FIFINE_HID_REPORT_LEN));

			btn = report[0];
			pressed = btn & ~sc->sc_hid_last;
			sc->sc_hid_last = btn;

			if (pressed & FIFINE_HID_VOL_UP) {
				sc->sc_mix.hp_left = min(100,
				    sc->sc_mix.hp_left + 5);
				sc->sc_mix.hp_right = min(100,
				    sc->sc_mix.hp_right + 5);
				sc->sc_mix.hp_mute = 0;
				fifine_mixer_schedule(sc,
				    FIFINE_MIX_DIRTY_HP_VOL |
				    FIFINE_MIX_DIRTY_HP_MUTE);
				fifine_hid_notify(sc, "VOL_UP");
			}
			if (pressed & FIFINE_HID_VOL_DOWN) {
				sc->sc_mix.hp_left = (sc->sc_mix.hp_left >= 5) ?
				    sc->sc_mix.hp_left - 5 : 0;
				sc->sc_mix.hp_right = (sc->sc_mix.hp_right >= 5) ?
				    sc->sc_mix.hp_right - 5 : 0;
				fifine_mixer_schedule(sc,
				    FIFINE_MIX_DIRTY_HP_VOL);
				fifine_hid_notify(sc, "VOL_DOWN");
			}
			if (pressed & FIFINE_HID_MUTE) {
				sc->sc_mix.hp_mute ^= 1;
				fifine_mixer_schedule(sc,
				    FIFINE_MIX_DIRTY_HP_MUTE);
				fifine_hid_notify(sc, "MUTE");
			}
			if (pressed & FIFINE_HID_PLAY_PAUSE)
				fifine_hid_notify(sc, "PLAY_PAUSE");
			if (pressed & FIFINE_HID_SCAN_NEXT)
				fifine_hid_notify(sc, "NEXT");
			if (pressed & FIFINE_HID_SCAN_PREV)
				fifine_hid_notify(sc, "PREV");
			if (pressed & FIFINE_HID_STOP)
				fifine_hid_notify(sc, "STOP");
			if (pressed & FIFINE_HID_HOOK_SWITCH)
				fifine_hid_notify(sc, "HOOK");
		}
		/* FALLTHROUGH */

	case USB_ST_SETUP:
tr_setup:
		if (sc->sc_detaching)
			return;
		usbd_xfer_set_frame_len(xfer, 0, FIFINE_HID_REPORT_LEN);
		usbd_transfer_submit(xfer);
		break;

	default:
		if (error != USB_ERR_CANCELLED && !sc->sc_detaching) {
			usbd_xfer_set_stall(xfer);
			goto tr_setup;
		}
		break;
	}
}

/*
 * Sysctl handlers for sidetone & diagnostics
 */
static int
fifine_sysctl_sidetone_mute(SYSCTL_HANDLER_ARGS)
{
	struct fifine_softc *sc = arg1;
	int val, err;

	(void)arg2;

	FIFINE_LOCK(sc);
	val = sc->sc_mix.side_mute;
	FIFINE_UNLOCK(sc);

	err = sysctl_handle_int(oidp, &val, 0, req);
	if (err != 0 || req->newptr == NULL)
		return (err);

	FIFINE_LOCK(sc);
	sc->sc_mix.side_mute = val ? 1 : 0;
	fifine_mixer_schedule(sc, FIFINE_MIX_DIRTY_SIDE_MUTE);
	FIFINE_UNLOCK(sc);

	return (0);
}

static int
fifine_sysctl_sidetone_vol(SYSCTL_HANDLER_ARGS)
{
	struct fifine_softc *sc = arg1;
	int val, err;

	(void)arg2;

	FIFINE_LOCK(sc);
	val = sc->sc_mix.side_vol;
	FIFINE_UNLOCK(sc);

	err = sysctl_handle_int(oidp, &val, 0, req);
	if (err != 0 || req->newptr == NULL)
		return (err);

	if (val < 0)
		val = 0;
	else if (val > 100)
		val = 100;

	FIFINE_LOCK(sc);
	sc->sc_mix.side_vol = (uint8_t)val;
	fifine_mixer_schedule(sc, FIFINE_MIX_DIRTY_SIDE_VOL);
	FIFINE_UNLOCK(sc);

	return (0);
}

static void
fifine_init_sysctls(struct fifine_softc *sc)
{
	struct sysctl_ctx_list *ctx = device_get_sysctl_ctx(sc->sc_dev);
	struct sysctl_oid *tree = device_get_sysctl_tree(sc->sc_dev);

	SYSCTL_ADD_INT(ctx, SYSCTL_CHILDREN(tree), OID_AUTO, "debug",
	    CTLFLAG_RW, &sc->sc_debug, 0, "Enable debug logging");
	SYSCTL_ADD_INT(ctx, SYSCTL_CHILDREN(tree), OID_AUTO, "idle_alt0",
	    CTLFLAG_RW, &sc->sc_idle_alt0, 1,
	    "Switch streaming interfaces to zero-bandwidth Alt 0 when idle");
	SYSCTL_ADD_INT(ctx, SYSCTL_CHILDREN(tree), OID_AUTO, "hid_buttons",
	    CTLFLAG_RW, &sc->sc_hid_enabled, 1,
	    "Enable inline headset HID volume/mute/media buttons");
	SYSCTL_ADD_PROC(ctx, SYSCTL_CHILDREN(tree), OID_AUTO, "sidetone_mute",
	    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_MPSAFE, sc, 0,
	    fifine_sysctl_sidetone_mute, "I",
	    "Mute microphone sidetone monitor (FU 51)");
	SYSCTL_ADD_PROC(ctx, SYSCTL_CHILDREN(tree), OID_AUTO, "sidetone_vol",
	    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_MPSAFE, sc, 0,
	    fifine_sysctl_sidetone_vol, "I",
	    "Microphone sidetone monitor volume 0..100 (FU 51)");
	SYSCTL_ADD_U64(ctx, SYSCTL_CHILDREN(tree), OID_AUTO, "tx_xruns",
	    CTLFLAG_RD, &sc->sc_play.xruns, 0, "Playback USB transfer errors");
	SYSCTL_ADD_U64(ctx, SYSCTL_CHILDREN(tree), OID_AUTO, "rx_xruns",
	    CTLFLAG_RD, &sc->sc_rec.xruns, 0, "Capture USB transfer errors");
}

/*
 * Newbus USB Driver Methods
 */
static int
fifine_usb_probe(device_t dev)
{
	struct usb_attach_arg *uaa = device_get_ivars(dev);

	if (uaa->usb_mode != USB_MODE_HOST)
		return (ENXIO);

	if (usbd_lookup_id_by_uaa(fifine_devs, sizeof(fifine_devs), uaa) == 0)
		return (BUS_PROBE_SPECIFIC);

	return (ENXIO);
}

static int
fifine_usb_attach(device_t dev)
{
	struct usb_attach_arg *uaa = device_get_ivars(dev);
	struct fifine_softc *sc = device_get_softc(dev);
	uint8_t hid_iface = FIFINE_IFACE_HID;
	usb_error_t err;

	device_set_usb_desc(dev);

	sc->sc_dev = dev;
	sc->sc_udev = uaa->device;
	sc->sc_hid_enabled = 1;
	sc->sc_idle_alt0 = 1;
	sc->sc_detaching = 0;

	mtx_init(&sc->sc_mtx, "fifine_usb", NULL, MTX_DEF);

	/* Claim Playback (IF 1), Capture (IF 2), and HID (IF 3) interfaces */
	usbd_set_parent_iface(sc->sc_udev, FIFINE_IFACE_PLAY,
	    uaa->info.bIfaceIndex);
	usbd_set_parent_iface(sc->sc_udev, FIFINE_IFACE_REC,
	    uaa->info.bIfaceIndex);
	usbd_set_parent_iface(sc->sc_udev, FIFINE_IFACE_HID,
	    uaa->info.bIfaceIndex);

	/* Initialize channel structs */
	sc->sc_play.sc = sc;
	sc->sc_play.dir = PCMDIR_PLAY;
	sc->sc_play.rate = 48000;
	sc->sc_play.format = SND_FORMAT(AFMT_S16_LE, 2, 0);
	sc->sc_play.alt = FIFINE_ALT_16BIT;
	sc->sc_play.bytes_per_frame = 4;
	TASK_INIT(&sc->sc_play.cfg_task, 0, fifine_play_cfg_task_fn,
	    &sc->sc_play);

	sc->sc_rec.sc = sc;
	sc->sc_rec.dir = PCMDIR_REC;
	sc->sc_rec.rate = 48000;
	sc->sc_rec.format = SND_FORMAT(AFMT_S16_LE, 1, 0);
	sc->sc_rec.alt = FIFINE_ALT_16BIT;
	sc->sc_rec.bytes_per_frame = 2;
	TASK_INIT(&sc->sc_rec.cfg_task, 0, fifine_rec_cfg_task_fn,
	    &sc->sc_rec);

	/* Default safe mixer levels (sidetone muted by default) */
	sc->sc_mix.hp_left = 75;
	sc->sc_mix.hp_right = 75;
	sc->sc_mix.hp_mute = 0;
	sc->sc_mix.mic_vol = 75;
	sc->sc_mix.mic_mute = 0;
	sc->sc_mix.side_vol = 0;
	sc->sc_mix.side_mute = 1;
	sc->sc_mix.dirty = 0;
	TASK_INIT(&sc->sc_mix_task, 0, fifine_mix_task_fn, sc);

	/* Dedicated single-threaded taskqueue for sleepable USB control I/O */
	sc->sc_tq = taskqueue_create("fifine_tq", M_WAITOK,
	    taskqueue_thread_enqueue, &sc->sc_tq);
	taskqueue_start_threads(&sc->sc_tq, 1, PWAIT, "%s taskq",
	    device_get_nameunit(dev));

	/* Put streaming interfaces into zero-bandwidth Alt 0 initially */
	(void)usbd_set_alt_interface_index(sc->sc_udev, FIFINE_IFACE_PLAY,
	    FIFINE_ALT_ZERO);
	(void)usbd_set_alt_interface_index(sc->sc_udev, FIFINE_IFACE_REC,
	    FIFINE_ALT_ZERO);

	/* Set up HID interrupt transfer for inline controls */
	err = usbd_transfer_setup(sc->sc_udev, &hid_iface, &sc->sc_hid_xfer,
	    fifine_hid_config, 1, sc, &sc->sc_mtx);
	if (err != USB_ERR_NORMAL_COMPLETION) {
		device_printf(dev, "warning: HID setup failed (%s), "
		    "continuing with audio only\n", usbd_errstr(err));
	} else {
		FIFINE_LOCK(sc);
		usbd_transfer_start(sc->sc_hid_xfer);
		FIFINE_UNLOCK(sc);
	}

	/* Apply initial hardware mixer state */
	FIFINE_LOCK(sc);
	fifine_mixer_schedule(sc, FIFINE_MIX_DIRTY_ALL);
	FIFINE_UNLOCK(sc);

	fifine_init_sysctls(sc);

	/* Attach child PCM device (handled by fifine_pcm.c) */
	sc->sc_pcm_dev = device_add_child(dev, "pcm", DEVICE_UNIT_ANY);
	if (sc->sc_pcm_dev == NULL) {
		device_printf(dev, "failed to add child pcm device\n");
		fifine_usb_detach(dev);
		return (ENXIO);
	}
	device_set_ivars(sc->sc_pcm_dev, sc);

#if __FreeBSD_version >= 1500018 || \
    (__FreeBSD_version >= 1401501 && __FreeBSD_version < 1500000)
	bus_attach_children(dev);
#else
	if (bus_generic_attach(dev) != 0) {
		device_printf(dev, "failed to attach child pcm device\n");
		fifine_usb_detach(dev);
		return (ENXIO);
	}
#endif

	device_printf(dev,
	    "Fifine Headset (3142:0080) ready: Play 48kHz 16/24-bit 2ch, "
	    "Rec 48/96/192kHz 16/24-bit 1ch, HID inline controls\n");

	return (0);
}

static int
fifine_usb_detach(device_t dev)
{
	struct fifine_softc *sc = device_get_softc(dev);

	FIFINE_LOCK(sc);
	sc->sc_detaching = 1;
	sc->sc_play.running = 0;
	sc->sc_rec.running = 0;
	FIFINE_UNLOCK(sc);

	/* Detach child PCM device first so sound(4) closes channels cleanly */
	bus_generic_detach(dev);
	device_delete_children(dev);

	/* Drain and free async taskqueue */
	if (sc->sc_tq != NULL) {
		taskqueue_drain_all(sc->sc_tq);
		taskqueue_free(sc->sc_tq);
		sc->sc_tq = NULL;
	}

	/* Tear down all USB transfers */
	usbd_transfer_unsetup(sc->sc_play.xfer, FIFINE_NBUFS);
	usbd_transfer_unsetup(sc->sc_rec.xfer, FIFINE_NBUFS);
	usbd_transfer_unsetup(&sc->sc_hid_xfer, 1);

	mtx_destroy(&sc->sc_mtx);

	return (0);
}

static device_method_t fifine_usb_methods[] = {
	DEVMETHOD(device_probe,		fifine_usb_probe),
	DEVMETHOD(device_attach,	fifine_usb_attach),
	DEVMETHOD(device_detach,	fifine_usb_detach),
	DEVMETHOD_END
};

static driver_t fifine_usb_driver = {
	.name = "fifine_usb",
	.methods = fifine_usb_methods,
	.size = sizeof(struct fifine_softc),
};

#if __FreeBSD_version < 1400058
static devclass_t fifine_usb_devclass;
DRIVER_MODULE(fifine_usb, uhub, fifine_usb_driver, fifine_usb_devclass,
    NULL, NULL);
#else
DRIVER_MODULE(fifine_usb, uhub, fifine_usb_driver, NULL, NULL);
#endif
MODULE_DEPEND(fifine_usb, usb, 1, 1, 1);
MODULE_DEPEND(fifine_usb, sound, SOUND_MINVER, SOUND_PREFVER, SOUND_MAXVER);
MODULE_VERSION(fifine_usb, 1);
USB_PNP_HOST_INFO(fifine_devs);
