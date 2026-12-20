/* Desktop optical media. Mode 1 data and stereo CD-DA, addressed in CD frames. */
#ifndef ESP_PLATFORM
#include "amiga_internal.h"
#include <string.h>

#include "cd_image.h"

static cd_image_t disc;
static struct {
    bool playing, paused, ended, notify;
    unsigned lba, end, sample;
    uint8_t pcm[2352];
} da;

/* Akiko registers are byte addressed. TX and RX use separate 256-byte
 * rings in chip memory. The table of contents uses the response ring too. */
static struct {
    uint8_t reg[64], reply[32], pos, len, toc;
    unsigned start, sector, timer, period;
    bool reading, scanning;
} cd;

uint32_t cdtv_base;
static struct {
    uint8_t r[256], cmd[7], n, pending, status;
    uint8_t sector[2048];
    unsigned left, offset;
    bool dma;
} tv;

enum { RX = 0x10, TX = 0x08, PBX = 0x04 };

void cd_reset(void)
{
    memset(&da, 0, sizeof(da));
    nv_reset();
    memset(&cd, 0, sizeof(cd));
    memset(&tv, 0, sizeof(tv));
    cdtv_base = 0;
    tv.status = disc.tracks ? 0x41 : 1;
}

void amiga_cd_eject(void)
{
    cd_image_close(&disc);
    memset(&da, 0, sizeof(da));
    cd.toc = 0;
    tv.left = tv.offset = 0;
    tv.dma = false;
    tv.status = 1;
    cd.pos = cd.len = 0;
    cd.reading = cd.scanning = false;
}

bool amiga_cd_insert(const char *path)
{
    cd_image_t next = {0};
    if (!cd_image_open(&next, path)) return false;
    amiga_cd_eject();
    disc = next;
    tv.status = 0x41;
    return true;
}

const char *amiga_cd_path(void) { return disc.tracks ? disc.path : NULL; }
uint32_t amiga_cd_reads(void) { return disc.reads; }
unsigned amiga_cd_tracks(void) { return disc.tracks; }
unsigned amiga_cd_position(void) { return da.lba; }
const char *amiga_cd_state(void) { return !da.playing ? "stopped" : da.paused ? "paused" : "playing"; }

static bool play(unsigned start, unsigned end)
{
    if (end > disc.count) end = disc.count;
    unsigned i = cd_track_at(&disc, start);
    if (start >= end || i == disc.tracks || !disc.track[i].audio) return false;
    cd.reading = cd.scanning = false;
    tv.left = 0;
    da.lba = start;
    da.end = end;
    da.sample = 0;
    da.playing = true;
    da.paused = da.ended = da.notify = false;
    return true;
}

bool amiga_cd_play(unsigned track)
{
    if (!track || track > disc.tracks) return false;
    const cd_track_t *t = &disc.track[track - 1];
    return play(t->start, t->end);
}

void amiga_cd_pause(bool pause) { da.paused = da.playing && pause; }

void amiga_cd_stop(void)
{
    da.playing = da.paused = da.ended = da.notify = false;
    da.sample = 0;
}

bool amiga_cd_seek(unsigned lba)
{
    if (lba >= disc.count) return false;
    unsigned i = cd_track_at(&disc, lba);
    if (da.playing && !disc.track[i].audio) return false;
    if (da.playing && lba >= da.end) da.end = disc.track[i].end;
    cd.sector = da.lba = lba;
    da.sample = 0;
    return true;
}

static void audio_done(void)
{
    amiga_cd_stop();
    da.ended = true;
    da.notify = ami.model == AMIGA_CD32;
    if (ami.model == AMIGA_CDTV) {
        tv.status = 0x69;
        tv.pending |= 4;
    }
}

static void subcode(void);

/* Called on the emulation thread, once per stereo sample. Don't advance
 * on host callbacks: those also run while the machine is paused. */
void cd_mix(int32_t *left, int32_t *right)
{
    if (!da.playing || da.paused) return;
    if (!da.sample && !cd_image_read(&disc, da.lba, true, da.pcm)) {
        audio_done();
        return;
    }
    const uint8_t *p = da.pcm + da.sample * 4;
    *left += (int16_t)(p[0] | p[1] << 8);
    *right += (int16_t)(p[2] | p[3] << 8);
    if (++da.sample == 588) {
        da.sample = 0;
        if (ami.model == AMIGA_CD32 && (cd.reg[0x24] & 0x80)) subcode();
        if (++da.lba == da.end) audio_done();
    }
}

