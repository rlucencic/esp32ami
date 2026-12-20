/* The chip bus as seen through floating custom registers. No ROM needed. */
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include "amiga_internal.h"
#include "m68k.h"

static uint8_t chip[512 * 1024], slow[512 * 1024], rom[256 * 1024];
static int failures;

#define CHECK(cond, message) do { \
    if (!(cond)) { failures++; fprintf(stderr, "FAIL: %s\n", message); } \
} while (0)

void m68k_host_instruction(unsigned int pc) { (void)pc; }

static int s_watch_hits;
static uint32_t s_watch_addr, s_watch_value;
static int s_watch_bytes;

void ami_host_watch_hit(uint32_t addr, int bytes, uint32_t value)
{
    s_watch_hits++;
    s_watch_addr = addr;
    s_watch_bytes = bytes;
    s_watch_value = value;
}

static unsigned floating_word(void) { return m68k_read_memory_16(0xDFF0FA); }

/* The 68000's bus cycles: an instruction's accesses from `start` clocks
 * into the frame on a line from `line` with even slots taken (three in a
 * row, then single ones), through the callbacks' inline paths or (`slow`:
 * a blit started, none under way) bus_cycle()'s. Each access's remaining
 * cycles go into out[], then which t bus_waited_over() takes.
 */
extern int m68ki_initial_cycles, m68ki_remaining_cycles;

static int accesses(bool slow, int line, int start, int out[])
{
    static const int taken[] = { 8, 12, 16, 40, 100, 452 };
    int k = 0;
    ami.cpu_running = true;
    ami.cycle = 0;
    ami.line_start = line;
    bus_line_start();
    for (unsigned i = 0; i < sizeof(taken) / sizeof(taken[0]); i++) {
        bus_take(line + taken[i]);
    }
    if (slow) {
        bus_blit_started();
    }
    m68ki_remaining_cycles = 123456;
    m68k_read_memory_16(0xF80000);                  /* (an instruction before: not this one) */
    m68ki_initial_cycles = 1000 + start;
    m68ki_remaining_cycles = 1000;                  /* (the instruction's first access at `start`) */
    m68k_read_memory_16(0x2000);                    /* (works the slots' table out) */
    out[k++] = m68ki_remaining_cycles;
    m68k_read_memory_32(0x2004);
    out[k++] = m68ki_remaining_cycles;
    m68k_write_memory_16(0xC00100, 0x1234);
    out[k++] = m68ki_remaining_cycles;
    m68k_read_memory_8(0xF80001);                   /* (off the chip bus: counted, no wait) */
    out[k++] = m68ki_remaining_cycles;
    m68k_write_memory_32(0x2008, 0x12345678);
    out[k++] = m68ki_remaining_cycles;
    m68k_read_memory_8(0xC00201);
    out[k++] = m68ki_remaining_cycles;
    m68ki_remaining_cycles -= 12;                   /* (the next instruction) */
    m68k_write_memory_8(0x2001, 0x55);
    out[k++] = m68ki_remaining_cycles;
    m68k_read_memory_32(0xC00300);
    out[k++] = m68ki_remaining_cycles;
    ami.cycle = 100000;
    ami.cpu_running = false;
    for (int t = 0; t < 600; t += 2) {
        out[k++] = bus_waited_over(line + t);
    }
    return k;
}

/* The slot model: an access at colour clock h waits for the taken even
 * slots in a row from slot (h + 1) / 2 on, 4 clocks each (a line's slots
 * taken in any order, again and again); through the inline paths or
 * bus_cycle()'s. The accesses that wait otherwise.
 */
#define MODEL_SLOTS 116

static int slot_model_mismatches(bool slow)
{
    unsigned seed = 12345;
    int bad = 0;
    for (int round = 0; round < 300; round++) {
        bool taken[MODEL_SLOTS] = { false };
        ami.cpu_running = true;
        ami.cycle = 0;
        ami.line_start = 0;
        bus_line_start();
        seed = seed * 1103515245 + 12345;
        int count = (seed >> 16) % 80;
        for (int i = 0; i < count; i++) {
            seed = seed * 1103515245 + 12345;
            int e = (seed >> 16) % (MODEL_SLOTS + 4);   /* (a few past the line: ignored) */
            if (e < MODEL_SLOTS) {
                taken[e] = true;
            }
            bus_take(4 * e);
        }
        if (slow) {
            bus_blit_started();
        }
        for (int h = 0; h < 2 * MODEL_SLOTS; h++) {
            m68ki_remaining_cycles = 123456;
            m68k_read_memory_16(0xF80000);          /* (an instruction before) */
            m68ki_initial_cycles = 1000 + 2 * h;
            m68ki_remaining_cycles = 1000;
            m68k_read_memory_16(0x2000);
            int wait = 0;
            for (int e = (h + 1) / 2; e < MODEL_SLOTS && taken[e]; e++) {
                wait += 4;
            }
            bad += 1000 - m68ki_remaining_cycles != wait;
        }
    }
    ami.cpu_running = false;
    return bad;
}

