#include "net/ipv4_frag.h"
#include "net/limits.h"
#include <stdbool.h>
#include "lib/string.h"
#include "lib/timer.h"

/* A complete IPv4 datagram is at most 65,535 bytes including its header.
 * Fixed slots bound memory even if a peer sends fragments indefinitely. */
#define IPV4_MAX_BYTES 65535U
#define IPV4_MIN_HEADER 20U
#define IPV4_MAX_HEADER 60U
#define ETH_HEADER 14U
#define FRAG_PAYLOAD_MAX (IPV4_MAX_BYTES - IPV4_MIN_HEADER)
#define FRAG_DATA_START (ETH_HEADER + IPV4_MAX_HEADER)
#define FRAG_BLOCKS ((FRAG_PAYLOAD_MAX + 7) / 8)
#define FRAG_BITMAP_BYTES ((FRAG_BLOCKS + 7) / 8)
#define FRAG_LIFETIME_MS 15000

typedef struct fragment_slot {
    uint32_t source, destination, generation;
    uint16_t identification;
    uint8_t protocol;
    uint8_t active, poisoned, has_first, has_last;
    uint8_t first_header_bytes, first_quote_bytes;
    uint16_t payload_end, max_end;
    uint64_t created_at;
    uint8_t first_header[ETH_HEADER + IPV4_MAX_HEADER];
    uint8_t frame[FRAG_DATA_START + FRAG_PAYLOAD_MAX];
    uint8_t received[FRAG_BITMAP_BYTES];
    /* Indexed by the first eight-byte block of each fragment. The high bit
     * records MF; the remaining bits hold its on-wire payload length. */
    uint16_t fragment_shape[FRAG_BLOCKS];
} fragment_slot_t;

static fragment_slot_t slots[IPV4_FRAG_SLOTS];

static uint16_t read16(const uint8_t *bytes)
{
    return ((uint16_t)bytes[0] << 8) | bytes[1];
}

static uint32_t read32(const uint8_t *bytes)
{
    return ((uint32_t)bytes[0] << 24) | ((uint32_t)bytes[1] << 16) |
           ((uint32_t)bytes[2] << 8) | bytes[3];
}

static void write16(uint8_t *bytes, uint16_t value)
{
    bytes[0] = value >> 8;
    bytes[1] = value;
}

static uint16_t header_checksum(const uint8_t *bytes, size_t length)
{
    uint32_t sum = 0;
    for (size_t i = 0; i < length; i += 2)
        sum += read16(bytes + i);
    while (sum >> 16) sum = (sum & 0xffff) + (sum >> 16);
    return (uint16_t)~sum;
}

static bool block_received(const fragment_slot_t *slot, unsigned block)
{
    return (slot->received[block >> 3] & (1U << (block & 7))) != 0;
}

static void mark_block(fragment_slot_t *slot, unsigned block)
{
    slot->received[block >> 3] |= 1U << (block & 7);
}

static fragment_slot_t *find_slot(uint32_t source, uint32_t destination,
                                  uint16_t id, uint8_t protocol,
                                  uint32_t generation)
{
    for (unsigned i = 0; i < IPV4_FRAG_SLOTS; i++) {
        fragment_slot_t *slot = &slots[i];
        if (slot->active && slot->source == source &&
            slot->destination == destination && slot->identification == id &&
            slot->protocol == protocol && slot->generation == generation)
            return slot;
    }
    return NULL;
}

static fragment_slot_t *new_slot(uint32_t source, uint32_t destination,
                                 uint16_t id, uint8_t protocol,
                                 uint32_t generation, uint64_t now)
{
    fragment_slot_t *slot = NULL;
    for (unsigned i = 0; i < IPV4_FRAG_SLOTS; i++) {
        fragment_slot_t *candidate = &slots[i];
        if (!candidate->active) { slot = candidate; break; }
    }
    /* A new datagram must not evict one already being assembled. Otherwise
     * a burst of more than IPV4_FRAG_SLOTS distinct IDs can destroy every
     * in-progress datagram, even when all of their fragments arrive. */
    if (!slot) return NULL;
    slot->source = source;
    slot->destination = destination;
    slot->generation = generation;
    slot->identification = id;
    slot->protocol = protocol;
    slot->active = 1;
    slot->poisoned = slot->has_first = slot->has_last = 0;
    slot->first_header_bytes = slot->first_quote_bytes = 0;
    slot->payload_end = slot->max_end = 0;
    slot->created_at = now;
    memset(slot->received, 0, sizeof(slot->received));
    memset(slot->fragment_shape, 0, sizeof(slot->fragment_shape));
    return slot;
}