static unsigned decimal(uint8_t v) { return 10 * (v >> 4) + (v & 15); }
static uint8_t bcd(unsigned n) { return (n / 10) * 16 + n % 10; }

static void msf(uint8_t *out, unsigned frames)
{
    out[0] = bcd(frames / 4500);
    out[1] = bcd(frames / 75 % 60);
    out[2] = bcd(frames % 75);
}

bool cd_irq(void)
{
    if (ami.model == AMIGA_CDTV) return (tv.pending & tv.r[0xbb]) || (tv.r[0x41] & 0x10);
    return ami.model == AMIGA_CD32 && (cd.reg[4] & cd.reg[8]);
}

static unsigned address(unsigned r)
{
    return (cd.reg[r + 1] << 16) | (cd.reg[r + 2] << 8) | cd.reg[r + 3];
}

uint8_t cd_read(unsigned r)
{
    if (r == 0x30 || r == 0x32) return nv_read(r);
    return cd.reg[r];
}

void cd_write(unsigned r, uint8_t v)
{
    if (r == 0x18) {
        cd.reg[4] &= ~0x80;
    } else if (r == 0x30 || r == 0x32) {
        nv_write(r, v);
    } else if (r == 0x20 || r == 0x21) {
        cd.reg[r] |= v;
        cd.reg[4] &= ~PBX;
    } else {
        cd.reg[r] = v;
        if (r == 8) cd.reg[4] &= v;
        if (r == 0x1d) cd.reg[4] &= ~TX;
        if (r == 0x1f) cd.reg[4] &= ~RX;
    }
}

static void reply(unsigned n)
{
    uint8_t check = 255;
    for (unsigned i = 0; i < n; i++) check -= cd.reply[i];
    cd.reply[n] = check;
    cd.len = n + 1;
    cd.pos = 0;
}

static unsigned akiko_lba(const uint8_t *p)
{
    unsigned frame = decimal(p[0]) * 4500 + decimal(p[1]) * 75 + decimal(p[2]);
    return frame < 150 ? 0 : frame - 150;
}

static unsigned position(void)
{
    return da.playing || da.ended ? da.lba : cd.sector;
}

static unsigned track_for(unsigned lba)
{
    unsigned i = cd_track_at(&disc, lba);
    return i && i == disc.tracks ? i - 1 : i;
}

static unsigned relative(unsigned lba, const cd_track_t *t)
{
    return lba < t->start ? t->start - lba : lba - t->start;
}

/* Reconstruct position Q from the cue sheet. Akiko alternates two
 * 128-byte buffers and signals completion once per 588 stereo frames. */
static void subcode(void)
{
    unsigned i = track_for(da.lba);
    const cd_track_t *t = &disc.track[i];
    uint8_t q[12] = {1, bcd(i + 1), da.lba >= t->start};
    msf(q + 3, relative(da.lba, t));
    msf(q + 7, da.lba + 150);
    uint16_t crc = 0;
    for (unsigned j = 0; j < 10; j++) {
        crc ^= q[j] << 8;
        for (int bit = 0; bit < 8; bit++) crc = (crc << 1) ^ ((crc & 0x8000) ? 0x1021 : 0);
    }
    q[10] = ~(crc >> 8);
    q[11] = ~crc;
    unsigned offset = (cd.reg[0x18] & 128) ^ 128;
    unsigned base = (address(0x14) & 0xfffc00) + 256 + offset;
    for (unsigned j = 0; j < 96; j++) {
        uint8_t bit = (q[j / 8] >> (7 - j % 8)) & 1;
        ami.chip[((base + j) & ami.chip_mask) ^ 1] = (bit << 6) | (q[2] ? 0 : 128);
    }
    chip_write16(base + 96, 0xffff);
    chip_write16(base + 98, 0);
    cd.reg[0x18] = offset + 100;
    cd.reg[4] |= 0x80;
}

