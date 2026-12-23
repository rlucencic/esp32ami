/*
 * Amiga 3000 SuperDMAC + Western Digital WD33C93A SCSI controller ($00DD0000).
 *
 * DH0: and DH1: (gayle.c's hd_image(0..1)) are exposed as SCSI IDs 0 and 1
 * through esp32emu's scsi_target_t, a tape drive (amiga_tape_insert(): a
 * SIMH .tap image, Amix's installation tape) as ID 4 while a tape is in
 * it, where an A3070 sits and Amix's /dev/rmt/4 looks. Host adapter ID is 7 (default in A3000
 * battmem). Interrupts go to Paula's level 2 (INT_PORTS) when CNTR.INTEN is set.
 */
#include <stdio.h>
#include <string.h>
#include "amiga_internal.h"

#ifdef AMI_32BIT
#include "scsi.h"

#define SD_IDS          8           /* SCSI IDs 0-7 (7 the adapter's) */
#define TAPE_ID         4

/* SuperDMAC CNTR bits (at $DD000B) */
#define CNTR_TCEN       0x0001
#define CNTR_PREST      0x0002
#define CNTR_INTEN      0x0004
#define CNTR_DDIR       0x0008      /* 0: SCSI->RAM, 1: RAM->SCSI */
#define CNTR_PDMD       0x0010

/* SuperDMAC ISTR bits (at $DD001F) */
#define ISTR_FE         0x0001      /* FIFO empty */
#define ISTR_FF         0x0002      /* FIFO full */
#define ISTR_INT_P      0x0010      /* Peripheral interrupt (WD33C93A INT) */
#define ISTR_E_INT      0x0020      /* End-of-process interrupt */
#define ISTR_INTS       0x0040      /* Interrupt status (INT_P | E_INT) */
#define ISTR_INT_F      0x0080      /* Interrupt follow (INTS && INTEN) */

/* WD33C93A register indices */
enum {
    WD_OWN_ID       = 0x00,
    WD_CONTROL      = 0x01,
    WD_TIMEOUT      = 0x02,
    WD_CDB_0        = 0x03,
    WD_TARGET_LUN   = 0x0F,
    WD_CMD_PHASE    = 0x10,
    WD_SYNC_XFER    = 0x11,
    WD_TC_HI        = 0x12,
    WD_TC_MID       = 0x13,
    WD_TC_LO        = 0x14,
    WD_DEST_ID      = 0x15,
    WD_SRC_ID       = 0x16,
    WD_SCSI_STATUS  = 0x17,
    WD_CMD          = 0x18,
    WD_DATA         = 0x19,
    WD_QUEUE_TAG    = 0x1A,
    WD_AUX_STATUS   = 0x1F,
};

/* WD33C93A Auxiliary Status bits */
#define ASR_DBR         0x01
#define ASR_PE          0x02
#define ASR_CIP         0x10
#define ASR_BSY         0x20
#define ASR_LCI         0x40
#define ASR_INT         0x80

/* WD33C93A Control bits */
#define CTL_DMA         0x80
#define CTL_EDI         0x08        /* Ending Disconnect Interrupt: no 85h after a 16h */

/* WD33C93A Commands */
#define CMD_RESET               0x00
#define CMD_ABORT               0x01
#define CMD_ASSERT_ATN          0x02
#define CMD_NEGATE_ACK          0x03
#define CMD_DISCONNECT          0x04
#define CMD_RESELECT            0x05
#define CMD_SEL_ATN             0x06
#define CMD_SEL                 0x07
#define CMD_SEL_ATN_XFER        0x08
#define CMD_SEL_XFER            0x09
#define CMD_RESEL_RECV          0x0A
#define CMD_RESEL_SEND          0x0B
#define CMD_WAIT_SEL_RECV       0x0C
#define CMD_SEND_STATUS         0x10
#define CMD_SEND_CMD            0x11
#define CMD_SEND_DATA           0x12
#define CMD_SEND_MSG            0x13
#define CMD_XFER_INFO           0x20
#define CMD_XFER_PAD            0x21

