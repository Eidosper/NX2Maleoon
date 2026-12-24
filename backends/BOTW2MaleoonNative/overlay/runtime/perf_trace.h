// Lightweight CPU/GPU/present timeline summary for performance work (LARECOMP_PERF_TRACE=1).
// One [perf] line per second; independent of LARECOMP_VK_PROF's detailed per-category counters.
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    PERF_CPU_TRANSLATE = 0,  // render thread: command translation + submission (vk_execute_now)
    PERF_CPU_PRESENT = 1,    // render thread: present half (vk_present_now, including frame generation)
    PERF_CPU_FG = 2          // frame generation work inside vk_fg_frame/present
};

void perf_trace_init(void);
int perf_trace_on(void);
int perf_trace_level(void);

uint64_t perf_trace_now_ns(void);
uint64_t perf_trace_thread_cpu_ns(void);

// Game thread's handoff timestamp (the `asked` value passed to vk_present_now).
void perf_trace_note_handoff(uint64_t asked_ns);
// Game thread pacing values (vk_pace_frame).
void perf_trace_note_game_pace(uint64_t period_ns, uint64_t busy_ns, uint64_t blocked_ns);
// Thread CPU / wall accounting for translate / present / frame-generation paths.
void perf_trace_note_cpu(int kind, uint64_t wall_ns, uint64_t cpu_ns);

// A submission's GPU start/end (ns, already converted with timestampPeriod), resolved after completion.
void perf_trace_gpu_submit(int64_t gpu_start_ns, int64_t gpu_end_ns, int presentation, uint64_t seq,
                           uint64_t host_submit_ns, uint64_t frame_id, int64_t offset_ns, int calibrated);
void perf_trace_note_present(int game, int generated);
void perf_trace_note_present_time(uint64_t actual_present_ns);

void perf_trace_fg(int generated, int skipped, uint64_t cpu_ns);
void perf_trace_set_fg_gate(const char *why);

// For frame generation's gate: last 1 s GPU active/frame period, and EMA game period in ms (-1 unknown).
double perf_trace_gpu_duty(void);
double perf_trace_game_period_ms(void);

void perf_trace_tick(uint64_t frame);
void perf_trace_frame_log(uint64_t frame, uint64_t asked_ns);

#ifdef __cplusplus
}
#endif