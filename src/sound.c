#include <dos.h>
#include <pc.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <mikmod.h>

#include "dbglog.h"
#include "sound.h"

/* Mirror of libmikmod's DOS Sound Blaster state.
   libmikmod 3.3.13 drivers/dos/dossb.h exports `__sb_state sb`, which is not
   in the public mikmod.h. These structs copy its layout exactly; if the
   library is ever upgraded, re-check them against dossb.h / dosdma.h. */
typedef struct {
	unsigned char *linear;
	unsigned long  physical;
	unsigned long  size;
	unsigned short selector;
	unsigned char  channel;
} mm_dma_buffer;

typedef struct {
	unsigned char  ok;
	int            port, aweport;
	int            irq;
	int            dma8, dma16;
	int            maxfreq_mono;
	int            maxfreq_stereo;
	unsigned short dspver;
	void          *irq_handle;
	mm_dma_buffer *dma_buff;
	unsigned char  caps;
	unsigned char  mode;
	unsigned char  open;
	volatile int   irqcount;
	void (*timer_callback)(void);
} mm_sb_state;

extern mm_sb_state mm_sb __asm__("_sb");
extern void sb_query_dma(unsigned int *dma_size, unsigned int *dma_pos);

/* Mirror of libmikmod's DOS GUS state.
   drivers/dos/dosgus.h exports `__gus_state gus`. Only the fields up to
   cmd_pool are copied (nothing after them is read here); re-check against
   dosgus.h if the library is upgraded. */
typedef struct {
	unsigned int   port;
	unsigned int   irq[2];
	unsigned int   dma[2];
	unsigned int   ram;
	unsigned int   version;
	unsigned int   freq;
	unsigned int   voices;
	unsigned int   dynmask;
	unsigned int   timer_base;
	volatile unsigned int t1_ticks;
	volatile unsigned int t2_ticks;
	volatile unsigned int t1_countdown;
	volatile unsigned int t2_countdown;
	unsigned int   t1_multiple;
	unsigned int   t2_multiple;
	void          *gf1_irq;
	void          *dma_buff;
	void (*dma_callback)();
	void (*t1_callback)();
	void (*t2_callback)();
	void (*timer_callback)();
	void (*wt_callback)(unsigned int, unsigned int, unsigned int);
	void (*vl_callback)(unsigned int, unsigned int, unsigned int);
	void          *mcb;
	void (*transfer)(unsigned long address, unsigned char *source, unsigned long size, int flags);
	void          *instr;
	unsigned short mixer;
	unsigned char  dma_rate;
	unsigned char  timer_ctl;
	unsigned char  timer_ctl_reg;
	unsigned char  ok, open, ics, ics_flipped, codec, interwave;
	volatile unsigned char dma_active;
	volatile unsigned char cmd_pool_ready;
	unsigned char  cmd_voice;
	unsigned int   cmd_pool_top;
	unsigned char *cmd_pool;
} mm_gus_state;

extern mm_gus_state mm_gus __asm__("_gus");

static struct sound_opts opts;
static int using_sb = 0;
static int using_gus = 0;
static int sound_ready = 0; /* sound_init succeeded */
static unsigned long poll_mixes = 0;
static uclock_t play_start = 0;

static void log_mikmod_error(void)
{
	dbg_printf("  mikmod error %d: %s\n", MikMod_errno, MikMod_strerror(MikMod_errno));
}

/* SB mixer helpers (SB Pro / SB16 only) */

static unsigned char sb_mixer_in(unsigned char reg)
{
	outportb(mm_sb.port + 4, reg);
	return inportb(mm_sb.port + 5);
}

static void sb_mixer_out(unsigned char reg, unsigned char val)
{
	outportb(mm_sb.port + 4, reg);
	outportb(mm_sb.port + 5, val);
}

/* Logs the volume registers and un-mutes master/voice if they are at zero.
   Some setups (PnP cards after Windows, cards never initialised by their
   DOS utility) come up with the wave output fully muted. */
