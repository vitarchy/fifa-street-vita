/* bridge.inc -- what xboxrecomp 0.19 expects from its pushbuffer executor and the
 * Vita port's executor does not provide. Included at the end of nv2a_pb_exec.c
 */

volatile uint32_t g_gpu_phase;
volatile uint64_t g_pb_busy_us;
uint32_t g_pb_words_idx, g_pb_words_const, g_pb_words_prog, g_pb_words_other, g_pb_cmds;
uint32_t g_pb_pf_dist;

extern uint32_t xbox_VblankCount(void);

void nv2a_pb_set_semaphore_target(uint32_t guest_va) {
	s_sem_va = guest_va;
}

uint32_t nv2a_pb_exec_flip_count(void) {
	return *(volatile uint32_t *)&s_gpu.flips;
}

// Flips complete at once; the game paces itself on the vblank count
int nv2a_pb_exec_flip_pacing(void) {
	return 0;
}

int nv2a_pb_exec_flip_poll(void) {
	return 0;
}

void nv2a_pb_exec_walk_begin(void) {
}

// The fast paths are optional: 0 sends every word through nv2a_pb_exec_method
int nv2a_pb_exec_constant_word(uint32_t method, uint32_t param) {
	return 0;
}

int nv2a_pb_exec_run(uint32_t method, const uint32_t *p, uint32_t n) {
	return 0;
}

int xbox_pace_new(void) {
	return 0;
}

int xbox_display_alive(void) {
	return 1;
}

uint32_t xbox_display_vcount(void) {
	return xbox_VblankCount();
}

int xbox_cs_try_fail_count(void) {
	return 0;
}

void thread_prof_dump_now(void) {
}
