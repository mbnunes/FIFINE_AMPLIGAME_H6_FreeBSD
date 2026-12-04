/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Native FreeBSD / GhostBSD USB Audio + HID driver for:
 *   Fifine Headset (USB VID 0x3142, PID 0x0080)
 *
 * Hardware descriptors (extracted from live USB 1.10 Full-Speed device):
 *   Interface 0: Audio Control (UAC 1.0, bcdADC 1.00)
 *     - IT  1 (0x01): USB Streaming (2ch L/R) -> MU 65
 *     - IT  2 (0x02): Microphone (1ch Mono)   -> FU 50, FU 51
 *     - OT 17 (0x11): Speaker                 <- FU 49
 *     - OT 18 (0x12): USB Streaming           <- SU 33
 *     - SU 33 (0x21): Selector Unit           <- FU 50
 *     - FU 49 (0x31): Headphone Play Mute(ch0) + Vol(ch1,ch2) [-63..0 dB]
 *     - FU 50 (0x32): Mic Capture Mute(ch0) + Vol(ch0)        [0..+31 dB]
 *     - FU 51 (0x33): Mic Sidetone Mute(ch0) + Vol(ch0)       [0..+31 dB]
 *     - MU 65 (0x41): Mixer Unit (IT 1 + FU 51 -> 2ch L/R)    -> FU 49
 *   Interface 1: Audio Streaming (Playback, EP 0x01 OUT Isoch Sync)
 *     - Alt 0: Zero-bandwidth
 *     - Alt 1: S16_LE,  2ch, 48000 Hz, wMaxPacketSize = 192
 *     - Alt 2: S24_3LE, 2ch, 48000 Hz, wMaxPacketSize = 288
 *   Interface 2: Audio Streaming (Capture, EP 0x82 IN Isoch Async)
 *     - Alt 0: Zero-bandwidth
 *     - Alt 1: S16_LE,  1ch, 48000 / 96000 / 192000 Hz, wMaxPacketSize = 384
 *     - Alt 2: S24_3LE, 1ch, 48000 / 96000 / 192000 Hz, wMaxPacketSize = 576
 *   Interface 3: HID Consumer/Telephony Controls (EP 0x83 IN Interrupt, 4B)
 */

#ifndef _FIFINE_REG_H_
#define _FIFINE_REG_H_

#include <sys/param.h>
#include <sys/types.h>
#include <sys/bus.h>
#include <sys/lock.h>
#include <sys/mutex.h>
#include <sys/taskqueue.h>

#include <dev/usb/usb.h>
#include <dev/usb/usbdi.h>

/* USB Device Identification */
#define FIFINE_VENDOR_ID		0x3142
#define FIFINE_PRODUCT_ID		0x0080

/* USB Interface Indices */
#define FIFINE_IFACE_AC			0	/* Audio Control */
#define FIFINE_IFACE_PLAY		1	/* Audio Streaming (Playback) */
#define FIFINE_IFACE_REC		2	/* Audio Streaming (Capture) */
#define FIFINE_IFACE_HID		3	/* HID Consumer Controls */

/* Alternate Settings */
#define FIFINE_ALT_ZERO			0	/* Zero bandwidth */
#define FIFINE_ALT_16BIT		1	/* 16-bit PCM (S16_LE) */
#define FIFINE_ALT_24BIT		2	/* 24-bit PCM (S24_3LE) */

/* USB Endpoints */
#define FIFINE_EP_PLAY			0x01	/* Isoch OUT, Synchronous */
#define FIFINE_EP_REC			0x82	/* Isoch IN, Asynchronous */
#define FIFINE_EP_HID			0x83	/* Interrupt IN */

/* Max Packet Sizes (bytes per 1ms Full-Speed frame) */
#define FIFINE_PLAY_MAXPKT_16		192	/* 48000 * 2ch * 2B / 1000 */
#define FIFINE_PLAY_MAXPKT_24		288	/* 48000 * 2ch * 3B / 1000 */
#define FIFINE_REC_MAXPKT_16		384	/* 192000 * 1ch * 2B / 1000 */
#define FIFINE_REC_MAXPKT_24		576	/* 192000 * 1ch * 3B / 1000 */
#define FIFINE_HID_REPORT_LEN		4

