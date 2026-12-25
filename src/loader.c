#include "loader.h"

#include <elf.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned char *read_file(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    unsigned char *data = NULL;
    long size;

    if (!f) {
        perror(path);
        return NULL;
    }
    if (fseek(f, 0, SEEK_END) || (size = ftell(f)) <= 0 || fseek(f, 0, SEEK_SET) ||
        !(data = malloc((size_t)size)) || fread(data, 1, (size_t)size, f) != (size_t)size) {
        fprintf(stderr, "%s: cannot read, or the file is empty\n", path);
        free(data);
        data = NULL;
    } else {
        *len = (size_t)size;
    }
    fclose(f);
    return data;
}

static bool load_elf(struct bus *bus, const char *path, const unsigned char *data,
                     size_t len, uint64_t *entry)
{
    Elf64_Ehdr eh;

    if (len < sizeof(eh))
        goto bad;
    memcpy(&eh, data, sizeof(eh));
    if (eh.e_ident[EI_CLASS] != ELFCLASS64 || eh.e_ident[EI_DATA] != ELFDATA2LSB ||
        eh.e_machine != EM_AARCH64 || eh.e_type != ET_EXEC ||
        eh.e_phentsize != sizeof(Elf64_Phdr) || eh.e_phoff > len ||
        eh.e_phnum > (len - eh.e_phoff) / sizeof(Elf64_Phdr))
        goto bad;
    for (unsigned i = 0; i < eh.e_phnum; i++) {
        Elf64_Phdr ph;
        unsigned char *dst;

        memcpy(&ph, data + eh.e_phoff + i * sizeof(ph), sizeof(ph));
        if (ph.p_type != PT_LOAD || !ph.p_memsz)
            continue;
        if (ph.p_offset > len || ph.p_filesz > len - ph.p_offset || ph.p_filesz > ph.p_memsz)
            goto bad;
        dst = bus_ram_ptr(bus, ph.p_paddr, ph.p_memsz);
        if (!dst) {
            fprintf(stderr, "%s: segment at 0x%llx does not fit in RAM\n",
                    path, (unsigned long long)ph.p_paddr);
            return false;
        }
        memcpy(dst, data + ph.p_offset, ph.p_filesz);
        memset(dst + ph.p_filesz, 0, ph.p_memsz - ph.p_filesz);
    }
    *entry = eh.e_entry;
    return true;
bad:
    fprintf(stderr, "%s: not a usable AArch64 ELF executable\n", path);
    return false;
}

bool load_image(struct bus *bus, const char *path, uint64_t raw_addr, uint64_t *entry)
{
    size_t len;
    unsigned char *data = read_file(path, &len);
    bool ok = false;

    if (!data)
        return false;
    if (len >= SELFMAG && !memcmp(data, ELFMAG, SELFMAG)) {
        ok = load_elf(bus, path, data, len, entry);
    } else {
        void *dst = bus_ram_ptr(bus, raw_addr, len);

        if (dst) {
            memcpy(dst, data, len);
            *entry = raw_addr;
            ok = true;
        } else {
            fprintf(stderr, "%s: does not fit in RAM at 0x%llx\n",
                    path, (unsigned long long)raw_addr);
        }
    }
    free(data);
    return ok;
}

bool load_blob(struct bus *bus, const char *path, uint64_t addr, uint64_t *end)
{
    size_t len;
    unsigned char *data = read_file(path, &len);
    void *dst;

    if (!data)
        return false;
    dst = bus_ram_ptr(bus, addr, len);
    if (dst)
        memcpy(dst, data, len);
    else
        fprintf(stderr, "%s: does not fit in RAM at 0x%llx\n", path, (unsigned long long)addr);
    free(data);
    *end = addr + len;
    return dst != NULL;
}

bool load_linux(struct bus *bus, const char *path, uint64_t *entry, uint64_t *end)
{
    /* The first 2 MB are left for the device tree. */
    uint64_t base = bus->ram_base + 0x200000, text_offset, image_size, file_end;
    const uint8_t *header;
    uint32_t magic;

    if (!load_blob(bus, path, base, &file_end))
        return false;
    header = bus_ram_ptr(bus, base, 64);
    memcpy(&text_offset, header + 8, 8);
    memcpy(&image_size, header + 16, 8);
    memcpy(&magic, header + 56, 4);
    if (magic != 0x644d5241 || text_offset) {
        fprintf(stderr, "%s: not a supported arm64 Linux Image (compressed?)\n", path);
        return false;
    }
    *entry = base;
    *end = base + image_size > file_end ? base + image_size : file_end;
    return true;
}
