/**
 * Dreamcast savestates (Phase 8d).
 *
 * Wii64 gzwrite()'d native structs (host-endian, zlib). That is not a
 * portable SH4/host format. This file is uncompressed little-endian with
 * explicit field widths so ILP32 HOST tests and KOS share one dump.
 *
 * NOT64ST v3: ROM goodname + cart CRC1 in the header, CRC32 of the body
 * so a truncated file is rejected before RDRAM is touched. Slots are
 * `saves/<sanitized-goodname>.stN`. EEPROM/SRAM/Flash/mempak blobs sit in
 * the body after the 24-byte flashram info block. v2 dumps will not load.
 */

#include "../main/winlnxdefs.h"
#include "../main/savestates.h"
#include "../fileBrowser/fileBrowser.h"
#include "../gc_memory/memory.h"
#include "../gc_memory/flashram.h"
#include "../gc_memory/Saves.h"
#include "../gc_memory/TLB-Cache.h"
#include "../gc_memory/tlb.h"
#include "../r4300/r4300.h"
#include "../r4300/interupt.h"
#include "../r4300/macros.h"
#include "../main/rom.h"
#include "dc_debug.h"
#include "dc_memory.h"
#include "dc_audio.h"
#include "dc_storage.h"
#ifdef DC_STATE_AUDIT
#include "dc_gfx.h"
static unsigned audit_hex, audit_offset;
#endif
#include "../main/plugin.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#ifdef DC_HOST_STUB
#include <unistd.h>
#include "../gc_memory/pif.h"
#endif

extern BOOL eepromWritten, sramWritten, flashramWritten, mempakWritten;
extern char *get_savespath(void);

#define SS_MAGIC "NOT64ST\n"
#define SS_VERSION 3u
#define SS_NAME_LEN 32
#define SS_STEM_LEN 24

int savestates_job;

static unsigned slot;
static int last_ok;
static char last_err[40];
static uint32_t crc_state;
static int crc_on;

static uint32_t crc32_update(uint32_t crc, const void *p, size_t n)
{
    /* Two nibble lookups replace eight polynomial steps per byte. Keep the
     * existing unfinalized CRC state so v3 checkpoints remain byte-compatible. */
    static const uint32_t table[16] = {
        0x00000000,0x1db71064,0x3b6e20c8,0x26d930ac,
        0x76dc4190,0x6b6b51f4,0x4db26158,0x5005713c,
        0xedb88320,0xf00f9344,0xd6d6a3e8,0xcb61b38c,
        0x9b64c2b0,0x86d3d2d4,0xa00ae278,0xbdbdf21c
    };
    const unsigned char *b = p;
    while(n--) {
        crc ^= *b++;
        crc = (crc >> 4) ^ table[crc & 15];
        crc = (crc >> 4) ^ table[crc & 15];
    }
    return crc;
}
static void cart_name(char *dst)
{
	memset(dst, 0, SS_NAME_LEN);
	strncpy(dst, ROM_SETTINGS.goodname, SS_NAME_LEN - 1);
}

static void file_stem(char *dst, size_t n)
{
	const char *s = ROM_SETTINGS.goodname;
	size_t i = 0;

	if (n == 0)
		return;
	while (*s && i + 1 < n) {
		unsigned char c = (unsigned char)*s++;
		if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
		    (c >= '0' && c <= '9'))
			dst[i++] = (char)c;
		else if (i > 0 && dst[i - 1] != '_')
			dst[i++] = '_';
	}
	while (i > 0 && dst[i - 1] == '_')
		i--;
	if (i == 0) {
		strncpy(dst, "cart", n - 1);
		dst[n - 1] = 0;
		return;
	}
	dst[i] = 0;
}

static const char *slot_path(void)
{
	static char path[FILE_BROWSER_MAX_PATH_LEN];
	char stem[SS_STEM_LEN];
	const char *dir = get_savespath();

	if (!dir)
		dir = "./saves";
	file_stem(stem, sizeof(stem));
	snprintf(path, sizeof(path), "%s/%s.st%u", dir, stem, slot);
	return path;
}

unsigned savestates_get_slot(void)
{
	return slot;
}

const char *savestates_filename(void)
{
	return slot_path();
}

int savestates_ok(void)
{
	return last_ok;
}

const char *savestates_error(void)
{
	return last_err;
}

static int buf_not_fill(const unsigned char *p, size_t n, unsigned char v)
{
	size_t i;

	for (i = 0; i < n; ++i) {
		if (p[i] != v)
			return 1;
	}
	return 0;
}

static int wr_mem(FILE *f, const void *p, size_t n)
{
	if (crc_on)
		crc_state = crc32_update(crc_state, p, n);
#ifdef DC_STATE_AUDIT
	/* A diagnostic sink uses the same explicit-width serializers as v3 states.
	 * It is called after go(), never inside the measured execution interval. */
	if (!f) {
		if (audit_hex) {
			const unsigned char *bytes = p;
			for (size_t at = 0; at < n; at += 16) {
				size_t count = n - at < 16 ? n - at : 16;
				printf("State bytes %04x:", audit_offset);
				for (size_t i = 0; i < count; ++i) printf("%02x", bytes[at+i]);
				printf("\n"); audit_offset += count;
			}
		}
		return 0;
	}
#endif
	return fwrite(p, 1, n, f) == n ? 0 : -1;
}

static int rd_mem(FILE *f, void *p, size_t n)
{
	if (crc_on)
		crc_state = crc32_update(crc_state, p, n);
	return fread(p, 1, n, f) == n ? 0 : -1;
}

