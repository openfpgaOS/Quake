/* Optional GPU transport diagnostics. Included only by the GPU-owner TU.
 * The normal build compiles out all state, hooks, timers and UI calls. */
#ifndef OF_GPU_PROFILE_Q2_H
#define OF_GPU_PROFILE_Q2_H
#ifndef OFQ2_GPU_PROFILE
#define OFQ2_GPU_PROFILE 0
#endif
#if OFQ2_GPU_PROFILE
#include <stdint.h>
#include <string.h>
#include "of_timer.h"

static int ofq2_profile_active, ofq2_profile_visible, ofq2_profile_valid;
static uint32_t ofq2_profile_started[3], ofq2_profile_wait[3];
static uint32_t ofq2_profile_copy_start, ofq2_profile_copy_us;
static uint32_t ofq2_profile_words, ofq2_profile_batches, ofq2_profile_modes;
static uint32_t ofq2_profile_window, ofq2_profile_frames;
static unsigned ofq2_profile_warmup;
static char ofq2_profile_lines[6][40];

static void ofq2_profile_counters_clear(void)
{
    memset(ofq2_profile_wait, 0, sizeof(ofq2_profile_wait));
    ofq2_profile_copy_us = ofq2_profile_words = ofq2_profile_batches = 0;
    ofq2_profile_modes = 0;
    ofq2_profile_frames = 0;
}
static void ofq2_profile_reset(void)
{
    ofq2_profile_counters_clear();
    ofq2_profile_active = 0;
    ofq2_profile_visible = 0;
    ofq2_profile_valid = 0;
    ofq2_profile_warmup = 2;
}
static inline void ofq2_profile_wait_begin(unsigned kind, int first)
{
    if (first && ofq2_profile_active)
        ofq2_profile_started[kind] = of_time_us();
}
static inline void ofq2_profile_wait_end(unsigned kind, int waited)
{
    if (waited && ofq2_profile_active)
        ofq2_profile_wait[kind] += of_time_us() - ofq2_profile_started[kind];
}
static inline void ofq2_profile_submit_begin(void)
{
    if (ofq2_profile_active) ofq2_profile_copy_start = of_time_us();
}
static inline void ofq2_profile_submit_end(unsigned cpu_ring, uint32_t words)
{
    if (!ofq2_profile_active) return;
    ofq2_profile_copy_us += of_time_us() - ofq2_profile_copy_start;
    ofq2_profile_words += words;
    ofq2_profile_batches++;
    ofq2_profile_modes |= 1u << cpu_ring;
}
#define OF_GPU_WAIT_PROFILE_BEGIN(kind, first) ofq2_profile_wait_begin(kind, first)
#define OF_GPU_WAIT_PROFILE_END(kind, waited) ofq2_profile_wait_end(kind, waited)
#define OF_GPU_WAIT_PROFILE_RESET() ofq2_profile_reset()
#define OF_GPU_SUBMIT_PROFILE_BEGIN(cpu_ring) ofq2_profile_submit_begin()
#define OF_GPU_SUBMIT_PROFILE_END(cpu_ring, words) ofq2_profile_submit_end(cpu_ring, words)
#endif
#endif
