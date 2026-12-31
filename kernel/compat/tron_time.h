/* Hontoh time helper prototypes; no system headers on purpose so the file
 * can be force-included before glibc_compat.h without closing feature doors. */
#ifndef TRON_COMPAT_TIME_H
#define TRON_COMPAT_TIME_H
#ifdef __cplusplus
extern "C" {
#endif
int tron_sleep_us(unsigned int us);
unsigned int tron_sleep_s(unsigned int s);
#ifdef __cplusplus
}
#endif
#endif