static int wr_u32(FILE *f, unsigned long v)
{
	uint32_t x = (uint32_t)v;
	return wr_mem(f, &x, 4);
}

static int rd_u32(FILE *f, unsigned long *v)
{
	uint32_t x;
	if (rd_mem(f, &x, 4))
		return -1;
	*v = x;
	return 0;
}

static int wr_u64(FILE *f, unsigned long long v)
{
	uint64_t x = (uint64_t)v;
	return wr_mem(f, &x, 8);
}

static int rd_u64(FILE *f, unsigned long long *v)
{
	uint64_t x;
	if (rd_mem(f, &x, 8))
		return -1;
	*v = x;
	return 0;
}

static int wr_i8(FILE *f, int v)
{
	int8_t x = (int8_t)v;
	return wr_mem(f, &x, 1);
}

static int rd_i8(FILE *f, char *v)
{
	int8_t x;
	if (rd_mem(f, &x, 1))
		return -1;
	*v = (char)x;
	return 0;
}

static int wr_i16(FILE *f, int v)
{
	int16_t x = (int16_t)v;
	return wr_mem(f, &x, 2);
}

static int rd_i16(FILE *f, short *v)
{
	int16_t x;
	if (rd_mem(f, &x, 2))
		return -1;
	*v = (short)x;
	return 0;
}

static int wr_ulongs(FILE *f, const unsigned long *p, int n)
{
	int i;
	for (i = 0; i < n; ++i) {
		if (wr_u32(f, p[i]))
			return -1;
	}
	return 0;
}

static int rd_ulongs(FILE *f, unsigned long *p, int n)
{
	int i;
	for (i = 0; i < n; ++i) {
		if (rd_u32(f, &p[i]))
			return -1;
	}
	return 0;
}

static int wr_tlb_e(FILE *f, const tlb *t)
{
	if (wr_i16(f, t->mask))
		return -1;
	if (wr_u32(f, (unsigned long)t->vpn2))
		return -1;
	if (wr_i8(f, t->g) || wr_i8(f, (int)t->asid))
		return -1;
	if (wr_u32(f, (unsigned long)t->pfn_even))
		return -1;
	if (wr_i8(f, t->c_even) || wr_i8(f, t->d_even) || wr_i8(f, t->v_even))
		return -1;
	if (wr_u32(f, (unsigned long)t->pfn_odd))
		return -1;
	if (wr_i8(f, t->c_odd) || wr_i8(f, t->d_odd) || wr_i8(f, t->v_odd) ||
	    wr_i8(f, t->r))
		return -1;
	if (wr_u32(f, t->start_even) || wr_u32(f, t->end_even) ||
	    wr_u32(f, t->phys_even) || wr_u32(f, t->start_odd) ||
	    wr_u32(f, t->end_odd) || wr_u32(f, t->phys_odd))
		return -1;
	return 0;
}

static int rd_tlb_e(FILE *f, tlb *t)
{
	unsigned long u;
	char c;

	memset(t, 0, sizeof(*t));
	if (rd_i16(f, &t->mask))
		return -1;
	if (rd_u32(f, &u))
		return -1;
	t->vpn2 = (long)u;
	if (rd_i8(f, &t->g) || rd_i8(f, &c))
		return -1;
	t->asid = (unsigned char)c;
	if (rd_u32(f, &u))
		return -1;
	t->pfn_even = (long)u;
	if (rd_i8(f, &t->c_even) || rd_i8(f, &t->d_even) || rd_i8(f, &t->v_even))
		return -1;
	if (rd_u32(f, &u))
		return -1;
	t->pfn_odd = (long)u;
	if (rd_i8(f, &t->c_odd) || rd_i8(f, &t->d_odd) || rd_i8(f, &t->v_odd) ||
	    rd_i8(f, &t->r))
		return -1;
	if (rd_u32(f, &t->start_even) || rd_u32(f, &t->end_even) ||
	    rd_u32(f, &t->phys_even) || rd_u32(f, &t->start_odd) ||
	    rd_u32(f, &t->end_odd) || rd_u32(f, &t->phys_odd))
		return -1;
	return 0;
}

