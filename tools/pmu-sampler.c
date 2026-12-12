// SPDX-License-Identifier: MIT
/*
 * Fast read-only GP104 R580 PMU Queue-0/1, MSGQ, idle-counter, and clock sampler.
 *
 * Works identically under both `nvidia.ko` (580.178.04) and `nouveau.ko`
 * (`os_ver = 0x02498436`) on Pascal GPUs (default BDF `0000:01:00.0`).
 *
 * Safety design:
 *  1. At startup (while idle, unless `--bar0-only` is set), resolves the PMU
 *     SuperSurface physical backing once via `NV_PPWR` DMEM `0xffd0`,
 *     `FBIF_TRANSCFG`, and `CURCTX` (`VER1`/`VER2` Falcon page tables).
 *  2. If the SuperSurface lives in system RAM (via `/proc/kcore`), BAR0 is
 *     immediately downgraded to a strictly read-only (`O_RDONLY` / `PROT_READ`)
 *     mapping before sampling begins—zero runtime MMIO writes are possible.
 *  3. If the SuperSurface lives in VRAM (`PHYS_VID`), BAR0 reads remain 100%
 *     read-only on normal ticks and PRAMIN (`0x001700`) is positioned only on
 *     actual Queue/MSGQ head transitions (or never with `--bar0-only`).
 *  4. Never resets `NV_PPWR_PMU_IDLE_COUNT` or modifies any PMU/clock state.
 *
 * Build:
 *   gcc -O2 -Wall -Wextra -std=gnu11 -o tools/pmu-sampler tools/pmu-sampler.c
 */

#define _GNU_SOURCE
#include <dirent.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <inttypes.h>
#include <limits.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "gp104_shm_marker.h"

#define BAR0_MAP_SIZE          0x01000000UL
#define PMU_BASE               0x0010a000U
#define EXPECTED_OS_VER        0x02498436U
#define CRYSTAL_KHZ            27000U

/* SuperSurface regions we resolve at init */
#define SS_Q0_OFF              0x000200U
#define SS_Q0_SIZE             0x008000U /* 16 * 0x800 */
#define SS_Q1_OFF              0x008200U
#define SS_Q1_SIZE             0x008000U /* 16 * 0x800 */
#define SS_MSGQ_OFF            0x010200U
#define SS_MSGQ_SIZE           0x000400U /* 16 * 0x40 */
#define SS_SEQ_DEFAULT_OFF     0x206f60U /* GP104 R580 default; auto-scanned on other SKUs */
#define SS_MAX_PAGES           4096U     /* Up to 16 MiB SuperSurface */

#define MAX_KCORE_SEGS         64
#define MAX_PT_CACHE           64
#define MAX_EVENTS             262144
#define MAX_MCLK_RUNGS         16
#define MAX_SEQ_DWORDS         512
#define MAX_SEQ_CAPTURES       256

static volatile sig_atomic_t g_stop = 0;

static void on_sigint(int sig)
{
	(void)sig;
	g_stop = 1;
}

static uint64_t mono_raw_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

struct kcore_seg {
	uint64_t paddr;
	uint64_t filesz;
	uint64_t foff;
};

struct phys_page {
	bool     valid;
	bool     is_vram;
	uint64_t pa_4k;
};

struct pt_cache_ent {
	bool     used;
	bool     is_vram;
	uint64_t pa_4k;
	uint8_t  data[4096];
};

struct hw_ctx {
	char              bdf[64];
	char              driver[64];
	char              pci_id[32];
	char              subsys_id[32];
	int               bar0_fd;
	volatile uint8_t *bar0;
	bool              bar0_writable;
	bool              bar0_only;

	int               kcore_fd;
	int               num_kcore_segs;
	struct kcore_seg  kcore_segs[MAX_KCORE_SEGS];
	int               devmem_fd;

	struct pt_cache_ent pt_cache[MAX_PT_CACHE];

	/* Active GPC/FBPA mask, chip ID & crystal */
	uint32_t          boot0;
	uint32_t          chip_id;
	uint32_t          gpc_mask;
	uint32_t          fbpa_mask;
	uint32_t          mdiv_gpc;
	uint32_t          mdiv_sys;
	uint32_t          mdiv_xbar;
	int               active_head;
	uint32_t          head_vblanks;
	uint32_t          head_vtotal;

	/* Resolved PMU SuperSurface metadata */
	bool              shmem_ok;
	bool              shmem_any_vram;
	char              shmem_mode_str[32];
	uint64_t          shmem_va;
	uint32_t          shmem_dma_idx;
	uint32_t          shmem_size;
	uint32_t          os_ver;
	uint32_t          seq_ss_off;
	bool              seq_ss_autodetected;

	/* Cached 4K page translations across the entire SuperSurface */
	struct phys_page *ss_pages;
	uint32_t          ss_num_pages;

	/* Initial PMU idle config */
	uint32_t          init_idle_mask[8];
	uint32_t          init_idle_mask1[8];
	uint32_t          init_idle_ctrl[8];
	uint32_t          init_idle_thresh[4];
	uint32_t          init_idle_intr;
};

enum ev_type {
	EV_STATE     = 1, /* Hardware clock/volt change or periodic heartbeat */
	EV_RPC_SUB   = 2, /* Queue-0/1 command submitted (or already completed on first sight) */
	EV_RPC_DONE  = 3, /* Queue-0/1 command completion writeback observed */
	EV_MSGQ      = 4, /* PMU -> Host FBQ_MSGQ message/event */
	EV_MARKER    = 5, /* Shared-memory workload marker */
	EV_IDLE_CFG  = 6, /* Dynamic change to PMU_IDLE_MASK/CTRL */
};

struct sample_hw {
	uint32_t gpc_khz;
	uint32_t gpc_cap_khz;
	uint8_t  gpc_mode; /* 3=SW_OVR, 1=VR_LUT */
	uint8_t  adc_code;
	uint16_t pad0;
	uint32_t sys_khz;
	uint32_t xbar_khz;
	uint32_t mclk_khz;
	uint32_t mclk_mux;
	uint32_t nvvdd_uv;
	uint32_t idle_cnt[8];
	uint16_t vline;
	uint8_t  in_vblank;
	uint8_t  rg_underflow;
};

struct trace_event {
	uint64_t         t_ns;
	enum ev_type     type;
	uint8_t          is_heartbeat;
	uint8_t          queue_id;
	uint8_t          slot_idx;
	uint8_t          seq_id;
	struct sample_hw hw;
	union {
		struct {
			uint64_t dt_ns;
			uint32_t idle_delta[8];
			uint8_t  idle_wrapped[8];
		} st;
		struct {
			uint8_t  unit;
			uint8_t  func;
			uint8_t  flags;
			uint8_t  b_exec;
			uint8_t  flcn_status;
			uint8_t  seq_has_vblank_wait;
			uint16_t seq_script_bytes;
			uint32_t exec_ns;
			uint32_t dwords[52]; /* pkt[0..51]: covers CLK_VF_CHANGE_INJECT + rails */
		} rpc;
		struct {
			uint32_t w[16];
		} msg;
		struct {
			uint32_t phase_id;
			uint32_t frame_idx;
			uint32_t event_kind;
			uint32_t last_frame_us;
			char     label[24];
		} mark;
		struct {
			uint8_t  slot;
			uint32_t mask;
			uint32_t ctrl;
		} icfg;
	} u;
};

struct pending_rpc {
	bool     waiting;
	uint64_t sub_ns;
	uint8_t  seq_id;
	uint8_t  unit;
	uint8_t  func;
	int      seq_cap_idx;
};

struct reg_desc {
	uint32_t    addr;
	const char *name;
};

/* Key read-only MPLL, FBHUB, LTCG, GPIO(FBVDDQ), and broadcast FBPA registers */
static const struct reg_desc SEQ_SNAP_REGS[] = {
	{ 0x00d638U, "PMGR_GPIO_10_FBVDDQ" },
	{ 0x100778U, "FBHUB_0x100778" },
	{ 0x17e298U, "LTCG_0x17E298" },
	{ 0x132000U, "DRAMPLL_CFG" },
	{ 0x132004U, "DRAMPLL_COEF" },
	{ 0x132008U, "DRAMPLL_CFG2" },
	{ 0x132014U, "DRAMPLL_SSD1" },
	{ 0x132020U, "REFMPLL_CFG" },
	{ 0x132024U, "REFMPLL_COEF" },
	{ 0x132028U, "REFMPLL_CFG2" },
	{ 0x13202cU, "REFMPLL_CFG3" },
	{ 0x132030U, "REFMPLL_SSD0" },
	{ 0x132034U, "REFMPLL_SSD1" },
	{ 0x137320U, "MCLK_DIV" },
	{ 0x137390U, "MCLK_PLL_LOCK" },
	{ 0x1373ecU, "MCLK_SWITCH_EC" },
	{ 0x1373f0U, "MCLK_SWITCH_F0" },
	{ 0x1373f4U, "MCLK_SWITCH_F4" },
	{ 0x9a0000U, "FBPA_0x9A0000" },
	{ 0x9a0200U, "FBPA_0x9A0200" },
	{ 0x9a0210U, "FBPA_0x9A0210" },
	{ 0x9a0248U, "FBPA_0x9A0248" },
	{ 0x9a024cU, "FBPA_0x9A024C" },
	{ 0x9a0280U, "FBPA_0x9A0280" },
	{ 0x9a0288U, "FBPA_0x9A0288" },
	{ 0x9a0290U, "FBPA_0x9A0290" },
	{ 0x9a0294U, "FBPA_0x9A0294" },
	{ 0x9a0298U, "FBPA_0x9A0298" },
	{ 0x9a029cU, "FBPA_0x9A029C" },
	{ 0x9a02a0U, "FBPA_0x9A02A0" },
	{ 0x9a02a4U, "FBPA_0x9A02A4" },
	{ 0x9a02a8U, "FBPA_0x9A02A8" },
	{ 0x9a02acU, "FBPA_0x9A02AC" },
	{ 0x9a02b0U, "FBPA_0x9A02B0" },
	{ 0x9a02b4U, "FBPA_0x9A02B4" },
	{ 0x9a02b8U, "FBPA_0x9A02B8" },
	{ 0x9a02bcU, "FBPA_0x9A02BC" },
	{ 0x9a02c0U, "FBPA_0x9A02C0" },
	{ 0x9a02c4U, "FBPA_0x9A02C4" },
	{ 0x9a02c8U, "FBPA_0x9A02C8" },
	{ 0x9a02ccU, "FBPA_0x9A02CC" },
	{ 0x9a02d0U, "FBPA_0x9A02D0" },
	{ 0x9a02d4U, "FBPA_0x9A02D4" },
	{ 0x9a02d8U, "FBPA_0x9A02D8" },
	{ 0x9a02dcU, "FBPA_0x9A02DC" },
	{ 0x9a02e0U, "FBPA_0x9A02E0" },
	{ 0x9a02e4U, "FBPA_0x9A02E4" },
	{ 0x9a02e8U, "FBPA_0x9A02E8" },
	{ 0x9a02ecU, "FBPA_0x9A02EC" },
	{ 0x9a02f0U, "FBPA_0x9A02F0" },
	{ 0x9a0300U, "FBPA_0x9A0300_MR0" },
	{ 0x9a0330U, "FBPA_0x9A0330_MR1" },
	{ 0x9a0338U, "FBPA_0x9A0338_MR3" },
	{ 0x9a0340U, "FBPA_0x9A0340_MR5" },
	{ 0x9a0348U, "FBPA_0x9A0348_MR7" },
	{ 0x9a0354U, "FBPA_0x9A0354_MR8" },
	{ 0x9a0390U, "FBPA_0x9A0390" },
	{ 0x9a0394U, "FBPA_0x9A0394" },
	{ 0x9a0508U, "FBPA_0x9A0508" },
	{ 0x9a0584U, "FBPA_0x9A0584" },
	{ 0x9a0590U, "FBPA_0x9A0590" },
	{ 0x9a0610U, "FBPA_0x9A0610" },
	{ 0x9a0614U, "FBPA_0x9A0614" },
	{ 0x9a065cU, "FBPA_0x9A065C" },
	{ 0x9a0670U, "FBPA_0x9A0670" },
	{ 0x9a067cU, "FBPA_0x9A067C" },
	{ 0x9a0684U, "FBPA_0x9A0684" },
	{ 0x9a0688U, "FBPA_0x9A0688" },
	{ 0x9a0694U, "FBPA_0x9A0694" },
	{ 0x9a0698U, "FBPA_0x9A0698" },
	{ 0x9a069cU, "FBPA_0x9A069C" },
	{ 0x9a06a0U, "FBPA_0x9A06A0" },
	{ 0x9a06a4U, "FBPA_0x9A06A4" },
	{ 0x9a06a8U, "FBPA_0x9A06A8" },
	{ 0x9a06acU, "FBPA_0x9A06AC" },
	{ 0x9a0708U, "FBPA_0x9A0708" },
	{ 0x9a070cU, "FBPA_0x9A070C" },
	{ 0x9a0800U, "FBPA_0x9A0800" },
	{ 0x9a0808U, "FBPA_0x9A0808" },
	{ 0x9a08d0U, "FBPA_0x9A08D0" },
	{ 0x9a08e0U, "FBPA_0x9A08E0" },
	{ 0x9a0910U, "FBPA_0x9A0910" },
	{ 0x9a0914U, "FBPA_0x9A0914" },
	{ 0x9a0978U, "FBPA_0x9A0978" },
	{ 0x9a0b14U, "FBPA_0x9A0B14" },
	{ 0x9a0b18U, "FBPA_0x9A0B18" },
	{ 0x9a0d34U, "FBPA_0x9A0D34" },
	{ 0x9a0d40U, "FBPA_0x9A0D40" },
	{ 0x9a0d70U, "FBPA_0x9A0D70" },
	{ 0x9a0d74U, "FBPA_0x9A0D74" },
	{ 0x9a0d78U, "FBPA_0x9A0D78" },
	{ 0x9a0d7cU, "FBPA_0x9A0D7C" },
	{ 0x9a0d80U, "FBPA_0x9A0D80" },
	{ 0x9a0d84U, "FBPA_0x9A0D84" },
	{ 0x9a0d88U, "FBPA_0x9A0D88" },
	{ 0x9a0d8cU, "FBPA_0x9A0D8C" },
	{ 0x9a0d90U, "FBPA_0x9A0D90" },
	{ 0x9a0d94U, "FBPA_0x9A0D94" },
	{ 0x9a0d98U, "FBPA_0x9A0D98" },
	{ 0x9a0d9cU, "FBPA_0x9A0D9C" },
	{ 0x9a0da0U, "FBPA_0x9A0DA0" },
	{ 0x9a0da4U, "FBPA_0x9A0DA4" },
	{ 0x9a0da8U, "FBPA_0x9A0DA8" },
	{ 0x9a0dacU, "FBPA_0x9A0DAC" },
	{ 0x9a1f30U, "FBPA_0x9A1F30" },
	{ 0x9a1f34U, "FBPA_0x9A1F34" },
	{ 0x9a1f38U, "FBPA_0x9A1F38" },
};