/* UAC 1.0 Audio Control Requests */
#define FIFINE_UAC_SET_CUR		0x01
#define FIFINE_UAC_GET_CUR		0x81
#define FIFINE_UAC_GET_MIN		0x82
#define FIFINE_UAC_GET_MAX		0x83
#define FIFINE_UAC_GET_RES		0x84

/* UAC 1.0 Feature Unit Control Selectors */
#define FIFINE_FU_MUTE_CONTROL		0x01
#define FIFINE_FU_VOLUME_CONTROL	0x02

/* UAC 1.0 Endpoint Control Selectors */
#define FIFINE_EP_SAMPLING_FREQ_CTRL	0x01

/* UAC 1.0 Entity / Unit IDs (from AudioControl descriptor) */
#define FIFINE_UNIT_IT_USB_PLAY		1
#define FIFINE_UNIT_IT_MIC		2
#define FIFINE_UNIT_OT_SPEAKER		17
#define FIFINE_UNIT_OT_USB_REC		18
#define FIFINE_UNIT_SU_MIC		33
#define FIFINE_UNIT_FU_HP_PLAY		49	/* Headphone Playback */
#define FIFINE_UNIT_FU_MIC_REC		50	/* Mic Capture */
#define FIFINE_UNIT_FU_MIC_SIDE		51	/* Mic Sidetone / Monitor */
#define FIFINE_UNIT_MU_MAIN		65	/* Mixer (USB Play + Sidetone) */

/* Hardware Volume Ranges (1/256 dB signed 16-bit, from USB descriptors) */
#define FIFINE_HP_VOL_MIN		(-16129) /* -63.00 dB (0xC0FF) */
#define FIFINE_HP_VOL_MAX		(-1)	 /*  ~0.00 dB (0xFFFF) */
#define FIFINE_MIC_VOL_MIN		0	 /*   0.00 dB (0x0000) */
#define FIFINE_MIC_VOL_MAX		7936	 /* +31.00 dB (0x1F00) */

/* Isochronous Transfer Ring Parameters */
#define FIFINE_NBUFS			2	/* Double-buffered USB transfers */
#define FIFINE_NFRAMES			8	/* 8ms per USB transfer (FS) */
/*
 * 36864 bytes is an exact multiple of every supported 8ms USB transfer size:
 *  - Play 48kHz 16-bit 2ch (1536 B): 24 blocks
 *  - Play 48kHz 24-bit 2ch (2304 B): 16 blocks
 *  - Rec  48kHz 16-bit 1ch ( 768 B): 48 blocks
 *  - Rec  48kHz 24-bit 1ch (1152 B): 32 blocks
 *  - Rec  96kHz 16-bit 1ch (1536 B): 24 blocks
 *  - Rec  96kHz 24-bit 1ch (2304 B): 16 blocks
 *  - Rec 192kHz 16-bit 1ch (3072 B): 12 blocks
 *  - Rec 192kHz 24-bit 1ch (4608 B):  8 blocks
 */
#define FIFINE_PCM_BUFSIZE		(36 * 1024)

/* HID Byte 0 Button Bitmasks (from 62-byte HID Report Descriptor) */
#define FIFINE_HID_VOL_UP		0x01	/* Usage 0x0C:0xE9 */
#define FIFINE_HID_VOL_DOWN		0x02	/* Usage 0x0C:0xEA */
#define FIFINE_HID_SCAN_NEXT		0x04	/* Usage 0x0C:0xB5 */
#define FIFINE_HID_SCAN_PREV		0x08	/* Usage 0x0C:0xB6 */
#define FIFINE_HID_MUTE			0x10	/* Usage 0x0C:0xE2 */
#define FIFINE_HID_STOP			0x20	/* Usage 0x0C:0xB7 */
#define FIFINE_HID_PLAY_PAUSE		0x40	/* Usage 0x0C:0xCD */
#define FIFINE_HID_HOOK_SWITCH		0x80	/* Usage 0x0B:0x20 (Rel) */