/* SCSI phase encoding in WD33C93A status codes (bits 2-0) */
#define PH_DATA_OUT     0
#define PH_DATA_IN      1
#define PH_CMD          2
#define PH_STATUS       3
#define PH_MSG_OUT      6
#define PH_MSG_IN       7

static struct {
    /* SuperDMAC */
    uint16_t dawr;
    uint32_t wtc;
    uint16_t cntr;
    uint32_t acr;
    bool dma_active;
    bool eop;

    /* WD33C93A */
    uint8_t addr;
    uint8_t reg[32];
    uint8_t asr;
    int target_id;                  /* currently selected target (0..6), or -1 */
    bool pio_active;                /* PIO Transfer Info in progress */
    bool pio_sbt;                   /* single-byte transfer */
    bool ack_held;                  /* paused after MSG_IN waiting for NEGATE_ACK */
    uint8_t pio_cdb[16];
    int pio_cdb_pos;
    int irq_delay;                  /* lines before raising ASR_INT (0: immediate) */
    uint8_t pending_status;
    bool irq_pending;

    scsi_target_t targets[SD_IDS];  /* by SCSI ID */
    int target_idx[AMIGA_HARD_DISKS];
} s_sd;

/* The tape in the drive at ID 4: kept over a machine's reset, as a disk is */
static struct {
    FILE *f;
    uint64_t bytes;
    char path[512];
} s_tape;

static bool scsi_disk_read(void *ctx, uint64_t offset, void *buf, uint32_t bytes)
{
    int id = *(int *)ctx;
    hdf_t *h = hd_image(id);
    if (!h || (offset & 511) || (bytes & 511)) {
        return false;
    }
    uint32_t lba = (uint32_t)(offset >> 9);
    int count = (int)(bytes >> 9);
    hd_activity(id, (uint32_t)count, false);
    return hdf_io(h, lba, count, (uint8_t *)buf, false);
}

static bool scsi_disk_write(void *ctx, uint64_t offset, const void *buf, uint32_t bytes)
{
    int id = *(int *)ctx;
    hdf_t *h = hd_image(id);
    if (!h || (offset & 511) || (bytes & 511)) {
        return false;
    }
    uint32_t lba = (uint32_t)(offset >> 9);
    int count = (int)(bytes >> 9);
    hd_activity(id, (uint32_t)count, true);
    return hdf_io(h, lba, count, (uint8_t *)buf, true);
}

static void sync_target(int n)
{
    if (n < 0 || n >= AMIGA_HARD_DISKS) {
        return;
    }
    s_sd.target_idx[n] = n;
    scsi_target_t *t = &s_sd.targets[n];
    hdf_t *h = hd_image(n);
    if (!h) {
        scsi_init(t);
        return;
    }
    scsi_drive_t drv = {
        .type = SCSI_DISK,
        .vendor = "COMMODOR",
        .product = "A3000 SCSI DISK ",
        .revision = "1.0 ",
        .block = 512,
        .ansi = 2,
    };
    scsi_io_t io = {
        .read = scsi_disk_read,
        .write = scsi_disk_write,
        .ctx = &s_sd.target_idx[n],
    };
    scsi_init(t);
    scsi_attach(t, &drv);
    scsi_medium(t, &io, (uint64_t)h->blocks * 512u, h->read_only);
}

void sdmac_disk_changed(int n)
{
    sync_target(n);
}

static bool tape_read(void *ctx, uint64_t offset, void *buf, uint32_t bytes)
{
    (void)ctx;
    return s_tape.f && fseeko(s_tape.f, (off_t)offset, SEEK_SET) == 0 && fread(buf, 1, bytes, s_tape.f) == bytes;
}

