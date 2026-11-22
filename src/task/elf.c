#include "lib/elf.h"
#include "const.h"
#include "uconst.h"
#include "fs/fs.h"
#include "fs/fsmod.h"
#include "mm/mm.h"
#include "lib/string.h"
#include "lib/io.h"

elf_image_t* elf_file_executable(int fd, int *error)
{
    stat_t stat;
    elf64_header_t header;
    *error = kernel_fstat(fd, &stat);
    if (*error < 0)
        return NULL;
    *error = OS_ERR_BAD_FORMAT;
    if (!S_ISREG(stat.mode) || stat.file_size < sizeof(header) ||
        stat.file_size > INT64_MAX)
        return NULL;
    int seek_result = sys_lseek(fd, 0, SEEK_SET);
    if (seek_result < 0) {
        *error = seek_result;
        return NULL;
    }
    if (kernel_read(fd, (char *)&header, sizeof(header)) != sizeof(header)) {
        *error = OS_ERR_IO;
        return NULL;
    }

    if (header.elf_ident[0] != 0x7f || header.elf_ident[1] != 'E' ||
        header.elf_ident[2] != 'L' || header.elf_ident[3] != 'F' ||
        header.elf_ident[ELF_INDEX_BITSIZE] != ELF_BITSIZE_64 ||
        header.elf_ident[ELF_INDEX_BITORDER] != ELF_BITORDER_SMALL ||
        header.elf_ident[ELF_IDENT_VERSION] != ELF_CURRENT_VERSION ||
        header.elf_version != ELF_CURRENT_VERSION ||
        header.elf_type != ELF_TYPE_EXEC ||
        header.elf_machine != ELF_MACHINE_X86_64 ||
        header.elf_header_size != sizeof(header) ||
        header.elf_part_header_entry_size != sizeof(elf64_part_header_t) ||
        !header.elf_part_header_num || header.elf_part_header_num > ELF_MAX_PHDRS)
        return NULL;

    uint64_t table_size = (uint64_t)header.elf_part_header_num *
                          sizeof(elf64_part_header_t);
    if (header.elf_part_header_offset > stat.file_size ||
        table_size > stat.file_size - header.elf_part_header_offset)
        return NULL;

    elf_image_t *image = kmalloc(sizeof(*image) + table_size);
    if (!image) {
        *error = OS_ERR_NO_MEMORY;
        return NULL;
    }
    image->header = header;
    if (sys_lseek(fd, header.elf_part_header_offset, SEEK_SET) !=
            (off_t)header.elf_part_header_offset ||
        kernel_read(fd, (char *)image->parts, table_size) != (ssize_t)table_size) {
        *error = OS_ERR_IO;
        goto fail;
    }

    uint64_t total_load_bytes = 0;
    bool entry_in_code = false;
    for (uint32_t i = 0; i < header.elf_part_header_num; i++) {
        const elf64_part_header_t *part = &image->parts[i];
        if (part->part_type == ELF_PART_TYPE_INTERP ||
            part->part_type == ELF_PART_TYPE_DYNAMIC)
            goto fail;
        if (part->part_type != ELF_PART_TYPE_LOAD)
            continue;
        if (part->part_file_size > part->part_mem_size ||
            part->part_vaddr < ELF_PAGE_SIZE ||
            part->part_vaddr >= VIRTUAL_ADDR_USER_ELF_HIGHEST ||
            part->part_mem_size >
                VIRTUAL_ADDR_USER_ELF_HIGHEST - part->part_vaddr ||
            part->part_offset > stat.file_size ||
            part->part_file_size > stat.file_size - part->part_offset ||
            part->part_mem_size > ELF_MAX_LOAD_BYTES - total_load_bytes)
            goto fail;
        for (uint32_t j = 0; j < i; j++) {
            const elf64_part_header_t *earlier = &image->parts[j];
            if (earlier->part_type == ELF_PART_TYPE_LOAD &&
                earlier->part_mem_size && part->part_mem_size &&
                part->part_vaddr < earlier->part_vaddr + earlier->part_mem_size &&
                earlier->part_vaddr < part->part_vaddr + part->part_mem_size)
                goto fail;
        }
        total_load_bytes += part->part_mem_size;
        if ((part->part_flags & ELF_PART_FLAGS_X) &&
            header.elf_entry >= part->part_vaddr &&
            header.elf_entry - part->part_vaddr < part->part_file_size)
            entry_in_code = true;
    }
    if (!entry_in_code)
        goto fail;
    return image;

fail:
    kfree(image);
    return NULL;
}

int elf_file_copy(int fd, const elf_image_t* image, uint64_t cr3)
{
    for (uint32_t i = 0; i < image->header.elf_part_header_num; i++) {
        const elf64_part_header_t *part = &image->parts[i];
        if (part->part_type != ELF_PART_TYPE_LOAD || !part->part_mem_size)
            continue;

        uint64_t first_page = part->part_vaddr & ~(ELF_PAGE_SIZE - 1ULL);
        uint64_t end_page = (part->part_vaddr + part->part_mem_size +
                             ELF_PAGE_SIZE - 1) & ~(ELF_PAGE_SIZE - 1ULL);
        for (uint64_t page = first_page; page < end_page; page += ELF_PAGE_SIZE) {
            if (!exist_page_4k(page, cr3)) {
                void *memory = kmalloc(ELF_PAGE_SIZE);
                if (!memory)
                    return -1;
                memset(memory, 0, ELF_PAGE_SIZE);
                uint8_t intr = io_cli();
                put_page_4k((uint64_t)easy_linear2phy(memory), page, cr3, 1);
                io_set_intr(intr);
            }
        }

        if (part->part_file_size &&
            (sys_lseek(fd, part->part_offset, SEEK_SET) !=
                (off_t)part->part_offset ||
             kernel_read(fd, (char *)part->part_vaddr, part->part_file_size) !=
                (ssize_t)part->part_file_size))
            return -1;
        if (part->part_mem_size > part->part_file_size)
            memset((void *)(part->part_vaddr + part->part_file_size), 0,
                   part->part_mem_size - part->part_file_size);
    }
    return 0;
}