static void sb_check_mixer(void)
{
	if (mm_sb.dspver >= 0x0400) {
		static const unsigned char regs[] = { 0x30, 0x31, 0x32, 0x33 };
		static const char *names[] = { "master L", "master R", "voice L", "voice R" };
		for (int i = 0; i < 4; i++) {
			unsigned char v = sb_mixer_in(regs[i]);
			dbg_printf("SB16 mixer %s = %02x (%d/31)\n", names[i], v, v >> 3);
			if ((v >> 3) == 0) {
				sb_mixer_out(regs[i], 0xC0);
				dbg_printf("  was muted, raised to 0xC0\n");
			}
		}
		dbg_printf("SB16 mixer IRQ select %02x, DMA select %02x\n",
				   sb_mixer_in(0x80), sb_mixer_in(0x81));
	} else if (mm_sb.dspver >= 0x0300) {
		static const unsigned char regs[] = { 0x22, 0x04 };
		static const char *names[] = { "master", "voice" };
		for (int i = 0; i < 2; i++) {
			unsigned char v = sb_mixer_in(regs[i]);
			dbg_printf("SBPro mixer %s = %02x\n", names[i], v);
			if ((v & 0xEE) == 0) {
				sb_mixer_out(regs[i], 0xCC);
				dbg_printf("  was muted, raised to 0xCC\n");
			}
		}
	}
}

/* Pre-detection: ask an SB16 which IRQ/DMA it is really using.
   PnP cards (ViBRA16, AWE, later SB16s) are configured by Windows or the
   PnP BIOS, and that often disagrees with the BLASTER line in AUTOEXEC.BAT.
   SB16-class DSPs (4.xx) report their actual settings in mixer registers
   80h (IRQ) and 81h (DMA), so those override BLASTER.

   libmikmod's sb_detect only fills a field from BLASTER while that field
   is still 0, so values stored in mm_sb before MikMod_Init take priority. */

static int dsp_reset(int port)
{
	outportb(port + 6, 1);
	for (int i = 0; i < 16; i++) /* >= 3 us */
		inportb(port + 6);
	outportb(port + 6, 0);
	uclock_t t = uclock();
	while (uclock() - t < UCLOCKS_PER_SEC / 50) {
		if ((inportb(port + 0xE) & 0x80) && inportb(port + 0xA) == 0xAA)
			return 1;
	}
	return 0;
}

static int dsp_write(int port, unsigned char v)
{
	uclock_t t = uclock();
	while (inportb(port + 0xC) & 0x80)
		if (uclock() - t > UCLOCKS_PER_SEC / 50)
			return 0;
	outportb(port + 0xC, v);
	return 1;
}

static int dsp_read(int port)
{
	uclock_t t = uclock();
	while (!(inportb(port + 0xE) & 0x80))
		if (uclock() - t > UCLOCKS_PER_SEC / 50)
			return -1;
	return inportb(port + 0xA);
}

/* Reads one BLASTER field ('A' is hex, the rest decimal). Returns -1 if absent. */
static int blaster_field(const char *b, char key, int base)
{
	for (const char *p = b; *p; p++) {
		if ((*p == key || *p == key + 32) && (p == b || p[-1] == ' ' || p[-1] == '\t'))
			return (int)strtol(p + 1, NULL, base);
	}
	return -1;
}

static void sb_preconfigure(const char *blaster)
{
	int port = blaster_field(blaster, 'A', 16);
	int irq = blaster_field(blaster, 'I', 10);
	int dma8 = blaster_field(blaster, 'D', 10);
	int dma16 = blaster_field(blaster, 'H', 10);
	if (port <= 0)
		return; /* let libmikmod scan for the card */

	/* On an AT, IRQ 2 is the cascade; a card jumpered to "IRQ 2" really
	   interrupts on IRQ 9. libmikmod would hook the IRQ 2 vector, which never fires. */
	if (irq == 2) {
		irq = 9;
		dbg_printf("SB: BLASTER I2 means IRQ 9 on an AT, using 9\n");
	}

	if (dsp_reset(port) && dsp_write(port, 0xE1)) {
		int major = dsp_read(port), minor = dsp_read(port);
		if (major == 4) {
			outportb(port + 4, 0x80);
			unsigned char r80 = inportb(port + 5);
			outportb(port + 4, 0x81);
			unsigned char r81 = inportb(port + 5);
			dbg_printf("SB16 card config: mixer 80h=%02x 81h=%02x (DSP %d.%02d)\n", r80, r81, major, minor);

			int hw_irq = -1, hw_dma8 = -1, hw_dma16 = -1;
			switch (r80 & 0x0F) {
			case 0x01: hw_irq = 9; break;
			case 0x02: hw_irq = 5; break;
			case 0x04: hw_irq = 7; break;
			case 0x08: hw_irq = 10; break;
			}
			switch (r81 & 0x0B) {
			case 0x01: hw_dma8 = 0; break;
			case 0x02: hw_dma8 = 1; break;
			case 0x08: hw_dma8 = 3; break;
			}
			switch (r81 & 0xE0) {
			case 0x20: hw_dma16 = 5; break;
			case 0x40: hw_dma16 = 6; break;
			case 0x80: hw_dma16 = 7; break;
			}
			if (hw_irq >= 0 && hw_irq != irq) {
				dbg_printf("SB: BLASTER says IRQ %d but the card uses IRQ %d, using %d\n", irq, hw_irq, hw_irq);
				irq = hw_irq;
			}
			if (hw_dma8 >= 0 && hw_dma8 != dma8) {
				dbg_printf("SB: BLASTER says DMA %d but the card uses DMA %d, using %d\n", dma8, hw_dma8, hw_dma8);
				dma8 = hw_dma8;
			}
			if (hw_dma16 >= 0 && hw_dma16 != dma16) {
				dbg_printf("SB: BLASTER says HDMA %d but the card uses HDMA %d, using %d\n", dma16, hw_dma16, hw_dma16);
				dma16 = hw_dma16;
			}
		}
	} else {
		dbg_printf("SB: no DSP answered at port %03x during pre-detection\n", port);
	}

	mm_sb.port = port;
	if (irq > 0)
		mm_sb.irq = irq;
	if (dma8 >= 0)
		mm_sb.dma8 = dma8; /* DMA 0 stays 0 and is read from BLASTER again: harmless */
	if (dma16 > 0)
		mm_sb.dma16 = dma16;
	dbg_sync();
}