#define NUM_SEQ_SNAP_REGS (sizeof(SEQ_SNAP_REGS) / sizeof(SEQ_SNAP_REGS[0]))

struct seq_capture {
	uint64_t         t_sub_ns;
	uint64_t         t_done_ns;
	uint8_t          queue_id;
	uint8_t          slot_idx;
	uint8_t          seq_id;
	uint8_t          flcn_status;
	uint32_t         exec_ns;
	uint32_t         seq_ss_off;
	uint32_t         script_bytes;
	uint32_t         script_nw;
	uint32_t         rpc_dwords[16];
	uint32_t         script[MAX_SEQ_DWORDS];
	struct sample_hw pre_hw;
	struct sample_hw post_hw;
	bool             have_pre_regs;
	bool             have_post_regs;
	uint32_t         pre_regs[NUM_SEQ_SNAP_REGS];
	uint32_t         post_regs[NUM_SEQ_SNAP_REGS];
	uint32_t         post_fbpa_train[16];
};

static inline uint32_t rd32(const struct hw_ctx *hw, uint32_t off)
{
	return *(const volatile uint32_t *)(hw->bar0 + off);
}

static inline void wr32(struct hw_ctx *hw, uint32_t off, uint32_t val)
{
	*(volatile uint32_t *)(hw->bar0 + off) = val;
}

static void read_sysfs_str(const char *path, char *out, size_t out_sz)
{
	int fd = open(path, O_RDONLY);
	ssize_t n;

	out[0] = '\0';
	if (fd < 0)
		return;
	n = read(fd, out, out_sz - 1);
	close(fd);
	if (n <= 0)
		return;
	out[n] = '\0';
	while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r' || out[n - 1] == ' '))
		out[--n] = '\0';
}

static void init_kcore(struct hw_ctx *hw)
{
	Elf64_Ehdr ehdr;
	int fd;

	hw->kcore_fd = -1;
	hw->devmem_fd = -1;
	hw->num_kcore_segs = 0;

	fd = open("/proc/kcore", O_RDONLY);
	if (fd < 0)
		return;
	if (pread(fd, &ehdr, sizeof(ehdr), 0) != (ssize_t)sizeof(ehdr) ||
	    memcmp(ehdr.e_ident, ELFMAG, SELFMAG) != 0 ||
	    ehdr.e_ident[EI_CLASS] != ELFCLASS64 ||
	    ehdr.e_phentsize != sizeof(Elf64_Phdr) ||
	    ehdr.e_phnum == 0 || ehdr.e_phnum > 4096) {
		close(fd);
		return;
	}

	for (uint16_t i = 0; i < ehdr.e_phnum && hw->num_kcore_segs < MAX_KCORE_SEGS; i++) {
		Elf64_Phdr ph;
		off_t off = (off_t)(ehdr.e_phoff + (uint64_t)i * sizeof(ph));

		if (pread(fd, &ph, sizeof(ph), off) != (ssize_t)sizeof(ph))
			break;
		if (ph.p_type == PT_LOAD && ph.p_paddr != UINT64_MAX && ph.p_filesz > 0) {
			hw->kcore_segs[hw->num_kcore_segs++] = (struct kcore_seg){
				.paddr = ph.p_paddr,
				.filesz = ph.p_filesz,
				.foff = ph.p_offset,
			};
		}
	}
	if (hw->num_kcore_segs > 0)
		hw->kcore_fd = fd;
	else
		close(fd);
}

static bool read_sysram_pa(struct hw_ctx *hw, uint64_t pa, void *buf, size_t len)
{
	if (hw->kcore_fd >= 0) {
		for (int i = 0; i < hw->num_kcore_segs; i++) {
			const struct kcore_seg *s = &hw->kcore_segs[i];

			if (pa >= s->paddr && pa + len <= s->paddr + s->filesz) {
				off_t foff = (off_t)(s->foff + (pa - s->paddr));

				return pread(hw->kcore_fd, buf, len, foff) == (ssize_t)len;
			}
		}
	}
	if (hw->devmem_fd < 0)
		hw->devmem_fd = open("/dev/mem", O_RDONLY | O_SYNC);
	if (hw->devmem_fd >= 0)
		return pread(hw->devmem_fd, buf, len, (off_t)pa) == (ssize_t)len;
	return false;
}

static bool read_vram_pramin(struct hw_ctx *hw, uint64_t pa, void *buf, size_t len)
{
	uint8_t *dst = buf;
	uint32_t old_win, cur_win = UINT32_MAX;
	uint64_t pos = pa;
	size_t rem = len;

	if (!hw->bar0_writable)
		return false;

	old_win = rd32(hw, 0x001700);
	while (rem > 0) {
		uint64_t win_base = pos & ~0xffffULL;
		uint32_t win_val = (uint32_t)(win_base >> 16);
		size_t in_win = (size_t)(pos - win_base);
		size_t chunk = 0x100000U - in_win;

		if (chunk > rem)
			chunk = rem;
		if (win_val != cur_win) {
			wr32(hw, 0x001700, win_val);
			(void)rd32(hw, 0x001700);
			cur_win = win_val;
		}
		for (size_t off = 0; off < chunk; off += 4) {
			uint32_t v = rd32(hw, 0x700000U + (uint32_t)(in_win + off));
			size_t copy = (chunk - off < 4) ? (chunk - off) : 4;

			memcpy(dst + off, &v, copy);
		}
		dst += chunk;
		pos += chunk;
		rem -= chunk;
	}
	wr32(hw, 0x001700, old_win);
	(void)rd32(hw, 0x001700);
	return true;
}

static bool read_aper(struct hw_ctx *hw, bool is_vram, uint64_t pa, void *buf, size_t len)
{
	if (is_vram)
		return read_vram_pramin(hw, pa, buf, len);
	return read_sysram_pa(hw, pa, buf, len);
}

static const uint8_t *read_pt_cached(struct hw_ctx *hw, bool is_vram, uint64_t pa_4k)
{
	int free_slot = 0;

	for (int i = 0; i < MAX_PT_CACHE; i++) {
		if (hw->pt_cache[i].used &&
		    hw->pt_cache[i].is_vram == is_vram &&
		    hw->pt_cache[i].pa_4k == pa_4k)
			return hw->pt_cache[i].data;
		if (!hw->pt_cache[i].used)
			free_slot = i;
	}
	if (!read_aper(hw, is_vram, pa_4k, hw->pt_cache[free_slot].data, 4096))
		return NULL;
	hw->pt_cache[free_slot].used = true;
	hw->pt_cache[free_slot].is_vram = is_vram;
	hw->pt_cache[free_slot].pa_4k = pa_4k;
	return hw->pt_cache[free_slot].data;
}

static bool translate_falcon_va_4k(struct hw_ctx *hw, uint64_t pdb_desc,
				   uint64_t va_4k, struct phys_page *out)
{
	bool ver2 = (pdb_desc & (1ULL << 10)) != 0;
	bool big_64k = (pdb_desc & (1ULL << 11)) != 0;
	bool pd_vram = (pdb_desc & 0x3ULL) == 0;
	uint64_t pd_pa = pdb_desc & 0x000ffffffffff000ULL;

	if (ver2) {
		const int shifts[3] = { 47, 38, 29 };

		for (int s = 0; s < 3; s++) {
			int shift = shifts[s];
			uint64_t mask = (shift == 47) ? 0x3ULL : 0x1ffULL;
			uint64_t idx = (va_4k >> shift) & mask;
			const uint8_t *pt = read_pt_cached(hw, pd_vram, pd_pa);
			uint64_t pde;
			uint64_t aper;

			if (!pt)
				return false;
			memcpy(&pde, pt + idx * 8, 8);
			aper = (pde >> 1) & 0x3ULL;
			if (aper == 0)
				return false;
			pd_vram = (aper == 1);
			pd_pa = ((pde >> 8) & 0x00000fffffffffffULL) << 12;
		}

		uint64_t idx0 = (va_4k >> 21) & 0xffULL;
		const uint8_t *pt0 = read_pt_cached(hw, pd_vram, pd_pa);
		uint64_t lo, hi;

		if (!pt0)
			return false;
		memcpy(&lo, pt0 + idx0 * 16, 8);
		memcpy(&hi, pt0 + idx0 * 16 + 8, 8);

		if (lo & 1ULL) { /* 2 MiB huge page */
			uint64_t aper = (lo >> 1) & 0x3ULL;

			out->valid = true;
			out->is_vram = (aper == 0);
			out->pa_4k = (((lo >> 8) & 0x00000fffffffffffULL) << 12) |
				     (va_4k & 0x1ff000ULL);
			return true;
		}

		uint64_t lpt_aper = (lo >> 1) & 0x3ULL;
		if (lpt_aper != 0 && big_64k) {
			uint64_t lpt_pa = ((lo >> 8) & 0x00000fffffffffffULL) << 12;
			uint64_t lidx = (va_4k >> 16) & 0x1fULL;
			const uint8_t *lpt = read_pt_cached(hw, lpt_aper == 1, lpt_pa);
			uint64_t lpte;

			if (lpt) {
				memcpy(&lpte, lpt + lidx * 8, 8);
				if (lpte & 1ULL) {
					uint64_t aper = (lpte >> 1) & 0x3ULL;

					out->valid = true;
					out->is_vram = (aper == 0);
					out->pa_4k = (((lpte >> 8) & 0x00000fffffffffffULL) << 12) |
						     (va_4k & 0xf000ULL);
					return true;
				}
			}
		}

		uint64_t spt_aper = (hi >> 1) & 0x3ULL;
		if (spt_aper == 0)
			return false;
		uint64_t spt_pa = ((hi >> 8) & 0x00000fffffffffffULL) << 12;
		uint64_t sidx = (va_4k >> 12) & 0x1ffULL;
		const uint8_t *spt = read_pt_cached(hw, spt_aper == 1, spt_pa);
		uint64_t spte;

		if (!spt)
			return false;
		memcpy(&spte, spt + sidx * 8, 8);
		if (!(spte & 1ULL))
			return false;
		out->valid = true;
		out->is_vram = (((spte >> 1) & 0x3ULL) == 0);
		out->pa_4k = ((spte >> 8) & 0x00000fffffffffffULL) << 12;
		return true;
	}

	/* VER1 2-level page table */
	uint32_t big_shift = big_64k ? 16 : 17;
	uint32_t pde_shift = big_64k ? 26 : 27;
	uint64_t pde_idx = va_4k >> pde_shift;
	const uint8_t *pgd = read_pt_cached(hw, pd_vram, pd_pa + ((pde_idx * 8) & ~0xfffULL));
	uint64_t pde;

	if (!pgd)
		return false;
	memcpy(&pde, pgd + ((pde_idx * 8) & 0xfffULL), 8);

	uint64_t big_aper = pde & 0x3ULL;
	if (big_aper != 0) {
		uint64_t lpt_pa = ((pde >> 4) & 0x0fffffffULL) << 12;
		uint64_t lidx = (va_4k >> big_shift) & ((1ULL << (pde_shift - big_shift)) - 1ULL);
		const uint8_t *lpt = read_pt_cached(hw, big_aper == 1,
						    lpt_pa + ((lidx * 8) & ~0xfffULL));
		uint64_t lpte;

		if (lpt) {
			memcpy(&lpte, lpt + ((lidx * 8) & 0xfffULL), 8);
			if (lpte & 1ULL) {
				uint64_t pgsz = 1ULL << big_shift;

				out->valid = true;
				out->is_vram = (((lpte >> 33) & 0x3ULL) == 0);
				out->pa_4k = (((lpte >> 4) & 0x0fffffffULL) << 12) |
					     (va_4k & (pgsz - 1ULL) & ~0xfffULL);
				return true;
			}
		}
	}

	uint64_t sml_aper = (pde >> 32) & 0x3ULL;
	if (sml_aper == 0)
		return false;
	uint64_t spt_pa = ((pde >> 36) & 0x0fffffffULL) << 12;
	uint64_t sidx = (va_4k >> 12) & ((1ULL << (pde_shift - 12)) - 1ULL);
	const uint8_t *spt = read_pt_cached(hw, sml_aper == 1, spt_pa + ((sidx * 8) & ~0xfffULL));
	uint64_t spte;

	if (!spt)
		return false;
	memcpy(&spte, spt + ((sidx * 8) & 0xfffULL), 8);
	if (!(spte & 1ULL))
		return false;
	out->valid = true;
	out->is_vram = (((spte >> 33) & 0x3ULL) == 0);
	out->pa_4k = ((spte >> 4) & 0x0fffffffULL) << 12;
	return true;
}

