/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception */
/* Sixteen save slots for the synth (patch + pattern + tempo), two to a 4 KiB
 * sector, in the space the stock firmware uses for project slots 9-16.
 *
 * Old and new FM1 units: Flash goes only through the SDK's fm1_flash_*
 * calls (sdk/include/fm1.h), which own the Flash chip and its timing; this
 * file never touches the controller. It writes only when the player presses
 * SAVE, from the control task. Every record carries a CRC, so a write cut
 * short by power loss reads back as an empty slot, never as garbage.
 * Booting only reads. */
#include "sh101_store.h"
#include "sh101.h"
#include <string.h>

#define SLOT_BASE (8U * FM1_FLASH_SECTOR_BYTES)
#define MAGIC 0x3150424EU /* "NBP1" */
#define VERSION 3U   /* 2: poly + chord steps; 3: two slots per sector */
#define SLOT_BYTES 512U
_Static_assert(SLOT_BYTES * 2U <= FM1_FLASH_SECTOR_BYTES, "two slots per sector");

struct record {
    uint32_t magic, sequence;
    uint8_t version, slot;
    uint16_t size;
    uint8_t state[SH101_STATE_BYTES];
    uint32_t crc;
};

static uint32_t crc32(const uint8_t *p, size_t n)
{
    uint32_t c = 0xFFFFFFFFU;
    while (n--) {
        c ^= *p++;
        for (unsigned k = 0; k < 8; ++k) c = (c >> 1) ^ (0xEDB88320U & (0U - (c & 1U)));
    }
    return ~c;
}
static uint32_t slot_sequence[SH101_SLOTS];  /* 0 = empty */

_Static_assert(sizeof(struct record) <= SLOT_BYTES, "record fits its half sector");
static uint32_t slot_address(unsigned slot)
{
    return SLOT_BASE + (slot / 2U) * FM1_FLASH_SECTOR_BYTES + (slot % 2U) * SLOT_BYTES;
}
static int read_slot(unsigned slot, struct record *r)
{
    if (slot >= SH101_SLOTS || fm1_flash_size() < SLOT_BASE + SH101_SLOTS / 2U * FM1_FLASH_SECTOR_BYTES) return -1;
    if (fm1_flash_read(slot_address(slot), r, sizeof *r)) return -1;
    if (r->magic != MAGIC || r->version != VERSION || r->slot != slot || r->size != SH101_STATE_BYTES) return -1;
    if (crc32((const uint8_t *)r, offsetof(struct record, crc)) != r->crc) return -1;
    return 0;
}

int sh101_store_init(void)
{
    struct record r;
    int newest = -1;
    uint32_t best = 0;
    for (unsigned s = 0; s < SH101_SLOTS; ++s) {
        slot_sequence[s] = read_slot(s, &r) ? 0U : r.sequence;
        if (slot_sequence[s] > best) { best = slot_sequence[s]; newest = (int)s; }
    }
    return newest;
}
unsigned sh101_store_used(unsigned slot) { return slot < SH101_SLOTS && slot_sequence[slot] != 0; }

int sh101_store_load(unsigned slot)
{
    struct record r;
    if (read_slot(slot, &r)) return -1;
    return sh101_state_load(r.state);
}
int sh101_store_load_sound(unsigned slot)
{
    struct record r;
    if (read_slot(slot, &r)) return -1;
    return sh101_state_load_patch(r.state);
}

int sh101_store_save(unsigned slot)
{
#if SH101_SAVE
    if (slot >= SH101_SLOTS) return -1;
    static struct record r; /* stable while the SDK writes it */
    memset(&r, 0, sizeof r);
    uint32_t newest = 0;
    for (unsigned s = 0; s < SH101_SLOTS; ++s) if (slot_sequence[s] > newest) newest = slot_sequence[s];
    r.magic = MAGIC; r.sequence = newest + 1U; r.version = VERSION; r.slot = (uint8_t)slot;
    r.size = SH101_STATE_BYTES;
    sh101_state_save(r.state);
    r.crc = crc32((const uint8_t *)&r, offsetof(struct record, crc));
    /* The sector holds this slot and its neighbour: keep the neighbour,
     * erase, then write both back. */
    static struct record other;
    unsigned partner = slot ^ 1U;
    int keep = !read_slot(partner, &other);
    uint32_t sector = SLOT_BASE + (slot / 2U) * FM1_FLASH_SECTOR_BYTES;
    int e = fm1_flash_erase(sector);
    if (!e) e = fm1_flash_write(slot_address(slot), &r, sizeof r);
    if (!e && keep) e = fm1_flash_write(slot_address(partner), &other, sizeof other);
    struct record check;
    if (!e) e = read_slot(slot, &check) || memcmp(&check, &r, sizeof r) ? -2 : 0;
    slot_sequence[slot] = e ? 0U : r.sequence;
    return e;
#else
    (void)slot;
    return -7; /* saving compiled out */
#endif
}
