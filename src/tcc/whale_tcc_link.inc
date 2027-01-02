/* Offline host link. TinyCC's compiler and relocation writers are shared
   with the JIT, but there is no runtime loader, dlsym or executable heap. */
#include "../whale_link.h"

static int whale_link_relocs(Section *sec, uintptr_t text_addr, uintptr_t data_addr,
                             WhaleLinkData *data)
{
    ElfW_Rel *rel;
    for_each_elem(sec->reloc, 0, rel, ElfW_Rel) {
        unsigned type = ELFW(R_TYPE)(rel->r_info);
        switch (type) {
#ifdef TCC_TARGET_X86_64
        case R_X86_64_PC32:
        case R_X86_64_PLT32:
#else
        case R_AARCH64_ADR_PREL_PG_HI21:
        case R_AARCH64_ADD_ABS_LO12_NC:
        case R_AARCH64_CALL26:
        case R_AARCH64_JUMP26:
#endif
#ifdef TCC_TARGET_PE
        case R_RELATIVE: /* Windows .pdata contains RVAs */
#endif
            continue;
        case R_DATA_PTR: {
            uint32_t off, slot;
            if ((sec->sh_flags & SHF_EXECINSTR) || sec->data_offset < sizeof(uintptr_t) ||
                rel->r_offset > sec->data_offset - sizeof(uintptr_t))
                break;
            if (data->fixups >= (WHALE_LINK_SIZE - data->used) / sizeof(off)) {
                tcc_error_noabort("AOT relocation table too large");
                return -1;
            }
            off = sec->sh_addr - data_addr + rel->r_offset;
            slot = WHALE_LINK_SIZE - (data->fixups + 1) * sizeof(off);
            memcpy(data->bytes + slot, &off, sizeof(off));
            data->fixups++;
            /* Absolute initializers are the only rebasing needed at startup.
               Keep the addend, including pointers into arrays. */
            rel->r_addend -= text_addr;
            continue;
        }
        }
        tcc_error_noabort("unsupported AOT relocation %u in %s", type, sec->name);
        return -1;
    }
    return 0;
}

int JS_WhaleLinkImage(const char *source, const WhaleLinkSymbol *symbols,
                      uintptr_t text_addr, uintptr_t data_addr,
                      unsigned char *text, WhaleLinkData *data)
{
    TCCState *s;
    ElfW(Sym) *sym;
    uint32_t text_used = 0;
    int entry, rc = -1;
    /* The helper is a one-shot process. Never repurpose an engine's live
       singleton or relocate code belonging to an earlier JIT compilation. */
    if (tcc_state || !(s = tcc_new()))
        return -1;
    s->nostdinc = s->nostdlib = s->nocommon = s->whale_host_image = 1;
    s->filetype = AFF_TYPE_C;
    tcc_define_symbol(s, "WHALE_AOT_NO_MAIN", "1");
    if (tcc_set_output_type(s, TCC_OUTPUT_OBJ) || tcc_add_file(s, source))
        goto done;
    /* No object reader or external resolver. All generated calls are direct
       and within branch range of the host runtime in the same template. */
    for (const WhaleLinkSymbol *host = symbols; host->name; host++) {
        int id = find_elf_sym(s->symtab, host->name);
        if (id) {
            sym = (ElfW(Sym) *)s->symtab->data + id;
            if (sym->st_shndx == SHN_UNDEF) {
                sym->st_shndx = SHN_ABS;
                sym->st_value = host->address;
            }
        }
    }
    entry = find_elf_sym(s->symtab, "whale_program");
    sym = (ElfW(Sym) *)s->symtab->data + entry;
    if (!entry || sym->st_shndx != text_section->sh_num ||
        ELFW(ST_TYPE)(sym->st_info) != STT_FUNC) {
        tcc_error_noabort("missing whale_program entry");
        goto done;
    }
    for (int i = 1; i < s->nb_sections; i++) {
        Section *sec = s->sections[i];
        int code = sec->sh_flags & SHF_EXECINSTR;
        uint32_t *used = code ? &text_used : &data->used;
        uintptr_t addr = code ? text_addr : data_addr;
        if (!(sec->sh_flags & SHF_ALLOC))
            continue;
        uintptr_t pad = -(addr + *used) & (sec->sh_addralign - 1);
        if (pad > WHALE_LINK_SIZE - *used ||
            sec->data_offset > WHALE_LINK_SIZE - *used - pad) {
            tcc_error_noabort("AOT %s too large for bundled linker", sec->name);
            goto done;
        }
        *used += pad;
        sec->sh_addr = addr + *used;
#ifdef TCC_TARGET_PE
        if (sec == s->uw_pdata) {
            data->unwind = *used;
            data->unwind_size = sec->data_offset;
        }
#endif
        *used += sec->data_offset;
    }
#ifdef TCC_TARGET_PE
    s->pe_imagebase = text_addr;
#endif
    relocate_syms(s, s->symtab, 0);
    if (s->nb_errors)
        goto done;
    data->entry = sym->st_value - text_addr;
    for (int i = 1; i < s->nb_sections; i++) {
        Section *sec = s->sections[i];
        if (!(sec->sh_flags & SHF_ALLOC) || sec->sh_type == SHT_NOBITS ||
            !sec->data_offset)
            continue;
        if (sec->reloc) {
            if (whale_link_relocs(sec, text_addr, data_addr, data))
                goto done;
            relocate_section(s, sec);
        }
        unsigned char *dest = sec->sh_flags & SHF_EXECINSTR
            ? text + (sec->sh_addr - text_addr)
            : data->bytes + (sec->sh_addr - data_addr);
        memcpy(dest, sec->data, sec->data_offset);
    }
    rc = 0;
done:
    tcc_delete(s);
    return rc;
}
