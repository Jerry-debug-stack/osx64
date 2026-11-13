#include "mm/slab.h"
#include "lib/string.h"
#include "mm/mm.h"
#include "lib/io.h"

extern MM_MANAGER mm;
extern uint64_t *vir_ptable4;

extern uint64_t heap_alloc(uint32_t size);
extern void heap_free(uint64_t addr);

static const SLAB_INFO slab_info[] = {
    {SLAB_START_32, 32, 127},
    {SLAB_START_64, 64, 63},
    {SLAB_START_128, 128, 31},
    {SLAB_START_256, 256, 15},
    {SLAB_START_512, 512, 7},
    {SLAB_START_1024, 1024, 64},
    {SLAB_START_2048, 2048, 64},
};

void init_slab(void)
{
    for (uint64_t i = 0; i < 5; i++)
    {
        mm.slabei[i] = 0;
        mm.nfslabi[i] = 0;
        uint64_t phy_page = alloc_page_4k();
        SLAB *slab = (void *)(SLAB_START_32 + (i << 39));
        __put_page_4k_locked(phy_page, (uint64_t)slab, (uint64_t)vir_ptable4, 0, 0);
        memset(slab, 0, 4096);
        slab->bitmap[0] = 1;
        slab->totalfree = slab_info[i].emptynum;
        slab->nextfree = 1;
    }

    for (uint32_t i = 0; i < 2; i++)
    {
        mm.mnfslab[i] = mm.mslab[i] = kmalloc(sizeof(SLAB_MIDDLE));
        memset(mm.mslab[i], 0, sizeof(SLAB_MIDDLE));
        mm.mslab[i]->totalfree = 32 * 8;
        for (uint32_t j = 0; j < (uint32_t)64 << i; j++)
        {
            uint64_t phy_addr = alloc_page_4k();
            __put_page_4k_locked(phy_addr, slab_info[i + 5].area_start_addr + (j << 12), (uint64_t)vir_ptable4, 0, 0);
        }
    }
    spin_lock_init(&mm.lock);
}

void *slab_alloc(uint32_t size)
{
    if (size == 0)
        return (void *)0;
    uint64_t addr;
    for (uint64_t i = 0; i < 5; i++)
    {
        if (size <= slab_info[i].size)
        {
            SLAB *slab = (void *)(slab_info[i].area_start_addr + (mm.nfslabi[i] << 12));
            addr = (uint64_t)slab + slab->nextfree * slab_info[i].size;
            slab->bitmap[slab->nextfree >> 3] |= (1 << (slab->nextfree & 7));
            if (--slab->totalfree)
            {
                for (uint16_t j = slab->nextfree + 1; j <= slab_info[i].emptynum; j++)
                {
                    if (!(slab->bitmap[j >> 3] & (1 << (j & 7))))
                    {
                        slab->nextfree = j;
                        return (void*)addr;
                    }
                }
                halt();
            }
            else
            {
                slab->nextfree = 0;
                for (uint64_t j = mm.nfslabi[i] + 1; j <= mm.slabei[i]; j++)
                {
                    SLAB *temp = (void *)(slab_info[i].area_start_addr + (j << 12));
                    if (temp->totalfree)
                    {
                        mm.nfslabi[i] = j;
                        return (void*)addr;
                    }
                }
                uint64_t phy_page = alloc_page_4k();
                mm.slabei[i]++;
                mm.nfslabi[i] = mm.slabei[i];
                SLAB *newslab = (void *)(slab_info[i].area_start_addr + (mm.slabei[i] << 12));
                __put_page_4k_locked(phy_page, (uint64_t)newslab, (uint64_t)vir_ptable4, 0, 0);
                memset(newslab, 0, 4096);
                newslab->bitmap[0] = 1;
                newslab->totalfree = slab_info[i].emptynum;
                newslab->nextfree = 1;
                return (void*)addr;
            }
        }
    }
    for (uint32_t i = 0; i < 2; i++)
    {
        const SLAB_INFO *info = &slab_info[5 + i];
        if (size <= info->size)
        {
            SLAB_MIDDLE *slab = mm.mnfslab[i];
            addr = info->area_start_addr + (slab->id << (18 + i)) + (slab->nextfree << (10 + i));
            slab->bitmap[slab->nextfree >> 3] |= (1 << (slab->nextfree & 7));
            if (--slab->totalfree)
            {
                for (uint32_t j = slab->nextfree; j < 32 * 8; j++)
                {
                    if (!(slab->bitmap[j >> 3] & (1 << (j & 7))))
                    {
                        slab->nextfree = j;
                        return (void*)addr;
                    }
                }
                halt();
            }
            else
            {
                slab->nextfree = 0;
                SLAB_MIDDLE *current = mm.mslab[i];
                SLAB_MIDDLE *last = current;
                while (current != (void *)0)
                {
                    if (current->totalfree)
                    {
                        mm.mnfslab[i] = current;
                        return (void*)addr;
                    }
                    else
                    {
                        last = current;
                        current = current->next;
                    }
                }
                /* slab_alloc runs under mm.lock; kmalloc would lock it again. */
                mm.mnfslab[i] = current = slab_alloc(sizeof(SLAB_MIDDLE));
                memset(current, 0, sizeof(SLAB_MIDDLE));
                current->past = last;
                last->next = current;
                current->id = last->id + 1;
                current->totalfree = 32 * 8;
                for (uint32_t j = 0; j < info->size >> 4; j++)
                {
                    uint64_t phy_addr = alloc_page_4k();
                    __put_page_4k_locked(phy_addr, info->area_start_addr + (current->id << (18 + i)) + (j << 12), (uint64_t)vir_ptable4, 0, 0);
                }
                return (void*)addr;
            }
        }
    }
    return (void*)0;
}

