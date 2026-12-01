/*
 * sweetlog pull for the fuxi loader: read the last blocks of the userdata
 * partition (where the kernel's persistent console log lives) and hand them
 * to the monitor over a control request.
 *
 * Read-only: this file has no SCSI WRITE. The transfer request list is taken
 * over only after the host confirms it kept our base address, the same rule
 * shim/ufs.c uses.
 */
#include <stdint.h>
#include <stddef.h>

#define UFS_BASE        0x01d84000UL
#define REG_CAP         0x00
#define REG_IS          0x20
#define REG_HCS         0x30
#define REG_HCE         0x34
#define REG_UTRLBA      0x50
#define REG_UTRLBAU     0x54
#define REG_UTRLDBR     0x58
#define REG_UTRLCLR     0x5c
#define REG_UTRLRSR     0x60

#define HCS_DP          (1u << 0)
#define HCS_UTRLRDY     (1u << 1)

#define BLOCK           4096u
/* The kernel writes its console ring into the last 1025 blocks (4 MiB + 4 KiB). */
#define LOG_BLOCKS      1025u

typedef unsigned long long u64;
typedef unsigned int u32;
typedef unsigned char u8;

static inline u32 ufs_rd(u32 off) { return *(volatile u32 *)(UFS_BASE + off); }
static inline void ufs_wr(u32 off, u32 v) { *(volatile u32 *)(UFS_BASE + off) = v; }

struct utrd {
	u32 dw0, dw1, dw2, dw3;
	u32 ucdba, ucdbau, resp, prdt;
};

struct ucd {
	u8 cmd[512];
	u8 resp[512];
	struct { u32 addr_lo, addr_hi, rsvd, dbc; } prdt[1];
};

/*
 * All buffers come from the caller: the loader image has a hard size limit
 * (ABL answers Load Error once it grows), so this file must not add .bss.
 * Layout inside the 6 KiB scratch: utrl 32B, ucd 1 KiB, block 4 KiB.
 */
static u8 *scratch;             /* 6 KiB, 1 KiB aligned from the caller */
#define utrl ((struct utrd *)scratch)
static struct ucd *ucdp;
static u8 *iobuf;

static int ready;
static u32 log_lba;             /* first block of the dumped window, 4K units */

static void zero(void *p, unsigned n)
{
	u8 *b = p;
	while (n--) *b++ = 0;
}

static u32 ticks(void)
{
	u64 v;
	__asm__ volatile("mrs %0, cntpct_el0" : "=r"(v));
	return (u32)v;
}


static u32 scsi_read(const u8 *cdb, unsigned cdb_len, void *buf, u32 len)
{
	struct ucd *ucd = ucdp;
	zero(&utrl[0], sizeof(utrl[0]));
	zero(ucd, sizeof(*ucd));

	ucd->cmd[0] = 0x01;                       /* COMMAND UPIU */
	ucd->cmd[1] = len ? 0x40 : 0x00;          /* data in */
	ucd->cmd[2] = 0;                          /* LUN 0 */
	ucd->cmd[3] = 1;                          /* task tag */
	ucd->cmd[12] = (u8)(len >> 24);
	ucd->cmd[13] = (u8)(len >> 16);
	ucd->cmd[14] = (u8)(len >> 8);
	ucd->cmd[15] = (u8)len;
	for (unsigned i = 0; i < cdb_len; i++)
		ucd->cmd[16 + i] = cdb[i];

	u64 ucd_pa = (u64)(uintptr_t)ucd;
	utrl[0].dw0 = (1u << 28) | ((len ? 2u : 0u) << 25) | (1u << 24);
	utrl[0].dw2 = 0x0f;                      /* OCS invalid until updated */
	utrl[0].ucdba = (u32)ucd_pa;
	utrl[0].ucdbau = (u32)(ucd_pa >> 32);
	utrl[0].resp = (512u / 4) << 16 | (512u / 4);
	if (len) {
		u64 buf_pa = (u64)(uintptr_t)buf;
		ucd->prdt[0].addr_lo = (u32)buf_pa;
		ucd->prdt[0].addr_hi = (u32)(buf_pa >> 32);
		ucd->prdt[0].dbc = len - 1;
		utrl[0].prdt = (1024u / 4) << 16 | 1;
	}
	__asm__ volatile("dsb sy" ::: "memory");

	ufs_wr(REG_UTRLDBR, 1);
	u32 start = ticks();
	while (ufs_rd(REG_UTRLDBR) & 1) {
		if (ticks() - start > 19200000u) {   /* ~1 s */
			ufs_wr(REG_UTRLCLR, ~1u);
			return 1;
		}
	}
	__asm__ volatile("dsb sy" ::: "memory");
	if (utrl[0].dw2 & 0xff)
		return 2;
	if (ucd->resp[0] != 0x21)
		return 3;
	return ucd->resp[7] ? 4 : 0;
}

static u32 read_blocks(u32 lba, u32 count, void *buf)
{
	u8 cdb[10] = { 0x28, 0, (u8)(lba >> 24), (u8)(lba >> 16), (u8)(lba >> 8), (u8)lba,
	               0, (u8)(count >> 8), (u8)count, 0 };
	return scsi_read(cdb, sizeof(cdb), buf, count * BLOCK);
}

