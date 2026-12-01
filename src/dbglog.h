#ifndef DBGLOG_H
#define DBGLOG_H

/* Optional diagnostic log (enabled with /debug on the command line).
   Every call is a no-op while the log is closed, so callers never need to check. */

extern int dbg_enabled;

int  dbg_open(const char *path, int argc, char **argv);
void dbg_close(void);
void dbg_printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void dbg_sync(void);        /* flush and commit to disk, so a crash or reboot keeps the log */
void dbg_log_system(void);  /* CPU, DOS, Windows, DPMI, memory, BIOS, environment */

#endif
