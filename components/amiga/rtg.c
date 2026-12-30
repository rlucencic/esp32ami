/*
 * Amiga Zorro III RTG graphics card: Ingenieurbüro Helfrich Piccolo SD64
 * (Cirrus Logic CL-GD5434, 4 MB VRAM) for A3000 / A4000 high-res Workbench
 * (Picasso96 PiccoloSD64.card, CyberGraphX, Linux/NetBSD cirrusfb).
 *
 * Autoconfig Zorro III boards (autoconf.c):
 *   Manufacturer 2195 (0x0893, Ingenieurbüro Helfrich):
 *   - Product 10 (0x0A): 16 MB Zorro III VRAM window (4 MB linear VRAM)
 *   - Product 11 (0x0B): 64 KB Zorro III I/O registers
 *       +0x0000..0x0FFF : Cirrus Logic CL-GD5434 VGA registers (port & 0x3FF)
 *       +0x8000         : Piccolo SD64 board control (bit 5 = monitor switch
 *                         to RTG, bit 4 = VBlank IRQ enable)
 *
 * Desktop-only (AMI_32BIT); not compiled on ESP32 boards.
 */
#include "amiga_internal.h"
#ifdef AMI_32BIT

#include <string.h>

#define RTG_VRAM_SIZE   (4u * 1024u * 1024u)
#define RTG_VRAM_MASK   (RTG_VRAM_SIZE - 1u)
#define RTG_MAX_W       1280
#define RTG_MAX_H       1024

static struct {
    bool present;
    bool monitor_switch;        /* board ctrl bit 5: 1 = RTG, 0 = native */
    bool irq_enable;            /* board ctrl bit 4: VBlank IRQ enable */
    bool irq_pending;

    /* VGA / Cirrus register files */
    uint8_t misc;
    uint8_t sr_idx, sr[32];
    uint8_t gr_idx, gr[64];
    uint8_t cr_idx, cr[64];
    uint8_t ar_idx, ar[32];
    bool ar_flipflop;
    uint8_t dac_mask;
    uint8_t dac_read_idx, dac_write_idx;
    uint8_t dac_comp;
    int dac_hdr_count;          /* 4 reads of 0x3C6 unlock Hidden DAC reg */
    uint8_t hidden_dac;

    /* 256-entry 6-bit VGA palette + 16-entry cursor DAC */
    uint8_t pal[256][3];
    uint16_t pal565[256];
    uint8_t cur_pal[16][3];
    uint16_t cur_pal565[16];

    /* Derived display mode */
    int width, height, bpp, pitch;
    uint32_t start_addr;
    bool active;

    /* Dirty tracking & signature */
    bool vram_dirty;
    uint32_t sig;
} rtg;

static inline uint16_t rgb888_to_565(uint8_t r, uint8_t g, uint8_t b)
{
    return (uint16_t)(((r & 0xF8u) << 8) | ((g & 0xFCu) << 3) | (b >> 3));
}

static inline uint8_t vga6_to_8(uint8_t v)
{
    v &= 0x3F;
    return (uint8_t)((v << 2) | (v >> 4));
}