void *kmalloc(uint32_t size)
{
    spin_lock(&mm.lock);
    void *ret = slab_alloc(size);
    if (ret == NULL){
        if (size <= 4096){
            ret = easy_phy2linear(alloc_page_4k());
        }else{
            ret = (void *)heap_alloc(size);
        }
    }
    spin_unlock(&mm.lock);
    return ret;
}

uint8_t slab_free(void *vir_addr){
    uint64_t addr = (uint64_t)vir_addr;
    for (uint64_t i = 0; i < 5; i++)
        {
            if (addr < slab_info[i].area_start_addr + (1UL << 39))
            {
                SLAB *slab = (void *)(addr & 0xfffffffffffff000);
                uint64_t slab_id = ((uint64_t)slab - slab_info[i].area_start_addr) >> 12;
                if (slab_id > mm.slabei[i])
                {
                    halt();
                }
                uint16_t offset = addr & 0xfff;
                uint8_t id = offset / slab_info[i].size;
                if (offset % slab_info[i].size || !id ||
                    !(slab->bitmap[id >> 3] & (1 << (id & 7))))
                {
                    halt();
                }
                mm.nfslabi[i] = (slab_id < mm.nfslabi[i]) ? slab_id : mm.nfslabi[i];
                slab->bitmap[id >> 3] &= ~(1 << (id & 7));
                if (slab->nextfree == 0){
                    slab->nextfree = id;
                }else{
                    if (slab->nextfree > id)
                        slab->nextfree = id;
                }
                slab->totalfree++;
                return 0;
            }
        }
        for (uint64_t i = 0; i < 2; i++)
        {
            const SLAB_INFO *info = &slab_info[i + 5];
            if (addr < info->area_start_addr + (1UL << 39))
            {
                if ((addr - info->area_start_addr) % info->size)
                    halt();
                uint32_t total_id = (addr - info->area_start_addr) >> (10 + i);
                uint32_t id = total_id >> 8;
                uint32_t inside_index = total_id & 0xff;
                SLAB_MIDDLE *current = mm.mslab[i];
                while (current->id < id)
                {
                    current = current->next;
                    if (!current)
                    {
                        halt();
                    }
                }
                if (current->id != id ||
                    !(current->bitmap[inside_index >> 3] & (1 << (inside_index & 7))))
                    halt();
                current->bitmap[inside_index >> 3] &= ~(1 << (inside_index & 7));
                if (current->totalfree == 0){
                    current->nextfree = inside_index;
                }else{
                    if (current->nextfree > inside_index)
                        current->nextfree = inside_index;
                }
                current->totalfree++;
                if (current->id < mm.mnfslab[i]->id)
                    mm.mnfslab[i] = current;
                return 0;
            }
        }
    return 1;
}

void kfree(void *vir_addr)
{
    uint64_t addr = (uint64_t)vir_addr;
    spin_lock(&mm.lock);
    if (addr < VIRTUAL_ADDR_0){
        halt();
    }
    if (addr < SLAB_START_32)
        decrease_reference_page_4k((uint64_t)easy_linear2phy(addr));
    else{
        if (slab_free(vir_addr)){
            heap_free((uint64_t)addr);
        }
    }
    spin_unlock(&mm.lock);
}

uint64_t mem_linear2phy_get(uint64_t addr, uint64_t cr3)
{
    if ((addr < SLAB_START_32) && (addr >= VIRTUAL_ADDR_0))
    {
        return addr - VIRTUAL_ADDR_0;
    }
    else
    {
        uint64_t level1, level2, level3, level4;
        uint64_t *ptable;
        uint64_t offset = addr & 0xFFF;
        if (addr >= VIRTUAL_ADDR_0)
            level1 = ((addr - VIRTUAL_ADDR_0) >> TABLE_LEVEL_1_BITS) + 256; // 高半核偏移
        else
            level1 = (addr >> TABLE_LEVEL_1_BITS); // 低半核/用户空间
        level2 = (addr >> TABLE_LEVEL_2_BITS) & 0x1FF;
        level3 = (addr >> TABLE_LEVEL_3_BITS) & 0x1FF;
        level4 = (addr >> TABLE_LEVEL_4_BITS) & 0x1FF;
        ptable = (uint64_t *)cr3;
        if ((ptable[level1] & PAGE_PRESENT) == 0)
            goto reget;
        ptable = easy_phy2linear(ptable[level1] & 0xFFFFFFFFFFFFF000);
        if ((ptable[level2] & PAGE_PRESENT) == 0 || (ptable[level2] & PAGE_BIG_ENTRY))
            goto reget;
        ptable = easy_phy2linear(ptable[level2] & 0xFFFFFFFFFFFFF000);
        if ((ptable[level3] & PAGE_PRESENT) == 0 || (ptable[level3] & PAGE_BIG_ENTRY))
            goto reget;
        ptable = easy_phy2linear(ptable[level3] & 0xFFFFFFFFFFFFF000);
        if ((ptable[level4] & PAGE_PRESENT) == 0)
            goto reget;
        return (ptable[level4] & 0xFFFFFFFFFFFFF000) + offset;
    reget:
        void *page = kmalloc(4096);
        /* DMA may touch only part of this newly exposed user page. */
        memset(page, 0, 4096);
        uint64_t phy = (uint64_t)easy_linear2phy(page);
        put_page_4k(phy,addr & 0xFFFFFFFFFFFFF000,cr3,1);
        return phy + offset;
    }
}