/* With the IRQ wrong, an SB16 plays one DMA block and then waits forever
   for the interrupt to be acknowledged. When no IRQ ever arrives, the main
   loop acknowledges it instead so the card keeps going. */
static int sb_poll_ack = 0;
static int sb_is_sb16 = 0;

static void sb_ack_from_poll(void)
{
	if (sb_is_sb16) {
		unsigned char st = sb_mixer_in(0x82);
		if (st & 1)
			inportb(mm_sb.port + 0xE);
		if (st & 2)
			inportb(mm_sb.port + 0xF);
	} else {
		inportb(mm_sb.port + 0xE);
	}
}

/* GUS helpers */

/* Replacement for libmikmod's DMA sample upload (/gusio): pokes each byte
   into GUS DRAM through registers 43h/44h and port 3x7. Interrupts are off
   per byte so the GF1 IRQ handler cannot change the register select
   in the middle. flags: bit 0 = 16-bit, bit 1 = flip the sign bit. */
static void gus_upload_io(unsigned long address, unsigned char *src, unsigned long size, int flags)
{
	const int sel = mm_gus.port + 0x103, lo = mm_gus.port + 0x104,
			  hi = mm_gus.port + 0x105, dram = mm_gus.port + 0x107;
	for (unsigned long i = 0; i < size; i++, address++) {
		unsigned char b = src[i];
		if ((flags & 2) && (!(flags & 1) || (i & 1)))
			b ^= 0x80;
		int was_enabled = disable();
		outportb(sel, 0x43);
		outportw(lo, (unsigned short)address);
		outportb(sel, 0x44);
		outportb(hi, (unsigned char)(address >> 16));
		outportb(dram, b);
		if (was_enabled)
			enable();
	}
}

static void gus_log_state(const char *when)
{
	dbg_printf("GUS %s: port %03x irq %u/%u dma %u/%u, rev reg %02x, version %x, RAM %u KB, freq %u, voices %u\n",
			   when, mm_gus.port, mm_gus.irq[0], mm_gus.irq[1], mm_gus.dma[0], mm_gus.dma[1],
			   inportb(mm_gus.port + 0x506), mm_gus.version, mm_gus.ram, mm_gus.freq, mm_gus.voices);
	dbg_printf("GUS %s: upload by %s (dma rate bits %02x), dma_active %d, timer1 ticks %u, IRQ status 2x6=%02x\n",
			   when,
			   mm_gus.transfer == gus_upload_io ? "port I/O (/gusio)" : mm_gus.dma_buff ? "DMA" : "port I/O (DMA test failed)",
			   mm_gus.dma_rate, mm_gus.dma_active, mm_gus.t1_ticks, inportb(mm_gus.port + 6));
	dbg_printf("PIC masks: master %02x slave %02x\n", inportb(0x21), inportb(0xA1));
}

/* With a GUS the music runs entirely from the GF1 IRQ. If that handler
   hangs the machine, these timestamps show how far playback got. */