static void rtg_recalc_mode(void)
{
    if (!rtg.present || !ami.rtg_vram || !rtg.monitor_switch) {
        if (rtg.active) {
            rtg.active = false;
            rtg.sig++;
        }
        return;
    }

    /* Horizontal display end: (CR01 + 1) * 8 pixels */
    int hde = ((int)rtg.cr[0x01] + 1) * 8;
    /* Vertical display end: CR12 + CR07[1]<<8 + CR07[6]<<9 + 1 */
    int vde = (int)rtg.cr[0x12] |
              (((int)rtg.cr[0x07] & 0x02) << 7) |
              (((int)rtg.cr[0x07] & 0x40) << 3);
    vde += 1;
    if (rtg.cr[0x09] & 0x80) {
        vde >>= 1;              /* scan-doubled */
    }
    if (rtg.cr[0x1A] & 0x01) {
        vde <<= 1;              /* interlaced */
    }

    /* Color depth from SR07 bits 3:1 and Hidden DAC register */
    int sr7_mode = (rtg.sr[0x07] >> 1) & 0x07;
    int bpp = 8;
    if (sr7_mode == 0) {
        bpp = 8;
    } else if (sr7_mode == 2 || sr7_mode == 3) {
        /* 15/16 bpp: Hidden DAC 0xE1 = RGB565, 0xC0/0xC1 = RGB555 */
        bpp = (rtg.hidden_dac == 0xE1 || rtg.hidden_dac == 0xE0) ? 16 : 15;
    } else if (sr7_mode == 4) {
        bpp = 24;
    } else if (sr7_mode == 5) {
        bpp = 32;
    } else if (rtg.hidden_dac >= 0xE5) {
        bpp = 24;
    } else if (rtg.hidden_dac >= 0xE0) {
        bpp = 16;
    } else if (rtg.hidden_dac >= 0xC0) {
        bpp = 15;
    }

    /* Pitch (bytes per scanline): (CR13 | ((CR1B & 0x10) << 4)) * 8 */
    int offset = (int)rtg.cr[0x13] | (((int)rtg.cr[0x1B] & 0x10) << 4);
    int pitch = offset * 8;
    int min_pitch = hde * ((bpp + 7) >> 3);
    if (pitch < min_pitch) {
        pitch = min_pitch;
    }

    /* Start address (in bytes): (CR0C<<8 | CR0D | CR1B[0]<<16 | CR1B[3:2]<<17 | CR1D[7]<<19) * 4 */
    uint32_t sa = ((uint32_t)rtg.cr[0x0C] << 8) | rtg.cr[0x0D] |
                  (((uint32_t)rtg.cr[0x1B] & 0x01) << 16) |
                  (((uint32_t)rtg.cr[0x1B] & 0x0C) << 15) |
                  (((uint32_t)rtg.cr[0x1D] & 0x80) << 12);
    sa = (sa << 2) & RTG_VRAM_MASK;

    bool valid = (hde >= 320 && hde <= RTG_MAX_W && vde >= 200 && vde <= RTG_MAX_H);
    if (valid != rtg.active || hde != rtg.width || vde != rtg.height ||
        bpp != rtg.bpp || pitch != rtg.pitch || sa != rtg.start_addr) {
        rtg.active = valid;
        rtg.width = hde;
        rtg.height = vde;
        rtg.bpp = bpp;
        rtg.pitch = pitch;
        rtg.start_addr = sa;
        rtg.sig++;
    }
}

void rtg_reset(void)
{
    memset(&rtg, 0, sizeof(rtg));
    rtg.present = ami.cpu32 && ami.rtg_vram != NULL;
    ami.rtg_vram_base = 0;
    ami.rtg_reg_base = 0;
    if (!rtg.present) {
        return;
    }
    memset(ami.rtg_vram, 0, RTG_VRAM_SIZE);
    rtg.dac_mask = 0xFF;
    rtg.sr[0x06] = 0x0F;        /* locked until 0x12 written */
    rtg.sr[0x0A] = 0x18;        /* 4 MB DRAM */
    rtg.sr[0x0F] = 0x18;        /* 64-bit 4 MB DRAM */
    rtg.cr[0x27] = 0xA8;        /* CL-GD5434 chip ID */
    rtg.sig = 1;
}

bool rtg_present(void)
{
    return rtg.present;
}

bool rtg_active(void)
{
    return rtg.active;
}

int rtg_width(void)
{
    return rtg.width;
}

int rtg_height(void)
{
    return rtg.height;
}

int rtg_bpp(void)
{
    return rtg.bpp;
}

uint32_t rtg_signature(void)
{
    return rtg.sig;
}

void rtg_vblank(void)
{
    if (!rtg.present) {
        return;
    }
    if (rtg.vram_dirty) {
        rtg.vram_dirty = false;
        rtg.sig++;
    }
    if (rtg.irq_enable) {
        rtg.irq_pending = true;
        ami_set_intreq(INT_PORTS);
    }
}

/* ---- CL-GD5434 2D BitBLT Engine (GR20..GR33) ---- */

