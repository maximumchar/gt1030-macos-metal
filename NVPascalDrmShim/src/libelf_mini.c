#include <libelf.h>
#include <stdlib.h>
#include <string.h>

struct Elf {
    const unsigned char *image;
    size_t size;
    Elf64_Ehdr ehdr;
    size_t num_scn;
    Elf_Scn *scns;
};

struct Elf_Scn {
    Elf *elf;
    size_t index;
    Elf64_Shdr shdr;
    Elf_Data data;
    int has_data;
};

static int g_libelf_errno = 0;

unsigned elf_version(unsigned ver) {
    if (ver == EV_NONE) {
        return EV_CURRENT;
    }
    return (ver == EV_CURRENT) ? EV_CURRENT : EV_NONE;
}

int elf_errno(void) {
    int e = g_libelf_errno;
    g_libelf_errno = 0;
    return e;
}

const char *elf_errmsg(int err) {
    if (err == 0) {
        err = g_libelf_errno;
    }
    switch (err) {
    case 0: return "No error";
    case 1: return "Invalid ELF header or size";
    case 2: return "Memory allocation failed";
    case 3: return "Section index out of bounds";
    default: return "ELF error";
    }
}

Elf *elf_memory(char *image, size_t size) {
    if (!image || size < sizeof(Elf64_Ehdr)) {
        g_libelf_errno = 1;
        return NULL;
    }

    const unsigned char *u = (const unsigned char *)image;
    if (u[EI_MAG0] != ELFMAG0 || u[EI_MAG1] != ELFMAG1 ||
        u[EI_MAG2] != ELFMAG2 || u[EI_MAG3] != ELFMAG3 ||
        u[EI_CLASS] != ELFCLASS64) {
        g_libelf_errno = 1;
        return NULL;
    }

    Elf *elf = (Elf *)calloc(1, sizeof(Elf));
    if (!elf) {
        g_libelf_errno = 2;
        return NULL;
    }

    elf->image = u;
    elf->size = size;
    memcpy(&elf->ehdr, u, sizeof(Elf64_Ehdr));

    if (elf->ehdr.e_shoff == 0 || elf->ehdr.e_shnum == 0 ||
        elf->ehdr.e_shentsize < sizeof(Elf64_Shdr) ||
        elf->ehdr.e_shoff + (uint64_t)elf->ehdr.e_shnum * elf->ehdr.e_shentsize > size) {
        free(elf);
        g_libelf_errno = 1;
        return NULL;
    }

    elf->num_scn = elf->ehdr.e_shnum;
    elf->scns = (Elf_Scn *)calloc(elf->num_scn, sizeof(Elf_Scn));
    if (!elf->scns) {
        free(elf);
        g_libelf_errno = 2;
        return NULL;
    }

    for (size_t i = 0; i < elf->num_scn; ++i) {
        elf->scns[i].elf = elf;
        elf->scns[i].index = i;
        memcpy(&elf->scns[i].shdr,
               u + elf->ehdr.e_shoff + i * elf->ehdr.e_shentsize,
               sizeof(Elf64_Shdr));
    }

    return elf;
}

Elf_Kind elf_kind(Elf *elf) {
    return elf ? ELF_K_ELF : ELF_K_NONE;
}

int elf_getshdrstrndx(Elf *elf, size_t *dst) {
    if (!elf || !dst) {
        g_libelf_errno = 1;
        return -1;
    }
    *dst = elf->ehdr.e_shstrndx;
    return 0;
}

Elf_Scn *elf_getscn(Elf *elf, size_t index) {
    if (!elf || index >= elf->num_scn) {
        g_libelf_errno = 3;
        return NULL;
    }
    return &elf->scns[index];
}

Elf_Scn *elf_nextscn(Elf *elf, Elf_Scn *scn) {
    if (!elf) {
        return NULL;
    }
    size_t next = scn ? (scn->index + 1) : 1;
    if (next >= elf->num_scn) {
        return NULL;
    }
    return &elf->scns[next];
}

Elf64_Shdr *elf64_getshdr(Elf_Scn *scn) {
    return scn ? &scn->shdr : NULL;
}

Elf_Data *elf_getdata(Elf_Scn *scn, Elf_Data *data) {
    if (!scn || data != NULL) {
        return NULL;
    }
    if (!scn->has_data) {
        const Elf64_Shdr *sh = &scn->shdr;
        if (sh->sh_type != SHT_NOBITS && sh->sh_size > 0 &&
            sh->sh_offset + sh->sh_size <= scn->elf->size) {
            scn->data.d_buf = (void *)(scn->elf->image + sh->sh_offset);
            scn->data.d_size = (size_t)sh->sh_size;
        } else {
            scn->data.d_buf = NULL;
            scn->data.d_size = (sh->sh_type == SHT_NOBITS) ? (size_t)sh->sh_size : 0;
        }
        scn->data.d_type = ELF_T_BYTE;
        scn->data.d_off = 0;
        scn->data.d_align = (size_t)sh->sh_addralign;
        scn->data.d_version = EV_CURRENT;
        scn->has_data = 1;
    }
    return &scn->data;
}

char *elf_strptr(Elf *elf, size_t section, size_t offset) {
    Elf_Scn *scn = elf_getscn(elf, section);
    if (!scn) {
        return NULL;
    }
    Elf_Data *d = elf_getdata(scn, NULL);
    if (!d || !d->d_buf || offset >= d->d_size) {
        return NULL;
    }
    return (char *)d->d_buf + offset;
}

int elf_end(Elf *elf) {
    if (elf) {
        free(elf->scns);
        free(elf);
    }
    return 0;
}
