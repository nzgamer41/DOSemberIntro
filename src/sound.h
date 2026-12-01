#ifndef SOUND_H
#define SOUND_H

#include <mikmod.h>

enum sound_force { SND_AUTO, SND_SB, SND_GUS };

struct sound_opts {
	enum sound_force force; /* /sb /gus                                         */
	int compat;             /* /compat: drive any SB as a DSP 2.01 (plain 8-bit) */
	int rate;               /* /rate:N  mixing rate in Hz, 0 = pick by CPU       */
	int nopoll;             /* /nopoll: mix only from the SB IRQ (old behaviour) */
	int gusio;              /* /gusio: upload GUS samples with port I/O, not DMA */
	int silent;             /* /silent: play the module at volume 0 (noise test)  */
	int nosound;            /* /nosound: never touch the sound card (main.c)      */
	int lowio;              /* /lowio: idle without polling I/O ports (main.c)    */
};

/* Detects and initialises a Sound Blaster or GUS. Returns 0 if neither works. */
int  sound_init(const struct sound_opts *opts);
/* Call after Player_Load: logs the GUS state once the samples are on the card. */
void sound_loaded(void);
void sound_start(MODULE *module);
/* Call often from the main loop: tops up the SB DMA buffer even if the
   card's IRQ never reaches us (wrong IRQ, IRQ not routed, etc.). */
void sound_poll(void);
/* Writes driver and DMA/IRQ state to the debug log. */
void sound_report(const char *label);
void sound_shutdown(MODULE *module);

#endif