/* The tape drive at ID 4 (an Archive Viper 150, the A3070's), on the bus
 * while a tape is in it: a stock A3000 has none, and Kickstart's
 * scsi.device takes memory for each unit it finds (the a3000 smoke test's
 * avail figures). Attached afresh, so rewound, at each insert and reset.
 */
static void sync_tape(void)
{
    scsi_target_t *t = &s_sd.targets[TAPE_ID];
    scsi_init(t);
    if (!s_tape.f) {
        return;
    }
    scsi_drive_t drv = {
        .type = SCSI_TAPE,
        .vendor = "ARCHIVE ",
        .product = "VIPER 150  21247",
        .revision = "-005",
        .block = 512,
        .ansi = 1,
    };
    scsi_attach(t, &drv);
    scsi_io_t io = { .read = tape_read, .write = NULL, .ctx = NULL };
    scsi_medium(t, &io, s_tape.bytes, true);
}

bool amiga_tape_insert(const char *path)
{
    if (!sdmac_present()) {
        return false;               /* (the A3000's SCSI only) */
    }
    FILE *f = fopen(path, "rb");
    if (!f || fseeko(f, 0, SEEK_END) != 0) {
        if (f) {
            fclose(f);
        }
        return false;
    }
    if (s_tape.f) {
        fclose(s_tape.f);
    }
    s_tape.f = f;
    s_tape.bytes = (uint64_t)ftello(f);
    snprintf(s_tape.path, sizeof(s_tape.path), "%s", path);
    sync_tape();
    return true;
}

void amiga_tape_eject(void)
{
    if (s_tape.f) {
        fclose(s_tape.f);
        s_tape.f = NULL;
        s_tape.path[0] = 0;
        sync_tape();
    }
}

const char *amiga_tape_path(void)
{
    return s_tape.f ? s_tape.path : NULL;
}

uint32_t amiga_tape_reads(void)
{
    return s_sd.targets[TAPE_ID].reads;
}

bool sdmac_present(void)
{
    return ami.model == AMIGA_A3000;
}

bool sdmac_irq(void)
{
    if (!sdmac_present() || !(s_sd.cntr & CNTR_INTEN)) {
        return false;
    }
    return ((s_sd.asr & ASR_INT) != 0) || s_sd.eop;
}

static void update_irq(void)
{
    if (sdmac_irq()) {
        ami_set_intreq(INT_PORTS);
    }
}

static void wd_raise(uint8_t status)
{
    s_sd.reg[WD_SCSI_STATUS] = status;
    s_sd.asr = (uint8_t)((s_sd.asr & ~(ASR_BSY | ASR_CIP | ASR_DBR)) | ASR_INT);
    s_sd.pio_active = false;
    update_irq();
}

static uint32_t wd_get_tc(void)
{
    return ((uint32_t)s_sd.reg[WD_TC_HI] << 16) |
           ((uint32_t)s_sd.reg[WD_TC_MID] << 8) |
           s_sd.reg[WD_TC_LO];
}

static void wd_set_tc(uint32_t tc)
{
    s_sd.reg[WD_TC_HI] = (uint8_t)(tc >> 16);
    s_sd.reg[WD_TC_MID] = (uint8_t)(tc >> 8);
    s_sd.reg[WD_TC_LO] = (uint8_t)tc;
}

static int wd_phase_code(scsi_phase_t ph)
{
    switch (ph) {
    case SCSI_PHASE_DATA_OUT: return PH_DATA_OUT;
    case SCSI_PHASE_DATA_IN:  return PH_DATA_IN;
    case SCSI_PHASE_COMMAND:  return PH_CMD;
    case SCSI_PHASE_STATUS:   return PH_STATUS;
    case SCSI_PHASE_MSG_OUT:  return PH_MSG_OUT;
    case SCSI_PHASE_MSG_IN:   return PH_MSG_IN;
    default:                  return -1;
    }
}

