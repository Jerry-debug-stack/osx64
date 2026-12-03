#include "mm/mm.h"
#include "lib/string.h"
#include "mm/page_pool.h"
#include "mm/mmap.h"
#include "multiboot.h"
#include "machine/apic.h"
#include "task.h"

/// @brief memory reference table：定义在加载部分的尾部
extern uint8_t _mrt_start[];

#define BOOT_MODULE_MAX 16
static MULTIBOOT_MOD_LIST boot_modules[BOOT_MODULE_MAX];
static char boot_module_names[BOOT_MODULE_MAX][32];
static uint32_t boot_module_count;
static uint8_t *mrt_table;

int boot_module_first(uint32_t *start, uint32_t *end)
{
    if (boot_module_count != 1 || strcmp(boot_module_names[0], "osx64-user-update") != 0 ||
        !start || !end)
        return -1;
    *start = boot_modules[0].mod_start;
    *end = boot_modules[0].mod_end;
    return 0;
}

PHYSIC_AREA_ITEM pais[DEFAULT_PAI_NUMBER];

MM_MANAGER mm;

uint64_t mm_free_pages_snapshot(void)
{
    uint64_t pages = 0;
    spin_lock(&mm.lock);
    for (uint32_t i = 0; i < mm.physical_area_count; i++)
        pages += pais[i].free_page_count;
    spin_unlock(&mm.lock);
    return pages;
}

static void flush_tlb(void);
static void invlpg_tlb(uint64_t addr);

static void get_total_memory(MULTIBOOT_INFO *info);
static void set_mrt_table(void);
static void reserve_boot_modules(void);
static void set_kernel_area(void);

extern void init_slab(void);
extern void init_heap();

extern uint32_t ptable4[];
uint64_t *vir_ptable4;

void init_mm(MULTIBOOT_INFO *info)
{
    uint64_t a;
    __asm__("movq $ptable4, %0" : "=r"(a));
    vir_ptable4 = easy_phy2linear(a);

    get_total_memory(info);
    set_mrt_table();
    reserve_boot_modules();
    set_kernel_area();
    init_slab();
    init_heap();
}

static void get_total_memory(MULTIBOOT_INFO *info)
{
    /* The bootstrap page tables map only the first 512 MiB into the high half. */
    uint64_t mmap_end = (uint64_t)info->mmap_addr + info->mmap_length;
    if (!(info->flags & MULTIBOOT_INFO_MEM_MAP) || !info->mmap_length || mmap_end > 0x20000000UL)
        halt();
    memset(pais, 0, sizeof(pais));
    uint32_t i = 0;
    uint64_t offset = 0;
    mm.free_physical_pages = 0;
    mm.boot_usable_pages = 0;
    mm.highest_physical_address = 0x100000000UL;
    while (offset < info->mmap_length) {
        uint64_t remaining = info->mmap_length - offset;
        if (remaining < sizeof(MULTIBOOT_MMAP_ENTRY))
            halt();
        MULTIBOOT_MMAP_ENTRY *entry = easy_phy2linear((uint64_t)info->mmap_addr + offset);
        if (entry->size < sizeof(MULTIBOOT_MMAP_ENTRY) - sizeof(entry->size) ||
            (uint64_t)entry->size + sizeof(entry->size) > remaining)
            halt();
        if (entry->type == MULTIBOOT_MEMORY_AVAILABLE) {
            if (entry->addr < MAX_MEM_SUPPORTED) {
                uint64_t end = entry->len > MAX_MEM_SUPPORTED - entry->addr
                                   ? MAX_MEM_SUPPORTED
                                   : entry->addr + entry->len;
                uint64_t start = (entry->addr + 0xfff) & ~0xfffUL;
                end &= ~0xfffUL;
                if (start < end) {
                    if (i == DEFAULT_PAI_NUMBER)
                        halt();
                    for (uint32_t j = 0; j < i; j++) {
                        if (start < pais[j].end_address && pais[j].start_address < end)
                            halt();
                    }
                    pais[i].next_free_address = pais[i].start_address = start;
                    pais[i].end_address = end;
                    pais[i].free_page_count = (end - start) >> 12;
                    mm.boot_usable_pages += pais[i].free_page_count;
                    mm.highest_physical_address =
                        (mm.highest_physical_address > end) ? mm.highest_physical_address : end;
                    i++;
                }
            }
        }
        offset += (uint64_t)entry->size + sizeof(entry->size);
    }
    if (!i)
        halt();
    mm.physical_area_count = i;
    mm.physical_page_slots = mm.highest_physical_address >> 12;
    if (info->flags & MULTIBOOT_INFO_MODS) {
        if (info->mods_count > BOOT_MODULE_MAX ||
            (uint64_t)info->mods_addr + (uint64_t)info->mods_count * sizeof(MULTIBOOT_MOD_LIST) >
                0x20000000UL)
            halt();
        MULTIBOOT_MOD_LIST *mods = easy_phy2linear(info->mods_addr);
        for (uint32_t j = 0; j < info->mods_count; j++) {
            if (mods[j].mod_end <= mods[j].mod_start ||
                mods[j].mod_end > mm.highest_physical_address)
                halt();
            boot_modules[j] = mods[j];
            if (mods[j].cmdline && mods[j].cmdline < 0x20000000UL) {
                int terminated = 0;
                for (uint32_t k = 0; k < sizeof(boot_module_names[j]) - 1 &&
                                     (uint64_t)mods[j].cmdline + k < 0x20000000UL;
                     k++) {
                    char c = *(char *)easy_phy2linear((uint64_t)mods[j].cmdline + k);
                    boot_module_names[j][k] = c;
                    if (!c) {
                        terminated = 1;
                        break;
                    }
                }
                if (!terminated)
                    boot_module_names[j][0] = 0;
            }
        }
        boot_module_count = info->mods_count;
    }
}

