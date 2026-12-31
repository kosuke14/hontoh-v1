/*
 * Hontoh - a compact µITRON 4.0-based real-time kernel for SonixOS
 *
 * The service call names, object identifiers, error codes and wait semantics
 * follow the µITRON 4.0 specification (standard profile subset).  Hontoh
 * implements the kernel on top of a small board support port: the port owns
 * CPU execution contexts (POSIX threads on the V1 Linux BSP, host threads in
 * the simulator) while Hontoh owns task states, priority inheritance,
 * synchronization objects, memory pools and time management.
 */
#ifndef TRON_H
#define TRON_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ */
/* Basic types (µITRON 4.0 naming)                                     */
/* ------------------------------------------------------------------ */
typedef int32_t  ID;
typedef int32_t  ER;
typedef int32_t  PRI;
typedef int32_t  TMO;
typedef int32_t  RELTIM;
typedef int32_t  SYSTIM;
typedef int32_t  ER_UINT;
typedef uint32_t ATR;
typedef uint32_t STAT;
typedef uint32_t TSTAT;
typedef uint32_t UINT;
typedef uint32_t SZ;
typedef intptr_t VP_INT;
typedef void    *VP;

typedef void (*TASK_ENTRY)(VP_INT exinf);
typedef void (*CYCHDR)(VP_INT exinf);
typedef void (*ALMHDR)(VP_INT exinf);

/* Task priorities: lower numeric value is a higher priority (µITRON rule). */
#define TPRI_MIN  1
#define TPRI_MAX  63
#define TPRI_SELF 0

/* Wait / timeout constants */
#define TMO_POL  0
#define TMO_FEVR (-1)
#define TMO_NBLK (-2)

/* Task states (TSTAT) */
#define TTS_RUN  0x0001u
#define TTS_RDY  0x0002u
#define TTS_WAI  0x0004u
#define TTS_SUS  0x0008u
#define TTS_WAS  0x000cu
#define TTS_DMT  0x0010u

/* Wait causes */
#define TTW_SLP  0x0001u
#define TTW_DLY  0x0002u
#define TTW_SEM  0x0004u
#define TTW_FLG  0x0008u
#define TTW_MBX  0x0010u
#define TTW_MTX  0x0020u
#define TTW_MBF  0x0040u
#define TTW_MPL  0x0080u
#define TTW_MPF  0x0100u
#define TTW_JOIN 0x0200u

/* Error codes (µITRON 4.0) */
#define E_OK      0
#define E_SYS     (-5)
#define E_NOSPT   (-9)
#define E_RSFN    (-10)
#define E_RSATR   (-11)
#define E_PAR     (-17)
#define E_ID      (-18)
#define E_CTX     (-25)
#define E_MACV    (-26)
#define E_OACV    (-27)
#define E_ILUSE   (-28)
#define E_NOMEM   (-33)
#define E_NOID    (-34)
#define E_OBJ     (-41)
#define E_NOEXS   (-42)
#define E_QOVR    (-43)
#define E_RLWAI   (-49)
#define E_TMOUT   (-50)
#define E_DLT     (-51)
#define E_CLS     (-52)
#define E_WUL     (-53)
#define E_ABORT   (-54)
#define E_RONLY   (-55)

/* Eventflag wait modes */
#define TWF_ANDW  0x00u
#define TWF_ORW   0x01u
#define TWF_CLR   0x10u
#define TWF_BITCLR 0x20u

/* Task attributes */
#define TA_HLNG   0x00000001u
#define TA_ASM    0x00000000u
#define TA_WMUL   0x00000008u
#define TA_STA    0x00000002u
#define TA_ACT    0x00000002u

/* Fixed/variable memory pool attributes */
#define TA_TFIFO  0x00000000u
#define TA_TPRI   0x00000001u

/* Mailbox / message buffer */
typedef struct t_msg {
	struct t_msg *next;
	VP_INT msgpri;
} T_MSG;

/* ------------------------------------------------------------------ */
/* Object creation / reference structures                              */
/* ------------------------------------------------------------------ */
typedef struct t_ctsk {
	ATR      tskatr;
	VP_INT   exinf;
	TASK_ENTRY task;
	PRI      itskpri;
	SZ       stksz;
	void    *stk;
	const char *name;
} T_CTSK;

typedef struct t_rtsk {
	TSTAT    tskstat;
	PRI      tskpri;
	PRI      tskbpri;
	TSTAT    tskwait;
	ID       wobjid;
	TMO      lefttmo;
	UINT     actcnt;
	UINT     wupcnt;
	UINT     suscnt;
} T_RTSK;