static int wr_mmio(FILE *f)
{
	int i;

	if (wr_ulongs(f, (unsigned long *)&rdram_register, 10))
		return -1;

	if (wr_u32(f, MI_register.w_mi_init_mode_reg) ||
	    wr_u32(f, MI_register.mi_init_mode_reg) ||
	    wr_i8(f, MI_register.init_length) ||
	    wr_i8(f, MI_register.init_mode) ||
	    wr_i8(f, MI_register.ebus_test_mode) ||
	    wr_i8(f, MI_register.RDRAM_reg_mode) ||
	    wr_u32(f, MI_register.mi_version_reg) ||
	    wr_u32(f, MI_register.mi_intr_reg) ||
	    wr_u32(f, MI_register.mi_intr_mask_reg) ||
	    wr_u32(f, MI_register.w_mi_intr_mask_reg) ||
	    wr_i8(f, MI_register.SP_intr_mask) ||
	    wr_i8(f, MI_register.SI_intr_mask) ||
	    wr_i8(f, MI_register.AI_intr_mask) ||
	    wr_i8(f, MI_register.VI_intr_mask) ||
	    wr_i8(f, MI_register.PI_intr_mask) ||
	    wr_i8(f, MI_register.DP_intr_mask))
		return -1;

	if (wr_ulongs(f, (unsigned long *)&pi_register, 13))
		return -1;

	if (wr_u32(f, sp_register.sp_mem_addr_reg) ||
	    wr_u32(f, sp_register.sp_dram_addr_reg) ||
	    wr_u32(f, sp_register.sp_rd_len_reg) ||
	    wr_u32(f, sp_register.sp_wr_len_reg) ||
	    wr_u32(f, sp_register.w_sp_status_reg) ||
	    wr_u32(f, sp_register.sp_status_reg) ||
	    wr_i8(f, sp_register.halt) || wr_i8(f, sp_register.broke) ||
	    wr_i8(f, sp_register.dma_busy) || wr_i8(f, sp_register.dma_full) ||
	    wr_i8(f, sp_register.io_full) || wr_i8(f, sp_register.single_step) ||
	    wr_i8(f, sp_register.intr_break) || wr_i8(f, sp_register.signal0) ||
	    wr_i8(f, sp_register.signal1) || wr_i8(f, sp_register.signal2) ||
	    wr_i8(f, sp_register.signal3) || wr_i8(f, sp_register.signal4) ||
	    wr_i8(f, sp_register.signal5) || wr_i8(f, sp_register.signal6) ||
	    wr_i8(f, sp_register.signal7) ||
	    wr_u32(f, sp_register.sp_dma_full_reg) ||
	    wr_u32(f, sp_register.sp_dma_busy_reg) ||
	    wr_u32(f, sp_register.sp_semaphore_reg))
		return -1;

	if (wr_u32(f, rsp_register.rsp_pc) || wr_u32(f, rsp_register.rsp_ibist))
		return -1;
	if (wr_ulongs(f, (unsigned long *)&si_register, 4))
		return -1;
	if (wr_ulongs(f, (unsigned long *)&vi_register, 15))
		return -1;
	if (wr_ulongs(f, (unsigned long *)&ri_register, 8))
		return -1;
	if (wr_ulongs(f, (unsigned long *)&ai_register, 10))
		return -1;

	if (wr_u32(f, dpc_register.dpc_start) ||
	    wr_u32(f, dpc_register.dpc_end) ||
	    wr_u32(f, dpc_register.dpc_current) ||
	    wr_u32(f, dpc_register.w_dpc_status) ||
	    wr_u32(f, dpc_register.dpc_status) ||
	    wr_i8(f, dpc_register.xbus_dmem_dma) ||
	    wr_i8(f, dpc_register.freeze) || wr_i8(f, dpc_register.flush) ||
	    wr_i8(f, dpc_register.start_glck) ||
	    wr_i8(f, dpc_register.tmem_busy) ||
	    wr_i8(f, dpc_register.pipe_busy) ||
	    wr_i8(f, dpc_register.cmd_busy) ||
	    wr_i8(f, dpc_register.cbuf_busy) ||
	    wr_i8(f, dpc_register.dma_busy) ||
	    wr_i8(f, dpc_register.end_valid) ||
	    wr_i8(f, dpc_register.start_valid) ||
	    wr_u32(f, dpc_register.dpc_clock) ||
	    wr_u32(f, dpc_register.dpc_bufbusy) ||
	    wr_u32(f, dpc_register.dpc_pipebusy) ||
	    wr_u32(f, dpc_register.dpc_tmem))
		return -1;

	if (wr_ulongs(f, (unsigned long *)&dps_register, 4))
		return -1;

	for (i = 0; i < 32; ++i) {
		if (wr_tlb_e(f, &tlb_e[i]))
			return -1;
	}
	return 0;
}