static bool read_ss_bytes(struct hw_ctx *hw, uint32_t ss_off, void *dst, size_t len)
{
	uint8_t *out = dst;
	size_t pos = 0;

	if (!hw->shmem_ok || !hw->ss_pages)
		return false;

	while (pos < len) {
		uint32_t cur = ss_off + (uint32_t)pos;
		uint32_t pg_idx = cur >> 12;
		uint32_t pg_off = cur & 0xfffU;
		size_t chunk = 4096U - pg_off;
		const struct phys_page *pp;

		if (chunk > len - pos)
			chunk = len - pos;

		if (pg_idx >= hw->ss_num_pages)
			return false;
		pp = &hw->ss_pages[pg_idx];
		if (!pp->valid)
			return false;
		if (!read_aper(hw, pp->is_vram, pp->pa_4k + pg_off, out + pos, chunk))
			return false;
		pos += chunk;
	}
	return true;
}

/* Clock decoders matching nouveau/nvkm/subdev/clk/gp104.c */
static uint32_t clk_read_pll(const struct hw_ctx *hw, uint32_t pll);

static uint32_t clk_read_vco(const struct hw_ctx *hw, uint32_t dsrc)
{
	uint32_t ssrc = rd32(hw, dsrc);

	if (!(ssrc & 0x00000100U))
		return clk_read_pll(hw, 0x00e800U);
	return clk_read_pll(hw, 0x00e820U);
}

static uint32_t clk_read_div(const struct hw_ctx *hw, int doff, uint32_t dsrc, uint32_t dctl)
{
	uint32_t ssrc = rd32(hw, dsrc + (uint32_t)(doff * 4));
	uint32_t sctl = rd32(hw, dctl + (uint32_t)(doff * 4));

	switch (ssrc & 0x3U) {
	case 0:
		if ((ssrc & 0x00030000U) != 0x00030000U)
			return CRYSTAL_KHZ;
		return 108000U;
	case 2:
		return 100000U;
	case 3:
		if (sctl & 0x80000000U) {
			uint32_t sclk = clk_read_vco(hw, dsrc + (uint32_t)(doff * 4));
			uint32_t sdiv = (sctl & 0x3fU) + 2U;

			return (sclk * 2U) / sdiv;
		}
		return clk_read_vco(hw, dsrc + (uint32_t)(doff * 4));
	default:
		return 0;
	}
}

static uint32_t clk_read_pll(const struct hw_ctx *hw, uint32_t pll)
{
	uint32_t ctrl = rd32(hw, pll + 0x00U);
	uint32_t coef = rd32(hw, pll + 0x04U);
	uint32_t P = (coef >> 16) & 0x3fU;
	uint32_t N = (coef >> 8) & 0xffU;
	uint32_t M = coef & 0xffU;
	uint32_t sclk = 0;
	uint16_t fN = 0xf000U;

	if (!(ctrl & 1U) || M == 0)
		return 0;

	switch (pll) {
	case 0x00e800U:
	case 0x00e820U:
		sclk = CRYSTAL_KHZ;
		P = 1;
		break;
	case 0x132000U:
		sclk = clk_read_pll(hw, 0x132020U);
		P = (coef & 0x10000000U) ? 2U : 1U;
		break;
	case 0x132020U:
		sclk = clk_read_div(hw, 0, 0x137320U, 0x137330U);
		fN = (uint16_t)(rd32(hw, pll + 0x10U) >> 16);
		break;
	default:
		return 0;
	}

	if (P == 0)
		P = 1;
	uint64_t num = (uint64_t)sclk * N + (((uint64_t)(uint16_t)(fN + 4096U) * sclk) >> 13);

	return (uint32_t)(num / ((uint64_t)M * P));
}

static uint32_t read_nafll_khz(const struct hw_ctx *hw, uint32_t base, uint32_t mdiv)
{
	uint32_t ovrd = rd32(hw, base + 0x58U);
	uint32_t ndiv;

	if ((ovrd & 0x30000000U) == 0x30000000U) {
		ndiv = (ovrd >> 4) & 0x1ffU;
	} else {
		ndiv = (rd32(hw, base + 0x50U) >> 8) & 0x1ffU;
		if (!ndiv && (ovrd & 0x30000000U) == 0x10000000U)
			ndiv = (ovrd >> 4) & 0x1ffU;
	}
	return (ndiv * 405000U) / (mdiv * 2U);
}

static void sample_hardware(const struct hw_ctx *hw, struct sample_hw *s)
{
	uint32_t ovrd = rd32(hw, 0x1e0258U);
	uint32_t cap_ndiv = (ovrd >> 4) & 0x1ffU;
	uint32_t ndiv = 0;

	s->gpc_mode = (uint8_t)((ovrd >> 28) & 0x3U);
	s->gpc_cap_khz = (cap_ndiv * 405000U) / (hw->mdiv_gpc * 2U);

	if (s->gpc_mode == 3) {
		ndiv = cap_ndiv;
	} else {
		for (int g = 0; g < 6; g++) {
			if (!(hw->gpc_mask & (1U << g)))
				continue;
			uint32_t d = (rd32(hw, 0x1e0250U + (uint32_t)g * 0x400U) >> 8) & 0x1ffU;

			if (d > ndiv)
				ndiv = d;
		}
		if (!ndiv && s->gpc_mode == 1)
			ndiv = cap_ndiv;
	}
	s->gpc_khz = (ndiv * 405000U) / (hw->mdiv_gpc * 2U);
	s->adc_code = (uint8_t)((rd32(hw, 0x1e0294U) >> 2) & 0x7fU);
	s->sys_khz = read_nafll_khz(hw, 0x136e00U, hw->mdiv_sys);
	s->xbar_khz = read_nafll_khz(hw, 0x136400U, hw->mdiv_xbar);

	s->mclk_mux = rd32(hw, 0x1373f4U) & 0xfU;
	if (s->mclk_mux == 1)
		s->mclk_khz = clk_read_pll(hw, 0x132020U);
	else if (s->mclk_mux == 2)
		s->mclk_khz = clk_read_pll(hw, 0x132000U);
	else
		s->mclk_khz = 0;

	uint32_t vid0 = rd32(hw, 0x020340U) & 0xfffU;
	uint32_t vid1 = rd32(hw, 0x020344U) & 0xfffU;
	if (vid0 == 0xa0U)
		s->nvvdd_uv = 300000U + 6250U * vid1;
	else if (vid0 > 0)
		s->nvvdd_uv = 300000U + (uint32_t)(((uint64_t)vid1 * 1000000ULL) / vid0);
	else
		s->nvvdd_uv = 0;

	for (int i = 0; i < 8; i++)
		s->idle_cnt[i] = rd32(hw, PMU_BASE + 0x508U + (uint32_t)i * 0x10U) & 0x7fffffffU;

	if (hw->active_head >= 0) {
		uint32_t h = (uint32_t)hw->active_head;
		uint32_t rg_st = rd32(hw, 0x61630cU + h * 0x800U);
		uint32_t dpca = rd32(hw, 0x616340U + h * 0x800U);
		uint32_t uflw = rd32(hw, 0x616308U + h * 0x800U);

		s->in_vblank = (rg_st & 0x00200000U) ? 1 : 0;
		s->vline = (uint16_t)(dpca & 0xffffU);
		s->rg_underflow = (uflw & 0x10U) ? 1 : 0;
	} else {
		s->in_vblank = 0;
		s->vline = 0;
		s->rg_underflow = 0;
	}
}

static bool reopen_bar0_readonly(struct hw_ctx *hw)
{
	char res_path[128];
	int fd;
	void *map;

	snprintf(res_path, sizeof(res_path), "/sys/bus/pci/devices/%s/resource0", hw->bdf);
	fd = open(res_path, O_RDONLY | O_SYNC);
	if (fd < 0)
		return false;
	map = mmap(NULL, BAR0_MAP_SIZE, PROT_READ, MAP_SHARED, fd, 0);
	close(fd);
	if (map == MAP_FAILED)
		return false;
	munmap((void *)hw->bar0, BAR0_MAP_SIZE);
	hw->bar0 = map;
	hw->bar0_writable = false;
	return true;
}