static void check_scan_doubling(int first, uint16_t pixels[4])
{
    display_reset();
    display_write(0x08E, (first << 8) | 0x81, 0);
    display_write(0x090, 0x40C1, 0);
    display_write(0x092, 0x0038, 0);
    display_write(0x094, 0x00D0, 0);
    display_write(0x0E2, 0x2000, 0);
    display_write(0x0E6, 0x3000, 0);
    display_write(0x100, 0x2000, 0);
    display_write(0x108, (uint16_t)-40, 0);
    display_write(0x10A, 0, 0);
    display_write(0x1FC, 0x4000, 0);
    ami.line = first - 1;
    ami.line_start = ami.line * 454;
    display_line_start();
    display_write(0x182, 0x0F00, ami.line_start);
    display_write(0x184, 0x00F0, ami.line_start);
    display_line_end();
    for (ami.line = first; ami.line < first + 4; ami.line++) {
        ami.line_start = ami.line * 454;
        display_line_start();
        display_fetch();
        display_line_end();
    }
    display_frame_end();
    amiga_screen_signature();
    for (int i = 0; i < 4; i++) {
        uint16_t line[AMIGA_SCREEN_WIDTH];
        amiga_render_line_rgb565(2 * (first - 29 + i), line);
        pixels[i] = line[AMIGA_SCREEN_WIDTH / 2];
    }
}

/* A synthetic disc checks the guest-visible data path without system ROMs. */
static void check_optical(bool raw)
{
    char path[] = "/tmp/amiga-cd-XXXXXX";
    int fd = mkstemp(path);
    FILE *f = fd < 0 ? NULL : fdopen(fd, "wb");
    CHECK(f, "create test CD");
    if (!f) return;
    unsigned offset = 16 * 2048;
    if (raw) {
        uint8_t header[16] = {0};
        memset(header + 1, 0xff, 10);
        header[15] = 1;
        fwrite(header, 1, sizeof(header), f);
        fseek(f, 17 * 2352 - 1, SEEK_SET);
        fputc(0, f);
        offset = 16 * 2352 + 16;
    }
    fseek(f, offset, SEEK_SET);
    for (unsigned i = 0; i < 2048; i++) fputc(i & 255, f);
    fseek(f, offset + 1, SEEK_SET);
    fputs("CD001", f);
    fclose(f);
    CHECK(amiga_cd_insert(path), "insert data track");
    remove(path);
    cd_reset();
    CHECK(amiga_cd_path(), "disc survives reset");

    /* Akiko. Wrap TX around the end of the command ring, and let the
     * drive deliver the reply in two pieces like the CD32 ROM. */
    ami.model = AMIGA_CD32;
    uint8_t cmd[13] = {0x14, 0, 2, 0x16, 0, 2, 0x17, 0x80, 0x40, 0, 4, 0, 255};
    for (unsigned i = 0; i < 12; i++) cmd[12] -= cmd[i];
    for (unsigned i = 0; i < 13; i++) chip[(0x4200 + ((250 + i) & 255)) ^ 1] = cmd[i];
    m68k_write_memory_32(0xb80010, 0x10000);
    m68k_write_memory_32(0xb80014, 0x4000);
    cd_write(0x19, 250);
    cd_write(0x1d, 7);
    cd_write(0x1f, 1);
    cd_write(0x21, 1);
    cd_write(0x24, 0x6c);
    cd_write(8, 0x1c);
    cd_line();
    CHECK(cd_irq() && cd_read(0x19) == 7 && cd_read(0x1a) == 1, "Akiko TX/RX rings");
    cd_write(0x1f, 3);
    for (int i = 0; i < 110; i++) cd_line();
    CHECK(chip_read16(0x4000) == 0x1402 && chip_read16(0x4002) >> 8 == 0xe9, "Akiko reply checksum");
    CHECK(chip_read16(0x1000e) == 0x1601 && chip_read16(0x10010) == 0x0043 &&
          chip_read16(0x1080e) == 0xfeff && !cd_read(0x21), "Akiko Mode 1 sector");

    /* CDTV. One sector split across non-contiguous DMAC buffers. */
    ami.model = AMIGA_CDTV;
    cd_reset();
    autoconf_reset();
    autoconf_write8(0xe8004a, 0x90);
    autoconf_write8(0xe80048, 0xe0);
    CHECK(cdtv_base == 0xe90000, "CDTV DMAC configured");
    const uint8_t read[] = {2, 0, 0, 16, 0, 1, 0};
    for (unsigned i = 0; i < sizeof(read); i++) m68k_write_memory_8(0xe900a1, read[i]);
    m68k_write_memory_16(0xe90042, 0x90);
    m68k_write_memory_32(0xe90080, 4);
    m68k_write_memory_32(0xe90084, 0x20000);
    m68k_write_memory_16(0xe900e0, 0);
    cd_line();
    CHECK(cd_irq() && chip_read16(0x20006) == 0x0607, "CDTV terminal count");
    m68k_write_memory_16(0xe900e4, 0);
    m68k_write_memory_32(0xe90080, 1020);
    m68k_write_memory_32(0xe90084, 0x30000);
    m68k_write_memory_16(0xe900e0, 0);
    cd_line();
    CHECK(chip_read16(0x30000) == 0x0809 && chip_read16(0x307f6) == 0xfeff &&
          amiga_cd_reads() == 2, "CDTV resumes at the next word");
    amiga_cd_eject();
    CHECK(!amiga_cd_path(), "CD eject");
}