static int rd_mmio(FILE *f)
{
	int i;

	if (rd_ulongs(f, (unsigned long *)&rdram_register, 10))
		return -1;

	if (rd_u32(f, &MI_register.w_mi_init_mode_reg) ||
	    rd_u32(f, &MI_register.mi_init_mode_reg) ||
	    rd_i8(f, &MI_register.init_length) ||
	    rd_i8(f, &MI_register.init_mode) ||
	    rd_i8(f, &MI_register.ebus_test_mode) ||
	    rd_i8(f, &MI_register.RDRAM_reg_mode) ||
	    rd_u32(f, &MI_register.mi_version_reg) ||
	    rd_u32(f, &MI_register.mi_intr_reg) ||
	    rd_u32(f, &MI_register.mi_intr_mask_reg) ||
	    rd_u32(f, &MI_register.w_mi_intr_mask_reg) ||
	    rd_i8(f, &MI_register.SP_intr_mask) ||
	    rd_i8(f, &MI_register.SI_intr_mask) ||
	    rd_i8(f, &MI_register.AI_intr_mask) ||
	    rd_i8(f, &MI_register.VI_intr_mask) ||
	    rd_i8(f, &MI_register.PI_intr_mask) ||
	    rd_i8(f, &MI_register.DP_intr_mask))
		return -1;

	if (rd_ulongs(f, (unsigned long *)&pi_register, 13))
		return -1;

	if (rd_u32(f, &sp_register.sp_mem_addr_reg) ||
	    rd_u32(f, &sp_register.sp_dram_addr_reg) ||
	    rd_u32(f, &sp_register.sp_rd_len_reg) ||
	    rd_u32(f, &sp_register.sp_wr_len_reg) ||
	    rd_u32(f, &sp_register.w_sp_status_reg) ||
	    rd_u32(f, &sp_register.sp_status_reg) ||
	    rd_i8(f, &sp_register.halt) || rd_i8(f, &sp_register.broke) ||
	    rd_i8(f, &sp_register.dma_busy) || rd_i8(f, &sp_register.dma_full) ||
	    rd_i8(f, &sp_register.io_full) || rd_i8(f, &sp_register.single_step) ||
	    rd_i8(f, &sp_register.intr_break) || rd_i8(f, &sp_register.signal0) ||
	    rd_i8(f, &sp_register.signal1) || rd_i8(f, &sp_register.signal2) ||
	    rd_i8(f, &sp_register.signal3) || rd_i8(f, &sp_register.signal4) ||
	    rd_i8(f, &sp_register.signal5) || rd_i8(f, &sp_register.signal6) ||
	    rd_i8(f, &sp_register.signal7) ||
	    rd_u32(f, &sp_register.sp_dma_full_reg) ||
	    rd_u32(f, &sp_register.sp_dma_busy_reg) ||
	    rd_u32(f, &sp_register.sp_semaphore_reg))
		return -1;

	if (rd_u32(f, &rsp_register.rsp_pc) || rd_u32(f, &rsp_register.rsp_ibist))
		return -1;
	if (rd_ulongs(f, (unsigned long *)&si_register, 4))
		return -1;
	if (rd_ulongs(f, (unsigned long *)&vi_register, 15))
		return -1;
	if (rd_ulongs(f, (unsigned long *)&ri_register, 8))
		return -1;
	if (rd_ulongs(f, (unsigned long *)&ai_register, 10))
		return -1;

	if (rd_u32(f, &dpc_register.dpc_start) ||
	    rd_u32(f, &dpc_register.dpc_end) ||
	    rd_u32(f, &dpc_register.dpc_current) ||
	    rd_u32(f, &dpc_register.w_dpc_status) ||
	    rd_u32(f, &dpc_register.dpc_status) ||
	    rd_i8(f, &dpc_register.xbus_dmem_dma) ||
	    rd_i8(f, &dpc_register.freeze) || rd_i8(f, &dpc_register.flush) ||
	    rd_i8(f, &dpc_register.start_glck) ||
	    rd_i8(f, &dpc_register.tmem_busy) ||
	    rd_i8(f, &dpc_register.pipe_busy) ||
	    rd_i8(f, &dpc_register.cmd_busy) ||
	    rd_i8(f, &dpc_register.cbuf_busy) ||
	    rd_i8(f, &dpc_register.dma_busy) ||
	    rd_i8(f, &dpc_register.end_valid) ||
	    rd_i8(f, &dpc_register.start_valid) ||
	    rd_u32(f, &dpc_register.dpc_clock) ||
	    rd_u32(f, &dpc_register.dpc_bufbusy) ||
	    rd_u32(f, &dpc_register.dpc_pipebusy) ||
	    rd_u32(f, &dpc_register.dpc_tmem))
		return -1;

	if (rd_ulongs(f, (unsigned long *)&dps_register, 4))
		return -1;

	for (i = 0; i < 32; ++i) {
		if (rd_tlb_e(f, &tlb_e[i]))
			return -1;
	}
	return 0;
}

static int wr_cpu(FILE *f)
{
	int i;
	int32_t ll = llbit;

	if (wr_mem(f, &ll, 4))
		return -1;
	for (i = 0; i < 34; ++i) {
		if (wr_u64(f, (unsigned long long)reg[i]))
			return -1;
	}
	for (i = 0; i < 32; ++i) {
		if (wr_u32(f, reg_cop0[i]))
			return -1;
	}
	for (i = 0; i < 32; ++i) {
		if (wr_u64(f, (unsigned long long)reg_cop1_fgr_64[i]))
			return -1;
	}
	if (wr_u32(f, FCR0) || wr_u32(f, FCR31))
		return -1;
	if (wr_u32(f, interp_addr) || wr_u32(f, last_addr) ||
	    wr_u32(f, next_interupt) || wr_u32(f, next_vi) ||
	    wr_u32(f, (unsigned long)vi_field) || wr_u32(f, delay_slot) ||
	    wr_u32(f, skip_jump))
		return -1;
	return 0;
}

static int rd_cpu(FILE *f)
{
	int i;
	int32_t ll;
	unsigned long u;
	unsigned long long q;

	if (rd_mem(f, &ll, 4))
		return -1;
	llbit = ll;
	for (i = 0; i < 34; ++i) {
		if (rd_u64(f, &q))
			return -1;
		reg[i] = (long long int)q;
	}
	for (i = 0; i < 32; ++i) {
		if (rd_u32(f, &reg_cop0[i]))
			return -1;
	}
	for (i = 0; i < 32; ++i) {
		if (rd_u64(f, &q))
			return -1;
		reg_cop1_fgr_64[i] = (long long int)q;
	}
	if (rd_u32(f, &FCR0) || rd_u32(f, &FCR31))
		return -1;
	if (rd_u32(f, &interp_addr) || rd_u32(f, &last_addr) ||
	    rd_u32(f, &next_interupt) || rd_u32(f, &next_vi) ||
	    rd_u32(f, &u))
		return -1;
	vi_field = (int)u;
	if (rd_u32(f, &delay_slot) || rd_u32(f, &skip_jump))
		return -1;
	set_fpr_pointers((int)Status);
	return 0;
}

static int wr_events(FILE *f)
{
	char buf[1024];
	uint32_t len;

	len = (uint32_t)save_eventqueue_infos(buf);
	if (len > sizeof(buf))
		return -1;
	if (wr_u32(f, len) || wr_mem(f, buf, len))
		return -1;
	return 0;
}

static int rd_events(FILE *f)
{
	char buf[1024];
	unsigned long len = 0;

	if (rd_u32(f, &len))
		return -1;
	if (len == 0 || len > sizeof(buf))
		return -1;
	if (rd_mem(f, buf, (size_t)len))
		return -1;
	load_eventqueue_infos(buf);
	return 0;
}