static bool init_sampler(struct hw_ctx *hw, const char *bdf, bool bar0_only)
{
	char path[256], link_buf[256];
	ssize_t llen;
	int fd;

	memset(hw, 0, sizeof(*hw));
	snprintf(hw->bdf, sizeof(hw->bdf), "%s", bdf);
	hw->bar0_only = bar0_only;
	hw->active_head = -1;

	snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s/driver", bdf);
	llen = readlink(path, link_buf, sizeof(link_buf) - 1);
	if (llen > 0) {
		link_buf[llen] = '\0';
		const char *slash = strrchr(link_buf, '/');
		snprintf(hw->driver, sizeof(hw->driver), "%.63s", slash ? slash + 1 : link_buf);
	} else {
		snprintf(hw->driver, sizeof(hw->driver), "unbound");
	}

	char vstr[32], dstr[32], svstr[32], sdstr[32];
	snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s/vendor", bdf);
	read_sysfs_str(path, vstr, sizeof(vstr));
	snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s/device", bdf);
	read_sysfs_str(path, dstr, sizeof(dstr));
	snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s/subsystem_vendor", bdf);
	read_sysfs_str(path, svstr, sizeof(svstr));
	snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s/subsystem_device", bdf);
	read_sysfs_str(path, sdstr, sizeof(sdstr));
	snprintf(hw->pci_id, sizeof(hw->pci_id), "%.12s:%.12s",
		 vstr[0] ? vstr + 2 : "?", dstr[0] ? dstr + 2 : "?");
	snprintf(hw->subsys_id, sizeof(hw->subsys_id), "%.12s:%.12s",
		 svstr[0] ? svstr + 2 : "?", sdstr[0] ? sdstr + 2 : "?");

	snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s/resource0", bdf);
	fd = open(path, (bar0_only ? O_RDONLY : O_RDWR) | O_SYNC);
	if (fd < 0) {
		perror("open resource0 (need root)");
		return false;
	}
	hw->bar0_writable = !bar0_only;
	hw->bar0 = mmap(NULL, BAR0_MAP_SIZE,
			PROT_READ | (bar0_only ? 0 : PROT_WRITE), MAP_SHARED, fd, 0);
	close(fd);
	if (hw->bar0 == MAP_FAILED) {
		perror("mmap resource0");
		return false;
	}

	uint32_t boot0 = rd32(hw, 0x000000U);
	if (boot0 == 0xffffffffU || boot0 == 0U) {
		fprintf(stderr,
			"BAR0 PMC_BOOT_0=0x%08x on %s (GPU appears runtime-suspended in D3; wake it first)\n",
			boot0, bdf);
		munmap((void *)hw->bar0, BAR0_MAP_SIZE);
		return false;
	}
	hw->boot0 = boot0;
	hw->chip_id = (boot0 >> 20) & 0x1ffU;

	init_kcore(hw);

	uint32_t num_gpcs = rd32(hw, 0x022430U) & 0x1fU;
	if (num_gpcs < 1 || num_gpcs > 6)
		num_gpcs = 4;
	hw->gpc_mask = ((1U << num_gpcs) - 1U) & ~rd32(hw, 0x021c1cU);
	if (!hw->gpc_mask)
		hw->gpc_mask = 1U;
	uint32_t num_fbpas = rd32(hw, 0x02243cU) & 0x1fU;
	if (num_fbpas < 1 || num_fbpas > 16)
		num_fbpas = 4;
	hw->fbpa_mask = ((1U << num_fbpas) - 1U) & ~rd32(hw, 0x021c14U);
	hw->mdiv_gpc = (rd32(hw, 0x1e0204U) & 0xffU) ?: 16U;
	hw->mdiv_sys = (rd32(hw, 0x136e04U) & 0xffU) ?: 16U;
	hw->mdiv_xbar = (rd32(hw, 0x136404U) & 0xffU) ?: 16U;

	/* Detect primary awake display head */
	uint32_t best_hz = 0;
	for (int h = 0; h < 4; h++) {
		uint32_t rg = rd32(hw, 0x61630cU + (uint32_t)h * 0x800U);

		if ((rg & 0x0000c008U) == 0x00008000U) {
			uint32_t hz = rd32(hw, 0x640450U + (uint32_t)h * 0x300U);

			if (hw->active_head < 0 || hz > best_hz) {
				hw->active_head = h;
				best_hz = hz;
				hw->head_vtotal = rd32(hw, 0x640414U + (uint32_t)h * 0x300U) & 0xffffU;
				hw->head_vblanks = rd32(hw, 0x640420U + (uint32_t)h * 0x300U) & 0xffffU;
			}
		}
	}

	for (int i = 0; i < 8; i++) {
		hw->init_idle_mask[i] = rd32(hw, PMU_BASE + 0x504U + (uint32_t)i * 0x10U);
		hw->init_idle_mask1[i] = rd32(hw, PMU_BASE + 0xa34U + (uint32_t)i * 0x08U);
		hw->init_idle_ctrl[i] = rd32(hw, PMU_BASE + 0x50cU + (uint32_t)i * 0x10U);
	}
	for (int i = 0; i < 4; i++)
		hw->init_idle_thresh[i] = rd32(hw, PMU_BASE + 0x8a0U + (uint32_t)i * 4U);
	hw->init_idle_intr = rd32(hw, PMU_BASE + 0x9e8U);

	hw->os_ver = rd32(hw, PMU_BASE + 0x080U);
	if (bar0_only || hw->os_ver == 0U || hw->os_ver == 0xffffffffU) {
		snprintf(hw->shmem_mode_str, sizeof(hw->shmem_mode_str),
			 bar0_only ? "BAR0_ONLY" : "PMU_INACTIVE");
		return true;
	}

	/* One-time DMEM 0xffd0 probe via Falcon DMEM port 3 (+0x1d8/+0x1dc) */
	uint32_t saved_c3 = rd32(hw, PMU_BASE + 0x1d8U);
	uint32_t args[12];

	wr32(hw, PMU_BASE + 0x1d8U, (1U << 25) | 0xffd0U);
	for (int i = 0; i < 12; i++)
		args[i] = rd32(hw, PMU_BASE + 0x1dcU);
	wr32(hw, PMU_BASE + 0x1d8U, saved_c3 & 0xffffU);

	hw->shmem_va = (uint64_t)args[7] | ((uint64_t)args[8] << 32);
	hw->shmem_dma_idx = (args[9] >> 29) & 0x7U;
	hw->shmem_size = args[9] & 0x1fffffffU;
	if (hw->shmem_va == 0) {
		snprintf(hw->shmem_mode_str, sizeof(hw->shmem_mode_str), "SHMEM_INVALID");
		reopen_bar0_readonly(hw);
		return true;
	}
	/* Nouveau (and some RM builds) leave args[9][28:0] == 0; default to 2.5 MiB */
	if (hw->shmem_size == 0)
		hw->shmem_size = 0x280000U;
	else if (hw->shmem_size < 0x20000U || hw->shmem_size > (SS_MAX_PAGES << 12)) {
		snprintf(hw->shmem_mode_str, sizeof(hw->shmem_mode_str), "SHMEM_INVALID");
		reopen_bar0_readonly(hw);
		return true;
	}

	uint32_t tcfg = rd32(hw, PMU_BASE + 0xe00U + 4U * hw->shmem_dma_idx);
	uint32_t mode = tcfg & 0x7U;
	uint32_t curctx = rd32(hw, PMU_BASE + 0x480U);
	uint64_t pdb_desc = 0;

	if (mode == 0) {
		if (!(curctx & 0x40000000U)) {
			snprintf(hw->shmem_mode_str, sizeof(hw->shmem_mode_str), "VIRT_NO_CTX");
			reopen_bar0_readonly(hw);
			return true;
		}
		uint64_t inst_pa = ((uint64_t)(curctx & 0x0fffffffU)) << 12;
		bool inst_vram = ((curctx >> 28) & 0x3U) == 0;

		if (!read_aper(hw, inst_vram, inst_pa + 0x200U, &pdb_desc, 8)) {
			snprintf(hw->shmem_mode_str, sizeof(hw->shmem_mode_str), "VIRT_INST_ERR");
			reopen_bar0_readonly(hw);
			return true;
		}
	}

	hw->ss_num_pages = (hw->shmem_size + 0xfffU) >> 12;
	if (hw->ss_num_pages > SS_MAX_PAGES)
		hw->ss_num_pages = SS_MAX_PAGES;
	hw->ss_pages = calloc(hw->ss_num_pages, sizeof(*hw->ss_pages));
	if (!hw->ss_pages) {
		snprintf(hw->shmem_mode_str, sizeof(hw->shmem_mode_str), "OOM");
		reopen_bar0_readonly(hw);
		return true;
	}

	bool low_ok = true;
	bool any_vram = false;

	for (uint32_t p = 0; p < hw->ss_num_pages; p++) {
		uint64_t off = (uint64_t)p << 12;

		if (mode == 4) {
			hw->ss_pages[p] = (struct phys_page){ true, true, hw->shmem_va + off };
		} else if (mode == 5 || mode == 6) {
			hw->ss_pages[p] = (struct phys_page){ true, false, hw->shmem_va + off };
		} else if (mode == 0) {
			if (!translate_falcon_va_4k(hw, pdb_desc, hw->shmem_va + off, &hw->ss_pages[p]) &&
			    p < 18U)
				low_ok = false;
		} else if (p < 18U) {
			low_ok = false;
		}
		if (hw->ss_pages[p].valid && hw->ss_pages[p].is_vram)
			any_vram = true;
	}

	hw->shmem_ok = low_ok;
	hw->shmem_any_vram = any_vram;
	if (hw->os_ver == EXPECTED_OS_VER && hw->shmem_size >= SS_SEQ_DEFAULT_OFF + 0x100U)
		hw->seq_ss_off = SS_SEQ_DEFAULT_OFF;
	snprintf(hw->shmem_mode_str, sizeof(hw->shmem_mode_str), "%s/%s",
		 mode == 0 ? "FALCON_VIRT" : (mode == 4 ? "PHYS_VID" : "PHYS_SYS"),
		 any_vram ? "VRAM" : "SYSMEM_KCORE");

	/* If SuperSurface is in system RAM, lock BAR0 down to PROT_READ immediately! */
	if (!any_vram)
		reopen_bar0_readonly(hw);

	return true;
}

static const char *unit_name(uint8_t u)
{
	switch (u) {
	case 0x00: return "REWIND";
	case 0x01: return "I2C";
	case 0x02: return "SEQ";
	case 0x03: return "DISP";
	case 0x04: return "LOGGER";
	case 0x06: return "LPWR";
	case 0x07: return "INIT";
	case 0x08: return "GCX";
	case 0x0a: return "ACR";
	case 0x0c: return "SPI";
	case 0x0d: return "CLK";
	case 0x0e: return "VOLT";
	case 0x0f: return "CMDMGMT";
	case 0x11: return "LPWR_LD";
	case 0x12: return "FAN";
	case 0x13: return "PERF";
	case 0x14: return "THERM";
	case 0x18: return "PMGR";
	default:   return "UNIT";
	}
}

static const char *boardobj_class_name(uint8_t u, uint8_t cls)
{
	switch (((uint16_t)u << 8) | cls) {
	case 0x0d01: return "CLK_DOMAIN";
	case 0x0d02: return "CLK_PROG";
	case 0x0d03: return "CLK_VIN_DEV";
	case 0x0d04: return "CLK_FLL_DEV";
	case 0x0d05: return "CLK_VF_POINT";
	case 0x0d06: return "CLK_FREQ_CTRL";
	case 0x0e12: return "VOLT_RAIL";
	case 0x0e13: return "VOLT_DEVICE";
	case 0x0e14: return "VOLT_POLICY";
	case 0x1216: return "FAN_COOLER";
	case 0x1217: return "FAN_POLICY";
	case 0x1319: return "VFE_VAR";
	case 0x131a: return "VFE_EQU";
	case 0x131b: return "VPSTATE";
	case 0x131c: return "PSTATE";
	case 0x1422: return "THERM_DEV";
	case 0x1423: return "THERM_CH";
	case 0x1424: return "THERM_POLICY";
	case 0x1425: return "THERM_MON";
	case 0x1826: return "PWR_EQU";
	case 0x1827: return "PWR_DEV";
	case 0x1828: return "PWR_CH";
	case 0x1829: return "PWR_POLICY";
	case 0x182a: return "I2C_DEV";
	default:     return NULL;
	}
}

static void format_rpc_detail(const struct trace_event *ev, char *buf, size_t sz)
{
	uint8_t u = ev->u.rpc.unit;
	uint8_t f = ev->u.rpc.func;
	const uint32_t *w = ev->u.rpc.dwords;

	if (f == 0x00 && (u == 0x0d || u == 0x0e || u == 0x12 || u == 0x13 || u == 0x14 || u == 0x18)) {
		uint8_t cls = w[9] & 0xffU;
		uint8_t cmd = (w[9] >> 8) & 0xffU;
		const char *cname = boardobj_class_name(u, cls);
		const char *op = (cmd == 0) ? "SET" : (cmd == 1 ? "GET_STATUS" : "CMD");

		if (cname)
			snprintf(buf, sz, "BOARDOBJGRP_%s(%s)", op, cname);
		else
			snprintf(buf, sz, "BOARDOBJGRP_%s(%s:0x%02x)", op, unit_name(u), cls);
		return;
	}

	if (u == 0x0e && f == 0x02) {
		snprintf(buf, sz, "VOLT_SET_VOLTAGE client=%u rail=%u uv=%u min_uv=%u",
			 w[9], w[11], w[12], w[13]);
		return;
	}
	if (u == 0x0e && f == 0x04) {
		snprintf(buf, sz, "VOLT_GET_VOLTAGE uv=%u", w[9]);
		return;
	}

	if (u == 0x0d && f == 0x0b) {
		uint32_t ndom = w[9];
		size_t pos = (size_t)snprintf(buf, sz, "CLK_VF_CHANGE_INJECT ndom=%u [", ndom);

		if (ndom > 12)
			ndom = 12;
		for (uint32_t i = 0; i < ndom && pos + 24 < sz; i++) {
			uint32_t dmask = w[10 + i * 3];
			uint32_t fkhz = w[11 + i * 3];
			uint32_t reg = w[12 + i * 3];
			const char *dn = NULL;

			if (dmask == 0x1000U) { dn = "GPC"; fkhz /= 2U; }
			else if (dmask == 0x2000U) { dn = "LTC"; fkhz /= 2U; }
			else if (dmask == 0x4000U) { dn = "XBAR"; fkhz /= 2U; }
			else if (dmask == 0x8000U) { dn = "SYS"; fkhz /= 2U; }
			else if (dmask == 0x0010U) { dn = "MCLK"; }

			if (dn)
				pos += (size_t)snprintf(buf + pos, sz - pos, "%s%s=%u(r%u)",
							i ? " " : "", dn, fkhz, reg);
			else
				pos += (size_t)snprintf(buf + pos, sz - pos, "%s0x%x=%u(r%u)",
							i ? " " : "", dmask, fkhz, reg);
		}
		if (w[46] > 0 && w[48] > 0 && pos + 24 < sz)
			pos += (size_t)snprintf(buf + pos, sz - pos, "] rail_uv=%u", w[48]);
		else if (pos + 4 < sz)
			snprintf(buf + pos, sz - pos, "]");
		return;
	}

	if (u == 0x02 && f == 0x00) {
		const char *vw = "none";

		if (ev->u.rpc.seq_has_vblank_wait == 1)
			vw = "WAIT_SIGNAL(0x14)";
		else if (ev->u.rpc.seq_has_vblank_wait == 2)
			vw = "RG_POLL(0x15)";
		else if (ev->u.rpc.seq_has_vblank_wait == 3)
			vw = "BOTH(0x14+0x15)";
		snprintf(buf, sz, "SEQ_RUN bytes=%u vblank_op=%s",
			 ev->u.rpc.seq_script_bytes, vw);
		return;
	}

	if (u == 0x13 && f == 0x0a) {
		snprintf(buf, sz, "PERF_STATUS pstate_idx=%u gpc=%u xbar=%u mclk=%u sys=%u",
			 w[9], w[10] / 2U, w[13] / 2U, w[16], w[19] / 2U);
		return;
	}

	if (u == 0x0d && f == 0x0a) {
		snprintf(buf, sz, "CLK_LOAD feat=%u mask=0x%x", w[9], w[10]);
		return;
	}
	if (u == 0x13 && f == 0x02) {
		snprintf(buf, sz, "PERF_LOAD bLoad=%u", w[9]);
		return;
	}
	if (u == 0x18 && (f == 0x02 || f == 0x03)) {
		snprintf(buf, sz, "PMGR_%s", f == 0x02 ? "LOAD" : "UNLOAD");
		return;
	}
	if (u == 0x01 && f == 0x01) {
		snprintf(buf, sz, "I2C_RX_QUEUE addr=0x%02x reg=0x%02x sz=%u",
			 (w[9] >> 1) & 0x7fU, w[11] & 0xffU, (w[9] >> 16) & 0xffffU);
		return;
	}

	snprintf(buf, sz, "%s_FN_0x%02x w9=0x%x w10=0x%x w11=0x%x",
		 unit_name(u), f, w[9], w[10], w[11]);
}

static const char *chip_name_str(uint32_t chip_id)
{
	switch (chip_id) {
	case 0x130U: return "GP100";
	case 0x132U: return "GP102";
	case 0x134U: return "GP104";
	case 0x136U: return "GP106";
	case 0x137U: return "GP107";
	case 0x138U: return "GP108";
	default:     return "UNKNOWN";
	}
}