/* Mixer Dirty Flags (processed asynchronously in taskqueue) */
#define FIFINE_MIX_DIRTY_HP_VOL		0x01
#define FIFINE_MIX_DIRTY_HP_MUTE	0x02
#define FIFINE_MIX_DIRTY_MIC_VOL	0x04
#define FIFINE_MIX_DIRTY_MIC_MUTE	0x08
#define FIFINE_MIX_DIRTY_SIDE_VOL	0x10
#define FIFINE_MIX_DIRTY_SIDE_MUTE	0x20
#define FIFINE_MIX_DIRTY_ALL		0x3F

/* Forward declarations for sound(4) structures */
struct pcm_channel;
struct snd_dbuf;

/* Per-direction streaming state */
struct fifine_chan {
	struct fifine_softc	*sc;
	struct pcm_channel	*pcm_ch;
	struct snd_dbuf		*pcm_buf;
	struct usb_xfer		*xfer[FIFINE_NBUFS];
	uint8_t			*buf;		/* PCM ring buffer */
	uint32_t		 buf_maxsize;	/* Allocated size of buf */
	uint32_t		 bufsize;	/* Active snd_dbuf->bufsize */
	uint32_t		 ptr;		/* Current byte offset in buf */
	uint32_t		 rate;		/* Active sample rate (Hz) */
	uint32_t		 active_rate;	/* Last hardware SET_CUR rate */
	uint32_t		 format;	/* Active AFMT_* */
	uint8_t			 alt;		/* Desired USB alt setting */
	uint8_t			 active_alt;	/* Currently configured alt */
	uint8_t			 bytes_per_frame; /* Sample frame size */
	uint8_t			 running;	/* 1 if streaming active */
	uint8_t			 dir;		/* PCMDIR_PLAY or PCMDIR_REC */
	uint64_t		 xruns;		/* Underrun/overrun counter */
	struct task		 cfg_task;	/* Sleepable USB config task */
};

/* Mixer state (OSS 0..100 values + mute booleans) */
struct fifine_mixer_state {
	uint8_t			 hp_left;	/* 0..100 */
	uint8_t			 hp_right;	/* 0..100 */
	uint8_t			 hp_mute;	/* 0 or 1 */
	uint8_t			 mic_vol;	/* 0..100 */
	uint8_t			 mic_mute;	/* 0 or 1 */
	uint8_t			 side_vol;	/* 0..100 */
	uint8_t			 side_mute;	/* 0 or 1 */
	uint8_t			 side_inited;	/* 1 after mixer_init default */
	uint32_t		 dirty;		/* FIFINE_MIX_DIRTY_* */
};

/* Main USB driver softc */
struct fifine_softc {
	device_t		 sc_dev;
	device_t		 sc_pcm_dev;
	struct usb_device	*sc_udev;
	struct mtx		 sc_mtx;

	struct fifine_chan	 sc_play;
	struct fifine_chan	 sc_rec;
	struct fifine_mixer_state sc_mix;

	/* HID interrupt transfer */
	struct usb_xfer		*sc_hid_xfer;
	uint8_t			 sc_hid_last;
	int			 sc_hid_enabled;

	/* Async taskqueue for USB control transfers (mixer / HID actions) */
	struct taskqueue	*sc_tq;
	struct task		 sc_mix_task;

	/* Diagnostics / flags */
	int			 sc_debug;
	int			 sc_idle_alt0;
	int			 sc_detaching;
};

#define FIFINE_LOCK(sc)		mtx_lock(&(sc)->sc_mtx)
#define FIFINE_UNLOCK(sc)	mtx_unlock(&(sc)->sc_mtx)
#define FIFINE_LOCK_ASSERT(sc)	mtx_assert(&(sc)->sc_mtx, MA_OWNED)

/* USB core functions called by fifine_pcm.c */
int	fifine_chan_setup(struct fifine_softc *sc, struct fifine_chan *ch,
	    uint32_t format, uint32_t rate);
void	fifine_chan_start(struct fifine_softc *sc, struct fifine_chan *ch);
void	fifine_chan_stop(struct fifine_softc *sc, struct fifine_chan *ch);
void	fifine_mixer_schedule(struct fifine_softc *sc, uint32_t dirty_mask);

#endif /* !_FIFINE_REG_H_ */