#ifdef DC_STATE_AUDIT
static void audit_memory(const char *name, const void *data, size_t size)
{
	printf("State hash %s bytes=%u crc=%08lx\n", name, (unsigned)size,
	       (unsigned long)(crc32_update(0xffffffffu, data, size) ^ 0xffffffffu));
}
void savestates_audit(void)
{
	unsigned old_crc_on = crc_on;
	uint32_t old_crc_state = crc_state;
	printf("State audit begin\n");
	crc_on = 1; crc_state = 0xffffffffu;
	int error = wr_mmio(NULL);
	printf("State hash mmio crc=%08lx error=%d\n", (unsigned long)(crc_state ^ 0xffffffffu), error);
	crc_state = 0xffffffffu; audit_hex = 1; audit_offset = 0;
	error = wr_cpu(NULL) | wr_events(NULL);
	audit_hex = 0;
	printf("State hash cpu-events bytes=%u crc=%08lx error=%d\n", audit_offset,
	       (unsigned long)(crc_state ^ 0xffffffffu), error);
	audit_memory("rdram", rdramb, DC_N64_RDRAM_SIZE);
	/* Page hashes locate corruption instead of relying on one aggregate. */
	for (unsigned page = 0; page < DC_N64_RDRAM_SIZE / 4096; page += 16) {
		printf("State pages %04x:", page);
		for (unsigned i = 0; i < 16; ++i)
			printf(" %08lx", (unsigned long)(crc32_update(0xffffffffu, rdramb + (page+i)*4096, 4096) ^ 0xffffffffu));
		printf("\n");
	}
	audit_memory("sp-dmem", SP_DMEMb, 4096); audit_memory("sp-imem", SP_IMEMb, 4096);
	audit_memory("pif", PIF_RAMb, 64);
	char flash[24]; save_flashram_infos(flash); audit_memory("flash-info", flash, sizeof(flash));
	audit_memory("eeprom", dc_cart_eeprom(), DC_EEPROM_SIZE);
	audit_memory("sram", dc_cart_sram(), DC_SRAM_SIZE);
	audit_memory("flashram", dc_cart_flashram(), DC_FLASH_SIZE);
	audit_memory("mempak", dc_cart_mempak(), DC_MEMPAK_SIZE);
	const dc_vi_frame *frame = dc_gfx_get_frame();
	if (frame) {
		printf("State scanout width=%u height=%u interlaced=%u\n", frame->width, frame->height, frame->interlaced);
		audit_memory("scanout", frame->pixels, sizeof(frame->pixels));
#ifdef DC_FRAME_AUDIT
        // Export only the visible RGB565 scanout, after performance counters.
        // Run-length serialization makes exact pixels available from serial
        // without writing ROM/checkpoint data or relying on a UI screenshot.
        unsigned width=frame->width,height=frame->height,total=width*height;
        if(width && height && width<=DC_VI_MAX_WIDTH && height<=DC_VI_MAX_HEIGHT) {
            unsigned pos=0,runs=0;
            printf("Frame audit begin width=%u height=%u pixels=%u\n",width,height,total);
            while(pos<total) {
                unsigned value=frame->pixels[(pos/width)*DC_VI_TEXTURE_WIDTH+pos%width],n=1;
                while(pos+n<total && frame->pixels[((pos+n)/width)*DC_VI_TEXTURE_WIDTH+(pos+n)%width]==value)++n;
                if(!(runs%16))printf("Frame runs %06x:",runs);
                printf(" %06x%04x",n,value);++runs;pos+=n;
                if(!(runs%16))printf("\n");
            }
            if(runs%16)printf("\n");
            printf("Frame audit end runs=%u pixels=%u\n",runs,pos);
        }
#endif
	}
	crc_on = old_crc_on; crc_state = old_crc_state;
	printf("State audit end\n");
}
#endif

static int write_state(FILE *f)
{
	char flash[24];
	char name[SS_NAME_LEN];
	uint32_t ver = SS_VERSION;
	uint32_t rdram_bytes = DC_N64_RDRAM_SIZE;
	uint32_t crc1 = ROM_HEADER.CRC1;

	crc_on = 0;
	cart_name(name);
	if (wr_mem(f, SS_MAGIC, 8) || wr_mem(f, &ver, 4) ||
	    wr_mem(f, &rdram_bytes, 4) || wr_mem(f, name, SS_NAME_LEN) ||
	    wr_mem(f, &crc1, 4))
		return -1;
	crc_on = 1;
	crc_state = 0xffffffffu;
	if (wr_mmio(f))
		return -1;
	if (wr_mem(f, rdramb, DC_N64_RDRAM_SIZE) ||
	    wr_mem(f, SP_DMEMb, 0x1000) || wr_mem(f, SP_IMEMb, 0x1000) ||
	    wr_mem(f, PIF_RAMb, 0x40))
		return -1;
	save_flashram_infos(flash);
	if (wr_mem(f, flash, 24))
		return -1;
	if (wr_mem(f, dc_cart_eeprom(), DC_EEPROM_SIZE) ||
	    wr_mem(f, dc_cart_sram(), DC_SRAM_SIZE) ||
	    wr_mem(f, dc_cart_flashram(), DC_FLASH_SIZE) ||
	    wr_mem(f, dc_cart_mempak(), DC_MEMPAK_SIZE))
		return -1;
	{
		long tlb_at = ftell(f);

		if (tlb_at < 0 || TLBCache_fwrite(f))
			return -1;
		if (crc_on) {
			unsigned char buf[4096];
			long tlb_end = ftell(f);
			long left;

			if (tlb_end < tlb_at)
				return -1;
			if (fseek(f, tlb_at, SEEK_SET) != 0)
				return -1;
			left = tlb_end - tlb_at;
			while (left > 0) {
				size_t n = (size_t)left > sizeof(buf) ? sizeof(buf)
								     : (size_t)left;
				if (fread(buf, 1, n, f) != n)
					return -1;
				crc_state = crc32_update(crc_state, buf, n);
				left -= (long)n;
			}
		}
	}
	if (wr_cpu(f) || wr_events(f))
		return -1;
	crc_on = 0;
	if (wr_u32(f, crc_state))
		return -1;
	return 0;
}