static void snapshot_seq_regs(const struct hw_ctx *hw,
			      uint32_t out_regs[NUM_SEQ_SNAP_REGS],
			      uint32_t out_train[16])
{
	for (size_t i = 0; i < NUM_SEQ_SNAP_REGS; i++)
		out_regs[i] = rd32(hw, SEQ_SNAP_REGS[i].addr);
	if (out_train) {
		for (int i = 0; i < 16; i++) {
			if (hw->fbpa_mask & (1U << i))
				out_train[i] = rd32(hw, 0x900974U + (uint32_t)i * 0x4000U);
			else
				out_train[i] = 0;
		}
	}
}

static bool validate_seq_script(const uint32_t *script, uint32_t nw)
{
	uint32_t pc = 0;
	bool saw_wr = false;
	bool saw_fb_stop = false;
	bool saw_exit = false;

	if (nw < 4 || nw > MAX_SEQ_DWORDS)
		return false;

	while (pc < nw) {
		uint32_t hdr = script[pc];
		uint32_t op = hdr & 0xffU;
		uint32_t dlen = (hdr >> 16) & 0xffU;

		if ((hdr & 0xff000000U) != 0 || op > 0x3fU || dlen < 1 || pc + dlen > nw)
			return false;
		if (op == 0x16U) { /* EXIT */
			if (dlen > 2 || nw - (pc + dlen) > 2U)
				return false;
			saw_exit = true;
			break;
		}
		if (op == 0x20U) { /* FB_STOP / START */
			if (dlen != 3 || script[pc + 1] > 1U)
				return false;
			saw_fb_stop = true;
		} else if (op == 0x21U) { /* WR_BURST */
			if ((dlen & 1U) == 0 || dlen < 3)
				return false;
			for (uint32_t k = 1; k < dlen; k += 2) {
				uint32_t reg = script[pc + k];

				if (reg >= BAR0_MAP_SIZE || (reg & 3U) != 0)
					return false;
			}
			saw_wr = true;
		}
		pc += dlen;
	}
	return saw_exit && (saw_wr || saw_fb_stop);
}

static bool locate_and_read_seq_script(struct hw_ctx *hw, uint32_t nbytes,
				       uint32_t out_script[MAX_SEQ_DWORDS],
				       uint32_t *out_nw)
{
	uint32_t nw = nbytes / 4U;

	if (nw < 2 || nw > MAX_SEQ_DWORDS)
		nw = 448;
	*out_nw = 0;

	/* Fast path: check known/cached offset first */
	if (hw->seq_ss_off != 0 &&
	    read_ss_bytes(hw, hw->seq_ss_off, out_script, nw * 4U) &&
	    validate_seq_script(out_script, nw)) {
		*out_nw = nw;
		return true;
	}

	/* Auto-discover SEQ buffer by scanning SuperSurface from tail backwards */
	if (!hw->shmem_ok || hw->shmem_size <= 0x11000U + nw * 4U)
		return false;

	uint32_t scan_lo = 0x11000U;
	uint32_t scan_len = hw->shmem_size - scan_lo;
	uint8_t *buf = malloc(scan_len);

	if (!buf)
		return false;

	/* Read SuperSurface in 4K chunks so unmapped holes don't abort the scan */
	memset(buf, 0, scan_len);
	for (uint32_t off = scan_lo; off < hw->shmem_size; off = (off + 0x1000U) & ~0xfffU) {
		uint32_t chunk = ((off + 0x1000U) & ~0xfffU) - off;

		if (off + chunk > hw->shmem_size)
			chunk = hw->shmem_size - off;
		(void)read_ss_bytes(hw, off, buf + (off - scan_lo), chunk);
	}

	uint32_t max_pos = scan_len - nw * 4U;
	bool found = false;

	for (int64_t pos = (int64_t)(max_pos & ~3U); pos >= 0; pos -= 4) {
		const uint32_t *cand = (const uint32_t *)(buf + pos);

		/* Quick pre-filter: EXIT (0x00020016) must sit near the end */
		if (cand[nw - 2] != 0x00020016U &&
		    (nw < 3 || cand[nw - 3] != 0x00020016U) &&
		    (nw < 4 || cand[nw - 4] != 0x00020016U))
			continue;
		if (validate_seq_script(cand, nw)) {
			hw->seq_ss_off = scan_lo + (uint32_t)pos;
			hw->seq_ss_autodetected = true;
			memcpy(out_script, cand, nw * 4U);
			*out_nw = nw;
			found = true;
			break;
		}
	}
	free(buf);
	if (!found && hw->seq_ss_off != 0 &&
	    read_ss_bytes(hw, hw->seq_ss_off, out_script, nw * 4U)) {
		*out_nw = nw;
		return true;
	}
	return found;
}

static uint8_t scan_seq_vblank_flags(const uint32_t *script, uint32_t nw)
{
	uint8_t flags = 0;
	uint32_t pc = 0;
	uint32_t cur_addr = 0;

	while (pc < nw) {
		uint32_t hdr = script[pc];
		uint32_t op = hdr & 0xffU;
		uint32_t dlen = (hdr >> 16) & 0xffU;

		if (dlen == 0 || pc + dlen > nw)
			break;
		if (op == 0x16U) /* EXIT */
			break;
		if (op == 0x01U && dlen >= 2) /* LOAD_ADDR */
			cur_addr = script[pc + 1];
		if (op == 0x14U) /* WAIT_SIGNAL (e.g. OK_TO_SWITCH / vblank) */
			flags |= 1U;
		if (op == 0x15U && (cur_addr & 0x00ff0000U) == 0x00610000U)
			flags |= 2U; /* POLL on PDISP 0x61xxxx */
		pc += dlen;
	}
	return flags;
}

static void dump_seq_captures(FILE *fp, const struct hw_ctx *hw, uint64_t t0_ns,
			      const struct seq_capture *caps, size_t ncaps)
{
	fprintf(fp, "# Pascal PMU SEQ / MCLK Programming Trace\n");
	fprintf(fp, "# Chip=%s (0x%03x, PMC_BOOT_0=0x%08x) BDF=%s PCI=%s Subsys=%s\n",
		chip_name_str(hw->chip_id), hw->chip_id, hw->boot0,
		hw->bdf, hw->pci_id, hw->subsys_id);
	fprintf(fp, "# Driver=%s PMU_OS=0x%08x Shmem=%s (size=0x%x) SEQ_SS_OFF=0x%06x%s\n",
		hw->driver, hw->os_ver, hw->shmem_mode_str, hw->shmem_size,
		hw->seq_ss_off, hw->seq_ss_autodetected ? " (auto-detected)" : "");
	fprintf(fp, "# GPC_MASK=0x%x FBPA_MASK=0x%x Captures=%zu\n\n",
		hw->gpc_mask, hw->fbpa_mask, ncaps);

	for (size_t idx = 0; idx < ncaps; idx++) {
		const struct seq_capture *c = &caps[idx];
		double t_ms = (double)(c->t_sub_ns - t0_ns) / 1e6;
		const struct sample_hw *post = c->have_post_regs ? &c->post_hw : &c->pre_hw;

		fprintf(fp, "========================================================================\n");
		fprintf(fp, "SEQ_RUN #%zu @ %.3f ms | Q%u[%u] seq=0x%02x | ss_off=0x%06x bytes=%u (%u dwords)\n",
			idx, t_ms, c->queue_id, c->slot_idx, c->seq_id,
			c->seq_ss_off, c->script_bytes, c->script_nw);
		fprintf(fp, "  MCLK   : %u -> %u MHz (mux %u -> %u)\n",
			(c->pre_hw.mclk_khz + 500U) / 1000U,
			(post->mclk_khz + 500U) / 1000U,
			c->pre_hw.mclk_mux, post->mclk_mux);
		fprintf(fp, "  NVVDD  : %.2f -> %.2f mV | GPC: %u -> %u MHz\n",
			(double)c->pre_hw.nvvdd_uv / 1e3, (double)post->nvvdd_uv / 1e3,
			(c->pre_hw.gpc_khz + 500U) / 1000U, (post->gpc_khz + 500U) / 1000U);
		fprintf(fp, "  PMU    : exec=%.1f us (wall=%.1f us) flcn_status=0x%02x vline=%u%s->%u%s uflw=%u->%u\n",
			(double)c->exec_ns / 1e3,
			c->t_done_ns > c->t_sub_ns ? (double)(c->t_done_ns - c->t_sub_ns) / 1e3 : 0.0,
			c->flcn_status,
			c->pre_hw.vline, c->pre_hw.in_vblank ? "(VBL)" : "",
			post->vline, post->in_vblank ? "(VBL)" : "",
			c->pre_hw.rg_underflow, post->rg_underflow);
		fprintf(fp, "  RPC[0..15]:");
		for (int i = 0; i < 16; i++)
			fprintf(fp, " %08x", c->rpc_dwords[i]);
		fprintf(fp, "\n");

		fprintf(fp, "\n--- Disassembled SEQ Bytecode (%u dwords) ---\n", c->script_nw);
		uint32_t pc = 0;
		uint32_t cur_addr = 0;
		uint32_t cur_acc = 0;

		while (pc < c->script_nw) {
			uint32_t hdr = c->script[pc];
			uint32_t op = hdr & 0xffU;
			uint32_t dlen = (hdr >> 16) & 0xffU;

			if (dlen == 0 || pc + dlen > c->script_nw) {
				fprintf(fp, "  [%3u] RAW 0x%08x (invalid dlen=%u)\n", pc, hdr, dlen);
				break;
			}
			switch (op) {
			case 0x00U:
				cur_acc = c->script[pc + 1];
				fprintf(fp, "  [%3u] LOAD_ACC       acc = 0x%08x\n", pc, cur_acc);
				break;
			case 0x01U:
				cur_addr = c->script[pc + 1];
				fprintf(fp, "  [%3u] LOAD_ADDR      addr = 0x%06x\n", pc, cur_addr);
				break;
			case 0x0bU:
				fprintf(fp, "  [%3u] READ_IMM       acc = rd32(0x%06x)\n", pc, c->script[pc + 1]);
				break;
			case 0x13U:
				fprintf(fp, "  [%3u] WAIT_NS        %u ns (%.1f us)\n",
					pc, c->script[pc + 1], (double)c->script[pc + 1] / 1e3);
				break;
			case 0x14U:
				fprintf(fp, "  [%3u] WAIT_SIGNAL   ", pc);
				for (uint32_t k = 1; k < dlen; k++)
					fprintf(fp, " arg%u=0x%08x", k - 1, c->script[pc + k]);
				fprintf(fp, "\n");
				break;
			case 0x15U:
				fprintf(fp, "  [%3u] POLL_CONTINUE  (rd32(0x%06x) & 0x%08x) == 0x%08x, timeout=%u ns\n",
					pc, cur_addr, c->script[pc + 1], cur_acc, c->script[pc + 2]);
				break;
			case 0x16U:
				fprintf(fp, "  [%3u] EXIT           arg=0x%08x\n", pc, c->script[pc + 1]);
				break;
			case 0x20U:
				fprintf(fp, "  [%3u] %s       stop=%u flags=0x%x\n",
					pc, c->script[pc + 1] ? "FB_STOP " : "FB_START",
					c->script[pc + 1], c->script[pc + 2]);
				break;
			case 0x21U: {
				uint32_t npairs = (dlen - 1U) / 2U;
				fprintf(fp, "  [%3u] WR_BURST(%u)\n", pc, npairs);
				for (uint32_t k = 0; k < npairs; k++) {
					fprintf(fp, "        wr32(0x%06x, 0x%08x)\n",
						c->script[pc + 1 + k * 2],
						c->script[pc + 2 + k * 2]);
				}
				break;
			}
			case 0x22U:
				fprintf(fp, "  [%3u] LOAD_VREG      vreg[%u] = acc\n", pc, c->script[pc + 1]);
				break;
			case 0x2eU:
				fprintf(fp, "  [%3u] WAIT_FLUSH_NS  %u ns (%.1f us)\n",
					pc, c->script[pc + 1], (double)c->script[pc + 1] / 1e3);
				break;
			case 0x34U:
				fprintf(fp, "  [%3u] VREG_TS_NS     vreg[%u] = PTIMER_ns\n", pc, c->script[pc + 1]);
				break;
			default:
				fprintf(fp, "  [%3u] OP_0x%02x(len=%u)", pc, op, dlen);
				for (uint32_t k = 1; k < dlen; k++)
					fprintf(fp, " 0x%08x", c->script[pc + k]);
				fprintf(fp, "\n");
				break;
			}
			pc += dlen;
			if (op == 0x16U)
				break;
		}

		if (c->have_post_regs) {
			if (c->have_pre_regs) {
				fprintf(fp, "\n--- BAR0 MPLL/FBPA/LTCG Register Diff (Pre -> Post) ---\n");
				size_t nchanged = 0;

				for (size_t i = 0; i < NUM_SEQ_SNAP_REGS; i++) {
					if (c->pre_regs[i] != c->post_regs[i]) {
						fprintf(fp, "  0x%06x %-22s: 0x%08x -> 0x%08x\n",
							SEQ_SNAP_REGS[i].addr, SEQ_SNAP_REGS[i].name,
							c->pre_regs[i], c->post_regs[i]);
						nchanged++;
					}
				}
				if (nchanged == 0)
					fprintf(fp, "  (no monitored MPLL/FBPA/LTCG registers changed)\n");
			} else {
				fprintf(fp, "\n--- BAR0 MPLL/FBPA/LTCG Post-SEQ Snapshot (RPC finished before pre-snap) ---\n");
				for (size_t i = 0; i < NUM_SEQ_SNAP_REGS; i++) {
					fprintf(fp, "  0x%06x %-22s: 0x%08x\n",
						SEQ_SNAP_REGS[i].addr, SEQ_SNAP_REGS[i].name,
						c->post_regs[i]);
				}
			}
			fprintf(fp, "  FBPA train status (0x90x974):");
			for (int i = 0; i < 16; i++) {
				if (hw->fbpa_mask & (1U << i))
					fprintf(fp, " FBPA%d=0x%08x", i, c->post_fbpa_train[i]);
			}
			fprintf(fp, "\n");
		}

		fprintf(fp, "\n--- Raw SEQ Dwords ---\n");
		for (uint32_t i = 0; i < c->script_nw; i++) {
			if ((i & 7U) == 0)
				fprintf(fp, "  ");
			fprintf(fp, "0x%08x%s", c->script[i],
				((i + 1U) == c->script_nw) ? "\n" : (((i & 7U) == 7U) ? ",\n" : ", "));
		}
		fprintf(fp, "\n");
	}
}

