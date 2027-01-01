/*
 * Hontoh RTOS player glue - dynamic loading and stack unwinding, honestly
 * unavailable.
 *
 * The image is one static, freestanding ELF: there is no dynamic linker,
 * no shared-object namespace and no unwinder tables (the build drops
 * .eh_frame).  The calls below come from code that treats failure as a
 * feature switch, so the honest answers keep those features off:
 *
 *   dlopen()/dlsym()/dlclose()  NULL/-1 with a dlerror() message; every
 *                               caller (sndfile, aacdec, networkshare's
 *                               libcurl, tls' OpenSSL, png_write's zlib,
 *                               sqlite's extension loader) checks for
 *                               NULL and takes its documented fallback.
 *   dl_iterate_phdr()           0 without ever invoking the callback:
 *                               there are no loadable segments beyond
 *                               the one static image, which is exactly
 *                               what "no modules" means.  Callers
 *                               (OpenJOC's Rust backtraces) then report
 *                               an empty module list instead of lies.
 *   _Unwind_Backtrace()         _URC_NO_REASON without walking frames
 *                               (no unwind tables exist to walk).
 *   _Unwind_GetIP()             0 (only reachable from a backtrace
 *                               callback, which never fires above).
 *
 * Nothing here fakes success: no handle is ever handed out, no module is
 * ever reported.
 */
#define _GNU_SOURCE
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <dlfcn.h>
#include <link.h>
#include <unwind.h>

/* ---- dlfcn ------------------------------------------------------------------ */

static char g_dl_err[96];
static int g_dl_err_valid;

static void dl_fail(const char *what)
{
	snprintf(g_dl_err, sizeof(g_dl_err), "%s", what);
	g_dl_err_valid = 1;
}

void *dlopen(const char *filename, int flags)
{
	(void)flags;
	dl_fail("dynamic loading unavailable in bare-metal image");
	if (filename)
		snprintf(g_dl_err, sizeof(g_dl_err),
			 "dynamic loading unavailable in bare-metal image"
			 " (%s)", filename);
	return NULL;
}

void *dlsym(void *handle, const char *symbol)
{
	(void)handle;
	(void)symbol;
	dl_fail("dynamic loading unavailable in bare-metal image");
	return NULL;
}

int dlclose(void *handle)
{
	(void)handle;
	/* No handle was ever handed out; refusing keeps the bookkeeping
	 * truthful instead of inventing a success. */
	dl_fail("dynamic loading unavailable in bare-metal image");
	return -1;
}

char *dlerror(void)
{
	if (!g_dl_err_valid)
		return NULL;
	g_dl_err_valid = 0;
	return g_dl_err;
}

/* ---- phdr iteration ------------------------------------------------------------ */

int dl_iterate_phdr(int (*callback)(struct dl_phdr_info *info, size_t size,
				    void *data), void *data)
{
	(void)callback;
	(void)data;
	/* One static image, no phdr metadata kept: reporting zero modules
	 * is the truthful inventory.  Returning 0 means the iteration
	 * stopped "immediately", which callers read as an empty list. */
	return 0;
}

/* ---- unwinding --------------------------------------------------------------------- */

_Unwind_Reason_Code _Unwind_Backtrace(_Unwind_Trace_Fn trace, void *trace_argument)
{
	(void)trace;
	(void)trace_argument;
	/* No .eh_frame exists in this image, so there is nothing to walk:
	 * answer "no reason to stop" with zero frames visited. */
	return _URC_NO_REASON;
}

uintptr_t _Unwind_GetIP(struct _Unwind_Context *context)
{
	(void)context;
	return 0;
}