static void command(const uint8_t *q)
{
    uint8_t *a = cd.reply;
    memset(a, 0, sizeof(cd.reply));
    a[0] = q[0];
    switch (q[0] & 15) {
    case 1:
        amiga_cd_stop();
        cd.reading = cd.scanning = false;
        break;
    case 2:
    case 3:
        if (da.playing && !da.paused) a[1] = 8;
        amiga_cd_pause((q[0] & 15) == 2);
        if ((q[0] & 15) == 2) cd.scanning = cd.reading = false;
        break;
    case 4: {
        unsigned start = akiko_lba(q + 1);
        amiga_cd_stop();
        cd.start = cd.sector = da.lba = start;
        cd.reading = disc.tracks && (q[7] & 0x80);
        cd.scanning = disc.tracks && !cd.reading && !(q[1] | q[2] | q[3]);
        cd.toc = 0;
        cd.period = (q[8] & 0x40) ? 104 : 208;
        cd.timer = cd.period;
        a[1] = !disc.tracks ? 0x80 : cd.reading ? 2 : 0;
        if (!cd.reading && (q[10] & 4)) {
            unsigned end = akiko_lba(q + 4);
            a[1] = play(start, end ? end : disc.count) ? 8 : 0x80;
        }
        break;
    }
    case 5:
        cd.scanning = disc.tracks != 0;
        cd.timer = 40;
        return;
    case 6: {
        unsigned lba = position(), i = track_for(lba);
        const cd_track_t *t = &disc.track[i];
        a[1] = !disc.tracks ? 0x80 : da.playing ? 8 : 0;
        a[3] = t->audio ? 1 : 0x41;
        a[4] = bcd(i + 1);
        a[5] = lba >= t->start;
        msf(a + 6, relative(lba, t));
        msf(a + 10, lba + 150);
        reply(15);
        return;
    }
    case 7:
        a[1] = disc.tracks ? 1 : 0x80;
        reply(20);
        return;
    default:
        a[1] = 0x80;
    }
    reply(2);
}

static void toc_entry(void)
{
    uint8_t *a = cd.reply;
    memset(a, 0, sizeof(cd.reply));
    a[0] = 6;
    unsigned i = cd.toc >= 3 ? cd.toc - 3 : 0;
    a[3] = disc.track[i].audio ? 1 : 0x41;
    a[5] = cd.toc >= 3 ? bcd(i + 1) : 0xa0 + cd.toc;
    if (cd.toc < 2) a[10] = cd.toc ? bcd(disc.tracks) : 1;
    else msf(a + 10, 150 + (cd.toc == 2 ? disc.count : disc.track[i].start));
    cd.toc = (cd.toc + 1) % (disc.tracks + 3);
    reply(15);
}

static void transfer(void)
{
    unsigned seq = cd.sector - cd.start;
    unsigned slot = seq & 15;
    uint8_t *mask = &cd.reg[0x21 - slot / 8];
    if (!(*mask & (1 << (slot & 7)))) return;
    uint8_t buf[2064] = {0};
    if (!cd_image_read(&disc, cd.sector, false, buf + 16)) {
        cd.reading = false;
        cd.reg[4] |= 2;
        return;
    }
    buf[3] = seq;
    memset(buf + 4, 255, 8);
    msf(buf + 12, 150 + cd.sector++);
    buf[15] = 1;
    unsigned base = (address(0x10) & 0xff0000) + slot * 4096;
    for (unsigned i = 0; i < sizeof(buf); i += 2)
        chip_write16(base + i, (buf[i] << 8) | buf[i + 1]);
    *mask &= ~(1 << (slot & 7));
    cd.reg[4] |= PBX;
}

static void cdtv_line(void);