typedef struct t_csem {
	ATR  sematr;
	UINT isemcnt;
	UINT maxsem;
} T_CSEM;

typedef struct t_rsem {
	ID   wtskid;
	UINT semcnt;
} T_RSEM;

typedef struct t_cflg {
	ATR  flgatr;
	UINT iflgptn;
} T_CFLG;

typedef struct t_rflg {
	ID   wtskid;
	UINT flgptn;
} T_RFLG;

typedef struct t_cmbx {
	ATR tmbxatr;
} T_CMBX;

typedef struct t_rmbx {
	ID    wtskid;
	T_MSG *pk_msg;
} T_RMBX;

typedef struct t_cmtx {
	ATR mtxatr;
	PRI ceilpri;
} T_CMTX;

typedef struct t_rmtx {
	ID  htskid;
	ID  wtskid;
} T_RMTX;

typedef struct t_cmpl {
	ATR  mplatr;
	SZ   blksz;
	UINT blkcnt;
	void *mpl;
} T_CMPL;

typedef struct t_rmpl {
	ID   wtskid;
	UINT blkcnt;
} T_RMPL;

typedef struct t_cmpf {
	ATR  mpfatr;
	SZ   blksz;
	SZ   siz;
	UINT blkcnt;
	void *mpf;
} T_CMPF;

typedef struct t_rmpf {
	ID   wtskid;
	SZ   fblksz;
	UINT blkcnt;
} T_RMPF;

typedef struct t_cmbf {
	ATR  mbfatr;
	SZ   bufsz;
	SZ   maxsz;
	void *buf;
} T_CMBF;

typedef struct t_rmbf {
	ID       wtskid;
	UINT     bufsz;
	SZ       maxmsz;
} T_RMBF;

typedef struct t_ccyc {
	ATR    cycatr;
	VP_INT exinf;
	CYCHDR cychdr;
	RELTIM cyctim;
	TMO    cychdr_init;
} T_CCYC;

typedef struct t_rcyc {
	STAT   cycstat;
	RELTIM lefttim;
} T_RCYC;

typedef struct t_calm {
	ATR    almatr;
	VP_INT exinf;
	ALMHDR almhdr;
} T_CALM;

typedef struct t_ralm {
	STAT   almstat;
	TMO    lefttim;
} T_RALM;

/* ------------------------------------------------------------------ */
/* System management                                                   */
/* ------------------------------------------------------------------ */
ER       tk_initialize(void);
ER       tron_kernel_init(void);
bool     tron_kernel_ready(void);
const char *tron_kernel_version(void);

ER       tk_get_tim(SYSTIM *pk_tim);
ER       tk_set_tim(SYSTIM tim);
ER       tk_get_sytim(SYSTIM *pk_tim);

ER       tk_loc_cpu(void);
ER       tk_unl_cpu(void);
ER       tk_dis_dsp(void);
ER       tk_ena_dsp(void);
ER       tk_dis_int(void);
ER       tk_ena_int(void);

/* ------------------------------------------------------------------ */
/* Task management                                                     */
/* ------------------------------------------------------------------ */
ID       tk_cre_tsk(const T_CTSK *pk_ctsk);
ER       tk_del_tsk(ID tskid);
ER       tk_sta_tsk(ID tskid, VP_INT exinf);
void     tk_ext_tsk(void);
void     tk_exd_tsk(void);
ER       tk_ter_tsk(ID tskid);
ER       tk_chg_pri(ID tskid, PRI tskpri);
ER       tk_get_tid(void);
ER       tk_ref_tsk(ID tskid, T_RTSK *pk_rtsk);
ER       tk_slp_tsk(TMO tmout);
ER       tk_tslp_tsk(TMO tmout);
ER       tk_wup_tsk(ID tskid);
ER       tk_can_wup(ID tskid);
ER       tk_rel_wai(ID tskid);
ER       tk_sus_tsk(ID tskid);
ER       tk_rsm_tsk(ID tskid);
ER       tk_dly_tsk(RELTIM dlytim);
ER       tk_rot_rdq(PRI tskpri);
ER       tk_sleep_us(uint32_t us);

/* ------------------------------------------------------------------ */
/* Semaphores                                                          */
/* ------------------------------------------------------------------ */
ID       tk_cre_sem(const T_CSEM *pk_csem);
ER       tk_del_sem(ID semid);
ER       tk_sig_sem(ID semid, UINT cnt);
ER       tk_wai_sem(ID semid, UINT cnt, TMO tmout);
ER       tk_pol_sem(ID semid);
ER       tk_ref_sem(ID semid, T_RSEM *pk_rsem);

