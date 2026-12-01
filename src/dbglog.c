#include <dos.h>
#include <dpmi.h>
#include <go32.h>
#include <pc.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/farptr.h>
#include <time.h>
#include <unistd.h>
#include <mikmod.h>

#include "dbglog.h"

int dbg_enabled = 0;

static FILE    *dbg_file = NULL;
static uclock_t dbg_t0;

int dbg_open(const char *path, int argc, char **argv)
{
	dbg_file = fopen(path, "a");
	if (!dbg_file)
		return 0;
	dbg_enabled = 1;
	dbg_t0 = uclock();

	time_t now = time(NULL);
	fprintf(dbg_file, "\n==================================================\n");
	fprintf(dbg_file, "Run started %s", ctime(&now));
	fprintf(dbg_file, "Command line:");
	for (int i = 0; i < argc; i++)
		fprintf(dbg_file, " %s", argv[i]);
	fprintf(dbg_file, "\nBuilt %s %s, gcc %s, DJGPP %d.%02d, libmikmod %ld.%ld.%ld\n",
			__DATE__, __TIME__, __VERSION__, __DJGPP__, __DJGPP_MINOR__,
			(MikMod_GetVersion() >> 16) & 255, (MikMod_GetVersion() >> 8) & 255,
			MikMod_GetVersion() & 255);
	dbg_sync();
	return 1;
}

void dbg_close(void)
{
	if (!dbg_file)
		return;
	dbg_printf("Run finished\n");
	fclose(dbg_file);
	dbg_file = NULL;
	dbg_enabled = 0;
}

void dbg_printf(const char *fmt, ...)
{
	if (!dbg_file)
		return;
	unsigned long ms = (unsigned long)((uclock() - dbg_t0) * 1000 / UCLOCKS_PER_SEC);
	fprintf(dbg_file, "[%6lu.%03lu] ", ms / 1000, ms % 1000);
	va_list ap;
	va_start(ap, fmt);
	vfprintf(dbg_file, fmt, ap);
	va_end(ap);
}

void dbg_sync(void)
{
	if (!dbg_file)
		return;
	fflush(dbg_file);
	fsync(fileno(dbg_file)); /* INT 21h/68h: commit DOS buffers to disk */
}

/* CPU */

/* Returns 1 if the given EFLAGS bit can be toggled. */
static int eflags_bit_toggles(unsigned long bit)
{
	unsigned long orig, modified;
	__asm__ volatile(
			"pushfl          \n\t"
			"popl   %0       \n\t"
			"movl   %0, %1   \n\t"
			"xorl   %2, %1   \n\t"
			"pushl  %1       \n\t"
			"popfl           \n\t"
			"pushfl          \n\t"
			"popl   %1       \n\t"
			"pushl  %0       \n\t"
			"popfl"
			: "=&r"(orig), "=&r"(modified)
			: "ri"(bit));
	return ((orig ^ modified) & bit) != 0;
}

static void cpuid(unsigned long leaf, unsigned long r[4])
{
	__asm__ volatile("cpuid"
					 : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3])
					 : "a"(leaf), "c"(0));
}

static unsigned long long rdtsc(void)
{
	unsigned long lo, hi;
	__asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
	return ((unsigned long long)hi << 32) | lo;
}

static void log_cpu(void)
{
	if (!eflags_bit_toggles(0x40000)) {
		dbg_printf("CPU: 386 class (no AC flag), FPU %s\n", _8087 ? "present" : "absent");
		return;
	}
	if (!eflags_bit_toggles(0x200000)) {
		dbg_printf("CPU: 486 class without CPUID, FPU %s\n", _8087 ? "present" : "absent");
		return;
	}

	unsigned long r[4];
	char vendor[13];
	cpuid(0, r);
	unsigned long max_leaf = r[0];
	memcpy(vendor + 0, &r[1], 4);
	memcpy(vendor + 4, &r[3], 4);
	memcpy(vendor + 8, &r[2], 4);
	vendor[12] = 0;

	unsigned long sig = 0, feat = 0;
	if (max_leaf >= 1) {
		cpuid(1, r);
		sig = r[0];
		feat = r[3];
	}
	dbg_printf("CPU: %s family %lu model %lu stepping %lu, features %08lx (FPU %s, TSC %s, MMX %s)\n",
			   vendor, (sig >> 8) & 15, (sig >> 4) & 15, sig & 15, feat,
			   (feat & 1) ? "yes" : "no", (feat & 0x10) ? "yes" : "no",
			   (feat & 0x800000) ? "yes" : "no");

	cpuid(0x80000000UL, r);
	if (r[0] >= 0x80000004UL && r[0] < 0x8000FFFFUL) {
		char brand[49];
		for (unsigned long i = 0; i < 3; i++) {
			cpuid(0x80000002UL + i, r);
			memcpy(brand + i * 16, r, 16);
		}
		brand[48] = 0;
		char *b = brand;
		while (*b == ' ')
			b++;
		dbg_printf("CPU brand: %s\n", b);
	}

	if (feat & 0x10) {
		/* Measure TSC against the PIT over ~1/4 second */
		uclock_t u0 = uclock();
		unsigned long long t0 = rdtsc();
		uclock_t u1;
		while ((u1 = uclock()) - u0 < UCLOCKS_PER_SEC / 4)
			;
		unsigned long long t1 = rdtsc();
		unsigned long khz = (unsigned long)((t1 - t0) * (UCLOCKS_PER_SEC / 1000) / (u1 - u0));
		dbg_printf("CPU clock: ~%lu.%lu MHz (TSC vs PIT; unreliable under Windows)\n",
				   khz / 1000, (khz % 1000) / 100);
	}
}