static inline uint8_t blt_rop(uint8_t rop, uint8_t src, uint8_t dst)
{
    switch (rop) {
    case 0x00: return 0x00;                     /* BLACK */
    case 0x05: return (uint8_t)(src & dst);     /* SRCAND */
    case 0x06: return (uint8_t)(~src & dst);    /* NOTSRCAND */
    case 0x09: return (uint8_t)(src & ~dst);    /* SRCERASE */
    case 0x0B: return (uint8_t)(~dst);          /* DSTINVERT */
    case 0x0D: return src;                      /* SRCCOPY */
    case 0x0E: return 0xFF;                     /* WHITE */
    case 0x50: return (uint8_t)(~src & ~dst);   /* NOTSRCERASE */
    case 0x59: return (uint8_t)(src ^ dst);     /* SRCINVERT (XOR) */
    case 0x6D: return (uint8_t)(src | dst);     /* SRCPAINT (OR) */
    case 0x95: return (uint8_t)(~(src ^ dst));  /* XNOR */
    case 0xAD: return (uint8_t)(src | ~dst);    /* MERGEPAINT */
    case 0xD0: return (uint8_t)(~src);          /* NOTSRCCOPY */
    case 0xD6: return (uint8_t)(~src | dst);    /* MERGEPAINT2 */
    case 0xDA: return (uint8_t)(~(src & dst));  /* NAND */
    default:   return src;
    }
}

static void rtg_blt_exec(void)
{
    if (!ami.rtg_vram) {
        return;
    }
    int width  = (((int)(rtg.gr[0x21] & 0x1F) << 8) | rtg.gr[0x20]) + 1;
    int height = (((int)(rtg.gr[0x23] & 0x07) << 8) | rtg.gr[0x22]) + 1;
    int dpitch = ((int)(rtg.gr[0x25] & 0x1F) << 8) | rtg.gr[0x24];
    int spitch = ((int)(rtg.gr[0x27] & 0x1F) << 8) | rtg.gr[0x26];
    uint32_t daddr = ((uint32_t)(rtg.gr[0x2A] & 0x3F) << 16) |
                     ((uint32_t)rtg.gr[0x29] << 8) | rtg.gr[0x28];
    uint32_t saddr = ((uint32_t)(rtg.gr[0x2E] & 0x3F) << 16) |
                     ((uint32_t)rtg.gr[0x2D] << 8) | rtg.gr[0x2C];
    uint8_t mode = rtg.gr[0x30];
    uint8_t rop  = rtg.gr[0x32];
    uint8_t ext  = rtg.gr[0x33];

    bool backwards   = (mode & 0x01) != 0;
    bool color_exp   = (mode & 0x80) != 0;
    bool pattern     = (mode & 0x40) != 0;
    bool transparent = (mode & 0x08) != 0;
    bool solid_fill  = (ext & 0x04) != 0 && color_exp && pattern;

    uint8_t fg[4] = { rtg.gr[0x01], rtg.gr[0x11], rtg.gr[0x13], rtg.gr[0x15] };
    uint8_t bg[4] = { rtg.gr[0x00], rtg.gr[0x10], rtg.gr[0x12], rtg.gr[0x14] };
    int pix_bytes = ((mode >> 4) & 0x03) == 1 ? 2 : ((mode >> 4) & 0x03) == 3 ? 4 : 1;

    uint8_t *vram = ami.rtg_vram;
    int dir = backwards ? -1 : 1;

    if (solid_fill) {
        for (int y = 0; y < height; y++) {
            uint32_t da = (daddr + (uint32_t)(y * dir * dpitch)) & RTG_VRAM_MASK;
            for (int x = 0; x < width; x++) {
                uint32_t p = (da + (uint32_t)(x * dir)) & RTG_VRAM_MASK;
                uint8_t src = fg[x % pix_bytes];
                vram[p] = blt_rop(rop, src, vram[p]);
            }
        }
    } else if (color_exp && pattern) {
        /* 8x8 monochrome pattern in VRAM at saddr expanded to fg/bg */
        for (int y = 0; y < height; y++) {
            uint32_t da = (daddr + (uint32_t)(y * dir * dpitch)) & RTG_VRAM_MASK;
            uint8_t bits = vram[(saddr + (uint32_t)(y & 7)) & RTG_VRAM_MASK];
            for (int x = 0; x < width; x++) {
                int px = x / pix_bytes;
                bool bit = (bits & (0x80u >> (px & 7))) != 0;
                if (!bit && transparent) {
                    continue;
                }
                uint32_t p = (da + (uint32_t)(x * dir)) & RTG_VRAM_MASK;
                uint8_t src = bit ? fg[x % pix_bytes] : bg[x % pix_bytes];
                vram[p] = blt_rop(rop, src, vram[p]);
            }
        }
    } else if (pattern) {
        /* 8x8 color pattern copy */
        int row_bytes = 8 * pix_bytes;
        for (int y = 0; y < height; y++) {
            uint32_t da = (daddr + (uint32_t)(y * dir * dpitch)) & RTG_VRAM_MASK;
            uint32_t sa = (saddr + (uint32_t)((y & 7) * row_bytes)) & RTG_VRAM_MASK;
            for (int x = 0; x < width; x++) {
                uint32_t p = (da + (uint32_t)(x * dir)) & RTG_VRAM_MASK;
                uint8_t src = vram[(sa + (uint32_t)(x % row_bytes)) & RTG_VRAM_MASK];
                vram[p] = blt_rop(rop, src, vram[p]);
            }
        }
    } else if (color_exp) {
        /* Screen-to-screen monochrome color expansion */
        int srow_bytes = ((width / pix_bytes) + 7) >> 3;
        if (spitch < srow_bytes) {
            spitch = srow_bytes;
        }
        for (int y = 0; y < height; y++) {
            uint32_t da = (daddr + (uint32_t)(y * dir * dpitch)) & RTG_VRAM_MASK;
            uint32_t sa = (saddr + (uint32_t)(y * spitch)) & RTG_VRAM_MASK;
            for (int x = 0; x < width; x++) {
                int px = x / pix_bytes;
                uint8_t byte = vram[(sa + (uint32_t)(px >> 3)) & RTG_VRAM_MASK];
                bool bit = (byte & (0x80u >> (px & 7))) != 0;
                if (!bit && transparent) {
                    continue;
                }
                uint32_t p = (da + (uint32_t)(x * dir)) & RTG_VRAM_MASK;
                uint8_t src = bit ? fg[x % pix_bytes] : bg[x % pix_bytes];
                vram[p] = blt_rop(rop, src, vram[p]);
            }
        }
    } else {
        /* Screen-to-screen copy */
        for (int y = 0; y < height; y++) {
            uint32_t da = (daddr + (uint32_t)(y * dir * dpitch)) & RTG_VRAM_MASK;
            uint32_t sa = (saddr + (uint32_t)(y * dir * spitch)) & RTG_VRAM_MASK;
            if (rop == 0x0D && !backwards) {
                for (int x = 0; x < width; x++) {
                    vram[(da + (uint32_t)x) & RTG_VRAM_MASK] =
                        vram[(sa + (uint32_t)x) & RTG_VRAM_MASK];
                }
            } else {
                for (int x = 0; x < width; x++) {
                    uint32_t dp = (da + (uint32_t)(x * dir)) & RTG_VRAM_MASK;
                    uint32_t sp = (sa + (uint32_t)(x * dir)) & RTG_VRAM_MASK;
                    vram[dp] = blt_rop(rop, vram[sp], vram[dp]);
                }
            }
        }
    }
    rtg.vram_dirty = true;
}