static void set_mrt_table(void)
{
    uint64_t table_start = ((uint64_t)easy_linear2phy(_mrt_start) + 0xfff) & ~0xfffUL;
    /* GRUB may place a module immediately after the kernel ELF. Relocate
     * the MRT only for a real overlap, then reserve other module pages. */
    for (;;) {
        uint64_t table_end = (table_start + mm.physical_page_slots + 0xfff) & ~0xfffUL;
        int overlap = 0;
        for (uint32_t i = 0; i < boot_module_count; i++) {
            if (boot_modules[i].mod_start < table_end && boot_modules[i].mod_end > table_start) {
                table_start = ((uint64_t)boot_modules[i].mod_end + 0xfff) & ~0xfffUL;
                overlap = 1;
                break;
            }
        }
        if (!overlap)
            break;
    }
    uint64_t addr = (table_start + mm.physical_page_slots + 0xfff) & ~0xfffUL;
    /* The table must fit in boot-mapped, usable RAM before new mappings exist. */
    if (addr > 0x20000000UL)
        halt();
    uint8_t table_in_ram = 0;
    for (uint32_t i = 0; i < mm.physical_area_count; i++) {
        if (pais[i].start_address <= table_start && addr <= pais[i].end_address)
            table_in_ram = 1;
    }
    if (!table_in_ram)
        halt();
    mrt_table = easy_phy2linear(table_start);
    memset(mrt_table, 0xff, mm.physical_page_slots);
    for (uint32_t i = 0; i < mm.physical_area_count; i++) {
        if (pais[i].end_address <= addr) {
            pais[i].free_page_count = 0;
        } else if (pais[i].start_address < addr) {
            pais[i].start_address = pais[i].next_free_address = addr;
            pais[i].free_page_count = (pais[i].end_address - addr) >> 12;
            memset(&mrt_table[addr >> 12], 0, pais[i].free_page_count);
        } else {
            memset(&mrt_table[pais[i].start_address >> 12], 0, pais[i].free_page_count);
        }
        mm.free_physical_pages += pais[i].free_page_count;
    }
}

