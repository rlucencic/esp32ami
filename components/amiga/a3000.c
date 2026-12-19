/*
 * Amiga 3000 chipset glue: Fat Gary and Ramsey ($00DE0000-$00DEFFFF).
 *
 * Fat Gary:
 *   $DE0000  Coldstart (bit 7: 0 on cold reset, 1 once Kickstart sets it; kept on warm reset)
 *   $DE0001  Bus timeout / DSACK config (bit 7: 0 BERR, 1 DSACK)
 *   $DE0002  Bus timeout enable (bit 7)
 *   $DE1002  Fat Gary ID (bit-serial, MSB first: $90; any write resets bit counter)
 *
 * Ramsey (Rev 07, $0F):
 *   $DE0003  Control: bit 0 PAGE, 1 BURST, 2 WRAP, 3 RAMSIZE (1=1Mx4, 0=256Kx4),
 *            4 RAMWIDTH (1), 5-6 REFRESH, 7 TEST
 *   $DE0043  Version ($0F: Rev 07)
 *
 * Motherboard 32-bit Fast RAM lives directly below $08000000 ($07000000-$07FFFFFF
 * for 16 MB), discovered by Kickstart's probe when Ramsey is present.
 */
#include "amiga_internal.h"

#ifdef AMI_32BIT

#define FAT_GARY_ID     0x90
#define RAMSEY_REV_07   0x0F

static struct {
    uint8_t coldstart;
    uint8_t timeout_cfg;
    uint8_t timeout_en;
    uint8_t gary_id_bit;
    uint8_t ramsey_ctrl;
} s_a3;

void a3000_reset(bool cold)
{
    if (cold) {
        s_a3.coldstart = 0x00;
    }
    s_a3.timeout_cfg = 0x00;
    s_a3.timeout_en = 0x00;
    s_a3.gary_id_bit = 0;
    /* Bit 3 = 1 for 1Mx4 ZIPs (> 4 MB), 0 for 256Kx4 ZIPs (<= 4 MB); bit 4 = 1 */
    s_a3.ramsey_ctrl = 0x10 | (ami.mb_fast_size > (4u * 1024 * 1024) ? 0x08 : 0x00);
}

uint8_t a3000_ramsey_rev(void)
{
    return ami.model == AMIGA_A3000 ? RAMSEY_REV_07 : 0;
}

uint8_t a3000_gary_ramsey_read8(uint32_t a)
{
    uint32_t off = a & 0xFFFF;
    if (off == 0x1002) {
        uint8_t v = (uint8_t)(((FAT_GARY_ID << s_a3.gary_id_bit) & 0x80) | 0x7F);
        if (s_a3.gary_id_bit < 8) {
            s_a3.gary_id_bit++;
        }
        return v;
    }
    if (off == 0x1000) {
        return 0xFF;                /* not Gayle */
    }
    switch (off & 0xFF) {
    case 0x00:
        return s_a3.coldstart;
    case 0x01:
        return s_a3.timeout_cfg;
    case 0x02:
        return s_a3.timeout_en;
    case 0x03:
        return s_a3.ramsey_ctrl;
    case 0x43:
        return RAMSEY_REV_07;
    default:
        return 0xFF;
    }
}

void a3000_gary_ramsey_write8(uint32_t a, uint8_t v)
{
    uint32_t off = a & 0xFFFF;
    if (off == 0x1002) {
        s_a3.gary_id_bit = 0;
        return;
    }
    switch (off & 0xFF) {
    case 0x00:
        s_a3.coldstart = v & 0x80;
        break;
    case 0x01:
        s_a3.timeout_cfg = v & 0x80;
        break;
    case 0x02:
        s_a3.timeout_en = v & 0x80;
        break;
    case 0x03:
        /* Bits 3-4 (RAMSIZE/RAMWIDTH) are hardware-strapped read-only */
        s_a3.ramsey_ctrl = (s_a3.ramsey_ctrl & 0x18) | (v & 0xE7);
        break;
    default:
        break;
    }
}

#endif /* AMI_32BIT */