int ipv4_frag_push(const uint8_t *frame, size_t length, uint32_t generation,
                   ipv4_reassembled_t *result)
{
    if (!frame || !result || length < ETH_HEADER + IPV4_MIN_HEADER)
        return 0;
    const uint8_t *ip = frame + ETH_HEADER;
    unsigned header = (ip[0] & 15U) * 4U;
    unsigned total = read16(ip + 2);
    if (header < IPV4_MIN_HEADER || header > IPV4_MAX_HEADER ||
        total < header || total > length - ETH_HEADER)
        return 0;
    uint16_t flags = read16(ip + 6);
    uint32_t offset = (uint32_t)(flags & 0x1fffU) * 8U;
    uint32_t bytes = total - header;
    uint32_t end = offset + bytes;
    bool more = (flags & 0x2000U) != 0;
    uint64_t now = hpet_counter_now();
    fragment_slot_t *slot = find_slot(read32(ip + 12), read32(ip + 16),
                                      read16(ip + 4), ip[9], generation);
    if (!slot)
        slot = new_slot(read32(ip + 12), read32(ip + 16),
                        read16(ip + 4), ip[9], generation, now);
    if (!slot) return 0;
    if (slot->poisoned) return 0;
    if (!bytes || bytes > 0x7fffU || end > FRAG_PAYLOAD_MAX ||
        (more && (bytes & 7U)) ||
        ((flags & 0x4000U) && (offset || more)) ||
        (slot->has_last && end > slot->payload_end) ||
        (slot->has_first &&
         end > IPV4_MAX_BYTES - slot->first_header_bytes) ||
        (!more && slot->has_last && end != slot->payload_end)) {
        slot->poisoned = 1;
        return 0;
    }

    unsigned first_block = offset / 8;
    unsigned last_block = (end + 7) / 8;
    bool any = false, all = true;
    for (unsigned block = first_block; block < last_block; block++) {
        bool received = block_received(slot, block);
        any |= received;
        all &= received;
    }
    /* Identical retransmissions are harmless. A partial overlap or a
     * conflicting duplicate poisons this identification until timeout. */
    uint16_t shape = (uint16_t)bytes | (more ? 0x8000U : 0);
    if ((any && !all) ||
        (all && slot->fragment_shape[first_block] != shape) ||
        (all && memcmp(slot->frame + FRAG_DATA_START + offset,
                       ip + header, bytes))) {
        slot->poisoned = 1;
        return 0;
    }
    if (!all) {
        memcpy(slot->frame + FRAG_DATA_START + offset, ip + header, bytes);
        slot->fragment_shape[first_block] = shape;
        for (unsigned block = first_block; block < last_block; block++)
            mark_block(slot, block);
    }
    if (end > slot->max_end) slot->max_end = end;
    if (!offset && !slot->has_first) {
        slot->has_first = 1;
        slot->first_header_bytes = header;
        slot->first_quote_bytes = bytes < 8 ? bytes : 8;
        memcpy(slot->first_header, frame, ETH_HEADER + header);
        if (slot->max_end > IPV4_MAX_BYTES - header) {
            slot->poisoned = 1;
            return 0;
        }
    }
    if (!more) {
        slot->has_last = 1;
        slot->payload_end = end;
        if (slot->max_end > end) {
            slot->poisoned = 1;
            return 0;
        }
    }
    if (!slot->has_first || !slot->has_last) return 0;
    for (unsigned block = 0;
         block < ((unsigned)slot->payload_end + 7U) / 8U; block++)
        if (!block_received(slot, block)) return 0;

    memmove(slot->frame + ETH_HEADER + slot->first_header_bytes,
            slot->frame + FRAG_DATA_START, slot->payload_end);
    memcpy(slot->frame, slot->first_header,
           ETH_HEADER + slot->first_header_bytes);
    uint8_t *complete_ip = slot->frame + ETH_HEADER;
    write16(complete_ip + 2, slot->first_header_bytes + slot->payload_end);
    write16(complete_ip + 6, 0); /* The reassembled datagram is not a fragment. */
    write16(complete_ip + 10, 0);
    write16(complete_ip + 10,
            header_checksum(complete_ip, slot->first_header_bytes));
    result->frame = slot->frame;
    result->length = ETH_HEADER + slot->first_header_bytes + slot->payload_end;
    result->slot = (unsigned)(slot - slots);
    return 1;
}

void ipv4_frag_release(unsigned slot)
{
    if (slot < IPV4_FRAG_SLOTS) slots[slot].active = 0;
}

void ipv4_frag_clear_generation(uint32_t generation)
{
    for (unsigned i = 0; i < IPV4_FRAG_SLOTS; i++)
        if (slots[i].generation == generation) slots[i].active = 0;
}

void ipv4_frag_expire(int (*generation_valid)(uint32_t),
                      ipv4_frag_timeout_fn report)
{
    uint64_t now = hpet_counter_now();
    for (unsigned i = 0; i < IPV4_FRAG_SLOTS; i++) {
        fragment_slot_t *slot = &slots[i];
        if (!slot->active) continue;
        int valid = generation_valid && generation_valid(slot->generation);
        if (valid &&
            hpet_elapsed_ms(slot->created_at, now) < FRAG_LIFETIME_MS)
            continue;
        if (valid && slot->has_first &&
            !slot->poisoned && report) {
            uint8_t first[ETH_HEADER + IPV4_MAX_HEADER + 8];
            size_t quoted = slot->first_header_bytes + slot->first_quote_bytes;
            memcpy(first, slot->first_header,
                   ETH_HEADER + slot->first_header_bytes);
            memcpy(first + ETH_HEADER + slot->first_header_bytes,
                   slot->frame + FRAG_DATA_START, slot->first_quote_bytes);
            report(first, quoted, slot->generation);
        }
        slot->active = 0;
    }
}