static void reserve_boot_modules(void)
{
    for (uint32_t m = 0; m < boot_module_count; m++) {
        uint64_t first = (uint64_t)boot_modules[m].mod_start & ~0xfffUL;
        uint64_t last = ((uint64_t)boot_modules[m].mod_end + 0xfff) & ~0xfffUL;
        for (uint32_t i = 0; i < mm.physical_area_count; i++) {
            uint64_t start = first > pais[i].start_address ? first : pais[i].start_address;
            uint64_t end = last < pais[i].end_address ? last : pais[i].end_address;
            for (uint64_t page = start >> 12; start < end; start += 4096, page++) {
                if (mrt_table[page] == 0) {
                    mrt_table[page] = 1;
                    pais[i].free_page_count--;
                    mm.free_physical_pages--;
                }
            }
            if (pais[i].free_page_count && mrt_table[pais[i].next_free_address >> 12] != 0) {
                uint64_t next = pais[i].next_free_address >> 12;
                while (next < pais[i].end_address >> 12 && mrt_table[next] != 0)
                    next++;
                if (next == pais[i].end_address >> 12)
                    halt();
                pais[i].next_free_address = next << 12;
            }
        }
    }
}

static void set_kernel_area(void)
{
    uint64_t max = (mm.highest_physical_address + 0x1fffff) >> TABLE_LEVEL_3_BITS;
    uint64_t lapic_page = local_apic_physical_address() & ~UINT64_C(0x1fffff);
    uint64_t ioapic_page = PHYSIC_ADDR_IO_APIC & ~UINT64_C(0x1fffff);
    for (uint64_t i = 0; i < max; i++) {
        uint64_t addr = i << TABLE_LEVEL_3_BITS;
        uint64_t flags = PAGE_KERNEL_2M;
        /* These MMIO pages must not acquire a cacheable direct-map alias. */
        if (addr == lapic_page || addr == ioapic_page)
            flags |= PAGE_LEVEL_CACHE_DISABLE | PAGE_WRITE_THROUGH;
        put_page_2M(addr, (uint64_t)easy_phy2linear(addr), (uint64_t)vir_ptable4, flags);
    }
    for (uint32_t i = SLAB_START_ID_IN_PML4; i < SLAB_START_ID_IN_PML4 + NUMBER_OF_OTHER_IN_PML4;
         i++) {
        uint64_t phy = alloc_page_4k();
        memset((void *)easy_phy2linear(phy), 0, 4096);
        vir_ptable4[i] = phy | PAGE_KERNEL_DIR;
    }
    flush_tlb();
}

uint64_t alloc_page_4k(void)
{
    for (uint32_t i = 0; i < mm.physical_area_count; i++) {
        if (pais[i].free_page_count) {
            uint64_t ret = pais[i].next_free_address;
            mrt_table[ret >> 12]++;
            pais[i].free_page_count--;
            if (pais[i].free_page_count) {
                for (uint64_t j = ret >> 12; j < pais[i].end_address >> 12; j++) {
                    if (!mrt_table[j]) {
                        pais[i].next_free_address = j << 12;
                        return ret;
                    }
                }
                halt();
            } else
                return ret;
        }
    }
    halt();
}

/// @return 正常的话返回获取到的地址，没有找到就返回0
static uint64_t __alloc_n_pages_4k_locked(uint32_t n, uint64_t end_addr)
{
    if (n == 0)
        return 0;
    for (uint32_t i = 0; i < mm.physical_area_count; i++) {
        if (pais[i].free_page_count >= n) {
            uint64_t end_page =
                pais[i].end_address < end_addr ? pais[i].end_address >> 12 : end_addr >> 12;
            uint64_t ret;
            uint32_t m = 0;
            for (uint64_t j = pais[i].next_free_address >> 12; j < end_page; j++) {
                if (!mrt_table[j]) {
                    if (!m)
                        ret = j;
                    if (++m == n) {
                        for (uint32_t k = 0; k < n; k++)
                            mrt_table[ret + k] = 1;
                        pais[i].free_page_count -= n;
                        if (pais[i].free_page_count) {
                            for (uint64_t k = pais[i].next_free_address >> 12;
                                 k < pais[i].end_address >> 12; k++) {
                                if (!mrt_table[k]) {
                                    pais[i].next_free_address = k << 12;
                                    return ret << 12;
                                }
                            }
                            halt();
                        }
                        return ret << 12;
                    }
                } else
                    m = 0;
            }
        }
    }
    return 0;
}

uint64_t alloc_n_pages_4k(uint32_t n)
{
    spin_lock(&mm.lock);
    uint64_t phy_addr = __alloc_n_pages_4k_locked(n, UINT64_MAX);
    spin_unlock(&mm.lock);
    return phy_addr;
}

