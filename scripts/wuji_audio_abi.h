/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Y700 Wuji (TB324ZC / SM8850) CoreAudio HAL <-> Kernel Service ABI.
 * Binary-compatible with UniXNU-sheng / UniXNU-27 ShengAudio.driver contract
 * (IOKit class "ShengAudio", control page + 16-bit interleaved playback/capture rings).
 */
#ifndef WUJI_AUDIO_ABI_H
#define WUJI_AUDIO_ABI_H

#include <stdint.h>

#define SHENG_AUDIO_CLASS         "ShengAudio"
#define SHENG_AUDIO_MAGIC         0x53484155u /* 'SHAU' */
#define SHENG_AUDIO_VERSION       1u
#define SHENG_AUDIO_RATE          48000u
#define SHENG_AUDIO_OUT_CHANNELS  2u
#define SHENG_AUDIO_IN_CHANNELS   1u
#define SHENG_AUDIO_PERIOD_FRAMES 480u        /* 10 ms @ 48 kHz */
#define SHENG_AUDIO_RING_FRAMES   65536u      /* 1.37 s shared PCM ring */

enum {
	ShengAudioMemoryControl = 0,
	ShengAudioMemoryOutput  = 1,
	ShengAudioMemoryInput   = 2,
};

enum {
	ShengAudioStartOutput  = 0,
	ShengAudioStopOutput   = 1,
	ShengAudioStartInput   = 2,
	ShengAudioStopInput    = 3,
	/* Scalar input: address of CoreAudio's 24 MHz host clock double in caller;
	 * kernel updates the shared cache page once to the board's true timer Hz (19.2 MHz). */
	ShengAudioSetHostClock = 4,
};

enum {
	ShengAudioOutputRunning = 1u << 0,
	ShengAudioInputRunning  = 1u << 1,
	ShengAudioOutputReady   = 1u << 2,
	ShengAudioInputReady    = 1u << 3,
};

typedef struct {
	uint32_t          magic, version;
	uint32_t          rate, out_channels, in_channels, period_frames, ring_frames, lead_frames;
	volatile uint32_t state;
	uint32_t          reserved0;
	uint64_t          ticks_per_frame_q32; /* host ticks per frame, 32.32 fixed point */
	volatile uint64_t out_anchor_host, in_anchor_host;
	volatile uint64_t out_frames, in_frames;
	volatile uint32_t out_late, in_late;
	volatile uint32_t out_seq, in_seq;
	volatile uint64_t out_written;
	volatile uint64_t in_written;
	volatile uint64_t out_written_host;
	volatile uint32_t out_holes;
} ShengAudioControl;

#define SHENG_AUDIO_DIAG_OFFSET 2048u
#define SHENG_AUDIO_DIAG_SLOTS  32u
typedef struct {
	volatile uint32_t count, loads;
	volatile uint32_t selector[SHENG_AUDIO_DIAG_SLOTS], where[SHENG_AUDIO_DIAG_SLOTS];
	volatile uint32_t volume_milli, volume_sets;
	volatile uint32_t mix_peak;
	volatile uint32_t in_misses;
	volatile int32_t  ahead_min, ahead_max, behind_min, behind_max;
	volatile uint32_t io_frames, writes;
	volatile uint32_t overlaps, overlap_max;
	volatile uint32_t frames_total, gaps, gap_frames;
	volatile uint32_t interval[6];
	volatile uint64_t last_end, last_host;
	volatile int32_t  skew_min, skew_max;
	volatile int32_t  io_pri, io_base, io_policy, io_tc, io_pri_min;
	volatile uint32_t io_period, io_computation, io_constraint;
	volatile uint32_t host_clock;
	volatile int32_t  host_clock_result;
} ShengAudioDiag;

#define SHENG_AUDIO_TRACE_OFFSET 2560u
#define SHENG_AUDIO_TRACE_SLOTS  128u
typedef struct {
	volatile uint32_t count;
	volatile uint32_t entry[SHENG_AUDIO_TRACE_SLOTS][2];
} ShengAudioTrace;

#endif /* WUJI_AUDIO_ABI_H */