/* ---- Register I/O (Piccolo SD64 64 KB register space) ---- */

uint8_t rtg_reg_read8(uint32_t off)
{
    off &= 0xFFFFu;
    if (off == 0x8000u) {
        uint8_t v = (rtg.monitor_switch ? 0x20u : 0x00u) |
                    (rtg.irq_enable ? 0x10u : 0x00u) |
                    (rtg.irq_pending ? 0x80u : 0x00u);
        rtg.irq_pending = false;
        return v;
    }
    uint32_t port = off & 0x3FFu;
    switch (port) {
    case 0x3C0:
        return rtg.ar_idx;
    case 0x3C1:
        return rtg.ar[rtg.ar_idx & 0x1F];
    case 0x3C2:
        return 0x10;            /* Input Status 0 */
    case 0x3C3:
        return 0x01;
    case 0x3C4:
        return rtg.sr_idx;
    case 0x3C5:
        if (rtg.sr_idx == 0x06) {
            return rtg.sr[0x06] == 0x12 ? 0x12 : 0x0F;
        }
        return rtg.sr[rtg.sr_idx & 0x1F];
    case 0x3C6:
        if (rtg.dac_hdr_count >= 4) {
            rtg.dac_hdr_count = 0;
            return rtg.hidden_dac;
        }
        rtg.dac_hdr_count++;
        return rtg.dac_mask;
    case 0x3C7:
        return 0x03;            /* DAC state */
    case 0x3C8:
        rtg.dac_hdr_count = 0;
        return rtg.dac_write_idx;
    case 0x3C9: {
        bool cur_dac = (rtg.sr[0x12] & 0x02) != 0;
        uint8_t v = cur_dac ? rtg.cur_pal[rtg.dac_read_idx & 0x0F][rtg.dac_comp]
                            : rtg.pal[rtg.dac_read_idx][rtg.dac_comp];
        if (++rtg.dac_comp >= 3) {
            rtg.dac_comp = 0;
            rtg.dac_read_idx++;
        }
        return v;
    }
    case 0x3CC:
        return rtg.misc;
    case 0x3CE:
        return rtg.gr_idx;
    case 0x3CF:
        if (rtg.gr_idx == 0x31) {
            return 0x00;        /* Blitter always ready */
        }
        return rtg.gr[rtg.gr_idx & 0x3F];
    case 0x3B4:
    case 0x3D4:
        return rtg.cr_idx;
    case 0x3B5:
    case 0x3D5:
        if (rtg.cr_idx == 0x27) {
            return 0xA8;        /* CL-GD5434 */
        }
        return rtg.cr[rtg.cr_idx & 0x3F];
    case 0x3BA:
    case 0x3DA: {
        rtg.ar_flipflop = false;
        bool vblank = ami.line < 16 || ami.line >= ami.lines - 20;
        return vblank ? 0x09u : 0x00u;
    }
    default:
        return 0xFF;
    }
}