uint64_t alloc_n_pages_4k_dma32(uint32_t n)
{
    spin_lock(&mm.lock);
    uint64_t phy_addr = __alloc_n_pages_4k_locked(n, UINT64_C(0x100000000));
    spin_unlock(&mm.lock);
    return phy_addr;
}

void free_n_pages_4k(uint32_t n, uint64_t addr)
{
    if (addr & 0xfff) {
        halt();
    }
    if (n == 0)
        return;
    spin_lock(&mm.lock);
    for (uint32_t i = 0; i < n; i++)
        decrease_reference_page_4k(addr + (i << 12));
    spin_unlock(&mm.lock);
}

int retain_page_4k(uint64_t addr)
{
    if ((addr & 0xfff) || addr >= mm.highest_physical_address)
        return -1;
    spin_lock(&mm.lock);
    uint8_t *refs = &mrt_table[addr >> 12];
    if (*refs == 0 || *refs >= 0xfe) {
        spin_unlock(&mm.lock);
        return -1;
    }
    ++*refs;
    spin_unlock(&mm.lock);
    return 0;
}

uint8_t decrease_reference_page_4k(uint64_t addr)
{
    if (addr >= mm.highest_physical_address)
        halt();
    uint64_t index = addr >> 12;
    if (mrt_table[index] == 0xff || !mrt_table[index])
        halt();
    if (--mrt_table[index] == 0) {
        for (uint32_t i = 0; i < mm.physical_area_count; i++) {
            if (addr >= pais[i].start_address && addr < pais[i].end_address) {
                if (pais[i].free_page_count)
                    pais[i].next_free_address =
                        (pais[i].next_free_address < addr) ? pais[i].next_free_address : addr;
                else
                    pais[i].next_free_address = addr;
                pais[i].free_page_count++;
                return 0;
            }
        }
        halt();
    } else
        return mrt_table[index];
}

/// @param type: 0 for kernel 1 for user4k other for out difined
void __put_page_4k_locked(uint64_t phy_addr, uint64_t vir_addr, uint64_t ptable_vir, uint8_t type,
                          uint64_t usr_define)
{
    if (vir_addr & 0xfff) {
        halt();
    }
    uint16_t dir_type;
    uint16_t item_type;
    if (type == 0) {
        item_type = PAGE_KERNEL_4K;
        dir_type = PAGE_KERNEL_DIR;
    } else if (type == 1) {
        dir_type = PAGE_USER_DIR;
        item_type = PAGE_USER_4K;
    } else if (type == 2) {
        dir_type = PAGE_USER_DIR;
        item_type = PAGE_USER_4K_COPY_ON_WRITE;
    } else {
        item_type = (uint16_t)usr_define;
        dir_type = PAGE_KERNEL_DIR;
    }
    uint64_t *ptable = (void *)ptable_vir;
    uint32_t layer[4];
    if (vir_addr >= VIRTUAL_ADDR_0)
        layer[0] = ((uint64_t)easy_linear2phy(vir_addr) >> TABLE_LEVEL_1_BITS) + 256;
    else
        layer[0] = vir_addr >> TABLE_LEVEL_1_BITS;
    layer[1] = (vir_addr >> TABLE_LEVEL_2_BITS) & 0x1FF;
    layer[2] = (vir_addr >> TABLE_LEVEL_3_BITS) & 0x1FF;
    layer[3] = (vir_addr >> TABLE_LEVEL_4_BITS) & 0x1FF;
    for (int i = 0; i < 3; i++) {
        if (ptable[layer[i]] & PAGE_PRESENT) {
            if (ptable[layer[i]] & PAGE_BIG_ENTRY) {
                halt();
            }
            ptable = easy_phy2linear(ptable[layer[i]] & 0xfffffffffffff000);
        } else {
            uint64_t temp = alloc_page_4k();
            ptable[layer[i]] = temp | dir_type;
            ptable = easy_phy2linear(temp);
            memset((void *)ptable, 0, 4096);
        }
    }
    if (ptable[layer[3]] & PAGE_PRESENT) {
        halt();
    }
    ptable[layer[3]] = phy_addr | item_type;
    invlpg_tlb(vir_addr);
}