/* The first command after the bootloader may report a unit attention. */
static u32 tur(void)
{
	static const u8 cmd[6] = { 0x00 };
	u32 rc = 1;
	for (int i = 0; i < 8; i++) {
		rc = scsi_read(cmd, sizeof(cmd), 0, 0);
		if (!rc)
			return 0;
		for (volatile u32 d = 0; d < 200000; d++)
			;
	}
	return rc;
}

static u64 le64(const u8 *p)
{
	u64 v = 0;
	for (int i = 7; i >= 0; i--)
		v = v << 8 | p[i];
	return v;
}

static u32 le32(const u8 *p)
{
	return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24;
}

/*
 * Find the userdata partition in the GPT and point log_lba at the last
 * LOG_BLOCKS blocks of it. GPT offsets are 512-byte sectors, the device is
 * addressed in 4 KiB blocks.
 */
static int locate(void)
{
	u8 *hdr = iobuf;                    /* the block buffer is free until the scan */

	if (read_blocks(0, 1, hdr))
		return 1;
	if (hdr[512] != 'E' || hdr[513] != 'F' || hdr[514] != 'I' || hdr[515] != ' ')
		return 2;                        /* not a GPT */

	u64 ent_lba512 = le64(hdr + 512 + 72);
	u32 nent = le32(hdr + 512 + 80);
	u32 esz = le32(hdr + 512 + 84);
	if (esz != 128 || !nent || nent > 128)
		return 3;

	u32 first_block = (u32)(ent_lba512 / (BLOCK / 512));
	/* Scan the entry array a block at a time: the loader image has no room
	 * for a 16 KiB table (the ADRP window is already tight). */
	for (u32 e = 0; e < nent; ) {
		if (read_blocks(first_block + e / 32, 1, iobuf))
			return 5;
		for (u32 k = 0; k < 32 && e < nent; k++, e++) {
			const u8 *p = iobuf + k * esz;
			if (!le64(p + 32))
				continue;
			char name[17];
			for (int c = 0; c < 16; c++) {
				u8 ch = p[56 + 2 * c];
				name[c] = (ch >= 32 && ch < 127) ? (char)ch : 0;
				if (!ch) break;
			}
			name[16] = 0;
			/* ios-root was renamed back to userdata; accept both. */
			const char *want1 = "userdata", *want2 = "ios-root";
			int m1 = 1, m2 = 1;
			for (int c = 0; c < 17; c++) {
				if (name[c] != want1[c]) m1 = 0;
				if (name[c] != want2[c]) m2 = 0;
				if (!name[c]) break;
			}
			if (!m1 && !m2)
				continue;
			u64 first512 = le64(p + 32), last512 = le64(p + 40);
			u32 first4k = (u32)(first512 / (BLOCK / 512));
			u32 count4k = (u32)((last512 - first512 + 1) / (BLOCK / 512));
			if (count4k <= LOG_BLOCKS)
				return 6;
			log_lba = first4k + count4k - LOG_BLOCKS;
			return 0;
		}
	}
	return 7;
}

static int bring_up(void)
{
	u32 hce = ufs_rd(REG_HCE), hcs = ufs_rd(REG_HCS);
	if (!(hce & 1) || !(hcs & HCS_DP) || !(hcs & HCS_UTRLRDY))
		return 1;
	if (ufs_rd(REG_UTRLDBR))
		return 2;

	ufs_wr(REG_UTRLRSR, 0);
	u64 list = (u64)(uintptr_t)utrl;
	ufs_wr(REG_UTRLBA, (u32)list);
	ufs_wr(REG_UTRLBAU, (u32)(list >> 32));
	ufs_wr(REG_UTRLRSR, 1);
	if (ufs_rd(REG_UTRLBAU) != (u32)(list >> 32) || !(ufs_rd(REG_UTRLRSR) & 1))
		return 3;
	return 0;
}

/*
 * Chunk access for the monitor: index 0 initialises and returns the first
 * block of the window, later indexes return the following blocks.
 * Returns a pointer to BLOCK bytes, or NULL if the source is unavailable;
 * *status receives 0 on success or the failing step (1..9) for the host log.
 */
const void *ufslog_block(u32 index, u32 *status)
{
	if (!ready) {
		int rc = bring_up();
		if (rc) { *status = (u32)rc; return NULL; }
		rc = (int)tur();
		if (rc) { *status = 30u + (u32)rc; return NULL; }
		rc = locate();
		if (rc) { *status = 40u + (u32)rc; return NULL; }
		ready = 1;
	}
	if (index >= LOG_BLOCKS) { *status = 20; return NULL; }
	if (read_blocks(log_lba + index, 1, iobuf)) { *status = 21; return NULL; }
	*status = 0;
	return iobuf;
}

u32 ufslog_first_lba(void) { return log_lba; }

/* Caller supplies ~6 KiB of physically contiguous, identity-mapped scratch. */
void ufslog_set_scratch(void *base)
{
	scratch = base;
	ucdp = (struct ucd *)(scratch + 0x400);
	iobuf = scratch + 0x800;
}
