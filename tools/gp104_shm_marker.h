/* SPDX-License-Identifier: MIT */
#ifndef GP104_SHM_MARKER_H
#define GP104_SHM_MARKER_H

#include <stdint.h>

#define GP104_MARKER_SHM_PATH  "/dev/shm/gp104-marker"
#define GP104_MARKER_MAGIC     0x4750313034524e47ULL /* "GP104RNG" */
#define GP104_MARKER_RING_SIZE 64U

enum gp104_marker_kind {
	GP104_MARK_NONE        = 0,
	GP104_MARK_PHASE_START = 1,
	GP104_MARK_FRAME_SUB   = 2,
	GP104_MARK_FRAME_DONE  = 3,
	GP104_MARK_PHASE_END   = 4,
};

struct gp104_marker_entry {
	uint64_t mono_raw_ns;   /* CLOCK_MONOTONIC_RAW timestamp */
	uint32_t phase_id;
	uint32_t frame_idx;
	uint32_t event_kind;
	uint32_t last_frame_us; /* wall/GPU duration of completed frame in us */
	char     label[24];
};

struct gp104_shm_ring {
	uint64_t                  magic;
	uint64_t                  write_seq; /* monotonically increasing count */
	struct gp104_marker_entry entries[GP104_MARKER_RING_SIZE];
};

#endif /* GP104_SHM_MARKER_H */