static void gus_heartbeat(void)
{
	static uclock_t next = 0;
	static int beats = 0;
	if (!dbg_enabled || !play_start || beats >= 20)
		return;
	uclock_t now = uclock();
	if (now < next)
		return;
	next = now + UCLOCKS_PER_SEC / 10;
	beats++;
	dbg_printf("GUS heartbeat %d: %lu ms, timer1 ticks %u, IRQ status %02x, dma_active %d\n",
			   beats, (unsigned long)((now - play_start) * 1000 / UCLOCKS_PER_SEC),
			   mm_gus.t1_ticks, inportb(mm_gus.port + 6), mm_gus.dma_active);
	dbg_sync();
}

/* Driver selection */

static UWORD base_mode;

static int try_driver(const char *alias, int soft_mix)
{
	int dev = MikMod_DriverFromAlias(alias);
	if (!dev) {
		dbg_printf("Driver '%s' not registered\n", alias);
		return 0;
	}
	md_device = dev;
	md_mode = base_mode | (soft_mix ? DMODE_SOFT_MUSIC : 0);
	md_mixfreq = opts.rate;
	dbg_printf("Trying driver '%s' at %d Hz...\n", alias, opts.rate);
	dbg_sync(); /* if detection hangs the machine, the log shows where */
	if (MikMod_Init("")) {
		dbg_printf("  '%s' failed\n", alias);
		return 0;
	}
	dbg_printf("  '%s' OK: %s\n", alias, md_driver->Version);
	return 1;
}

int sound_init(const struct sound_opts *o)
{
	opts = *o;

	MikMod_RegisterErrorHandler(log_mikmod_error);

	/* Only Sound Blaster and GUS. No WSS probe (it grabs the WSS codec on
	   cards like the Yamaha OPL3-SAx) and no disk writers (music.wav). */
	MikMod_RegisterDriver(&drv_sb);
	MikMod_RegisterDriver(&drv_ultra);
	MikMod_RegisterLoader(&load_xm);

	/* 8-bit mono software mixing: cheapest for a 386/486 */
	base_mode = md_mode & ~(DMODE_16BITS | DMODE_STEREO | DMODE_SOFT_MUSIC);
	if (opts.compat && opts.rate > 22050)
		opts.rate = 22050; /* DSP 2.01 normal-speed limit */

	const char *blaster = getenv("BLASTER");
	const char *ultrasnd = getenv("ULTRASND");
	int ok = 0;

	if (blaster && opts.force != SND_GUS)
		sb_preconfigure(blaster);

	switch (opts.force) {
	case SND_SB:  ok = try_driver("sb", 1); break;
	case SND_GUS: ok = try_driver("ultra", 0); break; /* GUS mixes in hardware */
	case SND_AUTO:
		/* Whichever card the environment names goes first. The SB driver
		   probes ports 210-260 if BLASTER is missing; the GUS driver needs
		   ULTRASND, so there is no point trying it without. */
		if (ultrasnd && !blaster) {
			ok = try_driver("ultra", 0);
			if (!ok) ok = try_driver("sb", 1);
		} else {
			ok = try_driver("sb", 1);
			if (!ok && ultrasnd) ok = try_driver("ultra", 0);
		}
		break;
	}
	if (!ok) {
		dbg_printf("No working sound card found\n");
		dbg_sync();
		return 0;
	}

	using_sb = (md_driver == &drv_sb);
	using_gus = (md_driver == &drv_ultra);
	dbg_printf("Driver in use: %s; md_mode %04x, mix rate %u Hz\n",
			   md_driver->Name, md_mode, md_mixfreq);

	if (opts.silent) {
		md_musicvolume = 0;
		dbg_printf("/silent: music volume 0, the card should play pure silence\n");
	}

	if (using_gus) {
		gus_log_state("after init");
		if (opts.gusio) {
			mm_gus.transfer = gus_upload_io;
			dbg_printf("GUS: /gusio, samples will be uploaded with port I/O\n");
		}
	}

	if (using_sb) {
		dbg_printf("SB: port %03x irq %d dma8 %d dma16 %d, DSP %d.%02d, caps %02x, max mono %d Hz\n",
				   mm_sb.port, mm_sb.irq, mm_sb.dma8, mm_sb.dma16,
				   mm_sb.dspver >> 8, mm_sb.dspver & 0xFF, mm_sb.caps, mm_sb.maxfreq_mono);
		sb_is_sb16 = (mm_sb.dspver >= 0x0400);
		sb_check_mixer();
		if (opts.compat && mm_sb.dspver >= 0x0200 && mm_sb.dspver != 0x0201) {
			/* Makes sb_start_dma use the plain DSP 2.01 commands (40h/48h/1Ch)
			   instead of the SB16 (41h/C6h) or SB Pro high-speed (90h) paths. */
			mm_sb.dspver = 0x0201;
			dbg_printf("SB: /compat, driving the card as DSP 2.01\n");
		}
	}
	sound_ready = 1;
	dbg_sync();
	return 1;
}

