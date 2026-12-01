#include <bios.h>
#include <dpmi.h>
#include <sys/nearptr.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <time.h>
#include <unistd.h>
#include <pc.h>
#include <ctype.h>
#include <sys/exceptn.h>
#include <mikmod.h>

#include "dbglog.h"
#include "sound.h"

//#define GDB_IMPLEMENTATION
#include "gdbstub.h"

#define MAX_PIXELS 30
#define SCREEN_W 320
#define SCREEN_H 200
#define SCREEN_BYTES (SCREEN_W * SCREEN_H)

struct imgData {
	unsigned char *data;
	long int num_bytes;
	int width, height;
	int px_offset, row_stride;
	int transparent; /* palette index, -1 if none */
	int flip;        /* 1 if BMP is bottom-up (positive height field) */
};

/* Back buffer: each frame is drawn here and copied to VRAM in one go */
static unsigned char backbuf[SCREEN_BYTES];

static void clear_rect(unsigned char *buf, int x, int y, int w, int h);

/* Sine-wave scroller */
#define SCROLL_BASE_Y    167   /* vertical centre of the scroller band     */
#define SCROLL_AMPLITUDE  12   /* wave height in pixels, up and down      */
#define SCROLL_SCALE       2   /* BIOS 8x8 font drawn at 2x (16x16)       */
#define SCROLL_CHAR_W      8
#define SCROLL_CHAR_H      8
#define SCROLL_PXCHAR     (SCROLL_CHAR_W * SCROLL_SCALE)   /* 16 px/char   */

static unsigned char *bios_font         = NULL;
static signed char    sin_tab[256];
static int            scroll_pos        = 0;
static int            wave_tick         = 0;
static char          *scroll_text       = NULL;   /* loaded from assets/scroll.txt */
static int            scroll_text_px_width = 0;
static unsigned char  scroller_color_idx[7];      /* actual palette slots used */

/* Puts the scroller gradient in 7 palette slots that no logo pixel uses. */
static void init_scroller_palette(unsigned char *bmp)
{
	static const unsigned char grad[7][3] = {
		{63, 63,  0},   /* bright yellow */
		{63, 52,  0},
		{63, 40,  0},
		{63, 28,  0},
		{63, 14,  0},
		{63,  4,  0},
		{63,  0,  0},   /* red           */
	};

	unsigned char used[256] = {0};
	int px_offset  = bmp[10] | (bmp[11] << 8) | (bmp[12] << 16) | (bmp[13] << 24);
	int width      = bmp[18] | (bmp[19] << 8) | (bmp[20] << 16) | (bmp[21] << 24);
	int raw_h      = (int)(bmp[22] | (bmp[23] << 8) | (bmp[24] << 16) | (bmp[25] << 24));
	int height     = raw_h < 0 ? -raw_h : raw_h;
	int row_stride = (width + 3) & ~3;
	unsigned char *pixels = bmp + px_offset;
	for (int row = 0; row < height; row++)
		for (int col = 0; col < width; col++)
			used[pixels[row * row_stride + col]] = 1;
	/* 255 is the white used by the starfield */
	used[255] = 1;

	int found = 0;
	for (int i = 1; i < 256 && found < 7; i++)
		if (!used[i]) scroller_color_idx[found++] = (unsigned char)i;

	for (int i = 0; i < 7; i++) {
		outportb(0x3C8, scroller_color_idx[i]);
		outportb(0x3C9, grad[i][0]);
		outportb(0x3C9, grad[i][1]);
		outportb(0x3C9, grad[i][2]);
	}
}

static void init_sine_table(void)
{
	for (int i = 0; i < 256; i++) {
		double v = SCROLL_AMPLITUDE * sin(i * (2.0 * 3.14159265358979 / 256.0));
		sin_tab[i] = (signed char)(v >= 0.0 ? v + 0.5 : v - 0.5);
	}
}

/* Gets the BIOS 8x8 font with INT 10h AX=1130h BH=03h. The ES:BP address it
   returns is reached through __djgpp_conventional_base. */
static void init_bios_font(void)
{
	__dpmi_regs r;
	r.x.ax = 0x1130;
	r.h.bh = 0x03;
	__dpmi_int(0x10, &r);
	unsigned long lin = ((unsigned long)r.x.es << 4) + r.x.bp;
	bios_font = (unsigned char *)(__djgpp_conventional_base + lin);
}

