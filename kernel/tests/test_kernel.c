/* Host self-test for the Hontoh µITRON kernel. */
#include "tron/tron.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int failures;
#define CHECK(cond) do { if (!(cond)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

static ID g_flg, g_sem, g_mbx, g_mtx, g_pool;
static T_MSG g_m1, g_m2, g_m3;
static volatile int g_high_pri_seen;
static ID g_high_tsk, g_worker_tsk;
static volatile int g_cyc_count, g_alm_count, g_sleeper_done;

static void cyc_handler(VP_INT exinf) { (void)exinf; g_cyc_count++; }
static void alm_handler(VP_INT exinf) { (void)exinf; g_alm_count++; }

static void high_task(VP_INT exinf) {
	(void)exinf;
	tk_set_flg(g_flg, 1);
	tk_sig_sem(g_sem, 1);
	T_RTSK r;
	tk_ref_tsk(TPRI_SELF, &r);
	g_high_pri_seen = r.tskpri;
	tk_slp_tsk(1000);
}

static void low_task(VP_INT exinf) {
	(void)exinf;
	ER er = tk_loc_mtx(g_mtx, TMO_FEVR);
	CHECK(er == E_OK);
	tk_set_flg(g_flg, 4);
	tk_sleep_us(40000);
	T_RTSK r;
	tk_ref_tsk(TPRI_SELF, &r);
	CHECK(r.tskpri == 10); /* inherited from main (pri 10) waiting on the mutex */
	tk_unl_mtx(g_mtx);
	tk_set_flg(g_flg, 8);
}

static void sleeper_task(VP_INT exinf) {
	(void)exinf;
	ER er = tk_slp_tsk(500);
	CHECK(er == E_OK);
	g_sleeper_done = 1;
}

static void dying_task(VP_INT exinf) {
	(void)exinf;
	/* set flag 32 to show the kernel ran this task; then exit via tk_exd_tsk */
	tk_set_flg(g_flg, 32);
	tk_exd_tsk();
	CHECK(0);
}

