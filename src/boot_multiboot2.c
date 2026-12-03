#include "multiboot.h"
#include "machine/acpi.h"
#include "const.h"
#include "lib/string.h"

/* GRUB's EFI Multiboot2 entry still reaches the same 32-bit assembly stub.
 * Keep the rest of early boot on its existing representation. The converted
 * records live in kernel BSS so init_mm cannot reclaim the GRUB tag buffer. */
#define MB2_MAX_INFO_BYTES (1024U * 1024U)
#define MB2_DIRECT_LIMIT 0x20000000U
#define MB2_MMAP_MAX 256
#define MB2_MODULE_MAX 16
#define MB2_CMDLINE_MAX 4096

struct mb2_header {
    uint32_t total_size;
    uint32_t reserved;
};

struct mb2_tag {
    uint32_t type;
    uint32_t size;
};

struct mb2_mmap_entry {
    uint64_t addr;
    uint64_t len;
    uint32_t type;
    uint32_t reserved;
} __attribute__((packed));

struct mb2_framebuffer {
    struct mb2_tag tag;
    uint64_t addr;
    uint32_t pitch;
    uint32_t width;
    uint32_t height;
    uint8_t bpp;
    uint8_t type;
    uint16_t reserved;
    uint8_t rgb[6];
} __attribute__((packed));

_Static_assert(sizeof(struct mb2_mmap_entry) == 24, "Multiboot 2 memory map layout");
_Static_assert(sizeof(struct mb2_framebuffer) == 38, "Multiboot 2 framebuffer tag layout");

static MULTIBOOT_INFO converted;
static MULTIBOOT_MMAP_ENTRY mmap_entries[MB2_MMAP_MAX];
static MULTIBOOT_MOD_LIST modules[MB2_MODULE_MAX];
static char module_names[MB2_MODULE_MAX][32];
static char cmdline[MB2_CMDLINE_MAX];

static bool copy_tag_string(char *dest, size_t capacity, const char *source, size_t source_bytes)
{
    for (size_t i = 0; i < source_bytes; i++) {
        if (i >= capacity)
            return false;
        dest[i] = source[i];
        if (!source[i])
            return true;
    }
    return false;
}

MULTIBOOT_INFO *multiboot2_legacy_info(uint32_t physical_address)
{
    if (!physical_address || physical_address > MB2_DIRECT_LIMIT - sizeof(struct mb2_header))
        return NULL;
    const uint8_t *bytes = easy_phy2linear(physical_address);
    const struct mb2_header *header = (const void *)bytes;
    uint32_t total = header->total_size;
    if (total < 16 || total > MB2_MAX_INFO_BYTES || total > MB2_DIRECT_LIMIT - physical_address)
        return NULL;

    memset(&converted, 0, sizeof(converted));
    uint32_t mmap_count = 0;
    uint32_t module_count = 0;
    bool have_end = false;
    bool have_acpi_new = false;
    for (uint32_t offset = 8; offset <= total - sizeof(struct mb2_tag);) {
        const struct mb2_tag *tag = (const void *)(bytes + offset);
        if (tag->size < sizeof(*tag) || tag->size > total - offset)
            return NULL;
        const uint8_t *payload = bytes + offset + sizeof(*tag);
        uint32_t payload_size = tag->size - sizeof(*tag);
        if (tag->type == 0) {
            if (tag->size != 8)
                return NULL;
            have_end = true;
            break;
        }
        switch (tag->type) {
            case 1: /* Kernel command line. */
                if (!copy_tag_string(cmdline, sizeof(cmdline), (const char *)payload, payload_size))
                    return NULL;
                converted.cmdline = (uint32_t)(uintptr_t)easy_linear2phy(cmdline);
                converted.flags |= MULTIBOOT_INFO_CMDLINE;
                break;
            case 3: /* Boot module. */
                if (payload_size < 9 || module_count == MB2_MODULE_MAX)
                    return NULL;
                memcpy(&modules[module_count].mod_start, payload, 4);
                memcpy(&modules[module_count].mod_end, payload + 4, 4);
                if (!copy_tag_string(module_names[module_count], sizeof(module_names[module_count]),
                                     (const char *)payload + 8, payload_size - 8))
                    return NULL;
                modules[module_count].cmdline =
                    (uint32_t)(uintptr_t)easy_linear2phy(module_names[module_count]);
                modules[module_count].pad = 0;
                module_count++;
                break;
            case 6: { /* Memory map: entry_size, version, then entries. */
                if (payload_size < 8)
                    return NULL;
                uint32_t entry_size;
                memcpy(&entry_size, payload, 4);
                if (entry_size < sizeof(struct mb2_mmap_entry) || (payload_size - 8) % entry_size)
                    return NULL;
                for (uint32_t at = 8; at < payload_size; at += entry_size) {
                    if (mmap_count == MB2_MMAP_MAX)
                        return NULL;
                    struct mb2_mmap_entry entry;
                    memcpy(&entry, payload + at, sizeof(entry));
                    mmap_entries[mmap_count++] = (MULTIBOOT_MMAP_ENTRY){
                        .size = sizeof(MULTIBOOT_MMAP_ENTRY) - sizeof(uint32_t),
                        .addr = entry.addr,
                        .len = entry.len,
                        .type = entry.type,
                    };
                }
                break;
            }
            case 8: { /* Framebuffer: RGB masks follow the 32-byte fixed part. */
                if (tag->size < sizeof(struct mb2_framebuffer))
                    return NULL;
                const struct mb2_framebuffer *fb = (const void *)tag;
                converted.framebuffer_addr = fb->addr;
                converted.framebuffer_pitch = fb->pitch;
                converted.framebuffer_width = fb->width;
                converted.framebuffer_height = fb->height;
                converted.framebuffer_bpp = fb->bpp;
                converted.framebuffer_type = fb->type;
                if (fb->type == MULTIBOOT_FRAMEBUFFER_TYPE_RGB)
                    memcpy(&converted.framebuffer, fb->rgb, sizeof(fb->rgb));
                converted.flags |= MULTIBOOT_INFO_FRAMEBUFFER_INFO;
                break;
            }
            case 14: /* ACPI v1 RSDP. Prefer a later v2 copy. */
                if (!have_acpi_new && !acpi_set_boot_rsdp(payload, payload_size))
                    return NULL;
                break;
            case 15: /* ACPI v2 RSDP. */
                if (!acpi_set_boot_rsdp(payload, payload_size))
                    return NULL;
                have_acpi_new = true;
                break;
            default:
                break;
        }
        uint32_t advance = (tag->size + 7U) & ~7U;
        if (advance < tag->size || advance > total - offset)
            return NULL;
        offset += advance;
    }
    if (!have_end || !mmap_count || !(converted.flags & MULTIBOOT_INFO_CMDLINE))
        return NULL;
    converted.mmap_addr = (uint32_t)(uintptr_t)easy_linear2phy(mmap_entries);
    converted.mmap_length = mmap_count * sizeof(mmap_entries[0]);
    converted.flags |= MULTIBOOT_INFO_MEM_MAP;
    if (module_count) {
        converted.mods_addr = (uint32_t)(uintptr_t)easy_linear2phy(modules);
        converted.mods_count = module_count;
        converted.flags |= MULTIBOOT_INFO_MODS;
    }
    return &converted;
}