void put_page_4k(uint64_t phy_addr, uint64_t vir_addr, uint64_t ptable_vir, uint8_t type)
{
    spin_lock(&mm.lock);
    __put_page_4k_locked(phy_addr, vir_addr, ptable_vir, type, 0);
    spin_unlock(&mm.lock);
}

int exist_page_4k(uint64_t vir_addr, uint64_t ptable_vir)
{
    if (vir_addr & 0xfff)
        halt();

    uint64_t *ptable = (uint64_t *)ptable_vir;
    uint32_t layer[4];

    if (vir_addr >= VIRTUAL_ADDR_0) {
        layer[0] = ((uint64_t)easy_linear2phy(vir_addr) >> TABLE_LEVEL_1_BITS) + 256;
    } else {
        layer[0] = vir_addr >> TABLE_LEVEL_1_BITS;
    }
    layer[1] = (vir_addr >> TABLE_LEVEL_2_BITS) & 0x1FF;
    layer[2] = (vir_addr >> TABLE_LEVEL_3_BITS) & 0x1FF;
    layer[3] = (vir_addr >> TABLE_LEVEL_4_BITS) & 0x1FF;

    for (int i = 0; i < 4; i++) {
        if (!(ptable[layer[i]] & PAGE_PRESENT)) {
            return 0;
        }

        if (i < 3 && (ptable[layer[i]] & PAGE_BIG_ENTRY)) {
            return 1;
        }
        uint64_t next_phy = ptable[layer[i]] & 0xfffffffffffff000;
        ptable = (uint64_t *)easy_phy2linear(next_phy);
    }
    return 1;
}

void rm_page_4k(uint64_t vir_addr, uint64_t ptable_vir)
{
    if (vir_addr & 0xfff) {
        halt();
    }
    uint64_t *ptable = (void *)ptable_vir;
    uint32_t layer[4];
    if (vir_addr >= VIRTUAL_ADDR_0)
        layer[0] = ((uint64_t)easy_linear2phy(vir_addr) >> TABLE_LEVEL_1_BITS) + 256;
    else
        layer[0] = vir_addr >> TABLE_LEVEL_1_BITS;
    layer[1] = (vir_addr >> TABLE_LEVEL_2_BITS) & 0x1FF;
    layer[2] = (vir_addr >> TABLE_LEVEL_3_BITS) & 0x1FF;
    layer[3] = (vir_addr >> TABLE_LEVEL_4_BITS) & 0x1FF;
    for (int i = 0; i < 3; i++) {
        if ((ptable[layer[i]] & PAGE_PRESENT) && (!(ptable[layer[i]] & PAGE_BIG_ENTRY)))
            ptable = easy_phy2linear(ptable[layer[i]] & 0xfffffffffffff000);
        else {
            halt();
        }
    }
    if (!(ptable[layer[3]] & PAGE_PRESENT)) {
        halt();
    }
    ptable[layer[3]] = 0;
    invlpg_tlb(vir_addr);
}

int unmap_page_4k(uint64_t vir_addr, uint64_t ptable_vir)
{
    if (vir_addr & 0xfff)
        return -1;

    uint64_t *ptable = (void *)ptable_vir;
    uint32_t layer[4];
    if (vir_addr >= VIRTUAL_ADDR_0)
        layer[0] = ((uint64_t)easy_linear2phy(vir_addr) >> TABLE_LEVEL_1_BITS) + 256;
    else
        layer[0] = vir_addr >> TABLE_LEVEL_1_BITS;
    layer[1] = (vir_addr >> TABLE_LEVEL_2_BITS) & 0x1ff;
    layer[2] = (vir_addr >> TABLE_LEVEL_3_BITS) & 0x1ff;
    layer[3] = (vir_addr >> TABLE_LEVEL_4_BITS) & 0x1ff;

    spin_lock(&mm.lock);
    for (int i = 0; i < 3; i++) {
        if (!(ptable[layer[i]] & PAGE_PRESENT) || (ptable[layer[i]] & PAGE_BIG_ENTRY)) {
            spin_unlock(&mm.lock);
            return 0;
        }
        ptable = easy_phy2linear(ptable[layer[i]] & 0xfffffffffffff000ULL);
    }
    if (!(ptable[layer[3]] & PAGE_PRESENT) || (ptable[layer[3]] & PAGE_BIG_ENTRY)) {
        spin_unlock(&mm.lock);
        return 0;
    }
    uint64_t phy = ptable[layer[3]] & 0xfffffffffffff000ULL;
    ptable[layer[3]] = 0;
    invlpg_tlb(vir_addr);
    spin_unlock(&mm.lock);

    free_n_pages_4k(1, phy);
    return 1;
}