int main(void) {
	CHECK(tron_kernel_init() == E_OK);
	CHECK(tron_kernel_ready());
	CHECK(tk_get_tid() == 1);
	printf("kernel: %s\n", tron_kernel_version());

	/* --- time --- */
	SYSTIM t0 = 0, t1 = 0;
	CHECK(tk_get_tim(&t0) == E_OK);
	CHECK(tk_dly_tsk(10) == E_OK);
	CHECK(tk_get_tim(&t1) == E_OK);
	CHECK(t1 >= t0);

	/* --- semaphore --- */
	T_CSEM csem = {.isemcnt = 0, .maxsem = 2};
	g_sem = tk_cre_sem(&csem);
	CHECK(g_sem > 0);
	CHECK(tk_pol_sem(g_sem) == E_TMOUT);
	CHECK(tk_wai_sem(g_sem, 1, 10) == E_TMOUT);
	CHECK(tk_sig_sem(g_sem, 2) == E_OK);
	CHECK(tk_sig_sem(g_sem, 1) == E_QOVR);
	CHECK(tk_wai_sem(g_sem, 2, 0) == E_OK);
	CHECK(tk_pol_sem(g_sem) == E_TMOUT);

	/* --- event flags + tasks --- */
	T_CFLG cflg = {.iflgptn = 0};
	g_flg = tk_cre_flg(&cflg);
	CHECK(g_flg > 0);
	T_CTSK tsk = {.task = high_task, .itskpri = 5, .stksz = 128 * 1024, .name = "high"};
	ID high = tk_cre_tsk(&tsk);
	CHECK(high > 0);
	g_high_tsk = high;
	CHECK(tk_sta_tsk(high, 0) == E_OK);
	UINT ptn = 0;
	CHECK(tk_wai_flg(g_flg, 1, TWF_ANDW | TWF_CLR, &ptn, 1000) == E_OK);
	CHECK(ptn & 1);
	CHECK(tk_wai_sem(g_sem, 1, 100) == E_OK);
	CHECK(g_high_pri_seen == 5);
	CHECK(tk_wup_tsk(high) == E_OK);
	tk_dly_tsk(20);
	T_RTSK r;
	CHECK(tk_ref_tsk(high, &r) == E_OK);
	CHECK(r.tskstat == TTS_DMT);

	/* --- mailbox priority order --- */
	T_CMBX cmbx = {0};
	g_mbx = tk_cre_mbx(&cmbx);
	CHECK(g_mbx > 0);
	g_m1.msgpri = 1; g_m2.msgpri = 2; g_m3.msgpri = 3;
	CHECK(tk_snd_mbx(g_mbx, &g_m1) == E_OK);
	CHECK(tk_snd_mbx(g_mbx, &g_m2) == E_OK);
	CHECK(tk_snd_mbx(g_mbx, &g_m3) == E_OK);
	T_MSG *out = NULL;
	CHECK(tk_rcv_mbx(g_mbx, &out, 0) == E_OK && out == &g_m3);
	CHECK(tk_rcv_mbx(g_mbx, &out, 0) == E_OK && out == &g_m2);
	CHECK(tk_rcv_mbx(g_mbx, &out, 0) == E_OK && out == &g_m1);
	CHECK(tk_rcv_mbx(g_mbx, &out, 5) == E_TMOUT && out == NULL);

	/* --- mutex recursion + priority inheritance --- */
	T_CMTX cmtx = {.mtxatr = 0};
	g_mtx = tk_cre_mtx(&cmtx);
	CHECK(g_mtx > 0);
	CHECK(tk_loc_mtx(g_mtx, 0) == E_OK);
	CHECK(tk_loc_mtx(g_mtx, 0) == E_OK);
	CHECK(tk_unl_mtx(g_mtx) == E_OK);
	CHECK(tk_unl_mtx(g_mtx) == E_OK);
	CHECK(tk_unl_mtx(g_mtx) == E_OBJ);

	T_CTSK lt = {.task = low_task, .itskpri = 20, .stksz = 128 * 1024, .name = "low"};
	g_worker_tsk = tk_cre_tsk(&lt);
	CHECK(g_worker_tsk > 0);
	CHECK(tk_sta_tsk(g_worker_tsk, 0) == E_OK);
	CHECK(tk_wai_flg(g_flg, 4, TWF_ANDW | TWF_BITCLR, &ptn, 1000) == E_OK);
	CHECK(tk_loc_mtx(g_mtx, 1000) == E_OK); /* main waits -> boosts low to 10 */
	CHECK(tk_wai_flg(g_flg, 8, TWF_ANDW | TWF_BITCLR, &ptn, 1000) == E_OK);
	CHECK(tk_unl_mtx(g_mtx) == E_OK);
	tk_dly_tsk(20);

	/* --- fixed memory pool --- */
	static uint8_t poolmem[64 * 4];
	T_CMPL cmpl = {.blksz = 64, .blkcnt = 4, .mpl = poolmem};
	g_pool = tk_cre_mpl(&cmpl);
	CHECK(g_pool > 0);
	void *b[4];
	for (int i = 0; i < 4; i++) CHECK(tk_get_blk(g_pool, &b[i], 0) == E_OK);
	void *extra = (void*)1;
	CHECK(tk_get_blk(g_pool, &extra, 10) == E_TMOUT && extra == NULL);
	for (int i = 0; i < 4; i++) CHECK(tk_rel_blk(g_pool, b[i]) == E_OK);
	T_RMPL rmpl;
	CHECK(tk_ref_mpl(g_pool, &rmpl) == E_OK && rmpl.blkcnt == 4);

	/* --- message buffer --- */
	static uint8_t mbfbuf[128];
	T_CMBF cmbf = {.bufsz = sizeof(mbfbuf), .maxsz = 32, .buf = mbfbuf};
	ID mbfid = tk_cre_mbf(&cmbf);
	CHECK(mbfid > 0);
	CHECK(tk_snd_mbf(mbfid, "hello", 5, 0) == E_OK);
	uint8_t rbuf[32]; SZ rsz = 0;
	CHECK(tk_rcv_mbf(mbfid, rbuf, &rsz, 0) == E_OK && rsz == 5 && memcmp(rbuf, "hello", 5) == 0);
	CHECK(tk_rcv_mbf(mbfid, rbuf, &rsz, 5) == E_TMOUT);

	/* --- cyclic / alarm --- */
	T_CCYC ccyc = {.cychdr = cyc_handler, .cyctim = 5};
	ID cyc = tk_cre_cyc(&ccyc);
	CHECK(cyc > 0);
	CHECK(tk_sta_cyc(cyc) == E_OK);
	T_CALM calm = {.almhdr = alm_handler};
	ID alm = tk_cre_alm(&calm);
	CHECK(alm > 0);
	CHECK(tk_sta_alm(alm, 10) == E_OK);
	tk_dly_tsk(40);
	CHECK(g_cyc_count >= 3);
	CHECK(g_alm_count == 1);
	CHECK(tk_stp_cyc(cyc) == E_OK);
	CHECK(tk_del_cyc(cyc) == E_OK);
	CHECK(tk_del_alm(alm) == E_OK);

	/* --- slp / wup --- */
	T_CTSK st = {.task = sleeper_task, .itskpri = 8, .stksz = 128 * 1024, .name = "slp"};
	ID slp = tk_cre_tsk(&st);
	CHECK(slp > 0 && tk_sta_tsk(slp, 0) == E_OK);
	tk_dly_tsk(20);
	CHECK(tk_wup_tsk(slp) == E_OK);
	tk_dly_tsk(30);
	CHECK(g_sleeper_done == 1);

	/* --- task exit --- */
	T_CTSK dt = {.task = dying_task, .itskpri = 8, .stksz = 128 * 1024, .name = "die"};
	ID die = tk_cre_tsk(&dt);
	CHECK(die > 0 && tk_sta_tsk(die, 0) == E_OK);
	CHECK(tk_wai_flg(g_flg, 32, TWF_ANDW | TWF_BITCLR, &ptn, 500) == E_OK);
	tk_dly_tsk(20);
	CHECK(tk_del_tsk(die) == E_OK);

	printf(failures ? "kernel tests: %d FAILURE(S)\n" : "kernel tests: all passed\n", failures);
	return failures ? 1 : 0;
}
