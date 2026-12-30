/*
 * The Amiga: reset, the frame loop and Paula's interrupt logic.
 *
 * A frame is a line at a time; within a line the 68000 runs up to the next
 * event (the bitplane fetch, the copper, the blitter's end, a CIA timer's
 * underflow) and the event is handled, until the line's end, where Denise
 * draws the line.
 */
#include <stdio.h>
#include <string.h>
#include "m68k.h"
#include "amiga_internal.h"
#include "emudbg.h"
#include "jit.h"

amiga_t ami;

/* ---- Interrupts ---- */

void ami_update_irq(void)
{
    uint16_t active = ami.intena & ami.intreq & 0x3FFF;
    int level = 0;
    if ((ami.intena & INT_INTEN) && active) {
        level = (active & 0x2000) ? 6 :
                (active & 0x1800) ? 5 :
                (active & 0x0780) ? 4 :
                (active & 0x0070) ? 3 :
                (active & 0x0008) ? 2 : 1;
    }
    if (level != ami.ipl) {
        bool raised = level > ami.ipl;
        ami.ipl = level;
        m68k_set_irq(level);
        /* Musashi only samples the interrupt lines as a slice starts */
        if (raised) {
            ami_cpu_wake();
        }
    }
}

void ami_set_intreq(uint16_t bits)
{
    ami.intreq |= bits;
    ami_update_irq();
}

void ami_cpu_wake(void)
{
    if (ami.cpu_running) {
        m68k_end_timeslice();
    }
}

/* ---- Musashi's hooks ---- */

/* ILLEGAL + a function word in the hard disk board's ROM: its native code */
int m68k_host_illegal(int opcode)
{
    return opcode == 0x4AFC && hdboard_native();
}

void (*amiga_exception_hook)(unsigned int vector);

void m68k_host_exception(unsigned int vector)
{
    if (amiga_exception_hook) {
        amiga_exception_hook(vector);
    }
}

void m68k_host_halted(void)
{
    if (ami.halted) {
        return;
    }
    ami.halted = true;
    AMI_LOGW("CPU halted (double bus fault): PC $%08lx, SR $%04x, SSP $%08lx",
             (unsigned long)(m68k_get_reg(NULL, M68K_REG_PPC) & ami.addr_mask),
             m68k_get_reg(NULL, M68K_REG_SR), (unsigned long)m68k_get_reg(NULL, M68K_REG_ISP));
}

static int int_ack(int level)
{
    (void)level;
    return M68K_INT_ACK_AUTOVECTOR;
}

/* RESET: the CIAs (the ROM overlay comes back), the custom chips */
static void reset_instruction(void)
{
    memset(&ami.akiko, 0, sizeof(ami.akiko));
#ifndef ESP_PLATFORM
    cd_reset();
#endif
    cia_reset();
    ami.ovl = true;
    hdboard_reset();
    autoconf_reset();               /* (the boards too: Kickstart configures them again) */
    gayle_reset();
#ifdef AMI_32BIT
    if (ami.cpu32) {
        a3000_reset(false);
        sdmac_reset();
        rtg_reset();
    }
#endif
    mem_update_map();
    custom_reset();
    copper_reset();
    floppy_reset();
}

/* ---- The debugger (emudbg.h) ---- */

static uint8_t dbg_peek(void *ctx, uint32_t a)
{
    (void)ctx;
    return amiga_peek8(a);
}

static void dbg_poke(void *ctx, uint32_t a, uint8_t v)
{
    (void)ctx;
    amiga_poke8(a, v);
}

static emudbg_cpu_t s_dbg_cpus[] = {
    { .name = "68000", .arch = &emudbg_arch_68000, .peek = dbg_peek, .poke = dbg_poke },
};

static void dbg_where(char *buf, size_t len)
{
    snprintf(buf, len, "frame %lu, line %d", (unsigned long)ami.frames, ami.line);
}

static void dbg_screen(int *width, int *height)
{
    *width = display_dbg_frame();
    *height = amiga_screen_height();
}

static emudbg_machine_t s_dbg = {
    .name = "Amiga",
    .cpus = s_dbg_cpus,
    .cpu_count = 1,
    .where = dbg_where,
    .reset = amiga_reset,
    .screen = dbg_screen,
    .render_line = display_dbg_line,
    .type = amiga_type,
};