void cd_line(void)
{
    if (ami.model == AMIGA_CDTV) {
        cdtv_line();
        if (cd_irq()) ami_set_intreq(INT_PORTS);
        return;
    }
    if (ami.model != AMIGA_CD32) return;
    uint8_t *r = cd.reg;
    unsigned base = address(0x14) & 0xfffc00;
    if (cd.timer) cd.timer--;
    if (!cd.len && (r[0x24] & 0x40) && r[0x19] != r[0x1d]) {
        uint8_t q[13] = {0};
        /* Multiple commands can share one TX write. The tail and head
         * are independent wrapping byte indices into the 256-byte ring. */
        unsigned tx = base + 512;
        unsigned op = ami.chip[((tx + r[0x19]) & ami.chip_mask) ^ 1] & 15;
        unsigned n = op == 4 ? 13 : op == 5 ? 3 : 2;
        if ((uint8_t)(r[0x1d] - r[0x19]) >= n) {
            uint8_t check = 0;
            for (unsigned i = 0; i < n; i++) {
                q[i] = ami.chip[((tx + r[0x19]++) & ami.chip_mask) ^ 1];
                check += q[i];
            }
            if (r[0x19] == r[0x1d]) r[4] |= TX;
            if (check == 255) command(q);
        }
    } else if (!cd.len && da.notify) {
        /* An unsolicited completion packet has no command sequence nibble. */
        cd.reply[0] = 4;
        cd.reply[1] = 0;
        reply(2);
        da.notify = false;
    } else if (!cd.len && cd.scanning && !cd.timer) {
        toc_entry();
        cd.timer = 208;
    }
    if (cd.len && (r[0x24] & 0x20)) {
        while (cd.pos < cd.len && r[0x1a] != r[0x1f])
            ami.chip[((base + r[0x1a]++) & ami.chip_mask) ^ 1] = cd.reply[cd.pos++];
        if (r[0x1a] == r[0x1f]) r[4] |= RX;
        if (cd.pos == cd.len) cd.len = 0;
    }
    if (cd.reading && !cd.timer && (r[0x24] & 4)) {
        transfer();
        cd.timer = cd.period;
    }
    if (cd_irq()) ami_set_intreq(INT_PORTS);
}

/* The CDTV uses binary minute/second/frame fields, unlike Akiko's BCD. */
static unsigned tv_addr(const uint8_t *p, bool time)
{
    if (!time) return (p[0] << 16) | (p[1] << 8) | p[2];
    unsigned frames = p[0] * 4500 + p[1] * 75 + p[2];
    return frames >= 150 ? frames - 150 : 0;
}

static void tv_put(uint8_t *p, unsigned addr, bool time)
{
    if (time) {
        p[0] = addr / 4500;
        p[1] = addr / 75 % 60;
        p[2] = addr % 75;
    } else {
        p[0] = addr >> 16;
        p[1] = addr >> 8;
        p[2] = addr;
    }
}

/* CDTV. The CR-511 receives seven-byte packets except for the one-byte
 * status command. TPI interrupt sources 2 and 3 announce a status
 * change and a response byte respectively. Data takes the DMAC path. */
static void tv_command(void)
{
    uint8_t *q = tv.cmd, *a = cd.reply;
    tv.n = 0;
    cd.pos = cd.len = 0;
    memset(a, 0, sizeof(cd.reply));
    switch (q[0]) {
    case 0:
    case 0x80: a[0] = 0xaa; a[1] = 0x55; cd.len = 2; break;
    case 0x81: a[0] = tv.status; cd.len = 1; break;
    case 0x82: cd.len = 6; break;
    case 0x83: memcpy(a,"MATSHITA0.96",12); cd.len = 12; break;
    case 0x87: {
        unsigned lba = position(), i = track_for(lba);
        const cd_track_t *t = &disc.track[i];
        bool time = q[1] & 2;
        a[0] = da.playing ? (da.paused ? 0x12 : 0x11) : da.ended ? 0x13 : 0x15;
        a[1] = t->audio ? 0x10 : 0x14;
        a[2] = i + 1;
        a[3] = lba >= t->start;
        tv_put(a + 5, lba + (time ? 150 : 0), time);
        tv_put(a + 9, relative(lba, t), time);
        cd.len = 13;
        break;
    }
    case 0x89:
        a[0] = 1;
        a[1] = disc.tracks;
        tv_put(a + 2, disc.count + 150, true);
        cd.len = 5;
        break;
    case 0x8a: {
        unsigned n = q[2];
        if (n > disc.tracks) {
            tv.status |= 0x10;
            tv.pending |= 4;
            return;
        }
        const cd_track_t *t = &disc.track[n ? n - 1 : 0];
        a[1] = t->audio ? 0x10 : 0x14;
        a[2] = n ? n : 1;
        a[3] = n ? 0 : disc.tracks;
        tv_put(a + 5, (n ? t->start : disc.count) + ((q[1] & 2) ? 150 : 0), q[1] & 2);
        cd.len = 8;
        break;
    }
    case 9:
    case 10:
    case 11: {
        bool ok;
        if (q[0] == 11) {
            ok = q[1] && q[1] <= disc.tracks && q[3] <= disc.tracks &&
                 play(disc.track[q[1]-1].start, q[3] ? disc.track[q[3]-1].start : disc.count);
        } else {
            unsigned end = tv_addr(q + 4, q[0] == 10);
            ok = play(tv_addr(q + 1, q[0] == 10), end ? end : disc.count);
        }
        tv.status = ok ? 0x65 : 0x11;
        tv.pending |= 4;
        return;
    }
    case 0x8b:
        amiga_cd_pause(!q[1]);
        break;
    case 1:
        amiga_cd_stop();
        amiga_cd_seek(tv_addr(q + 1, false));
        break;
    case 5:
        amiga_cd_stop();
        break;
    case 2:
        amiga_cd_stop();
        cd.sector = (q[1] << 16) | (q[2] << 8) | q[3];
        tv.left = q[4] * 256 + q[5];
        tv.offset = 0;
        cd.timer = 0;
        break;
    }
    if (cd.len) tv.pending |= 8;
    if (q[0] && q[0] < 0x80 && q[0] != 2) {
        tv.status = disc.tracks ? 0x69 : 0x11;
        tv.pending |= 4;
    }
}