static void check_pad(void)
{
    static const unsigned buttons[] = {
        AMIGA_JOY_FIRE2, AMIGA_JOY_FIRE, AMIGA_JOY_YELLOW, AMIGA_JOY_GREEN,
        AMIGA_JOY_FORWARD, AMIGA_JOY_REVERSE, AMIGA_JOY_PLAY
    };
    ami.model = AMIGA_CD32;
    cia_write(&cia[0], 0, 0x80);
    cia_write(&cia[0], 2, 0x80);
    for (unsigned n = 0; n < 7; n++) {
        amiga_joystick(buttons[n]);
        custom_write(0x034, 0x3000, 0, false);
        custom_write(0x034, 0x2000, 0, false);
        amiga_joystick(0);
        for (unsigned i = 0; i < 9; i++) {
            CHECK(!(custom_read(0x016) & 0x4000) == (i == n || i == 8), "CD32 serial pad bit");
            cia_write(&cia[0], 0, 0);
            cia_write(&cia[0], 0, 0x80);
        }
    }
    custom_write(0x034, 0x3000, 0, false);
    amiga_joystick(AMIGA_JOY_FIRE | AMIGA_JOY_FIRE2);
    CHECK(!(input_fire() & 0x80) && (input_pot_low() & 0x4000), "parallel pad buttons");
    amiga_joystick(0);
}

static void i2c(int scl, int sda)
{
    m68k_write_memory_8(0xb80030, scl * 128 + sda * 64);
}

static void start_i2c(void)
{
    i2c(0, 1);
    i2c(1, 1);
    i2c(1, 0);
    i2c(0, 0);
}

static void stop_i2c(void)
{
    i2c(0, 0);
    i2c(1, 0);
    i2c(1, 1);
}

static void send_i2c(unsigned byte)
{
    for (unsigned mask = 128; mask; mask >>= 1) {
        i2c(0, !!(byte & mask));
        i2c(1, !!(byte & mask));
        i2c(0, !!(byte & mask));
    }
    m68k_write_memory_8(0xb80032, 0x80);
    i2c(1, 1);
    CHECK(!(m68k_read_memory_8(0xb80030) & 64), "EEPROM acknowledge");
    i2c(0, 1);
    m68k_write_memory_8(0xb80032, 0xc0);
}