static void load_scroll_text(void)
{
	FILE *f = fopen("assets/scroll.txt", "r");
	if (!f) {
		scroll_text = (char *)malloc(2);
		scroll_text[0] = ' ';
		scroll_text[1] = '\0';
		scroll_text_px_width = SCROLL_PXCHAR;
		return;
	}
	fseek(f, 0, SEEK_END);
	long sz = ftell(f);
	fseek(f, 0, SEEK_SET);
	/* Pad both ends with a screen's worth of spaces so the text scrolls in from the right */
	int pad = SCREEN_W / SCROLL_PXCHAR + 1;
	scroll_text = (char *)malloc(sz + pad * 2 + 1);
	memset(scroll_text, ' ', pad);
	fread(scroll_text + pad, 1, sz, f);
	fclose(f);
	/* Line breaks become spaces */
	for (long i = pad; i < pad + sz; i++)
		if (scroll_text[i] == '\r' || scroll_text[i] == '\n')
			scroll_text[i] = ' ';
	memset(scroll_text + pad + sz, ' ', pad);
	scroll_text[pad + sz + pad] = '\0';
	scroll_text_px_width = (int)strlen(scroll_text) * SCROLL_PXCHAR;
}

static void render_scroller(unsigned char *buf)
{
	if (!bios_font || !scroll_text) return;

	int band_top = SCROLL_BASE_Y - SCROLL_AMPLITUDE - 2;
	if (band_top < 0) band_top = 0;
	clear_rect(buf, 0, band_top, SCREEN_W, SCREEN_H - band_top);

	for (int sx = 0; sx < SCREEN_W; sx++) {
		int tx       = (scroll_pos + sx) % scroll_text_px_width;
		int char_idx = tx / SCROLL_PXCHAR;
		int char_col = (tx % SCROLL_PXCHAR) / SCROLL_SCALE;

		unsigned char c = (unsigned char)scroll_text[char_idx];
		if (c < 32 || c > 126) continue;

		unsigned char *glyph = bios_font + c * SCROLL_CHAR_H;

		int wave_idx = (wave_tick + sx) & 0xFF;
		int base_y   = SCROLL_BASE_Y + sin_tab[wave_idx];

		/* Colour bands drift slowly across the screen */
		unsigned char color = scroller_color_idx[(sx / 46 + wave_tick / 40) % 7];

		for (int row = 0; row < SCROLL_CHAR_H; row++) {
			if (!((glyph[row] >> (7 - char_col)) & 1)) continue;
			for (int s = 0; s < SCROLL_SCALE; s++) {
				int py = base_y + row * SCROLL_SCALE + s;
				if ((unsigned)py < (unsigned)SCREEN_H)
					buf[py * SCREEN_W + sx] = color;
			}
		}
	}
}

void set_video_mode(int mode) {
	__dpmi_regs regs = {0};
	regs.x.ax = mode;
	__dpmi_int(0x10, &regs);
}

/* The AC flag (EFLAGS bit 18) can only be set on a 486 or later. */
static int is_486_or_better(void) {
	unsigned long orig, modified;
	__asm__ volatile(
			"pushfl         \n\t"
			"popl   %0      \n\t"
			"movl   %0, %1  \n\t"
			"xorl   $0x40000, %1\n\t"
			"pushl  %1      \n\t"
			"popfl          \n\t"
			"pushfl         \n\t"
			"popl   %1      \n\t"
			"pushl  %0      \n\t"
			"popfl"
			: "=r"(orig), "=r"(modified));
	return ((orig ^ modified) & 0x40000) != 0;
}

/* Small LCG, cheaper than rand() */
static unsigned long lcg_state = 12345UL;
static unsigned int fast_rand(void) {
	lcg_state = lcg_state * 1664525UL + 1013904223UL;
	return (unsigned int) (lcg_state >> 16);
}

void render_starfield(unsigned char *buf, int *pixel_head, int *pixel_count) {
	static int px[MAX_PIXELS] = {0}, py[MAX_PIXELS] = {0};

	if (*pixel_count == MAX_PIXELS)
		buf[px[*pixel_head] + py[*pixel_head] * SCREEN_W] = 0x00;

	int x = fast_rand() % SCREEN_W;
	int y = fast_rand() % SCREEN_H;
	buf[x + y * SCREEN_W] = 0xFF;
	px[*pixel_head] = x;
	py[*pixel_head] = y;
	*pixel_head = (*pixel_head + 1) % MAX_PIXELS;
	if (*pixel_count < MAX_PIXELS) (*pixel_count)++;
}

static int bmp_read_i32(unsigned char *p) {
	return p[0] | (p[1] << 8) | (p[2] << 16) | (p[3] << 24);
}