void unmap_user_range(uint64_t start, uint64_t end, uint64_t ptable_vir)
{
    uint64_t *pml4 = (uint64_t *)ptable_vir;
    for (uint64_t page = start; page < end;) {
        uint64_t pml4e = pml4[page >> TABLE_LEVEL_1_BITS];
        if (!(pml4e & PAGE_PRESENT)) {
            page = ((page >> TABLE_LEVEL_1_BITS) + 1) << TABLE_LEVEL_1_BITS;
            continue;
        }
        if (pml4e & PAGE_BIG_ENTRY)
            halt();
        uint64_t *pdpt = easy_phy2linear(pml4e & 0xfffffffffffff000ULL);
        uint64_t pdpte = pdpt[(page >> TABLE_LEVEL_2_BITS) & 0x1ff];
        if (!(pdpte & PAGE_PRESENT)) {
            page = ((page >> TABLE_LEVEL_2_BITS) + 1) << TABLE_LEVEL_2_BITS;
            continue;
        }
        if (pdpte & PAGE_BIG_ENTRY)
            halt();
        uint64_t *pd = easy_phy2linear(pdpte & 0xfffffffffffff000ULL);
        uint64_t pde = pd[(page >> TABLE_LEVEL_3_BITS) & 0x1ff];
        if (!(pde & PAGE_PRESENT)) {
            page = ((page >> TABLE_LEVEL_3_BITS) + 1) << TABLE_LEVEL_3_BITS;
            continue;
        }
        if (pde & PAGE_BIG_ENTRY)
            halt();
        uint64_t *pt = easy_phy2linear(pde & 0xfffffffffffff000ULL);
        uint64_t table_end = ((page >> TABLE_LEVEL_3_BITS) + 1) << TABLE_LEVEL_3_BITS;
        if (table_end > end)
            table_end = end;
        for (; page < table_end; page += 4096) {
            if (pt[(page >> TABLE_LEVEL_4_BITS) & 0x1ff] & PAGE_PRESENT)
                (void)unmap_page_4k(page, ptable_vir);
        }
    }
}

uint64_t *user_page_pte(uint64_t cr3, uint64_t address)
{
    uint64_t *table = (uint64_t *)cr3;
    unsigned shifts[4] = {39, 30, 21, 12};
    for (unsigned level = 0; level < 4; level++) {
        uint64_t *entry = &table[(address >> shifts[level]) & 0x1ff];
        if (!(*entry & PAGE_PRESENT) || (level < 3 && (*entry & PAGE_BIG_ENTRY)))
            return NULL;
        if (level == 3)
            return entry;
        table = easy_phy2linear(*entry & 0xfffffffffffff000ULL);
    }
    return NULL;
}

void put_page_2M(uint64_t phy_addr, uint64_t vir_addr, uint64_t ptable_vir, uint64_t flags)
{
    if ((vir_addr & 0x1fffff) || (phy_addr & 0x1fffff)) {
        halt();
    }
    uint64_t *ptable = (void *)ptable_vir;
    uint32_t layer[3];
    if (vir_addr >= VIRTUAL_ADDR_0)
        layer[0] = ((uint64_t)easy_linear2phy(vir_addr) >> TABLE_LEVEL_1_BITS) + 256;
    else
        layer[0] = vir_addr >> TABLE_LEVEL_1_BITS;
    layer[1] = (vir_addr >> TABLE_LEVEL_2_BITS) & 0x1FF;
    layer[2] = (vir_addr >> TABLE_LEVEL_3_BITS) & 0x1FF;
    for (int i = 0; i < 2; i++) {
        if (ptable[layer[i]] & PAGE_PRESENT) {
            if (ptable[layer[i]] & PAGE_BIG_ENTRY) {
                halt();
            }
            ptable = easy_phy2linear(ptable[layer[i]] & 0xfffffffffffff000);
        } else {
            uint64_t temp = alloc_page_4k();
            memset((void *)easy_phy2linear(temp), 0, 4096);
            ptable[layer[i]] = temp | PAGE_KERNEL_DIR;
            ptable = easy_phy2linear(temp);
        }
    }
    ptable[layer[2]] = phy_addr | flags;
    invlpg_tlb(vir_addr);
}