static unsigned recv_i2c(bool last)
{
    unsigned v = 0;
    m68k_write_memory_8(0xb80032, 0x80);
    for (unsigned bit = 0; bit < 8; bit++) {
        i2c(1, 1);
        v = (v << 1) | !!(m68k_read_memory_8(0xb80030) & 64);
        i2c(0, 1);
    }
    m68k_write_memory_8(0xb80032, 0xc0);
    i2c(0, last);
    i2c(1, last);
    i2c(0, last);
    return v;
}

static void check_nv(void)
{
    ami.model = AMIGA_CD32;
    cd_reset();
    m68k_write_memory_8(0xb80032, 0xc0);
    start_i2c();
    send_i2c(0xa6);
    send_i2c(0x3e);
    send_i2c(0x5a);
    send_i2c(0xa5);
    send_i2c(0x42);
    stop_i2c();
    size_t size;
    uint8_t *saved = amiga_console_nv(AMIGA_CD32, &size);
    CHECK(size == 1024 && saved[0x330] == 0x42 && amiga_console_dirty(AMIGA_CD32), "EEPROM page wrap");
    cd_reset();
    m68k_write_memory_8(0xb80032, 0xc0);
    start_i2c();
    send_i2c(0xa6);
    send_i2c(0x3e);
    start_i2c();
    send_i2c(0xa7);
    CHECK(recv_i2c(false) == 0x5a && recv_i2c(true) == 0xa5, "EEPROM sequential read");
    stop_i2c();
    ami.model = AMIGA_CDTV;
    m68k_write_memory_16(0xdc87fe, 0x4321);
    cd_reset();
    CHECK(m68k_read_memory_16(0xdcfffe) == 0x4321 && amiga_console_dirty(AMIGA_CDTV), "CDTV SRAM mirror");
}

static void check_audio(void)
{
    char dir[] = "/tmp/amiga-mix-XXXXXX";
    if (!mkdtemp(dir)) {
        CHECK(false, "temporary CD directory");
        return;
    }
    char bin[128], sheet[128];
    snprintf(bin, sizeof(bin), "%s/track one.bin", dir);
    snprintf(sheet, sizeof(sheet), "%s/test.cue", dir);
    FILE *f = fopen(bin, "wb");
    CHECK(f, "create raw tracks");
    if (!f) return;
    fseek(f, 18 * 2352, SEEK_SET);
    for (int i = 0; i < 588 * 3; i++) {
        uint8_t pair[] = {i / 588, 0x10, 0x00, 0xe0};
        fwrite(pair, 1, 4, f);
    }
    fclose(f);
    f = fopen(sheet, "w");
    CHECK(f, "create cue");
    if (!f) return;
    fputs("FILE \"track one.bin\" BINARY\n TRACK 01 MODE1/2352\n INDEX 01 00:00:00\n"
          " TRACK 02 AUDIO\n INDEX 00 00:00:17\n INDEX 01 00:00:18\n", f);
    fclose(f);
    CHECK(amiga_cd_insert(sheet) && amiga_cd_tracks() == 2, "mixed-mode CUE");
    ami.model = AMIGA_CD32;
    cd_reset();
    CHECK(!amiga_cd_play(1) && amiga_cd_play(2), "only play audio");
    int32_t l = 100, r = -100;
    cd_mix(&l, &r);
    CHECK(l == 4196 && r == -8292, "CD-DA adds signed stereo to Paula");
    amiga_cd_pause(true);
    for (int n = 0; n < 600; n++) cd_mix(&l, &r);
    CHECK(l == 4196 && r == -8292 && amiga_cd_position() == 18, "pause holds cursor");
    CHECK(amiga_cd_seek(20) && !amiga_cd_seek(21), "seek and lead-out bounds");
    amiga_cd_pause(false);
    audio_reset();
    amiga_audio_enable(true);
    audio_write(0xa6, 300);
    audio_write(0xa8, 64);
    audio_write(0xaa, 0x7f7f);
    audio_line();
    int16_t out[2];
    CHECK(amiga_audio_render(out, 1) == 1 && out[0] > 4098 && out[1] == -8192, "Paula and CD stereo output");
    for (int n = 0; n < 220; n++) audio_line();
    CHECK(!strcmp(amiga_cd_state(), "stopped") && amiga_cd_position() == 21, "CD-DA end");
    amiga_audio_enable(false);

    /* Exercise the ROM's command paths as well as manual playback. */
    ami.model = AMIGA_CDTV;
    cd_reset();
    uint8_t play[] = {11, 2, 1, 0, 0, 0, 0};
    for (unsigned i = 0; i < 7; i++) cdtv_write(0xa1, play[i]);
    CHECK(!strcmp(amiga_cd_state(), "playing") && amiga_cd_position() == 18, "CDTV play track");
    for (unsigned i = 0; i < 7; i++) cdtv_write(0xa1, i ? 0 : 0x8b);
    CHECK(!strcmp(amiga_cd_state(), "paused"), "CDTV pause");
    ami.model = AMIGA_CD32;
    cd_reset();
    uint8_t q[13] = {0x14, 0, 2, 0x18, 0, 2, 0x21, 0, 0, 0, 4, 0, 255};
    for (unsigned i = 0; i < 12; i++) q[12] -= q[i];
    for (unsigned i = 0; i < 13; i++) chip[(0x200 + i) ^ 1] = q[i];
    cd_write(0x1d, 13);
    cd_write(0x24, 0x60);
    cd_line();
    CHECK(!strcmp(amiga_cd_state(), "playing") && amiga_cd_position() == 18, "CD32 play MSF");
    cd_write(0x24, 0xe0);
    cd_write(8, 0x80);
    for (int n = 0; n < 588; n++) cd_mix(&l, &r);
    CHECK(cd_irq() && cd_read(0x18) == 228 && chip_read16(0x1e0) == 0xffff, "CD32 subcode DMA");
    cd_write(0x18, 0);
    CHECK(!cd_irq(), "CD32 subcode acknowledgement");
    for (int n = 0; n < 588; n++) cd_mix(&l, &r);
    CHECK(cd_irq() && cd_read(0x18) == 100, "CD32 alternating subcode buffers");
    amiga_cd_eject();
    CHECK(!strcmp(amiga_cd_state(), "stopped"), "eject stops playback");
    remove(sheet);
    remove(bin);
    rmdir(dir);
}