/* ------------------------------------------------------------------ */
/* Event flags                                                         */
/* ------------------------------------------------------------------ */
ID       tk_cre_flg(const T_CFLG *pk_cflg);
ER       tk_del_flg(ID flgid);
ER       tk_set_flg(ID flgid, UINT setptn);
ER       tk_clr_flg(ID flgid, UINT clrptn);
ER       tk_wai_flg(ID flgid, UINT waiptn, UINT wfmode, UINT *p_flgptn, TMO tmout);
ER       tk_pol_flg(ID flgid, UINT waiptn, UINT wfmode, UINT *p_flgptn);
ER       tk_ref_flg(ID flgid, T_RFLG *pk_rflg);

/* ------------------------------------------------------------------ */
/* Mailboxes                                                           */
/* ------------------------------------------------------------------ */
ID       tk_cre_mbx(const T_CMBX *pk_cmbx);
ER       tk_del_mbx(ID mbxid);
ER       tk_snd_mbx(ID mbxid, T_MSG *pk_msg);
ER       tk_rcv_mbx(ID mbxid, T_MSG **ppk_msg, TMO tmout);
ER       tk_ref_mbx(ID mbxid, T_RMBX *pk_rmbx);

/* ------------------------------------------------------------------ */
/* Mutexes (priority inheritance)                                      */
/* ------------------------------------------------------------------ */
ID       tk_cre_mtx(const T_CMTX *pk_cmtx);
ER       tk_del_mtx(ID mtxid);
ER       tk_loc_mtx(ID mtxid, TMO tmout);
ER       tk_unl_mtx(ID mtxid);
ER       tk_ref_mtx(ID mtxid, T_RMTX *pk_rmtx);

/* ------------------------------------------------------------------ */
/* Memory pools                                                        */
/* ------------------------------------------------------------------ */
ID       tk_cre_mpl(const T_CMPL *pk_cmpl);
ER       tk_del_mpl(ID mplid);
ER       tk_get_blk(ID mplid, VP *p_blk, TMO tmout);
ER       tk_rel_blk(ID mplid, VP blk);
ER       tk_ref_mpl(ID mplid, T_RMPL *pk_rmpl);

ID       tk_cre_mpf(const T_CMPF *pk_cmpf);
ER       tk_del_mpf(ID mpfid);
ER       tk_get_blk_mpf(ID mpfid, VP *p_blk, SZ blksz, TMO tmout);
ER       tk_rel_blk_mpf(ID mpfid, VP blk);
ER       tk_ref_mpf(ID mpfid, T_RMPF *pk_rmpf);

/* ------------------------------------------------------------------ */
/* Message buffers                                                     */
/* ------------------------------------------------------------------ */
ID       tk_cre_mbf(const T_CMBF *pk_cmbf);
ER       tk_del_mbf(ID mbfid);
ER       tk_snd_mbf(ID mbfid, const void *msg, SZ msgsz, TMO tmout);
ER       tk_rcv_mbf(ID mbfid, void *msg, SZ *p_msgsz, TMO tmout);
ER       tk_ref_mbf(ID mbfid, T_RMBF *pk_rmbf);

/* ------------------------------------------------------------------ */
/* Time event handlers                                                 */
/* ------------------------------------------------------------------ */
ID       tk_cre_cyc(const T_CCYC *pk_ccyc);
ER       tk_del_cyc(ID cycid);
ER       tk_sta_cyc(ID cycid);
ER       tk_stp_cyc(ID cycid);
ER       tk_ref_cyc(ID cycid, T_RCYC *pk_rcyc);

ID       tk_cre_alm(const T_CALM *pk_calm);
ER       tk_del_alm(ID almid);
ER       tk_sta_alm(ID almid, RELTIM almtim);
ER       tk_stp_alm(ID almid);
ER       tk_ref_alm(ID almid, T_RALM *pk_ralm);

/* ------------------------------------------------------------------ */
/* Interrupt / BSP hooks (called by the board support port)            */
/* ------------------------------------------------------------------ */
void     tron_tick_hook(uint32_t elapsed_ms);
void     tron_task_entry_begin(void *task);
void     tron_task_entry_end(void *task);
void     tron_isr_enter(void);
void     tron_isr_exit(void);

#ifdef __cplusplus
}
#endif

#endif /* TRON_H */