static int file_crc_ok(FILE *f, long body_off)
{
	unsigned char buf[4096];
	long end, left;
	uint32_t got, want;
	size_t n;

	if (fseek(f, 0, SEEK_END) != 0)
		return -1;
	end = ftell(f);
	if (end < body_off + 4)
		return -1;
	left = end - body_off - 4;
	if (fseek(f, body_off, SEEK_SET) != 0)
		return -1;
	got = 0xffffffffu;
	while (left > 0) {
		n = (size_t)left > sizeof(buf) ? sizeof(buf) : (size_t)left;
		if (fread(buf, 1, n, f) != n)
			return -1;
		got = crc32_update(got, buf, n);
		left -= (long)n;
	}
	if (fread(&want, 4, 1, f) != 1)
		return -1;
	return got == want ? 0 : -1;
}

static int read_state(FILE *f)
{
	char magic[8];
	char flash[24];
	char name[SS_NAME_LEN], expect[SS_NAME_LEN];
	uint32_t ver = 0, rdram_bytes = 0, crc1 = 0;
	long body_off;

	crc_on = 0;
	if (rd_mem(f, magic, 8) || memcmp(magic, SS_MAGIC, 8) != 0) {
		snprintf(last_err, sizeof(last_err), "bad dump");
		return -1;
	}
	if (rd_mem(f, &ver, 4) || ver != SS_VERSION) {
		snprintf(last_err, sizeof(last_err), "bad dump");
		return -1;
	}
	if (rd_mem(f, &rdram_bytes, 4) || rdram_bytes != DC_N64_RDRAM_SIZE) {
		snprintf(last_err, sizeof(last_err), "bad dump");
		return -1;
	}
	if (rd_mem(f, name, SS_NAME_LEN) || rd_mem(f, &crc1, 4)) {
		snprintf(last_err, sizeof(last_err), "truncated");
		return -1;
	}
	cart_name(expect);
	if (memcmp(name, expect, SS_NAME_LEN) != 0 || crc1 != ROM_HEADER.CRC1) {
		snprintf(last_err, sizeof(last_err), "wrong ROM");
		return -1;
	}
	body_off = ftell(f);
	if (body_off < 0 || file_crc_ok(f, body_off) ||
	    fseek(f, body_off, SEEK_SET) != 0) {
		snprintf(last_err, sizeof(last_err), "truncated");
		return -1;
	}
	if (rd_mmio(f))
		goto bad_read;
	if (rd_mem(f, rdramb, DC_N64_RDRAM_SIZE) ||
	    rd_mem(f, SP_DMEMb, 0x1000) || rd_mem(f, SP_IMEMb, 0x1000) ||
	    rd_mem(f, PIF_RAMb, 0x40))
		goto bad_read;
	if (rd_mem(f, flash, 24))
		goto bad_read;
	load_flashram_infos(flash);
	if (rd_mem(f, dc_cart_eeprom(), DC_EEPROM_SIZE) ||
	    rd_mem(f, dc_cart_sram(), DC_SRAM_SIZE) ||
	    rd_mem(f, dc_cart_flashram(), DC_FLASH_SIZE) ||
	    rd_mem(f, dc_cart_mempak(), DC_MEMPAK_SIZE))
		goto bad_read;
	eepromWritten = buf_not_fill(dc_cart_eeprom(), DC_EEPROM_SIZE, 0xFF);
	sramWritten = buf_not_fill(dc_cart_sram(), DC_SRAM_SIZE, 0x00);
	flashramWritten = buf_not_fill(dc_cart_flashram(), DC_FLASH_SIZE, 0xFF);
	mempakWritten = TRUE;
	if (TLBCache_fread(f))
		goto bad_read;
	if (rd_cpu(f) || rd_events(f))
		goto bad_read;
	return 0;
bad_read:
	if (!last_err[0])
		snprintf(last_err, sizeof(last_err), "read failed");
	return -1;
}