static void free_pagetable_level(uint64_t table_vir, int level)
{
    uint64_t *table = (uint64_t *)table_vir;
    for (int i = 0; i < 512; i++) {
        if (table[i] & PAGE_PRESENT) {
            uint64_t next_phy = table[i] & 0xfffffffffffff000;
            uint64_t next_vir = (uint64_t)easy_phy2linear(next_phy);

            if (level < 3) {
                free_pagetable_level(next_vir, level + 1);
                kfree((void *)next_vir);
            } else {
                kfree((void *)next_vir);
            }
        }
    }
}

void free_ptable_and_mem(uint64_t pml4_vir)
{
    if ((pml4_vir & 0xfff) != 0)
        halt();
    if (pml4_vir == (uint64_t)vir_ptable4)
        return;
    uint64_t *pml4 = (uint64_t *)pml4_vir;
    for (int i = 0; i < 256; i++) {
        if (pml4[i] & PAGE_PRESENT) {
            uint64_t pdpt_phy = pml4[i] & 0xfffffffffffff000;
            uint64_t pdpt_vir = (uint64_t)easy_phy2linear(pdpt_phy);
            free_pagetable_level(pdpt_vir, 1);
            kfree((void *)pdpt_vir);
            pml4[i] = 0;
        }
    }
    kfree((void *)pml4_vir);
}

static int copy_user_pagetable(uint64_t *src_pt, uint64_t *dst_pt, int level, uint64_t base)
{
    // level: 1=PDPT, 2=PD, 3=PT
    for (int i = 0; i < 512; i++) {
        uint64_t src_pte = src_pt[i];
        if (!(src_pte & PAGE_PRESENT)) {
            dst_pt[i] = 0;
            continue;
        }

        // 检查是否为大页（仅当 level < 3 时可能）
        if (src_pte & PAGE_BIG_ENTRY) {
            // 系统假设只使用4K页，遇到大页则停机
            halt();
        }

        if (level == 3) {
            // 最后一级页表：复制物理页
            uint64_t src_phy = src_pte & 0xfffffffffffff000;
            uint64_t address = base | ((uint64_t)i << 12);
            if (vm_address_shared(get_current(), address)) {
                if (retain_page_4k(src_phy) < 0)
                    return -1;
                dst_pt[i] = src_pte;
                continue;
            }
            void *src_vir = easy_phy2linear(src_phy);
            void *new_page = kmalloc(4096);
            if (!new_page)
                return -1;
            uint64_t new_phy = (uint64_t)easy_linear2phy(new_page);
            memcpy(new_page, src_vir, 4096);
            uint64_t flags = src_pte & 0xfff; // 保留原权限位
            dst_pt[i] = new_phy | flags;
        } else {
            // 中间级页表：确保目标项存在，并递归下一级
            uint64_t src_next_phy = src_pte & 0xfffffffffffff000;
            void *src_next_vir = easy_phy2linear(src_next_phy);

            if (!(dst_pt[i] & PAGE_PRESENT)) {
                void *new_table = kmalloc(4096);
                if (!new_table)
                    return -1;
                uint64_t new_table_phy = (uint64_t)easy_linear2phy(new_table);
                memset(new_table, 0, 4096);
                uint64_t flags = src_pte & 0xfff; // 保留原权限位
                dst_pt[i] = new_table_phy | flags;
            }

            uint64_t dst_next_phy = dst_pt[i] & 0xfffffffffffff000;
            void *dst_next_vir = easy_phy2linear(dst_next_phy);
            unsigned shift = level == 1 ? 30 : 21;
            if (copy_user_pagetable((uint64_t *)src_next_vir, (uint64_t *)dst_next_vir, level + 1,
                                    base | ((uint64_t)i << shift)) < 0)
                return -1;
        }
    }
    return 0;
}