static void tv_control(uint8_t r)
{
    if (r == 0xe1) tv.dma = true;
    if (r == 0xe3) tv.dma = false;
    if (r == 0xe5) tv.r[0x41] = 0;
}

uint8_t cdtv_read(uint8_t r)
{
    uint8_t v = tv.r[r];
    tv_control(r);
    switch (r) {
    case 0x93: v = 0xff; break; /* no optional SCSI controller */
    case 0x41: v |= 1; break;
    case 0xa1: case 0xa3: case 0xa5: case 0xa7:
        if (cd.pos < cd.len) v = cd.reply[cd.pos++];
        if (cd.pos < cd.len) tv.pending |= 8;
        else tv.pending &= ~8;
        break;
    case 0xb5: v = 0x1f; break; /* idle pins, edges latched in AIR */
    case 0xbf: v = tv.pending & tv.r[0xbb]; tv.pending &= ~v; break;
    }
    return v;
}

void cdtv_write(uint8_t r, uint8_t v)
{
    tv.r[r] = v;
    tv_control(r);
    if ((r & 0xf9) == 0xa1) {
        tv.cmd[tv.n++] = v;
        if (tv.n == 7 || tv.cmd[0] == 0x81) tv_command();
    }
}

static void cdtv_line(void)
{
    if (!tv.left || !tv.dma) return;
    if (cd.timer) {
        cd.timer--;
        return;
    }
    unsigned words = ((unsigned)tv.r[0x80] << 24) | (tv.r[0x81] << 16) |
                     (tv.r[0x82] << 8) | tv.r[0x83];
    unsigned dst = (tv.r[0x85] << 16) | (tv.r[0x86] << 8) | tv.r[0x87];
    /* The ROM can split a read between two DMA buffers in the middle
     * of a sector. Preserve the unread tail until the next start. */
    if (!tv.offset && !cd_image_read(&disc, cd.sector, false, tv.sector)) {
        tv.status = 0x11;
        tv.pending |= 4;
        tv.dma = false;
        tv.left = 0;
        return;
    }
    while (words && tv.offset < 2048) {
        chip_write16(dst, (tv.sector[tv.offset] << 8) | tv.sector[tv.offset + 1]);
        dst += 2;
        tv.offset += 2;
        words--;
    }
    for (unsigned i = 0; i < 4; i++) {
        tv.r[0x83 - i] = words >> (8 * i);
        tv.r[0x87 - i] = dst >> (8 * i);
    }
    if (tv.offset == 2048) {
        tv.offset = 0;
        cd.sector++;
        cd.timer = 207;
        if (!--tv.left) {
            tv.status = 0x69;
            tv.pending |= 4;
        }
    }
    if (!words) {
        tv.r[0x41] = (tv.r[0x43] & 0x10) ? 0xb0 : 0xa0;
        tv.dma = false;
    }
}
#endif