static void usage(const char *prog)
{
	fprintf(stderr,
		"Usage: sudo %s [options]\n"
		"  -b, --bdf <BDF>          PCI address (default: 0000:01:00.0)\n"
		"  -d, --duration <sec>     Capture duration in seconds, 0=until Ctrl-C (default: 15)\n"
		"  -i, --interval-us <us>   Poll interval in microseconds (default: 200)\n"
		"  -H, --heartbeat-ms <ms>  Periodic state sample interval in ms, 0=edges only (default: 10)\n"
		"  -m, --marker <path>      Shared marker file path (default: " GP104_MARKER_SHM_PATH ")\n"
		"  -o, --out <path.jsonl>   Write structured JSONL trace to file\n"
		"  -S, --dump-seq <path>    Dump disassembled SEQ_RUN bytecode & MPLL/FBPA diffs ('-' = stdout)\n"
		"  -l, --live               Print events live during capture (default: buffer & dump at exit)\n"
		"      --bar0-only          100%% O_RDONLY BAR0 mode (skip DMEM/SuperSurface payload decode)\n"
		"  -h, --help               Show this help\n",
		prog);
}

static void print_event_line(FILE *fp, uint64_t t0_ns, const struct trace_event *ev)
{
	double t_ms = (double)(ev->t_ns - t0_ns) / 1e6;
	char detail[256];

	fprintf(fp, "%9.3f ms | GPC %4u/%4u MHz (%s) | MCLK %4u MHz | %4u mV (adc %2u)",
		t_ms,
		(ev->hw.gpc_khz + 500U) / 1000U,
		(ev->hw.gpc_cap_khz + 500U) / 1000U,
		ev->hw.gpc_mode == 3 ? "OVR" : "LUT",
		(ev->hw.mclk_khz + 500U) / 1000U,
		(ev->hw.nvvdd_uv + 500U) / 1000U,
		ev->hw.adc_code);

	if (ev->hw.vline || ev->hw.in_vblank)
		fprintf(fp, " | v=%4u%s%s", ev->hw.vline,
			ev->hw.in_vblank ? "(VBL)" : "     ",
			ev->hw.rg_underflow ? "!" : " ");

	switch (ev->type) {
	case EV_STATE: {
		fprintf(fp, " | %s", ev->is_heartbeat ? "HB   " : "CLK  ");
		if (ev->u.st.dt_ns > 0) {
			/* Compute utilization if slot 7 or any ALWAYS slot advanced */
			uint32_t ref_ticks = ev->u.st.idle_delta[7];

			if (ref_ticks == 0 && !ev->u.st.idle_wrapped[7])
				ref_ticks = (uint32_t)((ev->u.st.dt_ns * 540ULL) / 1000ULL);
			if (ref_ticks > 0) {
				fprintf(fp, " idle%%=[");
				for (int s = 0; s < 8; s++) {
					if (ev->u.st.idle_wrapped[s]) {
						fprintf(fp, "%sRST", s ? "," : "");
					} else {
						uint32_t pct = (uint32_t)(((uint64_t)ev->u.st.idle_delta[s] * 100ULL) / ref_ticks);

						if (pct > 100)
							pct = 100;
						fprintf(fp, "%s%u", s ? "," : "", pct);
					}
				}
				fprintf(fp, "]");
			}
		}
		fprintf(fp, " sys=%u xbar=%u MHz\n",
			(ev->hw.sys_khz + 500U) / 1000U,
			(ev->hw.xbar_khz + 500U) / 1000U);
		break;
	}
	case EV_RPC_SUB:
		format_rpc_detail(ev, detail, sizeof(detail));
		if (ev->u.rpc.b_exec == 0x10U) {
			fprintf(fp, " | Q%u[%2u] seq=0x%02x DONE(%4.1f us, st=0x%02x) %s\n",
				ev->queue_id, ev->slot_idx, ev->seq_id,
				(double)ev->u.rpc.exec_ns / 1000.0,
				ev->u.rpc.flcn_status, detail);
		} else {
			fprintf(fp, " | Q%u[%2u] seq=0x%02x SUB  %s\n",
				ev->queue_id, ev->slot_idx, ev->seq_id, detail);
		}
		break;
	case EV_RPC_DONE:
		format_rpc_detail(ev, detail, sizeof(detail));
		fprintf(fp, " | Q%u[%2u] seq=0x%02x DONE(%4.1f us, st=0x%02x) %s\n",
			ev->queue_id, ev->slot_idx, ev->seq_id,
			(double)ev->u.rpc.exec_ns / 1000.0,
			ev->u.rpc.flcn_status, detail);
		break;
	case EV_MSGQ: {
		const uint32_t *w = ev->u.msg.w;
		uint8_t unit = w[0] & 0xffU;
		uint8_t size = (w[0] >> 8) & 0xffU;
		uint8_t seq = (w[0] >> 24) & 0xffU;
		uint8_t mid = (w[1] >> 16) & 0xffU;

		if (unit == 0x0fU && size == 0x18U && mid == 0x04U) {
			fprintf(fp, " | MSGQ[%2u] RPC_ACK cmd_seq=0x%02x\n",
				ev->slot_idx, w[5] & 0xffU);
		} else if (unit == 0x13U && size >= 0x28U && (w[5] & 0xffU) == 0) {
			fprintf(fp, " | MSGQ[%2u] PERF_DOMGRP p0=(%u, %u kHz) p1=(%u, %u kHz)\n",
				ev->slot_idx, w[6], w[7] / 2U, w[9], w[10] / 2U);
		} else {
			fprintf(fp, " | MSGQ[%2u] ASYNC unit=%s(0x%02x) sz=%u seq=0x%02x w1=0x%x w5=0x%x w6=0x%x\n",
				ev->slot_idx, unit_name(unit), unit, size, seq, w[1], w[5], w[6]);
		}
		break;
	}
	case EV_MARKER:
		fprintf(fp, " | MARK  phase=%u frame=%u kind=%u last=%u us \"%s\"\n",
			ev->u.mark.phase_id, ev->u.mark.frame_idx,
			ev->u.mark.event_kind, ev->u.mark.last_frame_us,
			ev->u.mark.label);
		break;
	case EV_IDLE_CFG:
		fprintf(fp, " | IDLE_CFG slot=%u mask=0x%08x ctrl=0x%x\n",
			ev->u.icfg.slot, ev->u.icfg.mask, ev->u.icfg.ctrl);
		break;
	}
}

static void write_jsonl_event(FILE *jf, uint64_t t0_ns, const struct trace_event *ev)
{
	char detail[256];
	const char *tname = "STATE";

	if (ev->type == EV_RPC_SUB) tname = "RPC_SUB";
	else if (ev->type == EV_RPC_DONE) tname = "RPC_DONE";
	else if (ev->type == EV_MSGQ) tname = "MSGQ";
	else if (ev->type == EV_MARKER) tname = "MARKER";
	else if (ev->type == EV_IDLE_CFG) tname = "IDLE_CFG";

	fprintf(jf,
		"{\"t_us\":%.1f,\"type\":\"%s\",\"gpc_khz\":%u,\"gpc_cap_khz\":%u,"
		"\"sys_khz\":%u,\"xbar_khz\":%u,\"mclk_khz\":%u,\"nvvdd_uv\":%u,"
		"\"adc\":%u,\"vline\":%u,\"vblank\":%u",
		(double)(ev->t_ns - t0_ns) / 1e3, tname,
		ev->hw.gpc_khz, ev->hw.gpc_cap_khz, ev->hw.sys_khz, ev->hw.xbar_khz,
		ev->hw.mclk_khz, ev->hw.nvvdd_uv, ev->hw.adc_code,
		ev->hw.vline, ev->hw.in_vblank);

	if (ev->type == EV_RPC_SUB || ev->type == EV_RPC_DONE) {
		format_rpc_detail(ev, detail, sizeof(detail));
		fprintf(jf,
			",\"q\":%u,\"slot\":%u,\"seq\":%u,\"unit\":%u,\"func\":%u,"
			"\"b_exec\":%u,\"status\":%u,\"exec_ns\":%u,\"detail\":\"%s\"",
			ev->queue_id, ev->slot_idx, ev->seq_id,
			ev->u.rpc.unit, ev->u.rpc.func, ev->u.rpc.b_exec,
			ev->u.rpc.flcn_status, ev->u.rpc.exec_ns, detail);
	} else if (ev->type == EV_MARKER) {
		fprintf(jf,
			",\"phase\":%u,\"frame\":%u,\"kind\":%u,\"last_frame_us\":%u,\"label\":\"%s\"",
			ev->u.mark.phase_id, ev->u.mark.frame_idx, ev->u.mark.event_kind,
			ev->u.mark.last_frame_us, ev->u.mark.label);
	}
	fprintf(jf, "}\n");
}