/* ---- Kickstart ---- */

bool amiga_kickstart_version(const uint8_t *k, uint32_t size, int *major, int *minor)
{
    if ((size != 256 * 1024 && size != 512 * 1024) || k[0] != 0x11 || (k[1] != 0x11 && k[1] != 0x14)) {
        return false;
    }
    uint32_t sum = 0;
    for (uint32_t i = 0; i < size; i += 4) {
        uint32_t w = ((uint32_t)k[i] << 24) | (k[i + 1] << 16) | (k[i + 2] << 8) | k[i + 3];
        uint32_t t = sum + w;
        sum = t + (t < sum);
    }
    if (sum != 0xFFFFFFFF) {
        return false;
    }
    *major = (k[12] << 8) | k[13];
    *minor = (k[14] << 8) | k[15];
    return true;
}

/* ---- Setup and reset ---- */

void *ami_malloc_big(size_t n)
{
    void *p = ami_malloc(n);
#ifdef AMI_JIT
    if (!p) {
        jit_release();
        p = ami_malloc(n);
    }
#endif
    return p;
}

bool amiga_init(const amiga_config_t *config)
{
    int major, minor;
    if (!amiga_kickstart_version(config->kickstart, config->kickstart_size, &major, &minor)) {
        AMI_LOGW("not a Kickstart image (%lu bytes)", (unsigned long)config->kickstart_size);
        return false;
    }
    memset(&ami, 0, sizeof(ami));
    ami.model = config->model;
#ifdef AMI_32BIT
    ami.cpu32 = config->model == AMIGA_A3000 || config->model == AMIGA_A4000;
#endif
    ami.addr_mask = ami.cpu32 ? 0xFFFFFFFFu : 0xFFFFFFu;
    ami.ecs = config->ecs || (config->model == AMIGA_A1200 || config->model == AMIGA_CD32) || ami.cpu32;
    ami.aga = (config->model == AMIGA_A1200 || config->model == AMIGA_CD32) || config->model == AMIGA_A4000;
    ami.cpu_shift = (config->model == AMIGA_A1200 || config->model == AMIGA_CD32) ? 1 : ami.cpu32 ? 2 : 0;
#ifdef AMI_32BIT
    if (ami.cpu32) {
        ami.cpu_mhz = config->cpu_mhz == 16 ? 16 : 25;
        ami.cpu_num = ami.cpu_mhz == 16 ? 9 : 7;
        ami.cpu_den = ami.cpu_mhz == 16 ? 4 : 2;
        ami.fpu = config->fpu ? config->fpu : (ami.cpu_mhz == 16 ? 1 : 2);
        ami.mb_fast = config->mb_fast;
        ami.mb_fast_size = config->mb_fast ? config->mb_fast_size : 0;
        ami.mb_fast_base = ami.mb_fast_size ? 0x08000000u - ami.mb_fast_size : 0;
        ami.z3_fast = config->z3_fast;
        ami.z3_fast_size = config->z3_fast ? config->z3_fast_size : 0;
        ami.rtg_vram = config->rtg_vram;
    }
#endif
    ami.ntsc = config->ntsc;
    ami.chip = config->chip;
    ami.chip_size = config->chip_size;
    ami.chip_mask = config->chip_size - 1;
    ami.slow = config->slow;
    ami.slow_size = config->slow ? config->slow_size : 0;
    ami.fast = config->fast;
    ami.fast_size = config->fast ? config->fast_size : 0;
    ami.rom = config->rom;
    ami.rom_size = config->kickstart_size;
    ami.serial = config->serial;
    ami.kick_major = major;
    ami.kick_minor = minor;
    rtc_init(config->rtc_offset, config->rtc_changed, major < 36, config->rtc_before_2000);

    /* the working copies, each word in host order (in place too: each
     * word's bytes read before it's written) */
    for (uint32_t i = 0; i < ami.rom_size; i += 2) {
        *(uint16_t *)(ami.rom + i) = (uint16_t)((config->kickstart[i] << 8) | config->kickstart[i + 1]);
    }
    ami.ext = config->extension && config->ext_rom ? config->ext_rom : NULL;
    for (uint32_t i = 0; ami.ext && i < EXT_ROM_SIZE; i += 2) {
        *(uint16_t *)(ami.ext + i) = (uint16_t)((config->extension[i] << 8) | config->extension[i + 1]);
    }

    display_init(config->picture);

    m68k_init();
    /* (the type before the tables' copies: they take its cycle counts) */
#ifdef AMI_32BIT
    bool is_040 = ami.model == AMIGA_A4000 && config->cpu_type == 0;
    m68k_set_cpu_type(is_040          ? M68K_CPU_TYPE_68040
                      : ami.cpu32     ? M68K_CPU_TYPE_68030
                      : ami.cpu_shift ? M68K_CPU_TYPE_68EC020
                                      : M68K_CPU_TYPE_68000);
    m68k_set_fpu(ami.model == AMIGA_A3000 ? ami.fpu : 0);
    s_dbg_cpus[0].name = is_040                                     ? "68040"
                         : ami.model == AMIGA_A4000                 ? "68EC030"
                         : ami.cpu32                                ? "68030"
                         : ami.cpu_shift                            ? "68EC020"
                                                                    : "68000";
#else
    m68k_set_cpu_type(ami.cpu_shift ? M68K_CPU_TYPE_68EC020 : M68K_CPU_TYPE_68000);
    s_dbg_cpus[0].name = ami.cpu_shift ? "68EC020" : "68000";
#endif
    /* The 68000's memory cycles fall on the chip bus's slots (2 colour
     * clocks): code running from chip RAM takes whole multiples of 4 clocks
     * an instruction (xSysInfo measured 10.3 MHz on Musashi's bare counts)
     */
    static void *tables;
    if (!tables) {
        tables = config->opcode_tables ? config->opcode_tables : ami_malloc(AMIGA_OPCODE_TABLES_SIZE);
    }
    if (tables) {
        m68k_use_table_copies(tables);
        uint8_t *cycles = (uint8_t *)tables + 0x10000 * sizeof(void *);
        for (int op = 0; op < 0x10000 && !ami.cpu_shift; op++) {
            cycles[op] = (uint8_t)((cycles[op] + 3) & ~3);
        }
    }
    m68k_set_int_ack_callback(int_ack);
    m68k_set_reset_instr_callback(reset_instruction);

    AMI_LOGI("Kickstart %d.%d, %s, %lu KB chip RAM%s%s, %s %s", major, minor, s_dbg_cpus[0].name,
             (unsigned long)(ami.chip_size / 1024), ami.slow_size ? ", 512 KB slow RAM" : "",
             ami.fast_size ? ", fast RAM" : "", ami.aga ? "AGA" : ami.ecs ? "ECS" : "OCS", ami.ntsc ? "NTSC" : "PAL");

    amiga_reset();
    emudbg_set_machine(&s_dbg);
    return true;
}