void rtg_reg_write8(uint32_t off, uint8_t v)
{
    off &= 0xFFFFu;
    if (off == 0x8000u) {
        rtg.monitor_switch = (v & 0x20) != 0;
        rtg.irq_enable = (v & 0x10) != 0;
        if (!rtg.irq_enable) {
            rtg.irq_pending = false;
        }
        rtg_recalc_mode();
        return;
    }
    uint32_t port = off & 0x3FFu;
    switch (port) {
    case 0x3C0:
        if (!rtg.ar_flipflop) {
            rtg.ar_idx = v;
        } else {
            rtg.ar[rtg.ar_idx & 0x1F] = v;
        }
        rtg.ar_flipflop = !rtg.ar_flipflop;
        break;
    case 0x3C2:
        rtg.misc = v;
        break;
    case 0x3C4:
        rtg.sr_idx = v;
        break;
    case 0x3C5: {
        uint8_t idx = rtg.sr_idx & 0x1F;
        if ((rtg.sr_idx & 0x1F) == 0x10 || (rtg.sr_idx & 0x1F) == 0x11) {
            /* Cirrus hardware cursor X/Y: high 3 bits live in SR index bits 7:5 */
            rtg.sr[idx] = v;
            rtg.sr[idx + 0x0C] = (uint8_t)((rtg.sr_idx >> 5) & 0x07);
            rtg.sig++;
        } else {
            rtg.sr[idx] = v;
            if (idx == 0x07 || idx == 0x12 || idx == 0x13) {
                rtg_recalc_mode();
                rtg.sig++;
            }
        }
        break;
    }
    case 0x3C6:
        if (rtg.dac_hdr_count >= 4) {
            rtg.dac_hdr_count = 0;
            rtg.hidden_dac = v;
            rtg_recalc_mode();
        } else {
            rtg.dac_hdr_count = 0;
            rtg.dac_mask = v;
        }
        break;
    case 0x3C7:
        rtg.dac_hdr_count = 0;
        rtg.dac_read_idx = v;
        rtg.dac_comp = 0;
        break;
    case 0x3C8:
        rtg.dac_hdr_count = 0;
        rtg.dac_write_idx = v;
        rtg.dac_comp = 0;
        break;
    case 0x3C9: {
        bool cur_dac = (rtg.sr[0x12] & 0x02) != 0;
        if (cur_dac) {
            uint8_t ci = rtg.dac_write_idx & 0x0F;
            rtg.cur_pal[ci][rtg.dac_comp] = v & 0x3F;
            if (++rtg.dac_comp >= 3) {
                rtg.dac_comp = 0;
                rtg.cur_pal565[ci] = rgb888_to_565(
                    vga6_to_8(rtg.cur_pal[ci][0]),
                    vga6_to_8(rtg.cur_pal[ci][1]),
                    vga6_to_8(rtg.cur_pal[ci][2]));
                rtg.dac_write_idx++;
                rtg.sig++;
            }
        } else {
            uint8_t pi = rtg.dac_write_idx;
            rtg.pal[pi][rtg.dac_comp] = v & 0x3F;
            if (++rtg.dac_comp >= 3) {
                rtg.dac_comp = 0;
                rtg.pal565[pi] = rgb888_to_565(
                    vga6_to_8(rtg.pal[pi][0]),
                    vga6_to_8(rtg.pal[pi][1]),
                    vga6_to_8(rtg.pal[pi][2]));
                rtg.dac_write_idx++;
                rtg.sig++;
            }
        }
        break;
    }
    case 0x3CE:
        rtg.gr_idx = v;
        break;
    case 0x3CF: {
        uint8_t idx = rtg.gr_idx & 0x3F;
        rtg.gr[idx] = v;
        if (idx == 0x31 && (v & 0x02)) {
            rtg_blt_exec();
            rtg.gr[0x31] &= ~0x02u;
        }
        break;
    }
    case 0x3B4:
    case 0x3D4:
        rtg.cr_idx = v;
        break;
    case 0x3B5:
    case 0x3D5: {
        uint8_t idx = rtg.cr_idx & 0x3F;
        if (idx != 0x27) {
            rtg.cr[idx] = v;
            if (idx == 0x01 || idx == 0x07 || idx == 0x09 ||
                idx == 0x0C || idx == 0x0D || idx == 0x12 ||
                idx == 0x13 || idx == 0x1A || idx == 0x1B || idx == 0x1D) {
                rtg_recalc_mode();
            }
        }
        break;
    }
    default:
        break;
    }
}