int main(void)
{
    memset(&ami, 0, sizeof(ami));
    ami.addr_mask = 0xffffff;
    ami.chip = chip;
    ami.chip_size = sizeof(chip);
    ami.chip_mask = sizeof(chip) - 1;
    ami.slow = slow;
    ami.slow_size = sizeof(slow);
    ami.rom = rom;
    ami.rom_size = sizeof(rom);
    mem_update_map();

    m68k_write_memory_16(0x1000, 0x6602);
    CHECK(floating_word() == 0x6602, "chip RAM word write drives the bus");
    m68k_write_memory_8(0x1001, 0x55);
    CHECK(floating_word() == 0x5555, "68000 byte write drives both lanes");
    m68k_read_memory_8(0x1000);
    CHECK(floating_word() == 0x6655, "chip RAM byte read drives its whole word");
    m68k_write_memory_32(0x1000, 0x12345678);
    CHECK(floating_word() == 0x5678, "long write leaves its second word on the bus");
    m68k_write_memory_16(0xC01000, 0xABCD);
    m68k_read_memory_16(0x1000);
    CHECK(floating_word() == 0x1234, "chip RAM word read replaces the bus word");
    m68k_read_memory_16(0xC01000);
    CHECK(floating_word() == 0xABCD, "slow RAM reads share the chip bus");
    m68k_read_memory_32(0x1000);
    CHECK(floating_word() == 0x5678, "long read leaves its second word on the bus");
    m68k_read_memory_16(0xF80000);
    CHECK(floating_word() == 0x5678, "ROM reads on the CPU bus leave the chip bus alone");

    /* Steel Empire probes at 1 KB intervals, landing on write-only
     * mirrors. Its following opcode fetch must break the apparent RAM. */
    m68k_write_memory_8(0xC801D8, 0x55);
    CHECK(m68k_read_memory_8(0xC801D8) == 0x55, "floating byte after a custom write");
    m68k_read_memory_16(0xC01000);   /* stand in for the next opcode fetch */
    CHECK(m68k_read_memory_8(0xC801D8) != 0x55, "custom mirror must not pass a RAM probe");

    /* Without individual DMA bus values, OCS's missing ID uses the
     * undriven-bus fallback, independent of the last opcode's bit 2. */
    m68k_write_memory_16(0x1000, 0x51C9);
    m68k_read_memory_16(0x1000);
    CHECK(custom_read(0x07C) == 0xFFFF, "OCS must not identify AGA from an opcode word");
    ami.ecs = true;
    CHECK(custom_read(0x07C) == 0xFFFC, "ECS Denise ID");
    ami.aga = true;
    CHECK(custom_read(0x07C) == 0x00F8, "AGA Lisa ID");

    /* The inline paths wait as bus_cycle() does: every start on a line,
     * before it and past its end; then one case against the slot model */
    ami.ecs = ami.aga = false;
    int quick[400], slow_way[400], n = 0, differ = 0;
    for (int line = 0; line <= 454; line += 454) {
        for (int start = line - 24; start < line + 480; start += 2) {
            n = accesses(false, line, start, quick);
            accesses(true, line, start, slow_way);
            differ += memcmp(quick, slow_way, n * sizeof(int)) != 0;
        }
    }
    CHECK(differ == 0, "inline bus cycles wait as bus_cycle() does");
    accesses(false, 0, 4, quick);
    /* from 4: the word at h 2 free; the long's words at h 4 (slots 2-4
     * taken: 12) and h 12; the next long's second word at h 20 (slot 10:
     * 4), then the next instruction's long the same */
    CHECK(quick[0] == 1000 && quick[1] == 988, "a long's first word waits past three taken slots");
    CHECK(quick[4] == 984 && quick[7] == 968, "a long's second word waits for its slot");
    int waited = 0;
    for (int t = 0; t < 300; t++) {
        waited += quick[8 + t] << (t == 21 || t == 22 ? 0 : 8);
    }
    CHECK(waited == 2, "the last access waited from 40 to 44");
    CHECK(slot_model_mismatches(false) == 0, "inline waits follow the slot model");
    CHECK(slot_model_mismatches(true) == 0, "bus_cycle()'s waits follow the slot model");

    /* AMI_WATCH: a CPU write covering the address reports once */
    setenv("AMI_WATCH", "1234", 1);
    mem_watch_reload();
    s_watch_hits = 0;
    ami.frames = 0;
    m68k_write_memory_16(0x1234, 0xABCD);
    CHECK(s_watch_hits == 1 && s_watch_addr == 0x1234 && s_watch_bytes == 2 &&
          s_watch_value == 0xABCD, "AMI_WATCH stops on a covering word write");
    s_watch_hits = 0;
    m68k_write_memory_16(0x2000, 0);
    CHECK(s_watch_hits == 0, "AMI_WATCH ignores other addresses");
    unsetenv("AMI_WATCH");
    mem_watch_reload();

    ami.model = AMIGA_A1200;
    ami.cpu_shift = 1;
    ami.slow_size = 0;
    ami.intreq = 0;
    mem_update_map();
    m68k_write_memory_8(0xCFF09C, 0xFF);
    m68k_write_memory_16(0xD0009C, 0x8020);
    CHECK(m68k_read_memory_16(0xDFF01E) == 0, "A1200 leaves the C0-D7 ranges off the custom bus");
    m68k_write_memory_16(0xDF009C, 0x8020);
    CHECK(m68k_read_memory_16(0xDFF01E) == 0x0020, "A1200 mirrors custom registers throughout DFxxxx");

    m68k_write_memory_32(0x1000, 0x12345678);
    m68k_write_memory_16(0x1004, 0x9ABC);
    CHECK(m68k_read_memory_16(0x1001) == 0x3456, "68EC020 reads an odd word in big-endian order");
    CHECK(m68k_read_memory_32(0x1001) == 0x3456789A, "68EC020 reads an odd long in big-endian order");
    m68k_write_memory_16(0x1001, 0xABCD);
    CHECK(m68k_read_memory_32(0x1000) == 0x12ABCD78, "68EC020 odd word write preserves adjacent bytes");

    m68k_write_memory_16(0x00FFFE, 0xAB12);
    m68k_write_memory_32(0x010000, 0x345678CD);
    CHECK(m68k_read_memory_16(0x00FFFF) == 0x1234, "68EC020 reads an odd word across banks");
    CHECK(m68k_read_memory_32(0x00FFFF) == 0x12345678, "68EC020 reads an odd long across banks");
    m68k_write_memory_32(0x00FFFF, 0xDEADBEEF);
    CHECK(m68k_read_memory_16(0x00FFFE) == 0xABDE &&
          m68k_read_memory_32(0x010000) == 0xADBEEFCD, "68EC020 odd long write preserves adjacent bytes across banks");
    rom[sizeof(rom) - 2] = 0xA5;
    m68k_write_memory_16(0x000000, 0x1234);
    CHECK(m68k_read_memory_16(0xFFFFFF) == 0xA512, "68EC020 odd word read wraps at the 24-bit address boundary");

    ami.aga = ami.ecs = true;
    memset(chip + 0x2000, 0xFF, 40);
    memset(chip + 0x2028, 0, 40);
    memset(chip + 0x3000, 0, 40);
    memset(chip + 0x3028, 0xFF, 40);
    const uint16_t doubled[] = { 0xF800, 0xF800, 0x07E0, 0x07E0 };
    uint16_t pixels[4];
    display_init(NULL);
    for (int first = 29; first <= 30; first++) {
        check_scan_doubling(first, pixels);
        CHECK(memcmp(pixels, doubled, sizeof(pixels)) == 0, "AGA scan doubling repeats both planes for either window parity");
    }

    m68k_write_memory_16(0x000004, 0x1234);
    for (int model = AMIGA_A600; model <= AMIGA_A1200; model++) {
        ami.model = model;
        ami.ovl = true;
        cia_reset();
        mem_update_map();
        m68k_write_memory_8(0xBFD100, 0xFF);
        CHECK(amiga_peek16(0x000004) == amiga_peek16(0xF80004), "CIA-B leaves the Gayle reset overlay active");
        m68k_write_memory_8(0xBFE101, 0xFF);
        CHECK(amiga_peek16(0x000004) == 0x1234, "The first CIA-A write clears the Gayle reset overlay");
        m68k_write_memory_8(0xBFE201, 0x01);
        m68k_write_memory_8(0xBFE001, 0x01);
        CHECK(amiga_peek16(0x000004) == 0x1234, "Gayle cannot re-enable the overlay through CIA-A port A");
    }
    ami.model = AMIGA_A500;
    ami.cpu_shift = 0;
    m68k_write_memory_8(0xBFE001, 0x01);
    CHECK(amiga_peek16(0x000004) == amiga_peek16(0xF80004), "CIA-A port A enables the A500 overlay");
    m68k_write_memory_8(0xBFE001, 0x00);
    CHECK(amiga_peek16(0x000004) == 0x1234, "CIA-A port A clears the A500 overlay");

    copper_reset();
    ami.dmacon = ami.intreq = 0;
    m68k_write_memory_32(0x1000, 0x009C8020); /* Old list sets the vertical blank request. */
    m68k_write_memory_32(0x1004, 0xFFFFFFFE);
    m68k_write_memory_32(0x2000, 0x009C8040); /* New list sets the blitter request. */
    m68k_write_memory_32(0x2004, 0xFFFFFFFE);
    copper_write(0x082, 0x1000, 0, false);
    copper_vblank();
    copper_write(0x082, 0x2000, 8, false);
    custom_write(0x096, 0x8280, 16, false);
    copper_run(28, 28);
    CHECK(ami.intreq == 0x0040, "Copper reloads the current COP1LC when DMA starts after vertical blank");

    static uint16_t extension[EXT_ROM_SIZE / 2];
    extension[0] = 0x1114;
    ami.ext = (uint8_t *)extension;
    ami.model = AMIGA_CDTV;
    mem_update_map();
    CHECK(m68k_read_memory_16(0xF00000) == 0x1114, "CDTV extension at F00000");

    ami.model = AMIGA_CD32;
    ami.cpu_shift = 1;
    mem_update_map();
    CHECK(m68k_read_memory_16(0xE00000) == 0x1114, "CD32 extension at E00000");
    CHECK(m68k_read_memory_32(0xB80000) == 0xC0CACAFE, "Akiko ID");
    for (int i = 0; i < 8; i++) {
        m68k_write_memory_32(0xB80038, 0x01020408);
    }
    for (int i = 0; i < 8; i++) {
        uint32_t wanted = i < 4 ? 0x88888888u >> i : 0;
        CHECK(m68k_read_memory_32(0xB80038) == wanted, "Akiko bitplane order");
    }

    check_optical(false);
    check_optical(true);
    check_pad();
    check_nv();
    check_audio();
    puts(failures ? "chip bus checks failed" : "all chip bus checks passed");
    return failures != 0;
}