static scsi_target_t *current_target(void)
{
    if (s_sd.target_id < 0 || s_sd.target_id >= SD_IDS) {
        return NULL;
    }
    scsi_target_t *t = &s_sd.targets[s_sd.target_id];
    return scsi_present(t) ? t : NULL;
}

static void wd_release_bus(void)
{
    scsi_target_t *t = current_target();
    if (t) {
        scsi_release(t);
    }
    s_sd.target_id = -1;
    s_sd.pio_active = false;
    s_sd.ack_held = false;
}

/* DMA data transfer between scsi_target_t and Amiga RAM at s_sd.acr */
static void wd_do_dma(scsi_target_t *t)
{
    uint8_t buf[512];
    uint32_t tc = wd_get_tc();
    while (tc > 0 && (t->phase == SCSI_PHASE_DATA_IN || t->phase == SCSI_PHASE_DATA_OUT)) {
        uint32_t chunk = tc < sizeof(buf) ? tc : (uint32_t)sizeof(buf);
        if (t->phase == SCSI_PHASE_DATA_IN) {
            uint32_t got = scsi_data_in(t, buf, chunk);
            if (got == 0) {
                break;
            }
            mem_copy_to(s_sd.acr, buf, got);
            s_sd.acr += got;
            tc -= got;
        } else {
            uint32_t left = scsi_data_left(t);
            if (left == 0) {
                break;
            }
            if (chunk > left) {
                chunk = left;
            }
            mem_copy_from(buf, s_sd.acr, chunk);
            uint32_t put = scsi_data_out(t, buf, chunk);
            s_sd.acr += put;
            tc -= put;
            if (put == 0) {
                break;
            }
        }
    }
    wd_set_tc(tc);
}

static void wd_finish_sat(scsi_target_t *t)
{
    if (t->phase == SCSI_PHASE_STATUS) {
        s_sd.reg[WD_TARGET_LUN] = scsi_status(t);
        s_sd.reg[WD_CMD_PHASE] = 0x41;
    }
    if (t->phase == SCSI_PHASE_MSG_IN) {
        (void)scsi_message_in(t);
        s_sd.reg[WD_CMD_PHASE] = 0x60;
        s_sd.target_id = -1;
        wd_raise(0x16);             /* Select-and-Transfer complete */
        return;
    }
    int ph = wd_phase_code(t->phase);
    if (ph >= 0) {
        wd_raise((uint8_t)(0x48 | ph));
    } else {
        s_sd.target_id = -1;
        wd_raise(0x85);             /* unexpected disconnect */
    }
}

static void wd_cmd_select_and_transfer(bool with_atn)
{
    int id = s_sd.reg[WD_DEST_ID] & 7;
    if (id >= SD_IDS || !scsi_present(&s_sd.targets[id])) {
        s_sd.reg[WD_CMD_PHASE] = 0x00;
        wd_raise(0x42);             /* selection timeout */
        return;
    }
    scsi_target_t *t = &s_sd.targets[id];
    /* If already selected on this target (resuming SAT from CMD_PHASE), skip re-selection */
    if (s_sd.target_id != id || t->phase == SCSI_PHASE_FREE) {
        s_sd.target_id = id;
        if (!scsi_select(t, with_atn)) {
            s_sd.target_id = -1;
            s_sd.reg[WD_CMD_PHASE] = 0x00;
            wd_raise(0x42);
            return;
        }
        s_sd.reg[WD_CMD_PHASE] = 0x10;
    }
    if (t->phase == SCSI_PHASE_MSG_OUT) {
        uint8_t lun = s_sd.reg[WD_TARGET_LUN] & 7;
        scsi_message_out(t, (uint8_t)(0x80 | lun));
    }
    if (t->phase == SCSI_PHASE_COMMAND) {
        uint8_t *cdb = &s_sd.reg[WD_CDB_0];
        int len = scsi_cdb_length(cdb[0]);
        if (len <= 0) {
            len = 6;
        }
        scsi_command(t, cdb, len);
        s_sd.reg[WD_CMD_PHASE] = 0x20;
    }
    if (t->phase == SCSI_PHASE_DATA_IN || t->phase == SCSI_PHASE_DATA_OUT) {
        s_sd.reg[WD_CMD_PHASE] = 0x30;
        if (s_sd.reg[WD_CONTROL] & CTL_DMA) {
            wd_do_dma(t);
            if (t->phase == SCSI_PHASE_DATA_IN || t->phase == SCSI_PHASE_DATA_OUT) {
                /* TC exhausted while more data remains */
                wd_raise((uint8_t)(0x18 | wd_phase_code(t->phase)));
                return;
            }
        } else {
            /* PIO Select-and-Transfer: signal DBR for host to read/write DATA */
            s_sd.pio_active = true;
            s_sd.pio_sbt = false;
            s_sd.asr |= ASR_DBR | ASR_BSY;
            return;
        }
    }
    wd_finish_sat(t);
}