void amiga_reset(void)
{
    memset(ami.chip, 0, ami.chip_size);
    if (ami.slow) {
        memset(ami.slow, 0, ami.slow_size);
    }
    if (ami.fast) {
        memset(ami.fast, 0, ami.fast_size);
    }
#ifdef AMI_32BIT
    if (ami.mb_fast) {
        memset(ami.mb_fast, 0, ami.mb_fast_size);
    }
    if (ami.z3_fast) {
        memset(ami.z3_fast, 0, ami.z3_fast_size);
    }
#endif
    ami.cycle = 0;
    ami.cpu_rem = 0;
    ami.cpu_running = false;
    ami.line = 0;
    ami.line_start = 0;
    ami.lines = ami.ntsc ? 263 : 313;
    ami.lof = true;
    ami.long_lines = false;
    ami.lol0 = false;
    ami.e_phase = 0;
    ami.frames = 0;
    ami.halted = false;
    ami.ipl = 0;
    ami.stall = 0;
    ami.ovl = true;
    hdboard_reset();
    autoconf_reset();
    gayle_reset();
#ifdef AMI_32BIT
    if (ami.cpu32) {
        a3000_reset(true);
        sdmac_reset();
        rtg_reset();
    }
#endif
    mem_update_map();
    memset(&ami.akiko, 0, sizeof(ami.akiko));
#ifndef ESP_PLATFORM
    cd_reset();
#endif
    cia_reset();
    custom_reset();
    copper_reset();
    blitter_reset();
    display_reset();
    floppy_reset();
    input_reset();
    audio_reset();
    wait_reset();
    m68k_set_irq(0);
    mem_cpu_reset();
    m68k_pulse_reset();
}

