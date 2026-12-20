/* CD32 24C08 and CDTV battery-backed memory. Only the bus resets. */
#ifndef ESP_PLATFORM
#include "amiga_internal.h"
#include <string.h>

static uint8_t eeprom[1024], sram[2048];
static bool dirty[2];

uint8_t *amiga_console_nv(int model, size_t *size)
{
    *size = model == AMIGA_CD32 ? sizeof(eeprom) : sizeof(sram);
    return model == AMIGA_CD32 ? eeprom : sram;
}

bool amiga_console_dirty(int model)
{
    return __atomic_load_n(&dirty[model == AMIGA_CDTV], __ATOMIC_ACQUIRE);
}

void amiga_console_saved(int model)
{
    __atomic_store_n(&dirty[model == AMIGA_CDTV], false, __ATOMIC_RELEASE);
}

static void store(bool tv, unsigned addr, uint8_t value)
{
    uint8_t *p = tv ? &sram[addr] : &eeprom[addr];
    if (*p != value) {
        *p = value;
        __atomic_store_n(&dirty[tv], true, __ATOMIC_RELEASE);
    }
}

uint8_t cdtv_sram_read(unsigned a) { return sram[a & 2047]; }
void cdtv_sram_write(unsigned a, uint8_t v) { store(true, a & 2047, v); }

enum phase { IDLE, SELECT, ADDRESS, WRITE, READ };
static struct {
    enum phase phase, next;
    unsigned addr, bits;
    uint8_t data, dir, byte;
    bool low, ack;
} bus;

void nv_reset(void)
{
    memset(&bus, 0, sizeof(bus));
}

/* The two high bits of $B80030 are SCL and SDA. A clear direction
 * releases the corresponding line. The EEPROM only pulls SDA low. */
static uint8_t pins(void) { return (bus.data | ~bus.dir) & 0xc0; }

uint8_t nv_read(unsigned reg)
{
    if (reg == 0x32) return bus.dir;
    return pins() & (bus.low ? 0x80 : 0xc0);
}

static enum phase receive(void)
{
    switch (bus.phase) {
    case SELECT:
        if ((bus.byte & 0xf8) != 0xa0) return IDLE;
        bus.addr = (bus.addr & 255) | ((bus.byte & 6) << 7);
        return (bus.byte & 1) ? READ : ADDRESS;
    case ADDRESS:
        bus.addr = (bus.addr & 0x300) | bus.byte;
        return WRITE;
    case WRITE:
        store(false, bus.addr, bus.byte);
        bus.addr = (bus.addr & ~15u) | ((bus.addr + 1) & 15);
        return WRITE;
    default:
        return IDLE;
    }
}

void nv_write(unsigned reg, uint8_t v)
{
    uint8_t old = pins();
    if (reg == 0x32) bus.dir = v & 0xc0;
    else bus.data = v & 0xc0;
    uint8_t now = pins();
    if ((old & now & 0x80) && ((old ^ now) & 0x40)) {
        bus.phase = (now & 0x40) ? IDLE : SELECT; /* STOP or (repeated) START */
        bus.bits = bus.byte = 0;
        bus.low = false;
    }
    if (bus.phase == IDLE || !((old ^ now) & 0x80)) return;
    if (now & 0x80) {
        if (bus.bits < 8) bus.byte = (bus.byte << 1) | ((now >> 6) & 1);
        else bus.ack = !(now & 0x40);
        bus.bits++;
        return;
    }
    /* Change the driven bit only on falling edges, including ACK. */
    if (bus.bits == 8) {
        if (bus.phase == READ) {
            bus.addr = (bus.addr + 1) & 1023;
            bus.low = false;
        } else {
            bus.next = receive();
            bus.low = bus.next != IDLE;
        }
        return;
    }
    if (bus.bits == 9) {
        bus.phase = bus.phase == READ ? (bus.ack ? READ : IDLE) : bus.next;
        bus.bits = bus.byte = 0;
    }
    bus.low = bus.phase == READ && !(eeprom[bus.addr] & (0x80 >> bus.bits));
}
#endif