void set_vga_palette_from_bmp(unsigned char *bmp) {
	/* Color table: 256 entries at offset 54, each 4 bytes: B G R 0
	   VGA DAC takes 6-bit values; BMP stores 8-bit, so shift right by 2 */
	outportb(0x3C8, 0);
	for (int i = 0; i < 256; i++) {
		outportb(0x3C9, bmp[54 + i * 4 + 2] >> 2); /* R */
		outportb(0x3C9, bmp[54 + i * 4 + 1] >> 2); /* G */
		outportb(0x3C9, bmp[54 + i * 4 + 0] >> 2); /* B */
	}
}

static void clear_rect(unsigned char *buf, int x, int y, int w, int h) {
	int y0 = y < 0 ? 0 : y;
	int y1 = (y + h) > SCREEN_H ? SCREEN_H : (y + h);
	int x0 = x < 0 ? 0 : x;
	int x1 = (x + w) > SCREEN_W ? SCREEN_W : (x + w);
	if (x0 >= x1 || y0 >= y1) return;
	for (int r = y0; r < y1; r++)
		memset(buf + r * SCREEN_W + x0, 0x00, x1 - x0);
}

void render_bitmap(unsigned char *buf, struct imgData *img, int dst_x, int dst_y) {
	int width = img->width;
	int height = img->height;
	int flip = img->flip;
	unsigned char trans = (unsigned char) img->transparent;
	int has_trans = (img->transparent >= 0);

	/* Clip to the screen */
	int row0 = dst_y < 0 ? -dst_y : 0;
	int row1 = (dst_y + height) > SCREEN_H ? (SCREEN_H - dst_y) : height;
	int col0 = dst_x < 0 ? -dst_x : 0;
	int col1 = (dst_x + width) > SCREEN_W ? (SCREEN_W - dst_x) : width;
	if (row0 >= row1 || col0 >= col1) return;

	int ncols = col1 - col0;
	for (int row = row0; row < row1; row++) {
		int src_row = flip ? (height - 1 - row) : row;
		unsigned char *src = img->data + img->px_offset + src_row * img->row_stride + col0;
		unsigned char *dst = buf + (dst_y + row) * SCREEN_W + dst_x + col0;
		if (!has_trans) {
			memcpy(dst, src, ncols);
		} else {
			for (int c = 0; c < ncols; c++) {
				if (src[c] != trans)
					dst[c] = src[c];
			}
		}
	}
}

struct imgData load_logo(void) {
	struct imgData img = {0};
	img.transparent = -1;

	FILE *f = fopen("assets/dclogo6.bmp", "rb");
	if (!f) {
		printf("Failed to open logo file\n");
		return img;
	}
	fseek(f, 0, SEEK_END);
	img.num_bytes = ftell(f);
	fseek(f, 0, SEEK_SET);
	img.data = (unsigned char *) malloc(img.num_bytes);
	fread(img.data, 1, img.num_bytes, f);
	fclose(f);

	img.px_offset = bmp_read_i32(img.data + 10);
	img.width = bmp_read_i32(img.data + 18);
	{
		int raw_h = bmp_read_i32(img.data + 22);
		img.flip = (raw_h > 0);
		img.height = raw_h < 0 ? -raw_h : raw_h;
	}
	img.row_stride = (img.width + 3) & ~3;

	/* Pure green (0,255,0) in the palette is the transparent colour */
	for (int i = 0; i < 256; i++) {
		if (img.data[54 + i * 4 + 0] == 0 &&
			img.data[54 + i * 4 + 1] == 255 &&
			img.data[54 + i * 4 + 2] == 0) {
			img.transparent = i;
			break;
		}
	}
	return img;
}


/* /lowio: idle between frames without port I/O.
   uclock() reads the PIT through ports 40h/43h, so the normal frame-budget
   spin loop puts hundreds of thousands of I/O cycles a second on the bus.
   With /lowio the loop instead spins on memory for ~250 us between clock reads. */
static unsigned long lowio_spins = 1000;

static void lowio_calibrate(void) {
	const unsigned long n = 200000;
	volatile unsigned long i;
	uclock_t t0 = uclock();
	for (i = 0; i < n; i++)
		;
	uclock_t dt = uclock() - t0;
	if (dt > 0)
		lowio_spins = (unsigned long)((unsigned long long)n * UCLOCKS_PER_SEC / 4000 / dt);
	if (lowio_spins < 10)
		lowio_spins = 10;
	dbg_printf("/lowio: %lu spins per 250 us pause\n", lowio_spins);
	dbg_sync();
}