/* The reset line (the keyboard's Ctrl-Amiga-Amiga): the CPU and the chips
 * start again, memory stays (Kickstart warm-starts)
 */
static void warm_reset(void)
{
    ami.halted = false;
    ami.ipl = 0;
    ami.ovl = true;
    hdboard_reset();
    autoconf_reset();
    gayle_reset();
#ifdef AMI_32BIT
    if (ami.cpu32) {
        a3000_reset(false);
        sdmac_reset();
        rtg_reset();
    }
#endif
    mem_update_map();
    memset(&ami.akiko, 0, sizeof(ami.akiko));
#ifndef ESP_PLATFORM
    cd_reset();
#endif
    cia_reset();
    custom_reset();
    copper_reset();
    blitter_reset();
    floppy_reset();
    input_reset();
    audio_reset();
    wait_reset();
    m68k_set_irq(0);
    mem_cpu_reset();
    m68k_pulse_reset();
}

/* ---- The frame loop ---- */

static inline bool on_cpu_bus(uint32_t pc)
{
    pc &= ami.addr_mask;
#ifdef AMI_32BIT
    if (ami.cpu32) {
        if ((ami.mb_fast_size && pc - ami.mb_fast_base < ami.mb_fast_size) ||
            (ami.z3_base && pc - ami.z3_base < ami.z3_fast_size)) {
            return true;
        }
    }
#endif
    return (pc >= 0xF80000 && pc < 0x1000000) || (ami.fast_base && pc - ami.fast_base < ami.fast_size) ||
           (ami.ext && (ami.model == AMIGA_CDTV ? (pc >= 0xF00000 && pc < 0xF40000) :
                        (pc >= 0xE00000 && pc < 0xE00000 + EXT_ROM_SIZE)));
}

static bool s_wait_check;           /* (run_cpu(): look for a wait loop) */

static void run_cpu(int until)
{
    if (ami.halted) {
        ami.cycle = until;
        return;
    }
    /* clocks the chips' DMA took from the 68000 pass without it; running
     * from fast RAM or the ROM (its own bus) it doesn't wait for them
     */
    if (ami.stall > 0 && on_cpu_bus(m68k_get_reg(NULL, M68K_REG_PC))) {
        ami.stall = 0;
    }
    if (ami.stall > 0) {
        int s = until - ami.cycle;
        s = s < ami.stall ? s : ami.stall;
        ami.cycle += s;
        ami.stall -= s;
        if (ami.cycle >= until) {
            return;
        }
    }
    /* a wait loop that will go on looping: its time passes without the CPU
     * (wait.c; a CIA timer's flag ends it sooner). Looked for as a line
     * begins, then in its other slices while the CPU is in one: a check
     * each slice cost an A500 title over a point of core 1 */
    if (s_wait_check) {
        int skip = wait_skip(until, &s_wait_check);
        if (skip > ami.cycle) {
            ami.cycle = skip;
            if (skip >= until) {
                return;
            }
        }
    }
    /* (the 68EC020 runs two of its clocks a 68000 one: the remainder kept;
     * its instruction cache follows CACR as it was) */
    if (ami.cpu_shift) {
        mem_cacr(m68k_get_reg(NULL, M68K_REG_CACR));
    }
    ami.cpu_running = true;
#ifdef AMI_32BIT
    if (ami.cpu32) {
        int want = ((until - ami.cycle) * ami.cpu_num - ami.cpu_rem + ami.cpu_den - 1) / ami.cpu_den;
        int ran = m68k_execute(want > 0 ? want : 1);
        ami.cpu_running = false;
        int total = ran * ami.cpu_den + ami.cpu_rem;
        ami.cycle += total / ami.cpu_num;
        ami.cpu_rem = total % ami.cpu_num;
        return;
    }
#endif
    int used = m68k_execute((until - ami.cycle) << ami.cpu_shift) + ami.cpu_rem;
    ami.cpu_running = false;
    ami.cycle += used >> ami.cpu_shift;
    ami.cpu_rem = used & ((1 << ami.cpu_shift) - 1);
}

static inline int min_int(int a, int b)
{
    return a < b ? a : b;
}