void savestates_save(void)
{
	FILE *fp;
	const char *path = slot_path();
	char temporary[256];
	int failed;

	savestates_job &= ~SAVESTATE;
	last_ok = 0;
	last_err[0] = 0;
	if (!rdramb) {
		snprintf(last_err, sizeof(last_err), "no RDRAM");
		dc_log(DC_LOG_ERROR, "savestate: save slot %u: no RDRAM", slot);
		return;
	}
	if (snprintf(temporary,sizeof(temporary),"%s.tmp",path)>=(int)sizeof(temporary)) {
		snprintf(last_err,sizeof(last_err),"save path too long");
		return;
	}
	fp = fopen(temporary, "w+b");
	if (!fp) {
		snprintf(last_err, sizeof(last_err), "SD unavailable or full");
		dc_log(DC_LOG_ERROR, "savestate: save slot %u: cannot open %s",
		       slot, path);
		return;
	}
	failed=write_state(fp);
	if (ferror(fp) || fflush(fp)) failed=1;
	if (fclose(fp)) failed=1;
	if (failed) {
		remove(temporary);
		snprintf(last_err, sizeof(last_err), "write failed");
		dc_log(DC_LOG_ERROR, "savestate: save slot %u failed (%s)",
		       slot, path);
		return;
	}
	if (dc_storage_commit(temporary,path)) {
		remove(temporary);
		snprintf(last_err, sizeof(last_err), "replace failed; previous save kept");
		dc_log(DC_LOG_ERROR, "savestate: replace slot %u failed (%s)",
		       slot, path);
		return;
	}
	last_ok = 1;
	dc_log(DC_LOG_INFO, "savestate: saved slot %u (%s)", slot, path);
}

void savestates_load_path(const char *path)
{
	FILE *fp;

	savestates_job &= ~LOADSTATE;
	last_ok = 0;
	last_err[0] = 0;
	if (!rdramb) {
		snprintf(last_err, sizeof(last_err), "no RDRAM");
		dc_log(DC_LOG_ERROR, "savestate: load slot %u: no RDRAM", slot);
		return;
	}
	fp = fopen(path, "rb");
	if (!fp) {
		snprintf(last_err, sizeof(last_err), "missing");
		dc_log(DC_LOG_ERROR, "savestate: load slot %u: missing %s",
		       slot, path);
		return;
	}
	if (read_state(fp)) {
		fclose(fp);
		dc_log(DC_LOG_ERROR, "savestate: load slot %u failed (%s)%s%s",
		       slot, path, last_err[0] ? ": " : "", last_err);
		return;
	}
	fclose(fp);
	audio_dc_restore(ROM_HEADER.Country_code);
	last_ok = 1;
	dc_log(DC_LOG_INFO, "savestate: loaded slot %u (%s)", slot, path);
}

void savestates_load(void)
{
	savestates_load_path(slot_path());
}

int savestates_exists(int mode)
{
	FILE *fp;
	char magic[8];

	/* Even an unreadable or damaged file requires overwrite confirmation. */
	if (mode == SAVESTATE) {
		struct stat info;
		return stat(slot_path(), &info) == 0;
	}
	fp = fopen(slot_path(), "rb");
	if (!fp)
		return 0;
	if (fread(magic, 1, 8, fp) != 8 || memcmp(magic, SS_MAGIC, 8) != 0) {
		fclose(fp);
		return 0;
	}
	fclose(fp);
	return 1;
}

void savestates_select_slot(unsigned int s)
{
	if (s > 9)
		s = 9;
	slot = s;
}

void savestates_select_filename(void)
{
}