int main(int argc, char **argv)
{
	const char *bdf = "0000:01:00.0";
	const char *marker_path = GP104_MARKER_SHM_PATH;
	const char *out_path = NULL;
	const char *seq_dump_path = NULL;
	double duration_s = 15.0;
	uint32_t interval_us = 200;
	uint32_t heartbeat_ms = 10;
	bool live = false;
	bool bar0_only = false;

	static const struct option long_opts[] = {
		{ "bdf",          required_argument, NULL, 'b' },
		{ "duration",     required_argument, NULL, 'd' },
		{ "interval-us",  required_argument, NULL, 'i' },
		{ "heartbeat-ms", required_argument, NULL, 'H' },
		{ "marker",       required_argument, NULL, 'm' },
		{ "out",          required_argument, NULL, 'o' },
		{ "dump-seq",     required_argument, NULL, 'S' },
		{ "live",         no_argument,       NULL, 'l' },
		{ "bar0-only",    no_argument,       NULL, 256 },
		{ "help",         no_argument,       NULL, 'h' },
		{ NULL, 0, NULL, 0 }
	};

	int opt;
	while ((opt = getopt_long(argc, argv, "b:d:i:H:m:o:S:lh", long_opts, NULL)) != -1) {
		switch (opt) {
		case 'b': bdf = optarg; break;
		case 'd': duration_s = strtod(optarg, NULL); break;
		case 'i': interval_us = (uint32_t)strtoul(optarg, NULL, 10); break;
		case 'H': heartbeat_ms = (uint32_t)strtoul(optarg, NULL, 10); break;
		case 'm': marker_path = optarg; break;
		case 'o': out_path = optarg; break;
		case 'S': seq_dump_path = optarg; break;
		case 'l': live = true; break;
		case 256: bar0_only = true; break;
		case 'h':
		default:
			usage(argv[0]);
			return opt == 'h' ? 0 : 1;
		}
	}

	if (interval_us < 20)
		interval_us = 20;

	struct hw_ctx hw;
	if (!init_sampler(&hw, bdf, bar0_only))
		return 1;

	struct trace_event *events = calloc(MAX_EVENTS, sizeof(*events));
	if (!events) {
		perror("calloc events");
		free(hw.ss_pages);
		return 1;
	}

	struct seq_capture *seq_caps = NULL;
	size_t nseq_caps = 0;

	if (seq_dump_path) {
		seq_caps = calloc(MAX_SEQ_CAPTURES, sizeof(*seq_caps));
		if (!seq_caps) {
			perror("calloc seq_caps");
			free(events);
			free(hw.ss_pages);
			return 1;
		}
	}

	signal(SIGINT, on_sigint);
	signal(SIGTERM, on_sigint);

	printf("# Pascal PMU Queue-0/1, SEQ & Clock Sampler\n");
	printf("# Chip=%s (0x%03x) BDF=%s PCI=%s Subsys=%s Driver=%s PMU_OS=0x%08x Shmem=%s (0x%x) BAR0_RO=%s\n",
	       chip_name_str(hw.chip_id), hw.chip_id, hw.bdf, hw.pci_id, hw.subsys_id, hw.driver,
	       hw.os_ver, hw.shmem_mode_str, hw.shmem_size,
	       hw.bar0_writable ? "no(VRAM_PRAMIN_ON_EDGE)" : "YES(100%_PROT_READ)");
	if (hw.active_head >= 0) {
		printf("# ActiveHead=%d vblanks=%u vtotal=%u\n",
		       hw.active_head, hw.head_vblanks, hw.head_vtotal);
	} else {
		printf("# ActiveHead=none (headless)\n");
	}
	printf("# PMU Idle Slots (0x10a504..):\n");
	for (int i = 0; i < 8; i++) {
		if (hw.init_idle_ctrl[i] || hw.init_idle_mask[i] || hw.init_idle_mask1[i]) {
			printf("#   slot[%d]: ctrl=0x%x mask0=0x%08x mask1=0x%08x\n",
			       i, hw.init_idle_ctrl[i], hw.init_idle_mask[i], hw.init_idle_mask1[i]);
		}
	}
	printf("#   idle_intr_en=0x%x thresh=[0x%x, 0x%x, 0x%x, 0x%x]\n",
	       hw.init_idle_intr, hw.init_idle_thresh[0], hw.init_idle_thresh[1],
	       hw.init_idle_thresh[2], hw.init_idle_thresh[3]);
	fflush(stdout);

	/* Optional shared-memory workload marker ring */
	int shm_fd = -1;
	const volatile struct gp104_shm_ring *shm_ring = NULL;
	uint64_t last_mark_seq = 0;

	/* Initial queue heads & hardware baseline */
	uint32_t last_q_head[2] = {
		rd32(&hw, PMU_BASE + 0x4a0U) & 0xfU,
		rd32(&hw, PMU_BASE + 0x4a4U) & 0xfU,
	};
	uint32_t last_msgq_head = rd32(&hw, PMU_BASE + 0x4c8U) & 0xfU;
	uint32_t cur_idle_mask[8], cur_idle_ctrl[8];
	memcpy(cur_idle_mask, hw.init_idle_mask, sizeof(cur_idle_mask));
	memcpy(cur_idle_ctrl, hw.init_idle_ctrl, sizeof(cur_idle_ctrl));

	struct pending_rpc pending[2][16];
	memset(pending, 0, sizeof(pending));

	struct sample_hw prev_hw, hb_hw;
	sample_hardware(&hw, &prev_hw);
	hb_hw = prev_hw;

	uint64_t t0_ns = mono_raw_ns();
	uint64_t end_ns = (duration_s > 0.0) ?
			  (t0_ns + (uint64_t)(duration_s * 1e9)) : UINT64_MAX;
	uint64_t hb_interval_ns = (uint64_t)heartbeat_ms * 1000000ULL;
	uint64_t last_hb_ns = t0_ns;
	uint64_t prev_loop_ns = t0_ns;
	uint64_t total_polls = 0;
	size_t nev = 0;

	/* MCLK dwell-time accumulator */
	struct {
		uint32_t mhz;
		uint64_t dwell_ns;
		uint32_t transitions;
	} mclk_rungs[MAX_MCLK_RUNGS];
	memset(mclk_rungs, 0, sizeof(mclk_rungs));
	mclk_rungs[0].mhz = (prev_hw.mclk_khz + 500U) / 1000U;
	int num_rungs = 1;

	/* Record initial state at t=0 */
	events[nev++] = (struct trace_event){
		.t_ns = t0_ns,
		.type = EV_STATE,
		.is_heartbeat = 1,
		.hw = prev_hw,
	};
	if (live)
		print_event_line(stdout, t0_ns, &events[0]);

	while (!g_stop && nev + 32 < MAX_EVENTS) {
		uint64_t now_ns = mono_raw_ns();
		if (now_ns >= end_ns)
			break;
		total_polls++;

		struct sample_hw cur_hw;
		sample_hardware(&hw, &cur_hw);

		/* Accumulate MCLK dwell time */
		uint64_t step_dt = now_ns - prev_loop_ns;
		prev_loop_ns = now_ns;
		uint32_t cur_mclk_mhz = (cur_hw.mclk_khz + 500U) / 1000U;
		uint32_t prev_mclk_mhz = (prev_hw.mclk_khz + 500U) / 1000U;
		int r_idx = -1;
		for (int r = 0; r < num_rungs; r++) {
			if (abs((int)mclk_rungs[r].mhz - (int)cur_mclk_mhz) <= 5) {
				r_idx = r;
				break;
			}
		}
		if (r_idx < 0 && num_rungs < MAX_MCLK_RUNGS) {
			r_idx = num_rungs++;
			mclk_rungs[r_idx].mhz = cur_mclk_mhz;
		}
		if (r_idx >= 0) {
			mclk_rungs[r_idx].dwell_ns += step_dt;
			if (abs((int)cur_mclk_mhz - (int)prev_mclk_mhz) > 5)
				mclk_rungs[r_idx].transitions++;
		}

		/* 1. Drain shared-memory workload marker ring */
		if (!shm_ring && (total_polls & 0x1ffULL) == 1ULL) {
			shm_fd = open(marker_path, O_RDONLY);
			if (shm_fd >= 0) {
				void *m = mmap(NULL, sizeof(struct gp104_shm_ring),
					       PROT_READ, MAP_SHARED, shm_fd, 0);
				if (m != MAP_FAILED) {
					shm_ring = m;
					if (shm_ring->magic == GP104_MARKER_MAGIC)
						last_mark_seq = __atomic_load_n(&shm_ring->write_seq,
										__ATOMIC_ACQUIRE);
				} else {
					close(shm_fd);
					shm_fd = -1;
				}
			}
		}
		if (shm_ring && shm_ring->magic == GP104_MARKER_MAGIC) {
			uint64_t wseq = __atomic_load_n(&shm_ring->write_seq, __ATOMIC_ACQUIRE);

			if (wseq < last_mark_seq) {
				/* Benchmark restarted and reset the ring */
				last_mark_seq = 0;
			}
			if (wseq - last_mark_seq > GP104_MARKER_RING_SIZE)
				last_mark_seq = wseq - GP104_MARKER_RING_SIZE;

			while (last_mark_seq < wseq && nev + 4 < MAX_EVENTS) {
				uint32_t idx = (uint32_t)(last_mark_seq % GP104_MARKER_RING_SIZE);
				struct gp104_marker_entry ent;

				memcpy(&ent, (const void *)&shm_ring->entries[idx], sizeof(ent));
				last_mark_seq++;

				struct trace_event *ev = &events[nev++];
				memset(ev, 0, sizeof(*ev));
				ev->t_ns = ent.mono_raw_ns ? ent.mono_raw_ns : now_ns;
				ev->type = EV_MARKER;
				ev->hw = cur_hw;
				ev->u.mark.phase_id = ent.phase_id;
				ev->u.mark.frame_idx = ent.frame_idx;
				ev->u.mark.event_kind = ent.event_kind;
				ev->u.mark.last_frame_us = ent.last_frame_us;
				memcpy(ev->u.mark.label, ent.label, sizeof(ev->u.mark.label));
				if (live)
					print_event_line(stdout, t0_ns, ev);
			}
		}

		/* 2. Check Queue 0 & Queue 1 head transitions */
		for (uint8_t q = 0; q < 2; q++) {
			uint32_t q_head = rd32(&hw, PMU_BASE + 0x4a0U + 4U * q) & 0xfU;

			while (last_q_head[q] != q_head && nev + 8 < MAX_EVENTS) {
				uint8_t s = (uint8_t)last_q_head[q];
				last_q_head[q] = (last_q_head[q] + 1U) & 0xfU;

				struct trace_event *ev = &events[nev++];
				memset(ev, 0, sizeof(*ev));
				ev->t_ns = now_ns;
				ev->type = EV_RPC_SUB;
				ev->queue_id = q;
				ev->slot_idx = s;
				ev->hw = cur_hw;

				uint32_t ss_off = (q == 0 ? SS_Q0_OFF : SS_Q1_OFF) + (uint32_t)s * 0x800U;
				if (read_ss_bytes(&hw, ss_off, ev->u.rpc.dwords, sizeof(ev->u.rpc.dwords))) {
					const uint32_t *w = ev->u.rpc.dwords;

					ev->seq_id = (w[2] >> 24) & 0xffU;
					ev->u.rpc.flags = w[5] & 0xffU;
					ev->u.rpc.unit = (uint8_t)(((w[5] >> 8) & 0xffU) ?: (w[2] & 0xffU));
					ev->u.rpc.func = (w[5] >> 16) & 0xffU;
					ev->u.rpc.b_exec = w[6] & 0xffU;
					ev->u.rpc.flcn_status = (w[6] >> 8) & 0xffU;
					ev->u.rpc.exec_ns = w[8];

					int seq_cap_idx = -1;

					if (ev->u.rpc.unit == 0x02U && ev->u.rpc.func == 0x00U) {
						uint32_t tmp_script[MAX_SEQ_DWORDS];
						uint32_t tmp_nw = 0;

						ev->u.rpc.seq_script_bytes = (uint16_t)(w[11] & 0xffffU);
						if (locate_and_read_seq_script(&hw, w[11], tmp_script, &tmp_nw)) {
							ev->u.rpc.seq_has_vblank_wait =
								scan_seq_vblank_flags(tmp_script, tmp_nw);
						}
						if (seq_caps && nseq_caps < MAX_SEQ_CAPTURES) {
							seq_cap_idx = (int)nseq_caps++;
							struct seq_capture *sc = &seq_caps[seq_cap_idx];

							memset(sc, 0, sizeof(*sc));
							sc->t_sub_ns = now_ns;
							sc->queue_id = q;
							sc->slot_idx = s;
							sc->seq_id = ev->seq_id;
							sc->flcn_status = ev->u.rpc.flcn_status;
							sc->exec_ns = ev->u.rpc.exec_ns;
							sc->seq_ss_off = hw.seq_ss_off;
							sc->script_bytes = w[11];
							sc->script_nw = tmp_nw;
							memcpy(sc->rpc_dwords, w, sizeof(sc->rpc_dwords));
							if (tmp_nw > 0)
								memcpy(sc->script, tmp_script, tmp_nw * 4U);
							bool already_done = (ev->u.rpc.b_exec == 0x10U) ||
									    (ev->u.rpc.exec_ns != 0U);
							if (!already_done) {
								sc->pre_hw = cur_hw;
								sc->have_pre_regs = true;
								snapshot_seq_regs(&hw, sc->pre_regs, NULL);
							} else {
								/* Finished within poll interval: use prev_hw as pre */
								sc->pre_hw = prev_hw;
								sc->post_hw = cur_hw;
								sc->t_done_ns = now_ns;
								sc->have_post_regs = true;
								snapshot_seq_regs(&hw, sc->post_regs, sc->post_fbpa_train);
							}
						}
					}

					if (ev->u.rpc.b_exec != 0x10U) {
						pending[q][s] = (struct pending_rpc){
							.waiting = true,
							.sub_ns = now_ns,
							.seq_id = ev->seq_id,
							.unit = ev->u.rpc.unit,
							.func = ev->u.rpc.func,
							.seq_cap_idx = seq_cap_idx,
						};
					} else {
						pending[q][s].waiting = false;
						pending[q][s].seq_cap_idx = -1;
					}
				}
				if (live)
					print_event_line(stdout, t0_ns, ev);
			}

			/* Check any in-flight slot for completion writeback */
			for (uint8_t s = 0; s < 16; s++) {
				if (!pending[q][s].waiting)
					continue;
				if (now_ns - pending[q][s].sub_ns > 100000000ULL) {
					pending[q][s].waiting = false;
					continue;
				}
				uint32_t hdr[10];
				uint32_t ss_off = (q == 0 ? SS_Q0_OFF : SS_Q1_OFF) + (uint32_t)s * 0x800U;
				if (read_ss_bytes(&hw, ss_off, hdr, sizeof(hdr)) &&
				    (hdr[6] & 0xffU) == 0x10U) {
					pending[q][s].waiting = false;
					struct trace_event *ev = &events[nev++];

					memset(ev, 0, sizeof(*ev));
					ev->t_ns = now_ns;
					ev->type = EV_RPC_DONE;
					ev->queue_id = q;
					ev->slot_idx = s;
					ev->hw = cur_hw;
					(void)read_ss_bytes(&hw, ss_off, ev->u.rpc.dwords,
							    sizeof(ev->u.rpc.dwords));
					ev->seq_id = (ev->u.rpc.dwords[2] >> 24) & 0xffU;
					ev->u.rpc.unit = pending[q][s].unit;
					ev->u.rpc.func = pending[q][s].func;
					ev->u.rpc.b_exec = hdr[6] & 0xffU;
					ev->u.rpc.flcn_status = (hdr[6] >> 8) & 0xffU;
					ev->u.rpc.exec_ns = hdr[8];
					if (seq_caps && pending[q][s].seq_cap_idx >= 0 &&
					    (size_t)pending[q][s].seq_cap_idx < nseq_caps) {
						struct seq_capture *sc = &seq_caps[pending[q][s].seq_cap_idx];

						sc->t_done_ns = now_ns;
						sc->post_hw = cur_hw;
						sc->flcn_status = ev->u.rpc.flcn_status;
						sc->exec_ns = ev->u.rpc.exec_ns;
						sc->have_post_regs = true;
						snapshot_seq_regs(&hw, sc->post_regs, sc->post_fbpa_train);
					}
					pending[q][s].seq_cap_idx = -1;
					if (live)
						print_event_line(stdout, t0_ns, ev);
				}
			}
		}

		/* 3. Check FBQ_MSGQ head transitions */
		uint32_t msg_head = rd32(&hw, PMU_BASE + 0x4c8U) & 0xfU;
		while (last_msgq_head != msg_head && nev + 4 < MAX_EVENTS) {
			uint8_t m = (uint8_t)last_msgq_head;
			last_msgq_head = (last_msgq_head + 1U) & 0xfU;

			struct trace_event *ev = &events[nev++];
			memset(ev, 0, sizeof(*ev));
			ev->t_ns = now_ns;
			ev->type = EV_MSGQ;
			ev->slot_idx = m;
			ev->hw = cur_hw;
			(void)read_ss_bytes(&hw, SS_MSGQ_OFF + (uint32_t)m * 0x40U,
					    ev->u.msg.w, sizeof(ev->u.msg.w));
			if (live)
				print_event_line(stdout, t0_ns, ev);

			/* Complete any pending SEQ_RUN whose RPC_ACK just arrived on MSGQ */
			uint8_t mu = ev->u.msg.w[0] & 0xffU;
			uint8_t msz = (ev->u.msg.w[0] >> 8) & 0xffU;
			uint8_t mid = (ev->u.msg.w[1] >> 16) & 0xffU;

			if (seq_caps && mu == 0x0fU && msz == 0x18U && mid == 0x04U) {
				uint8_t ack_seq = ev->u.msg.w[5] & 0xffU;

				for (uint8_t q = 0; q < 2; q++) {
					for (uint8_t s = 0; s < 16; s++) {
						if (!pending[q][s].waiting ||
						    pending[q][s].seq_id != ack_seq ||
						    pending[q][s].seq_cap_idx < 0 ||
						    (size_t)pending[q][s].seq_cap_idx >= nseq_caps)
							continue;
						struct seq_capture *sc = &seq_caps[pending[q][s].seq_cap_idx];
						uint32_t hdr[10] = { 0 };
						uint32_t ss_off = (q == 0 ? SS_Q0_OFF : SS_Q1_OFF) +
								  (uint32_t)s * 0x800U;

						(void)read_ss_bytes(&hw, ss_off, hdr, sizeof(hdr));
						sample_hardware(&hw, &sc->post_hw);
						sc->t_done_ns = now_ns;
						sc->flcn_status = (hdr[6] >> 8) & 0xffU;
						sc->exec_ns = hdr[8];
						sc->have_post_regs = true;
						snapshot_seq_regs(&hw, sc->post_regs, sc->post_fbpa_train);
						pending[q][s].waiting = false;
						pending[q][s].seq_cap_idx = -1;
					}
				}
			}
		}

		/* 4. Periodically check if PMU_IDLE_MASK/CTRL changed dynamically */
		if ((total_polls & 0xffULL) == 0ULL) {
			for (uint8_t i = 0; i < 8; i++) {
				uint32_t m = rd32(&hw, PMU_BASE + 0x504U + (uint32_t)i * 0x10U);
				uint32_t c = rd32(&hw, PMU_BASE + 0x50cU + (uint32_t)i * 0x10U);

				if (m != cur_idle_mask[i] || c != cur_idle_ctrl[i]) {
					cur_idle_mask[i] = m;
					cur_idle_ctrl[i] = c;
					struct trace_event *ev = &events[nev++];

					memset(ev, 0, sizeof(*ev));
					ev->t_ns = now_ns;
					ev->type = EV_IDLE_CFG;
					ev->hw = cur_hw;
					ev->u.icfg.slot = i;
					ev->u.icfg.mask = m;
					ev->u.icfg.ctrl = c;
					if (live)
						print_event_line(stdout, t0_ns, ev);
				}
			}
		}

		/* 5. Emit hardware state change or periodic heartbeat */
		bool clk_changed =
			abs((int)cur_hw.gpc_khz - (int)prev_hw.gpc_khz) >= 12000 ||
			abs((int)cur_hw.gpc_cap_khz - (int)prev_hw.gpc_cap_khz) >= 12000 ||
			abs((int)cur_hw.mclk_khz - (int)prev_hw.mclk_khz) >= 5000 ||
			abs((int)cur_hw.nvvdd_uv - (int)prev_hw.nvvdd_uv) >= 6250 ||
			cur_hw.gpc_mode != prev_hw.gpc_mode;
		bool do_hb = hb_interval_ns > 0 && (now_ns - last_hb_ns) >= hb_interval_ns;

		if (clk_changed || do_hb) {
			struct trace_event *ev = &events[nev++];

			memset(ev, 0, sizeof(*ev));
			ev->t_ns = now_ns;
			ev->type = EV_STATE;
			ev->is_heartbeat = !clk_changed;
			ev->hw = cur_hw;
			ev->u.st.dt_ns = now_ns - last_hb_ns;
			for (int i = 0; i < 8; i++) {
				if (cur_hw.idle_cnt[i] >= hb_hw.idle_cnt[i]) {
					ev->u.st.idle_delta[i] = cur_hw.idle_cnt[i] - hb_hw.idle_cnt[i];
				} else {
					ev->u.st.idle_wrapped[i] = 1;
				}
			}
			hb_hw = cur_hw;
			last_hb_ns = now_ns;
			if (live)
				print_event_line(stdout, t0_ns, ev);
		}

		prev_hw = cur_hw;

		struct timespec req = {
			.tv_sec = 0,
			.tv_nsec = (long)interval_us * 1000L,
		};
		clock_nanosleep(CLOCK_MONOTONIC, 0, &req, NULL);
	}

	uint64_t elapsed_ns = mono_raw_ns() - t0_ns;

	if (!live) {
		for (size_t i = 0; i < nev; i++)
			print_event_line(stdout, t0_ns, &events[i]);
	}

	if (out_path) {
		FILE *jf = fopen(out_path, "w");
		if (!jf) {
			perror("fopen jsonl");
		} else {
			for (size_t i = 0; i < nev; i++)
				write_jsonl_event(jf, t0_ns, &events[i]);
			fclose(jf);
			printf("# Wrote %zu events to %s\n", nev, out_path);
		}
	}

	if (seq_dump_path && seq_caps) {
		if (strcmp(seq_dump_path, "-") == 0) {
			dump_seq_captures(stdout, &hw, t0_ns, seq_caps, nseq_caps);
		} else {
			FILE *sf = fopen(seq_dump_path, "w");
			if (!sf) {
				perror("fopen dump-seq");
			} else {
				dump_seq_captures(sf, &hw, t0_ns, seq_caps, nseq_caps);
				fclose(sf);
				printf("# Wrote %zu SEQ_RUN capture(s) to %s (ss_off=0x%06x%s)\n",
				       nseq_caps, seq_dump_path, hw.seq_ss_off,
				       hw.seq_ss_autodetected ? ", auto-detected" : "");
			}
		}
	}

	/* Print summary statistics */
	uint32_t min_gpc = UINT32_MAX, max_gpc = 0;
	uint32_t min_uv = UINT32_MAX, max_uv = 0;
	uint32_t n_rpc_clk = 0, n_rpc_volt = 0, n_rpc_seq = 0, n_rpc_perf = 0, n_rpc_other = 0;
	uint32_t n_msg_async = 0;

	for (size_t i = 0; i < nev; i++) {
		const struct trace_event *ev = &events[i];

		if (ev->hw.gpc_khz < min_gpc) min_gpc = ev->hw.gpc_khz;
		if (ev->hw.gpc_khz > max_gpc) max_gpc = ev->hw.gpc_khz;
		if (ev->hw.nvvdd_uv > 0 && ev->hw.nvvdd_uv < min_uv) min_uv = ev->hw.nvvdd_uv;
		if (ev->hw.nvvdd_uv > max_uv) max_uv = ev->hw.nvvdd_uv;

		if (ev->type == EV_RPC_SUB) {
			uint8_t u = ev->u.rpc.unit, f = ev->u.rpc.func;
			if (u == 0x0d && f == 0x0b) n_rpc_clk++;
			else if (u == 0x0e && f == 0x02) n_rpc_volt++;
			else if (u == 0x02 && f == 0x00) n_rpc_seq++;
			else if (u == 0x13 && f == 0x0a) n_rpc_perf++;
			else n_rpc_other++;
		} else if (ev->type == EV_MSGQ) {
			uint8_t u = ev->u.msg.w[0] & 0xffU;
			uint8_t mid = (ev->u.msg.w[1] >> 16) & 0xffU;
			if (!(u == 0x0fU && mid == 0x04U))
				n_msg_async++;
		}
	}

	printf("\n# === Capture Summary (%.3f s, %" PRIu64 " polls, avg %.1f us/poll, %zu events) ===\n",
	       (double)elapsed_ns / 1e9, total_polls,
	       total_polls ? ((double)elapsed_ns / 1e3 / (double)total_polls) : 0.0, nev);
	printf("# GPCCLK range : %.1f .. %.1f MHz\n",
	       min_gpc == UINT32_MAX ? 0.0 : (double)min_gpc / 1e3, (double)max_gpc / 1e3);
	printf("# NVVDD range  : %.2f .. %.2f mV\n",
	       min_uv == UINT32_MAX ? 0.0 : (double)min_uv / 1e3, (double)max_uv / 1e3);
	printf("# Queue-0/1 RPCs: CLK_INJECT=%u VOLT_SET=%u SEQ_RUN=%u PERF_STATUS=%u OTHER=%u | AsyncMSGQ=%u\n",
	       n_rpc_clk, n_rpc_volt, n_rpc_seq, n_rpc_perf, n_rpc_other, n_msg_async);
	printf("# MCLK Rung Dwell Breakdown:\n");
	for (int r = 0; r < num_rungs; r++) {
		double ms = (double)mclk_rungs[r].dwell_ns / 1e6;
		double pct = elapsed_ns ? (100.0 * (double)mclk_rungs[r].dwell_ns / (double)elapsed_ns) : 0.0;

		printf("#   %4u MHz : %8.2f ms (%5.1f%%) [entries=%u]\n",
		       mclk_rungs[r].mhz, ms, pct, mclk_rungs[r].transitions);
	}

	/* Frame-0 wake response scorecard for any captured burst phases */
	for (size_t i = 0; i < nev; i++) {
		const struct trace_event *m = &events[i];

		if (m->type != EV_MARKER || m->u.mark.event_kind != GP104_MARK_FRAME_SUB ||
		    m->u.mark.frame_idx != 0)
			continue;

		uint64_t sub_ns = m->t_ns;
		uint32_t base_gpc = m->hw.gpc_khz;
		uint32_t base_mclk = m->hw.mclk_khz;
		const struct trace_event *first_rpc = NULL;
		const struct trace_event *first_gpc = NULL;
		const struct trace_event *first_mclk = NULL;

		for (size_t j = i + 1; j < nev; j++) {
			const struct trace_event *e = &events[j];

			if (e->t_ns < sub_ns)
				continue;
			if (e->t_ns - sub_ns > 2000000000ULL)
				break;
			if (!first_rpc && e->type == EV_RPC_SUB && e->queue_id == 1)
				first_rpc = e;
			if (!first_gpc && e->hw.gpc_khz > base_gpc + 25000U)
				first_gpc = e;
			if (!first_mclk && e->hw.mclk_khz > base_mclk + 50000U)
				first_mclk = e;
			if (first_rpc && first_gpc && first_mclk)
				break;
		}

		printf("# Wake Scorecard [phase=%u \"%s\" @ %.3f ms, start=%u/%u MHz]:\n",
		       m->u.mark.phase_id, m->u.mark.label, (double)(sub_ns - t0_ns) / 1e6,
		       (base_gpc + 500U) / 1000U, (base_mclk + 500U) / 1000U);
		if (first_rpc) {
			char det[160];
			format_rpc_detail(first_rpc, det, sizeof(det));
			printf("#   +first Q1 RPC  : +%7.3f ms (%s)\n",
			       (double)(first_rpc->t_ns - sub_ns) / 1e6, det);
		} else {
			printf("#   +first Q1 RPC  : none within 2.0 s\n");
		}
		if (first_gpc) {
			printf("#   +first GPC up  : +%7.3f ms (%u -> %u MHz)\n",
			       (double)(first_gpc->t_ns - sub_ns) / 1e6,
			       (base_gpc + 500U) / 1000U, (first_gpc->hw.gpc_khz + 500U) / 1000U);
		} else {
			printf("#   +first GPC up  : none within 2.0 s\n");
		}
		if (first_mclk) {
			printf("#   +first MCLK up : +%7.3f ms (%u -> %u MHz)\n",
			       (double)(first_mclk->t_ns - sub_ns) / 1e6,
			       (base_mclk + 500U) / 1000U, (first_mclk->hw.mclk_khz + 500U) / 1000U);
		} else {
			printf("#   +first MCLK up : none within 2.0 s\n");
		}
	}

	free(seq_caps);
	free(hw.ss_pages);
	free(events);
	if (shm_ring)
		munmap((void *)shm_ring, sizeof(*shm_ring));
	if (shm_fd >= 0)
		close(shm_fd);
	if (hw.kcore_fd >= 0)
		close(hw.kcore_fd);
	if (hw.devmem_fd >= 0)
		close(hw.devmem_fd);
	munmap((void *)hw.bar0, BAR0_MAP_SIZE);
	return 0;
}