/* The vertical blank interrupt reaches the 68000 a little into line 0
 * (Paula's interrupt lines, the instruction under way): a program waiting
 * in a loop for line 0 sees it (F1 GP Circuits does). Its request shows
 * in INTREQR from the line's start: a program polling INTREQR with the
 * interrupt on sees the bit before the handler clears it (Seeing Is
 * Believing's loader, btst #5,$dff01f / beq, under Kickstart). On the real
 * one an instruction under way as the interrupt comes still finishes with
 * what it read; here whole instructions run between events, so the delay
 * leaves room for a pass of such a loop (20 colour clocks) even after one
 * that ran past the line's start
 */
#define VERTB_DELAY     40
static int s_vertb_at = NEVER;

static int next_event(void)
{
    int t = min_int(display_fetch_at(), copper_next());
    t = min_int(t, s_vertb_at);
    if (blit.busy) {
        t = min_int(t, blit.end);
    }
    t = min_int(t, cia[0].next);
    return min_int(t, cia[1].next);
}

static void run_line(void)
{
    int line_end = ami.line_start + 2 * ami_line_cck(ami.line);
    s_wait_check = true;
    for (;;) {
        int next = next_event();
        if (next >= line_end) {
            if (ami.cycle >= line_end) {
                break;
            }
            run_cpu(line_end);
            continue;
        }
        if (next > ami.cycle) {
            run_cpu(next);
            continue;
        }
        /* the earliest event is due */
        int ipl = ami.ipl;
        if (next == s_vertb_at) {
            s_vertb_at = NEVER;
            ami_update_irq();           /* (the request as the CPU left it) */
        } else if (next == display_fetch_at()) {
            display_fetch();
        } else if (next == copper_next()) {
            int fetch = display_fetch_at();
            copper_run(ami.cycle, min_int(line_end, fetch));
        } else if (blit.busy && next == blit.end) {
            blitter_finish();
        } else if (next == cia[0].next) {
            cia_sync(&cia[0], ami.cycle);
        } else {
            cia_sync(&cia[1], ami.cycle);
        }
        /* an interrupt raised while the 68000's last bus cycle waited for
         * the DMA: one more instruction first (mem.c, bus_waited_over()) */
        if (ami.ipl > ipl && !ami.cpu_shift && bus_waited_over(next)) {
            m68k_set_irq(ipl);
            run_cpu(ami.cycle + 1);
            m68k_set_irq(ami.ipl);
        }
    }
}

void amiga_run_frame(void)
{
    ami.long_lines = ami_ntsc_beam();
    ami.lines = ami.long_lines ? (ami.lof ? 263 : 262) : (ami.lof ? 313 : 312);
    int frame_cycles = ami_line_start(ami.lines);
#ifndef ESP_PLATFORM
    uint32_t insns_before = ami.insns;
#endif

    wait_frame();
    for (ami.line = 0; ami.line < ami.lines; ami.line++) {
        ami.line_start = ami_line_start(ami.line);
        if (ami.line == 0) {
            /* the vertical blank */
            copper_vblank();
            ami.intreq |= INT_VERTB;
            s_vertb_at = VERTB_DELAY;
            cia_tod_tick(&cia[0]);
#ifdef AMI_32BIT
            if (ami.cpu32) {
                rtg_vblank();
            }
#endif
        }
        bus_line_start();
        display_line_start();
        blitter_line_start();
        ami.stall += blitter_steal_line();
        if (ami.stall > 4 * CYCLES_LINE) {
            ami.stall = 4 * CYCLES_LINE;
        }
#ifndef ESP_PLATFORM
        if (ami.model == AMIGA_CD32 || ami.model == AMIGA_CDTV) cd_line();
#endif
        run_line();
        display_line_end();
        cia_tod_tick(&cia[1]);
        floppy_sync(ami.line_start + 2 * ami_line_cck(ami.line));
        gayle_line();
#ifdef AMI_32BIT
        if (ami.cpu32) {
            sdmac_line();
        }
#endif
        input_line();
        audio_line();
    }

    /* everything that keeps a time moves back by the frame */
    for (int i = 0; i < 2; i++) {
        cia_sync(&cia[i], ami.cycle);
        cia_rebase(&cia[i], frame_cycles);
    }
    floppy_rebase(frame_cycles);
    ami.cycle -= frame_cycles;
    if (blit.busy) {
        blit.end -= frame_cycles;
    }
    if (cop.at != NEVER) {
        cop.at -= frame_cycles;
    }
    ami.e_phase = (ami.e_phase + frame_cycles) % 10;
    ami.lol0 = ami.long_lines && ((ami.lines + ami.lol0) & 1);  /* the next frame's line 0 */
    /* interlace: long and short frames by turns (each field's lines) */
    bool lace = display_frame_end();
    if (lace) {
        ami.lof = !ami.lof;
    }
    display_next_field(lace);
    if (blit.busy && blit.end <= ami.cycle) {
        blitter_finish();
    }
    ami.frames++;
    input_frame();
    space_frame();
    /* the keyboard's reset: a few frames after its warning, for the OS */
    static int reset_in;
    if (input_reset_wanted()) {
        reset_in = 10;
    }
    if (reset_in > 0 && --reset_in == 0) {
        warm_reset();
    }
#ifndef ESP_PLATFORM
    (void)insns_before;
#endif
}