static void lowio_pause(void) {
	for (volatile unsigned long i = 0; i < lowio_spins; i++)
		;
}

static void print_usage(void) {
	printf("Options:\n"
		   "  /debug       write system and sound diagnostics to DEBUG.LOG\n"
		   "  /sb /gus     force a sound driver (default: auto)\n"
		   "  /compat      drive any Sound Blaster as a plain DSP 2.01 card\n"
		   "  /rate:N      mixing rate in Hz (default 22050, 11025 on a 386)\n"
		   "  /nopoll      mix only from the SB interrupt\n"
		   "  /gusio       upload GUS samples with port I/O instead of DMA\n"
		   "  /silent      play the music at volume 0 (tests for card noise)\n"
		   "  /nosound     run without touching the sound card\n"
		   "  /lowio       idle between frames without hammering I/O ports\n");
}

/* Accepts /opt or -opt, case-insensitive. Returns 0 on an unknown option. */
static int parse_args(int argc, char **argv, struct sound_opts *so, int *debug) {
	for (int i = 1; i < argc; i++) {
		char a[32];
		const char *s = argv[i];
		if (*s == '/' || *s == '-')
			s++;
		int n = 0;
		while (s[n] && n < (int)sizeof a - 1) {
			a[n] = (char)tolower((unsigned char)s[n]);
			n++;
		}
		a[n] = 0;
		if (!strcmp(a, "debug")) *debug = 1;
		else if (!strcmp(a, "sb")) so->force = SND_SB;
		else if (!strcmp(a, "gus")) so->force = SND_GUS;
		else if (!strcmp(a, "compat")) so->compat = 1;
		else if (!strcmp(a, "nopoll")) so->nopoll = 1;
		else if (!strcmp(a, "gusio")) so->gusio = 1;
		else if (!strcmp(a, "silent")) so->silent = 1;
		else if (!strcmp(a, "nosound")) so->nosound = 1;
		else if (!strcmp(a, "lowio")) so->lowio = 1;
		else if (!strncmp(a, "rate:", 5) || !strncmp(a, "rate=", 5)) so->rate = atoi(a + 5);
		else return 0;
	}
	return 1;
}