int copy_pagetable_and_mem(uint64_t dest, uint64_t source)
{
    // 1. 直接复制内核部分（后256项）
    memcpy((void *)(dest + 256 * 8), (void *)(source + 256 * 8), 256 * 8);

    // 2. 处理用户部分（前256项）
    uint64_t *src_pml4 = (uint64_t *)source;
    uint64_t *dst_pml4 = (uint64_t *)dest;
    for (int i = 0; i < 256; i++) {
        uint64_t src_pte = src_pml4[i];
        if (!(src_pte & PAGE_PRESENT)) {
            dst_pml4[i] = 0;
            continue;
        }

        // 检查PML4层的大页（一般不会出现）
        if (src_pte & PAGE_BIG_ENTRY) {
            halt();
        }

        uint64_t src_next_phy = src_pte & 0xfffffffffffff000;
        void *src_next_vir = easy_phy2linear(src_next_phy);

        // 确保目标PML4项存在
        if (!(dst_pml4[i] & PAGE_PRESENT)) {
            void *new_table = kmalloc(4096);
            if (!new_table)
                return -1;
            uint64_t new_table_phy = (uint64_t)easy_linear2phy(new_table);
            memset(new_table, 0, 4096);
            uint64_t flags = src_pte & 0xfff; // 保留原权限位
            dst_pml4[i] = new_table_phy | flags;
        }

        uint64_t dst_next_phy = dst_pml4[i] & 0xfffffffffffff000;
        void *dst_next_vir = easy_phy2linear(dst_next_phy);
        if (copy_user_pagetable((uint64_t *)src_next_vir, (uint64_t *)dst_next_vir, 1,
                                (uint64_t)i << 39) < 0)
            return -1;
    }
    return 0;
}

static inline void flush_tlb(void)
{
    __asm__ __volatile__("movq %%cr3,%%rax;movq %%rax,%%cr3;" ::: "rax", "memory");
}

static inline void invlpg_tlb(uint64_t addr)
{
    __asm__ __volatile__("invlpg (%0);" ::"r"(addr) : "memory");
}

#include <stdbool.h>

uint64_t io_remap(uint64_t phy_addr, size_t size)
{
    uint64_t offset = phy_addr & 0xfff;
    uint64_t aligned_start = phy_addr & (~0xffful);
    spin_lock(&mm.lock);
    size_t page_num = (size + offset + 4095) / 4096;
    size_t free_page_num = 0;
    uint64_t page = IO_REMAP_START;
    uint64_t start_page = page;
    bool found = false;
    while (page < IO_REMAP_END) {
        if (!exist_page_4k(page, (uint64_t)vir_ptable4)) {
            if (!free_page_num) {
                start_page = page;
            }
            free_page_num++;
            if (free_page_num == page_num) {
                found = true;
                for (size_t i = 0; i < page_num; i++) {
                    __put_page_4k_locked(
                        aligned_start + i * 4096, start_page + i * 4096, (uint64_t)vir_ptable4, 3,
                        PAGE_PRESENT | PAGE_WRITABLE | PAGE_GLOBAL | PAGE_WRITE_THROUGH |
                            PAGE_LEVEL_CACHE_DISABLE | PAGE_SYSTEM_MODE);
                    asm volatile("invlpg (%0)" : : "r"(start_page + i * 4096) : "memory");
                }
                break;
            }
        } else {
            found = false;
            free_page_num = 0;
        }
        page += 4096;
    }
    spin_unlock(&mm.lock);
    if (found) {
        return start_page + offset;
    } else {
        return 0;
    }
}

void io_unmap(uint64_t vir_addr, size_t size)
{
    uint64_t offset = vir_addr & 0xfff;
    uint64_t aligned_start = vir_addr & (~0xffful);
    size_t page_num = (size + offset + 4095) / 4096;
    spin_lock(&mm.lock);
    for (size_t i = 0; i < page_num; i++) {
        rm_page_4k(aligned_start + i * 4096, (uint64_t)vir_ptable4);
        asm volatile("invlpg (%0)" : : "r"(aligned_start + i * 4096) : "memory");
    }
    spin_unlock(&mm.lock);
}