/* ---- Linear VRAM access (4 MB native byte order) ---- */

uint8_t rtg_vram_read8(uint32_t off)
{
    return ami.rtg_vram[off & RTG_VRAM_MASK];
}

uint16_t rtg_vram_read16(uint32_t off)
{
    off &= RTG_VRAM_MASK;
    return (uint16_t)(((uint16_t)ami.rtg_vram[off] << 8) |
                      ami.rtg_vram[(off + 1u) & RTG_VRAM_MASK]);
}

uint32_t rtg_vram_read32(uint32_t off)
{
    off &= RTG_VRAM_MASK;
    return ((uint32_t)ami.rtg_vram[off] << 24) |
           ((uint32_t)ami.rtg_vram[(off + 1u) & RTG_VRAM_MASK] << 16) |
           ((uint32_t)ami.rtg_vram[(off + 2u) & RTG_VRAM_MASK] << 8) |
           (uint32_t)ami.rtg_vram[(off + 3u) & RTG_VRAM_MASK];
}

void rtg_vram_write8(uint32_t off, uint8_t v)
{
    ami.rtg_vram[off & RTG_VRAM_MASK] = v;
    rtg.vram_dirty = true;
}

void rtg_vram_write16(uint32_t off, uint16_t v)
{
    off &= RTG_VRAM_MASK;
    ami.rtg_vram[off] = (uint8_t)(v >> 8);
    ami.rtg_vram[(off + 1u) & RTG_VRAM_MASK] = (uint8_t)v;
    rtg.vram_dirty = true;
}

void rtg_vram_write32(uint32_t off, uint32_t v)
{
    off &= RTG_VRAM_MASK;
    ami.rtg_vram[off] = (uint8_t)(v >> 24);
    ami.rtg_vram[(off + 1u) & RTG_VRAM_MASK] = (uint8_t)(v >> 16);
    ami.rtg_vram[(off + 2u) & RTG_VRAM_MASK] = (uint8_t)(v >> 8);
    ami.rtg_vram[(off + 3u) & RTG_VRAM_MASK] = (uint8_t)v;
    rtg.vram_dirty = true;
}

/* ---- Scanline renderer (RGB565 + Cirrus hardware cursor) ---- */