static void wd_cmd_transfer_info(bool sbt)
{
    scsi_target_t *t = current_target();
    if (!t || t->phase == SCSI_PHASE_FREE) {
        wd_raise(0x85);
        return;
    }
    if (t->phase == SCSI_PHASE_DATA_IN || t->phase == SCSI_PHASE_DATA_OUT) {
        if ((s_sd.reg[WD_CONTROL] & CTL_DMA) && !sbt) {
            wd_do_dma(t);
            int ph = wd_phase_code(t->phase);
            if (ph >= 0) {
                wd_raise((uint8_t)(0x18 | ph));
            } else {
                s_sd.target_id = -1;
                wd_raise(0x85);
            }
            return;
        }
        s_sd.pio_active = true;
        s_sd.pio_sbt = sbt;
        s_sd.asr |= ASR_DBR | ASR_BSY;
        return;
    }
    if (t->phase == SCSI_PHASE_STATUS || t->phase == SCSI_PHASE_MSG_IN ||
        t->phase == SCSI_PHASE_MSG_OUT || t->phase == SCSI_PHASE_COMMAND) {
        s_sd.pio_active = true;
        s_sd.pio_sbt = sbt;
        if (t->phase == SCSI_PHASE_COMMAND) {
            s_sd.pio_cdb_pos = 0;
        }
        s_sd.asr |= ASR_DBR | ASR_BSY;
        return;
    }
    wd_raise(0x85);
}

static uint8_t wd_pio_read(void)
{
    scsi_target_t *t = current_target();
    if (!t || !s_sd.pio_active) {
        return 0;
    }
    uint8_t v = 0;
    if (t->phase == SCSI_PHASE_DATA_IN) {
        uint32_t tc = wd_get_tc();
        if (scsi_data_in(t, &v, 1) == 1 && tc > 0) {
            tc--;
            wd_set_tc(tc);
        }
        if (s_sd.pio_sbt || tc == 0 || t->phase != SCSI_PHASE_DATA_IN) {
            if (s_sd.reg[WD_CMD] == CMD_SEL_ATN_XFER || s_sd.reg[WD_CMD] == CMD_SEL_XFER) {
                if (t->phase == SCSI_PHASE_STATUS || t->phase == SCSI_PHASE_MSG_IN) {
                    wd_finish_sat(t);
                    return v;
                }
            }
            int ph = wd_phase_code(t->phase);
            uint8_t base = (tc > 0 && !s_sd.pio_sbt && t->phase != SCSI_PHASE_DATA_IN) ? 0x48 : 0x18;
            wd_raise(ph >= 0 ? (uint8_t)(base | ph) : 0x85);
        }
        return v;
    }
    if (t->phase == SCSI_PHASE_STATUS) {
        v = scsi_status(t);
        int ph = wd_phase_code(t->phase);
        wd_raise(ph >= 0 ? (uint8_t)(0x18 | ph) : 0x85);
        return v;
    }
    if (t->phase == SCSI_PHASE_MSG_IN) {
        v = scsi_message_in(t);
        s_sd.ack_held = true;
        wd_raise(0x20);             /* paused with ACK asserted */
        return v;
    }
    return 0;
}