int amiga_screen_hz(void)
{
#ifdef AMI_32BIT
    if (rtg_active()) {
        return 60;
    }
#endif
    return ami_ntsc_beam() ? 60 : 50;
}

int amiga_screen_height(void)
{
#ifdef AMI_32BIT
    if (rtg_active()) {
        return rtg_height();
    }
#endif
    return ami_ntsc_beam() ? AMIGA_SCREEN_LINES_NTSC * 2 : AMIGA_SCREEN_HEIGHT;
}

bool amiga_rtg_active(void)
{
#ifdef AMI_32BIT
    return rtg_active();
#else
    return false;
#endif
}

bool amiga_rtg_mode(int *width, int *height, int *bpp)
{
#ifdef AMI_32BIT
    if (!rtg_active()) {
        return false;
    }
    if (width) *width = rtg_width();
    if (height) *height = rtg_height();
    if (bpp) *bpp = rtg_bpp();
    return true;
#else
    (void)width;
    (void)height;
    (void)bpp;
    return false;
#endif
}

void amiga_get_status(amiga_status_t *st)
{
    st->frames = ami.frames;
    st->line = ami.line;
    st->cycle = ami_now() - ami.line_start;
    st->pc = m68k_get_reg(NULL, M68K_REG_PC);
    st->sr = (uint16_t)m68k_get_reg(NULL, M68K_REG_SR);
    st->intena = ami.intena;
    st->intreq = ami.intreq;
    st->dmacon = ami.dmacon;
    st->halted = ami.halted;
    st->insns = ami.insns;
}

void amiga_get_chips(amiga_chips_t *c)
{
    c->agnus_id = custom_agnus_id();
    c->denise_id = custom_denise_id();
    c->gayle = gayle_present();
    c->gayle_id = ami.model == AMIGA_A1200 ? 0xD1 : 0xD0;
    c->ntsc_beam = ami_ntsc_beam();
    c->ovl = ami.ovl;
    c->fast_base = ami.fast_size ? ami.fast_base : 0;
    uint32_t base = 0, size;
    c->hd_base = hdboard_memory(&base, &size) ? base : 0;
    c->ext_rom = ami.ext != NULL;
    c->dmacon = ami.dmacon;
    c->intena = ami.intena;
    c->intreq = ami.intreq;
    c->ipl = ami.ipl;
    c->cop1lc = cop.lc[0];
    c->cacr = ami.cpu_shift ? m68k_get_reg(NULL, M68K_REG_CACR) : 0;
    uint8_t pra = (cia[0].pra & cia[0].ddra) | (uint8_t)~cia[0].ddra;
    c->led = !(pra & 0x02);
#ifdef AMI_32BIT
    c->mb_fast_base = ami.mb_fast_base;
    c->z3_base = ami.z3_base;
    c->ramsey_rev = a3000_ramsey_rev();
    c->sdmac = sdmac_present();
    c->a4000_ide = ami.model == AMIGA_A4000;
    c->rtg_vram_base = ami.rtg_vram_base;
    c->rtg_reg_base = ami.rtg_reg_base;
    c->rtg_active = rtg_active();
#else
    c->mb_fast_base = 0;
    c->z3_base = 0;
    c->ramsey_rev = 0;
    c->sdmac = false;
    c->a4000_ide = false;
    c->rtg_vram_base = 0;
    c->rtg_reg_base = 0;
    c->rtg_active = false;
#endif
}