void sound_loaded(void)
{
	if (using_gus)
		gus_log_state("after sample upload");
	dbg_sync();
}

void sound_start(MODULE *module)
{
	if (!module)
		return;
	dbg_printf("Calling Player_Start\n");
	dbg_sync();
	Player_Start(module);
	play_start = uclock();
	dbg_printf("Player_Start: MikMod_Active %d, Player_Active %d, module '%s', %d channels\n",
			   MikMod_Active(), Player_Active(), module->songname ? module->songname : "",
			   module->numchn);
	if (using_sb) {
		if (mm_sb.dma_buff)
			dbg_printf("SB DMA buffer: phys %05lx size %lu channel %d, mode %02x, callback %s\n",
					   mm_sb.dma_buff->physical, mm_sb.dma_buff->size,
					   mm_sb.dma_buff->channel, mm_sb.mode,
					   mm_sb.timer_callback ? "set" : "NULL");
		else
			dbg_printf("SB DMA buffer: NOT allocated, playback did not start\n");
		dbg_printf("Mixing from: %s\n", opts.nopoll ? "SB IRQ only" : "SB IRQ + main-loop polling");
	}
	dbg_sync();
}

void sound_poll(void)
{
	if (using_gus) {
		gus_heartbeat();
		return;
	}
	if (!using_sb || opts.nopoll || !mm_sb.dma_buff || !mm_sb.timer_callback)
		return;
	/* The callback fills from the last written point up to the current DMA
	   position. Interrupts are off so the SB IRQ cannot run it at the same time. */
	if (mm_sb.irqcount) {
		sb_poll_ack = 0;
	} else if (!sb_poll_ack && uclock() - play_start > UCLOCKS_PER_SEC / 4) {
		sb_poll_ack = 1;
		dbg_printf("No SB IRQ after 250 ms: acknowledging the DSP from the main loop\n");
	}
	int was_enabled = disable();
	if (sb_poll_ack && (poll_mixes & 7) == 0)
		sb_ack_from_poll();
	mm_sb.timer_callback();
	if (was_enabled)
		enable();
	poll_mixes++;
}

void sound_report(const char *label)
{
	if (!dbg_enabled || !sound_ready)
		return;
	unsigned long ms = play_start ? (unsigned long)((uclock() - play_start) * 1000 / UCLOCKS_PER_SEC) : 0;
	dbg_printf("--- %s (%lu ms into playback) ---\n", label, ms);
	dbg_printf("MikMod_Active %d, Player_Active %d, md_driver %s\n",
			   MikMod_Active(), Player_Active(), md_driver->Name);
	if (using_sb && mm_sb.dma_buff) {
		unsigned int size, pos[4];
		for (int i = 0; i < 4; i++) {
			int was_enabled = disable();
			sb_query_dma(&size, &pos[i]);
			if (was_enabled)
				enable();
			uclock_t t = uclock();
			while (uclock() - t < UCLOCKS_PER_SEC / 200) /* 5 ms apart */
				;
		}
		dbg_printf("SB IRQs received %d, polled mixes %lu\n", mm_sb.irqcount, poll_mixes);
		dbg_printf("DMA position samples (of %u): %u %u %u %u%s\n", size, pos[0], pos[1], pos[2],
				   pos[3], (pos[0] == pos[3]) ? "  <-- NOT MOVING: wrong DMA channel or card not running" : "");
		if (mm_sb.irqcount == 0)
			dbg_printf("No SB IRQs: IRQ setting is likely wrong (polling keeps sound going)\n");
		dbg_printf("PIC masks: master %02x slave %02x\n", inportb(0x21), inportb(0xA1));
	}
	if (using_gus)
		gus_log_state(label);
	dbg_sync();
}

void sound_shutdown(MODULE *module)
{
	if (!sound_ready)
		return;
	sound_report("shutdown");
	if (module) {
		Player_Stop();
		Player_Free(module);
	}
	MikMod_Exit();
	dbg_printf("Sound shut down\n");
	dbg_sync();
}