void rtg_render_line_rgb565(int y, uint16_t *dst)
{
    int w = rtg.width;
    if (!rtg.active || !ami.rtg_vram || y < 0 || y >= rtg.height || w <= 0) {
        if (w > 0) {
            memset(dst, 0, (size_t)w * sizeof(uint16_t));
        }
        return;
    }

    const uint8_t *vram = ami.rtg_vram;
    uint32_t row = (rtg.start_addr + (uint32_t)y * (uint32_t)rtg.pitch) & RTG_VRAM_MASK;

    switch (rtg.bpp) {
    case 8:
        for (int x = 0; x < w; x++) {
            dst[x] = rtg.pal565[vram[(row + (uint32_t)x) & RTG_VRAM_MASK]];
        }
        break;
    case 15:
        for (int x = 0; x < w; x++) {
            uint32_t p = (row + (uint32_t)(x * 2)) & RTG_VRAM_MASK;
            uint16_t v = (uint16_t)(((uint16_t)vram[p] << 8) | vram[(p + 1u) & RTG_VRAM_MASK]);
            uint8_t r = (uint8_t)(((v >> 10) & 0x1F) << 3);
            uint8_t g = (uint8_t)(((v >> 5) & 0x1F) << 3);
            uint8_t b = (uint8_t)((v & 0x1F) << 3);
            dst[x] = rgb888_to_565(r, g, b);
        }
        break;
    case 16:
        for (int x = 0; x < w; x++) {
            uint32_t p = (row + (uint32_t)(x * 2)) & RTG_VRAM_MASK;
            dst[x] = (uint16_t)(((uint16_t)vram[p] << 8) | vram[(p + 1u) & RTG_VRAM_MASK]);
        }
        break;
    case 24:
        for (int x = 0; x < w; x++) {
            uint32_t p = (row + (uint32_t)(x * 3)) & RTG_VRAM_MASK;
            uint8_t r = vram[p];
            uint8_t g = vram[(p + 1u) & RTG_VRAM_MASK];
            uint8_t b = vram[(p + 2u) & RTG_VRAM_MASK];
            dst[x] = rgb888_to_565(r, g, b);
        }
        break;
    case 32:
        for (int x = 0; x < w; x++) {
            uint32_t p = (row + (uint32_t)(x * 4)) & RTG_VRAM_MASK;
            uint8_t r = vram[(p + 1u) & RTG_VRAM_MASK];
            uint8_t g = vram[(p + 2u) & RTG_VRAM_MASK];
            uint8_t b = vram[(p + 3u) & RTG_VRAM_MASK];
            dst[x] = rgb888_to_565(r, g, b);
        }
        break;
    default:
        memset(dst, 0, (size_t)w * sizeof(uint16_t));
        break;
    }

    /* Cirrus hardware cursor overlay (SR12 bit 0 = enable, bit 2 = 64x64) */
    if (rtg.sr[0x12] & 0x01) {
        int csize = (rtg.sr[0x12] & 0x04) ? 64 : 32;
        int cx = ((int)rtg.sr[0x10] << 3) | (int)(rtg.sr[0x1C] & 0x07);
        int cy = ((int)rtg.sr[0x11] << 3) | (int)(rtg.sr[0x1D] & 0x07);
        if (y >= cy && y < cy + csize) {
            int ly = y - cy;
            uint32_t base = RTG_VRAM_SIZE - 16384u;
            uint32_t p0, p1;
            if (csize == 64) {
                base += (uint32_t)(rtg.sr[0x13] & 0x3C) * 256u;
                p0 = base + (uint32_t)ly * 16u;
                p1 = p0 + 8u;
            } else {
                base += (uint32_t)(rtg.sr[0x13] & 0x3F) * 256u;
                p0 = base + (uint32_t)ly * 4u;
                p1 = p0 + 128u;
            }
            for (int lx = 0; lx < csize; lx++) {
                int sx = cx + lx;
                if (sx < 0 || sx >= w) {
                    continue;
                }
                uint8_t b0 = (vram[(p0 + (uint32_t)(lx >> 3)) & RTG_VRAM_MASK] >> (7 - (lx & 7))) & 1;
                uint8_t b1 = (vram[(p1 + (uint32_t)(lx >> 3)) & RTG_VRAM_MASK] >> (7 - (lx & 7))) & 1;
                int code = (b1 << 1) | b0;
                if (code == 1) {
                    dst[sx] = rtg.cur_pal565[0];
                } else if (code == 2) {
                    dst[sx] = (uint16_t)~dst[sx];
                } else if (code == 3) {
                    dst[sx] = rtg.cur_pal565[15];
                }
            }
        }
    }
}

#endif /* AMI_32BIT */