static void wd_pio_write(uint8_t v)
{
    scsi_target_t *t = current_target();
    if (!t || !s_sd.pio_active) {
        return;
    }
    if (t->phase == SCSI_PHASE_MSG_OUT) {
        scsi_message_out(t, v);
        int ph = wd_phase_code(t->phase);
        wd_raise(ph >= 0 ? (uint8_t)(0x18 | ph) : 0x85);
        return;
    }
    if (t->phase == SCSI_PHASE_COMMAND) {
        if (s_sd.pio_cdb_pos < (int)sizeof(s_sd.pio_cdb)) {
            s_sd.pio_cdb[s_sd.pio_cdb_pos++] = v;
        }
        int need = scsi_cdb_length(s_sd.pio_cdb[0]);
        if (need <= 0) {
            need = 6;
        }
        uint32_t tc = wd_get_tc();
        if (tc > 0) {
            tc--;
            wd_set_tc(tc);
        }
        if (s_sd.pio_cdb_pos >= need || s_sd.pio_sbt || tc == 0) {
            scsi_command(t, s_sd.pio_cdb, s_sd.pio_cdb_pos);
            int ph = wd_phase_code(t->phase);
            uint8_t base = (tc > 0 && !s_sd.pio_sbt && t->phase != SCSI_PHASE_DATA_IN) ? 0x48 : 0x18;
            wd_raise(ph >= 0 ? (uint8_t)(base | ph) : 0x85);
        }
        return;
    }
    if (t->phase == SCSI_PHASE_DATA_OUT) {
        uint32_t tc = wd_get_tc();
        if (scsi_data_out(t, &v, 1) == 1 && tc > 0) {
            tc--;
            wd_set_tc(tc);
        }
        if (s_sd.pio_sbt || tc == 0 || t->phase != SCSI_PHASE_DATA_OUT) {
            if (s_sd.reg[WD_CMD] == CMD_SEL_ATN_XFER || s_sd.reg[WD_CMD] == CMD_SEL_XFER) {
                if (t->phase == SCSI_PHASE_STATUS || t->phase == SCSI_PHASE_MSG_IN) {
                    wd_finish_sat(t);
                    return;
                }
            }
            int ph = wd_phase_code(t->phase);
            uint8_t base = (tc > 0 && !s_sd.pio_sbt && t->phase != SCSI_PHASE_DATA_IN) ? 0x48 : 0x18;
            wd_raise(ph >= 0 ? (uint8_t)(base | ph) : 0x85);
        }
    }
}

static void wd_exec_cmd(uint8_t cmd)
{
    bool sbt = (cmd & 0x80) != 0;
    uint8_t op = cmd & 0x7F;
    s_sd.reg[WD_CMD] = op;
    switch (op) {
    case CMD_RESET:
        /* (the chip's own reset: the SCSI bus's RST is another line, the
         * targets keep their state; they took this as a bus reset until
         * 2026-12-22, and Amix's first read after it got UNIT ATTENTION)
         */
        wd_release_bus();
        wd_raise((s_sd.reg[WD_OWN_ID] & 0x08) ? 0x01 : 0x00);
        break;
    case CMD_ABORT:
        wd_release_bus();
        wd_raise(0x85);
        break;
    case CMD_ASSERT_ATN: {
        scsi_target_t *t = current_target();
        if (t) {
            scsi_attention(t, true);
        }
        break;
    }
    case CMD_NEGATE_ACK:
        if (s_sd.ack_held) {
            s_sd.ack_held = false;
            scsi_target_t *t = current_target();
            if (!t || t->phase == SCSI_PHASE_FREE) {
                s_sd.target_id = -1;
                wd_raise(0x85);
            } else {
                wd_raise((uint8_t)(0x18 | wd_phase_code(t->phase)));
            }
        }
        break;
    case CMD_DISCONNECT:
        wd_release_bus();
        wd_raise(0x85);
        break;
    case CMD_SEL_ATN:
    case CMD_SEL: {
        int id = s_sd.reg[WD_DEST_ID] & 7;
        if (id >= SD_IDS || !scsi_present(&s_sd.targets[id]) ||
            !scsi_select(&s_sd.targets[id], op == CMD_SEL_ATN)) {
            wd_raise(0x42);
        } else {
            s_sd.target_id = id;
            wd_raise(0x11);
        }
        break;
    }
    case CMD_SEL_ATN_XFER:
        wd_cmd_select_and_transfer(true);
        break;
    case CMD_SEL_XFER:
        wd_cmd_select_and_transfer(false);
        break;
    case CMD_XFER_INFO:
    case CMD_XFER_PAD:
        wd_cmd_transfer_info(sbt);
        break;
    default:
        wd_raise(0x85);
        break;
    }
}