#ifdef DC_HOST_STUB
int savestates_selftest(void)
{
	int fails = 0;
    if(crc32_update(0xffffffffu,"123456789",9)!=0x340bc6d9u) {
        puts("savestate FAIL: CRC32 reference vector"); ++fails;
    }
	unsigned old_slot = slot;
	unsigned char old_byte, old_eep0, old_eep1, old_sram;
	BOOL old_ew, old_sw;
	unsigned long old_pc;
	long long old_r1;
	unsigned long old_vi;
	unsigned long old_dacrate = ai_register.ai_dacrate;
	const char *path;
	char stem[SS_STEM_LEN];

	if (!rdramb) {
		printf("savestate FAIL: RDRAM not initialised\n");
		return 1;
	}

	savestates_select_slot(9);
	path = slot_path();
	file_stem(stem, sizeof(stem));
	remove(path);

	if (!strstr(path, stem) || !strstr(path, ".st9") ||
	    strstr(path, "not64.st")) {
		printf("savestate FAIL: per-ROM path '%s' (stem '%s')\n",
		       path, stem);
		fails++;
	}

	old_byte = rdramb[0x200];
	old_pc = interp_addr;
	old_r1 = reg[1];
	old_vi = vi_register.vi_origin;
	old_eep0 = dc_eeprom_debug_get(0);
	old_eep1 = dc_eeprom_debug_get(1);
	old_sram = dc_cart_sram()[0];
	old_ew = eepromWritten;
	old_sw = sramWritten;

	rdramb[0x200] = 0xA5;
	interp_addr = 0xa4000040ul;
	reg[1] = 0x1111;
	vi_register.vi_origin = 0x00100000ul;
	dc_eeprom_debug_set(0, 0x3C);
	dc_eeprom_debug_set(1, 0xA5);
	dc_cart_sram()[0] = 0x5A;
	sramWritten = TRUE;
	ai_register.ai_dacrate = 1499;
	savestates_save();
	if (!last_ok || !savestates_exists(SAVESTATE)) {
		printf("savestate FAIL: did not write %s\n", path);
		fails++;
	}

	rdramb[0x200] = 0;
	interp_addr = 0;
	reg[1] = 0;
	vi_register.vi_origin = 0;
	init_eeprom();
	dc_cart_sram()[0] = 0;
	ai_register.ai_dacrate = 2199;
	aiDacrateChanged(SYSTEM_NTSC);
	ai_register.ai_dram_addr = 0;
	ai_register.ai_len = 8;
	aiLenChanged();
	if (audio_dc_buffered() != 8) ++fails;
	savestates_load();
	{
		unsigned int clock;
		switch (ROM_HEADER.Country_code & 0xff) {
		case 0x44: case 0x46: case 0x49: case 0x50:
		case 0x53: case 0x55: case 0x58: case 0x59:
			clock = 49656530; break;
		default: clock = 48681812; break;
		}
		if (audio_dc_buffered() || aiReadLength() ||
		    audio_dc_rate() != clock / 1500) {
			puts("savestate FAIL: audio queue/rate was not restored");
			++fails;
		}
	}
	if (!last_ok) {
		printf("savestate FAIL: load reported error\n");
		fails++;
	}
	if (rdramb[0x200] != 0xA5) {
		printf("savestate FAIL: RDRAM byte 0x%02x want 0xA5\n",
		       rdramb[0x200]);
		fails++;
	}
	if (interp_addr != 0xa4000040ul) {
		printf("savestate FAIL: PC=0x%lx want 0xa4000040\n", interp_addr);
		fails++;
	}
	if ((reg[1] & 0xffffffffu) != 0x1111u) {
		printf("savestate FAIL: r1=0x%llx want 0x1111\n",
		       (unsigned long long)reg[1]);
		fails++;
	}
	if (vi_register.vi_origin != 0x00100000ul) {
		printf("savestate FAIL: VI origin=0x%lx\n",
		       vi_register.vi_origin);
		fails++;
	}
	if (dc_eeprom_debug_get(0) != 0x3C || dc_eeprom_debug_get(1) != 0xA5) {
		printf("savestate FAIL: EEPROM %02x %02x want 3c a5\n",
		       dc_eeprom_debug_get(0), dc_eeprom_debug_get(1));
		fails++;
	}
	if (dc_cart_sram()[0] != 0x5A) {
		printf("savestate FAIL: SRAM 0x%02x want 0x5A\n",
		       dc_cart_sram()[0]);
		fails++;
	}
	if (!eepromWritten || !sramWritten) {
		printf("savestate FAIL: dirty cart saves not marked written\n");
		fails++;
	}

	remove(path);
	if (savestates_exists(SAVESTATE)) {
		printf("savestate FAIL: %s still present after unlink\n", path);
		fails++;
	}

	savestates_load();
	if (last_ok || strcmp(last_err, "missing") != 0) {
		printf("savestate FAIL: missing dump err='%s'\n", last_err);
		fails++;
	}

	{
		FILE *bogus = fopen(path, "wb");
		unsigned char old;

		if (bogus) {
			fwrite("NOPEFILE", 8, 1, bogus);
			fclose(bogus);
		}
		if (!savestates_exists(SAVESTATE) || savestates_exists(LOADSTATE)) {
			printf("savestate FAIL: garbage file not reported as present but unloadable\n");
			fails++;
		}
		savestates_load();
		if (last_ok || strcmp(last_err, "bad dump") != 0) {
			printf("savestate FAIL: garbage err='%s'\n", last_err);
			fails++;
		}
		remove(path);

		rdramb[0x200] = 0xA5;
		interp_addr = 0xa4000040ul;
		reg[1] = 0x1111;
		vi_register.vi_origin = 0x00100000ul;
		dc_eeprom_debug_set(0, 0x3C);
		savestates_save();
		old = rdramb[0x200];
		{
			FILE *patch = fopen(path, "r+b");
			char other[SS_NAME_LEN];

			memset(other, 0, sizeof(other));
			strncpy(other, "OTHER ROM", sizeof(other) - 1);
			if (!patch || fseek(patch, 16, SEEK_SET) != 0 ||
			    fwrite(other, 1, SS_NAME_LEN, patch) != SS_NAME_LEN) {
				printf("savestate FAIL: could not patch dump header\n");
				fails++;
			}
			if (patch)
				fclose(patch);
			rdramb[0x200] = 0x11;
			savestates_load();
			if (last_ok) {
				printf("savestate FAIL: loaded dump from another ROM name\n");
				fails++;
			}
			if (strcmp(last_err, "wrong ROM") != 0) {
				printf("savestate FAIL: wrong-ROM err='%s'\n", last_err);
				fails++;
			}
			if (rdramb[0x200] != 0x11) {
				printf("savestate FAIL: rejected load still mutated RDRAM\n");
				fails++;
			}
		}
		remove(path);
		rdramb[0x200] = old;
		savestates_save();
		{
			FILE *cut = fopen(path, "r+b");

			if (cut) {
				if (ftruncate(fileno(cut), 64) != 0)
					printf("savestate WARN: ftruncate failed\n");
				fclose(cut);
			}
			rdramb[0x200] = old;
			savestates_load();
			if (last_ok) {
				printf("savestate FAIL: truncated dump loaded\n");
				fails++;
			}
			if (strcmp(last_err, "truncated") != 0) {
				printf("savestate FAIL: truncated err='%s'\n", last_err);
				fails++;
			}
			if (rdramb[0x200] != old) {
				printf("savestate FAIL: truncated load mutated RDRAM\n");
				fails++;
			}
		}
		remove(path);
		rdramb[0x200] = old;
	}

	rdramb[0x200] = old_byte;
	interp_addr = old_pc;
	reg[1] = old_r1;
	vi_register.vi_origin = old_vi;
	dc_cart_eeprom()[0] = old_eep0;
	dc_cart_eeprom()[1] = old_eep1;
	dc_cart_sram()[0] = old_sram;
	eepromWritten = old_ew;
	sramWritten = old_sw;
	savestates_select_slot(old_slot);

	printf("savestate selftest: %s (%d failure(s))\n",
	       fails ? "FAIL" : "PASS", fails);
	ai_register.ai_dacrate = old_dacrate;
	audio_dc_restore(ROM_HEADER.Country_code);
	return fails;
}
#endif
