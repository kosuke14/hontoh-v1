/* Force-included before every Hontoh translation unit (host and V1 target).
 * It has no system includes so feature-test macros in source files stay open.
 * It keeps old glibc's signal.h from pulling in its own pthread_t while our
 * compatibility runtime supplies the real definition. */
#ifndef TRON_PREC_H
#define TRON_PREC_H
#ifndef _BITS_PTHREADTYPES_COMMON_H
#define _BITS_PTHREADTYPES_COMMON_H 1
#endif
#ifndef TRON_PTHREAD_T_DEFINED
#define TRON_PTHREAD_T_DEFINED 1
struct tron_pthread;
typedef struct tron_pthread *pthread_t;
#endif
#endif