static uint8_t wd_read_reg(void)
{
    uint8_t r = s_sd.addr & 0x1F;
    uint8_t v;
    if (r == WD_AUX_STATUS) {
        return s_sd.asr;
    }
    if (r == WD_DATA) {
        return wd_pio_read();
    }
    v = s_sd.reg[r];
    if (r == WD_SCSI_STATUS) {
        s_sd.asr &= (uint8_t)~ASR_INT;
        if (v == 0x11) {
            scsi_target_t *t = current_target();
            if (t && t->phase != SCSI_PHASE_FREE) {
                int ph = wd_phase_code(t->phase);
                if (ph >= 0) {
                    s_sd.pending_status = (uint8_t)(0x88 | ph);
                    s_sd.irq_pending = true;
                }
            }
        } else if (v == 0x16 && !(s_sd.reg[WD_CONTROL] & CTL_EDI)) {
            /* The target's disconnect after a Select-and-Transfer: 85h
             * follows its 16h unless Control's EDI is set (as WinUAE has
             * it). Kickstart's scsi.device (EDI clear) ends a request at
             * the 85h; Amix (EDI set) takes one as an error.
             */
            s_sd.pending_status = 0x85;
            s_sd.irq_pending = true;
        }
    }
    if (r != WD_CMD && r != WD_DATA && r != WD_AUX_STATUS) {
        s_sd.addr = (uint8_t)((s_sd.addr + 1) & 0x1F);
    }
    return v;
}

static void wd_write_reg(uint8_t v)
{
    uint8_t r = s_sd.addr & 0x1F;
    if (r == WD_DATA) {
        wd_pio_write(v);
        return;
    }
    if (r == WD_CMD) {
        wd_exec_cmd(v);
        return;
    }
    if (r != WD_SCSI_STATUS && r != WD_AUX_STATUS) {
        s_sd.reg[r] = v;
    }
    if (r != WD_CMD && r != WD_DATA && r != WD_AUX_STATUS) {
        s_sd.addr = (uint8_t)((s_sd.addr + 1) & 0x1F);
    }
}

void sdmac_reset(void)
{
    memset(&s_sd, 0, sizeof(s_sd));
    s_sd.target_id = -1;
    for (int i = 0; i < AMIGA_HARD_DISKS; i++) {
        sync_target(i);
    }
    if (sdmac_present()) {
        sync_tape();                /* (the tape stays in its drive) */
    }
}

void sdmac_line(void)
{
    if (s_sd.irq_pending && !(s_sd.asr & ASR_INT)) {
        s_sd.irq_pending = false;
        wd_raise(s_sd.pending_status);
    }
}

static uint16_t sdmac_istr(void)
{
    uint16_t v = ISTR_FE;
    if (s_sd.asr & ASR_INT) {
        v |= ISTR_INT_P;
    }
    if (s_sd.eop) {
        v |= ISTR_E_INT;
    }
    if (v & (ISTR_INT_P | ISTR_E_INT)) {
        v |= ISTR_INTS;
        if (s_sd.cntr & CNTR_INTEN) {
            v |= ISTR_INT_F;
        }
    }
    return v;
}