/* DOS / Windows / DPMI / memory */

static void log_dos_windows(void)
{
	__dpmi_regs r;

	memset(&r, 0, sizeof r);
	r.x.ax = 0x3000;
	__dpmi_int(0x21, &r);
	int maj = r.h.al, min = r.h.ah, oem = r.h.bh;

	memset(&r, 0, sizeof r);
	r.x.ax = 0x3306;
	__dpmi_int(0x21, &r);
	if (r.h.al != 0xFF && r.h.bl >= 5)
		dbg_printf("DOS: reports %d.%02d, true version %d.%02d, OEM %02x, DOS %s HMA\n",
				   maj, min, r.h.bl, r.h.bh, oem, (r.h.dh & 0x10) ? "in" : "not in");
	else
		dbg_printf("DOS: reports %d.%02d, OEM %02x\n", maj, min, oem);

	/* INT 2Fh AX=1600h: Windows enhanced mode installation check */
	memset(&r, 0, sizeof r);
	r.x.ax = 0x1600;
	__dpmi_int(0x2F, &r);
	if (r.h.al == 0x00 || r.h.al == 0x80)
		dbg_printf("Windows: not running (plain DOS / MS-DOS mode)\n");
	else if (r.h.al == 0x01 || r.h.al == 0xFF)
		dbg_printf("Windows: Windows/386 2.x\n");
	else
		dbg_printf("Windows: running, version %d.%02d (DOS box: SB is virtualised by Windows)\n",
				   r.h.al, r.h.ah);

	__dpmi_version_ret v;
	if (__dpmi_get_version(&v) == 0)
		dbg_printf("DPMI: version %d.%02d, flags %04x, cpu %d, PIC bases %02x/%02x\n",
				   v.major, v.minor, v.flags, v.cpu, v.master_pic, v.slave_pic);
	int caps;
	char vendor[128];
	memset(vendor, 0, sizeof vendor);
	if (__dpmi_get_capabilities(&caps, vendor) == 0)
		dbg_printf("DPMI host: %.120s (v%d.%d), caps %04x\n", vendor + 2,
				   (unsigned char)vendor[0], (unsigned char)vendor[1], caps);
	else
		dbg_printf("DPMI host: vendor not reported (DPMI 0.9 host, e.g. Windows)\n");

	/* EMS / VCPI (EMM386, QEMM). Only call INT 67h if something owns the vector. */
	__dpmi_raddr v67;
	__dpmi_get_real_mode_interrupt_vector(0x67, &v67);
	if (v67.segment == 0 && v67.offset16 == 0) {
		dbg_printf("EMS/VCPI: no INT 67h handler\n");
	} else {
		memset(&r, 0, sizeof r);
		r.h.ah = 0x40;
		__dpmi_int(0x67, &r);
		int ems = (r.h.ah == 0);
		memset(&r, 0, sizeof r);
		r.x.ax = 0xDE00;
		__dpmi_int(0x67, &r);
		if (r.h.ah == 0)
			dbg_printf("EMS: %s, VCPI %d.%d present (memory manager loaded)\n",
					   ems ? "yes" : "no", r.h.bh, r.h.bl);
		else
			dbg_printf("EMS: %s, VCPI not present\n", ems ? "yes" : "no");
	}

	memset(&r, 0, sizeof r);
	r.h.ah = 0x48;
	r.x.bx = 0xFFFF;
	__dpmi_int(0x21, &r);
	dbg_printf("Memory: largest free DOS block %lu KB, DPMI free physical %lu KB\n",
			   (unsigned long)r.x.bx * 16 / 1024,
			   _go32_dpmi_remaining_physical_memory() / 1024);
}

static void log_bios_env(void)
{
	char date[9];
	for (int i = 0; i < 8; i++) {
		char c = _farpeekb(_dos_ds, 0xFFFF5 + i);
		date[i] = (c >= 32 && c < 127) ? c : '?';
	}
	date[8] = 0;
	dbg_printf("BIOS: date %s, model byte %02x\n", date, _farpeekb(_dos_ds, 0xFFFFE));
	dbg_printf("PIC masks: master %02x slave %02x (set bit = IRQ disabled)\n",
			   inportb(0x21), inportb(0xA1));

	static const char *vars[] = { "BLASTER", "ULTRASND", "ULTRADIR", "WSS", "MIDI",
								  "SOUND", "windir", "winbootdir", NULL };
	for (int i = 0; vars[i]; i++) {
		const char *val = getenv(vars[i]);
		dbg_printf("env %-10s = %s\n", vars[i], val ? val : "(not set)");
	}
}

void dbg_log_system(void)
{
	if (!dbg_file)
		return;
	log_cpu();
	log_dos_windows();
	log_bios_env();
	dbg_sync();
}