int main(int argc, char **argv) {
#ifdef GDB_IMPLEMENTATION
	gdb_start();
#endif
	/* Ctrl-C / Ctrl-Break would kill the program with the sound card's IRQ
	   still hooked, which crashes DOS. Turned off, Ctrl-C is an ordinary
	   key, so it ends the intro through the normal shutdown path. */
	__djgpp_set_ctrl_c(0);
	struct sound_opts so = { SND_AUTO, 0, 0, 0, 0, 0, 0, 0 };
	int debug = 0;
	if (!parse_args(argc, argv, &so, &debug)) {
		print_usage();
		return 1;
	}
	if (so.rate <= 0)
		so.rate = is_486_or_better() ? 22050 : 11025;
	if (so.rate < 4000) so.rate = 4000;
	if (so.rate > 44100) so.rate = 44100;

	FILE *fptr = fopen("stderr.txt", "w");
	if (fptr == NULL) {
		printf("Failed to open stderr.txt for writing\n");
		return 1;
	}
	/* stderr goes to a file; DOSBox's console output is unreliable */
	dup2(fileno(fptr), fileno(stderr));

	if (debug && dbg_open("DEBUG.LOG", argc, argv))
		dbg_log_system();

	MODULE *module = NULL;
	int readyToPlay = 0;
	if (so.nosound) {
		dbg_printf("/nosound: the sound card is never touched\n");
		dbg_sync();
	} else {
		if (!sound_init(&so)) {
			printf("No Sound Blaster or Gravis UltraSound found.\n"
				   "Set BLASTER (e.g. SET BLASTER=A220 I5 D1 H5 T6) or ULTRASND,\n"
				   "or run with /sb or /gus. Run with /debug to write DEBUG.LOG.\n");
			fprintf(stderr, "No sound card found: %s\n", MikMod_strerror(MikMod_errno));
			dbg_close();
			fclose(fptr);
			return 1;
		}
		dbg_printf("Loading module (samples are uploaded to the card now)...\n");
		dbg_sync();
		module = Player_Load("assets/music.xm", 64, 0);
		if (module) {
			readyToPlay = 1;
			dbg_printf("Module loaded\n");
			sound_loaded();
		} else {
			fprintf(stderr, "Could not load module, reason: %s\n",
					MikMod_strerror(MikMod_errno));
			dbg_printf("Could not load module: %s\n", MikMod_strerror(MikMod_errno));
		}
	}
	if (so.lowio)
		lowio_calibrate();

	set_video_mode(0x13);

	int pixel_count = 0, pixel_head = 0;
	unsigned char *vram = (unsigned char *) (__djgpp_conventional_base + 0xa0000);
	struct imgData logo = load_logo();
	if (!logo.data) {
		set_video_mode(0x3);
		printf("Failed to load logo\n");
		sound_shutdown(module);
		dbg_close();
		return 1;
	}

	set_vga_palette_from_bmp(logo.data);
	outportb(0x3C8, 255);
	outportb(0x3C9, 63);
	outportb(0x3C9, 63);
	outportb(0x3C9, 63);
	init_scroller_palette(logo.data);
	init_sine_table();
	load_scroll_text();

	__djgpp_nearptr_enable();
	init_bios_font();
	memset(backbuf, 0, SCREEN_BYTES);

	int yPos = 0;
	uclock_t prev_frame_start = 0;
	uclock_t music_started = 0;
	int reports_done = 0;
	unsigned long frames = 0;
	uclock_t loop_start = uclock();
	while (!kbhit()) {
		uclock_t frame_start = uclock();
		uclock_t frame_dt = prev_frame_start ? frame_start - prev_frame_start
		                                     : UCLOCKS_PER_SEC / 60;
		prev_frame_start = frame_start;
		render_starfield(backbuf, &pixel_head, &pixel_count);

		if (yPos < 50) {
			/* Logo slides in one pixel per frame */
			clear_rect(backbuf, 80, yPos, logo.width, logo.height);
			yPos++;
			render_bitmap(backbuf, &logo, 80, yPos);
		} else {
			render_bitmap(backbuf, &logo, 80, yPos);
			render_scroller(backbuf);
			/* About 60 px/s whatever the frame rate */
			int advance = (int)((unsigned long)frame_dt * 60 / UCLOCKS_PER_SEC);
			if (advance < 1) advance = 1;
			if (advance > 8) advance = 8; /* don't jump after a stall */
			scroll_pos = (scroll_pos + advance) % scroll_text_px_width;
			wave_tick  = (wave_tick  + advance * 4) & 0xFF;
			if (readyToPlay) {
				sound_start(module);
				music_started = uclock();
				readyToPlay = 0;
			}
		}

		memcpy(vram, backbuf, SCREEN_BYTES);

		/* Spend the rest of the 1/60 s frame keeping the sound buffer full.
		   Always runs at least once, even if drawing took the whole frame. */
		do {
			if (!so.nosound) {
				MikMod_Update();
				sound_poll();
			}
			if (so.lowio)
				lowio_pause();
		} while (uclock() - frame_start < UCLOCKS_PER_SEC / 60);
		frames++;

		/* Debug snapshots 1 s and 5 s after the music starts */
		if (dbg_enabled && music_started && reports_done < 2) {
			uclock_t since = uclock() - music_started;
			if (reports_done == 0 && since >= UCLOCKS_PER_SEC) {
				sound_report("1 second");
				reports_done++;
			} else if (reports_done == 1 && since >= 5 * UCLOCKS_PER_SEC) {
				sound_report("5 seconds");
				reports_done++;
			}
		}

#ifdef GDB_IMPLEMENTATION
		gdb_checkpoint();
#endif
	}
	/* Eat the key that ended the loop so it doesn't leak into the next program
	   (e.g. the next run in SNDTEST.BAT would quit immediately). */
	while (kbhit())
		getkey();

	{
		unsigned long ms = (unsigned long)((uclock() - loop_start) * 1000 / UCLOCKS_PER_SEC);
		dbg_printf("Frames %lu in %lu ms (%lu.%lu fps)\n", frames, ms,
				   ms ? frames * 1000 / ms : 0, ms ? (frames * 10000 / ms) % 10 : 0);
	}

	/* Stop sound while the near pointer and DMA buffer are still valid: the SB
	   IRQ handler writes into the DMA buffer until MikMod_Exit unhooks it. */
	sound_shutdown(module);
	__djgpp_nearptr_disable();

	set_video_mode(0x3);
	fclose(fptr);
	FILE *file = fopen("assets/test.txt", "r");
	if (file) {
		fseek(file, 0, SEEK_END);
		long int num_bytes = ftell(file);
		fseek(file, 0, SEEK_SET);
		unsigned char *file_content = (unsigned char *) malloc(num_bytes + 1);
		fread(file_content, 1, num_bytes, file);
		file_content[num_bytes] = 0;
		printf("%s\n", file_content);
		fclose(file);
	}
	dbg_close();
	return 0;
}