uint8_t sdmac_read8(uint32_t a)
{
    uint32_t off = a & 0xFF;
    if (off >= 0x40 && off < 0x50) {
        if ((off & 3) == 1) {
            return s_sd.asr;
        }
        if ((off & 3) == 3) {
            return wd_read_reg();
        }
        return 0xFF;
    }
    uint16_t w = sdmac_read16(a & ~1u);
    return (a & 1) ? (uint8_t)(w & 0xFF) : (uint8_t)(w >> 8);
}

uint16_t sdmac_read16(uint32_t a)
{
    uint32_t off = a & 0xFE;
    if (off >= 0x40 && off < 0x50) {
        return (off & 2) ? (uint16_t)(0xFF00u | wd_read_reg()) : (uint16_t)(0xFF00u | s_sd.asr);
    }
    switch (off) {
    case 0x02: return s_sd.dawr;
    case 0x04: return (uint16_t)(s_sd.wtc >> 16);
    case 0x06: return (uint16_t)(s_sd.wtc & 0xFFFF);
    case 0x0A: return s_sd.cntr;
    case 0x0C: return (uint16_t)(s_sd.acr >> 16);
    case 0x0E: return (uint16_t)(s_sd.acr & 0xFFFF);
    case 0x16: return 0;                /* FLUSH strobe */
    case 0x1E: return sdmac_istr();     /* ISTR ($DD001E/$DD001F) */
    default:   return 0;
    }
}

uint32_t sdmac_read32(uint32_t a)
{
    return ((uint32_t)sdmac_read16(a) << 16) | sdmac_read16(a + 2);
}

void sdmac_write8(uint32_t a, uint8_t v)
{
    uint32_t off = a & 0xFF;
    if (off >= 0x40 && off < 0x50) {
        if ((off & 3) == 1) {
            s_sd.addr = v & 0x1F;
        } else if ((off & 3) == 3) {
            wd_write_reg(v);
        }
        return;
    }
    sdmac_write16(a & ~1u, (uint16_t)v);
}

void sdmac_write16(uint32_t a, uint16_t v)
{
    uint32_t off = a & 0xFE;
    if (off >= 0x40 && off < 0x50) {
        if (off & 2) {
            wd_write_reg((uint8_t)(v & 0xFF));
        } else {
            s_sd.addr = (uint8_t)(v & 0x1F);
        }
        return;
    }
    switch (off) {
    case 0x02:
        s_sd.dawr = v;
        break;
    case 0x04:
        s_sd.wtc = (s_sd.wtc & 0x0000FFFFu) | ((uint32_t)v << 16);
        break;
    case 0x06:
        s_sd.wtc = (s_sd.wtc & 0xFFFF0000u) | v;
        break;
    case 0x0A:
        s_sd.cntr = v;
        update_irq();
        break;
    case 0x0C:
        s_sd.acr = (s_sd.acr & 0x0000FFFFu) | ((uint32_t)v << 16);
        break;
    case 0x0E:
        s_sd.acr = (s_sd.acr & 0xFFFF0000u) | v;
        break;
    case 0x12:
        s_sd.dma_active = true;         /* ST_DMA ($DD0013) */
        break;
    case 0x16:
        break;                          /* FLUSH ($DD0017) */
    case 0x1A:
        s_sd.eop = false;               /* CINT ($DD001B) */
        break;
    case 0x3E:
        s_sd.dma_active = false;        /* SP_DMA ($DD003F) */
        break;
    default:
        break;
    }
}

void sdmac_write32(uint32_t a, uint32_t v)
{
    sdmac_write16(a, (uint16_t)(v >> 16));
    sdmac_write16(a + 2, (uint16_t)(v & 0xFFFF));
}

#endif /* AMI_32BIT */
